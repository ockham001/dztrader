#include "td/td_account_session.h"

#include <chrono>
#include <optional>
#include <utility>

#include <magic_enum/magic_enum.hpp>
#include <spdlog/spdlog.h>

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/encoding.h>
#include <dztrader/types.h>
#include <dztrader/marketstore/instruments.h>
#include <dztrader/platform/frame_codec.h>
#include <dztrader/platform/td_account_ops.h>
#include <dztrader/structs.h>

#include "td/td_persist_records.h"
#include "td/td_query_lane.h"

namespace dztrader::ctp {

AccountSession::AccountSession(std::string account_id,
                               shm::OrderIdMeta& order_id_meta,
                               shm::MultiWriter& event_writer,
                               PersistWriters persist_writers,
                               const TdMpmcQueuePtr& event_queue,
                               dztrader::core::TimerQueue& timer_queue,
                               std::function<void(dztrader::AccountState)> account_state_cb,
                               AccountSeqAllocator* seq_allocator,
                               AccountNotifyFn notify,
                               TraderApiFactory api_factory)
    : account_id_(std::move(account_id)),
      event_writer_(event_writer),
      timer_queue_(timer_queue),
      notify_(std::move(notify)),
      persist_(
          PersistCoordinator::Dependencies{account_id_, trading_day_, persist_writers, notify_}),
      query_channel_(QueryChannel::Dependencies{account_id_, broker_id_, api_, timer_queue_,
                                                request_id_, generation_, alive_token_,
                                                state_machine_, notify_}),
      order_manager_(OrderManager::Dependencies{
          account_id_, account_display_name_, order_id_meta, event_writer_, notify_, api_,
          state_machine_, broker_id_, trading_day_, request_id_, seq_counter_, unknown_enum_counts_,
          unknown_enum_last_report_s_, kUnknownEnumReportIntervalS, seq_allocator, persist_,
          query_channel_, instrument_exchange_map_}),
      fund_ops_(FundOperations::Dependencies{
          account_id_, account_display_name_, broker_id_, password_, trading_day_,
          order_manager_.session_session_id(), request_id_, generation_, alive_token_, api_,
          event_writer_, timer_queue_, state_machine_, notify_}),
      position_book_(PositionBook::Dependencies{
          account_id_, trading_day_, instrument_exchange_map_, event_writer_, timer_queue_,
          seq_counter_, generation_, alive_token_, api_, state_machine_, finalizer_, notify_,
          persist_, query_channel_, unknown_enum_counts_, unknown_enum_last_report_s_,
          kUnknownEnumReportIntervalS}),
      login_flow_(LoginFlow::Dependencies{account_id_,
                                          account_display_name_,
                                          broker_id_,
                                          password_,
                                          trading_day_,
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
                                          order_manager_,
                                          position_book_}) {}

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
    // 实现位于 OrderManager（#979）；本入口薄转发。
    order_manager_.set_compliance_config(risk_enabled, thresholds);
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

void AccountSession::on_rsp_user_login(const OnTdRspUserLoginField& f) {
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
    if (!order_manager_.load_trading_day_baseline()) {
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
    // 实现位于 OrderManager（#979）；本入口薄转发并传入组合根的 position_book_。
    order_manager_.on_rtn_order(f, position_book_);
}

void AccountSession::on_rtn_trade(const OnRtnTradeField& f) {
    // 实现位于 OrderManager（#979）；本入口薄转发并传入组合根的 position_book_。
    order_manager_.on_rtn_trade(f, position_book_);
}

// ============================================================================
// 业务接口
// ============================================================================

void AccountSession::place_order(const dztrader::OrderReq& req) {
    // 实现位于 OrderManager（#979）；本入口薄转发并传入组合根的 position_book_。
    order_manager_.place_order(req, position_book_);
}

CancelOutcome AccountSession::cancel_order(dztrader::OrderId order_id) {
    // 实现位于 OrderManager（#979）；本入口薄转发。
    return order_manager_.cancel_order(order_id);
}

AccountSession::CancelSendResult AccountSession::cancel_parent_legs(dztrader::OrderId order_id) {
    // 实现位于 OrderManager（#979）；本入口薄转发。
    return order_manager_.cancel_parent_legs(order_id);
}

void AccountSession::record_cancel_sent(dztrader::OrderId order_id,
                                        const CancelSendResult& result) {
    // 实现位于 OrderManager（#979）；本入口薄转发。
    order_manager_.record_cancel_sent(order_id, result);
}

AccountSession::BatchCancelCounts AccountSession::cancel_orders_batch(
    const std::string& instrument_id) {
    // 实现位于 OrderManager（#979）；本入口薄转发。
    return order_manager_.cancel_orders_batch(instrument_id);
}

void AccountSession::set_trading_day(int32_t trading_day) {
    // 订单域重置（实时回报基准 / 合规计数 / 成交均价）按既有顺序先于交易日写入与持仓日切
    // （ADR 0089 决策 3：组合根显式编排）。
    order_manager_.on_trading_day_update(trading_day);
    trading_day_ = trading_day;
    position_book_.on_day_switch();
    SPDLOG_INFO("td trading day updated | account={} trading_day={}", account_id_, trading_day);
}

void AccountSession::repush_last_records() {
    // 实现位于 OrderManager（#979）；本入口薄转发。
    order_manager_.repush_last_records();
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

void AccountSession::set_settlement_query_timeout_for_test(std::chrono::seconds timeout) {
    login_flow_.set_settlement_query_timeout_for_test(timeout);
}

void AccountSession::request_settlement_query_for_test() {
    login_flow_.request_settlement_query_for_test();
}

// ============================================================================
// 内部辅助: SHM 推送 + 持久化
// ============================================================================

void AccountSession::queue_order_report(const OrderRecord& record) {
    // 实现位于 OrderManager（#979）；本入口薄转发。
    order_manager_.queue_order_report(record);
}

void AccountSession::flush_pending_order_reports() {
    // 实现位于 OrderManager（#979）；本入口薄转发。
    order_manager_.flush_pending_order_reports();
}

// ============================================================================
// C5: 补齐缺失的 SPI 事件处理
// 设计原则: "宁肯乱码也不能崩溃", 所有 handler 异常不传播, 仅记日志
// ============================================================================

// === on_rsp_qry_order: 委托查询响应 (RESTART 崩溃恢复补登, 设计 §5.6) ===
// 仅记日志, 不修改 OrderRefMap (避免覆盖活跃订单). is_last 时记 INFO.
void AccountSession::on_rsp_qry_order(const OnRspQryOrderField& f) {
    // 实现位于 OrderManager（#979）；本入口薄转发。
    order_manager_.on_rsp_qry_order(f);
}

// === on_rsp_qry_trading_account: 资金查询响应 ===
// Task 6 (spec §4.2 查询链路响应侧 2003 写端 + 登录收尾):
// to_dz_trading_account -> seq 分配 -> 推 dztrader::FRAME_TRADING_ACCOUNT -> persist.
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
    dztrader::TradingAccount acct = to_dz_trading_account(row, account_id_, trading_day_);
    acct.seq = ++seq_counter_;
    platform::write_struct(event_writer_, dztrader::FRAME_TRADING_ACCOUNT, acct);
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

// === on_rsp_qry_investor_position_detail: 持仓明细查询响应 ===
// 登录收尾阶段一（持仓聚合查询成功后）发起的 best-effort 查询：明细与聚合对账成功后
// 按逐笔开仓批次建桶；失败/超时/不一致时回退聚合批次（不让登录失败）。
void AccountSession::on_rsp_qry_investor_position_detail(
    const OnRspQryInvestorPositionDetailField& f) {
    login_flow_.on_rsp_qry_investor_position_detail(f);
}

// === on_rsp_order_insert: 报单录入响应 (CTP 同步拒单, 设计 §11.1) ===
// rsp_info 有错误时, 查 OrderRefMap 找 order_id, 构建 REJECTED OrderRecord 推 SHM + 持久化
void AccountSession::on_rsp_order_insert(const OnRspOrderInsertField& f) {
    // 实现位于 OrderManager（#979）；本入口薄转发并传入组合根的 position_book_。
    order_manager_.on_rsp_order_insert(f, position_book_);
}

// === on_rsp_order_action: 报单操作响应 (撤单同步拒绝) ===
// 撤单失败不影响订单状态 (CTP 会通过 OnRtnOrder 推 CANCELLED), 记 WARN + 消息中心
void AccountSession::on_rsp_order_action(const OnRspOrderActionField& f) {
    // 实现位于 OrderManager（#979）；本入口薄转发。
    order_manager_.on_rsp_order_action(f);
}

// === on_err_rtn_order_insert: 报单录入错误回报 (交易所拒单, 设计 §11.1) ===
// 类似 on_rsp_order_insert, 但 f.input_order 可能 null
void AccountSession::on_err_rtn_order_insert(const OnErrRtnOrderInsertField& f) {
    // 实现位于 OrderManager（#979）；本入口薄转发并传入组合根的 position_book_。
    order_manager_.on_err_rtn_order_insert(f, position_book_);
}

// === on_err_rtn_order_action: 报单操作错误回报 (撤单被拒) ===
// 同 on_rsp_order_action, 记 WARN + 消息中心 (撤单被拒不影响订单状态)
void AccountSession::on_err_rtn_order_action(const OnErrRtnOrderActionField& f) {
    // 实现位于 OrderManager（#979）；本入口薄转发。
    order_manager_.on_err_rtn_order_action(f);
}

// === 资金操作转发（#974 / ADR 0089：实现已移至 FundOperations） ===

void AccountSession::apply_fund_dirty() {
    const auto dirty = fund_ops_.take_query_dirty();
    if (dirty.fund_refresh) query_channel_.mark_fund_refresh_dirty();
    if (dirty.transfer_serials) query_channel_.mark_transfer_serials_dirty();
}

// === 出入金（契约 td-account-ops「出入金」/ #932） ===

std::string AccountSession::request_transfer(const platform::TransferReq& req) {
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

std::string AccountSession::request_bank_balance(const platform::BankBalanceReq& req) {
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

std::string AccountSession::request_password_update(const platform::PasswordUpdateReq& req) {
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
    // #1310：带当前状态名，便于实盘样本定位未匹配请求发生在登录链哪个阶段。
    SPDLOG_WARN(
        "td rsp error unmatched | account={} state={} request_id={} error_id={} error=\"{}\"",
        account_id_, magic_enum::enum_name(state_machine_.state()), ctp_request_id, error_id,
        error_msg);
}

void AccountSession::handle_query_rsp_error(int ctp_request_id,
                                            const std::optional<CThostFtdcRspInfoField>& rsp_info) {
    const int error_id = rsp_info ? rsp_info->ErrorID : -1;
    const std::string error_msg =
        rsp_info ? dztrader::to_utf8_from_gbk(rsp_info->ErrorMsg) : std::string("rsp_info is null");
    if (!query_channel_.query_generation_current()) {
        // 旧会话/旧代际的迟到错误：仍只丢弃、不路由（代际守卫语义不变），但补一条可检索 WARN
        // 留证（#1310），供实盘样本核对旧代际错误是否高频/与重连相关。
        SPDLOG_WARN(
            "td rsp error stale generation | account={} state={} request_id={} error_id={} "
            "error=\"{}\"",
            account_id_, magic_enum::enum_name(state_machine_.state()), ctp_request_id, error_id,
            error_msg);
        return;
    }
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

void AccountSession::on_rsp_error(const OnTdRspErrorField& f) {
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
