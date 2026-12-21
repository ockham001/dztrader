/**
 * @file strategy_io.cpp
 * @brief 策略库（strategy.db）建库/重建门面、UTF-8 清洗与只读游标分页查询实现。
 *
 * 直连 sqlite3 C API（与 `dzmarketstore` 的 `market_db.cpp` 同一形态但独立演进：
 * 表集、版本与重建语义不同，不共用实现）。主进程唯一写者，dzweb 只读查询。
 */
#include <dztrader/platform/strategy_io.h>

#include <sqlite3.h>

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace dztrader::platform {

namespace {

/// 建库/重建等待超时：与写端相同的多写入者排队预算（ADR 0090 决策 4）。
constexpr int kBuildBusyTimeoutMs = kStrategyWriteBusyTimeoutMs;

/// 探测既有库的等待超时：健康库可能只是暂时被写者持锁，等一会儿再判定。
constexpr int kProbeBusyTimeoutMs = 5000;

constexpr std::string_view kTableName = "strategy_io";
constexpr std::string_view kSidIndexName = "idx_strategy_io_sid_id";
constexpr std::string_view kTsIndexName = "idx_strategy_io_ts";

constexpr char kReplacementUtf8[] = "\xEF\xBF\xBD";

std::string timestamp_now() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    return std::format("{:04d}{:02d}{:02d}-{:02d}{:02d}{:02d}", local.tm_year + 1900,
                       local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec);
}

std::string error_text(const std::filesystem::path& path,
                       std::string_view action,
                       const std::string& error) {
    return std::format("strategy db {} | path={} error=\"{}\"", action, path.string(), error);
}

void ensure_parent_dir(const std::filesystem::path& path) {
    std::error_code ec;
    const std::filesystem::path parent = path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }
    if (ec) {
        throw std::runtime_error(error_text(path, "parent dir create failed", ec.message()));
    }
}

/// 执行一条无结果 SQL（失败抛异常，消息带 sqlite 原文）。
void exec(sqlite3* db, const char* sql, std::string_view what, const std::filesystem::path& path) {
    char* error = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
        const std::string message = error != nullptr ? error : sqlite3_errmsg(db);
        sqlite3_free(error);
        throw std::runtime_error(error_text(path, what, message));
    }
}

/// 连接级 PRAGMA：WAL + 写等待超时。WAL 转换失败抛异常（返回值必须是 `wal`）。
void apply_write_pragmas(sqlite3* db, const std::filesystem::path& path) {
    if (sqlite3_busy_timeout(db, kBuildBusyTimeoutMs) != SQLITE_OK) {
        throw std::runtime_error(error_text(path, "busy timeout setup failed", ""));
    }
    // WAL 是库级持久属性（写进库头），建库方设一次，其余连接继承。
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "PRAGMA journal_mode=WAL", -1, &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(error_text(path, "wal prepare failed", sqlite3_errmsg(db)));
    }
    std::string mode;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        mode = text != nullptr ? std::string(text) : std::string{};
    }
    sqlite3_finalize(stmt);
    if (mode != "wal") {
        throw std::runtime_error(error_text(path, "wal conversion failed", "mode=" + mode));
    }
}

/// 打开一个可写连接（失败抛异常；成功由调用方 close）。
sqlite3* open_write(const std::filesystem::path& path) {
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(path.string().c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                        nullptr) != SQLITE_OK) {
        const std::string message = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
        if (db != nullptr) {
            sqlite3_close(db);
        }
        throw std::runtime_error(error_text(path, "open failed", message));
    }
    return db;
}

/// 主 result code（低 8 位）：扩展码的主码才是分类依据。
int primary_code(int code) { return code > 0 ? (code & 0xFF) : code; }

bool is_corrupt_code(int code) {
    const int primary = primary_code(code);
    return primary == SQLITE_CORRUPT || primary == SQLITE_NOTADB;
}

[[noreturn]] void throw_retryable_probe_error(const std::filesystem::path& path,
                                              int sqlite_result_code,
                                              std::string_view error) {
    const bool lock_contention = primary_code(sqlite_result_code) == SQLITE_BUSY ||
                                 primary_code(sqlite_result_code) == SQLITE_LOCKED;
    throw std::runtime_error(
        std::format("strategy db probe {} retryable | path={} code={} error=\"{}\"",
                    lock_contention ? "busy or locked" : "open failed", path.string(),
                    sqlite_result_code, error));
}

