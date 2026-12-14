/**
 * @file import_staging_schema_test.cpp
 * @brief `platform.db` 导入批次头 / 暂存行两表声明与启动断言（#818）
 *
 * 断言分三层（都只看外部可观察量）：
 * - **派生规则**：暂存表列 = 批次键 + `instruments_schema()` 逐列派生（名称/类型/列序一致，
 *   非主键列放宽 NOT NULL、不派生 DEFAULT）；
 * - **声明的真实库形态**：`dbschema::build_table_ddl()` 建出的物理表必须与声明一致
 *   （`find_import_staging_schema_mismatch` 返回空）；
 * - **漂移明确失败**：物理表缺列 / 多列 / 类型不符 / NOT NULL 不符时断言返回差异描述且
 *   `assert_import_staging_schema` 抛异常（契约 rest §2.12 / ADR 0082 决策 2 的唯一漂移防线）。
 */
#include <gtest/gtest.h>

#include <sqlite3.h>

#include <cstddef>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <dztrader/dbschema/table_schema.h>
#include <dztrader/marketstore/import_staging_schema.h>
#include <dztrader/marketstore/instrument_schema.h>

#include "sqlite_probe.h"
#include "test_temp_dir.h"

namespace dztrader::marketstore {
namespace {

/// 把声明建到临时 `platform.db` 上（生产建表路径：`build_table_ddl` 从声明生成）
class ImportStagingSchemaTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_import_staging_schema_test");
        std::filesystem::remove_all(dir_);
        std::filesystem::create_directories(dir_);
        path_ = dir_ / "platform.db";
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    /// 用生产 DDL 生成函数建两张表；返回是否成功
    bool create_import_tables() {
        dztrader::marketstore::test::SqliteDb db(path_);
        if (!db.ok()) {
            return false;
        }
        const dbschema::TableSchema tables[] = {instrument_import_batch_schema(),
                                                instrument_import_staging_schema()};
        const std::string ddl = dbschema::build_schema_ddl(tables);
        return dztrader::marketstore::test::exec_sql(db.get(), ddl) == SQLITE_OK;
    }

    [[nodiscard]] std::vector<std::string> staging_columns() const {
        dztrader::marketstore::test::SqliteDb db(path_, SQLITE_OPEN_READONLY);
        std::vector<std::string> columns;
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db.get(), "PRAGMA table_info(data_import_staging)", -1, &stmt,
                               nullptr) != SQLITE_OK) {
            return columns;
        }
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
            columns.emplace_back(name != nullptr ? name : "");
        }
        sqlite3_finalize(stmt);
        return columns;
    }

    std::filesystem::path dir_;
    std::filesystem::path path_;
};

// ============================================================================
// 声明 -> 派生规则
// ============================================================================

/// 在 `platform.db` 上执行一条 SQL（定义见「漂移明确失败」段；迁移用例先于定义处使用）
void exec_on_platform_db(const std::filesystem::path& path, const std::string& sql);

TEST_F(ImportStagingSchemaTest, BatchHeaderDeclarationHasContractShape) {
    const dbschema::TableSchema& batch = instrument_import_batch_schema();
    EXPECT_EQ(std::string(batch.name), "data_import_batches");
    // 契约 rest §2.12.3 的批次形状：批次标识 / 提供商 / 状态 / 模式 / 请求参数 / 汇总 /
    // 失败 / 创建与更新时间 / 提交时间 + 映射期跳过统计（#857）+ 批次属主（#838），后两列
    // 追加在末尾（旧库 ALTER 与新建表的物理列序一致）。
    const std::vector<std::string> expected = {
        "batch_id",     "provider",   "status",     "mode",         "request_json", "summary_json",
        "failure_json", "created_at", "updated_at", "committed_at", "skipped_json", "created_by"};
    std::vector<std::string> actual;
    for (const dbschema::ColumnSchema& column : batch.columns) {
        actual.emplace_back(column.name);
    }
    EXPECT_EQ(actual, expected);
    ASSERT_EQ(actual.size(), 12U);
    // 追加的两列都必须可空：无跳过 = NULL（REST 投影省略键，不能写 `{}` / 空串占位）；
    // 无属主（CLI 直接创建 / 遗留批次）= NULL，且 NULL 不等于「所有 REST 用户可用」。
    EXPECT_FALSE(batch.columns[10].not_null);
    EXPECT_FALSE(batch.columns.back().not_null);
    EXPECT_EQ(batch.columns.back().name, "created_by");
    EXPECT_EQ(batch.columns.back().type, dbschema::ColumnType::Text);
    const std::span<const std::string_view> key = dbschema::business_key_columns(batch);
    ASSERT_EQ(key.size(), 1u);
    EXPECT_EQ(key[0], "batch_id");
}

