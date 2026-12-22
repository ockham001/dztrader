/**
 * @file data_browser_registry_test.cpp
 * @brief 可浏览表注册表（契约 rest §2.11.2）：四表顺序 / 中文标签 / deletable /
 *        empty_hint / 列元数据（列序、类型映射、业务键标记、仅 5 个日期列带 format 声明）。
 *
 * **oracle 独立性**（单元测试判据 §1.3）：本文件的期望值全部按契约 §2.11.2 与库实际列形状
 * **逐字硬编码**，不从被测实现（`marketstore` 的 `dbschema` 声明）反推。实现读声明、测试钉
 * 契约：声明新增/重排/改类型时本文件必须红，逼人确认这是不是契约变更。
 */

#include "data_browser_registry.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstddef>
#include <map>
#include <string>
#include <vector>

namespace dztrader::webui {
namespace {

/// 一列的契约期望（契约 rest §2.11.2 `columns[]` 字段；`format` 缺省 = 普通列，不带该键）。
struct ExpectedColumn {
    std::string name;
    std::string type;
    bool primary_key = false;
    bool not_null = false;
    std::string format = {};
};

/// 一张表的契约期望（顺序 = 注册序；列序 = 声明序 = DB Browser 可见列序）。
struct ExpectedTable {
    std::string name;
    std::string label;
    std::vector<ExpectedColumn> columns;
};

/// 注册表期望：四张表、固定顺序、逐列期望（含平台内部列 `gateway`）。
/// 契约 rest §2.11.2 的标签：合约信息 / 交易小节 / 小节时段 / 集合竞价。
std::vector<ExpectedTable> expected_tables() {
    return {
        {"instruments",
         "合约信息",
         {
             {"instrument_id", "text", true, true},
             {"exchange_id", "text", false, true},
             {"instrument_name", "text", false, false},
             {"product_class", "text", false, true},
             {"product_id", "text", false, false},
             {"contract_size", "real", false, true},
             {"step_size", "real", false, true},
             {"price_tick", "real", false, true},
             {"list_date", "text", false, true, "date"},
             {"last_trade_date", "text", false, true, "date"},
             {"option_type", "text", false, false},
             {"option_strike", "real", false, false},
             {"underlying_id", "text", false, false},
             {"updated_at", "text", false, true, "datetime"},
             // 平台内部列（`gateway`：ADR 0071 新增并须标 platform_internal）：与 DB
             // Browser 可见列一致，前端不得过滤
             {"gateway", "text", false, true},
         }},
        {"trading_sessions",
         "交易小节",
         {
             {"key", "text", true, true},
             {"key_type", "text", false, true},
             {"exchange_id", "text", false, false},
             {"created_at", "text", false, true, "datetime"},
             {"updated_at", "text", false, true, "datetime"},
         }},
        {"trading_session_segments",
         "小节时段",
         {
             {"key", "text", true, true},
             {"seq", "integer", true, true},
             {"begin_sec", "integer", false, true},
             {"end_sec", "integer", false, true},
         }},
        {"auction_windows",
         "集合竞价",
         {
             {"key", "text", true, true},
             {"seq", "integer", true, true},
             {"kind", "text", false, true},
             {"begin_sec", "integer", false, true},
             {"end_sec", "integer", false, true},
         }},
    };
}

TEST(DataBrowserRegistryTest, RegistersFourTablesInContractOrderWithLabels) {
    const std::span<const DataBrowserTable> tables = browsable_tables();
    const std::vector<ExpectedTable> expected = expected_tables();
    ASSERT_EQ(tables.size(), expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(tables[i].name, expected[i].name) << "table index " << i;
        EXPECT_EQ(tables[i].label, expected[i].label) << "table index " << i;
    }
}

TEST(DataBrowserRegistryTest, AllTablesDeletableAndOnlyInstrumentsHasEmptyHint) {
    for (const DataBrowserTable& table : browsable_tables()) {
        EXPECT_TRUE(table.deletable) << table.name;
    }
    const DataBrowserTable* instruments = find_browsable_table("instruments");
    ASSERT_NE(instruments, nullptr);
    // 契约 rest §2.11.2 原文：空表是「sync_instruments 未开启」而非页面故障。
    EXPECT_EQ(instruments->empty_hint,
              "合约字典为空——td 的 sync_instruments 未开启，登录后才会同步");
    for (const char* name : {"trading_sessions", "trading_session_segments", "auction_windows"}) {
        const DataBrowserTable* table = find_browsable_table(name);
        ASSERT_NE(table, nullptr) << name;
        EXPECT_TRUE(table->empty_hint.empty()) << name;
    }
}

TEST(DataBrowserRegistryTest, FindTableByNameRejectsUnknownTable) {
    for (const ExpectedTable& expected : expected_tables()) {
        const DataBrowserTable* table = find_browsable_table(expected.name);
        ASSERT_NE(table, nullptr) << expected.name;
        EXPECT_EQ(table->name, expected.name);
        ASSERT_NE(table->schema, nullptr) << expected.name;
        // 注册表名必须与声明源名一致：SQL 白名单取自声明，两处漂移会查错表。
        EXPECT_EQ(table->schema->name, expected.name);
    }
    EXPECT_EQ(find_browsable_table("trade_orders"), nullptr);
    EXPECT_EQ(find_browsable_table(""), nullptr);
}

TEST(DataBrowserRegistryTest, ColumnMetadataComesFromDeclarationsInDeclarationOrder) {
    for (const ExpectedTable& expected : expected_tables()) {
        const DataBrowserTable* table = find_browsable_table(expected.name);
        ASSERT_NE(table, nullptr) << expected.name;
        ASSERT_NE(table->schema, nullptr) << expected.name;
        ASSERT_EQ(table->schema->columns.size(), expected.columns.size()) << expected.name;
        for (std::size_t i = 0; i < expected.columns.size(); ++i) {
            const dbschema::ColumnSchema& column = table->schema->columns[i];
            EXPECT_EQ(column.name, expected.columns[i].name) << expected.name << " col " << i;
            EXPECT_EQ(is_business_key_column(*table->schema, column.name),
                      expected.columns[i].primary_key)
                << expected.name << " col " << column.name;
        }
    }
}

TEST(DataBrowserRegistryTest, ColumnTypeMappingMatchesContractVocabulary) {
    EXPECT_EQ(data_browser_column_type(dbschema::ColumnType::Integer), "integer");
    EXPECT_EQ(data_browser_column_type(dbschema::ColumnType::Real), "real");
    EXPECT_EQ(data_browser_column_type(dbschema::ColumnType::Text), "text");
}

TEST(DataBrowserRegistryTest, TablesBodyCarriesRegisteredTablesAndColumnMetadata) {
    const nlohmann::json body = data_browser_tables_body();
    // 契约 rest §2.11.2：表清单端点无 available 字段（不打开库、不降级）。
    ASSERT_TRUE(body.is_object());
    EXPECT_FALSE(body.contains("available"));
    ASSERT_TRUE(body.contains("tables"));
    ASSERT_TRUE(body["tables"].is_array());

    const std::vector<ExpectedTable> expected = expected_tables();
    ASSERT_EQ(body["tables"].size(), expected.size());
    for (std::size_t t = 0; t < expected.size(); ++t) {
        const nlohmann::json& entry = body["tables"][t];
        EXPECT_EQ(entry.value("name", ""), expected[t].name);
        EXPECT_EQ(entry.value("label", ""), expected[t].label);
        EXPECT_TRUE(entry.value("deletable", false)) << expected[t].name;
        // 本票 #734 已删除该字段：端点不得再下发该键（契约 §2.11.5 语义仍在）。
        EXPECT_FALSE(entry.contains("delete_hint")) << expected[t].name;
        // empty_hint 是可选字段：仅 instruments 需要（缺省 = 前端显示通用空态）。
        if (expected[t].name == "instruments") {
            ASSERT_TRUE(entry.contains("empty_hint"));
            EXPECT_NE(entry["empty_hint"].get<std::string>().find("sync_instruments"),
                      std::string::npos);
        } else {
            EXPECT_FALSE(entry.contains("empty_hint")) << expected[t].name;
        }

        ASSERT_TRUE(entry.contains("columns"));
        ASSERT_TRUE(entry["columns"].is_array());
        ASSERT_EQ(entry["columns"].size(), expected[t].columns.size()) << expected[t].name;
        for (std::size_t c = 0; c < expected[t].columns.size(); ++c) {
            const nlohmann::json& column = entry["columns"][c];
            const ExpectedColumn& want = expected[t].columns[c];
            EXPECT_EQ(column.value("name", ""), want.name) << expected[t].name;
            EXPECT_EQ(column.value("type", ""), want.type) << expected[t].name << want.name;
            EXPECT_EQ(column.value("primary_key", false), want.primary_key)
                << expected[t].name << want.name;
            EXPECT_EQ(column.value("not_null", false), want.not_null)
                << expected[t].name << want.name;
            // 契约 rest §2.11.2：format 仅日期列下发（date / datetime）；缺省 = 普通列，不带该键。
            if (want.format.empty()) {
                EXPECT_FALSE(column.contains("format")) << expected[t].name << want.name;
            } else {
                ASSERT_TRUE(column.contains("format")) << expected[t].name << want.name;
                EXPECT_EQ(column.value("format", ""), want.format) << expected[t].name << want.name;
            }
        }
    }
}

TEST(DataBrowserRegistryTest, TablesBodyDeclaresFormatOnlyForFiveDateColumns) {
    const nlohmann::json body = data_browser_tables_body();
    std::size_t formatted_columns = 0;
    std::map<std::string, std::string> formats;
    for (const nlohmann::json& entry : body["tables"]) {
        const std::string table = entry.value("name", "");
        for (const nlohmann::json& column : entry["columns"]) {
            if (!column.contains("format")) {
                continue;
            }
            ++formatted_columns;
            ASSERT_TRUE(column["format"].is_string()) << table << "." << column.value("name", "");
            formats[table + "." + column.value("name", "")] = column["format"].get<std::string>();
        }
    }
    // 契约 rest §2.11.2：仅这 5 列声明 format，其余列一个都不带（前端不按列名/表名硬编码）。
    EXPECT_EQ(formatted_columns, 5U) << nlohmann::json(formats).dump();
    const std::map<std::string, std::string> expected = {
        {"instruments.list_date", "date"},           {"instruments.last_trade_date", "date"},
        {"instruments.updated_at", "datetime"},      {"trading_sessions.created_at", "datetime"},
        {"trading_sessions.updated_at", "datetime"},
    };
    EXPECT_EQ(formats, expected);
}

}  // namespace
}  // namespace dztrader::webui
