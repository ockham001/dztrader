// TdApi 真实装配测试（#911；spec #905 用户故事 22–24 / AC「1–2 条经真实 TdSpi → 事件队列 →
// TdApi 公开边界的装配用例」）。
//
// 装配边界（全部走生产公开入口与真实通道帧，不新增任何 `TdApi` 测试方法）：
// - 事件通道：真实 `shm::ChannelMeta` / `MultiWriter` / `Reader`；入站用真实帧
//   `DZ_FRAME_TD_CONNECT` / `DZ_FRAME_TD_DISCONNECT` / `DZ_FRAME_TD_ORDER_REQ` /
//   `DZ_FRAME_SHUTDOWN`，出站断言真实写出的 `DZ_FRAME_TD_RTN_STATUS` /
//   `DZ_FRAME_ACCOUNT_STATUS` / `DZ_FRAME_ORDER_REPORT` / `DZ_FRAME_TRADE_REPORT` 帧。
// - 会话与回调：`TdApi` 走生产无工厂路径 → `AccountSession::open()` 调静态
//   `CThostFtdcTraderApi::CreateFtdcTraderApi`（链假期假 CTP 库）→ 真实 `TdSpi` 注册并
//   把回调事件 push 进共享 MPMC 队列 → `TdApi::run()` 的 `process_event` / `dispatch`
//   路由到 `AccountSession`。测试端经 `factory_backend()` 的请求记录与 `registered_spi`
//   验证生产 `open()` / `disconnect()`（`RegisterSpi` / `RegisterFront` / `Init` / `Release`）。
// - 本文件 2 条用例：① 连接 → 认证 → 登录 → 结算确认 → 查询链 → Ready → 断开（生产
//   `open()`/`disconnect()` 间接覆盖）；② 真实 `TD_ORDER_REQ` 帧经 `place_order` 出站到
//   假 CTP 库，真实 `TdSpi` 的 `OnRtnOrder`/`OnRtnTrade` 经队列与 `TdApi` 分发写出
//   `ORDER_REPORT`/`TRADE_REPORT` 帧并落库。
// - 线程与等待：`TdApi::run()` 是生产阻塞入口，用独立线程驱动；等待全部为有界条件等待 +
//   事件通道信号量唤醒（不使用 `sleep_for` 作同步）。

#include <gtest/gtest.h>

#include <cstdint>
#include <string>

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/core_struct.h>
#include <dztrader/data_type.h>
#include <dztrader/date_time/date.h>
#include <dztrader/struct.h>

#include "td_api_assembly_fixture.h"