TEST_F(ImportStagingSchemaTest, MigrationAddsSkippedColumnToLegacyBatchTable) {
    // 模拟 #857 之前的 10 列旧库：`CREATE TABLE IF NOT EXISTS` 不会加列，迁移必须补上
    // 可空的 skipped_json，且既有行不被清空 / 改写。
    exec_on_platform_db(path_,
                        "CREATE TABLE data_import_batches ("
                        "batch_id INTEGER PRIMARY KEY AUTOINCREMENT, provider TEXT NOT NULL, "
                        "status TEXT NOT NULL, mode TEXT NOT NULL, request_json TEXT NOT NULL, "
                        "summary_json TEXT, failure_json TEXT, created_at TEXT NOT NULL, "
                        "updated_at TEXT NOT NULL, committed_at TEXT)");
    exec_on_platform_db(path_,
                        "INSERT INTO data_import_batches "
                        "(provider, status, mode, request_json, created_at, updated_at) "
                        "VALUES ('gm', 'ready', 'fill_gaps', '{}', '2026-12-12T00:00:00Z', "
                        "'2026-12-12T00:00:05Z')");

    dztrader::marketstore::test::SqliteDb db(path_);
    ASSERT_TRUE(db.ok());
    EXPECT_EQ(migrate_import_batch_schema(db.get()), "");
    // 迁移幂等：第二次调用不改任何东西、也不报错。
    EXPECT_EQ(migrate_import_batch_schema(db.get()), "");

    // 物理表 12 列，末尾两列是可空的 skipped_json（#857）与 created_by（#838）；旧行仍在、
    // 两列均为 NULL。
    sqlite3_stmt* stmt = nullptr;
    ASSERT_EQ(
        sqlite3_prepare_v2(db.get(), "PRAGMA table_info(data_import_batches)", -1, &stmt, nullptr),
        SQLITE_OK);
    std::vector<std::string> columns;
    bool skipped_nullable = false;
    bool owner_nullable = false;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        const std::string column_name = name != nullptr ? name : "";
        columns.push_back(column_name);
        if (column_name == "skipped_json") {
            skipped_nullable = sqlite3_column_int(stmt, 3) == 0;
        }
        if (column_name == "created_by") {
            owner_nullable = sqlite3_column_int(stmt, 3) == 0;
        }
    }
    sqlite3_finalize(stmt);
    ASSERT_EQ(columns.size(), 12U);
    EXPECT_EQ(columns[columns.size() - 2], "skipped_json");
    EXPECT_EQ(columns.back(), "created_by");
    EXPECT_TRUE(skipped_nullable);
    EXPECT_TRUE(owner_nullable);
    EXPECT_EQ(marketstore::test::query_count(db.get(), "SELECT COUNT(*) FROM data_import_batches"),
              1);
    EXPECT_EQ(marketstore::test::query_scalar(
                  db.get(), "SELECT COALESCE(skipped_json, '<null>') FROM data_import_batches")
                  .text,
              "<null>");
    EXPECT_EQ(marketstore::test::query_scalar(
                  db.get(), "SELECT COALESCE(created_by, '<null>') FROM data_import_batches")
                  .text,
              "<null>");
}

