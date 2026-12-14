/**
 * @file staging_store.cpp
 * @brief `platform.db` 导入批次头 / 暂存行的读写实现（#819 取数写端；#820 commit /
 *        discard / gc 复用）
 */
#include "staging_store.h"

#include <format>

#include <dztrader/dbschema/table_schema.h>
#include <dztrader/marketstore/import_batch_state.h>

namespace dztrader::dp::gm {
namespace {

using marketstore::InstrumentRecord;
using marketstore::kImportBatchIdColumn;
using marketstore::kImportBatchTable;
using marketstore::kImportStagingTable;

/// 打开用的写者档：与既有写路径同档（ADR 0073 决策 2；#818 交接 §2 的 15000 ms）
inline constexpr int kStagingBusyTimeoutMs = 15000;

[[noreturn]] void throw_sql_error(std::string_view operation, std::string_view sql, sqlite3* db) {
    throw std::runtime_error(
        std::format("staging sql {} failed | sql=\"{}\" error=\"{}\"", operation, sql,
                    db != nullptr ? sqlite3_errmsg(db) : "no database handle"));
}

void exec_sql(sqlite3* db, std::string_view sql) {
    char* error = nullptr;
    const int rc = sqlite3_exec(db, std::string(sql).c_str(), nullptr, nullptr, &error);
    if (rc != SQLITE_OK) {
        std::string detail = error != nullptr ? error : sqlite3_errmsg(db);
        sqlite3_free(error);
        throw std::runtime_error(
            std::format("staging sql exec failed | sql=\"{}\" error=\"{}\"", sql, detail));
    }
}

/// 预编译语句（RAII；绑定 / 单步执行）
class Statement {
public:
    Statement(sqlite3* db, const std::string& sql)
        : db_(db),
          sql_(sql) {
        const int rc = sqlite3_prepare_v2(db, sql_.c_str(), -1, &stmt_, nullptr);
        if (rc != SQLITE_OK) {
            throw_sql_error("prepare", sql_, db);
        }
    }
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    ~Statement() {
        if (stmt_ != nullptr) {
            sqlite3_finalize(stmt_);
        }
    }

    [[nodiscard]] sqlite3_stmt* handle() const noexcept { return stmt_; }

    /// 执行到 `SQLITE_DONE`（INSERT / UPDATE / DELETE / DDL）
    void execute_done() {
        const int rc = sqlite3_step(stmt_);
        if (rc != SQLITE_DONE) {
            throw_sql_error("step", sql_, db_);
        }
        sqlite3_reset(stmt_);
    }

    /// 执行一步；有行返回 true（`SQLITE_ROW`），无行返回 false（`SQLITE_DONE`）
    bool execute_row() {
        const int rc = sqlite3_step(stmt_);
        if (rc == SQLITE_ROW) {
            return true;
        }
        if (rc == SQLITE_DONE) {
            sqlite3_reset(stmt_);
            return false;
        }
        throw_sql_error("step", sql_, db_);
    }

    /// 绑定参数：空字符串 → NULL（暂存表的 NULL 语义见 import_staging_schema.h）
    void bind_text_or_null(int index, std::string_view value) {
        const int rc = value.empty()
                           ? sqlite3_bind_null(stmt_, index)
                           : sqlite3_bind_text(stmt_, index, value.data(),
                                               static_cast<int>(value.size()), SQLITE_TRANSIENT);
        if (rc != SQLITE_OK) {
            throw_sql_error("bind", sql_, db_);
        }
    }

    /// 绑定参数：<= 0 的数值 → NULL（A 类字段缺失由应用层拒行，不在暂存表里造占位值）
    void bind_double_or_null(int index, double value) {
        const int rc =
            value > 0 ? sqlite3_bind_double(stmt_, index, value) : sqlite3_bind_null(stmt_, index);
        if (rc != SQLITE_OK) {
            throw_sql_error("bind", sql_, db_);
        }
    }

