#include <dztrader/api.h>

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <string_view>
#include <cfloat>
#include <chrono>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <utility>
#include <variant>
#include <vector>

#include <dztrader/error_code.h>
#include <dztrader/types.h>
#include <dztrader/core/last_error.h>
#include <dztrader/core/random.h>
#include <dztrader/date_time/date_time.h>
#include <dztrader/io/ext_inst_frame.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/frame_codec.h>
#include <dztrader/core/core_struct.h>
#include <dztrader/core/core_data_type.h>
#include <dztrader/tdstore/schema_catalog.h>
#include <dztrader/version.h>

#include "strategy_context.h"
#include "result_set.h"
#include "vector_result_set.h"
#include "cursor_result_set.h"
#include "output_limit.h"
#include "db_database.h"
#include "td_instrument_query.h"
#include "trading_sessions.h"
#include "trading_day.h"

using namespace dztrader;

namespace {

/// 当前会话上下文登记: 仅 dz_init 重复调用检测与 dz_release 清登记使用;
/// 其余函数一律走 ctx 参数 (spec §4.2), 不得引用本变量。
/// 用函数内 static 而非文件级非 const 全局, 满足
/// cppcoreguidelines-avoid-non-const-global-variables。
/// 非线程安全: 生命周期由调用方单线程保证 (api.h 句柄契约)。
dztrader::Context*& context_registry() {
    static dztrader::Context* context = nullptr;
    return context;
}

// ── TD ingest 接线辅助 (契约 strategy "SDK ingest 过滤职责") ──────────────
// 本组函数仅服务 dz_init (水位装载) / dispatch_frame (断档回补) /
// dz_next_event (replay 派发), 均走 ctx 参数, 不触碰 context_registry。

using strategy_api_internal::ColumnValue;
using strategy_api_internal::DbQueryResult;
using strategy_api_internal::Row;

/// 行内取字符串列 (variant 无值/非字符串返回空串)
const char* row_string(const Row& row, size_t index) {
    if (index >= row.size()) {
        return "";
    }
    const auto* s = std::get_if<std::string>(&row[index]);
    return s ? s->c_str() : "";
}

/// 行内取整数列 (variant 无值/非 int64 返回 0)
int64_t row_int64(const Row& row, size_t index) {
    if (index >= row.size()) {
        return 0;
    }
    const auto* v = std::get_if<int64_t>(&row[index]);
    return v ? *v : 0;
}

/// 行内取 CHAR(1) 编码的数值列 (direction/position_effect/price_type/status):
/// td 写端绑定为数值, SQLite TEXT affinity 落盘为文本 '1'/'2'/…, 查询端按声明
/// 类型读成 string — 直接 row_int64 会得 0 (方向/状态全错)。按字符串解析数值,
/// 非数字回落 0。
int64_t row_char_code(const Row& row, size_t index) {
    if (index >= row.size()) {
        return 0;
    }
    if (const auto* s = std::get_if<std::string>(&row[index])) {
        try {
            return std::stoll(*s);
        } catch (const std::exception&) {
            return 0;
        }
    }
    return row_int64(row, index);
}

/// 行内取浮点列 (variant 无值/非 double 返回 0)
double row_double(const Row& row, size_t index) {
    if (index >= row.size()) {
        return 0.0;
    }
    const auto* v = std::get_if<double>(&row[index]);
    return v ? *v : 0.0;
}

/// 列名 -> 索引 + 值读取的轻量包装 (避免每行重复查列名)
struct ColumnMap {
    explicit ColumnMap(const DbQueryResult& r) {
        for (size_t i = 0; i < r.columns.size(); ++i) {
            index_by_name.emplace(r.columns[i].name, i);
        }
    }
    size_t idx(const std::string& name, size_t fallback = SIZE_MAX) const {
        const auto it = index_by_name.find(name);
        return it == index_by_name.end() ? fallback : it->second;
    }
    std::unordered_map<std::string, size_t> index_by_name;
};

/// 取 ingest 交易库句柄（进程内复用，路径固定 `<DZTRADER_HOME>/db/trade.db`）：
/// 交易库不再按配置选择后端/路径（ADR 0044 决策 3），`database.json` 交易段失效，
/// 因此本函数不再有"配置解析失败"分支，只剩"库不可用"（文件不存在/非库/被独占）。
/// 返回借用的指针（缓存持有，调用方不得 close）；nullptr = 库不可用（降级不过滤），
/// 诊断已按路径去重输出（dz_next_event → gap 回补重试窗口内每次调用都会走到这里）。
dztrader::Database* open_td_db() {
    const std::string path = strategy_api_internal::trade_db_path();
    const strategy_api_internal::IngestDbAcquire acquired =
        strategy_api_internal::acquire_ingest_db(path);
    if (acquired.db != nullptr) {
        return acquired.db;
    }
    if (acquired.report) {
        std::cerr << std::format(
                         "td ingest db unavailable (degraded, no filtering) | path=\"{}\" "
                         "error=\"{}\"",
                         path, acquired.error)
                  << '\n';
    }
    return nullptr;
}

/// 装载全部账户水位: 四表无过滤查询, 按账户求 MAX(seq) (spec §5.1)。
/// 四表读取包进单只读快照 (begin_snapshot RAII): 分次独立查询存在竞态 —
/// 先查表 A 后写端提交 A 中 seq∈(W_A, W] 的行, 再查表 B 得 W_B ≥ W, 该行
/// "快照没有却被 W 判定已含" → 静默误吞。单快照使四表共享同一视图,
/// 写端短暂阻塞由 busy_timeout=5000 吸收 (查询总时长 <10ms, 仅 init 低频路径)。
/// 单表查询失败 (表缺失/库不完整) 跳过该表, 不整体失败 (降级 = 部分表无快照水位,
/// 该表数据经帧全量放行, 回补时同样按表容错)。
void load_all_watermarks(dztrader::Context* ctx) {
    try {
        dztrader::Database* db = open_td_db();
        if (db == nullptr) {
            return;
        }
        // 快照作用域覆盖四表聚合循环; 作用域结束 (析构) 即结束只读事务。
        auto snapshot = strategy_api_internal::trade_session(*db).begin_snapshot();
        std::unordered_map<std::string, uint64_t> max_seq;
        for (const char* resource : {"order", "trade", "position", "trading_account"}) {
            // 终检发现 E: 聚合查询 (每账户 MAX(seq)) 替代 SELECT * 全行物化 —
            // 库随历史线性增长时全表装载线性恶化, 聚合只物化每账户一行。
            try {
                for (const auto& [acct, seq] :
                     strategy_api_internal::db_query_max_seq_by_account(db, resource)) {
                    auto it = max_seq.find(acct);
                    if (it == max_seq.end() || seq > it->second) {
                        max_seq[acct] = seq;
                    }
                }
            } catch (const std::exception&) {
                continue;  // 表缺失/查询失败: 跳过该表, 不整体失败
            }
        }
        for (const auto& [acct, w] : max_seq) {
            ctx->ingest_gate.set_watermark(acct, w);
        }
        if (!max_seq.empty()) {
            std::cerr << std::format("td ingest watermarks loaded | accounts={}", max_seq.size())
                      << '\n';
        }
    } catch (const std::exception& e) {
        std::cerr << (std::string("td ingest watermark load failed (degraded, no filtering): ") +
                      e.what())
                  << '\n';
    } catch (...) {
        std::cerr << "td ingest watermark load failed (degraded, no filtering)" << '\n';
    }
}

/// 重查单账户新水位 (spec §5.5 重置): 四表按账户 MAX(seq)。
/// 四表读取包进单只读快照 (同 load_all_watermarks 的快照读竞态论证)。
/// 库不可用时返回 0 (重置为新基准, gate 过滤 seq≤0 即不拦 seq≥1)。
uint64_t rebuild_watermark(const std::string& account_id) {
    try {
        dztrader::Database* db = open_td_db();
        if (db == nullptr) {
            return 0;
        }
        // 快照作用域覆盖四表聚合循环; 作用域结束 (析构) 即结束只读事务。
        auto snapshot = strategy_api_internal::trade_session(*db).begin_snapshot();
        uint64_t max_seq = 0;
        for (const char* resource : {"order", "trade", "position", "trading_account"}) {
            // 终检发现 E: 聚合查询 (单账户 MAX(seq)) 替代该账户全行物化。
            try {
                const uint64_t s =
                    strategy_api_internal::db_query_account_max_seq(db, resource, account_id);
                if (s > max_seq) {
                    max_seq = s;
                }
            } catch (const std::exception&) {
                continue;  // 表缺失: 跳过该表
            }
        }
        return max_seq;
    } catch (const std::exception& e) {
        std::cerr << (std::string("td ingest watermark rebuild failed (reset to empty): ") +
                      e.what())
                  << '\n';
    } catch (...) {
        std::cerr << "td ingest watermark rebuild failed (reset to empty)" << '\n';
    }
    return 0;
}

/// TRADE_REPORT 成交去重二道防线 (《帧契约：策略》"SDK ingest 过滤职责"):
/// 从帧 payload 取 (account_id, date, exchange_id, trade_id) 调 admit_trade。日期以帧
/// date 为真源 (帧 date 为实时/回补路径均已填的 dztrader::Date), 转 "YYYYMMDD" 文本对齐 gate
/// 段键。exchange_id 入键: trade_id 仅交易所内唯一, 多交易所同号不得互相吞掉。
/// 返回 false = 已存在重复 (拦截, 不返回策略用户)。
bool admit_trade_report(dztrader::Context* ctx, const dztrader::TradeReport& rpt) {
    const std::string day = strategy_api_internal::format_trading_day(rpt.date);
    if (day.empty()) {
        return true;  // 解析失败: 不拦截 (宁可放行, 去重以帧 date 缺失时不强行拦)
    }
    return ctx->ingest_gate.admit_trade(rpt.account_id, day.c_str(), rpt.exchange_id, rpt.trade_id);
}

/// 2018 ACCOUNT_STATUS 推送: 携带 `date` 时驱动 gate 交易日切换
/// (清该账户旧日去重段, 契约 strategy "成交去重…交易日切换清理")。
/// 未携带 (`date`=0) 或解析失败: no-op (gate 维持已见日, 由 admit_trade 自清)。
void on_account_status_date(dztrader::Context* ctx, const dztrader::AccountStatus& st) {
    const std::string day = strategy_api_internal::format_trading_day(st.date);
    if (day.empty()) {
        return;
    }
    ctx->ingest_gate.on_trading_day_changed(st.account_id, day.c_str());
}

/// 终检发现 D【Important】: td 重启复用 seq 吞新事件 — PositionRebuild DELETE 全平持仓
/// 行会压低 DB MAX(seq) → td 重启 seq_counter_ = 压低后 MAX → 复用 seq 撞在线策略
/// last_applied → admit 跳过新事件, 且策略无自愈路径 (2018 Offline 在 SDK 只清成交去重段,
/// 不动 gate)。修复: 检测同账户 2018 Offline→Ready 翻转 (dzweb 有 2018 重建自愈) 时,
/// 对 SDK ingest_gate reset_account(rebuild_watermark) + 清该账户 gap_retry 状态 —
/// 与 dzweb 2018 重建对齐。注意: 2018 Ready 后紧接的 repush/重放不会重复 (td 过滤器吞同),
/// gate 重置安全; applied_trades 清空由 trade 去重段同清 (reset_account 已做)。
void on_account_status_gate_reset(dztrader::Context* ctx, const dztrader::AccountStatus& st) {
    const std::string account(st.account_id);
    if (account.empty()) {
        return;
    }
    const bool seen_before =
        ctx->account_status_states.find(account) != ctx->account_status_states.end();
    const dztrader::AccountState prev = seen_before
                                            ? ctx->account_status_states[account]
                                            : dztrader::AccountState::LoggingIn;  // 首见不计翻转
    const bool flip_to_ready = seen_before && prev == dztrader::AccountState::Offline &&
                               st.state == dztrader::AccountState::Ready;
    ctx->account_status_states[account] = st.state;
    if (!flip_to_ready) {
        return;
    }
    // Offline→Ready: 该账户数据被整体重建 (td 重启/重连重登收尾)。重查 DB 新水位
    // (PositionRebuild 删行后可能低于在线 last_applied) + reset_account 复位 last_applied,
    // 使复用 seq 的新帧不再被旧 last_applied 拦截。
    const uint64_t w = rebuild_watermark(account);
    ctx->ingest_gate.reset_account(account, w);
    // 作废在途 gap 重试: 旧 regime 的回补区间在新水位下无意义, 暂存帧/触发帧不得在
    // 重置后补发 (否则旧状态覆盖新状态)。
    if (ctx->gap_retry.active && ctx->gap_retry.account_id == account) {
        std::cerr << "ingest gap retry cancelled on account status flip to ready" << '\n';
        ctx->gap_retry.clear();
    }
    std::cerr << (std::string("ingest gate reset on 2018 offline->ready: account=") + account)
              << '\n';
}

/// 断档回补重试上限 (契约 td-data-sync §5 "几十 ms 短重试; 耗尽放行"):
/// 无 sleep 设计 (dz_next_event 热路径不能阻塞), 每次调用查一次库, 上限耗尽后
/// 按"崩溃丢失"放行触发帧 + ERROR 日志。
constexpr uint32_t kGapRetryMax = 10;

/// gap 区间四表查询结果 (每表独立容错: 表缺失/查询失败置 ok=false, 该表按 0 行
/// 参与覆盖判定 — 库不完整时其余表仍可覆盖, 行数不足时则值得重试)。
struct GapBackfillRows {
    DbQueryResult orders;
    DbQueryResult trades;
    DbQueryResult positions;
    DbQueryResult accounts;
    bool orders_ok = false;
    bool trades_ok = false;
    bool positions_ok = false;
    bool accounts_ok = false;
};

/// 查询 gap 区间四表行 (不转换不入缓冲)。
GapBackfillRows query_gap_tables(dztrader::Database* db,
                                 const std::string& account_id,
                                 uint64_t from,
                                 uint64_t to) {
    const auto query_table = [&](const char* resource, bool* ok) -> DbQueryResult {
        try {
            *ok = true;
            return strategy_api_internal::db_query_seq_range(db, resource, account_id, from, to);
        } catch (const std::exception& e) {
            std::cerr << (std::string("ingest backfill table skipped: ") + e.what()) << '\n';
            return DbQueryResult{};
        }
    };
    GapBackfillRows rows;
    rows.orders = query_table("order", &rows.orders_ok);
    rows.trades = query_table("trade", &rows.trades_ok);
    rows.positions = query_table("position", &rows.positions_ok);
    rows.accounts = query_table("trading_account", &rows.accounts_ok);
    return rows;
}

/// 覆盖判定 (契约 td-data-sync §5): 追加流 + 绝对态容差。
/// 四表共享一个 seq 取号器, 区间内每个 seq 恰有一行落在某表。
/// - 追加流 (orders/trades) 不删行: 四表总行数 ≥ 区间宽 = 区间每个 seq 恰有一行
///   (含绝对态现存的) 即精确覆盖;
/// - 绝对态 (positions/trading_accounts) 存在 PositionRebuild 删行语义
///   (td_persist_writer.cpp DELETE), 被删行在 DB 无行 → 行数 < span 会误判未覆盖 →
///   10 次重试耗尽放行且不回补现存行 (追加流缺条)。放宽: 该账户当前 MAX(seq)
///   (四表聚合, 与 W 同语义) ≥ gap 上界即视为覆盖 — 缺的中间 seq 是被删的历史行,
///   当前态已到位。persist 单写者 FIFO 提交: 有 ≥ 上界的行提交 ⇒ 区间内缺席行永久
///   缺席 (删行或崩溃丢失), 重试无益, 直接回补现存行更优。
bool gap_covered(dztrader::Database* db,
                 const GapBackfillRows& rows,
                 const std::string& account_id,
                 uint64_t from,
                 uint64_t to) {
    const uint64_t span = to - from + 1;
    const uint64_t total = rows.orders.rows.size() + rows.trades.rows.size() +
                           rows.positions.rows.size() + rows.accounts.rows.size();
    if (total >= span) {
        return true;
    }
    uint64_t account_max = 0;
    for (const char* resource : {"order", "trade", "position", "trading_account"}) {
        try {
            account_max = std::max(account_max, strategy_api_internal::db_query_account_max_seq(
                                                    db, resource, account_id));
        } catch (const std::exception&) {
            continue;  // 表缺失/查询失败: 跳过该表 (容差聚合逐表容错)
        }
    }
    return account_max >= to;
}

/// 断档回补单次快照查询 + 覆盖判定 (begin_snapshot 只读快照, 与水位装载同型):
/// 范围行查询 + 绝对态容差聚合查询必须共享同一快照 — 否则写端在范围查询后、容差聚合前
/// 提交区间内行, 容差聚合见新行 (account_max ≥ 上界) 判覆盖, 而范围行仍缺该行 →
/// 回补缺条 (该行 seq ≤ W 被过滤, 追加流永久缺)。单快照使两查询同视图, 写端短暂阻塞
/// 由 busy_timeout=5000 吸收。返回 true = 覆盖; rows 为同快照的范围行结果。
bool gap_covered_snapshot(dztrader::Database* db,
                          GapBackfillRows* rows,
                          const std::string& account_id,
                          uint64_t from,
                          uint64_t to) {
    // 快照作用域覆盖范围查询 + 覆盖判定聚合; 作用域结束 (析构) 即结束只读事务。
    auto snapshot = strategy_api_internal::trade_session(*db).begin_snapshot();
    *rows = query_gap_tables(db, account_id, from, to);
    return gap_covered(db, *rows, account_id, from, to);
}

/// 回补帧入 replay 缓冲 (覆盖确认后调用): 查询结果转 OrderReport/TradeReport 等回报填 seq 入缓冲。
/// 行序 = seq 序 (db_query_seq_range ORDER BY seq ASC), 各表内部有序; 跨表简化为逐表入缓冲,
/// 每表内部 seq 序 (回补消费端按帧类型独立, 不要求跨表严格交错)。
/// 返回 false = 缓冲溢出 (gap 区间过宽, 回补被截断)。
bool enqueue_gap_rows(dztrader::Context* ctx, const GapBackfillRows& rows) {
    bool ok = true;
    // orders -> dztrader::OrderReport (帧 dztrader::FRAME_ORDER_REPORT)
    {
        const DbQueryResult& result = rows.orders;
        const ColumnMap cols(result);
        const auto acct_c = cols.idx("account_id", 0);
        const auto date_c = cols.idx("date", 1);
        const auto oid_c = cols.idx("order_id", 2);
        const auto sid_c = cols.idx("strategy_id", 3);
        const auto inst_c = cols.idx("instrument_id", 4);
        const auto exch_c = cols.idx("exchange_id", 5);
        const auto dir_c = cols.idx("direction", 6);
        const auto pe_c = cols.idx("position_effect", 7);
        const auto pt_c = cols.idx("price_type", 8);
        const auto st_c = cols.idx("status", 9);
        const auto pr_c = cols.idx("price", 10);
        const auto vol_c = cols.idx("volume", 11);
        const auto vt_c = cols.idx("volume_traded", 12);
        const auto time_c = cols.idx("time", 14);
        const auto avg_c = cols.idx("avg_price", 15);
        const auto seq_c = cols.idx("seq", 16);
        for (const Row& row : result.rows) {
            dztrader::OrderReport rpt{};
            dztrader::copy_string(rpt.account_id, row_string(row, acct_c), true);
            dztrader::copy_string(rpt.instrument_id, row_string(row, inst_c), true);
            dztrader::copy_string(rpt.exchange_id, row_string(row, exch_c), true);
            dztrader::copy_string(rpt.strategy_id, row_string(row, sid_c), true);
            rpt.order_id = row_int64(row, oid_c);
            rpt.direction = static_cast<dztrader::Direction>(row_char_code(row, dir_c));
            rpt.position_effect = static_cast<dztrader::PositionEffect>(row_char_code(row, pe_c));
            rpt.price_type = static_cast<dztrader::PriceType>(row_char_code(row, pt_c));
            rpt.status = static_cast<dztrader::OrderStatus>(row_char_code(row, st_c));
            rpt.price = row_double(row, pr_c);
            rpt.volume = static_cast<dztrader::Volume>(row_int64(row, vol_c));
            rpt.volume_traded = static_cast<dztrader::Volume>(row_int64(row, vt_c));
            rpt.date = strategy_api_internal::parse_trading_day(row_string(row, date_c));
            // DB time 列即交易所真实时钟秒 (与实时帧同表示), avg_price 为派生列
            rpt.time = dztrader::Time{static_cast<int32_t>(row_int64(row, time_c))};
            rpt.avg_price = row_double(row, avg_c);
            rpt.seq = static_cast<uint64_t>(row_int64(row, seq_c));
            ok = ctx->enqueue_replay_frame(dztrader::FRAME_ORDER_REPORT, &rpt, sizeof(rpt)) && ok;
        }
    }
    // trades -> dztrader::TradeReport (帧 dztrader::FRAME_TRADE_REPORT)
    {
        const DbQueryResult& result = rows.trades;
        const ColumnMap cols(result);
        const auto acct_c = cols.idx("account_id", 0);
        const auto date_c = cols.idx("date", 1);
        const auto tid_c = cols.idx("trade_id", 2);
        const auto oid_c = cols.idx("order_id", 3);
        const auto sid_c = cols.idx("strategy_id", 4);
        const auto inst_c = cols.idx("instrument_id", 5);
        const auto exch_c = cols.idx("exchange_id", 6);
        const auto dir_c = cols.idx("direction", 7);
        const auto pe_c = cols.idx("position_effect", 8);
        const auto pr_c = cols.idx("price", 9);
        const auto vol_c = cols.idx("volume", 10);
        const auto time_c = cols.idx("time", 11);
        const auto seq_c = cols.idx("seq", 12);
        for (const Row& row : result.rows) {
            dztrader::TradeReport rpt{};
            dztrader::copy_string(rpt.account_id, row_string(row, acct_c), true);
            dztrader::copy_string(rpt.instrument_id, row_string(row, inst_c), true);
            dztrader::copy_string(rpt.exchange_id, row_string(row, exch_c), true);
            dztrader::copy_string(rpt.strategy_id, row_string(row, sid_c), true);
            dztrader::copy_string(rpt.trade_id, row_string(row, tid_c), true);
            rpt.order_id = row_int64(row, oid_c);
            rpt.direction = static_cast<dztrader::Direction>(row_char_code(row, dir_c));
            rpt.position_effect = static_cast<dztrader::PositionEffect>(row_char_code(row, pe_c));
            rpt.price = row_double(row, pr_c);
            rpt.volume = static_cast<dztrader::Volume>(row_int64(row, vol_c));
            rpt.date = strategy_api_internal::parse_trading_day(row_string(row, date_c));
            rpt.time = dztrader::Time{static_cast<int32_t>(row_int64(row, time_c))};
            rpt.seq = static_cast<uint64_t>(row_int64(row, seq_c));
            ok = ctx->enqueue_replay_frame(dztrader::FRAME_TRADE_REPORT, &rpt, sizeof(rpt)) && ok;
        }
    }
    // positions -> dztrader::PositionInfo (帧 dztrader::FRAME_POSITION_INFO)
    {
        const DbQueryResult& result = rows.positions;
        const ColumnMap cols(result);
        const auto acct_c = cols.idx("account_id", 0);
        const auto date_c = cols.idx("date", 1);
        const auto inst_c = cols.idx("instrument_id", 2);
        const auto exch_c = cols.idx("exchange_id", 3);
        const auto dir_c = cols.idx("direction", 4);
        const auto vol_c = cols.idx("volume", 5);
        const auto fz_c = cols.idx("frozen_volume", 6);
        const auto td_c = cols.idx("today_volume", 7);
        const auto yd_c = cols.idx("yd_volume", 8);
        const auto pr_c = cols.idx("price", 9);
        const auto opr_c = cols.idx("open_price", 10);
        const auto seq_c = cols.idx("seq", 11);
        for (const Row& row : result.rows) {
            dztrader::PositionInfo rpt{};
            dztrader::copy_string(rpt.account_id, row_string(row, acct_c), true);
            dztrader::copy_string(rpt.instrument_id, row_string(row, inst_c), true);
            dztrader::copy_string(rpt.exchange_id, row_string(row, exch_c), true);
            rpt.direction = static_cast<dztrader::Direction>(row_char_code(row, dir_c));
            rpt.volume = row_int64(row, vol_c);
            rpt.frozen_volume = row_int64(row, fz_c);
            rpt.today_volume = row_int64(row, td_c);
            rpt.yd_volume = row_int64(row, yd_c);
            rpt.price = row_double(row, pr_c);
            rpt.open_price = row_double(row, opr_c);
            rpt.date = strategy_api_internal::parse_trading_day(row_string(row, date_c));
            rpt.seq = static_cast<uint64_t>(row_int64(row, seq_c));
            ok = ctx->enqueue_replay_frame(dztrader::FRAME_POSITION_INFO, &rpt, sizeof(rpt)) && ok;
        }
    }
    // trading_accounts -> dztrader::TradingAccount (帧 dztrader::FRAME_TRADING_ACCOUNT)
    {
        const DbQueryResult& result = rows.accounts;
        const ColumnMap cols(result);
        const auto acct_c = cols.idx("account_id", 0);
        const auto date_c = cols.idx("date", 1);
        const auto seq_c = cols.idx("seq", 10);
        for (const Row& row : result.rows) {
            dztrader::TradingAccount rpt{};
            dztrader::copy_string(rpt.account_id, row_string(row, acct_c), true);
            rpt.balance = row_double(row, cols.idx("balance", 2));
            rpt.available = row_double(row, cols.idx("available", 3));
            rpt.frozen = row_double(row, cols.idx("frozen", 4));
            rpt.commission = row_double(row, cols.idx("commission", 5));
            rpt.margin = row_double(row, cols.idx("margin", 6));
            rpt.withdraw_quota = row_double(row, cols.idx("withdraw_quota", 7));
            rpt.deposit = row_double(row, cols.idx("deposit", 8));
            rpt.withdraw = row_double(row, cols.idx("withdraw", 9));
            rpt.date = strategy_api_internal::parse_trading_day(row_string(row, date_c));
            rpt.seq = static_cast<uint64_t>(row_int64(row, seq_c));
            ok =
                ctx->enqueue_replay_frame(dztrader::FRAME_TRADING_ACCOUNT, &rpt, sizeof(rpt)) && ok;
        }
    }
    return ok;
}

/// 补发被拦截的触发帧 + 重试期间暂存的后续帧 (回补完整或重试耗尽时, 经 replay 缓冲
/// 前置派发)。调用方 (drive_gap_retry) 先入回补行再调用本函数 → 派发序 = 回补行 →
/// 触发帧 → 暂存帧 (按 seq 序, 终检发现 B)。返回 false = 缓冲溢出 (触发帧/暂存帧被丢弃,
/// 宁缺勿乱)。
bool release_held_trigger(dztrader::Context* ctx) {
    auto& rt = ctx->gap_retry;
    bool ok = true;
    if (rt.trigger_payload.empty()) {
        // 防御: 无暂存触发帧 (理论不可达) — 仍派发暂存帧, 不整体跳过
    } else if (!ctx->enqueue_replay_frame(rt.trigger_type, rt.trigger_payload.data(),
                                          static_cast<uint32_t>(rt.trigger_payload.size()))) {
        std::cerr << "ingest gap retry trigger release dropped (replay buffer full)" << '\n';
        ok = false;
    }
    for (const auto& sf : rt.staged_frames) {
        if (!ctx->enqueue_replay_frame(sf.type, sf.payload.data(),
                                       static_cast<uint32_t>(sf.payload.size()))) {
            std::cerr << "ingest gap retry staged frame dropped (replay buffer full)" << '\n';
            ok = false;
        }
    }
    return ok;
}

/// 断档回补重试驱动 (每次调用尝试一次; 由 dz_next_event 入口与后续 ingest 调用驱动):
/// 覆盖 → 回补行 + 暂存触发帧 + 暂存后续帧入 replay 缓冲 (按 seq 序: 回补行 → 触发帧 →
/// 暂存帧), 重试结束; 仍不足 → 计数, 耗尽 (kGapRetryMax) → ERROR + 放行触发帧 + 暂存帧
/// (按"崩溃丢失", 契约 §5.2)。终检发现 B: 释放顺序必须回补行在前 (seq 最小), 否则
/// 同键旧状态覆盖新状态; 暂存帧最后 (seq 最大), 后续帧不回退。
void drive_gap_retry(dztrader::Context* ctx) {
    auto& rt = ctx->gap_retry;
    if (!rt.active) {
        return;
    }
    bool covered = false;
    bool enqueued = false;
    dztrader::Database* db = open_td_db();
    if (db != nullptr) {
        GapBackfillRows rows;
        covered = gap_covered_snapshot(db, &rows, rt.account_id, rt.from, rt.to);
        if (covered) {
            // 回补行先入缓冲 (seq 最小), 再释放触发帧 + 暂存帧 (seq 更大) —
            // 派发序 = 回补行 → 触发帧 → 暂存帧 = 按 seq 序 (终检发现 B)。
            enqueued = enqueue_gap_rows(ctx, rows);
            release_held_trigger(ctx);
        }
    }
    if (covered && enqueued) {
        std::cerr << "ingest gap backfill retry covered, trigger released" << '\n';
        rt.clear();
        return;
    }
    if (covered && !enqueued) {
        // 覆盖但缓冲溢出 (回补被截断): 与首次溢出语义一致, 不再重试
        // (缓冲已满, 再查同区间仍溢出)。
        std::cerr << "ingest gap backfill retry overflow, give up retry" << '\n';
        rt.clear();
        return;
    }
    if (++rt.attempts >= kGapRetryMax) {
        std::cerr
            << "ingest gap backfill retry exhausted, release trigger frame (treat as crash loss)"
            << '\n';
        release_held_trigger(ctx);
        rt.clear();
    }
}

/// 断档回补入口: 处理 gate 新检测的 gap (首帧) 与既有重试 (每次调用尝试一次)。
/// 返回 false = 触发帧被拦截:
///   - 重试开始 (覆盖不足, persist 在途窗口): 触发帧暂存, 待回补完整/耗尽时补发;
///   - 重试在途 (终检发现 B): 后续帧暂存而非放行 — 直接放行会插到回补帧之前,
///     同键时旧状态覆盖新状态且无再修复; 统一暂存, 覆盖后按 seq 序派发;
///   - 缓冲溢出 (gap 区间过宽, 回补被截断): 既有语义, 宁缺勿乱。
/// 触发帧参数供暂存补发 (payload 副本; 仅 gap 检测帧传入, 后续帧传 nullptr — 后续帧
/// 经 active 分支按完整帧暂存, 无需单独参数)。
bool handle_gap(dztrader::Context* ctx, const std::byte* trigger_frame) {
    if (ctx->gap_retry.active) {
        // 重试在途: 本帧 (seq > 触发帧) 不得直接放行 — 直接放行会让新状态帧先于
        // 回补的旧状态帧到达, 同键 (同 order_id) 时回补旧状态覆盖新状态且无再修复
        // (终检发现 B)。统一暂存 (经 trigger_frame 的完整帧 payload 副本), 覆盖/耗尽
        // 时按 seq 序 (回补行 → 触发帧 → 暂存帧) 经 replay 缓冲派发。
        // 暂存帧已在 ingest_td_frame 的 admit 阶段推进 last_applied, 派发时不再过
        // ingest (与触发帧补发同语义), 天然 seq 序。
        if (trigger_frame != nullptr) {
            const shm::FrameView view(trigger_frame);
            if (!ctx->gap_retry.stage(
                    view.type(), trigger_frame + sizeof(dztrader::FrameHeader),
                    static_cast<uint32_t>(view.frame_size() - sizeof(dztrader::FrameHeader)))) {
                std::cerr << "ingest gap retry staged frame overflow, drop frame" << '\n';
            }
        }
        // 每次调用顺带驱动一次重试 (无新 gap — gate 的 pending_gap 已被首次尝试消费)。
        drive_gap_retry(ctx);
        return false;  // 拦截本帧 (宁缺勿乱: 本帧与回补帧的 seq 序不可被破坏)
    }
    auto gap = ctx->ingest_gate.take_pending_gap();
    if (!gap.has_value()) {
        return true;
    }
    dztrader::Database* db = open_td_db();
    if (db == nullptr) {
        std::cerr << "ingest gap but td db unavailable, skip backfill" << '\n';
        return true;  // 无库: 不拦截触发帧 (降级全放行语义)
    }
    GapBackfillRows rows;
    if (!gap_covered_snapshot(db, &rows, gap->account_id, gap->from, gap->to)) {
        // 行数不足以覆盖 gap 区间 (触发帧到达 ≠ persist 已提交): 保留 gap 重试,
        // 拦截触发帧 (宁缺勿乱), 每次调用重试一次直至覆盖或耗尽 (契约 §5.2)。
        if (trigger_frame != nullptr) {
            const shm::FrameView view(trigger_frame);
            ctx->gap_retry.begin(
                gap->account_id, gap->from, gap->to, view.type(),
                trigger_frame + sizeof(dztrader::FrameHeader),
                static_cast<uint32_t>(view.frame_size() - sizeof(dztrader::FrameHeader)));
        }
        std::cerr << "ingest gap backfill incomplete (rows not committed yet), will retry" << '\n';
        return false;
    }
    if (!enqueue_gap_rows(ctx, rows)) {
        return false;  // 缓冲溢出: 拦截触发帧, 宁缺勿乱 (不重试, 缓冲已满)
    }
    // 回补行已入 replay。本帧继续走 dispatch (定向过滤/成交去重), 随后由
    // dz_next_event 暂存为延迟触发帧, replay 清空后再交付 (回补行 → 触发帧,
    // 契约 td-data-sync §回补交付序)。
    return true;
}

/// 单帧 TD ingest 过滤 + 断档回补 (dztrader::FRAME_ORDER_REPORT-dztrader::FRAME_TRADING_ACCOUNT
/// 共用): 先 detect_reset (倒退) 后 admit (W 过滤), kSkip 拦截; gap 时查库填 replay 缓冲。 返回
/// true = 通过 ingest (调用方再做策略定向/放行)。
template <typename ReportT>
bool ingest_td_frame(dztrader::Context* ctx, const std::byte* frame) {
    const shm::FrameView view(frame);
    if (view.frame_size() < sizeof(dztrader::FrameHeader) + sizeof(ReportT)) {
        return false;  // 截断帧防御: 读不出 payload 的帧一律拦截
    }
    // 终检发现 C【Important】: 帧头损坏/版本错配的更大帧 (frame_size 无上界) 在回补
    // 暂存/回放路径会按全量 payload memcpy 越界写坏相邻槽。ingest 层统一加上界钳制:
    // payload 超 replay 槽联合容量 (最大 OrderReport) 即拦截 + 日志 (宁缺勿乱)。
    if (view.frame_size() >
        sizeof(dztrader::FrameHeader) + dztrader::Context::REPLAY_FRAME_MAX_PAYLOAD) {
        std::cerr << "ingest td frame payload exceeds replay slot capacity, frame dropped" << '\n';
        return false;
    }
    const auto& v = view.payload<ReportT>();
    if (ctx->ingest_gate.detect_reset(v.account_id, v.seq)) {
        const uint64_t w = rebuild_watermark(v.account_id);
        ctx->ingest_gate.reset_account(v.account_id, w);
        // 终检发现 D: 重置路径作废该账户在途 gap 重试 — 旧 regime 的回补区间
        // (回补行/触发帧/暂存帧) 在新水位下无意义, 不得在重置后补发 (旧状态覆盖新状态)。
        if (ctx->gap_retry.active && ctx->gap_retry.account_id == v.account_id) {
            std::cerr << "ingest gap retry cancelled on account reset" << '\n';
            ctx->gap_retry.clear();
        }
    }
    if (ctx->ingest_gate.admit(v.account_id, v.seq) == TdIngestGate::Verdict::kSkip) {
        return false;
    }
    // 回补处理: 覆盖不足 → 触发帧拦截暂存重试; 缓冲溢出 (gap 过宽) → 拦截触发帧,
    // 宁缺勿乱 (见 handle_gap/enqueue 注释)。
    if (!handle_gap(ctx, frame)) {
        return false;
    }
    return true;
}

}  // namespace

