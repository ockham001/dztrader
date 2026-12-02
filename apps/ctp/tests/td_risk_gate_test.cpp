#include "td/td_risk_gate.h"

#include <limits>

#include <gtest/gtest.h>

using namespace dztrader::ctp;

namespace {

/// 辅助: 构造一个最小可用的 DzOrderReq
DzOrderReq make_req(double price, DzVolume volume, DzDirection dir = DZ_DIRECTION_LONG) {
    DzOrderReq r{};
    r.price = price;
    r.volume = volume;
    r.direction = dir;
    return r;
}

/// price_tick 规则的判定入口: 只打开 tick 检查, 返回该价格是否通过
bool tick_check_passes(double price, double tick) {
    RiskConfig cfg;
    cfg.check_price_tick = true;
    RiskGate g(true, cfg);
    AccountContext ctx;
    ctx.price_tick = tick;
    return !g.check_order(make_req(price, 1), ctx).has_value();
}

}  // namespace

// ============================================================================
// enabled / set_enabled
// ============================================================================

TEST(RiskGateTest, DisabledReturnsNullopt) {
    RiskGate g(false);
    AccountContext ctx;
    EXPECT_FALSE(g.check_order(make_req(100.0, 10), ctx).has_value());
}

TEST(RiskGateTest, EnabledReturnsNulloptWhenNoViolation) {
    RiskConfig cfg;
    cfg.max_order_volume = 100;
    RiskGate g(true, cfg);
    AccountContext ctx;
    ctx.price_tick = 0.1;
    EXPECT_FALSE(g.check_order(make_req(100.0, 10), ctx).has_value());
}

TEST(RiskGateTest, SetEnabledToggle) {
    RiskConfig cfg;
    cfg.max_order_volume = 100;
    RiskGate g(false, cfg);
    AccountContext ctx;
    EXPECT_FALSE(g.enabled());
    EXPECT_FALSE(g.check_order(make_req(100.0, 999), ctx).has_value());

    g.set_enabled(true);
    EXPECT_TRUE(g.enabled());
    EXPECT_TRUE(g.check_order(make_req(100.0, 999), ctx).has_value());

    g.set_enabled(false);
    EXPECT_FALSE(g.enabled());
    EXPECT_FALSE(g.check_order(make_req(100.0, 999), ctx).has_value());
}

// ============================================================================
// max_order_volume
// ============================================================================

TEST(RiskGateTest, MaxOrderVolumeExceeded) {
    RiskConfig cfg;
    cfg.max_order_volume = 100;
    RiskGate g(true, cfg);
    AccountContext ctx;
    auto r = g.check_order(make_req(100.0, 101), ctx);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->rule_name, "max_order_volume");
}

TEST(RiskGateTest, MaxOrderVolumeBoundary) {
    RiskConfig cfg;
    cfg.max_order_volume = 100;
    RiskGate g(true, cfg);
    AccountContext ctx;
    // 等于上限应该通过
    EXPECT_FALSE(g.check_order(make_req(100.0, 100), ctx).has_value());
}

TEST(RiskGateTest, MaxOrderVolumeZeroSkipsCheck) {
    RiskConfig cfg;
    cfg.max_order_volume = 0;  // 不检查
    RiskGate g(true, cfg);
    AccountContext ctx;
    EXPECT_FALSE(g.check_order(make_req(100.0, 999999), ctx).has_value());
}

// ============================================================================
// price_tick
// ============================================================================

TEST(RiskGateTest, PriceTickAligned) {
    RiskConfig cfg;
    cfg.check_price_tick = true;
    RiskGate g(true, cfg);
    AccountContext ctx;
    ctx.price_tick = 0.1;
    EXPECT_FALSE(g.check_order(make_req(100.1, 10), ctx).has_value());
    EXPECT_FALSE(g.check_order(make_req(100.0, 10), ctx).has_value());
}

TEST(RiskGateTest, PriceTickNotAligned) {
    RiskConfig cfg;
    cfg.check_price_tick = true;
    RiskGate g(true, cfg);
    AccountContext ctx;
    ctx.price_tick = 0.1;
    auto r = g.check_order(make_req(100.05, 10), ctx);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->rule_name, "price_tick");
}

TEST(RiskGateTest, PriceTickZeroSkipsCheck) {
    RiskConfig cfg;
    cfg.check_price_tick = true;
    RiskGate g(true, cfg);
    AccountContext ctx;
    ctx.price_tick = 0.0;  // 不检查
    EXPECT_FALSE(g.check_order(make_req(100.05, 10), ctx).has_value());
}

TEST(RiskGateTest, PriceTickCheckDisabled) {
    RiskConfig cfg;
    cfg.check_price_tick = false;  // 关闭检查
    RiskGate g(true, cfg);
    AccountContext ctx;
    ctx.price_tick = 0.1;
    EXPECT_FALSE(g.check_order(make_req(100.05, 10), ctx).has_value());
}

