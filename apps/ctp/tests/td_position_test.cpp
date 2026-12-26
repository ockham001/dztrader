#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "td/td_position.h"

using namespace dztrader::ctp;

// #581：终态判定的实现已收敛到 dztrader::order_status.h（单一真相源），
// 命名空间随之从 dztrader::ctp 上移到 dztrader。以下 using 保持既有断言可读。
using dztrader::is_terminal_order_status;
using dztrader::is_unfilled_order_status;

namespace {

ActiveOrderUpdate make_close(const char* ref,
                             DzDirection dir,
                             DzPositionEffect effect,
                             int64_t volume,
                             int64_t traded = 0,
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

DzTradeReport make_trade(DzDirection dir, DzPositionEffect effect, DzVolume volume, double price) {
    DzTradeReport t{};
    t.direction = dir;
    t.position_effect = effect;
    t.volume = volume;
    t.price = price;
    return t;
}

/// 构造「今昨两桶同价」的查询快照（原 4 参兼容重载的测试替代；两套均价都为 price）。
PositionSideSnapshot make_uniform_snapshot(int64_t volume, int64_t yd, double price) {
    PositionSideSnapshot snapshot;
    snapshot.volume = volume;
    snapshot.yd_volume = yd;
    snapshot.today.position_price = price;
    snapshot.today.open_price = price;
    snapshot.yd.position_price = price;
    snapshot.yd.open_price = price;
    return snapshot;
}

}  // namespace

TEST(ParseExchangeIdTest, KnownAndUnknown) {
    EXPECT_EQ(parse_exchange_id("SHFE"), Exchange::SHFE);
    EXPECT_EQ(parse_exchange_id("INE"), Exchange::INE);
    EXPECT_EQ(parse_exchange_id("CFFEX"), Exchange::CFFEX);
    EXPECT_EQ(parse_exchange_id("UNKNOWN"), Exchange::Unknown);
    EXPECT_EQ(parse_exchange_id(""), Exchange::Unknown);
}

TEST(TerminalStatusTest, Classify) {
    EXPECT_TRUE(is_terminal_order_status(DZ_ORDER_ALL_TRADED));
    EXPECT_TRUE(is_terminal_order_status(DZ_ORDER_CANCELLED));
    EXPECT_TRUE(is_terminal_order_status(DZ_ORDER_REJECTED));
    // #581：父单聚合终态（部分成交后全部 leg 结束）。属终态 → 不冻结持仓；不进未成交口径。
    EXPECT_TRUE(is_terminal_order_status(DZ_ORDER_PART_TRADED_CANCELLED));
    EXPECT_FALSE(is_terminal_order_status(DZ_ORDER_NOT_TRADED));
    EXPECT_FALSE(is_terminal_order_status(DZ_ORDER_PART_TRADED));
    EXPECT_FALSE(is_terminal_order_status(DZ_ORDER_SUBMITTING));
    // `UNKNOWN` 两边都不属于（既非终态也不在未成交集合）：判成终态会提前释放冻结 → 超平。
    EXPECT_FALSE(is_terminal_order_status(DZ_ORDER_UNKNOWN));
}

TEST(TerminalStatusTest, TerminalAndUnfilledSetsCoverEveryKnownStatusExhaustively) {
    // **穷举**：每个已知状态都必须至少被两份分类之一覆盖，且两份集合互斥（`UNKNOWN` 除外）。
    // 新增状态枚举值却只改了一处时，这条用例会红——它正是 ADR 0067 决策 7「三份独立副本导致
    // 冻结在重启/重放路径复活」要防的形态在单测层的对应判据。
    constexpr int kAllStatuses[] = {
        DZ_ORDER_SUBMITTING,           DZ_ORDER_NOT_TRADED, DZ_ORDER_PART_TRADED,
        DZ_ORDER_ALL_TRADED,           DZ_ORDER_CANCELLED,  DZ_ORDER_REJECTED,
        DZ_ORDER_PART_TRADED_CANCELLED};
    for (const int raw : kAllStatuses) {
        SCOPED_TRACE(raw);
        const auto status = static_cast<DzOrderStatus>(raw);
        const bool terminal = is_terminal_order_status(status);
        const bool unfilled = is_unfilled_order_status(status);
        EXPECT_NE(terminal, unfilled) << "a known status must be exactly one of terminal/unfilled";
    }
    // `UNKNOWN` 是唯一两边都不属于的取值（柜台给了读不懂的码）。
    EXPECT_FALSE(is_terminal_order_status(DZ_ORDER_UNKNOWN));
    EXPECT_FALSE(is_unfilled_order_status(DZ_ORDER_UNKNOWN));
}

TEST(PositionHoldingQueryTest, ApplyAndNormalize) {
    PositionHolding h{"IF2506", "CFFEX"};
    auto ch = h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(10, 4, 3900.0));
    EXPECT_TRUE(ch.long_changed);
    EXPECT_FALSE(ch.short_changed);
    EXPECT_EQ(h.long_today(), 6);
    EXPECT_EQ(h.long_yesterday(), 4);
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_LONG).price, 3900.0);
    // 幂等: 相同快照无变化
    EXPECT_FALSE(h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(10, 4, 3900.0)).any());
    // yd > volume 归一化
    h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(3, 9, 0.0));
    EXPECT_EQ(h.long_today(), 0);
    EXPECT_EQ(h.long_yesterday(), 3);
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_LONG).price, 0.0);
}

