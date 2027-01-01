/**
 * @file staging_store_test.cpp
 * @brief `platform.db` 批次头 / 暂存行读写（#819 AC：批次状态置就绪、异常安全「暂存行已落盘、
 *        批次停在取数中，可重试或丢弃」）
 *
 * 库一律用真实临时 SQLite（`dztrader::test::unique_temp_dir()`），断言用**另开连接**直接
 * SQL 查（不用被测实现的输出当 oracle）；另用 `marketstore::load_import_staging_rows()`
 * 交叉验证「#820 提交侧读得回这一批行」。
 */
#include "staging_store.h"

#include <cstdint>
#include <sqlite3.h>
#include <string>
#include <vector>

#include <dztrader/date_time/date.h>
#include <dztrader/marketstore/import_batch_state.h>
#include <dztrader/marketstore/import_summary_json.h>
#include <dztrader/marketstore/instrument_import.h>
#include <dztrader/types.h>

#include "test_temp_dir.h"

#include <gtest/gtest.h>

namespace {

using dztrader::dp::gm::ImportBatchRow;
using dztrader::dp::gm::StagingStore;
using dztrader::marketstore::ImportBatchFailure;
using dztrader::marketstore::InstrumentRecord;

namespace ms = dztrader::marketstore;

std::filesystem::path temp_platform_db() {
    const std::filesystem::path dir =
        dztrader::test::unique_temp_dir_tracked("dz_dp_gm_staging_store");
    std::filesystem::create_directories(dir / "db");
    return dir / "db" / "platform.db";
}

/// 另开只读连接（独立 oracle，不复用被测对象的连接）
std::int64_t scalar_count(const std::filesystem::path& path, const std::string& sql) {
    sqlite3* db = nullptr;
    EXPECT_EQ(sqlite3_open_v2(path.string().c_str(), &db, SQLITE_OPEN_READONLY, nullptr),
              SQLITE_OK);
    sqlite3_stmt* stmt = nullptr;
    EXPECT_EQ(sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr), SQLITE_OK);
    EXPECT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    const std::int64_t value = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return value;
}

InstrumentRecord make_record(std::string instrument_id,
                             std::string exchange,
                             std::string product_class) {
    InstrumentRecord record;
    record.instrument_id = std::move(instrument_id);
    record.exchange_id = std::move(exchange);
    record.instrument_name = "螺纹钢2701";
    record.product_class = std::move(product_class);
    record.contract_size = 10.0;
    record.step_size = 0.0;  // 取数侧不猜平台常量 → 暂存 NULL，由应用层填
    record.price_tick = 1.0;
    record.list_date = dztrader::Date(2026, 1, 16).days_since_epoch();
    record.last_trade_date = dztrader::Date(2027, 1, 15).days_since_epoch();
    return record;
}

/// gc 回收的条件写测试用截止时间：未来 = 一定命中、过去 = 一定不命中。
const std::string kAbandonCutoffFuture = "9999-12-31T23:59:59Z";
const std::string kAbandonCutoffPast = "2000-01-01T00:00:00Z";

TEST(StagingStoreTest, OpenCreatesBothTables) {
    const std::filesystem::path path = temp_platform_db();
    ASSERT_FALSE(std::filesystem::exists(path));
    {
        StagingStore store = StagingStore::open(path);
        EXPECT_NE(store.handle(), nullptr);
    }
    ASSERT_TRUE(std::filesystem::exists(path));
    EXPECT_EQ(scalar_count(path, "SELECT COUNT(*) FROM pragma_table_info('data_import_batches')"),
              12);
    EXPECT_EQ(scalar_count(path, "SELECT COUNT(*) FROM pragma_table_info('data_import_staging')"),
              16);
}

TEST(StagingStoreTest, CreateBatchPersistsFetchingStatusAndRequest) {
    const std::filesystem::path path = temp_platform_db();
    StagingStore store = StagingStore::open(path);
    const nlohmann::json request = nlohmann::json{
        {"product_classes", {"futures"}}, {"exchanges", {"CZCE"}}, {"scope", {{"kind", "latest"}}}};
    const std::int64_t batch_id = store.create_batch("gm", "fill_gaps", request);
    EXPECT_GT(batch_id, 0);

    const std::optional<ImportBatchRow> batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->provider, "gm");
    EXPECT_EQ(batch->status, dztrader::marketstore::kImportBatchStatusFetching);
    EXPECT_EQ(batch->mode, "fill_gaps");
    EXPECT_EQ(nlohmann::json::parse(batch->request_json), request);
    EXPECT_TRUE(batch->summary_json.empty());
    EXPECT_TRUE(batch->failure_json.empty());
    EXPECT_TRUE(batch->committed_at.empty());
    EXPECT_EQ(batch->created_at.size(), 20U);  // YYYY-MM-DDTHH:MM:SSZ
    EXPECT_EQ(batch->created_at.back(), 'Z');
    // 同一秒内两值相等、跨秒时 updated_at 更大：只断言形态与单调方向（不依赖时钟）
    EXPECT_EQ(batch->updated_at.size(), 20U);
    EXPECT_LE(batch->created_at, batch->updated_at);

    // 第二个批次自增
    const std::int64_t second = store.create_batch("gm", "overwrite", request);
    EXPECT_EQ(second, batch_id + 1);
}

