/**
 * @file product_id.cpp
 * @brief `product_id` 重建规则的实现（#815；《帧契约：合约信息》§5.2）。
 *
 * 规则按「交易所的 `product_id` 编码族 + 品类」分派，品种代码本体取自 `instrument_id` 开头
 * 的连续字母段。所有形态判断都 fail-closed：不认识就返回 `unrecognized_instrument_id`，
 * 绝不猜一个值——交易所改编码格式时必须以「回归失败 + 本原因短码」的形式暴露，而不是静默
 * 写出一个看起来合法的错值。
 *
 * 编码族的真实数据实证清单见 `product_id.h` 的规则表；回归 fixture 与提取脚本见
 * `tests/data/instruments_product_id_oracle.csv` / `scripts/export_product_id_oracle.py`。
 */
#include <dztrader/marketstore/product_id.h>

#include <cstddef>
#include <string>
#include <string_view>

#include <dztrader/core/exchange.h>

namespace dztrader::marketstore {

namespace {

constexpr bool is_alpha(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

constexpr bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

/// 标识开头的连续字母段 = 品种字母（`rb` / `cu` / `MO` / `SR` …）。
std::string_view leading_letters(std::string_view instrument_id) noexcept {
    std::size_t end = 0;
    while (end < instrument_id.size() && is_alpha(instrument_id[end])) {
        ++end;
    }
    return instrument_id.substr(0, end);
}

bool all_digits(std::string_view text) noexcept {
    if (text.empty()) {
        return false;
    }
    for (const char c : text) {
        if (!is_digit(c)) {
            return false;
        }
    }
    return true;
}

bool all_letters(std::string_view text) noexcept {
    if (text.empty()) {
        return false;
    }
    for (const char c : text) {
        if (!is_alpha(c)) {
            return false;
        }
    }
    return true;
}

/// 月份段：3 位（郑商所原生 `YMM` 编码）或 4 位（其余交易所 `YYMM`，以及 §5.1 规范化后的
/// 郑商所标识）。位数也校验，未知位宽不猜。
bool is_month_digits(std::string_view text) noexcept {
    return (text.size() == 3 || text.size() == 4) && all_digits(text);
}

/// 行权价数字段：整数 + 可选小数部分（`123` / `123.5`）。实测数据全为整数，小数容错避免把
/// 交易所的合法格式变更误判成「形态不认识」。
bool is_price_number(std::string_view text) noexcept {
    std::size_t i = 0;
    while (i < text.size() && is_digit(text[i])) {
        ++i;
    }
    if (i == 0) {
        return false;
    }
    if (i == text.size()) {
        return true;
    }
    if (text[i] != '.') {
        return false;
    }
    ++i;
    const std::size_t fraction_begin = i;
    while (i < text.size() && is_digit(text[i])) {
        ++i;
    }
    return i == text.size() && i > fraction_begin;
}

/// 分隔风格期权尾部：`月份-（变体-）*C|P-行权价`（DCE / GFEX / CFFEX 实测；DCE 有 `-MS-`
/// 组合段）。变体段只允许纯字母，不认识的结构一律拒绝。
bool parse_dashed_option_marker(std::string_view tail, char& marker) noexcept {
    const std::size_t price_dash = tail.rfind('-');
    if (price_dash == std::string_view::npos || !is_price_number(tail.substr(price_dash + 1))) {
        return false;
    }
    const std::string_view head = tail.substr(0, price_dash);
    const std::size_t marker_dash = head.rfind('-');
    if (marker_dash == std::string_view::npos) {
        return false;
    }
    const std::string_view marker_text = head.substr(marker_dash + 1);
    if (marker_text.size() != 1 || (marker_text[0] != 'C' && marker_text[0] != 'P')) {
        return false;
    }
    // 标记之前 = 月份数字段 + 若干「-变体字母段」。
    const std::string_view prefix = head.substr(0, marker_dash);
    std::size_t segment_begin = 0;
    bool month_seen = false;
    while (true) {
        const std::size_t dash = prefix.find('-', segment_begin);
        const std::string_view segment = dash == std::string_view::npos
                                             ? prefix.substr(segment_begin)
                                             : prefix.substr(segment_begin, dash - segment_begin);
        if (!month_seen) {
            if (!is_month_digits(segment)) {
                return false;
            }
            month_seen = true;
        } else if (!all_letters(segment)) {
            return false;
        }
        if (dash == std::string_view::npos) {
            break;
        }
        segment_begin = dash + 1;
    }
    marker = marker_text[0];
    return true;
}

/// 紧凑风格期权尾部：`月份[变体字母]C|P行权价`（SHFE / INE / CZCE 实测）。看涨/看跌标记取
/// 行权价数字段紧邻的前一个字符——因而天然兼容 CZCE 的 `MS` 变体（`CF703MSP14600`）。
bool parse_compact_option_marker(std::string_view tail, char& marker) noexcept {
    std::size_t price_begin = tail.size();
    while (price_begin > 0 && is_digit(tail[price_begin - 1])) {
        --price_begin;
    }
    if (price_begin > 0 && tail[price_begin - 1] == '.') {
        std::size_t integer_begin = price_begin - 1;
        while (integer_begin > 0 && is_digit(tail[integer_begin - 1])) {
            --integer_begin;
        }
        if (integer_begin == price_begin - 1) {
            return false;  // 只有小数部分（`.5`），不是合法行权价
        }
        price_begin = integer_begin;
    }
    if (price_begin == 0 || price_begin == tail.size()) {
        return false;
    }
    const char candidate = tail[price_begin - 1];
    if (candidate != 'C' && candidate != 'P') {
        return false;
    }
    const std::string_view head = tail.substr(0, price_begin - 1);
    std::size_t month_end = 0;
    while (month_end < head.size() && is_digit(head[month_end])) {
        ++month_end;
    }
    if (!is_month_digits(head.substr(0, month_end))) {
        return false;
    }
    for (std::size_t i = month_end; i < head.size(); ++i) {
        if (!is_alpha(head[i])) {
            return false;
        }
    }
    marker = candidate;
    return true;
}

/// 期权尾部解析：两种分隔风格都接受（结果只取决于交易所编码族与 C/P 标记；实测 CFFEX/DCE/
/// GFEX 用 `-` 分隔、SHFE/INE/CZCE 紧凑）。
bool parse_option_marker(std::string_view tail, char& marker) noexcept {
    if (tail.find('-') != std::string_view::npos) {
        return parse_dashed_option_marker(tail, marker);
    }
    return parse_compact_option_marker(tail, marker);
}

ProductIdDerivation failed(const char* reason) noexcept {
    return ProductIdDerivation{.product_id = {}, .reason = reason};
}

ProductIdDerivation derived(std::string product_id) noexcept {
    return ProductIdDerivation{.product_id = std::move(product_id), .reason = nullptr};
}

/// 契约 §5.2：不参与重建的品类，全部属**正常排除**而不是重建失败。
/// - `spread` / `unknown`：提供商不提供套利/组合与 EFP 场外登记；
/// - `equity` / `etf` / `fund` / `bond` / `cb` / `repo`：证券品类没有 CTP 原生值（柜台不
///   提供这类合约），「与同合约 CTP 原生值逐字节相同」的正确性判据无从成立。
constexpr bool is_excluded_product_class(std::string_view product_class) noexcept {
    return product_class == "spread" || product_class == "unknown" || product_class == "equity" ||
           product_class == "etf" || product_class == "fund" || product_class == "bond" ||
           product_class == "cb" || product_class == "repo";
}

/// `futures`：月份数字段 → 品种字母；DCE 实测的 `F` 后缀 → `<product>_f`。`F` 后缀只在 DCE
/// 有数据实证，其它交易所出现 `F` 视为未知形态（fail-closed，不猜）。
ProductIdDerivation derive_futures(std::string_view tail,
                                   std::string_view product_letters,
                                   Exchange exchange) {
    if (is_month_digits(tail)) {
        return derived(std::string(product_letters));
    }
    if (exchange == Exchange::DCE && tail.size() > 1 && tail.back() == 'F' &&
        is_month_digits(tail.substr(0, tail.size() - 1))) {
        std::string product_id(product_letters);
        product_id += "_f";
        return derived(std::move(product_id));
    }
    return failed("unrecognized_instrument_id");
}

/// `tas`：月份数字段 + `TAS` 后缀 → `<product>_tas`（实测 INE `sc2701TAS`）。`TAS` 后缀只在
/// INE 有数据实证，其它交易所出现视为未知形态（fail-closed，不猜）。
ProductIdDerivation derive_tas(std::string_view tail,
                               std::string_view product_letters,
                               Exchange exchange) {
    constexpr std::string_view kTasSuffix = "TAS";
    if (exchange == Exchange::INE && tail.size() > kTasSuffix.size() &&
        tail.ends_with(kTasSuffix) &&
        is_month_digits(tail.substr(0, tail.size() - kTasSuffix.size()))) {
        std::string product_id(product_letters);
        product_id += "_tas";
        return derived(std::move(product_id));
    }
    return failed("unrecognized_instrument_id");
}

/// `option`：按交易所的 `product_id` 编码族加后缀；CZCE 的后缀由看涨/看跌标记决定。
ProductIdDerivation derive_option(std::string_view tail,
                                  std::string_view product_letters,
                                  Exchange exchange) {
    char marker = '\0';
    if (!parse_option_marker(tail, marker)) {
        return failed("unrecognized_instrument_id");
    }
    std::string product_id(product_letters);
    switch (exchange) {
        case Exchange::CFFEX:
            // 股指期权 product_id 只有品种字母（`MO2612-C-9400 → MO`）。
            return derived(std::move(product_id));
        case Exchange::CZCE:
            // 郑商所期权按看涨/看跌分别编码：`SR707C6100 → SRC` / `SR707P6100 → SRP`。
            product_id += marker;
            return derived(std::move(product_id));
        case Exchange::DCE:
        case Exchange::GFEX:
        case Exchange::SHFE:
        case Exchange::INE:
            product_id += "_o";
            return derived(std::move(product_id));
        case Exchange::SSE:
        case Exchange::SZSE:
        case Exchange::BSE:
        case Exchange::Unknown:
            // 上面已按 `is_cn_futures` fail-closed；这里只是穷尽枚举（新增交易所时编译器提醒）。
            return failed("unsupported_exchange");
    }
    return failed("unsupported_exchange");
}

}  // namespace

ProductIdDerivation derive_product_id(std::string_view instrument_id,
                                      std::string_view exchange_id,
                                      std::string_view product_class) {
    if (instrument_id.empty()) {
        return failed("empty_instrument_id");
    }
    // 契约 §5.2：不参与重建的品类先于交易所判定——「该品类是否存在 CTP 原生值」与交易所
    // 无关。证券行来自证券交易所，若先按交易所 fail-closed，会把正常的证券行误落成
    // 「重建失败」而整批拒掉。
    if (is_excluded_product_class(product_class)) {
        return failed("excluded_product_class");
    }
    const ExchangeInfo* exchange = find_exchange(exchange_id);
    if (exchange == nullptr || !exchange->is_cn_futures) {
        // 规则只有国内期货交易所的实测依据；未登记交易所 fail-closed，不猜。
        return failed("unsupported_exchange");
    }
    if (product_class != "futures" && product_class != "option" && product_class != "tas") {
        return failed("unsupported_product_class");
    }
    const std::string_view product_letters = leading_letters(instrument_id);
    if (product_letters.empty()) {
        return failed("unrecognized_instrument_id");
    }
    const std::string_view tail = instrument_id.substr(product_letters.size());
    if (product_class == "futures") {
        return derive_futures(tail, product_letters, exchange->exchange);
    }
    if (product_class == "tas") {
        return derive_tas(tail, product_letters, exchange->exchange);
    }
    return derive_option(tail, product_letters, exchange->exchange);
}

}  // namespace dztrader::marketstore
