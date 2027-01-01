/**
 * @file td_risk_gate_test.cpp
 * @brief 下单指令检查（合规 §5.4.1）与三层配置阈值的**纯函数**判据（#584）。
 *
 * 分工（与 `td_place_order_validation_test` 的边界）：
 * - 本文件钉「给定一份检查上下文，这笔委托该不该被拒、拒在哪条规则上」。规则的边界值、
 *   「阈值默认 0 = 不检查」、市价单用哪个手数字段、配置阈值与合约上限取更严者——这些
 *   全是纯判定，不需要会话。
 * - 「`risk_control_enabled` 真的从配置经拍平接到这里、拒单真的落成 RISK_REJECT 帧 +
 *   Rejected 回报、风控关闭时四条正确性防线仍生效」在 `td_place_order_validation_test`
 *   的会话级用例里断言——纯函数测试证明不了接线。
 *
 * 判据来源：ADR 0070（合规风控决策 2/9/10）、ADR 0068 决策 9（`risk_enabled` 是
 * `risk_control_enabled` 经拍平的有效值；所有阈值默认 0 = 不检查）、
 * 契约 td-config §2.3.1（`max_order_volume` / `max_order_value` 语义）。
 */

#include "td/td_risk_gate.h"

#include <limits>

#include <gtest/gtest.h>

using namespace dztrader::ctp;

namespace {

/// 辅助: 构造一个最小可用的 dztrader::OrderReq（合法限价开仓多单）。
dztrader::OrderReq make_req(double price,
                            dztrader::Volume volume,
                            dztrader::PriceType price_type = dztrader::PriceType::Limit) {
    dztrader::OrderReq r{};
    r.price = price;
    r.volume = volume;
    r.price_type = price_type;
    r.direction = dztrader::Direction::Long;
    return r;
}

/// 默认上下文 = 风控开启但**所有阈值未配置**（0 = 不检查），价格与乘数也未知。
RiskContext empty_rules() {
    RiskContext ctx;
    ctx.enabled = true;
    return ctx;
}

/// price_tick 规则的判定入口: 只打开 tick 检查, 返回该价格是否通过
bool tick_check_passes(double price, double tick) {
    RiskContext ctx = empty_rules();
    ctx.price_tick = tick;
    return !check_order_risk(make_req(price, 1), ctx).has_value();
}

}  // namespace

// ============================================================================
// 开关（ADR 0070 决策 2/9）：关闭时**所有**拦截规则一条分支跳过
// ============================================================================

TEST(RiskOrderCheckTest, DisabledSkipsEveryRule) {
    // 所有规则同时违规：价格不在网格上、手数超配置上限、手数超合约上限、金额超上限。
    RiskContext ctx;
    ctx.enabled = false;
    ctx.price_tick = 0.2;
    ctx.volume_multiple = 300.0;
    ctx.max_order_volume = 1;
    ctx.max_order_value = 1.0;
    ctx.max_limit_order_volume = 1;
    ctx.max_market_order_volume = 1;
    EXPECT_FALSE(check_order_risk(make_req(3900.05, 999), ctx).has_value())
        << "the switch must short-circuit every interception rule";
}

TEST(RiskOrderCheckTest, EnabledWithNoThresholdsPassesEverything) {
    // AC「所有阈值默认 0 = 不检查；未配置时不产生任何拒单」：风控开着、阈值全 0，
    // 一笔巨量且价格未配置 tick 的委托也必须放行。若实现者把「没配置」映射成非零默认，
    // 这条立刻红——那正是上线即对所有账户拒单的形态。
    RiskContext ctx = empty_rules();
    EXPECT_FALSE(check_order_risk(make_req(1e9, std::numeric_limits<dztrader::Volume>::max()), ctx)
                     .has_value());
}

// ============================================================================
// 规则 1: 价格是 price_tick 整数倍（合规 §5.4.1 测试点 2）
// ============================================================================

TEST(RiskOrderCheckTest, PriceTickAligned) {
    RiskContext ctx = empty_rules();
    ctx.price_tick = 0.1;
    EXPECT_FALSE(check_order_risk(make_req(100.1, 10), ctx).has_value());
    EXPECT_FALSE(check_order_risk(make_req(100.0, 10), ctx).has_value());
}

TEST(RiskOrderCheckTest, PriceTickNotAligned) {
    RiskContext ctx = empty_rules();
    ctx.price_tick = 0.1;
    const auto r = check_order_risk(make_req(100.05, 10), ctx);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->rule_name, "price_tick");
}

