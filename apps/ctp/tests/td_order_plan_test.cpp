/**
 * @file td_order_plan_test.cpp
 * @brief 拆单规划纯函数 `plan_order` 的判据（#576 / ADR 0069）。
 *
 * 分工（为什么单独成目标）：
 * - `td_ctp_mapping_test` 钉 `to_input_order_field` 的字段映射；本目标钉「规划出几笔、每笔
 *   什么开平/方向/量/价」与拒单原因面。发单层（`place_order`）只留一条集成用例证明
 *   「规划结果真的发出去了」（见 `td_place_order_validation_test`）。
 * - AUTO 完整拆单（四种顺序 × 今昨 × 补开仓 × 父单聚合）已在本文件（#581）：显式开平标志
 *   直通 + AUTO 多 leg 解析（默认顺序表方向、非拆分合约塌缩、补开仓、市价单）+ 原因面可区分
 *   （fail-closed 四类各一条）。父单聚合的**转移函数**单独在 `td_parent_order_test.cpp`。
 *
 * **手工变异基线**（本仓 C++ 侧无变异测试工具 —— `scripts/mutation_probe.py` 只驱动前端
 * vitest，#576 验收要求的替代手段就是手工构造「已知错误版本」并确认本目标能区分）：
 * 1) 把显式 leg 的开平改成固定值 `dztrader::PositionEffect::Close`（模拟「兜底成某个开平」）→
 *    实测 3 例红：`ExplicitOffsetsPassThroughAsSingleLeg` /
 *    `ExplicitLegYieldsSameCombOffsetFlagAsRequest` / `ExplicitPassthroughIgnoresAutoRules`。
 * 2) 删掉 `is_valid_auto_sequence` 的「必须以开仓结尾」判据 → 实测 2 例红：
 *    `AutoSequenceValidationTable` / `AutoRejectsInvalidSequencesBeforePlanning`。
 * 3) 删掉 `is_valid_auto_sequence` 的重复元素检测 → 实测 2 例红（同上两例）。
 * 每次变异都只改 `td_order_plan.cpp`、重建后跑本目标，确认红后还原（未提交任何变异版本）。
 * 另外两个纯函数的判别力验证：状态融合由 #581 在其票内做同样形态验证；tick 判定已在 #577
 * 用「已知误拒点 + 真非法价」双向样本钉住。
 */

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <set>
#include <string>
#include <utility>

#include <magic_enum/magic_enum.hpp>

#include <dztrader/core/core_struct.h>
#include <dztrader/types.h>

#include "td/td_ctp_mapping.h"
#include "td/td_order_plan.h"
#include "td/td_position.h"  // PositionHolding（AUTO 单 leg 用例构造今昨持仓）

