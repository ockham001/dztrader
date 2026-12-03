/**
 * @file td_order_plan_test.cpp
 * @brief 拆单规划纯函数 `plan_order` 的判据（#576 / ADR 0069）。
 *
 * 分工（为什么单独成目标）：
 * - `td_ctp_mapping_test` 钉 `to_input_order_field` 的字段映射；本目标钉「规划出几笔、每笔
 *   什么开平/方向/量/价」与拒单原因面。发单层（`place_order`）只留一条集成用例证明
 *   「规划结果真的发出去了」（见 `td_place_order_validation_test`）。
 * - AUTO 完整拆单（四种顺序 × 今昨 × 补开仓 × 父单聚合）在 #581 往本文件扩；#580 只钉
 *   tracer bullet：显式开平标志直通 + AUTO **单 leg** 解析（默认顺序表方向、非拆分合约塌缩、
 *   多 leg 情形 fail-closed）+ 原因面可区分。
 *
 * **手工变异基线**（本仓 C++ 侧无变异测试工具 —— `scripts/mutation_probe.py` 只驱动前端
 * vitest，#576 验收要求的替代手段就是手工构造「已知错误版本」并确认本目标能区分）：
 * 1) 把显式 leg 的开平改成固定值 `DZ_POSITION_EFFECT_CLOSE`（模拟「兜底成某个开平」）→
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
#include <dztrader/data_type.h>

#include "td/td_ctp_mapping.h"
#include "td/td_order_plan.h"
#include "td/td_position.h"  // PositionHolding（AUTO 单 leg 用例构造今昨持仓）

namespace dztrader::ctp {
namespace {

// ============================================================================
// 夹具工具
// ============================================================================

/// 显式开平标志 → 期望的 CTP `CombOffsetFlag[0]`（唯一映射来源是 `to_input_order_field`）。
constexpr std::array<std::pair<DzPositionEffect, char>, 4> kExplicitCases = {{
    {DZ_POSITION_EFFECT_OPEN, THOST_FTDC_OF_Open},
    {DZ_POSITION_EFFECT_CLOSE, THOST_FTDC_OF_Close},
    {DZ_POSITION_EFFECT_CLOSE_TODAY, THOST_FTDC_OF_CloseToday},
    {DZ_POSITION_EFFECT_CLOSE_YESTDAY, THOST_FTDC_OF_CloseYesterday},
}};

OrderBuildContext make_build_ctx() {
    OrderBuildContext ctx{};
    ctx.account_id = "acc1";
    ctx.order_ref = 1;
    ctx.request_id = 2;
    ctx.exchange_id = "SHFE";
    return ctx;
}

DzOrderReq make_req(DzPositionEffect effect,
                    DzDirection direction = DZ_DIRECTION_SHORT,
                    DzVolume volume = 3,
                    double price = 3500.0) {
    DzOrderReq req{};
    req.order_id = 7;
    std::strcpy(req.strategy_id, "strat1");
    std::strcpy(req.account_id, "acc1");
    std::strcpy(req.instrument_id, "rb2510");
    req.price = price;
    req.volume = volume;
    req.direction = direction;
    req.price_type = DZ_PRICE_LIMIT;
    req.position_effect = effect;
    return req;
}

AutoSequence sequence(std::initializer_list<DzPositionEffect> effects) {
    AutoSequence seq{};
    for (DzPositionEffect effect : effects) {
        seq.elements[seq.size] = effect;
        ++seq.size;
    }
    return seq;
}

OrderPlanRules rules_with(std::initializer_list<DzPositionEffect> effects) {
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
        const DzPositionEffect effect = explicit_case.first;
        SCOPED_TRACE(static_cast<int>(effect));
        const DzOrderReq req = make_req(effect, DZ_DIRECTION_SHORT, /*volume=*/3,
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
        const DzOrderReq req = make_req(effect);
        const OrderPlan plan = plan_order(req, nullptr, OrderPlanRules{});
        ASSERT_EQ(error_of(plan), static_cast<int>(PlanError::None));
        ASSERT_EQ(plan.leg_count, 1u);

        // 映射层唯一消费的 leg 字段是开平（其余路由/量价字段原样来自请求）。
        DzOrderReq leg_req = req;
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
    const DzOrderReq req = make_req(DZ_POSITION_EFFECT_CLOSE_TODAY);
    const OrderPlan with_empty_rules = plan_order(req, nullptr, OrderPlanRules{});
    const OrderPlan with_legal_rules =
        plan_order(req, nullptr,
                   rules_with({DZ_POSITION_EFFECT_CLOSE_YESTDAY, DZ_POSITION_EFFECT_CLOSE_TODAY,
                               DZ_POSITION_EFFECT_OPEN}));
    const OrderPlan with_illegal_rules =
        plan_order(req, nullptr, rules_with({DZ_POSITION_EFFECT_CLOSE_TODAY}));

    for (const OrderPlan* plan : {&with_empty_rules, &with_legal_rules, &with_illegal_rules}) {
        ASSERT_EQ(error_of(*plan), static_cast<int>(PlanError::None));
        ASSERT_EQ(plan->leg_count, 1u);
        EXPECT_EQ(plan->legs[0].position_effect, req.position_effect);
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
             sequence({DZ_POSITION_EFFECT_OPEN}),
             sequence({DZ_POSITION_EFFECT_CLOSE_TODAY, DZ_POSITION_EFFECT_OPEN}),
             sequence({DZ_POSITION_EFFECT_CLOSE_YESTDAY, DZ_POSITION_EFFECT_OPEN}),
             sequence({DZ_POSITION_EFFECT_CLOSE_TODAY, DZ_POSITION_EFFECT_CLOSE_YESTDAY,
                       DZ_POSITION_EFFECT_OPEN}),
             sequence({DZ_POSITION_EFFECT_CLOSE_YESTDAY, DZ_POSITION_EFFECT_CLOSE_TODAY,
                       DZ_POSITION_EFFECT_OPEN})}) {
        EXPECT_TRUE(is_valid_auto_sequence(legal)) << "size=" << static_cast<int>(legal.size);
    }

    // 非法：空表 / 不以开仓结尾 / 重复 / 开仓不在末尾 / 非三元素开平 / 超长。
    for (const auto& illegal : std::array<AutoSequence, 8>{
             sequence({}), sequence({DZ_POSITION_EFFECT_CLOSE_TODAY}),
             sequence({DZ_POSITION_EFFECT_CLOSE_YESTDAY, DZ_POSITION_EFFECT_CLOSE_TODAY}),
             sequence({DZ_POSITION_EFFECT_CLOSE_TODAY, DZ_POSITION_EFFECT_CLOSE_TODAY,
                       DZ_POSITION_EFFECT_OPEN}),
             sequence({DZ_POSITION_EFFECT_OPEN, DZ_POSITION_EFFECT_CLOSE_TODAY}),
             sequence({DZ_POSITION_EFFECT_CLOSE, DZ_POSITION_EFFECT_OPEN}),
             sequence({DZ_POSITION_EFFECT_AUTO, DZ_POSITION_EFFECT_OPEN}), [] {
                 AutoSequence seq =
                     sequence({DZ_POSITION_EFFECT_CLOSE_TODAY, DZ_POSITION_EFFECT_CLOSE_YESTDAY,
                               DZ_POSITION_EFFECT_OPEN});
                 seq.size = 4;  // 超长（元素区不可信，校验必须先判长度）
                 return seq;
             }()}) {
        EXPECT_FALSE(is_valid_auto_sequence(illegal)) << "size=" << static_cast<int>(illegal.size);
    }
}

