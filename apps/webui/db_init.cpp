#include "db_init.h"
#include "repository.h"  // for hash_password
#include "user_preference_schema.h"

#include <sqlite3.h>
#include <spdlog/spdlog.h>
#include <stdexcept>

#include <dztrader/dbschema/table_schema.h>
#include <dztrader/marketstore/import_staging_schema.h>

namespace dztrader::webui {

namespace {

constexpr const char* SCHEMA_SQL = R"(
CREATE TABLE IF NOT EXISTS users (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    username TEXT UNIQUE NOT NULL,
    display_name TEXT NOT NULL,
    email TEXT,
    password_hash TEXT NOT NULL,
    role TEXT NOT NULL DEFAULT 'user',
    status TEXT NOT NULL DEFAULT 'offline',
    locked_until INTEGER,
    failed_login_count INTEGER DEFAULT 0,
    last_login_at TEXT,
    last_login_ip TEXT,
    created_at TEXT NOT NULL,
    updated_at TEXT NOT NULL,
    default_password_acknowledged INTEGER NOT NULL DEFAULT 0,
    token_version INTEGER NOT NULL DEFAULT 0,
    must_change_password INTEGER NOT NULL DEFAULT 0
);

CREATE TABLE IF NOT EXISTS login_history (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    username TEXT NOT NULL,
    ip TEXT NOT NULL,
    device TEXT,
    success INTEGER NOT NULL,
    created_at TEXT NOT NULL,
    user_agent TEXT,
    reason TEXT
);

CREATE TABLE IF NOT EXISTS security_config (
    key TEXT PRIMARY KEY,
    value TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS ip_blacklist (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    ip TEXT NOT NULL UNIQUE,
    reason TEXT,
    source TEXT NOT NULL DEFAULT 'manual',
    created_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS ip_whitelist (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    ip TEXT NOT NULL UNIQUE,
    reason TEXT,
    created_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS market_sources (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    source_type TEXT NOT NULL,
    source_name TEXT NOT NULL UNIQUE,
    display_name TEXT NOT NULL,
    is_added INTEGER NOT NULL DEFAULT 1,
    created_at TEXT NOT NULL,
    updated_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS td_account_registry (
    account_id TEXT PRIMARY KEY,
    gateway TEXT NOT NULL,
    account_name TEXT NOT NULL DEFAULT ''
);

CREATE TABLE IF NOT EXISTS refresh_tokens (
    token_hash TEXT PRIMARY KEY,
    username TEXT NOT NULL,
    token_version INTEGER NOT NULL,
    expires_at INTEGER NOT NULL,
    created_at INTEGER NOT NULL,
    revoked_at INTEGER,
    replaced_by TEXT
);
CREATE INDEX IF NOT EXISTS idx_refresh_tokens_username ON refresh_tokens(username);
)";

constexpr const char* SEED_CONFIG_SQL = R"(
INSERT OR IGNORE INTO security_config (key, value) VALUES
    ('login_lockout_enabled', 'true'),
    ('access_mode', 'auto'),
    ('max_failed_attempts', '5'),
    ('lockout_duration_sec', '900');
)";

// 策略文件工作区审计 / 备份元数据两表（契约 rest §2.14 / issue #1316）：文件内容永不进
// SQLite，备份内容落在独立备份区；本段建表与索引幂等，旧库升级时 CREATE IF NOT EXISTS 补齐。
constexpr const char* STRATEGY_FILE_SCHEMA_SQL = R"(
CREATE TABLE IF NOT EXISTS strategy_file_audit (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    ts INTEGER NOT NULL,
    actor TEXT NOT NULL,
    strategy_id TEXT NOT NULL,
    path TEXT NOT NULL,
    action TEXT NOT NULL,
    size INTEGER,
    sha256 TEXT,
    result TEXT NOT NULL,
    reason TEXT
);
CREATE INDEX IF NOT EXISTS idx_strategy_file_audit_strategy_ts ON strategy_file_audit(strategy_id, ts);
CREATE INDEX IF NOT EXISTS idx_strategy_file_audit_ts ON strategy_file_audit(ts);
CREATE TABLE IF NOT EXISTS strategy_file_backups (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    strategy_id TEXT NOT NULL,
    kind TEXT NOT NULL,
    original_path TEXT NOT NULL,
    backup_path TEXT NOT NULL,
    size INTEGER NOT NULL,
    sha256 TEXT NOT NULL,
    actor TEXT NOT NULL,
    action TEXT NOT NULL,
    reason TEXT,
    created_at INTEGER NOT NULL,
    expires_at INTEGER,
    state TEXT NOT NULL,
    restored_at INTEGER
);
CREATE INDEX IF NOT EXISTS idx_strategy_file_backups_strategy_created ON strategy_file_backups(strategy_id, created_at);
CREATE INDEX IF NOT EXISTS idx_strategy_file_backups_state_expires ON strategy_file_backups(state, expires_at);
)";

}  // anonymous namespace

void run_schema(sqlite3* db) {
    sqlite3_exec(db, "PRAGMA foreign_keys = ON;", nullptr, nullptr, nullptr);
    char* err_msg = nullptr;
    int rc = sqlite3_exec(db, SCHEMA_SQL, nullptr, nullptr, &err_msg);
    if (rc != SQLITE_OK) {
        const std::string err = err_msg ? err_msg : "unknown";
        sqlite3_free(err_msg);
        throw std::runtime_error("failed to create schema: " + err);
    }
    rc = sqlite3_exec(db, SEED_CONFIG_SQL, nullptr, nullptr, &err_msg);
    if (rc != SQLITE_OK) {
        const std::string err = err_msg ? err_msg : "unknown";
        sqlite3_free(err_msg);
        throw std::runtime_error("failed to seed config: " + err);
    }

    // 第三方合约导入的暂存两表（契约 rest §2.12；ADR 0082 决策 2）：批次头 + 暂存行。
    // DDL 从**存储层声明**机械生成，尤其暂存行的列由合约表声明派生——本文件不写第二份
    // 列清单（防「将来合约表加列而暂存表漂移」）。建完立刻跑启动断言：物理库列集合与
    // 派生声明不一致时明确失败，不静默继续（`assert_import_staging_schema` 抛
    // runtime_error，启动失败而不是让导入写到缺列的暂存表上）。
    {
        const dztrader::dbschema::TableSchema import_tables[] = {
            marketstore::instrument_import_batch_schema(),
            marketstore::instrument_import_staging_schema(),
        };
        const std::string import_ddl = dztrader::dbschema::build_schema_ddl(import_tables);
        rc = sqlite3_exec(db, import_ddl.c_str(), nullptr, nullptr, &err_msg);
        if (rc != SQLITE_OK) {
            const std::string err = err_msg ? err_msg : "unknown";
            sqlite3_free(err_msg);
            throw std::runtime_error("failed to create instrument import tables: " + err);
        }
        // `CREATE TABLE IF NOT EXISTS` 不会给已存在的旧库加列：批次头的新列（#857 的
        // skipped_json / #838 的 created_by）由存储层按声明机械迁移，迁移规则只有一份。
        const std::string migration = marketstore::migrate_import_batch_schema(db);
        if (!migration.empty()) {
            throw std::runtime_error(migration);
        }
        marketstore::assert_import_staging_schema(db);
    }

    // 按用户偏好表（契约 rest §2.13；ADR 0084）：新表，`CREATE TABLE IF NOT EXISTS` 足够。
    // DDL 从表声明机械生成（唯一声明处 `user_preference_schema.cpp`），本文件不写第二份
    // 列清单；建表失败让启动明确失败（偏好写端点不能落到缺表的库上）。
    {
        const dztrader::dbschema::TableSchema preference_tables[] = {
            user_preference_table_schema(),
        };
        const std::string preference_ddl = dztrader::dbschema::build_schema_ddl(preference_tables);
        rc = sqlite3_exec(db, preference_ddl.c_str(), nullptr, nullptr, &err_msg);
        if (rc != SQLITE_OK) {
            const std::string err = err_msg ? err_msg : "unknown";
            sqlite3_free(err_msg);
            throw std::runtime_error("failed to create user preferences table: " + err);
        }
    }

    // Migration: add user_agent and reason columns to login_history for existing databases
    // where CREATE TABLE IF NOT EXISTS would not have added the new columns.
    {
        sqlite3_stmt* stmt = nullptr;
        dz_prepare_v2(db, "PRAGMA table_info(login_history)", -1, &stmt, nullptr);
        bool has_user_agent = false;
        bool has_reason = false;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char* name = sqlite3_column_text(stmt, 1);
            if (name) {
                const std::string col_name(reinterpret_cast<const char*>(name));
                if (col_name == "user_agent") {
                    has_user_agent = true;
                }
                if (col_name == "reason") {
                    has_reason = true;
                }
            }
        }
        sqlite3_finalize(stmt);
        if (!has_user_agent) {
            rc = sqlite3_exec(db, "ALTER TABLE login_history ADD COLUMN user_agent TEXT;", nullptr,
                              nullptr, &err_msg);
            if (rc != SQLITE_OK) {
                const std::string err = err_msg ? err_msg : "unknown";
                sqlite3_free(err_msg);
                throw std::runtime_error("failed to add user_agent column: " + err);
            }
        }
        if (!has_reason) {
            rc = sqlite3_exec(db, "ALTER TABLE login_history ADD COLUMN reason TEXT;", nullptr,
                              nullptr, &err_msg);
            if (rc != SQLITE_OK) {
                const std::string err = err_msg ? err_msg : "unknown";
                sqlite3_free(err_msg);
                throw std::runtime_error("failed to add reason column: " + err);
            }
        }
    }

