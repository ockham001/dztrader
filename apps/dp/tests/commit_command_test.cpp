/**
 * @file commit_command_test.cpp
 * @brief `dzdp_gm commit` 命令层：预览 / 库版本令牌 / 状态机 / 单事务应用与收尾 / 幂等 /
 *        写锁回滚 / 郑商所规范化 / `product_id` 推导 / 空批次（#820）
 *
 * 断言口径（全部只看外部可观察量）：
 * - **真实临时库**：`platform.db` 由生产 `StagingStore::open()` 建（DDL 来自暂存表声明），
 *   `market.db` 由生产建库门面 `ensure_market_db()` 建；不 mock SQL 层；
 * - 库内容断言一律**另开只读连接**直接 SQL 查，不用被测命令的 stdout 当 oracle；
 * - 导入执行日固定为 2026-12-12（`request.import_date_days`），郑商所「已到期」判定不随
 *   日历漂移；`market_version` 令牌用实现同一函数 `marketstore::market_version_token()`
 *   在只读连接上算（只用于构造「正确令牌」，行为断言走独立 SQL）。
 *
 * 语义源：《帧契约：rest》§2.12.4（提交状态机、令牌过期、写锁 / 未确认边界）、
 * 《帧契约：合约信息》§5（郑商所三位月份规范化 / `product_id` 重建）。
 */
#include "commit_command.h"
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
#include <dztrader/marketstore/market_version.h>
#include <dztrader/types.h>

#include <nlohmann/json.hpp>

#include "provider_error.h"
#include "provider_identity.h"
#include "staging_store.h"
#include "test_temp_dir.h"

#include <gtest/gtest.h>

namespace {

namespace gm = dztrader::dp::gm;
namespace ms = dztrader::marketstore;

/// 导入执行日（`dztrader::Date` 天数）：固定值，避免郑商所「已到期」判定随日历漂移。
constexpr std::int32_t kImportDateDays = dztrader::Date{2026, 12, 12}.days_since_epoch();

/// 每个用例独立的真实临时库（platform.db 按需创建；market.db 由生产建库门面建好）。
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

/// 一条合法期货记录（默认 SHFE 螺纹）；只改用例关心的字段。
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

/// 建一个 `ready` 批次并写入暂存行（真实走 `create_batch` + `replace_staging_rows` +
/// `mark_ready` 生产路径）。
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

gm::CommitRequest make_request(const TestDbs& dbs, std::int64_t batch_id) {
    gm::CommitRequest request;
    request.platform_db_path = dbs.platform_db;
    request.market_db_path = dbs.market_db;
    request.batch_id = batch_id;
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

double query_double(const std::filesystem::path& db_path, const std::string& sql) {
    SQLite::Database db(db_path.string(), SQLITE_OPEN_READONLY);
    return db.execAndGet(sql).getDouble();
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

/// 写入 / DDL（触发器注入用；只用于测试注入，不用于写业务数据）。
void exec_sql(const std::filesystem::path& db_path, const std::string& sql) {
    SQLite::Database db(db_path.string(), SQLITE_OPEN_READWRITE);
    db.exec(sql);
}

/// 行情库内容令牌（与实现同函数；只用于构造「正确令牌」）。
std::string market_version_of(const std::filesystem::path& market_db) {
    SQLite::Database db(market_db.string(), SQLITE_OPEN_READONLY);
    return ms::market_version_token(db);
}

/// 用生产写端表示层写入一行既有合约（对应真实库中已存在的合约行）。
void seed_market_row(const std::filesystem::path& market_db,
                     const ms::InstrumentRecord& record,
                     std::string_view gateway = "dztd_legacy") {
    SQLite::Database db(market_db.string(), SQLITE_OPEN_READWRITE);
    SQLite::Statement statement(db, dztrader::dbschema::build_upsert_sql(ms::instruments_schema()));
    ASSERT_TRUE(ms::bind_instrument(statement, record, gateway)) << record.instrument_id;
    statement.exec();
}

}  // namespace

// ============================================================================
// 1. `--preview` 只算统计 + 令牌，不写任何库
// ============================================================================

TEST(CommitCommandTest, PreviewReportsCountsAndTokenWithoutWriting) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_commit_preview");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::vector<ms::InstrumentRecord> rows{
        make_record("rb2701", "SHFE", "futures"),
        make_record("rb2702", "SHFE", "futures"),
    };
    const std::int64_t batch_id = create_ready_batch(store, rows);

