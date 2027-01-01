/**
 * @file td_report_filter_test.cpp
 * @brief 重放过滤器 + 父单聚合基准的判据（设计 §4.1 / #581 / ADR 0067 决策 6/9）。
 *
 * 本目标钉两件事：
 * 1. **去重基准按 leg**（ADR 0067 决策 9）：同一父单的 N 条 leg 各自比对，后到 leg 的
 *    `update_time` 早于别的 leg 时**不得**被吞。
 * 2. **父单聚合**：`seed_parent` + `add_planned_leg` 登记计划集后，逐条 `accept_leg_report`
 *    推进聚合状态；「计划中但未回报」的 leg 按提交中参与（否则 3 leg 只回 1 个且全成会提前
 *    判父单全部成交）。
 *
 * 期望值手写（不经被测实现生成）。`load` 的语义（装载行是父单聚合行 + `ext.legs` 数组 →
 * 逐 leg 重建槽，无数组时回落主 leg）也在这里钉住，避免它的行为漂移成「装载后重放全
 * kForward」或「重启后只剩主 leg」。
 */

#include <gtest/gtest.h>

#include <cstring>
#include <set>
#include <string>
#include <vector>

#include <dztrader/platform/strategy_identity.h>

#include "td/td_persist_records.h"
#include "td/td_parent_order.h"
#include "td/td_report_filter.h"

using namespace dztrader::ctp;

using Verdict = ReportFilter::Verdict;