/* ── 生命周期 ── */

DZ_API dztrader::Context* dz_init(void) {
    dztrader::Context*& context = context_registry();
    if (context != nullptr) {
        LastError::set(dztrader::ErrorCode::StrategyAlreadyInitialized, "dz_init called twice");
        return nullptr;
    }
    try {
        context = new dztrader::Context();  // NOLINT
        // TD ingest 水位装载: 尝试打开 td 库查 W 填 gate; 失败/无库降级为不过滤全放行
        // (日志注明, 见 load_all_watermarks)。降级不视为 init 失败。
        load_all_watermarks(context);
        return context;
    } catch (const Exception& e) {
        LastError::set(e.code(), e.what());
    } catch (const std::exception& e) {
        LastError::set(dztrader::ErrorCode::Internal, e.what());
    } catch (...) {
        LastError::set(dztrader::ErrorCode::Internal, "unknown exception");
    }
    return nullptr;
}

DZ_API void dz_release(dztrader::Context* ctx) {
    // 契约(api.h 句柄契约): dz_release 恰好一次, 且只能传当前会话句柄。
    // NULL 为 no-op; 非当前句柄/重复释放属 UB, 不设防。
    if (ctx == nullptr) {
        return;
    }
    dztrader::Context*& context = context_registry();
    if (ctx == context) {
        context = nullptr;  // 先清登记再 delete
    }
    delete ctx;  // NOLINT
}

