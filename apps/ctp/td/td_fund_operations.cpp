#include "td/td_fund_operations.h"

#include <bit>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include <spdlog/spdlog.h>

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/encoding.h>
#include <dztrader/core/string_util.h>
#include <dztrader/platform/frame_codec.h>

#include "td/td_account_session_pure.h"
#include "td/td_ctp_mapping.h"
#include "td/td_day_load.h"

namespace dztrader::ctp {

namespace {

/// 当前本地时间 "HH:MM:SS"（线程安全：localtime_r / localtime_s）。
std::string current_local_hh_mm_ss() {
    const std::time_t now = std::time(nullptr);
    std::tm tm_buf{};
#if defined(_WIN32)
    localtime_s(&tm_buf, &now);
#else
    localtime_r(&now, &tm_buf);
#endif
    char text[9] = {};
    std::snprintf(text, sizeof(text), "%02d:%02d:%02d", tm_buf.tm_hour, tm_buf.tm_min,
                  tm_buf.tm_sec);
    return std::string(text);
}

/// CTP `CustType` char → 平台 int（0 个人 / 1 机构；其它/未填 → -1 = 不参与业务键比较）。
int32_t cust_type_from_ctp(char c) noexcept {
    if (c == THOST_FTDC_CT_Person) {
        return 0;
    }
    if (c == THOST_FTDC_CT_Company) {
        return 1;
    }
    return -1;
}

/// 在途请求关联解析（#968：#932 出入金 / #934 银行余额共用骨架）。
///
/// 回显 `RequestID > 0` 时按在途表的 `platform_request_id` 唯一匹配，平台 `request_id`
/// 恒取回显值；回显为 0 时用 `matches` 给出的业务键规则唯一匹配，仅唯一命中时回填在途项
/// 的平台 `request_id`。返回命中的 CTP 在途表键（未唯一命中为 0）。
///
/// 性能：单次 O(N) 遍历（N = 在途表大小，通常 1~数笔）；模板实例与调用点 lambda 在
/// 编译期确定，无运行期类型擦除、不引入堆分配或额外哈希查找。
template <typename Pending, typename MatchFn>
int resolve_in_flight_pending(const std::unordered_map<int, Pending>& pending_map,
                              uint64_t current_generation,
                              int32_t echoed_request_id,
                              MatchFn&& matches,
                              int32_t* platform_request_id) {
    int32_t resolved = 0;
    int matched_ctp_id = 0;
    if (echoed_request_id > 0) {
        // 回显 RequestID 优先：在途表中按 platform_request_id 取唯一命中。
        resolved = echoed_request_id;
        int matches_count = 0;
        int matched_key = 0;
        for (const auto& [ctp_id, pending] : pending_map) {
            if (pending.generation != current_generation ||
                pending.platform_request_id != echoed_request_id) {
                continue;
            }
            matched_key = ctp_id;
            ++matches_count;
        }
        if (matches_count == 1) {
            matched_ctp_id = matched_key;
        }
    } else {
        int matches_count = 0;
        int matched_key = 0;
        for (const auto& [ctp_id, pending] : pending_map) {
            if (pending.generation != current_generation || !matches(pending)) {
                continue;
            }
            matched_key = ctp_id;
            ++matches_count;
        }
        if (matches_count == 1) {
            matched_ctp_id = matched_key;
            resolved = pending_map.at(matched_key).platform_request_id;
        }
    }
    if (platform_request_id != nullptr) {
        *platform_request_id = resolved;
    }
    return matched_ctp_id;
}

/// 读取 CTP 定长字段为字符串 (按数组长度截断, 不假定 NUL 终止).
template <std::size_t N>
std::string ctp_field_text(const char (&text)[N]) {
    std::size_t len = 0;
    while (len < N && text[len] != '\0') {
        ++len;
    }
    return std::string(text, len);
}

/// 银行发起转账事件去重键 (#936)：事件种类 + 流水号/金额位模式/状态/时间。
std::string bank_transfer_event_key(std::string_view event_name,
                                    const CThostFtdcRspTransferField& rt) {
    return std::format(
        "{}|trade_code={}|trade_amount={:016x}|plate_serial={}|bank_serial={}|future_serial={}|"
        "error_id={}|transfer_status={}|trade_date={}|trade_time={}",
        event_name, ctp_field_text(rt.TradeCode), std::bit_cast<uint64_t>(rt.TradeAmount),
        rt.PlateSerial, ctp_field_text(rt.BankSerial), rt.FutureSerial, rt.ErrorID,
        rt.TransferStatus, ctp_field_text(rt.TradeDate), ctp_field_text(rt.TradeTime));
}

/// 冲正结果事件去重键 (#936)：事件种类 + 被冲正/冲正流水号/金额位模式/状态/时间/次数。
std::string bank_repeal_event_key(std::string_view event_name, const CThostFtdcRspRepealField& rp) {
    return std::format(
        "{}|trade_code={}|trade_amount={:016x}|plate_repeal={}|bank_repeal={}|future_repeal={}|"
        "bank_serial={}|plate_serial={}|future_serial={}|error_id={}|transfer_status={}|"
        "trade_date={}|trade_time={}|repeal_interval={}|repealed_times={}",
        event_name, ctp_field_text(rp.TradeCode), std::bit_cast<uint64_t>(rp.TradeAmount),
        rp.PlateRepealSerial, ctp_field_text(rp.BankRepealSerial), rp.FutureRepealSerial,
        ctp_field_text(rp.BankSerial), rp.PlateSerial, rp.FutureSerial, rp.ErrorID,
        rp.TransferStatus, ctp_field_text(rp.TradeDate), ctp_field_text(rp.TradeTime),
        rp.RepealTimeInterval, rp.RepealedTimes);
}

/// 手工冲正错误键的可选 req 分组 (#936)：req 为空时也给出稳定占位。
std::string bank_repeal_req_key_fields(const CThostFtdcReqRepealField* req) {
    if (req == nullptr) {
        return "req=null";
    }
    return std::format(
        "req=present|trade_code={}|trade_amount={:016x}|plate_repeal={}|bank_repeal={}|"
        "future_repeal={}|bank_serial={}|plate_serial={}|future_serial={}|transfer_status={}|"
        "trade_date={}|trade_time={}|repeal_interval={}|repealed_times={}",
        ctp_field_text(req->TradeCode), std::bit_cast<uint64_t>(req->TradeAmount),
        req->PlateRepealSerial, ctp_field_text(req->BankRepealSerial), req->FutureRepealSerial,
        ctp_field_text(req->BankSerial), req->PlateSerial, req->FutureSerial, req->TransferStatus,
        ctp_field_text(req->TradeDate), ctp_field_text(req->TradeTime), req->RepealTimeInterval,
        req->RepealedTimes);
}

}  // namespace

FundOperations::FundOperations(Dependencies deps)
    : account_id_(deps.account_id),
      account_display_name_(deps.account_display_name),
      broker_id_(deps.broker_id),
      password_(deps.login_password),
      trading_day_(deps.trading_day),
      session_session_id_(deps.session_session_id),
      request_id_(deps.request_id),
      generation_(deps.generation),
      alive_token_(deps.alive_token),
      api_(deps.api),
      event_writer_(deps.event_writer),
      timer_queue_(deps.timer_queue),
      state_machine_(deps.state_machine),
      notify_(deps.notify) {}

std::string FundOperations::display_name() const {
    // 口径见 account_display_name (ADR 0056 决策 3/4): 配置原值 → trim → 空回落 account_id。
    return account_display_name(account_id_, account_display_name_);
}

void FundOperations::set_login_password_sync(std::function<void(const std::string&)> cb) {
    login_password_sync_ = std::move(cb);
}

FundOperations::QueryDirtyFlags FundOperations::take_query_dirty() noexcept {
    const QueryDirtyFlags dirty = query_dirty_;
    query_dirty_ = QueryDirtyFlags{};
    return dirty;
}

void FundOperations::reset_state() {
    password_pending_.clear();  // #931: 断线/登出后迟到的改密响应不得回写会话或配置
    // #932: 在途出入金与去重状态随断线/登出作废
    transfer_pending_.clear();
    transfer_settled_.clear();
    // #934: 在途银行余额查询与去重状态随断线/登出作废
    cancel_bank_balance_timer();
    bank_balance_pending_.clear();
    bank_balance_settled_.clear();
    // #936: 银行发起/冲正事件去重状态随断线/登出作废
    bank_event_settled_.clear();
}

// === 出入金（契约 td-account-ops「出入金」/ #932） ===
std::string FundOperations::request_transfer(const platform::TransferReq& req) {
    if (state_machine_.state() != TdState::Ready || api_ == nullptr) {
        // 无会话由 TdApi 拦截；此处覆盖「有会话但未就绪」——不得调用 CTP（无归属响应）。
        SPDLOG_WARN(
            "td transfer rejected | reason=not_ready account={} trade_code={} request_id={}",
            account_id_, req.trade_code, req.request_id);
        return "账户未就绪";
    }
    if (req.trade_code != "202001" && req.trade_code != "202002") {
        SPDLOG_WARN("td transfer rejected | reason=invalid_trade_code account={} trade_code={}",
                    account_id_, req.trade_code);
        return "交易代码无效";
    }
    const int32_t ctp_request_id = ++request_id_;
    CThostFtdcReqTransferField f{};
    copy_string(f.TradeCode, req.trade_code.c_str(), true);
    copy_string(f.BankID, req.bank_id.c_str(), true);
    // 银行/期商分支机构默认 "0000"；真机取值与标志位确认归 #930（⏳）。
    copy_string(f.BankBranchID, "0000", true);
    copy_string(f.BrokerID, broker_id_.c_str(), true);
    copy_string(f.BrokerBranchID, "0000", true);
    const std::string day_text = trading_day_ > 0 ? format_day_text(trading_day_) : std::string();
    copy_string(f.TradeDate, day_text.c_str(), true);
    copy_string(f.TradingDay, day_text.c_str(), true);
    const std::string time_text = current_local_hh_mm_ss();
    copy_string(f.TradeTime, time_text.c_str(), true);
    f.LastFragment = THOST_FTDC_LF_Yes;
    f.SessionID = session_session_id_;
    copy_string(f.BankAccount, req.bank_account.c_str(), true);
    copy_string(f.BankPassWord, req.bank_password.c_str(), true);
    copy_string(f.AccountID, account_id_.c_str(), true);
    copy_string(f.Password, req.future_password.c_str(), true);
    copy_string(f.UserID, account_id_.c_str(), true);
    f.CustType = req.cust_type == 1 ? THOST_FTDC_CT_Company : THOST_FTDC_CT_Person;
    copy_string(f.CurrencyID, req.currency_id.c_str(), true);
    f.TradeAmount = req.trade_amount;
    f.VerifyCertNoFlag = THOST_FTDC_YNI_No;
    f.RequestID = req.request_id;
    // 银行/期货资金密码核对标志默认不核对；真机确认归 #930（⏳）。
    f.BankPwdFlag = THOST_FTDC_BPWDF_NoCheck;
    f.SecuPwdFlag = THOST_FTDC_BPWDF_NoCheck;

    const int ret = req.trade_code == "202001"
                        ? api_->ReqFromBankToFutureByFuture(&f, ctp_request_id)
                        : api_->ReqFromFutureToBankByFuture(&f, ctp_request_id);
    if (ret != 0) {
        // 同步返回码（-1 网络 / -2 未登录 / -3 流控）不是柜台裁决：不登记在途表。
        SPDLOG_WARN("td transfer send failed | account={} trade_code={} request_id={} ret={}",
                    account_id_, req.trade_code, req.request_id, ret);
        return std::format("发送出入金请求失败（返回码 {}）", ret);
    }
    transfer_pending_[ctp_request_id] = PendingTransfer{
        .platform_request_id = req.request_id,
        .trade_code = req.trade_code,
        .trade_amount = req.trade_amount,
        .bank_id = req.bank_id,
        .bank_account = req.bank_account,
        .currency_id = req.currency_id,
        .cust_type = req.cust_type,
        // 仅用于对柜台 ErrorMsg 做失败原因脱敏；不得落日志 / 帧。
        .bank_password = req.bank_password,
        .future_password = req.future_password,
        .generation = generation_,
    };
    SPDLOG_INFO("td transfer sent | account={} trade_code={} request_id={} ctp_request_id={}",
                account_id_, req.trade_code, req.request_id, ctp_request_id);
    return {};
}

std::string FundOperations::request_bank_balance(const platform::BankBalanceReq& req) {
    if (state_machine_.state() != TdState::Ready || api_ == nullptr) {
        // 无会话由 TdApi 拦截；此处覆盖「有会话但未就绪」——不得调用 CTP（无归属响应）。
        SPDLOG_WARN("td bank balance rejected | reason=not_ready account={} request_id={}",
                    account_id_, req.request_id);
        return "账户未就绪";
    }
    if (!bank_balance_pending_.empty()) {
        // 每账户同时在途至多一笔：已有在途时不调用 CTP。
        SPDLOG_WARN("td bank balance rejected | reason=in_flight account={} request_id={}",
                    account_id_, req.request_id);
        return "银行余额查询进行中";
    }
    const int32_t ctp_request_id = ++request_id_;
    CThostFtdcReqQueryAccountField f{};
    copy_string(f.TradeCode, "204002", true);
    copy_string(f.BankID, req.bank_id.c_str(), true);
    copy_string(f.BankBranchID, "0000", true);
    copy_string(f.BrokerID, broker_id_.c_str(), true);
    copy_string(f.BrokerBranchID, "0000", true);
    const std::string day_text = trading_day_ > 0 ? format_day_text(trading_day_) : std::string();
    copy_string(f.TradeDate, day_text.c_str(), true);
    copy_string(f.TradingDay, day_text.c_str(), true);
    const std::string time_text = current_local_hh_mm_ss();
    copy_string(f.TradeTime, time_text.c_str(), true);
    f.LastFragment = THOST_FTDC_LF_Yes;
    f.SessionID = session_session_id_;
    copy_string(f.BankAccount, req.bank_account.c_str(), true);
    copy_string(f.BankPassWord, req.bank_password.c_str(), true);
    copy_string(f.AccountID, account_id_.c_str(), true);
    copy_string(f.Password, req.future_password.c_str(), true);
    copy_string(f.UserID, account_id_.c_str(), true);
    f.CustType = req.cust_type == 1 ? THOST_FTDC_CT_Company : THOST_FTDC_CT_Person;
    const std::string currency_id = req.currency_id.empty() ? std::string("CNY") : req.currency_id;
    copy_string(f.CurrencyID, currency_id.c_str(), true);
    f.VerifyCertNoFlag = THOST_FTDC_YNI_No;
    f.RequestID = req.request_id;
    // 银行/期货资金密码核对标志默认不核对；真机确认归 #930（⏳）。
    f.BankPwdFlag = THOST_FTDC_BPWDF_NoCheck;
    f.SecuPwdFlag = THOST_FTDC_BPWDF_NoCheck;

    const int ret = api_->ReqQueryBankAccountMoneyByFuture(&f, ctp_request_id);
    if (ret != 0) {
        // 同步返回码（-1 网络 / -2 未登录 / -3 流控）不是柜台裁决：不登记在途、不定时。
        SPDLOG_WARN("td bank balance send failed | account={} request_id={} ret={}", account_id_,
                    req.request_id, ret);
        return std::format("发送银行余额查询请求失败（返回码 {}）", ret);
    }
    bank_balance_pending_[ctp_request_id] = PendingBankBalance{
        .platform_request_id = req.request_id,
        .bank_id = req.bank_id,
        .bank_account = req.bank_account,
        .currency_id = currency_id,
        .cust_type = req.cust_type,
        // 仅用于对柜台 ErrorMsg 做失败原因脱敏；不得落日志 / 帧。
        .bank_password = req.bank_password,
        .future_password = req.future_password,
        .generation = generation_,
    };
    SPDLOG_INFO("td bank balance sent | account={} request_id={} ctp_request_id={}", account_id_,
                req.request_id, ctp_request_id);
    constexpr auto kTimeout = std::chrono::seconds(10);
    const uint64_t gen = generation_;
    std::weak_ptr<void> weak = alive_token_;
    bank_balance_timer_id_ =
        timer_queue_.schedule_after(kTimeout, [this, weak, gen, ctp_request_id]() {
            if (weak.expired() || gen != generation_) return;
            on_bank_balance_timeout(ctp_request_id);
        });
    return {};
}

bool FundOperations::transfer_result_is_duplicate(int32_t dedup_request_id,
                                                  std::string_view trade_code,
                                                  double trade_amount,
                                                  int error_id,
                                                  std::string_view transfer_status,
                                                  int32_t time) {
    const std::string key =
        std::format("{}|{}|{:016x}|{}|{}|{}", dedup_request_id, trade_code,
                    std::bit_cast<uint64_t>(trade_amount), error_id, transfer_status, time);
    return !transfer_settled_.insert(key);
}

int FundOperations::resolve_transfer_pending(const TransferBusinessKey& keys,
                                             int32_t echoed_request_id,
                                             int32_t* platform_request_id) {
    // 业务键回退：trade_code + amount 必比，其余可选维度非空才参与比较；唯一命中才关联。
    return resolve_in_flight_pending(
        transfer_pending_, generation_, echoed_request_id,
        [&keys](const PendingTransfer& pending) {
            if (pending.trade_code != keys.trade_code ||
                pending.trade_amount != keys.trade_amount) {
                return false;
            }
            if (!keys.bank_id.empty() && pending.bank_id != keys.bank_id) {
                return false;
            }
            if (!keys.bank_account.empty() && pending.bank_account != keys.bank_account) {
                return false;
            }
            if (!keys.currency_id.empty() && pending.currency_id != keys.currency_id) {
                return false;
            }
            if (keys.cust_type >= 0 && pending.cust_type != keys.cust_type) {
                return false;
            }
            return true;
        },
        platform_request_id);
}

void FundOperations::erase_transfer_pending(int ctp_request_id) {
    if (ctp_request_id > 0) {
        transfer_pending_.erase(ctp_request_id);
    }
}

void FundOperations::emit_transfer_failure(int32_t platform_request_id,
                                           std::string_view trade_code,
                                           double trade_amount,
                                           int error_id,
                                           const std::string& error_msg) {
    platform::TransferRsp rec;
    rec.account_id = account_id_;
    rec.request_id = platform_request_id;
    rec.trade_code = std::string(trade_code);
    rec.error_id = error_id;
    rec.error_msg = error_msg;
    rec.trade_amount = trade_amount;
    rec.transfer_status.clear();
    // RSP 无 CTP TradeTime：契约 time=-1 表示缺失/非法（0 会被误读为午夜）。
    rec.time = -1;
    if (!platform::write_ext_json(event_writer_, dztrader::FRAME_TD_TRANSFER_RSP, rec)) {
        SPDLOG_ERROR("td transfer rsp write failed | account={} trade_code={} request_id={}",
                     account_id_, trade_code, platform_request_id);
    }
    query_dirty_.fund_refresh = true;
    // #933：本端出入金失败结果被接受 -> 合并置脏转账流水查询（下一笔事件触发重查）。
    query_dirty_.transfer_serials = true;
    if (notify_) {
        try {
            const std::string reason = result_failure_reason(error_msg, error_id);
            notify_(dztrader::NotifyLevel::Error,
                    transfer_failed_message(display_name(), trade_code, trade_amount, reason),
                    /*popup=*/false);
        } catch (const std::exception& e) {
            SPDLOG_ERROR("td transfer notify failed | account={} error=\"{}\"", account_id_,
                         e.what());
        } catch (...) {
            SPDLOG_ERROR("td transfer notify failed | account={} error=unknown_exception",
                         account_id_);
        }
    }
    SPDLOG_WARN(
        "td transfer failed | account={} trade_code={} request_id={} error_id={} amount={} "
        "error=\"{}\"",
        account_id_, trade_code, platform_request_id, error_id, trade_amount, error_msg);
}

void FundOperations::handle_transfer_rsp(std::string_view expected_trade_code,
                                         int ctp_request_id,
                                         const std::optional<CThostFtdcRspInfoField>& rsp_info) {
    query_dirty_ = QueryDirtyFlags{};
    const auto it = transfer_pending_.find(ctp_request_id);
    if (it == transfer_pending_.end()) {
        // 未命中在途表（迟到 / 重复 / 非本会话）：不写 RSP、不通知、不改状态。
        SPDLOG_WARN(
            "td transfer rsp ignored | reason=unmatched_in_flight account={} trade_code={} "
            "ctp_request_id={}",
            account_id_, expected_trade_code, ctp_request_id);
        return;
    }
    if (it->second.trade_code != expected_trade_code) {
        transfer_pending_.erase(it);
        SPDLOG_WARN(
            "td transfer rsp ignored | reason=trade_code_mismatch account={} "
            "expected_trade_code={} "
            "ctp_request_id={}",
            account_id_, expected_trade_code, ctp_request_id);
        return;
    }
    if (it->second.generation != generation_) {
        transfer_pending_.erase(it);
        SPDLOG_WARN(
            "td transfer rsp ignored | reason=stale_generation account={} trade_code={} "
            "ctp_request_id={}",
            account_id_, expected_trade_code, ctp_request_id);
        return;
    }
    const int error_id = (rsp_info && rsp_info->ErrorID != 0) ? rsp_info->ErrorID : 0;
    if (error_id == 0) {
        // 受理成功不是终态：保留在途项，等待 OnRtn 银行权威结果。
        SPDLOG_INFO(
            "td transfer rsp accepted | account={} trade_code={} request_id={} ctp_request_id={}",
            account_id_, it->second.trade_code, it->second.platform_request_id, ctp_request_id);
        // #933：本端出入金结果被接受 -> 合并置脏转账流水查询。
        query_dirty_.transfer_serials = true;
        return;
    }
    PendingTransfer pending = std::move(it->second);
    transfer_pending_.erase(it);
    // 柜台 ErrorMsg 可能回显本次请求的银行/期货密码：写入 RSP/通知前先脱敏（#932 R1）。
    const std::string error_msg = redact_transfer_secrets(
        rsp_info ? dztrader::to_utf8_from_gbk(rsp_info->ErrorMsg) : std::string(),
        pending.bank_password, pending.future_password);
    if (transfer_result_is_duplicate(pending.platform_request_id, pending.trade_code,
                                     pending.trade_amount, error_id, "", 0)) {
        SPDLOG_INFO(
            "td transfer rsp duplicated | account={} trade_code={} request_id={} error_id={}",
            account_id_, pending.trade_code, pending.platform_request_id, error_id);
        return;
    }
    emit_transfer_failure(pending.platform_request_id, pending.trade_code, pending.trade_amount,
                          error_id, error_msg);
}

void FundOperations::handle_transfer_err_rtn(
    std::string_view expected_trade_code,
    const std::optional<CThostFtdcReqTransferField>& req_transfer,
    const std::optional<CThostFtdcRspInfoField>& rsp_info) {
    query_dirty_ = QueryDirtyFlags{};
    TransferBusinessKey keys;
    keys.cust_type = -1;
    int32_t echoed = 0;
    if (req_transfer) {
        keys.trade_code = req_transfer->TradeCode;
        keys.trade_amount = req_transfer->TradeAmount;
        keys.bank_id = req_transfer->BankID;
        keys.bank_account = req_transfer->BankAccount;
        keys.currency_id = req_transfer->CurrencyID;
        keys.cust_type = cust_type_from_ctp(req_transfer->CustType);
        echoed = static_cast<int32_t>(req_transfer->RequestID);
    }
    int32_t platform_request_id = 0;
    const int matched_ctp_id = resolve_transfer_pending(keys, echoed, &platform_request_id);
    const std::string trade_code =
        keys.trade_code.empty() ? std::string(expected_trade_code) : keys.trade_code;
    const double trade_amount = keys.trade_amount;
    const int error_id = (rsp_info && rsp_info->ErrorID != 0) ? rsp_info->ErrorID : 1;
    std::string error_msg =
        rsp_info ? dztrader::to_utf8_from_gbk(rsp_info->ErrorMsg) : std::string();
    // 柜台 ErrorMsg 可能回显本次请求的银行/期货密码：优先取回显请求自带的密码，缺省回退到
    // 命中在途项登记的两份密码；写入 RSP/通知前先脱敏（#932 R1）。
    std::string bank_password;
    std::string future_password;
    if (req_transfer) {
        bank_password = req_transfer->BankPassWord;
        future_password = req_transfer->Password;
    }
    if (matched_ctp_id > 0) {
        const auto& matched = transfer_pending_.at(matched_ctp_id);
        if (bank_password.empty()) {
            bank_password = matched.bank_password;
        }
        if (future_password.empty()) {
            future_password = matched.future_password;
        }
    }
    error_msg = redact_transfer_secrets(error_msg, bank_password, future_password);
    // 去重键的 request_id 分量用解析出的平台编号（未关联/歧义时为 0），不得用 CTP 原始回显。
    if (transfer_result_is_duplicate(platform_request_id, trade_code, trade_amount, error_id, "",
                                     0)) {
        SPDLOG_INFO(
            "td transfer err rtn duplicated | account={} trade_code={} request_id={} error_id={}",
            account_id_, trade_code, platform_request_id, error_id);
        return;
    }
    erase_transfer_pending(matched_ctp_id);
    emit_transfer_failure(platform_request_id, trade_code, trade_amount, error_id, error_msg);
}

void FundOperations::handle_transfer_rtn(const CThostFtdcRspTransferField& rt) {
    query_dirty_ = QueryDirtyFlags{};
    TransferBusinessKey keys;
    keys.trade_code = rt.TradeCode;
    keys.trade_amount = rt.TradeAmount;
    keys.bank_id = rt.BankID;
    keys.bank_account = rt.BankAccount;
    keys.currency_id = rt.CurrencyID;
    keys.cust_type = cust_type_from_ctp(rt.CustType);
    const int32_t echoed = static_cast<int32_t>(rt.RequestID);
    int32_t platform_request_id = 0;
    const int matched_ctp_id = resolve_transfer_pending(keys, echoed, &platform_request_id);
    const std::string trade_code = rt.TradeCode;
    const double trade_amount = rt.TradeAmount;
    const int error_id = rt.ErrorID;
    // 柜台 ErrorMsg 可能回显银行/期货密码：RTN 自带的与命中在途项的两组密码都脱敏
    // （#932 R1；在途项在去重登记之后才 erase，此处仍可取到）。
    std::string error_msg = dztrader::to_utf8_from_gbk(rt.ErrorMsg);
    error_msg = redact_transfer_secrets(error_msg, rt.BankPassWord, rt.Password);
    if (matched_ctp_id > 0) {
        const auto& matched = transfer_pending_.at(matched_ctp_id);
        error_msg =
            redact_transfer_secrets(error_msg, matched.bank_password, matched.future_password);
    }
    const std::string transfer_status =
        rt.TransferStatus == '\0' ? std::string() : std::string(1, rt.TransferStatus);
    const int32_t time = parse_ctp_time(rt.TradeTime).seconds_since_midnight();
    // 去重键的 request_id 分量用解析出的平台编号（未关联/歧义时为 0），不得用 CTP 原始回显。
    if (transfer_result_is_duplicate(platform_request_id, trade_code, trade_amount, error_id,
                                     transfer_status, time)) {
        SPDLOG_INFO(
            "td transfer rtn duplicated | account={} trade_code={} request_id={} error_id={}",
            account_id_, trade_code, platform_request_id, error_id);
        return;
    }
    erase_transfer_pending(matched_ctp_id);

    platform::TransferRsp rec;
    rec.account_id = account_id_;
    rec.request_id = platform_request_id;
    rec.trade_code = trade_code;
    rec.error_id = error_id;
    rec.error_msg = error_msg;
    rec.trade_amount = trade_amount;
    rec.transfer_status = transfer_status;
    rec.time = time;
    if (!platform::write_ext_json(event_writer_, dztrader::FRAME_TD_TRANSFER_RTN, rec)) {
        SPDLOG_ERROR("td transfer rtn write failed | account={} trade_code={} request_id={}",
                     account_id_, trade_code, platform_request_id);
    }
    // ADR 0055 决策 2：出入金实时通知（银行权威）置脏资金刷新。
    query_dirty_.fund_refresh = true;
    // #933：银行权威出入金结果被接受 -> 合并置脏转账流水查询。
    query_dirty_.transfer_serials = true;

    if (notify_) {
        try {
            if (error_id != 0) {
                const std::string reason = result_failure_reason(error_msg, error_id);
                notify_(dztrader::NotifyLevel::Error,
                        transfer_failed_message(display_name(), trade_code, trade_amount, reason),
                        /*popup=*/false);
            } else if (transfer_status == "1") {
                notify_(dztrader::NotifyLevel::Warn,
                        transfer_reversed_message(display_name(), trade_code, trade_amount),
                        /*popup=*/false);
            } else {
                notify_(dztrader::NotifyLevel::Info,
                        transfer_success_message(display_name(), trade_code, trade_amount),
                        /*popup=*/false);
            }
        } catch (const std::exception& e) {
            SPDLOG_ERROR("td transfer notify failed | account={} error=\"{}\"", account_id_,
                         e.what());
        } catch (...) {
            SPDLOG_ERROR("td transfer notify failed | account={} error=unknown_exception",
                         account_id_);
        }
    }
    SPDLOG_INFO(
        "td rtn transfer | account={} trade_code={} request_id={} amount={} error_id={} "
        "transfer_status={} error=\"{}\"",
        account_id_, trade_code, platform_request_id, trade_amount, error_id, transfer_status,
        error_msg);
}

// === 银行发起 / 冲正回调（外部资金变化事件源 / #936） ===
// 无本地请求：只做「去重 → 置脏资金刷新 + 转账流水重查 → 一条 NOTIFY_UI
// (popup=false) → 日志」。不写任何帧、不写转账流水表、不碰任何 pending、不改状态机。

bool FundOperations::bank_event_is_duplicate(const std::string& key) {
    return !bank_event_settled_.insert(key);
}

void FundOperations::notify_bank_event(dztrader::NotifyLevel level,
                                       const std::string& message,
                                       std::string_view event_name) {
    if (!notify_) {
        return;
    }
    try {
        notify_(level, message, /*popup=*/false);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td bank event notify failed | account={} event={} error=\"{}\"", account_id_,
                     event_name, e.what());
    } catch (...) {
        SPDLOG_ERROR("td bank event notify failed | account={} event={} error=unknown_exception",
                     account_id_, event_name);
    }
}

