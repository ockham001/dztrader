/**
 * @file td_schema.h
 * @brief 交易库/行情库 schema 在 SDK 私有 DB 层里的投影（真相源 =
 * `<dztrader/tdstore/schema_catalog.h>`）
 *
 * 平台侧（td 写端 / tdstore / dzweb）直连 SQLite，不依赖 DB 端口；策略 SDK 仍经端口-适配器
 * 读写同一份 schema（ADR 0044），本投影把平台自有声明机械转成 `db::ResourceSchema`，
 * **不产生第二份列清单**——列名/列序/主键/索引全部来自 `tdstore` 的声明。
 *
 * 分域（ADR 0073 决策 8 / ADR 0074 决策 2）：`td_schemas()` 是**交易域**白名单（四张交易表，
 * #645 起 `trade.db` 只有这四张）；`instruments` 属于行情域，单独投影给行情库连接用
 * （`td_instrument_schemas()`）。行情域投影目前仍是**临时桥**：声明还在 `tdstore`
 * （#646 迁入行情存储层）、句柄的按域懒打开在 #647 落地，此前由 `dz_db_query_instruments`
 * 内部直开行情库（见 `db_database.h`）。
 *
 * 为什么放在 SDK 私有层而不是 tdstore：依赖方向是「SDK DB 层 → 平台 schema 声明」。
 * 反过来（tdstore → DB 端口）会让平台侧重新背上端口依赖，正是 ADR 0041 决策 5 /
 * ADR 0044 决策 1 要消除的形态。本头不在 `strategy_api_headers` 的公开 include 面内。
 */
#ifndef DZTRADER_STRATEGY_API_TD_SCHEMA_H_
#define DZTRADER_STRATEGY_API_TD_SCHEMA_H_

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <dztrader/db/types.h>

namespace dztrader::db {

/// 交易域全部表声明的投影（`tdstore::tables()`，四张交易表；字段序 = Row 位置序）
[[nodiscard]] std::span<const ResourceSchema> td_schemas();

/// 行情域表声明的投影（当前只有 `instruments`；临时桥，见文件头）。
/// 供行情库只读连接注册白名单（`dz_db_query_instruments`）。
[[nodiscard]] std::span<const ResourceSchema> td_instrument_schemas();

/// `instruments` 表声明的投影（`dz_db_query_instruments` 的按列投影查询用）
[[nodiscard]] const ResourceSchema& td_instruments_schema();

/// 某表对策略可见的列名（声明序；已排除 `tdstore` 声明为平台内部的列）。
/// C API 投影的唯一依据——"哪些列不对外"单源在 `tdstore::ColumnSchema::platform_internal`，
/// 本层不另立清单（ADR 0044 决策 2/4）。
[[nodiscard]] std::vector<std::string> strategy_visible_column_names(std::string_view table);

}  // namespace dztrader::db

#endif  // DZTRADER_STRATEGY_API_TD_SCHEMA_H_