/* ── 等待 / 事件读取 ── */

namespace {

/// dz_next_event 单次调用连续消费内部帧的上限 (防内部帧洪峰饿死 dz_next_md)
constexpr uint32_t kMaxInternalFramesPerCall = 32;

/// TD 回报定向过滤: payload.strategy_id == 本策略裸名才放行。
/// 空 strategy_id (外部单/手工单, 非任何策略所下) 与非本策略回报一律拦截。
template <typename ReportT>
bool is_own_report(const dztrader::Context* ctx, const std::byte* frame) noexcept {
    const shm::FrameView view(frame);
    if (view.frame_size() < sizeof(dztrader::FrameHeader) + sizeof(ReportT)) {
        return false;  // 截断帧防御: 读不出 payload 的帧一律拦截
    }
    const auto& rpt = view.payload<ReportT>();
    return std::string_view(rpt.strategy_id) == std::string_view(ctx->strategy_id);
}

/// 取出下一条本策略可见的回补帧: ORDER/TRADE 按 strategy_id 定向丢弃他策略/外部单,
/// 其余帧类型原样返回。无可用回补帧返回 nullptr。
const void* pop_own_replay_frame(dztrader::Context* ctx) {
    for (;;) {
        const void* replay = ctx->pop_replay_frame();
        if (replay == nullptr) {
            return nullptr;
        }
        const auto* bytes = static_cast<const std::byte*>(replay);
        const dztrader::FrameType rtype = shm::FrameView(bytes).type();
        if (rtype == dztrader::FRAME_ORDER_REPORT) {
            if (!is_own_report<dztrader::OrderReport>(ctx, bytes)) {
                continue;  // 他策略/外部单回补: 定向丢弃
            }
        } else if (rtype == dztrader::FRAME_TRADE_REPORT) {
            if (!is_own_report<dztrader::TradeReport>(ctx, bytes)) {
                continue;
            }
        }
        return replay;
    }
}

/// NOTIFY_MD_STARTED 自动补订阅 (定义见 write_subscribe_req 之后)
void on_md_started_internal(dztrader::Context* ctx, const std::byte* frame);

/// 变长 ext_inst 帧防御: 校验帧长可容纳 ext 头、data_size 不越帧尾、instance_id 有终止符。
/// 边界/instance_id 判定复用公开头 dztrader/io/ext_inst_frame.h（与 master / dzweb /
/// 策略引擎同一实现）；本函数只保留 SDK 侧诊断文案与布尔返回语义。
/// 返回 false 表示坏帧 (已诊断), 调用方直接丢弃。
bool valid_ext_inst_frame(const std::byte* frame, const char* what) noexcept {
    const auto check = io::check_ext_inst_frame(frame, false);
    const shm::FrameView view(frame);
    switch (check.status) {
        case io::ExtInstFrameStatus::FrameTooShort:
            std::cerr << std::format(
                             "frame dropped | reason=frame_too_short frame={} frame_size={}", what,
                             view.frame_size())
                      << '\n';
            return false;
        case io::ExtInstFrameStatus::PayloadOutOfFrame:
            std::cerr << std::format(
                             "frame dropped | reason=payload_out_of_frame frame={} frame_size={} "
                             "data_size={}",
                             what, view.frame_size(), check.data_size)
                      << '\n';
            return false;
        case io::ExtInstFrameStatus::InstanceIdNotTerminated:
            std::cerr << std::format(
                             "frame dropped | reason=instance_id_not_terminated frame={} "
                             "frame_size={}",
                             what, view.frame_size())
                      << '\n';
            return false;
        case io::ExtInstFrameStatus::InstanceIdEmpty:
        case io::ExtInstFrameStatus::Ok:
            break;  // require_non_empty_instance_id=false：空 instance_id 不判坏帧
    }
    return true;
}

/// 单帧分派: 用户帧返回 true (放行给策略用户), 其余返回 false (SDK 内部消费/丢弃)。
/// 逐帧类型 switch, 替代原 is_user_frame 白名单 + handle_internal_frame 双开关。
bool dispatch_frame(dztrader::Context* ctx, const std::byte* frame, dztrader::FrameType type) {
    switch (type) {
        case dztrader::FRAME_ORDER_REPORT:
            if (!ingest_td_frame<dztrader::OrderReport>(ctx, frame)) {
                return false;
            }
            return is_own_report<dztrader::OrderReport>(ctx, frame);
        case dztrader::FRAME_TRADE_REPORT:
            if (!ingest_td_frame<dztrader::TradeReport>(ctx, frame)) {
                return false;
            }
            // 定向过滤先行 (strategy_id 不匹配/空不污染去重段), 再成交去重二道防线。
            if (!is_own_report<dztrader::TradeReport>(ctx, frame)) {
                return false;
            }
            return admit_trade_report(ctx, shm::FrameView(frame).payload<dztrader::TradeReport>());
        case dztrader::FRAME_UI_INPUT:
            // 定向帧: 仅 instance_id == 裸策略 ID 的属于本策略
            if (!valid_ext_inst_frame(frame, "ui_input")) {
                return false;
            }
            return std::string_view(shm::FrameView(frame).ext_inst_id()) == ctx->strategy_id;
        case dztrader::FRAME_SHUTDOWN:
            if (!valid_ext_inst_frame(frame, "shutdown")) {
                return false;
            }
            if (std::string_view(shm::FrameView(frame).ext_inst_id()) == ctx->strategy_id) {
                ctx->internal_cleanup_on_shutdown();  // 内部清理后再放行
                return true;
            }
            return false;
        case dztrader::FRAME_PRELOAD_EVENT_SHM: {
            const shm::FrameView view(frame);
            const auto& params = view.payload<dztrader::ShmPreload>();
            ctx->internal_event_preload = params;  // 覆盖参数槽 (只保留最新)
            ctx->schedule_internal_preload(dztrader::Context::INTERNAL_TOKEN_EVENT,
                                           dztrader::core::random_jitter(0, 5000));
            return false;
        }
        case dztrader::FRAME_PRELOAD_MD_SHM: {
            const shm::FrameView view(frame);
            // 仅本策略绑定的行情源 (instance_id = 行情通道名)
            if (std::string_view(view.ext_inst_id()) != ctx->md_source_name) {
                return false;
            }
            if (view.ext_inst_payload_size() < sizeof(dztrader::ShmPreload)) {
                return false;
            }
            const auto& params =
                *reinterpret_cast<const dztrader::ShmPreload*>(view.ext_inst_payload());
            ctx->internal_md_preload = params;  // 覆盖参数槽 (只保留最新)
            ctx->schedule_internal_preload(dztrader::Context::INTERNAL_TOKEN_MD,
                                           dztrader::core::random_jitter(0, 5000));
            return false;
        }
        case dztrader::FRAME_UPDATE_SHM_EVENT_SUBSCRIBER:
            ctx->event_writer.refresh_subscribers();
            return false;
        case dztrader::FRAME_NOTIFY_MD_STARTED:
            on_md_started_internal(ctx, frame);
            return false;
        case dztrader::FRAME_NOTIFY_MD_STOPPED:
            // 行情源停止通知: 非策略可见 (reader 保持打开, 重启后由 SDK 自动补订阅);
            // 显式列出避免依赖 default 语义 (契约 md-subscription)
            return false;
        // 以下持仓/资金/账户状态帧不按策略过滤, 全量放行 (UI 域 TD 帧已在上方丢弃):
        // dztrader::FRAME_POSITION_INFO/dztrader::FRAME_TRADING_ACCOUNT 为 ingest 帧 (含
        // seq/account_id): 完整帧过 gate (W 过滤/断档/倒退), 截断帧保持透传 (既有语义:
        // 不按策略过滤, 引擎侧 payload_size_matches 丢弃)。
        case dztrader::FRAME_POSITION_INFO: {
            const shm::FrameView view(frame);
            if (view.frame_size() <
                sizeof(dztrader::FrameHeader) + sizeof(dztrader::PositionInfo)) {
                return true;  // 截断: 不透传 payload, 保持全量放行语义
            }
            return ingest_td_frame<dztrader::PositionInfo>(ctx, frame);
        }
        case dztrader::FRAME_TRADING_ACCOUNT: {
            const shm::FrameView view(frame);
            if (view.frame_size() <
                sizeof(dztrader::FrameHeader) + sizeof(dztrader::TradingAccount)) {
                return true;  // 截断: 不透传 payload, 保持全量放行语义
            }
            return ingest_td_frame<dztrader::TradingAccount>(ctx, frame);
        }
        case dztrader::FRAME_ACCOUNT_STATUS: {
            // 2018 携带日期 `date`（dztrader::AccountStatus.date, Offline 为 0）:
            // 驱动 gate 交易日切换清旧日去重段 (契约 strategy "成交去重…交易日切换清理")。
            // 截断帧防御: 读不出 payload 不驱动 (仍全量放行, 引擎侧 payload_size_matches 丢弃)。
            const shm::FrameView view(frame);
            if (view.frame_size() >=
                sizeof(dztrader::FrameHeader) + sizeof(dztrader::AccountStatus)) {
                const auto& st = view.payload<dztrader::AccountStatus>();
                on_account_status_date(ctx, st);
                // 终检发现 D: Offline→Ready 翻转触发该账户 gate 重置 + 清 gap_retry
                // (td 重启复用 seq 吞新事件的自愈, 与 dzweb 2018 重建对齐)。
                on_account_status_gate_reset(ctx, st);
            }
            return true;  // 2018 仍全量放行给策略用户 (on_account_status 回调, 引擎测试覆盖)
        }
        // UI 域 TD 帧 (风控拒绝/出入金/改密): 非策略可见, SDK 直接丢弃
        // (契约 td-risk-reject "非策略可见: 策略 SDK 直接丢弃"; 拒单信息由 ORDER_REPORT 提供)
        case dztrader::FRAME_TD_RISK_REJECT:
        case dztrader::FRAME_TD_TRANSFER_REQ:
        case dztrader::FRAME_TD_TRANSFER_RSP:
        case dztrader::FRAME_TD_TRANSFER_RTN:
        case dztrader::FRAME_TD_PASSWORD_UPDATE_REQ:
        case dztrader::FRAME_TD_PASSWORD_UPDATE_RSP:
        case dztrader::FRAME_TD_REFRESH_REQ:  // 契约 td-refresh: 策略侧不可见（dzweb↔td 内部帧）
        // 契约 td-order「批量撤单」：dzweb↔td 内部帧，策略侧不可见（策略撤单走
        // `dz_cancel_order` 写 TD_ORDER_CANCEL_REQ，结果由 ORDER_REPORT 表达）
        case dztrader::FRAME_TD_BATCH_CANCEL_REQ:
        case dztrader::FRAME_TD_BATCH_CANCEL_RSP:
        // 契约 td-account-ops「银行余额查询」：dzweb↔td 内部帧，策略侧不可见
        case dztrader::FRAME_TD_BANK_BALANCE_REQ:
        case dztrader::FRAME_TD_BANK_BALANCE_RSP:
            return false;
        default:
            return false;  // 其余平台帧 (日志/SHM 配置/进程控制/TD 控制帧等) 丢弃
    }
}

}  // namespace

