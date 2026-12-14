/**
 * @file fetch_options.cpp
 * @brief `dzdp_gm fetch` 参数解析与批次请求 JSON（纯函数；#819）
 */
#include "fetch_options.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <stdexcept>

#include <dztrader/core/exchange.h>

#include "provider_mapping.h"

namespace dztrader::dp::gm {
namespace {

/// 解析失败的错误文本（全英文、小写开头、无句号、`prose | k=v`）
std::string usage_error(std::string_view prose, std::string_view key, std::string_view value) {
    return std::format("{} | {}=\"{}\"", prose, key, value);
}

bool parse_int64(std::string_view text, std::int64_t& out) {
    if (text.empty()) {
        return false;
    }
    const char* begin = text.data();
    const char* end = text.data() + text.size();
    const auto result = std::from_chars(begin, end, out);
    return result.ec == std::errc{} && result.ptr == end;
}

bool parse_int(std::string_view text, int& out) {
    std::int64_t wide = 0;
    if (!parse_int64(text, wide)) {
        return false;
    }
    if (wide < 0 || wide > 86400) {
        return false;
    }
    out = static_cast<int>(wide);
    return true;
}

/// 逗号分隔追加：`futures,option` 与重复 flag 两种写法等价
std::vector<std::string_view> split_commas(std::string_view value) {
    std::vector<std::string_view> parts;
    std::size_t begin = 0;
    while (begin <= value.size()) {
        const std::size_t comma = value.find(',', begin);
        const std::size_t end = comma == std::string_view::npos ? value.size() : comma;
        const std::string_view part = value.substr(begin, end - begin);
        if (!part.empty()) {
            parts.push_back(part);
        }
        if (comma == std::string_view::npos) {
            break;
        }
        begin = comma + 1;
    }
    return parts;
}

bool contains(const std::vector<std::string>& values, std::string_view value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

bool contains(const std::vector<FetchProductClass>& values, FetchProductClass value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

bool parse_product_class(std::string_view text, FetchProductClass& out) {
    // 请求 token 只有五个家族（契约 rest §2.12.1）；`etf` / `cb` / `repo` 等行级细分不是
    // 请求 token，传进来按「不支持的品类」拒绝（避免用户以为能按行级品类取数）。
    if (text == FetchOptions::kProductClassFutures) {
        out = FetchProductClass::Futures;
        return true;
    }
    if (text == FetchOptions::kProductClassOption) {
        out = FetchProductClass::Option;
        return true;
    }
    if (text == FetchOptions::kProductClassEquity) {
        out = FetchProductClass::Equity;
        return true;
    }
    if (text == FetchOptions::kProductClassFund) {
        out = FetchProductClass::Fund;
        return true;
    }
    if (text == FetchOptions::kProductClassBond) {
        out = FetchProductClass::Bond;
        return true;
    }
    return false;
}

bool parse_scope(std::string_view text, FetchScopeKind& out) {
    if (text == FetchOptions::kScopeLatest) {
        out = FetchScopeKind::Latest;
        return true;
    }
    // 契约 token 是 `trading_day`；CLI 额外接受 `trading-day` 书写（同一语义，不引入第二套取值）
    if (text == FetchOptions::kScopeTradingDay || text == "trading-day") {
        out = FetchScopeKind::TradingDay;
        return true;
    }
    return false;
}

bool parse_mode(std::string_view text, marketstore::InstrumentImportMode& out) {
    if (text ==
        marketstore::instrument_import_mode_token(marketstore::InstrumentImportMode::FillGaps)) {
        out = marketstore::InstrumentImportMode::FillGaps;
        return true;
    }
    if (text ==
        marketstore::instrument_import_mode_token(marketstore::InstrumentImportMode::Overwrite)) {
        out = marketstore::InstrumentImportMode::Overwrite;
        return true;
    }
    return false;
}

}  // namespace

std::string_view fetch_product_class_token(FetchProductClass product_class) noexcept {
    switch (product_class) {
        case FetchProductClass::Futures:
            return FetchOptions::kProductClassFutures;
        case FetchProductClass::Option:
            return FetchOptions::kProductClassOption;
        case FetchProductClass::Equity:
            return FetchOptions::kProductClassEquity;
        case FetchProductClass::Fund:
            return FetchOptions::kProductClassFund;
        case FetchProductClass::Bond:
            return FetchOptions::kProductClassBond;
    }
    return FetchOptions::kProductClassFutures;
}

std::int64_t fetch_product_class_sec_type1(FetchProductClass product_class) noexcept {
    // 复合分类码（#817 / #843 探针实测）：期货 1040、期权 1050、股票 1010、基金 1020、
    // 债券 1030。**不是** Python 枚举里的 4/5——传 4 会 status=0 + 0 行静默空结果
    // （docs/components/dzdp_gm.md §3.1；五个品类码的全扫记录见同文件 §7）。
    switch (product_class) {
        case FetchProductClass::Futures:
            return 1040;
        case FetchProductClass::Option:
            return 1050;
        case FetchProductClass::Equity:
            return 1010;
        case FetchProductClass::Fund:
            return 1020;
        case FetchProductClass::Bond:
            return 1030;
    }
    return 1040;
}

std::vector<std::string> default_fetch_exchanges(
    const std::vector<FetchProductClass>& product_classes) {
    bool wants_futures_venues = false;
    bool wants_securities_venues = false;
    for (const FetchProductClass product_class : product_classes) {
        switch (product_class) {
            case FetchProductClass::Futures:
                wants_futures_venues = true;
                break;
            case FetchProductClass::Option:
                // 期权横跨两族：商品期权在期货所，股票 / 指数期权在证券场所（官方分类码
                // 105001 / 105002 / 105003；docs/components/dzdp_gm.md §7）。
                wants_futures_venues = true;
                wants_securities_venues = true;
                break;
            case FetchProductClass::Equity:
            case FetchProductClass::Fund:
            case FetchProductClass::Bond:
                wants_securities_venues = true;
                break;
        }
    }
    std::vector<std::string> exchanges;
    for (const dztrader::ExchangeInfo& info : dztrader::exchange_registry()) {
        // 注册表的场所种类只有两种（国内期货所 / 证券场所），`is_cn_futures` 是唯一判据。
        // 新增第三种场所时这条假设失效，`fetch_options_test` 的场所种类守卫会红（强制显式决策）。
        if (info.is_cn_futures ? wants_futures_venues : wants_securities_venues) {
            exchanges.emplace_back(info.id);
        }
    }
    return exchanges;
}

bool is_supported_exchange(std::string_view exchange_id) noexcept {
    // 别名表的键 = 导入路径支持的平台交易所集合；未登记（含大小写不符 / 未映射的证券场所
    // 之外的值）一律 fail-closed。表与 `libs/core` 注册表的一致性由 provider_mapping_test 钉住。
    return !map_platform_exchange_to_provider(exchange_id).empty();
}

std::string_view fetch_scope_token(const FetchScope& scope) noexcept {
    switch (scope.kind) {
        case FetchScopeKind::Latest:
            return FetchOptions::kScopeLatest;
        case FetchScopeKind::TradingDay:
            return FetchOptions::kScopeTradingDay;
    }
    return FetchOptions::kScopeLatest;
}

nlohmann::json fetch_request_json(const FetchOptions& options) {
    nlohmann::json request = nlohmann::json::object();
    nlohmann::json product_classes = nlohmann::json::array();
    for (const FetchProductClass product_class : options.product_classes) {
        product_classes.push_back(fetch_product_class_token(product_class));
    }
    nlohmann::json exchanges = nlohmann::json::array();
    for (const std::string& exchange : options.exchanges) {
        exchanges.push_back(exchange);
    }
    nlohmann::json scope = nlohmann::json::object();
    scope["kind"] = fetch_scope_token(options.scope);
    if (options.scope.kind == FetchScopeKind::TradingDay) {
        scope["date"] = options.scope.trading_day;
    }
    request["product_classes"] = std::move(product_classes);
    request["exchanges"] = std::move(exchanges);
    request["scope"] = std::move(scope);
    return request;
}

std::string fetch_exchanges_csv(const std::vector<std::string>& exchanges) {
    std::string csv;
    for (const std::string& platform_id : exchanges) {
        // 请求方向：平台 id → 提供商侧名称（`SSE → SHSE`，其余同名；契约 instrument §5）。
        const std::string_view provider_name = map_platform_exchange_to_provider(platform_id);
        if (provider_name.empty()) {
            // 参数解析阶段已 fail-closed；走到这里说明注册表新增了未登记别名的交易所。
            throw std::invalid_argument(
                std::format("provider exchange not mapped | exchange=\"{}\"", platform_id));
        }
        if (!csv.empty()) {
            csv.push_back(',');
        }
        csv += provider_name;
    }
    return csv;
}

std::string fetch_product_classes_csv(const std::vector<FetchProductClass>& product_classes) {
    std::string csv;
    for (const FetchProductClass product_class : product_classes) {
        if (!csv.empty()) {
            csv.push_back(',');
        }
        csv += fetch_product_class_token(product_class);
    }
    return csv;
}

FetchOptionsParseResult parse_fetch_options(const std::vector<std::string_view>& args) {
    FetchOptions options;
    std::vector<std::string_view> product_class_texts;
    std::vector<std::string_view> exchange_texts;
    std::string scope_text;
    std::string trade_date_text;
    std::string mode_text;
    std::string provider_text;
    bool scope_seen = false;
    bool mode_seen = false;
    bool trade_date_seen = false;
    bool provider_seen = false;
    bool batch_id_seen = false;
    bool timeout_seen = false;

    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "-h" || arg == "--help") {
            FetchOptionsParseResult result;
            result.help = true;
            return result;
        }
        if (arg.empty() || arg.front() != '-') {
            return FetchOptionsParseResult{
                std::nullopt, std::format("unexpected positional argument | value=\"{}\"", arg),
                false};
        }
        if (i + 1 >= args.size()) {
            return FetchOptionsParseResult{
                std::nullopt, usage_error("missing value for option", "option", arg), false};
        }
        const std::string_view value = args[++i];
        if (arg == "--product-class") {
            for (const std::string_view part : split_commas(value)) {
                product_class_texts.push_back(part);
            }
        } else if (arg == "--exchange") {
            for (const std::string_view part : split_commas(value)) {
                exchange_texts.push_back(part);
            }
        } else if (arg == "--scope") {
            if (scope_seen) {
                return FetchOptionsParseResult{
                    std::nullopt, usage_error("duplicate option", "option", arg), false};
            }
            scope_seen = true;
            scope_text = std::string(value);
        } else if (arg == "--trade-date") {
            if (trade_date_seen) {
                return FetchOptionsParseResult{
                    std::nullopt, usage_error("duplicate option", "option", arg), false};
            }
            trade_date_seen = true;
            trade_date_text = std::string(value);
        } else if (arg == "--mode") {
            if (mode_seen) {
                return FetchOptionsParseResult{
                    std::nullopt, usage_error("duplicate option", "option", arg), false};
            }
            mode_seen = true;
            mode_text = std::string(value);
        } else if (arg == "--provider") {
            if (provider_seen) {
                return FetchOptionsParseResult{
                    std::nullopt, usage_error("duplicate option", "option", arg), false};
            }
            provider_seen = true;
            provider_text = std::string(value);
        } else if (arg == "--batch-id") {
            if (batch_id_seen) {
                return FetchOptionsParseResult{
                    std::nullopt, usage_error("duplicate option", "option", arg), false};
            }
            batch_id_seen = true;
            std::int64_t batch_id = 0;
            if (!parse_int64(value, batch_id) || batch_id <= 0) {
                return FetchOptionsParseResult{
                    std::nullopt,
                    usage_error("batch id must be a positive integer", "value", value), false};
            }
            options.batch_id = batch_id;
        } else if (arg == "--timeout-seconds") {
            if (timeout_seen) {
                return FetchOptionsParseResult{
                    std::nullopt, usage_error("duplicate option", "option", arg), false};
            }
            timeout_seen = true;
            int timeout_seconds = 0;
            if (!parse_int(value, timeout_seconds)) {
                return FetchOptionsParseResult{
                    std::nullopt,
                    usage_error("timeout seconds must be an integer in 0..86400", "value", value),
                    false};
            }
            options.timeout_seconds = timeout_seconds;
        } else {
            return FetchOptionsParseResult{
                std::nullopt, usage_error("unrecognized option", "option", arg), false};
        }
    }