TEST(OrderPlanTest, AutoRejectsInvalidSequencesBeforePlanning) {
    const DzOrderReq req = make_req(DZ_POSITION_EFFECT_AUTO, DZ_DIRECTION_SHORT, /*volume=*/3);
    // 未配置（空表）与非法表都必须拒单：规则表是 AUTO 的唯一决策来源，没有它只能猜。
    // 产品类型显式给期货——`UnsupportedInstrument` 是更前面的闸门（默认 UNKNOWN 会被它拦下），
    // 本用例要钉的是「穿过合约能力检查之后，非法规则表仍然拒单」。
    const OrderPlanContext futures{.split_today_yd = true, .product_class = DZ_PRODUCT_FUTURES};
    for (const auto& rules : std::array<OrderPlanRules, 4>{
             OrderPlanRules{}, rules_with({DZ_POSITION_EFFECT_CLOSE_TODAY}),
             rules_with({DZ_POSITION_EFFECT_CLOSE_TODAY, DZ_POSITION_EFFECT_CLOSE_TODAY,
                         DZ_POSITION_EFFECT_OPEN}),
             rules_with({DZ_POSITION_EFFECT_CLOSE, DZ_POSITION_EFFECT_OPEN})}) {
        const OrderPlan plan = plan_order(req, /*holding=*/nullptr, rules, futures);
        EXPECT_EQ(error_of(plan), static_cast<int>(PlanError::InvalidRules));
        EXPECT_EQ(plan.leg_count, 0u) << "a rejected plan must not emit legs";
    }
}

