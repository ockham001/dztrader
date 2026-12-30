#ifndef DZTRADER_CTP_TD_EVENTS_H_
#define DZTRADER_CTP_TD_EVENTS_H_

// 交易接口 SPI 事件族: TdEventType / TdEvent / td *Field 结构 / delete_data 释放 /
// TdMpmcQueue 队列别名由本文件自洽持有.
//
// 编号: Unknown=0, 前置连接/断开=1/2, td 回调 100–141 (历史编号, 只增不改).
// 与行情源侧 MdEventType 的 1/2 值相同但枚举类型互不兼容, 释放各自归属本方事件类型.
//
// 注: OnFrontConnected/OnFrontDisconnected 在 td 进程用 td 版本 Field
// (OnTdFrontConnectedField/OnTdFrontDisconnectedField, 含 account_id).
// 多账户同进程: 每账户 1 个 SPI 线程共享同一 MPMC 事件队列 (TdMpmcQueue).
// 命名约定 (ADR 0097 Amend #1297): td 域需与行情源区分的事件成员与 Field 统一把 Td
// 标记置于 On 之后 (OnTd<Callback>[Field]), 如 OnTdFrontConnectedField / OnTdRspUserLogin /
// OnTdRspErrorField; 无 Td 标记的成员 (含值 1/2 的 OnFrontConnected/OnFrontDisconnected)
// 与行情源侧一致.

#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>

#include <boost/lockfree/queue.hpp>
#include <magic_enum/magic_enum.hpp>
#include <spdlog/spdlog.h>

#include <ThostFtdcUserApiStruct.h>

#include "common/event_queue.h"