namespace dztrader::ctp {
namespace {

// ============================================================================
// 夹具工具
// ============================================================================

/// 显式开平标志 → 期望的 CTP `CombOffsetFlag[0]`（唯一映射来源是 `to_input_order_field`）。
constexpr std::array<std::pair<dztrader::PositionEffect, char>, 4> kExplicitCases = {{
    {dztrader::PositionEffect::Open, THOST_FTDC_OF_Open},
    {dztrader::PositionEffect::Close, THOST_FTDC_OF_Close},
    {dztrader::PositionEffect::CloseToday, THOST_FTDC_OF_CloseToday},
    {dztrader::PositionEffect::CloseYesterday, THOST_FTDC_OF_CloseYesterday},
}};

OrderBuildContext make_build_ctx() {
    OrderBuildContext ctx{};
    ctx.account_id = "acc1";
    ctx.order_ref = 1;
    ctx.request_id = 2;
    ctx.exchange_id = "SHFE";
    return ctx;
}

dztrader::OrderReq make_req(dztrader::PositionEffect effect,
                            dztrader::Direction direction = dztrader::Direction::Short,
                            dztrader::Volume volume = 3,
                            double price = 3500.0) {
    dztrader::OrderReq req{};
    req.order_id = 7;
    std::strcpy(req.strategy_id, "strat1");
    std::strcpy(req.account_id, "acc1");
    std::strcpy(req.instrument_id, "rb2510");
    req.price = price;
    req.volume = volume;
    req.direction = direction;
    req.price_type = dztrader::PriceType::Limit;
    req.position_effect = effect;
    return req;
}

AutoSequence sequence(std::initializer_list<dztrader::PositionEffect> effects) {
    AutoSequence seq{};
    for (dztrader::PositionEffect effect : effects) {
        seq.elements[seq.size] = effect;
        ++seq.size;
    }
    return seq;
}

OrderPlanRules rules_with(std::initializer_list<dztrader::PositionEffect> effects) {
    OrderPlanRules rules;
    rules.auto_sequence = sequence(effects);
    return rules;
}

int error_of(const OrderPlan& plan) { return static_cast<int>(plan.plan_error); }

// ============================================================================
// 显式开平标志：直通单 leg（本票唯一能工作的情形）
// ============================================================================

TEST(OrderPlanTest, ExplicitOffsetsPassThroughAsSingleLeg) {
    for (const auto& explicit_case : kExplicitCases) {
        const dztrader::PositionEffect effect = explicit_case.first;
        SCOPED_TRACE(static_cast<int>(effect));
        const dztrader::OrderReq req = make_req(effect, dztrader::Direction::Short, /*volume=*/3,
                                                /*price=*/3500.0);
        const OrderPlan plan = plan_order(req, /*holding=*/nullptr, OrderPlanRules{});

        ASSERT_EQ(error_of(plan), static_cast<int>(PlanError::None));
        ASSERT_EQ(plan.leg_count, 1u) << "explicit offset must not be split";
        EXPECT_EQ(plan.legs[0].position_effect, effect)
            << "explicit offset must reach the leg unchanged (no guessing/collapse)";
        EXPECT_EQ(plan.legs[0].direction, req.direction);
        EXPECT_EQ(plan.legs[0].volume, req.volume);
        EXPECT_DOUBLE_EQ(plan.legs[0].price, req.price);
    }
}

TEST(OrderPlanTest, ExplicitLegYieldsSameCombOffsetFlagAsRequest) {
    const OrderBuildContext ctx = make_build_ctx();
    for (const auto& [effect, expected_flag] : kExplicitCases) {
        SCOPED_TRACE(static_cast<int>(effect));
        const dztrader::OrderReq req = make_req(effect);
        const OrderPlan plan = plan_order(req, nullptr, OrderPlanRules{});
        ASSERT_EQ(error_of(plan), static_cast<int>(PlanError::None));
        ASSERT_EQ(plan.leg_count, 1u);

        // 映射层唯一消费的 leg 字段是开平（其余路由/量价字段原样来自请求）。
        dztrader::OrderReq leg_req = req;
        leg_req.position_effect = plan.legs[0].position_effect;
        const auto direct = to_input_order_field(req, ctx);
        const auto planned = to_input_order_field(leg_req, ctx);
        ASSERT_TRUE(direct.has_value());
        ASSERT_TRUE(planned.has_value());
        // 显式标志经规划 + 映射后，报文开平必须与「不经规划」完全一致（ADR 0069 决策 12）。
        EXPECT_EQ(planned->CombOffsetFlag[0], direct->CombOffsetFlag[0]);
        EXPECT_EQ(planned->CombOffsetFlag[0], expected_flag);
        EXPECT_EQ(planned->VolumeTotalOriginal, plan.legs[0].volume);
        EXPECT_EQ(planned->Direction, direct->Direction);
    }
}

TEST(OrderPlanTest, ExplicitPassthroughIgnoresAutoRules) {
    // ADR 0069 决策 12：AUTO 规则完全不介入显式开平标志。顺序表非法也不能把显式单拒掉，
    // 否则「配置写错一条 AUTO 表」会连带停掉所有显式下单。
    const dztrader::OrderReq req = make_req(dztrader::PositionEffect::CloseToday);
    const OrderPlan with_empty_rules = plan_order(req, nullptr, OrderPlanRules{});
    const OrderPlan with_legal_rules = plan_order(
        req, nullptr,
        rules_with({dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
                    dztrader::PositionEffect::Open}));
    const OrderPlan with_illegal_rules =
        plan_order(req, nullptr, rules_with({dztrader::PositionEffect::CloseToday}));

    for (const OrderPlan* plan : {&with_empty_rules, &with_legal_rules, &with_illegal_rules}) {
        ASSERT_EQ(error_of(*plan), static_cast<int>(PlanError::None));
        ASSERT_EQ(plan->leg_count, 1u);
        EXPECT_EQ(plan->legs[0].position_effect, req.position_effect);
    }
}

TEST(OrderPlanTest, ExplicitOffsetsRejectNonPositiveVolume) {
    // 手数 <= 0 在入口统一拦截：显式开平同样不得直通成 0/负量 leg（柜台必拒且白占流控），
    // 四种显式开平 × 0/负量都落 UnsupportedRequest 且不产出 leg。
    for (const auto& explicit_case : kExplicitCases) {
        const dztrader::PositionEffect effect = explicit_case.first;
        for (dztrader::Volume volume : {dztrader::Volume{0}, dztrader::Volume{-3}}) {
            SCOPED_TRACE(static_cast<int>(effect));
            SCOPED_TRACE(volume);
            const dztrader::OrderReq req = make_req(effect, dztrader::Direction::Short, volume);
            const OrderPlan plan = plan_order(req, /*holding=*/nullptr, OrderPlanRules{});
            EXPECT_EQ(error_of(plan), static_cast<int>(PlanError::UnsupportedRequest));
            EXPECT_EQ(plan.leg_count, 0u) << "a rejected plan must not emit legs";
            // 被拒计划不写入任何 leg 字段（默认构造保持零值）。
            EXPECT_EQ(plan.legs[0].direction, dztrader::Direction::Unknown);
            EXPECT_EQ(plan.legs[0].position_effect, dztrader::PositionEffect::Unknown);
            EXPECT_EQ(plan.legs[0].volume, 0);
        }
    }
}

// ============================================================================
// AUTO 顺序表：配置期校验（#579 配置 op 复用同一实现）+ 骨架期 fail-closed
// ============================================================================

TEST(OrderPlanTest, AutoSequenceValidationTable) {
    // 合法：开仓之前只能是 {} / {平今} / {平昨} / {平今,平昨} / {平昨,平今}
    // （ADR 0069 决策 3 逐字列出，允许空前缀；表必须以开仓结尾）。
    // 注意 `[开仓]`（空前缀）因此合法 —— 与决策 2 的「四种合法配置，穷举完毕」措辞冲突，
    // 本票按可执行的校验规则（决策 3）落地，歧义留给 #575（ADR 定稿）与 #581（配置校验）定调。
    for (const auto& legal : std::array<AutoSequence, 5>{
             sequence({dztrader::PositionEffect::Open}),
             sequence({dztrader::PositionEffect::CloseToday, dztrader::PositionEffect::Open}),
             sequence({dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::Open}),
             sequence({dztrader::PositionEffect::CloseToday,
                       dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::Open}),
             sequence({dztrader::PositionEffect::CloseYesterday,
                       dztrader::PositionEffect::CloseToday, dztrader::PositionEffect::Open})}) {
        EXPECT_TRUE(is_valid_auto_sequence(legal)) << "size=" << static_cast<int>(legal.size);
    }

    // 非法：空表 / 不以开仓结尾 / 重复 / 开仓不在末尾 / 非三元素开平 / 超长。
    for (const auto& illegal : std::array<AutoSequence, 8>{
             sequence({}), sequence({dztrader::PositionEffect::CloseToday}),
             sequence(
                 {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday}),
             sequence({dztrader::PositionEffect::CloseToday, dztrader::PositionEffect::CloseToday,
                       dztrader::PositionEffect::Open}),
             sequence({dztrader::PositionEffect::Open, dztrader::PositionEffect::CloseToday}),
             sequence({dztrader::PositionEffect::Close, dztrader::PositionEffect::Open}),
             sequence({dztrader::PositionEffect::Auto, dztrader::PositionEffect::Open}), [] {
                 AutoSequence seq = sequence({dztrader::PositionEffect::CloseToday,
                                              dztrader::PositionEffect::CloseYesterday,
                                              dztrader::PositionEffect::Open});
                 seq.size = 4;  // 超长（元素区不可信，校验必须先判长度）
                 return seq;
             }()}) {
        EXPECT_FALSE(is_valid_auto_sequence(illegal)) << "size=" << static_cast<int>(illegal.size);
    }
}

TEST(OrderPlanTest, AutoRejectsInvalidSequencesBeforePlanning) {
    const dztrader::OrderReq req =
        make_req(dztrader::PositionEffect::Auto, dztrader::Direction::Short, /*volume=*/3);
    // 未配置（空表）与非法表都必须拒单：规则表是 AUTO 的唯一决策来源，没有它只能猜。
    // 产品类型显式给期货——产品类型闸门在前面（默认 UNKNOWN 会先被拒），
    // 本用例要钉的是「穿过合约能力检查之后，非法规则表仍然拒单」。
    const OrderPlanContext futures{
        .split_today_yd = true,
        .product_class = static_cast<std::int8_t>(dztrader::ProductClass::Futures)};
    for (const auto& rules : std::array<OrderPlanRules, 4>{
             OrderPlanRules{}, rules_with({dztrader::PositionEffect::CloseToday}),
             rules_with({dztrader::PositionEffect::CloseToday, dztrader::PositionEffect::CloseToday,
                         dztrader::PositionEffect::Open}),
             rules_with({dztrader::PositionEffect::Close, dztrader::PositionEffect::Open})}) {
        const OrderPlan plan = plan_order(req, /*holding=*/nullptr, rules, futures);
        EXPECT_EQ(error_of(plan), static_cast<int>(PlanError::InvalidRules));
        EXPECT_EQ(plan.leg_count, 0u) << "a rejected plan must not emit legs";
    }
}

TEST(OrderPlanTest, AutoIsFailClosedWhenInstrumentCapabilityIsNotDeclared) {
    // `OrderPlanContext` 的两个字段默认值都是 fail-closed 方向：`product_class` 默认
    // `dztrader::ProductClass::Unknown`（不猜成期货）、`split_today_yd` 默认
    // false（不猜成支持今昨拆分）。 调用方忘了填时必须拒单，绝不能按「看起来像期货」放过去——AUTO
    // 猜错的代价是把平仓 变成开仓，凭空放大敞口（ADR 0069 决策 11）。
    const dztrader::OrderReq req =
        make_req(dztrader::PositionEffect::Auto, dztrader::Direction::Short, /*volume=*/1);
    const OrderPlanRules legal =
        rules_with({dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
                    dztrader::PositionEffect::Open});
    // 默认 `product_class == dztrader::ProductClass::Unknown` → 拒单，落「未识别产品类型」这条原因
    // （#581 起四类非期货合约各有可区分的原因面，不再是统一的 `UnsupportedInstrument`）。
    EXPECT_EQ(error_of(plan_order(req, nullptr, legal, OrderPlanContext{})),
              static_cast<int>(PlanError::AutoRejectedUnknownProduct));

    // 非期货产品一律拒单，且每类原因可区分（ADR 0069 决策 11 的完整白名单）。
    const std::array<std::pair<std::int8_t, PlanError>, 4> cases = {{
        {static_cast<std::int8_t>(dztrader::ProductClass::Spread), PlanError::AutoRejectedSpread},
        {static_cast<std::int8_t>(dztrader::ProductClass::Option), PlanError::AutoRejectedOption},
        {static_cast<std::int8_t>(dztrader::ProductClass::Tas), PlanError::AutoRejectedTas},
        {static_cast<std::int8_t>(dztrader::ProductClass::Unknown),
         PlanError::AutoRejectedUnknownProduct},
    }};
    for (const auto& [pc, expected] : cases) {
        SCOPED_TRACE(static_cast<int>(pc));
        const OrderPlan plan = plan_order(
            req, nullptr, legal, OrderPlanContext{.split_today_yd = true, .product_class = pc});
        EXPECT_EQ(error_of(plan), static_cast<int>(expected));
        EXPECT_EQ(plan.leg_count, 0u);
    }
}

// ============================================================================
// AUTO 解析：默认顺序表方向 / 塌缩（#580 骨架，ADR 0069 决策 4/7）
//
// 本票只覆盖「持仓足够 → 恰好拆出 1 笔」这一种情形；多 leg（补开仓）由 #581 接入。
// 期望值手写（不由被测实现生成），开平判据来自 ADR 0069 决策 4（出厂默认 `[平昨, 平今, 开仓]`）
// 与决策 7（非 SHFE/INE 塌缩成 `[Close, 开仓]`），不是从 `AutoSequence` 反推。
// ============================================================================

namespace {

/// 造一个持仓：`today`/`yd` 为该方向（多头）的今昨量。
PositionHolding holding_with(dztrader::Direction side,
                             int64_t today,
                             int64_t yd,
                             const char* exchange_id = "SHFE") {
    PositionHolding h("rb2510", exchange_id);
    PositionSideSnapshot snapshot;
    snapshot.volume = today + yd;
    snapshot.yd_volume = yd;
    snapshot.today.position_price = 3500.0;
    snapshot.today.open_price = 3500.0;
    snapshot.yd.position_price = 3500.0;
    snapshot.yd.open_price = 3500.0;
    h.apply_query_side(side, snapshot);
    return h;
}

/// 交易所能力（`InstrumentBrief::split_today_yd` 的等价输入）。
/// 产品类型显式给期货：`OrderPlanContext::product_class` 默认
/// `dztrader::ProductClass::Unknown`（fail-closed， 不猜成期货），AUTO 在未声明产品类型时会被
/// `AutoRejectedUnknownProduct` 拒掉。
OrderPlanContext shfe() {
    return OrderPlanContext{
        .split_today_yd = true,
        .product_class = static_cast<std::int8_t>(dztrader::ProductClass::Futures)};
}
OrderPlanContext non_split() {
    return OrderPlanContext{
        .split_today_yd = false,
        .product_class = static_cast<std::int8_t>(dztrader::ProductClass::Futures)};
}

}  // namespace

TEST(OrderPlanTest, AutoSingleCloseCollapsesToCloseOnNonSplitExchange) {
    // ADR 0069 决策 7：`split_today_yd == false` 时顺序表塌缩成 `[Close, 开仓]`。
    // 持仓 5 手（今 2 昨 3）足够卖 5 手 → 恰好 1 笔 `Close`（**不是** CloseToday/CloseYesterday：
    // 非 SHFE 柜台收不到今昨区分，发过去会被静默转成普通平仓，语义已变）。
    const PositionHolding h =
        holding_with(dztrader::Direction::Long, /*today=*/2, /*yd=*/3, "CFFEX");
    const OrderPlan plan = plan_order(
        make_req(dztrader::PositionEffect::Auto, dztrader::Direction::Short, /*volume=*/5), &h,
        rules_with({dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
                    dztrader::PositionEffect::Open}),
        non_split());

    ASSERT_EQ(error_of(plan), static_cast<int>(PlanError::None));
    ASSERT_EQ(plan.leg_count, 1u) << "sufficient position must collapse to exactly one close leg";
    EXPECT_EQ(plan.legs[0].position_effect, dztrader::PositionEffect::Close);
    EXPECT_EQ(plan.legs[0].direction, dztrader::Direction::Short);
    EXPECT_EQ(plan.legs[0].volume, 5);
}

TEST(OrderPlanTest, AutoSingleCloseUsesDefaultSequenceYesterdayFirstOnShfe) {
    // ADR 0069 决策 4：出厂默认 `[平昨, 平今, 开仓]`，与交易所「先开先平」的扣减方向一致。
    // 昨仓 5、今仓 0、卖 3 → 首元素 `平昨` 足够，恰好 1 笔 `CloseYesterday`。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/0, /*yd=*/5);
    const OrderPlan plan = plan_order(
        make_req(dztrader::PositionEffect::Auto, dztrader::Direction::Short, /*volume=*/3), &h,
        rules_with({dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
                    dztrader::PositionEffect::Open}),
        shfe());

    ASSERT_EQ(error_of(plan), static_cast<int>(PlanError::None));
    ASSERT_EQ(plan.leg_count, 1u);
    EXPECT_EQ(plan.legs[0].position_effect, dztrader::PositionEffect::CloseYesterday)
        << "the default sequence must consume the yesterday leg first";
    EXPECT_EQ(plan.legs[0].volume, 3);
}

TEST(OrderPlanTest, AutoSingleCloseSkipsEmptyYesterdayOnShfe) {
    // 昨仓 0、今仓 5、卖 3 → 首元素平昨没有可平量，落到第二元素 `平今`，仍是 1 笔。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/5, /*yd=*/0);
    const OrderPlan plan = plan_order(
        make_req(dztrader::PositionEffect::Auto, dztrader::Direction::Short, /*volume=*/3), &h,
        rules_with({dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
                    dztrader::PositionEffect::Open}),
        shfe());

    ASSERT_EQ(error_of(plan), static_cast<int>(PlanError::None));
    ASSERT_EQ(plan.leg_count, 1u);
    EXPECT_EQ(plan.legs[0].position_effect, dztrader::PositionEffect::CloseToday);
    EXPECT_EQ(plan.legs[0].volume, 3);
}

TEST(OrderPlanTest, AutoClosesShortSideWhenBuying) {
    // 买入 AUTO 平的是空头持仓（方向取自请求，平仓侧由方向推出）。
    const PositionHolding h = holding_with(dztrader::Direction::Short, /*today=*/0, /*yd=*/4);
    const OrderPlan plan = plan_order(
        make_req(dztrader::PositionEffect::Auto, dztrader::Direction::Long, /*volume=*/4), &h,
        rules_with({dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
                    dztrader::PositionEffect::Open}),
        shfe());

    ASSERT_EQ(error_of(plan), static_cast<int>(PlanError::None));
    ASSERT_EQ(plan.leg_count, 1u);
    EXPECT_EQ(plan.legs[0].position_effect, dztrader::PositionEffect::CloseYesterday);
    EXPECT_EQ(plan.legs[0].direction, dztrader::Direction::Long);
}

TEST(OrderPlanTest, AutoPlansSingleOpenLegWhenNoPosition) {
    // 无可平量（`今=0 昨=0`）时平仓元素产不出 leg，量与开仓结尾接住全部委托 → 仍只 1 笔。
    // 这是 `[平昨, 平今, 开仓]` 的天然结果，不是特例分支（ADR 0069 决策 9）。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/0, /*yd=*/0);
    const OrderPlan plan = plan_order(
        make_req(dztrader::PositionEffect::Auto, dztrader::Direction::Long, /*volume=*/2), &h,
        rules_with({dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
                    dztrader::PositionEffect::Open}),
        shfe());

    ASSERT_EQ(error_of(plan), static_cast<int>(PlanError::None));
    ASSERT_EQ(plan.leg_count, 1u);
    EXPECT_EQ(plan.legs[0].position_effect, dztrader::PositionEffect::Open);
    EXPECT_EQ(plan.legs[0].volume, 2);
}

TEST(OrderPlanTest, AutoWithoutHoldingRecordIsTreatedAsZeroPosition) {
    // 合约尚无持仓记录（`holding == nullptr`）等价于 0 持仓：只能开仓，仍是 1 笔。
    // 若实现解引用空指针或把「没有记录」当「不知道」而拒单，这条会红。
    const OrderPlan plan = plan_order(
        make_req(dztrader::PositionEffect::Auto, dztrader::Direction::Short, /*volume=*/1),
        /*holding=*/nullptr,
        rules_with({dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
                    dztrader::PositionEffect::Open}),
        shfe());

    ASSERT_EQ(error_of(plan), static_cast<int>(PlanError::None));
    ASSERT_EQ(plan.leg_count, 1u);
    EXPECT_EQ(plan.legs[0].position_effect, dztrader::PositionEffect::Open);
}

TEST(OrderPlanTest, AutoRejectsNonPositiveVolumeInsteadOfPlanningEmptyLegs) {
    // 手数 <= 0 无法拆出任何 leg；放过去会产出 0 量报文（柜台必拒且白占流控）。
    for (dztrader::Volume volume : {dztrader::Volume{0}, dztrader::Volume{-3}}) {
        SCOPED_TRACE(volume);
        const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/5, /*yd=*/0);
        const OrderPlan plan = plan_order(
            make_req(dztrader::PositionEffect::Auto, dztrader::Direction::Short, volume), &h,
            rules_with({dztrader::PositionEffect::CloseYesterday,
                        dztrader::PositionEffect::CloseToday, dztrader::PositionEffect::Open}),
            shfe());
        EXPECT_EQ(error_of(plan), static_cast<int>(PlanError::UnsupportedRequest));
        EXPECT_EQ(plan.leg_count, 0u);
    }
}

TEST(OrderPlanTest, AutoLegsKeepRequestPriceAndDirectionForMarketOrders) {
    // ADR 0069 决策 10：市价单走同一套解析，每笔 leg 都是市价单（价格字段原样携带,
    // 柜台按 PriceType 忽略它）。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/0, /*yd=*/3);
    dztrader::OrderReq req =
        make_req(dztrader::PositionEffect::Auto, dztrader::Direction::Short, /*volume=*/2,
                 /*price=*/0.0);
    req.price_type = dztrader::PriceType::Market;
    const OrderPlan plan = plan_order(
        req, &h,
        rules_with({dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
                    dztrader::PositionEffect::Open}),
        shfe());

    ASSERT_EQ(error_of(plan), static_cast<int>(PlanError::None));
    ASSERT_EQ(plan.leg_count, 1u);
    EXPECT_EQ(plan.legs[0].position_effect, dztrader::PositionEffect::CloseYesterday);
    EXPECT_EQ(plan.legs[0].direction, dztrader::Direction::Short);
    EXPECT_DOUBLE_EQ(plan.legs[0].price, 0.0);
}

// ============================================================================
// AUTO 完整多 leg 拆单（#581 / ADR 0069 决策 2/7/9/10）
//
// 期望值**全部手写**（不调用被测实现生成期望），开平顺序与量来自 ADR 0069 的决策文本：
// 决策 2（四种合法表）、决策 4（出厂默认 `[平昨, 平今, 开仓]`）、决策 7（非 SHFE/INE 塌缩成
// `[Close, 开仓]`）、决策 9（补开仓，无「部分平仓后拒单」）、决策 10（市价单同规则）。
//
// 这里同时承载被删除的旧 SHFE 拆分实现的 14 个场景（ADR 0069 Consequences 的迁移要求）。
// **断言按新顺序重写，不是照搬**：旧实现的 `CloseLongSplitTodayAndYesterday` 钉的是
// `result[0] == CLOSE_TODAY`（先平今），与出厂默认 `[平昨, 平今, 开仓]` 方向相反——照搬会得到
// 「测试全绿但生产顺序反了」的假绿（ADR 0069 Consequences 原文点名的陷阱）。
// ============================================================================

namespace {

/// 出厂默认顺序表 `[平昨, 平今, 开仓]`（ADR 0069 决策 4）。用 `initializer_list` 而非
/// `std::array`：测试辅助 `plan_sell_auto` 按 initializer_list 收表，array 不能隐式转换。
constexpr std::initializer_list<dztrader::PositionEffect> kDefaultSeq = {
    dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
    dztrader::PositionEffect::Open};

/// 该 leg 是否为 `CloseToday`（上面用例读起来比直接比较枚举更清楚）。
bool is_close_today_for_test(dztrader::PositionEffect effect) {
    return effect == dztrader::PositionEffect::CloseToday;
}

/// 断言 leg 序列等于手写的 (开平, 量) 期望。
void expect_legs(
    const OrderPlan& plan,
    std::initializer_list<std::pair<dztrader::PositionEffect, dztrader::Volume>> expected) {
    ASSERT_EQ(static_cast<int>(plan.plan_error), static_cast<int>(PlanError::None));
    ASSERT_EQ(plan.leg_count, expected.size()) << "leg count mismatch";
    std::size_t i = 0;
    for (const auto& [effect, volume] : expected) {
        SCOPED_TRACE(i);
        EXPECT_EQ(plan.legs[i].position_effect, effect);
        EXPECT_EQ(plan.legs[i].volume, volume);
        ++i;
    }
}

/// 卖 N 手 AUTO（平多方向），持仓由调用方给。
OrderPlan plan_sell_auto(const PositionHolding* holding,
                         dztrader::Volume volume,
                         std::initializer_list<dztrader::PositionEffect> seq,
                         OrderPlanContext ctx,
                         dztrader::PriceType price_type = dztrader::PriceType::Limit,
                         double price = 3500.0) {
    dztrader::OrderReq req =
        make_req(dztrader::PositionEffect::Auto, dztrader::Direction::Short, volume, price);
    req.price_type = price_type;
    return plan_order(req, holding, rules_with(seq), ctx);
}

}  // namespace

TEST(OrderPlanTest, AutoThreeLegsCloseTodayYesterdayThenOpenRemainder) {
    // 票面 P0 场景：今 2 昨 3、卖 7 → 平昨 3 + 平今 2 + 开 2 = 3 leg，补开仓接住剩余量
    // （ADR 0069 决策 9：不存在「部分平仓后拒单」）。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/2, /*yd=*/3);
    const OrderPlan plan = plan_sell_auto(&h, /*volume=*/7, kDefaultSeq, shfe());
    expect_legs(plan, {{dztrader::PositionEffect::CloseYesterday, 3},
                       {dztrader::PositionEffect::CloseToday, 2},
                       {dztrader::PositionEffect::Open, 2}});
    EXPECT_EQ(plan.legs[0].direction, dztrader::Direction::Short);
    EXPECT_EQ(plan.legs[2].direction, dztrader::Direction::Short);
}

TEST(OrderPlanTest, AutoTenLotsWithTwoTodayThreeYesterdayYieldsThreeLegs) {
    // **票面 AC3 原样数字**：今 2 昨 3、卖 **10** → 平昨 3 + 平今 2 + 开 5（3 个 leg）。
    // 与上一条（卖 7）分开保留：卖 7 的补开仓量是 2，卖 10 的是 5，两条一起才能证伪
    // 「补开仓量恒等于某一档可用量」这类错误实现。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/2, /*yd=*/3);
    const OrderPlan plan = plan_sell_auto(&h, /*volume=*/10, kDefaultSeq, shfe());
    expect_legs(plan, {{dztrader::PositionEffect::CloseYesterday, 3},
                       {dztrader::PositionEffect::CloseToday, 2},
                       {dztrader::PositionEffect::Open, 5}});
    // 三个 leg 的量之和 == 原始委托量（不存在「部分平仓后拒单」的缺口）。
    dztrader::Volume total = 0;
    for (std::size_t i = 0; i < plan.leg_count; ++i) {
        total += plan.legs[i].volume;
    }
    EXPECT_EQ(total, 10);
}

TEST(OrderPlanTest, AutoOnlyYesterdayLegWhenTodayIsEmpty) {
    // 票面 P0 场景：今 0 昨 5、卖 3 → 只发平昨 3（1 leg）。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/0, /*yd=*/5);
    const OrderPlan plan = plan_sell_auto(&h, /*volume=*/3, kDefaultSeq, shfe());
    expect_legs(plan, {{dztrader::PositionEffect::CloseYesterday, 3}});
}

TEST(OrderPlanTest, AutoOnlyOpenLegWhenNoPositionAtAll) {
    // 票面 P0 场景：今 0 昨 0、卖 2 → 只发开仓 2（1 leg）。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/0, /*yd=*/0);
    const OrderPlan plan = plan_sell_auto(&h, /*volume=*/2, kDefaultSeq, shfe());
    expect_legs(plan, {{dztrader::PositionEffect::Open, 2}});
}

TEST(OrderPlanTest, AutoYesterdayThenOpenSequenceLeavesTodayUntouched) {
    // 票面 P1 场景：配置 `[平昨, 开仓]`、今 4 昨 2、卖 5 → 平昨 2 + 开 3；**今仓不动**
    // （这正是「股指平今手续费高、不愿平今」那条用户故事 #574-7 的表达）。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/4, /*yd=*/2);
    const OrderPlan plan = plan_sell_auto(
        &h, /*volume=*/5,
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::Open}, shfe());
    expect_legs(
        plan, {{dztrader::PositionEffect::CloseYesterday, 2}, {dztrader::PositionEffect::Open, 3}});
    for (std::size_t i = 0; i < plan.leg_count; ++i) {
        EXPECT_FALSE(is_close_today_for_test(plan.legs[i].position_effect))
            << "a [CloseYesterday, Open] table must never emit a close-today leg";
    }
}

