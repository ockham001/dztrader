// md_fake_ctp_lib_test: 假 MD CTP 库最小自检（#1129 / ADR 0085 Amend）。
//
// 覆盖：静态工厂 `CThostFtdcMdApi::CreateFtdcMdApi` / `GetApiVersion` 与版本串配置、
// 假类手写 7 方法控制面记录、请求记录 + 返回码 FIFO、默认 happy path（登录/订阅/退订）、
// 故障步骤（拒绝 / OnRspError / 超时 / 延迟 / 乱序）、显式回调注入（连接/断线/心跳/登录/
// 登出/错误/订阅/退订/行情）、虚拟时钟泵与 reset 恢复默认。

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "fake_ctp/fake_md_api.h"
#include "fake_ctp/fake_md_backend.h"

using namespace dztrader::ctp::test;

namespace {

template <std::size_t N>
void set_text(char (&dst)[N], const std::string& value) {
    const std::size_t count = std::min(value.size(), N - 1);
    std::memcpy(dst, value.data(), count);
    dst[count] = '\0';
}

CThostFtdcReqUserLoginField make_login_req() {
    CThostFtdcReqUserLoginField field{};
    set_text(field.BrokerID, "9999");
    set_text(field.UserID, "acc1");
    set_text(field.Password, "secret");
    return field;
}

CThostFtdcDepthMarketDataField make_depth_data() {
    CThostFtdcDepthMarketDataField field{};
    set_text(field.InstrumentID, "IF2506");
    set_text(field.ExchangeID, "CFFEX");
    set_text(field.TradingDay, "20261009");
    set_text(field.UpdateTime, "09:30:45");
    field.LastPrice = 3900.5;
    field.OpenPrice = 3890.0;
    field.HighestPrice = 3910.0;
    field.LowestPrice = 3880.0;
    field.PreClosePrice = 3895.0;
    field.Volume = 12;
    field.Turnover = 4680600.0;
    field.OpenInterest = 100.0;
    field.UpdateMillisec = 500;
    field.BidPrice1 = 3900.0;
    field.AskPrice1 = 3901.0;
    field.UpperLimitPrice = 4200.0;
    field.LowerLimitPrice = 3500.0;
    return field;
}

}  // namespace

TEST(MdFakeCtpLibTest, StaticFactoryAndVersionHook) {
    factory_backend().reset();
    reset_factory_api_version();
    EXPECT_EQ(std::string(CThostFtdcMdApi::GetApiVersion()), "6.7.13");

    set_factory_api_version("v9.9.9-test");
    EXPECT_EQ(std::string(CThostFtdcMdApi::GetApiVersion()), "v9.9.9-test");

    CThostFtdcMdApi* api = CThostFtdcMdApi::CreateFtdcMdApi("flow", true, true, false);
    ASSERT_NE(api, nullptr);
    auto* fake = dynamic_cast<FakeMdApi*>(api);
    ASSERT_NE(fake, nullptr) << "static CreateFtdcMdApi must return FakeMdApi";

    api->Init();
    {
        auto guard = factory_backend().lock();
        EXPECT_TRUE(factory_backend().init_called);
    }
    api->Release();
    {
        auto guard = factory_backend().lock();
        EXPECT_TRUE(factory_backend().released);
    }

    reset_factory_api_version();
    EXPECT_EQ(std::string(CThostFtdcMdApi::GetApiVersion()), "6.7.13");
    factory_backend().reset();
}

TEST(MdFakeCtpLibTest, ControlSurfaceRecorded) {
    FakeMdBackend backend;
    FakeMdApi api(backend);
    CThostFtdcMdSpi spi;

    api.RegisterSpi(&spi);
    EXPECT_EQ(backend.registered_spi, &spi);
    api.RegisterSpi(nullptr);
    EXPECT_EQ(backend.registered_spi, nullptr);

    char front[] = "tcp://127.0.0.1:41213";
    char another_front[] = "tcp://127.0.0.1:41214";
    api.RegisterFront(front);
    api.RegisterFront(another_front);
    api.RegisterFront(nullptr);
    ASSERT_EQ(backend.registered_fronts.size(), 2u);
    EXPECT_EQ(backend.registered_fronts[0], "tcp://127.0.0.1:41213");
    EXPECT_EQ(backend.registered_fronts[1], "tcp://127.0.0.1:41214");

    api.Init();
    EXPECT_TRUE(backend.init_called);
    EXPECT_FALSE(backend.released);

    // Release() 自我销毁（`delete this`），必须用堆对象验证，不能对栈对象调用。
    FakeMdApi* released_api = new FakeMdApi(backend);
    released_api->Release();
    EXPECT_TRUE(backend.released);
}

