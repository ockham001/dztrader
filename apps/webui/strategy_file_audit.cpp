#include "strategy_file_audit.h"

#include <openssl/evp.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace dztrader::webui {

namespace {

/// 当前进程 ID（临时文件唯一命名用）。
std::uint64_t current_process_id() {
#if defined(_WIN32)
    return static_cast<std::uint64_t>(::GetCurrentProcessId());
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

/// 唯一临时文件名：`<prefix><pid>-<seq>-<random>`（前缀为 `.dzweb-backup-` 或
/// `.dzweb-restore-`，维护线程按前缀 + mtime 清理）。
std::string make_temp_name(const char* prefix) {
    static std::atomic<std::uint64_t> sequence{0};
    const auto seq = sequence.fetch_add(1, std::memory_order_relaxed);
    std::random_device rd;
    const auto high = static_cast<std::uint64_t>(rd());
    const auto low = static_cast<std::uint64_t>(rd());
    const std::uint64_t random_bits = (high << 32U) ^ low;
    return std::format("{}{}-{}-{:016x}", prefix, current_process_id(), seq, random_bits);
}

/// strategy_id 作为备份路径单段是否合法（不含分隔符 / 盘符 / 空段 / `.` / `..`）。
bool is_valid_backup_segment(const std::string& segment) {
    if (segment.empty() || segment == "." || segment == "..") {
        return false;
    }
    for (const char c : segment) {
        if (c == '/' || c == '\\' || c == '\0' || c == ':') {
            return false;
        }
    }
    return true;
}

std::string sha256_hex_from_digest(const unsigned char* digest, unsigned int length) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(static_cast<std::size_t>(length) * 2U);
    for (unsigned int i = 0; i < length; ++i) {
        out.push_back(kHex[(digest[i] >> 4U) & 0x0FU]);
        out.push_back(kHex[digest[i] & 0x0FU]);
    }
    return out;
}

/// 流式 EVP_sha256 包装（创建与校验共用）。
class Sha256Stream {
public:
    Sha256Stream()
        : ctx_(EVP_MD_CTX_new(), &EVP_MD_CTX_free) {}

    bool init() const {
        return ctx_ != nullptr && EVP_DigestInit_ex(ctx_.get(), EVP_sha256(), nullptr) == 1;
    }

    bool update(const void* data, std::size_t length) const {
        return EVP_DigestUpdate(ctx_.get(), data, length) == 1;
    }

