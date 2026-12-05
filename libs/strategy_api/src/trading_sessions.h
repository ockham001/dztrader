/**
 * @file trading_sessions.h
 * @brief SDK 私有：platform.db 交易小节查询入口与测试缓存复位（不进 ABI）
 */
#ifndef DZTRADER_STRATEGY_API_TRADING_SESSIONS_H_
#define DZTRADER_STRATEGY_API_TRADING_SESSIONS_H_

#include <dztrader/api.h>

#include <cstdint>

namespace dztrader::strategy_api_internal {

/**
 * @brief `dz_db_query_trading_sessions` 的实现体（api.cpp 只做 ABI 包装）
 *
 * 返回 `DZ_TRADING_SESSION_*` 结局；`INVALID` / `SOURCE_UNAVAILABLE` 时把细节写入 `LastError`。
 * 独立成非导出函数是为了让 C ABI 面（api.cpp 的 `dz_*` 定义）仍是冻结清单的唯一来源。
 */
std::int32_t query_trading_sessions(const char* product_id,
                                    const char* exchange_id,
                                    DzTradingSessionTable* out);

/**
 * @brief 仅测试：释放 platform.db 的进程级只读连接缓存
 *
 * `dz_db_query_trading_sessions` 按「库路径」缓存一个只读连接（策略启动期每个品种查一次，
 * 不重复打开文件）。测试换 `DZTRADER_HOME` / 删临时库后必须复位，否则会读到上一个 home 的
 * 库、或在 Windows 上被占用导致临时目录删不掉。
 */
void reset_platform_db_cache_for_test();

/// @brief 仅测试：platform.db 真实打开尝试次数（含失败；证明「库缺失只尝试一次」）
[[nodiscard]] unsigned long long platform_db_open_attempts_for_test();

}  // namespace dztrader::strategy_api_internal

#endif  // DZTRADER_STRATEGY_API_TRADING_SESSIONS_H_
