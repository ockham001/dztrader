/**
 * @file td_fake_ctp_lib_test.cpp
 * @brief 假 CTP 库最小自检（#906 / ADR 0085 决策 1；#907 扩展报单/查询请求；#908 扩展
 * 握手/结算/资金请求；#909 扩展默认 happy path / 故障注入 / 显式脚本 / 虚拟时钟到期交付；
 * #910 扩展报单/撤单回报：FakeRequestKind 纳入报单/撤单、FakeStep::kErrRtn、
 * `OnRspOrderInsert` / `OnRspOrderAction` / `OnErrRtnOrderInsert` / `OnErrRtnOrderAction` /
 * `OnRtnOrder` / `OnRtnTrade` 回调、`inject_rtn_order` / `inject_rtn_trade`）。
 *
 * 范围：验证链接期假 CTP 库本身的可创建 / 释放、`ReqOrderAction` / `ReqOrderInsert` /
 * `ReqQryInstrument` / `ReqQryInvestorPosition` / `ReqAuthenticate` / `ReqUserLogin` /
 * `ReqSettlementInfoConfirm` / `ReqQrySettlementInfo` / `ReqQryTradingAccount` 的请求记录与
 * 返回码配置（含 `ReqOrderInsert` 的 FIFO 覆盖队列、`ReqQrySettlementInfo` 的异常注入开关）、
 * 以及控制面调用（RegisterSpi / RegisterFront / Init / reset）的记录语义；#909 起还覆盖
 * 默认 happy path 应答入队与到期交付、payload 配置覆盖、FakeStep 故障注入（拒绝 /
 * OnRspError / 超时 / 迟到 / 断线 / 乱序）、flow script 与按种类步骤优先级、各请求返回码
 * FIFO 队列、显式回调注入与 reset 恢复默认（保留注入时钟）；#910 起还覆盖报单/撤单
 * happy 记录请求且无即时回调、reject 同步拒绝回显最近请求字段、err_rtn 异步错误回报
 * （撤单请求转换为 `CThostFtdcOrderActionField`）、报单/撤单纳入 flow script 与统一
 * 返回码/空指针口径、`inject_rtn_order` / `inject_rtn_trade` 的虚拟时钟延迟与同刻入队
 * 顺序，以及新回调种类经 `inject_callback` 注入与 `reset()` 清空；#911 起还覆盖静态
 * 工厂后端可达（`factory_backend()`）与 `GetApiVersion()` 版本串可配置/可恢复
 * （`set_factory_api_version()` / `reset_factory_api_version()`，供装配/L3 用例验证生产
 * `open()` 的版本传播）；#936 起还覆盖银行发起/冲正 10 回调的 `inject_*` helper
 * （种类 / 载荷 / 虚拟时钟延迟 / 同刻顺序 / reset 清空）。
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
        FakeRequestKind::kQryInvestorPosition, FakeRequestKind::kQryInvestorPositionDetail,
        FakeRequestKind::kQryTradingAccount,   FakeRequestKind::kQrySettlementInfo,
        FakeRequestKind::kOrderInsert,         FakeRequestKind::kOrderAction,
        FakeRequestKind::kUserPasswordUpdate,  FakeRequestKind::kTradingAccountPasswordUpdate,
    };
    return kinds;
}

bool is_order_request(FakeRequestKind kind) {
    return kind == FakeRequestKind::kOrderInsert || kind == FakeRequestKind::kOrderAction;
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
        case FakeRequestKind::kQryInvestorPositionDetail:
            return {&backend.position_detail_query_return_code,
                    &backend.position_detail_query_return_codes};
        case FakeRequestKind::kQryTradingAccount:
            return {&backend.trading_account_query_return_code,
                    &backend.trading_account_query_return_codes};
        case FakeRequestKind::kQrySettlementInfo:
            return {&backend.settlement_info_query_return_code,
                    &backend.settlement_info_query_return_codes};
        case FakeRequestKind::kOrderInsert:
            return {&backend.order_insert_return_code, &backend.order_insert_return_codes};
        case FakeRequestKind::kOrderAction:
            return {&backend.cancel_return_code, &backend.cancel_return_codes};
        case FakeRequestKind::kUserPasswordUpdate:
            return {&backend.user_password_update_return_code,
                    &backend.user_password_update_return_codes};
        case FakeRequestKind::kTradingAccountPasswordUpdate:
            return {&backend.trading_account_password_update_return_code,
                    &backend.trading_account_password_update_return_codes};
        case FakeRequestKind::kFromBankToFuture:
            return {&backend.from_bank_to_future_return_code,
                    &backend.from_bank_to_future_return_codes};
        case FakeRequestKind::kFromFutureToBank:
            return {&backend.from_future_to_bank_return_code,
                    &backend.from_future_to_bank_return_codes};
        case FakeRequestKind::kQryTransferSerial:
            return {&backend.transfer_serial_query_return_code,
                    &backend.transfer_serial_query_return_codes};
        case FakeRequestKind::kQueryBankBalance:
            return {&backend.query_bank_balance_return_code,
                    &backend.query_bank_balance_return_codes};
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
        case FakeRequestKind::kQryInvestorPositionDetail:
            return FakeCallbackKind::kRspQryInvestorPositionDetail;
        case FakeRequestKind::kQryTradingAccount:
            return FakeCallbackKind::kRspQryTradingAccount;
        case FakeRequestKind::kQrySettlementInfo:
            return FakeCallbackKind::kRspQrySettlementInfo;
        case FakeRequestKind::kOrderInsert:
            return FakeCallbackKind::kRspOrderInsert;
        case FakeRequestKind::kOrderAction:
            return FakeCallbackKind::kRspOrderAction;
        case FakeRequestKind::kUserPasswordUpdate:
            return FakeCallbackKind::kRspUserPasswordUpdate;
        case FakeRequestKind::kTradingAccountPasswordUpdate:
            return FakeCallbackKind::kRspTradingAccountPasswordUpdate;
        case FakeRequestKind::kFromBankToFuture:
            return FakeCallbackKind::kRspFromBankToFuture;
        case FakeRequestKind::kFromFutureToBank:
            return FakeCallbackKind::kRspFromFutureToBank;
        case FakeRequestKind::kQryTransferSerial:
            return FakeCallbackKind::kRspQryTransferSerial;
        case FakeRequestKind::kQueryBankBalance:
            return FakeCallbackKind::kRspQueryBankAccountMoneyByFuture;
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
        case FakeRequestKind::kQryInvestorPositionDetail: {
            CThostFtdcQryInvestorPositionDetailField field{};
            std::strcpy(field.BrokerID, "9999");
            std::strcpy(field.InvestorID, "acc1");
            std::strcpy(field.InstrumentID, "rb2701");
            return api.ReqQryInvestorPositionDetail(&field, request_id);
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
        case FakeRequestKind::kOrderInsert: {
            CThostFtdcInputOrderField field{};
            std::strcpy(field.BrokerID, "9999");
            std::strcpy(field.InvestorID, "acc1");
            std::strcpy(field.OrderRef, "000000000007");
            std::strcpy(field.UserID, "user1");
            std::strcpy(field.ExchangeID, "CFFEX");
            std::strcpy(field.InstrumentID, "IF2506");
            field.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
            field.Direction = THOST_FTDC_D_Buy;
            field.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
            field.LimitPrice = 3900.5;
            field.VolumeTotalOriginal = 3;
            field.RequestID = 777;
            return api.ReqOrderInsert(&field, request_id);
        }
        case FakeRequestKind::kOrderAction: {
            CThostFtdcInputOrderActionField field{};
            std::strcpy(field.BrokerID, "9999");
            std::strcpy(field.InvestorID, "acc1");
            std::strcpy(field.OrderRef, "000000000007");
            std::strcpy(field.ExchangeID, "CFFEX");
            std::strcpy(field.OrderSysID, "    900001");
            std::strcpy(field.InstrumentID, "IF2506");
            std::strcpy(field.UserID, "user1");
            field.OrderActionRef = 7;
            field.RequestID = 55;
            field.FrontID = 11;
            field.SessionID = 1234;
            field.ActionFlag = THOST_FTDC_AF_Delete;
            field.LimitPrice = 3900.0;
            field.VolumeChange = 2;
            return api.ReqOrderAction(&field, request_id);
        }
        case FakeRequestKind::kUserPasswordUpdate: {
            CThostFtdcUserPasswordUpdateField field{};
            std::strcpy(field.BrokerID, "9999");
            std::strcpy(field.UserID, "acc1");
            std::strcpy(field.OldPassword, "old-secret");
            std::strcpy(field.NewPassword, "new-secret");
            return api.ReqUserPasswordUpdate(&field, request_id);
        }
        case FakeRequestKind::kTradingAccountPasswordUpdate: {
            CThostFtdcTradingAccountPasswordUpdateField field{};
            std::strcpy(field.BrokerID, "9999");
            std::strcpy(field.AccountID, "acc1");
            std::strcpy(field.OldPassword, "old-secret");
            std::strcpy(field.NewPassword, "new-secret");
            std::strcpy(field.CurrencyID, "CNY");
            return api.ReqTradingAccountPasswordUpdate(&field, request_id);
        }
        case FakeRequestKind::kFromBankToFuture: {
            CThostFtdcReqTransferField field{};
            std::strcpy(field.TradeCode, "202001");
            std::strcpy(field.BankID, "1");
            std::strcpy(field.BankAccount, "6222020200112233");
            std::strcpy(field.AccountID, "acc1");
            field.TradeAmount = 10000.0;
            field.RequestID = 42;
            return api.ReqFromBankToFutureByFuture(&field, request_id);
        }
        case FakeRequestKind::kFromFutureToBank: {
            CThostFtdcReqTransferField field{};
            std::strcpy(field.TradeCode, "202002");
            std::strcpy(field.BankID, "1");
            std::strcpy(field.BankAccount, "6222020200112233");
            std::strcpy(field.AccountID, "acc1");
            field.TradeAmount = 500.0;
            field.RequestID = 43;
            return api.ReqFromFutureToBankByFuture(&field, request_id);
        }
        case FakeRequestKind::kQryTransferSerial: {
            CThostFtdcQryTransferSerialField field{};
            std::strcpy(field.BrokerID, "9999");
            std::strcpy(field.AccountID, "acc1");
            return api.ReqQryTransferSerial(&field, request_id);
        }
        case FakeRequestKind::kQueryBankBalance: {
            CThostFtdcReqQueryAccountField field{};
            std::strcpy(field.TradeCode, "204002");
            std::strcpy(field.BankID, "1");
            std::strcpy(field.BankAccount, "6222020200112233");
            std::strcpy(field.AccountID, "acc1");
            field.RequestID = 44;
            return api.ReqQueryBankAccountMoneyByFuture(&field, request_id);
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
        case FakeRequestKind::kQryInvestorPositionDetail:
            return api.ReqQryInvestorPositionDetail(nullptr, request_id);
        case FakeRequestKind::kQryTradingAccount:
            return api.ReqQryTradingAccount(nullptr, request_id);
        case FakeRequestKind::kQrySettlementInfo:
            return api.ReqQrySettlementInfo(nullptr, request_id);
        case FakeRequestKind::kOrderInsert:
            return api.ReqOrderInsert(nullptr, request_id);
        case FakeRequestKind::kOrderAction:
            return api.ReqOrderAction(nullptr, request_id);
        case FakeRequestKind::kUserPasswordUpdate:
            return api.ReqUserPasswordUpdate(nullptr, request_id);
        case FakeRequestKind::kTradingAccountPasswordUpdate:
            return api.ReqTradingAccountPasswordUpdate(nullptr, request_id);
        case FakeRequestKind::kFromBankToFuture:
            return api.ReqFromBankToFutureByFuture(nullptr, request_id);
        case FakeRequestKind::kFromFutureToBank:
            return api.ReqFromFutureToBankByFuture(nullptr, request_id);
        case FakeRequestKind::kQryTransferSerial:
            return api.ReqQryTransferSerial(nullptr, request_id);
        case FakeRequestKind::kQueryBankBalance:
            return api.ReqQueryBankAccountMoneyByFuture(nullptr, request_id);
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
        case FakeRequestKind::kQryInvestorPositionDetail:
            return backend.position_detail_query_requests.size();
        case FakeRequestKind::kQryTradingAccount:
            return backend.trading_account_query_requests.size();
        case FakeRequestKind::kQrySettlementInfo:
            return backend.settlement_info_query_requests.size();
        case FakeRequestKind::kOrderInsert:
            return backend.order_insert_requests.size();
        case FakeRequestKind::kOrderAction:
            return backend.cancel_requests.size();
        case FakeRequestKind::kUserPasswordUpdate:
            return backend.user_password_update_requests.size();
        case FakeRequestKind::kTradingAccountPasswordUpdate:
            return backend.trading_account_password_update_requests.size();
        case FakeRequestKind::kFromBankToFuture:
            return backend.from_bank_to_future_requests.size();
        case FakeRequestKind::kFromFutureToBank:
            return backend.from_future_to_bank_requests.size();
        case FakeRequestKind::kQryTransferSerial:
            return backend.transfer_serial_query_requests.size();
        case FakeRequestKind::kQueryBankBalance:
            return backend.query_bank_balance_requests.size();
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
        case FakeRequestKind::kQryInvestorPositionDetail:
            return backend.position_detail_query_requests.back().clock_ms;
        case FakeRequestKind::kQryTradingAccount:
            return backend.trading_account_query_requests.back().clock_ms;
        case FakeRequestKind::kQrySettlementInfo:
            return backend.settlement_info_query_requests.back().clock_ms;
        case FakeRequestKind::kOrderInsert:
            return backend.order_insert_requests.back().clock_ms;
        case FakeRequestKind::kOrderAction:
            return backend.cancel_requests.back().clock_ms;
        case FakeRequestKind::kUserPasswordUpdate:
            return backend.user_password_update_requests.back().clock_ms;
        case FakeRequestKind::kTradingAccountPasswordUpdate:
            return backend.trading_account_password_update_requests.back().clock_ms;
        case FakeRequestKind::kFromBankToFuture:
            return backend.from_bank_to_future_requests.back().clock_ms;
        case FakeRequestKind::kFromFutureToBank:
            return backend.from_future_to_bank_requests.back().clock_ms;
        case FakeRequestKind::kQryTransferSerial:
            return backend.transfer_serial_query_requests.back().clock_ms;
        case FakeRequestKind::kQueryBankBalance:
            return backend.query_bank_balance_requests.back().clock_ms;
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

TEST(FakeCtpLibTest, StaticFactoryExposesBackendAndConfigurableVersion) {
    // #911 装配/L3 用例的测试侧入口：经静态工厂创建的假 API 与 `factory_backend()` 共享
    // 同一后端（请求记录 / `registered_spi` / `GetApiVersion` 版本串）。TearDown 口径由用例
    // 自己 reset；本自检锁住入口可达与版本可配置/可恢复。
    reset_factory_api_version();
    factory_backend().reset();
    EXPECT_EQ(std::string(CThostFtdcTraderApi::GetApiVersion()), "6.7.13");

    set_factory_api_version("6.7.13-assembly");
    EXPECT_EQ(std::string(CThostFtdcTraderApi::GetApiVersion()), "6.7.13-assembly");

    CThostFtdcTraderApi* api = CThostFtdcTraderApi::CreateFtdcTraderApi("");
    ASSERT_NE(api, nullptr);
    CThostFtdcReqUserLoginField login{};
    std::strcpy(login.BrokerID, "9999");
    std::strcpy(login.UserID, "acc1");
    EXPECT_EQ(api->ReqUserLogin(&login, 7), 0);
    ASSERT_EQ(factory_backend().user_login_requests.size(), 1u);
    EXPECT_EQ(factory_backend().user_login_requests.front().request_id, 7);
    EXPECT_STREQ(factory_backend().user_login_requests.front().field.BrokerID, "9999");
    EXPECT_GT(factory_backend().pending_callback_count(), 0u)
        << "a successful request must enqueue the default happy callback";

    reset_factory_api_version();
    EXPECT_EQ(std::string(CThostFtdcTraderApi::GetApiVersion()), "6.7.13");
    api->Release();
    EXPECT_TRUE(factory_backend().released);
    factory_backend().reset();
    EXPECT_FALSE(factory_backend().released);
    EXPECT_EQ(factory_backend().pending_callback_count(), 0u);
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

    // #931：改密请求记录与返回码配置（空指针不记录）。
    CThostFtdcUserPasswordUpdateField user_password{};
    std::strcpy(user_password.BrokerID, "9999");
    std::strcpy(user_password.UserID, "acc1");
    std::strcpy(user_password.OldPassword, "old-pw");
    std::strcpy(user_password.NewPassword, "new-pw");
    backend.user_password_update_return_code = -7;
    EXPECT_EQ(api.ReqUserPasswordUpdate(&user_password, 61), -7);
    ASSERT_EQ(backend.user_password_update_requests.size(), 1u);
    EXPECT_EQ(backend.user_password_update_requests[0].request_id, 61);
    EXPECT_STREQ(backend.user_password_update_requests[0].field.BrokerID, "9999");
    EXPECT_STREQ(backend.user_password_update_requests[0].field.UserID, "acc1");
    EXPECT_STREQ(backend.user_password_update_requests[0].field.OldPassword, "old-pw");
    EXPECT_STREQ(backend.user_password_update_requests[0].field.NewPassword, "new-pw");
    EXPECT_EQ(api.ReqUserPasswordUpdate(nullptr, 62), -7);
    EXPECT_EQ(backend.user_password_update_requests.size(), 1u);

    CThostFtdcTradingAccountPasswordUpdateField trading_password{};
    std::strcpy(trading_password.BrokerID, "9999");
    std::strcpy(trading_password.AccountID, "acc1");
    std::strcpy(trading_password.OldPassword, "old-pw");
    std::strcpy(trading_password.NewPassword, "new-pw");
    std::strcpy(trading_password.CurrencyID, "CNY");
    backend.trading_account_password_update_return_code = -8;
    EXPECT_EQ(api.ReqTradingAccountPasswordUpdate(&trading_password, 71), -8);
    ASSERT_EQ(backend.trading_account_password_update_requests.size(), 1u);
    EXPECT_EQ(backend.trading_account_password_update_requests[0].request_id, 71);
    EXPECT_STREQ(backend.trading_account_password_update_requests[0].field.BrokerID, "9999");
    EXPECT_STREQ(backend.trading_account_password_update_requests[0].field.AccountID, "acc1");
    EXPECT_STREQ(backend.trading_account_password_update_requests[0].field.OldPassword, "old-pw");
    EXPECT_STREQ(backend.trading_account_password_update_requests[0].field.NewPassword, "new-pw");
    EXPECT_STREQ(backend.trading_account_password_update_requests[0].field.CurrencyID, "CNY");
    EXPECT_EQ(api.ReqTradingAccountPasswordUpdate(nullptr, 72), -8);
    EXPECT_EQ(backend.trading_account_password_update_requests.size(), 1u);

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
    EXPECT_TRUE(backend.user_password_update_requests.empty());
    EXPECT_EQ(backend.user_password_update_return_code, 0);
    EXPECT_TRUE(backend.user_password_update_return_codes.empty());
    EXPECT_TRUE(backend.trading_account_password_update_requests.empty());
    EXPECT_EQ(backend.trading_account_password_update_return_code, 0);
    EXPECT_TRUE(backend.trading_account_password_update_return_codes.empty());
}

TEST(FakeCtpLibTest, DefaultHappyPathEnqueuesAndDeliversAtReplyDelay) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 0;
    backend.set_clock([&now] { return now; });

    const std::vector<FakeRequestKind>& kinds = all_request_kinds();
    ASSERT_EQ(kinds.size(), 12u);

    for (std::size_t i = 0; i < kinds.size(); ++i) {
        const FakeRequestKind kind = kinds[i];
        const int request_id = 100 + static_cast<int>(i);
        now = 1000 + static_cast<std::int64_t>(i) * 100;
        const std::int64_t requested_at = now;

        ASSERT_EQ(send_request(api, kind, request_id), 0);
        EXPECT_EQ(request_count(backend, kind), 1u);
        EXPECT_EQ(last_request_clock_ms(backend, kind), requested_at);
        if (is_order_request(kind)) {
            // #910：报单录入 / 撤单受理成功（kHappy）不生成任何即时回调。
            EXPECT_EQ(backend.pending_callback_count(), 0u);
            EXPECT_FALSE(backend.next_callback_due_ms().has_value());
            EXPECT_FALSE(backend.take_next_callback(requested_at).has_value());
            EXPECT_FALSE(
                backend.take_next_callback(requested_at + kDefaultReplyDelayMs).has_value());
            continue;
        }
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
            case FakeRequestKind::kQryInvestorPositionDetail:
                // ADR 0092 Amend：默认明细种子为空 = 单个无数据行 + is_last=true 成功回调。
                EXPECT_FALSE(callback.investor_position_detail.has_value());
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
            case FakeRequestKind::kOrderInsert:
            case FakeRequestKind::kOrderAction:
                ADD_FAILURE() << "order request happy path must not enqueue callbacks";
                break;
            case FakeRequestKind::kUserPasswordUpdate:
                ASSERT_TRUE(callback.user_password_update.has_value());
                EXPECT_STREQ(callback.user_password_update->BrokerID, "9999");
                EXPECT_STREQ(callback.user_password_update->UserID, "acc1");
                EXPECT_STREQ(callback.user_password_update->OldPassword, "old-secret");
                EXPECT_STREQ(callback.user_password_update->NewPassword, "new-secret");
                break;
            case FakeRequestKind::kTradingAccountPasswordUpdate:
                ASSERT_TRUE(callback.trading_account_password_update.has_value());
                EXPECT_STREQ(callback.trading_account_password_update->BrokerID, "9999");
                EXPECT_STREQ(callback.trading_account_password_update->AccountID, "acc1");
                EXPECT_STREQ(callback.trading_account_password_update->OldPassword, "old-secret");
                EXPECT_STREQ(callback.trading_account_password_update->NewPassword, "new-secret");
                EXPECT_STREQ(callback.trading_account_password_update->CurrencyID, "CNY");
                break;
            case FakeRequestKind::kFromBankToFuture:
            case FakeRequestKind::kFromFutureToBank:
                ADD_FAILURE() << "transfer request happy path must not enqueue callbacks";
                break;
            case FakeRequestKind::kQryTransferSerial:
                // #933：默认空种子 = 单个无数据行 + is_last=true 成功回调。
                EXPECT_FALSE(callback.transfer_serial.has_value());
                break;
            case FakeRequestKind::kQueryBankBalance:
                ASSERT_TRUE(callback.req_query_account.has_value());
                EXPECT_STREQ(callback.req_query_account->TradeCode, "204002");
                EXPECT_EQ(callback.req_query_account->RequestID, 44);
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
        EXPECT_FALSE(callback.order_action.has_value());
        EXPECT_FALSE(callback.rtn_order.has_value());
        EXPECT_FALSE(callback.rtn_trade.has_value());
        EXPECT_FALSE(callback.user_password_update.has_value());
        EXPECT_FALSE(callback.trading_account_password_update.has_value());
        if (kind == FakeRequestKind::kOrderInsert) {
            ASSERT_TRUE(callback.input_order.has_value());
            EXPECT_STREQ(callback.input_order->InstrumentID, "IF2506");
            EXPECT_STREQ(callback.input_order->OrderRef, "000000000007");
            EXPECT_EQ(callback.input_order->VolumeTotalOriginal, 3);
        } else {
            EXPECT_FALSE(callback.input_order.has_value());
        }
        if (kind == FakeRequestKind::kOrderAction) {
            ASSERT_TRUE(callback.input_order_action.has_value());
            EXPECT_STREQ(callback.input_order_action->OrderRef, "000000000007");
            EXPECT_STREQ(callback.input_order_action->OrderSysID, "    900001");
            EXPECT_EQ(callback.input_order_action->FrontID, 11);
            EXPECT_EQ(callback.input_order_action->SessionID, 1234);
        } else {
            EXPECT_FALSE(callback.input_order_action.has_value());
        }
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
        const bool order_request = is_order_request(kind);

        now = 10 * static_cast<std::int64_t>(i + 1);
        ASSERT_EQ(send_request(api, kind, id_base + 1), 0);
        EXPECT_EQ(request_count(backend, kind), 1u);
        // 报单录入 / 撤单 happy 不产生即时回调；其它请求仍入队一条应答。
        EXPECT_EQ(backend.pending_callback_count(), order_request ? 0u : 1u);
        EXPECT_EQ(binding.queue->size(), 1u);
        EXPECT_EQ(binding.queue->front(), -3);

        EXPECT_EQ(send_request(api, kind, id_base + 2), -3);
        EXPECT_EQ(request_count(backend, kind), 2u);
        EXPECT_EQ(backend.pending_callback_count(), order_request ? 0u : 1u);
        EXPECT_TRUE(binding.queue->empty());

        EXPECT_EQ(send_request(api, kind, id_base + 3), -2);
        EXPECT_EQ(request_count(backend, kind), 3u);
        EXPECT_EQ(backend.pending_callback_count(), order_request ? 0u : 1u);
        EXPECT_TRUE(binding.queue->empty());

        if (order_request) {
            EXPECT_FALSE(backend.next_callback_due_ms().has_value());
        } else {
            auto callbacks = deliver_due_callbacks(backend);
            ASSERT_EQ(callbacks.size(), 1u);
            EXPECT_EQ(callbacks[0].kind, expected_rsp_kind(kind));
            EXPECT_EQ(callbacks[0].request_id, id_base + 1);
            EXPECT_FALSE(backend.next_callback_due_ms().has_value());
        }
    }

    // 上面的 9 类循环已覆盖报单/撤单；下面保留两块独立回归形态（先清掉循环产生的记录，
    // 使既有断言口径不变）。
    backend.reset();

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
    EXPECT_TRUE(backend.user_password_update_requests.empty());
    EXPECT_TRUE(backend.trading_account_password_update_requests.empty());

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

TEST(FakeCtpLibTest, OrderRequestsHappyRecordFieldsAndEnqueueNoCallbacks) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 250;
    backend.set_clock([&now] { return now; });

    CThostFtdcInputOrderField order{};
    std::strcpy(order.BrokerID, "9999");
    std::strcpy(order.InvestorID, "acc1");
    std::strcpy(order.InstrumentID, "IF2506");
    std::strcpy(order.OrderRef, "000000000007");
    std::strcpy(order.ExchangeID, "CFFEX");
    std::strcpy(order.UserID, "user1");
    order.Direction = THOST_FTDC_D_Buy;
    order.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
    order.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    order.LimitPrice = 3900.5;
    order.VolumeTotalOriginal = 3;

    EXPECT_EQ(api.ReqOrderInsert(&order, 11), 0);
    ASSERT_EQ(backend.order_insert_requests.size(), 1u);
    EXPECT_EQ(backend.order_insert_requests[0].request_id, 11);
    EXPECT_EQ(backend.order_insert_requests[0].clock_ms, 250);
    EXPECT_STREQ(backend.order_insert_requests[0].field.InstrumentID, "IF2506");
    EXPECT_STREQ(backend.order_insert_requests[0].field.OrderRef, "000000000007");
    EXPECT_EQ(backend.order_insert_requests[0].field.VolumeTotalOriginal, 3);
    EXPECT_DOUBLE_EQ(backend.order_insert_requests[0].field.LimitPrice, 3900.5);
    EXPECT_EQ(backend.pending_callback_count(), 0u);
    EXPECT_FALSE(backend.next_callback_due_ms().has_value());

    CThostFtdcInputOrderActionField action{};
    std::strcpy(action.BrokerID, "9999");
    std::strcpy(action.InvestorID, "acc1");
    std::strcpy(action.InstrumentID, "IF2506");
    std::strcpy(action.OrderRef, "000000000007");
    std::strcpy(action.OrderSysID, "    900001");
    std::strcpy(action.ExchangeID, "CFFEX");
    action.OrderActionRef = 7;
    action.FrontID = 11;
    action.SessionID = 1234;
    action.ActionFlag = THOST_FTDC_AF_Delete;
    action.LimitPrice = 3900.0;
    action.VolumeChange = 2;

    now = 260;
    EXPECT_EQ(api.ReqOrderAction(&action, 12), 0);
    ASSERT_EQ(backend.cancel_requests.size(), 1u);
    EXPECT_EQ(backend.cancel_requests[0].request_id, 12);
    EXPECT_EQ(backend.cancel_requests[0].clock_ms, 260);
    EXPECT_STREQ(backend.cancel_requests[0].field.OrderRef, "000000000007");
    EXPECT_STREQ(backend.cancel_requests[0].field.OrderSysID, "    900001");
    EXPECT_EQ(backend.cancel_requests[0].field.FrontID, 11);
    EXPECT_EQ(backend.cancel_requests[0].field.SessionID, 1234);
    EXPECT_EQ(backend.pending_callback_count(), 0u);
    EXPECT_FALSE(backend.next_callback_due_ms().has_value());

    // 返回码 FIFO 优先、标量回落；空指针仍消费返回码但不记录、不消费步骤。
    backend.order_insert_return_code = -2;
    backend.order_insert_return_codes = {0, -4};
    now = 300;
    EXPECT_EQ(api.ReqOrderInsert(&order, 13), 0);
    EXPECT_EQ(api.ReqOrderInsert(nullptr, 14), -4);
    EXPECT_EQ(api.ReqOrderInsert(&order, 15), -2);
    EXPECT_EQ(api.ReqOrderInsert(nullptr, 16), -2);
    ASSERT_EQ(backend.order_insert_requests.size(), 3u);
    EXPECT_EQ(backend.order_insert_requests[1].request_id, 13);
    EXPECT_EQ(backend.order_insert_requests[1].clock_ms, 300);
    EXPECT_EQ(backend.order_insert_requests[2].request_id, 15);
    EXPECT_TRUE(backend.order_insert_return_codes.empty());
    EXPECT_EQ(backend.pending_callback_count(), 0u);

    backend.cancel_return_code = -3;
    backend.cancel_return_codes = {0, -5};
    EXPECT_EQ(api.ReqOrderAction(&action, 17), 0);
    EXPECT_EQ(api.ReqOrderAction(nullptr, 18), -5);
    EXPECT_EQ(api.ReqOrderAction(&action, 19), -3);
    EXPECT_EQ(api.ReqOrderAction(nullptr, 20), -3);
    ASSERT_EQ(backend.cancel_requests.size(), 3u);
    EXPECT_EQ(backend.cancel_requests[1].request_id, 17);
    EXPECT_EQ(backend.cancel_requests[2].request_id, 19);
    EXPECT_TRUE(backend.cancel_return_codes.empty());
    EXPECT_EQ(backend.pending_callback_count(), 0u);
}

TEST(FakeCtpLibTest, OrderRejectEchoesLatestRequestFields) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 500;
    backend.set_clock([&now] { return now; });

    CThostFtdcInputOrderField order{};
    std::strcpy(order.BrokerID, "9999");
    std::strcpy(order.InvestorID, "acc1");
    std::strcpy(order.InstrumentID, "IF2506");
    std::strcpy(order.OrderRef, "000000000001");
    std::strcpy(order.ExchangeID, "CFFEX");
    std::strcpy(order.UserID, "user1");
    order.Direction = THOST_FTDC_D_Buy;
    order.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
    order.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    order.LimitPrice = 3900.5;
    order.VolumeTotalOriginal = 3;
    order.RequestID = 777;

    // 首笔 happy 只记录请求；第二笔 reject 回显最近一条报单请求字段。
    ASSERT_EQ(api.ReqOrderInsert(&order, 20), 0);
    EXPECT_EQ(backend.pending_callback_count(), 0u);

    std::strcpy(order.OrderRef, "000000000007");
    backend.push_step(FakeRequestKind::kOrderInsert, FakeStep::reject(30, "insufficient funds"));
    ASSERT_EQ(api.ReqOrderInsert(&order, 21), 0);
    EXPECT_EQ(backend.pending_callback_count(), 1u);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), now + kDefaultReplyDelayMs);
    EXPECT_FALSE(backend.take_next_callback(now).has_value());
    auto callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    const FakeCallback& insert_reject = callbacks[0];
    EXPECT_EQ(insert_reject.kind, FakeCallbackKind::kRspOrderInsert);
    EXPECT_EQ(insert_reject.request_id, 21);
    EXPECT_TRUE(insert_reject.is_last);
    ASSERT_TRUE(insert_reject.rsp_info.has_value());
    EXPECT_EQ(insert_reject.rsp_info->ErrorID, 30);
    EXPECT_STREQ(insert_reject.rsp_info->ErrorMsg, "insufficient funds");
    ASSERT_TRUE(insert_reject.input_order.has_value());
    EXPECT_STREQ(insert_reject.input_order->InstrumentID, "IF2506");
    EXPECT_STREQ(insert_reject.input_order->OrderRef, "000000000007");
    EXPECT_STREQ(insert_reject.input_order->ExchangeID, "CFFEX");
    EXPECT_EQ(insert_reject.input_order->Direction, THOST_FTDC_D_Buy);
    EXPECT_EQ(insert_reject.input_order->CombOffsetFlag[0], THOST_FTDC_OF_Open);
    EXPECT_EQ(insert_reject.input_order->OrderPriceType, THOST_FTDC_OPT_LimitPrice);
    EXPECT_DOUBLE_EQ(insert_reject.input_order->LimitPrice, 3900.5);
    EXPECT_EQ(insert_reject.input_order->VolumeTotalOriginal, 3);
    EXPECT_EQ(insert_reject.input_order->RequestID, 777);
    EXPECT_FALSE(insert_reject.input_order_action.has_value());
    EXPECT_FALSE(insert_reject.order_action.has_value());
    EXPECT_FALSE(insert_reject.rtn_order.has_value());
    EXPECT_FALSE(insert_reject.rtn_trade.has_value());
    EXPECT_EQ(backend.pending_callback_count(), 0u);

    CThostFtdcInputOrderActionField action{};
    std::strcpy(action.BrokerID, "9999");
    std::strcpy(action.InvestorID, "acc1");
    std::strcpy(action.InstrumentID, "IF2506");
    std::strcpy(action.OrderRef, "000000000001");
    std::strcpy(action.ExchangeID, "CFFEX");
    std::strcpy(action.UserID, "user1");
    action.OrderActionRef = 1;
    action.ActionFlag = THOST_FTDC_AF_Delete;

    // 首笔撤单 happy 只记录请求；第二笔 reject 回显最近一条撤单请求字段。
    ASSERT_EQ(api.ReqOrderAction(&action, 30), 0);
    EXPECT_EQ(backend.pending_callback_count(), 0u);

    std::strcpy(action.OrderRef, "000000000007");
    std::strcpy(action.OrderSysID, "    900001");
    action.OrderActionRef = 7;
    action.FrontID = 11;
    action.SessionID = 1234;
    action.LimitPrice = 3900.0;
    action.VolumeChange = 2;
    now = 2000;
    backend.push_step(FakeRequestKind::kOrderAction, FakeStep::reject(25, "cancel rejected"));
    ASSERT_EQ(api.ReqOrderAction(&action, 31), 0);
    EXPECT_EQ(backend.pending_callback_count(), 1u);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), now + kDefaultReplyDelayMs);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    const FakeCallback& action_reject = callbacks[0];
    EXPECT_EQ(action_reject.kind, FakeCallbackKind::kRspOrderAction);
    EXPECT_EQ(action_reject.request_id, 31);
    EXPECT_TRUE(action_reject.is_last);
    ASSERT_TRUE(action_reject.rsp_info.has_value());
    EXPECT_EQ(action_reject.rsp_info->ErrorID, 25);
    EXPECT_STREQ(action_reject.rsp_info->ErrorMsg, "cancel rejected");
    ASSERT_TRUE(action_reject.input_order_action.has_value());
    EXPECT_STREQ(action_reject.input_order_action->OrderRef, "000000000007");
    EXPECT_STREQ(action_reject.input_order_action->OrderSysID, "    900001");
    EXPECT_STREQ(action_reject.input_order_action->InstrumentID, "IF2506");
    EXPECT_STREQ(action_reject.input_order_action->ExchangeID, "CFFEX");
    EXPECT_EQ(action_reject.input_order_action->OrderActionRef, 7);
    EXPECT_EQ(action_reject.input_order_action->FrontID, 11);
    EXPECT_EQ(action_reject.input_order_action->SessionID, 1234);
    EXPECT_EQ(action_reject.input_order_action->ActionFlag, THOST_FTDC_AF_Delete);
    EXPECT_DOUBLE_EQ(action_reject.input_order_action->LimitPrice, 3900.0);
    EXPECT_EQ(action_reject.input_order_action->VolumeChange, 2);
    EXPECT_FALSE(action_reject.input_order.has_value());
    EXPECT_FALSE(action_reject.order_action.has_value());
    EXPECT_FALSE(action_reject.rtn_order.has_value());
    EXPECT_FALSE(action_reject.rtn_trade.has_value());
    EXPECT_EQ(backend.pending_callback_count(), 0u);
}

TEST(FakeCtpLibTest, ErrRtnOrderInsertAndActionEchoLatestRequestFields) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 1000;
    backend.set_clock([&now] { return now; });

    CThostFtdcInputOrderField order{};
    std::strcpy(order.BrokerID, "9999");
    std::strcpy(order.InvestorID, "acc1");
    std::strcpy(order.InstrumentID, "IF2506");
    std::strcpy(order.OrderRef, "000000000021");
    std::strcpy(order.ExchangeID, "CFFEX");
    order.Direction = THOST_FTDC_D_Buy;
    order.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
    order.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    order.LimitPrice = 3900.0;
    order.VolumeTotalOriginal = 2;

    backend.push_step(FakeRequestKind::kOrderInsert, FakeStep::err_rtn(16, "exchange rejected"));
    ASSERT_EQ(api.ReqOrderInsert(&order, 41), 0);
    EXPECT_EQ(backend.pending_callback_count(), 1u);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), now + kDefaultReplyDelayMs);
    EXPECT_FALSE(backend.take_next_callback(now).has_value());
    auto callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    const FakeCallback& insert_err = callbacks[0];
    EXPECT_EQ(insert_err.kind, FakeCallbackKind::kErrRtnOrderInsert);
    ASSERT_TRUE(insert_err.rsp_info.has_value());
    EXPECT_EQ(insert_err.rsp_info->ErrorID, 16);
    EXPECT_STREQ(insert_err.rsp_info->ErrorMsg, "exchange rejected");
    ASSERT_TRUE(insert_err.input_order.has_value());
    EXPECT_STREQ(insert_err.input_order->InstrumentID, "IF2506");
    EXPECT_STREQ(insert_err.input_order->OrderRef, "000000000021");
    EXPECT_STREQ(insert_err.input_order->ExchangeID, "CFFEX");
    EXPECT_EQ(insert_err.input_order->Direction, THOST_FTDC_D_Buy);
    EXPECT_FALSE(insert_err.input_order_action.has_value());
    EXPECT_FALSE(insert_err.order_action.has_value());
    EXPECT_FALSE(insert_err.rtn_order.has_value());
    EXPECT_FALSE(insert_err.rtn_trade.has_value());
    EXPECT_EQ(backend.pending_callback_count(), 0u);

    // 撤单 err_rtn：最近撤单请求转换为 CThostFtdcOrderActionField 并回显 + with_delay。
    CThostFtdcInputOrderActionField action{};
    std::strcpy(action.BrokerID, "9999");
    std::strcpy(action.InvestorID, "acc1");
    std::strcpy(action.InstrumentID, "IF2506");
    std::strcpy(action.OrderRef, "000000000007");
    std::strcpy(action.OrderSysID, "    900001");
    std::strcpy(action.ExchangeID, "CFFEX");
    std::strcpy(action.UserID, "user1");
    action.OrderActionRef = 7;
    action.RequestID = 55;
    action.FrontID = 11;
    action.SessionID = 1234;
    action.ActionFlag = THOST_FTDC_AF_Delete;
    action.LimitPrice = 3900.0;
    action.VolumeChange = 2;

    now = 3000;
    backend.push_step(FakeRequestKind::kOrderAction,
                      FakeStep::err_rtn(26, "cancel rejected by exchange")
                          .with_delay(std::chrono::milliseconds(200)));
    ASSERT_EQ(api.ReqOrderAction(&action, 42), 0);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), now + 200);
    EXPECT_FALSE(backend.take_next_callback(now + 199).has_value());
    callbacks = take_all_due(backend, now + 200);
    ASSERT_EQ(callbacks.size(), 1u);
    const FakeCallback& action_err = callbacks[0];
    EXPECT_EQ(action_err.kind, FakeCallbackKind::kErrRtnOrderAction);
    ASSERT_TRUE(action_err.rsp_info.has_value());
    EXPECT_EQ(action_err.rsp_info->ErrorID, 26);
    EXPECT_STREQ(action_err.rsp_info->ErrorMsg, "cancel rejected by exchange");
    ASSERT_TRUE(action_err.order_action.has_value());
    const CThostFtdcOrderActionField& converted = *action_err.order_action;
    EXPECT_STREQ(converted.BrokerID, "9999");
    EXPECT_STREQ(converted.InvestorID, "acc1");
    EXPECT_EQ(converted.OrderActionRef, 7);
    EXPECT_STREQ(converted.OrderRef, "000000000007");
    EXPECT_EQ(converted.RequestID, 55);
    EXPECT_EQ(converted.FrontID, 11);
    EXPECT_EQ(converted.SessionID, 1234);
    EXPECT_STREQ(converted.ExchangeID, "CFFEX");
    EXPECT_STREQ(converted.OrderSysID, "    900001");
    EXPECT_EQ(converted.ActionFlag, THOST_FTDC_AF_Delete);
    EXPECT_DOUBLE_EQ(converted.LimitPrice, 3900.0);
    EXPECT_EQ(converted.VolumeChange, 2);
    EXPECT_STREQ(converted.UserID, "user1");
    EXPECT_STREQ(converted.InstrumentID, "IF2506");
    EXPECT_STREQ(converted.ActionDate, "");
    EXPECT_STREQ(converted.ActionTime, "");
    EXPECT_FALSE(action_err.input_order.has_value());
    EXPECT_FALSE(action_err.input_order_action.has_value());
    EXPECT_FALSE(action_err.rtn_order.has_value());
    EXPECT_FALSE(action_err.rtn_trade.has_value());
    EXPECT_EQ(backend.pending_callback_count(), 0u);
}

TEST(FakeCtpLibTest, ErrRtnFallsBackToRejectForNonOrderKindsAndOrderKindsHonorCommonSteps) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 100;
    backend.set_clock([&now] { return now; });

    // 对其它 9 类：kErrRtn 防御性回落为 kReject 路径（kRspQryInstrument / 改密 OnRsp + rsp_info）。
    backend.push_step(FakeRequestKind::kQryInstrument, FakeStep::err_rtn(42, "err_rtn fallback"));
    ASSERT_EQ(send_request(api, FakeRequestKind::kQryInstrument, 51), 0);
    auto callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQryInstrument);
    EXPECT_EQ(callbacks[0].request_id, 51);
    EXPECT_TRUE(callbacks[0].is_last);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 42);
    EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "err_rtn fallback");
    EXPECT_FALSE(callbacks[0].instrument.has_value());

    // #931：改密两类同样按 kReject 路径回落（生成对应 OnRsp* + rsp_info），无回显字段。
    for (const FakeRequestKind kind :
         {FakeRequestKind::kUserPasswordUpdate, FakeRequestKind::kTradingAccountPasswordUpdate}) {
        now += 100;
        backend.push_step(kind, FakeStep::err_rtn(43, "err_rtn fallback password"));
        ASSERT_EQ(send_request(api, kind, 55), 0);
        callbacks = deliver_due_callbacks(backend);
        ASSERT_EQ(callbacks.size(), 1u);
        EXPECT_EQ(callbacks[0].kind, expected_rsp_kind(kind));
        EXPECT_EQ(callbacks[0].request_id, 55);
        EXPECT_TRUE(callbacks[0].is_last);
        ASSERT_TRUE(callbacks[0].rsp_info.has_value());
        EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 43);
        EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "err_rtn fallback password");
        EXPECT_FALSE(callbacks[0].user_password_update.has_value());
        EXPECT_FALSE(callbacks[0].trading_account_password_update.has_value());
    }

    // kRspError：报单/撤单同样生成 OnRspError。
    for (const FakeRequestKind kind :
         {FakeRequestKind::kOrderInsert, FakeRequestKind::kOrderAction}) {
        now += 100;
        backend.push_step(kind, FakeStep::rsp_error(9, "bad response"));
        ASSERT_EQ(send_request(api, kind, 52), 0);
        callbacks = deliver_due_callbacks(backend);
        ASSERT_EQ(callbacks.size(), 1u);
        EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspError);
        EXPECT_EQ(callbacks[0].request_id, 52);
        ASSERT_TRUE(callbacks[0].rsp_info.has_value());
        EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 9);
        EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "bad response");
    }

    // kTimeout：报单/撤单不产生回调。
    for (const FakeRequestKind kind :
         {FakeRequestKind::kOrderInsert, FakeRequestKind::kOrderAction}) {
        now += 100;
        backend.push_step(kind, FakeStep::timeout());
        ASSERT_EQ(send_request(api, kind, 53), 0);
        EXPECT_EQ(backend.pending_callback_count(), 0u);
        EXPECT_FALSE(backend.next_callback_due_ms().has_value());
    }

    // kDisconnect：报单/撤单生成 kFrontDisconnected。
    for (const FakeRequestKind kind :
         {FakeRequestKind::kOrderInsert, FakeRequestKind::kOrderAction}) {
        now += 100;
        backend.push_step(kind, FakeStep::disconnect(7));
        ASSERT_EQ(send_request(api, kind, 54), 0);
        callbacks = deliver_due_callbacks(backend);
        ASSERT_EQ(callbacks.size(), 1u);
        EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kFrontDisconnected);
        EXPECT_EQ(callbacks[0].disconnect_reason, 7);
    }
}

TEST(FakeCtpLibTest, FlowScriptOrchestratesOrderRejectAndCancelErrRtn) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 1000;
    backend.set_clock([&now] { return now; });

    backend.set_flow_script({
        FakeFlowStep{FakeRequestKind::kOrderInsert, FakeStep::reject(31, "insufficient funds")},
        FakeFlowStep{FakeRequestKind::kOrderAction,
                     FakeStep::err_rtn(26, "cancel rejected by exchange")},
        FakeFlowStep{FakeRequestKind::kOrderInsert, FakeStep::happy()},
    });

    // 1) 报单 reject：同步拒绝回报。
    ASSERT_EQ(send_request(api, FakeRequestKind::kOrderInsert, 61), 0);
    EXPECT_EQ(backend.pending_callback_count(), 1u);
    auto callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspOrderInsert);
    EXPECT_EQ(callbacks[0].request_id, 61);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 31);
    ASSERT_TRUE(callbacks[0].input_order.has_value());
    EXPECT_STREQ(callbacks[0].input_order->OrderRef, "000000000007");

    // 2) 撤单 err_rtn：异步错误回报，回显撤单请求转换字段。
    now = 2000;
    ASSERT_EQ(send_request(api, FakeRequestKind::kOrderAction, 62), 0);
    EXPECT_EQ(backend.pending_callback_count(), 1u);
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kErrRtnOrderAction);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 26);
    ASSERT_TRUE(callbacks[0].order_action.has_value());
    EXPECT_STREQ(callbacks[0].order_action->OrderRef, "000000000007");

    // 3) 报单 happy：脚本步骤消费但不产生即时回调。
    now = 3000;
    ASSERT_EQ(send_request(api, FakeRequestKind::kOrderInsert, 63), 0);
    EXPECT_EQ(backend.pending_callback_count(), 0u);
    EXPECT_FALSE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(backend.order_insert_requests.size(), 2u);
    EXPECT_EQ(backend.cancel_requests.size(), 1u);
}

TEST(FakeCtpLibTest, InjectRtnOrderAndTradeHonorDelayAndEnqueueOrder) {
    FakeCtpBackend backend;
    std::int64_t now = 1000;
    backend.set_clock([&now] { return now; });

    CThostFtdcOrderField order{};
    std::strcpy(order.TradingDay, "20261009");
    std::strcpy(order.InstrumentID, "IF2506");
    std::strcpy(order.ExchangeID, "CFFEX");
    std::strcpy(order.OrderRef, "000000000001");
    std::strcpy(order.OrderSysID, "    900001");
    std::strcpy(order.InsertTime, "09:00:00");
    std::strcpy(order.UpdateTime, "09:00:01");
    order.FrontID = 1;
    order.SessionID = 1;
    order.Direction = THOST_FTDC_D_Buy;
    order.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
    order.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    order.OrderStatus = THOST_FTDC_OST_NoTradeQueueing;
    order.LimitPrice = 3900.0;
    order.VolumeTotalOriginal = 2;
    order.VolumeTraded = 0;

    CThostFtdcTradeField trade{};
    std::strcpy(trade.TradingDay, "20261009");
    std::strcpy(trade.InstrumentID, "IF2506");
    std::strcpy(trade.ExchangeID, "CFFEX");
    std::strcpy(trade.TradeID, "T0001");
    std::strcpy(trade.OrderRef, "000000000001");
    std::strcpy(trade.OrderSysID, "    900001");
    std::strcpy(trade.TradeTime, "09:00:02");
    trade.Direction = THOST_FTDC_D_Buy;
    trade.OffsetFlag = THOST_FTDC_OF_Open;
    trade.Price = 3900.0;
    trade.Volume = 1;
    trade.SequenceNo = 3;

    // 同刻入队顺序：默认 0 延迟按注入顺序交付。
    backend.inject_rtn_order(order);
    backend.inject_rtn_trade(trade);
    ASSERT_EQ(backend.pending_callback_count(), 2u);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), 1000);
    EXPECT_FALSE(backend.take_next_callback(999).has_value());
    auto first = backend.take_next_callback(1000);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->kind, FakeCallbackKind::kRtnOrder);
    EXPECT_EQ(first->request_id, -1);
    EXPECT_TRUE(first->is_last);
    ASSERT_TRUE(first->rtn_order.has_value());
    EXPECT_STREQ(first->rtn_order->TradingDay, "20261009");
    EXPECT_STREQ(first->rtn_order->InstrumentID, "IF2506");
    EXPECT_STREQ(first->rtn_order->OrderRef, "000000000001");
    EXPECT_STREQ(first->rtn_order->OrderSysID, "    900001");
    EXPECT_EQ(first->rtn_order->FrontID, 1);
    EXPECT_EQ(first->rtn_order->SessionID, 1);
    EXPECT_EQ(first->rtn_order->OrderStatus, THOST_FTDC_OST_NoTradeQueueing);
    EXPECT_DOUBLE_EQ(first->rtn_order->LimitPrice, 3900.0);
    EXPECT_EQ(first->rtn_order->VolumeTotalOriginal, 2);
    EXPECT_FALSE(first->rtn_trade.has_value());
    EXPECT_FALSE(first->rsp_info.has_value());

    auto second = backend.take_next_callback(1000);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->kind, FakeCallbackKind::kRtnTrade);
    ASSERT_TRUE(second->rtn_trade.has_value());
    EXPECT_STREQ(second->rtn_trade->TradeID, "T0001");
    EXPECT_STREQ(second->rtn_trade->OrderSysID, "    900001");
    EXPECT_STREQ(second->rtn_trade->TradeTime, "09:00:02");
    EXPECT_EQ(second->rtn_trade->Volume, 1);
    EXPECT_DOUBLE_EQ(second->rtn_trade->Price, 3900.0);
    EXPECT_FALSE(second->rtn_order.has_value());
    EXPECT_EQ(backend.pending_callback_count(), 0u);

    // 延迟入队：到期 = 当前虚拟时钟 + delay；同刻按入队顺序。
    now = 2000;
    backend.inject_rtn_trade(trade, std::chrono::milliseconds(150));
    backend.inject_rtn_order(order, std::chrono::milliseconds(50));
    backend.inject_rtn_order(order, std::chrono::milliseconds(50));
    ASSERT_EQ(backend.pending_callback_count(), 3u);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), 2050);
    EXPECT_FALSE(backend.take_next_callback(2049).has_value());
    auto delayed_first = backend.take_next_callback(2050);
    ASSERT_TRUE(delayed_first.has_value());
    EXPECT_EQ(delayed_first->kind, FakeCallbackKind::kRtnOrder);
    auto delayed_second = backend.take_next_callback(2050);
    ASSERT_TRUE(delayed_second.has_value());
    EXPECT_EQ(delayed_second->kind, FakeCallbackKind::kRtnOrder);
    EXPECT_FALSE(backend.take_next_callback(2149).has_value());
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), 2150);
    auto delayed_trade = backend.take_next_callback(2150);
    ASSERT_TRUE(delayed_trade.has_value());
    EXPECT_EQ(delayed_trade->kind, FakeCallbackKind::kRtnTrade);
    EXPECT_EQ(backend.pending_callback_count(), 0u);
}

TEST(FakeCtpLibTest, InjectCallbackCarriesAllNewOrderReportKinds) {
    FakeCtpBackend backend;
    std::int64_t now = 400;
    backend.set_clock([&now] { return now; });

    FakeCallback rsp_insert;
    rsp_insert.kind = FakeCallbackKind::kRspOrderInsert;
    rsp_insert.request_id = 71;
    rsp_insert.is_last = false;
    CThostFtdcRspInfoField insert_info{};
    insert_info.ErrorID = 30;
    std::strcpy(insert_info.ErrorMsg, "insert rejected");
    rsp_insert.rsp_info = insert_info;
    CThostFtdcInputOrderField input_order{};
    std::strcpy(input_order.InstrumentID, "IF2506");
    std::strcpy(input_order.OrderRef, "000000000011");
    input_order.VolumeTotalOriginal = 4;
    rsp_insert.input_order = input_order;
    backend.inject_callback(rsp_insert, std::chrono::milliseconds(5));

    FakeCallback rsp_action;
    rsp_action.kind = FakeCallbackKind::kRspOrderAction;
    rsp_action.request_id = 72;
    rsp_action.is_last = true;
    CThostFtdcRspInfoField action_info{};
    action_info.ErrorID = 25;
    std::strcpy(action_info.ErrorMsg, "action rejected");
    rsp_action.rsp_info = action_info;
    CThostFtdcInputOrderActionField input_action{};
    std::strcpy(input_action.OrderRef, "000000000012");
    std::strcpy(input_action.OrderSysID, "    900002");
    rsp_action.input_order_action = input_action;
    backend.inject_callback(rsp_action, std::chrono::milliseconds(10));

    FakeCallback err_insert;
    err_insert.kind = FakeCallbackKind::kErrRtnOrderInsert;
    CThostFtdcRspInfoField err_insert_info{};
    err_insert_info.ErrorID = 16;
    std::strcpy(err_insert_info.ErrorMsg, "exchange insert reject");
    err_insert.rsp_info = err_insert_info;
    err_insert.input_order = input_order;
    backend.inject_callback(err_insert, std::chrono::milliseconds(15));

    FakeCallback err_action;
    err_action.kind = FakeCallbackKind::kErrRtnOrderAction;
    CThostFtdcRspInfoField err_action_info{};
    err_action_info.ErrorID = 26;
    std::strcpy(err_action_info.ErrorMsg, "exchange action reject");
    err_action.rsp_info = err_action_info;
    CThostFtdcOrderActionField order_action{};
    std::strcpy(order_action.OrderRef, "000000000013");
    err_action.order_action = order_action;
    backend.inject_callback(err_action, std::chrono::milliseconds(20));

    FakeCallback rtn_order;
    rtn_order.kind = FakeCallbackKind::kRtnOrder;
    CThostFtdcOrderField order{};
    std::strcpy(order.OrderRef, "000000000014");
    order.OrderStatus = THOST_FTDC_OST_AllTraded;
    rtn_order.rtn_order = order;
    backend.inject_callback(rtn_order, std::chrono::milliseconds(25));

    FakeCallback rtn_trade;
    rtn_trade.kind = FakeCallbackKind::kRtnTrade;
    CThostFtdcTradeField trade{};
    std::strcpy(trade.TradeID, "T0002");
    trade.Volume = 2;
    rtn_trade.rtn_trade = trade;
    backend.inject_callback(rtn_trade, std::chrono::milliseconds(30));

    ASSERT_EQ(backend.pending_callback_count(), 6u);
    ASSERT_TRUE(backend.next_callback_due_ms().has_value());
    EXPECT_EQ(*backend.next_callback_due_ms(), 405);

    auto first = backend.take_next_callback(405);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->kind, FakeCallbackKind::kRspOrderInsert);
    EXPECT_EQ(first->request_id, 71);
    EXPECT_FALSE(first->is_last);
    ASSERT_TRUE(first->rsp_info.has_value());
    EXPECT_EQ(first->rsp_info->ErrorID, 30);
    ASSERT_TRUE(first->input_order.has_value());
    EXPECT_STREQ(first->input_order->OrderRef, "000000000011");
    EXPECT_EQ(first->input_order->VolumeTotalOriginal, 4);

    auto second = backend.take_next_callback(410);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->kind, FakeCallbackKind::kRspOrderAction);
    EXPECT_EQ(second->request_id, 72);
    ASSERT_TRUE(second->rsp_info.has_value());
    EXPECT_EQ(second->rsp_info->ErrorID, 25);
    ASSERT_TRUE(second->input_order_action.has_value());
    EXPECT_STREQ(second->input_order_action->OrderSysID, "    900002");

    auto third = backend.take_next_callback(415);
    ASSERT_TRUE(third.has_value());
    EXPECT_EQ(third->kind, FakeCallbackKind::kErrRtnOrderInsert);
    ASSERT_TRUE(third->rsp_info.has_value());
    EXPECT_EQ(third->rsp_info->ErrorID, 16);
    ASSERT_TRUE(third->input_order.has_value());
    EXPECT_STREQ(third->input_order->InstrumentID, "IF2506");

    auto fourth = backend.take_next_callback(420);
    ASSERT_TRUE(fourth.has_value());
    EXPECT_EQ(fourth->kind, FakeCallbackKind::kErrRtnOrderAction);
    ASSERT_TRUE(fourth->rsp_info.has_value());
    EXPECT_EQ(fourth->rsp_info->ErrorID, 26);
    ASSERT_TRUE(fourth->order_action.has_value());
    EXPECT_STREQ(fourth->order_action->OrderRef, "000000000013");

    auto fifth = backend.take_next_callback(425);
    ASSERT_TRUE(fifth.has_value());
    EXPECT_EQ(fifth->kind, FakeCallbackKind::kRtnOrder);
    ASSERT_TRUE(fifth->rtn_order.has_value());
    EXPECT_STREQ(fifth->rtn_order->OrderRef, "000000000014");
    EXPECT_EQ(fifth->rtn_order->OrderStatus, THOST_FTDC_OST_AllTraded);

    auto sixth = backend.take_next_callback(430);
    ASSERT_TRUE(sixth.has_value());
    EXPECT_EQ(sixth->kind, FakeCallbackKind::kRtnTrade);
    ASSERT_TRUE(sixth->rtn_trade.has_value());
    EXPECT_STREQ(sixth->rtn_trade->TradeID, "T0002");
    EXPECT_EQ(sixth->rtn_trade->Volume, 2);
    EXPECT_EQ(backend.pending_callback_count(), 0u);
}

TEST(FakeCtpLibTest, ResetClearsOrderReportCallbacksAndScriptsAndKeepsClock) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 777;
    backend.set_clock([&now] { return now; });

    CThostFtdcOrderField order{};
    std::strcpy(order.OrderRef, "000000000001");
    CThostFtdcTradeField trade{};
    std::strcpy(trade.TradeID, "T0009");
    backend.inject_rtn_order(order);
    backend.inject_rtn_trade(trade, std::chrono::milliseconds(10));
    backend.push_step(FakeRequestKind::kOrderInsert, FakeStep::reject(31, "dirty"));
    backend.set_flow_script(
        {FakeFlowStep{FakeRequestKind::kOrderAction, FakeStep::err_rtn(26, "dirty flow")}});
    backend.order_insert_return_code = -2;
    backend.order_insert_return_codes = {0, -3};
    backend.cancel_return_code = -3;
    backend.cancel_return_codes = {0, -4};
    {
        CThostFtdcInputOrderField request{};
        std::strcpy(request.InstrumentID, "IF2506");
        ASSERT_EQ(api.ReqOrderInsert(&request, 1), 0);
    }
    EXPECT_GT(backend.pending_callback_count(), 0u);
    EXPECT_EQ(backend.order_insert_requests.size(), 1u);

    backend.reset();

    EXPECT_EQ(backend.pending_callback_count(), 0u);
    EXPECT_FALSE(backend.next_callback_due_ms().has_value());
    EXPECT_FALSE(backend.take_next_callback(now).has_value());
    EXPECT_TRUE(backend.order_insert_requests.empty());
    EXPECT_TRUE(backend.cancel_requests.empty());
    EXPECT_EQ(backend.order_insert_return_code, 0);
    EXPECT_TRUE(backend.order_insert_return_codes.empty());
    EXPECT_EQ(backend.cancel_return_code, 0);
    EXPECT_TRUE(backend.cancel_return_codes.empty());
    EXPECT_EQ(backend.now_ms(), 777);

    // 脚本已清空：报单/撤单回落 happy，记录请求但无回调，也不再触发旧 reject/err_rtn。
    CThostFtdcInputOrderField request{};
    std::strcpy(request.InstrumentID, "IF2506");
    CThostFtdcInputOrderActionField cancel{};
    ASSERT_EQ(api.ReqOrderInsert(&request, 2), 0);
    ASSERT_EQ(api.ReqOrderAction(&cancel, 3), 0);
    EXPECT_EQ(backend.order_insert_requests.size(), 1u);
    EXPECT_EQ(backend.cancel_requests.size(), 1u);
    EXPECT_EQ(backend.pending_callback_count(), 0u);
    EXPECT_FALSE(backend.next_callback_due_ms().has_value());

    // 之后新排的步骤仍可用。
    backend.push_step(FakeRequestKind::kOrderInsert, FakeStep::reject(32, "fresh"));
    ASSERT_EQ(api.ReqOrderInsert(&request, 4), 0);
    ASSERT_EQ(backend.pending_callback_count(), 1u);
    auto callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspOrderInsert);
    EXPECT_EQ(callbacks[0].request_id, 4);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 32);
}

TEST(FakeCtpLibTest, OrderNullPointerAndNonZeroReturnKeepStepsUnconsumed) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 42;
    backend.set_clock([&now] { return now; });

    CThostFtdcInputOrderField order{};
    std::strcpy(order.InstrumentID, "IF2506");
    CThostFtdcInputOrderActionField action{};
    std::strcpy(action.InstrumentID, "IF2506");

    backend.push_step(FakeRequestKind::kOrderInsert, FakeStep::reject(88, "kept for insert"));
    backend.order_insert_return_code = -2;
    backend.order_insert_return_codes = {-3, 0};

    // 空指针：消费返回码但不记录、不消费步骤、不入队。
    EXPECT_EQ(api.ReqOrderInsert(nullptr, 1), -3);
    EXPECT_TRUE(backend.order_insert_requests.empty());
    EXPECT_EQ(backend.order_insert_return_codes.size(), 1u);
    EXPECT_EQ(backend.order_insert_return_codes.front(), 0);
    EXPECT_EQ(backend.pending_callback_count(), 0u);
    EXPECT_FALSE(backend.next_callback_due_ms().has_value());

    // 非空 + 返回码 0：记录并消费此前保留的 reject 步骤。
    EXPECT_EQ(api.ReqOrderInsert(&order, 2), 0);
    EXPECT_EQ(backend.order_insert_requests.size(), 1u);
    EXPECT_EQ(backend.pending_callback_count(), 1u);

    // 非零返回码：记录请求但不消费步骤、不入队。
    backend.push_step(FakeRequestKind::kOrderInsert, FakeStep::reject(89, "kept for retry"));
    EXPECT_EQ(api.ReqOrderInsert(&order, 3), -2);
    EXPECT_EQ(backend.order_insert_requests.size(), 2u);
    EXPECT_EQ(backend.pending_callback_count(), 1u);
    {
        auto callbacks = deliver_due_callbacks(backend);
        ASSERT_EQ(callbacks.size(), 1u);
        EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspOrderInsert);
        EXPECT_EQ(callbacks[0].request_id, 2);
        ASSERT_TRUE(callbacks[0].rsp_info.has_value());
        EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 88);
    }
    // 步骤仍在：下一次返回码 0 的请求消费它。
    backend.order_insert_return_code = 0;
    EXPECT_EQ(api.ReqOrderInsert(&order, 4), 0);
    EXPECT_EQ(backend.order_insert_requests.size(), 3u);
    EXPECT_EQ(backend.pending_callback_count(), 1u);
    {
        auto callbacks = deliver_due_callbacks(backend);
        ASSERT_EQ(callbacks.size(), 1u);
        EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspOrderInsert);
        EXPECT_EQ(callbacks[0].request_id, 4);
        ASSERT_TRUE(callbacks[0].rsp_info.has_value());
        EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 89);
    }

    // 撤单同样口径：空指针消费返回码不记录，非零不消费步骤不入队。
    backend.push_step(FakeRequestKind::kOrderAction, FakeStep::err_rtn(90, "kept for cancel"));
    backend.cancel_return_code = -3;
    backend.cancel_return_codes = {-5, 0};
    EXPECT_EQ(api.ReqOrderAction(nullptr, 11), -5);
    EXPECT_TRUE(backend.cancel_requests.empty());
    EXPECT_EQ(backend.pending_callback_count(), 0u);
    EXPECT_EQ(api.ReqOrderAction(&action, 12), 0);
    EXPECT_EQ(backend.cancel_requests.size(), 1u);
    EXPECT_EQ(backend.pending_callback_count(), 1u);
    EXPECT_EQ(api.ReqOrderAction(&action, 13), -3);
    EXPECT_EQ(backend.cancel_requests.size(), 2u);
    EXPECT_EQ(backend.pending_callback_count(), 1u);
    {
        auto callbacks = deliver_due_callbacks(backend);
        ASSERT_EQ(callbacks.size(), 1u);
        EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kErrRtnOrderAction);
        ASSERT_TRUE(callbacks[0].rsp_info.has_value());
        EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 90);
    }
    backend.cancel_return_code = 0;
    EXPECT_EQ(api.ReqOrderAction(&action, 14), 0);
    EXPECT_EQ(backend.pending_callback_count(), 0u);
}

// ============================================================================
// #932 出入金：请求记录、返回码/FIFO、kReject / kErrRtn 回显与注入
// ============================================================================

TEST(FakeCtpLibTest, TransferRequestsRecordFieldsAndDefaultHappyHasNoCallback) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 300;
    backend.set_clock([&now] { return now; });

    CThostFtdcReqTransferField deposit{};
    std::strcpy(deposit.TradeCode, "202001");
    std::strcpy(deposit.BankID, "1");
    std::strcpy(deposit.BankAccount, "6222020200112233");
    std::strcpy(deposit.AccountID, "acc1");
    deposit.TradeAmount = 10000.0;
    deposit.RequestID = 901;
    EXPECT_EQ(api.ReqFromBankToFutureByFuture(&deposit, 11), 0);
    ASSERT_EQ(backend.from_bank_to_future_requests.size(), 1u);
    EXPECT_TRUE(backend.from_future_to_bank_requests.empty());
    const FakeTransferRequest& deposit_rec = backend.from_bank_to_future_requests.back();
    EXPECT_EQ(deposit_rec.request_id, 11);
    EXPECT_EQ(deposit_rec.clock_ms, 300);
    EXPECT_STREQ(deposit_rec.field.TradeCode, "202001");
    EXPECT_STREQ(deposit_rec.field.AccountID, "acc1");
    EXPECT_EQ(deposit_rec.field.RequestID, 901);
    EXPECT_DOUBLE_EQ(deposit_rec.field.TradeAmount, 10000.0);
    // 与报单录入同型：受理成功不产生即时回调，结果由用例注入。
    EXPECT_EQ(backend.pending_callback_count(), 0u);

    CThostFtdcReqTransferField withdraw{};
    std::strcpy(withdraw.TradeCode, "202002");
    std::strcpy(withdraw.AccountID, "acc1");
    withdraw.TradeAmount = 500.0;
    withdraw.RequestID = 902;
    EXPECT_EQ(api.ReqFromFutureToBankByFuture(&withdraw, 12), 0);
    ASSERT_EQ(backend.from_future_to_bank_requests.size(), 1u);
    EXPECT_EQ(backend.from_future_to_bank_requests.back().request_id, 12);
    EXPECT_STREQ(backend.from_future_to_bank_requests.back().field.TradeCode, "202002");

    // 空指针：消费返回码但不记录、不入队。
    backend.from_bank_to_future_return_codes = {-2, 0};
    EXPECT_EQ(api.ReqFromBankToFutureByFuture(nullptr, 13), -2);
    EXPECT_EQ(backend.from_bank_to_future_requests.size(), 1u);
    EXPECT_EQ(api.ReqFromBankToFutureByFuture(nullptr, 14), 0);
    EXPECT_EQ(backend.from_bank_to_future_requests.size(), 1u);
    EXPECT_EQ(backend.pending_callback_count(), 0u);

    // reset 清空记录与返回码队列。
    backend.reset();
    EXPECT_TRUE(backend.from_bank_to_future_requests.empty());
    EXPECT_TRUE(backend.from_future_to_bank_requests.empty());
    EXPECT_TRUE(backend.from_bank_to_future_return_codes.empty());
    EXPECT_EQ(backend.from_future_to_bank_return_code, 0);
}

TEST(FakeCtpLibTest, TransferRejectAndErrRtnStepsEchoRequestFields) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 0;

    CThostFtdcReqTransferField deposit{};
    std::strcpy(deposit.TradeCode, "202001");
    std::strcpy(deposit.AccountID, "acc1");
    deposit.TradeAmount = 10000.0;
    deposit.RequestID = 931;
    backend.push_step(FakeRequestKind::kFromBankToFuture, FakeStep::reject(50, "bank reject"));
    EXPECT_EQ(api.ReqFromBankToFutureByFuture(&deposit, 21), 0);
    ASSERT_EQ(backend.pending_callback_count(), 1u);
    now = kDefaultReplyDelayMs;
    auto callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspFromBankToFuture);
    EXPECT_EQ(callbacks[0].request_id, 21);
    EXPECT_TRUE(callbacks[0].is_last);
    ASSERT_TRUE(callbacks[0].req_transfer.has_value());
    EXPECT_STREQ(callbacks[0].req_transfer->TradeCode, "202001");
    EXPECT_EQ(callbacks[0].req_transfer->RequestID, 931);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 50);
    EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "bank reject");

    CThostFtdcReqTransferField withdraw{};
    std::strcpy(withdraw.TradeCode, "202002");
    std::strcpy(withdraw.AccountID, "acc1");
    withdraw.TradeAmount = 500.0;
    withdraw.RequestID = 932;
    backend.push_step(FakeRequestKind::kFromFutureToBank, FakeStep::err_rtn(61, "bank err rtn"));
    EXPECT_EQ(api.ReqFromFutureToBankByFuture(&withdraw, 22), 0);
    now += kDefaultReplyDelayMs;
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kErrRtnFutureToBank);
    ASSERT_TRUE(callbacks[0].req_transfer.has_value());
    EXPECT_STREQ(callbacks[0].req_transfer->TradeCode, "202002");
    EXPECT_EQ(callbacks[0].req_transfer->RequestID, 932);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 61);
    EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "bank err rtn");

    // 非零同步返回码不消费步骤、不入队、不记录。
    backend.push_step(FakeRequestKind::kFromBankToFuture, FakeStep::reject(70, "kept"));
    backend.from_bank_to_future_return_code = -3;
    EXPECT_EQ(api.ReqFromBankToFutureByFuture(&deposit, 23), -3);
    EXPECT_EQ(backend.from_bank_to_future_requests.size(), 2u);
    EXPECT_EQ(backend.pending_callback_count(), 0u);
    backend.from_bank_to_future_return_code = 0;
    EXPECT_EQ(api.ReqFromBankToFutureByFuture(&deposit, 24), 0);
    now += kDefaultReplyDelayMs;
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].request_id, 24);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 70);
}

TEST(FakeCtpLibTest, TransferInjectHelpersSetCallbackKindsAndPayloads) {
    FakeCtpBackend backend;
    CThostFtdcReqTransferField req_field{};
    std::strcpy(req_field.TradeCode, "202002");
    req_field.RequestID = 42;
    CThostFtdcRspInfoField info{};
    info.ErrorID = 9;
    backend.inject_rsp_from_future_to_bank(7, req_field, info);
    CThostFtdcRspTransferField rtn{};
    rtn.TradeAmount = 123.0;
    rtn.RequestID = 42;
    backend.inject_rtn_from_bank_to_future(rtn);
    backend.inject_rtn_from_future_to_bank(rtn);
    backend.inject_err_rtn_bank_to_future(req_field, info);
    backend.inject_err_rtn_future_to_bank(req_field, info);

    auto callbacks = take_all_due(backend, 0);
    ASSERT_EQ(callbacks.size(), 5u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspFromFutureToBank);
    EXPECT_EQ(callbacks[0].request_id, 7);
    ASSERT_TRUE(callbacks[0].req_transfer.has_value());
    EXPECT_EQ(callbacks[0].req_transfer->RequestID, 42);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 9);
    EXPECT_EQ(callbacks[1].kind, FakeCallbackKind::kRtnFromBankToFuture);
    ASSERT_TRUE(callbacks[1].rsp_transfer.has_value());
    EXPECT_DOUBLE_EQ(callbacks[1].rsp_transfer->TradeAmount, 123.0);
    EXPECT_EQ(callbacks[2].kind, FakeCallbackKind::kRtnFromFutureToBank);
    EXPECT_EQ(callbacks[3].kind, FakeCallbackKind::kErrRtnBankToFuture);
    EXPECT_EQ(callbacks[4].kind, FakeCallbackKind::kErrRtnFutureToBank);
}

// ============================================================================
// #933 转账流水查询：请求记录 / 返回码 / 空种子与分片 happy path / reject / 注入
// ============================================================================

TEST(FakeCtpLibTest, TransferSerialQueryRecordsFieldsAndDefaultHappyIsEmptyResult) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 420;
    backend.set_clock([&now] { return now; });

    CThostFtdcQryTransferSerialField qry{};
    std::strcpy(qry.BrokerID, "9999");
    std::strcpy(qry.AccountID, "acc1");
    EXPECT_EQ(api.ReqQryTransferSerial(&qry, 31), 0);
    ASSERT_EQ(backend.transfer_serial_query_requests.size(), 1u);
    const FakeTransferSerialQueryRequest& rec = backend.transfer_serial_query_requests.back();
    EXPECT_EQ(rec.request_id, 31);
    EXPECT_EQ(rec.clock_ms, 420);
    EXPECT_STREQ(rec.field.BrokerID, "9999");
    EXPECT_STREQ(rec.field.AccountID, "acc1");
    EXPECT_STREQ(rec.field.BankID, "") << "BankID must stay empty (no bank filter)";
    EXPECT_STREQ(rec.field.CurrencyID, "") << "CurrencyID must stay empty (no currency filter)";

    // 默认空种子 → 单个无数据行 + is_last=true 成功回调（rsp_info 非错，与其它查询同口径）。
    ASSERT_EQ(backend.pending_callback_count(), 1u);
    now = kDefaultReplyDelayMs;
    auto callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQryTransferSerial);
    EXPECT_EQ(callbacks[0].request_id, 31);
    EXPECT_TRUE(callbacks[0].is_last);
    EXPECT_FALSE(callbacks[0].transfer_serial.has_value());
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 0);

    // 返回码 FIFO 优先、标量回落；非零仍记录请求（发送已调 Req*）但不消费步骤、不入队。
    backend.transfer_serial_query_return_codes = {-2, 0};
    EXPECT_EQ(api.ReqQryTransferSerial(&qry, 32), -2);
    ASSERT_EQ(backend.transfer_serial_query_requests.size(), 2u);
    EXPECT_EQ(backend.transfer_serial_query_requests.back().request_id, 32);
    EXPECT_EQ(backend.pending_callback_count(), 0u);
    EXPECT_EQ(api.ReqQryTransferSerial(&qry, 33), 0);
    ASSERT_EQ(backend.transfer_serial_query_requests.size(), 3u);
    EXPECT_EQ(backend.transfer_serial_query_requests.back().request_id, 33);
    EXPECT_EQ(backend.pending_callback_count(), 1u);
    now += kDefaultReplyDelayMs;
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].request_id, 33);

    // 空指针：消费返回码但不记录、不入队。
    backend.transfer_serial_query_return_codes = {-3, 0};
    EXPECT_EQ(api.ReqQryTransferSerial(nullptr, 34), -3);
    EXPECT_EQ(api.ReqQryTransferSerial(nullptr, 35), 0);
    EXPECT_EQ(backend.transfer_serial_query_requests.size(), 3u);
    EXPECT_EQ(backend.pending_callback_count(), 0u);

    backend.reset();
    EXPECT_TRUE(backend.transfer_serial_query_requests.empty());
    EXPECT_TRUE(backend.transfer_serial_query_return_codes.empty());
    EXPECT_EQ(backend.transfer_serial_query_return_code, 0);
    EXPECT_TRUE(backend.transfer_serials.empty());
}

TEST(FakeCtpLibTest, TransferSerialSeedsProducePerRowCallbacksWithIsLast) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);

    FakeTransferSerialSeed first;
    first.plate_serial = 11;
    first.trade_code = "202001";
    first.bank_serial = "BS11";
    first.future_serial = 101;
    first.trade_amount = 1000.0;
    first.availability_flag = '1';
    FakeTransferSerialSeed second;
    second.plate_serial = 12;
    second.trade_code = "202002";
    second.bank_serial = "BS12";
    second.future_serial = 102;
    second.trade_amount = 2000.5;
    second.availability_flag = '2';
    second.trade_time = "10:00:00";
    second.bank_account = "6222000099998888";
    backend.transfer_serials = {first, second};

    CThostFtdcQryTransferSerialField qry{};
    std::strcpy(qry.BrokerID, "9999");
    std::strcpy(qry.AccountID, "acc1");
    EXPECT_EQ(api.ReqQryTransferSerial(&qry, 41), 0);
    ASSERT_EQ(backend.pending_callback_count(), 2u);
    auto callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 2u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQryTransferSerial);
    EXPECT_EQ(callbacks[0].request_id, 41);
    EXPECT_FALSE(callbacks[0].is_last) << "first of two rows is not the last fragment";
    ASSERT_TRUE(callbacks[0].transfer_serial.has_value());
    EXPECT_EQ(callbacks[0].transfer_serial->PlateSerial, 11);
    EXPECT_STREQ(callbacks[0].transfer_serial->TradeCode, "202001");
    EXPECT_STREQ(callbacks[0].transfer_serial->BankSerial, "BS11");
    EXPECT_EQ(callbacks[0].transfer_serial->FutureSerial, 101);
    EXPECT_DOUBLE_EQ(callbacks[0].transfer_serial->TradeAmount, 1000.0);
    EXPECT_EQ(callbacks[0].transfer_serial->AvailabilityFlag, '1');
    EXPECT_EQ(callbacks[1].kind, FakeCallbackKind::kRspQryTransferSerial);
    EXPECT_TRUE(callbacks[1].is_last);
    ASSERT_TRUE(callbacks[1].transfer_serial.has_value());
    EXPECT_EQ(callbacks[1].transfer_serial->PlateSerial, 12);
    EXPECT_STREQ(callbacks[1].transfer_serial->TradeCode, "202002");
    EXPECT_DOUBLE_EQ(callbacks[1].transfer_serial->TradeAmount, 2000.5);
    EXPECT_EQ(callbacks[1].transfer_serial->AvailabilityFlag, '2');
    EXPECT_STREQ(callbacks[1].transfer_serial->TradeTime, "10:00:00");
    EXPECT_STREQ(callbacks[1].transfer_serial->BankAccount, "6222000099998888");
}

TEST(FakeCtpLibTest, TransferSerialRejectRspErrorTimeoutSteps) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 0;

    CThostFtdcQryTransferSerialField qry{};
    std::strcpy(qry.BrokerID, "9999");
    std::strcpy(qry.AccountID, "acc1");

    // reject → 一条带 rsp_info 的查询回调（无行，is_last=true）。
    backend.push_step(FakeRequestKind::kQryTransferSerial,
                      FakeStep::reject(42, "serial query rejected"));
    EXPECT_EQ(api.ReqQryTransferSerial(&qry, 51), 0);
    ASSERT_EQ(backend.pending_callback_count(), 1u);
    now = kDefaultReplyDelayMs;
    auto callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQryTransferSerial);
    EXPECT_EQ(callbacks[0].request_id, 51);
    EXPECT_TRUE(callbacks[0].is_last);
    EXPECT_FALSE(callbacks[0].transfer_serial.has_value());
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 42);
    EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "serial query rejected");

    // rsp_error → 通用 OnRspError（按 request_id 路由，走既有路径）。
    backend.push_step(FakeRequestKind::kQryTransferSerial,
                      FakeStep::rsp_error(43, "serial rsp error"));
    EXPECT_EQ(api.ReqQryTransferSerial(&qry, 52), 0);
    now += kDefaultReplyDelayMs;
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspError);
    EXPECT_EQ(callbacks[0].request_id, 52);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 43);

    // timeout → 不应答（由会话超时收口）。
    backend.push_step(FakeRequestKind::kQryTransferSerial, FakeStep::timeout());
    EXPECT_EQ(api.ReqQryTransferSerial(&qry, 53), 0);
    now += kDefaultReplyDelayMs;
    EXPECT_TRUE(take_all_due(backend, now).empty());
    EXPECT_EQ(backend.transfer_serial_query_requests.size(), 3u);
}

TEST(FakeCtpLibTest, TransferSerialInjectHelperSetsCallbackFields) {
    FakeCtpBackend backend;
    CThostFtdcTransferSerialField row{};
    row.PlateSerial = 77;
    std::strcpy(row.TradeCode, "202001");
    row.TradeAmount = 88.5;
    CThostFtdcRspInfoField info{};
    info.ErrorID = 5;
    std::strcpy(info.ErrorMsg, "injected error");

    backend.inject_rsp_qry_transfer_serial(61, row, std::nullopt, /*is_last=*/false,
                                           std::chrono::milliseconds(kDefaultReplyDelayMs));
    backend.inject_rsp_qry_transfer_serial(61, std::nullopt, info, /*is_last=*/true);

    // 第一条延迟 1100ms，第二条 0ms：虚拟时钟推进后按到期时刻交付。
    auto immediate = take_all_due(backend, 0);
    ASSERT_EQ(immediate.size(), 1u);
    EXPECT_EQ(immediate[0].kind, FakeCallbackKind::kRspQryTransferSerial);
    EXPECT_EQ(immediate[0].request_id, 61);
    EXPECT_TRUE(immediate[0].is_last);
    EXPECT_FALSE(immediate[0].transfer_serial.has_value());
    ASSERT_TRUE(immediate[0].rsp_info.has_value());
    EXPECT_EQ(immediate[0].rsp_info->ErrorID, 5);
    EXPECT_STREQ(immediate[0].rsp_info->ErrorMsg, "injected error");

    auto delayed = take_all_due(backend, kDefaultReplyDelayMs);
    ASSERT_EQ(delayed.size(), 1u);
    EXPECT_EQ(delayed[0].request_id, 61);
    EXPECT_FALSE(delayed[0].is_last);
    ASSERT_TRUE(delayed[0].transfer_serial.has_value());
    EXPECT_EQ(delayed[0].transfer_serial->PlateSerial, 77);
    EXPECT_STREQ(delayed[0].transfer_serial->TradeCode, "202001");
    EXPECT_DOUBLE_EQ(delayed[0].transfer_serial->TradeAmount, 88.5);
}

