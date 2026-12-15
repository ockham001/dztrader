/**
 * @file td_fake_ctp_lib_test.cpp
 * @brief 假 CTP 库最小自检（#906 / ADR 0085 决策 1；#907 扩展报单/查询请求；#908 扩展
 * 握手/结算/资金请求；#909 扩展默认 happy path / 故障注入 / 显式脚本 / 虚拟时钟到期交付）。
 *
 * 范围：验证链接期假 CTP 库本身的可创建 / 释放、`ReqOrderAction` / `ReqOrderInsert` /
 * `ReqQryInstrument` / `ReqQryInvestorPosition` / `ReqAuthenticate` / `ReqUserLogin` /
 * `ReqSettlementInfoConfirm` / `ReqQrySettlementInfo` / `ReqQryTradingAccount` 的请求记录与
 * 返回码配置（含 `ReqOrderInsert` 的 FIFO 覆盖队列、`ReqQrySettlementInfo` 的异常注入开关）、
 * 以及控制面调用（RegisterSpi / RegisterFront / Init / reset）的记录语义；#909 起还覆盖
 * 默认 happy path 应答入队与到期交付、payload 配置覆盖、FakeStep 故障注入（拒绝 /
 * OnRspError / 超时 / 迟到 / 断线 / 乱序）、flow script 与按种类步骤优先级、各请求返回码
 * FIFO 队列、显式回调注入与 reset 恢复默认（保留注入时钟）。
 * 撤单与报单校验测试的业务断言分别在 td_cancel_order_test.cpp /
 * td_place_order_validation_test.cpp； 生成 stub 与厂商头的一致性由 `python3
 * scripts/gen_fake_ctp_stubs.py --check` 机械校验——
 * 两者分工：这里钉运行时语义，脚本钉编译契约新鲜度，不做编译期反射。
 */

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "fake_ctp/fake_ctp_backend.h"
#include "fake_ctp/fake_trader_api.h"

using namespace dztrader::ctp::test;

namespace {

constexpr std::int64_t kDefaultReplyDelayMs = FakeCtpBackend::kDefaultReplyDelay.count();

const std::vector<FakeRequestKind>& all_request_kinds() {
    static const std::vector<FakeRequestKind> kinds = {
        FakeRequestKind::kAuthenticate,        FakeRequestKind::kUserLogin,
        FakeRequestKind::kSettlementConfirm,   FakeRequestKind::kQryInstrument,
        FakeRequestKind::kQryInvestorPosition, FakeRequestKind::kQryTradingAccount,
        FakeRequestKind::kQrySettlementInfo,
    };
    return kinds;
}

struct ReturnCodeBinding {
    int* scalar = nullptr;
    std::deque<int>* queue = nullptr;
};

ReturnCodeBinding return_code_binding(FakeCtpBackend& backend, FakeRequestKind kind) {
    switch (kind) {
        case FakeRequestKind::kAuthenticate:
            return {&backend.authenticate_return_code, &backend.authenticate_return_codes};
        case FakeRequestKind::kUserLogin:
            return {&backend.login_return_code, &backend.login_return_codes};
        case FakeRequestKind::kSettlementConfirm:
            return {&backend.settlement_confirm_return_code,
                    &backend.settlement_confirm_return_codes};
        case FakeRequestKind::kQryInstrument:
            return {&backend.instrument_query_return_code, &backend.instrument_query_return_codes};
        case FakeRequestKind::kQryInvestorPosition:
            return {&backend.position_query_return_code, &backend.position_query_return_codes};
        case FakeRequestKind::kQryTradingAccount:
            return {&backend.trading_account_query_return_code,
                    &backend.trading_account_query_return_codes};
        case FakeRequestKind::kQrySettlementInfo:
            return {&backend.settlement_info_query_return_code,
                    &backend.settlement_info_query_return_codes};
    }
    return {};
}

FakeCallbackKind expected_rsp_kind(FakeRequestKind kind) {
    switch (kind) {
        case FakeRequestKind::kAuthenticate:
            return FakeCallbackKind::kRspAuthenticate;
        case FakeRequestKind::kUserLogin:
            return FakeCallbackKind::kRspUserLogin;
        case FakeRequestKind::kSettlementConfirm:
            return FakeCallbackKind::kRspSettlementInfoConfirm;
        case FakeRequestKind::kQryInstrument:
            return FakeCallbackKind::kRspQryInstrument;
        case FakeRequestKind::kQryInvestorPosition:
            return FakeCallbackKind::kRspQryInvestorPosition;
        case FakeRequestKind::kQryTradingAccount:
            return FakeCallbackKind::kRspQryTradingAccount;
        case FakeRequestKind::kQrySettlementInfo:
            return FakeCallbackKind::kRspQrySettlementInfo;
    }
    return FakeCallbackKind::kRspError;
}

int send_request(FakeTraderApi& api, FakeRequestKind kind, int request_id) {
    switch (kind) {
        case FakeRequestKind::kAuthenticate: {
            CThostFtdcReqAuthenticateField field{};
            std::strcpy(field.BrokerID, "9999");
            std::strcpy(field.UserID, "acc1");
            std::strcpy(field.AppID, "app1");
            std::strcpy(field.AuthCode, "auth1");
            return api.ReqAuthenticate(&field, request_id);
        }
        case FakeRequestKind::kUserLogin: {
            CThostFtdcReqUserLoginField field{};
            std::strcpy(field.BrokerID, "9999");
            std::strcpy(field.UserID, "acc1");
            std::strcpy(field.Password, "secret");
            std::strcpy(field.TradingDay, "20261216");
            return api.ReqUserLogin(&field, request_id);
        }
        case FakeRequestKind::kSettlementConfirm: {
            CThostFtdcSettlementInfoConfirmField field{};
            std::strcpy(field.BrokerID, "9999");
            std::strcpy(field.InvestorID, "acc1");
            std::strcpy(field.ConfirmDate, "20261216");
            std::strcpy(field.ConfirmTime, "09:30:00");
            return api.ReqSettlementInfoConfirm(&field, request_id);
        }
        case FakeRequestKind::kQryInstrument: {
            CThostFtdcQryInstrumentField field{};
            std::strcpy(field.InstrumentID, "rb2701");
            std::strcpy(field.ExchangeID, "SHFE");
            return api.ReqQryInstrument(&field, request_id);
        }
        case FakeRequestKind::kQryInvestorPosition: {
            CThostFtdcQryInvestorPositionField field{};
            std::strcpy(field.BrokerID, "9999");
            std::strcpy(field.InvestorID, "acc1");
            std::strcpy(field.InstrumentID, "rb2701");
            return api.ReqQryInvestorPosition(&field, request_id);
        }
        case FakeRequestKind::kQryTradingAccount: {
            CThostFtdcQryTradingAccountField field{};
            std::strcpy(field.BrokerID, "9999");
            std::strcpy(field.InvestorID, "acc1");
            std::strcpy(field.CurrencyID, "CNY");
            return api.ReqQryTradingAccount(&field, request_id);
        }
        case FakeRequestKind::kQrySettlementInfo: {
            CThostFtdcQrySettlementInfoField field{};
            std::strcpy(field.BrokerID, "9999");
            std::strcpy(field.InvestorID, "acc1");
            std::strcpy(field.TradingDay, "20261216");
            return api.ReqQrySettlementInfo(&field, request_id);
        }
    }
    return -999;
}

int send_null_request(FakeTraderApi& api, FakeRequestKind kind, int request_id) {
    switch (kind) {
        case FakeRequestKind::kAuthenticate:
            return api.ReqAuthenticate(nullptr, request_id);
        case FakeRequestKind::kUserLogin:
            return api.ReqUserLogin(nullptr, request_id);
        case FakeRequestKind::kSettlementConfirm:
            return api.ReqSettlementInfoConfirm(nullptr, request_id);
        case FakeRequestKind::kQryInstrument:
            return api.ReqQryInstrument(nullptr, request_id);
        case FakeRequestKind::kQryInvestorPosition:
            return api.ReqQryInvestorPosition(nullptr, request_id);
        case FakeRequestKind::kQryTradingAccount:
            return api.ReqQryTradingAccount(nullptr, request_id);
        case FakeRequestKind::kQrySettlementInfo:
            return api.ReqQrySettlementInfo(nullptr, request_id);
    }
    return -999;
}

std::size_t request_count(const FakeCtpBackend& backend, FakeRequestKind kind) {
    switch (kind) {
        case FakeRequestKind::kAuthenticate:
            return backend.authenticate_requests.size();
        case FakeRequestKind::kUserLogin:
            return backend.user_login_requests.size();
        case FakeRequestKind::kSettlementConfirm:
            return backend.settlement_confirm_requests.size();
        case FakeRequestKind::kQryInstrument:
            return backend.instrument_query_requests.size();
        case FakeRequestKind::kQryInvestorPosition:
            return backend.position_query_requests.size();
        case FakeRequestKind::kQryTradingAccount:
            return backend.trading_account_query_requests.size();
        case FakeRequestKind::kQrySettlementInfo:
            return backend.settlement_info_query_requests.size();
    }
    return 0u;
}

std::int64_t last_request_clock_ms(const FakeCtpBackend& backend, FakeRequestKind kind) {
    switch (kind) {
        case FakeRequestKind::kAuthenticate:
            return backend.authenticate_requests.back().clock_ms;
        case FakeRequestKind::kUserLogin:
            return backend.user_login_requests.back().clock_ms;
        case FakeRequestKind::kSettlementConfirm:
            return backend.settlement_confirm_requests.back().clock_ms;
        case FakeRequestKind::kQryInstrument:
            return backend.instrument_query_requests.back().clock_ms;
        case FakeRequestKind::kQryInvestorPosition:
            return backend.position_query_requests.back().clock_ms;
        case FakeRequestKind::kQryTradingAccount:
            return backend.trading_account_query_requests.back().clock_ms;
        case FakeRequestKind::kQrySettlementInfo:
            return backend.settlement_info_query_requests.back().clock_ms;
    }
    return -1;
}

std::vector<FakeCallback> take_all_due(FakeCtpBackend& backend, std::int64_t now_ms) {
    std::vector<FakeCallback> callbacks;
    while (auto callback = backend.take_next_callback(now_ms)) {
        callbacks.push_back(std::move(*callback));
    }
    return callbacks;
}

std::vector<FakeCallback> deliver_due_callbacks(FakeCtpBackend& backend) {
    const std::optional<std::int64_t> due = backend.next_callback_due_ms();
    if (!due.has_value()) {
        return {};
    }
    EXPECT_FALSE(backend.take_next_callback(*due - 1).has_value());
    return take_all_due(backend, *due);
}

}  // namespace

TEST(FakeCtpLibTest, StaticFactoryCreatesAndReleasesApi) {
    CThostFtdcTraderApi* api = CThostFtdcTraderApi::CreateFtdcTraderApi("");
    ASSERT_NE(api, nullptr);
    const char* version = CThostFtdcTraderApi::GetApiVersion();
    ASSERT_NE(version, nullptr);
    EXPECT_FALSE(std::string(version).empty());
    api->Release();

    // 再创建两次校验工厂每次返回新对象；两个指针在都释放前比较（不比较已 delete 的值）。
    CThostFtdcTraderApi* first = CThostFtdcTraderApi::CreateFtdcTraderApi("", true);
    CThostFtdcTraderApi* second = CThostFtdcTraderApi::CreateFtdcTraderApi("", true);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    EXPECT_NE(first, second);
    first->Release();
    second->Release();
}

