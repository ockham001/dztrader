/**
 * @file data_import_store.cpp
 * @brief dzweb 侧导入批次头读写实现（契约 rest §2.12；#821）
 */
#include "data_import_store.h"

#include <sqlite3.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include <dztrader/marketstore/import_batch_state.h>
#include <dztrader/marketstore/import_staging_schema.h>

namespace dztrader::webui {

namespace {

/// SQLite 错误码 → `platform.db` 不可用分类（等锁 → busy，其余 → open_failed）。
///
/// 契约 rest §2.12.2 / §2.12.3 的 503 `reason` 词表只有 not_found / schema_mismatch /
/// open_failed / busy 四项，因此「SQL 执行失败」不是独立分类：它与打开失败同属
/// `open_failed`（库不可用），不冒充成功。
[[nodiscard]] ImportStoreStatus classify_sqlite_error(int code) noexcept {
    const int primary = code & 0xFF;
    if (primary == SQLITE_BUSY || primary == SQLITE_LOCKED) {
        return ImportStoreStatus::Busy;
    }
    return ImportStoreStatus::OpenFailed;
}

/// SQL 失败 → 分类（`no such table` 归 schema_mismatch：表声明存在但物理库没有）。
[[nodiscard]] ImportStoreStatus classify_sqlite_failure(int code, std::string_view message) {
    if (message.find("no such table") != std::string_view::npos) {
        return ImportStoreStatus::SchemaMismatch;
    }
    return classify_sqlite_error(code);
}

/// RAII `platform.db` 连接；`status != Ok` 时 `db` 为 nullptr。
struct Connection {
    sqlite3* db = nullptr;
    ImportStoreStatus status = ImportStoreStatus::OpenFailed;
    std::string error;

