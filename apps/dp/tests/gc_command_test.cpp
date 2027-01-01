/**
 * @file gc_command_test.cpp
 * @brief `dzdp_gm gc` 命令层：过期 fetching / ready 回收、未过期不动、dry-run 零写入、
 *        过期 committing 先核对再收敛（未应用 → ready 保留暂存；已应用 → 补 committed 收尾；
 *        行情库不可用 → 保持 committing + commit_unconfirmed）、`--batch-id` 过滤（#820；
 *        契约 rest §2.12.4「长期停在 committing 的批次由 gc 先核对再收敛，不得静默删暂存」）
 *
 * 断言口径：真实临时 `platform.db`（生产 `StagingStore::open()` 建的 DDL）+ 真实临时
 * `market.db`（生产建库门面 `ensure_market_db()`）；库内容断言一律**另开只读连接**直接 SQL
 * 查，不用被测命令的 stdout 当 oracle。「过期」用直接 SQL 把 `updated_at` 改到 2000 年，
 * 不依赖墙钟。
 */
#include "gc_command.h"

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

/// 导入执行日（`dztrader::Date` 天数）：固定值，`committing` 核对时的 plan 判定不随日历漂移。
constexpr std::int32_t kImportDateDays = dztrader::Date{2026, 12, 12}.days_since_epoch();

/// 用来「陈旧化」的 `updated_at`（UTC ISO8601 秒级；远早于任何阈值）。
constexpr std::string_view kVeryOldTimestamp = "2000-01-01T00:00:00Z";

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

std::int64_t create_batch_with_rows(
    gm::StagingStore& store,
    std::span<const ms::InstrumentRecord> rows,
    std::string_view provider = gm::kProviderIdGm,
    ms::InstrumentImportMode mode = ms::InstrumentImportMode::FillGaps) {
    const std::int64_t batch_id = store.create_batch(
        provider, ms::instrument_import_mode_token(mode), nlohmann::json::object());
    store.replace_staging_rows(batch_id, rows);
    return batch_id;
}

std::int64_t create_ready_batch(
    gm::StagingStore& store,
    std::span<const ms::InstrumentRecord> rows,
    std::string_view provider = gm::kProviderIdGm,
    ms::InstrumentImportMode mode = ms::InstrumentImportMode::FillGaps) {
    const std::int64_t batch_id = create_batch_with_rows(store, rows, provider, mode);
    store.mark_ready(batch_id);
    return batch_id;
}

gm::GcRequest make_request(const TestDbs& dbs) {
    gm::GcRequest request;
    request.platform_db_path = dbs.platform_db;
    request.market_db_path = dbs.market_db;
    request.import_date_days = kImportDateDays;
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

/// 输出数组里按 `batch_id` 找条目（找不到返回 nullptr）。
const nlohmann::json* find_entry(const nlohmann::json& entries, std::int64_t batch_id) {
    for (const nlohmann::json& entry : entries) {
        if (entry.at("batch_id").get<std::int64_t>() == batch_id) {
            return &entry;
        }
    }
    return nullptr;
}

/// 直接 SQL 改库（测试前置状态：把批次 `updated_at` 陈旧化 / 改状态）。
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

void make_batch_stale(const std::filesystem::path& platform_db, std::int64_t batch_id) {
    exec_sql(platform_db, "UPDATE data_import_batches SET updated_at='" +
                              std::string(kVeryOldTimestamp) +
                              "' WHERE batch_id=" + std::to_string(batch_id));
}

}  // namespace

// ============================================================================
// 1. 过期 fetching / ready：标 abandoned + 删暂存
// ============================================================================

