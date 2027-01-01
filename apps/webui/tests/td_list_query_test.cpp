/**
 * @file td_list_query_test.cpp
 * @brief 列表端点通用参数 / 账户范围 / 游标 / 时间锚（契约 rest §2.9.2/§2.9.6）。
 *
 * 委托与成交共用同一份实现（`td_list_query.h`）：这些纯函数是两条读路径的共同前置条件，
 * 任何一条断言失败都会同时影响委托与成交列表，因此单独成文件而不是塞进某个端点用例。
 * 只断言对外承诺（解析结果、作用域相等性、锚点值），不断言内部编码细节。
 */

#include "td_list_query.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace dztrader::webui {
namespace {

std::function<std::string(std::string_view)> params(std::map<std::string, std::string> values) {
    return [values = std::move(values)](std::string_view key) -> std::string {
        auto it = values.find(std::string(key));
        return it == values.end() ? std::string{} : it->second;
    };
}

// ===== 参数解析（契约 rest §2.9.2）=====

TEST(TdListParamsTest, DefaultsAreTwoHundredWithNoCursorAndAllAccounts) {
    const auto parsed = td_parse_list_params(params({}));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->limit, kTdListDefaultLimit);
    EXPECT_EQ(parsed->limit, 200);
    EXPECT_TRUE(parsed->cursor.empty());
    EXPECT_TRUE(parsed->accounts.empty());
}

TEST(TdListParamsTest, LimitAcceptsOneThroughOneThousand) {
    for (const int limit : {1, 200, 1000}) {
        const auto parsed = td_parse_list_params(params({{"limit", std::to_string(limit)}}));
        ASSERT_TRUE(parsed.has_value()) << limit;
        EXPECT_EQ(parsed->limit, limit);
    }
    for (const char* bad : {"0", "1001", "-1", "abc", "12abc", ""}) {
        const auto parsed = td_parse_list_params(params({{"limit", bad}}));
        if (std::string_view(bad).empty()) {
            // 空值 = 缺省，不是错误
            EXPECT_TRUE(parsed.has_value()) << "empty limit should fall back to default";
            EXPECT_EQ(parsed->limit, kTdListDefaultLimit);
        } else {
            EXPECT_FALSE(parsed.has_value()) << bad;
        }
    }
}

TEST(TdListParamsTest, AccountsAreTrimmedDedupedAndSorted) {
    // 契约 rest §2.9.2：去首尾空白、空项跳过、重复忽略；归一化使 a,b 与 b,a 同作用域。
    const auto parsed = td_parse_list_params(params({{"accounts", " ACC2 , ACC1,,ACC2 , "}}));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->accounts, (std::vector<std::string>{"ACC1", "ACC2"}));
}

TEST(TdListParamsTest, EmptyAccountsMeansAllOnlineAccounts) {
    const auto parsed = td_parse_list_params(params({{"accounts", ""}}));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_TRUE(parsed->accounts.empty());
}

TEST(TdListParamsTest, CursorIsTrimmedButKeptOpaque) {
    const auto parsed = td_parse_list_params(params({{"cursor", "  abc123  "}}));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->cursor, "abc123");
}

TEST(TdListParamsTest, SharedDefaultParserIgnoresSortAndDirForPositionsAndFunds) {
    // 持仓 / 资金不在服务端排序范围（契约 rest §2.9.2）：共享默认解析器不校验 sort/dir。
    const auto parsed = td_parse_list_params(params({{"sort", "bogus"}, {"dir", "up"}}));
    ASSERT_TRUE(parsed.has_value());
}

// ===== 历史交易日参数（契约 rest §2.9.1/§2.9.2）=====

TEST(TdTradingDateTest, AcceptsOnlyCanonicalRealCalendarDays) {
    // 合法：8 位数字且是真实日历日（含闰年 2 月 29 日）。
    for (const char* good : {"20261009", "20260228", "20240229", "19700101"}) {
        EXPECT_EQ(td_parse_trading_date(good), std::optional<std::string>(good)) << good;
    }
    // 非法：带分隔符 / 位数不对 / 非日历日（13 月、2 月 30 日）/ 非数字 / 空串。
    for (const char* bad : {"2026-11-03", "2026113", "20261301", "20261309", "20260230", "20260229",
                            "abcd1234", "", " 20261009"}) {
        EXPECT_FALSE(td_parse_trading_date(bad).has_value()) << bad;
    }
}

