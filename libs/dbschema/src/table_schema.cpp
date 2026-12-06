/**
 * @file table_schema.cpp
 * @brief 表声明的 DDL / upsert SQL 机械生成实现（通用基础设施，零第三方依赖）
 */
#include <dztrader/dbschema/table_schema.h>

#include <algorithm>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dztrader::dbschema {

namespace {

std::string_view column_type_sql(ColumnType type) {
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

/// 建表 DDL：单列主键内联，多列主键用表级 PRIMARY KEY 约束
std::string build_create_table(const TableSchema& table) {
    std::vector<std::string_view> primary_keys;
    for (const ColumnSchema& column : table.columns) {
        if (column.primary_key) {
            primary_keys.push_back(column.name);
        }
    }
    const bool inline_primary_key = primary_keys.size() == 1;

    std::string sql = "CREATE TABLE IF NOT EXISTS ";
    sql += table.name;
    sql += " (";
    bool first = true;
    for (const ColumnSchema& column : table.columns) {
        if (!first) {
            sql += ",";
        }
        first = false;
        sql += "\n    ";
        sql += column.name;
        sql += " ";
        sql += column_type_sql(column.type);
        if (inline_primary_key && column.primary_key) {
            sql += " PRIMARY KEY";
            if (column.not_null) {
                sql += " NOT NULL";
            }
        } else if (column.not_null) {
            sql += " NOT NULL";
        }
        if (!column.default_sql.empty()) {
            sql += " DEFAULT ";
            sql += column.default_sql;
        }
    }
    if (!inline_primary_key && !primary_keys.empty()) {
        sql += ",\n    PRIMARY KEY (";
        for (size_t i = 0; i < primary_keys.size(); ++i) {
            if (i > 0) {
                sql += ", ";
            }
            sql += primary_keys[i];
        }
        sql += ")";
    }
    sql += "\n)";
    return sql;
}

std::string build_create_index(const TableSchema& table, const IndexSchema& index) {
    std::string sql = "CREATE ";
    if (index.unique) {
        sql += "UNIQUE ";
    }
    sql += "INDEX IF NOT EXISTS ";
    sql += index.name;
    sql += " ON ";
    sql += table.name;
    sql += " (";
    for (size_t i = 0; i < index.columns.size(); ++i) {
        if (i > 0) {
            sql += ", ";
        }
        sql += index.columns[i];
    }
    sql += ")";
    return sql;
}

/// 双引号标识符：表名/列名均为声明内的简单标识符，无需转义内部引号。
std::string quote_identifier(std::string_view identifier) {
    std::string quoted = "\"";
    quoted += identifier;
    quoted += "\"";
    return quoted;
}

/// 列级 PRIMARY KEY 的键列（列声明不保证键列连续，需物化为可 span 的列名序列）。
/// 进程内静态缓存：每张表只物化一次、此后只读，返回的 span 在进程生命周期内有效；
/// mutex 只保护首次插入（并发首次调用的 map 写入安全，之后无写）。
std::span<const std::string_view> column_primary_key_columns(const TableSchema& table) {
    using ColumnNames = std::vector<std::string_view>;
    static std::mutex mutex;
    static std::unordered_map<std::string_view, ColumnNames> cache;
    const std::lock_guard<std::mutex> lock(mutex);
    auto it = cache.find(table.name);
    if (it == cache.end()) {
        ColumnNames columns;
        for (const ColumnSchema& column : table.columns) {
            if (column.primary_key) {
                columns.push_back(column.name);
            }
        }
        it = cache.emplace(table.name, std::move(columns)).first;
    }
    return it->second;
}

bool is_key_column(std::span<const std::string_view> key_columns, std::string_view column) {
    return std::find(key_columns.begin(), key_columns.end(), column) != key_columns.end();
}

}  // namespace

std::string build_table_ddl(const TableSchema& table) {
    std::string ddl;
    ddl += build_create_table(table);
    ddl += ";\n";
    for (const IndexSchema& index : table.indexes) {
        ddl += build_create_index(table, index);
        ddl += ";\n";
    }
    for (const ExpressionIndexSchema& index : table.expression_indexes) {
        ddl += index.sql;
        ddl += ";\n";
    }
    return ddl;
}

std::string build_schema_ddl(std::span<const TableSchema> tables) {
    std::string ddl;
    for (const TableSchema& table : tables) {
        ddl += build_table_ddl(table);
    }
    return ddl;
}

std::span<const ColumnSchema> strategy_visible_columns(const TableSchema& table) {
    // 可见列必须是声明序的一段**前缀**（内部列都在表尾）。这样返回值直接指向声明本身
    // （span 元素连续存放，不复制、不另立清单）；违反时显式失败而不是静默错投影。
    size_t visible = 0;
    while (visible < table.columns.size() && !table.columns[visible].platform_internal) {
        ++visible;
    }
    for (size_t i = visible; i < table.columns.size(); ++i) {
        if (!table.columns[i].platform_internal) {
            throw std::logic_error(
                "platform-internal columns must be declared last in table.columns");
        }
    }
    return table.columns.first(visible);
}

std::span<const std::string_view> business_key_columns(const TableSchema& table) {
    // 列级 PRIMARY KEY 优先（按列声明序）：多列主键的列名不连续，走物化缓存
    for (const ColumnSchema& column : table.columns) {
        if (column.primary_key) {
            return column_primary_key_columns(table);
        }
    }
    // 否则取唯一索引列（按索引声明序；当前每表至多一个业务键）
    for (const IndexSchema& index : table.indexes) {
        if (index.unique) {
            return index.columns;
        }
    }
    return {};
}

std::string build_upsert_sql(const TableSchema& table) {
    const std::span<const std::string_view> key_columns = business_key_columns(table);

    // INSERT INTO "t" ("col", ...) VALUES (:col, ...)
    std::string sql = "INSERT INTO ";
    sql += quote_identifier(table.name);
    sql += " (";
    for (size_t i = 0; i < table.columns.size(); ++i) {
        if (i > 0) {
            sql += ", ";
        }
        sql += quote_identifier(table.columns[i].name);
    }
    sql += ") VALUES (";
    for (size_t i = 0; i < table.columns.size(); ++i) {
        if (i > 0) {
            sql += ", ";
        }
        sql += ":";
        sql += table.columns[i].name;
    }
    sql += ")";

    // 无业务键：退化为纯 INSERT（冲突行为交给 DDL 唯一约束）
    if (key_columns.empty()) {
        return sql;
    }

    // ON CONFLICT ("key", ...) DO UPDATE SET "col"=excluded."col", ...
    sql += " ON CONFLICT (";
    for (size_t i = 0; i < key_columns.size(); ++i) {
        if (i > 0) {
            sql += ", ";
        }
        sql += quote_identifier(key_columns[i]);
    }
    sql += ") DO ";
    if (key_columns.size() == table.columns.size()) {
        // 所有列都是业务键：没有可更新的非键列（防御分支；当前声明的表都不触发）
        sql += "NOTHING";
        return sql;
    }
    sql += "UPDATE SET ";
    bool first = true;
    for (const ColumnSchema& column : table.columns) {
        if (is_key_column(key_columns, column.name)) {
            continue;
        }
        if (!first) {
            sql += ", ";
        }
        first = false;
        sql += quote_identifier(column.name);
        sql += "=excluded.";
        sql += quote_identifier(column.name);
    }
    return sql;
}

}  // namespace dztrader::dbschema