/// 建表 + 索引 + 版本（新文件路径）。调用方负责打开与 WAL/超时。
///
/// 事务内写入 `user_version`：中途失败回滚后文件没有版本，下次启动走「版本不符」改名
/// 重建，天然回到干净状态。
void build_contents(sqlite3* db, const std::filesystem::path& path) {
    exec(db, "BEGIN IMMEDIATE", "schema transaction begin failed", path);
    try {
        const std::string table_ddl = std::format(
            "CREATE TABLE {} ("
            "id INTEGER PRIMARY KEY AUTOINCREMENT, "
            "strategy_id TEXT NOT NULL, "
            "direction TEXT NOT NULL CHECK(direction IN ('in','out')), "
            "ts INTEGER NOT NULL, "
            "content TEXT NOT NULL)",
            kTableName);
        exec(db, table_ddl.c_str(), "schema build failed", path);
        const std::string sid_index_ddl =
            std::format("CREATE INDEX {} ON {}(strategy_id, id)", kSidIndexName, kTableName);
        exec(db, sid_index_ddl.c_str(), "sid index build failed", path);
        const std::string ts_index_ddl =
            std::format("CREATE INDEX {} ON {}(ts)", kTsIndexName, kTableName);
        exec(db, ts_index_ddl.c_str(), "ts index build failed", path);
        exec(db, std::format("PRAGMA user_version={}", kStrategySchemaVersion).c_str(),
             "schema version write failed", path);
        exec(db, "COMMIT", "schema transaction commit failed", path);
    } catch (...) {
        char* error = nullptr;
        (void)sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, &error);
        sqlite3_free(error);
        throw;
    }
}

void create_new(const std::filesystem::path& path) {
    ensure_parent_dir(path);
    sqlite3* db = open_write(path);
    try {
        apply_write_pragmas(db, path);
        build_contents(db, path);
    } catch (...) {
        sqlite3_close(db);
        throw;
    }
    sqlite3_close(db);
}

/// 探测既有库版本与门禁表是否存在。返回 false = 明确损坏（SQLITE_CORRUPT / SQLITE_NOTADB，
/// 按损坏库改名重建）；返回 true 时写 version 与 table_present。
/// 其余失败（busy/locked/cantopen/ioerr 等）抛 std::runtime_error（可重试，不得把健康库改名）。
bool probe_existing(const std::filesystem::path& path, int& version, bool& table_present) {
    sqlite3* db = nullptr;
    const int open_rc = sqlite3_open_v2(path.string().c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
    if (open_rc != SQLITE_OK) {
        const std::string message = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
        const int code = db != nullptr ? sqlite3_extended_errcode(db) : open_rc;
        if (db != nullptr) {
            sqlite3_close(db);
        }
        // 打开失败也可能是「文件不是库」（NOTADB/CORRUPT 由首次读页暴露），此处按可重试处理。
        throw_retryable_probe_error(path, primary_code(code), message);
    }

    struct Guard {
        sqlite3* db;
        ~Guard() { sqlite3_close(db); }
    } guard{db};

    if (sqlite3_busy_timeout(db, kProbeBusyTimeoutMs) != SQLITE_OK) {
        throw std::runtime_error(error_text(path, "probe busy timeout setup failed", ""));
    }

    version = 0;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "PRAGMA user_version", -1, &stmt, nullptr) != SQLITE_OK) {
        const int code = sqlite3_extended_errcode(db);
        const std::string message = sqlite3_errmsg(db);
        sqlite3_finalize(stmt);
        if (is_corrupt_code(code)) {
            return false;
        }
        throw_retryable_probe_error(path, primary_code(code), message);
    }
    {
        const int step_rc = sqlite3_step(stmt);
        if (step_rc == SQLITE_ROW) {
            version = sqlite3_column_int(stmt, 0);
        } else if (step_rc != SQLITE_DONE) {
            const int code = sqlite3_extended_errcode(db);
            const std::string message = sqlite3_errmsg(db);
            sqlite3_finalize(stmt);
            if (is_corrupt_code(code)) {
                return false;
            }
            throw_retryable_probe_error(path, primary_code(code), message);
        }
    }
    sqlite3_finalize(stmt);

    table_present = false;
    const std::string sql =
        std::format("SELECT 1 FROM sqlite_master WHERE type='table' AND name='{}'", kTableName);
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        const int code = sqlite3_extended_errcode(db);
        const std::string message = sqlite3_errmsg(db);
        sqlite3_finalize(stmt);
        if (is_corrupt_code(code)) {
            return false;
        }
        throw_retryable_probe_error(path, primary_code(code), message);
    }
    const int step_rc = sqlite3_step(stmt);
    if (step_rc == SQLITE_ROW) {
        table_present = true;
    } else if (step_rc != SQLITE_DONE) {
        const int code = sqlite3_extended_errcode(db);
        const std::string message = sqlite3_errmsg(db);
        sqlite3_finalize(stmt);
        if (is_corrupt_code(code)) {
            return false;
        }
        throw_retryable_probe_error(path, primary_code(code), message);
    }
    sqlite3_finalize(stmt);
    return true;
}

