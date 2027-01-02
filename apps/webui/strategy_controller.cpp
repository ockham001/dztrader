#include "strategy_controller.h"

#include "strategy_config.h"
#include "strategy_file_audit.h"
#include "strategy_files.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <dztrader/core/path.h>
#include <dztrader/io/strategy_io_limit.h>
#include <dztrader/platform/strategy_register.h>
#include <magic_enum/magic_enum.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <system_error>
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

/// 预校验 code → 契约 rest §2.14 错误表的人类可读 error 文本。
std::string strategy_error_message(const std::string& code) {
    if (code == "invalid_strategy_id") {
        return "invalid strategy id";
    }
    if (code == "invalid_strategy_entry") {
        return "invalid strategy entry";
    }
    if (code == "entry_not_executable") {
        return "entry not executable";
    }
    if (code == "md_source_not_registered") {
        return "md source not registered";
    }
    if (code == "python_not_executable") {
        return "python not executable";
    }
    return "invalid strategy entry";
}

/// 取目标策略条目的配置（category=="strategy" 唯一判据）；非策略或不存在返回 nullopt。
std::optional<nlohmann::json> strategy_target_config(const ProcessMirror* mirror,
                                                     const std::string& id) {
    if (mirror == nullptr) {
        return std::nullopt;
    }
    const auto config = mirror->get_process_config(id);
    if (!config.has_value() || !platform::is_strategy_process_config(*config)) {
        return std::nullopt;
    }
    return config;
}

/// 目标是否为进程镜像中已注册的策略条目（category=="strategy" 唯一判据）。
bool is_strategy_target(const ProcessMirror* mirror, const std::string& id) {
    return strategy_target_config(mirror, id).has_value();
}

/// 目标进程实时 state（契约 rest §2.14）：status 缺失 / 非对象 / state 缺失或非字符串
/// 一律按 "Stopped"；strategy_item_json / save_config / console_input 三处共用。
std::string strategy_status_state(const ProcessMirror* mirror, const std::string& id) {
    if (mirror != nullptr) {
        if (const auto status = mirror->get_status_json(id);
            status.has_value() && status->is_object()) {
            if (const auto it = status->find("state"); it != status->end() && it->is_string()) {
                return it->get<std::string>();
            }
        }
    }
    return "Stopped";
}

/// 组装 GET /api/strategies 的单个 item：配置字段（不含 display_name）+ 实时状态字段。
nlohmann::json strategy_item_json(const std::string& name,
                                  const nlohmann::json& config,
                                  const ProcessMirror* mirror) {
    nlohmann::json item = nlohmann::json::object();
    item["category"] = "strategy";
    // name 即 process_config 镜像 key（master 只写入由 exe 派生的策略 ID，契约 rest §2.14）。
    item["name"] = name;
    const std::string exe = strategy_json_string(config, "exe");
    item["exe"] = exe;
    // kind 为派生值（契约 rest §2.14）：镜像配置是 master 写入的权威值（携带派生 kind）；
    // 镜像缺失/非字符串/空时由 exe 兜底派生，避免输出空 kind。
    std::string kind = strategy_json_string(config, "kind");
    if (kind.empty()) {
        kind = platform::infer_strategy_kind(exe);
    }
    item["kind"] = kind;
    item["md_source"] = strategy_json_string(config, "md_source");
    item["work_dir"] = strategy_json_string(config, "work_dir");

    const auto args_it = config.find("args");
    item["args"] = args_it != config.end() ? *args_it : nlohmann::json::array();
    const auto env_it = config.find("env");
    item["env"] = env_it != config.end() ? *env_it : nlohmann::json::object();
    const auto restart_it = config.find("restart");
    item["restart"] =
        restart_it != config.end()
            ? *restart_it
            : nlohmann::json{{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}};
    const auto enabled_it = config.find("enabled");
    item["enabled"] =
        (enabled_it != config.end() && enabled_it->is_boolean()) ? enabled_it->get<bool>() : false;
    for (const char* field : {"python", "config_path", "readme_path", "logs_dir"}) {
        const auto it = config.find(field);
        if (it != config.end() && !it->is_null()) {
            item[field] = *it;
        }
    }

    // 实时状态：取 process_status 镜像；无条目时默认 Stopped / pid=0 /
    // restart_pending=false / message=""（契约 rest §2.14）。
    item["state"] = strategy_status_state(mirror, name);
    item["pid"] = 0;
    item["restart_pending"] = false;
    item["message"] = "";
    if (mirror != nullptr) {
        if (const auto status = mirror->get_status_json(name);
            status.has_value() && status->is_object()) {
            if (status->contains("pid") && (*status)["pid"].is_number_integer()) {
                item["pid"] = (*status)["pid"];
            }
            if (status->contains("restart_pending") && (*status)["restart_pending"].is_boolean()) {
                item["restart_pending"] = (*status)["restart_pending"].get<bool>();
            }
            if (status->contains("message") && (*status)["message"].is_string()) {
                item["message"] = (*status)["message"].get<std::string>();
            }
        }
    }
    return item;
}

/// 策略控制台保留配置四字段（契约 rest §2.14 / 契约 process「strategy_console 配置段」）：
/// 全部必填且为正整数；bool / float / string / null / ≤0 / 缺字段均非法。
constexpr const char* kConsoleConfigFields[] = {"max_rows_per_strategy", "max_age_days",
                                                "max_total_rows", "cleanup_interval_sec"};

/// 从 PUT /api/strategy-console/config 请求体提取全量四字段对象。
/// 仅提取四字段（忽略额外键）；任一字段缺失、非整数、≤0 或超 INT_MAX 返回 false
/// （与 master 四字段 int 上限一致，避免明显非法值先 200 再经 WS 异步拒绝）。
bool extract_console_config(const nlohmann::json& body, nlohmann::json& out) {
    out = nlohmann::json::object();
    for (const char* key : kConsoleConfigFields) {
        const auto it = body.find(key);
        if (it == body.end() || !it->is_number_integer()) {
            return false;
        }
        if (it->is_number_unsigned()) {
            const auto value = it->get<uint64_t>();
            if (value == 0 || value > static_cast<uint64_t>(std::numeric_limits<int>::max())) {
                return false;
            }
            out[key] = static_cast<int64_t>(value);
        } else {
            const auto value = it->get<int64_t>();
            if (value <= 0 || value > std::numeric_limits<int>::max()) {
                return false;
            }
            out[key] = value;
        }
    }
    return true;
}

/// 策略 `enabled` 字段：非 bool / 缺失按 false（契约 rest §2.14）。
bool strategy_enabled_flag(const nlohmann::json& config) {
    const auto it = config.find("enabled");
    return it != config.end() && it->is_boolean() && it->get<bool>();
}

/// 策略 `restart_pending` 字段：status 缺失 / 非对象 / 字段缺失或非 bool 按 false。
bool strategy_restart_pending_flag(const ProcessMirror* mirror, const std::string& id) {
    if (mirror == nullptr) {
        return false;
    }
    if (const auto status = mirror->get_status_json(id);
        status.has_value() && status->is_object()) {
        if (const auto it = status->find("restart_pending");
            it != status->end() && it->is_boolean()) {
            return it->get<bool>();
        }
    }
    return false;
}

/// 工作区权限状态机（契约 rest §2.14 / ADR 0099 决策 4）：
/// `writable` 当且仅当 `(!enabled && state == "Stopped")` 或
/// `(state == "Crashed" && !restart_pending)`；其余为 `read_only`。
bool strategy_workspace_writable(const nlohmann::json& config,
                                 const ProcessMirror* mirror,
                                 const std::string& id) {
    const bool enabled = strategy_enabled_flag(config);
    const std::string state = strategy_status_state(mirror, id);
    const bool restart_pending = strategy_restart_pending_flag(mirror, id);
    return (!enabled && state == "Stopped") || (state == "Crashed" && !restart_pending);
}

/// 策略条目登记的根内 / 根外路径（规范化后；未登记 / 非法字段为空）。
struct WorkspaceRegisteredPaths {
    std::filesystem::path exe;
    std::filesystem::path config;
    std::filesystem::path readme;
    std::filesystem::path logs;
};

WorkspaceRegisteredPaths collect_registered_paths(const nlohmann::json& config,
                                                  const std::filesystem::path& configs_dir) {
    WorkspaceRegisteredPaths paths;
    const std::string exe = strategy_json_string(config, "exe");
    if (!exe.empty()) {
        paths.exe = platform::normalize_strategy_path(std::filesystem::path(exe));
    }
    const auto config_resolved =
        resolve_strategy_file_path(config, StrategyFileKind::Config, configs_dir);
    if (config_resolved.status == StrategyPathStatus::Ok) {
        paths.config = config_resolved.path;
    }
    const auto readme_resolved =
        resolve_strategy_file_path(config, StrategyFileKind::Readme, configs_dir);
    if (readme_resolved.status == StrategyPathStatus::Ok) {
        paths.readme = readme_resolved.path;
    }
    const auto logs_resolved = resolve_strategy_logs_dir_path(config, configs_dir);
    if (logs_resolved.status == StrategyPathStatus::Ok) {
        paths.logs = logs_resolved.path;
    }
    return paths;
}

bool registered_contains(const WorkspaceRegisteredPaths& paths,
                         const std::filesystem::path& normalized) {
    if (normalized.empty()) {
        return false;
    }
    return normalized == paths.exe || normalized == paths.config || normalized == paths.readme ||
           normalized == paths.logs;
}

/// 规范化路径在根内的根相对 POSIX 路径（根自身为 ""）；根外返回 nullopt。
std::optional<std::string> relative_in_root(const std::filesystem::path& normalized,
                                            const std::filesystem::path& root_norm) {
    if (normalized.empty() || root_norm.empty() || !platform::path_within(normalized, root_norm)) {
        return std::nullopt;
    }
    if (normalized == root_norm) {
        return std::string();
    }
    const auto relative = normalized.lexically_relative(root_norm);
    if (relative.empty()) {
        return std::nullopt;
    }
    return relative.generic_string();
}

nlohmann::json make_shortcut_json(const char* key,
                                  const char* label,
                                  const char* kind,
                                  const std::filesystem::path& target_norm,
                                  const std::filesystem::path& root_norm) {
    nlohmann::json item = nlohmann::json::object();
    item["key"] = key;
    item["label"] = label;
    item["kind"] = kind;
    item["registered"] = true;
    const auto relative = relative_in_root(target_norm, root_norm);
    if (relative.has_value()) {
        item["in_root"] = true;
        item["path"] = *relative;
    } else {
        item["in_root"] = false;
    }
    return item;
}

/// 工作区快捷入口（契约 rest §2.14：仅已登记项出现，entry_source 恒有；根外不返回绝对路径）。
nlohmann::json build_shortcuts_json(const nlohmann::json& config,
                                    const std::filesystem::path& root_norm,
                                    const std::filesystem::path& configs_dir) {
    const auto registered = collect_registered_paths(config, configs_dir);
    nlohmann::json shortcuts = nlohmann::json::array();
    shortcuts.push_back(
        make_shortcut_json("entry_source", "入口源码", "file", registered.exe, root_norm));
    if (!strategy_json_string(config, "config_path").empty()) {
        shortcuts.push_back(
            make_shortcut_json("config", "配置", "file", registered.config, root_norm));
    }
    if (!strategy_json_string(config, "readme_path").empty()) {
        shortcuts.push_back(
            make_shortcut_json("readme", "简介", "file", registered.readme, root_norm));
    }
    if (!strategy_json_string(config, "logs_dir").empty()) {
        shortcuts.push_back(
            make_shortcut_json("logs", "日志", "log_dir", registered.logs, root_norm));
    }
    return shortcuts;
}

struct WorkspaceEntryBuild {
    nlohmann::json json;
    bool regular = false;
    bool text = false;
    StrategyFileProbe probe;
};

/// 组装工作区 / 快捷入口 entry（契约 rest §2.14）：
/// - 目录 / symlink：`editable:false` + `read_only_reason:"not_text"`；
/// - 普通文件 editable / read_only_reason 优先级：入口 exe（`entry_exe`）→ 二进制
///   （`binary`）→ 文本 >1 MiB（`too_large`）→ 只读态（`state_protected`）→ 可编辑
///   （不出现 reason）。
std::optional<WorkspaceEntryBuild> build_workspace_entry(
    const std::filesystem::path& target_norm,
    const std::string& name,
    const std::optional<std::string>& relative_path,
    bool registered,
    bool writable,
    const std::filesystem::path& exe_norm,
    bool with_text_prefix) {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(target_norm, ec);
    if (ec) {
        return std::nullopt;
    }
    const auto type = status.type();
    nlohmann::json entry = nlohmann::json::object();
    entry["name"] = name;
    if (relative_path.has_value()) {
        entry["path"] = *relative_path;
    }
    entry["registered"] = registered;
    if (type == std::filesystem::file_type::symlink) {
        entry["type"] = "symlink";
        entry["editable"] = false;
        entry["read_only_reason"] = "not_text";
        WorkspaceEntryBuild build;
        build.json = std::move(entry);
        return build;
    }
    if (type == std::filesystem::file_type::directory) {
        entry["type"] = "directory";
        entry["editable"] = false;
        entry["read_only_reason"] = "not_text";
        const std::string mtime = format_strategy_file_mtime(target_norm);
        if (!mtime.empty()) {
            entry["mtime"] = mtime;
        }
        WorkspaceEntryBuild build;
        build.json = std::move(entry);
        return build;
    }
    if (type != std::filesystem::file_type::regular) {
        return std::nullopt;
    }
    StrategyFileProbe probe = probe_strategy_regular_file(target_norm, with_text_prefix);
    if (!probe.ok) {
        return std::nullopt;
    }
    const bool is_exe = !exe_norm.empty() && target_norm == exe_norm;
    const bool is_log = name.size() >= 4 && name.ends_with(".log");
    std::string reason;
    bool editable = false;
    if (is_exe) {
        reason = "entry_exe";
    } else if (!probe.is_text) {
        reason = "binary";
    } else if (probe.size > static_cast<std::uint64_t>(kStrategyFileReadLimit)) {
        reason = "too_large";
    } else if (!writable) {
        reason = "state_protected";
    } else {
        editable = true;
    }
    entry["type"] = "file";
    entry["size"] = probe.size;
    entry["mtime"] = format_strategy_file_mtime(target_norm);
    entry["text"] = probe.is_text;
    entry["binary"] = !probe.is_text;
    entry["is_log"] = is_log;
    entry["executable"] = platform::is_executable_file(target_norm);
    entry["editable"] = editable;
    if (!reason.empty()) {
        entry["read_only_reason"] = reason;
    }
    WorkspaceEntryBuild build;
    build.json = std::move(entry);
    build.regular = true;
    build.text = probe.is_text;
    build.probe = std::move(probe);
    return build;
}

/// stat / content 对文本普通文件追加 `etag` / `encoding` / `line_ending`。
void append_text_metadata(nlohmann::json& entry, const StrategyFileProbe& probe) {
    entry["etag"] = strategy_file_etag_from_probe(probe);
    entry["encoding"] = "utf-8";
    entry["line_ending"] =
        std::string(strategy_line_ending_name(detect_strategy_line_ending(probe.text_prefix)));
}

std::string root_directory_name(const std::filesystem::path& root_norm) {
    const std::string name = root_norm.filename().string();
    return name.empty() ? root_norm.string() : name;
}

bool logs_dir_in_system_data(const std::filesystem::path& logs_dir,
                             const std::filesystem::path& configs_dir,
                             const std::filesystem::path& home_dir) {
    return is_strategy_system_data_path(platform::normalize_strategy_path(logs_dir), configs_dir,
                                        home_dir);
}

enum class LogTargetStatus { Ok, NotRegistered, InvalidName, Forbidden };

struct LogTargetLookup {
    LogTargetStatus status = LogTargetStatus::NotRegistered;
    std::filesystem::path target;
};

/// 日志目标预检顺序（契约 rest §2.14）：logs_dir 未登记 404 → name 非法 400 →
/// logs_dir 非法（含系统数据目录）403 → 目标越界 / 系统配置 / 系统数据目录 / 入口文件 403。
LogTargetLookup lookup_log_target(const nlohmann::json& config,
                                  const std::string& name,
                                  const std::filesystem::path& configs_dir,
                                  const std::filesystem::path& home_dir) {
    LogTargetLookup lookup;
    const auto logs_dir = resolve_strategy_logs_dir_path(config, configs_dir);
    if (logs_dir.status == StrategyPathStatus::NotRegistered) {
        lookup.status = LogTargetStatus::NotRegistered;
        return lookup;
    }
    if (!is_valid_strategy_log_name(name)) {
        lookup.status = LogTargetStatus::InvalidName;
        return lookup;
    }
    if (logs_dir.status == StrategyPathStatus::Forbidden ||
        logs_dir_in_system_data(logs_dir.path, configs_dir, home_dir)) {
        lookup.status = LogTargetStatus::Forbidden;
        return lookup;
    }
    const auto target_raw = logs_dir.path / std::filesystem::path(name);
    const auto target_norm = platform::normalize_strategy_path(target_raw);
    const auto dir_norm = platform::normalize_strategy_path(logs_dir.path);
    bool forbidden = target_norm == dir_norm || !platform::path_within(target_norm, dir_norm) ||
                     platform::is_system_config_path(target_norm, configs_dir) ||
                     is_strategy_system_data_path(target_norm, configs_dir, home_dir);
    if (!forbidden) {
        const std::string exe = strategy_json_string(config, "exe");
        forbidden = !exe.empty() &&
                    target_norm == platform::normalize_strategy_path(std::filesystem::path(exe));
    }
    if (forbidden) {
        lookup.status = LogTargetStatus::Forbidden;
        return lookup;
    }
    lookup.status = LogTargetStatus::Ok;
    lookup.target = target_norm;
    return lookup;
}