TEST(MdFakeCtpLibTest, LoginRequestRecordedAndReturnCodeFifoTakesPriority) {
    FakeMdBackend backend;
    FakeMdApi api(backend);
    CThostFtdcReqUserLoginField req = make_login_req();

    backend.login_return_code = -1;
    backend.login_return_codes = {-2, 0};
    EXPECT_EQ(api.ReqUserLogin(&req, 11), -2);
    EXPECT_EQ(api.ReqUserLogin(&req, 12), 0);
    EXPECT_EQ(api.ReqUserLogin(&req, 13), -1);
    ASSERT_EQ(backend.user_login_requests.size(), 3u);
    EXPECT_EQ(backend.user_login_requests[0].request_id, 11);
    EXPECT_EQ(backend.user_login_requests[1].request_id, 12);
    EXPECT_EQ(backend.user_login_requests[2].request_id, 13);
    EXPECT_EQ(std::string(backend.user_login_requests[0].field.BrokerID), "9999");
    EXPECT_EQ(std::string(backend.user_login_requests[0].field.UserID), "acc1");
    EXPECT_EQ(std::string(backend.user_login_requests[0].field.Password), "secret");
    // 只有返回码 0 的那次请求消费脚本并生成待泵回调。
    EXPECT_EQ(backend.pending_callback_count(), 1u);

    auto callback = backend.take_next_callback(0);
    ASSERT_TRUE(callback.has_value());
    EXPECT_EQ(callback->kind, FakeMdCallbackKind::kRspUserLogin);
    EXPECT_EQ(callback->request_id, 12);
    EXPECT_TRUE(callback->is_last);
    ASSERT_TRUE(callback->rsp_info.has_value());
    EXPECT_EQ(callback->rsp_info->ErrorID, 0);
    ASSERT_TRUE(callback->rsp_user_login.has_value());
    EXPECT_EQ(std::string(callback->rsp_user_login->TradingDay), "20261009");
    EXPECT_EQ(std::string(callback->rsp_user_login->SysVersion), "v6.7.13");
    EXPECT_EQ(std::string(callback->rsp_user_login->BrokerID), "9999");
    EXPECT_EQ(std::string(callback->rsp_user_login->UserID), "acc1");

    // 空指针不记录请求，也不产生回调。
    backend.login_return_codes = {0};
    EXPECT_EQ(api.ReqUserLogin(nullptr, 14), 0);
    EXPECT_EQ(backend.user_login_requests.size(), 3u);
    EXPECT_EQ(backend.pending_callback_count(), 0u);
}

TEST(MdFakeCtpLibTest, SubscribeAndUnsubscribeDefaultHappyPath) {
    FakeMdBackend backend;
    FakeMdApi api(backend);
    char if2506[] = "IF2506";
    char ic2506[] = "IC2506";
    char* instruments[] = {if2506, ic2506};

    EXPECT_EQ(api.SubscribeMarketData(instruments, 2), 0);
    ASSERT_EQ(backend.subscribe_requests.size(), 1u);
    EXPECT_EQ(backend.subscribe_requests[0].instruments,
              (std::vector<std::string>{"IF2506", "IC2506"}));
    ASSERT_EQ(backend.pending_callback_count(), 2u);
    auto first = backend.take_next_callback(0);
    auto second = backend.take_next_callback(0);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(first->kind, FakeMdCallbackKind::kRspSubMarketData);
    EXPECT_EQ(second->kind, FakeMdCallbackKind::kRspSubMarketData);
    ASSERT_TRUE(first->specific_instrument.has_value());
    ASSERT_TRUE(second->specific_instrument.has_value());
    EXPECT_EQ(std::string(first->specific_instrument->InstrumentID), "IF2506");
    EXPECT_EQ(std::string(second->specific_instrument->InstrumentID), "IC2506");
    ASSERT_TRUE(first->rsp_info.has_value());
    EXPECT_EQ(first->rsp_info->ErrorID, 0);

    EXPECT_EQ(api.UnSubscribeMarketData(instruments, 2), 0);
    ASSERT_EQ(backend.unsubscribe_requests.size(), 1u);
    EXPECT_EQ(backend.unsubscribe_requests[0].instruments,
              (std::vector<std::string>{"IF2506", "IC2506"}));
    ASSERT_EQ(backend.pending_callback_count(), 2u);
    auto unsub = backend.take_next_callback(0);
    ASSERT_TRUE(unsub.has_value());
    EXPECT_EQ(unsub->kind, FakeMdCallbackKind::kRspUnSubMarketData);
    ASSERT_TRUE(unsub->specific_instrument.has_value());
    EXPECT_EQ(std::string(unsub->specific_instrument->InstrumentID), "IF2506");
    auto unsub2 = backend.take_next_callback(0);
    ASSERT_TRUE(unsub2.has_value());
    EXPECT_EQ(unsub2->kind, FakeMdCallbackKind::kRspUnSubMarketData);
    ASSERT_TRUE(unsub2->specific_instrument.has_value());
    EXPECT_EQ(std::string(unsub2->specific_instrument->InstrumentID), "IC2506");
    EXPECT_EQ(backend.pending_callback_count(), 0u);

    // 返回非 0：仍记录请求，但不消费步骤/不生成回调。
    backend.subscribe_return_codes = {-3};
    EXPECT_EQ(api.SubscribeMarketData(instruments, 2), -3);
    EXPECT_EQ(backend.subscribe_requests.size(), 2u);
    EXPECT_EQ(backend.pending_callback_count(), 0u);
    EXPECT_EQ(backend.unsubscribe_return_code, 0);
}