    // Migration: add default_password_acknowledged column to users for existing databases
    {
        sqlite3_stmt* stmt = nullptr;
        dz_prepare_v2(db, "PRAGMA table_info(users)", -1, &stmt, nullptr);
        bool has_default_password_ack = false;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char* name = sqlite3_column_text(stmt, 1);
            if (name) {
                const std::string col_name(reinterpret_cast<const char*>(name));
                if (col_name == "default_password_acknowledged") {
                    has_default_password_ack = true;
                    break;
                }
            }
        }
        sqlite3_finalize(stmt);
        if (!has_default_password_ack) {
            rc = sqlite3_exec(db,
                              "ALTER TABLE users ADD COLUMN default_password_acknowledged INTEGER "
                              "NOT NULL DEFAULT 0;",
                              nullptr, nullptr, &err_msg);
            if (rc != SQLITE_OK) {
                const std::string err = err_msg ? err_msg : "unknown";
                sqlite3_free(err_msg);
                throw std::runtime_error("failed to add default_password_acknowledged column: " +
                                         err);
            }
        }
    }

    // Migration: add token_version / must_change_password columns to users (#202 会话吊销)。
    // 两列默认 0，使升级对存量会话**无影响**：旧 token 没有 ver claim，jwt_verify 按 0 解释
    // （jwt.cpp），与迁移后 DB 的默认值相等，因此存量会话在升级瞬间仍然有效；它们会在该用户
    // 下次改密/重置/被禁用时随 token_version 自增而失效。
    // must_change_password 默认 0：不改存量用户行为，仅管理员重置时置位。
    {
        sqlite3_stmt* stmt = nullptr;
        dz_prepare_v2(db, "PRAGMA table_info(users)", -1, &stmt, nullptr);
        bool has_token_version = false;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char* name = sqlite3_column_text(stmt, 1);
            if (name && std::string(reinterpret_cast<const char*>(name)) == "token_version") {
                has_token_version = true;
                break;
            }
        }
        sqlite3_finalize(stmt);
        if (!has_token_version) {
            rc = sqlite3_exec(db,
                              "ALTER TABLE users ADD COLUMN token_version INTEGER NOT NULL "
                              "DEFAULT 0;",
                              nullptr, nullptr, &err_msg);
            if (rc != SQLITE_OK) {
                const std::string err = err_msg ? err_msg : "unknown";
                sqlite3_free(err_msg);
                throw std::runtime_error("failed to add token_version column: " + err);
            }
            spdlog::info("legacy column added | table=users column=token_version");
        }
    }
    {
        sqlite3_stmt* stmt = nullptr;
        dz_prepare_v2(db, "PRAGMA table_info(users)", -1, &stmt, nullptr);
        bool has_must_change = false;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char* name = sqlite3_column_text(stmt, 1);
            if (name &&
                std::string(reinterpret_cast<const char*>(name)) == "must_change_password") {
                has_must_change = true;
                break;
            }
        }
        sqlite3_finalize(stmt);
        if (!has_must_change) {
            rc = sqlite3_exec(db,
                              "ALTER TABLE users ADD COLUMN must_change_password INTEGER NOT "
                              "NULL DEFAULT 0;",
                              nullptr, nullptr, &err_msg);
            if (rc != SQLITE_OK) {
                const std::string err = err_msg ? err_msg : "unknown";
                sqlite3_free(err_msg);
                throw std::runtime_error("failed to add must_change_password column: " + err);
            }
            spdlog::info("legacy column added | table=users column=must_change_password");
        }
    }

    // Migration: add account_name column to td_account_registry (ADR 0056 决策 9 /
    // 契约 td-config §5、rest §2.9.9)。旧库已存在的行该列为空串——注册表恢复的条目
    // account_name 为空，前端回落 account_id（已知降级），该网关配置帧到达即 reconcile
    // 出真值。新库由上面的建表 SQL 直接带三列。
    {
        sqlite3_stmt* stmt = nullptr;
        dz_prepare_v2(db, "PRAGMA table_info(td_account_registry)", -1, &stmt, nullptr);
        bool has_account_name = false;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char* name = sqlite3_column_text(stmt, 1);
            if (name && std::string(reinterpret_cast<const char*>(name)) == "account_name") {
                has_account_name = true;
                break;
            }
        }
        sqlite3_finalize(stmt);
        if (!has_account_name) {
            rc = sqlite3_exec(db,
                              "ALTER TABLE td_account_registry ADD COLUMN account_name TEXT NOT "
                              "NULL DEFAULT '';",
                              nullptr, nullptr, &err_msg);
            if (rc != SQLITE_OK) {
                const std::string err = err_msg ? err_msg : "unknown";
                sqlite3_free(err_msg);
                throw std::runtime_error("failed to add account_name column: " + err);
            }
            spdlog::info("legacy column added | table=td_account_registry column=account_name");
        }
    }

    // 经纪商列表 + 当前选中 + 凭证 现在由子进程配置文件存储, 通过 SHM 镜像同步, 不再使用 DB.
    // 现有 DB 行将被遗弃, 用户需通过新 UI 重新输入经纪商信息.
    {
        const char* drop_statements[] = {
            "DROP TABLE IF EXISTS broker_frontends;",
            "DROP TABLE IF EXISTS brokers;",
            "DROP TABLE IF EXISTS market_source_credentials;",
        };
        for (const char* sql : drop_statements) {
            rc = sqlite3_exec(db, sql, nullptr, nullptr, &err_msg);
            if (rc != SQLITE_OK) {
                const std::string err = err_msg ? err_msg : "unknown";
                sqlite3_free(err_msg);
                throw std::runtime_error(std::string("failed to drop legacy table: ") + err);
            }
        }
        spdlog::info("legacy broker/credential tables dropped if present");
    }

    // Migration: drop legacy user_permissions table (#205).
    // 权限模型延后（#205 / ADR 0040），原型权限数据不再使用。
    {
        rc = sqlite3_exec(db, "DROP TABLE IF EXISTS user_permissions;", nullptr, nullptr, &err_msg);
        if (rc != SQLITE_OK) {
            const std::string err = err_msg ? err_msg : "unknown";
            sqlite3_free(err_msg);
            throw std::runtime_error(std::string("failed to drop legacy table: ") + err);
        }
        spdlog::info("legacy permission table dropped if present");
    }

    // 策略文件工作区审计 / 备份元数据表（issue #1316）：幂等建表与索引；失败让启动明确失败，
    // 避免审计/备份功能落到缺表的库上。
    {
        rc = sqlite3_exec(db, STRATEGY_FILE_SCHEMA_SQL, nullptr, nullptr, &err_msg);
        if (rc != SQLITE_OK) {
            const std::string err = err_msg ? err_msg : "unknown";
            sqlite3_free(err_msg);
            throw std::runtime_error("failed to create strategy file tables: " + err);
        }
    }

    // Migration: drop legacy market_source_schedules table and market_sources.auto_login column.
    // schedules 和 auto_login 现在由 dzmd_ctp.json 存储, 通过 SHM 镜像同步, 不再使用 DB.
    // SQLite 3.35+ 支持 ALTER TABLE DROP COLUMN; 旧版本降级为重建表.
    {
        // 1. 删除 market_source_schedules 表 (若存在)
        rc = sqlite3_exec(db, "DROP TABLE IF EXISTS market_source_schedules;", nullptr, nullptr,
                          &err_msg);
        if (rc != SQLITE_OK) {
            const std::string err = err_msg ? err_msg : "unknown";
            sqlite3_free(err_msg);
            throw std::runtime_error("failed to drop market_source_schedules: " + err);
        }

        // 2. 删除 market_sources.auto_login 列 (若存在)
        sqlite3_stmt* stmt = nullptr;
        dz_prepare_v2(db, "PRAGMA table_info(market_sources)", -1, &stmt, nullptr);
        bool has_auto_login_col = false;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char* name = sqlite3_column_text(stmt, 1);
            if (name) {
                const std::string col_name(reinterpret_cast<const char*>(name));
                if (col_name == "auto_login") {
                    has_auto_login_col = true;
                    break;
                }
            }
        }
        sqlite3_finalize(stmt);
        if (has_auto_login_col) {
            rc = sqlite3_exec(db, "ALTER TABLE market_sources DROP COLUMN auto_login;", nullptr,
                              nullptr, &err_msg);
            if (rc != SQLITE_OK) {
                std::string err = err_msg ? err_msg : "unknown";
                sqlite3_free(err_msg);
                spdlog::warn("failed to drop auto_login column, ignoring | error=\"{}\"", err);
            } else {
                spdlog::info("legacy column dropped | table=market_sources column=auto_login");
            }
        }
    }

    // 交易小节/集合竞价三表**不在这里建**：它们归 market.db，由 master 启动期统一建库并
    // 播种（ADR 0073 决策 4；门面 `dzmarketstore::ensure_market_db`）。dzweb 曾有两条
    // 入口跑这段建表+播种（`init_database()` 与 Repository 构造），迁移后必须清除——
    // 否则 dzweb 会把三张表建回 platform.db，与 market.db 形成两份数据分叉（#642 AC）。
}

