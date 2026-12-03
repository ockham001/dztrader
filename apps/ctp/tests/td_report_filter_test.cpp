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

#include "td/td_persist_records.h"
#include "td/td_parent_order.h"
#include "td/td_report_filter.h"

using namespace dztrader::ctp;

using Verdict = ReportFilter::Verdict;

namespace {

/// 构造一条**leg 回报行**（status / 成交量 / 撤单量 / 柜台时间 / order_ref）。
OrderRecord make_leg(int64_t order_id,
                     const char* order_ref,
                     DzOrderStatus status,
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
    r.base.date = 20260901;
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
    r.base.direction = DZ_DIRECTION_SHORT;
    r.base.position_effect = DZ_POSITION_EFFECT_AUTO;
    r.base.date = 20260901;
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
    f.add_planned_leg(7,
                      ReportFilter::PlannedLeg{.order_ref = "000000000001",
                                               .position_effect = DZ_POSITION_EFFECT_CLOSE_YESTDAY,
                                               .volume = 2});
    f.add_planned_leg(7, ReportFilter::PlannedLeg{.order_ref = "000000000002",
                                                  .position_effect = DZ_POSITION_EFFECT_CLOSE_TODAY,
                                                  .volume = 3});
    return f;
}

/// `orders.ext.legs` 数组的一个元素（#583 登录日装载的输入形态）。
OrderLegRecord make_leg_ext_row(const char* order_ref,
                                const char* order_sys_id,
                                DzPositionEffect effect,
                                DzOrderStatus status,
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
    parent.base.status = DZ_ORDER_PART_TRADED;
    parent.base.volume_traded = 2;
    parent.base.time = 34245;
    parent.update_time = 1000;
    std::strcpy(parent.order_ref, "000000000001");
    std::strcpy(parent.external_order_id, "    900001");
    parent.legs.push_back(make_leg_ext_row("000000000001", "    900001",
                                           DZ_POSITION_EFFECT_CLOSE_YESTDAY, DZ_ORDER_ALL_TRADED, 2,
                                           2, 0, 1000));
    parent.legs.push_back(make_leg_ext_row("000000000002", "    900002",
                                           DZ_POSITION_EFFECT_CLOSE_TODAY, DZ_ORDER_NOT_TRADED, 3,
                                           0, 0, 900));
    return parent;
}

// ============================================================================
// 去重：按 leg 比对（ADR 0067 决策 9）
// ============================================================================

TEST(ReportFilterLegDedup, IdenticalLegReportSkipped) {
    auto f = make_three_leg_parent();
    auto rec = make_leg(7, "000000000001", DZ_ORDER_NOT_TRADED, 0, 0, 1000, 2);
    EXPECT_EQ(Verdict::kForward, f.check_order(rec));  // 首报必转发
    f.accept_leg_report(rec, 1);
    EXPECT_EQ(Verdict::kSkip, f.check_order(rec));  // 同一 leg 完全相等 → 吞
}

TEST(ReportFilterLegDedup, UnreportedPlannedLegFirstReportForwards) {
    // 计划中但尚未回报的 leg：它的**首条**报告必须转发。
    // 若这里退化成拿父单聚合行去比对（聚合行字段是 N leg 的聚合结果，永远不等于单 leg），
    // 去重就完全失效；若反过来判成 kSkip，这条 leg 的成交永远丢失。
    auto f = make_three_leg_parent();
    auto rec = make_leg(7, "000000000002", DZ_ORDER_NOT_TRADED, 0, 0, 1000, 3);
    EXPECT_EQ(Verdict::kForward, f.check_order(rec));
}

TEST(ReportFilterLegDedup, LaterLegWithEarlierUpdateTimeIsNotSwallowed) {
    // **本票核心用例**（ADR 0067 决策 9）：先接受的 leg 柜台时间是 2000，后到 leg 是 1000
    // （同秒多发 / 柜台时钟粒度 / 重放顺序）。旧实现按父单 `order_id` 单槽比对会因
    // `update_time` 回退而 kSkip，吞掉这条真实回报。按 leg 比对后：另一条 leg 不在本 leg 的
    // 基准里 → kForward。
    auto f = make_three_leg_parent();
    f.accept_leg_report(make_leg(7, "000000000001", DZ_ORDER_NOT_TRADED, 0, 0, 2000, 2), 1);
    auto later = make_leg(7, "000000000002", DZ_ORDER_NOT_TRADED, 0, 0, 1000, 3);
    EXPECT_EQ(Verdict::kForward, f.check_order(later))
        << "a leg whose UpdateTime is earlier than another leg's must still be forwarded";
}

TEST(ReportFilterLegDedup, SameLegOutdatedUpdateTimeIsDefensivelySkipped) {
    // 过期防御只在**同一 leg 内**成立：同一 leg 的旧数据（时间回退且字段不等）仍然吞掉。
    auto f = make_three_leg_parent();
    f.accept_leg_report(make_leg(7, "000000000001", DZ_ORDER_PART_TRADED, 1, 0, 2000, 2), 1);
    auto stale = make_leg(7, "000000000001", DZ_ORDER_NOT_TRADED, 0, 0, 1000, 2);
    bool warn = false;
    EXPECT_EQ(Verdict::kSkip, f.check_order(stale, &warn));
    EXPECT_TRUE(warn);
}

TEST(ReportFilterLegDedup, SameLegSameSecondStatusFlipForwards) {
    // 同秒状态翻转必须转发（对比集含 status）。
    auto f = make_three_leg_parent();
    f.accept_leg_report(make_leg(7, "000000000001", DZ_ORDER_PART_TRADED, 1, 0, 1000, 2), 1);
    auto flipped = make_leg(7, "000000000001", DZ_ORDER_ALL_TRADED, 2, 0, 1000, 2);
    EXPECT_EQ(Verdict::kForward, f.check_order(flipped));
}

TEST(ReportFilterLegDedup, OrderRefIsNormalizedToCtpPaddedForm) {
    // 本地发单用 `std::to_string(order_ref_)` 得到 "1"，柜台回报回传 "000000000001"。
    // 两种格式必须落到同一个 leg 键，否则计划集形同虚设。
    ReportFilter f{"acc1"};
    f.seed_parent(make_parent(7, 5));
    f.add_planned_leg(
        7, ReportFilter::PlannedLeg{
               .order_ref = "1", .position_effect = DZ_POSITION_EFFECT_CLOSE_YESTDAY, .volume = 5});
    auto padded = make_leg(7, "000000000001", DZ_ORDER_NOT_TRADED, 0, 0, 1000, 5);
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
    const OrderRecord& parent =
        f.accept_leg_report(make_leg(7, "000000000001", DZ_ORDER_ALL_TRADED, 2, 0, 1000, 2), 1);
    EXPECT_EQ(static_cast<int>(parent.base.status), static_cast<int>(DZ_ORDER_PART_TRADED));
    EXPECT_EQ(parent.base.volume_traded, 2);
    // 父单 `volume` 保持原始委托量 5（不是 Σ leg 量）。
    EXPECT_EQ(parent.base.volume, 5);
}

TEST(ReportFilterAggregate, AllLegsTerminalPartialFillIsPartTradedCancelled) {
    // 票面 P1「混合结局」：leg1 全成 2 手、leg2 撤单（`3 手`计划量、成交 0）。
    // Σ成交 2 < Σ leg 委托量 5，且 Σ成交 > 0 → `PART_TRADED_CANCELLED`。
    auto f = make_three_leg_parent();
    f.accept_leg_report(make_leg(7, "000000000001", DZ_ORDER_ALL_TRADED, 2, 0, 1000, 2), 1);
    const OrderRecord& parent =
        f.accept_leg_report(make_leg(7, "000000000002", DZ_ORDER_CANCELLED, 0, 3, 1100, 3), 2);
    EXPECT_EQ(static_cast<int>(parent.base.status),
              static_cast<int>(DZ_ORDER_PART_TRADED_CANCELLED));
    EXPECT_EQ(parent.base.volume_traded, 2);
}

TEST(ReportFilterAggregate, AllLegsFilledIsAllTraded) {
    auto f = make_three_leg_parent();
    f.accept_leg_report(make_leg(7, "000000000001", DZ_ORDER_ALL_TRADED, 2, 0, 1000, 2), 1);
    const OrderRecord& parent =
        f.accept_leg_report(make_leg(7, "000000000002", DZ_ORDER_ALL_TRADED, 3, 0, 1100, 3), 2);
    EXPECT_EQ(static_cast<int>(parent.base.status), static_cast<int>(DZ_ORDER_ALL_TRADED));
    EXPECT_EQ(parent.base.volume_traded, 5);
}

TEST(ReportFilterAggregate, DroppedPlannedLegDoesNotCountTowardsLegVolume) {
    // 发单失败的一个 leg 被 drop：它不进 Σ leg 委托量。剩余 2 个 leg 都全成 → 父单全部成交
    // （ADR 0067 决策 6 第一条硬规则：用 Σ leg 量而不是父单量，否则会错判成「部分成交后终止」）。
    ReportFilter f{"acc1"};
    f.seed_parent(make_parent(7, /*volume=*/5));
    f.add_planned_leg(7,
                      ReportFilter::PlannedLeg{.order_ref = "000000000001",
                                               .position_effect = DZ_POSITION_EFFECT_CLOSE_YESTDAY,
                                               .volume = 2});
    f.add_planned_leg(7, ReportFilter::PlannedLeg{.order_ref = "000000000002",
                                                  .position_effect = DZ_POSITION_EFFECT_CLOSE_TODAY,
                                                  .volume = 3});
    f.drop_planned_leg(7, "000000000002");  // 第二个 leg 发单失败
    f.accept_leg_report(make_leg(7, "000000000001", DZ_ORDER_ALL_TRADED, 2, 0, 1000, 2), 1);
    const OrderRecord* parent = f.find_order(7);
    ASSERT_NE(parent, nullptr);
    EXPECT_EQ(static_cast<int>(parent->base.status), static_cast<int>(DZ_ORDER_ALL_TRADED));
}

TEST(ReportFilterAggregate, TerminalParentAbsorbsLateLegReport) {
    // 父单已进终态，后续 leg 回报不得把它拉回非终态（列表不能来回跳）。
    auto f = make_three_leg_parent();
    f.accept_leg_report(make_leg(7, "000000000001", DZ_ORDER_ALL_TRADED, 2, 0, 1000, 2), 1);
    f.accept_leg_report(make_leg(7, "000000000002", DZ_ORDER_ALL_TRADED, 3, 0, 1100, 3), 2);
    ASSERT_EQ(static_cast<int>(f.find_order(7)->base.status),
              static_cast<int>(DZ_ORDER_ALL_TRADED));
    // 迟到回报说某 leg 还在飞。
    const OrderRecord& parent =
        f.accept_leg_report(make_leg(7, "000000000001", DZ_ORDER_SUBMITTING, 0, 0, 1200, 2), 3);
    EXPECT_EQ(static_cast<int>(parent.base.status), static_cast<int>(DZ_ORDER_ALL_TRADED));
}

TEST(ReportFilterAggregate, LocalRejectWritesRejectedWithoutLegFusion) {
    // 本地拒单（无 leg）直接写 `REJECTED`，不经过聚合函数（ADR 0067 决策 6）。
    ReportFilter f{"acc1"};
    OrderRecord rejected = make_parent(7, 5);
    rejected.base.status = DZ_ORDER_REJECTED;
    std::strcpy(rejected.base.remark, "风控拒绝: 手数超限");
    const OrderRecord& row = f.accept_local_reject(rejected, 1);
    EXPECT_EQ(static_cast<int>(row.base.status), static_cast<int>(DZ_ORDER_REJECTED));
    EXPECT_EQ(row.volume_canceled, 5);  // 全量未成交
    EXPECT_EQ(static_cast<int>(f.find_order(7)->base.status), static_cast<int>(DZ_ORDER_REJECTED));
}

TEST(ReportFilterAggregate, UntrackedLegReportCreatesSingleLegSlot) {
    // 没有任何计划集的回报（外部单 / 重启后动态补上的 leg）：动态建单 leg 槽，仍参与聚合。
    ReportFilter f{"acc1"};
    const OrderRecord& parent =
        f.accept_leg_report(make_leg(9, "000000000077", DZ_ORDER_ALL_TRADED, 1, 0, 1000, 1), 1);
    EXPECT_EQ(parent.base.order_id, 9);
    EXPECT_EQ(parent.base.volume, 1);  // 槽的计划量取回报量
    EXPECT_EQ(static_cast<int>(parent.base.status), static_cast<int>(DZ_ORDER_ALL_TRADED));
}

// ============================================================================
// 活动委托：按 leg 返回（冻结与撤单建在 leg 上）
// ============================================================================

TEST(ReportFilterActiveOrders, ReturnsLegRowsNotParentRows) {
    // 3 leg 的父单里有 2 个非终态 leg → 活动表必须有 **2 条**（每条 leg 一条），
    // 不是 1 条父单行。父单行的 `order_ref` 只是主 leg 的，用它重建会丢掉 N-1 个 leg
    // 的冻结与撤单坐标（ADR 0067 决策 3/4）。
    auto f = make_three_leg_parent();
    f.accept_leg_report(make_leg(7, "000000000001", DZ_ORDER_ALL_TRADED, 2, 0, 1000, 2), 1);
    f.accept_leg_report(make_leg(7, "000000000002", DZ_ORDER_NOT_TRADED, 0, 0, 1100, 3), 2);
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
        EXPECT_EQ(static_cast<int>(o.base.status), static_cast<int>(DZ_ORDER_SUBMITTING));
    }
    EXPECT_EQ(refs, (std::set<std::string>{"000000000001", "000000000002"}));
}