TEST(GcCommandTest, StaleFetchingAndReadyAbandoned) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_gc_abandon");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::int64_t fetching_id = create_batch_with_rows(
        store, std::vector<ms::InstrumentRecord>{make_record("rb2701", "SHFE", "futures")});
    const std::int64_t ready_id = create_ready_batch(
        store, std::vector<ms::InstrumentRecord>{make_record("rb2702", "SHFE", "futures"),
                                                 make_record("ru2703", "SHFE", "futures")});
    make_batch_stale(dbs.platform_db, fetching_id);
    make_batch_stale(dbs.platform_db, ready_id);

    gm::GcRequest request = make_request(dbs);
    request.fetching_stale_seconds = 60;
    request.ready_stale_seconds = 60;
    request.committing_stale_seconds = 60;
    const gm::CommandResult result = gm::run_gc(request);

    ASSERT_EQ(result.exit_code, gm::kExitOk) << result.error;
    EXPECT_EQ(result.output.at("scanned").get<std::int64_t>(), 2);
    EXPECT_FALSE(result.output.at("dry_run").get<bool>());
    const nlohmann::json& recycled = result.output.at("recycled");
    ASSERT_EQ(recycled.size(), 2U);
    const nlohmann::json* fetching_entry = find_entry(recycled, fetching_id);
    const nlohmann::json* ready_entry = find_entry(recycled, ready_id);
    ASSERT_NE(fetching_entry, nullptr);
    ASSERT_NE(ready_entry, nullptr);
    EXPECT_EQ(fetching_entry->at("previous_status").get<std::string>(),
              ms::kImportBatchStatusFetching);
    EXPECT_EQ(fetching_entry->at("new_status").get<std::string>(), ms::kImportBatchStatusAbandoned);
    EXPECT_EQ(ready_entry->at("previous_status").get<std::string>(), ms::kImportBatchStatusReady);
    EXPECT_EQ(ready_entry->at("new_status").get<std::string>(), ms::kImportBatchStatusAbandoned);

    // 独立 SQL：两个批次都 abandoned，暂存行全部删除。
    EXPECT_EQ(platform_status(dbs.platform_db, fetching_id), ms::kImportBatchStatusAbandoned);
    EXPECT_EQ(platform_status(dbs.platform_db, ready_id), ms::kImportBatchStatusAbandoned);
    EXPECT_EQ(staging_count(dbs.platform_db, fetching_id), 0);
    EXPECT_EQ(staging_count(dbs.platform_db, ready_id), 0);
}

// ============================================================================
// 2. 未过期批次不动（阈值 3600 s）
// ============================================================================

TEST(GcCommandTest, FreshBatchesUntouched) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_gc_fresh");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::int64_t fetching_id = create_batch_with_rows(
        store, std::vector<ms::InstrumentRecord>{make_record("rb2701", "SHFE", "futures")});
    const std::int64_t ready_id = create_ready_batch(
        store, std::vector<ms::InstrumentRecord>{make_record("rb2702", "SHFE", "futures"),
                                                 make_record("ru2703", "SHFE", "futures")});

    gm::GcRequest request = make_request(dbs);
    request.fetching_stale_seconds = 3600;
    request.ready_stale_seconds = 3600;
    request.committing_stale_seconds = 3600;
    const gm::CommandResult result = gm::run_gc(request);

    ASSERT_EQ(result.exit_code, gm::kExitOk) << result.error;
    EXPECT_EQ(result.output.at("scanned").get<std::int64_t>(), 0);
    EXPECT_TRUE(result.output.at("recycled").empty());
    EXPECT_TRUE(result.output.at("reconciled").empty());
    EXPECT_EQ(platform_status(dbs.platform_db, fetching_id), ms::kImportBatchStatusFetching);
    EXPECT_EQ(platform_status(dbs.platform_db, ready_id), ms::kImportBatchStatusReady);
    EXPECT_EQ(staging_count(dbs.platform_db, fetching_id), 1);
    EXPECT_EQ(staging_count(dbs.platform_db, ready_id), 2);
}

// ============================================================================
// 3. `--dry-run`：列出候选但零写入（状态 / 暂存 / updated_at 全不变）
// ============================================================================

