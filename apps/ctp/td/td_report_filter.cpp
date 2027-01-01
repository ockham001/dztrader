#include "td/td_report_filter.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "td/td_account_session_pure.h"  // normalize_order_ref（与 OrderRefMap 共享实现）
#include "td/td_parent_order.h"          // aggregate_parent_status（父单聚合转移函数）

namespace dztrader::ctp {

namespace {

/// 空 `order_ref` 的 leg 键前缀。加前缀的理由：`parent_key` 用 `order_id` 十进制串，
/// 若某条外部单的 `order_ref` 恰好等于另一个父单的 `order_id`（都是纯数字），两套键会互撞
/// —— 一次 `kSkip` 就会吞掉一条真实回报。
constexpr char kParentKeyPrefix[] = "p:";
constexpr char kLegKeyPrefix[] = "l:";

/// 定长字符数组的安全拷贝（截断到 N-1 并置 NUL），与 `td_day_load.cpp` 的同名工具同语义。
/// 本文件不 include 那个 .cpp 的匿名工具，故自带一份最小的——它是纯机械拷贝，不含业务规则。
template <std::size_t N>
void copy_into(char (&dest)[N], const std::string& src) noexcept {
    const std::size_t n = std::min(src.size(), N - 1);
    src.copy(dest, n);
    dest[n] = '\0';
}

/// 一条父单聚合行的时间戳推进：取「聚合行的 update_time 与 leg 的 update_time 的较大者」。
/// 父单的 `update_time` 语义 = 该父单最近一次状态变化时刻（契约 td-data-sync §3），
/// 必须随任一条 leg 推进，否则重放过滤器会认为父单没有新事实。
void advance_update_time(OrderRecord& row, const OrderRecord& leg) noexcept {
    if (leg.update_time > row.update_time) {
        row.update_time = leg.update_time;
    }
    if (leg.insert_time > 0 && (row.insert_time == 0 || leg.insert_time < row.insert_time)) {
        // 父单的 insert_time = 最早那条 leg 的建仓时刻（父单「诞生」于第一条 leg）。
        row.insert_time = leg.insert_time;
    }
}

}  // namespace

ReportFilter::ReportFilter(std::string account_id)
    : account_id_(std::move(account_id)) {}

std::string ReportFilter::normalize_order_ref(const std::string& order_ref) {
    // 复用 `OrderRefMap` 的同一实现（`td_account_session_pure.h` 的自由函数）：本票的核心收敛
    // 动作之一就是消除重复实现，这里再自带一份必然与它漂移（一份补零、一份 stoll 重排）。
    return ctp::normalize_order_ref(order_ref);
}

std::string ReportFilter::leg_key(int64_t order_id, const std::string& order_ref) {
    const std::string normalized = normalize_order_ref(order_ref);
    if (normalized.empty()) {
        // 空 order_ref：没有 leg 身份，退化为父单粒度（能表达的最细粒度，不凭空造键）。
        // `accept_leg_report` 建空 ref 槽时登记该键，使空 ref 回报能参与去重。
        return std::string(kParentKeyPrefix) + std::to_string(order_id);
    }
    // **leg 键必须带父单 id**：CTP 只要求 `OrderRef` 在**一个会话内**唯一，而 `order_id` 是
    // 全局唯一且跨会话稳定的父单标识。只用 order_ref 作全局键会让「历史行 + 新会话」的
    // 同号 ref 互相覆盖（外部单尤其容易），一次 kSkip 就吞掉一条真实回报。
    return std::string(kLegKeyPrefix) + std::to_string(order_id) + ":" + normalized;
}

bool ReportFilter::same_order_fields(const OrderRecord& a, const OrderRecord& b) noexcept {
    return a.update_time == b.update_time && a.base.volume_traded == b.base.volume_traded &&
           a.volume_canceled == b.volume_canceled && a.base.status == b.base.status;
}

ReportFilter ReportFilter::load(const std::vector<OrderRecord>& orders,
                                const std::vector<TradeRecord>& trades) {
    ReportFilter f{""};
    for (const auto& o : orders) {
        // 装载行**本身已经是父单聚合行**（`orders` 表每父单一行，ADR 0067 决策 1/2）。
        // 因此不能走 `accept_leg_report` 再聚合一次：那会拿「这一行」当唯一 leg 去算，
        // 把已落库的 `PART_TRADED` 之类重新推导成别的状态（例如把「1 个 leg 报 ALL_TRADED
        // 但父单量更大」推成 `PART_TRADED_CANCELLED`），重启后同一业务记录的对比集立刻不等
        // → 首条重放回报被误判成 kForward → 重复计数/重复推帧。
        //
        // 正确做法：聚合行**原样是基准**；leg 槽按 `orders.ext.legs` 数组逐 leg 重建
        // （#583 / ADR 0067 决策 4）—— 撤单定位与冻结重建都要按 leg 建，只重建主 leg 会
        // 让 N-1 个 leg 在重启后既撤不掉、也不占冻结（可用量虚高 → 超平）。没有数组的老行
        // （单 leg 父单 / 老版本写端）回落到单值 `order_ref`，行为与 #553 一致。
        ParentEntry& parent = f.upsert_parent(o.base.order_id);
        parent.row = o;
        if (!o.legs.empty()) {
            for (const OrderLegRecord& leg_ext : o.legs) {
                // 数组元素里的 effect 永远是真实开平；AUTO 视为损坏数据，回落父单语义。
                f.add_leg_slot(parent, std::string(leg_ext.order_ref),
                               static_cast<dztrader::PositionEffect>(leg_ext.position_effect) ==
                                       dztrader::PositionEffect::Auto
                                   ? o.base.position_effect
                                   : static_cast<dztrader::PositionEffect>(leg_ext.position_effect),
                               leg_ext.volume, leg_row_from_ext(o, leg_ext),
                               /*has_report=*/true);
            }
            // 防御（写端损坏 / 混版残留）：主 leg 的单值 `order_ref` 若不在数组里，补一个
            // 主 leg 槽，否则主 leg 的重放回报会走「新 leg」路径、聚合会少算一个 leg。
            if (!normalize_order_ref(std::string(o.order_ref)).empty() &&
                find_leg_slot(parent, normalize_order_ref(std::string(o.order_ref))) == nullptr) {
                f.add_leg_slot(parent, std::string(o.order_ref), o.leg_effect(), o.base.volume, o,
                               /*has_report=*/true);
            }
        } else {
            // 单值键路径（老版本写端的行 / 单 leg 父单）：主 leg 槽 = 聚合行本身。
            f.add_leg_slot(parent, std::string(o.order_ref), o.leg_effect(), o.base.volume, o,
                           /*has_report=*/true);
        }
        f.note_latest_parent(parent.row);
    }
    for (const auto& t : trades) {
        f.accept_trade(t);
    }
    return f;
}

OrderRecord ReportFilter::leg_row_from_ext(const OrderRecord& parent, const OrderLegRecord& leg) {
    // 骨架取父单聚合行（account/date/instrument/exchange/direction/price_type/父单开平语义
    // 都是父单级事实）；leg 级字段一律取数组元素。
    OrderRecord row{};
    row.base = parent.base;
    copy_into(row.order_ref, std::string(leg.order_ref));
    copy_into(row.external_order_id, std::string(leg.external_order_id));
    // `base.position_effect` 保持父单语义（AUTO 父单对外仍是 AUTO）；leg 的真实开平放进
    // `leg_position_effect`，消费方（冻结重建）用 `leg_effect()` 取真实值。
    row.leg_position_effect = leg.position_effect;
    row.base.volume = leg.volume;
    row.base.volume_traded = leg.volume_traded;
    row.base.status = static_cast<dztrader::OrderStatus>(leg.status);
    row.base.time = dztrader::Time{static_cast<int32_t>(leg.time)};
    // 聚合行的派生列不属于 leg 事实：均价归父单（`OrderTradeAvgTracker` 重建），
    // seq 由调用方分配。
    row.base.avg_price = 0.0;
    row.base.seq = 0;
    row.volume_canceled = leg.volume_canceled;
    row.insert_time = leg.insert_time;
    row.update_time = leg.update_time;
    return row;
}

void ReportFilter::add_leg_slot(ParentEntry& parent,
                                const std::string& order_ref,
                                dztrader::PositionEffect position_effect,
                                int32_t planned_volume,
                                const OrderRecord& report,
                                bool has_report) {
    LegSlot slot;
    slot.order_ref = normalize_order_ref(order_ref);
    if (slot.order_ref.empty()) {
        // 装载路径对空 ref 保持既有口径：不建槽、不登记 `p:<order_id>` 去重键（装载基准里
        // 空 ref 的重放仍走 kForward）。实时回报路径的空 ref 槽由 `accept_leg_report` 建在
        // 当前进程内并参与去重；装载不重建该退化槽，避免重启后多出撤不掉（`active_leg_refs`
        // 跳过空 ref）的幽灵 leg。三条装载路径因此口径一致。
        return;
    }
    slot.position_effect = position_effect;
    slot.planned_volume = planned_volume;
    slot.report = report;
    slot.has_report = has_report;
    leg_to_parent_[leg_key(parent.row.base.order_id, slot.order_ref)] = parent.row.base.order_id;
    parent.legs.push_back(std::move(slot));
}

std::vector<OrderLegRecord> ReportFilter::detach_legs(const ParentEntry& parent) {
    return parent.row.legs;
}

void ReportFilter::reattach_legs(ParentEntry& parent, std::vector<OrderLegRecord> legs) {
    // 只有在 leg 槽存在时才有意义：没有槽 = 没有可复算的明细，保持整行覆盖后的空数组。
    if (!parent.legs.empty()) {
        parent.row.legs = std::move(legs);
    }
}

bool ReportFilter::leg_slot_terminal(const LegSlot& slot) noexcept {
    return slot.has_report && is_terminal_order_status(slot.report.base.status);
}

ReportFilter::ParentEntry& ReportFilter::upsert_parent(int64_t order_id) {
    auto it = parents_.find(order_id);
    if (it == parents_.end()) {
        ParentEntry entry;
        entry.row.base.order_id = order_id;
        it = parents_.emplace(order_id, std::move(entry)).first;
    }
    return it->second;
}

ReportFilter::LegSlot* ReportFilter::find_leg_slot(ParentEntry& parent, const std::string& ref) {
    auto it = std::find_if(parent.legs.begin(), parent.legs.end(),
                           [&ref](const LegSlot& slot) { return slot.order_ref == ref; });
    return it == parent.legs.end() ? nullptr : &*it;
}

const ReportFilter::LegSlot* ReportFilter::find_leg_slot(const ParentEntry& parent,
                                                         const std::string& ref) {
    auto it = std::find_if(parent.legs.begin(), parent.legs.end(),
                           [&ref](const LegSlot& slot) { return slot.order_ref == ref; });
    return it == parent.legs.end() ? nullptr : &*it;
}

void ReportFilter::seed_parent(const OrderRecord& parent) {
    const bool is_new_parent = parents_.find(parent.base.order_id) == parents_.end();
    ParentEntry& entry = upsert_parent(parent.base.order_id);
    if (is_new_parent) {
        // 新父单：骨架取 seed，聚合列从零开始（后续 `refresh_parent_aggregate` 只从 leg 事实
        // 重建）；status 取 seed 的初始状态、leg 明细为空。
        entry.row = parent;
        entry.row.base.volume_traded = 0;
        entry.row.base.seq = 0;
        entry.row.base.avg_price = 0.0;
        entry.row.update_time = 0;
        entry.row.insert_time = 0;
        entry.row.volume_canceled = 0;
        return;
    }
    // 已存在父单重 seed（重连重发同一父单、已回报或本地拒单父单重新登记）：只覆盖骨架，
    // 保留全部聚合与回报派生事实。整行覆盖会把已经聚合出来的进度、主 leg 定位、错误与
    // 时间等事实清掉——即使父单还没有 leg 槽（如本地拒单父单）也不能把 status/volume_traded
    // 冲掉。
    const dztrader::OrderStatus kept_status = entry.row.base.status;
    const dztrader::Volume kept_traded = entry.row.base.volume_traded;
    const uint64_t kept_seq = entry.row.base.seq;
    const double kept_avg = entry.row.base.avg_price;
    const int64_t kept_update_time = entry.row.update_time;
    const int64_t kept_insert_time = entry.row.insert_time;
    const std::int32_t kept_canceled = entry.row.volume_canceled;
    const dztrader::Time kept_time = entry.row.base.time;
    const std::string kept_order_ref(entry.row.order_ref);
    const std::string kept_external_order_id(entry.row.external_order_id);
    const std::int32_t kept_front_id = entry.row.front_id;
    const std::int32_t kept_session_id = entry.row.session_id;
    const std::int8_t kept_leg_position_effect = entry.row.leg_position_effect;
    const std::int32_t kept_error_id = entry.row.error_id;
    const std::string kept_error_msg(entry.row.error_msg);
    const std::string kept_remark(entry.row.base.remark);
    std::vector<OrderLegRecord> kept_legs = detach_legs(entry);

    entry.row = parent;
    // 父单 `volume` 是**原始委托量**（ADR 0067 决策 2），seed 时就是权威值，后续 leg 量不覆盖它。
    entry.row.base.status = kept_status;
    entry.row.base.volume_traded = kept_traded;
    entry.row.base.seq = kept_seq;
    entry.row.base.avg_price = kept_avg;
    entry.row.update_time = kept_update_time;
    entry.row.insert_time = kept_insert_time;
    entry.row.volume_canceled = kept_canceled;
    entry.row.base.time = kept_time;
    copy_into(entry.row.order_ref, kept_order_ref);
    copy_into(entry.row.external_order_id, kept_external_order_id);
    entry.row.front_id = kept_front_id;
    entry.row.session_id = kept_session_id;
    entry.row.leg_position_effect = kept_leg_position_effect;
    entry.row.error_id = kept_error_id;
    copy_into(entry.row.error_msg, kept_error_msg);
    copy_into(entry.row.base.remark, kept_remark);
    reattach_legs(entry, std::move(kept_legs));
}

void ReportFilter::add_planned_leg(int64_t order_id, const PlannedLeg& leg) {
    ParentEntry& entry = upsert_parent(order_id);
    const std::string normalized_ref = normalize_order_ref(leg.order_ref);
    if (normalized_ref.empty()) {
        // 无 order_ref 的计划 leg 无法作为去重键：不建槽（回报到达时按父单键退化处理）。
        // 生产路径不会出现（place_order 恒分配 12 位 order_ref）。
        return;
    }
    if (LegSlot* existing = find_leg_slot(entry, normalized_ref); existing != nullptr) {
        // 幂等：重连后重发同一 leg 时只更新静态事实。
        existing->position_effect = leg.position_effect;
        existing->planned_volume = leg.volume;
        return;
    }
    LegSlot slot;
    slot.order_ref = normalized_ref;
    slot.position_effect = leg.position_effect;
    slot.planned_volume = leg.volume;
    leg_to_parent_[leg_key(order_id, normalized_ref)] = order_id;
    entry.legs.push_back(std::move(slot));
    // 计划集变化后聚合可能改变（例如原本「唯一 leg 已终态」的父单又加了一个 leg）。
    refresh_parent_aggregate(entry);
}

void ReportFilter::drop_planned_leg(int64_t order_id, const std::string& order_ref) {
    auto it = parents_.find(order_id);
    if (it == parents_.end() || order_ref.empty()) {
        return;
    }
    ParentEntry& entry = it->second;
    const std::string normalized_ref = normalize_order_ref(order_ref);
    auto slot_it = std::find_if(
        entry.legs.begin(), entry.legs.end(),
        [&normalized_ref](const LegSlot& slot) { return slot.order_ref == normalized_ref; });
    if (slot_it == entry.legs.end()) {
        return;
    }
    // 已收到回报的 leg 不能按「发单失败」撤销 —— 它已经真实存在于柜台。发单失败路径只会在
    // 回报到达之前调用本函数；到达之后仍调用说明调用方逻辑有误，此时保留 leg 更安全
    // （丢掉它会让父单聚合少算一个真实 leg，提前进终态并释放冻结）。
    if (slot_it->has_report) {
        return;
    }
    leg_to_parent_.erase(leg_key(order_id, normalized_ref));
    entry.legs.erase(slot_it);
    refresh_parent_aggregate(entry);
}

ReportFilter::Verdict ReportFilter::check_order(const OrderRecord& rec, bool* outdated_warn) const {
    if (outdated_warn) {
        *outdated_warn = false;
    }
    const std::string key = leg_key(rec.base.order_id, std::string(rec.order_ref));
    const auto key_it = leg_to_parent_.find(key);
    if (key_it == leg_to_parent_.end()) {
        return Verdict::kForward;  // 该 leg 不在基准 → 新 leg 转发
    }
    const auto parent_it = parents_.find(key_it->second);
    if (parent_it == parents_.end()) {
        return Verdict::kForward;
    }
    const LegSlot* slot =
        find_leg_slot(parent_it->second, normalize_order_ref(std::string(rec.order_ref)));
    if (slot == nullptr || !slot->has_report) {
        // 计划中但尚未回报的 leg：本次报告就是该 leg 的首条事实，必须转发。
        // 这里**不能**退化成父单聚合行去比对 —— 父单行的字段是 N 个 leg 的聚合结果，
        // 拿它跟单 leg 的回报比永远不等，会把每条首报都判成「需转发」（无去重作用）。
        return Verdict::kForward;
    }
    const OrderRecord& base = slot->report;
    if (same_order_fields(rec, base)) {
        return Verdict::kSkip;
    }
    // 过期防御**只在同一 leg 内**成立（ADR 0067 决策 9）：跨 leg 的 update_time 回退是正常的
    // —— 后发 leg 的柜台时间可以早于先发 leg。拿它做判据会吞掉真实回报。
    if (rec.update_time < base.update_time) {
        if (outdated_warn) {
            *outdated_warn = true;
        }
        return Verdict::kSkip;
    }
    return Verdict::kForward;  // update_time 相等或更新且字段不等 → 转发 (同秒翻转)
}

void ReportFilter::refresh_parent_aggregate(ParentEntry& parent) {
    // 转移函数的输入 = 全部 leg 状态 + leg 委托量 + **父单当前状态**（终态吸收的来源）。
    std::vector<ParentLegState> states;
    states.reserve(parent.legs.size());
    for (const LegSlot& slot : parent.legs) {
        ParentLegState state;
        state.volume = slot.planned_volume;
        if (slot.has_report) {
            state.status = slot.report.base.status;
            state.volume_traded = slot.report.base.volume_traded;
            // 回报的实发量优先于计划量：leg 被柜台部分接受时会给出更小（或更大）的量。
            // Σ委托量用**回报量**而非计划量，否则「柜台按 2 手发出、成交 2 手」会被计划量 3
            // 判成「部分成交后终止」。
            if (slot.report.base.volume > 0) {
                state.volume = slot.report.base.volume;
            }
        } else {
            // 计划中但尚未回报：按「提交中、零成交」参与聚合。这条是父单聚合的正确性关键——
            // 少了它，3 leg 里只回第 1 个且全成时父单会立刻 ALL_TRADED。
            state.status = dztrader::OrderStatus::Submitting;
            state.volume_traded = 0;
        }
        states.push_back(state);
    }
    parent.row.base.status = aggregate_parent_status(parent.row.base.status, states);
    parent.row.base.volume_traded = static_cast<dztrader::Volume>(sum_leg_volume_traded(states));

    // 父单行的**主 leg 柜台标识**（`order_ref` / `order_sys_id`，落 `orders.ext` 的既有单值键）。
    //
    // ADR 0067 决策 4 明文：「现有单值 `order_ref` / `order_sys_id` 键继续表示主 leg（向后兼容），
    // 新增数组键存全部 leg」。这两列**不是**可选的展示字段：
    // - 登录日装载 `rebuild_order_mappings` 靠 `order_ref` 重建 `OrderRefMap`；缺了它，重启后
    //   CTP 重放这些委托会被当成**外部单**、生成新 `order_id` 写第二行（#553 修过的缺陷回退）；
    // - 撤单 `CancelContext` 的方式 A（`order_sys_id`）与方式 B（`order_ref`）都从这两列恢复；
    //   两列皆空 = 重启后这些单**撤不掉**（本地失败，用户只看到「点了没反应」）。
    //
    // 取主 leg = 第一个已回报的 leg（`orders.ext.order_ref` 单值语义）。多 leg 的**全部**
    // 坐标同时写进下面的 `parent.row.legs` 数组（#583），单值键只表达主 leg。
    parent.row.order_ref[0] = '\0';
    parent.row.external_order_id[0] = '\0';
    // #810: 主 leg 的会话坐标同层落盘 —— 单 leg 父单不写 `ext.legs` 数组，会话维度只能靠
    // 这一对恢复；重启后 `OrderRefMap` 的键要有它才能分辨「同 OrderRef、不同会话」。
    parent.row.front_id = 0;
    parent.row.session_id = 0;
    for (const LegSlot& slot : parent.legs) {
        if (slot.has_report) {
            copy_into(parent.row.order_ref, std::string(slot.report.order_ref));
            copy_into(parent.row.external_order_id, std::string(slot.report.external_order_id));
            // 回报自带 (FrontID, SessionID)；柜台早期回报可能为 0（= 会话未知），
            // 此时保持 0，读端按「会话未知档」处理。
            parent.row.front_id = slot.report.front_id;
            parent.row.session_id = slot.report.session_id;
            break;
        }
    }

    // 父单行的 `leg_position_effect`（落 `orders.ext`，重启重建冻结要读）。
    //
    // 单 leg 父单（显式开平单与绝大多数 AUTO 单）下这条就是那个 leg 的真实开平，语义精确；
    // 多 leg 时一个标量装不下 N 个 leg 的开平 —— 此时取主 leg（`orders.ext.order_ref`
    // 单值键所指的那条，即第一个已回报的 leg）。**完整的 per-leg 开平在 `orders.ext.legs`
    // 数组中**（#583），本单值键只是老读端的兼容回落。
    parent.row.leg_position_effect = static_cast<int8_t>(dztrader::PositionEffect::Auto);
    for (const LegSlot& slot : parent.legs) {
        if (slot.has_report) {
            parent.row.leg_position_effect = static_cast<std::int8_t>(slot.report.leg_effect());
            break;
        }
    }

    // 撤单量 = Σ leg 已撤量（父单层级无独立撤单事实，全部来自 leg）；同时推进父单时间戳
    // 并补齐**报单时间**与拒单元数据。
    std::int32_t canceled = 0;
    bool time_set = false;
    for (const LegSlot& slot : parent.legs) {
        if (!slot.has_report) {
            continue;
        }
        canceled += slot.report.volume_canceled;
        advance_update_time(parent.row, slot.report);
        // 父单 `base.time` = **最早那条 leg 的报单时间**（父单诞生于第一条 leg）。
        // 不是可选的展示字段：`time` 参与 `td_order_sort_key`（契约 rest §2.9.6 的排序坐标）
        // 与前端 `formatTdTime`；留 0 会让所有委托的排序锚点相同（列表退化成按 order_id 排），
        // 并在 REST/WS 里显示 00:00:00。
        if (!time_set || slot.report.base.time < parent.row.base.time) {
            parent.row.base.time = slot.report.base.time;
            time_set = true;
        }
        // 拒单元数据是**父单级**事实（契约 rest §2.9.12：`error_id` 只落 `orders.ext`，
        // 前端无法从回报里区分本地拒单与柜台拒单）。聚合行必须带走它，否则柜台拒单的
        // 原始错误码/原因在落库链上永久丢失（改前直接 persist leg 行时是有值的）。
        if (slot.report.error_id != 0) {
            parent.row.error_id = slot.report.error_id;
            copy_into(parent.row.error_msg, std::string(slot.report.error_msg));
        }
        if (slot.report.base.remark[0] != '\0') {
            copy_into(parent.row.base.remark, std::string(slot.report.base.remark));
        }
    }
    parent.row.volume_canceled = canceled;

    // #583 / ADR 0067 决策 4：聚合行携带**全部 leg 明细**（写端落 `orders.ext.legs`，只在
    // 多 leg 时写；单 leg 父单的单值键已完整）。这是重启恢复的唯一数据来源 ——
    // 缺一个 leg，重启后它就撤不掉、不占冻结、重放时还会被当成外部单。
    parent.row.legs.clear();
    parent.row.legs.reserve(parent.legs.size());
    for (const LegSlot& slot : parent.legs) {
        OrderLegRecord leg{};
        copy_into(leg.order_ref, slot.order_ref);
        if (slot.has_report) {
            copy_into(leg.external_order_id, std::string(slot.report.external_order_id));
            // 存**真实开平**（不是父单语义）：重启后的冻结重建按 leg 开平判定。
            leg.position_effect = static_cast<int8_t>(slot.report.leg_effect());
            leg.status = static_cast<int8_t>(slot.report.base.status);
            // 回报的实发量优先（柜台可能部分接受），与聚合的 Σ leg 委托量同源。
            leg.volume =
                slot.report.base.volume > 0 ? slot.report.base.volume : slot.planned_volume;
            leg.volume_traded = slot.report.base.volume_traded;
            leg.volume_canceled = slot.report.volume_canceled;
            leg.time = slot.report.base.time.seconds_since_midnight();
            leg.insert_time = slot.report.insert_time;
            leg.update_time = slot.report.update_time;
            // #810: 该 leg 的柜台会话坐标（重启后映射键的会话维度来源）。
            leg.front_id = slot.report.front_id;
            leg.session_id = slot.report.session_id;
        } else {
            // 计划中但尚未回报：落 `SUBMITTING` + 计划量 —— 重启后它同样要占冻结、可撤
            // （方式 B 需要会话三元组；重启后三元组失效，但 CTP 重放很快会补上回报）。
            leg.position_effect = static_cast<int8_t>(slot.position_effect);
            leg.status = static_cast<int8_t>(dztrader::OrderStatus::Submitting);
            leg.volume = slot.planned_volume;
        }
        parent.row.legs.push_back(leg);
    }
}

const OrderRecord& ReportFilter::accept_leg_report(const OrderRecord& rec, uint64_t seq) {
    ParentEntry& parent = upsert_parent(rec.base.order_id);
    const std::string ref = normalize_order_ref(std::string(rec.order_ref));

    LegSlot* slot = find_leg_slot(parent, ref);
    if (slot == nullptr) {
        // 未登记过的 leg：外部单、重启后动态补上的 leg、或没有任何计划集的直接回报。
        // 动态建槽（计划量取回报量），这样它同样参与父单聚合与 active_orders。
        // 空 order_ref 退化为父单粒度（没有 leg 身份）：仍只建**一个**槽（空串匹配已有空 ref
        // 槽），否则同一父单的每条空 ref 回报都新建槽——父单聚合重复累计、去重也查不到基准。
        LegSlot created;
        created.order_ref = ref;
        created.position_effect = rec.leg_effect();
        created.planned_volume = rec.base.volume;
        parent.legs.push_back(std::move(created));
        slot = &parent.legs.back();
    }
    // 新建与复用都登记 leg->父单键：空 ref 时 `leg_key` 退化为 `p:<order_id>`（与既有语义
    // 一致），这样 `check_order` 能命中该槽的基准并参与字段比较 / update_time 回退防御。
    leg_to_parent_[leg_key(rec.base.order_id, ref)] = rec.base.order_id;
    slot->report = rec;
    slot->has_report = true;
    if (slot->planned_volume <= 0) {
        slot->planned_volume = rec.base.volume;
    }
    if (parent.row.base.volume <= 0) {
        // 未 seed 过的父单（外部单 / 重启后动态补上的 leg）：父单原始委托量未知，
        // 用该 leg 的量兜底。若后续还有别的 leg 到达，`seed_parent` 会给出权威值；
        // 这里不能留 0 —— 0 量父单在契约里是非法行（`volume` 是原始委托量）。
        parent.row.base.volume = rec.base.volume;
    }
    // 聚合行的骨架字段（路由/展示）取自**首条**回报，之后只由 seed_parent 更新：
    // 逐条覆盖会让父单的 instrument/direction 随 leg 漂移（各 leg 相同，但 price 等不同）。
    //
    // 为什么必须补骨架：`seed_parent` 只在发单路径调用。装载（`load`）、外部单、以及
    // 「重启后重放先到」这三条路径都没有 seed 过，若不从首条回报把 account/date/instrument
    // 等拷进聚合行，落库会写出 `date=''` 的孤立行（撞不上 `UNIQUE(account_id,date,order_id)`
    // 里已有的那行），下游按 order_id 查永远查不到该父单的最新态。
    if (parent.row.base.account_id[0] == '\0') {
        // `base` 里的定长 char 数组逐字段拷贝；`volume`/`volume_traded`/`status`/`avg_price`/
        // `seq` 由本类维护，不从这里拿。
        const dztrader::OrderStatus kept_status = parent.row.base.status;
        const dztrader::Volume kept_volume = parent.row.base.volume;
        const dztrader::Volume kept_traded = parent.row.base.volume_traded;
        const double kept_avg = parent.row.base.avg_price;
        const uint64_t kept_seq = parent.row.base.seq;
        parent.row.base = rec.base;
        copy_into(parent.row.trading_day, std::string(rec.trading_day));
        parent.row.base.status = kept_status;
        parent.row.base.volume = kept_volume > 0 ? kept_volume : rec.base.volume;
        parent.row.base.volume_traded = kept_traded;
        parent.row.base.avg_price = kept_avg;
        parent.row.base.seq = kept_seq;
    }
    refresh_parent_aggregate(parent);
    parent.row.base.seq = seq;
    note_latest_parent(parent.row);
    return parent.row;
}

const OrderRecord& ReportFilter::accept_local_reject(const OrderRecord& rec, uint64_t seq) {
    ParentEntry& parent = upsert_parent(rec.base.order_id);
    // 本地拒单：**不经过**聚合函数（ADR 0067 决策 6：REJECTED 不作为 leg 状态融合的输出）。
    // 保留 leg 槽（若有）不动 —— 一笔都没发出去时计划集本来就是空；极端情形下已发 leg 又收到
    // 本地拒单，两者的事实都保留，父单行按拒单覆盖（本地拒单是终态，后续 leg 回报被终态吸收）。
    // 已有槽时同样保留 leg 明细数组：父单虽终态，重启后 CTP 重放这些 leg 仍要靠它识别成本地单
    // （否则每轮重启都多出 N-1 行「外部单」）。
    std::vector<OrderLegRecord> kept_legs = detach_legs(parent);
    parent.row = rec;
    reattach_legs(parent, std::move(kept_legs));
    // 本地拒单没有 leg：撤单量 = 全量（与既有 reject_order 的 volume_canceled 口径一致）。
    if (parent.legs.empty()) {
        parent.row.volume_canceled = rec.base.volume;
    }
    parent.row.base.seq = seq;
    note_latest_parent(parent.row);
    return parent.row;
}

void ReportFilter::set_parent_avg(int64_t order_id, double avg_price) noexcept {
    auto it = parents_.find(order_id);
    if (it == parents_.end()) {
        return;
    }
    it->second.row.base.avg_price = avg_price;
}

const OrderRecord* ReportFilter::update_parent_avg(int64_t order_id,
                                                   double avg_price,
                                                   uint64_t seq) {
    auto it = parents_.find(order_id);
    if (it == parents_.end()) {
        return nullptr;
    }
    OrderRecord& row = it->second.row;
    row.base.avg_price = avg_price;
    row.base.seq = seq;
    // 刷新帧只改派生列：对比集 {update_time, volume_traded, volume_canceled, status} 全部保持
    // 基准值，这样重放同一业务记录仍然 kSkip（去重基准不被均价刷新破坏）。
    // `seq` 传真实帧序号时本次刷新仍可成为最新帧；传 0 占位时受 `note_latest_parent` 的单调
    // 规则保护，不会把已有更大 seq 的最新帧拉回 0（真实 seq 由 `writeback_parent_seq` 回写）。
    note_latest_parent(row);
    return &row;
}

void ReportFilter::writeback_parent_seq(int64_t order_id, uint64_t seq) {
    auto it = parents_.find(order_id);
    if (it == parents_.end()) {
        return;
    }
    it->second.row.base.seq = seq;
    note_latest_parent(it->second.row);
}

ReportFilter::Verdict ReportFilter::check_trade(const TradeRecord& rec) const {
    auto key = std::make_tuple(std::string(rec.trading_day), std::string(rec.base.exchange_id),
                               std::string(rec.base.trade_id));
    return trade_keys_.find(key) != trade_keys_.end() ? Verdict::kSkip : Verdict::kForward;
}

void ReportFilter::accept_trade(const TradeRecord& rec) {
    trade_keys_.emplace(std::string(rec.trading_day), std::string(rec.base.exchange_id),
                        std::string(rec.base.trade_id));
    latest_trade_ = rec.base;
    has_trade_ = true;
}

void ReportFilter::note_latest_parent(const OrderRecord& row) {
    // 只保留 **seq 最大**的一条（不是柜台时间最新），同 seq 后写覆盖。
    //
    // 消费方是登录完成后的「最后一条重推」（`OrderManager::repush_last_records`）：它要在
    // 委托帧与成交帧之间挑 seq 较大的一条推出去，让消费端的 `last_applied` 对齐（契约
    // td-data-sync §2 的 seq 前缀不变量）。因此这里必须保留**最大的 seq**。
    //
    // 为什么不是 update_time：均价刷新帧（`update_parent_avg`）带新 seq 但柜台时间不变，
    // 按 update_time 取会把它排除掉；而重推恰恰需要覆盖这类「只换了派生列」的最新行。
    //
    // 不能只靠「调用方单调整体递增」：生产路径先以 `seq=0` 占位接受/刷新父单，真实 seq 由
    // `flush_pending_order_reports` 分配后经 `writeback_parent_seq` 回写；占位 0 与回写乱序
    // 都可能让后写帧的 seq 低于已记录的最新帧。低 seq 后写直接忽略、不覆盖最新帧；同 seq
    // 视为同一序位，后写覆盖（内容以最后一次写入为准）。
    if (has_order_ && row.base.seq < latest_order_.seq) {
        return;
    }
    latest_order_ = row.base;
    has_order_ = true;
}

const dztrader::OrderReport* ReportFilter::find_latest_order() const noexcept {
    return has_order_ ? &latest_order_ : nullptr;
}

const dztrader::TradeReport* ReportFilter::find_latest_trade() const noexcept {
    return has_trade_ ? &latest_trade_ : nullptr;
}

std::vector<OrderRecord> ReportFilter::active_orders(int32_t trading_day) const {
    std::vector<OrderRecord> result;
    for (const auto& [id, entry] : parents_) {
        for (const LegSlot& slot : entry.legs) {
            if (leg_slot_terminal(slot)) {
                continue;
            }
            OrderRecord leg = slot.has_report ? slot.report : synthesize_leg_row(entry, slot);
            if (leg.base.date != dztrader::Date{trading_day}) {
                continue;
            }
            result.push_back(std::move(leg));
        }
    }
    return result;
}

std::vector<int64_t> ReportFilter::parents_in_batch_cancel_scope(
    int32_t trading_day, const std::string& instrument_id) const {
    std::vector<int64_t> result;
    for (const auto& [id, entry] : parents_) {
        // 父单级先过合约与交易日：两条都是父单聚合行的字段（leg 骨架取自父单，因此不必
        // 逐 leg 比）。交易日不符的行是跨日残留，不属于本日批量撤单的范围。
        if (entry.row.base.date != dztrader::Date{trading_day}) {
            continue;
        }
        if (!instrument_id.empty() && instrument_id != entry.row.base.instrument_id) {
            continue;
        }
        // **不按来源筛**（#788）：撤单能力只看有没有撤单定位信息，而那是会话层（`OrderRefMap`）
        // 的事实、不是本层的判定。外部单同样进范围，由调用方按定位上下文分类：有定位 →
        // accepted / failed；没有定位且无法证明已全部终态 → failed（而不是静默跳过——「不是本
        // 平台下的单」不等于「已结束，无需撤」）；已确认终态的仍归 skipped。
        // 见 `td_account_session.cpp` 的 `cancel_orders_batch`。
        // **不在这里按终态筛**（#586 审查收敛）：终态父单留在范围里，由调用方分类成
        // `skipped`——否则「已跳过 m 笔」永远是 0，而留证物要求的正是这对数字。
        // 空 legs 的父单（本地拒单 / 报单未发出就失败）也一并收：调用方按 candidates==0
        // 归入 skipped（它确实没有可撤的东西），不会误发请求。
        result.push_back(id);
    }
    // 升序：响应里的计数与日志都按稳定顺序产生，测试与人工排查才对得上。
    std::sort(result.begin(), result.end());
    return result;
}

std::optional<std::vector<std::string>> ReportFilter::active_leg_refs(int64_t order_id) const {
    const auto it = parents_.find(order_id);
    if (it == parents_.end()) {
        // 基准里没有这个父单：调用方拿不到 leg 终态，不能据此判「无可撤」。
        return std::nullopt;
    }
    std::vector<std::string> refs;
    for (const LegSlot& slot : it->second.legs) {
        if (leg_slot_terminal(slot)) {
            continue;
        }
        if (!slot.order_ref.empty()) {
            refs.push_back(slot.order_ref);
        }
    }
    return refs;
}

std::vector<std::string> ReportFilter::known_leg_refs(int64_t order_id) const {
    std::vector<std::string> refs;
    const auto it = parents_.find(order_id);
    if (it == parents_.end()) {
        return refs;
    }
    refs.reserve(it->second.legs.size());
    for (const LegSlot& slot : it->second.legs) {
        if (!slot.order_ref.empty()) {
            refs.push_back(slot.order_ref);
        }
    }
    return refs;
}

OrderRecord ReportFilter::synthesize_leg_row(const ParentEntry& parent, const LegSlot& slot) {
    // 计划中但尚未回报的 leg：用父单骨架 + 该 leg 的开平/量，状态 SUBMITTING。
    // 它同样占着柜台报单流控与持仓冻结，因此必须出现在活动委托表里（ADR 0067 决策 3）。
    OrderRecord row{};
    row.base = parent.row.base;
    copy_into(row.order_ref, slot.order_ref);
    row.base.position_effect = slot.position_effect;
    row.leg_position_effect = static_cast<std::int8_t>(slot.position_effect);
    row.base.volume = slot.planned_volume;
    row.base.volume_traded = 0;
    row.base.status = dztrader::OrderStatus::Submitting;
    row.base.avg_price = 0.0;
    row.base.seq = 0;
    row.volume_canceled = 0;
    row.update_time = 0;
    row.insert_time = 0;
    return row;
}

const OrderRecord* ReportFilter::find_order(int64_t order_id) const noexcept {
    const auto it = parents_.find(order_id);
    return it != parents_.end() ? &it->second.row : nullptr;
}

bool ReportFilter::has_parent(int64_t order_id) const noexcept {
    return parents_.find(order_id) != parents_.end();
}

void ReportFilter::replay_hit_order(const OrderRecord& rec) {
    // 占位 (本类无对外状态变更): 重启后本地单的映射由登录日装载重建 (rebuild_order_mappings,
    // #553), kSkip 命中时调用方已用基准行 order_id, 无需在此回填 order_ref_map_.
    (void)rec;
}

}  // namespace dztrader::ctp