TEST(FakeCtpLibTest, FakeApiIsConcreteAndRecordsOrderAction) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);

    CThostFtdcInputOrderActionField field{};
    std::strcpy(field.BrokerID, "9999");
    std::strcpy(field.InvestorID, "000001");
    std::strcpy(field.OrderRef, "000000000123");
    std::strcpy(field.ExchangeID, "SHFE");
    std::strcpy(field.OrderSysID, "    900001");
    std::strcpy(field.InstrumentID, "rb2501");
    std::strcpy(field.UserID, "user1");
    field.OrderActionRef = 7;
    field.RequestID = 5;
    field.FrontID = 11;
    field.SessionID = 1234;
    field.ActionFlag = THOST_FTDC_AF_Delete;
    field.LimitPrice = 3900.0;
    field.VolumeChange = 2;

    EXPECT_EQ(api.ReqOrderAction(&field, 42), 0);
    ASSERT_EQ(backend.cancel_requests.size(), 1u);
    const FakeCancelRequest& recorded = backend.cancel_requests[0];
    EXPECT_EQ(recorded.request_id, 42);
    EXPECT_STREQ(recorded.field.BrokerID, "9999");
    EXPECT_STREQ(recorded.field.InvestorID, "000001");
    EXPECT_STREQ(recorded.field.OrderRef, "000000000123");
    EXPECT_STREQ(recorded.field.ExchangeID, "SHFE");
    EXPECT_STREQ(recorded.field.OrderSysID, "    900001");
    EXPECT_STREQ(recorded.field.InstrumentID, "rb2501");
    EXPECT_STREQ(recorded.field.UserID, "user1");
    EXPECT_EQ(recorded.field.OrderActionRef, 7);
    EXPECT_EQ(recorded.field.RequestID, 5);
    EXPECT_EQ(recorded.field.FrontID, 11);
    EXPECT_EQ(recorded.field.SessionID, 1234);
    EXPECT_EQ(recorded.field.ActionFlag, THOST_FTDC_AF_Delete);
    EXPECT_DOUBLE_EQ(recorded.field.LimitPrice, 3900.0);
    EXPECT_EQ(recorded.field.VolumeChange, 2);

    backend.cancel_return_code = -3;
    EXPECT_EQ(api.ReqOrderAction(&field, 43), -3);
    ASSERT_EQ(backend.cancel_requests.size(), 2u);
    EXPECT_EQ(backend.cancel_requests[1].request_id, 43);
    EXPECT_STREQ(backend.cancel_requests[1].field.OrderSysID, "    900001");

    // 空指针不记录也不崩溃，仍返回配置的返码。
    EXPECT_EQ(api.ReqOrderAction(nullptr, 44), -3);
    EXPECT_EQ(backend.cancel_requests.size(), 2u);
}

TEST(FakeCtpLibTest, ControlCallsAreRecorded) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);

    CThostFtdcTraderSpi spi;
    char front[] = "tcp://127.0.0.1:41205";
    api.RegisterSpi(&spi);
    api.RegisterFront(front);
    api.RegisterFront(nullptr);
    api.Init();

    EXPECT_EQ(backend.registered_spi, &spi);
    ASSERT_EQ(backend.registered_fronts.size(), 1u);
    EXPECT_EQ(backend.registered_fronts[0], "tcp://127.0.0.1:41205");
    EXPECT_TRUE(backend.init_called);

    backend.cancel_return_code = -1;
    backend.cancel_requests.push_back(FakeCancelRequest{});
    backend.released = true;
    backend.reset();
    EXPECT_TRUE(backend.cancel_requests.empty());
    EXPECT_EQ(backend.cancel_return_code, 0);
    EXPECT_FALSE(backend.init_called);
    EXPECT_FALSE(backend.released);
    EXPECT_EQ(backend.registered_spi, nullptr);
    EXPECT_TRUE(backend.registered_fronts.empty());
}

TEST(FakeCtpLibTest, FakeApiRecordsOrderInsertAndQueriesWithReturnCodes) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);

    CThostFtdcInputOrderField order{};
    std::strcpy(order.BrokerID, "9999");
    std::strcpy(order.InvestorID, "acc1");
    std::strcpy(order.InstrumentID, "IF2506");
    std::strcpy(order.OrderRef, "000000000007");
    order.VolumeTotalOriginal = 3;
    order.LimitPrice = 3900.5;

    EXPECT_EQ(api.ReqOrderInsert(&order, 101), 0);
    ASSERT_EQ(backend.order_insert_requests.size(), 1u);
    const FakeOrderInsertRequest& first = backend.order_insert_requests[0];
    EXPECT_EQ(first.request_id, 101);
    EXPECT_STREQ(first.field.BrokerID, "9999");
    EXPECT_STREQ(first.field.InvestorID, "acc1");
    EXPECT_STREQ(first.field.InstrumentID, "IF2506");
    EXPECT_STREQ(first.field.OrderRef, "000000000007");
    EXPECT_EQ(first.field.VolumeTotalOriginal, 3);
    EXPECT_DOUBLE_EQ(first.field.LimitPrice, 3900.5);

    // 返回码默认值 + FIFO 覆盖队列：队列优先逐个弹出，耗尽后回落默认码。
    backend.order_insert_return_code = -2;
    backend.order_insert_return_codes = {0, -3};
    EXPECT_EQ(api.ReqOrderInsert(&order, 102), 0);
    EXPECT_EQ(api.ReqOrderInsert(&order, 103), -3);
    EXPECT_EQ(api.ReqOrderInsert(&order, 104), -2);
    ASSERT_EQ(backend.order_insert_requests.size(), 4u);
    EXPECT_EQ(backend.order_insert_requests[1].request_id, 102);
    EXPECT_EQ(backend.order_insert_requests[2].request_id, 103);
    EXPECT_EQ(backend.order_insert_requests[3].request_id, 104);
    EXPECT_TRUE(backend.order_insert_return_codes.empty());

    // 空指针不记录也不崩溃，仍返回默认码。
    EXPECT_EQ(api.ReqOrderInsert(nullptr, 105), -2);
    EXPECT_EQ(backend.order_insert_requests.size(), 4u);

    CThostFtdcQryInstrumentField instrument_query{};
    std::strcpy(instrument_query.InstrumentID, "rb2701");
    std::strcpy(instrument_query.ExchangeID, "SHFE");
    backend.instrument_query_return_code = -4;
    EXPECT_EQ(api.ReqQryInstrument(&instrument_query, 201), -4);
    ASSERT_EQ(backend.instrument_query_requests.size(), 1u);
    EXPECT_EQ(backend.instrument_query_requests[0].request_id, 201);
    EXPECT_STREQ(backend.instrument_query_requests[0].field.InstrumentID, "rb2701");
    EXPECT_STREQ(backend.instrument_query_requests[0].field.ExchangeID, "SHFE");
    EXPECT_EQ(api.ReqQryInstrument(nullptr, 202), -4);
    EXPECT_EQ(backend.instrument_query_requests.size(), 1u);

    CThostFtdcQryInvestorPositionField position_query{};
    std::strcpy(position_query.InstrumentID, "rb2701");
    std::strcpy(position_query.InvestorID, "acc1");
    backend.position_query_return_code = -5;
    EXPECT_EQ(api.ReqQryInvestorPosition(&position_query, 301), -5);
    ASSERT_EQ(backend.position_query_requests.size(), 1u);
    EXPECT_EQ(backend.position_query_requests[0].request_id, 301);
    EXPECT_STREQ(backend.position_query_requests[0].field.InstrumentID, "rb2701");
    EXPECT_STREQ(backend.position_query_requests[0].field.InvestorID, "acc1");
    EXPECT_EQ(api.ReqQryInvestorPosition(nullptr, 302), -5);
    EXPECT_EQ(backend.position_query_requests.size(), 1u);

    // reset() 一并清空新增的请求记录与返回码配置。
    backend.reset();
    EXPECT_TRUE(backend.order_insert_requests.empty());
    EXPECT_EQ(backend.order_insert_return_code, 0);
    EXPECT_TRUE(backend.order_insert_return_codes.empty());
    EXPECT_TRUE(backend.instrument_query_requests.empty());
    EXPECT_EQ(backend.instrument_query_return_code, 0);
    EXPECT_TRUE(backend.position_query_requests.empty());
    EXPECT_EQ(backend.position_query_return_code, 0);
}