    Connection() = default;
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    Connection(Connection&& other) noexcept
        : db(other.db),
          status(other.status),
          error(std::move(other.error)) {
        other.db = nullptr;
    }
    ~Connection() {
        if (db != nullptr) {
            sqlite3_close(db);
        }
    }
};

/// 打开既有 `platform.db`（不建库）并校验暂存表形态。
///
/// 打开语义与错误分类是**唯一实现**：五个读写方法都经这里，避免每处各写一份
/// 「文件不存在 / 打开失败 / busy_timeout / schema 断言」。
[[nodiscard]] Connection connect_platform(const std::string& path, int busy_timeout_ms) {
    Connection connection;
    if (path.empty() || !std::filesystem::exists(std::filesystem::path(path))) {
        connection.status = ImportStoreStatus::NotFound;
        connection.error = "platform db not found: " + path;
        return connection;
    }
    sqlite3* db = nullptr;
    const int rc = sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
    if (rc != SQLITE_OK) {
        connection.status = classify_sqlite_error(rc);
        connection.error = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
        if (db != nullptr) {
            sqlite3_close(db);
        }
        return connection;
    }
    sqlite3_busy_timeout(db, busy_timeout_ms);
    const std::string mismatch = marketstore::find_import_staging_schema_mismatch(db);
    if (!mismatch.empty()) {
        connection.status = ImportStoreStatus::SchemaMismatch;
        // 诊断详情（列名 / 期望值）只留在存储层函数里，日志站点只记 reason 短码——把带
        // `| k=v` 的详情塞进 `error="..."` 会形成嵌套 k=v（review-checklist §2.6）。
        connection.error = "import staging schema mismatch";
        sqlite3_close(db);
        return connection;
    }
    connection.db = db;
    connection.status = ImportStoreStatus::Ok;
    return connection;
}

/// 结果列 → `std::string`（NULL = 空串；时间 / JSON 列都按原始文本读）。
[[nodiscard]] std::string column_text(sqlite3_stmt* stmt, int column) {
    const unsigned char* text = sqlite3_column_text(stmt, column);
    if (text == nullptr) {
        return {};
    }
    return reinterpret_cast<const char*>(text);
}

/// 一次 `SELECT` 结果行 → 批次头（列序必须与 {@link kBatchSelectColumns} 一致）。
[[nodiscard]] ImportBatchRow read_batch_row(sqlite3_stmt* stmt) {
    ImportBatchRow row;
    row.batch_id = sqlite3_column_int64(stmt, 0);
    row.provider = column_text(stmt, 1);
    row.status = column_text(stmt, 2);
    row.mode = column_text(stmt, 3);
    row.request_json = column_text(stmt, 4);
    row.summary_json = column_text(stmt, 5);
    row.failure_json = column_text(stmt, 6);
    row.created_at = column_text(stmt, 7);
    row.updated_at = column_text(stmt, 8);
    row.committed_at = column_text(stmt, 9);
    row.skipped_json = column_text(stmt, 10);
    row.created_by = column_text(stmt, 11);
    return row;
}

/// 批次头的列清单（读取顺序与 {@link marketstore::ImportBatchRow} 成员一一对应；两个
/// SELECT（单个 / 列表）共用这一份，避免两处列清单漂移）。
constexpr char kBatchSelectColumns[] =
    "batch_id, provider, status, mode, request_json, summary_json, failure_json, "
    "created_at, updated_at, committed_at, skipped_json, created_by";

/// 读批次头的 SELECT 语句（`tail` 为 `FROM ...` 之后的部分：单条 `WHERE` 或全表 + `LIMIT`）。
[[nodiscard]] std::string batch_select_sql(std::string_view tail) {
    std::string sql = "SELECT ";
    sql.append(kBatchSelectColumns);
    sql.push_back(' ');
    sql.append(tail);
    sql.push_back(';');
    return sql;
}

/// 失败的 staging/写结果统一填充分类与诊断文本。
template <typename Outcome>
Outcome failure_outcome(ImportStoreStatus status, const std::string& error) {
    Outcome outcome;
    outcome.status = status;
    outcome.error = error;
    return outcome;
}

}  // namespace

const char* import_store_reason(ImportStoreStatus status) noexcept {
    switch (status) {
        case ImportStoreStatus::Ok:
            return nullptr;
        case ImportStoreStatus::NotFound:
            return marketstore::kImportStoreReasonNotFound;
        case ImportStoreStatus::SchemaMismatch:
            return marketstore::kImportStoreReasonSchemaMismatch;
        case ImportStoreStatus::OpenFailed:
            return marketstore::kImportStoreReasonOpenFailed;
        case ImportStoreStatus::Busy:
            return marketstore::kImportStoreReasonBusy;
    }
    return marketstore::kImportStoreReasonOpenFailed;
}

DataImportStore::DataImportStore(std::function<std::string()> platform_db_path, int busy_timeout_ms)
    : platform_db_path_(std::move(platform_db_path)),
      busy_timeout_ms_(busy_timeout_ms) {}

ImportCreateBatchOutcome DataImportStore::create_batch(std::string_view provider,
                                                       std::string_view mode_token,
                                                       const nlohmann::json& request,
                                                       std::string_view created_by) const {
    const std::string path = platform_db_path_ ? platform_db_path_() : std::string();
    Connection connection = connect_platform(path, busy_timeout_ms_);
    if (connection.status != ImportStoreStatus::Ok) {
        return failure_outcome<ImportCreateBatchOutcome>(connection.status, connection.error);
    }
    static constexpr const char* kInsertSql =
        "INSERT INTO data_import_batches "
        "(provider, status, mode, request_json, created_at, updated_at, created_by) "
        "VALUES (?, ?, ?, ?, ?, ?, ?);";
    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(connection.db, kInsertSql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        return failure_outcome<ImportCreateBatchOutcome>(
            classify_sqlite_failure(rc, sqlite3_errmsg(connection.db)),
            sqlite3_errmsg(connection.db));
    }
    const std::string status_token(marketstore::kImportBatchStatusFetching);
    const std::string mode(mode_token);
    const std::string request_text = request.dump();
    const std::string now = marketstore::import_utc_now_iso8601();
    sqlite3_bind_text(stmt, 1, provider.data(), static_cast<int>(provider.size()),
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, status_token.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, mode.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, request_text.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, now.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, now.c_str(), -1, SQLITE_TRANSIENT);
    // 空属主 → NULL（契约：NULL = CLI / 遗留批次，不等于「所有人可用」）。
    if (created_by.empty()) {
        sqlite3_bind_null(stmt, 7);
    } else {
        sqlite3_bind_text(stmt, 7, created_by.data(), static_cast<int>(created_by.size()),
                          SQLITE_TRANSIENT);
    }
    rc = sqlite3_step(stmt);
    const int step_rc = rc;
    const std::string step_error =
        step_rc == SQLITE_DONE ? std::string() : sqlite3_errmsg(connection.db);
    sqlite3_finalize(stmt);
    if (step_rc != SQLITE_DONE) {
        return failure_outcome<ImportCreateBatchOutcome>(
            classify_sqlite_failure(step_rc, step_error), step_error);
    }
    ImportCreateBatchOutcome outcome;
    outcome.status = ImportStoreStatus::Ok;
    outcome.batch_id = sqlite3_last_insert_rowid(connection.db);
    outcome.created_at = now;
    return outcome;
}

ImportLoadBatchOutcome DataImportStore::load_batch(std::int64_t batch_id) const {
    const std::string path = platform_db_path_ ? platform_db_path_() : std::string();
    Connection connection = connect_platform(path, busy_timeout_ms_);
    if (connection.status != ImportStoreStatus::Ok) {
        return failure_outcome<ImportLoadBatchOutcome>(connection.status, connection.error);
    }
    const std::string select_sql = batch_select_sql("FROM data_import_batches WHERE batch_id = ?");
    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(connection.db, select_sql.c_str(), -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        return failure_outcome<ImportLoadBatchOutcome>(
            classify_sqlite_failure(rc, sqlite3_errmsg(connection.db)),
            sqlite3_errmsg(connection.db));
    }
    sqlite3_bind_int64(stmt, 1, batch_id);
    ImportLoadBatchOutcome outcome;
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        outcome.status = ImportStoreStatus::Ok;
        outcome.batch = read_batch_row(stmt);
    } else if (rc == SQLITE_DONE) {
        outcome.status = ImportStoreStatus::Ok;
    } else {
        outcome = failure_outcome<ImportLoadBatchOutcome>(classify_sqlite_error(rc),
                                                          sqlite3_errmsg(connection.db));
    }
    sqlite3_finalize(stmt);
    return outcome;
}