void FundOperations::on_bank_transfer_rtn(std::string_view event_name,
                                          std::string_view direction_trade_code,
                                          const CThostFtdcRspTransferField& rt) {
    query_dirty_ = QueryDirtyFlags{};
    const std::string trade_code = ctp_field_text(rt.TradeCode);
    const double trade_amount = rt.TradeAmount;
    const int error_id = rt.ErrorID;
    const std::string transfer_status =
        rt.TransferStatus == '\0' ? std::string() : std::string(1, rt.TransferStatus);
    // 柜台 ErrorMsg 可能回显银行/期货密码：先解码再脱敏，日志与通知只用脱敏结果。
    const std::string error_msg = redact_transfer_secrets(dztrader::to_utf8_from_gbk(rt.ErrorMsg),
                                                          rt.BankPassWord, rt.Password);
    if (bank_event_is_duplicate(bank_transfer_event_key(event_name, rt))) {
        SPDLOG_INFO(
            "td bank transfer rtn duplicated | account={} event={} trade_code={} error_id={}",
            account_id_, event_name, trade_code, error_id);
        return;
    }
    query_dirty_.fund_refresh = true;
    query_dirty_.transfer_serials = true;
    if (error_id != 0) {
        const std::string reason = result_failure_reason(error_msg, error_id);
        notify_bank_event(dztrader::NotifyLevel::Error,
                          bank_transfer_initiated_failed_message(
                              display_name(), direction_trade_code, trade_amount, reason),
                          event_name);
        SPDLOG_WARN(
            "td bank transfer rtn | account={} event={} trade_code={} amount={} error_id={} "
            "transfer_status={} error=\"{}\"",
            account_id_, event_name, trade_code, trade_amount, error_id, transfer_status,
            error_msg);
        return;
    }
    if (transfer_status == "1") {
        notify_bank_event(dztrader::NotifyLevel::Warn,
                          bank_transfer_initiated_reversed_message(
                              display_name(), direction_trade_code, trade_amount),
                          event_name);
        SPDLOG_WARN(
            "td bank transfer rtn | account={} event={} trade_code={} amount={} error_id={} "
            "transfer_status={}",
            account_id_, event_name, trade_code, trade_amount, error_id, transfer_status);
        return;
    }
    notify_bank_event(
        dztrader::NotifyLevel::Info,
        bank_transfer_initiated_message(display_name(), direction_trade_code, trade_amount),
        event_name);
    SPDLOG_INFO(
        "td bank transfer rtn | account={} event={} trade_code={} amount={} error_id={} "
        "transfer_status={}",
        account_id_, event_name, trade_code, trade_amount, error_id, transfer_status);
}

