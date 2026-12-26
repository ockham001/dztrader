#include "td/td_position_book.h"

#include <algorithm>
#include <chrono>
#include <cmath>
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

namespace {

/// CTP 定长字符数组 -> 去首尾空白的 std::string（按 NUL 截断）。
template <std::size_t N>
std::string trim_ctp_field(const char (&field)[N]) {
    std::size_t len = 0;
    while (len < N && field[len] != '\0') {
        ++len;
    }
    auto is_space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    std::size_t begin = 0;
    while (begin < len && is_space(field[begin])) {
        ++begin;
    }
    std::size_t end = len;
    while (end > begin && is_space(field[end - 1])) {
        --end;
    }
    return std::string(field + begin, end - begin);
}

bool all_digits(const std::string& text) noexcept {
    if (text.empty()) return false;
    return std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
}

/// 成交编号的稳定顺序：纯数字按数值（去前导零后比长度再比字典序），否则按字典序。
/// 用于同一开仓日内重建先开先平顺序（CTP 明细不返回开仓时间，TradeID 是同日内
/// 唯一可用的时间序近似，与 CTP 明细 key 的 OpenDate + TradeID 口径一致）。
int compare_trade_id(const std::string& a, const std::string& b) {
    if (all_digits(a) && all_digits(b)) {
        std::size_t ia = 0;
        std::size_t ib = 0;
        while (ia + 1 < a.size() && a[ia] == '0') ++ia;
        while (ib + 1 < b.size() && b[ib] == '0') ++ib;
        const std::size_t la = a.size() - ia;
        const std::size_t lb = b.size() - ib;
        if (la != lb) return la < lb ? -1 : 1;
        const int cmp = a.compare(ia, std::string::npos, b, ib, std::string::npos);
        return cmp < 0 ? -1 : (cmp > 0 ? 1 : 0);
    }
    if (a < b) return -1;
    if (b < a) return 1;
    return 0;
}

/// 两套均价的相对容差比较（对账明细与聚合快照；正常相等，仅容忍浮点求和误差）。
bool prices_close(double a, double b) noexcept {
    if (!std::isfinite(a) || !std::isfinite(b)) return false;
    return std::abs(a - b) <= 1e-6 * std::max({1.0, std::abs(a), std::abs(b)});
}

}  // namespace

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

PositionBook::PositionBook(Dependencies deps)
    : account_id_(deps.account_id),
      trading_day_(deps.trading_day),
      instruments_(deps.instruments),
      event_writer_(deps.event_writer),
      timer_queue_(deps.timer_queue),
      seq_counter_(deps.seq_counter),
      generation_(deps.generation),
      alive_token_(deps.alive_token),
      api_(deps.api),
      state_machine_(deps.state_machine),
      finalizer_(deps.finalizer),
      notify_(deps.notify),
      persist_(deps.persist),
      query_channel_(deps.query_channel),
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
    pos.open_price = s.open_price;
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

void PositionBook::apply_position_query(const ReportFilter& report_filter) {
    bool any_change = false;
    bool any_gone = false;
    std::unordered_set<PositionQueryKey, PositionQueryKeyHash> group;
    for (const auto& [key, agg] : position_query_agg_) {
        PositionHolding* h = ensure_holding(key.instrument_id, agg.exchange_id);
        DzDirection dir = static_cast<DzDirection>(key.direction);
        // 两套均价均 = 桶内金额 / (桶持仓量 × 合约乘数); 缺乘数时留 0 (防除零/错价).
        const auto prices_of = [&](const PositionBook::PositionQueryBucket& bucket) {
            PositionPricePair prices;
            if (bucket.volume > 0 && agg.volume_multiple > 0) {
                const double denominator = static_cast<double>(bucket.volume) * agg.volume_multiple;
                prices.position_price = bucket.position_cost / denominator;
                prices.open_price = bucket.open_cost / denominator;
            }
            return prices;
        };
        PositionSideSnapshot snapshot;
        snapshot.volume = agg.volume;
        snapshot.yd_volume = agg.yd;
        snapshot.today = prices_of(agg.today);
        snapshot.yd = prices_of(agg.yd_bucket);
        SideChange ch;
        const auto lots_it = position_detail_lots_.find(key);
        if (lots_it != position_detail_lots_.end()) {
            ch = h->apply_query_side_lots(dir, lots_it->second);
        } else {
            ch = h->apply_query_side(dir, snapshot);
        }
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
            auto ch = h.apply_query_side(dir, PositionSideSnapshot{});
            if ((dir == DZ_DIRECTION_LONG && ch.long_changed) ||
                (dir == DZ_DIRECTION_SHORT && ch.short_changed)) {
                push_position(h, dir, /*persist=*/false);  // 零帧只推不落库, 行由重灌 DELETE
                any_gone = true;
            }
        }
    }
    // 活动平仓挂单全量种入 (含外部单; rebuild 内部按合约过滤), 先于重灌组构建
    auto orders = report_filter.active_orders(trading_day_);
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

