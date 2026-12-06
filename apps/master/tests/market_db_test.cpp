/**
 * @file market_db_test.cpp
 * @brief master 启动期行情库初始化：建库 + 小节播种 + 失败不阻塞启动（ADR 0073 / #642）
 */
#include "market_db.h"
#include "scoped_home.h"

#include <gtest/gtest.h>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <filesystem>
#include <string>

#include <dztrader/core/path.h>
#include <dztrader/marketstore/market_db.h>

namespace dztrader::master {
namespace {

using test::ScopedHome;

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

/// AC：主进程启动后 market.db 存在、journal_mode=wal、版本 == kMarketSchemaVersion、
/// 四张表（合约字典 + 三张小节表）+ 种子齐全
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
    // #646 起行情库四张表：合约字典 + 三张小节表
    EXPECT_EQ(query_int("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name IN "
                        "('instruments','trading_sessions','trading_session_segments',"
                        "'auction_windows')"),
              4);
    // 跨库迁移的守卫：合约表必须真的落在行情库（交易库由另一个用例/冒烟断言）
    EXPECT_EQ(query_int("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                        "name='instruments'"),
              1);
    // 播种（90 品种 + 3 交易所默认）
    EXPECT_EQ(query_int("SELECT COUNT(*) FROM trading_sessions WHERE key_type='product'"), 90);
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

/// AC：主进程建库失败时仍继续启动（库路径不可用 → 记 ERROR、进程不退）。
///
/// 用「db/market.db 的位置先是一个目录」构造不可用：正常文件无法落在目录上，且这条路径
/// 跨平台确定（chmod 只读目录在 Windows 不阻止在其中建文件，root 下也不生效）。
///
/// 断言的可观察行为就是 AC 要的：**不抛异常**（进程不退）且报错非空（可记 ERROR）。
/// 另加两条防腐断言——错因必须指向这个库路径，且用户的目录既没被改名也没被删：
/// 一个「吞掉一切异常」的实现不该只靠 ok=false 就通过。
TEST_F(MarketDbStartupTest, UnavailablePathFailsWithoutThrowing) {
    std::filesystem::create_directories(path_);
    ASSERT_TRUE(std::filesystem::is_directory(path_));

    MarketDbStartupResult result;
    EXPECT_NO_THROW(result = initialize_market_db());
    EXPECT_FALSE(result.ok);
    EXPECT_FALSE(result.error.empty());
    // 报错要指向真正的库路径（否则运维无法定位）
    EXPECT_NE(result.error.find(path_.string()), std::string::npos) << result.error;
    // 用户的目录未被改名/删除，也没有半建出库文件
    EXPECT_TRUE(std::filesystem::is_directory(path_));
    EXPECT_FALSE(std::filesystem::is_regular_file(path_));
}

/// 建库失败后**进程继续走下去**：紧接着的成功调用仍能建库（降级不是永久损坏）。
///
/// 这补上「进程不退」的实质含义——失败只影响这一个数据层，环境恢复后下一次调用即正常。
TEST_F(MarketDbStartupTest, RecoveryAfterFailureCreatesDb) {
    std::filesystem::create_directories(path_);
    MarketDbStartupResult failed;
    ASSERT_NO_THROW(failed = initialize_market_db());
    ASSERT_FALSE(failed.ok);

    // 环境恢复（障碍移除）后，同一次启动内的下一次调用建库成功
    std::filesystem::remove_all(path_);
    MarketDbStartupResult recovered;
    ASSERT_NO_THROW(recovered = initialize_market_db());
    EXPECT_TRUE(recovered.ok) << recovered.error;
    EXPECT_EQ(recovered.report.status, marketstore::MarketDbInitReport::Status::Created);
    EXPECT_EQ(user_version(), marketstore::kMarketSchemaVersion);
}

}  // namespace
}  // namespace dztrader::master