    bool finish(std::string& hex) const {
        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned int length = 0;
        if (EVP_DigestFinal_ex(ctx_.get(), digest, &length) != 1) {
            return false;
        }
        hex = sha256_hex_from_digest(digest, length);
        return true;
    }

private:
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx_;
};

/// 目标是否存在（不跟随符号链接：悬空符号链接也算存在，恢复不得覆盖它）。
bool path_exists_no_follow(const std::filesystem::path& path) {
    std::error_code ec;
    const auto type = std::filesystem::symlink_status(path, ec).type();
    return type != std::filesystem::file_type::not_found &&
           type != std::filesystem::file_type::none;
}

/// 复制单个普通文件并保留 POSIX 权限位（Windows 无权限位语义）。
bool copy_regular_file_preserving_mode(const std::filesystem::path& source,
                                       const std::filesystem::path& dest,
                                       std::error_code& ec) {
    std::filesystem::copy_file(source, dest, std::filesystem::copy_options::none, ec);
    if (ec) {
        return false;
    }
#if !defined(_WIN32)
    struct stat source_stat{};
    if (::stat(source.c_str(), &source_stat) == 0) {
        const auto mode = static_cast<mode_t>(source_stat.st_mode & 07777);
        if (::chmod(dest.c_str(), mode) != 0) {
            spdlog::warn("failed to preserve file permissions on copy | path=\"{}\"",
                         dest.string());
        }
    }
#endif
    return true;
}

/// 删除文件或目录（尽力而为，不抛）。
void remove_path_best_effort(const std::filesystem::path& path) {
    if (path.empty()) {
        return;
    }
    std::error_code ec;
    const auto type = std::filesystem::symlink_status(path, ec).type();
    if (type == std::filesystem::file_type::not_found) {
        return;
    }
    std::error_code remove_ec;
    if (type == std::filesystem::file_type::directory) {
        std::filesystem::remove_all(path, remove_ec);
    } else {
        std::filesystem::remove(path, remove_ec);
    }
}

/// 备份创建失败后的清理：删已写内容 + 删元数据行（都尽力而为）。
void cleanup_failed_backup(Repository& repo,
                           const std::filesystem::path& content_path,
                           int64_t backup_id) {
    remove_path_best_effort(content_path);
    if (backup_id > 0) {
        try {
            repo.delete_strategy_file_backup(backup_id);
        } catch (const std::exception& e) {
            spdlog::error("failed to delete strategy file backup metadata | id={} error=\"{}\"",
                          backup_id, e.what());
        }
    }
}

StrategyBackupHash hash_file_impl(const std::filesystem::path& path) {
    StrategyBackupHash result;
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (status.type() != std::filesystem::file_type::regular) {
        return result;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        return result;
    }
    Sha256Stream stream;
    if (!stream.init()) {
        return result;
    }
    char buffer[64 * 1024];
    int64_t total = 0;
    while (ifs) {
        ifs.read(buffer, static_cast<std::streamsize>(sizeof(buffer)));
        const auto count = ifs.gcount();
        if (count > 0) {
            if (!stream.update(buffer, static_cast<std::size_t>(count))) {
                return result;
            }
            total += static_cast<int64_t>(count);
        }
    }
    if (!ifs.eof()) {
        return result;
    }
    if (!stream.finish(result.sha256)) {
        return result;
    }
    result.size = total;
    result.ok = true;
    return result;
}

StrategyBackupHash hash_directory_impl(const std::filesystem::path& dir) {
    StrategyBackupHash result;
    std::error_code root_ec;
    const auto root_status = std::filesystem::symlink_status(dir, root_ec);
    if (root_status.type() != std::filesystem::file_type::directory) {
        return result;
    }
    const std::filesystem::path root = dir.lexically_normal();

    struct Entry {
        std::string rel;
        std::filesystem::file_type type = std::filesystem::file_type::none;
        std::filesystem::path path;
    };
    std::vector<Entry> entries;
    std::error_code iter_ec;
    std::filesystem::recursive_directory_iterator it(root, std::filesystem::directory_options::none,
                                                     iter_ec);
    if (iter_ec) {
        return result;
    }
    const std::filesystem::recursive_directory_iterator end;
    while (it != end) {
        const std::filesystem::directory_entry& entry = *it;
        std::error_code entry_ec;
        const auto type = std::filesystem::symlink_status(entry.path(), entry_ec).type();
        if (type == std::filesystem::file_type::symlink ||
            type == std::filesystem::file_type::directory ||
            type == std::filesystem::file_type::regular) {
            const auto rel = entry.path().lexically_relative(root);
            if (rel.empty()) {
                return result;
            }
            entries.push_back(Entry{rel.generic_string(), type, entry.path()});
        } else if (type != std::filesystem::file_type::not_found) {
            return result;  // 不支持的条目类型：无法给出确定哈希
        }
        it.increment(iter_ec);
        if (iter_ec) {
            return result;
        }
    }
    std::sort(entries.begin(), entries.end(),
              [](const Entry& lhs, const Entry& rhs) { return lhs.rel < rhs.rel; });

    Sha256Stream stream;
    if (!stream.init()) {
        return result;
    }
    const auto feed = [&stream](const void* data, std::size_t length) -> bool {
        return length == 0 || stream.update(data, length);
    };
    int64_t total = 0;
    for (const Entry& entry : entries) {
        const char marker = entry.type == std::filesystem::file_type::directory
                                ? 'D'
                                : (entry.type == std::filesystem::file_type::regular ? 'F' : 'L');
        const char nul = '\0';
        if (!feed(&marker, 1) || !feed(entry.rel.data(), entry.rel.size()) || !feed(&nul, 1)) {
            return result;
        }
        if (entry.type == std::filesystem::file_type::directory) {
            continue;
        }
        if (entry.type == std::filesystem::file_type::symlink) {
            std::error_code link_ec;
            const auto target = std::filesystem::read_symlink(entry.path, link_ec);
            if (link_ec) {
                return result;
            }
            const std::string target_text = target.generic_string();
            if (!feed(target_text.data(), target_text.size())) {
                return result;
            }
            continue;
        }
        std::error_code size_ec;
        const auto raw_size = std::filesystem::file_size(entry.path, size_ec);
        if (size_ec) {
            return result;
        }
        const auto declared_size = static_cast<std::uint64_t>(raw_size);
        unsigned char size_bytes[8];
        for (int i = 0; i < 8; ++i) {
            size_bytes[i] = static_cast<unsigned char>((declared_size >> (i * 8)) & 0xFFU);
        }
        if (!feed(size_bytes, sizeof(size_bytes))) {
            return result;
        }
        std::ifstream ifs(entry.path, std::ios::binary);
        if (!ifs) {
            return result;
        }
        char buffer[64 * 1024];
        int64_t fed_bytes = 0;
        while (ifs) {
            ifs.read(buffer, static_cast<std::streamsize>(sizeof(buffer)));
            const auto count = ifs.gcount();
            if (count > 0) {
                if (!feed(buffer, static_cast<std::size_t>(count))) {
                    return result;
                }
                fed_bytes += static_cast<int64_t>(count);
            }
        }
        if (!ifs.eof()) {
            return result;
        }
        if (static_cast<std::uint64_t>(fed_bytes) != declared_size) {
            return result;
        }
        total += fed_bytes;
    }
    if (!stream.finish(result.sha256)) {
        return result;
    }
    result.size = total;
    result.ok = true;
    return result;
}

/// 备份内容复制 + 哈希 + rename + finalize 的共享流程（版本快照与回收站备份共用）。
/// 失败时清理半成品与元数据行；成功返回 size / sha256。
struct BackupWriteOutcome {
    bool ok = false;
    int64_t size = 0;
    std::string sha256;
    std::string error;
};

BackupWriteOutcome write_backup_content(Repository& repo,
                                        const std::filesystem::path& backup_root,
                                        const std::string& strategy_id,
                                        int64_t backup_id,
                                        const std::filesystem::path& source_path,
                                        bool is_directory) {
    BackupWriteOutcome outcome;
    const std::filesystem::path strategy_dir = backup_root / strategy_id;
    const std::filesystem::path final_path = strategy_dir / std::to_string(backup_id);
    const std::filesystem::path temp_path = strategy_dir / make_temp_name(".dzweb-backup-");

    std::error_code dir_ec;
    std::filesystem::create_directories(strategy_dir, dir_ec);
    if (dir_ec) {
        outcome.error = "create backup directory failed: " + dir_ec.message();
        cleanup_failed_backup(repo, {}, backup_id);
        return outcome;
    }

    std::error_code copy_ec;
    bool copied = false;
    if (is_directory) {
        std::filesystem::copy(
            source_path, temp_path,
            std::filesystem::copy_options::recursive | std::filesystem::copy_options::copy_symlinks,
            copy_ec);
        copied = !copy_ec;
    } else {
        copied = copy_regular_file_preserving_mode(source_path, temp_path, copy_ec);
    }
    if (!copied) {
        outcome.error = "copy backup content failed: " + copy_ec.message();
        cleanup_failed_backup(repo, temp_path, backup_id);
        return outcome;
    }

    const StrategyBackupHash hash = is_directory ? strategy_backup_hash_directory(temp_path)
                                                 : strategy_backup_hash_file(temp_path);
    if (!hash.ok) {
        outcome.error = "hash backup content failed";
        cleanup_failed_backup(repo, temp_path, backup_id);
        return outcome;
    }

    std::error_code rename_ec;
    std::filesystem::rename(temp_path, final_path, rename_ec);
    if (rename_ec) {
        outcome.error = "rename backup content failed: " + rename_ec.message();
        cleanup_failed_backup(repo, temp_path, backup_id);
        return outcome;
    }

    const std::string rel = strategy_backup_rel_path(strategy_id, backup_id);
    bool finalized = false;
    try {
        finalized = repo.finalize_strategy_file_backup(backup_id, rel, hash.size, hash.sha256);
        if (!finalized) {
            outcome.error = "backup metadata row missing";
        }
    } catch (const std::exception& e) {
        outcome.error = std::string{"finalize backup metadata failed: "} + e.what();
    }
    if (!finalized) {
        cleanup_failed_backup(repo, final_path, backup_id);
        return outcome;
    }
    outcome.ok = true;
    outcome.size = hash.size;
    outcome.sha256 = hash.sha256;
    return outcome;
}

int64_t current_epoch_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool starts_with(const std::string& text, const char* prefix) { return text.rfind(prefix, 0) == 0; }

bool is_backup_root_temp_name(const std::string& name) {
    return starts_with(name, ".dzweb-backup-") || starts_with(name, ".dzweb-restore-");
}

bool is_strategy_root_temp_name(const std::string& name) {
    if (is_backup_root_temp_name(name)) {
        return true;
    }
    return starts_with(name, ".dzweb-upload-") && name.size() > 4 &&
           name.compare(name.size() - 4, 4, ".tmp") == 0;
}

using TempNamePredicate = bool (*)(const std::string&);

/// 递归清理 root 下匹配谓词且 mtime 早于 cutoff_ms 的临时文件/目录（不跟随符号链接）。
void cleanup_temp_entries(const std::filesystem::path& root,
                          TempNamePredicate matches,
                          int64_t cutoff_ms,
                          int& removed_count) {
    std::error_code root_ec;
    const auto root_type = std::filesystem::symlink_status(root, root_ec).type();
    if (root_type != std::filesystem::file_type::directory) {
        return;
    }
    std::error_code iter_ec;
    std::filesystem::recursive_directory_iterator it(root, std::filesystem::directory_options::none,
                                                     iter_ec);
    if (iter_ec) {
        return;
    }
    const std::filesystem::recursive_directory_iterator end;
    std::vector<std::filesystem::path> removals;
    while (it != end) {
        const std::filesystem::directory_entry& entry = *it;
        std::error_code entry_ec;
        const auto type = std::filesystem::symlink_status(entry.path(), entry_ec).type();
        if (type == std::filesystem::file_type::regular ||
            type == std::filesystem::file_type::directory) {
            const std::string name = entry.path().filename().string();
            if (matches(name)) {
                std::error_code time_ec;
                const auto file_time = std::filesystem::last_write_time(entry.path(), time_ec);
                if (!time_ec) {
                    // 跨平台换算（MSVC 的 file_clock 没有 to_sys）：按 file_clock 与
                    // system_clock 的当前差值平移（同 log_service.cpp 的可移植写法）。
                    const auto sys_time =
                        std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                            file_time - std::filesystem::file_time_type::clock::now() +
                            std::chrono::system_clock::now());
                    const int64_t mtime_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 sys_time.time_since_epoch())
                                                 .count();
                    if (mtime_ms < cutoff_ms) {
                        removals.push_back(entry.path());
                        if (type == std::filesystem::file_type::directory) {
                            it.disable_recursion_pending();
                        }
                    }
                }
            }
        }
        it.increment(iter_ec);
        if (iter_ec) {
            break;
        }
    }
    for (const auto& path : removals) {
        std::error_code remove_ec;
        std::filesystem::remove_all(path, remove_ec);
        if (!remove_ec) {
            ++removed_count;
        } else {
            spdlog::warn("failed to remove expired temp path | path=\"{}\" error=\"{}\"",
                         path.string(), remove_ec.message());
        }
    }
}

}  // namespace

