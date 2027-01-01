#include "td/td_query_channel.h"

#include <chrono>
#include <exception>
#include <utility>

#include <spdlog/spdlog.h>

#include <dztrader/core/string_util.h>

namespace dztrader::ctp {

QueryChannel::QueryChannel(Dependencies deps)
    : account_id_(deps.account_id),
      broker_id_(deps.broker_id),
      api_(deps.api),
      timer_queue_(deps.timer_queue),
      request_id_(deps.request_id),
      generation_(deps.generation),
      alive_token_(deps.alive_token),
      state_machine_(deps.state_machine),
      notify_(deps.notify),
      lane_(pacer_) {}

void QueryChannel::set_min_interval(std::chrono::milliseconds interval) {
    pacer_.set_min_gap(interval);
}

void QueryChannel::set_query_clock(QueryClockFn clock) { query_clock_ = std::move(clock); }

QueryPacer::TimePoint QueryChannel::query_now() const {
    return query_clock_ ? query_clock_() : QueryPacer::Clock::now();
}

bool QueryChannel::defer_query_if_pacer_busy(const std::function<void()>& retry,
                                             std::string_view query_name) {
    // ADR 0055 决策 1: 所有 ReqQry* 共用「在途 1 笔 + 最小发送间隔」。pacer 拒绝立即发送时
    // 用绝对时间定时器延后到最早合法时刻（TimerQueue，无轮询 / 无 sleep）。
    const auto now = query_now();
    if (pacer_.can_issue(now)) {
        return false;
    }
    auto eligible = pacer_.next_eligible(now);
    if (eligible == QueryPacer::TimePoint::max()) {
        // 登录链自身串行、理论上不会在在途时再次进入发送点；防御性按最小间隔重排，
        // 重排次数受响应/超时收口约束（不会无限自旋）。
        SPDLOG_WARN("td query send deferred while in flight | account={} query={}", account_id_,
                    query_name);
        eligible = now + pacer_.min_gap();
    }
    auto delay = std::chrono::duration_cast<std::chrono::milliseconds>(eligible - now);
    if (delay <= std::chrono::milliseconds(0)) {
        delay = std::chrono::milliseconds(1);
    }
    const uint64_t gen = generation_;
    std::weak_ptr<void> weak = alive_token_;
    // TimerQueue 进程级共享（一进程多账户）且 tag 唯一：tag 必须包含 account_id，
    // 否则双账户同名查询延后时后调度者会替换前调度者的定时器，前者可能永久卡住。
    // 仍用可替换定时器：同账户同名查询重复进入发送点时重排替换而不是叠加（范围 4）。
    timer_queue_.schedule_after_replace(
        "td_qry_defer_" + account_id_ + "_" + std::string(query_name), delay,
        [account_id = account_id_, generation = &generation_, weak, gen, retry,
         name = std::string(query_name)]() {
            if (weak.expired()) return;
            if (gen != *generation) return;
            SPDLOG_DEBUG("td query send deferred | account={} query={}", account_id, name);
            retry();
        });
    SPDLOG_DEBUG("td query waiting for flow control gap | account={} query={} delay_ms={}",
                 account_id_, query_name, delay.count());
    return true;
}

int QueryChannel::send_instrument_query() {
    // 终检发现 1: 发起时快照代际, 响应侧校验 (陈旧响应丢弃)
    query_gen_ = generation_;
    CThostFtdcQryInstrumentField qry{};
    // InstrumentID 留空: 查询所有合约
    instrument_query_request_id_ = ++request_id_;
    const int ret = api_->ReqQryInstrument(&qry, instrument_query_request_id_);
    if (ret != 0) {
        pacer_.note_done();
        instrument_query_request_id_ = 0;
        return ret;
    }
    pacer_.note_sent(query_now());
    return 0;
}

int QueryChannel::send_position_query() {
    // 终检发现 1: 发起时快照代际, 响应侧校验 (陈旧响应丢弃)
    query_gen_ = generation_;
    CThostFtdcQryInvestorPositionField qry{};
    position_query_request_id_ = ++request_id_;
    const int ret = api_->ReqQryInvestorPosition(&qry, position_query_request_id_);
    if (ret != 0) {
        // -1 / -2 / -3 都算一次失败; -3 流控同样计入重试预算 (ADR 0049 决策 3).
        // 在途号保留到下一次发起 / 通道复位（与拆分前一致）。
        return ret;
    }
    pacer_.note_sent(query_now());
    return 0;
}

int QueryChannel::send_position_detail_query() {
    // 登录基准持仓聚合查询成功后发起：逐笔开仓批次（空过滤 = 当前账户全部持仓明细）。
    query_gen_ = generation_;
    CThostFtdcQryInvestorPositionDetailField qry{};
    position_detail_query_request_id_ = ++request_id_;
    const int ret = api_->ReqQryInvestorPositionDetail(&qry, position_detail_query_request_id_);
    if (ret != 0) {
        // 与聚合查询同口径：在途号保留到下一次发起 / 通道复位，由调用方降级收口。
        return ret;
    }
    pacer_.note_sent(query_now());
    return 0;
}

int QueryChannel::send_login_trading_account_query() {
    // 终检发现 1: 发起时快照代际, 响应侧校验 (陈旧响应丢弃)
    query_gen_ = generation_;
    CThostFtdcQryTradingAccountField qry{};
    account_query_request_id_ = ++request_id_;
    const int ret = api_->ReqQryTradingAccount(&qry, account_query_request_id_);
    if (ret != 0) {
        pacer_.note_done();
        account_query_request_id_ = 0;
        return ret;
    }
    pacer_.note_sent(query_now());
    return 0;
}

int QueryChannel::send_settlement_query() {
    // TradingDay 留空 = 查询柜台**当前交易日**的结算单; 落库日期取响应里的
    // SettlementInfo.TradingDay（issue #739 的真机验证项）。
    query_gen_ = generation_;
    CThostFtdcQrySettlementInfoField qry{};
    settlement_query_request_id_ = ++request_id_;
    const int ret = api_->ReqQrySettlementInfo(&qry, settlement_query_request_id_);
    if (ret != 0) {
        settlement_query_request_id_ = 0;
        return ret;
    }
    pacer_.note_sent(query_now());
    return 0;
}

void QueryChannel::finish_instrument_query() noexcept {
    pacer_.note_done();
    instrument_query_request_id_ = 0;
}

void QueryChannel::finish_login_account_query() noexcept {
    pacer_.note_done();
    account_query_request_id_ = 0;
}

void QueryChannel::finish_settlement_query() noexcept {
    pacer_.note_done();
    settlement_query_request_id_ = 0;
}

void QueryChannel::note_position_query_done() noexcept { pacer_.note_done(); }

void QueryChannel::note_position_detail_query_done() noexcept { pacer_.note_done(); }

bool QueryChannel::matches_runtime_request(QueryKind kind, int request_id) const noexcept {
    if (kind == QueryKind::TransferSerial) {
        return runtime_transfer_serial_request_id_ != 0 &&
               request_id == runtime_transfer_serial_request_id_;
    }
    return runtime_account_request_id_ != 0 && request_id == runtime_account_request_id_;
}

bool QueryChannel::matches_login_account_request(int request_id) const noexcept {
    return account_query_request_id_ != 0 && request_id == account_query_request_id_;
}

void QueryChannel::finish_runtime_request(QueryKind kind) noexcept {
    if (kind == QueryKind::TransferSerial) {
        cancel_runtime_transfer_serial_query_timeout();
        runtime_transfer_serial_request_id_ = 0;
        return;
    }
    cancel_runtime_query_timeout();
    runtime_account_request_id_ = 0;
}

void QueryChannel::note_runtime_response(QueryKind kind) {
    lane_.note_response(query_now(), kind);
    // 发送后到达的事件（pending）在收口后补一笔（不丢）。
    schedule_query_lane_pump();
}

void QueryChannel::note_runtime_failure(QueryKind kind) {
    lane_.note_failure(query_now(), kind);
    handle_runtime_query_failure(kind);
}

void QueryChannel::abandon_runtime_query(QueryKind kind) {
    finish_runtime_request(kind);
    if (query_lane_timer_id_ != 0) {
        timer_queue_.cancel(query_lane_timer_id_);
        query_lane_timer_id_ = 0;
        query_lane_timer_deadline_ = QueryPacer::TimePoint{};
    }
    lane_.reset();
}

bool QueryChannel::mark_fund_refresh_dirty() {
    // 只有账户 Ready 后的回报才触发刷新：登录缓冲 / 重放 / 未就绪阶段的事件不置脏
    // （重放本身处于 LoadingInstruments，本守卫已覆盖）。
    if (state_machine_.state() != TdState::Ready) {
        return false;
    }
    lane_.mark_dirty(QueryKind::TradingAccount);
    schedule_query_lane_pump();
    return true;
}

bool QueryChannel::mark_transfer_serials_dirty() {
    // 与资金刷新同构：仅 Ready 后的事件/首查触发；未就绪阶段不置脏。
    if (state_machine_.state() != TdState::Ready) {
        return false;
    }
    lane_.mark_dirty(QueryKind::TransferSerial);
    schedule_query_lane_pump();
    return true;
}

void QueryChannel::schedule_query_lane_pump() {
    if (state_machine_.state() != TdState::Ready || lane_.in_flight()) {
        return;  // 在途时由响应收口驱动；离开 Ready 不排定时器
    }
    const auto now = query_now();
    const auto wake = lane_.next_wake(now);
    if (!wake.has_value()) {
        if (query_lane_timer_id_ != 0) {
            timer_queue_.cancel(query_lane_timer_id_);
            query_lane_timer_id_ = 0;
            query_lane_timer_deadline_ = QueryPacer::TimePoint{};
        }
        return;
    }
    // 绝对时间唤醒（tag 去重）；已有定时器且目标时刻不晚于所需时刻时保持不动：
    // 回报热路径上每笔事件都重排定时器是纯开销（同窗口 wake 不变）。
    if (query_lane_timer_id_ != 0 && *wake >= query_lane_timer_deadline_) {
        return;
    }
    const auto delay = *wake > now ? *wake - now : QueryPacer::Duration{0};
    query_lane_timer_deadline_ = *wake;
    const uint64_t gen = generation_;
    std::weak_ptr<void> weak = alive_token_;
    query_lane_timer_id_ = timer_queue_.schedule_after_replace(
        "td_qry_lane_" + account_id_, delay, [this, weak, gen]() {
            if (weak.expired() || gen != generation_) return;
            pump_query_lane();
        });
}

void QueryChannel::pump_query_lane() {
    query_lane_timer_id_ = 0;
    query_lane_timer_deadline_ = QueryPacer::TimePoint{};
    if (state_machine_.state() != TdState::Ready || lane_.in_flight()) {
        return;
    }
    const auto now = query_now();
    const auto kind = lane_.take_ready(now);
    if (!kind.has_value()) {
        schedule_query_lane_pump();  // 退避/间隔未到：按下次合法时刻唤醒
        return;
    }
    switch (*kind) {
        case QueryKind::TradingAccount:
            send_runtime_trading_account(*kind, now);
            return;
        case QueryKind::TransferSerial:
            send_runtime_transfer_serial(*kind, now);
            return;
    }
}

void QueryChannel::send_runtime_trading_account(QueryKind kind, QueryPacer::TimePoint now) {
    CThostFtdcQryTradingAccountField qry{};
    const int request_id = ++request_id_;
    int ret = 0;
    if (api_ != nullptr) {
        ret = api_->ReqQryTradingAccount(&qry, request_id);
    } else {
        ret = -1;
    }
    if (ret != 0) {
        SPDLOG_WARN("td runtime fund query send failed | account={} request_id={} ret={}",
                    account_id_, request_id, ret);
        lane_.note_send_failure(now, kind);
        handle_runtime_query_failure(kind);
        return;
    }
    runtime_account_request_id_ = request_id;
    lane_.note_sent(now, kind);
    cancel_runtime_query_timeout();
    // 超时兜底（10s）：响应丢失时结束在途并进入退避，不悬挂到下一个事件。
    constexpr auto kTimeout = std::chrono::seconds(10);
    const uint64_t gen = generation_;
    std::weak_ptr<void> weak = alive_token_;
    runtime_account_timeout_timer_id_ =
        timer_queue_.schedule_after(kTimeout, [this, weak, gen, request_id, kind]() {
            if (weak.expired() || gen != generation_) return;
            on_runtime_query_timeout(request_id, kind);
        });
}

void QueryChannel::send_runtime_transfer_serial(QueryKind kind, QueryPacer::TimePoint now) {
    // 不按日期/银行/币种过滤：整账户转账流水（设计 §2）。
    CThostFtdcQryTransferSerialField qry{};
    copy_string(qry.BrokerID, broker_id_.c_str(), true);
    copy_string(qry.AccountID, account_id_.c_str(), true);
    const int request_id = ++request_id_;
    int ret = 0;
    if (api_ != nullptr) {
        ret = api_->ReqQryTransferSerial(&qry, request_id);
    } else {
        ret = -1;
    }
    if (ret != 0) {
        SPDLOG_WARN(
            "td runtime transfer serial query send failed | account={} request_id={} ret={}",
            account_id_, request_id, ret);
        lane_.note_send_failure(now, kind);
        handle_runtime_query_failure(kind);
        return;
    }
    runtime_transfer_serial_request_id_ = request_id;
    lane_.note_sent(now, kind);
    cancel_runtime_transfer_serial_query_timeout();
    // 超时兜底（10s）：响应丢失时结束在途并进入退避，不悬挂到下一个事件。
    constexpr auto kTimeout = std::chrono::seconds(10);
    const uint64_t gen = generation_;
    std::weak_ptr<void> weak = alive_token_;
    runtime_transfer_serial_timeout_timer_id_ =
        timer_queue_.schedule_after(kTimeout, [this, weak, gen, request_id, kind]() {
            if (weak.expired() || gen != generation_) return;
            on_runtime_query_timeout(request_id, kind);
        });
}

void QueryChannel::on_runtime_query_timeout(int request_id, QueryKind kind) {
    if (kind == QueryKind::TransferSerial) {
        if (runtime_transfer_serial_request_id_ != request_id) return;  // 迟到超时
        SPDLOG_WARN("td runtime transfer serial query timeout | account={} request_id={}",
                    account_id_, request_id);
        cancel_runtime_transfer_serial_query_timeout();
        runtime_transfer_serial_request_id_ = 0;
        lane_.note_failure(query_now(), kind);
        handle_runtime_query_failure(kind);
        return;
    }
    if (runtime_account_request_id_ != request_id) return;  // 迟到超时（已收口/已复位）
    SPDLOG_WARN("td runtime fund query timeout | account={} request_id={}", account_id_,
                request_id);
    cancel_runtime_query_timeout();
    runtime_account_request_id_ = 0;
    lane_.note_failure(query_now(), kind);
    handle_runtime_query_failure(kind);
}

void QueryChannel::handle_runtime_query_failure(QueryKind kind) {
    if (kind == QueryKind::TransferSerial) {
        if (lane_.exhausted(kind)) {
            lane_.clear_exhausted(kind);
            SPDLOG_WARN("td runtime transfer serial query retries exhausted | account={}",
                        account_id_);
            // 先排定时器再通知：通知回调异常不得让通道停在「有退避但无唤醒」的半状态。
            schedule_query_lane_pump();
            notify_runtime_transfer_serial_failure();
            return;
        }
        schedule_query_lane_pump();
        return;
    }
    if (lane_.exhausted(kind)) {
        lane_.clear_exhausted(kind);
        SPDLOG_WARN("td runtime fund refresh retries exhausted | account={}", account_id_);
        // 先排定时器再通知：通知回调异常不得让通道停在「有退避但无唤醒」的半状态。
        schedule_query_lane_pump();
        notify_runtime_fund_failure();
        return;
    }
    schedule_query_lane_pump();
}

void QueryChannel::notify_runtime_fund_failure() {
    const int64_t now_s =
        std::chrono::duration_cast<std::chrono::seconds>(query_now().time_since_epoch()).count();
    constexpr int64_t kNotifyWindowS = 300;
    if (runtime_failure_notify_last_s_ >= 0 &&
        now_s - runtime_failure_notify_last_s_ < kNotifyWindowS) {
        SPDLOG_DEBUG("td runtime fund refresh notify rate limited | account={}", account_id_);
        return;
    }
    runtime_failure_notify_last_s_ = now_s;
    if (!notify_) return;
    try {
        notify_(dztrader::NotifyLevel::Error,
                "资金刷新失败：柜台查询连续失败，本轮刷新暂停；下一笔委托/成交会再次触发，"
                "持续失败请检查柜台连接。",
                /*popup=*/false);
    } catch (const std::exception& e) {
        // 通知是辅助通道：失败只记日志，不得让主循环 / 定时器回调抛出。
        SPDLOG_ERROR("td runtime fund failure notify failed | account={} error=\"{}\"", account_id_,
                     e.what());
    } catch (...) {
        SPDLOG_ERROR("td runtime fund failure notify failed | account={} error=\"unknown\"",
                     account_id_);
    }
}

void QueryChannel::notify_runtime_transfer_serial_failure() {
    const int64_t now_s =
        std::chrono::duration_cast<std::chrono::seconds>(query_now().time_since_epoch()).count();
    constexpr int64_t kNotifyWindowS = 300;
    if (runtime_transfer_serial_failure_notify_last_s_ >= 0 &&
        now_s - runtime_transfer_serial_failure_notify_last_s_ < kNotifyWindowS) {
        SPDLOG_DEBUG("td runtime transfer serial notify rate limited | account={}", account_id_);
        return;
    }
    runtime_transfer_serial_failure_notify_last_s_ = now_s;
    if (!notify_) return;
    try {
        notify_(dztrader::NotifyLevel::Error,
                "转账流水查询失败：柜台查询连续失败，本轮查询暂停；下一笔出入金事件会再次触发，"
                "持续失败请检查柜台连接。",
                /*popup=*/false);
    } catch (const std::exception& e) {
        // 通知是辅助通道：失败只记日志，不得让主循环 / 定时器回调抛出。
        SPDLOG_ERROR("td runtime transfer serial failure notify failed | account={} error=\"{}\"",
                     account_id_, e.what());
    } catch (...) {
        SPDLOG_ERROR(
            "td runtime transfer serial failure notify failed | account={} error=\"unknown\"",
            account_id_);
    }
}

void QueryChannel::cancel_runtime_query_timeout() {
    if (runtime_account_timeout_timer_id_ != 0) {
        timer_queue_.cancel(runtime_account_timeout_timer_id_);
        runtime_account_timeout_timer_id_ = 0;
    }
}

void QueryChannel::cancel_runtime_transfer_serial_query_timeout() {
    if (runtime_transfer_serial_timeout_timer_id_ != 0) {
        timer_queue_.cancel(runtime_transfer_serial_timeout_timer_id_);
        runtime_transfer_serial_timeout_timer_id_ = 0;
    }
}

void QueryChannel::expire_runtime_query_timeout_for_test() {
    // 生产路径由 TimerQueue 在 10s 后回调；测试直接注入同一收口逻辑（不 sleep）。
    if (runtime_account_request_id_ == 0) return;
    on_runtime_query_timeout(runtime_account_request_id_, QueryKind::TradingAccount);
}

void QueryChannel::expire_transfer_serial_query_timeout_for_test() {
    if (runtime_transfer_serial_request_id_ == 0) return;
    on_runtime_query_timeout(runtime_transfer_serial_request_id_, QueryKind::TransferSerial);
}

void QueryChannel::reset() {
    cancel_runtime_query_timeout();
    cancel_runtime_transfer_serial_query_timeout();
    if (query_lane_timer_id_ != 0) {
        timer_queue_.cancel(query_lane_timer_id_);
        query_lane_timer_id_ = 0;
        query_lane_timer_deadline_ = QueryPacer::TimePoint{};
    }
    pacer_.reset();
    lane_.reset();
    instrument_query_request_id_ = 0;
    account_query_request_id_ = 0;
    runtime_account_request_id_ = 0;
    runtime_transfer_serial_request_id_ = 0;
    // #739: 结算单查询属于同一条查询通道, 复位时一并作废在途 id。
    settlement_query_request_id_ = 0;
    // ADR 0092 Amend: 持仓明细查询同属登录链查询通道, 复位时作废在途 id。
    position_detail_query_request_id_ = 0;
}

}  // namespace dztrader::ctp
