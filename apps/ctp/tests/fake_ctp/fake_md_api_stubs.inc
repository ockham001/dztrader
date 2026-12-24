// 由 scripts/gen_fake_ctp_stubs.py 生成，勿手改。
// 契约: CThostFtdcMdApi 纯虚方法全集减去 fake_md_api.h 中的手写 override。

int Join() override;
const char* GetTradingDay() override;
void RegisterNameServer(char* pszNsAddress) override;
void RegisterFensUserInfo(CThostFtdcFensUserInfoField* pFensUserInfo) override;
int SubscribeForQuoteRsp(char** ppInstrumentID, int nCount) override;
int UnSubscribeForQuoteRsp(char** ppInstrumentID, int nCount) override;
int ReqUserLogout(CThostFtdcUserLogoutField* pUserLogout, int nRequestID) override;
int ReqQryMulticastInstrument(CThostFtdcQryMulticastInstrumentField* pQryMulticastInstrument, int nRequestID) override;