bool PositionBook::handle_query_response(const OnRspQryInvestorPositionField& f,
                                         const ReportFilter& report_filter) {
    if (!query_channel_.query_generation_current() ||
        f.request_id != query_channel_.position_request_id()) {
        return false;
    }
    // 本次登录已判失败 (重试耗尽): 迟到/重复响应一律忽略, 不再触发任何查询.
    if (finalizer_.position_failed()) return false;
    // 已进入明细阶段（或明细收口完成）后到达的聚合迟到/重复分片一律忽略:
    // 聚合快照在 is_last 收口时已固定, 不得被迟到分片改写.
    if (position_query_stage_ == PositionQueryStage::kDetail) return false;
    // 无在途聚合查询（测试直接注入快照 / 迟到响应）也按聚合阶段累加, 由 was_in_flight
    // 决定是否需要明细查询：只有真实登录链发出的聚合查询才追加明细查询。
    if (position_query_stage_ == PositionQueryStage::kIdle) {
        position_query_stage_ = PositionQueryStage::kAggregate;
    }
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
                    if (volume_multiple > 0.0) agg.volume_multiple = volume_multiple;
                    agg.ctp_frozen += static_cast<int64_t>(p.LongFrozen) + p.ShortFrozen;
                    if (agg.exchange_id.empty()) agg.exchange_id = p.ExchangeID;
                    // 两套成本分今/昨两桶累计（ADR 0092）：金额 → 均价在 apply_position_query
                    // 统一除以 桶量 × 合约乘数。SHFE/INE 自身分今昨行；非 SHFE/INE 单行同时
                    // 含今昨时用 PreSettlementPrice 拆出今仓持仓成本，拆不开则按量比例分摊。
                    const auto add_bucket = [](PositionQueryBucket& bucket, int64_t volume,
                                               double position_cost, double open_cost) {
                        bucket.volume += volume;
                        bucket.position_cost += position_cost;
                        bucket.open_cost += open_cost;
                    };
                    if (volume_multiple <= 0.0) {
                        // 缺合约乘数：两价均不可换算（留 0），桶量仍记，供后续今昨/冻结口径用。
                        add_bucket(agg.today, pos.today_volume, 0.0, 0.0);
                        add_bucket(agg.yd_bucket, pos.yd_volume, 0.0, 0.0);
                    } else if (pos.today_volume > 0 && pos.yd_volume > 0) {
                        double today_position_cost = 0.0;
                        double today_open_cost = 0.0;
                        double yd_position_cost = 0.0;
                        double yd_open_cost = 0.0;
                        bool split_ok = p.PreSettlementPrice > 0.0;
                        if (split_ok) {
                            // CTP PositionCost = 昨仓 × 昨结算价 × 乘数 + 今仓剩余开仓成本；
                            // 今仓的持仓成本基准与开仓成本相同，可由两者相减得昨仓开仓成本。
                            yd_position_cost = static_cast<double>(pos.yd_volume) *
                                               p.PreSettlementPrice * volume_multiple;
                            today_position_cost = p.PositionCost - yd_position_cost;
                            today_open_cost = today_position_cost;
                            yd_open_cost = p.OpenCost - today_position_cost;
                            const double eps = 1e-6 * std::max({1.0, std::abs(p.PositionCost),
                                                                std::abs(p.OpenCost)});
                            split_ok = today_position_cost >= -eps && yd_open_cost >= -eps;
                        }
                        if (!split_ok) {
                            // 降级：按量比例分摊（保持整行加权均价与聚合一致，不伪造精确分桶）。
                            const double yd_ratio = static_cast<double>(pos.yd_volume) /
                                                    static_cast<double>(pos.volume);
                            yd_position_cost = p.PositionCost * yd_ratio;
                            today_position_cost = p.PositionCost - yd_position_cost;
                            yd_open_cost = p.OpenCost * yd_ratio;
                            today_open_cost = p.OpenCost - yd_open_cost;
                        } else {
                            today_position_cost = std::max(0.0, today_position_cost);
                            yd_open_cost = std::max(0.0, yd_open_cost);
                        }
                        add_bucket(agg.today, pos.today_volume, today_position_cost,
                                   today_open_cost);
                        add_bucket(agg.yd_bucket, pos.yd_volume, yd_position_cost, yd_open_cost);
                    } else if (pos.today_volume > 0) {
                        add_bucket(agg.today, pos.today_volume, p.PositionCost, p.OpenCost);
                    } else {
                        add_bucket(agg.yd_bucket, pos.yd_volume, p.PositionCost, p.OpenCost);
                    }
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
        const bool was_in_flight = position_query_in_flight_;
        position_query_in_flight_ = false;
        cancel_position_query_timeout_timer();
        query_channel_.note_position_query_done();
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
        // ADR 0092 Amend: 真实登录链的聚合快照成功后，再查逐笔持仓明细补齐批次；
        // 空快照无需明细（无持仓可建桶）。明细失败/不一致由 begin 内部降级聚合批次。
        if (was_in_flight && !position_query_agg_.empty()) {
            return begin_position_detail_query(report_filter);
        }
        position_query_ok_ = true;
        position_query_stage_ = PositionQueryStage::kIdle;
        position_detail_report_filter_ = nullptr;
        if (!position_rebuild_consumed_) {
            position_rebuild_consumed_ = true;
            apply_position_query(report_filter);
        }
        if (finalizer_.phase() == Phase::kQueryPosition) {
            finalizer_.on_position_done();
            return true;
        }
    }
    return false;
}

