#include "td/td_day_load.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <SQLiteCpp/Statement.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <dztrader/types.h>
#include <dztrader/date_time/date.h>

#include "td/td_price_tolerance.h"

namespace dztrader::ctp {

namespace {

/// 安全拷贝 std::string 到定长 char 数组 (截断保护, 保持尾 null).
template <size_t N>
void copy_to_fixed(char (&dest)[N], const std::string& src) {
    const size_t n = std::min(src.size(), N - 1);
    std::memcpy(dest, src.data(), n);
    dest[n] = '\0';
}

/// `orders.ext.legs` 里的整数读成「量」：负值与超 int32 上界按边界夹取。
/// 脏 ext 不得让 Σ leg 委托量变小（误判满成而提前释放冻结）或让冻结量变成负数。
int32_t clamp_leg_count(int64_t value) noexcept {
    if (value < 0) {
        return 0;
    }
    if (value > std::numeric_limits<int32_t>::max()) {
        return std::numeric_limits<int32_t>::max();
    }
    return static_cast<int32_t>(value);
}

/// "YYYYMMDD" 文本 -> dztrader::Date (距纪元天数). 非法回落 0.
int32_t parse_yyyymmdd_to_epoch(const std::string& text) {
    if (text.size() != 8) {
        return 0;
    }
    try {
        const int32_t y = std::stoi(text.substr(0, 4));
        const int32_t m = std::stoi(text.substr(4, 2));
        const int32_t d = std::stoi(text.substr(6, 2));
        return dztrader::Date::from_year_month_day(y, m, d).days_since_epoch();
    } catch (...) {
        return 0;
    }
}

/// ext JSON（交易库的柜台扩展列）-> OrderRecord 的 CTP 扩展字段。
/// 登录重放匹配/重放过滤所需的 order_ref、update_time、volume_canceled 等在此恢复；
/// 坏 JSON 按空 ext 处理（不阻塞装载）。
void fill_order_ext(OrderRecord& record, const std::string& ext_text) {
    if (ext_text.empty()) {
        return;
    }
    try {
        const nlohmann::json ext = nlohmann::json::parse(ext_text);
        if (!ext.is_object()) {
            return;
        }
        if (const auto it = ext.find(kOrderExtOrderRef); it != ext.end() && it->is_string()) {
            copy_to_fixed(record.order_ref, it->get<std::string>());
        }
        if (const auto it = ext.find(kOrderExtOrderSysId); it != ext.end() && it->is_string()) {
            copy_to_fixed(record.external_order_id, it->get<std::string>());
        }
        if (const auto it = ext.find(kOrderExtVolumeCanceled); it != ext.end() && it->is_number()) {
            record.volume_canceled = it->get<int32_t>();
        }
        if (const auto it = ext.find(kOrderExtUpdateTime); it != ext.end() && it->is_number()) {
            record.update_time = it->get<int64_t>();
        }
        if (const auto it = ext.find(kOrderExtErrorId); it != ext.end() && it->is_number()) {
            record.error_id = it->get<int32_t>();
        }
        if (const auto it = ext.find(kOrderExtErrorMessage); it != ext.end() && it->is_string()) {
            copy_to_fixed(record.error_msg, it->get<std::string>());
        }
        // #580: leg 的真实开平（仅 AUTO 父单会写）。未写 = 与 base.position_effect 相同，
        // `leg_effect()` 会回落，因此不需要在此处补默认值。
        if (const auto it = ext.find(kOrderExtLegPositionEffect);
            it != ext.end() && it->is_number_integer()) {
            record.leg_position_effect = static_cast<int8_t>(it->get<int>());
        }
        // #810: 主 leg 的柜台会话坐标（写端 0 不写键 → 缺失即「会话未知」，取零初始化值）。
        if (const auto it = ext.find(kOrderLegExtFrontId);
            it != ext.end() && it->is_number_integer()) {
            record.front_id = it->get<int32_t>();
        }
        if (const auto it = ext.find(kOrderLegExtSessionId);
            it != ext.end() && it->is_number_integer()) {
            record.session_id = it->get<int32_t>();
        }
        // #583: 多 leg 明细数组（写端只在多 leg 父单上写）。老版本写端的行没有本键 ——
        // 空数组 = 回落到单值键，正是向后兼容路径；逐元素逐键做类型检查，坏元素按零值跳过
        // （未知键 / 类型不符不崩，ADR 0041 §1）。
        const auto leg_int = [](const nlohmann::json& item, const char* key, int64_t* out) {
            const auto it = item.find(key);
            if (it != item.end() && it->is_number_integer()) {
                *out = it->get<int64_t>();
            }
        };
        if (const auto it = ext.find(kOrderExtLegs); it != ext.end() && it->is_array()) {
            for (const auto& item : *it) {
                if (!item.is_object()) {
                    continue;
                }
                OrderLegRecord leg{};
                if (const auto v = item.find(kOrderLegExtOrderRef);
                    v != item.end() && v->is_string()) {
                    copy_to_fixed(leg.order_ref, v->get<std::string>());
                }
                if (const auto v = item.find(kOrderLegExtOrderSysId);
                    v != item.end() && v->is_string()) {
                    copy_to_fixed(leg.external_order_id, v->get<std::string>());
                }
                int64_t effect = leg.position_effect;
                int64_t status = leg.status;
                int64_t volume = leg.volume;
                int64_t volume_traded = leg.volume_traded;
                int64_t volume_canceled = leg.volume_canceled;
                leg_int(item, kOrderLegExtPositionEffect, &effect);
                leg_int(item, kOrderLegExtStatus, &status);
                leg_int(item, kOrderLegExtVolume, &volume);
                leg_int(item, kOrderLegExtVolumeTraded, &volume_traded);
                leg_int(item, kOrderLegExtVolumeCanceled, &volume_canceled);
                leg_int(item, kOrderLegExtTime, &leg.time);
                leg_int(item, kOrderLegExtInsertTime, &leg.insert_time);
                leg_int(item, kOrderLegExtUpdateTime, &leg.update_time);
                // #810: 该 leg 自己的会话坐标（缺失 = 0 = 会话未知）。
                int64_t front_id = leg.front_id;
                int64_t session_id = leg.session_id;
                leg_int(item, kOrderLegExtFrontId, &front_id);
                leg_int(item, kOrderLegExtSessionId, &session_id);
                leg.front_id = static_cast<int32_t>(front_id);
                leg.session_id = static_cast<int32_t>(session_id);
                leg.position_effect = static_cast<int8_t>(effect);
                leg.status = static_cast<int8_t>(status);
                leg.volume = clamp_leg_count(volume);
                leg.volume_traded = clamp_leg_count(volume_traded);
                leg.volume_canceled = clamp_leg_count(volume_canceled);
                record.legs.push_back(leg);
            }
        }
    } catch (const std::exception&) {
        // 坏 ext: 视为无扩展字段
    }
}

/// 当日 orders 装载 (交易库列序, date 过滤, 行序 = seq 升序).
std::vector<OrderRecord> load_day_orders(SQLite::Database& db,
                                         const std::string& account_id,
                                         const std::string& day) {
    std::vector<OrderRecord> out;
    SQLite::Statement stmt(
        db,
        "SELECT date, order_id, strategy_id, instrument_id, exchange_id, direction,"
        " position_effect, price_type, status, price, volume, volume_traded, remark,"
        " time, avg_price, seq, ext FROM orders WHERE account_id = ? AND date = ?"
        " ORDER BY seq ASC");
    stmt.bind(1, account_id);
    stmt.bind(2, day);
    while (stmt.executeStep()) {
        OrderRecord r{};
        copy_to_fixed(r.base.account_id, account_id);
        const std::string row_day = stmt.getColumn(0).getString();
        copy_to_fixed(r.trading_day, row_day);
        r.base.order_id = stmt.getColumn(1).getInt64();
        copy_to_fixed(r.base.strategy_id, stmt.getColumn(2).getString());
        copy_to_fixed(r.base.instrument_id, stmt.getColumn(3).getString());
        copy_to_fixed(r.base.exchange_id, stmt.getColumn(4).getString());
        r.base.direction = static_cast<dztrader::Direction>(stmt.getColumn(5).getInt());
        r.base.position_effect = static_cast<dztrader::PositionEffect>(stmt.getColumn(6).getInt());
        r.base.price_type = static_cast<dztrader::PriceType>(stmt.getColumn(7).getInt());
        r.base.status = static_cast<dztrader::OrderStatus>(stmt.getColumn(8).getInt());
        r.base.price = stmt.getColumn(9).getDouble();
        r.base.volume = stmt.getColumn(10).getInt();
        r.base.volume_traded = stmt.getColumn(11).getInt();
        copy_to_fixed(r.base.remark, stmt.getColumn(12).getString());
        r.base.time = dztrader::Time{stmt.getColumn(13).getInt()};
        r.base.avg_price = stmt.getColumn(14).getDouble();
        r.base.seq = static_cast<uint64_t>(stmt.getColumn(15).getInt64());
        fill_order_ext(r, stmt.getColumn(16).getString());
        r.base.date = dztrader::Date{parse_yyyymmdd_to_epoch(row_day)};
        out.push_back(r);
    }
    return out;
}

/// 当日 trades 装载 (交易库列序, date 过滤, 行序 = seq 升序).
std::vector<TradeRecord> load_day_trades(SQLite::Database& db,
                                         const std::string& account_id,
                                         const std::string& day) {
    std::vector<TradeRecord> out;
    SQLite::Statement stmt(
        db,
        "SELECT date, trade_id, order_id, strategy_id, instrument_id, exchange_id,"
        " direction, position_effect, price, volume, time, seq FROM trades"
        " WHERE account_id = ? AND date = ? ORDER BY seq ASC");
    stmt.bind(1, account_id);
    stmt.bind(2, day);
    while (stmt.executeStep()) {
        TradeRecord r{};
        copy_to_fixed(r.base.account_id, account_id);
        const std::string row_day = stmt.getColumn(0).getString();
        copy_to_fixed(r.trading_day, row_day);
        copy_to_fixed(r.base.trade_id, stmt.getColumn(1).getString());
        r.base.order_id = stmt.getColumn(2).getInt64();
        copy_to_fixed(r.base.strategy_id, stmt.getColumn(3).getString());
        copy_to_fixed(r.base.instrument_id, stmt.getColumn(4).getString());
        copy_to_fixed(r.base.exchange_id, stmt.getColumn(5).getString());
        r.base.direction = static_cast<dztrader::Direction>(stmt.getColumn(6).getInt());
        r.base.position_effect = static_cast<dztrader::PositionEffect>(stmt.getColumn(7).getInt());
        r.base.price = stmt.getColumn(8).getDouble();
        r.base.volume = stmt.getColumn(9).getInt();
        r.base.time = dztrader::Time{stmt.getColumn(10).getInt()};
        r.base.seq = static_cast<uint64_t>(stmt.getColumn(11).getInt64());
        r.base.date = dztrader::Date{parse_yyyymmdd_to_epoch(row_day)};
        out.push_back(r);
    }
    return out;
}

}  // namespace

// ============================================================================
// OrderTradeAvgTracker: 每单成交累计 (Σ价×量 / Σ量, 契约 td-data-sync §3)
// ============================================================================

void OrderTradeAvgTracker::seed(const std::vector<TradeRecord>& trades) {
    // 只在 order_id 维度聚合: 逐笔成交记录本身不保留 (登录日只在库中)。
    for (const auto& t : trades) {
        add_trade(t.base.order_id, t.base.price, t.base.volume);
    }
}

void OrderTradeAvgTracker::add_trade(int64_t order_id, double price, int32_t volume) {
    // 非有限价与 volume<=0 不入累计 (脏数据不污染均价; 无成交语义保持 nullopt)。
    if (volume <= 0 || !std::isfinite(price)) {
        return;
    }
    Acc& acc = accs_[order_id];
    acc.price_volume += price * static_cast<double>(volume);
    acc.volume += static_cast<int64_t>(volume);
}

std::optional<double> OrderTradeAvgTracker::avg_price(int64_t order_id) const {
    const auto it = accs_.find(order_id);
    if (it == accs_.end() || it->second.volume <= 0) {
        return std::nullopt;
    }
    return it->second.price_volume / static_cast<double>(it->second.volume);
}

int64_t OrderTradeAvgTracker::volume(int64_t order_id) const {
    const auto it = accs_.find(order_id);
    return it == accs_.end() ? 0 : it->second.volume;
}

OrderRecord order_record_with_avg(const OrderRecord& base, double avg_price) {
    // 只改均价派生列: update_time / volume_canceled / status 等对比字段保持基准值,
    // 否则刷新行会破坏重放去重基准 (契约 §3, 重放过滤器对比集)。
    OrderRecord out = base;
    out.base.avg_price = avg_price;
    return out;
}

bool avg_price_unchanged(double lhs, double rhs) {
    // 同价多笔的 Σ(p×v)/Σv 全量重算有 1 ULP 级漂移 (如 3512.3×3 → 3512.3000000000006),
    // 裸相等会把它误判成「均价变化」→ 新 seq + 多推一条 ORDER_REPORT (契约 §3 违约)。
    // 容差口径与最小变动价位判定共用同一实现 (#577): 两处都是「价格空间相对容差」,
    // 公式、下界与失效边界见 td_price_tolerance.h, 改一处即两条路径同时生效.
    return prices_within_tolerance(lhs, rhs);
}

std::string format_day_text(int32_t day) {
    if (day <= 0) {
        return "00000000";
    }
    try {
        const dztrader::Date d{day};
        return std::format("{:04d}{:02d}{:02d}", d.year(), d.month(), d.day());
    } catch (...) {
        return "00000000";
    }
}

uint64_t query_max_seq(SQLite::Database& db, const std::string& account_id) {
    constexpr const char* kTables[] = {"orders", "trades", "positions", "trading_accounts"};
    uint64_t result = 0;
    for (const char* table : kTables) {
        SQLite::Statement stmt(db, std::string("SELECT COALESCE(MAX(seq), 0) FROM ") + table +
                                       " WHERE account_id = ?");
        stmt.bind(1, account_id);
        if (stmt.executeStep()) {
            const int64_t v = stmt.getColumn(0).getInt64();
            if (v > 0) {
                result = std::max(result, static_cast<uint64_t>(v));
            }
        }
    }
    return result;
}

DayLoadData load_trading_day(SQLite::Database& db,
                             const std::string& account_id,
                             const std::string& day) {
    DayLoadData data;
    data.start_seq = query_max_seq(db, account_id);
    data.orders = load_day_orders(db, account_id, day);
    data.trades = load_day_trades(db, account_id, day);
    // 均价基准重建 (契约 §3): 当日成交按 order_id 聚合, 并用聚合均价覆盖装载委托的
    // avg_price; 当日无成交的委托保留 DB 值 (不被清零, 跨日 GFD 单昨日成交段不回填)。
    data.order_avgs.seed(data.trades);
    for (auto& order : data.orders) {
        const auto avg = data.order_avgs.avg_price(order.base.order_id);
        if (avg.has_value()) {
            order.base.avg_price = *avg;
        }
    }
    return data;
}

// ============================================================================
// #553: 登录日装载重建撤单定位信息 (进程重启后, 重启前的挂单仍可撤)
// ============================================================================

bool has_cancel_location(const OrderRecord& order) {
    // 父单单值键：主 leg 的柜台坐标（老写端 / 单 leg 父单只有这两列）。
    if (order.order_ref[0] != '\0' || order.external_order_id[0] != '\0') {
        return true;
    }
    // 多 leg 父单：任一 leg 有坐标即具备定位能力（#583 的数组路径）。
    for (const OrderLegRecord& leg : order.legs) {
        if (leg.order_ref[0] != '\0' || leg.external_order_id[0] != '\0') {
            return true;
        }
    }
    return false;
}

void rebuild_order_mappings(OrderRefMap& map, const std::vector<OrderRecord>& orders) {
    for (const auto& order : orders) {
        // #788: 能力判据只看「有没有撤单定位字段」，**与来源无关** —— 外部单带坐标
        // 同样重建（从而同样可撤 / 重放识别）；没有坐标的行（无论来源）不建映射与上下文，
        // 否则空上下文会让批量撤单把「撤不了」误分类成「已结束」。见 has_cancel_location 注释。
        if (!has_cancel_location(order)) {
            continue;
        }
        const std::string order_ref(order.order_ref);
        const std::string order_sys_id(order.external_order_id);

        // CTP 重放旧委托时按 OrderRef 查回原 order_id (不 generate 新号)。
        //
        // #810: 键带**持久化的会话坐标**（`orders.ext` 的 front_id / session_id）。CTP 的
        // OrderRef 唯一性作用域是 (FrontID, SessionID)，不带会话维度时重启后重建出来的映射
        // 会把两会话的同号单压成一条：重放时新单被过滤器当重复 `kSkip` 吞掉，或旧单被认成
        // 新 order_id 致 order_sys_id 错配。历史行没有这两个键 → 两维为 0（会话未知档），
        // 而「会话未知档」在查询里是精确档之后的回退，因此老数据的 #553 能力不变。
        if (!order_ref.empty()) {
            map.insert_by_order_ref(
                OrderRefMap::SessionKey{.front_id = order.front_id, .session_id = order.session_id},
                order_ref, order.base.order_id);
        }
        // 主 leg 的 OrderSysID 索引（成交回报没有会话字段，靠它跨会话定位，见 #810）。
        // 空串由 `insert_order_sys_id` 内部忽略（柜台还没给编号时「空」不是身份）。
        map.insert_order_sys_id(order_sys_id, order.base.order_id);
        if (order.base.strategy_id[0] != '\0') {
            // 重放回报的 strategy_id 回填依赖它; 不重建会让重启后的回报丢掉策略归因.
            map.insert_strategy(order.base.order_id, order.base.strategy_id);
        }
        // #580: 父单开平语义从当日委托行恢复。落库的 `position_effect` 就是父单语义
        // （AUTO 委托写的是 AUTO，leg 的真实开平不在这一列），因此重启后的重放回报
        // 仍能保留 AUTO。`insert_parent_effect` 内部只在 AUTO 时登记，显式标志是 no-op。
        map.insert_parent_effect(order.base.order_id, order.base.position_effect);

        // 方式 A 的共同必填字段（ExchangeID / InstrumentID）取父单行。
        const auto insert_leg_context = [&](const std::string& ref, const std::string& sys_id) {
            // #788: 两个定位键都空 = 这条 leg 没有可用的撤单坐标。不建空上下文：
            // 空上下文撤不掉，却会让「上下文存在」被误读成「可撤」（批量撤单会把它
            // 归进 skipped 而不是 failed）。至少有一个非空才登记。
            if (ref.empty() && sys_id.empty()) {
                return;
            }
            CancelContext ctx{};
            ctx.order_ref = ref;
            ctx.order_sys_id = sys_id;
            ctx.exchange_id = order.base.exchange_id;
            ctx.instrument_id = order.base.instrument_id;
            map.insert_cancel_context(order.base.order_id, ctx);
        };
        // #583: 多 leg 父单按 `orders.ext.legs` 数组逐 leg 重建 —— 每个 leg 一条映射与
        // 一条撤单定位上下文，不再互相覆盖（旧实现是父单单槽，只留得下最后一条 leg）。
        if (!order.legs.empty()) {
            for (const OrderLegRecord& leg : order.legs) {
                const std::string leg_ref(leg.order_ref);
                const std::string leg_sys_id(leg.external_order_id);
                if (!leg_ref.empty()) {
                    // #810: 每条 leg 用**自己的**会话坐标（多 leg 父单的 leg 同会话，但恢复
                    // 口径必须与写入口径一致 —— 写端按 leg 记，读端就按 leg 读）。
                    map.insert_by_order_ref(OrderRefMap::SessionKey{.front_id = leg.front_id,
                                                                    .session_id = leg.session_id},
                                            leg_ref, order.base.order_id);
                }
                map.insert_order_sys_id(leg_sys_id, order.base.order_id);
                insert_leg_context(leg_ref, leg_sys_id);
            }
            // 防御：主 leg 的单值键若没进数组（写端损坏 / 老版本残留），补一条上下文，
            // 避免主 leg 反而撤不掉。**已由数组建过的 ref 不再覆盖**（数组里带柜台回报的
            // OrderSysID，而单值键可能为空 —— 覆盖会把有效定位抹掉）。
            if (!order_ref.empty() &&
                map.find_cancel_context(order.base.order_id, order_ref) == nullptr) {
                insert_leg_context(order_ref, order_sys_id);
            }
        } else {
            // 单值键路径（老版本写端的行 / 单 leg 父单）：方式 A 需要的 OrderSysID 从
            // 当日委托行恢复。`CancelContext` 的 front_id / session_id 留 0 —— 那是撤单
            // 方式 B 的三元组（旧会话值对新会话无意义），与上面 `OrderRef` 映射键里的
            // 会话维度是两件事（#810）；撤单优先走方式 A。
            insert_leg_context(order_ref, order_sys_id);
        }
    }
}

void AccountSeqAllocator::set_db_provider(std::function<SQLite::Database*()> provider) {
    db_provider_ = std::move(provider);
}

uint64_t AccountSeqAllocator::next(const std::string& account_id) {
    // 每次分配都取 max(已分配值, DB MAX(seq)) 作为基准再递增:
    // - 已分配值只增不减 (DB 未提交的行不得让计数回退);
    // - 同时吸收「同账户会话在无会话拒单之后又推进了 seq」的进展 (DB 已提交),
    //   否则会话断线后本分配器会从旧种子续号, 与既有行撞 seq.
    uint64_t base = 0;
    const auto it = allocated_.find(account_id);
    if (it != allocated_.end()) {
        base = it->second;
    }
    if (db_provider_) {
        SQLite::Database* db = db_provider_();
        if (db != nullptr) {
            try {
                base = std::max(base, query_max_seq(*db, account_id));
            } catch (const std::exception& e) {
                SPDLOG_WARN(
                    "td seq allocator db query failed, use allocated | account={} "
                    "allocated={} error=\"{}\"",
                    account_id, base, e.what());
            }
        } else if (base == 0) {
            SPDLOG_WARN("td seq allocator db unavailable, start from 1 | account={}", account_id);
        }
    } else if (base == 0) {
        SPDLOG_WARN("td seq allocator db provider missing, start from 1 | account={}", account_id);
    }
    const uint64_t assigned = base + 1;
    allocated_[account_id] = assigned;
    return assigned;
}

uint64_t AccountSeqAllocator::current(const std::string& account_id) const {
    const auto it = allocated_.find(account_id);
    return it != allocated_.end() ? it->second : 0;
}

OrderRecord build_no_session_reject(const dztrader::OrderReq& req,
                                    int32_t date,
                                    int32_t time,
                                    std::string_view reason) {
    OrderRecord rec{};
    rec.base.order_id = req.order_id;
    copy_to_fixed(rec.base.strategy_id, std::string(req.strategy_id));
    copy_to_fixed(rec.base.instrument_id, std::string(req.instrument_id));
    copy_to_fixed(rec.base.account_id, std::string(req.account_id));
    rec.base.direction = req.direction;
    rec.base.price_type = req.price_type;
    rec.base.position_effect = req.position_effect;
    rec.base.status = dztrader::OrderStatus::Rejected;
    rec.base.price = req.price;
    rec.base.volume = req.volume;
    rec.base.volume_traded = 0;
    rec.base.date = dztrader::Date{date};
    rec.base.time = dztrader::Time{time};
    copy_to_fixed(rec.base.remark, std::string(reason));
    rec.base.seq = 0;  // 由调用方分配
    rec.volume_canceled = req.volume;
    rec.error_id = -1;  // 本地拒绝, 与 CTP 错误码区分
    copy_to_fixed(rec.error_msg, std::string(reason));
    copy_to_fixed(rec.trading_day, format_day_text(date));
    return rec;
}

}  // namespace dztrader::ctp
