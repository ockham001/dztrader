#ifndef DZTRADER_MASTER_CONFIG_H_
#define DZTRADER_MASTER_CONFIG_H_

/**
 * @file config.h
 * @brief Master 进程配置：数据结构与 JSON 解析。
 */

#include <dztrader/core/json_section.h>
#include <dztrader/platform/process.h>
#include <dztrader/platform/strategy_io.h>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace dztrader::master {

/// 进程类别，决定默认重启策略和启动语义。
/// Internal = 非策略、非行情/交易网关的内部子进程（如 dzsysmon）。
enum class Category : uint8_t { GatewayMd, GatewayTd, Strategy, WebUI, Internal };

/// 单个进程条目（来自 dztraderd.json 配置）。
struct ProcessEntry {
    std::string name;  // "dzmd_ctp", "dztd_ctp", "my_strategy"
    Category category;
    std::filesystem::path exe;      // boost::process 参数 1 (可能为空, launch_child 时按需扫描填充)
    std::vector<std::string> args;  // boost::process 参数 2
    std::filesystem::path start_dir;                   // process_start_dir
    std::unordered_map<std::string, std::string> env;  // 合并到 process_environment
    platform::RestartPolicy restart;

    /// 用户可读显示名 (来自 dztraderd.json md/td/internal section 的 display_name 字段,
    /// 或运行时通过 PROCESS_CONTROL start 帧动态注入)。
    /// 为空时前端 UI 应回退到 name 显示。
    std::string display_name;

    /// 策略绑定的行情源名 (仅 Category::Strategy 有效, 必须非空且合法)。
    /// master 注入 DZTRADER_MD_SOURCE 并据其编排启动依赖 (md ready 后才 spawn)。
    /// 非 Strategy 条目携带 md_source 视为配置错误。
    std::string md_source;

    /// 策略入口类型 (仅 Category::Strategy 有效): "native" / "python"。
    /// 缺省按 exe 扩展名推断 (.py → python, 其余 → native)。
    std::string kind;
    /// 策略工作目录 (仅 Category::Strategy 有效); 缺省为 exe 所在目录。
    /// 解析后 start_dir 同步为 work_dir (供 ChildProcess 工作目录沿用)。
    std::filesystem::path work_dir;
    /// 策略显式 Python 解释器路径 (仅 kind=python 可出现; 空 = 未设置)。
    std::string python;
    /// 策略可选显式路径 (空 = 未设置)。
    std::string config_path;
    std::string readme_path;
    std::string logs_dir;
    /// 策略期望运行态 (仅 Category::Strategy 有效; 缺省 false)。
    bool enabled = false;
};

/// [master] 段配置 (单进程停止超时 + 旧页清理策略; 日志相关字段迁移到 LogConfig)。
struct MasterConfig {
    /// 单进程停止超时阈值 (秒), 超时后主进程强制 kill 子进程
    /// 对应 ProcessSupervisor::single_stop_timeout_sec_, 默认 3
    int single_stop_timeout_sec = 3;

    /// 行情源就绪等待超时 (秒): start_all 第三趟同步等待各 md 源 ready 的时长,
    /// 超时后未 ready 源的绑定策略进 pending。默认 5; <1 时 clamp 到 1 (同
    /// single_stop_timeout_sec 规则)。
    int md_ready_timeout_sec = 5;

    /// 旧页清理策略 (全局统一: master 为唯一清理者, event + 全部 md 通道共用;
    /// 语义对齐 shm::CleanupPolicy, 皆为 0 表示不清理)。仅人工经配置文件修改。
    uint64_t cleanup_max_page_count = 200;
    uint64_t cleanup_max_page_age_hours = 24;

    /// Python 解释器路径（可选）: 策略条目未显式给出 `python` 且未设置 DZTRADER_PYTHON 时
    /// 使用（契约 process：显式 `python` → DZTRADER_PYTHON → [master].python_executable
    /// → PATH 探测 `python3`/`python`）。空串 = 未配置。
    std::string python_executable;

    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(MasterConfig,
                                                single_stop_timeout_sec,
                                                md_ready_timeout_sec,
                                                cleanup_max_page_count,
                                                cleanup_max_page_age_hours,
                                                python_executable)

    /// 从 JSON 文件的 "master" section 加载
    static MasterConfig load(const std::filesystem::path& path,
                             const std::string& section = "master");
    /// 原子写入到 "master" section (保留其他 section 不变)
    void save(const std::filesystem::path& path, const std::string& section = "master") const;
};

/// SHM 全局参数 (仅 meta_file_size, 启动后不变; event 子段由 EventShmConfig 类管理)。
struct ShmGlobalConfig {
    uint64_t meta_file_size = 1 * 1024 * 1024;  // 默认 1MB, 所有通道共用

    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(ShmGlobalConfig, meta_file_size)

    /// 从 JSON 文件的 "shm" section 加载 (只读 meta_file_size, 忽略 event 子段)
    static ShmGlobalConfig load(const std::filesystem::path& path,
                                const std::string& section = "shm");
    /// 原子写入 "shm" section (保留 event 子段不变)
    void save(const std::filesystem::path& path, const std::string& section = "shm") const;
};

