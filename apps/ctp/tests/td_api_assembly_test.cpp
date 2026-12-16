// TdApi 真实装配测试（#911；spec #905 用户故事 22–24 / AC「1–2 条经真实 TdSpi → 事件队列 →
// TdApi 公开边界的装配用例」；#931 追加交易账户修改密码场景，见文件后半）。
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

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/spdlog.h>

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/core_struct.h>
#include <dztrader/data_type.h>
#include <dztrader/date_time/date.h>
#include <dztrader/platform/td_account_ops.h>
#include <dztrader/struct.h>

#include "td_api_assembly_fixture.h"

namespace dztrader::ctp {
namespace {

using test::TdApiAssemblyFixture;

/// 捕获默认 logger 输出（断言改密日志不含密码值；#931）。
class MemoryLogSink : public spdlog::sinks::base_sink<std::mutex> {
public:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        spdlog::memory_buf_t formatted;
        formatter_->format(msg, formatted);
        text_.append(formatted.data(), formatted.size());
    }
    void flush_() override {}
    [[nodiscard]] std::string text() {
        std::lock_guard<std::mutex> lock(mutex_);
        return text_;
    }

private:
    std::string text_;
};

class ScopedDefaultLoggerSink {
public:
    ScopedDefaultLoggerSink()
        : sink_(std::make_shared<MemoryLogSink>()) {
        if (auto logger = spdlog::default_logger()) {
            logger->sinks().push_back(sink_);
        }
    }
    ~ScopedDefaultLoggerSink() {
        if (auto logger = spdlog::default_logger()) {
            auto& sinks = logger->sinks();
            sinks.erase(std::remove(sinks.begin(), sinks.end(), sink_), sinks.end());
        }
    }
    ScopedDefaultLoggerSink(const ScopedDefaultLoggerSink&) = delete;
    ScopedDefaultLoggerSink& operator=(const ScopedDefaultLoggerSink&) = delete;
    [[nodiscard]] std::string text() const { return sink_->text(); }

private:
    std::shared_ptr<MemoryLogSink> sink_;
};

class TdApiAssemblyTest : public TdApiAssemblyFixture {
protected:
    platform::DzPasswordUpdateReq make_password_req(const std::string& password_type,
                                                    const std::string& old_password,
                                                    const std::string& new_password,
                                                    int32_t request_id,
                                                    const std::string& currency_id = {}) const {
        platform::DzPasswordUpdateReq req;
        req.account_id = kAccountId;
        req.password_type = password_type;
        req.old_password = old_password;
        req.new_password = new_password;
        req.currency_id = currency_id;
        req.request_id = request_id;
        return req;
    }

    /// 有界泵：交替交付测试后端回调与检查谓词（直到谓词成立或超时）。
    template <typename Predicate>
    bool pump_until(Predicate&& predicate,
                    std::chrono::milliseconds timeout = std::chrono::seconds(20)) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;) {
            drain_frames();
            if (predicate()) {
                return true;
            }
            const std::size_t delivered = deliver_pending_callbacks();
            drain_frames();
            if (predicate()) {
                return true;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return false;
            }
            if (delivered == 0) {
                const auto remaining =
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                const auto slice =
                    static_cast<uint32_t>(remaining < 5 ? (remaining > 0 ? remaining : 1) : 5);
                observer_sem_->wait_for(slice);
            }
        }
    }

    [[nodiscard]] std::vector<nlohmann::json> notify_ui_with_message(std::string_view substring) {
        std::vector<nlohmann::json> matched;
        for (const auto& notify : notify_ui_frames()) {
            if (notify.value("message", std::string()).find(substring) != std::string::npos) {
                matched.push_back(notify);
            }
        }
        return matched;
    }

    /// 模拟前置断线 → 自动重连并走真实 TdSpi 回调把登录链重新推进到 Ready。
    bool reconnect_after_front_disconnect() {
        backend().inject_front_disconnected(0);
        if (deliver_pending_callbacks() != 1) {
            return false;
        }
        if (!wait_until([this] { return latest_td_state() == "Disconnected"; })) {
            return false;
        }
        backend().inject_front_connected();
        return pump_callbacks_until_ready();
    }
};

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

// ============================================================================
// #931 交易账户修改密码（契约 td-account-ops）装配用例
// ============================================================================