TEST(TdListParamsTest, DateIsOptionalAndRejectsInvalidValues) {
    // 缺省 / 空串 / 纯空白 = 未给出（不是错误，契约 §2.9.2「空串等价缺省」）。
    for (const char* absent : {"", "   "}) {
        const auto parsed = td_parse_list_params(params({{"date", absent}}));
        ASSERT_TRUE(parsed.has_value()) << absent;
        EXPECT_FALSE(parsed->date.has_value()) << absent;
    }
    // 合法值：trim 后规范化保存。
    const auto valid = td_parse_list_params(params({{"date", " 20261008 "}}));
    ASSERT_TRUE(valid.has_value());
    ASSERT_TRUE(valid->date.has_value());
    EXPECT_EQ(*valid->date, "20261008");
    // 非空但非法 → nullopt（controller 回 400）。
    for (const char* bad : {"2026-11-03", "2026113", "20261301", "20261309", "abcd"}) {
        EXPECT_FALSE(td_parse_list_params(params({{"date", bad}})).has_value()) << bad;
    }
}

TEST(TdHistoryScopeTokenTest, HistoryTokenIsDistinctFromRealtimeDayToken) {
    // 历史模式 token = "h\x1f" + date，与实时模式的纯日期 token 不同。
    const std::string history = td_history_scope_token("20261009");
    EXPECT_NE(history, "20261009");
    EXPECT_EQ(history, std::string("h\x1f") + "20261009");
    EXPECT_EQ(td_history_scope_token("20261009"), history);  // 稳定
    EXPECT_NE(td_history_scope_token("20261010"), history);  // 日期不同
}

TEST(TdCursorTest, HistoryAndRealtimeScopesDoNotValidateEachOthersCursors) {
    const std::vector<std::string> accounts = {"ACC1"};
    // date == 当前交易日时两者 token 不同：跨模式游标必须被拒。
    const uint64_t realtime = td_cursor_scope("GET /api/td/orders", accounts, "20261009");
    const uint64_t history =
        td_cursor_scope("GET /api/td/orders", accounts, td_history_scope_token("20261009"));
    EXPECT_NE(realtime, history);

    const std::string realtime_cursor = td_encode_cursor(realtime, "54000|1");
    EXPECT_TRUE(td_decode_cursor(realtime_cursor, realtime).has_value());
    EXPECT_FALSE(td_decode_cursor(realtime_cursor, history).has_value());

    const std::string history_cursor = td_encode_cursor(history, "54000|1");
    EXPECT_TRUE(td_decode_cursor(history_cursor, history).has_value());
    EXPECT_FALSE(td_decode_cursor(history_cursor, realtime).has_value());
}

// ===== 账户范围（契约 rest §2.9.1）=====

TEST(TdScopeAccountsTest, EmptyRequestMeansAllOnlineSortedAndDeduped) {
    const auto scope = td_scope_accounts({}, {"ACC2", "ACC1", "ACC2"});
    EXPECT_EQ(scope, (std::vector<std::string>{"ACC1", "ACC2"}));
}

TEST(TdScopeAccountsTest, RequestIntersectsOnlineSetIgnoringUnknown) {
    const auto scope = td_scope_accounts({"ACC2", "ACC9"}, {"ACC1", "ACC2"});
    EXPECT_EQ(scope, (std::vector<std::string>{"ACC2"}));
}

TEST(TdScopeAccountsTest, EmptyScopeWhenNothingIntersects) {
    EXPECT_TRUE(td_scope_accounts({"ACC9"}, {"ACC1"}).empty());
    EXPECT_TRUE(td_scope_accounts({}, {}).empty());
}

// ===== 游标（契约 rest §2.9.2：不透明、绑定作用域、往返无损）=====

TEST(TdCursorTest, EncodeDecodeRoundTripsTheCoordinate) {
    const uint64_t scope = td_cursor_scope("GET /api/td/trades", {"ACC1"}, "20261009");
    const std::string cursor = td_encode_cursor(scope,
                                                "54000|abc\x1f"
                                                "def");
    const auto coord = td_decode_cursor(cursor, scope);
    ASSERT_TRUE(coord.has_value());
    EXPECT_EQ(*coord,
              "54000|abc\x1f"
              "def");
}

TEST(TdCursorTest, CursorIsOpaqueHexWithoutControlCharacters) {
    const uint64_t scope = td_cursor_scope("GET /api/td/orders", {}, "20261009");
    const std::string cursor = td_encode_cursor(scope,
                                                "a\x1f"
                                                "b");
    for (const char ch : cursor) {
        const bool is_hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        EXPECT_TRUE(is_hex) << "cursor must be plain hex, got char code " << int(ch);
    }
}

