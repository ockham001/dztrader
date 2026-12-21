#include "strategy_files.h"

#include "log_service.h"

#include <dztrader/platform/strategy_register.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <format>
#include <string>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <sys/types.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace dztrader::webui {
namespace {

/// 有效工作目录：登记 work_dir；缺失时回退 exe 父目录（契约 rest §2.14，兼容旧配置）。
std::filesystem::path effective_work_dir(const nlohmann::json& config) {
    const std::string work_dir = strategy_json_string(config, "work_dir");
    if (!work_dir.empty()) {
        return std::filesystem::path(work_dir);
    }
    const std::string exe = strategy_json_string(config, "exe");
    if (!exe.empty()) {
        return std::filesystem::path(exe).parent_path();
    }
    return {};
}

/// 相对路径按有效工作目录解析（绝对路径原样返回）。
std::filesystem::path resolve_against_work_dir(const nlohmann::json& config,
                                               const std::string& raw) {
    const std::filesystem::path raw_path(raw);
    if (raw_path.is_absolute()) {
        return raw_path;
    }
    const auto work_dir = effective_work_dir(config);
    if (work_dir.empty()) {
        return raw_path;
    }
    return work_dir / raw_path;
}

/// 解析登记文件字段并完成边界校验（`..` / 系统配置 / 入口文件统一委托 platform）。
StrategyPathResult resolve_file_field(const nlohmann::json& config,
                                      const char* field,
                                      bool is_entry,
                                      const std::filesystem::path& configs_dir) {
    const std::string raw = strategy_json_string(config, field);
    if (raw.empty()) {
        return {StrategyPathStatus::NotRegistered, {}};
    }
    // entry_source 读 exe 自身：不传 exe_path（避免“指向入口文件”判定），但仍校验系统配置。
    const std::filesystem::path effective_dir =
        is_entry ? std::filesystem::path() : effective_work_dir(config);
    const std::filesystem::path exe_path =
        is_entry ? std::filesystem::path()
                 : std::filesystem::path(strategy_json_string(config, "exe"));
    if (platform::validate_strategy_path_field(field, raw, effective_dir, exe_path, configs_dir)
            .has_value()) {
        return {StrategyPathStatus::Forbidden, {}};
    }
    const std::filesystem::path resolved =
        is_entry ? std::filesystem::path(raw) : resolve_against_work_dir(config, raw);
    const auto normalized = platform::normalize_strategy_path(resolved);
    if (normalized.empty()) {
        return {StrategyPathStatus::NotRegistered, {}};
    }
    return {StrategyPathStatus::Ok, normalized};
}

/// FNV-1a 64 位内容哈希（etag 派生用）。
std::uint64_t fnv1a_64(std::string_view content, std::uint64_t seed = 14695981039346656037ULL) {
    std::uint64_t hash = seed;
    for (const unsigned char c : content) {
        hash ^= static_cast<std::uint64_t>(c);
        hash *= 1099511628211ULL;
    }
    return hash;
}

}  // namespace