DZ_API void dz_wait(dztrader::Context* ctx) {
    // 纯等待: 不做任何定时器计算与触发 (唯一推进点在 dz_next_event)。
    // 定时器是事件流的一部分, 契约要求策略调用 dz_next_event 消费;
    // 不调用则不触发, 不设防。
    if (ctx->has_pending_timers()) {
        const uint32_t timeout_ms = ctx->next_timer_wait_ms();
        if (timeout_ms == 0) {
            return;  // 已到期: 免一次 syscall, 立即返回, 由 dz_next_event 触发
        }
        static_assert(noexcept(ctx->sem.wait_for(timeout_ms)));
        (void)ctx->sem.wait_for(timeout_ms);
    } else {
        static_assert(noexcept(ctx->sem.wait()));
        ctx->sem.wait();
    }
}

DZ_API const dztrader::FrameHeader* dz_next_event(dztrader::Context* ctx) {
    // 处理优先级: 回补帧 > 延迟触发帧 > 用户帧 > 定时器帧 > 内部帧。
    // 回补帧 (断档回补合成的 OrderReport/TradeReport 等回报) 前置 FIFO 派发: 先于任何 shm 实时帧,
    // 交付序 = 回补行 → 触发帧 → 暂存帧 (契约 td-data-sync §回补交付序:
    // 同键时回补旧状态不得覆盖新状态)。
    // 回补帧已过 ingest gate (W/断档/去重), 不再重复过滤; 但
    // dztrader::FRAME_ORDER_REPORT/dztrader::FRAME_TRADE_REPORT 仍按 strategy_id 定向
    // (回补查询按账户全量, 含他策略/外部单, 仅本策略放行)。 断档回补重试驱动 (契约 td-data-sync
    // §5): 回补不足时每次调用查一次库 (无 sleep, 调用间隔即天然"短重试"间隔); 成功/耗尽后触发帧 +
    // 回补帧经 下面的 replay FIFO 前置派发。置于 replay 消费前, 使结果本次即可见。
    if (ctx->gap_retry.active) {
        try {
            drive_gap_retry(ctx);
        } catch (const std::exception& e) {
            std::cerr << (std::string("gap retry drive failed: ") + e.what()) << '\n';
        } catch (...) {
            std::cerr << "gap retry drive failed: unknown exception" << '\n';
        }
    }
    if (const void* replay = pop_own_replay_frame(ctx); replay != nullptr) {
        return static_cast<const dztrader::FrameHeader*>(replay);
    }
    // 首次覆盖路径的触发帧: 已通过 dispatch (含成交去重), 但回补行先派发 —
    // replay 清空前暂存, 避免新状态先于回补旧状态到达。
    if (ctx->has_deferred_user_frame) {
        ctx->has_deferred_user_frame = false;
        return reinterpret_cast<const dztrader::FrameHeader*>(ctx->deferred_user_frame.data());
    }
    // 用户帧路径零计时器开销 (不 tick 不 pop); 通道无用户帧 (空/32 让位) 时才
    // tick 定时器并返回定时器帧; 内部帧在扫描用户帧时顺带消费 (轻量处理,
    // 预加载重活已由随机延迟定时器承担)。
    uint32_t internal_count = 0;
    for (;;) {
        static_assert(noexcept(ctx->event_reader.next_frame()));
        const std::byte* frame = ctx->event_reader.next_frame();
        if (frame == nullptr) {
            break;  // 通道空: 服务计时器
        }
        const shm::FrameView view(frame);
        const dztrader::FrameType type = view.type();
        bool delivered = false;
        try {
            delivered = dispatch_frame(ctx, frame, type);
        } catch (const std::exception& e) {
            std::cerr << (std::string("frame dispatch failed: ") + e.what()) << '\n';
        } catch (...) {
            std::cerr << "frame dispatch failed: unknown exception" << '\n';
        }
        // dispatch 期间可能产生回补帧 (断档): 回补行必须先于本帧返回。
        // 本帧已通过 ingest/去重 → 暂存为延迟触发帧, replay 清空后再交付。
        if (const void* replay = pop_own_replay_frame(ctx); replay != nullptr) {
            if (delivered) {
                ctx->deferred_user_frame.assign(frame, frame + view.frame_size());
                ctx->has_deferred_user_frame = true;
            }
            return static_cast<const dztrader::FrameHeader*>(replay);
        }
        if (delivered) {
            return reinterpret_cast<const dztrader::FrameHeader*>(frame);  // 用户帧最高优先
        }
        if (++internal_count >= kMaxInternalFramesPerCall) {
            break;  // 连续 32 条内部帧: 让位, 防饿死 dz_next_md
        }
    }
    // 无用户帧可给 (通道空或 32 让位): 服务计时器
    try {
        ctx->tick_timers();
    } catch (const std::exception& e) {
        std::cerr << (std::string("timer tick failed: ") + e.what()) << '\n';
    } catch (...) {
        std::cerr << "timer tick failed: unknown exception" << '\n';
    }
    return static_cast<const dztrader::FrameHeader*>(ctx->pop_timer_frame());
}