    gm::CommitRequest request = make_request(dbs, batch_id);
    request.preview = true;
    const gm::CommandResult result = gm::run_commit(request);

    ASSERT_EQ(result.exit_code, gm::kExitOk) << result.error;
    EXPECT_TRUE(result.error.empty());
    ASSERT_TRUE(result.output.is_object());
    EXPECT_EQ(result.output.at("batch_id").get<std::int64_t>(), batch_id);
    EXPECT_EQ(result.output.at("status").get<std::string>(), ms::kImportBatchStatusReady);

    const nlohmann::json& preview = result.output.at("preview");
    EXPECT_EQ(preview.at("insert").get<std::int64_t>(), 2);
    EXPECT_EQ(preview.at("fill").get<std::int64_t>(), 0);
    EXPECT_EQ(preview.at("staged_rows").get<std::int64_t>(), 2);
    const std::string token = preview.at("market_version").get<std::string>();
    EXPECT_EQ(token.rfind("mv1-", 0), 0U) << token;
    EXPECT_EQ(token.size(), 20U) << token;
    EXPECT_FALSE(preview.at("computed_at").get<std::string>().empty());

    // 未写任何库：market 0 行、批次仍 ready、暂存 2 行。
    EXPECT_EQ(query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments"), 0);
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusReady);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 2);
}

// ============================================================================
// 2. ready 批次缺版本令牌 = 用法错误（exit 2，不写库）
// ============================================================================

TEST(CommitCommandTest, MissingTokenOnReadyBatchIsUsageError) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_commit_missing_token");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::vector<ms::InstrumentRecord> rows{make_record("rb2701", "SHFE", "futures")};
    const std::int64_t batch_id = create_ready_batch(store, rows);

    const gm::CommandResult result = gm::run_commit(make_request(dbs, batch_id));

    EXPECT_EQ(result.exit_code, gm::kExitUsage);
    EXPECT_FALSE(result.error.empty());
    EXPECT_TRUE(result.output.is_null());
    EXPECT_EQ(query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments"), 0);
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusReady);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 1);
}

// ============================================================================
// 3. 预览过期：旧令牌被拒（exit 15），零写入、批次仍 ready
// ============================================================================

TEST(CommitCommandTest, StaleTokenRejectedWithoutWrites) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_commit_stale");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::vector<ms::InstrumentRecord> rows{
        make_record("rb2701", "SHFE", "futures"),
        make_record("rb2702", "SHFE", "futures"),
    };
    const std::int64_t batch_id = create_ready_batch(store, rows);

    gm::CommitRequest preview_request = make_request(dbs, batch_id);
    preview_request.preview = true;
    const gm::CommandResult preview = gm::run_commit(preview_request);
    ASSERT_EQ(preview.exit_code, gm::kExitOk) << preview.error;
    const std::string stale_token =
        preview.output.at("preview").at("market_version").get<std::string>();

    // 预览之后库内容变了（手工写入一行，真实写端表示层）→ 旧令牌必须失效。
    seed_market_row(dbs.market_db, make_record("ag2612", "SHFE", "futures"));

    gm::CommitRequest request = make_request(dbs, batch_id);
    request.market_version = stale_token;
    const gm::CommandResult result = gm::run_commit(request);

    EXPECT_EQ(result.exit_code, gm::kExitPreviewStale) << result.error;
    EXPECT_TRUE(result.output.is_null());
    // 提交未写任何行：market 只有手工插入的那 1 行；批次 ready、暂存仍在。
    EXPECT_EQ(query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments"), 1);
    EXPECT_EQ(
        query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments WHERE instrument_id='rb2701'"),
        0);
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusReady);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 2);
}

// ============================================================================
// 4. 成功提交：单事务应用 + 平台库收尾（committed / summary / committed_at / 暂存清零）
// ============================================================================

