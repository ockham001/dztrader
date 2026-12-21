/**
 * @file strategy_db.h
 * @brief master 启动期策略库初始化：建库/版本校验/改名重建（ADR 0090 决策 4）
 */
#ifndef DZTRADER_MASTER_STRATEGY_DB_H_
#define DZTRADER_MASTER_STRATEGY_DB_H_

#include <string>

#include <dztrader/platform/strategy_io.h>

namespace dztrader::master {

/// master 启动期策略库初始化结果（失败**不抛异常**）
struct StrategyDbStartupResult {
    bool ok = false;                        ///< true = 建库/幂等通过
    std::string error;                      ///< ok=false: 失败原因原文（空 = 无失败）
    platform::StrategyDbInitReport report;  ///< ok=true: 建库/重建报告
};

/// 建库/重建 strategy.db（幂等），先于 SHM 与子进程启动。
///
/// **失败不抛异常**：返回 `ok=false` 并填 `error`，由调用方记 ERROR 后降级启动
/// （不创建策略 I/O 写线程；控制台历史不可用不应阻塞交易）。
StrategyDbStartupResult initialize_strategy_db();

}  // namespace dztrader::master

#endif  // DZTRADER_MASTER_STRATEGY_DB_H_
