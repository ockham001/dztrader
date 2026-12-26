#include "fake_ctp_backend.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace dztrader::ctp::test {
namespace {

/// 有界拷贝 CTP 固定宽度字符串字段（不依赖 MSVC 的 secure-CRT 弃用告警）。
template <std::size_t N>
void copy_text(char (&dst)[N], const std::string& src) noexcept {
    if constexpr (N > 0) {
        const std::size_t count = src.size() < (N - 1) ? src.size() : (N - 1);
        std::memcpy(dst, src.data(), count);
        dst[count] = '\0';
    }
}

template <std::size_t N>
void copy_text(char (&dst)[N], const char* src) noexcept {
    if constexpr (N > 0) {
        if (src == nullptr) {
            dst[0] = '\0';
            return;
        }
        const std::size_t count = std::strlen(src) < (N - 1) ? std::strlen(src) : (N - 1);
        std::memcpy(dst, src, count);
        dst[count] = '\0';
    }
}

CThostFtdcRspInfoField ok_info() {
    CThostFtdcRspInfoField info{};
    info.ErrorID = 0;
    return info;
}

CThostFtdcRspInfoField error_info(int error_id, const std::string& message) {
    CThostFtdcRspInfoField info{};
    info.ErrorID = error_id;
    copy_text(info.ErrorMsg, message.empty() ? std::string("counter rejected") : message);
    return info;
}

/// 把撤单请求字段转换为 `OnErrRtnOrderAction` 回显的 `CThostFtdcOrderActionField`：
/// 拷贝两类结构共有的定位/请求字段（不含仅请求侧或仅回报侧的时间/本地编号字段）。
CThostFtdcOrderActionField to_order_action_field(const CThostFtdcInputOrderActionField& input) {
    CThostFtdcOrderActionField action{};
    copy_text(action.BrokerID, input.BrokerID);
    copy_text(action.InvestorID, input.InvestorID);
    action.OrderActionRef = input.OrderActionRef;
    copy_text(action.OrderRef, input.OrderRef);
    action.RequestID = input.RequestID;
    action.FrontID = input.FrontID;
    action.SessionID = input.SessionID;
    copy_text(action.ExchangeID, input.ExchangeID);
    copy_text(action.OrderSysID, input.OrderSysID);
    action.ActionFlag = input.ActionFlag;
    action.LimitPrice = input.LimitPrice;
    action.VolumeChange = input.VolumeChange;
    copy_text(action.UserID, input.UserID);
    copy_text(action.InvestUnitID, input.InvestUnitID);
    copy_text(action.MacAddress, input.MacAddress);
    copy_text(action.InstrumentID, input.InstrumentID);
    copy_text(action.IPAddress, input.IPAddress);
    copy_text(action.OrderMemo, input.OrderMemo);
    action.SessionReqSeq = input.SessionReqSeq;
    return action;
}

}  // namespace

FakeStep FakeStep::reject(int error_id, std::string error_msg) {
    FakeStep step;
    step.kind = Kind::kReject;
    step.error_id = error_id;
    step.error_msg = std::move(error_msg);
    return step;
}

FakeStep FakeStep::err_rtn(int error_id, std::string error_msg) {
    FakeStep step;
    step.kind = Kind::kErrRtn;
    step.error_id = error_id;
    step.error_msg = std::move(error_msg);
    return step;
}

FakeStep FakeStep::rsp_error(int error_id, std::string error_msg) {
    FakeStep step;
    step.kind = Kind::kRspError;
    step.error_id = error_id;
    step.error_msg = std::move(error_msg);
    return step;
}

FakeStep FakeStep::timeout() {
    FakeStep step;
    step.kind = Kind::kTimeout;
    return step;
}

FakeStep FakeStep::disconnect(int reason) {
    FakeStep step;
    step.kind = Kind::kDisconnect;
    step.disconnect_reason = reason;
    return step;
}

FakeStep FakeStep::with_delay(std::chrono::milliseconds by) const {
    FakeStep step = *this;
    step.delay = by;
    return step;
}

FakeStep FakeStep::reversed() const {
    FakeStep step = *this;
    step.reverse_callbacks = true;
    return step;
}

void FakeCtpBackend::push_step(FakeRequestKind kind, FakeStep step) {
    auto guard = lock();
    per_kind_steps_[kind].push_back(std::move(step));
}

void FakeCtpBackend::set_flow_script(std::vector<FakeFlowStep> steps) {
    auto guard = lock();
    flow_script_.assign(std::make_move_iterator(steps.begin()),
                        std::make_move_iterator(steps.end()));
}

