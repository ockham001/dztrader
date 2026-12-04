#ifndef DZTRADER_CTP_TD_PRICE_TOLERANCE_H_
#define DZTRADER_CTP_TD_PRICE_TOLERANCE_H_

#include <algorithm>
#include <cmath>

namespace dztrader::ctp {

/// 价格空间的浮点容差：两个价格值是否可视为同一个价 (#577)。
///
/// @details
/// **为什么判在价格空间而不是比率空间**：最小变动价位（tick）判定的旧实现把 1e-9
/// 绝对容差施加在 `price/tick` 上。换算回价格空间，等效容差只有 `1e-9 × tick`，且
/// 随比率 `n = price/tick` 增大而相对收紧：`n≈1e4` 时仅剩 1e-13 相对量级（约 450 ULP），
/// `n > 4.5e6` 时不足 1 ULP——合法价经任何一次运算舍入都可能被误拒（#577 的两个已知
/// 样本：100.00000000001425 / 0.01、2000.0000000003176 / 0.20，价格空间只偏离 tick
/// 十亿分之一量级，却因比率空间容差过紧被拒）。在价格空间用相对容差则与价格量级
/// 同步，不再随 tick 变小而收紧。
///
/// **公式**：`tol = max(|lhs|, |rhs|, 1.0) × 1e-12`，`|lhs - rhs| <= tol` 视为同一个价。
/// - 下界 1.0：避免近零价（0.x）的相对容差塌成 0；
/// - 1e-12 相对量级：double 在量级 P 处的 ULP 约 `P × 2.2e-16`，本容差约 4500 ULP，
///   足以吸收若干次乘/除/累加的舍入，又远小于任何真实价格差。
///
/// **适用域与失效边界**（两条调用路径共用本函数，边界不同）：
/// - tick 判定（`check_order_risk`）：要区分相邻网格，容差必须小于半个 tick。设比率
///   `n = price/tick`，则 `tol ≈ n × tick × 1e-12`，`tol < tick/2` 要求 `n < 5e11`。
///   `n ≳ 5e11` 起半个 tick 的偏差会被当作「在网格上」（假接受）；`n ≳ 4.5e15` 时
///   double 的 ULP 已超过 tick，网格本身不可分辨；`n >= 2^63` 时 `llround` 定义域
///   错误（`check_order_risk` 已显式拦截，见 td_risk_gate.cpp）。实盘期货 `n <= ~1e8`
///   （如 3900 点 / 0.2 = 19500、国债 100 / 0.005 = 20000），距首条边界约 3.7 个数量级。
/// - 均价未变判定（avg_price_unchanged）：能漏掉的最小变化约为 `P × 1e-12`
///   （P=3500 时 3.5e-9），远小于任何有业务意义的均价变化，因此只适合「要不要多推一条
///   帧」的判定；**不得**用于舍入、落库值或任何金额精度敏感的比较。若将来需要分辨
///   精度高于 `P × 1e-12` 的变化，本函数在该量级上失效。
///
/// 非有限值：只认同号的精确相等（+inf vs +inf）；NaN 与任何值（含 NaN）都判不同。
///
/// @param lhs 价格值之一
/// @param rhs 价格值之二
/// @return 两个价格值在容差内视为同一个价时返回 true
[[nodiscard]] inline bool prices_within_tolerance(double lhs, double rhs) noexcept {
    if (lhs == rhs) {
        return true;  // 精确相等（含同号零）；同号无限也在此
    }
    if (!std::isfinite(lhs) || !std::isfinite(rhs)) {
        return false;  // 一边非有限且不精确相等 → 视为不同价
    }
    const double scale = std::max({std::abs(lhs), std::abs(rhs), 1.0});
    return std::abs(lhs - rhs) <= scale * 1e-12;
}

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_PRICE_TOLERANCE_H_