std::filesystem::path strategy_file_backup_root(const std::filesystem::path& home_dir) {
    return home_dir / "strategy_file_backups";
}

std::string strategy_backup_rel_path(const std::string& strategy_id, int64_t backup_id) {
    return strategy_id + "/" + std::to_string(backup_id);
}

std::optional<std::filesystem::path> resolve_strategy_backup_content_path(
    const std::filesystem::path& backup_root, const StrategyFileBackupRow& row) {
    if (row.id <= 0 || !is_valid_backup_segment(row.strategy_id)) {
        return std::nullopt;
    }
    const std::string id_text = std::to_string(row.id);
    if (row.backup_path != row.strategy_id + "/" + id_text) {
        return std::nullopt;
    }
    const std::filesystem::path strategy_dir = backup_root / row.strategy_id;
    const std::filesystem::path content_path = strategy_dir / id_text;
    const auto is_symlink = [](const std::filesystem::path& path) {
        std::error_code ec;
        return std::filesystem::symlink_status(path, ec).type() ==
               std::filesystem::file_type::symlink;
    };
    if (is_symlink(strategy_dir) || is_symlink(content_path)) {
        return std::nullopt;
    }
    const auto root_str = backup_root.lexically_normal().generic_string();
    const auto content_str = content_path.lexically_normal().generic_string();
    if (!root_str.empty() && root_str != ".") {
        if (content_str.size() <= root_str.size() ||
            content_str.compare(0, root_str.size(), root_str) != 0) {
            return std::nullopt;
        }
        if (root_str.back() != '/' && content_str[root_str.size()] != '/') {
            return std::nullopt;
        }
    }
    return content_path;
}

