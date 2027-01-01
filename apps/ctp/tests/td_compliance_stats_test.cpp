/**
 * @file td_compliance_stats_test.cpp
 * @brief 合规计数与阈值预警的**纯逻辑**判据（#585 / ADR 0070 决策 2/3/8/10）。
 *
 * 分工（与 `td_place_order_validation_test` 的边界）：
 * - 本文件钉「给定一串已发出的报文，五个计数器与三个阈值状态机该产出什么」：按 leg 计、
 *   监测不随开关、重复报单三类分开、四元组判定、穿越判据、日切清零、阈值 0 = 不检查、
 *   开关关闭不产告警。这些全是纯判定，不需要会话。
 * - 「报单/撤单真的在发送成功后计数、AUTO 多 leg（会话级用例用 2 leg）真的按 leg 累加、
 *   预警真的走 NOTIFY_UI 且不拒单」在 `td_place_order_validation_test` 的会话级用例里断言
 *   ——纯函数测试证明不了接线。
 *
 * 判据来源：ADR 0070 决策 2（拦截/监测/预警正交）、决策 3（按柜台报文数计、与委托计数并存）、
 * 决策 8（穿越判据、复用通知通道）、决策 10（所有阈值默认 0 = 不检查）；
 * 合规 `T/ZQX 0004—2025` §5.2.2 / §5.2.3 / §5.3.1。
 */

#include "td/td_compliance_stats.h"

#include <gtest/gtest.h>

using namespace dztrader::ctp;

namespace {

/// 一条报单事件（缺省 = IF2506 tick 0.2、买开 1 手 3900.0）。
/// `order_id` 是重复判定的一维：同一父单自己的 leg 之间不算重复，因此「两笔重复报单」
/// 必须给不同的 `order_id`（缺省相同 = 同一个父单的多 leg）。
ComplianceOrderEvent order_event(const char* instrument = "IF2506",
                                 dztrader::Direction direction = dztrader::Direction::Long,
                                 dztrader::Volume volume = 1,
                                 double price = 3900.0,
                                 double price_tick = 0.2,
                                 bool is_open = true,
                                 dztrader::OrderId order_id = 1) {
    return ComplianceOrderEvent{.order_id = order_id,
                                .instrument_id = instrument,
                                .direction = direction,
                                .volume = volume,
                                .price = price,
                                .price_tick = price_tick,
                                .is_open = is_open};
}

/// 一条平仓事件（分类进「重复平仓单」）。
ComplianceOrderEvent close_event(const char* instrument = "IF2506",
                                 dztrader::Direction direction = dztrader::Direction::Short,
                                 dztrader::Volume volume = 1,
                                 double price = 3900.0,
                                 double price_tick = 0.2,
                                 dztrader::OrderId order_id = 1) {
    return order_event(instrument, direction, volume, price, price_tick, /*is_open=*/false,
                       order_id);
}

ComplianceThresholds thresholds(std::int32_t order_count = 0,
                                std::int32_t order_cancel_count = 0,
                                std::int32_t duplicate_count = 0) {
    return ComplianceThresholds{.order_count = order_count,
                                .order_cancel_count = order_cancel_count,
                                .duplicate_count = duplicate_count};
}

/// 一个开关打开、阈值全 0（不检查）的计数器。
ComplianceStats enabled_stats(ComplianceThresholds th = {}) {
    ComplianceStats stats;
    (void)stats.set_config(/*risk_enabled=*/true, th);
    return stats;
}

}  // namespace

// ============================================================================
// 监测永远在跑（ADR 0070 决策 2）：关闭风控时报单/撤单计数仍增长
// ============================================================================

TEST(ComplianceStatsTest, CountsKeepGrowingWhileRiskDisabled) {
    ComplianceStats stats;  // 默认关闭
    EXPECT_FALSE(stats.risk_enabled());

    for (int i = 0; i < 3; ++i) {
        EXPECT_TRUE(stats.on_order_sent(order_event()).empty());
    }
    EXPECT_TRUE(stats.on_cancel_sent(/*order_id=*/1, /*legs_sent=*/2).empty());

    EXPECT_EQ(stats.counters().order_count, 3);
    EXPECT_EQ(stats.counters().cancel_count, 2);
    EXPECT_EQ(stats.counters().duplicate_open_count, 0)
        << "duplicate detection must stay behind the switch";
}

// ============================================================================
// 计数按报文（leg）计：一次调用 = 一个 leg
// ============================================================================

