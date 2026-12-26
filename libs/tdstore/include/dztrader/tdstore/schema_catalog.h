/**
 * @file schema_catalog.h
 * @brief 交易库（trade.db）schema 的平台自有声明（唯一真相源；ADR 0041 / ADR 0071 / ADR 0073）
 *
 * 本文件只提供交易库的表声明，不依赖任何 DB 端口：建库 DDL 由声明机械生成
 * （`dbschema::build_schema_ddl(tables())`，声明类型与生成逻辑在 `libs/dbschema`），
 * 版本号即 SQLite `PRAGMA user_version`。无迁移链——版本不符/旧库由 master 启动时改名
 * 重建（ADR 0041）。
 *
 * 版本 6（ADR 0092）：`positions` 新增 `open_price`（开仓均价，列序在 `price` 之后），
 * `kTdSchemaVersion` 5 → 6。版本升位触发一次整体重建（旧库按「改名保留 + 新建」处理）。
 *
 * 版本 5（#933）：新增 `transfer_serials`（转账流水，UNIQUE `(account_id, date, serial_key)`），
 * `kTdSchemaVersion` 4 → 5。版本升位触发一次整体重建（旧库按「改名保留 + 新建」处理）。
 *
 * 版本 4（#739）：新增 `settlement_statements`（结算单归档，PK `(account_id, date)`），
 * `kTdSchemaVersion` 3 → 4。版本升位触发一次整体重建（旧库按「改名保留 + 新建」处理）。
 *
 * 版本 3（ADR 0073 决策 8，#645）：`trade.db` 降为**四张交易表**（`instruments` 迁往
 * `market.db`，ADR 0073 决策 1），`kTdSchemaVersion` 2 → 3。版本升位触发一次整体重建，
 * 从而清掉旧库里残留的 `instruments` 表（版本一致时只做幂等建表、不删多余表）。
 * 旧库按「改名保留 + 新建」处理。
 *
 * 版本 2（ADR 0071）：`instruments` 表重建为 15 列（删 14 / 改名 6 / 新增 `gateway`）。
 *
 * **`instruments` 已不在本库**：声明、记录类型与写端契约校验整体归行情存储层
 * （`libs/marketstore`，#646），本文件不再有它的任何声明。
 *
 * 消费方向（ADR 0044 决策 1）：策略 SDK 私有的 DB 层把本声明机械投影为
 * `db::ResourceSchema`（`libs/strategy_api/src/td_schema.h`），依赖方向是
 * SDK DB 层 → 本声明，平台侧不依赖端口/驱动。td 写端与 dzweb 直连 SQLiteCpp。
 */
#ifndef DZTRADER_TDSTORE_SCHEMA_CATALOG_H_
#define DZTRADER_TDSTORE_SCHEMA_CATALOG_H_

#include <span>
#include <string>

#include <dztrader/dbschema/table_schema.h>

namespace dztrader::tdstore {

/// 交易库 schema 版本（写入 SQLite `PRAGMA user_version`；只增不改，无迁移链）。
/// v2 = `instruments` 15 列重建（ADR 0071）；v3 = 降为四张交易表、`instruments` 迁出
/// （ADR 0073 决策 8）；v4 = 新增 `settlement_statements`（#739）；v5 = 新增
/// `transfer_serials`（#933）；v6 = `positions` 新增 `open_price`（ADR 0092）。
/// 版本不符即改名重建（1.0.0 前无迁移链）。
inline constexpr int kTdSchemaVersion = 6;

/// @name 六张交易表（trade.db 的全部表；ADR 0041 / ADR 0073 决策 8 / #739 / #933）
/// @{
const dbschema::TableSchema& orders_schema();
const dbschema::TableSchema& trades_schema();
const dbschema::TableSchema& positions_schema();
const dbschema::TableSchema& trading_accounts_schema();
const dbschema::TableSchema& settlement_statements_schema();
const dbschema::TableSchema& transfer_serials_schema();
/// @}

/// 交易库全部表声明（序 = 建表序；六张交易表）
std::span<const dbschema::TableSchema> tables();

/// 交易库全部建表 + 建索引 + 表达式索引 DDL（幂等 `IF NOT EXISTS`；建库唯一入口）
std::string build_schema_ddl();

}  // namespace dztrader::tdstore

#endif  // DZTRADER_TDSTORE_SCHEMA_CATALOG_H_
