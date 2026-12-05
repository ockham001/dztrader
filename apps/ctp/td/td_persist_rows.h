#ifndef DZTRADER_CTP_TD_PERSIST_ROWS_H_
#define DZTRADER_CTP_TD_PERSIST_ROWS_H_

#include <string_view>

#include <SQLiteCpp/Statement.h>

#include <dztrader/tdstore/records.h>

#include "td/td_persist_records.h"

namespace dztrader::ctp {

// ============================================================================
// 记录 -> trade.db 表行的命名参数绑定（直连 SQLiteCpp）
//
// SQL 由 `tdstore::build_upsert_sql(tdstore::<table>_schema())` 从 schema 声明生成，
// 参数名 = schema_catalog.h 的列名（`:account_id` 等）；绑定函数只负责列值语义
// （ext JSON 键、保留策略标识、date/gateway 表示），列序不敏感。
// ============================================================================

/// `product_class` 字典（契约 instrument §6：17 值小写蛇形）。
///
/// 这是**写端取值域校验**的唯一清单（ADR 0071 决策 4：不加 DB `CHECK`，校验放写端）。
/// CTP 映射（`td_ctp_mapping.cpp`）产出的是其 16 个现有枚举值，`swap` 是字典预留值——
/// 当前无网关产生，接外盘/掉期时使用。新增取值只改本清单即可（无需重建库）。
inline constexpr std::string_view kInstrumentProductClasses[] = {
    "futures", "option", "equity", "index", "forex",     "spot", "etf",  "bond",   "cb",
    "warrant", "fund",   "spread", "cfd",   "perpetual", "tas",  "swap", "unknown"};

/// `product_class` 是否在字典内（写端失败即拒该行，不猜不改写）。
[[nodiscard]] inline bool is_known_product_class(std::string_view product_class) noexcept {
    for (const std::string_view known : kInstrumentProductClasses) {
        if (known == product_class) {
            return true;
        }
    }
    return false;
}

/// OrderRecord -> orders upsert 参数（gateway = 写入来源 td 实例名，审计列，不进唯一键）。
void bind_order(SQLite::Statement& stmt, const OrderRecord& record, std::string_view gateway);

/// TradeRecord -> trades upsert 参数（去重键 account_id + date + exchange_id + trade_id）。
void bind_trade(SQLite::Statement& stmt, const TradeRecord& record, std::string_view gateway);

/// DzPositionInfo -> positions upsert 参数（date = "YYYYMMDD" 交易日；ext 暂空 "{}"）。
void bind_position(SQLite::Statement& stmt,
                   const DzPositionInfo& record,
                   std::string_view date,
                   std::string_view gateway);

/// DzTradingAccount -> trading_accounts upsert 参数（PK account_id + date）。
void bind_trading_account(SQLite::Statement& stmt,
                          const DzTradingAccount& record,
                          std::string_view date,
                          std::string_view gateway);

/// InstrumentRecord -> instruments upsert 参数（schema v2 / ADR 0071；15 列，零 ext）。
///
/// 同时承担**写端契约校验**（帧契约 instrument §4.1/§9）：A 类字段缺失或非法、身份命名空间
/// 守卫不通过、`instrument_id` 超过 87 字节 → 记 ERROR 并返回 `false`，调用方必须跳过该行
/// （不得执行 SQL）。返回 `true` 时参数已全部绑定，可 `stmt.exec()`。
///
/// 表示层转换：`DzDate` NA → 文本哨兵（绝不落 `1970-01-01`）、`option_type` 枚举 →
/// `call`/`put`/NULL、C 类空串 → NULL、`updated_at` epoch ms → UTC ISO8601。
[[nodiscard]] bool bind_instrument(SQLite::Statement& stmt,
                                   const tdstore::InstrumentRecord& record,
                                   std::string_view gateway);

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_PERSIST_ROWS_H_
