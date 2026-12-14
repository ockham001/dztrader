/**
 * @file import_staging_schema.cpp
 * @brief `platform.db` 导入批次头 / 暂存行两表声明与启动断言的实现（#818）
 *
 * 语义源与纪律见 `import_staging_schema.h`。本文件只做四件事：
 * 1. 批次头表的纯数据声明（契约 rest §2.12.3 的 batch 形状）；
 * 2. 旧库的批次头列迁移（`CREATE TABLE IF NOT EXISTS` 不会给已存在的表加列；#857）；
 * 3. 暂存行表声明——`instrument_import_staging_schema()` 从 `instruments_schema()` **逐列机械
 *    派生**（列名/类型/列序完全一致，仅放宽非主键列的 NOT NULL 与 DEFAULT）；
 * 4. 启动断言：派生一致性 + 物理库逐列比对，不一致时明确失败。
 */
#include <dztrader/marketstore/import_staging_schema.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <dztrader/marketstore/instrument_schema.h>
#include <dztrader/marketstore/instruments.h>

namespace dztrader::marketstore {

namespace {

using dbschema::ColumnSchema;
using dbschema::ColumnType;
using dbschema::TableSchema;

// ============================================================================
// 批次头（契约 rest §2.12.3 的 batch 形状）：小表，手工声明。
// 状态机取值域（fetching/ready/committing/committed/discarded/abandoned/failed）与模式取值域
// （fill_gaps/overwrite）由契约固定，本层不做 DB CHECK（写端校验，与合约表同一纪律）。
// `request_json` / `summary_json` / `failure_json` 存契约形状的 JSON 文本（列名带 `_json`
// 后缀，避免与流式接口的 `request` / `summary` 对象混淆）。
// ============================================================================
constexpr ColumnSchema kImportBatchColumns[] = {
    {"batch_id", ColumnType::Integer, true, true, ""},
    {"provider", ColumnType::Text, true, false, ""},
    {"status", ColumnType::Text, true, false, ""},
    {"mode", ColumnType::Text, true, false, ""},
    {"request_json", ColumnType::Text, true, false, ""},
    {"summary_json", ColumnType::Text, false, false, ""},
    {"failure_json", ColumnType::Text, false, false, ""},
    {"created_at", ColumnType::Text, true, false, ""},
    {"updated_at", ColumnType::Text, true, false, ""},
    {"committed_at", ColumnType::Text, false, false, ""},
    // #857：映射期跳过统计（契约 rest §2.12.3 的 `batch.skipped`）。追加在末尾，使
    // 「旧库 ALTER TABLE 加列」与「新库按声明建表」的物理列序一致（迁移无重排）。
    {"skipped_json", ColumnType::Text, false, false, ""},
    // #838：批次属主（创建时的 JWT 主体；NULL = CLI 直接创建 / 遗留批次，REST 不可见）。
    // 同样追加在末尾，保持旧库 ALTER 与新建表的物理列序一致。
    {"created_by", ColumnType::Text, false, false, ""},
};

constexpr TableSchema kImportBatch = {
    .name = kImportBatchTable,
    .columns = std::span<const ColumnSchema>(kImportBatchColumns),
    .indexes = {},
    .expression_indexes = {},
};

/// 单列派生规则（暂存行表的**唯一**列扩展点）：
/// - 列名 / 类型 / 列序原样保留（列序即「两表列集合一致」的判据）；
/// - `NOT NULL` 只保留在主键列上：提供商可能根本没给某个字段，缺失必须在暂存里能表达为
///   NULL（A 类字段缺失由应用层拒行，而不是在建暂存表时把提供商行挡在外面）；
/// - DEFAULT 不派生：合约表 `updated_at` 的 DEFAULT 是写端表示层约定，暂存行没有该语义；
/// - `platform_internal` 原样保留（派生表列集合 = 合约表列集合，不做语义裁剪）。
ColumnSchema derive_staging_column(const ColumnSchema& source) {
    return ColumnSchema{
        .name = source.name,
        .type = source.type,
        .not_null = source.primary_key,
        .primary_key = source.primary_key,
        .default_sql = {},
        .platform_internal = source.platform_internal,
    };
}

/// 派生声明的存储：`TableSchema` 的列 span 指向本对象的 `columns`，因此静态存活一次。
struct StagingSchemaStorage {
    StagingSchemaStorage() {
        const auto& source_columns = instruments_schema().columns;
        columns.reserve(source_columns.size() + 1);
        // 批次键列：主键的第一段（`(batch_id, instrument_id)`）。
        columns.push_back(
            ColumnSchema{kImportBatchIdColumn, ColumnType::Integer, true, true, "", false});
        for (const ColumnSchema& source : source_columns) {
            columns.push_back(derive_staging_column(source));
        }
        table = TableSchema{
            .name = kImportStagingTable,
            .columns = std::span<const ColumnSchema>(columns),
            .indexes = {},
            .expression_indexes = {},
        };
    }