void FundOperations::on_bank_repeal_rtn(std::string_view event_name,
                                        std::string_view direction_trade_code,
                                        const CThostFtdcRspRepealField& rp) {
    query_dirty_ = QueryDirtyFlags{};
    const std::string trade_code = ctp_field_text(rp.TradeCode);
    const double trade_amount = rp.TradeAmount;
    const int error_id = rp.ErrorID;
    const std::string error_msg = redact_transfer_secrets(dztrader::to_utf8_from_gbk(rp.ErrorMsg),
                                                          rp.BankPassWord, rp.Password);
    if (bank_event_is_duplicate(bank_repeal_event_key(event_name, rp))) {
        SPDLOG_INFO("td bank repeal rtn duplicated | account={} event={} trade_code={} error_id={}",
                    account_id_, event_name, trade_code, error_id);
        return;
    }
    query_dirty_.fund_refresh = true;
    query_dirty_.transfer_serials = true;
    if (error_id != 0) {
        const std::string reason = result_failure_reason(error_msg, error_id);
        notify_bank_event(dztrader::NotifyLevel::Error,
                          transfer_repeal_failed_message(display_name(), direction_trade_code,
                                                         trade_amount, reason),
                          event_name);
        SPDLOG_WARN(
            "td bank repeal rtn | account={} event={} trade_code={} amount={} error_id={} "
            "error=\"{}\"",
            account_id_, event_name, trade_code, trade_amount, error_id, error_msg);
        return;
    }
    notify_bank_event(dztrader::NotifyLevel::Warn,
                      transfer_reversed_message(display_name(), direction_trade_code, trade_amount),
                      event_name);
    SPDLOG_INFO("td bank repeal rtn | account={} event={} trade_code={} amount={} error_id={}",
                account_id_, event_name, trade_code, trade_amount, error_id);
}