TEST(CommitCommandTest, CommitAppliesAndFinalizes) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_commit_apply");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::vector<ms::InstrumentRecord> rows{
        make_record("rb2701", "SHFE", "futures"),
        make_record("rb2702", "SHFE", "futures"),
    };
    const std::int64_t batch_id = create_ready_batch(store, rows);

    gm::CommitRequest request = make_request(dbs, batch_id);
    request.market_version = market_version_of(dbs.market_db);
    const gm::CommandResult result = gm::run_commit(request);

    ASSERT_EQ(result.exit_code, gm::kExitOk) << result.error;
    EXPECT_EQ(result.output.at("status").get<std::string>(), ms::kImportBatchStatusCommitted);
    EXPECT_EQ(result.output.at("summary").at("insert").get<std::int64_t>(), 2);
    EXPECT_EQ(result.output.at("staged_rows").get<std::int64_t>(), 2);
    EXPECT_EQ(result.output.at("released_rows").get<std::int64_t>(), 2);
    EXPECT_FALSE(result.output.at("committed_at").is_null());

    // 行情库：2 行新增，gateway = dzdp_gm、step_size = 平台常量 1.0、product_id 为重建值。
    EXPECT_EQ(query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments"), 2);
    EXPECT_EQ(
        query_text(dbs.market_db, "SELECT gateway FROM instruments WHERE instrument_id='rb2701'"),
        "dzdp_gm");
    EXPECT_DOUBLE_EQ(query_double(dbs.market_db,
                                  "SELECT step_size FROM instruments WHERE instrument_id='rb2701'"),
                     1.0);
    EXPECT_EQ(query_text(dbs.market_db,
                         "SELECT product_id FROM instruments WHERE instrument_id='rb2701'"),
              "rb");
    EXPECT_EQ(
        query_text(dbs.market_db, "SELECT gateway FROM instruments WHERE instrument_id='rb2702'"),
        "dzdp_gm");

    // 平台库收尾：committed + summary_json 可解析 + committed_at 非空 + 暂存清零。
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusCommitted);
    const std::string summary_json =
        query_text(dbs.platform_db, "SELECT summary_json FROM data_import_batches WHERE batch_id=" +
                                        std::to_string(batch_id));
    ASSERT_FALSE(summary_json.empty());
    const nlohmann::json summary = nlohmann::json::parse(summary_json);
    EXPECT_EQ(summary.at("insert").get<std::int64_t>(), 2);
    EXPECT_EQ(query_int(dbs.platform_db,
                        "SELECT COUNT(*) FROM data_import_batches WHERE batch_id=" +
                            std::to_string(batch_id) +
                            " AND committed_at IS NOT NULL AND length(committed_at) = 20"),
              1);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 0);
}

// ============================================================================
// 5. 已提交批次重复 commit：幂等回放、不要求令牌、库内容不变
// ============================================================================

TEST(CommitCommandTest, RepeatCommitIsIdempotentWithoutToken) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_commit_idempotent");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::vector<ms::InstrumentRecord> rows{make_record("rb2701", "SHFE", "futures")};
    const std::int64_t batch_id = create_ready_batch(store, rows);

    gm::CommitRequest first = make_request(dbs, batch_id);
    first.market_version = market_version_of(dbs.market_db);
    ASSERT_EQ(gm::run_commit(first).exit_code, gm::kExitOk);
    const std::string before =
        join_rows(dbs.market_db,
                  "SELECT instrument_id || '|' || updated_at || '|' || gateway FROM instruments "
                  "ORDER BY instrument_id");

    // 不要求版本令牌（契约 rest §2.12.4：committed 重复提交是幂等回放，不是第二次应用）。
    const gm::CommandResult result = gm::run_commit(make_request(dbs, batch_id));

    ASSERT_EQ(result.exit_code, gm::kExitOk) << result.error;
    EXPECT_TRUE(result.output.at("idempotent").get<bool>());
    EXPECT_EQ(result.output.at("status").get<std::string>(), ms::kImportBatchStatusCommitted);
    const std::string after =
        join_rows(dbs.market_db,
                  "SELECT instrument_id || '|' || updated_at || '|' || gateway FROM instruments "
                  "ORDER BY instrument_id");
    EXPECT_EQ(before, after);
    EXPECT_EQ(query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments"), 1);
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusCommitted);
}

// ============================================================================
// 6. 行情库写锁被占用：等锁超时 → store_unavailable（exit 16），批次回 ready 可重试
// ============================================================================

