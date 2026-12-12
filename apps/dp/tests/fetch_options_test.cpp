/**
 * @file fetch_options_test.cpp
 * @brief `dzdp_gm fetch` 参数解析与两个取数范围的显式建模（#819 AC：品类 / 交易所 /
 *        范围（两个互斥形态）/ 模式参数；「某交易日」与「全部历史含退市」无共用默认值）
 *
 * 纯函数用例：不碰网络、不碰数据库。重点锁住「范围必须显式指定」与
 * 「`--trade-date` 只能和 `trading_day` 一起出现」两条防静默导错范围的约束。
 */
#include "fetch_options.h"

#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace {

using dztrader::dp::gm::FetchOptions;
using dztrader::dp::gm::FetchOptionsParseResult;
using dztrader::dp::gm::FetchProductClass;
using dztrader::dp::gm::FetchScopeKind;

std::vector<std::string_view> args_of(std::initializer_list<std::string_view> values) {
    return std::vector<std::string_view>(values);
}

FetchOptionsParseResult parse_ok(const std::vector<std::string_view>& args) {
    FetchOptionsParseResult result = dztrader::dp::gm::parse_fetch_options(args);
    EXPECT_TRUE(result.options.has_value()) << result.error;
    EXPECT_TRUE(result.error.empty()) << result.error;
    return result;
}

TEST(FetchOptionsTest, MinimalFuturesLatestParsesWithDefaultExchanges) {
    const FetchOptionsParseResult result = parse_ok(
        args_of({"--product-class", "futures", "--scope", "latest", "--mode", "fill_gaps"}));
    const FetchOptions& options = *result.options;
    ASSERT_EQ(options.product_classes.size(), 1U);
    EXPECT_EQ(options.product_classes[0], FetchProductClass::Futures);
    EXPECT_EQ(options.scope.kind, FetchScopeKind::Latest);
    EXPECT_TRUE(options.scope.trading_day.empty());
    ASSERT_EQ(options.exchanges.size(), 6U);
    EXPECT_EQ(options.exchanges[0], "SHFE");
    EXPECT_EQ(options.exchanges[5], "GFEX");
    EXPECT_EQ(options.mode, dztrader::marketstore::InstrumentImportMode::FillGaps);
    EXPECT_FALSE(options.batch_id.has_value());
    EXPECT_EQ(options.timeout_seconds, FetchOptions::kDefaultFetchTimeoutSeconds);
    EXPECT_EQ(options.provider, "gm");
}

TEST(FetchOptionsTest, TradingDayRequiresTradeDate) {
    const FetchOptionsParseResult result = dztrader::dp::gm::parse_fetch_options(
        args_of({"--product-class", "futures", "--scope", "trading_day", "--mode", "fill_gaps"}));
    EXPECT_FALSE(result.options.has_value());
    EXPECT_NE(result.error.find("--trade-date"), std::string::npos) << result.error;
}

TEST(FetchOptionsTest, LatestRejectsTradeDate) {
    const FetchOptionsParseResult result = dztrader::dp::gm::parse_fetch_options(
        args_of({"--product-class", "futures", "--scope", "latest", "--mode", "fill_gaps",
                 "--trade-date", "2026-12-11"}));
    EXPECT_FALSE(result.options.has_value());
    EXPECT_NE(result.error.find("trading_day"), std::string::npos) << result.error;
}

TEST(FetchOptionsTest, TradingDayParsesDateAndKeepsScopeKind) {
    const FetchOptionsParseResult result =
        parse_ok(args_of({"--product-class", "futures", "--scope", "trading_day", "--trade-date",
                          "2026-12-11", "--mode", "overwrite"}));
    const FetchOptions& options = *result.options;
    EXPECT_EQ(options.scope.kind, FetchScopeKind::TradingDay);
    EXPECT_EQ(options.scope.trading_day, "2026-12-11");
    EXPECT_EQ(options.mode, dztrader::marketstore::InstrumentImportMode::Overwrite);
}

TEST(FetchOptionsTest, TradingDayDashAliasAccepted) {
    const FetchOptionsParseResult result =
        parse_ok(args_of({"--product-class", "futures", "--scope", "trading-day", "--trade-date",
                          "2026-12-11", "--mode", "fill_gaps"}));
    EXPECT_EQ(result.options->scope.kind, FetchScopeKind::TradingDay);
}

TEST(FetchOptionsTest, ScopeIsRequiredAndHasNoDefault) {
    const FetchOptionsParseResult result = dztrader::dp::gm::parse_fetch_options(
        args_of({"--product-class", "futures", "--mode", "fill_gaps"}));
    EXPECT_FALSE(result.options.has_value());
    EXPECT_NE(result.error.find("--scope"), std::string::npos) << result.error;
}

