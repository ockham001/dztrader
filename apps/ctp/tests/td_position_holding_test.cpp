#include <gtest/gtest.h>

#include <cstring>

#include "td/td_position.h"

using namespace dztrader::ctp;

namespace {

/// 辅助: 构造一个 DzTradeReport
DzTradeReport make_trade(DzDirection dir,
                         DzPositionEffect off,
                         int32_t volume,
                         double price = 3900.0,
                         const char* trade_id = "T001") {
    DzTradeReport t{};
    std::strcpy(t.instrument_id, "IF2506");
    std::strcpy(t.exchange_id, "CFFEX");
    std::strcpy(t.account_id, "acc1");
    std::strcpy(t.trade_id, trade_id);
    t.direction = dir;
    t.position_effect = off;
    t.volume = volume;
    t.price = price;
    return t;
}

/// 辅助: 构造一个活动委托更新 (平仓类挂单)
ActiveOrderUpdate make_close_order(const char* ref,
                                   DzDirection dir,
                                   DzPositionEffect effect,
                                   int32_t volume,
                                   int32_t traded = 0,
                                   DzOrderStatus status = DZ_ORDER_NOT_TRADED,
                                   const char* instrument = "IF2506") {
    ActiveOrderUpdate o{};
    o.instrument_id = instrument;
    o.order_ref = ref;
    o.direction = dir;
    o.effect = effect;
    o.status = status;
    o.volume = volume;
    o.volume_traded = traded;
    return o;
}

/// 辅助: 按方向种入绝对持仓快照 (volume 总量, yd 昨仓)
void seed_side(PositionHolding& h, DzDirection dir, int64_t volume, int64_t yd) {
    h.apply_query_side(dir, volume, yd, 3900.0);
}

// ============================================================================
// Exchange 解析
// ============================================================================

TEST(ParseExchangeIdTest, KnownExchanges) {
    EXPECT_EQ(parse_exchange_id("SHFE"), Exchange::SHFE);
    EXPECT_EQ(parse_exchange_id("INE"), Exchange::INE);
    EXPECT_EQ(parse_exchange_id("CFFEX"), Exchange::CFFEX);
    EXPECT_EQ(parse_exchange_id("DCE"), Exchange::DCE);
    EXPECT_EQ(parse_exchange_id("CZCE"), Exchange::CZCE);
    EXPECT_EQ(parse_exchange_id("GFEX"), Exchange::GFEX);
}

TEST(ParseExchangeIdTest, UnknownExchange) {
    EXPECT_EQ(parse_exchange_id("UNKNOWN"), Exchange::Unknown);
    EXPECT_EQ(parse_exchange_id(""), Exchange::Unknown);
    EXPECT_EQ(parse_exchange_id("NYMEX"), Exchange::Unknown);
}

// ============================================================================
// PositionHolding 基础
// ============================================================================

class PositionHoldingTest : public ::testing::Test {
protected:
    PositionHolding h{"IF2506", "CFFEX"};
};

TEST_F(PositionHoldingTest, InitialStateIsZero) {
    EXPECT_EQ(h.long_today(), 0);
    EXPECT_EQ(h.long_yesterday(), 0);
    EXPECT_EQ(h.short_today(), 0);
    EXPECT_EQ(h.short_yesterday(), 0);
    EXPECT_EQ(h.long_frozen(), 0);
    EXPECT_EQ(h.short_frozen(), 0);
    EXPECT_EQ(h.long_available_today(), 0);
    EXPECT_EQ(h.short_available_today(), 0);
    EXPECT_EQ(h.instrument_id(), "IF2506");
    EXPECT_EQ(h.exchange(), Exchange::CFFEX);
}

TEST_F(PositionHoldingTest, QueryLongToday) {
    seed_side(h, DZ_DIRECTION_LONG, 5, 0);
    EXPECT_EQ(h.long_today(), 5);
    EXPECT_EQ(h.long_yesterday(), 0);
    EXPECT_EQ(h.short_today(), 0);
    EXPECT_EQ(h.short_yesterday(), 0);
}

TEST_F(PositionHoldingTest, QueryLongYesterday) {
    seed_side(h, DZ_DIRECTION_LONG, 5, 5);
    EXPECT_EQ(h.long_today(), 0);
    EXPECT_EQ(h.long_yesterday(), 5);
    EXPECT_EQ(h.short_today(), 0);
    EXPECT_EQ(h.short_yesterday(), 0);
}

TEST_F(PositionHoldingTest, QueryShortToday) {
    seed_side(h, DZ_DIRECTION_SHORT, 3, 0);
    EXPECT_EQ(h.long_today(), 0);
    EXPECT_EQ(h.long_yesterday(), 0);
    EXPECT_EQ(h.short_today(), 3);
    EXPECT_EQ(h.short_yesterday(), 0);
}

TEST_F(PositionHoldingTest, QueryShortYesterday) {
    seed_side(h, DZ_DIRECTION_SHORT, 3, 3);
    EXPECT_EQ(h.short_today(), 0);
    EXPECT_EQ(h.short_yesterday(), 3);
}

TEST_F(PositionHoldingTest, QueryBothSidesAccumulate) {
    // 旧明细按方向汇总: 多 8 今 + 2 昨, 空 4 今
    seed_side(h, DZ_DIRECTION_LONG, 10, 2);
    seed_side(h, DZ_DIRECTION_SHORT, 4, 0);
    EXPECT_EQ(h.long_today(), 8);      // 10 - 2
    EXPECT_EQ(h.long_yesterday(), 2);  // 2
    EXPECT_EQ(h.short_today(), 4);     // 4
    EXPECT_EQ(h.short_yesterday(), 0);
}

TEST_F(PositionHoldingTest, QueryReseedReplacesAbsolute) {
    seed_side(h, DZ_DIRECTION_LONG, 5, 0);
    EXPECT_EQ(h.long_today(), 5);
    // 同方向二次查询为绝对态覆盖 (非累加)
    seed_side(h, DZ_DIRECTION_LONG, 10, 0);
    EXPECT_EQ(h.long_today(), 10);  // 不是 15, 是替换
}

TEST_F(PositionHoldingTest, ClearResetsAll) {
    seed_side(h, DZ_DIRECTION_LONG, 5, 0);
    seed_side(h, DZ_DIRECTION_SHORT, 3, 3);
    h.apply_order(make_close_order("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 2));

    h.clear();

    EXPECT_EQ(h.long_today(), 0);
    EXPECT_EQ(h.long_yesterday(), 0);
    EXPECT_EQ(h.short_today(), 0);
    EXPECT_EQ(h.short_yesterday(), 0);
    EXPECT_EQ(h.long_frozen(), 0);
    EXPECT_EQ(h.short_frozen(), 0);
}

// ============================================================================
// apply_trade
// ============================================================================

TEST_F(PositionHoldingTest, TradeOpenAddsLongToday) {
    h.apply_trade(make_trade(DZ_DIRECTION_LONG, DZ_POSITION_EFFECT_OPEN, 5));
    EXPECT_EQ(h.long_today(), 5);
    EXPECT_EQ(h.long_yesterday(), 0);
}

TEST_F(PositionHoldingTest, TradeOpenAddsShortToday) {
    h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_OPEN, 3));
    EXPECT_EQ(h.short_today(), 3);
    EXPECT_EQ(h.short_yesterday(), 0);
}

TEST_F(PositionHoldingTest, TradeOpenDoesNotAffectFrozen) {
    seed_side(h, DZ_DIRECTION_LONG, 5, 0);
    h.apply_order(make_close_order("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 5));
    EXPECT_EQ(h.long_frozen(), 5);

    // 开仓不影响 frozen
    h.apply_trade(make_trade(DZ_DIRECTION_LONG, DZ_POSITION_EFFECT_OPEN, 10));
    EXPECT_EQ(h.long_frozen(), 5);  // 不变
    EXPECT_EQ(h.long_today(), 15);  // 5 + 10
}

// ============================================================================
// apply_order (挂单冻结)
// ============================================================================

TEST_F(PositionHoldingTest, FrozenIncrementOnCloseSent) {
    seed_side(h, DZ_DIRECTION_LONG, 5, 0);
    // 平多 (卖出平仓): long_frozen += 5
    h.apply_order(make_close_order("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 5));
    EXPECT_EQ(h.long_frozen(), 5);
    EXPECT_EQ(h.short_frozen(), 0);
}

TEST_F(PositionHoldingTest, FrozenIncrementOnShortCloseSent) {
    seed_side(h, DZ_DIRECTION_SHORT, 3, 0);
    // 平空 (买入平仓): short_frozen += 3
    h.apply_order(make_close_order("1", DZ_DIRECTION_LONG, DZ_POSITION_EFFECT_CLOSE, 3));
    EXPECT_EQ(h.short_frozen(), 3);
    EXPECT_EQ(h.long_frozen(), 0);
}

TEST_F(PositionHoldingTest, FrozenDecrementOnCancel) {
    seed_side(h, DZ_DIRECTION_LONG, 5, 0);
    h.apply_order(make_close_order("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 5));
    EXPECT_EQ(h.long_frozen(), 5);

    // 撤单: 终态移除, frozen -= 5
    h.apply_order(make_close_order("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 5, 0,
                                   DZ_ORDER_CANCELLED));
    EXPECT_EQ(h.long_frozen(), 0);
}

TEST_F(PositionHoldingTest, FrozenIgnoredForOpen) {
    // 开仓不影响 frozen
    h.apply_order(make_close_order("1", DZ_DIRECTION_LONG, DZ_POSITION_EFFECT_OPEN, 5));
    EXPECT_EQ(h.long_frozen(), 0);
    EXPECT_EQ(h.short_frozen(), 0);
}

TEST_F(PositionHoldingTest, AvailableTodayExcludesFrozen) {
    seed_side(h, DZ_DIRECTION_LONG, 10, 0);
    h.apply_order(make_close_order("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 3));
    EXPECT_EQ(h.long_today(), 10);
    EXPECT_EQ(h.long_frozen(), 3);
    EXPECT_EQ(h.long_available_today(), 7);  // 10 - 3
}

// ============================================================================
// 日切
// ============================================================================

TEST_F(PositionHoldingTest, DaySwitchMovesTodayToYesterday) {
    seed_side(h, DZ_DIRECTION_LONG, 5, 0);
    EXPECT_EQ(h.long_today(), 5);

    // 日切: 今仓转昨仓, 冻结清空
    h.on_day_switch();
    EXPECT_EQ(h.long_today(), 0);
    EXPECT_EQ(h.long_yesterday(), 5);
}

// ============================================================================
// #582: 本地预冻结（发单即冻结）——纯逻辑层的可证伪面
//
// 会话层用例（td_place_order_validation_test）断言的是「报文按缩小的可用量算出」，
// 只能间接反映冻结桶。这里直接断言**今昨分桶**与幂等/释放语义：单桶错记、覆盖写、
// 释放错条这几类缺陷在会话层会表现为「量算小了」而看不出根因。
// ============================================================================

TEST_F(PositionHoldingTest, PreFreezeFreezesCloseLegWithoutAnyReport) {
    seed_side(h, DZ_DIRECTION_LONG, /*volume=*/5, /*yd=*/5);  // 昨仓 5
    // 发单成功、回报未到：状态恒 Submitting、成交恒 0。
    ActiveOrderUpdate leg =
        make_close_order("42", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_YESTDAY, 3,
                         /*traded=*/0, DZ_ORDER_SUBMITTING);
    h.apply_pre_freeze(leg);
    EXPECT_EQ(h.long_frozen_yesterday(), 3) << "卖平多 → 冻多头的昨仓桶";
    EXPECT_EQ(h.long_frozen_today(), 0);
    EXPECT_EQ(h.long_available_yesterday(), 2);
}

TEST_F(PositionHoldingTest, PreFreezeThenReportOverwritesSameRecord) {
    // 回报到达时用**同一条记录**校正：预冻结 5 → 回报部分成交 2（非终态）→ 剩 3。
    // 两处若用了不同的 order_ref 形态（"42" vs "000000000042"），这里会看到冻结 5 + 3 = 8。
    seed_side(h, DZ_DIRECTION_LONG, /*volume=*/5, /*yd=*/5);  // 昨仓 5
    h.apply_pre_freeze(make_close_order("42", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_YESTDAY,
                                        5, 0, DZ_ORDER_SUBMITTING));
    ASSERT_EQ(h.long_frozen_yesterday(), 5);

    h.apply_order(make_close_order("42", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_YESTDAY, 5,
                                   /*traded=*/2, DZ_ORDER_PART_TRADED));
    EXPECT_EQ(h.long_frozen_yesterday(), 3)
        << "the counter report must correct the pre-freeze in place, not stack a second record";
}

TEST_F(PositionHoldingTest, PreFreezeIsIdempotentAndNeverClearsProgress) {
    // 预冻结不覆盖已有同键记录：那条记录可能已带真实成交量（回报先到、预冻结后到）。
    // 覆盖会把 traded 清零 → 剩余量变大 → 多冻（挡住后续下单）。
    seed_side(h, DZ_DIRECTION_LONG, /*volume=*/5, /*yd=*/5);  // 昨仓 5
    h.apply_order(make_close_order("42", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_YESTDAY, 5,
                                   /*traded=*/2, DZ_ORDER_PART_TRADED));
    ASSERT_EQ(h.long_frozen_yesterday(), 3);

    h.apply_pre_freeze(make_close_order("42", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_YESTDAY,
                                        5, 0, DZ_ORDER_SUBMITTING));
    EXPECT_EQ(h.long_frozen_yesterday(), 3)
        << "a late pre-freeze must not reset the traded volume of a live leg";
}

TEST_F(PositionHoldingTest, PreFreezeIsSkippedForOpenAndUnknownOffsets) {
    seed_side(h, DZ_DIRECTION_LONG, 5, 0);
    h.apply_pre_freeze(make_close_order("1", DZ_DIRECTION_LONG, DZ_POSITION_EFFECT_OPEN, 5));
    h.apply_pre_freeze(make_close_order("2", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_UNKNOWN, 5));
    EXPECT_EQ(h.long_frozen(), 0) << "opens and unreadable offsets must never freeze";
    EXPECT_EQ(h.short_frozen(), 0);
}

TEST_F(PositionHoldingTest, ReleaseFreezeRemovesOnlyItsOwnLeg) {
    // 多 leg 拆单：释放一条不得动同父单其它 leg 的冻结（它们已真实发出）。
    seed_side(h, DZ_DIRECTION_LONG, /*volume=*/10, /*yd=*/10);  // 昨仓 10
    h.apply_pre_freeze(make_close_order("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_YESTDAY,
                                        3, 0, DZ_ORDER_SUBMITTING));
    h.apply_pre_freeze(make_close_order("2", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_YESTDAY,
                                        4, 0, DZ_ORDER_SUBMITTING));
    ASSERT_EQ(h.long_frozen_yesterday(), 7);

    h.release_freeze("1");  // 第 1 条发单失败
    EXPECT_EQ(h.long_frozen_yesterday(), 4) << "only the failed leg's freeze may be released";

    // 幂等：重复释放同一个 ref 是无操作（柜台/交易所拒单双路径会各调一次）。
    h.release_freeze("1");
    EXPECT_EQ(h.long_frozen_yesterday(), 4);
}

TEST_F(PositionHoldingTest, PreFreezeKeepsTodayAndYesterdayBucketsIndependent) {
    // AC7 的**判别性**构造：今仓 0、昨仓 5，冻一笔 `CloseToday` 2。
    //
    // 为什么必须这样构造（第一版用「今 3 昨 3 + 平今」是无效构造）：`recompute_frozen` 的
    // 通用平仓桶**先吃今仓、吃不下才溢出到昨仓**。只要今仓还有余量，通用的 `Close` 与
    // 真正的 `CloseToday` 落进同一个桶（都是 frozen_td），两种实现给出完全相同的数字。
    // 把今仓取 0，通用路径才会溢出到昨仓 —— 此时「平今只冻今仓」与「平今冻了昨仓」才分得开。
    seed_side(h, DZ_DIRECTION_LONG, /*volume=*/5, /*yd=*/5);  // 今 0 / 昨 5
    h.apply_pre_freeze(make_close_order("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_TODAY, 2,
                                        0, DZ_ORDER_SUBMITTING));
    EXPECT_EQ(h.long_frozen_today(), 0)
        << "今仓为 0 时可冻量也是 0（夹取后 frozen_td 不得凭空为正）";
    EXPECT_EQ(h.long_frozen_yesterday(), 0)
        << "平今**绝不**能侵占昨仓 —— 通用 Close 会在这里溢出成 2，这正是本断言要分开的";
    EXPECT_EQ(h.long_available_yesterday(), 5) << "yesterday stays fully available";
    EXPECT_EQ(h.long_available_today(), 0);
}

TEST_F(PositionHoldingTest, PreFreezeCloseYesterdayWithNoTodayNeverBleedsIntoToday) {
    // AC7 的另一半：昨仓冻结不得侵占今仓。今 5 / 昨 5，冻 `CloseYesterday` 2 → 只有昨仓动。
    // 若平昨被记成通用 Close，它会先吃今仓（frozen_td 变 2），下面第一条断言就红。
    seed_side(h, DZ_DIRECTION_LONG, /*volume=*/10, /*yd=*/5);  // 今 5 / 昨 5
    h.apply_pre_freeze(make_close_order("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_YESTDAY,
                                        2, 0, DZ_ORDER_SUBMITTING));
    EXPECT_EQ(h.long_frozen_today(), 0)
        << "平昨 must not touch today's bucket (a generic Close would take today first)";
    EXPECT_EQ(h.long_frozen_yesterday(), 2);
    EXPECT_EQ(h.long_available_today(), 5) << "today stays fully available";
    EXPECT_EQ(h.long_available_yesterday(), 3);
}

}  // namespace