TEST(StagingStoreTest, LoadMissingBatchReturnsNullopt) {
    StagingStore store = StagingStore::open(temp_platform_db());
    EXPECT_FALSE(store.load_batch(424242).has_value());
}

TEST(StagingStoreTest, ReplaceStagingRowsRoundTripsThroughSharedLoader) {
    const std::filesystem::path path = temp_platform_db();
    StagingStore store = StagingStore::open(path);
    const std::int64_t batch_id = store.create_batch("gm", "fill_gaps", nlohmann::json::object());

    std::vector<InstrumentRecord> rows;
    rows.push_back(make_record("rb2701", "SHFE", "futures"));
    InstrumentRecord option;
    option.instrument_id = "CF703MSP14600";
    option.exchange_id = "CZCE";
    option.instrument_name = "棉花看跌期权";
    option.product_class = "option";
    option.contract_size = 5.0;
    option.step_size = 0.0;  // 取数侧不猜平台常量 → 暂存 NULL
    option.price_tick = 1.0;
    option.list_date = dztrader::Date(2016, 1, 1).days_since_epoch();
    option.last_trade_date = dztrader::Date(2017, 3, 13).days_since_epoch();
    option.option_type = static_cast<std::int32_t>(dztrader::OptionType::Put);
    option.option_strike = 14600.0;
    option.underlying_id = "CF703";
    rows.push_back(option);

    store.replace_staging_rows(batch_id, rows);
    EXPECT_EQ(store.count_staging_rows(batch_id), 2);

    // #820 提交侧用的共享读函数必须能读回同一批行（列 → 记录映射只有那一份）
    const std::vector<InstrumentRecord> loaded =
        dztrader::marketstore::load_import_staging_rows(store.handle(), batch_id);
    ASSERT_EQ(loaded.size(), 2U);
    std::map<std::string, InstrumentRecord> by_id;
    for (const InstrumentRecord& record : loaded) {
        by_id.emplace(record.instrument_id, record);
    }
    ASSERT_EQ(by_id.count("rb2701"), 1U);
    EXPECT_EQ(by_id["rb2701"].exchange_id, "SHFE");
    EXPECT_EQ(by_id["rb2701"].product_class, "futures");
    EXPECT_DOUBLE_EQ(by_id["rb2701"].contract_size, 10.0);
    EXPECT_DOUBLE_EQ(by_id["rb2701"].price_tick, 1.0);
    EXPECT_EQ(by_id["rb2701"].list_date, dztrader::Date(2026, 1, 16).days_since_epoch());
    EXPECT_EQ(by_id["rb2701"].last_trade_date, dztrader::Date(2027, 1, 15).days_since_epoch());
    ASSERT_EQ(by_id.count("CF703MSP14600"), 1U);
    EXPECT_EQ(by_id["CF703MSP14600"].option_type,
              static_cast<std::int32_t>(dztrader::OptionType::Put));
    EXPECT_DOUBLE_EQ(by_id["CF703MSP14600"].option_strike, 14600.0);
    EXPECT_EQ(by_id["CF703MSP14600"].underlying_id, "CF703");

    // 取数侧不填的列必须是 NULL（不是空串 / 0）：product_id / step_size / updated_at / gateway
    EXPECT_EQ(
        scalar_count(path, "SELECT COUNT(*) FROM data_import_staging WHERE batch_id=" +
                               std::to_string(batch_id) +
                               " AND product_id IS NULL AND step_size IS NULL AND updated_at IS "
                               "NULL AND gateway IS NULL"),
        2);
}

