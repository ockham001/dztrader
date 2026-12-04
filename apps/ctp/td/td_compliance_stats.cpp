#include "td/td_compliance_stats.h"

#include <cmath>
#include <functional>
#include <utility>

namespace dztrader::ctp {

namespace {

/// `llround` 入参的宽松上限（与 `td_risk_gate.cpp` 同口径）：2^63 ≈ 9.223e18，取 9.2e18
/// 保证不越界；非有限值 / 越界值一律归一为 0（见头文件 `normalize_price_ticks` 注释）。
constexpr double kMaxTickUnits = 9.2e18;

/// `price_tick <= 0`（柜台未提供）时的定点精度：1e-6 覆盖期货报价的常见小数位，
/// 同时让 `552.4` 与 `552.40000001` 归一成同一个整数。
constexpr double kFallbackPriceUnit = 1e-6;

std::size_t hash_combine(std::size_t seed, std::size_t value) noexcept {
    // boost::hash_combine 的常用形态；常量取 64 位黄金比率的截断。
    return seed ^ (value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2));
}

}  // namespace

const char* compliance_metric_name(ComplianceMetric metric) noexcept {
    switch (metric) {
        case ComplianceMetric::OrderCount:
            return "order_count";
        case ComplianceMetric::OrderCancelCount:
            return "order_cancel_count";
        case ComplianceMetric::DuplicateCount:
            return "duplicate_count";
    }
    return "order_count";  // 防御：未枚举值按第一项处理，不返回空指针
}

std::int64_t normalize_price_ticks(double price, double price_tick) noexcept {
    const double unit = price_tick > 0.0 ? price_tick : kFallbackPriceUnit;
    const double units = price / unit;
    if (!std::isfinite(units) || std::abs(units) >= kMaxTickUnits) {
        return 0;
    }
    return std::llround(units);
}

ComplianceOrderKey make_compliance_key(std::string_view instrument_id,
                                       DzDirection direction,
                                       DzVolume volume,
                                       double price,
                                       double price_tick) {
    return ComplianceOrderKey{
        .instrument_id = std::string(instrument_id),
        .direction = direction,
        .volume = volume,
        .price_ticks = normalize_price_ticks(price, price_tick),
    };
}

std::size_t ComplianceStats::KeyHash::operator()(const ComplianceOrderKey& key) const noexcept {
    std::size_t seed = std::hash<std::string>{}(key.instrument_id);
    seed = hash_combine(seed, std::hash<std::int32_t>{}(static_cast<std::int32_t>(key.direction)));
    seed = hash_combine(seed, std::hash<std::int32_t>{}(key.volume));
    seed = hash_combine(seed, std::hash<std::int64_t>{}(key.price_ticks));
    return seed;
}

std::int32_t ComplianceStats::metric_current(ComplianceMetric metric) const noexcept {
    switch (metric) {
        case ComplianceMetric::OrderCount:
            return counters_.order_count;
        case ComplianceMetric::OrderCancelCount:
            return counters_.order_cancel_count();
        case ComplianceMetric::DuplicateCount:
            return counters_.duplicate_count();
    }
    return 0;
}

std::int32_t ComplianceStats::metric_threshold(ComplianceMetric metric) const noexcept {
    switch (metric) {
        case ComplianceMetric::OrderCount:
            return thresholds_.order_count;
        case ComplianceMetric::OrderCancelCount:
            return thresholds_.order_cancel_count;
        case ComplianceMetric::DuplicateCount:
            return thresholds_.duplicate_count;
    }
    return 0;
}

std::int32_t& ComplianceStats::crossed_flag(ComplianceMetric metric) noexcept {
    return crossed_[static_cast<std::size_t>(metric)];
}

std::vector<ComplianceAlert> ComplianceStats::set_config(bool risk_enabled,
                                                         const ComplianceThresholds& thresholds) {
    risk_enabled_ = risk_enabled;
    thresholds_ = thresholds;
    // 配置变化后「已达阈值」立即判定：开关关→开 / 阈值下调都可能让当前值瞬间达到阈值。
    // crossed_ 保证同一次越限只报一次；阈值调高到当前值以上会清掉标志，将来再穿越时重新报。
    return check_reached();
}

