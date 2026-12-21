/**
 * @file strategy_io_test.cpp
 * @brief 策略库（strategy.db）建库/重建、UTF-8 清洗与只读游标分页查询测试。
 */
#include <dztrader/platform/strategy_io.h>

#include "test_temp_dir.h"

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace dztrader::platform {
namespace {

using Status = StrategyDbInitReport::Status;

class SqliteDb {
public:
    SqliteDb(const std::filesystem::path& path, int flags) {
        const int rc = sqlite3_open_v2(path.string().c_str(), &db_, flags, nullptr);
        EXPECT_EQ(rc, SQLITE_OK) << (db_ != nullptr ? sqlite3_errmsg(db_) : "open failed");
        if (rc != SQLITE_OK && db_ != nullptr) {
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

    [[nodiscard]] sqlite3* handle() const { return db_; }

    bool exec(const std::string& sql) {
        if (db_ == nullptr) {
            return false;
        }
        char* error = nullptr;
        const int rc = sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &error);
        if (rc != SQLITE_OK) {
            ADD_FAILURE() << "sql failed: " << (error != nullptr ? error : "unknown")
                          << " sql=" << sql;
        }
        sqlite3_free(error);
        return rc == SQLITE_OK;
    }

    [[nodiscard]] int scalar_int(const std::string& sql) const {
        if (db_ == nullptr) {
            return -1;
        }
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            ADD_FAILURE() << "prepare failed: " << sqlite3_errmsg(db_) << " sql=" << sql;
            sqlite3_finalize(stmt);
            return -1;
        }
        int value = -1;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            value = sqlite3_column_int(stmt, 0);
        } else {
            ADD_FAILURE() << "query failed: " << sqlite3_errmsg(db_) << " sql=" << sql;
        }
        sqlite3_finalize(stmt);
        return value;
    }

    [[nodiscard]] std::string scalar_text(const std::string& sql) const {
        if (db_ == nullptr) {
            return {};
        }
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            ADD_FAILURE() << "prepare failed: " << sqlite3_errmsg(db_) << " sql=" << sql;
            sqlite3_finalize(stmt);
            return {};
        }
        std::string value;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            const int bytes = sqlite3_column_bytes(stmt, 0);
            if (text != nullptr && bytes > 0) {
                value.assign(text, static_cast<std::size_t>(bytes));
            }
        }
        sqlite3_finalize(stmt);
        return value;
    }

    [[nodiscard]] int user_version() const { return scalar_int("PRAGMA user_version"); }

    [[nodiscard]] std::string journal_mode() const { return scalar_text("PRAGMA journal_mode"); }

private:
    sqlite3* db_ = nullptr;
};

std::string read_file_bytes(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

void write_file_bytes(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

int64_t insert_record(const std::filesystem::path& path,
                      const std::string& strategy_id,
                      const std::string& direction,
                      int64_t ts,
                      const std::string& content) {
    SqliteDb db(path, SQLITE_OPEN_READWRITE);
    if (db.handle() == nullptr) {
        return -1;
    }
    sqlite3_stmt* stmt = nullptr;
    const char* sql = "INSERT INTO strategy_io(strategy_id,direction,ts,content) VALUES(?,?,?,?)";
    if (sqlite3_prepare_v2(db.handle(), sql, -1, &stmt, nullptr) != SQLITE_OK) {
        ADD_FAILURE() << "insert prepare failed: " << sqlite3_errmsg(db.handle());
        sqlite3_finalize(stmt);
        return -1;
    }
    sqlite3_bind_text(stmt, 1, strategy_id.data(), static_cast<int>(strategy_id.size()),
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, direction.data(), static_cast<int>(direction.size()),
                      SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, ts);
    sqlite3_bind_text(stmt, 4, content.data(), static_cast<int>(content.size()), SQLITE_TRANSIENT);
    const int step_rc = sqlite3_step(stmt);
    EXPECT_EQ(step_rc, SQLITE_DONE) << sqlite3_errmsg(db.handle());
    const int64_t id = step_rc == SQLITE_DONE ? sqlite3_last_insert_rowid(db.handle()) : -1;
    sqlite3_finalize(stmt);
    return id;
}

int64_t insert_row(sqlite3* db,
                   const std::string& strategy_id,
                   const std::string& direction,
                   int64_t ts,
                   const std::string& content) {
    if (db == nullptr) {
        return -1;
    }
    sqlite3_stmt* stmt = nullptr;
    const char* sql = "INSERT INTO strategy_io(strategy_id,direction,ts,content) VALUES(?,?,?,?)";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        ADD_FAILURE() << "insert prepare failed: " << sqlite3_errmsg(db);
        sqlite3_finalize(stmt);
        return -1;
    }
    sqlite3_bind_text(stmt, 1, strategy_id.data(), static_cast<int>(strategy_id.size()),
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, direction.data(), static_cast<int>(direction.size()),
                      SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, ts);
    sqlite3_bind_text(stmt, 4, content.data(), static_cast<int>(content.size()), SQLITE_TRANSIENT);
    const int step_rc = sqlite3_step(stmt);
    EXPECT_EQ(step_rc, SQLITE_DONE) << sqlite3_errmsg(db);
    const int64_t id = step_rc == SQLITE_DONE ? sqlite3_last_insert_rowid(db) : -1;
    sqlite3_finalize(stmt);
    return id;
}

std::vector<std::string> select_column_texts(sqlite3* db, const char* sql) {
    std::vector<std::string> values;
    if (db == nullptr) {
        return values;
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        ADD_FAILURE() << "select prepare failed: " << sqlite3_errmsg(db) << " sql=" << sql;
        sqlite3_finalize(stmt);
        return values;
    }
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        const int bytes = sqlite3_column_bytes(stmt, 0);
        values.emplace_back(text != nullptr ? std::string(text, static_cast<std::size_t>(bytes))
                                            : std::string{});
    }
    sqlite3_finalize(stmt);
    return values;
}

