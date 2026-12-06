/**
 * @file trading_sessions.cpp
 * @brief 交易小节 / 集合竞价三表的建表、种子写入与只读查找实现
 *
 * 直连 sqlite3 C API（不依赖 SDK 私有 DB 端口）：写端是建库方的连接、读端是策略 SDK 的
 * 只读连接，两者都只拿得到 `sqlite3*`（本层不感知库文件路径）。
 */
#include <dztrader/marketstore/trading_sessions.h>

#include <sqlite3.h>

#include <format>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace dztrader::marketstore {

namespace {

/// 建表与播种的**最小**写等待超时（本层自管，任何调用方都安全）。
///
/// 语义是下限不是覆盖：建库门面（master）把自己的连接设成 15 s（ADR 0073 决策 2 的
/// 「写连接 15000 ms」档），若本层无条件写 5000 就会把它降回去——本层因此只在当前值
/// **更低**时才抬高。单独调用本层的进程（未设过超时的连接默认 0）则被抬到 5 s，
/// 这正是 #642 要修的「并发建表立刻失败」。
constexpr int kBulkWriteBusyTimeoutMs = 5000;

/// 把连接的写等待超时抬到至少 kBulkWriteBusyTimeoutMs（已经更高时不降级）。
///
/// sqlite3 没有直接读回超时的 C API，只能查 `PRAGMA busy_timeout`。
void ensure_min_busy_timeout(sqlite3* db) {
    // 读不到当前值时**不能**当成 0 继续：那会把调用方设的更大超时静默降到 5 s。
    // 这个 PRAGMA 在任何已打开的连接上都可读，失败即真故障，按异常上抛。
    int current = 0;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "PRAGMA busy_timeout", -1, &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error("market store busy timeout read failed");
    }
    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw std::runtime_error("market store busy timeout read failed");
    }
    current = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    if (current >= kBulkWriteBusyTimeoutMs) {
        return;
    }
    if (sqlite3_busy_timeout(db, kBulkWriteBusyTimeoutMs) != SQLITE_OK) {
        throw std::runtime_error("market store busy timeout setup failed");
    }
}

constexpr const char* kSchemaSql = R"(
CREATE TABLE IF NOT EXISTS trading_sessions (
    key TEXT NOT NULL PRIMARY KEY,
    key_type TEXT NOT NULL,
    exchange_id TEXT,
    created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%SZ','now')),
    updated_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%SZ','now'))
);

CREATE TABLE IF NOT EXISTS trading_session_segments (
    key TEXT NOT NULL,
    seq INTEGER NOT NULL,
    begin_sec INTEGER NOT NULL,
    end_sec INTEGER NOT NULL,
    PRIMARY KEY (key, seq)
);

CREATE TABLE IF NOT EXISTS auction_windows (
    key TEXT NOT NULL,
    seq INTEGER NOT NULL,
    kind TEXT NOT NULL,
    begin_sec INTEGER NOT NULL,
    end_sec INTEGER NOT NULL,
    PRIMARY KEY (key, seq)
);
)";

/// 语句守卫：prepare 失败抛异常，析构 finalize（异常路径也不泄漏）
class Statement {
public:
    Statement(sqlite3* db, const char* sql)
        : db_(db) {
        if (sqlite3_prepare_v2(db, sql, -1, &stmt_, nullptr) != SQLITE_OK) {
            throw std::runtime_error(std::format(
                "market store prepare failed | sql=\"{}\" error=\"{}\"", sql, sqlite3_errmsg(db)));
        }
    }
    ~Statement() {
        if (stmt_ != nullptr) {
            sqlite3_finalize(stmt_);
        }
    }
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    Statement(Statement&&) = delete;
    Statement& operator=(Statement&&) = delete;

    [[nodiscard]] sqlite3_stmt* get() const noexcept { return stmt_; }

    /// @brief 步进到结束（INSERT/UPDATE 用）；失败抛异常
    void step_done(std::string_view what) {
        if (sqlite3_step(stmt_) != SQLITE_DONE) {
            throw std::runtime_error(std::format(
                "market store write failed | stage={} error=\"{}\"", what, sqlite3_errmsg(db_)));
        }
    }

    /// @brief 步进一次；返回 true = 有行，false = 无行（STEP 失败抛异常）
    bool step_row(std::string_view what) {
        const int rc = sqlite3_step(stmt_);
        if (rc == SQLITE_ROW) {
            return true;
        }
        if (rc == SQLITE_DONE) {
            return false;
        }
        throw std::runtime_error(std::format("market store read failed | stage={} error=\"{}\"",
                                             what, sqlite3_errmsg(db_)));
    }

private:
    sqlite3* db_ = nullptr;
    sqlite3_stmt* stmt_ = nullptr;
};

