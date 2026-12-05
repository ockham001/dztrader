/**
 * @file trading_sessions.cpp
 * @brief `dz_db_query_trading_sessions`：platform.db 交易小节/竞价窗口 → SDK POD
 *
 * 数据源与查找规则归 `dzplatformstore`（schema/种子的唯一真相源，ADR 0018 决策 2/3 +
 * ADR 0071 决策 6）；本文件只做三件事：
 *
 *   1. **打开并缓存** `<DZTRADER_HOME>/db/platform.db`（只读；库缺失/旧库无表 = 部署级降级，
 *      不建库、不迁移，与 SDK 对交易库的只读姿态一致）；
 *   2. **换算**：DB 存墙钟秒（`0..86399`）→ SDK `bar::TradingSession` 的交易日内秒
 *      （18:00 锚点，`bar::TradingTime::from_clock`，全仓唯一换算函数）；
 *   3. **校验并整形**：按交易日内秒排序、推导竞价窗口的 `session_index`、用
 *      `bar::TradingSessionTable::valid()` 判非法数据（非法 → `INVALID` 降级，不 crash）。
 *
 * 进程级连接缓存是刻意的：策略启动为每个品种查一次（90 个品种量级），每次都 open 同一个
 * SQLite 文件既慢又无意义；数据源按「部署期事实」对待，运行期不热重载（重启进程生效）。
 */
#include "trading_sessions.h"

#include <dztrader/api.h>
#include <dztrader/bar/types.h>
#include <dztrader/core/last_error.h>
#include <dztrader/core/path.h>
#include <dztrader/error.h>
#include <dztrader/platformstore/trading_sessions.h>

