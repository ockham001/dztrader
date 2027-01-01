// md_login_chain_test: dzmd_ctp 登录链场景（#1129）——工厂缝、连接、登录成功/拒绝/超时/
// 解析失败/失败态重试、前置断线重连、主动断开、服务器登出。
//
// 驱动方式：真实事件通道帧（`REQUEST_MD_CONNECT` / `REQUEST_MD_DISCONNECT`）+ 真实
// `MdApi::run()` 线程 + 假 MD 库的 `CThostFtdcMdSpi` 回调泵；不读 `MdApi` 私有成员，
// 全部断言走公开可观察面（帧、后端记录、通知）。

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <string>
#include <vector>

#include "md_api_assembly_fixture.h"

namespace dztrader::ctp {
namespace {

using test::FakeMdCallbackKind;
using test::FakeMdRequestKind;
using test::FakeMdStep;
using test::MdApiAssemblyFixture;
using test::set_factory_api_version;

class MdLoginChainTest : public MdApiAssemblyFixture {
protected:
    CThostFtdcRspUserLoginField make_login_rsp(const std::string& trading_day = "20261009") {
        CThostFtdcRspUserLoginField login{};
        set_ctp_text(login.TradingDay, trading_day);
        set_ctp_text(login.SysVersion, "v6.7.13");
        return login;
    }