TEST(CommitCommandTest, BusyWriteLockRollsBackToReady) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_commit_busy");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::vector<ms::InstrumentRecord> rows{make_record("rb2701", "SHFE", "futures")};
    const std::int64_t batch_id = create_ready_batch(store, rows);

    // 另开连接占住行情库写锁（BEGIN IMMEDIATE = 拿 RESERVED 写锁）。
    sqlite3* lock_connection = nullptr;
    ASSERT_EQ(sqlite3_open_v2(dbs.market_db.string().c_str(), &lock_connection,
                              SQLITE_OPEN_READWRITE, nullptr),
              SQLITE_OK);
    char* lock_error = nullptr;
    ASSERT_EQ(sqlite3_exec(lock_connection, "BEGIN IMMEDIATE", nullptr, nullptr, &lock_error),
              SQLITE_OK)
        << (lock_error != nullptr ? lock_error : "");
    sqlite3_free(lock_error);

    gm::CommitRequest request = make_request(dbs, batch_id);
    request.market_version = market_version_of(dbs.market_db);
    request.busy_timeout_ms = 100;  // 等锁档位压到 100 ms，用例不拖墙钟
    const gm::CommandResult result = gm::run_commit(request);

    // 契约 rest §2.12.4：写库等锁超时归 503 store_unavailable（reason=busy），不是
    // commit_rolled_back；批次回 ready、不记 commit 侧失败分类。
    EXPECT_EQ(result.exit_code, gm::kExitStoreUnavailable) << result.error;

    // 确定失败：行情库无本批写入、批次回 ready、暂存行完整保留（可以重新预览 / 提交）。
    EXPECT_EQ(query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments"), 0);
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusReady);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 1);
    EXPECT_EQ(
        query_text(dbs.platform_db,
                   "SELECT COALESCE(failure_json, '') FROM data_import_batches WHERE batch_id=" +
                       std::to_string(batch_id)),
        "");

    // 解锁后用当前库版本令牌重试：应成功。
    ASSERT_EQ(sqlite3_exec(lock_connection, "ROLLBACK", nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(lock_connection), SQLITE_OK);

    gm::CommitRequest retry = make_request(dbs, batch_id);
    retry.market_version = market_version_of(dbs.market_db);
    const gm::CommandResult retried = gm::run_commit(retry);
    ASSERT_EQ(retried.exit_code, gm::kExitOk) << retried.error;
    EXPECT_EQ(retried.output.at("status").get<std::string>(), ms::kImportBatchStatusCommitted);
    EXPECT_EQ(query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments"), 1);
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusCommitted);
}

// ============================================================================
// 6b. 失败边界确定性用例（注入）：apply 抛错 → 回滚；finalize 失败 → 未确认 → gc 收敛
// ============================================================================

TEST(CommitCommandTest, ApplyFailureRollsBackMarketAndKeepsStaging) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_commit_apply_fail");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::vector<ms::InstrumentRecord> rows{make_record("rb2701", "SHFE", "futures")};
    const std::int64_t batch_id = create_ready_batch(store, rows);

    // 注入：写 instruments 直接 ABORT ⇒ apply 的写语句抛异常（非等锁），单事务回滚。
    exec_sql(dbs.market_db,
             "CREATE TRIGGER dz_test_fail_apply BEFORE INSERT ON instruments "
             "BEGIN SELECT RAISE(ABORT, 'injected apply failure'); END;");
    gm::CommitRequest request = make_request(dbs, batch_id);
    request.market_version = market_version_of(dbs.market_db);
    const gm::CommandResult result = gm::run_commit(request);
    EXPECT_EQ(result.exit_code, gm::kExitCommitRolledBack) << result.error;

    // 明确回滚：合约表一行未改、批次回 ready（failure=commit_rolled_back）、暂存保留。
    EXPECT_EQ(query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments"), 0);
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusReady);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 1);
    const std::string failure_json =
        query_text(dbs.platform_db, "SELECT failure_json FROM data_import_batches WHERE batch_id=" +
                                        std::to_string(batch_id));
    ASSERT_FALSE(failure_json.empty());
    EXPECT_EQ(nlohmann::json::parse(failure_json).at("code").get<std::string>(),
              "commit_rolled_back");

    // 去掉注入后重试成功（暂存可重试、不丢数据）。
    exec_sql(dbs.market_db, "DROP TRIGGER dz_test_fail_apply;");
    gm::CommitRequest retry = make_request(dbs, batch_id);
    retry.market_version = market_version_of(dbs.market_db);
    const gm::CommandResult retried = gm::run_commit(retry);
    ASSERT_EQ(retried.exit_code, gm::kExitOk) << retried.error;
    EXPECT_EQ(query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments"), 1);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 0);
}