void FundOperations::on_bank_manual_repeal_err(
    std::string_view event_name,
    std::string_view direction_trade_code,
    const std::optional<CThostFtdcReqRepealField>& req_repeal,
    const std::optional<CThostFtdcRspInfoField>& rsp_info) {
    query_dirty_ = QueryDirtyFlags{};
    const int error_id = (rsp_info && rsp_info->ErrorID != 0) ? rsp_info->ErrorID : 1;
    std::string error_msg =
        rsp_info ? dztrader::to_utf8_from_gbk(rsp_info->ErrorMsg) : std::string();
    const char* bank_password = req_repeal ? req_repeal->BankPassWord : "";
    const char* future_password = req_repeal ? req_repeal->Password : "";
    error_msg = redact_transfer_secrets(error_msg, bank_password, future_password);
    const std::string trade_code =
        req_repeal ? ctp_field_text(req_repeal->TradeCode) : std::string();
    const std::optional<double> amount =
        req_repeal ? std::make_optional(req_repeal->TradeAmount) : std::nullopt;
    const std::string key = std::format(
        "{}|{}|error_id={}|error_msg={}", event_name,
        bank_repeal_req_key_fields(req_repeal ? &*req_repeal : nullptr), error_id, error_msg);
    if (bank_event_is_duplicate(key)) {
        SPDLOG_INFO(
            "td bank manual repeal err duplicated | account={} event={} trade_code={} error_id={}",
            account_id_, event_name, trade_code, error_id);
        return;
    }
    query_dirty_.fund_refresh = true;
    query_dirty_.transfer_serials = true;
    const std::string reason = result_failure_reason(error_msg, error_id);
    notify_bank_event(
        dztrader::NotifyLevel::Error,
        transfer_manual_repeal_failed_message(display_name(), direction_trade_code, amount, reason),
        event_name);
    SPDLOG_WARN(
        "td bank manual repeal err | account={} event={} trade_code={} error_id={} error=\"{}\"",
        account_id_, event_name, trade_code, error_id, error_msg);
}

