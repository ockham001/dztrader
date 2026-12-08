/**
 * @file trading_sessions.cpp
 * @brief 交易小节 / 集合竞价三表的建表与种子写入实现
 *
 * 直连 sqlite3 C API（不依赖 SDK 私有 DB 端口）：写端是建库方的连接（本层不感知库文件
 * 路径）。**读端不在这里**——策略 SDK 经数据库句柄的行情域连接读同一个库
 * （`libs/strategy_api/src/trading_sessions.cpp`，#650、ADR 0074 决策 3）。
 *
 * 建表 DDL 由 `trading_session_schema.h` 的声明机械生成（`dbschema::build_schema_ddl`）：
 * 列名/列序/主键/默认值只有那一份，本文件不写第二份 DDL 原文。
 */
#include <dztrader/marketstore/trading_sessions.h>

#include <sqlite3.h>

#include <dztrader/dbschema/table_schema.h>
#include <dztrader/marketstore/trading_session_schema.h>

#include <format>
#include <stdexcept>
#include <string>
#include <string_view>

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

/// 三张表的建表/建索引 DDL（幂等 `IF NOT EXISTS`），由声明机械生成——本层不写第二份列清单。
const std::string& schema_ddl() {
    static const std::string kDdl = dbschema::build_schema_ddl(trading_session_schemas());
    return kDdl;
}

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

/// 该 key 的段行/竞价行是否有残留（用户可能只删了主表行；见 `seed_rows` 的防御）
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

/// 写一个 key 的主表 seed 行（调用方保证在事务内）
void insert_session_row(sqlite3* db,
                        std::string_view key,
                        std::string_view key_type,
                        std::string_view exchange_id) {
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

/// 写一个 key 的全部段行（调用方保证在事务内）
void insert_segment_rows(sqlite3* db, std::string_view key, const SessionPattern& pattern) {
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

/// 写一个 key 的全部竞价行（调用方保证在事务内）
void insert_auction_rows(sqlite3* db, std::string_view key, const SessionPattern& pattern) {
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

/// 品种种子的组合下标解析（越界即种子声明错误）
const SessionPattern& session_pattern_for(ProductPattern pattern) {
    const auto index = static_cast<std::size_t>(pattern);
    if (index >= session_patterns().size()) {
        throw std::runtime_error("market store seed pattern index out of range");
    }
    return session_patterns()[index];
}

/// 全部三张表的播种目标（全量契约 `seed_trading_sessions` 用）
constexpr TradingSessionSeedTargets kAllSeedTargets{true, true, true};

/// 目标表是否被选中（表名口径与 `trading_session_schemas()` 同源；未知表名视为声明漂移）
[[nodiscard]] bool seed_target_selected(const TradingSessionSeedTargets& targets,
                                        std::string_view table_name) {
    if (table_name == kTradingSessionsTable) {
        return targets.trading_sessions;
    }
    if (table_name == kTradingSessionSegmentsTable) {
        return targets.trading_session_segments;
    }
    if (table_name == kAuctionWindowsTable) {
        return targets.auction_windows;
    }
    throw std::runtime_error(
        std::format("market store unknown session table | name={}", table_name));
}

/// 统一播种循环（调用方保证在事务内）。
///
/// `missing_keys_only = true`（`seed_trading_sessions` 的全量契约）：已存在的 key 整组跳过；
/// `false`（建库门面逐表自愈）：只写 `targets` 指定的表——目标表必须刚建出、必为空，
/// 因此不做「已存在 key 不动」门禁（否则删表自愈后该表会一直空着）。
void seed_rows(sqlite3* db, const TradingSessionSeedTargets& targets, bool missing_keys_only) {
    const auto emit = [&](std::string_view key, std::string_view key_type,
                          std::string_view exchange_id, const SessionPattern& pattern) {
        if (missing_keys_only) {
            // 已存在的 key 一律不动（用户手工改的行优先）：主表行存在即整组跳过。
            // **主表行缺失但子行残留**（用户只删了主表行）也按「已存在」跳过：照常插子行会撞
            // `(key, seq)` 主键 → 整个种子事务回滚 → 建库启动失败（master 记 ERROR 降级）。
            // 用户直接改库是 ADR 0018 的承诺，必须容忍「删一半」的形态（该 key 的查找按
            // Missing 降级并记诊断）。
            if (key_exists(db, key, key_type) || any_child_rows(db, key)) {
                return;
            }
            insert_session_row(db, key, key_type, exchange_id);
            insert_segment_rows(db, key, pattern);
            insert_auction_rows(db, key, pattern);
            return;
        }
        if (targets.trading_sessions) {
            insert_session_row(db, key, key_type, exchange_id);
        }
        if (targets.trading_session_segments) {
            insert_segment_rows(db, key, pattern);
        }
        if (targets.auction_windows) {
            insert_auction_rows(db, key, pattern);
        }
    };
    for (const ProductSessionSeed& seed : product_seeds()) {
        emit(seed.key, kKeyTypeProduct, seed.exchange_id, session_pattern_for(seed.pattern));
    }
    for (const ExchangeSessionSeed& seed : exchange_seeds()) {
        // 交易所级默认行：exchange_id 复用 key（每个默认行就属于该交易所），
        // 便于按 exchange_id 统一过滤。
        emit(seed.key, kKeyTypeExchange, seed.key, seed.pattern);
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
    exec(db, schema_ddl().c_str(), "create trading session schema");
}

void seed_trading_sessions(sqlite3* db) {
    if (db == nullptr) {
        throw std::runtime_error("market store unavailable | reason=null_handle");
    }
    ensure_min_busy_timeout(db);
    exec(db, "BEGIN IMMEDIATE", "seed transaction begin");
    try {
        seed_rows(db, kAllSeedTargets, true);
    } catch (...) {
        exec(db, "ROLLBACK", "seed transaction rollback");
        throw;
    }
    exec(db, "COMMIT", "seed transaction commit");
}

void create_and_seed_trading_sessions(sqlite3* db, const TradingSessionSeedTargets& targets) {
    if (db == nullptr) {
        throw std::runtime_error("market store unavailable | reason=null_handle");
    }
    // 目标表全 false = 没有本次缺失的表：不开事务（齐全路径要求已存在的表零写入）。
    if (!targets.any()) {
        return;
    }
    ensure_min_busy_timeout(db);
    // 建表与播种同一事务：任一步失败即回滚、表回到缺失态，下次启动仍会补建补播——不会
    // 留下「表建出但没播种、四表齐全后永久零写入」的半成品（#697）。
    exec(db, "BEGIN IMMEDIATE", "schema build transaction begin");
    try {
        for (const dbschema::TableSchema& table : trading_session_schemas()) {
            if (!seed_target_selected(targets, table.name)) {
                continue;
            }
            // DDL 由声明机械生成（幂等 `IF NOT EXISTS`）：目标表已被只读探测判为缺失
            exec(db, dbschema::build_table_ddl(table).c_str(), "create trading session schema");
        }
        seed_rows(db, targets, false);
    } catch (...) {
        exec(db, "ROLLBACK", "schema build transaction rollback");
        throw;
    }
    exec(db, "COMMIT", "schema build transaction commit");
}

}  // namespace dztrader::marketstore
