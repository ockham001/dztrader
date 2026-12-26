#include "td_row_json.h"

#include "td_list_query.h"

#include <dztrader/data_type.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dztrader::webui {

namespace {

/// 枚举 → 契约 rest §2.9.3 的 PascalCase 字符串。
/// 未知取值（DB 被手工改写等）一律输出 `Unknown`，不冒充任何真实取值——
/// 契约明文「未知值必须原样显示为未知，不得映射到其他值」。
std::string direction_text(int value) {
    switch (value) {
        case DZ_DIRECTION_LONG:
            return "Long";
        case DZ_DIRECTION_NET:
            return "Net";
        case DZ_DIRECTION_SHORT:
            return "Short";
        case DZ_DIRECTION_UNKNOWN:
            return "Unknown";
        default:
            SPDLOG_DEBUG("unknown td direction | value={}", value);
            return "Unknown";
    }
}

std::string position_effect_text(int value) {
    switch (value) {
        case DZ_POSITION_EFFECT_AUTO:
            return "Auto";
        case DZ_POSITION_EFFECT_OPEN:
            return "Open";
        case DZ_POSITION_EFFECT_CLOSE:
            return "Close";
        case DZ_POSITION_EFFECT_CLOSE_TODAY:
            return "CloseToday";
        case DZ_POSITION_EFFECT_CLOSE_YESTDAY:
            return "CloseYesterday";
        case DZ_POSITION_EFFECT_UNKNOWN:
            return "Unknown";
        default:
            SPDLOG_DEBUG("unknown td position effect | value={}", value);
            return "Unknown";
    }
}

std::string price_type_text(int value) {
    switch (value) {
        case DZ_PRICE_LIMIT:
            return "Limit";
        case DZ_PRICE_MARKET:
            return "Market";
        case DZ_PRICE_STOP:
            return "Stop";
        case DZ_PRICE_FAK:
            return "Fak";
        case DZ_PRICE_FOK:
            return "Fok";
        case DZ_PRICE_RFQ:
            return "Rfq";
        case DZ_PRICE_UNKNOWN:
            return "Unknown";
        default:
            SPDLOG_DEBUG("unknown td price type | value={}", value);
            return "Unknown";
    }
}

std::string status_text(int value) {
    switch (value) {
        case DZ_ORDER_SUBMITTING:
            return "Submitting";
        case DZ_ORDER_NOT_TRADED:
            return "NotTraded";
        case DZ_ORDER_PART_TRADED:
            return "PartTraded";
        case DZ_ORDER_ALL_TRADED:
            return "AllTraded";
        case DZ_ORDER_CANCELLED:
            return "Cancelled";
        case DZ_ORDER_REJECTED:
            return "Rejected";
        case DZ_ORDER_PART_TRADED_CANCELLED:
            // #581 / ADR 0067 决策 6：父单部分成交后全部 leg 终止的聚合终态。
            return "PartTradedCancelled";
        case DZ_ORDER_UNKNOWN:
            return "Unknown";
        default:
            SPDLOG_DEBUG("unknown td order status | value={}", value);
            return "Unknown";
    }
}

/// 最小整数 d ∈ [0, 8] 使 `value × 10^d` 与最近整数之差 ≤ 1e-9（契约 rest §2.9.6 的
/// 浮点安全口径，不做字符串猜测）；无法确定返回 nullopt。仅用于 `price_tick`（量级小，
/// 绝对容差成立）。
std::optional<int> tick_decimals(double value) {
    if (!std::isfinite(value) || value <= 0.0) {
        return std::nullopt;
    }
    double scaled = value;
    for (int decimals = 0; decimals <= 8; ++decimals) {
        const double nearest = std::round(scaled);
        if (std::abs(scaled - nearest) <= 1e-9) {
            return decimals;
        }
        scaled *= 10.0;
    }
    return std::nullopt;
}

/// 价格的最短十进制表示的小数位数（契约 rest §2.9.6 的兜底口径）。
/// 用 `std::to_chars` 的最短往返表示（如 3512.35 → "3512.35"、123456.789 → "123456.789"），
/// 而不是对 `value × 10^d` 做绝对容差比较——后者在价格量级大时会因浮点尾差误判。
std::optional<int> shortest_decimals(double value) {
    if (!std::isfinite(value)) {
        return std::nullopt;
    }
    std::array<char, 64> buffer{};
    const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    if (result.ec != std::errc{}) {
        return std::nullopt;
    }
    const std::string_view text(buffer.data(), static_cast<size_t>(result.ptr - buffer.data()));
    // 计数小数点后的位数；科学计数法（如 "1e+06"）需扣除正指数。
    const auto exponent_pos = text.find_first_of("eE");
    const std::string_view mantissa = text.substr(0, exponent_pos);
    int exponent = 0;
    if (exponent_pos != std::string_view::npos) {
        const std::string_view exponent_text = text.substr(exponent_pos + 1);
        const auto parsed = std::from_chars(exponent_text.data(),
                                            exponent_text.data() + exponent_text.size(), exponent);
        if (parsed.ec != std::errc{}) {
            return std::nullopt;
        }
    }
    const auto dot = mantissa.find('.');
    int fraction_digits = 0;
    if (dot != std::string_view::npos) {
        fraction_digits = static_cast<int>(mantissa.size() - dot - 1);
    }
    const int decimals = std::max(0, fraction_digits - exponent);
    if (decimals > 8) {
        return std::nullopt;  // 契约范围 [0, 8]；超出按「仍无法确定」处理
    }
    return decimals;
}

/// 递归删除对象中任何键名（ASCII 小写化）含 `password` 的键（契约 rest §2.9.20 的
/// 纵深防御：ext 永不返回密码，嵌套对象/数组同样处理）。
void strip_password_keys(nlohmann::json& value) {
    if (value.is_object()) {
        std::vector<std::string> keys_to_remove;
        for (auto it = value.begin(); it != value.end(); ++it) {
            std::string lowered = it.key();
            for (char& ch : lowered) {
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            if (lowered.find("password") != std::string::npos) {
                keys_to_remove.push_back(it.key());
            }
        }
        for (const auto& key : keys_to_remove) {
            value.erase(key);
        }
        for (auto& [unused_key, child] : value.items()) {
            (void)unused_key;
            strip_password_keys(child);
        }
    } else if (value.is_array()) {
        for (auto& child : value) {
            strip_password_keys(child);
        }
    }
}

/// `ext` 列文本 → 可返回的 JSON 对象（契约 rest §2.9.20）：非法 JSON 或非对象 → `{}`；
/// 解析后删除任何键名 lower 含 `password` 的键。
nlohmann::json transfer_ext_json(const std::string& raw) {
    nlohmann::json parsed = nlohmann::json::parse(raw, /*cb=*/nullptr, /*allow_exceptions=*/false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        return nlohmann::json::object();
    }
    strip_password_keys(parsed);
    return parsed;
}

}  // namespace

nlohmann::json td_order_row_json(const TdOrderRecord& row, int price_decimals) {
    return {
        {"account_id", row.account_id},
        {"date", row.date},
        {"order_id", row.order_id},
        {"strategy_id", row.strategy_id},
        {"instrument_id", row.instrument_id},
        {"exchange_id", row.exchange_id},
        {"direction", direction_text(row.direction)},
        {"position_effect", position_effect_text(row.position_effect)},
        {"price_type", price_type_text(row.price_type)},
        {"status", status_text(row.status)},
        {"price", row.price},
        {"volume", row.volume},
        {"volume_traded", row.volume_traded},
        {"remark", row.remark},
        {"time", row.time},
        {"avg_price",
         row.volume_traded == 0 ? nlohmann::json(nullptr) : nlohmann::json(row.avg_price)},
        {"price_decimals", price_decimals},
        {"avg_price_decimals", td_avg_price_decimals(price_decimals)},
        {"seq", row.seq},
        {"sort_key", td_order_sort_key(row.time, row.order_id)},
    };
}

nlohmann::json td_trade_row_json(const TdTradeRecord& row, int price_decimals) {
    return {
        {"account_id", row.account_id},
        {"date", row.date},
        {"trade_id", row.trade_id},
        {"order_id", row.order_id},
        {"strategy_id", row.strategy_id},
        {"instrument_id", row.instrument_id},
        {"exchange_id", row.exchange_id},
        {"direction", direction_text(row.direction)},
        {"position_effect", position_effect_text(row.position_effect)},
        {"price", row.price},
        {"volume", row.volume},
        {"time", row.time},
        {"price_decimals", price_decimals},
        {"seq", row.seq},
        {"sort_key", td_trade_sort_key(row.time, row.account_id, row.exchange_id, row.trade_id)},
    };
}

nlohmann::json td_position_row_json(const TdPositionRecord& row, int price_decimals) {
    return {
        {"account_id", row.account_id},
        {"date", row.date},
        {"instrument_id", row.instrument_id},
        {"exchange_id", row.exchange_id},
        {"direction", direction_text(row.direction)},
        {"volume", row.volume},
        {"frozen_volume", row.frozen_volume},
        {"today_volume", row.today_volume},
        {"yd_volume", row.yd_volume},
        {"price", row.price},
        {"open_price", row.open_price},
        {"price_decimals", price_decimals},
        {"seq", row.seq},
    };
}

nlohmann::json td_trading_account_row_json(const TdTradingAccountRecord& row) {
    // 键序与契约 rest §2.9.4 资金行字段表一致；序列化本身不依赖顺序（契约只约束键名与语义）。
    return {
        {"account_id", row.account_id},
        {"date", row.date},
        {"has_data", true},
        {"balance", row.balance},
        {"available", row.available},
        {"frozen", row.frozen},
        {"commission", row.commission},
        {"margin", row.margin},
        {"withdraw_quota", row.withdraw_quota},
        {"deposit", row.deposit},
        {"withdraw", row.withdraw},
        {"seq", row.seq},
    };
}

nlohmann::json td_transfer_serial_row_json(const TdTransferSerialRecord& row) {
    // 契约 rest §2.9.20 行字段表：只有这 7 个字段；内部列（gateway/serial_key/seq/
    // 排序键）一律不返回。
    return {
        {"account_id", row.account_id},      {"date", row.date},     {"time", row.time},
        {"direction", row.direction},        {"amount", row.amount}, {"status", row.status},
        {"ext", transfer_ext_json(row.ext)},
    };
}

nlohmann::json td_trading_account_empty_row_json(const std::string& account_id) {
    // 契约 rest §2.9.4：无记录账户仍返回一行；字段全 null（不得用 0 冒充）。
    return {
        {"account_id", account_id}, {"date", nullptr},      {"has_data", false},
        {"balance", nullptr},       {"available", nullptr}, {"frozen", nullptr},
        {"commission", nullptr},    {"margin", nullptr},    {"withdraw_quota", nullptr},
        {"deposit", nullptr},       {"withdraw", nullptr},  {"seq", nullptr},
    };
}

int td_price_decimals(double price_tick, double price) {
    if (const auto from_tick = tick_decimals(price_tick); from_tick.has_value()) {
        return *from_tick;
    }
    if (const auto from_price = shortest_decimals(price); from_price.has_value()) {
        return *from_price;
    }
    return 0;
}

int td_avg_price_decimals(int price_decimals) { return std::clamp(price_decimals + 2, 2, 6); }

std::string td_order_sort_key(int32_t time, int64_t order_id) {
    return std::format("{:05d}-{:020d}", td_time_anchor(time), order_id);
}

std::string td_trade_sort_key(int32_t time,
                              const std::string& account_id,
                              const std::string& exchange_id,
                              const std::string& trade_id) {
    return std::format("{:05d}-{}-{}-{}", td_time_anchor(time), td_hex_encode(account_id),
                       td_hex_encode(exchange_id), td_hex_encode(trade_id));
}

}  // namespace dztrader::webui