TEST(OrderPlanTest, AutoTodayThenYesterdayThenOpenSequence) {
    // 票面 P1 场景（配置 `[平今, 平昨, 开仓]`，净头寸交易降保证金占用那条用户故事 #574-8）：
    // 今 2 昨 3、卖 7 → 平今 2 + 平昨 3 + 开 2，与默认表**顺序相反**。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/2, /*yd=*/3);
    const OrderPlan plan =
        plan_sell_auto(&h, /*volume=*/7,
                       {dztrader::PositionEffect::CloseToday,
                        dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::Open},
                       shfe());
    expect_legs(plan, {{dztrader::PositionEffect::CloseToday, 2},
                       {dztrader::PositionEffect::CloseYesterday, 3},
                       {dztrader::PositionEffect::Open, 2}});
}

TEST(OrderPlanTest, AutoTodayThenOpenSequenceNeverClosesYesterday) {
    // 配置 `[平今, 开仓]`、今 2 昨 9、卖 5 → 平今 2 + 开 3；昨仓完全不动。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/2, /*yd=*/9);
    const OrderPlan plan = plan_sell_auto(
        &h, /*volume=*/5, {dztrader::PositionEffect::CloseToday, dztrader::PositionEffect::Open},
        shfe());
    expect_legs(plan,
                {{dztrader::PositionEffect::CloseToday, 2}, {dztrader::PositionEffect::Open, 3}});
}

