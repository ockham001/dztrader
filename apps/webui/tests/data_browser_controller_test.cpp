/**
 * @file data_browser_controller_test.cpp
 * @brief 数据浏览器 REST handler（契约 rest §2.11.2 / §2.11.3）：表清单与行查询的
 *        HTTP 信封、错误码、降级体与值形态。
 *
 * 真 handler 直调 + 捕获响应（与 td_data_controller_test 同型）；库用真 schema 建库。
 * 请求不带 `user_id` attribute：契约 §2.11 的读端点权限由 JWT advice 层保证，handler 内
 * 不得再判权限——用例能直接跑通即证明 handler 没有隐藏的角色检查。
 */

#include "data_browser_controller.h"
#include "data_browser_query.h"
#include "td_market_db_fixture.h"
#include "td_read_db.h"
#include "test_temp_dir.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <map>
#include <memory>
#include <string>

namespace dztrader::webui {
namespace {

class DataBrowserControllerTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::string market_db_path_;
    std::shared_ptr<DataBrowserQuery> query_;
    std::shared_ptr<DataBrowserCtrl> ctrl_;

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_data_browser_controller_test");
        std::filesystem::create_directories(dir_);
        market_db_path_ = (dir_ / "market.db").string();
        query_ = std::make_shared<DataBrowserQuery>([this]() { return market_db_path_; },
                                                    kTdReadBusyTimeoutMs);
        ctrl_ = std::make_shared<DataBrowserCtrl>(query_);
    }

    void TearDown() override {
        ctrl_.reset();
        query_.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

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

    /// 换一条注入了自定义阈值/超时的查询（深翻页护栏与 5 s 中止的 handler 级覆盖）。
    void use_query(DataBrowserQueryLimits limits) {
        query_ = std::make_shared<DataBrowserQuery>([this]() { return market_db_path_; },
                                                    kTdReadBusyTimeoutMs, limits);
        ctrl_ = std::make_shared<DataBrowserCtrl>(query_);
    }

    static drogon::HttpRequestPtr request(const std::string& path,
                                          const std::map<std::string, std::string>& query = {}) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Get);
        req->setPath(path);
        for (const auto& [key, value] : query) {
            req->setParameter(key, value);
        }
        return req;
    }

    drogon::HttpResponsePtr invoke_tables() {
        drogon::HttpResponsePtr captured;
        ctrl_->get_tables(request("/api/data-browser/tables"),
                          [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
        return captured;
    }

    drogon::HttpResponsePtr invoke_rows(const std::string& table,
                                        const std::map<std::string, std::string>& query = {}) {
        drogon::HttpResponsePtr captured;
        ctrl_->get_rows(
            request("/api/data-browser/tables/" + table + "/rows", query),
            [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; }, table);
        return captured;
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

}  // namespace
}  // namespace dztrader::webui
