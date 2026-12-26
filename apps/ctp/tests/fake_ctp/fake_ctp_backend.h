#ifndef DZTRADER_CTP_TESTS_FAKE_CTP_FAKE_CTP_BACKEND_H_
#define DZTRADER_CTP_TESTS_FAKE_CTP_FAKE_CTP_BACKEND_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <ThostFtdcTraderApi.h>

namespace dztrader::ctp::test {

class FakeTraderApi;

/// 一条被假 CTP API 记录的撤单请求（真正构造出的字段 + 传入的 nRequestID）。
struct FakeCancelRequest {
    CThostFtdcInputOrderActionField field{};
    int request_id = -1;
    /// 请求时刻的测试虚拟时钟（毫秒；由 `FakeCtpBackend::set_clock` 注入；未注入为 0）。
    std::int64_t clock_ms = 0;
};

/// 一条被假 CTP API 记录的报单录入请求（真正构造出的字段 + 传入的 nRequestID）。
struct FakeOrderInsertRequest {
    CThostFtdcInputOrderField field{};
    int request_id = -1;
    std::int64_t clock_ms = 0;
};

/// 一条被假 CTP API 记录的合约查询请求。
struct FakeInstrumentQueryRequest {
    CThostFtdcQryInstrumentField field{};
    int request_id = -1;
    std::int64_t clock_ms = 0;
};

/// 一条被假 CTP API 记录的持仓查询请求。
struct FakePositionQueryRequest {
    CThostFtdcQryInvestorPositionField field{};
    int request_id = -1;
    std::int64_t clock_ms = 0;
};

/// 一条被假 CTP API 记录的持仓明细查询请求（ADR 0092 Amend）。
struct FakePositionDetailQueryRequest {
    CThostFtdcQryInvestorPositionDetailField field{};
    int request_id = -1;
    std::int64_t clock_ms = 0;
};

/// 一条被假 CTP API 记录的认证请求。
struct FakeAuthenticateRequest {
    CThostFtdcReqAuthenticateField field{};
    int request_id = -1;
    std::int64_t clock_ms = 0;
};

/// 一条被假 CTP API 记录的用户登录请求。
struct FakeUserLoginRequest {
    CThostFtdcReqUserLoginField field{};
    int request_id = -1;
    std::int64_t clock_ms = 0;
};

/// 一条被假 CTP API 记录的结算单确认请求。
struct FakeSettlementConfirmRequest {
    CThostFtdcSettlementInfoConfirmField field{};
    int request_id = -1;
    std::int64_t clock_ms = 0;
};

/// 一条被假 CTP API 记录的结算单查询请求。
struct FakeSettlementInfoQueryRequest {
    CThostFtdcQrySettlementInfoField field{};
    int request_id = -1;
    std::int64_t clock_ms = 0;
};

/// 一条被假 CTP API 记录的资金查询请求。
struct FakeTradingAccountQueryRequest {
    CThostFtdcQryTradingAccountField field{};
    int request_id = -1;
    std::int64_t clock_ms = 0;
};

/// 一条被假 CTP API 记录的转账流水查询请求（#933）。
struct FakeTransferSerialQueryRequest {
    CThostFtdcQryTransferSerialField field{};
    int request_id = -1;
    std::int64_t clock_ms = 0;
};

/// 一条被假 CTP API 记录的登录密码修改请求（#931）。
struct FakeUserPasswordUpdateRequest {
    CThostFtdcUserPasswordUpdateField field{};
    int request_id = -1;
    std::int64_t clock_ms = 0;
};

/// 一条被假 CTP API 记录的资金密码修改请求（#931）。
struct FakeTradingAccountPasswordUpdateRequest {
    CThostFtdcTradingAccountPasswordUpdateField field{};
    int request_id = -1;
    std::int64_t clock_ms = 0;
};

/// 一条被假 CTP API 记录的出入金请求（#932）。
struct FakeTransferRequest {
    CThostFtdcReqTransferField field{};
    int request_id = -1;
    std::int64_t clock_ms = 0;
};

/// 一条被假 CTP API 记录的银行余额查询请求（#934）。
struct FakeQueryBankBalanceRequest {
    CThostFtdcReqQueryAccountField field{};
    int request_id = -1;
    std::int64_t clock_ms = 0;
};

/// 测试后端支持故障注入与显式脚本编排的请求种类（登录链 + 查询通道 + 报单录入/撤单；
/// #909 / #910；#931 追加修改登录/资金密码；#932 追加出入金两方向；#934 追加银行余额查询）。
/// 每种请求的发送返回码沿用既有配置：登录/查询用各自的 `*_return_code[s]`；报单录入用
/// `order_insert_return_code[s]`；撤单用 `cancel_return_code[s]`；改密用
/// `user_password_update_return_code[s]` / `trading_account_password_update_return_code[s]`；
/// 出入金用 `from_bank_to_future_return_code[s]` / `from_future_to_bank_return_code[s]`；
/// 银行余额查询用 `query_bank_balance_return_code[s]`（FIFO 队列优先、标量回落）。
enum class FakeRequestKind : std::uint8_t {
    kAuthenticate,
    kUserLogin,
    kSettlementConfirm,
    kQryInstrument,
    kQryInvestorPosition,
    kQryInvestorPositionDetail,
    kQryTradingAccount,
    kQrySettlementInfo,
    kOrderInsert,
    kOrderAction,
    kUserPasswordUpdate,
    kTradingAccountPasswordUpdate,
    kFromBankToFuture,
    kFromFutureToBank,
    kQryTransferSerial,
    kQueryBankBalance,
};

/// 单次请求的柜台侧处理结果（故障注入 / 显式脚本步骤）。
///
/// 语义：
/// - `kHappy`：按后端 payload 配置生成默认 happy path 应答（分页/分片一次全部入队）。
///   报单录入 / 撤单受理成功不产生任何即时回调（CTP 的成交/委托流回报由交易所异步推送，
///   由 `inject_rtn_order` / `inject_rtn_trade` 或 `inject_callback` 注入）。
/// - `kReject`：柜台拒绝 —— 对应 `OnRsp*` 携带 `ErrorID = error_id`（认证/登录/结算确认
///   此类回调即 CTP 的拒绝语义；查询类为带错误码的 `OnRspQry*`；报单录入生成
///   `OnRspOrderInsert` 并回显最近报单请求的 `input_order`；撤单生成 `OnRspOrderAction` 并
///   回显最近撤单请求的 `input_order_action`）；不产生数据行。
/// - `kErrRtn`：异步错误回报（无 `request_id` / `is_last` 语义）：报单录入生成
///   `OnErrRtnOrderInsert`（回显最近报单请求的 `input_order` + `rsp_info`）；撤单生成
///   `OnErrRtnOrderAction`（由最近撤单请求转换的 `order_action` + `rsp_info`）；对其它 7 类
///   按 `kReject` 路径处理（防御性回落）。
/// - `kRspError`：通用错误响应 `OnRspError`（按 `nRequestID` 路由，对所有请求种类生效）。
///   仅对会话有路由的请求有意义（查询 / 结算确认）；认证/登录没有 `OnRspError` 路由，
///   拒绝请用 `kReject`。
/// - `kTimeout`：不应答（由会话超时 / 看门狗收口）；所有请求种类均不产生回调。
/// - `kDisconnect`：不回应答，改为交付 `OnFrontDisconnected(disconnect_reason)`。
///
/// `delay` 覆盖默认应答延迟（`FakeCtpBackend::reply_delay`）；未给时回落到该默认值。
/// `reverse_callbacks` 为真时把本次请求生成的回调序列倒序交付（乱序故障注入）。
struct FakeStep {
    enum class Kind : std::uint8_t {
        kHappy,
        kReject,
        kErrRtn,
        kRspError,
        kTimeout,
        kDisconnect,
    };

