/**
 * @file data_browser_controller_test.cpp
 * @brief 数据浏览器 REST handler（契约 rest §2.11.2 / §2.11.3 / §2.11.4）：表清单、行查询
 *        与删除行的 HTTP 信封、错误码、降级体、admin 权限与值形态。
 *
 * 真 handler 直调 + 捕获响应（与 td_data_controller_test 同型）；库用真 schema 建库，
 * admin 判定用真 `platform.db`（`Repository::get_user_by_username`）。
 * 两个读端点对**所有已认证用户**可读（认证由 JWT advice 层保证、handler 内不判权限）：
 * 用例既覆盖「无 user_id attribute 的读请求仍 200」，也覆盖「普通用户读请求仍 200」——
 * 证明删除端点的 admin 判断没有泄漏到读端点。
 */

#include "data_browser_controller.h"
#include "data_browser_delete.h"
#include "data_browser_query.h"
#include "repository.h"
#include "td_market_db_fixture.h"
#include "td_read_db.h"
#include "test_temp_dir.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <memory>
#include <string>

namespace dztrader::webui {
namespace {

class DataBrowserControllerTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::string market_db_path_;
    std::shared_ptr<Repository> repo_;
    std::shared_ptr<DataBrowserQuery> query_;
    std::shared_ptr<DataBrowserDelete> deleter_;
    std::shared_ptr<DataBrowserCtrl> ctrl_;

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_data_browser_controller_test");
        std::filesystem::create_directories(dir_);
        market_db_path_ = (dir_ / "market.db").string();
        // 真 platform.db：删除端点的 admin 判定走 ControllerBase → Repository（契约 §2.11.4）。
        repo_ = std::make_shared<Repository>(dir_ / "platform.db");
        repo_->create_user("admin", "Administrator", "admin@test.com", "pass", "admin");
        repo_->create_user("regular", "Regular User", "reg@test.com", "pass", "user");
        query_ = std::make_shared<DataBrowserQuery>([this]() { return market_db_path_; },
                                                    kTdReadBusyTimeoutMs);
        deleter_ = std::make_shared<DataBrowserDelete>([this]() { return market_db_path_; });
        rebuild_ctrl();
    }

