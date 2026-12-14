/**
 * @file provider_mapping.cpp
 * @brief 掘金量化字段 → 合约暂存行映射（纯函数；#819 / #855）
 */
#include "provider_mapping.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <iterator>
#include <string>

#include <dztrader/core/exchange.h>
#include <dztrader/data_type.h>

namespace dztrader::dp::gm {
namespace {

/// 虚拟 / 连续合约的兼容类型码（`SymbolInfo.sec_type`；#855 探针 659 行 = 608 商品 + 31 股指
/// + 20 国债，全部为「主力 / 连一 / 次主」这类不可交易行）。
constexpr std::int32_t kProviderSecurityTypeVirtualContract = 10;

/// 交易所别名表（契约 instrument §5：v1 掘金 `SHSE` ↔ `SSE`，其余同名）。
///
/// 表的**键集合**就是导入路径支持的平台交易所集合（9 家）；响应方向未登记的名称 fail-closed。
/// 与 `libs/core` 交易所注册表的一致性由 `provider_mapping_test.cpp` 的覆盖守卫钉住——
/// 注册表新增交易所而这里忘了登记，测试会红（不归一化、不为提供商新增注册表行）。
constexpr ProviderExchangeAlias kProviderExchangeAliases[] = {
    {"SHFE", "SHFE"}, {"INE", "INE"},  {"CFFEX", "CFFEX"}, {"DCE", "DCE"}, {"CZCE", "CZCE"},
    {"GFEX", "GFEX"}, {"SSE", "SHSE"}, {"SZSE", "SZSE"},   {"BSE", "BSE"},
};

/// 别名表行唯一性（平台 id 与提供商名都必须唯一；重复会让查表静默只命中第一行）。
constexpr bool alias_rows_are_unique() noexcept {
    for (std::size_t i = 0; i < std::size(kProviderExchangeAliases); ++i) {
        for (std::size_t j = i + 1; j < std::size(kProviderExchangeAliases); ++j) {
            if (kProviderExchangeAliases[i].platform_id ==
                    kProviderExchangeAliases[j].platform_id ||
                kProviderExchangeAliases[i].provider_name ==
                    kProviderExchangeAliases[j].provider_name) {
                return false;
            }
        }
    }
    return true;
}

static_assert(alias_rows_are_unique(), "provider exchange alias rows must be unique");

/// 行级品类规则（契约 instrument §6：两级同时使用；判不出的细分跳过、不写 `unknown`）。
///
/// 每一行的键 = 提供商自己的证券类型码事实（#855 全量探针；出处见
/// `docs/components/dzdp_gm.md` §9.1 的类型码表）：
/// - `sec_type2` 非 0 的规则只命中该细类——基金大类里 ETF / LOF / REITs 语义不同；
///   债券大类里可转债与国债逆回购语义不同（逆回购**不是**债券）。
/// - `sec_type2 == 0` 表示「该大类所有细分」：期货 / 期权家族内各细分（商品 / 股指 /
///   国债期货、股票 / 指数 / 商品期权）在平台字典里都只有同一个值，细类不改变结果。
/// - 未列出的组合（`sec_type1=0` 的未分类行、指数 `1060`、板块 `1070`、以及任何未登记
///   细分）一律判不出 → 调用方跳过 `unsupported_product_class`。
constexpr ProviderProductClassRule kProviderProductClassRules[] = {
    // 股票大类：A 股 / B 股都是平台 `equity`（B 股只是计价与板块不同，无独立字典值）
    {1010, 101001, "equity"},
    {1010, 101002, "equity"},
    // 基金大类：ETF 独立字典值；LOF / 封闭式 / ETF 联接 / 其他场内份额 / 公募 REITs 都是 `fund`
    {1020, 102001, "etf"},
    {1020, 102002, "fund"},
    {1020, 102003, "fund"},
    {1020, 102004, "fund"},
    {1020, 102007, "fund"},
    {1020, 102009, "fund"},
    // 债券大类：`sec_type2=103001` 可转债 → cb；`103008` 国债逆回购 → repo（不是 bond）
    {1030, 103001, "cb"},
    {1030, 103008, "repo"},
    // 期货 / 期权：细分不改变字典值（虚拟合约在 map_provider_row 里先按 sec_type 排除）
    {1040, 0, "futures"},
    {1050, 0, "option"},
};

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

std::string_view map_platform_exchange_to_provider(std::string_view platform_id) noexcept {
    for (const ProviderExchangeAlias& alias : kProviderExchangeAliases) {
        if (alias.platform_id == platform_id) {
            return alias.provider_name;
        }
    }
    return {};
}

std::string_view map_provider_exchange_to_platform(std::string_view provider_name) noexcept {
    for (const ProviderExchangeAlias& alias : kProviderExchangeAliases) {
        if (alias.provider_name == provider_name) {
            return alias.platform_id;
        }
    }
    return {};
}

std::optional<std::string_view> map_provider_product_class(const ProviderRow& row) noexcept {
    for (const ProviderProductClassRule& rule : kProviderProductClassRules) {
        if (rule.sec_type1 != row.sec_type1) {
            continue;
        }
        if (rule.sec_type2 != 0 && rule.sec_type2 != row.sec_type2) {
            continue;
        }
        return rule.product_class;
    }
    return std::nullopt;
}

const char* provider_skip_reason_token(ProviderSkipReason reason) noexcept {
    switch (reason) {
        case ProviderSkipReason::UnsupportedExchange:
            return "unsupported_exchange";
        case ProviderSkipReason::VirtualContract:
            return "virtual_contract";
        case ProviderSkipReason::UnsupportedProductClass:
            return "unsupported_product_class";
        case ProviderSkipReason::MissingInstrumentId:
            return "missing_instrument_id";
        case ProviderSkipReason::OptionTypeUnresolved:
            return "option_type_unresolved";
    }
    // 枚举已穷举：不可达；与 `import_batch_failure_token()` 的收尾同形。
    return "unsupported_product_class";
}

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

bool provider_row_is_virtual_contract(const ProviderRow& row) {
    // 主判据：类型码（#855 探针：659 个虚拟合约全部 `sec_type=10`；同批真实合约是 4）。
    if (row.sec_type == kProviderSecurityTypeVirtualContract) {
        return true;
    }
    // 额外保险：原生代码不含 ASCII 数字（#817 实测 659/659 虚拟合约无月份数字）。
    std::string exchange;
    std::string native_id;
    if (!provider_row_native_id(row, exchange, native_id)) {
        return false;  // 取不到原生代码 → 由 missing_instrument_id 处理，不在这里判虚拟
    }
    return !provider_native_id_is_real_contract(native_id);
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
    // 提供商标识 → 平台 id（契约 §5 双向映射）；未登记 fail-closed（注册表是唯一真相源）
    const std::string_view platform_exchange = map_provider_exchange_to_platform(exchange);
    if (platform_exchange.empty()) {
        return {};
    }
    return make_instrument_id(platform_exchange, native_id);
}

MappedRecordResult map_provider_row(const ProviderRow& row) {
    std::string exchange;
    std::string native_id;
    if (!provider_row_native_id(row, exchange, native_id)) {
        return {std::nullopt, ProviderSkipReason::MissingInstrumentId};
    }
    // 虚拟 / 连续合约：`sec_type=10`（主力 `IC`、连一 `IF00` …）按类型判，原生代码无数字的
    // 启发式保留为额外保险。先于交易所 / 品类判定：跳过统计只反映「提供商数据里的非合约行」。
    if (provider_row_is_virtual_contract(row)) {
        return {std::nullopt, ProviderSkipReason::VirtualContract};
    }
    // 品类先于交易所判定：概念板块 / 指数这类行的**根本原因**是类型码无对应字典值，
    // 而不是提供商把它们的交易所写成 `BK`（伪交易所）。先判品类，跳过统计才归到正确的
    // 原因码（否则概念板块会全被计成 `unsupported_exchange`）。
    const std::optional<std::string_view> product_class = map_provider_product_class(row);
    if (!product_class.has_value()) {
        return {std::nullopt, ProviderSkipReason::UnsupportedProductClass};
    }
    // 响应方向显式映射：提供商名 → 平台注册表值；未登记 / 未映射 fail-closed。
    const std::string_view platform_exchange = map_provider_exchange_to_platform(exchange);
    if (platform_exchange.empty()) {
        return {std::nullopt, ProviderSkipReason::UnsupportedExchange};
    }

    marketstore::InstrumentRecord record;
    record.instrument_id = make_instrument_id(platform_exchange, native_id);
    record.exchange_id = std::string(platform_exchange);
    record.instrument_name = row.sec_name;
    record.product_class = std::string(*product_class);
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

    if (*product_class == "option") {
        const std::int32_t option_type = map_provider_option_type(row.option_type, row.call_or_put);
        if (option_type == 0) {
            // 期权行拿不到看涨/看跌标记 = 该行写进合约表也只能是残缺期权 → 取数侧跳过并计数，
            // 不写 0 冒充「非期权」（契约 §4.1 C 类：option_type=0 语义是「非期权」，不能占位）。
            return {std::nullopt, ProviderSkipReason::OptionTypeUnresolved};
        }
        record.option_type = option_type;
        // 期权行权价在日频结构体（SymbolContent.exercise_price）；缺失留 0（NULL，由应用层拒行）
        record.option_strike = row.exercise_price > 0 ? row.exercise_price : 0.0;
        record.underlying_id = map_provider_underlying_id(row.underlying_symbol, exchange);
    }
    return {std::move(record), std::nullopt};
}

}  // namespace dztrader::dp::gm
