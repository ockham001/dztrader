/**
 * @file market_db_test.cpp
 * @brief 行情库（market.db）建库门面：WAL、三态（新建/已存在/改名重建）、四张表、小节播种
 *
 * 用真 SQLite 临时库（不是 mock）：本门面的全部价值就是「库文件的物理形态」——
 * `PRAGMA journal_mode` / `user_version` / sqlite_master / 种子行数，断言只针对这些
 * 外部可观察量。备份文件按 `read_file` 比对内容，锁竞争用例验证「健康库不被误改名」。
 */
#include <gtest/gtest.h>

#include <dztrader/marketstore/market_db.h>
#include <dztrader/marketstore/trading_sessions.h>

#include <sqlite3.h>

#include <chrono>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "sqlite_probe.h"
#include "test_temp_dir.h"

namespace dztrader::marketstore {
namespace {

using test::exec_sql;
using test::query_count;
using test::query_scalar;
using test::SqliteDb;

/// 文件全文（二进制）读取：验证改名保留内容用
std::string read_file(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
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

    // 断言助手一律只读打开：读不到就返回空态，绝不能顺手把库建出来
    [[nodiscard]] int user_version() const {
        SqliteDb db(path_, SQLITE_OPEN_READONLY);
        if (!db.ok()) {
            return -1;
        }
        return static_cast<int>(query_scalar(db.get(), "PRAGMA user_version").integer);
    }

    [[nodiscard]] std::string journal_mode() const {
        SqliteDb db(path_, SQLITE_OPEN_READONLY);
        if (!db.ok()) {
            return {};
        }
        return query_scalar(db.get(), "PRAGMA journal_mode").text;
    }

    [[nodiscard]] bool table_exists(std::string_view name) const {
        SqliteDb db(path_, SQLITE_OPEN_READONLY);
        return db.ok() && test::table_exists(db.get(), name);
    }

    std::filesystem::path dir_;
    std::filesystem::path path_;
};

// ============================================================
// 新建
// ============================================================

TEST_F(MarketDbTest, FirstStartCreatesWalDbWithAllTablesAndSeed) {
    const MarketDbInitReport report = ensure_market_db(path_);
    EXPECT_EQ(report.status, MarketDbInitReport::Status::Created);
    EXPECT_TRUE(report.backup_path.empty());
    EXPECT_TRUE(report.rebuild_reason.empty());

    // AC：`PRAGMA journal_mode` 为 wal（WAL 是库级持久属性，建库方设一次）
    EXPECT_EQ(journal_mode(), "wal");
    // AC：schema 版本从 1 起
    EXPECT_EQ(user_version(), kMarketSchemaVersion);

    // AC（#646）：合约字典表与 4 个单列索引一并建出（声明 = 行情存储层单源）
    EXPECT_TRUE(table_exists("instruments"));
    {
        SqliteDb db(path_, SQLITE_OPEN_READONLY);
        ASSERT_TRUE(db.ok());
        EXPECT_EQ(
            query_scalar(db.get(), "SELECT COUNT(*) FROM pragma_table_info('instruments')").integer,
            15);
        EXPECT_EQ(query_scalar(db.get(),
                               "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name IN "
                               "('idx_instruments_list_date','idx_instruments_product_id',"
                               "'idx_instruments_underlying_id','idx_instruments_product_class')")
                      .integer,
                  4);
        // 合约表默认是空表（`sync_instruments` 默认关闭）：库与表必须存在、数据可以没有。
        EXPECT_EQ(query_scalar(db.get(), "SELECT COUNT(*) FROM instruments").integer, 0);
    }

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
        ASSERT_EQ(
            exec_sql(db.get(), std::format("PRAGMA user_version={}", kMarketSchemaVersion).c_str()),
            SQLITE_OK);
    }
    const MarketDbInitReport report = ensure_market_db(path_);
    EXPECT_EQ(report.status, MarketDbInitReport::Status::Existing);
    EXPECT_TRUE(table_exists("instruments"));
    EXPECT_TRUE(table_exists("trading_sessions"));
    EXPECT_TRUE(table_exists("trading_session_segments"));
    EXPECT_TRUE(table_exists("auction_windows"));
}

/// 版本一致但**合约表被手工删掉**：幂等建表自愈补建（不触发整体重建，数据不丢）
TEST_F(MarketDbTest, MissingInstrumentsTableInCurrentVersionDbIsSelfHealed) {
    (void)ensure_market_db(path_);
    {
        SqliteDb db(path_, SQLITE_OPEN_READWRITE);
        ASSERT_TRUE(db.ok());
        ASSERT_EQ(exec_sql(db.get(), "DROP TABLE instruments"), SQLITE_OK);
    }
    ASSERT_FALSE(table_exists("instruments"));

    const MarketDbInitReport report = ensure_market_db(path_);
    EXPECT_EQ(report.status, MarketDbInitReport::Status::Existing);
    EXPECT_TRUE(table_exists("instruments"));
    // 小节种子不被这次自愈影响（版本一致时只补缺失，不重播）
    SqliteDb db(path_, SQLITE_OPEN_READONLY);
    ASSERT_TRUE(db.ok());
    EXPECT_EQ(
        query_count(db.get(), "SELECT COUNT(*) FROM trading_sessions WHERE key_type='product'"),
        90);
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

/// AC（#646）：行情库 schema 版本从 1 升到 2——v1 旧库（只有三张交易小节表）按
/// 「改名保留 + 新建」处理，新库带合约表与 4 个索引，旧库内容原样留在备份里。
TEST_F(MarketDbTest, OldV1DatabaseIsRenamedAndRebuiltWithInstrumentsTable) {
    {
        SqliteDb db(path_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
        ASSERT_TRUE(db.ok());
        ASSERT_EQ(exec_sql(db.get(), "CREATE TABLE stg_v1_marker (id INTEGER PRIMARY KEY)"),
                  SQLITE_OK);
        ASSERT_EQ(exec_sql(db.get(), "PRAGMA user_version=1"), SQLITE_OK);
    }
    const MarketDbInitReport report = ensure_market_db(path_);
    EXPECT_EQ(report.status, MarketDbInitReport::Status::Rebuilt);
    EXPECT_EQ(report.previous_version, 1);
    EXPECT_EQ(report.rebuild_reason, "schema_version_mismatch");
    ASSERT_FALSE(report.backup_path.empty());
    ASSERT_TRUE(std::filesystem::exists(report.backup_path));

    EXPECT_EQ(user_version(), 2);
    EXPECT_TRUE(table_exists("instruments"));
    EXPECT_FALSE(table_exists("stg_v1_marker"));
    {
        SqliteDb db(path_, SQLITE_OPEN_READONLY);
        ASSERT_TRUE(db.ok());
        EXPECT_EQ(query_scalar(db.get(),
                               "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name IN "
                               "('idx_instruments_list_date','idx_instruments_product_id',"
                               "'idx_instruments_underlying_id','idx_instruments_product_class')")
                      .integer,
                  4);
    }
}

/// 备份文件名不与已有文件冲突。
///
/// 确定性构造：把**当前秒附近的整个候选名窗口**都占住（`<path>.old-<ts>` 及其
/// `-1`/`-2` 后缀，覆盖 now-5..now+5 秒），于是无论调用落在哪一秒，第一个候选名都必然
/// 已被占用，函数必须走到递增后缀分支。断言的是外部可观察结果：既有文件一个都不被覆盖，
/// 旧库内容落到一个全新的备份路径里。
TEST_F(MarketDbTest, BackupNameDoesNotCollideWithExistingFiles) {
    constexpr int kWindowSeconds = 5;
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::vector<std::filesystem::path> occupied;
    for (int delta = -kWindowSeconds; delta <= kWindowSeconds; ++delta) {
        std::tm local{};
        const std::time_t t = now + delta;
#ifdef _WIN32
        localtime_s(&local, &t);
#else
        localtime_r(&t, &local);
#endif
        const std::string stamp =
            std::format("{:04d}{:02d}{:02d}-{:02d}{:02d}{:02d}", local.tm_year + 1900,
                        local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec);
        // 基础名 + 两个后缀各占一个，内容唯一以便验证「未被覆盖」
        for (const std::string suffix : {"", "-1", "-2"}) {
            const std::filesystem::path candidate =
                std::string(path_.string()) + ".old-" + stamp + suffix;
            std::ofstream out(candidate, std::ios::binary | std::ios::trunc);
            out << "occupied:" << stamp << suffix;
            out.close();
            occupied.push_back(candidate);
        }
    }
    ASSERT_FALSE(occupied.empty());

    // 造一份版本不符的旧库，触发「改名保留 + 新建」
    {
        SqliteDb db(path_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
        ASSERT_TRUE(db.ok());
        ASSERT_EQ(exec_sql(db.get(), "PRAGMA user_version=1"), SQLITE_OK);
    }

    const MarketDbInitReport report = ensure_market_db(path_);
    ASSERT_EQ(report.status, MarketDbInitReport::Status::Rebuilt);
    ASSERT_FALSE(report.backup_path.empty());

    // 1) 备份落在一个**未被占用**的新名字上（不与任何既有文件重名）
    EXPECT_TRUE(std::filesystem::exists(report.backup_path));
    for (const auto& candidate : occupied) {
        EXPECT_NE(std::filesystem::path(report.backup_path), candidate)
            << "backup reused an occupied name: " << candidate.string();
    }
    // 2) 所有被占用的文件内容原样保留（没有覆盖）
    for (const auto& candidate : occupied) {
        ASSERT_TRUE(std::filesystem::exists(candidate)) << candidate.string();
        const std::string content = read_file(candidate);
        EXPECT_TRUE(content.rfind("occupied:", 0) == 0) << candidate.string() << " => " << content;
    }
    // 3) 旧库内容确实被保留到备份里（不是被删掉）
    EXPECT_FALSE(read_file(report.backup_path).empty());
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
