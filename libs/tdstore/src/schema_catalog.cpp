#include <dztrader/tdstore/schema_catalog.h>

#include <algorithm>
#include <array>
#include <stdexcept>
#include <format>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace dztrader::tdstore {

namespace {

// ============================================================================
// 四张交易表（ADR 0041 §1）：业务列 = 帧业务字段 + seq + gateway + ext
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

// instruments：合约元数据（schema v2 / ADR 0071：15 列，全部物理列、零 ext）。
// **#645 起不属于 `tables()`**（trade.db 不含该表，物理落点 market.db）；声明保留到 #646
// 迁入行情存储层。当前过渡消费者：td 行情写入者建出行情库合约表的临时桥（#643）、SDK 投影。
// 列序 = 建表列序 = 端口侧 `db::Row` 的位置序（SDK 层机械投影本声明）。
// `gateway` 是平台内部列，必须声明在表尾（`strategy_visible_columns()` 以「可见列是声明序的
// 前缀」实现）——承诺给策略的列因此恰好是前 14 列。
constexpr ColumnSchema kInstrumentsColumns[] = {
    {"instrument_id", ColumnType::Text, true, true, ""},
    {"exchange_id", ColumnType::Text, true, false, ""},
    {"instrument_name", ColumnType::Text, false, false, ""},
    {"product_class", ColumnType::Text, true, false, ""},
    {"product_id", ColumnType::Text, false, false, ""},
    {"contract_size", ColumnType::Real, true, false, ""},
    {"step_size", ColumnType::Real, true, false, ""},
    {"price_tick", ColumnType::Real, true, false, ""},
    {"list_date", ColumnType::Text, true, false, ""},
    {"last_trade_date", ColumnType::Text, true, false, ""},
    {"option_type", ColumnType::Text, false, false, ""},
    {"option_strike", ColumnType::Real, false, false, ""},
    {"underlying_id", ColumnType::Text, false, false, ""},
    // UTC ISO8601（ADR 0071 / 契约 instrument §4）：手工插入不写该列时由 DB 生成。
    {"updated_at", ColumnType::Text, true, false, "(strftime('%Y-%m-%dT%H:%M:%SZ','now'))"},
    {"gateway", ColumnType::Text, true, false, "", true},
};

constexpr std::string_view kInstrumentsListDate[] = {"list_date"};
constexpr std::string_view kInstrumentsProductId[] = {"product_id"};
constexpr std::string_view kInstrumentsUnderlyingId[] = {"underlying_id"};
constexpr std::string_view kInstrumentsProductClass[] = {"product_class"};

// 4 个查询维度（契约 instrument §7；ADR 0071 Consequences）：可交易范围、按品种、期权链、
// 按大类。`exchange_id` 不建索引
// （6 个取值选择性太低）。主键自带 `instrument_id` 唯一索引。
constexpr IndexSchema kInstrumentsIndexes[] = {
    {"idx_instruments_list_date", std::span<const std::string_view>(kInstrumentsListDate), false},
    {"idx_instruments_product_id", std::span<const std::string_view>(kInstrumentsProductId), false},
    {"idx_instruments_underlying_id", std::span<const std::string_view>(kInstrumentsUnderlyingId),
     false},
    {"idx_instruments_product_class", std::span<const std::string_view>(kInstrumentsProductClass),
     false},
};

// 游标分页排序用表达式索引（18:00 锚点只出现在排序表达式，不改写真实 time；ADR 0041 §1）。
// 破同秒并列：orders 用 order_id、trades 用 trade_id。positions/trading_accounts 无 time 列。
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

constexpr TableSchema kInstruments = {
    .name = "instruments",
    .columns = std::span<const ColumnSchema>(kInstrumentsColumns),
    .indexes = std::span<const IndexSchema>(kInstrumentsIndexes),
    .expression_indexes = {},
};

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

const TableSchema& orders_schema() { return kOrders; }
const TableSchema& trades_schema() { return kTrades; }
const TableSchema& positions_schema() { return kPositions; }
const TableSchema& trading_accounts_schema() { return kTradingAccounts; }
const TableSchema& instruments_schema() { return kInstruments; }

std::span<const TableSchema> tables() {
    // 四张交易表（ADR 0073 决策 8 / #645）：`instruments` 不在此列——它是 market.db 的表，
    // 声明暂时由 `instruments_schema()` 单独暴露（#646 迁入行情存储层）。
    static const std::array<TableSchema, 4> kAll = {kOrders, kTrades, kPositions, kTradingAccounts};
    return kAll;
}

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

std::string build_schema_ddl() {
    std::string ddl;
    for (const TableSchema& table : tables()) {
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

}  // namespace dztrader::tdstore
