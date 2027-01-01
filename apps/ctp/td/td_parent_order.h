#ifndef DZTRADER_CTP_TD_PARENT_ORDER_H_
#define DZTRADER_CTP_TD_PARENT_ORDER_H_

/**
 * @file td_parent_order.h
 * @brief 父单状态聚合的**转移函数**（#581 / ADR 0067 决策 6）。
 *
 * AUTO 拆单把一笔委托拆成最多 3 笔柜台报单（leg），而策略/前端/DB 只看到一条父单
 * （`order_id`）。父单状态不是「N 个 leg 状态的集合映射」，而是**带上一状态的转移函数**：
 *
 * ```
 * 新父单状态 = F(父单当前状态, leg 状态数组, leg 委托量, leg 成交量)
 * ```
 *
 * 必须是转移函数而非纯映射，因为存在**终态吸收**：父单一旦进入终态，后续 leg 回报不得把
 * 它拉回非终态。纯映射无法表达这条（同一组 leg 输入可能对应「刚开始聚合」或「早已结束」两种
 * 合法答案），只能靠调用方额外判一次——那正是两份实现的开端。
 *
 * 三条硬规则（每条都对应一个具体故障，改动前先读）：
 *
 * 1. **满成判据用 Σ成交 vs Σ leg 委托量，不用父单量。** 部分 leg 可能根本没发出去（发单失败
 *    被回滚），此时父单 `volume` 仍大于 Σ leg 量；用父单量比会把「全成」错判成「部分成交后
 *    终止」，策略据此以为还有余量。ADR 0067 决策 6。
 * 2. **`REJECTED` 不作为本函数的输出。** 柜台的拒单不进 `OrderStatus` 状态机（CTP 走
 *    `OrderSubmitStatus` / `OnErrRtnOrderInsert`），本地预发单拒单则由 `reject_order` 直接
 *    写父单行、根本不产生 leg。把「被拒」塞进融合输出会让「1 leg 全成 + 1 leg 被拒」的混合
 *    结局显示成整笔被拒。被拒的 leg 在本函数里只按**终态、零成交**参与计算。
 * 3. **零成交的全撤落 `CANCELLED`，不是 `dztrader::OrderStatus::PartTradedCancelled`。**
 *    ADR 0067 决策 6 的字面表述（「全部 leg 终态且 Σ成交 < Σ leg 委托量」）没有给零成交例外，
 *    但照字面实现会让「从未成交过、全部撤掉」的单显示「部分成交后撤销」——这是用户可见的
 *    失真。用户 2026-12-03 在本票拍板收窄为：`Σ成交 == 0 → CANCELLED`；
 *    `0 < Σ成交 < Σ leg 委托量 → PART_TRADED_CANCELLED`。缺口登记在 #581 收尾报告。
 *
 * 决策来源 ADR 0067（2026-12-03 定稿）。
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

#include <dztrader/types.h>         // dztrader::OrderStatus/dztrader::Volume
#include <dztrader/order_status.h>  // is_terminal_order_status（终态单一真相源）

namespace dztrader::ctp {

/// 一个 leg 参与聚合所需的全部事实。
///
/// **只带聚合要用的字段**：leg 的柜台身份（`order_ref` / 撤单定位）属于撤单与冻结模型
/// （`td_report_filter.h` / #583），不属于状态转移。多带字段会让本函数与持久化/会话层耦合，
/// 也就没法在纯函数层穷举「全部终态 × Σ成交相对 Σ委托量」的组合。
struct ParentLegState {
    dztrader::OrderStatus status = dztrader::OrderStatus::Submitting;  ///< 该 leg 的柜台状态
    dztrader::Volume volume = 0;         ///< 该 leg 的委托量（不是父单量）
    dztrader::Volume volume_traded = 0;  ///< 该 leg 的成交量
};

/// 父单状态转移：输入父单当前状态 + 全部 leg 状态，返回**新的父单状态**。
///
/// 算法（顺序即优先级）：
/// 1. `legs` 为空 → 返回 `current`（没有任何 leg 事实，不改变父单状态）；
/// 2. `current` 已是终态 → 返回 `current`（**终态吸收**：迟到的 leg 回报不得复活父单）；
/// 3. 存在非终态 leg → `Σ成交 > 0` ? `PART_TRADED` :（全部 leg 仍 `SUBMITTING` ? `SUBMITTING`
///    : `NOT_TRADED`）；
/// 4. 全部 leg 终态 → `Σ成交 >= Σ leg 委托量` ? `ALL_TRADED`
///    :（全部 leg 都是 `REJECTED` 且 `Σ成交 == 0` ? `REJECTED`
///    :（`Σ成交 == 0` ? `CANCELLED` : `PART_TRADED_CANCELLED`））。
///
/// 边界约定：
/// - 负量按 0 计（柜台脏数据不得让 Σ 变小而误判「满成」）；单 leg 成交量夹取到
///   `[0, volume]`，防 `VolumeTraded > Volume` 的异常数据把 Σ 撑到超过 Σ 委托量；
/// - `Σ成交 >= Σ委托量` 用 `>=` 而非 `==`：夹取后仍可能因 leg 之间交叉而对不上，宁可判
///   「全部成交」（终态，释放冻结）也不要把一笔已成的单卡在非终态永久冻结；
/// - leg 的 `dztrader::OrderStatus::Unknown` **不是终态**（见
/// `order_status.h`）：读不懂的状态照挂，
///   父单停在非终态是 fail-safe 方向。
///
/// @param current 父单当前状态（无历史时传 `dztrader::OrderStatus::Submitting`）
/// @param legs 该父单的**全部** leg 状态（调用方负责保证完整：缺一个 leg 会让「全部终态」
///   判据提前成立，父单在还有 leg 挂着时就进终态并释放冻结）
///
/// **三个函数都内联在本头**（实现不另起 TU）：`td_report_filter.cpp` 是它们唯一的消费方，
/// 而那个文件被每个 td 会话级测试目标编译。放到 `.cpp` 里会让所有这类目标多链一个 TU，
/// 且测试目标还要单独补源文件——为一个 40 行纯逻辑付两份链接代价。逻辑无 IO、无分配，
/// 内联不损害可测性（测试直接 include 本头）。
///
/// Σ leg 委托量（夹取负值为 0）。父单 `volume` **不用**它覆盖——`volume` 语义是「原始委托量」
/// （契约 td-data-sync §3），只有满成判据用 Σ leg 量（见文件头规则 1）。
[[nodiscard]] inline std::int64_t sum_leg_volume(std::span<const ParentLegState> legs) noexcept {
    std::int64_t total = 0;
    for (const ParentLegState& leg : legs) {
        total += leg.volume > 0 ? leg.volume : 0;
    }
    return total;
}

/// Σ leg 成交量（单 leg 夹取到 `[0, 该 leg 委托量]`）。
[[nodiscard]] inline std::int64_t sum_leg_volume_traded(
    std::span<const ParentLegState> legs) noexcept {
    std::int64_t total = 0;
    for (const ParentLegState& leg : legs) {
        const std::int64_t volume = leg.volume > 0 ? leg.volume : 0;
        if (leg.volume_traded <= 0) {
            continue;
        }
        total += std::min<std::int64_t>(leg.volume_traded, volume);
    }
    return total;
}

[[nodiscard]] inline dztrader::OrderStatus aggregate_parent_status(
    dztrader::OrderStatus current, std::span<const ParentLegState> legs) noexcept {
    if (legs.empty()) {
        // 没有 leg 事实（父单刚建、尚未发出任何 leg 的瞬间）：沿用当前状态，不猜。
        return current;
    }
    // 终态吸收：父单一旦结束，迟到的 leg 回报（登录重放、撤单后的补偿回报）不得复活它。
    if (is_terminal_order_status(current)) {
        return current;
    }

    bool all_terminal = true;
    bool all_submitting = true;
    for (const ParentLegState& leg : legs) {
        if (!is_terminal_order_status(leg.status)) {
            all_terminal = false;
        }
        if (leg.status != dztrader::OrderStatus::Submitting) {
            all_submitting = false;
        }
    }
    const std::int64_t traded = sum_leg_volume_traded(legs);

    if (!all_terminal) {
        // 还有 leg 在飞。有成交 → 部分成交；一个都还没成交 → 未成交（或仍在提交中）。
        // 这里**不**看父单量：部分 leg 未发出时父单量更大，拿它比会得出错误的中间态。
        if (traded > 0) {
            return dztrader::OrderStatus::PartTraded;
        }
        return all_submitting ? dztrader::OrderStatus::Submitting
                              : dztrader::OrderStatus::NotTraded;
    }

    // 全部 leg 终态。满成判据用 Σ成交 vs Σ leg 委托量（不是父单量，见文件头规则 1）。
    const std::int64_t ordered = sum_leg_volume(legs);
    if (traded >= ordered) {
        // ordered 为 0（全部 leg 量都是脏数据）时也落这里：没有可成交的量，等价「全部成交」。
        // 这是防御性归类，正常路径不会出现 0 量 leg（规划层已拒绝 <= 0 手数）。
        return dztrader::OrderStatus::AllTraded;
    }
    // 全部 leg 都被**柜台/交易所**拒掉（零成交）→ 父单 `REJECTED`。
    //
    // 与 ADR 0067 决策 6「`REJECTED` 不作为 leg 状态融合的输出」的关系（用户 2026-12-03 拍板
    // 的精确边界）：那条规则针对的是**本地拒单**（一笔 leg 都没发出去，走
    // `reject_order` / `accept_local_reject`，不经过本函数）与**混合结局**（部分 leg 成、
    // 部分被拒，必须显示 `PART_TRADED_CANCELLED` 而不是「整笔被拒」）。而「全部 leg 都被柜台
    // 拒」是另一回事：整笔委托确实一笔没成，把它显示成「已撤销」会让用户以为有人撤过单。
    // 因此：每个 leg 都是 `REJECTED` → `REJECTED`；否则零成交 → `CANCELLED`。
    bool all_rejected = true;
    for (const ParentLegState& leg : legs) {
        if (leg.status != dztrader::OrderStatus::Rejected) {
            all_rejected = false;
            break;
        }
    }
    if (all_rejected && traded == 0) {
        return dztrader::OrderStatus::Rejected;
    }
    if (traded == 0) {
        // 零成交的全撤落 CANCELLED，不是 PART_TRADED_CANCELLED（文件头规则 3，用户拍板）。
        return dztrader::OrderStatus::Cancelled;
    }
    return dztrader::OrderStatus::PartTradedCancelled;
}

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_PARENT_ORDER_H_