bool PositionBook::begin_position_detail_query(const ReportFilter& report_filter) {
    position_query_stage_ = PositionQueryStage::kDetail;
    position_detail_rows_.clear();
    position_detail_lots_.clear();
    position_detail_error_sticky_ = false;
    position_detail_unusable_ = false;
    position_detail_report_filter_ = &report_filter;
    ++position_detail_token_;
    cancel_position_detail_timeout_timer();
    req_qry_position_detail_once();
    // 发送失败时 req_qry_position_detail_once 已同步回退聚合快照并完成阶段；
    // 由返回值让 LoginFlow 继续发起资金查询，避免重复触发完成回调。
    return position_query_stage_ == PositionQueryStage::kIdle;
}

void PositionBook::req_qry_position_detail_once() {
    if (query_channel_.defer_query_if_pacer_busy(
            [this]() {
                if (state_machine_.state() != TdState::LoadingInstruments ||
                    finalizer_.phase() != Phase::kQueryPosition ||
                    position_query_stage_ != PositionQueryStage::kDetail) {
                    return;
                }
                req_qry_position_detail_once();
                // 延后发送失败属于异步收口：阶段已完成时推动下一笔查询。
                if (position_query_stage_ == PositionQueryStage::kIdle && position_stage_done_cb_) {
                    position_stage_done_cb_();
                }
            },
            "position_detail")) {
        return;
    }
    ++position_detail_token_;
    query_channel_.snapshot_query_generation();
    if (api_ == nullptr) {
        SPDLOG_WARN(
            "td position detail query skipped, fallback to aggregate lots | account={} "
            "error=\"trader api is null\"",
            account_id_);
        query_channel_.note_position_detail_query_done();
        finish_position_query_fallback(*position_detail_report_filter_, "api_null");
        return;
    }
    const int ret = query_channel_.send_position_detail_query();
    if (ret != 0) {
        SPDLOG_WARN(
            "td position detail query send failed, fallback to aggregate lots | account={} "
            "ret={}",
            account_id_, ret);
        query_channel_.note_position_detail_query_done();
        finish_position_query_fallback(*position_detail_report_filter_, "detail_query_send_failed");
        return;
    }
    cancel_position_detail_timeout_timer();
    const uint64_t gen = generation_;
    const uint64_t token = position_detail_token_;
    std::weak_ptr<void> weak = alive_token_;
    position_detail_timeout_timer_id_ =
        timer_queue_.schedule_after(kPositionDetailQueryTimeout, [this, weak, gen, token]() {
            if (weak.expired()) return;
            if (gen != generation_) return;
            position_detail_timeout_timer_id_ = 0;
            if (token != position_detail_token_) return;
            if (position_query_stage_ != PositionQueryStage::kDetail) return;
            if (state_machine_.state() != TdState::LoadingInstruments ||
                finalizer_.phase() != Phase::kQueryPosition) {
                return;
            }
            on_position_detail_timeout();
        });
}