    // ---- 品类：必填 ----
    if (product_class_texts.empty()) {
        return FetchOptionsParseResult{
            std::nullopt, usage_error("missing required option", "option", "--product-class"),
            false};
    }
    for (const std::string_view text : product_class_texts) {
        FetchProductClass product_class = FetchProductClass::Futures;
        if (!parse_product_class(text, product_class)) {
            return FetchOptionsParseResult{
                std::nullopt, usage_error("unsupported product class", "value", text), false};
        }
        if (!contains(options.product_classes, product_class)) {
            options.product_classes.push_back(product_class);
        }
    }

    // ---- 交易所：缺省 = 按请求品类家族从注册表派生（见 default_fetch_exchanges）----
    if (exchange_texts.empty()) {
        options.exchanges = default_fetch_exchanges(options.product_classes);
    } else {
        for (const std::string_view text : exchange_texts) {
            if (!is_supported_exchange(text)) {
                return FetchOptionsParseResult{
                    std::nullopt, usage_error("unsupported exchange", "value", text), false};
            }
            if (!contains(options.exchanges, text)) {
                options.exchanges.emplace_back(text);
            }
        }
    }

    // ---- 范围：必填，且 trade-date 与 kind 双向绑定（不得共用一个默认参数）----
    if (!scope_seen) {
        return FetchOptionsParseResult{
            std::nullopt, usage_error("missing required option", "option", "--scope"), false};
    }
    FetchScopeKind scope_kind = FetchScopeKind::Latest;
    if (!parse_scope(scope_text, scope_kind)) {
        return FetchOptionsParseResult{
            std::nullopt, usage_error("unsupported scope", "value", scope_text), false};
    }
    options.scope.kind = scope_kind;
    if (scope_kind == FetchScopeKind::TradingDay) {
        if (!trade_date_seen || trade_date_text.empty()) {
            return FetchOptionsParseResult{
                std::nullopt,
                usage_error("trading_day scope requires --trade-date", "option", "--trade-date"),
                false};
        }
        const std::optional<std::int32_t> days = parse_iso_date_prefix(trade_date_text);
        if (!days.has_value() || trade_date_text.size() != 10) {
            return FetchOptionsParseResult{
                std::nullopt,
                usage_error("trade date must be YYYY-MM-DD", "value", trade_date_text), false};
        }
        options.scope.trading_day = trade_date_text;
    } else if (trade_date_seen) {
        return FetchOptionsParseResult{
            std::nullopt,
            usage_error("--trade-date requires --scope trading_day", "option", "--trade-date"),
            false};
    }

