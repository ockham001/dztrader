/**
 * @file data_browser_query_test.cpp
 * @brief 数据浏览器行查询（契约 rest §2.11.1 / §2.11.3）：offset/limit 参数校验、
 *        count + 分页、默认业务键升序、类型映射、降级、深翻页护栏与单查询超时。
 *
 * 库一律用**真 schema** 建库（`td_market_db_fixture.h` 的 `ensure_market_db`，不手抄 DDL）；
 * 行数据用夹具写入。深翻页护栏与 5 s 超时用可注入阈值触发（生产量级今天永不触发）。
 */

#include "data_browser_query.h"
#include "td_market_db_fixture.h"
#include "td_read_db.h"
#include "test_temp_dir.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dztrader::webui {
namespace {

/// 直接执行一条 SQL（测试侧造/改库形态用；建库门面仍是 fixture 的 `ensure_market_db`）。
/// @return 空串 = 成功；否则为可直接放进断言消息的错误描述
std::string exec_sql(const std::string& db_path, const std::string& sql) {
    sqlite3* db = nullptr;
    if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) {
        const std::string error = db != nullptr ? sqlite3_errmsg(db) : "open failed";
        if (db != nullptr) {
            sqlite3_close(db);
        }
        return error;
    }
    char* message = nullptr;
    const int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &message);
    std::string error;
    if (rc != SQLITE_OK) {
        error = message != nullptr ? message : "sql failed";
    }
    sqlite3_free(message);
    sqlite3_close(db);
    return error;
}

/// 持有一个写连接上的 `EXCLUSIVE` 事务（rollback journal 模式下读者会被拒）：
/// 用来覆盖降级的 `busy` 原因码（生产里其余写者持锁时读连接 200 ms 等不到锁）。
class HeldExclusiveLock {
public:
    HeldExclusiveLock() = default;
    ~HeldExclusiveLock() { release(); }
    HeldExclusiveLock(const HeldExclusiveLock&) = delete;
    HeldExclusiveLock& operator=(const HeldExclusiveLock&) = delete;

    /// @return 空串 = 成功；否则为可直接放进断言消息的错误描述
    std::string acquire(const std::string& db_path) {
        if (sqlite3_open(db_path.c_str(), &db_) != SQLITE_OK) {
            const std::string error = db_ != nullptr ? sqlite3_errmsg(db_) : "open failed";
            release();
            return error;
        }
        sqlite3_busy_timeout(db_, 2000);
        // WAL 下读者不被写锁阻塞：切成 rollback journal 才能让读者等锁。
        std::string error = exec_locked("PRAGMA journal_mode=DELETE");
        if (error.empty()) {
            error = exec_locked("BEGIN EXCLUSIVE");
        }
        if (!error.empty()) {
            release();
        }
        return error;
    }

    void release() {
        if (db_ != nullptr) {
            (void)exec_locked("ROLLBACK");
            sqlite3_close(db_);
            db_ = nullptr;
        }
    }

private:
    std::string exec_locked(const std::string& sql) {
        char* message = nullptr;
        const int rc = sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &message);
        std::string error;
        if (rc != SQLITE_OK) {
            error = message != nullptr ? message : "sql failed";
        }
        sqlite3_free(message);
        return error;
    }

    sqlite3* db_ = nullptr;
};

class DataBrowserQueryTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::string market_db_path_;

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_data_browser_query_test");
        std::filesystem::create_directories(dir_);
        market_db_path_ = (dir_ / "market.db").string();
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    /// 建行情库（master 建库门面：WAL / user_version / 四张表 + 小节种子）。
    void create_db() {
        const std::string error = dztrader::test::create_market_db(market_db_path_);
        ASSERT_TRUE(error.empty()) << error;
    }

    void insert_instrument(const std::string& instrument_id,
                           const std::string& exchange_id = "SHFE",
                           double contract_size = 10.5,
                           double price_tick = 1.0) {
        dztrader::test::MarketInstrumentSeed seed;
        seed.instrument_id = instrument_id;
        seed.exchange_id = exchange_id;
        seed.contract_size = contract_size;
        seed.price_tick = price_tick;
        const std::string error = dztrader::test::insert_market_instrument(market_db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    [[nodiscard]] DataBrowserQuery make_query() const {
        return DataBrowserQuery([this]() { return market_db_path_; }, kTdReadBusyTimeoutMs);
    }

    [[nodiscard]] DataBrowserQuery make_query(DataBrowserQueryLimits limits) const {
        return DataBrowserQuery([this]() { return market_db_path_; }, kTdReadBusyTimeoutMs, limits);
    }

    /// 用 map 模拟 query string 调用参数解析（缺省 key → 空串，与 drogon getParameter 同）。
    static std::optional<DataBrowserQueryParams> parse_params(
        const std::map<std::string, std::string>& params) {
        return DataBrowserQuery::parse([&params](std::string_view key) {
            const auto it = params.find(std::string(key));
            return it == params.end() ? std::string{} : it->second;
        });
    }

    /// 契约 rest §2.11.3 的降级体：只有 available / reason 两个键。
    static void expect_degraded(const DataBrowserQueryResult& result, const std::string& reason) {
        ASSERT_EQ(result.status, DataBrowserQueryStatus::Ok);
        ASSERT_TRUE(result.body.is_object());
        EXPECT_FALSE(result.body.value("available", true));
        EXPECT_EQ(result.body.value("reason", ""), reason);
        EXPECT_EQ(result.body.size(), 2U) << result.body.dump();
        EXPECT_FALSE(result.body.contains("total"));
        EXPECT_FALSE(result.body.contains("items"));
    }

    /// 契约 rest §2.11.3 的正常体：只有 available / total / items 三个键。
    static void expect_available(const DataBrowserQueryResult& result) {
        ASSERT_EQ(result.status, DataBrowserQueryStatus::Ok);
        ASSERT_TRUE(result.body.is_object());
        EXPECT_TRUE(result.body.value("available", false));
        EXPECT_EQ(result.body.size(), 3U) << result.body.dump();
        EXPECT_TRUE(result.body.contains("total"));
        EXPECT_TRUE(result.body["items"].is_array());
    }
};

// ===== 参数解析（契约 rest §2.11.3：offset 默认 0、limit 默认 200 / 1..1000） =====

TEST_F(DataBrowserQueryTest, ParseUsesContractDefaults) {
    const auto params = parse_params({});
    ASSERT_TRUE(params.has_value());
    EXPECT_EQ(params->offset, 0);
    EXPECT_EQ(params->limit, 200);
}

TEST_F(DataBrowserQueryTest, ParseReadsExplicitOffsetAndLimit) {
    const auto params = parse_params({{"offset", "123"}, {"limit", "7"}});
    ASSERT_TRUE(params.has_value());
    EXPECT_EQ(params->offset, 123);
    EXPECT_EQ(params->limit, 7);
}

TEST_F(DataBrowserQueryTest, ParseAcceptsLimitBounds) {
    for (const char* limit : {"1", "1000"}) {
        const auto params = parse_params({{"limit", limit}});
        ASSERT_TRUE(params.has_value()) << limit;
        EXPECT_EQ(params->limit, std::stoi(limit)) << limit;
    }
}

TEST_F(DataBrowserQueryTest, ParseRejectsInvalidOffsetAndLimit) {
    const std::vector<std::pair<std::string, std::string>> bad_cases = {
        {"limit", "0"},    {"limit", "1001"},        {"limit", "-1"},  {"limit", "abc"},
        {"limit", "1.5"},  {"limit", "2147483648"},  {"offset", "-1"}, {"offset", "abc"},
        {"offset", "1.5"}, {"offset", "2147483648"},
    };
    for (const auto& [key, value] : bad_cases) {
        const auto params = parse_params({{key, value}});
        EXPECT_FALSE(params.has_value()) << key << "=" << value;
    }
}

TEST_F(DataBrowserQueryTest, ParseRejectsUnsupportedSortParameters) {
    // 本票只支持 offset/limit（issue #698）：sort/dir/filters 属 #699，出现即 400，
    // 静默忽略会让调用方误判「排序/过滤已生效」（契约 rest §2.11.3）。
    const std::vector<std::pair<std::string, std::string>> unsupported = {
        {"sort", "instrument_id"},
        {"dir", "desc"},
        {"filters", "[]"},
    };
    for (const auto& [key, value] : unsupported) {
        const auto params = parse_params({{key, value}});
        EXPECT_FALSE(params.has_value()) << key;
    }
}

// ===== 表名与降级（契约 rest §2.11.2 / §2.11.3） =====

TEST_F(DataBrowserQueryTest, UnknownTableIsInvalidTable) {
    create_db();
    const DataBrowserQueryResult result = make_query().execute("trade_orders", {});
    EXPECT_EQ(result.status, DataBrowserQueryStatus::InvalidTable);
    EXPECT_EQ(result.body.value("error", ""), "invalid table");
    EXPECT_EQ(result.body.value("code", ""), "invalid_table");
}

TEST_F(DataBrowserQueryTest, MissingDatabaseDegradesWithNotFound) {
    // 不建库：库文件不存在 → 200 降级，不是 5xx、不是空 items 冒充 0 行。
    const DataBrowserQueryResult result = make_query().execute("instruments", {});
    expect_degraded(result, kTdMarketReasonNotFound);
}

TEST_F(DataBrowserQueryTest, SchemaMismatchDegradesWithReason) {
    create_db();
    ASSERT_TRUE(exec_sql(market_db_path_, "PRAGMA user_version = 99").empty());
    const DataBrowserQueryResult result = make_query().execute("instruments", {});
    expect_degraded(result, kTdMarketReasonSchemaMismatch);
}

TEST_F(DataBrowserQueryTest, NonSqliteFileDegradesWithOpenFailed) {
    std::ofstream(market_db_path_, std::ios::binary) << "this is not a sqlite database";
    const DataBrowserQueryResult result = make_query().execute("instruments", {});
    expect_degraded(result, kTdMarketReasonOpenFailed);
}

TEST_F(DataBrowserQueryTest, BusyDatabaseDegradesWithBusy) {
    create_db();
    HeldExclusiveLock lock;
    const std::string error = lock.acquire(market_db_path_);
    ASSERT_TRUE(error.empty()) << error;
    const DataBrowserQueryResult result = make_query().execute("instruments", {});
    lock.release();
    expect_degraded(result, kTdMarketReasonBusy);
}

// ===== count + 分页（契约 rest §2.11.3） =====

TEST_F(DataBrowserQueryTest, ReturnsTotalAndRequestedPage) {
    create_db();
    insert_instrument("inst0003");
    insert_instrument("inst0001");
    insert_instrument("inst0002");

    const DataBrowserQueryResult result =
        make_query().execute("instruments", {.offset = 0, .limit = 2});
    expect_available(result);
    EXPECT_EQ(result.body["total"].get<std::int64_t>(), 3);
    ASSERT_EQ(result.body["items"].size(), 2U);
    // 默认排序 = 业务键（instrument_id）升序。
    EXPECT_EQ(result.body["items"][0]["instrument_id"], "inst0001");
    EXPECT_EQ(result.body["items"][1]["instrument_id"], "inst0002");
    // items 键 = 列名（含平台内部列 gateway），不是筛选后的策略可见列。
    EXPECT_EQ(result.body["items"][0].size(), 15U);
    EXPECT_TRUE(result.body["items"][0].contains("gateway"));
}

TEST_F(DataBrowserQueryTest, DefaultLimitIsTwoHundred) {
    // 小节表由建库门面播种（段表 343 行 > 默认页 200），无需手工插行。
    create_db();
    const DataBrowserQueryResult result = make_query().execute("trading_session_segments", {});
    expect_available(result);
    const std::int64_t total = result.body["total"].get<std::int64_t>();
    ASSERT_GT(total, 200);
    EXPECT_EQ(result.body["items"].size(), 200U);
}

TEST_F(DataBrowserQueryTest, LimitBoundsAreHonored) {
    create_db();
    insert_instrument("inst0001");
    insert_instrument("inst0002");
    insert_instrument("inst0003");

    const DataBrowserQueryResult one =
        make_query().execute("instruments", {.offset = 0, .limit = 1});
    expect_available(one);
    EXPECT_EQ(one.body["items"].size(), 1U);

    const DataBrowserQueryResult max =
        make_query().execute("instruments", {.offset = 0, .limit = kDataBrowserMaxLimit});
    expect_available(max);
    EXPECT_EQ(max.body["items"].size(), 3U);
    EXPECT_EQ(max.body["total"].get<std::int64_t>(), 3);
}

TEST_F(DataBrowserQueryTest, OffsetBeyondTotalReturnsEmptyItemsWithTotal) {
    create_db();
    insert_instrument("inst0001");
    insert_instrument("inst0002");
    insert_instrument("inst0003");

    const DataBrowserQueryResult result =
        make_query().execute("instruments", {.offset = 10, .limit = 2});
    expect_available(result);
    EXPECT_EQ(result.body["total"].get<std::int64_t>(), 3);
    EXPECT_TRUE(result.body["items"].empty());
}

TEST_F(DataBrowserQueryTest, DefaultOrderFollowsCompositeBusinessKey) {
    // 小节段表业务键 = (key, seq)：同一 key 的多行必须按 seq 升序（声明序升序）。
    create_db();
    const DataBrowserQueryResult result =
        make_query().execute("trading_session_segments", {.offset = 0, .limit = 50});
    expect_available(result);
    const nlohmann::json& items = result.body["items"];
    ASSERT_GE(items.size(), 3U);
    bool saw_same_key = false;
    for (std::size_t i = 1; i < items.size(); ++i) {
        const std::string previous_key = items[i - 1]["key"].get<std::string>();
        const std::string current_key = items[i]["key"].get<std::string>();
        EXPECT_LE(previous_key, current_key) << "row " << i;
        if (previous_key == current_key) {
            saw_same_key = true;
            EXPECT_LT(items[i - 1]["seq"].get<std::int64_t>(), items[i]["seq"].get<std::int64_t>())
                << "row " << i;
        }
    }
    EXPECT_TRUE(saw_same_key);
}

TEST_F(DataBrowserQueryTest, PaginationIsStableAcrossPages) {
    create_db();
    for (const char* id : {"inst0005", "inst0002", "inst0004", "inst0001", "inst0003"}) {
        insert_instrument(id);
    }
    const auto page = [this](int offset, int limit) {
        const DataBrowserQueryResult result =
            make_query().execute("instruments", {.offset = offset, .limit = limit});
        EXPECT_EQ(result.status, DataBrowserQueryStatus::Ok);
        std::vector<std::string> ids;
        for (const auto& item : result.body["items"]) {
            ids.push_back(item["instrument_id"].get<std::string>());
        }
        return ids;
    };

    const std::vector<std::string> first = page(0, 2);
    const std::vector<std::string> second = page(2, 2);
    const std::vector<std::string> third = page(4, 1);
    const std::vector<std::string> all = page(0, 5);
    std::vector<std::string> concatenated;
    concatenated.insert(concatenated.end(), first.begin(), first.end());
    concatenated.insert(concatenated.end(), second.begin(), second.end());
    concatenated.insert(concatenated.end(), third.begin(), third.end());
    // 契约 rest §2.11.3：分页无重复、无遗漏（业务键升序即全序）。
    EXPECT_EQ(concatenated, all);
    const std::vector<std::string> expected = {"inst0001", "inst0002", "inst0003", "inst0004",
                                               "inst0005"};
    EXPECT_EQ(all, expected);
}

// ===== 值映射（契约 rest §2.11.3：text → string、integer → JSON integer、real → number、NULL →
// null） =====

TEST_F(DataBrowserQueryTest, MapsColumnTypesToJsonValueShapes) {
    create_db();
    insert_instrument("inst0001", "SHFE", /*contract_size=*/10.5, /*price_tick=*/0.5);

    const DataBrowserQueryResult instruments =
        make_query().execute("instruments", {.offset = 0, .limit = 1});
    expect_available(instruments);
    ASSERT_EQ(instruments.body["items"].size(), 1U);
    const nlohmann::json& row = instruments.body["items"][0];
    EXPECT_TRUE(row["instrument_id"].is_string());
    EXPECT_TRUE(row["contract_size"].is_number_float());
    EXPECT_DOUBLE_EQ(row["contract_size"].get<double>(), 10.5);
    EXPECT_TRUE(row["gateway"].is_string());
    // 可选列为 NULL（夹具未写 contract_size 之外的元数据）→ JSON null。
    EXPECT_TRUE(row["option_type"].is_null());
    EXPECT_TRUE(row["option_strike"].is_null());

    const DataBrowserQueryResult segments =
        make_query().execute("trading_session_segments", {.offset = 0, .limit = 1});
    expect_available(segments);
    ASSERT_EQ(segments.body["items"].size(), 1U);
    EXPECT_TRUE(segments.body["items"][0]["begin_sec"].is_number_integer());
    EXPECT_TRUE(segments.body["items"][0]["key"].is_string());
}

// ===== 深翻页护栏（契约 rest §2.11.1） =====

TEST_F(DataBrowserQueryTest, DeepOffsetIsRejectedWhenGuardTrips) {
    create_db();
    for (const char* id : {"inst0001", "inst0002", "inst0003", "inst0004"}) {
        insert_instrument(id);
    }
    // 生产阈值（total > 100,000 且 100,000 ≤ offset < total）今天永不触发：注入小阈值覆盖。
    const DataBrowserQuery query = make_query(
        {.deep_offset_row_count = 3, .deep_offset_min_offset = 1, .query_timeout_ms = 5000});
    const DataBrowserQueryResult result = query.execute("instruments", {.offset = 1, .limit = 2});
    EXPECT_EQ(result.status, DataBrowserQueryStatus::DeepOffsetForbidden);
    EXPECT_EQ(result.body.value("error", ""), "deep offset rejected, add filters first");
    EXPECT_EQ(result.body.value("code", ""), "deep_offset_forbidden");
}

TEST_F(DataBrowserQueryTest, DeepOffsetGuardDoesNotApplyAtOrBeyondTotal) {
    create_db();
    for (const char* id : {"inst0001", "inst0002", "inst0003", "inst0004"}) {
        insert_instrument(id);
    }
    const DataBrowserQuery query =
        make_query({.deep_offset_row_count = 3, .deep_offset_min_offset = 1});
    // offset >= total（契约 §2.11.1）：直接返回空 items，不触发护栏。
    const DataBrowserQueryResult beyond = query.execute("instruments", {.offset = 4, .limit = 2});
    expect_available(beyond);
    EXPECT_TRUE(beyond.body["items"].empty());
    // total 未超过阈值 → 不触发（判据是 total > 阈值，不是 ≥）。
    const DataBrowserQuery at_threshold =
        make_query({.deep_offset_row_count = 4, .deep_offset_min_offset = 1});
    const DataBrowserQueryResult allowed =
        at_threshold.execute("instruments", {.offset = 1, .limit = 2});
    expect_available(allowed);
    EXPECT_EQ(allowed.body["items"].size(), 2U);
}

// ===== 查询执行失败 / 超时（契约 rest §2.11.3） =====

TEST_F(DataBrowserQueryTest, MissingTableIsQueryFailedNotDegraded) {
    create_db();
    // 注册表内表在库里缺失：查询执行失败是**真错误**（500），不是降级体。
    ASSERT_TRUE(exec_sql(market_db_path_, "DROP TABLE instruments").empty());
    const DataBrowserQueryResult result = make_query().execute("instruments", {});
    EXPECT_EQ(result.status, DataBrowserQueryStatus::QueryFailed);
    EXPECT_EQ(result.body.value("error", ""), "query failed");
    EXPECT_FALSE(result.body.contains("available"));
    EXPECT_FALSE(result.body.contains("code"));
}

TEST_F(DataBrowserQueryTest, QueryTimeoutIsReportedAsTimeout) {
    create_db();
    insert_instrument("inst0001");
    // 5 s 中止用 sqlite3_progress_handler 实现：注入 0 ms + 每指令回调，确定触发。
    const DataBrowserQuery query = make_query({.query_timeout_ms = 0, .progress_handler_ops = 1});
    const DataBrowserQueryResult result = query.execute("instruments", {});
    EXPECT_EQ(result.status, DataBrowserQueryStatus::QueryTimeout);
    EXPECT_EQ(result.body.value("error", ""), "query timeout, add filters first");
    EXPECT_EQ(result.body.value("code", ""), "query_timeout");
}

}  // namespace
}  // namespace dztrader::webui