void PositionBook::cancel_position_detail_timeout_timer() {
    if (position_detail_timeout_timer_id_ != 0) {
        timer_queue_.cancel(position_detail_timeout_timer_id_);
        position_detail_timeout_timer_id_ = 0;
    }
}

void PositionBook::finish_position_query_fallback(const ReportFilter& report_filter,
                                                  std::string_view log_reason) {
    if (position_query_stage_ != PositionQueryStage::kDetail) return;
    SPDLOG_WARN(
        "td position detail unavailable, fallback to aggregate lots | account={} error=\"{}\"",
        account_id_, log_reason);
    cancel_position_detail_timeout_timer();
    ++position_detail_token_;
    query_channel_.note_position_detail_query_done();
    position_detail_rows_.clear();
    position_detail_lots_.clear();
    position_query_ok_ = true;
    if (!position_rebuild_consumed_) {
        position_rebuild_consumed_ = true;
        apply_position_query(report_filter);
    }
    position_query_stage_ = PositionQueryStage::kIdle;
    position_detail_report_filter_ = nullptr;
    if (finalizer_.phase() == Phase::kQueryPosition) {
        finalizer_.on_position_done();
    }
}

void PositionBook::on_position_detail_timeout() {
    if (position_query_stage_ != PositionQueryStage::kDetail ||
        finalizer_.phase() != Phase::kQueryPosition ||
        state_machine_.state() != TdState::LoadingInstruments) {
        return;
    }
    SPDLOG_WARN(
        "td qry position detail timeout, fallback to aggregate lots | account={} timeout_s={}",
        account_id_,
        std::chrono::duration_cast<std::chrono::seconds>(kPositionDetailQueryTimeout).count());
    if (position_detail_report_filter_ == nullptr) {
        return;
    }
    finish_position_query_fallback(*position_detail_report_filter_, "detail_query_timeout");
    if (position_stage_done_cb_) {
        position_stage_done_cb_();
    }
}

void PositionBook::expire_detail_query_timeout_for_test() { on_position_detail_timeout(); }

std::unordered_map<PositionBook::PositionQueryKey,
                   PositionSideLots,
                   PositionBook::PositionQueryKeyHash>