TEST(FakeCtpLibTest, FakeApiRecordsHandshakeAndQueriesWithReturnCodes) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);

    CThostFtdcReqAuthenticateField auth{};
    std::strcpy(auth.BrokerID, "9999");
    std::strcpy(auth.UserID, "acc1");
    std::strcpy(auth.AppID, "app1");
    std::strcpy(auth.AuthCode, "auth1");
    backend.authenticate_return_code = -2;
    EXPECT_EQ(api.ReqAuthenticate(&auth, 11), -2);
    ASSERT_EQ(backend.authenticate_requests.size(), 1u);
    EXPECT_EQ(backend.authenticate_requests[0].request_id, 11);
    EXPECT_STREQ(backend.authenticate_requests[0].field.BrokerID, "9999");
    EXPECT_STREQ(backend.authenticate_requests[0].field.UserID, "acc1");
    EXPECT_STREQ(backend.authenticate_requests[0].field.AppID, "app1");
    EXPECT_STREQ(backend.authenticate_requests[0].field.AuthCode, "auth1");
    // 空指针不记录也不崩溃，仍返回配置的返码。
    EXPECT_EQ(api.ReqAuthenticate(nullptr, 12), -2);
    EXPECT_EQ(backend.authenticate_requests.size(), 1u);

    CThostFtdcReqUserLoginField login{};
    std::strcpy(login.BrokerID, "9999");
    std::strcpy(login.UserID, "acc1");
    std::strcpy(login.Password, "secret");
    std::strcpy(login.TradingDay, "20261216");
    backend.login_return_code = -3;
    EXPECT_EQ(api.ReqUserLogin(&login, 21), -3);
    ASSERT_EQ(backend.user_login_requests.size(), 1u);
    EXPECT_EQ(backend.user_login_requests[0].request_id, 21);
    EXPECT_STREQ(backend.user_login_requests[0].field.BrokerID, "9999");
    EXPECT_STREQ(backend.user_login_requests[0].field.UserID, "acc1");
    EXPECT_STREQ(backend.user_login_requests[0].field.Password, "secret");
    EXPECT_STREQ(backend.user_login_requests[0].field.TradingDay, "20261216");
    EXPECT_EQ(api.ReqUserLogin(nullptr, 22), -3);
    EXPECT_EQ(backend.user_login_requests.size(), 1u);

    CThostFtdcSettlementInfoConfirmField settlement_confirm{};
    std::strcpy(settlement_confirm.BrokerID, "9999");
    std::strcpy(settlement_confirm.InvestorID, "acc1");
    std::strcpy(settlement_confirm.ConfirmDate, "20261216");
    std::strcpy(settlement_confirm.ConfirmTime, "09:30:00");
    backend.settlement_confirm_return_code = -4;
    EXPECT_EQ(api.ReqSettlementInfoConfirm(&settlement_confirm, 31), -4);
    ASSERT_EQ(backend.settlement_confirm_requests.size(), 1u);
    EXPECT_EQ(backend.settlement_confirm_requests[0].request_id, 31);
    EXPECT_STREQ(backend.settlement_confirm_requests[0].field.BrokerID, "9999");
    EXPECT_STREQ(backend.settlement_confirm_requests[0].field.InvestorID, "acc1");
    EXPECT_STREQ(backend.settlement_confirm_requests[0].field.ConfirmDate, "20261216");
    EXPECT_STREQ(backend.settlement_confirm_requests[0].field.ConfirmTime, "09:30:00");
    EXPECT_EQ(api.ReqSettlementInfoConfirm(nullptr, 32), -4);
    EXPECT_EQ(backend.settlement_confirm_requests.size(), 1u);

    CThostFtdcQrySettlementInfoField settlement_query{};
    std::strcpy(settlement_query.BrokerID, "9999");
    std::strcpy(settlement_query.InvestorID, "acc1");
    std::strcpy(settlement_query.TradingDay, "20261216");
    backend.settlement_info_query_return_code = -5;
    EXPECT_EQ(api.ReqQrySettlementInfo(&settlement_query, 41), -5);
    ASSERT_EQ(backend.settlement_info_query_requests.size(), 1u);
    EXPECT_EQ(backend.settlement_info_query_requests[0].request_id, 41);
    EXPECT_STREQ(backend.settlement_info_query_requests[0].field.BrokerID, "9999");
    EXPECT_STREQ(backend.settlement_info_query_requests[0].field.InvestorID, "acc1");
    EXPECT_STREQ(backend.settlement_info_query_requests[0].field.TradingDay, "20261216");
    EXPECT_EQ(api.ReqQrySettlementInfo(nullptr, 42), -5);
    EXPECT_EQ(backend.settlement_info_query_requests.size(), 1u);

    // 异常注入开关：记录请求后抛出 runtime_error（记录仍落盘），供 OnRspError 边界用例使用。
    backend.settlement_info_query_throw = true;
    try {
        (void)api.ReqQrySettlementInfo(&settlement_query, 43);
        FAIL() << "ReqQrySettlementInfo must throw when settlement_info_query_throw is true";
    } catch (const std::runtime_error& ex) {
        EXPECT_STREQ(ex.what(), "fake settlement query send failed");
    }
    ASSERT_EQ(backend.settlement_info_query_requests.size(), 2u);
    EXPECT_EQ(backend.settlement_info_query_requests[1].request_id, 43);
    EXPECT_STREQ(backend.settlement_info_query_requests[1].field.InvestorID, "acc1");
    // 开关为 true 时空指针仍不记录、不抛异常，返回配置的返码。
    EXPECT_EQ(api.ReqQrySettlementInfo(nullptr, 44), -5);
    EXPECT_EQ(backend.settlement_info_query_requests.size(), 2u);

    CThostFtdcQryTradingAccountField account_query{};
    std::strcpy(account_query.BrokerID, "9999");
    std::strcpy(account_query.InvestorID, "acc1");
    std::strcpy(account_query.CurrencyID, "CNY");
    backend.trading_account_query_return_code = -6;
    EXPECT_EQ(api.ReqQryTradingAccount(&account_query, 51), -6);
    ASSERT_EQ(backend.trading_account_query_requests.size(), 1u);
    EXPECT_EQ(backend.trading_account_query_requests[0].request_id, 51);
    EXPECT_STREQ(backend.trading_account_query_requests[0].field.BrokerID, "9999");
    EXPECT_STREQ(backend.trading_account_query_requests[0].field.InvestorID, "acc1");
    EXPECT_STREQ(backend.trading_account_query_requests[0].field.CurrencyID, "CNY");
    EXPECT_EQ(api.ReqQryTradingAccount(nullptr, 52), -6);
    EXPECT_EQ(backend.trading_account_query_requests.size(), 1u);

    // reset() 一并清空新增的请求记录、返回码配置与异常开关。
    backend.reset();
    EXPECT_TRUE(backend.authenticate_requests.empty());
    EXPECT_EQ(backend.authenticate_return_code, 0);
    EXPECT_TRUE(backend.user_login_requests.empty());
    EXPECT_EQ(backend.login_return_code, 0);
    EXPECT_TRUE(backend.settlement_confirm_requests.empty());
    EXPECT_EQ(backend.settlement_confirm_return_code, 0);
    EXPECT_TRUE(backend.settlement_info_query_requests.empty());
    EXPECT_EQ(backend.settlement_info_query_return_code, 0);
    EXPECT_FALSE(backend.settlement_info_query_throw);
    EXPECT_TRUE(backend.trading_account_query_requests.empty());
    EXPECT_EQ(backend.trading_account_query_return_code, 0);
}

TEST(FakeCtpLibTest, DefaultHappyPathEnqueuesAndDeliversAtReplyDelay) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 0;
    backend.set_clock([&now] { return now; });

    const std::vector<FakeRequestKind>& kinds = all_request_kinds();
    ASSERT_EQ(kinds.size(), 7u);

    for (std::size_t i = 0; i < kinds.size(); ++i) {
        const FakeRequestKind kind = kinds[i];
        const int request_id = 100 + static_cast<int>(i);
        now = 1000 + static_cast<std::int64_t>(i) * 100;
        const std::int64_t requested_at = now;

        ASSERT_EQ(send_request(api, kind, request_id), 0);
        EXPECT_EQ(request_count(backend, kind), 1u);
        EXPECT_EQ(last_request_clock_ms(backend, kind), requested_at);
        EXPECT_GT(backend.pending_callback_count(), 0u);
        ASSERT_TRUE(backend.next_callback_due_ms().has_value());
        EXPECT_EQ(*backend.next_callback_due_ms(), requested_at + kDefaultReplyDelayMs);
        EXPECT_FALSE(backend.take_next_callback(now).has_value());
        EXPECT_FALSE(
            backend.take_next_callback(requested_at + kDefaultReplyDelayMs - 1).has_value());

        now = requested_at + kDefaultReplyDelayMs;
        auto callbacks = take_all_due(backend, now);
        ASSERT_EQ(callbacks.size(), 1u);
        const FakeCallback& callback = callbacks[0];
        EXPECT_EQ(callback.kind, expected_rsp_kind(kind));
        EXPECT_EQ(callback.request_id, request_id);
        EXPECT_TRUE(callback.is_last);
        ASSERT_TRUE(callback.rsp_info.has_value());
        EXPECT_EQ(callback.rsp_info->ErrorID, 0);

        switch (kind) {
            case FakeRequestKind::kAuthenticate:
                ASSERT_TRUE(callback.rsp_authenticate.has_value());
                EXPECT_STREQ(callback.rsp_authenticate->BrokerID, "9999");
                EXPECT_STREQ(callback.rsp_authenticate->UserID, "acc1");
                EXPECT_STREQ(callback.rsp_authenticate->AppID, "app1");
                EXPECT_EQ(callback.rsp_authenticate->AppType, 1);
                break;
            case FakeRequestKind::kUserLogin:
                ASSERT_TRUE(callback.rsp_user_login.has_value());
                EXPECT_STREQ(callback.rsp_user_login->TradingDay, "20261009");
                EXPECT_STREQ(callback.rsp_user_login->LoginTime, "09:00:00");
                EXPECT_STREQ(callback.rsp_user_login->MaxOrderRef, "0");
                EXPECT_EQ(callback.rsp_user_login->FrontID, 1);
                EXPECT_EQ(callback.rsp_user_login->SessionID, 1);
                EXPECT_STREQ(callback.rsp_user_login->BrokerID, "9999");
                EXPECT_STREQ(callback.rsp_user_login->UserID, "acc1");
                break;
            case FakeRequestKind::kSettlementConfirm:
                ASSERT_TRUE(callback.settlement_confirm.has_value());
                EXPECT_STREQ(callback.settlement_confirm->ConfirmDate, "20261009");
                EXPECT_STREQ(callback.settlement_confirm->ConfirmTime, "09:00:00");
                EXPECT_STREQ(callback.settlement_confirm->BrokerID, "9999");
                EXPECT_STREQ(callback.settlement_confirm->InvestorID, "acc1");
                break;
            case FakeRequestKind::kQryInstrument:
                ASSERT_TRUE(callback.instrument.has_value());
                EXPECT_STREQ(callback.instrument->InstrumentID, "IF2506");
                EXPECT_STREQ(callback.instrument->ExchangeID, "CFFEX");
                EXPECT_STREQ(callback.instrument->ProductID, "IF2506");
                EXPECT_STREQ(callback.instrument->InstrumentName, "IF2506");
                EXPECT_EQ(callback.instrument->ProductClass, THOST_FTDC_PC_Futures);
                EXPECT_DOUBLE_EQ(callback.instrument->PriceTick, 0.2);
                EXPECT_EQ(callback.instrument->VolumeMultiple, 300);
                EXPECT_EQ(callback.instrument->MinLimitOrderVolume, 1);
                EXPECT_EQ(callback.instrument->MaxLimitOrderVolume, 500);
                EXPECT_EQ(callback.instrument->MinMarketOrderVolume, 1);
                EXPECT_EQ(callback.instrument->MaxMarketOrderVolume, 500);
                EXPECT_EQ(callback.instrument->IsTrading, 1);
                EXPECT_EQ(callback.instrument->PositionDateType, THOST_FTDC_PDT_UseHistory);
                break;
            case FakeRequestKind::kQryInvestorPosition:
                ASSERT_TRUE(callback.investor_position.has_value());
                EXPECT_STREQ(callback.investor_position->InstrumentID, "IF2506");
                EXPECT_STREQ(callback.investor_position->ExchangeID, "CFFEX");
                EXPECT_EQ(callback.investor_position->PosiDirection, THOST_FTDC_PD_Long);
                EXPECT_EQ(callback.investor_position->Position, 2);
                EXPECT_EQ(callback.investor_position->TodayPosition, 1);
                EXPECT_EQ(callback.investor_position->YdPosition, 1);
                EXPECT_DOUBLE_EQ(callback.investor_position->PositionCost, 2.0 * 300.0 * 3900.0);
                EXPECT_EQ(callback.investor_position->LongFrozen, 0);
                EXPECT_EQ(callback.investor_position->ShortFrozen, 0);
                break;
            case FakeRequestKind::kQryTradingAccount:
                ASSERT_TRUE(callback.trading_account.has_value());
                EXPECT_STREQ(callback.trading_account->AccountID, "");
                EXPECT_DOUBLE_EQ(callback.trading_account->Balance, 100000.0);
                EXPECT_DOUBLE_EQ(callback.trading_account->Available, 85000.0);
                EXPECT_DOUBLE_EQ(callback.trading_account->CurrMargin, 15000.0);
                break;
            case FakeRequestKind::kQrySettlementInfo:
                ASSERT_TRUE(callback.settlement_info.has_value());
                EXPECT_STREQ(callback.settlement_info->TradingDay, "20261009");
                EXPECT_STREQ(callback.settlement_info->Content, "settlement\n");
                EXPECT_EQ(callback.settlement_info->SettlementID, 1);
                EXPECT_EQ(callback.settlement_info->SequenceNo, 1);
                EXPECT_STREQ(callback.settlement_info->CurrencyID, "CNY");
                EXPECT_STREQ(callback.settlement_info->BrokerID, "9999");
                EXPECT_STREQ(callback.settlement_info->InvestorID, "acc1");
                break;
        }

        EXPECT_EQ(backend.pending_callback_count(), 0u);
        EXPECT_FALSE(backend.next_callback_due_ms().has_value());
        EXPECT_FALSE(backend.take_next_callback(now + 1000).has_value());
    }
}