    void TearDown() override {
        ctrl_.reset();
        deleter_.reset();
        query_.reset();
        repo_.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    void rebuild_ctrl() { ctrl_ = std::make_shared<DataBrowserCtrl>(repo_, query_, deleter_); }

    void create_db() {
        const std::string error = dztrader::test::create_market_db(market_db_path_);
        ASSERT_TRUE(error.empty()) << error;
    }

    void insert_instrument(const std::string& instrument_id,
                           double contract_size = 10.5,
                           double price_tick = 0.5) {
        dztrader::test::MarketInstrumentSeed seed;
        seed.instrument_id = instrument_id;
        seed.contract_size = contract_size;
        seed.price_tick = price_tick;
        const std::string error = dztrader::test::insert_market_instrument(market_db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    /// 改写一行的日期列（覆盖夹具默认哨兵 / 当前时间）。
    void set_instrument_dates(const std::string& instrument_id,
                              const std::string& list_date,
                              const std::string& last_trade_date,
                              const std::string& updated_at) {
        const std::string sql = "UPDATE instruments SET list_date = '" + list_date +
                                "', last_trade_date = '" + last_trade_date + "', updated_at = '" +
                                updated_at + "' WHERE instrument_id = '" + instrument_id + "'";
        ASSERT_TRUE(dztrader::test::exec_sql(market_db_path_, sql).empty());
    }

    /// 换一条注入了自定义阈值/超时的查询（深翻页护栏与 5 s 中止的 handler 级覆盖）。
    void use_query(DataBrowserQueryLimits limits) {
        query_ = std::make_shared<DataBrowserQuery>([this]() { return market_db_path_; },
                                                    kTdReadBusyTimeoutMs, limits);
        rebuild_ctrl();
    }

    /// 读请求（GET）；`user` 非空时写入 `user_id` attribute（JWT advice 的等价物）。
    static drogon::HttpRequestPtr request(const std::string& path,
                                          const std::map<std::string, std::string>& query = {},
                                          const std::string& user = {}) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Get);
        req->setPath(path);
        if (!user.empty()) {
            req->getAttributes()->insert("user_id", user);
        }
        for (const auto& [key, value] : query) {
            req->setParameter(key, value);
        }
        return req;
    }

    drogon::HttpResponsePtr invoke_tables(const std::string& user = {}) {
        drogon::HttpResponsePtr captured;
        ctrl_->get_tables(request("/api/data-browser/tables", {}, user),
                          [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
        return captured;
    }

    drogon::HttpResponsePtr invoke_rows(const std::string& table,
                                        const std::map<std::string, std::string>& query = {},
                                        const std::string& user = {}) {
        drogon::HttpResponsePtr captured;
        ctrl_->get_rows(
            request("/api/data-browser/tables/" + table + "/rows", query, user),
            [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; }, table);
        return captured;
    }

    /// 删除请求（POST，body 为原始字符串）；`user` 为空 = 不带 `user_id` attribute。
    static drogon::HttpRequestPtr delete_request(const std::string& table,
                                                 const std::string& body,
                                                 const std::string& user) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Post);
        req->setPath("/api/data-browser/tables/" + table + "/rows/delete");
        if (!user.empty()) {
            req->getAttributes()->insert("user_id", user);
        }
        req->setBody(body);
        return req;
    }

    /// rows 入参构造：`{"rows":[...]}`（契约 rest §2.11.4 的请求体）。
    static nlohmann::json rows_body(std::initializer_list<nlohmann::json> rows) {
        return nlohmann::json{{"rows", nlohmann::json(rows)}};
    }

    drogon::HttpResponsePtr invoke_delete(const std::string& table,
                                          const nlohmann::json& body,
                                          const std::string& user = "admin") {
        return invoke_delete_raw(table, body.dump(), user);
    }

    drogon::HttpResponsePtr invoke_delete_raw(const std::string& table,
                                              const std::string& body,
                                              const std::string& user = "admin") {
        drogon::HttpResponsePtr captured;
        ctrl_->post_delete_rows(
            delete_request(table, body, user),
            [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; }, table);
        return captured;
    }

    /// 库里某表的真实行数（删除成功与否的独立证据，不读响应体）。
    std::int64_t count_rows(const std::string& table) const {
        sqlite3* db = nullptr;
        if (sqlite3_open_v2(market_db_path_.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) !=
            SQLITE_OK) {
            sqlite3_close(db);
            return -1;
        }
        const std::string sql = "SELECT COUNT(*) FROM \"" + table + "\"";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            sqlite3_finalize(stmt);
            sqlite3_close(db);
            return -1;
        }
        std::int64_t count = -1;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            count = sqlite3_column_int64(stmt, 0);
        }
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return count;
    }

    static nlohmann::json body_of(const drogon::HttpResponsePtr& resp) {
        return nlohmann::json::parse(resp->getBody());
    }
};

// ===== GET /api/data-browser/tables（契约 rest §2.11.2） =====

TEST_F(DataBrowserControllerTest, TablesReturnsFourTablesWithoutAvailableField) {
    const auto resp = invoke_tables();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    ASSERT_TRUE(body.contains("tables"));
    ASSERT_EQ(body["tables"].size(), 4U);
    EXPECT_EQ(body["tables"][0]["name"], "instruments");
    EXPECT_EQ(body["tables"][0]["label"], "合约信息");
    EXPECT_EQ(body["tables"][3]["name"], "auction_windows");
    // 表清单端点只读编译期声明、不打开行情库，因此没有 available / reason。
    EXPECT_FALSE(body.contains("available"));
    EXPECT_FALSE(body.contains("reason"));
    ASSERT_TRUE(body["tables"][0].contains("columns"));
    EXPECT_FALSE(body["tables"][0]["columns"].empty());
    EXPECT_TRUE(body["tables"][0]["columns"][0]["primary_key"].get<bool>());
    // 本票 #734 已删除该字段，端点不得再下发（契约 §2.11.5 语义仍在，但不再有 UI 载体）。
    for (std::size_t i = 0; i < body["tables"].size(); ++i) {
        EXPECT_FALSE(body["tables"][i].contains("delete_hint")) << body["tables"][i]["name"];
    }
}

