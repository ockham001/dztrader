/**
 * @file td_stats_test.cpp
 * @brief dzweb 统计计数器纯单元（契约 rest §2.9.5）。
 *
 * 纯逻辑测试：无 DB、无线程。断言**外部可观察行为**——4 个计数器公开值、
 * `td_stats_body` 的 JSON 形状、水位查询；不断言私有容器。
 *
 * 期望值一律按契约口径手算（total = 全部委托含撤单/废单；unfilled = Submitting /
 * NotTraded / PartTraded 的笔数与 `volume - volume_traded`），不用被测实现自我推导。
 */

#include "td_stats.h"

#include <dztrader/types.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace dztrader::webui {
namespace {

/// 计数器 4 值的完整断言（逐字段，避免「只断言部分值」掩盖偏差）。
void expect_values(const TdStatsCounter& counter,
                   int64_t total_orders,
                   int64_t total_volume,
                   int64_t unfilled_orders,
                   int64_t unfilled_volume) {
    EXPECT_EQ(counter.values().total_orders, total_orders);
    EXPECT_EQ(counter.values().total_volume, total_volume);
    EXPECT_EQ(counter.values().unfilled_orders, unfilled_orders);
    EXPECT_EQ(counter.values().unfilled_volume, unfilled_volume);
}

// ===== 未成交状态判定（契约 rest §2.9.5）=====

TEST(TdStatusUnfilledTest, OnlySubmittingNotTradedPartTradedCountAsUnfilled) {
    EXPECT_TRUE(td_status_unfilled(static_cast<int>(dztrader::OrderStatus::Submitting)));
    EXPECT_TRUE(td_status_unfilled(static_cast<int>(dztrader::OrderStatus::NotTraded)));
    EXPECT_TRUE(td_status_unfilled(static_cast<int>(dztrader::OrderStatus::PartTraded)));
    EXPECT_FALSE(td_status_unfilled(static_cast<int>(dztrader::OrderStatus::AllTraded)));
    EXPECT_FALSE(td_status_unfilled(static_cast<int>(dztrader::OrderStatus::Cancelled)));
    EXPECT_FALSE(td_status_unfilled(static_cast<int>(dztrader::OrderStatus::Rejected)));
}

/// 判定（`td_status_unfilled`）与枚举（`td_unfilled_statuses`）必须同源：
/// SQL 侧只消费枚举集合绑定 `IN (?,?,?)`，若两者漂移，重算口径与增量口径就会分家。
/// 穷举 dztrader::OrderStatus 全部取值断言「在集合里 ⟺ 判定为真」，并锁定集合内容。
TEST(TdStatusUnfilledTest, EnumeratedSetAndPredicateAgreeOnEveryStatus) {
    // #581：新终态 `PART_TRADED_CANCELLED` 必须**不在**未成交集合里（它与判定函数同源，
    // 穷举断言两者等价；新增状态值只改一处时这条会红）。
    constexpr int kAllStatuses[] = {static_cast<int>(dztrader::OrderStatus::Submitting),
                                    static_cast<int>(dztrader::OrderStatus::NotTraded),
                                    static_cast<int>(dztrader::OrderStatus::PartTraded),
                                    static_cast<int>(dztrader::OrderStatus::AllTraded),
                                    static_cast<int>(dztrader::OrderStatus::Cancelled),
                                    static_cast<int>(dztrader::OrderStatus::Rejected),
                                    static_cast<int>(dztrader::OrderStatus::PartTradedCancelled)};
    const std::span<const int> set = td_unfilled_statuses();

    for (const int status : kAllStatuses) {
        const bool in_set = std::find(set.begin(), set.end(), status) != set.end();
        EXPECT_EQ(in_set, td_status_unfilled(status))
            << "status=" << status << " in_set=" << in_set;
    }
    // 集合内容明确锁定（三个未成交状态，且不多不少）。
    ASSERT_EQ(set.size(), 3U);
    EXPECT_NE(
        std::find(set.begin(), set.end(), static_cast<int>(dztrader::OrderStatus::Submitting)),
        set.end());
    EXPECT_NE(std::find(set.begin(), set.end(), static_cast<int>(dztrader::OrderStatus::NotTraded)),
              set.end());
    EXPECT_NE(
        std::find(set.begin(), set.end(), static_cast<int>(dztrader::OrderStatus::PartTraded)),
        set.end());
}

// ===== 4 值口径（契约 rest §2.9.5）=====

TEST(TdStatsCounterTest, FreshCounterIsAllZero) {
    TdStatsCounter counter;
    expect_values(counter, 0, 0, 0, 0);
}

TEST(TdStatsCounterTest, NewUnfilledOrderAddsBothTotalAndUnfilled) {
    TdStatsCounter counter;
    // 一笔 5 手未成交委托：total = 1 笔 / 5 手；unfilled 同（已成交 0）。
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::NotTraded), /*order_id=*/1,
                  /*volume=*/5, /*volume_traded=*/0);
    expect_values(counter, 1, 5, 1, 5);
}

