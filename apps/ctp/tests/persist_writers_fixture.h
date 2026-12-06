#ifndef DZTRADER_CTP_TESTS_PERSIST_WRITERS_FIXTURE_H_
#define DZTRADER_CTP_TESTS_PERSIST_WRITERS_FIXTURE_H_

// AccountSession 用例的**两个持久化写入者**装配（#643 / ADR 0073 决策 6）的唯一实现。
//
// 为什么需要共享头（unit-test-standard §5.2/§5.4）：`td_cancel_order_test` /
// `td_place_order_validation_test` / `td_position_lifecycle_test` 三个 fixture 都要
// 「建 trade.db + 建 market.db + 起两个真 PersistWriter + TearDown 逆序停」。三份复制粘贴
// 会在下次改写入者构造/路径约定时各自漂移（#409/#551 的同类先例）。
//
// 边界：本头只做**装配**（路径 + 建库门面 + 真线程生命周期），不含 gtest、不含断言。
// 各 fixture 自己持有会话与 SHM，并自行决定何时 flush / 断言哪个库。
//
// **TearDown 顺序**：会话必须先 reset（它会 flush/停用写入者引用），再 `stop()`。

#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

#include <dztrader/marketstore/market_db.h>  // ensure_market_db（master 建库门面）
#include <dztrader/tdstore/trade_db.h>       // ensure_trade_db

#include "td/td_persist_writer.h"

namespace dztrader::ctp::test {

/// 两个独立写入者 + 两个库文件（trade.db / market.db）的作用域装配。
class TwoPersistWriters {
public:
    TwoPersistWriters() = default;
    ~TwoPersistWriters() { stop(); }

    TwoPersistWriters(const TwoPersistWriters&) = delete;
    TwoPersistWriters& operator=(const TwoPersistWriters&) = delete;
    TwoPersistWriters(TwoPersistWriters&&) = delete;
    TwoPersistWriters& operator=(TwoPersistWriters&&) = delete;

    /// 在 dir 下建出两个库并启动两个真写入者（幂等：重复调用先 stop 再重建）。
    /// 两个库都按生产入口建：trade.db 走 tdstore 建库门面、market.db 走 master 的
    /// `ensure_market_db`（td 侧不建库，ADR 0073 决策 4）。
    void start(const std::filesystem::path& dir, std::string gateway = "dztd_test") {
        stop();
        gateway_ = std::move(gateway);
        trade_db_path_ = (dir / "trade.db").string();
        market_db_path_ = (dir / "market.db").string();
        (void)dztrader::tdstore::ensure_trade_db(trade_db_path_);
        (void)dztrader::marketstore::ensure_market_db(market_db_path_);
        trade_ = std::make_unique<PersistWriter>(trade_db_path_, gateway_, PersistRole::Trade);
        market_ = std::make_unique<PersistWriter>(market_db_path_, gateway_, PersistRole::Market);
        trade_->open();
        trade_->start_writer();
        market_->open();
        market_->start_writer();
    }

    /// 停两个写入者（幂等；析构亦调用，fixture 显式调一次以便顺序可控）。
    void stop() {
        if (trade_ != nullptr) {
            trade_->stop();
            trade_.reset();
        }
        if (market_ != nullptr) {
            market_->stop();
            market_.reset();
        }
    }

    [[nodiscard]] PersistWriter& trade() {
        if (trade_ == nullptr) {
            throw std::logic_error("persist writers not started (call start first)");
        }
        return *trade_;
    }

    [[nodiscard]] PersistWriter& market() {
        if (market_ == nullptr) {
            throw std::logic_error("persist writers not started (call start first)");
        }
        return *market_;
    }

    /// 会话构造参数：两个写入者的引用聚合（ADR 0073 决策 6 的 `PersistWriters`）。
    [[nodiscard]] PersistWriters writers() { return PersistWriters{trade(), market()}; }

    [[nodiscard]] const std::string& trade_db_path() const noexcept { return trade_db_path_; }
    [[nodiscard]] const std::string& market_db_path() const noexcept { return market_db_path_; }

private:
    std::string gateway_;
    std::string trade_db_path_;
    std::string market_db_path_;
    std::unique_ptr<PersistWriter> trade_;
    std::unique_ptr<PersistWriter> market_;
};

}  // namespace dztrader::ctp::test

#endif  // DZTRADER_CTP_TESTS_PERSIST_WRITERS_FIXTURE_H_