TEST_F(DataBrowserControllerTest, TablesDeclaresDateFormatOnlyForFiveColumns) {
    const auto resp = invoke_tables();
    ASSERT_NE(resp, nullptr);
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    std::size_t formatted_columns = 0;
    std::map<std::string, std::string> formats;
    for (const auto& table : body["tables"]) {
        const std::string table_name = table.value("name", "");
        for (const auto& column : table["columns"]) {
            if (!column.contains("format")) {
                continue;
            }
            ++formatted_columns;
            ASSERT_TRUE(column["format"].is_string()) << table_name;
            formats[table_name + "." + column.value("name", "")] =
                column["format"].get<std::string>();
        }
    }
    // 契约 rest §2.11.2：仅 5 个声明列带 format，其余列不带该键。
    EXPECT_EQ(formatted_columns, 5U) << nlohmann::json(formats).dump();
    const std::map<std::string, std::string> expected = {
        {"instruments.list_date", "date"},           {"instruments.last_trade_date", "date"},
        {"instruments.updated_at", "datetime"},      {"trading_sessions.created_at", "datetime"},
        {"trading_sessions.updated_at", "datetime"},
    };
    EXPECT_EQ(formats, expected);
}

// ===== GET /api/data-browser/tables/{table}/rows（契约 rest §2.11.3） =====

TEST_F(DataBrowserControllerTest, RowsReturnsEnvelopeWithTotalAndItems) {
    create_db();
    insert_instrument("inst0002");
    insert_instrument("inst0001");

    const auto resp = invoke_rows("instruments", {{"offset", "0"}, {"limit", "1"}});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body.value("available", false));
    EXPECT_EQ(body["total"].get<std::int64_t>(), 2);
    ASSERT_EQ(body["items"].size(), 1U);
    EXPECT_EQ(body["items"][0]["instrument_id"], "inst0001");
    EXPECT_TRUE(body["items"][0]["contract_size"].is_number_float());
    EXPECT_TRUE(body["items"][0]["option_type"].is_null());
}

TEST_F(DataBrowserControllerTest, RowsReturns400ForInvalidTable) {
    create_db();
    const auto resp = invoke_rows("trade_orders");
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
    const auto body = body_of(resp);
    EXPECT_EQ(body.value("error", ""), "invalid table");
    EXPECT_EQ(body.value("code", ""), "invalid_table");
}