TEST(OrderPlanTest, AutoCollapsesAllFourTablesToCloseThenOpenOnNonSplitExchange) {
    // 票面 P0 场景（塌缩）：四种合法表在 `split_today_yd == false` 时**全部**产出
    // `[Close, 开仓]`（ADR 0069 决策 7）。今 2 昨 3、卖 6 → 平仓 5 + 开 1。
    const std::array<std::array<dztrader::PositionEffect, 3>, 4> tables = {{
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
         dztrader::PositionEffect::Open},
        {dztrader::PositionEffect::CloseToday, dztrader::PositionEffect::CloseYesterday,
         dztrader::PositionEffect::Open},
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::Open},
        {dztrader::PositionEffect::CloseToday, dztrader::PositionEffect::Open},
    }};
    const std::array<std::size_t, 4> sizes = {3, 3, 2, 2};
    const PositionHolding h =
        holding_with(dztrader::Direction::Long, /*today=*/2, /*yd=*/3, "CFFEX");
    for (std::size_t i = 0; i < tables.size(); ++i) {
        SCOPED_TRACE(i);
        AutoSequence seq{};
        seq.size = static_cast<std::uint8_t>(sizes[i]);
        for (std::size_t k = 0; k < sizes[i]; ++k) {
            seq.elements[k] = tables[i][k];
        }
        dztrader::OrderReq req =
            make_req(dztrader::PositionEffect::Auto, dztrader::Direction::Short, /*volume=*/6);
        const OrderPlan plan =
            plan_order(req, &h, OrderPlanRules{.auto_sequence = seq}, non_split());
        expect_legs(plan,
                    {{dztrader::PositionEffect::Close, 5}, {dztrader::PositionEffect::Open, 1}});
    }
}

