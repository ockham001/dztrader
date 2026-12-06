/**
 * @file market_db_test.cpp
 * @brief 行情库（market.db）建库门面：WAL、三态（新建/已存在/改名重建）、小节播种
 *
 * 用真 SQLite 临时库（不是 mock）：本门面的全部价值就是「库文件的物理形态」——
 * `PRAGMA journal_mode` / `user_version` / sqlite_master / 种子行数，断言只针对这些
 * 外部可观察量。备份文件按 `read_file` 比对内容，锁竞争用例验证「健康库不被误改名」。
 */
#include <gtest/gtest.h>

#include <dztrader/marketstore/market_db.h>
#include <dztrader/marketstore/trading_sessions.h>

#include <sqlite3.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include "test_temp_dir.h"

namespace dztrader::marketstore {
namespace {

/// 文件全文（二进制）读取：验证改名保留内容用
std::string read_file(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

/// sqlite3 连接守卫（析构 finalize 一切；打开失败由用例 ASSERT）
class SqliteDb {
public:
    explicit SqliteDb(const std::filesystem::path& path, int flags = SQLITE_OPEN_READONLY) {
        if (sqlite3_open_v2(path.string().c_str(), &db_, flags, nullptr) != SQLITE_OK) {
            sqlite3_close(db_);
            db_ = nullptr;
        }
    }
    ~SqliteDb() {
        if (db_ != nullptr) {
            sqlite3_close(db_);
        }
    }
    SqliteDb(const SqliteDb&) = delete;
    SqliteDb& operator=(const SqliteDb&) = delete;

    [[nodiscard]] sqlite3* get() const noexcept { return db_; }
    [[nodiscard]] bool ok() const noexcept { return db_ != nullptr; }

private:
    sqlite3* db_ = nullptr;
};

/// 标量查询（int / text 两用；空结果 has_value=false）
struct Scalar {
    bool has_value = false;
    std::int64_t integer = 0;
    std::string text;
};

[[nodiscard]] Scalar query_scalar(sqlite3* db, const std::string& sql) {
    Scalar out;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        return out;
    }
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        out.has_value = true;
        out.integer = sqlite3_column_int64(stmt, 0);
        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        out.text = text != nullptr ? std::string(text) : std::string{};
    }
    sqlite3_finalize(stmt);
    return out;
}

[[nodiscard]] std::int64_t query_count(sqlite3* db, const std::string& sql) {
    const Scalar value = query_scalar(db, sql);
    return value.has_value ? value.integer : -1;
}

[[nodiscard]] int exec_sql(sqlite3* db, const std::string& sql) {
    return sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr);
}

class MarketDbTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_market_db_init");
        std::filesystem::remove_all(dir_);
        std::filesystem::create_directories(dir_);
        path_ = dir_ / "market.db";
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    /// `<path>.old-*` 备份文件（含 `-wal`/`-shm` 伴生文件）
    std::vector<std::filesystem::path> quarantine_backups() const {
        std::vector<std::filesystem::path> backups;
        const std::string prefix = path_.filename().string() + ".old-";
        std::error_code ec;
        for (const std::filesystem::directory_entry& entry :
             std::filesystem::directory_iterator(dir_, ec)) {
            const std::string name = entry.path().filename().string();
            if (name.rfind(prefix, 0) == 0) {
                backups.push_back(entry.path());
            }
        }
        return backups;
    }

    [[nodiscard]] int user_version() const {
        SqliteDb db(path_);
        if (!db.ok()) {
            return -1;
        }
        return static_cast<int>(query_scalar(db.get(), "PRAGMA user_version").integer);
    }

    [[nodiscard]] std::string journal_mode() const {
        SqliteDb db(path_);
        if (!db.ok()) {
            return {};
        }
        return query_scalar(db.get(), "PRAGMA journal_mode").text;
    }

    [[nodiscard]] bool table_exists(std::string_view name) const {
        SqliteDb db(path_);
        if (!db.ok()) {
            return false;
        }
        return query_count(db.get(),
                           "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='" +
                               std::string(name) + "'") == 1;
    }

    std::filesystem::path dir_;
    std::filesystem::path path_;
};

// ============================================================
// 新建
// ============================================================

