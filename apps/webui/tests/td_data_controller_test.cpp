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
#include "td_domain_service.h"
#include "td_market_db_fixture.h"
#include "td_orders_query.h"
#include "td_positions_query.h"
#include "td_position_row_writer.h"
#include "td_trading_accounts_query.h"
#include "td_stats_query.h"
#include "td_trade_row_writer.h"
#include "td_trades_query.h"
#include "td_transfer_serial_row_writer.h"
#include "td_transfers_query.h"
#include "test_temp_dir.h"
#include "td_order_row_writer.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <dztrader/date_time/date.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/structs.h>
#include <dztrader/tdstore/trade_db.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <cstddef>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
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
    std::shared_ptr<TdTransfersQuery> transfers_query_;
    std::shared_ptr<TdPositionsQuery> positions_query_;
    std::shared_ptr<TdTradingAccountsQuery> trading_accounts_query_;
    /// 账户注册表（历史 accounts 端点的 `deleted` / `account_name` 来源；#792 起同时是
    /// 持仓/资金实时列表的账户范围来源。默认 nullptr = 未装配 → 历史端点降级
    /// no_gateway_snapshot、持仓/资金范围回退在线集合）。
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
        transfers_query_ = std::make_shared<TdTransfersQuery>(paths, 200);
        positions_query_ = std::make_shared<TdPositionsQuery>(paths, 200);
        trading_accounts_query_ =
            std::make_shared<TdTradingAccountsQuery>([this]() { return db_path_; }, 200);
        // 读端点不需要 Repository（认证在 JWT advice 层）；nullptr 与生产许可一致。
        status_domain_ = std::make_shared<TdStatusDomainService>(mirror_, ws_);
        ctrl_ =
            std::make_shared<TdCtrl>(nullptr, domain_, query_, trades_query_, positions_query_,
                                     trading_accounts_query_, /*registry=*/nullptr,
                                     /*process_mirror=*/nullptr, /*shm_writer=*/nullptr,
                                     /*order_id_meta=*/nullptr, status_domain_, transfers_query_);
    }

    void TearDown() override {
        ctrl_.reset();
        registry_.reset();
        status_domain_.reset();
        trading_accounts_query_.reset();
        positions_query_.reset();
        transfers_query_.reset();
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
                          dztrader::OrderStatus status,
                          int volume,
                          int volume_traded,
                          uint64_t seq) {
        dztrader::test::TdOrderRowSeed seed;
        seed.account_id = account_id;
        seed.order_id = order_id;
        seed.status = static_cast<int>(status);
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

    /// 一条转账流水（真 schema；列清单来自共享夹具 `td_transfer_serial_row_writer.h`）。
    void insert_transfer(const std::string& account_id,
                         const std::string& serial_key,
                         int32_t time_sec,
                         double amount = 10000.0,
                         const std::string& direction = "in",
                         const std::string& status = "valid",
                         const std::string& date = "20261009",
                         const std::string& ext = "{}") {
        dztrader::test::TdTransferSerialRowSeed seed;
        seed.account_id = account_id;
        seed.date = date;
        seed.time = time_sec;
        seed.direction = direction;
        seed.amount = amount;
        seed.status = status;
        seed.serial_key = serial_key;
        seed.ext = ext;
        const std::string error = dztrader::test::insert_td_transfer_serial_row(db_path_, seed);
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

    /// 一条结算单归档行（#739 的 `settlement_statements` 表；本文件只测读端点，写入路径由
    /// 归档侧用例覆盖）。参数绑定直插：列清单只取端点消费的 account_id/date/content。
    void insert_settlement_statement(const std::string& account_id,
                                     const std::string& date,
                                     const std::string& content) {
        ASSERT_TRUE(std::filesystem::exists(db_path_)) << "create_db() must run first";
        SQLite::Database db(db_path_, SQLite::OPEN_READWRITE);
        SQLite::Statement stmt(db,
                               "INSERT INTO settlement_statements"
                               " (account_id, date, content, seq, gateway)"
                               " VALUES (?, ?, ?, 0, 'dztd_ctp')");
        stmt.bind(1, account_id);
        stmt.bind(2, date);
        stmt.bind(3, content);
        stmt.exec();
    }

    /// 把 trade.db 的 `PRAGMA user_version` 改成不匹配值（构造「交易库不可读」降级用例）。
    void set_db_schema_version(int version) {
        SQLite::Database db(db_path_, SQLite::OPEN_READWRITE);
        db.exec(std::format("PRAGMA user_version = {}", version));
    }

    /// 装配账户注册表（历史 accounts 端点用例 + #792 持仓/资金范围用例），并重建 ctrl。
    ///
    /// @param accounts 注册表条目：按条目自带的 `gateway` 分组后**整组** reconcile
    ///        （注册表是「按网关整组覆盖」的配置投影，不能逐账户拼）。#792 起持仓/资金读
    ///        它的（已被 `main` 按已注册网关 prune 的）投影作为实时范围。
    void wire_registry(std::vector<TdAccountRegistryEntry> accounts) {
        registry_ = std::make_shared<TdAccountRegistry>();
        registry_->note_config_frame_received();
        std::map<std::string, std::vector<TdAccountRegistryEntry>> by_gateway;
        for (TdAccountRegistryEntry& account : accounts) {
            by_gateway[account.gateway].push_back(std::move(account));
        }
        for (auto& [gateway, rows] : by_gateway) {
            ASSERT_TRUE(registry_->reconcile_gateway(gateway, rows)) << gateway;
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

    /// `GET /api/td/settlement_statements`（真 handler 直调；#739）。
    drogon::HttpResponsePtr invoke_settlement(
        const std::map<std::string, std::string>& query = {}) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Get);
        req->setPath("/api/td/settlement_statements");
        for (const auto& [key, value] : query) {
            req->setParameter(key, value);
        }
        req->getAttributes()->insert("user_id", std::string("admin"));
        drogon::HttpResponsePtr captured;
        ctrl_->get_settlement_statements(
            req, [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
        return captured;
    }

    void ready(const std::string& account_id, int32_t date) {
        dztrader::AccountStatus status{};
        dztrader::copy_string(status.account_id, account_id.c_str(), true);
        status.state = dztrader::AccountState::Ready;
        status.date = dztrader::Date{date};
        alignas(8) std::byte frame[sizeof(dztrader::FrameHeader) + sizeof(dztrader::AccountStatus)];
        auto* header = reinterpret_cast<dztrader::FrameHeader*>(frame);
        header->frame_size = static_cast<uint32_t>(sizeof(frame));
        header->frame_type = dztrader::FRAME_ACCOUNT_STATUS;
        std::memcpy(frame + sizeof(dztrader::FrameHeader), &status, sizeof(status));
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

    /// `GET /api/td/transfers`（真 handler 直调，与 invoke_trades 同型）。
    drogon::HttpResponsePtr invoke_transfers(const std::map<std::string, std::string>& query = {}) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Get);
        req->setPath("/api/td/transfers");
        for (const auto& [key, value] : query) {
            req->setParameter(key, value);
        }
        req->getAttributes()->insert("user_id", std::string("admin"));
        drogon::HttpResponsePtr captured;
        ctrl_->get_transfers(req,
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
        {"unknown sort key", {{"sort", "bogus"}}},
        {"internal sort key", {{"sort", "sort_key"}}},
        {"invalid sort dir", {{"sort", "price"}, {"dir", "ASC"}}},
        {"invalid dir without sort", {{"dir", "up"}}},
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
    insert_order_row("ACC1", 1, dztrader::OrderStatus::NotTraded, 5, 0, 11);
    insert_order_row("ACC1", 2, dztrader::OrderStatus::AllTraded, 3, 3, 12);
    insert_order_row("ACC1", 3, dztrader::OrderStatus::Cancelled, 4, 0, 13);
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
    insert_order_row("ACC1", 1, dztrader::OrderStatus::NotTraded, 5, 0, 11);
    insert_order_row("ACC2", 2, dztrader::OrderStatus::NotTraded, 2, 0, 12);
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
    insert_order_row("ACC1", 1, dztrader::OrderStatus::NotTraded, 5, 0, 11);
    inject_stats_query();
    ready("ACC1", day_epoch(2026, 10, 9));
    EXPECT_EQ(body_of(invoke_stats())["stats"]["total_orders"].get<int64_t>(), 1);

    // 账户下线 → 在线集合变化触发重算：口径变空，但计数器仍 ready（不降级）。
    dztrader::AccountStatus status{};
    dztrader::copy_string(status.account_id, "ACC1", true);
    status.state = dztrader::AccountState::Offline;
    status.date = dztrader::Date::INVALID;
    alignas(8) std::byte frame[sizeof(dztrader::FrameHeader) + sizeof(dztrader::AccountStatus)];
    auto* header = reinterpret_cast<dztrader::FrameHeader*>(frame);
    header->frame_size = static_cast<uint32_t>(sizeof(frame));
    header->frame_type = dztrader::FRAME_ACCOUNT_STATUS;
    std::memcpy(frame + sizeof(dztrader::FrameHeader), &status, sizeof(status));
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
        {"unknown sort key", {{"sort", "bogus"}}},
        {"sort key absent from trades whitelist", {{"sort", "avg_price"}}},
        {"invalid sort dir", {{"sort", "price"}, {"dir", "ASC"}}},
        {"invalid dir without sort", {{"dir", "up"}}},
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

TEST_F(TdDataControllerTest, PositionsIncludeDashboardScopeAccountsEvenWhenOffline) {
    create_db();
    // ACC2 从不 Ready（已登出 / 网关进程未运行），但仍在账户注册表里 → 仪表盘账户范围包含
    // 它，持仓行必须返回（#792 / ADR 0079 Amend：与交易账户页同源；登出不再清行）。
    insert_position("ACC1", "rb2601", 2, 1);
    insert_position("ACC2", "rb2610", 3, 2);
    ready("ACC1", day_epoch(2026, 10, 9));
    // 注册表可用 + 进程镜像未装配 → 范围 = 注册表全部账户（不做进程求交）。
    wire_registry(
        {{.account_id = "ACC1", .gateway = "dztd_ctp", .account_name = "", .enabled = true},
         {.account_id = "ACC2", .gateway = "dztd_ctp", .account_name = "", .enabled = true}});

    const auto resp = invoke_positions();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body["available"].get<bool>());
    ASSERT_EQ(body["items"].size(), 2U) << "dashboard scope accounts keep their rows";
    std::set<std::string> accounts;
    for (const auto& item : body["items"]) {
        accounts.insert(item["account_id"].get<std::string>());
    }
    EXPECT_EQ(accounts, (std::set<std::string>{"ACC1", "ACC2"}));
    // 信封 online_accounts 仍是 Ready 集合（契约 §2.9.2 字段语义不变）。
    EXPECT_EQ(body["online_accounts"], nlohmann::json::array({"ACC1"}));
}

TEST_F(TdDataControllerTest, PositionsScopeUsesPrunedRegistryProjection) {
    create_db();
    // #792 的范围 = 账户注册表投影（∪ 配置镜像），「与已注册交易网关进程求交」由 `main` 在
    // RTN_PROCESS_CONFIG 全量帧到达时 prune 注册表完成（契约 td-config §5）——端点只读投影，
    // 不在请求路径上重做求交。这里直接模拟 main 的 prune：dztd_tts 被移除后其账户消失。
    insert_position("ACC1", "rb2601", 2, 1);
    insert_position("ACC2", "rb2610", 3, 2);
    // 故意不让任何账户 Ready：证明范围不是在线集合（在线集合为空 → 若用旧口径 items 为空）。
    wire_registry(
        {{.account_id = "ACC1", .gateway = "dztd_ctp", .account_name = "", .enabled = true},
         {.account_id = "ACC2", .gateway = "dztd_tts", .account_name = "", .enabled = true}});
    // 移除 dztd_tts：`main` 的 prune 只保留仍在 RTN_PROCESS_CONFIG 里的 dztd_* 网关。
    registry_->prune_gateways_not_in({"dztd_ctp"});

    const auto body = body_of(invoke_positions());
    EXPECT_TRUE(body["available"].get<bool>());
    ASSERT_EQ(body["items"].size(), 1U) << "pruned gateway accounts leave the realtime scope";
    EXPECT_EQ(body["items"][0]["account_id"].get<std::string>(), "ACC1");
    EXPECT_TRUE(body["online_accounts"].empty());
}

TEST_F(TdDataControllerTest, PositionsFallBackToOnlineAccountsWhenRegistryUnavailable) {
    create_db();
    // 注册表已装配但不可信（未收到配置帧、启动也没有恢复条目 → available()==false）：
    // 空投影不得宣告「没有账户」，范围回退在线（Ready）集合。
    insert_position("ACC1", "rb2601", 2, 1);
    insert_position("ACC2", "rb2610", 3, 2);
    ready("ACC1", day_epoch(2026, 10, 9));
    registry_ = std::make_shared<TdAccountRegistry>();  // available() == false
    ctrl_ = std::make_shared<TdCtrl>(nullptr, domain_, query_, trades_query_, positions_query_,
                                     trading_accounts_query_, registry_);

    const auto body = body_of(invoke_positions());
    EXPECT_TRUE(body["available"].get<bool>());
    ASSERT_EQ(body["items"].size(), 1U) << "the untrusted registry must not empty the list";
    EXPECT_EQ(body["items"][0]["account_id"].get<std::string>(), "ACC1");
    EXPECT_EQ(body["online_accounts"], nlohmann::json::array({"ACC1"}));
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

TEST_F(TdDataControllerTest, TradingAccountsCoversDashboardScopeWithHasDataFlag) {
    create_db();
    insert_trading_account({.account_id = "ACC1", .date = "20261009", .seq = 5});
    insert_trading_account({.account_id = "ACC2", .date = "20261008", .seq = 3});
    // ACC3 在范围内但还没有任何行 → 仍要有一行 has_data:false 占位（契约 §2.9.4）。
    ready("ACC1", day_epoch(2026, 10, 9));
    // #792：范围 = 仪表盘账户范围（注册表账户都在，ACC2 / ACC3 未登录也算）。
    wire_registry(
        {{.account_id = "ACC1", .gateway = "dztd_ctp", .account_name = "", .enabled = true},
         {.account_id = "ACC2", .gateway = "dztd_ctp", .account_name = "", .enabled = true},
         {.account_id = "ACC3", .gateway = "dztd_ctp", .account_name = "", .enabled = true}});

    const auto resp = invoke_trading_accounts();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body["available"].get<bool>());
    EXPECT_EQ(body["trading_day"].get<std::string>(), "20261009");
    EXPECT_TRUE(body["next_cursor"].is_null()) << "fund endpoint never paginates";
    // 范围内三个账户各一行（行序 = account_id 升序）；离线 ACC2 的真实资金行照常返回。
    ASSERT_EQ(body["items"].size(), 3U);
    EXPECT_EQ(body["items"][0]["account_id"].get<std::string>(), "ACC1");
    EXPECT_EQ(body["items"][1]["account_id"].get<std::string>(), "ACC2");
    EXPECT_EQ(body["items"][2]["account_id"].get<std::string>(), "ACC3");
    // 信封 online_accounts 仍是 Ready 集合。
    EXPECT_EQ(body["online_accounts"], nlohmann::json::array({"ACC1"}));

    const auto& offline = body["items"][1];
    EXPECT_TRUE(offline["has_data"].get<bool>()) << "offline account rows stay visible";
    EXPECT_EQ(offline["date"].get<std::string>(), "20261008");

    const auto& no_data = body["items"][2];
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
    insert_order_row("ACC1", 1, dztrader::OrderStatus::NotTraded, 5, 0, 11);  // 默认日期 20261009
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
    // #935：只有转账流水的交易日也进入历史 days。
    insert_transfer("ACC1", "K1", 32400, 100.0, "in", "valid", "20261006");
    ready("ACC1", day_epoch(2026, 10, 9));

    const auto resp = invoke_history_days();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body["available"].get<bool>());
    EXPECT_EQ(body["trading_day"].get<std::string>(), "20261009");
    EXPECT_EQ(body["days"], (nlohmann::json{"20261009", "20261008", "20261007", "20261006"}));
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
    // #935：只在转账流水表出现的账户也进入历史 accounts，并按注册表标注已删除。
    insert_transfer("ACC_T", "K1", 32400, 100.0, "in", "valid", "20261006");
    wire_registry(
        {{.account_id = "ACC1", .gateway = "dztd_ctp", .account_name = "主账户", .enabled = true}});

    const auto resp = invoke_history_accounts();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body["available"].get<bool>());
    ASSERT_EQ(body["accounts"].size(), 3U);
    // 升序：ACC1 < ACC_GONE < ACC_T
    EXPECT_EQ(body["accounts"][0]["account_id"].get<std::string>(), "ACC1");
    EXPECT_EQ(body["accounts"][0]["account_name"].get<std::string>(), "主账户");
    EXPECT_FALSE(body["accounts"][0]["deleted"].get<bool>());
    EXPECT_EQ(body["accounts"][1]["account_id"].get<std::string>(), "ACC_GONE");
    EXPECT_EQ(body["accounts"][1]["account_name"].get<std::string>(), "");
    EXPECT_TRUE(body["accounts"][1]["deleted"].get<bool>());
    EXPECT_EQ(body["accounts"][2]["account_id"].get<std::string>(), "ACC_T");
    EXPECT_EQ(body["accounts"][2]["account_name"].get<std::string>(), "");
    EXPECT_TRUE(body["accounts"][2]["deleted"].get<bool>());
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

// ===== GET /api/td/settlement_statements（#739 新增；契约 rest §2.9.17）=====

TEST_F(TdDataControllerTest, SettlementStatementsReturnsArchivedContentVerbatim) {
    create_db();
    // 原文含中文 / 换行 / 行内空格 / 末尾换行：期望值逐字手写，验证「不 JSON 包装、
    // 不做解析/结构化、不换行归一」（#739 端点契约）。
    const std::string content =
        "结算单\n"
        "客户号: 000001  交易日: 20261008\n"
        "  rb2601  买开  2 手  成交价 3500.00\n";
    insert_settlement_statement("ACC1", "20261008", content);
    insert_settlement_statement("ACC1", "20261009", "另一日的结算单");

    const auto resp = invoke_settlement({{"account_id", "ACC1"}, {"date", "20261008"}});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(resp->getContentType(), drogon::CT_TEXT_PLAIN);
    EXPECT_EQ(resp->contentTypeString(), "text/plain; charset=utf-8");
    EXPECT_EQ(std::string(resp->getBody()), content);
}

TEST_F(TdDataControllerTest, SettlementStatementsDefaultsToLatestRecordedDate) {
    create_db();
    // 先插较早、后插较晚：若实现漏了 `ORDER BY date DESC`（按 rowid / 插入序取第一行），
    // 会返回较早那日 → 本断言失败。日期文本 "YYYYMMDD" 的字典序 = 时间序。
    insert_settlement_statement("ACC1", "20261008", "较早一日 20261008");
    insert_settlement_statement("ACC1", "20261009", "最新一日 20261009");

    const auto resp = invoke_settlement({{"account_id", "ACC1"}});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(std::string(resp->getBody()), "最新一日 20261009");

    // 空串 date 等价缺省（端点契约）：与不传完全同值。
    const auto empty_date = invoke_settlement({{"account_id", "ACC1"}, {"date", ""}});
    ASSERT_NE(empty_date, nullptr);
    EXPECT_EQ(empty_date->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(std::string(empty_date->getBody()), "最新一日 20261009");
}

TEST_F(TdDataControllerTest, SettlementStatementsReturns404WithoutRecordForAccountOrDate) {
    create_db();
    insert_settlement_statement("ACC1", "20261008", "只有 20261008 有归档");

    // 该账户任何交易日都没有归档。
    const auto unknown_account = invoke_settlement({{"account_id", "ACC_GONE"}});
    ASSERT_NE(unknown_account, nullptr);
    EXPECT_EQ(unknown_account->getStatusCode(), drogon::k404NotFound);
    EXPECT_EQ(body_of(unknown_account), (nlohmann::json{{"error", "not found"}}));

    // 库可读、账户有归档，但请求的交易日没有：同样是 404，不是 §2.9.8 降级体。
    const auto other_date = invoke_settlement({{"account_id", "ACC1"}, {"date", "20261009"}});
    ASSERT_NE(other_date, nullptr);
    EXPECT_EQ(other_date->getStatusCode(), drogon::k404NotFound);
    EXPECT_EQ(body_of(other_date), (nlohmann::json{{"error", "not found"}}));
}

TEST_F(TdDataControllerTest, SettlementStatementsReturns400OnMissingAccountIdOrInvalidDate) {
    create_db();
    const std::map<std::string, std::map<std::string, std::string>> bad_cases = {
        {"missing account_id", {}},
        {"empty account_id", {{"account_id", ""}}},
        {"missing account_id with date", {{"date", "20261008"}}},
        {"date with dashes", {{"account_id", "ACC1"}, {"date", "2026-11-03"}}},
        {"calendar invalid", {{"account_id", "ACC1"}, {"date", "20261301"}}},
        {"short date", {{"account_id", "ACC1"}, {"date", "2026113"}}},
    };
    for (const auto& [label, query] : bad_cases) {
        const auto resp = invoke_settlement(query);
        ASSERT_NE(resp, nullptr) << label;
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest) << label;
        EXPECT_EQ(body_of(resp), (nlohmann::json{{"error", "bad request"}})) << label;
    }
}

TEST_F(TdDataControllerTest, SettlementStatementsIsolatesAccounts) {
    create_db();
    insert_settlement_statement("ACC_B", "20261008", "ACC_B 的 20261008 结算单");
    insert_settlement_statement("ACC_A", "20261009", "ACC_A 的 20261009 结算单");

    // A 在 20261008 没有归档（该日只有 B 的）→ 404，不得串账户返回 B 的原文。
    const auto cross_date = invoke_settlement({{"account_id", "ACC_A"}, {"date", "20261008"}});
    ASSERT_NE(cross_date, nullptr);
    EXPECT_EQ(cross_date->getStatusCode(), drogon::k404NotFound);

    // 缺省 date 的「最近一日」也只在本账户范围内：B 的 20261008 不能顶替 A 的 20261009。
    const auto latest_a = invoke_settlement({{"account_id", "ACC_A"}});
    ASSERT_NE(latest_a, nullptr);
    EXPECT_EQ(std::string(latest_a->getBody()), "ACC_A 的 20261009 结算单");
    const auto latest_b = invoke_settlement({{"account_id", "ACC_B"}});
    ASSERT_NE(latest_b, nullptr);
    EXPECT_EQ(std::string(latest_b->getBody()), "ACC_B 的 20261008 结算单");
}

TEST_F(TdDataControllerTest, SettlementStatementsDegradesTo200WhenDatabaseUnreadable) {
    create_db();
    insert_settlement_statement("ACC1", "20261008", "结算单");
    set_db_schema_version(99);  // 版本不符 = 交易库不可读（§2.9.8 schema_mismatch）

    const auto resp = invoke_settlement({{"account_id", "ACC1"}});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    // 降级体只有 available/reason 两键（§2.9.8）：不得混入原文或其它信封字段。
    ASSERT_EQ(body.size(), 2U);
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "schema_mismatch");
}

TEST_F(TdDataControllerTest, SettlementStatementsDegradesWhenDatabaseMissing) {
    // 未建库：200 降级 not_found（与其它读端点同款，不 5xx）。
    const auto resp = invoke_settlement({{"account_id", "ACC1"}});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    ASSERT_EQ(body.size(), 2U);
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "not_found");
}

TEST_F(TdDataControllerTest, SettlementStatementsWithoutWiredQueryDegradesInsteadOf5xx) {
    // 装配缺失（交易库路径来源 = 委托查询对象为空）：200 降级 query_failed，不 5xx。
    auto ctrl = std::make_shared<TdCtrl>(nullptr, domain_, nullptr, nullptr, nullptr, nullptr);
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPath("/api/td/settlement_statements");
    req->setParameter("account_id", "ACC1");
    drogon::HttpResponsePtr captured;
    ctrl->get_settlement_statements(
        req, [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
    ASSERT_NE(captured, nullptr);
    EXPECT_EQ(captured->getStatusCode(), drogon::k200OK);
    const auto body = body_of(captured);
    ASSERT_EQ(body.size(), 2U);
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "query_failed");
}

// ===== GET /api/td/transfers（契约 rest §2.9.20）=====

TEST_F(TdDataControllerTest, TransfersReturnsEnvelopeWithRowSchema) {
    create_db();
    insert_transfer("ACC1", "K1", 34200, /*amount=*/12345.67, /*direction=*/"out",
                    /*status=*/"reversed", /*date=*/"20261009",
                    /*ext=*/R"({"bank_account":"6222","bank_password":"secret"})");
    ready("ACC1", day_epoch(2026, 10, 9));

    const auto resp = invoke_transfers();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body["available"].get<bool>());
    EXPECT_EQ(body["trading_day"].get<std::string>(), "20261009");
    EXPECT_EQ(body["online_accounts"], nlohmann::json::array({"ACC1"}));
    ASSERT_EQ(body["items"].size(), 1U);
    const auto& row = body["items"][0];
    EXPECT_EQ(row["account_id"].get<std::string>(), "ACC1");
    EXPECT_EQ(row["date"].get<std::string>(), "20261009");
    EXPECT_EQ(row["time"].get<int>(), 34200);
    EXPECT_EQ(row["direction"].get<std::string>(), "out");
    EXPECT_DOUBLE_EQ(row["amount"].get<double>(), 12345.67);
    EXPECT_EQ(row["status"].get<std::string>(), "reversed");
    EXPECT_EQ(row["ext"]["bank_account"].get<std::string>(), "6222");
    EXPECT_FALSE(row["ext"].contains("bank_password"));
    for (const char* key : {"gateway", "serial_key", "sort_key", "seq"}) {
        EXPECT_FALSE(row.contains(key)) << key;
    }
    EXPECT_TRUE(body["next_cursor"].is_null());
    EXPECT_FALSE(body.contains("market_reason"));
    EXPECT_EQ(body.dump().find("password"), std::string::npos);
    EXPECT_EQ(body.dump().find("secret"), std::string::npos);
}

TEST_F(TdDataControllerTest, TransfersDefaultDateComesFromDomainCurrentTradingDay) {
    create_db();
    insert_transfer("ACC1", "K1", 32400, 100.0, "in", "valid", "20261008");
    insert_transfer("ACC1", "K2", 32401, 200.0, "in", "valid", "20261009");
    ready("ACC1", day_epoch(2026, 10, 9));

    const auto current = body_of(invoke_transfers());
    EXPECT_EQ(current["trading_day"].get<std::string>(), "20261009");
    ASSERT_EQ(current["items"].size(), 1U);
    EXPECT_EQ(current["items"][0]["date"].get<std::string>(), "20261009");

    const auto historical = body_of(invoke_transfers({{"date", "20261008"}}));
    EXPECT_EQ(historical["trading_day"].get<std::string>(), "20261008");
    ASSERT_EQ(historical["items"].size(), 1U);
    EXPECT_EQ(historical["items"][0]["date"].get<std::string>(), "20261008");
    EXPECT_EQ(historical["online_accounts"], nlohmann::json::array({"ACC1"}));
}

TEST_F(TdDataControllerTest, TransfersHistoricalDateWorksWithoutOnlineAccounts) {
    create_db();
    insert_transfer("ACC_GONE", "K1", 32400, 100.0, "in", "valid", "20261008");
    // 无 ACCOUNT_STATUS → 无在线账户：历史直查仍查库
    const auto resp = invoke_transfers({{"date", "20261008"}});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_TRUE(body["available"].get<bool>());
    EXPECT_EQ(body["trading_day"].get<std::string>(), "20261008");
    EXPECT_TRUE(body["online_accounts"].empty());
    ASSERT_EQ(body["items"].size(), 1U);
    EXPECT_EQ(body["items"][0]["account_id"].get<std::string>(), "ACC_GONE");
}

TEST_F(TdDataControllerTest, TransfersReturns400OnInvalidParameters) {
    create_db();
    ready("ACC1", day_epoch(2026, 10, 9));
    const std::map<std::string, std::map<std::string, std::string>> bad_cases = {
        {"limit zero", {{"limit", "0"}}},
        {"limit too large", {{"limit", "1001"}}},
        {"limit non numeric", {{"limit", "abc"}}},
        {"malformed cursor", {{"cursor", "not-a-cursor"}}},
        {"invalid date", {{"date", "20261301"}}},
        {"unknown sort key", {{"sort", "bogus"}}},
        {"password ext sort key", {{"sort", "ext.password"}}},
        {"internal sort key", {{"sort", "serial_key"}}},
        {"invalid sort dir", {{"sort", "amount"}, {"dir", "DESC"}}},
        {"invalid dir without sort", {{"dir", "up"}}},
    };
    for (const auto& [label, query] : bad_cases) {
        const auto resp = invoke_transfers(query);
        ASSERT_NE(resp, nullptr) << label;
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest) << label;
        EXPECT_EQ(body_of(resp).value("error", ""), "bad request") << label;
    }
}