/// 只读查询失败分类（对齐 apps/webui/td_read_db.cpp 的 SQLite 错误分类口径）：
/// BUSY/LOCKED → busy；CORRUPT/NOTADB/READONLY/CANTOPEN → open_failed；其余 → query_failed。
StrategyIoAvailability read_failure_availability(int code) {
    switch (primary_code(code)) {
        case SQLITE_BUSY:
        case SQLITE_LOCKED:
            return StrategyIoAvailability::Busy;
        case SQLITE_CORRUPT:
        case SQLITE_NOTADB:
        case SQLITE_READONLY:
        case SQLITE_CANTOPEN:
            return StrategyIoAvailability::OpenFailed;
        default:
            return StrategyIoAvailability::QueryFailed;
    }
}

/// 只读打开失败分类：等锁 → busy；其余（含未知码）→ open_failed（与 td_read_db 同口径）。
StrategyIoAvailability open_failure_availability(int code) {
    switch (primary_code(code)) {
        case SQLITE_BUSY:
        case SQLITE_LOCKED:
            return StrategyIoAvailability::Busy;
        default:
            return StrategyIoAvailability::OpenFailed;
    }
}

std::string column_text_bytes(sqlite3_stmt* stmt, int column) {
    const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, column));
    const int bytes = sqlite3_column_bytes(stmt, column);
    if (text == nullptr || bytes <= 0) {
        return {};
    }
    return std::string(text, static_cast<std::size_t>(bytes));
}

bool is_continuation(unsigned char byte) { return (byte & 0xC0) == 0x80; }

// ===== 清理维护辅助（不抛异常；错误写入 error 字符串）=====

using BindDeleteFn = std::function<bool(sqlite3_stmt*, std::string&)>;

/// 执行无结果 SQL，失败时把 sqlite 错误写入 error（不抛异常）。
bool exec_quiet(sqlite3* db, const char* sql, std::string& error) {
    char* message = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &message) != SQLITE_OK) {
        error = message != nullptr ? message : sqlite3_errmsg(db);
        sqlite3_free(message);
        return false;
    }
    return true;
}

/// 尽力回滚（不覆盖原始错误）。
void rollback_quiet(sqlite3* db) {
    char* message = nullptr;
    (void)sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, &message);
    sqlite3_free(message);
}

/// 读取单值 PRAGMA 整数（如 freelist_count / page_count / busy_timeout）。
bool query_pragma_int(sqlite3* db, const char* sql, int64_t& value, std::string& error) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        error = sqlite3_errmsg(db);
        sqlite3_finalize(stmt);
        return false;
    }
    const int step_rc = sqlite3_step(stmt);
    if (step_rc != SQLITE_ROW) {
        error = sqlite3_errmsg(db);
        sqlite3_finalize(stmt);
        return false;
    }
    value = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return true;
}

/// 单批删除：BEGIN IMMEDIATE → DELETE → COMMIT（失败 ROLLBACK）。
/// 成功时 deleted 为实际删除行数；返回 false 时 error 非空。
bool delete_batch_in_transaction(
    sqlite3* db, const char* sql, const BindDeleteFn& bind, int64_t& deleted, std::string& error) {
    if (!exec_quiet(db, "BEGIN IMMEDIATE", error)) {
        return false;
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        error = sqlite3_errmsg(db);
        sqlite3_finalize(stmt);
        rollback_quiet(db);
        return false;
    }
    std::string bind_error;
    if (!bind(stmt, bind_error)) {
        error = bind_error.empty() ? sqlite3_errmsg(db) : bind_error;
        sqlite3_finalize(stmt);
        rollback_quiet(db);
        return false;
    }
    const int step_rc = sqlite3_step(stmt);
    if (step_rc != SQLITE_DONE) {
        error = sqlite3_errmsg(db);
        sqlite3_finalize(stmt);
        rollback_quiet(db);
        return false;
    }
    sqlite3_finalize(stmt);
    const int changes = sqlite3_changes(db);
    if (!exec_quiet(db, "COMMIT", error)) {
        rollback_quiet(db);
        return false;
    }
    deleted = changes > 0 ? static_cast<int64_t>(changes) : 0;
    return true;
}

