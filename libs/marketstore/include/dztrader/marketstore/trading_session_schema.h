/**
 * @file trading_session_schema.h
 * @brief 交易小节三表的 `dbschema::TableSchema` 声明——**唯一真相源**（ADR 0071 / 0073）
 *
 * 三张表物理落在行情库（`market.db`）：建库门面 `ensure_market_db()` 按本声明机械生成
 * 建表 DDL，策略 SDK 把本声明机械投影为 `db::ResourceSchema`（`libs/strategy_api/src/
 * td_schema.cpp` 的 `market_schemas()`，#650 起行情域白名单含这四张表）。**列名/列序/主键
 * 只有这一份**：`trading_sessions.cpp` 不另写 DDL 原文。
 *
 * 与 `instrument_schema.h` 同一条纪律（声明与行为分文件）：
 * - 本头 = 表声明（列/主键/默认值），零第三方依赖；
 * - `trading_sessions.h` = 建表/播种行为与种子数据。
 *
 * ## 平台内部列
 *
 * 三张表**没有**平台内部列（`platform_internal` 全为 false）：小节表整体对策略可见，
 * 与合约表的 `gateway` 不同。
 *
 * ## 默认值
 *
 * `created_at` / `updated_at` 的 `DEFAULT (strftime(...))` 是已发布库形状的一部分
 * （手工 `INSERT` 不写这两列时由 DB 生成），只在 `dbschema` 声明里表达一次。
 * 注意：SDK 的 `db::ResourceSchema` 投影**不携带默认值**（端口层只描述列类型/可空/主键），
 * 故由 SDK 建表（`Database::migrate()`）得到的表与生产库在默认值上不同——生产建库唯一入口
 * 是 master 的 `ensure_market_db()`，SDK 侧从不建行情库（ADR 0073 决策 4）。
 */
#ifndef DZTRADER_MARKETSTORE_TRADING_SESSION_SCHEMA_H_
#define DZTRADER_MARKETSTORE_TRADING_SESSION_SCHEMA_H_

#include <span>

#include <dztrader/dbschema/table_schema.h>

namespace dztrader::marketstore {

/// @brief 三张表的声明（序 = 建表序：主表 → 段 → 竞价）
///
/// 单表访问用 `trading_session_schemas()[n]` 或不提供——本层只对外暴露「这一组表」，
/// 因为建表（`ensure_market_db`）与 SDK 白名单（`market_schemas()`）都按组消费。
[[nodiscard]] std::span<const dbschema::TableSchema> trading_session_schemas();

}  // namespace dztrader::marketstore

#endif  // DZTRADER_MARKETSTORE_TRADING_SESSION_SCHEMA_H_