#include <sqlite3.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dztrader {
namespace {

// POD 与 C++ 表容量必须一致：C API 结构体是 ABI，容量改了这里直接编译失败。
static_assert(DZ_MAX_TRADING_SESSIONS == bar::TradingSessionTable::MAX_SESSIONS);
static_assert(DZ_MAX_AUCTION_WINDOWS == bar::TradingSessionTable::MAX_AUCTIONS);
// 三处容量定义必须一致：platformstore 的种子/读取结构、C ABI POD、SDK bar POD。
// 改任一处而漏改其它处会静默截断（种子行数超出 POD 容量时数据被丢，而不是报错）。
static_assert(platformstore::kMaxSessions == DZ_MAX_TRADING_SESSIONS);
static_assert(platformstore::kMaxAuctionWindows == DZ_MAX_AUCTION_WINDOWS);
static_assert(DZ_AUCTION_OPEN == static_cast<std::int32_t>(bar::AuctionKind::Open));
static_assert(DZ_AUCTION_CLOSE == static_cast<std::int32_t>(bar::AuctionKind::Close));

constexpr std::int32_t kMaxTradingSec = bar::MAX_TRADING_SEC;

/// platform.db 只读连接缓存键 = DZTRADER_HOME 下的固定路径
struct PlatformDbCache {
    std::mutex mutex;
    std::optional<std::string> path;  ///< 当前缓存连接对应的库路径
    sqlite3* db = nullptr;
    bool attempted = false;  ///< 已尝试打开（失败也只尝试一次：重启进程才重试）
    bool failed = false;     ///< 上次打开失败（路径不变时直接降级，不反复 open）
    unsigned long long open_attempts = 0;
};

PlatformDbCache& platform_db_cache() {
    static PlatformDbCache cache;
    return cache;
}

/// 关闭缓存连接（调用方持锁）
void close_cached_platform_db(PlatformDbCache& cache) noexcept {
    if (cache.db != nullptr) {
        sqlite3_close(cache.db);
        cache.db = nullptr;
    }
    cache.attempted = false;
    cache.failed = false;
    cache.path.reset();
}

/**
 * @brief 取得缓存的只读连接（调用方持锁）
 *
 * 打不开时置 `LastError` 并返回 nullptr——调用方转 `SOURCE_UNAVAILABLE`。同一路径失败后
 * 不再重试（`failed`），与框架「数据源恢复要重启进程」的既有口径一致。
 */
sqlite3* acquire_platform_db_locked(PlatformDbCache& cache, std::string* path_out) {
    const std::string path = paths::platform_db().string();
    if (cache.path.has_value() && *cache.path == path) {
        if (cache.failed) {
            return nullptr;
        }
        if (cache.db != nullptr) {
            *path_out = path;
            return cache.db;
        }
    }
    // 路径变化（测试换 DZTRADER_HOME）→ 关旧连接重开，避免读到上一个 home 的库
    if (cache.path.has_value() && *cache.path != path) {
        close_cached_platform_db(cache);
    }
    ++cache.open_attempts;
    cache.attempted = true;
    cache.path = path;
    const int rc = sqlite3_open_v2(path.c_str(), &cache.db, SQLITE_OPEN_READONLY, nullptr);
    if (rc != SQLITE_OK) {
        const std::string error =
            cache.db != nullptr ? sqlite3_errmsg(cache.db) : "sqlite open failed";
        if (cache.db != nullptr) {
            sqlite3_close(cache.db);
            cache.db = nullptr;
        }
        cache.failed = true;
        LastError::set(DZ_EC_DB_OPEN_FAILED, "platform database unavailable | path={} error=\"{}\"",
                       path, error);
        return nullptr;
    }
    // 只读连接也设 busy_timeout：dzweb 偶发持有写事务时读等一会儿，而不是立刻报 busy。
    (void)sqlite3_busy_timeout(cache.db, 5000);
    *path_out = path;
    return cache.db;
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
 * @brief 把 platformstore 的原始行（墙钟秒）整形为合法 `TradingSessionTable`
 *
 * 失败返回 false 并写 `error`（`INVALID` 降级用）。校验规则尽量复用
 * `TradingSessionTable::valid()`（单一真相源），本函数只补它看不到的两件事：DB 原始值域与
 * 竞价窗口的 `session_index` 归属推导。
 */
bool build_session_table(const platformstore::SessionLookupResult& raw,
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
    for (const platformstore::SessionSegmentRow& row : raw.sessions) {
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
    for (const platformstore::AuctionWindowRow& row : raw.auctions) {
        RawAuction auction;
        if (row.kind == platformstore::kAuctionKindOpen) {
            auction.kind = bar::AuctionKind::Open;
        } else if (row.kind == platformstore::kAuctionKindClose) {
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

void reset_platform_db_cache_for_test() {
    PlatformDbCache& cache = platform_db_cache();
    const std::lock_guard<std::mutex> lock(cache.mutex);
    close_cached_platform_db(cache);
    cache.open_attempts = 0;
}

unsigned long long platform_db_open_attempts_for_test() {
    PlatformDbCache& cache = platform_db_cache();
    const std::lock_guard<std::mutex> lock(cache.mutex);
    return cache.open_attempts;
}

std::int32_t query_trading_sessions(const char* product_id,
                                    const char* exchange_id,
                                    DzTradingSessionTable* out) {
    if (out == nullptr) {
        LastError::set(DZ_EC_INVALID_PARAM, "trading session output table is null");
        return DZ_TRADING_SESSION_INVALID;
    }
    std::memset(out, 0, sizeof(*out));
    PlatformDbCache& cache = platform_db_cache();
    const std::lock_guard<std::mutex> lock(cache.mutex);
    std::string path;
    sqlite3* db = acquire_platform_db_locked(cache, &path);
    if (db == nullptr) {
        // LastError 已由 acquire 置好（路径/错误明细）
        return DZ_TRADING_SESSION_SOURCE_UNAVAILABLE;
    }
    const platformstore::SessionLookupResult raw = platformstore::lookup_trading_sessions(
        db, product_id != nullptr ? product_id : "", exchange_id != nullptr ? exchange_id : "");
    switch (raw.status) {
        case platformstore::SessionLookupStatus::Loaded:
            break;
        case platformstore::SessionLookupStatus::Missing:
            // 「查无此 key」不是失败（调用方按退化表降级），但把 detail 放进 LastError，
            // 让直接使用本 C API 的调用方也能看到走的是哪个查找键（seam 侧仍合成自己的 prose）。
            LastError::set(DZ_EC_NOT_FOUND, "{}", raw.message);
            return DZ_TRADING_SESSION_MISSING;
        case platformstore::SessionLookupStatus::SourceUnavailable:
            LastError::set(DZ_EC_DB_QUERY_FAILED, "{}", raw.message);
            return DZ_TRADING_SESSION_SOURCE_UNAVAILABLE;
    }
    bar::TradingSessionTable table;
    std::string error;
    if (!build_session_table(raw, &table, &error)) {
        LastError::set(DZ_EC_DB_QUERY_FAILED, "{}", error);
        return DZ_TRADING_SESSION_INVALID;
    }
    fill_c_table(table, out);
    LastError::clear();
    return DZ_TRADING_SESSION_LOADED;
}

}  // namespace strategy_api_internal

}  // namespace dztrader
