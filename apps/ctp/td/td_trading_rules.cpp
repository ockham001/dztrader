#include "td/td_trading_rules.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <stdexcept>
#include <utility>

#include "td/td_order_plan.h"

namespace dztrader::ctp {

namespace {

/// 「本层有值则用本层」的逐字段挑选。三层的语义完全同构，因此只写一次。
template <typename T>
std::optional<T> pick_field(const std::optional<T>& instrument,
                            const std::optional<T>& product,
                            const std::optional<T>& global) {
    if (instrument.has_value()) {
        return instrument;
    }
    if (product.has_value()) {
        return product;
    }
    return global;
}

}  // namespace

void apply_trading_rules_patch(TradingRulesLayer* layer, const nlohmann::json& patch) {
    if (layer == nullptr) {
        throw std::invalid_argument("rules patch target is null");
    }
    if (!patch.is_object()) {
        throw std::invalid_argument("rules patch must be an object");
    }
    // AUTO 顺序表：整体替换（顺序表是一个有序整体，逐元素 patch 无法表达「换顺序」）。
    if (const auto it = patch.find("auto_sequence"); it != patch.end()) {
        if (it->is_null()) {
            layer->auto_sequence.reset();
        } else {
            TradingRulesLayer parsed;
            try {
                trading_rules_layer_from_json(nlohmann::json{{"auto_sequence", *it}}, parsed);
            } catch (const nlohmann::json::exception& e) {
                // 复用文件加载同一份校验实现（单一真相源），但**失败面必须统一**：配置 op 的
                // 契约是「抛 std::invalid_argument = 整次不生效」，nlohmann 异常会穿透
                // `commit_config_change` 的失败分支逃出主循环（配置变更不允许抛出）。
                throw std::invalid_argument(
                    std::format("auto_sequence invalid | error=\"{}\"", e.what()));
            }
            layer->auto_sequence = std::move(parsed.auto_sequence);
        }
    }
    // 阈值：字段缺失 = 保留；`null` = 清除本层覆盖；有值 = 覆盖。
    // 取值解码与文件加载共用同一份实现（含 int32 范围检查），失败面统一成 invalid_argument。
    if (const auto it = patch.find("max_order_volume"); it != patch.end()) {
        if (it->is_null()) {
            layer->max_order_volume.reset();
        } else {
            std::int32_t volume = 0;
            if (auto err = decode_trading_rules_int32(*it, "max_order_volume", &volume)) {
                throw std::invalid_argument(*err);
            }
            layer->max_order_volume = volume;
        }
    }
    if (const auto it = patch.find("max_order_value"); it != patch.end()) {
        if (it->is_null()) {
            layer->max_order_value.reset();
        } else {
            double value = 0.0;
            if (auto err = decode_trading_rules_double(*it, "max_order_value", &value)) {
                throw std::invalid_argument(*err);
            }
            layer->max_order_value = value;
        }
    }
}

std::optional<std::string> validate_trading_rules_key(std::string_view key, std::size_t max_bytes) {
    if (key.empty()) {
        return "empty";
    }
    if (key.size() > max_bytes) {
        return std::format("too long (max_bytes={} actual_bytes={})", max_bytes, key.size());
    }
    const bool charset_ok = std::all_of(key.begin(), key.end(), [](char c) {
        return c > 0x20 && c < 0x7f;  // 0x21..0x7e
    });
    if (!charset_ok) {
        return "charset invalid";
    }
    return std::nullopt;
}

std::optional<std::string> validate_trading_rules_layer(const TradingRulesLayer& layer) {
    if (layer.auto_sequence.has_value()) {
        for (const dztrader::PositionEffect effect : *layer.auto_sequence) {
            if (auto_sequence_element_name(effect)[0] == '\0') {
                return std::format("auto_sequence element invalid (value={})",
                                   static_cast<int>(effect));
            }
        }
        // AUTO 顺序表的四条**语义**规则（ADR 0069 决策 3）：非空 / 以开仓结尾 / 不允许重复 /
        // 开仓只能出现在末尾。判定实现在规划层的 `is_valid_auto_sequence`（唯一真相源）——
        // 此处复用而非另写一套：两处定义必然漂移成「配置放行、运行时拒单」的裂开形态
        // （#580 已把它登记为 #581 的验收项）。
        //
        // 配置期的**失败面统一为「整次 op 不生效」**（ADR 0068 决策 12）：本函数返回错误
        // 消息 → `validate()` 拒绝 → `commit_config_change` 在持久化之前返回 ValidateRejected，
        // 内存与磁盘都没变。
        if (layer.auto_sequence->size() > AutoSequence::kMaxElements) {
            // 长度先判：元素区不可信时不能拿去读 `elements[]`（AutoSequence 是定长数组，
            // 超长配置只能在 vector 里表达，这里按长度直接拒绝）。
            return std::format("auto_sequence too long (size={} max={})",
                               layer.auto_sequence->size(), AutoSequence::kMaxElements);
        }
        AutoSequence sequence{};
        sequence.size = static_cast<std::uint8_t>(layer.auto_sequence->size());
        for (std::size_t i = 0; i < layer.auto_sequence->size(); ++i) {
            sequence.elements[i] = (*layer.auto_sequence)[i];
        }
        if (!is_valid_auto_sequence(sequence)) {
            return "auto_sequence invalid: must be non-empty, end with Open, no duplicates, "
                   "and Open only at the end";
        }
    }
    if (layer.max_order_volume.has_value() && *layer.max_order_volume < 0) {
        return std::format("max_order_volume negative (value={})", *layer.max_order_volume);
    }
    if (layer.max_order_value.has_value() &&
        (!std::isfinite(*layer.max_order_value) || *layer.max_order_value < 0.0)) {
        // 非有限值（NaN/inf）在比较里恒假，等于「这条规则永不生效」——配置看着生效了却
        // 什么都没拦住，属最难诊断的形态，因此写入期直接拒绝。
        return std::format("max_order_value invalid (value={})", *layer.max_order_value);
    }
    return std::nullopt;
}

// ============================================================================
// 出厂默认
// ============================================================================

AutoSequence factory_default_auto_sequence() noexcept {
    AutoSequence sequence{};
    sequence.elements[0] = dztrader::PositionEffect::CloseYesterday;
    sequence.elements[1] = dztrader::PositionEffect::CloseToday;
    sequence.elements[2] = dztrader::PositionEffect::Open;
    sequence.size = 3;
    return sequence;
}

// ============================================================================
// RulesArena
// ============================================================================

bool RulesArena::Key::operator==(const Key& other) const noexcept {
    if (size != other.size || risk_enabled != other.risk_enabled ||
        max_order_volume != other.max_order_volume || max_order_value != other.max_order_value) {
        return false;
    }
    return std::equal(elements.begin(), elements.begin() + size, other.elements.begin());
}

std::size_t RulesArena::KeyHash::operator()(const Key& key) const noexcept {
    // 逐字段混合：不用结构体字节哈希（padding 未定义），也不用 std::hash<double> 的
    // 平台实现细节做业务判据——这里只是哈希，相等仍由 Key::operator== 决定。
    std::size_t h = 0xcbf29ce484222325ULL;  // FNV-1a offset basis
    const auto mix = [&h](std::uint64_t v) {
        h ^= static_cast<std::size_t>(v);
        h *= 0x100000001b3ULL;
    };
    mix(key.size);
    for (std::size_t i = 0; i < key.size; ++i) {
        mix(static_cast<std::uint8_t>(key.elements[i]));
    }
    mix(key.risk_enabled ? 1u : 0u);
    mix(static_cast<std::uint32_t>(key.max_order_volume));
    std::uint64_t value_bits = 0;
    static_assert(sizeof(value_bits) == sizeof(key.max_order_value));
    std::memcpy(&value_bits, &key.max_order_value, sizeof(value_bits));
    mix(value_bits);
    return h;
}

RulesArena::Key RulesArena::make_key(const ResolvedRules& rules) noexcept {
    Key key;
    // 夹到数组容量：`size` 由布局层写，正常不会越界，但去重键的 `==` 会按它遍历数组，
    // 一个坏值就是越界读（同内容误判/崩溃两种后果都难查），这里不信任它。
    key.size = static_cast<std::uint8_t>(std::min<std::size_t>(
        rules.order_plan_rules.auto_sequence.size, AutoSequence::kMaxElements));
    std::copy_n(rules.order_plan_rules.auto_sequence.elements.begin(), key.size,
                key.elements.begin());
    key.risk_enabled = rules.risk_enabled;
    key.max_order_volume = rules.max_order_volume;
    key.max_order_value = rules.max_order_value;
    return key;
}

const ResolvedRules* RulesArena::intern(const ResolvedRules& rules) {
    const Key key = make_key(rules);
    if (const auto it = index_.find(key); it != index_.end()) {
        return it->second;
    }
    blocks_.push_back(rules);
    const ResolvedRules* stored = &blocks_.back();
    index_.emplace(key, stored);
    return stored;
}

// ============================================================================
// TradingRulesSnapshot
// ============================================================================

TradingRulesSnapshot::TradingRulesSnapshot(TradingRulesLayer global,
                                           TradingRulesLayerMap products,
                                           TradingRulesLayerMap instruments,
                                           bool account_risk_enabled)
    : global_(std::move(global)),
      products_(std::move(products)),
      instruments_(std::move(instruments)),
      account_risk_enabled_(account_risk_enabled) {}

const ResolvedRules* TradingRulesSnapshot::resolve(std::string_view product_code,
                                                   std::string_view instrument_id) const {
    const TradingRulesLayer* product = nullptr;
    if (!product_code.empty()) {
        if (const auto it = products_.find(std::string(product_code)); it != products_.end()) {
            product = &it->second;
        }
    }
    const TradingRulesLayer* instrument = nullptr;
    if (!instrument_id.empty()) {
        if (const auto it = instruments_.find(std::string(instrument_id));
            it != instruments_.end()) {
            instrument = &it->second;
        }
    }

    ResolvedRules resolved;

    // AUTO 顺序表：合约 > 品种 > 全局 > 出厂默认。
    const std::optional<std::vector<dztrader::PositionEffect>>* sequence = nullptr;
    if (instrument != nullptr && instrument->auto_sequence.has_value()) {
        sequence = &instrument->auto_sequence;
    } else if (product != nullptr && product->auto_sequence.has_value()) {
        sequence = &product->auto_sequence;
    } else if (global_.auto_sequence.has_value()) {
        sequence = &global_.auto_sequence;
    }
    if (sequence == nullptr) {
        resolved.order_plan_rules.auto_sequence = factory_default_auto_sequence();
    } else {
        const std::vector<dztrader::PositionEffect>& configured = *(*sequence);
        AutoSequence& out = resolved.order_plan_rules.auto_sequence;
        out.size = static_cast<std::uint8_t>(
            std::min<std::size_t>(configured.size(), AutoSequence::kMaxElements));
        for (std::size_t i = 0; i < out.size; ++i) {
            out.elements[i] = configured[i];
        }
    }

    // 阈值：逐字段按「合约 > 品种 > 全局」，都没有则 0 = 不检查。
    const std::optional<std::int32_t> volume = pick_field<std::int32_t>(
        instrument != nullptr ? instrument->max_order_volume : std::nullopt,
        product != nullptr ? product->max_order_volume : std::nullopt, global_.max_order_volume);
    resolved.max_order_volume = volume.value_or(0);
    const std::optional<double> value = pick_field<double>(
        instrument != nullptr ? instrument->max_order_value : std::nullopt,
        product != nullptr ? product->max_order_value : std::nullopt, global_.max_order_value);
    resolved.max_order_value = value.value_or(0.0);

    // 风控开关：账户级输入，不经三层合并（ADR 0068 决策 9）。
    resolved.risk_enabled = account_risk_enabled_;

    return arena_.intern(resolved);
}

}  // namespace dztrader::ctp
