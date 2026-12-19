#include "td/td_account_session.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <format>
#include <optional>
#include <string_view>
#include <unordered_set>
#include <utility>

#include <magic_enum/magic_enum.hpp>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/encoding.h>
#include <dztrader/core/string_util.h>
#include <dztrader/data_type.h>
#include <dztrader/date_time/date.h>
#include <dztrader/marketstore/instruments.h>
#include <dztrader/order_status.h>
#include <dztrader/platform/frame_codec.h>
#include <dztrader/platform/risk_reject.h>
#include <dztrader/platform/td_account_ops.h>
#include <dztrader/struct.h>

#include "td/td_api_pure.h"  // td_is_login_lockout_error (#808: 锁号三码命中时改「已停止自动重试」)
#include "td/td_order_plan.h"
#include "td/td_persist_records.h"
#include "td/td_position.h"

namespace dztrader::ctp {

namespace {

/// epoch 毫秒 (合约记录 updated_at 推进用).
int64_t epoch_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

/// 合规阈值越限的用户可读文案（#585 / ADR 0070 决策 8）：只进 `NOTIFY_UI` 弹窗，
/// 日志用机读 `metric=` 名另记一行（`check_log_format` 要求 prose 全英文）。
std::string compliance_alert_message(const ComplianceAlert& alert) {
    switch (alert.metric) {
        case ComplianceMetric::OrderCount:
            return std::format("报单笔数已达阈值：当前 {} 笔，阈值 {} 笔", alert.current,
                               alert.threshold);
        case ComplianceMetric::OrderCancelCount:
            return std::format("报撤单笔数已达阈值：当前 {} 笔，阈值 {} 笔", alert.current,
                               alert.threshold);
        case ComplianceMetric::DuplicateCount:
            return std::format("重复报单笔数已达阈值：当前 {} 笔，阈值 {} 笔", alert.current,
                               alert.threshold);
    }
    return {};
}

/// 拒单路径 (on_rsp_order_insert / on_err_rtn_order_insert) 的输入枚举映射.
/// 未知的开平/价格类型/方向一律落成对应的 UNKNOWN 并登记到 `unknown`: 这两条路径构造的是
/// 本地拒单回报, 把不认识的值兜成 Open/Limit/Sell 会让下游看到一张「正常」的委托——
/// 方向猜错还会让净敞口符号反向 (issue #367 方案 §二). 由调用方随后统一上报.
void map_input_order_enums(const CThostFtdcInputOrderField& in,
                           OrderRecord& rec,
                           UnknownEnumSink& unknown) {
    switch (in.CombOffsetFlag[0]) {
        case THOST_FTDC_OF_Open:
            rec.base.position_effect = DZ_POSITION_EFFECT_OPEN;
            break;
        case THOST_FTDC_OF_Close:
            rec.base.position_effect = DZ_POSITION_EFFECT_CLOSE;
            break;
        case THOST_FTDC_OF_CloseToday:
            rec.base.position_effect = DZ_POSITION_EFFECT_CLOSE_TODAY;
            break;
        case THOST_FTDC_OF_CloseYesterday:
            rec.base.position_effect = DZ_POSITION_EFFECT_CLOSE_YESTDAY;
            break;
        default:
            unknown.add(kUnknownCategoryPositionEffect, in.CombOffsetFlag[0]);
            rec.base.position_effect = DZ_POSITION_EFFECT_UNKNOWN;
            break;
    }
    switch (in.OrderPriceType) {
        case THOST_FTDC_OPT_AnyPrice:
            rec.base.price_type = DZ_PRICE_MARKET;
            break;
        case THOST_FTDC_OPT_LimitPrice:
            rec.base.price_type = DZ_PRICE_LIMIT;
            break;
        default:
            unknown.add(kUnknownCategoryPriceType, in.OrderPriceType);
            rec.base.price_type = DZ_PRICE_UNKNOWN;
            break;
    }
    switch (in.Direction) {
        case THOST_FTDC_D_Buy:
            rec.base.direction = DZ_DIRECTION_LONG;
            break;
        case THOST_FTDC_D_Sell:
            rec.base.direction = DZ_DIRECTION_SHORT;
            break;
        default:
            unknown.add(kUnknownCategoryDirection, in.Direction);
            rec.base.direction = DZ_DIRECTION_UNKNOWN;
            break;
    }
}

/// 构造 ORDER_REPORT / ReportFilter 的父单骨架种子（`place_order` 阶段辅助，#968）。
/// 只写父单字段；`trading_day` 为 0 时交易日落空（与既有行为一致）。
void fill_parent_seed_record(OrderRecord& out,
                             const DzOrderReq& req,
                             const std::string& exchange_id,
                             int32_t trading_day) {
    out.base.order_id = req.order_id;
    copy_string(out.base.strategy_id, req.strategy_id, true);
    copy_string(out.base.account_id, req.account_id, true);
    copy_string(out.base.instrument_id, req.instrument_id, true);
    copy_string(out.base.exchange_id, exchange_id.c_str(), true);
    out.base.direction = req.direction;
    out.base.position_effect = req.position_effect;
    out.base.price_type = req.price_type;
    out.base.price = req.price;
    out.base.volume = req.volume;
    out.base.volume_traded = 0;
    out.base.status = DZ_ORDER_SUBMITTING;
    out.base.date = trading_day;
    out.base.time = 0;
    if (trading_day > 0) {
        dztrader::Date d{trading_day};
        auto* end = std::format_to_n(out.trading_day, sizeof(out.trading_day) - 1,
                                     "{:04d}{:02d}{:02d}", d.year(), d.month(), d.day())
                        .out;
        *end = '\0';
    }
}

}  // namespace

AccountSession::AccountSession(std::string account_id,
                               shm::OrderIdMeta& order_id_meta,
                               shm::MultiWriter& event_writer,
                               PersistWriters persist_writers,
                               const MpmcQueuePtr& event_queue,
                               dztrader::core::TimerQueue& timer_queue,
                               std::function<void(DzAccountState)> account_state_cb,
                               AccountSeqAllocator* seq_allocator,
                               AccountNotifyFn notify,
                               TraderApiFactory api_factory)
    : account_id_(std::move(account_id)),
      order_id_meta_(order_id_meta),
      event_writer_(event_writer),
      persist_writers_(persist_writers),
      event_queue_(event_queue),
      timer_queue_(timer_queue),
      account_state_cb_(std::move(account_state_cb)),
      notify_(std::move(notify)),
      api_factory_(std::move(api_factory)),
      seq_allocator_(seq_allocator),
      query_lane_(query_pacer_) {
    if (!event_queue_) {
        throw std::runtime_error("account session init failed | reason=event_queue_null");
    }
    // 重放过滤器基准在登录日装载时建立 (ADR 0045 决策 5); 登录前保持空基准.
    report_filter_ = std::make_unique<ReportFilter>(account_id_);
    // ADR 0085 决策 2: 工厂缝 —— 非空工厂在构造期即创建 API (测试不调用 open() 也能走
    // 真实出站调用点); 空工厂保持生产现状 (构造期不创建, 由 open() 创建). 工厂返回空指针
    // 按创建失败抛错, **不回退**真实 CreateFtdcTraderApi (回退会掩盖假 CTP 库装配错误).
    if (api_factory_) {
        api_ = create_trader_api(/*flow_dir=*/"");
    }
}

AccountSession::~AccountSession() {
    try {
        // 析构 = 进程关闭清理，不是用户登出：不发「已登出」通知（ADR 0080 决策 5）。
        disconnect(/*notify_user=*/false);
    } catch (...) {
        // 析构不抛异常
    }
    // 兜底: disconnect 早退 (api_ 已空) 时也须让未跟踪定时器回调即刻失效.
    alive_token_.reset();
}

void AccountSession::set_account_display_name(std::string name) {
    account_display_name_ = std::move(name);
}

std::string AccountSession::display_name() const {
    // 口径见 account_display_name (ADR 0056 决策 3/4): 配置原值 → trim → 空回落 account_id。
    return account_display_name(account_id_, account_display_name_);
}

void AccountSession::set_query_min_interval(std::chrono::milliseconds interval) {
    query_pacer_.set_min_gap(interval);
}

bool AccountSession::defer_query_if_pacer_busy(const std::function<void()>& retry,
                                               std::string_view query_name) {
    // ADR 0055 决策 1: 所有 ReqQry* 共用「在途 1 笔 + 最小发送间隔」。pacer 拒绝立即发送时
    // 用绝对时间定时器延后到最早合法时刻（TimerQueue，无轮询 / 无 sleep）。
    const auto now = query_now();
    if (query_pacer_.can_issue(now)) {
        return false;
    }
    auto eligible = query_pacer_.next_eligible(now);
    if (eligible == QueryPacer::TimePoint::max()) {
        // 登录链自身串行、理论上不会在在途时再次进入发送点；防御性按最小间隔重排，
        // 重排次数受响应/超时收口约束（不会无限自旋）。
        SPDLOG_WARN("td query send deferred while in flight | account={} query={}", account_id_,
                    query_name);
        eligible = now + query_pacer_.min_gap();
    }
    auto delay = std::chrono::duration_cast<std::chrono::milliseconds>(eligible - now);
    if (delay <= std::chrono::milliseconds(0)) {
        delay = std::chrono::milliseconds(1);
    }
    const uint64_t gen = generation_;
    std::weak_ptr<void> weak = alive_token_;
    // TimerQueue 进程级共享（一进程多账户）且 tag 唯一：tag 必须包含 account_id_，
    // 否则双账户同名查询延后时后调度者会替换前调度者的定时器，前者可能永久卡住。
    // 仍用可替换定时器：同账户同名查询重复进入发送点时重排替换而不是叠加（范围 4）。
    timer_queue_.schedule_after_replace(
        "td_qry_defer_" + account_id_ + "_" + std::string(query_name), delay,
        [this, weak, gen, retry, name = std::string(query_name)]() {
            if (weak.expired()) return;
            if (gen != generation_) return;
            SPDLOG_DEBUG("td query send deferred | account={} query={}", account_id_, name);
            retry();
        });
    SPDLOG_DEBUG("td query waiting for flow control gap | account={} query={} delay_ms={}",
                 account_id_, query_name, delay.count());
    return true;
}

void AccountSession::note_query_sent() { query_pacer_.note_sent(query_now()); }

void AccountSession::note_query_done() { query_pacer_.note_done(); }

void AccountSession::reset_unknown_exchange_stats() noexcept {
    unknown_exchange_rows_ = 0;
    unknown_exchange_first_.clear();
}

// === 运行期资金刷新（ADR 0055 / #458） ===
void AccountSession::set_query_clock(QueryClockFn clock) { query_clock_ = std::move(clock); }

void AccountSession::request_settlement_confirm_for_test() { req_settlement_confirm(); }

QueryPacer::TimePoint AccountSession::query_now() const {
    return query_clock_ ? query_clock_() : QueryPacer::Clock::now();
}

void AccountSession::advance_login_chain_for_test(
    TdState target) {  // 测试夹具专用：从 Idle 逐条重放生产登录链的状态迁移，停在 target。
    // 纯状态机调用（不触网 / 不落库 / 不推帧）；迁移失败当场抛 —— 防止夹具与生产链漂移，
    // 也防止用例静默测到错误状态。
    const auto stop_at = [this, target](TdState reached) {
        if (state_machine_.state() != reached) {
            throw std::logic_error("advance_login_chain_for_test failed | reason=state_mismatch");
        }
        return reached == target;
    };
    state_machine_ = TdStateMachine{};
    state_machine_.on_connect();
    // #495: 停在 Connecting —— 前置连接超时用例的摆位点 (超时只在 Connecting 有效)。
    if (stop_at(TdState::Connecting)) return;
    state_machine_.on_front_connected();
    if (stop_at(TdState::Connected)) return;
    state_machine_.on_req_authenticate();
    if (stop_at(TdState::Authenticating)) return;
    state_machine_.on_authenticate_success();
    // #495: 认证通过但尚未发起登录 —— 登录失败用例的摆位点 (要验「不回退到 Authenticated」,
    // 必须先真的走过 Authenticated)。
    if (stop_at(TdState::Authenticated)) return;
    state_machine_.on_req_login();
    state_machine_.on_login_success(
        "test", trading_day_ > 0 ? format_day_text(trading_day_) : std::string(), "09:00:00");
    if (stop_at(TdState::LoggedIn)) return;
    state_machine_.on_req_settlement_confirm();
    if (stop_at(TdState::Confirming)) return;
    state_machine_.on_settlement_confirmed();
    if (stop_at(TdState::LoadingInstruments)) return;
    // #739: 登录收尾最后一段 —— 结算单查询段 (9/10)。停在 QueryingSettlement 可供
    // 「查询失败仍到 Ready」类用例摆位; Ready 目标必须走完收口迁移。
    state_machine_.on_req_settlement_query();
    if (stop_at(TdState::QueryingSettlement)) return;
    state_machine_.on_settlement_query_done();
    if (!stop_at(TdState::Ready)) {
        throw std::logic_error("advance_login_chain_for_test failed | reason=unsupported_target");
    }
}

void AccountSession::set_trading_rules(std::shared_ptr<const TradingRulesSnapshot> snapshot) {
    // 双缓冲：新快照接管，旧快照降为 retired 再保留一代（见头文件的悬垂说明）。
    retired_rules_snapshot_ = std::move(rules_snapshot_);
    rules_snapshot_ = std::move(snapshot);
    rebuild_instrument_rules();
}

void AccountSession::set_compliance_config(bool risk_enabled,
                                           const ComplianceThresholds& thresholds) {
    // 配置变化可能让当前计数瞬间达到阈值（关→开 / 阈值下调）：告警如实弹出（ADR 0070
    // Consequences「打开瞬间可能立刻弹一次已达阈值」）。
    emit_compliance_alerts(compliance_.set_config(risk_enabled, thresholds));
}

void AccountSession::emit_compliance_alerts(const std::vector<ComplianceAlert>& alerts) {
    for (const ComplianceAlert& alert : alerts) {
        // 日志 prose 全英文、k=v 形态；用户可读文案只进通知通道（ADR 0070 决策 8）。
        SPDLOG_WARN(
            "td compliance threshold reached | account={} metric={} current={} threshold={}",
            account_id_, compliance_metric_name(alert.metric), alert.current, alert.threshold);
        if (!notify_) {
            continue;  // 未注入（测试 / 无 UI）：计数与日志仍在，仅少一条弹窗
        }
        try {
            notify_(DZ_NOTIFY_WARN, compliance_alert_message(alert), /*popup=*/true);
        } catch (const std::exception& e) {
            SPDLOG_ERROR("td compliance alert notify failed | account={} error=\"{}\"", account_id_,
                         e.what());
        } catch (...) {
            SPDLOG_ERROR("td compliance alert notify failed | account={} error=unknown_exception",
                         account_id_);
        }
    }
}

void AccountSession::rebuild_instrument_rules() {
    // 整表重挂：每个合约按当前快照重新解析（品种层用 ProductID、合约层用 InstrumentID）。
    // 同一份规则由快照内部 arena 按内容去重，因此这里只会产出少量不同指针 —— 「换规则 =
    // 换指针」，已生成的块本身从不修改。
    for (auto& [instrument_id, brief] : instrument_exchange_map_) {
        if (rules_snapshot_ == nullptr) {
            brief.resolved_rules = nullptr;
            continue;
        }
        brief.resolved_rules = rules_snapshot_->resolve(brief.product_code, instrument_id);
    }
}

void AccountSession::enter_ready_for_test(bool position_ok) {
    advance_login_chain_for_test(TdState::Ready);
    position_query_ok_ = position_ok;
    position_baseline_ready_ = position_ok;
}

void AccountSession::reset_query_channel() {
    cancel_runtime_query_timeout();
    cancel_runtime_transfer_serial_query_timeout();
    if (query_lane_timer_id_ != 0) {
        timer_queue_.cancel(query_lane_timer_id_);
        query_lane_timer_id_ = 0;
        query_lane_timer_deadline_ = QueryPacer::TimePoint{};
    }
    query_pacer_.reset();
    query_lane_.reset();
    instrument_query_request_id_ = 0;
    account_query_request_id_ = 0;
    runtime_account_request_id_ = 0;
    runtime_transfer_serial_request_id_ = 0;
    // #739: 结算单查询属于同一条查询通道, 复位时一并作废在途 id 与已收分片。
    settlement_query_request_id_ = 0;
    settlement_query_retries_ = 0;
    settlement_content_.clear();
}

bool AccountSession::request_fund_refresh() { return mark_fund_refresh_dirty(); }

bool AccountSession::mark_fund_refresh_dirty() {
    // 只有账户 Ready 后的回报才触发刷新：登录缓冲 / 重放 / 未就绪阶段的事件不置脏
    // （重放本身处于 LoadingInstruments，本守卫已覆盖）。
    if (state_machine_.state() != TdState::Ready) {
        return false;
    }
    query_lane_.mark_dirty(QueryKind::TradingAccount);
    schedule_query_lane_pump();
    return true;
}

bool AccountSession::mark_transfer_serials_dirty() {
    // 与资金刷新同构：仅 Ready 后的事件/首查触发；未就绪阶段不置脏。
    if (state_machine_.state() != TdState::Ready) {
        return false;
    }
    query_lane_.mark_dirty(QueryKind::TransferSerial);
    schedule_query_lane_pump();
    return true;
}

void AccountSession::schedule_query_lane_pump() {
    if (state_machine_.state() != TdState::Ready || query_lane_.in_flight()) {
        return;  // 在途时由响应收口驱动；离开 Ready 不排定时器
    }
    const auto now = query_now();
    const auto wake = query_lane_.next_wake(now);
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

void AccountSession::pump_query_lane() {
    query_lane_timer_id_ = 0;
    query_lane_timer_deadline_ = QueryPacer::TimePoint{};
    if (state_machine_.state() != TdState::Ready || query_lane_.in_flight()) {
        return;
    }
    const auto now = query_now();
    const auto kind = query_lane_.take_ready(now);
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

void AccountSession::send_runtime_trading_account(QueryKind kind, QueryPacer::TimePoint now) {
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
        query_lane_.note_send_failure(now, kind);
        handle_runtime_query_failure(kind);
        return;
    }
    runtime_account_request_id_ = request_id;
    query_lane_.note_sent(now, kind);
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

void AccountSession::send_runtime_transfer_serial(QueryKind kind, QueryPacer::TimePoint now) {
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
        query_lane_.note_send_failure(now, kind);
        handle_runtime_query_failure(kind);
        return;
    }
    runtime_transfer_serial_request_id_ = request_id;
    query_lane_.note_sent(now, kind);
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

void AccountSession::expire_runtime_query_timeout_for_test() {
    // 生产路径由 TimerQueue 在 10s 后回调；测试直接注入同一收口逻辑（不 sleep）。
    if (runtime_account_request_id_ == 0) return;
    on_runtime_query_timeout(runtime_account_request_id_, QueryKind::TradingAccount);
}

void AccountSession::expire_transfer_serial_query_timeout_for_test() {
    if (runtime_transfer_serial_request_id_ == 0) return;
    on_runtime_query_timeout(runtime_transfer_serial_request_id_, QueryKind::TransferSerial);
}

void AccountSession::expire_settlement_confirm_timeout_for_test() {
    // 生产路径由 TimerQueue 在 settlement_confirm_timeout_ 后回调；测试注入同一收口逻辑。
    on_settlement_confirm_timeout();
}

void AccountSession::set_settlement_confirm_timeout_for_test(std::chrono::seconds timeout) {
    settlement_confirm_timeout_ = timeout;
}

void AccountSession::request_instrument_query_for_test() { req_qry_instrument(); }

const InstrumentBrief* AccountSession::instrument_brief_for_test(
    const std::string& instrument_id) const noexcept {
    const auto it = instrument_exchange_map_.find(instrument_id);
    return it != instrument_exchange_map_.end() ? &it->second : nullptr;
}

std::pair<size_t, size_t> AccountSession::instrument_table_bucket_counts_for_test() const noexcept {
    return {instrument_exchange_map_.bucket_count(), holdings_.bucket_count()};
}

void AccountSession::set_instruments_load_timeout_for_test(std::chrono::seconds timeout) {
    instruments_load_timeout_ = timeout;
}

void AccountSession::set_trading_account_query_timeout_for_test(std::chrono::seconds timeout) {
    trading_account_query_timeout_ = timeout;
}

void AccountSession::on_runtime_query_timeout(int request_id, QueryKind kind) {
    if (kind == QueryKind::TransferSerial) {
        if (runtime_transfer_serial_request_id_ != request_id) return;  // 迟到超时
        SPDLOG_WARN("td runtime transfer serial query timeout | account={} request_id={}",
                    account_id_, request_id);
        cancel_runtime_transfer_serial_query_timeout();
        runtime_transfer_serial_request_id_ = 0;
        query_lane_.note_failure(query_now(), kind);
        handle_runtime_query_failure(kind);
        return;
    }
    if (runtime_account_request_id_ != request_id) return;  // 迟到超时（已收口/已复位）
    SPDLOG_WARN("td runtime fund query timeout | account={} request_id={}", account_id_,
                request_id);
    cancel_runtime_query_timeout();
    runtime_account_request_id_ = 0;
    query_lane_.note_failure(query_now(), kind);
    handle_runtime_query_failure(kind);
}

void AccountSession::handle_runtime_query_failure(QueryKind kind) {
    if (kind == QueryKind::TransferSerial) {
        if (query_lane_.exhausted(kind)) {
            query_lane_.clear_exhausted(kind);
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
    if (query_lane_.exhausted(kind)) {
        query_lane_.clear_exhausted(kind);
        SPDLOG_WARN("td runtime fund refresh retries exhausted | account={}", account_id_);
        // 先排定时器再通知：通知回调异常不得让通道停在「有退避但无唤醒」的半状态。
        schedule_query_lane_pump();
        notify_runtime_fund_failure();
        return;
    }
    schedule_query_lane_pump();
}

void AccountSession::notify_runtime_fund_failure() {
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
        notify_(DZ_NOTIFY_ERROR,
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

void AccountSession::cancel_runtime_query_timeout() {
    if (runtime_account_timeout_timer_id_ != 0) {
        timer_queue_.cancel(runtime_account_timeout_timer_id_);
        runtime_account_timeout_timer_id_ = 0;
    }
}

void AccountSession::notify_runtime_transfer_serial_failure() {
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
        notify_(DZ_NOTIFY_ERROR,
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

void AccountSession::cancel_runtime_transfer_serial_query_timeout() {
    if (runtime_transfer_serial_timeout_timer_id_ != 0) {
        timer_queue_.cancel(runtime_transfer_serial_timeout_timer_id_);
        runtime_transfer_serial_timeout_timer_id_ = 0;
    }
}

bool AccountSession::load_trading_day_baseline() {
    // 契约 td-data-sync §3 / ADR 0045 决策 5: 每次登录成功 (含盘中重连) 后、
    // 处理首条重放回报前, 从交易库装载**当前交易日**的订单最新态与成交去重键.
    // 历史只在库中 (不做增量水位装载, 删除全史预扫).
    if (!read_db_provider_) {
        SPDLOG_ERROR("td login day load failed | account={} error=db_provider_missing",
                     account_id_);
        return false;
    }
    SQLite::Database* db = read_db_provider_();
    if (db == nullptr) {
        SPDLOG_ERROR("td login day load failed | account={} error=db_unavailable", account_id_);
        return false;
    }
    if (trading_day_ <= 0) {
        // #404 后不可达: 唯一调用点 (on_rsp_user_login) 已由 trading_day_usable 保证 > 0.
        // 保留作防御 (本函数是被独立测试覆盖的装载入口, 不与该守卫耦合).
        SPDLOG_WARN("td login day load degraded, trading day unknown | account={}", account_id_);
    }
    const std::string day_text = format_day_text(trading_day_);
    DayLoadData day;
    try {
        day = load_trading_day(*db, account_id_, day_text);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td login day load failed | account={} error=\"{}\"", account_id_, e.what());
        return false;
    }
    // seq 基准 = max(DB 四表 MAX(seq), 无会话拒单已分配值, 当前内存 seq_counter_):
    // 三者都只增不减 —— 前两者防新 seq 与 DB 旧行 / 无会话拒单期间已发出的 seq 冲突;
    // 保留当前内存值防盘中重连复用同一会话时, 异步 Writer 尚未落库导致重载把 seq 拉回.
    const uint64_t allocator_seq =
        (seq_allocator_ != nullptr) ? seq_allocator_->current(account_id_) : 0;
    seq_counter_ = std::max({day.start_seq, allocator_seq, seq_counter_});
    // 重放过滤器基准 = 当日订单最新态 + 当日成交去重键 (历史行不装载).
    auto filter = ReportFilter::load(day.orders, day.trades);
    *report_filter_ = std::move(filter);
    // 每单成交累计基准 = 当日成交按 order_id 聚合 (契约 §3 重启后重建均价).
    order_avgs_ = day.order_avgs;
    // #553: 撤单定位与 order_ref 映射必须从当日委托行重建 —— 进程重启后内存映射为空,
    // 不重建则重启前的挂单撤不掉, 且 CTP 重放的旧委托会被当成外部单分到新 order_id.
    // 只在映射为空（进程重启）时重建: 盘中重连的映射被保留（设计 §9.4）且比库内行新 ——
    // 持久化是异步的, 库可能落后于刚收到的回报, 用旧行覆盖会把刚拿到的 OrderSysID 抹掉.
    // 次序在首条重放回报之前 (本函数由 on_rsp_user_login 在 Ready 前调用).
    if (order_ref_map_.size() == 0) {
        rebuild_order_mappings(order_ref_map_, day.orders);
    }
    SPDLOG_INFO("td login day loaded | account={} day={} orders={} trades={} seq={}", account_id_,
                day_text, day.orders.size(), day.trades.size(), seq_counter_);
    return true;
}

void AccountSession::refresh_order_avg(int64_t order_id) {
    // 契约 td-data-sync §3: 每笔成交到达且均价变化时, 刷新该订单记录 (新 seq, 与订单行同
    // seq) 并推 ORDER_REPORT, 不依赖柜台回调顺序. 基准缺失 (外部单/委托回报尚未到达) →
    // 只保留累计, 等委托回报带走均价; 均价未变化 → 不推不落不分配 seq.
    // #581：均价属**父单**聚合行（Σ价×量 / Σ量，ADR 0067 决策 2）。leg 行没有独立均价语义。
    const OrderRecord* base = report_filter_->find_order(order_id);
    if (base == nullptr) {
        return;
    }
    const std::optional<double> avg = order_avgs_.avg_price(order_id);
    // 判定用容差比较 (同价多笔的全量重算有 1 ULP 漂移); 推帧/落库仍写 *avg 全精度值.
    if (!avg.has_value() || avg_price_unchanged(*avg, base->base.avg_price)) {
        return;
    }
    // 该父单**本轮还有待推帧**（同批次里刚有 leg 回报）：把均价并进那一行，由 flush 一并写出
    // ——这正是 ADR 0067 决策 8「同一父单在一个处理轮次内只推一帧」要覆盖的情形（成交引起
    // 的均价刷新与状态变化属同一次变化）。`set_parent_avg` 不改 seq / 最新帧，flush 取号后
    // 会经 `writeback_parent_seq` 同时回写父单行与最新帧。否则立即取真实 seq 写出。
    if (PendingOrderReport* pending = find_pending_order_report(order_id); pending != nullptr) {
        report_filter_->set_parent_avg(order_id, *avg);
        pending->record.base.avg_price = *avg;
        SPDLOG_DEBUG("td order avg merged into pending report | account={} order_id={} avg={}",
                     account_id_, order_id, *avg);
        return;
    }
    // 刷新行只覆盖均价派生列（`update_parent_avg` 内部只改 avg_price），对比字段保持
    // 基准值 → 重放仍 kSkip（去重基准不被均价破坏）。
    const uint64_t seq = ++seq_counter_;
    const OrderRecord* refreshed = report_filter_->update_parent_avg(order_id, *avg, seq);
    if (refreshed == nullptr) {
        return;
    }
    OrderRecord to_write = *refreshed;
    write_order_rpt(to_write.base);
    persist_order(to_write);
    SPDLOG_DEBUG("td order avg refreshed | account={} order_id={} avg_price={} seq={}", account_id_,
                 order_id, *avg, to_write.base.seq);
}

// ============================================================================
// 生命周期
// ============================================================================

void AccountSession::open(const std::string& flow_dir,
                          const std::vector<std::string>& front_addrs,
                          const std::string& broker_id,
                          const std::string& password,
                          const std::string& auth_code,
                          const std::string& app_id) {
    if (api_ != nullptr) {
        SPDLOG_WARN("td session already opened | account={}", account_id_);
        return;
    }
    broker_id_ = broker_id;
    password_ = password;
    auth_code_ = auth_code;
    app_id_ = app_id;
    front_addrs_ = front_addrs;
    flow_dir_ = flow_dir;

    api_ = create_trader_api(flow_dir);

    // 保存 CTP API 版本, 用于 on_rsp_user_login 填充 sys_version (I1: 替代 CZCETime)
    api_version_ = CThostFtdcTraderApi::GetApiVersion();
    state_machine_.set_api_version(api_version_);

    spi_ = std::make_unique<TdSpi>(account_id_, event_queue_);
    api_->RegisterSpi(spi_.get());
    // RESTART: 重连后从断点续传, 用于回报补登 (设计 §5.3)
    api_->SubscribePrivateTopic(THOST_TERT_RESTART);
    api_->SubscribePublicTopic(THOST_TERT_RESTART);
    // 注册所有前置地址（CTP 支持多前置自动故障切换）
    for (const auto& addr : front_addrs) {
        std::string front_addr = addr;
        if (!front_addr.starts_with("tcp://") && !front_addr.starts_with("ssl://") &&
            !front_addr.starts_with("socks")) {
            front_addr = "tcp://" + front_addr;
        }
        api_->RegisterFront(const_cast<char*>(front_addr.c_str()));  // NOLINT
    }

    state_machine_.on_connect();
    SPDLOG_INFO("td connecting | account={} fronts={}", account_id_, front_addrs.size());

    // 30s 连接超时, 防止卡在 Connecting 状态
    uint64_t gen = generation_;
    connect_timer_id_ = timer_queue_.schedule_after(std::chrono::seconds(30), [this, gen]() {
        if (gen != generation_) return;  // 陈旧回调
        on_connect_timeout();
    });

    api_->Init();
}

CThostFtdcTraderApi* AccountSession::create_trader_api(const std::string& flow_dir) {
    if (api_factory_) {
        CThostFtdcTraderApi* api = api_factory_();
        if (api == nullptr) {
            throw std::runtime_error("create trader api failed | reason=factory_returned_null");
        }
        return api;
    }
    CThostFtdcTraderApi* api = CThostFtdcTraderApi::CreateFtdcTraderApi(flow_dir.c_str());
    if (api == nullptr) {
        throw std::runtime_error("create trader api failed | reason=null");
    }
    return api;
}

void AccountSession::cancel_session_timers() {
    cancel_connect_timer();
    cancel_login_timer();
    cancel_settlement_confirm_timer();
    cancel_instruments_load_timer();
    cancel_account_query_watchdog();
    cancel_position_query_retry_timer();
    cancel_position_query_timeout_timer();
    cancel_settlement_query_watchdog();
}

void AccountSession::reset_account_op_state() {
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

void AccountSession::disconnect(bool notify_user) {
    if (api_ == nullptr) return;
    // 未跟踪的查询链定时器回调经弱引用检查即刻失效 (TdApi 随后 sessions_.erase,
    // 队列中按原始 this 排定的回调若不检查会 UAF).
    alive_token_.reset();
    cancel_session_timers();
    ++generation_;  // 使已挂起定时器回调失效
    reset_account_op_state();
    api_->RegisterSpi(nullptr);
    api_->Release();
    api_ = nullptr;
    spi_.reset();
    const auto notif = state_machine_.on_disconnect();
    if (notify_user) {
        // ADR 0080 决策 5：用户主动登出进消息中心（与登录成功对称）。进程关闭 / 析构走
        // `notify_user=false`——那不是用户操作，留一条「已登出」只会让消息中心误导读者。
        // popup 由状态机给出（INFO / false：登出是业务事件，不打扰）。
        push_notification(notif, account_logout_message(display_name()), "td logout notify failed");
    }
    // 断线持仓基准失效: 重连后重新查询重建; 在途查询响应变陈旧 (代际已失效).
    position_baseline_ready_ = false;
    position_query_in_flight_ = false;
    // ADR 0055: 查询通道复位（在途/上次发送清空，重登后立即允许查询）。
    reset_query_channel();
    // I1: 清空缓冲, 防止重连后重放陈旧回报
    buffered_orders_.clear();
    buffered_trades_.clear();
    // #624 / ADR 0071 决策 5: 代际已失效 (上方 ++generation_), 待写合约缓冲同属旧会话 ——
    // 清掉。留在缓冲里的行都是「本轮装载没走完」的残缺快照, 落库后无法与新会话的行区分。
    clear_instrument_persist_buffer();
    SPDLOG_INFO("td disconnected | account={}", account_id_);
}

// ============================================================================
// SPI 事件处理
// ============================================================================

void AccountSession::on_front_connected() {
    cancel_connect_timer();
    // 登录日装载在 on_rsp_user_login 成功之后执行 (契约 td-data-sync §3:
    // 装载先于首条重放回报); 前置连接阶段不装载.
    auto notif = state_machine_.on_front_connected();
    SPDLOG_INFO("td front connected | account={} state={}", account_id_,
                magic_enum::enum_name(state_machine_.state()));
    if (!auth_code_.empty()) {
        req_authenticate();
    } else {
        req_login();
    }
}

void AccountSession::on_connect_timeout() {
    // 生产由 TimerQueue 在 30s 后回调; 测试经 expire_connect_timeout_for_test 注入同一收口.
    // 已离开 Connecting (前置已连上 / 已登出) 时忽略迟到超时。
    if (state_machine_.state() != TdState::Connecting) return;
    SPDLOG_ERROR("td connect timeout | account={}", account_id_);
    // #495 / ADR 0059 决策 7: 连接超时**不进失败态** (仍回 Idle), 但必须写
    // last_error.code = connect_timeout 并推通知 —— 此前这条路径既不写 last_error
    // 也丢弃了状态机返回的通知, 用户事后在卡片上看不到「上次失败：连接超时」。
    const auto notif = state_machine_.on_connect_timeout();
    push_notification(notif, connect_timeout_message(std::string(kConnectTimeoutReason)),
                      "td connect timeout notify failed");
    // 契约 account-status: 连接超时回 Offline (本路径是唯一不经 TdApi dispatch 的直调点,
    // 经状态通知回调走统一写出口)
    if (account_state_cb_) {
        account_state_cb_(DZ_ACCOUNT_OFFLINE);
    }
}

void AccountSession::on_front_disconnected(int reason) {
    state_machine_.on_front_disconnected(reason);
    cancel_session_timers();
    ++generation_;  // 使已挂起定时器回调失效
    reset_account_op_state();
    // 终检发现 1: 作废在途登录收尾查询链 (CTP 断连后在途查询响应作废)。
    // 否则首次登录已收尾 (finalizer 停在 kDone), 重连重登的持仓 is_last 被
    // phase()==kQueryPosition 门挡住不推进不发资金查询, 5min 兜底同门被挡
    // → 账户永久停在 LoadingInstruments。
    finalizer_ = LoginFinalizer{};  // 复位收尾状态机 (kQueryPosition)
    position_query_group_.clear();
    position_rebuild_consumed_ = false;
    position_query_ok_ = false;
    position_query_retries_ = 0;
    position_baseline_ready_ = false;
    position_query_in_flight_ = false;
    // ADR 0055: 查询通道复位（在途/上次发送清空，重登后立即允许查询）。
    reset_query_channel();
    // 清空持仓 map, 重连后主动查询重建 (设计 §6)
    holdings_.clear();
    // 清空合约表, 重连后 req_qry_instrument 重新填充 (C2 / #578)
    instrument_exchange_map_.clear();
    // #624 / ADR 0071 决策 5: 清空待写缓冲 —— `generation_` 刚自增 (上一行), 残缺批次的
    // 数据行属于旧会话, 重连后会重新全量查询; 让陈旧行落库只会污染 `updated_at` 并与新行交错。
    clear_instrument_persist_buffer();
    // #578: 未识别交易所统计随本轮装载一起作废（重连后重新装载重新统计）。
    reset_unknown_exchange_stats();
    // I1: 清空缓冲回报, 防止重连后重放陈旧回报导致状态错乱
    buffered_orders_.clear();
    buffered_trades_.clear();
    // order_ref_ 故意保留: 重连后 sync_order_ref 重新同步 (设计 §9.4)
    // order_ref_map_ 故意保留: RESTART 重传去重 (设计 §9.4)
    SPDLOG_WARN("td front disconnected | account={} reason={}", account_id_, reason);
}

void AccountSession::on_rsp_authenticate(const OnRspAuthenticateField& f) {
    // 迟到响应窗口 (与 #488 的 on_rsp_settlement_confirm 同一形态、同一理由):
    // 10 秒认证超时已把状态转到 AuthFailed 之后, 真响应才到。此时若继续按成功分支走:
    //   on_authenticate_success() 会被状态机拒绝 (不在 Authenticating) → 状态仍是 AuthFailed,
    //   但 req_login() 照发 —— 一个没有归属的登录请求。柜台若回成功, on_login_success 的
    //   守卫同样拒绝 (不在 LoggingIn), 响应被丢弃; 账户就卡在 AuthFailed 且没人知道为什么。
    // 判据 = 状态 (此刻必须还在 Authenticating), 与 settlement 一致。
    // 守卫必须排在 cancel 之前: 排在前面会让一条被丢弃的外来响应把本链的超时定时器撤掉。
    if (state_machine_.state() != TdState::Authenticating) {
        SPDLOG_WARN("td stale authenticate response ignored | account={} state={}", account_id_,
                    magic_enum::enum_name(state_machine_.state()));
        return;
    }
    cancel_login_timer();
    bool ok = f.rsp_info && f.rsp_info->ErrorID == 0;
    if (!ok) {
        const int error_id = f.rsp_info ? f.rsp_info->ErrorID : -1;
        SPDLOG_ERROR("td authenticate failed | account={} error_id={}", account_id_, error_id);
        // #489 并入 #494: 此前丢弃状态机返回的通知, 认证失败对用户完全无痕。现在经统一
        // 出口 (#493) 上浮, 并把段内原因写进 last_error (契约 td-status §2.5)。
        // 文案不复用状态机的通用「认证失败」: 用户需要知道柜台给了什么。
        notify_auth_failed(TdFailureCode::AuthRejected,
                           f.rsp_info ? dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg)
                                      : std::string("柜台未返回错误信息"),
                           error_id);
        return;
    }
    state_machine_.on_authenticate_success();
    SPDLOG_INFO("td authenticated | account={}", account_id_);
    req_login();
}

void AccountSession::on_rsp_user_login(const OnRspTdUserLoginField& f) {
    // 迟到响应窗口 (与 #488 的 on_settlement_confirm / #494 的 on_rsp_authenticate 同一形态):
    // 10 秒登录超时已把状态转到 LoginFailed 之后, 真响应才到。此时若按成功分支继续走,
    // 会 set_trading_day → load_trading_day_baseline (重建重放过滤器 / 清空当日均价累计) →
    // on_login_success (被状态机拒绝) → req_settlement_confirm (也被拒绝) ——
    // 账户状态没变, 但**登录日基准已被一次无归属的响应重写**, 后续重放去重与均价累计
    // 建立在错误的基线上。下游守卫只是碰巧挡住最后一步, 不能靠它替上游擦屁股。
    // 判据 = 状态 (此刻必须还在 LoggingIn), 与 authenticate / settlement 一致。
    // 守卫必须排在 cancel 之前: 排在前面会让一条被丢弃的外来响应把本链的超时定时器撤掉。
    if (state_machine_.state() != TdState::LoggingIn) {
        SPDLOG_WARN("td stale login response ignored | account={} state={}", account_id_,
                    magic_enum::enum_name(state_machine_.state()));
        return;
    }
    cancel_login_timer();
    if (!f.rsp_info || f.rsp_info->ErrorID != 0) {
        const int error_id = f.rsp_info ? f.rsp_info->ErrorID : -1;
        SPDLOG_ERROR("td login failed | account={} error_id={}", account_id_, error_id);
        // 柜台拒绝: 原因码 login_rejected (带 CTP error_id), 原因文案取 ErrorMsg 原文
        // (错误码走 last_error.error_id, 不在正文里重复; 前端把它作为「上次失败」tooltip)。
        notify_login_failed(TdFailureCode::LoginRejected,
                            f.rsp_info ? dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg)
                                       : std::string("柜台未返回错误信息"),
                            error_id);
        return;
    }
    // 同步 order_ref (设计 §9.4): new = max(local+1, ctp_max+1)
    if (f.rsp_user_login) {
        int64_t ctp_max = parse_max_order_ref(f.rsp_user_login->MaxOrderRef);
        order_ref_ = sync_order_ref(order_ref_, ctp_max);
        // 撤单方式 B 的兜底定位字段: 本会话的 FrontID / SessionID 由登录响应给出.
        // 刚提交、柜台回报未到的委托只能靠 (FrontID, SessionID, OrderRef) 定位,
        // 这时回报还没到, 只能取登录响应的会话值 (契约 td-order「撤单定位语义」).
        session_front_id_ = f.rsp_user_login->FrontID;
        session_session_id_ = f.rsp_user_login->SessionID;
    }
    // 同步 trading_day. 解析失败按登录失败处理, 不进 LoggedIn (对齐 md 的
    // LoginParseError 分支): 会话交易日是本会话全部业务数据的时间锚, 它缺失时若继续登录,
    // 订单/成交/持仓/资金会盖上一个无效日期, 而 ACCOUNT_STATUS 帧的 date 会回落 0 ——
    // 日切感知 (status 帧 date 变化) 随之失真; 跨日会话本身已由回报 TradingDay 校验判死
    // (#423), 但那次判死同样依赖正确的会话交易日. 宁可这次登录失败,
    // 也不带着错误的会话交易日进入 Ready.
    // 注意: 失败后本进程不在同一登录链内重发登录 (状态停在 LoginFailed; 下一个登录时刻
    // 由排程自动「先登出、再登录」, #791); 该缺口见 #406.
    // 发现 3 (评审 Important): 走 set_trading_day 而非直接赋值 — 日切/重连后新交易日的
    // 持仓为绝对态, 旧镜像 (key 不含日期) 会拦截新日首报, 必须在登录时清空 (spec §4.1 跨日清空).
    if (!trading_day_usable(f.days_since_epoch)) {
        const std::string raw = f.rsp_user_login ? f.rsp_user_login->TradingDay : "";
        SPDLOG_ERROR("td login trading day invalid | account={} trading_day=\"{}\"", account_id_,
                     raw);
        // 交易日无效 = 响应解析失败 (对齐 md 的 LoginParseError 分支), 不是柜台拒绝。
        notify_login_failed(TdFailureCode::LoginParseError,
                            std::format("交易日无效（原始值 \"{}\"）", raw));
        return;
    }
    set_trading_day(f.days_since_epoch);
    // 契约 td-data-sync §3 / ADR 0045 决策 5: 登录成功且交易日已更新后、处理首条
    // 重放回报前装载当日订单/成交基准. 装载失败按登录失败路径处理 (重试登录):
    // 空基准会让重放风暴整批误判转发, 宁可重试也不带错基准进入 Ready.
    if (!load_trading_day_baseline()) {
        notify_login_failed(TdFailureCode::DayLoadFailed, "当日订单/成交基准装载失败");
        return;
    }
    // I1: sys_version 改用 CTP API 版本 (CZCETime 是郑商所时间, 不是系统版本)
    const std::string& sys_version = api_version_;
    std::string trading_day_str = f.rsp_user_login ? f.rsp_user_login->TradingDay : "";
    std::string login_time = f.rsp_user_login ? f.rsp_user_login->LoginTime : "";
    // ADR 0080 决策 5: 此前状态机返回值被丢弃, 「登录成功」从未出现在任何呈现面上。
    // 现在接上并进消息中心（INFO / popup=false —— 业务事件, 不打扰）。
    // **与「交易就绪」合并为一条**: 登录链收尾转 Ready 时不再单独推送 (见 drive_finalizer
    // 的 kReady 分支), 否则每次登录刷两条高度重复的记录。
    const auto login_notif =
        state_machine_.on_login_success(sys_version, trading_day_str, login_time);
    push_notification(login_notif, account_login_success_message(display_name()),
                      "td login success notify failed");
    SPDLOG_INFO("td login success | account={} order_ref={} trading_day={}", account_id_,
                order_ref_, trading_day_str);
    req_settlement_confirm();
}

void AccountSession::on_rsp_settlement_confirm(const OnRspSettlementInfoConfirmField& f) {
    // #790 响应接受判据: **会话代际 + 同一会话交易日** (不再用 request_id 精确匹配)。
    // 请求号在失败出口已被清零、超时重发又会换号, 继续用它会让迟到成功响应必然不匹配
    // —— 2026-12-11 现场实测有 75–199 秒的迟到成功响应就是这样被永久丢弃, 账户停在失败态。
    // 结算确认是「每交易日一次」的幂等操作, 会话代际才是正确的正确性判据。
    // 取消看门狗必须排在守卫**之后**: 排在前面会让一条被丢弃的外来响应把本链的定时器
    // 撤掉, 会话留在 Confirming 却再无回调 —— 正是本票要消灭的静默卡死形态。
    // CTP 的 OnRspSettlementInfoConfirm **没有 TradingDay 字段**(6.7.13 头文件:
    // 仅 ConfirmDate/ConfirmTime/SettlementID/AccountID/CurrencyID), 能自证「同一会话交易日」
    // 的只有 ConfirmDate(确认日期, "YYYYMMDD") —— 同会话内的确认一定发生在会话交易日当天。
    const std::string response_trading_day =
        f.settlement_info_confirm ? std::string(f.settlement_info_confirm->ConfirmDate)
                                  : std::string();
    const SettlementConfirmResponseVerdict verdict = judge_settlement_confirm_response(
        settlement_confirm_generation_ == generation_, state_machine_.state(), response_trading_day,
        state_machine_.status().date);
    if (verdict == SettlementConfirmResponseVerdict::OtherTradingDay) {
        // #790: CTP 该字段 (ConfirmDate) 的语义未经实机确认 (本票 AC14 ⏳) —— 夜盘会话的
        // 会话交易日与自然日可能不同, 严格丢弃会把正常夜盘登录误判成「未确认」。因此交易日
        // 不符只留 WARN 并**照常接受**: 宁可接受一条迟到的同会话成功响应, 也不让账户每晚降级。
        // 待实机样本确认语义后按契约 td-status §2.2 收紧。
        SPDLOG_WARN(
            "td settlement confirm response other trading day, accepting | account={} "
            "response_day=\"{}\" session_day=\"{}\" request_id={}",
            account_id_, response_trading_day, state_machine_.status().date, f.request_id);
    } else if (verdict != SettlementConfirmResponseVerdict::Accept) {
        SPDLOG_WARN(
            "td settlement confirm response ignored | account={} state={} request_id={} reason={}",
            account_id_, magic_enum::enum_name(state_machine_.state()), f.request_id,
            settlement_confirm_response_reason(verdict));
        return;
    }
    cancel_settlement_confirm_timer();
    // 本链收口: 在途 request id 与重试预算作废 (成功与失败两条分支都走这里)。
    settlement_confirm_request_id_ = 0;
    settlement_confirm_attempts_ = 0;
    // I8: 统一 rsp_info 处理: 缺失视为失败 (与 on_rsp_authenticate / on_rsp_user_login 一致)
    if (!f.rsp_info || f.rsp_info->ErrorID != 0) {
        std::string err =
            f.rsp_info ? dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg) : "rsp_info is null";
        SPDLOG_ERROR("td settlement confirm failed | account={} error_id={} error=\"{}\"",
                     account_id_, f.rsp_info ? f.rsp_info->ErrorID : -1, err);
        // #496: 停在 SettlementConfirmFailed (7/10「结算单确认失败」), 不再回退 LoggedIn。
        // 缺 rsp_info 也归 settlement_rejected —— 与 login_rejected 的缺信息口径一致。
        notify_settlement_confirm_failed(
            TdFailureCode::SettlementRejected,
            f.rsp_info ? std::format("柜台拒绝，错误码 {}：{}", f.rsp_info->ErrorID, err)
                       : std::string("柜台未返回错误信息"),
            f.rsp_info ? f.rsp_info->ErrorID : -1);
        return;
    }
    state_machine_.on_settlement_confirmed();
    SPDLOG_INFO("td settlement confirmed | account={}", account_id_);
    // C2: 启动合约查询 (设计 §7.2), 进入 LoadingInstruments 状态.
    // 合约加载完成后依次走持仓/资金/结算单查询 -> 重放 -> flush, 最后由收尾状态机转 Ready
    // (#739 起结算单查询是登录收尾的最后一段, 失败不阻塞 Ready).
    req_qry_instrument();
}

void AccountSession::on_rsp_qry_instrument(const OnRspQryInstrumentField& f) {
    // 终检发现 1: 陈旧响应防护 — 断连重连后, 旧会话事件队列中的迟到合约查询响应
    // (响应发起时快照的 query_gen_ ≠ 当前 generation_) 一律丢弃, 防旧 is_last
    // 二次发起查询链 / 旧行污染映射表。
    if (query_gen_ != generation_) {
        return;
    }
    if (f.request_id != instrument_query_request_id_) {
        return;  // 迟到 / 重复 / 非本链响应
    }
    // 先处理数据, 再判 is_last (避免 null instrument + is_last 时状态机卡死)
    if (f.instrument) {
        // #578: 合约表存**静态交易规则视图**——交易所 / 最小变动价位 / 品种 / 四个下单量 /
        // is_trading / split_today_yd 全部在装载时一次算好，下单热路径一次查表拿全，零次
        // 交易所判断（ADR 0069 决策 6）。
        InstrumentBrief brief = to_instrument_brief(*f.instrument);
        // #579: 该合约的拍平规则块在此挂上（装载期解析一次）。快照为空时保持 nullptr，
        // 消费方按「无规则」fail-closed。
        if (rules_snapshot_ != nullptr) {
            brief.resolved_rules =
                rules_snapshot_->resolve(brief.product_code, f.instrument->InstrumentID);
        }
        instrument_exchange_map_[f.instrument->InstrumentID] = std::move(brief);
        if (parse_exchange_id(f.instrument->ExchangeID) == Exchange::Unknown) {
            // 白名单判据：未识别交易所按「不支持今昨拆分」处理（split_today_yd 恒 false）。
            // 这里只统计，is_last 时记一条 ERROR —— CTP 新增交易所时整批合约都会命中，
            // 逐行记会把一次登录刷成上万行日志。
            if (unknown_exchange_rows_ == 0) {
                unknown_exchange_first_ = f.instrument->ExchangeID;
            }
            ++unknown_exchange_rows_;
        }
        try {
            // #624 / ADR 0071 决策 5: 持久化合约信息 (供审计/复盘/策略查询) 改**攒批**——
            // 数据行不再逐行 enqueue，只攒进待写缓冲，`is_last` 时一次性入队整批。
            //
            // 为什么必须攒：逐行 enqueue 时消费者比生产者快，Writer 每次 drain 只拿到约 10
            // 行；`synchronous=FULL` 下一批 = 一次 fsync，29811 行 ≈ 2981 次 fsync ≈ 107s
            // （实盘实测）。攒成一批后同一份数据只提交一次事务、一次 fsync（基准 0.4s）。
            //
            // `sync_instruments_ == false`（默认）时**完全不攒**：合约照常查、照常进内存
            // 合约表（下单要用），只是不落库——避免多账户共享行情写入者时同一
            // `instrument_id` 被写 N 遍、`updated_at` 被反复刷新。
            if (sync_instruments_) {
                auto rec = to_instrument_record(*f.instrument);
                rec.updated_at = epoch_ms();
                instrument_persist_buffer_.push_back(std::move(rec));
                // 内存上限（约 20MB / 10 万行）：超限分批 flush，不无限增长。正常路径
                // （国内最多 3 万行）永不触发；触发了说明柜台返回量远超预期，留一条 WARN。
                // 阈值走成员而非常量：测试夹具可缩小它来廉价覆盖多轮 flush
                // （`set_instrument_persist_batch_max_for_test`），生产恒为默认值。
                if (instrument_persist_buffer_.size() >= instrument_persist_batch_max_) {
                    SPDLOG_WARN(
                        "td instrument persist buffer full, flushing partial batch | account={} "
                        "rows={}",
                        account_id_, instrument_persist_buffer_.size());
                    flush_instrument_persist_buffer();
                }
            }
        } catch (const std::exception& e) {
            SPDLOG_ERROR("td instrument persist failed | account={} instrument={} error=\"{}\"",
                         account_id_, f.instrument->InstrumentID, e.what());
        }
        SPDLOG_DEBUG("td instrument | account={} instrument={}", account_id_,
                     f.instrument->InstrumentID);
    } else if (f.rsp_info && f.rsp_info->ErrorID != 0) {
        // CTP 查询失败 (流控超时/权限错误等): pInstrument=null, pRspInfo={ErrorID!=0}
        SPDLOG_ERROR("td qry instrument error | account={} error_id={} error_msg=\"{}\"",
                     account_id_, f.rsp_info->ErrorID,
                     dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg));
        // #624 / ADR 0071 决策 5: **失败路径也 flush** —— 柜台在查询中途报错时，此前攒下的
        // 数据行本身仍然有效（只是这一轮查询没查完），丢掉它们等于白查。
        // 这里与 `notify_instruments_load_failed` 两处都 flush：前者管「错误行不带 is_last、
        // 查询还在继续」，后者管「查询就此终止」的全部四条失败出口（见该函数）。
        // 两处幂等，先到的那次排空、后到的 no-op。
        flush_instrument_persist_buffer();
    }
    if (f.is_last) {
        note_query_done();  // 本查询收口（无论成功/失败）
        instrument_query_request_id_ = 0;
        // #578: 未识别交易所的 ERROR 收口（每轮装载一条，见数据行分支的计数）。
        // 判据与白名单同源（parse_exchange_id）：未知交易所的 split_today_yd 恒 false，
        // 即「按不支持今昨拆分处理」，绝不猜。
        if (unknown_exchange_rows_ > 0) {
            SPDLOG_ERROR(
                "td instrument load has unrecognized exchange | account={} exchange={} rows={}",
                account_id_, unknown_exchange_first_, unknown_exchange_rows_);
            reset_unknown_exchange_stats();
        }
        // Ready 后无合约查询发起方 (定向刷新已退役, ADR 0014); 重复/迟到 is_last 一律忽略.
        if (state_machine_.state() != TdState::LoadingInstruments) {
            // #624 / ADR 0071 决策 5: 迟到的 is_last **不得**把缓冲入队 —— 本轮装载早已结束
            // （成功转走或已失败），缓冲里若还有行就是残缺快照，落库只会污染 `updated_at`。
            // 必须先于下面的 flush 清掉（判据是「是不是本轮装载」，不是「有没有数据」）。
            clear_instrument_persist_buffer();
            SPDLOG_INFO(
                "td qry instrument is_last ignored (not loading) | account={} instrument={}",
                account_id_, f.instrument ? f.instrument->InstrumentID : "");
            return;
        }
        // #624 / ADR 0071 决策 5: **整批入队**。位置是刻意的——(a) 必须排在成功分支的
        // `td instruments loaded` INFO 之前（票面要求「日志出现时数据已入队，不是稍后写」）；
        // (b) 必须排在失败判据之前，才算「失败也 flush」；(c) 必须排在上面那道
        // `!= LoadingInstruments` 守卫之后，否则迟到的 is_last 会把陈旧行入队。
        //
        // **「已入队」≠「已提交到 DB」**：Writer 是独立线程（ADR 0042），本函数返回时这批
        // 任务只在队列里。落盘由登录收尾的 flush 屏障保证（`drive_finalizer` 的 kFlush 阶段，
        // 在转 Ready 之前排空队列并等末批提交）。因此「`td instruments loaded` 瞬间查库」在
        // 极短窗口内可能仍读到旧行数——这是 ADR 0042「持久化降级不得阻塞交易」的既有取舍，
        // 本票不改变它；票面 AC 的「行数已完整」按「入队 + Ready 前屏障提交」口径满足。
        flush_instrument_persist_buffer();
        // Task 6 (spec §4.2 登录完成协议): 合约加载完成**不立即**转 Ready.
        // 留在 LoadingInstruments (缓冲分支继续生效, CTP 私有流重放期间回报继续进缓冲),
        // 进入登录收尾查询阶段: 发起持仓查询 (CTP 流控 1 次/秒, 串行 -> 资金).
        bool failed = (f.rsp_info && f.rsp_info->ErrorID != 0) || !f.instrument;
        if (failed) {
            // 合约加载失败: 停在 InstrumentsLoadFailed (8/10「合约加载失败」), 不进 Ready (#496).
            // #488: 原因改中文 —— 它会进用户弹窗 (notify_instruments_load_failed)。
            const std::string err =
                f.rsp_info ? std::format("柜台拒绝，错误码 {}：{}", f.rsp_info->ErrorID,
                                         dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg))
                           : std::string("最后一批响应未携带合约数据");
            // is_last 带错误是 instruments_rejected 的三种来源之一 (契约 td-status §2.5);
            // 缺 rsp_info 而只有「无合约数据」也算柜台侧拒绝 (与缺 rsp_info 的通用口径一致)。
            notify_instruments_load_failed(TdFailureCode::InstrumentsRejected, err,
                                           f.rsp_info ? f.rsp_info->ErrorID : -1);
            return;
        }
        // 合约加载成功: 停留在 LoadingInstruments, 发起持仓查询.
        cancel_instruments_load_timer();
        SPDLOG_INFO("td instruments loaded, start login finalize | account={} count={}",
                    account_id_, instrument_exchange_map_.size());
        // ADR 0080 决策 6 + Amend (#792): 合约查询收口进消息中心（INFO / popup=false ——
        // 业务事件, 不打扰）；推送门控见下方 `sync_instruments_` 条件。
        // **不承诺「已写入」**: `sync_instruments` 默认 false 时只查不落库（ADR 0071 决策 5）,
        // 文案只报查询条数。裸 notify_ 站点（与本文件其它直接推送处同形）自带异常兜底。
        // #792: 只在「写入合约字典」开启（`sync_instruments_ == true`）时推送 —— 默认关闭的
        // 账户既不落库、这条「查询到 N 个合约」也没有信息量，不产生这条通知（网关日志里的
        // `td instruments loaded` 仍是完整事件记录）。文案与门控互不耦合：文案本身不带
        // 「已写入」承诺，门控只决定推不推。
        if (notify_ && sync_instruments_) {
            try {
                notify_(
                    DZ_NOTIFY_INFO,
                    instruments_queried_message(display_name(), instrument_exchange_map_.size()),
                    /*popup=*/false);
            } catch (const std::exception& e) {
                SPDLOG_ERROR("td instruments loaded notify failed | account={} error=\"{}\"",
                             account_id_, e.what());
            } catch (...) {
                SPDLOG_ERROR(
                    "td instruments loaded notify failed | account={} error=unknown_exception",
                    account_id_);
            }
        }
        // 日切/重连后的持仓为绝对态: 解除基准就绪标志, 新登录链查询重建基准.
        position_baseline_ready_ = false;
        // 终检发现 1 (双保险 b): 二次进入收尾前防御性复位收尾状态机 + ok 标志 —
        // 首次登录已 kDone 时 (断连未清残留的任何路径), 重登查询链从 kQueryPosition
        // 重走, 持仓/资金 is_last 的 phase 门才成立。
        finalizer_ = LoginFinalizer{};
        position_query_ok_ = false;
        position_rebuild_consumed_ = false;
        position_query_group_.clear();
        req_qry_investor_position();
    }
}

void AccountSession::on_rsp_qry_settlement_info(const OnRspQrySettlementInfoField& f) {
    // 陈旧响应防护: 断连重连后旧会话迟到的结算单响应按「代际 + request_id」双重丢弃,
    // 与 on_rsp_qry_instrument 同一口径。
    if (query_gen_ != generation_) {
        return;
    }
    if (settlement_query_request_id_ == 0 || f.request_id != settlement_query_request_id_) {
        return;  // 迟到 / 重复 / 非本链响应
    }
    // 柜台拒绝 (ErrorID != 0): 非致命失败 —— 本段没有失败态, 照常推进登录收尾
    // (契约 td-status §2.2 / #739)。
    if (f.rsp_info && f.rsp_info->ErrorID != 0) {
        const std::string err = dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg);
        SPDLOG_WARN("td qry settlement info rejected | account={} error_id={} error=\"{}\"",
                    account_id_, f.rsp_info->ErrorID, err);
        on_settlement_query_failed("counter_rejected");
        return;
    }
    if (f.settlement_info) {
        const CThostFtdcSettlementInfoField& info = *f.settlement_info;
        // Content 是**分片**：按柜台 SequenceNo 累积原始字节，is_last 时稳定排序拼接、
        // 再统一转 UTF-8。不能逐片转码 —— 分片按字节切，GBK 多字节字符会被切在边界上。
        settlement_content_.add(info.SequenceNo, std::string(info.Content));
        // 柜台元数据：各片通常一致，以最后一片为准（日期取首个非空 TradingDay）。
        if (settlement_trading_day_.empty() && info.TradingDay[0] != '\0') {
            settlement_trading_day_ = info.TradingDay;
        }
        settlement_broker_id_ = info.BrokerID;
        settlement_currency_id_ = info.CurrencyID;
        settlement_id_ = info.SettlementID;
        settlement_sequence_no_ = info.SequenceNo;
    }
    if (!f.is_last) {
        return;
    }
    cancel_settlement_query_watchdog();
    note_query_done();
    settlement_query_request_id_ = 0;
    // is_last: 拼接完整原文并归档（同账户同日重登覆盖为最新一份, PK upsert）。
    const std::string raw_text = settlement_content_.text();
    std::string statement_day = settlement_trading_day_;
    if (statement_day.empty() && trading_day_ > 0) {
        // 柜台没给 TradingDay（理论不该发生）→ 回落会话交易日, 保证主键可用。
        statement_day = format_day_text(trading_day_);
    }
    if (raw_text.empty()) {
        SPDLOG_INFO("td settlement statement empty, nothing archived | account={}", account_id_);
    } else if (statement_day.size() != 8) {
        // 日期不可用时不落库：用伪造日期覆盖主键比少一份归档更危险（fail-closed）。
        SPDLOG_WARN("td settlement statement skipped, trading day unusable | account={} day=\"{}\"",
                    account_id_, statement_day);
    } else {
        SettlementStatementRecord rec{};
        std::copy_n(statement_day.c_str(), 9, rec.date);  // "YYYYMMDD" + '\0'
        rec.content = dztrader::to_utf8_from_gbk(raw_text);
        rec.seq = settlement_sequence_no_;
        // ext = 柜台诊断元数据（内容只给人看，读端不解析；契约 td-data-sync §4）。
        rec.ext = nlohmann::json{{"settlement_id", settlement_id_},
                                 {"broker_id", settlement_broker_id_},
                                 {"currency_id", settlement_currency_id_},
                                 {"fragments", settlement_content_.fragment_count()}}
                      .dump();
        persist_writers_.trade.enqueue(PersistTask{.kind = PersistTask::Kind::SettlementStatement,
                                                   .data = std::move(rec),
                                                   .account_id = account_id_});
        SPDLOG_INFO("td settlement statement archived | account={} date={} bytes={} fragments={}",
                    account_id_, statement_day, settlement_content_.text().size(),
                    settlement_content_.fragment_count());
    }
    // 该段非致命: 成功也走同一条收尾推进 (重放 -> flush -> Ready)。
    finalizer_.on_settlement_done();
    finalize_login();
}

void AccountSession::flush_instrument_persist_buffer() {
    if (instrument_persist_buffer_.empty()) {
        return;  // 空缓冲 no-op: 不产生空事务、不刷日志、不碰队列
    }
    // 整批一次性入队（#624 / ADR 0071 决策 5）。**这里必须 move 走缓冲**：`Kind::InstrumentBatch`
    // 的 data 是值语义的 vector，Writer 线程消费的是这一份副本；不搬空缓冲会让下一行数据
    // 追加到已入队的同一批里（而那一批已经离开了本线程）。
    // 计数在 move 之后取（size() 变成 0），因此先存下再入队。
    const size_t rows = instrument_persist_buffer_.size();
    persist_writers_.market.enqueue(PersistTask{.kind = PersistTask::Kind::InstrumentBatch,
                                                .data = std::move(instrument_persist_buffer_)});
    // move 后源 vector 处于有效但未指定状态，必须显式清空才能安全复用（等价于又重新回到
    // 「空」的起点；标准只保证 valid，不保证 empty）。
    instrument_persist_buffer_.clear();
    SPDLOG_INFO("td instruments batch enqueued | account={} rows={}", account_id_, rows);
}

void AccountSession::on_rtn_order(const OnRtnOrderField& f) {
    // ADR 0049 决策 5 / 契约 td-data-sync §3 §7: 回报必须自证属于当前会话交易日.
    // 判定必须在 LoadingInstruments 缓冲之前 —— 否则登录重放阶段的跨日回报会被缓冲而漏检.
    // 判死后该条回报直接丢弃 (不分配 seq / 不推帧 / 不落库): 其 date 取自会话交易日, 落库即
    // 污染次日登录也修不回的委托/成交追加流 (整组替换只覆盖持仓/资金).
    const auto day_verdict = judge_report_trading_day(trading_day_, f.order.TradingDay);
    if (day_verdict != ReportTradingDayVerdict::Match) {
        if (request_cross_day_logout(day_verdict, f.order.TradingDay)) {
            SPDLOG_ERROR(
                "td rtn order trading day rejected | account={} reason={} session_day={} "
                "report_day=\"{}\" order_ref={}",
                account_id_, report_trading_day_reason(day_verdict), trading_day_,
                f.order.TradingDay, f.order.OrderRef);
        }
        return;
    }

    // LoadingInstruments 期间缓冲, Ready 后重放 (设计 §5.3).
    // Task 6: 缓冲重放阶段 (replaying_) 状态仍是 LoadingInstruments, 须放行,
    // 否则重放回报会被重新入缓冲 (无限循环).
    // 失败态 (InstrumentsLoadFailed / PositionQueryFailed) **刻意不缓冲**: 登录链已终止,
    // 缓冲永远不会被重放, 入缓冲等于丢回报; 直通处理让已发生的委托/成交照常落库与推送.
    if (state_machine_.state() == TdState::LoadingInstruments && !replaying_) {
        buffer_order_rpt(f);
        return;
    }

    try {
        // CTP OrderField -> OrderRecord (含 DzOrderReport base + CTP 扩展字段)
        // 未知枚举落成对应 UNKNOWN 并把原始码登记, 随后统一上报 (不改写成本地拒单).
        UnknownEnumSink unknown;
        OrderRecord rpt = to_order_record(f.order, account_id_, trading_day_, &unknown);
        report_unknown_enums(unknown);

        // ① 现有 order_ref_map_ 识别: 本地单/外部单, order_id 赋值 (设计 §9.3).
        //    必须先于过滤器 check (过滤器按 order_id 定位基准). 重启后本地单能命中本映射, 靠的是
        //    登录日装载从当日委托行重建 (rebuild_order_mappings, #553); 命中后过滤器同样按
        //    order_id 找到基准行 → kSkip 吞掉重复重放.
        //
        // **键必须带会话维度（#810）**：CTP 的 `OrderRef` 唯一性作用域是 (FrontID, SessionID)。
        //  回报自带这两个字段，用它们构成精确键查表 —— 同账户两套栈各自从 order_ref=2 起号时，
        //  同一个 `OrderRef` 在两会话是两笔委托；只按 OrderRef 查会让后写覆盖先写，新单被认成
        //  旧 order_id 后被过滤器当重复重放 `kSkip` **吞掉**（#803 item26 实测 orders=9 只落 3
        //  行）， 或旧单被认成新 order_id 致 `order_sys_id` 错配（撤单撤错单）。查表顺序：精确会话
        //  → 会话未知档（重启后由装载重建的旧单正是这一档）。
        //  **回报没带会话坐标时按本会话处理**：`OnRtnOrder` 的 `FrontID`/`SessionID` 正常
        //  有值，但柜台早期回报可能留 0（撤单定位处同样有这条防御）。此刻无法用回报字段
        //  区分会话，而「刚发出去、回报正回来」的委托必然属于**本会话** —— 用本会话键去查，
        //  否则它会被判成外部单、白拿一个新 `order_id`。旧会话的重放不受影响：那些回报自带
        //  旧会话坐标（非 0），走的是下面的精确档。
        const bool report_has_session = f.order.FrontID != 0 || f.order.SessionID != 0;
        const OrderRefMap::SessionKey report_session =
            report_has_session ? OrderRefMap::SessionKey{.front_id = f.order.FrontID,
                                                         .session_id = f.order.SessionID}
                               : session_key();
        const DzOrderId* local = order_ref_map_.find_by_order_ref(report_session, f.order.OrderRef);
        if (local == nullptr && !report_has_session) {
            // 第三级回退（#810）：回报**和**本会话都查不到。上面用本会话坐标是主要猜测，但它
            // 救不了「上一会话落库、回报却把会话坐标写成 0」这一档 —— 该行有真实坐标进不了
            // 会话未知档，本会话也查不到 → 会被判成外部单、白拿新 `order_id`（pre-#810 的单键
            // 映射反而命中）。这里退到「该 ref 跨会话唯一」的唯一性反查：唯一即无歧义，
            // 两会话各有一笔时返回 nullptr（有歧义不猜），那时才落外部单路径。
            local = order_ref_map_.find_by_order_ref_unique(f.order.OrderRef);
        }
        // C4: 撤单定位字段按回报原样（OrderSysID 只有回报才有；front_id/session_id 也以回报
        // 为准——方式 B 兜底用，回报未到时 place_order 登记的是登录响应的会话值）。
        // #788: 本地单与外部单**共用这一份**回报字段：能力只看有没有定位信息，不看来源。
        CancelContext from_report{};
        from_report.order_ref = f.order.OrderRef;
        from_report.order_sys_id = f.order.OrderSysID;
        from_report.exchange_id = f.order.ExchangeID;
        from_report.instrument_id = f.order.InstrumentID;
        from_report.front_id = f.order.FrontID;
        from_report.session_id = f.order.SessionID;
        if (local != nullptr) {
            rpt.base.order_id = *local;
            // 本地单: 回填 strategy_id (策略 SDK 按 strategy_id 定向过滤回报)
            if (const std::string* sid = order_ref_map_.find_strategy(*local)) {
                copy_string(rpt.base.strategy_id, sid->c_str(), true);
            }
            // C4: 收到 CTP 回报后按回报原样覆盖撤单定位字段 —— 拿到 OrderSysID 后撤单即可走
            // 方式 A (与会话无关); 早期回报缺字段时 update 只覆盖非空值, 不擦掉已登记的有效值.
            order_ref_map_.update_cancel_context(*local, from_report);
            // #810: 建立 OrderSysID -> order_id 索引。成交回报没有会话字段（见 on_rtn_trade），
            // 靠它才能跨会话认回同一笔委托；遗漏会让旧会话在飞委托的成交被当成外部单。
            order_ref_map_.insert_order_sys_id(f.order.OrderSysID, *local);
        } else {
            rpt.base.order_id = order_id_meta_.generate();
            // 外部单（映射未命中 = 不是本平台发出的单）：映射里没有策略归属，归属字段写
            // 保留值 `/external`（ADR 0041 决策 3）。委托与成交两条帧构造各写一次（成交侧见
            // `on_rtn_trade`，判据是映射里没有策略名）；落库原样保存同一个值，所以 WS 增量
            // 与 REST 基线看到的一致（#787）；后续回报命中上面的分支（映射只登记
            // order_ref -> order_id、不登记策略归属），父单聚合行沿用首条回报写下的归属。
            if (rpt.base.strategy_id[0] == '\0') {
                copy_string(rpt.base.strategy_id, DZ_STRATEGY_ID_EXTERNAL, true);
            }
            // #810: 按**回报自带的会话坐标**登记 —— 外部单同样可能跨会话复用同一 OrderRef
            // （#803 item26 的两套栈都是「外部单」视角看到的旧单），会话维度这里同样必须带上，
            // 否则新会话的同号外部单会覆盖旧会话的条目，反过来把重放吞掉。
            order_ref_map_.insert_by_order_ref(report_session, f.order.OrderRef, rpt.base.order_id);
            // #788: 外部单的首条回报与本地单走**同一条**定位登记路径 —— 把回报里的定位字段
            // 写成该父单 leg 的 CancelContext（OrderRef 为空时没有 leg 身份，不登记）。此后它可撤
            // （单笔 / 批量），能力只看定位信息、不看来源。后续回报会命中上面分支，经
            // update_cancel_context 刷新定位。
            //
            // 成交侧的判据不同（映射里查不到策略名，见 `on_rtn_trade`）：成交的 OrderRef
            // 通常已由首条委托回报登记进映射，不能用「映射未命中」判外部。
            if (f.order.OrderRef[0] != '\0') {
                order_ref_map_.insert_cancel_context(rpt.base.order_id, from_report);
            }
            // #810: 外部单同样建 OrderSysID 索引 —— 它的成交回报也没有会话字段。
            order_ref_map_.insert_order_sys_id(f.order.OrderSysID, rpt.base.order_id);
        }
        // 父单开平语义（#580 / ADR 0069 Consequences）：CTP 回报只带**这个 leg** 的真实开平
        // （`CombOffsetFlag`），而策略侧看到的是一条父单。父单必须保留用户当初传入的 `AUTO`，
        // 否则「我下了 AUTO、回报却写着平昨」会让策略以为自己下的是显式平仓（ADR 0067 决策 2
        // 规定 payload 字段布局不变、只改语义）。显式标志不登记 → 本映射无条目 → 保留回报原值。
        //
        // **leg 的真实开平必须留在记录里**（`OrderRecord::leg_position_effect`）：
        // 1) 本轮的持仓冻结由它驱动（`apply_order` 对 AUTO 直接 return → 不冻 → 可超平）；
        // 2) 落库后重启由它恢复冻结（`apply_position_query` 读的就是这份记录）。
        // 覆写只作用于**策略可见面**（`base.position_effect`，即推帧与列值）。
        if (const DzPositionEffect* parent_effect =
                order_ref_map_.find_parent_effect(rpt.base.order_id);
            parent_effect != nullptr) {
            rpt.leg_position_effect = static_cast<int8_t>(rpt.base.position_effect);
            rpt.base.position_effect = *parent_effect;
        }
        // 撤单数量推导: CTP OrderField 无 VolumeCanceled 字段, 按状态推导
        // M1: 用 std::max 防止 VolumeTraded > Volume 异常数据导致负值
        if (rpt.base.status == DZ_ORDER_CANCELLED) {
            rpt.volume_canceled = std::max(0, rpt.base.volume - rpt.base.volume_traded);
        }

        // ② 重放过滤器: 按 order_id 定位基准, 比对字段集 (spec §4.1).
        //    基准未装载时 (兜底默认构造) 直接放行, 避免误吞.
        bool outdated = false;
        if (report_filter_->check_order(rpt, &outdated) == ReportFilter::Verdict::kSkip) {
            report_filter_->replay_hit_order(rpt);
            return;  // spec: 吞同不推不落不分配 seq
        }
        if (outdated) {
            SPDLOG_WARN("td order outdated dropped | account={} order_id={}", account_id_,
                        rpt.base.order_id);
            return;
        }

        // ADR 0055 决策 2：过滤器之后才置脏——被吞的重复/重放回报不代表新的柜台状态。
        mark_fund_refresh_dirty();

        // 实时流观测 (ADR 0049 外部单假设): 记录最后一条**实时**回报的柜台时间, 供后续登录
        // 重放判定「某笔外部单是否只在重放里出现」. 取 UpdateTime (本次状态变化时刻),
        // 缺失时回落 InsertTime; 重放回报不更新 (否则判据基准会被重放数据污染).
        if (!replaying_) {
            note_live_report_time(rpt.update_time > 0 ? rpt.update_time : rpt.insert_time);
        }
        // 外部单「只在登录重放出现」告警: 放在过滤器之后 —— 已命中基准的记录是此前见过并
        // 落库的, 不构成「私有流非投资者级」的证据.
        if (local == nullptr) {
            check_replay_external_order(rpt);
        }

        // ③ 转发: 分配 seq -> 更新基准（含父单聚合）-> 排队推帧 -> 落库。
        //
        // **落库/推帧的是父单聚合行，不是这条 leg 的回报**（#581 / ADR 0067 决策 1/2）：
        // `order_id` 是父单，`orders` 表每父单一行；leg 明细只可能在 `orders.ext`（#583）。
        // 若把 leg 行直接落库，N 个 leg 会互相 `ON CONFLICT DO UPDATE` 覆盖，父单的最后状态
        // 取决于哪条 leg 最后到 —— 静默丢数据。
        //
        // **推送走轮末合并队列**（ADR 0067 决策 8）：同一父单在本处理轮次内的多条 leg 变化
        // 只推一帧。`flush_pending_order_reports()` 由 `TdApi::run` 在每批事件后调用。
        // seq 与落库都留到 flush（同轮合并推帧，见 `queue_order_report` 的注释）。
        // 这里只把聚合行排进队列；`accept_leg_report` 的 seq 参数传 0 —— 真正取号在 flush。
        const OrderRecord& parent = report_filter_->accept_leg_report(rpt, /*seq=*/0);
        OrderRecord aggregate = parent;
        // 均价不来自柜台 (CTP 无该字段): 有当日成交累计 → 用累计值; 否则保留基准行均价
        // (跨日 GFD 单不得被清零); 两者都没有 → 0 (无成交语义). 顺序无关: 成交先到时
        // 累计已建, 委托回报在此带走均价.
        // 均价是**父单**的派生列（Σ成交加权），故按父单 `order_id` 取累计。
        if (const auto avg = order_avgs_.avg_price(aggregate.base.order_id); avg.has_value()) {
            aggregate.base.avg_price = *avg;
            report_filter_->set_parent_avg(aggregate.base.order_id, *avg);
        }
        queue_order_report(aggregate);
        SPDLOG_DEBUG(
            "td rtn order leg | account={} order_id={} order_ref={} leg_status={} "
            "leg_traded={} parent_status={} parent_traded={}",
            account_id_, aggregate.base.order_id, f.order.OrderRef,
            magic_enum::enum_name(rpt.base.status), rpt.base.volume_traded,
            magic_enum::enum_name(aggregate.base.status), aggregate.base.volume_traded);

        // 活动平仓挂单 → 冻结重算 (kReplay 阶段同样应用; 基准未就绪时跳过)
        if (position_baseline_ready_) {
            if (is_spread_instrument(rpt.base.instrument_id)) {
                // 套利 / 组合合约不参与持仓统计 (ADR 0049 决策 6): 组合合约的持仓行本身不入账,
                // 冻结推导也只对单腿合约有意义. 委托回报照常推帧/落库 (上面已完成).
                SPDLOG_DEBUG(
                    "td spread order not applied to position | account={} instrument={} "
                    "order_id={}",
                    account_id_, rpt.base.instrument_id, rpt.base.order_id);
            } else if (auto* h = ensure_holding(rpt.base.instrument_id,
                                                std::string(rpt.base.exchange_id));
                       h != nullptr) {
                ActiveOrderUpdate upd{std::string(rpt.base.instrument_id),
                                      std::string(rpt.order_ref),
                                      rpt.base.direction,
                                      rpt.leg_effect(),
                                      rpt.base.status,
                                      rpt.base.volume,
                                      rpt.base.volume_traded};
                auto ch = h->apply_order(upd);
                if (ch.long_changed) push_position(*h, DZ_DIRECTION_LONG);
                if (ch.short_changed) push_position(*h, DZ_DIRECTION_SHORT);
            }
        }

    } catch (const std::exception& e) {
        // "宁肯乱码也不能崩溃": 不传播异常到 TdApi 主循环
        SPDLOG_ERROR(
            "td rtn order process failed | account={} error=\"{}\" instrument={} order_ref={}",
            account_id_, e.what(), f.order.InstrumentID, f.order.OrderRef);
    }
}

void AccountSession::on_rtn_trade(const OnRtnTradeField& f) {
    // ADR 0049 决策 5 / 契约 td-data-sync §3 §7: 同 on_rtn_order —— 判定在缓冲之前,
    // 判死后该条成交直接丢弃 (不分配 seq / 不推帧 / 不落库).
    const auto day_verdict = judge_report_trading_day(trading_day_, f.trade.TradingDay);
    if (day_verdict != ReportTradingDayVerdict::Match) {
        if (request_cross_day_logout(day_verdict, f.trade.TradingDay)) {
            SPDLOG_ERROR(
                "td rtn trade trading day rejected | account={} reason={} session_day={} "
                "report_day=\"{}\" instrument={} trade_id={}",
                account_id_, report_trading_day_reason(day_verdict), trading_day_,
                f.trade.TradingDay, f.trade.InstrumentID, f.trade.TradeID);
        }
        return;
    }

    // Task 6: 重放阶段放行 (同 on_rtn_order, 防止重放回报被重新入缓冲).
    // 失败态不缓冲的理由同 on_rtn_order (登录链已终止, 缓冲永不重放 -> 会丢回报).
    if (state_machine_.state() == TdState::LoadingInstruments && !replaying_) {
        buffer_trade_rpt(f);
        return;
    }

    try {
        // CTP TradeField -> TradeRecord (含 DzTradeReport base + 扩展字段)
        UnknownEnumSink unknown;
        TradeRecord rpt = to_trade_record(f.trade, account_id_, trading_day_, &unknown);
        report_unknown_enums(unknown);

        // 通过 OrderRef 反查 DzOrderId, 填到 base.order_id
        //
        // #810: `CThostFtdcTradeField` **没有** FrontID / SessionID，无法用会话键定位。
        // 改按会话建键后不能只靠 OrderRef —— 盘内重连前发出、仍在飞的委托，其成交回报
        // 用的是旧会话的 OrderRef 号段，会话键查不到就会被判成外部单（挂新 order_id、
        // 归属写 `/external`）。因此这里先用**跨会话唯一的 `OrderSysID`** 定位，回落
        // OrderRef（外部单 / 柜台尚未给 OrderSysID 的早期成交走它）。
        const DzOrderId* local = order_ref_map_.find_by_order_sys_id(f.trade.OrderSysID);
        if (local == nullptr) {
            // 无 OrderSysID（柜台还没给编号）或外部单：按 OrderRef 跨会话唯一性反查。
            // 两会话各有一个不同 order_id 时返回 nullptr（有歧义不猜），落外部单路径。
            local = order_ref_map_.find_by_order_ref_unique(f.trade.OrderRef);
        }
        const std::string* strategy = nullptr;
        if (local != nullptr) {
            rpt.base.order_id = *local;
            // 本地单: 回填 strategy_id (策略 SDK 按 strategy_id 定向过滤回报)
            strategy = order_ref_map_.find_strategy(*local);
        }
        if (strategy != nullptr) {
            copy_string(rpt.base.strategy_id, strategy->c_str(), true);
        }

        // 归属（#787 / #789）：外部单判据 = 映射里查不到**策略名**（本地单在下单路径必登记
        // 策略名；外部单只登记 order_ref -> order_id、没有策略条目。成交的 OrderRef 通常已由
        // 首条委托回报登记进映射，所以不能用「映射未命中」判外部）。外部单且归属为空 → 写
        // 保留值 `/external`（ADR 0041 决策 3）；落库原样保存该值，帧与库第一次就取同一个值。
        if (strategy == nullptr && rpt.base.strategy_id[0] == '\0') {
            copy_string(rpt.base.strategy_id, DZ_STRATEGY_ID_EXTERNAL, true);
        }

        // 重放过滤器: 成交键 (trading_day, trade_id) 存在性去重 (spec §4.1).
        // 命中 = CTP 重放重复, 吞 (不推不落不分配 seq). 基准未装载时直接放行.
        if (report_filter_->check_trade(rpt) == ReportFilter::Verdict::kSkip) {
            return;
        }

        // ADR 0055 决策 2：过滤器之后才置脏（重放重复成交不代表新的柜台余额）。
        mark_fund_refresh_dirty();

        // 实时流观测 (同 on_rtn_order): 成交的柜台时间 = 交易日 × 86400 + TradeTime 秒.
        // 只记实时回报, 登录重放不更新 —— 它是外部单「只在重放出现」告警的判据基准.
        if (!replaying_ && rpt.base.date > 0 && rpt.base.time >= 0) {
            note_live_report_time(static_cast<int64_t>(rpt.base.date) * 86400 + rpt.base.time);
        }

        // 转发: 分配 seq -> 更新基准 -> 推帧 -> 落库 (与委托同取号器, 全类型共享).
        rpt.base.seq = ++seq_counter_;
        report_filter_->accept_trade(rpt);
        write_trade_rpt(rpt.base);
        persist_trade(rpt);

        // 每单成交累计 + 均价变化则刷新委托行 (契约 §3: 不依赖柜台回调顺序).
        // 放在成交自身推帧/落库之后: 成交帧先于其触发的委托刷新帧, seq 亦如此.
        order_avgs_.add_trade(rpt.base.order_id, rpt.base.price, rpt.base.volume);
        refresh_order_avg(rpt.base.order_id);

        // 盘中持仓增量 (基准就绪且非缓冲重放; 重放成交已含在查询快照中)
        // 套利 / 组合合约成交照常落库/推帧 (上面已完成), 但不参与持仓统计 (ADR 0049 决策 6):
        // 组合持仓行本身不入账, 单腿合约是普通期货合约, 由各自的成交正常增量维护.
        // 未知开平标志不参与持仓增量: 当成平仓会平掉对方真实持仓, 当开仓会凭空放大敞口
        // (apply_trade 内部也有同一道防御, 这里判定是为了留下可定位的 ERROR 证据).
        if (is_spread_instrument(rpt.base.instrument_id)) {
            SPDLOG_DEBUG(
                "td spread trade excluded from position | account={} instrument={} trade_id={} "
                "volume={}",
                account_id_, f.trade.InstrumentID, f.trade.TradeID, f.trade.Volume);
        } else if (rpt.base.position_effect == DZ_POSITION_EFFECT_UNKNOWN) {
            SPDLOG_ERROR(
                "td rtn trade skipped for unknown position effect | account={} instrument={} "
                "trade_id={} volume={}",
                account_id_, f.trade.InstrumentID, f.trade.TradeID, f.trade.Volume);
        } else if (position_baseline_ready_ && !replaying_) {
            if (auto* h = ensure_holding(rpt.base.instrument_id, std::string(rpt.base.exchange_id));
                h != nullptr) {
                auto ch = h->apply_trade(rpt.base);
                if (ch.long_changed) push_position(*h, DZ_DIRECTION_LONG);
                if (ch.short_changed) push_position(*h, DZ_DIRECTION_SHORT);
            }
        }

        SPDLOG_INFO("td rtn trade | account={} instrument={} trade_id={} volume={} price={} seq={}",
                    account_id_, f.trade.InstrumentID, f.trade.TradeID, f.trade.Volume,
                    f.trade.Price, rpt.base.seq);
    } catch (const std::exception& e) {
        SPDLOG_ERROR(
            "td rtn trade process failed | account={} error=\"{}\" instrument={} trade_id={}",
            account_id_, e.what(), f.trade.InstrumentID, f.trade.TradeID);
    }
}

// ============================================================================
// 业务接口
// ============================================================================

bool AccountSession::reject_unsupported_order_enums(const DzOrderReq& req) {
    // AUTO 不再在这里硬拒（#580 / ADR 0069）：它由 `plan_order` 按三层配置拍平出的顺序表
    // 解析成实际开平。本层只保留「不认识的枚举」这条出账前防线。
    //
    // 出账前枚举校验 (issue #367 §三): 不认识的枚举绝不能发往交易所. 兜底映射的
    // 后果是「止损单变限价单 / 平仓单变开仓单」, 比拒单严重得多.
    // 顺序刻意在就绪检查之前: 这些是「永远发不出去」的永久缺陷, 比「当前没连上」
    // 这种暂态更有诊断价值, 也避免账号离线时把坏单只记成「未就绪」放过去。
    if (req.price_type != DZ_PRICE_LIMIT && req.price_type != DZ_PRICE_MARKET &&
        req.price_type != DZ_PRICE_FAK && req.price_type != DZ_PRICE_FOK) {
        SPDLOG_WARN(
            "td place_order rejected: unsupported price type | account={} order_id={} "
            "price_type={}",
            account_id_, req.order_id, static_cast<int>(req.price_type));
        reject_order(req, std::format("不支持的价格类型: {}", static_cast<int>(req.price_type)));
        return true;
    }
    // AUTO 是合法出账值（#580 起由规划层解析成实际开平），所以它进允许集；UNKNOWN 与超界值
    // 仍然本地拒单——那两个不是「拆单」，是「读不懂的委托」。
    if (req.position_effect != DZ_POSITION_EFFECT_OPEN &&
        req.position_effect != DZ_POSITION_EFFECT_CLOSE &&
        req.position_effect != DZ_POSITION_EFFECT_CLOSE_TODAY &&
        req.position_effect != DZ_POSITION_EFFECT_CLOSE_YESTDAY &&
        req.position_effect != DZ_POSITION_EFFECT_AUTO) {
        SPDLOG_WARN(
            "td place_order rejected: unsupported position effect | account={} "
            "order_id={} position_effect={}",
            account_id_, req.order_id, static_cast<int>(req.position_effect));
        reject_order(req,
                     std::format("不支持的开平标志: {}", static_cast<int>(req.position_effect)));
        return true;
    }
    // `DzOrderReq.direction` 只允许 LONG/SHORT: 报单方向必须明确买或卖, 没有第三种可能.
    // 注意 NET(0) 不是合法的报单方向 —— 它是**内部持仓侧标签**(见 td_position.h 的
    // ActiveOrderUpdate.direction, 默认值 DZ_DIRECTION_NET, 表示「未标注/净」), 由
    // `plan_order` 以内部入参形式消费, 不走本接口. UNKNOWN(-128) 表示柜台数据坏了.
    // 两者都必须在本地拒单, 绝不发往 CTP.
    if (req.direction != DZ_DIRECTION_LONG && req.direction != DZ_DIRECTION_SHORT) {
        SPDLOG_WARN(
            "td place_order rejected: unsupported direction | account={} order_id={} "
            "direction={}",
            account_id_, req.order_id, static_cast<int>(req.direction));
        reject_order(req, std::format("不支持的方向: {}", static_cast<int>(req.direction)));
        return true;
    }
    return false;
}

void AccountSession::seed_order_plan(const DzOrderReq& req,
                                     const std::string& exchange_id,
                                     const OrderPlan& plan,
                                     int64_t first_order_ref) {
    // 父单骨架行：`base.volume` = 原始委托量（ADR 0067 决策 2，leg 量只进聚合），
    // `base.position_effect` = 用户传入的开平（AUTO 保留，ADR 0069 Consequences）。
    OrderRecord parent_seed{};
    fill_parent_seed_record(parent_seed, req, exchange_id, trading_day_);
    report_filter_->seed_parent(parent_seed);
    for (std::size_t i = 0; i < plan.leg_count; ++i) {
        // 计划槽的 ref 与发送循环实际分配的 `OrderRef` 必须一致（同一 `first_order_ref`
        // 基数），否则键对不上、每条回报都走「未登记 leg」兜底，计划集失去意义。
        report_filter_->add_planned_leg(
            req.order_id, ReportFilter::PlannedLeg{.order_ref = std::to_string(
                                                       first_order_ref + static_cast<int64_t>(i)),
                                                   .position_effect = plan.legs[i].position_effect,
                                                   .volume = plan.legs[i].volume});
    }
}

void AccountSession::drop_planned_legs_from(DzOrderId order_id,
                                            int64_t first_order_ref,
                                            std::size_t from_index,
                                            std::size_t leg_count) {
    for (std::size_t pending = from_index; pending < leg_count; ++pending) {
        report_filter_->drop_planned_leg(
            order_id, std::to_string(first_order_ref + static_cast<int64_t>(pending)));
    }
}

void AccountSession::rollback_parent_mappings(DzOrderId order_id) {
    order_ref_map_.erase_strategy(order_id);
    order_ref_map_.erase_parent_effect(order_id);
}

void AccountSession::place_order(const DzOrderReq& req) {
    if (reject_unsupported_order_enums(req)) {
        return;
    }
    if (!is_ready()) {
        SPDLOG_WARN("td place_order rejected, not ready | account={} state={}", account_id_,
                    magic_enum::enum_name(state_machine_.state()));
        reject_order(req,
                     std::format("交易未就绪: {}", magic_enum::enum_name(state_machine_.state())));
        return;
    }
    // 暂停交易（#586 / 合规文档 5.5.1 条 / ADR 0070 决策 7）：只拦报单，**不拦撤单**。
    //
    // 位置刻意在就绪检查之后、一切下单校验之前：暂停是「整账户级」的行政决定，用户的意图
    // 是「这个账户什么都别报」，因此理由文案必须是「账户已暂停交易」而不是「风控拒绝」或
    // 「未知合约」——后者会让运维去查错误的地方。同时它在风控检查之前：暂停的语义强于风控，
    // 且不写 `RISK_REJECT`（那是拦截规则的举证面，暂停不是风控规则）。
    //
    // **不经过** `check_order_risk`、不进合规计数器：本次一个报文都没发出去，若计入
    // 「报单笔数」会让 §5.2.2 的举证面把「被本地拦下的单」算成柜台收到的报文。
    // `reject_order` 仍推 `ORDER_REPORT(Rejected)` 并落库——ADR 0070 决策 5 要求的双重证据。
    if (trading_paused_) {
        SPDLOG_WARN("td place_order rejected: trading paused | account={} order_id={}", account_id_,
                    req.order_id);
        reject_order(req, "账户已暂停交易");
        return;
    }
    auto it = instrument_exchange_map_.find(req.instrument_id);
    if (it == instrument_exchange_map_.end()) {
        SPDLOG_WARN("td place_order rejected: instrument not found | account={} instrument={}",
                    account_id_, req.instrument_id);
        reject_order(req, std::format("未知合约: {}", req.instrument_id));
        return;
    }
    // 持仓快照只查一次: 拆单规划要用 (#576 不新增热路径查找).
    const auto holding_it = holdings_.find(req.instrument_id);
    // 下单热路径读**已拍平的扁平结果**（#579 / ADR 0068 决策 3）：一次指针解引用，零次额外
    // 查找、零次 optional 判断。规则块为空（会话尚未注入快照）时退化为「无规则」——
    // AUTO 会按 InvalidRules 拒单，风控不再拦截，绝不替配置层猜一个默认值。
    const ResolvedRules* const resolved = it->second.resolved_rules;

    // 指令检查（合规 §5.4.1 / #584）：开关与阈值**全部来自拍平结果**（ADR 0068 决策 9：
    // `risk_control_enabled` 是输入、`risk_enabled` 是有效值，不存在第二个独立开关）。
    // 合约字段从同一次查表的 `InstrumentBrief` 取（#578 预计算），不二次查找。
    const RiskContext risk_ctx{
        .enabled = resolved != nullptr && resolved->risk_enabled,
        .price_tick = it->second.price_tick,
        .volume_multiple = it->second.volume_multiple,
        .max_order_volume = resolved != nullptr ? resolved->max_order_volume : 0,
        .max_order_value = resolved != nullptr ? resolved->max_order_value : 0.0,
        .max_limit_order_volume = it->second.max_limit_order_volume,
        .max_market_order_volume = it->second.max_market_order_volume,
    };
    if (auto rej = check_order_risk(req, risk_ctx)) {
        SPDLOG_WARN("td place_order rejected by risk gate | account={} rule={} reason={}",
                    account_id_, rej->rule_name, rej->reason);
        reject_order(req, std::format("风控拒绝: {}", rej->reason));
        write_risk_reject(account_id_, rej->rule_name, rej->reason);
        return;
    }

    // 拆单规划 (#576): 纯函数决定「发几笔、每笔什么开平/方向/量/价」。显式开平标志直通为
    // 单 leg；AUTO 按顺序表解析（#580 骨架 / #581 完整多 leg：最多 3 个 leg）。
    const PositionHolding* holding = holding_it != holdings_.end() ? &holding_it->second : nullptr;
    const OrderPlanRules* plan_rules = resolved != nullptr ? &resolved->order_plan_rules : nullptr;
    // 合约静态能力同一次查表取全（#578 预计算）：`split_today_yd` 决定 AUTO 是否塌缩今昨，
    // `product_class` 决定 AUTO 是否被 fail-closed 白名单拦下。两者都在 `InstrumentBrief` 里。
    const OrderPlanContext plan_ctx{
        .split_today_yd = it->second.split_today_yd,
        .product_class = static_cast<std::int8_t>(it->second.product_class),
    };
    const OrderPlan plan =
        plan_order(req, holding, plan_rules != nullptr ? *plan_rules : OrderPlanRules{}, plan_ctx);
    if (plan.plan_error != PlanError::None) {
        SPDLOG_WARN("td place_order rejected: order plan failed | account={} order_id={} reason={}",
                    account_id_, req.order_id, plan_error_code(plan.plan_error));
        reject_order(req, std::format("下单规划失败: {}", plan_error_remark(plan.plan_error)));
        return;
    }
    if (plan.leg_count == 0) {
        // 契约违例（plan_error == None 却没有 leg）= 规划层与发单层漂移。拒单而不是静默空转：
        // 静默空转会让调用方看到「委托被接受」而柜台一笔都没收到。
        SPDLOG_ERROR("td place_order rejected: empty order plan | account={} order_id={}",
                     account_id_, req.order_id);
        reject_order(req, "下单规划为空");
        return;
    }
    // 发单点前判空（与 cancel_order 同形态）：api_ 只能由 open() 创建；缺 api_ 时
    // 记 ERROR 并拒单，绝不解引用空指针。生产 Ready 态必有 api_，走到这里是环境异常。
    if (api_ == nullptr) {
        SPDLOG_ERROR("td place_order failed: api is null | account={} order_id={}", account_id_,
                     req.order_id);
        reject_order(req, "交易接口未初始化");
        return;
    }

    // 逐 leg 发送 (设计 §9.4)：每个 leg 独立 order_ref / request_id / 撤单定位（ADR 0067
    // 决策 3）。#581 起一次可执行 1~3 次（AUTO 平今 + 平昨 + 补开仓）。
    //
    // **建 leg 前先把父单与其全部计划 leg 登记进重放过滤器**（#581）：父单聚合需要「全部
    // leg」这个输入，只按已回报的 leg 聚合会让「3 个 leg 只回了第 1 个且全成」立刻判成
    // 父单 ALL_TRADED（见 `ReportFilter` 类注释）。登记必须在**任何一条 leg 发出之前**完成，
    // 否则首条 leg 的回报可能先到、被当成一个单 leg 的父单。
    //
    // 本父单第一条 leg 将使用的 order_ref 基数。循环里每次 `++order_ref_`，因此第 i 个 leg 的
    // ref = `first_order_ref + i`。计划登记（下面 seed）与失败回滚**共用这一条公式**，避免两处
    // 各算一遍而漂移（第一版回滚用了已递增后的 `order_ref_` 再加偏移，差 1，回滚的 leg 对不上）。
    const int64_t first_order_ref = order_ref_ + 1;
    // 已成功发出的 leg 数（失败回滚时据此判断「整笔拒单」还是「部分发出」）。
    std::size_t sent_legs = 0;

    // 父单骨架 + 全部计划 leg 预登记（`seed_order_plan`）：必须在任何一条 leg 发出前完成。
    seed_order_plan(req, it->second.exchange_id, plan, first_order_ref);
    for (std::size_t i = 0; i < plan.leg_count; ++i) {
        const PlannedLeg& leg = plan.legs[i];
        // order_ref 递增 (设计 §9.4)
        ++order_ref_;
        OrderBuildContext build_ctx{};
        build_ctx.account_id = account_id_;  // CTP InvestorID 与 UserID 同值 (ADR 0056)
        build_ctx.order_ref = order_ref_;
        build_ctx.request_id = ++request_id_;
        build_ctx.exchange_id = it->second.exchange_id;

        // leg 只承载拆单决策；路由字段仍取原请求，映射层按一笔完整委托构造报文。
        DzOrderReq leg_req = req;
        leg_req.direction = leg.direction;
        leg_req.position_effect = leg.position_effect;
        leg_req.volume = leg.volume;
        leg_req.price = leg.price;
        CThostFtdcInputOrderField input{};
        if (auto mapped = to_input_order_field(leg_req, build_ctx); mapped.has_value()) {
            input = *mapped;
        } else {
            // 前置校验已挡住不支持的枚举; 走到这里说明映射层与校验集合漂移了 —— 仍然拒单,
            // 绝不退回「兜底成限价/开仓」把错误指令发给交易所.
            SPDLOG_ERROR(
                "td place_order rejected: unmappable order | account={} order_id={} "
                "order_ref={} price_type={} position_effect={} sent_legs={}",
                account_id_, req.order_id, order_ref_, static_cast<int>(leg_req.price_type),
                static_cast<int>(leg_req.position_effect), sent_legs);
            // 与本 leg 的**发送失败**同一处置（见下方 `ret != 0` 分支的注释）：这条 leg 从未
            // 存在，从计划集移除；若前面已有 leg 发出，绝不整笔拒单（整笔写终态会让后续 leg
            // 的回报被终态吸收，成交静默丢失）。未发出的后续 leg 计划槽同样一并移除。
            drop_planned_legs_from(req.order_id, first_order_ref, i, plan.leg_count);
            if (sent_legs == 0) {
                rollback_parent_mappings(req.order_id);
                reject_order(req, "无法映射为柜台委托");
                return;
            }
            SPDLOG_ERROR(
                "td place_order partially unmappable | account={} order_id={} sent_legs={} "
                "planned_legs={}",
                account_id_, req.order_id, sent_legs, plan.leg_count);
            return;
        }
        // BrokerID 单独填 (CTP 要求, to_input_order_field 不填)
        copy_string(input.BrokerID, broker_id_.c_str(), true);

        // 映射表登记: order_ref -> DzOrderId (发单前登记, 防止 OnRtnOrder 先到)
        // C1: OrderRefMap 内部归一化为 12 位补零格式, 与 CTP 回传格式一致
        //
        // #810: 带上**本会话**的会话坐标。CTP 的 `OrderRef` 唯一性作用域是
        // (FrontID, SessionID)，本进程内盘内重连会换一套会话号且号段可能复用（`MaxOrderRef`
        // 按会话给），不带会话维度就会与上一会话的同号委托互相覆盖。
        // 登录响应尚未到达时 `session_*_` 仍为 0 → 落「会话未知」档，与旧行为等价。
        std::string order_ref_str = std::to_string(order_ref_);
        order_ref_map_.insert_by_order_ref(session_key(), order_ref_str, req.order_id);
        // 回报回填: DzOrderId -> strategy_id (on_rtn_order/on_rtn_trade 回填用)
        order_ref_map_.insert_strategy(req.order_id, req.strategy_id);
        // 父单开平语义（#580 / ADR 0069 Consequences）：回报里 leg 的真实开平是 td 内部事实，
        // 策略侧看到的是父单——它必须保留用户传入的 `AUTO`。只在 AUTO 时登记（显式标志时
        // 两者相同，多存一份会造成「哪份是真相」的歧义）。
        order_ref_map_.insert_parent_effect(req.order_id, req.position_effect);

        // **本地预冻结**（#582）：「发单即冻结」。在 `ReqOrderInsert` **之前**把这条 leg
        // 写进活动委托表（状态 `Submitting`），回报到达时由 `apply_order` 用真实值覆盖同一条
        // 记录（同一 `order_ref` 键）——部分成交后余量准确释放、终态后整条移除，
        // `recompute_frozen()` 一行都不用改。
        //
        // 时序刻意放在 `ReqOrderInsert` 之前而不是之后：`ret == 0` 只表示「请求已发出去」，
        // 而柜台受理与回报之间还有几十毫秒。若等 ret 再冻，这几十毫秒里并发进来的第二笔平仓
        // 仍会读到偏大的可用量，本票要消除的竞态就还在（只是窗口变窄，仍不可测）。
        // 代价是 `ret != 0` 时必须显式回滚——那条分支已经存在（见下面的 release 调用）。
        //
        // 三道前置与 `on_rtn_order` 的冻结推导**完全同义**（否则两条路径会得出不同冻结）：
        // `position_baseline_ready_`（无基准就没有可冻的持仓口径）、套利/组合合约跳过
        // （组合持仓行本身不入账）、开仓/未知开平不冻（由 `apply_pre_freeze` 决定）。
        PositionHolding* const freeze_holding =
            (position_baseline_ready_ && !is_spread_instrument(req.instrument_id))
                ? ensure_holding(req.instrument_id, it->second.exchange_id)
                : nullptr;
        pre_freeze_leg(freeze_holding, order_ref_str, leg);

        int ret = api_->ReqOrderInsert(&input, build_ctx.request_id);
        if (ret != 0) {
            SPDLOG_ERROR("td req order insert failed | account={} ret={} order_id={} order_ref={}",
                         account_id_, ret, req.order_id, order_ref_);
            // 只回滚**这条 leg 自己**的登记（`order_ref -> order_id` 与计划集槽）。
            //
            // `strategy_id` 与父单开平是**父单级**登记，不能在这里撤掉：多 leg 时前序 leg 已经
            // 真实发出，它们的回报还要靠这两项回填策略归因与父单 AUTO 语义。撤掉会让「部分
            // leg 已发出」的父单在回报里丢掉 strategy_id、并把 leg 的真实开平当成父单语义。
            // #810: 按**本会话**精确回滚 —— 不要用「清全部会话」的重载。会话坐标在
            // `ReqOrderInsert` 前 40 行的登记处（`insert_by_order_ref(session_key(), …)`）
            // 已经知道，这里没有任何理由去猜。清全部会话会连带删掉**对端会话**里合法的同名
            // 条目：进程重启后登录日装载按 `ext` 的会话坐标把上一会话的行重建进精确档，而新
            // 会话的 `order_ref_` 从 0 起号、`MaxOrderRef` 又按会话给 —— 新会话第一笔 leg 拿到
            // 与旧会话相同的 ref 是常态（正是本票的复现形态）。那一笔发失败时若把旧会话条目
            // 一起删掉，CTP 重放旧委托就会双双 miss → 判成外部单挂新 `order_id`，本票要消的
            // 错误从回滚路径重新长回来。
            order_ref_map_.erase_by_order_ref(session_key(), order_ref_str);
            // 本地预冻结的回滚（#582）：这条 leg 从未真正发出，它的冻结必须立即释放。
            // 只撤这一条 —— 多 leg 拆单里前序 leg 已真实发出，它们的冻结必须留着。
            release_pre_freeze(freeze_holding, order_ref_str);
            const bool any_leg_sent = sent_legs > 0;
            report_filter_->drop_planned_leg(req.order_id, order_ref_str);
            // 后续所有 leg 也不再发送：发送被拒（非 0）通常意味着通道/流控层面的问题，
            // 继续逐笔试发只会把同一条错误刷 N 遍，并让「哪些 leg 真的发出去了」更难看懂。
            // 它们的计划槽必须一并移除——否则父单聚合会永远等着一批永不到达的 leg，
            // 停在非终态、冻结永不释放。
            drop_planned_legs_from(req.order_id, first_order_ref, i + 1, plan.leg_count);
            if (!any_leg_sent) {
                // 一条都没发出去：父单级登记一并回滚，整笔拒单（与 #580 起的行为一致）。
                rollback_parent_mappings(req.order_id);
                reject_order(req, std::format("CTP 下单失败: ret={}", ret));
                return;
            }
            // **部分 leg 已发出**（多 leg 拆单的失败面）：绝不能整笔拒单。
            //
            // 整笔写 `REJECTED` 会造出一个用户不可见的分裂态：柜台那边已经有 leg 真实挂着/
            // 成交，而 `orders` 与策略侧看到的是「已拒绝」；更糟的是父单一旦落成终态，后续
            // 这些 leg 的回报会被终态吸收（ADR 0067 决策 6），成交彻底丢失 → 策略以为一笔
            // 没成，实际敞口已经变了。这类静默分裂正是本票要消除的形态。
            //
            // 正确处理：已发出的 leg 照常聚合（未发出的已从计划集移除，不进 Σ leg 委托量）。
            // 不推拒单帧（委托确实成立了一部分），只记 ERROR 留证；父单最终状态由后续 leg
            // 回报经聚合转移函数给出（大概率 `PART_TRADED_CANCELLED` 或 `ALL_TRADED`）。
            SPDLOG_ERROR(
                "td req order insert partially failed | account={} ret={} order_id={} "
                "order_ref={} sent_legs={} planned_legs={}",
                account_id_, ret, req.order_id, order_ref_, sent_legs, plan.leg_count);
            return;
        }
        ++sent_legs;

        // 合规监测（#585 / ADR 0070 决策 2/3）：报单笔数按**柜台报文（leg）**计——一笔 AUTO
        // 拆 3 leg 就是 3 笔，与 dzweb 既有父单口径的 `total_orders` 并存不复用。必须在
        // `ret == 0`（报文真的发出去）之后调用：本地拒单 / 发送失败不是报单笔数。
        // 重复报单判定在模块内部由开关门控（ADR 0070：该项有键构造成本，放在开关后面）。
        emit_compliance_alerts(compliance_.on_order_sent(ComplianceOrderEvent{
            .order_id = req.order_id,  // 同一父单自己的 leg 之间不算重复（AUTO 拆单）
            .instrument_id = req.instrument_id,
            .direction = leg.direction,
            .volume = leg.volume,
            .price = leg.price,
            .price_tick = it->second.price_tick,
            // 分类按该 leg 解析后的开平：AUTO 父单保留 AUTO，不能用来分「重复开仓/平仓」。
            .is_open = leg.position_effect == DZ_POSITION_EFFECT_OPEN,
        }));
        // 重复撤单的判定键 = 父单四元组（撤单请求本身只带 order_id）。首条 leg 发出成功时
        // 登记一次即可——父单成立之后才可能被撤。**开关关闭时不构造这个键**（判定键的构造
        // 成本放在开关后面，ADR 0070 Consequences）；代价是「关风控期间下的单在开关打开后
        // 被撤」不参与重复撤单判定（只计数），与「关风控时不做重复检测」同源。
        if (sent_legs == 1 && risk_ctx.enabled) {
            compliance_.remember_cancel_key(
                req.order_id, make_compliance_key(req.instrument_id, req.direction, req.volume,
                                                  req.price, it->second.price_tick));
        }

        // C4/#583: 登记**这条 leg** 的撤单定位上下文, 供 cancel_order 逐 leg 反向查找.
        // 此刻还没有 OrderSysID（要等柜台回报）, 因此先登记方式 B 需要的全部字段:
        // order_ref（12 位补零, 与 to_input_order_field 下单格式一致）+ 本会话 front_id/session_id
        // （登录响应值 —— 刚提交、回报未到时只能靠它们定位）。回报到达后 on_rtn_order 按回报
        // 原样覆盖并补上 OrderSysID, 后续撤单改走与会话无关的方式 A。
        // `OrderRefMap` 按 (父单 order_id, order_ref) 存储: N 个 leg 各占一条，互不覆盖
        // （单槽旧实现下 AUTO 拆 3 leg 只留得下最后一笔，撤单只能撤 1 个 leg —— #583 修的它）。
        CancelContext cancel_ctx{.order_ref = std::format("{:012}", order_ref_),
                                 .order_sys_id = {},
                                 .exchange_id = it->second.exchange_id,
                                 .instrument_id = req.instrument_id,
                                 .front_id = session_key().front_id,
                                 .session_id = session_key().session_id};
        order_ref_map_.insert_cancel_context(req.order_id, cancel_ctx);

        SPDLOG_INFO(
            "td order submitted | account={} order_id={} order_ref={} instrument={} volume={}",
            account_id_, req.order_id, order_ref_, req.instrument_id, leg.volume);
    }
}

CancelOutcome AccountSession::cancel_order(DzOrderId order_id) {
    if (!is_ready()) {
        SPDLOG_WARN("td cancel_order rejected, not ready | account={} state={} order_id={}",
                    account_id_, magic_enum::enum_name(state_machine_.state()), order_id);
        return CancelOutcome::NothingToCancel;
    }
    const CancelSendResult result = cancel_parent_legs(order_id);
    record_cancel_sent(order_id, result);
    if (result.candidates == 0) {
        return CancelOutcome::NothingToCancel;
    }
    if (result.failed == 0) {
        return CancelOutcome::AllSent;
    }
    // 部分发出（含一条都没发出）：有可撤 leg 但没全发出去，需要人看日志。级别 WARN 而非
    // ERROR —— 单条 leg 的失败原因已经在该 leg 的 ERROR 日志里，这里只给汇总。
    SPDLOG_WARN(
        "td cancel partially submitted | account={} order_id={} sent={} failed={} candidates={}",
        account_id_, order_id, result.sent, result.failed, result.candidates);
    return CancelOutcome::PartiallySent;
}

AccountSession::CancelSendResult AccountSession::cancel_parent_legs(DzOrderId order_id) {
    CancelSendResult result;
    // C4: 反向查找该父单**全部 leg** 的撤单定位上下文 (下单 / 柜台回报 / 登录日装载三个来源).
    const std::vector<CancelContext>* contexts = order_ref_map_.find_cancel_contexts(order_id);
    if (contexts == nullptr) {
        // #788: 没有定位上下文**不等于**失败 —— 先看重放过滤器里的父单聚合状态：已终态的
        // 父单确实没有可撤的东西（典型：本地拒单从未发出，重启后无定位字段可重建），按
        // 「全部 leg 已终态」归 `skipped`；只有无法证明已结束（无终态行 / 仍有未终态 leg）
        // 才归 `context_missing` → 批量 `failed`（一条都没尝试，不能报「已结束，无需撤」）。
        if (const OrderRecord* parent = report_filter_->find_order(order_id);
            parent != nullptr && is_terminal_order_status(parent->base.status)) {
            SPDLOG_INFO(
                "td cancel_order has no locator but parent terminal | account={} order_id={} "
                "status={}",
                account_id_, order_id, static_cast<int>(parent->base.status));
            return result;  // candidates == 0 → 调用方归 skipped
        }
        SPDLOG_WARN("td cancel_order rejected: order_id not found | account={} order_id={}",
                    account_id_, order_id);
        result.context_missing = true;
        return result;
    }
    // 候选 leg = 该父单**未终态** leg（#583 / ADR 0067 决策 5）：撤单 = 逐 leg 各发一次请求。
    // 已终态 leg 跳过是正常路径（用户点撤单时该 leg 已成交/已撤），不占柜台撤单流控。
    //
    // 终态事实在重放过滤器里（leg 槽的状态唯一真相源）；过滤器没有该父单时（本日基准尚未
    // 建立 / 父单不在基准里）拿不到终态，退化为对已登记上下文全集保守尝试 —— 宁可让柜台回
    // 一次「已结束」也不要因为缺状态信息直接拒绝撤单。
    std::vector<std::string> leg_refs;
    bool status_known = false;
    if (std::optional<std::vector<std::string>> refs = report_filter_->active_leg_refs(order_id);
        refs.has_value()) {
        status_known = true;
        leg_refs = std::move(*refs);
    }
    if (!status_known) {
        leg_refs.reserve(contexts->size());
        for (const CancelContext& ctx : *contexts) {
            leg_refs.push_back(normalize_order_ref(ctx.order_ref));
        }
    } else {
        // 数据面防御（#583 审查收敛）：上下文里有、但过滤器**连槽都没有**的 leg 状态未知，
        // 不能因为 active_leg_refs 没列它就静默漏撤（那会返回 AllSent 却少撤一条）。
        // 过滤器有槽但已终态的 leg 才是正常跳过。
        const std::vector<std::string> known = report_filter_->known_leg_refs(order_id);
        for (const CancelContext& ctx : *contexts) {
            const std::string ref = normalize_order_ref(ctx.order_ref);
            if (ref.empty()) {
                continue;
            }
            if (std::find(leg_refs.begin(), leg_refs.end(), ref) != leg_refs.end()) {
                continue;
            }
            if (std::find(known.begin(), known.end(), ref) != known.end()) {
                continue;  // 已终态：正常跳过，不占柜台撤单流控
            }
            SPDLOG_WARN(
                "td cancel_order leg missing from report filter, attempt anyway | account={} "
                "order_id={} order_ref={}",
                account_id_, order_id, ref);
            leg_refs.push_back(ref);
        }
    }
    if (leg_refs.empty()) {
        // 全部 leg 已终态: 正常竞态（单已被成交/撤销吃掉）。不发送、不报错。
        SPDLOG_INFO("td cancel_order has no active leg | account={} order_id={} legs={}",
                    account_id_, order_id, contexts->size());
        return result;
    }
    result.candidates = leg_refs.size();
    // 执行环境缺失放在「无可撤」之后判断：全 leg 已终态时根本没东西可发，不应因 api_ 缺失
    // 报成「部分发出」。生产 Ready 态必有 api_，走到这里说明环境异常 —— 有可撤 leg 却一条都
    // 发不出去 → 全部计入 failed（调用方据此分级日志，故障信号不丢）。
    if (api_ == nullptr) {
        SPDLOG_ERROR("td cancel_order failed: api is null | account={} order_id={} legs={}",
                     account_id_, order_id, leg_refs.size());
        result.failed = leg_refs.size();
        return result;
    }

    for (const std::string& leg_ref : leg_refs) {
        const CancelContext* ctx = order_ref_map_.find_cancel_context(order_id, leg_ref);
        if (ctx == nullptr) {
            // 数据面不一致（过滤器列出的 leg 在定位表里缺失）：该 leg 撤不掉，记 ERROR 留证。
            SPDLOG_ERROR(
                "td cancel_order leg context missing | account={} order_id={} order_ref={}",
                account_id_, order_id, leg_ref);
            ++result.failed;
            continue;
        }
        // 定位方式选择与请求构造在纯函数里 (td_ctp_mapping.h), 便于对字段完整性逐项断言。
        // 先递增计数器再构造: 构造失败 (本地失败) 只留下计数器空档 —— CTP 只要求
        // OrderActionRef 递增, 不要求连续, 因此失败尝试不占用柜台语义。
        CancelBuildContext build_ctx{.account_id = account_id_,
                                     .broker_id = broker_id_,
                                     .order_action_ref = ++order_action_ref_,
                                     .request_id = ++request_id_};
        std::optional<CThostFtdcInputOrderActionField> built =
            to_input_order_action_field(*ctx, build_ctx);
        if (!built.has_value()) {
            // 本地失败 + 明确记录, **不发半填请求** —— 半填请求只会被柜台拒绝, 还白占流控配额;
            // 且现场 (各定位字段与来源) 留在日志里, 否则用户只看到「点了没反应」.
            // 单条 leg 的本地失败不阻断其它 leg（父单部分可撤时仍要尽力撤掉可撤的）。
            const bool missing_common_field =
                ctx->exchange_id.empty() || ctx->instrument_id.empty();
            SPDLOG_ERROR(
                "td cancel_order leg rejected | account={} order_id={} order_ref={} reason={} "
                "locator={} order_sys_id=\"{}\" exchange_id={} instrument_id={} "
                "front_id={} session_id={}",
                account_id_, order_id, leg_ref,
                missing_common_field ? "missing_common_field" : "no_usable_locator",
                magic_enum::enum_name(choose_cancel_locator(*ctx)), ctx->order_sys_id,
                ctx->exchange_id, ctx->instrument_id, ctx->front_id, ctx->session_id);
            ++result.failed;
            continue;
        }
        CThostFtdcInputOrderActionField& action = *built;

        // 请求编号传参 = 结构体 RequestID (同一编号; CTP 用结构体字段, nRequestID 供 OnRspError
        // 路由)
        int ret = api_->ReqOrderAction(&action, build_ctx.request_id);
        if (ret != 0) {
            SPDLOG_ERROR("td req order action failed | account={} ret={} order_id={} order_ref={}",
                         account_id_, ret, order_id, ctx->order_ref);
            ++result.failed;
            continue;
        }
        ++result.sent;
        // 落日志时把「用了哪种定位」写清楚: 重连后撤单是否走了方式 A 是排查本缺陷的唯一证据.
        SPDLOG_INFO(
            "td cancel submitted | account={} order_id={} locator={} order_sys_id=\"{}\" "
            "order_ref={} front={} session={} order_action_ref={}",
            account_id_, order_id, magic_enum::enum_name(choose_cancel_locator(*ctx)),
            ctx->order_sys_id, ctx->order_ref, ctx->front_id, ctx->session_id,
            build_ctx.order_action_ref);
    }
    return result;
}

void AccountSession::record_cancel_sent(DzOrderId order_id, const CancelSendResult& result) {
    // 合规监测（#585 / ADR 0070 决策 3）：撤单笔数按实际发出的报文（leg）计——部分失败时
    // 只计真正发出去的那几条（没发出去的不是撤单报文）。重复撤单按父单判一次，不因 leg
    // 数放大；判定键在下单时登记。`on_cancel_sent` 自带 `legs_sent <= 0` 的早退（不计数、
    // 不判重），因此批量撤单里「匹配到但一条都没发出去」的父单不会污染 §5.2.3 的举证面。
    emit_compliance_alerts(
        compliance_.on_cancel_sent(order_id, static_cast<std::int32_t>(result.sent)));
}

AccountSession::BatchCancelCounts AccountSession::cancel_orders_batch(
    const std::string& instrument_id) {
    BatchCancelCounts counts;  // executed 默认 false：未就绪 = 没执行
    if (!is_ready()) {
        // 未就绪时一条都撤不了。**不把 0 当结果**：`executed` 留 false，调用方（`TdApi`）
        // 把 RSP 的 `error_id` 置非 0 而不是报「匹配到 0 笔、成功」——后者会让用户以为
        // 确实没有可撤的单（契约 rest §2.9.8 的「不用 0 冒充数据」在写端点的同一口径）。
        SPDLOG_WARN("td batch cancel rejected, not ready | account={} state={}", account_id_,
                    magic_enum::enum_name(state_machine_.state()));
        return counts;
    }
    counts.executed = true;
    const std::vector<int64_t> parents =
        report_filter_->parents_in_batch_cancel_scope(trading_day_, instrument_id);
    counts.matched = static_cast<int32_t>(parents.size());
    if (parents.empty()) {
        SPDLOG_INFO("td batch cancel matched nothing | account={} instrument={}", account_id_,
                    instrument_id);
        return counts;
    }
    for (const int64_t order_id : parents) {
        const CancelSendResult result = cancel_parent_legs(order_id);
        record_cancel_sent(order_id, result);
        counts.leg_failed += static_cast<int32_t>(result.failed);
        if (result.sent > 0) {
            ++counts.accepted;
        } else if (result.context_missing) {
            // **定位上下文缺失 ≠ 已结束**：`OrderRefMap` 查不到该父单（不是本平台发出的单，
            // 或登录日装载没重建它），一条都没尝试。必须算 `failed`——归进 `skipped` 会让
            // 用户看到「已结束，无需撤」，而那笔单可能还挂在柜台上。
            SPDLOG_WARN("td batch cancel parent without locator | account={} order_id={}",
                        account_id_, order_id);
            ++counts.failed;
        } else if (result.candidates == 0) {
            // 没有可撤的 leg：全部已终态（含范围枚举与发送之间刚好终态的竞态），或本地拒单
            // 从未发出过。正常跳过，不是失败——「已跳过 m 笔」=「这 m 笔已结束，不需要再撤」。
            ++counts.skipped;
        } else {
            // 有可撤 leg 但一条都没发出去（定位失败 / 柜台拒绝发送 / 无执行环境）：要排查。
            ++counts.failed;
        }
    }
    SPDLOG_INFO(
        "td batch cancel done | account={} instrument={} matched={} accepted={} skipped={} "
        "failed={} leg_failed={}",
        account_id_, instrument_id, counts.matched, counts.accepted, counts.skipped, counts.failed,
        counts.leg_failed);
    return counts;
}

void AccountSession::set_trading_day(int32_t trading_day) {
    if (trading_day != trading_day_) {
        // 跨交易日: 上一交易日的实时回报柜台时间不再可比 (时间戳含交易日), 清掉基准.
        last_live_report_epoch_s_ = 0;
        // 合规计数按交易日累计（#585 / ADR 0070 决策 3）：日切清零，唯一重置点就是这里
        // （「日切」真实语义 = 重登时 set_trading_day，没有零点定时器）。同日重登不清零
        // ——当天真实笔数就是真实笔数。
        compliance_.reset();
    }
    trading_day_ = trading_day;
    // 每单成交累计只含当日成交 (契约 §3): 跨日后上一交易日的累计必须清空, 否则会话
    // 存活跨日时均价会混入昨日成交 (重启场景由 load_trading_day_baseline 重新 seed).
    // 登录链次序 = set_trading_day → load_trading_day_baseline, 清空后由装载重建, 安全.
    order_avgs_ = OrderTradeAvgTracker{};
    for (auto& [inst, h] : holdings_) {
        auto ch = h.on_day_switch();
        if (ch.long_changed) push_position(h, DZ_DIRECTION_LONG);
        if (ch.short_changed) push_position(h, DZ_DIRECTION_SHORT);
    }
    SPDLOG_INFO("td trading day updated | account={} trading_day={}", account_id_, trading_day);
}

bool AccountSession::request_cross_day_logout(ReportTradingDayVerdict verdict,
                                              const char* report_day) {
    // 单次语义: 判死后本条回报已丢弃, TdApi::dispatch 会在本次事件处理完后拆会话; 之后同账户
    // 的残留事件走 dispatch 的 unknown-account WARN 兜底, 不再记 ERROR / 推通知 —— 逐条刷
    // ERROR / 通知会把前端通知环打爆 (与持续性异常限频同一口径). 返回值 = 是否本次首次判死
    // (调用方据此决定要不要记 ERROR 日志).
    if (verdict == ReportTradingDayVerdict::Match) {
        return false;  // 调用方只对非 Match 调用; 防御性返回 false (不置请求、不记日志)
    }
    if (cross_day_logout_requested_) {
        return false;
    }
    cross_day_logout_requested_ = true;
    // 主动登出是破坏性事件: ERROR + 弹窗 (登出后由自动调度在下一个 login_time 重登).
    // 经安全通知出口推送：notify_ 抛异常只记日志，不穿透回报 handler。
    const std::string message = cross_day_logout_message(verdict, trading_day_, report_day);
    push_notification(TdNotification{DZ_NOTIFY_ERROR, /*popup=*/true, message}, message,
                      "td cross day logout notify failed");
    return true;
}

void AccountSession::repush_last_records() {
    // Task 6 (spec §4.2 "最后一条重推"): 在 Ready 广播之后 (另一帧时机) 调用.
    // 从过滤器基准镜像取当日最后一条委托/成交, 带原 seq **直接写帧**:
    // 不经过滤器 (已是基准最新态, 再 check 会因同字段集被吞)、不落库 (DB 已含该记录).
    // 角色 = 保证到达的触发帧: 重放全被吞 / 行情安静时, 登录后必有一帧带 seq 到来,
    // 把消费端"断档挂到开盘"收成"登录完成即自愈". 无记录则不推 (无断档可能).
    // 终检发现 6: 委托/成交各自取最新会推两条帧 — 成交 seq < 委托 seq (常见) 时,
    // 低 seq 帧后到会被消费端 detect_reset 误判倒退, 触发全账户 rebuild (结果正确
    // 但开销 + 噪声, 且 reset 清 applied_trades)。只推两帧中 seq 较大的一条:
    // 消费端 last_applied 低于它才需要触发帧, 推大 seq 一条已覆盖该目的且无伪倒退.
    try {
        const DzOrderReport* latest_order = report_filter_->find_latest_order();
        const DzTradeReport* latest_trade = report_filter_->find_latest_trade();
        if (latest_order != nullptr &&
            (latest_trade == nullptr || latest_order->seq >= latest_trade->seq)) {
            platform::write_struct(event_writer_, DZ_FRAME_ORDER_REPORT, *latest_order);
            SPDLOG_DEBUG("td repush last order | account={} order_id={} seq={}", account_id_,
                         latest_order->order_id, latest_order->seq);
        } else if (latest_trade != nullptr) {
            platform::write_struct(event_writer_, DZ_FRAME_TRADE_REPORT, *latest_trade);
            SPDLOG_DEBUG("td repush last trade | account={} trade_id={} seq={}", account_id_,
                         latest_trade->trade_id, latest_trade->seq);
        }
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td repush last records failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

void AccountSession::delete_event(Event& event) noexcept {
    if (event.data == nullptr) return;
    // td 关心的事件走 td_delete_event_data:
    //   - td 类型 (>=100)
    //   - OnFrontConnected / OnFrontDisconnected (td 进程用 td 版本 Field, 不可走 md 路径)
    // 其他 md 类型 (3, 4-13) 走 Event::delete_data (md 内联)
    if (static_cast<int16_t>(event.type) >= 100 || event.type == EventType::OnFrontConnected ||
        event.type == EventType::OnFrontDisconnected) {
        td_delete_event_data(event);
    } else {
        event.delete_data();
    }
}

// ============================================================================
// 内部辅助: CTP 请求
// ============================================================================

void AccountSession::req_authenticate() {
    CThostFtdcReqAuthenticateField f{};
    copy_string(f.BrokerID, broker_id_.c_str(), true);
    fill_account_id(f.UserID, sizeof(f.UserID), account_id_);
    copy_string(f.AppID, app_id_.c_str(), true);
    copy_string(f.AuthCode, auth_code_.c_str(), true);
    int ret = api_->ReqAuthenticate(&f, ++request_id_);
    if (ret != 0) {
        SPDLOG_ERROR("td req authenticate failed | account={} ret={}", account_id_, ret);
        return;
    }
    state_machine_.on_req_authenticate();
    // 认证超时（生产 10s；测试可缩短到 0 走真 TimerQueue 回调）
    uint64_t gen = generation_;
    login_timer_id_ = timer_queue_.schedule_after(auth_timeout_, [this, gen]() {
        if (gen != generation_) return;
        on_auth_timeout();
    });
}

void AccountSession::on_auth_timeout() {
    // 生产由 TimerQueue 在 10s 后回调; 测试经 expire_auth_timeout_for_test 注入同一收口.
    // 已离开 Authenticating (响应已到 / 已断线 / 已登出) 时忽略迟到超时: 此时弹窗对不上
    // 界面状态, 也不该把已前进的链硬拽回失败态。
    if (state_machine_.state() != TdState::Authenticating) return;
    SPDLOG_ERROR("td authenticate timeout | account={}", account_id_);
    // #489 并入 #494: 超时与柜台拒绝同等对待 (ADR 0059 决策 5) —— 同一失败态、
    // 同一 last_error 写入、同一条通知出口, 只靠 code 区分。
    notify_auth_failed(TdFailureCode::AuthTimeout, "10 秒内未收到柜台的认证响应");
}

void AccountSession::request_login_for_test() { req_login(); }

void AccountSession::expire_login_timeout_for_test() { on_login_timeout(); }

void AccountSession::expire_connect_timeout_for_test() { on_connect_timeout(); }

void AccountSession::set_login_timeout_for_test(std::chrono::seconds timeout) {
    login_timeout_ = timeout;
}

void AccountSession::request_authenticate_for_test() { req_authenticate(); }

void AccountSession::expire_auth_timeout_for_test() { on_auth_timeout(); }

void AccountSession::set_auth_timeout_for_test(std::chrono::seconds timeout) {
    auth_timeout_ = timeout;
}

void AccountSession::push_notification(const std::optional<TdNotification>& notif,
                                       const std::string& message,
                                       std::string_view prose) {
    // 状态机拒绝了这次转移 (此刻不在该出口对应的那一段状态, 已由状态机记 WARN): 此刻弹窗
    // 对不上界面状态, 不推送 (具体哪一段见各调用点)。
    if (!notif) {
        return;
    }
    if (!notify_) {
        return;  // 未注入 (测试 / 无 UI): 状态已转移, 仅少一条通知, 不产生日志噪音
    }
    try {
        notify_(notif->level, message, notif->popup);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("{} | account={} error=\"{}\"", prose, account_id_, e.what());
    } catch (...) {
        SPDLOG_ERROR("{} | account={} error=unknown_exception", prose, account_id_);
    }
}

void AccountSession::notify_order_rejected(const std::string& message, bool popup) {
    // 拒单通知（ADR 0060 决策 1 白名单 + ADR 0080 决策 3 的 toast 白名单）：级别 WARN。
    // `popup` 由调用点按 is_insufficient_funds_reject 判据给出 —— 柜台「资金不足」类拒单
    // 需要操作员第一时间补资金（常驻 toast）；其余拒单（策略试探/套利会高频触发同类拒单）
    // 只进消息中心，常驻会把界面堆满。去重折叠由 dzweb 统一做（ADR 0060 决策 4），不限频。
    // 通知是辅助通道：失败只记日志，不得让主循环抛出（与 notify_runtime_fund_failure 同口径）。
    if (!notify_) {
        return;  // 未注入（测试 / 无 UI）：仅少一条通知，不产生日志噪音
    }
    try {
        notify_(DZ_NOTIFY_WARN, message, popup);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td order rejected notify failed | account={} error=\"{}\"", account_id_,
                     e.what());
    } catch (...) {
        SPDLOG_ERROR("td order rejected notify failed | account={} error=unknown_exception",
                     account_id_);
    }
}

void AccountSession::notify_auth_failed(TdFailureCode code,
                                        const std::string& reason,
                                        int error_id) {
    // #489 并入 #494: 认证失败的两处调用点 (响应被拒 / 10 秒超时) 此前都丢弃状态机返回值,
    // 账户静默停在 2/10「已连接」。现在统一走本出口: 转状态 (停在 AuthFailed 3/10) +
    // 写 last_error + 弹窗, 与 #407 / #488 同类缺陷的处置一致。
    // 先转状态再通知 (与 md 一致): last_error 与状态在同一次转移写出 (ADR 0059 决策 2)。
    // #808: 锁号三码 (75 / 143 / 4060) 命中时改用「已停止自动重试, 需人工检查配置」——
    // 进程级锁号标记会拦下后续自动登录/恢复 (#791), 说成「下一个登录时刻自动恢复」是错的。
    const auto notif = state_machine_.on_authenticate_failed(code, reason, error_id);
    push_notification(notif, auth_failed_message(code, reason, td_is_login_lockout_error(error_id)),
                      "td auth failed notify failed");
}

void AccountSession::notify_login_failed(TdFailureCode code,
                                         const std::string& reason,
                                         int error_id) {
    // 先转状态 (停在 LoginFailed 5/10) + 写 last_error, 再通知 —— 与 md 的
    // 「先 set_last_error + set_state, 再返回通知」时序一致.
    // #808: 锁号三码判定同 notify_auth_failed (登录失败侧是 75「连续登录失败次数超限」/
    // 143「IP 被禁止登入」); 其余失败走通用「下一个登录时刻自动恢复」口径。
    const auto notif = state_machine_.on_login_failed(code, reason, error_id);
    push_notification(notif,
                      login_failed_message(code, reason, td_is_login_lockout_error(error_id)),
                      "td login failed notify failed");
}

void AccountSession::notify_settlement_confirm_failed(TdFailureCode code,
                                                      const std::string& reason,
                                                      int error_id) {
    // #488: 与 notify_login_failed 同结构 —— 先收定时器, 再转状态 (停在失败态), 再通知.
    // 看门狗收口在失败出口统一取消: 每个调用点各写一遍只会漏一处 (此前 5 个调用点
    // 全部丢弃状态机返回值, 失败无痕)。
    cancel_settlement_confirm_timer();
    // 出链即作废 (#790 起响应接受不再依赖 request_id; 保留清零用于在途判定与错误响应归位)。
    settlement_confirm_request_id_ = 0;
    settlement_confirm_attempts_ = 0;
    const auto notif = state_machine_.on_settlement_confirm_failed(code, reason, error_id);
    // #808: 后段失败本不该带锁号, 但进程级标记按五个失败态的 last_error.error_id 观察 (#791),
    // 文案与标记必须同源 —— 命中锁号三码时改说「已停止自动重试」。
    push_notification(
        notif, settlement_confirm_failed_message(reason, td_is_login_lockout_error(error_id)),
        "td settlement confirm failed notify failed");
}

void AccountSession::notify_instruments_load_failed(TdFailureCode code,
                                                    const std::string& reason,
                                                    int error_id) {
    // #488: 同上 —— 收定时器 + 转状态 + 通知. #496 起 on_instruments_load_failed 停在
    // InstrumentsLoadFailed (8/10「合约加载失败」), 不再回退 LoggedIn 这个正常中间态,
    // 且不会有下一次尝试 —— 不上浮就是静默卡住.
    cancel_instruments_load_timer();
    // #624 / ADR 0071 决策 5: **失败路径也 flush**。四条失败出口全部经本函数收口
    // （发送被拒 / OnRspError 错误响应 / is_last 带错误 / 看门狗超时），因此在这里排空
    // 已攒的行最稳：写在一个出口，就不会有某条失败路径漏掉「数据本身有效」的那批行。
    // 幂等——成功路径的 is_last 与「中途错误行」已经排空时这里是 no-op。
    // 与状态转移无顺序耦合：flush 只碰持久化队列，不改状态机。
    flush_instrument_persist_buffer();
    const auto notif = state_machine_.on_instruments_load_failed(code, reason, error_id);
    push_notification(
        notif, instruments_load_failed_message(code, reason, td_is_login_lockout_error(error_id)),
        "td instruments load failed notify failed");
}

void AccountSession::req_login() {
    CThostFtdcReqUserLoginField f{};
    copy_string(f.BrokerID, broker_id_.c_str(), true);
    fill_account_id(f.UserID, sizeof(f.UserID), account_id_);
    copy_string(f.Password, password_.c_str(), true);
    int ret = api_->ReqUserLogin(&f, ++request_id_);
    if (ret != 0) {
        // #495: 发送被拒也是登录段的一种失败 —— 此前只记日志后 return, 状态停在
        // Authenticated(4)/Connected(2)、定时器未武装, 账户静默卡在链上, 而前端清 pending
        // 的唯一主信号是 last_error 新身份, 这条路径永不产生 → 只能等 45s 兜底。
        // 与结算确认发送被拒同一处置 (notify_settlement_confirm_failed)。
        // 先转 LoggingIn 再走失败出口: 失败出口只在 LoggingIn 有效 (与其它四条路径同一条缝)。
        // ret 是 CTP API 返回码 (-1 网络 / -2 未登录 / -3 流控), 不是柜台裁决 —— 文案不写
        // 「柜台拒绝」, 码也用独立的 login_send_failed (不与 login_rejected 混同)。
        SPDLOG_ERROR("td req login failed | account={} ret={}", account_id_, ret);
        state_machine_.on_req_login();
        notify_login_failed(TdFailureCode::LoginSendFailed,
                            std::format("发送登录请求失败（ret={}）", ret));
        return;
    }
    state_machine_.on_req_login();
    // 登录超时（生产 10s；测试可缩短到 0 走真 TimerQueue 回调）
    uint64_t gen = generation_;
    login_timer_id_ = timer_queue_.schedule_after(login_timeout_, [this, gen]() {
        if (gen != generation_) return;
        on_login_timeout();
    });
}

void AccountSession::on_login_timeout() {
    // 生产由 TimerQueue 在 10s 后回调; 测试经 expire_login_timeout_for_test 注入同一收口.
    // 已离开 LoggingIn (响应已到 / 已断线 / 已登出) 时忽略迟到超时: 此时弹窗对不上
    // 界面状态, 也不该把已前进的链硬拽回失败态。
    if (state_machine_.state() != TdState::LoggingIn) return;
    SPDLOG_ERROR("td login timeout | account={}", account_id_);
    // 超时与柜台拒绝同等对待 (ADR 0059 决策 5): 同一失败态、同一 last_error 写入,
    // 只靠 code 区分。
    notify_login_failed(TdFailureCode::LoginTimeout, "10 秒内未收到柜台的登录响应");
}

void AccountSession::req_settlement_confirm() {
    // #488: 先转状态再发送 —— 发送被拒与响应失败/超时从同一状态 (Confirming) 出链,
    // 失败出口因此唯一 (notify_settlement_confirm_failed)。此前 ret != 0 只记日志:
    // 状态停在 LoggedIn、回调永不到来, 账户静默停在 6/10。
    (void)state_machine_.on_req_settlement_confirm();
    if (state_machine_.state() != TdState::Confirming) {
        // on_req_settlement_confirm() 只在状态非 LoggedIn 时拒绝转移 (已由状态机记 WARN)。
        // 此时不发送, 免得响应回来没有归属。
        SPDLOG_WARN("td settlement confirm skipped | account={} state={}", account_id_,
                    magic_enum::enum_name(state_machine_.state()));
        return;
    }
    // #790: 进入确认段的一次性收口 —— 重试预算与「会话代际」快照只在首次发送前重置;
    // 超时重发复用同一预算与同一代际 (重发不是新会话, 迟到成功响应仍要接受)。
    settlement_confirm_attempts_ = 0;
    settlement_confirm_generation_ = generation_;
    send_settlement_confirm_request();
}

void AccountSession::send_settlement_confirm_request() {
    // #488 看门狗: 柜台不回 OnRspSettlementInfoConfirm 时状态机会停在 Confirming (7/10)。
    // 时长依据见 kSettlementConfirmTimeout (实测该响应 13.5s / 4.3s, 留 4.4 倍余量)。
    // **排在发送之前**: 发送本身也可能抛 (SDK), 那一刻状态已是 Confirming,
    // 若不先武装看门狗就会留下「无定时器、无回调」的永久 Confirming —— 正是本票要消灭的形态。
    // #790: 每次尝试各武装一条; 调用方保证先取消上一条已消费的定时器。
    uint64_t gen = generation_;
    std::weak_ptr<void> weak = alive_token_;
    settlement_confirm_timer_id_ =
        timer_queue_.schedule_after(settlement_confirm_timeout_, [this, weak, gen]() {
            // 未跟踪的回调先查存活令牌: logout 会 erase 会话, 不查就 UAF。
            if (weak.expired()) return;
            if (gen != generation_) return;  // 断线重连后旧代际的回调作废
            on_settlement_confirm_timeout();
        });
    // #790: 结算确认不属于查询链, 但它的在途号是 OnRspError 路由的一项。断线自动重连后
    // `generation_` 已自增而 `query_gen_` 仍是上一代的查询快照 —— `on_rsp_error` 的
    // 「旧代际错误一律丢弃」守卫会把新链这条结算确认错误整条吞掉 (错误码丢失, 只剩看门狗
    // 两次超时后的降级标记)。发送时同步查询代际, 让该守卫对本次尝试生效 (本函数与各查询
    // 发送点同口径: `query_gen_` = 发起时的 generation_)。
    query_gen_ = generation_;
    CThostFtdcSettlementInfoConfirmField f{};
    copy_string(f.BrokerID, broker_id_.c_str(), true);
    fill_account_id(f.InvestorID, sizeof(f.InvestorID), account_id_);
    ++settlement_confirm_attempts_;
    settlement_confirm_request_id_ = ++request_id_;
    int ret = api_->ReqSettlementInfoConfirm(&f, settlement_confirm_request_id_);
    if (ret != 0) {
        SPDLOG_ERROR("td req settlement confirm failed | account={} attempt={} ret={}", account_id_,
                     settlement_confirm_attempts_, ret);
        // ret 是 CTP API 返回码 (-1 网络 / -2 未登录 / -3 流控), 不是柜台裁决 —— 文案不写成
        // 「柜台拒绝」。码仍归 settlement_rejected: 契约 td-status §2.5 把「发送被拒」与
        // 「柜台拒绝」并列为同一码 (用户看到的是同一件事: 这次确认被拒了)。
        // 看门狗由统一失败出口取消。
        notify_settlement_confirm_failed(TdFailureCode::SettlementRejected,
                                         std::format("发送结算单确认请求失败（ret={}）", ret));
        return;
    }
    // #790 AC: 发送成功必须有日志 —— 出问题时据此区分「没发出」与「柜台没回」。
    // 此前成功分支一行日志都没有, 实测现场只能靠「超时了」反推。
    SPDLOG_INFO("td settlement confirm sent | account={} request_id={} attempt={} timeout_s={}",
                account_id_, settlement_confirm_request_id_, settlement_confirm_attempts_,
                settlement_confirm_timeout_.count());
}

void AccountSession::on_settlement_confirm_timeout() {
    // 生产路径由 TimerQueue 在 settlement_confirm_timeout_ 后回调; 测试经
    // expire_settlement_confirm_timeout_for_test 直接注入同一收口, 或用 0 延迟时长 +
    // TimerQueue::tick() 走真回调 (都不 sleep)。
    // 迟到超时 (响应已到 / 已断线 / 已登出) 一律忽略: 状态已离开 Confirming,
    // 此时重发/继续登录都会与界面状态对不上。
    if (state_machine_.state() != TdState::Confirming) return;
    // 本回调已消费; 先清 id, 重发路径会重新武装 (不先清会让 id 卡在非零状态)。
    cancel_settlement_confirm_timer();
    // #790: 第一次超时不判失败 —— 实测柜台成功响应可能晚于 60 秒看门狗 (75–199 秒),
    // 直接转失败态会让「柜台其实确认成功」永久停在失败。重发一次, 且重发期间仍接受
    // 同一会话代际 + 同一会话交易日的成功响应。
    if (settlement_confirm_attempts_ < kSettlementConfirmMaxAttempts) {
        SPDLOG_WARN("td settlement confirm timeout, resending | account={} attempt={} timeout_s={}",
                    account_id_, settlement_confirm_attempts_, settlement_confirm_timeout_.count());
        send_settlement_confirm_request();
        return;
    }
    // #790: 两次皆无响应 —— 继续登录, 但**不伪装成正常就绪**: 置状态帧的显式标记
    // (settlement_unconfirmed), 不写 last_error (那是「上次失败」语义)。
    SPDLOG_WARN("td settlement confirm unconfirmed, continuing login | account={} attempts={}",
                account_id_, settlement_confirm_attempts_);
    settlement_confirm_request_id_ = 0;
    (void)state_machine_.on_settlement_unconfirmed();
    req_qry_instrument();
}

void AccountSession::req_qry_instrument() {
    // ADR 0055: 查询通道闸门（登录链三查询与运行期资金刷新共用）。
    if (defer_query_if_pacer_busy(
            [this]() {
                if (state_machine_.state() == TdState::LoadingInstruments) {
                    req_qry_instrument();
                }
            },
            "instrument")) {
        return;
    }
    // C2: 查询全部合约, 填充 instrument_exchange_map_ (设计 §7.2)
    // #578: 两条装载期 map 默认零桶，逐条插入 17465 行会反复 rehash；装载前一次性预留
    // （clear() 不缩桶，重连后为 no-op）。容量依据见 kInstrumentReserve。
    instrument_exchange_map_.reserve(kInstrumentReserve);
    holdings_.reserve(kInstrumentReserve);
    // #578: 未识别交易所统计按「本轮装载」重新开始（流控重试会重发全部合约行）。
    reset_unknown_exchange_stats();
    // #624 / ADR 0071 决策 5: 待写缓冲也按「本轮装载」重新开始 —— 流控重试会**重发全部合约
    // 行**（`-3` 分支 1.5s 后重发），若上一轮残缺批次还留在缓冲里，重发会把同一批行再攒一遍，
    // 落库后同键 upsert 虽不产生重复行，但 `updated_at` 会被无谓推进、缓冲也会翻倍。
    // 这里只是**清空**，不 flush：残缺批次的行会在本次重发里重新攒齐后由 is_last 一次性入队。
    clear_instrument_persist_buffer();
    // 终检发现 1: 发起时快照代际, 响应侧校验 (陈旧响应丢弃)
    query_gen_ = generation_;
    CThostFtdcQryInstrumentField qry{};
    // InstrumentID 留空: 查询所有合约
    instrument_query_request_id_ = ++request_id_;
    int ret = api_->ReqQryInstrument(&qry, instrument_query_request_id_);
    if (ret != 0) {
        note_query_done();
        instrument_query_request_id_ = 0;
        if (ret == -3) {
            // I3: 流控 (-3), 1.5s 后重试 (参考 mdctp 流控队列模式)
            SPDLOG_WARN("td qry instrument flow control, retry in 1.5s | account={}", account_id_);
            // #508: 流控重试也属于「加载合约」这一段过程, 必须保证看门狗在场——
            // 漏武装时持续流控会让账户永久停在 8/10（既不失败也不就绪）。
            // 幂等: 已经在计时就不重置 deadline, 防止无限流控靠重试续命。
            arm_instruments_load_watchdog();
            uint64_t gen = generation_;
            std::weak_ptr<void> weak = alive_token_;
            timer_queue_.schedule_after(std::chrono::milliseconds(1500), [this, weak, gen]() {
                if (weak.expired()) return;
                if (gen != generation_) return;
                if (state_machine_.state() == TdState::LoadingInstruments) {
                    req_qry_instrument();
                }
            });
            return;
        }
        // C2: 非 -3 错误, 停在 InstrumentsLoadFailed (8/10「合约加载失败」), 不进 Ready (#496);
        // #488 失败原因上浮 UI。
        // ret 是 CTP API 返回码 (-1 网络 / -2 未登录 / -3 流控), 不是柜台裁决。
        // instruments_rejected 的第一种来源 = 查询发送被拒 (契约 td-status §2.5)。
        SPDLOG_ERROR("td req qry instrument failed | account={} ret={}", account_id_, ret);
        notify_instruments_load_failed(TdFailureCode::InstrumentsRejected,
                                       std::format("发送合约查询请求失败（ret={}）", ret));
        return;
    }
    note_query_sent();
    // I2: 排定 5 分钟超时, 防止 CTP 长期不回 is_last 导致卡死 (设计 §2.4.1)
    arm_instruments_load_watchdog();
}

// === 登录收尾：结算单查询 (#739, 契约 td-status §2.2 / td-data-sync §4) ===
void AccountSession::set_settlement_query_timeout_for_test(std::chrono::seconds timeout) {
    settlement_query_timeout_ = timeout;
}

void AccountSession::request_settlement_query_for_test() { req_qry_settlement_info(); }

void AccountSession::begin_settlement_query() {
    // 登录收尾进入结算单查询段 (#739): 状态机 LoadingInstruments -> QueryingSettlement
    // (9/10「查询结算单...」). 与持仓/资金查询同为登录链查询, 共用同一条 pacer 闸门。
    if (state_machine_.state() == TdState::LoadingInstruments) {
        (void)state_machine_.on_req_settlement_query();
    }
    settlement_query_retries_ = 0;
    req_qry_settlement_info();
}

void AccountSession::req_qry_settlement_info() {
    // ADR 0055: 查询通道闸门 —— 与合约/持仓/资金查询共用「在途 1 笔 + 最小发送间隔」。
    if (defer_query_if_pacer_busy(
            [this]() {
                if (state_machine_.state() == TdState::QueryingSettlement) {
                    req_qry_settlement_info();
                }
            },
            "settlement")) {
        return;
    }
    // 交易接口缺失 = 环境异常：按非致命失败收口（结算单查询失败不影响登录）。
    if (api_ == nullptr) {
        on_settlement_query_failed("api_not_available");
        return;
    }
    // TradingDay 留空 = 查询柜台**当前交易日**的结算单; 落库日期取响应里的
    // SettlementInfo.TradingDay（issue #739 的真机验证项）。
    CThostFtdcQrySettlementInfoField qry{};
    settlement_query_request_id_ = ++request_id_;
    // 新一轮查询: 清掉流控重试轮次可能残留的分片与元数据.
    settlement_content_.clear();
    settlement_trading_day_.clear();
    settlement_broker_id_.clear();
    settlement_currency_id_.clear();
    settlement_id_ = 0;
    settlement_sequence_no_ = 0;
    query_gen_ = generation_;
    int ret = api_->ReqQrySettlementInfo(&qry, settlement_query_request_id_);
    if (ret != 0) {
        settlement_query_request_id_ = 0;
        if (ret == -3 && settlement_query_retries_ < kSettlementQueryMaxFlowControlRetries) {
            // 流控 (-3): 1.5s 后重发（与合约查询同一形态）。看门狗幂等 ——
            // 流控重试不续命，整段仍受 10s 上限封顶。
            ++settlement_query_retries_;
            note_query_done();
            SPDLOG_WARN("td qry settlement info flow control, retry in 1.5s | account={} retry={}",
                        account_id_, settlement_query_retries_);
            arm_settlement_query_watchdog();
            uint64_t gen = generation_;
            std::weak_ptr<void> weak = alive_token_;
            timer_queue_.schedule_after(std::chrono::milliseconds(1500), [this, weak, gen]() {
                if (weak.expired()) return;
                if (gen != generation_) return;
                // 断连 / 已收尾时不再重试 (与持仓查询重试同一道防御).
                if (state_machine_.state() == TdState::QueryingSettlement) {
                    req_qry_settlement_info();
                }
            });
            return;
        }
        // 非 -3 或重试预算用尽: 非致命失败, WARN + 通知后照常收尾 (#739).
        // 日志只写英文码（AGENTS §四）；中文原因只进用户可见的通知正文。
        SPDLOG_WARN("td qry settlement info send rejected | account={} ret={}", account_id_, ret);
        on_settlement_query_failed("send_rejected");
        return;
    }
    note_query_sent();
    arm_settlement_query_watchdog();
}

void AccountSession::on_settlement_query_failed(std::string_view reason) {
    // 幂等: 超时、OnRspError 与迟到响应可能先后到达, 只收口一次。
    if (finalizer_.phase() != Phase::kQuerySettlement) {
        return;
    }
    cancel_settlement_query_watchdog();
    note_query_done();
    settlement_query_request_id_ = 0;
    // #739 / 契约 td-status §2.2: **非致命** —— 结算单归档不影响交易, 只记 WARN + 一条
    // popup=false 通知（消息中心可见、不打扰盯盘）, 然后照常进入重放/flush/Ready。
    SPDLOG_WARN("td settlement info query failed, continuing login | account={} reason={}",
                account_id_, reason);
    if (notify_) {
        try {
            notify_(DZ_NOTIFY_WARN, "结算单查询失败，不影响登录", /*popup=*/false);
        } catch (const std::exception& e) {
            SPDLOG_ERROR("td settlement query failed notify failed | account={} error=\"{}\"",
                         account_id_, e.what());
        } catch (...) {
            SPDLOG_ERROR(
                "td settlement query failed notify failed | account={} error=unknown_exception",
                account_id_);
        }
    }
    finalizer_.on_settlement_done();
    finalize_login();
}

void AccountSession::arm_settlement_query_watchdog() {
    // 幂等: 已在计时就不动 deadline —— 看门狗量的是整段查询过程, 流控 -3 重试不续命。
    if (settlement_query_timer_id_ != 0) {
        return;
    }
    uint64_t gen = generation_;
    settlement_query_timer_id_ =
        timer_queue_.schedule_after(settlement_query_timeout_, [this, gen]() {
            // 先清 id: 本回调已消费, 无论后续是否收口都不能让 id 卡在非零状态。
            settlement_query_timer_id_ = 0;
            if (gen != generation_) return;
            if (state_machine_.state() != TdState::QueryingSettlement) return;
            SPDLOG_WARN("td qry settlement info timeout | account={} timeout_s={}", account_id_,
                        settlement_query_timeout_.count());
            on_settlement_query_failed("query_timeout");
        });
}

void AccountSession::cancel_settlement_query_watchdog() {
    if (settlement_query_timer_id_ != 0) {
        timer_queue_.cancel(settlement_query_timer_id_);
        settlement_query_timer_id_ = 0;
    }
}

void AccountSession::cancel_connect_timer() {
    if (connect_timer_id_ != 0) {
        timer_queue_.cancel(connect_timer_id_);
        connect_timer_id_ = 0;
    }
}

void AccountSession::req_qry_investor_position() {
    // 登录 / 重连后的基准查询起点: 重置重试预算, 开始首次尝试 (ADR 0049 决策 3).
    cancel_position_query_retry_timer();
    cancel_position_query_timeout_timer();
    position_query_retries_ = 0;
    req_qry_investor_position_once();
}

void AccountSession::req_qry_investor_position_once() {
    // ADR 0055: 查询通道闸门（不足最小间隔时延后到合法时刻再发）。
    if (defer_query_if_pacer_busy(
            [this]() {
                if (state_machine_.state() == TdState::LoadingInstruments &&
                    finalizer_.phase() == Phase::kQueryPosition) {
                    req_qry_investor_position_once();
                }
            },
            "position")) {
        return;
    }
    ++position_query_token_;
    query_gen_ = generation_;
    position_query_agg_.clear();
    position_query_group_.clear();
    position_rebuild_consumed_ = false;
    position_query_unknown_direction_ = false;
    // #790: 粘滞错误按「本轮尝试」清零 —— 上一轮失败的残影不得让这一轮凭干净响应通过。
    position_query_error_sticky_ = false;
    position_query_error_id_ = 0;
    position_query_error_message_.clear();
    position_query_in_flight_ = true;
    // 交易接口缺失 = 环境异常（登录链必有 api_）。
    if (api_ == nullptr) {
        on_position_query_attempt_failed(TdFailureCode::PositionRejected, "交易接口未就绪",
                                         "trader api is null");
        return;
    }
    CThostFtdcQryInvestorPositionField qry{};
    position_query_request_id_ = ++request_id_;
    int ret = api_->ReqQryInvestorPosition(&qry, position_query_request_id_);
    if (ret != 0) {
        // -1 / -2 / -3 都算一次失败; -3 流控同样计入重试预算 (ADR 0049 决策 3).
        on_position_query_attempt_failed(TdFailureCode::PositionRejected,
                                         std::format("发送持仓查询请求失败（ret={}）", ret),
                                         std::format("ReqQryInvestorPosition ret={}", ret));
        return;
    }
    note_query_sent();
    // 超时兜底: 登录阶段 5 分钟 (kPositionQueryTimeout; 查询只在登录收尾链发起,
    // 不存在 Ready 阶段的查询).
    cancel_position_query_timeout_timer();
    uint64_t gen = generation_;
    uint64_t token = position_query_token_;
    std::weak_ptr<void> weak = alive_token_;
    position_query_timeout_timer_id_ =
        timer_queue_.schedule_after(kPositionQueryTimeout, [this, weak, gen, token]() {
            if (weak.expired()) return;
            if (gen != generation_) return;
            position_query_timeout_timer_id_ = 0;
            if (token != position_query_token_) return;  // 已有更新的查询, 本次超时作废
            if (!position_query_in_flight_) return;      // 响应已到, 超时作废
            if (state_machine_.state() != TdState::LoadingInstruments ||
                finalizer_.phase() != Phase::kQueryPosition) {
                return;
            }
            SPDLOG_ERROR(
                "td qry position timeout | account={} timeout_s={}", account_id_,
                std::chrono::duration_cast<std::chrono::seconds>(kPositionQueryTimeout).count());
            on_position_query_attempt_failed(
                TdFailureCode::PositionTimeout,
                std::format("{} 秒内未收到柜台的持仓查询响应",
                            std::chrono::duration_cast<std::chrono::seconds>(kPositionQueryTimeout)
                                .count()),
                "query timeout");
        });
}

void AccountSession::on_position_query_attempt_failed(TdFailureCode code,
                                                      std::string message,
                                                      std::string_view reason,
                                                      int error_id) {
    if (finalizer_.position_failed()) {
        // 本次登录已判失败: 重复/迟到失败不再计数或重复弹窗 (幂等防御).
        return;
    }
    position_query_in_flight_ = false;
    position_query_ok_ = false;
    note_query_done();
    cancel_position_query_timeout_timer();
    if (position_query_retry_allowed(position_query_retries_)) {
        ++position_query_retries_;
        SPDLOG_WARN(
            "td position baseline query failed, retry scheduled | account={} retry={}"
            " max_retries={} code={} error_id={} reason=\"{}\"",
            account_id_, position_query_retries_, kPositionQueryMaxRetries,
            td_failure_code_str(code), error_id, reason);
        cancel_position_query_retry_timer();
        uint64_t gen = generation_;
        std::weak_ptr<void> weak = alive_token_;
        position_query_retry_timer_id_ =
            timer_queue_.schedule_after(kPositionQueryRetryInterval, [this, weak, gen]() {
                if (weak.expired()) return;
                if (gen != generation_) return;
                position_query_retry_timer_id_ = 0;
                // 断连 / 已收尾时不再重试 (与超时回调同一道防御).
                if (state_machine_.state() != TdState::LoadingInstruments ||
                    finalizer_.phase() != Phase::kQueryPosition) {
                    return;
                }
                req_qry_investor_position_once();
            });
        return;
    }
    // 重试预算用尽 → 本次登录失败 (#790): 停在 PositionQueryFailed (8/10「持仓查询失败」)、
    // 写 last_error、推 ERROR 通知, 且不再排任何定时器 —— 本次登录不再重试, 下一个登录时刻
    // 由排程自动「先登出、再登录」(#791 / #808; ADR 0049 决策 3)。
    cancel_position_query_retry_timer();
    finalizer_.on_position_failed();
    SPDLOG_ERROR(
        "td position baseline query failed, account not ready | account={} retries={}"
        " code={} error_id={} reason=\"{}\"",
        account_id_, position_query_retries_, td_failure_code_str(code), error_id, reason);
    notify_position_query_failed(code, std::move(message), error_id);
}

void AccountSession::notify_position_query_failed(TdFailureCode code,
                                                  const std::string& reason,
                                                  int error_id) {
    // #790: 与其余失败出口同形态 —— 状态机转失败态 (写 last_error) 返回通知, 再上浮 UI。
    // 卡片由 last_error 持久展示原因, 本通知只负责第一时间弹出。
    const auto notif = state_machine_.on_position_query_failed(code, reason, error_id);
    // #808: lockout 判定同 settlement / instruments 出口 (进程级标记按五个失败态观察, #791)。
    push_notification(
        notif, position_query_failed_message(code, reason, td_is_login_lockout_error(error_id)),
        "td position query failed notify failed");
}

void AccountSession::cancel_position_query_retry_timer() {
    if (position_query_retry_timer_id_ != 0) {
        timer_queue_.cancel(position_query_retry_timer_id_);
        position_query_retry_timer_id_ = 0;
    }
}

void AccountSession::cancel_position_query_timeout_timer() {
    if (position_query_timeout_timer_id_ != 0) {
        timer_queue_.cancel(position_query_timeout_timer_id_);
        position_query_timeout_timer_id_ = 0;
    }
}

void AccountSession::req_qry_trading_account() {
    // Task 6 (spec §4.2 登录收尾): 持仓完成后发起资金查询 (CTP 流控串行).
    // 交易接口缺失 = 环境异常：按失败降级（资金查询失败不阻塞 Ready）。
    if (api_ == nullptr) {
        cancel_account_query_watchdog();
        finalizer_.on_account_failed();
        finalize_login();
        return;
    }
    // ADR 0055: 查询通道闸门（不足最小间隔时延后到合法时刻再发）。
    if (defer_query_if_pacer_busy(
            [this]() {
                if (state_machine_.state() == TdState::LoadingInstruments &&
                    finalizer_.phase() == Phase::kQueryAccount) {
                    req_qry_trading_account();
                }
            },
            "trading_account")) {
        return;
    }
    // 终检发现 1: 发起时快照代际, 响应侧校验 (陈旧响应丢弃)
    query_gen_ = generation_;
    CThostFtdcQryTradingAccountField qry{};
    account_query_request_id_ = ++request_id_;
    int ret = api_->ReqQryTradingAccount(&qry, account_query_request_id_);
    if (ret != 0) {
        note_query_done();
        account_query_request_id_ = 0;
        if (ret == -3) {
            SPDLOG_WARN("td qry account flow control, retry in 1.5s | account={}", account_id_);
            // #508: 与合约查询同型——流控重试路径也必须保证收尾看门狗在场,
            // 否则持续流控会让账户永久停在 8/10（既不失败也不就绪）。
            arm_account_query_watchdog();
            uint64_t gen = generation_;
            std::weak_ptr<void> weak = alive_token_;
            timer_queue_.schedule_after(std::chrono::milliseconds(1500), [this, weak, gen]() {
                if (weak.expired()) return;
                if (gen != generation_) return;
                if (finalizer_.phase() == Phase::kQueryAccount) {
                    req_qry_trading_account();
                }
            });
            return;
        }
        SPDLOG_ERROR("td req qry account failed | account={} ret={}", account_id_, ret);
        cancel_account_query_watchdog();
        finalizer_.on_account_failed();
        finalize_login();
        return;
    }
    note_query_sent();
    // 超时兜底: 登录阶段 5 分钟 (查询只在登录收尾链发起).
    arm_account_query_watchdog();
}

void AccountSession::arm_account_query_watchdog() {
    // 与合约看门狗同型：量的是整段查询过程，多次流控重试不续命。
    // 用本会话独占的 timer id（不是 TimerQueue tag）：队列进程级共享、一进程多账户，
    // tag 全局唯一会让第二个账户的武装被静默忽略，等于没有看门狗（#508 审查发现）。
    if (account_query_timer_id_ != 0) {
        return;
    }
    uint64_t gen = generation_;
    std::weak_ptr<void> weak = alive_token_;
    account_query_timer_id_ =
        timer_queue_.schedule_after(trading_account_query_timeout_, [this, weak, gen]() {
            // 先查存活令牌：会话已销毁时 `this` 不可再解引用（写成员也是 UAF）。
            // 会话析构/disconnect 会先 cancel，这里只是兜底。
            if (weak.expired()) return;
            // 再清 id：本回调已消费，无论后续是否收口都不能让 id 卡在非零状态
            account_query_timer_id_ = 0;
            if (gen != generation_) return;
            if (state_machine_.state() == TdState::LoadingInstruments &&
                finalizer_.phase() == Phase::kQueryAccount) {
                SPDLOG_ERROR("td qry account timeout, degrade | account={}", account_id_);
                note_query_done();
                account_query_request_id_ = 0;
                finalizer_.on_account_failed();
                finalize_login();
            }
        });
}

void AccountSession::cancel_account_query_watchdog() {
    if (account_query_timer_id_ != 0) {
        timer_queue_.cancel(account_query_timer_id_);
        account_query_timer_id_ = 0;
    }
}

void AccountSession::drive_finalizer() {
    // 登录收尾状态机线性推进 (spec §4.2).
    // 每个阶段动作完成后调 next() 取下一阶段; 未满足前置时 next() 停留.
    // 查询阶段由 SPI 回调驱动: 资金 is_last 处 on_account_done 已使 phase 进入
    // kReplay, 随后 finalize_login() 由此推进 replay -> flush -> ready.
    while (finalizer_.phase() != Phase::kDone) {
        switch (finalizer_.phase()) {
            case Phase::kQueryPosition:
            case Phase::kQueryAccount:
                // 查询阶段由 SPI 回调 (on_rsp_qry_* is_last/失败) 驱动, 这里不推进.
                return;
            case Phase::kQuerySettlement:
                // #739: 结算单查询 —— 状态机进 QueryingSettlement (9/10) 并发起查询;
                // 收口由 SPI 回调 / 看门狗 / 发送失败驱动 (都调 on_settlement_done 后
                // 再回到本函数继续 kReplay -> kFlush -> kReady)。**非致命**: 失败不改变
                // 收尾路径 (契约 td-status §2.2)。
                begin_settlement_query();
                return;
            case Phase::kReplay:
                replay_buffered_reports();
                // 重放转发的新委托只进了待推队列；在 flush 屏障与 Ready / 重推之前
                // 完成取号、写帧、落库（契约 td-data-sync §4：persist flush → Ready → 重推）。
                flush_pending_order_reports();
                break;
            case Phase::kFlush:
                // flush 屏障（#643 / ADR 0073 决策 6）：拆库后单个哨兵不再覆盖合约字典，
                // 必须等**两个写入者**都排空且末批提交后才转 Ready；两个哨兵并行等待，
                // 总超时仍是 5 s（串行最坏 2×5 s，登录速度直接翻倍）。
                // 登录不在 30μs 热路径, 几 ms 可接受; 5s 超时兜底 (超时仍继续, 不阻塞
                // Ready; ADR 0042 §5) —— 超时的 ERROR 通知由 run_flush_barrier 统一发出.
                (void)run_flush_barrier(
                    [this](std::chrono::milliseconds timeout) {
                        return wait_persist_flush_both(timeout);
                    },
                    kLoginFlushTotalTimeout, notify_, account_id_);
                break;
            case Phase::kReady:
                // flush 屏障已放行 (成功提交或超时降级). Ready 语义 = 登录完成、可交易,
                // 不承诺 DB 稳定 (ADR 0042 §5). 状态机翻转 Ready (设计 §5.8);
                // handler 返回后 TdApi 检测 Ready 翻转 -> 广播 2018.
                // #739: 走完结算单查询段后状态是 QueryingSettlement; 由
                // on_settlement_query_done() 转 Ready (并清 last_error)。
                if (state_machine_.state() == TdState::QueryingSettlement) {
                    // 返回值刻意丢弃（ADR 0080 决策 5）：「交易就绪」与「登录成功」合并为
                    // 一条，登录成功时已推送；这里再发一条高度重复的 INFO 只是刷屏。
                    (void)state_machine_.on_settlement_query_done();
                    // #933：进入 Ready 时首查一次转账流水（不加入登录状态机/收尾链；
                    // 失败非致命，不改账户状态）。
                    if (state_machine_.state() == TdState::Ready) {
                        mark_transfer_serials_dirty();
                    }
                }
                break;
            case Phase::kDone:
                return;
        }
        (void)finalizer_.next();
    }
}

bool AccountSession::wait_persist_flush_both(std::chrono::milliseconds timeout) {
    // 每个等待各自「入队自己的哨兵 + 等它被消费」：FIFO 保证返回时该库此前任务均已提交。
    // 两个等待由 run_flush_barrier_pair 并发调度（一个在调用线程、一个在 async 线程）——
    // 它们只碰各自的 PersistWriter（内部有锁），不共享会话状态，因此并发安全。
    // 串行最坏 2×timeout（ADR 0073 决策 6）。
    const FlushWaitFn wait_trade = [this](std::chrono::milliseconds wait_timeout) {
        const uint64_t token = persist_writers_.trade.enqueue_flush_signal();
        return persist_writers_.trade.wait_flush(token, wait_timeout);
    };
    const FlushWaitFn wait_market = [this](std::chrono::milliseconds wait_timeout) {
        const uint64_t token = persist_writers_.market.enqueue_flush_signal();
        return persist_writers_.market.wait_flush(token, wait_timeout);
    };
    try {
        return run_flush_barrier_pair(wait_trade, wait_market, timeout);
    } catch (const std::exception& e) {
        // 极端情况（线程创建失败等）：退化为串行等待。语义不变（仍是「两个库都排空」），
        // 只是最坏耗时回到 2×timeout——登录收尾不得因调度资源问题漏等行情库。
        SPDLOG_ERROR(
            "persist flush pair dispatch failed, falling back to serial | account={} "
            "error=\"{}\"",
            account_id_, e.what());
        // 两个等待都**必须执行**（不能用 && 短路）：交易库超时也要把行情库的哨兵入队并等
        // 到它自己的结果，否则行情库在本次登录里根本没有屏障。
        const bool trade_ok = wait_trade(timeout);
        const bool market_ok = wait_market(timeout);
        return trade_ok && market_ok;
    }
}

void AccountSession::finalize_login() {
    // 持仓查询成功 + 资金查询完结后才进入收尾序列. 防御: 未达前置时 no-op
    // (持仓查询重试耗尽时 can_reach_ready() 恒 false → 不转 Ready).
    if (!finalizer_.can_reach_ready()) {
        return;
    }
    drive_finalizer();
}

void AccountSession::cancel_login_timer() {
    if (login_timer_id_ != 0) {
        timer_queue_.cancel(login_timer_id_);
        login_timer_id_ = 0;
    }
}

void AccountSession::cancel_settlement_confirm_timer() {
    if (settlement_confirm_timer_id_ != 0) {
        timer_queue_.cancel(settlement_confirm_timer_id_);
        settlement_confirm_timer_id_ = 0;
    }
}

void AccountSession::cancel_instruments_load_timer() {
    if (instruments_load_timer_id_ != 0) {
        timer_queue_.cancel(instruments_load_timer_id_);
        instruments_load_timer_id_ = 0;
    }
}

void AccountSession::arm_instruments_load_watchdog() {
    // 幂等: 已在计时就不动 deadline —— 看门狗量的是整段加载过程, 不是单次请求。
    // 每条重试路径都调它（首次发送 / 流控 -3 重发）不会把 5 分钟往后推。
    if (instruments_load_timer_id_ != 0) {
        return;
    }
    uint64_t gen = generation_;
    instruments_load_timer_id_ =
        timer_queue_.schedule_after(instruments_load_timeout_, [this, gen]() {
            // 先清 id：本回调已消费，无论后续是否收口都不能让 id 卡在非零状态
            // （否则同一会话下一次登录的武装会被幂等守卫吞掉）。
            instruments_load_timer_id_ = 0;
            if (gen != generation_) return;
            if (state_machine_.state() == TdState::LoadingInstruments) {
                SPDLOG_ERROR("td instruments load timeout | account={} timeout_s={}", account_id_,
                             instruments_load_timeout_.count());
                note_query_done();
                instrument_query_request_id_ = 0;
                // #488: 原因改中文 —— 它会进用户弹窗。时长随实际配置, 与看门狗同源。
                notify_instruments_load_failed(
                    TdFailureCode::InstrumentsTimeout,
                    std::format("查询 {} 秒未收到最后一批响应", instruments_load_timeout_.count()));
            }
        });
}

// ============================================================================
// 内部辅助: SHM 推送 + 持久化
// ============================================================================

AccountSession::PendingOrderReport* AccountSession::find_pending_order_report(
    int64_t order_id) noexcept {
    for (PendingOrderReport& pending : pending_order_reports_) {
        if (pending.order_id == order_id) {
            return &pending;
        }
    }
    return nullptr;
}

void AccountSession::queue_order_report(const OrderRecord& record) {
    // 合并键 = 父单 order_id（ADR 0067 决策 8）。同键折叠为一条：帧语义是「该父单当前态」，
    // 不是事件流，所以整行覆盖为最新。
    //
    // **不在这里取 seq、也不落库**：两者都留到 flush（见头文件里那段为什么必须如此的说明）。
    if (PendingOrderReport* existing = find_pending_order_report(record.base.order_id);
        existing != nullptr) {
        existing->record = record;
        return;
    }
    PendingOrderReport pending;
    pending.order_id = record.base.order_id;
    pending.record = record;
    pending_order_reports_.push_back(std::move(pending));
}

void AccountSession::flush_pending_order_reports() {
    // 逐条**在这里**分配 seq → 写帧 → 落库，保证三件事同时成立：
    // 1) 帧序 = seq 序（契约 td-data-sync §2 不变量）：flush 是同步循环，中间不插别的写帧路径；
    // 2) 帧 seq == DB 行 seq（同一条不变量）：两者用同一个 `seq` 变量；
    // 3) 帧 payload 是**合并后**的当前态（ADR 0067 决策 8）：队列里同键已折叠。
    for (PendingOrderReport& pending : pending_order_reports_) {
        pending.record.base.seq = ++seq_counter_;
        report_filter_->writeback_parent_seq(pending.order_id, pending.record.base.seq);
        write_order_rpt(pending.record.base);
        persist_order(pending.record);
    }
    if (!pending_order_reports_.empty()) {
        SPDLOG_DEBUG("td order reports flushed | account={} count={}", account_id_,
                     pending_order_reports_.size());
    }
    pending_order_reports_.clear();
}

void AccountSession::write_order_rpt(const DzOrderReport& rpt) {
    // DZ_FRAME_ORDER_REPORT (2000), payload=DzOrderReport 通用字段
    platform::write_struct(event_writer_, DZ_FRAME_ORDER_REPORT, rpt);
}

void AccountSession::write_trade_rpt(const DzTradeReport& rpt) {
    // DZ_FRAME_TRADE_REPORT (2001), payload=DzTradeReport 通用字段
    platform::write_struct(event_writer_, DZ_FRAME_TRADE_REPORT, rpt);
}

void AccountSession::report_unknown_enums(const UnknownEnumSink& unknown) {
    if (unknown.empty()) {
        return;
    }
    // 限频: 未知枚举可能每条回报都带 (某合约状态一直是新值). 逐条 notify 会刷爆前端通知环.
    // 间隔内只计数 + 记日志, 不通知.
    const int64_t now_s = std::chrono::duration_cast<std::chrono::seconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    const bool report_due =
        alert_report_due(now_s, unknown_enum_last_report_s_, kUnknownEnumReportIntervalS);
    bool first_of_batch = true;
    for (size_t i = 0; i < unknown.count; ++i) {
        const UnknownEnumInfo& info = unknown.items[i];
        // 按种类分开计数: 「我们没跟上柜台」与「柜台给了坏数据」处置不同 (issue #367 故事 8).
        uint64_t count = 0;
        std::string_view label_zh;
        if (std::string_view(info.category) == kUnknownCategoryOrderStatus) {
            count = ++unknown_enum_counts_.order_status;
            label_zh = "委托状态";
        } else if (std::string_view(info.category) == kUnknownCategoryDirection) {
            count = ++unknown_enum_counts_.direction;
            label_zh = "持仓方向";
        } else if (std::string_view(info.category) == kUnknownCategoryPriceType) {
            count = ++unknown_enum_counts_.price_type;
            label_zh = "价格类型";
        } else if (std::string_view(info.category) == kUnknownCategoryPositionEffect) {
            count = ++unknown_enum_counts_.position_effect;
            label_zh = "开平标志";
        } else {
            // 分类标签只由 td_ctp_mapping.h 的常量产出; 走到这里说明有新分类没接入.
            continue;
        }
        // 原始值用数值码记录 (CTP 侧枚举是 char 字面量, 直接格式化不可打印字符会丢证据).
        SPDLOG_ERROR("td unknown enum | account={} category={} raw_code={} count={}", account_id_,
                     info.category, static_cast<int>(info.raw_char), count);
        if (!report_due) {
            continue;  // 计数与日志已记, 通知在间隔内跳过
        }
        // 同一批里只通知一次: 一条回报可能同时带多个未知枚举, 逐条通知是重复刷屏.
        if (!first_of_batch) {
            continue;
        }
        first_of_batch = false;
        if (notify_) {
            try {
                notify_(DZ_NOTIFY_ERROR,
                        std::format("收到未知{}（原始码 {}），已标记为未知并计数", label_zh,
                                    static_cast<int>(info.raw_char)),
                        /*popup=*/false);
            } catch (const std::exception& e) {
                SPDLOG_ERROR("td unknown enum notify failed | account={} error=\"{}\"", account_id_,
                             e.what());
            }
        }
    }
    if (!report_due || first_of_batch) {
        return;  // 间隔内仅计数与日志
    }
    // 通知已发出一条: 推进限频窗口. 未知枚举只计数 + 通知, 不触发任何查询
    // (ADR 0049: 取消周期查询后不存在"重查纠正"路径; 可观测性由计数与通知承接).
    unknown_enum_last_report_s_ = now_s;
}

void AccountSession::reject_order(const DzOrderReq& req, const std::string& reason) {
    // C3: 推 REJECTED 回报让策略进程感知, 避免静默丢单 (设计 §11.1)
    // 异常不传播, 仅记日志 (符合 "宁肯乱码也不能崩溃")
    try {
        DzOrderReport rpt{};
        rpt.order_id = req.order_id;
        copy_string(rpt.strategy_id, req.strategy_id, true);
        copy_string(rpt.instrument_id, req.instrument_id, true);
        copy_string(rpt.account_id, req.account_id, true);
        rpt.direction = req.direction;
        rpt.price_type = req.price_type;
        rpt.position_effect = req.position_effect;
        rpt.status = DZ_ORDER_REJECTED;
        rpt.price = req.price;
        rpt.volume = req.volume;
        rpt.volume_traded = 0;
        rpt.date = trading_day_;
        rpt.time = 0;  // 拒单时间未定义, 留 0 (策略进程可按接收时刻处理)
        // exchange_id 从映射表查 (place_order 已校验存在, 这里兜底防异常)
        auto it = instrument_exchange_map_.find(req.instrument_id);
        if (it != instrument_exchange_map_.end()) {
            copy_string(rpt.exchange_id, it->second.exchange_id.c_str(), true);
        }
        copy_string(rpt.remark, reason.c_str(), true);

        // 持久化 OrderRecord (含 CTP 扩展字段, 留 0/空)
        OrderRecord rec{};
        rec.base = rpt;
        rec.volume_canceled = req.volume;
        rec.error_id = -1;  // 本地拒绝, 用 -1 区分 CTP 错误码
        copy_string(rec.error_msg, reason.c_str(), true);
        if (trading_day_ > 0) {
            dztrader::Date d{trading_day_};
            auto* end = std::format_to_n(rec.trading_day, sizeof(rec.trading_day) - 1,
                                         "{:04d}{:02d}{:02d}", d.year(), d.month(), d.day())
                            .out;
            *end = '\0';
        }

        // Task 5: 本地拒单不经重放过滤器（本地事件必新，spec §4.1 含本地拒单路径收口）。
        // 分配 seq（与 CTP 回报同主线程交错时，同一函数内先 ++seq 后 write_*，无并发，
        // 帧序 = seq 序单调性成立）+ 更新**父单**基准（防后续重放误转发）。
        //
        // #581：本地拒单**不经过**父单聚合转移函数（ADR 0067 决策 6：`REJECTED` 只来自本地
        // 路径）。走 `accept_local_reject`——它把父单行整行写成这条拒绝记录，不融合 leg。
        const uint64_t seq = ++seq_counter_;
        rec.base.seq = seq;
        report_filter_->accept_local_reject(rec, seq);

        write_order_rpt(rec.base);
        persist_order(rec);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td reject_order failed | account={} order_id={} error=\"{}\"", account_id_,
                     req.order_id, e.what());
    }
}

void AccountSession::write_risk_reject(const std::string& account_id,
                                       const std::string& rule_name,
                                       const std::string& reason) {
    // C3: 推 DZ_FRAME_TD_RISK_REJECT, payload=JSON (契约 td-risk-reject)
    // 异常不传播 (设计 §8.2)
    try {
        platform::DzRiskReject reject;
        reject.account_id = account_id;
        reject.rule_name = rule_name;
        reject.reason = reason;
        reject.timestamp_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::system_clock::now().time_since_epoch())
                                  .count();
        platform::write_ext_json(event_writer_, DZ_FRAME_TD_RISK_REJECT, reject);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td write_risk_reject failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

void AccountSession::persist_order(const OrderRecord& r) {
    persist_writers_.trade.enqueue(PersistTask{PersistTask::Kind::Order, r});
}

void AccountSession::persist_trade(const TradeRecord& r) {
    persist_writers_.trade.enqueue(PersistTask{PersistTask::Kind::Trade, r});
}

PositionHolding* AccountSession::ensure_holding(const std::string& instrument_id,
                                                const std::string& exchange_hint) {
    auto it = holdings_.find(instrument_id);
    if (it != holdings_.end()) return &it->second;
    std::string exchange_id = exchange_hint;
    if (exchange_id.empty()) {
        auto ex = instrument_exchange_map_.find(instrument_id);
        if (ex != instrument_exchange_map_.end()) exchange_id = ex->second.exchange_id;
    }
    auto ins = holdings_.emplace(instrument_id, PositionHolding(instrument_id, exchange_id)).first;
    return &ins->second;
}

bool AccountSession::is_spread_instrument(const std::string& instrument_id) const {
    auto it = instrument_exchange_map_.find(instrument_id);
    // 合约表未命中 (尚未加载 / 柜台没返回该合约): 按普通合约处理, 不猜 —— 漏判比误判成
    // 组合合约安全 (误判会让一笔真实单腿持仓静默消失).
    return it != instrument_exchange_map_.end() && it->second.product_class == DZ_PRODUCT_SPREAD;
}

void AccountSession::note_live_report_time(int64_t report_epoch_s) {
    if (report_epoch_s > last_live_report_epoch_s_) {
        last_live_report_epoch_s_ = report_epoch_s;
    }
}

void AccountSession::check_replay_external_order(const OrderRecord& rpt) {
    if (!replay_external_only_alarm(replaying_, rpt.insert_time, last_live_report_epoch_s_)) {
        return;
    }
    ++replay_external_missed_count_;
    // 逐笔 ERROR 留证 (假设失效时重放会成批命中, 需要能追到具体委托); 通知按最小间隔限频,
    // 避免一次重放风暴把前端通知环刷爆.
    SPDLOG_ERROR(
        "td external order only in login replay | account={} instrument={} order_ref={} "
        "insert_time={} last_live_time={} missed_count={}",
        account_id_, rpt.base.instrument_id, rpt.order_ref, rpt.insert_time,
        last_live_report_epoch_s_, replay_external_missed_count_);
    const int64_t now_s = std::chrono::duration_cast<std::chrono::seconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    if (!alert_report_due(now_s, replay_external_last_alert_s_, kReplayExternalAlertIntervalS)) {
        return;
    }
    replay_external_last_alert_s_ = now_s;
    if (!notify_) {
        return;
    }
    try {
        notify_(DZ_NOTIFY_ERROR,
                std::format("外部单仅出现在登录重放中（实时流未推送，累计 {} 笔）：私有流可能不是"
                            "投资者级或存在推送缺口，持仓偏差将持续到下次登录",
                            replay_external_missed_count_),
                /*popup=*/false);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td replay external alert notify failed | account={} error=\"{}\"",
                     account_id_, e.what());
    }
}

void AccountSession::fill_position_info(DzPositionInfo& pos,
                                        const PositionHolding& h,
                                        DzDirection dir) {
    const PositionSide& s = h.side(dir);
    copy_string(pos.instrument_id, h.instrument_id().c_str(), true);
    copy_string(pos.exchange_id, h.exchange_id().c_str(), true);
    copy_string(pos.account_id, account_id_.c_str(), true);
    pos.direction = dir;
    pos.volume = s.volume();
    pos.today_volume = s.today;
    pos.yd_volume = s.yd;
    pos.frozen_volume = s.frozen();
    pos.price = s.price;
    pos.date = trading_day_;
    pos.seq = s.seq;
}

void AccountSession::push_position(PositionHolding& h, DzDirection dir, bool persist) {
    uint64_t seq = ++seq_counter_;
    h.set_seq(dir, seq);
    DzPositionInfo pos{};
    fill_position_info(pos, h, dir);
    platform::write_struct(event_writer_, DZ_FRAME_POSITION_INFO, pos);
    if (persist) {
        persist_writers_.trade.enqueue(PersistTask{.kind = PersistTask::Kind::Position,
                                                   .data = std::vector<DzPositionInfo>{pos},
                                                   .account_id = account_id_,
                                                   .trading_day = trading_day_});
    }
    SPDLOG_DEBUG("td position push | account={} instrument={} dir={} volume={} frozen={} seq={}",
                 account_id_, h.instrument_id(), static_cast<int>(dir), pos.volume,
                 pos.frozen_volume, seq);
}

void AccountSession::pre_freeze_leg(PositionHolding* holding,
                                    const std::string& order_ref,
                                    const PlannedLeg& leg) {
    if (holding == nullptr) return;  // 会话尚无该合约持仓: 没有可冻的量
    // 键必须是**归一化后**的 `OrderRef`：回报侧 `apply_order` 用的就是回报原样回传的
    // 12 位补零形态。两处不一致会让「预冻结写一条、回报又写一条」——冻结翻倍，且终态只
    // 删得掉其中一条，余下的永久残留（可用量被永久占住 → 后续平仓被本地拒）。
    ActiveOrderUpdate upd{};
    upd.instrument_id = holding->instrument_id();
    upd.order_ref = normalize_order_ref(order_ref);
    upd.direction = leg.direction;
    upd.effect = leg.position_effect;
    upd.status = DZ_ORDER_SUBMITTING;  // 已发出、尚无回报
    upd.volume = leg.volume;
    upd.volume_traded = 0;
    const SideChange ch = holding->apply_pre_freeze(upd);
    push_freeze_change(*holding, ch);
    if (ch.any()) {
        SPDLOG_DEBUG("td pre freeze | account={} instrument={} order_ref={} effect={} volume={}",
                     account_id_, upd.instrument_id, upd.order_ref,
                     static_cast<int>(leg.position_effect), leg.volume);
    }
}

void AccountSession::release_pre_freeze(PositionHolding* holding, const std::string& order_ref) {
    if (holding == nullptr) return;
    const SideChange ch = holding->release_freeze(normalize_order_ref(order_ref));
    push_freeze_change(*holding, ch);
    if (ch.any()) {
        SPDLOG_DEBUG("td pre freeze released | account={} instrument={} order_ref={}", account_id_,
                     holding->instrument_id(), normalize_order_ref(order_ref));
    }
}

void AccountSession::push_freeze_change(PositionHolding& h, const SideChange& change) {
    // 冻结是**可观察的业务状态**（契约 td-data-sync §3：任一业务字段变化即取 seq 推帧 +
    // 单行 upsert）。不推帧的话「发单后立刻读 POSITION_INFO 的 frozen_volume」读不到，
    // 本地预冻结的行为既无法验收也无法被策略感知。
    if (change.long_changed) push_position(h, DZ_DIRECTION_LONG);
    if (change.short_changed) push_position(h, DZ_DIRECTION_SHORT);
}

void AccountSession::apply_position_query() {
    bool any_change = false;
    bool any_gone = false;
    std::unordered_set<PositionQueryKey, PositionQueryKeyHash> group;
    for (const auto& [key, agg] : position_query_agg_) {
        PositionHolding* h = ensure_holding(key.instrument_id, agg.exchange_id);
        DzDirection dir = static_cast<DzDirection>(key.direction);
        // 均价 = PositionCost / (持仓量 × 合约乘数); 缺乘数时留 0 (防除零/错价).
        double price = (agg.volume > 0 && agg.volume_multiple > 0)
                           ? agg.cost / (static_cast<double>(agg.volume) * agg.volume_multiple)
                           : 0.0;
        auto ch = h->apply_query_side(dir, agg.volume, agg.yd, price);
        if (ch.long_changed) {
            push_position(*h, DZ_DIRECTION_LONG);
            any_change = true;
        }
        if (ch.short_changed) {
            push_position(*h, DZ_DIRECTION_SHORT);
            any_change = true;
        }
        group.insert(key);
    }
    for (auto& [inst, h] : holdings_) {
        for (DzDirection dir : {DZ_DIRECTION_LONG, DZ_DIRECTION_SHORT}) {
            PositionQueryKey key{inst, static_cast<int8_t>(dir)};
            if (group.contains(key)) continue;
            auto ch = h.apply_query_side(dir, 0, 0, 0.0);
            if ((dir == DZ_DIRECTION_LONG && ch.long_changed) ||
                (dir == DZ_DIRECTION_SHORT && ch.short_changed)) {
                push_position(h, dir, /*persist=*/false);  // 零帧只推不落库, 行由重灌 DELETE
                any_gone = true;
            }
        }
    }
    // 活动平仓挂单全量种入 (含外部单; rebuild 内部按合约过滤), 先于重灌组构建
    auto orders = report_filter_->active_orders(trading_day_);
    std::vector<ActiveOrderUpdate> updates;
    updates.reserve(orders.size());
    for (const auto& o : orders) {
        // #580: 用 **leg 的真实开平** 而不是父单语义重建冻结。落库的
        // `base.position_effect` 对 AUTO 父单是 AUTO，而 `apply_order` 对 AUTO 直接
        // return —— 用它重建会让在飞平仓腿的冻结在重启/重连后凭空消失（可用量虚高 → 超平）。
        updates.push_back(ActiveOrderUpdate{
            std::string(o.base.instrument_id), std::string(o.order_ref), o.base.direction,
            o.leg_effect(), o.base.status, o.base.volume, o.base.volume_traded});
    }
    for (auto& [inst, h] : holdings_) {
        auto ch = h.rebuild_active_orders(updates);
        if (ch.long_changed) push_position(h, DZ_DIRECTION_LONG);
        if (ch.short_changed) push_position(h, DZ_DIRECTION_SHORT);
    }
    // 冻结对账: 活动平仓挂单全量种入后再比对 (首个查询/重连时本地冻结尚未种入,
    // 先比会误报); CTP 冻结总量与本地推导不符仅 WARN (不覆盖, CTP 无今昨拆分).
    for (const auto& [key, agg] : position_query_agg_) {
        auto it = holdings_.find(key.instrument_id);
        if (it == holdings_.end()) continue;
        int64_t local_frozen = it->second.side(static_cast<DzDirection>(key.direction)).frozen();
        if (agg.ctp_frozen != local_frozen) {
            SPDLOG_WARN("td position frozen mismatch | account={} instrument={} ctp={} local={}",
                        account_id_, key.instrument_id, agg.ctp_frozen, local_frozen);
        }
    }
    if (!position_baseline_ready_ || any_change || any_gone) {
        position_query_group_.clear();
        for (const auto& [key, agg] : position_query_agg_) {
            auto it = holdings_.find(key.instrument_id);
            if (it == holdings_.end()) continue;
            DzPositionInfo pos{};
            fill_position_info(pos, it->second, static_cast<DzDirection>(key.direction));
            position_query_group_.push_back(pos);
        }
        persist_writers_.trade.enqueue(PersistTask{.kind = PersistTask::Kind::PositionRebuild,
                                                   .data = std::move(position_query_group_),
                                                   .account_id = account_id_,
                                                   .trading_day = trading_day_});
        position_query_group_.clear();
    }
    position_baseline_ready_ = true;
}

// ============================================================================
// 内部辅助: 缓冲回报 (设计 §5.3)
// ============================================================================

void AccountSession::buffer_order_rpt(const OnRtnOrderField& f) {
    if (buffered_orders_.size() >= kMaxBuffered) {
        buffered_orders_.pop_front();
        SPDLOG_ERROR("td buffer overflow, drop oldest order | account={}", account_id_);
    }
    buffered_orders_.push_back(f);
}

void AccountSession::buffer_trade_rpt(const OnRtnTradeField& f) {
    if (buffered_trades_.size() >= kMaxBuffered) {
        buffered_trades_.pop_front();
        SPDLOG_ERROR("td buffer overflow, drop oldest trade | account={}", account_id_);
    }
    buffered_trades_.push_back(f);
}

void AccountSession::replay_buffered_reports() {
    if (buffered_orders_.empty() && buffered_trades_.empty()) return;
    SPDLOG_INFO("td replay buffered | account={} orders={} trades={}", account_id_,
                buffered_orders_.size(), buffered_trades_.size());
    // Task 6: 重放发生在状态机转 Ready 之前 (flush 屏障前), 状态仍是
    // LoadingInstruments, on_rtn_order/on_rtn_trade 会走缓冲分支把回报重新入缓冲.
    // 置 replaying_ 标志使缓冲分支放行, 重放完清除.
    replaying_ = true;
    while (!buffered_orders_.empty()) {
        on_rtn_order(buffered_orders_.front());
        buffered_orders_.pop_front();
    }
    while (!buffered_trades_.empty()) {
        on_rtn_trade(buffered_trades_.front());
        buffered_trades_.pop_front();
    }
    replaying_ = false;
}

// ============================================================================
// C5: 补齐缺失的 SPI 事件处理
// 设计原则: "宁肯乱码也不能崩溃", 所有 handler 异常不传播, 仅记日志
// ============================================================================

// === on_rsp_qry_order: 委托查询响应 (RESTART 崩溃恢复补登, 设计 §5.6) ===
// 仅记日志, 不修改 OrderRefMap (避免覆盖活跃订单). is_last 时记 INFO.
void AccountSession::on_rsp_qry_order(const OnRspQryOrderField& f) {
    try {
        if (f.order) {
            SPDLOG_DEBUG(
                "td qry order | account={} instrument={} order_ref={} status={} is_last={}",
                account_id_, f.order->InstrumentID, f.order->OrderRef,
                magic_enum::enum_name(STATUS_CTP2VT(f.order->OrderStatus)), f.is_last);
        }
        if (f.is_last) {
            SPDLOG_INFO("td qry order done | account={}", account_id_);
        }
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_qry_order failed | account={} error=\"{}\"", account_id_, e.what());
    }
}

// === on_rsp_qry_trading_account: 资金查询响应 ===
// Task 6 (spec §4.2 查询链路响应侧 2003 写端 + 登录收尾):
// to_dz_trading_account -> seq 分配 -> 推 DZ_FRAME_TRADING_ACCOUNT -> persist.
// is_last/失败驱动登录收尾状态机 (资金查询完成).
void AccountSession::apply_trading_account_row(const CThostFtdcTradingAccountField& row,
                                               TradingAccountWriteSource source) {
    // 契约 ADR 0045 决策 4 / ADR 0046：**资金行只在持仓查询成功之后写入**。
    // 两个后果都必须避免，所以守卫放在唯一写入点（而不是只在某个调用点）：
    // 1) 锚点日一致性——锚点日 = positions / trading_accounts 两张快照表的 MAX(date)；
    //    持仓查询失败时若资金行仍写当日，锚点推进到当日而 positions 当日无行 → 持仓
    //    REST 返回空数组 = 假空仓（ADR 0045 决策 3 判定最危险的形态）。
    // 2) 「资金行与持仓行同日」——锚点推进到当日时持仓行集已一致。
    // 运行期刷新同样受此守卫（ADR 0055 决策 4）：不因盘中事件把锚点推前。
    if (!position_query_ok_) {
        SPDLOG_WARN(
            "td trading account skipped, position not ready | account={}"
            " reason=position_query_failed",
            account_id_);
        return;
    }
    DzTradingAccount acct = to_dz_trading_account(row, account_id_, trading_day_);
    acct.seq = ++seq_counter_;
    platform::write_struct(event_writer_, DZ_FRAME_TRADING_ACCOUNT, acct);
    persist_writers_.trade.enqueue(PersistTask{.kind = PersistTask::Kind::TradingAccount,
                                               .data = acct,
                                               .account_id = account_id_,
                                               .trading_day = trading_day_});
    if (source == TradingAccountWriteSource::kRuntime) {
        SPDLOG_INFO("td runtime fund refresh | account={} balance={} available={} seq={}",
                    account_id_, acct.balance, acct.available, acct.seq);
    } else {
        SPDLOG_INFO("td qry trading account | account={} balance={} available={} seq={}",
                    account_id_, acct.balance, acct.available, acct.seq);
    }
}

// === on_rsp_qry_trading_account: 资金查询响应（登录收尾 + 运行期刷新，ADR 0055） ===
void AccountSession::on_rsp_qry_trading_account(const OnRspQryTradingAccountField& f) {
    // 终检发现 1: 陈旧响应防护 — 旧会话迟到的资金查询响应会错误分配 seq (污染取号器)
    // 并重复触发收尾, 一律丢弃。
    if (query_gen_ != generation_) {
        return;
    }
    const bool runtime =
        runtime_account_request_id_ != 0 && f.request_id == runtime_account_request_id_;
    // 登录链：必须由本会话真实发起过（在途 id 非 0）且回显匹配；未发起时 id=0 的响应
    // 一律丢弃（account_query_request_id_ 初始 / 收口后为 0，不能当成「任意 id=0 都接受」）。
    const bool login = account_query_request_id_ != 0 && f.request_id == account_query_request_id_;
    if (!runtime && !login) {
        return;  // 迟到 / 重复 / 非本链响应
    }

    if (runtime) {
        // 运行期分支必须自带异常边界：写入（帧/persist）或通知抛出时若不收口，
        // 在途 lane 会永久悬挂（超时已撤、id 已清），该账户刷新停摆到重连。
        try {
            if (state_machine_.state() != TdState::Ready) {
                // 离开 Ready（登出 / 日切）后的迟到运行期响应：复位通道，不写表不推帧。
                cancel_runtime_query_timeout();
                if (query_lane_timer_id_ != 0) {
                    timer_queue_.cancel(query_lane_timer_id_);
                    query_lane_timer_id_ = 0;
                    query_lane_timer_deadline_ = QueryPacer::TimePoint{};
                }
                runtime_account_request_id_ = 0;
                query_lane_.reset();
                return;
            }
            cancel_runtime_query_timeout();
            runtime_account_request_id_ = 0;
            const bool failed = f.rsp_info && f.rsp_info->ErrorID != 0;
            if (failed) {
                SPDLOG_WARN("td runtime fund query failed | account={} error_id={} error=\"{}\"",
                            account_id_, f.rsp_info->ErrorID,
                            dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg));
                query_lane_.note_failure(query_now(), QueryKind::TradingAccount);
                handle_runtime_query_failure(QueryKind::TradingAccount);
                return;
            }
            if (f.trading_account) {
                apply_trading_account_row(*f.trading_account, TradingAccountWriteSource::kRuntime);
            }
            if (f.is_last) {
                query_lane_.note_response(query_now(), QueryKind::TradingAccount);
                // 发送后到达的事件（pending）在收口后补一笔（不丢）。
                schedule_query_lane_pump();
            }
        } catch (const std::exception& e) {
            SPDLOG_ERROR("td on_rsp_qry_trading_account runtime failed | account={} error=\"{}\"",
                         account_id_, e.what());
            cancel_runtime_query_timeout();
            runtime_account_request_id_ = 0;
            query_lane_.note_failure(query_now(), QueryKind::TradingAccount);
            handle_runtime_query_failure(QueryKind::TradingAccount);
        } catch (...) {
            SPDLOG_ERROR(
                "td on_rsp_qry_trading_account runtime failed | account={} error=\"unknown\"",
                account_id_);
            cancel_runtime_query_timeout();
            runtime_account_request_id_ = 0;
            query_lane_.note_failure(query_now(), QueryKind::TradingAccount);
            handle_runtime_query_failure(QueryKind::TradingAccount);
        }
        return;
    }

    // 登录收尾链（行为与 ADR 0045/0046 一致，不因运行期刷新改变）。
    try {
        if (f.trading_account) {
            apply_trading_account_row(*f.trading_account, TradingAccountWriteSource::kLogin);
        } else if (f.rsp_info && f.rsp_info->ErrorID != 0) {
            SPDLOG_ERROR("td qry trading account error | account={} error_id={} error=\"{}\"",
                         account_id_, f.rsp_info->ErrorID,
                         dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg));
        }
        if (f.is_last) {
            note_query_done();  // 本查询收口（成功或错误均由 is_last 收尾）
            cancel_account_query_watchdog();
            account_query_request_id_ = 0;
            // 资金查询完成 -> 进入收尾序列 (replay -> flush -> ready), 由 drive_finalizer 推进.
            // 幂等防御: 超时/失败路径已推进过 kQueryAccount 时, 迟到的 is_last 不再重复收尾.
            if (finalizer_.phase() == Phase::kQueryAccount) {
                finalizer_.on_account_done();
                finalize_login();
            }
        }
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_qry_trading_account failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// === on_rsp_qry_transfer_serial: 转账流水查询响应（运行期，#933） ===
void AccountSession::on_rsp_qry_transfer_serial(const OnRspQryTransferSerialField& f) {
    // 陈旧响应防护：旧会话迟到的转账流水响应一律丢弃。
    if (query_gen_ != generation_) {
        return;
    }
    // 仅接受本链在途 request_id；迟到 / 重复 / 非本链响应丢弃。
    if (runtime_transfer_serial_request_id_ == 0 ||
        f.request_id != runtime_transfer_serial_request_id_) {
        return;
    }
    // 与运行期资金分支同型：自带异常边界，异常时不悬挂在途 lane。
    try {
        if (state_machine_.state() != TdState::Ready) {
            // 离开 Ready（登出 / 日切）后的迟到响应：复位通道，不写表。
            cancel_runtime_transfer_serial_query_timeout();
            if (query_lane_timer_id_ != 0) {
                timer_queue_.cancel(query_lane_timer_id_);
                query_lane_timer_id_ = 0;
                query_lane_timer_deadline_ = QueryPacer::TimePoint{};
            }
            runtime_transfer_serial_request_id_ = 0;
            query_lane_.reset();
            return;
        }
        if (f.rsp_info && f.rsp_info->ErrorID != 0) {
            SPDLOG_WARN(
                "td runtime transfer serial query failed | account={} error_id={} error=\"{}\"",
                account_id_, f.rsp_info->ErrorID, dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg));
            cancel_runtime_transfer_serial_query_timeout();
            runtime_transfer_serial_request_id_ = 0;
            query_lane_.note_failure(query_now(), QueryKind::TransferSerial);
            handle_runtime_query_failure(QueryKind::TransferSerial);
            return;
        }
        if (f.transfer_serial) {
            // 分片逐行 upsert：每行一条 PersistTask（坏日期/非有限金额跳过 + WARN，不失败）。
            const std::optional<TransferSerialRecord> rec =
                to_transfer_serial_record(*f.transfer_serial);
            if (rec.has_value()) {
                persist_writers_.trade.enqueue(
                    PersistTask{.kind = PersistTask::Kind::TransferSerial,
                                .data = *rec,
                                .account_id = account_id_});
            } else {
                SPDLOG_WARN(
                    "td transfer serial row skipped | account={} reason=invalid_date_or_amount",
                    account_id_);
            }
        }
        if (f.is_last) {
            cancel_runtime_transfer_serial_query_timeout();
            runtime_transfer_serial_request_id_ = 0;
            query_lane_.note_response(query_now(), QueryKind::TransferSerial);
            // 发送后到达的事件（pending）在收口后补一笔（不丢）。
            schedule_query_lane_pump();
        }
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_qry_transfer_serial failed | account={} error=\"{}\"", account_id_,
                     e.what());
        cancel_runtime_transfer_serial_query_timeout();
        runtime_transfer_serial_request_id_ = 0;
        query_lane_.note_failure(query_now(), QueryKind::TransferSerial);
        handle_runtime_query_failure(QueryKind::TransferSerial);
    } catch (...) {
        SPDLOG_ERROR("td on_rsp_qry_transfer_serial failed | account={} error=\"unknown\"",
                     account_id_);
        cancel_runtime_transfer_serial_query_timeout();
        runtime_transfer_serial_request_id_ = 0;
        query_lane_.note_failure(query_now(), QueryKind::TransferSerial);
        handle_runtime_query_failure(QueryKind::TransferSerial);
    }
}

