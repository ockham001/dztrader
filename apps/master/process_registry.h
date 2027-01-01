#ifndef DZTRADER_MASTER_PROCESS_REGISTRY_H_
#define DZTRADER_MASTER_PROCESS_REGISTRY_H_

/**
 * @file process_registry.h
 * @brief 进程注册：从 dztraderd.json 加载进程条目。
 *
 * 仅解析 json 配置得到 entries_(不含 scan-only 条目)。
 * 启动子进程时(launch_child)若 entry.exe 为空, 调 find_exe_by_stem 实时扫描填充。
 */

#include "config.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace dztrader::master {

class ProcessRegistry {
public:
    /// 从 dztraderd.json 加载进程条目 (不再扫描 app_root)。
    void load(const std::filesystem::path& config_path);

    /// 获取所有已注册的进程条目 (仅 json 声明条目)。
    const std::vector<ProcessEntry>& entries() const;

    /// 按名称查找，未找到返回 nullptr。
    const ProcessEntry* find(std::string_view name) const;

    /// 实时扫描 App Root 和子目录, 查找指定 stem 的可执行文件。
    /// 找到返回 ProcessEntry (含 exe 路径), 未找到返回 nullptr。
    /// 不会修改 entries_ 缓存 (扫描结果不缓存)。
    /// 失败路径 C: 子目录 IO 错误时打 WARN 并跳过该子目录。
    const ProcessEntry* find_exe_by_stem(std::string_view name) const;

    /// 运行时更新 display_name (用于 PROCESS_CONTROL start 时
    /// 将 dzweb 透传的 display_name 注入 registry, 供后续 send_process_status 查询)。
    /// 未找到条目时无操作。返回是否实际更新。
    bool update_display_name(std::string_view name, const std::string& display_name);

    /// 运行时以全量配置更新条目 (store apply 回调用; 未找到无操作)。
    /// 非策略条目: 更新 args/env/restart/display_name；
    /// 策略条目 (category=="strategy"): 更新 args/env/restart/md_source/work_dir
    /// (并同步 start_dir)/python/config_path/readme_path/logs_dir/enabled,
    /// 保持 display_name 为空, 不改 name/category/exe/kind。
    void update_entry(std::string_view name, const nlohmann::json& full);

    /// 运行时动态注册（迭代 2）。
    void register_strategy(ProcessEntry entry);

    /// 运行时动态注册网关进程（PROCESS_CONTROL start 未注册目标扫描命中时,
    /// 契约 process 修订: "添加行情源"场景动态注册并持久化 dztraderd.json）。
    /// 已存在同名条目: 抛 Exception(dztrader::ErrorCode::AlreadyExists)。
    void register_gateway(ProcessEntry entry);

    /// 运行时注销（迭代 2）。
    void unregister(std::string_view name);

private:
    std::vector<ProcessEntry> entries_;
};

}  // namespace dztrader::master

#endif  // DZTRADER_MASTER_PROCESS_REGISTRY_H_