DZ_API const dztrader::FrameHeader* dz_next_md(dztrader::Context* ctx) {
    static_assert(noexcept(ctx->md_reader.next_frame()));
    return reinterpret_cast<const dztrader::FrameHeader*>(ctx->md_reader.next_frame());
}

DZ_API void dz_wakeup(dztrader::Context* ctx) { ctx->sem.notify(); }

/* ── 定时器 ── */

namespace {

bool valid_delay_ms(int32_t delay_ms) { return delay_ms > 0; }

bool valid_time_of_day_ms(int32_t time_of_day_ms) {
    return time_of_day_ms >= 0 && time_of_day_ms <= 86'399'999;
}

dztrader::TimerId schedule_relative(dztrader::Context* ctx,
                                    int32_t delay_ms,
                                    dztrader::Context::UserTimerEntry::Kind kind) {
    try {
        dztrader::Context::UserTimerEntry entry;
        entry.kind = kind;
        if (kind == dztrader::Context::UserTimerEntry::Kind::Every) {
            entry.interval = std::chrono::milliseconds{delay_ms};
        }
        entry.next_deadline =
            dztrader::Context::TimerClock::now() + std::chrono::milliseconds{delay_ms};
        return ctx->schedule_user_timer(std::move(entry));
    } catch (const Exception& e) {
        LastError::set(e.code(), e.what());
    } catch (const std::exception& e) {
        LastError::set(dztrader::ErrorCode::Internal, e.what());
    } catch (...) {
        LastError::set(dztrader::ErrorCode::Internal, "unknown exception");
    }
    return dztrader::TIMER_INVALID;
}

dztrader::TimerId schedule_time_of_day(dztrader::Context* ctx,
                                       int32_t time_of_day_ms,
                                       dztrader::Context::UserTimerEntry::Kind kind) {
    try {
        dztrader::Context::UserTimerEntry entry;
        entry.kind = kind;
        entry.time_of_day_ms = time_of_day_ms;
        entry.next_deadline =
            dztrader::Context::TimerClock::now() + next_time_of_day_delay(time_of_day_ms);
        return ctx->schedule_user_timer(std::move(entry));
    } catch (const Exception& e) {
        LastError::set(e.code(), e.what());
    } catch (const std::exception& e) {
        LastError::set(dztrader::ErrorCode::Internal, e.what());
    } catch (...) {
        LastError::set(dztrader::ErrorCode::Internal, "unknown exception");
    }
    return dztrader::TIMER_INVALID;
}

}  // namespace

