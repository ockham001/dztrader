/**
 * @file fetch_options_test.cpp
 * @brief `dzdp_gm fetch` 参数解析与两个取数范围的显式建模（#819 AC：品类 / 交易所 /
 *        范围（两个互斥形态）/ 模式参数；「某交易日」与「全部历史含退市」无共用默认值）
 *
 * 纯函数用例：不碰网络、不碰数据库。重点锁住「范围必须显式指定」与
 * 「`--trade-date` 只能和 `trading_day` 一起出现」两条防静默导错范围的约束。
 */
#include "fetch_options.h"

#include <stdexcept>
#include <string>
#include <vector>

#include <dztrader/core/exchange.h>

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

TEST(FetchOptionsTest, OptionDefaultsToBothVenueFamilies) {
    // 期权横跨两族（商品期权在期货所、股票 / 指数期权在证券场所）：缺省交易所 = 9 家并集，
    // 否则 `--product-class option` 会漏掉证券场所的期权。
    const FetchOptionsParseResult option = parse_ok(
        args_of({"--product-class", "option", "--scope", "latest", "--mode", "fill_gaps"}));
    ASSERT_EQ(option.options->exchanges.size(), 9U);
    EXPECT_EQ(option.options->exchanges.front(), "SHFE");
    EXPECT_EQ(option.options->exchanges.back(), "BSE");
}

TEST(FetchOptionsTest, RegistryVenueKindsStayTwoWay) {
    // 缺省交易所派生依赖「注册表只有国内期货所 / 证券场所两种」这一 v1 事实。新增第三种场所
    // 时本守卫会红，强制在 default_fetch_exchanges 里显式决定它属于哪一族。
    for (const dztrader::ExchangeInfo& info : dztrader::exchange_registry()) {
        if (info.is_cn_futures) {
            continue;
        }
        EXPECT_TRUE(info.id == "SSE" || info.id == "SZSE" || info.id == "BSE")
            << "unexpected non-futures venue: " << info.id;
    }
}

TEST(FetchOptionsTest, SecuritiesProductClassesDefaultToSecuritiesVenues) {
    // 契约 rest §2.12.1：请求品类 = 五个家族 token；交易所 = 平台注册表 9 家。
    // 缺省交易所按品类家族派生（期货 / 期权 → 国内六所；证券三类 → SSE / SZSE / BSE），
    // 这样 `--product-class equity` 不带 `--exchange` 也不会把请求发到期货所白跑一趟。
    const FetchOptionsParseResult equity = parse_ok(
        args_of({"--product-class", "equity", "--scope", "latest", "--mode", "fill_gaps"}));
    ASSERT_EQ(equity.options->exchanges.size(), 3U);
    EXPECT_EQ(equity.options->exchanges[0], "SSE");
    EXPECT_EQ(equity.options->exchanges[1], "SZSE");
    EXPECT_EQ(equity.options->exchanges[2], "BSE");

    // 混合品类 = 两组的并集（注册表声明序）
    const FetchOptionsParseResult mixed = parse_ok(
        args_of({"--product-class", "futures,bond", "--scope", "latest", "--mode", "fill_gaps"}));
    ASSERT_EQ(mixed.options->exchanges.size(), 9U);
    EXPECT_EQ(mixed.options->exchanges[0], "SHFE");
    EXPECT_EQ(mixed.options->exchanges[5], "GFEX");
    EXPECT_EQ(mixed.options->exchanges.back(), "BSE");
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

TEST(FetchOptionsTest, ParsesAllFiveRequestProductClasses) {
    // 契约 rest §2.12.1 / instrument §6：请求品类 = futures / option / equity / fund / bond
    const FetchOptionsParseResult result =
        parse_ok(args_of({"--product-class", "futures,option,equity,fund,bond", "--scope", "latest",
                          "--mode", "fill_gaps"}));
    ASSERT_EQ(result.options->product_classes.size(), 5U);
    EXPECT_EQ(result.options->product_classes[0], FetchProductClass::Futures);
    EXPECT_EQ(result.options->product_classes[1], FetchProductClass::Option);
    EXPECT_EQ(result.options->product_classes[2], FetchProductClass::Equity);
    EXPECT_EQ(result.options->product_classes[3], FetchProductClass::Fund);
    EXPECT_EQ(result.options->product_classes[4], FetchProductClass::Bond);
    const nlohmann::json request = dztrader::dp::gm::fetch_request_json(*result.options);
    EXPECT_EQ(request["product_classes"],
              nlohmann::json::array({"futures", "option", "equity", "fund", "bond"}));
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
    // 行级细分（`repo` / `cb` / `etf`）不是请求 token：请求品类只有五个家族。
    EXPECT_NE(last_error({"--product-class", "repo", "--scope", "latest", "--mode", "fill_gaps"})
                  .find("product class"),
              std::string::npos);
    EXPECT_NE(last_error({"--product-class", "cb", "--scope", "latest", "--mode", "fill_gaps"})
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
    // 正确分类码是复合码 1040 / 1050；证券三类的非空码 1010 / 1020 / 1030 见
    // docs/components/dzdp_gm.md §7 的分类码全扫记录（#843）。
    EXPECT_EQ(dztrader::dp::gm::fetch_product_class_sec_type1(FetchProductClass::Futures), 1040);
    EXPECT_EQ(dztrader::dp::gm::fetch_product_class_sec_type1(FetchProductClass::Option), 1050);
    EXPECT_EQ(dztrader::dp::gm::fetch_product_class_sec_type1(FetchProductClass::Equity), 1010);
    EXPECT_EQ(dztrader::dp::gm::fetch_product_class_sec_type1(FetchProductClass::Fund), 1020);
    EXPECT_EQ(dztrader::dp::gm::fetch_product_class_sec_type1(FetchProductClass::Bond), 1030);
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
    // 请求方向显式映射：平台 `SSE` → 提供商侧 `SHSE`（契约 instrument §5，其余同名）
    EXPECT_EQ(dztrader::dp::gm::fetch_exchanges_csv({"SSE", "SZSE", "SHFE"}), "SHSE,SZSE,SHFE");
    EXPECT_EQ(dztrader::dp::gm::fetch_exchanges_csv({}), "");
    EXPECT_EQ(dztrader::dp::gm::fetch_product_classes_csv(
                  {FetchProductClass::Futures, FetchProductClass::Option}),
              "futures,option");
    EXPECT_EQ(dztrader::dp::gm::fetch_product_classes_csv(
                  {FetchProductClass::Equity, FetchProductClass::Fund, FetchProductClass::Bond}),
              "equity,fund,bond");
    // 未映射的平台交易所 fail-closed：不把平台 id 原样发给提供商（会静默 0 行）。
    // `[[nodiscard]]` 的返回值在 EXPECT_THROW 里会被宏丢弃，显式 `static_cast<void>` 消掉
    // MSVC /W4 /WX 的 C4834（Linux GCC 不报、只有 Windows CI 会红——#855 CI 实测）。
    EXPECT_THROW(static_cast<void>(dztrader::dp::gm::fetch_exchanges_csv({"NYSE"})),
                 std::invalid_argument);
}

}  // namespace
