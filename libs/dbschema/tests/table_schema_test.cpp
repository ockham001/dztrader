/**
 * @file table_schema_test.cpp
 * @brief 通用表声明 → DDL / 可见列 / 业务键 / upsert SQL 的机械生成（`dzdbschema` 自身用例）
 *
 * 这里只放**合成声明**上的单元断言：通用生成器的每个分支（单列主键内联、多列主键表级约束、
 * DEFAULT、唯一索引、表达式索引、内部列前缀、三种业务键形态、无键/全键 upsert 退化）各一条。
 * 真实表声明的「声明 ↔ 真实库形态」一致性由两个消费方（`dztdstore` / `dzmarketstore`）的
 * schema 用例各自覆盖——本文件不复制任何具体库的列清单。
 */
#include <gtest/gtest.h>

#include <array>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <dztrader/dbschema/table_schema.h>

namespace dztrader::dbschema {
namespace {

using ColumnArray = std::array<ColumnSchema, 4>;
using IndexArray = std::array<IndexSchema, 2>;
using ExpressionIndexArray = std::array<ExpressionIndexSchema, 1>;

/// 合成表：单列主键 + 三种列类型 + 两个非唯一索引（外加一个 DEFAULT 表达式列）
constexpr ColumnArray kSingleKeyColumns = {{
    {"id", ColumnType::Integer, true, true, ""},
    {"name", ColumnType::Text, false, false, ""},
    {"price", ColumnType::Real, false, false, "0"},
    {"seq", ColumnType::Integer, true, false, ""},
}};
constexpr std::string_view kSingleKeyId[] = {"id"};
constexpr std::string_view kSingleKeySeq[] = {"seq"};
constexpr IndexArray kSingleKeyIndexes = {{
    {"idx_id_seq", std::span<const std::string_view>(kSingleKeySeq), false},
    {"uq_id_name", std::span<const std::string_view>(kSingleKeyId), true},
}};
constexpr ExpressionIndexArray kSingleKeyExpressionIndexes = {{
    {"idx_sort",
     "CREATE INDEX IF NOT EXISTS idx_sort ON single_key (((seq + 21600) % 86400) DESC)"},
}};
constexpr TableSchema kSingleKeyTable = {
    .name = "single_key",
    .columns = std::span<const ColumnSchema>(kSingleKeyColumns),
    .indexes = std::span<const IndexSchema>(kSingleKeyIndexes),
    .expression_indexes = std::span<const ExpressionIndexSchema>(kSingleKeyExpressionIndexes),
};

/// 合成表：两列主键（表级 PRIMARY KEY 约束）+ 一行平台内部列（表尾）
constexpr std::array<ColumnSchema, 3> kMultiKeyColumns = {{
    {"account_id", ColumnType::Text, true, true, ""},
    {"date", ColumnType::Text, true, true, ""},
    {"gateway", ColumnType::Text, true, false, "", true},
}};
constexpr std::array<IndexSchema, 0> kNoIndexes = {};
constexpr TableSchema kMultiKeyTable = {
    .name = "multi_key",
    .columns = std::span<const ColumnSchema>(kMultiKeyColumns),
    .indexes = std::span<const IndexSchema>(kNoIndexes),
    .expression_indexes = {},
};

/// 合成表：无业务键（无 PK / 无唯一索引）
constexpr std::array<ColumnSchema, 2> kNoKeyColumns = {{
    {"a", ColumnType::Text, false, false, ""},
    {"b", ColumnType::Integer, false, false, ""},
}};
constexpr TableSchema kNoKeyTable = {
    .name = "no_key",
    .columns = std::span<const ColumnSchema>(kNoKeyColumns),
    .indexes = std::span<const IndexSchema>(kNoIndexes),
    .expression_indexes = {},
};

TEST(TableSchemaTest, BuildTableDdlInlinesSingleColumnPrimaryKey) {
    const std::string ddl = build_table_ddl(kSingleKeyTable);
    EXPECT_NE(ddl.find("CREATE TABLE IF NOT EXISTS single_key ("), std::string::npos);
    // 单列主键内联到列定义（而不是表级 PRIMARY KEY 约束）
    EXPECT_NE(ddl.find("id INTEGER PRIMARY KEY NOT NULL"), std::string::npos) << ddl;
    EXPECT_EQ(ddl.find("PRIMARY KEY ("), std::string::npos) << ddl;
    // 三种列类型各自落成 SQLite 类型；DEFAULT 原文保留
    EXPECT_NE(ddl.find("name TEXT"), std::string::npos) << ddl;
    EXPECT_NE(ddl.find("price REAL DEFAULT 0"), std::string::npos) << ddl;
    EXPECT_NE(ddl.find("seq INTEGER NOT NULL"), std::string::npos) << ddl;
    // 索引：非唯一 / 唯一 / 表达式索引都由声明生成，且幂等
    EXPECT_NE(ddl.find("CREATE INDEX IF NOT EXISTS idx_id_seq ON single_key (seq);"),
              std::string::npos)
        << ddl;
    EXPECT_NE(ddl.find("CREATE UNIQUE INDEX IF NOT EXISTS uq_id_name ON single_key (id);"),
              std::string::npos)
        << ddl;
    EXPECT_NE(ddl.find("CREATE INDEX IF NOT EXISTS idx_sort ON single_key ("), std::string::npos)
        << ddl;
}

TEST(TableSchemaTest, BuildTableDdlUsesTableLevelPrimaryKeyForMultiColumnKey) {
    const std::string ddl = build_table_ddl(kMultiKeyTable);
    EXPECT_NE(ddl.find("PRIMARY KEY (account_id, date)"), std::string::npos) << ddl;
    // 多列主键不内联到列定义
    EXPECT_EQ(ddl.find("account_id TEXT PRIMARY KEY"), std::string::npos) << ddl;
    EXPECT_NE(ddl.find("gateway TEXT NOT NULL"), std::string::npos) << ddl;
}

TEST(TableSchemaTest, BuildSchemaDdlConcatenatesTablesInDeclarationOrder) {
    const std::array<TableSchema, 2> tables = {kSingleKeyTable, kMultiKeyTable};
    const std::string ddl = build_schema_ddl(tables);
    const size_t first = ddl.find("CREATE TABLE IF NOT EXISTS single_key");
    const size_t second = ddl.find("CREATE TABLE IF NOT EXISTS multi_key");
    ASSERT_NE(first, std::string::npos);
    ASSERT_NE(second, std::string::npos);
    EXPECT_LT(first, second) << "tables must be emitted in declaration order";
}

TEST(TableSchemaTest, StrategyVisibleColumnsAreTheDeclarationPrefix) {
    // multi_key 的第三列是平台内部列 -> 可见列 = 前两列（span 指向声明本身）
    const std::span<const ColumnSchema> visible = strategy_visible_columns(kMultiKeyTable);
    ASSERT_EQ(visible.size(), 2u);
    EXPECT_EQ(visible[0].name, "account_id");
    EXPECT_EQ(visible[1].name, "date");
    // 单列主键表没有内部列 -> 全部可见
    EXPECT_EQ(strategy_visible_columns(kSingleKeyTable).size(), kSingleKeyColumns.size());
}

TEST(TableSchemaTest, InternalColumnBeforeVisibleColumnThrows) {
    // 内部列夹在可见列中间：可见列不再是前缀，必须显式失败（而不是静默错投影）
    const std::array<ColumnSchema, 2> kBadColumns = {{
        {"gateway", ColumnType::Text, true, false, "", true},
        {"visible", ColumnType::Text, false, false, ""},
    }};
    const TableSchema bad = {
        .name = "bad",
        .columns = std::span<const ColumnSchema>(kBadColumns),
        .indexes = std::span<const IndexSchema>(kNoIndexes),
        .expression_indexes = {},
    };
    EXPECT_THROW((void)strategy_visible_columns(bad), std::logic_error);
}

TEST(TableSchemaTest, BusinessKeyPrefersColumnPrimaryKeyAndFallsBackToUniqueIndex) {
    {
        const std::span<const std::string_view> key = business_key_columns(kSingleKeyTable);
        ASSERT_EQ(key.size(), 1u);
        EXPECT_EQ(key[0], "id");
    }
    {
        // 多列主键：按列声明序
        const std::span<const std::string_view> key = business_key_columns(kMultiKeyTable);
        ASSERT_EQ(key.size(), 2u);
        EXPECT_EQ(key[0], "account_id");
        EXPECT_EQ(key[1], "date");
    }
    {
        // 无列级 PK：回落到唯一索引列
        const std::string_view kUniqueKey[] = {"b"};
        const std::array<IndexSchema, 1> index_array = {{
            {"uq_b", std::span<const std::string_view>(kUniqueKey), true},
        }};
        const TableSchema unique_key_table = {
            .name = "unique_key",
            .columns = std::span<const ColumnSchema>(kNoKeyColumns),
            .indexes = std::span<const IndexSchema>(index_array),
            .expression_indexes = {},
        };
        const std::span<const std::string_view> key = business_key_columns(unique_key_table);
        ASSERT_EQ(key.size(), 1u);
        EXPECT_EQ(key[0], "b");
    }
    EXPECT_TRUE(business_key_columns(kNoKeyTable).empty());
}

TEST(TableSchemaTest, BuildUpsertSqlWithoutBusinessKeyIsPlainInsert) {
    EXPECT_EQ(build_upsert_sql(kNoKeyTable),
              "INSERT INTO \"no_key\" (\"a\", \"b\") VALUES (:a, :b)");
}

TEST(TableSchemaTest, BuildUpsertSqlUsesConflictTargetAndUpdatesNonKeyColumns) {
    const std::string sql = build_upsert_sql(kSingleKeyTable);
    EXPECT_EQ(sql,
              "INSERT INTO \"single_key\" (\"id\", \"name\", \"price\", \"seq\") VALUES "
              "(:id, :name, :price, :seq) ON CONFLICT (\"id\") DO UPDATE SET "
              "\"name\"=excluded.\"name\", \"price\"=excluded.\"price\", "
              "\"seq\"=excluded.\"seq\"");
}

TEST(TableSchemaTest, BuildUpsertSqlWithAllColumnsAsKeyUsesDoNothing) {
    const std::array<ColumnSchema, 2> kAllKeyColumns = {{
        {"k1", ColumnType::Text, false, true, ""},
        {"k2", ColumnType::Integer, false, true, ""},
    }};
    const TableSchema all_key = {
        .name = "all_key",
        .columns = std::span<const ColumnSchema>(kAllKeyColumns),
        .indexes = std::span<const IndexSchema>(kNoIndexes),
        .expression_indexes = {},
    };
    EXPECT_EQ(build_upsert_sql(all_key),
              "INSERT INTO \"all_key\" (\"k1\", \"k2\") VALUES (:k1, :k2) "
              "ON CONFLICT (\"k1\", \"k2\") DO NOTHING");
}

}  // namespace
}  // namespace dztrader::dbschema