TEST_F(TdDataControllerTest, TransfersReturns400WhenCursorScopeChanged) {
    create_db();
    for (int i = 0; i < 3; ++i) {
        insert_transfer("ACC1", std::format("K{}", i), 32400 + i);
    }
    ready("ACC1", day_epoch(2026, 10, 9));
    const auto first = invoke_transfers({{"limit", "1"}});
    ASSERT_NE(first, nullptr);
    ASSERT_EQ(first->getStatusCode(), drogon::k200OK);
    const auto cursor = body_of(first)["next_cursor"].get<std::string>();

    // accounts 作用域变化：游标作废（契约 rest §2.9.20）
    const auto resp = invoke_transfers({{"limit", "1"}, {"cursor", cursor}, {"accounts", "OTHER"}});
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
    EXPECT_EQ(body_of(resp).value("error", ""), "bad request");

    // 同一作用域 → 续页正常
    const auto second = invoke_transfers({{"limit", "1"}, {"cursor", cursor}});
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(second->getStatusCode(), drogon::k200OK);

    // 历史模式游标拿到缺省模式 → 400（日期口径不同）
    insert_transfer("ACC1", "H0", 32400, 100.0, "in", "valid", "20261008");
    insert_transfer("ACC1", "H1", 32401, 100.0, "in", "valid", "20261008");
    const auto hist = invoke_transfers({{"date", "20261008"}, {"limit", "1"}});
    ASSERT_NE(hist, nullptr);
    ASSERT_EQ(hist->getStatusCode(), drogon::k200OK);
    const auto hist_cursor = body_of(hist)["next_cursor"].get<std::string>();
    const auto cross = invoke_transfers({{"limit", "1"}, {"cursor", hist_cursor}});
    ASSERT_NE(cross, nullptr);
    EXPECT_EQ(cross->getStatusCode(), drogon::k400BadRequest);
}

