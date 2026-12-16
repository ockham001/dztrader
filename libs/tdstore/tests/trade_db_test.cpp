#include <gtest/gtest.h>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

#include <dztrader/tdstore/schema_catalog.h>
#include <dztrader/tdstore/trade_db.h>

#include "test_temp_dir.h"

namespace dztrader::tdstore {
namespace {

/// 文件全文（二进制）读取：验证改名保留内容用
std::string read_file(const std::string& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

class TradeDbTest : public ::testing::Test {
protected:
    void SetUp() override {
        path_ = dztrader::test::unique_temp_path("dz_trade_db_init", "db");
        std::filesystem::remove_all(path_);
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
        std::filesystem::remove_all(path_.string() + "-wal", ec);
        std::filesystem::remove_all(path_.string() + "-shm", ec);
        // 改名重建/隔离用例产生的 `.old-*` 备份（前缀含进程唯一后缀，不会误删并发用例）
        for (const std::string& backup : quarantine_backups()) {
            std::filesystem::remove_all(backup, ec);
        }
    }

    /// `<path>.old-*` 备份文件（含 `-wal`/`-shm` 伴生文件）
    std::vector<std::string> quarantine_backups() const {
        std::vector<std::string> backups;
        const std::filesystem::path directory = path_.parent_path();
        const std::string prefix = path_.filename().string() + ".old-";
        std::error_code ec;
        for (const std::filesystem::directory_entry& entry :
             std::filesystem::directory_iterator(directory, ec)) {
            const std::string name = entry.path().filename().string();
            if (name.rfind(prefix, 0) == 0) {
                backups.push_back(entry.path().string());
            }
        }
        return backups;
    }

    int user_version() const {
        SQLite::Database db(path_.string(), SQLite::OPEN_READONLY);
        return db.execAndGet("PRAGMA user_version").getInt();
    }

    /// 六张交易表的存在数（#645 起 `trade.db` 降为四张，#739 起加 `settlement_statements`，
    /// #933 起加 `transfer_serials`；`instruments` 已迁行情库）
    int table_count() const {
        SQLite::Database db(path_.string(), SQLite::OPEN_READONLY);
        return db
            .execAndGet(
                "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name IN "
                "('orders','trades','positions','trading_accounts','settlement_statements',"
                "'transfer_serials')")
            .getInt();
    }

    /// `trade.db` 是否残留合约表（#645 AC：不存在）
    bool has_instruments_table() const {
        SQLite::Database db(path_.string(), SQLite::OPEN_READONLY);
        return db.execAndGet(
                     "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                     "name = 'instruments'")
                   .getInt() != 0;
    }

    std::filesystem::path path_;
};

TEST_F(TradeDbTest, CreatesCurrentSchemaOnFirstStart) {
    const TradeDbInitReport report = ensure_trade_db(path_);
    EXPECT_EQ(report.status, TradeDbInitReport::Status::Created);
    EXPECT_TRUE(report.backup_path.empty());
    EXPECT_EQ(user_version(), kTdSchemaVersion);
    EXPECT_EQ(table_count(), 6);
    EXPECT_FALSE(has_instruments_table()) << "trade.db must not contain the instruments table";
}

TEST_F(TradeDbTest, RepeatedStartIsIdempotent) {
    (void)ensure_trade_db(path_);
    const TradeDbInitReport second = ensure_trade_db(path_);
    EXPECT_EQ(second.status, TradeDbInitReport::Status::Existing);
    EXPECT_EQ(second.previous_version, kTdSchemaVersion);
    EXPECT_TRUE(second.backup_path.empty());
    EXPECT_EQ(user_version(), kTdSchemaVersion);
}

TEST_F(TradeDbTest, OldSchemaVersionIsRenamedAndRebuilt) {
    // 版本字面量必须是非当前值（当前 kTdSchemaVersion=5），否则本用例会退化成幂等启动断言。
    {
        SQLite::Database db(path_.string(), SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        db.exec("CREATE TABLE orders (id INTEGER PRIMARY KEY, trading_day TEXT)");
        db.exec("PRAGMA user_version=6");
    }
    const TradeDbInitReport report = ensure_trade_db(path_);
    EXPECT_EQ(report.status, TradeDbInitReport::Status::Rebuilt);
    EXPECT_EQ(report.previous_version, 6);
    EXPECT_EQ(report.rebuild_reason, "schema_version_mismatch");
    ASSERT_FALSE(report.backup_path.empty());
    // 旧库改名保留（不删除）：备份文件仍是旧结构（orders 只有 2 列、版本 6）
    ASSERT_TRUE(std::filesystem::exists(report.backup_path));
    SQLite::Database backup(report.backup_path, SQLite::OPEN_READONLY);
    EXPECT_EQ(backup.execAndGet("PRAGMA user_version").getInt(), 6);
    EXPECT_EQ(backup.execAndGet("SELECT COUNT(*) FROM pragma_table_info('orders')").getInt(), 2);
    // 新库为当前 schema 版本
    EXPECT_EQ(user_version(), kTdSchemaVersion);
    EXPECT_EQ(table_count(), 6);
}

TEST_F(TradeDbTest, SchemaV2IsRenamedAndRebuiltWithoutInstrumentsTable) {
    // AC（#645）：旧库（v2，含 `instruments`）自动改名保留并重建；新库不含 `instruments`
    // （版本升位触发整体重建，旧合约表随之消失）。旧库本身仍可回查。
    {
        SQLite::Database db(path_.string(), SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        db.exec(
            "CREATE TABLE instruments (instrument_id TEXT PRIMARY KEY NOT NULL, "
            "symbol TEXT NOT NULL DEFAULT '', volume_multiple REAL NOT NULL DEFAULT 0)");
        db.exec(
            "INSERT INTO instruments (instrument_id, symbol, volume_multiple) "
            "VALUES ('rb2601', 'rb2601', 10)");
        db.exec("PRAGMA user_version=2");
    }
    const TradeDbInitReport report = ensure_trade_db(path_);
    EXPECT_EQ(report.status, TradeDbInitReport::Status::Rebuilt);
    EXPECT_EQ(report.previous_version, 2);
    EXPECT_EQ(report.rebuild_reason, "schema_version_mismatch");
    ASSERT_FALSE(report.backup_path.empty());

    // 旧库改名保留：仍是 v2（含旧列），数据可回查
    ASSERT_TRUE(std::filesystem::exists(report.backup_path));
    SQLite::Database backup(report.backup_path, SQLite::OPEN_READONLY);
    EXPECT_EQ(backup.execAndGet("PRAGMA user_version").getInt(), 2);
    EXPECT_EQ(backup.execAndGet("SELECT COUNT(*) FROM instruments").getInt(), 1);
    EXPECT_EQ(backup.execAndGet("SELECT symbol FROM instruments").getString(), "rb2601");

    // 新库是当前版本（v5）：六张交易表齐全、`instruments` 表不存在
    EXPECT_EQ(user_version(), kTdSchemaVersion);
    EXPECT_EQ(table_count(), 6);
    EXPECT_FALSE(has_instruments_table()) << "schema v5 must drop the residual instruments table";
}

TEST_F(TradeDbTest, SchemaV3IsRenamedAndRebuiltWithSettlementStatements) {
    // #739：v3 → v4（新增 `settlement_statements`）。版本升位触发整体重建、旧库改名保留；
    // 新库必须带结算单归档表（6 列，见 schema_catalog_test 的列/主键断言）；当前为 v5
    // （#933 再加 `transfer_serials`）。
    {
        SQLite::Database db(path_.string(), SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        db.exec("CREATE TABLE orders (account_id TEXT NOT NULL, order_id INTEGER NOT NULL)");
        db.exec("INSERT INTO orders (account_id, order_id) VALUES ('acc1', 7)");
        db.exec("PRAGMA user_version=3");
    }
    const TradeDbInitReport report = ensure_trade_db(path_);
    EXPECT_EQ(report.status, TradeDbInitReport::Status::Rebuilt);
    EXPECT_EQ(report.previous_version, 3);
    EXPECT_EQ(report.rebuild_reason, "schema_version_mismatch");
    ASSERT_FALSE(report.backup_path.empty());

    // 旧库改名保留：v3 库原样可回查（数据不丢）
    ASSERT_TRUE(std::filesystem::exists(report.backup_path));
    SQLite::Database backup(report.backup_path, SQLite::OPEN_READONLY);
    EXPECT_EQ(backup.execAndGet("PRAGMA user_version").getInt(), 3);
    EXPECT_EQ(backup.execAndGet("SELECT order_id FROM orders").getInt(), 7);

    // 新库 = 当前版本（v5）：结算单归档表已建出
    EXPECT_EQ(user_version(), kTdSchemaVersion);
    EXPECT_EQ(table_count(), 6);
    SQLite::Database db(path_.string(), SQLite::OPEN_READONLY);
    EXPECT_EQ(
        db.execAndGet("SELECT COUNT(*) FROM pragma_table_info('settlement_statements')").getInt(),
        6);
}

TEST_F(TradeDbTest, SchemaV4IsRenamedAndRebuiltWithTransferSerials) {
    // #933：v4 → v5（新增 `transfer_serials`）。版本不符 → 旧库隔离（改名保留、旧数据可回查）
    // + 新建空库（当前版本、六张交易表齐全、旧数据不迁移、新表为空）。
    {
        SQLite::Database db(path_.string(), SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        db.exec("CREATE TABLE orders (account_id TEXT NOT NULL, order_id INTEGER NOT NULL)");
        db.exec("INSERT INTO orders (account_id, order_id) VALUES ('acc1', 42)");
        db.exec(
            "CREATE TABLE settlement_statements (account_id TEXT NOT NULL, date TEXT NOT NULL, "
            "content TEXT NOT NULL)");
        db.exec(
            "INSERT INTO settlement_statements (account_id, date, content) "
            "VALUES ('acc1', '20261216', 'legacy statement')");
        db.exec("PRAGMA user_version=4");
    }
    const TradeDbInitReport report = ensure_trade_db(path_);
    EXPECT_EQ(report.status, TradeDbInitReport::Status::Rebuilt);
    EXPECT_EQ(report.previous_version, 4);
    EXPECT_EQ(report.rebuild_reason, "schema_version_mismatch");
    ASSERT_FALSE(report.backup_path.empty());

    // 旧库改名保留：v4 库原样可回查（orders / settlement_statements 数据都在）
    ASSERT_TRUE(std::filesystem::exists(report.backup_path));
    SQLite::Database backup(report.backup_path, SQLite::OPEN_READONLY);
    EXPECT_EQ(backup.execAndGet("PRAGMA user_version").getInt(), 4);
    EXPECT_EQ(backup.execAndGet("SELECT order_id FROM orders").getInt(), 42);
    EXPECT_EQ(backup.execAndGet("SELECT content FROM settlement_statements").getString(),
              "legacy statement");

    // 新库 = 当前版本（v5）：六张交易表齐全、新表 transfer_serials 为空、旧数据不在新库
    EXPECT_EQ(user_version(), kTdSchemaVersion);
    EXPECT_EQ(table_count(), 6);
    SQLite::Database db(path_.string(), SQLite::OPEN_READONLY);
    EXPECT_EQ(db.execAndGet("SELECT COUNT(*) FROM transfer_serials").getInt(), 0);
    EXPECT_EQ(db.execAndGet("SELECT COUNT(*) FROM orders").getInt(), 0);
    EXPECT_EQ(db.execAndGet("SELECT COUNT(*) FROM settlement_statements").getInt(), 0);
}

TEST_F(TradeDbTest, CorruptFileIsRenamedAndRebuilt) {
    const std::string garbage = "not a sqlite database";
    {
        std::ofstream out(path_, std::ios::binary | std::ios::trunc);
        out.write(garbage.data(), static_cast<std::streamsize>(garbage.size()));
    }
    const TradeDbInitReport report = ensure_trade_db(path_);
    EXPECT_EQ(report.status, TradeDbInitReport::Status::Rebuilt);
    EXPECT_EQ(report.previous_version, -1);
    EXPECT_EQ(report.rebuild_reason, "corrupt_or_unreadable");
    ASSERT_FALSE(report.backup_path.empty());
    ASSERT_TRUE(std::filesystem::exists(report.backup_path));
    // 坏库原样保留（不删除、不覆盖）
    std::ifstream in(report.backup_path, std::ios::binary);
    const std::string preserved((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
    EXPECT_EQ(preserved, garbage);
    EXPECT_EQ(user_version(), kTdSchemaVersion);
    EXPECT_EQ(table_count(), 6);
}

TEST_F(TradeDbTest, MissingTablesInCurrentVersionDbAreSelfHealed) {
    {
        SQLite::Database db(path_.string(), SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        db.exec(std::format("PRAGMA user_version={}", kTdSchemaVersion));
    }
    const TradeDbInitReport report = ensure_trade_db(path_);
    EXPECT_EQ(report.status, TradeDbInitReport::Status::Existing);
    EXPECT_EQ(table_count(), 6);
}

TEST_F(TradeDbTest, ReadMaxOrderIdEmptyIsZero) {
    (void)ensure_trade_db(path_);
    EXPECT_EQ(read_max_order_id(path_), 0);
}

TEST_F(TradeDbTest, ReadMaxOrderIdUsesOrdersTable) {
    (void)ensure_trade_db(path_);
    {
        SQLite::Database db(path_.string(), SQLite::OPEN_READWRITE);
        SQLite::Statement insert(
            db,
            "INSERT INTO orders (account_id, date, order_id, instrument_id, exchange_id, seq, "
            "gateway, ext) VALUES (?, ?, ?, ?, ?, ?, ?, ?)");
        for (const int64_t order_id : {11, 42, 7}) {
            insert.bind(1, std::string("acc1"));
            insert.bind(2, std::string("20261104"));
            insert.bind(3, order_id);
            insert.bind(4, std::string("rb2601"));
            insert.bind(5, std::string("SHFE"));
            insert.bind(6, order_id);
            insert.bind(7, std::string("dztd_ctp"));
            insert.bind(8, std::string("{}"));
            insert.exec();
            insert.reset();
        }
    }
    EXPECT_EQ(read_max_order_id(path_), 42);
}

TEST_F(TradeDbTest, QuarantineRenamesMainFileAndSidecars) {
    (void)ensure_trade_db(path_);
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

    const std::string backup = quarantine_trade_db(path_);

    EXPECT_EQ(backup.rfind(path_.string() + ".old-", 0), 0u);
    EXPECT_FALSE(std::filesystem::exists(path_));
    ASSERT_TRUE(std::filesystem::exists(backup));
    EXPECT_EQ(std::filesystem::file_size(backup), main_size);
    EXPECT_FALSE(std::filesystem::exists(path_.string() + "-wal"));
    EXPECT_FALSE(std::filesystem::exists(path_.string() + "-shm"));
    EXPECT_EQ(read_file(backup + "-wal"), wal_content);
    EXPECT_EQ(read_file(backup + "-shm"), shm_content);
}

TEST_F(TradeDbTest, NonRegularFilePathIsRetryableAndNeverQuarantined) {
    // db_path 指向目录：不是可恢复交易库 → 可重试错误；目录不得改名、不得建库
    std::filesystem::create_directories(path_);
    try {
        (void)ensure_trade_db(path_);
        FAIL() << "ensure_trade_db accepted a non-regular file path";
    } catch (const std::runtime_error& e) {
        const std::string message = e.what();
        EXPECT_NE(message.find("not a regular file"), std::string::npos) << message;
        EXPECT_NE(message.find(path_.string()), std::string::npos) << message;
    }
    EXPECT_TRUE(std::filesystem::is_directory(path_));
    EXPECT_TRUE(quarantine_backups().empty());
}

TEST_F(TradeDbTest, BusyDatabaseIsRetryableAndNeverQuarantined) {
    (void)ensure_trade_db(path_);
    // trade.db 默认 WAL，WAL 下 BEGIN EXCLUSIVE 不阻塞读者；切回 rollback journal 后
    // 另一连接持 EXCLUSIVE 才能确定性触发 probe 的 SQLITE_BUSY。
    {
        SQLite::Database db(path_.string(), SQLite::OPEN_READWRITE);
        EXPECT_EQ(db.execAndGet("PRAGMA journal_mode=DELETE").getString(), "delete");
    }
    ASSERT_FALSE(std::filesystem::exists(path_.string() + "-wal"));

    SQLite::Database locker(path_.string(), SQLite::OPEN_READWRITE);
    locker.exec("BEGIN EXCLUSIVE");
    try {
        (void)ensure_trade_db(path_);
        FAIL() << "ensure_trade_db did not report the exclusive lock as retryable";
    } catch (const std::runtime_error& e) {
        const std::string message = e.what();
        EXPECT_TRUE(message.find("busy") != std::string::npos ||
                    message.find("locked") != std::string::npos)
            << message;
        EXPECT_NE(message.find("retryable"), std::string::npos) << message;
    }
    // 健康库未被改名、未被重建
    EXPECT_TRUE(std::filesystem::is_regular_file(path_));
    EXPECT_TRUE(quarantine_backups().empty());

    locker.exec("ROLLBACK");
    // 锁释放后同一库可正常使用（未被误判损坏重建）
    const TradeDbInitReport report = ensure_trade_db(path_);
    EXPECT_EQ(report.status, TradeDbInitReport::Status::Existing);
    EXPECT_EQ(user_version(), kTdSchemaVersion);
    EXPECT_EQ(table_count(), 6);
}

}  // namespace
}  // namespace dztrader::tdstore