TEST(StagingStoreTest, ReplaceStagingRowsReplacesPreviousAttempt) {
    StagingStore store = StagingStore::open(temp_platform_db());
    const std::int64_t batch_id = store.create_batch("gm", "fill_gaps", nlohmann::json::object());
    std::vector<InstrumentRecord> first;
    first.push_back(make_record("rb2701", "SHFE", "futures"));
    first.push_back(make_record("rb2702", "SHFE", "futures"));
    store.replace_staging_rows(batch_id, first);
    EXPECT_EQ(store.count_staging_rows(batch_id), 2);

    // 崩溃后重试同一批次：先删旧行再写新行（不叠加、不残留）
    std::vector<InstrumentRecord> second;
    second.push_back(make_record("czce_MA601", "CZCE", "futures"));
    store.replace_staging_rows(batch_id, second);
    EXPECT_EQ(store.count_staging_rows(batch_id), 1);
    const std::vector<InstrumentRecord> loaded =
        dztrader::marketstore::load_import_staging_rows(store.handle(), batch_id);
    ASSERT_EQ(loaded.size(), 1U);
    EXPECT_EQ(loaded[0].instrument_id, "czce_MA601");

    // 空集合 = 该范围无数据（合法）：清空旧行而不是保留
    store.replace_staging_rows(batch_id, {});
    EXPECT_EQ(store.count_staging_rows(batch_id), 0);
}

TEST(StagingStoreTest, MarkReadyClearsFailureAndKeepsRows) {
    const std::filesystem::path path = temp_platform_db();
    StagingStore store = StagingStore::open(path);
    const std::int64_t batch_id = store.create_batch("gm", "fill_gaps", nlohmann::json::object());
    std::vector<InstrumentRecord> rows;
    rows.push_back(make_record("rb2701", "SHFE", "futures"));
    store.replace_staging_rows(batch_id, rows);

    store.mark_ready(batch_id);
    const std::optional<ImportBatchRow> batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, dztrader::marketstore::kImportBatchStatusReady);
    EXPECT_TRUE(batch->failure_json.empty());
    EXPECT_EQ(store.count_staging_rows(batch_id), 1);
    // 同一秒内两值相等、跨秒时 updated_at 更大：只断言形态与单调方向（不依赖时钟）
    EXPECT_EQ(batch->updated_at.size(), 20U);
    EXPECT_LE(batch->created_at, batch->updated_at);
}

TEST(StagingStoreTest, MarkReadyPersistsSkippedStatsAndClearsThemWhenAbsent) {
    // #857：跳过统计与 status=ready 同一条 UPDATE 落库；重跑同一批次（无跳过）覆盖写 NULL，
    // 不残留上一次的统计。
    StagingStore store = StagingStore::open(temp_platform_db());
    const std::int64_t batch_id = store.create_batch("gm", "fill_gaps", nlohmann::json::object());
    const dztrader::marketstore::ImportSkipCounts skipped = {
        {"virtual_contract", 659},
        {"unsupported_exchange", 3},
    };
    const std::string text = dztrader::marketstore::instrument_import_skipped_text(skipped);
    ASSERT_FALSE(text.empty());
    store.mark_ready(batch_id, text);

    std::optional<ImportBatchRow> batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, dztrader::marketstore::kImportBatchStatusReady);
    EXPECT_EQ(dztrader::marketstore::instrument_import_skipped_from_text(batch->skipped_json),
              skipped);

    // 重跑：无跳过 → 列写 NULL（REST 据此省略 batch.skipped 键）。
    store.mark_ready(batch_id);
    batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_TRUE(batch->skipped_json.empty());
}

TEST(StagingStoreTest, MarkFailedRecordsFailureClassification) {
    StagingStore store = StagingStore::open(temp_platform_db());
    const std::int64_t batch_id = store.create_batch("gm", "fill_gaps", nlohmann::json::object());
    const nlohmann::json failure = {{"code", "no_data_permission"},
                                    {"message", "no permission"},
                                    {"retryable", false},
                                    {"provider_status", 2001}};
    store.mark_failed(batch_id, failure);
    const std::optional<ImportBatchRow> batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, dztrader::marketstore::kImportBatchStatusFailed);
    EXPECT_EQ(nlohmann::json::parse(batch->failure_json), failure);
}

TEST(StagingStoreTest, RetryAfterFailureCanReachReady) {
    StagingStore store = StagingStore::open(temp_platform_db());
    const std::int64_t batch_id = store.create_batch("gm", "fill_gaps", nlohmann::json::object());
    const nlohmann::json failure = {{"code", "provider_error"}, {"message", "boom"}};
    store.mark_failed(batch_id, failure);

    std::vector<InstrumentRecord> rows;
    rows.push_back(make_record("rb2701", "SHFE", "futures"));
    store.replace_staging_rows(batch_id, rows);
    store.mark_ready(batch_id);
    const std::optional<ImportBatchRow> batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, dztrader::marketstore::kImportBatchStatusReady);
    EXPECT_TRUE(batch->failure_json.empty());
    EXPECT_EQ(store.count_staging_rows(batch_id), 1);
}

