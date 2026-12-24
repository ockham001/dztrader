#ifndef DZTRADER_WEBUI_POSITION_MATCHING_SOURCE_H_
#define DZTRADER_WEBUI_POSITION_MATCHING_SOURCE_H_

/**
 * @file position_matching_source.h
 * @brief 持仓匹配的只读交易库数据源（#1126，契约 webui-ws §2.6 / ADR 0091 决策 4/5）。
 *
 * 只读交易库、不建任何持仓记录镜像（ADR 0043）、不 JOIN 行情库：
 * `TdReadConnection::open(trade_db_path, kTdReadBusyTimeoutMs)`（200ms busy_timeout +
 * schema 版本校验）→ `td_account_anchor_days`（`positions` 与 `trading_accounts` 取
 * `MAX(date)`）→ `td_anchor_pairs`（复用 `td_account_scope.h` 唯一实现）→ 查 `positions`
 * 中锚点日 `p.volume > 0` 的 `(account_id, instrument_id, direction, volume)` 行。
 *
 * 失败（路径未配置 / 库不存在 / schema 版本不符 / 打开失败 / 繁忙 / 查询失败）返回可读中文
 * 原因 `reason_text` 与原因码 `reason_code`；上层（`SystemAlertsService`）据此产出
 * `positions_ready=false`、`positions=[]` 与 `checks.stg` unknown，不得伪造 0 或匹配。
 * 无快照账户 = 不在锚点日映射中的范围账户（`snapshot_accounts` 不含它）。
 */

#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "position_matching.h"

namespace dztrader::webui {

/// 交易库路径未配置（provider 为空或返回空串）时的内部原因码。
inline constexpr const char* kPositionSourceReasonPathNotConfigured = "path_not_configured";

/// 交易库只读打开失败原因码（`kTdReason*`）→ 中文可读原因（「交易库不可读」的具体原因）；
/// 未知原因码兜底「交易库打开失败」。
[[nodiscard]] std::string position_source_open_failure_text(std::string_view reason);

/// 只读快照结果。
struct PositionSourceResult {
    bool ok = false;
    std::string reason_code;  ///< 失败原因码；`ok=true` 时为空
    std::string reason_text;  ///< 中文可读原因；`ok=true` 时为空
    std::vector<ActualPositionRow> rows;
    /// 有锚点日快照的账户集合（`positions` 或 `trading_accounts` 任一快照表的 `MAX(date)`
    /// 存在）；无快照的范围账户不出现在这里。
    std::set<std::string> snapshot_accounts;
};

/// 按仪表盘账户范围与各账户锚点日只读查询交易库实际持仓。
///
/// @param trade_db_path 交易库绝对路径（空 = 未配置）
/// @param scope_accounts 仪表盘账户范围（含离线 / 未启用、已排除删除）
/// @return `ok=true` 时 `rows` / `snapshot_accounts` 有效（范围为空也可 ok）；失败时
///         `reason_code` 与 `reason_text` 均非空
[[nodiscard]] PositionSourceResult read_position_snapshot(
    const std::string& trade_db_path, const std::vector<std::string>& scope_accounts);

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_POSITION_MATCHING_SOURCE_H_