namespace dztrader::ctp {

/// 交易接口 SPI 回调事件类型。
/// 编号: Unknown=0, 前置连接/断开=1/2, td 回调 100–141 (历史编号, 只增不改)。
enum class TdEventType : int16_t {
    Unknown = 0,
    OnFrontConnected = 1,     ///< 前置连接成功
    OnFrontDisconnected = 2,  ///< 前置连接断开
    // td 回调 (100+, 编号沿用历史值)
    OnRspAuthenticate = 100,  ///< td 认证响应
    OnTdRspUserLogin = 101,  ///< td 登录响应 (Field 含 MaxOrderRef, 与 md 的 OnRspUserLogin=4 不同)
    OnRspSettlementInfoConfirm = 102,  ///< 结算单确认响应
    OnRspQryInstrument = 103,          ///< 合约查询响应 (多次回调)
    OnRspQryTradingAccount = 104,      ///< 资金查询响应
    OnRspQryInvestorPosition = 105,    ///< 持仓查询响应
    // 106 retired (was OnRspQryInvestorPositionDetail)
    // 107/108/112 retired (ADR 0013: 合约状态与费率)
    OnRspQryOrder = 109,                      ///< 委托查询响应 (RESTART 补登用)
    OnRtnOrder = 110,                         ///< 委托回报 (实时推送)
    OnRtnTrade = 111,                         ///< 成交回报 (实时推送)
    OnRspOrderInsert = 113,                   ///< 报单录入响应
    OnRspOrderAction = 114,                   ///< 报单操作响应 (撤单)
    OnErrRtnOrderInsert = 115,                ///< 报单录入错误回报
    OnErrRtnOrderAction = 116,                ///< 报单操作错误回报
    OnRspFromBankToFutureByFuture = 117,      ///< 出入金响应 (OnRsp)
    OnRtnFromBankToFutureByFuture = 118,      ///< 出入金实时通知 (OnRtn, 权威)
    OnRspUserPasswordUpdate = 119,            ///< 修改登录密码响应
    OnRspTradingAccountPasswordUpdate = 120,  ///< 修改资金密码响应
    OnTdRspError = 121,                       ///< 通用错误响应 (td 入队版, 含 account_id; ADR 0055)
    OnRspQrySettlementInfo = 122,             ///< 结算单查询响应 (多次回调, #739)
    // 出入金两方向回调 (#932): 202001=银行→期货, 202002=期货→银行
    OnRspFromFutureToBankByFuture = 123,       ///< 出金响应 (OnRsp)
    OnRtnFromFutureToBankByFuture = 124,       ///< 出金实时通知 (OnRtn, 权威)
    OnErrRtnBankToFutureByFuture = 125,        ///< 入金错误回报 (OnErrRtn)
    OnErrRtnFutureToBankByFuture = 126,        ///< 出金错误回报 (OnErrRtn)
    OnRspQryTransferSerial = 127,              ///< 转账流水查询响应 (多次回调, #933)
    OnRspQueryBankAccountMoneyByFuture = 128,  ///< 银行余额查询响应 (OnRsp, #934)
    OnRtnQueryBankBalanceByFuture = 129,       ///< 银行余额查询结果通知 (OnRtn, #934)
    OnErrRtnQueryBankBalanceByFuture = 130,    ///< 银行余额查询错误回报 (OnErrRtn, #934)
    // 银行发起/冲正 10 回调 (#936): 只作外部资金变化事件源 (置脏刷新/重查 + 通知).
    OnRtnFromBankToFutureByBank = 131,                ///< 银行发起入金通知 (OnRtn)
    OnRtnFromFutureToBankByBank = 132,                ///< 银行发起出金通知 (OnRtn)
    OnRtnRepealFromBankToFutureByBank = 133,          ///< 银行发起入金冲正结果 (OnRtn)
    OnRtnRepealFromFutureToBankByBank = 134,          ///< 银行发起出金冲正结果 (OnRtn)
    OnRtnRepealFromBankToFutureByFuture = 135,        ///< 期货发起入金冲正结果 (OnRtn)
    OnRtnRepealFromFutureToBankByFuture = 136,        ///< 期货发起出金冲正结果 (OnRtn)
    OnRtnRepealFromBankToFutureByFutureManual = 137,  ///< 手工冲正入金结果 (OnRtn)
    OnRtnRepealFromFutureToBankByFutureManual = 138,  ///< 手工冲正出金结果 (OnRtn)
    OnErrRtnRepealBankToFutureByFutureManual = 139,   ///< 手工冲正入金错误回报 (OnErrRtn)
    OnErrRtnRepealFutureToBankByFutureManual = 140,   ///< 手工冲正出金错误回报 (OnErrRtn)
    // 持仓明细查询响应（ADR 0092 Amend）：逐笔开仓批次，用于精确维护开仓均价。
    // 106 已 retired（ADR 0008 移除旧链路），新事件号只增不改。
    OnRspQryInvestorPositionDetail = 141,  ///< 持仓明细查询响应 (多次回调)
    // #936 明确不接入的 3 个银行账户管理回调 (非资金变化事件源, 不入队):
    // OnRtnOpenAccountByBank / OnRtnCancelAccountByBank / OnRtnChangeAccountByBank
};

/// SPI 线程到主线程的事件载体。
/// data 指向对应 TdEventType 的 *Field 结构体, 由 push 端 new, pop 端 delete。
struct TdEvent {
    void* data = nullptr;
    TdEventType type = TdEventType::Unknown;