TEST(TdCursorTest, ScopeMismatchIsRejected) {
    const uint64_t scope = td_cursor_scope("GET /api/td/trades", {"ACC1"}, "20261009");
    const std::string cursor = td_encode_cursor(scope, "54000|x");
    // 账户变化 / 交易日变化 / 端点变化 都必须让游标作废（契约 rest §2.9.2）。
    EXPECT_FALSE(td_decode_cursor(
                     cursor, td_cursor_scope("GET /api/td/trades", {"ACC1", "ACC2"}, "20261009"))
                     .has_value());
    EXPECT_FALSE(
        td_decode_cursor(cursor, td_cursor_scope("GET /api/td/trades", {"ACC1"}, "20261010"))
            .has_value());
    EXPECT_FALSE(
        td_decode_cursor(cursor, td_cursor_scope("GET /api/td/orders", {"ACC1"}, "20261009"))
            .has_value());
}

TEST(TdCursorTest, MalformedCursorIsRejected) {
    const uint64_t scope = td_cursor_scope("GET /api/td/trades", {}, "20261009");
    for (const char* bad : {"", "zz", "0", "abc", "deadbeef"}) {
        EXPECT_FALSE(td_decode_cursor(bad, scope).has_value()) << bad;
    }
}

TEST(TdCursorTest, ScopeFingerprintIsStableAcrossCalls) {
    // 跨进程/重启稳定（FNV-1a，不用 std::hash）：同输入必同值。
    const uint64_t first = td_cursor_scope("GET /api/td/trades", {"ACC1", "ACC2"}, "20261009");
    const uint64_t second = td_cursor_scope("GET /api/td/trades", {"ACC1", "ACC2"}, "20261009");
    EXPECT_EQ(first, second);
    // 不同端点 / 账户 / 交易日至少有一个不同（碰撞概率可忽略）
    EXPECT_NE(first, td_cursor_scope("GET /api/td/orders", {"ACC1", "ACC2"}, "20261009"));
    EXPECT_NE(first, td_cursor_scope("GET /api/td/trades", {"ACC1"}, "20261009"));
    EXPECT_NE(first, td_cursor_scope("GET /api/td/trades", {"ACC1", "ACC2"}, "20261010"));
}

// ===== 排序时间锚（契约 rest §2.9.6：18:00 锚点）=====

TEST(TdTimeAnchorTest, ShiftsByEighteenHours) {
    // 18:00 = 64800 → 锚点 0
    EXPECT_EQ(td_time_anchor(64800), 0);
    // 09:00 = 32400 → 锚点 54000
    EXPECT_EQ(td_time_anchor(32400), 54000);
    // 夜盘 21:00 = 75600 → 锚点 10800（归入所属交易日，且排在日盘之后）
    EXPECT_EQ(td_time_anchor(75600), 10800);
    // 23:59:59 = 86399 → 锚点 21599
    EXPECT_EQ(td_time_anchor(86399), 21599);
    // 00:00 → 锚点 21600
    EXPECT_EQ(td_time_anchor(0), 21600);
}

TEST(TdTimeAnchorTest, NormalizesNegativeAndOverflowingSeconds) {
    // 脏数据不得让排序崩：负数与超过一天的值按 24h 取模归一。
    EXPECT_EQ(td_time_anchor(-1), td_time_anchor(86399));
    EXPECT_EQ(td_time_anchor(-21600), 0);
    EXPECT_EQ(td_time_anchor(86400), td_time_anchor(0));
    EXPECT_EQ(td_time_anchor(86400 + 32400), td_time_anchor(32400));
}

TEST(TdTimeAnchorTest, SqlExpressionIsSameSourceAsTheAnchorFunction) {
    // SQL 片段必须与 td_time_anchor 同源：直接对同一秒校验表达式形状（契约 §2.9.6 只约束语义，
    // 此处只验证「常量来自同一实现」这一结构事实：表达式里出现 21600 与 86400）。
    const std::string sql = td_time_anchor_sql("t");
    EXPECT_NE(sql.find("t.time"), std::string::npos);
    EXPECT_NE(sql.find("21600"), std::string::npos);
    EXPECT_NE(sql.find("86400"), std::string::npos);
    EXPECT_EQ(td_time_anchor_sql("t"), td_time_anchor_sql("t"));
}

// ===== 响应信封（契约 rest §2.9.2）=====

