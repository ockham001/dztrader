#ifndef DZTRADER_WEBUI_USER_PREFERENCE_SCHEMA_H_
#define DZTRADER_WEBUI_USER_PREFERENCE_SCHEMA_H_

#include <dztrader/dbschema/table_schema.h>

namespace dztrader::webui {

/// `platform.db` 的 `user_preferences` 表声明（契约 rest §2.13「存储」）：按用户的通用
/// 键值偏好，主键 `(user_id, pref_key)`。
///
/// 建表 DDL 由 `dztrader::dbschema::build_schema_ddl` 机械生成（`db_init.cpp` 调用），
/// 本文件不手抄第二份 DDL；列序 = 建表列序。
///
/// `user_id` 的语义是 **JWT 主体**（当前实现 = 用户名），不是 `users.id`——列名沿用
/// 契约的存储形状，读写方（{@link UserPreferenceService}）按 JWT 主体绑定。
[[nodiscard]] const dztrader::dbschema::TableSchema& user_preference_table_schema();

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_USER_PREFERENCE_SCHEMA_H_