TEST(ReportFilterActiveOrders, ExcludesTerminalLegsAndOtherDays) {
    ReportFilter f{"acc1"};
    f.seed_parent(make_parent(7, 5));
    f.add_planned_leg(7, ReportFilter::PlannedLeg{.order_ref = "000000000001",
                                                  .position_effect = DZ_POSITION_EFFECT_CLOSE,
                                                  .volume = 5});
    f.accept_leg_report(make_leg(7, "000000000001", DZ_ORDER_ALL_TRADED, 5, 0, 1000, 5), 1);
    EXPECT_TRUE(f.active_orders(20260901).empty());
    EXPECT_TRUE(f.active_orders(20260902).empty());
}

// ============================================================================
// find_order / 均价派生列
// ============================================================================

TEST(ReportFilterFindOrder, ReturnsParentAggregateNotLeg) {
    auto f = make_three_leg_parent();
    f.accept_leg_report(make_leg(7, "000000000001", DZ_ORDER_ALL_TRADED, 2, 0, 1000, 2), 1);
    const OrderRecord* parent = f.find_order(7);
    ASSERT_NE(parent, nullptr);
    // 父单语义：原始委托量 + Σ leg 成交 + 聚合状态。
    EXPECT_EQ(parent->base.volume, 5);
    EXPECT_EQ(parent->base.volume_traded, 2);
    EXPECT_EQ(static_cast<int>(parent->base.status), static_cast<int>(DZ_ORDER_PART_TRADED));
    // 父单 `position_effect` 保留 AUTO（策略可见面，ADR 0069 Consequences）。
    EXPECT_EQ(static_cast<int>(parent->base.position_effect),
              static_cast<int>(DZ_POSITION_EFFECT_AUTO));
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
    auto rec = make_leg(7, "000000000001", DZ_ORDER_PART_TRADED, 1, 0, 1000, 2);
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
    f.accept_leg_report(make_leg(7, "000000000001", DZ_ORDER_NOT_TRADED, 0, 0, 2000, 2), 200);
    EXPECT_EQ(f.find_latest_order()->seq, 200u);
    (void)f.update_parent_avg(7, 3900.0, /*seq=*/201);
    ASSERT_NE(nullptr, f.find_latest_order());
    EXPECT_EQ(f.find_latest_order()->seq, 201u) << "an avg-refresh frame carries the newest seq";
    // 后续 leg 回报带来更大的 seq → 取代。
    f.accept_leg_report(make_leg(7, "000000000002", DZ_ORDER_NOT_TRADED, 0, 0, 1000, 3), 202);
    EXPECT_EQ(f.find_latest_order()->seq, 202u);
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
    auto row = make_leg(1, "000000000001", DZ_ORDER_ALL_TRADED, 5, 0, 2000, 5);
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
    EXPECT_EQ(static_cast<int>(parent->base.status), static_cast<int>(DZ_ORDER_PART_TRADED));
    EXPECT_EQ(parent->base.volume, 5) << "the parent row keeps the original order volume";

    // 冻结重建（apply_position_query 的输入）：按 leg 逐条，已终态的 leg 不出现。
    const auto active = f.active_orders(20260901);
    ASSERT_EQ(active.size(), 1u) << "the terminal leg must be excluded, the live leg kept";
    EXPECT_STREQ(active[0].order_ref, "000000000002");
    EXPECT_EQ(static_cast<int>(active[0].leg_effect()),
              static_cast<int>(DZ_POSITION_EFFECT_CLOSE_TODAY));
    EXPECT_EQ(active[0].base.volume, 3);

    // 撤单候选（cancel_order 的输入）：只剩未终态 leg。
    const auto refs = f.active_leg_refs(7);
    ASSERT_TRUE(refs.has_value());
    ASSERT_EQ(refs->size(), 1u);
    EXPECT_EQ((*refs)[0], "000000000002");

    // 重放同一批 leg 回报 → 全 kSkip（基准含**每 leg** 的 update_time / 成交量 / 状态）。
    EXPECT_EQ(Verdict::kSkip,
              f.check_order(make_leg(7, "000000000001", DZ_ORDER_ALL_TRADED, 2, 0, 1000, 2)));
    EXPECT_EQ(Verdict::kSkip,
              f.check_order(make_leg(7, "000000000002", DZ_ORDER_NOT_TRADED, 0, 0, 900, 3)));
}