// === 银行余额查询（契约 td-account-ops「银行余额查询」/ #934） ===

void FundOperations::cancel_bank_balance_timer() {
    if (bank_balance_timer_id_ != 0) {
        timer_queue_.cancel(bank_balance_timer_id_);
        bank_balance_timer_id_ = 0;
    }
}

void FundOperations::on_bank_balance_timeout(int ctp_request_id) {
    const auto it = bank_balance_pending_.find(ctp_request_id);
    if (it == bank_balance_pending_.end()) {
        return;
    }
    const int32_t platform_request_id = it->second.platform_request_id;
    bank_balance_pending_.erase(it);
    cancel_bank_balance_timer();
    // 超时只清在途并记 WARN，不写帧（前端 10 秒未确认）。
    SPDLOG_WARN("td bank balance timeout | account={} request_id={} ctp_request_id={}", account_id_,
                platform_request_id, ctp_request_id);
}

void FundOperations::expire_bank_balance_timeout_for_test() {
    if (bank_balance_pending_.empty()) {
        return;
    }
    on_bank_balance_timeout(bank_balance_pending_.begin()->first);
}

bool FundOperations::bank_balance_result_is_duplicate(int32_t dedup_request_id,
                                                      std::string_view bank_id,
                                                      std::string_view bank_account,
                                                      int error_id,
                                                      std::optional<double> bank_use_amount,
                                                      std::optional<double> bank_fetch_amount,
                                                      int32_t time) {
    const auto amount_pattern = [](std::optional<double> value) {
        return value.has_value() ? std::format("{:016x}", std::bit_cast<uint64_t>(*value))
                                 : std::string("null");
    };
    const std::string key =
        dedup_request_id > 0
            ? std::format("id|{}", dedup_request_id)
            : std::format("key|{}|{}|{}|{}|{}|{}", bank_id, bank_account, error_id,
                          amount_pattern(bank_use_amount), amount_pattern(bank_fetch_amount), time);
    return !bank_balance_settled_.insert(key);
}