TEST(GcCommandTest, DryRunWritesNothing) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_gc_dry_run");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::int64_t fetching_id = create_batch_with_rows(
        store, std::vector<ms::InstrumentRecord>{make_record("rb2701", "SHFE", "futures")});
    const std::int64_t ready_id = create_ready_batch(
        store, std::vector<ms::InstrumentRecord>{make_record("rb2702", "SHFE", "futures"),
                                                 make_record("ru2703", "SHFE", "futures")});
    const std::int64_t committing_id = create_ready_batch(
        store, std::vector<ms::InstrumentRecord>{make_record("ag2704", "SHFE", "futures")});
    ASSERT_TRUE(store.transition_status(committing_id, ms::kImportBatchStatusReady,
                                        ms::kImportBatchStatusCommitting));
    for (const std::int64_t batch_id : {fetching_id, ready_id, committing_id}) {
        make_batch_stale(dbs.platform_db, batch_id);
    }
    const std::string batches_before = join_rows(dbs.platform_db,
                                                 "SELECT batch_id || '|' || status || '|' || "
                                                 "updated_at || '|' || COALESCE(failure_json, '') "
                                                 "FROM data_import_batches ORDER BY batch_id");

    gm::GcRequest request = make_request(dbs);
    request.dry_run = true;
    request.fetching_stale_seconds = 60;
    request.ready_stale_seconds = 60;
    request.committing_stale_seconds = 60;
    const gm::CommandResult result = gm::run_gc(request);

    ASSERT_EQ(result.exit_code, gm::kExitOk) << result.error;
    EXPECT_TRUE(result.output.at("dry_run").get<bool>());
    EXPECT_EQ(result.output.at("scanned").get<std::int64_t>(), 3);
    const nlohmann::json& recycled = result.output.at("recycled");
    const nlohmann::json& reconciled = result.output.at("reconciled");
    ASSERT_EQ(recycled.size(), 2U);
    ASSERT_EQ(reconciled.size(), 1U);
    for (const nlohmann::json& entry : recycled) {
        EXPECT_EQ(entry.at("action").get<std::string>(), "abandon");
        EXPECT_EQ(entry.at("new_status").get<std::string>(), ms::kImportBatchStatusAbandoned);
    }
    EXPECT_EQ(reconciled.at(0).at("batch_id").get<std::int64_t>(), committing_id);
    EXPECT_EQ(reconciled.at(0).at("action").get<std::string>(), "reconcile");

    // 零写入：状态 / updated_at / 暂存行数全部保持原样。
    EXPECT_EQ(join_rows(dbs.platform_db,
                        "SELECT batch_id || '|' || status || '|' || updated_at || '|' || "
                        "COALESCE(failure_json, '') FROM data_import_batches ORDER BY batch_id"),
              batches_before);
    EXPECT_EQ(platform_status(dbs.platform_db, fetching_id), ms::kImportBatchStatusFetching);
    EXPECT_EQ(platform_status(dbs.platform_db, ready_id), ms::kImportBatchStatusReady);
    EXPECT_EQ(platform_status(dbs.platform_db, committing_id), ms::kImportBatchStatusCommitting);
    EXPECT_EQ(staging_count(dbs.platform_db, fetching_id), 1);
    EXPECT_EQ(staging_count(dbs.platform_db, ready_id), 2);
    EXPECT_EQ(staging_count(dbs.platform_db, committing_id), 1);
}

// ============================================================================
// 4. 过期 committing（apply 未生效）→ ready、暂存保留、failure 清空
// ============================================================================

TEST(GcCommandTest, StaleCommittingNotAppliedConvergesToReady) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_gc_committing_ready");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::int64_t batch_id = create_ready_batch(
        store, std::vector<ms::InstrumentRecord>{make_record("rb2701", "SHFE", "futures"),
                                                 make_record("rb2702", "SHFE", "futures")});
    // 模拟「已置 committing、apply 事务未提交就崩溃」：行情库一行未写。
    ASSERT_TRUE(store.transition_status(batch_id, ms::kImportBatchStatusReady,
                                        ms::kImportBatchStatusCommitting));
    make_batch_stale(dbs.platform_db, batch_id);

    gm::GcRequest request = make_request(dbs);
    request.committing_stale_seconds = 60;
    const gm::CommandResult result = gm::run_gc(request);

    ASSERT_EQ(result.exit_code, gm::kExitOk) << result.error;
    EXPECT_EQ(result.output.at("scanned").get<std::int64_t>(), 1);
    const nlohmann::json& reconciled = result.output.at("reconciled");
    ASSERT_EQ(reconciled.size(), 1U);
    EXPECT_EQ(reconciled.at(0).at("batch_id").get<std::int64_t>(), batch_id);
    EXPECT_EQ(reconciled.at(0).at("new_status").get<std::string>(), ms::kImportBatchStatusReady);

    // 独立 SQL：批次回 ready、暂存保留（可重新预览后提交）、failure_json 清空、行情库仍空。
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusReady);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 2);
    EXPECT_EQ(query_int(dbs.platform_db,
                        "SELECT failure_json IS NULL FROM data_import_batches WHERE batch_id=" +
                            std::to_string(batch_id)),
              1);
    EXPECT_EQ(query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments"), 0);
}