TEST(FakeCtpLibTest, NonZeroReturnCodeDoesNotEnqueueOrConsumeStep) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 500;
    backend.set_clock([&now] { return now; });

    const std::vector<FakeRequestKind>& kinds = all_request_kinds();
    for (std::size_t i = 0; i < kinds.size(); ++i) {
        const FakeRequestKind kind = kinds[i];
        const int error_id = 700 + static_cast<int>(i);
        backend.push_step(kind, FakeStep::reject(error_id, "step kept for retry"));
        ReturnCodeBinding binding = return_code_binding(backend, kind);
        ASSERT_NE(binding.scalar, nullptr);
        *binding.scalar = -2;

        now += 50;
        EXPECT_EQ(send_request(api, kind, 100 + static_cast<int>(i)), -2);
        EXPECT_EQ(request_count(backend, kind), 1u);
        EXPECT_EQ(last_request_clock_ms(backend, kind), now);
        EXPECT_EQ(backend.pending_callback_count(), 0u);
        EXPECT_FALSE(backend.next_callback_due_ms().has_value());
        EXPECT_FALSE(backend.take_next_callback(now + kDefaultReplyDelayMs).has_value());

        // 恢复返回码 0 后重发：此前未被消费的 reject 步骤仍然生效。
        *binding.scalar = 0;
        now += 50;
        EXPECT_EQ(send_request(api, kind, 200 + static_cast<int>(i)), 0);
        EXPECT_EQ(request_count(backend, kind), 2u);
        EXPECT_EQ(last_request_clock_ms(backend, kind), now);
        EXPECT_EQ(backend.pending_callback_count(), 1u);
        ASSERT_TRUE(backend.next_callback_due_ms().has_value());
        EXPECT_EQ(*backend.next_callback_due_ms(), now + kDefaultReplyDelayMs);
        EXPECT_FALSE(backend.take_next_callback(now).has_value());

        auto callbacks = deliver_due_callbacks(backend);
        ASSERT_EQ(callbacks.size(), 1u);
        EXPECT_EQ(callbacks[0].kind, expected_rsp_kind(kind));
        EXPECT_EQ(callbacks[0].request_id, 200 + static_cast<int>(i));
        ASSERT_TRUE(callbacks[0].rsp_info.has_value());
        EXPECT_EQ(callbacks[0].rsp_info->ErrorID, error_id);
        EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "step kept for retry");
    }
}

TEST(FakeCtpLibTest, LoginAndSettlementPayloadConfiguration) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 0;
    backend.set_clock([&now] { return now; });

    backend.login_trading_day = "20261216";
    backend.login_time = "08:30:15";
    backend.login_max_order_ref = "12345";
    backend.login_front_id = 7;
    backend.login_session_id = 99;

    ASSERT_EQ(send_request(api, FakeRequestKind::kUserLogin, 21), 0);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), now + kDefaultReplyDelayMs);
    auto callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspUserLogin);
    EXPECT_EQ(callbacks[0].request_id, 21);
    ASSERT_TRUE(callbacks[0].rsp_user_login.has_value());
    EXPECT_STREQ(callbacks[0].rsp_user_login->TradingDay, "20261216");
    EXPECT_STREQ(callbacks[0].rsp_user_login->LoginTime, "08:30:15");
    EXPECT_STREQ(callbacks[0].rsp_user_login->MaxOrderRef, "12345");
    EXPECT_EQ(callbacks[0].rsp_user_login->FrontID, 7);
    EXPECT_EQ(callbacks[0].rsp_user_login->SessionID, 99);
    EXPECT_STREQ(callbacks[0].rsp_user_login->BrokerID, "9999");
    EXPECT_STREQ(callbacks[0].rsp_user_login->UserID, "acc1");

    // 显式配置时优先于 login_trading_day。
    backend.settlement_confirm_date = "20261215";
    backend.settlement_trading_day = "20261214";

    ASSERT_EQ(send_request(api, FakeRequestKind::kSettlementConfirm, 31), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspSettlementInfoConfirm);
    EXPECT_EQ(callbacks[0].request_id, 31);
    ASSERT_TRUE(callbacks[0].settlement_confirm.has_value());
    EXPECT_STREQ(callbacks[0].settlement_confirm->ConfirmDate, "20261215");
    EXPECT_STREQ(callbacks[0].settlement_confirm->ConfirmTime, "08:30:15");
    EXPECT_STREQ(callbacks[0].settlement_confirm->BrokerID, "9999");
    EXPECT_STREQ(callbacks[0].settlement_confirm->InvestorID, "acc1");

    ASSERT_EQ(send_request(api, FakeRequestKind::kQrySettlementInfo, 41), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQrySettlementInfo);
    EXPECT_EQ(callbacks[0].request_id, 41);
    ASSERT_TRUE(callbacks[0].settlement_info.has_value());
    EXPECT_STREQ(callbacks[0].settlement_info->TradingDay, "20261214");
    EXPECT_STREQ(callbacks[0].settlement_info->Content, "settlement\n");
    EXPECT_STREQ(callbacks[0].settlement_info->BrokerID, "9999");
    EXPECT_STREQ(callbacks[0].settlement_info->InvestorID, "acc1");

    // 为空时回落到 login_trading_day。
    backend.settlement_confirm_date.clear();
    backend.settlement_trading_day.clear();

    ASSERT_EQ(send_request(api, FakeRequestKind::kSettlementConfirm, 32), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    ASSERT_TRUE(callbacks[0].settlement_confirm.has_value());
    EXPECT_STREQ(callbacks[0].settlement_confirm->ConfirmDate, "20261216");

    ASSERT_EQ(send_request(api, FakeRequestKind::kQrySettlementInfo, 42), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    ASSERT_TRUE(callbacks[0].settlement_info.has_value());
    EXPECT_STREQ(callbacks[0].settlement_info->TradingDay, "20261216");
}

TEST(FakeCtpLibTest, QueryPayloadConfigurationShapes) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 0;
    backend.set_clock([&now] { return now; });

    // 合约多行：每行一条回调、仅最后一条 is_last=true、按配置顺序交付。
    backend.instruments = {
        FakeInstrumentSeed{.instrument_id = "IF2506",
                           .exchange_id = "CFFEX",
                           .product_id = "IF",
                           .instrument_name = "CSI300",
                           .product_class = THOST_FTDC_PC_Futures,
                           .price_tick = 0.2,
                           .volume_multiple = 300,
                           .min_limit_order_volume = 2,
                           .max_limit_order_volume = 500,
                           .min_market_order_volume = 3,
                           .max_market_order_volume = 400,
                           .is_trading = 1,
                           .position_date_type = THOST_FTDC_PDT_UseHistory},
        FakeInstrumentSeed{.instrument_id = "IC2506",
                           .exchange_id = "CFFEX",
                           .price_tick = 0.4,
                           .volume_multiple = 200,
                           .is_trading = 1,
                           .position_date_type = THOST_FTDC_PDT_NoUseHistory},
        FakeInstrumentSeed{.instrument_id = "rb2510",
                           .exchange_id = "SHFE",
                           .product_id = "rb",
                           .instrument_name = "rebar",
                           .price_tick = 1.0,
                           .volume_multiple = 10,
                           .is_trading = 0,
                           .position_date_type = THOST_FTDC_PDT_UseHistory},
    };
    now = 1000;
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInstrument, 51), 0);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), now + kDefaultReplyDelayMs);
    EXPECT_FALSE(backend.take_next_callback(now).has_value());
    auto callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 3u);
    for (const FakeCallback& callback : callbacks) {
        EXPECT_EQ(callback.kind, FakeCallbackKind::kRspQryInstrument);
        EXPECT_EQ(callback.request_id, 51);
        ASSERT_TRUE(callback.rsp_info.has_value());
        EXPECT_EQ(callback.rsp_info->ErrorID, 0);
    }
    EXPECT_FALSE(callbacks[0].is_last);
    ASSERT_TRUE(callbacks[0].instrument.has_value());
    EXPECT_STREQ(callbacks[0].instrument->InstrumentID, "IF2506");
    EXPECT_STREQ(callbacks[0].instrument->ExchangeID, "CFFEX");
    EXPECT_STREQ(callbacks[0].instrument->ProductID, "IF");
    EXPECT_STREQ(callbacks[0].instrument->InstrumentName, "CSI300");
    EXPECT_EQ(callbacks[0].instrument->ProductClass, THOST_FTDC_PC_Futures);
    EXPECT_DOUBLE_EQ(callbacks[0].instrument->PriceTick, 0.2);
    EXPECT_EQ(callbacks[0].instrument->VolumeMultiple, 300);
    EXPECT_EQ(callbacks[0].instrument->MinLimitOrderVolume, 2);
    EXPECT_EQ(callbacks[0].instrument->MaxLimitOrderVolume, 500);
    EXPECT_EQ(callbacks[0].instrument->MinMarketOrderVolume, 3);
    EXPECT_EQ(callbacks[0].instrument->MaxMarketOrderVolume, 400);
    EXPECT_EQ(callbacks[0].instrument->IsTrading, 1);
    EXPECT_EQ(callbacks[0].instrument->PositionDateType, THOST_FTDC_PDT_UseHistory);

    EXPECT_FALSE(callbacks[1].is_last);
    ASSERT_TRUE(callbacks[1].instrument.has_value());
    EXPECT_STREQ(callbacks[1].instrument->InstrumentID, "IC2506");
    EXPECT_STREQ(callbacks[1].instrument->ExchangeID, "CFFEX");
    EXPECT_STREQ(callbacks[1].instrument->ProductID, "IC2506");
    EXPECT_STREQ(callbacks[1].instrument->InstrumentName, "IC2506");
    EXPECT_EQ(callbacks[1].instrument->ProductClass, THOST_FTDC_PC_Futures);
    EXPECT_DOUBLE_EQ(callbacks[1].instrument->PriceTick, 0.4);
    EXPECT_EQ(callbacks[1].instrument->VolumeMultiple, 200);
    EXPECT_EQ(callbacks[1].instrument->MinLimitOrderVolume, 1);
    EXPECT_EQ(callbacks[1].instrument->MaxLimitOrderVolume, 500);
    EXPECT_EQ(callbacks[1].instrument->MinMarketOrderVolume, 1);
    EXPECT_EQ(callbacks[1].instrument->MaxMarketOrderVolume, 500);
    EXPECT_EQ(callbacks[1].instrument->IsTrading, 1);
    EXPECT_EQ(callbacks[1].instrument->PositionDateType, THOST_FTDC_PDT_NoUseHistory);

    EXPECT_TRUE(callbacks[2].is_last);
    ASSERT_TRUE(callbacks[2].instrument.has_value());
    EXPECT_STREQ(callbacks[2].instrument->InstrumentID, "rb2510");
    EXPECT_STREQ(callbacks[2].instrument->ExchangeID, "SHFE");
    EXPECT_STREQ(callbacks[2].instrument->ProductID, "rb");
    EXPECT_STREQ(callbacks[2].instrument->InstrumentName, "rebar");
    EXPECT_DOUBLE_EQ(callbacks[2].instrument->PriceTick, 1.0);
    EXPECT_EQ(callbacks[2].instrument->VolumeMultiple, 10);
    EXPECT_EQ(callbacks[2].instrument->IsTrading, 0);
    EXPECT_EQ(callbacks[2].instrument->PositionDateType, THOST_FTDC_PDT_UseHistory);

    // 清空 = 一条无 instrument 数据的 is_last 回调。
    backend.instruments.clear();
    now = 2000;
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInstrument, 52), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQryInstrument);
    EXPECT_EQ(callbacks[0].request_id, 52);
    EXPECT_TRUE(callbacks[0].is_last);
    EXPECT_FALSE(callbacks[0].instrument.has_value());
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 0);

    // 持仓多行 / 清空。
    backend.positions = {
        FakePositionSeed{.instrument_id = "IF2506",
                         .exchange_id = "CFFEX",
                         .investor_id = "acc1",
                         .posi_direction = THOST_FTDC_PD_Long,
                         .position = 5,
                         .today_position = 2,
                         .yd_position = 3,
                         .position_cost = 1000.5,
                         .long_frozen = 1,
                         .short_frozen = 0},
        FakePositionSeed{.instrument_id = "rb2510",
                         .exchange_id = "SHFE",
                         .investor_id = "acc2",
                         .posi_direction = THOST_FTDC_PD_Short,
                         .position = 4,
                         .today_position = 1,
                         .yd_position = 3,
                         .position_cost = 2000.25,
                         .long_frozen = 0,
                         .short_frozen = 2},
    };
    now = 3000;
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInvestorPosition, 53), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 2u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQryInvestorPosition);
    EXPECT_EQ(callbacks[0].request_id, 53);
    EXPECT_FALSE(callbacks[0].is_last);
    ASSERT_TRUE(callbacks[0].investor_position.has_value());
    EXPECT_STREQ(callbacks[0].investor_position->InstrumentID, "IF2506");
    EXPECT_STREQ(callbacks[0].investor_position->ExchangeID, "CFFEX");
    EXPECT_STREQ(callbacks[0].investor_position->InvestorID, "acc1");
    EXPECT_EQ(callbacks[0].investor_position->PosiDirection, THOST_FTDC_PD_Long);
    EXPECT_EQ(callbacks[0].investor_position->Position, 5);
    EXPECT_EQ(callbacks[0].investor_position->TodayPosition, 2);
    EXPECT_EQ(callbacks[0].investor_position->YdPosition, 3);
    EXPECT_DOUBLE_EQ(callbacks[0].investor_position->PositionCost, 1000.5);
    EXPECT_EQ(callbacks[0].investor_position->LongFrozen, 1);
    EXPECT_EQ(callbacks[0].investor_position->ShortFrozen, 0);
    EXPECT_EQ(callbacks[1].kind, FakeCallbackKind::kRspQryInvestorPosition);
    EXPECT_EQ(callbacks[1].request_id, 53);
    EXPECT_TRUE(callbacks[1].is_last);
    ASSERT_TRUE(callbacks[1].investor_position.has_value());
    EXPECT_STREQ(callbacks[1].investor_position->InstrumentID, "rb2510");
    EXPECT_STREQ(callbacks[1].investor_position->ExchangeID, "SHFE");
    EXPECT_STREQ(callbacks[1].investor_position->InvestorID, "acc2");
    EXPECT_EQ(callbacks[1].investor_position->PosiDirection, THOST_FTDC_PD_Short);
    EXPECT_EQ(callbacks[1].investor_position->Position, 4);
    EXPECT_EQ(callbacks[1].investor_position->TodayPosition, 1);
    EXPECT_EQ(callbacks[1].investor_position->YdPosition, 3);
    EXPECT_DOUBLE_EQ(callbacks[1].investor_position->PositionCost, 2000.25);
    EXPECT_EQ(callbacks[1].investor_position->LongFrozen, 0);
    EXPECT_EQ(callbacks[1].investor_position->ShortFrozen, 2);

    backend.positions.clear();
    now = 3500;
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInvestorPosition, 54), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQryInvestorPosition);
    EXPECT_EQ(callbacks[0].request_id, 54);
    EXPECT_TRUE(callbacks[0].is_last);
    EXPECT_FALSE(callbacks[0].investor_position.has_value());
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 0);

    // 资金多行 / 清空。
    backend.trading_accounts = {
        FakeTradingAccountSeed{.account_id = "acc1",
                               .balance = 100000.0,
                               .available = 85000.0,
                               .curr_margin = 15000.0},
        FakeTradingAccountSeed{.account_id = "acc2",
                               .balance = 200000.5,
                               .available = 180000.25,
                               .curr_margin = 19999.75},
    };
    now = 4000;
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryTradingAccount, 55), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 2u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQryTradingAccount);
    EXPECT_EQ(callbacks[0].request_id, 55);
    EXPECT_FALSE(callbacks[0].is_last);
    ASSERT_TRUE(callbacks[0].trading_account.has_value());
    EXPECT_STREQ(callbacks[0].trading_account->AccountID, "acc1");
    EXPECT_DOUBLE_EQ(callbacks[0].trading_account->Balance, 100000.0);
    EXPECT_DOUBLE_EQ(callbacks[0].trading_account->Available, 85000.0);
    EXPECT_DOUBLE_EQ(callbacks[0].trading_account->CurrMargin, 15000.0);
    EXPECT_EQ(callbacks[1].kind, FakeCallbackKind::kRspQryTradingAccount);
    EXPECT_EQ(callbacks[1].request_id, 55);
    EXPECT_TRUE(callbacks[1].is_last);
    ASSERT_TRUE(callbacks[1].trading_account.has_value());
    EXPECT_STREQ(callbacks[1].trading_account->AccountID, "acc2");
    EXPECT_DOUBLE_EQ(callbacks[1].trading_account->Balance, 200000.5);
    EXPECT_DOUBLE_EQ(callbacks[1].trading_account->Available, 180000.25);
    EXPECT_DOUBLE_EQ(callbacks[1].trading_account->CurrMargin, 19999.75);

    backend.trading_accounts.clear();
    now = 4500;
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryTradingAccount, 56), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQryTradingAccount);
    EXPECT_EQ(callbacks[0].request_id, 56);
    EXPECT_TRUE(callbacks[0].is_last);
    EXPECT_FALSE(callbacks[0].trading_account.has_value());
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 0);

    // 结算单分片：按配置顺序（即使序号乱序）交付，最后一片 is_last=true。
    backend.settlement_trading_day = "20261214";
    backend.settlement_fragments = {
        FakeSettlementFragmentSeed{.sequence_no = 3, .content = "frag-3\n"},
        FakeSettlementFragmentSeed{.sequence_no = 1, .content = "frag-1\n"},
        FakeSettlementFragmentSeed{.sequence_no = 2, .content = "frag-2\n"},
    };
    now = 5000;
    ASSERT_EQ(send_request(api, FakeRequestKind::kQrySettlementInfo, 57), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 3u);
    const int expected_sequence[] = {3, 1, 2};
    const char* expected_content[] = {"frag-3\n", "frag-1\n", "frag-2\n"};
    for (std::size_t i = 0; i < callbacks.size(); ++i) {
        EXPECT_EQ(callbacks[i].kind, FakeCallbackKind::kRspQrySettlementInfo);
        EXPECT_EQ(callbacks[i].request_id, 57);
        EXPECT_EQ(callbacks[i].is_last, i + 1 == callbacks.size());
        ASSERT_TRUE(callbacks[i].settlement_info.has_value());
        EXPECT_EQ(callbacks[i].settlement_info->SequenceNo, expected_sequence[i]);
        EXPECT_STREQ(callbacks[i].settlement_info->Content, expected_content[i]);
        EXPECT_STREQ(callbacks[i].settlement_info->TradingDay, "20261214");
        EXPECT_EQ(callbacks[i].settlement_info->SettlementID, 1);
        EXPECT_STREQ(callbacks[i].settlement_info->CurrencyID, "CNY");
        EXPECT_STREQ(callbacks[i].settlement_info->BrokerID, "9999");
        EXPECT_STREQ(callbacks[i].settlement_info->InvestorID, "acc1");
        ASSERT_TRUE(callbacks[i].rsp_info.has_value());
        EXPECT_EQ(callbacks[i].rsp_info->ErrorID, 0);
    }

    backend.settlement_fragments.clear();
    now = 6000;
    ASSERT_EQ(send_request(api, FakeRequestKind::kQrySettlementInfo, 58), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQrySettlementInfo);
    EXPECT_EQ(callbacks[0].request_id, 58);
    EXPECT_TRUE(callbacks[0].is_last);
    EXPECT_FALSE(callbacks[0].settlement_info.has_value());
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 0);
}

