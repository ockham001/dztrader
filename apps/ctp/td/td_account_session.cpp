#include "td/td_account_session.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <optional>
#include <string_view>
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
#include "td/td_query_lane.h"

namespace dztrader::ctp {

namespace {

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
      timer_queue_(timer_queue),
      notify_(std::move(notify)),
      // 重放过滤器基准在登录日装载时建立 (ADR 0045 决策 5); 登录前保持空基准.
      report_filter_(std::make_unique<ReportFilter>(account_id_)),
      seq_allocator_(seq_allocator),
      fund_ops_(FundOperations::Dependencies{account_id_, account_display_name_, broker_id_,
                                             password_, trading_day_, session_session_id_,
                                             request_id_, generation_, alive_token_, api_,
                                             event_writer_, timer_queue_, state_machine_, notify_}),
      persist_(
          PersistCoordinator::Dependencies{account_id_, trading_day_, persist_writers, notify_}),
      query_channel_(QueryChannel::Dependencies{account_id_, broker_id_, api_, timer_queue_,
                                                request_id_, generation_, alive_token_,
                                                state_machine_, notify_}),
      position_book_(PositionBook::Dependencies{
          account_id_, trading_day_, instrument_exchange_map_, *report_filter_, event_writer_,
          timer_queue_, seq_counter_, generation_, alive_token_, api_, state_machine_, finalizer_,
          notify_, persist_, query_channel_, unknown_enum_counts_, unknown_enum_last_report_s_,
          kUnknownEnumReportIntervalS}),
      login_flow_(LoginFlow::Dependencies{account_id_,
                                          account_display_name_,
                                          broker_id_,
                                          password_,
                                          trading_day_,
                                          order_ref_,
                                          session_front_id_,
                                          session_session_id_,
                                          request_id_,
                                          generation_,
                                          alive_token_,
                                          api_,
                                          event_queue,
                                          std::move(api_factory),
                                          timer_queue_,
                                          state_machine_,
                                          finalizer_,
                                          std::move(account_state_cb),
                                          notify_,
                                          instrument_exchange_map_,
                                          rules_snapshot_,
                                          fund_ops_,
                                          persist_,
                                          query_channel_,
                                          position_book_,
                                          [this]() {
                                              replay_buffered_reports();
                                              flush_pending_order_reports();
                                          }}) {}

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

void AccountSession::set_query_min_interval(std::chrono::milliseconds interval) {
    query_channel_.set_min_interval(interval);
}

// === 运行期资金刷新（ADR 0055 / #458） ===
void AccountSession::set_query_clock(QueryClockFn clock) {
    query_channel_.set_query_clock(std::move(clock));
}

void AccountSession::request_settlement_confirm_for_test() {
    login_flow_.request_settlement_confirm_for_test();
}

void AccountSession::advance_login_chain_for_test(
    TdState target) {  // 测试夹具专用：从 Idle 逐条重放生产登录链的状态迁移，停在 target。
    login_flow_.advance_login_chain_for_test(target);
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
    login_flow_.advance_login_chain_for_test(TdState::Ready);
    position_book_.set_ready_for_test(position_ok);
}

bool AccountSession::request_fund_refresh() { return query_channel_.mark_fund_refresh_dirty(); }

void AccountSession::pump_query_lane() { query_channel_.pump_query_lane(); }

void AccountSession::expire_runtime_query_timeout_for_test() {
    query_channel_.expire_runtime_query_timeout_for_test();
}

void AccountSession::expire_transfer_serial_query_timeout_for_test() {
    query_channel_.expire_transfer_serial_query_timeout_for_test();
}

void AccountSession::expire_settlement_confirm_timeout_for_test() {
    // 生产路径由 TimerQueue 在看门狗时长到期后回调；测试注入同一收口逻辑（状态归 LoginFlow）。
    login_flow_.expire_settlement_confirm_timeout_for_test();
}

void AccountSession::set_settlement_confirm_timeout_for_test(std::chrono::seconds timeout) {
    login_flow_.set_settlement_confirm_timeout_for_test(timeout);
}

void AccountSession::request_instrument_query_for_test() {
    login_flow_.request_instrument_query_for_test();
}

const InstrumentBrief* AccountSession::instrument_brief_for_test(
    const std::string& instrument_id) const noexcept {
    const auto it = instrument_exchange_map_.find(instrument_id);
    return it != instrument_exchange_map_.end() ? &it->second : nullptr;
}

std::pair<size_t, size_t> AccountSession::instrument_table_bucket_counts_for_test() const noexcept {
    return {instrument_exchange_map_.bucket_count(), position_book_.holding_bucket_count()};
}

void AccountSession::set_instruments_load_timeout_for_test(std::chrono::seconds timeout) {
    login_flow_.set_instruments_load_timeout_for_test(timeout);
}

void AccountSession::set_trading_account_query_timeout_for_test(std::chrono::seconds timeout) {
    login_flow_.set_trading_account_query_timeout_for_test(timeout);
}

bool AccountSession::load_trading_day_baseline() {
    // 契约 td-data-sync §3 / ADR 0045 决策 5: 每次登录成功 (含盘中重连) 后、
    // 处理首条重放回报前, 从交易库装载**当前交易日**的订单最新态与成交去重键.
    // 历史只在库中 (不做增量水位装载, 删除全史预扫).
    // 只读连接读取（含失败日志与异常边界）由 PersistCoordinator::read_day_load 提供；
    // 本函数只应用业务基准（重放过滤 / 订单映射 / 成交均价 / seq），不把领域语义塞进
    // 持久化组件.
    const std::optional<PersistCoordinator::DayLoadRead> read = persist_.read_day_load();
    if (!read.has_value()) {
        return false;
    }
    // seq 基准 = max(DB 四表 MAX(seq), 无会话拒单已分配值, 当前内存 seq_counter_):
    // 三者都只增不减 —— 前两者防新 seq 与 DB 旧行 / 无会话拒单期间已发出的 seq 冲突;
    // 保留当前内存值防盘中重连复用同一会话时, 异步 Writer 尚未落库导致重载把 seq 拉回.
    const uint64_t allocator_seq =
        (seq_allocator_ != nullptr) ? seq_allocator_->current(account_id_) : 0;
    seq_counter_ = std::max({read->data.start_seq, allocator_seq, seq_counter_});
    // 重放过滤器基准 = 当日订单最新态 + 当日成交去重键 (历史行不装载).
    auto filter = ReportFilter::load(read->data.orders, read->data.trades);
    *report_filter_ = std::move(filter);
    // 每单成交累计基准 = 当日成交按 order_id 聚合 (契约 §3 重启后重建均价).
    order_avgs_ = read->data.order_avgs;
    // #553: 撤单定位与 order_ref 映射必须从当日委托行重建 —— 进程重启后内存映射为空,
    // 不重建则重启前的挂单撤不掉, 且 CTP 重放的旧委托会被当成外部单分到新 order_id.
    // 只在映射为空（进程重启）时重建: 盘中重连的映射被保留（设计 §9.4）且比库内行新 ——
    // 持久化是异步的, 库可能落后于刚收到的回报, 用旧行覆盖会把刚拿到的 OrderSysID 抹掉.
    // 次序在首条重放回报之前 (本函数由 on_rsp_user_login 在 Ready 前调用).
    if (order_ref_map_.size() == 0) {
        rebuild_order_mappings(order_ref_map_, read->data.orders);
    }
    SPDLOG_INFO("td login day loaded | account={} day={} orders={} trades={} seq={}", account_id_,
                read->day_text, read->data.orders.size(), read->data.trades.size(), seq_counter_);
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
    persist_.persist_order(to_write);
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
    login_flow_.open(flow_dir, front_addrs, broker_id, password, auth_code, app_id);
}

void AccountSession::disconnect(bool notify_user) { login_flow_.disconnect(notify_user); }

void AccountSession::on_front_connected() { login_flow_.on_front_connected(); }

void AccountSession::on_front_disconnected(int reason) {
    login_flow_.on_front_disconnected(reason);
}

void AccountSession::on_rsp_authenticate(const OnRspAuthenticateField& f) {
    login_flow_.on_rsp_authenticate(f);
}

void AccountSession::on_rsp_user_login(const OnRspTdUserLoginField& f) {
    // 登录响应守卫 / 拒绝 / 交易日校验 / 会话坐标同步归 LoginFlow；交易日切换与登录日基准
    // 装载是跨域编排（合规 / 成交均价 / 持仓日切、重放过滤器 / 订单映射 / seq 播种），
    // 由组合根按既有顺序显式执行（ADR 0089 决策 3），成功后由 LoginFlow 完成
    // on_login_success 与结算确认。
    if (login_flow_.on_rsp_user_login(f) != LoginFlow::UserLoginOutcome::kNeedDayBaseline) {
        return;
    }
    // 发现 3 (评审 Important): 走 set_trading_day 而非直接赋值 — 日切/重连后新交易日的
    // 持仓为绝对态, 旧镜像 (key 不含日期) 会拦截新日首报, 必须在登录时清空 (spec §4.1 跨日清空).
    set_trading_day(f.days_since_epoch);
    // 契约 td-data-sync §3 / ADR 0045 决策 5: 登录成功且交易日已更新后、处理首条
    // 重放回报前装载当日订单/成交基准. 装载失败按登录失败路径处理 (重试登录):
    // 空基准会让重放风暴整批误判转发, 宁可重试也不带错基准进入 Ready.
    if (!load_trading_day_baseline()) {
        login_flow_.on_day_load_failed();
        return;
    }
    login_flow_.finish_login(f);
}

void AccountSession::on_rsp_settlement_confirm(const OnRspSettlementInfoConfirmField& f) {
    login_flow_.on_rsp_settlement_confirm(f);
}

void AccountSession::on_rsp_qry_instrument(const OnRspQryInstrumentField& f) {
    login_flow_.on_rsp_qry_instrument(f);
}

void AccountSession::on_rsp_qry_settlement_info(const OnRspQrySettlementInfoField& f) {
    login_flow_.on_rsp_qry_settlement_info(f);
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
    // Task 6: 缓冲重放阶段 (LoginFlow::replaying()) 状态仍是 LoadingInstruments, 须放行,
    // 否则重放回报会被重新入缓冲 (无限循环).
    // 失败态 (InstrumentsLoadFailed / PositionQueryFailed) **刻意不缓冲**: 登录链已终止,
    // 缓冲永远不会被重放, 入缓冲等于丢回报; 直通处理让已发生的委托/成交照常落库与推送.
    if (login_flow_.should_buffer_reports()) {
        login_flow_.buffer_order_rpt(f);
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
        // 2) 落库后重启由它恢复冻结（`PositionBook::apply_position_query` 读的就是这份记录）。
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
        query_channel_.mark_fund_refresh_dirty();

        // 实时流观测 (ADR 0049 外部单假设): 记录最后一条**实时**回报的柜台时间, 供后续登录
        // 重放判定「某笔外部单是否只在重放里出现」. 取 UpdateTime (本次状态变化时刻),
        // 缺失时回落 InsertTime; 重放回报不更新 (否则判据基准会被重放数据污染).
        if (!login_flow_.replaying()) {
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
        if (position_book_.baseline_ready()) {
            if (position_book_.is_spread_instrument(rpt.base.instrument_id)) {
                // 套利 / 组合合约不参与持仓统计 (ADR 0049 决策 6): 组合合约的持仓行本身不入账,
                // 冻结推导也只对单腿合约有意义. 委托回报照常推帧/落库 (上面已完成).
                SPDLOG_DEBUG(
                    "td spread order not applied to position | account={} instrument={} "
                    "order_id={}",
                    account_id_, rpt.base.instrument_id, rpt.base.order_id);
            } else {
                position_book_.apply_order_update(
                    ActiveOrderUpdate{std::string(rpt.base.instrument_id),
                                      std::string(rpt.order_ref), rpt.base.direction,
                                      rpt.leg_effect(), rpt.base.status, rpt.base.volume,
                                      rpt.base.volume_traded},
                    std::string(rpt.base.exchange_id));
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
    if (login_flow_.should_buffer_reports()) {
        login_flow_.buffer_trade_rpt(f);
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
        query_channel_.mark_fund_refresh_dirty();

        // 实时流观测 (同 on_rtn_order): 成交的柜台时间 = 交易日 × 86400 + TradeTime 秒.
        // 只记实时回报, 登录重放不更新 —— 它是外部单「只在重放出现」告警的判据基准.
        if (!login_flow_.replaying() && rpt.base.date > 0 && rpt.base.time >= 0) {
            note_live_report_time(static_cast<int64_t>(rpt.base.date) * 86400 + rpt.base.time);
        }

        // 转发: 分配 seq -> 更新基准 -> 推帧 -> 落库 (与委托同取号器, 全类型共享).
        rpt.base.seq = ++seq_counter_;
        report_filter_->accept_trade(rpt);
        write_trade_rpt(rpt.base);
        persist_.persist_trade(rpt);

        // 每单成交累计 + 均价变化则刷新委托行 (契约 §3: 不依赖柜台回调顺序).
        // 放在成交自身推帧/落库之后: 成交帧先于其触发的委托刷新帧, seq 亦如此.
        order_avgs_.add_trade(rpt.base.order_id, rpt.base.price, rpt.base.volume);
        refresh_order_avg(rpt.base.order_id);

        // 盘中持仓增量 (基准就绪且非缓冲重放; 重放成交已含在查询快照中)
        // 套利 / 组合合约成交照常落库/推帧 (上面已完成), 但不参与持仓统计 (ADR 0049 决策 6):
        // 组合持仓行本身不入账, 单腿合约是普通期货合约, 由各自的成交正常增量维护.
        // 未知开平标志不参与持仓增量: 当成平仓会平掉对方真实持仓, 当开仓会凭空放大敞口
        // (apply_trade 内部也有同一道防御, 这里判定是为了留下可定位的 ERROR 证据).
        if (position_book_.is_spread_instrument(rpt.base.instrument_id)) {
            SPDLOG_DEBUG(
                "td spread trade excluded from position | account={} instrument={} trade_id={} "
                "volume={}",
                account_id_, f.trade.InstrumentID, f.trade.TradeID, f.trade.Volume);
        } else if (rpt.base.position_effect == DZ_POSITION_EFFECT_UNKNOWN) {
            SPDLOG_ERROR(
                "td rtn trade skipped for unknown position effect | account={} instrument={} "
                "trade_id={} volume={}",
                account_id_, f.trade.InstrumentID, f.trade.TradeID, f.trade.Volume);
        } else if (position_book_.baseline_ready() && !login_flow_.replaying()) {
            position_book_.apply_trade(rpt.base);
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
    PositionHolding* const holding_for_plan = position_book_.find_holding(req.instrument_id);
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
    const PositionHolding* holding = holding_for_plan;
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
        // `position_book_.baseline_ready()`（无基准就没有可冻的持仓口径）、套利/组合合约跳过
        // （组合持仓行本身不入账）、开仓/未知开平不冻（由 `apply_pre_freeze` 决定）。
        PositionHolding* const freeze_holding =
            (position_book_.baseline_ready() &&
             !position_book_.is_spread_instrument(req.instrument_id))
                ? position_book_.ensure_holding(req.instrument_id, it->second.exchange_id)
                : nullptr;
        position_book_.pre_freeze_leg(freeze_holding, order_ref_str, leg);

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
            position_book_.release_pre_freeze(freeze_holding, order_ref_str);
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
    position_book_.on_day_switch();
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

void AccountSession::request_login_for_test() { login_flow_.request_login_for_test(); }

void AccountSession::expire_login_timeout_for_test() {
    login_flow_.expire_login_timeout_for_test();
}

void AccountSession::expire_connect_timeout_for_test() {
    login_flow_.expire_connect_timeout_for_test();
}

void AccountSession::set_login_timeout_for_test(std::chrono::seconds timeout) {
    login_flow_.set_login_timeout_for_test(timeout);
}

void AccountSession::request_authenticate_for_test() {
    login_flow_.request_authenticate_for_test();
}

void AccountSession::expire_auth_timeout_for_test() { login_flow_.expire_auth_timeout_for_test(); }

void AccountSession::set_auth_timeout_for_test(std::chrono::seconds timeout) {
    login_flow_.set_auth_timeout_for_test(timeout);
}

void AccountSession::push_notification(const std::optional<TdNotification>& notif,
                                       const std::string& message,
                                       std::string_view prose) {
    push_session_notification(notif, message, prose, account_id_, notify_);
}

void AccountSession::notify_order_rejected(const std::string& message, bool popup) {
    // 拒单通知（ADR 0060 决策 1 白名单 + ADR 0080 决策 3 的 toast 白名单）：级别 WARN。
    // `popup` 由调用点按 is_insufficient_funds_reject 判据给出 —— 柜台「资金不足」类拒单
    // 需要操作员第一时间补资金（常驻 toast）；其余拒单（策略试探/套利会高频触发同类拒单）
    // 只进消息中心，常驻会把界面堆满。去重折叠由 dzweb 统一做（ADR 0060 决策 4），不限频。
    // 通知是辅助通道：失败只记日志，不得让主循环抛出（与运行期失败通知同口径）。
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

void AccountSession::set_settlement_query_timeout_for_test(std::chrono::seconds timeout) {
    login_flow_.set_settlement_query_timeout_for_test(timeout);
}

void AccountSession::request_settlement_query_for_test() {
    login_flow_.request_settlement_query_for_test();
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
        persist_.persist_order(pending.record);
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
    report_unknown_enum_sink(unknown, account_id_, unknown_enum_counts_,
                             unknown_enum_last_report_s_, notify_, kUnknownEnumReportIntervalS);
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
        persist_.persist_order(rec);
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

void AccountSession::note_live_report_time(int64_t report_epoch_s) {
    if (report_epoch_s > last_live_report_epoch_s_) {
        last_live_report_epoch_s_ = report_epoch_s;
    }
}

void AccountSession::check_replay_external_order(const OrderRecord& rpt) {
    if (!replay_external_only_alarm(login_flow_.replaying(), rpt.insert_time,
                                    last_live_report_epoch_s_)) {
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

// ============================================================================
// 内部辅助: 缓冲回报 (设计 §5.3)
// ============================================================================

void AccountSession::replay_buffered_reports() {
    if (!login_flow_.begin_report_replay()) return;
    while (login_flow_.buffered_order_count() > 0) {
        on_rtn_order(login_flow_.buffered_order_front());
        login_flow_.pop_buffered_order();
    }
    while (login_flow_.buffered_trade_count() > 0) {
        on_rtn_trade(login_flow_.buffered_trade_front());
        login_flow_.pop_buffered_trade();
    }
    login_flow_.end_report_replay();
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
    if (!position_book_.query_ok()) {
        SPDLOG_WARN(
            "td trading account skipped, position not ready | account={}"
            " reason=position_query_failed",
            account_id_);
        return;
    }
    DzTradingAccount acct = to_dz_trading_account(row, account_id_, trading_day_);
    acct.seq = ++seq_counter_;
    platform::write_struct(event_writer_, DZ_FRAME_TRADING_ACCOUNT, acct);
    persist_.persist_trading_account(acct);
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
    if (!query_channel_.query_generation_current()) {
        return;
    }
    const bool runtime =
        query_channel_.matches_runtime_request(QueryKind::TradingAccount, f.request_id);
    // 登录链：必须由本会话真实发起过（在途 id 非 0）且回显匹配；未发起时 id=0 的响应
    // 一律丢弃（登录资金查询在途号初始 / 收口后为 0，不能当成「任意 id=0 都接受」）。
    const bool login = query_channel_.matches_login_account_request(f.request_id);
    if (!runtime && !login) {
        return;  // 迟到 / 重复 / 非本链响应
    }

    if (runtime) {
        // 运行期分支必须自带异常边界：写入（帧/persist）或通知抛出时若不收口，
        // 在途 lane 会永久悬挂（超时已撤、id 已清），该账户刷新停摆到重连。
        try {
            if (state_machine_.state() != TdState::Ready) {
                // 离开 Ready（登出 / 日切）后的迟到运行期响应：复位通道，不写表不推帧。
                query_channel_.abandon_runtime_query(QueryKind::TradingAccount);
                return;
            }
            query_channel_.finish_runtime_request(QueryKind::TradingAccount);
            const bool failed = f.rsp_info && f.rsp_info->ErrorID != 0;
            if (failed) {
                SPDLOG_WARN("td runtime fund query failed | account={} error_id={} error=\"{}\"",
                            account_id_, f.rsp_info->ErrorID,
                            dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg));
                query_channel_.note_runtime_failure(QueryKind::TradingAccount);
                return;
            }
            if (f.trading_account) {
                apply_trading_account_row(*f.trading_account, TradingAccountWriteSource::kRuntime);
            }
            if (f.is_last) {
                query_channel_.note_runtime_response(QueryKind::TradingAccount);
            }
        } catch (const std::exception& e) {
            SPDLOG_ERROR("td on_rsp_qry_trading_account runtime failed | account={} error=\"{}\"",
                         account_id_, e.what());
            query_channel_.finish_runtime_request(QueryKind::TradingAccount);
            query_channel_.note_runtime_failure(QueryKind::TradingAccount);
        } catch (...) {
            SPDLOG_ERROR(
                "td on_rsp_qry_trading_account runtime failed | account={} error=\"unknown\"",
                account_id_);
            query_channel_.finish_runtime_request(QueryKind::TradingAccount);
            query_channel_.note_runtime_failure(QueryKind::TradingAccount);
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
            // 登录收尾资金查询收口（看门狗取消 / 在途收口 / 收尾推进）由 LoginFlow 完成。
            login_flow_.on_login_account_query_last();
        }
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_qry_trading_account failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// === on_rsp_qry_transfer_serial: 转账流水查询响应（运行期，#933） ===
void AccountSession::on_rsp_qry_transfer_serial(const OnRspQryTransferSerialField& f) {
    // 陈旧响应防护：旧会话迟到的转账流水响应一律丢弃。
    if (!query_channel_.query_generation_current()) {
        return;
    }
    // 仅接受本链在途 request_id；迟到 / 重复 / 非本链响应丢弃。
    if (!query_channel_.matches_runtime_request(QueryKind::TransferSerial, f.request_id)) {
        return;
    }
    // 与运行期资金分支同型：自带异常边界，异常时不悬挂在途 lane。
    try {
        if (state_machine_.state() != TdState::Ready) {
            // 离开 Ready（登出 / 日切）后的迟到响应：复位通道，不写表。
            query_channel_.abandon_runtime_query(QueryKind::TransferSerial);
            return;
        }
        if (f.rsp_info && f.rsp_info->ErrorID != 0) {
            SPDLOG_WARN(
                "td runtime transfer serial query failed | account={} error_id={} error=\"{}\"",
                account_id_, f.rsp_info->ErrorID, dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg));
            query_channel_.finish_runtime_request(QueryKind::TransferSerial);
            query_channel_.note_runtime_failure(QueryKind::TransferSerial);
            return;
        }
        if (f.transfer_serial) {
            // 分片逐行 upsert：每行一条持久化任务（坏日期/非有限金额跳过 + WARN，不失败）。
            const std::optional<TransferSerialRecord> rec =
                to_transfer_serial_record(*f.transfer_serial);
            if (rec.has_value()) {
                persist_.persist_transfer_serial(*rec);
            } else {
                SPDLOG_WARN(
                    "td transfer serial row skipped | account={} reason=invalid_date_or_amount",
                    account_id_);
            }
        }
        if (f.is_last) {
            query_channel_.finish_runtime_request(QueryKind::TransferSerial);
            query_channel_.note_runtime_response(QueryKind::TransferSerial);
        }
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_qry_transfer_serial failed | account={} error=\"{}\"", account_id_,
                     e.what());
        query_channel_.finish_runtime_request(QueryKind::TransferSerial);
        query_channel_.note_runtime_failure(QueryKind::TransferSerial);
    } catch (...) {
        SPDLOG_ERROR("td on_rsp_qry_transfer_serial failed | account={} error=\"unknown\"",
                     account_id_);
        query_channel_.finish_runtime_request(QueryKind::TransferSerial);
        query_channel_.note_runtime_failure(QueryKind::TransferSerial);
    }
}

// === on_rsp_qry_investor_position: 持仓查询响应 ===
// 登录收尾阶段一 (spec §4.2 查询链路响应侧): 逐行累加 (同 key 多行合并), is_last 收口应用 —
// 聚合模型 diff 推帧 / 全平零帧 / 活动委托重灌 / PositionRebuild 全量重灌落库.
// 失败按有限重试处理 (ADR 0049 决策 3); 成功后才发起资金查询 (CTP 流控串行).
void AccountSession::on_rsp_qry_investor_position(const OnRspQryInvestorPositionField& f) {
    login_flow_.on_rsp_qry_investor_position(f);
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
        // 用**只查不建**的查找（不是 `PositionBook::ensure_holding`）：拒单一笔「会话根本
        // 没有该合约持仓」的单时，建一条空持仓会凭空造出一行幽灵持仓（`positions` 表按方向
        // upsert）。
        // 没有持仓 = 本来就没冻结，无事可做。
        position_book_.release_pre_freeze(position_book_.find_holding(rec.base.instrument_id),
                                          std::string(rec.order_ref));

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
        position_book_.release_pre_freeze(position_book_.find_holding(rec.base.instrument_id),
                                          std::string(rec.order_ref));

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

// === 资金操作转发（#974 / ADR 0089：实现已移至 FundOperations） ===

void AccountSession::apply_fund_dirty() {
    const auto dirty = fund_ops_.take_query_dirty();
    if (dirty.fund_refresh) query_channel_.mark_fund_refresh_dirty();
    if (dirty.transfer_serials) query_channel_.mark_transfer_serials_dirty();
}

// === 出入金（契约 td-account-ops「出入金」/ #932） ===

std::string AccountSession::request_transfer(const platform::DzTransferReq& req) {
    return fund_ops_.request_transfer(req);
}

// === on_rsp_transfer: 出入金响应（银行→期货） ===
void AccountSession::on_rsp_transfer(const OnRspFromBankToFutureByFutureField& f) {
    try {
        fund_ops_.handle_transfer_rsp("202001", f.request_id, f.rsp_info);
        apply_fund_dirty();
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_transfer failed | account={} error=\"{}\"", account_id_, e.what());
    }
}

// === on_rtn_transfer: 出入金实时通知（银行→期货，银行权威结果） ===
void AccountSession::on_rtn_transfer(const OnRtnFromBankToFutureByFutureField& f) {
    try {
        fund_ops_.handle_transfer_rtn(f.rsp_transfer);
        apply_fund_dirty();
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rtn_transfer failed | account={} error=\"{}\"", account_id_, e.what());
    }
}

// === on_rsp_future_to_bank: 出金响应（期货→银行） ===
void AccountSession::on_rsp_future_to_bank(const OnRspFromFutureToBankByFutureField& f) {
    try {
        fund_ops_.handle_transfer_rsp("202002", f.request_id, f.rsp_info);
        apply_fund_dirty();
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_future_to_bank failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// === on_rtn_future_to_bank: 出金实时通知（期货→银行，银行权威结果） ===
void AccountSession::on_rtn_future_to_bank(const OnRtnFromFutureToBankByFutureField& f) {
    try {
        fund_ops_.handle_transfer_rtn(f.rsp_transfer);
        apply_fund_dirty();
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rtn_future_to_bank failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// === on_err_rtn_bank_to_future: 入金错误回报 ===
void AccountSession::on_err_rtn_bank_to_future(const OnErrRtnBankToFutureByFutureField& f) {
    try {
        fund_ops_.handle_transfer_err_rtn("202001", f.req_transfer, f.rsp_info);
        apply_fund_dirty();
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_err_rtn_bank_to_future failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// === on_err_rtn_future_to_bank: 出金错误回报 ===
void AccountSession::on_err_rtn_future_to_bank(const OnErrRtnFutureToBankByFutureField& f) {
    try {
        fund_ops_.handle_transfer_err_rtn("202002", f.req_transfer, f.rsp_info);
        apply_fund_dirty();
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_err_rtn_future_to_bank failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// === 银行发起 / 冲正回调（外部资金变化事件源 / #936） ===
// 这 10 个回调无本地请求：只做「去重 → 置脏资金刷新 + 转账流水重查 → 一条 NOTIFY_UI
// (popup=false) → 日志」。不写任何帧、不写转账流水表、不碰任何 pending、不改状态机。

void AccountSession::on_rtn_bank_to_future_by_bank(const OnRtnFromBankToFutureByBankField& f) {
    try {
        fund_ops_.on_bank_transfer_rtn("OnRtnFromBankToFutureByBank", "202001", f.rsp_transfer);
        apply_fund_dirty();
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
        fund_ops_.on_bank_transfer_rtn("OnRtnFromFutureToBankByBank", "202002", f.rsp_transfer);
        apply_fund_dirty();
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
        fund_ops_.on_bank_repeal_rtn("OnRtnRepealFromBankToFutureByBank", "202001", f.rsp_repeal);
        apply_fund_dirty();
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
        fund_ops_.on_bank_repeal_rtn("OnRtnRepealFromFutureToBankByBank", "202002", f.rsp_repeal);
        apply_fund_dirty();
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
        fund_ops_.on_bank_repeal_rtn("OnRtnRepealFromBankToFutureByFuture", "202001", f.rsp_repeal);
        apply_fund_dirty();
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
        fund_ops_.on_bank_repeal_rtn("OnRtnRepealFromFutureToBankByFuture", "202002", f.rsp_repeal);
        apply_fund_dirty();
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
        fund_ops_.on_bank_repeal_rtn("OnRtnRepealFromBankToFutureByFutureManual", "202001",
                                     f.rsp_repeal);
        apply_fund_dirty();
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
        fund_ops_.on_bank_repeal_rtn("OnRtnRepealFromFutureToBankByFutureManual", "202002",
                                     f.rsp_repeal);
        apply_fund_dirty();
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
        fund_ops_.on_bank_manual_repeal_err("OnErrRtnRepealBankToFutureByFutureManual", "202001",
                                            f.req_repeal, f.rsp_info);
        apply_fund_dirty();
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
        fund_ops_.on_bank_manual_repeal_err("OnErrRtnRepealFutureToBankByFutureManual", "202002",
                                            f.req_repeal, f.rsp_info);
        apply_fund_dirty();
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

std::string AccountSession::request_bank_balance(const platform::DzBankBalanceReq& req) {
    return fund_ops_.request_bank_balance(req);
}

void AccountSession::handle_rsp_bank_balance(
    int ctp_request_id,
    const std::optional<CThostFtdcReqQueryAccountField>& req,
    const std::optional<CThostFtdcRspInfoField>& rsp_info) {
    fund_ops_.handle_rsp_bank_balance(ctp_request_id, req, rsp_info);
    apply_fund_dirty();
}

void AccountSession::handle_rtn_bank_balance(const CThostFtdcNotifyQueryAccountField& notify) {
    fund_ops_.handle_rtn_bank_balance(notify);
    apply_fund_dirty();
}

void AccountSession::handle_err_rtn_bank_balance(
    const std::optional<CThostFtdcReqQueryAccountField>& req,
    const std::optional<CThostFtdcRspInfoField>& rsp_info) {
    fund_ops_.handle_err_rtn_bank_balance(req, rsp_info);
    apply_fund_dirty();
}

void AccountSession::expire_bank_balance_timeout_for_test() {
    fund_ops_.expire_bank_balance_timeout_for_test();
    apply_fund_dirty();
}

void AccountSession::on_rsp_bank_balance(const OnRspQueryBankAccountMoneyByFutureField& f) {
    try {
        fund_ops_.handle_rsp_bank_balance(f.request_id, f.req_query_account, f.rsp_info);
        apply_fund_dirty();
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
        fund_ops_.handle_rtn_bank_balance(*f.notify_query_account);
        apply_fund_dirty();
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rtn_bank_balance failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

void AccountSession::on_err_rtn_bank_balance(const OnErrRtnQueryBankBalanceByFutureField& f) {
    try {
        fund_ops_.handle_err_rtn_bank_balance(f.req_query_account, f.rsp_info);
        apply_fund_dirty();
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_err_rtn_bank_balance failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// === 修改密码（契约 td-account-ops「修改密码」/ #931） ===

std::string AccountSession::request_password_update(const platform::DzPasswordUpdateReq& req) {
    return fund_ops_.request_password_update(req);
}

// === on_rsp_user_password_update: 修改登录密码响应 ===
void AccountSession::on_rsp_user_password_update(const OnRspUserPasswordUpdateField& f) {
    try {
        fund_ops_.handle_password_update_rsp("U", f.request_id, f.rsp_info);
        apply_fund_dirty();
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_user_password_update failed | account={} error=\"{}\"", account_id_,
                     e.what());
    }
}

// === on_rsp_trading_account_password_update: 修改资金密码响应 ===
void AccountSession::on_rsp_trading_account_password_update(
    const OnRspTradingAccountPasswordUpdateField& f) {
    try {
        fund_ops_.handle_password_update_rsp("A", f.request_id, f.rsp_info);
        apply_fund_dirty();
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_trading_account_password_update failed | account={} error=\"{}\"",
                     account_id_, e.what());
    }
}

// === on_rsp_error: 通用错误响应 (ADR 0055 / #457) ===
// CTP 对查询流控拒绝等场景经 OnRspError 返回（可能没有对应的 OnRspQry* 应答）。
// 按在途请求的 nRequestID 路由：先在途表（银行余额 / 出入金 / 改密）→ 查询代际守卫 →
// route_query_error 分派；结束该查询并走既有失败语义，避免悬挂到超时。

void AccountSession::handle_query_error_trading_account(int ctp_request_id,
                                                        int error_id,
                                                        const std::string& error_msg) {
    if (query_channel_.matches_runtime_request(QueryKind::TradingAccount, ctp_request_id)) {
        SPDLOG_WARN(
            "td runtime fund query error response | account={} error_id={} "
            "error=\"{}\"",
            account_id_, error_id, error_msg);
        query_channel_.finish_runtime_request(QueryKind::TradingAccount);
        query_channel_.note_runtime_failure(QueryKind::TradingAccount);
        return;
    }
    // 登录收尾资金查询分支归 LoginFlow（看门狗取消 / 在途收口 / 收尾推进）。
    login_flow_.handle_query_error_trading_account(ctp_request_id, error_id, error_msg);
}

void AccountSession::handle_query_error_transfer_serial(int ctp_request_id,
                                                        int error_id,
                                                        const std::string& error_msg) {
    // #933: 运行期转账流水查询被 OnRspError 拒绝。仅在 Ready 且回显号匹配在途号
    // 时收口（否则视为迟到错误忽略），进入通道退避/耗尽，不改变账户状态。
    if (state_machine_.state() != TdState::Ready ||
        !query_channel_.matches_runtime_request(QueryKind::TransferSerial, ctp_request_id)) {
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
    query_channel_.finish_runtime_request(QueryKind::TransferSerial);
    query_channel_.note_runtime_failure(QueryKind::TransferSerial);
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
    if (!query_channel_.query_generation_current()) {
        return;  // 旧会话/旧代际的迟到错误
    }
    const int error_id = rsp_info ? rsp_info->ErrorID : -1;
    const std::string error_msg =
        rsp_info ? dztrader::to_utf8_from_gbk(rsp_info->ErrorMsg) : std::string("rsp_info is null");
    switch (route_query_error(
        ctp_request_id, query_channel_.instrument_request_id(), position_book_.query_request_id(),
        query_channel_.login_account_request_id(), query_channel_.runtime_account_request_id(),
        query_channel_.settlement_request_id(), login_flow_.settlement_confirm_request_id(),
        query_channel_.runtime_transfer_serial_request_id())) {
        case QueryErrorTarget::Instrument:
            login_flow_.handle_query_error_instrument(ctp_request_id, error_id, error_msg);
            return;
        case QueryErrorTarget::Position:
            position_book_.handle_query_error(ctp_request_id, error_id, error_msg);
            return;
        case QueryErrorTarget::TradingAccount:
            handle_query_error_trading_account(ctp_request_id, error_id, error_msg);
            return;
        case QueryErrorTarget::TransferSerial:
            handle_query_error_transfer_serial(ctp_request_id, error_id, error_msg);
            return;
        case QueryErrorTarget::Settlement:
            login_flow_.handle_query_error_settlement(ctp_request_id, error_id, error_msg);
            return;
        case QueryErrorTarget::SettlementConfirm:
            login_flow_.handle_query_error_settlement_confirm(ctp_request_id, error_id, error_msg);
            return;
        case QueryErrorTarget::None:
            handle_query_error_unmatched(ctp_request_id, error_id, error_msg);
            return;
    }
}

void AccountSession::on_rsp_error(const OnRspErrorTdField& f) {
    try {
        // 在途请求优先于查询代际守卫（#931/#932/#934：改密可在无查询在途的 Ready 态发起）。
        bool consumed = fund_ops_.handle_bank_balance_rsp_error(f.request_id, f.rsp_info);
        apply_fund_dirty();
        if (consumed) {
            return;
        }
        consumed = fund_ops_.handle_transfer_rsp_error(f.request_id, f.rsp_info);
        apply_fund_dirty();
        if (consumed) {
            return;
        }
        consumed = fund_ops_.handle_password_update_rsp_error(f.request_id, f.rsp_info);
        apply_fund_dirty();
        if (consumed) {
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