TEST_F(ImportStagingSchemaTest, MigrationAddsCreatedByColumnToLegacyElevenColumnTable) {
    // 模拟 #838 之前的 11 列旧库（#857 的 skipped_json 已有、created_by 还没有）：
    // 迁移必须补上可空的 created_by，且既有列与旧行值原样保留（只加列，不改写）。
    exec_on_platform_db(path_,
                        "CREATE TABLE data_import_batches ("
                        "batch_id INTEGER PRIMARY KEY AUTOINCREMENT, provider TEXT NOT NULL, "
                        "status TEXT NOT NULL, mode TEXT NOT NULL, request_json TEXT NOT NULL, "
                        "summary_json TEXT, failure_json TEXT, created_at TEXT NOT NULL, "
                        "updated_at TEXT NOT NULL, committed_at TEXT, skipped_json TEXT)");
    exec_on_platform_db(path_,
                        "INSERT INTO data_import_batches "
                        "(provider, status, mode, request_json, created_at, updated_at, "
                        "skipped_json) "
                        "VALUES ('gm', 'ready', 'fill_gaps', '{}', '2026-12-12T00:00:00Z', "
                        "'2026-12-12T00:00:05Z', '{\"virtual_contract\":659}')");

    dztrader::marketstore::test::SqliteDb db(path_);
    ASSERT_TRUE(db.ok());
    EXPECT_EQ(migrate_import_batch_schema(db.get()), "");
    // 迁移幂等：第二次调用不再 ALTER、也不报错。
    EXPECT_EQ(migrate_import_batch_schema(db.get()), "");

    sqlite3_stmt* stmt = nullptr;
    ASSERT_EQ(
        sqlite3_prepare_v2(db.get(), "PRAGMA table_info(data_import_batches)", -1, &stmt, nullptr),
        SQLITE_OK);
    std::vector<std::string> columns;
    bool owner_nullable = false;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
        const std::string column_name = name != nullptr ? name : "";
        columns.push_back(column_name);
        if (column_name == "created_by") {
            owner_nullable = sqlite3_column_int(stmt, 3) == 0;
        }
    }
    sqlite3_finalize(stmt);
    ASSERT_EQ(columns.size(), 12U);
    EXPECT_EQ(columns[10], "skipped_json");  // 新列只追加在末尾，不重排既有列
    EXPECT_EQ(columns.back(), "created_by");
    EXPECT_TRUE(owner_nullable);
    // 旧行未被清空 / 改写：行数、既有列值（含 #857 的跳过统计）都保持原样。
    EXPECT_EQ(marketstore::test::query_count(db.get(), "SELECT COUNT(*) FROM data_import_batches"),
              1);
    EXPECT_EQ(
        marketstore::test::query_scalar(db.get(),
                                        "SELECT provider || '/' || status || '/' || skipped_json "
                                        "FROM data_import_batches")
            .text,
        "gm/ready/{\"virtual_contract\":659}");
    EXPECT_EQ(marketstore::test::query_scalar(
                  db.get(), "SELECT COALESCE(created_by, '<null>') FROM data_import_batches")
                  .text,
              "<null>");
}

TEST_F(ImportStagingSchemaTest, MigrationFailsLoudlyOnUnreadableTableOrMissingRequiredColumn) {
    // 空连接 / 读不到表：迁移不得静默 no-op（否则后续批次读写落到 no such column）。
    EXPECT_FALSE(migrate_import_batch_schema(nullptr).empty());

    // 缺**不可空**列（provider）无法用 ALTER TABLE 安全补齐（需要 DEFAULT）：返回差异描述，
    // 由调用方明确失败，而不是继续跑在一个形态不符的库上。
    exec_on_platform_db(path_,
                        "CREATE TABLE data_import_batches ("
                        "batch_id INTEGER PRIMARY KEY AUTOINCREMENT, status TEXT NOT NULL, "
                        "mode TEXT NOT NULL, request_json TEXT NOT NULL, created_at TEXT NOT NULL, "
                        "updated_at TEXT NOT NULL)");
    dztrader::marketstore::test::SqliteDb db(path_);
    ASSERT_TRUE(db.ok());
    const std::string mismatch = migrate_import_batch_schema(db.get());
    EXPECT_FALSE(mismatch.empty());
    EXPECT_NE(mismatch.find("column=\"provider\""), std::string::npos) << mismatch;
}