TEST_F(DataBrowserControllerTest, RowsReturns400ForInvalidParameters) {
    create_db();
    // 语法层（parse）与 schema 语义层（execute）的 400 都走同一条 `{"error":"bad request"}`
    // 通路（契约 rest §2.11.3，无 code）。
    const std::vector<std::map<std::string, std::string>> bad_queries = {
        {{"limit", "0"}},
        {{"limit", "1001"}},
        {{"limit", "abc"}},
        {{"offset", "-1"}},
        {{"offset", "abc"}},
        {{"dir", "up"}},
        {{"filters", "not-json"}},
        {{"filters", "{}"}},
        {{"filters", "[1]"}},
        {{"filters",
          R"([{"column":"a","op":"eq","value":"x"},{"column":"a","op":"ne","value":"y"}])"}},
        {{"filters", R"([{"column":"instrument_id","op":"eq"}])"}},
        {{"filters", R"([{"column":"contract_size","op":"between","value":[2.0,1.0]}])"}},
        {{"sort", "unknown_column"}},
        {{"filters", R"([{"column":"unknown_column","op":"eq","value":"x"}])"}},
        {{"filters", R"([{"column":"instrument_id","op":"gt","value":1}])"}},
        // 语义层 400 的其余形态也在 HTTP 层钉住（AC14「HTTP handler 400 全谱」）：
        // 数值列用文本运算符、文本列用数值运算符、数值列传非数字、between 只给一端、
        // 文本列传 null 值。
        {{"filters", R"([{"column":"contract_size","op":"contains","value":"x"}])"}},
        {{"filters", R"([{"column":"instrument_id","op":"gt","value":"x"}])"}},
        {{"filters", R"([{"column":"contract_size","op":"gt","value":"2"}])"}},
        {{"filters", R"([{"column":"contract_size","op":"between","value":[2.0]}])"}},
        {{"filters", R"([{"column":"instrument_id","op":"eq","value":null}])"}},
    };
    for (const auto& query : bad_queries) {
        const auto resp = invoke_rows("instruments", query);
        ASSERT_NE(resp, nullptr) << nlohmann::json(query).dump();
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest) << nlohmann::json(query).dump();
        const auto body = body_of(resp);
        EXPECT_EQ(body.value("error", ""), "bad request");
        // 参数错误不带 code（契约 rest §2.11.3）。
        EXPECT_FALSE(body.contains("code"));
    }
}

TEST_F(DataBrowserControllerTest, RowsReturns400ForInvalidDateFilters) {
    create_db();
    const std::vector<std::map<std::string, std::string>> bad_queries = {
        // 日期列只接受 ge / le / between；is_null / eq 等其余运算符 400。
        {{"filters", R"([{"column":"list_date","op":"eq","value":"2026-01-01"}])"}},
        {{"filters", R"([{"column":"list_date","op":"is_null"}])"}},
        {{"filters", R"([{"column":"list_date","op":"gt","value":"2026-01-01"}])"}},
        {{"filters", R"([{"column":"last_trade_date","op":"ne","value":"2026-01-01"}])"}},
        // 值类型 / 合法日历日 / between 形状与区间。
        {{"filters", R"([{"column":"list_date","op":"ge","value":20260101}])"}},
        {{"filters", R"([{"column":"list_date","op":"ge","value":"2026-02-30"}])"}},
        {{"filters", R"([{"column":"list_date","op":"le","value":"2026-1-1"}])"}},
        {{"filters", R"([{"column":"list_date","op":"between","value":["2026-01-01"]}])"}},
        {{"filters",
          R"([{"column":"list_date","op":"between","value":["2026-02-01","2026-01-01"]}])"}},
        {{"filters", R"([{"column":"list_date","op":"between","value":[20260101,20260201]}])"}},
        // datetime 列同样裁剪（updated_at / created_at）。
        {{"filters", R"([{"column":"updated_at","op":"lt","value":"2026-01-01"}])"}},
        {{"filters", R"([{"column":"updated_at","op":"le","value":"2026-02-30"}])"}},
    };
    for (const auto& query : bad_queries) {
        const auto resp = invoke_rows("instruments", query);
        ASSERT_NE(resp, nullptr) << nlohmann::json(query).dump();
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest) << nlohmann::json(query).dump();
        const auto body = body_of(resp);
        EXPECT_EQ(body.value("error", ""), "bad request");
        // 参数错误不带 code（契约 rest §2.11.3）。
        EXPECT_FALSE(body.contains("code"));
    }
    // trading_sessions 的 datetime 列同样 400 兜底。
    for (const char* filters :
         {R"([{"column":"created_at","op":"eq","value":"2026-01-01"}])",
          R"([{"column":"updated_at","op":"ge","value":"2026-02-30"}])",
          R"([{"column":"created_at","op":"between","value":["2026-02-01","2026-01-01"]}])"}) {
        const auto resp = invoke_rows("trading_sessions", {{"filters", filters}});
        ASSERT_NE(resp, nullptr) << filters;
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest) << filters;
        const auto body = body_of(resp);
        EXPECT_EQ(body.value("error", ""), "bad request") << filters;
        EXPECT_FALSE(body.contains("code")) << filters;
    }
}