// ============================================================================
// 5. 过期 committing（apply 已提交）→ 补 committed 收尾、暂存清零
// ============================================================================

TEST(GcCommandTest, StaleCommittingAppliedConvergesToCommitted) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_gc_committing_committed");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::vector<ms::InstrumentRecord> rows{make_record("rb2701", "SHFE", "futures")};
    const std::int64_t batch_id = create_ready_batch(store, rows);
    ASSERT_TRUE(store.transition_status(batch_id, ms::kImportBatchStatusReady,
                                        ms::kImportBatchStatusCommitting));
    // 模拟「apply 事务已提交、平台库收尾前崩溃」：用生产 apply 把行写进行情库。
    {
        SQLite::Database db(dbs.market_db.string(), SQLITE_OPEN_READWRITE);
        const ms::InstrumentImportSummary summary = ms::apply_instrument_import(
            db, rows, ms::InstrumentImportMode::FillGaps,
            gm::provider_gateway_for(gm::kProviderIdGm), kImportDateDays);
        EXPECT_EQ(summary.counts.insert, 1);
    }
    const std::int64_t market_rows_before =
        query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments");
    make_batch_stale(dbs.platform_db, batch_id);

    gm::GcRequest request = make_request(dbs);
    request.committing_stale_seconds = 60;
    const gm::CommandResult result = gm::run_gc(request);

    ASSERT_EQ(result.exit_code, gm::kExitOk) << result.error;
    const nlohmann::json& reconciled = result.output.at("reconciled");
    ASSERT_EQ(reconciled.size(), 1U);
    EXPECT_EQ(reconciled.at(0).at("batch_id").get<std::int64_t>(), batch_id);
    EXPECT_EQ(reconciled.at(0).at("new_status").get<std::string>(),
              ms::kImportBatchStatusCommitted);

    // 独立 SQL：批次 committed + summary_json 非空、暂存清零、行情库行数不变（重放未重复写）。
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusCommitted);
    EXPECT_FALSE(
        query_text(dbs.platform_db, "SELECT summary_json FROM data_import_batches WHERE batch_id=" +
                                        std::to_string(batch_id))
            .empty());
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 0);
    EXPECT_EQ(query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments"), market_rows_before);
    EXPECT_EQ(
        query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments WHERE instrument_id='rb2701'"),
        1);
}

// ============================================================================
// 6. 过期 committing 但行情库不可用：保持 committing + commit_unconfirmed、暂存保留
// ============================================================================

TEST(GcCommandTest, StaleCommittingWithMissingMarketStaysCommitting) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_gc_committing_unconfirmed");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::int64_t batch_id = create_ready_batch(
        store, std::vector<ms::InstrumentRecord>{make_record("rb2701", "SHFE", "futures"),
                                                 make_record("rb2702", "SHFE", "futures")});
    ASSERT_TRUE(store.transition_status(batch_id, ms::kImportBatchStatusReady,
                                        ms::kImportBatchStatusCommitting));
    make_batch_stale(dbs.platform_db, batch_id);
    const std::filesystem::path absent_market = dbs.dir / "db" / "absent_market.db";
    ASSERT_FALSE(std::filesystem::exists(absent_market));

    gm::GcRequest request = make_request(dbs);
    request.market_db_path = absent_market;
    request.committing_stale_seconds = 60;
    const gm::CommandResult result = gm::run_gc(request);

    ASSERT_EQ(result.exit_code, gm::kExitOk) << result.error;
    const nlohmann::json& reconciled = result.output.at("reconciled");
    ASSERT_EQ(reconciled.size(), 1U);
    EXPECT_EQ(reconciled.at(0).at("batch_id").get<std::int64_t>(), batch_id);
    EXPECT_EQ(reconciled.at(0).at("new_status").get<std::string>(),
              ms::kImportBatchStatusCommitting);

    // 独立 SQL：状态保持 committing、failure_json 记 commit_unconfirmed、暂存不删、不建行情库。
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusCommitting);
    const std::string failure_json =
        query_text(dbs.platform_db, "SELECT failure_json FROM data_import_batches WHERE batch_id=" +
                                        std::to_string(batch_id));
    ASSERT_FALSE(failure_json.empty());
    EXPECT_EQ(nlohmann::json::parse(failure_json).at("code").get<std::string>(),
              "commit_unconfirmed");
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 2);
    EXPECT_FALSE(std::filesystem::exists(absent_market)) << absent_market;
}