TEST(PositionHoldingTradeTest, OpenWeightedPriceAndSides) {
    PositionHolding h{"IF2506", "CFFEX"};
    EXPECT_TRUE(h.apply_trade(make_trade(DZ_DIRECTION_LONG, DZ_POSITION_EFFECT_OPEN, 2, 3900.0))
                    .long_changed);
    h.apply_trade(make_trade(DZ_DIRECTION_LONG, DZ_POSITION_EFFECT_OPEN, 2, 3910.0));
    EXPECT_EQ(h.long_today(), 4);
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_LONG).price, 3905.0);
    h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_OPEN, 3, 4000.0));
    EXPECT_EQ(h.short_today(), 3);
    EXPECT_EQ(h.short_yesterday(), 0);
}

TEST(PositionHoldingTradeTest, ShfeCloseTodayAndYesterdayFlagsAreHonored) {
    PositionHolding h{"rb2510", "SHFE"};
    h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(5, 3, 3900.0));  // today=2, yd=3
    h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_TODAY, 2, 3950.0));
    EXPECT_EQ(h.long_today(), 0);
    EXPECT_EQ(h.long_yesterday(), 3);
    h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_YESTDAY, 1, 3950.0));
    EXPECT_EQ(h.long_yesterday(), 2);
}

TEST(PositionHoldingTradeTest, NonSplitGenericCloseTakesYesterdayFirst) {
    // 非 SHFE/INE 的通用平仓按交易所「先开先平」扣减：昨仓先于今仓。
    for (const char* exchange_id : {"DCE", "CZCE", "CFFEX", "GFEX"}) {
        SCOPED_TRACE(exchange_id);
        PositionHolding h{"jm2701", exchange_id};
        h.apply_query_side(DZ_DIRECTION_LONG,
                           make_uniform_snapshot(5, 3, 3900.0));  // today=2, yd=3
        h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 4, 3950.0));
        EXPECT_EQ(h.long_today(), 1);
        EXPECT_EQ(h.long_yesterday(), 0);
    }
}

TEST(PositionHoldingTradeTest, NonSplitCloseTodayAndYesterdayAreGenericFifo) {
    // 非 SHFE/INE 交易所把 CloseToday/CloseYesterday 静默转成普通平仓，扣减仍按先昨后今。
    PositionHolding h{"jm2701", "DCE"};
    h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(5, 3, 3900.0));  // today=2, yd=3
    h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_TODAY, 1, 3950.0));
    EXPECT_EQ(h.long_today(), 2);
    EXPECT_EQ(h.long_yesterday(), 2);
    h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_YESTDAY, 1, 3950.0));
    EXPECT_EQ(h.long_today(), 2);
    EXPECT_EQ(h.long_yesterday(), 1);
}