TEST(TdListEnvelopeTest, CarriesTheFiveContractKeys) {
    const nlohmann::json body = td_list_envelope(std::string("20261009"), {"ACC1", "ACC2"});
    EXPECT_TRUE(body["available"].get<bool>());
    EXPECT_EQ(body["trading_day"].get<std::string>(), "20261009");
    ASSERT_EQ(body["online_accounts"].size(), 2U);
    EXPECT_TRUE(body["items"].is_array());
    EXPECT_TRUE(body["items"].empty());
    EXPECT_TRUE(body["next_cursor"].is_null());
    EXPECT_EQ(body.size(), 5U);
}

TEST(TdListEnvelopeTest, NullTradingDayWhenNoOnlineAccounts) {
    const nlohmann::json body = td_list_envelope(std::nullopt, {});
    EXPECT_TRUE(body["trading_day"].is_null());
    EXPECT_TRUE(body["items"].empty());
    EXPECT_TRUE(body["next_cursor"].is_null());
}

// ===== 有效排序 (sort, dir) 作用域 / 排序坐标 / 显式时间键（契约 rest §2.9.2，#1370）=====

TEST(TdSortScopeTest, EmptySortScopeMatchesThreeArgScopeByteForByte) {
    const std::vector<std::string> accounts = {"ACC1", "ACC2"};
    const uint64_t legacy = td_cursor_scope("GET /api/td/orders", accounts, "20261009");
    EXPECT_EQ(td_cursor_scope_sorted("GET /api/td/orders", accounts, "20261009", "", false),
              legacy);
    // 合法 dir 但 sort 缺省被忽略：方向不改变默认作用域。
    EXPECT_EQ(td_cursor_scope_sorted("GET /api/td/orders", accounts, "20261009", "", true), legacy);
    // 历史日期口径 token 同样等价。
    const std::string history = td_history_scope_token("20261008");
    EXPECT_EQ(td_cursor_scope_sorted("GET /api/td/trades", accounts, history, "", false),
              td_cursor_scope("GET /api/td/trades", accounts, history));
}

TEST(TdSortScopeTest, SortAndDirectionChangeScopeFingerprint) {
    const std::vector<std::string> accounts = {"ACC1"};
    const uint64_t base =
        td_cursor_scope_sorted("GET /api/td/orders", accounts, "20261009", "", false);
    const uint64_t price_asc =
        td_cursor_scope_sorted("GET /api/td/orders", accounts, "20261009", "price", false);
    const uint64_t price_desc =
        td_cursor_scope_sorted("GET /api/td/orders", accounts, "20261009", "price", true);
    const uint64_t volume_asc =
        td_cursor_scope_sorted("GET /api/td/orders", accounts, "20261009", "volume", false);
    EXPECT_NE(price_asc, base);
    EXPECT_NE(price_desc, base);
    EXPECT_NE(price_asc, price_desc);
    EXPECT_NE(price_asc, volume_asc);
    EXPECT_EQ(price_asc,
              td_cursor_scope_sorted("GET /api/td/orders", accounts, "20261009", "price", false));
    // 端点 / accounts / 日期口径仍参与指纹（排序相同也不互通）。
    EXPECT_NE(price_asc,
              td_cursor_scope_sorted("GET /api/td/trades", accounts, "20261009", "price", false));
    EXPECT_NE(price_asc, td_cursor_scope_sorted("GET /api/td/orders", {"ACC1", "ACC2"}, "20261009",
                                                "price", false));
    EXPECT_NE(price_asc,
              td_cursor_scope_sorted("GET /api/td/orders", accounts, "20261010", "price", false));
}

TEST(TdTimeIntradayTest, SqlExpressionUsesIntradaySecondsAndMinusOne) {
    // 显式时间排序键与默认时间锚不同源：负值按 -1，否则 ((time + 21600) % 86400)。
    // 精确断言生成表达式（子串断言对 CASE 条件 / 取模改坏没有判别力；真实行序另由三端点的
    // SortByTimeUsesIntradaySeconds... 集成用例覆盖）。
    const std::string sql = td_time_intraday_sql("t");
    EXPECT_EQ(sql, "(CASE WHEN t.time < 0 THEN -1 ELSE ((t.time + 21600) % 86400) END)");
    EXPECT_EQ(td_time_intraday_sql("o"),
              "(CASE WHEN o.time < 0 THEN -1 ELSE ((o.time + 21600) % 86400) END)");
    EXPECT_EQ(td_time_intraday_sql("t"), td_time_intraday_sql("t"));
}