TEST(MdFakeCtpLibTest, FaultStepsAndReversedDelivery) {
    FakeMdBackend backend;
    FakeMdApi api(backend);
    char if2506[] = "IF2506";
    char ic2506[] = "IC2506";
    char* instruments[] = {if2506, ic2506};

    // 拒绝：每个合约一条带错误码的确认回调。
    backend.push_step(FakeMdRequestKind::kSubscribeMarketData,
                      FakeMdStep::reject(42, "no privilege"));
    EXPECT_EQ(api.SubscribeMarketData(instruments, 2), 0);
    ASSERT_EQ(backend.pending_callback_count(), 2u);
    auto reject1 = backend.take_next_callback(0);
    auto reject2 = backend.take_next_callback(0);
    ASSERT_TRUE(reject1.has_value() && reject2.has_value());
    ASSERT_TRUE(reject1->rsp_info.has_value());
    EXPECT_EQ(reject1->rsp_info->ErrorID, 42);
    EXPECT_EQ(std::string(reject1->rsp_info->ErrorMsg), "no privilege");

    // OnRspError 步骤：单条错误响应。
    backend.push_step(FakeMdRequestKind::kSubscribeMarketData,
                      FakeMdStep::rsp_error(7, "bad request").reversed());
    EXPECT_EQ(api.SubscribeMarketData(instruments, 2), 0);
    auto rsp_error = backend.take_next_callback(0);
    ASSERT_TRUE(rsp_error.has_value());
    EXPECT_EQ(rsp_error->kind, FakeMdCallbackKind::kRspError);
    ASSERT_TRUE(rsp_error->rsp_info.has_value());
    EXPECT_EQ(rsp_error->rsp_info->ErrorID, 7);

    // 超时步骤：不产生回调。
    backend.push_step(FakeMdRequestKind::kSubscribeMarketData, FakeMdStep::timeout());
    EXPECT_EQ(api.SubscribeMarketData(instruments, 2), 0);
    EXPECT_EQ(backend.pending_callback_count(), 0u);

    // 延迟 + 乱序：默认 happy path 回调倒序交付，到期时刻 = now + delay。
    backend.set_clock([] { return std::int64_t{100}; });
    backend.push_step(FakeMdRequestKind::kUnSubscribeMarketData,
                      FakeMdStep::happy().with_delay(std::chrono::milliseconds(50)).reversed());
    EXPECT_EQ(api.UnSubscribeMarketData(instruments, 2), 0);
    EXPECT_EQ(backend.next_callback_due_ms(), std::optional<std::int64_t>(150));
    EXPECT_FALSE(backend.take_next_callback(149).has_value());
    auto rev1 = backend.take_next_callback(150);
    auto rev2 = backend.take_next_callback(150);
    ASSERT_TRUE(rev1.has_value() && rev2.has_value());
    EXPECT_EQ(std::string(rev1->specific_instrument->InstrumentID), "IC2506");
    EXPECT_EQ(std::string(rev2->specific_instrument->InstrumentID), "IF2506");
}