    Kind kind = Kind::kHappy;
    int error_id = 0;
    std::string error_msg;
    std::optional<std::chrono::milliseconds> delay;
    bool reverse_callbacks = false;
    int disconnect_reason = 0;

    [[nodiscard]] static FakeStep happy() { return FakeStep{}; }
    [[nodiscard]] static FakeStep reject(int error_id, std::string error_msg = {});
    [[nodiscard]] static FakeStep err_rtn(int error_id, std::string error_msg = {});
    [[nodiscard]] static FakeStep rsp_error(int error_id, std::string error_msg = {});
    [[nodiscard]] static FakeStep timeout();
    [[nodiscard]] static FakeStep disconnect(int reason = 0);
    /// 覆盖应答/事件延迟（相对请求到达的虚拟毫秒）。
    [[nodiscard]] FakeStep with_delay(std::chrono::milliseconds by) const;
    /// 本次请求生成的回调倒序交付（乱序）。
    [[nodiscard]] FakeStep reversed() const;
};

/// 整段流程脚本条目：`request` 种类的请求到达时应用 `step`。
struct FakeFlowStep {
    FakeRequestKind request = FakeRequestKind::kAuthenticate;
    FakeStep step;
};

/// 柜台侧回调种类（默认 happy path 与显式脚本共用的待泵交付单元）。
enum class FakeCallbackKind : std::uint8_t {
    kFrontConnected,
    kFrontDisconnected,
    kRspAuthenticate,
    kRspUserLogin,
    kRspSettlementInfoConfirm,
    kRspQryInstrument,
    kRspQryInvestorPosition,
    kRspQryInvestorPositionDetail,
    kRspQryTradingAccount,
    kRspQrySettlementInfo,
    kRspError,
    /// #910 报单/撤单回报：同步拒绝 / 异步错误回报 / 实时委托与成交
    kRspOrderInsert,
    kRspOrderAction,
    kErrRtnOrderInsert,
    kErrRtnOrderAction,
    kRtnOrder,
    kRtnTrade,
    kRspUserPasswordUpdate,
    kRspTradingAccountPasswordUpdate,
    /// #932 出入金回调
    kRspFromBankToFuture,
    kRspFromFutureToBank,
    kRtnFromBankToFuture,
    kRtnFromFutureToBank,
    kErrRtnBankToFuture,
    kErrRtnFutureToBank,
    /// #933 转账流水查询响应
    kRspQryTransferSerial,
    /// #934 银行余额查询回调
    kRspQueryBankAccountMoneyByFuture,
    kRtnQueryBankBalanceByFuture,
    kErrRtnQueryBankBalanceByFuture,
    /// #936 银行发起 / 冲正回调（2 银行发起 + 6 冲正结果 + 2 手工冲正错误）
    kRtnFromBankToFutureByBank,
    kRtnFromFutureToBankByBank,
    kRtnRepealFromBankToFutureByBank,
    kRtnRepealFromFutureToBankByBank,
    kRtnRepealFromBankToFutureByFuture,
    kRtnRepealFromFutureToBankByFuture,
    kRtnRepealFromBankToFutureByFutureManual,
    kRtnRepealFromFutureToBankByFutureManual,
    kErrRtnRepealBankToFutureByFutureManual,
    kErrRtnRepealFutureToBankByFutureManual,
};

/// 一条待测试端泵交付的柜台侧回调（与一次 CTP SPI 回调一一对应）。
///
/// 假 CTP 库不依赖 `AccountSession`：后端只生成这类回调数据；测试夹具（`TestHarness`）的泵
/// 在虚拟时钟的到期时刻把它转成 `AccountSession::on_*` 的公开事件入口调用。
struct FakeCallback {
    FakeCallbackKind kind = FakeCallbackKind::kFrontConnected;
    int request_id = -1;
    bool is_last = true;
    int disconnect_reason = 0;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    std::optional<CThostFtdcRspAuthenticateField> rsp_authenticate;
    std::optional<CThostFtdcRspUserLoginField> rsp_user_login;
    std::optional<CThostFtdcSettlementInfoConfirmField> settlement_confirm;
    std::optional<CThostFtdcInstrumentField> instrument;
    std::optional<CThostFtdcInvestorPositionField> investor_position;
    std::optional<CThostFtdcInvestorPositionDetailField> investor_position_detail;
    std::optional<CThostFtdcTradingAccountField> trading_account;
    std::optional<CThostFtdcSettlementInfoField> settlement_info;
    std::optional<CThostFtdcInputOrderField> input_order;
    std::optional<CThostFtdcInputOrderActionField> input_order_action;
    std::optional<CThostFtdcOrderActionField> order_action;
    std::optional<CThostFtdcOrderField> rtn_order;
    std::optional<CThostFtdcTradeField> rtn_trade;
    /// #931：密码修改响应的回显字段（happy path 回显请求字段；reject 无回显）。
    std::optional<CThostFtdcUserPasswordUpdateField> user_password_update;
    std::optional<CThostFtdcTradingAccountPasswordUpdateField> trading_account_password_update;
    /// #932：出入金回调回显字段（OnRsp / OnErrRtn 回显 ReqTransfer，OnRtn 携带 RspTransfer）。
    std::optional<CThostFtdcReqTransferField> req_transfer;
    std::optional<CThostFtdcRspTransferField> rsp_transfer;
    /// #933：转账流水查询响应行（空 = 无数据行的空结果回调）。
    std::optional<CThostFtdcTransferSerialField> transfer_serial;
    /// #934：银行余额查询回调字段（OnRsp / OnErrRtn 回显请求，OnRtn 携带结果）。
    std::optional<CThostFtdcReqQueryAccountField> req_query_account;
    std::optional<CThostFtdcNotifyQueryAccountField> notify_query_account;
    /// #936：银行发起 / 冲正回调字段（RspTransfer 复用 `rsp_transfer`，RspInfo 复用 `rsp_info`；
    /// 冲正结果携带 RspRepeal，手工冲正错误回显 ReqRepeal）。
    std::optional<CThostFtdcRspRepealField> rsp_repeal;
    std::optional<CThostFtdcReqRepealField> req_repeal;
};

/// 默认 happy path 的合约行种子（一条合约 = 一次 `OnRspQryInstrument` 回调）。
struct FakeInstrumentSeed {
    std::string instrument_id = "IF2506";
    std::string exchange_id = "CFFEX";
    std::string product_id;
    std::string instrument_name;
    char product_class = THOST_FTDC_PC_Futures;
    double price_tick = 0.2;
    int32_t volume_multiple = 300;
    int32_t min_limit_order_volume = 1;
    int32_t max_limit_order_volume = 500;
    int32_t min_market_order_volume = 1;
    int32_t max_market_order_volume = 500;
    int is_trading = 1;
    char position_date_type = THOST_FTDC_PDT_UseHistory;
};

/// 默认 happy path 的持仓行种子（一条持仓 = 一次 `OnRspQryInvestorPosition` 回调）。
struct FakePositionSeed {
    std::string instrument_id = "IF2506";
    std::string exchange_id = "CFFEX";
    std::string investor_id;
    char posi_direction = THOST_FTDC_PD_Long;
    int32_t position = 2;
    int32_t today_position = 1;
    int32_t yd_position = 1;
    double position_cost = 2.0 * 300.0 * 3900.0;
    /// OpenCost（0 = 旧夹具默认，open_price 落 0）；用例按需给开仓成本。
    double open_cost = 0.0;
    /// PreSettlementPrice（0 = 旧夹具默认；非 SHFE 今昨拆分用）。
    double pre_settlement_price = 0.0;
    int32_t long_frozen = 0;
    int32_t short_frozen = 0;
};

/// 默认 happy path 的持仓明细行种子（一条明细 = 一次 `OnRspQryInvestorPositionDetail` 回调）。
/// `direction` 是开仓成交的买卖方向（买开→多头，卖开→空头）；`open_date` 早于登录交易日
/// 即昨仓批次。
struct FakePositionDetailSeed {
    std::string instrument_id = "IF2506";
    std::string exchange_id = "CFFEX";
    char direction = THOST_FTDC_D_Buy;
    std::string open_date = "20261009";
    std::string trade_id = "T001";
    std::string trading_day;  ///< 空 = 使用 `login_trading_day`
    int32_t volume = 1;
    double open_price = 3900.0;
    char hedge_flag = THOST_FTDC_HF_Speculation;
    char trade_type = THOST_FTDC_TRDT_Common;
};

/// 默认 happy path 的资金行种子（一条资金 = 一次 `OnRspQryTradingAccount` 回调）。
struct FakeTradingAccountSeed {
    std::string account_id;
    double balance = 100000.0;
    double available = 85000.0;
    double curr_margin = 15000.0;
};

/// 默认 happy path 的转账流水行种子（#933；一条流水 = 一次 `OnRspQryTransferSerial` 回调）。
/// 默认值构成一条可落库的入金流水（TradingDay 合法 / TradeCode=202001 / AvailabilityFlag='1'）；
/// 用例按需覆盖字段构造冲正/出金/坏日期等场景。
struct FakeTransferSerialSeed {
    int plate_serial = 1;
    std::string trade_date = "20261009";
    std::string trading_day = "20261009";
    std::string trade_time = "09:30:00";
    std::string trade_code = "202001";
    int session_id = 1;
    std::string bank_id = "0001";
    std::string bank_branch_id = "0000";
    char bank_acc_type = '1';
    std::string bank_account = "6222000011112222";
    std::string bank_serial = "BS0001";
    std::string broker_id = "9999";
    std::string broker_branch_id = "0000";
    char future_acc_type = '1';
    std::string investor_id = "acc1";
    int future_serial = 1;
    char id_card_type = '0';
    std::string identified_card_no;
    std::string currency_id = "CNY";
    double trade_amount = 1000.0;
    double cust_fee = 0.0;
    double broker_fee = 0.0;
    char availability_flag = '1';
    std::string operator_code;
    std::string bank_new_account;
    int error_id = 0;
    std::string error_msg;
};

/// 默认 happy path 的结算单分片种子（一片 = 一次 `OnRspQrySettlementInfo` 回调）。
/// 向量顺序即交付顺序（可用来构造乱序分片）；最后一片带 `bIsLast=true`。
struct FakeSettlementFragmentSeed {
    int sequence_no = 1;
    std::string content = "settlement\n";
};

/// 测试后端：假 CTP 库的柜台侧行为与记录（撤单 / 报单录入 / 合约查询 / 持仓查询 /
/// 认证 / 登录 / 结算确认 / 结算单查询 / 资金查询请求捕获）。
///
/// 两层能力（#909）：
/// 1. **默认 happy path 自动应答**：请求发送成功（返回码 0）后，按 payload 配置为登录链与
///    查询通道生成柜台侧回调，进入待泵队列；每条回调带虚拟时钟到期时刻。报单录入 / 撤单
///    受理成功不生成即时回调，回报由 `inject_rtn_order` / `inject_rtn_trade` 或
///    `inject_callback` 注入。
///    `reply_delay` 默认 1100ms（= QueryPacer 最小发送间隔），因此虚拟时钟随回调到期推进时，
///    默认链路上的下一笔查询天然满足最小发送间隔（不会被延迟到真实 TimerQueue 定时器）。
/// 2. **故障注入与显式脚本**：`push_step` 按请求种类排队覆盖（拒绝/OnRspError/超时/迟到/
///    断线/乱序，可一次或多次）；`set_flow_script` 按请求到达顺序编排整段流程；各请求的
///    `*_return_codes` FIFO 队列覆盖同步返回码（-1 网络 / -2 未登录 / -3 流控）；
///    `inject_front_connected` / `inject_front_disconnected` / `inject_callback` /
///    `inject_rtn_order` / `inject_rtn_trade` 可直接向泵队列注入任意柜台侧回调。
///
/// 响应不会自动送达会话：测试端必须经 `TestHarness` 的泵（`pump_one` / `pump_all` /
/// `pump_until`）推进，不使用真实线程与 sleep。后端本身不启线程；#911 装配/L3 用例里
/// `TdApi::run()` 工作线程经 `FakeTraderApi` 调 `Req*` 写记录/待泵队列，测试主线程同时读
/// 记录并取回调——两条线程的访问统一经 `lock()`（可重入）串行化。
class FakeCtpBackend {
public:
    // === 请求记录（按调用顺序）===
    std::vector<FakeCancelRequest> cancel_requests;
    std::vector<FakeOrderInsertRequest> order_insert_requests;
    std::vector<FakeInstrumentQueryRequest> instrument_query_requests;
    std::vector<FakePositionQueryRequest> position_query_requests;
    /// ADR 0092 Amend：持仓明细查询请求记录。
    std::vector<FakePositionDetailQueryRequest> position_detail_query_requests;
    std::vector<FakeAuthenticateRequest> authenticate_requests;
    std::vector<FakeUserLoginRequest> user_login_requests;
    std::vector<FakeSettlementConfirmRequest> settlement_confirm_requests;
    std::vector<FakeSettlementInfoQueryRequest> settlement_info_query_requests;
    std::vector<FakeTradingAccountQueryRequest> trading_account_query_requests;
    /// #933：转账流水查询请求记录。
    std::vector<FakeTransferSerialQueryRequest> transfer_serial_query_requests;
    std::vector<FakeUserPasswordUpdateRequest> user_password_update_requests;
    std::vector<FakeTradingAccountPasswordUpdateRequest> trading_account_password_update_requests;
    /// #932：入金（202001 / ReqFromBankToFutureByFuture）请求记录。
    std::vector<FakeTransferRequest> from_bank_to_future_requests;
    /// #932：出金（202002 / ReqFromFutureToBankByFuture）请求记录。
    std::vector<FakeTransferRequest> from_future_to_bank_requests;
    /// #934：银行余额查询（ReqQueryBankAccountMoneyByFuture）请求记录。
    std::vector<FakeQueryBankBalanceRequest> query_bank_balance_requests;