TEST(TdSortValueTest, EncodesAndDecodesEachKindRoundTrip) {
    const std::vector<TdSortValue> values = {
        TdSortValue::null_value(),
        TdSortValue::integer_value(0),
        TdSortValue::integer_value(-42),
        TdSortValue::integer_value(std::numeric_limits<int64_t>::min()),
        TdSortValue::integer_value(std::numeric_limits<int64_t>::max()),
        TdSortValue::real_value(0.0),
        TdSortValue::real_value(-0.0),
        TdSortValue::real_value(0.1),
        TdSortValue::real_value(3512.5),
        TdSortValue::real_value(1.0 / 3.0),
        TdSortValue::text_value(""),
        TdSortValue::text_value("ACC1"),
        TdSortValue::text_value("含|分隔符\x1f字节"),
    };
    for (const TdSortValue& value : values) {
        const std::string encoded = td_sort_value_encode(value);
        EXPECT_EQ(encoded.find('|'), std::string::npos) << encoded;
        const std::optional<TdSortValue> decoded = td_sort_value_decode(encoded);
        ASSERT_TRUE(decoded.has_value()) << encoded;
        EXPECT_EQ(decoded->kind, value.kind) << encoded;
        // 位型 / 文本 / 整数精确往返（重编码必须逐字节一致）。
        EXPECT_EQ(td_sort_value_encode(*decoded), encoded) << encoded;
    }
    EXPECT_NE(td_sort_value_encode(TdSortValue::real_value(0.0)),
              td_sort_value_encode(TdSortValue::real_value(-0.0)));
}

TEST(TdSortCoordTest, RoundTripsNullableKeyAndTiesAndRejectsMalformedCoords) {
    const TdSortValue key = TdSortValue::real_value(2.5);
    const std::vector<TdSortValue> ties = {TdSortValue::text_value("ACC1"),
                                           TdSortValue::text_value("K|1")};
    const std::string encoded = td_encode_sort_coord(key, ties);
    const std::optional<TdSortCoord> decoded = td_decode_sort_coord(encoded, /*tie_count=*/2);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->key.kind, TdSortValue::Kind::Real);
    EXPECT_EQ(decoded->key.real, 2.5);
    ASSERT_EQ(decoded->ties.size(), 2U);
    EXPECT_EQ(decoded->ties[0].text, "ACC1");
    EXPECT_EQ(decoded->ties[1].text, "K|1");

    const std::string null_coord =
        td_encode_sort_coord(TdSortValue::null_value(), {TdSortValue::text_value("ACC1")});
    const std::optional<TdSortCoord> decoded_null = td_decode_sort_coord(null_coord, 1);
    ASSERT_TRUE(decoded_null.has_value());
    EXPECT_EQ(decoded_null->key.kind, TdSortValue::Kind::Null);
    ASSERT_EQ(decoded_null->ties.size(), 1U);
    EXPECT_EQ(decoded_null->ties[0].text, "ACC1");

    // 损坏 / 形状不符 / 数值非法的坐标一律拒绝。
    EXPECT_FALSE(td_decode_sort_coord(encoded, 1).has_value());
    EXPECT_FALSE(td_decode_sort_coord(encoded, 3).has_value());
    EXPECT_FALSE(td_decode_sort_coord("v1|x", 0).has_value());
    EXPECT_FALSE(td_decode_sort_coord("s1|", 0).has_value());
    EXPECT_FALSE(td_decode_sort_coord("s1|q", 0).has_value());
    EXPECT_FALSE(td_decode_sort_coord("s1|n|t", 0).has_value());
    EXPECT_FALSE(td_decode_sort_coord("s1|i", 0).has_value());
    EXPECT_FALSE(td_decode_sort_coord("s1|i01", 0).has_value());
    EXPECT_FALSE(td_decode_sort_coord("s1|i+1", 0).has_value());
    EXPECT_FALSE(td_decode_sort_coord("s1|i-0", 0).has_value());
    EXPECT_FALSE(td_decode_sort_coord("s1|i99999999999999999999", 0).has_value());
    EXPECT_FALSE(td_decode_sort_coord("s1|r1234", 0).has_value());
    EXPECT_FALSE(td_decode_sort_coord("s1|rzzzzzzzzzzzzzzzz", 0).has_value());
    EXPECT_FALSE(td_decode_sort_coord("s1|r7ff8000000000000", 0).has_value());  // NaN
    EXPECT_FALSE(td_decode_sort_coord("s1|t4", 0).has_value());
    EXPECT_FALSE(td_decode_sort_coord("s1|tzz", 0).has_value());
}

}  // namespace
}  // namespace dztrader::webui