TEST(StagingStoreTest, ReopenPreservesRowsAndStatus) {
    const std::filesystem::path path = temp_platform_db();
    std::int64_t batch_id = 0;
    {
        StagingStore store = StagingStore::open(path);
        batch_id = store.create_batch("gm", "fill_gaps", nlohmann::json::object());
        std::vector<InstrumentRecord> rows;
        rows.push_back(make_record("rb2701", "SHFE", "futures"));
        store.replace_staging_rows(batch_id, rows);
        store.mark_ready(batch_id);
    }
    StagingStore reopened = StagingStore::open(path);
    const std::optional<ImportBatchRow> batch = reopened.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, dztrader::marketstore::kImportBatchStatusReady);
    EXPECT_EQ(reopened.count_staging_rows(batch_id), 1);
}

TEST(StagingStoreTest, MarkReadyOnMissingBatchThrows) {
    StagingStore store = StagingStore::open(temp_platform_db());
    EXPECT_THROW(store.mark_ready(999), std::runtime_error);
}

TEST(StagingStoreTest, OpenOnNonDatabasePathThrows) {
    const std::filesystem::path dir =
        dztrader::test::unique_temp_dir_tracked("dz_dp_gm_platform_dir");
    std::filesystem::create_directories(dir);
    // 目录本身不是 SQLite 数据库文件：打开失败必须抛异常（不得静默返回空库）。
    // 显式 `(void)` 丢弃 [[nodiscard]] 返回值：MSVC C4834 在 /WX 下会把丢弃 nodiscard
    // 当错误（gtest 的 EXPECT_THROW 形参求值在 MSVC 上仍会触发）。
    EXPECT_THROW((void)StagingStore::open(dir), std::runtime_error);
}

TEST(StagingStoreTest, UtcNowIso8601Shape) {
    const std::string text = dztrader::dp::gm::utc_now_iso8601();
    EXPECT_EQ(text.size(), 20U);
    EXPECT_EQ(text[4], '-');
    EXPECT_EQ(text[7], '-');
    EXPECT_EQ(text[10], 'T');
    EXPECT_EQ(text[19], 'Z');
}

// ============================================================================
// #820：commit / discard / gc 复用的读写边界
// ============================================================================

/// 直接改库制造外部状态（正式路径由本类自己的方法产生；只有「终态 / 旧时间戳」这类
/// 测试前置条件才走这里）
void exec_sql_on(sqlite3* db, const std::string& sql) {
    char* error = nullptr;
    const int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error);
    if (rc != SQLITE_OK) {
        ADD_FAILURE() << "oracle sql failed: " << (error != nullptr ? error : sqlite3_errmsg(db));
    }
    sqlite3_free(error);
}

/// 另开只读连接读文本列（独立 oracle）
std::string scalar_text(const std::filesystem::path& path, const std::string& sql) {
    sqlite3* db = nullptr;
    EXPECT_EQ(sqlite3_open_v2(path.string().c_str(), &db, SQLITE_OPEN_READONLY, nullptr),
              SQLITE_OK);
    sqlite3_stmt* stmt = nullptr;
    EXPECT_EQ(sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr), SQLITE_OK);
    EXPECT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    const unsigned char* text = sqlite3_column_text(stmt, 0);
    const std::string value =
        text != nullptr ? std::string(reinterpret_cast<const char*>(text)) : std::string();
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return value;
}

/// 给批次预置 `row_count` 行暂存（行 id 由 index 生成，保证同批主键唯一）
void put_staging_rows(StagingStore& store, std::int64_t batch_id, std::int64_t row_count) {
    std::vector<InstrumentRecord> rows;
    for (std::int64_t index = 0; index < row_count; ++index) {
        rows.push_back(make_record("rb270" + std::to_string(index + 1), "SHFE", "futures"));
    }
    store.replace_staging_rows(batch_id, rows);
}

/// 建 ready 批次并预置 `row_count` 行暂存（commit / discard 的前置状态）
std::int64_t create_ready_batch(StagingStore& store, std::int64_t row_count) {
    const std::int64_t batch_id = store.create_batch("gm", "fill_gaps", nlohmann::json::object());
    put_staging_rows(store, batch_id, row_count);
    store.mark_ready(batch_id);
    return batch_id;
}

std::string batch_where(std::int64_t batch_id) {
    return " WHERE batch_id=" + std::to_string(batch_id);
}