int FundOperations::resolve_bank_balance_pending(const BankBalanceBusinessKey& keys,
                                                 int32_t echoed_request_id,
                                                 int32_t* platform_request_id) {
    // 没有任何业务键信息（如 OnErrRtn 请求结构缺失）时无法关联，不得误命中在途项。
    // 注意只在业务键回退分支早退；回显 RequestID > 0 时仍按回显匹配。
    if (echoed_request_id <= 0 && keys.bank_id.empty() && keys.bank_account.empty()) {
        if (platform_request_id != nullptr) {
            *platform_request_id = 0;
        }
        return 0;
    }
    // 业务键回退：bank_id / bank_account 至少一个非空（上方早退已保证），其余可选维度
    // 非空才参与比较；唯一命中才关联。
    return resolve_in_flight_pending(
        bank_balance_pending_, generation_, echoed_request_id,
        [&keys](const PendingBankBalance& pending) {
            if (!keys.bank_id.empty() && pending.bank_id != keys.bank_id) {
                return false;
            }
            if (!keys.bank_account.empty() && pending.bank_account != keys.bank_account) {
                return false;
            }
            if (!keys.currency_id.empty() && pending.currency_id != keys.currency_id) {
                return false;
            }
            if (keys.cust_type >= 0 && pending.cust_type != keys.cust_type) {
                return false;
            }
            return true;
        },
        platform_request_id);
}

void FundOperations::emit_bank_balance_rsp(int32_t platform_request_id,
                                           std::string_view bank_id,
                                           std::string_view bank_account,
                                           std::string_view currency_id,
                                           int error_id,
                                           const std::string& error_msg,
                                           std::optional<double> bank_use_amount,
                                           std::optional<double> bank_fetch_amount,
                                           int32_t time) {
    platform::BankBalanceRsp rec;
    rec.request_id = platform_request_id;
    rec.account_id = account_id_;
    rec.bank_id = std::string(bank_id);
    rec.bank_account = std::string(bank_account);
    rec.currency_id = std::string(currency_id);
    rec.bank_use_amount = bank_use_amount;
    rec.bank_fetch_amount = bank_fetch_amount;
    rec.error_id = error_id;
    rec.error_msg = error_msg;
    rec.time = time;
    if (!platform::write_ext_json(event_writer_, dztrader::FRAME_TD_BANK_BALANCE_RSP, rec)) {
        SPDLOG_ERROR("td bank balance rsp write failed | account={} request_id={} error_id={}",
                     account_id_, platform_request_id, error_id);
    }
    SPDLOG_INFO("td bank balance rsp written | account={} request_id={} error_id={} time={}",
                account_id_, platform_request_id, error_id, time);
}

void FundOperations::handle_rsp_bank_balance(
    int ctp_request_id,
    const std::optional<CThostFtdcReqQueryAccountField>& req,
    const std::optional<CThostFtdcRspInfoField>& rsp_info) {
    query_dirty_ = QueryDirtyFlags{};
    const auto it = bank_balance_pending_.find(ctp_request_id);
    if (it == bank_balance_pending_.end()) {
        // 未命中在途表（迟到 / 重复 / 非本会话）：不写 RSP、不通知、不改状态。
        SPDLOG_WARN(
            "td bank balance rsp ignored | reason=unmatched_in_flight account={} "
            "ctp_request_id={}",
            account_id_, ctp_request_id);
        return;
    }
    if (it->second.generation != generation_) {
        bank_balance_pending_.erase(it);
        cancel_bank_balance_timer();
        SPDLOG_WARN(
            "td bank balance rsp ignored | reason=stale_generation account={} ctp_request_id={}",
            account_id_, ctp_request_id);
        return;
    }
    const int error_id = (rsp_info && rsp_info->ErrorID != 0) ? rsp_info->ErrorID : 0;
    if (error_id == 0) {
        // 受理成功不是终态：保留在途项、不写帧，继续等 OnRtn 银行权威结果。
        SPDLOG_INFO("td bank balance rsp accepted | account={} request_id={} ctp_request_id={}",
                    account_id_, it->second.platform_request_id, ctp_request_id);
        return;
    }
    PendingBankBalance pending = std::move(it->second);
    bank_balance_pending_.erase(it);
    cancel_bank_balance_timer();
    // 柜台 ErrorMsg 可能回显本次请求的银行/期货密码：写入 RSP 前先脱敏。
    std::string error_msg =
        rsp_info ? dztrader::to_utf8_from_gbk(rsp_info->ErrorMsg) : std::string();
    if (req) {
        error_msg = redact_transfer_secrets(error_msg, req->BankPassWord, req->Password);
    }
    error_msg = redact_transfer_secrets(error_msg, pending.bank_password, pending.future_password);
    if (bank_balance_result_is_duplicate(pending.platform_request_id, pending.bank_id,
                                         pending.bank_account, error_id, std::nullopt, std::nullopt,
                                         -1)) {
        SPDLOG_INFO("td bank balance rsp duplicated | account={} request_id={} error_id={}",
                    account_id_, pending.platform_request_id, error_id);
        return;
    }
    SPDLOG_WARN(
        "td bank balance rsp rejected | account={} request_id={} ctp_request_id={} error_id={}",
        account_id_, pending.platform_request_id, ctp_request_id, error_id);
    emit_bank_balance_rsp(pending.platform_request_id, pending.bank_id, pending.bank_account,
                          pending.currency_id, error_id, error_msg, std::nullopt, std::nullopt, -1);
}

void FundOperations::handle_rtn_bank_balance(const CThostFtdcNotifyQueryAccountField& notify) {
    query_dirty_ = QueryDirtyFlags{};
    BankBalanceBusinessKey keys;
    keys.bank_id = notify.BankID;
    keys.bank_account = notify.BankAccount;
    keys.currency_id = notify.CurrencyID;
    keys.cust_type = cust_type_from_ctp(notify.CustType);
    const int32_t echoed = static_cast<int32_t>(notify.RequestID);
    int32_t platform_request_id = 0;
    const int matched_ctp_id = resolve_bank_balance_pending(keys, echoed, &platform_request_id);
    const int error_id = notify.ErrorID;
    // 银行字段：优先命中在途项登记值，其次 CTP 回调结构体字段；无法关联时取回调字段。
    std::string bank_id = notify.BankID;
    std::string bank_account = notify.BankAccount;
    std::string currency_id = notify.CurrencyID;
    std::string error_msg;
    if (error_id != 0) {
        error_msg = dztrader::to_utf8_from_gbk(notify.ErrorMsg);
        error_msg = redact_transfer_secrets(error_msg, notify.BankPassWord, notify.Password);
    }
    if (matched_ctp_id > 0) {
        const auto& matched = bank_balance_pending_.at(matched_ctp_id);
        bank_id = matched.bank_id;
        bank_account = matched.bank_account;
        currency_id = matched.currency_id;
        if (error_id != 0) {
            error_msg =
                redact_transfer_secrets(error_msg, matched.bank_password, matched.future_password);
        }
    }
    std::optional<double> bank_use_amount;
    std::optional<double> bank_fetch_amount;
    if (error_id == 0) {
        bank_use_amount = notify.BankUseAmount;
        bank_fetch_amount = notify.BankFetchAmount;
    }
    const int32_t time = parse_ctp_time(notify.TradeTime).seconds_since_midnight();
    if (bank_balance_result_is_duplicate(platform_request_id, bank_id, bank_account, error_id,
                                         bank_use_amount, bank_fetch_amount, time)) {
        SPDLOG_INFO("td bank balance rtn duplicated | account={} request_id={} error_id={}",
                    account_id_, platform_request_id, error_id);
        return;
    }
    if (matched_ctp_id > 0) {
        bank_balance_pending_.erase(matched_ctp_id);
        cancel_bank_balance_timer();
    }
    SPDLOG_INFO("td bank balance rtn | account={} request_id={} error_id={} time={}", account_id_,
                platform_request_id, error_id, time);
    emit_bank_balance_rsp(platform_request_id, bank_id, bank_account, currency_id, error_id,
                          error_msg, bank_use_amount, bank_fetch_amount, time);
}