TEST_F(MarketDbTest, FirstStartCreatesWalDbWithThreeTablesAndSeed) {
    const MarketDbInitReport report = ensure_market_db(path_);
    EXPECT_EQ(report.status, MarketDbInitReport::Status::Created);
    EXPECT_TRUE(report.backup_path.empty());
    EXPECT_TRUE(report.rebuild_reason.empty());

    // AC：`PRAGMA journal_mode` 为 wal（WAL 是库级持久属性，建库方设一次）
    EXPECT_EQ(journal_mode(), "wal");
    // AC：schema 版本从 1 起
    EXPECT_EQ(user_version(), kMarketSchemaVersion);

    // AC：三张 session 表已建出
    EXPECT_TRUE(table_exists("trading_sessions"));
    EXPECT_TRUE(table_exists("trading_session_segments"));
    EXPECT_TRUE(table_exists("auction_windows"));

    // AC：完成播种（90 品种 + 3 交易所默认）
    SqliteDb db(path_);
    ASSERT_TRUE(db.ok());
    EXPECT_EQ(
        query_count(db.get(), "SELECT COUNT(*) FROM trading_sessions WHERE key_type='product'"),
        90);
    EXPECT_EQ(
        query_count(db.get(), "SELECT COUNT(*) FROM trading_sessions WHERE key_type='exchange'"),
        3);
    // 真实品种级小节：rb = 夜盘 + 三个日盘（墙钟秒 21:00 = 75600）
    EXPECT_EQ(query_count(db.get(), "SELECT COUNT(*) FROM trading_session_segments WHERE key='rb'"),
              4);
    EXPECT_EQ(query_scalar(db.get(),
                           "SELECT begin_sec FROM trading_session_segments WHERE "
                           "key='rb' AND seq=0")
                  .integer,
              75600);
}

// ============================================================
// 已存在（幂等）
// ============================================================

TEST_F(MarketDbTest, RepeatedStartIsIdempotent) {
    (void)ensure_market_db(path_);
    const MarketDbInitReport second = ensure_market_db(path_);
    EXPECT_EQ(second.status, MarketDbInitReport::Status::Existing);
    EXPECT_EQ(second.previous_version, kMarketSchemaVersion);
    EXPECT_TRUE(second.backup_path.empty());
    EXPECT_EQ(user_version(), kMarketSchemaVersion);
    EXPECT_TRUE(quarantine_backups().empty());
}