TEST(RiskOrderCheckTest, PriceTickZeroSkipsCheck) {
    // 柜台未提供 PriceTick（0）= 不检查，不得把每笔单都当成「不在网格上」拒掉。
    RiskContext ctx = empty_rules();
    ctx.price_tick = 0.0;
    EXPECT_FALSE(check_order_risk(make_req(100.05, 10), ctx).has_value());
}

// ============================================================================
// price_tick 浮点容差 (#577)
//
// 旧判据把 1e-9 绝对容差施加在 price/tick 的比率空间, 换算回价格空间后等效容差
// 随 ratio 增大而收紧, 合法价被误拒 (机制与失效边界见 td_price_tolerance.h)。
// 容差改到价格空间后 (与均价未变判定共用 prices_within_tolerance), 下列用例同时
// 锁定「合法价不误拒」与「真非法价仍拒」。
// ============================================================================

TEST(RiskOrderCheckPriceTickTest, KnownFalseRejectsAreAccepted) {
    // #577 正文的两个已知误拒样本 (旧判据 ratio≈10000 时 |ratio-round|≈1.4e-9 > 1e-9)
    EXPECT_TRUE(tick_check_passes(100.00000000001425, 0.01));
    EXPECT_TRUE(tick_check_passes(2000.0000000003176, 0.20));
}

TEST(RiskOrderCheckPriceTickTest, NonMultiplesAreRejected) {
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
        RiskContext ctx = empty_rules();
        ctx.price_tick = c.tick;
        const auto r = check_order_risk(make_req(c.price, 1), ctx);
        ASSERT_TRUE(r.has_value()) << "price=" << c.price << " tick=" << c.tick;
        EXPECT_EQ(r->rule_name, "price_tick") << "price=" << c.price << " tick=" << c.tick;
    }
}

TEST(RiskOrderCheckPriceTickTest, ExactTickMultiplesAreAccepted) {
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

TEST(RiskOrderCheckPriceTickTest, AccumulatedFloatMultiplesAreAccepted) {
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

TEST(RiskOrderCheckPriceTickTest, NonFiniteOrOverflowingPriceIsRejected) {
    // NaN / ±inf 与 price/tick 超出 llround 定义域的异常输入按非法处理 (不发错单)
    EXPECT_FALSE(tick_check_passes(std::numeric_limits<double>::quiet_NaN(), 0.01));
    EXPECT_FALSE(tick_check_passes(std::numeric_limits<double>::infinity(), 0.01));
    EXPECT_FALSE(tick_check_passes(-std::numeric_limits<double>::infinity(), 0.01));
    EXPECT_FALSE(tick_check_passes(1e300, 0.01));  // ratio 1e302 > LLONG_MAX
}

// ============================================================================
// 规则 2: 单笔手数上限（合规 §5.4.1 测试点 3）
//
// 两个来源表达**同一件事**（这笔委托的手数不能超过 X），取更严者：
// - 配置层 `ResolvedRules::max_order_volume`（三层可覆盖，0 = 不检查）；
// - 合约层 `MaxLimitOrderVolume` / `MaxMarketOrderVolume`（柜台/交易所硬上限，
//   <= 0 = 柜台未提供）。
// 合成一条规则而不是两条同名判定：两条并行实现必然漂移，且「哪个来源更严」没有
// 业务意义——超了就是超了（ADR 0068 决策 9 的「所有阈值」口径）。
// ============================================================================

TEST(RiskOrderCheckTest, MaxOrderVolumeFromConfig) {
    RiskContext ctx = empty_rules();
    ctx.max_order_volume = 100;
    EXPECT_FALSE(check_order_risk(make_req(100.0, 100), ctx).has_value())
        << "boundary (volume == limit) must pass";
    const auto r = check_order_risk(make_req(100.0, 101), ctx);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->rule_name, "max_order_volume");
}

TEST(RiskOrderCheckTest, MaxOrderVolumeFromInstrumentLimitUsesLimitField) {
    // 限价 / FAK / FOK 走柜台 `MaxLimitOrderVolume`。
    RiskContext ctx = empty_rules();
    ctx.max_limit_order_volume = 500;
    ctx.max_market_order_volume = 600;
    EXPECT_FALSE(
        check_order_risk(make_req(100.0, 500, dztrader::PriceType::Limit), ctx).has_value());
    const auto r = check_order_risk(make_req(100.0, 501, dztrader::PriceType::Limit), ctx);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->rule_name, "max_order_volume");

    for (dztrader::PriceType pt : {dztrader::PriceType::Fak, dztrader::PriceType::Fok}) {
        EXPECT_FALSE(check_order_risk(make_req(100.0, 500, pt), ctx).has_value())
            << "price_type=" << static_cast<int>(pt);
        EXPECT_TRUE(check_order_risk(make_req(100.0, 501, pt), ctx).has_value())
            << "FAK/FOK are limit-priced orders and must use MaxLimitOrderVolume";
    }
}