// ============================================================================
// 7. 暂存库缺失：no-op（exit 0、scanned 0、绝不建库）
// ============================================================================

TEST(GcCommandTest, MissingPlatformDbIsNoop) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_gc_no_platform");
    ASSERT_FALSE(std::filesystem::exists(dbs.platform_db)) << dbs.platform_db;

    const gm::CommandResult result = gm::run_gc(make_request(dbs));

    ASSERT_EQ(result.exit_code, gm::kExitOk) << result.error;
    EXPECT_EQ(result.output.at("scanned").get<std::int64_t>(), 0);
    EXPECT_FALSE(result.output.at("dry_run").get<bool>());
    EXPECT_TRUE(result.output.at("recycled").empty());
    EXPECT_TRUE(result.output.at("reconciled").empty());
    EXPECT_FALSE(std::filesystem::exists(dbs.platform_db)) << dbs.platform_db;
}

// ============================================================================
// 8. `--batch-id` 过滤：只回收指定批次，其它过期批次不动
// ============================================================================

TEST(GcCommandTest, BatchIdFilterOnlyTouchesOne) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_gc_batch_filter");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::int64_t first_id = create_ready_batch(
        store, std::vector<ms::InstrumentRecord>{make_record("rb2701", "SHFE", "futures")});
    const std::int64_t second_id = create_ready_batch(
        store, std::vector<ms::InstrumentRecord>{make_record("rb2702", "SHFE", "futures"),
                                                 make_record("ru2703", "SHFE", "futures")});
    make_batch_stale(dbs.platform_db, first_id);
    make_batch_stale(dbs.platform_db, second_id);

    gm::GcRequest request = make_request(dbs);
    request.ready_stale_seconds = 60;
    request.batch_id = first_id;
    const gm::CommandResult result = gm::run_gc(request);

    ASSERT_EQ(result.exit_code, gm::kExitOk) << result.error;
    EXPECT_EQ(result.output.at("scanned").get<std::int64_t>(), 1);
    const nlohmann::json& recycled = result.output.at("recycled");
    ASSERT_EQ(recycled.size(), 1U);
    EXPECT_EQ(recycled.at(0).at("batch_id").get<std::int64_t>(), first_id);
    EXPECT_EQ(platform_status(dbs.platform_db, first_id), ms::kImportBatchStatusAbandoned);
    EXPECT_EQ(staging_count(dbs.platform_db, first_id), 0);
    // 另一个过期 ready 批次不在过滤范围内：状态与暂存原样保留。
    EXPECT_EQ(platform_status(dbs.platform_db, second_id), ms::kImportBatchStatusReady);
    EXPECT_EQ(staging_count(dbs.platform_db, second_id), 2);
}

// ============================================================================
// 9. committing 批次头 mode 损坏：无法核对 ⇒ 保持 committing + commit_unconfirmed，不删暂存
// ============================================================================

TEST(GcCommandTest, StaleCommittingWithInvalidModeStaysCommitting) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_gc_bad_mode");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::vector<ms::InstrumentRecord> rows{make_record("rb2701", "SHFE", "futures")};
    const std::int64_t batch_id = create_ready_batch(store, rows);
    ASSERT_TRUE(store.transition_status(batch_id, ms::kImportBatchStatusReady,
                                        ms::kImportBatchStatusCommitting));
    exec_sql(dbs.platform_db,
             "UPDATE data_import_batches SET mode='bogus_mode', updated_at='2000-01-01T00:00:00Z'"
             " WHERE batch_id=" +
                 std::to_string(batch_id));

    gm::GcRequest request = make_request(dbs);
    request.committing_stale_seconds = 60;
    const gm::CommandResult result = gm::run_gc(request);
    ASSERT_EQ(result.exit_code, gm::kExitOk) << result.error;
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusCommitting);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 1);
    const std::string failure_json =
        query_text(dbs.platform_db, "SELECT failure_json FROM data_import_batches WHERE batch_id=" +
                                        std::to_string(batch_id));
    ASSERT_FALSE(failure_json.empty());
    EXPECT_EQ(nlohmann::json::parse(failure_json).at("code").get<std::string>(),
              "commit_unconfirmed");
}