TEST(TdStatsCounterTest, NewTerminalOrdersCountTowardTotalButNotUnfilled) {
    TdStatsCounter counter;
    // 契约 rest §2.9.5：total 含撤单、废单。全成 / 撤单 / 废单都是终态，不进未成交口径。
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::AllTraded), 1, 3, 3);
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::Cancelled), 2, 4, 0);
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::Rejected), 3, 2, 0);
    expect_values(counter, 3, 9, 0, 0);
}

TEST(TdStatsCounterTest, TotalAggregatesAcrossOnlineAccounts) {
    TdStatsCounter counter;
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::NotTraded), 1, 2, 0);
    counter.apply("ACC2", static_cast<int>(dztrader::OrderStatus::NotTraded), 2, 3, 0);
    expect_values(counter, 2, 5, 2, 5);
}

// ===== 活动表增量（状态迁移只动未成交口径）=====

TEST(TdStatsCounterTest, PartialFillReducesUnfilledVolumeOnly) {
    TdStatsCounter counter;
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::NotTraded), 1, 5, 0);
    // 成交 2 手：total 不变，未成交剩余量 5 → 3，笔数仍算一笔未成交。
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::PartTraded), 1, 5, 2);
    expect_values(counter, 1, 5, 1, 3);
}

TEST(TdStatsCounterTest, CancelAfterPartialFillLeavesUnfilledSet) {
    TdStatsCounter counter;
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::NotTraded), 1, 5, 0);
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::PartTraded), 1, 5, 2);
    // 撤单：未成交这笔退出未成交集合（-1 笔、剩余 3 手清零）；total 不变（含撤单）。
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::Cancelled), 1, 5, 2);
    expect_values(counter, 1, 5, 0, 0);
}

TEST(TdStatsCounterTest, AllTradedLeavesUnfilledSet) {
    TdStatsCounter counter;
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::NotTraded), 1, 2, 0);
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::PartTraded), 1, 2, 1);
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::AllTraded), 1, 2, 2);
    expect_values(counter, 1, 2, 0, 0);
}

TEST(TdStatsCounterTest, RepeatedSameStateIsIdempotent) {
    TdStatsCounter counter;
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::NotTraded), 1, 5, 0);
    // 同一状态重复应用（幂等，契约 rest §2.9.5 的设计依据）：delta = 0。
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::NotTraded), 1, 5, 0);
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::NotTraded), 1, 5, 0);
    expect_values(counter, 1, 5, 1, 5);
}

TEST(TdStatsCounterTest, RepeatedPartialFillStateIsIdempotent) {
    TdStatsCounter counter;
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::NotTraded), 1, 5, 0);
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::PartTraded), 1, 5, 3);
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::PartTraded), 1, 5, 3);
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::PartTraded), 1, 5, 3);
    expect_values(counter, 1, 5, 1, 2);
}

TEST(TdStatsCounterTest, TerminalOrderLeavingActiveSetIsNoLongerCountedAsUnfilled) {
    TdStatsCounter counter;
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::NotTraded), 1, 4, 0);
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::Cancelled), 1, 4, 0);
    expect_values(counter, 1, 4, 0, 0);
    // 终态之后同一 order_id 再到一帧：该 order_id 已在水位内 ⇒ 见过的委托，不得重复计入
    // total（ADR 0050）。终态不回退，也不重新进未成交集合。
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::Cancelled), 1, 4, 0);
    expect_values(counter, 1, 4, 0, 0);
}

/// 行为回归（#416 / ADR 0050）：新委托帧 → 终态帧 → 同一 `order_id` 的成交均价刷新帧。
///
/// td 在每笔成交使均价变化时以**新 seq** 刷新该委托并再推 `ORDER_REPORT`（包括已终态
/// 委托，契约 td-data-sync §3）。旧判据「不在活动表 = 新委托」把这一帧计成第二笔
/// （total +1、volume 再累加）——这正是 #410 记录的真实多计。`order_id` 单调水位判据下
/// 它仍是见过的委托，四个计数器都不变。
TEST(TdStatsCounterTest, AveragePriceRefreshFrameForTerminalOrderDoesNotDoubleCountTotal) {
    TdStatsCounter counter;
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::NotTraded), 1, 5, 0);
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::AllTraded), 1, 5, 5);
    expect_values(counter, 1, 5, 0, 0);
    // 均价刷新帧：同一 order_id，终态不变（新 seq 由调用方按 seq 水位放行，这里只测水位判据）。
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::AllTraded), 1, 5, 5);
    expect_values(counter, 1, 5, 0, 0);
}