DZ_API dztrader::TimerId dz_schedule_after(dztrader::Context* ctx, int32_t delay_ms) {
    if (!valid_delay_ms(delay_ms)) {
        LastError::set(dztrader::ErrorCode::InvalidParam, "delay_ms must be > 0");
        return dztrader::TIMER_INVALID;
    }
    return schedule_relative(ctx, delay_ms, dztrader::Context::UserTimerEntry::Kind::After);
}

DZ_API dztrader::TimerId dz_schedule_every(dztrader::Context* ctx, int32_t delay_ms) {
    if (!valid_delay_ms(delay_ms)) {
        LastError::set(dztrader::ErrorCode::InvalidParam, "delay_ms must be > 0");
        return dztrader::TIMER_INVALID;
    }
    return schedule_relative(ctx, delay_ms, dztrader::Context::UserTimerEntry::Kind::Every);
}

DZ_API dztrader::TimerId dz_schedule_at(dztrader::Context* ctx, int32_t time_of_day_ms) {
    if (!valid_time_of_day_ms(time_of_day_ms)) {
        LastError::set(dztrader::ErrorCode::InvalidParam,
                       "time_of_day_ms must be in [0, 86_399_999]");
        return dztrader::TIMER_INVALID;
    }
    return schedule_time_of_day(ctx, time_of_day_ms,
                                dztrader::Context::UserTimerEntry::Kind::AtOnce);
}

DZ_API dztrader::TimerId dz_schedule_daily(dztrader::Context* ctx, int32_t time_of_day_ms) {
    if (!valid_time_of_day_ms(time_of_day_ms)) {
        LastError::set(dztrader::ErrorCode::InvalidParam,
                       "time_of_day_ms must be in [0, 86_399_999]");
        return dztrader::TIMER_INVALID;
    }
    return schedule_time_of_day(ctx, time_of_day_ms,
                                dztrader::Context::UserTimerEntry::Kind::Daily);
}

DZ_API bool dz_schedule_cancel(dztrader::Context* ctx, dztrader::TimerId timer_id) {
    if (!ctx->cancel_user_timer(timer_id)) {
        LastError::set(dztrader::ErrorCode::TimerNotFound, "timer not found");
        return false;
    }
    return true;
}

DZ_API bool dz_schedule_cancel_all(dztrader::Context* ctx) {
    ctx->cancel_all_user_timers();
    return true;
}

DZ_API const char* dz_strategy_home(dztrader::Context* ctx) { return ctx->strategy_home.c_str(); }

DZ_API const char* dz_strategy_id(dztrader::Context* ctx) { return ctx->strategy_id; }

/* ── 交易接口 ── */

DZ_API dztrader::OrderId dz_place_order(dztrader::Context* ctx,
                                        const char* account_id,
                                        const char* instrument_id,
                                        int8_t direction,
                                        int8_t price_type,
                                        double price,
                                        int32_t volume,
                                        int8_t position_effect) {
    // 本函数经 extern "C" 边界导出, 不允许异常逃逸; 体内所有操作均为 noexcept,
    // 故无需 try/catch。static_assert 强制约束, 防止后续引入会抛异常的操作时
    // 异常静默穿越 C ABI 边界 (UB)。
    static_assert(noexcept(
        ctx->event_writer.open_frame(dztrader::FRAME_TD_ORDER_REQ, sizeof(dztrader::OrderReq))));
    static_assert(noexcept(ctx->order_id.generate()));
    static_assert(noexcept(ctx->event_writer.close_frame()));
    static_assert(noexcept(ctx->event_writer.notify_subscribers()));

    auto* req = reinterpret_cast<dztrader::OrderReq*>(
        ctx->event_writer.open_frame(dztrader::FRAME_TD_ORDER_REQ, sizeof(dztrader::OrderReq)));
    if (req == nullptr) {
        // open_frame 失败时已设置 LastError, 直接透传
        return -1;
    }
    const auto order_id = ctx->order_id.generate();
    copy_string(req->strategy_id, ctx->strategy_id, true);
    copy_string(req->account_id, account_id, true);
    copy_string(req->instrument_id, instrument_id, true);
    req->remark[0] = '\0';
    req->direction = static_cast<dztrader::Direction>(direction);
    req->price_type = static_cast<dztrader::PriceType>(price_type);
    req->price = price;
    req->volume = volume;
    req->position_effect = static_cast<dztrader::PositionEffect>(position_effect);
    req->order_id = order_id;
    ctx->event_writer.close_frame();
    ctx->event_writer.notify_subscribers();
    return order_id;
}

DZ_API bool dz_cancel_order(dztrader::Context* ctx,
                            const char* account_id,
                            dztrader::OrderId order_id) {
    // 同 dz_place_order: extern "C" 边界不允许异常逃逸; 体内操作均 noexcept, 免 try/catch,
    // static_assert 防止后续引入会抛异常的操作。
    static_assert(noexcept(ctx->event_writer.open_frame(dztrader::FRAME_TD_ORDER_CANCEL_REQ,
                                                        sizeof(dztrader::OrderCancelReq))));
    static_assert(noexcept(ctx->event_writer.close_frame()));
    static_assert(noexcept(ctx->event_writer.notify_subscribers()));

    auto* req = reinterpret_cast<dztrader::OrderCancelReq*>(ctx->event_writer.open_frame(
        dztrader::FRAME_TD_ORDER_CANCEL_REQ, sizeof(dztrader::OrderCancelReq)));
    if (req == nullptr) {
        // open_frame 失败时已设置 LastError, 直接透传
        return false;
    }
    req->order_id = order_id;
    copy_string(req->account_id, account_id, true);
    ctx->event_writer.close_frame();
    ctx->event_writer.notify_subscribers();
    return true;
}

namespace {

bool write_subscribe_req(dztrader::Context* ctx, SubscribeReq& req) {
    try {
        if (!shm::write_ext_inst_json(ctx->event_writer, dztrader::FRAME_REQUEST_MD_SUBSCRIBE,
                                      ctx->md_source_name, req)) {
            return false;
        }
        ctx->event_writer.notify_subscribers();
        return true;
    } catch (const Exception& e) {
        LastError::set(e.code(), e.what());
    } catch (const std::exception& e) {
        LastError::set(dztrader::ErrorCode::Internal, e.what());
    } catch (...) {
        LastError::set(dztrader::ErrorCode::Internal, "unknown exception");
    }
    return false;
}

void fill_instruments(SubscribeReq& req, const char* const instruments[], uint32_t count) {
    req.instruments.reserve(count);
    std::unordered_set<std::string_view> seen;
    seen.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (instruments[i] == nullptr) {
            continue;
        }
        std::string_view inst(instruments[i]);
        if (seen.insert(inst).second) {
            req.instruments.emplace_back(inst);
        }
    }
}

}  // namespace

DZ_API bool dz_subscribe(dztrader::Context* ctx,
                         const char* const instruments[],
                         uint32_t count,
                         bool replace_previous) {
    if (instruments == nullptr || count == 0) {
        LastError::set(dztrader::ErrorCode::InvalidParam, "instruments is null or count is 0");
        return false;
    }

    std::vector<std::string> new_instruments;
    new_instruments.reserve(count);
    {
        std::unordered_set<std::string_view> seen;
        seen.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            if (instruments[i] == nullptr) {
                continue;
            }
            const std::string_view inst(instruments[i]);
            if (seen.insert(inst).second) {
                new_instruments.emplace_back(inst);
            }
        }
    }
    if (new_instruments.empty()) {
        LastError::set(dztrader::ErrorCode::InvalidParam, "no valid instruments after dedup");
        return false;
    }

    // 候选期望集合：不直接提交，写帧成功后才替换。
    std::set<std::string> candidate =
        replace_previous ? std::set<std::string>{} : ctx->md_desired_instruments;
    candidate.insert(new_instruments.begin(), new_instruments.end());

    SubscribeReq req;
    req.instance_id = strategy_identity(ctx->strategy_id);
    req.action = SubscribeAction::Subscribe;
    req.replace = replace_previous;
    req.instruments.assign(candidate.begin(), candidate.end());
    if (req.instruments.empty()) {
        LastError::set(dztrader::ErrorCode::InvalidParam, "no valid instruments after dedup");
        return false;
    }

    if (!write_subscribe_req(ctx, req)) {
        return false;
    }
    ctx->md_desired_instruments = std::move(candidate);
    return true;
}

