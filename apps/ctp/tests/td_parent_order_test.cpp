/**
 * @file td_parent_order_test.cpp
 * @brief 父单状态聚合**转移函数**的判据（#581 / ADR 0067 决策 6）。
 *
 * 分工：本目标只钉「N 个 leg 状态 + leg 委托量 + 父单当前状态 → 新父单状态」这个纯函数；
 * 「聚合行怎么被维护、怎么推帧/落库」在 `td_report_filter` / `td_account_session` 的层面断言
 * （`td_place_order_validation_test` 的会话级用例）。
 *
 * **表驱动 + 手写期望**（票面 AC）：期望值全部按 ADR 0067 决策 6 的规则**手算**写死，
 * 不调用被测实现生成。为了证明这些断言真的能失败，本文件末尾附了手工变异记录（本仓 C++ 侧
 * 无变异测试工具，`scripts/mutation_probe.py` 只驱动前端 vitest；#576 已确立这个替代手段）。
 *
 * **手工变异基线**（本仓 C++ 侧无变异测试工具；每次只改 `td_parent_order.h`，重建后跑本目标，
 * 确认变红后还原）：
 * 1. 把满成判据从 `Σ成交 vs Σ leg 委托量` 改成 `Σ成交 vs 首 leg 委托量` →
 *    `PartialFillAfterOneLegCancelledIsPartTradedCancelled` 与
 *    `FullFillJudgedAgainstSumOfLegVolumeNotParentVolume` 变红。
 * 2. 删掉终态吸收（`is_terminal_order_status(current)` 早退）→
 *    `TerminalParentAbsorbsLateLegReport` 变红。
 * 3. 把零成交全撤从 `CANCELLED` 改回 `PART_TRADED_CANCELLED` →
 *    `AllLegsCancelledWithoutAnyFillIsCancelled` 变红。
 * 4. 让非终态分支在「有成交」时也返回 `SUBMITTING` →
 *    `InFlightWithPartialFillIsPartTraded` 变红。
 */

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include <dztrader/data_type.h>

#include "td/td_parent_order.h"