namespace {

/// 构造一条**leg 回报行**（status / 成交量 / 撤单量 / 柜台时间 / order_ref）。
OrderRecord make_leg(int64_t order_id,
                     const char* order_ref,
                     dztrader::OrderStatus status,
                     int32_t vol_traded,
                     int32_t vol_canceled,
                     int64_t update_time,
                     int32_t volume = 10) {
    OrderRecord r{};
    r.base.order_id = order_id;
    r.base.status = status;
    r.base.volume = volume;
    r.base.volume_traded = vol_traded;
    r.volume_canceled = vol_canceled;
    r.update_time = update_time;
    r.base.date = dztrader::Date{20260901};
    std::strcpy(r.trading_day, "20260901");
    std::strcpy(r.base.account_id, "acc1");
    std::strcpy(r.order_ref, order_ref);
    return r;
}

/// 构造一个父单骨架行（`seed_parent` 用）。
OrderRecord make_parent(int64_t order_id, int32_t volume) {
    OrderRecord r{};
    r.base.order_id = order_id;
    r.base.volume = volume;
    r.base.direction = dztrader::Direction::Short;
    r.base.position_effect = dztrader::PositionEffect::Auto;
    r.base.date = dztrader::Date{20260901};
    std::strcpy(r.trading_day, "20260901");
    std::strcpy(r.base.account_id, "acc1");
    std::strcpy(r.base.instrument_id, "rb2510");
    std::strcpy(r.base.exchange_id, "SHFE");
    return r;
}

/// 辅助: 构造一个基准 TradeRecord (trading_day/exchange_id/trade_id).
TradeRecord make_trade(const char* trading_day,
                       const char* trade_id,
                       const char* exchange_id = "CFFEX") {
    TradeRecord r{};
    std::strcpy(r.trading_day, trading_day);
    std::strcpy(r.base.trade_id, trade_id);
    std::strcpy(r.base.exchange_id, exchange_id);
    std::strcpy(r.base.account_id, "acc1");
    r.base.seq = 1;
    return r;
}

/// 一个已 seed 父单 7（原始量 5）+ 两个计划 leg（000000000001 平昨 2、000000000002 平今 3）
/// 的过滤器——多条用例共用这个「3 leg 形状」的起点。
ReportFilter make_three_leg_parent() {
    ReportFilter f{"acc1"};
    f.seed_parent(make_parent(7, /*volume=*/5));
    f.add_planned_leg(
        7, ReportFilter::PlannedLeg{.order_ref = "000000000001",
                                    .position_effect = dztrader::PositionEffect::CloseYesterday,
                                    .volume = 2});
    f.add_planned_leg(
        7, ReportFilter::PlannedLeg{.order_ref = "000000000002",
                                    .position_effect = dztrader::PositionEffect::CloseToday,
                                    .volume = 3});
    return f;
}

/// `orders.ext.legs` 数组的一个元素（#583 登录日装载的输入形态）。
OrderLegRecord make_leg_ext_row(const char* order_ref,
                                const char* order_sys_id,
                                dztrader::PositionEffect effect,
                                dztrader::OrderStatus status,
                                int32_t volume,
                                int32_t volume_traded,
                                int32_t volume_canceled,
                                int64_t update_time) {
    OrderLegRecord leg{};
    std::strcpy(leg.order_ref, order_ref);
    std::strcpy(leg.external_order_id, order_sys_id);
    leg.position_effect = static_cast<int8_t>(effect);
    leg.status = static_cast<int8_t>(status);
    leg.volume = volume;
    leg.volume_traded = volume_traded;
    leg.volume_canceled = volume_canceled;
    leg.time = 34245;
    leg.insert_time = update_time - 100;
    leg.update_time = update_time;
    return leg;
}

/// 一条带 `ext.legs` 数组的多 leg 父单聚合行（装载输入）。
OrderRecord make_loaded_multi_leg_parent() {
    OrderRecord parent = make_parent(7, /*volume=*/5);
    parent.base.status = dztrader::OrderStatus::PartTraded;
    parent.base.volume_traded = 2;
    parent.base.time = dztrader::Time{34245};
    parent.update_time = 1000;
    std::strcpy(parent.order_ref, "000000000001");
    std::strcpy(parent.external_order_id, "    900001");
    parent.legs.push_back(make_leg_ext_row("000000000001", "    900001",
                                           dztrader::PositionEffect::CloseYesterday,
                                           dztrader::OrderStatus::AllTraded, 2, 2, 0, 1000));
    parent.legs.push_back(make_leg_ext_row("000000000002", "    900002",
                                           dztrader::PositionEffect::CloseToday,
                                           dztrader::OrderStatus::NotTraded, 3, 0, 0, 900));
    return parent;
}

// ============================================================================
// 去重：按 leg 比对（ADR 0067 决策 9）
// ============================================================================

TEST(ReportFilterLegDedup, IdenticalLegReportSkipped) {
    auto f = make_three_leg_parent();
    auto rec = make_leg(7, "000000000001", dztrader::OrderStatus::NotTraded, 0, 0, 1000, 2);
    EXPECT_EQ(Verdict::kForward, f.check_order(rec));  // 首报必转发
    f.accept_leg_report(rec, 1);
    EXPECT_EQ(Verdict::kSkip, f.check_order(rec));  // 同一 leg 完全相等 → 吞
}

TEST(ReportFilterLegDedup, UnreportedPlannedLegFirstReportForwards) {
    // 计划中但尚未回报的 leg：它的**首条**报告必须转发。
    // 若这里退化成拿父单聚合行去比对（聚合行字段是 N leg 的聚合结果，永远不等于单 leg），
    // 去重就完全失效；若反过来判成 kSkip，这条 leg 的成交永远丢失。
    auto f = make_three_leg_parent();
    auto rec = make_leg(7, "000000000002", dztrader::OrderStatus::NotTraded, 0, 0, 1000, 3);
    EXPECT_EQ(Verdict::kForward, f.check_order(rec));
}

TEST(ReportFilterLegDedup, LaterLegWithEarlierUpdateTimeIsNotSwallowed) {
    // **本票核心用例**（ADR 0067 决策 9）：先接受的 leg 柜台时间是 2000，后到 leg 是 1000
    // （同秒多发 / 柜台时钟粒度 / 重放顺序）。旧实现按父单 `order_id` 单槽比对会因
    // `update_time` 回退而 kSkip，吞掉这条真实回报。按 leg 比对后：另一条 leg 不在本 leg 的
    // 基准里 → kForward。
    auto f = make_three_leg_parent();
    f.accept_leg_report(
        make_leg(7, "000000000001", dztrader::OrderStatus::NotTraded, 0, 0, 2000, 2), 1);
    auto later = make_leg(7, "000000000002", dztrader::OrderStatus::NotTraded, 0, 0, 1000, 3);
    EXPECT_EQ(Verdict::kForward, f.check_order(later))
        << "a leg whose UpdateTime is earlier than another leg's must still be forwarded";
}

TEST(ReportFilterLegDedup, SameLegOutdatedUpdateTimeIsDefensivelySkipped) {
    // 过期防御只在**同一 leg 内**成立：同一 leg 的旧数据（时间回退且字段不等）仍然吞掉。
    auto f = make_three_leg_parent();
    f.accept_leg_report(
        make_leg(7, "000000000001", dztrader::OrderStatus::PartTraded, 1, 0, 2000, 2), 1);
    auto stale = make_leg(7, "000000000001", dztrader::OrderStatus::NotTraded, 0, 0, 1000, 2);
    bool warn = false;
    EXPECT_EQ(Verdict::kSkip, f.check_order(stale, &warn));
    EXPECT_TRUE(warn);
}

TEST(ReportFilterLegDedup, SameLegSameSecondStatusFlipForwards) {
    // 同秒状态翻转必须转发（对比集含 status）。
    auto f = make_three_leg_parent();
    f.accept_leg_report(
        make_leg(7, "000000000001", dztrader::OrderStatus::PartTraded, 1, 0, 1000, 2), 1);
    auto flipped = make_leg(7, "000000000001", dztrader::OrderStatus::AllTraded, 2, 0, 1000, 2);
    EXPECT_EQ(Verdict::kForward, f.check_order(flipped));
}

TEST(ReportFilterLegDedup, OrderRefIsNormalizedToCtpPaddedForm) {
    // 本地发单用 `std::to_string(order_ref_)` 得到 "1"，柜台回报回传 "000000000001"。
    // 两种格式必须落到同一个 leg 键，否则计划集形同虚设。
    ReportFilter f{"acc1"};
    f.seed_parent(make_parent(7, 5));
    f.add_planned_leg(
        7, ReportFilter::PlannedLeg{.order_ref = "1",
                                    .position_effect = dztrader::PositionEffect::CloseYesterday,
                                    .volume = 5});
    auto padded = make_leg(7, "000000000001", dztrader::OrderStatus::NotTraded, 0, 0, 1000, 5);
    EXPECT_EQ(Verdict::kForward, f.check_order(padded));
    f.accept_leg_report(padded, 1);
    // 同一 leg 的重复回报（补零格式）现在必须被吞 —— 证明两条路径认的是同一个槽。
    EXPECT_EQ(Verdict::kSkip, f.check_order(padded));
    // 而计划量仍然是 5（槽被复用，不是另建了一个）。
    f.drop_planned_leg(7, "000000000001");  // 已回报 → no-op，不得删除
    EXPECT_EQ(Verdict::kSkip, f.check_order(padded));
}

// ============================================================================
// 父单聚合：计划集 + 逐 leg 回报
// ============================================================================

TEST(ReportFilterAggregate, PlannedButUnreportedLegsKeepParentInFlight) {
    // **本票最关键的聚合用例**：3 leg 只回了第 1 个且它全成（2 手 = 它的计划量）。
    // 父单**不能**因此判「全部成交」——另外 3 手还在飞。期望 `PART_TRADED`（有成交、非终态）。
    auto f = make_three_leg_parent();
    const OrderRecord& parent = f.accept_leg_report(
        make_leg(7, "000000000001", dztrader::OrderStatus::AllTraded, 2, 0, 1000, 2), 1);
    EXPECT_EQ(static_cast<int>(parent.base.status),
              static_cast<int>(dztrader::OrderStatus::PartTraded));
    EXPECT_EQ(parent.base.volume_traded, 2);
    // 父单 `volume` 保持原始委托量 5（不是 Σ leg 量）。
    EXPECT_EQ(parent.base.volume, 5);
}

TEST(ReportFilterAggregate, AllLegsTerminalPartialFillIsPartTradedCancelled) {
    // 票面 P1「混合结局」：leg1 全成 2 手、leg2 撤单（`3 手`计划量、成交 0）。
    // Σ成交 2 < Σ leg 委托量 5，且 Σ成交 > 0 → `PART_TRADED_CANCELLED`。
    auto f = make_three_leg_parent();
    f.accept_leg_report(
        make_leg(7, "000000000001", dztrader::OrderStatus::AllTraded, 2, 0, 1000, 2), 1);
    const OrderRecord& parent = f.accept_leg_report(
        make_leg(7, "000000000002", dztrader::OrderStatus::Cancelled, 0, 3, 1100, 3), 2);
    EXPECT_EQ(static_cast<int>(parent.base.status),
              static_cast<int>(dztrader::OrderStatus::PartTradedCancelled));
    EXPECT_EQ(parent.base.volume_traded, 2);
}

TEST(ReportFilterAggregate, AllLegsFilledIsAllTraded) {
    auto f = make_three_leg_parent();
    f.accept_leg_report(
        make_leg(7, "000000000001", dztrader::OrderStatus::AllTraded, 2, 0, 1000, 2), 1);
    const OrderRecord& parent = f.accept_leg_report(
        make_leg(7, "000000000002", dztrader::OrderStatus::AllTraded, 3, 0, 1100, 3), 2);
    EXPECT_EQ(static_cast<int>(parent.base.status),
              static_cast<int>(dztrader::OrderStatus::AllTraded));
    EXPECT_EQ(parent.base.volume_traded, 5);
}

TEST(ReportFilterAggregate, DroppedPlannedLegDoesNotCountTowardsLegVolume) {
    // 发单失败的一个 leg 被 drop：它不进 Σ leg 委托量。剩余 2 个 leg 都全成 → 父单全部成交
    // （ADR 0067 决策 6 第一条硬规则：用 Σ leg 量而不是父单量，否则会错判成「部分成交后终止」）。
    ReportFilter f{"acc1"};
    f.seed_parent(make_parent(7, /*volume=*/5));
    f.add_planned_leg(
        7, ReportFilter::PlannedLeg{.order_ref = "000000000001",
                                    .position_effect = dztrader::PositionEffect::CloseYesterday,
                                    .volume = 2});
    f.add_planned_leg(
        7, ReportFilter::PlannedLeg{.order_ref = "000000000002",
                                    .position_effect = dztrader::PositionEffect::CloseToday,
                                    .volume = 3});
    f.drop_planned_leg(7, "000000000002");  // 第二个 leg 发单失败
    f.accept_leg_report(
        make_leg(7, "000000000001", dztrader::OrderStatus::AllTraded, 2, 0, 1000, 2), 1);
    const OrderRecord* parent = f.find_order(7);
    ASSERT_NE(parent, nullptr);
    EXPECT_EQ(static_cast<int>(parent->base.status),
              static_cast<int>(dztrader::OrderStatus::AllTraded));
}

TEST(ReportFilterAggregate, TerminalParentAbsorbsLateLegReport) {
    // 父单已进终态，后续 leg 回报不得把它拉回非终态（列表不能来回跳）。
    auto f = make_three_leg_parent();
    f.accept_leg_report(
        make_leg(7, "000000000001", dztrader::OrderStatus::AllTraded, 2, 0, 1000, 2), 1);
    f.accept_leg_report(
        make_leg(7, "000000000002", dztrader::OrderStatus::AllTraded, 3, 0, 1100, 3), 2);
    ASSERT_EQ(static_cast<int>(f.find_order(7)->base.status),
              static_cast<int>(dztrader::OrderStatus::AllTraded));
    // 迟到回报说某 leg 还在飞。
    const OrderRecord& parent = f.accept_leg_report(
        make_leg(7, "000000000001", dztrader::OrderStatus::Submitting, 0, 0, 1200, 2), 3);
    EXPECT_EQ(static_cast<int>(parent.base.status),
              static_cast<int>(dztrader::OrderStatus::AllTraded));
}

TEST(ReportFilterAggregate, LocalRejectWritesRejectedWithoutLegFusion) {
    // 本地拒单（无 leg）直接写 `REJECTED`，不经过聚合函数（ADR 0067 决策 6）。
    ReportFilter f{"acc1"};
    OrderRecord rejected = make_parent(7, 5);
    rejected.base.status = dztrader::OrderStatus::Rejected;
    std::strcpy(rejected.base.remark, "风控拒绝: 手数超限");
    const OrderRecord& row = f.accept_local_reject(rejected, 1);
    EXPECT_EQ(static_cast<int>(row.base.status), static_cast<int>(dztrader::OrderStatus::Rejected));
    EXPECT_EQ(row.volume_canceled, 5);  // 全量未成交
    EXPECT_EQ(static_cast<int>(f.find_order(7)->base.status),
              static_cast<int>(dztrader::OrderStatus::Rejected));
}

TEST(ReportFilterAggregate, UntrackedLegReportCreatesSingleLegSlot) {
    // 没有任何计划集的回报（外部单 / 重启后动态补上的 leg）：动态建单 leg 槽，仍参与聚合。
    ReportFilter f{"acc1"};
    const OrderRecord& parent = f.accept_leg_report(
        make_leg(9, "000000000077", dztrader::OrderStatus::AllTraded, 1, 0, 1000, 1), 1);
    EXPECT_EQ(parent.base.order_id, 9);
    EXPECT_EQ(parent.base.volume, 1);  // 槽的计划量取回报量
    EXPECT_EQ(static_cast<int>(parent.base.status),
              static_cast<int>(dztrader::OrderStatus::AllTraded));
}

TEST(ReportFilterAggregate, EmptyOrderRefReportsShareSingleParentSlot) {
    // 空 order_ref 的回报没有 leg 身份（退化为父单粒度 `p:<order_id>`）：同一父单的多条空 ref
    // 回报必须复用同一个槽并登记去重键，否则每条都 push 新槽——父单聚合重复累计、去重永远
    // 查不到基准。
    ReportFilter f{"acc1"};
    const OrderRecord first = make_leg(7, /*order_ref=*/"", dztrader::OrderStatus::PartTraded,
                                       /*vol_traded=*/1, /*vol_canceled=*/0,
                                       /*update_time=*/1000, /*volume=*/5);
    const OrderRecord second = make_leg(7, /*order_ref=*/"", dztrader::OrderStatus::AllTraded,
                                        /*vol_traded=*/5, /*vol_canceled=*/0,
                                        /*update_time=*/1100, /*volume=*/5);

    // 首条之前不在基准 → 转发；接受后命中 `p:<order_id>` 基准 → 吞。
    EXPECT_EQ(Verdict::kForward, f.check_order(first));
    const OrderRecord& after_first = f.accept_leg_report(first, /*seq=*/1);
    EXPECT_EQ(static_cast<int>(after_first.base.status),
              static_cast<int>(dztrader::OrderStatus::PartTraded));
    EXPECT_EQ(after_first.base.volume_traded, 1);
    ASSERT_NE(f.find_order(7), nullptr);
    ASSERT_EQ(f.find_order(7)->legs.size(), 1u) << "one empty-ref slot per parent";
    EXPECT_EQ(Verdict::kSkip, f.check_order(first));

    // 字段不同的新记录 → 转发；接受后复用同一槽，父单成交量为最新 leg 值（5，不是 1+5）。
    EXPECT_EQ(Verdict::kForward, f.check_order(second));
    const OrderRecord& after_second = f.accept_leg_report(second, /*seq=*/2);
    EXPECT_EQ(static_cast<int>(after_second.base.status),
              static_cast<int>(dztrader::OrderStatus::AllTraded));
    EXPECT_EQ(after_second.base.volume_traded, 5);
    ASSERT_NE(f.find_order(7), nullptr);
    EXPECT_EQ(f.find_order(7)->legs.size(), 1u) << "a second empty-ref report must reuse the slot";
    EXPECT_EQ(Verdict::kSkip, f.check_order(second));

    // 同槽的 update_time 回退防御仍生效（字段不等且时间更早 → kSkip + outdated_warn）。
    const OrderRecord stale = make_leg(7, /*order_ref=*/"", dztrader::OrderStatus::PartTraded,
                                       /*vol_traded=*/1, /*vol_canceled=*/0,
                                       /*update_time=*/900, /*volume=*/5);
    bool outdated_warn = false;
    EXPECT_EQ(Verdict::kSkip, f.check_order(stale, &outdated_warn));
    EXPECT_TRUE(outdated_warn);
}

// ============================================================================
// 活动委托：按 leg 返回（冻结与撤单建在 leg 上）
// ============================================================================

TEST(ReportFilterActiveOrders, ReturnsLegRowsNotParentRows) {
    // 3 leg 的父单里有 2 个非终态 leg → 活动表必须有 **2 条**（每条 leg 一条），
    // 不是 1 条父单行。父单行的 `order_ref` 只是主 leg 的，用它重建会丢掉 N-1 个 leg
    // 的冻结与撤单坐标（ADR 0067 决策 3/4）。
    auto f = make_three_leg_parent();
    f.accept_leg_report(
        make_leg(7, "000000000001", dztrader::OrderStatus::AllTraded, 2, 0, 1000, 2), 1);
    f.accept_leg_report(
        make_leg(7, "000000000002", dztrader::OrderStatus::NotTraded, 0, 0, 1100, 3), 2);
    auto active = f.active_orders(20260901);
    ASSERT_EQ(active.size(), 1u) << "only the not-traded leg is still active";
    EXPECT_STREQ(active[0].order_ref, "000000000002");
}

TEST(ReportFilterActiveOrders, IncludesPlannedButUnreportedLegsWithSubmittingStatus) {
    // 计划中但尚未回报的 leg 也占着柜台报单流控与持仓冻结，必须在活动表里（状态提交中）。
    auto f = make_three_leg_parent();
    auto active = f.active_orders(20260901);
    ASSERT_EQ(active.size(), 2u);
    std::set<std::string> refs;
    for (const auto& o : active) {
        refs.insert(o.order_ref);
        EXPECT_EQ(static_cast<int>(o.base.status),
                  static_cast<int>(dztrader::OrderStatus::Submitting));
    }
    EXPECT_EQ(refs, (std::set<std::string>{"000000000001", "000000000002"}));
}

TEST(ReportFilterActiveOrders, ExcludesTerminalLegsAndOtherDays) {
    ReportFilter f{"acc1"};
    f.seed_parent(make_parent(7, 5));
    f.add_planned_leg(7,
                      ReportFilter::PlannedLeg{.order_ref = "000000000001",
                                               .position_effect = dztrader::PositionEffect::Close,
                                               .volume = 5});
    f.accept_leg_report(
        make_leg(7, "000000000001", dztrader::OrderStatus::AllTraded, 5, 0, 1000, 5), 1);
    EXPECT_TRUE(f.active_orders(20260901).empty());
    EXPECT_TRUE(f.active_orders(20260902).empty());
}

// ============================================================================
// find_order / 均价派生列
// ============================================================================

TEST(ReportFilterFindOrder, ReturnsParentAggregateNotLeg) {
    auto f = make_three_leg_parent();
    f.accept_leg_report(
        make_leg(7, "000000000001", dztrader::OrderStatus::AllTraded, 2, 0, 1000, 2), 1);
    const OrderRecord* parent = f.find_order(7);
    ASSERT_NE(parent, nullptr);
    // 父单语义：原始委托量 + Σ leg 成交 + 聚合状态。
    EXPECT_EQ(parent->base.volume, 5);
    EXPECT_EQ(parent->base.volume_traded, 2);
    EXPECT_EQ(static_cast<int>(parent->base.status),
              static_cast<int>(dztrader::OrderStatus::PartTraded));
    // 父单 `position_effect` 保留 AUTO（策略可见面，ADR 0069 Consequences）。
    EXPECT_EQ(static_cast<int>(parent->base.position_effect),
              static_cast<int>(dztrader::PositionEffect::Auto));
}

TEST(ReportFilterFindOrder, MissingParentReturnsNull) {
    ReportFilter f{"acc1"};
    EXPECT_EQ(nullptr, f.find_order(1));
    EXPECT_FALSE(f.has_parent(1));
    f.seed_parent(make_parent(1, 5));
    EXPECT_TRUE(f.has_parent(1));
    EXPECT_EQ(nullptr, f.find_order(2));
}

TEST(ReportFilterFindOrder, AvgRefreshKeepsDedupBaseline) {
    // 刷新行只换均价 + seq：对比集 {update_time, volume_traded, volume_canceled, status} 不变，
    // 重放同一业务记录仍 kSkip（去重基准没被均价刷新破坏）。
    auto f = make_three_leg_parent();
    auto rec = make_leg(7, "000000000001", dztrader::OrderStatus::PartTraded, 1, 0, 1000, 2);
    f.accept_leg_report(rec, 1);
    const OrderRecord* refreshed = f.update_parent_avg(7, /*avg_price=*/3901.5, /*seq=*/77);
    ASSERT_NE(refreshed, nullptr);
    EXPECT_DOUBLE_EQ(refreshed->base.avg_price, 3901.5);
    EXPECT_EQ(refreshed->base.seq, 77u);
    EXPECT_EQ(Verdict::kSkip, f.check_order(rec));
}

TEST(ReportFilterFindOrder, UpdateAvgOnMissingParentReturnsNull) {
    ReportFilter f{"acc1"};
    EXPECT_EQ(nullptr, f.update_parent_avg(999, 1.0, 1));
}

// ============================================================================
// find_latest_order / find_latest_trade
// ============================================================================

TEST(ReportFilterLatest, EmptyBaselineReturnsNull) {
    ReportFilter f{"acc1"};
    EXPECT_EQ(nullptr, f.find_latest_order());
    EXPECT_EQ(nullptr, f.find_latest_trade());
}

TEST(ReportFilterLatest, LatestOrderKeepsMaxSeqIncludingAvgRefreshFrames) {
    // 「最后一条重推」用 **seq 最大**的那条（契约 td-data-sync §2 的 seq 前缀不变量：
    // 消费端要对齐 `last_applied`，必须在委托帧与成交帧之间挑 seq 大的推）。
    // 均价刷新帧带新 seq 但柜台时间不变——它**必须**能被当作最新（否则重推会漏掉
    // 「只换了派生列」的那一行，消费端 seq 落后）。
    auto f = make_three_leg_parent();
    f.accept_leg_report(
        make_leg(7, "000000000001", dztrader::OrderStatus::NotTraded, 0, 0, 2000, 2), 200);
    EXPECT_EQ(f.find_latest_order()->seq, 200u);
    (void)f.update_parent_avg(7, 3900.0, /*seq=*/201);
    ASSERT_NE(nullptr, f.find_latest_order());
    EXPECT_EQ(f.find_latest_order()->seq, 201u) << "an avg-refresh frame carries the newest seq";
    // 后续 leg 回报带来更大的 seq → 取代。
    f.accept_leg_report(
        make_leg(7, "000000000002", dztrader::OrderStatus::NotTraded, 0, 0, 1000, 3), 202);
    EXPECT_EQ(f.find_latest_order()->seq, 202u);
}

TEST(ReportFilterLatest, LowerSeqWriteDoesNotReplaceLatestFrame) {
    // 低 seq 后写不覆盖最新帧：先写入 seq=200，再以更低 seq 做 leg 回报 / 均价刷新，
    // 最新帧仍保留 seq=200 的内容；父单聚合行本身按对应操作更新。
    auto f = make_three_leg_parent();
    f.accept_leg_report(
        make_leg(7, "000000000001", dztrader::OrderStatus::NotTraded, 0, 0, 2000, 2), 200);
    ASSERT_NE(nullptr, f.find_latest_order());
    EXPECT_EQ(f.find_latest_order()->seq, 200u);
    EXPECT_EQ(f.find_latest_order()->volume_traded, 0);

    // 更低 seq 的 leg 回报：父单行更新（leg2 成交 3 手），最新帧不被覆盖。
    f.accept_leg_report(
        make_leg(7, "000000000002", dztrader::OrderStatus::AllTraded, 3, 0, 2100, 3), 150);
    const OrderRecord* parent = f.find_order(7);
    ASSERT_NE(nullptr, parent);
    EXPECT_EQ(parent->base.seq, 150u) << "the parent row itself is updated by the write";
    EXPECT_EQ(parent->base.volume_traded, 3);
    ASSERT_NE(nullptr, f.find_latest_order());
    EXPECT_EQ(f.find_latest_order()->seq, 200u)
        << "a lower-seq leg report must not replace the latest frame";
    EXPECT_EQ(f.find_latest_order()->volume_traded, 0);

    // 更低 seq 的均价刷新：行内均价/seq 更新，最新帧仍不回退。
    const OrderRecord* refreshed = f.update_parent_avg(7, 3901.5, 120);
    ASSERT_NE(nullptr, refreshed);
    EXPECT_DOUBLE_EQ(refreshed->base.avg_price, 3901.5);
    EXPECT_EQ(refreshed->base.seq, 120u);
    ASSERT_NE(nullptr, f.find_latest_order());
    EXPECT_EQ(f.find_latest_order()->seq, 200u)
        << "a lower-seq avg refresh must not replace the latest frame";

    // 传 0 占位的均价刷新同样受单调规则保护，不会把最新帧拉回 0。
    const OrderRecord* zero_refreshed = f.update_parent_avg(7, 3902.5, 0);
    ASSERT_NE(nullptr, zero_refreshed);
    EXPECT_DOUBLE_EQ(zero_refreshed->base.avg_price, 3902.5);
    EXPECT_EQ(zero_refreshed->base.seq, 0u);
    ASSERT_NE(nullptr, f.find_latest_order());
    EXPECT_EQ(f.find_latest_order()->seq, 200u)
        << "a seq=0 placeholder refresh must not pull the latest frame back to zero";
}

TEST(ReportFilterLatest, SameSeqLaterWriteOverridesLatestFrame) {
    // 同 seq 后写覆盖：两条不同父单同 seq 写入时，后写帧（order_id / 内容）覆盖前者；
    // 同一父单同 seq 的均价刷新同样让后写帧内容覆盖。
    ReportFilter f{"acc1"};
    f.seed_parent(make_parent(7, 2));
    f.add_planned_leg(7, ReportFilter::PlannedLeg{.order_ref = "000000000001",
                                                  .position_effect = dztrader::PositionEffect::Open,
                                                  .volume = 2});
    f.seed_parent(make_parent(8, 4));
    f.add_planned_leg(8, ReportFilter::PlannedLeg{.order_ref = "000000000002",
                                                  .position_effect = dztrader::PositionEffect::Open,
                                                  .volume = 4});

    f.accept_leg_report(
        make_leg(7, "000000000001", dztrader::OrderStatus::NotTraded, 0, 0, 1000, 2), 50);
    ASSERT_NE(nullptr, f.find_latest_order());
    EXPECT_EQ(f.find_latest_order()->order_id, 7);
    EXPECT_EQ(f.find_latest_order()->seq, 50u);

    f.accept_leg_report(
        make_leg(8, "000000000002", dztrader::OrderStatus::NotTraded, 0, 0, 1100, 4), 50);
    ASSERT_NE(nullptr, f.find_latest_order());
    EXPECT_EQ(f.find_latest_order()->seq, 50u);
    EXPECT_EQ(f.find_latest_order()->order_id, 8)
        << "a later write at the same seq replaces the latest frame";

    const OrderRecord* refreshed = f.update_parent_avg(8, 4123.5, 50);
    ASSERT_NE(nullptr, refreshed);
    ASSERT_NE(nullptr, f.find_latest_order());
    EXPECT_EQ(f.find_latest_order()->seq, 50u);
    EXPECT_EQ(f.find_latest_order()->order_id, 8);
    EXPECT_DOUBLE_EQ(f.find_latest_order()->avg_price, 4123.5)
        << "same-parent same-seq write replaces the frame with the newer content";
}

TEST(ReportFilterLatest, WritebackParentSeqRestoresRealSeqOnRowAndLatestFrame) {
    // 生产路径以 seq=0 占位接受父单：flush 分配真实 seq 后回写，父单行与最新帧都拿到真实 seq。
    auto f = make_three_leg_parent();
    f.accept_leg_report(
        make_leg(7, "000000000001", dztrader::OrderStatus::NotTraded, 0, 0, 2000, 2), 0);
    ASSERT_NE(nullptr, f.find_order(7));
    EXPECT_EQ(f.find_order(7)->base.seq, 0u);
    ASSERT_NE(nullptr, f.find_latest_order());
    EXPECT_EQ(f.find_latest_order()->seq, 0u);

    f.writeback_parent_seq(7, 321);
    EXPECT_EQ(f.find_order(7)->base.seq, 321u);
    ASSERT_NE(nullptr, f.find_latest_order());
    EXPECT_EQ(f.find_latest_order()->seq, 321u);
    EXPECT_EQ(f.find_latest_order()->order_id, 7);
}

TEST(ReportFilterLatest, WritebackParentSeqUnknownParentIsNoop) {
    ReportFilter f{"acc1"};
    f.writeback_parent_seq(999, 77);
    EXPECT_EQ(nullptr, f.find_order(999));
    EXPECT_EQ(nullptr, f.find_latest_order());

    // 已有最新帧时回写不存在的父单也不得改写它。
    f.accept_leg_report(
        make_leg(7, "000000000001", dztrader::OrderStatus::NotTraded, 0, 0, 1000, 2), 42);
    f.writeback_parent_seq(999, 100);
    EXPECT_EQ(nullptr, f.find_order(999));
    ASSERT_NE(nullptr, f.find_latest_order());
    EXPECT_EQ(f.find_latest_order()->seq, 42u);
    EXPECT_EQ(f.find_latest_order()->order_id, 7);
}

TEST(ReportFilterLatest, WritebackParentSeqLowerThanLatestIsMonotonic) {
    // 回写更低 seq：父单行本身写回该 seq，但最新帧仍受单调规则保护，不被拉回。
    auto f = make_three_leg_parent();
    f.accept_leg_report(
        make_leg(7, "000000000001", dztrader::OrderStatus::NotTraded, 0, 0, 2000, 2), 0);
    f.accept_leg_report(
        make_leg(7, "000000000002", dztrader::OrderStatus::NotTraded, 0, 0, 2100, 3), 500);
    ASSERT_NE(nullptr, f.find_order(7));
    EXPECT_EQ(f.find_order(7)->base.seq, 500u);
    ASSERT_NE(nullptr, f.find_latest_order());
    EXPECT_EQ(f.find_latest_order()->seq, 500u);

    f.writeback_parent_seq(7, 120);
    EXPECT_EQ(f.find_order(7)->base.seq, 120u);
    ASSERT_NE(nullptr, f.find_latest_order());
    EXPECT_EQ(f.find_latest_order()->seq, 500u)
        << "writeback is subject to the same monotonic rule as other writes";
}

TEST(ReportFilterLatest, LatestTradeReturnsLastAccepted) {
    auto f = ReportFilter::load({}, {});
    f.accept_trade(make_trade("20260901", "T001"));
    f.accept_trade(make_trade("20260901", "T002"));
    ASSERT_NE(nullptr, f.find_latest_trade());
    EXPECT_STREQ("T002", f.find_latest_trade()->trade_id);
}

// ============================================================================
// 成交去重（本票未改动，保留既有判据）
// ============================================================================

TEST(ReportFilterTrade, SameTradeKeySkipped) {
    auto f = ReportFilter::load({}, {});
    auto rec = make_trade("20260901", "T001");
    EXPECT_EQ(Verdict::kForward, f.check_trade(rec));
    f.accept_trade(rec);
    EXPECT_EQ(Verdict::kSkip, f.check_trade(rec));
}

TEST(ReportFilterTrade, CrossDayAndCrossExchangeSameTradeIdForward) {
    auto f = ReportFilter::load({}, {});
    f.accept_trade(make_trade("20260901", "T001", "SHFE"));
    EXPECT_EQ(Verdict::kForward, f.check_trade(make_trade("20260902", "T001", "SHFE")));
    EXPECT_EQ(Verdict::kForward, f.check_trade(make_trade("20260901", "T001", "CFFEX")));
    EXPECT_EQ(Verdict::kSkip, f.check_trade(make_trade("20260901", "T001", "SHFE")));
}

// ============================================================================
// load：装载行是父单聚合行 → 按 ext.legs 数组逐 leg 重建槽（#583）
// ============================================================================

TEST(ReportFilterLoad, ReplayingLoadedRowIsSkipped) {
    auto row = make_leg(1, "000000000001", dztrader::OrderStatus::AllTraded, 5, 0, 2000, 5);
    auto f = ReportFilter::load({row}, {make_trade("20260901", "T001")});
    EXPECT_EQ(Verdict::kSkip, f.check_order(row));
    EXPECT_EQ(Verdict::kSkip, f.check_trade(make_trade("20260901", "T001")));
    EXPECT_NE(nullptr, f.find_order(1));
}

TEST(ReportFilterLoad, RebuildsEveryLegSlotFromLegArray) {
    // 重启后只重建主 leg 的旧实现会让第 2 个 leg 的槽在装载后为空 —— 冻结重建少种一条、
    // 撤单候选也少一条（#583）。这条钉「数组里的每条 leg 都变成槽」。
    auto f = ReportFilter::load({make_loaded_multi_leg_parent()}, {});

    // 父单聚合行原样保留（装载不重新融合：已落库的聚合状态就是基准）。
    const OrderRecord* parent = f.find_order(7);
    ASSERT_NE(parent, nullptr);
    EXPECT_EQ(static_cast<int>(parent->base.status),
              static_cast<int>(dztrader::OrderStatus::PartTraded));
    EXPECT_EQ(parent->base.volume, 5) << "the parent row keeps the original order volume";

    // 冻结重建（apply_position_query 的输入）：按 leg 逐条，已终态的 leg 不出现。
    const auto active = f.active_orders(20260901);
    ASSERT_EQ(active.size(), 1u) << "the terminal leg must be excluded, the live leg kept";
    EXPECT_STREQ(active[0].order_ref, "000000000002");
    EXPECT_EQ(static_cast<int>(active[0].leg_effect()),
              static_cast<int>(dztrader::PositionEffect::CloseToday));
    EXPECT_EQ(active[0].base.volume, 3);

    // 撤单候选（cancel_order 的输入）：只剩未终态 leg。
    const auto refs = f.active_leg_refs(7);
    ASSERT_TRUE(refs.has_value());
    ASSERT_EQ(refs->size(), 1u);
    EXPECT_EQ((*refs)[0], "000000000002");

    // 重放同一批 leg 回报 → 全 kSkip（基准含**每 leg** 的 update_time / 成交量 / 状态）。
    EXPECT_EQ(Verdict::kSkip,
              f.check_order(
                  make_leg(7, "000000000001", dztrader::OrderStatus::AllTraded, 2, 0, 1000, 2)));
    EXPECT_EQ(
        Verdict::kSkip,
        f.check_order(make_leg(7, "000000000002", dztrader::OrderStatus::NotTraded, 0, 0, 900, 3)));
}

TEST(ReportFilterLoad, LegacyRowWithoutLegArrayStillRestoresPrimaryLeg) {
    // 老版本写端的行（没有 legs 数组）：回落单值键，行为与 #553 一致。
    auto row = make_leg(1, "000000000001", dztrader::OrderStatus::AllTraded, 5, 0, 2000, 5);
    auto f = ReportFilter::load({row}, {});
    const auto refs = f.active_leg_refs(1);
    ASSERT_TRUE(refs.has_value());
    EXPECT_TRUE(refs->empty()) << "the only leg is terminal";
    EXPECT_EQ(Verdict::kSkip, f.check_order(row));
}

TEST(ReportFilterLoad, AddsPrimaryLegSlotWhenLegArrayOmitsIt) {
    // 数组缺主 leg（写端损坏 / 混版残留）：单值 `order_ref` 必须补出一个槽，
    // 否则主 leg 的重放回报走「新 leg」路径、聚合少算一条。
    OrderRecord parent = make_loaded_multi_leg_parent();
    parent.legs.erase(parent.legs.begin());  // 只剩第 2 条 leg
    auto f = ReportFilter::load({parent}, {});
    const auto refs = f.active_leg_refs(7);
    ASSERT_TRUE(refs.has_value());
    const std::set<std::string> active(refs->begin(), refs->end());
    EXPECT_EQ(active, (std::set<std::string>{"000000000001", "000000000002"}))
        << "the single-value primary leg must be patched back into the slot set";
    EXPECT_EQ(f.known_leg_refs(7).size(), 2u);
}

TEST(ReportFilterKnownLegRefs, IncludesTerminalLegsAndEmptyForUnknownParent) {
    auto f = ReportFilter::load({make_loaded_multi_leg_parent()}, {});
    const std::vector<std::string> known = f.known_leg_refs(7);
    EXPECT_EQ(known, (std::vector<std::string>{"000000000001", "000000000002"}))
        << "terminal legs are still known: cancel must tell 'skip' from 'missing'";
    EXPECT_TRUE(f.known_leg_refs(999).empty());
}

TEST(ReportFilterSeedParent, KeepsLegDetailArrayWhenSeededAgain) {
    // 重连重发同一父单：seed 只覆盖骨架，leg 明细数组必须保留 —— 否则 seed 与下一次聚合
    // 刷新之间若落一次库，`orders.ext.legs` 被写空、重启后 N-1 个 leg 坐标丢失。
    auto f = ReportFilter::load({make_loaded_multi_leg_parent()}, {});
    ASSERT_NE(f.find_order(7), nullptr);
    ASSERT_EQ(f.find_order(7)->legs.size(), 2u);
    f.seed_parent(make_parent(7, /*volume=*/5));
    EXPECT_EQ(f.find_order(7)->legs.size(), 2u);
    const auto refs = f.active_leg_refs(7);
    ASSERT_TRUE(refs.has_value());
    EXPECT_EQ(refs->size(), 1u) << "slots survive too (leg1 terminal, leg2 live)";
}

TEST(ReportFilterSeedParent, ReseedPreservesDerivedFacts) {
    // 已回报父单重复 seed（重连重发）：骨架按新 seed 更新，但聚合列、主 leg 定位、错误与
    // 时间/备注等派生事实必须原样保留 —— 整行覆盖会把聚合进度与落库所需的派生字段清掉。
    ReportFilter f{"acc1"};
    f.seed_parent(make_parent(7, /*volume=*/5));
    f.add_planned_leg(
        7, ReportFilter::PlannedLeg{.order_ref = "000000000001",
                                    .position_effect = dztrader::PositionEffect::CloseYesterday,
                                    .volume = 5});

    OrderRecord leg =
        make_leg(7, "000000000001", dztrader::OrderStatus::PartTraded, /*vol_traded=*/2,
                 /*vol_canceled=*/1, /*update_time=*/1100, /*volume=*/5);
    leg.insert_time = 900;
    leg.base.time = dztrader::Time{34245};
    std::strcpy(leg.base.remark, "partial fill");
    std::strcpy(leg.external_order_id, "    900001");
    leg.front_id = 3;
    leg.session_id = 4;
    leg.leg_position_effect = static_cast<int8_t>(dztrader::PositionEffect::CloseYesterday);
    leg.error_id = 42;
    std::strcpy(leg.error_msg, "counter reject");
    f.accept_leg_report(leg, /*seq=*/321);
    f.set_parent_avg(7, /*avg_price=*/3901.5);
    f.writeback_parent_seq(7, /*seq=*/456);

    const OrderRecord* before_ptr = f.find_order(7);
    ASSERT_NE(before_ptr, nullptr);
    const OrderRecord before = *before_ptr;
    // 构造自检：派生事实确实由回报/聚合写入了父单行（避免「两边都是零值」的恒真比较）。
    ASSERT_EQ(static_cast<int>(before.base.status),
              static_cast<int>(dztrader::OrderStatus::PartTraded));
    ASSERT_EQ(before.base.volume_traded, 2);
    ASSERT_DOUBLE_EQ(before.base.avg_price, 3901.5);
    ASSERT_EQ(before.base.seq, 456u);
    ASSERT_EQ(before.update_time, 1100);
    ASSERT_EQ(before.insert_time, 900);
    ASSERT_EQ(before.volume_canceled, 1);
    ASSERT_STREQ(before.order_ref, "000000000001");
    ASSERT_STREQ(before.external_order_id, "    900001");
    ASSERT_EQ(before.front_id, 3);
    ASSERT_EQ(before.session_id, 4);
    ASSERT_EQ(static_cast<int>(before.leg_position_effect),
              static_cast<int>(dztrader::PositionEffect::CloseYesterday));
    ASSERT_EQ(before.error_id, 42);
    ASSERT_STREQ(before.error_msg, "counter reject");
    ASSERT_EQ(before.base.time, dztrader::Time{34245});
    ASSERT_STREQ(before.base.remark, "partial fill");
    ASSERT_EQ(before.legs.size(), 1u);

    // 用新骨架重复 seed：改 price 以证明骨架字段确实被新 seed 更新。
    OrderRecord reseed = make_parent(7, /*volume=*/5);
    reseed.base.price = 3600.0;
    f.seed_parent(reseed);

    const OrderRecord* after = f.find_order(7);
    ASSERT_NE(after, nullptr);
    EXPECT_DOUBLE_EQ(after->base.price, 3600.0)
        << "skeleton fields must still come from the new seed";
    // 聚合派生列。
    EXPECT_EQ(static_cast<int>(after->base.status), static_cast<int>(before.base.status));
    EXPECT_EQ(after->base.volume_traded, before.base.volume_traded);
    EXPECT_DOUBLE_EQ(after->base.avg_price, before.base.avg_price);
    EXPECT_EQ(after->base.seq, before.base.seq);
    EXPECT_EQ(after->update_time, before.update_time);
    EXPECT_EQ(after->insert_time, before.insert_time);
    EXPECT_EQ(after->volume_canceled, before.volume_canceled);
    EXPECT_EQ(after->legs.size(), before.legs.size());
    // 回报 / 定位 / 错误派生字段。
    EXPECT_STREQ(after->order_ref, before.order_ref);
    EXPECT_STREQ(after->external_order_id, before.external_order_id);
    EXPECT_EQ(after->front_id, before.front_id);
    EXPECT_EQ(after->session_id, before.session_id);
    EXPECT_EQ(after->leg_position_effect, before.leg_position_effect);
    EXPECT_EQ(after->error_id, before.error_id);
    EXPECT_STREQ(after->error_msg, before.error_msg);
    EXPECT_EQ(after->base.time, before.base.time);
    EXPECT_STREQ(after->base.remark, before.base.remark);
}

TEST(ReportFilterSeedParent, ReseedPreservesLocalRejectWithoutLegSlots) {
    // 已存在但还没有 leg 槽的父单（本地拒单）：重复 seed 也不得把 status/error/remark 等
    // 派生事实冲掉（旧实现按 legs.empty() 回落新 seed 的 status）。
    ReportFilter f{"acc1"};
    OrderRecord rejected = make_parent(8, /*volume=*/5);
    rejected.base.status = dztrader::OrderStatus::Rejected;
    rejected.volume_canceled = 5;
    rejected.error_id = 77;
    std::strcpy(rejected.error_msg, "risk reject");
    std::strcpy(rejected.base.remark, "风控拒绝");
    f.accept_local_reject(rejected, /*seq=*/1);

    OrderRecord reseed = make_parent(8, /*volume=*/5);
    reseed.base.price = 3555.0;
    f.seed_parent(reseed);

    const OrderRecord* row = f.find_order(8);
    ASSERT_NE(row, nullptr);
    EXPECT_EQ(static_cast<int>(row->base.status),
              static_cast<int>(dztrader::OrderStatus::Rejected));
    EXPECT_EQ(row->base.volume_traded, 0);
    EXPECT_EQ(row->volume_canceled, 5);
    EXPECT_EQ(row->error_id, 77);
    EXPECT_STREQ(row->error_msg, "risk reject");
    EXPECT_STREQ(row->base.remark, "风控拒绝");
    EXPECT_DOUBLE_EQ(row->base.price, 3555.0);
}

TEST(ReportFilterLocalReject, KeepsLegDetailArrayForReplayIdentification) {
    // 极端情形：已发 leg 又收到本地拒单。父单行按终态覆盖，但 leg 明细数组必须留下 ——
    // 重启后 CTP 重放这些 leg 仍要靠它识别成本地单，否则每轮重启多出 N-1 行假外部单。
    auto f = ReportFilter::load({make_loaded_multi_leg_parent()}, {});
    ASSERT_NE(f.find_order(7), nullptr);
    ASSERT_EQ(f.find_order(7)->legs.size(), 2u);
    OrderRecord reject =
        make_leg(7, /*order_ref=*/"", dztrader::OrderStatus::Rejected, 0, 0, 1100, 5);
    f.accept_local_reject(reject, /*seq=*/5);
    EXPECT_EQ(f.find_order(7)->legs.size(), 2u);
}

TEST(ReportFilterActiveLegRefs, UnknownParentReturnsNullopt) {
    // 「父单不存在」与「父单全部 leg 已终态」必须可区分（前者调用方回退到定位上下文全集，
    // 后者是正常的无可撤）。
    ReportFilter f{"acc1"};
    EXPECT_FALSE(f.active_leg_refs(1).has_value());
}

TEST(ReportFilterActiveLegRefs, ParentWithoutLegsReturnsEmptyVector) {
    ReportFilter f{"acc1"};
    f.seed_parent(make_parent(9, /*volume=*/5));
    const auto refs = f.active_leg_refs(9);
    ASSERT_TRUE(refs.has_value());
    EXPECT_TRUE(refs->empty());
}

TEST(ReportFilterActiveLegRefs, AllTerminalLegsReturnsEmptyVector) {
    auto f = ReportFilter::load({make_loaded_multi_leg_parent()}, {});
    auto rec1 = make_leg(7, "000000000002", dztrader::OrderStatus::AllTraded, 3, 0, 1500, 3);
    f.accept_leg_report(rec1, /*seq=*/1);
    const auto refs = f.active_leg_refs(7);
    ASSERT_TRUE(refs.has_value());
    EXPECT_TRUE(refs->empty()) << "all legs are terminal → nothing to cancel";
}

// ============================================================================
// parents_in_batch_cancel_scope：批量撤单的范围来源（#586 / 合规 5.5.2）
//
// 与 `active_leg_refs` 的分工：后者是「某个父单还有哪些 leg 可撤」，前者是「哪些父单还有
// 东西可撤」。批量撤单的范围按条件而非勾选，需要的是后者；两者的终态判据必须同源
// （`leg_slot_terminal`），否则会出现「批量撤单认为可撤、单笔撤单认为已终态」的错位。
// ============================================================================

TEST(ReportFilterBatchScope, IncludesTerminalParentsSoTheyCanBeCountedAsSkipped) {
    // **终态父单必须留在范围里**（#586 审查收敛）：它们要被计入「已跳过 m 笔」——
    // 留证物要求的正是「已受理 n 笔 / 已跳过 m 笔」这对数字。若在这里按终态筛掉，
    // `skipped` 永远是 0，用户看不出「有多少笔已经结束了」。
    //
    // 终态判定归调用方（`cancel_parent_legs` 返回 candidates==0）。
    // 父单 7：一条终态 + 一条未终态；父单 9：唯一 leg 全成。
    auto f = ReportFilter::load({make_loaded_multi_leg_parent()}, {});
    auto terminal_parent =
        make_leg(9, "000000000009", dztrader::OrderStatus::AllTraded, 10, 0, 2000, 10);
    f.accept_leg_report(terminal_parent, /*seq=*/1);

    const auto ids =
        f.parents_in_batch_cancel_scope(/*trading_day=*/20260901, /*instrument_id=*/"");
    ASSERT_EQ(ids.size(), 2u) << "a fully terminal parent is a candidate for 'skipped'";
    EXPECT_EQ(ids[0], 7);
    EXPECT_EQ(ids[1], 9);
}

TEST(ReportFilterBatchScope, IncludesParentsRegardlessOfLegState) {
    // 范围过滤只有两条（交易日 / 合约），**不含终态、也不按来源**：终态父单要留给调用方
    // 归类成 `skipped`（见上一个用例）；外部单要不要撤由它的定位上下文决定（#788），本层
    // 不做能力判定。因此这里钉的是「leg 状态与来源完全不参与筛选」——
    // 一个纯终态父单与一个活跃父单同时出现。
    //
    // 「PartTraded 的 leg 可撤」这条 AC 不在本层：它由 `active_leg_refs` 的终态判据 +
    // 会话级 `td_cancel_order_test.BatchCancelCoversPartiallyTraded…` 的端到端断言覆盖。
    auto f = ReportFilter::load({}, {});
    for (int64_t id : {int64_t{11}, int64_t{12}}) {
        OrderRecord parent = make_parent(id, /*volume=*/10);
        f.seed_parent(parent);
        const std::string ref = std::to_string(id);
        f.add_planned_leg(
            id,
            ReportFilter::PlannedLeg{
                .order_ref = ref, .position_effect = dztrader::PositionEffect::Open, .volume = 10});
    }
    // 11 = 部分成交（可撤）；12 = 全成（终态）。
    f.accept_leg_report(make_leg(11, "11", dztrader::OrderStatus::PartTraded, 4, 0, 3000, 10),
                        /*seq=*/1);
    f.accept_leg_report(make_leg(12, "12", dztrader::OrderStatus::AllTraded, 10, 0, 3000, 10),
                        /*seq=*/2);

    const auto ids = f.parents_in_batch_cancel_scope(20260901, "");
    ASSERT_EQ(ids.size(), 2u) << "leg state must not filter the scope";
    EXPECT_EQ(ids[0], 11);
    EXPECT_EQ(ids[1], 12);
}

TEST(ReportFilterBatchScope, FiltersByInstrument) {
    // 按合约撤（合规 §5.5.2 的第二种范围）：只返回该合约的父单。
    auto f = ReportFilter::load({}, {});
    for (int64_t id : {int64_t{21}, int64_t{22}}) {
        OrderRecord parent = make_parent(id, /*volume=*/3);
        std::strcpy(parent.base.instrument_id, id == 21 ? "rb2601" : "IF2606");
        f.seed_parent(parent);
        const std::string ref = std::to_string(id);
        f.add_planned_leg(
            id,
            ReportFilter::PlannedLeg{
                .order_ref = ref, .position_effect = dztrader::PositionEffect::Open, .volume = 3});
    }
    const auto all = f.parents_in_batch_cancel_scope(20260901, "");
    EXPECT_EQ(all.size(), 2u);

    const auto only_rb = f.parents_in_batch_cancel_scope(20260901, "rb2601");
    ASSERT_EQ(only_rb.size(), 1u);
    EXPECT_EQ(only_rb[0], 21);

    const auto none = f.parents_in_batch_cancel_scope(20260901, "cu2601");
    EXPECT_TRUE(none.empty()) << "an instrument with no live orders must yield an empty scope";
}

TEST(ReportFilterBatchScope, ExcludesOtherTradingDays) {
    // 跨日残留行不属于本日批量撤单的范围（父单聚合行的 date 是父单级字段）。
    auto f = ReportFilter::load({}, {});
    OrderRecord parent = make_parent(31, /*volume=*/2);
    f.seed_parent(parent);
    f.add_planned_leg(
        31, ReportFilter::PlannedLeg{
                .order_ref = "31", .position_effect = dztrader::PositionEffect::Open, .volume = 2});

    EXPECT_EQ(f.parents_in_batch_cancel_scope(20260901, "").size(), 1u);
    EXPECT_TRUE(f.parents_in_batch_cancel_scope(20260902, "").empty())
        << "yesterday's rows must not be swept by today's batch cancel";
}

TEST(ReportFilterBatchScope, IncludesExternalOrders) {
    // #788: 范围**不按来源过滤**。撤单能力只看有没有撤单定位信息，而那是会话层
    // （`OrderRefMap`）的事实、不是本层的判定；外部单同样要进范围，由调用方按定位
    // 上下文分类（有定位 → accepted / failed，没有 → failed，绝不静默跳过）。
    auto f = ReportFilter::load({}, {});
    OrderRecord parent = make_parent(41, /*volume=*/2);
    std::strcpy(parent.base.strategy_id, dztrader::platform::STRATEGY_ID_EXTERNAL);
    f.seed_parent(parent);
    f.add_planned_leg(
        41, ReportFilter::PlannedLeg{
                .order_ref = "41", .position_effect = dztrader::PositionEffect::Open, .volume = 2});

    const auto ids = f.parents_in_batch_cancel_scope(20260901, "");
    ASSERT_EQ(ids.size(), 1u)
        << "an external parent must stay in scope so its capability can be classified";
    EXPECT_EQ(ids[0], 41);
}

TEST(ReportFilterBatchScope, IsSortedForStableLogs) {
    // 升序：响应计数与日志按稳定顺序产生，测试与人工排查才对得上。
    auto f = ReportFilter::load({}, {});
    for (int64_t id : {int64_t{53}, int64_t{51}, int64_t{52}}) {
        OrderRecord parent = make_parent(id, /*volume=*/1);
        f.seed_parent(parent);
        const std::string ref = std::to_string(id);
        f.add_planned_leg(
            id,
            ReportFilter::PlannedLeg{
                .order_ref = ref, .position_effect = dztrader::PositionEffect::Open, .volume = 1});
    }
    const auto ids = f.parents_in_batch_cancel_scope(20260901, "");
    ASSERT_EQ(ids.size(), 3u);
    EXPECT_EQ(ids[0], 51);
    EXPECT_EQ(ids[1], 52);
    EXPECT_EQ(ids[2], 53);
}

}  // namespace