std::string strategy_json_string(const nlohmann::json& obj, const char* key) {
    const auto it = obj.find(key);
    return it != obj.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::optional<StrategyFileKind> parse_strategy_file_kind(const std::string& kind) {
    if (kind == "entry_source") {
        return StrategyFileKind::EntrySource;
    }
    if (kind == "config") {
        return StrategyFileKind::Config;
    }
    if (kind == "readme") {
        return StrategyFileKind::Readme;
    }
    return std::nullopt;
}

bool strategy_log_target_within_dir(const std::filesystem::path& target,
                                    const std::filesystem::path& logs_dir) {
    if (target.empty() || logs_dir.empty()) {
        return false;
    }
    const auto target_norm = platform::normalize_strategy_path(target);
    const auto dir_norm = platform::normalize_strategy_path(logs_dir);
    if (target_norm.empty() || dir_norm.empty() || target_norm == dir_norm) {
        return false;
    }
    return platform::path_within(target_norm, dir_norm);
}

StrategyPathResult resolve_strategy_file_path(const nlohmann::json& config,
                                              StrategyFileKind kind,
                                              const std::filesystem::path& configs_dir) {
    switch (kind) {
        case StrategyFileKind::EntrySource:
            return resolve_file_field(config, "exe", /*is_entry=*/true, configs_dir);
        case StrategyFileKind::Config:
            return resolve_file_field(config, "config_path", /*is_entry=*/false, configs_dir);
        case StrategyFileKind::Readme:
            return resolve_file_field(config, "readme_path", /*is_entry=*/false, configs_dir);
    }
    return {StrategyPathStatus::NotRegistered, {}};
}

StrategyPathResult resolve_strategy_logs_dir_path(const nlohmann::json& config,
                                                  const std::filesystem::path& configs_dir) {
    const std::string raw = strategy_json_string(config, "logs_dir");
    if (raw.empty()) {
        return {StrategyPathStatus::NotRegistered, {}};
    }
    const auto work_dir = effective_work_dir(config);
    const std::filesystem::path exe_path(strategy_json_string(config, "exe"));
    if (platform::validate_strategy_path_field("logs_dir", raw, work_dir, exe_path, configs_dir)
            .has_value()) {
        return {StrategyPathStatus::Forbidden, {}};
    }
    const std::filesystem::path raw_path(raw);
    const std::filesystem::path resolved =
        raw_path.is_absolute() ? raw_path : (work_dir.empty() ? raw_path : work_dir / raw_path);
    const auto normalized = platform::normalize_strategy_path(resolved);
    if (normalized.empty()) {
        return {StrategyPathStatus::NotRegistered, {}};
    }
    return {StrategyPathStatus::Ok, normalized};
}

bool is_valid_strategy_log_name(const std::string& name) {
    if (name.empty() || name == "." || name == "..") {
        return false;
    }
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos ||
        name.find('\0') != std::string::npos) {
        return false;
    }
    return name.size() >= 4 && name.ends_with(".log");
}

std::string derive_strategy_file_etag(std::uint64_t size,
                                      std::int64_t mtime_sec,
                                      std::int64_t mtime_nsec,
                                      std::string_view content) {
    std::uint64_t hash = fnv1a_64(content);
    auto mix = [&hash](std::uint64_t value) {
        hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
    };
    mix(size);
    mix(static_cast<std::uint64_t>(mtime_sec));
    mix(static_cast<std::uint64_t>(mtime_nsec));
    return std::format("{:016x}", hash);
}