ImportListBatchesOutcome DataImportStore::list_batches(int limit, std::string_view owner) const {
    const std::string path = platform_db_path_ ? platform_db_path_() : std::string();
    Connection connection = connect_platform(path, busy_timeout_ms_);
    if (connection.status != ImportStoreStatus::Ok) {
        return failure_outcome<ImportListBatchesOutcome>(connection.status, connection.error);
    }
    // 没有属主上下文 = 没有可返回的批次：`WHERE created_by = ''` 虽也不会匹配 NULL，但显式
    // 早返回更能表达契约语义（NULL 不等于公共批次，空 owner 不得退化成「匹配 NULL」）。
    if (owner.empty()) {
        ImportListBatchesOutcome outcome;
        outcome.status = ImportStoreStatus::Ok;
        return outcome;
    }
    const std::string select_sql = batch_select_sql(
        "FROM data_import_batches WHERE created_by = ? ORDER BY batch_id DESC LIMIT ?");
    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(connection.db, select_sql.c_str(), -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        return failure_outcome<ImportListBatchesOutcome>(
            classify_sqlite_failure(rc, sqlite3_errmsg(connection.db)),
            sqlite3_errmsg(connection.db));
    }
    sqlite3_bind_text(stmt, 1, owner.data(), static_cast<int>(owner.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, limit);
    ImportListBatchesOutcome outcome;
    outcome.status = ImportStoreStatus::Ok;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        outcome.batches.push_back(read_batch_row(stmt));
    }
    if (rc != SQLITE_DONE) {
        outcome = failure_outcome<ImportListBatchesOutcome>(classify_sqlite_error(rc),
                                                            sqlite3_errmsg(connection.db));
    }
    sqlite3_finalize(stmt);
    return outcome;
}

ImportMarkFailedOutcome DataImportStore::mark_failed(std::int64_t batch_id,
                                                     const nlohmann::json& failure) const {
    const std::string path = platform_db_path_ ? platform_db_path_() : std::string();
    Connection connection = connect_platform(path, busy_timeout_ms_);
    if (connection.status != ImportStoreStatus::Ok) {
        return failure_outcome<ImportMarkFailedOutcome>(connection.status, connection.error);
    }
    static constexpr const char* kUpdateSql =
        "UPDATE data_import_batches SET status = ?, failure_json = ?, updated_at = ? "
        "WHERE batch_id = ? AND status = ?;";
    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(connection.db, kUpdateSql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        return failure_outcome<ImportMarkFailedOutcome>(
            classify_sqlite_failure(rc, sqlite3_errmsg(connection.db)),
            sqlite3_errmsg(connection.db));
    }
    const std::string failed_token(marketstore::kImportBatchStatusFailed);
    const std::string fetching_token(marketstore::kImportBatchStatusFetching);
    const std::string failure_text = failure.dump();
    const std::string now = marketstore::import_utc_now_iso8601();
    sqlite3_bind_text(stmt, 1, failed_token.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, failure_text.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, now.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, batch_id);
    sqlite3_bind_text(stmt, 5, fetching_token.c_str(), -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stmt);
    const int step_rc = rc;
    const int changed = sqlite3_changes(connection.db);
    const std::string step_error =
        step_rc == SQLITE_DONE ? std::string() : sqlite3_errmsg(connection.db);
    sqlite3_finalize(stmt);
    if (step_rc != SQLITE_DONE) {
        return failure_outcome<ImportMarkFailedOutcome>(
            classify_sqlite_failure(step_rc, step_error), step_error);
    }
    ImportMarkFailedOutcome outcome;
    outcome.status = ImportStoreStatus::Ok;
    outcome.changed = changed > 0;
    return outcome;
}