TEST(CommitCommandTest, FinalizeFailureIsUnconfirmedThenGcConverges) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_commit_finalize_fail");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::vector<ms::InstrumentRecord> rows{make_record("rb2701", "SHFE", "futures")};
    const std::int64_t batch_id = create_ready_batch(store, rows);

    // 注入：平台库 finalize 的 committed 更新 ABORT ⇒ apply 已提交但收尾失败（结果未确认）。
    exec_sql(dbs.platform_db,
             "CREATE TRIGGER dz_test_fail_finalize BEFORE UPDATE ON data_import_batches "
             "WHEN NEW.status = 'committed' "
             "BEGIN SELECT RAISE(ABORT, 'injected finalize failure'); END;");
    gm::CommitRequest request = make_request(dbs, batch_id);
    request.market_version = market_version_of(dbs.market_db);
    const gm::CommandResult result = gm::run_commit(request);
    EXPECT_EQ(result.exit_code, gm::kExitCommitUnconfirmed) << result.error;

    // apply 已生效（合约表有行）；批次留 committing、暂存残留、failure=commit_unconfirmed。
    EXPECT_EQ(query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments"), 1);
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusCommitting);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 1);
    const std::string failure_json =
        query_text(dbs.platform_db, "SELECT failure_json FROM data_import_batches WHERE batch_id=" +
                                        std::to_string(batch_id));
    ASSERT_FALSE(failure_json.empty());
    EXPECT_EQ(nlohmann::json::parse(failure_json).at("code").get<std::string>(),
              "commit_unconfirmed");

    // 去掉注入后 gc 重算 plan：无 insert/fill ⇒ 判已提交，补 summary + 清暂存。
    exec_sql(dbs.platform_db, "DROP TRIGGER dz_test_fail_finalize;");
    gm::GcRequest gc_request;
    gc_request.platform_db_path = dbs.platform_db;
    gc_request.market_db_path = dbs.market_db;
    gc_request.committing_stale_seconds = 0;
    gc_request.import_date_days = kImportDateDays;
    const gm::CommandResult gc_result = gm::run_gc(gc_request);
    ASSERT_EQ(gc_result.exit_code, gm::kExitOk) << gc_result.error;
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusCommitted);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 0);
    EXPECT_EQ(query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments"), 1);
    EXPECT_FALSE(
        query_text(dbs.platform_db,
                   "SELECT COALESCE(summary_json, '') FROM data_import_batches WHERE batch_id=" +
                       std::to_string(batch_id))
            .empty());
}

// ============================================================================
// 7. 非法批次状态：discarded → 13、fetching → 14、不存在 → 12、provider != gm → 13
// ============================================================================

TEST(CommitCommandTest, InvalidBatchStates) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_commit_states");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::vector<ms::InstrumentRecord> rows{make_record("rb2701", "SHFE", "futures")};

    // discarded：terminal 状态不能再提交。
    const std::int64_t discarded_id = create_ready_batch(store, rows);
    ASSERT_EQ(store.discard_batch(discarded_id), 1);
    const gm::CommandResult discarded = gm::run_commit(make_request(dbs, discarded_id));
    EXPECT_EQ(discarded.exit_code, gm::kExitInvalidBatchState) << discarded.error;

    // fetching：正在处理中（交给 gc 收敛，CLI 不盲改）。
    const std::int64_t fetching_id = store.create_batch(
        gm::kProviderIdGm, ms::instrument_import_mode_token(ms::InstrumentImportMode::FillGaps),
        nlohmann::json::object());
    store.replace_staging_rows(fetching_id, rows);
    const gm::CommandResult fetching = gm::run_commit(make_request(dbs, fetching_id));
    EXPECT_EQ(fetching.exit_code, gm::kExitBatchBusy) << fetching.error;

    // 不存在批次。
    const gm::CommandResult missing = gm::run_commit(make_request(dbs, 424242));
    EXPECT_EQ(missing.exit_code, gm::kExitBatchNotFound) << missing.error;

    // provider 不是 gm：即使状态 ready 也不归本工具管。
    const std::int64_t other_provider_id = create_ready_batch(store, rows, "tqsdk");
    const gm::CommandResult other_provider = gm::run_commit(make_request(dbs, other_provider_id));
    EXPECT_EQ(other_provider.exit_code, gm::kExitInvalidBatchState) << other_provider.error;

    // 上述失败都不应写行情库。
    EXPECT_EQ(query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments"), 0);
}