struct WorkspaceContentQuery {
    bool has_offset = false;
    bool has_limit = false;
    bool has_tail = false;
    std::uint64_t offset = 0;
    std::size_t limit = kStrategyFileReadLimit;
    std::size_t tail = kStrategyLogTailLimit;
};

/// 解析 `GET .../files/content` 查询参数形状：offset 非负十进制、limit/tail 1..1048576、
/// tail 不得与 offset/limit 同时出现；形状非法返回 false（400 `invalid_body`）。
bool parse_workspace_content_query(const drogon::HttpRequestPtr& req, WorkspaceContentQuery& out) {
    const auto& params = req->getParameters();
    std::uint64_t value = 0;
    if (const auto it = params.find("offset"); it != params.end()) {
        if (!parse_strategy_uint64_decimal(it->second, value)) {
            return false;
        }
        out.has_offset = true;
        out.offset = value;
    }
    if (const auto it = params.find("limit"); it != params.end()) {
        if (!parse_strategy_uint64_decimal(it->second, value) || value < 1 ||
            value > static_cast<std::uint64_t>(kStrategyFileSegmentLimit)) {
            return false;
        }
        out.has_limit = true;
        out.limit = static_cast<std::size_t>(value);
    }
    if (const auto it = params.find("tail"); it != params.end()) {
        if (!parse_strategy_uint64_decimal(it->second, value) || value < 1 ||
            value > static_cast<std::uint64_t>(kStrategyFileSegmentLimit)) {
            return false;
        }
        out.has_tail = true;
        out.tail = static_cast<std::size_t>(value);
    }
    if (out.has_tail && (out.has_offset || out.has_limit)) {
        return false;
    }
    return true;
}

/// 解析 upload query `confirm=0|1`：参数缺失 → false，"0" → false，"1" → true；
/// 存在但为空串或其它值 → 形状非法（控制器回 400 `invalid_body`）。
bool parse_upload_confirm_query(const drogon::HttpRequestPtr& req, bool& out) {
    const auto& params = req->getParameters();
    const auto it = params.find("confirm");
    if (it == params.end()) {
        out = false;
        return true;
    }
    if (it->second == "0") {
        out = false;
        return true;
    }
    if (it->second == "1") {
        out = true;
        return true;
    }
    return false;
}

/// 工作区受保护路径判定（基于登记路径集合；契约 rest §2.14 / ADR 0099）：
/// `exe` / 配置 / 简介 / `logs_dir` 自身、`logs_dir` 子树、文件名以 `.log` 结尾；
/// `ancestor_of_registered=true` 时，目标目录为任一登记路径的祖先也算受保护
/// （移动 / 删除目录含登记文件需 confirm）。
bool workspace_path_protected(const WorkspaceRegisteredPaths& paths,
                              const std::filesystem::path& normalized,
                              bool ancestor_of_registered) {
    if (normalized.empty()) {
        return false;
    }
    if (registered_contains(paths, normalized)) {
        return true;
    }
    if (!paths.logs.empty() && platform::path_within(normalized, paths.logs)) {
        return true;
    }
    const std::string name = normalized.filename().string();
    if (name.size() >= 4 && name.ends_with(".log")) {
        return true;
    }
    if (ancestor_of_registered) {
        const std::filesystem::path registered[] = {paths.exe, paths.config, paths.readme,
                                                    paths.logs};
        for (const auto& entry : registered) {
            if (!entry.empty() && entry != normalized && platform::path_within(entry, normalized)) {
                return true;
            }
        }
    }
    return false;
}

/// 写占用的纯路径计算（IO 线程同步阶段，不做存在性 / 符号链接检查）：
/// 结构合法、在根内且不落系统数据目录时返回目标 normalized；否则 nullopt（不占锁，
/// 由 worker 按预检顺序返回 400 / 403 / 404）。
std::optional<std::filesystem::path> pure_workspace_write_target(
    const nlohmann::json& config,
    const std::string& raw_path,
    const std::filesystem::path& configs_dir,
    const std::filesystem::path& home_dir) {
    if (raw_path.empty()) {
        return std::nullopt;
    }
    const auto validated = validate_strategy_relative_path(raw_path);
    if (!validated.has_value() || validated->empty()) {
        return std::nullopt;
    }
    const auto root = strategy_workspace_root(config);
    if (root.empty()) {
        return std::nullopt;
    }
    const auto normalized =
        platform::normalize_strategy_path(root / std::filesystem::path(*validated));
    if (normalized.empty() || !platform::path_within(normalized, root) ||
        is_strategy_system_data_path(normalized, configs_dir, home_dir) ||
        platform::is_system_config_path(normalized, configs_dir)) {
        return std::nullopt;
    }
    return normalized;
}

/// 以 O_CREAT|O_EXCL 新建空文件：0 成功、1 目标已存在、-1 其它失败（errno 可用）。
int create_empty_file_exclusive(const std::filesystem::path& target) {
#if defined(_WIN32)
    const int fd =
        ::_wopen(target.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
    if (fd >= 0) {
        ::_close(fd);
        return 0;
    }
#else
    const int fd = ::open(target.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd >= 0) {
        ::close(fd);
        return 0;
    }
#endif
    return errno == EEXIST ? 1 : -1;
}

/// 应用层写占用 guard：release 幂等（原子交换），保证成功 / 超时 / 失败只释放一次。
struct WriteLockGuard {
    StrategyWritePathLocks* locks = nullptr;
    std::vector<std::filesystem::path> paths;
    std::atomic<bool> released{false};

    void release() {
        if (locks == nullptr || paths.empty()) {
            return;
        }
        if (released.exchange(true)) {
            return;
        }
        locks->release(paths);
    }
};

/// 当前 epoch 毫秒（审计 ts / 备份 created_at / expires_at 统一毫秒）。
std::int64_t strategy_now_ms() {
    return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::system_clock::now().time_since_epoch())
                                         .count());
}

/// JWT 注入的 `user_id`（审计 actor）；属性缺失 / 类型错时返回空串。
std::string strategy_request_actor(const drogon::HttpRequestPtr& req) {
    if (req == nullptr || !req->getAttributes()->find("user_id")) {
        return {};
    }
    try {
        return req->getAttributes()->get<std::string>("user_id");
    } catch (...) {
        return {};
    }
}

/// 下载响应状态码 → 审计失败 reason：416 Range 非法 / 404 目标缺失 / 其它写失败。
std::string download_audit_failure_reason(const drogon::HttpResponsePtr& response) {
    const auto code = response ? response->getStatusCode() : drogon::k500InternalServerError;
    if (code == drogon::k416RequestedRangeNotSatisfiable) {
        return "range_not_satisfiable";
    }
    if (code == drogon::k404NotFound) {
        return "file_not_found";
    }
    return "write_failed";
}

/// 写一条审计行（经 `record_strategy_file_audit`：DB + 结构化日志，失败不抛）。
void record_controller_audit(Repository& repo,
                             const std::string& actor,
                             const std::string& strategy_id,
                             const std::string& action,
                             const std::string& path,
                             std::optional<std::int64_t> size,
                             std::optional<std::string> sha256,
                             const std::string& result,
                             const std::string& reason) {
    StrategyFileAuditInsert row;
    row.ts = strategy_now_ms();
    row.actor = actor;
    row.strategy_id = strategy_id;
    row.path = path;
    row.action = action;
    row.size = std::move(size);
    row.sha256 = std::move(sha256);
    row.result = result;
    row.reason = reason;
    record_strategy_file_audit(repo, row);
}

void record_audit_ok(Repository& repo,
                     const std::string& actor,
                     const std::string& strategy_id,
                     const std::string& action,
                     const std::string& path,
                     std::optional<std::int64_t> size,
                     std::optional<std::string> sha256) {
    record_controller_audit(repo, actor, strategy_id, action, path, std::move(size),
                            std::move(sha256), "ok", std::string());
}

void record_audit_failed(Repository& repo,
                         const std::string& actor,
                         const std::string& strategy_id,
                         const std::string& action,
                         const std::string& path,
                         const std::string& reason) {
    record_controller_audit(repo, actor, strategy_id, action, path, std::nullopt, std::nullopt,
                            "failed", reason);
}

/// 配置保存结果 → 审计失败 reason（Ok 返回空串；Blocked 用拒绝码 restart_pending /
/// strategy_running；写失败统一 write_failed）。
std::string config_save_audit_reason(const StrategyConfigSaveResult& saved) {
    switch (saved.status) {
        case StrategyConfigSaveStatus::Ok:
            return {};
        case StrategyConfigSaveStatus::Blocked:
            return saved.block_code;
        case StrategyConfigSaveStatus::ConfirmRequired:
            return "confirmation_required";
        case StrategyConfigSaveStatus::EtagMismatch:
            return "etag_mismatch";
        case StrategyConfigSaveStatus::ExistingTooLarge:
        case StrategyConfigSaveStatus::TooLarge:
            return "config_too_large";
        case StrategyConfigSaveStatus::Missing:
            return "file_not_found";
        case StrategyConfigSaveStatus::UnsupportedFormat:
            return "unsupported_config_format";
        case StrategyConfigSaveStatus::InvalidSyntax:
            return "invalid_config_syntax";
        case StrategyConfigSaveStatus::WriteFailed:
            return "write_failed";
    }
    return "write_failed";
}

/// 登记配置路径的审计标识（不可解析时回落 `kind:config`）。
std::string config_target_audit_label(const nlohmann::json& config,
                                      const std::filesystem::path& configs_dir) {
    const auto resolved = resolve_strategy_file_path(config, StrategyFileKind::Config, configs_dir);
    if (resolved.status == StrategyPathStatus::Ok) {
        return strategy_audit_path_label(config, resolved.path, configs_dir);
    }
    return "kind:config";
}

/// move / rename 动作判定（同父目录记 rename，否则 move；路径非法时回落 move）。
std::string strategy_move_action_name(const nlohmann::json& config,
                                      const std::string& from,
                                      const std::string& to) {
    const auto from_valid = validate_strategy_relative_path(from);
    const auto to_valid = validate_strategy_relative_path(to);
    if (!from_valid.has_value() || !to_valid.has_value() || from_valid->empty() ||
        to_valid->empty()) {
        return "move";
    }
    const auto root = strategy_workspace_root(config);
    if (root.empty()) {
        return "move";
    }
    const auto from_norm =
        platform::normalize_strategy_path(root / std::filesystem::path(*from_valid));
    const auto to_norm = platform::normalize_strategy_path(root / std::filesystem::path(*to_valid));
    if (from_norm.empty() || to_norm.empty()) {
        return "move";
    }
    return from_norm.parent_path() == to_norm.parent_path() ? "rename" : "move";
}

/// 登记文件类别 → 审计 path 标识 `kind:<key>`。
std::string registered_kind_label(StrategyFileKind kind) {
    switch (kind) {
        case StrategyFileKind::EntrySource:
            return "kind:entry_source";
        case StrategyFileKind::Config:
            return "kind:config";
        case StrategyFileKind::Readme:
            return "kind:readme";
    }
    return "kind:config";
}

/// 日志审计标识 `logs:<name>`。
std::string log_audit_label(const std::string& name) { return "logs:" + name; }

/// 单个请求上下文的审计 / 备份依赖（handler 入口捕获，worker 按值复制）。
struct StrategyFileAuditContext {
    std::shared_ptr<Repository> repo;
    std::filesystem::path backup_root;
    StrategyFileRetentionConfig retention;
    std::string actor;
    std::string strategy_id;

    void failed(const std::string& action,
                const std::string& path,
                const std::string& reason) const {
        if (repo) {
            record_audit_failed(*repo, actor, strategy_id, action, path, reason);
        }
    }

    void ok(const std::string& action,
            const std::string& path,
            std::optional<std::int64_t> size,
            std::optional<std::string> sha256) const {
        if (repo) {
            record_audit_ok(*repo, actor, strategy_id, action, path, std::move(size),
                            std::move(sha256));
        }
    }

    /// 覆盖写前的旧版本快照（best effort；max_versions_per_file == 0 时不产生）。
    void snapshot_version(const std::string& action,
                          const std::string& path,
                          const std::filesystem::path& source_path) const {
        if (!repo || retention.max_versions_per_file <= 0) {
            return;
        }
        create_strategy_version_snapshot(*repo, backup_root, strategy_id, path, source_path, actor,
                                         action, retention, strategy_now_ms());
    }

    /// 配置保存核心钩子：before_write 快照 + on_result 写审计（成功 / 失败）。
    StrategyConfigSaveHooks config_save_hooks(const std::string& action,
                                              const std::string& path,
                                              const std::filesystem::path& target_path,
                                              const std::string& sha256,
                                              std::size_t size) const {
        StrategyConfigSaveHooks hooks;
        const auto self = *this;
        hooks.before_write = [self, action, path, target_path]() {
            if (!self.repo) {
                return;
            }
            create_strategy_version_snapshot(*self.repo, self.backup_root, self.strategy_id, path,
                                             target_path, self.actor, action, self.retention,
                                             strategy_now_ms());
        };
        hooks.on_result = [self, action, path, sha256,
                           size](const StrategyConfigSaveResult& saved) {
            if (saved.status == StrategyConfigSaveStatus::Ok) {
                self.ok(action, path, static_cast<std::int64_t>(size), sha256);
            } else {
                self.failed(action, path, config_save_audit_reason(saved));
            }
        };
        return hooks;
    }

    /// pool 超时 / 槽满 / 异常时的 failed 审计回调。
    std::function<void(const std::string&)> pool_failure(const std::string& action,
                                                         const std::string& path) const {
        const auto self = *this;
        return
            [self, action, path](const std::string& reason) { self.failed(action, path, reason); };
    }
};

/// 路径浏览端点路径规范化（契约 rest §2.14「路径浏览」/ ADR 0102）：词法规整并丢弃多余
/// 尾分隔符；根 / 盘符根 / UNC 根保持原样，符号链接成分原样保留。
std::filesystem::path normalize_browse_path(const std::filesystem::path& raw) {
    auto normalized = raw.lexically_normal();
    if (normalized == normalized.root_path() || !normalized.filename().empty()) {
        return normalized;
    }
    auto parent = normalized.parent_path();
    if (parent.empty()) {
        return normalized;
    }
    return parent;
}

/// 路径浏览错误分类（契约 rest §2.14「路径浏览错误码表」）：仅 OS 权限不足 → 403
/// file_forbidden（不是路径黑名单）；不存在 / 父路径非目录 → 404 file_not_found；
/// 其它读目录失败 → 500 path browse failed（无 code）。
enum class BrowseFsErrorKind { None, PermissionDenied, NotFound, Failed };

BrowseFsErrorKind classify_browse_fs_error(const std::error_code& ec) {
    if (!ec) {
        return BrowseFsErrorKind::None;
    }
    if (ec == std::errc::permission_denied || ec == std::errc::operation_not_permitted) {
        return BrowseFsErrorKind::PermissionDenied;
    }
    if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory) {
        return BrowseFsErrorKind::NotFound;
    }
    return BrowseFsErrorKind::Failed;
}

/// 路径浏览 roots：POSIX `["/"]`；Windows 枚举本机存在的盘符根（字母升序，支持切盘）。
nlohmann::json browse_path_roots() {
    nlohmann::json roots = nlohmann::json::array();
#if defined(_WIN32)
    for (char letter = 'A'; letter <= 'Z'; ++letter) {
        const std::string root = std::string(1, letter) + ":\\";
        std::error_code ec;
        const auto status = std::filesystem::status(std::filesystem::path(root), ec);
        if (!ec && std::filesystem::is_directory(status)) {
            roots.push_back(root);
        }
    }
#else
    roots.push_back("/");
#endif
    return roots;
}

}  // namespace

StrategyCtrl::StrategyCtrl(
    std::shared_ptr<Repository> repo,
    std::shared_ptr<ShmWriter> shm_writer,
    std::shared_ptr<ProcessMirror> process_mirror,
    StrategyDomainService& strategy_domain,
    StrategyIoQueryService::DbPathProvider strategy_db_path,
    std::function<void(const std::string&, const std::string&)> strategy_input_echo,
    StrategyTransferConfig transfer_config,
    std::shared_ptr<StrategyTransferPool> transfer_pool,
    std::shared_ptr<StrategyWritePathLocks> write_locks,
    std::filesystem::path backup_root,
    StrategyFileRetentionConfig retention_config,
    std::shared_ptr<StrategyFileMaintenance> maintenance)
    : ControllerBase(std::move(repo)),
      shm_writer_(std::move(shm_writer)),
      process_mirror_(std::move(process_mirror)),
      strategy_domain_(strategy_domain),
      strategy_io_query_(std::move(strategy_db_path)),
      strategy_input_echo_(std::move(strategy_input_echo)),
      transfer_pool_(transfer_pool ? std::move(transfer_pool)
                                   : std::make_shared<StrategyTransferPool>(transfer_config)),
      write_locks_(write_locks ? std::move(write_locks)
                               : std::make_shared<StrategyWritePathLocks>()),
      backup_root_(backup_root.empty() ? strategy_file_backup_root(dztrader::paths::home())
                                       : std::move(backup_root)),
      retention_config_(retention_config),
      maintenance_(std::move(maintenance)) {
    if (!maintenance_) {
        // 维护线程枚举进程镜像中 category == "strategy" 的工作区根。
        auto roots_provider = [mirror = process_mirror_]() {
            std::vector<std::pair<std::string, std::filesystem::path>> roots;
            if (mirror) {
                if (const auto configs = mirror->get_all_process_configs();
                    configs.has_value() && configs->is_object()) {
                    for (auto it = configs->begin(); it != configs->end(); ++it) {
                        const auto& entry = it.value();
                        if (!entry.is_object()) {
                            continue;
                        }
                        const auto category = entry.find("category");
                        if (category == entry.end() || !category->is_string() ||
                            category->get<std::string>() != "strategy") {
                            continue;
                        }
                        const auto root = strategy_workspace_root(entry);
                        if (!root.empty()) {
                            roots.emplace_back(it.key(), root);
                        }
                    }
                }
            }
            return roots;
        };
        maintenance_ = std::make_shared<StrategyFileMaintenance>(
            repo_, backup_root_, retention_config_, std::move(roots_provider));
    }
}