    // ---- 模式：必填（批次提交模式；取数本身不因模式不同，但必须与批次头一致）----
    if (!mode_seen) {
        return FetchOptionsParseResult{
            std::nullopt, usage_error("missing required option", "option", "--mode"), false};
    }
    if (!parse_mode(mode_text, options.mode)) {
        return FetchOptionsParseResult{std::nullopt,
                                       usage_error("unsupported mode", "value", mode_text), false};
    }

    // ---- 提供商：v1 只有 gm ----
    if (provider_seen) {
        if (provider_text != FetchOptions::kDefaultProvider) {
            return FetchOptionsParseResult{
                std::nullopt, usage_error("unsupported provider", "value", provider_text), false};
        }
        options.provider = provider_text;
    }

    FetchOptionsParseResult result;
    result.options = std::move(options);
    return result;
}

std::string fetch_usage() {
    return "usage: dzdp_gm fetch [options]\n"
           "\n"
           "  --product-class <futures|option|equity|fund|bond>\n"
           "                                     required; repeatable or comma separated\n"
           "  --exchange <EX>                    default: venues matching the requested "
           "classes\n"
           "                                     (futures -> domestic futures exchanges; "
           "option ->\n"
           "                                     both families; equity/fund/bond -> SSE "
           "SZSE BSE);\n"
           "                                     repeatable or comma separated\n"
           "  --scope <latest|trading_day>       required; no default\n"
           "                                       latest      = latest snapshot: all history, "
           "delisted included\n"
           "                                       trading_day = contracts alive on --trade-date\n"
           "  --trade-date <YYYY-MM-DD>          required iff --scope trading_day\n"
           "  --mode <fill_gaps|overwrite>       required; commit mode recorded on the batch\n"
           "  --batch-id <id>                    continue an existing batch (crash retry / spawned "
           "by dzweb)\n"
           "  --timeout-seconds <n>              local watchdog (default 300; 0 disables)\n"
           "  --provider <gm>                    default gm\n"
           "\n"
           "environment:\n"
           "  DZTRADER_HOME                      required; absolute path of the project data home\n"
           "\n"
           "provider config:\n"
           "  $DZTRADER_HOME/configs/dzdp_gm.json  (generated with defaults when missing)\n"
           "\n"
           "exit: 0 ok, 2 usage, 3 DZTRADER_HOME invalid, 4 provider config unusable,\n"
           "      5 invalid credentials, 6 no data permission, 7 scope exceeded,\n"
           "      8 provider transient failure after retries, 9 provider error,\n"
           "      10 local timeout, 11 staging/internal error, 1 unclassified\n";
}

}  // namespace dztrader::dp::gm
