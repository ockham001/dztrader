/**
 * @file td_data_controller_test.cpp
 * @brief 交易数据 REST handler（契约 rest §2.9.1/§2.9.2/§2.9.5/§2.9.8）。
 *
 * `GET /api/td/orders`（列表直查）与 `GET /api/td/stats`（内存计数器）。
 * 真 handler 直调 + 捕获响应（与 sysmon_controller_test 同型）；库用真 schema 建库。
 * 断言 HTTP 语义：200 信封、400 bad request、降级 200 available:false / not_ready。
 */

#include "td_data_controller.h"
#include "fake_data_change_notifier.h"
#include "ready_shm_fixture.h"
#include "td_domain_service.h"
#include "td_market_db_fixture.h"
#include "td_orders_query.h"
#include "td_positions_query.h"
#include "td_position_row_writer.h"
#include "td_trading_accounts_query.h"
#include "td_stats_query.h"
#include "td_trade_row_writer.h"
#include "td_trades_query.h"
#include "td_write_endpoint_fixture.h"
#include "test_temp_dir.h"
#include "td_order_row_writer.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <dztrader/date_time/date.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/struct.h>
#include <dztrader/tdstore/trade_db.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <cstddef>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace dztrader::webui {
namespace {

/// 记录广播的 WsBroadcaster 假实现（域服务构造需要；本文件不断言 WS）。
class NullBroadcaster : public WsBroadcaster {
public:
    void broadcast(const std::string&, const std::string&, const nlohmann::json&) override {}
};

class TdDataControllerTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::string db_path_;
    std::string market_db_path_;
    FrameRouter router_{[](std::function<void()> f) { f(); }};
    NullBroadcaster ws_;
    FakeDataChangeNotifier notifier_;
    std::shared_ptr<TdDomainService> domain_;
    std::shared_ptr<TdOrdersQuery> query_;
    std::shared_ptr<TdTradesQuery> trades_query_;
    std::shared_ptr<TdPositionsQuery> positions_query_;
    std::shared_ptr<TdTradingAccountsQuery> trading_accounts_query_;
    /// 账户注册表（历史 accounts 端点的 `deleted` / `account_name` 来源；默认 nullptr =
    /// 未装配 → 该端点降级 no_gateway_snapshot）。
    std::shared_ptr<TdAccountRegistry> registry_;
    /// 细状态领域服务 + 镜像（合规统计端点 §2.9.14 的数据源）。
    MirrorStore mirror_;
    std::shared_ptr<TdStatusDomainService> status_domain_;
    std::shared_ptr<TdCtrl> ctrl_;

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_td_data_controller_test");
        std::filesystem::create_directories(dir_);
        db_path_ = (dir_ / "trade.db").string();
        market_db_path_ = (dir_ / "market.db").string();
        domain_ = std::make_shared<TdDomainService>(router_, ws_, notifier_);
        domain_->set_market_db_path_provider([this]() { return market_db_path_; });
        const TdDbPaths paths{.trade = [this]() { return db_path_; },
                              .market = [this]() { return market_db_path_; }};
        query_ = std::make_shared<TdOrdersQuery>(paths, 200);
        trades_query_ = std::make_shared<TdTradesQuery>(paths, 200);
        positions_query_ = std::make_shared<TdPositionsQuery>(paths, 200);
        trading_accounts_query_ =
            std::make_shared<TdTradingAccountsQuery>([this]() { return db_path_; }, 200);
        // 读端点不需要 Repository（认证在 JWT advice 层）；nullptr 与生产许可一致。
        status_domain_ = std::make_shared<TdStatusDomainService>(mirror_, ws_);
        ctrl_ = std::make_shared<TdCtrl>(nullptr, domain_, query_, trades_query_, positions_query_,
                                         trading_accounts_query_, /*registry=*/nullptr,
                                         /*process_mirror=*/nullptr, /*shm_writer=*/nullptr,
                                         /*order_id_meta=*/nullptr, status_domain_);
    }

    void TearDown() override {
        ctrl_.reset();
        registry_.reset();
        status_domain_.reset();
        trading_accounts_query_.reset();
        positions_query_.reset();
        trades_query_.reset();
        query_.reset();
        domain_.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    /// 建交易库 + 行情库（#644 双库读：列表的价格精度只从行情库取）。
    void create_db() {
        (void)dztrader::tdstore::ensure_trade_db(db_path_);
        const std::string error = dztrader::test::create_market_db(market_db_path_);
        ASSERT_TRUE(error.empty()) << error;
    }

    /// 注入统计重算查询（注入即触发一次重算，契约 rest §2.9.5「启动」）。
    void inject_stats_query() {
        auto stats = std::make_shared<TdStatsQuery>([this]() -> std::string { return db_path_; },
                                                    kTdReadBusyTimeoutMs);
        domain_->set_stats_query(std::move(stats));
    }

    /// 一条委托（真 schema；status/volume/seq 可指定）。列清单来自共享夹具。
    void insert_order_row(const std::string& account_id,
                          int64_t order_id,
                          int status,
                          int volume,
                          int volume_traded,
                          uint64_t seq) {
        dztrader::test::TdOrderRowSeed seed;
        seed.account_id = account_id;
        seed.order_id = order_id;
        seed.status = status;
        seed.volume = volume;
        seed.volume_traded = volume_traded;
        seed.seq = seq;
        const std::string error = dztrader::test::insert_td_order_row(db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    /// 一条指定交易日的委托（历史模式用例用）。
    void insert_order_on_day(const std::string& account_id,
                             const std::string& date,
                             int64_t order_id,
                             int32_t time_sec) {
        dztrader::test::TdOrderRowSeed seed;
        seed.account_id = account_id;
        seed.date = date;
        seed.order_id = order_id;
        seed.time = time_sec;
        const std::string error = dztrader::test::insert_td_order_row(db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    /// 一条 NotTraded 委托，只指定报单时间（游标分页用例用）。
    void insert_order(const std::string& account_id, int64_t order_id, int32_t time_sec) {
        dztrader::test::TdOrderRowSeed seed;
        seed.account_id = account_id;
        seed.order_id = order_id;
        seed.time = time_sec;
        const std::string error = dztrader::test::insert_td_order_row(db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    /// 一条成交（真 schema；列清单来自共享夹具 `td_trade_row_writer.h`）。
    void insert_trade(const std::string& account_id,
                      const std::string& trade_id,
                      int32_t time_sec,
                      int64_t order_id = 1,
                      const std::string& date = "20261009") {
        dztrader::test::TdTradeRowSeed seed;
        seed.account_id = account_id;
        seed.date = date;
        seed.trade_id = trade_id;
        seed.order_id = order_id;
        seed.time = time_sec;
        const std::string error = dztrader::test::insert_td_trade_row(db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    /// 一条持仓（真 schema；列清单来自共享夹具 `td_position_row_writer.h`）。
    void insert_position(const std::string& account_id,
                         const std::string& instrument_id,
                         int volume,
                         uint64_t seq,
                         const std::string& date = "20261009") {
        dztrader::test::TdPositionRowSeed seed;
        seed.account_id = account_id;
        seed.date = date;
        seed.instrument_id = instrument_id;
        seed.volume = volume;
        seed.today_volume = volume;
        seed.yd_volume = 0;
        seed.seq = seq;
        const std::string error = dztrader::test::insert_td_position_row(db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    /// 一条资金行（真 schema；列清单来自共享夹具 `td_position_row_writer.h`）。
    void insert_trading_account(dztrader::test::TdTradingAccountRowSeed seed) {
        const std::string error = dztrader::test::insert_td_trading_account_row(db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    /// 装配账户注册表（历史 accounts 端点用例）：重建 ctrl 注入 registry。
    /// @param accounts 注册表条目（gateway 统一 `dztd_ctp`）
    void wire_registry(std::vector<TdAccountRegistryEntry> accounts) {
        registry_ = std::make_shared<TdAccountRegistry>();
        registry_->note_config_frame_received();
        if (!accounts.empty()) {
            ASSERT_TRUE(registry_->reconcile_gateway("dztd_ctp", accounts));
        }
        ctrl_ = std::make_shared<TdCtrl>(nullptr, domain_, query_, trades_query_, positions_query_,
                                         trading_accounts_query_, registry_);
    }

    /// `GET /api/td/history/days`（真 handler 直调）。
    drogon::HttpResponsePtr invoke_history_days() {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Get);
        req->setPath("/api/td/history/days");
        req->getAttributes()->insert("user_id", std::string("admin"));
        drogon::HttpResponsePtr captured;
        ctrl_->get_history_days(
            req, [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
        return captured;
    }

    /// `GET /api/td/history/accounts`（真 handler 直调）。
    drogon::HttpResponsePtr invoke_history_accounts() {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Get);
        req->setPath("/api/td/history/accounts");
        req->getAttributes()->insert("user_id", std::string("admin"));
        drogon::HttpResponsePtr captured;
        ctrl_->get_history_accounts(
            req, [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
        return captured;
    }

    void ready(const std::string& account_id, int32_t date) {
        DzAccountStatus status{};
        dztrader::copy_string(status.account_id, account_id.c_str(), true);
        status.state = DZ_ACCOUNT_READY;
        status.date = date;
        alignas(8) std::byte frame[sizeof(DzFrameHeader) + sizeof(DzAccountStatus)];
        auto* header = reinterpret_cast<DzFrameHeader*>(frame);
        header->frame_size = static_cast<uint32_t>(sizeof(frame));
        header->frame_type = DZ_FRAME_ACCOUNT_STATUS;
        std::memcpy(frame + sizeof(DzFrameHeader), &status, sizeof(status));
        router_.dispatch(shm::FrameView(frame));
    }

    static int32_t day_epoch(int year, int month, int day) {
        return dztrader::Date::from_year_month_day(year, month, day).days_since_epoch();
    }

    drogon::HttpRequestPtr request(const std::map<std::string, std::string>& query = {}) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Get);
        req->setPath("/api/td/orders");
        for (const auto& [key, value] : query) {
            req->setParameter(key, value);
        }
        req->getAttributes()->insert("user_id", std::string("admin"));
        return req;
    }

    drogon::HttpResponsePtr invoke(const std::map<std::string, std::string>& query = {}) {
        drogon::HttpResponsePtr captured;
        ctrl_->get_orders(request(query),
                          [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
        return captured;
    }

    /// `GET /api/td/trades`（真 handler 直调，与 invoke 同型）。
    drogon::HttpResponsePtr invoke_trades(const std::map<std::string, std::string>& query = {}) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Get);
        req->setPath("/api/td/trades");
        for (const auto& [key, value] : query) {
            req->setParameter(key, value);
        }
        req->getAttributes()->insert("user_id", std::string("admin"));
        drogon::HttpResponsePtr captured;
        ctrl_->get_trades(req,
                          [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
        return captured;
    }

    /// `GET /api/td/positions`（真 handler 直调，与 invoke 同型）。
    drogon::HttpResponsePtr invoke_positions(const std::map<std::string, std::string>& query = {}) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Get);
        req->setPath("/api/td/positions");
        for (const auto& [key, value] : query) {
            req->setParameter(key, value);
        }
        req->getAttributes()->insert("user_id", std::string("admin"));
        drogon::HttpResponsePtr captured;
        ctrl_->get_positions(req,
                             [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
        return captured;
    }

    /// `GET /api/td/trading_accounts`（真 handler 直调，与 invoke 同型）。
    drogon::HttpResponsePtr invoke_trading_accounts(
        const std::map<std::string, std::string>& query = {}) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Get);
        req->setPath("/api/td/trading_accounts");
        for (const auto& [key, value] : query) {
            req->setParameter(key, value);
        }
        req->getAttributes()->insert("user_id", std::string("admin"));
        drogon::HttpResponsePtr captured;
        ctrl_->get_trading_accounts(
            req, [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
        return captured;
    }

    /// `GET /api/td/stats`：请求可带任意 query（handler 必须忽略全部参数）。
    drogon::HttpResponsePtr invoke_stats(const std::map<std::string, std::string>& query = {}) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Get);
        req->setPath("/api/td/stats");
        for (const auto& [key, value] : query) {
            req->setParameter(key, value);
        }
        req->getAttributes()->insert("user_id", std::string("admin"));
        drogon::HttpResponsePtr captured;
        ctrl_->get_stats(req,
                         [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
        return captured;
    }

    /// `GET /api/td/risk/stats`（真 handler 直调，与 invoke_stats 同型）。
    drogon::HttpResponsePtr invoke_risk_stats() {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Get);
        req->setPath("/api/td/risk/stats");
        req->getAttributes()->insert("user_id", std::string("admin"));
        drogon::HttpResponsePtr captured;
        ctrl_->get_risk_stats(
            req, [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
        return captured;
    }

    /// 喂一帧账户细状态（契约 td-status §2.1）：只填合规统计端点关心的字段。
    void feed_status(const std::string& account_id,
                     const std::string& date,
                     const std::optional<nlohmann::json>& compliance) {
        nlohmann::json payload = {{"account_id", account_id},
                                  {"state", "Ready"},
                                  {"date", date},
                                  {"login_time", "2026-12-04 08:45:32"},
                                  {"progress_desc", "ready"},
                                  {"progress_min", 0},
                                  {"progress_max", 10},
                                  {"progress_current", 10},
                                  {"last_error", nullptr},
                                  {"ext", nlohmann::json::object()}};
        if (compliance.has_value()) {
            payload["ext"]["compliance"] = *compliance;
        }
        status_domain_->on_rtn_td_status(account_id, payload);
    }

    /// 五个计数器的 JSON 形状（契约 td-status §2.3）。
    static nlohmann::json counters(int order_count,
                                   int cancel_count,
                                   int dup_open = 0,
                                   int dup_close = 0,
                                   int dup_cancel = 0) {
        return {{"order_count", order_count},
                {"cancel_count", cancel_count},
                {"duplicate_open_count", dup_open},
                {"duplicate_close_count", dup_close},
                {"duplicate_cancel_count", dup_cancel}};
    }

    static nlohmann::json body_of(const drogon::HttpResponsePtr& resp) {
        return nlohmann::json::parse(resp->getBody());
    }
};

TEST_F(TdDataControllerTest, ReturnsEnvelopeWithItemsForOnlineAccounts) {
    create_db();
    insert_order("ACC1", 1, 32400);
    ready("ACC1", day_epoch(2026, 10, 9));

    const auto resp = invoke();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body["available"].get<bool>());
    EXPECT_EQ(body["trading_day"].get<std::string>(), "20261009");
    ASSERT_EQ(body["online_accounts"].size(), 1U);
    EXPECT_EQ(body["online_accounts"][0].get<std::string>(), "ACC1");
    ASSERT_EQ(body["items"].size(), 1U);
    EXPECT_EQ(body["items"][0]["order_id"].get<int64_t>(), 1);
    EXPECT_TRUE(body["next_cursor"].is_null());
}

TEST_F(TdDataControllerTest, Returns400OnInvalidParameters) {
    create_db();
    ready("ACC1", day_epoch(2026, 10, 9));
    const std::map<std::string, std::map<std::string, std::string>> bad_cases = {
        {"limit zero", {{"limit", "0"}}},
        {"limit too large", {{"limit", "1001"}}},
        {"limit non numeric", {{"limit", "abc"}}},
        {"malformed cursor", {{"cursor", "not-a-cursor"}}},
    };
    for (const auto& [label, query] : bad_cases) {
        const auto resp = invoke(query);
        ASSERT_NE(resp, nullptr) << label;
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest) << label;
        EXPECT_EQ(body_of(resp).value("error", ""), "bad request") << label;
    }
}

TEST_F(TdDataControllerTest, Returns400WhenCursorScopeChanged) {
    create_db();
    for (int i = 0; i < 3; ++i) {
        insert_order("ACC1", 1 + i, 32400 + i);
    }
    ready("ACC1", day_epoch(2026, 10, 9));
    const auto first = invoke({{"limit", "1"}});
    ASSERT_NE(first, nullptr);
    ASSERT_EQ(first->getStatusCode(), drogon::k200OK);
    const auto cursor = body_of(first)["next_cursor"].get<std::string>();

    // accounts 作用域变化：游标作废（契约 rest §2.9.2）
    const auto resp = invoke({{"limit", "1"}, {"cursor", cursor}, {"accounts", "OTHER"}});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
    EXPECT_EQ(body_of(resp).value("error", ""), "bad request");
}

TEST_F(TdDataControllerTest, DegradesTo200WithReasonWhenDatabaseMissing) {
    ready("ACC1", day_epoch(2026, 10, 9));
    const auto resp = invoke();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_FALSE(body.value("available", true));
    EXPECT_EQ(body.value("reason", ""), "not_found");
    EXPECT_FALSE(body.contains("items"));
}

TEST_F(TdDataControllerTest, EmptyItemsWhenNoOnlineAccounts) {
    create_db();
    insert_order("ACC1", 1, 32400);
    // 无 ACCOUNT_STATUS → 无在线账户
    const auto resp = invoke();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body.value("available", false));
    EXPECT_TRUE(body["trading_day"].is_null());
    EXPECT_TRUE(body["items"].empty());
    EXPECT_TRUE(body["next_cursor"].is_null());
}

TEST_F(TdDataControllerTest, DegradesInsteadOf5xxWhenNotWired) {
    // 装配缺失（domain/query 为空）：契约 §2.9.8 不上 5xx
    auto ctrl = std::make_shared<TdCtrl>(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    drogon::HttpResponsePtr captured;
    ctrl->get_orders(request(),
                     [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
    ASSERT_NE(captured, nullptr);
    EXPECT_EQ(captured->getStatusCode(), drogon::k200OK);
    EXPECT_FALSE(body_of(captured).value("available", true));
}

// ===== GET /api/td/stats（契约 rest §2.9.5）=====

TEST_F(TdDataControllerTest, StatsReturnsEnvelopeWithFourCounters) {
    create_db();
    // 三笔：未成交 5 手 / 全成 3 手 / 撤单 4 手。
    insert_order_row("ACC1", 1, DZ_ORDER_NOT_TRADED, 5, 0, 11);
    insert_order_row("ACC1", 2, DZ_ORDER_ALL_TRADED, 3, 3, 12);
    insert_order_row("ACC1", 3, DZ_ORDER_CANCELLED, 4, 0, 13);
    inject_stats_query();
    ready("ACC1", day_epoch(2026, 10, 9));

    const auto resp = invoke_stats();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body["available"].get<bool>());
    EXPECT_EQ(body["trading_day"].get<std::string>(), "20261009");
    ASSERT_EQ(body["online_accounts"].size(), 1U);
    EXPECT_EQ(body["online_accounts"][0].get<std::string>(), "ACC1");
    ASSERT_TRUE(body.contains("stats"));
    // 手算（契约 §2.9.5）：total = 3 笔 / 12 手（含撤单）；未成交 = 1 笔 / 5 手。
    EXPECT_EQ(body["stats"]["total_orders"].get<int64_t>(), 3);
    EXPECT_EQ(body["stats"]["total_volume"].get<int64_t>(), 12);
    EXPECT_EQ(body["stats"]["unfilled_orders"].get<int64_t>(), 1);
    EXPECT_EQ(body["stats"]["unfilled_volume"].get<int64_t>(), 5);
    // stats 不是列表：无 items / next_cursor。
    EXPECT_FALSE(body.contains("items"));
    EXPECT_FALSE(body.contains("next_cursor"));
    EXPECT_FALSE(body.contains("reason"));
}

TEST_F(TdDataControllerTest, StatsIgnoresAllQueryParameters) {
    create_db();
    insert_order_row("ACC1", 1, DZ_ORDER_NOT_TRADED, 5, 0, 11);
    insert_order_row("ACC2", 2, DZ_ORDER_NOT_TRADED, 2, 0, 12);
    inject_stats_query();
    ready("ACC1", day_epoch(2026, 10, 9));
    ready("ACC2", day_epoch(2026, 10, 9));

    // 契约 rest §2.9.5：stats 不接受 accounts/limit/cursor 过滤，且不校验参数（传了也不 400）。
    const auto plain = invoke_stats();
    ASSERT_NE(plain, nullptr);
    const auto filtered = invoke_stats(
        {{"accounts", "ACC1"}, {"limit", "0"}, {"cursor", "not-a-cursor"}, {"bogus", "x"}});
    ASSERT_NE(filtered, nullptr);
    EXPECT_EQ(filtered->getStatusCode(), drogon::k200OK);
    // 全局口径：带 accounts=ACC1 仍是两笔（与不带参数完全同值）。
    EXPECT_EQ(body_of(filtered), body_of(plain));
    EXPECT_EQ(body_of(filtered)["stats"]["total_orders"].get<int64_t>(), 2);
    EXPECT_EQ(body_of(filtered)["stats"]["total_volume"].get<int64_t>(), 7);
}

TEST_F(TdDataControllerTest, StatsReturnsNotReadyWhenQueryNotInjected) {
    // 未注入 TdStatsQuery：200 + 降级体（只有 available/reason），绝不 5xx。
    const auto resp = invoke_stats();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    ASSERT_EQ(body.size(), 2U);
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "not_ready");
    EXPECT_FALSE(body.contains("stats"));
    EXPECT_FALSE(body.contains("trading_day"));
    EXPECT_FALSE(body.contains("online_accounts"));
}

TEST_F(TdDataControllerTest, StatsReturnsNotReadyWhenDomainNotWired) {
    // 装配缺失（domain 为空）：200 降级而不是 5xx（契约 rest §2.9.8 精神）。
    auto ctrl = std::make_shared<TdCtrl>(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPath("/api/td/stats");
    drogon::HttpResponsePtr captured;
    ctrl->get_stats(req, [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
    ASSERT_NE(captured, nullptr);
    EXPECT_EQ(captured->getStatusCode(), drogon::k200OK);
    const auto body = body_of(captured);
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "not_ready");
}

TEST_F(TdDataControllerTest, StatsReflectsOfflineAndStaysReadyWithZeroCounters) {
    create_db();
    insert_order_row("ACC1", 1, DZ_ORDER_NOT_TRADED, 5, 0, 11);
    inject_stats_query();
    ready("ACC1", day_epoch(2026, 10, 9));
    EXPECT_EQ(body_of(invoke_stats())["stats"]["total_orders"].get<int64_t>(), 1);

    // 账户下线 → 在线集合变化触发重算：口径变空，但计数器仍 ready（不降级）。
    DzAccountStatus status{};
    dztrader::copy_string(status.account_id, "ACC1", true);
    status.state = DZ_ACCOUNT_OFFLINE;
    status.date = 0;
    alignas(8) std::byte frame[sizeof(DzFrameHeader) + sizeof(DzAccountStatus)];
    auto* header = reinterpret_cast<DzFrameHeader*>(frame);
    header->frame_size = static_cast<uint32_t>(sizeof(frame));
    header->frame_type = DZ_FRAME_ACCOUNT_STATUS;
    std::memcpy(frame + sizeof(DzFrameHeader), &status, sizeof(status));
    router_.dispatch(shm::FrameView(frame));

    const auto body = body_of(invoke_stats());
    EXPECT_TRUE(body["available"].get<bool>());
    EXPECT_TRUE(body["trading_day"].is_null());
    EXPECT_TRUE(body["online_accounts"].empty());
    EXPECT_EQ(body["stats"]["total_orders"].get<int64_t>(), 0);
    EXPECT_EQ(body["stats"]["unfilled_orders"].get<int64_t>(), 0);
}

TEST_F(TdDataControllerTest, StatsNotInjectedDoesNotAffectOrdersList) {
    create_db();
    insert_order("ACC1", 1, 32400);
    ready("ACC1", day_epoch(2026, 10, 9));
    // 未注入 TdStatsQuery：统计 not_ready，但委托列表端点完全不受影响。
    EXPECT_EQ(body_of(invoke_stats())["reason"].get<std::string>(), "not_ready");
    const auto resp = invoke();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body["available"].get<bool>());
    ASSERT_EQ(body["items"].size(), 1U);
}

// ===== GET /api/td/trades（契约 rest §2.9.1/§2.9.2/§2.9.3/§2.9.8）=====

TEST_F(TdDataControllerTest, TradesReturnsEnvelopeWithRowSchema) {
    create_db();
    insert_trade("ACC1", "0000000001", 32400, /*order_id=*/10231);
    ready("ACC1", day_epoch(2026, 10, 9));

    const auto resp = invoke_trades();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body["available"].get<bool>());
    EXPECT_EQ(body["trading_day"].get<std::string>(), "20261009");
    ASSERT_EQ(body["online_accounts"].size(), 1U);
    EXPECT_EQ(body["online_accounts"][0].get<std::string>(), "ACC1");
    ASSERT_EQ(body["items"].size(), 1U);
    const auto& row = body["items"][0];
    EXPECT_EQ(row["account_id"].get<std::string>(), "ACC1");
    EXPECT_EQ(row["date"].get<std::string>(), "20261009");
    EXPECT_EQ(row["trade_id"].get<std::string>(), "0000000001");
    EXPECT_EQ(row["order_id"].get<int64_t>(), 10231);
    EXPECT_EQ(row["direction"].get<std::string>(), "Long");
    EXPECT_EQ(row["position_effect"].get<std::string>(), "Open");
    EXPECT_EQ(row["time"].get<int>(), 32400);
    EXPECT_TRUE(row["sort_key"].is_string());
    EXPECT_TRUE(body["next_cursor"].is_null());
    // 契约 §2.9.3：成交行没有成交均价字段
    EXPECT_FALSE(row.contains("avg_price"));
}

TEST_F(TdDataControllerTest, TradesReturns400OnInvalidParameters) {
    create_db();
    ready("ACC1", day_epoch(2026, 10, 9));
    const std::map<std::string, std::map<std::string, std::string>> bad_cases = {
        {"limit zero", {{"limit", "0"}}},
        {"limit too large", {{"limit", "1001"}}},
        {"limit non numeric", {{"limit", "abc"}}},
        {"malformed cursor", {{"cursor", "not-a-cursor"}}},
    };
    for (const auto& [label, query] : bad_cases) {
        const auto resp = invoke_trades(query);
        ASSERT_NE(resp, nullptr) << label;
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest) << label;
        EXPECT_EQ(body_of(resp).value("error", ""), "bad request") << label;
    }
}

TEST_F(TdDataControllerTest, TradesReturns400WhenCursorScopeChanged) {
    create_db();
    for (int i = 0; i < 3; ++i) {
        insert_trade("ACC1", std::format("{:010d}", 1 + i), 32400 + i);
    }
    ready("ACC1", day_epoch(2026, 10, 9));
    const auto first = invoke_trades({{"limit", "1"}});
    ASSERT_NE(first, nullptr);
    ASSERT_EQ(first->getStatusCode(), drogon::k200OK);
    const auto cursor = body_of(first)["next_cursor"].get<std::string>();

    // accounts 作用域变化：游标作废（契约 rest §2.9.2）
    const auto resp = invoke_trades({{"limit", "1"}, {"cursor", cursor}, {"accounts", "OTHER"}});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
    EXPECT_EQ(body_of(resp).value("error", ""), "bad request");

    // 同一作用域 → 续页正常
    const auto second = invoke_trades({{"limit", "1"}, {"cursor", cursor}});
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(second->getStatusCode(), drogon::k200OK);
}

TEST_F(TdDataControllerTest, TradesDegradesTo200WithReasonWhenDatabaseMissing) {
    ready("ACC1", day_epoch(2026, 10, 9));
    const auto resp = invoke_trades();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_FALSE(body.value("available", true));
    EXPECT_EQ(body.value("reason", ""), "not_found");
    EXPECT_FALSE(body.contains("items"));
}

TEST_F(TdDataControllerTest, TradesEmptyItemsWhenNoOnlineAccounts) {
    create_db();
    insert_trade("ACC1", "0000000001", 32400);
    // 无 ACCOUNT_STATUS → 无在线账户
    const auto resp = invoke_trades();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body.value("available", false));
    EXPECT_TRUE(body["trading_day"].is_null());
    EXPECT_TRUE(body["items"].empty());
    EXPECT_TRUE(body["next_cursor"].is_null());
}

TEST_F(TdDataControllerTest, TradesDegradesInsteadOf5xxWhenNotWired) {
    auto ctrl =
        std::make_shared<TdCtrl>(nullptr, domain_, query_, nullptr, positions_query_, nullptr);
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPath("/api/td/trades");
    drogon::HttpResponsePtr captured;
    ctrl->get_trades(req, [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
    ASSERT_NE(captured, nullptr);
    EXPECT_EQ(captured->getStatusCode(), drogon::k200OK);
    EXPECT_FALSE(body_of(captured).value("available", true));
}

TEST_F(TdDataControllerTest, OrdersAndTradesEndpointsAreIndependent) {
    create_db();
    insert_order("ACC1", 7, 32400);
    insert_trade("ACC1", "0000000001", 32401, /*order_id=*/7);
    ready("ACC1", day_epoch(2026, 10, 9));

    // 两个端点各自返回自己的行，互不影响（同一库、同一在线集合）。
    const auto orders = body_of(invoke());
    const auto trades = body_of(invoke_trades());
    ASSERT_EQ(orders["items"].size(), 1U);
    ASSERT_EQ(trades["items"].size(), 1U);
    EXPECT_TRUE(orders["items"][0].contains("order_id"));
    EXPECT_TRUE(orders["items"][0].contains("avg_price"));
    EXPECT_FALSE(trades["items"][0].contains("avg_price"));
    EXPECT_EQ(trades["items"][0]["order_id"].get<int64_t>(), 7);
    // 委托游标不能用于成交端点（端点参与游标作用域，契约 §2.9.2）
    for (int i = 0; i < 3; ++i) {
        insert_order("ACC1", 100 + i, 32500 + i);
    }
    const auto orders_page = body_of(invoke({{"limit", "1"}}));
    ASSERT_FALSE(orders_page["next_cursor"].is_null());
    const auto cross =
        invoke_trades({{"limit", "1"}, {"cursor", orders_page["next_cursor"].get<std::string>()}});
    ASSERT_NE(cross, nullptr);
    EXPECT_EQ(cross->getStatusCode(), drogon::k400BadRequest);
}

// ===== GET /api/td/positions（契约 rest §2.9.1/§2.9.2/§2.9.4/§2.9.8）=====

TEST_F(TdDataControllerTest, PositionsExcludeOfflineAccounts) {
    create_db();
    // ACC2 从不 Ready（离线 / 已登出 / 已删除），库里有持仓行但实时列表不返回它
    // （ADR 0079 决策 2 / 契约 §2.9.1）。
    insert_position("ACC1", "rb2601", 2, 1);
    insert_position("ACC2", "rb2610", 3, 2);
    ready("ACC1", day_epoch(2026, 10, 9));

    const auto resp = invoke_positions();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body["available"].get<bool>());
    ASSERT_EQ(body["items"].size(), 1U);
    EXPECT_EQ(body["items"][0]["account_id"].get<std::string>(), "ACC1");
}

TEST_F(TdDataControllerTest, PositionsRowHasNoSortKeyAndCarriesAnchorDate) {
    create_db();
    insert_position("ACC1", "rb2601", 2, 7);
    ready("ACC1", day_epoch(2026, 10, 9));

    const auto body = body_of(invoke_positions());
    ASSERT_EQ(body["items"].size(), 1U);
    const auto& row = body["items"][0];
    EXPECT_EQ(row["account_id"].get<std::string>(), "ACC1");
    EXPECT_EQ(row["instrument_id"].get<std::string>(), "rb2601");
    EXPECT_EQ(row["date"].get<std::string>(), "20261009") << "row date is the account anchor day";
    EXPECT_EQ(row["direction"].get<std::string>(), "Long");
    EXPECT_EQ(row["volume"].get<int>(), 2);
    EXPECT_EQ(row["seq"].get<uint64_t>(), 7U);
    EXPECT_FALSE(row.contains("sort_key")) << "positions have no time-ordered sort key";
}

TEST_F(TdDataControllerTest, PositionsReturns400OnInvalidParameters) {
    create_db();
    insert_position("ACC1", "rb2601", 2, 1);
    ready("ACC1", day_epoch(2026, 10, 9));
    const std::map<std::string, std::map<std::string, std::string>> bad_cases = {
        {"limit zero", {{"limit", "0"}}},
        {"limit too large", {{"limit", "1001"}}},
        {"malformed cursor", {{"cursor", "not-a-cursor"}}},
    };
    for (const auto& [label, query] : bad_cases) {
        const auto resp = invoke_positions(query);
        ASSERT_NE(resp, nullptr) << label;
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest) << label;
        EXPECT_EQ(body_of(resp).value("error", ""), "bad request") << label;
    }
}

TEST_F(TdDataControllerTest, PositionsDegradesTo200WhenDatabaseMissing) {
    ready("ACC1", day_epoch(2026, 10, 9));
    const auto resp = invoke_positions();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "not_found");
    EXPECT_FALSE(body.contains("items"));
}

TEST_F(TdDataControllerTest, PositionsWithoutWiredQueryDegradesInsteadOf5xx) {
    // 装配缺失（测试/异常装配）：读端点不上 5xx（契约 rest §2.9.8）——持仓的 contract
    // 与委托/成交同型，用 query_failed 表达。
    auto ctrl = std::make_shared<TdCtrl>(nullptr, domain_, query_, trades_query_, nullptr, nullptr);
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPath("/api/td/positions");
    drogon::HttpResponsePtr captured;
    ctrl->get_positions(req, [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
    ASSERT_NE(captured, nullptr);
    EXPECT_EQ(captured->getStatusCode(), drogon::k200OK);
    const auto body = body_of(captured);
    EXPECT_FALSE(body.value("available", true));
    EXPECT_EQ(body.value("reason", ""), "query_failed");
}

TEST_F(TdDataControllerTest, PositionsCursorIsRejectedByOrdersEndpoint) {
    create_db();
    for (int i = 0; i < 3; ++i) {
        insert_position("ACC1", std::format("rb260{}", i), 2, static_cast<uint64_t>(i + 1));
    }
    ready("ACC1", day_epoch(2026, 10, 9));
    const auto page = body_of(invoke_positions({{"limit", "1"}}));
    ASSERT_FALSE(page["next_cursor"].is_null());

    // 持仓游标拿到委托端点 → 作用域不符 → 400（契约 rest §2.9.2）。
    const auto cross = invoke({{"limit", "1"}, {"cursor", page["next_cursor"].get<std::string>()}});
    ASSERT_NE(cross, nullptr);
    EXPECT_EQ(cross->getStatusCode(), drogon::k400BadRequest);
}

// ===== GET /api/td/trading_accounts（契约 rest §2.9.1/§2.9.2/§2.9.4/§2.9.8）=====

TEST_F(TdDataControllerTest, TradingAccountsReturnsOnlyOnlineAccountsWithHasDataFlag) {
    create_db();
    insert_trading_account({.account_id = "ACC1", .date = "20261009", .seq = 5});
    insert_trading_account({.account_id = "ACC2", .date = "20261008", .seq = 3});
    // ACC3 在线但还没有任何行 → 仍要有一行 has_data:false 占位（契约 §2.9.4）。
    ready("ACC1", day_epoch(2026, 10, 9));
    ready("ACC3", day_epoch(2026, 10, 9));

    const auto resp = invoke_trading_accounts();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body["available"].get<bool>());
    EXPECT_EQ(body["trading_day"].get<std::string>(), "20261009");
    EXPECT_TRUE(body["next_cursor"].is_null()) << "fund endpoint never paginates";
    // 只有在线账户（ACC1 / ACC3）各一行；离线 ACC2 的历史资金行不出现（ADR 0079 决策 2）。
    ASSERT_EQ(body["items"].size(), 2U);
    EXPECT_EQ(body["items"][0]["account_id"].get<std::string>(), "ACC1");
    EXPECT_EQ(body["items"][1]["account_id"].get<std::string>(), "ACC3");

    const auto& no_data = body["items"][1];
    EXPECT_FALSE(no_data["has_data"].get<bool>());
    EXPECT_TRUE(no_data["date"].is_null());
    EXPECT_TRUE(no_data["balance"].is_null());
}

TEST_F(TdDataControllerTest, TradingAccountsRowUsesAnchorDayAndIgnoresLimitAndCursor) {
    create_db();
    insert_trading_account({.account_id = "ACC1", .date = "20261008", .balance = 100.0, .seq = 2});
    insert_trading_account({.account_id = "ACC1", .date = "20261009", .balance = 200.0, .seq = 7});
    ready("ACC1", day_epoch(2026, 10, 9));

    // 资金端点不分页：limit/cursor 被忽略（契约 §2.9.2），非法值也不 400。
    const auto resp = invoke_trading_accounts({{"limit", "0"}, {"cursor", "nonsense"}});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    ASSERT_EQ(body["items"].size(), 1U);
    const auto& row = body["items"][0];
    EXPECT_EQ(row["date"].get<std::string>(), "20261009");
    EXPECT_DOUBLE_EQ(row["balance"].get<double>(), 200.0);
    EXPECT_EQ(row["seq"].get<uint64_t>(), 7U);
    EXPECT_FALSE(row.contains("sort_key"));
}

TEST_F(TdDataControllerTest, TradingAccountsFiltersByAccountsParameter) {
    create_db();
    insert_trading_account({.account_id = "ACC1", .date = "20261009", .seq = 5});
    insert_trading_account({.account_id = "ACC2", .date = "20261009", .seq = 6});
    ready("ACC1", day_epoch(2026, 10, 9));
    ready("ACC2", day_epoch(2026, 10, 9));

    const auto body = body_of(invoke_trading_accounts({{"accounts", "ACC2"}}));
    ASSERT_EQ(body["items"].size(), 1U);
    EXPECT_EQ(body["items"][0]["account_id"].get<std::string>(), "ACC2");
}

TEST_F(TdDataControllerTest, TradingAccountsDegradesTo200WhenDatabaseMissing) {
    ready("ACC1", day_epoch(2026, 10, 9));
    const auto resp = invoke_trading_accounts();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "not_found");
    EXPECT_FALSE(body.contains("items"));
}

TEST_F(TdDataControllerTest, TradingAccountsWithoutWiredQueryDegradesInsteadOf5xx) {
    // 装配缺失（测试/异常装配）：读端点不上 5xx（契约 rest §2.9.8）。
    auto ctrl = std::make_shared<TdCtrl>(nullptr, domain_, query_, trades_query_, positions_query_,
                                         nullptr);
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPath("/api/td/trading_accounts");
    drogon::HttpResponsePtr captured;
    ctrl->get_trading_accounts(
        req, [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
    ASSERT_NE(captured, nullptr);
    EXPECT_EQ(captured->getStatusCode(), drogon::k200OK);
    const auto body = body_of(captured);
    EXPECT_FALSE(body.value("available", true));
    EXPECT_EQ(body.value("reason", ""), "query_failed");
}

// ============================================================================
// GET /api/td/risk/stats（契约 rest §2.9.14 / #585 / ADR 0070 决策 3）
// ============================================================================

TEST_F(TdDataControllerTest, RiskStatsReturnsNotReadyWhenStatusDomainNotWired) {
    // 装配缺失（status_domain 为空）：200 降级而不是 5xx（契约 rest §2.9.8 精神）。
    auto ctrl = std::make_shared<TdCtrl>(nullptr, domain_, nullptr, nullptr, nullptr, nullptr);
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPath("/api/td/risk/stats");
    drogon::HttpResponsePtr captured;
    ctrl->get_risk_stats(req,
                         [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
    ASSERT_NE(captured, nullptr);
    EXPECT_EQ(captured->getStatusCode(), drogon::k200OK);
    const auto body = body_of(captured);
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "not_ready");
}

TEST_F(TdDataControllerTest, RiskStatsWithoutStatusFramesReportsNoAccounts) {
    // 在线账户存在但从未收到状态帧：accounts 为空、totals 全 0 —— **不用 0 冒充数据**
    // （前端据 accounts 是否含该账户决定显示占位）。
    create_db();
    ready("ACC1", day_epoch(2026, 12, 4));
    const auto resp = invoke_risk_stats();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body["available"].get<bool>());
    EXPECT_EQ(body["trading_day"].get<std::string>(), "20261204");
    ASSERT_EQ(body["online_accounts"].size(), 1U);
    EXPECT_TRUE(body["accounts"].empty());
    EXPECT_EQ(body["totals"]["order_count"].get<int64_t>(), 0);
}

TEST_F(TdDataControllerTest, RiskStatsReportsPerAccountCountersAndTotals) {
    create_db();
    ready("ACC1", day_epoch(2026, 12, 4));
    ready("ACC2", day_epoch(2026, 12, 4));
    feed_status("ACC1", "20261204", counters(/*order=*/5, /*cancel=*/2, /*dup_open=*/1));
    feed_status("ACC2", "20261204",
                counters(/*order=*/3, /*cancel=*/1, /*dup_open=*/0, /*dup_close=*/0,
                         /*dup_cancel=*/2));

    const auto body = body_of(invoke_risk_stats());
    ASSERT_TRUE(body["available"].get<bool>());
    ASSERT_EQ(body["accounts"].size(), 2U);
    // 账户顺序 = online_accounts 顺序（即 account_id 升序，契约 rest §2.9.14 承诺）。
    EXPECT_EQ(body["accounts"][0]["account_id"].get<std::string>(), "ACC1");
    EXPECT_EQ(body["accounts"][0]["order_count"].get<int64_t>(), 5);
    EXPECT_EQ(body["accounts"][0]["cancel_count"].get<int64_t>(), 2);
    EXPECT_EQ(body["accounts"][0]["duplicate_open_count"].get<int64_t>(), 1);
    EXPECT_EQ(body["accounts"][1]["account_id"].get<std::string>(), "ACC2");
    EXPECT_EQ(body["accounts"][1]["duplicate_cancel_count"].get<int64_t>(), 2);
    // totals = 各账户求和（全在线账户口径）。
    EXPECT_EQ(body["totals"]["order_count"].get<int64_t>(), 8);
    EXPECT_EQ(body["totals"]["cancel_count"].get<int64_t>(), 3);
    EXPECT_EQ(body["totals"]["duplicate_open_count"].get<int64_t>(), 1);
    EXPECT_EQ(body["totals"]["duplicate_cancel_count"].get<int64_t>(), 2);
}

TEST_F(TdDataControllerTest, RiskStatsCoexistsWithParentOrderStats) {
    // AC「新增的合规计数器与现有委托计数器并存，两者数字不同时都能正确读出」：
    // /api/td/stats 的 total_orders 按父单计（这里 1 笔），合规统计按柜台报文计（这里 3 笔）。
    // 两个端点在同一个 dzweb 里并存、互不覆盖。
    create_db();
    insert_order_row("ACC1", 1, DZ_ORDER_NOT_TRADED, 5, 0, 11);  // 默认日期 20261009
    inject_stats_query();
    ready("ACC1", day_epoch(2026, 10, 9));
    feed_status("ACC1", "20261009", counters(/*order=*/3, /*cancel=*/2));

    EXPECT_EQ(body_of(invoke_stats())["stats"]["total_orders"].get<int64_t>(), 1);
    EXPECT_EQ(body_of(invoke_risk_stats())["totals"]["order_count"].get<int64_t>(), 3);
    EXPECT_EQ(body_of(invoke_risk_stats())["totals"]["cancel_count"].get<int64_t>(), 2);
}

TEST_F(TdDataControllerTest, RiskStatsSkipsStaleTradingDayStatus) {
    // 状态帧 date 是**会话交易日**：与当前交易日不一致（上一交易日残留）→ 不计入，
    // 否则会把昨天的计数当成今天的。同一声明里再放一个当日账户，证明 totals 只算当日。
    create_db();
    ready("ACC1", day_epoch(2026, 12, 4));
    ready("ACC2", day_epoch(2026, 12, 4));
    feed_status("ACC1", "20261203", counters(/*order=*/9, /*cancel=*/9));
    feed_status("ACC2", "20261204", counters(/*order=*/2, /*cancel=*/1));

    const auto body = body_of(invoke_risk_stats());
    ASSERT_EQ(body["accounts"].size(), 1U);
    EXPECT_EQ(body["accounts"][0]["account_id"].get<std::string>(), "ACC2");
    EXPECT_EQ(body["totals"]["order_count"].get<int64_t>(), 2);
}

TEST_F(TdDataControllerTest, RiskStatsSkipsStatusWithoutComplianceCounters) {
    // 老网关（#585 之前）的状态帧没有 ext.compliance：不伪造 0，账户不出现在 accounts 里。
    create_db();
    ready("ACC1", day_epoch(2026, 12, 4));
    feed_status("ACC1", "20261204", std::nullopt);

    const auto body = body_of(invoke_risk_stats());
    EXPECT_TRUE(body["accounts"].empty());
}

TEST_F(TdDataControllerTest, RiskStatsIgnoresQueryParameters) {
    // 与 §2.9.5 同口径：口径固定，不接受 accounts/limit/cursor（传了也不 400）。
    // 两个在线账户 + 只传 accounts=ACC1：若实现真的按参数过滤，会少一个账户（可证伪）。
    create_db();
    ready("ACC1", day_epoch(2026, 12, 4));
    ready("ACC2", day_epoch(2026, 12, 4));
    feed_status("ACC1", "20261204", counters(/*order=*/1, /*cancel=*/0));
    feed_status("ACC2", "20261204", counters(/*order=*/4, /*cancel=*/2));
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPath("/api/td/risk/stats");
    req->setParameter("accounts", "ACC1");
    req->setParameter("limit", "1");
    req->getAttributes()->insert("user_id", std::string("admin"));
    drogon::HttpResponsePtr captured;
    ctrl_->get_risk_stats(req,
                          [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
    ASSERT_NE(captured, nullptr);
    EXPECT_EQ(captured->getStatusCode(), drogon::k200OK);
    const auto body = body_of(captured);
    EXPECT_EQ(body["accounts"].size(), 2U) << "accounts query parameter must be ignored";
    EXPECT_EQ(body["totals"]["order_count"].get<int64_t>(), 5);
}

TEST_F(TdDataControllerTest, RiskStatsNotReadyWhenDomainNotWired) {
    // 装配缺失（domain 为空、status_domain 在）：200 降级而不是 5xx。
    auto ctrl = std::make_shared<TdCtrl>(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                                         nullptr, nullptr, nullptr, nullptr, status_domain_);
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPath("/api/td/risk/stats");
    drogon::HttpResponsePtr captured;
    ctrl->get_risk_stats(req,
                         [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
    ASSERT_NE(captured, nullptr);
    const auto body = body_of(captured);
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "not_ready");
}

// ===== 历史直查：date 参数（契约 rest §2.9.1/§2.9.2）=====

TEST_F(TdDataControllerTest, HistoryDateReturnsRequestedDayWithoutOnlineAccounts) {
    create_db();
    // 只有离线 / 已删除账户在该日的数据（账户从不在线）：历史模式仍必须查库。
    insert_order_on_day("ACC_GONE", "20261008", 7, 32400);

    const auto resp = invoke({{"date", "20261008"}});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body["available"].get<bool>());
    EXPECT_EQ(body["trading_day"].get<std::string>(), "20261008");
    EXPECT_TRUE(body["online_accounts"].empty());
    ASSERT_EQ(body["items"].size(), 1U);
    EXPECT_EQ(body["items"][0]["date"].get<std::string>(), "20261008");
    EXPECT_EQ(body["items"][0]["account_id"].get<std::string>(), "ACC_GONE");
}

TEST_F(TdDataControllerTest, HistoryDateBadRequestOnAllFourListEndpoints) {
    create_db();
    // 契约 rest §2.9.2：非 8 位数字 / 非真实日历日 → 400（与 limit/cursor 同档）。
    for (const char* bad : {"2026-11-03", "2026113", "20261301", "20261309", "abcd"}) {
        const std::map<std::string, std::string> query = {{"date", bad}};
        EXPECT_EQ(invoke(query)->getStatusCode(), drogon::k400BadRequest) << "orders " << bad;
        EXPECT_EQ(invoke_trades(query)->getStatusCode(), drogon::k400BadRequest)
            << "trades " << bad;
        EXPECT_EQ(invoke_positions(query)->getStatusCode(), drogon::k400BadRequest)
            << "positions " << bad;
        EXPECT_EQ(invoke_trading_accounts(query)->getStatusCode(), drogon::k400BadRequest)
            << "funds " << bad;
    }
}

TEST_F(TdDataControllerTest, HistoryCursorFromOtherDateIsRejected) {
    create_db();
    for (int i = 0; i < 3; ++i) {
        insert_order_on_day("ACC1", "20261008", 1 + i, 32400 + i);
    }
    const auto first = invoke({{"date", "20261008"}, {"limit", "1"}});
    ASSERT_NE(first, nullptr);
    ASSERT_EQ(first->getStatusCode(), drogon::k200OK);
    const auto cursor = body_of(first)["next_cursor"].get<std::string>();
    // 同一 date + 同一 accounts：游标有效。
    EXPECT_EQ(invoke({{"date", "20261008"}, {"limit", "1"}, {"cursor", cursor}})->getStatusCode(),
              drogon::k200OK);
    // 跨 date：作用域变化 → 400（契约 §2.9.2：必须从首页重拉）。
    EXPECT_EQ(invoke({{"date", "20261009"}, {"limit", "1"}, {"cursor", cursor}})->getStatusCode(),
              drogon::k400BadRequest);
    // 历史游标拿到实时模式：作用域不同 → 400。
    ready("ACC1", day_epoch(2026, 10, 9));
    EXPECT_EQ(invoke({{"limit", "1"}, {"cursor", cursor}})->getStatusCode(),
              drogon::k400BadRequest);
}

TEST_F(TdDataControllerTest, TradesAndPositionsRejectCursorFromOtherDate) {
    create_db();
    insert_trade("ACC1", "T1", 32400, 1, "20261008");
    insert_trade("ACC1", "T2", 32401, 1, "20261008");
    const auto trades_first = invoke_trades({{"date", "20261008"}, {"limit", "1"}});
    ASSERT_NE(trades_first, nullptr);
    ASSERT_EQ(trades_first->getStatusCode(), drogon::k200OK);
    const auto trades_cursor = body_of(trades_first)["next_cursor"].get<std::string>();
    EXPECT_EQ(invoke_trades({{"date", "20261009"}, {"limit", "1"}, {"cursor", trades_cursor}})
                  ->getStatusCode(),
              drogon::k400BadRequest);

    insert_position("ACC1", "rb2601", 2, 1, "20261008");
    insert_position("ACC1", "cu2601", 2, 2, "20261008");
    const auto pos_first = invoke_positions({{"date", "20261008"}, {"limit", "1"}});
    ASSERT_NE(pos_first, nullptr);
    ASSERT_EQ(pos_first->getStatusCode(), drogon::k200OK);
    const auto pos_cursor = body_of(pos_first)["next_cursor"].get<std::string>();
    EXPECT_EQ(invoke_positions({{"date", "20261009"}, {"limit", "1"}, {"cursor", pos_cursor}})
                  ->getStatusCode(),
              drogon::k400BadRequest);
}

// ===== 历史直查辅助端点（契约 rest §2.9.16）=====

TEST_F(TdDataControllerTest, HistoryDaysListsDistinctDaysDescendingWithCurrentTradingDay) {
    create_db();
    insert_order_on_day("ACC1", "20261008", 1, 32400);
    insert_order_on_day("ACC1", "20261009", 2, 32400);
    insert_trade("ACC1", "T1", 32400, 1, "20261007");
    ready("ACC1", day_epoch(2026, 10, 9));

    const auto resp = invoke_history_days();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body["available"].get<bool>());
    EXPECT_EQ(body["trading_day"].get<std::string>(), "20261009");
    EXPECT_EQ(body["days"], (nlohmann::json{"20261009", "20261008", "20261007"}));
}

TEST_F(TdDataControllerTest, HistoryDaysDegradesWhenDatabaseMissing) {
    // 未建库：200 + available:false + not_found（不上 5xx，契约 §2.9.8）。
    const auto resp = invoke_history_days();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "not_found");
    // 降级体只有 available/reason 两键（§2.9.8），不携带历史端点字段。
    EXPECT_FALSE(body.contains("trading_day"));
    EXPECT_FALSE(body.contains("days"));
}

TEST_F(TdDataControllerTest, HistoryAccountsMarksDeletedAndCarriesRegistryName) {
    create_db();
    insert_order_on_day("ACC1", "20261009", 1, 32400);
    insert_trade("ACC_GONE", "T1", 32400, 1, "20261008");
    wire_registry(
        {{.account_id = "ACC1", .gateway = "dztd_ctp", .account_name = "主账户", .enabled = true}});

    const auto resp = invoke_history_accounts();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body["available"].get<bool>());
    ASSERT_EQ(body["accounts"].size(), 2U);
    // 升序：ACC1 < ACC_GONE
    EXPECT_EQ(body["accounts"][0]["account_id"].get<std::string>(), "ACC1");
    EXPECT_EQ(body["accounts"][0]["account_name"].get<std::string>(), "主账户");
    EXPECT_FALSE(body["accounts"][0]["deleted"].get<bool>());
    EXPECT_EQ(body["accounts"][1]["account_id"].get<std::string>(), "ACC_GONE");
    EXPECT_EQ(body["accounts"][1]["account_name"].get<std::string>(), "");
    EXPECT_TRUE(body["accounts"][1]["deleted"].get<bool>());
}

TEST_F(TdDataControllerTest, HistoryAccountsDegradesWithoutRegistry) {
    create_db();
    insert_order_on_day("ACC1", "20261009", 1, 32400);
    // 默认 fixture registry = nullptr：`deleted` 不可信 → available:false + no_gateway_snapshot。
    const auto resp = invoke_history_accounts();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "no_gateway_snapshot");
    EXPECT_FALSE(body.contains("accounts"));
}

TEST_F(TdDataControllerTest, HistoryAccountsDegradesWhenRegistryNotReady) {
    create_db();
    insert_order_on_day("ACC1", "20261009", 1, 32400);
    // 注册表已装配但未收到任何配置帧 / 未恢复条目：available()==false → 同一原因码。
    registry_ = std::make_shared<TdAccountRegistry>();
    ctrl_ = std::make_shared<TdCtrl>(nullptr, domain_, query_, trades_query_, positions_query_,
                                     trading_accounts_query_, registry_);
    const auto body = body_of(invoke_history_accounts());
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "no_gateway_snapshot");
}

TEST_F(TdDataControllerTest, HistoryAccountsDegradesWhenDatabaseMissing) {
    wire_registry(
        {{.account_id = "ACC1", .gateway = "dztd_ctp", .account_name = "主账户", .enabled = true}});
    const auto body = body_of(invoke_history_accounts());
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "not_found");
}

TEST_F(TdDataControllerTest, HistoryEndpointsDegradeWhenOrdersQueryNotWired) {
    // 装配缺失（交易库路径来源 = 委托查询对象）：200 降级 query_failed，不 5xx。
    auto ctrl = std::make_shared<TdCtrl>(nullptr, domain_, nullptr, nullptr, nullptr, nullptr);
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    drogon::HttpResponsePtr captured;
    ctrl->get_history_days(req,
                           [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
    ASSERT_NE(captured, nullptr);
    EXPECT_EQ(captured->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(body_of(captured)["reason"].get<std::string>(), "query_failed");

    captured.reset();
    ctrl->get_history_accounts(
        req, [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
    ASSERT_NE(captured, nullptr);
    EXPECT_EQ(captured->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(body_of(captured)["reason"].get<std::string>(), "query_failed");
}

/// 批量资金刷新（契约 rest §2.9.11「全部账户入口」）的独立 fixture：不复用读端点 fixture 的
/// 交易库装配（本端点不读库），用真 SHM 通道 + 真域服务 + 真注册表断言「写帧数 /
/// requested / skipped」与预检失败不写帧。
class TdRefreshAllControllerTest : public ::testing::Test {
protected:
    dztrader::test::ReadyShmFixture shm_;
    FrameRouter router_{[](std::function<void()> f) { f(); }};
    NullBroadcaster ws_;
    FakeDataChangeNotifier notifier_;
    std::shared_ptr<TdDomainService> domain_;
    std::shared_ptr<TdAccountRegistry> registry_;
    std::shared_ptr<ProcessMirror> process_mirror_;
    std::shared_ptr<ShmWriter> shm_writer_;
    std::shared_ptr<TdCtrl> ctrl_;

    void SetUp() override {
        domain_ = std::make_shared<TdDomainService>(router_, ws_, notifier_);
        registry_ = std::make_shared<TdAccountRegistry>();
        process_mirror_ = std::make_shared<ProcessMirror>();
        rebuild_ctrl();
    }

    void TearDown() override {
        ctrl_.reset();
        shm_writer_.reset();
        process_mirror_.reset();
        registry_.reset();
        domain_.reset();
    }

    /// 用当前依赖重建 Ctrl（用例中途替换 writer / 撤掉 registry 时用）。
    void rebuild_ctrl() {
        shm_writer_ = std::make_shared<ShmWriter>(shm_.writer);
        ctrl_ = std::make_shared<TdCtrl>(/*repo=*/nullptr, domain_, /*orders=*/nullptr,
                                         /*trades=*/nullptr, /*positions=*/nullptr,
                                         /*trading_accounts=*/nullptr, registry_, process_mirror_,
                                         shm_writer_);
    }

    /// 账户写进注册表（等价收到配置帧，契约 td-config §5；共享播种函数见
    /// td_write_endpoint_fixture.h）。同一网关的整组 reconcile 会覆盖旧条目，多账户用例按
    /// 不同网关各播种一次。
    void seed_account(const std::string& gateway, const std::string& account_id) {
        dztrader::test::seed_td_registry_account(*registry_, gateway, account_id);
    }

    /// 账户 Ready（在线集合来源，契约 rest §2.9.1）。
    void mark_ready(const std::string& account_id) {
        dztrader::test::mark_td_account_ready(*domain_, account_id);
    }

    /// 任意已认证用户（非 admin）请求：认证由 JWT advice 层负责，这里只注入 user_id。
    drogon::HttpResponsePtr invoke_refresh_all() {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Post);
        req->setPath("/api/td/trading_accounts/refresh_all");
        req->getAttributes()->insert("user_id", std::string("regular"));
        drogon::HttpResponsePtr captured;
        ctrl_->refresh_all_trading_accounts(
            req, [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
        return captured;
    }

    /// 收集通道里全部 `DZ_FRAME_TD_REFRESH_REQ` 帧的 payload：`capture_ext_frame` 每次只排到
    /// 第一个匹配帧，多帧必须循环调用到 `found == false`。
    std::vector<nlohmann::json> captured_refresh_payloads() {
        std::vector<nlohmann::json> payloads;
        for (auto frame = shm_.capture_ext_frame(DZ_FRAME_TD_REFRESH_REQ); frame.found;
             frame = shm_.capture_ext_frame(DZ_FRAME_TD_REFRESH_REQ)) {
            payloads.push_back(frame.payload);
        }
        return payloads;
    }

    static nlohmann::json parse_body(const drogon::HttpResponsePtr& resp) {
        return nlohmann::json::parse(resp->getBody());
    }
};

TEST_F(TdRefreshAllControllerTest, DispatchesFrameForEachOnlineAccountAndCountsSkippedOffline) {
    // 3 个已配置账户：2 个在线、1 个离线（同网关整组 reconcile 会互相覆盖 → 按网关分开播种）。
    seed_account("dztd_ctp_a", "acc_a");
    seed_account("dztd_ctp_b", "acc_b");
    seed_account("dztd_ctp_c", "acc_offline");
    mark_ready("acc_a");
    mark_ready("acc_b");

    const auto resp = invoke_refresh_all();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    EXPECT_EQ(body, (nlohmann::json{{"ok", true}, {"requested", 2}, {"skipped", 1}}));
    // 成功路径不带 `failed` 键（契约 §2.9.11：只有部分写帧失败才出现）。
    EXPECT_FALSE(body.contains("failed"));

    // 每个在线账户各一帧；顺序 = 在线集合（按 account_id 升序）。
    const auto payloads = captured_refresh_payloads();
    ASSERT_EQ(payloads.size(), 2U);
    EXPECT_EQ(payloads[0], (nlohmann::json{{"account_id", "acc_a"}, {"request_id", 0}}));
    EXPECT_EQ(payloads[1], (nlohmann::json{{"account_id", "acc_b"}, {"request_id", 0}}));
}

TEST_F(TdRefreshAllControllerTest, EmptyOnlineSetReturns200WithoutFrames) {
    // 只有已配置的离线账户：在线集合为空 → 200 requested:0，一帧不写（不是 4xx/5xx）。
    seed_account("dztd_ctp", "acc_offline");

    const auto resp = invoke_refresh_all();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"requested", 0}, {"skipped", 1}}));
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdRefreshAllControllerTest, RegistryNotAvailableCountsZeroSkippedInsteadOfGuessing) {
    // 注册表已装配但未收到配置帧（available=false）：配置集合不可信 → skipped 记 0（不猜测）。
    mark_ready("acc_a");

    const auto resp = invoke_refresh_all();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"requested", 1}, {"skipped", 0}}));
    const auto payloads = captured_refresh_payloads();
    ASSERT_EQ(payloads.size(), 1U);
    EXPECT_EQ(payloads[0], (nlohmann::json{{"account_id", "acc_a"}, {"request_id", 0}}));
}

TEST_F(TdRefreshAllControllerTest, RegistryNotWiredCountsZeroSkipped) {
    // 注册表未装配（nullptr）同样按 0 计，不是「所有账户都离线」。
    mark_ready("acc_a");
    registry_.reset();
    rebuild_ctrl();

    const auto resp = invoke_refresh_all();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"requested", 1}, {"skipped", 0}}));
    EXPECT_EQ(captured_refresh_payloads().size(), 1U);
}

TEST_F(TdRefreshAllControllerTest, DomainNotWiredReturns503AndWritesNoFrame) {
    // domain 未装配（装配故障）：503，不冒充「在线集合为空」的 200。
    ctrl_ = std::make_shared<TdCtrl>(/*repo=*/nullptr, /*domain=*/nullptr, /*orders=*/nullptr,
                                     /*trades=*/nullptr, /*positions=*/nullptr,
                                     /*trading_accounts=*/nullptr, registry_, process_mirror_,
                                     shm_writer_);

    const auto resp = invoke_refresh_all();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"error", "td domain unavailable"}}));
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdRefreshAllControllerTest, ShmWriterNotWiredReturns503AndWritesNoFrame) {
    mark_ready("acc_a");
    ctrl_ = std::make_shared<TdCtrl>(/*repo=*/nullptr, domain_, /*orders=*/nullptr,
                                     /*trades=*/nullptr, /*positions=*/nullptr,
                                     /*trading_accounts=*/nullptr, registry_, process_mirror_,
                                     /*shm_writer=*/nullptr);

    const auto resp = invoke_refresh_all();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"error", "shm writer not available"}}));
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdRefreshAllControllerTest, ShmWriterNotReadyReturns503) {
    mark_ready("acc_a");
    mark_ready("acc_b");
    // writer 已装配但底层 MultiWriter 为空（is_ready()==false）→ 写通道不可用，与单账户
    // 入口同一文案 503 shm writer not available（不进入写帧循环）。
    shm_writer_ = std::make_shared<ShmWriter>(std::shared_ptr<shm::MultiWriter>());
    ctrl_ = std::make_shared<TdCtrl>(/*repo=*/nullptr, domain_, /*orders=*/nullptr,
                                     /*trades=*/nullptr, /*positions=*/nullptr,
                                     /*trading_accounts=*/nullptr, registry_, process_mirror_,
                                     shm_writer_);

    const auto resp = invoke_refresh_all();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"error", "shm writer not available"}}));
    EXPECT_FALSE(shm_.has_any_frame());
}

}  // namespace
}  // namespace dztrader::webui