StrategyBackupHash strategy_backup_hash_file(const std::filesystem::path& path) {
    return hash_file_impl(path);
}

StrategyBackupHash strategy_backup_hash_directory(const std::filesystem::path& dir) {
    return hash_directory_impl(dir);
}

bool record_strategy_file_audit(Repository& repo, const StrategyFileAuditInsert& row) {
    bool db_ok = true;
    try {
        repo.insert_strategy_file_audit(row);
    } catch (const std::exception& e) {
        db_ok = false;
        spdlog::error(
            "strategy file audit write failed | strategy={} actor={} action={} path=\"{}\" "
            "error=\"{}\"",
            row.strategy_id, row.actor, row.action, row.path, e.what());
    }
    const std::string sha = row.sha256.has_value() ? *row.sha256 : std::string{"-"};
    const std::string size = row.size.has_value() ? std::to_string(*row.size) : std::string{"-"};
    if (row.result == "ok") {
        spdlog::info(
            "strategy file audit | strategy={} actor={} action={} path=\"{}\" size={} sha256={} "
            "result=ok",
            row.strategy_id, row.actor, row.action, row.path, size, sha);
    } else {
        spdlog::warn(
            "strategy file audit | strategy={} actor={} action={} path=\"{}\" size={} sha256={} "
            "result=failed reason=\"{}\"",
            row.strategy_id, row.actor, row.action, row.path, size, sha, row.reason);
    }
    return db_ok;
}