    /// 按 TdEventType 释放 data (析构清理用, 不调 handler)。
    /// Unknown 类型无法确定构造类型, 不释放 (由调用方记日志)。
    void delete_data() noexcept;
};

// ============================================================================
// 前置连接 (td 版本, 含 account_id)
// ============================================================================
//
// TdEventType::OnFrontConnected (值=1) / OnFrontDisconnected (值=2) 在 td 进程
// 用 td 版本 Field (含 account_id). 行情源侧 MdEventType 同名值对应的是另一个
// 不兼容枚举中的事件类型 (OnFrontConnectedField, 无 account_id), 释放按各自事件族处理.

/// OnFrontConnected 回调数据 (td 版本, 含 account_id 用于多账户路由)
struct OnTdFrontConnectedField {
    std::string account_id;
    std::chrono::system_clock::time_point rsp_time;
};

/// OnFrontDisconnected 回调数据 (td 版本, 含 account_id 用于多账户路由)
struct OnTdFrontDisconnectedField {
    std::string account_id;
    int reason = 0;
};

// ============================================================================
// 认证 / 登录 / 结算单
// ============================================================================

/// OnRspAuthenticate 回调数据
struct OnRspAuthenticateField {
    std::optional<CThostFtdcRspAuthenticateField> rsp_authenticate;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    std::chrono::system_clock::time_point rsp_time;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

/// OnTdRspUserLogin 回调数据 (td 专用, 含 MaxOrderRef, 与 md 的 OnRspUserLoginField 区分)
struct OnTdRspUserLoginField {
    std::optional<CThostFtdcRspUserLoginField> rsp_user_login;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    /// 当前交易日距纪元天数 (登录成功且 TradingDay 解析成功时为有效值)
    int32_t days_since_epoch = std::numeric_limits<int32_t>::min();
    /// 交易日解析错误信息 (仅 TradingDay 格式非法时填)
    std::optional<std::string> trading_day_parse_error;
    std::chrono::system_clock::time_point rsp_time;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

/// OnRspSettlementInfoConfirm 回调数据
struct OnRspSettlementInfoConfirmField {
    std::optional<CThostFtdcSettlementInfoConfirmField> settlement_info_confirm;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

// ============================================================================
// 查询响应 (多次回调, is_last 标记最后一批)
// ============================================================================

/// OnRspQryInstrument 回调数据
struct OnRspQryInstrumentField {
    std::optional<CThostFtdcInstrumentField> instrument;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

/// OnRspQryTradingAccount 回调数据
struct OnRspQryTradingAccountField {
    std::optional<CThostFtdcTradingAccountField> trading_account;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

/// OnRspQryInvestorPosition 回调数据
struct OnRspQryInvestorPositionField {
    std::optional<CThostFtdcInvestorPositionField> investor_position;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

/// OnRspQryInvestorPositionDetail 回调数据（ADR 0092 Amend）：逐笔开仓批次，
/// 登录基准查询后用于精确建桶（`Volume` 为平仓后剩余数量，0 表示当日已全平）。
struct OnRspQryInvestorPositionDetailField {
    std::optional<CThostFtdcInvestorPositionDetailField> investor_position_detail;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

/// OnRspQrySettlementInfo 回调数据 (#739)：柜台结算单原文**按 Content 分片返回**，
/// 最后一片 `is_last = true`；消费方必须拼接全部 Content（按 `SequenceNo` 稳定排序，
/// 同序号保持到达顺序）才是完整原文。
struct OnRspQrySettlementInfoField {
    std::optional<CThostFtdcSettlementInfoField> settlement_info;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

/// OnRspQryOrder 回调数据 (RESTART 补登用)
struct OnRspQryOrderField {
    std::optional<CThostFtdcOrderField> order;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

/// OnRspQryTransferSerial 回调数据（转账流水查询，#933）
struct OnRspQryTransferSerialField {
    std::optional<CThostFtdcTransferSerialField> transfer_serial;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

// ============================================================================
// 实时回报 (核心路径)
// ============================================================================

/// OnRtnOrder 回调数据 (委托回报)
struct OnRtnOrderField {
    CThostFtdcOrderField order{};  // CTP 保证非 null, 直接拷贝。必须在偏移 0 (layout 测试约束)
    std::chrono::system_clock::time_point rsp_time;  // 接收时刻, 用于延迟诊断
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏 order 偏移 0)
};

/// OnRtnTrade 回调数据 (成交回报)
struct OnRtnTradeField {
    CThostFtdcTradeField trade{};
    std::chrono::system_clock::time_point rsp_time;  // 接收时刻, 用于延迟诊断
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 与 OnRtnOrderField 一致)
};

// ============================================================================
// 报单录入 / 操作错误回报
// ============================================================================

/// OnRspOrderInsert 回调数据 (报单录入响应, 通常为错误)
struct OnRspOrderInsertField {
    std::optional<CThostFtdcInputOrderField> input_order;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

/// OnRspOrderAction 回调数据 (报单操作响应, 通常为错误)
struct OnRspOrderActionField {
    std::optional<CThostFtdcInputOrderActionField> input_order_action;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

/// OnErrRtnOrderInsert 回调数据 (报单录入错误回报)
struct OnErrRtnOrderInsertField {
    std::optional<CThostFtdcInputOrderField> input_order;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

/// OnErrRtnOrderAction 回调数据 (报单操作错误回报)
struct OnErrRtnOrderActionField {
    std::optional<CThostFtdcOrderActionField> order_action;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

// ============================================================================
// 出入金 / 密码修改
// ============================================================================

/// OnRspFromBankToFutureByFuture 回调数据 (出入金响应, CTP 用 ReqTransferField)
struct OnRspFromBankToFutureByFutureField {
    std::optional<CThostFtdcReqTransferField> req_transfer;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

/// OnRtnFromBankToFutureByFuture 回调数据 (出入金实时通知, CTP 用 RspTransferField, 银行权威)
struct OnRtnFromBankToFutureByFutureField {
    CThostFtdcRspTransferField rsp_transfer{};
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 与 OnRtnOrderField 一致)
};

/// OnRspFromFutureToBankByFuture 回调数据 (出金响应, #932)
struct OnRspFromFutureToBankByFutureField {
    std::optional<CThostFtdcReqTransferField> req_transfer;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    std::string account_id;
};

/// OnRtnFromFutureToBankByFuture 回调数据 (出金实时通知, 银行权威, #932)
struct OnRtnFromFutureToBankByFutureField {
    CThostFtdcRspTransferField rsp_transfer{};
    std::string account_id;
};

/// OnErrRtnBankToFutureByFuture 回调数据 (入金错误回报, #932)
struct OnErrRtnBankToFutureByFutureField {
    std::optional<CThostFtdcReqTransferField> req_transfer;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    std::string account_id;
};

/// OnErrRtnFutureToBankByFuture 回调数据 (出金错误回报, #932)
struct OnErrRtnFutureToBankByFutureField {
    std::optional<CThostFtdcReqTransferField> req_transfer;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    std::string account_id;
};

/// OnRspQueryBankAccountMoneyByFuture 回调数据（银行余额查询响应，#934）
struct OnRspQueryBankAccountMoneyByFutureField {
    std::optional<CThostFtdcReqQueryAccountField> req_query_account;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

/// OnRtnQueryBankBalanceByFuture 回调数据（银行余额查询结果，权威，#934）
struct OnRtnQueryBankBalanceByFutureField {
    std::optional<CThostFtdcNotifyQueryAccountField> notify_query_account;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

/// OnErrRtnQueryBankBalanceByFuture 回调数据（银行余额查询错误回报，#934）
struct OnErrRtnQueryBankBalanceByFutureField {
    std::optional<CThostFtdcReqQueryAccountField> req_query_account;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

// ============================================================================
// 银行发起 / 冲正回调 (#936, 无本地请求, 只作外部资金变化事件源)
// ============================================================================
//
// 10 个回调只触发资金刷新置脏/转账流水重查置脏/消息中心通知, 不写转账流水行、
// 不写任何 SHM 帧、不当作本端请求的 RSP/RTN。银行账户管理 3 个回调
// (OnRtnOpenAccountByBank / OnRtnCancelAccountByBank / OnRtnChangeAccountByBank)
// 明确不接入。

/// OnRtnFromBankToFutureByBank 回调数据（银行发起入金通知，#936）
struct OnRtnFromBankToFutureByBankField {
    CThostFtdcRspTransferField rsp_transfer{};
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾)
};

/// OnRtnFromFutureToBankByBank 回调数据（银行发起出金通知，#936）
struct OnRtnFromFutureToBankByBankField {
    CThostFtdcRspTransferField rsp_transfer{};
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾)
};

/// OnRtnRepealFromBankToFutureByBank 回调数据（银行发起入金冲正结果，#936）
struct OnRtnRepealFromBankToFutureByBankField {
    CThostFtdcRspRepealField rsp_repeal{};
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾)
};

/// OnRtnRepealFromFutureToBankByBank 回调数据（银行发起出金冲正结果，#936）
struct OnRtnRepealFromFutureToBankByBankField {
    CThostFtdcRspRepealField rsp_repeal{};
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾)
};

/// OnRtnRepealFromBankToFutureByFuture 回调数据（期货发起入金冲正结果，#936）
struct OnRtnRepealFromBankToFutureByFutureField {
    CThostFtdcRspRepealField rsp_repeal{};
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾)
};

/// OnRtnRepealFromFutureToBankByFuture 回调数据（期货发起出金冲正结果，#936）
struct OnRtnRepealFromFutureToBankByFutureField {
    CThostFtdcRspRepealField rsp_repeal{};
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾)
};

/// OnRtnRepealFromBankToFutureByFutureManual 回调数据（手工冲正入金结果，#936）
struct OnRtnRepealFromBankToFutureByFutureManualField {
    CThostFtdcRspRepealField rsp_repeal{};
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾)
};

/// OnRtnRepealFromFutureToBankByFutureManual 回调数据（手工冲正出金结果，#936）
struct OnRtnRepealFromFutureToBankByFutureManualField {
    CThostFtdcRspRepealField rsp_repeal{};
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾)
};

/// OnErrRtnRepealBankToFutureByFutureManual 回调数据（手工冲正入金错误回报，#936）
struct OnErrRtnRepealBankToFutureByFutureManualField {
    std::optional<CThostFtdcReqRepealField> req_repeal;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾)
};

/// OnErrRtnRepealFutureToBankByFutureManual 回调数据（手工冲正出金错误回报，#936）
struct OnErrRtnRepealFutureToBankByFutureManualField {
    std::optional<CThostFtdcReqRepealField> req_repeal;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾)
};

/// OnRspUserPasswordUpdate 回调数据 (修改登录密码响应)
struct OnRspUserPasswordUpdateField {
    std::optional<CThostFtdcUserPasswordUpdateField> password_update;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

/// OnRspError 回调数据 (通用错误响应; td 入队版, ADR 0055)
/// CTP 对查询流控拒绝等场景经 OnRspError 返回 (可能没有对应 OnRspQry* 应答),
/// 必须入队才能结束在途查询 / 进入失败路径, 否则只能等超时兜底 (#457)。
struct OnTdRspErrorField {
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入
};

/// OnRspTradingAccountPasswordUpdate 回调数据 (修改资金密码响应)
struct OnRspTradingAccountPasswordUpdateField {
    std::optional<CThostFtdcTradingAccountPasswordUpdateField> password_update;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    std::string account_id;  // 多账户路由用, TdSpi push 时填入 (放末尾, 不破坏已有 layout)
};

// ============================================================================
// td 事件 data 释放 (主线程 drain 队列时调用)
// ============================================================================

/// 释放 td 事件 data 内存 (按 TdEventType 分发到对应 *Field).
/// Unknown 或未纳入释放表的类型仅记日志, data 不释放但指针置空.
inline void TdEvent::delete_data() noexcept {
    void* const payload = data;
    data = nullptr;
    // 无 default: 新增 TdEventType 成员未补 case 时, GCC/Clang 的 -Wswitch (-Wall) 与
    // MSVC C4062 (/w44062) 在 Release (-Werror / /WX) 下编译失败 (#1296 / ADR 0097 Amend).
    switch (type) {
        case TdEventType::OnFrontConnected:
            delete static_cast<OnTdFrontConnectedField*>(payload);  // NOLINT
            return;
        case TdEventType::OnFrontDisconnected:
            delete static_cast<OnTdFrontDisconnectedField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRspAuthenticate:
            delete static_cast<OnRspAuthenticateField*>(payload);  // NOLINT
            return;
        case TdEventType::OnTdRspUserLogin:
            delete static_cast<OnTdRspUserLoginField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRspSettlementInfoConfirm:
            delete static_cast<OnRspSettlementInfoConfirmField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRspQryInstrument:
            delete static_cast<OnRspQryInstrumentField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRspQryTradingAccount:
            delete static_cast<OnRspQryTradingAccountField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRspQryInvestorPosition:
            delete static_cast<OnRspQryInvestorPositionField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRspQryInvestorPositionDetail:
            delete static_cast<OnRspQryInvestorPositionDetailField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRspQrySettlementInfo:
            delete static_cast<OnRspQrySettlementInfoField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRspQryOrder:
            delete static_cast<OnRspQryOrderField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRspQryTransferSerial:
            delete static_cast<OnRspQryTransferSerialField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRtnOrder:
            delete static_cast<OnRtnOrderField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRtnTrade:
            delete static_cast<OnRtnTradeField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRspOrderInsert:
            delete static_cast<OnRspOrderInsertField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRspOrderAction:
            delete static_cast<OnRspOrderActionField*>(payload);  // NOLINT
            return;
        case TdEventType::OnErrRtnOrderInsert:
            delete static_cast<OnErrRtnOrderInsertField*>(payload);  // NOLINT
            return;
        case TdEventType::OnErrRtnOrderAction:
            delete static_cast<OnErrRtnOrderActionField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRspFromBankToFutureByFuture:
            delete static_cast<OnRspFromBankToFutureByFutureField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRtnFromBankToFutureByFuture:
            delete static_cast<OnRtnFromBankToFutureByFutureField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRspFromFutureToBankByFuture:
            delete static_cast<OnRspFromFutureToBankByFutureField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRtnFromFutureToBankByFuture:
            delete static_cast<OnRtnFromFutureToBankByFutureField*>(payload);  // NOLINT
            return;
        case TdEventType::OnErrRtnBankToFutureByFuture:
            delete static_cast<OnErrRtnBankToFutureByFutureField*>(payload);  // NOLINT
            return;
        case TdEventType::OnErrRtnFutureToBankByFuture:
            delete static_cast<OnErrRtnFutureToBankByFutureField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRspQueryBankAccountMoneyByFuture:
            delete static_cast<OnRspQueryBankAccountMoneyByFutureField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRtnQueryBankBalanceByFuture:
            delete static_cast<OnRtnQueryBankBalanceByFutureField*>(payload);  // NOLINT
            return;
        case TdEventType::OnErrRtnQueryBankBalanceByFuture:
            delete static_cast<OnErrRtnQueryBankBalanceByFutureField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRtnFromBankToFutureByBank:
            delete static_cast<OnRtnFromBankToFutureByBankField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRtnFromFutureToBankByBank:
            delete static_cast<OnRtnFromFutureToBankByBankField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRtnRepealFromBankToFutureByBank:
            delete static_cast<OnRtnRepealFromBankToFutureByBankField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRtnRepealFromFutureToBankByBank:
            delete static_cast<OnRtnRepealFromFutureToBankByBankField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRtnRepealFromBankToFutureByFuture:
            delete static_cast<OnRtnRepealFromBankToFutureByFutureField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRtnRepealFromFutureToBankByFuture:
            delete static_cast<OnRtnRepealFromFutureToBankByFutureField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRtnRepealFromBankToFutureByFutureManual:
            delete static_cast<OnRtnRepealFromBankToFutureByFutureManualField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRtnRepealFromFutureToBankByFutureManual:
            delete static_cast<OnRtnRepealFromFutureToBankByFutureManualField*>(payload);  // NOLINT
            return;
        case TdEventType::OnErrRtnRepealBankToFutureByFutureManual:
            delete static_cast<OnErrRtnRepealBankToFutureByFutureManualField*>(payload);  // NOLINT
            return;
        case TdEventType::OnErrRtnRepealFutureToBankByFutureManual:
            delete static_cast<OnErrRtnRepealFutureToBankByFutureManualField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRspUserPasswordUpdate:
            delete static_cast<OnRspUserPasswordUpdateField*>(payload);  // NOLINT
            return;
        case TdEventType::OnRspTradingAccountPasswordUpdate:
            delete static_cast<OnRspTradingAccountPasswordUpdateField*>(payload);  // NOLINT
            return;
        case TdEventType::OnTdRspError:
            delete static_cast<OnTdRspErrorField*>(payload);  // NOLINT
            return;
        case TdEventType::Unknown:
            break;
    }
    // Unknown 或非法枚举数值: 不释放 payload, 仅在非空时记日志 (与改动前 default 分支一致).
    if (payload != nullptr) {
        SPDLOG_ERROR("td event delete_data unhandled type | type={} data={}",
                     magic_enum::enum_name(type), payload);
    }
}

/// MPMC 事件队列: 多生产者 (多账户 SPI 线程) + 单消费者 (主线程).
/// td 模块用此队列, 因多账户同进程, 每账户 1 个 SPI 线程共享队列.
using TdMpmcQueue = EventQueue<TdEvent, boost::lockfree::queue<TdEvent>>;

using TdMpmcQueuePtr = std::shared_ptr<TdMpmcQueue>;

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_EVENTS_H_
