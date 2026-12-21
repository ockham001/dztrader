/**
 * @file strategy_db_test.cpp
 * @brief master 启动期策略库初始化：建库 / 幂等 / 改名重建 / 失败不阻塞启动（ADR 0090 决策 4）。
 */
#include "scoped_home.h"
#include "strategy_db.h"

#include <dztrader/core/path.h>
#include <dztrader/platform/strategy_io.h>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>

namespace dztrader::master {
namespace {

using platform::StrategyDbInitReport;
using test::ScopedHome;

std::string read_file_bytes(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

void write_file_bytes(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

class StrategyDbStartupTest : public ::testing::Test {
protected:
    void SetUp() override {
        home_ = std::make_unique<ScopedHome>("dz_strategy_db_test");
        path_ = dztrader::paths::strategy_db();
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

TEST_F(StrategyDbStartupTest, FirstStartCreatesWalSchemaIndexesAndVersion) {
    const StrategyDbStartupResult result = initialize_strategy_db();
    ASSERT_TRUE(result.ok) << result.error;
    EXPECT_EQ(result.report.status, StrategyDbInitReport::Status::Created);
    EXPECT_TRUE(result.error.empty());

    // 路径单一真相源：strategy.db 与 trade/platform/market 同级
    EXPECT_EQ(path_, dztrader::paths::db() / "strategy.db");
    ASSERT_TRUE(std::filesystem::exists(path_));

    EXPECT_EQ(journal_mode(), "wal");
    EXPECT_EQ(user_version(), platform::kStrategySchemaVersion);
    EXPECT_EQ(query_int("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                        "name='strategy_io'"),
              1);
    EXPECT_EQ(query_int("SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name IN "
                        "('idx_strategy_io_sid_id','idx_strategy_io_ts')"),
              2);
}

TEST_F(StrategyDbStartupTest, RepeatedStartIsIdempotentAndWritesNothing) {
    const StrategyDbStartupResult first = initialize_strategy_db();
    ASSERT_TRUE(first.ok) << first.error;
    EXPECT_EQ(first.report.status, StrategyDbInitReport::Status::Created);

    const std::string bytes_before = read_file_bytes(path_);
    const auto mtime_before = std::filesystem::last_write_time(path_);
    const StrategyDbStartupResult second = initialize_strategy_db();
    ASSERT_TRUE(second.ok) << second.error;
    EXPECT_EQ(second.report.status, StrategyDbInitReport::Status::Existing);
    EXPECT_EQ(second.report.previous_version, platform::kStrategySchemaVersion);
    EXPECT_TRUE(second.report.backup_path.empty());
    EXPECT_TRUE(second.report.rebuild_reason.empty());
    EXPECT_EQ(read_file_bytes(path_), bytes_before);
    EXPECT_EQ(std::filesystem::last_write_time(path_), mtime_before);
}

TEST_F(StrategyDbStartupTest, OldVersionDbIsRenamedAndRebuilt) {
    std::filesystem::create_directories(path_.parent_path());
    {
        SQLite::Database db(path_.string(), SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        db.exec("CREATE TABLE legacy(id INTEGER); PRAGMA user_version=9");
    }
    const StrategyDbStartupResult result = initialize_strategy_db();
    ASSERT_TRUE(result.ok) << result.error;
    EXPECT_EQ(result.report.status, StrategyDbInitReport::Status::Rebuilt);
    EXPECT_EQ(result.report.previous_version, 9);
    EXPECT_EQ(result.report.rebuild_reason, "schema_version_mismatch");
    ASSERT_FALSE(result.report.backup_path.empty());
    EXPECT_TRUE(std::filesystem::exists(result.report.backup_path));
    EXPECT_EQ(user_version(), platform::kStrategySchemaVersion);
}

TEST_F(StrategyDbStartupTest, CorruptDbAndSidecarsAreRenamedThenRebuilt) {
    std::filesystem::create_directories(path_.parent_path());
    write_file_bytes(path_, "this is not a sqlite database file");
    write_file_bytes(std::string(path_.string()) + "-wal", "old-wal-bytes");
    write_file_bytes(std::string(path_.string()) + "-shm", "old-shm-bytes");

    const StrategyDbStartupResult result = initialize_strategy_db();
    ASSERT_TRUE(result.ok) << result.error;
    EXPECT_EQ(result.report.status, StrategyDbInitReport::Status::Rebuilt);
    EXPECT_EQ(result.report.previous_version, -1);
    EXPECT_EQ(result.report.rebuild_reason, "corrupt_or_unreadable");
    ASSERT_FALSE(result.report.backup_path.empty());
    EXPECT_TRUE(std::filesystem::exists(result.report.backup_path));
    EXPECT_TRUE(std::filesystem::exists(result.report.backup_path + "-wal"));
    EXPECT_TRUE(std::filesystem::exists(result.report.backup_path + "-shm"));
    // 唯 SQLite 只读探测可能在关闭前初始化 -shm；这里只钉住「连同伴生文件一起改名保留」。
    EXPECT_FALSE(read_file_bytes(result.report.backup_path + "-wal").empty());
    EXPECT_FALSE(read_file_bytes(result.report.backup_path + "-shm").empty());
    EXPECT_EQ(user_version(), platform::kStrategySchemaVersion);
    EXPECT_EQ(query_int("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                        "name='strategy_io'"),
              1);
}

TEST_F(StrategyDbStartupTest, MissingTableWithMatchingVersionIsRebuilt) {
    std::filesystem::create_directories(path_.parent_path());
    {
        SQLite::Database db(path_.string(), SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        db.exec("PRAGMA user_version=1");
    }
    const StrategyDbStartupResult result = initialize_strategy_db();
    ASSERT_TRUE(result.ok) << result.error;
    EXPECT_EQ(result.report.status, StrategyDbInitReport::Status::Rebuilt);
    EXPECT_EQ(result.report.previous_version, 1);
    EXPECT_EQ(result.report.rebuild_reason, "corrupt_or_unreadable");
    EXPECT_TRUE(std::filesystem::exists(result.report.backup_path));
    EXPECT_EQ(query_int("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                        "name='strategy_io'"),
              1);
}

TEST_F(StrategyDbStartupTest, UnavailablePathFailsWithoutThrowing) {
    std::filesystem::create_directories(path_);
    ASSERT_TRUE(std::filesystem::is_directory(path_));

    StrategyDbStartupResult result;
    EXPECT_NO_THROW(result = initialize_strategy_db());
    EXPECT_FALSE(result.ok);
    EXPECT_FALSE(result.error.empty());
    EXPECT_NE(result.error.find(path_.string()), std::string::npos) << result.error;
    // 用户的目录未被改名/删除，也没有半建出库文件
    EXPECT_TRUE(std::filesystem::is_directory(path_));
    EXPECT_FALSE(std::filesystem::is_regular_file(path_));
}

TEST_F(StrategyDbStartupTest, RecoveryAfterFailureCreatesDb) {
    std::filesystem::create_directories(path_);
    StrategyDbStartupResult failed;
    ASSERT_NO_THROW(failed = initialize_strategy_db());
    ASSERT_FALSE(failed.ok);

    std::filesystem::remove_all(path_);
    StrategyDbStartupResult recovered;
    ASSERT_NO_THROW(recovered = initialize_strategy_db());
    EXPECT_TRUE(recovered.ok) << recovered.error;
    EXPECT_EQ(recovered.report.status, StrategyDbInitReport::Status::Created);
    EXPECT_EQ(user_version(), platform::kStrategySchemaVersion);
}

}  // namespace
}  // namespace dztrader::master
