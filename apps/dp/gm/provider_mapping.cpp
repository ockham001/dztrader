/**
 * @file provider_mapping.cpp
 * @brief 掘金量化字段 → 合约暂存行映射（纯函数；#819）
 */
#include "provider_mapping.h"

#include <algorithm>
#include <cctype>
#include <string>

#include <dztrader/core/exchange.h>
#include <dztrader/data_type.h>
#include <dztrader/marketstore/instruments.h>

namespace dztrader::dp::gm {
namespace {

/// 小写 + 去空白（只处理 ASCII；看涨/看跌的中文词按原字节比较）
std::string normalize_token(std::string_view text) {
    std::string normalized;
    normalized.reserve(text.size());
    for (const char ch : text) {
        const unsigned char byte = static_cast<unsigned char>(ch);
        if (byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n') {
            continue;
        }
        normalized.push_back(static_cast<char>(std::tolower(byte)));
    }
    return normalized;
}

bool has_ascii_digit(std::string_view text) {
    return std::any_of(text.begin(), text.end(),
                       [](char ch) { return std::isdigit(static_cast<unsigned char>(ch)) != 0; });
}

/// 平台 `instrument_id` 构造（契约 §5：国内期货所不加后缀，其余加 `.交易所id`）
std::string make_instrument_id(std::string_view exchange, std::string_view native_id) {
    if (dztrader::is_cn_futures(exchange)) {
        return std::string(native_id);
    }
    return std::string(native_id) + "." + std::string(exchange);
}

}  // namespace

std::optional<std::int32_t> parse_iso_date_prefix(std::string_view text) {
    if (text.size() < 10) {
        return std::nullopt;
    }
    // 提供商日期带时区尾巴（`2026-12-11 00:00:00+08:00` / C++ 侧裸 `2026-12-11`），
    // 取前 10 字符交给 marketstore 的写端同款解析（日期编码只有那一份实现）。
    return marketstore::instrument_parse_date_text(text.substr(0, 10));
}

std::int32_t provider_date_to_days(std::string_view text) {
    const std::optional<std::int32_t> days = parse_iso_date_prefix(text);
    if (!days.has_value() || marketstore::instrument_date_is_na(*days)) {
        return 0;
    }
    return *days;
}

bool split_provider_symbol(std::string_view symbol, std::string& exchange, std::string& native_id) {
    const std::size_t dot = symbol.find('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= symbol.size()) {
        return false;
    }
    exchange = std::string(symbol.substr(0, dot));
    native_id = std::string(symbol.substr(dot + 1));
    return true;
}

bool provider_row_native_id(const ProviderRow& row, std::string& exchange, std::string& native_id) {
    std::string resolved_exchange = row.exchange;
    std::string resolved_native = row.sec_id;
    if (resolved_exchange.empty() || resolved_native.empty()) {
        std::string symbol_exchange;
        std::string symbol_native;
        if (split_provider_symbol(row.symbol, symbol_exchange, symbol_native)) {
            if (resolved_exchange.empty()) {
                resolved_exchange = std::move(symbol_exchange);
            }
            if (resolved_native.empty()) {
                resolved_native = std::move(symbol_native);
            }
        }
    }
    if (resolved_exchange.empty() || resolved_native.empty()) {
        return false;
    }
    exchange = std::move(resolved_exchange);
    native_id = std::move(resolved_native);
    return true;
}

bool provider_native_id_is_real_contract(std::string_view native_id) noexcept {
    return has_ascii_digit(native_id);
}

bool provider_row_is_real_contract(const ProviderRow& row) {
    std::string exchange;
    std::string native_id;
    if (!provider_row_native_id(row, exchange, native_id)) {
        return false;
    }
    return provider_native_id_is_real_contract(native_id);
}

std::int32_t map_provider_option_type(std::string_view option_type, std::string_view call_or_put) {
    // 看涨/看跌标记的提供方字段在两个列里都可能出现：先看语义列 call_or_put，再看 option_type
    for (const std::string_view raw : {call_or_put, option_type}) {
        const std::string token = normalize_token(raw);
        if (token.empty()) {
            continue;
        }
        if (token == "c" || token == "call" || token == "看涨" || token == "买权") {
            return DZ_OPTION_CALL;
        }
        if (token == "p" || token == "put" || token == "看跌" || token == "卖权") {
            return DZ_OPTION_PUT;
        }
    }
    return 0;
}

std::string map_provider_underlying_id(std::string_view underlying_symbol,
                                       std::string_view option_exchange) {
    if (underlying_symbol.empty()) {
        return {};
    }
    std::string exchange;
    std::string native_id;
    if (!split_provider_symbol(underlying_symbol, exchange, native_id)) {
        // 无交易所前缀时按「与期权同一交易所的原生代码」处理（v1 六家同所）
        exchange = std::string(option_exchange);
        native_id = std::string(underlying_symbol);
    }
    if (native_id.empty() || exchange.empty()) {
        return {};
    }
    // 未登记交易所 fail-closed（`libs/core` 注册表是唯一真相源）
    if (dztrader::find_exchange(exchange) == nullptr) {
        return {};
    }
    return make_instrument_id(exchange, native_id);
}

MappedRecordResult map_provider_row(const ProviderRow& row, FetchProductClass product_class) {
    std::string exchange;
    std::string native_id;
    if (!provider_row_native_id(row, exchange, native_id)) {
        return {std::nullopt, "missing_instrument_id"};
    }
    // 虚拟 / 连续合约：`sec_id` 无月份数字（主力 `IC`、连一 `IF00` …），不是可交易合约，
    // 且不同变体共用同一 `sec_id`（写入会撞暂存表主键）。先于交易所校验判定，
    // 让跳过统计只反映「提供商数据里的非合约行」。
    if (!provider_native_id_is_real_contract(native_id)) {
        return {std::nullopt, "virtual_contract"};
    }
    if (!is_supported_exchange(exchange) || dztrader::find_exchange(exchange) == nullptr) {
        return {std::nullopt, "unsupported_exchange"};
    }

    marketstore::InstrumentRecord record;
    record.instrument_id = make_instrument_id(exchange, native_id);
    record.exchange_id = exchange;
    record.instrument_name = row.sec_name;
    record.product_class = std::string(fetch_product_class_token(product_class));
    // `product_id` / `step_size` / `updated_at` 交给导入应用层（契约 §4.2 / §5.2）：
    // 取数侧不重建 product_id、不猜平台常量、不写提交时间戳（暂存行保持 NULL）。
    record.product_id.clear();
    record.contract_size = row.multiplier > 0 ? row.multiplier : 0.0;
    record.step_size = 0.0;
    record.price_tick = row.price_tick > 0 ? row.price_tick : 0.0;
    record.list_date = provider_date_to_days(row.listed_date);
    record.last_trade_date = provider_date_to_days(row.delisted_date);
    record.option_type = 0;
    record.option_strike = 0.0;
    record.underlying_id.clear();
    record.updated_at = 0;

    if (product_class == FetchProductClass::Option) {
        const std::int32_t option_type = map_provider_option_type(row.option_type, row.call_or_put);
        if (option_type == 0) {
            // 期权行拿不到看涨/看跌标记 = 该行写进合约表也只能是残缺期权 → 取数侧跳过并计数，
            // 不写 0 冒充「非期权」（契约 §4.1 C 类：option_type=0 语义是「非期权」，不能占位）。
            return {std::nullopt, "option_type_unresolved"};
        }
        record.option_type = option_type;
        // 期权行权价在日频结构体（SymbolContent.exercise_price）；缺失留 0（NULL，由应用层拒行）
        record.option_strike = row.exercise_price > 0 ? row.exercise_price : 0.0;
        record.underlying_id = map_provider_underlying_id(row.underlying_symbol, exchange);
    }
    return {std::move(record), nullptr};
}

}  // namespace dztrader::dp::gm