TEST(RiskOrderCheckTest, MaxOrderVolumeFromInstrumentLimitUsesMarketField) {
    // 市价单走柜台 `MaxMarketOrderVolume`——用错字段会让「限价 500、市价 600」的合约
    // 在市价单 501~600 手时被误拒（或者 601 手被放过去）。
    RiskContext ctx = empty_rules();
    ctx.max_limit_order_volume = 500;
    ctx.max_market_order_volume = 600;
    EXPECT_FALSE(
        check_order_risk(make_req(0.0, 600, dztrader::PriceType::Market), ctx).has_value());
    const auto r = check_order_risk(make_req(0.0, 601, dztrader::PriceType::Market), ctx);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->rule_name, "max_order_volume");
}

TEST(RiskOrderCheckTest, MaxOrderVolumeTakesStricterSource) {
    // 配置阈值比合约上限更严 → 按配置拒；配置比合约宽松 → 按合约拒。两个方向各一例，
    // 只测一个方向的话「取更严者」退化成「配置覆盖合约」（或反之）也照样绿。
    RiskContext strict_config = empty_rules();
    strict_config.max_order_volume = 5;
    strict_config.max_limit_order_volume = 500;
    EXPECT_FALSE(check_order_risk(make_req(100.0, 5), strict_config).has_value());
    EXPECT_TRUE(check_order_risk(make_req(100.0, 6), strict_config).has_value());

    RiskContext strict_instrument = empty_rules();
    strict_instrument.max_order_volume = 900;
    strict_instrument.max_limit_order_volume = 10;
    EXPECT_FALSE(check_order_risk(make_req(100.0, 10), strict_instrument).has_value());
    EXPECT_TRUE(check_order_risk(make_req(100.0, 11), strict_instrument).has_value());
}

TEST(RiskOrderCheckTest, MaxOrderVolumeZeroSourcesSkipCheck) {
    // 两个来源都「未配置 / 柜台未提供」→ 不检查（AC：未配置时不产生任何拒单）。
    RiskContext ctx = empty_rules();
    ctx.max_order_volume = 0;
    ctx.max_limit_order_volume = 0;
    ctx.max_market_order_volume = 0;
    EXPECT_FALSE(check_order_risk(make_req(100.0, 999999), ctx).has_value());
    EXPECT_FALSE(
        check_order_risk(make_req(0.0, 999999, dztrader::PriceType::Market), ctx).has_value());
}

TEST(RiskOrderCheckTest, MaxOrderVolumeNegativeInstrumentFieldSkipsCheck) {
    // `InstrumentBrief` 的四个下单量字段约定 `<= 0 = 柜台未提供`（#578）。负数当「有上限」
    // 会让**每一笔**单被拒——比误放一笔更严重，因此显式钉住。
    RiskContext ctx = empty_rules();
    ctx.max_limit_order_volume = -1;
    ctx.max_market_order_volume = -1;
    EXPECT_FALSE(check_order_risk(make_req(100.0, 999999), ctx).has_value());
}

// ============================================================================
// 规则 3: 单笔金额上限（配置层 `max_order_value`，0 = 不检查）
// ============================================================================

TEST(RiskOrderCheckTest, MaxOrderValueFromConfig) {
    RiskContext ctx = empty_rules();
    ctx.max_order_value = 100.0;
    ctx.volume_multiple = 1.0;
    // 100 手 × 价格 1 × 乘数 1 = 100 = 上限 → 通过（判据是「超过」而非「达到」）
    EXPECT_FALSE(check_order_risk(make_req(1.0, 100), ctx).has_value());
    const auto r = check_order_risk(make_req(1.0, 101), ctx);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->rule_name, "max_order_value");
}

