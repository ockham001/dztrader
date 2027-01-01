#ifndef DZTRADER_CORE_ORDER_STATUS_H_
#define DZTRADER_CORE_ORDER_STATUS_H_

/**
 * @file order_status.h
 * @brief 委托状态的**语义分类单一真相源**（终态 / 未成交）—— ADR 0067 决策 7。
 *
 * 为什么必须收敛成一处：仓内原本有三份独立的状态集合副本（两份终态、一份其补集）：
 * - `td_position.cpp` 的 `is_terminal_order_status`（冻结推导：终态要释放冻结）；
 * - `td_report_filter.cpp` 的 `ReportFilter::active_orders`（重连活动委托重建）；
 * - `apps/webui/td_stats.cpp` 的 `kUnfilledStatuses`（统计口径，**极性相反**）。
 *
 * 三处独立维护的直接后果：新增一个状态枚举值时只改一处，另外两路会静默走错——
 * 「冻结在重启路径复活」（重连重建把终态当活动）、「统计把终态算成未成交」，
 * 且两处都不会编译报错。ADR 0067 决策 6 新增 `OrderStatus::PartTradedCancelled` 正是
 * 触发这次收敛的时点。
 *
 * 放 `libs/core` 的理由：本文件是纯 inline 判定、零依赖（只用 `types.h` 的 `OrderStatus` 枚举），
 * `dzcore` 的 include 目录已被 td 与 dzweb 的每个目标继承（先例 `instrument_util.h`），
 * 因此两个进程共用同一份判定而不必为它新增链接依赖。
 *
 * **两份集合的极性**（改这里之前先读）：
 * - 终态集合 = `{AllTraded, Cancelled, Rejected, PartTradedCancelled}`；
 * - 未成交集合 = `{Submitting, NotTraded, PartTraded}` = 非 `Unknown` 状态里终态集合的补集。
 *
 * 二者**不是**严格的补集关系：`Unknown` 既不是终态（读不懂的状态不能当结束，否则冻结
 * 提前释放 → 超平）也不在未成交集合（契约 rest §2.9.3 明文「`Unknown` 的 status 不是终态，
 * 不计入 unfilled_orders」）。因此两个判定各写各的，**不要**用一个取反去实现另一个。
 */

#include <dztrader/types.h>

namespace dztrader {

/// 委托状态是否为**终态**（不再有未成交余量、不再冻结持仓）。
///
/// 终态集合：`AllTraded` / `Cancelled` / `Rejected` / `PartTradedCancelled`。
///
/// **`PartTradedCancelled` 必须是终态**：它表示「父单的全部 leg 都已结束，但 Σ成交 < Σ leg
/// 委托量」（ADR 0067 决策 6）。父单进入终态即终态吸收，任何把它当非终态的实现都会让父单
/// 永久停在冻结态 —— 可用量被永久占住，后续平仓被本地拒。
///
/// **`Unknown` 不是终态**（有意）：柜台给了读不懂的状态码时，这笔单可能正挂在交易所。
/// 判成终态会提前释放冻结（可用量虚高 → 超平），比多冻更危险；多冻只挡下单。
/// 该取舍的证据见 ADR 0069 Consequences（CTP `'2'` 的终态性至今未验证）。
inline bool is_terminal_order_status(OrderStatus status) noexcept {
    return status == OrderStatus::AllTraded || status == OrderStatus::Cancelled ||
           status == OrderStatus::Rejected || status == OrderStatus::PartTradedCancelled;
}

/// 委托状态是否属于**未成交**口径（契约 rest §2.9.5：`Submitting` / `NotTraded` /
/// `PartTraded`）。
///
/// 这是 `unfilled_orders` / `unfilled_volume` 与「活动委托表」的唯一判据。极性**与
/// {@link is_terminal_order_status} 相反**（这一份判「还没结束」），但**不能用取反实现**：
/// `Unknown` 两边都不属于（见文件头）。
inline bool is_unfilled_order_status(OrderStatus status) noexcept {
    return status == OrderStatus::Submitting || status == OrderStatus::NotTraded ||
           status == OrderStatus::PartTraded;
}

}  // namespace dztrader

#endif  // DZTRADER_CORE_ORDER_STATUS_H_