TEST_F(TdApiAssemblyTest, UserPasswordUpdateSuccessSyncsSessionAndDiskConfig) {
    ScopedDefaultLoggerSink log_sink;
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    drain_frames();
    const std::size_t rtn_config_before = count_frames(DZ_FRAME_TD_RTN_CONFIG);
    auto count_offline = [this] {
        std::size_t offline = 0;
        for (const auto& status : account_status_frames()) {
            if (std::string(status.account_id) == kAccountId &&
                status.state == DZ_ACCOUNT_OFFLINE) {
                ++offline;
            }
        }
        return offline;
    };
    const std::size_t offline_before = count_offline();

    // 写真实 TD_PASSWORD_UPDATE_REQ 帧（U=交易登录密码）。
    ASSERT_TRUE(write_password_update_req(make_password_req("U", "secret", "NewPassU931", 701)));
    ASSERT_TRUE(pump_until([this] {
        const auto rsps = password_update_rsp_frames();
        if (rsps.size() != 1) {
            return false;
        }
        for (const auto& notify : notify_ui_frames()) {
            if (notify.value("message", std::string()).find("交易登录密码修改成功") !=
                std::string::npos) {
                return true;
            }
        }
        return false;
    })) << "U password update must produce RSP + success NOTIFY_UI";

    // 1) CTP 请求字段（经生产 `ReqUserPasswordUpdate` 调用点，由假 CTP 库记录）。
    int32_t ctp_request_id = 0;
    {
        auto guard = backend().lock();
        ASSERT_EQ(backend().user_password_update_requests.size(), 1u);
        const auto& recorded = backend().user_password_update_requests.front();
        ctp_request_id = recorded.request_id;
        EXPECT_GT(ctp_request_id, 0);
        EXPECT_EQ(std::string(recorded.field.BrokerID), kBrokerId);
        EXPECT_EQ(std::string(recorded.field.UserID), kAccountId);
        EXPECT_EQ(std::string(recorded.field.OldPassword), "secret");
        EXPECT_EQ(std::string(recorded.field.NewPassword), "NewPassU931");
        EXPECT_TRUE(backend().trading_account_password_update_requests.empty());
    }

    // 2) RSP：request_id 按 CTP nRequestID 回填平台 id、password_type="U"、成功；无密码键。
    const auto rsps = password_update_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(rsps[0].value("password_type", std::string()), "U");
    EXPECT_EQ(rsps[0].value("error_id", -1), 0);
    EXPECT_EQ(rsps[0].value("error_msg", std::string("non-empty")), "");
    EXPECT_EQ(rsps[0].value("time", -1), 0);
    EXPECT_EQ(rsps[0].value("request_id", 0), 701);
    EXPECT_FALSE(rsps[0].contains("password"));
    EXPECT_FALSE(rsps[0].contains("old_password"));
    EXPECT_FALSE(rsps[0].contains("new_password"));
    EXPECT_EQ(rsps[0].dump().find("secret"), std::string::npos);
    EXPECT_EQ(rsps[0].dump().find("NewPassU931"), std::string::npos);

    // 3) NOTIFY_UI：INFO、account_id、popup=false、展示名文案。
    const auto success_notifies = notify_ui_with_message("交易登录密码修改成功");
    ASSERT_EQ(success_notifies.size(), 1u);
    EXPECT_EQ(success_notifies[0].value("level", std::string()), "info");
    EXPECT_EQ(success_notifies[0].value("popup", true), false);
    EXPECT_EQ(success_notifies[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(success_notifies[0].value("message", std::string()),
              "交易账户 acc1 交易登录密码修改成功，当前会话保持在线，下次登录或重连将使用新密码");
    for (const auto& notify : notify_ui_frames()) {
        EXPECT_EQ(notify.dump().find("secret"), std::string::npos);
        EXPECT_EQ(notify.dump().find("NewPassU931"), std::string::npos);
    }

    // 4) 配置同步：磁盘 ext.password 已更新；不广播 RTN_TD_CONFIG；会话保持 Ready（无 Offline）。
    EXPECT_EQ(configured_password(), "NewPassU931");
    EXPECT_EQ(count_frames(DZ_FRAME_TD_RTN_CONFIG), rtn_config_before);
    EXPECT_EQ(latest_td_state(), "Ready");
    EXPECT_EQ(count_offline(), offline_before);

    // 5) 会话内存密码已换新：模拟前置断线自动重连，ReqUserLogin 使用新密码。
    ASSERT_TRUE(reconnect_after_front_disconnect()) << latest_td_state();
    {
        auto guard = backend().lock();
        ASSERT_GE(backend().user_login_requests.size(), 2u);
        EXPECT_EQ(std::string(backend().user_login_requests.back().field.Password), "NewPassU931");
        EXPECT_EQ(backend().user_password_update_requests.size(), 1u)
            << "reconnect must not resend the password update request";
    }

    // 6) 同进程内登出再登录（新会话从进程内配置取密码）同样使用新密码。
    ASSERT_TRUE(write_disconnect_frame());
    ASSERT_TRUE(wait_until([this] {
        auto guard = backend().lock();
        return backend().released && backend().registered_spi == nullptr;
    }));
    ASSERT_TRUE(wait_until([this] { return latest_td_state() == "Idle"; }));
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    {
        auto guard = backend().lock();
        ASSERT_GE(backend().user_login_requests.size(), 3u);
        EXPECT_EQ(std::string(backend().user_login_requests.back().field.Password), "NewPassU931");
    }

    // 7) 日志不得出现旧/新密码值（也不含请求 payload 原文）。
    const std::string logs = log_sink.text();
    EXPECT_EQ(logs.find("NewPassU931"), std::string::npos) << "new password must never be logged";
    EXPECT_EQ(logs.find("secret"), std::string::npos) << "old password must never be logged";

    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, UserPasswordUpdateRejectedKeepsSessionAndConfig) {
    ScopedDefaultLoggerSink log_sink;
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    const std::string raw_before = config_file_raw();
    drain_frames();
    const std::size_t rtn_config_before = count_frames(DZ_FRAME_TD_RTN_CONFIG);

    backend().push_step(test::FakeRequestKind::kUserPasswordUpdate,
                        test::FakeStep::reject(24, "bad old password"));
    ASSERT_TRUE(
        write_password_update_req(make_password_req("U", "secret", "RejectedNewU931", 702)));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 1 &&
               !notify_ui_with_message("交易登录密码修改失败").empty();
    }));

    const auto rsps = password_update_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("password_type", std::string()), "U");
    EXPECT_EQ(rsps[0].value("error_id", -1), 24);
    EXPECT_EQ(rsps[0].value("error_msg", std::string()), "bad old password");
    EXPECT_EQ(rsps[0].value("time", -1), 0);
    EXPECT_EQ(rsps[0].value("request_id", 0), 702);

    const auto failures = notify_ui_with_message("交易登录密码修改失败");
    ASSERT_EQ(failures.size(), 1u);
    EXPECT_EQ(failures[0].value("level", std::string()), "error");
    EXPECT_EQ(failures[0].value("popup", true), false);
    EXPECT_EQ(failures[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(failures[0].value("message", std::string()),
              "交易账户 acc1 交易登录密码修改失败：bad old password");

    // 配置不变（文件原样、不广播 RTN_TD_CONFIG）。
    EXPECT_EQ(configured_password(), "secret");
    EXPECT_EQ(config_file_raw(), raw_before);
    EXPECT_EQ(count_frames(DZ_FRAME_TD_RTN_CONFIG), rtn_config_before);

    // 会话内存密码保持旧值：模拟断线重连仍用旧密码。
    ASSERT_TRUE(reconnect_after_front_disconnect()) << latest_td_state();
    {
        auto guard = backend().lock();
        ASSERT_GE(backend().user_login_requests.size(), 2u);
        EXPECT_EQ(std::string(backend().user_login_requests.back().field.Password), "secret");
    }

    const std::string logs = log_sink.text();
    EXPECT_EQ(logs.find("RejectedNewU931"), std::string::npos);
    EXPECT_EQ(logs.find("secret"), std::string::npos);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, PasswordUpdateRspErrorEchoRedactsSecrets) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    const std::string old_password = "OldEchoPw931";
    const std::string new_password = "NewEchoPw931";
    const std::string expected_report = "bad password ****** / ****** / ******";

    backend().push_step(test::FakeRequestKind::kUserPasswordUpdate,
                        test::FakeStep::reject(24, "bad password " + old_password + " / " +
                                                       new_password + " / " + new_password));
    ASSERT_TRUE(write_password_update_req(make_password_req("U", old_password, new_password, 750)));
    ASSERT_TRUE(pump_until([this, &expected_report] {
        const auto rsps = password_update_rsp_frames();
        if (rsps.size() != 1) {
            return false;
        }
        for (const auto& notify : notify_ui_frames()) {
            if (notify.value("message", std::string()).find(expected_report) != std::string::npos) {
                return true;
            }
        }
        return false;
    })) << "expected redacted failure RSP and NOTIFY_UI";

    const auto rsps = password_update_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("password_type", std::string()), "U");
    EXPECT_EQ(rsps[0].value("error_id", -1), 24);
    EXPECT_EQ(rsps[0].value("error_msg", std::string()), expected_report);
    EXPECT_EQ(rsps[0].value("request_id", 0), 750);
    EXPECT_EQ(rsps[0].dump().find(old_password), std::string::npos);
    EXPECT_EQ(rsps[0].dump().find(new_password), std::string::npos);

    const auto failures = notify_ui_with_message("交易登录密码修改失败");
    ASSERT_EQ(failures.size(), 1u);
    EXPECT_EQ(failures[0].value("message", std::string()),
              "交易账户 acc1 交易登录密码修改失败：" + expected_report);
    EXPECT_EQ(failures[0].value("level", std::string()), "error");
    EXPECT_EQ(failures[0].value("popup", true), false);
    EXPECT_EQ(failures[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(failures[0].dump().find(old_password), std::string::npos);
    EXPECT_EQ(failures[0].dump().find(new_password), std::string::npos);
    EXPECT_EQ(configured_password(), "secret");
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, UserPasswordUpdateSaveFailureKeepsSessionAndNewPassword) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    const std::string raw_before = config_file_raw();
    drain_frames();
    const std::size_t rtn_config_before = count_frames(DZ_FRAME_TD_RTN_CONFIG);
    ASSERT_TRUE(disable_config_write()) << "failed to construct unwritable config path";

    ASSERT_TRUE(
        write_password_update_req(make_password_req("U", "secret", "NewPassUnsaved931", 703)));
    ASSERT_TRUE(pump_until([this] {
        if (password_update_rsp_frames().size() != 1) {
            return false;
        }
        return !notify_ui_with_message("交易登录密码修改成功").empty() &&
               !notify_ui_with_message("登录密码已修改但本地配置未保存").empty();
    })) << "save failure must still emit success RSP + success/save-error notifications";

    // 改密结果仍为成功（error_id=0），落盘失败不改为失败。
    const auto rsps = password_update_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("password_type", std::string()), "U");
    EXPECT_EQ(rsps[0].value("error_id", -1), 0);
    EXPECT_EQ(rsps[0].value("error_msg", std::string("non-empty")), "");
    EXPECT_EQ(rsps[0].value("request_id", 0), 703);

    const auto save_errors = notify_ui_with_message("登录密码已修改但本地配置未保存");
    ASSERT_EQ(save_errors.size(), 1u);
    EXPECT_EQ(save_errors[0].value("level", std::string()), "error");
    EXPECT_EQ(save_errors[0].value("popup", true), false);
    EXPECT_EQ(save_errors[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(save_errors[0].value("message", std::string()),
              "交易账户 acc1 登录密码已修改但本地配置未保存，请手工更新配置再重启");
    EXPECT_EQ(notify_ui_with_message("交易登录密码修改成功").size(), 1u);

    // 会话内存密码已更新（断线重连用新密码），即使落盘失败。
    ASSERT_TRUE(reconnect_after_front_disconnect()) << latest_td_state();
    {
        auto guard = backend().lock();
        ASSERT_GE(backend().user_login_requests.size(), 2u);
        EXPECT_EQ(std::string(backend().user_login_requests.back().field.Password),
                  "NewPassUnsaved931");
    }

    // 恢复配置目录后可读：磁盘配置保持旧值；且没有 RTN_TD_CONFIG 广播。
    restore_config_write();
    EXPECT_EQ(configured_password(), "secret");
    EXPECT_EQ(config_file_raw(), raw_before);
    EXPECT_EQ(count_frames(DZ_FRAME_TD_RTN_CONFIG), rtn_config_before);

    // 进程内配置保留新密码：同进程登出重登的新会话读进程内配置 → 新密码。
    ASSERT_TRUE(write_disconnect_frame());
    ASSERT_TRUE(wait_until([this] {
        auto guard = backend().lock();
        return backend().released && backend().registered_spi == nullptr;
    }));
    ASSERT_TRUE(wait_until([this] { return latest_td_state() == "Idle"; }));
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    {
        auto guard = backend().lock();
        ASSERT_GE(backend().user_login_requests.size(), 3u);
        EXPECT_EQ(std::string(backend().user_login_requests.back().field.Password),
                  "NewPassUnsaved931");
    }

    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TradingPasswordUpdateSucceedsWithoutTouchingConfigOrSession) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    const std::string raw_before = config_file_raw();
    drain_frames();
    const std::size_t rtn_config_before = count_frames(DZ_FRAME_TD_RTN_CONFIG);

    ASSERT_TRUE(write_password_update_req(
        make_password_req("A", "old-trade-931", "new-trade-931", 704, "CNY")));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 1 &&
               !notify_ui_with_message("资金密码修改成功").empty();
    }));

    {
        auto guard = backend().lock();
        ASSERT_EQ(backend().user_password_update_requests.size(), 0u);
        ASSERT_EQ(backend().trading_account_password_update_requests.size(), 1u);
        const auto& recorded = backend().trading_account_password_update_requests.front();
        EXPECT_GT(recorded.request_id, 0);
        EXPECT_EQ(std::string(recorded.field.BrokerID), kBrokerId);
        EXPECT_EQ(std::string(recorded.field.AccountID), kAccountId);
        EXPECT_EQ(std::string(recorded.field.OldPassword), "old-trade-931");
        EXPECT_EQ(std::string(recorded.field.NewPassword), "new-trade-931");
        EXPECT_EQ(std::string(recorded.field.CurrencyID), "CNY");
    }
    const auto rsps = password_update_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("password_type", std::string()), "A");
    EXPECT_EQ(rsps[0].value("error_id", -1), 0);
    EXPECT_EQ(rsps[0].value("error_msg", std::string("non-empty")), "");
    EXPECT_EQ(rsps[0].value("time", -1), 0);
    EXPECT_EQ(rsps[0].value("request_id", 0), 704);

    const auto notifies = notify_ui_with_message("资金密码修改成功");
    ASSERT_EQ(notifies.size(), 1u);
    EXPECT_EQ(notifies[0].value("level", std::string()), "info");
    EXPECT_EQ(notifies[0].value("popup", true), false);
    EXPECT_EQ(notifies[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(notifies[0].value("message", std::string()),
              "交易账户 acc1 资金密码修改成功，登录会话不受影响");

    // A 改密不改配置、不写文件、不广播 RTN_TD_CONFIG。
    EXPECT_EQ(configured_password(), "secret");
    EXPECT_EQ(config_file_raw(), raw_before);
    EXPECT_EQ(count_frames(DZ_FRAME_TD_RTN_CONFIG), rtn_config_before);

    // 会话登录密码不变：断线重连仍用旧密码。
    ASSERT_TRUE(reconnect_after_front_disconnect()) << latest_td_state();
    {
        auto guard = backend().lock();
        ASSERT_GE(backend().user_login_requests.size(), 2u);
        EXPECT_EQ(std::string(backend().user_login_requests.back().field.Password), "secret");
    }
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, PasswordUpdatesBackfillOwnRequestIdsWhenOverlapping) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();

    // 重叠在途：U 先发但响应人为延迟到 A 之后，验证 RSP 按 CTP nRequestID 映射而非到达顺序。
    backend().push_step(test::FakeRequestKind::kUserPasswordUpdate,
                        test::FakeStep::happy().with_delay(std::chrono::milliseconds(2000)));
    ASSERT_TRUE(write_password_update_req(make_password_req("U", "secret", "NewPassU931b", 710)));
    ASSERT_TRUE(wait_until([this] {
        auto guard = backend().lock();
        return backend().user_password_update_requests.size() == 1;
    }));
    ASSERT_TRUE(write_password_update_req(make_password_req("A", "a-old", "a-new", 711, "CNY")));
    ASSERT_TRUE(wait_until([this] {
        auto guard = backend().lock();
        return backend().trading_account_password_update_requests.size() == 1;
    })) << "both U and A requests must be sent before any response is delivered";
    // 注意：谓词只等可观察帧/通知（成功的 NOTIFY_UI 在 td 同步配置落盘之后才发出），
    // 不在 pump 循环里读配置文件——Windows 上读句柄没有 FILE_SHARE_DELETE，会与
    // TdConfig::save 的原子替换竞态成 sharing violation，让保存失败（#931 CI ctp-master 红）。
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() >= 2 &&
               !notify_ui_with_message("交易登录密码修改成功").empty();
    }));

    auto rsps = password_update_rsp_frames();
    ASSERT_EQ(rsps.size(), 2u);
    // A 先到（U 延迟 2000ms，A 默认 1100ms）。
    EXPECT_EQ(rsps[0].value("password_type", std::string()), "A");
    EXPECT_EQ(rsps[0].value("request_id", 0), 711);
    EXPECT_EQ(rsps[0].value("error_id", -1), 0);
    EXPECT_EQ(rsps[1].value("password_type", std::string()), "U");
    EXPECT_EQ(rsps[1].value("request_id", 0), 710);
    EXPECT_EQ(rsps[1].value("error_id", -1), 0);
    EXPECT_EQ(configured_password(), "NewPassU931b");

    // 顺序两笔：U(712) 然后 A(713)，各自回填。
    ASSERT_TRUE(
        write_password_update_req(make_password_req("U", "NewPassU931b", "NewPassU931c", 712)));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() >= 3 &&
               notify_ui_with_message("交易登录密码修改成功").size() >= 2;
    }));
    // 第二条成功通知在同步完成之后发出，此时读盘不存在与保存并发（见上一条注释）。
    EXPECT_EQ(configured_password(), "NewPassU931c");
    ASSERT_TRUE(write_password_update_req(make_password_req("A", "a-old", "a-new-2", 713, "USD")));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() >= 4 &&
               notify_ui_with_message("资金密码修改成功").size() >= 2;
    }));
    rsps = password_update_rsp_frames();
    ASSERT_EQ(rsps.size(), 4u);
    EXPECT_EQ(rsps[2].value("password_type", std::string()), "U");
    EXPECT_EQ(rsps[2].value("request_id", 0), 712);
    EXPECT_EQ(rsps[2].value("error_id", -1), 0);
    EXPECT_EQ(rsps[3].value("password_type", std::string()), "A");
    EXPECT_EQ(rsps[3].value("request_id", 0), 713);
    EXPECT_EQ(rsps[3].value("error_id", -1), 0);
    EXPECT_EQ(configured_password(), "NewPassU931c");
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, PasswordUpdateLocalFailuresAndInvalidRequests) {
    // 未连接（账户已配置但无会话）：失败 RSP error_id=1 + 可读原因 + NOTIFY_UI，CTP 无请求。
    ASSERT_TRUE(
        write_password_update_req(make_password_req("U", "secret", "LocalFailNewU931", 720)));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 1 &&
               notify_ui_with_message("账户未就绪").size() == 1;
    }));
    {
        const auto rsps = password_update_rsp_frames();
        ASSERT_EQ(rsps.size(), 1u);
        EXPECT_EQ(rsps[0].value("account_id", std::string()), kAccountId);
        EXPECT_EQ(rsps[0].value("password_type", std::string()), "U");
        EXPECT_EQ(rsps[0].value("error_id", -1), 1);
        EXPECT_EQ(rsps[0].value("error_msg", std::string()), "账户未就绪");
        EXPECT_EQ(rsps[0].value("time", -1), 0);
        EXPECT_EQ(rsps[0].value("request_id", 0), 720);
    }
    {
        const auto failures = notify_ui_with_message("账户未就绪");
        ASSERT_EQ(failures.size(), 1u);
        EXPECT_EQ(failures[0].value("level", std::string()), "error");
        EXPECT_EQ(failures[0].value("popup", true), false);
        EXPECT_EQ(failures[0].value("account_id", std::string()), kAccountId);
        EXPECT_EQ(failures[0].value("message", std::string()),
                  "交易账户 acc1 交易登录密码修改失败：账户未就绪");
    }

    // 未配置账户 + 非法 payload（A 缺 currency_id）：都只记日志丢弃（无帧、无通知、无 CTP 请求）。
    auto unknown = make_password_req("U", "secret", "UnknownNew", 721);
    unknown.account_id = "ghost_acc";
    ASSERT_TRUE(write_password_update_req(unknown));
    const std::string invalid_payload =
        R"({"account_id":"acc1","password_type":"A","old_password":"o","new_password":"n","request_id":721})";
    ASSERT_TRUE(writer_->refresh_subscribers());
    ASSERT_TRUE(writer_->write_ext_frame(DZ_FRAME_TD_PASSWORD_UPDATE_REQ,
                                         reinterpret_cast<const std::byte*>(invalid_payload.data()),
                                         static_cast<uint32_t>(invalid_payload.size())));
    writer_->notify_subscribers();

    // 哨兵：合法的 A 请求（同样无会话）。看到它的 RSP 说明前面两条帧都已处理完。
    ASSERT_TRUE(write_password_update_req(make_password_req("A", "old", "new", 722, "CNY")));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 2 &&
               notify_ui_with_message("账户未就绪").size() == 2;
    }));
    const auto rsps = password_update_rsp_frames();
    ASSERT_EQ(rsps.size(), 2u) << "unknown account / invalid payload must not produce RSP";
    EXPECT_EQ(rsps[1].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(rsps[1].value("password_type", std::string()), "A");
    EXPECT_EQ(rsps[1].value("error_id", -1), 1);
    EXPECT_EQ(rsps[1].value("error_msg", std::string()), "账户未就绪");
    EXPECT_EQ(rsps[1].value("request_id", 0), 722);
    EXPECT_EQ(notify_ui_with_message("账户未就绪").size(), 2u);
    EXPECT_TRUE(notify_ui_with_message("ghost_acc").empty());
    {
        auto guard = backend().lock();
        EXPECT_TRUE(backend().user_password_update_requests.empty());
        EXPECT_TRUE(backend().trading_account_password_update_requests.empty());
    }

    // 已配置账户但会话存在且未 Ready：仍不得调用 CTP。
    ASSERT_TRUE(write_connect_frame());
    ASSERT_TRUE(pump_until([this] { return spi() != nullptr && latest_td_state() == "Connecting"; },
                           std::chrono::seconds(10)));
    ASSERT_TRUE(
        write_password_update_req(make_password_req("U", "secret", "NotReadyNewU931", 723)));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 3 &&
               notify_ui_with_message("账户未就绪").size() == 3;
    }));
    const auto rsps_after = password_update_rsp_frames();
    ASSERT_EQ(rsps_after.size(), 3u);
    EXPECT_EQ(rsps_after[2].value("error_id", -1), 1);
    EXPECT_EQ(rsps_after[2].value("error_msg", std::string()), "账户未就绪");
    EXPECT_EQ(rsps_after[2].value("request_id", 0), 723);
    {
        auto guard = backend().lock();
        EXPECT_TRUE(backend().user_password_update_requests.empty());
        EXPECT_TRUE(backend().trading_account_password_update_requests.empty());
    }
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, PasswordUpdateSyncSendFailureAndRspErrorPropagateFailure) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    const std::string raw_before = config_file_raw();
    drain_frames();
    const std::size_t rtn_config_before = count_frames(DZ_FRAME_TD_RTN_CONFIG);

    // 1) CTP 同步返回 -1：失败 RSP + 通知，不登记在途（迟到 OnRsp 未命中丢弃）。
    backend().user_password_update_return_codes = {-1};
    ASSERT_TRUE(
        write_password_update_req(make_password_req("U", "secret", "SyncFailNewU931", 730)));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 1 &&
               !notify_ui_with_message("发送改密请求失败（ret=-1）").empty();
    }));
    int32_t failed_ctp_request_id = 0;
    {
        auto guard = backend().lock();
        ASSERT_EQ(backend().user_password_update_requests.size(), 1u);
        failed_ctp_request_id = backend().user_password_update_requests.back().request_id;
    }
    {
        const auto rsps = password_update_rsp_frames();
        ASSERT_EQ(rsps.size(), 1u);
        EXPECT_EQ(rsps[0].value("password_type", std::string()), "U");
        EXPECT_EQ(rsps[0].value("error_id", -1), 1);
        EXPECT_EQ(rsps[0].value("error_msg", std::string()), "发送改密请求失败（ret=-1）");
        EXPECT_EQ(rsps[0].value("request_id", 0), 730);
        const auto failures = notify_ui_with_message("发送改密请求失败（ret=-1）");
        ASSERT_EQ(failures.size(), 1u);
        EXPECT_EQ(failures[0].value("level", std::string()), "error");
        EXPECT_EQ(failures[0].value("popup", true), false);
        EXPECT_EQ(failures[0].value("account_id", std::string()), kAccountId);
    }
    // 注入该失败请求的迟到成功 OnRsp：未命中在途表，不产生额外 RSP/通知/配置改动。
    {
        test::FakeCallback late;
        late.kind = test::FakeCallbackKind::kRspUserPasswordUpdate;
        late.request_id = failed_ctp_request_id;
        late.is_last = true;
        late.rsp_info = CThostFtdcRspInfoField{};
        late.user_password_update = CThostFtdcUserPasswordUpdateField{};
        backend().inject_callback(late);
    }
    backend().push_step(test::FakeRequestKind::kUserPasswordUpdate,
                        test::FakeStep::reject(24, "rejected sentinel"));
    ASSERT_TRUE(
        write_password_update_req(make_password_req("U", "secret", "SentinelNewU931", 731)));
    ASSERT_TRUE(pump_until([this] { return password_update_rsp_frames().size() == 2; }));
    {
        const auto rsps = password_update_rsp_frames();
        ASSERT_EQ(rsps.size(), 2u) << "late OnRsp for failed send must be ignored";
        EXPECT_EQ(rsps[1].value("error_id", -1), 24);
        EXPECT_EQ(rsps[1].value("error_msg", std::string()), "rejected sentinel");
        EXPECT_EQ(rsps[1].value("request_id", 0), 731);
    }
    EXPECT_EQ(configured_password(), "secret");
    EXPECT_EQ(config_file_raw(), raw_before);
    EXPECT_EQ(count_frames(DZ_FRAME_TD_RTN_CONFIG), rtn_config_before);

    // 2) OnRspError 命中在途改密（A）：失败 RSP（保留柜台错误码/原因）+ 失败通知。
    backend().push_step(test::FakeRequestKind::kTradingAccountPasswordUpdate,
                        test::FakeStep::rsp_error(30, "flow control"));
    ASSERT_TRUE(write_password_update_req(make_password_req("A", "a-old", "a-new", 732, "CNY")));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 3 &&
               !notify_ui_with_message("资金密码修改失败：flow control").empty();
    }));
    {
        const auto rsps = password_update_rsp_frames();
        ASSERT_EQ(rsps.size(), 3u);
        EXPECT_EQ(rsps[2].value("password_type", std::string()), "A");
        EXPECT_EQ(rsps[2].value("error_id", -1), 30);
        EXPECT_EQ(rsps[2].value("error_msg", std::string()), "flow control");
        EXPECT_EQ(rsps[2].value("request_id", 0), 732);
        const auto failures = notify_ui_with_message("资金密码修改失败：flow control");
        ASSERT_EQ(failures.size(), 1u);
        EXPECT_EQ(failures[0].value("level", std::string()), "error");
        EXPECT_EQ(failures[0].value("popup", true), false);
        EXPECT_EQ(failures[0].value("account_id", std::string()), kAccountId);
    }

    // 3) OnRspError 无 rsp_info：非 0 兜底 error_id=1，通知含「错误码 1」。
    backend().push_step(test::FakeRequestKind::kTradingAccountPasswordUpdate,
                        test::FakeStep::timeout());
    std::size_t trading_request_count_before = 0;
    {
        auto guard = backend().lock();
        trading_request_count_before = backend().trading_account_password_update_requests.size();
    }
    ASSERT_TRUE(write_password_update_req(
        make_password_req("A", "a-old", "a-new-no-rsp-info", 733, "CNY")));
    ASSERT_TRUE(wait_until([this, trading_request_count_before] {
        auto guard = backend().lock();
        return backend().trading_account_password_update_requests.size() ==
               trading_request_count_before + 1;
    }));
    int32_t third_ctp_id = 0;
    {
        auto guard = backend().lock();
        third_ctp_id = backend().trading_account_password_update_requests.back().request_id;
    }
    {
        test::FakeCallback no_info;
        no_info.kind = test::FakeCallbackKind::kRspError;
        no_info.request_id = third_ctp_id;
        no_info.is_last = true;
        backend().inject_callback(no_info);
    }
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 4 &&
               !notify_ui_with_message("资金密码修改失败：错误码 1").empty();
    }));
    {
        const auto rsps = password_update_rsp_frames();
        ASSERT_EQ(rsps.size(), 4u);
        EXPECT_EQ(rsps[3].value("password_type", std::string()), "A");
        EXPECT_EQ(rsps[3].value("error_id", -1), 1);
        EXPECT_EQ(rsps[3].value("error_msg", std::string()), "");
        EXPECT_EQ(rsps[3].value("request_id", 0), 733);
        EXPECT_EQ(notify_ui_with_message("资金密码修改失败：错误码 1").size(), 1u);
    }

    // 4) 柜台拒绝但 ErrorMsg 为空（正常 OnRsp 通道）：通知含「错误码 45」兜底。
    backend().push_step(test::FakeRequestKind::kUserPasswordUpdate, test::FakeStep::timeout());
    std::size_t user_request_count_before = 0;
    {
        auto guard = backend().lock();
        user_request_count_before = backend().user_password_update_requests.size();
    }
    ASSERT_TRUE(
        write_password_update_req(make_password_req("U", "secret", "EmptyMsgNewU931", 734)));
    ASSERT_TRUE(wait_until([this, user_request_count_before] {
        auto guard = backend().lock();
        return backend().user_password_update_requests.size() == user_request_count_before + 1;
    }));
    int32_t fourth_ctp_id = 0;
    {
        auto guard = backend().lock();
        fourth_ctp_id = backend().user_password_update_requests.back().request_id;
    }
    {
        test::FakeCallback empty_msg;
        empty_msg.kind = test::FakeCallbackKind::kRspUserPasswordUpdate;
        empty_msg.request_id = fourth_ctp_id;
        empty_msg.is_last = true;
        CThostFtdcRspInfoField info{};
        info.ErrorID = 45;
        info.ErrorMsg[0] = '\0';
        empty_msg.rsp_info = info;
        empty_msg.user_password_update = CThostFtdcUserPasswordUpdateField{};
        backend().inject_callback(empty_msg);
    }
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 5 &&
               !notify_ui_with_message("交易登录密码修改失败：错误码 45").empty();
    }));
    {
        const auto rsps = password_update_rsp_frames();
        ASSERT_EQ(rsps.size(), 5u);
        EXPECT_EQ(rsps[4].value("password_type", std::string()), "U");
        EXPECT_EQ(rsps[4].value("error_id", -1), 45);
        EXPECT_EQ(rsps[4].value("error_msg", std::string()), "");
        EXPECT_EQ(rsps[4].value("request_id", 0), 734);
        EXPECT_EQ(notify_ui_with_message("交易登录密码修改失败：错误码 45").size(), 1u);
    }
    EXPECT_EQ(configured_password(), "secret");
    EXPECT_EQ(config_file_raw(), raw_before);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, PasswordUpdateUnmatchedResponsesAreIgnored) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    const std::string raw_before = config_file_raw();
    drain_frames();
    const std::size_t rtn_config_before = count_frames(DZ_FRAME_TD_RTN_CONFIG);

    // 直接注入未知 nRequestID 的 U/A OnRsp：未命中在途表，应只记 WARN。
    {
        test::FakeCallback unknown_user;
        unknown_user.kind = test::FakeCallbackKind::kRspUserPasswordUpdate;
        unknown_user.request_id = 987654;
        unknown_user.is_last = true;
        unknown_user.rsp_info = CThostFtdcRspInfoField{};
        unknown_user.user_password_update = CThostFtdcUserPasswordUpdateField{};
        backend().inject_callback(unknown_user);

        test::FakeCallback unknown_trade;
        unknown_trade.kind = test::FakeCallbackKind::kRspTradingAccountPasswordUpdate;
        unknown_trade.request_id = 987655;
        unknown_trade.is_last = true;
        unknown_trade.rsp_info = CThostFtdcRspInfoField{};
        unknown_trade.trading_account_password_update =
            CThostFtdcTradingAccountPasswordUpdateField{};
        backend().inject_callback(unknown_trade);
    }
    // 哨兵：合法 U 请求被拒并产生唯一一条 RSP + 失败通知（保证前面的未知回调已处理）。
    backend().push_step(test::FakeRequestKind::kUserPasswordUpdate,
                        test::FakeStep::reject(50, "sentinel reject"));
    ASSERT_TRUE(
        write_password_update_req(make_password_req("U", "secret", "SentinelRejectNew", 740)));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 1 &&
               !notify_ui_with_message("sentinel reject").empty();
    }));
    const auto rsps = password_update_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u) << "unmatched OnRsp must not write RSP";
    EXPECT_EQ(rsps[0].value("request_id", 0), 740);
    EXPECT_EQ(rsps[0].value("error_id", -1), 50);
    const auto failures = notify_ui_with_message("修改失败");
    ASSERT_EQ(failures.size(), 1u) << "unmatched OnRsp must not emit NOTIFY_UI";
    EXPECT_EQ(failures[0].value("message", std::string()),
              "交易账户 acc1 交易登录密码修改失败：sentinel reject");
    EXPECT_EQ(configured_password(), "secret");
    EXPECT_EQ(config_file_raw(), raw_before);
    EXPECT_EQ(count_frames(DZ_FRAME_TD_RTN_CONFIG), rtn_config_before);
    shutdown_via_frame_and_join();
}

}  // namespace
}  // namespace dztrader::ctp