DZ_API bool dz_unsubscribe(dztrader::Context* ctx,
                           const char* const instruments[],
                           uint32_t count) {
    SubscribeReq req;
    req.instance_id = strategy_identity(ctx->strategy_id);

    if (instruments == nullptr || count == 0) {
        req.action = SubscribeAction::UnsubscribeAll;
        if (!write_subscribe_req(ctx, req)) {
            return false;
        }
        ctx->md_desired_instruments.clear();
        return true;
    }

    req.action = SubscribeAction::Unsubscribe;
    fill_instruments(req, instruments, count);
    if (req.instruments.empty()) {
        LastError::set(dztrader::ErrorCode::InvalidParam, "no valid instruments after dedup");
        return false;
    }

    std::set<std::string> candidate = ctx->md_desired_instruments;
    for (const auto& inst : req.instruments) {
        candidate.erase(inst);
    }

    if (!write_subscribe_req(ctx, req)) {
        return false;
    }
    ctx->md_desired_instruments = std::move(candidate);
    return true;
}

namespace {

void on_md_started_internal(dztrader::Context* ctx, const std::byte* frame) {
    // dz_next_event 内部自动补订阅: 仅本策略绑定行情源, 全量重放期望集合。
    try {
        const shm::FrameView view(frame);
        if (view.type() != dztrader::FRAME_NOTIFY_MD_STARTED) {
            return;  // 防御: handle_internal_frame 已按类型分派
        }
        if (std::string_view(view.ext_inst_id()) != ctx->md_source_name) {
            return;  // 非本策略源，静默忽略
        }
        if (ctx->md_desired_instruments.empty()) {
            return;  // 无需补订阅
        }

        SubscribeReq req;
        req.instance_id = strategy_identity(ctx->strategy_id);
        req.action = SubscribeAction::Subscribe;
        req.replace = true;
        req.instruments.assign(ctx->md_desired_instruments.begin(),
                               ctx->md_desired_instruments.end());
        (void)write_subscribe_req(ctx, req);
    } catch (const Exception& e) {
        std::cerr << (std::string("auto resubscribe on md started failed: ") + e.what()) << '\n';
    } catch (const std::exception& e) {
        std::cerr << (std::string("auto resubscribe on md started failed: ") + e.what()) << '\n';
    } catch (...) {
        std::cerr << "auto resubscribe on md started failed: unknown exception" << '\n';
    }
}

}  // namespace

/* ── 逻辑持仓 ── */

DZ_API bool dz_set_logical_position(dztrader::Context* ctx,
                                    const char* account_id,
                                    const char* instrument_id,
                                    int64_t net_volume) {
    // 同 dz_place_order: extern "C" 边界不允许异常逃逸; 体内操作均 noexcept, 免 try/catch,
    // static_assert 防止后续引入会抛异常的操作。
    static_assert(noexcept(ctx->event_writer.open_frame(dztrader::FRAME_SET_LOGICAL_POSITION,
                                                        sizeof(dztrader::LogicalPosition))));
    static_assert(noexcept(ctx->event_writer.close_frame()));
    static_assert(noexcept(ctx->event_writer.notify_subscribers()));

    auto* pos = reinterpret_cast<dztrader::LogicalPosition*>(ctx->event_writer.open_frame(
        dztrader::FRAME_SET_LOGICAL_POSITION, sizeof(dztrader::LogicalPosition)));
    if (pos == nullptr) {
        // open_frame 失败时已设置 LastError, 直接透传
        return false;
    }
    copy_string(pos->account_id, account_id, true);
    copy_string(pos->instrument_id, instrument_id, true);
    copy_string(pos->strategy_id, ctx->strategy_id, true);
    // 契约 strategy §SET_LOGICAL_POSITION: account_id/instrument_id 为空串表示通配,
    // 此时 net_volume 忽略并固定为 0 (全清); 非通配时保留调用方值
    const bool wildcard = (account_id == nullptr || account_id[0] == '\0') ||
                          (instrument_id == nullptr || instrument_id[0] == '\0');
    pos->net_volume = wildcard ? 0 : net_volume;
    ctx->event_writer.close_frame();
    ctx->event_writer.notify_subscribers();
    return true;
}

DZ_API bool dz_query_account_status(dztrader::Context* ctx, const char* account_id) {
    // 同 dz_set_logical_position: extern "C" 边界不允许异常逃逸; 体内操作均 noexcept,
    // 免 try/catch, static_assert 防止后续引入会抛异常的操作。
    static_assert(noexcept(ctx->event_writer.open_frame(dztrader::FRAME_TD_QUERY_ACCOUNT_STATUS,
                                                        sizeof(dztrader::AccountStatusReq))));
    static_assert(noexcept(ctx->event_writer.close_frame()));
    static_assert(noexcept(ctx->event_writer.notify_subscribers()));

    auto* req = reinterpret_cast<dztrader::AccountStatusReq*>(ctx->event_writer.open_frame(
        dztrader::FRAME_TD_QUERY_ACCOUNT_STATUS, sizeof(dztrader::AccountStatusReq)));
    if (req == nullptr) {
        // open_frame 失败时已设置 LastError, 直接透传
        return false;
    }
    dztrader::copy_string(req->account_id, account_id == nullptr ? "" : account_id, true);
    ctx->event_writer.close_frame();
    ctx->event_writer.notify_subscribers();
    return true;
}

namespace {

// dztrader::NotifyLevel -> 字符串, 与 log level 规范全称一致 (契约 notify-ui level 字段)
const char* notify_level_to_string(dztrader::NotifyLevel level) {
    switch (level) {
        case dztrader::NotifyLevel::Info:
            return "info";
        case dztrader::NotifyLevel::Warn:
            return "warning";
        case dztrader::NotifyLevel::Error:
            return "error";
        default:
            return "error";
    }
}

}  // namespace

/* ── UI 通知 ── */

DZ_API bool dz_notify_ui(dztrader::Context* ctx, int8_t level, const char* message, bool popup) {
    if (!message) {
        LastError::set(dztrader::ErrorCode::InvalidParam, "message is null");
        return false;
    }
    if (level != static_cast<int8_t>(dztrader::NotifyLevel::Info) &&
        level != static_cast<int8_t>(dztrader::NotifyLevel::Warn) &&
        level != static_cast<int8_t>(dztrader::NotifyLevel::Error)) {
        LastError::set(dztrader::ErrorCode::InvalidParam, "level is invalid");
        return false;
    }
    try {
        nlohmann::json payload = {
            {"source", ctx->strategy_id},
            {"level", notify_level_to_string(static_cast<dztrader::NotifyLevel>(level))},
            {"message", message},
            {"timestamp", std::chrono::system_clock::to_time_t(std::chrono::system_clock::now())},
            {"popup", popup},
        };
        if (!shm::write_ext_json(ctx->event_writer, dztrader::FRAME_NOTIFY_UI, payload)) {
            LastError::set(dztrader::ErrorCode::Internal, "frame write failed");
            return false;
        }
        ctx->event_writer.notify_subscribers();
        return true;
    } catch (const Exception& e) {
        LastError::set(e.code(), e.what());
    } catch (const std::exception& e) {
        LastError::set(dztrader::ErrorCode::Internal, e.what());
    } catch (...) {
        LastError::set(dztrader::ErrorCode::Internal, "unknown exception");
    }
    return false;
}

namespace dztrader {

bool output_ui_write(dztrader::Context* ctx, const char* data, uint64_t page_size) {
    if (!data) {
        LastError::set(dztrader::ErrorCode::InvalidParam, "data is null");
        return false;
    }

    // 同 dz_place_order: extern "C" 边界不允许异常逃逸; 体内操作均 noexcept, 免 try/catch,
    // static_assert 防止后续引入会抛异常的操作。
    static_assert(noexcept(output_ui_max_payload(page_size)));
    static_assert(noexcept(
        ctx->event_writer.write_ext_inst_frame(dztrader::FRAME_OUTPUT_UI, ctx->strategy_id,
                                               reinterpret_cast<const std::byte*>(data), 0u)));
    static_assert(noexcept(ctx->event_writer.notify_subscribers()));

    const auto len = strlen(data);
    // 页感知上限
    const auto cap = output_ui_max_payload(page_size);
    if (len > 0 && cap == 0) {
        LastError::set(dztrader::ErrorCode::BufferTooSmall, "page too small for output frame");
        return false;
    }
    const auto data_len = static_cast<uint32_t>(std::min<uint64_t>(len, cap));
    if (!ctx->event_writer.write_ext_inst_frame(dztrader::FRAME_OUTPUT_UI, ctx->strategy_id,
                                                reinterpret_cast<const std::byte*>(data),
                                                data_len)) {
        // write_ext_inst_frame 为 noexcept bool: 唯一失败路径是 open_frame 返回 nullptr,
        // 其每条失败分支均已设置 LastError (writer.cpp), 此处直接透传, 不自设错误码
        return false;
    }
    ctx->event_writer.notify_subscribers();
    return true;
}

}  // namespace dztrader

DZ_API bool dz_output_ui(dztrader::Context* ctx, const char* data) {
    return dztrader::output_ui_write(ctx, data, ctx->event_writer.page_size());
}

/* ── 数据库接口 ── */

namespace {

/// 查询结果装入 VectorResultSet (不新建 impl 类, 复用 vector_result_set)
std::unique_ptr<dztrader::ResultSet> db_rs_from_result(
    strategy_api_internal::DbQueryResult result) {
    auto rs = std::make_unique<dztrader::ResultSet>();
    rs->impl = std::make_unique<strategy_api_internal::VectorResultSet>(std::move(result.columns),
                                                                        std::move(result.rows));
    return rs;
}

using strategy_api_internal::db_open_handle;
using strategy_api_internal::db_query_order_trade;
using strategy_api_internal::db_query_position;
using strategy_api_internal::db_query_trading_account;
using strategy_api_internal::market_session;
using strategy_api_internal::to_db_query_result;
using strategy_api_internal::trade_session;

/// 逗号分隔列名 -> 列名列表 (逐项 trim 空格, 空项跳过); NULL/"" -> 空 (调用方回填承诺列)
std::vector<std::string> parse_fields(const char* fields) {
    std::vector<std::string> out;
    if (fields == nullptr || fields[0] == '\0') {
        return out;
    }
    std::string_view rest(fields);
    while (true) {
        const size_t comma = rest.find(',');
        const std::string_view item = rest.substr(0, comma);
        const size_t begin = item.find_first_not_of(" \t");
        if (begin != std::string_view::npos) {
            const size_t end = item.find_last_not_of(" \t");
            out.emplace_back(item.substr(begin, end - begin + 1));
        }
        if (comma == std::string_view::npos) {
            break;
        }
        rest.remove_prefix(comma + 1);
    }
    return out;
}

}  // namespace

