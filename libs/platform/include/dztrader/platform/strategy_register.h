#ifndef DZTRADER_PLATFORM_STRATEGY_REGISTER_H_
#define DZTRADER_PLATFORM_STRATEGY_REGISTER_H_

#include <dztrader/platform/process.h>
#include <dztrader/process/reserved_process_names.h>

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace dztrader::platform {

/// 策略 ID 校验（契约 process：1–63 字节；仅 ASCII 字母/数字/`_`/`-`/`.`；`.` 为分段符，
/// 每段非空、首尾必须是字母或数字、中间可含 `[A-Za-z0-9_-]`（禁止 `.` 开头/结尾与连续
/// `..`、禁止 `_`/`-` 作段首尾）；原样保留大小写；第一段不得是 Windows 设备名
/// （con/prn/aux/nul/com1–com9/lpt1–lpt9，ASCII 大小写不敏感）；不得等于或命中系统保留
/// 进程名/前缀（单一登记表，ASCII 大小写不敏感）；`stg.` 开头允许。
/// 单一真相源：master 注册/修改校验与 dzweb REST 预校验共用。
/// 返回错误消息或 nullopt。
inline std::optional<std::string> validate_strategy_id(std::string_view id) {
    if (id.empty()) {
        return "strategy id must not be empty";
    }
    if (id.size() > 63) {
        return "strategy id too long (max 63)";
    }
    const auto is_ascii_alnum = [](char c) {
        const unsigned char uc = static_cast<unsigned char>(c);
        return (uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') || (uc >= '0' && uc <= '9');
    };
    for (const char c : id) {
        const unsigned char uc = static_cast<unsigned char>(c);
        const bool allowed = (uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') ||
                             (uc >= '0' && uc <= '9') || uc == '_' || uc == '.' || uc == '-';
        if (!allowed) {
            return "strategy id contains invalid character";
        }
    }
    // 点分段：每段非空、首尾为字母或数字（`_`/`-` 只能出现在段中）。
    bool in_segment = false;
    bool expect_alnum = true;
    char last_char = '\0';
    for (const char c : id) {
        if (c == '.') {
            if (!in_segment || !is_ascii_alnum(last_char)) {
                return "strategy id segments must start and end with a letter or digit";
            }
            in_segment = false;
            expect_alnum = true;
            last_char = '\0';
            continue;
        }
        if (expect_alnum && !is_ascii_alnum(c)) {
            return "strategy id segments must start and end with a letter or digit";
        }
        expect_alnum = false;
        in_segment = true;
        last_char = c;
    }
    if (!in_segment || !is_ascii_alnum(last_char)) {
        return "strategy id segments must start and end with a letter or digit";
    }
    // 第一段不得是 Windows 设备名（ASCII 大小写不敏感；带分段如 CON.x 同样拒绝）。
    const std::string_view first_segment = id.substr(0, id.find('.'));
    static constexpr std::string_view kWindowsDeviceNames[] = {
        "con",  "prn",  "aux",  "nul",  "com1", "com2", "com3", "com4", "com5", "com6", "com7",
        "com8", "com9", "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9",
    };
    for (const std::string_view device : kWindowsDeviceNames) {
        if (dztrader::process::ascii_iequals(first_segment, device)) {
            return "strategy id must not be a Windows device name";
        }
    }
    // 系统保留进程名/前缀（单一登记表；ASCII 大小写不敏感）。
    if (is_reserved_process_name(id)) {
        return "strategy id is reserved";
    }
    return std::nullopt;
}

/// 是否普通文件（不抛异常）。
inline bool is_regular_file_path(const std::filesystem::path& p) {
    std::error_code ec;
    return !p.empty() && std::filesystem::is_regular_file(p, ec) && !ec;
}

/// 是否存在的可执行普通文件（POSIX 检查 X_OK；Windows 无 POSIX 可执行位，沿用
/// data_import_service.cpp 的 executable_ready 口径：普通文件存在即视为可执行）。
inline bool is_executable_file(const std::filesystem::path& p) {
    if (!is_regular_file_path(p)) {
        return false;
    }
#if defined(_WIN32)
    return true;
#else
    return ::access(p.c_str(), X_OK) == 0;
#endif
}

/// 策略入口是否可用（契约 process：`exe` 存在且可执行）。
/// `kind=python` 的入口由解释器读取，只要求普通文件可读；native 要求可执行位。
inline bool is_strategy_exe_ready(const std::filesystem::path& exe, const std::string& kind) {
    if (kind == "python") {
        if (!is_regular_file_path(exe)) {
            return false;
        }
#if !defined(_WIN32)
        return ::access(exe.c_str(), R_OK) == 0;
#else
        return true;
#endif
    }
    return is_executable_file(exe);
}

/// 路径原始串是否含 `..` 路径成分（按平台路径分隔符解析；即使规范化后不越界也返回 true）。
inline bool has_parent_reference_component(const std::filesystem::path& path) {
    if (path.empty()) {
        return false;
    }
    for (const auto& component : path) {
        if (component == "..") {
            return true;
        }
    }
    return false;
}

/// 路径规范化（解析绝对路径与符号链接/.. 成分），不抛异常。
/// 最终成分沿符号链接链跟踪（含指向不存在目标的悬空链接，最多 40 跳），再 weakly_canonical
/// 解析中间已存在的符号链接成分。
inline std::filesystem::path normalize_strategy_path(const std::filesystem::path& p) {
    if (p.empty()) {
        return {};
    }
    std::error_code ec;
    std::filesystem::path current = p;
    if (!current.is_absolute()) {
        const auto abs = std::filesystem::absolute(current, ec);
        if (ec) {
            return current.lexically_normal();
        }
        current = abs;
    }
    current = current.lexically_normal();

    // 先沿符号链接链跟踪最终成分（含悬空链接），再交给 weakly_canonical 解析中间成分。
    for (int depth = 0; depth < 40; ++depth) {
        std::error_code sec;
        const auto status = std::filesystem::symlink_status(current, sec);
        if (sec || status.type() != std::filesystem::file_type::symlink) {
            break;
        }
        const auto target = std::filesystem::read_symlink(current, sec);
        if (sec) {
            break;
        }
        if (target.is_absolute()) {
            current = target.lexically_normal();
        } else {
            current = (current.parent_path() / target).lexically_normal();
        }
    }

    std::error_code cec;
    const auto canon = std::filesystem::weakly_canonical(current, cec);
    if (!cec) {
        return canon;
    }
    return current.lexically_normal();
}

/// child 是否等于或位于 parent 之下（两者先规范化）。
inline bool path_within(const std::filesystem::path& child, const std::filesystem::path& parent) {
    if (child.empty() || parent.empty()) {
        return false;
    }
    const auto c = normalize_strategy_path(child);
    const auto p = normalize_strategy_path(parent);
    auto ci = c.begin();
    for (auto pi = p.begin(); pi != p.end(); ++pi, ++ci) {
        if (ci == c.end() || *ci != *pi) {
            return false;
        }
    }
    return true;
}

/// 规范化路径是否命中系统配置（`dztraderd.json` / `webui.json` 或系统配置目录内任意路径，
/// 含目录自身）。`configs_dir` 为空时返回 false。
inline bool is_system_config_path(const std::filesystem::path& normalized_path,
                                  const std::filesystem::path& configs_dir) {
    if (normalized_path.empty() || configs_dir.empty()) {
        return false;
    }
    const auto norm = normalize_strategy_path(normalized_path);
    const auto configs_norm = normalize_strategy_path(configs_dir);
    for (const char* sys_name : {"dztraderd.json", "webui.json"}) {
        if (norm == normalize_strategy_path(configs_norm / sys_name)) {
            return true;
        }
    }
    return path_within(norm, configs_norm);
}

/// 校验策略可选路径字段（config_path/readme_path/logs_dir，契约 process）：
/// 原始串不得含 `..` 路径成分；规范化后不得指向入口文件、系统配置文件
/// （dztraderd.json / webui.json）或系统配置目录。相对路径按 work_dir 解析。
/// 返回错误消息或 nullopt。
inline std::optional<std::string> validate_strategy_path_field(
    const std::string& field,
    const std::string& value,
    const std::filesystem::path& work_dir,
    const std::filesystem::path& exe_path,
    const std::filesystem::path& configs_dir) {
    const std::filesystem::path raw(value);
    if (has_parent_reference_component(raw)) {
        return field + " must not contain parent directory references";
    }
    std::filesystem::path p = raw;
    if (!p.is_absolute()) {
        p = work_dir / p;
    }
    const auto norm = normalize_strategy_path(p);
    if (!exe_path.empty() && norm == normalize_strategy_path(exe_path)) {
        return field + " must not point to the entry file";
    }
    if (is_system_config_path(norm, configs_dir)) {
        return field + " must not point to system config";
    }
    return std::nullopt;
}

/// 注册策略条目的环境相关 predicate 与路径（master 用 registry、dzweb 用镜像预检）。
struct StrategyEntryContext {
    std::function<bool(const std::string&)> md_source_registered;
    std::filesystem::path configs_dir;  ///< 系统配置目录（paths::configs()）
};

/// 策略注册条目校验结果。
struct StrategyEntryValidation {
    std::optional<std::string> code;  ///< 机器码（契约 process RTN_STRATEGY_REGISTER）；通过时为空
    std::string error;                ///< 人类可读说明
    std::string name;                 ///< 策略 ID
    nlohmann::json
        full_config;  ///< 全量策略条目（不含 name；含 category="strategy"/enabled=false）

    [[nodiscard]] bool ok() const { return !code.has_value(); }
};

namespace detail {

inline StrategyEntryValidation strategy_entry_error(const char* code, std::string message) {
    StrategyEntryValidation result;
    result.code = code;
    result.error = std::move(message);
    return result;
}

}  // namespace detail

/// 校验并补齐策略注册条目（契约 process `REQUEST_STRATEGY_REGISTER` / 契约 rest §2.14 POST）。
/// 校验顺序：条目形状 → 禁止字段（name/kind/category/enabled/display_name）→ exe 形状
/// （含绝对路径）→ 派生 ID 校验 → md_source → work_dir/args/env/restart 形状 →
/// 入口存在且可执行 → md_source 已注册 → 显式 python → 可选路径合法性。重名检查由调用方
/// 按 `result.name` 完成（master registry / dzweb 镜像）。
/// 策略 ID 与 kind 均由 `exe` 派生（不读取载荷中的手工字段）；返回的 `full_config` 为可交给
/// validate_process_config_full/register_process 的全量条目（含派生 kind，不含 name）。
inline StrategyEntryValidation validate_strategy_register_entry(const nlohmann::json& raw,
                                                                const StrategyEntryContext& ctx) {
    if (!raw.is_object()) {
        return detail::strategy_entry_error("invalid_strategy_entry",
                                            "strategy entry must be a JSON object");
    }
    // 策略 ID 与 kind 由入口文件名派生，不得由注册载荷设置；category/enabled/display_name
    // 由 master 写入，同样不可由注册设置（契约 process）。
    for (const char* field : {"name", "kind", "category", "enabled", "display_name"}) {
        if (raw.contains(field)) {
            return detail::strategy_entry_error(
                "invalid_strategy_entry", std::string(field) + " is not accepted for registration");
        }
    }
    if (!raw.contains("exe")) {
        return detail::strategy_entry_error("invalid_strategy_entry",
                                            "missing required field: exe");
    }
    if (!raw["exe"].is_string() || raw["exe"].get<std::string>().empty()) {
        return detail::strategy_entry_error("invalid_strategy_entry",
                                            "exe must be a non-empty string");
    }
    const std::string exe = raw["exe"].get<std::string>();
    if (!std::filesystem::path(exe).is_absolute()) {
        return detail::strategy_entry_error("invalid_strategy_entry",
                                            "exe must be an absolute path");
    }
    // 策略 ID 与 kind 同源：均由 exe basename 的末尾扩展名派生。
    const std::string name = derive_strategy_id_from_exe(exe);
    if (auto err = validate_strategy_id(name)) {
        return detail::strategy_entry_error("invalid_strategy_id", *err);
    }
    const std::string kind = infer_strategy_kind(exe);
    if (!raw.contains("md_source")) {
        return detail::strategy_entry_error("invalid_strategy_entry",
                                            "missing required field: md_source");
    }
    if (!raw["md_source"].is_string()) {
        return detail::strategy_entry_error("invalid_strategy_entry", "md_source must be a string");
    }
    const std::string md_source = raw["md_source"].get<std::string>();
    if (auto err = validate_md_source_string(md_source)) {
        return detail::strategy_entry_error("invalid_strategy_entry", *err);
    }
    // work_dir：缺省为入口所在目录。
    std::filesystem::path work_dir = std::filesystem::path(exe).parent_path();
    if (raw.contains("work_dir")) {
        if (!raw["work_dir"].is_string() || raw["work_dir"].get<std::string>().empty()) {
            return detail::strategy_entry_error("invalid_strategy_entry",
                                                "work_dir must be a non-empty string");
        }
        work_dir = std::filesystem::path(raw["work_dir"].get<std::string>());
    }
    // args/env/restart：缺省按策略默认补齐；出现则按全量角色形状校验。
    nlohmann::json args = nlohmann::json::array();
    nlohmann::json env = nlohmann::json::object();
    nlohmann::json restart = {{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}};
    for (const char* field : {"args", "env", "restart"}) {
        if (raw.contains(field)) {
            nlohmann::json single = nlohmann::json::object();
            single[field] = raw[field];
            if (auto err = validate_process_config_patch(single, nlohmann::json::object())) {
                return detail::strategy_entry_error("invalid_strategy_entry", *err);
            }
            if (std::string(field) == "args") {
                args = raw[field];
            } else if (std::string(field) == "env") {
                env = raw[field];
                if (auto err = detail::validate_env_values_string(env)) {
                    return detail::strategy_entry_error("invalid_strategy_entry", *err);
                }
            } else {
                restart = raw[field];
            }
        }
    }
    // 入口存在且可执行。
    if (!is_strategy_exe_ready(exe, kind)) {
        return detail::strategy_entry_error("entry_not_executable",
                                            "entry not found or not executable");
    }
    // md_source 必须是已注册行情源。
    if (!ctx.md_source_registered || !ctx.md_source_registered(md_source)) {
        return detail::strategy_entry_error("md_source_not_registered",
                                            "md source not registered: " + md_source);
    }
    nlohmann::json full = {
        {"category", "strategy"}, {"exe", exe},
        {"kind", kind},           {"work_dir", work_dir.string()},
        {"md_source", md_source}, {"enabled", false},
        {"args", args},           {"env", env},
        {"restart", restart},
    };
    // 显式 python：仅 kind=python 可出现，必须存在且可执行（未探测到解释器允许登记）。
    if (raw.contains("python")) {
        if (auto err = validate_strategy_python_value(raw["python"], kind, /*allow_empty=*/false)) {
            return detail::strategy_entry_error("invalid_strategy_entry", *err);
        }
        const std::string python = raw["python"].get<std::string>();
        if (!is_executable_file(std::filesystem::path(python))) {
            return detail::strategy_entry_error("python_not_executable",
                                                "python interpreter not executable: " + python);
        }
        full["python"] = python;
    }
    // 可选路径字段：非空字符串，且合法（不指向系统配置/系统配置目录/入口文件）。
    for (const char* field : {"config_path", "readme_path", "logs_dir"}) {
        if (!raw.contains(field)) {
            continue;
        }
        if (!raw[field].is_string() || raw[field].get<std::string>().empty()) {
            return detail::strategy_entry_error("invalid_strategy_entry",
                                                std::string(field) + " must be a non-empty string");
        }
        const std::string value = raw[field].get<std::string>();
        if (auto err = validate_strategy_path_field(field, value, work_dir, exe, ctx.configs_dir)) {
            return detail::strategy_entry_error("invalid_strategy_entry", *err);
        }
        full[field] = value;
    }
    // 全量角色最终校验（防御：汇编结果必须能直接进入 store/registry）。
    if (auto err = validate_process_config_full(full)) {
        return detail::strategy_entry_error("invalid_strategy_entry", *err);
    }
    StrategyEntryValidation result;
    result.name = name;
    result.full_config = std::move(full);
    return result;
}

/// 修改策略条目（SET_PROCESS_CONFIG）的业务校验（契约 process「策略字段细则」）：
/// md_source 已注册、显式 python 存在且可执行、可选路径不指向系统配置/系统配置目录/入口文件。
/// 格式校验已由 validate_process_config_patch 完成；本函数在合并后的全量上校验。
/// 返回错误消息或 nullopt（master 侧按四件套失败处理，不携带机器码）。
inline std::optional<std::string> validate_strategy_patch_business(
    const nlohmann::json& merged, const nlohmann::json& patch, const StrategyEntryContext& ctx) {
    if (patch.contains("md_source")) {
        const std::string md_source = merged.value("md_source", std::string());
        if (!ctx.md_source_registered || !ctx.md_source_registered(md_source)) {
            return "md source not registered: " + md_source;
        }
    }
    if (patch.contains("python")) {
        const std::string python = patch["python"].get<std::string>();
        if (!python.empty() && !is_executable_file(std::filesystem::path(python))) {
            return "python interpreter not executable: " + python;
        }
    }
    const std::filesystem::path exe_path(merged.value("exe", std::string()));
    const std::filesystem::path work_dir(merged.value("work_dir", std::string()));
    // work_dir 改变会让既有相对路径改基准，需对合并后的全部路径字段重跑边界校验；
    // 仅改路径字段时只校验本次出现的字段。
    const bool work_dir_changed = patch.contains("work_dir");
    for (const char* field : {"config_path", "readme_path", "logs_dir"}) {
        const bool in_patch = patch.contains(field);
        if (!work_dir_changed && !in_patch) {
            continue;
        }
        const std::string value =
            in_patch ? patch[field].get<std::string>() : merged.value(field, std::string());
        if (value.empty()) {
            continue;  // 缺省/空串 = 清除，无路径可校验
        }
        if (auto err =
                validate_strategy_path_field(field, value, work_dir, exe_path, ctx.configs_dir)) {
            return err;
        }
    }
    return std::nullopt;
}

}  // namespace dztrader::platform

#endif  // DZTRADER_PLATFORM_STRATEGY_REGISTER_H_
