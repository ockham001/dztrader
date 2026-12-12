/**
 * @file discard_command.h
 * @brief `dzdp_gm discard`：取消一个批次（只删暂存行，合约表一行不动；#820；
 *        契约 rest §2.12.5）
 *
 * 允许 `ready` / `failed` → 清理暂存 + 状态 `discarded`；`discarded` / `abandoned`
 * 重复取消**幂等**（清理残留行、状态不变）；`committed` → 非法状态（已写入的数据不能靠
 * 取消回滚）；`fetching` / `committing` → 正在处理中（在途任务不提供中止，交给 gc 收敛）。
 */
#ifndef DZTRADER_DP_GM_DISCARD_COMMAND_H_
#define DZTRADER_DP_GM_DISCARD_COMMAND_H_

#include <cstdint>
#include <filesystem>
#include <string_view>
#include <vector>

#include "command_result.h"

namespace dztrader::dp::gm {

/// `run_discard()` 的输入（显式路径；单测入口）。
struct DiscardRequest {
    std::filesystem::path platform_db_path;  ///< 暂存库（批次头 + 暂存行）
    std::int64_t batch_id = 0;
};

/// 执行一次取消（显式路径；单测入口）。
[[nodiscard]] CommandResult run_discard(const DiscardRequest& request);

/// CLI 包装：解析 `discard` 之后的参数，读 `paths::*`，打印并返回退出码。
[[nodiscard]] int run_discard_command(const std::vector<std::string_view>& args);

}  // namespace dztrader::dp::gm

#endif  // DZTRADER_DP_GM_DISCARD_COMMAND_H_
