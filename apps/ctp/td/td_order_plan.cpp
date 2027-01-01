#include "td/td_order_plan.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

#include "td/td_position.h"  // PositionHolding / PositionSide（AUTO 解析读可用今昨量）

namespace dztrader::ctp {

namespace {

/// 平仓元素（AUTO 顺序表里 `开仓` 之前允许出现的两种）。
bool is_close_element(dztrader::PositionEffect effect) noexcept {
    return effect == dztrader::PositionEffect::CloseToday ||
           effect == dztrader::PositionEffect::CloseYesterday;
}

/// `PlanError` 的**唯一**文案表（机读码 + 用户文案同表、按枚举值索引）：两个访问器共用，
/// 避免「新增枚举值只补了一处 switch」的漂移——这类不匹配编译器抓不到（`default` 分支会
/// 静默吞掉新值），只有本表 + `static_assert` 能钉住。
struct PlanErrorInfo {
    const char* code;    ///< 日志 k=v 用的机读码
    const char* remark;  ///< ORDER_REPORT.remark 用的用户文案（None 为空串）
};

constexpr std::array<PlanErrorInfo, 9> kPlanErrorInfos = {{
    {"none", ""},
    {"no_position", "无可平量"},
    {"invalid_rules", "AUTO 顺序表非法"},
    {"unsupported_instrument", "该合约不支持 AUTO 拆单"},
    {"unsupported_request", "无法规划的委托"},
    {"auto_rejected_spread", "组合/套利合约不支持 AUTO"},
    {"auto_rejected_option", "期权合约不支持 AUTO"},
    {"auto_rejected_tas", "TAS 合约不支持 AUTO"},
    {"auto_rejected_unknown_product", "未识别的产品类型不支持 AUTO"},
}};

static_assert(kPlanErrorInfos.size() ==
                  static_cast<std::size_t>(PlanError::AutoRejectedUnknownProduct) + 1,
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
/// 返回 `dztrader::Direction::Long` / `dztrader::Direction::Short` 之一——**不复用
/// `PositionHolding::side` 去拿 `PositionSide`**，因为可用量的算法必须走 `PositionHolding` 的四个
/// `*_available_*` 函数（ADR 0069 Consequences 明文要求保留它们供新解析器使用：它们才是
/// 「可用量 = 持仓 − 冻结」的唯一实现；在这里重写一遍会让两处算法漂移）。
dztrader::Direction closable_side(dztrader::Direction direction) noexcept {
    return direction == dztrader::Direction::Short ? dztrader::Direction::Long
                                                   : dztrader::Direction::Short;
}

/// 一个平仓元素在该方向可平多少手（已扣掉在飞平仓单的冻结）。
///
/// **用可用量而不是总量**：`PositionHolding` 的 `*_available_*` 已扣冻结，直接用总量会让两笔
/// 并发 AUTO 都算出「够平」，第二笔必然被柜台拒（这正是本地冻结要解决的问题）。
std::int64_t closable_for(const PositionHolding* holding,
                          dztrader::Direction direction,
                          dztrader::PositionEffect element) noexcept {
    if (holding == nullptr) {
        return 0;
    }
    const dztrader::Direction side = closable_side(direction);
    if (element == dztrader::PositionEffect::Close) {
        // 普通平仓（塌缩路径）：可用量 = 该方向全部（今 + 昨）可用。
        return side == dztrader::Direction::Long
                   ? holding->long_available_today() + holding->long_available_yesterday()
                   : holding->short_available_today() + holding->short_available_yesterday();
    }
    if (element == dztrader::PositionEffect::CloseToday) {
        return side == dztrader::Direction::Long ? holding->long_available_today()
                                                 : holding->short_available_today();
    }
    if (element == dztrader::PositionEffect::CloseYesterday) {
        return side == dztrader::Direction::Long ? holding->long_available_yesterday()
                                                 : holding->short_available_yesterday();
    }
    return 0;
}

/// AUTO 的 fail-closed 白名单（ADR 0069 决策 11）：返回 `None` 表示允许自动拆单。
///
/// **为什么按类别给原因**：四类的处置方向完全不同（见 `PlanError` 注释）。压成一条
/// `unsupported_instrument` 会让用户在一句「该合约不支持 AUTO」里无法判断该改配置还是换合约。
///
/// **期货之外一律拒单**：`dztrader::ProductClass::Futures`
/// 是唯一放行的类型；其余每个已知类型都落到自己的 原因上，未知/未列出的类型落
/// `AutoRejectedUnknownProduct`。这样「新增产品类型但忘了在本
/// 白名单里表态」会以「未识别」拒单（fail-closed 方向正确），而不是被静默放行。
PlanError check_auto_product_class(std::int8_t product_class) noexcept {
    if (product_class == static_cast<std::int8_t>(dztrader::ProductClass::Futures)) {
        return PlanError::None;
    }
    if (product_class == static_cast<std::int8_t>(dztrader::ProductClass::Spread)) {
        // 组合/套利不参与持仓统计（ADR 0049 决策 6）→ 可用量恒 0 → 会得出「全部开仓」的错误结论。
        return PlanError::AutoRejectedSpread;
    }
    if (product_class == static_cast<std::int8_t>(dztrader::ProductClass::Option)) {
        // 期权：合约乘数与保证金模型不同于期货，split_today_yd 未在该维度验证。
        return PlanError::AutoRejectedOption;
    }
    if (product_class == static_cast<std::int8_t>(dztrader::ProductClass::Tas)) {
        // TAS：报单字段组合与普通合约不同，未经验证前不自动拆。
        return PlanError::AutoRejectedTas;
    }
    // 未识别（UNKNOWN）与「本平台认识但 AUTO 不支持」的其余类型（现货/股票/ETF/永续/债券…）
    // 走同一条兜底原因：对 AUTO 而言它们的共同点是「没有验证过的拆单语义」，不猜。
    return PlanError::AutoRejectedUnknownProduct;
}

/// AUTO 解析的**唯一**实现（#581 完整多 leg / ADR 0069 决策 2/7/9/10）。
///
/// 算法：按顺序表逐元素消耗委托量；`split_today_yd == false` 时平仓元素全部塌缩成一个
/// `Close`。每个平仓元素消耗 `min(可平量, 剩余量)`；表尾开仓元素吃掉全部剩余量（决策 9：
/// 不存在「部分平仓后拒单」，未平完的量总有开仓接住）。产出的 leg 序列即柜台报单序列，
/// 最多 3 个（`OrderPlan::kMaxLegs`）。
OrderPlan plan_auto(const dztrader::OrderReq& req,
                    const PositionHolding* holding,
                    const AutoSequence& sequence,
                    const OrderPlanContext& ctx) noexcept {
    OrderPlan plan;

    auto add_leg = [&plan, &req](dztrader::PositionEffect effect, std::int64_t volume) {
        PlannedLeg& leg = plan.legs[plan.leg_count];
        leg.direction = req.direction;
        leg.position_effect = effect;
        leg.volume = static_cast<dztrader::Volume>(volume);
        leg.price = req.price;
        ++plan.leg_count;
    };

    // 塌缩（ADR 0069 决策 7）：非 SHFE/INE 合约收不到今昨区分，**平仓元素**整并成一个普通
    // `Close`。表尾 `开仓` 保留原位（它本来就是同方向的市价/限价单）。
    //
    // **只在该表真含平仓元素时插入 `Close`**：合法配置 `[开仓]`（空前缀，
    // `is_valid_auto_sequence` 接受）必须原样产出单笔开仓，不能被硬塞一笔平仓——那会让一个
    // 「直接开仓」的配置在塌缩后凭空多出一笔平仓腿。
    constexpr std::size_t kMaxElements = 2;
    std::array<dztrader::PositionEffect, kMaxElements> collapsed{};
    const dztrader::PositionEffect* elements = sequence.elements.data();
    std::size_t element_count = sequence.size;
    if (!ctx.split_today_yd) {
        const bool has_close_element = std::any_of(
            sequence.elements.begin(), sequence.elements.begin() + sequence.size, is_close_element);
        std::size_t count = 0;
        if (has_close_element) {
            collapsed[count++] = dztrader::PositionEffect::Close;
        }
        collapsed[count++] = dztrader::PositionEffect::Open;  // 校验保证表尾是开仓
        elements = collapsed.data();
        element_count = count;
    }

    std::int64_t remaining = req.volume;
    for (std::size_t i = 0; i < element_count && remaining > 0; ++i) {
        const dztrader::PositionEffect element = elements[i];
        if (element == dztrader::PositionEffect::Open) {
            // 表尾开仓接住全部剩余量（ADR 0069 决策 9：不存在「部分平仓后拒单」）。
            add_leg(dztrader::PositionEffect::Open, remaining);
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
    return plan;
}

}  // namespace

const char* plan_error_code(PlanError error) noexcept {
    const PlanErrorInfo* info = plan_error_info(error);
    return info != nullptr ? info->code : "unknown";
}

const char* plan_error_remark(PlanError error) noexcept {
    const PlanErrorInfo* info = plan_error_info(error);
    return info != nullptr ? info->remark : "未知的规划失败原因";
}

OrderPlan plan_order(const dztrader::OrderReq& req,
                     const PositionHolding* holding,
                     const OrderPlanRules& rules,
                     const OrderPlanContext& ctx) noexcept {
    OrderPlan plan;

    // 方向必须是明确的买或卖：NET 是内部持仓侧标签、UNKNOWN 是坏数据，两者都不能发往柜台
    // （兜底成任一方向都会让净敞口符号反向）。
    if (req.direction != dztrader::Direction::Long && req.direction != dztrader::Direction::Short) {
        plan.plan_error = PlanError::UnsupportedRequest;
        return plan;
    }

    // 手数 <= 0 不可规划：显式直通会产出 0/负量报文（柜台必拒 + 白占流控），AUTO 也拆不出
    // 任何 leg。放在入口统一拦，覆盖显式开平与 AUTO 全部路径。
    if (req.volume <= 0) {
        plan.plan_error = PlanError::UnsupportedRequest;
        return plan;
    }

    switch (req.position_effect) {
        case dztrader::PositionEffect::Open:
        case dztrader::PositionEffect::Close:
        case dztrader::PositionEffect::CloseToday:
        case dztrader::PositionEffect::CloseYesterday:
            // 显式开平标志直通：恒 1 leg，开平与请求一致（ADR 0069 决策 12）。
            // 注意**不**在这里做持仓量/今昨能力校验——那是柜台权威语义（同上），
            // 本地拦截只做「不发错方向、不发 0/负手数」这一类底线（方向与手数都在入口
            // 统一校验），不做交易意图改写。`holding` 与 `ctx` 因此刻意不参与本分支
            // （决策 12：AUTO 规则完全不介入显式标志）。
            plan.legs[0] = PlannedLeg{.direction = req.direction,
                                      .position_effect = req.position_effect,
                                      .volume = req.volume,
                                      .price = req.price};
            plan.leg_count = 1;
            return plan;

        case dztrader::PositionEffect::Auto: {
            // AUTO 只对期货合约生效（ADR 0069 决策 11 fail-closed 白名单），四类各一条原因。
            if (const PlanError product_error = check_auto_product_class(ctx.product_class);
                product_error != PlanError::None) {
                plan.plan_error = product_error;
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