TEST(ReportFilterLoad, LegacyRowWithoutLegArrayStillRestoresPrimaryLeg) {
    // 老版本写端的行（没有 legs 数组）：回落单值键，行为与 #553 一致。
    auto row = make_leg(1, "000000000001", DZ_ORDER_ALL_TRADED, 5, 0, 2000, 5);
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

TEST(ReportFilterLocalReject, KeepsLegDetailArrayForReplayIdentification) {
    // 极端情形：已发 leg 又收到本地拒单。父单行按终态覆盖，但 leg 明细数组必须留下 ——
    // 重启后 CTP 重放这些 leg 仍要靠它识别成本地单，否则每轮重启多出 N-1 行假外部单。
    auto f = ReportFilter::load({make_loaded_multi_leg_parent()}, {});
    ASSERT_NE(f.find_order(7), nullptr);
    ASSERT_EQ(f.find_order(7)->legs.size(), 2u);
    OrderRecord reject = make_leg(7, /*order_ref=*/"", DZ_ORDER_REJECTED, 0, 0, 1100, 5);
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
    auto rec1 = make_leg(7, "000000000002", DZ_ORDER_ALL_TRADED, 3, 0, 1500, 3);
    f.accept_leg_report(rec1, /*seq=*/1);
    const auto refs = f.active_leg_refs(7);
    ASSERT_TRUE(refs.has_value());
    EXPECT_TRUE(refs->empty()) << "all legs are terminal → nothing to cancel";
}

}  // namespace
