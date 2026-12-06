/**
 * @file instrument_schema.h
 * @brief `instruments`（合约字典，15 列）表声明——**唯一真相源**（ADR 0071 / ADR 0073）
 *
 * 物理落点是行情库（`market.db`）：建库门面 `ensure_market_db()` 按本声明机械建出表与
 * 4 个单列索引，td 行情写入者按本声明生成 upsert SQL，策略 SDK 把本声明机械投影为
 * `db::ResourceSchema`。此前声明住在 `dztdstore`（交易库），#646 起整体迁入本层——
 * 行情表不再属于交易域（ADR 0073 决策 1）。
 *
 * 声明本身用 `dztrader::dbschema` 的类型表达：建表 DDL / 建索引 DDL / upsert SQL /
 * 策略可见列都由那份声明机械生成，任何一方都不得另写第二份列清单。
 *
 * ## 契约（《帧契约：合约信息》§4 / §7 / §9）
 *
 * - 15 列全部是物理列、零 `ext`；`gateway`（写入来源 td 实例名）是平台内部列，必须声明在
 *   表尾——`strategy_visible_columns()` 以「可见列是声明序的一段前缀」实现，承诺给策略的
 *   列因此恰好是前 14 列；
 * - `instrument_id` 是单列主键（业务键），`updated_at` 的 DEFAULT 是 UTC ISO8601
 *   （手工插入不写该列时由 DB 生成；写端自己不依赖它）；
 * - 4 个查询维度各一个单列索引（可交易范围 / 按品种 / 期权链 / 按大类）；`exchange_id`
 *   选择性太低，不建索引。
 */
#ifndef DZTRADER_MARKETSTORE_INSTRUMENT_SCHEMA_H_
#define DZTRADER_MARKETSTORE_INSTRUMENT_SCHEMA_H_

#include <string_view>

#include <dztrader/dbschema/table_schema.h>

namespace dztrader::marketstore {

/// 表名（建表、写入、查询共用同一份字面量）
inline constexpr std::string_view kInstrumentsTable = "instruments";

/// `instruments` 表声明（15 列 / 4 个单列索引；列序 = 建表列序 = 端口侧 `db::Row` 位置序）
[[nodiscard]] const dbschema::TableSchema& instruments_schema();

}  // namespace dztrader::marketstore

#endif  // DZTRADER_MARKETSTORE_INSTRUMENT_SCHEMA_H_
