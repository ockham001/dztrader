/**
 * @file user_preference_schema.cpp
 * @brief `user_preferences` 表声明（契约 rest §2.13「存储」）：列清单的唯一真相源
 */
#include "user_preference_schema.h"

namespace dztrader::webui {

namespace {

using dztrader::dbschema::ColumnSchema;
using dztrader::dbschema::ColumnType;

/// 契约 §2.13 的列清单与顺序：`user_id` / `pref_key` 复合主键；`version` 是该偏好的
/// 结构版本号（服务端按已登记键维护），默认 1；`updated_at` 为最后成功写入的 UTC
/// ISO 8601。列序 = 建表列序（`dbschema` 的声明纪律）。
constexpr ColumnSchema kUserPreferenceColumns[] = {
    {"user_id", ColumnType::Text, /*not_null=*/true, /*primary_key=*/true, "", false},
    {"pref_key", ColumnType::Text, /*not_null=*/true, /*primary_key=*/true, "", false},
    {"value_json", ColumnType::Text, /*not_null=*/true, /*primary_key=*/false, "", false},
    {"version", ColumnType::Integer, /*not_null=*/true, /*primary_key=*/false, "1", false},
    {"updated_at", ColumnType::Text, /*not_null=*/true, /*primary_key=*/false, "", false},
};

}  // namespace

const dztrader::dbschema::TableSchema& user_preference_table_schema() {
    // 进程内静态：span 指向本翻译单元的列数组，生命周期与进程一致（每次调用返回同一份，
    // 供 `build_schema_ddl` 与测试直接读取声明）。
    static const dztrader::dbschema::TableSchema schema{
        "user_preferences", kUserPreferenceColumns, {}, {}};
    return schema;
}

}  // namespace dztrader::webui
