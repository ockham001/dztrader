/**
 * @file provider_mapping_test.cpp
 * @brief 掘金字段 → 合约暂存行映射（#819 / #855 AC：记录映射、映射不了的字段不填占位值、
 *        交易所名双向映射、逐行品类判定、虚拟合约按类型排除、日期哨兵归空、期权字段）
 *
 * 纯函数用例。期望值来自契约（instrument §4.1 / §4.2 / §5 / §6）与真机实测记录
 * （docs/components/dzdp_gm.md §3.2 / §3.4 / §9.1 的类型码表），不来自被测实现的输出。
 */
#include "provider_mapping.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <dztrader/core/exchange.h>
#include <dztrader/types.h>
#include <dztrader/date_time/date.h>
#include <dztrader/marketstore/import_summary_json.h>

namespace {

using dztrader::dp::gm::map_platform_exchange_to_provider;
using dztrader::dp::gm::map_provider_exchange_to_platform;
using dztrader::dp::gm::map_provider_option_type;
using dztrader::dp::gm::map_provider_product_class;
using dztrader::dp::gm::map_provider_row;
using dztrader::dp::gm::map_provider_underlying_id;
using dztrader::dp::gm::parse_iso_date_prefix;
using dztrader::dp::gm::provider_date_to_days;
using dztrader::dp::gm::provider_exchange_aliases;
using dztrader::dp::gm::provider_row_is_virtual_contract;
using dztrader::dp::gm::ProviderRow;
using dztrader::dp::gm::ProviderSkipReason;

std::int32_t days(std::int32_t year, std::int32_t month, std::int32_t day) {
    return dztrader::Date(year, month, day).days_since_epoch();
}

/// 真实商品期货行：`sec_type1=1040`（期货大类）/ `sec_type2=104003`（商品期货）/
/// `sec_type=4`（SecurityType::Future）——类型码取值出处：dzdp_gm.md §9.1。
ProviderRow futures_row() {
    ProviderRow row;
    row.symbol = "SHFE.rb2701";
    row.sec_id = "rb2701";
    row.exchange = "SHFE";
    row.sec_name = "螺纹钢2701";
    row.listed_date = "2026-01-16";
    row.delisted_date = "2027-01-15";
    row.underlying_symbol = "SHFE.RB";
    row.price_tick = 1.0;
    row.sec_type1 = 1040;
    row.sec_type2 = 104003;
    row.sec_type = 4;
    row.board = 0;
    row.has_daily = true;
    row.multiplier = 10.0;
    row.margin_ratio = 0.1;
    row.trade_date = "2026-12-14";
    return row;
}

/// 构造一行带类型码的提供商行（交易所 / 原生代码 / 名称可覆盖）。
ProviderRow typed_row(std::int64_t sec_type1,
                      std::int64_t sec_type2,
                      std::int32_t sec_type,
                      std::string exchange,
                      std::string sec_id,
                      std::string sec_name) {
    ProviderRow row;
    row.exchange = std::move(exchange);
    row.sec_id = std::move(sec_id);
    row.symbol = row.exchange + "." + row.sec_id;
    row.sec_name = std::move(sec_name);
    row.sec_type1 = sec_type1;
    row.sec_type2 = sec_type2;
    row.sec_type = sec_type;
    row.has_daily = true;
    row.multiplier = 1.0;
    row.price_tick = 0.01;
    row.listed_date = "2020-01-01";
    row.delisted_date = "2038-01-01";
    return row;
}

TEST(ProviderMappingTest, ParsesIsoDatePrefixWithAndWithoutTimezoneTail) {
    const auto plain = parse_iso_date_prefix("2026-12-11");
    ASSERT_TRUE(plain.has_value());
    EXPECT_EQ(*plain, days(2026, 12, 11));

    const auto stamped = parse_iso_date_prefix("2026-12-11 00:00:00+08:00");
    ASSERT_TRUE(stamped.has_value());
    EXPECT_EQ(*stamped, days(2026, 12, 11));

    EXPECT_FALSE(parse_iso_date_prefix("").has_value());
    EXPECT_FALSE(parse_iso_date_prefix("2026-13-01").has_value());
    EXPECT_FALSE(parse_iso_date_prefix("2026-02-30").has_value());
    EXPECT_FALSE(parse_iso_date_prefix("2026/12/11").has_value());
    EXPECT_FALSE(parse_iso_date_prefix("not-a-date").has_value());
}

TEST(ProviderMappingTest, SentinelDatesBecomeNa) {
    // 契约 instrument §4.2：`1900-01-01` / `2038-01-01` / `9999-12-31` 一律视为空
    EXPECT_EQ(provider_date_to_days("1900-01-01"), 0);
    EXPECT_EQ(provider_date_to_days("2038-01-01 00:00:00+08:00"), 0);
    EXPECT_EQ(provider_date_to_days("9999-12-31"), 0);
    EXPECT_EQ(provider_date_to_days(""), 0);
    EXPECT_EQ(provider_date_to_days("garbage"), 0);
    EXPECT_EQ(provider_date_to_days("2026-12-11"), days(2026, 12, 11));
}

TEST(ProviderMappingTest, SplitsProviderSymbol) {
    std::string exchange;
    std::string native;
    ASSERT_TRUE(dztrader::dp::gm::split_provider_symbol("SHFE.rb2701", exchange, native));
    EXPECT_EQ(exchange, "SHFE");
    EXPECT_EQ(native, "rb2701");

    EXPECT_FALSE(dztrader::dp::gm::split_provider_symbol("rb2701", exchange, native));
    EXPECT_FALSE(dztrader::dp::gm::split_provider_symbol("SHFE.", exchange, native));
    EXPECT_FALSE(dztrader::dp::gm::split_provider_symbol(".rb2701", exchange, native));
}

TEST(ProviderMappingTest, VirtualContractsAreRecognizedByTypeOrHeuristic) {
    // 主判据：类型码 `sec_type=10`（#855 探针：659 个虚拟合约全部为此值）
    ProviderRow typed_virtual = futures_row();
    typed_virtual.sec_id = "IC2701";  // 原生代码带数字 → 启发式判不出，必须靠类型码
    typed_virtual.symbol = "CFFEX.IC2701";
    typed_virtual.exchange = "CFFEX";
    typed_virtual.sec_type1 = 1040;
    typed_virtual.sec_type2 = 104001;
    typed_virtual.sec_type = 10;
    EXPECT_TRUE(provider_row_is_virtual_contract(typed_virtual));

    // 额外保险：类型码缺失 / 不是 10，但原生代码无 ASCII 数字（#817 实测 659/659 无数字）
    ProviderRow heuristic_virtual = futures_row();
    heuristic_virtual.symbol = "CFFEX.IC";
    heuristic_virtual.sec_id = "IC";
    heuristic_virtual.exchange = "CFFEX";
    heuristic_virtual.sec_type1 = 1040;
    heuristic_virtual.sec_type2 = 104001;
    heuristic_virtual.sec_type = 4;
    EXPECT_TRUE(provider_row_is_virtual_contract(heuristic_virtual));

    EXPECT_FALSE(provider_row_is_virtual_contract(futures_row()));

    // 缺 sec_id 时从 symbol 拆出原生代码（启发式仍生效）
    ProviderRow from_symbol = futures_row();
    from_symbol.sec_id.clear();
    EXPECT_FALSE(provider_row_is_virtual_contract(from_symbol));
}

TEST(ProviderMappingTest, MapsFuturesRowFieldByField) {
    const auto mapped = map_provider_row(futures_row());
    ASSERT_TRUE(mapped.record.has_value())
        << (mapped.skip_reason.has_value()
                ? dztrader::dp::gm::provider_skip_reason_token(*mapped.skip_reason)
                : "no reason");
    const auto& record = *mapped.record;
    EXPECT_EQ(record.instrument_id, "rb2701");  // 国内期货所不加后缀（契约 §5）
    EXPECT_EQ(record.exchange_id, "SHFE");
    EXPECT_EQ(record.instrument_name, "螺纹钢2701");
    EXPECT_EQ(record.product_class, "futures");  // 按行类型码（1040）而不是请求常量
    // 映射不了的字段不填占位值：product_id / step_size / updated_at 交给导入应用层
    EXPECT_TRUE(record.product_id.empty());
    EXPECT_DOUBLE_EQ(record.step_size, 0.0);
    EXPECT_EQ(record.updated_at, 0);
    EXPECT_DOUBLE_EQ(record.contract_size, 10.0);  // 日频趟的 SymbolContent.multiplier
    EXPECT_DOUBLE_EQ(record.price_tick, 1.0);
    EXPECT_EQ(record.list_date, days(2026, 1, 16));
    EXPECT_EQ(record.last_trade_date, days(2027, 1, 15));
    // 期货：期权列全空，且提供商品种级 underlying_symbol（SHFE.RB）不得写进 underlying_id
    EXPECT_EQ(record.option_type, 0);
    EXPECT_DOUBLE_EQ(record.option_strike, 0.0);
    EXPECT_TRUE(record.underlying_id.empty());
}

TEST(ProviderMappingTest, MissingDailyFieldsStayEmptyInsteadOfPlaceholders) {
    ProviderRow row = futures_row();
    row.has_daily = false;
    row.multiplier = 0;
    row.price_tick = 0;
    row.listed_date.clear();
    row.delisted_date.clear();
    const auto mapped = map_provider_row(row);
    ASSERT_TRUE(mapped.record.has_value());
    EXPECT_DOUBLE_EQ(mapped.record->contract_size, 0.0);
    EXPECT_DOUBLE_EQ(mapped.record->price_tick, 0.0);
    EXPECT_EQ(mapped.record->list_date, 0);
    EXPECT_EQ(mapped.record->last_trade_date, 0);
}

TEST(ProviderMappingTest, SkipsVirtualContractsWithReason) {
    ProviderRow row = typed_row(1040, 104001, 10, "CFFEX", "IC2701", "IC2701");
    const auto mapped = map_provider_row(row);
    ASSERT_FALSE(mapped.record.has_value());
    ASSERT_TRUE(mapped.skip_reason.has_value());
    EXPECT_EQ(*mapped.skip_reason, ProviderSkipReason::VirtualContract);
    EXPECT_STREQ(dztrader::dp::gm::provider_skip_reason_token(*mapped.skip_reason),
                 "virtual_contract");
}

TEST(ProviderMappingTest, SkipsMissingInstrumentIdAndUnsupportedExchange) {
    ProviderRow no_id;
    no_id.symbol = "";
    no_id.sec_id.clear();
    no_id.exchange = "SHFE";
    const auto missing = map_provider_row(no_id);
    ASSERT_FALSE(missing.record.has_value());
    ASSERT_TRUE(missing.skip_reason.has_value());
    EXPECT_EQ(*missing.skip_reason, ProviderSkipReason::MissingInstrumentId);

    ProviderRow foreign = futures_row();
    foreign.symbol = "CME.ES2612";
    foreign.sec_id = "ES2612";
    foreign.exchange = "CME";
    const auto unsupported = map_provider_row(foreign);
    ASSERT_FALSE(unsupported.record.has_value());
    ASSERT_TRUE(unsupported.skip_reason.has_value());
    EXPECT_EQ(*unsupported.skip_reason, ProviderSkipReason::UnsupportedExchange);
    EXPECT_STREQ(dztrader::dp::gm::provider_skip_reason_token(*unsupported.skip_reason),
                 "unsupported_exchange");

    // 未映射的**平台**名称同样 fail-closed：响应方向只认提供商侧名称（CME 未登记；
    // `SSE` 是平台 id、提供商侧叫 `SHSE`，也不能被当成已映射）。
    ProviderRow platform_name = futures_row();
    platform_name.exchange = "SSE";
    platform_name.symbol = "SSE.rb2701";
    const auto mismatch = map_provider_row(platform_name);
    ASSERT_FALSE(mismatch.record.has_value());
    EXPECT_EQ(*mismatch.skip_reason, ProviderSkipReason::UnsupportedExchange);
}

TEST(ProviderMappingTest, MapsProviderExchangeNamesBothWaysWithExplicitTable) {
    // 契约 instrument §5：v1 掘金 `SHSE` ↔ 平台 `SSE`，其余同名；归提供商映射层、双向
    EXPECT_EQ(map_provider_exchange_to_platform("SHSE"), "SSE");
    EXPECT_EQ(map_platform_exchange_to_provider("SSE"), "SHSE");
    EXPECT_EQ(map_provider_exchange_to_platform("SZSE"), "SZSE");
    EXPECT_EQ(map_platform_exchange_to_provider("SZSE"), "SZSE");
    EXPECT_EQ(map_provider_exchange_to_platform("SHFE"), "SHFE");
    EXPECT_EQ(map_platform_exchange_to_provider("SHFE"), "SHFE");

    // 未登记 fail-closed（不归一化、不猜、大小写敏感）
    EXPECT_EQ(map_provider_exchange_to_platform("NYSE"), "");
    EXPECT_EQ(map_provider_exchange_to_platform("shse"), "");
    EXPECT_EQ(map_provider_exchange_to_platform("SSE"), "");
    EXPECT_EQ(map_platform_exchange_to_provider("SHSE"), "");
    EXPECT_EQ(map_platform_exchange_to_provider("NYSE"), "");

    // 覆盖守卫（双向）：别名表的平台侧键集合 == `libs/core` 注册表 9 家。
    // ① 注册表 ⊆ 表：注册表新增交易所而这里忘了登记别名时红（导入路径必须显式承认每一家）；
    // ② 表 ⊆ 注册表：多登一行不在注册表的别名会红（`is_supported_exchange` 会静默接受它，
    //    而 REST 目录按注册表派生，两处取值域漂移）。
    std::size_t registered = 0;
    for (const dztrader::ExchangeInfo& info : dztrader::exchange_registry()) {
        ++registered;
        EXPECT_FALSE(map_platform_exchange_to_provider(info.id).empty()) << info.id;
        EXPECT_EQ(map_provider_exchange_to_platform(map_platform_exchange_to_provider(info.id)),
                  info.id)
            << info.id;
    }
    EXPECT_EQ(registered, 9U);
    EXPECT_EQ(provider_exchange_aliases().size(), registered);
    for (const auto& alias : provider_exchange_aliases()) {
        EXPECT_NE(dztrader::find_exchange(alias.platform_id), nullptr)
            << "alias points at unregistered platform venue: " << alias.platform_id;
        EXPECT_EQ(map_platform_exchange_to_provider(alias.platform_id), alias.provider_name);
        EXPECT_EQ(map_provider_exchange_to_platform(alias.provider_name), alias.platform_id);
    }
}

TEST(ProviderMappingTest, MapsSecuritiesProductClassFromRowLevelTypeCodes) {
    // 契约 instrument §6：按行、大类 + 细分两级判定。期望值出处：docs/components/dzdp_gm.md
    // §9.1 的类型码全量探针表（行数为当日快照，键值是提供商事实）。
    struct Case {
        std::int64_t sec_type1;
        std::int64_t sec_type2;
        std::int32_t sec_type;
        std::string_view expected_class;
        std::string_view note;
    };
    const Case cases[] = {
        {1010, 101001, 1, "equity", "A 股（主板 / 创业板 / 科创板只差 board）"},
        {1010, 101002, 1, "equity", "B 股（平台无独立字典值，仍是股票）"},
        {1020, 102001, 2, "etf", "ETF（board 再分股票 / 债券 / 商品 / QDII / 货币）"},
        {1020, 102002, 2, "fund", "LOF"},
        {1020, 102003, 2, "fund", "传统封闭式基金"},
        {1020, 102004, 2, "fund", "ETF 联接基金"},
        {1020, 102007, 2, "fund", "其他场内基金份额（分级 / 封闭 / 定开）"},
        {1020, 102009, 2, "fund", "公募 REITs"},
        {1030, 103001, 8, "cb", "可转债（含定向可转债）"},
        {1030, 103008, 7, "repo", "国债逆回购（**不是** bond）"},
        {1040, 104003, 4, "futures", "商品期货"},
        {1040, 104001, 4, "futures", "股指期货"},
        {1040, 104006, 4, "futures", "国债期货"},
        {1050, 105001, 5, "option", "股票期权"},
    };
    for (const Case& item : cases) {
        SCOPED_TRACE(item.note);
        ProviderRow row =
            typed_row(item.sec_type1, item.sec_type2, item.sec_type, "SHSE", "600000", "测试标的");
        if (item.sec_type1 == 1050) {
            row.call_or_put = "C";  // 期权行需要看涨/看跌标记，否则先落 option_type_unresolved
        }
        const auto product_class = map_provider_product_class(row);
        ASSERT_TRUE(product_class.has_value()) << item.note;
        EXPECT_EQ(*product_class, item.expected_class) << item.note;

        const auto mapped = map_provider_row(row);
        ASSERT_TRUE(mapped.record.has_value()) << item.note;
        EXPECT_EQ(mapped.record->product_class, item.expected_class) << item.note;
        // 证券行：交易所映射成平台 id，instrument_id 按 §5 命名空间规则加后缀
        EXPECT_EQ(mapped.record->exchange_id, "SSE") << item.note;
        EXPECT_EQ(mapped.record->instrument_id, "600000.SSE") << item.note;
        // 契约 §5.2：证券品类走正常排除（product_id 写 NULL），映射层不得跳过错杀
        EXPECT_TRUE(mapped.record->product_id.empty()) << item.note;
    }

    // 逆回购与可转债必须落到不同字典值（契约 §6：逆回购不是 bond）
    ProviderRow repo = typed_row(1030, 103008, 7, "SHSE", "204001", "GC001");
    ProviderRow convertible = typed_row(1030, 103001, 8, "SHSE", "110001", "邯钢转债");
    ASSERT_TRUE(map_provider_product_class(repo).has_value());
    ASSERT_TRUE(map_provider_product_class(convertible).has_value());
    EXPECT_EQ(*map_provider_product_class(repo), "repo");
    EXPECT_EQ(*map_provider_product_class(convertible), "cb");
}

TEST(ProviderMappingTest, SkipsRowsWithoutDictionaryProductClass) {
    // 契约 instrument §6：判不出的细分跳过（unsupported_product_class），不写 unknown。
    struct Case {
        std::int64_t sec_type1;
        std::int64_t sec_type2;
        std::int32_t sec_type;
        std::string_view note;
    };
    const Case cases[] = {
        {1060, 106001, 3, "指数（本期不导入，目录 disabled）"},
        {1070, 107001, 3, "概念 / 行业 / 地域板块（字典无对应值）"},
        {1030, 103002, 7, "债券大类下未登记的细分（不猜 bond）"},
        {1020, 102099, 2, "基金大类下未登记的细分"},
        {0, 0, 0, "提供商未分类行（场外基金 / 优先股等）"},
    };
    for (const Case& item : cases) {
        SCOPED_TRACE(item.note);
        ProviderRow row =
            typed_row(item.sec_type1, item.sec_type2, item.sec_type, "SHSE", "999999", "测试标的");
        EXPECT_FALSE(map_provider_product_class(row).has_value()) << item.note;
        const auto mapped = map_provider_row(row);
        ASSERT_FALSE(mapped.record.has_value()) << item.note;
        ASSERT_TRUE(mapped.skip_reason.has_value());
        EXPECT_EQ(*mapped.skip_reason, ProviderSkipReason::UnsupportedProductClass) << item.note;
        EXPECT_STREQ(dztrader::dp::gm::provider_skip_reason_token(*mapped.skip_reason),
                     "unsupported_product_class");
    }

    // 概念板块的真实形态：交易所是提供商伪代码 `BK`（不在平台注册表），但根本原因是类型码
    // 1070 无对应字典值——原因码必须归 `unsupported_product_class`，不能被交易所判定抢走。
    ProviderRow concept_row = typed_row(1070, 107001, 3, "BK", "007001", "军工");
    const auto mapped_concept = map_provider_row(concept_row);
    ASSERT_FALSE(mapped_concept.record.has_value());
    ASSERT_TRUE(mapped_concept.skip_reason.has_value());
    EXPECT_EQ(*mapped_concept.skip_reason, ProviderSkipReason::UnsupportedProductClass);
}

TEST(ProviderMappingTest, SkipReasonTokensAreTheClosedContractVocabulary) {
    // 契约 rest §2.12.3：`batch.skipped` 的键只能是这五码之一；枚举保证实现写不出兜底 token。
    EXPECT_STREQ(
        dztrader::dp::gm::provider_skip_reason_token(ProviderSkipReason::UnsupportedExchange),
        "unsupported_exchange");
    EXPECT_STREQ(dztrader::dp::gm::provider_skip_reason_token(ProviderSkipReason::VirtualContract),
                 "virtual_contract");
    EXPECT_STREQ(
        dztrader::dp::gm::provider_skip_reason_token(ProviderSkipReason::UnsupportedProductClass),
        "unsupported_product_class");
    EXPECT_STREQ(
        dztrader::dp::gm::provider_skip_reason_token(ProviderSkipReason::MissingInstrumentId),
        "missing_instrument_id");
    EXPECT_STREQ(
        dztrader::dp::gm::provider_skip_reason_token(ProviderSkipReason::OptionTypeUnresolved),
        "option_type_unresolved");

    // 词表两处定义（提供商枚举 / 契约序列化）必须一致：枚举新增值而序列化侧漏登记时，
    // REST 投影与落库会静默过滤该原因（#857）。
    const std::span<const std::string_view> declared =
        dztrader::marketstore::import_skip_reason_tokens();
    const std::vector<ProviderSkipReason> reasons = {
        ProviderSkipReason::UnsupportedExchange,     ProviderSkipReason::VirtualContract,
        ProviderSkipReason::UnsupportedProductClass, ProviderSkipReason::MissingInstrumentId,
        ProviderSkipReason::OptionTypeUnresolved,
    };
    for (const ProviderSkipReason reason : reasons) {
        const std::string_view token = dztrader::dp::gm::provider_skip_reason_token(reason);
        EXPECT_NE(std::find(declared.begin(), declared.end(), token), declared.end())
            << "skip reason token missing from contract vocabulary: " << token;
    }
}

TEST(ProviderMappingTest, MapsOptionFieldsIncludingCzceCascadeInputs) {
    ProviderRow row;
    row.symbol = "CZCE.CF703MSP14600";
    row.sec_id = "CF703MSP14600";
    row.exchange = "CZCE";
    row.sec_name = "棉花看跌期权";
    row.listed_date = "2016-01-01";
    row.delisted_date = "2017-03-13";
    row.call_or_put = "P";
    row.underlying_symbol = "CZCE.CF703";
    row.price_tick = 1.0;
    row.sec_type1 = 1050;
    row.sec_type2 = 105003;  // 商品期权（官方分类码；本账号无期权数据，见 dzdp_gm.md §7）
    row.sec_type = 5;
    row.has_daily = true;
    row.multiplier = 5.0;
    row.exercise_price = 14600.0;

    const auto mapped = map_provider_row(row);
    ASSERT_TRUE(mapped.record.has_value())
        << (mapped.skip_reason.has_value()
                ? dztrader::dp::gm::provider_skip_reason_token(*mapped.skip_reason)
                : "no reason");
    const auto& record = *mapped.record;
    EXPECT_EQ(record.product_class, "option");
    EXPECT_EQ(record.instrument_id, "CF703MSP14600");  // 规范化（含期权级联）在应用层做
    EXPECT_EQ(record.option_type, static_cast<std::int32_t>(dztrader::OptionType::Put));
    EXPECT_DOUBLE_EQ(record.option_strike, 14600.0);
    EXPECT_EQ(record.underlying_id, "CF703");  // 提供商标的标识 → 平台原生 ID
}

TEST(ProviderMappingTest, OptionWithoutCallPutMarkerIsSkippedNotFaked) {
    ProviderRow row;
    row.symbol = "CZCE.SR707C6100";
    row.sec_id = "SR707C6100";
    row.exchange = "CZCE";
    row.sec_type1 = 1050;
    row.sec_type2 = 105003;
    row.sec_type = 5;
    row.has_daily = true;
    row.exercise_price = 6100.0;
    const auto mapped = map_provider_row(row);
    ASSERT_FALSE(mapped.record.has_value());
    ASSERT_TRUE(mapped.skip_reason.has_value());
    EXPECT_EQ(*mapped.skip_reason, ProviderSkipReason::OptionTypeUnresolved);
    EXPECT_STREQ(dztrader::dp::gm::provider_skip_reason_token(*mapped.skip_reason),
                 "option_type_unresolved");
}

TEST(ProviderMappingTest, OptionWithoutUnderlyingKeepsEmptyUnderlyingId) {
    // 映射不了的字段不填占位值：underlying 缺失留空，交给应用层按 underlying_unresolved 拒行
    ProviderRow row;
    row.symbol = "SHFE.cu2702C86000";
    row.sec_id = "cu2702C86000";
    row.exchange = "SHFE";
    row.sec_type1 = 1050;
    row.sec_type2 = 105003;
    row.sec_type = 5;
    row.call_or_put = "C";
    row.has_daily = true;
    row.exercise_price = 86000.0;
    const auto mapped = map_provider_row(row);
    ASSERT_TRUE(mapped.record.has_value());
    EXPECT_TRUE(mapped.record->underlying_id.empty());
    EXPECT_EQ(mapped.record->option_type, static_cast<std::int32_t>(dztrader::OptionType::Call));
}

TEST(ProviderMappingTest, OptionTypeMappingAcceptsKnownMarkersOnly) {
    EXPECT_EQ(map_provider_option_type("", "C"),
              static_cast<std::int32_t>(dztrader::OptionType::Call));
    EXPECT_EQ(map_provider_option_type("", "call"),
              static_cast<std::int32_t>(dztrader::OptionType::Call));
    EXPECT_EQ(map_provider_option_type("", "P"),
              static_cast<std::int32_t>(dztrader::OptionType::Put));
    EXPECT_EQ(map_provider_option_type("put", ""),
              static_cast<std::int32_t>(dztrader::OptionType::Put));
    EXPECT_EQ(map_provider_option_type("看涨", ""),
              static_cast<std::int32_t>(dztrader::OptionType::Call));
    EXPECT_EQ(map_provider_option_type("看跌", ""),
              static_cast<std::int32_t>(dztrader::OptionType::Put));
    EXPECT_EQ(map_provider_option_type("C", "P"),
              static_cast<std::int32_t>(dztrader::OptionType::Put));  // call_or_put 优先
    EXPECT_EQ(map_provider_option_type("X", ""), 0);
    EXPECT_EQ(map_provider_option_type("", ""), 0);
}

TEST(ProviderMappingTest, UnderlyingIdFollowsNamespaceRule) {
    EXPECT_EQ(map_provider_underlying_id("SHFE.rb2701", "SHFE"), "rb2701");
    EXPECT_EQ(map_provider_underlying_id("CZCE.CF703", "CZCE"), "CF703");
    // 非国内期货所的标的：加 `.交易所id` 后缀（契约 §5 同一命名空间规则）。
    // 提供商对非期货所用的是自己的交易所名（SHSE/SZSE）→ 先经显式映射换成平台 id（#855）。
    EXPECT_EQ(map_provider_underlying_id("SHSE.510050", "SHFE"), "510050.SSE");
    // 平台 id 不是提供商侧名称：`SSE.xxx` 属未登记（fail-closed，不归一化）
    EXPECT_EQ(map_provider_underlying_id("SSE.510050", "SHFE"), "");
    EXPECT_EQ(map_provider_underlying_id("SZSE.159915", "SHFE"), "159915.SZSE");
    // 未登记交易所 fail-closed
    EXPECT_EQ(map_provider_underlying_id("CME.ES", "SHFE"), "");
    // 无交易所前缀：按同交易所原生代码处理
    EXPECT_EQ(map_provider_underlying_id("rb2701", "SHFE"), "rb2701");
    EXPECT_EQ(map_provider_underlying_id("", "SHFE"), "");
}

}  // namespace