TEST(PositionHoldingTradeTest, DceLive20261225SequenceKeepsTodayOpen) {
    // SimNow 实盘样本（jm2701，2026-12-24 收盘空 15 手全部为昨仓）：
    // 09:14 基准 = 空 15 全昨；14:56 买平 1（通用 Close）、14:58 卖开 1、14:58:38 买平 1。
    // CTP 查询结果 = Position 14 / TodayPosition 1 / 当前昨仓 13；扣减顺序必须是先昨后今。
    PositionHolding h{"jm2701", "DCE"};
    h.apply_query_side(DZ_DIRECTION_SHORT,
                       make_uniform_snapshot(15, 15, 1539.0));  // today=0, yd=15
    h.apply_trade(make_trade(DZ_DIRECTION_LONG, DZ_POSITION_EFFECT_CLOSE, 1, 1534.0));
    EXPECT_EQ(h.short_today(), 0);
    EXPECT_EQ(h.short_yesterday(), 14);
    h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_OPEN, 1, 1536.0));
    EXPECT_EQ(h.short_today(), 1);
    EXPECT_EQ(h.short_yesterday(), 14);
    h.apply_trade(make_trade(DZ_DIRECTION_LONG, DZ_POSITION_EFFECT_CLOSE, 1, 1537.0));
    EXPECT_EQ(h.short_today(), 1);
    EXPECT_EQ(h.short_yesterday(), 13);
    EXPECT_EQ(h.side(DZ_DIRECTION_SHORT).volume(), 14);
}

TEST(PositionHoldingTradeTest, ShfeGenericCloseHitsYesterday) {
    PositionHolding h{"rb2510", "SHFE"};
    h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(5, 3, 3900.0));  // today=2, yd=3
    h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 1, 3950.0));
    EXPECT_EQ(h.long_today(), 2);
    EXPECT_EQ(h.long_yesterday(), 2);
}

TEST(PositionHoldingTradeTest, TradeClampsFrozenUntilOrderUpdate) {
    PositionHolding h{"IF2506", "CFFEX"};
    h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(5, 0, 3900.0));
    h.apply_order(make_close("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 5));
    EXPECT_EQ(h.long_frozen(), 5);
    h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 2, 3950.0));
    EXPECT_EQ(h.long_today(), 3);
    // 夹取后的精确值: 冻结 = min(原冻结 5, 现持仓 3), 可用 = 0
    EXPECT_EQ(h.long_frozen(), 3);
    EXPECT_EQ(h.long_available_today(), 0);
}

TEST(PositionHoldingTradeTest, ShfeGenericCloseBeyondYdClamps) {
    PositionHolding h{"rb2510", "SHFE"};
    h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(5, 3, 3900.0));  // today=2, yd=3
    h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 5, 3950.0));
    EXPECT_EQ(h.long_today(), 2);  // SHFE generic 只平昨, 不溢出到今
    EXPECT_EQ(h.long_yesterday(), 0);
    EXPECT_EQ(h.long_today() + h.long_yesterday(), 2);
}

TEST(PositionHoldingTradeTest, NegativeClampedAndPriceReset) {
    PositionHolding h{"IF2506", "CFFEX"};
    h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(1, 0, 3900.0));
    h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 3, 3950.0));
    EXPECT_EQ(h.long_today(), 0);
    EXPECT_EQ(h.long_yesterday(), 0);
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_LONG).price, 0.0);
}

TEST(PositionHoldingFrozenTest, NonSplitGenericFreezesYesterdayFirst) {
    PositionHolding h{"jm2701", "DCE"};
    h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(5, 3, 3900.0));  // today=2, yd=3
    auto ch = h.rebuild_active_orders({make_close("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE,
                                                  4, 0, DZ_ORDER_NOT_TRADED, "jm2701")});
    EXPECT_TRUE(ch.long_changed);
    EXPECT_EQ(h.long_frozen_yesterday(), 3);
    EXPECT_EQ(h.long_frozen_today(), 1);
    // 撤单释放
    ch = h.apply_order(make_close("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 4, 0,
                                  DZ_ORDER_CANCELLED, "jm2701"));
    EXPECT_TRUE(ch.long_changed);
    EXPECT_EQ(h.long_frozen(), 0);
}