struct BusyTimeoutGuard {
    sqlite3* db = nullptr;
    int previous_ms = 0;
    bool active = false;

    ~BusyTimeoutGuard() {
        if (active && db != nullptr) {
            sqlite3_busy_timeout(db, previous_ms);
        }
    }
};

StrategyIoCleanupStats cleanup_strategy_io_impl(sqlite3* db,
                                                const StrategyConsoleConfig& config,
                                                int64_t now_ms,
                                                const StrategyIoCleanupOptions& options) {
    StrategyIoCleanupStats stats;
    const int batch_size =
        options.batch_size > 0 ? options.batch_size : kStrategyIoCleanupBatchSize;

    auto abort_requested = [&options]() {
        if (!options.should_abort) {
            return false;
        }
        try {
            return options.should_abort();
        } catch (...) {
            return true;
        }
    };
    auto set_error = [&stats](const std::string& message) {
        if (stats.error.empty()) {
            stats.error = message;
        }
    };

    // 1. 按 ts 删超龄行（idx_strategy_io_ts）。
    const int64_t age_cutoff = now_ms - static_cast<int64_t>(config.max_age_days) * 86400000LL;
    for (;;) {
        if (abort_requested()) {
            stats.aborted = true;
            return stats;
        }
        int64_t deleted = 0;
        std::string error;
        const bool ok = delete_batch_in_transaction(
            db, kStrategyIoDeleteAgedSql,
            [age_cutoff, batch_size](sqlite3_stmt* stmt, std::string& bind_error) {
                if (sqlite3_bind_int64(stmt, 1, age_cutoff) != SQLITE_OK ||
                    sqlite3_bind_int(stmt, 2, batch_size) != SQLITE_OK) {
                    bind_error = sqlite3_errmsg(sqlite3_db_handle(stmt));
                    return false;
                }
                return true;
            },
            deleted, error);
        if (!ok) {
            set_error(error);
            return stats;
        }
        stats.deleted_age += deleted;
        if (deleted < batch_size) {
            break;
        }
        std::this_thread::yield();
    }

    // 2. 每策略超 max_rows_per_strategy 删最旧（idx_strategy_io_sid_id）。
    std::vector<std::string> over_strategies;
    {
        sqlite3_stmt* stmt = nullptr;
        constexpr char kOverStrategiesSql[] =
            "SELECT strategy_id FROM strategy_io GROUP BY strategy_id "
            "HAVING COUNT(*) > ? ORDER BY strategy_id";
        if (sqlite3_prepare_v2(db, kOverStrategiesSql, -1, &stmt, nullptr) != SQLITE_OK) {
            set_error(sqlite3_errmsg(db));
            sqlite3_finalize(stmt);
            return stats;
        }
        if (sqlite3_bind_int(stmt, 1, config.max_rows_per_strategy) != SQLITE_OK) {
            set_error(sqlite3_errmsg(db));
            sqlite3_finalize(stmt);
            return stats;
        }
        int step_rc = SQLITE_ROW;
        while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            over_strategies.push_back(column_text_bytes(stmt, 0));
        }
        if (step_rc != SQLITE_DONE) {
            set_error(sqlite3_errmsg(db));
            sqlite3_finalize(stmt);
            return stats;
        }
        sqlite3_finalize(stmt);
    }

    for (const std::string& strategy_id : over_strategies) {
        int64_t count = 0;
        {
            sqlite3_stmt* stmt = nullptr;
            constexpr char kCountByStrategySql[] =
                "SELECT COUNT(*) FROM strategy_io WHERE strategy_id = ?";
            if (sqlite3_prepare_v2(db, kCountByStrategySql, -1, &stmt, nullptr) != SQLITE_OK) {
                set_error(sqlite3_errmsg(db));
                sqlite3_finalize(stmt);
                return stats;
            }
            if (sqlite3_bind_text(stmt, 1, strategy_id.data(), static_cast<int>(strategy_id.size()),
                                  SQLITE_TRANSIENT) != SQLITE_OK) {
                set_error(sqlite3_errmsg(db));
                sqlite3_finalize(stmt);
                return stats;
            }
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                count = sqlite3_column_int64(stmt, 0);
            } else {
                set_error(sqlite3_errmsg(db));
                sqlite3_finalize(stmt);
                return stats;
            }
            sqlite3_finalize(stmt);
        }
        if (count <= config.max_rows_per_strategy) {
            continue;
        }
        int64_t remaining = count - config.max_rows_per_strategy;
        while (remaining > 0) {
            if (abort_requested()) {
                stats.aborted = true;
                return stats;
            }
            const int limit = static_cast<int>(std::min<int64_t>(batch_size, remaining));
            int64_t deleted = 0;
            std::string error;
            const bool ok = delete_batch_in_transaction(
                db, kStrategyIoDeleteStrategyOverflowSql,
                [&strategy_id, limit](sqlite3_stmt* stmt, std::string& bind_error) {
                    if (sqlite3_bind_text(stmt, 1, strategy_id.data(),
                                          static_cast<int>(strategy_id.size()),
                                          SQLITE_TRANSIENT) != SQLITE_OK ||
                        sqlite3_bind_int(stmt, 2, limit) != SQLITE_OK) {
                        bind_error = sqlite3_errmsg(sqlite3_db_handle(stmt));
                        return false;
                    }
                    return true;
                },
                deleted, error);
            if (!ok) {
                set_error(error);
                return stats;
            }
            stats.deleted_per_strategy += deleted;
            remaining -= deleted;
            if (deleted < limit) {
                break;
            }
            if (remaining > 0) {
                std::this_thread::yield();
            }
        }
    }

    // 3. 总量超 max_total_rows 删最旧（idx_strategy_io_ts，按 ts,id 升序）。
    int64_t total_count = 0;
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM strategy_io", -1, &stmt, nullptr) !=
            SQLITE_OK) {
            set_error(sqlite3_errmsg(db));
            sqlite3_finalize(stmt);
            return stats;
        }
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            total_count = sqlite3_column_int64(stmt, 0);
        } else {
            set_error(sqlite3_errmsg(db));
            sqlite3_finalize(stmt);
            return stats;
        }
        sqlite3_finalize(stmt);
    }
    if (total_count > config.max_total_rows) {
        int64_t remaining = total_count - config.max_total_rows;
        while (remaining > 0) {
            if (abort_requested()) {
                stats.aborted = true;
                return stats;
            }
            const int limit = static_cast<int>(std::min<int64_t>(batch_size, remaining));
            int64_t deleted = 0;
            std::string error;
            const bool ok = delete_batch_in_transaction(
                db, kStrategyIoDeleteTotalOverflowSql,
                [limit](sqlite3_stmt* stmt, std::string& bind_error) {
                    if (sqlite3_bind_int(stmt, 1, limit) != SQLITE_OK) {
                        bind_error = sqlite3_errmsg(sqlite3_db_handle(stmt));
                        return false;
                    }
                    return true;
                },
                deleted, error);
            if (!ok) {
                set_error(error);
                return stats;
            }
            stats.deleted_total += deleted;
            remaining -= deleted;
            if (deleted < limit) {
                break;
            }
            if (remaining > 0) {
                std::this_thread::yield();
            }
        }
    }

    // 4. 维护：freelist 占比高时尽力 VACUUM（捕获 BUSY/LOCKED、临时降低 busy_timeout），
    //    随后 best-effort wal_checkpoint(TRUNCATE)，最后恢复 busy_timeout。
    bool should_vacuum = false;
    {
        std::string pragma_error;
        int64_t freelist = 0;
        int64_t page_count = 0;
        if (!query_pragma_int(db, "PRAGMA freelist_count", freelist, pragma_error) ||
            !query_pragma_int(db, "PRAGMA page_count", page_count, pragma_error)) {
            set_error(pragma_error);
        } else if (freelist > 0 && page_count > 0 &&
                   freelist * 100 >= page_count * kStrategyVacuumFreelistPercent) {
            should_vacuum = true;
        }
    }

    BusyTimeoutGuard timeout_guard;
    {
        std::string timeout_error;
        int64_t previous_timeout = kStrategyWriteBusyTimeoutMs;
        if (query_pragma_int(db, "PRAGMA busy_timeout", previous_timeout, timeout_error)) {
            timeout_guard.db = db;
            timeout_guard.previous_ms = static_cast<int>(previous_timeout);
            timeout_guard.active = true;
        } else {
            timeout_guard.db = db;
            timeout_guard.previous_ms = kStrategyWriteBusyTimeoutMs;
            timeout_guard.active = true;
        }
        if (sqlite3_busy_timeout(db, kStrategyMaintenanceBusyTimeoutMs) != SQLITE_OK) {
            set_error(sqlite3_errmsg(db));
        }

        if (should_vacuum) {
            if (options.before_vacuum) {
                try {
                    options.before_vacuum();
                } catch (...) {
                    // 测试接缝回调异常不影响清理结果
                }
            }
            stats.vacuum_attempted = true;
            char* message = nullptr;
            const int rc = sqlite3_exec(db, "VACUUM", nullptr, nullptr, &message);
            if (rc == SQLITE_OK) {
                stats.vacuum_performed = true;
            } else {
                const int code = db != nullptr ? sqlite3_extended_errcode(db) : rc;
                const int primary = primary_code(code);
                if (primary == SQLITE_BUSY || primary == SQLITE_LOCKED) {
                    stats.vacuum_busy = true;
                } else {
                    set_error(std::format("vacuum failed | code={} error=\"{}\"", code,
                                          message != nullptr ? message : sqlite3_errmsg(db)));
                }
            }
            sqlite3_free(message);
        }

        stats.checkpoint_attempted = true;
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, "PRAGMA wal_checkpoint(TRUNCATE)", -1, &stmt, nullptr) !=
            SQLITE_OK) {
            set_error(sqlite3_errmsg(db));
            sqlite3_finalize(stmt);
        } else {
            const int step_rc = sqlite3_step(stmt);
            if (step_rc == SQLITE_ROW) {
                if (sqlite3_column_int(stmt, 0) == 0) {
                    stats.checkpoint_performed = true;
                } else {
                    stats.checkpoint_busy = true;
                }
            } else if (step_rc == SQLITE_DONE) {
                stats.checkpoint_performed = true;
            } else {
                const int code = sqlite3_extended_errcode(db);
                const int primary = primary_code(code);
                if (primary == SQLITE_BUSY || primary == SQLITE_LOCKED) {
                    stats.checkpoint_busy = true;
                } else {
                    set_error(std::format("wal checkpoint failed | code={} error=\"{}\"", code,
                                          sqlite3_errmsg(db)));
                }
            }
            sqlite3_finalize(stmt);
        }
    }

    return stats;
}

}  // namespace