TEST(OrderPlanTest, AutoIsFailClosedWhenInstrumentCapabilityIsNotDeclared) {
    // `OrderPlanContext` 的两个字段默认值都是 fail-closed 方向：`product_class` 默认
    // `DZ_PRODUCT_UNKNOWN`（不猜成期货）、`split_today_yd` 默认 false（不猜成支持今昨拆分）。
    // 调用方忘了填时必须拒单，绝不能按「看起来像期货」放过去——AUTO 猜错的代价是把平仓
    // 变成开仓，凭空放大敞口（ADR 0069 决策 11）。
    const DzOrderReq req = make_req(DZ_POSITION_EFFECT_AUTO, DZ_DIRECTION_SHORT, /*volume=*/1);
    const OrderPlanRules legal =
        rules_with({DZ_POSITION_EFFECT_CLOSE_YESTDAY, DZ_POSITION_EFFECT_CLOSE_TODAY,
                    DZ_POSITION_EFFECT_OPEN});
    EXPECT_EQ(error_of(plan_order(req, nullptr, legal, OrderPlanContext{})),
              static_cast<int>(PlanError::UnsupportedInstrument));

    // 非期货四类产品一律拒单（组合/套利、期权、未知；TAS 与未识别都落 UNKNOWN）。
    for (std::int8_t pc : {DZ_PRODUCT_SPREAD, DZ_PRODUCT_OPTION, DZ_PRODUCT_UNKNOWN}) {
        SCOPED_TRACE(static_cast<int>(pc));
        const OrderPlan plan = plan_order(
            req, nullptr, legal, OrderPlanContext{.split_today_yd = true, .product_class = pc});
        EXPECT_EQ(error_of(plan), static_cast<int>(PlanError::UnsupportedInstrument));
        EXPECT_EQ(plan.leg_count, 0u);
    }
}

// ============================================================================
// AUTO 单 leg 解析（#580 tracer bullet / ADR 0069 决策 4/7/9）
//
// 本票只覆盖「持仓足够 → 恰好拆出 1 笔」这一种情形；多 leg（补开仓）由 #581 接入。
// 期望值手写（不由被测实现生成），开平判据来自 ADR 0069 决策 4（出厂默认 `[平昨, 平今, 开仓]`）
// 与决策 7（非 SHFE/INE 塌缩成 `[Close, 开仓]`），不是从 `AutoSequence` 反推。
// ============================================================================

namespace {

/// 造一个持仓：`today`/`yd` 为该方向（多头）的今昨量。
PositionHolding holding_with(DzDirection side,
                             int64_t today,
                             int64_t yd,
                             const char* exchange_id = "SHFE") {
    PositionHolding h("rb2510", exchange_id);
    h.apply_query_side(side, today + yd, yd, 3500.0);
    return h;
}

/// 交易所能力（`InstrumentBrief::split_today_yd` 的等价输入）。
/// 产品类型显式给期货：`OrderPlanContext::product_class` 默认 `DZ_PRODUCT_UNKNOWN`（fail-closed，
/// 不猜成期货），AUTO 在未声明产品类型时会被 `UnsupportedInstrument` 拒掉。
OrderPlanContext shfe() {
    return OrderPlanContext{.split_today_yd = true, .product_class = DZ_PRODUCT_FUTURES};
}
OrderPlanContext non_split() {
    return OrderPlanContext{.split_today_yd = false, .product_class = DZ_PRODUCT_FUTURES};
}

}  // namespace

