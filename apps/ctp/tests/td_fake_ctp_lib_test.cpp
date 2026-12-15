/**
 * @file td_fake_ctp_lib_test.cpp
 * @brief 假 CTP 库最小自检（#906 / ADR 0085 决策 1；#907 扩展报单/查询请求；#908 扩展
 * 握手/结算/资金请求）。
 *
 * 范围：验证链接期假 CTP 库本身的可创建 / 释放、`ReqOrderAction` / `ReqOrderInsert` /
 * `ReqQryInstrument` / `ReqQryInvestorPosition` / `ReqAuthenticate` / `ReqUserLogin` /
 * `ReqSettlementInfoConfirm` / `ReqQrySettlementInfo` / `ReqQryTradingAccount` 的请求记录与
 * 返回码配置（含 `ReqOrderInsert` 的 FIFO 覆盖队列、`ReqQrySettlementInfo` 的异常注入开关）、
 * 以及控制面调用（RegisterSpi / RegisterFront / Init / reset）的记录语义。
 * 撤单与报单校验测试的业务断言分别在 td_cancel_order_test.cpp /
 * td_place_order_validation_test.cpp； 生成 stub 与厂商头的一致性由 `python3
 * scripts/gen_fake_ctp_stubs.py --check` 机械校验——
 * 两者分工：这里钉运行时语义，脚本钉编译契约新鲜度，不做编译期反射。
 */

#include <gtest/gtest.h>

#include <cstring>
#include <stdexcept>
#include <string>

#include "fake_ctp/fake_ctp_backend.h"
#include "fake_ctp/fake_trader_api.h"

using namespace dztrader::ctp::test;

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