StrategyCtrl::~StrategyCtrl() {
    if (maintenance_) {
        maintenance_->stop();
    }
}

std::shared_ptr<StrategyFileMaintenance> StrategyCtrl::file_maintenance() const {
    return maintenance_;
}

void StrategyCtrl::run_pool_task(bool transfer,
                                 std::function<drogon::HttpResponsePtr()> work,
                                 std::function<void(const drogon::HttpResponsePtr&)> callback,
                                 std::function<void(const std::string&)> audit_failure) {
    struct PoolTaskState {
        std::function<drogon::HttpResponsePtr()> work;
        std::function<void(const drogon::HttpResponsePtr&)> callback;
        std::function<void(const std::string&)> audit_failure;
        drogon::HttpResponsePtr response;
        std::atomic<bool> finished{false};
    };
    auto state = std::make_shared<PoolTaskState>();
    state->work = std::move(work);
    state->callback = std::move(callback);
    state->audit_failure = std::move(audit_failure);
    const auto record_failure = [state](const std::string& reason) {
        if (!state->audit_failure) {
            return;
        }
        try {
            state->audit_failure(reason);
        } catch (...) {
        }
    };
    const auto complete = [state]() {
        if (state->finished.exchange(true)) {
            return;
        }
        if (state->callback) {
            state->callback(state->response);
        }
    };
    const auto on_timeout = [state, transfer]() {
        if (state->finished.exchange(true)) {
            return;
        }
        SPDLOG_WARN("strategy transfer timeout | kind={}", transfer ? "transfer" : "background");
        if (state->audit_failure) {
            try {
                state->audit_failure("timeout");
            } catch (...) {
            }
        }
        if (state->callback) {
            state->callback(error_response(drogon::k504GatewayTimeout, "transfer timeout"));
        }
    };
    const auto work_fn = [state, record_failure]() {
        try {
            state->response = state->work();
        } catch (const std::exception& e) {
            SPDLOG_ERROR("strategy file task failed | error=\"{}\"", e.what());
            record_failure("internal_error");
            state->response =
                error_response(drogon::k500InternalServerError, "file operation failed");
        }
    };
    const auto status = transfer ? transfer_pool_->submit_transfer(work_fn, complete, on_timeout)
                                 : transfer_pool_->submit_background(work_fn, complete, on_timeout);
    if (status == StrategyTransferSubmitStatus::TooManyTransfers) {
        record_failure("too_many_transfers");
        if (state->callback) {
            state->callback(error_with_code(drogon::k429TooManyRequests, "too many transfers",
                                            "too_many_transfers"));
        }
    }
}

void StrategyCtrl::run_pool_task_locked(
    bool transfer,
    std::function<void()> cleanup,
    std::function<drogon::HttpResponsePtr()> work,
    std::function<void(const drogon::HttpResponsePtr&)> callback,
    std::function<void(const std::string&)> audit_failure) {
    auto released = std::make_shared<std::atomic<bool>>(false);
    const auto release = [cleanup = std::move(cleanup), released]() {
        if (cleanup && !released->exchange(true)) {
            cleanup();
        }
    };
    auto work_with_release = [work = std::move(work), release]() {
        auto response = work();
        release();
        return response;
    };
    auto callback_with_release = [callback = std::move(callback),
                                  release](const drogon::HttpResponsePtr& response) {
        release();
        if (callback) {
            callback(response);
        }
    };
    run_pool_task(transfer, std::move(work_with_release), std::move(callback_with_release),
                  std::move(audit_failure));
}

