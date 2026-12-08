/**
 * @file market_db.cpp
 * @brief 行情库（market.db）建库/重建门面实现
 *
 * 直连 sqlite3 C API（与 `trading_sessions.cpp` 同一条依赖纪律）。**刻意不与
 * `dztdstore::ensure_trade_db` 共用实现**（ADR 0073 决策 1）：两个库的表集、版本常量与
 * 重建策略都不同，共用会让「重建哪个库」变成运行期判断；本文件与 `libs/tdstore/src/
 * trade_db.cpp` 的形态相同但各自独立演进。
 *
 * ## 播种门禁（#697）
 *
 * 版本一致时先经**只读**连接查 `sqlite_master` 探测四张表：齐全 → 零写入直接返回
 * （不开写连接、不开事务、不写 `user_version`）；有缺失才只建缺失的表、只往新建的表
 * 播种（`ensure_existing`）。旧形态每次启动都重写 `user_version`（实测让 WAL 增长
 * 4152 字节）并重播种子——那会让用户手删的小节行复活，且 `BEGIN IMMEDIATE` 持写锁
 * 期间阻塞 market.db 的其它写入者。
 */
#include <dztrader/marketstore/market_db.h>

#include <dztrader/marketstore/instrument_schema.h>
#include <dztrader/marketstore/trading_session_schema.h>
#include <dztrader/marketstore/trading_sessions.h>

#include <dztrader/dbschema/table_schema.h>

#include <sqlite3.h>

#include <ctime>
#include <filesystem>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace dztrader::marketstore {

namespace {

/// 建库门面自有语句（WAL / user_version / 自愈）的等待超时：多写入者下排队用
/// （ADR 0073 决策 2 的「master 建库」档）。
///
/// 注意小节建表与播种**各自**设自己的 5 s（`create_trading_session_schema` /
/// `seed_trading_sessions` 的契约，见 trading_sessions.h）——它们可能被别处单独调用，
/// 不能依赖调用方的连接状态。
constexpr int kBuildBusyTimeoutMs = 15000;

/// 探测既有库的等待超时：健康库可能只是暂时被写者持锁，等一会儿再判定
constexpr int kProbeBusyTimeoutMs = 5000;

/// 本机时间戳（备份文件名用；master 启动期单线程，无并发要求）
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
    return std::format("market db {} | path={} error=\"{}\"", action, path.string(), error);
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

/// 执行一条无结果 SQL（失败抛异常，消息带 sqlite 原文）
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
    // WAL 是库级持久属性（写进库头），建库方设一次，其余连接继承（ADR 0073 决策 2）。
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

/// 打开一个可写连接（失败抛异常；成功由调用方 close）
sqlite3* open_write(const std::filesystem::path& path, int flags) {
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(path.string().c_str(), &db, flags, nullptr) != SQLITE_OK) {
        const std::string message = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
        if (db != nullptr) {
            sqlite3_close(db);
        }
        throw std::runtime_error(error_text(path, "open failed", message));
    }
    return db;
}

/// 建库门面要判定的四张表（`instruments` + 三张交易小节表）的存在性。
///
/// 版本一致时据此决定「四张齐全 → 零写入直接返回」还是「只建缺失的表」：探测走**只读**
/// 连接查 `sqlite_master`，齐全路径因此不打开写连接、不开事务、不写 `PRAGMA user_version`
/// （#697；旧形态每次启动都写版本，实测让 WAL 增长 4152 字节）。
struct TablePresence {
    bool instruments = false;
    bool trading_sessions = false;
    bool trading_session_segments = false;
    bool auction_windows = false;

    [[nodiscard]] bool complete() const noexcept {
        return instruments && trading_sessions && trading_session_segments && auction_windows;
    }