TEST(MdFakeCtpLibTest, ExplicitCallbackInjectionKindsAndFields) {
    FakeMdBackend backend;
    FakeMdApi api(backend);
    CThostFtdcMdSpi spi;
    api.RegisterSpi(&spi);

    backend.inject_front_connected();
    backend.inject_front_disconnected(0x1001);
    backend.inject_heartbeat_warning(30);

    CThostFtdcRspUserLoginField login{};
    set_text(login.TradingDay, "20261009");
    set_text(login.SysVersion, "v6.7.13");
    CThostFtdcRspInfoField info{};
    info.ErrorID = 3;
    set_text(info.ErrorMsg, "rejected");
    backend.inject_rsp_user_login(21, login, info, true);

    CThostFtdcUserLogoutField logout{};
    set_text(logout.BrokerID, "9999");
    backend.inject_rsp_user_logout(22, logout, std::nullopt, true);

    CThostFtdcRspInfoField error_info{};
    error_info.ErrorID = 9;
    set_text(error_info.ErrorMsg, "err");
    backend.inject_rsp_error(error_info, 23, true);

    CThostFtdcSpecificInstrumentField specific{};
    set_text(specific.InstrumentID, "IF2506");
    backend.inject_rsp_sub_market_data(24, specific, std::nullopt, true);
    backend.inject_rsp_unsub_market_data(25, specific, std::nullopt, true);

    const CThostFtdcDepthMarketDataField depth = make_depth_data();
    backend.inject_rtn_depth_market_data(depth);
    EXPECT_EQ(backend.pending_callback_count(), 9u);

    auto front_connected = backend.take_next_callback(0);
    auto front_disconnected = backend.take_next_callback(0);
    auto heartbeat = backend.take_next_callback(0);
    auto login_cb = backend.take_next_callback(0);
    auto logout_cb = backend.take_next_callback(0);
    auto error_cb = backend.take_next_callback(0);
    auto sub_cb = backend.take_next_callback(0);
    auto unsub_cb = backend.take_next_callback(0);
    auto depth_cb = backend.take_next_callback(0);
    ASSERT_TRUE(front_connected && front_disconnected && heartbeat && login_cb && logout_cb &&
                error_cb && sub_cb && unsub_cb && depth_cb);
    EXPECT_EQ(front_connected->kind, FakeMdCallbackKind::kFrontConnected);
    EXPECT_EQ(front_disconnected->kind, FakeMdCallbackKind::kFrontDisconnected);
    EXPECT_EQ(front_disconnected->disconnect_reason, 0x1001);
    EXPECT_EQ(heartbeat->kind, FakeMdCallbackKind::kHeartBeatWarning);
    EXPECT_EQ(heartbeat->time_lapse, 30);
    EXPECT_EQ(login_cb->kind, FakeMdCallbackKind::kRspUserLogin);
    EXPECT_EQ(login_cb->request_id, 21);
    ASSERT_TRUE(login_cb->rsp_info.has_value());
    EXPECT_EQ(login_cb->rsp_info->ErrorID, 3);
    ASSERT_TRUE(login_cb->rsp_user_login.has_value());
    EXPECT_EQ(std::string(login_cb->rsp_user_login->TradingDay), "20261009");
    EXPECT_EQ(logout_cb->kind, FakeMdCallbackKind::kRspUserLogout);
    EXPECT_EQ(logout_cb->request_id, 22);
    ASSERT_TRUE(logout_cb->user_logout.has_value());
    EXPECT_EQ(std::string(logout_cb->user_logout->BrokerID), "9999");
    EXPECT_EQ(error_cb->kind, FakeMdCallbackKind::kRspError);
    EXPECT_EQ(error_cb->request_id, 23);
    EXPECT_EQ(sub_cb->kind, FakeMdCallbackKind::kRspSubMarketData);
    EXPECT_EQ(sub_cb->request_id, 24);
    EXPECT_EQ(unsub_cb->kind, FakeMdCallbackKind::kRspUnSubMarketData);
    EXPECT_EQ(unsub_cb->request_id, 25);
    EXPECT_EQ(depth_cb->kind, FakeMdCallbackKind::kRtnDepthMarketData);
    ASSERT_TRUE(depth_cb->depth_market_data.has_value());
    EXPECT_EQ(std::string(depth_cb->depth_market_data->InstrumentID), "IF2506");
    EXPECT_DOUBLE_EQ(depth_cb->depth_market_data->LastPrice, 3900.5);

    // reset 清空记录/控制面/步骤/待泵回调与 payload 覆盖，但保留注入时钟。
    backend.set_clock([] { return std::int64_t{777}; });
    backend.login_trading_day = "20991231";
    backend.login_sys_version = "custom";
    backend.login_return_code = -5;
    backend.subscribe_return_code = -6;
    backend.unsubscribe_return_code = -7;
    backend.inject_front_connected();
    backend.push_step(FakeMdRequestKind::kUserLogin, FakeMdStep::timeout());
    backend.reset();
    {
        auto guard = backend.lock();
        EXPECT_EQ(backend.now_ms(), 777);
        EXPECT_TRUE(backend.user_login_requests.empty());
        EXPECT_TRUE(backend.subscribe_requests.empty());
        EXPECT_TRUE(backend.unsubscribe_requests.empty());
        EXPECT_EQ(backend.login_return_code, 0);
        EXPECT_EQ(backend.subscribe_return_code, 0);
        EXPECT_EQ(backend.unsubscribe_return_code, 0);
        EXPECT_FALSE(backend.init_called);
        EXPECT_FALSE(backend.released);
        EXPECT_EQ(backend.registered_spi, nullptr);
        EXPECT_TRUE(backend.registered_fronts.empty());
        EXPECT_EQ(backend.pending_callback_count(), 0u);
        EXPECT_EQ(backend.login_trading_day, "20261009");
        EXPECT_EQ(backend.login_sys_version, "v6.7.13");
    }
}