TEST(OrderPlanTest, AutoMarketOrderSplitsIntoMarketLegs) {
    // 票面 AC「市价单按同一套规则拆单，每笔 leg 都是市价」（ADR 0069 决策 10）。
    // 计划层不携带 price_type（由发单层透传原请求），因此这里断言 leg 的价/量/方向/开平；
    // 「每笔都是市价」由 `td_place_order_validation_test` 经假 CTP 库记录的请求逐 leg 断言
    // `OrderPriceType`（那才是报文事实）。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/2, /*yd=*/3);
    const OrderPlan plan = plan_sell_auto(&h, /*volume=*/7, kDefaultSeq, shfe(),
                                          dztrader::PriceType::Market, /*price=*/0.0);
    expect_legs(plan, {{dztrader::PositionEffect::CloseYesterday, 3},
                       {dztrader::PositionEffect::CloseToday, 2},
                       {dztrader::PositionEffect::Open, 2}});
    for (std::size_t i = 0; i < plan.leg_count; ++i) {
        EXPECT_DOUBLE_EQ(plan.legs[i].price, 0.0);
        EXPECT_EQ(plan.legs[i].direction, dztrader::Direction::Short);
    }
}

// --- 迁移自已删除的 SHFE 平今昨拆分实现的 14 个场景（ADR 0069 Consequences） ---------
// 每条都按**新顺序**（出厂默认先平昨）与**补开仓**语义重写；旧实现里「先平今」的断言全部
// 反转过来。持仓侧的 17 个 `PositionHoldingTest` 仍在 `td_position_holding_test.cpp`。