PositionBook::reconcile_position_detail() {
    using Key = PositionQueryKey;
    std::unordered_map<Key, std::vector<const PositionDetailRow*>, PositionQueryKeyHash> by_key;
    std::unordered_set<std::string> seen_keys;
    for (const auto& row : position_detail_rows_) {
        if (row.volume <= 0) continue;
        if (is_spread_instrument(row.instrument_id)) {
            SPDLOG_DEBUG(
                "td position detail spread row skipped | account={} instrument={} volume={}",
                account_id_, row.instrument_id, row.volume);
            continue;
        }
        std::string row_key = row.instrument_id;
        row_key.push_back('|');
        row_key += std::to_string(static_cast<int>(row.direction));
        row_key.push_back('|');
        row_key += std::to_string(row.open_date);
        row_key.push_back('|');
        row_key += row.trade_id;
        row_key.push_back('|');
        row_key.push_back(row.hedge_flag);
        row_key.push_back('|');
        row_key.push_back(row.trade_type);
        if (!seen_keys.insert(std::move(row_key)).second) {
            SPDLOG_WARN(
                "td position detail duplicate row, fallback to aggregate lots | account={} "
                "instrument={} direction={} open_date={} trade_id={} error=\"duplicate_key\"",
                account_id_, row.instrument_id, static_cast<int>(row.direction), row.open_date,
                row.trade_id);
            return {};
        }
        by_key[Key{row.instrument_id, row.direction}].push_back(&row);
    }
    std::unordered_map<Key, PositionSideLots, PositionQueryKeyHash> result;
    if (by_key.empty() && !position_query_agg_.empty()) {
        SPDLOG_WARN(
            "td position detail empty, fallback to aggregate lots | account={} positions={}",
            account_id_, position_query_agg_.size());
        return result;
    }
    const auto bucket_prices = [](const PositionQueryBucket& bucket, double volume_multiple) {
        PositionPricePair prices;
        if (bucket.volume > 0 && volume_multiple > 0.0) {
            const double denominator = static_cast<double>(bucket.volume) * volume_multiple;
            prices.position_price = bucket.position_cost / denominator;
            prices.open_price = bucket.open_cost / denominator;
        }
        return prices;
    };
    const auto bucket_prices_valid = [](const PositionPricePair& p, int64_t volume) {
        if (volume <= 0) return true;
        return std::isfinite(p.position_price) && std::isfinite(p.open_price) &&
               p.position_price > 0.0 && p.open_price > 0.0;
    };
    const auto average_open_price = [](const std::vector<const PositionDetailRow*>& rows) {
        double total = 0.0;
        int64_t volume = 0;
        for (const auto* r : rows) {
            total += r->open_price * static_cast<double>(r->volume);
            volume += r->volume;
        }
        return volume > 0 ? total / static_cast<double>(volume) : 0.0;
    };
    const auto row_less = [](const PositionDetailRow* a, const PositionDetailRow* b) {
        if (a->open_date != b->open_date) return a->open_date < b->open_date;
        const int cmp = compare_trade_id(a->trade_id, b->trade_id);
        if (cmp != 0) return cmp < 0;
        return a->arrival_order < b->arrival_order;
    };
    for (const auto& [key, agg] : position_query_agg_) {
        if (agg.volume <= 0) continue;
        const auto it = by_key.find(key);
        if (it == by_key.end()) {
            SPDLOG_WARN(
                "td position detail missing, fallback to aggregate lots | account={} "
                "instrument={} direction={} volume={} error=\"detail_missing\"",
                account_id_, key.instrument_id, static_cast<int>(key.direction), agg.volume);
            continue;
        }
        std::vector<const PositionDetailRow*> today_rows;
        std::vector<const PositionDetailRow*> yd_rows;
        int64_t today_volume = 0;
        int64_t yd_volume = 0;
        for (const auto* r : it->second) {
            if (trading_day_ > 0 && r->open_date == trading_day_) {
                today_rows.push_back(r);
                today_volume += r->volume;
            } else {
                yd_rows.push_back(r);
                yd_volume += r->volume;
            }
        }
        if (today_volume != agg.today.volume || yd_volume != agg.yd_bucket.volume) {
            SPDLOG_WARN(
                "td position detail volume mismatch, fallback to aggregate lots | account={} "
                "instrument={} direction={} today_volume={} yd_volume={} agg_today={} "
                "agg_yd={} error=\"volume_mismatch\"",
                account_id_, key.instrument_id, static_cast<int>(key.direction), today_volume,
                yd_volume, agg.today.volume, agg.yd_bucket.volume);
            continue;
        }
        const PositionPricePair today_prices = bucket_prices(agg.today, agg.volume_multiple);
        const PositionPricePair yd_prices = bucket_prices(agg.yd_bucket, agg.volume_multiple);
        if (!bucket_prices_valid(today_prices, agg.today.volume) ||
            !bucket_prices_valid(yd_prices, agg.yd_bucket.volume)) {
            SPDLOG_WARN(
                "td position detail aggregate prices unavailable, fallback to aggregate lots | "
                "account={} instrument={} direction={} error=\"aggregate_price_zero\"",
                account_id_, key.instrument_id, static_cast<int>(key.direction));
            continue;
        }
        const double today_avg = average_open_price(today_rows);
        const double yd_avg = average_open_price(yd_rows);
        if (today_volume > 0 && (!prices_close(today_avg, today_prices.open_price) ||
                                 !prices_close(today_avg, today_prices.position_price))) {
            SPDLOG_WARN(
                "td position detail open cost mismatch, fallback to aggregate lots | account={} "
                "instrument={} direction={} bucket=today detail_avg={} agg_open={} "
                "agg_position={} error=\"open_cost_mismatch\"",
                account_id_, key.instrument_id, static_cast<int>(key.direction), today_avg,
                today_prices.open_price, today_prices.position_price);
            continue;
        }
        if (yd_volume > 0 && !prices_close(yd_avg, yd_prices.open_price)) {
            SPDLOG_WARN(
                "td position detail open cost mismatch, fallback to aggregate lots | account={} "
                "instrument={} direction={} bucket=yd detail_avg={} agg_open={} "
                "error=\"open_cost_mismatch\"",
                account_id_, key.instrument_id, static_cast<int>(key.direction), yd_avg,
                yd_prices.open_price);
            continue;
        }
        std::sort(today_rows.begin(), today_rows.end(), row_less);
        std::sort(yd_rows.begin(), yd_rows.end(), row_less);
        PositionSideLots lots;
        for (const auto* r : yd_rows) {
            lots.yd.push_back(PositionOpenLot{r->volume, r->open_price, yd_prices.position_price});
        }
        for (const auto* r : today_rows) {
            lots.today.push_back(PositionOpenLot{r->volume, r->open_price, r->open_price});
        }
        result.emplace(key, std::move(lots));
    }
    for (const auto& [key, rows] : by_key) {
        if (position_query_agg_.contains(key)) continue;
        SPDLOG_WARN(
            "td position detail without aggregate row ignored | account={} instrument={} "
            "direction={} rows={} error=\"orphan_detail\"",
            account_id_, key.instrument_id, static_cast<int>(key.direction), rows.size());
    }
    return result;
}