std::string quarantine_strategy_db(const std::filesystem::path& path) {
    const std::string main = path.string();
    const std::string stamp = timestamp_now();
    std::string target = main + ".old-" + stamp;
    for (int index = 1;
         std::filesystem::exists(target) || std::filesystem::exists(target + "-wal") ||
         std::filesystem::exists(target + "-shm");
         ++index) {
        target = main + ".old-" + stamp + "-" + std::to_string(index);
    }
    std::error_code ec;
    std::filesystem::rename(main, target, ec);
    if (ec) {
        throw std::runtime_error(error_text(path, "backup rename failed", ec.message()));
    }
    for (const std::string_view suffix : {"-wal", "-shm"}) {
        const std::string sidecar = main + std::string(suffix);
        if (!std::filesystem::exists(sidecar)) {
            continue;
        }
        std::filesystem::rename(sidecar, target + std::string(suffix), ec);
        if (ec) {
            throw std::runtime_error(
                error_text(path, "backup sidecar rename failed", ec.message()));
        }
    }
    return target;
}

StrategyDbInitReport ensure_strategy_db(const std::filesystem::path& path) {
    StrategyDbInitReport report;
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) {
        throw std::runtime_error(error_text(path, "exists check failed", ec.message()));
    }

    if (!exists) {
        create_new(path);
        report.status = StrategyDbInitReport::Status::Created;
        return report;
    }

    // 目录/设备/管道等非普通文件不是可恢复的策略库：可重试错误，不改名、不建库。
    const bool regular = std::filesystem::is_regular_file(path, ec);
    if (ec) {
        throw std::runtime_error(error_text(path, "file type check failed", ec.message()));
    }
    if (!regular) {
        throw std::runtime_error(
            std::format("strategy db path is not a regular file | path={}", path.string()));
    }

    int version = 0;
    bool table_present = false;
    const bool readable = probe_existing(path, version, table_present);
    if (readable && version == kStrategySchemaVersion && table_present) {
        report.status = StrategyDbInitReport::Status::Existing;
        report.previous_version = version;
        return report;
    }

    // 旧版本 / 损坏 / 版本一致但表缺失：连同伴生文件改名保留 + 新建（历史丢失已接受）。
    report.status = StrategyDbInitReport::Status::Rebuilt;
    report.previous_version = readable ? version : -1;
    report.rebuild_reason = readable && version != kStrategySchemaVersion
                                ? "schema_version_mismatch"
                                : "corrupt_or_unreadable";
    report.backup_path = quarantine_strategy_db(path);
    create_new(path);
    return report;
}

