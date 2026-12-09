#include "data_browser_registry.h"

#include <algorithm>
#include <array>
#include <string>
#include <utility>

#include <dztrader/marketstore/instrument_schema.h>
#include <dztrader/marketstore/trading_session_schema.h>

namespace dztrader::webui {

namespace {

using dbschema::ColumnSchema;
using dbschema::ColumnType;
using dbschema::TableSchema;

/// 四张可浏览表的注册项（顺序 = 契约 rest §2.11.2 的注册序）。
///
/// `schema` 指向 `marketstore` 的静态声明：`instruments_schema()` 返回内部 constexpr 对象、
/// `trading_session_schemas()` 返回内部静态数组的 span，元素地址在进程生命周期内有效。
std::span<const DataBrowserTable> make_browsable_tables() {
    static const std::array<DataBrowserTable, 4> kTables = [] {
        const std::span<const TableSchema> sessions = marketstore::trading_session_schemas();
        return std::array<DataBrowserTable, 4>{
            DataBrowserTable{
                .name = marketstore::kInstrumentsTable,
                .label = "合约信息",
                .deletable = true,
                // 契约 rest §2.11.5：instruments 的删除是尽力而为（td 下次全量同步会 upsert
                // 回来），不得说成永久删除；三张小节表的删除是持久的，故 delete_hint 留空
                // （§2.11.2）。
                .delete_hint = "删除为尽力而为：td 下次全量同步会把这些合约写回",
                // 契约 rest §2.11.2 原文：空表是「sync_instruments 未开启」而非页面故障。
                .empty_hint = "合约字典为空——td 的 sync_instruments 未开启，登录后才会同步",
                .schema = &marketstore::instruments_schema(),
            },
            DataBrowserTable{
                .name = sessions[0].name,
                .label = "交易小节",
                .deletable = true,
                .delete_hint = {},
                .empty_hint = {},
                .schema = &sessions[0],
            },
            DataBrowserTable{
                .name = sessions[1].name,
                .label = "小节时段",
                .deletable = true,
                .delete_hint = {},
                .empty_hint = {},
                .schema = &sessions[1],
            },
            DataBrowserTable{
                .name = sessions[2].name,
                .label = "集合竞价",
                .deletable = true,
                .delete_hint = {},
                .empty_hint = {},
                .schema = &sessions[2],
            },
        };
    }();
    return kTables;
}

}  // namespace

std::span<const DataBrowserTable> browsable_tables() { return make_browsable_tables(); }

const DataBrowserTable* find_browsable_table(std::string_view name) {
    for (const DataBrowserTable& table : browsable_tables()) {
        if (table.name == name) {
            return &table;
        }
    }
    return nullptr;
}

std::string quoted_identifier(std::string_view identifier) {
    std::string quoted;
    quoted.reserve(identifier.size() + 2);
    quoted += '"';
    quoted += identifier;
    quoted += '"';
    return quoted;
}

std::string_view data_browser_column_type(ColumnType type) {
    switch (type) {
        case ColumnType::Integer:
            return "integer";
        case ColumnType::Real:
            return "real";
        case ColumnType::Text:
            return "text";
    }
    return "text";
}

bool is_business_key_column(const TableSchema& schema, std::string_view column) {
    const std::span<const std::string_view> key_columns = dbschema::business_key_columns(schema);
    return std::find(key_columns.begin(), key_columns.end(), column) != key_columns.end();
}

nlohmann::json data_browser_tables_body() {
    nlohmann::json tables = nlohmann::json::array();
    for (const DataBrowserTable& table : browsable_tables()) {
        const TableSchema& schema = *table.schema;
        nlohmann::json columns = nlohmann::json::array();
        for (const ColumnSchema& column : schema.columns) {
            // 列元数据全部来自 dbschema 声明（含 platform_internal 列）：不反射、不抄清单。
            columns.push_back(nlohmann::json{
                {"name", std::string(column.name)},
                {"type", std::string(data_browser_column_type(column.type))},
                {"primary_key", is_business_key_column(schema, column.name)},
                {"not_null", column.not_null},
            });
        }
        nlohmann::json entry = {
            {"name", std::string(table.name)},
            {"label", std::string(table.label)},
            {"deletable", table.deletable},
            {"columns", std::move(columns)},
        };
        // delete_hint / empty_hint 都是可选字段：缺省 = 前端不展示该表专属提示 / 通用空态。
        // （契约 rest §2.11.2；`instruments` 的删除语义提示走 delete_hint，#707）
        if (!table.delete_hint.empty()) {
            entry["delete_hint"] = std::string(table.delete_hint);
        }
        if (!table.empty_hint.empty()) {
            entry["empty_hint"] = std::string(table.empty_hint);
        }
        tables.push_back(std::move(entry));
    }
    return nlohmann::json{{"tables", std::move(tables)}};
}

}  // namespace dztrader::webui
