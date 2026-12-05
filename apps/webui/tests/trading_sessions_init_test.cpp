/**
 * @file trading_sessions_init_test.cpp
 * @brief dzweb 建库路径：platform.db 交易小节三表 + 种子（issue #627 AC1/AC8）
 *
 * 被测对象是**真实启动路径** `init_database()` → `run_schema()`（main.cpp 首次建库走的同一条）。
 * 断言只用独立 sqlite3 读回，不 import 平台库的读取函数——这样「写进去的形状」与「读出来的
 * 语义」由两套代码各自验证，避免同一个 helper 两边一起错。
 *
 * 种子数据本身的形状/版本更新策略在 `libs/platformstore/tests/trading_sessions_test.cpp`
 * 覆盖；这里只锁「dzweb 首次建库后三张表存在且种子完整」与「二次启动不覆盖用户改动」。
 */
#include <gtest/gtest.h>

#include <sqlite3.h>

#include <cstdint>
#include <filesystem>
#include <string>

#include "db_init.h"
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

    [[nodiscard]] std::int64_t exec(const std::string& sql) const {
        return sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, nullptr);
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

    std::filesystem::path dir_;
    std::filesystem::path db_path_;
};

/// 首次建库：三张表存在，90 品种 + 3 交易所默认种子完整
TEST_F(TradingSessionsInitTest, FirstStartupCreatesTablesAndSeeds) {
    startup_init_database();
    SqliteProbe probe(db_path_);
    ASSERT_TRUE(probe.ok());
    EXPECT_EQ(probe.count("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                          "name='trading_sessions'"),
              1);
    EXPECT_EQ(probe.count("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                          "name='trading_session_segments'"),
              1);
    EXPECT_EQ(probe.count("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                          "name='auction_windows'"),
              1);
    EXPECT_EQ(probe.count("SELECT COUNT(*) FROM trading_sessions WHERE key_type='product'"), 90);
    EXPECT_EQ(probe.count("SELECT COUNT(*) FROM trading_sessions WHERE key_type='exchange'"), 3);
    // 品种级真实小节：rb = 夜盘 + 三个日盘，交易所 SHFE（墙钟秒：21:00 = 75600）
    EXPECT_EQ(probe.count("SELECT COUNT(*) FROM trading_session_segments WHERE key='rb'"), 4);
    EXPECT_EQ(probe.count("SELECT begin_sec FROM trading_session_segments WHERE key='rb' AND "
                          "seq=0"),
              75600);
    // wr 数据修正：只有一个 08:59 竞价窗口（源表误写 20:59）
    EXPECT_EQ(probe.count("SELECT COUNT(*) FROM auction_windows WHERE key='wr'"), 1);
    EXPECT_EQ(probe.count("SELECT begin_sec FROM auction_windows WHERE key='wr' AND seq=0"), 32340);
}

/// 二次启动：只补缺失 key，用户手改过的行保持不变（ADR 0071 决策 6 的版本更新策略）
TEST_F(TradingSessionsInitTest, SecondStartupKeepsUserEditsAndRestoresDeletedKeys) {
    startup_init_database();
    {
        SqliteProbe probe(db_path_);
        ASSERT_TRUE(probe.ok());
        ASSERT_EQ(probe.exec("UPDATE trading_session_segments SET begin_sec = 12345 WHERE key = "
                             "'rb' AND seq = 0"),
                  SQLITE_OK);
        ASSERT_EQ(probe.exec("DELETE FROM trading_sessions WHERE key = 'hc'"), SQLITE_OK);
        ASSERT_EQ(probe.exec("DELETE FROM trading_session_segments WHERE key = 'hc'"), SQLITE_OK);
        ASSERT_EQ(probe.exec("DELETE FROM auction_windows WHERE key = 'hc'"), SQLITE_OK);
    }
    // 重启一次 dzweb（同一文件再跑建库）
    startup_init_database();
    SqliteProbe probe(db_path_);
    ASSERT_TRUE(probe.ok());
    // 用户改过的行保留
    EXPECT_EQ(probe.count("SELECT begin_sec FROM trading_session_segments WHERE key='rb' AND "
                          "seq=0"),
              12345);
    // 被删掉的 key 补齐（只补缺失 key）
    EXPECT_EQ(probe.count("SELECT COUNT(*) FROM trading_sessions WHERE key='hc' AND "
                          "key_type='product'"),
              1);
    EXPECT_EQ(probe.count("SELECT COUNT(*) FROM trading_session_segments WHERE key='hc'"), 4);
    EXPECT_EQ(probe.count("SELECT COUNT(*) FROM trading_sessions WHERE key_type='product'"), 90);
}

}  // namespace