TEST(StagingStoreTest, OpenExistingMissingReturnsNulloptAndDoesNotCreate) {
    const std::filesystem::path path = temp_platform_db();
    ASSERT_FALSE(std::filesystem::exists(path));
    const std::optional<StagingStore> store = StagingStore::open_existing(path);
    EXPECT_FALSE(store.has_value());
    // 绝不创建：commit / discard / gc 不能替用户凭空建一个空库
    EXPECT_FALSE(std::filesystem::exists(path));
}

TEST(StagingStoreTest, OpenExistingOnCreatedStoreWorks) {
    const std::filesystem::path path = temp_platform_db();
    std::int64_t batch_id = 0;
    {
        StagingStore created = StagingStore::open(path);
        batch_id = created.create_batch("gm", "fill_gaps", nlohmann::json::object());
    }
    std::optional<StagingStore> existing = StagingStore::open_existing(path);
    ASSERT_TRUE(existing.has_value());
    EXPECT_NE(existing->handle(), nullptr);
    const std::optional<ImportBatchRow> batch = existing->load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, ms::kImportBatchStatusFetching);
}

TEST(StagingStoreTest, OpenExistingWithoutImportTablesThrows) {
    const std::filesystem::path path = temp_platform_db();
    // 空 SQLite 库：既没有 data_import_batches 也没有 data_import_staging
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(path.string().c_str(), &db,
                              SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr),
              SQLITE_OK);
    sqlite3_close(db);
    // MSVC C4834：EXPECT_THROW 里的 [[nodiscard]] 返回值必须显式丢弃
    EXPECT_THROW((void)StagingStore::open_existing(path), std::runtime_error);
}

TEST(StagingStoreTest, TransitionStatusGuarded) {
    const std::filesystem::path path = temp_platform_db();
    StagingStore store = StagingStore::open(path);
    const std::int64_t batch_id = create_ready_batch(store, 0);
    const std::optional<ImportBatchRow> ready_batch = store.load_batch(batch_id);
    ASSERT_TRUE(ready_batch.has_value());
    const std::string updated_before = ready_batch->updated_at;

    EXPECT_TRUE(store.transition_status(batch_id, ms::kImportBatchStatusReady,
                                        ms::kImportBatchStatusCommitting));
    std::optional<ImportBatchRow> batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, ms::kImportBatchStatusCommitting);
    EXPECT_GE(batch->updated_at, updated_before);

    // 并发下已输：状态已是 committing，再按 ready 期望迁移必须 0 行
    EXPECT_FALSE(store.transition_status(batch_id, ms::kImportBatchStatusReady,
                                         ms::kImportBatchStatusCommitting));
    // expected 不符（当前 committing）→ 0 行
    EXPECT_FALSE(store.transition_status(batch_id, ms::kImportBatchStatusFetching,
                                         ms::kImportBatchStatusReady));
    // 不存在的批次 → false（不是异常）
    EXPECT_FALSE(store.transition_status(batch_id + 1000, ms::kImportBatchStatusReady,
                                         ms::kImportBatchStatusCommitting));
    batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, ms::kImportBatchStatusCommitting);
}

TEST(StagingStoreTest, MarkReadyWithFailureSetsFailureAndStatus) {
    StagingStore store = StagingStore::open(temp_platform_db());
    const std::int64_t batch_id = create_ready_batch(store, 1);
    ASSERT_TRUE(store.transition_status(batch_id, ms::kImportBatchStatusReady,
                                        ms::kImportBatchStatusCommitting));
    const nlohmann::json failure = {
        {"code", ms::import_batch_failure_token(ImportBatchFailure::CommitRolledBack)},
        {"message", "apply failed"},
        {"retryable", true}};
    EXPECT_TRUE(store.mark_ready_with_failure(batch_id, failure));
    std::optional<ImportBatchRow> batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, ms::kImportBatchStatusReady);
    EXPECT_EQ(nlohmann::json::parse(batch->failure_json), failure);

    // 已是 ready（非 committing）：条件不命中，不抛、状态与 failure 不变
    EXPECT_FALSE(store.mark_ready_with_failure(batch_id, failure));
    batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, ms::kImportBatchStatusReady);
    EXPECT_EQ(nlohmann::json::parse(batch->failure_json), failure);
}