TEST_F(DataBrowserControllerTest, RowsAcceptsDateRangeFilters) {
    create_db();
    insert_instrument("inst0001");
    insert_instrument("inst0002");
    insert_instrument("inst0003");
    // inst0003 保留夹具默认双哨兵 list_date=1900-01-01 / last_trade_date=9999-12-31。
    set_instrument_dates("inst0001", "2026-01-01", "2026-01-15", "2026-01-10T23:59:59Z");
    set_instrument_dates("inst0002", "2026-02-01", "2026-02-15", "2026-01-11T00:00:00Z");

    // date 列 le：哨兵行 inst0003 被排除；闭区间 / 排序与分页沿用既有语义。
    const auto resp = invoke_rows(
        "instruments", {{"filters", R"([{"column":"list_date","op":"le","value":"2026-02-01"}])"},
                        {"sort", "list_date"},
                        {"dir", "desc"}});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body.value("available", false));
    EXPECT_EQ(body["total"].get<std::int64_t>(), 2);
    ASSERT_EQ(body["items"].size(), 2U);
    EXPECT_EQ(body["items"][0]["instrument_id"], "inst0002");
    EXPECT_EQ(body["items"][1]["instrument_id"], "inst0001");

    // between 闭区间。
    const auto between = invoke_rows(
        "instruments",
        {{"filters",
          R"([{"column":"list_date","op":"between","value":["2026-01-01","2026-01-31"]}])"}});
    ASSERT_NE(between, nullptr);
    EXPECT_EQ(between->getStatusCode(), drogon::k200OK);
    const auto between_body = body_of(between);
    EXPECT_EQ(between_body["total"].get<std::int64_t>(), 1);
    ASSERT_EQ(between_body["items"].size(), 1U);
    EXPECT_EQ(between_body["items"][0]["instrument_id"], "inst0001");
}

TEST_F(DataBrowserControllerTest, RowsAcceptsDatetimeRangeFilters) {
    create_db();
    insert_instrument("inst0001");
    insert_instrument("inst0002");
    insert_instrument("inst0003");
    set_instrument_dates("inst0001", "2026-01-01", "2026-01-15", "2026-01-10T23:59:59Z");
    set_instrument_dates("inst0002", "2026-02-01", "2026-02-15", "2026-01-11T00:00:00Z");
    set_instrument_dates("inst0003", "2026-03-01", "2026-03-15", "2026-01-12T00:00:00Z");

    // le 2026-01-10 展开为 <= T23:59:59Z：含当天最后一秒，次日 00:00:00 不命中。
    const auto le =
        invoke_rows("instruments",
                    {{"filters", R"([{"column":"updated_at","op":"le","value":"2026-01-10"}])"}});
    ASSERT_NE(le, nullptr);
    EXPECT_EQ(le->getStatusCode(), drogon::k200OK);
    const auto le_body = body_of(le);
    EXPECT_EQ(le_body["total"].get<std::int64_t>(), 1);
    ASSERT_EQ(le_body["items"].size(), 1U);
    EXPECT_EQ(le_body["items"][0]["instrument_id"], "inst0001");

    // between 跨日闭区间：inst0001 / inst0002 命中。
    const auto between = invoke_rows(
        "instruments",
        {{"filters",
          R"([{"column":"updated_at","op":"between","value":["2026-01-10","2026-01-11"]}])"}});
    ASSERT_NE(between, nullptr);
    EXPECT_EQ(between->getStatusCode(), drogon::k200OK);
    const auto between_body = body_of(between);
    EXPECT_EQ(between_body["total"].get<std::int64_t>(), 2);
    ASSERT_EQ(between_body["items"].size(), 2U);
    EXPECT_EQ(between_body["items"][0]["instrument_id"], "inst0001");
    EXPECT_EQ(between_body["items"][1]["instrument_id"], "inst0002");
}