void init_database(const std::filesystem::path& db_path, sqlite3*& out_db) {
    const int rc = sqlite3_open(db_path.string().c_str(), &out_db);
    if (rc != SQLITE_OK) {
        const std::string err = sqlite3_errmsg(out_db);
        sqlite3_close(out_db);
        out_db = nullptr;
        throw std::runtime_error("failed to open database: " + err);
    }
    run_schema(out_db);
    spdlog::info("database initialized | path={}", db_path.string());
}

void seed_admin_user(sqlite3* db, const std::string& username, const std::string& password) {
    // 检查是否已存在 admin 角色用户（而非仅查 users 表总行数）。
    // 这样即使有人绕过应用层删了 admin 但保留普通用户，重启也能恢复 admin。
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db, "SELECT COUNT(*) FROM users WHERE role = 'admin'", -1, &stmt, nullptr);
    sqlite3_step(stmt);
    const int admin_count = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    if (admin_count > 0) {
        return;
    }

    // 如果 admin 用户名已被普通用户占用（罕见但需防御），改为不创建并告警
    dz_prepare_v2(db, "SELECT COUNT(*) FROM users WHERE username = ?", -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, username.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    const int name_taken = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    if (name_taken > 0) {
        spdlog::warn("cannot seed admin | username={} existing_role=non-admin", username);
        return;
    }

    const std::string password_hash = hash_password(password);
    const std::string now = now_iso();

    const char* sql =
        "INSERT INTO users (username, display_name, password_hash, role, status, "
        "created_at, updated_at) VALUES (?, ?, ?, 'admin', 'offline', ?, ?)";
    dz_prepare_v2(db, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, username.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, username.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, password_hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, now.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, now.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    spdlog::info("admin user seeded | username={}", username);
}

}  // namespace dztrader::webui
