/**
 * @file trading_sessions_init_test.cpp
 * @brief dzweb 建库路径**不再**创建/播种交易小节三表（#642 AC；ADR 0073 决策 4）
 *
 * 被测对象是**真实启动路径** `init_database()` → `run_schema()`（main.cpp 首次建库走的同一条）
 * 与 `Repository` 构造（第二条入口，每次启动都执行）。两条入口都必须不再把三张表写进
 * `platform.db`——否则会与 master 播种的 `market.db` 形成两份数据分叉。
 *
 * 三张表的 schema / 种子 / 版本更新策略本身在 `libs/marketstore` 与
 * `apps/master/tests/market_db_test.cpp` 覆盖；这里只锁「dzweb 不再碰它们」。
 */
#include <gtest/gtest.h>

#include <sqlite3.h>

#include <cstdint>
#include <filesystem>
#include <string>

#include "db_init.h"
#include "repository.h"
#include "test_temp_dir.h"

namespace {

/// 独立 sqlite3 只读查询（不走 webui Repository，避免被测代码自己验证自己）
class SqliteProbe {
public:
    explicit SqliteProbe(const std::filesystem::path& path) {
        if (sqlite3_open(path.string().c_str(), &db_) != SQLITE_OK) {
            sqlite3_close(db_);
            db_ = nullptr;
        }
    }
    ~SqliteProbe() {
        if (db_ != nullptr) {
            sqlite3_close(db_);
        }
    }
    SqliteProbe(const SqliteProbe&) = delete;
    SqliteProbe& operator=(const SqliteProbe&) = delete;

    [[nodiscard]] bool ok() const noexcept { return db_ != nullptr; }

    [[nodiscard]] std::int64_t count(const std::string& sql) const {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            return -1;
        }
        std::int64_t value = -1;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            value = sqlite3_column_int64(stmt, 0);
        }
        sqlite3_finalize(stmt);
        return value;
    }

private:
    sqlite3* db_ = nullptr;
};

class TradingSessionsInitTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_test_webui_trading_sessions");
        std::filesystem::remove_all(dir_);
        std::filesystem::create_directories(dir_);
        db_path_ = dir_ / "platform.db";
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    /// 跑一次「dzweb 启动建库」（main.cpp 的同一条路径）
    void startup_init_database() {
        sqlite3* db = nullptr;
        ASSERT_NO_THROW(dztrader::webui::init_database(db_path_, db));
        ASSERT_NE(db, nullptr);
        sqlite3_close(db);
    }

    /// 断言 platform.db 里没有三张小节表（AC：platform.db 中不出现这三张表）
    void expect_no_session_tables(const SqliteProbe& probe) const {
        for (const char* table :
             {"trading_sessions", "trading_session_segments", "auction_windows"}) {
            EXPECT_EQ(probe.count(std::string("SELECT COUNT(*) FROM sqlite_master WHERE "
                                              "type='table' AND name='") +
                                  table + "'"),
                      0)
                << "platform.db must not contain " << table;
        }
    }

    std::filesystem::path dir_;
    std::filesystem::path db_path_;
};

/// 启动期建库：platform.db 有用户/安全等表，但**没有**三张小节表
TEST_F(TradingSessionsInitTest, StartupNoLongerCreatesSessionTables) {
    startup_init_database();
    SqliteProbe probe(db_path_);
    ASSERT_TRUE(probe.ok());
    // platform.db 自身的表仍在（卸载职责不影响其余 schema）
    EXPECT_EQ(probe.count("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                          "name='users'"),
              1);
    EXPECT_EQ(probe.count("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                          "name='security_config'"),
              1);
    expect_no_session_tables(probe);
}

/// 第二条入口（Repository 构造，每次启动都执行）同样不再建表/播种
TEST_F(TradingSessionsInitTest, RepositoryConstructorNoLongerCreatesSessionTables) {
    // 先走一次启动期建库，再构造 Repository（真实 main.cpp 的次序）
    startup_init_database();
    {
        dztrader::webui::Repository repo(db_path_);
    }
    SqliteProbe probe(db_path_);
    ASSERT_TRUE(probe.ok());
    expect_no_session_tables(probe);
    // 用户表仍在（Repository 构造跑的是 platform.db 自己的 schema）
    EXPECT_EQ(probe.count("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                          "name='users'"),
              1);
}

/// 幂等：多次启动既不建表也不抛错
TEST_F(TradingSessionsInitTest, RepeatedStartupsRemainClean) {
    startup_init_database();
    startup_init_database();
    {
        dztrader::webui::Repository repo(db_path_);
    }
    SqliteProbe probe(db_path_);
    ASSERT_TRUE(probe.ok());
    expect_no_session_tables(probe);
}

}  // namespace