TEST(TdStatsCounterTest, ActiveSetIsPerAccountSoSameOrderIdIsNotMerged) {
    TdStatsCounter counter;
    // order_id 只在账户内唯一：两个账户的同号委托是两笔。
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::NotTraded), 7, 1, 0);
    counter.apply("ACC2", static_cast<int>(dztrader::OrderStatus::NotTraded), 7, 2, 0);
    expect_values(counter, 2, 3, 2, 3);
    // ACC2 的迁移只影响 ACC2 的那一笔。
    counter.apply("ACC2", static_cast<int>(dztrader::OrderStatus::PartTraded), 7, 2, 1);
    expect_values(counter, 2, 3, 2, 2);
}

// ===== reset / clear / watermark =====

TEST(TdStatsCounterTest, ResetOverwritesValuesAndRebuildsActiveSetFromSnapshot) {
    TdStatsCounter counter;
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::NotTraded), 1, 2, 0);
    expect_values(counter, 1, 2, 1, 2);

    TdStatsSnapshot snapshot;
    snapshot.values = TdStatsValues{
        .total_orders = 10, .total_volume = 20, .unfilled_orders = 3, .unfilled_volume = 4};
    snapshot.active.push_back(
        TdStatsActiveOrder{.account_id = "ACC2",
                           .order_id = 7,
                           .status = static_cast<int>(dztrader::OrderStatus::NotTraded),
                           .volume = 5,
                           .volume_traded = 0});
    snapshot.watermarks = {{"ACC2", 99}};
    snapshot.max_order_ids = {{"ACC2", 7}};
    counter.reset(snapshot);
    expect_values(counter, 10, 20, 3, 4);

    // 快照里的活动委托按「已在活动表」处理：只做剩余量差量，不重复计入 total。
    counter.apply("ACC2", static_cast<int>(dztrader::OrderStatus::PartTraded), 7, 5, 2);
    expect_values(counter, 10, 20, 3, 2);

    // 旧活动表已被覆盖；快照里 ACC1 没有 `order_id` 水位（缺失 = 0）→ order 1 越过水位，
    // 按真新委托计入。
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::NotTraded), 1, 2, 0);
    expect_values(counter, 11, 22, 4, 4);
}

TEST(TdStatsCounterTest, ResetDropsNonUnfilledSeedsFromActiveSet) {
    TdStatsSnapshot snapshot;
    snapshot.values = TdStatsValues{.total_orders = 1, .total_volume = 5};
    snapshot.max_order_ids = {{"ACC1", 1}};
    // 查询侧只应产出未成交行；即便喂入终态行也不进活动表（唯一判据 td_status_unfilled）。
    snapshot.active.push_back(
        TdStatsActiveOrder{.account_id = "ACC1",
                           .order_id = 1,
                           .status = static_cast<int>(dztrader::OrderStatus::Cancelled),
                           .volume = 5,
                           .volume_traded = 5});
    TdStatsCounter counter;
    counter.reset(snapshot);
    expect_values(counter, 1, 5, 0, 0);
    // 终态委托不在活动表、且 order_id 在 DB 水位内 ⇒ 后续帧是「见过的委托」，
    // 不重复计 total，也不把未成交口径重新塞回集合（终态不回退）。
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::Cancelled), 1, 5, 5);
    expect_values(counter, 1, 5, 0, 0);
}

/// 全量重算（`reset`）初始化 `max_order_id`（ADR 0050，AC：从 `MAX(order_id)`）：
/// 重算后，DB 已含的委托（哪怕不在活动表）再来帧都不算新委托；越过水位的才是新委托。
TEST(TdStatsCounterTest, ResetInitializesOrderIdWatermarkFromSnapshot) {
    TdStatsSnapshot snapshot;
    snapshot.values = TdStatsValues{.total_orders = 2, .total_volume = 8};
    snapshot.max_order_ids = {{"ACC1", 10}};
    TdStatsCounter counter;
    counter.reset(snapshot);
    expect_values(counter, 2, 8, 0, 0);

    // 终态委托的均价刷新帧（order_id = 水位）：见过的委托，无口径变化。
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::AllTraded), 10, 5, 5);
    expect_values(counter, 2, 8, 0, 0);

    // 越过水位 ⇒ 真新委托。
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::NotTraded), 11, 3, 0);
    expect_values(counter, 3, 11, 1, 3);

    // 另一账户的水位独立（order_id 只在账户内唯一）。
    counter.apply("ACC2", static_cast<int>(dztrader::OrderStatus::NotTraded), 11, 2, 0);
    expect_values(counter, 4, 13, 2, 5);
}