TEST(FetchOptionsTest, ModeIsRequired) {
    const FetchOptionsParseResult result = dztrader::dp::gm::parse_fetch_options(
        args_of({"--product-class", "futures", "--scope", "latest"}));
    EXPECT_FALSE(result.options.has_value());
    EXPECT_NE(result.error.find("--mode"), std::string::npos) << result.error;
}

TEST(FetchOptionsTest, ProductClassIsRequired) {
    const FetchOptionsParseResult result = dztrader::dp::gm::parse_fetch_options(
        args_of({"--scope", "latest", "--mode", "fill_gaps"}));
    EXPECT_FALSE(result.options.has_value());
    EXPECT_NE(result.error.find("--product-class"), std::string::npos) << result.error;
}

TEST(FetchOptionsTest, ProductClassesAndExchangesAcceptCommaAndRepeat) {
    const FetchOptionsParseResult result = parse_ok(
        args_of({"--product-class", "futures,option", "--product-class", "futures", "--exchange",
                 "CZCE,SHFE", "--exchange", "CZCE", "--scope", "latest", "--mode", "fill_gaps"}));
    const FetchOptions& options = *result.options;
    ASSERT_EQ(options.product_classes.size(), 2U);
    EXPECT_EQ(options.product_classes[0], FetchProductClass::Futures);
    EXPECT_EQ(options.product_classes[1], FetchProductClass::Option);
    ASSERT_EQ(options.exchanges.size(), 2U);
    EXPECT_EQ(options.exchanges[0], "CZCE");
    EXPECT_EQ(options.exchanges[1], "SHFE");
}

TEST(FetchOptionsTest, RejectsUnknownOptionAndMissingValue) {
    const FetchOptionsParseResult unknown = dztrader::dp::gm::parse_fetch_options(
        args_of({"--product-class", "futures", "--scope", "latest", "--mode", "fill_gaps",
                 "--bogus", "x"}));
    EXPECT_FALSE(unknown.options.has_value());
    EXPECT_NE(unknown.error.find("--bogus"), std::string::npos) << unknown.error;

    const FetchOptionsParseResult missing_value =
        dztrader::dp::gm::parse_fetch_options(args_of({"--product-class", "futures", "--scope"}));
    EXPECT_FALSE(missing_value.options.has_value());
    EXPECT_NE(missing_value.error.find("missing value"), std::string::npos) << missing_value.error;
}

TEST(FetchOptionsTest, RejectsDuplicateSingletonOptions) {
    const FetchOptionsParseResult result = dztrader::dp::gm::parse_fetch_options(
        args_of({"--product-class", "futures", "--scope", "latest", "--scope", "latest", "--mode",
                 "fill_gaps"}));
    EXPECT_FALSE(result.options.has_value());
    EXPECT_NE(result.error.find("duplicate"), std::string::npos) << result.error;
}

TEST(FetchOptionsTest, RejectsUnsupportedValues) {
    const auto last_error = [](std::initializer_list<std::string_view> values) {
        const FetchOptionsParseResult result =
            dztrader::dp::gm::parse_fetch_options(std::vector<std::string_view>(values));
        EXPECT_FALSE(result.options.has_value());
        return result.error;
    };
    EXPECT_NE(last_error({"--product-class", "equity", "--scope", "latest", "--mode", "fill_gaps"})
                  .find("product class"),
              std::string::npos);
    EXPECT_NE(last_error({"--product-class", "futures", "--exchange", "CME", "--scope", "latest",
                          "--mode", "fill_gaps"})
                  .find("exchange"),
              std::string::npos);
    EXPECT_NE(last_error({"--product-class", "futures", "--scope", "today", "--mode", "fill_gaps"})
                  .find("scope"),
              std::string::npos);
    EXPECT_NE(last_error({"--product-class", "futures", "--scope", "latest", "--mode", "merge"})
                  .find("mode"),
              std::string::npos);
    EXPECT_NE(last_error({"--product-class", "futures", "--scope", "latest", "--mode", "fill_gaps",
                          "--provider", "tqsdk"})
                  .find("provider"),
              std::string::npos);
}

TEST(FetchOptionsTest, RejectsInvalidTradeDates) {
    const auto date_error = [](std::string_view date) {
        const std::vector<std::string_view> args = {"--product-class", "futures",      "--scope",
                                                    "trading_day",     "--trade-date", date,
                                                    "--mode",          "fill_gaps"};
        return dztrader::dp::gm::parse_fetch_options(args).error;
    };
    EXPECT_NE(date_error("2026-02-30").find("YYYY-MM-DD"), std::string::npos);
    EXPECT_NE(date_error("2026-2-3").find("YYYY-MM-DD"), std::string::npos);
    EXPECT_NE(date_error("not-a-date").find("YYYY-MM-DD"), std::string::npos);
}