TEST(StagingStoreTest, FinalizeCommitCleansStagingAndMarksCommitted) {
    const std::filesystem::path path = temp_platform_db();
    StagingStore store = StagingStore::open(path);
    const std::int64_t batch_id = create_ready_batch(store, 3);
    ASSERT_TRUE(store.transition_status(batch_id, ms::kImportBatchStatusReady,
                                        ms::kImportBatchStatusCommitting));
    const nlohmann::json summary = {{"insert", 3}, {"fill", 0}, {"unchanged", 0}, {"reject", 0}};
    EXPECT_EQ(store.finalize_commit(batch_id, summary), 3);

    // 另开只读连接（独立 oracle）：暂存清零、状态 / summary / committed_at / failure 落库
    const std::string where = batch_where(batch_id);
    EXPECT_EQ(scalar_count(path, "SELECT COUNT(*) FROM data_import_staging" + where), 0);
    EXPECT_EQ(scalar_count(path, "SELECT COUNT(*) FROM data_import_batches" + where +
                                     " AND status='committed'"),
              1);
    EXPECT_EQ(scalar_count(path, "SELECT COUNT(*) FROM data_import_batches" + where +
                                     " AND committed_at IS NOT NULL"),
              1);
    EXPECT_EQ(scalar_count(path, "SELECT COUNT(*) FROM data_import_batches" + where +
                                     " AND failure_json IS NULL"),
              1);
    EXPECT_EQ(nlohmann::json::parse(
                  scalar_text(path, "SELECT summary_json FROM data_import_batches" + where)),
              summary);
}

TEST(StagingStoreTest, FinalizeCommitRejectsWrongState) {
    const std::filesystem::path path = temp_platform_db();
    StagingStore store = StagingStore::open(path);
    const std::int64_t batch_id = create_ready_batch(store, 3);
    const nlohmann::json summary = {{"insert", 3}};
    // ready 状态直接 finalize：必须抛（消息含 batch_id 与当前状态）
    EXPECT_THROW((void)store.finalize_commit(batch_id, summary), std::runtime_error);
    // 回滚证据：暂存行未被删、状态未变
    const std::string where = batch_where(batch_id);
    EXPECT_EQ(scalar_count(path, "SELECT COUNT(*) FROM data_import_staging" + where), 3);
    EXPECT_EQ(scalar_count(
                  path, "SELECT COUNT(*) FROM data_import_batches" + where + " AND status='ready'"),
              1);
}

TEST(StagingStoreTest, DiscardBatchDeletesStagingOnly) {
    const std::filesystem::path path = temp_platform_db();
    StagingStore store = StagingStore::open(path);
    const std::int64_t batch_id = create_ready_batch(store, 3);
    EXPECT_EQ(store.discard_batch(batch_id), 3);
    std::optional<ImportBatchRow> batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, ms::kImportBatchStatusDiscarded);
    EXPECT_EQ(
        scalar_count(path, "SELECT COUNT(*) FROM data_import_staging" + batch_where(batch_id)), 0);

    // 重复取消幂等：0 行、状态仍 discarded、不抛
    EXPECT_EQ(store.discard_batch(batch_id), 0);
    batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, ms::kImportBatchStatusDiscarded);
}

TEST(StagingStoreTest, DiscardBatchAllowsFailedAndAbandoned) {
    StagingStore store = StagingStore::open(temp_platform_db());

    const std::int64_t failed_id = store.create_batch("gm", "fill_gaps", nlohmann::json::object());
    put_staging_rows(store, failed_id, 2);
    store.mark_failed(failed_id, {{"code", "provider_error"}});
    EXPECT_EQ(store.discard_batch(failed_id), 2);
    std::optional<ImportBatchRow> failed_batch = store.load_batch(failed_id);
    ASSERT_TRUE(failed_batch.has_value());
    EXPECT_EQ(failed_batch->status, ms::kImportBatchStatusDiscarded);

    // abandoned 是终态：重复取消只清残留（可能 0 行），状态保持 abandoned
    const std::int64_t abandoned_id = create_ready_batch(store, 2);
    EXPECT_EQ(store.abandon_batch(abandoned_id, ms::kImportBatchStatusReady, kAbandonCutoffFuture),
              2);
    EXPECT_EQ(store.discard_batch(abandoned_id), 0);
    const std::optional<ImportBatchRow> abandoned_batch = store.load_batch(abandoned_id);
    ASSERT_TRUE(abandoned_batch.has_value());
    EXPECT_EQ(abandoned_batch->status, ms::kImportBatchStatusAbandoned);
}

TEST(StagingStoreTest, DiscardBatchRejectsCommitted) {
    const std::filesystem::path path = temp_platform_db();
    StagingStore store = StagingStore::open(path);
    const std::int64_t batch_id = create_ready_batch(store, 3);
    // 直接置 committed 并保留暂存行：验证 reject 时暂存行确实未被删（不是先删后判）
    exec_sql_on(store.handle(),
                "UPDATE data_import_batches SET status='committed' WHERE batch_id=" +
                    std::to_string(batch_id));
    EXPECT_THROW((void)store.discard_batch(batch_id), std::runtime_error);
    const std::string where = batch_where(batch_id);
    EXPECT_EQ(scalar_count(path, "SELECT COUNT(*) FROM data_import_batches" + where +
                                     " AND status='committed'"),
              1);
    EXPECT_EQ(scalar_count(path, "SELECT COUNT(*) FROM data_import_staging" + where), 3);
}

