/**
 * @file trading_sessions.cpp
 * @brief `dz_db_query_trading_sessions`：行情库交易小节/竞价窗口 → SDK POD
 *
 * 数据源与表声明归 `dzmarketstore`（schema/种子的唯一真相源，ADR 0018 决策 2/3 +
 * ADR 0071 决策 6 + ADR 0073）；本文件只做三件事：
 *
 *   1. **通过句柄的行情域连接读取** `<DZTRADER_HOME>/db/market.db`（ADR 0074 决策 3）：
 *      库何时打开由 `market_session()` 决定——首次访问行情域时懒打开，打开失败逐句柄记住
 *      （重试要新开句柄或重启进程）。**没有进程级缓存**：一个线程的失败不会让其它线程
 *      永久降级，这是 #650 删掉旧 `PlatformDbCache` 的原因；
 *   2. **换算**：DB 存墙钟秒（`0..86399`）→ SDK `bar::TradingSession` 的交易日内秒
 *      （18:00 锚点，`bar::TradingTime::from_clock`，全仓唯一换算函数）；
 *   3. **校验并整形**：按交易日内秒排序、推导竞价窗口的 `session_index`、用
 *      `bar::TradingSessionTable::valid()` 判非法数据（非法 → `INVALID` 降级，不 crash）。
 *
 * 三级查找（ADR 0071 决策 6）也在这里：品种级 `key_type='product'` 优先，未命中再按
 * 交易所级 `key_type='exchange'` 兜底。查找落在读端而非存储层，是因为只有读端拿得到
 * 句柄的行情域连接（存储层只收裸 `sqlite3*` 且不感知库路径）。
 */
#include "trading_sessions.h"

#include <dztrader/api.h>
#include <dztrader/bar/types.h>
#include <dztrader/core/last_error.h>
#include <dztrader/db/database.h>
#include <dztrader/error.h>
#include <dztrader/marketstore/trading_sessions.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "db_database.h"