bool PositionBook::handle_detail_response(const OnRspQryInvestorPositionDetailField& f,
                                          const ReportFilter& report_filter) {
    if (!query_channel_.query_generation_current() ||
        f.request_id != query_channel_.position_detail_request_id()) {
        return false;
    }
    if (position_query_stage_ != PositionQueryStage::kDetail) return false;
    if (finalizer_.position_failed() || finalizer_.phase() != Phase::kQueryPosition) return false;
    if (f.investor_position_detail) {
        const auto& d = *f.investor_position_detail;
        const auto mark_unusable = [&](std::string_view reason) {
            if (position_detail_unusable_) return;
            position_detail_unusable_ = true;
            SPDLOG_WARN(
                "td position detail row unusable, fallback to aggregate lots | account={} "
                "instrument={} error=\"{}\"",
                account_id_, trim_ctp_field(d.InstrumentID), reason);
        };
        const int64_t volume = static_cast<int64_t>(d.Volume);
        if (volume < 0) {
            mark_unusable("negative_volume");
        } else if (volume > 0) {
            const std::string instrument_id = trim_ctp_field(d.InstrumentID);
            const std::string trade_id = trim_ctp_field(d.TradeID);
            const std::string open_date_text = trim_ctp_field(d.OpenDate);
            const int32_t open_date = parse_ctp_date(open_date_text.c_str());
            const std::string trading_day_text = trim_ctp_field(d.TradingDay);
            if (instrument_id.empty()) {
                mark_unusable("empty_instrument");
            } else if (trade_id.empty()) {
                mark_unusable("empty_trade_id");
            } else if (trading_day_ <= 0 || open_date == DZ_DATE_NA || open_date > trading_day_) {
                mark_unusable("invalid_open_date");
            } else {
                bool row_ok = true;
                if (!trading_day_text.empty()) {
                    const int32_t detail_trading_day = parse_ctp_date(trading_day_text.c_str());
                    if (detail_trading_day != DZ_DATE_NA && detail_trading_day != trading_day_) {
                        mark_unusable("trading_day_mismatch");
                        row_ok = false;
                    }
                }
                if (row_ok && (!std::isfinite(d.OpenPrice) || d.OpenPrice <= 0.0)) {
                    mark_unusable("invalid_open_price");
                    row_ok = false;
                }
                if (row_ok) {
                    DzDirection direction = DZ_DIRECTION_UNKNOWN;
                    if (d.Direction == THOST_FTDC_D_Buy) {
                        direction = DZ_DIRECTION_LONG;
                    } else if (d.Direction == THOST_FTDC_D_Sell) {
                        direction = DZ_DIRECTION_SHORT;
                    }
                    if (direction == DZ_DIRECTION_UNKNOWN) {
                        mark_unusable("unknown_direction");
                    } else {
                        PositionDetailRow row;
                        row.instrument_id = instrument_id;
                        row.exchange_id = trim_ctp_field(d.ExchangeID);
                        row.direction = static_cast<int8_t>(direction);
                        row.open_date = open_date;
                        row.trade_id = trade_id;
                        row.hedge_flag = d.HedgeFlag;
                        row.trade_type = d.TradeType;
                        row.volume = volume;
                        row.open_price = d.OpenPrice;
                        row.arrival_order = position_detail_rows_.size();
                        position_detail_rows_.push_back(std::move(row));
                    }
                }
            }
        }
    }
    const bool error_chunk = f.rsp_info && f.rsp_info->ErrorID != 0;
    if (error_chunk) {
        const int error_id = f.rsp_info->ErrorID;
        const std::string error_msg = dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg);
        position_detail_error_sticky_ = true;
        SPDLOG_ERROR(
            "td qry position detail error chunk | account={} error_id={} is_last={} "
            "error=\"{}\"",
            account_id_, error_id, f.is_last, error_msg);
    }
    if (!f.is_last) return false;
    cancel_position_detail_timeout_timer();
    ++position_detail_token_;
    query_channel_.note_position_detail_query_done();
    if (position_detail_error_sticky_ || position_detail_unusable_) {
        const char* reason =
            position_detail_error_sticky_ ? "detail_query_error" : "detail_rows_unusable";
        finish_position_query_fallback(report_filter, reason);
        return position_query_stage_ == PositionQueryStage::kIdle;
    }
    position_detail_lots_ = reconcile_position_detail();
    position_query_ok_ = true;
    if (!position_rebuild_consumed_) {
        position_rebuild_consumed_ = true;
        apply_position_query(report_filter);
    }
    position_detail_lots_.clear();
    position_detail_rows_.clear();
    position_query_stage_ = PositionQueryStage::kIdle;
    position_detail_report_filter_ = nullptr;
    if (finalizer_.phase() == Phase::kQueryPosition) {
        finalizer_.on_position_done();
        return true;
    }
    return false;
}