// === on_rsp_qry_investor_position: 持仓查询响应 ===
// 登录收尾阶段一 (spec §4.2 查询链路响应侧): 逐行累加 (同 key 多行合并), is_last 收口应用 —
// 聚合模型 diff 推帧 / 全平零帧 / 活动委托重灌 / PositionRebuild 全量重灌落库.
// 失败按有限重试处理 (ADR 0049 决策 3); 成功后才发起资金查询 (CTP 流控串行).
void AccountSession::on_rsp_qry_investor_position(const OnRspQryInvestorPositionField& f) {
    if (query_gen_ != generation_ || f.request_id != position_query_request_id_) return;
    // 本次登录已判失败 (重试耗尽): 迟到/重复响应一律忽略, 不再触发任何查询.
    if (finalizer_.position_failed()) return;
    try {
        // 只处理当前持仓 > 0 的行: CTP 会返回 Position=0 的「已全平」行 (其他字段可能非 0),
        // 它对今昨/总量没有贡献; 消失的合约由整组原子替换移除, 不落 0 量行.
        // 不再用 YdPosition 判行存在性——它是交易日开始时的静态昨仓, 不代表当前有持仓.
        const bool has_row = f.investor_position && f.investor_position->Position > 0;
        if (has_row) {
            const auto& p = *f.investor_position;
            // 套利 / 组合合约的持仓行跳过: 不入库、不推帧, 只记 DEBUG 说明「为什么持仓比柜台
            // 少一行」(ADR 0049 决策 6). 盘后自动组合是交易所行为, 客户未申请也会生成组合
            // 持仓; 若当普通合约聚合, 会凭空造出一条「净持仓→多头、均价 0」的持仓.
            if (is_spread_instrument(p.InstrumentID)) {
                SPDLOG_DEBUG("td position spread row skipped | account={} instrument={} volume={}",
                             account_id_, p.InstrumentID, p.Position);
            } else {
                // 均价换算需合约乘数 (PositionCost 为金额); 合约表未命中/缺失时留 0 -> 均价 0.
                double volume_multiple = 0.0;
                if (auto ex = instrument_exchange_map_.find(p.InstrumentID);
                    ex != instrument_exchange_map_.end()) {
                    volume_multiple = ex->second.volume_multiple;
                }
                const std::optional<DzPositionInfo> mapped =
                    to_dz_position(p, account_id_, trading_day_, volume_multiple);
                // 净持仓('1'): 合法 CTP 枚举, 但持仓记账只有多/空两侧 (查询聚合键 /
                // PositionHolding / positions 唯一键; Net 是回报/展示的兼容口径), 且持仓查询
                // 实际按多/空返回 (ADR 0049 决策 9) —— 跳过该行 + WARN, 不产生持仓记录.
                // **不得**走未知方向分支: 那会作废整轮快照 → 基准查询失败 → 账户登录不上,
                // 等于让一个实际不存在的输入把账户打死; 也**不得**归为多头 (凭空造持仓).
                if (!mapped.has_value()) {
                    SPDLOG_WARN(
                        "td position net direction row skipped | account={} instrument={} "
                        "volume={}",
                        account_id_, p.InstrumentID, p.Position);
                } else {
                    const DzPositionInfo& pos = *mapped;
                    // TodayPosition 越界 = 柜台坏数据: 映射层已按契约 td-data-sync §3 夹取并
                    // 派生非负 yd, 这里补 WARN 留证 (映射层保持纯函数, 不自己记日志). 判据直接
                    // 用映射结果与原始字段的差异, 不重复夹取边界; 带方向使同合约多空两行可区分.
                    if (pos.today_volume != p.TodayPosition) {
                        SPDLOG_WARN(
                            "td position today/yd anomalous, clamped | account={} instrument={} "
                            "position={} today_position={} direction={}",
                            account_id_, p.InstrumentID, p.Position, p.TodayPosition,
                            static_cast<int>(pos.direction));
                    }
                    // 未知方向不能当多头写进持仓 (那会把空头写成多头, 净敞口反向), 也不能只把
                    // 这一行丢掉——那会让本轮快照看起来「这个合约空了」，apply_position_query
                    // 会把它的已知持仓清零（幽灵空仓, ADR 0045 决策 3 判定的最危险形态）。
                    // 读不懂的一行等价于本轮快照不可信: 整轮不应用, 保留上次已知快照。
                    if (pos.direction == DZ_DIRECTION_UNKNOWN) {
                        UnknownEnumSink unknown;
                        unknown.add(kUnknownCategoryDirection, p.PosiDirection);
                        report_unknown_enums(unknown);
                        position_query_unknown_direction_ = true;
                    } else {
                        PositionQueryKey key{std::string(pos.instrument_id),
                                             static_cast<int8_t>(pos.direction)};
                        PositionQueryAgg& agg = position_query_agg_[key];
                        // 今昨以映射层的 TodayPosition 口径为准 (契约 td-data-sync §3): 逐行先
                        // 算 today/yd 再累加, YdPosition 是静态昨仓, 不参与当前昨仓
                        // (多行合并也不能只累加 Position).
                        agg.volume += pos.volume;
                        agg.yd += pos.yd_volume;
                        agg.cost += p.PositionCost;
                        agg.volume_multiple = volume_multiple;
                        agg.ctp_frozen += static_cast<int64_t>(p.LongFrozen) + p.ShortFrozen;
                        if (agg.exchange_id.empty()) agg.exchange_id = p.ExchangeID;
                    }
                }
            }
        }
        // #885: CTP 实盘持仓查询成功分片（含末片）pRspInfo 为 nullptr（2026-12-14 现场样本）。
        // 空指针表示「无错误信息」，不是错误信号；只有携带 rsp_info 且 ErrorID != 0 才是错误分片
        // (与其余 OnRspQry* 回调的 `f.rsp_info && f.rsp_info->ErrorID != 0` 口径一致)。
        // #790 判据二: 错误落在**非末片**响应上时置粘滞标记, 后续干净分片不得覆盖;
        // is_last 一律凭粘滞标记判失败。
        const bool error_chunk = f.rsp_info && f.rsp_info->ErrorID != 0;
        if (error_chunk) {
            const int error_id = f.rsp_info->ErrorID;
            const std::string error_msg = dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg);
            if (!position_query_error_sticky_) {
                position_query_error_sticky_ = true;
                position_query_error_id_ = error_id;
                position_query_error_message_ =
                    std::format("柜台返回错误，错误码 {}：{}", error_id, error_msg);
            }
            SPDLOG_ERROR(
                "td qry position error chunk | account={} error_id={} is_last={} error=\"{}\"",
                account_id_, error_id, f.is_last, error_msg);
        }
        if (f.is_last) {
            position_query_in_flight_ = false;
            cancel_position_query_timeout_timer();
            note_query_done();
            // 本分支负责的失败判据: 任一分片带错误 (粘滞), 或本轮出现读不懂的方向
            // (整轮快照不可信 → 等价「查询结果不可用」)。其余判据 (请求返回非 0 / 超时)
            // 在发起侧处理, 完整清单见 on_position_query_attempt_failed 注释。
            // **零行不是失败**: is_last 无错（rsp_info 缺失或 ErrorID == 0）即成功, 空账户合法,
            // 由 apply_position_query 整组替换为当日空集 —— 「查不到」与「查失败」严格分开。
            if (position_query_error_sticky_) {
                on_position_query_attempt_failed(
                    TdFailureCode::PositionRejected, position_query_error_message_,
                    "position query returned error", position_query_error_id_);
                return;
            }
            if (position_query_unknown_direction_) {
                on_position_query_attempt_failed(TdFailureCode::PositionRejected,
                                                 "柜台返回无法识别的持仓方向，整轮快照不可信",
                                                 "unknown position direction");
                return;
            }
            position_query_ok_ = true;
            if (!position_rebuild_consumed_) {
                position_rebuild_consumed_ = true;
                apply_position_query();
            }
            if (finalizer_.phase() == Phase::kQueryPosition) {
                finalizer_.on_position_done();
                req_qry_trading_account();
            }
        }
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_qry_investor_position failed | account={} error=\"{}\"",
                     account_id_, e.what());
    }
}