TEST(ComplianceStatsTest, CountsPerLegNotPerParentOrder) {
    ComplianceStats stats = enabled_stats();
    // 一笔 AUTO 拆 3 leg：同一父单 ID、调用方对每个 leg 各调一次。
    for (int i = 0; i < 3; ++i) {
        (void)stats.on_order_sent(order_event("IF2506", dztrader::Direction::Short, 4, 3900.0, 0.2,
                                              /*is_open=*/false, /*order_id=*/7));
    }
    EXPECT_EQ(stats.counters().order_count, 3)
        << "one leg = one counter message (a 3-leg AUTO order counts 3, not 1)";
    EXPECT_EQ(stats.counters().duplicate_close_count, 0)
        << "the legs of one parent order are one instruction, not repeated orders";
}

TEST(ComplianceStatsTest, DuplicateOrderRequiresDifferentParentOrder) {
    // 重复报单 = 不同父单命中同一四元组；同一父单自己的 leg（AUTO 拆单）不算重复。
    ComplianceStats stats = enabled_stats();
    (void)stats.on_order_sent(order_event("IF2506", dztrader::Direction::Long, 1, 3900.0, 0.2,
                                          /*is_open=*/true, /*order_id=*/1));
    (void)stats.on_order_sent(order_event("IF2506", dztrader::Direction::Long, 1, 3900.0, 0.2,
                                          /*is_open=*/true, /*order_id=*/1));
    EXPECT_EQ(stats.counters().duplicate_open_count, 0) << "same parent order's legs";

    (void)stats.on_order_sent(order_event("IF2506", dztrader::Direction::Long, 1, 3900.0, 0.2,
                                          /*is_open=*/true, /*order_id=*/2));
    EXPECT_EQ(stats.counters().duplicate_open_count, 1) << "a different parent order repeated it";

    // 第三笔同四元组、又一个新父单：再次算重复（每一笔重复的指令都计）。
    (void)stats.on_order_sent(order_event("IF2506", dztrader::Direction::Long, 1, 3900.0, 0.2,
                                          /*is_open=*/true, /*order_id=*/3));
    EXPECT_EQ(stats.counters().duplicate_open_count, 2);
}

// ============================================================================
// 重复报单三类分开计（§5.2.3 / 文档二口径更宽：开仓 / 平仓 / 撤单）
// ============================================================================

TEST(ComplianceStatsTest, DuplicateOpenAndCloseAreCountedSeparately) {
    ComplianceStats stats = enabled_stats();

    // 开仓：同一四元组、不同父单，第二笔起算重复（1 笔重复）。
    (void)stats.on_order_sent(
        order_event("IF2506", dztrader::Direction::Long, 1, 3900.0, 0.2, true, 1));
    (void)stats.on_order_sent(
        order_event("IF2506", dztrader::Direction::Long, 1, 3900.0, 0.2, true, 2));
    EXPECT_EQ(stats.counters().duplicate_open_count, 1);
    EXPECT_EQ(stats.counters().duplicate_close_count, 0);

    // 平仓：同一四元组、不同父单，第二笔起算重复。
    (void)stats.on_order_sent(close_event("IF2506", dztrader::Direction::Short, 1, 3900.0, 0.2, 3));
    (void)stats.on_order_sent(close_event("IF2506", dztrader::Direction::Short, 1, 3900.0, 0.2, 4));
    EXPECT_EQ(stats.counters().duplicate_open_count, 1);
    EXPECT_EQ(stats.counters().duplicate_close_count, 1);
}

TEST(ComplianceStatsTest, DuplicateKeyRequiresAllFourFieldsEqual) {
    ComplianceStats stats = enabled_stats();
    (void)stats.on_order_sent(order_event("IF2506", dztrader::Direction::Long, 1, 3900.0, 0.2));
    // 合约 / 方向 / 数量 / 价格 任一不同都不是重复。
    (void)stats.on_order_sent(order_event("IF2509", dztrader::Direction::Long, 1, 3900.0, 0.2));
    (void)stats.on_order_sent(order_event("IF2506", dztrader::Direction::Short, 1, 3900.0, 0.2));
    (void)stats.on_order_sent(order_event("IF2506", dztrader::Direction::Long, 2, 3900.0, 0.2));
    (void)stats.on_order_sent(order_event("IF2506", dztrader::Direction::Long, 1, 3900.2, 0.2));
    EXPECT_EQ(stats.counters().duplicate_open_count, 0);

    // 四元组完全相同的第 2 笔（不同父单）才算重复。
    (void)stats.on_order_sent(
        order_event("IF2506", dztrader::Direction::Short, 1, 3900.2, 0.2, true, /*order_id=*/11));
    (void)stats.on_order_sent(
        order_event("IF2506", dztrader::Direction::Short, 1, 3900.2, 0.2, true, /*order_id=*/12));
    EXPECT_EQ(stats.counters().duplicate_open_count, 1);
}

