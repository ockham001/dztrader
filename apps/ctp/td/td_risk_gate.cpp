#include "td/td_risk_gate.h"

#include <cmath>
#include <string>

#include "td/td_price_tolerance.h"

namespace dztrader::ctp {

namespace {

RiskRejectInfo make_price_tick_reject(double price, double tick) {
    RiskRejectInfo r;
    r.rule_name = "price_tick";
    r.reason =
        "价格 " + std::to_string(price) + " 不是最小变动价位 " + std::to_string(tick) + " 的整数倍";
    return r;
}

RiskRejectInfo make_max_order_volume_reject(dztrader::Volume volume, std::int32_t limit) {
    RiskRejectInfo r;
    r.rule_name = "max_order_volume";
    r.reason = "单笔手数 " + std::to_string(volume) + " 超过上限 " + std::to_string(limit);
    return r;
}

RiskRejectInfo make_max_order_value_reject(double order_value, double limit) {
    RiskRejectInfo r;
    r.rule_name = "max_order_value";
    r.reason = "单笔金额 " + std::to_string(order_value) + " 超过上限 " + std::to_string(limit);
    return r;
}

/// 该价格类型是否使用限价单最大手数。市价单（CTP `AnyPrice`）用市价上限；其余
/// （限价 / FAK / FOK 在 CTP 侧都是 `LimitPrice`）用限价上限。
bool is_market_price_type(dztrader::PriceType t) noexcept {
    return t == dztrader::PriceType::Market;
}

/// 两个「不检查」语义的阈值取更严者：`<= 0` 表示该来源未提供，不参与比较；
/// 都未提供返回 0（= 不检查）。
std::int32_t stricter_volume_limit(std::int32_t configured, std::int32_t instrument) noexcept {
    const std::int32_t a = configured > 0 ? configured : 0;
    const std::int32_t b = instrument > 0 ? instrument : 0;
    if (a == 0) return b;
    if (b == 0) return a;
    return a < b ? a : b;
}

}  // namespace

std::optional<RiskRejectInfo> check_order_risk(const dztrader::OrderReq& req,
                                               const RiskContext& ctx) noexcept {
    // 关闭时 [[likely]] 分支预测, 几乎零开销（ADR 0068 决策 8：一条分支跳过全部拦截规则）
    if (!ctx.enabled) [[likely]] {
        return std::nullopt;
    }

    // 规则 1: 价格必须是 price_tick 整数倍（合规 §5.4.1 测试点 2 / #577 容差判在价格空间）
    if (ctx.price_tick > 0.0) {
        // 容差判在价格空间（#577）：旧实现把 1e-9 绝对容差施加在 price/tick 的比率空间，
        // 等效价格空间容差随 ratio 增大而收紧，合法价被误拒。口径与均价未变判定共用
        // prices_within_tolerance（机制、公式与失效边界见 td_price_tolerance.h）。
        // 归一为整数 tick 数（llround 的定义域是 [LLONG_MIN, LLONG_MAX]；NaN/±inf 与越界
        // 比率不可能落在网格上，`price_to_tick_units` 显式返回 nullopt 即拒单。实盘
        // price/tick <= ~1e8，走不到越界分支）。
        const std::optional<std::int64_t> ticks = price_to_tick_units(req.price, ctx.price_tick);
        if (!ticks.has_value()) {
            return make_price_tick_reject(req.price, ctx.price_tick);
        }
        const double snapped = static_cast<double>(*ticks) * ctx.price_tick;
        if (!prices_within_tolerance(req.price, snapped)) {
            return make_price_tick_reject(req.price, ctx.price_tick);
        }
    }

    // 规则 2: 单笔手数 <= 上限（配置层与合约层取更严者；合约字段 <= 0 = 柜台未提供）
    const std::int32_t volume_limit = stricter_volume_limit(
        ctx.max_order_volume, is_market_price_type(req.price_type) ? ctx.max_market_order_volume
                                                                   : ctx.max_limit_order_volume);
    if (volume_limit > 0 && req.volume > volume_limit) {
        return make_max_order_volume_reject(req.volume, volume_limit);
    }

    // 规则 3: 单笔金额 <= 配置上限（0 = 不检查）
    //
    // 市价单跳过：CTP `AnyPrice` 忽略 price，成交价在发单前不可知，用 price=0 算出来的金额
    // 恒为 0 会让本规则对市价单恒不触发——这是**显式**选择而非漏判，市价单的敞口由手数上限
    // 兜底（该规则对市价单生效）。合约乘数未知（<= 0）时同样算不出金额，不检查。
    if (ctx.max_order_value > 0.0 && !is_market_price_type(req.price_type) &&
        ctx.volume_multiple > 0.0) {
        const double order_value =
            static_cast<double>(req.volume) * req.price * ctx.volume_multiple;
        if (order_value > ctx.max_order_value) {
            return make_max_order_value_reject(order_value, ctx.max_order_value);
        }
    }

    return std::nullopt;
}

}  // namespace dztrader::ctp
