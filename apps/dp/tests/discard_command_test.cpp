/**
 * @file discard_command_test.cpp
 * @brief `dzdp_gm discard` 命令层：ready / failed → discarded 且只删暂存（合约表一行不动）、
 *        重复取消幂等、committed / fetching 拒绝、批次不存在、暂存库缺失（#820；契约
 *        rest §2.12.5）
 *
 * 断言口径：真实临时 `platform.db`（生产 `StagingStore::open()` 建的 DDL）+ 真实临时
 * `market.db`（生产建库门面 `ensure_market_db()`）；库内容断言一律**另开只读连接**直接 SQL
 * 查，不用被测命令的 stdout 当 oracle。
 */
#include "discard_command.h"

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sqlite3.h>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <dztrader/date_time/date.h>
#include <dztrader/dbschema/table_schema.h>
#include <dztrader/marketstore/import_batch_state.h>
#include <dztrader/marketstore/instrument_import.h>
#include <dztrader/marketstore/instrument_schema.h>
#include <dztrader/marketstore/instruments.h>
#include <dztrader/marketstore/market_db.h>

#include <nlohmann/json.hpp>

#include "provider_error.h"
#include "provider_identity.h"
#include "staging_store.h"
#include "test_temp_dir.h"

#include <gtest/gtest.h>

namespace {

namespace gm = dztrader::dp::gm;
namespace ms = dztrader::marketstore;

struct TestDbs {
    std::filesystem::path dir;
    std::filesystem::path platform_db;
    std::filesystem::path market_db;
};

TestDbs make_test_dbs(std::string_view name) {
    TestDbs dbs;
    dbs.dir = dztrader::test::unique_temp_dir_tracked(name);
    std::filesystem::create_directories(dbs.dir / "db");
    dbs.platform_db = dbs.dir / "db" / "platform.db";
    dbs.market_db = dbs.dir / "db" / "market.db";
    (void)ms::ensure_market_db(dbs.market_db);
    return dbs;
}

ms::InstrumentRecord make_record(std::string instrument_id,
                                 std::string exchange,
                                 std::string product_class) {
    ms::InstrumentRecord record;
    record.instrument_id = std::move(instrument_id);
    record.exchange_id = std::move(exchange);
    record.instrument_name = "test instrument";
    record.product_class = std::move(product_class);
    record.contract_size = 10.0;
    record.step_size = 1.0;
    record.price_tick = 1.0;
    record.list_date = dztrader::Date{2026, 1, 16}.days_since_epoch();
    record.last_trade_date = dztrader::Date{2027, 1, 15}.days_since_epoch();
    record.updated_at = 1700000000123;  // 存量行写端要求合法 updated_at
    return record;
}

std::int64_t create_ready_batch(
    gm::StagingStore& store,
    std::span<const ms::InstrumentRecord> rows,
    std::string_view provider = gm::kProviderIdGm,
    ms::InstrumentImportMode mode = ms::InstrumentImportMode::FillGaps) {
    const std::int64_t batch_id = store.create_batch(
        provider, ms::instrument_import_mode_token(mode), nlohmann::json::object());
    store.replace_staging_rows(batch_id, rows);
    store.mark_ready(batch_id);
    return batch_id;
}

gm::DiscardRequest make_request(const TestDbs& dbs, std::int64_t batch_id) {
    gm::DiscardRequest request;
    request.platform_db_path = dbs.platform_db;
    request.batch_id = batch_id;
    return request;
}

// ---- 只读 oracle（另开连接，不复用被测对象的连接） ----

std::int64_t query_int(const std::filesystem::path& db_path, const std::string& sql) {
    SQLite::Database db(db_path.string(), SQLITE_OPEN_READONLY);
    return db.execAndGet(sql).getInt64();
}

std::string query_text(const std::filesystem::path& db_path, const std::string& sql) {
    SQLite::Database db(db_path.string(), SQLITE_OPEN_READONLY);
    return db.execAndGet(sql).getString();
}

/// 逐行取第一列，用 `\n` 连接（用于「内容不变」的全量快照对比）。
std::string join_rows(const std::filesystem::path& db_path, const std::string& sql) {
    SQLite::Database db(db_path.string(), SQLITE_OPEN_READONLY);
    SQLite::Statement statement(db, sql);
    std::string joined;
    while (statement.executeStep()) {
        joined += statement.getColumn(0).getString();
        joined += '\n';
    }
    return joined;
}

std::string platform_status(const std::filesystem::path& platform_db, std::int64_t batch_id) {
    return query_text(platform_db, "SELECT status FROM data_import_batches WHERE batch_id=" +
                                       std::to_string(batch_id));
}

std::int64_t staging_count(const std::filesystem::path& platform_db, std::int64_t batch_id) {
    return query_int(platform_db, "SELECT COUNT(*) FROM data_import_staging WHERE batch_id=" +
                                      std::to_string(batch_id));
}

/// 用生产写端表示层写入一行既有合约。
void seed_market_row(const std::filesystem::path& market_db,
                     const ms::InstrumentRecord& record,
                     std::string_view gateway = "dztd_legacy") {
    SQLite::Database db(market_db.string(), SQLITE_OPEN_READWRITE);
    SQLite::Statement statement(db, dztrader::dbschema::build_upsert_sql(ms::instruments_schema()));
    ASSERT_TRUE(ms::bind_instrument(statement, record, gateway)) << record.instrument_id;
    statement.exec();
}

/// 直接 SQL 改库（只做测试前置状态）。
void exec_sql(const std::filesystem::path& db_path, const std::string& sql) {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(db_path.string().c_str(), &db, SQLITE_OPEN_READWRITE, nullptr),
              SQLITE_OK);
    char* error_message = nullptr;
    const int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error_message);
    EXPECT_EQ(rc, SQLITE_OK) << (error_message != nullptr ? error_message : "");
    if (error_message != nullptr) {
        sqlite3_free(error_message);
    }
    sqlite3_close(db);
}

}  // namespace