TEST(OrderPlanTest, AutoSingleCloseCollapsesToCloseOnNonSplitExchange) {
    // ADR 0069 决策 7：`split_today_yd == false` 时顺序表塌缩成 `[Close, 开仓]`。
    // 持仓 5 手（今 2 昨 3）足够卖 5 手 → 恰好 1 笔 `Close`（**不是** CloseToday/CloseYesterday：
    // 非 SHFE 柜台收不到今昨区分，发过去会被静默转成普通平仓，语义已变）。
    const PositionHolding h = holding_with(DZ_DIRECTION_LONG, /*today=*/2, /*yd=*/3, "CFFEX");
    const OrderPlan plan =
        plan_order(make_req(DZ_POSITION_EFFECT_AUTO, DZ_DIRECTION_SHORT, /*volume=*/5), &h,
                   rules_with({DZ_POSITION_EFFECT_CLOSE_YESTDAY, DZ_POSITION_EFFECT_CLOSE_TODAY,
                               DZ_POSITION_EFFECT_OPEN}),
                   non_split());

    ASSERT_EQ(error_of(plan), static_cast<int>(PlanError::None));
    ASSERT_EQ(plan.leg_count, 1u) << "sufficient position must collapse to exactly one close leg";
    EXPECT_EQ(plan.legs[0].position_effect, DZ_POSITION_EFFECT_CLOSE);
    EXPECT_EQ(plan.legs[0].direction, DZ_DIRECTION_SHORT);
    EXPECT_EQ(plan.legs[0].volume, 5);
}

TEST(OrderPlanTest, AutoSingleCloseUsesDefaultSequenceYesterdayFirstOnShfe) {
    // ADR 0069 决策 4：出厂默认 `[平昨, 平今, 开仓]`，与交易所「先开先平」的扣减方向一致。
    // 昨仓 5、今仓 0、卖 3 → 首元素 `平昨` 足够，恰好 1 笔 `CloseYesterday`。
    const PositionHolding h = holding_with(DZ_DIRECTION_LONG, /*today=*/0, /*yd=*/5);
    const OrderPlan plan =
        plan_order(make_req(DZ_POSITION_EFFECT_AUTO, DZ_DIRECTION_SHORT, /*volume=*/3), &h,
                   rules_with({DZ_POSITION_EFFECT_CLOSE_YESTDAY, DZ_POSITION_EFFECT_CLOSE_TODAY,
                               DZ_POSITION_EFFECT_OPEN}),
                   shfe());

    ASSERT_EQ(error_of(plan), static_cast<int>(PlanError::None));
    ASSERT_EQ(plan.leg_count, 1u);
    EXPECT_EQ(plan.legs[0].position_effect, DZ_POSITION_EFFECT_CLOSE_YESTDAY)
        << "the default sequence must consume the yesterday leg first";
    EXPECT_EQ(plan.legs[0].volume, 3);
}

TEST(OrderPlanTest, AutoSingleCloseSkipsEmptyYesterdayOnShfe) {
    // 昨仓 0、今仓 5、卖 3 → 首元素平昨没有可平量，落到第二元素 `平今`，仍是 1 笔。
    const PositionHolding h = holding_with(DZ_DIRECTION_LONG, /*today=*/5, /*yd=*/0);
    const OrderPlan plan =
        plan_order(make_req(DZ_POSITION_EFFECT_AUTO, DZ_DIRECTION_SHORT, /*volume=*/3), &h,
                   rules_with({DZ_POSITION_EFFECT_CLOSE_YESTDAY, DZ_POSITION_EFFECT_CLOSE_TODAY,
                               DZ_POSITION_EFFECT_OPEN}),
                   shfe());

    ASSERT_EQ(error_of(plan), static_cast<int>(PlanError::None));
    ASSERT_EQ(plan.leg_count, 1u);
    EXPECT_EQ(plan.legs[0].position_effect, DZ_POSITION_EFFECT_CLOSE_TODAY);
    EXPECT_EQ(plan.legs[0].volume, 3);
}