TEST(RiskOrderCheckTest, MaxOrderValueUsesVolumeMultiple) {
    // 金额 = 手数 × 价格 × 合约乘数：漏乘乘数会让股指这类大乘数合约的门槛差 300 倍。
    RiskContext ctx = empty_rules();
    ctx.max_order_value = 1'000'000.0;
    ctx.volume_multiple = 300.0;
    // 2 手 × 3900 点 × 300 = 2,340,000 > 1,000,000 → 拒
    const auto r = check_order_risk(make_req(3900.0, 2), ctx);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->rule_name, "max_order_value");
    // 1 手 × 3900 × 300 = 1,170,000 > 1,000,000 → 拒（同一合约上 1 手也超）
    EXPECT_TRUE(check_order_risk(make_req(3900.0, 1), ctx).has_value());
    // 0 手不在本层语义内（规划层拒 <= 0），这里只证明阈值确实按乘数放大
    ctx.max_order_value = 1'200'000.0;
    EXPECT_FALSE(check_order_risk(make_req(3900.0, 1), ctx).has_value());
}

TEST(RiskOrderCheckTest, MaxOrderValueZeroSkipsCheck) {
    RiskContext ctx = empty_rules();
    ctx.max_order_value = 0.0;
    ctx.volume_multiple = 300.0;
    EXPECT_FALSE(check_order_risk(make_req(3900.0, 999999), ctx).has_value());
}

TEST(RiskOrderCheckTest, MaxOrderValueSkipsMarketOrders) {
    // 市价单在发单前无法确定金额（CTP AnyPrice 忽略 price，成交价未知）。这是「市价单放行」
    // 的**显式**选择，而不是漏判：市价单的敞口由手数上限兜底（该规则对市价单生效）。
    //
    // 用例刻意用**非零 price**：若删掉「市价单跳过金额规则」的守卫，金额 =
    // 100 × 3900 × 300 = 1.17e8 > 1.0 会立刻拒单，这条就红。用 price=0 构造时金额恒为 0，
    // 守卫删掉也照绿——那是恒真断言（review finding）。
    RiskContext ctx = empty_rules();
    ctx.max_order_value = 1.0;
    ctx.volume_multiple = 300.0;
    EXPECT_FALSE(
        check_order_risk(make_req(3900.0, 100, dztrader::PriceType::Market), ctx).has_value())
        << "a market order has no pre-trade amount; the volume rule is its backstop";
    // 但市价单的手数上限仍生效（同一上下文里把手数上限配上）
    ctx.max_market_order_volume = 10;
    const auto r = check_order_risk(make_req(3900.0, 11, dztrader::PriceType::Market), ctx);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->rule_name, "max_order_volume");
}

TEST(RiskOrderCheckTest, MaxOrderValueSkipsWhenVolumeMultipleUnknown) {
    // 合约乘数未装载（0）时算不出金额：不得把每一笔都判成「金额超限」。
    RiskContext ctx = empty_rules();
    ctx.max_order_value = 1.0;
    ctx.volume_multiple = 0.0;
    EXPECT_FALSE(check_order_risk(make_req(3900.0, 999999), ctx).has_value());
}

// ============================================================================
// 原因面：三条规则的名字必须互不相同（拒单可区分，AC「拒单原因可区分」）
// ============================================================================

TEST(RiskOrderCheckTest, RuleNamesAreDistinct) {
    RiskContext tick_ctx = empty_rules();
    tick_ctx.price_tick = 0.2;
    const auto tick = check_order_risk(make_req(3900.05, 1), tick_ctx);
    ASSERT_TRUE(tick.has_value());

    RiskContext volume_ctx = empty_rules();
    volume_ctx.max_order_volume = 1;
    const auto volume = check_order_risk(make_req(3900.0, 2), volume_ctx);
    ASSERT_TRUE(volume.has_value());

    RiskContext value_ctx = empty_rules();
    value_ctx.max_order_value = 1.0;
    value_ctx.volume_multiple = 1.0;
    const auto value = check_order_risk(make_req(3900.0, 2), value_ctx);
    ASSERT_TRUE(value.has_value());

    EXPECT_NE(tick->rule_name, volume->rule_name);
    EXPECT_NE(tick->rule_name, value->rule_name);
    EXPECT_NE(volume->rule_name, value->rule_name);
    for (const RiskRejectInfo* r : {&*tick, &*volume, &*value}) {
        EXPECT_FALSE(r->reason.empty()) << "rule=" << r->rule_name;
    }
}