// ============================================================================
// 8. 郑商所三位月份规范化端到端（期货 + 期权级联）
// ============================================================================

TEST(CommitCommandTest, CzceNormalizationAppliedOnCommit) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_commit_czce");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);

    // 期货 MA601：2016-01-14 到期 → 已到期且到期年 ≤ 2025 → MA1601。
    ms::InstrumentRecord ma601 = make_record("MA601", "CZCE", "futures");
    ma601.instrument_name = "甲醇601";
    ma601.contract_size = 10.0;
    ma601.price_tick = 1.0;
    ma601.list_date = dztrader::Date{2014, 1, 16}.days_since_epoch();
    ma601.last_trade_date = dztrader::Date{2016, 1, 14}.days_since_epoch();

    // 同批标的 SR707：2017-07-14 到期 → SR1707（期权级联要按标的的到期年改写）。
    ms::InstrumentRecord sr707 = make_record("SR707", "CZCE", "futures");
    sr707.instrument_name = "白糖707";
    sr707.contract_size = 10.0;
    sr707.price_tick = 1.0;
    sr707.list_date = dztrader::Date{2014, 1, 16}.days_since_epoch();
    sr707.last_trade_date = dztrader::Date{2017, 7, 14}.days_since_epoch();

    // 期权 SR707C6100（看跌，标的 SR707）：标的被改写 → 自身 ID 与 underlying 一起改。
    ms::InstrumentRecord option = make_record("SR707C6100", "CZCE", "option");
    option.instrument_name = "白糖看跌期权";
    option.contract_size = 10.0;
    option.price_tick = 1.0;
    option.option_type = static_cast<std::int32_t>(dztrader::OptionType::Put);
    option.option_strike = 6100.0;
    option.underlying_id = "SR707";
    option.list_date = dztrader::Date{2026, 12, 1}.days_since_epoch();
    option.last_trade_date = dztrader::Date{2027, 6, 11}.days_since_epoch();

    const std::vector<ms::InstrumentRecord> rows{sr707, ma601, option};
    const std::int64_t batch_id = create_ready_batch(store, rows);

    gm::CommitRequest request = make_request(dbs, batch_id);
    request.market_version = market_version_of(dbs.market_db);
    const gm::CommandResult result = gm::run_commit(request);
    ASSERT_EQ(result.exit_code, gm::kExitOk) << result.error;
    EXPECT_EQ(result.output.at("summary").at("insert").get<std::int64_t>(), 3);

    // 独立 SQL：改写后的 ID 存在，原三位 ID 不存在。
    EXPECT_EQ(
        query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments WHERE instrument_id='MA1601'"),
        1);
    EXPECT_EQ(
        query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments WHERE instrument_id='SR1707'"),
        1);
    EXPECT_EQ(query_int(dbs.market_db,
                        "SELECT COUNT(*) FROM instruments WHERE instrument_id='SR1707C6100'"),
              1);
    EXPECT_EQ(
        query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments WHERE instrument_id='MA601'"),
        0);
    EXPECT_EQ(query_int(dbs.market_db,
                        "SELECT COUNT(*) FROM instruments WHERE instrument_id='SR707C6100'"),
              0);
    // 期权级联：underlying_id 也一起改成规范化后的标的 ID。
    EXPECT_EQ(query_text(dbs.market_db,
                         "SELECT underlying_id FROM instruments WHERE instrument_id='SR1707C6100'"),
              "SR1707");
}

// ============================================================================
// 9. 覆盖 / 补缺两模式都写 `product_id` 重建值
// ============================================================================