TEST(StagingStoreTest, AbandonBatchDeletesStagingAndMarksAbandoned) {
    const std::filesystem::path path = temp_platform_db();
    StagingStore store = StagingStore::open(path);
    const std::int64_t batch_id = store.create_batch("gm", "fill_gaps", nlohmann::json::object());
    put_staging_rows(store, batch_id, 3);
    EXPECT_EQ(store.abandon_batch(batch_id, ms::kImportBatchStatusFetching, kAbandonCutoffFuture),
              3);
    std::optional<ImportBatchRow> batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, ms::kImportBatchStatusAbandoned);
    EXPECT_EQ(
        scalar_count(path, "SELECT COUNT(*) FROM data_import_staging" + batch_where(batch_id)), 0);

    // 终态拒绝（已回滚）：再次 abandon 抛，状态仍是 abandoned
    EXPECT_THROW(
        (void)store.abandon_batch(batch_id, ms::kImportBatchStatusFetching, kAbandonCutoffFuture),
        std::runtime_error);
    batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, ms::kImportBatchStatusAbandoned);
    // 不存在也抛
    EXPECT_THROW((void)store.abandon_batch(batch_id + 1000, ms::kImportBatchStatusFetching,
                                           kAbandonCutoffFuture),
                 std::runtime_error);
}

TEST(StagingStoreTest, AbandonBatchGuardKeepsStagingWhenStateOrCutoffChanged) {
    // 契约 rest §2.12.4「不得静默删暂存」：候选查询与回收之间状态/时间变了 → 0 行命中即回滚，
    // 暂存行必须原样保留（由 gc 记 errors，下次再试）。
    const std::filesystem::path path = temp_platform_db();
    StagingStore store = StagingStore::open(path);

    // 状态与候选不符（gc 看到 fetching，实际已推进到 ready）
    const std::int64_t batch_id = store.create_batch("gm", "fill_gaps", nlohmann::json::object());
    put_staging_rows(store, batch_id, 3);
    store.mark_ready(batch_id);
    EXPECT_THROW(
        (void)store.abandon_batch(batch_id, ms::kImportBatchStatusFetching, kAbandonCutoffFuture),
        std::runtime_error);
    EXPECT_EQ(
        scalar_count(path, "SELECT COUNT(*) FROM data_import_staging" + batch_where(batch_id)), 3);
    std::optional<ImportBatchRow> batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, ms::kImportBatchStatusReady);

    // 时间与候选不符（已不是"过期"批次）
    EXPECT_THROW(
        (void)store.abandon_batch(batch_id, ms::kImportBatchStatusReady, kAbandonCutoffPast),
        std::runtime_error);
    EXPECT_EQ(
        scalar_count(path, "SELECT COUNT(*) FROM data_import_staging" + batch_where(batch_id)), 3);
    batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, ms::kImportBatchStatusReady);

    // 正确的"期望状态 + 截止时间"才允许回收
    EXPECT_EQ(store.abandon_batch(batch_id, ms::kImportBatchStatusReady, kAbandonCutoffFuture), 3);
}

TEST(StagingStoreTest, ListBatchesUpdatedBeforeFilters) {
    StagingStore store = StagingStore::open(temp_platform_db());
    const std::int64_t old_id = store.create_batch("gm", "fill_gaps", nlohmann::json::object());
    const std::int64_t fresh_id = store.create_batch("gm", "fill_gaps", nlohmann::json::object());
    // 一条手工改成 2000 年（gc 判据：updated_at 字典序早于 cutoff），另一条保持当前时间
    exec_sql_on(store.handle(),
                "UPDATE data_import_batches SET status='ready', "
                "updated_at='2000-01-01T00:00:00Z' WHERE batch_id=" +
                    std::to_string(old_id));
    exec_sql_on(store.handle(), "UPDATE data_import_batches SET status='ready' WHERE batch_id=" +
                                    std::to_string(fresh_id));
    const std::optional<ImportBatchRow> fresh = store.load_batch(fresh_id);
    ASSERT_TRUE(fresh.has_value());

    // 2030 cutoff：两条都命中（2000 与当前都早于 2030），按 batch_id 升序
    const std::vector<ImportBatchRow> hit =
        store.list_batches_updated_before(ms::kImportBatchStatusReady, "2030-01-01T00:00:00Z");
    ASSERT_EQ(hit.size(), 2U);
    EXPECT_EQ(hit[0].batch_id, old_id);
    EXPECT_EQ(hit[1].batch_id, fresh_id);

    // 1990 cutoff：都不命中（不是返回全表）
    EXPECT_TRUE(
        store.list_batches_updated_before(ms::kImportBatchStatusReady, "1990-01-01T00:00:00Z")
            .empty());

    // 状态过滤：fetching 没有匹配批次
    EXPECT_TRUE(
        store.list_batches_updated_before(ms::kImportBatchStatusFetching, "2030-01-01T00:00:00Z")
            .empty());

    // 严格早于：cutoff 恰为 fresh 的 updated_at 时 fresh 不命中、old 命中
    const std::vector<ImportBatchRow> strict =
        store.list_batches_updated_before(ms::kImportBatchStatusReady, fresh->updated_at);
    ASSERT_EQ(strict.size(), 1U);
    EXPECT_EQ(strict[0].batch_id, old_id);
}

