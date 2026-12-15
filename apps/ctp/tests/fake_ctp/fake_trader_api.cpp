#include "fake_trader_api.h"

#include <stdexcept>
#include <type_traits>

namespace dztrader::ctp::test {

// 假类必须实现厂商头的全部纯虚方法；厂商头新增方法而未重生成 stub 时，这里先于
// 测试实例化报错（ADR 0085：新增纯虚方法 -> 假类编译失败）。
static_assert(!std::is_abstract_v<FakeTraderApi>,
              "fake_trader_api must implement every CThostFtdcTraderApi pure virtual method; "
              "regenerate fake_trader_api_stubs.* with scripts/gen_fake_ctp_stubs.py");

FakeTraderApi::FakeTraderApi(FakeCtpBackend& backend)
    : backend_(backend) {}

void FakeTraderApi::Release() {
    backend_.released = true;
    delete this;
}

void FakeTraderApi::Init() { backend_.init_called = true; }

void FakeTraderApi::SubscribePrivateTopic(THOST_TE_RESUME_TYPE, int) {}

void FakeTraderApi::SubscribePublicTopic(THOST_TE_RESUME_TYPE) {}

void FakeTraderApi::RegisterSpi(CThostFtdcTraderSpi* pSpi) { backend_.registered_spi = pSpi; }

void FakeTraderApi::RegisterFront(char* pszFrontAddress) {
    if (pszFrontAddress != nullptr) {
        backend_.registered_fronts.emplace_back(pszFrontAddress);
    }
}

int FakeTraderApi::ReqAuthenticate(CThostFtdcReqAuthenticateField* pReqAuthenticateField,
                                   int nRequestID) {
    if (pReqAuthenticateField != nullptr) {
        backend_.authenticate_requests.push_back(
            FakeAuthenticateRequest{*pReqAuthenticateField, nRequestID});
    }
    return backend_.authenticate_return_code;
}

int FakeTraderApi::ReqUserLogin(CThostFtdcReqUserLoginField* pReqUserLoginField, int nRequestID) {
    if (pReqUserLoginField != nullptr) {
        backend_.user_login_requests.push_back(
            FakeUserLoginRequest{*pReqUserLoginField, nRequestID});
    }
    return backend_.login_return_code;
}

int FakeTraderApi::ReqSettlementInfoConfirm(
    CThostFtdcSettlementInfoConfirmField* pSettlementInfoConfirm, int nRequestID) {
    if (pSettlementInfoConfirm != nullptr) {
        backend_.settlement_confirm_requests.push_back(
            FakeSettlementConfirmRequest{*pSettlementInfoConfirm, nRequestID});
    }
    return backend_.settlement_confirm_return_code;
}

// 按 ADR 0085 决策 3，后端只做请求捕获与返回码配置，不自动泵响应：常规用例经公开的
// `on_*` 注入响应。ReqOrderInsert 的 order_insert_return_codes 按调用顺序 FIFO 弹出返回码。
int FakeTraderApi::ReqQryInstrument(CThostFtdcQryInstrumentField* pQryInstrument, int nRequestID) {
    if (pQryInstrument != nullptr) {
        backend_.instrument_query_requests.push_back(
            FakeInstrumentQueryRequest{*pQryInstrument, nRequestID});
    }
    return backend_.instrument_query_return_code;
}

int FakeTraderApi::ReqQrySettlementInfo(CThostFtdcQrySettlementInfoField* pQrySettlementInfo,
                                        int nRequestID) {
    if (pQrySettlementInfo != nullptr) {
        backend_.settlement_info_query_requests.push_back(
            FakeSettlementInfoQueryRequest{*pQrySettlementInfo, nRequestID});
        if (backend_.settlement_info_query_throw) {
            throw std::runtime_error("fake settlement query send failed");
        }
    }
    return backend_.settlement_info_query_return_code;
}

int FakeTraderApi::ReqQryTradingAccount(CThostFtdcQryTradingAccountField* pQryTradingAccount,
                                        int nRequestID) {
    if (pQryTradingAccount != nullptr) {
        backend_.trading_account_query_requests.push_back(
            FakeTradingAccountQueryRequest{*pQryTradingAccount, nRequestID});
    }
    return backend_.trading_account_query_return_code;
}

int FakeTraderApi::ReqQryInvestorPosition(CThostFtdcQryInvestorPositionField* pQryInvestorPosition,
                                          int nRequestID) {
    if (pQryInvestorPosition != nullptr) {
        backend_.position_query_requests.push_back(
            FakePositionQueryRequest{*pQryInvestorPosition, nRequestID});
    }
    return backend_.position_query_return_code;
}

int FakeTraderApi::ReqOrderInsert(CThostFtdcInputOrderField* pInputOrder, int nRequestID) {
    if (pInputOrder != nullptr) {
        backend_.order_insert_requests.push_back(FakeOrderInsertRequest{*pInputOrder, nRequestID});
    }
    if (!backend_.order_insert_return_codes.empty()) {
        const int ret = backend_.order_insert_return_codes.front();
        backend_.order_insert_return_codes.pop_front();
        return ret;
    }
    return backend_.order_insert_return_code;
}

int FakeTraderApi::ReqOrderAction(CThostFtdcInputOrderActionField* pInputOrderAction,
                                  int nRequestID) {
    if (pInputOrderAction != nullptr) {
        backend_.cancel_requests.push_back(FakeCancelRequest{*pInputOrderAction, nRequestID});
    }
    return backend_.cancel_return_code;
}

}  // namespace dztrader::ctp::test

namespace {

/// 工厂创建的 API 共用的默认测试后端（函数内静态，避免静态初始化顺序问题）。
dztrader::ctp::test::FakeCtpBackend& factory_backend() {
    static dztrader::ctp::test::FakeCtpBackend backend;
    return backend;
}

}  // namespace

CThostFtdcTraderApi* CThostFtdcTraderApi::CreateFtdcTraderApi(const char*, bool) {
    return new dztrader::ctp::test::FakeTraderApi(factory_backend());
}

const char* CThostFtdcTraderApi::GetApiVersion() { return "6.7.13"; }