TEST_F(DataBrowserControllerTest, RowsAcceptsSortAndFilters) {
    create_db();
    insert_instrument("inst0001", /*contract_size=*/1.0);
    insert_instrument("inst0002", /*contract_size=*/2.0);
    insert_instrument("inst0003", /*contract_size=*/3.0);

    const auto resp = invoke_rows(
        "instruments", {{"sort", "contract_size"},
                        {"dir", "desc"},
                        {"filters", R"([{"column":"contract_size","op":"ge","value":2.0}])"}});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body.value("available", false));
    EXPECT_EQ(body["total"].get<std::int64_t>(), 2);
    ASSERT_EQ(body["items"].size(), 2U);
    EXPECT_EQ(body["items"][0]["instrument_id"], "inst0003");
    EXPECT_EQ(body["items"][1]["instrument_id"], "inst0002");
}

TEST_F(DataBrowserControllerTest, RowsAcceptsEmptyFiltersAsNoFilter) {
    create_db();
    insert_instrument("inst0001");
    // 契约 rest §2.11.3：filters 缺省或空数组 = 无过滤（#698 的「出现即 400」已撤销）。
    const auto resp = invoke_rows("instruments", {{"filters", "[]"}});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body.value("available", false));
    EXPECT_EQ(body["total"].get<std::int64_t>(), 1);
    EXPECT_EQ(body["items"].size(), 1U);
}

TEST_F(DataBrowserControllerTest, RowsReturns400ForDeepOffsetGuard) {
    create_db();
    for (const char* id : {"inst0001", "inst0002", "inst0003", "inst0004"}) {
        insert_instrument(id);
    }
    use_query({.deep_offset_row_count = 3, .deep_offset_min_offset = 1});
    const auto resp = invoke_rows("instruments", {{"offset", "1"}, {"limit", "2"}});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
    const auto body = body_of(resp);
    EXPECT_EQ(body.value("error", ""), "deep offset rejected, add filters first");
    EXPECT_EQ(body.value("code", ""), "deep_offset_forbidden");
}

TEST_F(DataBrowserControllerTest, RowsReturns500WhenQueryFails) {
    create_db();
    // 注册表内表在库里缺失：查询执行失败是真错误（500），不得返回降级体。
    ASSERT_TRUE(dztrader::test::exec_sql(market_db_path_, "DROP TABLE instruments").empty());
    const auto resp = invoke_rows("instruments");
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k500InternalServerError);
    const auto body = body_of(resp);
    EXPECT_EQ(body.value("error", ""), "query failed");
    EXPECT_FALSE(body.contains("available"));
}

TEST_F(DataBrowserControllerTest, RowsReturns504OnQueryTimeout) {
    create_db();
    insert_instrument("inst0001");
    use_query({.query_timeout_ms = 0, .progress_handler_ops = 1});
    const auto resp = invoke_rows("instruments");
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k504GatewayTimeout);
    const auto body = body_of(resp);
    EXPECT_EQ(body.value("error", ""), "query timeout, add filters first");
    EXPECT_EQ(body.value("code", ""), "query_timeout");
}

TEST_F(DataBrowserControllerTest, RowsDegradesTo200WithOnlyTwoKeys) {
    // 不建库：行情库不可用 → 200 `{available:false,reason}`，只有两个键。
    const auto resp = invoke_rows("instruments");
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_FALSE(body.value("available", true));
    EXPECT_EQ(body.value("reason", ""), kTdMarketReasonNotFound);
    EXPECT_EQ(body.size(), 2U) << body.dump();
    EXPECT_FALSE(body.contains("total"));
    EXPECT_FALSE(body.contains("items"));
}

TEST_F(DataBrowserControllerTest, RowsReturnsEmptyItemsWhenTableIsEmptyButAvailable) {
    // 「表为空」与「库不可用」必须可区分（契约 rest §2.11.3）：空表是 available:true + total 0。
    create_db();
    const auto resp = invoke_rows("instruments");
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body.value("available", false));
    EXPECT_EQ(body["total"].get<std::int64_t>(), 0);
    EXPECT_TRUE(body["items"].empty());
}

