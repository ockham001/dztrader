#include "td/td_spi.h"

#include <spdlog/spdlog.h>

#include <dztrader/core/encoding.h>
#include <dztrader/core/string_util.h>

#include "td/td_ctp_mapping.h"  // parse_ctp_date

namespace dztrader::ctp {

TdSpi::TdSpi(std::string account_id, const TdMpmcQueuePtr& event_queue)
    : account_id_(std::move(account_id)),
      event_queue_(event_queue) {
    if (!event_queue_) {
        throw std::runtime_error("td spi init failed | reason=event_queue_null");
    }
}

// NOLINTBEGIN: CTP 回调命名为 PascalCase, 豁免 naming 规则

// ============================================================================
// 连接
// ============================================================================

void TdSpi::OnFrontConnected() {
    SPDLOG_INFO("td front connected | account={}", account_id_);
    try {
        // 用 td 版本 Field (含 account_id), 不可与 md 的 OnFrontConnectedField 混用
        event_queue_->push(
            TdEventType::OnFrontConnected,
            new OnTdFrontConnectedField{.account_id = account_id_,
                                        .rsp_time = std::chrono::system_clock::now()});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td connected push failed | account={} error=\"{}\"", account_id_, e.what());
    }
}

void TdSpi::OnFrontDisconnected(int nReason) {
    SPDLOG_WARN("td front disconnected | account={} reason={}", account_id_, nReason);
    try {
        // 用 td 版本 Field (含 account_id), 不可与 md 的 OnFrontDisconnectedField 混用
        event_queue_->push(
            TdEventType::OnFrontDisconnected,
            new OnTdFrontDisconnectedField{.account_id = account_id_, .reason = nReason});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td disconnected push failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

void TdSpi::OnHeartBeatWarning(int nTimeLapse) {
    // 心跳警告仅日志, 不入队 (无业务影响, 主线程无需处理)
    SPDLOG_WARN("td heartbeat warning | account={} time_lapse={}", account_id_, nTimeLapse);
}

// ============================================================================
// 认证 / 登录 / 登出
// ============================================================================

void TdSpi::OnRspAuthenticate(CThostFtdcRspAuthenticateField* pRspAuthenticateField,
                              CThostFtdcRspInfoField* pRspInfo,
                              int nRequestID,
                              bool bIsLast) {
    try {
        if (pRspInfo && pRspInfo->ErrorID != 0) {
            SPDLOG_ERROR("td auth failed | account={} error_id={} error_msg=\"{}\"", account_id_,
                         pRspInfo->ErrorID, dztrader::to_utf8_from_gbk(pRspInfo->ErrorMsg));
        } else {
            SPDLOG_INFO("td auth ok | account={} request_id={}", account_id_, nRequestID);
        }
        event_queue_->push(TdEventType::OnRspAuthenticate,
                           new OnRspAuthenticateField{
                               .rsp_authenticate = pRspAuthenticateField
                                                       ? std::make_optional(*pRspAuthenticateField)
                                                       : std::nullopt,
                               .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                               .request_id = nRequestID,
                               .is_last = bIsLast,
                               .rsp_time = std::chrono::system_clock::now(),
                               .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td auth push failed | account={} error=\"{}\"", account_id_, e.what());
    }
}

void TdSpi::OnRspUserLogin(CThostFtdcRspUserLoginField* pRspUserLogin,
                           CThostFtdcRspInfoField* pRspInfo,
                           int nRequestID,
                           bool bIsLast) {
    try {
        auto now = std::chrono::system_clock::now();
        int32_t days = std::numeric_limits<int32_t>::min();
        std::optional<std::string> parse_err;
        if (pRspInfo && pRspUserLogin && pRspInfo->ErrorID == 0) {
            // 解析 TradingDay "YYYYMMDD" 为距纪元天数
            const dztrader::Date parsed = parse_ctp_date(pRspUserLogin->TradingDay);
            if (parsed == dztrader::Date::INVALID) {
                parse_err = std::format("invalid TradingDay: {}", pRspUserLogin->TradingDay);
                SPDLOG_WARN("td trading day parse failed | account={} trading_day=\"{}\"",
                            account_id_, pRspUserLogin->TradingDay);
            } else {
                days = parsed.days_since_epoch();
                SPDLOG_INFO("td login ok | account={} trading_day={} order_ref_max=\"{}\"",
                            account_id_, pRspUserLogin->TradingDay, pRspUserLogin->MaxOrderRef);
            }
        } else if (pRspInfo) {
            SPDLOG_ERROR("td login failed | account={} error_id={} error_msg=\"{}\"", account_id_,
                         pRspInfo->ErrorID, dztrader::to_utf8_from_gbk(pRspInfo->ErrorMsg));
        }
        event_queue_->push(
            TdEventType::OnTdRspUserLogin,
            new OnTdRspUserLoginField{
                .rsp_user_login = pRspUserLogin ? std::make_optional(*pRspUserLogin) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .request_id = nRequestID,
                .is_last = bIsLast,
                .days_since_epoch = days,
                .trading_day_parse_error = std::move(parse_err),
                .rsp_time = now,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td login push failed | account={} error=\"{}\"", account_id_, e.what());
    }
}

void TdSpi::OnRspUserLogout(CThostFtdcUserLogoutField* pUserLogout,
                            CThostFtdcRspInfoField* pRspInfo,
                            int nRequestID,
                            bool bIsLast) {
    (void)pUserLogout;
    (void)bIsLast;
    // 登出仅日志, 不入队 (AccountSession 无需处理, 状态由 disconnect 驱动)
    if (pRspInfo && pRspInfo->ErrorID != 0) {
        SPDLOG_ERROR("td logout failed | account={} error_id={}", account_id_, pRspInfo->ErrorID);
    } else {
        SPDLOG_INFO("td logout ok | account={} request_id={}", account_id_, nRequestID);
    }
}

void TdSpi::OnRspError(CThostFtdcRspInfoField* pRspInfo, int nRequestID, bool bIsLast) {
    // ADR 0055: 通用错误必须入队——查询流控拒绝 (「查询未就绪」) 等场景没有对应的
    // OnRspQry* 应答, 不入队会让在途查询悬挂到超时。会话侧按 nRequestID 路由。
    // 异常保护: to_utf8_from_gbk 可能抛异常, 不能传播到 CTP
    try {
        (void)bIsLast;
        if (pRspInfo) {
            // 会话侧按路由记 ERROR / WARN（带 account 与业务语境），这里只留 DEBUG 原件。
            SPDLOG_DEBUG("td rsp error | account={} error_id={} error_msg=\"{}\" request_id={}",
                         account_id_, pRspInfo->ErrorID,
                         dztrader::to_utf8_from_gbk(pRspInfo->ErrorMsg), nRequestID);
        }
        event_queue_->push(TdEventType::OnTdRspError,
                           new OnTdRspErrorField{
                               .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                               .request_id = nRequestID,
                               .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td rsp error push failed | account={} error=\"{}\"", account_id_, e.what());
    }
}

// ============================================================================
// 结算单 / 密码
// ============================================================================

void TdSpi::OnRspSettlementInfoConfirm(CThostFtdcSettlementInfoConfirmField* pSettlementInfoConfirm,
                                       CThostFtdcRspInfoField* pRspInfo,
                                       int nRequestID,
                                       bool bIsLast) {
    try {
        if (pRspInfo && pRspInfo->ErrorID != 0) {
            SPDLOG_ERROR("td settlement confirm failed | account={} error_id={}", account_id_,
                         pRspInfo->ErrorID);
        } else {
            SPDLOG_INFO("td settlement confirmed | account={}", account_id_);
        }
        event_queue_->push(
            TdEventType::OnRspSettlementInfoConfirm,
            new OnRspSettlementInfoConfirmField{
                .settlement_info_confirm = pSettlementInfoConfirm
                                               ? std::make_optional(*pSettlementInfoConfirm)
                                               : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .request_id = nRequestID,
                .is_last = bIsLast,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td settlement push failed | account={} error=\"{}\"", account_id_, e.what());
    }
}

void TdSpi::OnRspUserPasswordUpdate(CThostFtdcUserPasswordUpdateField* pUserPasswordUpdate,
                                    CThostFtdcRspInfoField* pRspInfo,
                                    int nRequestID,
                                    bool bIsLast) {
    try {
        if (pRspInfo && pRspInfo->ErrorID != 0) {
            SPDLOG_ERROR("td user password update failed | account={} error_id={}", account_id_,
                         pRspInfo->ErrorID);
        } else {
            SPDLOG_INFO("td user password updated | account={}", account_id_);
        }
        event_queue_->push(
            TdEventType::OnRspUserPasswordUpdate,
            new OnRspUserPasswordUpdateField{
                .password_update =
                    pUserPasswordUpdate ? std::make_optional(*pUserPasswordUpdate) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .request_id = nRequestID,
                .is_last = bIsLast,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td user password push failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

void TdSpi::OnRspTradingAccountPasswordUpdate(
    CThostFtdcTradingAccountPasswordUpdateField* pTradingAccountPasswordUpdate,
    CThostFtdcRspInfoField* pRspInfo,
    int nRequestID,
    bool bIsLast) {
    try {
        if (pRspInfo && pRspInfo->ErrorID != 0) {
            SPDLOG_ERROR("td trading account password update failed | account={} error_id={}",
                         account_id_, pRspInfo->ErrorID);
        } else {
            SPDLOG_INFO("td trading account password updated | account={}", account_id_);
        }
        event_queue_->push(
            TdEventType::OnRspTradingAccountPasswordUpdate,
            new OnRspTradingAccountPasswordUpdateField{
                .password_update = pTradingAccountPasswordUpdate
                                       ? std::make_optional(*pTradingAccountPasswordUpdate)
                                       : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .request_id = nRequestID,
                .is_last = bIsLast,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td trading account password push failed | account={} error=\"{}\"",
                     account_id_, e.what());
    }
}

// ============================================================================
// 查询响应
// ============================================================================

void TdSpi::OnRspQryOrder(CThostFtdcOrderField* pOrder,
                          CThostFtdcRspInfoField* pRspInfo,
                          int nRequestID,
                          bool bIsLast) {
    try {
        event_queue_->push(TdEventType::OnRspQryOrder,
                           new OnRspQryOrderField{
                               .order = pOrder ? std::make_optional(*pOrder) : std::nullopt,
                               .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                               .request_id = nRequestID,
                               .is_last = bIsLast,
                               .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td qry order push failed | account={} error=\"{}\"", account_id_, e.what());
    }
}

void TdSpi::OnRspQryInvestorPosition(CThostFtdcInvestorPositionField* pInvestorPosition,
                                     CThostFtdcRspInfoField* pRspInfo,
                                     int nRequestID,
                                     bool bIsLast) {
    try {
        event_queue_->push(
            TdEventType::OnRspQryInvestorPosition,
            new OnRspQryInvestorPositionField{
                .investor_position =
                    pInvestorPosition ? std::make_optional(*pInvestorPosition) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .request_id = nRequestID,
                .is_last = bIsLast,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td qry position push failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

void TdSpi::OnRspQryInvestorPositionDetail(
    CThostFtdcInvestorPositionDetailField* pInvestorPositionDetail,
    CThostFtdcRspInfoField* pRspInfo,
    int nRequestID,
    bool bIsLast) {
    try {
        event_queue_->push(
            TdEventType::OnRspQryInvestorPositionDetail,
            new OnRspQryInvestorPositionDetailField{
                .investor_position_detail = pInvestorPositionDetail
                                                ? std::make_optional(*pInvestorPositionDetail)
                                                : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .request_id = nRequestID,
                .is_last = bIsLast,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td qry position detail push failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

void TdSpi::OnRspQryTradingAccount(CThostFtdcTradingAccountField* pTradingAccount,
                                   CThostFtdcRspInfoField* pRspInfo,
                                   int nRequestID,
                                   bool bIsLast) {
    try {
        event_queue_->push(
            TdEventType::OnRspQryTradingAccount,
            new OnRspQryTradingAccountField{
                .trading_account =
                    pTradingAccount ? std::make_optional(*pTradingAccount) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .request_id = nRequestID,
                .is_last = bIsLast,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td qry account push failed | account={} error=\"{}\"", account_id_, e.what());
    }
}

void TdSpi::OnRspQryTransferSerial(CThostFtdcTransferSerialField* pTransferSerial,
                                   CThostFtdcRspInfoField* pRspInfo,
                                   int nRequestID,
                                   bool bIsLast) {
    try {
        event_queue_->push(
            TdEventType::OnRspQryTransferSerial,
            new OnRspQryTransferSerialField{
                .transfer_serial =
                    pTransferSerial ? std::make_optional(*pTransferSerial) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .request_id = nRequestID,
                .is_last = bIsLast,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td qry transfer serial push failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

void TdSpi::OnRspQryInstrument(CThostFtdcInstrumentField* pInstrument,
                               CThostFtdcRspInfoField* pRspInfo,
                               int nRequestID,
                               bool bIsLast) {
    try {
        event_queue_->push(
            TdEventType::OnRspQryInstrument,
            new OnRspQryInstrumentField{
                .instrument = pInstrument ? std::make_optional(*pInstrument) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .request_id = nRequestID,
                .is_last = bIsLast,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td qry instrument push failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

void TdSpi::OnRspQrySettlementInfo(CThostFtdcSettlementInfoField* pSettlementInfo,
                                   CThostFtdcRspInfoField* pRspInfo,
                                   int nRequestID,
                                   bool bIsLast) {
    try {
        event_queue_->push(
            TdEventType::OnRspQrySettlementInfo,
            new OnRspQrySettlementInfoField{
                .settlement_info =
                    pSettlementInfo ? std::make_optional(*pSettlementInfo) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .request_id = nRequestID,
                .is_last = bIsLast,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td qry settlement info push failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// ============================================================================
// 报单录入 / 操作
// ============================================================================

void TdSpi::OnRspOrderInsert(CThostFtdcInputOrderField* pInputOrder,
                             CThostFtdcRspInfoField* pRspInfo,
                             int nRequestID,
                             bool bIsLast) {
    try {
        if (pRspInfo && pRspInfo->ErrorID != 0) {
            SPDLOG_ERROR("td order insert rsp error | account={} error_id={} error_msg=\"{}\"",
                         account_id_, pRspInfo->ErrorID,
                         dztrader::to_utf8_from_gbk(pRspInfo->ErrorMsg));
        }
        event_queue_->push(
            TdEventType::OnRspOrderInsert,
            new OnRspOrderInsertField{
                .input_order = pInputOrder ? std::make_optional(*pInputOrder) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .request_id = nRequestID,
                .is_last = bIsLast,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td order insert rsp push failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

void TdSpi::OnRspOrderAction(CThostFtdcInputOrderActionField* pInputOrderAction,
                             CThostFtdcRspInfoField* pRspInfo,
                             int nRequestID,
                             bool bIsLast) {
    try {
        if (pRspInfo && pRspInfo->ErrorID != 0) {
            SPDLOG_ERROR("td order action rsp error | account={} error_id={} error_msg=\"{}\"",
                         account_id_, pRspInfo->ErrorID,
                         dztrader::to_utf8_from_gbk(pRspInfo->ErrorMsg));
        }
        event_queue_->push(
            TdEventType::OnRspOrderAction,
            new OnRspOrderActionField{
                .input_order_action =
                    pInputOrderAction ? std::make_optional(*pInputOrderAction) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .request_id = nRequestID,
                .is_last = bIsLast,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td order action rsp push failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

void TdSpi::OnErrRtnOrderInsert(CThostFtdcInputOrderField* pInputOrder,
                                CThostFtdcRspInfoField* pRspInfo) {
    try {
        if (pRspInfo) {
            SPDLOG_ERROR("td err rtn order insert | account={} error_id={} error_msg=\"{}\"",
                         account_id_, pRspInfo->ErrorID,
                         dztrader::to_utf8_from_gbk(pRspInfo->ErrorMsg));
        }
        event_queue_->push(
            TdEventType::OnErrRtnOrderInsert,
            new OnErrRtnOrderInsertField{
                .input_order = pInputOrder ? std::make_optional(*pInputOrder) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td err rtn order insert push failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

void TdSpi::OnErrRtnOrderAction(CThostFtdcOrderActionField* pOrderAction,
                                CThostFtdcRspInfoField* pRspInfo) {
    try {
        if (pRspInfo) {
            SPDLOG_ERROR("td err rtn order action | account={} error_id={} error_msg=\"{}\"",
                         account_id_, pRspInfo->ErrorID,
                         dztrader::to_utf8_from_gbk(pRspInfo->ErrorMsg));
        }
        event_queue_->push(
            TdEventType::OnErrRtnOrderAction,
            new OnErrRtnOrderActionField{
                .order_action = pOrderAction ? std::make_optional(*pOrderAction) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td err rtn order action push failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// ============================================================================
// 实时回报 (核心路径)
// ============================================================================

void TdSpi::OnRtnOrder(CThostFtdcOrderField* pOrder) {
    // CTP 文档保证 pOrder 非 null, 但防御性检查
    if (pOrder == nullptr) {
        SPDLOG_WARN("td rtn order null | account={}", account_id_);
        return;
    }
    try {
        event_queue_->push(TdEventType::OnRtnOrder,
                           new OnRtnOrderField{.order = *pOrder,
                                               .rsp_time = std::chrono::system_clock::now(),
                                               .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR(
            "td rtn order push failed | account={} error=\"{}\" instrument={} order_ref={}",
            account_id_, e.what(), pOrder->InstrumentID, pOrder->OrderRef);
    }
}

void TdSpi::OnRtnTrade(CThostFtdcTradeField* pTrade) {
    if (pTrade == nullptr) {
        SPDLOG_WARN("td rtn trade null | account={}", account_id_);
        return;
    }
    try {
        event_queue_->push(TdEventType::OnRtnTrade,
                           new OnRtnTradeField{.trade = *pTrade,
                                               .rsp_time = std::chrono::system_clock::now(),
                                               .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td rtn trade push failed | account={} error=\"{}\" instrument={} trade_id={}",
                     account_id_, e.what(), pTrade->InstrumentID, pTrade->TradeID);
    }
}

// ============================================================================
// 出入金
// ============================================================================

void TdSpi::OnRspFromBankToFutureByFuture(CThostFtdcReqTransferField* pReqTransfer,
                                          CThostFtdcRspInfoField* pRspInfo,
                                          int nRequestID,
                                          bool bIsLast) {
    try {
        if (pRspInfo && pRspInfo->ErrorID != 0) {
            SPDLOG_ERROR("td transfer rsp error | account={} error_id={}", account_id_,
                         pRspInfo->ErrorID);
        }
        event_queue_->push(
            TdEventType::OnRspFromBankToFutureByFuture,
            new OnRspFromBankToFutureByFutureField{
                .req_transfer = pReqTransfer ? std::make_optional(*pReqTransfer) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .request_id = nRequestID,
                .is_last = bIsLast,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td transfer rsp push failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

void TdSpi::OnRtnFromBankToFutureByFuture(CThostFtdcRspTransferField* pRspTransfer) {
    if (pRspTransfer == nullptr) {
        return;
    }
    try {
        event_queue_->push(TdEventType::OnRtnFromBankToFutureByFuture,
                           new OnRtnFromBankToFutureByFutureField{.rsp_transfer = *pRspTransfer,
                                                                  .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td rtn transfer push failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

void TdSpi::OnRspFromFutureToBankByFuture(CThostFtdcReqTransferField* pReqTransfer,
                                          CThostFtdcRspInfoField* pRspInfo,
                                          int nRequestID,
                                          bool bIsLast) {
    try {
        if (pRspInfo && pRspInfo->ErrorID != 0) {
            SPDLOG_ERROR("td transfer rsp error | account={} direction=future_to_bank error_id={}",
                         account_id_, pRspInfo->ErrorID);
        }
        event_queue_->push(
            TdEventType::OnRspFromFutureToBankByFuture,
            new OnRspFromFutureToBankByFutureField{
                .req_transfer = pReqTransfer ? std::make_optional(*pReqTransfer) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .request_id = nRequestID,
                .is_last = bIsLast,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR(
            "td transfer rsp push failed | account={} direction=future_to_bank error=\"{}\"",
            account_id_, e.what());
    }
}

void TdSpi::OnRtnFromFutureToBankByFuture(CThostFtdcRspTransferField* pRspTransfer) {
    if (pRspTransfer == nullptr) {
        return;
    }
    try {
        event_queue_->push(TdEventType::OnRtnFromFutureToBankByFuture,
                           new OnRtnFromFutureToBankByFutureField{.rsp_transfer = *pRspTransfer,
                                                                  .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR(
            "td rtn transfer push failed | account={} direction=future_to_bank error=\"{}\"",
            account_id_, e.what());
    }
}

void TdSpi::OnErrRtnBankToFutureByFuture(CThostFtdcReqTransferField* pReqTransfer,
                                         CThostFtdcRspInfoField* pRspInfo) {
    try {
        event_queue_->push(
            TdEventType::OnErrRtnBankToFutureByFuture,
            new OnErrRtnBankToFutureByFutureField{
                .req_transfer = pReqTransfer ? std::make_optional(*pReqTransfer) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR(
            "td err rtn transfer push failed | account={} direction=bank_to_future error=\"{}\"",
            account_id_, e.what());
    }
}

void TdSpi::OnErrRtnFutureToBankByFuture(CThostFtdcReqTransferField* pReqTransfer,
                                         CThostFtdcRspInfoField* pRspInfo) {
    try {
        event_queue_->push(
            TdEventType::OnErrRtnFutureToBankByFuture,
            new OnErrRtnFutureToBankByFutureField{
                .req_transfer = pReqTransfer ? std::make_optional(*pReqTransfer) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR(
            "td err rtn transfer push failed | account={} direction=future_to_bank error=\"{}\"",
            account_id_, e.what());
    }
}

// ============================================================================
// 银行余额查询（#934）
// ============================================================================

void TdSpi::OnRspQueryBankAccountMoneyByFuture(CThostFtdcReqQueryAccountField* pReqQueryAccount,
                                               CThostFtdcRspInfoField* pRspInfo,
                                               int nRequestID,
                                               bool bIsLast) {
    try {
        if (pRspInfo && pRspInfo->ErrorID != 0) {
            SPDLOG_ERROR("td bank balance rsp error | account={} error_id={}", account_id_,
                         pRspInfo->ErrorID);
        }
        event_queue_->push(
            TdEventType::OnRspQueryBankAccountMoneyByFuture,
            new OnRspQueryBankAccountMoneyByFutureField{
                .req_query_account =
                    pReqQueryAccount ? std::make_optional(*pReqQueryAccount) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .request_id = nRequestID,
                .is_last = bIsLast,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td bank balance rsp push failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

void TdSpi::OnRtnQueryBankBalanceByFuture(CThostFtdcNotifyQueryAccountField* pNotifyQueryAccount) {
    try {
        event_queue_->push(
            TdEventType::OnRtnQueryBankBalanceByFuture,
            new OnRtnQueryBankBalanceByFutureField{
                .notify_query_account =
                    pNotifyQueryAccount ? std::make_optional(*pNotifyQueryAccount) : std::nullopt,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td bank balance rtn push failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

void TdSpi::OnErrRtnQueryBankBalanceByFuture(CThostFtdcReqQueryAccountField* pReqQueryAccount,
                                             CThostFtdcRspInfoField* pRspInfo) {
    try {
        event_queue_->push(
            TdEventType::OnErrRtnQueryBankBalanceByFuture,
            new OnErrRtnQueryBankBalanceByFutureField{
                .req_query_account =
                    pReqQueryAccount ? std::make_optional(*pReqQueryAccount) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td bank balance err rtn push failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// ============================================================================
// 银行发起 / 冲正回调（#936）
// ============================================================================

void TdSpi::OnRtnFromBankToFutureByBank(CThostFtdcRspTransferField* pRspTransfer) {
    if (pRspTransfer == nullptr) {
        SPDLOG_WARN("td rtn from bank to future by bank null | account={}", account_id_);
        return;
    }
    try {
        event_queue_->push(TdEventType::OnRtnFromBankToFutureByBank,
                           new OnRtnFromBankToFutureByBankField{.rsp_transfer = *pRspTransfer,
                                                                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td rtn from bank to future by bank push failed | account={} error=\"{}\"",
                     account_id_, e.what());
    }
}

void TdSpi::OnRtnFromFutureToBankByBank(CThostFtdcRspTransferField* pRspTransfer) {
    if (pRspTransfer == nullptr) {
        SPDLOG_WARN("td rtn from future to bank by bank null | account={}", account_id_);
        return;
    }
    try {
        event_queue_->push(TdEventType::OnRtnFromFutureToBankByBank,
                           new OnRtnFromFutureToBankByBankField{.rsp_transfer = *pRspTransfer,
                                                                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td rtn from future to bank by bank push failed | account={} error=\"{}\"",
                     account_id_, e.what());
    }
}

void TdSpi::OnRtnRepealFromBankToFutureByBank(CThostFtdcRspRepealField* pRspRepeal) {
    if (pRspRepeal == nullptr) {
        SPDLOG_WARN("td rtn repeal from bank to future by bank null | account={}", account_id_);
        return;
    }
    try {
        event_queue_->push(TdEventType::OnRtnRepealFromBankToFutureByBank,
                           new OnRtnRepealFromBankToFutureByBankField{.rsp_repeal = *pRspRepeal,
                                                                      .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR(
            "td rtn repeal from bank to future by bank push failed | account={} error=\"{}\"",
            account_id_, e.what());
    }
}

void TdSpi::OnRtnRepealFromFutureToBankByBank(CThostFtdcRspRepealField* pRspRepeal) {
    if (pRspRepeal == nullptr) {
        SPDLOG_WARN("td rtn repeal from future to bank by bank null | account={}", account_id_);
        return;
    }
    try {
        event_queue_->push(TdEventType::OnRtnRepealFromFutureToBankByBank,
                           new OnRtnRepealFromFutureToBankByBankField{.rsp_repeal = *pRspRepeal,
                                                                      .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR(
            "td rtn repeal from future to bank by bank push failed | account={} error=\"{}\"",
            account_id_, e.what());
    }
}

void TdSpi::OnRtnRepealFromBankToFutureByFuture(CThostFtdcRspRepealField* pRspRepeal) {
    if (pRspRepeal == nullptr) {
        SPDLOG_WARN("td rtn repeal from bank to future by future null | account={}", account_id_);
        return;
    }
    try {
        event_queue_->push(TdEventType::OnRtnRepealFromBankToFutureByFuture,
                           new OnRtnRepealFromBankToFutureByFutureField{.rsp_repeal = *pRspRepeal,
                                                                        .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR(
            "td rtn repeal from bank to future by future push failed | account={} error=\"{}\"",
            account_id_, e.what());
    }
}

void TdSpi::OnRtnRepealFromFutureToBankByFuture(CThostFtdcRspRepealField* pRspRepeal) {
    if (pRspRepeal == nullptr) {
        SPDLOG_WARN("td rtn repeal from future to bank by future null | account={}", account_id_);
        return;
    }
    try {
        event_queue_->push(TdEventType::OnRtnRepealFromFutureToBankByFuture,
                           new OnRtnRepealFromFutureToBankByFutureField{.rsp_repeal = *pRspRepeal,
                                                                        .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR(
            "td rtn repeal from future to bank by future push failed | account={} error=\"{}\"",
            account_id_, e.what());
    }
}

void TdSpi::OnRtnRepealFromBankToFutureByFutureManual(CThostFtdcRspRepealField* pRspRepeal) {
    if (pRspRepeal == nullptr) {
        SPDLOG_WARN("td rtn repeal from bank to future by future manual null | account={}",
                    account_id_);
        return;
    }
    try {
        event_queue_->push(TdEventType::OnRtnRepealFromBankToFutureByFutureManual,
                           new OnRtnRepealFromBankToFutureByFutureManualField{
                               .rsp_repeal = *pRspRepeal, .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR(
            "td rtn repeal from bank to future by future manual push failed | account={} "
            "error=\"{}\"",
            account_id_, e.what());
    }
}

void TdSpi::OnRtnRepealFromFutureToBankByFutureManual(CThostFtdcRspRepealField* pRspRepeal) {
    if (pRspRepeal == nullptr) {
        SPDLOG_WARN("td rtn repeal from future to bank by future manual null | account={}",
                    account_id_);
        return;
    }
    try {
        event_queue_->push(TdEventType::OnRtnRepealFromFutureToBankByFutureManual,
                           new OnRtnRepealFromFutureToBankByFutureManualField{
                               .rsp_repeal = *pRspRepeal, .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR(
            "td rtn repeal from future to bank by future manual push failed | account={} "
            "error=\"{}\"",
            account_id_, e.what());
    }
}

void TdSpi::OnErrRtnRepealBankToFutureByFutureManual(CThostFtdcReqRepealField* pReqRepeal,
                                                     CThostFtdcRspInfoField* pRspInfo) {
    try {
        event_queue_->push(
            TdEventType::OnErrRtnRepealBankToFutureByFutureManual,
            new OnErrRtnRepealBankToFutureByFutureManualField{
                .req_repeal = pReqRepeal ? std::make_optional(*pReqRepeal) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR(
            "td err rtn repeal bank to future by future manual push failed | account={} "
            "error=\"{}\"",
            account_id_, e.what());
    }
}

void TdSpi::OnErrRtnRepealFutureToBankByFutureManual(CThostFtdcReqRepealField* pReqRepeal,
                                                     CThostFtdcRspInfoField* pRspInfo) {
    try {
        event_queue_->push(
            TdEventType::OnErrRtnRepealFutureToBankByFutureManual,
            new OnErrRtnRepealFutureToBankByFutureManualField{
                .req_repeal = pReqRepeal ? std::make_optional(*pReqRepeal) : std::nullopt,
                .rsp_info = pRspInfo ? std::make_optional(*pRspInfo) : std::nullopt,
                .account_id = account_id_});
    } catch (const std::exception& e) {
        SPDLOG_ERROR(
            "td err rtn repeal future to bank by future manual push failed | account={} "
            "error=\"{}\"",
            account_id_, e.what());
    }
}

// NOLINTEND

}  // namespace dztrader::ctp