TEST(PositionHoldingFrozenTest, ShfeGenericCloseFreezesYesterdayOnly) {
    PositionHolding h{"rb2510", "SHFE"};
    h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(5, 3, 3900.0));  // today=2, yd=3
    auto ch = h.rebuild_active_orders({make_close("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE,
                                                  2, 0, DZ_ORDER_NOT_TRADED, "rb2510")});
    EXPECT_TRUE(ch.long_changed);
    EXPECT_EQ(h.long_frozen_today(), 0);
    EXPECT_EQ(h.long_frozen_yesterday(), 2);
    EXPECT_EQ(h.long_available_today(), 2);
    EXPECT_EQ(h.long_available_yesterday(), 1);
}

TEST(PositionHoldingFrozenTest, TradeAdjustsRemainingFrozen) {
    PositionHolding h{"IF2506", "CFFEX"};
    h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(5, 0, 3900.0));
    h.apply_order(make_close("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_TODAY, 5));
    EXPECT_EQ(h.long_frozen_today(), 5);
    h.apply_order(make_close("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_TODAY, 5, 2,
                             DZ_ORDER_PART_TRADED));
    EXPECT_EQ(h.long_frozen_today(), 3);
    EXPECT_TRUE(h.apply_order(make_close("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_TODAY, 5,
                                         5, DZ_ORDER_ALL_TRADED))
                    .long_changed);
    EXPECT_EQ(h.long_frozen(), 0);
}

TEST(PositionHoldingFrozenTest, OpenOrderIgnoredAndClamped) {
    PositionHolding h{"IF2506", "CFFEX"};
    h.apply_query_side(DZ_DIRECTION_SHORT, make_uniform_snapshot(1, 0, 3900.0));
    h.apply_order(make_close("1", DZ_DIRECTION_LONG, DZ_POSITION_EFFECT_OPEN, 9));
    EXPECT_EQ(h.long_frozen(), 0);
    h.apply_order(make_close("2", DZ_DIRECTION_LONG, DZ_POSITION_EFFECT_CLOSE_TODAY, 9));
    EXPECT_EQ(h.short_frozen_today(), 1);  // 夹取到持仓
}

TEST(PositionHoldingDaySwitchTest, TodayBecomesYesterdayAndFrozenCleared) {
    PositionHolding h{"IF2506", "CFFEX"};
    h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(5, 1, 3900.0));
    h.apply_order(make_close("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_TODAY, 4));
    auto ch = h.on_day_switch();
    EXPECT_TRUE(ch.long_changed);
    EXPECT_EQ(h.long_today(), 0);
    EXPECT_EQ(h.long_yesterday(), 5);
    EXPECT_EQ(h.long_frozen(), 0);
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_LONG).price, 3900.0);
}

TEST(PositionHoldingFrozenTest, CrossInstrumentIsolation) {
    PositionHolding a{"IF2506", "CFFEX"};
    PositionHolding b{"jm2701", "DCE"};
    a.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(5, 0, 3900.0));
    b.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(5, 0, 3900.0));
    auto other = make_close("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 3, 0,
                            DZ_ORDER_NOT_TRADED, "jm2701");
    EXPECT_FALSE(a.rebuild_active_orders({other}).any());  // 他合约挂单不得污染
    EXPECT_EQ(a.long_frozen(), 0);
    EXPECT_TRUE(b.apply_order(other).long_changed);
    EXPECT_EQ(b.long_frozen(), 3);
}