namespace dztrader::ctp {
namespace {

using Legs = std::vector<ParentLegState>;

ParentLegState leg(DzOrderStatus status, DzVolume volume, DzVolume traded = 0) {
    ParentLegState s;
    s.status = status;
    s.volume = volume;
    s.volume_traded = traded;
    return s;
}

DzOrderStatus agg(DzOrderStatus current, const Legs& legs) {
    return aggregate_parent_status(current,
                                   std::span<const ParentLegState>(legs.data(), legs.size()));
}

int status_int(DzOrderStatus s) { return static_cast<int>(s); }

// ============================================================================
// 非终态：中间态
// ============================================================================

TEST(ParentOrderAggregateTest, AllLegsSubmittingStaysSubmitting) {
    // 三个 leg 都刚发出、零成交：父单仍在提交中（不是「未成交」——柜台还没回任何东西）。
    const DzOrderStatus s = agg(
        DZ_ORDER_SUBMITTING,
        {leg(DZ_ORDER_SUBMITTING, 2), leg(DZ_ORDER_SUBMITTING, 3), leg(DZ_ORDER_SUBMITTING, 5)});
    EXPECT_EQ(status_int(s), status_int(DZ_ORDER_SUBMITTING));
}

TEST(ParentOrderAggregateTest, LegNotTradedWithoutAnyFillIsNotTraded) {
    // 有 leg 已回「未成交挂单」、但一个都没成交 → 父单未成交。
    const DzOrderStatus s =
        agg(DZ_ORDER_SUBMITTING, {leg(DZ_ORDER_NOT_TRADED, 3), leg(DZ_ORDER_SUBMITTING, 2)});
    EXPECT_EQ(status_int(s), status_int(DZ_ORDER_NOT_TRADED));
}

TEST(ParentOrderAggregateTest, InFlightWithPartialFillIsPartTraded) {
    // 有 leg 部分成交、其余还在飞 → 父单部分成交（`PART_TRADED` 非终态）。
    const DzOrderStatus s =
        agg(DZ_ORDER_SUBMITTING, {leg(DZ_ORDER_PART_TRADED, 3, 1), leg(DZ_ORDER_SUBMITTING, 4)});
    EXPECT_EQ(status_int(s), status_int(DZ_ORDER_PART_TRADED));
}

TEST(ParentOrderAggregateTest, EmptyLegListKeepsCurrentStatus) {
    // 没有 leg 事实（父单刚建、尚未发出任何 leg）：不猜，原样返回当前状态。
    for (DzOrderStatus current : {DZ_ORDER_SUBMITTING, DZ_ORDER_PART_TRADED, DZ_ORDER_ALL_TRADED}) {
        SCOPED_TRACE(status_int(current));
        EXPECT_EQ(status_int(agg(current, {})), status_int(current));
    }
}

// ============================================================================
// 终态吸收（ADR 0067 决策 6 的第二条硬规则）
// ============================================================================

TEST(ParentOrderAggregateTest, TerminalParentAbsorbsLateLegReport) {
    // 父单已是终态：后续任何 leg 回报都不得把它拉回非终态（列表不能来回跳）。
    for (DzOrderStatus terminal : {DZ_ORDER_ALL_TRADED, DZ_ORDER_CANCELLED, DZ_ORDER_REJECTED,
                                   DZ_ORDER_PART_TRADED_CANCELLED}) {
        SCOPED_TRACE(status_int(terminal));
        // 迟到的 leg 回报说「这个 leg 还在飞、零成交」——终态吸收后父单仍是原来的终态。
        EXPECT_EQ(status_int(agg(terminal, {leg(DZ_ORDER_SUBMITTING, 3)})), status_int(terminal));
        // 迟到的 leg 全成也一样。
        EXPECT_EQ(status_int(agg(terminal, {leg(DZ_ORDER_ALL_TRADED, 3, 3)})),
                  status_int(terminal));
    }
}

// ============================================================================
// 全部 leg 终态：三条终态规则
// ============================================================================

TEST(ParentOrderAggregateTest, AllLegsFullyFilledIsAllTraded) {
    // Σ成交 5 == Σ leg 委托量 5 → 全部成交。
    const DzOrderStatus s =
        agg(DZ_ORDER_PART_TRADED, {leg(DZ_ORDER_ALL_TRADED, 2, 2), leg(DZ_ORDER_ALL_TRADED, 3, 3)});
    EXPECT_EQ(status_int(s), status_int(DZ_ORDER_ALL_TRADED));
}

TEST(ParentOrderAggregateTest, AllLegsCancelledWithoutAnyFillIsCancelled) {
    // **零成交全撤 → CANCELLED**（#581 用户拍板，见 td_parent_order.h 规则 3）。
    // ADR 0067 决策 6 的字面表述没有给零成交例外，照字面会显示「部分成交后撤销」——
    // 对从未成交过的单是用户可见的失真。
    const DzOrderStatus s =
        agg(DZ_ORDER_NOT_TRADED, {leg(DZ_ORDER_CANCELLED, 2), leg(DZ_ORDER_CANCELLED, 3)});
    EXPECT_EQ(status_int(s), status_int(DZ_ORDER_CANCELLED));
}

TEST(ParentOrderAggregateTest, PartialFillAfterOneLegCancelledIsPartTradedCancelled) {
    // 票面 P1 场景「混合结局」：1 leg 全成（3 手）+ 1 leg 被撤（0 手），Σ委托量 6、Σ成交 3。
    // → `PART_TRADED_CANCELLED`，**不是** `REJECTED`（拒单只来自本地拒单路径），
    // 也不是 `ALL_TRADED`（还有 3 手没成）。
    const DzOrderStatus s =
        agg(DZ_ORDER_PART_TRADED, {leg(DZ_ORDER_ALL_TRADED, 3, 3), leg(DZ_ORDER_CANCELLED, 3, 0)});
    EXPECT_EQ(status_int(s), status_int(DZ_ORDER_PART_TRADED_CANCELLED));
    EXPECT_NE(status_int(s), status_int(DZ_ORDER_REJECTED));
    EXPECT_NE(status_int(s), status_int(DZ_ORDER_ALL_TRADED));
}

TEST(ParentOrderAggregateTest, RejectedLegDoesNotFuseIntoRejectedParent) {
    // ADR 0067 决策 6：`REJECTED` **不**作为 leg 状态融合的输出。一条 leg 被柜台拒（零成交）
    // + 一条 leg 全成 → 父单是「部分成交后撤销」，不是「已拒绝」（整笔拒单会误导用户以为
    // 一笔都没成）。
    const DzOrderStatus s =
        agg(DZ_ORDER_SUBMITTING, {leg(DZ_ORDER_REJECTED, 2, 0), leg(DZ_ORDER_ALL_TRADED, 3, 3)});
    EXPECT_NE(status_int(s), status_int(DZ_ORDER_REJECTED));
    EXPECT_EQ(status_int(s), status_int(DZ_ORDER_PART_TRADED_CANCELLED));
}

TEST(ParentOrderAggregateTest, AllLegsRejectedWithoutFillIsRejected) {
    // 全部 leg 都被**柜台/交易所**拒、零成交 → 父单 `REJECTED`（用户 2026-12-03 拍板）。
    // 整笔委托确实一笔没成，显示成「已撤销」会让用户以为有人撤过单。
    // 注意与「本地拒单」的区别：本地拒单根本不进本函数（`reject_order` 直接写父单行）。
    const DzOrderStatus s =
        agg(DZ_ORDER_SUBMITTING, {leg(DZ_ORDER_REJECTED, 2, 0), leg(DZ_ORDER_REJECTED, 3, 0)});
    EXPECT_EQ(status_int(s), status_int(DZ_ORDER_REJECTED));
}

TEST(ParentOrderAggregateTest, FullFillJudgedAgainstSumOfLegVolumeNotParentVolume) {
    // ADR 0067 决策 6 第一条硬规则：满成判据用 Σ成交 vs **Σ leg 委托量**。
    // 这里 2 个 leg 共 3 手、全部成交 → 全部成交。父单原始量假设是 5（有一个 leg 未发出），
    // 若拿父单量比会错判成「部分成交后终止」。本函数**根本看不到**父单量——这正是设计意图，
    // 用例以此钉住签名（多传父单量就得改这里）。
    const DzOrderStatus s =
        agg(DZ_ORDER_PART_TRADED, {leg(DZ_ORDER_ALL_TRADED, 1, 1), leg(DZ_ORDER_ALL_TRADED, 2, 2)});
    EXPECT_EQ(status_int(s), status_int(DZ_ORDER_ALL_TRADED));
}

TEST(ParentOrderAggregateTest, FullFillUsesGreaterOrEqualForDirtyData) {
    // `Σ成交 >= Σ委托量` 用 `>=`：单 leg 成交量已被夹取到 `[0, volume]`，但柜台脏数据
    // （`VolumeTraded > VolumeTotalOriginal`）仍需归类为「全部成交」（终态、释放冻结），
    // 不能把一笔已成完的单卡在非终态永久冻结。
    const DzOrderStatus s = agg(DZ_ORDER_PART_TRADED, {leg(DZ_ORDER_ALL_TRADED, 2, 99)});
    EXPECT_EQ(status_int(s), status_int(DZ_ORDER_ALL_TRADED));
}

// ============================================================================
// 边界：脏数据不得让 Σ 变小 / 不得凭空放大
// ============================================================================

TEST(ParentOrderAggregateTest, NegativeVolumesCountAsZero) {
    // 负委托量 / 负成交量按 0：否则 Σ 会变小，满成判据被污染。
    const DzOrderStatus s = agg(DZ_ORDER_PART_TRADED,
                                {leg(DZ_ORDER_CANCELLED, -5, -3), leg(DZ_ORDER_ALL_TRADED, 2, 2)});
    // Σ委托量 = 0 + 2 = 2；Σ成交 = 0 + 2 = 2 → 全部成交。
    EXPECT_EQ(status_int(s), status_int(DZ_ORDER_ALL_TRADED));
}

TEST(ParentOrderAggregateTest, TradedVolumeIsClampedPerLeg) {
    // 单 leg 的成交量夹取到它的委托量：leg 委托 2、报成交 99 → 记 2，不会把另一 leg 的
    // 未成交量也「补满」。
    const DzOrderStatus s =
        agg(DZ_ORDER_PART_TRADED, {leg(DZ_ORDER_ALL_TRADED, 2, 99), leg(DZ_ORDER_CANCELLED, 3, 0)});
    // Σ成交 2 < Σ委托量 5，且有成交 → 部分成交后撤销。
    EXPECT_EQ(status_int(s), status_int(DZ_ORDER_PART_TRADED_CANCELLED));
}

TEST(ParentOrderAggregateTest, UnknownLegStatusIsNotTerminal) {
    // `UNKNOWN` 不是终态（order_status.h）：读不懂的状态可能正挂在交易所，父单停在非终态
    // 是 fail-safe 方向（多冻只挡下单，提前释放冻结会超平）。
    const DzOrderStatus s =
        agg(DZ_ORDER_SUBMITTING, {leg(DZ_ORDER_UNKNOWN, 3), leg(DZ_ORDER_ALL_TRADED, 2, 2)});
    EXPECT_EQ(status_int(s), status_int(DZ_ORDER_PART_TRADED));
}

// ============================================================================
// 求和辅助（供会话层判定「还有多少腿没结束」等）
// ============================================================================

TEST(ParentOrderSumTest, SumsLegVolumeAndTradedWithClamps) {
    const Legs legs = {leg(DZ_ORDER_ALL_TRADED, 3, 3), leg(DZ_ORDER_CANCELLED, 4, 0),
                       leg(DZ_ORDER_SUBMITTING, -1, 5)};
    EXPECT_EQ(sum_leg_volume(std::span<const ParentLegState>(legs.data(), legs.size())), 7);
    EXPECT_EQ(sum_leg_volume_traded(std::span<const ParentLegState>(legs.data(), legs.size())), 3);
}

TEST(ParentOrderSumTest, EmptyLegsSumToZero) {
    EXPECT_EQ(sum_leg_volume({}), 0);
    EXPECT_EQ(sum_leg_volume_traded({}), 0);
}

// ============================================================================
// 覆盖完整性：所有终态组合都有归属
// ============================================================================

TEST(ParentOrderAggregateTest, EveryTerminalLegCombinationLandsOnATerminalParent) {
    // 穷举 (全成 / 全撤 / 混合) × 有成交/无成交，断言**父单落点一定是终态**。
    // 这条防止「全部 leg 终态但父单卡在非终态」——那种单会永久冻结可用持仓。
    const std::array<Legs, 5> cases = {{
        {leg(DZ_ORDER_ALL_TRADED, 2, 2)},
        {leg(DZ_ORDER_CANCELLED, 2)},
        {leg(DZ_ORDER_ALL_TRADED, 2, 2), leg(DZ_ORDER_CANCELLED, 3)},
        {leg(DZ_ORDER_CANCELLED, 2), leg(DZ_ORDER_CANCELLED, 3)},
        {leg(DZ_ORDER_ALL_TRADED, 2, 2), leg(DZ_ORDER_ALL_TRADED, 3, 3)},
    }};
    for (std::size_t i = 0; i < cases.size(); ++i) {
        SCOPED_TRACE(i);
        const DzOrderStatus s = agg(DZ_ORDER_PART_TRADED, cases[i]);
        EXPECT_TRUE(is_terminal_order_status(s))
            << "status=" << status_int(s) << " must be terminal";
    }
}

TEST(ParentOrderAggregateTest, NonTerminalStatusesAreTheThreeUnfinishedOnes) {
    // 反向自证：输入含未结束 leg 时**绝不**产出四个终态之一。
    const std::set<int> terminals = {DZ_ORDER_ALL_TRADED, DZ_ORDER_CANCELLED, DZ_ORDER_REJECTED,
                                     DZ_ORDER_PART_TRADED_CANCELLED};
    const std::array<Legs, 3> cases = {{
        {leg(DZ_ORDER_SUBMITTING, 2)},
        {leg(DZ_ORDER_NOT_TRADED, 2)},
        {leg(DZ_ORDER_PART_TRADED, 2, 1)},
    }};
    for (const Legs& legs : cases) {
        const DzOrderStatus s = agg(DZ_ORDER_SUBMITTING, legs);
        EXPECT_FALSE(terminals.contains(status_int(s)))
            << "in-flight legs must never yield a terminal parent status";
    }
}

}  // namespace
}  // namespace dztrader::ctp