    // === 同步返回码配置 ===
    int cancel_return_code = 0;           ///< ReqOrderAction 返回码配置（默认 0）
    std::deque<int> cancel_return_codes;  ///< ReqOrderAction FIFO 覆盖队列（空则回落标量）
    int order_insert_return_code = 0;     ///< ReqOrderInsert 默认返回码
    /// ReqOrderInsert 返回码覆盖队列：按调用顺序逐个弹出；队列空时回落 order_insert_return_code。
    std::deque<int> order_insert_return_codes;
    int instrument_query_return_code = 0;  ///< ReqQryInstrument 返回码配置（默认 0）
    std::deque<int> instrument_query_return_codes;
    int position_query_return_code = 0;  ///< ReqQryInvestorPosition 返回码配置（默认 0）
    std::deque<int> position_query_return_codes;
    int position_detail_query_return_code = 0;  ///< ReqQryInvestorPositionDetail 默认返回码
    std::deque<int> position_detail_query_return_codes;
    int authenticate_return_code = 0;  ///< ReqAuthenticate 返回码配置（默认 0）
    std::deque<int> authenticate_return_codes;
    int login_return_code = 0;  ///< ReqUserLogin 返回码配置（默认 0）
    std::deque<int> login_return_codes;
    int settlement_confirm_return_code = 0;  ///< ReqSettlementInfoConfirm 返回码配置（默认 0）
    std::deque<int> settlement_confirm_return_codes;
    int settlement_info_query_return_code = 0;  ///< ReqQrySettlementInfo 返回码配置（默认 0）
    std::deque<int> settlement_info_query_return_codes;
    /// 单一异常注入开关（仅用于保留 OnRspError 异常边界用例）：为 true 时
    /// ReqQrySettlementInfo 记录请求后抛出 std::runtime_error。
    bool settlement_info_query_throw = false;
    int trading_account_query_return_code = 0;  ///< ReqQryTradingAccount 返回码配置（默认 0）
    std::deque<int> trading_account_query_return_codes;
    int transfer_serial_query_return_code = 0;  ///< ReqQryTransferSerial 返回码配置（默认 0）
    std::deque<int> transfer_serial_query_return_codes;
    int user_password_update_return_code = 0;  ///< ReqUserPasswordUpdate 返回码配置（默认 0）
    std::deque<int> user_password_update_return_codes;
    int trading_account_password_update_return_code =
        0;  ///< ReqTradingAccountPasswordUpdate 返回码
    std::deque<int> trading_account_password_update_return_codes;
    int from_bank_to_future_return_code = 0;  ///< ReqFromBankToFutureByFuture 返回码
    std::deque<int> from_bank_to_future_return_codes;
    int from_future_to_bank_return_code = 0;  ///< ReqFromFutureToBankByFuture 返回码
    std::deque<int> from_future_to_bank_return_codes;
    int query_bank_balance_return_code = 0;  ///< ReqQueryBankAccountMoneyByFuture 返回码
    std::deque<int> query_bank_balance_return_codes;