TEST(PositionHoldingFrozenTest, RebuildIsIdempotent) {
    PositionHolding h{"IF2506", "CFFEX"};
    h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(5, 0, 3900.0));
    std::vector<ActiveOrderUpdate> orders{
        make_close("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 2)};
    EXPECT_TRUE(h.rebuild_active_orders(orders).long_changed);
    EXPECT_FALSE(h.rebuild_active_orders(orders).any());  // 同一快照重复种入不刷帧
}

TEST(PositionHoldingFrozenTest, RebuildRemovesStaleOrders) {
    // 整体重建必须移除快照中已消失的挂单, 否则残留挂单继续冻结持仓.
    PositionHolding h{"IF2506", "CFFEX"};
    h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(10, 0, 3900.0));
    std::vector<ActiveOrderUpdate> two{
        make_close("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 2),
        make_close("2", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 3)};
    EXPECT_TRUE(h.rebuild_active_orders(two).long_changed);
    EXPECT_EQ(h.long_frozen(), 5);

    // 新快照只剩 "2": "1" 的 2 手冻结必须释放
    std::vector<ActiveOrderUpdate> one{
        make_close("2", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 3)};
    EXPECT_TRUE(h.rebuild_active_orders(one).long_changed);
    EXPECT_EQ(h.long_frozen(), 3);
    EXPECT_EQ(h.long_frozen_today(), 3);
    EXPECT_EQ(h.long_available_today(), 7);
}

TEST(PositionHoldingQueryTest, ShrinkClampsFrozen) {
    PositionHolding h{"IF2506", "CFFEX"};
    h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(10, 0, 3900.0));
    h.apply_order(make_close("1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE, 5));
    EXPECT_EQ(h.long_frozen(), 5);
    h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(2, 0, 4000.0));
    // 缩量到 2: 冻结精确夹取为 2, 可用 = 0
    EXPECT_EQ(h.long_frozen(), 2);
    EXPECT_EQ(h.long_available_today(), 0);
}

TEST(PositionHoldingTradeTest, OpenPriceNotDilutedByZeroCost) {
    PositionHolding h{"IF2506", "CFFEX"};
    h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(2, 0, 0.0));  // 异常: cost=0
    h.apply_trade(make_trade(DZ_DIRECTION_LONG, DZ_POSITION_EFFECT_OPEN, 2, 3900.0));
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_LONG).price, 3900.0);
    // open_price 未知时不得用新开仓价回填旧批次（契约：未知不伪造）。
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_LONG).open_price, 0.0);
}

TEST(PositionHoldingTradeTest, UnknownOpenPriceIsNotFabricatedByNewOpen) {
    PositionHolding h{"IF2506", "CFFEX"};
    PositionSideSnapshot snapshot;
    snapshot.volume = 2;
    snapshot.yd_volume = 0;
    snapshot.today.position_price = 3900.0;
    snapshot.today.open_price = 0.0;  // OpenCost 不可用：开仓均价未知
    h.apply_query_side(DZ_DIRECTION_LONG, snapshot);
    h.apply_trade(make_trade(DZ_DIRECTION_LONG, DZ_POSITION_EFFECT_OPEN, 2, 4000.0));
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_LONG).price, 3950.0);
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_LONG).open_price, 0.0);
}

TEST(PositionHoldingInputGuardTest, NetDirectionAndZeroVolumeIgnored) {
    PositionHolding h{"IF2506", "CFFEX"};
    EXPECT_FALSE(
        h.apply_trade(make_trade(DZ_DIRECTION_NET, DZ_POSITION_EFFECT_OPEN, 1, 3900.0)).any());
    EXPECT_FALSE(
        h.apply_trade(make_trade(DZ_DIRECTION_LONG, DZ_POSITION_EFFECT_OPEN, 0, 3900.0)).any());
    EXPECT_FALSE(
        h.apply_order(make_close("1", DZ_DIRECTION_NET, DZ_POSITION_EFFECT_CLOSE, 1)).any());
}

