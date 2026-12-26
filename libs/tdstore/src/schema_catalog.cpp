#include <dztrader/tdstore/schema_catalog.h>

#include <array>

#include <dztrader/dbschema/table_schema.h>

namespace dztrader::tdstore {

namespace {

using dbschema::ColumnSchema;
using dbschema::ColumnType;
using dbschema::ExpressionIndexSchema;
using dbschema::IndexSchema;
using dbschema::TableSchema;

// ============================================================================
// 六张交易表（ADR 0041 §1）：业务列 = 帧业务字段 + seq + gateway + ext
// 列序 = 建表列序 = 端口侧 `db::Row` 的位置序（SDK 层机械投影本声明）。
// ============================================================================

// orders：委托最新态（UNIQUE(account_id, date, order_id)；avg_price 为派生列）
constexpr ColumnSchema kOrdersColumns[] = {
    {"account_id", ColumnType::Text, true, false, ""},
    {"date", ColumnType::Text, true, false, ""},
    {"order_id", ColumnType::Integer, true, false, ""},
    {"strategy_id", ColumnType::Text, false, false, ""},
    {"instrument_id", ColumnType::Text, true, false, ""},
    {"exchange_id", ColumnType::Text, true, false, ""},
    {"direction", ColumnType::Text, false, false, ""},
    {"position_effect", ColumnType::Text, false, false, ""},
    {"price_type", ColumnType::Text, false, false, ""},
    {"status", ColumnType::Text, false, false, ""},
    {"price", ColumnType::Real, false, false, ""},
    {"volume", ColumnType::Integer, false, false, ""},
    {"volume_traded", ColumnType::Integer, false, false, ""},
    {"remark", ColumnType::Text, false, false, ""},
    {"time", ColumnType::Integer, false, false, ""},
    {"avg_price", ColumnType::Real, false, false, "0"},
    {"seq", ColumnType::Integer, true, false, ""},
    {"gateway", ColumnType::Text, true, false, "", true},
    {"ext", ColumnType::Text, false, false, "'{}'", true},
};

constexpr std::string_view kOrdersUniqueKey[] = {"account_id", "date", "order_id"};
constexpr std::string_view kOrdersOrderId[] = {"order_id"};
constexpr std::string_view kOrdersAccountSeq[] = {"account_id", "seq"};
constexpr std::string_view kOrdersAccountDate[] = {"account_id", "date"};

constexpr IndexSchema kOrdersIndexes[] = {
    {"uq_orders_key", std::span<const std::string_view>(kOrdersUniqueKey), true},
    {"idx_orders_order_id", std::span<const std::string_view>(kOrdersOrderId), false},
    {"idx_orders_acct_seq", std::span<const std::string_view>(kOrdersAccountSeq), false},
    {"idx_orders_account_date", std::span<const std::string_view>(kOrdersAccountDate), false},
};

// trades：成交逐笔（UNIQUE(account_id, date, exchange_id, trade_id)）
constexpr ColumnSchema kTradesColumns[] = {
    {"account_id", ColumnType::Text, true, false, ""},
    {"date", ColumnType::Text, true, false, ""},
    {"trade_id", ColumnType::Text, true, false, ""},
    {"order_id", ColumnType::Integer, true, false, ""},
    {"strategy_id", ColumnType::Text, false, false, ""},
    {"instrument_id", ColumnType::Text, true, false, ""},
    {"exchange_id", ColumnType::Text, true, false, ""},
    {"direction", ColumnType::Text, false, false, ""},
    {"position_effect", ColumnType::Text, false, false, ""},
    {"price", ColumnType::Real, true, false, ""},
    {"volume", ColumnType::Integer, true, false, ""},
    {"time", ColumnType::Integer, false, false, ""},
    {"seq", ColumnType::Integer, true, false, ""},
    {"gateway", ColumnType::Text, true, false, "", true},
    {"ext", ColumnType::Text, false, false, "'{}'", true},
};

constexpr std::string_view kTradesUniqueKey[] = {"account_id", "date", "exchange_id", "trade_id"};
constexpr std::string_view kTradesAccountSeq[] = {"account_id", "seq"};
constexpr std::string_view kTradesAccountDate[] = {"account_id", "date"};
constexpr std::string_view kTradesDateInstr[] = {"date", "instrument_id"};

constexpr IndexSchema kTradesIndexes[] = {
    {"uq_trades_key", std::span<const std::string_view>(kTradesUniqueKey), true},
    {"idx_trades_acct_seq", std::span<const std::string_view>(kTradesAccountSeq), false},
    {"idx_trades_account_date", std::span<const std::string_view>(kTradesAccountDate), false},
    {"idx_trades_date_instr", std::span<const std::string_view>(kTradesDateInstr), false},
};

// positions：当日持仓绝对态（UNIQUE(account_id, date, instrument_id, direction)）
constexpr ColumnSchema kPositionsColumns[] = {
    {"account_id", ColumnType::Text, true, false, ""},
    {"date", ColumnType::Text, true, false, ""},
    {"instrument_id", ColumnType::Text, true, false, ""},
    {"exchange_id", ColumnType::Text, true, false, ""},
    {"direction", ColumnType::Text, true, false, ""},
    {"volume", ColumnType::Integer, false, false, ""},
    {"frozen_volume", ColumnType::Integer, false, false, ""},
    {"today_volume", ColumnType::Integer, false, false, ""},
    {"yd_volume", ColumnType::Integer, false, false, ""},
    {"price", ColumnType::Real, false, false, ""},
    {"open_price", ColumnType::Real, false, false, ""},
    {"seq", ColumnType::Integer, true, false, ""},
    {"gateway", ColumnType::Text, true, false, "", true},
    {"ext", ColumnType::Text, false, false, "'{}'", true},
};

constexpr std::string_view kPositionsUniqueKey[] = {"account_id", "date", "instrument_id",
                                                    "direction"};
constexpr std::string_view kPositionsAccountSeq[] = {"account_id", "seq"};
constexpr std::string_view kPositionsAccountDate[] = {"account_id", "date"};
constexpr std::string_view kPositionsDateInstr[] = {"date", "instrument_id"};

constexpr IndexSchema kPositionsIndexes[] = {
    {"uq_positions_key", std::span<const std::string_view>(kPositionsUniqueKey), true},
    {"idx_positions_acct_seq", std::span<const std::string_view>(kPositionsAccountSeq), false},
    {"idx_positions_account_date", std::span<const std::string_view>(kPositionsAccountDate), false},
    {"idx_positions_date_instr", std::span<const std::string_view>(kPositionsDateInstr), false},
};

// trading_accounts：当日资金快照（PRIMARY KEY(account_id, date)）
constexpr ColumnSchema kTradingAccountsColumns[] = {
    {"account_id", ColumnType::Text, true, true, ""},
    {"date", ColumnType::Text, true, true, ""},
    {"balance", ColumnType::Real, false, false, ""},
    {"available", ColumnType::Real, false, false, ""},
    {"frozen", ColumnType::Real, false, false, ""},
    {"commission", ColumnType::Real, false, false, ""},
    {"margin", ColumnType::Real, false, false, ""},
    {"withdraw_quota", ColumnType::Real, false, false, ""},
    {"deposit", ColumnType::Real, false, false, ""},
    {"withdraw", ColumnType::Real, false, false, ""},
    {"seq", ColumnType::Integer, true, false, ""},
    {"gateway", ColumnType::Text, true, false, "", true},
    {"ext", ColumnType::Text, false, false, "'{}'", true},
};

constexpr std::string_view kTradingAccountsAccountSeq[] = {"account_id", "seq"};
constexpr std::string_view kTradingAccountsAccountDate[] = {"account_id", "date"};

constexpr IndexSchema kTradingAccountsIndexes[] = {
    {"idx_taccount_acct_seq", std::span<const std::string_view>(kTradingAccountsAccountSeq), false},
    {"idx_taccount_account_date", std::span<const std::string_view>(kTradingAccountsAccountDate),
     false},
};

// 游标分页排序用表达式索引（18:00 锚点只出现在排序表达式，不改写真实 time；ADR 0041 §1）。
// 破同秒并列：orders 用 order_id、trades 用 trade_id、transfer_serials 用 serial_key。
// positions/trading_accounts/settlement_statements 无 time 列。
constexpr ExpressionIndexSchema kOrdersExpressionIndexes[] = {
    {"idx_orders_sort",
     "CREATE INDEX IF NOT EXISTS idx_orders_sort ON orders("
     "account_id, date, ((time + 21600) % 86400) DESC, order_id)"},
};

constexpr TableSchema kOrders = {
    .name = "orders",
    .columns = std::span<const ColumnSchema>(kOrdersColumns),
    .indexes = std::span<const IndexSchema>(kOrdersIndexes),
    .expression_indexes = std::span<const ExpressionIndexSchema>(kOrdersExpressionIndexes),
};

constexpr ExpressionIndexSchema kTradesExpressionIndexes[] = {
    {"idx_trades_sort",
     "CREATE INDEX IF NOT EXISTS idx_trades_sort ON trades("
     "account_id, date, ((time + 21600) % 86400) DESC, trade_id)"},
};

constexpr TableSchema kTrades = {
    .name = "trades",
    .columns = std::span<const ColumnSchema>(kTradesColumns),
    .indexes = std::span<const IndexSchema>(kTradesIndexes),
    .expression_indexes = std::span<const ExpressionIndexSchema>(kTradesExpressionIndexes),
};

constexpr TableSchema kPositions = {
    .name = "positions",
    .columns = std::span<const ColumnSchema>(kPositionsColumns),
    .indexes = std::span<const IndexSchema>(kPositionsIndexes),
    .expression_indexes = {},
};

// account_date 索引与 PK(account_id, date) 等效：按 spec §1「四表各建 (account_id, date)」
// 字面保留（该表行量 = 账户数/日，冗余索引成本可忽略）。
constexpr TableSchema kTradingAccounts = {
    .name = "trading_accounts",
    .columns = std::span<const ColumnSchema>(kTradingAccountsColumns),
    .indexes = std::span<const IndexSchema>(kTradingAccountsIndexes),
    .expression_indexes = {},
};

// settlement_statements：结算单归档原文（#739；PRIMARY KEY(account_id, date)，不参与 seq 水位）
constexpr ColumnSchema kSettlementStatementsColumns[] = {
    {"account_id", ColumnType::Text, true, true, ""},
    {"date", ColumnType::Text, true, true, ""},
    {"content", ColumnType::Text, true, false, ""},
    {"seq", ColumnType::Integer, true, false, "0"},
    {"gateway", ColumnType::Text, true, false, "", true},
    {"ext", ColumnType::Text, false, false, "'{}'", true},
};

constexpr TableSchema kSettlementStatements = {
    .name = "settlement_statements",
    .columns = std::span<const ColumnSchema>(kSettlementStatementsColumns),
    .indexes = {},
    .expression_indexes = {},
};

// transfer_serials：转账流水（#933；UNIQUE(account_id, date, serial_key)，不参与 seq 水位）。
// 策略可见列 = 前 6 列（account_id/date/time/direction/amount/status）；`serial_key`/`gateway`/
// `ext` 为平台内部列（声明在表尾；`serial_key` 是派生业务键，不对外返回）。
constexpr ColumnSchema kTransferSerialsColumns[] = {
    {"account_id", ColumnType::Text, true, false, ""},
    {"date", ColumnType::Text, true, false, ""},
    {"time", ColumnType::Integer, true, false, ""},
    {"direction", ColumnType::Text, true, false, ""},
    {"amount", ColumnType::Real, true, false, ""},
    {"status", ColumnType::Text, true, false, ""},
    {"serial_key", ColumnType::Text, true, false, "", true},
    {"gateway", ColumnType::Text, true, false, "", true},
    {"ext", ColumnType::Text, false, false, "'{}'", true},
};

constexpr std::string_view kTransferSerialsUniqueKey[] = {"account_id", "date", "serial_key"};

constexpr IndexSchema kTransferSerialsIndexes[] = {
    {"uq_transfer_serials_key", std::span<const std::string_view>(kTransferSerialsUniqueKey), true},
};

// 游标分页排序用表达式索引（18:00 锚点同 orders/trades；`serial_key` 破同秒并列）。
constexpr ExpressionIndexSchema kTransferSerialsExpressionIndexes[] = {
    {"idx_transfer_serials_sort",
     "CREATE INDEX IF NOT EXISTS idx_transfer_serials_sort ON transfer_serials("
     "account_id, date, ((time + 21600) % 86400) DESC, serial_key)"},
};

constexpr TableSchema kTransferSerials = {
    .name = "transfer_serials",
    .columns = std::span<const ColumnSchema>(kTransferSerialsColumns),
    .indexes = std::span<const IndexSchema>(kTransferSerialsIndexes),
    .expression_indexes = std::span<const ExpressionIndexSchema>(kTransferSerialsExpressionIndexes),
};

}  // namespace

const dbschema::TableSchema& orders_schema() { return kOrders; }
const dbschema::TableSchema& trades_schema() { return kTrades; }
const dbschema::TableSchema& positions_schema() { return kPositions; }
const dbschema::TableSchema& trading_accounts_schema() { return kTradingAccounts; }
const dbschema::TableSchema& settlement_statements_schema() { return kSettlementStatements; }
const dbschema::TableSchema& transfer_serials_schema() { return kTransferSerials; }

std::span<const dbschema::TableSchema> tables() {
    // 六张交易表（ADR 0073 决策 8 / #645；#739 追加 settlement_statements；#933 追加
    // transfer_serials）。
    static const std::array<dbschema::TableSchema, 6> kAll = {
        kOrders, kTrades, kPositions, kTradingAccounts, kSettlementStatements, kTransferSerials};
    return kAll;
}

std::string build_schema_ddl() { return dbschema::build_schema_ddl(tables()); }

}  // namespace dztrader::tdstore
