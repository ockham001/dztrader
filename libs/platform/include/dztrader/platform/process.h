#ifndef DZTRADER_PLATFORM_PROCESS_H_
#define DZTRADER_PLATFORM_PROCESS_H_

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include <dztrader/core/json_enum.h>

namespace dztrader::platform {

// ===== 枚举（契约 process）=====

/// 进程控制动作（契约 process）
enum class ProcessAction : uint8_t {
    Start,   ///< 启动进程
    Stop,    ///< 停止进程
    Remove,  ///< 移除进程（停止 + 清理配置）
};

/// 子进程状态（契约 process）
enum class ChildState : uint8_t {
    Starting,  ///< 启动中
    Running,   ///< 运行中
    Stopping,  ///< 已发送关闭请求，等待退出
    Stopped,   ///< 已正常退出
    Crashed,   ///< 已异常退出（exit_code != 0 或 spawn 失败）
};

/// 进程操作结果事件（契约 process），仅在 RTN_PROCESS_STATUS 中出现
enum class ProcessEvent : uint8_t {
    StartSucceeded,   ///< 启动成功；已在 Running（幂等，重试安全）
    StartFailed,      ///< 启动失败
    StopSucceeded,    ///< 停止请求已受理并已派发（重试安全）
    StopFailed,       ///< 停止失败（进程不存在）
    RemoveSucceeded,  ///< 移除流程已启动
    RemoveFailed,     ///< 移除失败（目标不存在，不幂等）
};

DZ_JSON_ENUM(ProcessAction)
DZ_JSON_ENUM(ChildState)
DZ_JSON_ENUM(ProcessEvent)

// ===== 结构体（契约 process）=====

/// 子进程重启策略（契约 process）。
/// 全量角色三字段必填；enabled=false 时 max_attempts 忽略；实际退避 = backoff_sec ×
/// 连续崩溃次数，最小 1s。
struct RestartPolicy {
    bool enabled = false;  ///< 是否启用自动重启
    int max_attempts = 0;  ///< 最大重启次数（>= 0）
    int backoff_sec = 5;   ///< 重启退避间隔（秒，>= 0）
};

/// 进程配置，全量角色（契约 process）。
/// RTN_PROCESS_CONFIG payload 中作为 map 的 value：args/env/restart 必须出现；
/// display_name 可缺失（缺失 = 未设置，前端回退到进程名）。
/// 策略条目以 category=="strategy" 为唯一判据，携带策略专用字段；
/// 策略条目不写 display_name（策略只有策略 ID）。
/// 增量角色（SET/Start 携带的 patch）不由此类型表达，见 validate_process_config_patch。
struct ProcessConfig {
    std::vector<std::string> args;
    std::map<std::string, std::string> env;  ///< map：确定性输出（key 有序）
    RestartPolicy restart;
    std::optional<std::string> display_name;  ///< nullopt = 未设置
    std::optional<std::string> category;      ///< 策略恒为 "strategy"；非策略缺失
    std::optional<std::string> exe;           ///< 策略入口绝对路径
    std::optional<std::string> kind;          ///< "native" / "python"
    std::optional<std::string> work_dir;      ///< 策略工作目录
    std::optional<std::string> md_source;     ///< 策略绑定行情源名
    std::optional<bool> enabled;              ///< 策略期望运行态（缺省 false）
    std::optional<std::string> python;        ///< 仅 kind=python 可出现的解释器路径
    std::optional<std::string> config_path;   ///< 策略可选显式配置路径
    std::optional<std::string> readme_path;   ///< 策略可选显式说明路径
    std::optional<std::string> logs_dir;      ///< 策略可选显式日志目录
};

/// REQUEST_PROCESS_CONTROL payload（契约 process）
struct ProcessControlReq {
    ProcessAction action = ProcessAction::Stop;
    std::string target;
    std::optional<nlohmann::json> config;  ///< 配置 patch，仅 action=Start 有效；null 非法
};

/// RTN_PROCESS_STATUS payload（契约 process），单条完整状态
struct ProcessStatus {
    std::string name;
    ChildState state = ChildState::Stopped;
    int pid = 0;                        ///< 未运行时为 0
    std::string display_name;           ///< 缺省空串；仅用于展示，不回写配置镜像
    std::string message;                ///< 缺省空串
    std::optional<ProcessEvent> event;  ///< 缺失 = 自发状态变化
    bool restart_pending = false;       ///< 是否处于退避等待自动重启期间（master 权威）
};

/// SET_PROCESS_CONFIG payload（契约 process；payload 命名由设计文档补充）
struct SetProcessConfigReq {
    std::string target;
    nlohmann::json config;  ///< 配置 patch，必须为 object；null 非法
};

// ===== 序列化（手写：缺失 ≠ 默认值、空串省略，契约 process）=====

inline void to_json(nlohmann::json& j, const RestartPolicy& p) {
    j = nlohmann::json{
        {"enabled", p.enabled}, {"max_attempts", p.max_attempts}, {"backoff_sec", p.backoff_sec}};
}

inline void from_json(const nlohmann::json& j, RestartPolicy& p) {
    j.at("enabled").get_to(p.enabled);
    j.at("max_attempts").get_to(p.max_attempts);
    j.at("backoff_sec").get_to(p.backoff_sec);
}

inline void to_json(nlohmann::json& j, const ProcessConfig& c) {
    j = nlohmann::json{{"args", c.args}, {"env", c.env}, {"restart", c.restart}};
    if (c.display_name && !c.display_name->empty()) {
        j["display_name"] = *c.display_name;
    }
    if (c.category) j["category"] = *c.category;
    if (c.exe) j["exe"] = *c.exe;
    if (c.kind) j["kind"] = *c.kind;
    if (c.work_dir) j["work_dir"] = *c.work_dir;
    if (c.md_source) j["md_source"] = *c.md_source;
    if (c.enabled) j["enabled"] = *c.enabled;
    if (c.python) j["python"] = *c.python;
    if (c.config_path) j["config_path"] = *c.config_path;
    if (c.readme_path) j["readme_path"] = *c.readme_path;
    if (c.logs_dir) j["logs_dir"] = *c.logs_dir;
}

inline void from_json(const nlohmann::json& j, ProcessConfig& c) {
    j.at("args").get_to(c.args);
    j.at("env").get_to(c.env);
    j.at("restart").get_to(c.restart);
    if (j.contains("display_name") && !j["display_name"].is_null()) {
        c.display_name = j["display_name"].get<std::string>();
    } else {
        c.display_name = std::nullopt;
    }
    const auto read_opt_string = [&j](const char* key) -> std::optional<std::string> {
        if (!j.contains(key) || j[key].is_null()) {
            return std::nullopt;
        }
        return j[key].get<std::string>();
    };
    c.category = read_opt_string("category");
    c.exe = read_opt_string("exe");
    c.kind = read_opt_string("kind");
    c.work_dir = read_opt_string("work_dir");
    c.md_source = read_opt_string("md_source");
    c.python = read_opt_string("python");
    c.config_path = read_opt_string("config_path");
    c.readme_path = read_opt_string("readme_path");
    c.logs_dir = read_opt_string("logs_dir");
    if (j.contains("enabled") && !j["enabled"].is_null()) {
        c.enabled = j["enabled"].get<bool>();
    } else {
        c.enabled = std::nullopt;
    }
}

inline void to_json(nlohmann::json& j, const ProcessControlReq& req) {
    j = nlohmann::json{{"action", req.action}, {"target", req.target}};
    if (req.config) {
        j["config"] = *req.config;
    }
}

inline void from_json(const nlohmann::json& j, ProcessControlReq& req) {
    j.at("action").get_to(req.action);
    j.at("target").get_to(req.target);
    if (j.contains("config")) {
        if (j["config"].is_null()) {
            // 契约 process：除 env 内部 value 外任何位置 null 均为校验失败
            throw std::runtime_error("config must not be null");
        }
        req.config = j["config"];
    } else {
        req.config = std::nullopt;
    }
}

/// 契约 process：`restart_pending` 仅在退避等待自动重启期间为 true，其余缺省/false
/// （false 省略该键）。RTN_PROCESS_STATUS 序列化与 dzweb WS `process_status` 载荷共用
/// 这一条发射规则，不得各自判断。
inline void write_restart_pending_if_active(nlohmann::json& j, bool restart_pending) {
    if (restart_pending) {
        j["restart_pending"] = true;
    }
}

inline void to_json(nlohmann::json& j, const ProcessStatus& st) {
    j = nlohmann::json{{"name", st.name}, {"state", st.state}, {"pid", st.pid}};
    if (!st.display_name.empty()) {
        j["display_name"] = st.display_name;
    }
    if (!st.message.empty()) {
        j["message"] = st.message;
    }
    if (st.event) {
        j["event"] = *st.event;
    }
    write_restart_pending_if_active(j, st.restart_pending);
}

inline void from_json(const nlohmann::json& j, ProcessStatus& st) {
    j.at("name").get_to(st.name);
    j.at("state").get_to(st.state);
    j.at("pid").get_to(st.pid);
    st.display_name = j.value("display_name", std::string());
    st.message = j.value("message", std::string());
    st.restart_pending = j.value("restart_pending", false);
    if (j.contains("event") && !j["event"].is_null()) {
        st.event = j["event"].get<ProcessEvent>();
    } else {
        st.event = std::nullopt;
    }
}

inline void to_json(nlohmann::json& j, const SetProcessConfigReq& req) {
    j = nlohmann::json{{"target", req.target}, {"config", req.config}};
}

inline void from_json(const nlohmann::json& j, SetProcessConfigReq& req) {
    j.at("target").get_to(req.target);
    if (!j.contains("config") || j["config"].is_null()) {
        throw std::runtime_error("config is required and must not be null");
    }
    req.config = j["config"];
}

// ===== 校验（契约 process 校验规则唯一真相源）=====

/// 校验 md_source 字符串格式（契约 process：非空、≤63 字节、不含 `/`、`\`、控制字符）。
/// 单一真相源：platform 校验（patch/full）与 config.cpp 解析共用。
/// 注：md_source 是否已注册属于登记/修改的业务校验（#1006），本层只校验格式。
/// 返回错误消息或 nullopt。
inline std::optional<std::string> validate_md_source_string(
    const std::string& value, const std::string& field = "md_source") {
    if (value.empty()) {
        return field + " must not be empty";
    }
    if (value.size() > 63) {
        return field + " too long (max 63)";
    }
    for (const char c : value) {
        if (c == '/' || c == '\\' || (static_cast<unsigned char>(c) < 0x20)) {
            return field + " contains invalid character";
        }
    }
    return std::nullopt;
}

/// 校验策略 python 字段（契约 process：string；仅 kind=python 可出现；allow_empty=false
/// 时要求非空）。单一真相源：platform 校验与 config.cpp 解析共用。
/// 注：显式解释器是否存在且可执行属于登记/修改的业务校验（#1006），本层只校验形态。
/// 返回错误消息或 nullopt。
inline std::optional<std::string> validate_strategy_python_value(const nlohmann::json& value,
                                                                 const std::string& kind,
                                                                 bool allow_empty) {
    if (!value.is_string()) {
        return "python must be a string";
    }
    if (!allow_empty && value.get<std::string>().empty()) {
        return "python must not be empty";
    }
    if (kind != "python") {
        return "python is only valid for python strategy entries";
    }
    return std::nullopt;
}

namespace detail {

/// 整数或整数值的 double 均接受（02-shm 惯例，总则 §6"值在目标类型范围内即可"）。
/// 注：命名与 shm_config.h 的 detail::get_int_value 区分（同为共享命名空间
/// dztrader::platform::detail 内的 inline 函数），避免同 TU 包含两个头时重定义冲突。
inline bool is_int_value(const nlohmann::json& j) {
    if (j.is_number_integer()) {
        // nlohmann: is_number_integer() 含 number_unsigned; 超出 int64 范围的
        // unsigned 在 to_int64 的 get<int64_t>() 会抛 out_of_range,
        // 违背校验函数"返回错误消息或 nullopt"契约, 此处显式拒绝
        return !j.is_number_unsigned() ||
               j.get<uint64_t>() <= static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
    }
    if (j.is_number_float()) {
        const auto d = j.get<double>();
        return std::isfinite(d) && d == std::floor(d) &&
               d >= static_cast<double>((std::numeric_limits<int64_t>::min)()) &&
               d < std::ldexp(1.0, 63);
    }
    return false;
}

inline int64_t to_int64(const nlohmann::json& j) {
    return j.is_number_integer() ? j.get<int64_t>() : static_cast<int64_t>(j.get<double>());
}

/// 校验 args/env/restart 的公共规则（增量与全量共用，契约 process）。
inline std::optional<std::string> validate_args_env_restart(const nlohmann::json& patch) {
    if (patch.contains("args")) {  // 整体覆盖（契约 process）
        const auto& v = patch["args"];
        if (v.is_null()) {
            return "args must not be null";
        }
        if (!v.is_array()) {
            return "args must be an array";
        }
        for (const auto& item : v) {
            if (!item.is_string()) {
                return "args elements must be strings";
            }
        }
    }
    if (patch.contains("env")) {  // 递归合并（契约 process）
        const auto& v = patch["env"];
        if (v.is_null()) {
            return "env must not be null";
        }
        if (!v.is_object()) {
            return "env must be an object";
        }
        for (auto it = v.begin(); it != v.end(); ++it) {
            const auto& val = it.value();
            if (!val.is_null() && !val.is_string()) {
                return "env value must be string or null: " + it.key();
            }
        }
    }
    if (patch.contains("restart")) {  // 整体覆盖（契约 process）
        const auto& v = patch["restart"];
        if (v.is_null()) {
            return "restart must not be null";
        }
        if (!v.is_object()) {
            return "restart must be an object";
        }
        for (const char* key : {"enabled", "max_attempts", "backoff_sec"}) {
            if (!v.contains(key)) {
                return std::string("restart.") + key + " is required";
            }
        }
        if (!v["enabled"].is_boolean()) {
            return "restart.enabled must be a boolean";
        }
        for (const char* key : {"max_attempts", "backoff_sec"}) {
            const auto& n = v[key];
            if (!is_int_value(n)) {
                return std::string("restart.") + key + " must be an integer";
            }
            if (to_int64(n) < 0) {
                return std::string("restart.") + key + " must be >= 0";  // 契约 process
            }
            // 契约字段类型为 int: 钳制到 int32 范围, 避免 nlohmann get_to(int) 静默回绕
            if (to_int64(n) > (std::numeric_limits<int>::max)()) {
                return std::string("restart.") + key +
                       " must be <= " + std::to_string((std::numeric_limits<int>::max)());
            }
        }
    }
    return std::nullopt;
}

/// 校验 env 内部 value 必须为 string（全量角色，契约 process）。
inline std::optional<std::string> validate_env_values_string(const nlohmann::json& env_obj) {
    for (auto it = env_obj.begin(); it != env_obj.end(); ++it) {
        if (!it.value().is_string()) {
            return "env value must be a string: " + it.key();
        }
    }
    return std::nullopt;
}

/// 校验 md_source 格式（契约 process：string、非空、≤63 字节、不含 / \ 控制字符）。
inline std::optional<std::string> validate_md_source_value(const nlohmann::json& v,
                                                           const std::string& field) {
    if (!v.is_string()) {
        return field + " must be a string";
    }
    return validate_md_source_string(v.get<std::string>(), field);
}

}  // namespace detail

/// 策略专用字段集合（契约 process）：非策略条目出现任一字段即校验失败。
inline const std::vector<std::string>& strategy_only_fields() {
    static const std::vector<std::string> kFields = {
        "category", "exe",    "kind",        "work_dir",    "md_source",
        "enabled",  "python", "config_path", "readme_path", "logs_dir",
    };
    return kFields;
}

/// 策略条目唯一判据（契约 process）：category == "strategy"。
inline bool is_strategy_process_config(const nlohmann::json& cfg) {
    return cfg.is_object() && cfg.contains("category") && cfg["category"].is_string() &&
           cfg["category"].get<std::string>() == "strategy";
}

/// 策略入口类型推断（契约 process）：`.py` → python，其余 → native。
inline std::string infer_strategy_kind(const std::string& exe) {
    return std::filesystem::path(exe).extension() == ".py" ? "python" : "native";
}

/// kind 与入口扩展名是否一致（契约 process）：`.py` ↔ python，其余 ↔ native。
inline bool strategy_kind_matches_exe(const std::string& exe, const std::string& kind) {
    return kind == infer_strategy_kind(exe);
}

/// 注：策略字段的业务存在性校验（exe 绝对路径存在且可执行、md_source 已注册、
/// 显式 python 存在且可执行）属于登记/修改路径（#1006），本层与 config.cpp 解析只做
/// 格式/类型/kind 一致性校验。

/// 校验增量角色 patch（SET_PROCESS_CONFIG / Start 携带的 config，契约 process）。
/// current_config 为该目标当前全量配置：category=="strategy" 按策略条目字段规则校验，
/// 否则按非策略条目规则校验。RFC 7386 语义：出现字段覆盖，缺失字段保留。
/// 返回错误消息或 nullopt。
inline std::optional<std::string> validate_process_config_patch(
    const nlohmann::json& patch, const nlohmann::json& current_config) {
    if (!patch.is_object()) {
        return "process config patch must be a JSON object";  // 契约 process
    }
    if (auto err = detail::validate_args_env_restart(patch)) {
        return err;
    }
    if (patch.contains("name")) {  // 作用域标识，不是可改字段（契约 process）
        return "name is not a configurable field";
    }
    if (is_strategy_process_config(current_config)) {
        // 策略条目：不可改字段出现即校验失败（契约 process / 参数可改性）
        for (const char* field : {"category", "exe", "kind", "enabled", "display_name"}) {
            if (patch.contains(field)) {
                return std::string(field) + " is not modifiable for strategy entries";
            }
        }
        if (patch.contains("md_source")) {
            if (auto err = detail::validate_md_source_value(patch["md_source"], "md_source")) {
                return err;
            }
        }
        if (patch.contains("work_dir")) {
            const auto& v = patch["work_dir"];
            if (!v.is_string()) {
                return "work_dir must be a string";
            }
            if (v.get<std::string>().empty()) {
                return "work_dir must not be empty";
            }
        }
        if (patch.contains("python")) {
            const auto& v = patch["python"];
            if (auto err = validate_strategy_python_value(
                    v, current_config.value("kind", std::string()), /*allow_empty=*/true)) {
                return err;
            }
        }
        for (const char* field : {"config_path", "readme_path", "logs_dir"}) {
            if (patch.contains(field)) {
                if (!patch[field].is_string()) {
                    return std::string(field) + " must be a string";
                }
            }
        }
        return std::nullopt;
    }
    // 非策略条目：允许 args/env/restart/display_name；任何策略专用字段均校验失败
    for (const auto& field : strategy_only_fields()) {
        if (patch.contains(field)) {
            return field + " is only valid for strategy entries";
        }
    }
    if (patch.contains("display_name")) {  // 覆盖，空串=清空（契约 process）
        const auto& v = patch["display_name"];
        if (v.is_null()) {
            return "display_name must not be null";
        }
        if (!v.is_string()) {
            return "display_name must be a string";
        }
    }
    return std::nullopt;
}

/// 单参重载：当前配置视作非策略条目（既有调用方语义）。
inline std::optional<std::string> validate_process_config_patch(const nlohmann::json& patch) {
    static const nlohmann::json kNonStrategy = nlohmann::json::object();
    return validate_process_config_patch(patch, kNonStrategy);
}

/// 校验全量角色配置（RTN / 文件加载）：args/env/restart 必须出现且类型正确；
/// 含 category=="strategy" 判定为策略条目并校验策略字段；否则为非策略条目
/// （display_name 可选，不得出现策略专用字段）。返回错误消息或 nullopt。
inline std::optional<std::string> validate_process_config_full(const nlohmann::json& cfg) {
    if (!cfg.is_object()) {
        return "process config must be a JSON object";
    }
    bool is_strategy = false;
    if (cfg.contains("category")) {
        if (!cfg["category"].is_string() || cfg["category"].get<std::string>() != "strategy") {
            return "category must be \"strategy\" when present";
        }
        is_strategy = true;
    }
    if (!is_strategy) {
        for (const char* key : {"args", "env", "restart"}) {
            if (!cfg.contains(key)) {
                return std::string("missing required field: ") + key;
            }
        }
        for (const auto& field : strategy_only_fields()) {
            if (cfg.contains(field)) {
                return field + " is only valid for strategy entries";
            }
        }
        if (auto err = detail::validate_args_env_restart(cfg)) {
            return err;
        }
        if (cfg.contains("display_name")) {
            const auto& v = cfg["display_name"];
            if (v.is_null()) {
                return "display_name must not be null";
            }
            if (!v.is_string()) {
                return "display_name must be a string";
            }
        }
        // 全量角色额外约束: env 内部 value 必须为 string
        // (null 仅为增量角色的删除语义; 全量 env 是实际环境变量, 契约 process,
        // 且 ProcessConfig::from_json 的 map<string,string> 对 null 抛异常)
        return detail::validate_env_values_string(cfg["env"]);
    }
    // 策略条目全量角色（契约 process）
    for (const char* key : {"category", "exe", "kind", "md_source", "work_dir", "enabled", "args",
                            "env", "restart"}) {
        if (!cfg.contains(key)) {
            return std::string("missing required field: ") + key;
        }
    }
    if (cfg.contains("display_name")) {
        return "display_name is not allowed for strategy entries";
    }
    if (!cfg["exe"].is_string()) {
        return "exe must be a string";
    }
    if (cfg["exe"].get<std::string>().empty()) {
        return "exe must not be empty";
    }
    if (!cfg["kind"].is_string()) {
        return "kind must be a string";
    }
    const std::string kind = cfg["kind"].get<std::string>();
    if (kind != "native" && kind != "python") {
        return "kind must be native or python";
    }
    if (!strategy_kind_matches_exe(cfg["exe"].get<std::string>(), kind)) {
        return "kind does not match exe extension";
    }
    if (!cfg["work_dir"].is_string()) {
        return "work_dir must be a string";
    }
    if (cfg["work_dir"].get<std::string>().empty()) {
        return "work_dir must not be empty";
    }
    if (auto err = detail::validate_md_source_value(cfg["md_source"], "md_source")) {
        return err;
    }
    if (!cfg["enabled"].is_boolean()) {
        return "enabled must be a boolean";
    }
    if (cfg.contains("python")) {
        if (auto err = validate_strategy_python_value(cfg["python"], kind, /*allow_empty=*/false)) {
            return err;
        }
    }
    for (const char* field : {"config_path", "readme_path", "logs_dir"}) {
        if (cfg.contains(field)) {
            const auto& v = cfg[field];
            if (!v.is_string()) {
                return std::string(field) + " must be a string";
            }
            if (v.get<std::string>().empty()) {
                return std::string(field) + " must not be empty";
            }
        }
    }
    if (auto err = detail::validate_args_env_restart(cfg)) {
        return err;
    }
    if (auto err = detail::validate_env_values_string(cfg["env"])) {
        return err;
    }
    return std::nullopt;
}

/// 应用增量 patch 到全量配置（RFC 7386 选择性合并，契约 process）。
/// 规则：args/restart 整体覆盖（非递归）；env 递归合并（value 为 null 删除该 key）；
/// display_name 覆盖（空串 = 清空，合并结果中移除该字段）；未知字段忽略。
/// 前置条件：patch 已通过 validate_process_config_patch（本函数不重复校验，
/// 调用方保证先校验；仅按已知合法结构处理）。current 为全量角色合法配置。
/// 返回合并后的新 json，current 不变（纯函数，无副作用）。
inline nlohmann::json apply_process_config_patch(const nlohmann::json& current,
                                                 const nlohmann::json& patch) {
    nlohmann::json merged = current;
    const bool is_strategy = is_strategy_process_config(current);
    if (patch.contains("args")) {
        merged["args"] = patch["args"];  // 整体覆盖（契约 process）
    }
    if (patch.contains("env")) {  // 递归合并（契约 process）
        for (auto it = patch["env"].begin(); it != patch["env"].end(); ++it) {
            if (it.value().is_null()) {
                merged["env"].erase(it.key());  // null = 删除该 key
            } else {
                merged["env"][it.key()] = it.value();
            }
        }
    }
    if (patch.contains("restart")) {
        merged["restart"] = patch["restart"];  // 整体覆盖（契约 process）
    }
    if (is_strategy) {
        // 策略条目可改字段（契约 process）：出现则覆盖；可选路径字段空串 = 清除该字段
        if (patch.contains("md_source")) {
            merged["md_source"] = patch["md_source"];
        }
        if (patch.contains("work_dir")) {
            merged["work_dir"] = patch["work_dir"];
        }
        for (const char* field : {"python", "config_path", "readme_path", "logs_dir"}) {
            if (!patch.contains(field)) {
                continue;
            }
            if (patch[field].get<std::string>().empty()) {
                merged.erase(field);
            } else {
                merged[field] = patch[field];
            }
        }
        // 策略条目不得携带 display_name（防御：即使 patch 绕过校验也不写入）
        merged.erase("display_name");
    } else if (patch.contains("display_name")) {
        if (patch["display_name"].get<std::string>().empty()) {
            merged.erase("display_name");  // 空串 = 清空（契约 process）
        } else {
            merged["display_name"] = patch["display_name"];
        }
    }
    return merged;
}

}  // namespace dztrader::platform

#endif  // DZTRADER_PLATFORM_PROCESS_H_