void FakeCtpBackend::inject_front_connected(std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kFrontConnected;
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_front_disconnected(int reason, std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kFrontDisconnected;
    callback.disconnect_reason = reason;
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_callback(FakeCallback callback, std::chrono::milliseconds delay) {
    auto guard = lock();
    push_callback(std::move(callback), now_ms() + delay.count());
}

void FakeCtpBackend::inject_rtn_order(CThostFtdcOrderField order, std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kRtnOrder;
    callback.rtn_order = order;
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_rtn_trade(CThostFtdcTradeField trade, std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kRtnTrade;
    callback.rtn_trade = trade;
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_rsp_from_bank_to_future(int request_id,
                                                    CThostFtdcReqTransferField field,
                                                    std::optional<CThostFtdcRspInfoField> rsp_info,
                                                    std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kRspFromBankToFuture;
    callback.request_id = request_id;
    callback.is_last = true;
    callback.req_transfer = field;
    callback.rsp_info = std::move(rsp_info);
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_rsp_from_future_to_bank(int request_id,
                                                    CThostFtdcReqTransferField field,
                                                    std::optional<CThostFtdcRspInfoField> rsp_info,
                                                    std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kRspFromFutureToBank;
    callback.request_id = request_id;
    callback.is_last = true;
    callback.req_transfer = field;
    callback.rsp_info = std::move(rsp_info);
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_rtn_from_bank_to_future(CThostFtdcRspTransferField rsp_transfer,
                                                    std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kRtnFromBankToFuture;
    callback.rsp_transfer = rsp_transfer;
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_rtn_from_future_to_bank(CThostFtdcRspTransferField rsp_transfer,
                                                    std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kRtnFromFutureToBank;
    callback.rsp_transfer = rsp_transfer;
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_err_rtn_bank_to_future(
    std::optional<CThostFtdcReqTransferField> req_transfer,
    std::optional<CThostFtdcRspInfoField> rsp_info,
    std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kErrRtnBankToFuture;
    callback.req_transfer = std::move(req_transfer);
    callback.rsp_info = std::move(rsp_info);
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_err_rtn_future_to_bank(
    std::optional<CThostFtdcReqTransferField> req_transfer,
    std::optional<CThostFtdcRspInfoField> rsp_info,
    std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kErrRtnFutureToBank;
    callback.req_transfer = std::move(req_transfer);
    callback.rsp_info = std::move(rsp_info);
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_rsp_qry_transfer_serial(
    int request_id,
    std::optional<CThostFtdcTransferSerialField> field,
    std::optional<CThostFtdcRspInfoField> rsp_info,
    bool is_last,
    std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kRspQryTransferSerial;
    callback.request_id = request_id;
    callback.is_last = is_last;
    callback.transfer_serial = std::move(field);
    callback.rsp_info = std::move(rsp_info);
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_rsp_qry_investor_position_detail(
    int request_id,
    std::optional<CThostFtdcInvestorPositionDetailField> field,
    std::optional<CThostFtdcRspInfoField> rsp_info,
    bool is_last,
    std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kRspQryInvestorPositionDetail;
    callback.request_id = request_id;
    callback.is_last = is_last;
    callback.investor_position_detail = std::move(field);
    callback.rsp_info = std::move(rsp_info);
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_rsp_query_bank_account_money_by_future(
    int request_id,
    std::optional<CThostFtdcReqQueryAccountField> req_query_account,
    std::optional<CThostFtdcRspInfoField> rsp_info,
    bool is_last,
    std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kRspQueryBankAccountMoneyByFuture;
    callback.request_id = request_id;
    callback.is_last = is_last;
    callback.req_query_account = std::move(req_query_account);
    callback.rsp_info = std::move(rsp_info);
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_rtn_query_bank_balance_by_future(
    CThostFtdcNotifyQueryAccountField notify_query_account, std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kRtnQueryBankBalanceByFuture;
    callback.notify_query_account = notify_query_account;
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_err_rtn_query_bank_balance_by_future(
    std::optional<CThostFtdcReqQueryAccountField> req_query_account,
    std::optional<CThostFtdcRspInfoField> rsp_info,
    std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kErrRtnQueryBankBalanceByFuture;
    callback.req_query_account = std::move(req_query_account);
    callback.rsp_info = std::move(rsp_info);
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_rtn_from_bank_to_future_by_bank(CThostFtdcRspTransferField rsp_transfer,
                                                            std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kRtnFromBankToFutureByBank;
    callback.rsp_transfer = rsp_transfer;
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_rtn_from_future_to_bank_by_bank(CThostFtdcRspTransferField rsp_transfer,
                                                            std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kRtnFromFutureToBankByBank;
    callback.rsp_transfer = rsp_transfer;
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_rtn_repeal_from_bank_to_future_by_bank(
    CThostFtdcRspRepealField rsp_repeal, std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kRtnRepealFromBankToFutureByBank;
    callback.rsp_repeal = rsp_repeal;
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_rtn_repeal_from_future_to_bank_by_bank(
    CThostFtdcRspRepealField rsp_repeal, std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kRtnRepealFromFutureToBankByBank;
    callback.rsp_repeal = rsp_repeal;
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_rtn_repeal_from_bank_to_future_by_future(
    CThostFtdcRspRepealField rsp_repeal, std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kRtnRepealFromBankToFutureByFuture;
    callback.rsp_repeal = rsp_repeal;
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_rtn_repeal_from_future_to_bank_by_future(
    CThostFtdcRspRepealField rsp_repeal, std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kRtnRepealFromFutureToBankByFuture;
    callback.rsp_repeal = rsp_repeal;
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_rtn_repeal_from_bank_to_future_by_future_manual(
    CThostFtdcRspRepealField rsp_repeal, std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kRtnRepealFromBankToFutureByFutureManual;
    callback.rsp_repeal = rsp_repeal;
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_rtn_repeal_from_future_to_bank_by_future_manual(
    CThostFtdcRspRepealField rsp_repeal, std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kRtnRepealFromFutureToBankByFutureManual;
    callback.rsp_repeal = rsp_repeal;
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_err_rtn_repeal_bank_to_future_by_future_manual(
    std::optional<CThostFtdcReqRepealField> req_repeal,
    std::optional<CThostFtdcRspInfoField> rsp_info,
    std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kErrRtnRepealBankToFutureByFutureManual;
    callback.req_repeal = std::move(req_repeal);
    callback.rsp_info = std::move(rsp_info);
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::inject_err_rtn_repeal_future_to_bank_by_future_manual(
    std::optional<CThostFtdcReqRepealField> req_repeal,
    std::optional<CThostFtdcRspInfoField> rsp_info,
    std::chrono::milliseconds delay) {
    FakeCallback callback;
    callback.kind = FakeCallbackKind::kErrRtnRepealFutureToBankByFutureManual;
    callback.req_repeal = std::move(req_repeal);
    callback.rsp_info = std::move(rsp_info);
    inject_callback(std::move(callback), delay);
}

void FakeCtpBackend::set_clock(std::function<std::int64_t()> clock_ms) {
    auto guard = lock();
    clock_ = std::move(clock_ms);
}

std::int64_t FakeCtpBackend::now_ms() const {
    auto guard = lock();
    return clock_ ? clock_() : 0;
}

std::optional<std::int64_t> FakeCtpBackend::next_callback_due_ms() const {
    auto guard = lock();
    if (pending_callbacks_.empty()) {
        return std::nullopt;
    }
    return pending_callbacks_.begin()->first;
}

std::optional<FakeCallback> FakeCtpBackend::take_next_callback(std::int64_t now_ms) {
    auto guard = lock();
    if (pending_callbacks_.empty() || pending_callbacks_.begin()->first > now_ms) {
        return std::nullopt;
    }
    auto it = pending_callbacks_.begin();
    FakeCallback callback = std::move(it->second);
    pending_callbacks_.erase(it);
    return callback;
}

std::size_t FakeCtpBackend::pending_callback_count() const {
    auto guard = lock();
    return pending_callbacks_.size();
}

int FakeCtpBackend::consume_return_code(FakeRequestKind kind) {
    auto guard = lock();
    std::deque<int>* queue = nullptr;
    int* scalar = nullptr;
    switch (kind) {
        case FakeRequestKind::kAuthenticate:
            queue = &authenticate_return_codes;
            scalar = &authenticate_return_code;
            break;
        case FakeRequestKind::kUserLogin:
            queue = &login_return_codes;
            scalar = &login_return_code;
            break;
        case FakeRequestKind::kSettlementConfirm:
            queue = &settlement_confirm_return_codes;
            scalar = &settlement_confirm_return_code;
            break;
        case FakeRequestKind::kQryInstrument:
            queue = &instrument_query_return_codes;
            scalar = &instrument_query_return_code;
            break;
        case FakeRequestKind::kQryInvestorPosition:
            queue = &position_query_return_codes;
            scalar = &position_query_return_code;
            break;
        case FakeRequestKind::kQryInvestorPositionDetail:
            queue = &position_detail_query_return_codes;
            scalar = &position_detail_query_return_code;
            break;
        case FakeRequestKind::kQryTradingAccount:
            queue = &trading_account_query_return_codes;
            scalar = &trading_account_query_return_code;
            break;
        case FakeRequestKind::kQrySettlementInfo:
            queue = &settlement_info_query_return_codes;
            scalar = &settlement_info_query_return_code;
            break;
        case FakeRequestKind::kOrderInsert:
            queue = &order_insert_return_codes;
            scalar = &order_insert_return_code;
            break;
        case FakeRequestKind::kOrderAction:
            queue = &cancel_return_codes;
            scalar = &cancel_return_code;
            break;
        case FakeRequestKind::kUserPasswordUpdate:
            queue = &user_password_update_return_codes;
            scalar = &user_password_update_return_code;
            break;
        case FakeRequestKind::kTradingAccountPasswordUpdate:
            queue = &trading_account_password_update_return_codes;
            scalar = &trading_account_password_update_return_code;
            break;
        case FakeRequestKind::kFromBankToFuture:
            queue = &from_bank_to_future_return_codes;
            scalar = &from_bank_to_future_return_code;
            break;
        case FakeRequestKind::kFromFutureToBank:
            queue = &from_future_to_bank_return_codes;
            scalar = &from_future_to_bank_return_code;
            break;
        case FakeRequestKind::kQryTransferSerial:
            queue = &transfer_serial_query_return_codes;
            scalar = &transfer_serial_query_return_code;
            break;
        case FakeRequestKind::kQueryBankBalance:
            queue = &query_bank_balance_return_codes;
            scalar = &query_bank_balance_return_code;
            break;
    }
    if (queue != nullptr && !queue->empty()) {
        const int code = queue->front();
        queue->pop_front();
        return code;
    }
    return scalar != nullptr ? *scalar : 0;
}

FakeStep FakeCtpBackend::take_step(FakeRequestKind kind) {
    auto guard = lock();
    auto it = per_kind_steps_.find(kind);
    if (it != per_kind_steps_.end() && !it->second.empty()) {
        FakeStep step = std::move(it->second.front());
        it->second.pop_front();
        return step;
    }
    if (!flow_script_.empty() && flow_script_.front().request == kind) {
        FakeStep step = std::move(flow_script_.front().step);
        flow_script_.pop_front();
        return step;
    }
    return FakeStep::happy();
}

void FakeCtpBackend::on_request(FakeRequestKind kind, int request_id) {
    auto guard = lock();
    const FakeStep step = take_step(kind);
    schedule_step(kind, request_id, step);
}

void FakeCtpBackend::schedule_step(FakeRequestKind kind, int request_id, const FakeStep& step) {
    auto guard = lock();
    const std::int64_t due = now_ms() + step.delay.value_or(reply_delay).count();
    switch (step.kind) {
        case FakeStep::Kind::kHappy: {
            auto callbacks = happy_callbacks(kind, request_id);
            if (step.reverse_callbacks) {
                std::reverse(callbacks.begin(), callbacks.end());
            }
            for (auto& callback : callbacks) {
                push_callback(std::move(callback), due);
            }
            return;
        }
        case FakeStep::Kind::kReject:
            push_callback(reject_callback(kind, request_id, step), due);
            return;
        case FakeStep::Kind::kErrRtn: {
            FakeCallback callback;
            callback.rsp_info = error_info(step.error_id, step.error_msg);
            switch (kind) {
                case FakeRequestKind::kOrderInsert:
                    callback.kind = FakeCallbackKind::kErrRtnOrderInsert;
                    callback.input_order = order_insert_requests.empty()
                                               ? CThostFtdcInputOrderField{}
                                               : order_insert_requests.back().field;
                    break;
                case FakeRequestKind::kOrderAction:
                    callback.kind = FakeCallbackKind::kErrRtnOrderAction;
                    callback.order_action =
                        cancel_requests.empty()
                            ? CThostFtdcOrderActionField{}
                            : to_order_action_field(cancel_requests.back().field);
                    break;
                case FakeRequestKind::kFromBankToFuture:
                    callback.kind = FakeCallbackKind::kErrRtnBankToFuture;
                    callback.req_transfer = from_bank_to_future_requests.empty()
                                                ? CThostFtdcReqTransferField{}
                                                : from_bank_to_future_requests.back().field;
                    break;
                case FakeRequestKind::kFromFutureToBank:
                    callback.kind = FakeCallbackKind::kErrRtnFutureToBank;
                    callback.req_transfer = from_future_to_bank_requests.empty()
                                                ? CThostFtdcReqTransferField{}
                                                : from_future_to_bank_requests.back().field;
                    break;
                case FakeRequestKind::kQueryBankBalance:
                    callback.kind = FakeCallbackKind::kErrRtnQueryBankBalanceByFuture;
                    callback.req_query_account = query_bank_balance_requests.empty()
                                                     ? CThostFtdcReqQueryAccountField{}
                                                     : query_bank_balance_requests.back().field;
                    break;
                case FakeRequestKind::kAuthenticate:
                case FakeRequestKind::kUserLogin:
                case FakeRequestKind::kSettlementConfirm:
                case FakeRequestKind::kQryInstrument:
                case FakeRequestKind::kQryInvestorPosition:
                case FakeRequestKind::kQryInvestorPositionDetail:
                case FakeRequestKind::kQryTradingAccount:
                case FakeRequestKind::kQryTransferSerial:
                case FakeRequestKind::kQrySettlementInfo:
                case FakeRequestKind::kUserPasswordUpdate:
                case FakeRequestKind::kTradingAccountPasswordUpdate:
                    // 防御性回落：kErrRtn 只对报单录入/撤单/出入金有异步错误回报语义，其它类
                    // 按 kReject 路径处理。
                    push_callback(reject_callback(kind, request_id, step), due);
                    return;
            }
            push_callback(std::move(callback), due);
            return;
        }
        case FakeStep::Kind::kRspError: {
            FakeCallback callback;
            callback.kind = FakeCallbackKind::kRspError;
            callback.request_id = request_id;
            callback.rsp_info = error_info(step.error_id, step.error_msg);
            push_callback(std::move(callback), due);
            return;
        }
        case FakeStep::Kind::kTimeout:
            return;
        case FakeStep::Kind::kDisconnect: {
            FakeCallback callback;
            callback.kind = FakeCallbackKind::kFrontDisconnected;
            callback.disconnect_reason = step.disconnect_reason;
            push_callback(std::move(callback), due);
            return;
        }
    }
}

std::vector<FakeCallback> FakeCtpBackend::happy_callbacks(FakeRequestKind kind,
                                                          int request_id) const {
    auto guard = lock();
    std::vector<FakeCallback> callbacks;
    switch (kind) {
        case FakeRequestKind::kAuthenticate: {
            FakeCallback callback;
            callback.kind = FakeCallbackKind::kRspAuthenticate;
            callback.request_id = request_id;
            callback.rsp_info = ok_info();
            callback.rsp_authenticate = CThostFtdcRspAuthenticateField{};
            if (!authenticate_requests.empty()) {
                copy_text(callback.rsp_authenticate->BrokerID,
                          authenticate_requests.back().field.BrokerID);
                copy_text(callback.rsp_authenticate->UserID,
                          authenticate_requests.back().field.UserID);
                copy_text(callback.rsp_authenticate->AppID,
                          authenticate_requests.back().field.AppID);
                callback.rsp_authenticate->AppType = 1;
            }
            callbacks.push_back(std::move(callback));
            return callbacks;
        }
        case FakeRequestKind::kUserLogin: {
            FakeCallback callback;
            callback.kind = FakeCallbackKind::kRspUserLogin;
            callback.request_id = request_id;
            callback.rsp_info = ok_info();
            CThostFtdcRspUserLoginField login{};
            copy_text(login.TradingDay, login_trading_day);
            copy_text(login.LoginTime, login_time);
            copy_text(login.MaxOrderRef, login_max_order_ref);
            login.FrontID = login_front_id;
            login.SessionID = login_session_id;
            if (!user_login_requests.empty()) {
                copy_text(login.BrokerID, user_login_requests.back().field.BrokerID);
                copy_text(login.UserID, user_login_requests.back().field.UserID);
            }
            callback.rsp_user_login = login;
            callbacks.push_back(std::move(callback));
            return callbacks;
        }
        case FakeRequestKind::kSettlementConfirm: {
            FakeCallback callback;
            callback.kind = FakeCallbackKind::kRspSettlementInfoConfirm;
            callback.request_id = request_id;
            callback.rsp_info = ok_info();
            CThostFtdcSettlementInfoConfirmField confirm{};
            copy_text(confirm.ConfirmDate, effective_settlement_confirm_date());
            copy_text(confirm.ConfirmTime, login_time);
            if (!settlement_confirm_requests.empty()) {
                copy_text(confirm.BrokerID, settlement_confirm_requests.back().field.BrokerID);
                copy_text(confirm.InvestorID, settlement_confirm_requests.back().field.InvestorID);
            }
            callback.settlement_confirm = confirm;
            callbacks.push_back(std::move(callback));
            return callbacks;
        }
        case FakeRequestKind::kQryInstrument: {
            if (instruments.empty()) {
                FakeCallback callback;
                callback.kind = FakeCallbackKind::kRspQryInstrument;
                callback.request_id = request_id;
                callback.is_last = true;
                callback.rsp_info = ok_info();
                callbacks.push_back(std::move(callback));
                return callbacks;
            }
            for (std::size_t i = 0; i < instruments.size(); ++i) {
                const FakeInstrumentSeed& seed = instruments[i];
                CThostFtdcInstrumentField field{};
                const std::string& product_id =
                    seed.product_id.empty() ? seed.instrument_id : seed.product_id;
                const std::string& name =
                    seed.instrument_name.empty() ? seed.instrument_id : seed.instrument_name;
                copy_text(field.InstrumentID, seed.instrument_id);
                copy_text(field.ExchangeID, seed.exchange_id);
                copy_text(field.ProductID, product_id);
                copy_text(field.InstrumentName, name);
                field.ProductClass = seed.product_class;
                field.PriceTick = seed.price_tick;
                field.VolumeMultiple = seed.volume_multiple;
                field.MinLimitOrderVolume = seed.min_limit_order_volume;
                field.MaxLimitOrderVolume = seed.max_limit_order_volume;
                field.MinMarketOrderVolume = seed.min_market_order_volume;
                field.MaxMarketOrderVolume = seed.max_market_order_volume;
                field.IsTrading = seed.is_trading;
                field.PositionDateType = seed.position_date_type;
                FakeCallback callback;
                callback.kind = FakeCallbackKind::kRspQryInstrument;
                callback.request_id = request_id;
                callback.is_last = (i + 1 == instruments.size());
                callback.rsp_info = ok_info();
                callback.instrument = field;
                callbacks.push_back(std::move(callback));
            }
            return callbacks;
        }
        case FakeRequestKind::kQryInvestorPosition: {
            if (positions.empty()) {
                FakeCallback callback;
                callback.kind = FakeCallbackKind::kRspQryInvestorPosition;
                callback.request_id = request_id;
                callback.is_last = true;
                callback.rsp_info = ok_info();
                callbacks.push_back(std::move(callback));
                return callbacks;
            }
            for (std::size_t i = 0; i < positions.size(); ++i) {
                const FakePositionSeed& seed = positions[i];
                CThostFtdcInvestorPositionField field{};
                copy_text(field.InstrumentID, seed.instrument_id);
                copy_text(field.ExchangeID, seed.exchange_id);
                copy_text(field.InvestorID, seed.investor_id);
                field.PosiDirection = seed.posi_direction;
                field.Position = seed.position;
                field.TodayPosition = seed.today_position;
                field.YdPosition = seed.yd_position;
                field.PositionCost = seed.position_cost;
                field.OpenCost = seed.open_cost;
                field.PreSettlementPrice = seed.pre_settlement_price;
                field.LongFrozen = seed.long_frozen;
                field.ShortFrozen = seed.short_frozen;
                FakeCallback callback;
                callback.kind = FakeCallbackKind::kRspQryInvestorPosition;
                callback.request_id = request_id;
                callback.is_last = (i + 1 == positions.size());
                callback.rsp_info = ok_info();
                callback.investor_position = field;
                callbacks.push_back(std::move(callback));
            }
            return callbacks;
        }
        case FakeRequestKind::kQryInvestorPositionDetail: {
            // ADR 0092 Amend：空明细种子 = 单个无数据行 + is_last=true 成功回调；
            // 非空 = 每行一片，末片 is_last=true。
            if (position_details.empty()) {
                FakeCallback callback;
                callback.kind = FakeCallbackKind::kRspQryInvestorPositionDetail;
                callback.request_id = request_id;
                callback.is_last = true;
                callback.rsp_info = ok_info();
                callbacks.push_back(std::move(callback));
                return callbacks;
            }
            for (std::size_t i = 0; i < position_details.size(); ++i) {
                const FakePositionDetailSeed& seed = position_details[i];
                CThostFtdcInvestorPositionDetailField field{};
                copy_text(field.InstrumentID, seed.instrument_id);
                copy_text(field.ExchangeID, seed.exchange_id);
                field.Direction = seed.direction;
                copy_text(field.OpenDate, seed.open_date);
                copy_text(field.TradeID, seed.trade_id);
                copy_text(field.TradingDay,
                          seed.trading_day.empty() ? login_trading_day : seed.trading_day);
                field.Volume = seed.volume;
                field.OpenPrice = seed.open_price;
                field.HedgeFlag = seed.hedge_flag;
                field.TradeType = seed.trade_type;
                FakeCallback callback;
                callback.kind = FakeCallbackKind::kRspQryInvestorPositionDetail;
                callback.request_id = request_id;
                callback.is_last = (i + 1 == position_details.size());
                callback.rsp_info = ok_info();
                callback.investor_position_detail = field;
                callbacks.push_back(std::move(callback));
            }
            return callbacks;
        }
        case FakeRequestKind::kQryTradingAccount: {
            if (trading_accounts.empty()) {
                FakeCallback callback;
                callback.kind = FakeCallbackKind::kRspQryTradingAccount;
                callback.request_id = request_id;
                callback.is_last = true;
                callback.rsp_info = ok_info();
                callbacks.push_back(std::move(callback));
                return callbacks;
            }
            for (std::size_t i = 0; i < trading_accounts.size(); ++i) {
                const FakeTradingAccountSeed& seed = trading_accounts[i];
                CThostFtdcTradingAccountField field{};
                copy_text(field.AccountID, seed.account_id);
                field.Balance = seed.balance;
                field.Available = seed.available;
                field.CurrMargin = seed.curr_margin;
                FakeCallback callback;
                callback.kind = FakeCallbackKind::kRspQryTradingAccount;
                callback.request_id = request_id;
                callback.is_last = (i + 1 == trading_accounts.size());
                callback.rsp_info = ok_info();
                callback.trading_account = field;
                callbacks.push_back(std::move(callback));
            }
            return callbacks;
        }
        case FakeRequestKind::kQrySettlementInfo: {
            if (settlement_fragments.empty()) {
                FakeCallback callback;
                callback.kind = FakeCallbackKind::kRspQrySettlementInfo;
                callback.request_id = request_id;
                callback.is_last = true;
                callback.rsp_info = ok_info();
                callbacks.push_back(std::move(callback));
                return callbacks;
            }
            const std::string trading_day = effective_settlement_trading_day();
            for (std::size_t i = 0; i < settlement_fragments.size(); ++i) {
                const FakeSettlementFragmentSeed& seed = settlement_fragments[i];
                CThostFtdcSettlementInfoField field{};
                copy_text(field.TradingDay, trading_day);
                copy_text(field.Content, seed.content);
                field.SettlementID = 1;
                field.SequenceNo = seed.sequence_no;
                copy_text(field.CurrencyID, std::string("CNY"));
                if (!settlement_info_query_requests.empty()) {
                    copy_text(field.BrokerID, settlement_info_query_requests.back().field.BrokerID);
                    copy_text(field.InvestorID,
                              settlement_info_query_requests.back().field.InvestorID);
                }
                FakeCallback callback;
                callback.kind = FakeCallbackKind::kRspQrySettlementInfo;
                callback.request_id = request_id;
                callback.is_last = (i + 1 == settlement_fragments.size());
                callback.rsp_info = ok_info();
                callback.settlement_info = field;
                callbacks.push_back(std::move(callback));
            }
            return callbacks;
        }
        case FakeRequestKind::kQryTransferSerial: {
            // #933：空种子 = 单个无数据行 + is_last=true 成功回调；非空 = 每行一片，
            // 最后一片 is_last=true。rsp_info 与其它查询 happy path 同口径（ErrorID=0）。
            if (transfer_serials.empty()) {
                FakeCallback callback;
                callback.kind = FakeCallbackKind::kRspQryTransferSerial;
                callback.request_id = request_id;
                callback.is_last = true;
                callback.rsp_info = ok_info();
                callbacks.push_back(std::move(callback));
                return callbacks;
            }
            for (std::size_t i = 0; i < transfer_serials.size(); ++i) {
                const FakeTransferSerialSeed& seed = transfer_serials[i];
                CThostFtdcTransferSerialField field{};
                field.PlateSerial = seed.plate_serial;
                copy_text(field.TradeDate, seed.trade_date);
                copy_text(field.TradingDay, seed.trading_day);
                copy_text(field.TradeTime, seed.trade_time);
                copy_text(field.TradeCode, seed.trade_code);
                field.SessionID = seed.session_id;
                copy_text(field.BankID, seed.bank_id);
                copy_text(field.BankBranchID, seed.bank_branch_id);
                field.BankAccType = seed.bank_acc_type;
                copy_text(field.BankAccount, seed.bank_account);
                copy_text(field.BankSerial, seed.bank_serial);
                copy_text(field.BrokerID, seed.broker_id);
                copy_text(field.BrokerBranchID, seed.broker_branch_id);
                field.FutureAccType = seed.future_acc_type;
                copy_text(field.InvestorID, seed.investor_id);
                field.FutureSerial = seed.future_serial;
                field.IdCardType = seed.id_card_type;
                copy_text(field.IdentifiedCardNo, seed.identified_card_no);
                copy_text(field.CurrencyID, seed.currency_id);
                field.TradeAmount = seed.trade_amount;
                field.CustFee = seed.cust_fee;
                field.BrokerFee = seed.broker_fee;
                field.AvailabilityFlag = seed.availability_flag;
                copy_text(field.OperatorCode, seed.operator_code);
                copy_text(field.BankNewAccount, seed.bank_new_account);
                field.ErrorID = seed.error_id;
                copy_text(field.ErrorMsg, seed.error_msg);
                FakeCallback callback;
                callback.kind = FakeCallbackKind::kRspQryTransferSerial;
                callback.request_id = request_id;
                callback.is_last = (i + 1 == transfer_serials.size());
                callback.rsp_info = ok_info();
                callback.transfer_serial = field;
                callbacks.push_back(std::move(callback));
            }
            return callbacks;
        }
        case FakeRequestKind::kOrderInsert:
        case FakeRequestKind::kOrderAction:
            // 报单录入 / 撤单受理成功无同步应答回调；成交与委托流回报由交易所异步推送，
            // 测试用 inject_rtn_order / inject_rtn_trade 或 inject_callback 注入。
            return callbacks;
        case FakeRequestKind::kUserPasswordUpdate: {
            // #931：happy path 回显请求字段 + 成功 rsp_info + nRequestID + is_last=true。
            FakeCallback callback;
            callback.kind = FakeCallbackKind::kRspUserPasswordUpdate;
            callback.request_id = request_id;
            callback.is_last = true;
            callback.rsp_info = ok_info();
            CThostFtdcUserPasswordUpdateField field{};
            if (!user_password_update_requests.empty()) {
                field = user_password_update_requests.back().field;
            }
            callback.user_password_update = field;
            callbacks.push_back(std::move(callback));
            return callbacks;
        }
        case FakeRequestKind::kTradingAccountPasswordUpdate: {
            FakeCallback callback;
            callback.kind = FakeCallbackKind::kRspTradingAccountPasswordUpdate;
            callback.request_id = request_id;
            callback.is_last = true;
            callback.rsp_info = ok_info();
            CThostFtdcTradingAccountPasswordUpdateField field{};
            if (!trading_account_password_update_requests.empty()) {
                field = trading_account_password_update_requests.back().field;
            }
            callback.trading_account_password_update = field;
            callbacks.push_back(std::move(callback));
            return callbacks;
        }
        case FakeRequestKind::kFromBankToFuture:
        case FakeRequestKind::kFromFutureToBank:
            // #932：与报单录入同型——受理成功不产生即时回调，结果由用例注入。
            return callbacks;
        case FakeRequestKind::kQueryBankBalance: {
            // #934：受理成功 → OnRsp 成功（ErrorID=0, is_last=true）回显请求字段；
            // 银行权威结果由用例经 inject_rtn_query_bank_balance_by_future 注入。
            FakeCallback callback;
            callback.kind = FakeCallbackKind::kRspQueryBankAccountMoneyByFuture;
            callback.request_id = request_id;
            callback.is_last = true;
            callback.rsp_info = ok_info();
            CThostFtdcReqQueryAccountField field{};
            if (!query_bank_balance_requests.empty()) {
                field = query_bank_balance_requests.back().field;
            }
            callback.req_query_account = field;
            callbacks.push_back(std::move(callback));
            return callbacks;
        }
    }
    return callbacks;
}

FakeCallback FakeCtpBackend::reject_callback(FakeRequestKind kind,
                                             int request_id,
                                             const FakeStep& step) const {
    auto guard = lock();
    FakeCallback callback;
    callback.request_id = request_id;
    callback.is_last = true;
    callback.rsp_info = error_info(step.error_id, step.error_msg);
    switch (kind) {
        case FakeRequestKind::kAuthenticate:
            callback.kind = FakeCallbackKind::kRspAuthenticate;
            break;
        case FakeRequestKind::kUserLogin:
            callback.kind = FakeCallbackKind::kRspUserLogin;
            break;
        case FakeRequestKind::kSettlementConfirm:
            callback.kind = FakeCallbackKind::kRspSettlementInfoConfirm;
            break;
        case FakeRequestKind::kQryInstrument:
            callback.kind = FakeCallbackKind::kRspQryInstrument;
            break;
        case FakeRequestKind::kQryInvestorPosition:
            callback.kind = FakeCallbackKind::kRspQryInvestorPosition;
            break;
        case FakeRequestKind::kQryInvestorPositionDetail:
            callback.kind = FakeCallbackKind::kRspQryInvestorPositionDetail;
            break;
        case FakeRequestKind::kQryTradingAccount:
            callback.kind = FakeCallbackKind::kRspQryTradingAccount;
            break;
        case FakeRequestKind::kQryTransferSerial:
            callback.kind = FakeCallbackKind::kRspQryTransferSerial;
            break;
        case FakeRequestKind::kQrySettlementInfo:
            callback.kind = FakeCallbackKind::kRspQrySettlementInfo;
            break;
        case FakeRequestKind::kOrderInsert:
            callback.kind = FakeCallbackKind::kRspOrderInsert;
            callback.input_order = order_insert_requests.empty()
                                       ? CThostFtdcInputOrderField{}
                                       : order_insert_requests.back().field;
            break;
        case FakeRequestKind::kOrderAction:
            callback.kind = FakeCallbackKind::kRspOrderAction;
            callback.input_order_action = cancel_requests.empty()
                                              ? CThostFtdcInputOrderActionField{}
                                              : cancel_requests.back().field;
            break;
        case FakeRequestKind::kUserPasswordUpdate:
            callback.kind = FakeCallbackKind::kRspUserPasswordUpdate;
            break;
        case FakeRequestKind::kTradingAccountPasswordUpdate:
            callback.kind = FakeCallbackKind::kRspTradingAccountPasswordUpdate;
            break;
        case FakeRequestKind::kFromBankToFuture:
            callback.kind = FakeCallbackKind::kRspFromBankToFuture;
            callback.req_transfer = from_bank_to_future_requests.empty()
                                        ? CThostFtdcReqTransferField{}
                                        : from_bank_to_future_requests.back().field;
            break;
        case FakeRequestKind::kFromFutureToBank:
            callback.kind = FakeCallbackKind::kRspFromFutureToBank;
            callback.req_transfer = from_future_to_bank_requests.empty()
                                        ? CThostFtdcReqTransferField{}
                                        : from_future_to_bank_requests.back().field;
            break;
        case FakeRequestKind::kQueryBankBalance:
            callback.kind = FakeCallbackKind::kRspQueryBankAccountMoneyByFuture;
            callback.req_query_account = query_bank_balance_requests.empty()
                                             ? CThostFtdcReqQueryAccountField{}
                                             : query_bank_balance_requests.back().field;
            break;
    }
    return callback;
}

std::string FakeCtpBackend::effective_settlement_confirm_date() const {
    auto guard = lock();
    return settlement_confirm_date.empty() ? login_trading_day : settlement_confirm_date;
}

std::string FakeCtpBackend::effective_settlement_trading_day() const {
    auto guard = lock();
    return settlement_trading_day.empty() ? login_trading_day : settlement_trading_day;
}

void FakeCtpBackend::push_callback(FakeCallback callback, std::int64_t due_ms) {
    auto guard = lock();
    pending_callbacks_.emplace(due_ms, std::move(callback));
}

void FakeCtpBackend::reset_payload_defaults() {
    auto guard = lock();
    // 单一默认来源：payload 默认值只在成员默认初始化器维护，reset 从默认对象复制。
    const FakeCtpBackend defaults;
    reply_delay = defaults.reply_delay;
    login_trading_day = defaults.login_trading_day;
    login_time = defaults.login_time;
    login_max_order_ref = defaults.login_max_order_ref;
    login_front_id = defaults.login_front_id;
    login_session_id = defaults.login_session_id;
    settlement_confirm_date = defaults.settlement_confirm_date;
    settlement_trading_day = defaults.settlement_trading_day;
    instruments = defaults.instruments;
    positions = defaults.positions;
    trading_accounts = defaults.trading_accounts;
    settlement_fragments = defaults.settlement_fragments;
    transfer_serials = defaults.transfer_serials;
    position_details = defaults.position_details;
}

void FakeCtpBackend::reset() {
    auto guard = lock();
    cancel_requests.clear();
    order_insert_requests.clear();
    instrument_query_requests.clear();
    position_query_requests.clear();
    position_detail_query_requests.clear();
    authenticate_requests.clear();
    user_login_requests.clear();
    settlement_confirm_requests.clear();
    settlement_info_query_requests.clear();
    trading_account_query_requests.clear();
    transfer_serial_query_requests.clear();
    user_password_update_requests.clear();
    trading_account_password_update_requests.clear();
    from_bank_to_future_requests.clear();
    from_future_to_bank_requests.clear();
    query_bank_balance_requests.clear();

    cancel_return_code = 0;
    cancel_return_codes.clear();
    order_insert_return_code = 0;
    order_insert_return_codes.clear();
    instrument_query_return_code = 0;
    instrument_query_return_codes.clear();
    position_query_return_code = 0;
    position_query_return_codes.clear();
    position_detail_query_return_code = 0;
    position_detail_query_return_codes.clear();
    authenticate_return_code = 0;
    authenticate_return_codes.clear();
    login_return_code = 0;
    login_return_codes.clear();
    settlement_confirm_return_code = 0;
    settlement_confirm_return_codes.clear();
    settlement_info_query_return_code = 0;
    settlement_info_query_return_codes.clear();
    settlement_info_query_throw = false;
    trading_account_query_return_code = 0;
    trading_account_query_return_codes.clear();
    transfer_serial_query_return_code = 0;
    transfer_serial_query_return_codes.clear();
    user_password_update_return_code = 0;
    user_password_update_return_codes.clear();
    trading_account_password_update_return_code = 0;
    trading_account_password_update_return_codes.clear();
    from_bank_to_future_return_code = 0;
    from_bank_to_future_return_codes.clear();
    from_future_to_bank_return_code = 0;
    from_future_to_bank_return_codes.clear();
    query_bank_balance_return_code = 0;
    query_bank_balance_return_codes.clear();

    init_called = false;
    released = false;
    registered_spi = nullptr;
    registered_fronts.clear();

    pending_callbacks_.clear();
    per_kind_steps_.clear();
    flow_script_.clear();
    reset_payload_defaults();
}

}  // namespace dztrader::ctp::test