    /// @brief 按表名标记存在性；非门禁表返回 false（忽略）
    bool mark(std::string_view name) noexcept {
        if (name == kInstrumentsTable) {
            instruments = true;
            return true;
        }
        if (name == kTradingSessionsTable) {
            trading_sessions = true;
            return true;
        }
        if (name == kTradingSessionSegmentsTable) {
            trading_session_segments = true;
            return true;
        }
        if (name == kAuctionWindowsTable) {
            auction_windows = true;
            return true;
        }
        return false;
    }
};

/// 建 `instruments` 表与 4 个索引（DDL 由声明机械生成，与 SDK 投影 / td 写端同源）
void create_instruments_table(sqlite3* db, const std::filesystem::path& path) {
    const std::string ddl = dbschema::build_table_ddl(instruments_schema());
    exec(db, ddl.c_str(), "instruments schema build failed", path);
}

/// 建单张小节表（DDL 由 `trading_session_schemas()` 的声明机械生成；#697 逐表建）
void create_trading_session_table(sqlite3* db,
                                  const dbschema::TableSchema& table,
                                  const std::filesystem::path& path) {
    const std::string ddl = dbschema::build_table_ddl(table);
    exec(db, ddl.c_str(), "trading session schema build failed", path);
}

/// 该小节表是否缺失；缺失时登记为本次播种目标（表名口径与 `trading_session_schemas()` 同源）
bool mark_missing_session_table(const dbschema::TableSchema& table,
                                const TablePresence& tables,
                                TradingSessionSeedTargets& targets,
                                const std::filesystem::path& path) {
    if (table.name == kTradingSessionsTable) {
        targets.trading_sessions = !tables.trading_sessions;
        return targets.trading_sessions;
    }
    if (table.name == kTradingSessionSegmentsTable) {
        targets.trading_session_segments = !tables.trading_session_segments;
        return targets.trading_session_segments;
    }
    if (table.name == kAuctionWindowsTable) {
        targets.auction_windows = !tables.auction_windows;
        return targets.auction_windows;
    }
    // 声明里出现门面不认识的小节表：建库门面会漏建它，必须按声明漂移报错而不是静默跳过
    throw std::runtime_error(
        error_text(path, "unknown trading session table", std::string(table.name)));
}

/// 建表 + 播种 + 写版本（新文件路径）。调用方负责打开与 WAL/超时。
void build_contents(sqlite3* db, const std::filesystem::path& path) {
    try {
        // 合约字典表：DDL 由声明机械生成（与 SDK 投影、td 写端共用同一份列清单；
        // 声明见 instrument_schema.h）。先于小节表——它是行情域的核心元数据。
        create_instruments_table(db, path);
        // 本连接的写等待超时已由 apply_write_pragmas 设成 15 s（ADR 0073 决策 2 的建库档）
        for (const dbschema::TableSchema& table : trading_session_schemas()) {
            create_trading_session_table(db, table, path);
        }
        seed_trading_sessions(db);
    } catch (const std::exception& e) {
        throw std::runtime_error(error_text(path, "schema build failed", e.what()));
    }
    exec(db, std::format("PRAGMA user_version={}", kMarketSchemaVersion).c_str(),
         "schema version write failed", path);
}

