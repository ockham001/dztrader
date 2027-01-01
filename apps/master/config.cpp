#include "config.h"

#include <dztrader/core/env.h>
#include <dztrader/core/exception.h>
#include <dztrader/core/json_section.h>
#include <dztrader/error_code.h>
#include <dztrader/io/atomic_file.h>
#include <dztrader/platform/strategy_identity.h>
#include <dztrader/platform/strategy_register.h>
#include <spdlog/spdlog.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <unordered_set>

namespace dztrader::master {

namespace {

platform::RestartPolicy parse_restart(const nlohmann::json& val, Category cat) {
    auto policy = default_restart_policy(cat);
    if (!val.contains("restart")) return policy;
    const auto& r = val["restart"];
    if (r.contains("enabled")) policy.enabled = r["enabled"].get<bool>();
    if (r.contains("max_attempts")) policy.max_attempts = r["max_attempts"].get<int>();
    if (r.contains("backoff_sec")) policy.backoff_sec = r["backoff_sec"].get<int>();
    return policy;
}

std::unordered_map<std::string, std::string> parse_env(const nlohmann::json& val) {
    std::unordered_map<std::string, std::string> result;
    if (!val.contains("env")) return result;
    for (const auto& [k, v] : val["env"].items()) {
        result[k] = v.get<std::string>();
    }
    return result;
}

std::vector<std::string> parse_args(const nlohmann::json& val) {
    if (!val.contains("args")) return {};
    std::vector<std::string> args;
    for (const auto& a : val["args"]) {
        args.push_back(a.get<std::string>());
    }
    return args;
}

std::filesystem::path resolve_exe(const std::string& exe_str) {
    std::filesystem::path exe_path(exe_str);
    if (exe_path.is_absolute()) return exe_path;
    auto home = dztrader::env::get("DZTRADER_HOME");
    if (home) return std::filesystem::path(*home) / exe_path;
    return exe_path;
}

/// 非策略条目（md/td/internal/webui）不得出现任何策略专用字段（契约 process）。
/// 抛 std::runtime_error，消息格式与非策略拒绝风格一致（| entry=<name>）。
void reject_strategy_fields(const nlohmann::json& val, const std::string& entry_label) {
    for (const auto& field : platform::strategy_only_fields()) {
        if (val.contains(field)) {
            throw std::runtime_error(std::format("{} is only valid for strategy entries | entry={}",
                                                 field, entry_label));
        }
    }
}

/// md/td 网关段与 internal 段同形制, 共用段名路由 (三者都是"网关形制"条目)。
/// Strategy/WebUI 正常路径各有独立写入函数, 不走本函数。
std::string gateway_section_name(Category category) {
    switch (category) {
        case Category::GatewayMd:
            return "md";
        case Category::GatewayTd:
            return "td";
        case Category::Internal:
            return "internal";
        case Category::Strategy:
        case Category::WebUI:
            break;
    }
    // 历史兜底: 旧实现把非 md 类别一律落到 td 段。notify_removed_for_inactive 的
    // WebUI 兜底依赖此行为, 本票不改变既有语义 (仅新增 Internal 分支)。
    return "td";
}

/// 从 md/td/internal section 的 JSON object 解析单个 ProcessEntry
ProcessEntry parse_gateway_entry(const std::string& name, Category cat, const nlohmann::json& val) {
    ProcessEntry entry;
    entry.name = name;
    entry.category = cat;
    // 契约 process: 非 Strategy 条目出现任一策略专用字段视为配置错误
    reject_strategy_fields(val, name);
    // exe 和 start_dir 留空, 由 launch_child 调 find_exe_by_stem 实时扫描填充 (契约 process)
    entry.args = parse_args(val);
    entry.env = parse_env(val);
    entry.restart = parse_restart(val, cat);
    entry.display_name = val.value("display_name", "");
    return entry;
}

/// 解析并校验策略的 md_source 字段 (契约: 必填非空, 长度 ≤63, 不含 / \ 控制字符;
/// 允许指向当前不存在的 md 源)。校验失败抛 std::runtime_error (配置错误)。
/// 格式规则唯一真相源为 platform::validate_md_source_string（与 SET/全量校验共用）。
std::string parse_strategy_md_source(const nlohmann::json& val, std::string_view label) {
    if (!val.contains("md_source") || !val["md_source"].is_string()) {
        throw std::runtime_error(std::format(
            "strategy md_source is required and must be a string | strategy={}", label));
    }
    const std::string md_source = val["md_source"].get<std::string>();
    if (auto err = platform::validate_md_source_string(md_source)) {
        throw std::runtime_error(std::format("strategy {} | strategy={}", *err, label));
    }
    return md_source;
}

/// 解析 strategy section 单个条目（v1 新 schema，契约 process）。
/// 策略 ID 与 kind 由 exe 派生；旧配置出现 name/kind 即拒绝加载（无兼容层）。
/// 只做 schema/派生/格式校验；exe 存在且可执行、md_source 已注册、显式 python 存在且
/// 可执行属登记/修改路径的业务校验（#1006）。
ProcessEntry parse_strategy_entry(const nlohmann::json& val) {
    if (val.contains("name")) {
        throw std::runtime_error("strategy entry must not contain name, derived from exe");
    }
    if (val.contains("kind")) {
        throw std::runtime_error("strategy entry must not contain kind, derived from exe");
    }
    ProcessEntry entry;
    entry.category = Category::Strategy;
    entry.exe = resolve_exe(val.at("exe").get<std::string>());
    entry.name = platform::derive_strategy_id_from_exe(entry.exe.string());
    if (auto err = platform::validate_strategy_id(entry.name)) {
        throw std::runtime_error(
            std::format("invalid strategy id | strategy={} error=\"{}\"", entry.name, *err));
    }
    entry.kind = platform::infer_strategy_kind(entry.exe.string());
    if (val.contains("category")) {
        if (!val["category"].is_string() || val["category"].get<std::string>() != "strategy") {
            throw std::runtime_error(
                std::format("strategy category must be \"strategy\" | strategy={}", entry.name));
        }
    }
    if (val.contains("display_name")) {
        throw std::runtime_error(std::format(
            "display_name is not allowed for strategy entries | strategy={}", entry.name));
    }
    std::filesystem::path work_dir;
    if (val.contains("work_dir")) {
        if (!val["work_dir"].is_string() || val["work_dir"].get<std::string>().empty()) {
            throw std::runtime_error(std::format(
                "strategy work_dir must be a non-empty string | strategy={}", entry.name));
        }
        work_dir = std::filesystem::path(val["work_dir"].get<std::string>());
    } else if (val.contains("start_dir") && !val["start_dir"].get<std::string>().empty()) {
        // 兼容旧字段: work_dir 缺省且旧 start_dir 非空时沿用 start_dir
        work_dir = std::filesystem::path(val["start_dir"].get<std::string>());
    } else {
        work_dir = entry.exe.parent_path();
    }
    entry.work_dir = work_dir;
    entry.start_dir = work_dir;
    entry.args = parse_args(val);
    entry.env = parse_env(val);
    entry.restart = parse_restart(val, Category::Strategy);
    entry.md_source = parse_strategy_md_source(val, entry.name);
    if (val.contains("enabled")) {
        if (!val["enabled"].is_boolean()) {
            throw std::runtime_error(
                std::format("strategy enabled must be a boolean | strategy={}", entry.name));
        }
        entry.enabled = val["enabled"].get<bool>();
    }
    if (val.contains("python")) {
        if (auto err = platform::validate_strategy_python_value(val["python"], entry.kind,
                                                                /*allow_empty=*/false)) {
            throw std::runtime_error(std::format("strategy {} | strategy={}", *err, entry.name));
        }
        entry.python = val["python"].get<std::string>();
    }
    for (const char* field : {"config_path", "readme_path", "logs_dir"}) {
        if (!val.contains(field)) {
            continue;
        }
        if (!val[field].is_string()) {
            throw std::runtime_error(
                std::format("strategy {} must be a string | strategy={}", field, entry.name));
        }
        const std::string value = val[field].get<std::string>();
        if (value.empty()) {
            continue;  // 空串视作缺省不存
        }
        if (std::string(field) == "config_path") {
            entry.config_path = value;
        } else if (std::string(field) == "readme_path") {
            entry.readme_path = value;
        } else {
            entry.logs_dir = value;
        }
    }
    return entry;
}

/// 解析 strategy_console 的单个正整数必填字段（JSON 整数且 >0、<= INT_MAX）。
std::optional<int> parse_positive_int_field(const nlohmann::json& obj,
                                            const char* key,
                                            std::string& error) {
    if (!obj.contains(key)) {
        error = std::format("missing field: {}", key);
        return std::nullopt;
    }
    const auto& value = obj[key];
    if (!value.is_number_integer()) {
        error = std::format("field must be a positive integer: {}", key);
        return std::nullopt;
    }
    const int max_int = (std::numeric_limits<int>::max)();
    if (value.is_number_unsigned()) {
        const auto unsigned_value = value.get<uint64_t>();
        if (unsigned_value == 0 || unsigned_value > static_cast<uint64_t>(max_int)) {
            error = std::format("field out of positive int range: {}", key);
            return std::nullopt;
        }
        return static_cast<int>(unsigned_value);
    }
    const auto signed_value = value.get<int64_t>();
    if (signed_value <= 0 || signed_value > static_cast<int64_t>(max_int)) {
        error = std::format("field out of positive int range: {}", key);
        return std::nullopt;
    }
    return static_cast<int>(signed_value);
}

}  // namespace

const char* category_str(Category cat) {
    switch (cat) {
        case Category::GatewayMd:
            return "md";
        case Category::GatewayTd:
            return "td";
        case Category::Strategy:
            return "stg";
        case Category::WebUI:
            return "webui";
        case Category::Internal:
            return "internal";
    }
    return "unknown";
}

platform::RestartPolicy default_restart_policy(Category cat) {
    switch (cat) {
        case Category::GatewayMd:
        case Category::GatewayTd:
        case Category::WebUI:
        case Category::Internal:
            return {.enabled = true, .max_attempts = 5, .backoff_sec = 5};
        case Category::Strategy:
            return {.enabled = false, .max_attempts = 0, .backoff_sec = 5};
    }
    return {};
}

Config parse_master_json(const std::filesystem::path& config_path) {
    if (!std::filesystem::exists(config_path)) {
        throw std::runtime_error("config file not found | path=" + config_path.string());
    }
    std::ifstream ifs(config_path);
    if (!ifs) {
        throw std::runtime_error("cannot open config file | path=" + config_path.string());
    }
    nlohmann::json data;
    try {
        ifs >> data;
    } catch (const std::exception& e) {
        throw std::runtime_error(std::format("json parse failed | path={} error=\"{}\"",
                                             config_path.string(), e.what()));
    }
    if (!data.is_object()) {
        throw std::runtime_error("config root must be JSON object | path=" + config_path.string());
    }

    Config cfg;

    // log section 不在此加载——ShmManager 内部的 LogConfig 类自行加载

    // master section
    cfg.master = MasterConfig::load(config_path, "master");
    if (cfg.master.single_stop_timeout_sec < 1) {
        SPDLOG_WARN("single_stop_timeout_sec too small, clamped to 1 | config={}",
                    cfg.master.single_stop_timeout_sec);
        cfg.master.single_stop_timeout_sec = 1;
    }
    if (cfg.master.md_ready_timeout_sec < 1) {
        SPDLOG_WARN("md_ready_timeout_sec too small, clamped to 1 | config={}",
                    cfg.master.md_ready_timeout_sec);
        cfg.master.md_ready_timeout_sec = 1;
    }

    // shm section (ShmGlobalConfig::load 只读 meta_file_size, 忽略 event 子段)
    cfg.shm_global = ShmGlobalConfig::load(config_path, "shm");

    // shm.event 子段不在此加载——ShmManager 内部的 EventShmConfig 类自行加载

    // md section: 行情网关 (key=value 形式,key=进程名)
    if (data.contains("md") && data["md"].is_object()) {
        for (const auto& [name, val] : data["md"].items()) {
            cfg.entries.push_back(parse_gateway_entry(name, Category::GatewayMd, val));
        }
    }

    // td section: 交易网关
    if (data.contains("td") && data["td"].is_object()) {
        for (const auto& [name, val] : data["td"].items()) {
            cfg.entries.push_back(parse_gateway_entry(name, Category::GatewayTd, val));
        }
    }

    // internal section: 内部进程 (非策略、非行情/交易网关; 段缺失 = 无内部进程)
    if (data.contains("internal") && data["internal"].is_object()) {
        for (const auto& [name, val] : data["internal"].items()) {
            cfg.entries.push_back(parse_gateway_entry(name, Category::Internal, val));
        }
    }

    // webui section (单例,与 master 同级)
    if (data.contains("webui") && data["webui"].is_object()) {
        // 契约 process: 非 Strategy 条目出现任一策略专用字段视为配置错误
        reject_strategy_fields(data["webui"], "webui");
        ProcessEntry entry;
        entry.name = "dzweb";
        entry.category = Category::WebUI;
        entry.args = parse_args(data["webui"]);
        entry.env = parse_env(data["webui"]);
        entry.restart = parse_restart(data["webui"], Category::WebUI);
        entry.display_name = data["webui"].value("display_name", "");
        cfg.entries.push_back(std::move(entry));
    }

    // strategy section (数组)
    if (data.contains("strategy") && data["strategy"].is_array()) {
        // 查重口径与注册/REST 预检一致：与全部已加载进程名及策略之间按 ASCII 小写比较。
        std::unordered_set<std::string> lookup_keys;
        for (const auto& existing : cfg.entries) {
            lookup_keys.insert(platform::strategy_id_lookup_key(existing.name));
        }
        for (const auto& val : data["strategy"]) {
            ProcessEntry entry = parse_strategy_entry(val);
            if (!lookup_keys.insert(platform::strategy_id_lookup_key(entry.name)).second) {
                throw std::runtime_error(std::format(
                    "strategy id conflicts with existing process (case-insensitive) | strategy={}",
                    entry.name));
            }
            cfg.entries.push_back(std::move(entry));
        }
    }

    return cfg;
}

StrategyConsoleConfigParseResult parse_strategy_console_config(const nlohmann::json& payload) {
    StrategyConsoleConfigParseResult result;
    if (!payload.is_object()) {
        result.error = "payload must be a JSON object";
        return result;
    }
    std::string error;
    const auto max_rows = parse_positive_int_field(payload, "max_rows_per_strategy", error);
    if (!max_rows) {
        result.error = error;
        return result;
    }
    const auto max_age = parse_positive_int_field(payload, "max_age_days", error);
    if (!max_age) {
        result.error = error;
        return result;
    }
    const auto max_total = parse_positive_int_field(payload, "max_total_rows", error);
    if (!max_total) {
        result.error = error;
        return result;
    }
    const auto interval = parse_positive_int_field(payload, "cleanup_interval_sec", error);
    if (!interval) {
        result.error = error;
        return result;
    }

    platform::StrategyConsoleConfig config;
    config.max_rows_per_strategy = *max_rows;
    config.max_age_days = *max_age;
    config.max_total_rows = *max_total;
    config.cleanup_interval_sec = *interval;
    result.requested_cleanup_interval_sec = *interval;
    if (config.cleanup_interval_sec < platform::kMinCleanupIntervalSec) {
        config.cleanup_interval_sec = platform::kMinCleanupIntervalSec;
        result.clamped = true;
    }
    result.config = config;
    result.ok = true;
    return result;
}

nlohmann::json strategy_console_config_json(const platform::StrategyConsoleConfig& config) {
    return nlohmann::json{{"max_rows_per_strategy", config.max_rows_per_strategy},
                          {"max_age_days", config.max_age_days},
                          {"max_total_rows", config.max_total_rows},
                          {"cleanup_interval_sec", config.cleanup_interval_sec}};
}

void save_strategy_console_config(const std::filesystem::path& config_path,
                                  const platform::StrategyConsoleConfig& config) {
    // 整段替换为规范化四字段（不保留段内多余字段如历史 flush_interval_ms），
    // 保留文件内其它 section；原子 tmp+rename 落盘（ADR 0077）。
    dztrader::core::save_json_section<nlohmann::json>(config_path, "strategy_console",
                                                      strategy_console_config_json(config));
}

platform::StrategyConsoleConfig load_strategy_console_config(
    const std::filesystem::path& config_path) {
    const platform::StrategyConsoleConfig defaults{};
    if (!std::filesystem::exists(config_path)) {
        return defaults;
    }
    nlohmann::json full;
    {
        std::ifstream ifs(config_path);
        if (!ifs) {
            SPDLOG_WARN("strategy console config unreadable, using defaults | path={}",
                        config_path.string());
            return defaults;
        }
        try {
            ifs >> full;
        } catch (const std::exception& e) {
            SPDLOG_WARN(
                "strategy console config parse failed, using defaults | path={} error=\"{}\"",
                config_path.string(), e.what());
            return defaults;
        }
    }
    if (!full.is_object()) {
        SPDLOG_WARN("strategy console config root not object, using defaults | path={}",
                    config_path.string());
        return defaults;
    }

    platform::StrategyConsoleConfig effective = defaults;
    bool needs_write = false;
    if (!full.contains("strategy_console")) {
        SPDLOG_INFO("strategy console config missing, writing defaults | path={}",
                    config_path.string());
        needs_write = true;
    } else {
        const auto parsed = parse_strategy_console_config(full["strategy_console"]);
        if (!parsed.ok) {
            SPDLOG_WARN("strategy console config invalid, using defaults | path={} error=\"{}\"",
                        config_path.string(), parsed.error);
            needs_write = true;
        } else {
            effective = parsed.config;
            if (parsed.clamped) {
                SPDLOG_WARN(
                    "strategy console cleanup_interval_sec clamped | path={} requested={} "
                    "clamped={}",
                    config_path.string(), parsed.requested_cleanup_interval_sec,
                    effective.cleanup_interval_sec);
                needs_write = true;
            }
            if (full["strategy_console"] != strategy_console_config_json(effective)) {
                needs_write = true;
            }
        }
    }
    if (needs_write) {
        try {
            save_strategy_console_config(config_path, effective);
        } catch (const std::exception& e) {
            // 自愈写回失败不阻塞启动：内存以生效值运行，仅告警（与 LogConfig 一致）
            SPDLOG_WARN("strategy console config repair save failed | path={} error=\"{}\"",
                        config_path.string(), e.what());
        }
    }
    return effective;
}

void write_gateway_section(const std::filesystem::path& config_path,
                           Category category,
                           const std::string& gateway_name,
                           const std::vector<std::string>& args,
                           const platform::RestartPolicy& restart,
                           const std::string& display_name) {
    std::string section = gateway_section_name(category);

    // load-modify-save: 读现有 section (map<name, entry>) -> 修改单个 gateway -> 原子写回
    nlohmann::json section_obj = nlohmann::json::object();
    if (std::filesystem::exists(config_path)) {
        std::ifstream ifs(config_path);
        if (ifs) {
            try {
                nlohmann::json full;
                ifs >> full;
                if (full.is_object() && full.contains(section)) {
                    section_obj = full[section];
                }
            } catch (const std::exception&) {
                // 旧文件损坏,save_json_section 内部已处理备份
            }
        }
    }

    // 构造单个 gateway 子对象 (契约 process: 不写 exe/start_dir)
    nlohmann::json gw;
    gw["args"] = args;
    gw["restart"] = {{"enabled", restart.enabled},
                     {"max_attempts", restart.max_attempts},
                     {"backoff_sec", restart.backoff_sec}};
    if (!display_name.empty()) gw["display_name"] = display_name;
    section_obj[gateway_name] = gw;

    // 原子写整个 section (tmp+rename,保留其他 section 不变)
    dztrader::core::save_json_section<nlohmann::json>(config_path, section, section_obj);
}

void write_webui_section(const std::filesystem::path& config_path,
                         const std::vector<std::string>& args,
                         const platform::RestartPolicy& restart,
                         const std::string& display_name) {
    nlohmann::json webui_obj;
    webui_obj["args"] = args;
    webui_obj["restart"] = {{"enabled", restart.enabled},
                            {"max_attempts", restart.max_attempts},
                            {"backoff_sec", restart.backoff_sec}};
    if (!display_name.empty()) webui_obj["display_name"] = display_name;

    dztrader::core::save_json_section<nlohmann::json>(config_path, "webui", webui_obj);
}

void remove_gateway_section(const std::filesystem::path& config_path,
                            Category category,
                            const std::string& gateway_name) {
    std::string section = gateway_section_name(category);

    // load-modify-save: 读 section -> erase key -> 原子写回
    if (!std::filesystem::exists(config_path)) return;
    nlohmann::json section_obj = nlohmann::json::object();
    {
        std::ifstream ifs(config_path);
        if (!ifs) return;
        try {
            nlohmann::json full;
            ifs >> full;
            if (!full.is_object() || !full.contains(section)) return;
            section_obj = full[section];
        } catch (const std::exception& e) {
            throw std::runtime_error(
                std::format("failed to parse {} for remove gateway | error=\"{}\"",
                            config_path.string(), e.what()));
        }
    }
    if (!section_obj.is_object() || !section_obj.contains(gateway_name)) return;
    section_obj.erase(gateway_name);

    dztrader::core::save_json_section<nlohmann::json>(config_path, section, section_obj);
}

void remove_webui_section(const std::filesystem::path& config_path) {
    // load-modify-save: 读全量 json -> erase "webui" key -> 原子写回
    if (!std::filesystem::exists(config_path)) return;
    nlohmann::json full;
    {
        std::ifstream ifs(config_path);
        if (!ifs) return;
        try {
            ifs >> full;
        } catch (const std::exception& e) {
            throw std::runtime_error(
                std::format("failed to parse {} for remove webui | error=\"{}\"",
                            config_path.string(), e.what()));
        }
    }
    if (!full.is_object() || !full.contains("webui")) return;
    full.erase("webui");

    // 原子写回整个文件：走共享落盘原语（ADR 0077）
    dztrader::io::save_json_atomic(config_path, full);
}

void write_strategy_section(const std::filesystem::path& config_path,
                            const nlohmann::json& strategy_entry) {
    // strategy section 为数组, 按 exe 派生的策略 ID（ASCII 大小写不敏感）匹配替换;
    // 不存在则追加。条目落盘不写 name/kind（加载时从 exe 派生）。
    // 以新条目覆盖已知策略字段；新条目未携带的可选字段（python/config_path/readme_path/
    // logs_dir）从旧条目清除（SET 空串=清除的落盘语义，避免重启后旧值复活），并清除
    // 策略永不写/已废弃/派生字段 display_name/start_dir/name/kind；旧条目中其余未声明
    // 字段保留。生产调用方（persist_process_config）传全量策略条目；部分字段更新仅作兼容。
    nlohmann::json strategy_arr = nlohmann::json::array();
    if (std::filesystem::exists(config_path)) {
        std::ifstream ifs(config_path);
        if (ifs) {
            try {
                nlohmann::json full;
                ifs >> full;
                if (full.is_object() && full.contains("strategy") && full["strategy"].is_array()) {
                    strategy_arr = full["strategy"];
                }
            } catch (const std::exception&) {
                // 旧文件损坏, 用空数组起步 (save_json_section 内部已处理备份)
            }
        }
    }

    if (!strategy_entry.is_object() || !strategy_entry.contains("exe") ||
        !strategy_entry["exe"].is_string()) {
        throw std::runtime_error("strategy entry requires exe to derive id");
    }
    const std::string derived_id =
        platform::derive_strategy_id_from_exe(strategy_entry["exe"].get<std::string>());
    if (auto err = platform::validate_strategy_id(derived_id)) {
        throw std::runtime_error(
            std::format("invalid strategy id | strategy={} error=\"{}\"", derived_id, *err));
    }
    const std::string lookup_key = platform::strategy_id_lookup_key(derived_id);
    nlohmann::json incoming = strategy_entry;
    for (const char* field : {"name", "kind", "display_name", "start_dir"}) {
        incoming.erase(field);
    }
    constexpr const char* kOptionalFields[] = {"python", "config_path", "readme_path", "logs_dir"};
    bool replaced = false;
    for (auto& item : strategy_arr) {
        if (!item.is_object() || !item.contains("exe") || !item["exe"].is_string()) {
            continue;
        }
        const std::string item_id =
            platform::derive_strategy_id_from_exe(item["exe"].get<std::string>());
        if (item_id.empty() || platform::strategy_id_lookup_key(item_id) != lookup_key) {
            continue;
        }
        // merged = 旧条目 + 新条目覆盖; 保留旧条目中本次未提供的必填字段
        nlohmann::json merged = item;
        for (auto it = incoming.begin(); it != incoming.end(); ++it) {
            merged[it.key()] = it.value();
        }
        // 策略条目不写 display_name/name/kind/start_dir（派生或已废弃，契约 process）
        merged.erase("display_name");
        merged.erase("name");
        merged.erase("kind");
        merged.erase("start_dir");  // v1 schema 无 start_dir（由 work_dir 承载）
        for (const char* field : kOptionalFields) {
            if (!incoming.contains(field)) {
                merged.erase(field);  // 全量条目缺省即清除（SET 空串=清除）
            }
        }
        item = std::move(merged);
        replaced = true;
        break;
    }
    if (!replaced) {
        strategy_arr.push_back(std::move(incoming));
    }

    dztrader::core::save_json_section<nlohmann::json>(config_path, "strategy", strategy_arr);
}

void remove_strategy_section(const std::filesystem::path& config_path, const std::string& name) {
    // load-modify-save: 读 strategy 数组 -> 按条目 exe 派生 ID（ASCII 大小写不敏感）
    // 移除匹配条目 -> 原子写回；不按 name 字段匹配。
    if (!std::filesystem::exists(config_path)) return;
    nlohmann::json strategy_arr = nlohmann::json::array();
    {
        std::ifstream ifs(config_path);
        if (!ifs) return;
        try {
            nlohmann::json full;
            ifs >> full;
            if (!full.is_object() || !full.contains("strategy") || !full["strategy"].is_array()) {
                return;
            }
            strategy_arr = full["strategy"];
        } catch (const std::exception& e) {
            throw std::runtime_error(
                std::format("failed to parse {} for remove strategy | error=\"{}\"",
                            config_path.string(), e.what()));
        }
    }

    bool removed = false;
    nlohmann::json result = nlohmann::json::array();
    const std::string lookup_key = platform::strategy_id_lookup_key(name);
    for (auto& item : strategy_arr) {
        std::string item_id;
        if (item.is_object() && item.contains("exe") && item["exe"].is_string()) {
            item_id = platform::derive_strategy_id_from_exe(item["exe"].get<std::string>());
        }
        if (!item_id.empty() && platform::strategy_id_lookup_key(item_id) == lookup_key) {
            removed = true;
            continue;
        }
        result.push_back(std::move(item));
    }
    if (!removed) {
        return;
    }
    dztrader::core::save_json_section<nlohmann::json>(config_path, "strategy", result);
}

void generate_default_config(const std::filesystem::path& json_path) {
    if (std::filesystem::exists(json_path)) return;

    std::error_code ec;
    std::filesystem::create_directories(json_path.parent_path(), ec);

    nlohmann::json shm_event = nlohmann::json::object();
    shm_event["page_size_mb"] = 32;
    shm_event["preload_points"] = nlohmann::json::object();
    shm_event["preload_points"]["08:45"] = {{"pages", 1}, {"bytes", 0}};
    shm_event["check_interval_min"] = 5;
    shm_event["check_pages"] = 1;
    shm_event["check_bytes"] = 0;

    // webui section: 默认启动 dzweb 后台 (exe 留空, 由 launch_child 调 find_exe_by_stem 实时填充)
    nlohmann::json webui = nlohmann::json::object();
    webui["args"] = nlohmann::json::array();
    webui["restart"] = {{"enabled", true}, {"max_attempts", 5}, {"backoff_sec", 5}};

    // internal section: 内部进程。默认条目 dzsysmon（随可执行文件一起可拉起）；
    // 默认重启策略与网关一致（enabled/5 次/5s 退避）。
    nlohmann::json internal = nlohmann::json::object();
    internal["dzsysmon"] = {
        {"args", nlohmann::json::array()},
        {"restart", {{"enabled", true}, {"max_attempts", 5}, {"backoff_sec", 5}}}};

    // strategy_console section: 策略库保留配置四字段默认值（契约 process）。
    const nlohmann::json strategy_console =
        strategy_console_config_json(platform::StrategyConsoleConfig{});

    nlohmann::json full = {{"log", {{"level", "info"}, {"flush_on", "warning"}}},
                           {"master", {{"single_stop_timeout_sec", 3}}},
                           {"webui", webui},
                           {"internal", internal},
                           {"strategy_console", strategy_console},
                           {"shm", {{"meta_file_size", 1 * 1024 * 1024}, {"event", shm_event}}}};

    // 原子写（ADR 0077 共享原语）：默认配置首次生成也要避免半截文件——
    // 进程拿到一份截断的 default 配置会比"文件不存在"更难排查。
    dztrader::io::save_json_atomic(json_path, full);
}

// ---- MasterConfig ----

MasterConfig MasterConfig::load(const std::filesystem::path& path, const std::string& section) {
    return dztrader::core::load_json_section<MasterConfig>(path, section);
}

void MasterConfig::save(const std::filesystem::path& path, const std::string& section) const {
    // load-modify-save: 读现有 section -> 更新 single_stop_timeout_sec + md_ready_timeout_sec
    // -> 原子写回 (保留其他字段)
    nlohmann::json section_obj = nlohmann::json::object();
    if (std::filesystem::exists(path)) {
        std::ifstream ifs(path);
        if (ifs) {
            try {
                nlohmann::json full;
                ifs >> full;
                if (full.is_object() && full.contains(section)) {
                    section_obj = full[section];
                }
            } catch (const std::exception&) {
                // 旧文件损坏, 用空 object 起步 (save_json_section 内部已处理)
            }
        }
    }
    // 只更新 single_stop_timeout_sec 与 md_ready_timeout_sec, 保留其他字段
    section_obj["single_stop_timeout_sec"] = single_stop_timeout_sec;
    section_obj["md_ready_timeout_sec"] = md_ready_timeout_sec;
    // 用 save_json_section 写整个 section (原子 tmp+rename, 保留其他 section 不变)
    dztrader::core::save_json_section<nlohmann::json>(path, section, section_obj);
}

// ---- ShmGlobalConfig ----

ShmGlobalConfig ShmGlobalConfig::load(const std::filesystem::path& path,
                                      const std::string& section) {
    // NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT 只反序列化 meta_file_size 字段,
    // event 子段自动忽略
    return dztrader::core::load_json_section<ShmGlobalConfig>(path, section);
}

void ShmGlobalConfig::save(const std::filesystem::path& path, const std::string& section) const {
    // load-modify-save: 读现有 "shm" section -> 更新 meta_file_size -> 原子写回 (保留 event 子段)
    nlohmann::json shm_section = nlohmann::json::object();
    if (std::filesystem::exists(path)) {
        std::ifstream ifs(path);
        if (ifs) {
            try {
                nlohmann::json full;
                ifs >> full;
                if (full.is_object() && full.contains(section)) {
                    shm_section = full[section];
                }
            } catch (const std::exception&) {
                // 旧文件损坏, 用空 object 起步 (save_json_section 内部已处理)
            }
        }
    }
    // 只更新 meta_file_size, 保留其他字段 (event 子段等)
    shm_section["meta_file_size"] = meta_file_size;

    // 用 save_json_section 写整个 "shm" section (原子 tmp+rename)
    dztrader::core::save_json_section<nlohmann::json>(path, section, shm_section);
}

}  // namespace dztrader::master