TEST_F(TdDataControllerTest, TransfersDegradesTo200WithReasonWhenDatabaseMissing) {
    ready("ACC1", day_epoch(2026, 10, 9));
    const auto resp = invoke_transfers();
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = body_of(resp);
    EXPECT_FALSE(body.value("available", true));
    EXPECT_EQ(body.value("reason", ""), "not_found");
    EXPECT_FALSE(body.contains("items"));
    EXPECT_FALSE(body.contains("market_reason"));
}

TEST_F(TdDataControllerTest, TransfersDegradesInsteadOf5xxWhenNotWired) {
    // 装配缺失（transfers 未注入）→ 200 降级 query_failed，不 5xx。
    auto ctrl = std::make_shared<TdCtrl>(nullptr, domain_, query_, nullptr, nullptr, nullptr);
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Get);
    req->setPath("/api/td/transfers");
    drogon::HttpResponsePtr captured;
    ctrl->get_transfers(req, [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
    ASSERT_NE(captured, nullptr);
    EXPECT_EQ(captured->getStatusCode(), drogon::k200OK);
    const auto body = body_of(captured);
    ASSERT_EQ(body.size(), 2U);
    EXPECT_FALSE(body["available"].get<bool>());
    EXPECT_EQ(body["reason"].get<std::string>(), "query_failed");
}

TEST_F(TdDataControllerTest, TransfersAccountsFilterSupportsDeletedAccount) {
    create_db();
    insert_transfer("ACC1", "K1", 32400, 100.0);
    insert_transfer("ACC_DELETED", "K2", 32401, 200.0);
    ready("ACC1", day_epoch(2026, 10, 9));

    // 显式 accounts 过滤已删除（不在线、不在注册表）账户 → 照常返回
    const auto selected = body_of(invoke_transfers({{"accounts", "ACC_DELETED"}}));
    ASSERT_EQ(selected["items"].size(), 1U);
    EXPECT_EQ(selected["items"][0]["account_id"].get<std::string>(), "ACC_DELETED");

    // 缺省 accounts = 全部账户（含已删除，不与在线集合求交）
    const auto all = body_of(invoke_transfers());
    EXPECT_EQ(all["items"].size(), 2U);
}

// ===== 行排序 sort / dir 的 controller 胶水（契约 rest §2.9.2）=====

TEST_F(TdDataControllerTest, OrdersSortedQueryOrdersRowsAndCursorIsBoundToSort) {
    create_db();
    for (int i = 0; i < 3; ++i) {
        insert_order("ACC1", 1 + i, 32400);
    }
    ready("ACC1", day_epoch(2026, 10, 9));
    const auto first = invoke({{"sort", "price"}, {"dir", "asc"}, {"limit", "2"}});
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first->getStatusCode(), drogon::k200OK);
    const auto first_body = body_of(first);
    ASSERT_EQ(first_body["items"].size(), 2U);
    // 同价时 tie-break 恒升序（order_id ASC），与默认序（order_id DESC）不同。
    EXPECT_EQ(first_body["items"][0]["order_id"].get<int64_t>(), 1);
    EXPECT_EQ(first_body["items"][1]["order_id"].get<int64_t>(), 2);
    ASSERT_FALSE(first_body["next_cursor"].is_null());
    const auto cursor = first_body["next_cursor"].get<std::string>();

    const auto cross =
        invoke({{"sort", "price"}, {"dir", "desc"}, {"limit", "2"}, {"cursor", cursor}});
    ASSERT_NE(cross, nullptr);
    EXPECT_EQ(cross->getStatusCode(), drogon::k400BadRequest);
    EXPECT_EQ(body_of(cross).value("error", ""), "bad request");

    const auto next =
        invoke({{"sort", "price"}, {"dir", "asc"}, {"limit", "2"}, {"cursor", cursor}});
    ASSERT_NE(next, nullptr);
    EXPECT_EQ(next->getStatusCode(), drogon::k200OK);
    const auto next_body = body_of(next);
    ASSERT_EQ(next_body["items"].size(), 1U);
    EXPECT_EQ(next_body["items"][0]["order_id"].get<int64_t>(), 3);
    EXPECT_TRUE(next_body["next_cursor"].is_null());
}

TEST_F(TdDataControllerTest, PositionsAndTradingAccountsIgnoreSortAndDir) {
    create_db();
    ready("ACC1", day_epoch(2026, 10, 9));
    const std::vector<std::map<std::string, std::string>> queries = {
        {{"sort", "bogus"}, {"dir", "up"}},
        {{"sort", "sort_key"}, {"dir", "ASC"}},
    };
    for (const auto& query : queries) {
        // 持仓 / 资金不在服务端排序范围：忽略 sort/dir，不校验、不 400（契约 rest §2.9.2）。
        const auto positions = invoke_positions(query);
        ASSERT_NE(positions, nullptr);
        EXPECT_EQ(positions->getStatusCode(), drogon::k200OK);
        const auto funds = invoke_trading_accounts(query);
        ASSERT_NE(funds, nullptr);
        EXPECT_EQ(funds->getStatusCode(), drogon::k200OK);
    }
}

}  // namespace
}  // namespace dztrader::webui