// === on_rsp_order_insert: 报单录入响应 (CTP 同步拒单, 设计 §11.1) ===
// rsp_info 有错误时, 查 OrderRefMap 找 order_id, 构建 REJECTED OrderRecord 推 SHM + 持久化
void AccountSession::on_rsp_order_insert(const OnRspOrderInsertField& f) {
    try {
        if (f.rsp_info && f.rsp_info->ErrorID == 0) {
            // 无错误 (罕见), 仅记 DEBUG
            if (f.input_order) {
                SPDLOG_DEBUG(
                    "td rsp order insert (no error) | account={} instrument={} order_ref={}",
                    account_id_, f.input_order->InstrumentID, f.input_order->OrderRef);
            }
            return;
        }

        // I8: rsp_info 缺失视为失败 (与 on_rsp_authenticate / on_rsp_user_login 一致)
        int error_id = f.rsp_info ? f.rsp_info->ErrorID : -1;
        std::string error_msg =
            f.rsp_info ? dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg) : "rsp_info is null";

        if (!f.input_order) {
            SPDLOG_ERROR(
                "td rsp order insert error, no input_order | account={} error_id={} error=\"{}\"",
                account_id_, error_id, error_msg);
            return;
        }

        // 查 OrderRefMap 找 order_id。
        // #810: `CThostFtdcInputOrderField` 没有 FrontID / SessionID，回报侧用不了会话键 ——
        // 被拒的必然是**本会话刚发出**的单，因此按本会话坐标查（发单时登记的正是这一档）；
        // 查不到再回落会话未知档（发单登记发生在登录响应之前 / 历史路径）。
        const DzOrderId* local =
            order_ref_map_.find_by_order_ref(session_key(), f.input_order->OrderRef);
        if (local == nullptr) {
            SPDLOG_WARN(
                "td rsp order insert error, order_ref not found | account={} order_ref={} "
                "error_id={} error=\"{}\"",
                account_id_, f.input_order->OrderRef, error_id, error_msg);
            return;
        }

        // 内联构建 REJECTED OrderRecord
        OrderRecord rec{};
        rec.base.order_id = *local;
        // 本地单: 回填 strategy_id (策略 SDK 按 strategy_id 定向过滤回报)
        if (const std::string* sid = order_ref_map_.find_strategy(*local)) {
            copy_string(rec.base.strategy_id, sid->c_str(), true);
        }
        copy_string(rec.base.instrument_id, f.input_order->InstrumentID, true);
        copy_string(rec.base.account_id, account_id_.c_str(), true);
        copy_string(rec.base.exchange_id, f.input_order->ExchangeID, true);
        // 未知开平/价格类型/方向落成 UNKNOWN 并上报, 不兜成 Open/Limit/Sell.
        UnknownEnumSink unknown;
        map_input_order_enums(*f.input_order, rec, unknown);
        report_unknown_enums(unknown);
        // 父单开平语义（#580）：同 on_rtn_order —— 拒单回报也是策略看到的父单，开平必须是
        // 用户传入的 AUTO，而不是这个 leg 的真实开平。
        if (const DzPositionEffect* parent_effect = order_ref_map_.find_parent_effect(*local);
            parent_effect != nullptr) {
            // 同 on_rtn_order：父单语义进 base（策略可见面），leg 真实开平留在记录里，
            // 供重启后的冻结重建使用。
            rec.leg_position_effect = static_cast<int8_t>(rec.base.position_effect);
            rec.base.position_effect = *parent_effect;
        }
        rec.base.status = DZ_ORDER_REJECTED;
        rec.base.price = f.input_order->LimitPrice;
        rec.base.volume = f.input_order->VolumeTotalOriginal;
        rec.base.volume_traded = 0;
        rec.base.date = trading_day_;
        rec.base.time = 0;
        copy_string(rec.base.remark, error_msg.c_str(), true);

        copy_string(rec.order_ref, f.input_order->OrderRef, true);
        rec.volume_canceled = f.input_order->VolumeTotalOriginal;
        rec.insert_time = 0;
        rec.update_time = 0;
        rec.error_id = error_id;
        copy_string(rec.error_msg, error_msg.c_str(), true);
        if (trading_day_ > 0) {
            dztrader::Date d{trading_day_};
            auto* end = std::format_to_n(rec.trading_day, sizeof(rec.trading_day) - 1,
                                         "{:04d}{:02d}{:02d}", d.year(), d.month(), d.day())
                            .out;
            *end = '\0';
        }

        // 柜台/交易所拒单（#581）：这**不是**「本地拒单」——该 leg 已经发出去了，只是被拒。
        // 因此走 leg 回报路径（`accept_leg_report`）：它按「终态 + 零成交」参与父单聚合，
        // 而不是把整笔父单写成 REJECTED。ADR 0067 决策 6 的「REJECTED 只来自本地拒单路径」正是
        // 这一区别：一笔 AUTO 单里 1 leg 被柜台拒、另 1 leg 成交，父单应显示「部分成交后撤销」，
        // 不是「已拒绝」。
        // seq / 落库留到 flush（同轮合并推帧）。
        const OrderRecord& parent = report_filter_->accept_leg_report(rec, /*seq=*/0);
        queue_order_report(parent);

        // **释放预冻结**（#582）：柜台拒单的地位等价于「没有真实委托」，这笔 leg 不会再
        // 挂牌、不会成交。拒单不走 `OrderStatus` 状态机（ADR 0067 决策 6：CTP 拒单走
        // `OnRspOrderInsert`/`OnErrRtnOrderInsert`，融合函数的定义域里没有「被拒」），
        // 所以 `apply_order` 永远见不到它 —— 不在这里释放，这笔冻结就永久残留，
        // 可用量被永久占住（后续平仓全被本地拒）。
        //
        // 用**只查不建**的查找（不是 `ensure_holding`）：拒单一笔「会话根本没有该合约持仓」
        // 的单时，建一条空持仓会凭空造出一行幽灵持仓（`positions` 表按方向 upsert）。
        // 没有持仓 = 本来就没冻结，无事可做。
        release_pre_freeze(find_holding(rec.base.instrument_id), std::string(rec.order_ref));

        SPDLOG_ERROR(
            "td rsp order insert rejected | account={} order_id={} order_ref={} error_id={} "
            "error=\"{}\"",
            account_id_, *local, f.input_order->OrderRef, error_id, error_msg);
        // 拒单是用户要能看到的业务结果（契约 notify-ui / ADR 0060 决策 1 白名单）:
        // 进消息中心；是否出常驻 toast 由柜台「资金不足」判据决定（ADR 0080 决策 3）——
        // 资金不足需要操作员第一时间补资金, 其余拒单（策略试探/套利会高频触发）不常驻。
        // 去重折叠由 dzweb 统一做。级别 WARN: 单笔被拒不是系统故障。
        notify_order_rejected(
            std::format("下单被拒：{} {} 错误码 {}：{}", f.input_order->InstrumentID,
                        f.input_order->OrderRef, error_id, error_msg),
            is_insufficient_funds_reject(error_id, error_msg));
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_order_insert failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// === on_rsp_order_action: 报单操作响应 (撤单同步拒绝) ===
// 撤单失败不影响订单状态 (CTP 会通过 OnRtnOrder 推 CANCELLED), 记 WARN + 消息中心
void AccountSession::on_rsp_order_action(const OnRspOrderActionField& f) {
    try {
        if (f.rsp_info && f.rsp_info->ErrorID != 0) {
            std::string error_msg = dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg);
            SPDLOG_WARN(
                "td rsp order action error | account={} error_id={} error=\"{}\" order_ref={}",
                account_id_, f.rsp_info->ErrorID, error_msg,
                f.input_order_action ? f.input_order_action->OrderRef : "");
            // 撤单被拒与下单被拒对称入消息中心（ADR 0060 决策 1）；popup=false ——
            // 「资金不足」白名单只针对下单（ADR 0080 决策 3），撤单被拒基本是定位/状态竞态。
            notify_order_rejected(
                std::format("撤单被拒：{} 错误码 {}：{}",
                            f.input_order_action ? f.input_order_action->OrderRef : "",
                            f.rsp_info->ErrorID, error_msg),
                /*popup=*/false);
        }
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_order_action failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// === on_err_rtn_order_insert: 报单录入错误回报 (交易所拒单, 设计 §11.1) ===
// 类似 on_rsp_order_insert, 但 f.input_order 可能 null
void AccountSession::on_err_rtn_order_insert(const OnErrRtnOrderInsertField& f) {
    try {
        if (!f.rsp_info || f.rsp_info->ErrorID == 0) {
            return;  // 无错误, 忽略
        }

        int error_id = f.rsp_info->ErrorID;
        std::string error_msg = dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg);

        if (!f.input_order) {
            SPDLOG_ERROR(
                "td err rtn order insert, no input_order | account={} error_id={} error=\"{}\"",
                account_id_, error_id, error_msg);
            return;
        }

        // #810: 同上（`CThostFtdcInputOrderField` 无会话字段，按本会话坐标查）。
        const DzOrderId* local =
            order_ref_map_.find_by_order_ref(session_key(), f.input_order->OrderRef);
        if (local == nullptr) {
            SPDLOG_WARN(
                "td err rtn order insert, order_ref not found | account={} order_ref={} "
                "error_id={} error=\"{}\"",
                account_id_, f.input_order->OrderRef, error_id, error_msg);
            return;
        }

        // 内联构建 REJECTED OrderRecord (与 on_rsp_order_insert 一致)
        OrderRecord rec{};
        rec.base.order_id = *local;
        // 本地单: 回填 strategy_id (策略 SDK 按 strategy_id 定向过滤回报)
        if (const std::string* sid = order_ref_map_.find_strategy(*local)) {
            copy_string(rec.base.strategy_id, sid->c_str(), true);
        }
        copy_string(rec.base.instrument_id, f.input_order->InstrumentID, true);
        copy_string(rec.base.account_id, account_id_.c_str(), true);
        copy_string(rec.base.exchange_id, f.input_order->ExchangeID, true);
        // 未知开平/价格类型/方向落成 UNKNOWN 并上报, 不兜成 Open/Limit/Sell.
        UnknownEnumSink unknown;
        map_input_order_enums(*f.input_order, rec, unknown);
        report_unknown_enums(unknown);
        // 父单开平语义（#580）：同 on_rtn_order —— 拒单回报也是策略看到的父单，开平必须是
        // 用户传入的 AUTO，而不是这个 leg 的真实开平。
        if (const DzPositionEffect* parent_effect = order_ref_map_.find_parent_effect(*local);
            parent_effect != nullptr) {
            // 同 on_rtn_order：父单语义进 base（策略可见面），leg 真实开平留在记录里，
            // 供重启后的冻结重建使用。
            rec.leg_position_effect = static_cast<int8_t>(rec.base.position_effect);
            rec.base.position_effect = *parent_effect;
        }
        rec.base.status = DZ_ORDER_REJECTED;
        rec.base.price = f.input_order->LimitPrice;
        rec.base.volume = f.input_order->VolumeTotalOriginal;
        rec.base.volume_traded = 0;
        rec.base.date = trading_day_;
        rec.base.time = 0;
        copy_string(rec.base.remark, error_msg.c_str(), true);

        copy_string(rec.order_ref, f.input_order->OrderRef, true);
        rec.volume_canceled = f.input_order->VolumeTotalOriginal;
        rec.insert_time = 0;
        rec.update_time = 0;
        rec.error_id = error_id;
        copy_string(rec.error_msg, error_msg.c_str(), true);
        if (trading_day_ > 0) {
            dztrader::Date d{trading_day_};
            auto* end = std::format_to_n(rec.trading_day, sizeof(rec.trading_day) - 1,
                                         "{:04d}{:02d}{:02d}", d.year(), d.month(), d.day())
                            .out;
            *end = '\0';
        }

        // 同 on_rsp_order_insert（#581）：交易所拒单是**已发出 leg** 的终态回报，走 leg 聚合路径。
        // seq / 落库留到 flush（同轮合并推帧）。
        const OrderRecord& parent = report_filter_->accept_leg_report(rec, /*seq=*/0);
        queue_order_report(parent);

        // 同 on_rsp_order_insert（#582）：拒单不进 `OrderStatus` 状态机，必须在这里显式释放
        // 预冻结（同样只查不建，避免为没有持仓的合约造出幽灵持仓）。
        release_pre_freeze(find_holding(rec.base.instrument_id), std::string(rec.order_ref));

        SPDLOG_ERROR(
            "td err rtn order insert rejected | account={} order_id={} order_ref={} error_id={} "
            "error=\"{}\"",
            account_id_, *local, f.input_order->OrderRef, error_id, error_msg);
        // 同 on_rsp_order_insert: 交易所拒单也要进消息中心（ADR 0060 决策 1）；
        // 交易所可能不复用 CTP 码、只给「资金不足」文本，判据同时看码与文本（ADR 0080 决策 3）。
        notify_order_rejected(
            std::format("下单被拒：{} {} 错误码 {}：{}", f.input_order->InstrumentID,
                        f.input_order->OrderRef, error_id, error_msg),
            is_insufficient_funds_reject(error_id, error_msg));
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_err_rtn_order_insert failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// === on_err_rtn_order_action: 报单操作错误回报 (撤单被拒) ===
// 同 on_rsp_order_action, 记 WARN + 消息中心 (撤单被拒不影响订单状态)
void AccountSession::on_err_rtn_order_action(const OnErrRtnOrderActionField& f) {
    try {
        if (f.rsp_info && f.rsp_info->ErrorID != 0) {
            std::string error_msg = dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg);
            SPDLOG_WARN(
                "td err rtn order action | account={} error_id={} error=\"{}\" order_ref={}",
                account_id_, f.rsp_info->ErrorID, error_msg,
                f.order_action ? f.order_action->OrderRef : "");
            // 对称入消息中心（ADR 0060 决策 1）；popup=false —— 撤单被拒不在
            // 「资金不足」白名单里（ADR 0080 决策 3）。
            notify_order_rejected(std::format("撤单被拒：{} 错误码 {}：{}",
                                              f.order_action ? f.order_action->OrderRef : "",
                                              f.rsp_info->ErrorID, error_msg),
                                  /*popup=*/false);
        }
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_err_rtn_order_action failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// === 出入金（契约 td-account-ops「出入金」/ #932） ===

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

}  // namespace

std::string AccountSession::request_transfer(const platform::DzTransferReq& req) {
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
        return std::format("发送出入金请求失败（ret={}）", ret);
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

std::string AccountSession::request_bank_balance(const platform::DzBankBalanceReq& req) {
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
        return std::format("发送银行余额查询请求失败（ret={}）", ret);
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

bool AccountSession::transfer_result_is_duplicate(int32_t dedup_request_id,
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

int AccountSession::resolve_transfer_pending(const TransferBusinessKey& keys,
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

void AccountSession::erase_transfer_pending(int ctp_request_id) {
    if (ctp_request_id > 0) {
        transfer_pending_.erase(ctp_request_id);
    }
}

void AccountSession::emit_transfer_failure(int32_t platform_request_id,
                                           std::string_view trade_code,
                                           double trade_amount,
                                           int error_id,
                                           const std::string& error_msg) {
    platform::DzTransferRsp rec;
    rec.account_id = account_id_;
    rec.request_id = platform_request_id;
    rec.trade_code = std::string(trade_code);
    rec.error_id = error_id;
    rec.error_msg = error_msg;
    rec.trade_amount = trade_amount;
    rec.transfer_status.clear();
    // RSP 无 CTP TradeTime：契约 time=-1 表示缺失/非法（0 会被误读为午夜）。
    rec.time = -1;
    if (!platform::write_ext_json(event_writer_, DZ_FRAME_TD_TRANSFER_RSP, rec)) {
        SPDLOG_ERROR("td transfer rsp write failed | account={} trade_code={} request_id={}",
                     account_id_, trade_code, platform_request_id);
    }
    mark_fund_refresh_dirty();
    // #933：本端出入金失败结果被接受 -> 合并置脏转账流水查询（下一笔事件触发重查）。
    mark_transfer_serials_dirty();
    if (notify_) {
        try {
            const std::string reason = result_failure_reason(error_msg, error_id);
            notify_(DZ_NOTIFY_ERROR,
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

void AccountSession::handle_transfer_rsp(std::string_view expected_trade_code,
                                         int ctp_request_id,
                                         const std::optional<CThostFtdcRspInfoField>& rsp_info) {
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
        mark_transfer_serials_dirty();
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

void AccountSession::handle_transfer_err_rtn(
    std::string_view expected_trade_code,
    const std::optional<CThostFtdcReqTransferField>& req_transfer,
    const std::optional<CThostFtdcRspInfoField>& rsp_info) {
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

void AccountSession::handle_transfer_rtn(const CThostFtdcRspTransferField& rt) {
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
    const int32_t time = parse_ctp_time(rt.TradeTime);
    // 去重键的 request_id 分量用解析出的平台编号（未关联/歧义时为 0），不得用 CTP 原始回显。
    if (transfer_result_is_duplicate(platform_request_id, trade_code, trade_amount, error_id,
                                     transfer_status, time)) {
        SPDLOG_INFO(
            "td transfer rtn duplicated | account={} trade_code={} request_id={} error_id={}",
            account_id_, trade_code, platform_request_id, error_id);
        return;
    }
    erase_transfer_pending(matched_ctp_id);

    platform::DzTransferRsp rec;
    rec.account_id = account_id_;
    rec.request_id = platform_request_id;
    rec.trade_code = trade_code;
    rec.error_id = error_id;
    rec.error_msg = error_msg;
    rec.trade_amount = trade_amount;
    rec.transfer_status = transfer_status;
    rec.time = time;
    if (!platform::write_ext_json(event_writer_, DZ_FRAME_TD_TRANSFER_RTN, rec)) {
        SPDLOG_ERROR("td transfer rtn write failed | account={} trade_code={} request_id={}",
                     account_id_, trade_code, platform_request_id);
    }
    // ADR 0055 决策 2：出入金实时通知（银行权威）置脏资金刷新。
    mark_fund_refresh_dirty();
    // #933：银行权威出入金结果被接受 -> 合并置脏转账流水查询。
    mark_transfer_serials_dirty();

    if (notify_) {
        try {
            if (error_id != 0) {
                const std::string reason = result_failure_reason(error_msg, error_id);
                notify_(DZ_NOTIFY_ERROR,
                        transfer_failed_message(display_name(), trade_code, trade_amount, reason),
                        /*popup=*/false);
            } else if (transfer_status == "1") {
                notify_(DZ_NOTIFY_WARN,
                        transfer_reversed_message(display_name(), trade_code, trade_amount),
                        /*popup=*/false);
            } else {
                notify_(DZ_NOTIFY_INFO,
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

// === on_rsp_transfer: 出入金响应（银行→期货） ===
void AccountSession::on_rsp_transfer(const OnRspFromBankToFutureByFutureField& f) {
    try {
        handle_transfer_rsp("202001", f.request_id, f.rsp_info);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_transfer failed | account={} error=\"{}\"", account_id_, e.what());
    }
}

// === on_rtn_transfer: 出入金实时通知（银行→期货，银行权威结果） ===
void AccountSession::on_rtn_transfer(const OnRtnFromBankToFutureByFutureField& f) {
    try {
        handle_transfer_rtn(f.rsp_transfer);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rtn_transfer failed | account={} error=\"{}\"", account_id_, e.what());
    }
}

// === on_rsp_future_to_bank: 出金响应（期货→银行） ===
void AccountSession::on_rsp_future_to_bank(const OnRspFromFutureToBankByFutureField& f) {
    try {
        handle_transfer_rsp("202002", f.request_id, f.rsp_info);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_future_to_bank failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// === on_rtn_future_to_bank: 出金实时通知（期货→银行，银行权威结果） ===
void AccountSession::on_rtn_future_to_bank(const OnRtnFromFutureToBankByFutureField& f) {
    try {
        handle_transfer_rtn(f.rsp_transfer);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rtn_future_to_bank failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// === on_err_rtn_bank_to_future: 入金错误回报 ===
void AccountSession::on_err_rtn_bank_to_future(const OnErrRtnBankToFutureByFutureField& f) {
    try {
        handle_transfer_err_rtn("202001", f.req_transfer, f.rsp_info);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_err_rtn_bank_to_future failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// === on_err_rtn_future_to_bank: 出金错误回报 ===
void AccountSession::on_err_rtn_future_to_bank(const OnErrRtnFutureToBankByFutureField& f) {
    try {
        handle_transfer_err_rtn("202002", f.req_transfer, f.rsp_info);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_err_rtn_future_to_bank failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// === 银行发起 / 冲正回调（外部资金变化事件源 / #936） ===
// 这 10 个回调无本地请求：只做「去重 → 置脏资金刷新 + 转账流水重查 → 一条 NOTIFY_UI
// (popup=false) → 日志」。不写任何帧、不写转账流水表、不碰任何 pending、不改状态机。

namespace {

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

bool AccountSession::bank_event_is_duplicate(const std::string& key) {
    return !bank_event_settled_.insert(key);
}

void AccountSession::notify_bank_event(DzNotifyLevel level,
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

void AccountSession::on_bank_transfer_rtn(std::string_view event_name,
                                          std::string_view direction_trade_code,
                                          const CThostFtdcRspTransferField& rt) {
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
    mark_fund_refresh_dirty();
    mark_transfer_serials_dirty();
    if (error_id != 0) {
        const std::string reason = result_failure_reason(error_msg, error_id);
        notify_bank_event(DZ_NOTIFY_ERROR,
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
        notify_bank_event(DZ_NOTIFY_WARN,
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
        DZ_NOTIFY_INFO,
        bank_transfer_initiated_message(display_name(), direction_trade_code, trade_amount),
        event_name);
    SPDLOG_INFO(
        "td bank transfer rtn | account={} event={} trade_code={} amount={} error_id={} "
        "transfer_status={}",
        account_id_, event_name, trade_code, trade_amount, error_id, transfer_status);
}

void AccountSession::on_bank_repeal_rtn(std::string_view event_name,
                                        std::string_view direction_trade_code,
                                        const CThostFtdcRspRepealField& rp) {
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
    mark_fund_refresh_dirty();
    mark_transfer_serials_dirty();
    if (error_id != 0) {
        const std::string reason = result_failure_reason(error_msg, error_id);
        notify_bank_event(DZ_NOTIFY_ERROR,
                          transfer_repeal_failed_message(display_name(), direction_trade_code,
                                                         trade_amount, reason),
                          event_name);
        SPDLOG_WARN(
            "td bank repeal rtn | account={} event={} trade_code={} amount={} error_id={} "
            "error=\"{}\"",
            account_id_, event_name, trade_code, trade_amount, error_id, error_msg);
        return;
    }
    notify_bank_event(DZ_NOTIFY_WARN,
                      transfer_reversed_message(display_name(), direction_trade_code, trade_amount),
                      event_name);
    SPDLOG_INFO("td bank repeal rtn | account={} event={} trade_code={} amount={} error_id={}",
                account_id_, event_name, trade_code, trade_amount, error_id);
}

void AccountSession::on_bank_manual_repeal_err(
    std::string_view event_name,
    std::string_view direction_trade_code,
    const std::optional<CThostFtdcReqRepealField>& req_repeal,
    const std::optional<CThostFtdcRspInfoField>& rsp_info) {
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
    mark_fund_refresh_dirty();
    mark_transfer_serials_dirty();
    const std::string reason = result_failure_reason(error_msg, error_id);
    notify_bank_event(
        DZ_NOTIFY_ERROR,
        transfer_manual_repeal_failed_message(display_name(), direction_trade_code, amount, reason),
        event_name);
    SPDLOG_WARN(
        "td bank manual repeal err | account={} event={} trade_code={} error_id={} error=\"{}\"",
        account_id_, event_name, trade_code, error_id, error_msg);
}

void AccountSession::on_rtn_bank_to_future_by_bank(const OnRtnFromBankToFutureByBankField& f) {
    try {
        on_bank_transfer_rtn("OnRtnFromBankToFutureByBank", "202001", f.rsp_transfer);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rtn_bank_to_future_by_bank failed | account={} error=\"{}\"",
                     account_id_, e.what());
    } catch (...) {
        SPDLOG_ERROR("td on_rtn_bank_to_future_by_bank failed | account={} error=unknown_exception",
                     account_id_);
    }
}

void AccountSession::on_rtn_future_to_bank_by_bank(const OnRtnFromFutureToBankByBankField& f) {
    try {
        on_bank_transfer_rtn("OnRtnFromFutureToBankByBank", "202002", f.rsp_transfer);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rtn_future_to_bank_by_bank failed | account={} error=\"{}\"",
                     account_id_, e.what());
    } catch (...) {
        SPDLOG_ERROR("td on_rtn_future_to_bank_by_bank failed | account={} error=unknown_exception",
                     account_id_);
    }
}

void AccountSession::on_rtn_repeal_bank_to_future_by_bank(
    const OnRtnRepealFromBankToFutureByBankField& f) {
    try {
        on_bank_repeal_rtn("OnRtnRepealFromBankToFutureByBank", "202001", f.rsp_repeal);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rtn_repeal_bank_to_future_by_bank failed | account={} error=\"{}\"",
                     account_id_, e.what());
    } catch (...) {
        SPDLOG_ERROR(
            "td on_rtn_repeal_bank_to_future_by_bank failed | account={} error=unknown_exception",
            account_id_);
    }
}

void AccountSession::on_rtn_repeal_future_to_bank_by_bank(
    const OnRtnRepealFromFutureToBankByBankField& f) {
    try {
        on_bank_repeal_rtn("OnRtnRepealFromFutureToBankByBank", "202002", f.rsp_repeal);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rtn_repeal_future_to_bank_by_bank failed | account={} error=\"{}\"",
                     account_id_, e.what());
    } catch (...) {
        SPDLOG_ERROR(
            "td on_rtn_repeal_future_to_bank_by_bank failed | account={} error=unknown_exception",
            account_id_);
    }
}

void AccountSession::on_rtn_repeal_bank_to_future_by_future(
    const OnRtnRepealFromBankToFutureByFutureField& f) {
    try {
        on_bank_repeal_rtn("OnRtnRepealFromBankToFutureByFuture", "202001", f.rsp_repeal);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rtn_repeal_bank_to_future_by_future failed | account={} error=\"{}\"",
                     account_id_, e.what());
    } catch (...) {
        SPDLOG_ERROR(
            "td on_rtn_repeal_bank_to_future_by_future failed | account={} "
            "error=unknown_exception",
            account_id_);
    }
}

void AccountSession::on_rtn_repeal_future_to_bank_by_future(
    const OnRtnRepealFromFutureToBankByFutureField& f) {
    try {
        on_bank_repeal_rtn("OnRtnRepealFromFutureToBankByFuture", "202002", f.rsp_repeal);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rtn_repeal_future_to_bank_by_future failed | account={} error=\"{}\"",
                     account_id_, e.what());
    } catch (...) {
        SPDLOG_ERROR(
            "td on_rtn_repeal_future_to_bank_by_future failed | account={} "
            "error=unknown_exception",
            account_id_);
    }
}

void AccountSession::on_rtn_repeal_bank_to_future_by_future_manual(
    const OnRtnRepealFromBankToFutureByFutureManualField& f) {
    try {
        on_bank_repeal_rtn("OnRtnRepealFromBankToFutureByFutureManual", "202001", f.rsp_repeal);
    } catch (const std::exception& e) {
        SPDLOG_ERROR(
            "td on_rtn_repeal_bank_to_future_by_future_manual failed | account={} error=\"{}\"",
            account_id_, e.what());
    } catch (...) {
        SPDLOG_ERROR(
            "td on_rtn_repeal_bank_to_future_by_future_manual failed | account={} "
            "error=unknown_exception",
            account_id_);
    }
}

void AccountSession::on_rtn_repeal_future_to_bank_by_future_manual(
    const OnRtnRepealFromFutureToBankByFutureManualField& f) {
    try {
        on_bank_repeal_rtn("OnRtnRepealFromFutureToBankByFutureManual", "202002", f.rsp_repeal);
    } catch (const std::exception& e) {
        SPDLOG_ERROR(
            "td on_rtn_repeal_future_to_bank_by_future_manual failed | account={} error=\"{}\"",
            account_id_, e.what());
    } catch (...) {
        SPDLOG_ERROR(
            "td on_rtn_repeal_future_to_bank_by_future_manual failed | account={} "
            "error=unknown_exception",
            account_id_);
    }
}

void AccountSession::on_err_rtn_repeal_bank_to_future_by_future_manual(
    const OnErrRtnRepealBankToFutureByFutureManualField& f) {
    try {
        on_bank_manual_repeal_err("OnErrRtnRepealBankToFutureByFutureManual", "202001",
                                  f.req_repeal, f.rsp_info);
    } catch (const std::exception& e) {
        SPDLOG_ERROR(
            "td on_err_rtn_repeal_bank_to_future_by_future_manual failed | account={} "
            "error=\"{}\"",
            account_id_, e.what());
    } catch (...) {
        SPDLOG_ERROR(
            "td on_err_rtn_repeal_bank_to_future_by_future_manual failed | account={} "
            "error=unknown_exception",
            account_id_);
    }
}

void AccountSession::on_err_rtn_repeal_future_to_bank_by_future_manual(
    const OnErrRtnRepealFutureToBankByFutureManualField& f) {
    try {
        on_bank_manual_repeal_err("OnErrRtnRepealFutureToBankByFutureManual", "202002",
                                  f.req_repeal, f.rsp_info);
    } catch (const std::exception& e) {
        SPDLOG_ERROR(
            "td on_err_rtn_repeal_future_to_bank_by_future_manual failed | account={} "
            "error=\"{}\"",
            account_id_, e.what());
    } catch (...) {
        SPDLOG_ERROR(
            "td on_err_rtn_repeal_future_to_bank_by_future_manual failed | account={} "
            "error=unknown_exception",
            account_id_);
    }
}

// === 银行余额查询（契约 td-account-ops「银行余额查询」/ #934） ===

void AccountSession::cancel_bank_balance_timer() {
    if (bank_balance_timer_id_ != 0) {
        timer_queue_.cancel(bank_balance_timer_id_);
        bank_balance_timer_id_ = 0;
    }
}

void AccountSession::on_bank_balance_timeout(int ctp_request_id) {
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

void AccountSession::expire_bank_balance_timeout_for_test() {
    if (bank_balance_pending_.empty()) {
        return;
    }
    on_bank_balance_timeout(bank_balance_pending_.begin()->first);
}

bool AccountSession::bank_balance_result_is_duplicate(int32_t dedup_request_id,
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

int AccountSession::resolve_bank_balance_pending(const BankBalanceBusinessKey& keys,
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

void AccountSession::emit_bank_balance_rsp(int32_t platform_request_id,
                                           std::string_view bank_id,
                                           std::string_view bank_account,
                                           std::string_view currency_id,
                                           int error_id,
                                           const std::string& error_msg,
                                           std::optional<double> bank_use_amount,
                                           std::optional<double> bank_fetch_amount,
                                           int32_t time) {
    platform::DzBankBalanceRsp rec;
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
    if (!platform::write_ext_json(event_writer_, DZ_FRAME_TD_BANK_BALANCE_RSP, rec)) {
        SPDLOG_ERROR("td bank balance rsp write failed | account={} request_id={} error_id={}",
                     account_id_, platform_request_id, error_id);
    }
    SPDLOG_INFO("td bank balance rsp written | account={} request_id={} error_id={} time={}",
                account_id_, platform_request_id, error_id, time);
}

void AccountSession::handle_rsp_bank_balance(
    int ctp_request_id,
    const std::optional<CThostFtdcReqQueryAccountField>& req,
    const std::optional<CThostFtdcRspInfoField>& rsp_info) {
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

void AccountSession::handle_rtn_bank_balance(const CThostFtdcNotifyQueryAccountField& notify) {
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
    const int32_t time = parse_ctp_time(notify.TradeTime);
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

void AccountSession::handle_err_rtn_bank_balance(
    const std::optional<CThostFtdcReqQueryAccountField>& req,
    const std::optional<CThostFtdcRspInfoField>& rsp_info) {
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

void AccountSession::on_rsp_bank_balance(const OnRspQueryBankAccountMoneyByFutureField& f) {
    try {
        handle_rsp_bank_balance(f.request_id, f.req_query_account, f.rsp_info);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_bank_balance failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

void AccountSession::on_rtn_bank_balance(const OnRtnQueryBankBalanceByFutureField& f) {
    try {
        if (!f.notify_query_account.has_value()) {
            SPDLOG_WARN("td bank balance rtn ignored | reason=null_notify account={}", account_id_);
            return;
        }
        handle_rtn_bank_balance(*f.notify_query_account);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rtn_bank_balance failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

void AccountSession::on_err_rtn_bank_balance(const OnErrRtnQueryBankBalanceByFutureField& f) {
    try {
        handle_err_rtn_bank_balance(f.req_query_account, f.rsp_info);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_err_rtn_bank_balance failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// === 修改密码（契约 td-account-ops「修改密码」/ #931） ===

std::string AccountSession::request_password_update(const platform::DzPasswordUpdateReq& req) {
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
        return std::format("发送改密请求失败（ret={}）", ret);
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

void AccountSession::handle_password_update_result(const PendingPasswordUpdate& pending,
                                                   int error_id,
                                                   const std::string& error_msg) {
    // 柜台 ErrorMsg 可能回显旧/新密码（契约安全约束禁止通知正文/RSP 回显密码）：失败时先对
    // 本次在途项的两份密码做脱敏，再写入 RSP error_msg 与通知正文（成功路径 error_msg 恒空）。
    const std::string safe_error_msg =
        error_id == 0
            ? std::string()
            : redact_password_update_secrets(error_msg, pending.old_password, pending.new_password);
    platform::DzPasswordUpdateRsp rec;
    rec.account_id = account_id_;
    rec.password_type = pending.password_type;
    rec.error_id = error_id;
    rec.error_msg = safe_error_msg;
    rec.time = 0;  // CTP 无时间字段，恒 0（契约 td-account-ops）
    rec.request_id = pending.platform_request_id;
    if (!platform::write_ext_json(event_writer_, DZ_FRAME_TD_PASSWORD_UPDATE_RSP, rec)) {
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
                    DZ_NOTIFY_ERROR,
                    password_update_failed_message(display_name(), pending.password_type, reason),
                    /*popup=*/false);
            } else if (pending.password_type == "U") {
                notify_(DZ_NOTIFY_INFO, user_password_update_success_message(display_name()),
                        /*popup=*/false);
            } else {
                notify_(DZ_NOTIFY_INFO, trading_password_update_success_message(display_name()),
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

void AccountSession::handle_password_update_rsp(
    std::string_view expected_password_type,
    int ctp_request_id,
    const std::optional<CThostFtdcRspInfoField>& rsp_info) {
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

// === on_rsp_user_password_update: 修改登录密码响应 ===
void AccountSession::on_rsp_user_password_update(const OnRspUserPasswordUpdateField& f) {
    try {
        handle_password_update_rsp("U", f.request_id, f.rsp_info);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_user_password_update failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// === on_rsp_trading_account_password_update: 修改资金密码响应 ===
void AccountSession::on_rsp_trading_account_password_update(
    const OnRspTradingAccountPasswordUpdateField& f) {
    try {
        handle_password_update_rsp("A", f.request_id, f.rsp_info);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_trading_account_password_update failed | account={} error=\"{}\"",
                     account_id_, e.what());
    }
}

// === on_rsp_error: 通用错误响应 (ADR 0055 / #457) ===
// CTP 对查询流控拒绝等场景经 OnRspError 返回（可能没有对应的 OnRspQry* 应答）。
// 按在途请求的 nRequestID 路由：先在途表（银行余额 / 出入金 / 改密）→ 查询代际守卫 →
// route_query_error 分派；结束该查询并走既有失败语义，避免悬挂到超时。

bool AccountSession::handle_bank_balance_rsp_error(
    int ctp_request_id, const std::optional<CThostFtdcRspInfoField>& rsp_info) {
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

bool AccountSession::handle_transfer_rsp_error(
    int ctp_request_id, const std::optional<CThostFtdcRspInfoField>& rsp_info) {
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

bool AccountSession::handle_password_update_rsp_error(
    int ctp_request_id, const std::optional<CThostFtdcRspInfoField>& rsp_info) {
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

void AccountSession::handle_query_error_instrument(int ctp_request_id,
                                                   int error_id,
                                                   const std::string& error_msg) {
    if (state_machine_.state() != TdState::LoadingInstruments ||
        instrument_query_request_id_ == 0) {
        SPDLOG_WARN(
            "td stale instrument query error ignored | account={} request_id={} "
            "state={}",
            account_id_, ctp_request_id, static_cast<int>(state_machine_.state()));
        return;
    }
    SPDLOG_ERROR("td qry instrument error response | account={} error_id={} error=\"{}\"",
                 account_id_, error_id, error_msg);
    note_query_done();
    instrument_query_request_id_ = 0;
    // #488: on_instruments_load_failed 的通知从 notify_instruments_load_failed
    // 统一上浮; 原因用柜台原文 (中文弹窗)。 #496: instruments_rejected 的第二种来源 =
    // OnRspError 错误响应 (契约 td-status §2.5)。
    notify_instruments_load_failed(TdFailureCode::InstrumentsRejected,
                                   std::format("柜台返回错误，错误码 {}：{}", error_id, error_msg),
                                   error_id);
}

void AccountSession::handle_query_error_position(int ctp_request_id,
                                                 int error_id,
                                                 const std::string& error_msg) {
    if (!position_query_in_flight_ || finalizer_.phase() != Phase::kQueryPosition) {
        SPDLOG_WARN("td stale position query error ignored | account={} request_id={}", account_id_,
                    ctp_request_id);
        return;
    }
    SPDLOG_ERROR("td qry position error response | account={} error_id={} error=\"{}\"",
                 account_id_, error_id, error_msg);
    on_position_query_attempt_failed(
        TdFailureCode::PositionRejected,
        error_id >= 0 ? std::format("柜台返回错误，错误码 {}：{}", error_id, error_msg)
                      : std::string("柜台未返回错误信息"),
        std::format("OnRspError error_id={}", error_id), error_id);
}

void AccountSession::handle_query_error_trading_account(int ctp_request_id,
                                                        int error_id,
                                                        const std::string& error_msg) {
    if (runtime_account_request_id_ != 0 && ctp_request_id == runtime_account_request_id_) {
        SPDLOG_WARN(
            "td runtime fund query error response | account={} error_id={} "
            "error=\"{}\"",
            account_id_, error_id, error_msg);
        cancel_runtime_query_timeout();
        runtime_account_request_id_ = 0;
        query_lane_.note_failure(query_now(), QueryKind::TradingAccount);
        handle_runtime_query_failure(QueryKind::TradingAccount);
        return;
    }
    if (finalizer_.phase() != Phase::kQueryAccount || account_query_request_id_ == 0) {
        SPDLOG_WARN("td stale account query error ignored | account={} request_id={}", account_id_,
                    ctp_request_id);
        return;
    }
    SPDLOG_ERROR("td qry account error response | account={} error_id={} error=\"{}\"", account_id_,
                 error_id, error_msg);
    note_query_done();
    cancel_account_query_watchdog();
    account_query_request_id_ = 0;
    finalizer_.on_account_failed();
    finalize_login();
}

void AccountSession::handle_query_error_transfer_serial(int ctp_request_id,
                                                        int error_id,
                                                        const std::string& error_msg) {
    // #933: 运行期转账流水查询被 OnRspError 拒绝。仅在 Ready 且回显号匹配在途号
    // 时收口（否则视为迟到错误忽略），进入通道退避/耗尽，不改变账户状态。
    if (state_machine_.state() != TdState::Ready || runtime_transfer_serial_request_id_ == 0 ||
        ctp_request_id != runtime_transfer_serial_request_id_) {
        SPDLOG_WARN(
            "td stale transfer serial query error ignored | account={} request_id={} "
            "state={}",
            account_id_, ctp_request_id, static_cast<int>(state_machine_.state()));
        return;
    }
    SPDLOG_WARN(
        "td runtime transfer serial query error response | account={} error_id={} "
        "error=\"{}\"",
        account_id_, error_id, error_msg);
    cancel_runtime_transfer_serial_query_timeout();
    runtime_transfer_serial_request_id_ = 0;
    query_lane_.note_failure(query_now(), QueryKind::TransferSerial);
    handle_runtime_query_failure(QueryKind::TransferSerial);
}

void AccountSession::handle_query_error_settlement(int ctp_request_id,
                                                   int error_id,
                                                   const std::string& error_msg) {
    // #739: 结算单查询被 OnRspError 拒绝（如「查询未就绪」）。该段非致命 ——
    // WARN + 通知后照常收尾；迟到错误（已收口 / 已断连）按 request_id + phase 忽略。
    if (settlement_query_request_id_ == 0 || finalizer_.phase() != Phase::kQuerySettlement) {
        SPDLOG_WARN("td stale settlement query error ignored | account={} request_id={}",
                    account_id_, ctp_request_id);
        return;
    }
    SPDLOG_WARN("td qry settlement info error response | account={} error_id={} error=\"{}\"",
                account_id_, error_id, error_msg);
    on_settlement_query_failed("counter_error_response");
}

void AccountSession::handle_query_error_settlement_confirm(int ctp_request_id,
                                                           int error_id,
                                                           const std::string& error_msg) {
    // #790: 柜台经错误响应拒绝结算确认（如「未到结算确认时间」「流控」）。
    // 此前本请求号不在路由表里 → 错误被整条丢弃, 只能等 60 秒看门狗报「超时」,
    // 柜台给的真实错误码与原因全部丢失。现在按在途号归位, 走结算失败出口并保留错误码。
    if (settlement_confirm_request_id_ == 0 || state_machine_.state() != TdState::Confirming) {
        SPDLOG_WARN(
            "td stale settlement confirm error ignored | account={} request_id={} "
            "state={}",
            account_id_, ctp_request_id, magic_enum::enum_name(state_machine_.state()));
        return;
    }
    SPDLOG_ERROR("td settlement confirm error response | account={} error_id={} error=\"{}\"",
                 account_id_, error_id, error_msg);
    notify_settlement_confirm_failed(
        TdFailureCode::SettlementRejected,
        std::format("柜台返回错误，错误码 {}：{}", error_id, error_msg), error_id);
}

void AccountSession::handle_query_error_unmatched(int ctp_request_id,
                                                  int error_id,
                                                  const std::string& error_msg) {
    // 非查询类请求的错误（下单/出入金等）沿用「仅日志」语义；Session 级 WARN 留证。
    SPDLOG_WARN("td rsp error unmatched | account={} error_id={} request_id={} error=\"{}\"",
                account_id_, error_id, ctp_request_id, error_msg);
}

void AccountSession::handle_query_rsp_error(int ctp_request_id,
                                            const std::optional<CThostFtdcRspInfoField>& rsp_info) {
    if (query_gen_ != generation_) {
        return;  // 旧会话/旧代际的迟到错误
    }
    const int error_id = rsp_info ? rsp_info->ErrorID : -1;
    const std::string error_msg =
        rsp_info ? dztrader::to_utf8_from_gbk(rsp_info->ErrorMsg) : std::string("rsp_info is null");
    switch (route_query_error(
        ctp_request_id, instrument_query_request_id_, position_query_request_id_,
        account_query_request_id_, runtime_account_request_id_, settlement_query_request_id_,
        settlement_confirm_request_id_, runtime_transfer_serial_request_id_)) {
        case QueryErrorTarget::Instrument:
            handle_query_error_instrument(ctp_request_id, error_id, error_msg);
            return;
        case QueryErrorTarget::Position:
            handle_query_error_position(ctp_request_id, error_id, error_msg);
            return;
        case QueryErrorTarget::TradingAccount:
            handle_query_error_trading_account(ctp_request_id, error_id, error_msg);
            return;
        case QueryErrorTarget::TransferSerial:
            handle_query_error_transfer_serial(ctp_request_id, error_id, error_msg);
            return;
        case QueryErrorTarget::Settlement:
            handle_query_error_settlement(ctp_request_id, error_id, error_msg);
            return;
        case QueryErrorTarget::SettlementConfirm:
            handle_query_error_settlement_confirm(ctp_request_id, error_id, error_msg);
            return;
        case QueryErrorTarget::None:
            handle_query_error_unmatched(ctp_request_id, error_id, error_msg);
            return;
    }
}

void AccountSession::on_rsp_error(const OnRspErrorTdField& f) {
    try {
        // 在途请求优先于查询代际守卫（#931/#932/#934：改密可在无查询在途的 Ready 态发起）。
        if (handle_bank_balance_rsp_error(f.request_id, f.rsp_info)) {
            return;
        }
        if (handle_transfer_rsp_error(f.request_id, f.rsp_info)) {
            return;
        }
        if (handle_password_update_rsp_error(f.request_id, f.rsp_info)) {
            return;
        }
        handle_query_rsp_error(f.request_id, f.rsp_info);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_error failed | account={} error=\"{}\"", account_id_, e.what());
    } catch (...) {
        SPDLOG_ERROR("td on_rsp_error failed | account={} error=unknown_exception", account_id_);
    }
}

}  // namespace dztrader::ctp