TEST(OrderPlanTest, AutoClosesShortSideWhenBuying) {
    // 买入 AUTO 平的是空头持仓（方向取自请求，平仓侧由方向推出）。
    const PositionHolding h = holding_with(DZ_DIRECTION_SHORT, /*today=*/0, /*yd=*/4);
    const OrderPlan plan =
        plan_order(make_req(DZ_POSITION_EFFECT_AUTO, DZ_DIRECTION_LONG, /*volume=*/4), &h,
                   rules_with({DZ_POSITION_EFFECT_CLOSE_YESTDAY, DZ_POSITION_EFFECT_CLOSE_TODAY,
                               DZ_POSITION_EFFECT_OPEN}),
                   shfe());

    ASSERT_EQ(error_of(plan), static_cast<int>(PlanError::None));
    ASSERT_EQ(plan.leg_count, 1u);
    EXPECT_EQ(plan.legs[0].position_effect, DZ_POSITION_EFFECT_CLOSE_YESTDAY);
    EXPECT_EQ(plan.legs[0].direction, DZ_DIRECTION_LONG);
}

TEST(OrderPlanTest, AutoPlansSingleOpenLegWhenNoPosition) {
    // 无可平量（`今=0 昨=0`）时平仓元素产不出 leg，量与开仓结尾接住全部委托 → 仍只 1 笔。
    // 这是 `[平昨, 平今, 开仓]` 的天然结果，不是特例分支（ADR 0069 决策 9）。
    const PositionHolding h = holding_with(DZ_DIRECTION_LONG, /*today=*/0, /*yd=*/0);
    const OrderPlan plan =
        plan_order(make_req(DZ_POSITION_EFFECT_AUTO, DZ_DIRECTION_LONG, /*volume=*/2), &h,
                   rules_with({DZ_POSITION_EFFECT_CLOSE_YESTDAY, DZ_POSITION_EFFECT_CLOSE_TODAY,
                               DZ_POSITION_EFFECT_OPEN}),
                   shfe());

    ASSERT_EQ(error_of(plan), static_cast<int>(PlanError::None));
    ASSERT_EQ(plan.leg_count, 1u);
    EXPECT_EQ(plan.legs[0].position_effect, DZ_POSITION_EFFECT_OPEN);
    EXPECT_EQ(plan.legs[0].volume, 2);
}

TEST(OrderPlanTest, AutoWithoutHoldingRecordIsTreatedAsZeroPosition) {
    // 合约尚无持仓记录（`holding == nullptr`）等价于 0 持仓：只能开仓，仍是 1 笔。
    // 若实现解引用空指针或把「没有记录」当「不知道」而拒单，这条会红。
    const OrderPlan plan =
        plan_order(make_req(DZ_POSITION_EFFECT_AUTO, DZ_DIRECTION_SHORT, /*volume=*/1),
                   /*holding=*/nullptr,
                   rules_with({DZ_POSITION_EFFECT_CLOSE_YESTDAY, DZ_POSITION_EFFECT_CLOSE_TODAY,
                               DZ_POSITION_EFFECT_OPEN}),
                   shfe());

    ASSERT_EQ(error_of(plan), static_cast<int>(PlanError::None));
    ASSERT_EQ(plan.leg_count, 1u);
    EXPECT_EQ(plan.legs[0].position_effect, DZ_POSITION_EFFECT_OPEN);
}

TEST(OrderPlanTest, AutoRejectsWhenSplitWouldNeedMoreThanOneLeg) {
    // #580 边界：需要补开仓（或今昨两笔）的情形要拆出多 leg，#581 才实现。
    // 本票必须**明确拒单**而不是只发已算出的那一笔——部分发单会让策略以为整笔已委托，
    // 未平的量静默消失（净敞口与策略意图不符）。
    // 场景：昨仓 2、今仓 0、卖 5 → 平昨 2 + 开 3 共 2 leg。
    const PositionHolding h = holding_with(DZ_DIRECTION_LONG, /*today=*/0, /*yd=*/2);
    const OrderPlan plan =
        plan_order(make_req(DZ_POSITION_EFFECT_AUTO, DZ_DIRECTION_SHORT, /*volume=*/5), &h,
                   rules_with({DZ_POSITION_EFFECT_CLOSE_YESTDAY, DZ_POSITION_EFFECT_CLOSE_TODAY,
                               DZ_POSITION_EFFECT_OPEN}),
                   shfe());

    EXPECT_EQ(error_of(plan), static_cast<int>(PlanError::AutoMultiLegNotImplemented));
    EXPECT_EQ(plan.leg_count, 0u) << "a rejected plan must not emit the partial first leg";
}