TEST(FakeCtpLibTest, PushStepRejectProducesErrorCallbackWithoutDataRows) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 0;
    backend.set_clock([&now] { return now; });

    const std::vector<FakeRequestKind>& kinds = all_request_kinds();
    for (std::size_t i = 0; i < kinds.size(); ++i) {
        const FakeRequestKind kind = kinds[i];
        const int error_id = 1000 + static_cast<int>(i);
        const int request_id = 200 + static_cast<int>(i);
        backend.push_step(kind, FakeStep::reject(error_id, "rejected by counter"));

        now = 100 * static_cast<std::int64_t>(i + 1);
        ASSERT_EQ(send_request(api, kind, request_id), 0);
        EXPECT_EQ(backend.pending_callback_count(), 1u);
        ASSERT_TRUE(backend.next_callback_due_ms().has_value());
        EXPECT_EQ(*backend.next_callback_due_ms(), now + kDefaultReplyDelayMs);
        EXPECT_FALSE(backend.take_next_callback(now).has_value());

        auto callbacks = deliver_due_callbacks(backend);
        ASSERT_EQ(callbacks.size(), 1u);
        const FakeCallback& callback = callbacks[0];
        EXPECT_EQ(callback.kind, expected_rsp_kind(kind));
        EXPECT_EQ(callback.request_id, request_id);
        EXPECT_TRUE(callback.is_last);
        ASSERT_TRUE(callback.rsp_info.has_value());
        EXPECT_EQ(callback.rsp_info->ErrorID, error_id);
        EXPECT_STREQ(callback.rsp_info->ErrorMsg, "rejected by counter");
        EXPECT_FALSE(callback.rsp_authenticate.has_value());
        EXPECT_FALSE(callback.rsp_user_login.has_value());
        EXPECT_FALSE(callback.settlement_confirm.has_value());
        EXPECT_FALSE(callback.instrument.has_value());
        EXPECT_FALSE(callback.investor_position.has_value());
        EXPECT_FALSE(callback.trading_account.has_value());
        EXPECT_FALSE(callback.settlement_info.has_value());
        EXPECT_EQ(backend.pending_callback_count(), 0u);
    }
}