void FundOperations::handle_err_rtn_bank_balance(
    const std::optional<CThostFtdcReqQueryAccountField>& req,
    const std::optional<CThostFtdcRspInfoField>& rsp_info) {
    query_dirty_ = QueryDirtyFlags{};
    BankBalanceBusinessKey keys;
    keys.cust_type = -1;
    int32_t echoed = 0;
    if (req) {
        keys.bank_id = req->BankID;
        keys.bank_account = req->BankAccount;
        keys.currency_id = req->CurrencyID;
        keys.cust_type = cust_type_from_ctp(req->CustType);
        echoed = static_cast<int32_t>(req->RequestID);
    }
    int32_t platform_request_id = 0;
    const int matched_ctp_id = resolve_bank_balance_pending(keys, echoed, &platform_request_id);
    const int error_id = (rsp_info && rsp_info->ErrorID != 0) ? rsp_info->ErrorID : 1;
    std::string error_msg =
        rsp_info ? dztrader::to_utf8_from_gbk(rsp_info->ErrorMsg) : std::string();
    if (req) {
        error_msg = redact_transfer_secrets(error_msg, req->BankPassWord, req->Password);
    }
    std::string bank_id;
    std::string bank_account;
    std::string currency_id;
    if (req) {
        bank_id = req->BankID;
        bank_account = req->BankAccount;
        currency_id = req->CurrencyID;
    }
    if (matched_ctp_id > 0) {
        const auto& matched = bank_balance_pending_.at(matched_ctp_id);
        error_msg =
            redact_transfer_secrets(error_msg, matched.bank_password, matched.future_password);
        bank_id = matched.bank_id;
        bank_account = matched.bank_account;
        currency_id = matched.currency_id;
    }
    if (bank_balance_result_is_duplicate(platform_request_id, bank_id, bank_account, error_id,
                                         std::nullopt, std::nullopt, -1)) {
        SPDLOG_INFO("td bank balance err rtn duplicated | account={} request_id={} error_id={}",
                    account_id_, platform_request_id, error_id);
        return;
    }
    if (matched_ctp_id > 0) {
        bank_balance_pending_.erase(matched_ctp_id);
        cancel_bank_balance_timer();
    }
    SPDLOG_WARN("td bank balance err rtn | account={} request_id={} error_id={}", account_id_,
                platform_request_id, error_id);
    emit_bank_balance_rsp(platform_request_id, bank_id, bank_account, currency_id, error_id,
                          error_msg, std::nullopt, std::nullopt, -1);
}

// === 修改密码（契约 td-account-ops「修改密码」/ #931） ===

std::string FundOperations::request_password_update(const platform::PasswordUpdateReq& req) {
    if (state_machine_.state() != TdState::Ready || api_ == nullptr) {
        // 无会话由 TdApi 拦截；此处覆盖「有会话但未就绪」——不得调用 CTP（无归属响应）。
        SPDLOG_WARN(
            "td password update rejected | reason=not_ready account={} password_type={} "
            "request_id={}",
            account_id_, req.password_type, req.request_id);
        return "账户未就绪";
    }
    const int32_t ctp_request_id = ++request_id_;
    int ret = 0;
    if (req.password_type == "U") {
        // CThostFtdcUserPasswordUpdateField：BrokerID / UserID / OldPassword / NewPassword。
        CThostFtdcUserPasswordUpdateField f{};
        copy_string(f.BrokerID, broker_id_.c_str(), true);
        copy_string(f.UserID, account_id_.c_str(), true);
        copy_string(f.OldPassword, req.old_password.c_str(), true);
        copy_string(f.NewPassword, req.new_password.c_str(), true);
        ret = api_->ReqUserPasswordUpdate(&f, ctp_request_id);
    } else if (req.password_type == "A") {
        // CThostFtdcTradingAccountPasswordUpdateField：BrokerID / AccountID / OldPassword /
        // NewPassword / CurrencyID（资金密码按币种生效，解析层已保证 A 时非空）。
        CThostFtdcTradingAccountPasswordUpdateField f{};
        copy_string(f.BrokerID, broker_id_.c_str(), true);
        copy_string(f.AccountID, account_id_.c_str(), true);
        copy_string(f.OldPassword, req.old_password.c_str(), true);
        copy_string(f.NewPassword, req.new_password.c_str(), true);
        copy_string(f.CurrencyID, req.currency_id.c_str(), true);
        ret = api_->ReqTradingAccountPasswordUpdate(&f, ctp_request_id);
    } else {
        SPDLOG_WARN(
            "td password update rejected | reason=invalid_password_type account={} "
            "password_type={} request_id={}",
            account_id_, req.password_type, req.request_id);
        return "改密类型无效";
    }
    if (ret != 0) {
        // 同步返回码（-1 网络 / -2 未登录 / -3 流控）不是柜台裁决：不登记在途表。
        SPDLOG_ERROR(
            "td password update send failed | account={} password_type={} request_id={} ret={}",
            account_id_, req.password_type, req.request_id, ret);
        return std::format("发送改密请求失败（返回码 {}）", ret);
    }
    // 异步响应回来前登记完成（网关主线程同步调用 CTP，回调经 SPI 线程入队后由主循环分发）。
    password_pending_[ctp_request_id] = PendingPasswordUpdate{
        .platform_request_id = req.request_id,
        .password_type = req.password_type,
        .old_password = req.old_password,
        .new_password = req.new_password,
        .generation = generation_,
    };
    SPDLOG_INFO(
        "td password update sent | account={} password_type={} request_id={} ctp_request_id={}",
        account_id_, req.password_type, req.request_id, ctp_request_id);
    return {};
}

void FundOperations::handle_password_update_result(const PendingPasswordUpdate& pending,
                                                   int error_id,
                                                   const std::string& error_msg) {
    // 柜台 ErrorMsg 可能回显旧/新密码（契约安全约束禁止通知正文/RSP 回显密码）：失败时先对
    // 本次在途项的两份密码做脱敏，再写入 RSP error_msg 与通知正文（成功路径 error_msg 恒空）。
    const std::string safe_error_msg =
        error_id == 0
            ? std::string()
            : redact_password_update_secrets(error_msg, pending.old_password, pending.new_password);
    platform::PasswordUpdateRsp rec;
    rec.account_id = account_id_;
    rec.password_type = pending.password_type;
    rec.error_id = error_id;
    rec.error_msg = safe_error_msg;
    rec.time = 0;  // CTP 无时间字段，恒 0（契约 td-account-ops）
    rec.request_id = pending.platform_request_id;
    if (!platform::write_ext_json(event_writer_, dztrader::FRAME_TD_PASSWORD_UPDATE_RSP, rec)) {
        SPDLOG_ERROR(
            "td password update rsp write failed | account={} password_type={} request_id={}",
            account_id_, pending.password_type, pending.platform_request_id);
    }
    const bool success = error_id == 0;
    if (success && pending.password_type == "U") {
        // U 成功：会话内存密码立即换新（重连/同进程重登的 ReqUserLogin 使用新值），再同步
        // 进程内配置与磁盘。落盘失败由 sync 回调自行发 ERROR 通知，**不改判失败/不回滚**。
        password_ = pending.new_password;
        if (login_password_sync_) {
            try {
                login_password_sync_(pending.new_password);
            } catch (const std::exception& e) {
                SPDLOG_ERROR("td login password sync failed | account={} error=\"{}\"", account_id_,
                             e.what());
            } catch (...) {
                SPDLOG_ERROR("td login password sync failed | account={} error=unknown_exception",
                             account_id_);
            }
        }
    }
    // 每次命中在途表的结果（成功/失败）各发一条 NOTIFY_UI（消息中心，popup=false；
    // TdApi 注入的 notify lambda 带上 account_id，参与 dzweb 折叠指纹）。
    if (notify_) {
        try {
            if (!success) {
                const std::string reason = result_failure_reason(rec.error_msg, error_id);
                notify_(
                    dztrader::NotifyLevel::Error,
                    password_update_failed_message(display_name(), pending.password_type, reason),
                    /*popup=*/false);
            } else if (pending.password_type == "U") {
                notify_(dztrader::NotifyLevel::Info,
                        user_password_update_success_message(display_name()),
                        /*popup=*/false);
            } else {
                notify_(dztrader::NotifyLevel::Info,
                        trading_password_update_success_message(display_name()),
                        /*popup=*/false);
            }
        } catch (const std::exception& e) {
            SPDLOG_ERROR("td password update notify failed | account={} error=\"{}\"", account_id_,
                         e.what());
        } catch (...) {
            SPDLOG_ERROR("td password update notify failed | account={} error=unknown_exception",
                         account_id_);
        }
    }
    SPDLOG_INFO(
        "td password update rsp written | account={} password_type={} request_id={} error_id={}",
        account_id_, pending.password_type, pending.platform_request_id, error_id);
}

