#ifndef DZTRADER_CTP_TESTS_FAKE_CTP_FAKE_MD_API_H_
#define DZTRADER_CTP_TESTS_FAKE_CTP_FAKE_MD_API_H_

#include <string>

#include <ThostFtdcMdApi.h>

#include "fake_md_backend.h"

namespace dztrader::ctp::test {

/// 假 CTP 行情 API（链接期替身，ADR 0085 / #1129）。
///
/// 7 个生产 md 源码实际使用的实例方法手写实现（见 fake_md_api.cpp），其余 8 个纯虚方法由
/// scripts/gen_fake_ctp_stubs.py 从真实厂商头生成到 fake_md_api_stubs.inc（勿手改）。
/// 3 个业务请求方法（ReqUserLogin / SubscribeMarketData / UnSubscribeMarketData）统一口径：
/// 返回码 FIFO 优先、标量回落，非空指针记录请求，返回 0 时由后端消费步骤并生成待泵回调。
/// 工厂创建的实例由 Release() 自我销毁；外部不得 delete。
class FakeMdApi final : public CThostFtdcMdApi {
public:
    explicit FakeMdApi(FakeMdBackend& backend);

    // 手写的 7 个纯虚方法（gen_fake_ctp_stubs.py 从这些 override 声明解析手写集合）。
    void Release() override;
    void Init() override;
    void RegisterFront(char* pszFrontAddress) override;
    void RegisterSpi(CThostFtdcMdSpi* pSpi) override;
    int SubscribeMarketData(char* ppInstrumentID[], int nCount) override;
    int UnSubscribeMarketData(char* ppInstrumentID[], int nCount) override;
    int ReqUserLogin(CThostFtdcReqUserLoginField* pReqUserLoginField, int nRequestID) override;

    // 其余纯虚方法的声明由脚本生成（ret name(args) override;）。
#include "fake_md_api_stubs.inc"

private:
    FakeMdBackend& backend_;
};

/// 链接期静态工厂 `CThostFtdcMdApi::CreateFtdcMdApi` 使用的进程级测试后端
/// （空工厂路径经静态工厂创建假 API 时使用；用例 TearDown 调 `reset()`）。
FakeMdBackend& factory_backend();

/// 链接期 `CThostFtdcMdApi::GetApiVersion()` 返回的版本串（默认 "6.7.13"）。
/// 测试可覆盖以验证 `MdApi` 构造把版本写入状态机。
void set_factory_api_version(std::string version);

/// 恢复默认版本串 "6.7.13"。
void reset_factory_api_version();

}  // namespace dztrader::ctp::test

#endif  // DZTRADER_CTP_TESTS_FAKE_CTP_FAKE_MD_API_H_