std::optional<StrategyFileBackupRow> create_strategy_version_snapshot(
    Repository& repo,
    const std::filesystem::path& backup_root,
    const std::string& strategy_id,
    const std::string& original_path,
    const std::filesystem::path& source_path,
    const std::string& actor,
    const std::string& action,
    const StrategyFileRetentionConfig& retention,
    int64_t now_ms) {
    if (retention.max_versions_per_file <= 0) {
        return std::nullopt;
    }
    if (!is_valid_backup_segment(strategy_id)) {
        spdlog::error(
            "strategy version snapshot rejected | strategy={} reason=\"invalid strategy id\"",
            strategy_id);
        return std::nullopt;
    }
    std::error_code status_ec;
    if (std::filesystem::symlink_status(source_path, status_ec).type() !=
        std::filesystem::file_type::regular) {
        spdlog::error(
            "strategy version snapshot source is not a regular file | strategy={} path=\"{}\"",
            strategy_id, source_path.string());
        return std::nullopt;
    }

    const int64_t retention_days = std::max(0, retention.version_retention_days);
    StrategyFileBackupRow row;
    row.strategy_id = strategy_id;
    row.kind = "version";
    row.original_path = original_path;
    row.size = 0;
    row.actor = actor;
    row.action = action;
    row.created_at = now_ms;
    row.expires_at = now_ms + retention_days * kStrategyFileRetentionDayMs;
    row.state = "active";

    int64_t backup_id = 0;
    try {
        backup_id = repo.insert_strategy_file_backup(row);
    } catch (const std::exception& e) {
        spdlog::error("strategy version snapshot insert failed | strategy={} error=\"{}\"",
                      strategy_id, e.what());
        return std::nullopt;
    }
    row.id = backup_id;

    const BackupWriteOutcome outcome =
        write_backup_content(repo, backup_root, strategy_id, backup_id, source_path,
                             /*is_directory=*/false);
    if (!outcome.ok) {
        spdlog::error(
            "strategy version snapshot failed | strategy={} original_path=\"{}\" error=\"{}\"",
            strategy_id, original_path, outcome.error);
        return std::nullopt;
    }
    row.backup_path = strategy_backup_rel_path(strategy_id, backup_id);
    row.size = outcome.size;
    row.sha256 = outcome.sha256;

    // 超量截断：保留最新 max_versions_per_file 个活跃版本，其余删内容后标 purged。
    try {
        const auto versions = repo.list_strategy_file_versions(strategy_id, original_path);
        const auto keep = static_cast<std::size_t>(retention.max_versions_per_file);
        for (std::size_t i = keep; i < versions.size(); ++i) {
            const StrategyFileBackupRow& stale = versions[i];
            if (!remove_strategy_backup_content(backup_root, stale)) {
                spdlog::warn("strategy version truncate remove content failed | strategy={} id={}",
                             strategy_id, stale.id);
                continue;
            }
            try {
                if (!repo.mark_strategy_file_backup_purged(stale.id)) {
                    spdlog::warn("strategy version truncate mark purged failed | strategy={} id={}",
                                 strategy_id, stale.id);
                }
            } catch (const std::exception& e) {
                spdlog::error(
                    "strategy version truncate mark purged failed | strategy={} id={} error=\"{}\"",
                    strategy_id, stale.id, e.what());
            }
        }
    } catch (const std::exception& e) {
        spdlog::error(
            "strategy version truncate failed | strategy={} original_path=\"{}\" error=\"{}\"",
            strategy_id, original_path, e.what());
    }
    return row;
}