TEST(OrderPlanTest, AutoMultiLegReasonIsDistinctFromInvalidRules) {
    // 原因必须可区分：「要拆多笔（本版本还没做）」与「配置非法」处置完全不同
    // ——前者等版本升级，后者去改配置。混成一个文案会让排查方向反了。
    EXPECT_NE(std::string(plan_error_code(PlanError::AutoMultiLegNotImplemented)),
              std::string(plan_error_code(PlanError::InvalidRules)));
    EXPECT_NE(std::string(plan_error_remark(PlanError::AutoMultiLegNotImplemented)),
              std::string(plan_error_remark(PlanError::InvalidRules)));
}

TEST(OrderPlanTest, AutoRejectsNonPositiveVolumeInsteadOfPlanningEmptyLegs) {
    // 手数 <= 0 无法拆出任何 leg；放过去会产出 0 量报文（柜台必拒且白占流控）。
    for (DzVolume volume : {DzVolume{0}, DzVolume{-3}}) {
        SCOPED_TRACE(volume);
        const PositionHolding h = holding_with(DZ_DIRECTION_LONG, /*today=*/5, /*yd=*/0);
        const OrderPlan plan =
            plan_order(make_req(DZ_POSITION_EFFECT_AUTO, DZ_DIRECTION_SHORT, volume), &h,
                       rules_with({DZ_POSITION_EFFECT_CLOSE_YESTDAY, DZ_POSITION_EFFECT_CLOSE_TODAY,
                                   DZ_POSITION_EFFECT_OPEN}),
                       shfe());
        EXPECT_EQ(error_of(plan), static_cast<int>(PlanError::UnsupportedRequest));
        EXPECT_EQ(plan.leg_count, 0u);
    }
}

TEST(OrderPlanTest, AutoLegsKeepRequestPriceAndDirectionForMarketOrders) {
    // ADR 0069 决策 10：市价单走同一套解析，每笔 leg 都是市价单（价格字段原样携带,
    // 柜台按 PriceType 忽略它）。
    const PositionHolding h = holding_with(DZ_DIRECTION_LONG, /*today=*/0, /*yd=*/3);
    DzOrderReq req = make_req(DZ_POSITION_EFFECT_AUTO, DZ_DIRECTION_SHORT, /*volume=*/2,
                              /*price=*/0.0);
    req.price_type = DZ_PRICE_MARKET;
    const OrderPlan plan =
        plan_order(req, &h,
                   rules_with({DZ_POSITION_EFFECT_CLOSE_YESTDAY, DZ_POSITION_EFFECT_CLOSE_TODAY,
                               DZ_POSITION_EFFECT_OPEN}),
                   shfe());

    ASSERT_EQ(error_of(plan), static_cast<int>(PlanError::None));
    ASSERT_EQ(plan.leg_count, 1u);
    EXPECT_EQ(plan.legs[0].position_effect, DZ_POSITION_EFFECT_CLOSE_YESTDAY);
    EXPECT_EQ(plan.legs[0].direction, DZ_DIRECTION_SHORT);
    EXPECT_DOUBLE_EQ(plan.legs[0].price, 0.0);
}

// ============================================================================
// 不可规划的请求：绝不兜底
// ============================================================================

TEST(OrderPlanTest, UnknownPositionEffectIsRejectedNotGuessed) {
    for (DzPositionEffect effect :
         {DZ_POSITION_EFFECT_UNKNOWN, static_cast<DzPositionEffect>(99)}) {
        SCOPED_TRACE(static_cast<int>(effect));
        const OrderPlan plan = plan_order(make_req(effect), nullptr, OrderPlanRules{});
        EXPECT_EQ(error_of(plan), static_cast<int>(PlanError::UnsupportedRequest));
        EXPECT_EQ(plan.leg_count, 0u);
    }
}

TEST(OrderPlanTest, NonDirectionalDirectionIsRejected) {
    // NET 是内部持仓侧标签、UNKNOWN 是坏数据：都不是报单方向，不得发往柜台。
    for (DzDirection direction :
         {DZ_DIRECTION_NET, DZ_DIRECTION_UNKNOWN, static_cast<DzDirection>(99)}) {
        SCOPED_TRACE(static_cast<int>(direction));
        const OrderPlan plan =
            plan_order(make_req(DZ_POSITION_EFFECT_OPEN, direction), nullptr, OrderPlanRules{});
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