TEST_F(ImportStagingSchemaTest, StagingColumnsAreMechanicallyDerivedFromInstruments) {
    const dbschema::TableSchema& instruments = instruments_schema();
    const dbschema::TableSchema& staging = instrument_import_staging_schema();
    EXPECT_EQ(std::string(staging.name), "data_import_staging");
    ASSERT_EQ(staging.columns.size(), instruments.columns.size() + 1);
    // 第一列是批次键，其余逐列 = 合约表声明（名称 / 类型 / 列序 / 主键标记）
    EXPECT_EQ(staging.columns[0].name, "batch_id");
    EXPECT_TRUE(staging.columns[0].primary_key);
    for (std::size_t i = 0; i < instruments.columns.size(); ++i) {
        const dbschema::ColumnSchema& source = instruments.columns[i];
        const dbschema::ColumnSchema& derived = staging.columns[i + 1];
        EXPECT_EQ(derived.name, source.name) << "column index " << i;
        EXPECT_EQ(derived.type, source.type) << "column index " << i;
        EXPECT_EQ(derived.primary_key, source.primary_key) << "column index " << i;
        // 只有主键列保持 NOT NULL：提供商可以缺任意非键字段（缺失表达为 NULL）
        EXPECT_EQ(derived.not_null, source.primary_key) << "column index " << i;
        // DEFAULT 不派生（updated_at 的 DEFAULT 只属于合约表）
        EXPECT_TRUE(derived.default_sql.empty()) << "column index " << i;
    }
    // 复合主键 =（batch_id, instrument_id）
    const std::span<const std::string_view> key = dbschema::business_key_columns(staging);
    ASSERT_EQ(key.size(), 2u);
    EXPECT_EQ(key[0], "batch_id");
    EXPECT_EQ(key[1], "instrument_id");
    EXPECT_TRUE(find_import_staging_derivation_mismatch().empty());
}

// ============================================================================
// 声明的真实库形态
// ============================================================================

TEST_F(ImportStagingSchemaTest, DeclaredSchemaCreatesAndMatchesPhysicalTable) {
    ASSERT_TRUE(create_import_tables());
    // 物理列序 = 声明序（含派生列）
    std::vector<std::string> expected = {"batch_id"};
    for (const dbschema::ColumnSchema& column : instruments_schema().columns) {
        expected.emplace_back(column.name);
    }
    EXPECT_EQ(staging_columns(), expected);

    dztrader::marketstore::test::SqliteDb db(path_);
    ASSERT_TRUE(db.ok());
    EXPECT_EQ(find_import_staging_schema_mismatch(db.get()), "");
    EXPECT_NO_THROW(assert_import_staging_schema(db.get()));
}

TEST_F(ImportStagingSchemaTest, StagingPrimaryKeyIsCompositeBatchAndInstrument) {
    ASSERT_TRUE(create_import_tables());
    dztrader::marketstore::test::SqliteDb db(path_);
    ASSERT_TRUE(db.ok());
    // 物理库主键序 = 声明序：(batch_id, instrument_id)
    sqlite3_stmt* stmt = nullptr;
    ASSERT_EQ(
        sqlite3_prepare_v2(db.get(), "PRAGMA table_info(data_import_staging)", -1, &stmt, nullptr),
        SQLITE_OK);
    std::vector<std::string> primary_keys;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        if (sqlite3_column_int(stmt, 5) > 0) {
            const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
            primary_keys.emplace_back(name != nullptr ? name : "");
        }
    }
    sqlite3_finalize(stmt);
    ASSERT_EQ(primary_keys.size(), 2u);
    EXPECT_EQ(primary_keys[0], "batch_id");
    EXPECT_EQ(primary_keys[1], "instrument_id");
}

// ============================================================================
// 漂移明确失败（启动断言）
// ============================================================================

/// 建一张「漂移」的暂存表：statement 定义与声明的差异由具体用例给
void exec_on_platform_db(const std::filesystem::path& path, const std::string& sql) {
    dztrader::marketstore::test::SqliteDb db(path);
    ASSERT_TRUE(db.ok());
    ASSERT_EQ(dztrader::marketstore::test::exec_sql(db.get(), sql), SQLITE_OK);
}

