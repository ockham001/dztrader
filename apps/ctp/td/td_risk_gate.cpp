#include "td/td_risk_gate.h"

#include <cmath>
#include <string>

#include "td/td_price_tolerance.h"

namespace dztrader::ctp {

namespace {

/// llround 入参的宽松上限：2^63 ≈ 9.223e18，取 9.2e18 保证不越界。
/// 超出后 [c.math.round] 属于域错误，而 check_order 是 noexcept，必须显式拦掉。
constexpr double kMaxTickUnits = 9.2e18;

RiskReject make_price_tick_reject(double price, double tick) {
    RiskReject r;
    r.rule_name = "price_tick";
    r.reason =
        "价格 " + std::to_string(price) + " 不是最小变动价位 " + std::to_string(tick) + " 的整数倍";
    return r;
}

}  // namespace

RiskGate::RiskGate(bool enabled, RiskConfig config)
    : enabled_(enabled),
      config_(config) {}

void RiskGate::set_enabled(bool enabled) noexcept {
    enabled_.store(enabled, std::memory_order_release);
}

bool RiskGate::enabled() const noexcept { return enabled_.load(std::memory_order_acquire); }

std::optional<RiskReject> RiskGate::check_order(const DzOrderReq& req,
                                                const AccountContext& ctx) noexcept {
    // 关闭时 [[likely]] 分支预测, 几乎零开销
    if (!enabled_.load(std::memory_order_acquire)) [[likely]] {
        return std::nullopt;
    }

    // 规则 1: 单笔数量上限
    if (config_.max_order_volume > 0 && req.volume > config_.max_order_volume) {
        RiskReject r;
        r.rule_name = "max_order_volume";
        r.reason = "单笔数量 " + std::to_string(req.volume) + " 超过上限 " +
                   std::to_string(config_.max_order_volume);
        return r;
    }

    // 规则 2: 价格必须是 price_tick 整数倍
    if (config_.check_price_tick && ctx.price_tick > 0.0) {
        // 容差判在价格空间（#577）：旧实现把 1e-9 绝对容差施加在 price/tick 的比率空间，
        // 等效价格空间容差只有 1e-9×tick 且随 ratio 增大而相对收紧（ratio≈1e4 时约 450 ULP，
        // ratio>4.5e6 时不足 1 ULP），合法价被误拒。口径与均价未变判定共用
        // prices_within_tolerance（td_price_tolerance.h，含适用域与失效边界）。
        const double units = req.price / ctx.price_tick;
        // llround 的定义域是 [LLONG_MIN, LLONG_MAX]；NaN/±inf 与越界比率不可能落在网格上，
        // 显式判非法（实盘 price/tick <= ~1e8，走不到这个分支）。
        if (!std::isfinite(units) || std::abs(units) >= kMaxTickUnits) {
            return make_price_tick_reject(req.price, ctx.price_tick);
        }
        const auto ticks = std::llround(units);
        const double snapped = static_cast<double>(ticks) * ctx.price_tick;
        if (!prices_within_tolerance(req.price, snapped)) {
            return make_price_tick_reject(req.price, ctx.price_tick);
        }
    }

    return std::nullopt;
}

std::optional<RiskReject> RiskGate::check_cancel(const DzOrderReq& req,
                                                 const AccountContext& ctx) noexcept {
    (void)req;
    (void)ctx;
    return std::nullopt;
}

}  // namespace dztrader::ctp
