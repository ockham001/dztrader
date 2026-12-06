#include "market_db.h"

#include <exception>
#include <filesystem>

#include <dztrader/core/path.h>

namespace dztrader::master {

MarketDbStartupResult initialize_market_db() {
    MarketDbStartupResult result;
    try {
        result.report = marketstore::ensure_market_db(paths::market_db());
        result.ok = true;
    } catch (const std::exception& e) {
        // 不抛给调用方：建库失败只降级，不阻塞 master 启动（ADR 0073 决策 4）
        result.ok = false;
        result.error = e.what();
    }
    return result;
}

}  // namespace dztrader::master
