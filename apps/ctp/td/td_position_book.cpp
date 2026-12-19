#include "td/td_position_book.h"

#include <chrono>
#include <cstdint>
#include <exception>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

#include <dztrader/core/encoding.h>
#include <dztrader/core/string_util.h>
#include <dztrader/data_type.h>
#include <dztrader/platform/frame_codec.h>

#include "td/td_api_pure.h"  // td_is_login_lockout_error (#808: 锁号三码命中时改「已停止自动重试」)
#include "td/td_account_session_pure.h"

namespace dztrader::ctp {

// ============================================================================
// 组合根与 PositionBook 共用的自由函数
// ============================================================================

void report_unknown_enum_sink(const UnknownEnumSink& unknown,
                              const std::string& account_id,
                              UnknownEnumCounts& counts,
                              int64_t& last_report_s,
                              const TdNotifyFn& notify,
                              int64_t interval_s) {
    if (unknown.empty()) {
        return;
    }
    // 限频: 未知枚举可能每条回报都带 (某合约状态一直是新值). 逐条 notify 会刷爆前端通知环.
    // 间隔内只计数 + 记日志, 不通知.
    const int64_t now_s = std::chrono::duration_cast<std::chrono::seconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    const bool report_due = alert_report_due(now_s, last_report_s, interval_s);
    bool first_of_batch = true;
    for (size_t i = 0; i < unknown.count; ++i) {
        const UnknownEnumInfo& info = unknown.items[i];
        // 按种类分开计数: 「我们没跟上柜台」与「柜台给了坏数据」处置不同 (issue #367 故事 8).
        uint64_t count = 0;
        std::string_view label_zh;
        if (std::string_view(info.category) == kUnknownCategoryOrderStatus) {
            count = ++counts.order_status;
            label_zh = "委托状态";
        } else if (std::string_view(info.category) == kUnknownCategoryDirection) {
            count = ++counts.direction;
            label_zh = "持仓方向";
        } else if (std::string_view(info.category) == kUnknownCategoryPriceType) {
            count = ++counts.price_type;
            label_zh = "价格类型";
        } else if (std::string_view(info.category) == kUnknownCategoryPositionEffect) {
            count = ++counts.position_effect;
            label_zh = "开平标志";
        } else {
            // 分类标签只由 td_ctp_mapping.h 的常量产出; 走到这里说明有新分类没接入.
            continue;
        }
        // 原始值用数值码记录 (CTP 侧枚举是 char 字面量, 直接格式化不可打印字符会丢证据).
        SPDLOG_ERROR("td unknown enum | account={} category={} raw_code={} count={}", account_id,
                     info.category, static_cast<int>(info.raw_char), count);
        if (!report_due) {
            continue;  // 计数与日志已记, 通知在间隔内跳过
        }
        // 同一批里只通知一次: 一条回报可能同时带多个未知枚举, 逐条通知是重复刷屏.
        if (!first_of_batch) {
            continue;
        }
        first_of_batch = false;
        if (notify) {
            try {
                notify(DZ_NOTIFY_ERROR,
                       std::format("收到未知{}（原始码 {}），已标记为未知并计数", label_zh,
                                   static_cast<int>(info.raw_char)),
                       /*popup=*/false);
            } catch (const std::exception& e) {
                SPDLOG_ERROR("td unknown enum notify failed | account={} error=\"{}\"", account_id,
                             e.what());
            }
        }
    }
    if (!report_due || first_of_batch) {
        return;  // 间隔内仅计数与日志
    }
    // 通知已发出一条: 推进限频窗口. 未知枚举只计数 + 通知, 不触发任何查询
    // (ADR 0049: 取消周期查询后不存在"重查纠正"路径; 可观测性由计数与通知承接).
    last_report_s = now_s;
}

bool defer_query_if_pacer_busy(QueryPacer& pacer,
                               QueryPacer::TimePoint now,
                               dztrader::core::TimerQueue& timer_queue,
                               const std::string& account_id,
                               const uint64_t* generation,
                               const std::shared_ptr<void>& alive_token,
                               const std::function<void()>& retry,
                               std::string_view query_name) {
    // ADR 0055 决策 1: 所有 ReqQry* 共用「在途 1 笔 + 最小发送间隔」。pacer 拒绝立即发送时
    // 用绝对时间定时器延后到最早合法时刻（TimerQueue，无轮询 / 无 sleep）。
    if (pacer.can_issue(now)) {
        return false;
    }
    auto eligible = pacer.next_eligible(now);
    if (eligible == QueryPacer::TimePoint::max()) {
        // 登录链自身串行、理论上不会在在途时再次进入发送点；防御性按最小间隔重排，
        // 重排次数受响应/超时收口约束（不会无限自旋）。
        SPDLOG_WARN("td query send deferred while in flight | account={} query={}", account_id,
                    query_name);
        eligible = now + pacer.min_gap();
    }
    auto delay = std::chrono::duration_cast<std::chrono::milliseconds>(eligible - now);
    if (delay <= std::chrono::milliseconds(0)) {
        delay = std::chrono::milliseconds(1);
    }
    const uint64_t gen = *generation;
    std::weak_ptr<void> weak = alive_token;
    // TimerQueue 进程级共享（一进程多账户）且 tag 唯一：tag 必须包含 account_id，
    // 否则双账户同名查询延后时后调度者会替换前调度者的定时器，前者可能永久卡住。
    // 仍用可替换定时器：同账户同名查询重复进入发送点时重排替换而不是叠加（范围 4）。
    timer_queue.schedule_after_replace(
        "td_qry_defer_" + account_id + "_" + std::string(query_name), delay,
        [account_id, generation, weak, gen, retry, name = std::string(query_name)]() {
            if (weak.expired()) return;
            if (gen != *generation) return;
            SPDLOG_DEBUG("td query send deferred | account={} query={}", account_id, name);
            retry();
        });
    SPDLOG_DEBUG("td query waiting for flow control gap | account={} query={} delay_ms={}",
                 account_id, query_name, delay.count());
    return true;
}

void push_session_notification(const std::optional<TdNotification>& notif,
                               const std::string& message,
                               std::string_view prose,
                               const std::string& account_id,
                               const TdNotifyFn& notify) {
    // 状态机拒绝了这次转移 (此刻不在该出口对应的那一段状态, 已由状态机记 WARN): 此刻弹窗
    // 对不上界面状态, 不推送 (具体哪一段见各调用点)。
    if (!notif) {
        return;
    }
    if (!notify) {
        return;  // 未注入 (测试 / 无 UI): 状态已转移, 仅少一条通知, 不产生日志噪音
    }
    try {
        notify(notif->level, message, notif->popup);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("{} | account={} error=\"{}\"", prose, account_id, e.what());
    } catch (...) {
        SPDLOG_ERROR("{} | account={} error=unknown_exception", prose, account_id);
    }
}

QueryPacer::TimePoint query_now_from_clock(
    const std::function<QueryPacer::TimePoint()>& query_clock) {
    return query_clock ? query_clock() : QueryPacer::Clock::now();
}

PositionBook::PositionBook(Dependencies deps)
    : account_id_(deps.account_id),
      trading_day_(deps.trading_day),
      instruments_(deps.instruments),
      report_filter_(deps.report_filter),
      event_writer_(deps.event_writer),
      timer_queue_(deps.timer_queue),
      seq_counter_(deps.seq_counter),
      request_id_(deps.request_id),
      generation_(deps.generation),
      query_gen_(deps.query_gen),
      alive_token_(deps.alive_token),
      api_(deps.api),
      state_machine_(deps.state_machine),
      finalizer_(deps.finalizer),
      notify_(deps.notify),
      persist_(deps.persist),
      query_pacer_(deps.query_pacer),
      query_clock_(deps.query_clock),
      unknown_enum_counts_(deps.unknown_enum_counts),
      unknown_enum_last_report_s_(deps.unknown_enum_last_report_s),
      unknown_enum_report_interval_s_(deps.unknown_enum_report_interval_s) {}

// ============================================================================
// 持仓集合与 PositionHolding 操作
// ============================================================================

PositionHolding* PositionBook::ensure_holding(const std::string& instrument_id,
                                              const std::string& exchange_hint) {
    auto it = holdings_.find(instrument_id);
    if (it != holdings_.end()) return &it->second;
    std::string exchange_id = exchange_hint;
    if (exchange_id.empty()) {
        auto ex = instruments_.find(instrument_id);
        if (ex != instruments_.end()) exchange_id = ex->second.exchange_id;
    }
    auto ins = holdings_.emplace(instrument_id, PositionHolding(instrument_id, exchange_id)).first;
    return &ins->second;
}

bool PositionBook::is_spread_instrument(const std::string& instrument_id) const {
    auto it = instruments_.find(instrument_id);
    // 合约表未命中 (尚未加载 / 柜台没返回该合约): 按普通合约处理, 不猜 —— 漏判比误判成
    // 组合合约安全 (误判会让一笔真实单腿持仓静默消失).
    return it != instruments_.end() && it->second.product_class == DZ_PRODUCT_SPREAD;
}

void PositionBook::apply_order_update(const ActiveOrderUpdate& upd,
                                      const std::string& exchange_hint) {
    auto* h = ensure_holding(upd.instrument_id, exchange_hint);
    auto ch = h->apply_order(upd);
    if (ch.long_changed) push_position(*h, DZ_DIRECTION_LONG);
    if (ch.short_changed) push_position(*h, DZ_DIRECTION_SHORT);
}

void PositionBook::apply_trade(const DzTradeReport& trade) {
    auto* h = ensure_holding(trade.instrument_id, std::string(trade.exchange_id));
    auto ch = h->apply_trade(trade);
    if (ch.long_changed) push_position(*h, DZ_DIRECTION_LONG);
    if (ch.short_changed) push_position(*h, DZ_DIRECTION_SHORT);
}

void PositionBook::on_day_switch() {
    for (auto& [inst, h] : holdings_) {
        auto ch = h.on_day_switch();
        if (ch.long_changed) push_position(h, DZ_DIRECTION_LONG);
        if (ch.short_changed) push_position(h, DZ_DIRECTION_SHORT);
    }
}

// ============================================================================
// 帧与落库
// ============================================================================

void PositionBook::fill_position_info(DzPositionInfo& pos,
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

void PositionBook::push_position(PositionHolding& h, DzDirection dir, bool persist) {
    uint64_t seq = ++seq_counter_;
    h.set_seq(dir, seq);
    DzPositionInfo pos{};
    fill_position_info(pos, h, dir);
    platform::write_struct(event_writer_, DZ_FRAME_POSITION_INFO, pos);
    if (persist) {
        persist_.persist_position(pos);
    }
    SPDLOG_DEBUG("td position push | account={} instrument={} dir={} volume={} frozen={} seq={}",
                 account_id_, h.instrument_id(), static_cast<int>(dir), pos.volume,
                 pos.frozen_volume, seq);
}

// ============================================================================
// 本地预冻结 / 释放 / 冻结推帧
// ============================================================================

void PositionBook::pre_freeze_leg(PositionHolding* holding,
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

void PositionBook::release_pre_freeze(PositionHolding* holding, const std::string& order_ref) {
    if (holding == nullptr) return;
    const SideChange ch = holding->release_freeze(normalize_order_ref(order_ref));
    push_freeze_change(*holding, ch);
    if (ch.any()) {
        SPDLOG_DEBUG("td pre freeze released | account={} instrument={} order_ref={}", account_id_,
                     holding->instrument_id(), normalize_order_ref(order_ref));
    }
}

void PositionBook::push_freeze_change(PositionHolding& h, const SideChange& change) {
    // 冻结是**可观察的业务状态**（契约 td-data-sync §3：任一业务字段变化即取 seq 推帧 +
    // 单行 upsert）。不推帧的话「发单后立刻读 POSITION_INFO 的 frozen_volume」读不到，
    // 本地预冻结的行为既无法验收也无法被策略感知。
    if (change.long_changed) push_position(h, DZ_DIRECTION_LONG);
    if (change.short_changed) push_position(h, DZ_DIRECTION_SHORT);
}

// ============================================================================
// 持仓查询累加器 / 基准重建 / 查询重试与失败出口
// ============================================================================

void PositionBook::apply_position_query() {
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
    auto orders = report_filter_.active_orders(trading_day_);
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
        persist_.persist_position_rebuild(std::move(position_query_group_));
        position_query_group_.clear();
    }
    position_baseline_ready_ = true;
}

bool PositionBook::handle_query_response(const OnRspQryInvestorPositionField& f) {
    if (query_gen_ != generation_ || f.request_id != position_query_request_id_) return false;
    // 本次登录已判失败 (重试耗尽): 迟到/重复响应一律忽略, 不再触发任何查询.
    if (finalizer_.position_failed()) return false;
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
            if (auto ex = instruments_.find(p.InstrumentID); ex != instruments_.end()) {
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
                    report_unknown_enum_sink(unknown, account_id_, unknown_enum_counts_,
                                             unknown_enum_last_report_s_, notify_,
                                             unknown_enum_report_interval_s_);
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
        SPDLOG_ERROR("td qry position error chunk | account={} error_id={} is_last={} error=\"{}\"",
                     account_id_, error_id, f.is_last, error_msg);
    }
    if (f.is_last) {
        position_query_in_flight_ = false;
        cancel_position_query_timeout_timer();
        query_pacer_.note_done();
        // 本分支负责的失败判据: 任一分片带错误 (粘滞), 或本轮出现读不懂的方向
        // (整轮快照不可信 → 等价「查询结果不可用」)。其余判据 (请求返回非 0 / 超时)
        // 在发起侧处理, 完整清单见 on_position_query_attempt_failed 注释。
        // **零行不是失败**: is_last 无错（rsp_info 缺失或 ErrorID == 0）即成功, 空账户合法,
        // 由 apply_position_query 整组替换为当日空集 —— 「查不到」与「查失败」严格分开。
        if (position_query_error_sticky_) {
            on_position_query_attempt_failed(
                TdFailureCode::PositionRejected, position_query_error_message_,
                "position query returned error", position_query_error_id_);
            return false;
        }
        if (position_query_unknown_direction_) {
            on_position_query_attempt_failed(TdFailureCode::PositionRejected,
                                             "柜台返回无法识别的持仓方向，整轮快照不可信",
                                             "unknown position direction");
            return false;
        }
        position_query_ok_ = true;
        if (!position_rebuild_consumed_) {
            position_rebuild_consumed_ = true;
            apply_position_query();
        }
        if (finalizer_.phase() == Phase::kQueryPosition) {
            finalizer_.on_position_done();
            return true;
        }
    }
    return false;
}

void PositionBook::req_qry_investor_position() {
    // 登录 / 重连后的基准查询起点: 重置重试预算, 开始首次尝试 (ADR 0049 决策 3).
    cancel_position_query_retry_timer();
    cancel_position_query_timeout_timer();
    position_query_retries_ = 0;
    req_qry_investor_position_once();
}

void PositionBook::req_qry_investor_position_once() {
    // ADR 0055: 查询通道闸门（不足最小间隔时延后到合法时刻再发）。
    if (defer_query_if_pacer_busy(
            query_pacer_, query_now_from_clock(query_clock_), timer_queue_, account_id_,
            &generation_, alive_token_,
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
    query_pacer_.note_sent(query_now_from_clock(query_clock_));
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

void PositionBook::on_position_query_attempt_failed(TdFailureCode code,
                                                    std::string message,
                                                    std::string_view reason,
                                                    int error_id) {
    if (finalizer_.position_failed()) {
        // 本次登录已判失败: 重复/迟到失败不再计数或重复弹窗 (幂等防御).
        return;
    }
    position_query_in_flight_ = false;
    position_query_ok_ = false;
    query_pacer_.note_done();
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

void PositionBook::notify_position_query_failed(TdFailureCode code,
                                                const std::string& reason,
                                                int error_id) {
    // #790: 与其余失败出口同形态 —— 状态机转失败态 (写 last_error) 返回通知, 再上浮 UI。
    // 卡片由 last_error 持久展示原因, 本通知只负责第一时间弹出。
    const auto notif = state_machine_.on_position_query_failed(code, reason, error_id);
    // #808: lockout 判定同 settlement / instruments 出口 (进程级标记按五个失败态观察, #791)。
    push_session_notification(
        notif, position_query_failed_message(code, reason, td_is_login_lockout_error(error_id)),
        "td position query failed notify failed", account_id_, notify_);
}

void PositionBook::cancel_position_query_retry_timer() {
    if (position_query_retry_timer_id_ != 0) {
        timer_queue_.cancel(position_query_retry_timer_id_);
        position_query_retry_timer_id_ = 0;
    }
}

void PositionBook::cancel_position_query_timeout_timer() {
    if (position_query_timeout_timer_id_ != 0) {
        timer_queue_.cancel(position_query_timeout_timer_id_);
        position_query_timeout_timer_id_ = 0;
    }
}

void PositionBook::handle_query_error(int ctp_request_id,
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

// ============================================================================
// 状态与查询通道复位（组合根 / 测试小接口）
// ============================================================================

void PositionBook::set_ready_for_test(bool position_ok) {
    position_query_ok_ = position_ok;
    position_baseline_ready_ = position_ok;
}

void PositionBook::reset_for_login_query() {
    position_baseline_ready_ = false;
    position_query_ok_ = false;
    position_rebuild_consumed_ = false;
    position_query_group_.clear();
}

void PositionBook::on_disconnect() {
    position_baseline_ready_ = false;
    position_query_in_flight_ = false;
}

void PositionBook::on_front_disconnected() {
    position_query_group_.clear();
    position_rebuild_consumed_ = false;
    position_query_ok_ = false;
    position_query_retries_ = 0;
    position_baseline_ready_ = false;
    position_query_in_flight_ = false;
    // 清空持仓 map, 重连后主动查询重建 (设计 §6)
    holdings_.clear();
}

void PositionBook::cancel_query_timers() {
    cancel_position_query_retry_timer();
    cancel_position_query_timeout_timer();
}

}  // namespace dztrader::ctp