TEST(StagingStoreTest, MarkReadyClearingFailureConvergesCommittingBatch) {
    StagingStore store = StagingStore::open(temp_platform_db());
    const std::int64_t batch_id = create_ready_batch(store, 1);
    ASSERT_TRUE(store.transition_status(batch_id, ms::kImportBatchStatusReady,
                                        ms::kImportBatchStatusCommitting));
    const nlohmann::json failure = {
        {"code", ms::import_batch_failure_token(ImportBatchFailure::CommitUnconfirmed)}};
    store.write_failure(batch_id, failure);
    std::optional<ImportBatchRow> batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, ms::kImportBatchStatusCommitting);
    EXPECT_EQ(nlohmann::json::parse(batch->failure_json), failure);

    EXPECT_TRUE(store.mark_ready_clearing_failure(batch_id));
    batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, ms::kImportBatchStatusReady);
    EXPECT_TRUE(batch->failure_json.empty());  // failure_json 被清成 NULL

    // 非 committing（已是 ready）→ 0 行、不抛、状态不变
    EXPECT_FALSE(store.mark_ready_clearing_failure(batch_id));
    batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->status, ms::kImportBatchStatusReady);
    // 不存在的批次 → false（不抛）
    EXPECT_FALSE(store.mark_ready_clearing_failure(batch_id + 1000));
    // write_failure 对不存在的批次抛
    EXPECT_THROW(store.write_failure(batch_id + 1000, failure), std::runtime_error);
}

// ============================================================================
// #838：批次属主列（CLI 不做属主过滤；落 NULL，列映射必须透传）
// ============================================================================

TEST(StagingStoreTest, CreateBatchWritesNullOwnerForCliBatches) {
    // 命令行没有登录用户：`created_by` 必须落 NULL（契约 rest §2.12「系统 / CLI 批次」），
    // 这类批次对所有 REST 用户不可见、不可操作。
    const std::filesystem::path path = temp_platform_db();
    StagingStore store = StagingStore::open(path);
    const std::int64_t batch_id = store.create_batch("gm", "fill_gaps", nlohmann::json::object());
    const std::optional<ImportBatchRow> batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_TRUE(batch->created_by.empty());
    EXPECT_EQ(scalar_count(path, "SELECT COUNT(*) FROM data_import_batches" +
                                     batch_where(batch_id) + " AND created_by IS NULL"),
              1);
}

TEST(StagingStoreTest, OwnerColumnMapsThroughBatchLoadAndGcList) {
    // 手工写属主（REST 侧由 dzweb 落库）：单条读与 gc 的候选列表都必须读回同一列，
    // 证明映射真的透传 index 11，而不是恒空。
    const std::filesystem::path path = temp_platform_db();
    StagingStore store = StagingStore::open(path);
    const std::int64_t batch_id = store.create_batch("gm", "fill_gaps", nlohmann::json::object());
    exec_sql_on(store.handle(),
                "UPDATE data_import_batches SET created_by='admin-a'" + batch_where(batch_id));

    const std::optional<ImportBatchRow> batch = store.load_batch(batch_id);
    ASSERT_TRUE(batch.has_value());
    EXPECT_EQ(batch->created_by, "admin-a");

    const std::vector<ImportBatchRow> listed =
        store.list_batches_updated_before(ms::kImportBatchStatusFetching, "9999-12-31T23:59:59Z");
    ASSERT_EQ(listed.size(), 1U);
    EXPECT_EQ(listed[0].batch_id, batch_id);
    EXPECT_EQ(listed[0].created_by, "admin-a");
}

}  // namespace