void create_new(const std::filesystem::path& path) {
    ensure_parent_dir(path);
    sqlite3* db = open_write(path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    try {
        apply_write_pragmas(db, path);
        build_contents(db, path);
    } catch (...) {
        sqlite3_close(db);
        throw;
    }
    sqlite3_close(db);
}

/// 版本一致的既有库：**只建缺失的表，并只往本次新建的表播种**（#697）。
///
/// 已存在的表一律零写入——不重播种子、不改 `user_version`、不碰内容；只有确有缺失表时
/// 才开写连接与播种事务（`BEGIN IMMEDIATE` 持写锁会阻塞第二个写者，market.db 是多写入者
/// 文件）。`instruments` 保持自愈建表：它是 td 写的数据表，不是种子表。
void ensure_existing(const std::filesystem::path& path, const TablePresence& tables) {
    sqlite3* db = open_write(path, SQLITE_OPEN_READWRITE);
    try {
        apply_write_pragmas(db, path);
        try {
            if (!tables.instruments) {
                create_instruments_table(db, path);
            }
            TradingSessionSeedTargets targets;
            for (const dbschema::TableSchema& table : trading_session_schemas()) {
                if (!mark_missing_session_table(table, tables, targets, path)) {
                    continue;
                }
                create_trading_session_table(db, table, path);
            }
            seed_new_trading_sessions(db, targets);
        } catch (const std::exception& e) {
            throw std::runtime_error(error_text(path, "schema build failed", e.what()));
        }
    } catch (...) {
        sqlite3_close(db);
        throw;
    }
    sqlite3_close(db);
}

/// 探测失败按主 result code 分类：只有明确损坏才判重建，其余一律按可重试抛出。
/// busy/locked = 并发读写锁竞争；cantopen/ioerr/权限等 = 打开或读取失败。
/// 两类都不得改名（健康库可能只是暂时不可用）。
[[noreturn]] void throw_retryable_probe_error(const std::filesystem::path& path,
                                              int sqlite_result_code,
                                              std::string_view error) {
    const bool lock_contention =
        sqlite_result_code == SQLITE_BUSY || sqlite_result_code == SQLITE_LOCKED;
    throw std::runtime_error(
        std::format("market db probe {} retryable | path={} code={} error=\"{}\"",
                    lock_contention ? "busy or locked" : "open failed", path.string(),
                    sqlite_result_code, error));
}

/// 只读探测四张门禁表是否存在（`sqlite_master`；表名取自各声明/常量的唯一真相源）。
/// 返回 false = 明确损坏（按损坏库改名重建）；其余失败可重试抛出（与版本探测同一分类）。
bool probe_table_presence(sqlite3* db, const std::filesystem::path& path, TablePresence& tables) {
    const std::string sql = std::format(
        "SELECT name FROM sqlite_master WHERE type='table' AND name IN "
        "('{}','{}','{}','{}')",
        kInstrumentsTable, kTradingSessionsTable, kTradingSessionSegmentsTable,
        kAuctionWindowsTable);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        const int code = sqlite3_extended_errcode(db) & 0xff;
        const std::string message = sqlite3_errmsg(db);
        if (code == SQLITE_CORRUPT || code == SQLITE_NOTADB) {
            return false;
        }
        throw_retryable_probe_error(path, code, message);
    }
    for (;;) {
        const int step_rc = sqlite3_step(stmt);
        if (step_rc == SQLITE_ROW) {
            const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            if (name != nullptr) {
                (void)tables.mark(name);
            }
            continue;
        }
        if (step_rc == SQLITE_DONE) {
            sqlite3_finalize(stmt);
            return true;
        }
        const int code = sqlite3_extended_errcode(db) & 0xff;
        const std::string message = sqlite3_errmsg(db);
        sqlite3_finalize(stmt);
        if (code == SQLITE_CORRUPT || code == SQLITE_NOTADB) {
            return false;
        }
        throw_retryable_probe_error(path, code, message);
    }
}