TEST(ComplianceStatsTest, DuplicateKeyNormalizesPriceByTick) {
    ComplianceStats stats = enabled_stats();
    // 同一价位但 ULP 级差异（策略侧累加/求均价的典型产物）必须判成同一个键：
    // 552.4 与 552.40000001 在 tick=0.2 下都是第 2762 个 tick。
    (void)stats.on_order_sent(
        order_event("rb2701", dztrader::Direction::Long, 1, 552.4, 0.2, true, /*order_id=*/21));
    (void)stats.on_order_sent(order_event("rb2701", dztrader::Direction::Long, 1, 552.40000001, 0.2,
                                          true, /*order_id=*/22));
    EXPECT_EQ(stats.counters().duplicate_open_count, 1);

    // 归一后不同 tick 仍是不同键。
    (void)stats.on_order_sent(
        order_event("rb2701", dztrader::Direction::Long, 1, 552.6, 0.2, true, /*order_id=*/23));
    EXPECT_EQ(stats.counters().duplicate_open_count, 1);

    // 柜台未提供 tick 时退回 1e-6 定点：1e-7 级差异仍判成同一键。
    (void)stats.on_order_sent(
        order_event("cu2701", dztrader::Direction::Long, 1, 70000.1, 0.0, true, /*order_id=*/24));
    (void)stats.on_order_sent(order_event("cu2701", dztrader::Direction::Long, 1, 70000.10000001,
                                          0.0, true, /*order_id=*/25));
    EXPECT_EQ(stats.counters().duplicate_open_count, 2);
}

TEST(ComplianceStatsTest, DuplicateCancelCountsOncePerCancelInstruction) {
    ComplianceStats stats = enabled_stats();
    stats.remember_cancel_key(
        /*order_id=*/7, make_compliance_key("IF2506", dztrader::Direction::Long, 2, 3900.0, 0.2));

    // 一次撤单拆 2 个 leg：撤单笔数 +2，但重复撤单只按指令算一次。
    (void)stats.on_cancel_sent(/*order_id=*/7, /*legs_sent=*/2);
    EXPECT_EQ(stats.counters().cancel_count, 2);
    EXPECT_EQ(stats.counters().duplicate_cancel_count, 0);

    // 第二笔四元组相同的委托被撤：重复撤单 +1（键来自 `remember_cancel_key`）。
    stats.remember_cancel_key(
        /*order_id=*/8, make_compliance_key("IF2506", dztrader::Direction::Long, 2, 3900.0, 0.2));
    (void)stats.on_cancel_sent(/*order_id=*/8, /*legs_sent=*/1);
    EXPECT_EQ(stats.counters().cancel_count, 3);
    EXPECT_EQ(stats.counters().duplicate_cancel_count, 1);

    // 外部单（没有登记键）只计数、不判重。
    (void)stats.on_cancel_sent(/*order_id=*/999, /*legs_sent=*/1);
    EXPECT_EQ(stats.counters().cancel_count, 4);
    EXPECT_EQ(stats.counters().duplicate_cancel_count, 1);
}

TEST(ComplianceStatsTest, NoCancelCountWhenNothingWasSent) {
    ComplianceStats stats = enabled_stats();
    (void)stats.on_cancel_sent(/*order_id=*/1, /*legs_sent=*/0);
    EXPECT_EQ(stats.counters().cancel_count, 0);
}

// ============================================================================
// 阈值穿越判据（ADR 0070 决策 8）：上一笔 < 阈值 ≤ 这一笔，同一次越限只报一次
// ============================================================================