// ============================================================================
// price_tick 浮点容差 (#577)
//
// 旧判据把 1e-9 绝对容差施加在 price/tick 的比率空间, 换算回价格空间后等效容差
// 随 ratio 增大而收紧, 合法价被误拒 (机制与失效边界见 td_price_tolerance.h)。
// 容差改到价格空间后 (与均价未变判定共用 prices_within_tolerance), 下列用例同时
// 锁定「合法价不误拒」与「真非法价仍拒」。
// ============================================================================

TEST(RiskGatePriceTickTest, KnownFalseRejectsAreAccepted) {
    // #577 正文的两个已知误拒样本 (旧判据 ratio≈10000 时 |ratio-round|≈1.4e-9 > 1e-9)
    EXPECT_TRUE(tick_check_passes(100.00000000001425, 0.01));
    EXPECT_TRUE(tick_check_passes(2000.0000000003176, 0.20));
}

TEST(RiskGatePriceTickTest, NonMultiplesAreRejected) {
    struct Case {
        double price;
        double tick;
    };
    // 不在网格上的价格 (含半个 tick、1 个 tick 的偏差、负价, 以及只差 1e-9 的紧邻偏差)
    const Case cases[] = {
        {100.01, 0.02},         // ratio 5000.5
        {3501.23, 0.2},         // ratio 17506.15
        {0.005, 0.01},          // 半个 tick
        {3900.3, 0.5},          // 0.3 不是 0.5 的整数倍
        {-100.01, 0.02},        // 负价同样要落在网格上 (WTI 2020 出现过负价)
        {100.000000001, 0.01},  // 偏离 1e-9, 是容差 1e-10 的 10 倍: 容差不得放宽到吞掉真实偏差
    };
    for (const auto& c : cases) {
        RiskConfig cfg;
        cfg.check_price_tick = true;
        RiskGate g(true, cfg);
        AccountContext ctx;
        ctx.price_tick = c.tick;
        const auto r = g.check_order(make_req(c.price, 1), ctx);
        ASSERT_TRUE(r.has_value()) << "price=" << c.price << " tick=" << c.tick;
        EXPECT_EQ(r->rule_name, "price_tick") << "price=" << c.price << " tick=" << c.tick;
    }
}

TEST(RiskGatePriceTickTest, ExactTickMultiplesAreAccepted) {
    // 穷举常见 tick 档位 × 多个量级的整数倍: n*tick 的双精度舍入不得让「恰好在网格上」被拒
    constexpr double kTicks[] = {0.001, 0.002, 0.005, 0.01, 0.02, 0.05, 0.1,  0.2,
                                 0.5,   1.0,   2.0,   5.0,  10.0, 20.0, 50.0, 100.0};
    constexpr double kMultiples[] = {1.0, 2.0, 3.0, 7.0, 10.0, 100.0, 1000.0, 10000.0, 100000.0};
    for (double tick : kTicks) {
        for (double n : kMultiples) {
            const double price = n * tick;
            EXPECT_TRUE(tick_check_passes(price, tick))
                << "price=" << price << " tick=" << tick << " n=" << n;
        }
    }
}

TEST(RiskGatePriceTickTest, AccumulatedFloatMultiplesAreAccepted) {
    // 策略侧常见的「逐 tick 累加」构造 (20000 次): 累加尾差不得让合法价被拒
    constexpr double kTicks[] = {0.001, 0.002, 0.005, 0.01, 0.02, 0.05, 0.1, 0.2};
    for (double tick : kTicks) {
        double price = 0.0;
        for (int i = 0; i < 20000; ++i) {
            price += tick;
        }
        EXPECT_TRUE(tick_check_passes(price, tick)) << "price=" << price << " tick=" << tick;
    }
}

TEST(RiskGatePriceTickTest, NonFiniteOrOverflowingPriceIsRejected) {
    // NaN / ±inf 与 price/tick 超出 llround 定义域的异常输入按非法处理 (不发错单)
    EXPECT_FALSE(tick_check_passes(std::numeric_limits<double>::quiet_NaN(), 0.01));
    EXPECT_FALSE(tick_check_passes(std::numeric_limits<double>::infinity(), 0.01));
    EXPECT_FALSE(tick_check_passes(-std::numeric_limits<double>::infinity(), 0.01));
    EXPECT_FALSE(tick_check_passes(1e300, 0.01));  // ratio 1e302 > LLONG_MAX
}

// ============================================================================
// check_cancel (当前总是通过)
// ============================================================================

TEST(RiskGateTest, CheckCancelAlwaysPass) {
    RiskGate g(true);
    AccountContext ctx;
    DzOrderReq r{};
    EXPECT_FALSE(g.check_cancel(r, ctx).has_value());
}