    /// 绑定参数：0 / 负数日期 → NULL；否则 `YYYY-MM-DD` 文本
    void bind_date_or_null(int index, std::int32_t days) {
        if (days <= 0) {
            const int rc = sqlite3_bind_null(stmt_, index);
            if (rc != SQLITE_OK) {
                throw_sql_error("bind", sql_, db_);
            }
            return;
        }
        const std::string text = marketstore::instrument_format_date_text(days);
        const int rc = sqlite3_bind_text(stmt_, index, text.c_str(), static_cast<int>(text.size()),
                                         SQLITE_TRANSIENT);
        if (rc != SQLITE_OK) {
            throw_sql_error("bind", sql_, db_);
        }
    }

    [[nodiscard]] std::string column_text(int index) const {
        const unsigned char* text = sqlite3_column_text(stmt_, index);
        if (text == nullptr) {
            return {};
        }
        return std::string(reinterpret_cast<const char*>(text));
    }

    [[nodiscard]] std::int64_t column_int64(int index) const {
        return sqlite3_column_int64(stmt_, index);
    }

private:
    sqlite3* db_ = nullptr;
    std::string sql_;
    sqlite3_stmt* stmt_ = nullptr;
};

/// 暂存行 upsert 语句的命名参数下标（一次解析，批量写时复用）
struct StagingParamIndex {
    int batch_id = 0;
    int instrument_id = 0;
    int exchange_id = 0;
    int instrument_name = 0;
    int product_class = 0;
    int product_id = 0;
    int contract_size = 0;
    int step_size = 0;
    int price_tick = 0;
    int list_date = 0;
    int last_trade_date = 0;
    int option_type = 0;
    int option_strike = 0;
    int underlying_id = 0;
    int updated_at = 0;
    int gateway = 0;
};

[[nodiscard]] int param_index(sqlite3_stmt* stmt, const std::string& named) {
    const int index = sqlite3_bind_parameter_index(stmt, named.c_str());
    if (index <= 0) {
        throw std::runtime_error(
            std::format("staging parameter missing in statement | parameter=\"{}\"", named));
    }
    return index;
}

[[nodiscard]] StagingParamIndex resolve_param_indexes(sqlite3_stmt* stmt) {
    StagingParamIndex indexes;
    indexes.batch_id = param_index(stmt, ":batch_id");
    indexes.instrument_id = param_index(stmt, ":instrument_id");
    indexes.exchange_id = param_index(stmt, ":exchange_id");
    indexes.instrument_name = param_index(stmt, ":instrument_name");
    indexes.product_class = param_index(stmt, ":product_class");
    indexes.product_id = param_index(stmt, ":product_id");
    indexes.contract_size = param_index(stmt, ":contract_size");
    indexes.step_size = param_index(stmt, ":step_size");
    indexes.price_tick = param_index(stmt, ":price_tick");
    indexes.list_date = param_index(stmt, ":list_date");
    indexes.last_trade_date = param_index(stmt, ":last_trade_date");
    indexes.option_type = param_index(stmt, ":option_type");
    indexes.option_strike = param_index(stmt, ":option_strike");
    indexes.underlying_id = param_index(stmt, ":underlying_id");
    indexes.updated_at = param_index(stmt, ":updated_at");
    indexes.gateway = param_index(stmt, ":gateway");
    return indexes;
}

void bind_staging_row(Statement& statement,
                      const StagingParamIndex& indexes,
                      std::int64_t batch_id,
                      const InstrumentRecord& record) {
    sqlite3_stmt* stmt = statement.handle();
    if (sqlite3_bind_int64(stmt, indexes.batch_id, batch_id) != SQLITE_OK) {
        throw std::runtime_error("staging bind failed | column=\"batch_id\"");
    }
    statement.bind_text_or_null(indexes.instrument_id, record.instrument_id);
    statement.bind_text_or_null(indexes.exchange_id, record.exchange_id);
    statement.bind_text_or_null(indexes.instrument_name, record.instrument_name);
    statement.bind_text_or_null(indexes.product_class, record.product_class);
    statement.bind_text_or_null(indexes.product_id, record.product_id);
    statement.bind_double_or_null(indexes.contract_size, record.contract_size);
    statement.bind_double_or_null(indexes.step_size, record.step_size);
    statement.bind_double_or_null(indexes.price_tick, record.price_tick);
    statement.bind_date_or_null(indexes.list_date, record.list_date);
    statement.bind_date_or_null(indexes.last_trade_date, record.last_trade_date);
    statement.bind_text_or_null(indexes.option_type,
                                marketstore::instrument_option_type_token(record.option_type));
    statement.bind_double_or_null(indexes.option_strike, record.option_strike);
    statement.bind_text_or_null(indexes.underlying_id, record.underlying_id);
    // `updated_at` / `gateway` 留在 NULL：前者由提交路径统一推进，后者是应用层列
    // （`load_import_staging_rows` 明确忽略这两列，见 instrument_import.h 注释）。
    if (sqlite3_bind_null(stmt, indexes.updated_at) != SQLITE_OK ||
        sqlite3_bind_null(stmt, indexes.gateway) != SQLITE_OK) {
        throw std::runtime_error("staging bind failed | column=\"updated_at\"");
    }
}

/// 读批次当前状态（#820 条件写失败时的诊断；批次不存在返回 `std::nullopt`）
[[nodiscard]] std::optional<std::string> read_batch_status(sqlite3* db, std::int64_t batch_id) {
    const std::string sql =
        std::format("SELECT status FROM {} WHERE {} = ?", kImportBatchTable, kImportBatchIdColumn);
    Statement statement(db, sql);
    if (sqlite3_bind_int64(statement.handle(), 1, batch_id) != SQLITE_OK) {
        throw std::runtime_error("staging bind failed | column=\"batch_id\"");
    }
    if (!statement.execute_row()) {
        return std::nullopt;
    }
    return statement.column_text(0);
}

/// 批次头一行：SELECT 列序固定（batch_id, provider, status, mode, request_json, summary_json,
/// failure_json, created_at, updated_at, committed_at, skipped_json, created_by），单条读与列表
/// 查询共用本映射（列名/列序只在 SELECT 语句里写一次，映射只有这一份）。
ImportBatchRow read_batch_row(Statement& statement) {
    ImportBatchRow row;
    row.batch_id = statement.column_int64(0);
    row.provider = statement.column_text(1);
    row.status = statement.column_text(2);
    row.mode = statement.column_text(3);
    row.request_json = statement.column_text(4);
    row.summary_json = statement.column_text(5);
    row.failure_json = statement.column_text(6);
    row.created_at = statement.column_text(7);
    row.updated_at = statement.column_text(8);
    row.committed_at = statement.column_text(9);
    row.skipped_json = statement.column_text(10);
    // NULL（CLI 直接创建 / 遗留批次）→ 空串，与 ImportBatchRow 的语义一致（#838）。
    row.created_by = statement.column_text(11);
    return row;
}

/// 删除该批全部暂存行并返回删除行数（#820 收尾三函数共用；调用方持有事务边界）
[[nodiscard]] std::int64_t delete_staging_rows_for_batch(sqlite3* db, std::int64_t batch_id) {
    const std::string sql =
        std::format("DELETE FROM {} WHERE {} = ?", kImportStagingTable, kImportBatchIdColumn);
    Statement statement(db, sql);
    if (sqlite3_bind_int64(statement.handle(), 1, batch_id) != SQLITE_OK) {
        throw std::runtime_error("staging bind failed | column=\"batch_id\"");
    }
    statement.execute_done();
    return static_cast<std::int64_t>(sqlite3_changes(db));
}

}  // namespace

std::string utc_now_iso8601() { return marketstore::import_utc_now_iso8601(); }

StagingStore::~StagingStore() {
    if (db_ != nullptr) {
        sqlite3_close(db_);
    }
}

StagingStore& StagingStore::operator=(StagingStore&& other) noexcept {
    if (this != &other) {
        if (db_ != nullptr) {
            sqlite3_close(db_);
        }
        db_ = other.db_;
        other.db_ = nullptr;
    }
    return *this;
}

StagingStore StagingStore::open(const std::filesystem::path& platform_db_path) {
    std::error_code error_code;
    const std::filesystem::path parent = platform_db_path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, error_code);
        if (error_code) {
            throw std::runtime_error(
                std::format("staging directory create failed | path=\"{}\" error=\"{}\"",
                            parent.string(), error_code.message()));
        }
    }

    StagingStore store;
    const int rc = sqlite3_open_v2(platform_db_path.string().c_str(), &store.db_,
                                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    if (rc != SQLITE_OK) {
        const std::string detail =
            store.db_ != nullptr ? sqlite3_errmsg(store.db_) : "sqlite3_open_v2 failed";
        if (store.db_ != nullptr) {
            sqlite3_close(store.db_);
            store.db_ = nullptr;
        }
        throw std::runtime_error(std::format("staging db open failed | path=\"{}\" error=\"{}\"",
                                             platform_db_path.string(), detail));
    }
    sqlite3_busy_timeout(store.db_, kStagingBusyTimeoutMs);

    // 表定义来自 libs/marketstore 的声明（唯一真相源），本文件不写第二份 DDL
    const dztrader::dbschema::TableSchema tables[] = {
        marketstore::instrument_import_batch_schema(),
        marketstore::instrument_import_staging_schema()};
    exec_sql(store.db_, dztrader::dbschema::build_schema_ddl(tables));
    // `CREATE TABLE IF NOT EXISTS` 不会给已存在的旧库加列：批次头的新列（#857 的
    // skipped_json / #838 的 created_by）按声明机械迁移（规则只有一份，在存储层）。
    const std::string migration = marketstore::migrate_import_batch_schema(store.db_);
    if (!migration.empty()) {
        throw std::runtime_error(migration);
    }
    marketstore::assert_import_staging_schema(store.db_);
    return store;
}

