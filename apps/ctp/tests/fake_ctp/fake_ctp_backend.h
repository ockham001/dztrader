#ifndef DZTRADER_CTP_TESTS_FAKE_CTP_FAKE_CTP_BACKEND_H_
#define DZTRADER_CTP_TESTS_FAKE_CTP_FAKE_CTP_BACKEND_H_

#include <deque>
#include <string>
#include <vector>

#include <ThostFtdcTraderApi.h>

namespace dztrader::ctp::test {

/// 一条被假 CTP API 记录的撤单请求（真正构造出的字段 + 传入的 nRequestID）。
struct FakeCancelRequest {
    CThostFtdcInputOrderActionField field{};
    int request_id = -1;
};

/// 一条被假 CTP API 记录的报单录入请求（真正构造出的字段 + 传入的 nRequestID）。
struct FakeOrderInsertRequest {
    CThostFtdcInputOrderField field{};
    int request_id = -1;
};

/// 一条被假 CTP API 记录的合约查询请求。
struct FakeInstrumentQueryRequest {
    CThostFtdcQryInstrumentField field{};
    int request_id = -1;
};

/// 一条被假 CTP API 记录的持仓查询请求。
struct FakePositionQueryRequest {
    CThostFtdcQryInvestorPositionField field{};
    int request_id = -1;
};

/// 一条被假 CTP API 记录的认证请求。
struct FakeAuthenticateRequest {
    CThostFtdcReqAuthenticateField field{};
    int request_id = -1;
};

/// 一条被假 CTP API 记录的用户登录请求。
struct FakeUserLoginRequest {
    CThostFtdcReqUserLoginField field{};
    int request_id = -1;
};

/// 一条被假 CTP API 记录的结算单确认请求。
struct FakeSettlementConfirmRequest {
    CThostFtdcSettlementInfoConfirmField field{};
    int request_id = -1;
};

/// 一条被假 CTP API 记录的结算单查询请求。
struct FakeSettlementInfoQueryRequest {
    CThostFtdcQrySettlementInfoField field{};
    int request_id = -1;
};

/// 一条被假 CTP API 记录的资金查询请求。
struct FakeTradingAccountQueryRequest {
    CThostFtdcQryTradingAccountField field{};
    int request_id = -1;
};

/// 测试后端：假 CTP 库的柜台侧行为与记录（撤单 / 报单录入 / 合约查询 / 持仓查询 /
/// 认证 / 登录 / 结算确认 / 结算单查询 / 资金查询请求捕获）。
///
/// 按 ADR 0085 决策 3，后端只负责请求捕获与返回码配置，不自动泵响应：常规用例由测试经
/// 公开的 `on_*` 注入响应。
class FakeCtpBackend {
public:
    std::vector<FakeCancelRequest> cancel_requests;  ///< ReqOrderAction 记录（按调用顺序）
    int cancel_return_code = 0;                      ///< ReqOrderAction 返回码配置（默认 0）
    /// ReqOrderInsert 记录（按调用顺序）
    std::vector<FakeOrderInsertRequest> order_insert_requests;
    int order_insert_return_code = 0;  ///< ReqOrderInsert 默认返回码
    /// ReqOrderInsert 返回码覆盖队列：按调用顺序逐个弹出；队列空时回落 order_insert_return_code。
    std::deque<int> order_insert_return_codes;
    /// ReqQryInstrument 记录（按调用顺序）
    std::vector<FakeInstrumentQueryRequest> instrument_query_requests;
    int instrument_query_return_code = 0;  ///< ReqQryInstrument 返回码配置（默认 0）
    /// ReqQryInvestorPosition 记录（按调用顺序）
    std::vector<FakePositionQueryRequest> position_query_requests;
    int position_query_return_code = 0;  ///< ReqQryInvestorPosition 返回码配置（默认 0）
    /// ReqAuthenticate 记录（按调用顺序）
    std::vector<FakeAuthenticateRequest> authenticate_requests;
    int authenticate_return_code = 0;  ///< ReqAuthenticate 返回码配置（默认 0）
    /// ReqUserLogin 记录（按调用顺序）
    std::vector<FakeUserLoginRequest> user_login_requests;
    int login_return_code = 0;  ///< ReqUserLogin 返回码配置（默认 0）
    /// ReqSettlementInfoConfirm 记录（按调用顺序）
    std::vector<FakeSettlementConfirmRequest> settlement_confirm_requests;
    int settlement_confirm_return_code = 0;  ///< ReqSettlementInfoConfirm 返回码配置（默认 0）
    /// ReqQrySettlementInfo 记录（按调用顺序）
    std::vector<FakeSettlementInfoQueryRequest> settlement_info_query_requests;
    int settlement_info_query_return_code = 0;  ///< ReqQrySettlementInfo 返回码配置（默认 0）
    /// 单一异常注入开关（仅用于保留 OnRspError 异常边界用例）：为 true 时
    /// ReqQrySettlementInfo 记录请求后抛出 std::runtime_error。
    bool settlement_info_query_throw = false;
    /// ReqQryTradingAccount 记录（按调用顺序）
    std::vector<FakeTradingAccountQueryRequest> trading_account_query_requests;
    int trading_account_query_return_code = 0;      ///< ReqQryTradingAccount 返回码配置（默认 0）
    bool init_called = false;                       ///< Init() 是否被调用
    bool released = false;                          ///< Release() 是否被调用
    CThostFtdcTraderSpi* registered_spi = nullptr;  ///< RegisterSpi 记录
    std::vector<std::string> registered_fronts;     ///< RegisterFront 记录（按调用顺序）

    /// 清空全部记录与返码配置，回到默认。
    void reset();
};

}  // namespace dztrader::ctp::test

#endif  // DZTRADER_CTP_TESTS_FAKE_CTP_FAKE_CTP_BACKEND_H_