// ============================================================================
// 1. ready 批次取消：只删暂存、状态 discarded、行情库一行不动
// ============================================================================

TEST(DiscardCommandTest, DiscardReadyDeletesStagingOnly) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_discard_ready");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    seed_market_row(dbs.market_db, make_record("rb2601", "SHFE", "futures"));
    const std::string market_before =
        join_rows(dbs.market_db,
                  "SELECT instrument_id || '|' || gateway || '|' || updated_at FROM instruments "
                  "ORDER BY instrument_id");

    const std::vector<ms::InstrumentRecord> rows{
        make_record("rb2701", "SHFE", "futures"),
        make_record("rb2702", "SHFE", "futures"),
        make_record("ru2703", "SHFE", "futures"),
    };
    const std::int64_t batch_id = create_ready_batch(store, rows);

    const gm::CommandResult result = gm::run_discard(make_request(dbs, batch_id));

    ASSERT_EQ(result.exit_code, gm::kExitOk) << result.error;
    EXPECT_EQ(result.output.at("batch_id").get<std::int64_t>(), batch_id);
    EXPECT_EQ(result.output.at("status").get<std::string>(), ms::kImportBatchStatusDiscarded);
    EXPECT_EQ(result.output.at("discarded_rows").get<std::int64_t>(), 3);
    // 状态 changed → discarded；暂存行清零；行情库内容逐字节不变。
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusDiscarded);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 0);
    const std::string market_after =
        join_rows(dbs.market_db,
                  "SELECT instrument_id || '|' || gateway || '|' || updated_at FROM instruments "
                  "ORDER BY instrument_id");
    EXPECT_EQ(market_before, market_after);
    EXPECT_EQ(query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments"), 1);
}

// ============================================================================
// 2. 重复取消幂等：再跑一次 exit 0、discarded_rows = 0、状态仍 discarded
// ============================================================================

TEST(DiscardCommandTest, RepeatDiscardIsIdempotent) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_discard_repeat");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::vector<ms::InstrumentRecord> rows{
        make_record("rb2701", "SHFE", "futures"),
        make_record("rb2702", "SHFE", "futures"),
    };
    const std::int64_t batch_id = create_ready_batch(store, rows);

    const gm::CommandResult first = gm::run_discard(make_request(dbs, batch_id));
    ASSERT_EQ(first.exit_code, gm::kExitOk) << first.error;
    ASSERT_EQ(first.output.at("discarded_rows").get<std::int64_t>(), 2);

    const gm::CommandResult second = gm::run_discard(make_request(dbs, batch_id));
    EXPECT_EQ(second.exit_code, gm::kExitOk) << second.error;
    EXPECT_EQ(second.output.at("discarded_rows").get<std::int64_t>(), 0);
    EXPECT_EQ(second.output.at("status").get<std::string>(), ms::kImportBatchStatusDiscarded);
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusDiscarded);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 0);
}

// ============================================================================
// 3. failed 批次允许取消 → discarded
// ============================================================================

TEST(DiscardCommandTest, DiscardFailedBatchAllowed) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_discard_failed");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::vector<ms::InstrumentRecord> rows{make_record("rb2701", "SHFE", "futures")};
    const std::int64_t batch_id = create_ready_batch(store, rows);
    ASSERT_TRUE(store.transition_status(batch_id, ms::kImportBatchStatusReady,
                                        ms::kImportBatchStatusFailed));

    const gm::CommandResult result = gm::run_discard(make_request(dbs, batch_id));

    ASSERT_EQ(result.exit_code, gm::kExitOk) << result.error;
    EXPECT_EQ(result.output.at("discarded_rows").get<std::int64_t>(), 1);
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusDiscarded);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 0);
}