TEST(PositionHoldingInputGuardTest, UnknownPositionEffectDoesNotMovePositions) {
    // 未知开平标志既不能当开仓 (凭空放大敞口) 也不能落进 close_side (平掉对方真实持仓).
    // 先建好双边持仓: 多 5 空 3.
    PositionHolding h{"IF2506", "CFFEX"};
    h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(5, 2, 3900.0));
    h.apply_query_side(DZ_DIRECTION_SHORT, make_uniform_snapshot(3, 3, 3910.0));

    const auto ch =
        h.apply_trade(make_trade(DZ_DIRECTION_LONG, DZ_POSITION_EFFECT_UNKNOWN, 2, 3900.0));
    EXPECT_FALSE(ch.any());
    EXPECT_EQ(h.side(DZ_DIRECTION_LONG).volume(), 5);
    EXPECT_EQ(h.side(DZ_DIRECTION_SHORT).volume(), 3)
        << "an unreadable offset flag must not close the opposite side";

    const auto ch2 =
        h.apply_trade(make_trade(DZ_DIRECTION_LONG, static_cast<DzPositionEffect>(99), 2, 3900.0));
    EXPECT_FALSE(ch2.any());
    EXPECT_EQ(h.side(DZ_DIRECTION_LONG).volume(), 5);
}

TEST(PositionHoldingInputGuardTest, UnknownEffectOrderNeverFreezesAnySide) {
    // 未知开平且未终态: 不得进活动委托表 —— 否则按「非开仓」给对侧记冻结,
    // 等于拿猜测的语义占用可用持仓 (issue #367 审查 F4).
    PositionHolding h{"IF2506", "CFFEX"};
    h.apply_query_side(DZ_DIRECTION_LONG, make_uniform_snapshot(5, 2, 3900.0));
    h.apply_query_side(DZ_DIRECTION_SHORT, make_uniform_snapshot(3, 3, 3910.0));
    ASSERT_EQ(h.long_frozen(), 0);
    ASSERT_EQ(h.short_frozen(), 0);

    const auto ch = h.apply_order(make_close("u1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_UNKNOWN,
                                             4, 0, DZ_ORDER_NOT_TRADED));
    EXPECT_FALSE(ch.any());
    EXPECT_EQ(h.long_frozen(), 0) << "an unreadable offset flag must not freeze the long side";
    EXPECT_EQ(h.short_frozen(), 0);

    // 同一张单后续变成终态时仍要清掉 (状态可读, 不允许残留冻结).
    EXPECT_FALSE(h.apply_order(make_close("u1", DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_UNKNOWN, 4,
                                          0, DZ_ORDER_CANCELLED))
                     .any());
    EXPECT_EQ(h.long_frozen(), 0);
}

// ============================================================================
// 双均价（ADR 0092）：快照分桶 + 日内先开先平扣成本
// ============================================================================

TEST(PositionHoldingDualPriceTest, SnapshotKeepsDistinctPositionAndOpenPricesPerBucket) {
    PositionHolding h{"rb2510", "SHFE"};
    PositionSideSnapshot snapshot;
    snapshot.volume = 5;
    snapshot.yd_volume = 3;
    snapshot.today.position_price = 3900.0;
    snapshot.today.open_price = 3800.0;
    snapshot.yd.position_price = 3500.0;
    snapshot.yd.open_price = 3400.0;

    EXPECT_TRUE(h.apply_query_side(DZ_DIRECTION_LONG, snapshot).long_changed);
    const PositionSide& long_side = h.side(DZ_DIRECTION_LONG);
    EXPECT_DOUBLE_EQ(long_side.price, (2.0 * 3900.0 + 3.0 * 3500.0) / 5.0);
    EXPECT_DOUBLE_EQ(long_side.open_price, (2.0 * 3800.0 + 3.0 * 3400.0) / 5.0);

    // 开仓均价变化也是业务字段变化（即便量、持仓均价不变）→ 必须判 changed。
    snapshot.today.open_price = 3850.0;
    EXPECT_TRUE(h.apply_query_side(DZ_DIRECTION_LONG, snapshot).long_changed);
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_LONG).open_price, (2.0 * 3850.0 + 3.0 * 3400.0) / 5.0);
}