    // === 控制面记录 ===
    bool init_called = false;                       ///< Init() 是否被调用
    bool released = false;                          ///< Release() 是否被调用
    CThostFtdcTraderSpi* registered_spi = nullptr;  ///< RegisterSpi 记录
    std::vector<std::string> registered_fronts;     ///< RegisterFront 记录（按调用顺序）

    // === 默认 happy path 应答 payload 配置（用例可按需覆盖）===
    /// 默认应答延迟（虚拟毫秒）：取 QueryPacer 默认最小发送间隔 1100ms；`td_test_harness.h`
    /// 以 `static_assert` 钉住两者一致（改其一时编译期暴露）。
    static constexpr std::chrono::milliseconds kDefaultReplyDelay{1100};
    std::chrono::milliseconds reply_delay{kDefaultReplyDelay};  ///< 默认应答延迟（虚拟毫秒）
    std::string login_trading_day{"20261009"};  ///< 登录响应 TradingDay（"YYYYMMDD"）
    std::string login_time{"09:00:00"};         ///< 登录响应 LoginTime
    std::string login_max_order_ref{"0"};       ///< 登录响应 MaxOrderRef
    int login_front_id = 1;                     ///< 登录响应 FrontID
    int login_session_id = 1;                   ///< 登录响应 SessionID
    /// 结算确认响应 ConfirmDate；空 = 使用 `login_trading_day`。
    std::string settlement_confirm_date;
    /// 结算单响应 TradingDay；空 = 使用 `login_trading_day`。
    std::string settlement_trading_day;
    /// 合约查询响应行（默认一条 IF2506 多单；清空 = 末片无合约数据，会话按失败处理）。
    std::vector<FakeInstrumentSeed> instruments{FakeInstrumentSeed{}};
    /// 持仓查询响应行（默认一条 IF2506 多仓；清空 = 空快照成功应答）。
    std::vector<FakePositionSeed> positions{FakePositionSeed{}};
    /// 持仓明细响应行（默认空 = 无数据行成功应答；非空 = 每行一片，末片 is_last）。
    std::vector<FakePositionDetailSeed> position_details{};
    /// 资金查询响应行（默认一条余额 100000 的资金行；清空 = 无数据行成功应答）。
    std::vector<FakeTradingAccountSeed> trading_accounts{FakeTradingAccountSeed{}};
    /// 结算单响应分片（默认单片 `settlement\n`；清空 = 空正文成功应答）。
    std::vector<FakeSettlementFragmentSeed> settlement_fragments{FakeSettlementFragmentSeed{}};
    /// 转账流水响应行（#933；默认空 = 单个无数据行 + is_last=true 成功回调）。
    std::vector<FakeTransferSerialSeed> transfer_serials{};