// ============================================================================
// #934 银行余额查询：请求记录 / 默认 happy OnRsp / reject / err_rtn / timeout / 注入
// ============================================================================

TEST(FakeCtpLibTest, BankBalanceQueryRecordsFieldsAndDefaultHappyRspCallback) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 430;
    backend.set_clock([&now] { return now; });

    CThostFtdcReqQueryAccountField query{};
    std::strcpy(query.TradeCode, "204002");
    std::strcpy(query.BankID, "1");
    std::strcpy(query.BankAccount, "6222020200112233");
    std::strcpy(query.BankPassWord, "bank-secret-934");
    std::strcpy(query.Password, "future-secret-934");
    std::strcpy(query.AccountID, "acc1");
    std::strcpy(query.CurrencyID, "CNY");
    query.CustType = THOST_FTDC_CT_Person;
    query.RequestID = 934;
    EXPECT_EQ(api.ReqQueryBankAccountMoneyByFuture(&query, 51), 0);
    ASSERT_EQ(backend.query_bank_balance_requests.size(), 1u);
    const FakeQueryBankBalanceRequest& rec = backend.query_bank_balance_requests.back();
    EXPECT_EQ(rec.request_id, 51);
    EXPECT_EQ(rec.clock_ms, 430);
    EXPECT_STREQ(rec.field.TradeCode, "204002");
    EXPECT_STREQ(rec.field.BankID, "1");
    EXPECT_STREQ(rec.field.BankAccount, "6222020200112233");
    EXPECT_STREQ(rec.field.BankPassWord, "bank-secret-934");
    EXPECT_STREQ(rec.field.Password, "future-secret-934");
    EXPECT_STREQ(rec.field.AccountID, "acc1");
    EXPECT_STREQ(rec.field.CurrencyID, "CNY");
    EXPECT_EQ(rec.field.CustType, THOST_FTDC_CT_Person);
    EXPECT_EQ(rec.field.RequestID, 934);

    // 默认 happy path → 一条 OnRsp 成功回调（回显请求字段，ErrorID=0，is_last=true）；
    // 银行权威 OnRtn 由用例注入。
    ASSERT_EQ(backend.pending_callback_count(), 1u);
    now = kDefaultReplyDelayMs;
    auto callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQueryBankAccountMoneyByFuture);
    EXPECT_EQ(callbacks[0].request_id, 51);
    EXPECT_TRUE(callbacks[0].is_last);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 0);
    ASSERT_TRUE(callbacks[0].req_query_account.has_value());
    EXPECT_STREQ(callbacks[0].req_query_account->TradeCode, "204002");
    EXPECT_EQ(callbacks[0].req_query_account->RequestID, 934);

    // 返回码 FIFO 优先、标量回落；非零仍记录请求但不消费步骤、不入队。
    backend.query_bank_balance_return_codes = {-2, 0};
    EXPECT_EQ(api.ReqQueryBankAccountMoneyByFuture(&query, 52), -2);
    ASSERT_EQ(backend.query_bank_balance_requests.size(), 2u);
    EXPECT_EQ(backend.query_bank_balance_requests.back().request_id, 52);
    EXPECT_EQ(backend.pending_callback_count(), 0u);
    EXPECT_EQ(api.ReqQueryBankAccountMoneyByFuture(&query, 53), 0);
    ASSERT_EQ(backend.query_bank_balance_requests.size(), 3u);
    EXPECT_EQ(backend.query_bank_balance_requests.back().request_id, 53);
    EXPECT_EQ(backend.pending_callback_count(), 1u);
    now += kDefaultReplyDelayMs;
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].request_id, 53);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQueryBankAccountMoneyByFuture);

    // 空指针：消费返回码但不记录、不入队。
    backend.query_bank_balance_return_codes = {-3, 0};
    EXPECT_EQ(api.ReqQueryBankAccountMoneyByFuture(nullptr, 54), -3);
    EXPECT_EQ(api.ReqQueryBankAccountMoneyByFuture(nullptr, 55), 0);
    EXPECT_EQ(backend.query_bank_balance_requests.size(), 3u);
    EXPECT_EQ(backend.pending_callback_count(), 0u);

    backend.reset();
    EXPECT_TRUE(backend.query_bank_balance_requests.empty());
    EXPECT_TRUE(backend.query_bank_balance_return_codes.empty());
    EXPECT_EQ(backend.query_bank_balance_return_code, 0);
}