TEST(TdStatsCounterTest, WatermarkIsZeroWithoutRecordAndOnlyResetWritesIt) {
    TdStatsCounter counter;
    EXPECT_EQ(counter.watermark("ACC1"), 0U);

    TdStatsSnapshot snapshot;
    snapshot.watermarks = {{"ACC1", 7}, {"ACC2", 11}};
    counter.reset(snapshot);
    EXPECT_EQ(counter.watermark("ACC1"), 7U);
    EXPECT_EQ(counter.watermark("ACC2"), 11U);
    EXPECT_EQ(counter.watermark("ACC_UNKNOWN"), 0U);

    // 增量不推进水位（契约 td-data-sync §2 第 4 条：只准用 DB 查得的 W）。
    counter.apply("ACC1", static_cast<int>(dztrader::OrderStatus::NotTraded), 1, 1, 0);
    EXPECT_EQ(counter.watermark("ACC1"), 7U);
}

// ===== 响应体（契约 rest §2.9.5）=====

TEST(TdStatsBodyTest, ReadyEnvelopeCarriesFourCountersAndScope) {
    const TdStatsValues values{
        .total_orders = 1240, .total_volume = 2480, .unfilled_orders = 12, .unfilled_volume = 21};
    const nlohmann::json body =
        td_stats_body(true, std::string("20260808"),
                      std::vector<std::string>{"account_001", "account_002"}, values);

    EXPECT_TRUE(body["available"].get<bool>());
    EXPECT_EQ(body["trading_day"].get<std::string>(), "20260808");
    ASSERT_EQ(body["online_accounts"].size(), 2U);
    EXPECT_EQ(body["online_accounts"][0].get<std::string>(), "account_001");
    ASSERT_TRUE(body.contains("stats"));
    const auto& stats = body["stats"];
    EXPECT_EQ(stats["total_orders"].get<int64_t>(), 1240);
    EXPECT_EQ(stats["total_volume"].get<int64_t>(), 2480);
    EXPECT_EQ(stats["unfilled_orders"].get<int64_t>(), 12);
    EXPECT_EQ(stats["unfilled_volume"].get<int64_t>(), 21);
    // stats 不是列表（契约 rest §2.9.5：无 items / next_cursor）。
    EXPECT_FALSE(body.contains("items"));
    EXPECT_FALSE(body.contains("next_cursor"));
    EXPECT_FALSE(body.contains("reason"));
}

TEST(TdStatsBodyTest, ReadyEnvelopeWithNoOnlineAccountHasNullTradingDayAndZeroCounters) {
    const nlohmann::json body =
        td_stats_body(true, std::nullopt, std::vector<std::string>{}, TdStatsValues{});
    EXPECT_TRUE(body["available"].get<bool>());
    EXPECT_TRUE(body["trading_day"].is_null());
    EXPECT_TRUE(body["online_accounts"].empty());
    EXPECT_EQ(body["stats"]["total_orders"].get<int64_t>(), 0);
    EXPECT_EQ(body["stats"]["total_volume"].get<int64_t>(), 0);
    EXPECT_EQ(body["stats"]["unfilled_orders"].get<int64_t>(), 0);
    EXPECT_EQ(body["stats"]["unfilled_volume"].get<int64_t>(), 0);
}

TEST(TdStatsBodyTest, NotReadyEnvelopeHasOnlyAvailableAndReason) {
    const nlohmann::json body =
        td_stats_body(false, std::string("20260808"), std::vector<std::string>{"account_001"},
                      TdStatsValues{.total_orders = 5});
    // 契约 rest §2.9.5 + §2.9.8：降级体只有 available 与 reason 两个键（不冒充 0 数据）。
    ASSERT_EQ(body.size(), 2U);
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "not_ready");
    EXPECT_FALSE(body.contains("stats"));
    EXPECT_FALSE(body.contains("trading_day"));
    EXPECT_FALSE(body.contains("online_accounts"));
    EXPECT_FALSE(body.contains("items"));
}

}  // namespace
}  // namespace dztrader::webui