TEST(ComplianceStatsTest, OrderCountThresholdFiresOnceOnCrossing) {
    ComplianceStats stats = enabled_stats(thresholds(/*order_count=*/2));

    EXPECT_TRUE(stats.on_order_sent(order_event()).empty()) << "1 < 2, no crossing yet";
    const auto alerts = stats.on_order_sent(order_event());
    ASSERT_EQ(alerts.size(), 1u);
    EXPECT_EQ(alerts[0].metric, ComplianceMetric::OrderCount);
    EXPECT_EQ(alerts[0].current, 2);
    EXPECT_EQ(alerts[0].threshold, 2);

    // 继续增长不再弹（同一次越限只报一次）。
    EXPECT_TRUE(stats.on_order_sent(order_event()).empty());
    EXPECT_TRUE(stats.on_order_sent(order_event()).empty());
    EXPECT_EQ(stats.counters().order_count, 4);
}

TEST(ComplianceStatsTest, ThresholdZeroMeansNoCheck) {
    ComplianceStats stats = enabled_stats(thresholds(/*order_count=*/0));
    for (int i = 0; i < 10; ++i) {
        EXPECT_TRUE(stats.on_order_sent(order_event()).empty());
    }
    EXPECT_EQ(stats.counters().order_count, 10);
}

TEST(ComplianceStatsTest, RiskDisabledProducesNoAlerts) {
    ComplianceStats stats;
    (void)stats.set_config(false, thresholds(1, 1, 1));
    for (int i = 0; i < 5; ++i) {
        EXPECT_TRUE(stats.on_order_sent(order_event()).empty());
        EXPECT_TRUE(stats.on_cancel_sent(i + 1, 1).empty());
    }
    EXPECT_EQ(stats.counters().order_count, 5);
    EXPECT_EQ(stats.counters().cancel_count, 5);
    EXPECT_EQ(stats.counters().duplicate_open_count, 0);
}

TEST(ComplianceStatsTest, OrderCancelThresholdUsesCombinedCounter) {
    ComplianceStats stats = enabled_stats(thresholds(/*order_count=*/0,
                                                     /*order_cancel_count=*/2,
                                                     /*duplicate_count=*/0));
    EXPECT_TRUE(stats.on_order_sent(order_event()).empty()) << "报撤单 1 < 2";
    const auto alerts = stats.on_cancel_sent(/*order_id=*/1, /*legs_sent=*/1);
    ASSERT_EQ(alerts.size(), 1u);
    EXPECT_EQ(alerts[0].metric, ComplianceMetric::OrderCancelCount);
    EXPECT_EQ(alerts[0].current, 2);
}

TEST(ComplianceStatsTest, DuplicateThresholdFiresOnSecondDuplicate) {
    ComplianceStats stats = enabled_stats(thresholds(/*order_count=*/0, /*order_cancel_count=*/0,
                                                     /*duplicate_count=*/1));
    EXPECT_TRUE(
        stats
            .on_order_sent(order_event("IF2506", dztrader::Direction::Long, 1, 3900.0, 0.2, true,
                                       /*order_id=*/31))
            .empty())
        << "第一笔不是重复，计数 0 < 1";
    const auto alerts = stats.on_order_sent(
        order_event("IF2506", dztrader::Direction::Long, 1, 3900.0, 0.2, true, /*order_id=*/32));
    ASSERT_EQ(alerts.size(), 1u);
    EXPECT_EQ(alerts[0].metric, ComplianceMetric::DuplicateCount);
    EXPECT_EQ(alerts[0].current, 1);
}

// ============================================================================
// 配置变化路径：开关关→开 / 阈值下调时「已达阈值」立刻报一次（如实反映）
// ============================================================================

TEST(ComplianceStatsTest, EnablingRiskWarnsImmediatelyWhenAlreadyReached) {
    ComplianceStats stats;
    for (int i = 0; i < 3; ++i) {
        (void)stats.on_order_sent(order_event());
    }
    EXPECT_EQ(stats.counters().order_count, 3);

    // 打开风控并把阈值设成 2（当前 3 已达）：立刻弹一次。
    const auto alerts = stats.set_config(true, thresholds(/*order_count=*/2));
    ASSERT_EQ(alerts.size(), 1u);
    EXPECT_EQ(alerts[0].metric, ComplianceMetric::OrderCount);
    EXPECT_EQ(alerts[0].current, 3);
    EXPECT_EQ(alerts[0].threshold, 2);

    // 重复调用 set_config（例如改别的配置时重推）不得再次弹。
    EXPECT_TRUE(stats.set_config(true, thresholds(/*order_count=*/2)).empty());
}