TEST(FakeCtpLibTest, BankBalanceRejectErrRtnTimeoutStepsAndInjectHelpers) {
    FakeCtpBackend backend;
    FakeTraderApi api(backend);
    std::int64_t now = 0;
    backend.set_clock([&now] { return now; });

    CThostFtdcReqQueryAccountField query{};
    std::strcpy(query.TradeCode, "204002");
    std::strcpy(query.BankID, "1");
    std::strcpy(query.BankAccount, "6222020200112233");
    std::strcpy(query.AccountID, "acc1");
    query.RequestID = 940;

    // reject → OnRsp 错误并回显请求字段（含 RequestID）。
    backend.push_step(FakeRequestKind::kQueryBankBalance,
                      FakeStep::reject(42, "bank balance rejected"));
    EXPECT_EQ(api.ReqQueryBankAccountMoneyByFuture(&query, 61), 0);
    ASSERT_EQ(backend.pending_callback_count(), 1u);
    now = kDefaultReplyDelayMs;
    auto callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRspQueryBankAccountMoneyByFuture);
    EXPECT_EQ(callbacks[0].request_id, 61);
    ASSERT_TRUE(callbacks[0].req_query_account.has_value());
    EXPECT_EQ(callbacks[0].req_query_account->RequestID, 940);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 42);
    EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "bank balance rejected");

    // err_rtn → OnErrRtn 异步错误回报（回显请求字段 + rsp_info）。
    backend.push_step(FakeRequestKind::kQueryBankBalance,
                      FakeStep::err_rtn(61, "bank balance err rtn"));
    EXPECT_EQ(api.ReqQueryBankAccountMoneyByFuture(&query, 62), 0);
    now += kDefaultReplyDelayMs;
    callbacks = deliver_due_callbacks(backend);
    ASSERT_EQ(callbacks.size(), 1u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kErrRtnQueryBankBalanceByFuture);
    ASSERT_TRUE(callbacks[0].req_query_account.has_value());
    EXPECT_EQ(callbacks[0].req_query_account->RequestID, 940);
    ASSERT_TRUE(callbacks[0].rsp_info.has_value());
    EXPECT_EQ(callbacks[0].rsp_info->ErrorID, 61);
    EXPECT_STREQ(callbacks[0].rsp_info->ErrorMsg, "bank balance err rtn");

    // timeout → 不应答。
    backend.push_step(FakeRequestKind::kQueryBankBalance, FakeStep::timeout());
    EXPECT_EQ(api.ReqQueryBankAccountMoneyByFuture(&query, 63), 0);
    now += kDefaultReplyDelayMs;
    EXPECT_TRUE(take_all_due(backend, now).empty());
    EXPECT_EQ(backend.query_bank_balance_requests.size(), 3u);

    // 注入 helper：Rsp / OnRtn / OnErrRtn。
    CThostFtdcReqQueryAccountField req_field{};
    std::strcpy(req_field.BankID, "1");
    req_field.RequestID = 77;
    CThostFtdcRspInfoField info{};
    info.ErrorID = 9;
    std::strcpy(info.ErrorMsg, "injected error");
    backend.inject_rsp_query_bank_account_money_by_future(
        71, req_field, info, /*is_last=*/false, std::chrono::milliseconds(kDefaultReplyDelayMs));
    CThostFtdcNotifyQueryAccountField notify{};
    notify.RequestID = 77;
    notify.BankUseAmount = 1234.5;
    notify.BankFetchAmount = 1200.25;
    std::strcpy(notify.TradeTime, "10:11:12");
    backend.inject_rtn_query_bank_balance_by_future(notify);
    backend.inject_err_rtn_query_bank_balance_by_future(req_field, info);

    auto immediate = take_all_due(backend, now);
    ASSERT_EQ(immediate.size(), 2u);
    EXPECT_EQ(immediate[0].kind, FakeCallbackKind::kRtnQueryBankBalanceByFuture);
    ASSERT_TRUE(immediate[0].notify_query_account.has_value());
    EXPECT_EQ(immediate[0].notify_query_account->RequestID, 77);
    EXPECT_DOUBLE_EQ(immediate[0].notify_query_account->BankUseAmount, 1234.5);
    EXPECT_DOUBLE_EQ(immediate[0].notify_query_account->BankFetchAmount, 1200.25);
    EXPECT_STREQ(immediate[0].notify_query_account->TradeTime, "10:11:12");
    EXPECT_EQ(immediate[1].kind, FakeCallbackKind::kErrRtnQueryBankBalanceByFuture);
    ASSERT_TRUE(immediate[1].req_query_account.has_value());
    EXPECT_EQ(immediate[1].req_query_account->RequestID, 77);
    ASSERT_TRUE(immediate[1].rsp_info.has_value());
    EXPECT_EQ(immediate[1].rsp_info->ErrorID, 9);

    auto delayed = take_all_due(backend, now + kDefaultReplyDelayMs);
    ASSERT_EQ(delayed.size(), 1u);
    EXPECT_EQ(delayed[0].kind, FakeCallbackKind::kRspQueryBankAccountMoneyByFuture);
    EXPECT_EQ(delayed[0].request_id, 71);
    EXPECT_FALSE(delayed[0].is_last);
    ASSERT_TRUE(delayed[0].req_query_account.has_value());
    EXPECT_EQ(delayed[0].req_query_account->RequestID, 77);
    ASSERT_TRUE(delayed[0].rsp_info.has_value());
    EXPECT_EQ(delayed[0].rsp_info->ErrorID, 9);
    EXPECT_STREQ(delayed[0].rsp_info->ErrorMsg, "injected error");
}

