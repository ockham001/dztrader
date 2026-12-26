#ifndef DZTRADER_CTP_TESTS_FAKE_CTP_FAKE_TRADER_API_H_
#define DZTRADER_CTP_TESTS_FAKE_CTP_FAKE_TRADER_API_H_

#include <string>

#include <ThostFtdcTraderApi.h>

#include "fake_ctp_backend.h"

namespace dztrader::ctp::test {

/// 假 CTP 交易 API（链接期替身，ADR 0085）。
///
/// 22 个实际使用的方法手写实现（见 fake_trader_api.cpp），其余纯虚方法由
/// scripts/gen_fake_ctp_stubs.py 从真实厂商头生成到 fake_trader_api_stubs.inc（勿手改）。
/// 16 个业务 Req 方法（登录链 / 查询 / 报单录入 / 撤单 / 改密 / 出入金 / 银行余额查询）统一
/// 口径：返回码 FIFO 优先、标量回落，非空指针记录请求，返回 0 时由后端消费脚本步骤并生成
/// 待泵回调（#909 / #910 / #931 / #932 / #933 / #934）。
/// 工厂创建的实例由 Release() 自我销毁；外部不得 delete。
class FakeTraderApi final : public CThostFtdcTraderApi {
public:
    explicit FakeTraderApi(FakeCtpBackend& backend);

    // 手写的 22 个纯虚方法（gen_fake_ctp_stubs.py 从这些 override 声明解析手写集合）。
    void Release() override;
    void Init() override;
    void SubscribePrivateTopic(THOST_TE_RESUME_TYPE nResumeType, int nSeqNo = 1) override;
    void SubscribePublicTopic(THOST_TE_RESUME_TYPE nResumeType) override;
    void RegisterSpi(CThostFtdcTraderSpi* pSpi) override;
    void RegisterFront(char* pszFrontAddress) override;
    int ReqAuthenticate(CThostFtdcReqAuthenticateField* pReqAuthenticateField,
                        int nRequestID) override;
    int ReqUserLogin(CThostFtdcReqUserLoginField* pReqUserLoginField, int nRequestID) override;
    int ReqSettlementInfoConfirm(CThostFtdcSettlementInfoConfirmField* pSettlementInfoConfirm,
                                 int nRequestID) override;
    int ReqQryInstrument(CThostFtdcQryInstrumentField* pQryInstrument, int nRequestID) override;
    int ReqQrySettlementInfo(CThostFtdcQrySettlementInfoField* pQrySettlementInfo,
                             int nRequestID) override;
    int ReqQryTradingAccount(CThostFtdcQryTradingAccountField* pQryTradingAccount,
                             int nRequestID) override;
    int ReqQryTransferSerial(CThostFtdcQryTransferSerialField* pQryTransferSerial,
                             int nRequestID) override;
    int ReqQryInvestorPosition(CThostFtdcQryInvestorPositionField* pQryInvestorPosition,
                               int nRequestID) override;
    int ReqQryInvestorPositionDetail(
        CThostFtdcQryInvestorPositionDetailField* pQryInvestorPositionDetail,
        int nRequestID) override;
    int ReqOrderInsert(CThostFtdcInputOrderField* pInputOrder, int nRequestID) override;
    int ReqOrderAction(CThostFtdcInputOrderActionField* pInputOrderAction, int nRequestID) override;
    int ReqUserPasswordUpdate(CThostFtdcUserPasswordUpdateField* pUserPasswordUpdate,
                              int nRequestID) override;
    int ReqTradingAccountPasswordUpdate(
        CThostFtdcTradingAccountPasswordUpdateField* pTradingAccountPasswordUpdate,
        int nRequestID) override;
    int ReqFromBankToFutureByFuture(CThostFtdcReqTransferField* pReqTransfer,
                                    int nRequestID) override;
    int ReqFromFutureToBankByFuture(CThostFtdcReqTransferField* pReqTransfer,
                                    int nRequestID) override;
    int ReqQueryBankAccountMoneyByFuture(CThostFtdcReqQueryAccountField* pReqQueryAccount,
                                         int nRequestID) override;

    // 其余纯虚方法的声明由脚本生成（ret name(args) override;）。
#include "fake_trader_api_stubs.inc"

private:
    FakeCtpBackend& backend_;
};

/// 链接期静态工厂 `CThostFtdcTraderApi::CreateFtdcTraderApi` 使用的进程级测试后端
/// （#911 装配/L3 用例：`TdApi` 走生产无工厂路径，经静态工厂创建假 API；用例由此读取
/// 控制面/请求记录，并经 `registered_spi` 拿到真实 `TdSpi*`）。用例 TearDown 调 `reset()`。
FakeCtpBackend& factory_backend();

/// 链接期 `CThostFtdcTraderApi::GetApiVersion()` 返回的版本串（默认 "6.7.13"）。
/// 测试可覆盖以验证 `AccountSession::open()` 把版本写入状态机（#911）。
void set_factory_api_version(std::string version);

/// 恢复默认版本串 "6.7.13"。
void reset_factory_api_version();

}  // namespace dztrader::ctp::test

#endif  // DZTRADER_CTP_TESTS_FAKE_CTP_FAKE_TRADER_API_H_
