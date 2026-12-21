#include "strategy_db.h"

#include <dztrader/core/path.h>

#include <exception>

namespace dztrader::master {

StrategyDbStartupResult initialize_strategy_db() {
    StrategyDbStartupResult result;
    try {
        result.report = platform::ensure_strategy_db(paths::strategy_db());
        result.ok = true;
    } catch (const std::exception& e) {
        // 不抛给调用方：策略库失败只降级，不阻塞 master 启动（ADR 0090 决策 4）
        result.ok = false;
        result.error = e.what();
    }
    return result;
}

}  // namespace dztrader::master
