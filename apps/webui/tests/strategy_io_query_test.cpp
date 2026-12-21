/**
 * @file strategy_io_query_test.cpp
 * @brief 策略控制台历史查询参数解析与响应信封纯函数测试（契约 rest §2.14，issue #1010）。
 *
 * 覆盖：`before_id` / `limit` 纯数字解析（缺省、边界、非数字 / 符号 / 空白 / 小数 / 溢出）、
 * 可用信封（items 字段形状、next_cursor 字符串 / null、长文本 / 内嵌 NUL / UTF-8）与
 * 降级信封（五码、仅 available/reason 两键）、注入路径提供者的只读降级不重建库。
 */

#include "strategy_io_query.h"

#include "test_temp_dir.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dztrader::webui {
namespace {

using platform::StrategyIoAvailability;
using platform::StrategyIoQueryResult;
using platform::StrategyIoRecord;

// ===== 参数解析（契约 rest §2.14「控制台历史」）=====

TEST(StrategyIoQueryParseTest, OmittedOrEmptyParamsUseDefaults) {
    for (const auto& [before_id, limit] :
         std::vector<std::pair<std::string_view, std::string_view>>{{"", ""}, {"", "200"}}) {
        const auto parsed = parse_strategy_io_query(before_id, limit);
        ASSERT_TRUE(parsed.query.has_value()) << before_id << "/" << limit;
        EXPECT_FALSE(parsed.query->before_id.has_value());
        EXPECT_EQ(parsed.query->limit, kStrategyIoDefaultLimit);
        EXPECT_EQ(parsed.query->limit, 200);
    }
}

TEST(StrategyIoQueryParseTest, BeforeIdAcceptsPositiveInt64Decimal) {
    for (const auto& [text, expected] : std::vector<std::pair<const char*, int64_t>>{
             {"1", 1},
             {"42", 42},
             {"007", 7},
             {"9223372036854775807", std::numeric_limits<int64_t>::max()},
         }) {
        const auto parsed = parse_strategy_io_query(text, "");
        ASSERT_TRUE(parsed.query.has_value()) << text;
        ASSERT_TRUE(parsed.query->before_id.has_value()) << text;
        EXPECT_EQ(*parsed.query->before_id, expected) << text;
        EXPECT_EQ(parsed.query->limit, kStrategyIoDefaultLimit);
    }
}

TEST(StrategyIoQueryParseTest, BeforeIdRejectsNonDecimalZeroNegativeAndOverflow) {
    for (const char* bad : {"0", "-1", "+1", " 1", "1 ", " ", "1.5", "abc", "12a", "a12",
                            "9223372036854775808", "99999999999999999999999999999", "1e3"}) {
        const auto parsed = parse_strategy_io_query(bad, "");
        EXPECT_FALSE(parsed.query.has_value()) << "before_id=" << bad;
    }
}

TEST(StrategyIoQueryParseTest, LimitAcceptsOneThroughOneThousand) {
    for (const auto& [text, expected] : std::vector<std::pair<const char*, int>>{
             {"1", 1}, {"200", 200}, {"1000", 1000}, {"005", 5}}) {
        const auto parsed = parse_strategy_io_query("", text);
        ASSERT_TRUE(parsed.query.has_value()) << text;
        EXPECT_EQ(parsed.query->limit, expected) << text;
        EXPECT_FALSE(parsed.query->before_id.has_value());
    }
}

TEST(StrategyIoQueryParseTest, LimitRejectsOutOfRangeNonDecimalAndOverflow) {
    for (const char* bad : {"0", "1001", "-1", "+1", " 10", "10 ", " ", "1.5", "abc", "12abc",
                            "99999999999999999999999"}) {
        const auto parsed = parse_strategy_io_query("", bad);
        EXPECT_FALSE(parsed.query.has_value()) << "limit=" << bad;
    }
}

// ===== 响应信封组装 =====

TEST(StrategyIoResponseJsonTest, AvailableEnvelopePreservesFieldsAndNextCursorString) {
    StrategyIoRecord first;
    first.id = 42;
    first.strategy_id = "stg_demo";
    first.direction = "in";
    first.ts = 1700000000123;
    first.content = "hello";
    first.content.push_back('\0');
    first.content += "世界";

    StrategyIoRecord second;
    second.id = 7;
    second.strategy_id = "stg_demo";
    second.direction = "out";
    second.ts = 1700000000456;
    second.content = std::string(4096, 'x');

    StrategyIoQueryResult result;
    result.availability = StrategyIoAvailability::Ok;
    result.items = {first, second};
    result.next_cursor = 7;

    const auto body = strategy_io_response_json(result);
    ASSERT_TRUE(body.is_object());
    EXPECT_EQ(body.size(), 3u);
    EXPECT_TRUE(body.contains("available"));
    EXPECT_TRUE(body.contains("items"));
    EXPECT_TRUE(body.contains("next_cursor"));
    EXPECT_EQ(body.at("available").get<bool>(), true);

    const auto& items = body.at("items");
    ASSERT_TRUE(items.is_array());
    ASSERT_EQ(items.size(), 2u);
    for (const auto& item : items) {
        ASSERT_TRUE(item.is_object());
        EXPECT_EQ(item.size(), 5u);
        EXPECT_TRUE(item.contains("id"));
        EXPECT_TRUE(item.contains("strategy_id"));
        EXPECT_TRUE(item.contains("direction"));
        EXPECT_TRUE(item.contains("ts"));
        EXPECT_TRUE(item.contains("content"));
        EXPECT_TRUE(item.at("id").is_number_integer());
        EXPECT_TRUE(item.at("strategy_id").is_string());
        EXPECT_TRUE(item.at("direction").is_string());
        EXPECT_TRUE(item.at("ts").is_number_integer());
        EXPECT_TRUE(item.at("content").is_string());
    }
    EXPECT_EQ(items[0].at("id").get<int64_t>(), 42);
    EXPECT_EQ(items[0].at("strategy_id").get<std::string>(), "stg_demo");
    EXPECT_EQ(items[0].at("direction").get<std::string>(), "in");
    EXPECT_EQ(items[0].at("ts").get<int64_t>(), 1700000000123);
    EXPECT_EQ(items[0].at("content").get<std::string>(), first.content);
    EXPECT_EQ(items[1].at("id").get<int64_t>(), 7);
    EXPECT_EQ(items[1].at("direction").get<std::string>(), "out");
    EXPECT_EQ(items[1].at("content").get<std::string>(), second.content);

    ASSERT_TRUE(body.at("next_cursor").is_string());
    EXPECT_EQ(body.at("next_cursor").get<std::string>(), "7");
}

TEST(StrategyIoResponseJsonTest, AvailableEnvelopeEmptyItemsHasNullNextCursor) {
    StrategyIoQueryResult result;
    result.availability = StrategyIoAvailability::Ok;

    const auto body = strategy_io_response_json(result);
    ASSERT_TRUE(body.is_object());
    EXPECT_EQ(body.size(), 3u);
    EXPECT_EQ(body.at("available").get<bool>(), true);
    ASSERT_TRUE(body.at("items").is_array());
    EXPECT_TRUE(body.at("items").empty());
    EXPECT_TRUE(body.at("next_cursor").is_null());
}

TEST(StrategyIoResponseJsonTest, DegradedEnvelopeHasOnlyAvailableAndReasonForAllFiveCodes) {
    const std::vector<std::pair<StrategyIoAvailability, const char*>> cases = {
        {StrategyIoAvailability::NotFound, "not_found"},
        {StrategyIoAvailability::SchemaMismatch, "schema_mismatch"},
        {StrategyIoAvailability::OpenFailed, "open_failed"},
        {StrategyIoAvailability::Busy, "busy"},
        {StrategyIoAvailability::QueryFailed, "query_failed"},
    };
    for (const auto& [availability, reason] : cases) {
        StrategyIoQueryResult result;
        result.availability = availability;
        // 降级时即使结果携带了数据也必须丢弃，响应只有 available / reason 两键。
        result.items.push_back(StrategyIoRecord{1, "stg_demo", "out", 1, "leak"});
        result.next_cursor = 1;

        const auto body = strategy_io_response_json(result);
        ASSERT_TRUE(body.is_object()) << reason;
        EXPECT_EQ(body.size(), 2u) << reason;
        EXPECT_TRUE(body.contains("available")) << reason;
        EXPECT_TRUE(body.contains("reason")) << reason;
        EXPECT_FALSE(body.contains("items")) << reason;
        EXPECT_FALSE(body.contains("next_cursor")) << reason;
        EXPECT_EQ(body.at("available").get<bool>(), false) << reason;
        EXPECT_EQ(body.at("reason").get<std::string>(), reason);
    }
}

// ===== 服务注入：路径提供者 + 缺失库降级不创建文件 =====

TEST(StrategyIoQueryServiceTest, InjectedMissingPathDegradesNotFoundWithoutCreatingFile) {
    const dztrader::test::ScopedTempDir dir("dz_webui_strategy_io_query_test");
    const auto db_path = dir.path() / "strategy.db";
    int provider_calls = 0;
    const StrategyIoQueryService service([&provider_calls, path = db_path.string()]() {
        ++provider_calls;
        return path;
    });

    const auto outcome = service.query("stg_demo", StrategyIoQuery{});
    EXPECT_EQ(provider_calls, 1);
    EXPECT_EQ(outcome.availability, StrategyIoAvailability::NotFound);
    ASSERT_TRUE(outcome.body.is_object());
    EXPECT_EQ(outcome.body.size(), 2u);
    EXPECT_EQ(outcome.body.value("available", true), false);
    EXPECT_EQ(outcome.body.value("reason", std::string()), "not_found");
    EXPECT_FALSE(std::filesystem::exists(db_path));
}

}  // namespace
}  // namespace dztrader::webui
