// 由 scripts/gen_fake_ctp_stubs.py 生成，勿手改。
// 契约: CThostFtdcMdApi 纯虚方法全集减去 fake_md_api.h 中的手写 override。

#include "fake_md_api.h"

namespace dztrader::ctp::test {

int FakeMdApi::Join() { return 0; }

const char* FakeMdApi::GetTradingDay() { return nullptr; }

void FakeMdApi::RegisterNameServer(char*) {}

void FakeMdApi::RegisterFensUserInfo(CThostFtdcFensUserInfoField*) {}

int FakeMdApi::SubscribeForQuoteRsp(char**, int) { return 0; }

int FakeMdApi::UnSubscribeForQuoteRsp(char**, int) { return 0; }

int FakeMdApi::ReqUserLogout(CThostFtdcUserLogoutField*, int) { return 0; }

int FakeMdApi::ReqQryMulticastInstrument(CThostFtdcQryMulticastInstrumentField*, int) { return 0; }

}  // namespace dztrader::ctp::test
