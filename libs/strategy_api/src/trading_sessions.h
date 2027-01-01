/**
 * @file trading_sessions.h
 * @brief SDK 私有：交易小节查询入口（不进 ABI）
 *
 * 实现体在 `trading_sessions.cpp`：读行情域连接 + 换算 + 校验整形；`api.cpp` 只做 C ABI
 * 包装。独立成非导出函数是为了让 C ABI 面（api.cpp 的 `dz_*` 定义）仍是冻结清单的唯一来源。
 */
#ifndef DZTRADER_STRATEGY_API_TRADING_SESSIONS_H_
#define DZTRADER_STRATEGY_API_TRADING_SESSIONS_H_

#include <dztrader/api.h>

#include <cstdint>

namespace dztrader::strategy_api_internal {

/**
 * @brief `dz_db_query_trading_sessions` 的实现体（api.cpp 只做 ABI 包装）
 *
 * 数据源是**行情库** `<DZTRADER_HOME>/db/market.db`，经句柄的行情域连接读取（ADR 0074
 * 决策 3）：句柄何时打开这个库由 {@link market_session} 决定（首次访问行情域时懒打开，
 * 失败逐句柄记住）。因此查询没有进程级缓存——一个线程的失败不影响另一个线程的句柄。
 *
 * 返回 `dztrader::TradingSessionQueryStatus` 的底层整数值；`Invalid` / `SourceUnavailable`
 * 时把细节写入 `LastError`。`db == nullptr` → `dztrader::TradingSessionQueryStatus::Invalid` +
 * `dztrader::ErrorCode::InvalidParam` （参数错误，不是数据源不可用）。
 */
std::int32_t query_trading_sessions(dztrader::Database* db,
                                    const char* product_id,
                                    const char* exchange_id,
                                    dztrader::TradingSessionTable* out);

}  // namespace dztrader::strategy_api_internal

#endif  // DZTRADER_STRATEGY_API_TRADING_SESSIONS_H_