TEST(ComplianceStatsTest, RaisingThresholdRearmsCrossing) {
    ComplianceStats stats = enabled_stats(thresholds(/*order_count=*/1));
    (void)stats.on_order_sent(order_event());  // 穿越 1，报一次
    EXPECT_EQ(stats.counters().order_count, 1);

    // 阈值调高到 3（当前 1 < 3）：清掉越限标志，将来再穿越时重新报。
    EXPECT_TRUE(stats.set_config(true, thresholds(/*order_count=*/3)).empty());
    EXPECT_TRUE(stats.on_order_sent(order_event()).empty());  // 2 < 3
    const auto alerts = stats.on_order_sent(order_event());   // 3 >= 3
    ASSERT_EQ(alerts.size(), 1u);
    EXPECT_EQ(alerts[0].current, 3);
}

TEST(ComplianceStatsTest, LoweringThresholdBelowCurrentWarnsImmediately) {
    ComplianceStats stats = enabled_stats(thresholds(/*order_count=*/0));
    for (int i = 0; i < 4; ++i) {
        (void)stats.on_order_sent(order_event());
    }
    // 阈值从 0（不检查）下调到 2：当前 4 已超，立刻报一次。
    const auto alerts = stats.set_config(true, thresholds(/*order_count=*/2));
    ASSERT_EQ(alerts.size(), 1u);
    EXPECT_EQ(alerts[0].current, 4);
    EXPECT_EQ(alerts[0].threshold, 2);
}

// ============================================================================
// 日切清零（本仓没有零点定时器；真实重置点是重登时的 set_trading_day，见 ADR 0070 决策 3）
// ============================================================================

TEST(ComplianceStatsTest, ResetClearsCountersAndDuplicateWindow) {
    ComplianceStats stats = enabled_stats(thresholds(/*order_count=*/2));
    (void)stats.on_order_sent(
        order_event("IF2506", dztrader::Direction::Long, 1, 3900.0, 0.2, true, 1));
    (void)stats.on_order_sent(
        order_event("IF2506", dztrader::Direction::Long, 1, 3900.0, 0.2, true, 2));
    // 第二笔（不同父单）重复，同时穿越阈值 2（告警忽略）。
    (void)stats.on_cancel_sent(/*order_id=*/1, /*legs_sent=*/1);
    EXPECT_EQ(stats.counters().order_count, 2);
    EXPECT_EQ(stats.counters().duplicate_open_count, 1);

    stats.reset();
    EXPECT_EQ(stats.counters(), ComplianceCounters{});
    EXPECT_TRUE(stats.risk_enabled()) << "配置（开关/阈值）不随日切清零，只有计数清零";

    // 重复窗口一起清零：日切后同一四元组的第一笔不算重复。
    (void)stats.on_order_sent(order_event());
    EXPECT_EQ(stats.counters().duplicate_open_count, 0);

    // 穿越标志一起清零：重新计数到阈值时再报一次。
    const auto alerts = stats.on_order_sent(order_event());
    ASSERT_EQ(alerts.size(), 1u);
    EXPECT_EQ(alerts[0].metric, ComplianceMetric::OrderCount);
}

// ============================================================================
// 序列化（契约 td-status §2.3 的 ext.compliance）
// ============================================================================

TEST(ComplianceStatsTest, CountersJsonCarriesFiveIndependentNumbers) {
    ComplianceStats stats = enabled_stats();
    (void)stats.on_order_sent(
        order_event("IF2506", dztrader::Direction::Long, 1, 3900.0, 0.2, true, 1));
    (void)stats.on_order_sent(
        order_event("IF2506", dztrader::Direction::Long, 1, 3900.0, 0.2, true, 2));
    // 第二笔（不同父单）重复开仓 1
    (void)stats.on_cancel_sent(/*order_id=*/1, /*legs_sent=*/2);

    const nlohmann::json j = compliance_counters_json(stats.counters());
    EXPECT_EQ(j["order_count"], 2);
    EXPECT_EQ(j["cancel_count"], 2);
    EXPECT_EQ(j["duplicate_open_count"], 1);
    EXPECT_EQ(j["duplicate_close_count"], 0);
    EXPECT_EQ(j["duplicate_cancel_count"], 0);
}

TEST(ComplianceStatsTest, MetricNamesMatchConfigKeys) {
    EXPECT_STREQ(compliance_metric_name(ComplianceMetric::OrderCount), "order_count");
    EXPECT_STREQ(compliance_metric_name(ComplianceMetric::OrderCancelCount), "order_cancel_count");
    EXPECT_STREQ(compliance_metric_name(ComplianceMetric::DuplicateCount), "duplicate_count");
}
