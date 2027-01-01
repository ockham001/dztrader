/**
 * @file commit_command.h
 * @brief `dzdp_gm commit`：把一批暂存行应用到合约表（#820；契约 rest §2.12.4）
 *
 * ## 状态机与三个失败边界
 *
 * - 状态判定先于版本校验：`committed` 重复提交**幂等**（回放既有 summary，不要求版本令牌）；
 *   `discarded` / `abandoned` / `failed` → 非法状态；`fetching` / `committing` → 正在处理中；
 *   只有 `ready` 继续往下走。
 * - `ready`：`--preview` 只算预览 + 库版本令牌（不写库）；`--market-version TOK` 先比对
 *   当前库令牌，不符 → 「预览过期，要求重新预览」（确定失败、未写库）。
 * - 应用本体是 `apply_instrument_import()` 的**单事务**（`BEGIN IMMEDIATE`，15 s 写档
 *   由 `MarketWriteConnection` 的 busy_timeout 给出）：事务提交前崩溃 → 合约表一行未改、
 *   批次停在 `committing`、暂存完整，gc 核对后回 `ready` 可重试。
 * - 应用成功 → 平台库**再一个单事务**做收尾：删该批暂存行 + 状态 `committed` + 写
 *   `summary_json` / `committed_at`。这步失败 = 结果未确认（**不得说成功**），批次留
 *   `committing`、暂存残留；gc 重算 plan 发现无 insert/fill → 判定已提交并补收尾，
 *   重放幂等、不丢数据。
 *
 * ## 可测性
 *
 * {@link run_commit()} 收显式路径（平台库 / 行情库）与显式导入日期，不读 `paths::*`、
 * 不依赖 `DZTRADER_HOME`——单测直接用临时真库；`run_commit_command()` 才是读路径 + 打印
 * 的 CLI 包装。
 */
#ifndef DZTRADER_DP_GM_COMMIT_COMMAND_H_
#define DZTRADER_DP_GM_COMMIT_COMMAND_H_

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "command_result.h"

namespace dztrader::dp::gm {

/// `run_commit()` 的输入。
struct CommitRequest {
    std::filesystem::path platform_db_path;  ///< 暂存库（批次头 + 暂存行）
    std::filesystem::path market_db_path;    ///< 行情库（合约表）
    std::int64_t batch_id = 0;
    bool preview = false;         ///< true = 只打印预览与库版本令牌，不写任何库
    std::string market_version;   ///< 非空 = 用户看过的预览令牌（应用前比对）
    int busy_timeout_ms = 15000;  ///< 行情库写锁等锁档位（契约 §2.12.4 的 15 s 写档）

    /// 导入执行日（`dztrader::Date` 天数）：郑商所规范化「已到期」判定使用；0 = 当前 UTC 日期。
    /// 测试用固定日期，生产不传。
    std::int32_t import_date_days = 0;
};

/// 执行一次提交 / 预览（显式路径；单测入口）。
[[nodiscard]] CommandResult run_commit(const CommitRequest& request);

/// CLI 包装：解析 `commit` 之后的参数（`argv[2..]`），读 `paths::*`，打印 stdout JSON /
/// stderr 诊断，返回退出码。
[[nodiscard]] int run_commit_command(const std::vector<std::string_view>& args);

}  // namespace dztrader::dp::gm

#endif  // DZTRADER_DP_GM_COMMIT_COMMAND_H_