std::string sanitize_utf8_replace(std::string_view input) {
    std::string output;
    output.reserve(input.size());
    const auto* bytes = reinterpret_cast<const unsigned char*>(input.data());
    const std::size_t size = input.size();
    std::size_t index = 0;
    while (index < size) {
        const unsigned char lead = bytes[index];
        if (lead < 0x80) {
            output.push_back(static_cast<char>(lead));
            ++index;
            continue;
        }

        std::size_t expected = 0;
        unsigned char min_second = 0x80;
        unsigned char max_second = 0xBF;
        if (lead >= 0xC2 && lead <= 0xDF) {
            expected = 2;
        } else if (lead == 0xE0) {
            expected = 3;
            min_second = 0xA0;
        } else if ((lead >= 0xE1 && lead <= 0xEC) || (lead >= 0xEE && lead <= 0xEF)) {
            expected = 3;
        } else if (lead == 0xED) {
            expected = 3;
            max_second = 0x9F;
        } else if (lead == 0xF0) {
            expected = 4;
            min_second = 0x90;
        } else if (lead >= 0xF1 && lead <= 0xF3) {
            expected = 4;
        } else if (lead == 0xF4) {
            expected = 4;
            max_second = 0x8F;
        } else {
            // 0x80-0xC1、0xF5-0xFF：不可能作为任何合法序列的首字节。
            output.append(kReplacementUtf8, sizeof(kReplacementUtf8) - 1);
            ++index;
            continue;
        }

        // Unicode §3.9 最大合法子部分：只把能构成合法前缀的字节合起来替换为一个 U+FFFD，
        // 其余非法字节留给后续轮次各自替换。
        std::size_t valid_prefix = 1;
        if (index + 1 < size && bytes[index + 1] >= min_second && bytes[index + 1] <= max_second) {
            valid_prefix = 2;
            if (expected >= 3 && index + 2 < size && is_continuation(bytes[index + 2])) {
                valid_prefix = 3;
                if (expected >= 4 && index + 3 < size && is_continuation(bytes[index + 3])) {
                    valid_prefix = 4;
                }
            }
        }

        if (valid_prefix == expected) {
            output.append(input.data() + index, expected);
        } else {
            output.append(kReplacementUtf8, sizeof(kReplacementUtf8) - 1);
        }
        index += valid_prefix;
    }
    return output;
}