/// 绑定 TEXT（失败抛异常；sqlite3_bind_text 的生命周期用 SQLITE_TRANSIENT 拷贝）
void bind_text(Statement& statement, int index, std::string_view value, std::string_view what) {
    if (sqlite3_bind_text(statement.get(), index, value.data(), static_cast<int>(value.size()),
                          SQLITE_TRANSIENT) != SQLITE_OK) {
        throw std::runtime_error(std::format("market store bind failed | stage={}", what));
    }
}

/// 绑定 int（失败抛异常）
void bind_int(Statement& statement, int index, std::int32_t value, std::string_view what) {
    if (sqlite3_bind_int(statement.get(), index, value) != SQLITE_OK) {
        throw std::runtime_error(std::format("market store bind failed | stage={}", what));
    }
}

/// 执行无结果 DDL/事务语句
void exec(sqlite3* db, const char* sql, std::string_view what) {
    char* error = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
        const std::string message = error != nullptr ? error : sqlite3_errmsg(db);
        sqlite3_free(error);
        throw std::runtime_error(
            std::format("market store {} failed | error=\"{}\"", what, message));
    }
}

/// 品种级 / 交易所级行是否存在
[[nodiscard]] bool key_exists(sqlite3* db, std::string_view key, std::string_view key_type) {
    Statement statement(db, "SELECT 1 FROM trading_sessions WHERE key = ?1 AND key_type = ?2");
    bind_text(statement, 1, key, "lookup_key");
    bind_text(statement, 2, key_type, "lookup_key");
    return statement.step_row("lookup_key");
}

/// 该 key 的段行/竞价行是否有残留（用户可能只删了主表行；见 `insert_seed_key` 的防御）
[[nodiscard]] bool any_child_rows(sqlite3* db, std::string_view key) {
    {
        Statement statement(db, "SELECT 1 FROM trading_session_segments WHERE key = ?1 LIMIT 1");
        bind_text(statement, 1, key, "seed_child_exists");
        if (statement.step_row("seed_child_exists")) {
            return true;
        }
    }
    Statement statement(db, "SELECT 1 FROM auction_windows WHERE key = ?1 LIMIT 1");
    bind_text(statement, 1, key, "seed_child_exists");
    return statement.step_row("seed_child_exists");
}

/// 写一个 key 的 seed 行（key 已存在时整行跳过；调用方保证在事务内）
void insert_seed_key(sqlite3* db,
                     std::string_view key,
                     std::string_view key_type,
                     std::string_view exchange_id,
                     const SessionPattern& pattern) {
    // 已存在的 key 一律不动（用户手工改的行优先）：主表行存在即整行跳过。
    // **主表行缺失但子行残留**（用户只删了主表行）也按「已存在」跳过：照常插子行会撞
    // `(key, seq)` 主键 → 整个种子事务回滚 → dzweb 每次启动都失败。用户直接改库是
    // ADR 0018 的承诺，必须容忍「删一半」的形态（该 key 的查找按 Missing 降级并记诊断）。
    if (key_exists(db, key, key_type) || any_child_rows(db, key)) {
        return;
    }
    {
        // `ON CONFLICT(key) DO NOTHING` 是第二道防线：单写者下不会命中，但让种子对
        // 「并发/残留」都幂等，而不是把启动依赖赌在一次 SELECT 上。
        Statement insert(db,
                         "INSERT INTO trading_sessions(key, key_type, exchange_id) "
                         "VALUES(?1, ?2, ?3) ON CONFLICT(key) DO NOTHING");
        bind_text(insert, 1, key, "seed_key");
        bind_text(insert, 2, key_type, "seed_key");
        if (exchange_id.empty()) {
            if (sqlite3_bind_null(insert.get(), 3) != SQLITE_OK) {
                throw std::runtime_error("market store bind failed | stage=seed_key");
            }
        } else {
            bind_text(insert, 3, exchange_id, "seed_key");
        }
        insert.step_done("seed_key");
    }
    {
        Statement insert(db,
                         "INSERT INTO trading_session_segments(key, seq, begin_sec, end_sec) "
                         "VALUES(?1, ?2, ?3, ?4) ON CONFLICT(key, seq) DO NOTHING");
        for (std::int32_t i = 0; i < pattern.session_count; ++i) {
            const TimeRange& range = pattern.sessions[static_cast<std::size_t>(i)];
            bind_text(insert, 1, key, "seed_segment");
            bind_int(insert, 2, i, "seed_segment");
            bind_int(insert, 3, range.begin_sec, "seed_segment");
            bind_int(insert, 4, range.end_sec, "seed_segment");
            insert.step_done("seed_segment");
            sqlite3_reset(insert.get());
            sqlite3_clear_bindings(insert.get());
        }
    }
    {
        Statement insert(db,
                         "INSERT INTO auction_windows(key, seq, kind, begin_sec, end_sec) "
                         "VALUES(?1, ?2, ?3, ?4, ?5) ON CONFLICT(key, seq) DO NOTHING");
        for (std::int32_t i = 0; i < pattern.auction_count; ++i) {
            const TimeRange& range = pattern.auctions[static_cast<std::size_t>(i)];
            bind_text(insert, 1, key, "seed_auction");
            bind_int(insert, 2, i, "seed_auction");
            bind_text(insert, 3, kAuctionKindOpen, "seed_auction");
            bind_int(insert, 4, range.begin_sec, "seed_auction");
            bind_int(insert, 5, range.end_sec, "seed_auction");
            insert.step_done("seed_auction");
            sqlite3_reset(insert.get());
            sqlite3_clear_bindings(insert.get());
        }
    }
}

