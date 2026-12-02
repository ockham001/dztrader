#include "td/td_order_plan.h"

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
    {"auto_not_implemented", "AUTO 开平未实现"},
}};

static_assert(kPlanErrorInfos.size() == static_cast<std::size_t>(PlanError::AutoNotImplemented) + 1,
              "a new PlanError value must also get a kPlanErrorInfos row (code + remark)");

const PlanErrorInfo* plan_error_info(PlanError error) noexcept {
    const auto index = static_cast<std::size_t>(error);
    if (index >= kPlanErrorInfos.size()) {
        return nullptr;
    }
    return &kPlanErrorInfos[index];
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
                     const OrderPlanRules& rules) noexcept {
    // 显式开平标志不读持仓（ADR 0069 决策 12：AUTO 规则完全不介入显式标志）；
    // #581 的 AUTO 解析开始消费它（可用今昨量）。本票只建骨架，因此这里显式标注。
    (void)holding;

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
            // 本地拦截只做「不发错方向」这一类底线，不做交易意图改写。
            plan.legs[0] = PlannedLeg{.direction = req.direction,
                                      .position_effect = req.position_effect,
                                      .volume = req.volume,
                                      .price = req.price};
            plan.leg_count = 1;
            return plan;

        case DZ_POSITION_EFFECT_AUTO:
            // AUTO 顺序表非法 → 拒单（规则表是 AUTO 的唯一决策来源，没有它只能猜）。
            if (!is_valid_auto_sequence(rules.auto_sequence)) {
                plan.plan_error = PlanError::InvalidRules;
                return plan;
            }
            // #576 骨架：顺序表合法但解析器尚未接入。**fail-closed** 而不是返回空 leg 列表，
            // 否则移除 `place_order` 的早期拒单后会产生「单没发出去但也没拒单」的静默空转。
            // #580 接入单 leg 解析后删除本分支。
            plan.plan_error = PlanError::AutoNotImplemented;
            return plan;

        default:
            // UNKNOWN / 超出枚举：本地拒单，**绝不兜底成任何开平**（兜底等于把平仓变开仓）。
            plan.plan_error = PlanError::UnsupportedRequest;
            return plan;
    }
}

}  // namespace dztrader::ctp