std::vector<ComplianceAlert> ComplianceStats::on_order_sent(const ComplianceOrderEvent& event) {
    ++counters_.order_count;
    if (risk_enabled_) {
        // 重复报单的键构造是唯一有热路径成本的一项（拼合约 + 归一价格）：放在开关后面
        // （ADR 0070 Consequences）。分类按**该 leg 解析后的开平**——AUTO 父单的开平保留
        // AUTO，不能用来区分「重复开仓 / 重复平仓」。
        const ComplianceOrderKey key = make_compliance_key(
            event.instrument_id, event.direction, event.volume, event.price, event.price_tick);
        auto& seen = event.is_open ? open_keys_ : close_keys_;
        if (!seen.insert(key).second) {
            if (event.is_open) {
                ++counters_.duplicate_open_count;
            } else {
                ++counters_.duplicate_close_count;
            }
        }
    }
    return check_crossings();
}

std::vector<ComplianceAlert> ComplianceStats::on_cancel_sent(DzOrderId order_id,
                                                             std::int32_t legs_sent) {
    if (legs_sent <= 0) {
        return {};  // 没有报文出去：不是「撤单笔数」，也不做重复判定
    }
    counters_.cancel_count += legs_sent;
    if (risk_enabled_) {
        const auto it = cancel_key_by_order_.find(order_id);
        if (it != cancel_key_by_order_.end()) {
            // 同一个父单的一次撤单即使拆成 N 个 leg 也只判一次重复：报文数进
            // `cancel_count`，重复语义按「撤单指令」计，不按 leg 放大。
            if (!cancel_keys_.insert(it->second).second) {
                ++counters_.duplicate_cancel_count;
            }
        }
        // 查不到键 = 外部单 / 会话重启前下的单：没有四元组可比，只计数不判重。
    }
    return check_crossings();
}

void ComplianceStats::remember_cancel_key(DzOrderId order_id, ComplianceOrderKey key) {
    cancel_key_by_order_[order_id] = std::move(key);
}

void ComplianceStats::reset() {
    counters_ = ComplianceCounters{};
    open_keys_.clear();
    close_keys_.clear();
    cancel_keys_.clear();
    cancel_key_by_order_.clear();
    for (std::size_t i = 0; i < 3; ++i) {
        last_value_[i] = 0;
        crossed_[i] = 0;
    }
}

std::vector<ComplianceAlert> ComplianceStats::check_crossings() {
    std::vector<ComplianceAlert> alerts;
    for (std::size_t i = 0; i < 3; ++i) {
        const auto metric = static_cast<ComplianceMetric>(i);
        const std::int32_t current = metric_current(metric);
        const std::int32_t threshold = metric_threshold(metric);
        std::int32_t& crossed = crossed_flag(metric);
        if (!risk_enabled_ || threshold <= 0) {
            // 关闭 / 阈值 0 = 不检查：清掉越限标志，将来打开时按「已达」重新判定。
            crossed = 0;
            last_value_[i] = current;
            continue;
        }
        // 穿越判据：上一笔 < 阈值 ≤ 这一笔（不是 ==）。计数当日只增，日切由 reset 归零。
        if (!crossed && last_value_[i] < threshold && current >= threshold) {
            alerts.push_back(
                ComplianceAlert{.metric = metric, .current = current, .threshold = threshold});
            crossed = 1;
        } else if (current < threshold) {
            crossed = 0;  // 防御：计数理论上不回退，但阈值变化后可能落入阈值以下
        }
        last_value_[i] = current;
    }
    return alerts;
}

std::vector<ComplianceAlert> ComplianceStats::check_reached() {
    std::vector<ComplianceAlert> alerts;
    for (std::size_t i = 0; i < 3; ++i) {
        const auto metric = static_cast<ComplianceMetric>(i);
        const std::int32_t current = metric_current(metric);
        const std::int32_t threshold = metric_threshold(metric);
        std::int32_t& crossed = crossed_flag(metric);
        if (!risk_enabled_ || threshold <= 0) {
            crossed = 0;
        } else if (current >= threshold) {
            if (!crossed) {
                alerts.push_back(
                    ComplianceAlert{.metric = metric, .current = current, .threshold = threshold});
                crossed = 1;
            }
        } else {
            crossed = 0;  // 阈值被调高到当前值以上：将来再次穿越时重新报
        }
        last_value_[i] = current;
    }
    return alerts;
}

nlohmann::json compliance_counters_json(const ComplianceCounters& counters) {
    return {
        {"order_count", counters.order_count},
        {"cancel_count", counters.cancel_count},
        {"duplicate_open_count", counters.duplicate_open_count},
        {"duplicate_close_count", counters.duplicate_close_count},
        {"duplicate_cancel_count", counters.duplicate_cancel_count},
    };
}

}  // namespace dztrader::ctp