StrategyTrashBackupResult create_strategy_trash_backup(Repository& repo,
                                                       const std::filesystem::path& backup_root,
                                                       const std::string& strategy_id,
                                                       const std::string& original_path,
                                                       const std::filesystem::path& source_path,
                                                       bool is_directory,
                                                       const std::string& actor,
                                                       const std::string& action,
                                                       const StrategyFileRetentionConfig& retention,
                                                       int64_t now_ms) {
    StrategyTrashBackupResult result;
    if (!is_valid_backup_segment(strategy_id)) {
        result.error = "invalid strategy id";
        spdlog::error("strategy trash backup rejected | strategy={} reason=\"invalid strategy id\"",
                      strategy_id);
        return result;
    }
    std::error_code status_ec;
    const auto expected_type =
        is_directory ? std::filesystem::file_type::directory : std::filesystem::file_type::regular;
    if (std::filesystem::symlink_status(source_path, status_ec).type() != expected_type) {
        result.error =
            is_directory ? "trash source is not a directory" : "trash source is not a regular file";
        spdlog::error(
            "strategy trash backup source type mismatch | strategy={} path=\"{}\" is_directory={}",
            strategy_id, source_path.string(), is_directory);
        return result;
    }

    const int64_t retention_days = std::max(0, retention.version_retention_days);
    StrategyFileBackupRow row;
    row.strategy_id = strategy_id;
    row.kind = "trash";
    row.original_path = original_path;
    row.size = 0;
    row.actor = actor;
    row.action = action;
    row.created_at = now_ms;
    row.expires_at = now_ms + retention_days * kStrategyFileRetentionDayMs;
    row.state = "active";

    int64_t backup_id = 0;
    try {
        backup_id = repo.insert_strategy_file_backup(row);
    } catch (const std::exception& e) {
        result.error = "insert backup metadata failed";
        spdlog::error("strategy trash backup insert failed | strategy={} error=\"{}\"", strategy_id,
                      e.what());
        return result;
    }

    const BackupWriteOutcome outcome =
        write_backup_content(repo, backup_root, strategy_id, backup_id, source_path, is_directory);
    if (!outcome.ok) {
        result.error = outcome.error;
        spdlog::error(
            "strategy trash backup failed | strategy={} original_path=\"{}\" error=\"{}\"",
            strategy_id, original_path, outcome.error);
        return result;
    }
    result.ok = true;
    result.backup_id = backup_id;
    result.size = outcome.size;
    result.sha256 = outcome.sha256;
    return result;
}

StrategyRestoreResult restore_strategy_file_backup(Repository& repo,
                                                   const std::filesystem::path& backup_root,
                                                   const StrategyFileBackupRow& row,
                                                   const std::filesystem::path& target_path,
                                                   int64_t now_ms) {
    StrategyRestoreResult result;
    if (row.state != "active") {
        result.status = StrategyRestoreStatus::NotActive;
        result.error = "backup is not active";
        return result;
    }
    if (path_exists_no_follow(target_path)) {
        result.status = StrategyRestoreStatus::TargetExists;
        result.error = "restore target already exists";
        return result;
    }
    const auto content = resolve_strategy_backup_content_path(backup_root, row);
    if (!content.has_value() || !path_exists_no_follow(*content)) {
        result.status = StrategyRestoreStatus::BackupMissing;
        result.error = "backup content missing";
        return result;
    }
    std::error_code type_ec;
    const auto content_type = std::filesystem::symlink_status(*content, type_ec).type();
    const bool content_is_directory = content_type == std::filesystem::file_type::directory;
    if (!content_is_directory && content_type != std::filesystem::file_type::regular) {
        result.status = StrategyRestoreStatus::BackupMissing;
        result.error = "backup content has unsupported type";
        return result;
    }
    const StrategyBackupHash hash = content_is_directory ? strategy_backup_hash_directory(*content)
                                                         : strategy_backup_hash_file(*content);
    if (!hash.ok) {
        if (!path_exists_no_follow(*content)) {
            result.status = StrategyRestoreStatus::BackupMissing;
            result.error = "backup content missing";
        } else {
            result.status = StrategyRestoreStatus::Corrupt;
            result.error = "backup content could not be hashed";
        }
        return result;
    }
    if (hash.size != row.size || hash.sha256 != row.sha256) {
        result.status = StrategyRestoreStatus::Corrupt;
        result.error = "backup content checksum mismatch";
        return result;
    }

    const std::filesystem::path temp_path =
        target_path.parent_path() / make_temp_name(".dzweb-restore-");
    std::error_code copy_ec;
    bool copied = false;
    if (content_is_directory) {
        std::filesystem::copy(
            *content, temp_path,
            std::filesystem::copy_options::recursive | std::filesystem::copy_options::copy_symlinks,
            copy_ec);
        copied = !copy_ec;
    } else {
        copied = copy_regular_file_preserving_mode(*content, temp_path, copy_ec);
    }
    if (!copied) {
        remove_path_best_effort(temp_path);
        result.status = StrategyRestoreStatus::WriteFailed;
        result.error = "write restore target failed: " + copy_ec.message();
        return result;
    }
    std::error_code rename_ec;
    std::filesystem::rename(temp_path, target_path, rename_ec);
    if (rename_ec) {
        remove_path_best_effort(temp_path);
        result.status = StrategyRestoreStatus::WriteFailed;
        result.error = "rename restore target failed: " + rename_ec.message();
        return result;
    }

    bool marked = false;
    try {
        marked = repo.mark_strategy_file_backup_restored(row.id, now_ms);
    } catch (const std::exception& e) {
        spdlog::error("strategy file restore mark restored failed | id={} error=\"{}\"", row.id,
                      e.what());
    }
    if (!marked) {
        // 保持失败路径「不改 target、不改状态」：目标此前不存在，回滚掉刚写入的目标。
        remove_path_best_effort(target_path);
        spdlog::error(
            "strategy file restore mark restored failed | id={} strategy={} reason=\"mark "
            "restored failed\"",
            row.id, row.strategy_id);
        result.status = StrategyRestoreStatus::WriteFailed;
        result.error = "mark backup restored failed";
        return result;
    }
    if (!remove_strategy_backup_content(backup_root, row)) {
        spdlog::warn("strategy file restore delete backup content failed | id={} strategy={}",
                     row.id, row.strategy_id);
    }
    result.status = StrategyRestoreStatus::Ok;
    result.error.clear();
    return result;
}

