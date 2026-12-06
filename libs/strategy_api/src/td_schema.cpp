#include "td_schema.h"

#include <deque>
#include <string>
#include <string_view>
#include <vector>

#include <dztrader/core/exception.h>
#include <dztrader/dbschema/table_schema.h>
#include <dztrader/error.h>
#include <dztrader/marketstore/instrument_schema.h>
#include <dztrader/tdstore/schema_catalog.h>

namespace dztrader::db {

namespace {

/// 投影的稳定存储：string_view 指向 deque 元素（push_back 不失效既有引用）。
struct ProjectionStorage {
    std::deque<std::string> strings;
    std::vector<ResourceSchema> schemas;
};

std::string_view intern(ProjectionStorage& storage, std::string_view text) {
    storage.strings.emplace_back(text);
    return storage.strings.back();
}

ValueType to_db_type(dbschema::ColumnType type) {
    switch (type) {
        case dbschema::ColumnType::Integer:
            return ValueType::Int64;
        case dbschema::ColumnType::Real:
            return ValueType::Float64;
        case dbschema::ColumnType::Text:
            return ValueType::String;
    }
    return ValueType::String;
}

/// 单表声明 -> `ResourceSchema` 投影（列/索引名 intern 到 storage，不复制列清单）。
void append_projection(ProjectionStorage& out, const dbschema::TableSchema& table) {
    ResourceSchema projected;
    projected.name = intern(out, table.name);
    projected.fields.reserve(table.columns.size());
    for (const dbschema::ColumnSchema& column : table.columns) {
        projected.fields.push_back(FieldSchema{
            .name = intern(out, column.name),
            .type = to_db_type(column.type),
            .nullable = !column.not_null,
            .primary_key = column.primary_key,
            .auto_increment = false,
        });
    }
    projected.indexes.reserve(table.indexes.size());
    for (const dbschema::IndexSchema& index : table.indexes) {
        IndexSchema projected_index;
        projected_index.name = intern(out, index.name);
        projected_index.unique = index.unique;
        projected_index.fields.reserve(index.columns.size());
        for (const std::string_view column : index.columns) {
            projected_index.fields.push_back(intern(out, column));
        }
        projected.indexes.push_back(std::move(projected_index));
    }
    out.schemas.push_back(std::move(projected));
}

/// 交易域投影：`tdstore::tables()`（四张交易表；ADR 0073 决策 8 / #645）
ProjectionStorage build_trade_storage() {
    ProjectionStorage out;
    for (const dbschema::TableSchema& table : tdstore::tables()) {
        append_projection(out, table);
    }
    return out;
}

/// 行情域投影：`marketstore::instruments_schema()`（合约字典；#646 起声明归属行情存储层）。
/// 行情库的 schema 真相源在 `libs/marketstore`，本层只做机械投影（ADR 0074 决策 2）。
ProjectionStorage build_instruments_storage() {
    ProjectionStorage out;
    append_projection(out, marketstore::instruments_schema());
    return out;
}

const ProjectionStorage& trade_storage() {
    static const ProjectionStorage kStorage = build_trade_storage();
    return kStorage;
}

const ProjectionStorage& instruments_storage() {
    static const ProjectionStorage kStorage = build_instruments_storage();
    return kStorage;
}

/// 按表名找一个声明：交易表走 `tdstore::tables()`，合约表走 `marketstore::instruments_schema()`
/// （两个库各一份真相源）。找不到返回 nullptr。
const dbschema::TableSchema* find_declared_table(std::string_view table) {
    for (const dbschema::TableSchema& declared : tdstore::tables()) {
        if (declared.name == table) {
            return &declared;
        }
    }
    if (marketstore::instruments_schema().name == table) {
        return &marketstore::instruments_schema();
    }
    return nullptr;
}

}  // namespace

std::span<const ResourceSchema> td_schemas() { return trade_storage().schemas; }

std::span<const ResourceSchema> market_schemas() { return instruments_storage().schemas; }

const ResourceSchema& td_instruments_schema() {
    // **按名查**，不依赖投影容器的序（#640 的坑：末项/首项位置耦合会在投影集变化时静默
    // 取错表）。当前行情域投影只有 `instruments` 一张，但取值方式保持与表集无关。
    const std::string_view name = marketstore::instruments_schema().name;
    for (const ResourceSchema& schema : instruments_storage().schemas) {
        if (schema.name == name) {
            return schema;
        }
    }
    throw Exception(DZ_EC_INTERNAL, "instruments schema projection not found | table={}", name);
}

std::vector<std::string> strategy_visible_column_names(std::string_view table) {
    const dbschema::TableSchema* declared = find_declared_table(table);
    if (declared == nullptr) {
        throw Exception(DZ_EC_INVALID_PARAM, "unknown table: table={}", table);
    }
    std::vector<std::string> names;
    for (const dbschema::ColumnSchema& column : dbschema::strategy_visible_columns(*declared)) {
        names.emplace_back(column.name);
    }
    return names;
}

}  // namespace dztrader::db