namespace dztrader::ctp {
namespace {

using test::TdApiAssemblyFixture;

class TdApiAssemblyTest : public TdApiAssemblyFixture {};

TEST_F(TdApiAssemblyTest, ConnectLoginDisconnectCoverProductionOpenAndDisconnectThroughTdSpi) {
    // 生产 `open()` 间接覆盖：TD_CONNECT 帧 → TdApi::connect_account_by_id → AccountSession
    // 构造 → `open()` 经静态工厂创建假 API、GetApiVersion、RegisterSpi/RegisterFront/Init，
    // 随后登录链全部经真实 TdSpi 回调事件 + TdApi 主循环推进。
    ASSERT_TRUE(connect_and_login_to_ready())
        << "real TdSpi -> queue -> TdApi login chain must reach Ready (last state="
        << latest_td_state() << ")";

    // 请求记录/控制面字段由 TdApi 工作线程经假 CTP 库写入：读取时持后端锁（#911）。
    {
        auto guard = backend().lock();
        ASSERT_TRUE(backend().init_called) << "production open() must call Init()";
        ASSERT_NE(backend().registered_spi, nullptr)
            << "production open() must register the real TdSpi";
        ASSERT_EQ(backend().registered_fronts.size(), 1u);
        EXPECT_EQ(backend().registered_fronts.front(), std::string(kFrontendAddress));
        EXPECT_FALSE(backend().released);

        // 登录链的出站请求真的经过生产 `api_->Req*` 调用点（字段与请求号由假 CTP 库记录）。
        ASSERT_EQ(backend().authenticate_requests.size(), 1u);
        const auto& auth = backend().authenticate_requests.front();
        EXPECT_GT(auth.request_id, 0);
        EXPECT_EQ(std::string(auth.field.BrokerID), kBrokerId);
        EXPECT_EQ(std::string(auth.field.UserID), kAccountId);
        EXPECT_EQ(std::string(auth.field.AppID), "appid");
        EXPECT_EQ(std::string(auth.field.AuthCode), "authcode");

        ASSERT_EQ(backend().user_login_requests.size(), 1u);
        const auto& login = backend().user_login_requests.front();
        EXPECT_GT(login.request_id, auth.request_id);
        EXPECT_EQ(std::string(login.field.BrokerID), kBrokerId);
        EXPECT_EQ(std::string(login.field.UserID), kAccountId);
        EXPECT_EQ(std::string(login.field.Password), "secret");

        ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
        EXPECT_EQ(std::string(backend().settlement_confirm_requests.front().field.BrokerID),
                  kBrokerId);
        EXPECT_EQ(std::string(backend().settlement_confirm_requests.front().field.InvestorID),
                  kAccountId);
        ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
        ASSERT_EQ(backend().position_query_requests.size(), 1u);
        ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
        ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
        EXPECT_GT(backend().instrument_query_requests.front().request_id, login.request_id);
        EXPECT_GT(backend().settlement_info_query_requests.front().request_id, login.request_id);
    }

    // 状态机/三态/健康度帧走真实 TdApi 写帧路径：Ready + 登录交易日 + GetApiVersion 值
    // （TdSpi::OnRspUserLogin 解析 TradingDay 的路径也由 status.date 间接验证）。
    const auto status = latest_td_status();
    ASSERT_TRUE(status.has_value());
    EXPECT_EQ(status->value("account_id", std::string()), kAccountId);
    EXPECT_EQ(status->value("state", std::string()), "Ready");
    EXPECT_EQ(status->value("date", std::string()), kTradingDayText);
    EXPECT_EQ(status->at("ext").value("api_version", std::string()), kApiVersion)
        << "production open() must read GetApiVersion() from the fake CTP library";
    EXPECT_TRUE(has_ext_inst_frame(DZ_FRAME_NOTIFY_TD_CONNECTED, kAccountId));

    const int32_t expected_day =
        dztrader::Date::from_year_month_day(2026, 10, 9).days_since_epoch();
    bool saw_logging_in_account_status = false;
    bool saw_ready_account_status = false;
    for (const auto& frame : account_status_frames()) {
        if (std::string(frame.account_id) != kAccountId ||
            std::string(frame.gateway_name) != kGatewayName) {
            continue;
        }
        if (frame.state == DZ_ACCOUNT_LOGGING_IN) {
            saw_logging_in_account_status = true;
        }
        if (frame.state == DZ_ACCOUNT_READY) {
            saw_ready_account_status = true;
            EXPECT_EQ(frame.date, expected_day);
        }
    }
    EXPECT_TRUE(saw_logging_in_account_status) << "connect must push LoggingIn account status";
    EXPECT_TRUE(saw_ready_account_status);

    // 生产 `disconnect()` 间接覆盖：TD_DISCONNECT 帧 → disconnect_account_by_id →
    // AccountSession::disconnect()（RegisterSpi(nullptr) + Release）→ 推 Offline 终态。
    ASSERT_TRUE(write_disconnect_frame());
    ASSERT_TRUE(wait_until([this] {
        auto guard = backend().lock();
        return backend().released && backend().registered_spi == nullptr;
    })) << "disconnect must call RegisterSpi(nullptr) + Release";
    {
        auto guard = backend().lock();
        EXPECT_TRUE(backend().released);
        EXPECT_EQ(backend().registered_spi, nullptr);
    }
    ASSERT_TRUE(wait_until([this] { return latest_td_state() == "Idle"; }))
        << "disconnect must push Idle/Offline status";

    bool disconnected_offline = false;
    const auto statuses_after = account_status_frames();
    for (const auto& frame : statuses_after) {
        if (std::string(frame.account_id) == kAccountId) {
            disconnected_offline = (frame.state == DZ_ACCOUNT_OFFLINE);
        }
    }
    EXPECT_TRUE(disconnected_offline) << "last ACCOUNT_STATUS for the account must be Offline";
    EXPECT_EQ(latest_td_state(), "Idle");

    // 真实 DZ_FRAME_SHUTDOWN 帧结束生产主循环。
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, OrderFrameAndRealTdSpiReportsThroughTdApiWriteShmAndPersist) {
    ASSERT_TRUE(connect_and_login_to_ready())
        << "login chain must reach Ready before order flow (last state=" << latest_td_state()
        << ")";

    // 真实 TD_ORDER_REQ 事件通道帧 → TdApi::on_order_req → place_order → ReqOrderInsert。
    ASSERT_TRUE(write_order_req(test::make_order_req(9001, 1)));
    ASSERT_TRUE(wait_until([this] {
        auto guard = backend().lock();
        return backend().order_insert_requests.size() == 1;
    })) << "TD_ORDER_REQ frame must reach the real ReqOrderInsert call site";
    CThostFtdcInputOrderField input{};
    int request_id = 0;
    {
        auto guard = backend().lock();
        input = backend().order_insert_requests.front().field;
        request_id = backend().order_insert_requests.front().request_id;
    }
    EXPECT_GT(request_id, 0);
    EXPECT_EQ(std::string(input.BrokerID), kBrokerId);
    EXPECT_EQ(std::string(input.InvestorID), kAccountId);
    EXPECT_EQ(std::string(input.InstrumentID), "IF2506");
    EXPECT_EQ(std::string(input.ExchangeID), "CFFEX");
    EXPECT_EQ(input.VolumeTotalOriginal, 1);
    EXPECT_DOUBLE_EQ(input.LimitPrice, 3900.0);
    EXPECT_EQ(input.Direction, THOST_FTDC_D_Buy);
    EXPECT_EQ(input.CombOffsetFlag[0], THOST_FTDC_OF_Open);
    EXPECT_EQ(input.OrderPriceType, THOST_FTDC_OPT_LimitPrice);
    EXPECT_GT(std::string(input.OrderRef).size(), 0u);

    // 真实 TdSpi::OnRtnOrder → 事件队列 → TdApi::dispatch → on_rtn_order → 批量 flush 写出
    // ORDER_REPORT 帧（不经过 TestHarness）。
    CThostFtdcOrderField order =
        test::make_rtn_order_for_input(input, THOST_FTDC_OST_NoTradeQueueing, 0, "    900001");
    ASSERT_NE(spi(), nullptr);
    spi()->OnRtnOrder(&order);
    ASSERT_TRUE(wait_until([this] {
        for (const auto& report : order_report_frames()) {
            if (report.order_id == 9001) {
                return true;
            }
        }
        return false;
    })) << "real TdSpi::OnRtnOrder must produce an ORDER_REPORT frame through TdApi";
    {
        const auto orders = order_report_frames();
        bool matched = false;
        for (const auto& report : orders) {
            if (report.order_id != 9001) {
                continue;
            }
            matched = true;
            EXPECT_EQ(std::string(report.account_id), kAccountId);
            EXPECT_EQ(std::string(report.instrument_id), "IF2506");
            EXPECT_EQ(std::string(report.strategy_id), "strat1");
            EXPECT_EQ(report.status, DZ_ORDER_NOT_TRADED);
            EXPECT_EQ(report.volume, 1);
            EXPECT_DOUBLE_EQ(report.price, 3900.0);
        }
        EXPECT_TRUE(matched);
    }

    // 真实 TdSpi::OnRtnTrade 同理写出 TRADE_REPORT 并触发订单均价刷新帧。
    CThostFtdcTradeField trade = test::make_rtn_trade_for_input(input, "T9001", 1, 3900.0);
    spi()->OnRtnTrade(&trade);
    ASSERT_TRUE(wait_until([this] {
        bool saw_trade = false;
        bool saw_avg_refresh = false;
        for (const auto& report : trade_report_frames()) {
            if (std::string(report.trade_id) == "T9001") {
                saw_trade = true;
                EXPECT_EQ(report.order_id, 9001);
                EXPECT_EQ(std::string(report.account_id), kAccountId);
                EXPECT_EQ(std::string(report.instrument_id), "IF2506");
                EXPECT_EQ(std::string(report.strategy_id), "strat1");
                EXPECT_EQ(report.volume, 1);
                EXPECT_DOUBLE_EQ(report.price, 3900.0);
            }
        }
        for (const auto& report : order_report_frames()) {
            if (report.order_id == 9001 && report.avg_price == 3900.0) {
                saw_avg_refresh = true;
            }
        }
        return saw_trade && saw_avg_refresh;
    })) << "real TdSpi::OnRtnTrade must emit TRADE_REPORT and refresh ORDER_REPORT avg_price";

    // 公开可观察面（SQLite）：两路持久化经 TdApi 自有 PersistWriter 线程落库。
    ASSERT_TRUE(wait_until([this] {
        return scalar_int("SELECT COUNT(*) FROM trades WHERE trade_id='T9001'") == 1 &&
               scalar_int("SELECT COUNT(*) FROM orders WHERE order_id=9001") == 1;
    })) << "trade and order rows must be persisted by TdApi's persist writers";
    EXPECT_EQ(scalar_int("SELECT order_id FROM trades WHERE trade_id='T9001'"), 9001);
    EXPECT_EQ(scalar_text("SELECT strategy_id FROM trades WHERE trade_id='T9001'"), "strat1");
    EXPECT_EQ(scalar_text("SELECT account_id FROM trades WHERE trade_id='T9001'"), kAccountId);
    EXPECT_EQ(scalar_int("SELECT status FROM orders WHERE order_id=9001"), DZ_ORDER_NOT_TRADED);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT avg_price FROM orders WHERE order_id=9001"), 3900.0);
    EXPECT_EQ(latest_td_state(), "Ready") << "order callbacks must not disturb Ready state";

    shutdown_via_frame_and_join();
}

}  // namespace
}  // namespace dztrader::ctp