TEST(OrderPlanTest, MigratedCloseLongAllFromToday) {
    // 旧 `CloseLongAllFromToday`：今 10 昨 0、平 5 → 新语义只有平今 5（1 leg，无开仓）。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/10, /*yd=*/0);
    const OrderPlan plan = plan_sell_auto(&h, /*volume=*/5, kDefaultSeq, shfe());
    expect_legs(plan, {{dztrader::PositionEffect::CloseToday, 5}});
}

TEST(OrderPlanTest, MigratedCloseLongAllFromYesterday) {
    // 旧 `CloseLongAllFromYesterday`：今 0 昨 10、平 5 → 平昨 5。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/0, /*yd=*/10);
    const OrderPlan plan = plan_sell_auto(&h, /*volume=*/5, kDefaultSeq, shfe());
    expect_legs(plan, {{dztrader::PositionEffect::CloseYesterday, 5}});
}

TEST(OrderPlanTest, MigratedCloseLongSplitTodayAndYesterdayUsesDefaultOrder) {
    // 旧 `CloseLongSplitTodayAndYesterday` 断言 `result[0] == CLOSE_TODAY`（先平今）。
    // **新语义按出厂默认先平昨**：今 3 昨 5、平 6 → 平昨 5 + 平今 1。这是 ADR 0069
    // Consequences 明确要求反转的那条断言——照搬会得到「测试绿但生产顺序反了」。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/3, /*yd=*/5);
    const OrderPlan plan = plan_sell_auto(&h, /*volume=*/6, kDefaultSeq, shfe());
    expect_legs(plan, {{dztrader::PositionEffect::CloseYesterday, 5},
                       {dztrader::PositionEffect::CloseToday, 1}});
}

TEST(OrderPlanTest, MigratedCloseShortSplitTodayAndYesterdayUsesDefaultOrder) {
    // 旧 `CloseShortSplitTodayAndYesterday`：买入平空，今空 4 昨空 6、平 8 → 平昨 6 + 平今 2。
    const PositionHolding h = holding_with(dztrader::Direction::Short, /*today=*/4, /*yd=*/6);
    dztrader::OrderReq req =
        make_req(dztrader::PositionEffect::Auto, dztrader::Direction::Long, /*volume=*/8);
    const OrderPlan plan = plan_order(req, &h, rules_with(kDefaultSeq), shfe());
    expect_legs(plan, {{dztrader::PositionEffect::CloseYesterday, 6},
                       {dztrader::PositionEffect::CloseToday, 2}});
    EXPECT_EQ(plan.legs[0].direction, dztrader::Direction::Long);
}