TEST(FakeCtpLibTest, PushStepRspErrorTimeoutDelayAndDisconnect) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 100;
    backend.set_clock([&now] { return now; });

    // rsp_error：kRspError + nRequestID 路由 + rsp_info。
    backend.push_step(FakeRequestKind::kQryInstrument, FakeStep::rsp_error(55, "bad response"));
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInstrument, 301), 0);
    EXPECT_EQ(backend.pending_callback_count(), 1u);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), now + kDefaultReplyDelayMs);
    auto callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspError);
    EXPECT_EQ(callbacks[0].request_id, 301);
    EXPECT_TRUE(callbacks[0].is_last);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 55);
    EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "bad response");
    EXPECT_FALSE(callbacks[0].instrument.has_value());

    // timeout：不产生待交付回调。
    backend.push_step(FakeRequestKind::kUserLogin, FakeStep::timeout());
    now = 200;
    ASSERT_EQ(send_request(api, FakeRequestKind::kUserLogin, 302), 0);
    EXPECT_EQ(backend.user_login_requests.size(), 1u);
    EXPECT_EQ(backend.pending_callback_count(), 0u);
    EXPECT_FALSE(backend.next_callback_due_ms().has_value());
    EXPECT_FALSE(backend.take_next_callback(now).has_value());
    EXPECT_FALSE(backend.take_next_callback(now + 100000).has_value());

    // with_delay：到期时刻 = 请求到达时刻 + 指定延迟。
    backend.push_step(FakeRequestKind::kQryInvestorPosition,
                      FakeStep::happy().with_delay(std::chrono::milliseconds(250)));
    now = 1000;
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInvestorPosition, 303), 0);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), 1250);
    EXPECT_FALSE(backend.take_next_callback(1249).has_value());
    auto delayed = take_all_due(backend, 1250);
    ASSERT_EQ(delayed.size(), 1u);
    EXPECT_EQ(delayed[0].kind, FakeCallbackKind::kRspQryInvestorPosition);
    EXPECT_EQ(delayed[0].request_id, 303);
    EXPECT_TRUE(delayed[0].is_last);
    ASSERT_TRUE(delayed[0].investor_position.has_value());
    ASSERT_TRUE(delayed[0].rsp_info.has_value());
    EXPECT_EQ(delayed[0].rsp_info->ErrorID, 0);

    // disconnect：产生 kFrontDisconnected 且带 disconnect_reason。
    backend.push_step(FakeRequestKind::kUserLogin, FakeStep::disconnect(9));
    now = 2000;
    ASSERT_EQ(send_request(api, FakeRequestKind::kUserLogin, 304), 0);
    EXPECT_EQ(backend.pending_callback_count(), 1u);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), now + kDefaultReplyDelayMs);
    auto disconnected = deliver_due_callbacks(backend);
    ASSERT_EQ(disconnected.size(), 1u);
    EXPECT_EQ(disconnected[0].kind, FakeCallbackKind::kFrontDisconnected);
    EXPECT_EQ(disconnected[0].disconnect_reason, 9);
    EXPECT_TRUE(disconnected[0].is_last);
    EXPECT_FALSE(disconnected[0].rsp_user_login.has_value());
    EXPECT_FALSE(disconnected[0].rsp_info.has_value());
    EXPECT_EQ(backend.pending_callback_count(), 0u);
}

TEST(FakeCtpLibTest, PushStepReverseDeliversCallbacksInReverseOrder) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 300;
    backend.set_clock([&now] { return now; });
    backend.instruments = {
        FakeInstrumentSeed{.instrument_id = "IF2506"},
        FakeInstrumentSeed{.instrument_id = "IC2506"},
        FakeInstrumentSeed{.instrument_id = "rb2510"},
    };
    backend.push_step(FakeRequestKind::kQryInstrument, FakeStep::happy().reversed());

    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInstrument, 401), 0);
    auto callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 3u);

    // 原最后一条（rb2510, is_last=true）先到，其余按倒序且 is_last=false。
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQryInstrument);
    EXPECT_EQ(callbacks[0].request_id, 401);
    EXPECT_TRUE(callbacks[0].is_last);
    ASSERT_TRUE(callbacks[0].instrument.has_value());
    EXPECT_STREQ(callbacks[0].instrument->InstrumentID, "rb2510");
    EXPECT_EQ(callbacks[1].kind, FakeCallbackKind::kRspQryInstrument);
    EXPECT_EQ(callbacks[1].request_id, 401);
    EXPECT_FALSE(callbacks[1].is_last);
    ASSERT_TRUE(callbacks[1].instrument.has_value());
    EXPECT_STREQ(callbacks[1].instrument->InstrumentID, "IC2506");
    EXPECT_EQ(callbacks[2].kind, FakeCallbackKind::kRspQryInstrument);
    EXPECT_EQ(callbacks[2].request_id, 401);
    EXPECT_FALSE(callbacks[2].is_last);
    ASSERT_TRUE(callbacks[2].instrument.has_value());
    EXPECT_STREQ(callbacks[2].instrument->InstrumentID, "IF2506");
}

TEST(FakeCtpLibTest, PushStepFifoAndPerKindPriorityOverFlowScript) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 0;
    backend.set_clock([&now] { return now; });

    backend.push_step(FakeRequestKind::kQryInvestorPosition, FakeStep::reject(1, "first"));
    backend.push_step(FakeRequestKind::kQryInvestorPosition, FakeStep::timeout());
    backend.push_step(FakeRequestKind::kQryInvestorPosition,
                      FakeStep::happy().with_delay(std::chrono::milliseconds(50)));

    // 步骤按 kind 隔离：其他 kind 仍走默认 happy path。
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInstrument, 501), 0);
    auto callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQryInstrument);
    EXPECT_EQ(callbacks[0].request_id, 501);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 0);

    // 第 1 步：reject。
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInvestorPosition, 502), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQryInvestorPosition);
    EXPECT_EQ(callbacks[0].request_id, 502);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 1);
    EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "first");
    EXPECT_TRUE(callbacks[0].is_last);
    EXPECT_FALSE(callbacks[0].investor_position.has_value());

    // 第 2 步：timeout。
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInvestorPosition, 503), 0);
    EXPECT_EQ(backend.pending_callback_count(), 0u);
    EXPECT_FALSE(backend.next_callback_due_ms().has_value());

    // 第 3 步：happy + 50ms 延迟。
    now = 1000;
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInvestorPosition, 504), 0);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), 1050);
    callbacks = take_all_due(backend, 1050);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].request_id, 504);
    ASSERT_TRUE(callbacks[0].investor_position.has_value());
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 0);

    // 队列耗尽：回落默认 happy path（reply_delay）。
    now = 2000;
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInvestorPosition, 505), 0);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), 2000 + kDefaultReplyDelayMs);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].request_id, 505);
    ASSERT_TRUE(callbacks[0].investor_position.has_value());
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 0);

    // per-kind 步骤优先于 flow script；消费后 flow script 队首仍保留。
    backend.set_flow_script(
        {FakeFlowStep{FakeRequestKind::kQryInvestorPosition, FakeStep::reject(2, "flow")}});
    backend.push_step(FakeRequestKind::kQryInvestorPosition, FakeStep::reject(3, "kind"));
    now = 3000;
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInvestorPosition, 506), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 3);
    EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "kind");

    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInvestorPosition, 507), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 2);
    EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "flow");

    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInvestorPosition, 508), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 0);
    ASSERT_TRUE(callbacks[0].investor_position.has_value());

    // flow script 队首不匹配时保留，并回落 per-kind 步骤。
    backend.set_flow_script(
        {FakeFlowStep{FakeRequestKind::kQryInstrument, FakeStep::reject(4, "flow head")}});
    backend.push_step(FakeRequestKind::kQryInvestorPosition, FakeStep::reject(5, "kind fallback"));
    now = 4000;
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInvestorPosition, 509), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 5);
    EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "kind fallback");

    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInstrument, 510), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 4);
    EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "flow head");
}

TEST(FakeCtpLibTest, FlowScriptConsumesOnlyMatchingHeadAndOverridesHappyPath) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 100;
    backend.set_clock([&now] { return now; });

    backend.set_flow_script({
        FakeFlowStep{FakeRequestKind::kUserLogin, FakeStep::reject(10, "login rejected")},
        FakeFlowStep{FakeRequestKind::kQryInstrument, FakeStep::rsp_error(20, "query error")},
        FakeFlowStep{FakeRequestKind::kQryInstrument,
                     FakeStep::happy().with_delay(std::chrono::milliseconds(50))},
    });

    // 队首 request 不匹配（kUserLogin vs kAuthenticate）：回落默认 happy path，队首保留。
    ASSERT_EQ(send_request(api, FakeRequestKind::kAuthenticate, 601), 0);
    auto callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspAuthenticate);
    EXPECT_EQ(callbacks[0].request_id, 601);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 0);

    // 队首匹配 kUserLogin：消费并覆盖默认 happy path（reject）。
    ASSERT_EQ(send_request(api, FakeRequestKind::kUserLogin, 602), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspUserLogin);
    EXPECT_EQ(callbacks[0].request_id, 602);
    EXPECT_TRUE(callbacks[0].is_last);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 10);
    EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "login rejected");
    EXPECT_FALSE(callbacks[0].rsp_user_login.has_value());

    // 新队首 kQryInstrument 不匹配 kUserLogin：默认 happy login，队首保留。
    ASSERT_EQ(send_request(api, FakeRequestKind::kUserLogin, 603), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspUserLogin);
    EXPECT_EQ(callbacks[0].request_id, 603);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 0);
    ASSERT_TRUE(callbacks[0].rsp_user_login.has_value());
    EXPECT_STREQ(callbacks[0].rsp_user_login->TradingDay, "20261009");

    // 匹配 kQryInstrument：消费 rsp_error 步骤。
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInstrument, 604), 0);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspError);
    EXPECT_EQ(callbacks[0].request_id, 604);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 20);
    EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "query error");

    // 匹配 kQryInstrument：消费 happy + 50ms 延迟步骤（覆盖默认 reply_delay）。
    now = 5000;
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInstrument, 605), 0);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), 5050);
    EXPECT_FALSE(backend.take_next_callback(5049).has_value());
    callbacks = take_all_due(backend, 5050);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQryInstrument);
    EXPECT_EQ(callbacks[0].request_id, 605);
    ASSERT_TRUE(callbacks[0].instrument.has_value());
    EXPECT_STREQ(callbacks[0].instrument->InstrumentID, "IF2506");
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 0);

    // 脚本耗尽：回落默认 happy path（默认 1100ms 延迟）。
    now = 6000;
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInstrument, 606), 0);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), 6000 + kDefaultReplyDelayMs);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQryInstrument);
    EXPECT_EQ(callbacks[0].request_id, 606);
    ASSERT_TRUE(callbacks[0].instrument.has_value());
}