class StrategyIoTest : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = dztrader::test::unique_temp_dir("dz_strategy_io_test");
        std::filesystem::remove_all(root_);
        std::filesystem::create_directories(root_);
    }

    void TearDown() override { std::filesystem::remove_all(root_); }

    [[nodiscard]] std::filesystem::path db_path() const { return root_ / "db" / "strategy.db"; }

    void prepare_parent() const { std::filesystem::create_directories(db_path().parent_path()); }

    std::filesystem::path root_;
};

// ===== ensure_strategy_db：建库 / 幂等 / 重建 / 失败 =====

TEST_F(StrategyIoTest, EnsureCreatedBuildsWalSchemaIndexesAndVersion) {
    const auto path = db_path();
    ASSERT_FALSE(std::filesystem::exists(path));

    const StrategyDbInitReport report = ensure_strategy_db(path);
    EXPECT_EQ(report.status, Status::Created);
    EXPECT_EQ(report.previous_version, 0);
    EXPECT_TRUE(report.backup_path.empty());
    EXPECT_TRUE(report.rebuild_reason.empty());
    ASSERT_TRUE(std::filesystem::exists(path));

    SqliteDb db(path, SQLITE_OPEN_READONLY);
    ASSERT_NE(db.handle(), nullptr);
    EXPECT_EQ(db.journal_mode(), "wal");
    EXPECT_EQ(db.user_version(), kStrategySchemaVersion);
    EXPECT_EQ(db.scalar_int("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                            "name='strategy_io'"),
              1);
    EXPECT_EQ(db.scalar_int("SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name IN "
                            "('idx_strategy_io_sid_id','idx_strategy_io_ts')"),
              2);
    const std::string ddl =
        db.scalar_text("SELECT sql FROM sqlite_master WHERE type='table' AND name='strategy_io'");
    EXPECT_NE(ddl.find("AUTOINCREMENT"), std::string::npos);
    EXPECT_NE(ddl.find("CHECK"), std::string::npos);
    EXPECT_NE(ddl.find("direction IN ('in','out')"), std::string::npos);

    // CHECK 约束拒绝非法方向
    SqliteDb writer(path, SQLITE_OPEN_READWRITE);
    ASSERT_NE(writer.handle(), nullptr);
    char* error = nullptr;
    const int rc = sqlite3_exec(writer.handle(),
                                "INSERT INTO strategy_io(strategy_id,direction,ts,content) "
                                "VALUES('stg_bad','sideways',1,'x')",
                                nullptr, nullptr, &error);
    EXPECT_NE(rc, SQLITE_OK);
    sqlite3_free(error);
}

TEST_F(StrategyIoTest, EnsureExistingIsIdempotentAndWritesNothing) {
    const auto path = db_path();
    ASSERT_EQ(ensure_strategy_db(path).status, Status::Created);

    SqliteDb observer(path, SQLITE_OPEN_READONLY);
    ASSERT_NE(observer.handle(), nullptr);
    const int data_version_before = observer.scalar_int("PRAGMA data_version");
    const std::string bytes_before = read_file_bytes(path);
    const auto mtime_before = std::filesystem::last_write_time(path);

    const StrategyDbInitReport report = ensure_strategy_db(path);
    EXPECT_EQ(report.status, Status::Existing);
    EXPECT_EQ(report.previous_version, kStrategySchemaVersion);
    EXPECT_TRUE(report.backup_path.empty());
    EXPECT_TRUE(report.rebuild_reason.empty());
    EXPECT_EQ(observer.scalar_int("PRAGMA data_version"), data_version_before);
    EXPECT_EQ(read_file_bytes(path), bytes_before);
    EXPECT_EQ(std::filesystem::last_write_time(path), mtime_before);
}

TEST_F(StrategyIoTest, EnsureRebuildsOnVersionMismatch) {
    const auto path = db_path();
    prepare_parent();
    {
        SqliteDb db(path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
        ASSERT_NE(db.handle(), nullptr);
        ASSERT_TRUE(db.exec("CREATE TABLE legacy(id INTEGER); PRAGMA user_version=7;"));
    }
    const StrategyDbInitReport report = ensure_strategy_db(path);
    EXPECT_EQ(report.status, Status::Rebuilt);
    EXPECT_EQ(report.previous_version, 7);
    EXPECT_EQ(report.rebuild_reason, "schema_version_mismatch");
    ASSERT_FALSE(report.backup_path.empty());
    EXPECT_TRUE(std::filesystem::exists(report.backup_path));
    EXPECT_NE(report.backup_path, path.string());

    SqliteDb backup(report.backup_path, SQLITE_OPEN_READONLY);
    ASSERT_NE(backup.handle(), nullptr);
    EXPECT_EQ(backup.user_version(), 7);

    SqliteDb fresh(path, SQLITE_OPEN_READONLY);
    ASSERT_NE(fresh.handle(), nullptr);
    EXPECT_EQ(fresh.user_version(), kStrategySchemaVersion);
    EXPECT_EQ(fresh.scalar_int("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                               "name='strategy_io'"),
              1);
}

TEST_F(StrategyIoTest, EnsureRebuildsCorruptDbAndPreservesSidecars) {
    const auto path = db_path();
    prepare_parent();
    write_file_bytes(path, "this is not a sqlite database file");
    write_file_bytes(std::string(path.string()) + "-wal", "old-wal-bytes");
    write_file_bytes(std::string(path.string()) + "-shm", "old-shm-bytes");

    const StrategyDbInitReport report = ensure_strategy_db(path);
    EXPECT_EQ(report.status, Status::Rebuilt);
    EXPECT_EQ(report.previous_version, -1);
    EXPECT_EQ(report.rebuild_reason, "corrupt_or_unreadable");
    ASSERT_FALSE(report.backup_path.empty());
    EXPECT_TRUE(std::filesystem::exists(report.backup_path));
    const std::string backup_wal = report.backup_path + "-wal";
    const std::string backup_shm = report.backup_path + "-shm";
    ASSERT_TRUE(std::filesystem::exists(backup_wal));
    ASSERT_TRUE(std::filesystem::exists(backup_shm));
    // 唯 SQLite 只读探测可能在关闭前初始化 -shm；这里只钉住「连同伴生文件一起改名保留」。
    EXPECT_FALSE(read_file_bytes(backup_wal).empty());
    EXPECT_FALSE(read_file_bytes(backup_shm).empty());

    SqliteDb fresh(path, SQLITE_OPEN_READONLY);
    ASSERT_NE(fresh.handle(), nullptr);
    EXPECT_EQ(fresh.user_version(), kStrategySchemaVersion);
    EXPECT_EQ(fresh.scalar_int("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                               "name='strategy_io'"),
              1);
}

TEST_F(StrategyIoTest, EnsureRebuildsWhenTableMissingDespiteMatchingVersion) {
    const auto path = db_path();
    prepare_parent();
    {
        SqliteDb db(path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
        ASSERT_NE(db.handle(), nullptr);
        ASSERT_TRUE(db.exec("PRAGMA user_version=1;"));
    }
    const StrategyDbInitReport report = ensure_strategy_db(path);
    EXPECT_EQ(report.status, Status::Rebuilt);
    EXPECT_EQ(report.previous_version, 1);
    EXPECT_EQ(report.rebuild_reason, "corrupt_or_unreadable");
    ASSERT_FALSE(report.backup_path.empty());
    EXPECT_TRUE(std::filesystem::exists(report.backup_path));

    SqliteDb fresh(path, SQLITE_OPEN_READONLY);
    ASSERT_NE(fresh.handle(), nullptr);
    EXPECT_EQ(fresh.user_version(), kStrategySchemaVersion);
    EXPECT_EQ(fresh.scalar_int("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                               "name='strategy_io'"),
              1);
}

TEST_F(StrategyIoTest, EnsureDirectoryPathFailsWithoutRenamingOrCreatingDb) {
    const auto path = db_path();
    prepare_parent();
    std::filesystem::create_directories(path);
    ASSERT_TRUE(std::filesystem::is_directory(path));

    try {
        (void)ensure_strategy_db(path);
        FAIL() << "directory path must throw";
    } catch (const std::runtime_error& e) {
        const std::string message = e.what();
        EXPECT_NE(message.find(path.string()), std::string::npos) << message;
        EXPECT_NE(message.find("not a regular file"), std::string::npos) << message;
    }
    // 用户的目录未被改名/删除，也没有半建出库文件或改名备份
    EXPECT_TRUE(std::filesystem::is_directory(path));
    EXPECT_FALSE(std::filesystem::is_regular_file(path));
    for (const auto& entry : std::filesystem::directory_iterator(path.parent_path())) {
        EXPECT_EQ(entry.path().filename().string().find(".old-"), std::string::npos)
            << entry.path().string();
    }
}

TEST_F(StrategyIoTest, EnsureLockedDbThrowsRetryableWithoutRenamingOrRebuilding) {
    const auto path = db_path();
    ASSERT_EQ(ensure_strategy_db(path).status, Status::Created);
    {
        SqliteDb lock_db(path, SQLITE_OPEN_READWRITE);
        ASSERT_NE(lock_db.handle(), nullptr);
        // 切回 rollback journal 后用排他事务挡住只读探测（WAL 下写锁不挡读者）
        ASSERT_TRUE(lock_db.exec("PRAGMA journal_mode=DELETE"));
        const std::string bytes_before = read_file_bytes(path);
        ASSERT_TRUE(lock_db.exec("BEGIN EXCLUSIVE"));

        try {
            (void)ensure_strategy_db(path);
            FAIL() << "exclusive lock must fail retryably";
        } catch (const std::runtime_error& e) {
            const std::string message = e.what();
            EXPECT_NE(message.find(path.string()), std::string::npos) << message;
            EXPECT_NE(message.find("retryable"), std::string::npos) << message;
        }

        ASSERT_TRUE(lock_db.exec("ROLLBACK"));
        EXPECT_EQ(read_file_bytes(path), bytes_before);
    }
    for (const auto& entry : std::filesystem::directory_iterator(path.parent_path())) {
        EXPECT_EQ(entry.path().filename().string().find(".old-"), std::string::npos)
            << entry.path().string();
    }
    SqliteDb after(path, SQLITE_OPEN_READONLY);
    ASSERT_NE(after.handle(), nullptr);
    EXPECT_EQ(after.user_version(), kStrategySchemaVersion);
}

// ===== query_strategy_io：五码降级与只读不重建 =====

TEST_F(StrategyIoTest, QueryNotFoundDoesNotCreateDbOrParent) {
    const auto path = db_path();
    const StrategyIoQueryResult result = query_strategy_io(path, "stg_demo", std::nullopt, 10);
    EXPECT_EQ(result.availability, StrategyIoAvailability::NotFound);
    EXPECT_TRUE(result.items.empty());
    EXPECT_FALSE(result.next_cursor.has_value());
    EXPECT_FALSE(std::filesystem::exists(path));
    EXPECT_FALSE(std::filesystem::exists(path.parent_path()));
}

TEST_F(StrategyIoTest, QuerySchemaMismatchDoesNotRebuild) {
    const auto path = db_path();
    prepare_parent();
    {
        SqliteDb db(path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
        ASSERT_NE(db.handle(), nullptr);
        ASSERT_TRUE(
            db.exec("CREATE TABLE strategy_io(id INTEGER PRIMARY KEY, strategy_id TEXT, "
                    "direction TEXT, ts INTEGER, content TEXT); PRAGMA user_version=2;"));
    }
    const std::string original = read_file_bytes(path);

    const StrategyIoQueryResult result = query_strategy_io(path, "stg_demo", std::nullopt, 10);
    EXPECT_EQ(result.availability, StrategyIoAvailability::SchemaMismatch);
    EXPECT_TRUE(result.items.empty());
    EXPECT_FALSE(result.next_cursor.has_value());
    EXPECT_EQ(read_file_bytes(path), original);
    for (const auto& entry : std::filesystem::directory_iterator(path.parent_path())) {
        EXPECT_EQ(entry.path().filename().string().find(".old-"), std::string::npos)
            << entry.path().string();
    }
}

TEST_F(StrategyIoTest, QueryCorruptFileReturnsOpenFailedWithoutModification) {
    const auto path = db_path();
    prepare_parent();
    const std::string garbage = "this is not a sqlite database file";
    write_file_bytes(path, garbage);

    const StrategyIoQueryResult result = query_strategy_io(path, "stg_demo", std::nullopt, 10);
    EXPECT_EQ(result.availability, StrategyIoAvailability::OpenFailed);
    EXPECT_TRUE(result.items.empty());
    EXPECT_EQ(read_file_bytes(path), garbage);
    for (const auto& entry : std::filesystem::directory_iterator(path.parent_path())) {
        EXPECT_EQ(entry.path().filename().string().find(".old-"), std::string::npos)
            << entry.path().string();
    }
}

TEST_F(StrategyIoTest, QueryDirectoryPathReturnsOpenFailed) {
    const auto path = db_path();
    prepare_parent();
    std::filesystem::create_directories(path);
    const StrategyIoQueryResult result = query_strategy_io(path, "stg_demo", std::nullopt, 10);
    EXPECT_EQ(result.availability, StrategyIoAvailability::OpenFailed);
    EXPECT_TRUE(std::filesystem::is_directory(path));
}

TEST_F(StrategyIoTest, QueryMissingTableReturnsQueryFailed) {
    const auto path = db_path();
    prepare_parent();
    {
        SqliteDb db(path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
        ASSERT_NE(db.handle(), nullptr);
        ASSERT_TRUE(db.exec("PRAGMA user_version=1;"));
    }
    const StrategyIoQueryResult result = query_strategy_io(path, "stg_demo", std::nullopt, 10);
    EXPECT_EQ(result.availability, StrategyIoAvailability::QueryFailed);
    EXPECT_TRUE(result.items.empty());
    EXPECT_FALSE(result.next_cursor.has_value());
}

TEST_F(StrategyIoTest, QueryBusyReturnsBusyThenRecovers) {
    const auto path = db_path();
    ASSERT_EQ(ensure_strategy_db(path).status, Status::Created);
    ASSERT_GT(insert_record(path, "stg_demo", "out", 1700000000123, "row"), 0);

    {
        SqliteDb blocker(path, SQLITE_OPEN_READWRITE);
        ASSERT_NE(blocker.handle(), nullptr);
        ASSERT_TRUE(blocker.exec("PRAGMA journal_mode=DELETE;"));
        ASSERT_TRUE(blocker.exec("BEGIN EXCLUSIVE;"));

        const StrategyIoQueryResult busy =
            query_strategy_io(path, "stg_demo", std::nullopt, 10, /*busy_timeout_ms=*/50);
        EXPECT_EQ(busy.availability, StrategyIoAvailability::Busy);
        EXPECT_TRUE(busy.items.empty());

        ASSERT_TRUE(blocker.exec("ROLLBACK;"));
    }
    const StrategyIoQueryResult recovered =
        query_strategy_io(path, "stg_demo", std::nullopt, 10, /*busy_timeout_ms=*/50);
    EXPECT_EQ(recovered.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(recovered.items.size(), 1u);
    EXPECT_EQ(recovered.items[0].content, "row");
}

// ===== query_strategy_io：倒序 / 分页 / before_id / 空洞 / 内嵌 NUL =====

TEST_F(StrategyIoTest, QueryOrdersDescendingPaginatesAndToleratesGaps) {
    const auto path = db_path();
    ASSERT_EQ(ensure_strategy_db(path).status, Status::Created);

    const int64_t id_a1 = insert_record(path, "stg_a", "in", 100, "a1");
    const int64_t id_b1 = insert_record(path, "stg_b", "out", 150, "b1");
    const int64_t id_a2 = insert_record(path, "stg_a", "out", 200, "a2");
    const int64_t id_a3 = insert_record(path, "stg_a", "out", 300, "a3");
    const int64_t id_a4 = insert_record(path, "stg_a", "out", 400, "a4");
    const int64_t id_a5 = insert_record(path, "stg_a", "out", 500, "a5");
    ASSERT_GT(id_a1, 0);
    ASSERT_GT(id_b1, 0);
    ASSERT_LT(id_a1, id_b1);
    ASSERT_LT(id_b1, id_a2);
    ASSERT_LT(id_a2, id_a3);
    ASSERT_LT(id_a3, id_a4);
    ASSERT_LT(id_a4, id_a5);

    // 最新在前；limit=2 多取一行判定下一页游标 = 本页最小 id
    const StrategyIoQueryResult page1 = query_strategy_io(path, "stg_a", std::nullopt, 2);
    ASSERT_EQ(page1.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(page1.items.size(), 2u);
    EXPECT_EQ(page1.items[0].id, id_a5);
    EXPECT_EQ(page1.items[1].id, id_a4);
    EXPECT_EQ(page1.items[0].strategy_id, "stg_a");
    EXPECT_EQ(page1.items[0].direction, "out");
    EXPECT_EQ(page1.items[0].ts, 500);
    EXPECT_EQ(page1.items[0].content, "a5");
    ASSERT_TRUE(page1.next_cursor.has_value());
    EXPECT_EQ(*page1.next_cursor, id_a4);

    const StrategyIoQueryResult page2 = query_strategy_io(path, "stg_a", page1.next_cursor, 2);
    ASSERT_EQ(page2.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(page2.items.size(), 2u);
    EXPECT_EQ(page2.items[0].id, id_a3);
    EXPECT_EQ(page2.items[1].id, id_a2);
    ASSERT_TRUE(page2.next_cursor.has_value());
    EXPECT_EQ(*page2.next_cursor, id_a2);

    const StrategyIoQueryResult page3 = query_strategy_io(path, "stg_a", page2.next_cursor, 2);
    ASSERT_EQ(page3.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(page3.items.size(), 1u);
    EXPECT_EQ(page3.items[0].id, id_a1);
    EXPECT_FALSE(page3.next_cursor.has_value());

    // 其它策略的行不出现
    const StrategyIoQueryResult other = query_strategy_io(path, "stg_b", std::nullopt, 10);
    ASSERT_EQ(other.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(other.items.size(), 1u);
    EXPECT_EQ(other.items[0].id, id_b1);
    EXPECT_FALSE(other.next_cursor.has_value());

    // 删除中间行制造 id 空洞：before_id 严格小于、倒序、next_cursor 正确
    SqliteDb cleaner(path, SQLITE_OPEN_READWRITE);
    ASSERT_NE(cleaner.handle(), nullptr);
    ASSERT_TRUE(cleaner.exec("DELETE FROM strategy_io WHERE id=" + std::to_string(id_a4) + ";"));

    const StrategyIoQueryResult gapped = query_strategy_io(path, "stg_a", id_a4, 2);
    ASSERT_EQ(gapped.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(gapped.items.size(), 2u);
    EXPECT_EQ(gapped.items[0].id, id_a3);
    EXPECT_EQ(gapped.items[1].id, id_a2);
    ASSERT_TRUE(gapped.next_cursor.has_value());
    EXPECT_EQ(*gapped.next_cursor, id_a2);

    const StrategyIoQueryResult after_gap = query_strategy_io(path, "stg_a", id_a2, 2);
    ASSERT_EQ(after_gap.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(after_gap.items.size(), 1u);
    EXPECT_EQ(after_gap.items[0].id, id_a1);
    EXPECT_FALSE(after_gap.next_cursor.has_value());

    // before_id 超出最大 id：全部返回，无更多
    const StrategyIoQueryResult all = query_strategy_io(path, "stg_a", 1000000, 100);
    ASSERT_EQ(all.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(all.items.size(), 4u);
    EXPECT_EQ(all.items[0].id, id_a5);
    EXPECT_EQ(all.items[3].id, id_a1);
    EXPECT_FALSE(all.next_cursor.has_value());
}

TEST_F(StrategyIoTest, QueryPreservesEmbeddedNulAndFullContent) {
    const auto path = db_path();
    ASSERT_EQ(ensure_strategy_db(path).status, Status::Created);

    std::string content = "pre";
    content.push_back('\0');
    content += "mid";
    content += "中文 😀";
    content.push_back('\0');
    content += "tail";
    ASSERT_GT(insert_record(path, "stg_demo", "out", 42, content), 0);

    const StrategyIoQueryResult result = query_strategy_io(path, "stg_demo", std::nullopt, 10);
    ASSERT_EQ(result.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(result.items.size(), 1u);
    EXPECT_EQ(result.items[0].content.size(), content.size());
    EXPECT_EQ(result.items[0].content, content);
    EXPECT_EQ(result.items[0].content.find('\0'), 3u);
}

TEST_F(StrategyIoTest, ReasonTextMapsAllAvailabilityCodes) {
    EXPECT_EQ(strategy_io_reason_text(StrategyIoAvailability::Ok), nullptr);
    EXPECT_STREQ(strategy_io_reason_text(StrategyIoAvailability::NotFound), "not_found");
    EXPECT_STREQ(strategy_io_reason_text(StrategyIoAvailability::SchemaMismatch),
                 "schema_mismatch");
    EXPECT_STREQ(strategy_io_reason_text(StrategyIoAvailability::OpenFailed), "open_failed");
    EXPECT_STREQ(strategy_io_reason_text(StrategyIoAvailability::Busy), "busy");
    EXPECT_STREQ(strategy_io_reason_text(StrategyIoAvailability::QueryFailed), "query_failed");
}

// ===== strategy_console 保留配置 + cleanup_strategy_io =====

TEST(StrategyConsoleConfigTest, DefaultsAndMinimumIntervalConstant) {
    const StrategyConsoleConfig config;
    EXPECT_EQ(config.max_rows_per_strategy, 5000);
    EXPECT_EQ(config.max_age_days, 30);
    EXPECT_EQ(config.max_total_rows, 100000);
    EXPECT_EQ(config.cleanup_interval_sec, 3600);
    EXPECT_EQ(kMinCleanupIntervalSec, 60);
    EXPECT_EQ(StrategyConsoleConfig::kMinCleanupIntervalSec, 60);
    EXPECT_EQ(kStrategyIoCleanupBatchSize, 256);
    EXPECT_EQ(kStrategyVacuumFreelistPercent, 25);
}

TEST_F(StrategyIoTest, CleanupDeletesAgedThenPerStrategyThenTotalOldest) {
    const auto path = db_path();
    ASSERT_EQ(ensure_strategy_db(path).status, Status::Created);
    SqliteDb db(path, SQLITE_OPEN_READWRITE);
    ASSERT_NE(db.handle(), nullptr);
    ASSERT_TRUE(db.exec("PRAGMA busy_timeout=15000;"));

    constexpr int64_t kNow = 1'000'000'000'000LL;
    constexpr int64_t kDayMs = 86'400'000LL;
    const int64_t cutoff = kNow - kDayMs;
    ASSERT_GT(insert_row(db.handle(), "stg_a", "out", cutoff - 10, "a_old"), 0);
    ASSERT_GT(insert_row(db.handle(), "stg_b", "in", cutoff - 5, "b_old"), 0);
    ASSERT_GT(insert_row(db.handle(), "stg_a", "out", cutoff + 100, "a1"), 0);
    ASSERT_GT(insert_row(db.handle(), "stg_a", "out", cutoff + 200, "a2"), 0);
    ASSERT_GT(insert_row(db.handle(), "stg_a", "out", cutoff + 300, "a3"), 0);
    ASSERT_GT(insert_row(db.handle(), "stg_b", "out", cutoff + 150, "b1"), 0);
    ASSERT_GT(insert_row(db.handle(), "stg_b", "out", cutoff + 250, "b2"), 0);
    ASSERT_GT(insert_row(db.handle(), "stg_c", "in", cutoff + 50, "c1"), 0);

    StrategyConsoleConfig config;
    config.max_age_days = 1;
    config.max_rows_per_strategy = 2;
    config.max_total_rows = 3;
    config.cleanup_interval_sec = 60;

    const StrategyIoCleanupStats stats =
        cleanup_strategy_io(db.handle(), config, kNow, StrategyIoCleanupOptions{});
    EXPECT_EQ(stats.error, "");
    EXPECT_FALSE(stats.aborted);
    EXPECT_EQ(stats.deleted_age, 2);
    EXPECT_EQ(stats.deleted_per_strategy, 1);
    EXPECT_EQ(stats.deleted_total, 2);

    // 剩余：a2(ts=cutoff+200) / b2(cutoff+250) / a3(cutoff+300)，最旧优先删
    const auto remaining =
        select_column_texts(db.handle(), "SELECT content FROM strategy_io ORDER BY ts ASC, id ASC");
    EXPECT_EQ(remaining, (std::vector<std::string>{"a2", "b2", "a3"}));
}

TEST_F(StrategyIoTest, CleanupPerStrategyDeletesOldestByIdAscending) {
    const auto path = db_path();
    ASSERT_EQ(ensure_strategy_db(path).status, Status::Created);
    SqliteDb db(path, SQLITE_OPEN_READWRITE);
    ASSERT_NE(db.handle(), nullptr);

    constexpr int64_t kNow = 2'000'000'000'000LL;
    // id 顺序与 ts 顺序故意不一致：单策略超限按 id 升序删最旧
    ASSERT_GT(insert_row(db.handle(), "stg_x", "out", kNow - 300, "x1"), 0);
    ASSERT_GT(insert_row(db.handle(), "stg_x", "out", kNow - 500, "x2"), 0);
    ASSERT_GT(insert_row(db.handle(), "stg_x", "out", kNow - 400, "x3"), 0);
    ASSERT_GT(insert_row(db.handle(), "stg_x", "out", kNow - 100, "x4"), 0);

    StrategyConsoleConfig config;
    config.max_age_days = 30;
    config.max_rows_per_strategy = 2;
    config.max_total_rows = 100;

    const StrategyIoCleanupStats stats =
        cleanup_strategy_io(db.handle(), config, kNow, StrategyIoCleanupOptions{});
    EXPECT_EQ(stats.error, "");
    EXPECT_EQ(stats.deleted_age, 0);
    EXPECT_EQ(stats.deleted_per_strategy, 2);
    EXPECT_EQ(stats.deleted_total, 0);

    const auto remaining =
        select_column_texts(db.handle(), "SELECT content FROM strategy_io ORDER BY id ASC");
    EXPECT_EQ(remaining, (std::vector<std::string>{"x3", "x4"}));
}

TEST_F(StrategyIoTest, CleanupTotalOverflowDeletesOldestByTsThenId) {
    const auto path = db_path();
    ASSERT_EQ(ensure_strategy_db(path).status, Status::Created);
    SqliteDb db(path, SQLITE_OPEN_READWRITE);
    ASSERT_NE(db.handle(), nullptr);

    constexpr int64_t kNow = 3'000'000'000'000LL;
    ASSERT_GT(insert_row(db.handle(), "stg_1", "out", kNow - 1000, "r1"), 0);
    ASSERT_GT(insert_row(db.handle(), "stg_2", "out", kNow - 2000, "r2"), 0);
    ASSERT_GT(insert_row(db.handle(), "stg_3", "out", kNow - 1000, "r3"), 0);
    ASSERT_GT(insert_row(db.handle(), "stg_4", "out", kNow - 2000, "r4"), 0);
    ASSERT_GT(insert_row(db.handle(), "stg_5", "out", kNow - 500, "r5"), 0);

    StrategyConsoleConfig config;
    config.max_age_days = 30;
    config.max_rows_per_strategy = 10;
    config.max_total_rows = 3;

    const StrategyIoCleanupStats stats =
        cleanup_strategy_io(db.handle(), config, kNow, StrategyIoCleanupOptions{});
    EXPECT_EQ(stats.error, "");
    EXPECT_EQ(stats.deleted_age, 0);
    EXPECT_EQ(stats.deleted_per_strategy, 0);
    EXPECT_EQ(stats.deleted_total, 2);

    const auto remaining =
        select_column_texts(db.handle(), "SELECT content FROM strategy_io ORDER BY ts ASC, id ASC");
    // 删 ts 最小的 r2/r4（ts 相同按 id 升序）；保留 r1/r3/r5
    EXPECT_EQ(remaining, (std::vector<std::string>{"r1", "r3", "r5"}));
}

TEST_F(StrategyIoTest, CleanupBatchUsesLimitCommitsPerBatchAndAbortsBetweenBatches) {
    const auto path = db_path();
    ASSERT_EQ(ensure_strategy_db(path).status, Status::Created);
    SqliteDb db(path, SQLITE_OPEN_READWRITE);
    ASSERT_NE(db.handle(), nullptr);

    constexpr int64_t kNow = 4'000'000'000'000LL;
    for (int index = 1; index <= 10; ++index) {
        ASSERT_GT(insert_row(db.handle(), "stg_big", "out", kNow - 1000 + index,
                             "row" + std::to_string(index)),
                  0);
    }

    StrategyConsoleConfig config;
    config.max_age_days = 30;
    config.max_rows_per_strategy = 4;  // 超限 6 行
    config.max_total_rows = 100;
    StrategyIoCleanupOptions options;
    options.batch_size = 3;
    int abort_calls = 0;
    options.should_abort = [&abort_calls]() {
        ++abort_calls;
        // 超龄阶段调用 1 次；单策略第 1 批（调用 2）执行、第 2 批前（调用 3）中止
        return abort_calls >= 3;
    };

    const StrategyIoCleanupStats stats = cleanup_strategy_io(db.handle(), config, kNow, options);
    EXPECT_EQ(stats.error, "");
    EXPECT_TRUE(stats.aborted);
    EXPECT_EQ(stats.deleted_age, 0);
    EXPECT_EQ(stats.deleted_per_strategy, 3);  // 仅首批 LIMIT=3 已提交
    EXPECT_EQ(stats.deleted_total, 0);
    EXPECT_FALSE(stats.vacuum_attempted);
    EXPECT_FALSE(stats.checkpoint_attempted);

    // 批间中止后已提交的批可被其它连接看到（短事务逐批提交），剩余 7 行
    SqliteDb observer(path, SQLITE_OPEN_READONLY);
    ASSERT_NE(observer.handle(), nullptr);
    EXPECT_EQ(observer.scalar_int("SELECT COUNT(*) FROM strategy_io"), 7);
    const auto remaining =
        select_column_texts(observer.handle(), "SELECT content FROM strategy_io ORDER BY id ASC");
    EXPECT_EQ(remaining.front(), "row4");  // 最旧 id 1..3 已删
}

TEST_F(StrategyIoTest, CleanupOnlyDeletesStrategyIoTablesAndLeavesBackupTables) {
    const auto path = db_path();
    ASSERT_EQ(ensure_strategy_db(path).status, Status::Created);
    SqliteDb db(path, SQLITE_OPEN_READWRITE);
    ASSERT_NE(db.handle(), nullptr);
    ASSERT_TRUE(
        db.exec("CREATE TABLE strategy_io_backup (id INTEGER PRIMARY KEY AUTOINCREMENT, "
                "strategy_id TEXT NOT NULL, direction TEXT NOT NULL, ts INTEGER NOT NULL, "
                "content TEXT NOT NULL);"
                "INSERT INTO strategy_io_backup(strategy_id,direction,ts,content) "
                "VALUES('stg_a','out',1,'keep-backup');"));

    constexpr int64_t kNow = 5'000'000'000'000LL;
    ASSERT_GT(insert_row(db.handle(), "stg_a", "out", kNow - 2 * 86'400'000LL, "aged"), 0);
    ASSERT_GT(insert_row(db.handle(), "stg_a", "out", kNow - 100, "fresh"), 0);

    StrategyConsoleConfig config;
    config.max_age_days = 1;
    const StrategyIoCleanupStats stats =
        cleanup_strategy_io(db.handle(), config, kNow, StrategyIoCleanupOptions{});
    EXPECT_EQ(stats.error, "");
    EXPECT_EQ(stats.deleted_age, 1);

    EXPECT_EQ(db.scalar_int("SELECT COUNT(*) FROM strategy_io"), 1);
    EXPECT_EQ(db.scalar_int("SELECT COUNT(*) FROM strategy_io_backup"), 1);
    EXPECT_EQ(db.scalar_text("SELECT content FROM strategy_io_backup"), "keep-backup");
}

TEST_F(StrategyIoTest, CleanupVacuumOnlyWhenFreelistRatioHighAndRestoresBusyTimeout) {
    const auto path = db_path();
    ASSERT_EQ(ensure_strategy_db(path).status, Status::Created);
    SqliteDb db(path, SQLITE_OPEN_READWRITE);
    ASSERT_NE(db.handle(), nullptr);
    ASSERT_EQ(sqlite3_busy_timeout(db.handle(), 9999), SQLITE_OK);

    constexpr int64_t kNow = 6'000'000'000'000LL;
    const std::string payload(3000, 'z');

    // 低占比：少量行不删，无 freelist → 不尝试 VACUUM
    for (int index = 0; index < 3; ++index) {
        ASSERT_GT(insert_row(db.handle(), "stg_small", "out", kNow - 100, payload), 0);
    }
    StrategyConsoleConfig config;
    config.max_age_days = 30;
    const StrategyIoCleanupStats low =
        cleanup_strategy_io(db.handle(), config, kNow, StrategyIoCleanupOptions{});
    EXPECT_EQ(low.error, "");
    EXPECT_FALSE(low.vacuum_attempted);
    EXPECT_FALSE(low.vacuum_performed);
    EXPECT_TRUE(low.checkpoint_attempted);
    EXPECT_TRUE(low.checkpoint_performed);
    EXPECT_EQ(db.scalar_int("PRAGMA busy_timeout"), 9999);

    // 高占比：大量大行全部超龄删除 → freelist 占比 >= 25% → 尝试并完成 VACUUM
    for (int index = 0; index < 120; ++index) {
        ASSERT_GT(insert_row(db.handle(), "stg_big", "out", kNow - 2 * 86'400'000LL, payload), 0);
    }
    StrategyConsoleConfig vacuum_config;
    vacuum_config.max_age_days = 1;
    const StrategyIoCleanupStats high =
        cleanup_strategy_io(db.handle(), vacuum_config, kNow, StrategyIoCleanupOptions{});
    EXPECT_EQ(high.error, "");
    EXPECT_EQ(high.deleted_age, 120);
    EXPECT_TRUE(high.vacuum_attempted);
    EXPECT_TRUE(high.vacuum_performed);
    EXPECT_FALSE(high.vacuum_busy);
    EXPECT_TRUE(high.checkpoint_attempted);
    EXPECT_TRUE(high.checkpoint_performed);
    EXPECT_EQ(db.scalar_int("SELECT COUNT(*) FROM strategy_io"), 3);
    EXPECT_EQ(db.scalar_int("PRAGMA freelist_count"), 0);
    EXPECT_EQ(db.scalar_int("PRAGMA busy_timeout"), 9999);
}

TEST_F(StrategyIoTest, CleanupVacuumBusyIsCaughtAndDoesNotThrow) {
    const auto path = db_path();
    ASSERT_EQ(ensure_strategy_db(path).status, Status::Created);
    SqliteDb db(path, SQLITE_OPEN_READWRITE);
    ASSERT_NE(db.handle(), nullptr);
    ASSERT_EQ(sqlite3_busy_timeout(db.handle(), 7777), SQLITE_OK);

    constexpr int64_t kNow = 7'000'000'000'000LL;
    const std::string payload(3000, 'y');
    for (int index = 0; index < 80; ++index) {
        ASSERT_GT(insert_row(db.handle(), "stg_lock", "out", kNow - 2 * 86'400'000LL, payload), 0);
    }

    std::unique_ptr<SqliteDb> blocker;
    StrategyIoCleanupOptions options;
    options.before_vacuum = [&blocker, &path]() {
        blocker = std::make_unique<SqliteDb>(path, SQLITE_OPEN_READWRITE);
        ASSERT_NE(blocker->handle(), nullptr);
        ASSERT_TRUE(blocker->exec("BEGIN IMMEDIATE;"));
    };

    StrategyConsoleConfig config;
    config.max_age_days = 1;
    StrategyIoCleanupStats stats;
    ASSERT_NO_THROW(stats = cleanup_strategy_io(db.handle(), config, kNow, options));
    EXPECT_TRUE(stats.vacuum_attempted);
    EXPECT_FALSE(stats.vacuum_performed);
    EXPECT_TRUE(stats.vacuum_busy);
    // checkpoint 因写锁 BUSY 属 best-effort，不记为错误
    EXPECT_TRUE(stats.checkpoint_attempted);
    EXPECT_EQ(stats.error, "");
    EXPECT_EQ(stats.deleted_age, 80);

    if (blocker) {
        EXPECT_TRUE(blocker->exec("ROLLBACK;"));
    }
    EXPECT_EQ(db.scalar_int("PRAGMA busy_timeout"), 7777);
}

TEST_F(StrategyIoTest, CleanupDeleteSqlUsesTsAndSidIndexes) {
    const auto path = db_path();
    ASSERT_EQ(ensure_strategy_db(path).status, Status::Created);
    SqliteDb db(path, SQLITE_OPEN_READWRITE);
    ASSERT_NE(db.handle(), nullptr);

    auto plan_for = [&db](const char* prefix, const char* sql, auto&& bind) {
        const std::string full = std::string("EXPLAIN QUERY PLAN ") + sql;
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db.handle(), full.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            ADD_FAILURE() << "explain prepare failed: " << sqlite3_errmsg(db.handle());
            sqlite3_finalize(stmt);
            return std::vector<std::string>{};
        }
        bind(stmt);
        std::vector<std::string> details;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            details.emplace_back(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3)));
        }
        sqlite3_finalize(stmt);
        EXPECT_FALSE(details.empty()) << prefix;
        return details;
    };

    const auto aged_plan = plan_for("aged", kStrategyIoDeleteAgedSql, [](sqlite3_stmt* stmt) {
        sqlite3_bind_int64(stmt, 1, 100);
        sqlite3_bind_int(stmt, 2, 256);
    });
    ASSERT_FALSE(aged_plan.empty());
    EXPECT_NE(std::find_if(aged_plan.begin(), aged_plan.end(),
                           [](const std::string& line) {
                               return line.find("idx_strategy_io_ts") != std::string::npos;
                           }),
              aged_plan.end())
        << aged_plan.front();

    const auto sid_plan =
        plan_for("sid", kStrategyIoDeleteStrategyOverflowSql, [](sqlite3_stmt* stmt) {
            sqlite3_bind_text(stmt, 1, "stg_a", -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(stmt, 2, 256);
        });
    ASSERT_FALSE(sid_plan.empty());
    EXPECT_NE(std::find_if(sid_plan.begin(), sid_plan.end(),
                           [](const std::string& line) {
                               return line.find("idx_strategy_io_sid_id") != std::string::npos;
                           }),
              sid_plan.end())
        << sid_plan.front();

    const auto total_plan = plan_for("total", kStrategyIoDeleteTotalOverflowSql,
                                     [](sqlite3_stmt* stmt) { sqlite3_bind_int(stmt, 1, 256); });
    ASSERT_FALSE(total_plan.empty());
    EXPECT_NE(std::find_if(total_plan.begin(), total_plan.end(),
                           [](const std::string& line) {
                               return line.find("idx_strategy_io_ts") != std::string::npos;
                           }),
              total_plan.end())
        << total_plan.front();
}

// ===== sanitize_utf8_replace：Unicode §3.9 最大合法子部分 =====

TEST(SanitizeUtf8Test, KeepsValidSequencesAndEmbeddedNul) {
    std::string valid = "中文 😀";
    valid.push_back('\0');
    valid += "abc";
    EXPECT_EQ(sanitize_utf8_replace(valid), valid);
    EXPECT_EQ(sanitize_utf8_replace(""), "");
    EXPECT_EQ(sanitize_utf8_replace(std::string("\0", 1)), std::string("\0", 1));
}

TEST(SanitizeUtf8Test, ReplacesInvalidAsMaximalSubparts) {
    const std::string fffd = "\xEF\xBF\xBD";
    EXPECT_EQ(sanitize_utf8_replace("\x80"), fffd);             // 裸 continuation
    EXPECT_EQ(sanitize_utf8_replace("\xBF"), fffd);             // 裸 continuation
    EXPECT_EQ(sanitize_utf8_replace("\xFF"), fffd);             // 非法首字节
    EXPECT_EQ(sanitize_utf8_replace("\xC0\xAF"), fffd + fffd);  // overlong：C0 与 AF 各自非法
    EXPECT_EQ(sanitize_utf8_replace("\xE0\x80\x80"), fffd + fffd + fffd);  // overlong 3 字节
    EXPECT_EQ(sanitize_utf8_replace("\xE4\xB8"), fffd);                    // 截断 3 字节合法前缀
    EXPECT_EQ(sanitize_utf8_replace("\xF0\x9F\x98"), fffd);                // 截断 4 字节合法前缀
    EXPECT_EQ(sanitize_utf8_replace("\xE4"
                                    "A"),
              fffd + "A");  // 合法前缀后接非法字节
    EXPECT_EQ(sanitize_utf8_replace("\xE4\xB8"
                                    "A"),
              fffd + "A");
    EXPECT_EQ(sanitize_utf8_replace("\xED\xA0\x80"), fffd + fffd + fffd);  // 代理区 U+D800
    EXPECT_EQ(sanitize_utf8_replace("\xF4\x90\x80\x80"), fffd + fffd + fffd + fffd);  // >U+10FFFF
    EXPECT_EQ(sanitize_utf8_replace("a\x80"
                                    "中\xFF"
                                    "b"),
              std::string("a") + fffd + "中" + fffd + "b");
    EXPECT_EQ(sanitize_utf8_replace("\xE4\xB8\xAD"
                                    "\xE4\xB8"
                                    "x"),
              std::string("中") + fffd + "x");
}

}  // namespace
}  // namespace dztrader::platform