/// 读一个 key 的段行与竞价行（`seq` 升序；调用前已确认 key 存在）
void load_key_rows(sqlite3* db, std::string_view key, SessionLookupResult* result) {
    {
        Statement select(db,
                         "SELECT begin_sec, end_sec FROM trading_session_segments "
                         "WHERE key = ?1 ORDER BY seq");
        bind_text(select, 1, key, "lookup_segments");
        while (select.step_row("lookup_segments")) {
            result->sessions.push_back(SessionSegmentRow{
                .begin_sec = sqlite3_column_int(select.get(), 0),
                .end_sec = sqlite3_column_int(select.get(), 1),
            });
        }
    }
    {
        Statement select(db,
                         "SELECT kind, begin_sec, end_sec FROM auction_windows "
                         "WHERE key = ?1 ORDER BY seq");
        bind_text(select, 1, key, "lookup_auctions");
        while (select.step_row("lookup_auctions")) {
            const auto* kind = reinterpret_cast<const char*>(sqlite3_column_text(select.get(), 0));
            result->auctions.push_back(AuctionWindowRow{
                .kind = kind != nullptr ? std::string(kind) : std::string{},
                .begin_sec = sqlite3_column_int(select.get(), 1),
                .end_sec = sqlite3_column_int(select.get(), 2),
            });
        }
    }
}

}  // namespace

void create_trading_session_schema(sqlite3* db) {
    if (db == nullptr) {
        throw std::runtime_error("market store unavailable | reason=null_handle");
    }
    // 超时必须在 DDL **之前**设好（#642 顺带修复）：本层承诺「任何调用方都能安全地
    // 建表」，而多写入者下并发建表若跑在 busy_timeout=0 上会立即失败。
    // 只抬到下限、不覆盖调用方已设的更大值（master 建库是 15 s，ADR 0073 决策 2）。
    ensure_min_busy_timeout(db);
    exec(db, kSchemaSql, "create trading session schema");
}

void seed_trading_sessions(sqlite3* db) {
    if (db == nullptr) {
        throw std::runtime_error("market store unavailable | reason=null_handle");
    }
    ensure_min_busy_timeout(db);
    exec(db, "BEGIN IMMEDIATE", "seed transaction begin");
    try {
        for (const ProductSessionSeed& seed : product_seeds()) {
            const auto index = static_cast<std::size_t>(seed.pattern);
            if (index >= session_patterns().size()) {
                throw std::runtime_error("market store seed pattern index out of range");
            }
            insert_seed_key(db, seed.key, kKeyTypeProduct, seed.exchange_id,
                            session_patterns()[index]);
        }
        for (const ExchangeSessionSeed& seed : exchange_seeds()) {
            // 交易所级默认行：exchange_id 复用 key（每个默认行就属于该交易所），
            // 便于按 exchange_id 统一过滤。
            insert_seed_key(db, seed.key, kKeyTypeExchange, seed.key, seed.pattern);
        }
    } catch (...) {
        exec(db, "ROLLBACK", "seed transaction rollback");
        throw;
    }
    exec(db, "COMMIT", "seed transaction commit");
}

SessionLookupResult lookup_trading_sessions(sqlite3* db,
                                            std::string_view product_id,
                                            std::string_view exchange_id) {
    SessionLookupResult result;
    if (db == nullptr) {
        result.message = "trading session data source unavailable";
        return result;
    }
    try {
        std::string key;
        if (!product_id.empty()) {
            if (key_exists(db, product_id, kKeyTypeProduct)) {
                key = std::string(product_id);
            }
        }
        if (key.empty() && !exchange_id.empty()) {
            if (key_exists(db, exchange_id, kKeyTypeExchange)) {
                key = std::string(exchange_id);
                result.exchange_default = true;
            }
        }
        if (key.empty()) {
            result.status = SessionLookupStatus::Missing;
            result.message = std::format("no trading session row for product {} and exchange {}",
                                         product_id, exchange_id);
            return result;
        }
        load_key_rows(db, key, &result);
        result.status = SessionLookupStatus::Loaded;
    } catch (const std::exception&) {
        // 数据源不可用时策略只能降级，不能崩：SQL 错误/表缺失统一转 SourceUnavailable。
        result.status = SessionLookupStatus::SourceUnavailable;
        result.sessions.clear();
        result.auctions.clear();
        result.exchange_default = false;
        result.message = "trading session data source query failed";
    }
    return result;
}

}  // namespace dztrader::marketstore