bool remove_strategy_backup_content(const std::filesystem::path& backup_root,
                                    const StrategyFileBackupRow& row) {
    const auto content = resolve_strategy_backup_content_path(backup_root, row);
    if (!content.has_value()) {
        return false;
    }
    std::error_code status_ec;
    const auto type = std::filesystem::symlink_status(*content, status_ec).type();
    if (type == std::filesystem::file_type::not_found) {
        return true;
    }
    std::error_code remove_ec;
    if (type == std::filesystem::file_type::directory) {
        std::filesystem::remove_all(*content, remove_ec);
    } else {
        std::filesystem::remove(*content, remove_ec);
    }
    if (remove_ec) {
        spdlog::warn("failed to remove strategy file backup content | path=\"{}\" error=\"{}\"",
                     content->string(), remove_ec.message());
        return false;
    }
    return true;
}

StrategyFileMaintenanceResult run_strategy_file_maintenance(
    Repository& repo,
    const std::filesystem::path& backup_root,
    const StrategyFileRetentionConfig& retention,
    const std::vector<std::pair<std::string, std::filesystem::path>>& strategy_roots,
    int64_t now_ms,
    int64_t temp_ttl_ms) {
    StrategyFileMaintenanceResult result;

    // 1. 审计保留期清理（days<=0 防御性跳过）。
    if (retention.audit_retention_days > 0) {
        const int64_t cutoff = now_ms - static_cast<int64_t>(retention.audit_retention_days) *
                                            kStrategyFileRetentionDayMs;
        try {
            result.purged_audit_rows = repo.purge_strategy_file_audit_before(cutoff);
        } catch (const std::exception& e) {
            spdlog::error("strategy file maintenance audit purge failed | error=\"{}\"", e.what());
        }
    }

    // 2. 过期备份：删内容 → mark purged。
    try {
        const auto expired = repo.list_expired_strategy_file_backups(now_ms);
        for (const StrategyFileBackupRow& row : expired) {
            if (!remove_strategy_backup_content(backup_root, row)) {
                spdlog::warn(
                    "strategy file maintenance skip expired backup | id={} strategy={} "
                    "reason=\"remove content failed\"",
                    row.id, row.strategy_id);
                continue;
            }
            if (repo.mark_strategy_file_backup_purged(row.id)) {
                ++result.purged_backups;
            } else {
                spdlog::warn("strategy file maintenance mark purged failed | id={} strategy={}",
                             row.id, row.strategy_id);
            }
        }
    } catch (const std::exception& e) {
        spdlog::error("strategy file maintenance expired purge failed | error=\"{}\"", e.what());
    }

    // 3. 超量版本：按 (strategy_id, original_path) 分组保留最新 max_versions_per_file 个。
    try {
        const auto versions = repo.list_all_active_strategy_file_versions();
        const auto keep = retention.max_versions_per_file > 0
                              ? static_cast<std::size_t>(retention.max_versions_per_file)
                              : std::size_t{0};
        std::string current_key;
        bool has_key = false;
        std::size_t kept = 0;
        for (const StrategyFileBackupRow& row : versions) {
            std::string key = row.strategy_id;
            key.push_back('\0');
            key += row.original_path;
            if (!has_key || key != current_key) {
                current_key = std::move(key);
                has_key = true;
                kept = 0;
            }
            if (kept < keep) {
                ++kept;
                continue;
            }
            if (!remove_strategy_backup_content(backup_root, row)) {
                spdlog::warn(
                    "strategy file maintenance skip version purge | id={} strategy={} "
                    "reason=\"remove content failed\"",
                    row.id, row.strategy_id);
                continue;
            }
            if (repo.mark_strategy_file_backup_purged(row.id)) {
                ++result.purged_backups;
            } else {
                spdlog::warn(
                    "strategy file maintenance mark version purged failed | id={} strategy={}",
                    row.id, row.strategy_id);
            }
        }
    } catch (const std::exception& e) {
        spdlog::error("strategy file maintenance version purge failed | error=\"{}\"", e.what());
    }

    // 4. 临时文件清理：备份根与各策略工作区，按名字前缀 + mtime 清理过期项。
    const int64_t cutoff_ms = now_ms - temp_ttl_ms;
    cleanup_temp_entries(backup_root, &is_backup_root_temp_name, cutoff_ms,
                         result.removed_temp_files);
    for (const auto& root_entry : strategy_roots) {
        cleanup_temp_entries(root_entry.second, &is_strategy_root_temp_name, cutoff_ms,
                             result.removed_temp_files);
    }
    return result;
}

