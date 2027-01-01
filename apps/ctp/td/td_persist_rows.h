#ifndef DZTRADER_CTP_TD_PERSIST_ROWS_H_
#define DZTRADER_CTP_TD_PERSIST_ROWS_H_

#include <string_view>

#include <SQLiteCpp/Statement.h>

#include "td/td_persist_records.h"

namespace dztrader::ctp {

// ============================================================================
// 记录 -> trade.db 表行的命名参数绑定（直连 SQLiteCpp）
//
// SQL 由 `dbschema::build_upsert_sql(tdstore::<table>_schema())` 从 schema 声明生成，
// 参数名 = schema_catalog.h 的列名（`:account_id` 等）；绑定函数只负责列值语义
// （ext JSON 键、保留策略标识、date/gateway 表示），列序不敏感。
//
// 合约字典的行绑定不在这里：它属于行情存储层（`marketstore::bind_instrument`，#646）。
// ============================================================================

/// OrderRecord -> orders upsert 参数（gateway = 写入来源 td 实例名，审计列，不进唯一键）。
void bind_order(SQLite::Statement& stmt, const OrderRecord& record, std::string_view gateway);

/// TradeRecord -> trades upsert 参数（去重键 account_id + date + exchange_id + trade_id）。
void bind_trade(SQLite::Statement& stmt, const TradeRecord& record, std::string_view gateway);

/// dztrader::PositionInfo -> positions upsert 参数（date = "YYYYMMDD" 交易日；ext 暂空 "{}"）。
void bind_position(SQLite::Statement& stmt,
                   const dztrader::PositionInfo& record,
                   std::string_view date,
                   std::string_view gateway);

/// dztrader::TradingAccount -> trading_accounts upsert 参数（PK account_id + date）。
void bind_trading_account(SQLite::Statement& stmt,
                          const dztrader::TradingAccount& record,
                          std::string_view date,
                          std::string_view gateway);

/// SettlementStatementRecord -> settlement_statements upsert 参数（PK account_id + date；
/// account_id 取会话账户、date/content/seq/ext 取记录、gateway 取写入来源 td 实例名）。
void bind_settlement_statement(SQLite::Statement& stmt,
                               const SettlementStatementRecord& record,
                               std::string_view account_id,
                               std::string_view gateway);

/// TransferSerialRecord -> transfer_serials upsert 参数（唯一键 account_id + date +
/// serial_key；account_id 取会话账户、gateway 取写入来源 td 实例名）。
void bind_transfer_serial(SQLite::Statement& stmt,
                          const TransferSerialRecord& record,
                          std::string_view account_id,
                          std::string_view gateway);

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_PERSIST_ROWS_H_