StrategyFileReadResult read_strategy_file(const std::filesystem::path& normalized_path,
                                          StrategyFileKind kind) {
    StrategyFileReadResult result;
    if (normalized_path.empty()) {
        return result;
    }

#if defined(_WIN32)
    const int fd = ::_wopen(normalized_path.c_str(), _O_RDONLY | _O_BINARY);
    if (fd < 0) {
        return result;
    }
    struct _stat64 file_stat{};
    if (::_fstat64(fd, &file_stat) != 0) {
        ::_close(fd);
        return result;
    }
    if ((file_stat.st_mode & _S_IFMT) != _S_IFREG) {
        ::_close(fd);
        return result;
    }
    const std::uint64_t file_size =
        file_stat.st_size > 0 ? static_cast<std::uint64_t>(file_stat.st_size) : 0;
    const std::int64_t mtime_sec = static_cast<std::int64_t>(file_stat.st_mtime);
    const std::int64_t mtime_nsec = 0;
#else
    struct stat pre_stat{};
    if (::stat(normalized_path.c_str(), &pre_stat) != 0) {
        return result;
    }
    // 先确认普通文件，避免对 FIFO 等特殊文件执行 open 阻塞；O_NONBLOCK 再兜底替换竞态。
    if (!S_ISREG(pre_stat.st_mode)) {
        return result;
    }
    const int fd = ::open(normalized_path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        return result;
    }
    struct stat file_stat{};
    if (::fstat(fd, &file_stat) != 0) {
        ::close(fd);
        return result;
    }
    if (!S_ISREG(file_stat.st_mode) || file_stat.st_dev != pre_stat.st_dev ||
        file_stat.st_ino != pre_stat.st_ino) {
        ::close(fd);
        return result;
    }
    const std::uint64_t file_size =
        file_stat.st_size > 0 ? static_cast<std::uint64_t>(file_stat.st_size) : 0;
    const std::int64_t mtime_sec = static_cast<std::int64_t>(file_stat.st_mtim.tv_sec);
    const std::int64_t mtime_nsec = static_cast<std::int64_t>(file_stat.st_mtim.tv_nsec);
#endif

    constexpr std::size_t kRejectThreshold = kStrategyFileReadLimit + 1;
    constexpr std::size_t kChunkSize = 64 * 1024;
    const std::size_t reserve_size = static_cast<std::size_t>(
        (std::min)(file_size, static_cast<std::uint64_t>(kRejectThreshold)));
    std::string content;
    content.reserve(reserve_size);

    char buffer[kChunkSize];
    bool read_ok = true;
    while (content.size() < kRejectThreshold) {
        const std::size_t remaining = kRejectThreshold - content.size();
        const std::size_t want = (std::min)(kChunkSize, remaining);
#if defined(_WIN32)
        const int n = ::_read(fd, buffer, static_cast<unsigned int>(want));
#else
        const ssize_t n = ::read(fd, buffer, want);
#endif
        if (n < 0) {
#if !defined(_WIN32)
            if (errno == EINTR) {
                continue;
            }
#endif
            read_ok = false;
            break;
        }
        if (n == 0) {
            break;
        }
        content.append(buffer, static_cast<std::size_t>(n));
    }
#if defined(_WIN32)
    ::_close(fd);
#else
    ::close(fd);
#endif
    if (!read_ok) {
        return result;
    }

    const bool over_limit = content.size() > kStrategyFileReadLimit;
    if (over_limit && kind == StrategyFileKind::Config) {
        result.status = StrategyFileReadStatus::TooLarge;
        return result;
    }
    if (over_limit) {
        content.resize(kStrategyFileReadLimit);
        result.truncated = true;
    }
    result.status = StrategyFileReadStatus::Ok;
    result.content = std::move(content);
    if (kind == StrategyFileKind::Config) {
        result.etag = derive_strategy_file_etag(static_cast<std::uint64_t>(result.content.size()),
                                                mtime_sec, mtime_nsec, result.content);
    }
    return result;
}

std::vector<StrategyLogEntry> list_strategy_logs(const std::filesystem::path& normalized_logs_dir) {
    std::vector<StrategyLogEntry> entries;
    if (normalized_logs_dir.empty()) {
        return entries;
    }
    std::error_code ec;
    for (std::filesystem::directory_iterator it(normalized_logs_dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        const auto& entry = *it;
        const std::string name = entry.path().filename().string();
        if (name.size() < 4 || !name.ends_with(".log")) {
            continue;
        }
        std::error_code sec;
        const auto status = std::filesystem::symlink_status(entry.path(), sec);
        if (sec || status.type() != std::filesystem::file_type::regular) {
            continue;  // 仅普通文件（symlink_status 排除符号链接）
        }
        std::error_code fec;
        const auto size = std::filesystem::file_size(entry.path(), fec);
        if (fec) {
            continue;
        }
        std::error_code tec;
        const auto ftime = std::filesystem::last_write_time(entry.path(), tec);
        if (tec) {
            continue;
        }
        entries.push_back(StrategyLogEntry{name, size, LogService::format_file_time(ftime)});
    }
    std::sort(entries.begin(), entries.end(),
              [](const StrategyLogEntry& lhs, const StrategyLogEntry& rhs) {
                  return lhs.name < rhs.name;
              });
    return entries;
}

}  // namespace dztrader::webui