TEST(PositionHoldingDualPriceTest, NonSplitCloseConsumesOldLotsBeforeTodayAndDropsCost) {
    PositionHolding h{"jm2701", "DCE"};
    PositionSideSnapshot snapshot;
    snapshot.volume = 3;
    snapshot.yd_volume = 3;
    snapshot.yd.position_price = 100.0;
    snapshot.yd.open_price = 90.0;
    h.apply_query_side(DZ_DIRECTION_SHORT, snapshot);
    h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_OPEN, 3, 200.0));

    // 先平 2 手：非 SHFE/INE 先扣昨仓，昨仓剩 1 手 @100/90 + 今仓 3 手 @200/200。
    h.apply_trade(make_trade(DZ_DIRECTION_LONG, DZ_POSITION_EFFECT_CLOSE, 2, 0.0));
    EXPECT_EQ(h.short_yesterday(), 1);
    EXPECT_EQ(h.short_today(), 3);
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_SHORT).price, (1.0 * 100.0 + 3.0 * 200.0) / 4.0);
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_SHORT).open_price, (1.0 * 90.0 + 3.0 * 200.0) / 4.0);

    // 再平 2 手：昨仓 1 手耗尽后溢至今仓，剩 2 手今仓 @200/200。
    h.apply_trade(make_trade(DZ_DIRECTION_LONG, DZ_POSITION_EFFECT_CLOSE, 2, 0.0));
    EXPECT_EQ(h.short_yesterday(), 0);
    EXPECT_EQ(h.short_today(), 2);
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_SHORT).price, 200.0);
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_SHORT).open_price, 200.0);
}

TEST(PositionHoldingDualPriceTest, TodayCloseUsesFifoLotPricesNotAverage) {
    // 快期真实的 jm2701 场景：今仓先开 13 手 @1546、1 手 @1545、1 手 @1544、1 手 @1544.5；
    // 先平 7 手按先开先平消费掉 7 手 @1546，剩余 9 手均价 = 1545.5（不是全部开仓均价
    // 1545.94，也不是平仓后仍保持原加权的值）。两套均价对今仓同为剩余开仓价均值。
    PositionHolding h{"jm2701", "DCE"};
    h.apply_query_side(DZ_DIRECTION_SHORT, PositionSideSnapshot{});
    h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_OPEN, 13, 1546.0));
    h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_OPEN, 1, 1545.0));
    h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_OPEN, 1, 1544.0));
    h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_OPEN, 1, 1544.5));
    h.apply_trade(make_trade(DZ_DIRECTION_LONG, DZ_POSITION_EFFECT_CLOSE, 7, 0.0));

    EXPECT_EQ(h.short_today(), 9);
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_SHORT).price, 1545.5);
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_SHORT).open_price, 1545.5);
}

TEST(PositionHoldingDualPriceTest, ShfeCloseTodayAndCloseYesterdayConsumeTheirOwnBuckets) {
    PositionHolding h{"rb2510", "SHFE"};
    PositionSideSnapshot snapshot;
    snapshot.volume = 5;
    snapshot.yd_volume = 3;
    snapshot.today.position_price = 3900.0;
    snapshot.today.open_price = 3800.0;
    snapshot.yd.position_price = 3500.0;
    snapshot.yd.open_price = 3400.0;
    h.apply_query_side(DZ_DIRECTION_LONG, snapshot);

    h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_TODAY, 1, 0.0));
    EXPECT_EQ(h.long_today(), 1);
    EXPECT_EQ(h.long_yesterday(), 3);
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_LONG).price, (1.0 * 3900.0 + 3.0 * 3500.0) / 4.0);
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_LONG).open_price, (1.0 * 3800.0 + 3.0 * 3400.0) / 4.0);

    h.apply_trade(make_trade(DZ_DIRECTION_SHORT, DZ_POSITION_EFFECT_CLOSE_YESTDAY, 2, 0.0));
    EXPECT_EQ(h.long_today(), 1);
    EXPECT_EQ(h.long_yesterday(), 1);
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_LONG).price, (3900.0 + 3500.0) / 2.0);
    EXPECT_DOUBLE_EQ(h.side(DZ_DIRECTION_LONG).open_price, (3800.0 + 3400.0) / 2.0);
}
