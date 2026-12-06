/**
 * @file market_db_test.cpp
 * @brief master 启动期行情库初始化：建库 + 小节播种 + 失败不阻塞启动（ADR 0073 / #642）
 */
#include "market_db.h"
#include "test_temp_dir.h"

#include <gtest/gtest.h>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <filesystem>
#include <optional>
#include <string>

#include <dztrader/core/env.h>
#include <dztrader/core/path.h>
#include <dztrader/marketstore/market_db.h>

namespace dztrader::master {
namespace {

/// 测试内临时覆盖 DZTRADER_HOME, 析构时恢复原值并清空路径缓存。
class ScopedHome {
public:
    ScopedHome()
        : home_(dztrader::test::unique_temp_dir("master_market_db_test")),
          original_(dztrader::env::get("DZTRADER_HOME")) {
        std::filesystem::create_directories(home_);
        dztrader::env::set("DZTRADER_HOME", home_.string());
        dztrader::paths::reset_for_test();
    }

    ~ScopedHome() {
        dztrader::paths::reset_for_test();
        try {
            if (original_) {
                dztrader::env::set("DZTRADER_HOME", *original_);
            } else {
                dztrader::env::unset("DZTRADER_HOME");
            }
        } catch (...) {
        }
        std::error_code ec;
        std::filesystem::remove_all(home_, ec);
    }

    ScopedHome(const ScopedHome&) = delete;
    ScopedHome& operator=(const ScopedHome&) = delete;

    const std::filesystem::path& home() const { return home_; }

private:
    std::filesystem::path home_;
    std::optional<std::string> original_;
};

class MarketDbStartupTest : public ::testing::Test {
protected:
    void SetUp() override {
        home_ = std::make_unique<ScopedHome>();
        path_ = dztrader::paths::market_db();
    }
    void TearDown() override { home_.reset(); }

    [[nodiscard]] int user_version() const {
        SQLite::Database db(path_.string(), SQLite::OPEN_READONLY);
        return db.execAndGet("PRAGMA user_version").getInt();
    }

    [[nodiscard]] std::string journal_mode() const {
        SQLite::Database db(path_.string(), SQLite::OPEN_READONLY);
        return db.execAndGet("PRAGMA journal_mode").getString();
    }

    [[nodiscard]] int query_int(const std::string& sql) const {
        SQLite::Database db(path_.string(), SQLite::OPEN_READONLY);
        return db.execAndGet(sql).getInt();
    }

    std::unique_ptr<ScopedHome> home_;
    std::filesystem::path path_;
};

/// AC：主进程启动后 market.db 存在、journal_mode=wal、版本 1、三表 + 种子齐全
TEST_F(MarketDbStartupTest, FirstStartCreatesWalDbWithSessionsSeeded) {
    const MarketDbStartupResult result = initialize_market_db();
    ASSERT_TRUE(result.ok) << result.error;
    EXPECT_EQ(result.report.status, marketstore::MarketDbInitReport::Status::Created);
    EXPECT_TRUE(result.error.empty());

    // 路径单一真相源：market.db 与交易库/平台库同级
    EXPECT_EQ(path_, dztrader::paths::db() / "market.db");
    EXPECT_TRUE(std::filesystem::exists(path_));

    EXPECT_EQ(journal_mode(), "wal");
    EXPECT_EQ(user_version(), marketstore::kMarketSchemaVersion);
    // 三张小节表 + 播种（90 品种 + 3 交易所默认）
    EXPECT_EQ(query_int("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name IN "
                        "('trading_sessions','trading_session_segments','auction_windows')"),
              3);
    EXPECT_EQ(query_int("SELECT COUNT(*) FROM trading_sessions WHERE key_type='product'"), 90);
    EXPECT_EQ(query_int("SELECT COUNT(*) FROM trading_sessions WHERE key_type='exchange'"), 3);
}

TEST_F(MarketDbStartupTest, RepeatedStartIsIdempotent) {
    const MarketDbStartupResult first = initialize_market_db();
    const MarketDbStartupResult second = initialize_market_db();
    ASSERT_TRUE(first.ok) << first.error;
    ASSERT_TRUE(second.ok) << second.error;
    EXPECT_EQ(first.report.status, marketstore::MarketDbInitReport::Status::Created);
    EXPECT_EQ(second.report.status, marketstore::MarketDbInitReport::Status::Existing);
    EXPECT_TRUE(second.report.backup_path.empty());
}

TEST_F(MarketDbStartupTest, OldVersionDbIsRenamedAndRebuilt) {
    {
        SQLite::Database db(path_.string(), SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        db.exec("PRAGMA user_version=9");
    }
    const MarketDbStartupResult result = initialize_market_db();
    ASSERT_TRUE(result.ok) << result.error;
    EXPECT_EQ(result.report.status, marketstore::MarketDbInitReport::Status::Rebuilt);
    EXPECT_EQ(result.report.previous_version, 9);
    EXPECT_EQ(result.report.rebuild_reason, "schema_version_mismatch");
    ASSERT_FALSE(result.report.backup_path.empty());
    EXPECT_TRUE(std::filesystem::exists(result.report.backup_path));
    EXPECT_EQ(user_version(), marketstore::kMarketSchemaVersion);
}

/// AC：主进程建库失败时仍继续启动（库路径不可写 → 记 ERROR、进程不退）。
///
/// 用「db/market.db 的位置先是一个目录」构造不可写：正常文件无法落在目录上。这比 chmod
/// 只读目录更可靠——跨平台语义一致（Windows 的目录只读位不阻止在其中建文件），且不依赖
/// 测试进程不以 root 运行。断言的可观察行为就是 AC 要的：不抛异常（进程不退）+ 报错非空。
TEST_F(MarketDbStartupTest, UnwritablePathFailsWithoutThrowing) {
    std::filesystem::create_directories(path_);

    MarketDbStartupResult result;
    EXPECT_NO_THROW(result = initialize_market_db());
    EXPECT_FALSE(result.ok);
    EXPECT_FALSE(result.error.empty());
    // 目录未被改名、未被删除（不破坏用户文件系统）
    EXPECT_TRUE(std::filesystem::is_directory(path_));
    // 仍是目录：没有半建出库文件
    EXPECT_FALSE(std::filesystem::is_regular_file(path_));
}

}  // namespace
}  // namespace dztrader::master