void FundOperations::handle_password_update_rsp(
    std::string_view expected_password_type,
    int ctp_request_id,
    const std::optional<CThostFtdcRspInfoField>& rsp_info) {
    query_dirty_ = QueryDirtyFlags{};
    const auto it = password_pending_.find(ctp_request_id);
    if (it == password_pending_.end()) {
        // 未命中在途表（迟到 / 重复 / 非本会话）：不写 RSP、不通知、不改会话/配置。
        SPDLOG_WARN(
            "td password update rsp ignored | reason=unmatched_in_flight account={} "
            "password_type={} ctp_request_id={}",
            account_id_, expected_password_type, ctp_request_id);
        return;
    }
    PendingPasswordUpdate pending = std::move(it->second);
    password_pending_.erase(it);
    if (pending.password_type != expected_password_type) {
        SPDLOG_WARN(
            "td password update rsp ignored | reason=password_type_mismatch account={} "
            "expected_type={} ctp_request_id={}",
            account_id_, expected_password_type, ctp_request_id);
        return;
    }
    if (pending.generation != generation_) {
        SPDLOG_WARN(
            "td password update rsp ignored | reason=stale_generation account={} "
            "password_type={} ctp_request_id={}",
            account_id_, expected_password_type, ctp_request_id);
        return;
    }
    const int error_id = (rsp_info && rsp_info->ErrorID != 0) ? rsp_info->ErrorID : 0;
    const std::string error_msg = (error_id != 0 && rsp_info)
                                      ? dztrader::to_utf8_from_gbk(rsp_info->ErrorMsg)
                                      : std::string();
    handle_password_update_result(pending, error_id, error_msg);
}

// === OnRspError 资金在途收口（#931/#932/#934：命中在途表即消费并返回 true） ===

bool FundOperations::handle_bank_balance_rsp_error(
    int ctp_request_id, const std::optional<CThostFtdcRspInfoField>& rsp_info) {
    query_dirty_ = QueryDirtyFlags{};
    // #934: 银行余额查询在途错误收口（OnRspError 按 nRequestID 命中在途表）。
    const auto bank_it = bank_balance_pending_.find(ctp_request_id);
    if (bank_it == bank_balance_pending_.end()) {
        return false;
    }
    PendingBankBalance pending = std::move(bank_it->second);
    bank_balance_pending_.erase(bank_it);
    cancel_bank_balance_timer();
    if (pending.generation != generation_) {
        SPDLOG_WARN(
            "td bank balance error ignored | reason=stale_generation account={} "
            "request_id={} ctp_request_id={}",
            account_id_, pending.platform_request_id, ctp_request_id);
        return true;
    }
    const int error_id = (rsp_info && rsp_info->ErrorID != 0) ? rsp_info->ErrorID : 1;
    const std::string error_msg = redact_transfer_secrets(
        rsp_info ? dztrader::to_utf8_from_gbk(rsp_info->ErrorMsg) : std::string(),
        pending.bank_password, pending.future_password);
    if (bank_balance_result_is_duplicate(pending.platform_request_id, pending.bank_id,
                                         pending.bank_account, error_id, std::nullopt, std::nullopt,
                                         -1)) {
        SPDLOG_INFO("td bank balance error duplicated | account={} request_id={} error_id={}",
                    account_id_, pending.platform_request_id, error_id);
        return true;
    }
    SPDLOG_WARN(
        "td bank balance error response | account={} request_id={} ctp_request_id={} "
        "error_id={}",
        account_id_, pending.platform_request_id, ctp_request_id, error_id);
    emit_bank_balance_rsp(pending.platform_request_id, pending.bank_id, pending.bank_account,
                          pending.currency_id, error_id, error_msg, std::nullopt, std::nullopt, -1);
    return true;
}

bool FundOperations::handle_transfer_rsp_error(
    int ctp_request_id, const std::optional<CThostFtdcRspInfoField>& rsp_info) {
    query_dirty_ = QueryDirtyFlags{};
    // #932: 出入金在途错误收口（OnRspError 按 nRequestID 命中在途表）。
    const auto transfer_it = transfer_pending_.find(ctp_request_id);
    if (transfer_it == transfer_pending_.end()) {
        return false;
    }
    PendingTransfer pending = std::move(transfer_it->second);
    transfer_pending_.erase(transfer_it);
    if (pending.generation != generation_) {
        SPDLOG_WARN(
            "td transfer error ignored | reason=stale_generation account={} trade_code={} "
            "request_id={} ctp_request_id={}",
            account_id_, pending.trade_code, pending.platform_request_id, ctp_request_id);
        return true;
    }
    const int error_id = (rsp_info && rsp_info->ErrorID != 0) ? rsp_info->ErrorID : 1;
    const std::string error_msg = redact_transfer_secrets(
        rsp_info ? dztrader::to_utf8_from_gbk(rsp_info->ErrorMsg) : std::string(),
        pending.bank_password, pending.future_password);
    if (transfer_result_is_duplicate(pending.platform_request_id, pending.trade_code,
                                     pending.trade_amount, error_id, "", 0)) {
        SPDLOG_INFO(
            "td transfer error duplicated | account={} trade_code={} request_id={} "
            "error_id={}",
            account_id_, pending.trade_code, pending.platform_request_id, error_id);
        return true;
    }
    SPDLOG_WARN(
        "td transfer error response | account={} trade_code={} request_id={} "
        "ctp_request_id={} error_id={}",
        account_id_, pending.trade_code, pending.platform_request_id, ctp_request_id, error_id);
    emit_transfer_failure(pending.platform_request_id, pending.trade_code, pending.trade_amount,
                          error_id, error_msg);
    return true;
}

bool FundOperations::handle_password_update_rsp_error(
    int ctp_request_id, const std::optional<CThostFtdcRspInfoField>& rsp_info) {
    query_dirty_ = QueryDirtyFlags{};
    // #931: 改密在途错误收口（不受查询代际守卫影响 —— 改密可在无查询在途的 Ready 态发起）。
    const auto password_it = password_pending_.find(ctp_request_id);
    if (password_it == password_pending_.end()) {
        return false;
    }
    PendingPasswordUpdate pending = std::move(password_it->second);
    password_pending_.erase(password_it);
    if (pending.generation != generation_) {
        SPDLOG_WARN(
            "td password update error ignored | reason=stale_generation account={} "
            "password_type={} request_id={} ctp_request_id={}",
            account_id_, pending.password_type, pending.platform_request_id, ctp_request_id);
        return true;
    }
    const int error_id = (rsp_info && rsp_info->ErrorID != 0) ? rsp_info->ErrorID : 1;
    const std::string error_msg =
        rsp_info ? dztrader::to_utf8_from_gbk(rsp_info->ErrorMsg) : std::string();
    SPDLOG_WARN(
        "td password update error response | account={} password_type={} request_id={} "
        "ctp_request_id={} error_id={}",
        account_id_, pending.password_type, pending.platform_request_id, ctp_request_id, error_id);
    handle_password_update_result(pending, error_id, error_msg);
    return true;
}

}  // namespace dztrader::ctp