std::int64_t StagingStore::create_batch(std::string_view provider,
                                        std::string_view mode_token,
                                        const nlohmann::json& request) {
    const std::string timestamp = utc_now_iso8601();
    const std::string request_json = request.dump();
    const std::string sql = std::format(
        "INSERT INTO {} (provider, status, mode, request_json, created_at, updated_at) "
        "VALUES (?, ?, ?, ?, ?, ?)",
        kImportBatchTable);
    Statement statement(db_, sql);
    statement.bind_text_or_null(1, provider);
    statement.bind_text_or_null(2, marketstore::kImportBatchStatusFetching);
    statement.bind_text_or_null(3, mode_token);
    statement.bind_text_or_null(4, request_json);
    statement.bind_text_or_null(5, timestamp);
    statement.bind_text_or_null(6, timestamp);
    statement.execute_done();
    return static_cast<std::int64_t>(sqlite3_last_insert_rowid(db_));
}

std::optional<ImportBatchRow> StagingStore::load_batch(std::int64_t batch_id) const {
    const std::string sql = std::format(
        "SELECT batch_id, provider, status, mode, request_json, summary_json, failure_json, "
        "created_at, updated_at, committed_at, skipped_json, created_by FROM {} WHERE {} = ?",
        kImportBatchTable, kImportBatchIdColumn);
    Statement statement(db_, sql);
    if (sqlite3_bind_int64(statement.handle(), 1, batch_id) != SQLITE_OK) {
        throw std::runtime_error("staging bind failed | column=\"batch_id\"");
    }
    if (!statement.execute_row()) {
        return std::nullopt;
    }
    return read_batch_row(statement);
}

