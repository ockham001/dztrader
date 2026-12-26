#include "fake_trader_api.h"

#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

namespace dztrader::ctp::test {

// 假类必须实现厂商头的全部纯虚方法；厂商头新增方法而未重生成 stub 时，这里先于
// 测试实例化报错（ADR 0085：新增纯虚方法 -> 假类编译失败）。
static_assert(!std::is_abstract_v<FakeTraderApi>,
              "fake_trader_api must implement every CThostFtdcTraderApi pure virtual method; "
              "regenerate fake_trader_api_stubs.* with scripts/gen_fake_ctp_stubs.py");

FakeTraderApi::FakeTraderApi(FakeCtpBackend& backend)
    : backend_(backend) {}

void FakeTraderApi::Release() {
    // 注意：`delete this` 之后不能再经 `this` 访问成员；先持后端引用加锁写完标志，出作用域
    // 解锁后再自我销毁。
    FakeCtpBackend& backend = backend_;
    {
        auto guard = backend.lock();
        backend.released = true;
    }
    delete this;
}

void FakeTraderApi::Init() {
    auto guard = backend_.lock();
    backend_.init_called = true;
}

void FakeTraderApi::SubscribePrivateTopic(THOST_TE_RESUME_TYPE, int) {}

void FakeTraderApi::SubscribePublicTopic(THOST_TE_RESUME_TYPE) {}

void FakeTraderApi::RegisterSpi(CThostFtdcTraderSpi* pSpi) {
    auto guard = backend_.lock();
    backend_.registered_spi = pSpi;
}

void FakeTraderApi::RegisterFront(char* pszFrontAddress) {
    auto guard = backend_.lock();
    if (pszFrontAddress != nullptr) {
        backend_.registered_fronts.emplace_back(pszFrontAddress);
    }
}

// 16 个业务 Req 方法（Authenticate / UserLogin / SettlementInfoConfirm / QryInstrument /
// QryInvestorPosition / QryInvestorPositionDetail / QryTradingAccount / QryTransferSerial /
// QrySettlementInfo / OrderInsert /
// OrderAction / UserPasswordUpdate / TradingAccountPasswordUpdate / FromBankToFutureByFuture /
// FromFutureToBankByFuture / QueryBankAccountMoneyByFuture）统一口径（ADR 0085 决策 3 / #909 /
// #910 / #931 / #932 / #933 / #934；其余手写方法是控制面，见上）：
// - 同步返回码按 `FakeRequestKind` 的 FIFO 队列优先、标量回落；
// - 非空指针记录请求字段 / nRequestID / 虚拟时钟；
// - 发送成功（返回码 0）时由后端消费故障注入/脚本步骤并生成柜台侧待泵回调；
//   发送失败（非 0）时柜台未收到请求，不消费脚本步骤也不生成回调。
//   报单录入 / 撤单被纳入统一脚本口径：kHappy 不生成即时回调（受理成功），kReject /
//   kErrRtn 分别生成同步拒绝 / 异步错误回报（见 fake_ctp_backend.cpp）。
// 唯一例外：`ReqQrySettlementInfo` 的 `settlement_info_query_throw` 异常注入保留旧的
// 「记录请求后立即抛」语义——抛出时尚未消费返回码队列，避免异常吞掉下一次尝试的返回码。
int FakeTraderApi::ReqAuthenticate(CThostFtdcReqAuthenticateField* pReqAuthenticateField,
                                   int nRequestID) {
    auto guard = backend_.lock();
    const int ret = backend_.consume_return_code(FakeRequestKind::kAuthenticate);
    if (pReqAuthenticateField != nullptr) {
        backend_.authenticate_requests.push_back(
            FakeAuthenticateRequest{*pReqAuthenticateField, nRequestID, backend_.now_ms()});
        if (ret == 0) {
            backend_.on_request(FakeRequestKind::kAuthenticate, nRequestID);
        }
    }
    return ret;
}

int FakeTraderApi::ReqUserLogin(CThostFtdcReqUserLoginField* pReqUserLoginField, int nRequestID) {
    auto guard = backend_.lock();
    const int ret = backend_.consume_return_code(FakeRequestKind::kUserLogin);
    if (pReqUserLoginField != nullptr) {
        backend_.user_login_requests.push_back(
            FakeUserLoginRequest{*pReqUserLoginField, nRequestID, backend_.now_ms()});
        if (ret == 0) {
            backend_.on_request(FakeRequestKind::kUserLogin, nRequestID);
        }
    }
    return ret;
}

int FakeTraderApi::ReqSettlementInfoConfirm(
    CThostFtdcSettlementInfoConfirmField* pSettlementInfoConfirm, int nRequestID) {
    auto guard = backend_.lock();
    const int ret = backend_.consume_return_code(FakeRequestKind::kSettlementConfirm);
    if (pSettlementInfoConfirm != nullptr) {
        backend_.settlement_confirm_requests.push_back(
            FakeSettlementConfirmRequest{*pSettlementInfoConfirm, nRequestID, backend_.now_ms()});
        if (ret == 0) {
            backend_.on_request(FakeRequestKind::kSettlementConfirm, nRequestID);
        }
    }
    return ret;
}

int FakeTraderApi::ReqQryInstrument(CThostFtdcQryInstrumentField* pQryInstrument, int nRequestID) {
    auto guard = backend_.lock();
    const int ret = backend_.consume_return_code(FakeRequestKind::kQryInstrument);
    if (pQryInstrument != nullptr) {
        backend_.instrument_query_requests.push_back(
            FakeInstrumentQueryRequest{*pQryInstrument, nRequestID, backend_.now_ms()});
        if (ret == 0) {
            backend_.on_request(FakeRequestKind::kQryInstrument, nRequestID);
        }
    }
    return ret;
}

int FakeTraderApi::ReqQrySettlementInfo(CThostFtdcQrySettlementInfoField* pQrySettlementInfo,
                                        int nRequestID) {
    auto guard = backend_.lock();
    if (pQrySettlementInfo != nullptr) {
        backend_.settlement_info_query_requests.push_back(
            FakeSettlementInfoQueryRequest{*pQrySettlementInfo, nRequestID, backend_.now_ms()});
        // 异常注入保留旧口径：先记录请求再抛；此时未消费返回码队列 / 脚本步骤
        // （异常路径是上述统一口径的唯一例外）。空指针路径不抛，返回值消费口径与其余方法一致。
        if (backend_.settlement_info_query_throw) {
            throw std::runtime_error("fake settlement query send failed");
        }
    }
    const int ret = backend_.consume_return_code(FakeRequestKind::kQrySettlementInfo);
    if (pQrySettlementInfo != nullptr && ret == 0) {
        backend_.on_request(FakeRequestKind::kQrySettlementInfo, nRequestID);
    }
    return ret;
}

int FakeTraderApi::ReqQryTradingAccount(CThostFtdcQryTradingAccountField* pQryTradingAccount,
                                        int nRequestID) {
    auto guard = backend_.lock();
    const int ret = backend_.consume_return_code(FakeRequestKind::kQryTradingAccount);
    if (pQryTradingAccount != nullptr) {
        backend_.trading_account_query_requests.push_back(
            FakeTradingAccountQueryRequest{*pQryTradingAccount, nRequestID, backend_.now_ms()});
        if (ret == 0) {
            backend_.on_request(FakeRequestKind::kQryTradingAccount, nRequestID);
        }
    }
    return ret;
}

int FakeTraderApi::ReqQryTransferSerial(CThostFtdcQryTransferSerialField* pQryTransferSerial,
                                        int nRequestID) {
    auto guard = backend_.lock();
    const int ret = backend_.consume_return_code(FakeRequestKind::kQryTransferSerial);
    if (pQryTransferSerial != nullptr) {
        backend_.transfer_serial_query_requests.push_back(
            FakeTransferSerialQueryRequest{*pQryTransferSerial, nRequestID, backend_.now_ms()});
        if (ret == 0) {
            backend_.on_request(FakeRequestKind::kQryTransferSerial, nRequestID);
        }
    }
    return ret;
}

int FakeTraderApi::ReqQryInvestorPosition(CThostFtdcQryInvestorPositionField* pQryInvestorPosition,
                                          int nRequestID) {
    auto guard = backend_.lock();
    const int ret = backend_.consume_return_code(FakeRequestKind::kQryInvestorPosition);
    if (pQryInvestorPosition != nullptr) {
        backend_.position_query_requests.push_back(
            FakePositionQueryRequest{*pQryInvestorPosition, nRequestID, backend_.now_ms()});
        if (ret == 0) {
            backend_.on_request(FakeRequestKind::kQryInvestorPosition, nRequestID);
        }
    }
    return ret;
}

int FakeTraderApi::ReqQryInvestorPositionDetail(
    CThostFtdcQryInvestorPositionDetailField* pQryInvestorPositionDetail, int nRequestID) {
    auto guard = backend_.lock();
    const int ret = backend_.consume_return_code(FakeRequestKind::kQryInvestorPositionDetail);
    if (pQryInvestorPositionDetail != nullptr) {
        backend_.position_detail_query_requests.push_back(FakePositionDetailQueryRequest{
            *pQryInvestorPositionDetail, nRequestID, backend_.now_ms()});
        if (ret == 0) {
            backend_.on_request(FakeRequestKind::kQryInvestorPositionDetail, nRequestID);
        }
    }
    return ret;
}

int FakeTraderApi::ReqOrderInsert(CThostFtdcInputOrderField* pInputOrder, int nRequestID) {
    auto guard = backend_.lock();
    const int ret = backend_.consume_return_code(FakeRequestKind::kOrderInsert);
    if (pInputOrder != nullptr) {
        backend_.order_insert_requests.push_back(
            FakeOrderInsertRequest{*pInputOrder, nRequestID, backend_.now_ms()});
        if (ret == 0) {
            backend_.on_request(FakeRequestKind::kOrderInsert, nRequestID);
        }
    }
    return ret;
}

int FakeTraderApi::ReqOrderAction(CThostFtdcInputOrderActionField* pInputOrderAction,
                                  int nRequestID) {
    auto guard = backend_.lock();
    const int ret = backend_.consume_return_code(FakeRequestKind::kOrderAction);
    if (pInputOrderAction != nullptr) {
        backend_.cancel_requests.push_back(
            FakeCancelRequest{*pInputOrderAction, nRequestID, backend_.now_ms()});
        if (ret == 0) {
            backend_.on_request(FakeRequestKind::kOrderAction, nRequestID);
        }
    }
    return ret;
}

int FakeTraderApi::ReqUserPasswordUpdate(CThostFtdcUserPasswordUpdateField* pUserPasswordUpdate,
                                         int nRequestID) {
    auto guard = backend_.lock();
    const int ret = backend_.consume_return_code(FakeRequestKind::kUserPasswordUpdate);
    if (pUserPasswordUpdate != nullptr) {
        backend_.user_password_update_requests.push_back(
            FakeUserPasswordUpdateRequest{*pUserPasswordUpdate, nRequestID, backend_.now_ms()});
        if (ret == 0) {
            backend_.on_request(FakeRequestKind::kUserPasswordUpdate, nRequestID);
        }
    }
    return ret;
}

int FakeTraderApi::ReqTradingAccountPasswordUpdate(
    CThostFtdcTradingAccountPasswordUpdateField* pTradingAccountPasswordUpdate, int nRequestID) {
    auto guard = backend_.lock();
    const int ret = backend_.consume_return_code(FakeRequestKind::kTradingAccountPasswordUpdate);
    if (pTradingAccountPasswordUpdate != nullptr) {
        backend_.trading_account_password_update_requests.push_back(
            FakeTradingAccountPasswordUpdateRequest{*pTradingAccountPasswordUpdate, nRequestID,
                                                    backend_.now_ms()});
        if (ret == 0) {
            backend_.on_request(FakeRequestKind::kTradingAccountPasswordUpdate, nRequestID);
        }
    }
    return ret;
}

int FakeTraderApi::ReqFromBankToFutureByFuture(CThostFtdcReqTransferField* pReqTransfer,
                                               int nRequestID) {
    auto guard = backend_.lock();
    const int ret = backend_.consume_return_code(FakeRequestKind::kFromBankToFuture);
    if (pReqTransfer != nullptr) {
        backend_.from_bank_to_future_requests.push_back(
            FakeTransferRequest{*pReqTransfer, nRequestID, backend_.now_ms()});
        if (ret == 0) {
            backend_.on_request(FakeRequestKind::kFromBankToFuture, nRequestID);
        }
    }
    return ret;
}

int FakeTraderApi::ReqFromFutureToBankByFuture(CThostFtdcReqTransferField* pReqTransfer,
                                               int nRequestID) {
    auto guard = backend_.lock();
    const int ret = backend_.consume_return_code(FakeRequestKind::kFromFutureToBank);
    if (pReqTransfer != nullptr) {
        backend_.from_future_to_bank_requests.push_back(
            FakeTransferRequest{*pReqTransfer, nRequestID, backend_.now_ms()});
        if (ret == 0) {
            backend_.on_request(FakeRequestKind::kFromFutureToBank, nRequestID);
        }
    }
    return ret;
}

int FakeTraderApi::ReqQueryBankAccountMoneyByFuture(
    CThostFtdcReqQueryAccountField* pReqQueryAccount, int nRequestID) {
    auto guard = backend_.lock();
    const int ret = backend_.consume_return_code(FakeRequestKind::kQueryBankBalance);
    if (pReqQueryAccount != nullptr) {
        backend_.query_bank_balance_requests.push_back(
            FakeQueryBankBalanceRequest{*pReqQueryAccount, nRequestID, backend_.now_ms()});
        if (ret == 0) {
            backend_.on_request(FakeRequestKind::kQueryBankBalance, nRequestID);
        }
    }
    return ret;
}

}  // namespace dztrader::ctp::test

namespace {

/// 链接期 `GetApiVersion()` 的版本串存储（函数内静态，避免静态初始化顺序问题）。
std::string& factory_api_version_storage() {
    static std::string version = "6.7.13";
    return version;
}

}  // namespace

dztrader::ctp::test::FakeCtpBackend& dztrader::ctp::test::factory_backend() {
    static FakeCtpBackend backend;
    return backend;
}

void dztrader::ctp::test::set_factory_api_version(std::string version) {
    factory_api_version_storage() = std::move(version);
}

void dztrader::ctp::test::reset_factory_api_version() { factory_api_version_storage() = "6.7.13"; }

CThostFtdcTraderApi* CThostFtdcTraderApi::CreateFtdcTraderApi(const char*, bool) {
    return new dztrader::ctp::test::FakeTraderApi(dztrader::ctp::test::factory_backend());
}

const char* CThostFtdcTraderApi::GetApiVersion() { return factory_api_version_storage().c_str(); }