DZ_API dztrader::Database* dz_db_open(void) {
    try {
        // 空句柄（ADR 0074 决策 1）：不打开任何库，第一次通过句柄访问某域时才打开对应库。
        return db_open_handle().release();
    } catch (const Exception& e) {
        LastError::set(e.code(), e.what());
    } catch (const std::exception& e) {
        LastError::set(dztrader::ErrorCode::System, e.what());
    } catch (...) {
        LastError::set(dztrader::ErrorCode::System, "unknown exception");
    }
    return NULL;
}
DZ_API bool dz_db_close(dztrader::Database* db) {
    if (db == nullptr) {
        return true;  // NULL 安全: no-op 视为成功
    }
    // 句柄 = 每域一个独立连接槽（ADR 0074 决策 1）: 销毁句柄即释放它已打开的全部库。
    delete db;  // NOLINT
    return true;
}

/* ── dztrader::ResultSet ── */

DZ_API bool dz_resultset_next(dztrader::ResultSet* rs) {
    return rs && rs->impl ? rs->impl->next() : false;
}

DZ_API int32_t dz_resultset_status(dztrader::ResultSet* rs) {
    return rs && rs->impl ? rs->impl->status()
                          : static_cast<int32_t>(dztrader::ErrorCode::Internal);
}

DZ_API uint32_t dz_resultset_column_count(dztrader::ResultSet* rs) {
    return rs && rs->impl ? rs->impl->column_count() : 0u;
}

DZ_API int8_t dz_resultset_column_type(dztrader::ResultSet* rs, uint32_t index) {
    return rs && rs->impl ? static_cast<int8_t>(rs->impl->column_type(index))
                          : static_cast<int8_t>(dztrader::ColumnType::Null);
}

DZ_API const char* dz_resultset_column_name(dztrader::ResultSet* rs, uint32_t index) {
    return rs && rs->impl ? rs->impl->column_name(index) : "";
}

DZ_API bool dz_resultset_is_null(dztrader::ResultSet* rs, uint32_t index) {
    return rs && rs->impl ? rs->impl->is_null(index) : true;
}

DZ_API int64_t dz_resultset_get_int64(dztrader::ResultSet* rs, uint32_t index) {
    return rs && rs->impl ? rs->impl->get_int64(index) : INT64_MAX;
}

DZ_API double dz_resultset_get_float64(dztrader::ResultSet* rs, uint32_t index) {
    return rs && rs->impl ? rs->impl->get_float64(index) : DBL_MAX;
}

DZ_API const char* dz_resultset_get_string(dztrader::ResultSet* rs, uint32_t index) {
    return rs && rs->impl ? rs->impl->get_string(index) : "";
}

DZ_API bool dz_resultset_get_bool(dztrader::ResultSet* rs, uint32_t index) {
    return rs && rs->impl ? rs->impl->get_bool(index) : false;
}

DZ_API void dz_resultset_close(dztrader::ResultSet* rs) {
    delete rs;  // NOLINT
    rs = nullptr;
}

/* ── 查询接口 ── */

DZ_API dztrader::ResultSet* dz_db_query_order(dztrader::Database* db,
                                              const char* account_id,
                                              const char* instrument_id,
                                              int32_t date) {
    if (db == nullptr) {
        LastError::set(dztrader::ErrorCode::InvalidParam, "db handle is null");
        return NULL;
    }
    try {
        return db_rs_from_result(db_query_order_trade(db, account_id ? account_id : "",
                                                      instrument_id ? instrument_id : "", "orders",
                                                      dztrader::Date{date}))
            .release();
    } catch (const Exception& e) {
        LastError::set(e.code(), e.what());
    } catch (const std::exception& e) {
        LastError::set(dztrader::ErrorCode::System, e.what());
    } catch (...) {
        LastError::set(dztrader::ErrorCode::System, "unknown exception");
    }
    return NULL;
}
DZ_API dztrader::ResultSet* dz_db_query_trade(dztrader::Database* db,
                                              const char* account_id,
                                              const char* instrument_id,
                                              int32_t date) {
    if (db == nullptr) {
        LastError::set(dztrader::ErrorCode::InvalidParam, "db handle is null");
        return NULL;
    }
    try {
        return db_rs_from_result(db_query_order_trade(db, account_id ? account_id : "",
                                                      instrument_id ? instrument_id : "", "trades",
                                                      dztrader::Date{date}))
            .release();
    } catch (const Exception& e) {
        LastError::set(e.code(), e.what());
    } catch (const std::exception& e) {
        LastError::set(dztrader::ErrorCode::System, e.what());
    } catch (...) {
        LastError::set(dztrader::ErrorCode::System, "unknown exception");
    }
    return NULL;
}
DZ_API dztrader::ResultSet* dz_db_query_position(dztrader::Database* db,
                                                 const char* account_id,
                                                 const char* instrument_id,
                                                 int32_t date) {
    if (db == nullptr) {
        LastError::set(dztrader::ErrorCode::InvalidParam, "db handle is null");
        return NULL;
    }
    try {
        return db_rs_from_result(db_query_position(db, account_id ? account_id : "",
                                                   instrument_id ? instrument_id : "",
                                                   dztrader::Date{date}))
            .release();
    } catch (const Exception& e) {
        LastError::set(e.code(), e.what());
    } catch (const std::exception& e) {
        LastError::set(dztrader::ErrorCode::System, e.what());
    } catch (...) {
        LastError::set(dztrader::ErrorCode::System, "unknown exception");
    }
    return NULL;
}
DZ_API dztrader::ResultSet* dz_db_query_trading_account(dztrader::Database* db,
                                                        const char* account_id,
                                                        int32_t date) {
    if (db == nullptr) {
        LastError::set(dztrader::ErrorCode::InvalidParam, "db handle is null");
        return NULL;
    }
    try {
        return db_rs_from_result(
                   db_query_trading_account(db, account_id ? account_id : "", dztrader::Date{date}))
            .release();
    } catch (const Exception& e) {
        LastError::set(e.code(), e.what());
    } catch (const std::exception& e) {
        LastError::set(dztrader::ErrorCode::System, e.what());
    } catch (...) {
        LastError::set(dztrader::ErrorCode::System, "unknown exception");
    }
    return NULL;
}
DZ_API dztrader::ResultSet* dz_db_query_bar(dztrader::Database* db,
                                            const char* instrument_id,
                                            int32_t bar_period,
                                            int8_t adjust_type,
                                            int32_t start_date,
                                            int32_t end_date) {
    // 归档域 (tick/bar) 尚未落地: 接口保留但恒失败, 不做"看起来能用"的假查询
    // (ADR 0018/0019; schema/生产者/查询随归档域 spec 一起设计)
    (void)db;
    (void)instrument_id;
    (void)bar_period;
    (void)adjust_type;
    (void)start_date;
    (void)end_date;
    LastError::set(dztrader::ErrorCode::NotImplemented,
                   "bar query not implemented | reason=archive_domain_pending_spec");
    return NULL;
}
DZ_API dztrader::ResultSet* dz_db_query_instruments(dztrader::Database* db,
                                                    const char* instrument_id,
                                                    const char* fields) {
    // 只要求句柄非空：合约查询走句柄的**行情域**连接（按域懒打开），不依赖交易域——
    // ADR 0074 决策 1 下交易域可以尚未建立。
    if (db == nullptr) {
        LastError::set(dztrader::ErrorCode::InvalidParam, "db handle is null");
        return NULL;
    }
    try {
        std::vector<std::string> requested = parse_fields(fields);
        if (requested.empty()) {
            requested = strategy_api_internal::instrument_promised_fields();
        } else {
            // 显式请求字段必须过承诺列白名单（契约 instrument §7）：物理全列含平台内部列
            // `gateway`（`platform_internal`），它不属于 C API 词表；已删除列也在这里被拒。
            const auto& promised = strategy_api_internal::instrument_promised_fields();
            for (const std::string& name : requested) {
                if (std::find(promised.begin(), promised.end(), name) == promised.end()) {
                    throw Exception(dztrader::ErrorCode::InvalidParam, "unknown field: {}", name);
                }
            }
        }
        // 合约表住在行情库（trade.db 只剩六张交易表）：行情域连接由句柄按需打开，
        // 白名单只注册合约表（ADR 0074 决策 1/2）。
        auto result = strategy_api_internal::query_instruments(
            market_session(*db), instrument_id != nullptr ? instrument_id : "", requested);
        return db_rs_from_result(to_db_query_result(std::move(result))).release();
    } catch (const Exception& e) {
        LastError::set(e.code(), e.what());
    } catch (const std::exception& e) {
        LastError::set(dztrader::ErrorCode::System, e.what());
    } catch (...) {
        LastError::set(dztrader::ErrorCode::System, "unknown exception");
    }
    return NULL;
}

DZ_API int32_t dz_db_query_trading_sessions(dztrader::Database* db,
                                            const char* product_id,
                                            const char* exchange_id,
                                            dztrader::TradingSessionTable* out) {
    // 实现体在 trading_sessions.cpp（句柄行情域连接 + 换算/校验整形）；本函数只做 ABI 包装：
    // 参数校验与异常→LastError 已由实现体完成。与 `dz_db_query_instruments` 同形——两个
    // 「行情元数据只读」查询都收句柄（ADR 0074 决策 3）。
    return dztrader::strategy_api_internal::query_trading_sessions(db, product_id, exchange_id,
                                                                   out);
}

/* ── 错误信息三函数 ── */

DZ_API int32_t dz_errcode(void) { return static_cast<int32_t>(dztrader::LastError::code()); }
DZ_API const char* dz_errstr(int32_t errcode) {
    return dztrader::LastError::str(static_cast<dztrader::ErrorCode>(errcode));
}
DZ_API const char* dz_errmsg(void) { return dztrader::LastError::msg(); }

/* ── 版本信息 ── */

DZ_API int32_t dz_version_major(void) { return dztrader::VERSION_MAJOR; }
DZ_API int32_t dz_version_minor(void) { return dztrader::VERSION_MINOR; }
DZ_API int32_t dz_version_patch(void) { return dztrader::VERSION_PATCH; }
DZ_API const char* dz_version_string(void) { return dztrader::VERSION_STRING; }