    std::vector<ColumnSchema> columns;
    TableSchema table;
};

const StagingSchemaStorage& staging_storage() {
    static const StagingSchemaStorage storage;
    return storage;
}

/// 声明类型 -> SQLite 声明文本（与 `dbschema` 的 DDL 生成器同一套三个取值）
std::string_view column_type_text(ColumnType type) {
    switch (type) {
        case ColumnType::Integer:
            return "INTEGER";
        case ColumnType::Real:
            return "REAL";
        case ColumnType::Text:
            return "TEXT";
    }
    return "TEXT";
}

/// 实测列（`PRAGMA table_info` 的一行）
struct ActualColumn {
    std::string name;
    std::string type;
    bool not_null = false;
    int primary_key_position = 0;
};

/// 读 `platform.db` 里某表的真实列；表不存在返回 `std::nullopt`。
[[nodiscard]] std::optional<std::vector<ActualColumn>> read_actual_columns(sqlite3* db,
                                                                           std::string_view table) {
    const std::string sql = std::format("PRAGMA table_info({})", table);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    std::vector<ActualColumn> columns;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        ActualColumn column;
        const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        const auto* type = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
        column.name = name != nullptr ? name : "";
        column.type = type != nullptr ? type : "";
        column.not_null = sqlite3_column_int(stmt, 3) != 0;
        column.primary_key_position = sqlite3_column_int(stmt, 5);
        columns.push_back(std::move(column));
    }
    sqlite3_finalize(stmt);
    if (columns.empty()) {
        return std::nullopt;
    }
    return columns;
}

/// 单列差异描述（空串 = 一致）
std::string column_mismatch(std::string_view table,
                            std::size_t index,
                            const ColumnSchema& expected,
                            const ActualColumn& actual,
                            int expected_key_position) {
    std::vector<std::string> details;
    if (expected.name != actual.name) {
        details.push_back(
            std::format("name expected=\"{}\" actual=\"{}\"", expected.name, actual.name));
    }
    if (column_type_text(expected.type) != actual.type) {
        details.push_back(std::format("type expected=\"{}\" actual=\"{}\"",
                                      column_type_text(expected.type), actual.type));
    }
    if (expected.not_null != actual.not_null) {
        details.push_back(
            std::format("not_null expected={} actual={}", expected.not_null, actual.not_null));
    }
    const int expected_position = expected.primary_key ? expected_key_position : 0;
    if (expected_position != actual.primary_key_position) {
        details.push_back(std::format("primary_key expected={} actual={}", expected_position,
                                      actual.primary_key_position));
    }
    if (details.empty()) {
        return {};
    }
    std::string joined;
    for (std::size_t i = 0; i < details.size(); ++i) {
        if (i > 0) {
            joined += " ";
        }
        joined += details[i];
    }
    return std::format("table={} column_index={} column=\"{}\" {}", table, index, expected.name,
                       joined);
}

}  // namespace

const dbschema::TableSchema& instrument_import_batch_schema() { return kImportBatch; }

std::string migrate_import_batch_schema(sqlite3* platform_db) {
    if (platform_db == nullptr) {
        return std::format("import batch migration failed | table={} detail=\"null connection\"",
                           kImportBatchTable);
    }
    const std::optional<std::vector<ActualColumn>> actual =
        read_actual_columns(platform_db, kImportBatchTable);
    if (!actual.has_value()) {
        // 三个生产调用点都在建表 DDL 之后调本函数；这里读不到表 = 建表失败 / 连接不可用。
        // 静默 no-op 会让后续批次读写落到「no such column」，因此明确失败。
        return std::format(
            "import batch migration failed | table={} detail=\"table missing or unreadable\"",
            kImportBatchTable);
    }
    // 迁移只按缺列判定，不比对类型 / 列序：批次头没有启动期形态断言（暂存表才有
    // `find_import_staging_schema_mismatch`），类型漂移不在这里兜底。
    for (const ColumnSchema& column : instrument_import_batch_schema().columns) {
        bool present = false;
        for (const ActualColumn& existing : *actual) {
            if (existing.name == column.name) {
                present = true;
                break;
            }
        }
        if (present) {
            continue;
        }
        if (column.not_null) {
            return std::format(
                "import batch migration failed | table={} column=\"{}\" "
                "detail=\"missing required column cannot be added by alter table\"",
                kImportBatchTable, column.name);
        }
        const std::string sql = std::format("ALTER TABLE {} ADD COLUMN {} {};", kImportBatchTable,
                                            column.name, column_type_text(column.type));
        char* error = nullptr;
        const int rc = sqlite3_exec(platform_db, sql.c_str(), nullptr, nullptr, &error);
        if (rc != SQLITE_OK) {
            const std::string detail = error != nullptr ? error : sqlite3_errmsg(platform_db);
            sqlite3_free(error);
            return std::format(
                "import batch migration failed | table={} column=\"{}\" detail=\"{}\"",
                kImportBatchTable, column.name, detail);
        }
    }
    return {};
}

