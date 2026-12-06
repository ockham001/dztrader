/**
 * @file market_db.h
 * @brief master 启动期行情库初始化：建库/重建（合约字典 + 三张交易小节表）+ 小节播种（ADR 0073）
 */
#ifndef DZTRADER_MASTER_MARKET_DB_H_
#define DZTRADER_MASTER_MARKET_DB_H_

#include <string>

#include <dztrader/marketstore/market_db.h>

namespace dztrader::master {

/// master 启动期行情库初始化结果（人工/用例可判读；失败**不抛异常**）
struct MarketDbStartupResult {
    bool ok = false;                         ///< true = 建库/幂等通过
    std::string error;                       ///< ok=false: 失败原因原文（空 = 无失败）
    marketstore::MarketDbInitReport report;  ///< ok=true: 建库/重建报告
};

/// 建库/重建 market.db（幂等），先于任何子进程启动。
///
/// **失败不抛异常**：返回 `ok=false` 并填 `error`，由调用方记 ERROR 后继续启动。
/// 行情元数据缺失的代价远小于整个平台起不来（ADR 0073 决策 4）——若让异常冒泡，
/// td 也起不来，交易直接中断，比行情元数据缺失严重得多。
MarketDbStartupResult initialize_market_db();

}  // namespace dztrader::master

#endif  // DZTRADER_MASTER_MARKET_DB_H_