ImportMarkFailedOutcome DataImportStore::mark_unconfirmed(std::int64_t batch_id,
                                                          const nlohmann::json& failure) const {
    const std::string path = platform_db_path_ ? platform_db_path_() : std::string();
    Connection connection = connect_platform(path, busy_timeout_ms_);
    if (connection.status != ImportStoreStatus::Ok) {
        return failure_outcome<ImportMarkFailedOutcome>(connection.status, connection.error);
    }
    static constexpr const char* kUpdateSql =
        "UPDATE data_import_batches SET failure_json = ?, updated_at = ? "
        "WHERE batch_id = ? AND status = ?;";
    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(connection.db, kUpdateSql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        return failure_outcome<ImportMarkFailedOutcome>(
            classify_sqlite_failure(rc, sqlite3_errmsg(connection.db)),
            sqlite3_errmsg(connection.db));
    }
    const std::string committing_token(marketstore::kImportBatchStatusCommitting);
    const std::string failure_text = failure.dump();
    const std::string now = marketstore::import_utc_now_iso8601();
    sqlite3_bind_text(stmt, 1, failure_text.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, now.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, batch_id);
    sqlite3_bind_text(stmt, 4, committing_token.c_str(), -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stmt);
    const int step_rc = rc;
    const int changed = sqlite3_changes(connection.db);
    const std::string step_error =
        step_rc == SQLITE_DONE ? std::string() : sqlite3_errmsg(connection.db);
    sqlite3_finalize(stmt);
    if (step_rc != SQLITE_DONE) {
        return failure_outcome<ImportMarkFailedOutcome>(
            classify_sqlite_failure(step_rc, step_error), step_error);
    }
    ImportMarkFailedOutcome outcome;
    outcome.status = ImportStoreStatus::Ok;
    outcome.changed = changed > 0;
    return outcome;
}

ImportRecordSkippedOutcome DataImportStore::record_skipped(std::int64_t batch_id,
                                                           std::string_view skipped_json) const {
    const std::string path = platform_db_path_ ? platform_db_path_() : std::string();
    Connection connection = connect_platform(path, busy_timeout_ms_);
    if (connection.status != ImportStoreStatus::Ok) {
        return failure_outcome<ImportRecordSkippedOutcome>(connection.status, connection.error);
    }
    // 覆盖写、不推进 updated_at：跳过统计是取数成功那一刻的事实，批次状态与时间戳由 CLI
    // 的 mark_ready 推进；这里只补承载列（重复调用幂等）。
    static constexpr const char* kUpdateSql =
        "UPDATE data_import_batches SET skipped_json = ? WHERE batch_id = ?;";
    sqlite3_stmt* stmt = nullptr;
    int rc = sqlite3_prepare_v2(connection.db, kUpdateSql, -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
        return failure_outcome<ImportRecordSkippedOutcome>(
            classify_sqlite_failure(rc, sqlite3_errmsg(connection.db)),
            sqlite3_errmsg(connection.db));
    }
    // 空串 → NULL：无跳过不是 `{}`（契约 §2.12.3 要求省略 batch.skipped）。
    if (skipped_json.empty()) {
        rc = sqlite3_bind_null(stmt, 1);
    } else {
        rc = sqlite3_bind_text(stmt, 1, skipped_json.data(), static_cast<int>(skipped_json.size()),
                               SQLITE_TRANSIENT);
    }
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return failure_outcome<ImportRecordSkippedOutcome>(ImportStoreStatus::OpenFailed,
                                                           sqlite3_errmsg(connection.db));
    }
    sqlite3_bind_int64(stmt, 2, batch_id);
    rc = sqlite3_step(stmt);
    const int step_rc = rc;
    const int changed = sqlite3_changes(connection.db);
    const std::string step_error =
        step_rc == SQLITE_DONE ? std::string() : sqlite3_errmsg(connection.db);
    sqlite3_finalize(stmt);
    if (step_rc != SQLITE_DONE) {
        return failure_outcome<ImportRecordSkippedOutcome>(
            classify_sqlite_failure(step_rc, step_error), step_error);
    }
    ImportRecordSkippedOutcome outcome;
    outcome.status = ImportStoreStatus::Ok;
    outcome.changed = changed > 0;
    return outcome;
}

ImportStagingRowsOutcome DataImportStore::load_staging_rows(std::int64_t batch_id) const {
    const std::string path = platform_db_path_ ? platform_db_path_() : std::string();
    Connection connection = connect_platform(path, busy_timeout_ms_);
    if (connection.status != ImportStoreStatus::Ok) {
        return failure_outcome<ImportStagingRowsOutcome>(connection.status, connection.error);
    }
    ImportStagingRowsOutcome outcome;
    try {
        outcome.rows = marketstore::load_import_staging_rows(connection.db, batch_id);
        outcome.status = ImportStoreStatus::Ok;
    } catch (const std::exception& error) {
        outcome =
            failure_outcome<ImportStagingRowsOutcome>(ImportStoreStatus::OpenFailed, error.what());
    }
    return outcome;
}

}  // namespace dztrader::webui