namespace dztrader {
namespace {

// POD 与 C++ 表容量必须一致：C API 结构体是 ABI，容量改了这里直接编译失败。
static_assert(DZ_MAX_TRADING_SESSIONS == bar::TradingSessionTable::MAX_SESSIONS);
static_assert(DZ_MAX_AUCTION_WINDOWS == bar::TradingSessionTable::MAX_AUCTIONS);
// 三处容量定义必须一致：marketstore 的种子/读取结构、C ABI POD、SDK bar POD。
// 改任一处而漏改其它处会静默截断（种子行数超出 POD 容量时数据被丢，而不是报错）。
static_assert(marketstore::kMaxSessions == DZ_MAX_TRADING_SESSIONS);
static_assert(marketstore::kMaxAuctionWindows == DZ_MAX_AUCTION_WINDOWS);
static_assert(DZ_AUCTION_OPEN == static_cast<std::int32_t>(bar::AuctionKind::Open));
static_assert(DZ_AUCTION_CLOSE == static_cast<std::int32_t>(bar::AuctionKind::Close));

constexpr std::int32_t kMaxTradingSec = bar::MAX_TRADING_SEC;

/// 一段交易小节（DB 原始墙钟秒；换算/校验由下面两步做）
struct SegmentRow {
    std::int32_t begin_sec = 0;
    std::int32_t end_sec = 0;
};

/// 一个集合竞价窗口（DB 原始墙钟秒 + `kind` 原文）
struct AuctionRow {
    std::string kind;
    std::int32_t begin_sec = 0;
    std::int32_t end_sec = 0;
};

/// 查找结局（`sessions` / `auctions` 升序 = `seq` 序）
struct SessionRows {
    bool loaded = false;  ///< true = 命中（品种级或交易所级默认）
    std::vector<SegmentRow> sessions;
    std::vector<AuctionRow> auctions;
};

/// 某 key 的行是否存在（`key_type` 区分品种级/交易所级）
bool key_exists(db::Session& session, std::string_view key, std::string_view key_type) {
    db::Filter filter;
    filter.add(db::filters::eq("key", std::string(key)));
    filter.add(db::filters::eq("key_type", std::string(key_type)));
    return !session
                .find(std::string(marketstore::kTradingSessionsTable), filter,
                      db::FindOptions{.sort = {}, .offset = 0, .limit = 1})
                .empty();
}

/// 按列名取列下标（**不按位置**：声明序变化时位置取值会静默读错列，列名不会）。
std::size_t require_column(const db::ResultSet& result, std::string_view name) {
    const std::optional<std::size_t> index = result.column_index(name);
    if (!index.has_value()) {
        throw Exception(DZ_EC_INTERNAL, "market session column missing | column={}",
                        std::string(name));
    }
    return *index;
}

/// 取某 key 的段行 + 竞价行（`seq` 升序；调用前已确认 key 存在）
void load_key_rows(db::Session& session, std::string_view key, SessionRows* rows) {
    db::Filter segment_filter;
    segment_filter.add(db::filters::eq("key", std::string(key)));
    const db::ResultSet segments = session.find(
        std::string(marketstore::kTradingSessionSegmentsTable), segment_filter,
        db::FindOptions{.sort = {{"seq", db::SortOrder::Ascending}}, .offset = 0, .limit = -1});
    const std::size_t segment_begin = require_column(segments, "begin_sec");
    const std::size_t segment_end = require_column(segments, "end_sec");
    rows->sessions.reserve(segments.size());
    for (const db::Row& row : segments.rows()) {
        rows->sessions.push_back(SegmentRow{
            .begin_sec = static_cast<std::int32_t>(row.get<int64_t>(segment_begin)),
            .end_sec = static_cast<std::int32_t>(row.get<int64_t>(segment_end)),
        });
    }

    db::Filter auction_filter;
    auction_filter.add(db::filters::eq("key", std::string(key)));
    const db::ResultSet auctions = session.find(
        std::string(marketstore::kAuctionWindowsTable), auction_filter,
        db::FindOptions{.sort = {{"seq", db::SortOrder::Ascending}}, .offset = 0, .limit = -1});
    const std::size_t kind = require_column(auctions, "kind");
    const std::size_t begin_sec = require_column(auctions, "begin_sec");
    const std::size_t end_sec = require_column(auctions, "end_sec");
    rows->auctions.reserve(auctions.size());
    for (const db::Row& row : auctions.rows()) {
        rows->auctions.push_back(AuctionRow{
            .kind = row.get<std::string>(kind),
            .begin_sec = static_cast<std::int32_t>(row.get<int64_t>(begin_sec)),
            .end_sec = static_cast<std::int32_t>(row.get<int64_t>(end_sec)),
        });
    }
}

/**
 * @brief 三级查找（ADR 0071 决策 6）：品种级 → 交易所级默认 → 未命中
 *
 * 抛异常 = 数据源可读但 SQL 失败（由调用方转 `SOURCE_UNAVAILABLE`）；返回空 = 两级都没
 * 命中（`MISSING`）。
 */
SessionRows lookup_session_rows(db::Session& session,
                                std::string_view product_id,
                                std::string_view exchange_id) {
    SessionRows rows;
    std::string key;
    if (!product_id.empty() && key_exists(session, product_id, marketstore::kKeyTypeProduct)) {
        key = std::string(product_id);
    }
    if (key.empty() && !exchange_id.empty() &&
        key_exists(session, exchange_id, marketstore::kKeyTypeExchange)) {
        key = std::string(exchange_id);
    }
    if (key.empty()) {
        return rows;
    }
    load_key_rows(session, key, &rows);
    rows.loaded = true;
    return rows;
}

/// 把 DB 的墙钟秒转成交易日内秒并校验范围（越界 = 数据非法）
bool convert_clock_sec(std::int32_t clock_sec, std::int32_t* tsec) noexcept {
    if (clock_sec < 0 || clock_sec > kMaxTradingSec) {
        return false;
    }
    *tsec = bar::TradingTime::from_clock(clock_sec);
    return true;
}

/**
 * @brief 把行情库的原始行（墙钟秒）整形为合法 `TradingSessionTable`
 *
 * 失败返回 false 并写 `error`（`INVALID` 降级用）。校验规则尽量复用
 * `TradingSessionTable::valid()`（单一真相源），本函数只补它看不到的两件事：DB 原始值域与
 * 竞价窗口的 `session_index` 归属推导。
 */
bool build_session_table(const SessionRows& raw,
                         bar::TradingSessionTable* table,
                         std::string* error) {
    if (raw.sessions.empty()) {
        *error = "trading session table has no segments | reason=empty";
        return false;
    }
    if (raw.sessions.size() > static_cast<std::size_t>(bar::TradingSessionTable::MAX_SESSIONS) ||
        raw.auctions.size() > static_cast<std::size_t>(bar::TradingSessionTable::MAX_AUCTIONS)) {
        *error = "trading session table over capacity | reason=too_many_rows";
        return false;
    }

    std::vector<bar::TradingSession> sessions;
    sessions.reserve(raw.sessions.size());
    for (const SegmentRow& row : raw.sessions) {
        bar::TradingSession session{};
        if (!convert_clock_sec(row.begin_sec, &session.begin_sec) ||
            !convert_clock_sec(row.end_sec, &session.end_sec)) {
            *error = "trading session segment out of range | reason=bad_sec";
            return false;
        }
        if (session.begin_sec >= session.end_sec) {
            // 合法跨午夜写法（DB 里 begin > end 的一整段）换算后自然 begin < end；
            // 换算后仍 begin >= end 说明数据把交易日起点（18:00）切进了段内，非法。
            *error = "trading session segment invalid | reason=begin_not_before_end";
            return false;
        }
        sessions.push_back(session);
    }
    std::sort(sessions.begin(), sessions.end(),
              [](const bar::TradingSession& lhs, const bar::TradingSession& rhs) {
                  return lhs.begin_sec < rhs.begin_sec;
              });

    struct RawAuction {
        bar::AuctionKind kind = bar::AuctionKind::Open;
        std::int32_t begin_sec = 0;
        std::int32_t end_sec = 0;
        std::int32_t session_index = -1;
    };
    std::vector<RawAuction> auctions;
    auctions.reserve(raw.auctions.size());
    for (const AuctionRow& row : raw.auctions) {
        RawAuction auction;
        if (row.kind == marketstore::kAuctionKindOpen) {
            auction.kind = bar::AuctionKind::Open;
        } else if (row.kind == marketstore::kAuctionKindClose) {
            auction.kind = bar::AuctionKind::Close;
        } else {
            *error = "auction window kind invalid | reason=unknown_kind";
            return false;
        }
        if (!convert_clock_sec(row.begin_sec, &auction.begin_sec) ||
            !convert_clock_sec(row.end_sec, &auction.end_sec)) {
            *error = "auction window out of range | reason=bad_sec";
            return false;
        }
        if (auction.begin_sec > auction.end_sec) {
            *error = "auction window invalid | reason=begin_after_end";
            return false;
        }
        auctions.push_back(auction);
    }
    std::sort(auctions.begin(), auctions.end(), [](const RawAuction& lhs, const RawAuction& rhs) {
        return lhs.begin_sec < rhs.begin_sec;
    });

    // 推导每张竞价窗口归属的小节（表里不存 session_index，避免两处可矛盾的数据）：
    //   Open  = 结束时间之后的第一张小节（竞价 tick 归其后小节首根，ADR 0031 决策 5）；
    //   Close = 完全包住窗口的那张小节（收盘竞价按小节内普通 tick 处理，ADR 0032 决策 5）。
    for (RawAuction& auction : auctions) {
        if (auction.kind == bar::AuctionKind::Open) {
            for (std::size_t i = 0; i < sessions.size(); ++i) {
                if (sessions[i].begin_sec > auction.end_sec) {
                    auction.session_index = static_cast<std::int32_t>(i);
                    break;
                }
            }
        } else {
            for (std::size_t i = 0; i < sessions.size(); ++i) {
                if (auction.begin_sec >= sessions[i].begin_sec &&
                    auction.end_sec <= sessions[i].end_sec) {
                    auction.session_index = static_cast<std::int32_t>(i);
                    break;
                }
            }
        }
        if (auction.session_index < 0) {
            *error = "auction window has no target session | reason=unmatched_window";
            return false;
        }
    }

    bar::TradingSessionTable built{};
    built.session_count = static_cast<std::int32_t>(sessions.size());
    for (std::size_t i = 0; i < sessions.size(); ++i) {
        built.sessions[i] = sessions[i];
    }
    built.auction_count = static_cast<std::int32_t>(auctions.size());
    for (std::size_t i = 0; i < auctions.size(); ++i) {
        built.auctions[i] = bar::AuctionWindow{
            .kind = auctions[i].kind,
            .session_index = auctions[i].session_index,
            .begin_sec = auctions[i].begin_sec,
            .end_sec = auctions[i].end_sec,
        };
    }
    // 最后一道闸：与组件同一个 valid()（升序/不重叠/端点/归属窗口全部由它判定）
    if (!built.valid()) {
        *error = "trading session table invalid | reason=valid_check_failed";
        return false;
    }
    *table = built;
    return true;
}

void fill_c_table(const bar::TradingSessionTable& table, DzTradingSessionTable* out) {
    out->session_count = table.session_count;
    for (std::int32_t i = 0; i < table.session_count; ++i) {
        out->sessions[i].begin_sec = table.sessions[i].begin_sec;
        out->sessions[i].end_sec = table.sessions[i].end_sec;
    }
    out->auction_count = table.auction_count;
    for (std::int32_t i = 0; i < table.auction_count; ++i) {
        out->auctions[i].kind = static_cast<std::int32_t>(table.auctions[i].kind);
        out->auctions[i].session_index = table.auctions[i].session_index;
        out->auctions[i].begin_sec = table.auctions[i].begin_sec;
        out->auctions[i].end_sec = table.auctions[i].end_sec;
    }
}

}  // namespace

namespace strategy_api_internal {

std::int32_t query_trading_sessions(DzDatabase* db,
                                    const char* product_id,
                                    const char* exchange_id,
                                    DzTradingSessionTable* out) {
    if (out == nullptr) {
        LastError::set(DZ_EC_INVALID_PARAM, "trading session output table is null");
        return DZ_TRADING_SESSION_INVALID;
    }
    // 契约：`out` 在**所有**结局下都被清零（含句柄为空的参数错误路径）——清零前必须先确认
    // `out` 本身非空，因此只把句柄校验放到清零之后。
    std::memset(out, 0, sizeof(*out));
    if (db == nullptr) {
        // 参数错误（调用方编码错），不是数据源不可用：与 `dz_db_query_instruments` 同口径。
        LastError::set(DZ_EC_INVALID_PARAM, "db handle is null");
        return DZ_TRADING_SESSION_INVALID;
    }

    SessionRows rows;
    try {
        // 行情域连接（首次访问懒打开）。打开失败抛异常 → SOURCE_UNAVAILABLE（部署级降级），
        // 与旧 PlatformDbCache 的语义一致；区别是失败只记在这个句柄上，不跨线程共享。
        rows = lookup_session_rows(market_session(*db), product_id != nullptr ? product_id : "",
                                   exchange_id != nullptr ? exchange_id : "");
    } catch (const Exception& e) {
        if (e.code() == DZ_EC_INTERNAL) {
            // 内部不变量破了（声明的列在库结果里找不到 = 代码与 schema 漂移）。这不是部署
            // 降级，报成 SOURCE_UNAVAILABLE 会让人去查库；按数据错误上报，让 selftest/QA 抓到。
            LastError::set(DZ_EC_DB_QUERY_FAILED, "trading session schema drift | error=\"{}\"",
                           e.what());
            return DZ_TRADING_SESSION_INVALID;
        }
        LastError::set(e.code(), "{}", e.what());
        return DZ_TRADING_SESSION_SOURCE_UNAVAILABLE;
    } catch (const std::exception& e) {
        LastError::set(DZ_EC_DB_QUERY_FAILED, "trading session query failed | error=\"{}\"",
                       e.what());
        return DZ_TRADING_SESSION_SOURCE_UNAVAILABLE;
    }

    if (!rows.loaded) {
        // 「查无此 key」不是失败（调用方按退化表降级），但把 detail 放进 LastError，
        // 让直接使用本 C API 的调用方也能看到走的是哪个查找键。
        LastError::set(DZ_EC_NOT_FOUND, "no trading session row | product={} exchange={}",
                       product_id != nullptr ? product_id : "",
                       exchange_id != nullptr ? exchange_id : "");
        return DZ_TRADING_SESSION_MISSING;
    }

    bar::TradingSessionTable table;
    std::string error;
    if (!build_session_table(rows, &table, &error)) {
        LastError::set(DZ_EC_DB_QUERY_FAILED, "{}", error);
        return DZ_TRADING_SESSION_INVALID;
    }
    fill_c_table(table, out);
    LastError::clear();
    return DZ_TRADING_SESSION_LOADED;
}

}  // namespace strategy_api_internal

}  // namespace dztrader
