#include "td/td_order_plan.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "td/td_position.h"  // PositionHolding / PositionSide（AUTO 解析读可用今昨量）

namespace dztrader::ctp {

namespace {

/// 平仓元素（AUTO 顺序表里 `开仓` 之前允许出现的两种）。
bool is_close_element(DzPositionEffect effect) noexcept {
    return effect == DZ_POSITION_EFFECT_CLOSE_TODAY || effect == DZ_POSITION_EFFECT_CLOSE_YESTDAY;
}

/// `PlanError` 的**唯一**文案表（机读码 + 用户文案同表、按枚举值索引）：两个访问器共用，
/// 避免「新增枚举值只补了一处 switch」的漂移——这类不匹配编译器抓不到。
struct PlanErrorInfo {
    const char* code;    ///< 日志 k=v 用的机读码
    const char* remark;  ///< ORDER_REPORT.remark 用的用户文案（None 为空串）
};

constexpr std::array<PlanErrorInfo, 6> kPlanErrorInfos = {{
    {"none", ""},
    {"no_position", "无可平量"},
    {"invalid_rules", "AUTO 顺序表非法"},
    {"unsupported_instrument", "该合约不支持 AUTO"},
    {"unsupported_request", "无法规划的委托"},
    {"auto_multi_leg_not_implemented", "AUTO 拆单需要多笔，当前版本仅支持单笔"},
}};

static_assert(kPlanErrorInfos.size() ==
                  static_cast<std::size_t>(PlanError::AutoMultiLegNotImplemented) + 1,
              "a new PlanError value must also get a kPlanErrorInfos row (code + remark)");

const PlanErrorInfo* plan_error_info(PlanError error) noexcept {
    const auto index = static_cast<std::size_t>(error);
    if (index >= kPlanErrorInfos.size()) {
        return nullptr;
    }
    return &kPlanErrorInfos[index];
}

/// 该方向「可平多空哪一侧」：卖平多（`SHORT` 报单平多头），买平空。
///
/// 返回 `DZ_DIRECTION_LONG` / `DZ_DIRECTION_SHORT` 之一——**不复用 `PositionHolding::side`
/// 去拿 `PositionSide`**，因为可用量的算法必须走 `PositionHolding` 的四个
/// `*_available_*` 函数（ADR 0069 Consequences 明文要求保留它们供新解析器使用：它们才是
/// 「可用量 = 持仓 − 冻结」的唯一实现；在这里重写一遍会让两处算法漂移）。
DzDirection closable_side(DzDirection direction) noexcept {
    return direction == DZ_DIRECTION_SHORT ? DZ_DIRECTION_LONG : DZ_DIRECTION_SHORT;
}

/// 一个平仓元素在该方向可平多少手（已扣掉在飞平仓单的冻结）。
///
/// **用可用量而不是总量**：`PlaceHolding` 的 `*_available_*` 已扣冻结，直接用总量会让两笔
/// 并发 AUTO 都算出「够平」，第二笔必然被柜台拒（这正是本地冻结要解决的问题）。
std::int64_t closable_for(const PositionHolding* holding,
                          DzDirection direction,
                          DzPositionEffect element) noexcept {
    if (holding == nullptr) {
        return 0;
    }
    const DzDirection side = closable_side(direction);
    if (element == DZ_POSITION_EFFECT_CLOSE) {
        // 普通平仓（塌缩路径）：可用量 = 该方向全部（今 + 昨）可用。
        return side == DZ_DIRECTION_LONG
                   ? holding->long_available_today() + holding->long_available_yesterday()
                   : holding->short_available_today() + holding->short_available_yesterday();
    }
    if (element == DZ_POSITION_EFFECT_CLOSE_TODAY) {
        return side == DZ_DIRECTION_LONG ? holding->long_available_today()
                                         : holding->short_available_today();
    }
    if (element == DZ_POSITION_EFFECT_CLOSE_YESTDAY) {
        return side == DZ_DIRECTION_LONG ? holding->long_available_yesterday()
                                         : holding->short_available_yesterday();
    }
    return 0;
}

/// AUTO 解析的**唯一**实现（#580 单 leg 子集）。
///
/// 算法（ADR 0069 决策 2/7/9/10）：按顺序表逐元素消耗委托量；`split_today_yd == false` 时
/// 平仓元素全部塌缩成一个 `Close`。每个元素消耗 `min(可平量, 剩余量)`（开仓元素吃掉全部
/// 剩余量）。产出的 leg 序列即柜台报单序列。
///
/// **本票的边界**：算出的 leg 数 > 1 时返回 `AutoMultiLegNotImplemented`。绝不只返回第一笔
/// ——那会让策略以为整笔已委托，未平的量静默消失。
OrderPlan plan_auto(const DzOrderReq& req,
                    const PositionHolding* holding,
                    const AutoSequence& sequence,
                    const OrderPlanContext& ctx) noexcept {
    OrderPlan plan;

    auto add_leg = [&plan, &req](DzPositionEffect effect, std::int64_t volume) {
        PlannedLeg& leg = plan.legs[plan.leg_count];
        leg.direction = req.direction;
        leg.position_effect = effect;
        leg.volume = static_cast<DzVolume>(volume);
        leg.price = req.price;
        ++plan.leg_count;
    };

    // 塌缩（ADR 0069 决策 7）：非法外合约收不到今昨区分，**平仓元素**整并成一个普通 `Close`。
    // 表尾 `开仓` 保留原位（它本来就是同方向的市价/限价单）。
    //
    // **只在该表真含平仓元素时插入 `Close`**：合法配置 `[开仓]`（空前缀，`is_valid_auto_sequence`
    // 接受）必须原样产出单笔开仓，不能被硬塞一笔平仓——那会让一个「直接开仓」的配置在塌缩后
    // 凭空多出一笔平仓腿（多 leg → 本票拒单，也是 #581 的正确性问题）。
    constexpr std::size_t kMaxElements = 2;
    std::array<DzPositionEffect, kMaxElements> collapsed{};
    const DzPositionEffect* elements = sequence.elements.data();
    std::size_t element_count = sequence.size;
    if (!ctx.split_today_yd) {
        const bool has_close_element = std::any_of(
            sequence.elements.begin(), sequence.elements.begin() + sequence.size, is_close_element);
        std::size_t count = 0;
        if (has_close_element) {
            collapsed[count++] = DZ_POSITION_EFFECT_CLOSE;
        }
        collapsed[count++] = DZ_POSITION_EFFECT_OPEN;  // 校验保证表尾是开仓
        elements = collapsed.data();
        element_count = count;
    }

    std::int64_t remaining = req.volume;
    for (std::size_t i = 0; i < element_count && remaining > 0; ++i) {
        const DzPositionEffect element = elements[i];
        if (element == DZ_POSITION_EFFECT_OPEN) {
            // 表尾开仓接住全部剩余量（ADR 0069 决策 9：不存在「部分平仓后拒单」）。
            add_leg(DZ_POSITION_EFFECT_OPEN, remaining);
            remaining = 0;
            break;
        }
        const std::int64_t closable = closable_for(holding, req.direction, element);
        const std::int64_t take = std::min<std::int64_t>(closable, remaining);
        if (take <= 0) {
            continue;  // 该档没有可平量：跳过这个元素，落到下一档（不是错误）
        }
        add_leg(element, take);
        remaining -= take;
    }

    if (remaining > 0) {
        // 顺序表必须以开仓结尾（`is_valid_auto_sequence` 已校验），循环走完还有剩余只可能是
        // 表尾元素不是开仓——那是规划层与校验层漂移。拒单而不是静默发部分量。
        plan.plan_error = PlanError::InvalidRules;
        plan.leg_count = 0;
        return plan;
    }
    if (plan.leg_count == 0) {
        // 手数 <= 0 已在入口挡住；走到这里是防御。0 leg + None 会让发单层静默空转。
        plan.plan_error = PlanError::UnsupportedRequest;
        return plan;
    }
    if (plan.leg_count > 1) {
        // #580 tracer bullet 的边界：多 leg（补开仓 / 今昨两档）由 #581 实现。
        // 清空已算出的 leg —— 半套发单比拒单危险得多。
        plan.leg_count = 0;
        plan.plan_error = PlanError::AutoMultiLegNotImplemented;
        return plan;
    }
    return plan;
}

}  // namespace

bool is_valid_auto_sequence(const AutoSequence& sequence) noexcept {
    if (sequence.size == 0 || sequence.size > AutoSequence::kMaxElements) {
        return false;
    }
    // 必须以开仓结尾（ADR 0069 决策 3 的用户口径：「必须非空且以 Open 结尾」）。
    if (sequence.elements[sequence.size - 1] != DZ_POSITION_EFFECT_OPEN) {
        return false;
    }
    // 开仓之前只允许平今 / 平昨，且不允许重复；`开仓` 出现在非末尾在这里必然被判非法
    // （非末尾元素不是平仓元素）。
    for (std::size_t i = 0; i + 1 < sequence.size; ++i) {
        const DzPositionEffect effect = sequence.elements[i];
        if (!is_close_element(effect)) {
            return false;
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (sequence.elements[j] == effect) {
                return false;
            }
        }
    }
    return true;
}

const char* plan_error_code(PlanError error) noexcept {
    const PlanErrorInfo* info = plan_error_info(error);
    return info != nullptr ? info->code : "unknown";
}

const char* plan_error_remark(PlanError error) noexcept {
    const PlanErrorInfo* info = plan_error_info(error);
    return info != nullptr ? info->remark : "未知的规划失败原因";
}

OrderPlan plan_order(const DzOrderReq& req,
                     const PositionHolding* holding,
                     const OrderPlanRules& rules,
                     const OrderPlanContext& ctx) noexcept {
    OrderPlan plan;

    // 方向必须是明确的买或卖：NET 是内部持仓侧标签、UNKNOWN 是坏数据，两者都不能发往柜台
    // （兜底成任一方向都会让净敞口符号反向）。
    if (req.direction != DZ_DIRECTION_LONG && req.direction != DZ_DIRECTION_SHORT) {
        plan.plan_error = PlanError::UnsupportedRequest;
        return plan;
    }

    switch (req.position_effect) {
        case DZ_POSITION_EFFECT_OPEN:
        case DZ_POSITION_EFFECT_CLOSE:
        case DZ_POSITION_EFFECT_CLOSE_TODAY:
        case DZ_POSITION_EFFECT_CLOSE_YESTDAY:
            // 显式开平标志直通：恒 1 leg，开平与请求一致（ADR 0069 决策 12）。
            // 注意**不**在这里做持仓量/今昨能力校验——那是柜台权威语义（同上），
            // 本地拦截只做「不发错方向」这一类底线，不做交易意图改写。`holding` 与 `ctx`
            // 因此刻意不参与本分支（决策 12：AUTO 规则完全不介入显式标志）。
            //
            // **已知缺口（登记给 #581，本票不做）**：决策 12 还要求「显式 CloseToday 发到不
            // 支持今昨的合约上仍原样发送，但记 WARN 留痕」。本层是 noexcept 纯函数（不记日志），
            // 该 WARN 应落在 `place_order` 的显式分支旁；#580 只做 AUTO tracer bullet，未接。
            plan.legs[0] = PlannedLeg{.direction = req.direction,
                                      .position_effect = req.position_effect,
                                      .volume = req.volume,
                                      .price = req.price};
            plan.leg_count = 1;
            return plan;

        case DZ_POSITION_EFFECT_AUTO: {
            // 手数 <= 0 拆不出任何 leg：放过去会产出 0 量报文（柜台必拒 + 白占流控）。
            if (req.volume <= 0) {
                plan.plan_error = PlanError::UnsupportedRequest;
                return plan;
            }
            // AUTO 只对期货合约生效（ADR 0069 决策 11 fail-closed 白名单）：组合/套利不参与
            // 持仓统计（可用量恒 0，会得出「全部开仓」的错误结论）、期权与未识别类型的下单
            // 字段组合未验证。猜错的方向是把平仓变成开仓，宁可拒单。
            if (ctx.product_class != DZ_PRODUCT_FUTURES) {
                plan.plan_error = PlanError::UnsupportedInstrument;
                return plan;
            }
            // AUTO 顺序表非法 → 拒单（规则表是 AUTO 的唯一决策来源，没有它只能猜）。
            if (!is_valid_auto_sequence(rules.auto_sequence)) {
                plan.plan_error = PlanError::InvalidRules;
                return plan;
            }
            return plan_auto(req, holding, rules.auto_sequence, ctx);
        }

        default:
            // UNKNOWN / 超出枚举：本地拒单，**绝不兜底成任何开平**（兜底等于把平仓变开仓）。
            plan.plan_error = PlanError::UnsupportedRequest;
            return plan;
    }
}

}  // namespace dztrader::ctp