/// 版本一致但表缺失：幂等建表自愈（可重试失败的库不该被当成重建对象）
TEST_F(MarketDbTest, MissingTablesInCurrentVersionDbAreSelfHealed) {
    {
        SqliteDb db(path_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
        ASSERT_TRUE(db.ok());
        ASSERT_EQ(exec_sql(db.get(), "PRAGMA user_version=1"), SQLITE_OK);
    }
    const MarketDbInitReport report = ensure_market_db(path_);
    EXPECT_EQ(report.status, MarketDbInitReport::Status::Existing);
    EXPECT_TRUE(table_exists("trading_sessions"));
    EXPECT_TRUE(table_exists("trading_session_segments"));
    EXPECT_TRUE(table_exists("auction_windows"));
}

/// 已存在库二次启动只补缺失 key，用户手改的行保持不动（ADR 0071 决策 6）
TEST_F(MarketDbTest, SeedOnlyFillsMissingKeysAndKeepsUserEdits) {
    (void)ensure_market_db(path_);
    {
        SqliteDb db(path_, SQLITE_OPEN_READWRITE);
        ASSERT_TRUE(db.ok());
        ASSERT_EQ(exec_sql(db.get(),
                           "UPDATE trading_session_segments SET begin_sec = 12345 "
                           "WHERE key = 'rb' AND seq = 0"),
                  SQLITE_OK);
        ASSERT_EQ(exec_sql(db.get(), "DELETE FROM trading_sessions WHERE key = 'hc'"), SQLITE_OK);
        ASSERT_EQ(exec_sql(db.get(), "DELETE FROM trading_session_segments WHERE key = 'hc'"),
                  SQLITE_OK);
        ASSERT_EQ(exec_sql(db.get(), "DELETE FROM auction_windows WHERE key = 'hc'"), SQLITE_OK);
    }
    const MarketDbInitReport report = ensure_market_db(path_);
    EXPECT_EQ(report.status, MarketDbInitReport::Status::Existing);

    SqliteDb db(path_);
    ASSERT_TRUE(db.ok());
    EXPECT_EQ(query_scalar(db.get(),
                           "SELECT begin_sec FROM trading_session_segments WHERE "
                           "key='rb' AND seq=0")
                  .integer,
              12345);
    EXPECT_EQ(query_count(db.get(),
                          "SELECT COUNT(*) FROM trading_sessions WHERE key='hc' AND "
                          "key_type='product'"),
              1);
    EXPECT_EQ(
        query_count(db.get(), "SELECT COUNT(*) FROM trading_sessions WHERE key_type='product'"),
        90);
}

// ============================================================
// 版本不符 / 损坏：改名保留 + 新建
// ============================================================

TEST_F(MarketDbTest, OldSchemaVersionIsRenamedAndRebuilt) {
    {
        SqliteDb db(path_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
        ASSERT_TRUE(db.ok());
        ASSERT_EQ(exec_sql(db.get(), "CREATE TABLE stg_legacy (id INTEGER PRIMARY KEY)"),
                  SQLITE_OK);
        ASSERT_EQ(exec_sql(db.get(), "PRAGMA user_version=7"), SQLITE_OK);
    }
    const MarketDbInitReport report = ensure_market_db(path_);
    EXPECT_EQ(report.status, MarketDbInitReport::Status::Rebuilt);
    EXPECT_EQ(report.previous_version, 7);
    EXPECT_EQ(report.rebuild_reason, "schema_version_mismatch");

    // 备份文件名不与已有文件冲突，且旧库内容原样保留（不删除）
    ASSERT_FALSE(report.backup_path.empty());
    ASSERT_TRUE(std::filesystem::exists(report.backup_path));
    {
        SqliteDb backup(report.backup_path);
        ASSERT_TRUE(backup.ok());
        EXPECT_EQ(query_scalar(backup.get(), "PRAGMA user_version").integer, 7);
        EXPECT_EQ(query_count(backup.get(),
                              "SELECT COUNT(*) FROM sqlite_master WHERE "
                              "type='table' AND name='stg_legacy'"),
                  1);
    }
    // 新库为当前 schema 版本，旧表不再存在
    EXPECT_EQ(user_version(), kMarketSchemaVersion);
    EXPECT_TRUE(table_exists("trading_sessions"));
    EXPECT_FALSE(table_exists("stg_legacy"));
}

/// 备份文件名不与已有文件冲突：预先占住本次会生成的 `.old-<ts>` 候选名
TEST_F(MarketDbTest, BackupNameDoesNotCollideWithExistingFiles) {
    {
        SqliteDb db(path_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
        ASSERT_TRUE(db.ok());
        ASSERT_EQ(exec_sql(db.get(), "PRAGMA user_version=2"), SQLITE_OK);
    }
    // 先跑一次拿到真实备份名，再复原一份同版本的旧库，令第二次的候选名撞上第一次的备份
    const MarketDbInitReport first = ensure_market_db(path_);
    ASSERT_EQ(first.status, MarketDbInitReport::Status::Rebuilt);
    ASSERT_TRUE(std::filesystem::exists(first.backup_path));
    const std::string first_backup_content = read_file(first.backup_path);

    // 复原旧库（版本不符）
    std::filesystem::remove(path_);
    {
        SqliteDb db(path_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
        ASSERT_TRUE(db.ok());
        ASSERT_EQ(exec_sql(db.get(), "PRAGMA user_version=2"), SQLITE_OK);
    }
    const MarketDbInitReport second = ensure_market_db(path_);
    ASSERT_EQ(second.status, MarketDbInitReport::Status::Rebuilt);
    // 第二个备份必须存在且不等于第一个（不覆盖既有备份）
    EXPECT_TRUE(std::filesystem::exists(second.backup_path));
    EXPECT_NE(second.backup_path, first.backup_path);
    EXPECT_EQ(read_file(first.backup_path), first_backup_content);
}

TEST_F(MarketDbTest, CorruptFileIsRenamedAndRebuilt) {
    const std::string garbage = "not a sqlite database";
    {
        std::ofstream out(path_, std::ios::binary | std::ios::trunc);
        out.write(garbage.data(), static_cast<std::streamsize>(garbage.size()));
    }
    const MarketDbInitReport report = ensure_market_db(path_);
    EXPECT_EQ(report.status, MarketDbInitReport::Status::Rebuilt);
    EXPECT_EQ(report.previous_version, -1);
    EXPECT_EQ(report.rebuild_reason, "corrupt_or_unreadable");
    ASSERT_TRUE(std::filesystem::exists(report.backup_path));
    // 坏库原样保留（不删除、不覆盖）
    EXPECT_EQ(read_file(report.backup_path), garbage);
    EXPECT_EQ(user_version(), kMarketSchemaVersion);
}

// ============================================================
// 可重试失败：不改名、不建库
// ============================================================

TEST_F(MarketDbTest, NonRegularFilePathIsRetryableAndNeverQuarantined) {
    std::filesystem::create_directories(path_);
    try {
        (void)ensure_market_db(path_);
        FAIL() << "ensure_market_db accepted a non-regular file path";
    } catch (const std::runtime_error& e) {
        const std::string message = e.what();
        EXPECT_NE(message.find("not a regular file"), std::string::npos) << message;
        EXPECT_NE(message.find(path_.string()), std::string::npos) << message;
    }
    EXPECT_TRUE(std::filesystem::is_directory(path_));
    EXPECT_TRUE(quarantine_backups().empty());
}

/// 并发写者持锁：健康库不得被误判损坏改名（建库门面按可重试抛错）
TEST_F(MarketDbTest, LockedDatabaseIsRetryableAndNeverQuarantined) {
    (void)ensure_market_db(path_);
    // WAL 下 BEGIN EXCLUSIVE 不阻塞读者；切回 rollback journal 后另一连接持 EXCLUSIVE
    // 才能确定性触发探测的 SQLITE_BUSY。
    {
        SqliteDb db(path_, SQLITE_OPEN_READWRITE);
        ASSERT_TRUE(db.ok());
        EXPECT_EQ(query_scalar(db.get(), "PRAGMA journal_mode=DELETE").text, "delete");
    }
    ASSERT_FALSE(std::filesystem::exists(path_.string() + "-wal"));

    SqliteDb locker(path_, SQLITE_OPEN_READWRITE);
    ASSERT_TRUE(locker.ok());
    ASSERT_EQ(exec_sql(locker.get(), "BEGIN EXCLUSIVE"), SQLITE_OK);
    try {
        (void)ensure_market_db(path_);
        FAIL() << "ensure_market_db did not report the exclusive lock as retryable";
    } catch (const std::runtime_error& e) {
        const std::string message = e.what();
        EXPECT_TRUE(message.find("busy") != std::string::npos ||
                    message.find("locked") != std::string::npos)
            << message;
        EXPECT_NE(message.find("retryable"), std::string::npos) << message;
    }
    EXPECT_TRUE(std::filesystem::is_regular_file(path_));
    EXPECT_TRUE(quarantine_backups().empty());

    ASSERT_EQ(exec_sql(locker.get(), "ROLLBACK"), SQLITE_OK);
    const MarketDbInitReport report = ensure_market_db(path_);
    EXPECT_EQ(report.status, MarketDbInitReport::Status::Existing);
    EXPECT_EQ(user_version(), kMarketSchemaVersion);
}

// ============================================================
// 改名保留：主文件 + WAL 伴生文件
// ============================================================

TEST_F(MarketDbTest, QuarantineRenamesMainFileAndSidecars) {
    (void)ensure_market_db(path_);
    // 模拟 WAL 伴生文件（连接已关闭）：主文件 + -wal/-shm 必须一起改名保留，不删除
    const std::string wal_content = "wal sidecar content";
    const std::string shm_content = "shm sidecar content";
    {
        std::ofstream out(path_.string() + "-wal", std::ios::binary | std::ios::trunc);
        out.write(wal_content.data(), static_cast<std::streamsize>(wal_content.size()));
    }
    {
        std::ofstream out(path_.string() + "-shm", std::ios::binary | std::ios::trunc);
        out.write(shm_content.data(), static_cast<std::streamsize>(shm_content.size()));
    }
    const std::uintmax_t main_size = std::filesystem::file_size(path_);

    const std::string backup = quarantine_market_db(path_);

    EXPECT_EQ(backup.rfind(path_.string() + ".old-", 0), 0u);
    EXPECT_FALSE(std::filesystem::exists(path_));
    ASSERT_TRUE(std::filesystem::exists(backup));
    EXPECT_EQ(std::filesystem::file_size(backup), main_size);
    EXPECT_FALSE(std::filesystem::exists(path_.string() + "-wal"));
    EXPECT_FALSE(std::filesystem::exists(path_.string() + "-shm"));
    EXPECT_EQ(read_file(backup + "-wal"), wal_content);
    EXPECT_EQ(read_file(backup + "-shm"), shm_content);
}

}  // namespace
}  // namespace dztrader::marketstore
