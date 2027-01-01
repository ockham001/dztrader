/**
 * @file sql_compiler.cpp
 * @brief 方言无关 SQL 编译实现（ADR 0016 决策 5）
 *
 * 生成文本与收敛前的 sqlite_sql.cpp 逐字节一致（标识符引用符由 SqlDialect 给出）；
 * upsert 与 DDL/迁移属方言专有，留在 sqlite_sql.cpp / sqlite_migrations.cpp。
 */
#include "sql_compiler.h"

#include <string>

#include <dztrader/core/exception.h>
#include <dztrader/error_code.h>

namespace dztrader::db::internal {

namespace {

/// 白名单外的列名：编译期拒绝（与收敛前 sqlite 实现同码同文案）
const FieldSchema& require_field(const ResourceSchema& schema, std::string_view name) {
    const FieldSchema* field = find_field(schema, name);
    if (field == nullptr) {
        throw Exception(dztrader::ErrorCode::DbQueryFailed,
                        "unknown field | field={} collection={}", name, schema.name);
    }
    return *field;
}

const char* compare_operator(CompareOp op) {
    switch (op) {
        case CompareOp::Eq:
            return "=";
        case CompareOp::Ne:
            return "!=";
        case CompareOp::Gt:
            return ">";
        case CompareOp::Gte:
            return ">=";
        case CompareOp::Lt:
            return "<";
        case CompareOp::Lte:
            return "<=";
        case CompareOp::In:
            return "IN";
    }
    return "=";
}

const char* aggregate_function(AggregateOp op) {
    switch (op) {
        case AggregateOp::Count:
            return "COUNT";
        case AggregateOp::Max:
            return "MAX";
        case AggregateOp::Min:
            return "MIN";
        case AggregateOp::Sum:
            return "SUM";
        case AggregateOp::Avg:
            return "AVG";
    }
    return "COUNT";
}

std::string order_by_clause(const ResourceSchema& schema,
                            std::span<const SortSpec> sort,
                            const SqlDialect& dialect) {
    if (sort.empty()) {
        return {};
    }
    std::string clause = " ORDER BY ";
    for (size_t i = 0; i < sort.size(); ++i) {
        if (i > 0) {
            clause += ", ";
        }
        clause += quote_ident(dialect, require_field(schema, sort[i].field).name);
        clause += sort[i].order == SortOrder::Descending ? " DESC" : " ASC";
    }
    return clause;
}

}  // namespace

std::string quote_ident(const SqlDialect& dialect, std::string_view ident) {
    std::string quoted;
    quoted.reserve(ident.size() + 2);
    quoted += dialect.ident_quote;
    for (const char ch : ident) {
        quoted += ch;
        if (ch == dialect.ident_quote) {
            quoted += ch;  // SQL 标准 "" / MySQL 反引号加倍
        }
    }
    quoted += dialect.ident_quote;
    return quoted;
}

const FieldSchema* find_field(const ResourceSchema& schema, std::string_view name) {
    for (const FieldSchema& field : schema.fields) {
        if (field.name == name) {
            return &field;
        }
    }
    return nullptr;
}

CompiledFilter compile_filter(std::span<const Condition> conditions,
                              const ResourceSchema& schema,
                              const SqlDialect& dialect) {
    CompiledFilter compiled;
    for (const Condition& condition : conditions) {
        const FieldSchema& field = require_field(schema, condition.field);
        if (!compiled.where.empty()) {
            compiled.where += " AND ";
        }
        if (condition.op == CompareOp::In) {
            if (condition.values.empty()) {
                compiled.where += "0";  // 空 IN 恒假
                continue;
            }
            compiled.where += quote_ident(dialect, field.name);
            compiled.where += " IN (";
            for (size_t i = 0; i < condition.values.size(); ++i) {
                if (i > 0) {
                    compiled.where += ", ";
                }
                compiled.where += "?";
            }
            compiled.where += ")";
            for (const Value& value : condition.values) {
                compiled.params.push_back(value);
            }
            continue;
        }
        if (condition.values.empty()) {
            throw Exception(dztrader::ErrorCode::InvalidParam,
                            "filter condition missing value | field={}", condition.field);
        }
        compiled.where += quote_ident(dialect, field.name);
        compiled.where += " ";
        compiled.where += compare_operator(condition.op);
        compiled.where += " ?";
        compiled.params.push_back(condition.values.front());
    }
    return compiled;
}

std::string build_column_list(const ResourceSchema& schema, const SqlDialect& dialect) {
    std::string sql;
    for (size_t i = 0; i < schema.fields.size(); ++i) {
        if (i > 0) {
            sql += ", ";
        }
        sql += quote_ident(dialect, schema.fields[i].name);
    }
    return sql;
}

std::string build_placeholders(size_t count) {
    std::string sql;
    for (size_t i = 0; i < count; ++i) {
        if (i > 0) {
            sql += ", ";
        }
        sql += "?";
    }
    return sql;
}

std::string build_insert_sql(const ResourceSchema& schema, const SqlDialect& dialect) {
    std::string sql = "INSERT INTO ";
    sql += quote_ident(dialect, schema.name);
    sql += " (";
    sql += build_column_list(schema, dialect);
    sql += ") VALUES (";
    sql += build_placeholders(schema.fields.size());
    sql += ")";
    return sql;
}

std::string build_delete_sql(const ResourceSchema& schema,
                             const CompiledFilter& filter,
                             const SqlDialect& dialect) {
    std::string sql = "DELETE FROM ";
    sql += quote_ident(dialect, schema.name);
    if (!filter.where.empty()) {
        sql += " WHERE " + filter.where;
    }
    return sql;
}

std::string build_select_sql(const ResourceSchema& schema,
                             const CompiledFilter& filter,
                             std::span<const SortSpec> sort,
                             int64_t offset,
                             int64_t limit,
                             const SqlDialect& dialect) {
    std::string sql = "SELECT ";
    sql += build_column_list(schema, dialect);
    sql += " FROM " + quote_ident(dialect, schema.name);
    if (!filter.where.empty()) {
        sql += " WHERE " + filter.where;
    }
    sql += order_by_clause(schema, sort, dialect);
    if (limit >= 0) {
        sql += " LIMIT " + std::to_string(limit);
    }
    if (offset > 0) {
        if (limit < 0) {
            sql += " LIMIT ";
            sql += dialect.unlimited_limit;  // sqlite "-1"；mysql 无符号上界（不接受负 LIMIT）
        }
        sql += " OFFSET " + std::to_string(offset);
    }
    return sql;
}

std::string build_aggregate_sql(const ResourceSchema& schema,
                                AggregateOp op,
                                std::string_view field,
                                std::span<const std::string> group_by,
                                const CompiledFilter& filter,
                                std::span<const SortSpec> sort,
                                const SqlDialect& dialect) {
    std::string sql = "SELECT ";
    for (size_t i = 0; i < group_by.size(); ++i) {
        if (i > 0) {
            sql += ", ";
        }
        sql += quote_ident(dialect, require_field(schema, group_by[i]).name);
    }
    if (!group_by.empty()) {
        sql += ", ";
    }
    if (op == AggregateOp::Count) {
        sql += "COUNT(*)";
    } else {
        sql += aggregate_function(op);
        sql += "(";
        sql += quote_ident(dialect, require_field(schema, field).name);
        sql += ")";
    }
    sql += " FROM " + quote_ident(dialect, schema.name);
    if (!filter.where.empty()) {
        sql += " WHERE " + filter.where;
    }
    if (!group_by.empty()) {
        sql += " GROUP BY ";
        for (size_t i = 0; i < group_by.size(); ++i) {
            if (i > 0) {
                sql += ", ";
            }
            sql += quote_ident(dialect, group_by[i]);
        }
    }
    sql += order_by_clause(schema, sort, dialect);
    return sql;
}

}  // namespace dztrader::db::internal
