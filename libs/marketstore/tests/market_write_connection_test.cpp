/**
 * @file market_write_connection_test.cpp
 * @brief 行情库写连接打开语义（#818）：只打开既有库、绝不建库、写者档等锁、`user_version`
 *        校验与错误分类（`NotFound` / `OpenFailed` / `SchemaMismatch` / `ProbeFailed`）
 *
 * 一律用真 SQLite 库：本类的全部价值就是**库文件的物理打开语义**——断言同时看
 * `Status` / `sqlite_code()` 与「文件是否被创建 / 修改 / 改名」，因为「打开失败」不等于
 * 「没碰过库」。建库一律走真实建库门面 `ensure_market_db()`（不手抄 DDL），锁竞争用例与
 * dzweb 删除路径的 busy 用例同一构造（WAL 先切回 rollback journal，`BEGIN EXCLUSIVE`
 * 才确定性阻塞探测）。
 */
#include <gtest/gtest.h>
#include <sqlite3.h>

#include <SQLiteCpp/Database.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <dztrader/marketstore/market_db.h>
#include <dztrader/marketstore/market_write_connection.h>

#include "sqlite_probe.h"
#include "test_temp_dir.h"

namespace dztrader::marketstore {
namespace {

using test::exec_sql;
using test::query_count;
using test::query_scalar;
using test::SqliteDb;

/// `<db>.old-*` 备份文件（改名重建的痕迹）：写连接**只打开**既有库，任何备份都说明它
/// 越界做了建库门面的职责（ADR 0073 决策 4）。
std::vector<std::filesystem::path> quarantine_backups(const std::filesystem::path& dir,
                                                      const std::filesystem::path& db_path) {
    const std::string prefix = db_path.filename().string() + ".old-";
    std::vector<std::filesystem::path> backups;
    std::error_code ec;
    for (const std::filesystem::directory_entry& entry :
         std::filesystem::directory_iterator(dir, ec)) {
        if (entry.path().filename().string().rfind(prefix, 0) == 0) {
            backups.push_back(entry.path());
        }
    }
    return backups;
}

class MarketWriteConnectionTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_marketstore_write_connection");
        std::filesystem::remove_all(dir_);
        std::filesystem::create_directories(dir_);
        path_ = dir_ / "market.db";
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    /// 建一份真行情库（WAL / 四张表 / 小节种子 / 当前 schema 版本）
    void create_db() {
        ASSERT_EQ(ensure_market_db(path_).status, MarketDbInitReport::Status::Created);
    }

    std::filesystem::path dir_;
    std::filesystem::path path_;
};

// ============================================================
// 不存在 / 空路径：NotFound，且绝不创建
// ============================================================

TEST_F(MarketWriteConnectionTest, MissingDatabaseIsNotFoundAndNeverCreated) {
    ASSERT_FALSE(std::filesystem::exists(path_));

    const MarketWriteConnection conn = MarketWriteConnection::open_existing(path_, 50);

    EXPECT_EQ(conn.status(), MarketWriteConnection::Status::NotFound);
    EXPECT_FALSE(conn.connected());
    EXPECT_EQ(conn.sqlite_code(), 0);
    EXPECT_EQ(conn.handle(), nullptr);
    // 闸门语义（契约 rest §2.11.5 / ADR 0073 决策 4）：调用后库文件与 WAL 伴生文件都不存在。
    EXPECT_FALSE(std::filesystem::exists(path_));
    EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(path_.string() + "-wal")));
    EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(path_.string() + "-shm")));
    EXPECT_TRUE(std::filesystem::is_empty(dir_));
}

TEST_F(MarketWriteConnectionTest, EmptyPathIsNotFound) {
    const MarketWriteConnection conn =
        MarketWriteConnection::open_existing(std::filesystem::path{}, 50);

    EXPECT_EQ(conn.status(), MarketWriteConnection::Status::NotFound);
    EXPECT_FALSE(conn.connected());
    EXPECT_EQ(conn.sqlite_code(), 0);
    EXPECT_EQ(conn.handle(), nullptr);
    // 空路径不打开任何文件：临时目录里不会出现任何新文件（含 -wal / -shm）。
    EXPECT_TRUE(std::filesystem::is_empty(dir_));
}