// ---------------------------------------------------------------------------
// GET /api/strategies（任意已认证用户；契约 rest §2.14）
// ---------------------------------------------------------------------------
void StrategyCtrl::list(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    (void)req;  // 认证由 JWT advice 处理；本端点不要求 admin
    std::vector<std::pair<std::string, nlohmann::json>> entries;
    if (process_mirror_) {
        if (const auto configs = process_mirror_->get_all_process_configs();
            configs.has_value() && configs->is_object()) {
            for (auto it = configs->begin(); it != configs->end(); ++it) {
                const auto& cfg = it.value();
                if (!cfg.is_object()) {
                    continue;
                }
                const auto category = cfg.find("category");
                if (category == cfg.end() || !category->is_string() ||
                    category->get<std::string>() != "strategy") {
                    continue;  // 仅策略条目（category=="strategy"）
                }
                entries.emplace_back(it.key(), cfg);
            }
        }
    }
    std::sort(entries.begin(), entries.end(),
              [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
    nlohmann::json items = nlohmann::json::array();
    for (const auto& [name, config] : entries) {
        items.push_back(strategy_item_json(name, config, process_mirror_.get()));
    }
    callback(json_response(drogon::k200OK, nlohmann::json{{"items", std::move(items)}}));
}

// ---------------------------------------------------------------------------
// GET /api/strategies/path-browse（admin；契约 rest §2.14「路径浏览」/ ADR 0102）
// ---------------------------------------------------------------------------
void StrategyCtrl::browse_path(const drogon::HttpRequestPtr& req,
                               std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto browse_error = [](BrowseFsErrorKind kind) -> drogon::HttpResponsePtr {
        switch (kind) {
            case BrowseFsErrorKind::PermissionDenied:
                return error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden");
            case BrowseFsErrorKind::NotFound:
                return error_with_code(drogon::k404NotFound, "file not found", "file_not_found");
            case BrowseFsErrorKind::None:
            case BrowseFsErrorKind::Failed:
            default:
                return error_response(drogon::k500InternalServerError, "path browse failed");
        }
    };

    const std::string raw_path = req->getParameter("path");
    nlohmann::json roots = browse_path_roots();
    std::string effective_path;
#if defined(_WIN32)
    if (raw_path.empty()) {
        // Windows 缺省不进入某盘：path / parent 为 null、entries 为空，由 roots 选盘。
        callback(
            json_response(drogon::k200OK, nlohmann::json{{"path", nullptr},
                                                         {"parent", nullptr},
                                                         {"roots", std::move(roots)},
                                                         {"entries", nlohmann::json::array()}}));
        return;
    }
    effective_path = raw_path;
#else
    effective_path = raw_path.empty() ? std::string("/") : raw_path;
#endif
    if (effective_path.find('\0') != std::string::npos) {
        callback(error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path"));
        return;
    }
    const std::filesystem::path requested(effective_path);
    if (!requested.is_absolute()) {
        callback(error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path"));
        return;
    }
    const auto current = normalize_browse_path(requested);

    std::error_code ec;
    const auto status = std::filesystem::status(current, ec);
    if (ec) {
        SPDLOG_WARN("strategy path browse failed | path=\"{}\" error=\"{}\"", effective_path,
                    ec.message());
        callback(browse_error(classify_browse_fs_error(ec)));
        return;
    }
    if (!std::filesystem::exists(status)) {
        callback(error_with_code(drogon::k404NotFound, "file not found", "file_not_found"));
        return;
    }
    if (!std::filesystem::is_directory(status)) {
        callback(error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path"));
        return;
    }

    std::filesystem::directory_iterator it(current, ec);
    if (ec) {
        SPDLOG_WARN("strategy path browse failed | path=\"{}\" error=\"{}\"", effective_path,
                    ec.message());
        callback(browse_error(classify_browse_fs_error(ec)));
        return;
    }
    struct BrowseEntry {
        std::string name;
        std::filesystem::path path;
        std::string kind;
    };
    std::vector<BrowseEntry> entries;
    const std::filesystem::directory_iterator end;
    while (it != end) {
        const auto& entry = *it;
        const std::string name = entry.path().filename().string();
        std::error_code entry_ec;
        const auto entry_status = entry.status(entry_ec);  // 跟随符号链接，按目标类型归类
        const bool resolvable = !entry_ec && std::filesystem::exists(entry_status);
        if (resolvable && std::filesystem::is_directory(entry_status)) {
            entries.push_back(BrowseEntry{name, current / name, "dir"});
        } else if (resolvable && std::filesystem::is_regular_file(entry_status)) {
            entries.push_back(BrowseEntry{name, current / name, "file"});
        }
        // 悬空链接 / 不可达目标 / 非 file / dir 节点不列出
        it.increment(ec);
        if (ec) {
            break;
        }
    }
    if (ec) {
        SPDLOG_WARN("strategy path browse failed | path=\"{}\" error=\"{}\"", effective_path,
                    ec.message());
        callback(browse_error(classify_browse_fs_error(ec)));
        return;
    }
    std::sort(entries.begin(), entries.end(),
              [](const BrowseEntry& lhs, const BrowseEntry& rhs) { return lhs.name < rhs.name; });
    nlohmann::json json_entries = nlohmann::json::array();
    for (const auto& entry : entries) {
        json_entries.push_back(nlohmann::json{
            {"name", entry.name}, {"path", entry.path.string()}, {"kind", entry.kind}});
    }
    nlohmann::json parent = nullptr;
    if (current != current.root_path() && !current.parent_path().empty()) {
        parent = current.parent_path().string();
    }
    callback(json_response(drogon::k200OK, nlohmann::json{{"path", current.string()},
                                                          {"parent", std::move(parent)},
                                                          {"roots", std::move(roots)},
                                                          {"entries", std::move(json_entries)}}));
}

// ---------------------------------------------------------------------------
// POST /api/strategies（admin；契约 rest §2.14）
// ---------------------------------------------------------------------------
void StrategyCtrl::create(const drogon::HttpRequestPtr& req,
                          std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        callback(error_with_code(drogon::k400BadRequest, "invalid json", "invalid_json"));
        return;
    }
    if (!body.is_object()) {
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }

    // 镜像预检（md_source 已注册 = process_config 存在、非策略条目、名称以 dzmd_ 开头）；
    // 业务规则唯一真相源 = platform::validate_strategy_register_entry。
    platform::StrategyEntryContext ctx;
    ctx.configs_dir = dztrader::paths::configs();
    ctx.md_source_registered = [mirror = process_mirror_](const std::string& source) {
        if (!source.starts_with("dzmd_") || !mirror) {
            return false;
        }
        const auto config = mirror->get_process_config(source);
        if (!config.has_value() || !config->is_object()) {
            return false;
        }
        const auto category = config->find("category");
        if (category != config->end() && category->is_string() &&
            category->get<std::string>() == "strategy") {
            return false;
        }
        return true;
    };
    const platform::StrategyEntryValidation validation =
        platform::validate_strategy_register_entry(body, ctx);
    if (!validation.ok()) {
        const std::string code = validation.code.value_or("invalid_strategy_entry");
        SPDLOG_WARN("strategy register rejected | code={} error=\"{}\"", code, validation.error);
        callback(error_with_code(drogon::k400BadRequest, strategy_error_message(code), code));
        return;
    }
    // 重名预检按 ASCII 小写比较（策略 ID 与进程实例共用键空间），对镜像全量条目的 key 查重。
    if (process_mirror_) {
        const std::string lookup = platform::strategy_id_lookup_key(validation.name);
        if (const auto configs = process_mirror_->get_all_process_configs();
            configs.has_value() && configs->is_object()) {
            for (auto it = configs->begin(); it != configs->end(); ++it) {
                if (platform::strategy_id_lookup_key(it.key()) == lookup) {
                    callback(error_with_code(drogon::k409Conflict, "strategy exists",
                                             "strategy_exists"));
                    return;
                }
            }
        }
    }
    if (!shm_writer_ || !shm_writer_->is_ready()) {
        SPDLOG_WARN("strategy register rejected | reason=writer_not_ready name={}",
                    validation.name);
        callback(error_response(drogon::k503ServiceUnavailable, "shm writer not available"));
        return;
    }

    std::string user_id;
    if (req->getAttributes()->find("user_id")) {
        user_id = req->getAttributes()->get<std::string>("user_id");
    }
    const int64_t request_id = strategy_domain_.create_request(user_id);
    if (!shm_writer_->write_strategy_register_req(request_id, body)) {
        strategy_domain_.cancel_request(request_id);  // 写帧失败不残留 pending
        SPDLOG_ERROR("strategy register write failed | request_id={} name={}", request_id,
                     validation.name);
        callback(error_response(drogon::k503ServiceUnavailable, "shm write failed"));
        return;
    }
    SPDLOG_INFO("strategy register requested | request_id={} name={} user={}", request_id,
                validation.name, user_id);
    callback(json_response(drogon::k202Accepted, nlohmann::json{{"request_id", request_id}}));
}

// ---------------------------------------------------------------------------
// PATCH /api/strategies/{id}（admin；契约 rest §2.14）
// ---------------------------------------------------------------------------
void StrategyCtrl::patch(const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                         const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    if (!is_strategy_target(process_mirror_.get(), id)) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        callback(error_with_code(drogon::k400BadRequest, "invalid json", "invalid_json"));
        return;
    }
    if (!body.is_object()) {
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    for (const char* field : {"name", "exe", "kind", "enabled", "category", "display_name"}) {
        if (body.contains(field)) {
            callback(error_with_code(drogon::k400BadRequest, "immutable field", "immutable_field"));
            return;
        }
    }
    if (!shm_writer_ || !shm_writer_->is_ready()) {
        SPDLOG_WARN("strategy patch rejected | reason=writer_not_ready strategy={}", id);
        callback(error_response(drogon::k503ServiceUnavailable, "shm writer not available"));
        return;
    }
    // 其余 patch 格式/业务校验由 master 四件套处理（webui 不预检）；200 仅表示已写通道。
    if (!shm_writer_->write_set_process_config(id, body)) {
        SPDLOG_ERROR("strategy patch write failed | strategy={}", id);
        callback(error_response(drogon::k503ServiceUnavailable, "shm write failed"));
        return;
    }
    SPDLOG_INFO("strategy patch dispatched | strategy={}", id);
    callback(json_response(drogon::k200OK, nlohmann::json{{"ok", true}}));
}

// ---------------------------------------------------------------------------
// POST /api/strategies/{id}/start|stop、DELETE /api/strategies/{id}
// （admin；契约 rest §2.14）
// ---------------------------------------------------------------------------
void StrategyCtrl::start(const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                         const std::string& id) {
    dispatch_process_control(req, std::move(callback), id, platform::ProcessAction::Start);
}

void StrategyCtrl::stop(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                        const std::string& id) {
    dispatch_process_control(req, std::move(callback), id, platform::ProcessAction::Stop);
}

void StrategyCtrl::remove(const drogon::HttpRequestPtr& req,
                          std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                          const std::string& id) {
    dispatch_process_control(req, std::move(callback), id, platform::ProcessAction::Remove);
}

void StrategyCtrl::dispatch_process_control(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& id,
    platform::ProcessAction action) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    // 限定策略类别：目标不存在或非策略条目（如网关 / 内部进程）一律 404。
    if (!is_strategy_target(process_mirror_.get(), id)) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    if (!shm_writer_ || !shm_writer_->is_ready()) {
        SPDLOG_WARN("strategy control rejected | reason=writer_not_ready strategy={}", id);
        callback(error_response(drogon::k503ServiceUnavailable, "shm writer not available"));
        return;
    }
    if (!shm_writer_->write_process_control(action, id)) {
        SPDLOG_ERROR("strategy control write failed | action={} strategy={}",
                     magic_enum::enum_name(action), id);
        callback(error_response(drogon::k503ServiceUnavailable, "shm write failed"));
        return;
    }
    // 200 仅表示已写事件通道；结果由 RTN_PROCESS_STATUS / RTN_PROCESS_CONFIG 推送。
    SPDLOG_INFO("strategy control dispatched | action={} strategy={}",
                magic_enum::enum_name(action), id);
    callback(json_response(drogon::k200OK, nlohmann::json{{"ok", true}}));
}

void StrategyCtrl::read_file(const drogon::HttpRequestPtr& req,
                             std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                             const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const auto kind = parse_strategy_file_kind(req->getParameter("kind"));
    if (!kind.has_value()) {
        callback(error_with_code(drogon::k400BadRequest, "invalid file kind", "invalid_file_kind"));
        return;
    }
    const nlohmann::json snapshot = *config;
    const StrategyFileKind file_kind = *kind;
    run_pool_task(
        /*transfer=*/false,
        [snapshot, file_kind]() -> drogon::HttpResponsePtr {
            const auto configs_dir = dztrader::paths::configs();
            const auto resolved = resolve_strategy_file_path(snapshot, file_kind, configs_dir);
            if (resolved.status == StrategyPathStatus::NotRegistered) {
                return error_with_code(drogon::k404NotFound, "file not registered",
                                       "file_not_registered");
            }
            if (resolved.status == StrategyPathStatus::Forbidden) {
                return error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden");
            }
            if (strategy_registered_file_has_symlink_component(snapshot, file_kind)) {
                return error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden");
            }
            StrategyFileProbe probe =
                probe_strategy_regular_file(resolved.path, /*with_text_prefix=*/true);
            if (!probe.ok) {
                return error_with_code(drogon::k404NotFound, "file not found", "file_not_found");
            }
            if (file_kind == StrategyFileKind::Config &&
                probe.size > static_cast<std::uint64_t>(kStrategyFileReadLimit)) {
                return error_with_code(drogon::k413RequestEntityTooLarge, "config too large",
                                       "config_too_large");
            }
            if (!probe.is_text) {
                return error_with_code(drogon::k400BadRequest, "not text file", "not_text_file");
            }
            // config ≤1 MiB 时 text_prefix 为全文；其它 kind >1 MiB 为按 UTF-8 边界对齐的前 1 MiB。
            const bool truncated =
                file_kind != StrategyFileKind::Config &&
                static_cast<std::uint64_t>(probe.text_prefix.size()) < probe.size;
            nlohmann::json body = {{"content", probe.text_prefix}, {"truncated", truncated}};
            if (file_kind == StrategyFileKind::Config) {
                body["etag"] = strategy_file_etag_from_probe(probe);
            }
            return json_response(drogon::k200OK, body);
        },
        std::move(callback));
}

void StrategyCtrl::list_logs(const drogon::HttpRequestPtr& req,
                             std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                             const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const nlohmann::json snapshot = *config;
    run_pool_task(
        /*transfer=*/false,
        [snapshot]() -> drogon::HttpResponsePtr {
            const auto configs_dir = dztrader::paths::configs();
            const auto home_dir = dztrader::paths::home();
            const auto logs_dir = resolve_strategy_logs_dir_path(snapshot, configs_dir);
            if (logs_dir.status == StrategyPathStatus::NotRegistered) {
                return error_with_code(drogon::k404NotFound, "file not registered",
                                       "file_not_registered");
            }
            if (logs_dir.status == StrategyPathStatus::Forbidden ||
                logs_dir_in_system_data(logs_dir.path, configs_dir, home_dir)) {
                return error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden");
            }
            nlohmann::json items = nlohmann::json::array();
            for (const auto& entry : list_strategy_logs(logs_dir.path)) {
                items.push_back(nlohmann::json{
                    {"name", entry.name}, {"size", entry.size}, {"mtime", entry.mtime}});
            }
            return json_response(drogon::k200OK, nlohmann::json{{"items", std::move(items)}});
        },
        std::move(callback));
}

drogon::HttpResponsePtr StrategyCtrl::make_config_save_response(
    const StrategyConfigSaveResult& saved,
    const std::string& strategy_id,
    const std::filesystem::path& normalized_path,
    std::size_t content_size) {
    switch (saved.status) {
        case StrategyConfigSaveStatus::ConfirmRequired:
            return error_with_code(drogon::k409Conflict, "confirmation required",
                                   "confirmation_required");
        case StrategyConfigSaveStatus::Blocked:
            if (saved.block_code == "restart_pending") {
                return error_with_code(drogon::k409Conflict, "restart pending", "restart_pending");
            }
            return error_with_code(drogon::k409Conflict, "strategy running", "strategy_running");
        case StrategyConfigSaveStatus::EtagMismatch:
            return error_with_code(drogon::k409Conflict, "etag mismatch", "etag_mismatch");
        case StrategyConfigSaveStatus::ExistingTooLarge:
        case StrategyConfigSaveStatus::TooLarge:
            return error_with_code(drogon::k413RequestEntityTooLarge, "config too large",
                                   "config_too_large");
        case StrategyConfigSaveStatus::Missing:
            return error_with_code(drogon::k404NotFound, "file not found", "file_not_found");
        case StrategyConfigSaveStatus::UnsupportedFormat:
            return error_with_code(drogon::k400BadRequest, "unsupported config format",
                                   "unsupported_config_format");
        case StrategyConfigSaveStatus::InvalidSyntax: {
            nlohmann::json error = nlohmann::json::object();
            error["error"] =
                saved.error.empty() ? std::string("invalid config syntax") : saved.error;
            error["code"] = "invalid_config_syntax";
            if (saved.line.has_value()) {
                error["line"] = *saved.line;
            }
            if (saved.column.has_value()) {
                error["column"] = *saved.column;
            }
            return json_response(drogon::k400BadRequest, error);
        }
        case StrategyConfigSaveStatus::WriteFailed:
            SPDLOG_ERROR("strategy config write failed | strategy={} path=\"{}\"", strategy_id,
                         normalized_path.string());
            return error_response(drogon::k500InternalServerError, "config write failed");
        case StrategyConfigSaveStatus::Ok:
            SPDLOG_INFO("strategy config saved | strategy={} size={} etag={}", strategy_id,
                        content_size, saved.etag);
            return json_response(drogon::k200OK,
                                 nlohmann::json{{"ok", true}, {"etag", saved.etag}});
    }
    return error_response(drogon::k500InternalServerError, "config write failed");
}

// ---------------------------------------------------------------------------
// PUT /api/strategies/{id}/config（admin；契约 rest §2.14）
// ---------------------------------------------------------------------------
void StrategyCtrl::save_config(const drogon::HttpRequestPtr& req,
                               std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                               const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const nlohmann::json snapshot = *config;
    const auto configs_dir = dztrader::paths::configs();
    const StrategyFileAuditContext ctx{repo_, backup_root_, retention_config_,
                                       strategy_request_actor(req), id};
    const std::string audit_path = config_target_audit_label(snapshot, configs_dir);

    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        ctx.failed("save", audit_path, "invalid_json");
        callback(error_with_code(drogon::k400BadRequest, "invalid json", "invalid_json"));
        return;
    }
    if (!body.is_object()) {
        ctx.failed("save", audit_path, "invalid_body");
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const auto content_it = body.find("content");
    const auto etag_it = body.find("etag");
    if (content_it == body.end() || !content_it->is_string() || etag_it == body.end() ||
        !etag_it->is_string()) {
        ctx.failed("save", audit_path, "invalid_body");
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const std::string content = content_it->get<std::string>();
    const std::string etag = etag_it->get<std::string>();

    // 可编辑条件仅按后端权威字段：config 的 enabled + 进程镜像 status 的 state /
    // restart_pending（缺条目 / 非 string / 非 boolean 时按默认 Stopped / false）。
    const bool enabled = strategy_enabled_flag(*config);
    const std::string state = strategy_status_state(process_mirror_.get(), id);
    const bool restart_pending = strategy_restart_pending_flag(process_mirror_.get(), id);
    const std::string strategy_id = id;
    std::vector<std::filesystem::path> lock_paths;
    if (const auto resolved =
            resolve_strategy_file_path(snapshot, StrategyFileKind::Config, configs_dir);
        resolved.status == StrategyPathStatus::Ok) {
        lock_paths.push_back(resolved.path);
    }
    std::shared_ptr<WriteLockGuard> hold;
    if (!lock_paths.empty()) {
        if (!write_locks_->try_acquire(lock_paths)) {
            ctx.failed("save", audit_path, "file_busy");
            callback(error_with_code(drogon::k409Conflict, "file busy", "file_busy"));
            return;
        }
        hold = std::make_shared<WriteLockGuard>();
        hold->locks = write_locks_.get();
        hold->paths = std::move(lock_paths);
    }
    auto cleanup =
        hold ? std::function<void()>([hold]() { hold->release(); }) : std::function<void()>{};
    run_pool_task_locked(
        /*transfer=*/false, std::move(cleanup),
        [snapshot, content, etag, enabled, state, restart_pending, strategy_id, configs_dir,
         audit_path, ctx]() -> drogon::HttpResponsePtr {
            const auto resolved =
                resolve_strategy_file_path(snapshot, StrategyFileKind::Config, configs_dir);
            if (resolved.status == StrategyPathStatus::NotRegistered) {
                ctx.failed("save", audit_path, "file_not_registered");
                return error_with_code(drogon::k404NotFound, "file not registered",
                                       "file_not_registered");
            }
            if (resolved.status == StrategyPathStatus::Forbidden) {
                ctx.failed("save", audit_path, "file_forbidden");
                return error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden");
            }
            const std::string content_sha256 = strategy_sha256_hex(content);
            const auto saved = save_registered_config_content(
                resolved.path, content, etag, enabled, state, restart_pending,
                /*require_confirm=*/false, /*confirmed=*/false,
                ctx.config_save_hooks("save", audit_path, resolved.path, content_sha256,
                                      content.size()));
            return make_config_save_response(saved, strategy_id, resolved.path, content.size());
        },
        std::move(callback), ctx.pool_failure("save", audit_path));
}

void StrategyCtrl::read_log_content(const drogon::HttpRequestPtr& req,
                                    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                                    const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const std::string name = req->getParameter("name");
    const nlohmann::json snapshot = *config;
    run_pool_task(
        /*transfer=*/false,
        [snapshot, name]() -> drogon::HttpResponsePtr {
            const auto lookup = lookup_log_target(snapshot, name, dztrader::paths::configs(),
                                                  dztrader::paths::home());
            switch (lookup.status) {
                case LogTargetStatus::NotRegistered:
                    return error_with_code(drogon::k404NotFound, "file not registered",
                                           "file_not_registered");
                case LogTargetStatus::InvalidName:
                    return error_with_code(drogon::k400BadRequest, "invalid log name",
                                           "invalid_log_name");
                case LogTargetStatus::Forbidden:
                    return error_with_code(drogon::k403Forbidden, "file forbidden",
                                           "file_forbidden");
                case LogTargetStatus::Ok:
                    break;
            }
            const auto tail = read_strategy_file_tail(lookup.target, kStrategyLogTailLimit);
            if (!tail.ok) {
                return error_with_code(drogon::k404NotFound, "log not found", "log_not_found");
            }
            return json_response(drogon::k200OK, nlohmann::json{{"content", tail.content},
                                                                {"truncated", tail.offset > 0},
                                                                {"offset", tail.offset},
                                                                {"length", tail.length},
                                                                {"size", tail.file_size}});
        },
        std::move(callback));
}

// ---------------------------------------------------------------------------
// 策略文件工作区只读端点（admin；契约 rest §2.14 / ADR 0099，issue #1313）
// ---------------------------------------------------------------------------

void StrategyCtrl::list_workspace_files(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    // 查询形状先于路径校验：show_hidden 缺省 / 空 / "0" / "1"，其它 400 invalid_body。
    bool show_hidden = false;
    const auto& params = req->getParameters();
    if (const auto it = params.find("show_hidden"); it != params.end() && !it->second.empty()) {
        if (it->second == "1") {
            show_hidden = true;
        } else if (it->second != "0") {
            callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
            return;
        }
    }
    const std::string path = req->getParameter("path");
    const nlohmann::json snapshot = *config;
    const bool writable = strategy_workspace_writable(snapshot, process_mirror_.get(), id);
    run_pool_task(
        /*transfer=*/false,
        [snapshot, path, show_hidden, writable]() -> drogon::HttpResponsePtr {
            const auto configs_dir = dztrader::paths::configs();
            const auto home_dir = dztrader::paths::home();
            const auto resolved =
                resolve_strategy_workspace_path(snapshot, path, configs_dir, home_dir);
            switch (resolved.status) {
                case StrategyWorkspacePathStatus::InvalidPath:
                    return error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path");
                case StrategyWorkspacePathStatus::Forbidden:
                    return error_with_code(drogon::k403Forbidden, "file forbidden",
                                           "file_forbidden");
                case StrategyWorkspacePathStatus::NotFound:
                    return error_with_code(drogon::k404NotFound, "file not found",
                                           "file_not_found");
                case StrategyWorkspacePathStatus::Ok:
                    break;
            }
            std::error_code kind_ec;
            if (!std::filesystem::is_directory(resolved.normalized, kind_ec)) {
                // 列目录目标指向已存在非目录（文件 / 特殊项）：路径参数非法（实现约定，写测固定）。
                return error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path");
            }
            const auto registered = collect_registered_paths(snapshot, configs_dir);
            std::vector<std::pair<std::string, nlohmann::json>> collected;
            std::error_code iter_ec;
            for (std::filesystem::directory_iterator it(resolved.normalized, iter_ec), end;
                 !iter_ec && it != end; it.increment(iter_ec)) {
                const auto& dentry = *it;
                const std::string name = dentry.path().filename().string();
                if (!show_hidden && !name.empty() && name.front() == '.') {
                    continue;
                }
                std::error_code status_ec;
                const auto entry_status = dentry.symlink_status(status_ec);
                if (status_ec) {
                    continue;
                }
                const auto type = entry_status.type();
                if (type != std::filesystem::file_type::symlink &&
                    type != std::filesystem::file_type::regular &&
                    type != std::filesystem::file_type::directory) {
                    continue;  // 跳过 FIFO / 设备 / 未知特殊项
                }
                const auto entry_path = resolved.normalized / std::filesystem::path(name);
                if (type != std::filesystem::file_type::symlink &&
                    (is_strategy_system_data_path(entry_path, configs_dir, home_dir) ||
                     platform::is_system_config_path(entry_path, configs_dir))) {
                    continue;  // 系统数据目录 / 系统配置文件条目不展示
                }
                const std::string rel_path =
                    resolved.relative.empty() ? name : resolved.relative + "/" + name;
                const bool is_registered = registered_contains(registered, entry_path);
                auto built = build_workspace_entry(
                    entry_path, name, std::optional<std::string>(rel_path), is_registered, writable,
                    registered.exe, /*with_text_prefix=*/false);
                if (!built.has_value()) {
                    continue;
                }
                collected.emplace_back(name, std::move(built->json));
            }
            if (iter_ec) {
                return error_with_code(drogon::k404NotFound, "file not found", "file_not_found");
            }
            std::sort(collected.begin(), collected.end(),
                      [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
            nlohmann::json entries = nlohmann::json::array();
            for (auto& item : collected) {
                entries.push_back(std::move(item.second));
            }
            nlohmann::json body = nlohmann::json::object();
            body["path"] = resolved.relative;
            body["state"] = writable ? "writable" : "read_only";
            body["shortcuts"] = build_shortcuts_json(snapshot, resolved.root_norm, configs_dir);
            body["entries"] = std::move(entries);
            return json_response(drogon::k200OK, body);
        },
        std::move(callback));
}

void StrategyCtrl::stat_workspace_file(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const std::string path = req->getParameter("path");
    const nlohmann::json snapshot = *config;
    const bool writable = strategy_workspace_writable(snapshot, process_mirror_.get(), id);
    run_pool_task(
        /*transfer=*/false,
        [snapshot, path, writable]() -> drogon::HttpResponsePtr {
            const auto configs_dir = dztrader::paths::configs();
            const auto home_dir = dztrader::paths::home();
            const auto resolved =
                resolve_strategy_workspace_path(snapshot, path, configs_dir, home_dir);
            switch (resolved.status) {
                case StrategyWorkspacePathStatus::InvalidPath:
                    return error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path");
                case StrategyWorkspacePathStatus::Forbidden:
                    return error_with_code(drogon::k403Forbidden, "file forbidden",
                                           "file_forbidden");
                case StrategyWorkspacePathStatus::NotFound:
                    return error_with_code(drogon::k404NotFound, "file not found",
                                           "file_not_found");
                case StrategyWorkspacePathStatus::Ok:
                    break;
            }
            const auto registered = collect_registered_paths(snapshot, configs_dir);
            const bool is_root = resolved.relative.empty();
            const std::string name = is_root ? root_directory_name(resolved.root_norm)
                                             : resolved.normalized.filename().string();
            const bool is_registered = registered_contains(registered, resolved.normalized);
            auto built = build_workspace_entry(
                resolved.normalized, name, std::optional<std::string>(resolved.relative),
                is_registered, writable, registered.exe, /*with_text_prefix=*/true);
            if (!built.has_value()) {
                return error_with_code(drogon::k404NotFound, "file not found", "file_not_found");
            }
            if (built->regular && built->text) {
                append_text_metadata(built->json, built->probe);
            }
            return json_response(drogon::k200OK, built->json);
        },
        std::move(callback));
}

void StrategyCtrl::read_workspace_content(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    WorkspaceContentQuery query;
    if (!parse_workspace_content_query(req, query)) {
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const std::string path = req->getParameter("path");
    const nlohmann::json snapshot = *config;
    run_pool_task(
        /*transfer=*/false,
        [snapshot, path, query]() -> drogon::HttpResponsePtr {
            const auto configs_dir = dztrader::paths::configs();
            const auto home_dir = dztrader::paths::home();
            const auto resolved =
                resolve_strategy_workspace_path(snapshot, path, configs_dir, home_dir);
            switch (resolved.status) {
                case StrategyWorkspacePathStatus::InvalidPath:
                    return error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path");
                case StrategyWorkspacePathStatus::Forbidden:
                    return error_with_code(drogon::k403Forbidden, "file forbidden",
                                           "file_forbidden");
                case StrategyWorkspacePathStatus::NotFound:
                    return error_with_code(drogon::k404NotFound, "file not found",
                                           "file_not_found");
                case StrategyWorkspacePathStatus::Ok:
                    break;
            }
            const auto norm = resolved.normalized;
            std::error_code status_ec;
            const auto target_status = std::filesystem::symlink_status(norm, status_ec);
            if (status_ec || target_status.type() != std::filesystem::file_type::regular) {
                return error_with_code(drogon::k400BadRequest, "not text file", "not_text_file");
            }
            const std::string name = norm.filename().string();
            const bool is_log = name.size() >= 4 && name.ends_with(".log");
            if (query.has_tail && !is_log) {
                // tail 仅对日志文件（文件名 .log）有效。
                return error_with_code(drogon::k400BadRequest, "bad request", "invalid_body");
            }
            StrategyFileProbe probe = probe_strategy_regular_file(norm, /*with_text_prefix=*/true);
            if (!probe.ok) {
                return error_with_code(drogon::k404NotFound, "file not found", "file_not_found");
            }
            const auto registered = collect_registered_paths(snapshot, configs_dir);
            const bool is_config_target = !registered.config.empty() && norm == registered.config;
            if (is_config_target &&
                probe.size > static_cast<std::uint64_t>(kStrategyFileReadLimit)) {
                // 登记配置 >1 MiB：大小优先于二进制嗅探，不得截断后供编辑。
                return error_with_code(drogon::k413RequestEntityTooLarge, "config too large",
                                       "config_too_large");
            }
            if (!probe.is_text) {
                return error_with_code(drogon::k400BadRequest, "not text file", "not_text_file");
            }

            std::string content;
            std::string mode;
            std::uint64_t offset = 0;
            bool truncated = false;
            if (query.has_tail) {
                auto tail = read_strategy_file_tail(norm, query.tail);
                if (!tail.ok) {
                    return error_with_code(drogon::k404NotFound, "file not found",
                                           "file_not_found");
                }
                offset = tail.offset;
                content = std::move(tail.content);
                mode = "tail";
                truncated = offset > 0;
            } else if (query.has_offset || query.has_limit) {
                const std::uint64_t request_offset = query.has_offset ? query.offset : 0;
                const std::size_t request_limit =
                    query.has_limit ? query.limit : kStrategyFileReadLimit;
                auto segment = read_strategy_file_segment(norm, request_offset, request_limit);
                if (!segment.ok) {
                    return error_with_code(drogon::k404NotFound, "file not found",
                                           "file_not_found");
                }
                offset = segment.offset;
                content = std::move(segment.content);
                mode = "segment";
                const std::uint64_t length = static_cast<std::uint64_t>(content.size());
                truncated = offset > 0 || offset + length < probe.size;
            } else if (is_log) {
                auto tail = read_strategy_file_tail(norm, kStrategyLogTailLimit);
                if (!tail.ok) {
                    return error_with_code(drogon::k404NotFound, "file not found",
                                           "file_not_found");
                }
                offset = tail.offset;
                content = std::move(tail.content);
                mode = "tail";
                truncated = offset > 0;
            } else {
                content = probe.text_prefix;
                offset = 0;
                mode = "full";
                truncated = static_cast<std::uint64_t>(content.size()) < probe.size;
            }
            const std::uint64_t length = static_cast<std::uint64_t>(content.size());
            nlohmann::json body = nlohmann::json::object();
            body["content"] = content;
            body["mode"] = mode;
            body["offset"] = offset;
            body["length"] = length;
            body["size"] = probe.size;
            body["truncated"] = truncated;
            body["etag"] = strategy_file_etag_from_probe(probe);
            body["encoding"] = "utf-8";
            body["line_ending"] = std::string(
                strategy_line_ending_name(detect_strategy_line_ending(probe.text_prefix)));
            return json_response(drogon::k200OK, body);
        },
        std::move(callback));
}

void StrategyCtrl::download_workspace_file(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const std::string path = req->getParameter("path");
    const nlohmann::json snapshot = *config;
    const auto configs_dir = dztrader::paths::configs();
    const auto home_dir = dztrader::paths::home();
    const StrategyFileAuditContext ctx{repo_, backup_root_, retention_config_,
                                       strategy_request_actor(req), id};
    run_pool_task(
        /*transfer=*/true,
        [snapshot, path, req, configs_dir, home_dir, ctx]() -> drogon::HttpResponsePtr {
            const auto resolved =
                resolve_strategy_workspace_path(snapshot, path, configs_dir, home_dir);
            switch (resolved.status) {
                case StrategyWorkspacePathStatus::InvalidPath:
                    ctx.failed("download", path, "invalid_path");
                    return error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path");
                case StrategyWorkspacePathStatus::Forbidden:
                    ctx.failed("download", path, "file_forbidden");
                    return error_with_code(drogon::k403Forbidden, "file forbidden",
                                           "file_forbidden");
                case StrategyWorkspacePathStatus::NotFound:
                    ctx.failed("download", path, "file_not_found");
                    return error_with_code(drogon::k404NotFound, "file not found",
                                           "file_not_found");
                case StrategyWorkspacePathStatus::Ok:
                    break;
            }
            const std::string audit_path =
                strategy_audit_path_label(snapshot, resolved.normalized, configs_dir);
            std::error_code ec;
            const auto status = std::filesystem::status(resolved.normalized, ec);
            if (ec || status.type() != std::filesystem::file_type::regular) {
                // 下载目录 / 特殊项按目标不存在处理（实现约定，写测固定）。
                ctx.failed("download", audit_path, "file_not_found");
                return error_with_code(drogon::k404NotFound, "file not found", "file_not_found");
            }
            const auto size = std::filesystem::file_size(resolved.normalized, ec);
            if (ec) {
                ctx.failed("download", audit_path, "file_not_found");
                return error_with_code(drogon::k404NotFound, "file not found", "file_not_found");
            }
            auto response = make_strategy_download_response(
                req, resolved.normalized, static_cast<std::uint64_t>(size),
                resolved.normalized.filename().string());
            const auto code =
                response ? response->getStatusCode() : drogon::k500InternalServerError;
            if (code == drogon::k200OK || code == drogon::k206PartialContent) {
                ctx.ok("download", audit_path, static_cast<std::int64_t>(size), std::nullopt);
            } else {
                ctx.failed("download", audit_path, download_audit_failure_reason(response));
            }
            return response;
        },
        std::move(callback), ctx.pool_failure("download", path));
}

void StrategyCtrl::save_workspace_content(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const nlohmann::json snapshot = *config;
    const auto configs_dir = dztrader::paths::configs();
    const auto home_dir = dztrader::paths::home();
    const StrategyFileAuditContext ctx{repo_, backup_root_, retention_config_,
                                       strategy_request_actor(req), id};

    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        ctx.failed("save", "", "invalid_json");
        callback(error_with_code(drogon::k400BadRequest, "invalid json", "invalid_json"));
        return;
    }
    if (!body.is_object()) {
        ctx.failed("save", "", "invalid_body");
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const auto path_it = body.find("path");
    const auto content_it = body.find("content");
    const auto etag_it = body.find("etag");
    if (path_it == body.end() || !path_it->is_string() || content_it == body.end() ||
        !content_it->is_string() || etag_it == body.end() || !etag_it->is_string()) {
        ctx.failed("save", strategy_json_string(body, "path"), "invalid_body");
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const std::string path = path_it->get<std::string>();
    bool confirm = false;
    if (const auto confirm_it = body.find("confirm"); confirm_it != body.end()) {
        if (!confirm_it->is_boolean()) {
            ctx.failed("save", path, "invalid_body");
            callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
            return;
        }
        confirm = confirm_it->get<bool>();
    }
    const std::string content = content_it->get<std::string>();
    const std::string expected_etag = etag_it->get<std::string>();

    const std::string strategy_id = id;
    const bool enabled = strategy_enabled_flag(snapshot);
    const std::string state = strategy_status_state(process_mirror_.get(), id);
    const bool restart_pending = strategy_restart_pending_flag(process_mirror_.get(), id);
    const bool writable = strategy_workspace_writable(snapshot, process_mirror_.get(), id);
    std::vector<std::filesystem::path> lock_paths;
    if (const auto target = pure_workspace_write_target(snapshot, path, configs_dir, home_dir);
        target.has_value()) {
        lock_paths.push_back(*target);
    }
    std::shared_ptr<WriteLockGuard> hold;
    if (!lock_paths.empty()) {
        if (!write_locks_->try_acquire(lock_paths)) {
            ctx.failed("save", path, "file_busy");
            callback(error_with_code(drogon::k409Conflict, "file busy", "file_busy"));
            return;
        }
        hold = std::make_shared<WriteLockGuard>();
        hold->locks = write_locks_.get();
        hold->paths = std::move(lock_paths);
    }
    auto cleanup =
        hold ? std::function<void()>([hold]() { hold->release(); }) : std::function<void()>{};
    run_pool_task_locked(
        /*transfer=*/false, std::move(cleanup),
        [snapshot, configs_dir, home_dir, path, content, expected_etag, enabled, state,
         restart_pending, writable, confirm, strategy_id, ctx]() -> drogon::HttpResponsePtr {
            const auto resolved =
                resolve_strategy_workspace_path(snapshot, path, configs_dir, home_dir);
            switch (resolved.status) {
                case StrategyWorkspacePathStatus::InvalidPath:
                    ctx.failed("save", path, "invalid_path");
                    return error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path");
                case StrategyWorkspacePathStatus::Forbidden:
                    ctx.failed("save", path, "file_forbidden");
                    return error_with_code(drogon::k403Forbidden, "file forbidden",
                                           "file_forbidden");
                case StrategyWorkspacePathStatus::NotFound:
                    ctx.failed("save", path, "file_not_found");
                    return error_with_code(drogon::k404NotFound, "file not found",
                                           "file_not_found");
                case StrategyWorkspacePathStatus::Ok:
                    break;
            }
            const auto norm = resolved.normalized;
            const std::string audit_path = strategy_audit_path_label(snapshot, norm, configs_dir);
            std::error_code status_ec;
            const auto target_status = std::filesystem::symlink_status(norm, status_ec);
            if (status_ec) {
                ctx.failed("save", audit_path, "file_not_found");
                return error_with_code(drogon::k404NotFound, "file not found", "file_not_found");
            }
            if (target_status.type() != std::filesystem::file_type::regular) {
                ctx.failed("save", audit_path, "not_text_file");
                return error_with_code(drogon::k400BadRequest, "not text file", "not_text_file");
            }
            const auto registered = collect_registered_paths(snapshot, configs_dir);
            if (!registered.exe.empty() && norm == registered.exe) {
                ctx.failed("save", audit_path, "file_forbidden");
                return error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden");
            }
            if (!registered.config.empty() && norm == registered.config) {
                // 配置目标复用配置保存核心（门禁 / confirm / etag / 校验 / 原子写同一实现）。
                const std::string content_sha256 = strategy_sha256_hex(content);
                const auto saved = save_registered_config_content(
                    norm, content, expected_etag, enabled, state, restart_pending,
                    /*require_confirm=*/true, confirm,
                    ctx.config_save_hooks("save", audit_path, norm, content_sha256,
                                          content.size()));
                return make_config_save_response(saved, strategy_id, norm, content.size());
            }

            const auto probe = probe_strategy_regular_file(norm, /*with_text_prefix=*/true);
            if (!probe.ok) {
                ctx.failed("save", audit_path, "file_not_found");
                return error_with_code(drogon::k404NotFound, "file not found", "file_not_found");
            }
            if (!probe.is_text) {
                ctx.failed("save", audit_path, "not_text_file");
                return error_with_code(drogon::k400BadRequest, "not text file", "not_text_file");
            }
            // 既有文件 >1 MiB 只读（entry 标 too_large / editable=false）：即使新内容 ≤1 MiB
            // 且 etag 正确也拒绝，避免把大文件按截断视图覆盖写小（契约 rest §2.14「绝不把截断
            // 内容作为可编辑内容写回」）。
            if (probe.size > static_cast<std::uint64_t>(kStrategyFileReadLimit)) {
                ctx.failed("save", audit_path, "file_too_large");
                return error_with_code(drogon::k413RequestEntityTooLarge, "file too large",
                                       "file_too_large");
            }
            if (!writable) {
                ctx.failed("save", audit_path, "strategy_read_only");
                return error_with_code(drogon::k409Conflict, "strategy read only",
                                       "strategy_read_only");
            }
            if (workspace_path_protected(registered, norm, /*ancestor_of_registered=*/false) &&
                !confirm) {
                ctx.failed("save", audit_path, "confirmation_required");
                return error_with_code(drogon::k409Conflict, "confirmation required",
                                       "confirmation_required");
            }
            if (expected_etag != strategy_file_etag_from_probe(probe)) {
                ctx.failed("save", audit_path, "etag_mismatch");
                return error_with_code(drogon::k409Conflict, "etag mismatch", "etag_mismatch");
            }
            if (content.size() > kStrategyFileReadLimit) {
                ctx.failed("save", audit_path, "file_too_large");
                return error_with_code(drogon::k413RequestEntityTooLarge, "file too large",
                                       "file_too_large");
            }
            if (content.find('\0') != std::string::npos) {
                ctx.failed("save", audit_path, "invalid_text_content");
                return error_with_code(drogon::k400BadRequest, "invalid text content",
                                       "invalid_text_content");
            }
            // 覆盖写前保留旧版本快照（best effort：失败不阻断保存，内部已 ERROR 日志）。
            ctx.snapshot_version("save", audit_path, norm);
            const auto written = write_strategy_text_atomic(norm, content);
            if (!written.ok) {
                ctx.failed("save", audit_path, "write_failed");
                SPDLOG_ERROR("strategy file write failed | strategy={} path=\"{}\"", strategy_id,
                             norm.string());
                return error_with_code(drogon::k500InternalServerError, "file write failed",
                                       "file_write_failed");
            }
            ctx.ok("save", audit_path, static_cast<std::int64_t>(content.size()),
                   strategy_sha256_hex(content));
            SPDLOG_INFO("strategy file saved | strategy={} size={} etag={}", strategy_id,
                        content.size(), written.etag);
            return json_response(drogon::k200OK,
                                 nlohmann::json{{"ok", true}, {"etag", written.etag}});
        },
        std::move(callback), ctx.pool_failure("save", path));
}

void StrategyCtrl::stat_registered_file(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const auto kind = parse_strategy_file_kind(req->getParameter("kind"));
    if (!kind.has_value()) {
        callback(error_with_code(drogon::k400BadRequest, "invalid file kind", "invalid_file_kind"));
        return;
    }
    const nlohmann::json snapshot = *config;
    const StrategyFileKind file_kind = *kind;
    const bool writable = strategy_workspace_writable(snapshot, process_mirror_.get(), id);
    run_pool_task(
        /*transfer=*/false,
        [snapshot, file_kind, writable]() -> drogon::HttpResponsePtr {
            const auto configs_dir = dztrader::paths::configs();
            const auto resolved = resolve_strategy_file_path(snapshot, file_kind, configs_dir);
            if (resolved.status == StrategyPathStatus::NotRegistered) {
                return error_with_code(drogon::k404NotFound, "file not registered",
                                       "file_not_registered");
            }
            if (resolved.status == StrategyPathStatus::Forbidden) {
                return error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden");
            }
            if (strategy_registered_file_has_symlink_component(snapshot, file_kind)) {
                return error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden");
            }
            const auto root_norm = strategy_workspace_root(snapshot);
            const auto registered = collect_registered_paths(snapshot, configs_dir);
            const std::string name = resolved.path.filename().string();
            std::optional<std::string> relative;
            if (const auto in_root = relative_in_root(resolved.path, root_norm);
                in_root.has_value()) {
                relative = *in_root;
            }
            auto built = build_workspace_entry(resolved.path, name, relative, /*registered=*/true,
                                               writable, registered.exe,
                                               /*with_text_prefix=*/true);
            if (!built.has_value()) {
                return error_with_code(drogon::k404NotFound, "file not found", "file_not_found");
            }
            if (built->regular && built->text) {
                append_text_metadata(built->json, built->probe);
            }
            return json_response(drogon::k200OK, built->json);
        },
        std::move(callback));
}

void StrategyCtrl::download_registered_file(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const auto kind = parse_strategy_file_kind(req->getParameter("kind"));
    const StrategyFileAuditContext ctx{repo_, backup_root_, retention_config_,
                                       strategy_request_actor(req), id};
    if (!kind.has_value()) {
        ctx.failed("download", "", "invalid_file_kind");
        callback(error_with_code(drogon::k400BadRequest, "invalid file kind", "invalid_file_kind"));
        return;
    }
    const nlohmann::json snapshot = *config;
    const StrategyFileKind file_kind = *kind;
    const std::string audit_path = registered_kind_label(file_kind);
    run_pool_task(
        /*transfer=*/true,
        [snapshot, file_kind, req, audit_path, ctx]() -> drogon::HttpResponsePtr {
            const auto configs_dir = dztrader::paths::configs();
            const auto resolved = resolve_strategy_file_path(snapshot, file_kind, configs_dir);
            if (resolved.status == StrategyPathStatus::NotRegistered) {
                ctx.failed("download", audit_path, "file_not_registered");
                return error_with_code(drogon::k404NotFound, "file not registered",
                                       "file_not_registered");
            }
            if (resolved.status == StrategyPathStatus::Forbidden) {
                ctx.failed("download", audit_path, "file_forbidden");
                return error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden");
            }
            if (strategy_registered_file_has_symlink_component(snapshot, file_kind)) {
                ctx.failed("download", audit_path, "file_forbidden");
                return error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden");
            }
            std::error_code ec;
            const auto status = std::filesystem::status(resolved.path, ec);
            if (ec || status.type() != std::filesystem::file_type::regular) {
                ctx.failed("download", audit_path, "file_not_found");
                return error_with_code(drogon::k404NotFound, "file not found", "file_not_found");
            }
            const auto size = std::filesystem::file_size(resolved.path, ec);
            if (ec) {
                ctx.failed("download", audit_path, "file_not_found");
                return error_with_code(drogon::k404NotFound, "file not found", "file_not_found");
            }
            auto response = make_strategy_download_response(req, resolved.path,
                                                            static_cast<std::uint64_t>(size),
                                                            resolved.path.filename().string());
            const auto code =
                response ? response->getStatusCode() : drogon::k500InternalServerError;
            if (code == drogon::k200OK || code == drogon::k206PartialContent) {
                ctx.ok("download", audit_path, static_cast<std::int64_t>(size), std::nullopt);
            } else {
                ctx.failed("download", audit_path, download_audit_failure_reason(response));
            }
            return response;
        },
        std::move(callback), ctx.pool_failure("download", audit_path));
}

void StrategyCtrl::download_log(const drogon::HttpRequestPtr& req,
                                std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                                const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const std::string name = req->getParameter("name");
    const nlohmann::json snapshot = *config;
    const StrategyFileAuditContext ctx{repo_, backup_root_, retention_config_,
                                       strategy_request_actor(req), id};
    const std::string audit_path = log_audit_label(name);
    run_pool_task(
        /*transfer=*/true,
        [snapshot, name, req, audit_path, ctx]() -> drogon::HttpResponsePtr {
            const auto lookup = lookup_log_target(snapshot, name, dztrader::paths::configs(),
                                                  dztrader::paths::home());
            switch (lookup.status) {
                case LogTargetStatus::NotRegistered:
                    ctx.failed("download", audit_path, "file_not_registered");
                    return error_with_code(drogon::k404NotFound, "file not registered",
                                           "file_not_registered");
                case LogTargetStatus::InvalidName:
                    ctx.failed("download", audit_path, "invalid_log_name");
                    return error_with_code(drogon::k400BadRequest, "invalid log name",
                                           "invalid_log_name");
                case LogTargetStatus::Forbidden:
                    ctx.failed("download", audit_path, "file_forbidden");
                    return error_with_code(drogon::k403Forbidden, "file forbidden",
                                           "file_forbidden");
                case LogTargetStatus::Ok:
                    break;
            }
            std::error_code ec;
            const auto status = std::filesystem::status(lookup.target, ec);
            if (ec || status.type() != std::filesystem::file_type::regular) {
                ctx.failed("download", audit_path, "log_not_found");
                return error_with_code(drogon::k404NotFound, "log not found", "log_not_found");
            }
            const auto size = std::filesystem::file_size(lookup.target, ec);
            if (ec) {
                ctx.failed("download", audit_path, "log_not_found");
                return error_with_code(drogon::k404NotFound, "log not found", "log_not_found");
            }
            auto response = make_strategy_download_response(req, lookup.target,
                                                            static_cast<std::uint64_t>(size), name);
            const auto code =
                response ? response->getStatusCode() : drogon::k500InternalServerError;
            if (code == drogon::k200OK || code == drogon::k206PartialContent) {
                ctx.ok("download", audit_path, static_cast<std::int64_t>(size), std::nullopt);
            } else {
                ctx.failed("download", audit_path, download_audit_failure_reason(response));
            }
            return response;
        },
        std::move(callback), ctx.pool_failure("download", audit_path));
}

// ---------------------------------------------------------------------------
// 策略文件工作区文件管理端点（admin；契约 rest §2.14 / ADR 0099，issue #1315）
// ---------------------------------------------------------------------------

void StrategyCtrl::upload_workspace_file(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const nlohmann::json snapshot = *config;
    const auto configs_dir = dztrader::paths::configs();
    const auto home_dir = dztrader::paths::home();
    const StrategyFileAuditContext ctx{repo_, backup_root_, retention_config_,
                                       strategy_request_actor(req), id};
    const std::string path = req->getParameter("path");
    bool confirm = false;
    if (!parse_upload_confirm_query(req, confirm)) {
        ctx.failed("upload", path, "invalid_body");
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    if (path.empty()) {
        ctx.failed("upload", "", "invalid_path");
        callback(error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path"));
        return;
    }
    if (req->getBody().size() > kStrategyUploadLimit) {
        ctx.failed("upload", path, "file_too_large");
        callback(
            error_with_code(drogon::k413RequestEntityTooLarge, "file too large", "file_too_large"));
        return;
    }
    const std::string strategy_id = id;
    const bool enabled = strategy_enabled_flag(snapshot);
    const std::string state = strategy_status_state(process_mirror_.get(), id);
    const bool restart_pending = strategy_restart_pending_flag(process_mirror_.get(), id);
    const bool writable = strategy_workspace_writable(snapshot, process_mirror_.get(), id);
    std::vector<std::filesystem::path> lock_paths;
    if (const auto target = pure_workspace_write_target(snapshot, path, configs_dir, home_dir);
        target.has_value()) {
        lock_paths.push_back(*target);
    }
    std::shared_ptr<WriteLockGuard> hold;
    if (!lock_paths.empty()) {
        if (!write_locks_->try_acquire(lock_paths)) {
            ctx.failed("upload", path, "file_busy");
            callback(error_with_code(drogon::k409Conflict, "file busy", "file_busy"));
            return;
        }
        hold = std::make_shared<WriteLockGuard>();
        hold->locks = write_locks_.get();
        hold->paths = std::move(lock_paths);
    }
    auto cleanup =
        hold ? std::function<void()>([hold]() { hold->release(); }) : std::function<void()>{};
    run_pool_task_locked(
        /*transfer=*/true, std::move(cleanup),
        [snapshot, configs_dir, home_dir, path, confirm, enabled, state, restart_pending, writable,
         strategy_id, req, ctx]() -> drogon::HttpResponsePtr {
            const std::string_view bytes = req->getBody();
            const auto resolved =
                resolve_strategy_workspace_write_path(snapshot, path, configs_dir, home_dir);
            switch (resolved.status) {
                case StrategyWorkspacePathStatus::InvalidPath:
                    ctx.failed("upload", path, "invalid_path");
                    return error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path");
                case StrategyWorkspacePathStatus::Forbidden:
                    ctx.failed("upload", path, "file_forbidden");
                    return error_with_code(drogon::k403Forbidden, "file forbidden",
                                           "file_forbidden");
                case StrategyWorkspacePathStatus::NotFound:
                    ctx.failed("upload", path, "file_not_found");
                    return error_with_code(drogon::k404NotFound, "file not found",
                                           "file_not_found");
                case StrategyWorkspacePathStatus::Ok:
                    break;
            }
            const auto norm = resolved.normalized;
            const std::string audit_path = strategy_audit_path_label(snapshot, norm, configs_dir);
            const std::string sha256 = strategy_sha256_hex(bytes);
            if (resolved.exists && !resolved.is_regular) {
                ctx.failed("upload", audit_path, "not_text_file");
                return error_with_code(drogon::k400BadRequest, "not text file", "not_text_file");
            }
            const auto registered = collect_registered_paths(snapshot, configs_dir);
            const bool is_config_target = !registered.config.empty() && norm == registered.config;
            if (resolved.exists) {
                if (is_config_target) {
                    const auto saved = save_registered_config_bytes(
                        norm, bytes, enabled, state, restart_pending, /*require_confirm=*/true,
                        confirm,
                        ctx.config_save_hooks("upload", audit_path, norm, sha256, bytes.size()));
                    if (saved.status == StrategyConfigSaveStatus::Ok) {
                        SPDLOG_INFO(
                            "strategy file uploaded | strategy={} path=\"{}\" size={} sha256={} "
                            "replaced={}",
                            strategy_id, norm.string(), bytes.size(), sha256, true);
                        return json_response(
                            drogon::k200OK,
                            nlohmann::json{{"ok", true}, {"replaced", true}, {"etag", saved.etag}});
                    }
                    return make_config_save_response(saved, strategy_id, norm, bytes.size());
                }
                if (!writable) {
                    ctx.failed("upload", audit_path, "strategy_read_only");
                    return error_with_code(drogon::k409Conflict, "strategy read only",
                                           "strategy_read_only");
                }
                if (workspace_path_protected(registered, norm, /*ancestor_of_registered=*/false) &&
                    !confirm) {
                    ctx.failed("upload", audit_path, "confirmation_required");
                    return error_with_code(drogon::k409Conflict, "confirmation required",
                                           "confirmation_required");
                }
                // 覆盖写前保留旧版本快照（best effort）。
                ctx.snapshot_version("upload", audit_path, norm);
                const auto written = write_strategy_upload_atomic(norm, bytes, true);
                if (!written.ok) {
                    ctx.failed("upload", audit_path, "write_failed");
                    SPDLOG_ERROR(
                        "strategy file upload failed | strategy={} path=\"{}\" "
                        "error=\"write failed\"",
                        strategy_id, norm.string());
                    return error_with_code(drogon::k500InternalServerError, "file write failed",
                                           "file_write_failed");
                }
                ctx.ok("upload", audit_path, static_cast<std::int64_t>(bytes.size()), sha256);
                SPDLOG_INFO(
                    "strategy file uploaded | strategy={} path=\"{}\" size={} sha256={} "
                    "replaced={}",
                    strategy_id, norm.string(), bytes.size(), sha256, true);
                nlohmann::json response = {{"ok", true}, {"replaced", true}};
                if (!written.etag.empty()) {
                    response["etag"] = written.etag;
                }
                return json_response(drogon::k200OK, response);
            }
            if (is_config_target) {
                const auto saved = save_registered_config_bytes(
                    norm, bytes, enabled, state, restart_pending, /*require_confirm=*/false,
                    /*confirmed=*/false,
                    ctx.config_save_hooks("upload", audit_path, norm, sha256, bytes.size()));
                if (saved.status == StrategyConfigSaveStatus::Ok) {
                    SPDLOG_INFO(
                        "strategy file uploaded | strategy={} path=\"{}\" size={} sha256={} "
                        "replaced={}",
                        strategy_id, norm.string(), bytes.size(), sha256, false);
                    nlohmann::json response = {{"ok", true}, {"replaced", false}};
                    if (!saved.etag.empty()) {
                        response["etag"] = saved.etag;
                    }
                    return json_response(drogon::k201Created, response);
                }
                return make_config_save_response(saved, strategy_id, norm, bytes.size());
            }
            const auto written = write_strategy_upload_atomic(norm, bytes, false);
            if (written.exists_conflict) {
                ctx.failed("upload", audit_path, "file_exists");
                return error_with_code(drogon::k409Conflict, "file exists", "file_exists");
            }
            if (!written.ok) {
                ctx.failed("upload", audit_path, "write_failed");
                SPDLOG_ERROR(
                    "strategy file upload failed | strategy={} path=\"{}\" "
                    "error=\"write failed\"",
                    strategy_id, norm.string());
                return error_with_code(drogon::k500InternalServerError, "file write failed",
                                       "file_write_failed");
            }
            ctx.ok("upload", audit_path, static_cast<std::int64_t>(bytes.size()), sha256);
            SPDLOG_INFO(
                "strategy file uploaded | strategy={} path=\"{}\" size={} sha256={} "
                "replaced={}",
                strategy_id, norm.string(), bytes.size(), sha256, false);
            nlohmann::json response = {{"ok", true}, {"replaced", false}};
            if (!written.etag.empty()) {
                response["etag"] = written.etag;
            }
            return json_response(drogon::k201Created, response);
        },
        std::move(callback), ctx.pool_failure("upload", path));
}

void StrategyCtrl::create_workspace_file(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const nlohmann::json snapshot = *config;
    const auto configs_dir = dztrader::paths::configs();
    const auto home_dir = dztrader::paths::home();
    const StrategyFileAuditContext ctx{repo_, backup_root_, retention_config_,
                                       strategy_request_actor(req), id};
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        ctx.failed("create", "", "invalid_json");
        callback(error_with_code(drogon::k400BadRequest, "invalid json", "invalid_json"));
        return;
    }
    if (!body.is_object()) {
        ctx.failed("create", "", "invalid_body");
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const auto path_it = body.find("path");
    const auto kind_it = body.find("kind");
    if (path_it == body.end() || !path_it->is_string() || kind_it == body.end() ||
        !kind_it->is_string()) {
        ctx.failed("create", strategy_json_string(body, "path"), "invalid_body");
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const std::string path = path_it->get<std::string>();
    const std::string kind = kind_it->get<std::string>();
    if (kind != "file" && kind != "directory") {
        ctx.failed("create", path, "invalid_body");
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const std::string strategy_id = id;
    std::vector<std::filesystem::path> lock_paths;
    if (const auto target = pure_workspace_write_target(snapshot, path, configs_dir, home_dir);
        target.has_value()) {
        lock_paths.push_back(*target);
    }
    std::shared_ptr<WriteLockGuard> hold;
    if (!lock_paths.empty()) {
        if (!write_locks_->try_acquire(lock_paths)) {
            ctx.failed("create", path, "file_busy");
            callback(error_with_code(drogon::k409Conflict, "file busy", "file_busy"));
            return;
        }
        hold = std::make_shared<WriteLockGuard>();
        hold->locks = write_locks_.get();
        hold->paths = std::move(lock_paths);
    }
    auto cleanup =
        hold ? std::function<void()>([hold]() { hold->release(); }) : std::function<void()>{};
    run_pool_task_locked(
        /*transfer=*/false, std::move(cleanup),
        [snapshot, configs_dir, home_dir, path, kind, strategy_id,
         ctx]() -> drogon::HttpResponsePtr {
            if (path.empty()) {
                ctx.failed("create", "", "invalid_path");
                return error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path");
            }
            const auto resolved =
                resolve_strategy_workspace_write_path(snapshot, path, configs_dir, home_dir);
            switch (resolved.status) {
                case StrategyWorkspacePathStatus::InvalidPath:
                    ctx.failed("create", path, "invalid_path");
                    return error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path");
                case StrategyWorkspacePathStatus::Forbidden:
                    ctx.failed("create", path, "file_forbidden");
                    return error_with_code(drogon::k403Forbidden, "file forbidden",
                                           "file_forbidden");
                case StrategyWorkspacePathStatus::NotFound:
                    ctx.failed("create", path, "file_not_found");
                    return error_with_code(drogon::k404NotFound, "file not found",
                                           "file_not_found");
                case StrategyWorkspacePathStatus::Ok:
                    break;
            }
            const auto target = resolved.normalized;
            const std::string audit_path = strategy_audit_path_label(snapshot, target, configs_dir);
            if (resolved.exists) {
                ctx.failed("create", audit_path, "file_exists");
                return error_with_code(drogon::k409Conflict, "file exists", "file_exists");
            }
            if (kind == "directory") {
                std::error_code ec;
                const bool created = std::filesystem::create_directory(target, ec);
                if (!created) {
                    std::error_code exists_ec;
                    if (std::filesystem::exists(target, exists_ec)) {
                        ctx.failed("create", audit_path, "file_exists");
                        return error_with_code(drogon::k409Conflict, "file exists", "file_exists");
                    }
                    ctx.failed("create", audit_path, "write_failed");
                    SPDLOG_ERROR(
                        "strategy file create failed | strategy={} path=\"{}\" "
                        "error=\"{}\"",
                        strategy_id, target.string(),
                        ec ? ec.message() : std::string("create failed"));
                    return error_with_code(drogon::k500InternalServerError, "file write failed",
                                           "file_write_failed");
                }
            } else {
                const int rc = create_empty_file_exclusive(target);
                if (rc == 1) {
                    ctx.failed("create", audit_path, "file_exists");
                    return error_with_code(drogon::k409Conflict, "file exists", "file_exists");
                }
                if (rc != 0) {
                    ctx.failed("create", audit_path, "write_failed");
                    SPDLOG_ERROR(
                        "strategy file create failed | strategy={} path=\"{}\" "
                        "error=\"{}\"",
                        strategy_id, target.string(),
                        std::error_code(errno, std::generic_category()).message());
                    return error_with_code(drogon::k500InternalServerError, "file write failed",
                                           "file_write_failed");
                }
            }
            const std::string relative = validate_strategy_relative_path(path).value_or(path);
            if (kind == "directory") {
                ctx.ok("create", audit_path, std::int64_t{0}, std::nullopt);
            } else {
                ctx.ok("create", audit_path, std::int64_t{0}, strategy_sha256_hex(""));
            }
            SPDLOG_INFO("strategy file created | strategy={} path=\"{}\" kind={}", strategy_id,
                        relative, kind);
            return json_response(drogon::k201Created,
                                 nlohmann::json{{"ok", true}, {"path", relative}});
        },
        std::move(callback), ctx.pool_failure("create", path));
}

void StrategyCtrl::move_workspace_file(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const nlohmann::json snapshot = *config;
    const auto configs_dir = dztrader::paths::configs();
    const auto home_dir = dztrader::paths::home();
    const StrategyFileAuditContext ctx{repo_, backup_root_, retention_config_,
                                       strategy_request_actor(req), id};
    auto read_move_body = [&](nlohmann::json& body, std::string& from, std::string& to,
                              bool& confirm) -> drogon::HttpResponsePtr {
        try {
            body = nlohmann::json::parse(req->getBody());
        } catch (const std::exception&) {
            ctx.failed("move", "", "invalid_json");
            return error_with_code(drogon::k400BadRequest, "invalid json", "invalid_json");
        }
        if (!body.is_object()) {
            ctx.failed("move", "", "invalid_body");
            return error_with_code(drogon::k400BadRequest, "bad request", "invalid_body");
        }
        const auto from_it = body.find("from");
        const auto to_it = body.find("to");
        if (from_it == body.end() || !from_it->is_string() || to_it == body.end() ||
            !to_it->is_string()) {
            ctx.failed("move", strategy_json_string(body, "to"), "invalid_body");
            return error_with_code(drogon::k400BadRequest, "bad request", "invalid_body");
        }
        from = from_it->get<std::string>();
        to = to_it->get<std::string>();
        const std::string action = strategy_move_action_name(snapshot, from, to);
        if (const auto confirm_it = body.find("confirm"); confirm_it != body.end()) {
            if (!confirm_it->is_boolean()) {
                ctx.failed(action, to, "invalid_body");
                return error_with_code(drogon::k400BadRequest, "bad request", "invalid_body");
            }
            confirm = confirm_it->get<bool>();
        }
        return {};
    };
    nlohmann::json body;
    std::string from;
    std::string to;
    bool confirm = false;
    if (auto error = read_move_body(body, from, to, confirm)) {
        callback(std::move(error));
        return;
    }
    const std::string strategy_id = id;
    const bool writable = strategy_workspace_writable(snapshot, process_mirror_.get(), id);
    const std::string action = strategy_move_action_name(snapshot, from, to);
    std::vector<std::filesystem::path> lock_paths;
    if (const auto target = pure_workspace_write_target(snapshot, from, configs_dir, home_dir);
        target.has_value()) {
        lock_paths.push_back(*target);
    }
    if (const auto target = pure_workspace_write_target(snapshot, to, configs_dir, home_dir);
        target.has_value() &&
        std::find(lock_paths.begin(), lock_paths.end(), *target) == lock_paths.end()) {
        lock_paths.push_back(*target);
    }
    std::shared_ptr<WriteLockGuard> hold;
    if (!lock_paths.empty()) {
        if (!write_locks_->try_acquire(lock_paths)) {
            ctx.failed(action, to, "file_busy");
            callback(error_with_code(drogon::k409Conflict, "file busy", "file_busy"));
            return;
        }
        hold = std::make_shared<WriteLockGuard>();
        hold->locks = write_locks_.get();
        hold->paths = std::move(lock_paths);
    }
    auto cleanup =
        hold ? std::function<void()>([hold]() { hold->release(); }) : std::function<void()>{};
    run_pool_task_locked(
        /*transfer=*/false, std::move(cleanup),
        [snapshot, configs_dir, home_dir, from, to, confirm, writable, strategy_id, action,
         ctx]() -> drogon::HttpResponsePtr {
            // 1. 路径语法校验（from / to 任一非法 → 400 invalid_path）。
            const auto from_valid = validate_strategy_relative_path(from);
            const auto to_valid = validate_strategy_relative_path(to);
            if (!from_valid.has_value() || !to_valid.has_value()) {
                ctx.failed(action, to, "invalid_path");
                return error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path");
            }
            // 2. 源为根（空串）→ 403 file_forbidden。
            if (from.empty()) {
                ctx.failed(action, to, "file_forbidden");
                return error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden");
            }
            // 3. resolve from（必须存在；symlink / 系统目录 403）。
            const auto from_resolved =
                resolve_strategy_workspace_path(snapshot, from, configs_dir, home_dir);
            switch (from_resolved.status) {
                case StrategyWorkspacePathStatus::InvalidPath:
                    ctx.failed(action, to, "invalid_path");
                    return error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path");
                case StrategyWorkspacePathStatus::Forbidden:
                    ctx.failed(action, to, "file_forbidden");
                    return error_with_code(drogon::k403Forbidden, "file forbidden",
                                           "file_forbidden");
                case StrategyWorkspacePathStatus::NotFound:
                    ctx.failed(action, to, "file_not_found");
                    return error_with_code(drogon::k404NotFound, "file not found",
                                           "file_not_found");
                case StrategyWorkspacePathStatus::Ok:
                    break;
            }
            const auto from_norm = from_resolved.normalized;
            if (from_norm.empty() || from_norm == from_resolved.root_norm) {
                ctx.failed(action, to, "file_forbidden");
                return error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden");
            }
            // 4. to 是 from 的后代（from/ 前缀，含 from 为文件情形）→ 400 invalid_path。
            if (!to.empty()) {
                const auto to_candidate = platform::normalize_strategy_path(
                    from_resolved.root_norm / std::filesystem::path(*to_valid));
                if (!to_candidate.empty() && to_candidate != from_norm &&
                    platform::path_within(to_candidate, from_norm)) {
                    ctx.failed(action, to, "invalid_path");
                    return error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path");
                }
            }
            // 5. resolve write target to（父目录缺失 / 非目录 404；symlink / 系统目录 403）。
            const auto to_resolved =
                resolve_strategy_workspace_write_path(snapshot, to, configs_dir, home_dir);
            switch (to_resolved.status) {
                case StrategyWorkspacePathStatus::InvalidPath:
                    ctx.failed(action, to, "invalid_path");
                    return error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path");
                case StrategyWorkspacePathStatus::Forbidden:
                    ctx.failed(action, to, "file_forbidden");
                    return error_with_code(drogon::k403Forbidden, "file forbidden",
                                           "file_forbidden");
                case StrategyWorkspacePathStatus::NotFound:
                    ctx.failed(action, to, "file_not_found");
                    return error_with_code(drogon::k404NotFound, "file not found",
                                           "file_not_found");
                case StrategyWorkspacePathStatus::Ok:
                    break;
            }
            const auto to_norm = to_resolved.normalized;
            const std::string audit_path =
                strategy_audit_path_label(snapshot, to_norm, configs_dir);
            // 6. 目标已存在（含 to=root）→ 409 file_exists。
            if (to_resolved.exists) {
                ctx.failed(action, audit_path, "file_exists");
                return error_with_code(drogon::k409Conflict, "file exists", "file_exists");
            }
            // 7. 状态门：仅 writable。
            if (!writable) {
                ctx.failed(action, audit_path, "strategy_read_only");
                return error_with_code(drogon::k409Conflict, "strategy read only",
                                       "strategy_read_only");
            }
            // 8. 受保护路径 / 含登记路径目录需 confirm。
            const auto registered = collect_registered_paths(snapshot, configs_dir);
            std::error_code dir_ec;
            const bool from_is_dir = std::filesystem::is_directory(from_norm, dir_ec);
            const bool protected_from =
                workspace_path_protected(registered, from_norm, from_is_dir);
            const bool protected_to =
                workspace_path_protected(registered, to_norm, /*ancestor_of_registered=*/false);
            if ((protected_from || protected_to) && !confirm) {
                ctx.failed(action, audit_path, "confirmation_required");
                return error_with_code(drogon::k409Conflict, "confirmation required",
                                       "confirmation_required");
            }
            std::error_code ec;
            std::filesystem::rename(from_norm, to_norm, ec);
            if (ec) {
                ctx.failed(action, audit_path, "write_failed");
                SPDLOG_ERROR(
                    "strategy file move failed | strategy={} from=\"{}\" to=\"{}\" "
                    "error=\"{}\"",
                    strategy_id, from_norm.string(), to_norm.string(), ec.message());
                return error_with_code(drogon::k500InternalServerError, "file write failed",
                                       "file_write_failed");
            }
            std::optional<std::int64_t> audit_size;
            std::optional<std::string> audit_sha;
            std::error_code stat_ec;
            const auto to_status = std::filesystem::symlink_status(to_norm, stat_ec);
            if (!stat_ec && to_status.type() == std::filesystem::file_type::regular) {
                const auto hash = strategy_backup_hash_file(to_norm);
                if (hash.ok) {
                    audit_size = hash.size;
                    audit_sha = hash.sha256;
                } else {
                    std::error_code size_ec;
                    const auto size = std::filesystem::file_size(to_norm, size_ec);
                    if (!size_ec) {
                        audit_size = static_cast<std::int64_t>(size);
                    }
                }
            }
            ctx.ok(action, audit_path, audit_size, audit_sha);
            SPDLOG_INFO("strategy file moved | strategy={} from=\"{}\" to=\"{}\"", strategy_id,
                        from_norm.string(), to_norm.string());
            return json_response(
                drogon::k200OK,
                nlohmann::json{{"ok", true}, {"from", *from_valid}, {"to", *to_valid}});
        },
        std::move(callback), ctx.pool_failure(action, to));
}

void StrategyCtrl::delete_workspace_file(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const nlohmann::json snapshot = *config;
    const auto configs_dir = dztrader::paths::configs();
    const auto home_dir = dztrader::paths::home();
    const StrategyFileAuditContext ctx{repo_, backup_root_, retention_config_,
                                       strategy_request_actor(req), id};
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        ctx.failed("delete", "", "invalid_json");
        callback(error_with_code(drogon::k400BadRequest, "invalid json", "invalid_json"));
        return;
    }
    if (!body.is_object()) {
        ctx.failed("delete", "", "invalid_body");
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const auto path_it = body.find("path");
    if (path_it == body.end() || !path_it->is_string()) {
        ctx.failed("delete", strategy_json_string(body, "path"), "invalid_body");
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const std::string path = path_it->get<std::string>();
    bool confirm = false;
    if (const auto confirm_it = body.find("confirm"); confirm_it != body.end()) {
        if (!confirm_it->is_boolean()) {
            ctx.failed("delete", path, "invalid_body");
            callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
            return;
        }
        confirm = confirm_it->get<bool>();
    }
    const std::string strategy_id = id;
    const bool writable = strategy_workspace_writable(snapshot, process_mirror_.get(), id);
    std::vector<std::filesystem::path> lock_paths;
    if (const auto target = pure_workspace_write_target(snapshot, path, configs_dir, home_dir);
        target.has_value()) {
        lock_paths.push_back(*target);
    }
    std::shared_ptr<WriteLockGuard> hold;
    if (!lock_paths.empty()) {
        if (!write_locks_->try_acquire(lock_paths)) {
            ctx.failed("delete", path, "file_busy");
            callback(error_with_code(drogon::k409Conflict, "file busy", "file_busy"));
            return;
        }
        hold = std::make_shared<WriteLockGuard>();
        hold->locks = write_locks_.get();
        hold->paths = std::move(lock_paths);
    }
    auto cleanup =
        hold ? std::function<void()>([hold]() { hold->release(); }) : std::function<void()>{};
    run_pool_task_locked(
        /*transfer=*/false, std::move(cleanup),
        [snapshot, configs_dir, home_dir, path, confirm, writable, strategy_id,
         ctx]() -> drogon::HttpResponsePtr {
            if (path.empty()) {
                ctx.failed("delete", "", "file_forbidden");
                return error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden");
            }
            if (!validate_strategy_relative_path(path).has_value()) {
                ctx.failed("delete", path, "invalid_path");
                return error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path");
            }
            const auto resolved =
                resolve_strategy_workspace_path(snapshot, path, configs_dir, home_dir);
            switch (resolved.status) {
                case StrategyWorkspacePathStatus::InvalidPath:
                    ctx.failed("delete", path, "invalid_path");
                    return error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path");
                case StrategyWorkspacePathStatus::Forbidden:
                    ctx.failed("delete", path, "file_forbidden");
                    return error_with_code(drogon::k403Forbidden, "file forbidden",
                                           "file_forbidden");
                case StrategyWorkspacePathStatus::NotFound:
                    ctx.failed("delete", path, "file_not_found");
                    return error_with_code(drogon::k404NotFound, "file not found",
                                           "file_not_found");
                case StrategyWorkspacePathStatus::Ok:
                    break;
            }
            const auto norm = resolved.normalized;
            if (norm.empty() || norm == resolved.root_norm) {
                ctx.failed("delete", path, "file_forbidden");
                return error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden");
            }
            const std::string audit_path = strategy_audit_path_label(snapshot, norm, configs_dir);
            if (!writable) {
                ctx.failed("delete", audit_path, "strategy_read_only");
                return error_with_code(drogon::k409Conflict, "strategy read only",
                                       "strategy_read_only");
            }
            const auto registered = collect_registered_paths(snapshot, configs_dir);
            std::error_code dir_ec;
            const bool is_dir = std::filesystem::is_directory(norm, dir_ec);
            if (workspace_path_protected(registered, norm, is_dir) && !confirm) {
                ctx.failed("delete", audit_path, "confirmation_required");
                return error_with_code(drogon::k409Conflict, "confirmation required",
                                       "confirmation_required");
            }
            // 删除前先保留回收站备份；备份失败不删原目标。
            const auto backup = create_strategy_trash_backup(
                *ctx.repo, ctx.backup_root, ctx.strategy_id, audit_path, norm, is_dir, ctx.actor,
                "delete", ctx.retention, strategy_now_ms());
            if (!backup.ok) {
                ctx.failed("delete", audit_path, "backup_failed");
                SPDLOG_ERROR(
                    "strategy file delete backup failed | strategy={} path=\"{}\" error=\"{}\"",
                    strategy_id, norm.string(), backup.error);
                return error_with_code(drogon::k500InternalServerError, "file write failed",
                                       "file_write_failed");
            }
            std::error_code ec;
            if (is_dir) {
                std::filesystem::remove_all(norm, ec);
            } else {
                const bool removed = std::filesystem::remove(norm, ec);
                if (!ec && !removed) {
                    ec = std::make_error_code(std::errc::no_such_file_or_directory);
                }
            }
            if (ec) {
                // 原目标删除失败：清理刚写入的备份内容并标记为 purged。
                try {
                    if (const auto row = ctx.repo->get_strategy_file_backup(backup.backup_id);
                        row.has_value()) {
                        remove_strategy_backup_content(ctx.backup_root, *row);
                        ctx.repo->mark_strategy_file_backup_purged(backup.backup_id);
                    }
                } catch (...) {
                }
                ctx.failed("delete", audit_path, "write_failed");
                SPDLOG_ERROR(
                    "strategy file delete failed | strategy={} path=\"{}\" "
                    "error=\"{}\"",
                    strategy_id, norm.string(), ec.message());
                return error_with_code(drogon::k500InternalServerError, "file write failed",
                                       "file_write_failed");
            }
            ctx.ok("delete", audit_path, backup.size, backup.sha256);
            SPDLOG_INFO("strategy file deleted | strategy={} path=\"{}\"", strategy_id,
                        norm.string());
            return json_response(drogon::k200OK, nlohmann::json{{"ok", true}});
        },
        std::move(callback), ctx.pool_failure("delete", path));
}

// ---------------------------------------------------------------------------
// GET /api/strategies/{id}/files/trash（admin；契约 rest §2.14，issue #1316）
// ---------------------------------------------------------------------------
void StrategyCtrl::list_workspace_trash(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    std::vector<StrategyFileBackupRow> rows;
    try {
        rows = repo_->list_strategy_file_backups(id);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("strategy file trash list failed | strategy={} error=\"{}\"", id, e.what());
        callback(error_response(drogon::k500InternalServerError, "trash list failed"));
        return;
    } catch (...) {
        SPDLOG_ERROR("strategy file trash list failed | strategy={} error=\"unknown\"", id);
        callback(error_response(drogon::k500InternalServerError, "trash list failed"));
        return;
    }
    nlohmann::json items = nlohmann::json::array();
    for (const auto& row : rows) {
        nlohmann::json item = nlohmann::json::object();
        item["id"] = row.id;
        item["kind"] = row.kind;
        item["original_path"] = row.original_path;
        item["size"] = row.size;
        item["sha256"] = row.sha256;
        item["actor"] = row.actor;
        item["action"] = row.action;
        if (!row.reason.empty()) {
            item["reason"] = row.reason;
        }
        item["created_at"] = row.created_at;
        if (row.expires_at.has_value()) {
            item["expires_at"] = *row.expires_at;
        }
        item["state"] = row.state;
        items.push_back(std::move(item));
    }
    callback(json_response(drogon::k200OK, nlohmann::json{{"items", std::move(items)}}));
}

// ---------------------------------------------------------------------------
// GET /api/strategies/{id}/files/audit?before_id=&limit=（admin；契约 rest §2.14，issue #1316）
// ---------------------------------------------------------------------------
void StrategyCtrl::list_workspace_audit(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const auto& params = req->getParameters();
    std::optional<std::int64_t> before_id;
    if (const auto it = params.find("before_id"); it != params.end()) {
        std::uint64_t value = 0;
        if (!parse_strategy_uint64_decimal(it->second, value) || value == 0 ||
            value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
            return;
        }
        before_id = static_cast<std::int64_t>(value);
    }
    int limit = 200;
    if (const auto it = params.find("limit"); it != params.end()) {
        std::uint64_t value = 0;
        if (!parse_strategy_uint64_decimal(it->second, value) || value < 1 || value > 500) {
            callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
            return;
        }
        limit = static_cast<int>(value);
    }
    std::vector<StrategyFileAuditRow> rows;
    bool has_more = false;
    try {
        rows = repo_->list_strategy_file_audit(id, before_id, limit, has_more);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("strategy file audit query failed | strategy={} error=\"{}\"", id, e.what());
        callback(error_response(drogon::k500InternalServerError, "audit query failed"));
        return;
    } catch (...) {
        SPDLOG_ERROR("strategy file audit query failed | strategy={} error=\"unknown\"", id);
        callback(error_response(drogon::k500InternalServerError, "audit query failed"));
        return;
    }
    nlohmann::json items = nlohmann::json::array();
    for (const auto& row : rows) {
        nlohmann::json item = nlohmann::json::object();
        item["id"] = row.id;
        item["ts"] = row.ts;
        item["actor"] = row.actor;
        item["action"] = row.action;
        item["path"] = row.path;
        item["size"] = row.size.has_value() ? nlohmann::json(*row.size) : nlohmann::json(nullptr);
        item["sha256"] =
            row.sha256.has_value() ? nlohmann::json(*row.sha256) : nlohmann::json(nullptr);
        item["result"] = row.result;
        if (!row.reason.empty()) {
            item["reason"] = row.reason;
        }
        items.push_back(std::move(item));
    }
    nlohmann::json next_cursor = nullptr;
    if (has_more && !rows.empty()) {
        next_cursor = std::to_string(rows.back().id);
    }
    callback(json_response(
        drogon::k200OK,
        nlohmann::json{{"items", std::move(items)}, {"next_cursor", std::move(next_cursor)}}));
}

// ---------------------------------------------------------------------------
// POST /api/strategies/{id}/files/restore（admin；契约 rest §2.14，issue #1316）
// ---------------------------------------------------------------------------
void StrategyCtrl::restore_workspace_file(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const nlohmann::json snapshot = *config;
    const auto configs_dir = dztrader::paths::configs();
    const auto home_dir = dztrader::paths::home();
    const StrategyFileAuditContext ctx{repo_, backup_root_, retention_config_,
                                       strategy_request_actor(req), id};
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        ctx.failed("restore", "", "invalid_json");
        callback(error_with_code(drogon::k400BadRequest, "invalid json", "invalid_json"));
        return;
    }
    if (!body.is_object()) {
        ctx.failed("restore", "", "invalid_body");
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const auto backup_it = body.find("backup_id");
    std::int64_t backup_id = 0;
    bool backup_ok = false;
    if (backup_it != body.end() && backup_it->is_number_integer()) {
        if (backup_it->is_number_unsigned()) {
            const auto value = backup_it->get<std::uint64_t>();
            if (value > 0 &&
                value <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                backup_id = static_cast<std::int64_t>(value);
                backup_ok = true;
            }
        } else {
            const auto value = backup_it->get<std::int64_t>();
            if (value > 0) {
                backup_id = value;
                backup_ok = true;
            }
        }
    }
    if (!backup_ok) {
        ctx.failed("restore", "", "invalid_body");
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    bool target_provided = false;
    std::string target;
    if (const auto target_it = body.find("target"); target_it != body.end()) {
        if (!target_it->is_string()) {
            ctx.failed("restore", "", "invalid_body");
            callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
            return;
        }
        target_provided = true;
        target = target_it->get<std::string>();
    }
    std::optional<StrategyFileBackupRow> row;
    try {
        row = repo_->get_strategy_file_backup(backup_id);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("strategy file restore lookup failed | strategy={} backup_id={} error=\"{}\"",
                     id, backup_id, e.what());
        ctx.failed("restore", target_provided ? target : std::string(), "backup_lookup_failed");
        callback(error_response(drogon::k500InternalServerError, "restore failed"));
        return;
    }
    if (!row.has_value() || row->strategy_id != id) {
        // 备份行不属于目标策略时按不存在处理（不得跨策略恢复 / 标记他人备份）。
        ctx.failed("restore", target_provided ? target : std::string(), "file_not_found");
        callback(error_with_code(drogon::k404NotFound, "file not found", "file_not_found"));
        return;
    }
    if (row->state != "active") {
        // 备份状态先于目标路径 / 状态门（契约 rest §2.14：非 active → 404 file_not_found）。
        ctx.failed("restore", target_provided ? target : row->original_path, "backup_not_active");
        callback(error_with_code(drogon::k404NotFound, "file not found", "file_not_found"));
        return;
    }
    const std::string target_raw = target_provided ? target : row->original_path;
    const bool sentinel_target = !target_provided && (row->original_path.starts_with("kind:") ||
                                                      row->original_path.starts_with("logs:"));
    std::vector<std::filesystem::path> lock_paths;
    if (sentinel_target) {
        // 根外登记目标（kind:/logs:）也占应用层写目标锁，与工作区并发写互斥。
        const auto resolved_lock = resolve_strategy_backup_target_path(snapshot, row->original_path,
                                                                       configs_dir, home_dir);
        if (resolved_lock.status == StrategyWorkspacePathStatus::Ok &&
            !resolved_lock.normalized.empty()) {
            lock_paths.push_back(resolved_lock.normalized);
        }
    } else if (const auto lock_target =
                   pure_workspace_write_target(snapshot, target_raw, configs_dir, home_dir);
               lock_target.has_value()) {
        lock_paths.push_back(*lock_target);
    }
    std::shared_ptr<WriteLockGuard> hold;
    if (!lock_paths.empty()) {
        if (!write_locks_->try_acquire(lock_paths)) {
            ctx.failed("restore", target_raw, "file_busy");
            callback(error_with_code(drogon::k409Conflict, "file busy", "file_busy"));
            return;
        }
        hold = std::make_shared<WriteLockGuard>();
        hold->locks = write_locks_.get();
        hold->paths = std::move(lock_paths);
    }
    const bool enabled = strategy_enabled_flag(snapshot);
    const std::string state = strategy_status_state(process_mirror_.get(), id);
    const bool restart_pending = strategy_restart_pending_flag(process_mirror_.get(), id);
    const bool writable = strategy_workspace_writable(snapshot, process_mirror_.get(), id);
    const std::string strategy_id = id;
    const auto target_audit_fallback = target_raw;
    auto cleanup =
        hold ? std::function<void()>([hold]() { hold->release(); }) : std::function<void()>{};
    run_pool_task_locked(
        /*transfer=*/false, std::move(cleanup),
        [snapshot, configs_dir, home_dir, target_provided, target, row, ctx, enabled, state,
         restart_pending, writable, strategy_id]() -> drogon::HttpResponsePtr {
            std::string audit_path = target_provided ? target : row->original_path;
            StrategyWorkspacePathResult resolved;
            if (target_provided) {
                const auto validated = validate_strategy_relative_path(target);
                if (target.empty() || !validated.has_value() || validated->empty()) {
                    ctx.failed("restore", audit_path, "invalid_path");
                    return error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path");
                }
                resolved =
                    resolve_strategy_workspace_write_path(snapshot, target, configs_dir, home_dir);
            } else if (row->original_path.starts_with("kind:") ||
                       row->original_path.starts_with("logs:")) {
                resolved = resolve_strategy_backup_target_path(snapshot, row->original_path,
                                                               configs_dir, home_dir);
            } else {
                const auto validated = validate_strategy_relative_path(row->original_path);
                if (row->original_path.empty() || !validated.has_value() || validated->empty()) {
                    ctx.failed("restore", audit_path, "invalid_path");
                    return error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path");
                }
                resolved = resolve_strategy_workspace_write_path(snapshot, row->original_path,
                                                                 configs_dir, home_dir);
            }
            switch (resolved.status) {
                case StrategyWorkspacePathStatus::InvalidPath:
                    ctx.failed("restore", audit_path, "invalid_path");
                    return error_with_code(drogon::k400BadRequest, "invalid path", "invalid_path");
                case StrategyWorkspacePathStatus::Forbidden:
                    ctx.failed("restore", audit_path, "file_forbidden");
                    return error_with_code(drogon::k403Forbidden, "file forbidden",
                                           "file_forbidden");
                case StrategyWorkspacePathStatus::NotFound:
                    ctx.failed("restore", audit_path, "file_not_found");
                    return error_with_code(drogon::k404NotFound, "file not found",
                                           "file_not_found");
                case StrategyWorkspacePathStatus::Ok:
                    break;
            }
            const auto to_norm = resolved.normalized;
            audit_path = strategy_audit_path_label(snapshot, to_norm, configs_dir);
            if (resolved.exists) {
                ctx.failed("restore", audit_path, "file_exists");
                return error_with_code(drogon::k409Conflict, "file exists", "file_exists");
            }
            if (!writable) {
                ctx.failed("restore", audit_path, "strategy_read_only");
                return error_with_code(drogon::k409Conflict, "strategy read only",
                                       "strategy_read_only");
            }
            const auto registered = collect_registered_paths(snapshot, configs_dir);
            if (!registered.config.empty() && to_norm == registered.config) {
                if (const auto block =
                        strategy_config_edit_block_code(enabled, state, restart_pending)) {
                    ctx.failed("restore", audit_path, *block);
                    if (*block == "restart_pending") {
                        return error_with_code(drogon::k409Conflict, "restart pending",
                                               "restart_pending");
                    }
                    return error_with_code(drogon::k409Conflict, "strategy running",
                                           "strategy_running");
                }
            }
            const auto restored = restore_strategy_file_backup(*ctx.repo, ctx.backup_root, *row,
                                                               to_norm, strategy_now_ms());
            switch (restored.status) {
                case StrategyRestoreStatus::Ok:
                    ctx.ok("restore", audit_path, row->size, row->sha256);
                    SPDLOG_INFO("strategy file restored | strategy={} backup_id={} path=\"{}\"",
                                strategy_id, row->id, audit_path);
                    return json_response(drogon::k200OK,
                                         nlohmann::json{{"ok", true}, {"path", audit_path}});
                case StrategyRestoreStatus::TargetExists:
                    ctx.failed("restore", audit_path, "file_exists");
                    return error_with_code(drogon::k409Conflict, "file exists", "file_exists");
                case StrategyRestoreStatus::BackupMissing:
                    ctx.failed("restore", audit_path, "backup_missing");
                    return error_with_code(drogon::k500InternalServerError, "file write failed",
                                           "file_write_failed");
                case StrategyRestoreStatus::Corrupt:
                    ctx.failed("restore", audit_path, "backup_corrupt");
                    return error_with_code(drogon::k500InternalServerError, "file write failed",
                                           "file_write_failed");
                case StrategyRestoreStatus::WriteFailed:
                    ctx.failed("restore", audit_path, "write_failed");
                    return error_with_code(drogon::k500InternalServerError, "file write failed",
                                           "file_write_failed");
                case StrategyRestoreStatus::NotActive:
                    ctx.failed("restore", audit_path, "backup_not_active");
                    return error_with_code(drogon::k404NotFound, "file not found",
                                           "file_not_found");
                case StrategyRestoreStatus::BackupNotFound:
                    ctx.failed("restore", audit_path, "file_not_found");
                    return error_with_code(drogon::k404NotFound, "file not found",
                                           "file_not_found");
            }
            ctx.failed("restore", audit_path, "write_failed");
            return error_with_code(drogon::k500InternalServerError, "file write failed",
                                   "file_write_failed");
        },
        std::move(callback), ctx.pool_failure("restore", target_audit_fallback));
}

// ---------------------------------------------------------------------------
// GET /api/strategies/{id}/console/io（admin；契约 rest §2.14）
// ---------------------------------------------------------------------------
void StrategyCtrl::console_io(const drogon::HttpRequestPtr& req,
                              std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                              const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    if (!is_strategy_target(process_mirror_.get(), id)) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const auto parsed =
        parse_strategy_io_query(req->getParameter("before_id"), req->getParameter("limit"));
    if (!parsed.query.has_value()) {
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const auto outcome = strategy_io_query_.query(id, *parsed.query);
    if (outcome.availability != platform::StrategyIoAvailability::Ok) {
        SPDLOG_DEBUG("strategy console io degraded | strategy={} reason={}", id,
                     platform::strategy_io_reason_text(outcome.availability));
    }
    callback(json_response(drogon::k200OK, outcome.body));
}

// ---------------------------------------------------------------------------
// POST /api/strategies/{id}/console/input（admin；契约 rest §2.14「控制台输入」）
// ---------------------------------------------------------------------------
void StrategyCtrl::console_input(const drogon::HttpRequestPtr& req,
                                 std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                                 const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    if (!is_strategy_target(process_mirror_.get(), id)) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        callback(error_with_code(drogon::k400BadRequest, "invalid json", "invalid_json"));
        return;
    }
    if (!body.is_object()) {
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const auto content_it = body.find("content");
    if (content_it == body.end() || !content_it->is_string()) {
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const std::string content = content_it->get<std::string>();

    // 仅 state=Running 受理；status 缺失 / 非对象 / state 缺失或非字符串按 "Stopped"。
    if (strategy_status_state(process_mirror_.get(), id) != "Running") {
        callback(
            error_with_code(drogon::k409Conflict, "strategy not running", "strategy_not_running"));
        return;
    }
    // 单页上限（契约 strategy「页大小约束与单页截断」/ rest §2.14「控制台输入」）：
    // 就绪 writer 按事件通道页大小计算；shm_writer_ 为空时回退硬上限。超限 400 不截断。
    const std::size_t max_input_payload =
        shm_writer_ ? shm_writer_->max_ui_input_payload()
                    : static_cast<std::size_t>(io::kStrategyIoPayloadHardCap);
    if (content.size() > max_input_payload) {
        callback(error_with_code(drogon::k400BadRequest, "input too long", "input_too_long"));
        return;
    }
    if (!shm_writer_ || !shm_writer_->is_ready()) {
        SPDLOG_WARN("strategy console input rejected | reason=writer_not_ready strategy={}", id);
        callback(error_response(drogon::k503ServiceUnavailable, "shm writer not available"));
        return;
    }
    // 写失败不回显（契约 rest §2.14「控制台输入」：写通道失败 → 503 且不回显）。
    if (!shm_writer_->write_ui_input(id, content)) {
        SPDLOG_ERROR("strategy console input write failed | strategy={} bytes={}", id,
                     content.size());
        callback(error_response(drogon::k503ServiceUnavailable, "shm write failed"));
        return;
    }
    if (strategy_input_echo_) {
        strategy_input_echo_(id, content);
    }
    SPDLOG_INFO("strategy console input accepted | strategy={} bytes={}", id, content.size());
    callback(json_response(drogon::k200OK, nlohmann::json{{"ok", true}}));
}

// ---------------------------------------------------------------------------
// GET /api/strategy-console/config（任意已认证用户；契约 rest §2.14）
// ---------------------------------------------------------------------------
void StrategyCtrl::get_console_config(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    (void)req;  // 认证由 JWT advice 处理；本端点不要求 admin
    std::optional<nlohmann::json> config;
    if (process_mirror_) {
        config = process_mirror_->get_console_config();
    }
    if (!config.has_value()) {
        // 镜像未就绪（§2.8 先例：503，无 code）
        callback(error_response(drogon::k503ServiceUnavailable,
                                "strategy console config not available"));
        return;
    }
    callback(json_response(drogon::k200OK, *config));
}

// ---------------------------------------------------------------------------
// PUT /api/strategy-console/config（admin；契约 rest §2.14）
// ---------------------------------------------------------------------------
void StrategyCtrl::put_console_config(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        callback(error_with_code(drogon::k400BadRequest, "invalid json", "invalid_json"));
        return;
    }
    if (!body.is_object()) {
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    nlohmann::json payload;
    if (!extract_console_config(body, payload)) {
        callback(error_with_code(drogon::k400BadRequest, "invalid console config",
                                 "invalid_console_config"));
        return;
    }
    if (!shm_writer_ || !shm_writer_->is_ready()) {
        SPDLOG_WARN("strategy console config rejected | reason=writer_not_ready");
        callback(error_response(drogon::k503ServiceUnavailable, "shm writer not available"));
        return;
    }
    if (!shm_writer_->write_set_strategy_console_config(payload)) {
        SPDLOG_ERROR("strategy console config write failed");
        callback(error_response(drogon::k503ServiceUnavailable, "shm write failed"));
        return;
    }
    SPDLOG_INFO(
        "strategy console config written | max_rows_per_strategy={} max_age_days={} "
        "max_total_rows={} cleanup_interval_sec={}",
        payload["max_rows_per_strategy"].get<int64_t>(), payload["max_age_days"].get<int64_t>(),
        payload["max_total_rows"].get<int64_t>(), payload["cleanup_interval_sec"].get<int64_t>());
    callback(json_response(drogon::k200OK, nlohmann::json{{"ok", true}}));
}

drogon::HttpResponsePtr StrategyCtrl::make_strategy_download_response(
    const drogon::HttpRequestPtr& req,
    const std::filesystem::path& normalized_path,
    std::uint64_t file_size,
    const std::string& filename) {
    const std::string range_header = req->getHeader("Range");
    const bool has_range = !range_header.empty();
    std::optional<StrategyRangeRequest> range;
    if (has_range) {
        range = parse_strategy_range_header(range_header, file_size);
        if (!range.has_value()) {
            return error_with_code(drogon::k416RequestedRangeNotSatisfiable,
                                   "range not satisfiable", "range_not_satisfiable");
        }
    }
    drogon::HttpResponsePtr response;
    if (file_size == 0) {
        // 空文件：200 空 body、无 Content-Range（任何 Range 已在上方按 416 拒绝）。
        response = drogon::HttpResponse::newHttpResponse();
        response->setBody(std::string());
    } else if (has_range) {
        response = drogon::HttpResponse::newFileResponse(
            normalized_path.string(), static_cast<std::size_t>(range->offset),
            static_cast<std::size_t>(range->length), /*setContentRange=*/false,
            /*attachmentFileName=*/"", drogon::CT_APPLICATION_OCTET_STREAM,
            /*typeString=*/"", nullptr);
    } else {
        response = drogon::HttpResponse::newFileResponse(
            normalized_path.string(), 0, 0, /*setContentRange=*/false,
            /*attachmentFileName=*/"", drogon::CT_APPLICATION_OCTET_STREAM,
            /*typeString=*/"", nullptr);
    }
    if (!response || (response->getStatusCode() != drogon::k200OK &&
                      response->getStatusCode() != drogon::k206PartialContent)) {
        // 打开 / 区间校验在预检后被并发改动：按目标不存在处理。
        return error_with_code(drogon::k404NotFound, "file not found", "file_not_found");
    }
    response->setContentTypeCode(drogon::CT_APPLICATION_OCTET_STREAM);
    response->addHeader("Content-Disposition", "attachment; filename*=UTF-8''" +
                                                   percent_encode_strategy_filename(filename));
    response->addHeader("X-Content-Type-Options", "nosniff");
    response->addHeader("Accept-Ranges", "bytes");
    if (has_range) {
        response->setStatusCode(drogon::k206PartialContent);
        response->addHeader("Content-Range", "bytes " + std::to_string(range->offset) + "-" +
                                                 std::to_string(range->offset + range->length - 1) +
                                                 "/" + std::to_string(file_size));
    } else {
        response->setStatusCode(drogon::k200OK);
    }
    return response;
}

}  // namespace dztrader::webui
