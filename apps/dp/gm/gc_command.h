/**
 * @file gc_command.h
 * @brief `dzdp_gm gc`：回收过期批次（#820；契约 rest §2.12.4「长期停在 committing 的
 *        批次由 gc 先核对再收敛，不得静默删暂存」）
 *
 * ## 回收规则（阈值是实现定义，见 `batch_options.h` 的 {@link GcOptions}）
 *
 * - `fetching` 超过阈值：取数子进程已死（本地看门狗或崩溃），标 `abandoned` + 删暂存行；
 * - `ready` 超过阈值：用户长期未决定，标 `abandoned` + 删暂存行；
 * - `committing` 超过阈值：**先核对再收敛**（不得静默删暂存）——重算 plan：
 *   - 无 insert / fill ⇒ 重放不会产生改动 ⇒ 判「已提交」：补 summary + 删暂存 + `committed`；
 *   - 否则 ⇒ 判「未提交」：`committing → ready`、清 failure、暂存保留（可重新预览后提交）；
 *   - 行情库不可用 / 无法判定 ⇒ 保持 `committing` 并写 `failure_json=commit_unconfirmed`。
 *
 * 每个子命令**启动期**做一次 best-effort gc（默认阈值），显式 `gc` 子命令可按参数覆盖
 * （例如 `--committing-stale-seconds 0` 立刻收敛崩溃残留）。
 */
#ifndef DZTRADER_DP_GM_GC_COMMAND_H_
#define DZTRADER_DP_GM_GC_COMMAND_H_

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

#include "command_result.h"

namespace dztrader::dp::gm {

/// `run_gc()` 的输入（显式路径；单测入口）。
struct GcRequest {
    std::filesystem::path platform_db_path;  ///< 暂存库（批次头 + 暂存行）
    std::filesystem::path market_db_path;    ///< 行情库（`committing` 核对需要；可缺失）
    bool dry_run = false;                    ///< 只列候选、不写库
    int fetching_stale_seconds = 3600;
    int ready_stale_seconds = 604800;
    int committing_stale_seconds = 3600;
    int busy_timeout_ms = 15000;
    std::int32_t import_date_days = 0;     ///< 0 = 当前 UTC 日期（核对 plan 用）
    std::optional<std::int64_t> batch_id;  ///< 只处理指定批次（可选；仍受阈值约束）
};

/// 执行一次回收（显式路径；单测入口）。
[[nodiscard]] CommandResult run_gc(const GcRequest& request);

/// 子命令启动期的 best-effort 回收：失败只在 stderr 警告，不影响子命令退出码。
void run_startup_gc();

/// CLI 包装：解析 `gc` 之后的参数，读 `paths::*`，打印并返回退出码。
[[nodiscard]] int run_gc_command(const std::vector<std::string_view>& args);

}  // namespace dztrader::dp::gm

#endif  // DZTRADER_DP_GM_GC_COMMAND_H_