// ============================================================================
// #936 银行发起/冲正 10 回调：inject helper 种类 / 载荷 / 虚拟时钟延迟 / 同刻顺序 / reset
// ============================================================================

TEST(FakeCtpLibTest, BankInitiatedAndRepealInjectHelpersSetKindsPayloadsAndOrdering) {
    FakeCtpBackend backend;
    std::int64_t now = 1000;
    backend.set_clock([&now] { return now; });

    CThostFtdcRspTransferField transfer{};
    std::strcpy(transfer.TradeCode, "202001");
    transfer.TradeAmount = 66.5;
    transfer.PlateSerial = 501;
    CThostFtdcRspRepealField repeal{};
    std::strcpy(repeal.TradeCode, "202002");
    repeal.TradeAmount = 77.5;
    repeal.PlateRepealSerial = 601;
    repeal.RepealTimeInterval = 30;
    repeal.RepealedTimes = 1;
    CThostFtdcReqRepealField req{};
    std::strcpy(req.TradeCode, "202001");
    req.TradeAmount = 88.5;
    req.RequestID = 936;
    req.RepealTimeInterval = 45;
    CThostFtdcRspInfoField info{};
    info.ErrorID = 31;
    std::strcpy(info.ErrorMsg, "manual repeal rejected");

    // 10 个 helper 均默认 0 延迟：同刻按入队顺序交付。
    backend.inject_rtn_from_bank_to_future_by_bank(transfer);
    backend.inject_rtn_from_future_to_bank_by_bank(transfer);
    backend.inject_rtn_repeal_from_bank_to_future_by_bank(repeal);
    backend.inject_rtn_repeal_from_future_to_bank_by_bank(repeal);
    backend.inject_rtn_repeal_from_bank_to_future_by_future(repeal);
    backend.inject_rtn_repeal_from_future_to_bank_by_future(repeal);
    backend.inject_rtn_repeal_from_bank_to_future_by_future_manual(repeal);
    backend.inject_rtn_repeal_from_future_to_bank_by_future_manual(repeal);
    backend.inject_err_rtn_repeal_bank_to_future_by_future_manual(req, info);
    backend.inject_err_rtn_repeal_future_to_bank_by_future_manual(std::nullopt, info);

    auto callbacks = take_all_due(backend, now);
    ASSERT_EQ(callbacks.size(), 10u);
    EXPECT_EQ(callbacks[0].kind, FakeCallbackKind::kRtnFromBankToFutureByBank);
    EXPECT_EQ(callbacks[1].kind, FakeCallbackKind::kRtnFromFutureToBankByBank);
    EXPECT_EQ(callbacks[2].kind, FakeCallbackKind::kRtnRepealFromBankToFutureByBank);
    EXPECT_EQ(callbacks[3].kind, FakeCallbackKind::kRtnRepealFromFutureToBankByBank);
    EXPECT_EQ(callbacks[4].kind, FakeCallbackKind::kRtnRepealFromBankToFutureByFuture);
    EXPECT_EQ(callbacks[5].kind, FakeCallbackKind::kRtnRepealFromFutureToBankByFuture);
    EXPECT_EQ(callbacks[6].kind, FakeCallbackKind::kRtnRepealFromBankToFutureByFutureManual);
    EXPECT_EQ(callbacks[7].kind, FakeCallbackKind::kRtnRepealFromFutureToBankByFutureManual);
    EXPECT_EQ(callbacks[8].kind, FakeCallbackKind::kErrRtnRepealBankToFutureByFutureManual);
    EXPECT_EQ(callbacks[9].kind, FakeCallbackKind::kErrRtnRepealFutureToBankByFutureManual);

    ASSERT_TRUE(callbacks[0].rsp_transfer.has_value());
    EXPECT_DOUBLE_EQ(callbacks[0].rsp_transfer->TradeAmount, 66.5);
    EXPECT_STREQ(callbacks[0].rsp_transfer->TradeCode, "202001");
    EXPECT_EQ(callbacks[0].rsp_transfer->PlateSerial, 501);
    ASSERT_TRUE(callbacks[1].rsp_transfer.has_value());
    EXPECT_DOUBLE_EQ(callbacks[1].rsp_transfer->TradeAmount, 66.5);
    for (std::size_t i = 2; i <= 7; ++i) {
        ASSERT_TRUE(callbacks[i].rsp_repeal.has_value()) << "index=" << i;
        EXPECT_DOUBLE_EQ(callbacks[i].rsp_repeal->TradeAmount, 77.5) << "index=" << i;
        EXPECT_STREQ(callbacks[i].rsp_repeal->TradeCode, "202002") << "index=" << i;
        EXPECT_EQ(callbacks[i].rsp_repeal->PlateRepealSerial, 601) << "index=" << i;
        EXPECT_EQ(callbacks[i].rsp_repeal->RepealTimeInterval, 30) << "index=" << i;
        EXPECT_EQ(callbacks[i].rsp_repeal->RepealedTimes, 1) << "index=" << i;
    }
    ASSERT_TRUE(callbacks[8].req_repeal.has_value());
    EXPECT_STREQ(callbacks[8].req_repeal->TradeCode, "202001");
    EXPECT_DOUBLE_EQ(callbacks[8].req_repeal->TradeAmount, 88.5);
    EXPECT_EQ(callbacks[8].req_repeal->RequestID, 936);
    EXPECT_EQ(callbacks[8].req_repeal->RepealTimeInterval, 45);
    ASSERT_TRUE(callbacks[8].rsp_info.has_value());
    EXPECT_EQ(callbacks[8].rsp_info->ErrorID, 31);
    EXPECT_STREQ(callbacks[8].rsp_info->ErrorMsg, "manual repeal rejected");
    EXPECT_FALSE(callbacks[9].req_repeal.has_value());
    ASSERT_TRUE(callbacks[9].rsp_info.has_value());
    EXPECT_EQ(callbacks[9].rsp_info->ErrorID, 31);

    // 虚拟时钟延迟：按到期时刻交付，未到期不交付；不同到期时刻互不越序。
    CThostFtdcRspTransferField delayed_transfer{};
    delayed_transfer.TradeCode[0] = 'X';
    delayed_transfer.TradeAmount = 12.25;
    backend.inject_rtn_from_future_to_bank_by_bank(delayed_transfer,
                                                   std::chrono::milliseconds(300));
    CThostFtdcRspRepealField delayed_repeal{};
    delayed_repeal.TradeAmount = 34.5;
    backend.inject_rtn_repeal_from_bank_to_future_by_future(delayed_repeal,
                                                            std::chrono::milliseconds(150));
    EXPECT_TRUE(take_all_due(backend, now).empty());
    EXPECT_EQ(backend.next_callback_due_ms(), now + 150);
    auto early = take_all_due(backend, now + 150);
    ASSERT_EQ(early.size(), 1u);
    EXPECT_EQ(early[0].kind, FakeCallbackKind::kRtnRepealFromBankToFutureByFuture);
    ASSERT_TRUE(early[0].rsp_repeal.has_value());
    EXPECT_DOUBLE_EQ(early[0].rsp_repeal->TradeAmount, 34.5);
    EXPECT_TRUE(take_all_due(backend, now + 299).empty());
    auto late = take_all_due(backend, now + 300);
    ASSERT_EQ(late.size(), 1u);
    EXPECT_EQ(late[0].kind, FakeCallbackKind::kRtnFromFutureToBankByBank);
    ASSERT_TRUE(late[0].rsp_transfer.has_value());
    EXPECT_DOUBLE_EQ(late[0].rsp_transfer->TradeAmount, 12.25);
    EXPECT_EQ(late[0].rsp_transfer->TradeCode[0], 'X');

    // reset 清空待交付回调（含新 optional 字段承载的回调）。
    backend.inject_rtn_repeal_from_bank_to_future_by_future_manual(repeal);
    backend.inject_err_rtn_repeal_future_to_bank_by_future_manual(req, info);
    ASSERT_EQ(backend.pending_callback_count(), 2u);
    backend.reset();
    EXPECT_EQ(backend.pending_callback_count(), 0u);
    EXPECT_TRUE(take_all_due(backend, now + 10000).empty());
}