struct StrategyFileMaintenance::Impl {
    Impl(std::shared_ptr<Repository> repo,
         std::filesystem::path backup_root,
         StrategyFileRetentionConfig retention,
         StrategyFileMaintenance::RootsProvider roots_provider,
         std::chrono::milliseconds interval)
        : repo_(std::move(repo)),
          backup_root_(std::move(backup_root)),
          retention_(retention),
          roots_provider_(std::move(roots_provider)),
          interval_(interval) {}

    StrategyFileMaintenanceResult run_once() {
        std::vector<std::pair<std::string, std::filesystem::path>> roots;
        try {
            if (roots_provider_) {
                roots = roots_provider_();
            }
        } catch (const std::exception& e) {
            spdlog::error("strategy file maintenance roots provider failed | error=\"{}\"",
                          e.what());
        }
        if (!repo_) {
            return {};
        }
        try {
            return run_strategy_file_maintenance(*repo_, backup_root_, retention_, roots,
                                                 current_epoch_ms());
        } catch (const std::exception& e) {
            spdlog::error("strategy file maintenance run failed | error=\"{}\"", e.what());
            return {};
        }
    }

    void start() {
        std::scoped_lock lk(mutex_);
        if (worker_.joinable()) {
            return;
        }
        stop_requested_ = false;
        worker_ = std::thread([this] { worker_loop(); });
    }

    void stop() {
        {
            std::scoped_lock lk(mutex_);
            stop_requested_ = true;
        }
        cv_.notify_all();
        std::thread to_join;
        {
            std::scoped_lock lk(mutex_);
            if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) {
                to_join = std::move(worker_);
            }
        }
        if (to_join.joinable()) {
            to_join.join();
        }
    }

    void worker_loop() {
        while (true) {
            try {
                run_once();
            } catch (const std::exception& e) {
                spdlog::error("strategy file maintenance run failed | error=\"{}\"", e.what());
            } catch (...) {
                spdlog::error("strategy file maintenance run failed | error=\"unknown exception\"");
            }
            std::unique_lock lk(mutex_);
            if (cv_.wait_for(lk, interval_, [this] { return stop_requested_; })) {
                return;
            }
        }
    }

    std::shared_ptr<Repository> repo_;
    std::filesystem::path backup_root_;
    StrategyFileRetentionConfig retention_;
    StrategyFileMaintenance::RootsProvider roots_provider_;
    std::chrono::milliseconds interval_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool stop_requested_ = false;
    std::thread worker_;
};

StrategyFileMaintenance::StrategyFileMaintenance(std::shared_ptr<Repository> repo,
                                                 std::filesystem::path backup_root,
                                                 StrategyFileRetentionConfig retention,
                                                 RootsProvider roots_provider,
                                                 std::chrono::milliseconds interval)
    : impl_(std::make_unique<Impl>(std::move(repo),
                                   std::move(backup_root),
                                   retention,
                                   std::move(roots_provider),
                                   interval)) {}

StrategyFileMaintenance::~StrategyFileMaintenance() {
    if (impl_) {
        impl_->stop();
    }
}

void StrategyFileMaintenance::start() { impl_->start(); }

void StrategyFileMaintenance::stop() { impl_->stop(); }

StrategyFileMaintenanceResult StrategyFileMaintenance::run_once() { return impl_->run_once(); }

}  // namespace dztrader::webui
