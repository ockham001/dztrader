/**
 * @file provider_mapping_test.cpp
 * @brief 掘金字段 → 合约暂存行映射（#819 AC：记录映射、映射不了的字段不填占位值、
 *        虚拟合约剔除、日期哨兵归空、期权字段）
 *
 * 纯函数用例。期望值来自契约（instrument §4.1 / §4.2 / §5）与 #817 真机实测结论
 * （docs/components/dzdp_gm.md §3.2 / §3.4），不来自被测实现的输出。
 */
#include "provider_mapping.h"

#include <cstdint>
#include <string>

#include <gtest/gtest.h>

#include <dztrader/data_type.h>
#include <dztrader/date_time/date.h>

namespace {

using dztrader::dp::gm::FetchProductClass;
using dztrader::dp::gm::map_provider_option_type;
using dztrader::dp::gm::map_provider_row;
using dztrader::dp::gm::map_provider_underlying_id;
using dztrader::dp::gm::parse_iso_date_prefix;
using dztrader::dp::gm::provider_date_to_days;
using dztrader::dp::gm::provider_row_is_real_contract;
using dztrader::dp::gm::ProviderRow;

std::int32_t days(std::int32_t year, std::int32_t month, std::int32_t day) {
    return dztrader::Date(year, month, day).days_since_epoch();
}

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
    row.has_daily = true;
    row.multiplier = 10.0;
    row.margin_ratio = 0.1;
    row.trade_date = "2026-12-14";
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

TEST(ProviderMappingTest, VirtualContractsAreNotRealContracts) {
    // #817 实测：1040 里 659 个虚拟合约（主力 / 连一…）的 sec_id 无月份数字，如 IC / IF00
    ProviderRow virtual_row;
    virtual_row.symbol = "CFFEX.IC00";
    virtual_row.sec_id = "IC";
    virtual_row.exchange = "CFFEX";
    EXPECT_FALSE(provider_row_is_real_contract(virtual_row));

    ProviderRow real_row = futures_row();
    EXPECT_TRUE(provider_row_is_real_contract(real_row));

    // 缺 sec_id 时从 symbol 拆出原生代码
    ProviderRow from_symbol = futures_row();
    from_symbol.sec_id.clear();
    EXPECT_TRUE(provider_row_is_real_contract(from_symbol));
}

TEST(ProviderMappingTest, MapsFuturesRowFieldByField) {
    const auto mapped = map_provider_row(futures_row(), FetchProductClass::Futures);
    ASSERT_TRUE(mapped.record.has_value())
        << (mapped.skip_reason != nullptr ? mapped.skip_reason : "");
    const auto& record = *mapped.record;
    EXPECT_EQ(record.instrument_id, "rb2701");  // 国内期货所不加后缀（契约 §5）
    EXPECT_EQ(record.exchange_id, "SHFE");
    EXPECT_EQ(record.instrument_name, "螺纹钢2701");
    EXPECT_EQ(record.product_class, "futures");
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
    const auto mapped = map_provider_row(row, FetchProductClass::Futures);
    ASSERT_TRUE(mapped.record.has_value());
    EXPECT_DOUBLE_EQ(mapped.record->contract_size, 0.0);
    EXPECT_DOUBLE_EQ(mapped.record->price_tick, 0.0);
    EXPECT_EQ(mapped.record->list_date, 0);
    EXPECT_EQ(mapped.record->last_trade_date, 0);
}

TEST(ProviderMappingTest, SkipsVirtualContractsWithReason) {
    ProviderRow row = futures_row();
    row.symbol = "CFFEX.IC";
    row.sec_id = "IC";
    row.exchange = "CFFEX";
    const auto mapped = map_provider_row(row, FetchProductClass::Futures);
    ASSERT_FALSE(mapped.record.has_value());
    ASSERT_NE(mapped.skip_reason, nullptr);
    EXPECT_STREQ(mapped.skip_reason, "virtual_contract");
}

TEST(ProviderMappingTest, SkipsMissingInstrumentIdAndUnsupportedExchange) {
    ProviderRow no_id;
    no_id.symbol = "";
    no_id.sec_id.clear();
    no_id.exchange = "SHFE";
    const auto missing = map_provider_row(no_id, FetchProductClass::Futures);
    ASSERT_FALSE(missing.record.has_value());
    EXPECT_STREQ(missing.skip_reason, "missing_instrument_id");

    ProviderRow foreign = futures_row();
    foreign.symbol = "CME.ES2612";
    foreign.sec_id = "ES2612";
    foreign.exchange = "CME";
    const auto unsupported = map_provider_row(foreign, FetchProductClass::Futures);
    ASSERT_FALSE(unsupported.record.has_value());
    EXPECT_STREQ(unsupported.skip_reason, "unsupported_exchange");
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
    row.has_daily = true;
    row.multiplier = 5.0;
    row.exercise_price = 14600.0;

    const auto mapped = map_provider_row(row, FetchProductClass::Option);
    ASSERT_TRUE(mapped.record.has_value())
        << (mapped.skip_reason != nullptr ? mapped.skip_reason : "");
    const auto& record = *mapped.record;
    EXPECT_EQ(record.product_class, "option");
    EXPECT_EQ(record.instrument_id, "CF703MSP14600");  // 规范化（含期权级联）在应用层做
    EXPECT_EQ(record.option_type, DZ_OPTION_PUT);
    EXPECT_DOUBLE_EQ(record.option_strike, 14600.0);
    EXPECT_EQ(record.underlying_id, "CF703");  // 提供商标的标识 → 平台原生 ID
}

TEST(ProviderMappingTest, OptionWithoutCallPutMarkerIsSkippedNotFaked) {
    ProviderRow row;
    row.symbol = "CZCE.SR707C6100";
    row.sec_id = "SR707C6100";
    row.exchange = "CZCE";
    row.has_daily = true;
    row.exercise_price = 6100.0;
    const auto mapped = map_provider_row(row, FetchProductClass::Option);
    ASSERT_FALSE(mapped.record.has_value());
    ASSERT_NE(mapped.skip_reason, nullptr);
    EXPECT_STREQ(mapped.skip_reason, "option_type_unresolved");
}

TEST(ProviderMappingTest, OptionWithoutUnderlyingKeepsEmptyUnderlyingId) {
    // 映射不了的字段不填占位值：underlying 缺失留空，交给应用层按 underlying_unresolved 拒行
    ProviderRow row;
    row.symbol = "SHFE.cu2702C86000";
    row.sec_id = "cu2702C86000";
    row.exchange = "SHFE";
    row.call_or_put = "C";
    row.has_daily = true;
    row.exercise_price = 86000.0;
    const auto mapped = map_provider_row(row, FetchProductClass::Option);
    ASSERT_TRUE(mapped.record.has_value());
    EXPECT_TRUE(mapped.record->underlying_id.empty());
    EXPECT_EQ(mapped.record->option_type, DZ_OPTION_CALL);
}

TEST(ProviderMappingTest, OptionTypeMappingAcceptsKnownMarkersOnly) {
    EXPECT_EQ(map_provider_option_type("", "C"), DZ_OPTION_CALL);
    EXPECT_EQ(map_provider_option_type("", "call"), DZ_OPTION_CALL);
    EXPECT_EQ(map_provider_option_type("", "P"), DZ_OPTION_PUT);
    EXPECT_EQ(map_provider_option_type("put", ""), DZ_OPTION_PUT);
    EXPECT_EQ(map_provider_option_type("看涨", ""), DZ_OPTION_CALL);
    EXPECT_EQ(map_provider_option_type("看跌", ""), DZ_OPTION_PUT);
    EXPECT_EQ(map_provider_option_type("C", "P"), DZ_OPTION_PUT);  // call_or_put 优先
    EXPECT_EQ(map_provider_option_type("X", ""), 0);
    EXPECT_EQ(map_provider_option_type("", ""), 0);
}

TEST(ProviderMappingTest, UnderlyingIdFollowsNamespaceRule) {
    EXPECT_EQ(map_provider_underlying_id("SHFE.rb2701", "SHFE"), "rb2701");
    EXPECT_EQ(map_provider_underlying_id("CZCE.CF703", "CZCE"), "CF703");
    // 非国内期货所的标的：加 `.交易所id` 后缀（契约 §5 同一命名空间规则）
    EXPECT_EQ(map_provider_underlying_id("SSE.510050", "SHFE"), "510050.SSE");
    // 提供商对非期货所用的是自己的交易所名（SHSE/SZSE），平台注册表没有登记 →
    // fail-closed 返回空（v1 只导入期货与期货期权，ETF 期权标的不在本期范围）
    EXPECT_EQ(map_provider_underlying_id("SHSE.510050", "SHFE"), "");
    // 未登记交易所 fail-closed
    EXPECT_EQ(map_provider_underlying_id("CME.ES", "SHFE"), "");
    // 无交易所前缀：按同交易所原生代码处理
    EXPECT_EQ(map_provider_underlying_id("rb2701", "SHFE"), "rb2701");
    EXPECT_EQ(map_provider_underlying_id("", "SHFE"), "");
}

}  // namespace
