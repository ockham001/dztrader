#ifndef DZTRADER_CTP_TESTS_FAKE_CTP_FAKE_CTP_BACKEND_H_
#define DZTRADER_CTP_TESTS_FAKE_CTP_FAKE_CTP_BACKEND_H_

#include <string>
#include <vector>

#include <ThostFtdcTraderApi.h>

namespace dztrader::ctp::test {

/// 一条被假 CTP API 记录的撤单请求（真正构造出的字段 + 传入的 nRequestID）。
struct FakeCancelRequest {
    CThostFtdcInputOrderActionField field{};
    int request_id = -1;
};

/// 测试后端：假 CTP 库的柜台侧行为与记录（当前只覆盖撤单试点所需基础能力）。
class FakeCtpBackend {
public:
    std::vector<FakeCancelRequest> cancel_requests;  ///< ReqOrderAction 记录（按调用顺序）
    int cancel_return_code = 0;                      ///< ReqOrderAction 返回码配置（默认 0）
    bool init_called = false;                        ///< Init() 是否被调用
    bool released = false;                           ///< Release() 是否被调用
    CThostFtdcTraderSpi* registered_spi = nullptr;   ///< RegisterSpi 记录
    std::vector<std::string> registered_fronts;      ///< RegisterFront 记录（按调用顺序）

    /// 清空全部记录与返码配置，回到默认。
    void reset();
};

}  // namespace dztrader::ctp::test

#endif  // DZTRADER_CTP_TESTS_FAKE_CTP_FAKE_CTP_BACKEND_H_