const char* strategy_io_reason_text(StrategyIoAvailability availability) {
    switch (availability) {
        case StrategyIoAvailability::Ok:
            return nullptr;
        case StrategyIoAvailability::NotFound:
            return "not_found";
        case StrategyIoAvailability::SchemaMismatch:
            return "schema_mismatch";
        case StrategyIoAvailability::OpenFailed:
            return "open_failed";
        case StrategyIoAvailability::Busy:
            return "busy";
        case StrategyIoAvailability::QueryFailed:
            return "query_failed";
    }
    return nullptr;
}

StrategyIoCleanupStats cleanup_strategy_io(sqlite3* db,
                                           const StrategyConsoleConfig& config,
                                           int64_t now_ms,
                                           const StrategyIoCleanupOptions& options) {
    if (db == nullptr) {
        StrategyIoCleanupStats stats;
        stats.error = "strategy db handle is null";
        return stats;
    }
    try {
        return cleanup_strategy_io_impl(db, config, now_ms, options);
    } catch (const std::exception& e) {
        StrategyIoCleanupStats stats;
        stats.error = e.what();
        return stats;
    } catch (...) {
        StrategyIoCleanupStats stats;
        stats.error = "unknown exception";
        return stats;
    }
}

StrategyIoQueryResult query_strategy_io(const std::filesystem::path& path,
                                        const std::string& strategy_id,
                                        std::optional<int64_t> before_id,
                                        int limit,
                                        int busy_timeout_ms) {
    StrategyIoQueryResult result;
    auto degrade = [&result](StrategyIoAvailability availability) -> StrategyIoQueryResult& {
        result.availability = availability;
        result.items.clear();
        result.next_cursor.reset();
        return result;
    };

    try {
        if (path.empty()) {
            return degrade(StrategyIoAvailability::NotFound);
        }
        std::error_code ec;
        const bool exists = std::filesystem::exists(path, ec);
        if (ec) {
            return degrade(StrategyIoAvailability::OpenFailed);
        }
        if (!exists) {
            return degrade(StrategyIoAvailability::NotFound);
        }
        const bool regular = std::filesystem::is_regular_file(path, ec);
        if (ec || !regular) {
            return degrade(StrategyIoAvailability::OpenFailed);
        }

        sqlite3* db = nullptr;
        const int open_rc =
            sqlite3_open_v2(path.string().c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
        if (open_rc != SQLITE_OK) {
            const int code = db != nullptr ? sqlite3_extended_errcode(db) : open_rc;
            if (db != nullptr) {
                sqlite3_close(db);
            }
            return degrade(open_failure_availability(code));
        }

        struct Guard {
            sqlite3* db;
            ~Guard() { sqlite3_close(db); }
        } guard{db};

        if (sqlite3_busy_timeout(db, busy_timeout_ms) != SQLITE_OK) {
            return degrade(StrategyIoAvailability::QueryFailed);
        }

        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, "PRAGMA user_version", -1, &stmt, nullptr) != SQLITE_OK) {
            const int code = sqlite3_extended_errcode(db);
            sqlite3_finalize(stmt);
            return degrade(read_failure_availability(code));
        }
        int version = -1;
        const int version_step = sqlite3_step(stmt);
        const int version_code =
            version_step != SQLITE_ROW ? sqlite3_extended_errcode(db) : SQLITE_OK;
        if (version_step == SQLITE_ROW) {
            version = sqlite3_column_int(stmt, 0);
        }
        sqlite3_finalize(stmt);
        if (version_step != SQLITE_ROW) {
            return degrade(read_failure_availability(version_code));
        }
        if (version != kStrategySchemaVersion) {
            return degrade(StrategyIoAvailability::SchemaMismatch);
        }
        // 调用方负责校验 limit ∈ [1,1000]；这里对非正值按空页处理，避免无效查询。
        if (limit <= 0) {
            return result;
        }

        std::string sql = std::format(
            "SELECT id,strategy_id,direction,ts,content FROM {} WHERE strategy_id=?", kTableName);
        if (before_id.has_value()) {
            sql += " AND id<?";
        }
        sql += " ORDER BY id DESC LIMIT ?";

        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            const int code = sqlite3_extended_errcode(db);
            sqlite3_finalize(stmt);
            return degrade(read_failure_availability(code));
        }
        int bind_index = 1;
        if (sqlite3_bind_text(stmt, bind_index++, strategy_id.data(),
                              static_cast<int>(strategy_id.size()),
                              SQLITE_TRANSIENT) != SQLITE_OK) {
            const int code = sqlite3_extended_errcode(db);
            sqlite3_finalize(stmt);
            return degrade(read_failure_availability(code));
        }
        if (before_id.has_value()) {
            if (sqlite3_bind_int64(stmt, bind_index++, *before_id) != SQLITE_OK) {
                const int code = sqlite3_extended_errcode(db);
                sqlite3_finalize(stmt);
                return degrade(read_failure_availability(code));
            }
        }
        const int max_int = (std::numeric_limits<int>::max)();
        const int fetch_limit = limit >= max_int ? max_int : limit + 1;
        if (sqlite3_bind_int(stmt, bind_index, fetch_limit) != SQLITE_OK) {
            const int code = sqlite3_extended_errcode(db);
            sqlite3_finalize(stmt);
            return degrade(read_failure_availability(code));
        }

        int step_rc = SQLITE_ROW;
        while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            StrategyIoRecord record;
            record.id = sqlite3_column_int64(stmt, 0);
            record.strategy_id = column_text_bytes(stmt, 1);
            record.direction = column_text_bytes(stmt, 2);
            record.ts = sqlite3_column_int64(stmt, 3);
            record.content = column_text_bytes(stmt, 4);
            result.items.push_back(std::move(record));
        }
        if (step_rc != SQLITE_DONE) {
            const int code = sqlite3_extended_errcode(db);
            sqlite3_finalize(stmt);
            return degrade(read_failure_availability(code));
        }
        sqlite3_finalize(stmt);

        if (result.items.size() > static_cast<std::size_t>(limit)) {
            // 多取的一行证明还有更旧记录：本页最小 id 即下一页 before_id。
            result.items.resize(static_cast<std::size_t>(limit));
            result.next_cursor = result.items.back().id;
        }
        return result;
    } catch (...) {
        // 头文件约定：任何失败都返回降级原因，不向调用方抛异常。
        return degrade(StrategyIoAvailability::QueryFailed);
    }
}

}  // namespace dztrader::platform