TEST(FetchOptionsTest, RejectsInvalidBatchIdAndTimeout) {
    const auto batch_error = [](std::string_view value) {
        const std::vector<std::string_view> args = {"--product-class", "futures", "--scope",
                                                    "latest",          "--mode",  "fill_gaps",
                                                    "--batch-id",      value};
        return dztrader::dp::gm::parse_fetch_options(args).error;
    };
    EXPECT_NE(batch_error("0").find("batch id"), std::string::npos);
    EXPECT_NE(batch_error("-3").find("batch id"), std::string::npos);
    EXPECT_NE(batch_error("abc").find("batch id"), std::string::npos);

    const std::vector<std::string_view> timeout_args = {
        "--product-class", "futures",   "--scope",           "latest",
        "--mode",          "fill_gaps", "--timeout-seconds", "86401"};
    EXPECT_NE(dztrader::dp::gm::parse_fetch_options(timeout_args).error.find("timeout"),
              std::string::npos);
}

TEST(FetchOptionsTest, ParsesBatchIdAndTimeout) {
    const FetchOptionsParseResult result =
        parse_ok(args_of({"--product-class", "futures", "--scope", "latest", "--mode", "fill_gaps",
                          "--batch-id", "7", "--timeout-seconds", "0"}));
    ASSERT_TRUE(result.options->batch_id.has_value());
    EXPECT_EQ(*result.options->batch_id, 7);
    EXPECT_EQ(result.options->timeout_seconds, 0);
}

TEST(FetchOptionsTest, HelpRequestIsNotAnError) {
    const FetchOptionsParseResult result =
        dztrader::dp::gm::parse_fetch_options(args_of({"--help"}));
    EXPECT_TRUE(result.help);
    EXPECT_FALSE(result.options.has_value());
    EXPECT_TRUE(result.error.empty());
}

TEST(FetchOptionsTest, SecTypeCodesAreCompoundNotPythonEnum) {
    // #817 探针实测：传 Python 枚举值 4 => status=0 + 0 行（静默空结果）；
    // 正确分类码是 1040 / 1050（docs/components/dzdp_gm.md §3.1）
    EXPECT_EQ(dztrader::dp::gm::fetch_product_class_sec_type1(FetchProductClass::Futures), 1040);
    EXPECT_EQ(dztrader::dp::gm::fetch_product_class_sec_type1(FetchProductClass::Option), 1050);
}

TEST(FetchOptionsTest, RequestJsonShapeMatchesRestContract) {
    FetchOptionsParseResult latest =
        parse_ok(args_of({"--product-class", "futures", "--exchange", "CZCE,SHFE", "--scope",
                          "latest", "--mode", "fill_gaps"}));
    const nlohmann::json latest_json = dztrader::dp::gm::fetch_request_json(*latest.options);
    EXPECT_EQ(latest_json["scope"]["kind"], "latest");
    EXPECT_FALSE(latest_json["scope"].contains("date"));
    ASSERT_EQ(latest_json["product_classes"].size(), 1U);
    EXPECT_EQ(latest_json["product_classes"][0], "futures");
    ASSERT_EQ(latest_json["exchanges"].size(), 2U);
    EXPECT_EQ(latest_json["exchanges"][0], "CZCE");
    EXPECT_EQ(latest_json["exchanges"][1], "SHFE");

    FetchOptionsParseResult day =
        parse_ok(args_of({"--product-class", "futures", "--scope", "trading_day", "--trade-date",
                          "2026-12-11", "--mode", "overwrite"}));
    const nlohmann::json day_json = dztrader::dp::gm::fetch_request_json(*day.options);
    EXPECT_EQ(day_json["scope"]["kind"], "trading_day");
    EXPECT_EQ(day_json["scope"]["date"], "2026-12-11");
}

TEST(FetchOptionsTest, CsvBuilders) {
    EXPECT_EQ(dztrader::dp::gm::fetch_exchanges_csv({"CZCE", "SHFE"}), "CZCE,SHFE");
    EXPECT_EQ(dztrader::dp::gm::fetch_exchanges_csv({}), "");
    EXPECT_EQ(dztrader::dp::gm::fetch_product_classes_csv(
                  {FetchProductClass::Futures, FetchProductClass::Option}),
              "futures,option");
}

}  // namespace