TEST(CommitCommandTest, OverwriteModeWritesDerivedProductId) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_commit_product_id");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);

    // 既有合约行（真实库中已存在）：product_id 为 NULL，provider 推得的 rb 应被写入。
    ms::InstrumentRecord existing_rb = make_record("rb2601", "SHFE", "futures");
    existing_rb.product_id.clear();
    seed_market_row(dbs.market_db, existing_rb);
    EXPECT_EQ(query_int(dbs.market_db,
                        "SELECT COUNT(*) FROM instruments WHERE instrument_id='rb2601' AND "
                        "product_id IS NULL"),
              1);

    ms::InstrumentRecord staged_rb = make_record("rb2601", "SHFE", "futures");
    staged_rb.product_id.clear();
    const std::vector<ms::InstrumentRecord> overwrite_rows{staged_rb};
    const std::int64_t overwrite_batch = create_ready_batch(
        store, overwrite_rows, gm::kProviderIdGm, ms::InstrumentImportMode::Overwrite);

    gm::CommitRequest overwrite_request = make_request(dbs, overwrite_batch);
    overwrite_request.market_version = market_version_of(dbs.market_db);
    const gm::CommandResult overwrite_result = gm::run_commit(overwrite_request);
    ASSERT_EQ(overwrite_result.exit_code, gm::kExitOk) << overwrite_result.error;
    EXPECT_EQ(query_text(dbs.market_db,
                         "SELECT product_id FROM instruments WHERE instrument_id='rb2601'"),
              "rb");

    // 补缺模式：既有行 product_id 为 NULL 时同样填入重建值（两模式同一份推导规则）。
    ms::InstrumentRecord existing_cu = make_record("cu2601", "SHFE", "futures");
    existing_cu.product_id.clear();
    seed_market_row(dbs.market_db, existing_cu);
    ms::InstrumentRecord staged_cu = make_record("cu2601", "SHFE", "futures");
    staged_cu.product_id.clear();
    const std::vector<ms::InstrumentRecord> fill_rows{staged_cu};
    const std::int64_t fill_batch =
        create_ready_batch(store, fill_rows, gm::kProviderIdGm, ms::InstrumentImportMode::FillGaps);

    gm::CommitRequest fill_request = make_request(dbs, fill_batch);
    fill_request.market_version = market_version_of(dbs.market_db);
    const gm::CommandResult fill_result = gm::run_commit(fill_request);
    ASSERT_EQ(fill_result.exit_code, gm::kExitOk) << fill_result.error;
    EXPECT_EQ(query_text(dbs.market_db,
                         "SELECT product_id FROM instruments WHERE instrument_id='cu2601'"),
              "cu");
}

// ============================================================================
// 10. 空批次提交：0 行也是合法提交（四计数全 0、状态 committed）
// ============================================================================

TEST(CommitCommandTest, EmptyBatchCommitSucceeds) {
    const TestDbs dbs = make_test_dbs("dz_dp_gm_commit_empty");
    gm::StagingStore store = gm::StagingStore::open(dbs.platform_db);
    const std::int64_t batch_id = create_ready_batch(store, {});

    gm::CommitRequest request = make_request(dbs, batch_id);
    request.market_version = market_version_of(dbs.market_db);
    const gm::CommandResult result = gm::run_commit(request);

    ASSERT_EQ(result.exit_code, gm::kExitOk) << result.error;
    EXPECT_EQ(result.output.at("status").get<std::string>(), ms::kImportBatchStatusCommitted);
    const nlohmann::json& summary = result.output.at("summary");
    EXPECT_EQ(summary.at("insert").get<std::int64_t>(), 0);
    EXPECT_EQ(summary.at("fill").get<std::int64_t>(), 0);
    EXPECT_EQ(summary.at("unchanged").get<std::int64_t>(), 0);
    EXPECT_EQ(summary.at("reject").get<std::int64_t>(), 0);
    EXPECT_EQ(query_int(dbs.market_db, "SELECT COUNT(*) FROM instruments"), 0);
    EXPECT_EQ(platform_status(dbs.platform_db, batch_id), ms::kImportBatchStatusCommitted);
    EXPECT_EQ(staging_count(dbs.platform_db, batch_id), 0);
}