const dbschema::TableSchema& instrument_import_staging_schema() { return staging_storage().table; }

std::string find_import_staging_derivation_mismatch() {
    const TableSchema& declared = instruments_schema();
    const TableSchema& derived = instrument_import_staging_schema();
    constexpr std::size_t kBatchKeyColumns = 1;
    if (derived.columns.size() != declared.columns.size() + kBatchKeyColumns) {
        return std::format(
            "import staging derivation mismatch | table={} declared_instrument_columns={} "
            "derived_columns={} expected={}",
            kImportStagingTable, declared.columns.size(), derived.columns.size(),
            declared.columns.size() + kBatchKeyColumns);
    }
    for (std::size_t i = 0; i < declared.columns.size(); ++i) {
        const ColumnSchema& source = declared.columns[i];
        const ColumnSchema& target = derived.columns[i + kBatchKeyColumns];
        if (source.name != target.name) {
            return std::format(
                "import staging derivation mismatch | table={} column_index={} expected=\"{}\" "
                "actual=\"{}\" detail=\"name mismatch\"",
                kImportStagingTable, i, source.name, target.name);
        }
        if (source.type != target.type) {
            return std::format(
                "import staging derivation mismatch | table={} column=\"{}\" detail=\"type "
                "mismatch\"",
                kImportStagingTable, source.name);
        }
        if (target.not_null != source.primary_key) {
            return std::format(
                "import staging derivation mismatch | table={} column=\"{}\" detail=\"not_null "
                "rule mismatch\"",
                kImportStagingTable, source.name);
        }
        if (target.primary_key != source.primary_key) {
            return std::format(
                "import staging derivation mismatch | table={} column=\"{}\" detail=\"primary key "
                "rule mismatch\"",
                kImportStagingTable, source.name);
        }
        if (!target.default_sql.empty()) {
            return std::format(
                "import staging derivation mismatch | table={} column=\"{}\" detail=\"default "
                "must not be derived\"",
                kImportStagingTable, source.name);
        }
    }
    return {};
}

std::string find_import_staging_schema_mismatch(sqlite3* platform_db) {
    if (platform_db == nullptr) {
        return std::format("import staging schema mismatch | table={} detail=\"null connection\"",
                           kImportStagingTable);
    }
    const std::optional<std::vector<ActualColumn>> actual =
        read_actual_columns(platform_db, kImportStagingTable);
    if (!actual.has_value()) {
        return std::format(
            "import staging schema mismatch | table={} detail=\"table missing or unreadable\"",
            kImportStagingTable);
    }
    const TableSchema& expected = instrument_import_staging_schema();
    if (actual->size() != expected.columns.size()) {
        return std::format(
            "import staging schema mismatch | table={} expected_columns={} actual_columns={}",
            kImportStagingTable, expected.columns.size(), actual->size());
    }
    int key_position = 0;
    for (std::size_t i = 0; i < expected.columns.size(); ++i) {
        const ColumnSchema& column = expected.columns[i];
        int expected_position = 0;
        if (column.primary_key) {
            ++key_position;
            expected_position = key_position;
        }
        const std::string mismatch =
            column_mismatch(kImportStagingTable, i, column, (*actual)[i], expected_position);
        if (!mismatch.empty()) {
            return std::format("import staging schema mismatch | {}", mismatch);
        }
    }
    return {};
}

std::string import_utc_now_iso8601() {
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    return instrument_format_utc_iso8601(static_cast<std::int64_t>(now_ms));
}

void assert_import_staging_schema(sqlite3* platform_db) {
    const std::string derivation_mismatch = find_import_staging_derivation_mismatch();
    if (!derivation_mismatch.empty()) {
        throw std::runtime_error(derivation_mismatch);
    }
    const std::string schema_mismatch = find_import_staging_schema_mismatch(platform_db);
    if (!schema_mismatch.empty()) {
        throw std::runtime_error(schema_mismatch);
    }
}

}  // namespace dztrader::marketstore