    // === 故障注入 / 显式脚本接口 ===
    /// 为 `kind` 请求排队一步柜台行为（FIFO；队列耗尽后回落整段流程脚本/默认 happy path）。
    void push_step(FakeRequestKind kind, FakeStep step);
    /// 设置整段流程脚本：请求到达时若队首 `request` 与本次请求种类相同则消费该步，
    /// 否则本次请求回落到按种类步骤队列 / 默认 happy path（队首保留等待匹配的请求）。
    void set_flow_script(std::vector<FakeFlowStep> steps);
    /// 注入前连接回调（默认 0 延迟，虚拟时钟同刻由泵交付）。
    void inject_front_connected(std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// 注入前断线回调。
    void inject_front_disconnected(int reason = 0,
                                   std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// 显式注入一条任意柜台侧回调（脚本覆盖某条响应的内容/乱序/自定义 request_id 等）。
    void inject_callback(FakeCallback callback,
                         std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// 注入一条实时委托回报 `OnRtnOrder`（按虚拟时钟到期交付，同 `inject_callback` 语义）。
    void inject_rtn_order(CThostFtdcOrderField order,
                          std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// 注入一条实时成交回报 `OnRtnTrade`（按虚拟时钟到期交付，同 `inject_callback` 语义）。
    void inject_rtn_trade(CThostFtdcTradeField trade,
                          std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #932：注入入金响应 `OnRspFromBankToFutureByFuture`。
    void inject_rsp_from_bank_to_future(
        int request_id,
        CThostFtdcReqTransferField field,
        std::optional<CThostFtdcRspInfoField> rsp_info = std::nullopt,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #932：注入出金响应 `OnRspFromFutureToBankByFuture`。
    void inject_rsp_from_future_to_bank(
        int request_id,
        CThostFtdcReqTransferField field,
        std::optional<CThostFtdcRspInfoField> rsp_info = std::nullopt,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #932：注入入金实时通知 `OnRtnFromBankToFutureByFuture`。
    void inject_rtn_from_bank_to_future(
        CThostFtdcRspTransferField rsp_transfer,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #932：注入出金实时通知 `OnRtnFromFutureToBankByFuture`。
    void inject_rtn_from_future_to_bank(
        CThostFtdcRspTransferField rsp_transfer,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #932：注入入金错误回报 `OnErrRtnBankToFutureByFuture`。
    void inject_err_rtn_bank_to_future(
        std::optional<CThostFtdcReqTransferField> req_transfer,
        std::optional<CThostFtdcRspInfoField> rsp_info,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #932：注入出金错误回报 `OnErrRtnFutureToBankByFuture`。
    void inject_err_rtn_future_to_bank(
        std::optional<CThostFtdcReqTransferField> req_transfer,
        std::optional<CThostFtdcRspInfoField> rsp_info,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #933：注入一条转账流水查询响应 `OnRspQryTransferSerial`（多分片 / 乱序 / 错误注入）。
    void inject_rsp_qry_transfer_serial(
        int request_id,
        std::optional<CThostFtdcTransferSerialField> field,
        std::optional<CThostFtdcRspInfoField> rsp_info = std::nullopt,
        bool is_last = true,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #934：注入银行余额查询响应 `OnRspQueryBankAccountMoneyByFuture`。
    void inject_rsp_query_bank_account_money_by_future(
        int request_id,
        std::optional<CThostFtdcReqQueryAccountField> req_query_account,
        std::optional<CThostFtdcRspInfoField> rsp_info = std::nullopt,
        bool is_last = true,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #934：注入银行余额查询结果 `OnRtnQueryBankBalanceByFuture`。
    void inject_rtn_query_bank_balance_by_future(
        CThostFtdcNotifyQueryAccountField notify_query_account,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #934：注入银行余额查询错误回报 `OnErrRtnQueryBankBalanceByFuture`。
    void inject_err_rtn_query_bank_balance_by_future(
        std::optional<CThostFtdcReqQueryAccountField> req_query_account,
        std::optional<CThostFtdcRspInfoField> rsp_info,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #936：注入银行发起入金通知 `OnRtnFromBankToFutureByBank`。
    void inject_rtn_from_bank_to_future_by_bank(
        CThostFtdcRspTransferField rsp_transfer,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #936：注入银行发起出金通知 `OnRtnFromFutureToBankByBank`。
    void inject_rtn_from_future_to_bank_by_bank(
        CThostFtdcRspTransferField rsp_transfer,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #936：注入银行发起入金冲正结果 `OnRtnRepealFromBankToFutureByBank`。
    void inject_rtn_repeal_from_bank_to_future_by_bank(
        CThostFtdcRspRepealField rsp_repeal,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #936：注入银行发起出金冲正结果 `OnRtnRepealFromFutureToBankByBank`。
    void inject_rtn_repeal_from_future_to_bank_by_bank(
        CThostFtdcRspRepealField rsp_repeal,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #936：注入期货发起入金冲正结果 `OnRtnRepealFromBankToFutureByFuture`。
    void inject_rtn_repeal_from_bank_to_future_by_future(
        CThostFtdcRspRepealField rsp_repeal,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #936：注入期货发起出金冲正结果 `OnRtnRepealFromFutureToBankByFuture`。
    void inject_rtn_repeal_from_future_to_bank_by_future(
        CThostFtdcRspRepealField rsp_repeal,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #936：注入手工冲正入金结果 `OnRtnRepealFromBankToFutureByFutureManual`。
    void inject_rtn_repeal_from_bank_to_future_by_future_manual(
        CThostFtdcRspRepealField rsp_repeal,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #936：注入手工冲正出金结果 `OnRtnRepealFromFutureToBankByFutureManual`。
    void inject_rtn_repeal_from_future_to_bank_by_future_manual(
        CThostFtdcRspRepealField rsp_repeal,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #936：注入手工冲正入金错误回报 `OnErrRtnRepealBankToFutureByFutureManual`
    /// （两指针均可空）。
    void inject_err_rtn_repeal_bank_to_future_by_future_manual(
        std::optional<CThostFtdcReqRepealField> req_repeal,
        std::optional<CThostFtdcRspInfoField> rsp_info,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// #936：注入手工冲正出金错误回报 `OnErrRtnRepealFutureToBankByFutureManual`
    /// （两指针均可空）。
    void inject_err_rtn_repeal_future_to_bank_by_future_manual(
        std::optional<CThostFtdcReqRepealField> req_repeal,
        std::optional<CThostFtdcRspInfoField> rsp_info,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// ADR 0092 Amend：注入一条持仓明细查询响应 `OnRspQryInvestorPositionDetail`
    /// （多分片 / 乱序 / 错误注入）。
    void inject_rsp_qry_investor_position_detail(
        int request_id,
        std::optional<CThostFtdcInvestorPositionDetailField> field,
        std::optional<CThostFtdcRspInfoField> rsp_info = std::nullopt,
        bool is_last = true,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));

    // === 虚拟时钟与泵接口（由 TestHarness 驱动）===
    /// 注入测试虚拟时钟（返回毫秒）；未注入时恒为 0。
    void set_clock(std::function<std::int64_t()> clock_ms);
    [[nodiscard]] std::int64_t now_ms() const;
    /// 最早待交付回调的到期时刻（无待交付回调 → nullopt）。
    [[nodiscard]] std::optional<std::int64_t> next_callback_due_ms() const;
    /// 取出最早一条已到期（`due_ms <= now_ms`）的回调；无到期回调 → nullopt。
    /// 同刻到期按入队顺序交付。
    [[nodiscard]] std::optional<FakeCallback> take_next_callback(std::int64_t now_ms);
    [[nodiscard]] std::size_t pending_callback_count() const;

    /// 清空全部记录、返码配置、payload 配置、脚本与待交付回调，回到默认（保留注入的时钟）。
    void reset();

    /// 后端状态锁（#911）：装配/L3 用例里 `TdApi::run()` 工作线程经 `FakeTraderApi` 写请求
    /// 记录/控制面字段/待泵队列，测试主线程同时读取记录并取待泵回调；两条真实线程的访问
    /// 必须串行化（见 `FakeTraderApi` 各方法内的同一把锁）。测试主线程读公共字段或调用
    /// 多个相关操作时先取本锁；`FakeTraderApi` 内部也用同一把锁（可重入，私有 helper 互调）。
    [[nodiscard]] std::unique_lock<std::recursive_mutex> lock() const {
        return std::unique_lock<std::recursive_mutex>(mutex_);
    }

private:
    friend class FakeTraderApi;

    [[nodiscard]] int consume_return_code(FakeRequestKind kind);
    /// FakeTraderApi 在请求发送成功（返回码 0 且指针非空、请求已记录）后调用：
    /// 消费脚本步骤并把生成的柜台侧回调按虚拟时钟入队。
    void on_request(FakeRequestKind kind, int request_id);
    [[nodiscard]] FakeStep take_step(FakeRequestKind kind);
    void schedule_step(FakeRequestKind kind, int request_id, const FakeStep& step);
    [[nodiscard]] std::vector<FakeCallback> happy_callbacks(FakeRequestKind kind,
                                                            int request_id) const;
    [[nodiscard]] FakeCallback reject_callback(FakeRequestKind kind,
                                               int request_id,
                                               const FakeStep& step) const;
    [[nodiscard]] std::string effective_settlement_confirm_date() const;
    [[nodiscard]] std::string effective_settlement_trading_day() const;
    void push_callback(FakeCallback callback, std::int64_t due_ms);
    void reset_payload_defaults();

    std::function<std::int64_t()> clock_;
    /// 待召回的柜台侧回调：key = 虚拟到期时刻（毫秒），同 key 按入队顺序稳定交付。
    std::multimap<std::int64_t, FakeCallback> pending_callbacks_;
    std::map<FakeRequestKind, std::deque<FakeStep>> per_kind_steps_;
    std::deque<FakeFlowStep> flow_script_;
    mutable std::recursive_mutex mutex_;
};

}  // namespace dztrader::ctp::test

#endif  // DZTRADER_CTP_TESTS_FAKE_CTP_FAKE_CTP_BACKEND_H_