TEST(OrderPlanTest, MigratedCloseExcludesFrozenFromClosableVolume) {
    // 旧 `CloseExcludesFrozenFromToday`：今 10、已挂平仓单冻结 3 → 可用 7；平 5 仍只从今仓出。
    // 新语义下昨仓 0，故 1 leg 平今 5；冻结必须被扣掉（否则并发两笔都会算出够平）。
    PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/10, /*yd=*/0);
    ActiveOrderUpdate frozen{};
    frozen.instrument_id = "rb2510";
    frozen.order_ref = "000000000001";
    frozen.direction = dztrader::Direction::Short;
    frozen.effect = dztrader::PositionEffect::Close;
    frozen.status = dztrader::OrderStatus::NotTraded;
    frozen.volume = 3;
    h.apply_order(frozen);
    const OrderPlan plan = plan_sell_auto(&h, /*volume=*/5, kDefaultSeq, shfe());
    expect_legs(plan, {{dztrader::PositionEffect::CloseToday, 5}});
}

TEST(OrderPlanTest, MigratedCloseSpillsToYesterdayWhenTodayInsufficient) {
    // 旧 `CloseSpillsToYesterdayWhenTodayInsufficient`：今 2（冻结 1 → 可用 1）、昨 5、平 4。
    // 新语义先平昨：平昨 4（昨可用 5 足够），不再碰今仓 —— 顺序不同，但「不超可用量」这条
    // 判据同样成立。
    PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/2, /*yd=*/5);
    ActiveOrderUpdate frozen{};
    frozen.instrument_id = "rb2510";
    frozen.order_ref = "000000000001";
    frozen.direction = dztrader::Direction::Short;
    frozen.effect = dztrader::PositionEffect::CloseToday;
    frozen.status = dztrader::OrderStatus::NotTraded;
    frozen.volume = 1;
    h.apply_order(frozen);
    const OrderPlan plan = plan_sell_auto(&h, /*volume=*/4, kDefaultSeq, shfe());
    expect_legs(plan, {{dztrader::PositionEffect::CloseYesterday, 4}});
}

TEST(OrderPlanTest, MigratedYesterdayFrozenIsExcluded) {
    // 旧 `CloseYesterdayExcludesFrozen`：昨 5、已挂平昨单冻结 3 → 昨可用 2。平 6 →
    // 平昨 2 + 开 4（**新语义补开仓**，旧实现只返回 2 手部分单）。
    PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/0, /*yd=*/5);
    ActiveOrderUpdate frozen{};
    frozen.instrument_id = "rb2510";
    frozen.order_ref = "000000000001";
    frozen.direction = dztrader::Direction::Short;
    frozen.effect = dztrader::PositionEffect::CloseYesterday;
    frozen.status = dztrader::OrderStatus::NotTraded;
    frozen.volume = 3;
    h.apply_order(frozen);
    const OrderPlan plan = plan_sell_auto(&h, /*volume=*/6, kDefaultSeq, shfe());
    expect_legs(
        plan, {{dztrader::PositionEffect::CloseYesterday, 2}, {dztrader::PositionEffect::Open, 4}});
}

TEST(OrderPlanTest, MigratedShortYesterdayFrozenIsExcluded) {
    // 旧 `CloseShortYesterdayExcludesFrozen`（反向）：昨空 5、冻结 3 → 可用 2。平空 6 →
    // 平昨 2 + 开 4。
    PositionHolding h = holding_with(dztrader::Direction::Short, /*today=*/0, /*yd=*/5);
    ActiveOrderUpdate frozen{};
    frozen.instrument_id = "rb2510";
    frozen.order_ref = "000000000001";
    frozen.direction = dztrader::Direction::Long;
    frozen.effect = dztrader::PositionEffect::CloseYesterday;
    frozen.status = dztrader::OrderStatus::NotTraded;
    frozen.volume = 3;
    h.apply_order(frozen);
    dztrader::OrderReq req =
        make_req(dztrader::PositionEffect::Auto, dztrader::Direction::Long, /*volume=*/6);
    const OrderPlan plan = plan_order(req, &h, rules_with(kDefaultSeq), shfe());
    expect_legs(
        plan, {{dztrader::PositionEffect::CloseYesterday, 2}, {dztrader::PositionEffect::Open, 4}});
}

TEST(OrderPlanTest, MigratedInsufficientPositionFillsRemainderWithOpen) {
    // 旧 `InsufficientPositionReturnsPartial`：今 2 昨 0、平 5 → 旧实现只返回 2 手；
    // **新语义平今 2 + 开 3**（ADR 0069 决策 9：不存在「部分平仓后拒单」）。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/2, /*yd=*/0);
    const OrderPlan plan = plan_sell_auto(&h, /*volume=*/5, kDefaultSeq, shfe());
    expect_legs(plan,
                {{dztrader::PositionEffect::CloseToday, 2}, {dztrader::PositionEffect::Open, 3}});
}

TEST(OrderPlanTest, MigratedNoPositionYieldsOpenOnly) {
    // 旧 `NoPositionReturnsEmpty`：无持仓、平 5 → 旧实现返回空（调用方拒绝）。
    // **新语义只发开仓 5**（表尾开仓接住全部量）。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/0, /*yd=*/0);
    const OrderPlan plan = plan_sell_auto(&h, /*volume=*/5, kDefaultSeq, shfe());
    expect_legs(plan, {{dztrader::PositionEffect::Open, 5}});
}

TEST(OrderPlanTest, MigratedNetDirectionIsStillRejected) {
    // 旧 `NetDirectionReturnsEmpty`：NET 不是报单方向，旧实现返回空。
    // 新语义在 `plan_order` 入口就按 `UnsupportedRequest` 拒单（比「返回空 plan」更强：
    // 空 plan 会被发单层当成「静默空转」的风险点）。
    PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/10, /*yd=*/0);
    dztrader::OrderReq req =
        make_req(dztrader::PositionEffect::Auto, dztrader::Direction::Net, /*volume=*/5);
    const OrderPlan plan = plan_order(req, &h, rules_with(kDefaultSeq), shfe());
    EXPECT_EQ(static_cast<int>(plan.plan_error), static_cast<int>(PlanError::UnsupportedRequest));
    EXPECT_EQ(plan.leg_count, 0u);
}