TEST(FakeCtpLibTest, ReturnCodeQueuesPopFifoThenFallBackToScalar) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 0;
    backend.set_clock([&now] { return now; });

    const std::vector<FakeRequestKind>& kinds = all_request_kinds();
    for (std::size_t i = 0; i < kinds.size(); ++i) {
        const FakeRequestKind kind = kinds[i];
        ReturnCodeBinding binding = return_code_binding(backend, kind);
        ASSERT_NE(binding.scalar, nullptr);
        ASSERT_NE(binding.queue, nullptr);
        *binding.scalar = -2;
        *binding.queue = {0, -3};
        const int id_base = 700 + static_cast<int>(i) * 10u;

        now = 10 * static_cast<std::int64_t>(i + 1);
        ASSERT_EQ(send_request(api, kind, id_base + 1), 0);
        EXPECT_EQ(request_count(backend, kind), 1u);
        EXPECT_EQ(backend.pending_callback_count(), 1u);
        EXPECT_EQ(binding.queue->size(), 1u);
        EXPECT_EQ(binding.queue->front(), -3);

        EXPECT_EQ(send_request(api, kind, id_base + 2), -3);
        EXPECT_EQ(request_count(backend, kind), 2u);
        EXPECT_EQ(backend.pending_callback_count(), 1u);
        EXPECT_TRUE(binding.queue->empty());

        EXPECT_EQ(send_request(api, kind, id_base + 3), -2);
        EXPECT_EQ(request_count(backend, kind), 3u);
        EXPECT_EQ(backend.pending_callback_count(), 1u);
        EXPECT_TRUE(binding.queue->empty());

        auto callbacks = deliver_due_callbacks(backend);
        ASSERT_EQ(callbacks.size(), 1u);
        EXPECT_EQ(callbacks[0].kind, expected_rsp_kind(kind));
        EXPECT_EQ(callbacks[0].request_id, id_base + 1);
        EXPECT_FALSE(backend.next_callback_due_ms().has_value());
    }

    // 既有报单录入 FIFO 覆盖队列保持。
    backend.order_insert_return_code = -2;
    backend.order_insert_return_codes = {0, -3};
    CThostFtdcInputOrderField order{};
    ASSERT_EQ(api.ReqOrderInsert(&order, 901), 0);
    ASSERT_EQ(api.ReqOrderInsert(&order, 902), -3);
    ASSERT_EQ(api.ReqOrderInsert(&order, 903), -2);
    EXPECT_TRUE(backend.order_insert_return_codes.empty());
    ASSERT_EQ(backend.order_insert_requests.size(), 3u);
    EXPECT_EQ(api.ReqOrderInsert(nullptr, 904), -2);
    EXPECT_EQ(backend.order_insert_requests.size(), 3u);

    // 撤单 FIFO 覆盖队列：队列优先逐个弹出，耗尽回落 cancel_return_code。
    backend.cancel_return_code = -3;
    backend.cancel_return_codes = {0, -4};
    CThostFtdcInputOrderActionField action{};
    ASSERT_EQ(api.ReqOrderAction(&action, 911), 0);
    ASSERT_EQ(api.ReqOrderAction(&action, 912), -4);
    ASSERT_EQ(api.ReqOrderAction(&action, 913), -3);
    EXPECT_TRUE(backend.cancel_return_codes.empty());
    ASSERT_EQ(backend.cancel_requests.size(), 3u);
    EXPECT_EQ(api.ReqOrderAction(nullptr, 914), -3);
    EXPECT_EQ(backend.cancel_requests.size(), 3u);
}

TEST(FakeCtpLibTest, NullPointerRequestsDoNotRecordConsumeStepsOrEnqueue) {
    const std::vector<FakeRequestKind>& kinds = all_request_kinds();
    for (std::size_t i = 0; i < kinds.size(); ++i) {
        FakeCtpBackend backend;
        FakeTraderApi api(backend);
        std::int64_t now = 42;
        backend.set_clock([&now] { return now; });
        const int error_id = 900 + static_cast<int>(i);
        backend.push_step(kinds[i], FakeStep::reject(error_id, "null guarded"));

        // 空指针：不记录、不消费步骤、不生成回调。
        EXPECT_EQ(send_null_request(api, kinds[i], 10), 0);
        EXPECT_EQ(request_count(backend, kinds[i]), 0u);
        EXPECT_EQ(backend.pending_callback_count(), 0u);
        EXPECT_FALSE(backend.next_callback_due_ms().has_value());
        EXPECT_FALSE(backend.take_next_callback(now).has_value());

        // 随后的非空请求仍消费被保留的 reject 步骤。
        ASSERT_EQ(send_request(api, kinds[i], 11), 0);
        EXPECT_EQ(request_count(backend, kinds[i]), 1u);
        EXPECT_EQ(last_request_clock_ms(backend, kinds[i]), now);
        EXPECT_EQ(backend.pending_callback_count(), 1u);
        now += kDefaultReplyDelayMs;
        auto callbacks = take_all_due(backend, now);
        ASSERT_EQ(callbacks.size(), 1u);
        EXPECT_EQ(callbacks[0].kind, expected_rsp_kind(kinds[i]));
        EXPECT_EQ(callbacks[0].request_id, 11);
        ASSERT_TRUE(callbacks[0].rsp_info.has_value());
        EXPECT_EQ(callbacks[0].rsp_info->ErrorID, error_id);
        EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "null guarded");
    }
}

TEST(FakeCtpLibTest, SettlementInfoQueryThrowPreservesReturnCodeQueue) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 0;
    backend.set_clock([&now] { return now; });
    backend.settlement_info_query_throw = true;
    backend.settlement_info_query_return_code = -5;
    backend.settlement_info_query_return_codes = {0, -7};
    backend.push_step(FakeRequestKind::kQrySettlementInfo, FakeStep::reject(88, "rejected"));

    CThostFtdcQrySettlementInfoField field{};
    std::strcpy(field.BrokerID, "9999");
    std::strcpy(field.InvestorID, "acc1");
    std::strcpy(field.TradingDay, "20261216");
    try {
        (void)api.ReqQrySettlementInfo(&field, 41);
        FAIL() << "ReqQrySettlementInfo must throw when settlement_info_query_throw is true";
    } catch (const std::runtime_error& ex) {
        EXPECT_STREQ(ex.what(), "fake settlement query send failed");
    }
    ASSERT_EQ(backend.settlement_info_query_requests.size(), 1u);
    EXPECT_EQ(backend.settlement_info_query_requests[0].request_id, 41);
    EXPECT_EQ(backend.settlement_info_query_requests[0].clock_ms, now);
    ASSERT_EQ(backend.settlement_info_query_return_codes.size(), 2u);
    EXPECT_EQ(backend.settlement_info_query_return_codes.front(), 0);
    EXPECT_EQ(backend.pending_callback_count(), 0u);
    EXPECT_FALSE(backend.next_callback_due_ms().has_value());

    // 关闭异常开关后：队列仍从 0 开始弹出并消费此前未动的 reject 步骤。
    backend.settlement_info_query_throw = false;
    EXPECT_EQ(api.ReqQrySettlementInfo(&field, 42), 0);
    ASSERT_EQ(backend.settlement_info_query_requests.size(), 2u);
    EXPECT_EQ(backend.settlement_info_query_requests[1].request_id, 42);
    ASSERT_EQ(backend.settlement_info_query_return_codes.size(), 1u);
    EXPECT_EQ(backend.settlement_info_query_return_codes.front(), -7);
    EXPECT_EQ(backend.pending_callback_count(), 1u);
    now += kDefaultReplyDelayMs;
    auto callbacks = take_all_due(backend, now);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQrySettlementInfo);
    EXPECT_EQ(callbacks[0].request_id, 42);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 88);
    EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "rejected");

    // 队列弹出完再回落标量 -5。
    EXPECT_EQ(api.ReqQrySettlementInfo(&field, 43), -7);
    EXPECT_EQ(backend.settlement_info_query_requests.size(), 3u);
    EXPECT_TRUE(backend.settlement_info_query_return_codes.empty());
    EXPECT_EQ(backend.pending_callback_count(), 0u);
    EXPECT_EQ(api.ReqQrySettlementInfo(&field, 44), -5);
    EXPECT_EQ(backend.settlement_info_query_requests.size(), 4u);
    EXPECT_EQ(backend.pending_callback_count(), 0u);

    // 异常开关为 true 时空指针不抛、不记录。
    backend.settlement_info_query_throw = true;
    EXPECT_EQ(api.ReqQrySettlementInfo(nullptr, 45), -5);
    EXPECT_EQ(backend.settlement_info_query_requests.size(), 4u);
    EXPECT_EQ(backend.pending_callback_count(), 0u);
}

TEST(FakeCtpLibTest, InjectedCallbacksHonorVirtualClockDelayAndOrdering) {
    FakeCtpBackend backend;

    // 未注入时钟：now_ms() == 0；注入的回调默认 0 延迟，同刻交付。
    EXPECT_EQ(backend.now_ms(), 0);
    EXPECT_FALSE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(backend.pending_callback_count(), 0u);
    backend.inject_front_connected();
    EXPECT_EQ(backend.pending_callback_count(), 1u);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), 0);
    EXPECT_FALSE(backend.take_next_callback(-1).has_value());
    auto connected = backend.take_next_callback(0);
    ASSERT_TRUE(connected.has_value());
    EXPECT_EQ(connected->kind, FakeCallbackKind::kFrontConnected);
    EXPECT_EQ(connected->request_id, -1);
    EXPECT_TRUE(connected->is_last);

    std::int64_t now = 500;
    backend.set_clock([&now] { return now; });
    EXPECT_EQ(backend.now_ms(), 500);

    // 延迟 = 当前虚拟时钟 + delay。
    backend.inject_front_connected(std::chrono::milliseconds(25));
    ASSERT_EQ(backend.pending_callback_count(), 1u);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), 525);
    EXPECT_FALSE(backend.take_next_callback(524).has_value());
    auto delayed_connected = backend.take_next_callback(525);
    ASSERT_TRUE(delayed_connected.has_value());
    EXPECT_EQ(delayed_connected->kind, FakeCallbackKind::kFrontConnected);

    backend.inject_front_disconnected(9, std::chrono::milliseconds(30));
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), 530);
    EXPECT_FALSE(backend.take_next_callback(529).has_value());
    auto disconnected = backend.take_next_callback(530);
    ASSERT_TRUE(disconnected.has_value());
    EXPECT_EQ(disconnected->kind, FakeCallbackKind::kFrontDisconnected);
    EXPECT_EQ(disconnected->disconnect_reason, 9);
    EXPECT_EQ(disconnected->request_id, -1);
    EXPECT_TRUE(disconnected->is_last);

    // inject_callback：任意回调载荷原样保留。
    FakeCallback custom;
    custom.kind = FakeCallbackKind::kRspUserLogin;
    custom.request_id = 77;
    custom.is_last = false;
    CThostFtdcRspInfoField info{};
    info.ErrorID = 3;
    std::strcpy(info.ErrorMsg, "injected");
    custom.rsp_info = info;
    CThostFtdcRspUserLoginField login{};
    std::strcpy(login.TradingDay, "20261009");
    std::strcpy(login.LoginTime, "09:00:00");
    std::strcpy(login.MaxOrderRef, "0");
    login.FrontID = 1;
    login.SessionID = 1;
    custom.rsp_user_login = login;
    backend.inject_callback(custom, std::chrono::milliseconds(10));
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), 510);
    EXPECT_FALSE(backend.take_next_callback(509).has_value());
    auto injected = backend.take_next_callback(510);
    ASSERT_TRUE(injected.has_value());
    EXPECT_EQ(injected->kind, FakeCallbackKind::kRspUserLogin);
    EXPECT_EQ(injected->request_id, 77);
    EXPECT_FALSE(injected->is_last);
    ASSERT_TRUE(injected->rsp_info.has_value());
    EXPECT_EQ(injected->rsp_info->ErrorID, 3);
    EXPECT_STREQ(injected->rsp_info->ErrorMsg, "injected");
    ASSERT_TRUE(injected->rsp_user_login.has_value());
    EXPECT_STREQ(injected->rsp_user_login->TradingDay, "20261009");
    EXPECT_STREQ(injected->rsp_user_login->LoginTime, "09:00:00");
    EXPECT_STREQ(injected->rsp_user_login->MaxOrderRef, "0");
    EXPECT_EQ(injected->rsp_user_login->FrontID, 1);
    EXPECT_EQ(injected->rsp_user_login->SessionID, 1);

    // 同刻到期按入队顺序交付；不同到期时刻按 due 升序。
    now = 1000;
    backend.inject_front_connected();
    FakeCallback rsp_error_callback;
    rsp_error_callback.kind = FakeCallbackKind::kRspError;
    rsp_error_callback.request_id = 5;
    CThostFtdcRspInfoField injected_error{};
    injected_error.ErrorID = 7;
    std::strcpy(injected_error.ErrorMsg, "injected error");
    rsp_error_callback.rsp_info = injected_error;
    backend.inject_callback(rsp_error_callback);
    backend.inject_front_disconnected(3);
    backend.inject_callback(rsp_error_callback, std::chrono::milliseconds(40));
    FakeCallback authenticate_callback;
    authenticate_callback.kind = FakeCallbackKind::kRspAuthenticate;
    authenticate_callback.request_id = 6;
    authenticate_callback.rsp_authenticate = CThostFtdcRspAuthenticateField{};
    backend.inject_callback(authenticate_callback, std::chrono::milliseconds(20));

    ASSERT_EQ(backend.pending_callback_count(), 5u);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), 1000);
    auto first = backend.take_next_callback(1000);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->kind, FakeCallbackKind::kFrontConnected);
    auto second = backend.take_next_callback(1000);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->kind, FakeCallbackKind::kRspError);
    EXPECT_EQ(second->request_id, 5);
    ASSERT_TRUE(second->rsp_info.has_value());
    EXPECT_EQ(second->rsp_info->ErrorID, 7);
    EXPECT_STREQ(second->rsp_info->ErrorMsg, "injected error");
    auto third = backend.take_next_callback(1000);
    ASSERT_TRUE(third.has_value());
    EXPECT_EQ(third->kind, FakeCallbackKind::kFrontDisconnected);
    EXPECT_EQ(third->disconnect_reason, 3);
    EXPECT_FALSE(backend.take_next_callback(1019).has_value());

    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), 1020);
    auto fourth = backend.take_next_callback(1020);
    ASSERT_TRUE(fourth.has_value());
    EXPECT_EQ(fourth->kind, FakeCallbackKind::kRspAuthenticate);
    EXPECT_EQ(fourth->request_id, 6);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), 1040);
    auto fifth = backend.take_next_callback(1040);
    ASSERT_TRUE(fifth.has_value());
    EXPECT_EQ(fifth->kind, FakeCallbackKind::kRspError);
    EXPECT_EQ(fifth->request_id, 5);
    EXPECT_EQ(backend.pending_callback_count(), 0u);
    EXPECT_FALSE(backend.next_callback_due_ms().has_value());
}

