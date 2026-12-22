/**
 * @file data_browser_query_test.cpp
 * @brief 数据浏览器行查询（契约 rest §2.11.1 / §2.11.3）：offset/limit/sort/dir/filters
 *        参数校验、文本与数值运算符过滤（LIKE 字面量转义 / 数值比较 / between）、
 *        日期列 ge / le / between（date 文本序、datetime UTC 日界、按被筛列排除 NA 哨兵）、
 *        多列 AND、排序与业务键 tie-break、total 与 items 同源、count + 分页、类型映射、
 *        降级、深翻页护栏与单查询超时。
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
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dztrader::webui {
namespace {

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

    /// 契约 rest §2.11.3 的 400 `{"error":"bad request"}`（无 code）。
    static void expect_bad_request(const DataBrowserQueryResult& result) {
        EXPECT_EQ(result.status, DataBrowserQueryStatus::BadRequest);
        ASSERT_TRUE(result.body.is_object());
        EXPECT_EQ(result.body.value("error", ""), "bad request");
        EXPECT_FALSE(result.body.contains("code"));
        EXPECT_EQ(result.body.size(), 1U) << result.body.dump();
    }

    /// 用生产同一条 parse 校验构造参数（合法用例专用；非法用例直接断 parse）。
    static DataBrowserQueryParams parsed(const std::map<std::string, std::string>& raw) {
        const auto params = parse_params(raw);
        EXPECT_TRUE(params.has_value()) << nlohmann::json(raw).dump();
        return params.value_or(DataBrowserQueryParams{});
    }

    /// 只给 filters 的合法参数（JSON 文本按契约「URL 解码后」形态给出）。
    static DataBrowserQueryParams parsed_filters(const std::string& filters_json) {
        return parsed({{"filters", filters_json}});
    }

    /// items 里的合约 id 序列（按返回顺序）。
    static std::vector<std::string> item_ids(const DataBrowserQueryResult& result) {
        std::vector<std::string> ids;
        for (const auto& item : result.body["items"]) {
            ids.push_back(item["instrument_id"].get<std::string>());
        }
        return ids;
    }

    /// 文本过滤夹具：ASCII 大小写、`%` / `_` / `\` 字面量与可空文本列（NULL 三值逻辑）。
    void seed_text_fixture() {
        create_db();
        insert_instrument("INST0001");
        insert_instrument("inst%01");
        insert_instrument("inst_01");
        insert_instrument("inst\\01");
        insert_instrument("inst0002", "CFFEX");
        // 可空文本列：只有两行有值，其余 NULL（is_null / ne 三值逻辑用）。
        ASSERT_TRUE(dztrader::test::exec_sql(market_db_path_,
                                             "UPDATE instruments SET instrument_name = 'alpha'"
                                             " WHERE instrument_id = 'INST0001'")
                        .empty());
        ASSERT_TRUE(dztrader::test::exec_sql(market_db_path_,
                                             "UPDATE instruments SET instrument_name = 'beta'"
                                             " WHERE instrument_id = 'inst0002'")
                        .empty());
    }

    /// 数值过滤 / 排序夹具：contract_size = 1.0 / 2.0 / 2.0 / 3.0（含同值行以验 tie-break）。
    void seed_numeric_fixture() {
        create_db();
        insert_instrument("inst0001", "SHFE", /*contract_size=*/1.0);
        insert_instrument("inst0002", "CFFEX", /*contract_size=*/2.0);
        insert_instrument("inst0003", "SHFE", /*contract_size=*/2.0);
        insert_instrument("inst0004", "SHFE", /*contract_size=*/3.0);
    }

    /// 造一行合约并写入指定日期列（覆盖夹具默认哨兵 / 建库当前时间）。
    void insert_instrument_with_dates(const std::string& instrument_id,
                                      const std::string& list_date,
                                      const std::string& last_trade_date,
                                      const std::string& updated_at = "2026-01-01T00:00:00Z") {
        insert_instrument(instrument_id);
        const std::string sql = "UPDATE instruments SET list_date = '" + list_date +
                                "', last_trade_date = '" + last_trade_date + "', updated_at = '" +
                                updated_at + "' WHERE instrument_id = '" + instrument_id + "'";
        const std::string error = dztrader::test::exec_sql(market_db_path_, sql);
        ASSERT_TRUE(error.empty()) << error;
    }

    /// 日期过滤夹具（list_date / last_trade_date）：
    /// did0001 (2026-01-01 / 2026-01-15)
    /// did0002 (2026-02-01 / 2026-02-15)
    /// did0003 (2026-03-01 / 2026-03-15)
    /// did0004 (1900-01-01 / 9999-12-31) 双哨兵
    /// did0005 (2026-02-01 / 9999-12-31) 只有 last_trade_date 是哨兵
    /// did0006 (1900-01-01 / 2026-02-15) 只有 list_date 是哨兵
    void seed_date_fixture() {
        create_db();
        insert_instrument_with_dates("did0001", "2026-01-01", "2026-01-15");
        insert_instrument_with_dates("did0002", "2026-02-01", "2026-02-15");
        insert_instrument_with_dates("did0003", "2026-03-01", "2026-03-15");
        insert_instrument_with_dates("did0004", "1900-01-01", "9999-12-31");
        insert_instrument_with_dates("did0005", "2026-02-01", "9999-12-31");
        insert_instrument_with_dates("did0006", "1900-01-01", "2026-02-15");
    }

    /// 往小节主表插入一行（指定 created_at / updated_at；该表无共享插入夹具）。
    void insert_trading_session_with_times(const std::string& key,
                                           const std::string& created_at,
                                           const std::string& updated_at) {
        const std::string sql =
            "INSERT INTO trading_sessions (key, key_type, exchange_id, created_at, updated_at)"
            " VALUES ('" +
            key + "', 'product', 'SHFE', '" + created_at + "', '" + updated_at + "')";
        const std::string error = dztrader::test::exec_sql(market_db_path_, sql);
        ASSERT_TRUE(error.empty()) << error;
    }

    /// 往小节段表写一行（整型列过滤用；该表无共享插入夹具）。
    void insert_segment(const std::string& key, int seq, int begin_sec, int end_sec) {
        const std::string sql =
            "INSERT INTO trading_session_segments (key, seq, begin_sec, end_sec)"
            " VALUES ('" +
            key + "', " + std::to_string(seq) + ", " + std::to_string(begin_sec) + ", " +
            std::to_string(end_sec) + ")";
        const std::string error = dztrader::test::exec_sql(market_db_path_, sql);
        ASSERT_TRUE(error.empty()) << error;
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

// ===== sort / dir / filters 参数解析（契约 rest §2.11.3） =====

TEST_F(DataBrowserQueryTest, ParseAcceptsSortDirAndFilters) {
    const auto params =
        parse_params({{"sort", "instrument_id"},
                      {"dir", "desc"},
                      {"filters", R"([{"column":"instrument_id","op":"contains","value":"rb"}])"}});
    ASSERT_TRUE(params.has_value());
    EXPECT_EQ(params->sort, "instrument_id");
    EXPECT_TRUE(params->sort_descending);
    ASSERT_EQ(params->filters.size(), 1U);
    EXPECT_EQ(params->filters[0].column, "instrument_id");
    EXPECT_EQ(params->filters[0].op, DataBrowserFilterOp::Contains);
    EXPECT_EQ(params->filters[0].value, "rb");
}

TEST_F(DataBrowserQueryTest, ParseDefaultsSortDirAndFilters) {
    const auto params = parse_params({});
    ASSERT_TRUE(params.has_value());
    EXPECT_TRUE(params->sort.empty());
    EXPECT_FALSE(params->sort_descending);
    EXPECT_TRUE(params->filters.empty());
}

TEST_F(DataBrowserQueryTest, ParseTreatsEmptyFiltersAndDirAsAbsent) {
    // `filters=` / `sort=` / `dir=` 与「缺省」同义（drogon getParameter 对两者都返回空串）。
    for (const char* key : {"filters", "sort", "dir"}) {
        const auto params = parse_params({{key, ""}});
        EXPECT_TRUE(params.has_value()) << key;
    }
    // `filters=[]` 合法且 = 无过滤（契约 rest §2.11.3；#698 的「出现即 400」已撤销）。
    const auto empty_filters = parse_params({{"filters", "[]"}});
    ASSERT_TRUE(empty_filters.has_value());
    EXPECT_TRUE(empty_filters->filters.empty());
    // dir 无 sort 时接受但忽略（契约：仅在给出 sort 时生效）。
    const auto dir_only = parse_params({{"dir", "desc"}});
    ASSERT_TRUE(dir_only.has_value());
    EXPECT_TRUE(dir_only->sort.empty());
    EXPECT_TRUE(dir_only->sort_descending);
}

TEST_F(DataBrowserQueryTest, ParseMapsAllKnownOperators) {
    // 运算符全集（文本 6 + 数值 7，eq/ne 共用）：语法层只认 token，类型裁剪在 execute。
    const std::vector<std::pair<std::string, DataBrowserFilterOp>> known = {
        {"contains", DataBrowserFilterOp::Contains},
        {"eq", DataBrowserFilterOp::Eq},
        {"ne", DataBrowserFilterOp::Ne},
        {"begins", DataBrowserFilterOp::Begins},
        {"ends", DataBrowserFilterOp::Ends},
        {"is_null", DataBrowserFilterOp::IsNull},
        {"gt", DataBrowserFilterOp::Gt},
        {"ge", DataBrowserFilterOp::Ge},
        {"lt", DataBrowserFilterOp::Lt},
        {"le", DataBrowserFilterOp::Le},
        {"between", DataBrowserFilterOp::Between},
    };
    for (const auto& [token, op] : known) {
        const std::string filters_json =
            "[{\"column\":\"c\",\"op\":\"" + token + "\",\"value\":1}]";
        const auto params = parse_params({{"filters", filters_json}});
        ASSERT_TRUE(params.has_value()) << token;
        ASSERT_EQ(params->filters.size(), 1U) << token;
        EXPECT_EQ(params->filters[0].op, op) << token;
    }
}

TEST_F(DataBrowserQueryTest, ParseRejectsInvalidDir) {
    for (const char* dir : {"up", "descending", "1"}) {
        EXPECT_FALSE(parse_params({{"dir", dir}}).has_value()) << dir;
        // 给出合法 sort 时 dir 照样校验（非法 dir 仍是 400）。
        EXPECT_FALSE(parse_params({{"sort", "instrument_id"}, {"dir", dir}}).has_value()) << dir;
    }
}

TEST_F(DataBrowserQueryTest, ParseRejectsInvalidFilterSyntax) {
    const std::vector<std::string> bad_filters = {
        "not json",                                  // 非法 JSON
        R"({"column":"a","op":"eq","value":"x"})",   // 非数组
        R"([1])",                                    // 元素非对象
        R"([null])",                                 // 元素非对象
        R"([{"op":"eq","value":"x"}])",              // 缺 column
        R"([{"column":"","op":"eq","value":"x"}])",  // column 空串
        R"([{"column":1,"op":"eq","value":"x"}])",   // column 非字符串
        R"([{"column":"a"}])",                       // 缺 op
        R"([{"column":"a","op":""}])",               // op 空串
        R"([{"column":"a","op":"lte","value":1}])",  // 未知 op
        R"([{"column":"a","op":1,"value":1}])",      // op 非字符串
        R"([{"column":"a","op":"eq","value":"x"},)"
        R"({"column":"a","op":"ne","value":"y"}])",  // 同一列重复
    };
    for (const auto& filters : bad_filters) {
        EXPECT_FALSE(parse_params({{"filters", filters}}).has_value()) << filters;
    }
}

TEST_F(DataBrowserQueryTest, ParseAcceptsMissingValueForSemanticLayer) {
    // value 缺失 / 类型是 schema 语义问题（execute 判 400），语法层放行。
    EXPECT_TRUE(parse_params({{"filters", R"([{"column":"a","op":"eq"}])"}}).has_value());
    EXPECT_TRUE(parse_params({{"filters", R"([{"column":"a","op":"is_null"}])"}}).has_value());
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
    ASSERT_TRUE(dztrader::test::exec_sql(market_db_path_, "PRAGMA user_version = 99").empty());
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
    ASSERT_TRUE(dztrader::test::exec_sql(market_db_path_, "DROP TABLE instruments").empty());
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

// ===== 文本过滤（契约 rest §2.11.3：6 运算符 / LIKE 语义 / `%` `_` `\` 字面量 / NULL 三值逻辑）
// =====

TEST_F(DataBrowserQueryTest, TextEqUsesLikeSemanticsWithLiteralWildcards) {
    seed_text_fixture();
    const DataBrowserQuery query = make_query();
    // eq 走 LIKE 语义：ASCII 大小写不敏感。
    const DataBrowserQueryResult insensitive = query.execute(
        "instruments",
        parsed_filters(R"([{"column":"instrument_id","op":"eq","value":"inst0001"}])"));
    expect_available(insensitive);
    EXPECT_EQ(item_ids(insensitive), (std::vector<std::string>{"INST0001"}));
    // 值里的 `%` / `_` 按字面量（后端转义，不做通配解释）。
    const DataBrowserQueryResult percent = query.execute(
        "instruments",
        parsed_filters(R"([{"column":"instrument_id","op":"eq","value":"inst%01"}])"));
    EXPECT_EQ(item_ids(percent), (std::vector<std::string>{"inst%01"}));
    const DataBrowserQueryResult underscore = query.execute(
        "instruments",
        parsed_filters(R"([{"column":"instrument_id","op":"eq","value":"inst_01"}])"));
    EXPECT_EQ(item_ids(underscore), (std::vector<std::string>{"inst_01"}));
}

TEST_F(DataBrowserQueryTest, TextNeDoesNotMatchNullRows) {
    seed_text_fixture();
    // instrument_name 只有 alpha / beta，其余 NULL：ne alpha 只命中 beta（NULL 行不参与三值逻辑）。
    const DataBrowserQueryResult result = make_query().execute(
        "instruments",
        parsed_filters(R"([{"column":"instrument_name","op":"ne","value":"alpha"}])"));
    expect_available(result);
    EXPECT_EQ(result.body["total"].get<std::int64_t>(), 1);
    EXPECT_EQ(item_ids(result), (std::vector<std::string>{"inst0002"}));
}

TEST_F(DataBrowserQueryTest, TextContainsTreatsWildcardsLiterally) {
    seed_text_fixture();
    const DataBrowserQuery query = make_query();
    // 大小写不敏感：INST 命中全部 5 行。
    const DataBrowserQueryResult insensitive = query.execute(
        "instruments",
        parsed_filters(R"([{"column":"instrument_id","op":"contains","value":"INST"}])"));
    expect_available(insensitive);
    EXPECT_EQ(insensitive.body["total"].get<std::int64_t>(), 5);
    // `_` 字面量：只命中 inst_01。
    const DataBrowserQueryResult underscore = query.execute(
        "instruments",
        parsed_filters(R"([{"column":"instrument_id","op":"contains","value":"_"}])"));
    EXPECT_EQ(item_ids(underscore), (std::vector<std::string>{"inst_01"}));
    // `\` 字面量：只命中 inst\01。
    const DataBrowserQueryResult backslash = query.execute(
        "instruments",
        parsed_filters(R"([{"column":"instrument_id","op":"contains","value":"\\"}])"));
    EXPECT_EQ(item_ids(backslash), (std::vector<std::string>{"inst\\01"}));
}

TEST_F(DataBrowserQueryTest, TextBeginsAndEndsUseLikeSemantics) {
    seed_text_fixture();
    const DataBrowserQuery query = make_query();
    // begins 大小写不敏感（值写成大写也命中存储的小写 id）。
    const DataBrowserQueryResult begins = query.execute(
        "instruments",
        parsed_filters(R"([{"column":"instrument_id","op":"begins","value":"INST0002"}])"));
    EXPECT_EQ(item_ids(begins), (std::vector<std::string>{"inst0002"}));
    const DataBrowserQueryResult ends = query.execute(
        "instruments", parsed_filters(R"([{"column":"instrument_id","op":"ends","value":"02"}])"));
    EXPECT_EQ(item_ids(ends), (std::vector<std::string>{"inst0002"}));
}

TEST_F(DataBrowserQueryTest, TextIsNullMatchesNullRowsOnly) {
    seed_text_fixture();
    const DataBrowserQueryResult result = make_query().execute(
        "instruments", parsed_filters(R"([{"column":"instrument_name","op":"is_null"}])"));
    expect_available(result);
    ASSERT_EQ(result.body["total"].get<std::int64_t>(), 3);
    std::set<std::string> ids;
    for (const auto& item : result.body["items"]) {
        EXPECT_TRUE(item["instrument_name"].is_null());
        ids.insert(item["instrument_id"].get<std::string>());
    }
    EXPECT_EQ(ids, (std::set<std::string>{"inst%01", "inst_01", "inst\\01"}));
}

// ===== 数值过滤（契约 rest §2.11.3：7 运算符 / between 闭区间 / NULL 不匹配） =====

TEST_F(DataBrowserQueryTest, NumericComparisonOperators) {
    seed_numeric_fixture();
    const DataBrowserQuery query = make_query();
    const auto ids = [&query](const std::string& filters_json) {
        const DataBrowserQueryResult result =
            query.execute("instruments", parsed_filters(filters_json));
        EXPECT_EQ(result.status, DataBrowserQueryStatus::Ok) << filters_json;
        return item_ids(result);
    };
    // eq / ne（JSON integer number 也可绑定到 real 列）。
    EXPECT_EQ(ids(R"([{"column":"contract_size","op":"eq","value":2}])"),
              (std::vector<std::string>{"inst0002", "inst0003"}));
    EXPECT_EQ(ids(R"([{"column":"contract_size","op":"ne","value":2}])"),
              (std::vector<std::string>{"inst0001", "inst0004"}));
    // gt / ge / lt / le。
    EXPECT_EQ(ids(R"([{"column":"contract_size","op":"gt","value":2}])"),
              (std::vector<std::string>{"inst0004"}));
    EXPECT_EQ(ids(R"([{"column":"contract_size","op":"ge","value":2}])"),
              (std::vector<std::string>{"inst0002", "inst0003", "inst0004"}));
    EXPECT_EQ(ids(R"([{"column":"contract_size","op":"lt","value":2}])"),
              (std::vector<std::string>{"inst0001"}));
    EXPECT_EQ(ids(R"([{"column":"contract_size","op":"le","value":2}])"),
              (std::vector<std::string>{"inst0001", "inst0002", "inst0003"}));
    // between 闭区间：下界 1.0 与上界 2.0 都取到。
    EXPECT_EQ(ids(R"([{"column":"contract_size","op":"between","value":[1.0,2.0]}])"),
              (std::vector<std::string>{"inst0001", "inst0002", "inst0003"}));
}

TEST_F(DataBrowserQueryTest, NumericComparisonDoesNotMatchNullValues) {
    seed_numeric_fixture();
    // option_strike 是可空 real 列：夹具默认全 NULL，这里让 inst0004 有值——
    // 既证明「值比较能命中非 NULL 行」，也证明「NULL 行不被匹配」（total=0 无法区分两者）。
    ASSERT_TRUE(dztrader::test::exec_sql(market_db_path_,
                                         "UPDATE instruments SET option_strike = 5.0"
                                         " WHERE instrument_id = 'inst0004'")
                    .empty());
    const DataBrowserQueryResult result = make_query().execute(
        "instruments", parsed_filters(R"([{"column":"option_strike","op":"gt","value":0.0}])"));
    expect_available(result);
    EXPECT_EQ(result.body["total"].get<std::int64_t>(), 1);
    EXPECT_EQ(item_ids(result), (std::vector<std::string>{"inst0004"}));
}

TEST_F(DataBrowserQueryTest, HugeUnsignedJsonIntegerValuesDoNotFailQuery) {
    seed_numeric_fixture();
    // 超出 int64 的非负整数 token 在 nlohmann 里是 number_unsigned，直接 get<int64_t>()
    // 会抛 out_of_range（未捕获 → 500）。契约只要求 value 是 JSON number，因此极端取值
    // 必须落成 200（无匹配 / 正常区间），不得把合法请求变成 500。
    const DataBrowserQueryResult huge_eq = make_query().execute(
        "instruments",
        parsed_filters(R"([{"column":"contract_size","op":"eq","value":9223372036854775808}])"));
    expect_available(huge_eq);
    EXPECT_EQ(huge_eq.body["total"].get<std::int64_t>(), 0);

    // between 的上界同样可以是 number_unsigned（1.0 ≤ 1.0/2.0/3.0 ≤ 1.8e19 → 4 行全命中）。
    const DataBrowserQueryResult huge_between = make_query().execute(
        "instruments",
        parsed_filters(
            R"([{"column":"contract_size","op":"between","value":[1.0,18446744073709551615]}])"));
    expect_available(huge_between);
    EXPECT_EQ(huge_between.body["total"].get<std::int64_t>(), 4);
}

TEST_F(DataBrowserQueryTest, IntegerColumnFilterBindsIntegerValue) {
    create_db();
    insert_segment("zzz_filter_test", 4242, 100, 200);
    const DataBrowserQueryResult result = make_query().execute(
        "trading_session_segments", parsed_filters(R"([{"column":"seq","op":"eq","value":4242}])"));
    expect_available(result);
    ASSERT_EQ(result.body["total"].get<std::int64_t>(), 1);
    EXPECT_EQ(result.body["items"][0]["key"], "zzz_filter_test");
}

// ===== 多列 AND / total 同源（契约 rest §2.11.3） =====

TEST_F(DataBrowserQueryTest, FiltersAcrossColumnsAreCombinedWithAnd) {
    seed_numeric_fixture();
    // exchange_id == SHFE 且 contract_size >= 2 → 交集 inst0003 / inst0004。
    const DataBrowserQueryResult result = make_query().execute(
        "instruments", parsed_filters(R"([{"column":"exchange_id","op":"eq","value":"SHFE"},)"
                                      R"({"column":"contract_size","op":"ge","value":2.0}])"));
    expect_available(result);
    EXPECT_EQ(result.body["total"].get<std::int64_t>(), 2);
    EXPECT_EQ(item_ids(result), (std::vector<std::string>{"inst0003", "inst0004"}));
}

TEST_F(DataBrowserQueryTest, FilteredTotalMatchesResultSetSize) {
    seed_numeric_fixture();
    const DataBrowserQuery query = make_query();
    const std::string filter = R"([{"column":"contract_size","op":"ge","value":2.0}])";
    // 一次取尽：过滤后 total == items.size()。
    const DataBrowserQueryResult all =
        query.execute("instruments", parsed({{"filters", filter}, {"limit", "1000"}}));
    expect_available(all);
    const std::int64_t total = all.body["total"].get<std::int64_t>();
    EXPECT_EQ(total, 3);
    EXPECT_EQ(static_cast<std::int64_t>(all.body["items"].size()), total);
    // 逐页取尽：每页 total 相同，拼接顺序 = 一次取尽（total 与 items 同源）。
    std::vector<std::string> concatenated;
    for (int offset = 0; offset < static_cast<int>(total); ++offset) {
        const DataBrowserQueryResult page = query.execute(
            "instruments",
            parsed({{"filters", filter}, {"offset", std::to_string(offset)}, {"limit", "1"}}));
        expect_available(page);
        EXPECT_EQ(page.body["total"].get<std::int64_t>(), total) << offset;
        const std::vector<std::string> ids = item_ids(page);
        ASSERT_EQ(ids.size(), 1U) << offset;
        concatenated.insert(concatenated.end(), ids.begin(), ids.end());
    }
    EXPECT_EQ(concatenated, item_ids(all));
}

// ===== 排序（契约 rest §2.11.3：ORDER BY sort dir + 业务键升序 tie-break） =====

TEST_F(DataBrowserQueryTest, SortsByRequestedColumnInBothDirections) {
    seed_numeric_fixture();
    const DataBrowserQuery query = make_query();
    const DataBrowserQueryResult ascending =
        query.execute("instruments", parsed({{"sort", "contract_size"}}));
    EXPECT_EQ(item_ids(ascending),
              (std::vector<std::string>{"inst0001", "inst0002", "inst0003", "inst0004"}));
    // desc 时同值行仍按业务键升序（tie-break 恒为 ASC）：2.0 组 → inst0002 先于 inst0003。
    const DataBrowserQueryResult descending =
        query.execute("instruments", parsed({{"sort", "contract_size"}, {"dir", "desc"}}));
    EXPECT_EQ(item_ids(descending),
              (std::vector<std::string>{"inst0004", "inst0002", "inst0003", "inst0001"}));
    // 文本列排序 = SQLite 默认（二进制）序。
    const DataBrowserQueryResult text_descending =
        query.execute("instruments", parsed({{"sort", "instrument_id"}, {"dir", "desc"}}));
    EXPECT_EQ(item_ids(text_descending),
              (std::vector<std::string>{"inst0004", "inst0003", "inst0002", "inst0001"}));
}

TEST_F(DataBrowserQueryTest, DirWithoutSortIsIgnored) {
    seed_numeric_fixture();
    // 契约：dir 仅在给出 sort 时生效；无 sort 时忽略 dir（200，不报错）。
    const DataBrowserQueryResult result =
        make_query().execute("instruments", parsed({{"dir", "desc"}}));
    expect_available(result);
    EXPECT_EQ(item_ids(result),
              (std::vector<std::string>{"inst0001", "inst0002", "inst0003", "inst0004"}));
}

TEST_F(DataBrowserQueryTest, SortCombinesWithFilters) {
    seed_numeric_fixture();
    // 过滤 SHFE（3 行）+ 按 contract_size 降序。
    const DataBrowserQueryResult result = make_query().execute(
        "instruments",
        parsed({{"sort", "contract_size"},
                {"dir", "desc"},
                {"filters", R"([{"column":"exchange_id","op":"eq","value":"SHFE"}])"}}));
    expect_available(result);
    EXPECT_EQ(result.body["total"].get<std::int64_t>(), 3);
    EXPECT_EQ(item_ids(result), (std::vector<std::string>{"inst0004", "inst0003", "inst0001"}));
}

TEST_F(DataBrowserQueryTest, PaginationTieBreakIsStableOnEqualSortValues) {
    seed_numeric_fixture();
    const DataBrowserQuery query = make_query();
    const auto page = [&query](int offset, int limit, const std::string& dir) {
        return item_ids(query.execute("instruments", parsed({{"sort", "contract_size"},
                                                             {"dir", dir},
                                                             {"offset", std::to_string(offset)},
                                                             {"limit", std::to_string(limit)}})));
    };
    for (const char* dir : {"asc", "desc"}) {
        std::vector<std::string> concatenated;
        for (const std::vector<std::string>& ids : {page(0, 2, dir), page(2, 2, dir)}) {
            concatenated.insert(concatenated.end(), ids.begin(), ids.end());
        }
        const std::vector<std::string> all = page(0, 4, dir);
        EXPECT_EQ(concatenated, all) << dir;  // 两页拼接 = 全量：无重复、无遗漏。
        EXPECT_EQ(std::set<std::string>(all.begin(), all.end()).size(), all.size()) << dir;
        EXPECT_EQ(all.size(), 4U) << dir;
    }
}

// ===== schema 语义 400（契约 rest §2.11.3：`{"error":"bad request"}` 无 code） =====

TEST_F(DataBrowserQueryTest, BadRequestForUnknownSortOrFilterColumn) {
    create_db();
    const DataBrowserQuery query = make_query();
    expect_bad_request(query.execute("instruments", parsed({{"sort", "unknown_column"}})));
    expect_bad_request(query.execute(
        "instruments", parsed_filters(R"([{"column":"unknown_column","op":"eq","value":"x"}])")));
}

TEST_F(DataBrowserQueryTest, BadRequestForOperatorColumnTypeMismatch) {
    create_db();
    const DataBrowserQuery query = make_query();
    const std::vector<std::string> bad_filters = {
        R"([{"column":"contract_size","op":"contains","value":"10"}])",  // 数值列传文本 op
        R"([{"column":"contract_size","op":"begins","value":"10"}])",    // 数值列传文本 op
        R"([{"column":"instrument_id","op":"gt","value":1}])",           // 文本列传数值 op
        R"([{"column":"instrument_id","op":"between","value":[1,2]}])",  // 文本列传数值 op
        R"([{"column":"contract_size","op":"is_null"}])",                // 非文本列 is_null
    };
    for (const auto& filters : bad_filters) {
        expect_bad_request(query.execute("instruments", parsed_filters(filters)));
    }
}

TEST_F(DataBrowserQueryTest, BadRequestForFilterValueTypeMismatch) {
    create_db();
    const DataBrowserQuery query = make_query();
    const std::vector<std::string> bad_filters = {
        R"([{"column":"instrument_id","op":"eq","value":1}])",               // 文本列传 number
        R"([{"column":"contract_size","op":"eq","value":"10"}])",            // 数值列传 string
        R"([{"column":"contract_size","op":"eq","value":null}])",            // 数值列传 null
        R"([{"column":"instrument_id","op":"eq"}])",                         // 非 is_null 缺 value
        R"([{"column":"contract_size","op":"between","value":[1.0]}])",      // 只给一端
        R"([{"column":"contract_size","op":"between","value":[2.0,1.0]}])",  // low > high
        R"([{"column":"contract_size","op":"between","value":[1.0,2.0,3.0]}])",  // 三元素
        R"([{"column":"contract_size","op":"between","value":["a","b"]}])",      // 非 number
        R"([{"column":"instrument_id","op":"is_null","value":"x"}])",  // is_null 带非 null
    };
    for (const auto& filters : bad_filters) {
        expect_bad_request(query.execute("instruments", parsed_filters(filters)));
    }
}

TEST_F(DataBrowserQueryTest, InvalidTableTakesPriorityOverBadParameters) {
    create_db();
    const DataBrowserQueryResult result = make_query().execute(
        "trade_orders",
        parsed({{"sort", "unknown_column"},
                {"filters", R"([{"column":"unknown_column","op":"eq","value":"x"}])"}}));
    EXPECT_EQ(result.status, DataBrowserQueryStatus::InvalidTable);
}

TEST_F(DataBrowserQueryTest, BadRequestIsDecidedBeforeOpeningDatabase) {
    // 不建库：参数语义错误仍是 400（不是降级 200）——semantic 校验只读 schema 声明。
    expect_bad_request(make_query().execute("instruments", parsed({{"sort", "unknown_column"}})));
}

// ===== 日期列过滤（契约 rest §2.11.2 format / §2.11.3 日期条件与 NA 哨兵） =====

TEST_F(DataBrowserQueryTest, DateColumnGeLeAndBetweenUseTextOrder) {
    seed_date_fixture();
    const DataBrowserQuery query = make_query();
    const auto ids = [&query](const std::string& filters_json) {
        const DataBrowserQueryResult result =
            query.execute("instruments", parsed_filters(filters_json));
        expect_available(result);
        return item_ids(result);
    };
    // ge：list_date 文本字典序 >= 2026-02-01；并按列排除 1900-01-01 哨兵。
    EXPECT_EQ(ids(R"([{"column":"list_date","op":"ge","value":"2026-02-01"}])"),
              (std::vector<std::string>{"did0002", "did0003", "did0005"}));
    // le：哨兵 1900-01-01 本会命中，规则要求排除（只剩真实日期行）。
    EXPECT_EQ(ids(R"([{"column":"list_date","op":"le","value":"2026-02-01"}])"),
              (std::vector<std::string>{"did0001", "did0002", "did0005"}));
    // between 闭区间：两端都取到，且 low == high 也命中。
    EXPECT_EQ(ids(R"([{"column":"list_date","op":"between","value":["2026-02-01","2026-03-01"]}])"),
              (std::vector<std::string>{"did0002", "did0003", "did0005"}));
    EXPECT_EQ(ids(R"([{"column":"list_date","op":"between","value":["2026-02-01","2026-02-01"]}])"),
              (std::vector<std::string>{"did0002", "did0005"}));
    // last_trade_date：按列排除 9999-12-31 哨兵（不排除 list_date 哨兵）。
    EXPECT_EQ(ids(R"([{"column":"last_trade_date","op":"ge","value":"2026-02-15"}])"),
              (std::vector<std::string>{"did0002", "did0003", "did0006"}));
    EXPECT_EQ(ids(R"([{"column":"last_trade_date","op":"le","value":"2026-02-15"}])"),
              (std::vector<std::string>{"did0001", "did0002", "did0006"}));
    EXPECT_EQ(
        ids(R"([{"column":"last_trade_date","op":"between","value":["2026-01-15","2026-02-15"]}])"),
        (std::vector<std::string>{"did0001", "did0002", "did0006"}));
}

TEST_F(DataBrowserQueryTest, DateSentinelExclusionIsPerFilteredColumn) {
    seed_date_fixture();
    const DataBrowserQuery query = make_query();
    // 两列同时筛：各自排除自己的哨兵。
    // did0005 的 last_trade_date=9999-12-31 哨兵被排除、did0006 的 list_date=1900-01-01
    // 哨兵被排除。
    const DataBrowserQueryResult result = query.execute(
        "instruments",
        parsed_filters(R"([{"column":"list_date","op":"le","value":"2026-02-01"},)"
                       R"({"column":"last_trade_date","op":"ge","value":"2026-02-15"}])"));
    expect_available(result);
    EXPECT_EQ(result.body["total"].get<std::int64_t>(), 1);
    EXPECT_EQ(item_ids(result), (std::vector<std::string>{"did0002"}));
}

TEST_F(DataBrowserQueryTest, DateSentinelsRemainWithoutDateFilter) {
    seed_date_fixture();
    const DataBrowserQuery query = make_query();
    // 无日期条件：哨兵行照常返回（6 行全在）。
    const DataBrowserQueryResult all = query.execute("instruments", {});
    expect_available(all);
    EXPECT_EQ(all.body["total"].get<std::int64_t>(), 6);
    // 非日期条件不触发哨兵排除：双哨兵行 did0004 仍可返回。
    const DataBrowserQueryResult text_filter = query.execute(
        "instruments",
        parsed_filters(R"([{"column":"instrument_id","op":"eq","value":"did0004"}])"));
    expect_available(text_filter);
    EXPECT_EQ(item_ids(text_filter), (std::vector<std::string>{"did0004"}));
    // 筛 list_date 时，last_trade_date 为哨兵的 did0005 照常返回（只排被筛列的哨兵）。
    const DataBrowserQueryResult list_only =
        query.execute("instruments",
                      parsed_filters(R"([{"column":"list_date","op":"ge","value":"2026-02-01"}])"));
    expect_available(list_only);
    EXPECT_EQ(item_ids(list_only), (std::vector<std::string>{"did0002", "did0003", "did0005"}));
}

TEST_F(DataBrowserQueryTest, DatetimeColumnExpandsDateToUtcDayBounds) {
    create_db();
    // updated_at 是 datetime 列：value 仍是 YYYY-MM-DD，按 UTC 日界展开
    // （ge 比较 T00:00:00Z、le 比较 T23:59:59Z、between 两端各自展开）。
    insert_instrument_with_dates("dtd0001", "1900-01-01", "9999-12-31", "2026-01-10T00:00:00Z");
    insert_instrument_with_dates("dtd0002", "1900-01-01", "9999-12-31", "2026-01-10T23:59:59Z");
    insert_instrument_with_dates("dtd0003", "1900-01-01", "9999-12-31", "2026-01-11T00:00:00Z");
    insert_instrument_with_dates("dtd0004", "1900-01-01", "9999-12-31", "2026-01-09T23:59:59Z");
    const DataBrowserQuery query = make_query();
    const auto ids = [&query](const std::string& filters_json) {
        const DataBrowserQueryResult result =
            query.execute("instruments", parsed_filters(filters_json));
        expect_available(result);
        return item_ids(result);
    };
    // ge：含当天 00:00:00 整点边界行。
    EXPECT_EQ(ids(R"([{"column":"updated_at","op":"ge","value":"2026-01-10"}])"),
              (std::vector<std::string>{"dtd0001", "dtd0002", "dtd0003"}));
    // le：含当天 23:59:59 整秒边界行（终点含当天全天）。
    EXPECT_EQ(ids(R"([{"column":"updated_at","op":"le","value":"2026-01-10"}])"),
              (std::vector<std::string>{"dtd0001", "dtd0002", "dtd0004"}));
    // between 同日 = UTC 全天；前一日 23:59:59 与次日 00:00:00 都不命中。
    EXPECT_EQ(
        ids(R"([{"column":"updated_at","op":"between","value":["2026-01-10","2026-01-10"]}])"),
        (std::vector<std::string>{"dtd0001", "dtd0002"}));
    // between 跨日闭区间含次日 00:00:00 边界行。
    EXPECT_EQ(
        ids(R"([{"column":"updated_at","op":"between","value":["2026-01-10","2026-01-11"]}])"),
        (std::vector<std::string>{"dtd0001", "dtd0002", "dtd0003"}));
    // 无日期条件时，list_date / last_trade_date 为哨兵的 4 行照常返回。
    const DataBrowserQueryResult all = query.execute("instruments", {});
    expect_available(all);
    EXPECT_EQ(all.body["total"].get<std::int64_t>(), 4);
}

TEST_F(DataBrowserQueryTest, TradingSessionDatetimeColumnsFilterOnUtcDayBounds) {
    create_db();
    // 种子行的 created_at / updated_at 是建库当前时间：清掉后只留下面 3 行 2001 样本。
    ASSERT_TRUE(dztrader::test::exec_sql(market_db_path_, "DELETE FROM trading_sessions").empty());
    insert_trading_session_with_times("zzz_dt_a", "2001-01-10T00:00:00Z", "2001-01-10T23:59:59Z");
    insert_trading_session_with_times("zzz_dt_b", "2001-01-10T23:59:59Z", "2001-01-11T00:00:00Z");
    insert_trading_session_with_times("zzz_dt_c", "2001-01-11T00:00:00Z", "2001-01-09T23:59:59Z");
    const DataBrowserQuery query = make_query();
    const auto keys = [&query](const std::string& filters_json) {
        const DataBrowserQueryResult result =
            query.execute("trading_sessions", parsed_filters(filters_json));
        expect_available(result);
        std::vector<std::string> values;
        for (const auto& item : result.body["items"]) {
            values.push_back(item["key"].get<std::string>());
        }
        return values;
    };
    // created_at（datetime）：ge / le / between 的 UTC 日界。
    EXPECT_EQ(keys(R"([{"column":"created_at","op":"ge","value":"2001-01-10"}])"),
              (std::vector<std::string>{"zzz_dt_a", "zzz_dt_b", "zzz_dt_c"}));
    EXPECT_EQ(keys(R"([{"column":"created_at","op":"le","value":"2001-01-10"}])"),
              (std::vector<std::string>{"zzz_dt_a", "zzz_dt_b"}));
    EXPECT_EQ(
        keys(R"([{"column":"created_at","op":"between","value":["2001-01-10","2001-01-10"]}])"),
        (std::vector<std::string>{"zzz_dt_a", "zzz_dt_b"}));
    // updated_at（datetime）：同一套日界展开，与 created_at 各自独立。
    EXPECT_EQ(keys(R"([{"column":"updated_at","op":"ge","value":"2001-01-10"}])"),
              (std::vector<std::string>{"zzz_dt_a", "zzz_dt_b"}));
    EXPECT_EQ(keys(R"([{"column":"updated_at","op":"le","value":"2001-01-10"}])"),
              (std::vector<std::string>{"zzz_dt_a", "zzz_dt_c"}));
    EXPECT_EQ(
        keys(R"([{"column":"updated_at","op":"between","value":["2001-01-10","2001-01-10"]}])"),
        (std::vector<std::string>{"zzz_dt_a"}));
}

TEST_F(DataBrowserQueryTest, DateFilterCombinesWithSortAndPagination) {
    seed_date_fixture();
    const DataBrowserQuery query = make_query();
    const std::string filter = R"([{"column":"list_date","op":"ge","value":"2026-01-01"}])";
    // ge 排除哨兵：命中 did0001 / did0002 / did0003 / did0005，total 与 items 同源。
    const DataBrowserQueryResult all =
        query.execute("instruments", parsed({{"filters", filter}, {"limit", "1000"}}));
    expect_available(all);
    EXPECT_EQ(all.body["total"].get<std::int64_t>(), 4);
    EXPECT_EQ(item_ids(all),
              (std::vector<std::string>{"did0001", "did0002", "did0003", "did0005"}));
    // 日期列排序 + 业务键升序 tie-break（list_date 同值的 did0002 先于 did0005）。
    const DataBrowserQueryResult sorted = query.execute(
        "instruments", parsed({{"filters", filter}, {"sort", "list_date"}, {"dir", "desc"}}));
    expect_available(sorted);
    EXPECT_EQ(sorted.body["total"].get<std::int64_t>(), 4);
    EXPECT_EQ(item_ids(sorted),
              (std::vector<std::string>{"did0003", "did0002", "did0005", "did0001"}));
    // 分页：每页 total 恒为过滤后总数，拼接 = 排序后全量（无重复、无遗漏）。
    const auto page = [&query, &filter](int offset, int limit) {
        const DataBrowserQueryResult result =
            query.execute("instruments", parsed({{"filters", filter},
                                                 {"sort", "list_date"},
                                                 {"dir", "desc"},
                                                 {"offset", std::to_string(offset)},
                                                 {"limit", std::to_string(limit)}}));
        expect_available(result);
        EXPECT_EQ(result.body["total"].get<std::int64_t>(), 4) << offset;
        return item_ids(result);
    };
    const std::vector<std::string> first = page(0, 2);
    const std::vector<std::string> second = page(2, 2);
    EXPECT_EQ(first, (std::vector<std::string>{"did0003", "did0002"}));
    EXPECT_EQ(second, (std::vector<std::string>{"did0005", "did0001"}));
    std::vector<std::string> concatenated = first;
    concatenated.insert(concatenated.end(), second.begin(), second.end());
    EXPECT_EQ(concatenated, item_ids(sorted));
}

TEST_F(DataBrowserQueryTest, BadRequestForDateFormatOperatorRestrictions) {
    create_db();
    const DataBrowserQuery query = make_query();
    const std::vector<std::pair<std::string, std::vector<std::string>>> columns = {
        {"instruments", {"list_date", "last_trade_date", "updated_at"}},
        {"trading_sessions", {"created_at", "updated_at"}},
    };
    for (const auto& [table, names] : columns) {
        for (const std::string& column : names) {
            // 日期列只接受 ge / le / between：其余运算符（含 gt / lt）一律 400。
            for (const char* op : {"eq", "ne", "contains", "begins", "ends", "gt", "lt"}) {
                const std::string filters = "[{\"column\":\"" + column + "\",\"op\":\"" + op +
                                            "\",\"value\":\"2026-01-01\"}]";
                expect_bad_request(query.execute(table, parsed_filters(filters)));
            }
            // is_null 在日期列（含 text 底层类型）同样 400；带 value 也 400。
            expect_bad_request(query.execute(
                table, parsed_filters("[{\"column\":\"" + column + "\",\"op\":\"is_null\"}]")));
            expect_bad_request(
                query.execute(table, parsed_filters("[{\"column\":\"" + column +
                                                    "\",\"op\":\"is_null\",\"value\":\"x\"}]")));
        }
    }
}

TEST_F(DataBrowserQueryTest, BadRequestForInvalidDateValuesAndRanges) {
    create_db();
    const DataBrowserQuery query = make_query();
    const std::vector<std::string> bad_filters = {
        // 非法日历日（2026-02-30 / 04-31 / 13 月 / 00 月）与坏形状。
        R"([{"column":"list_date","op":"ge","value":"2026-02-30"}])",
        R"([{"column":"list_date","op":"le","value":"2026-04-31"}])",
        R"([{"column":"list_date","op":"ge","value":"2026-13-01"}])",
        R"([{"column":"list_date","op":"ge","value":"2026-00-10"}])",
        R"([{"column":"list_date","op":"ge","value":"2026-1-1"}])",
        R"([{"column":"list_date","op":"ge","value":"2026/01/01"}])",
        R"([{"column":"list_date","op":"ge","value":"20260101"}])",
        R"([{"column":"list_date","op":"ge","value":"2026-01-01T00:00:00Z"}])",
        R"([{"column":"list_date","op":"ge","value":""}])",
        // 值类型不是 JSON string / 缺 value。
        R"([{"column":"list_date","op":"ge","value":20260101}])",
        R"([{"column":"list_date","op":"le","value":null}])",
        R"([{"column":"list_date","op":"le","value":["2026-01-01"]}])",
        R"([{"column":"list_date","op":"ge","value":true}])",
        R"([{"column":"list_date","op":"ge"}])",
        // between 形状 / 元素类型 / 日期合法性与 low <= high。
        R"([{"column":"list_date","op":"between","value":"2026-01-01"}])",
        R"([{"column":"list_date","op":"between","value":["2026-01-01"]}])",
        R"([{"column":"list_date","op":"between","value":["2026-01-01","2026-02-01","2026-03-01"]}])",
        R"([{"column":"list_date","op":"between","value":[20260101,20260201]}])",
        R"([{"column":"list_date","op":"between","value":["2026-01-01",20260201]}])",
        R"([{"column":"list_date","op":"between","value":[null,"2026-02-01"]}])",
        R"([{"column":"list_date","op":"between","value":["2026-02-30","2026-03-01"]}])",
        R"([{"column":"list_date","op":"between","value":["2026-01-01","2026-02-30"]}])",
        R"([{"column":"list_date","op":"between","value":["2026-02-01","2026-01-01"]}])",
        // datetime 列同样校验 value（YYYY-MM-DD；非法日历日 / 坏形状 / low > high）。
        R"([{"column":"updated_at","op":"ge","value":"2026-02-30"}])",
        R"([{"column":"updated_at","op":"le","value":"2026-01-01T00:00:00Z"}])",
        R"([{"column":"updated_at","op":"ge","value":20260101}])",
        R"([{"column":"updated_at","op":"between","value":["2026-02-01","2026-01-01"]}])",
        R"([{"column":"updated_at","op":"between","value":["2026-01-01"]}])",
    };
    for (const auto& filters : bad_filters) {
        expect_bad_request(query.execute("instruments", parsed_filters(filters)));
    }
    // trading_sessions.created_at / updated_at 同样：非法日历日 / low > high → 400。
    expect_bad_request(query.execute(
        "trading_sessions",
        parsed_filters(R"([{"column":"created_at","op":"ge","value":"2026-02-30"}])")));
    expect_bad_request(query.execute(
        "trading_sessions",
        parsed_filters(
            R"([{"column":"updated_at","op":"between","value":["2026-02-01","2026-01-01"]}])")));
    expect_bad_request(query.execute(
        "trading_sessions",
        parsed_filters(R"([{"column":"updated_at","op":"le","value":"2026-02-30"}])")));
}

TEST_F(DataBrowserQueryTest, DateBadRequestIsDecidedBeforeOpeningDatabase) {
    // 不建库：日期列的语义错误仍是 400（不是降级 200）——校验只读 schema + 日期声明。
    const DataBrowserQuery query = make_query();
    expect_bad_request(query.execute(
        "instruments",
        parsed_filters(R"([{"column":"list_date","op":"eq","value":"2026-01-01"}])")));
    expect_bad_request(query.execute(
        "instruments",
        parsed_filters(R"([{"column":"list_date","op":"ge","value":"2026-02-30"}])")));
    expect_bad_request(query.execute(
        "trading_sessions", parsed_filters(R"([{"column":"created_at","op":"is_null"}])")));
}

}  // namespace
}  // namespace dztrader::webui