/// dztraderd.json 解析结果 (启动时聚合加载,运行时不再使用)
/// 注: log section 不在此结构体中——ShmManager 内部的 LogConfig 类自行加载
/// 注: shm.event 子段不在此结构体中——ShmManager 内部的 EventShmConfig 类自行加载
struct Config {
    MasterConfig master;         // 从 "master" section 读
    ShmGlobalConfig shm_global;  // 从 "shm" section 读 (仅 meta_file_size)
    std::vector<ProcessEntry> entries;
};

/// 解析 dztraderd.json 并返回 Config。
/// 文件不存在或 JSON 解析失败抛 std::runtime_error。
Config parse_master_json(const std::filesystem::path& config_path);

/// strategy_console 全量四字段配置解析结果（启动加载与 SET 帧共用同一校验器）。
struct StrategyConsoleConfigParseResult {
    bool ok = false;
    platform::StrategyConsoleConfig config;
    bool clamped = false;                    ///< cleanup_interval_sec 低于 60 被钳为 60
    int requested_cleanup_interval_sec = 0;  ///< 钳制前请求值（仅 ok 且 clamped 时有意义）
    std::string error;                       ///< ok=false 时的失败原因（小写英文）
};

/// 解析并校验 strategy_console 配置对象（四字段全量必填、均为正整数；
/// cleanup_interval_sec 低于 kMinCleanupIntervalSec 时钳为 60）。
/// 契约 process「strategy_console 配置段」与 dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG。
StrategyConsoleConfigParseResult parse_strategy_console_config(const nlohmann::json& payload);

/// 生效配置 → 全量四字段 JSON 对象（dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG payload）。
nlohmann::json strategy_console_config_json(const platform::StrategyConsoleConfig& config);

/// 原子持久化 strategy_console 段（只写四字段，保留其它 section；失败抛 std::runtime_error）。
void save_strategy_console_config(const std::filesystem::path& config_path,
                                  const platform::StrategyConsoleConfig& config);

/// 启动期加载 strategy_console 段：段缺失 → 默认值并写回四字段；段存在但非法
/// （缺字段/非整数/≤0）→ 记 WARN、以默认值生效并写回（自愈）；合法但需钳制或含多余字段
/// → 以规范化四字段写回。写回失败只记 WARN，不阻塞启动。
platform::StrategyConsoleConfig load_strategy_console_config(
    const std::filesystem::path& config_path);

/// 生成默认 dztraderd.json 配置文件。
/// 文件已存在时不覆盖。失败抛 std::runtime_error。
void generate_default_config(const std::filesystem::path& json_path);

/// 向 dztraderd.json 写入 [md.<name>] / [td.<name>] / [internal.<name>] 段（若已存在则覆盖）。
/// category 决定写入哪个 section (GatewayMd -> md, GatewayTd -> td,
/// Internal -> internal)。Strategy 走 write_strategy_section, WebUI 正常路径走
/// write_webui_section; 其余类别沿用历史兜底 td 段。
/// 契约 process: 非策略进程 (dzmd_*/dztd_*/dzweb/dzsysmon) 的 exe 路径和 start_dir
/// 不持久化到 json。
void write_gateway_section(const std::filesystem::path& config_path,
                           Category category,
                           const std::string& gateway_name,
                           const std::vector<std::string>& args,
                           const platform::RestartPolicy& restart,
                           const std::string& display_name = "");

/// 向 dztraderd.json 写入 [webui] 段（若已存在则覆盖）。
void write_webui_section(const std::filesystem::path& config_path,
                         const std::vector<std::string>& args,
                         const platform::RestartPolicy& restart,
                         const std::string& display_name = "");

/// 向 dztraderd.json 写入/更新单个 strategy 条目（strategy section 为数组,
/// 按 exe 派生的策略 ID（ASCII 大小写不敏感）匹配替换; 不存在则追加）。
/// 旧条目未提供的字段保留、新字段覆盖; 条目不写 name/kind/display_name/start_dir
/// （name 与 kind 由 exe 派生，合并结果与新增条目均清除这些字段）。
/// 由 ProcessConfigStore 策略条目的 persist 回调调用, 保证编辑 args/env 时
/// 不把该条目或 md_source 写丢 (此前误写 md.<name> 段, BUG 修复)。
void write_strategy_section(const std::filesystem::path& config_path,
                            const nlohmann::json& strategy_entry);

/// 从 dztraderd.json 的 strategy section 删除指定策略 ID 的条目（按条目 exe 派生 ID
/// ASCII 大小写不敏感匹配；不存在则无操作）。
void remove_strategy_section(const std::filesystem::path& config_path, const std::string& name);

/// 从 dztraderd.json 删除 [md.<name>] / [td.<name>] / [internal.<name>] 段
/// （若不存在则无操作）。section 路由同 write_gateway_section。
void remove_gateway_section(const std::filesystem::path& config_path,
                            Category category,
                            const std::string& gateway_name);

/// 从 dztraderd.json 删除 [webui] 段（若不存在则无操作）。
void remove_webui_section(const std::filesystem::path& config_path);

/// 类别转字符串（用于日志）。
const char* category_str(Category cat);

/// 给定类别的默认重启策略 (platform::RestartPolicy)。
platform::RestartPolicy default_restart_policy(Category cat);

}  // namespace dztrader::master

#endif  // DZTRADER_MASTER_CONFIG_H_