/// 闸门语义的第二个形态：父目录也不存在。建库门面会建父目录 + 库文件；写连接只打开
/// 既有库，**连父目录都不能建**（放在目录一侧断言，避免与存在性检查混在一个用例里）。
TEST_F(MarketWriteConnectionTest, RefusesToCreateDatabaseOrItsParentDirectory) {
    const std::filesystem::path nested = dir_ / "missing-parent" / "market.db";

    const MarketWriteConnection conn = MarketWriteConnection::open_existing(nested, 50);

    EXPECT_EQ(conn.status(), MarketWriteConnection::Status::NotFound);
    EXPECT_FALSE(conn.connected());
    EXPECT_FALSE(std::filesystem::exists(nested));
    EXPECT_FALSE(std::filesystem::exists(nested.parent_path()));
}

// ============================================================
// 非 SQLite 文件：探测失败，扩展码主码 = SQLITE_NOTADB
// ============================================================

TEST_F(MarketWriteConnectionTest, NonSqliteFileIsProbeFailedWithNotadb) {
    const std::string garbage = "this is not a sqlite database";
    {
        std::ofstream out(path_, std::ios::binary | std::ios::trunc);
        out.write(garbage.data(), static_cast<std::streamsize>(garbage.size()));
    }
    ASSERT_TRUE(std::filesystem::exists(path_));

    const MarketWriteConnection conn = MarketWriteConnection::open_existing(path_, 50);

    // `sqlite3_open_v2` 是惰性的：坏文件只在首次读页（user_version 探测）暴露，归 ProbeFailed。
    EXPECT_EQ(conn.status(), MarketWriteConnection::Status::ProbeFailed);
    EXPECT_FALSE(conn.connected());
    EXPECT_EQ(conn.sqlite_code() & 0xFF, SQLITE_NOTADB);
    EXPECT_EQ(conn.handle(), nullptr);
    // 坏文件原样保留：不删、不改名、不覆盖（不重建）。
    EXPECT_EQ(std::filesystem::file_size(path_), garbage.size());
    EXPECT_TRUE(quarantine_backups(dir_, path_).empty());
}

// ============================================================
// schema 版本不符：SchemaMismatch，且库未被修改
// ============================================================

TEST_F(MarketWriteConnectionTest, SchemaMismatchKeepsDatabaseUntouched) {
    create_db();
    {
        SqliteDb db(path_);
        ASSERT_TRUE(db.ok());
        // 真实的合约行 + 不符的版本：两者都必须原样保留。
        ASSERT_EQ(exec_sql(db.get(),
                           "INSERT INTO instruments(instrument_id, exchange_id, product_class,"
                           " contract_size, step_size, price_tick, list_date, last_trade_date,"
                           " gateway) VALUES ('probe_818','SHFE','futures',10.0,1.0,1.0,"
                           "'2026-01-01','2026-12-31','test')"),
                  SQLITE_OK);
        ASSERT_EQ(exec_sql(db.get(), "PRAGMA user_version=99"), SQLITE_OK);
    }

    const MarketWriteConnection conn = MarketWriteConnection::open_existing(path_, 50);

    EXPECT_EQ(conn.status(), MarketWriteConnection::Status::SchemaMismatch);
    EXPECT_FALSE(conn.connected());
    EXPECT_EQ(conn.sqlite_code(), 0);
    EXPECT_EQ(conn.handle(), nullptr);

    // 版本不符只回状态：不改 user_version、不删行、不改名重建。
    {
        SqliteDb db(path_, SQLITE_OPEN_READONLY);
        ASSERT_TRUE(db.ok());
        EXPECT_EQ(query_scalar(db.get(), "PRAGMA user_version").integer, 99);
        EXPECT_EQ(query_count(db.get(), "SELECT COUNT(*) FROM instruments"), 1);
        EXPECT_EQ(query_count(db.get(), "SELECT COUNT(*) FROM trading_sessions"), 93);
    }
    EXPECT_TRUE(quarantine_backups(dir_, path_).empty());
}