    /// 登录请求返回成功但不产生默认响应回调（由用例注入精确的失败载荷）。
    void begin_login_without_default_response() {
        backend().push_step(FakeMdRequestKind::kUserLogin, FakeMdStep::timeout());
        start_gateway();
        ASSERT_TRUE(connect_and_wait_api_ready());
        ASSERT_TRUE(inject_front_connected_and_wait_login_request());
    }
};

TEST_F(MdLoginChainTest, InjectedFactoryUsedAndVersionPropagated) {
    set_factory_api_version("v9.9.9-test");
    start_gateway();
    ASSERT_TRUE(connect_and_wait_api_ready());
    EXPECT_EQ(factory_calls(), 1);
    EXPECT_TRUE(init_called());
    EXPECT_NE(registered_spi(), nullptr);
    auto fronts = registered_fronts();
    ASSERT_EQ(fronts.size(), 1u);
    EXPECT_EQ(fronts[0], "tcp://127.0.0.1:41213");

    const auto status = latest_md_status();
    ASSERT_TRUE(status.is_object());
    EXPECT_EQ(status.value("api_version", std::string{}), "v9.9.9-test");
}

TEST_F(MdLoginChainTest, EmptyFactoryRoutesThroughStaticCreateFtdcMdApi) {
    start_gateway_without_factory();
    ASSERT_TRUE(connect_and_wait_api_ready());
    EXPECT_EQ(factory_calls(), 0);
    EXPECT_TRUE(init_called());
    EXPECT_TRUE(static_factory_backend_init_called());
    EXPECT_NE(registered_spi(), nullptr);
    auto fronts = registered_fronts();
    ASSERT_EQ(fronts.size(), 1u);
    EXPECT_EQ(fronts[0], "tcp://127.0.0.1:41213");
}

TEST_F(MdLoginChainTest, FactoryReturningNullFailsWithoutFallback) {
    std::atomic<int> calls{0};
    start_gateway_with_factory([&calls]() -> CThostFtdcMdApi* {
        calls.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    });
    ASSERT_TRUE(write_request_md_connect());
    ASSERT_TRUE(wait_until([this] { return !notify_ui_frames().empty(); }));

    EXPECT_EQ(calls.load(std::memory_order_relaxed), 1);
    EXPECT_FALSE(init_called());
    EXPECT_EQ(registered_spi(), nullptr);
    EXPECT_TRUE(registered_fronts().empty());
    EXPECT_FALSE(static_factory_backend_init_called());
    const auto progress = latest_progress();
    ASSERT_TRUE(progress.is_object());
    EXPECT_EQ(progress.value("current", -1), 0);
    EXPECT_EQ(progress.value("desc", std::string{}), "未登录");
    EXPECT_TRUE(has_notification("error", "行情登录失败：无法创建行情接口", false));
}

TEST_F(MdLoginChainTest, LoginSuccessEmitsCredentialsStatusAndProgress) {
    start_gateway();
    ASSERT_TRUE(connect_and_wait_api_ready());
    ASSERT_TRUE(inject_front_connected_and_wait_login_request());

    auto logins = login_requests();
    ASSERT_EQ(logins.size(), 1u);
    EXPECT_EQ(logins[0].request_id, 1);
    EXPECT_EQ(std::string(logins[0].field.BrokerID), "9999");
    EXPECT_EQ(std::string(logins[0].field.UserID), "acc1");
    EXPECT_EQ(std::string(logins[0].field.Password), "secret");

    ASSERT_TRUE(wait_until([this] {
        const auto p = latest_progress();
        return p.is_object() && p.value("current", -1) == 3;
    }));
    EXPECT_EQ(latest_progress().value("desc", std::string{}), "用户登录...");

    pump_all();
    ASSERT_TRUE(wait_until([this] { return is_logged_in(); }));

    const auto status = latest_md_status();
    ASSERT_TRUE(status.is_object());
    EXPECT_EQ(status.value("api_version", std::string{}), "6.7.13");
    EXPECT_EQ(status.value("sys_version", std::string{}), "v6.7.13");
    EXPECT_EQ(status.value("date", std::string{}), "20261009");
    EXPECT_FALSE(status.value("login_time", std::string{}).empty());
    EXPECT_EQ(status.value("expected_subscribe_count", -1), 0);
    EXPECT_EQ(status.value("subscribed_count", -1), 0);
    EXPECT_TRUE(status["last_error"].is_null());

    const auto progress = latest_progress();
    EXPECT_EQ(progress.value("min", -1), 0);
    EXPECT_EQ(progress.value("max", -1), 4);
    EXPECT_EQ(progress.value("current", -1), 4);
    EXPECT_EQ(progress.value("desc", std::string{}), "已登录");
    EXPECT_TRUE(has_notification("info", "行情连接成功", false));
    EXPECT_TRUE(has_notification("info", "行情登录成功", false));
}

TEST_F(MdLoginChainTest, ConnectRejectedWhenNoEnabledFrontendNotifiesChineseReason) {
    seed_.frontend_enabled = false;
    start_gateway();
    ASSERT_TRUE(write_request_md_connect());

    ASSERT_TRUE(wait_until([this] {
        return has_notification("warning", "行情登录失败：当前经纪商无可用前置地址", false);
    }));
    EXPECT_EQ(factory_calls(), 0);
    EXPECT_FALSE(init_called());
}

TEST_F(MdLoginChainTest, LoginRejectedEntersFailureStateAndRetrySucceeds) {
    start_gateway();
    ASSERT_TRUE(connect_and_wait_api_ready());
    backend().push_step(FakeMdRequestKind::kUserLogin, FakeMdStep::reject(3, "bad password"));
    ASSERT_TRUE(inject_front_connected_and_wait_login_request());
    // OnRspError 不改变状态机，也不得干扰后续登录拒绝收口。
    backend().inject_rsp_error(make_rsp_info(99, "ignored error"), 1, true);
    pump_all();

    ASSERT_TRUE(wait_until([this] {
        const auto s = latest_md_status();
        const auto p = latest_progress();
        return s.is_object() && s["last_error"].is_object() &&
               s["last_error"].value("code", std::string{}) == "login_rejected" && p.is_object() &&
               p.value("current", -1) == 3 && p.value("desc", std::string{}) == "登录失败";
    }));
    const auto status = latest_md_status();
    EXPECT_EQ(status["last_error"].value("code", std::string{}), "login_rejected");
    EXPECT_EQ(status["last_error"].value("error_id", 0), 3);
    EXPECT_EQ(status["last_error"].value("message", std::string{}), "bad password");
    EXPECT_EQ(status.value("login_time", std::string{}), "");
    EXPECT_EQ(status.value("date", std::string{}), "");

    const auto progress = latest_progress();
    EXPECT_EQ(progress.value("current", -1), 3);
    EXPECT_EQ(progress.value("desc", std::string{}), "登录失败");
    EXPECT_TRUE(has_notification("error", "行情登录失败：bad password", true));

    // 登录失败态保留前置连接：再次 REQUEST_MD_CONNECT 直接重登并清空 last_error。
    ASSERT_TRUE(write_request_md_connect());
    ASSERT_TRUE(wait_until(
        [this] { return login_requests().size() == 2 && pending_callback_count() > 0; }));
    pump_all();
    ASSERT_TRUE(wait_until([this] { return is_logged_in(); }));
    const auto recovered = latest_md_status();
    EXPECT_TRUE(recovered["last_error"].is_null());
    EXPECT_EQ(recovered.value("sys_version", std::string{}), "v6.7.13");
}

TEST_F(MdLoginChainTest, LoginTimeoutFailsAtLoginStage) {
    start_gateway();
    api().set_login_timeout_for_test(std::chrono::seconds(0));
    ASSERT_TRUE(connect_and_wait_api_ready());
    ASSERT_TRUE(inject_front_connected_and_wait_login_request());

    ASSERT_TRUE(wait_until([this] {
        const auto s = latest_md_status();
        const auto p = latest_progress();
        return s.is_object() && s["last_error"].is_object() &&
               s["last_error"].value("code", std::string{}) == "login_timeout" && p.is_object() &&
               p.value("current", -1) == 3 && p.value("desc", std::string{}) == "登录失败";
    }));
    const auto status = latest_md_status();
    EXPECT_EQ(status["last_error"].value("error_id", -1), 0);
    EXPECT_EQ(status["last_error"].value("message", std::string{}), "10 秒内未收到登录响应");
    EXPECT_EQ(status.value("login_time", std::string{}), "");

    const auto progress = latest_progress();
    EXPECT_EQ(progress.value("current", -1), 3);
    EXPECT_EQ(progress.value("desc", std::string{}), "登录失败");
    EXPECT_TRUE(has_notification("error", "行情登录超时：10 秒内未收到登录响应", true));
}

TEST_F(MdLoginChainTest, ConnectTimeoutFailsToIdleAndReleasesApi) {
    start_gateway();
    api().set_connect_timeout_for_test(std::chrono::seconds(0));
    ASSERT_TRUE(write_request_md_connect());

    ASSERT_TRUE(wait_until([this] {
        const auto s = latest_md_status();
        const auto p = latest_progress();
        return s.is_object() && s["last_error"].is_object() &&
               s["last_error"].value("code", std::string{}) == "connect_timeout" && p.is_object() &&
               p.value("current", -1) == 0 && p.value("desc", std::string{}) == "未登录";
    }));
    EXPECT_TRUE(released());
    const auto status = latest_md_status();
    EXPECT_EQ(status["last_error"].value("error_id", -1), 0);
    EXPECT_EQ(status["last_error"].value("message", std::string{}), "30 秒内未连接上前置");
    EXPECT_EQ(status.value("sys_version", std::string{}), "");
    EXPECT_EQ(status.value("date", std::string{}), "");

    const auto progress = latest_progress();
    EXPECT_EQ(progress.value("current", -1), 0);
    EXPECT_EQ(progress.value("desc", std::string{}), "未登录");
    EXPECT_TRUE(has_notification("warning", "行情连接超时：30 秒内未连接上前置", false));
}

TEST_F(MdLoginChainTest, LoginParseFailureInvalidTradingDay) {
    begin_login_without_default_response();
    CThostFtdcRspUserLoginField login = make_login_rsp("20261340");
    backend().inject_rsp_user_login(login_requests()[0].request_id, login, make_rsp_info(0));
    pump_all();

    ASSERT_TRUE(wait_until([this] {
        const auto s = latest_md_status();
        const auto p = latest_progress();
        return s.is_object() && s["last_error"].is_object() &&
               s["last_error"].value("code", std::string{}) == "login_parse_error" &&
               p.is_object() && p.value("current", -1) == 3 &&
               p.value("desc", std::string{}) == "登录失败";
    }));
    const auto status = latest_md_status();
    EXPECT_EQ(status["last_error"].value("message", std::string{}), "登录响应交易日解析失败");
    EXPECT_EQ(status.value("login_time", std::string{}), "");
    const auto progress = latest_progress();
    EXPECT_EQ(progress.value("current", -1), 3);
    EXPECT_EQ(progress.value("desc", std::string{}), "登录失败");
    EXPECT_TRUE(has_notification("error", "行情登录失败：登录响应交易日解析失败", true));
}

TEST_F(MdLoginChainTest, LoginParseFailureMissingRspInfo) {
    begin_login_without_default_response();
    backend().inject_rsp_user_login(login_requests()[0].request_id, make_login_rsp(), std::nullopt);
    pump_all();

    ASSERT_TRUE(wait_until([this] {
        const auto s = latest_md_status();
        const auto p = latest_progress();
        return s.is_object() && s["last_error"].is_object() &&
               s["last_error"].value("code", std::string{}) == "login_parse_error" &&
               p.is_object() && p.value("current", -1) == 3 &&
               p.value("desc", std::string{}) == "登录失败";
    }));
    EXPECT_EQ(latest_md_status()["last_error"].value("message", std::string{}),
              "登录响应缺少错误信息");
    EXPECT_EQ(latest_progress().value("current", -1), 3);
}

TEST_F(MdLoginChainTest, LoginParseFailureMissingUserLogin) {
    begin_login_without_default_response();
    backend().inject_rsp_user_login(login_requests()[0].request_id, std::nullopt, make_rsp_info(0));
    pump_all();

    ASSERT_TRUE(wait_until([this] {
        const auto s = latest_md_status();
        const auto p = latest_progress();
        return s.is_object() && s["last_error"].is_object() &&
               s["last_error"].value("code", std::string{}) == "login_parse_error" &&
               p.is_object() && p.value("current", -1) == 3 &&
               p.value("desc", std::string{}) == "登录失败";
    }));
    EXPECT_EQ(latest_md_status()["last_error"].value("message", std::string{}),
              "登录响应缺少登录数据");
    EXPECT_EQ(latest_progress().value("current", -1), 3);
}

TEST_F(MdLoginChainTest, SyncLoginReturnCodeFailureKeepsConnectedAndRetries) {
    {
        auto guard = backend().lock();
        backend().login_return_codes = {-1, 0};
    }
    start_gateway();
    ASSERT_TRUE(connect_and_wait_api_ready());
    ASSERT_TRUE(inject_front_connected_and_wait_login_request());
    EXPECT_EQ(login_requests().size(), 1u);
    EXPECT_EQ(pending_callback_count(), 0u);

    ASSERT_TRUE(wait_until(
        [this] { return has_notification("warning", "行情登录请求失败：返回码 -1", false); }));
    const auto progress = latest_progress();
    EXPECT_EQ(progress.value("current", -1), 2);
    EXPECT_EQ(progress.value("desc", std::string{}), "已连接");

    // 同步拒绝未推进状态：仍在 Connected，可直接再次发起登录。
    ASSERT_TRUE(write_request_md_connect());
    ASSERT_TRUE(wait_until(
        [this] { return login_requests().size() == 2 && pending_callback_count() > 0; }));
    pump_all();
    ASSERT_TRUE(wait_until([this] { return is_logged_in(); }));
}

TEST_F(MdLoginChainTest, ConfigChangeRejectedWhileSessionActiveNotifiesLogoutHint) {
    start_gateway();
    ASSERT_TRUE(connect_and_wait_api_ready());
    refresh_event_subscribers();
    ASSERT_TRUE(platform::write_ext_inst_json_obj(
        *event_writer_, dztrader::FRAME_SET_MD_CONFIG, gateway_name(),
        nlohmann::json{{"op", "SetCurrentBroker"}, {"params", {{"name", kBrokerName}}}}));

    ASSERT_TRUE(wait_until(
        [this] { return has_notification("error", "请先登出行情源再修改连接配置", false); }));
}

TEST_F(MdLoginChainTest, FrontDisconnectedReconnectRelogsIn) {
    start_gateway();
    ASSERT_TRUE(connect_and_login_success());

    backend().inject_front_disconnected(0x1001);
    pump_all();
    ASSERT_TRUE(wait_until([this] {
        const auto p = latest_progress();
        return p.is_object() && p.value("current", -1) == 1 &&
               p.value("desc", std::string{}) == "重连中...";
    }));
    const auto status = latest_md_status();
    ASSERT_TRUE(status.is_object());
    EXPECT_EQ(status.value("sys_version", std::string{}), "v6.7.13");
    EXPECT_EQ(status.value("date", std::string{}), "20261009");
    EXPECT_FALSE(status.value("login_time", std::string{}).empty());
    EXPECT_EQ(status.value("subscribed_count", -1), 0);
    EXPECT_TRUE(status["last_error"].is_null());
    EXPECT_TRUE(has_notification("warning", "行情断开：网络读取失败", false));

    backend().inject_front_connected();
    ASSERT_TRUE(pump_one());
    ASSERT_TRUE(wait_until([this] { return login_requests().size() == 2; }));
    pump_all();
    ASSERT_TRUE(wait_until([this] { return is_logged_in(); }));
}

TEST_F(MdLoginChainTest, RequestDisconnectReleasesApiAndClearsSessionFields) {
    start_gateway();
    ASSERT_TRUE(connect_and_login_success());
    EXPECT_FALSE(released());

    ASSERT_TRUE(write_request_md_disconnect());
    ASSERT_TRUE(wait_until([this] {
        const auto p = latest_progress();
        return p.is_object() && p.value("current", -1) == 0 && released();
    }));
    const auto status = latest_md_status();
    ASSERT_TRUE(status.is_object());
    EXPECT_EQ(status.value("sys_version", std::string{}), "");
    EXPECT_EQ(status.value("date", std::string{}), "");
    EXPECT_EQ(status.value("login_time", std::string{}), "");
    EXPECT_EQ(status.value("expected_subscribe_count", -1), 0);
    EXPECT_EQ(status.value("subscribed_count", -1), 0);
    EXPECT_TRUE(status["last_error"].is_null());
    const auto progress = latest_progress();
    EXPECT_EQ(progress.value("desc", std::string{}), "未登录");
    EXPECT_TRUE(has_notification("info", "行情已断开", false));
}

TEST_F(MdLoginChainTest, ServerLogoutReturnsToConnected) {
    start_gateway();
    ASSERT_TRUE(connect_and_login_success());

    CThostFtdcUserLogoutField logout{};
    set_ctp_text(logout.BrokerID, "9999");
    backend().inject_rsp_user_logout(login_requests()[0].request_id, logout, make_rsp_info(0),
                                     true);
    pump_all();

    ASSERT_TRUE(wait_until([this] {
        const auto p = latest_progress();
        return p.is_object() && p.value("current", -1) == 2 &&
               p.value("desc", std::string{}) == "已连接";
    }));
    EXPECT_FALSE(is_logged_in());
    EXPECT_TRUE(has_notification("warning", "行情被服务器登出", true));
}

}  // namespace
}  // namespace dztrader::ctp