// ============================================================================
// 4. committed 批次拒绝取消（已写入的数据不能靠取消回滚）：exit 13、状态 / 暂存不变
// ============================================================================

TEST(DiscardCommandTest, DiscardCommittedRejected) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_discard_committed");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::vector<ms::InstrumentRecord> rows{
        make_record("rb2701", "SHFE", "futures"),
        make_record("rb2702", "SHFE", "futures"),
        make_record("ru2703", "SHFE", "futures"),
    };
    const std::int64_t batch_id = create_ready_batch(store, rows);
    // 置 committed（保留暂存行，用来看「非法状态拒绝发生在其删除之前」）。
    exec_sql(dbs.platform_db, "UPDATE data_import_batches SET status='committed' WHERE batch_id=" +
                                  std::to_string(batch_id));

    const gm::CommandResult result = gm::run_discard(make_request(dbs, batch_id));

    EXPECT_EQ(result.exit_code, gm::kExitInvalidBatchState) << result.error;
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusCommitted);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 3);
    EXPECT_EQ(query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments"), 0);
}

// ============================================================================
// 5. fetching 批次拒绝取消（在途任务交给 gc 收敛）：exit 14
// ============================================================================

TEST(DiscardCommandTest, DiscardFetchingRejected) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_discard_fetching");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::int64_t batch_id = store.create_batch(
        gm::kProviderIdGm, ms::instrument_import_mode_token(ms::InstrumentImportMode::FillGaps),
        nlohmann::json::object());
    const std::vector<ms::InstrumentRecord> rows{make_record("rb2701", "SHFE", "futures")};
    store.replace_staging_rows(batch_id, rows);

    const gm::CommandResult result = gm::run_discard(make_request(dbs, batch_id));

    EXPECT_EQ(result.exit_code, gm::kExitBatchBusy) << result.error;
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusFetching);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 1);
}

// ============================================================================
// 6. 批次不存在：exit 12
// ============================================================================

TEST(DiscardCommandTest, DiscardMissingBatch) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_discard_missing");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);

    const gm::CommandResult result = gm::run_discard(make_request(dbs, 424242));

    EXPECT_EQ(result.exit_code, gm::kExitBatchNotFound) << result.error;
    EXPECT_TRUE(result.output.is_null());
    EXPECT_EQ(query_int(dbs.platform_db, "SELECT COUNT(*) FROM data_import_batches"), 0);
}

// ============================================================================
// 7. 暂存库缺失：exit 11 且绝不凭空建库
// ============================================================================

TEST(DiscardCommandTest, DiscardMissingPlatformDb) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_discard_no_platform");
    ASSERT_FALSE(std::filesystem::exists(dbs.platform_db)) << dbs.platform_db;

    const gm::CommandResult result = gm::run_discard(make_request(dbs, 1));

    EXPECT_EQ(result.exit_code, gm::kExitStaging) << result.error;
    EXPECT_TRUE(result.output.is_null());
    EXPECT_FALSE(std::filesystem::exists(dbs.platform_db)) << dbs.platform_db;
}

// ============================================================================
// 8. 注入收尾失败：结果未确认（exit 19），单事务回滚、暂存/状态原样保留
// ============================================================================

TEST(DiscardCommandTest, DiscardFailureIsUnconfirmedAndKeepsStaging) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_discard_fail");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::vector<ms::InstrumentRecord> rows{make_record("rb2701", "SHFE", "futures"),
                                                 make_record("rb2702", "SHFE", "futures")};
    const std::int64_t batch_id = create_ready_batch(store, rows);

    // 注入：置 discarded 的更新 ABORT ⇒ discard_batch 单事务回滚（暂存不删、状态不变）。
    exec_sql(dbs.platform_db,
             "CREATE TRIGGER dz_test_fail_discard BEFORE UPDATE ON data_import_batches "
             "WHEN NEW.status = 'discarded' "
             "BEGIN SELECT RAISE(ABORT, 'injected discard failure'); END;");
    const gm::CommandResult result = gm::run_discard(make_request(dbs, batch_id));
    EXPECT_EQ(result.exit_code, gm::kExitDiscardUnconfirmed) << result.error;
    EXPECT_TRUE(result.output.is_null());
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusReady);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 2);

    // 去掉注入后同一批次可正常取消（不丢数据）。
    exec_sql(dbs.platform_db, "DROP TRIGGER dz_test_fail_discard;");
    const gm::CommandResult retried = gm::run_discard(make_request(dbs, batch_id));
    ASSERT_EQ(retried.exit_code, gm::kExitOk) << retried.error;
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusDiscarded);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 0);
}