TEST_F(DataBrowserControllerTest, RowsReturnsIntegerValuesForIntegerColumns) {
    // 小节段表由建库门面播种：begin_sec 是 integer 列，JSON 值必须是 integer 而非字符串。
    create_db();
    const auto resp = invoke_rows("trading_session_segments", {{"limit", "1"}});
    ASSERT_NE(resp, nullptr);
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    ASSERT_EQ(body["items"].size(), 1U);
    EXPECT_TRUE(body["items"][0]["begin_sec"].is_number_integer());
    EXPECT_TRUE(body["items"][0]["key"].is_string());
}

// ===== POST /api/data-browser/tables/{table}/rows/delete（契约 rest §2.11.4） =====

TEST_F(DataBrowserControllerTest, DeleteRowsAsAdminDeletesSingleRow) {
    create_db();
    insert_instrument("inst0001");
    insert_instrument("inst0002");

    const auto resp =
        invoke_delete("instruments", rows_body({nlohmann::json{{"instrument_id", "inst0001"}}}));
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_EQ(body.size(), 1U) << body.dump();
    EXPECT_EQ(body["deleted"].get<std::int64_t>(), 1);
    // 响应说删了 1 行，库里也必须真的只剩 1 行。
    EXPECT_EQ(count_rows("instruments"), 1);
}

TEST_F(DataBrowserControllerTest, DeleteRowsAsAdminDeletesBatch) {
    create_db();
    insert_instrument("inst0001");
    insert_instrument("inst0002");
    insert_instrument("inst0003");

    const auto resp =
        invoke_delete("instruments", rows_body({nlohmann::json{{"instrument_id", "inst0001"}},
                                                nlohmann::json{{"instrument_id", "inst0003"}}}));
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_EQ(body["deleted"].get<std::int64_t>(), 2);
    EXPECT_EQ(count_rows("instruments"), 1);
}

TEST_F(DataBrowserControllerTest, DeleteRowsRejectsRegularUserAndKeepsRows) {
    create_db();
    insert_instrument("inst0001");
    insert_instrument("inst0002");

    const auto resp = invoke_delete(
        "instruments", rows_body({nlohmann::json{{"instrument_id", "inst0001"}}}), "regular");
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k403Forbidden);
    // 契约 rest §2.11.4：403 正文恰为 {"error":"admin required","code":"admin_required"}。
    const auto body = body_of(resp);
    EXPECT_EQ(body.size(), 2U) << body.dump();
    EXPECT_EQ(body.value("error", ""), "admin required");
    EXPECT_EQ(body.value("code", ""), "admin_required");
    // 关键：403 必须在执行前拦下——行未被删。
    EXPECT_EQ(count_rows("instruments"), 2);
}

TEST_F(DataBrowserControllerTest, DeleteRowsRejectsMissingUserIdAttribute) {
    create_db();
    insert_instrument("inst0001");

    const auto resp =
        invoke_delete("instruments", rows_body({nlohmann::json{{"instrument_id", "inst0001"}}}),
                      /*user=*/{});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k403Forbidden);
    const auto body = body_of(resp);
    EXPECT_EQ(body.value("code", ""), "admin_required");
    EXPECT_EQ(count_rows("instruments"), 1);
}