TEST(FakeCtpLibTest, ResetClearsNewStateRestoresDefaultsAndKeepsClock) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 1234;
    backend.set_clock([&now] { return now; });
    EXPECT_EQ(backend.now_ms(), 1234);

    // 先填满请求记录与待交付回调。
    CThostFtdcTraderSpi spi;
    api.RegisterSpi(&spi);
    api.Init();
    CThostFtdcInputOrderField order{};
    std::strcpy(order.BrokerID, "9999");
    std::strcpy(order.InstrumentID, "IF2506");
    std::strcpy(order.OrderRef, "1");
    CThostFtdcInputOrderActionField action{};
    std::strcpy(action.BrokerID, "9999");
    ASSERT_EQ(api.ReqOrderInsert(&order, 1), 0);
    ASSERT_EQ(api.ReqOrderAction(&action, 2), 0);
    const std::vector<FakeRequestKind>& kinds = all_request_kinds();
    for (std::size_t i = 0; i < kinds.size(); ++i) {
        ASSERT_EQ(send_request(api, kinds[i], 100 + static_cast<int>(i)), 0);
    }
    EXPECT_GT(backend.pending_callback_count(), 0u);
    backend.inject_front_connected();

    // 弄脏返回码 / 脚本 / payload 配置。
    for (const FakeRequestKind kind : kinds) {
        ReturnCodeBinding binding = return_code_binding(backend, kind);
        ASSERT_NE(binding.scalar, nullptr);
        ASSERT_NE(binding.queue, nullptr);
        *binding.scalar = -2;
        *binding.queue = {-1, -3};
    }
    backend.cancel_return_code = -3;
    backend.cancel_return_codes = {0, -4};
    backend.order_insert_return_code = -2;
    backend.order_insert_return_codes = {0, -3};
    backend.settlement_info_query_throw = true;
    backend.push_step(FakeRequestKind::kAuthenticate, FakeStep::reject(11, "dirty kind"));
    backend.push_step(FakeRequestKind::kQryInstrument, FakeStep::reject(12, "dirty kind"));
    backend.set_flow_script({
        FakeFlowStep{FakeRequestKind::kQryInvestorPosition, FakeStep::reject(13, "dirty flow")},
        FakeFlowStep{FakeRequestKind::kUserLogin, FakeStep::reject(14, "dirty flow")},
    });
    backend.reply_delay = std::chrono::milliseconds(250);
    backend.login_trading_day = "19990101";
    backend.login_time = "23:59:59";
    backend.login_max_order_ref = "999";
    backend.login_front_id = 88;
    backend.login_session_id = 77;
    backend.settlement_confirm_date = "19990102";
    backend.settlement_trading_day = "19990103";
    backend.instruments = {
        FakeInstrumentSeed{.instrument_id = "XX1"},
        FakeInstrumentSeed{.instrument_id = "XX2"},
    };
    backend.positions = {
        FakePositionSeed{.instrument_id = "XX1"},
        FakePositionSeed{.instrument_id = "XX2"},
    };
    backend.trading_accounts = {
        FakeTradingAccountSeed{.account_id = "dirty1"},
        FakeTradingAccountSeed{.account_id = "dirty2"},
    };
    backend.settlement_fragments = {
        FakeSettlementFragmentSeed{.content = "dirty1\n"},
        FakeSettlementFragmentSeed{.content = "dirty2\n"},
    };

    backend.reset();

    // 请求记录清空。
    EXPECT_TRUE(backend.cancel_requests.empty());
    EXPECT_TRUE(backend.order_insert_requests.empty());
    EXPECT_TRUE(backend.instrument_query_requests.empty());
    EXPECT_TRUE(backend.position_query_requests.empty());
    EXPECT_TRUE(backend.authenticate_requests.empty());
    EXPECT_TRUE(backend.user_login_requests.empty());
    EXPECT_TRUE(backend.settlement_confirm_requests.empty());
    EXPECT_TRUE(backend.settlement_info_query_requests.empty());
    EXPECT_TRUE(backend.trading_account_query_requests.empty());

    // 返回码标量与 FIFO 队列清空、异常开关复位。
    for (const FakeRequestKind kind : kinds) {
        ReturnCodeBinding binding = return_code_binding(backend, kind);
        ASSERT_NE(binding.scalar, nullptr);
        ASSERT_NE(binding.queue, nullptr);
        EXPECT_EQ(*binding.scalar, 0);
        EXPECT_TRUE(binding.queue->empty());
    }
    EXPECT_EQ(backend.cancel_return_code, 0);
    EXPECT_TRUE(backend.cancel_return_codes.empty());
    EXPECT_EQ(backend.order_insert_return_code, 0);
    EXPECT_TRUE(backend.order_insert_return_codes.empty());
    EXPECT_FALSE(backend.settlement_info_query_throw);

    // 待交付回调清空。
    EXPECT_EQ(backend.pending_callback_count(), 0u);
    EXPECT_FALSE(backend.next_callback_due_ms().has_value());
    EXPECT_FALSE(backend.take_next_callback(now).has_value());

    // payload 配置恢复默认。
    EXPECT_EQ(backend.reply_delay, FakeCtpBackend::kDefaultReplyDelay);
    EXPECT_EQ(backend.login_trading_day, "20261009");
    EXPECT_EQ(backend.login_time, "09:00:00");
    EXPECT_EQ(backend.login_max_order_ref, "0");
    EXPECT_EQ(backend.login_front_id, 1);
    EXPECT_EQ(backend.login_session_id, 1);
    EXPECT_TRUE(backend.settlement_confirm_date.empty());
    EXPECT_TRUE(backend.settlement_trading_day.empty());
    ASSERT_EQ(backend.instruments.size(), 1u);
    EXPECT_EQ(backend.instruments[0].instrument_id, "IF2506");
    EXPECT_EQ(backend.instruments[0].exchange_id, "CFFEX");
    ASSERT_EQ(backend.positions.size(), 1u);
    EXPECT_EQ(backend.positions[0].instrument_id, "IF2506");
    EXPECT_EQ(backend.positions[0].position, 2);
    ASSERT_EQ(backend.trading_accounts.size(), 1u);
    EXPECT_DOUBLE_EQ(backend.trading_accounts[0].balance, 100000.0);
    EXPECT_DOUBLE_EQ(backend.trading_accounts[0].available, 85000.0);
    EXPECT_DOUBLE_EQ(backend.trading_accounts[0].curr_margin, 15000.0);
    ASSERT_EQ(backend.settlement_fragments.size(), 1u);
    EXPECT_EQ(backend.settlement_fragments[0].sequence_no, 1);
    EXPECT_EQ(backend.settlement_fragments[0].content, "settlement\n");

    // 注入的时钟保留。
    EXPECT_EQ(backend.now_ms(), 1234);

    // 脚本队列已清空：以下请求全部走恢复后的默认 happy path（不被旧 reject/flow 步骤影响）。
    now = 5000;
    ASSERT_EQ(send_request(api, FakeRequestKind::kAuthenticate, 501), 0);
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInstrument, 502), 0);
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInvestorPosition, 503), 0);
    ASSERT_EQ(send_request(api, FakeRequestKind::kUserLogin, 504), 0);
    EXPECT_EQ(backend.pending_callback_count(), 4u);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), 5000 + kDefaultReplyDelayMs);
    EXPECT_FALSE(backend.take_next_callback(now).has_value());
    now += kDefaultReplyDelayMs;
    auto callbacks = take_all_due(backend, now);
    ASSERT_EQ(callbacks.size(), 4u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspAuthenticate);
    EXPECT_EQ(callbacks[0].request_id, 501);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 0);
    EXPECT_EQ(callbacks[1].kind, FakeCallbackKind::kRspQryInstrument);
    EXPECT_EQ(callbacks[1].request_id, 502);
    ASSERT_TRUE(callbacks[1].instrument.has_value());
    EXPECT_STREQ(callbacks[1].instrument->InstrumentID, "IF2506");
    EXPECT_EQ(callbacks[2].kind, FakeCallbackKind::kRspQryInvestorPosition);
    EXPECT_EQ(callbacks[2].request_id, 503);
    ASSERT_TRUE(callbacks[2].investor_position.has_value());
    EXPECT_STREQ(callbacks[2].investor_position->InstrumentID, "IF2506");
    EXPECT_EQ(callbacks[3].kind, FakeCallbackKind::kRspUserLogin);
    EXPECT_EQ(callbacks[3].request_id, 504);
    ASSERT_TRUE(callbacks[3].rsp_user_login.has_value());
    EXPECT_STREQ(callbacks[3].rsp_user_login->TradingDay, "20261009");
    ASSERT_EQ(backend.user_login_requests.size(), 1u);
    EXPECT_EQ(backend.user_login_requests[0].clock_ms, 5000);
}