void PositionBook::req_qry_investor_position() {
    // 登录 / 重连后的基准查询起点: 重置重试预算, 开始首次尝试 (ADR 0049 决策 3).
    cancel_position_query_retry_timer();
    cancel_position_query_timeout_timer();
    cancel_position_detail_timeout_timer();
    position_query_stage_ = PositionQueryStage::kIdle;
    position_detail_rows_.clear();
    position_detail_lots_.clear();
    position_detail_report_filter_ = nullptr;
    position_detail_error_sticky_ = false;
    position_detail_unusable_ = false;
    position_query_retries_ = 0;
    req_qry_investor_position_once();
}

void PositionBook::req_qry_investor_position_once() {
    // ADR 0055: 查询通道闸门（不足最小间隔时延后到合法时刻再发）。
    if (query_channel_.defer_query_if_pacer_busy(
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
    query_channel_.snapshot_query_generation();
    position_query_agg_.clear();
    position_query_group_.clear();
    position_rebuild_consumed_ = false;
    position_query_unknown_direction_ = false;
    // #790: 粘滞错误按「本轮尝试」清零 —— 上一轮失败的残影不得让这一轮凭干净响应通过。
    position_query_error_sticky_ = false;
    position_query_error_id_ = 0;
    position_query_error_message_.clear();
    position_query_stage_ = PositionQueryStage::kAggregate;
    position_detail_rows_.clear();
    position_detail_lots_.clear();
    position_detail_report_filter_ = nullptr;
    position_detail_error_sticky_ = false;
    position_detail_unusable_ = false;
    cancel_position_detail_timeout_timer();
    position_query_in_flight_ = true;
    // 交易接口缺失 = 环境异常（登录链必有 api_）。
    if (api_ == nullptr) {
        on_position_query_attempt_failed(TdFailureCode::PositionRejected, "交易接口未就绪",
                                         "trader api is null");
        return;
    }
    // 发送与流控 / 在途号经查询通道（#977）；重试与超时状态仍在本组件（#976）。
    int ret = query_channel_.send_position_query();
    if (ret != 0) {
        // -1 / -2 / -3 都算一次失败; -3 流控同样计入重试预算 (ADR 0049 决策 3).
        on_position_query_attempt_failed(TdFailureCode::PositionRejected,
                                         std::format("发送持仓查询请求失败（ret={}）", ret),
                                         std::format("ReqQryInvestorPosition ret={}", ret));
        return;
    }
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
    query_channel_.note_position_query_done();
    cancel_position_query_timeout_timer();
    cancel_position_detail_timeout_timer();
    position_query_stage_ = PositionQueryStage::kIdle;
    position_detail_rows_.clear();
    position_detail_lots_.clear();
    position_detail_report_filter_ = nullptr;
    position_detail_error_sticky_ = false;
    position_detail_unusable_ = false;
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
    if (position_query_stage_ == PositionQueryStage::kDetail &&
        finalizer_.phase() == Phase::kQueryPosition &&
        query_channel_.position_detail_request_id() != 0 &&
        ctp_request_id == query_channel_.position_detail_request_id()) {
        SPDLOG_WARN(
            "td qry position detail error response, fallback to aggregate lots | account={} "
            "error_id={} error=\"{}\"",
            account_id_, error_id, error_msg);
        if (position_detail_report_filter_ != nullptr) {
            finish_position_query_fallback(*position_detail_report_filter_,
                                           "detail_query_rejected");
            if (position_stage_done_cb_) {
                position_stage_done_cb_();
            }
        }
        return;
    }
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
    cancel_position_detail_timeout_timer();
    position_query_stage_ = PositionQueryStage::kIdle;
    position_detail_rows_.clear();
    position_detail_lots_.clear();
    position_detail_report_filter_ = nullptr;
    position_detail_error_sticky_ = false;
    position_detail_unusable_ = false;
}

void PositionBook::on_disconnect() {
    position_baseline_ready_ = false;
    position_query_in_flight_ = false;
    position_query_stage_ = PositionQueryStage::kIdle;
    position_detail_rows_.clear();
    position_detail_lots_.clear();
    position_detail_report_filter_ = nullptr;
    cancel_position_detail_timeout_timer();
}

void PositionBook::on_front_disconnected() {
    position_query_group_.clear();
    position_rebuild_consumed_ = false;
    position_query_ok_ = false;
    position_query_retries_ = 0;
    position_baseline_ready_ = false;
    position_query_in_flight_ = false;
    position_query_stage_ = PositionQueryStage::kIdle;
    position_detail_rows_.clear();
    position_detail_lots_.clear();
    position_detail_report_filter_ = nullptr;
    cancel_position_detail_timeout_timer();
    // 清空持仓 map, 重连后主动查询重建 (设计 §6)
    holdings_.clear();
}

void PositionBook::cancel_query_timers() {
    cancel_position_query_retry_timer();
    cancel_position_query_timeout_timer();
    cancel_position_detail_timeout_timer();
}

}  // namespace dztrader::ctp
