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
#include <dztrader/marketstore/instrument_import.h>

#include "test_temp_dir.h"

#include <gtest/gtest.h>

namespace {

using dztrader::dp::gm::ImportBatchRow;
using dztrader::dp::gm::StagingStore;
using dztrader::marketstore::ImportBatchFailure;
using dztrader::marketstore::InstrumentRecord;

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

TEST(StagingStoreTest, OpenCreatesBothTables) {
    const std::filesystem::path path = temp_platform_db();
    ASSERT_FALSE(std::filesystem::exists(path));
    {
        StagingStore store = StagingStore::open(path);
        EXPECT_NE(store.handle(), nullptr);
    }
    ASSERT_TRUE(std::filesystem::exists(path));
    EXPECT_EQ(scalar_count(path, "SELECT COUNT(*) FROM pragma_table_info('data_import_batches')"),
              10);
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
    option.option_type = DZ_OPTION_PUT;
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
    EXPECT_EQ(by_id["CF703MSP14600"].option_type, DZ_OPTION_PUT);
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

}  // namespace