/// 探测既有库版本与四张表是否存在。返回 false = 明确损坏（SQLITE_CORRUPT / SQLITE_NOTADB，
/// 按损坏库改名重建）；返回 true 时写 version 与 tables。
/// 其余失败（busy/locked/cantopen/ioerr 等）不判定损坏：抛 std::runtime_error
/// （可重试，含 code），不得把健康库改名。
bool probe_existing(const std::filesystem::path& path, int& version, TablePresence& tables) {
    sqlite3* db = nullptr;
    const int open_rc = sqlite3_open_v2(path.string().c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
    if (open_rc != SQLITE_OK) {
        const std::string message = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
        const int code = db != nullptr ? sqlite3_extended_errcode(db) : open_rc;
        if (db != nullptr) {
            sqlite3_close(db);
        }
        // 打开失败也可能是「文件不是库」（NOTADB/CORRUPT 由首次读页暴露），此处按可重试处理
        throw_retryable_probe_error(path, code & 0xff, message);
    }

    struct Guard {
        sqlite3* db;
        ~Guard() { sqlite3_close(db); }
    } guard{db};

    if (sqlite3_busy_timeout(db, kProbeBusyTimeoutMs) != SQLITE_OK) {
        throw std::runtime_error(error_text(path, "probe busy timeout setup failed", ""));
    }
    // 只碰 schema 页的最轻查询：能成功说明库结构可读（不是损坏/截断/非 SQLite）
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "PRAGMA user_version", -1, &stmt, nullptr) != SQLITE_OK) {
        const int code = sqlite3_extended_errcode(db) & 0xff;
        const std::string message = sqlite3_errmsg(db);
        if (code == SQLITE_CORRUPT || code == SQLITE_NOTADB) {
            return false;
        }
        throw_retryable_probe_error(path, code, message);
    }
    version = 0;
    {
        const int step_rc = sqlite3_step(stmt);
        if (step_rc == SQLITE_ROW) {
            version = sqlite3_column_int(stmt, 0);
        } else if (step_rc != SQLITE_DONE) {
            // 读库头失败也可能是损坏/非库：与下面 sqlite_master 探测同一套分类，
            // 不得静默把 version 当 0 蒙混过去（否则旧库会被误判成「无版本」）。
            const int code = sqlite3_extended_errcode(db) & 0xff;
            const std::string message = sqlite3_errmsg(db);
            sqlite3_finalize(stmt);
            if (code == SQLITE_CORRUPT || code == SQLITE_NOTADB) {
                return false;
            }
            throw_retryable_probe_error(path, code, message);
        }
    }
    sqlite3_finalize(stmt);

    // 只读探测四张门禁表是否存在（与读库头同一条只读连接；也已证明 schema 页可读）
    return probe_table_presence(db, path, tables);
}

}  // namespace

std::string quarantine_market_db(const std::filesystem::path& path) {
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

MarketDbInitReport ensure_market_db(const std::filesystem::path& path) {
    MarketDbInitReport report;
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) {
        throw std::runtime_error(error_text(path, "exists check failed", ec.message()));
    }

    if (!exists) {
        create_new(path);
        report.status = MarketDbInitReport::Status::Created;
        return report;
    }

    // 目录/设备/管道等非普通文件不是可恢复的行情库：可重试错误，不改名、不建库
    // （避免把目录改名后再建文件这种破坏行为）。
    const bool regular = std::filesystem::is_regular_file(path, ec);
    if (ec) {
        throw std::runtime_error(error_text(path, "file type check failed", ec.message()));
    }
    if (!regular) {
        throw std::runtime_error(
            std::format("market db path is not a regular file | path={}", path.string()));
    }

    int version = 0;
    TablePresence tables;
    const bool readable = probe_existing(path, version, tables);
    if (readable && version == kMarketSchemaVersion) {
        report.status = MarketDbInitReport::Status::Existing;
        report.previous_version = version;
        // 四张表齐全 → 零写入直接返回：不开写连接、不开事务、不写 user_version（#697）。
        // 有缺失才进自愈路径（只建缺失的表；播种门禁见 ensure_existing）。
        if (!tables.complete()) {
            ensure_existing(path, tables);
        }
        return report;
    }

    // 旧版本 / 损坏 / 非 SQLite：改名保留 + 新建（开发期无兼容义务，ADR 0073 决策 4）
    report.status = MarketDbInitReport::Status::Rebuilt;
    report.previous_version = readable ? version : -1;
    report.rebuild_reason = readable ? "schema_version_mismatch" : "corrupt_or_unreadable";
    report.backup_path = quarantine_market_db(path);
    create_new(path);
    return report;
}

}  // namespace dztrader::marketstore