TEST_F(DataBrowserControllerTest, DeleteRowsReturns400Envelopes) {
    create_db();
    insert_instrument("inst0001");

    // invalid_table：不在注册表（契约 rest §2.11.4）。
    const auto invalid_table =
        invoke_delete("trade_orders", rows_body({nlohmann::json{{"order_id", 1}}}));
    ASSERT_NE(invalid_table, nullptr);
    EXPECT_EQ(invalid_table->getStatusCode(), drogon::k400BadRequest);
    const auto table_body = body_of(invalid_table);
    EXPECT_EQ(table_body.value("error", ""), "invalid table");
    EXPECT_EQ(table_body.value("code", ""), "invalid_table");

    // invalid_rows：rows 空数组。
    const auto invalid_rows = invoke_delete_raw("instruments", R"({"rows":[]})");
    ASSERT_NE(invalid_rows, nullptr);
    EXPECT_EQ(invalid_rows->getStatusCode(), drogon::k400BadRequest);
    const auto rows_body_json = body_of(invalid_rows);
    EXPECT_EQ(rows_body_json.value("error", ""), "invalid rows");
    EXPECT_EQ(rows_body_json.value("code", ""), "invalid_rows");

    // too_many_rows：单次超过 1,000 行。
    nlohmann::json rows = nlohmann::json::array();
    for (int i = 0; i < kDataBrowserDeleteMaxRows + 1; ++i) {
        rows.push_back(nlohmann::json{{"instrument_id", "inst0001"}});
    }
    const auto too_many = invoke_delete("instruments", {{"rows", rows}});
    ASSERT_NE(too_many, nullptr);
    EXPECT_EQ(too_many->getStatusCode(), drogon::k400BadRequest);
    const auto too_many_body = body_of(too_many);
    EXPECT_EQ(too_many_body.value("error", ""), "too many rows, split into batches");
    EXPECT_EQ(too_many_body.value("code", ""), "too_many_rows");
    // 三个 400 都没有执行删除。
    EXPECT_EQ(count_rows("instruments"), 1);
}

TEST_F(DataBrowserControllerTest, DeleteRowsReturns503WithoutDegradedBody) {
    // 不建库：行情库不可用 → 503 `{error,code,reason}`，**不是**降级体（契约 §2.11.4）。
    const auto resp =
        invoke_delete("instruments", rows_body({nlohmann::json{{"instrument_id", "inst0001"}}}));
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    const auto body = body_of(resp);
    EXPECT_EQ(body.value("error", ""), "market db unavailable");
    EXPECT_EQ(body.value("code", ""), "store_unavailable");
    EXPECT_EQ(body.value("reason", ""), kTdMarketReasonNotFound);
    EXPECT_FALSE(body.contains("available"));
    EXPECT_FALSE(body.contains("items"));
    EXPECT_EQ(body.size(), 3U) << body.dump();
}

TEST_F(DataBrowserControllerTest, DeleteRowsReturns500WhenDeleteFails) {
    create_db();
    insert_instrument("inst0001");
    // 注册表内的表在库里缺失：DELETE prepare 失败 = 真错误 500（不是降级、不是 503）。
    ASSERT_TRUE(dztrader::test::exec_sql(market_db_path_, "DROP TABLE instruments").empty());

    const auto resp =
        invoke_delete("instruments", rows_body({nlohmann::json{{"instrument_id", "inst0001"}}}));
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k500InternalServerError);
    const auto body = body_of(resp);
    EXPECT_EQ(body.value("error", ""), "delete failed");
    EXPECT_EQ(body.value("code", ""), "delete_failed");
    EXPECT_FALSE(body.contains("available"));
}

TEST_F(DataBrowserControllerTest, ReadEndpointsRemainAccessibleForRegularUser) {
    create_db();
    insert_instrument("inst0001");

    // 普通用户（带 user_id attribute）读端点照常 200：删除端点的 admin 判断不得渗到读端点。
    const auto tables = invoke_tables("regular");
    ASSERT_NE(tables, nullptr);
    EXPECT_EQ(tables->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(body_of(tables)["tables"].size(), 4U);

    const auto rows = invoke_rows("instruments", {}, "regular");
    ASSERT_NE(rows, nullptr);
    EXPECT_EQ(rows->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(body_of(rows).value("available", false));

    // 无 user_id attribute 的读请求同样 200（认证在 JWT advice 层，handler 不判权限）。
    EXPECT_EQ(invoke_tables()->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(invoke_rows("instruments")->getStatusCode(), drogon::k200OK);
}

}  // namespace
}  // namespace dztrader::webui
