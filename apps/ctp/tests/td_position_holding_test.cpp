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

}  // namespace