void StagingStore::replace_staging_rows(std::int64_t batch_id,
                                        std::span<const marketstore::InstrumentRecord> rows) {
    exec_sql(db_, "BEGIN IMMEDIATE");
    try {
        const std::string delete_sql =
            std::format("DELETE FROM {} WHERE {} = ?", kImportStagingTable, kImportBatchIdColumn);
        {
            Statement statement(db_, delete_sql);
            if (sqlite3_bind_int64(statement.handle(), 1, batch_id) != SQLITE_OK) {
                throw std::runtime_error("staging bind failed | column=\"batch_id\"");
            }
            statement.execute_done();
        }

        if (!rows.empty()) {
            const std::string upsert_sql = dztrader::dbschema::build_upsert_sql(
                marketstore::instrument_import_staging_schema());
            Statement statement(db_, upsert_sql);
            const StagingParamIndex indexes = resolve_param_indexes(statement.handle());
            for (const InstrumentRecord& record : rows) {
                bind_staging_row(statement, indexes, batch_id, record);
                statement.execute_done();
                sqlite3_clear_bindings(statement.handle());
            }
        }
        exec_sql(db_, "COMMIT");
    } catch (...) {
        // 回滚失败不掩盖原始异常（连接关闭时 SQLite 也会回滚未提交事务）
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

void StagingStore::mark_ready(std::int64_t batch_id, std::string_view skipped_json) {
    const std::string timestamp = utc_now_iso8601();
    const std::string sql = std::format(
        "UPDATE {} SET status = ?, failure_json = NULL, skipped_json = ?, updated_at = ? "
        "WHERE {} = ?",
        kImportBatchTable, kImportBatchIdColumn);
    Statement statement(db_, sql);
    statement.bind_text_or_null(1, marketstore::kImportBatchStatusReady);
    // 空串 → NULL：无跳过不是 `{}`（契约 rest §2.12.3 要求省略该键）。
    statement.bind_text_or_null(2, skipped_json);
    statement.bind_text_or_null(3, timestamp);
    if (sqlite3_bind_int64(statement.handle(), 4, batch_id) != SQLITE_OK) {
        throw std::runtime_error("staging bind failed | column=\"batch_id\"");
    }
    statement.execute_done();
    if (sqlite3_changes(db_) == 0) {
        throw std::runtime_error(std::format("staging batch not found | batch_id={}", batch_id));
    }
}

void StagingStore::mark_failed(std::int64_t batch_id, const nlohmann::json& failure) {
    const std::string timestamp = utc_now_iso8601();
    const std::string failure_json = failure.dump();
    const std::string sql =
        std::format("UPDATE {} SET status = ?, failure_json = ?, updated_at = ? WHERE {} = ?",
                    kImportBatchTable, kImportBatchIdColumn);
    Statement statement(db_, sql);
    statement.bind_text_or_null(1, marketstore::kImportBatchStatusFailed);
    statement.bind_text_or_null(2, failure_json);
    statement.bind_text_or_null(3, timestamp);
    if (sqlite3_bind_int64(statement.handle(), 4, batch_id) != SQLITE_OK) {
        throw std::runtime_error("staging bind failed | column=\"batch_id\"");
    }
    statement.execute_done();
    if (sqlite3_changes(db_) == 0) {
        throw std::runtime_error(std::format("staging batch not found | batch_id={}", batch_id));
    }
}

std::int64_t StagingStore::count_staging_rows(std::int64_t batch_id) const {
    const std::string sql = std::format("SELECT COUNT(*) FROM {} WHERE {} = ?", kImportStagingTable,
                                        kImportBatchIdColumn);
    Statement statement(db_, sql);
    if (sqlite3_bind_int64(statement.handle(), 1, batch_id) != SQLITE_OK) {
        throw std::runtime_error("staging bind failed | column=\"batch_id\"");
    }
    if (!statement.execute_row()) {
        return 0;
    }
    return statement.column_int64(0);
}

// ----------------------------------------------------------------------------
// #820：commit / discard / gc 的读写边界
// ----------------------------------------------------------------------------

std::optional<StagingStore> StagingStore::open_existing(
    const std::filesystem::path& platform_db_path) {
    std::error_code error_code;
    const bool exists = std::filesystem::exists(platform_db_path, error_code);
    if (error_code) {
        throw std::runtime_error(
            std::format("staging db exists check failed | path=\"{}\" error=\"{}\"",
                        platform_db_path.string(), error_code.message()));
    }
    if (!exists) {
        // 绝不创建：commit / discard / gc 面对缺失的库必须报「不可用」，不能凭空建一个空库
        return std::nullopt;
    }

    StagingStore store;
    // 无 SQLITE_OPEN_CREATE：与 open() 的写者档相同，但只开既有文件
    const int rc = sqlite3_open_v2(platform_db_path.string().c_str(), &store.db_,
                                   SQLITE_OPEN_READWRITE, nullptr);
    if (rc != SQLITE_OK) {
        const std::string detail =
            store.db_ != nullptr ? sqlite3_errmsg(store.db_) : "sqlite3_open_v2 failed";
        if (store.db_ != nullptr) {
            sqlite3_close(store.db_);
            store.db_ = nullptr;
        }
        throw std::runtime_error(std::format("staging db open failed | path=\"{}\" error=\"{}\"",
                                             platform_db_path.string(), detail));
    }
    sqlite3_busy_timeout(store.db_, kStagingBusyTimeoutMs);

    // 表名来自 libs/marketstore 的声明（唯一真相源）；表缺失 = 形态不符，明确失败
    const std::string table_sql =
        "SELECT COUNT(*) FROM sqlite_master WHERE type = 'table' AND name = ?";
    for (const std::string_view table : {kImportBatchTable, kImportStagingTable}) {
        Statement statement(store.db_, table_sql);
        statement.bind_text_or_null(1, table);
        if (!statement.execute_row() || statement.column_int64(0) == 0) {
            throw std::runtime_error(
                std::format("staging platform db table missing | path=\"{}\" table=\"{}\"",
                            platform_db_path.string(), table));
        }
    }
    // 旧库缺批次头新列（#857 skipped_json / #838 created_by）时按声明机械迁移：否则
    // commit / gc 的批次读取会落到「no such column」。
    const std::string migration = marketstore::migrate_import_batch_schema(store.db_);
    if (!migration.empty()) {
        throw std::runtime_error(migration);
    }
    marketstore::assert_import_staging_schema(store.db_);
    return store;
}

bool StagingStore::transition_status(std::int64_t batch_id,
                                     std::string_view expected_status,
                                     std::string_view new_status) {
    const std::string sql =
        std::format("UPDATE {} SET status = ?, updated_at = ? WHERE {} = ? AND status = ?",
                    kImportBatchTable, kImportBatchIdColumn);
    Statement statement(db_, sql);
    statement.bind_text_or_null(1, new_status);
    statement.bind_text_or_null(2, utc_now_iso8601());
    if (sqlite3_bind_int64(statement.handle(), 3, batch_id) != SQLITE_OK) {
        throw std::runtime_error("staging bind failed | column=\"batch_id\"");
    }
    statement.bind_text_or_null(4, expected_status);
    statement.execute_done();
    return sqlite3_changes(db_) > 0;
}

bool StagingStore::mark_ready_with_failure(std::int64_t batch_id, const nlohmann::json& failure) {
    const std::string sql = std::format(
        "UPDATE {} SET status = ?, failure_json = ?, updated_at = ? WHERE {} = ? AND status = ?",
        kImportBatchTable, kImportBatchIdColumn);
    Statement statement(db_, sql);
    statement.bind_text_or_null(1, marketstore::kImportBatchStatusReady);
    statement.bind_text_or_null(2, failure.dump());
    statement.bind_text_or_null(3, utc_now_iso8601());
    if (sqlite3_bind_int64(statement.handle(), 4, batch_id) != SQLITE_OK) {
        throw std::runtime_error("staging bind failed | column=\"batch_id\"");
    }
    statement.bind_text_or_null(5, marketstore::kImportBatchStatusCommitting);
    statement.execute_done();
    return sqlite3_changes(db_) > 0;
}

bool StagingStore::mark_ready_clearing_failure(std::int64_t batch_id) {
    const std::string sql = std::format(
        "UPDATE {} SET status = ?, failure_json = NULL, updated_at = ? WHERE {} = ? AND "
        "status = ?",
        kImportBatchTable, kImportBatchIdColumn);
    Statement statement(db_, sql);
    statement.bind_text_or_null(1, marketstore::kImportBatchStatusReady);
    statement.bind_text_or_null(2, utc_now_iso8601());
    if (sqlite3_bind_int64(statement.handle(), 3, batch_id) != SQLITE_OK) {
        throw std::runtime_error("staging bind failed | column=\"batch_id\"");
    }
    statement.bind_text_or_null(4, marketstore::kImportBatchStatusCommitting);
    statement.execute_done();
    return sqlite3_changes(db_) > 0;
}

void StagingStore::write_failure(std::int64_t batch_id, const nlohmann::json& failure) {
    const std::string sql =
        std::format("UPDATE {} SET failure_json = ?, updated_at = ? WHERE {} = ?",
                    kImportBatchTable, kImportBatchIdColumn);
    Statement statement(db_, sql);
    statement.bind_text_or_null(1, failure.dump());
    statement.bind_text_or_null(2, utc_now_iso8601());
    if (sqlite3_bind_int64(statement.handle(), 3, batch_id) != SQLITE_OK) {
        throw std::runtime_error("staging bind failed | column=\"batch_id\"");
    }
    statement.execute_done();
    if (sqlite3_changes(db_) == 0) {
        throw std::runtime_error(std::format("staging batch not found | batch_id={}", batch_id));
    }
}

std::int64_t StagingStore::finalize_commit(std::int64_t batch_id, const nlohmann::json& summary) {
    exec_sql(db_, "BEGIN IMMEDIATE");
    try {
        const std::string timestamp = utc_now_iso8601();
        const std::string summary_json = summary.dump();
        // 状态守卫与写入是同一条 UPDATE：状态已被别人改时 0 行命中，不会写下 committed
        const std::string update_sql = std::format(
            "UPDATE {} SET status = ?, summary_json = ?, failure_json = NULL, committed_at = ?, "
            "updated_at = ? WHERE {} = ? AND status = ?",
            kImportBatchTable, kImportBatchIdColumn);
        {
            Statement statement(db_, update_sql);
            statement.bind_text_or_null(1, marketstore::kImportBatchStatusCommitted);
            statement.bind_text_or_null(2, summary_json);
            statement.bind_text_or_null(3, timestamp);
            statement.bind_text_or_null(4, timestamp);
            if (sqlite3_bind_int64(statement.handle(), 5, batch_id) != SQLITE_OK) {
                throw std::runtime_error("staging bind failed | column=\"batch_id\"");
            }
            statement.bind_text_or_null(6, marketstore::kImportBatchStatusCommitting);
            statement.execute_done();
        }
        if (sqlite3_changes(db_) == 0) {
            const std::optional<std::string> status = read_batch_status(db_, batch_id);
            const std::string current_status =
                status.has_value() ? *status : std::string("missing");
            throw std::runtime_error(
                std::format("staging batch state not committing | batch_id={} status=\"{}\"",
                            batch_id, current_status));
        }
        const std::int64_t deleted_rows = delete_staging_rows_for_batch(db_, batch_id);
        exec_sql(db_, "COMMIT");
        return deleted_rows;
    } catch (...) {
        // 回滚失败不掩盖原始异常（连接关闭时 SQLite 也会回滚未提交事务）
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

std::int64_t StagingStore::discard_batch(std::int64_t batch_id) {
    exec_sql(db_, "BEGIN IMMEDIATE");
    try {
        const std::optional<std::string> status = read_batch_status(db_, batch_id);
        if (!status.has_value()) {
            throw std::runtime_error(
                std::format("staging batch not found | batch_id={}", batch_id));
        }
        const bool discardable = *status == marketstore::kImportBatchStatusReady ||
                                 *status == marketstore::kImportBatchStatusFailed;
        const bool already_cancelled = *status == marketstore::kImportBatchStatusDiscarded ||
                                       *status == marketstore::kImportBatchStatusAbandoned;
        if (!discardable && !already_cancelled) {
            throw std::runtime_error(std::format(
                "staging batch state not allowed for discard | batch_id={} status=\"{}\"", batch_id,
                *status));
        }
        // 先校验状态再删行：非法状态（committed / fetching / committing）不留任何写入
        const std::int64_t deleted_rows = delete_staging_rows_for_batch(db_, batch_id);
        if (discardable) {
            const std::string update_sql =
                std::format("UPDATE {} SET status = ?, updated_at = ? WHERE {} = ?",
                            kImportBatchTable, kImportBatchIdColumn);
            Statement statement(db_, update_sql);
            statement.bind_text_or_null(1, marketstore::kImportBatchStatusDiscarded);
            statement.bind_text_or_null(2, utc_now_iso8601());
            if (sqlite3_bind_int64(statement.handle(), 3, batch_id) != SQLITE_OK) {
                throw std::runtime_error("staging bind failed | column=\"batch_id\"");
            }
            statement.execute_done();
        }
        exec_sql(db_, "COMMIT");
        return deleted_rows;
    } catch (...) {
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

std::int64_t StagingStore::abandon_batch(std::int64_t batch_id,
                                         std::string_view expected_status,
                                         std::string_view cutoff_utc) {
    exec_sql(db_, "BEGIN IMMEDIATE");
    try {
        // 守卫与写入是**同一条 UPDATE**：候选查询（list_batches_updated_before）与回收之间
        // 批次可能被并发推进（ready→committing 等），命中 0 行即回滚——契约 rest §2.12.4
        // 「不得静默删暂存」。状态白名单同时保证终态永远不会被 gc 改写。
        const std::string update_sql = std::format(
            "UPDATE {} SET status = ?, updated_at = ? WHERE {} = ? AND status = ?"
            " AND status IN (?, ?) AND updated_at < ?",
            kImportBatchTable, kImportBatchIdColumn);
        Statement statement(db_, update_sql);
        statement.bind_text_or_null(1, marketstore::kImportBatchStatusAbandoned);
        statement.bind_text_or_null(2, utc_now_iso8601());
        if (sqlite3_bind_int64(statement.handle(), 3, batch_id) != SQLITE_OK) {
            throw std::runtime_error("staging bind failed | column=\"batch_id\"");
        }
        statement.bind_text_or_null(4, expected_status);
        statement.bind_text_or_null(5, marketstore::kImportBatchStatusFetching);
        statement.bind_text_or_null(6, marketstore::kImportBatchStatusReady);
        statement.bind_text_or_null(7, cutoff_utc);
        statement.execute_done();
        if (sqlite3_changes(db_) == 0) {
            const std::optional<std::string> status = read_batch_status(db_, batch_id);
            const std::string current_status =
                status.has_value() ? *status : std::string("missing");
            throw std::runtime_error(
                std::format("staging batch state changed before abandon | batch_id={} "
                            "expected=\"{}\" current=\"{}\"",
                            batch_id, expected_status, current_status));
        }
        const std::int64_t deleted_rows = delete_staging_rows_for_batch(db_, batch_id);
        exec_sql(db_, "COMMIT");
        return deleted_rows;
    } catch (...) {
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

std::vector<ImportBatchRow> StagingStore::list_batches_updated_before(
    std::string_view status, std::string_view cutoff_utc) const {
    // 时间列是 UTC ISO8601 文本（定长）⇒ updated_at < cutoff 的字典序即时间序
    const std::string sql = std::format(
        "SELECT batch_id, provider, status, mode, request_json, summary_json, failure_json, "
        "created_at, updated_at, committed_at, skipped_json, created_by FROM {} WHERE status = ? "
        "AND "
        "updated_at < ? "
        "ORDER BY {} ASC",
        kImportBatchTable, kImportBatchIdColumn);
    Statement statement(db_, sql);
    statement.bind_text_or_null(1, status);
    statement.bind_text_or_null(2, cutoff_utc);
    std::vector<ImportBatchRow> batches;
    while (statement.execute_row()) {
        batches.push_back(read_batch_row(statement));
    }
    return batches;
}

}  // namespace dztrader::dp::gm