TEST(OrderPlanTest, MigratedExplicitOffsetsAreNeverSplit) {
    // 旧 `CloseTodayRequestNotSplit` / `CloseYesterdayRequestNotSplit` / `OpenNotSplit` 三例：
    // 显式开平恒 1 leg、原样透传（ADR 0069 决策 12）。AUTO 规则完全不介入，持仓与能力都不读。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/10, /*yd=*/10);
    const OrderPlanContext nonsense{
        .split_today_yd = false,
        .product_class = static_cast<std::int8_t>(dztrader::ProductClass::Spread)};
    for (dztrader::PositionEffect effect :
         {dztrader::PositionEffect::Open, dztrader::PositionEffect::CloseToday,
          dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::Close}) {
        SCOPED_TRACE(static_cast<int>(effect));
        dztrader::OrderReq req = make_req(effect, dztrader::Direction::Short, /*volume=*/5);
        const OrderPlan plan = plan_order(req, &h, OrderPlanRules{}, nonsense);
        expect_legs(plan, {{effect, 5}});
    }
}

TEST(OrderPlanTest, AutoFailClosedReasonsAreDistinctPerProductClass) {
    // 票面 AC：fail-closed 四类合约（组合/套利、期权、TAS、未识别产品类型）本地拒单，
    // 且**拒单原因可区分**（ADR 0069 决策 11）。四类的处置方向不同：组合要走套利指令、
    // 期权要走期权账户、TAS 要专用字段、未识别要先补合约表——压成一条会让用户无法判断。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/0, /*yd=*/0);
    const std::array<std::pair<std::int8_t, PlanError>, 4> cases = {{
        {static_cast<std::int8_t>(dztrader::ProductClass::Spread), PlanError::AutoRejectedSpread},
        {static_cast<std::int8_t>(dztrader::ProductClass::Option), PlanError::AutoRejectedOption},
        {static_cast<std::int8_t>(dztrader::ProductClass::Tas), PlanError::AutoRejectedTas},
        {static_cast<std::int8_t>(dztrader::ProductClass::Unknown),
         PlanError::AutoRejectedUnknownProduct},
    }};
    std::set<std::string> codes;
    std::set<std::string> remarks;
    for (const auto& [product_class, expected] : cases) {
        SCOPED_TRACE(static_cast<int>(product_class));
        dztrader::OrderReq req =
            make_req(dztrader::PositionEffect::Auto, dztrader::Direction::Short, /*volume=*/1);
        const OrderPlan plan =
            plan_order(req, &h, rules_with(kDefaultSeq),
                       OrderPlanContext{.split_today_yd = true, .product_class = product_class});
        EXPECT_EQ(static_cast<int>(plan.plan_error), static_cast<int>(expected));
        EXPECT_EQ(plan.leg_count, 0u);
        codes.insert(plan_error_code(plan.plan_error));
        remarks.insert(plan_error_remark(plan.plan_error));
    }
    EXPECT_EQ(codes.size(), 4u) << "each fail-closed class needs its own machine-readable code";
    EXPECT_EQ(remarks.size(), 4u) << "each fail-closed class needs its own user-facing reason";
}

TEST(OrderPlanTest, AutoFailClosedCoversNonFuturesProductClasses) {
    // 未在票面四类里点名的非期货类型（现货/股票/ETF/永续/债券…）同样拒单，落兜底原因
    // `AutoRejectedUnknownProduct` —— 新增产品类型但忘了在 AUTO 白名单里表态时，方向必须是
    // 拒单（fail-closed），不能静默放行。
    const PositionHolding h = holding_with(dztrader::Direction::Long, /*today=*/5, /*yd=*/0);
    dztrader::OrderReq req =
        make_req(dztrader::PositionEffect::Auto, dztrader::Direction::Short, /*volume=*/1);
    for (dztrader::ProductClass pc :
         {dztrader::ProductClass::Spot, dztrader::ProductClass::Equity, dztrader::ProductClass::Etf,
          dztrader::ProductClass::Perpetual, dztrader::ProductClass::Bond,
          dztrader::ProductClass::Cfd}) {
        SCOPED_TRACE(static_cast<int>(pc));
        const OrderPlan plan =
            plan_order(req, &h, rules_with(kDefaultSeq),
                       OrderPlanContext{.split_today_yd = true,
                                        .product_class = static_cast<std::int8_t>(pc)});
        EXPECT_EQ(static_cast<int>(plan.plan_error),
                  static_cast<int>(PlanError::AutoRejectedUnknownProduct));
        EXPECT_EQ(plan.leg_count, 0u);
    }
}

// ============================================================================
// 不可规划的请求：绝不兜底
// ============================================================================

TEST(OrderPlanTest, UnknownPositionEffectIsRejectedNotGuessed) {
    for (dztrader::PositionEffect effect :
         {dztrader::PositionEffect::Unknown, static_cast<dztrader::PositionEffect>(99)}) {
        SCOPED_TRACE(static_cast<int>(effect));
        const OrderPlan plan = plan_order(make_req(effect), nullptr, OrderPlanRules{});
        EXPECT_EQ(error_of(plan), static_cast<int>(PlanError::UnsupportedRequest));
        EXPECT_EQ(plan.leg_count, 0u);
    }
}

TEST(OrderPlanTest, NonDirectionalDirectionIsRejected) {
    // NET 是内部持仓侧标签、UNKNOWN 是坏数据：都不是报单方向，不得发往柜台。
    for (dztrader::Direction direction : {dztrader::Direction::Net, dztrader::Direction::Unknown,
                                          static_cast<dztrader::Direction>(99)}) {
        SCOPED_TRACE(static_cast<int>(direction));
        const OrderPlan plan = plan_order(make_req(dztrader::PositionEffect::Open, direction),
                                          nullptr, OrderPlanRules{});
        EXPECT_EQ(error_of(plan), static_cast<int>(PlanError::UnsupportedRequest));
        EXPECT_EQ(plan.leg_count, 0u);
    }
}

// ============================================================================
// 原因面：机读码 + 用户文案必须逐值可区分（拒单断言的口径）
// ============================================================================

TEST(OrderPlanTest, PlanErrorSurfaceIsDistinguishable) {
    std::set<std::string> codes;
    std::set<std::string> remarks;
    for (PlanError error : magic_enum::enum_values<PlanError>()) {
        const std::string code = plan_error_code(error);
        const std::string remark = plan_error_remark(error);
        SCOPED_TRACE(code);
        EXPECT_FALSE(code.empty());
        codes.insert(code);
        if (error == PlanError::None) {
            EXPECT_TRUE(remark.empty()) << "None is never shown as a reject reason";
            continue;
        }
        EXPECT_FALSE(remark.empty());
        remarks.insert(remark);
    }
    EXPECT_EQ(codes.size(), magic_enum::enum_count<PlanError>())
        << "every PlanError must have its own machine-readable code";
    // None 不参与用户文案（空串），其余每个原因各一条文案。
    EXPECT_EQ(remarks.size(), magic_enum::enum_count<PlanError>() - 1);
}

}  // namespace
}  // namespace dztrader::ctp
