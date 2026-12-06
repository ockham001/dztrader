#include "td_schema.h"

#include <deque>
#include <string>
#include <string_view>
#include <vector>

#include <dztrader/core/exception.h>
#include <dztrader/error.h>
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

ValueType to_db_type(tdstore::ColumnType type) {
    switch (type) {
        case tdstore::ColumnType::Integer:
            return ValueType::Int64;
        case tdstore::ColumnType::Real:
            return ValueType::Float64;
        case tdstore::ColumnType::Text:
            return ValueType::String;
    }
    return ValueType::String;
}

/// 单表声明 -> `ResourceSchema` 投影（列/索引名 intern 到 storage，不复制列清单）。
void append_projection(ProjectionStorage& out, const tdstore::TableSchema& table) {
    ResourceSchema projected;
    projected.name = intern(out, table.name);
    projected.fields.reserve(table.columns.size());
    for (const tdstore::ColumnSchema& column : table.columns) {
        projected.fields.push_back(FieldSchema{
            .name = intern(out, column.name),
            .type = to_db_type(column.type),
            .nullable = !column.not_null,
            .primary_key = column.primary_key,
            .auto_increment = false,
        });
    }
    projected.indexes.reserve(table.indexes.size());
    for (const tdstore::IndexSchema& index : table.indexes) {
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
    for (const tdstore::TableSchema& table : tdstore::tables()) {
        append_projection(out, table);
    }
    return out;
}

/// 行情域投影（**临时桥 #645**）：`instruments` 已不属于 `tdstore::tables()`（trade.db 降表），
/// 物理落点是 `market.db`；但声明仍留在 tdstore、行情域的句柄能力（#647）与声明归属切换
/// （#646）都还没落地，本层先单独投影这一张表给行情库只读连接当白名单。
/// #646 把声明迁入 `marketstore` 后改为投影那边的声明，届时本函数的来源随之切换。
ProjectionStorage build_instruments_storage() {
    ProjectionStorage out;
    append_projection(out, tdstore::instruments_schema());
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

/// 按表名找一个 `tdstore` 声明：交易表走 `tables()`，合约表走独立的 `instruments_schema()`
/// （临时桥，见 `build_instruments_storage`）。找不到返回 nullptr。
const tdstore::TableSchema* find_declared_table(std::string_view table) {
    for (const tdstore::TableSchema& declared : tdstore::tables()) {
        if (declared.name == table) {
            return &declared;
        }
    }
    if (tdstore::instruments_schema().name == table) {
        return &tdstore::instruments_schema();
    }
    return nullptr;
}

}  // namespace

std::span<const ResourceSchema> td_schemas() { return trade_storage().schemas; }

std::span<const ResourceSchema> market_schemas() { return instruments_storage().schemas; }

const ResourceSchema& td_instruments_schema() {
    // **按名查**，不依赖投影容器的序（#640 的坑：末项/首项位置耦合会在投影集变化时静默
    // 取错表）。当前行情域投影只有 `instruments` 一张，但取值方式保持与表集无关。
    const std::string_view name = tdstore::instruments_schema().name;
    for (const ResourceSchema& schema : instruments_storage().schemas) {
        if (schema.name == name) {
            return schema;
        }
    }
    throw Exception(DZ_EC_INTERNAL, "instruments schema projection not found | table={}", name);
}

std::vector<std::string> strategy_visible_column_names(std::string_view table) {
    const tdstore::TableSchema* declared = find_declared_table(table);
    if (declared == nullptr) {
        throw Exception(DZ_EC_INVALID_PARAM, "unknown table: table={}", table);
    }
    std::vector<std::string> names;
    for (const tdstore::ColumnSchema& column : tdstore::strategy_visible_columns(*declared)) {
        names.emplace_back(column.name);
    }
    return names;
}

}  // namespace dztrader::db