/// 期望版本是入参（#820 的导入提交可能按自己的期望版本校验）：同一条既有库传错期望值
/// 也必须落 `SchemaMismatch`，而不是按当前版本放行。
TEST_F(MarketWriteConnectionTest, CustomExpectedVersionIsEnforced) {
    create_db();

    const MarketWriteConnection mismatch =
        MarketWriteConnection::open_existing(path_, 50, kMarketSchemaVersion + 1);
    EXPECT_EQ(mismatch.status(), MarketWriteConnection::Status::SchemaMismatch);
    EXPECT_FALSE(mismatch.connected());

    const MarketWriteConnection matched =
        MarketWriteConnection::open_existing(path_, 50, kMarketSchemaVersion);
    EXPECT_EQ(matched.status(), MarketWriteConnection::Status::Connected);
}

// ============================================================
// 正常库：Connected，handle() / database() 可用
// ============================================================

TEST_F(MarketWriteConnectionTest, ExistingDatabaseIsConnectedWithUsableHandles) {
    create_db();

    MarketWriteConnection conn = MarketWriteConnection::open_existing(path_, 15000);

    ASSERT_EQ(conn.status(), MarketWriteConnection::Status::Connected);
    ASSERT_TRUE(conn.connected());
    EXPECT_EQ(conn.sqlite_code(), 0);
    ASSERT_NE(conn.handle(), nullptr);
    // 两种视图指向同一条连接：`database()` 可直接交给 bind_instrument 系接口，裸句柄走 C API。
    EXPECT_EQ(conn.database().getHandle(), conn.handle());
    EXPECT_EQ(query_scalar(conn.handle(), "PRAGMA user_version").integer, kMarketSchemaVersion);
    EXPECT_EQ(conn.database().execAndGet("SELECT COUNT(*) FROM instruments").getInt(), 0);
}

// ============================================================
// 打开失败：OpenFailed + 底层错误码
// ============================================================

TEST_F(MarketWriteConnectionTest, DirectoryPathIsOpenFailedWithCantOpen) {
    // 路径存在但不是可用的 SQLite 库（目录）：存在性检查通过，`sqlite3_open_v2` 失败 →
    // OpenFailed + SQLITE_CANTOPEN（打开失败分类与收敛前的裸 C API 实现同一口径）。
    ASSERT_TRUE(std::filesystem::create_directories(path_));
    const MarketWriteConnection conn = MarketWriteConnection::open_existing(path_, 50);
    EXPECT_EQ(conn.status(), MarketWriteConnection::Status::OpenFailed);
    EXPECT_FALSE(conn.connected());
    EXPECT_EQ(conn.sqlite_code() & 0xFF, SQLITE_CANTOPEN);
}

// ============================================================
// 等锁：ProbeFailed + 主码 busy
// ============================================================

TEST_F(MarketWriteConnectionTest, BusyDatabaseIsProbeFailedWithBusy) {
    create_db();
    // WAL 下写者之间串行、但不阻塞读；`BEGIN EXCLUSIVE` 只在 rollback journal 模式下
    // 阻塞读者（与 dzweb 删除路径的 busy 用例同一构造）。
    {
        SqliteDb db(path_);
        ASSERT_TRUE(db.ok());
        EXPECT_EQ(query_scalar(db.get(), "PRAGMA journal_mode=DELETE").text, "delete");
    }
    ASSERT_FALSE(std::filesystem::exists(std::filesystem::path(path_.string() + "-wal")));

    SqliteDb locker(path_, SQLITE_OPEN_READWRITE);
    ASSERT_TRUE(locker.ok());
    ASSERT_EQ(exec_sql(locker.get(), "BEGIN EXCLUSIVE"), SQLITE_OK);

    {
        // 注入 50 ms 等锁档（生产 15 s）：排他锁下 `PRAGMA user_version` 探测等不到锁。
        const MarketWriteConnection conn = MarketWriteConnection::open_existing(path_, 50);
        EXPECT_EQ(conn.status(), MarketWriteConnection::Status::ProbeFailed);
        EXPECT_FALSE(conn.connected());
        EXPECT_EQ(conn.sqlite_code() & 0xFF, SQLITE_BUSY);
    }
    ASSERT_EQ(exec_sql(locker.get(), "ROLLBACK"), SQLITE_OK);

    // 锁释放后同一路径正常可用：失败只来自等锁，不是库坏了、也没被误判重建。
    const MarketWriteConnection conn = MarketWriteConnection::open_existing(path_, 50);
    EXPECT_EQ(conn.status(), MarketWriteConnection::Status::Connected);
    EXPECT_TRUE(quarantine_backups(dir_, path_).empty());
}

}  // namespace
}  // namespace dztrader::marketstore