TEST_F(ImportStagingSchemaTest, MissingColumnFailsStartupAssertion) {
    // 旧版暂存表缺合约表列（模拟合约表将来加列后已部署库的漂移）
    exec_on_platform_db(path_,
                        "CREATE TABLE data_import_staging ("
                        "batch_id INTEGER NOT NULL, instrument_id TEXT NOT NULL)");
    dztrader::marketstore::test::SqliteDb db(path_);
    ASSERT_TRUE(db.ok());
    const std::string mismatch = find_import_staging_schema_mismatch(db.get());
    EXPECT_FALSE(mismatch.empty());
    EXPECT_NE(mismatch.find("expected_columns=16"), std::string::npos) << mismatch;
    EXPECT_THROW(assert_import_staging_schema(db.get()), std::runtime_error);
}

TEST_F(ImportStagingSchemaTest, ExtraColumnFailsStartupAssertion) {
    ASSERT_TRUE(create_import_tables());
    exec_on_platform_db(path_, "ALTER TABLE data_import_staging ADD COLUMN legacy TEXT");
    dztrader::marketstore::test::SqliteDb db(path_);
    ASSERT_TRUE(db.ok());
    EXPECT_FALSE(find_import_staging_schema_mismatch(db.get()).empty());
    EXPECT_THROW(assert_import_staging_schema(db.get()), std::runtime_error);
}

TEST_F(ImportStagingSchemaTest, WrongColumnTypeFailsStartupAssertion) {
    // 列名 / 列数 / 列序都与派生声明一致，只有 `contract_size` 的声明类型被改坏：
    // 断言必须命中「类型不符」这一支（而不是笼统的列数不符），否则类型漂移会被静默放过。
    const dbschema::TableSchema& declared = instrument_import_staging_schema();
    std::string ddl = "CREATE TABLE data_import_staging (";
    for (std::size_t i = 0; i < declared.columns.size(); ++i) {
        if (i > 0) {
            ddl += ", ";
        }
        const dbschema::ColumnSchema& column = declared.columns[i];
        const char* type = "TEXT";
        if (column.type == dbschema::ColumnType::Real) {
            type = "REAL";
        } else if (column.type == dbschema::ColumnType::Integer) {
            type = "INTEGER";
        }
        if (column.name == "contract_size") {
            type = "TEXT";  // 注入类型漂移
        }
        ddl += std::string(column.name) + " " + type;
        if (column.not_null) {
            ddl += " NOT NULL";
        }
    }
    // 复合主键只能表级声明（与生产 DDL 同形）
    ddl += ", PRIMARY KEY (batch_id, instrument_id))";
    exec_on_platform_db(path_, ddl);

    dztrader::marketstore::test::SqliteDb db(path_);
    ASSERT_TRUE(db.ok());
    const std::string mismatch = find_import_staging_schema_mismatch(db.get());
    EXPECT_NE(mismatch.find("column=\"contract_size\""), std::string::npos) << mismatch;
    EXPECT_NE(mismatch.find("type expected=\"REAL\" actual=\"TEXT\""), std::string::npos)
        << mismatch;
    EXPECT_THROW(assert_import_staging_schema(db.get()), std::runtime_error);
}

TEST_F(ImportStagingSchemaTest, RebuiltTableWithoutConstraintsFailsStartupAssertion) {
    ASSERT_TRUE(create_import_tables());
    // 模拟「半迁移」形态：表被重建过，约束（主键 / NOT NULL）全丢——列名还在，但物理约束
    // 与声明不同。启动断言必须抓到并失败，不能因为「列名看起来对」而静默继续。
    exec_on_platform_db(path_, "ALTER TABLE data_import_staging RENAME TO staging_old");
    exec_on_platform_db(path_, "CREATE TABLE data_import_staging AS SELECT * FROM staging_old");
    dztrader::marketstore::test::SqliteDb db(path_);
    ASSERT_TRUE(db.ok());
    EXPECT_FALSE(find_import_staging_schema_mismatch(db.get()).empty());
    EXPECT_THROW(assert_import_staging_schema(db.get()), std::runtime_error);
}

}  // namespace
}  // namespace dztrader::marketstore
