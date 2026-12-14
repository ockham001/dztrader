/**
 * @file data_import_store_test.cpp
 * @brief dzweb 侧 `platform.db` 导入批次头 / 暂存行读写（契约 rest §2.12.2 / §2.12.3；#821）
 *
 * 被测对象是 `DataImportStore` 的真实实现。库一律走**真启动建库路径**
 * （`init_database()` → `run_schema()`，与 `dzweb` 首次启动同一条），**不手抄 DDL**——手抄
 * 建表语句会让「暂存表漂移」在测试里静默通过（与 `data_browser_*` 用例同一纪律）。
 *
 * 期望值一律来自**独立开一条 raw sqlite3 连接**（oracle）或契约固定形状，不拿被测实现的
 * 输出当期望值：`batch_id` 递增、`updated_at` 推进、失败分类落库、条件更新不覆盖已有分类，
 * 这些断言都另开连接读库核对（同一进程内两条连接，不跨进程、不依赖时序）。
 *
 * 覆盖面（用例名即分类）：
 * - 建批次 → 读回：字段逐列等值，`request_json` / `failure_json` 按 JSON 结构比对；
 * - `batch_id` 自增、时间列形态（UTC ISO8601 秒级）；
 * - 库缺失 / 路径为空 = `not_found`（**不建库**）；`import_store_reason` 词表映射；
 * - 行不存在 = `Ok` + `nullopt` / 空 rows（「该范围无数据」不是降级）；
 * - 列表倒序 + limit；`mark_failed` 的条件语义（只命中 `fetching`，不覆盖已有终态 / 分类）；
 * - `schema_mismatch` 两条来源：暂存表缺失、批次头表缺失（`no such table` 归类）；
 * - 另一连接持写锁 = `busy`，释放后可正常写入（证明忙是锁不是形态）；
 * - 审计字段 `error`：成功为空、失败非空。
 *
 * 跨平台：只用标准库 + sqlite3 C API，无 POSIX-only 调用、无 sleep、无时序断言。
 */
#include "data_import_store.h"
#include "db_init.h"
#include "test_temp_dir.h"

#include <dztrader/marketstore/import_batch_state.h>
#include <dztrader/marketstore/import_staging_schema.h>
#include <dztrader/marketstore/import_summary_json.h>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// 契约 rest §2.12.2 / ADR 0073 决策 2：`platform.db` 写档 15 s 等锁（与 CLI 写档同值）。
// 默认值被改成别的数会让「503 busy 的等待窗口」静默漂移，这里编译期钉住。
static_assert(dztrader::webui::kImportStoreBusyTimeoutMs == 15000,
              "import store busy timeout drifted from the 15 s writer profile");

namespace dztrader::webui {
namespace {

/// 契约 rest §2.12.3 的批次时间列形态：UTC ISO8601 秒级、20 字节。
///
/// 等价于正则 `^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z$`，并额外校验月 / 日 / 时 / 分 / 秒的
/// 取值范围——只断言形状会让 `2026-13-45T99:99:99Z` 这类非法时间混过去。
[[nodiscard]] bool is_utc_iso8601(std::string_view text) {
    if (text.size() != 20 || text[4] != '-' || text[7] != '-' || text[10] != 'T' ||
        text[13] != ':' || text[16] != ':' || text[19] != 'Z') {
        return false;
    }
    constexpr std::size_t kDigitOffsets[] = {0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15, 17, 18};
    for (const std::size_t offset : kDigitOffsets) {
        if (text[offset] < '0' || text[offset] > '9') {
            return false;
        }
    }
    const auto two_digits = [&text](std::size_t offset) {
        return (text[offset] - '0') * 10 + (text[offset + 1] - '0');
    };
    const int month = two_digits(5);
    const int day = two_digits(8);
    const int hour = two_digits(11);
    const int minute = two_digits(14);
    const int second = two_digits(17);
    return month >= 1 && month <= 12 && day >= 1 && day <= 31 && hour <= 23 && minute <= 59 &&
           second <= 59;
}

/// 独立 raw sqlite3 连接（oracle / 造数 / 持锁）。
///
/// 不经过被测实现：读库核对、注入暂存行、DROP 表造 schema 漂移、`BEGIN IMMEDIATE` 持写锁
/// 都走这里，避免「拿被测实现的输出验证被测实现」。
class RawPlatformDb {
public:
    explicit RawPlatformDb(const std::filesystem::path& path) {
        if (sqlite3_open_v2(path.string().c_str(), &db_, SQLITE_OPEN_READWRITE, nullptr) !=
            SQLITE_OK) {
            sqlite3_close(db_);
            db_ = nullptr;
        }
    }
    ~RawPlatformDb() {
        if (db_ != nullptr) {
            sqlite3_close(db_);
        }
    }
    RawPlatformDb(const RawPlatformDb&) = delete;
    RawPlatformDb& operator=(const RawPlatformDb&) = delete;

    [[nodiscard]] bool ok() const noexcept { return db_ != nullptr; }

    /// 执行任意 SQL（DDL / 事务控制）。
    /// @return 空串 = 成功；否则为可直接放进断言消息的错误描述
    [[nodiscard]] std::string exec(const std::string& sql) {
        char* message = nullptr;
        const int rc = sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &message);
        std::string error;
        if (rc != SQLITE_OK) {
            error = message != nullptr ? message : "sql execution failed";
        }
        sqlite3_free(message);
        return error;
    }

    /// 只读单列文本查询（NULL / 无行 / 失败 = 空串；批次头的时间与 JSON 列都是 TEXT）。
    [[nodiscard]] std::string text(const std::string& sql) const {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            return {};
        }
        std::string value;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            if (const auto* cell = sqlite3_column_text(stmt, 0); cell != nullptr) {
                value = reinterpret_cast<const char*>(cell);
            }
        }
        sqlite3_finalize(stmt);
        return value;
    }

    /// 只读单列整数查询（无行 / 失败 / NULL = -1；用例直接与期望值比对）。
    [[nodiscard]] std::int64_t integer(const std::string& sql) const {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            return -1;
        }
        std::int64_t value = -1;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            value = sqlite3_column_int64(stmt, 0);
        }
        sqlite3_finalize(stmt);
        return value;
    }

    /// 往暂存表插一行（只写主键列 + 可选的 `exchange_id`；其余列留给 NULL——暂存表除主键外
    /// 全部可空，见 `instrument_import_staging_schema()` 的派生规则）。
    /// @return 空串 = 成功
    [[nodiscard]] std::string insert_staging_row(
        std::int64_t batch_id,
        const std::string& instrument_id,
        std::optional<std::string> exchange_id = std::nullopt) {
        static constexpr const char* kInsertSql =
            "INSERT INTO data_import_staging (batch_id, instrument_id, exchange_id) "
            "VALUES (?, ?, ?);";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, kInsertSql, -1, &stmt, nullptr) != SQLITE_OK) {
            return sqlite3_errmsg(db_);
        }
        sqlite3_bind_int64(stmt, 1, batch_id);
        sqlite3_bind_text(stmt, 2, instrument_id.c_str(), -1, SQLITE_TRANSIENT);
        if (exchange_id.has_value()) {
            sqlite3_bind_text(stmt, 3, exchange_id->c_str(), -1, SQLITE_TRANSIENT);
        } else {
            sqlite3_bind_null(stmt, 3);
        }
        const int step = sqlite3_step(stmt);
        std::string error;
        if (step != SQLITE_DONE) {
            error = sqlite3_errmsg(db_);
        }
        sqlite3_finalize(stmt);
        return error;
    }

private:
    sqlite3* db_ = nullptr;
};

class DataImportStoreTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::filesystem::path db_path_;

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_data_import_store_test");
        std::filesystem::create_directories(dir_);
        db_path_ = dir_ / "platform.db";
        sqlite3* db = nullptr;
        ASSERT_NO_THROW(init_database(db_path_, db));
        ASSERT_NE(db, nullptr);
        sqlite3_close(db);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    [[nodiscard]] DataImportStore make_store(
        int busy_timeout_ms = kImportStoreBusyTimeoutMs) const {
        return DataImportStore([this]() { return db_path_.string(); }, busy_timeout_ms);
    }

    /// 契约 rest §2.12.2 的创建请求回显形状（`{product_classes,exchanges,scope}`）。
    [[nodiscard]] static nlohmann::json latest_request() {
        return nlohmann::json{
            {"product_classes", {"futures"}},
            {"exchanges", {"SHFE"}},
            {"scope", {{"kind", "latest"}}},
        };
    }

    /// 建一个批次并断言成功（失败时后续断言一并红，测试名就能定位到建批次这一步）。
    [[nodiscard]] ImportCreateBatchOutcome create_batch_ok(
        std::string_view provider = "gm",
        std::string_view mode = "fill_gaps",
        const nlohmann::json& request = latest_request(),
        std::string_view created_by = "admin") const {
        ImportCreateBatchOutcome outcome =
            make_store().create_batch(provider, mode, request, created_by);
        EXPECT_EQ(outcome.status, ImportStoreStatus::Ok) << outcome.error;
        EXPECT_GT(outcome.batch_id, 0);
        return outcome;
    }

    /// oracle：批次头表当前行数（独立连接读，不经过被测实现）。
    [[nodiscard]] std::int64_t batch_row_count() const {
        RawPlatformDb oracle(db_path_);
        if (!oracle.ok()) {
            return -1;
        }
        return oracle.integer("SELECT COUNT(*) FROM data_import_batches");
    }
};

// ===== 1. 建批次 -> 读回：字段逐列等值 =====

TEST_F(DataImportStoreTest, CreateThenLoad) {
    const nlohmann::json request = latest_request();
    const ImportCreateBatchOutcome created =
        make_store().create_batch("gm", "fill_gaps", request, "admin");
    ASSERT_EQ(created.status, ImportStoreStatus::Ok) << created.error;
    ASSERT_GT(created.batch_id, 0);
    ASSERT_TRUE(is_utc_iso8601(created.created_at)) << created.created_at;

    const ImportLoadBatchOutcome loaded = make_store().load_batch(created.batch_id);
    ASSERT_EQ(loaded.status, ImportStoreStatus::Ok) << loaded.error;
    ASSERT_TRUE(loaded.batch.has_value());
    const ImportBatchRow& row = *loaded.batch;

    EXPECT_EQ(row.batch_id, created.batch_id);
    EXPECT_EQ(row.provider, "gm");
    // 契约 §2.12.2：建批次即落 `status = fetching`。
    EXPECT_EQ(row.status, marketstore::kImportBatchStatusFetching);
    EXPECT_EQ(row.mode, "fill_gaps");
    ASSERT_EQ(row.request_json, request.dump()) << "request_json is not the request echo";
    // 逐字段等值比整串 dump 更能指出漂移的那一个键（JSON 对象比较与键序无关）。
    const nlohmann::json stored = nlohmann::json::parse(row.request_json);
    ASSERT_TRUE(stored.is_object());
    EXPECT_EQ(stored.size(), request.size());
    EXPECT_EQ(stored["product_classes"], request["product_classes"]);
    EXPECT_EQ(stored["exchanges"], request["exchanges"]);
    EXPECT_EQ(stored["scope"], request["scope"]);

    EXPECT_EQ(row.created_at, created.created_at)
        << "202 回传的 created_at 必须与库里的同一份时间（省一次回读）";
    EXPECT_EQ(row.updated_at, row.created_at) << "建批次时 updated_at 必须与 created_at 同值";
    EXPECT_TRUE(is_utc_iso8601(row.updated_at)) << row.updated_at;
    // 只有 committed 才有 summary；失败才有 failure；未提交没有 committed_at。
    EXPECT_TRUE(row.summary_json.empty());
    EXPECT_TRUE(row.failure_json.empty());
    EXPECT_TRUE(row.committed_at.empty());
    // #838：创建者 = 传入的属主（JWT 主体原样落库）。
    EXPECT_EQ(row.created_by, "admin");

    // oracle：库里确实只有这一行、且状态列是契约词表里的 fetching（不是实现自报）。
    RawPlatformDb oracle(db_path_);
    ASSERT_TRUE(oracle.ok());
    EXPECT_EQ(oracle.integer("SELECT COUNT(*) FROM data_import_batches"), 1);
    EXPECT_EQ(oracle.text("SELECT status FROM data_import_batches WHERE batch_id = " +
                          std::to_string(created.batch_id)),
              marketstore::kImportBatchStatusFetching);
    EXPECT_EQ(oracle.text("SELECT request_json FROM data_import_batches WHERE batch_id = " +
                          std::to_string(created.batch_id)),
              request.dump());
}

// ===== 2. 两次 create：batch_id 递增，时间同格式 =====

TEST_F(DataImportStoreTest, CreatesIncrementBatchId) {
    const ImportCreateBatchOutcome first = create_batch_ok("gm", "fill_gaps");
    const ImportCreateBatchOutcome second = create_batch_ok("gm", "overwrite");
    EXPECT_GT(second.batch_id, first.batch_id) << "batch_id 必须自增（契约 §2.12.2 的 202 标识）";
    EXPECT_TRUE(is_utc_iso8601(first.created_at)) << first.created_at;
    EXPECT_TRUE(is_utc_iso8601(second.created_at)) << second.created_at;
    EXPECT_EQ(batch_row_count(), 2) << "两次 create 必须落两行（不是覆盖）";
}

// ===== 3. 库不存在 / 路径为空：not_found，且不建库 =====

TEST_F(DataImportStoreTest, MissingDatabaseIsNotFoundAndNotCreated) {
    const std::filesystem::path missing_path = dir_ / "missing" / "platform.db";
    const DataImportStore store([&missing_path]() { return missing_path.string(); },
                                kImportStoreBusyTimeoutMs);
    const ImportCreateBatchOutcome outcome =
        store.create_batch("gm", "fill_gaps", latest_request(), "admin");
    EXPECT_EQ(outcome.status, ImportStoreStatus::NotFound);
    EXPECT_EQ(std::string(import_store_reason(outcome.status)), "not_found");
    EXPECT_FALSE(outcome.error.empty());
    // 契约 §2.12.2：staging 不可用不建库（「新建一个」不是降级语义）。
    EXPECT_FALSE(std::filesystem::exists(missing_path));

    // 空路径 = 未配置 platform.db，同一分类（不打开任何文件）。
    const DataImportStore empty_path_store([]() { return std::string{}; },
                                           kImportStoreBusyTimeoutMs);
    const ImportCreateBatchOutcome empty_path =
        empty_path_store.create_batch("gm", "fill_gaps", latest_request(), "admin");
    EXPECT_EQ(empty_path.status, ImportStoreStatus::NotFound);
    EXPECT_EQ(std::string(import_store_reason(empty_path.status)), "not_found");
}

// ===== 4. 读不存在的批次：Ok + nullopt（不是降级） =====

TEST_F(DataImportStoreTest, LoadMissingBatchIsOkWithNoRow) {
    // 真库存在（但没有任何批次）：行不存在是正常 Ok，由端点回 404 batch_not_found。
    const ImportLoadBatchOutcome loaded = make_store().load_batch(987654321);
    ASSERT_EQ(loaded.status, ImportStoreStatus::Ok) << loaded.error;
    EXPECT_FALSE(loaded.batch.has_value());
    EXPECT_TRUE(loaded.error.empty());
}

// ===== 5. 列表：batch_id 倒序 + limit =====

TEST_F(DataImportStoreTest, ListNewestFirstAndLimit) {
    std::vector<std::int64_t> ids;
    for (int i = 0; i < 3; ++i) {
        ids.push_back(create_batch_ok().batch_id);
    }

    const ImportListBatchesOutcome listed_two = make_store().list_batches(2, "admin");
    ASSERT_EQ(listed_two.status, ImportStoreStatus::Ok) << listed_two.error;
    ASSERT_EQ(listed_two.batches.size(), 2U);
    // 正好是最新两个，且严格降序（契约 §2.12.3：按 batch_id 倒序）。
    EXPECT_EQ(listed_two.batches[0].batch_id, ids[2]);
    EXPECT_EQ(listed_two.batches[1].batch_id, ids[1]);
    EXPECT_GT(listed_two.batches[0].batch_id, listed_two.batches[1].batch_id);

    const ImportListBatchesOutcome listed_all = make_store().list_batches(100, "admin");
    ASSERT_EQ(listed_all.status, ImportStoreStatus::Ok) << listed_all.error;
    ASSERT_EQ(listed_all.batches.size(), 3U);
    for (std::size_t i = 0; i + 1 < listed_all.batches.size(); ++i) {
        EXPECT_GT(listed_all.batches[i].batch_id, listed_all.batches[i + 1].batch_id)
            << "index=" << i;
    }
    EXPECT_EQ(listed_all.batches[0].batch_id, ids[2]);
    EXPECT_EQ(listed_all.batches[1].batch_id, ids[1]);
    EXPECT_EQ(listed_all.batches[2].batch_id, ids[0]);
    // 列表行与单个读取同源：状态同样是契约词表里的 fetching。
    EXPECT_EQ(listed_all.batches[0].status, marketstore::kImportBatchStatusFetching);
}

// ===== 6. mark_failed：条件更新（只命中 fetching，且不覆盖已有分类） =====

TEST_F(DataImportStoreTest, MarkFailedIsConditionalAndPersistsFailure) {
    const ImportCreateBatchOutcome created = create_batch_ok();
    const nlohmann::json failure = {
        {"code", "provider_error"},
        {"message", "x"},
        {"retryable", true},
    };

    const ImportMarkFailedOutcome marked = make_store().mark_failed(created.batch_id, failure);
    ASSERT_EQ(marked.status, ImportStoreStatus::Ok) << marked.error;
    EXPECT_TRUE(marked.changed) << "fetching 批次必须被条件更新命中";
    EXPECT_TRUE(marked.error.empty());

    const ImportLoadBatchOutcome loaded = make_store().load_batch(created.batch_id);
    ASSERT_EQ(loaded.status, ImportStoreStatus::Ok) << loaded.error;
    ASSERT_TRUE(loaded.batch.has_value());
    EXPECT_EQ(loaded.batch->status, marketstore::kImportBatchStatusFailed);
    ASSERT_FALSE(loaded.batch->failure_json.empty());
    EXPECT_EQ(nlohmann::json::parse(loaded.batch->failure_json), failure);
    EXPECT_TRUE(is_utc_iso8601(loaded.batch->updated_at)) << loaded.batch->updated_at;
    // 同一秒内 created_at 与 updated_at 可能相等，因此用 >=（ISO8601 定长 UTC 文本的字典序
    // 即时间序）；只允许前进，不允许回退。
    EXPECT_GE(loaded.batch->updated_at, created.created_at);
    EXPECT_TRUE(loaded.batch->summary_json.empty());
    EXPECT_TRUE(loaded.batch->committed_at.empty());

    // oracle：失败分类与状态真的落库了（不是读路径自己拼出来的）。
    RawPlatformDb oracle(db_path_);
    ASSERT_TRUE(oracle.ok());
    const std::string id_text = std::to_string(created.batch_id);
    EXPECT_EQ(oracle.text("SELECT status FROM data_import_batches WHERE batch_id = " + id_text),
              marketstore::kImportBatchStatusFailed);
    EXPECT_EQ(nlohmann::json::parse(oracle.text(
                  "SELECT failure_json FROM data_import_batches WHERE batch_id = " + id_text)),
              failure);
    const std::string failure_json_in_db =
        oracle.text("SELECT failure_json FROM data_import_batches WHERE batch_id = " + id_text);

    // 第二次：批次已是 failed（不是 fetching），条件不命中 → Ok + changed=false。
    const nlohmann::json second_failure = {
        {"code", "rate_limited"},
        {"message", "later"},
        {"retryable", true},
    };
    const ImportMarkFailedOutcome second =
        make_store().mark_failed(created.batch_id, second_failure);
    EXPECT_EQ(second.status, ImportStoreStatus::Ok) << second.error;
    EXPECT_FALSE(second.changed);
    // 不覆盖已有分类：库里仍是第一次的 failure_json（无条件 UPDATE 会把它换掉）。
    EXPECT_EQ(
        oracle.text("SELECT failure_json FROM data_import_batches WHERE batch_id = " + id_text),
        failure_json_in_db);

    // 非 fetching 的其它状态也不得被条件更新覆盖（用 raw 连接把批次推到 ready）。
    const ImportCreateBatchOutcome ready_batch = create_batch_ok();
    ASSERT_TRUE(oracle
                    .exec("UPDATE data_import_batches SET status = '" +
                          std::string(marketstore::kImportBatchStatusReady) +
                          "' WHERE batch_id = " + std::to_string(ready_batch.batch_id))
                    .empty());
    const ImportMarkFailedOutcome not_fetching =
        make_store().mark_failed(ready_batch.batch_id, failure);
    EXPECT_EQ(not_fetching.status, ImportStoreStatus::Ok) << not_fetching.error;
    EXPECT_FALSE(not_fetching.changed) << "条件只命中 fetching，ready 批次不得被置 failed";
    EXPECT_EQ(oracle.text("SELECT status FROM data_import_batches WHERE batch_id = " +
                          std::to_string(ready_batch.batch_id)),
              marketstore::kImportBatchStatusReady);

    // 不存在的 id：条件更新命中 0 行，仍是 Ok（不是异常 / 不是失败）。
    const ImportMarkFailedOutcome missing = make_store().mark_failed(987654321, failure);
    EXPECT_EQ(missing.status, ImportStoreStatus::Ok) << missing.error;
    EXPECT_FALSE(missing.changed);
}

// ===== 6b. 映射期跳过统计：落库 / 读回 / 无跳过 = NULL（#857）=====

TEST_F(DataImportStoreTest, RecordSkippedPersistsContractShapeAndLoadsBack) {
    const ImportCreateBatchOutcome created = create_batch_ok();
    // 写入形态由存储层唯一序列化函数生成（dzweb 成功路径解析 stdout 后调同一函数）。
    const marketstore::ImportSkipCounts skipped = {
        {"virtual_contract", 659},
        {"unsupported_exchange", 3},
    };
    const std::string text = marketstore::instrument_import_skipped_text(skipped);
    ASSERT_FALSE(text.empty());

    const ImportRecordSkippedOutcome recorded = make_store().record_skipped(created.batch_id, text);
    ASSERT_EQ(recorded.status, ImportStoreStatus::Ok) << recorded.error;
    EXPECT_TRUE(recorded.changed) << "批次行存在时必须命中";

    // 读回：契约 §2.12.3 的 `{原因码: 行数}` 对象，逐码等值（不是整串文本比对）。
    const ImportLoadBatchOutcome loaded = make_store().load_batch(created.batch_id);
    ASSERT_EQ(loaded.status, ImportStoreStatus::Ok) << loaded.error;
    ASSERT_TRUE(loaded.batch.has_value());
    const marketstore::ImportSkipCounts parsed =
        marketstore::instrument_import_skipped_from_text(loaded.batch->skipped_json);
    EXPECT_EQ(parsed, skipped);

    // oracle：统计真的落库了（独立连接，不经过读路径）。
    RawPlatformDb oracle(db_path_);
    ASSERT_TRUE(oracle.ok());
    const std::string id_text = std::to_string(created.batch_id);
    EXPECT_EQ(
        oracle.text("SELECT skipped_json FROM data_import_batches WHERE batch_id = " + id_text),
        text);
    EXPECT_EQ(nlohmann::json::parse(oracle.text(
                  "SELECT skipped_json FROM data_import_batches WHERE batch_id = " + id_text)),
              marketstore::instrument_import_skipped_json(skipped));

    // 无跳过 = 空串 → 列写 NULL（契约要求 REST 侧省略键，不得用 `{}` / 空串占位）。
    const ImportRecordSkippedOutcome cleared = make_store().record_skipped(created.batch_id, "");
    ASSERT_EQ(cleared.status, ImportStoreStatus::Ok) << cleared.error;
    EXPECT_TRUE(cleared.changed);
    EXPECT_EQ(oracle.text("SELECT COALESCE(skipped_json, '<null>') FROM data_import_batches "
                          "WHERE batch_id = " +
                          id_text),
              "<null>");
    const ImportLoadBatchOutcome reloaded = make_store().load_batch(created.batch_id);
    ASSERT_EQ(reloaded.status, ImportStoreStatus::Ok) << reloaded.error;
    ASSERT_TRUE(reloaded.batch.has_value());
    EXPECT_TRUE(reloaded.batch->skipped_json.empty());

    // 不存在的批次：命中 0 行，仍是 Ok（由读详情回 404，不是异常）。
    const ImportRecordSkippedOutcome missing = make_store().record_skipped(987654321, text);
    EXPECT_EQ(missing.status, ImportStoreStatus::Ok) << missing.error;
    EXPECT_FALSE(missing.changed);
}

// ===== 7. 暂存表形态漂移：schema_mismatch =====

TEST_F(DataImportStoreTest, StagingTableMismatchIsSchemaMismatch) {
    // 只建库、造一次批次，再 DROP 暂存表 → 打开连接时的形态校验必须拦下（不静默继续）。
    const ImportCreateBatchOutcome created = create_batch_ok();
    RawPlatformDb oracle(db_path_);
    ASSERT_TRUE(oracle.ok());
    ASSERT_TRUE(oracle.exec("DROP TABLE data_import_staging").empty());

    const std::vector<ImportStoreStatus> statuses = {
        make_store().create_batch("gm", "fill_gaps", latest_request(), "admin").status,
        make_store().load_batch(created.batch_id).status,
        make_store().list_batches(10, "admin").status,
        make_store().mark_failed(created.batch_id, nlohmann::json::object()).status,
        make_store().load_staging_rows(created.batch_id).status,
    };
    for (const ImportStoreStatus status : statuses) {
        EXPECT_EQ(status, ImportStoreStatus::SchemaMismatch);
        EXPECT_EQ(std::string(import_store_reason(status)), "schema_mismatch");
    }
}

// ===== 8. 批次头表缺失：同样按 schema_mismatch 归类（"no such table"） =====

TEST_F(DataImportStoreTest, MissingBatchTableIsSchemaMismatch) {
    // 暂存表形态完好，但批次头表被删：SQL prepare 报 `no such table`，实现按 schema_mismatch
    // 归类（库不可用的一种），而不是冒充 Ok + 空结果。
    RawPlatformDb oracle(db_path_);
    ASSERT_TRUE(oracle.ok());
    ASSERT_TRUE(oracle.exec("DROP TABLE data_import_batches").empty());

    const ImportLoadBatchOutcome loaded = make_store().load_batch(1);
    EXPECT_EQ(loaded.status, ImportStoreStatus::SchemaMismatch);
    EXPECT_EQ(std::string(import_store_reason(loaded.status)), "schema_mismatch");
    EXPECT_FALSE(loaded.batch.has_value());
    EXPECT_FALSE(loaded.error.empty());

    const ImportListBatchesOutcome listed = make_store().list_batches(10, "admin");
    EXPECT_EQ(listed.status, ImportStoreStatus::SchemaMismatch);
    EXPECT_TRUE(listed.batches.empty());

    const ImportCreateBatchOutcome created =
        make_store().create_batch("gm", "fill_gaps", latest_request(), "admin");
    EXPECT_EQ(created.status, ImportStoreStatus::SchemaMismatch);
    EXPECT_EQ(created.batch_id, 0);
}

// ===== 9. 另一连接持写锁：busy；释放后恢复 =====

TEST_F(DataImportStoreTest, BusyWriteLockIsBusyAndRecovers) {
    RawPlatformDb lock_holder(db_path_);
    ASSERT_TRUE(lock_holder.ok());
    // rollback journal 模式下 BEGIN IMMEDIATE 拿 RESERVED 锁：读者仍可读（形态校验能过），
    // 但写者等不到锁。被测连接注入 1 ms 等锁档（生产 15 s）→ 立即归 busy。
    ASSERT_TRUE(lock_holder.exec("BEGIN IMMEDIATE").empty());

    const ImportCreateBatchOutcome busy_outcome =
        make_store(/*busy_timeout_ms=*/1)
            .create_batch("gm", "fill_gaps", latest_request(), "admin");
    EXPECT_EQ(busy_outcome.status, ImportStoreStatus::Busy);
    EXPECT_EQ(std::string(import_store_reason(busy_outcome.status)), "busy");
    EXPECT_FALSE(busy_outcome.error.empty());
    EXPECT_EQ(busy_outcome.batch_id, 0);
    EXPECT_EQ(batch_row_count(), 0) << "busy 失败不得留下半行批次头";

    // 释放写锁：同一动作必须恢复成功——证明前面是「锁」而不是「形态 / 路径」问题。
    ASSERT_TRUE(lock_holder.exec("ROLLBACK").empty());
    const ImportCreateBatchOutcome recovered = create_batch_ok();
    EXPECT_EQ(batch_row_count(), 1);
    const ImportLoadBatchOutcome loaded = make_store().load_batch(recovered.batch_id);
    ASSERT_EQ(loaded.status, ImportStoreStatus::Ok) << loaded.error;
    ASSERT_TRUE(loaded.batch.has_value());
}

// ===== 10. 暂存行读取：列映射 / 空 rows 是合法结果 =====

TEST_F(DataImportStoreTest, LoadStagingRowsMapsRowsAndEmptyIsOk) {
    const ImportCreateBatchOutcome created = create_batch_ok();
    RawPlatformDb oracle(db_path_);
    ASSERT_TRUE(oracle.ok());
    // 暂存行由子进程写（ADR 0082 决策 3）：测试用 raw 连接造数，只给主键 + 一个可选列，
    // 其余列留 NULL（暂存表除主键外全部可空，这正是「提供商没给该字段」的表达方式）。
    ASSERT_TRUE(oracle.insert_staging_row(created.batch_id, "MA601", std::string{"SHFE"}).empty());
    ASSERT_TRUE(oracle.insert_staging_row(created.batch_id, "MA602").empty());

    const ImportStagingRowsOutcome staged = make_store().load_staging_rows(created.batch_id);
    ASSERT_EQ(staged.status, ImportStoreStatus::Ok) << staged.error;
    ASSERT_EQ(staged.rows.size(), 2U);
    EXPECT_TRUE(staged.error.empty());
    // ORDER BY instrument_id（`load_import_staging_rows` 单源排序）。
    EXPECT_EQ(staged.rows[0].instrument_id, "MA601");
    EXPECT_EQ(staged.rows[0].exchange_id, "SHFE");
    EXPECT_EQ(staged.rows[1].instrument_id, "MA602");
    EXPECT_EQ(staged.rows[1].exchange_id, "") << "NULL 文本列映射为空串（不是 \"null\"）";
    // 只给了主键：A 类列走默认 0 表示缺失，不是未初始化垃圾值。
    EXPECT_DOUBLE_EQ(staged.rows[1].contract_size, 0.0);
    EXPECT_DOUBLE_EQ(staged.rows[1].price_tick, 0.0);

    // 批次存在但无暂存行 = 合法的「该范围无数据」→ Ok + 空 rows（不是降级为错误）。
    const ImportCreateBatchOutcome empty_batch = create_batch_ok();
    const ImportStagingRowsOutcome empty_staged =
        make_store().load_staging_rows(empty_batch.batch_id);
    ASSERT_EQ(empty_staged.status, ImportStoreStatus::Ok) << empty_staged.error;
    EXPECT_TRUE(empty_staged.rows.empty());
    EXPECT_TRUE(empty_staged.error.empty());

    // 批次不存在：同样 Ok + 空 rows（不是 Ok + nullopt 的另一种降级语义）。
    const ImportStagingRowsOutcome missing_staged = make_store().load_staging_rows(987654321);
    ASSERT_EQ(missing_staged.status, ImportStoreStatus::Ok) << missing_staged.error;
    EXPECT_TRUE(missing_staged.rows.empty());
}

// ===== 11. 审计字段：error 成功为空、失败非空 =====

TEST_F(DataImportStoreTest, ErrorFieldAudit) {
    const ImportCreateBatchOutcome created = create_batch_ok();
    EXPECT_TRUE(created.error.empty());
    const ImportLoadBatchOutcome loaded = make_store().load_batch(created.batch_id);
    ASSERT_EQ(loaded.status, ImportStoreStatus::Ok) << loaded.error;
    EXPECT_TRUE(loaded.error.empty());
    EXPECT_TRUE(make_store().list_batches(5, "admin").error.empty());
    EXPECT_TRUE(make_store().load_staging_rows(created.batch_id).error.empty());
    const ImportMarkFailedOutcome marked =
        make_store().mark_failed(created.batch_id, nlohmann::json{{"code", "internal_error"}});
    ASSERT_EQ(marked.status, ImportStoreStatus::Ok) << marked.error;
    EXPECT_TRUE(marked.error.empty());

    // 失败路径必须带诊断文本（只进日志、不进响应体；不含凭据——本测试无凭据可泄漏）。
    const std::filesystem::path missing_path = dir_ / "absent" / "platform.db";
    const DataImportStore missing_store([&missing_path]() { return missing_path.string(); });
    const ImportLoadBatchOutcome missing = missing_store.load_batch(1);
    ASSERT_EQ(missing.status, ImportStoreStatus::NotFound);
    EXPECT_FALSE(missing.error.empty());

    RawPlatformDb oracle(db_path_);
    ASSERT_TRUE(oracle.ok());
    ASSERT_TRUE(oracle.exec("DROP TABLE data_import_staging").empty());
    const ImportListBatchesOutcome mismatch = make_store().list_batches(5, "admin");
    ASSERT_EQ(mismatch.status, ImportStoreStatus::SchemaMismatch);
    EXPECT_FALSE(mismatch.error.empty());
}

// ===== 12. `import_store_reason` 词表 = 契约 §2.12.2 的 503 reason =====

TEST_F(DataImportStoreTest, ReasonVocabularyMatchesContract) {
    // 契约 §2.12.2 / §2.12.3：`platform.db` 暂存不可用的 503 reason 只有这四个取值；Ok 无 reason。
    EXPECT_EQ(import_store_reason(ImportStoreStatus::Ok), nullptr);
    EXPECT_STREQ(import_store_reason(ImportStoreStatus::NotFound), "not_found");
    EXPECT_STREQ(import_store_reason(ImportStoreStatus::SchemaMismatch), "schema_mismatch");
    EXPECT_STREQ(import_store_reason(ImportStoreStatus::OpenFailed), "open_failed");
    EXPECT_STREQ(import_store_reason(ImportStoreStatus::Busy), "busy");
}

// ===== 13. 提交结果未确认的补记：mark_unconfirmed（#821） =====

TEST_F(DataImportStoreTest, MarkUnconfirmedWritesFailureOnlyWhileCommitting) {
    // 契约 §2.12.3「结果未确认时 batch.failure 也会有值」：子进程超时 / 被杀时 CLI 来不及写
    // 分类，dzweb 必须给 `committing` 批次补记 commit_unconfirmed（状态不变），下一次读详情
    // 才会触发 gc 核对（§2.12.4）。非 committing 状态不得被这条写入影响。
    const ImportCreateBatchOutcome created = create_batch_ok();
    ASSERT_GT(created.batch_id, 0);
    const std::int64_t batch_id = created.batch_id;
    RawPlatformDb oracle(db_path_);
    ASSERT_TRUE(oracle.ok());
    const std::string id_text = std::to_string(batch_id);
    const nlohmann::json failure = {
        {"code", "commit_unconfirmed"},
        {"message", "commit command timed out in the runner"},
        {"retryable", false},
    };

    // fetching：不是 committing → changed=false 且不写分类。
    const ImportMarkFailedOutcome not_committing = make_store().mark_unconfirmed(batch_id, failure);
    EXPECT_EQ(not_committing.status, ImportStoreStatus::Ok) << not_committing.error;
    EXPECT_FALSE(not_committing.changed);
    EXPECT_EQ(oracle.text("SELECT COALESCE(failure_json, '<null>') FROM data_import_batches "
                          "WHERE batch_id = " +
                          id_text),
              "<null>");

    // committing：changed=true、状态保持 committing、failure_json 落库、updated_at 前进。
    ASSERT_TRUE(oracle
                    .exec("UPDATE data_import_batches SET status = 'committing', "
                          "updated_at = '2026-12-12T00:00:00Z' WHERE batch_id = " +
                          id_text)
                    .empty());
    const ImportMarkFailedOutcome marked = make_store().mark_unconfirmed(batch_id, failure);
    EXPECT_EQ(marked.status, ImportStoreStatus::Ok) << marked.error;
    EXPECT_TRUE(marked.changed);
    EXPECT_EQ(oracle.text("SELECT status FROM data_import_batches WHERE batch_id = " + id_text),
              marketstore::kImportBatchStatusCommitting);
    EXPECT_EQ(nlohmann::json::parse(oracle.text(
                  "SELECT failure_json FROM data_import_batches WHERE batch_id = " + id_text)),
              failure);
    EXPECT_GT(oracle.text("SELECT updated_at FROM data_import_batches WHERE batch_id = " + id_text),
              std::string("2026-12-12T00:00:00Z"));

    // committed 之后：条件不再命中（不覆盖终态批次的分类）。
    ASSERT_TRUE(oracle
                    .exec("UPDATE data_import_batches SET status = 'committed' "
                          "WHERE batch_id = " +
                          id_text)
                    .empty());
    const ImportMarkFailedOutcome after_commit =
        make_store().mark_unconfirmed(batch_id, nlohmann::json{{"code", "commit_unconfirmed"}});
    EXPECT_EQ(after_commit.status, ImportStoreStatus::Ok) << after_commit.error;
    EXPECT_FALSE(after_commit.changed);

    // 不存在 id：Ok + changed=false（不是异常）。
    const ImportMarkFailedOutcome missing = make_store().mark_unconfirmed(987654321, failure);
    EXPECT_EQ(missing.status, ImportStoreStatus::Ok) << missing.error;
    EXPECT_FALSE(missing.changed);
}

// ===== 14. 批次属主：create 落库 / load 读回 / list 按属主过滤（#838） =====

TEST_F(DataImportStoreTest, CreatePersistsOwnerAndLoadReadsItBack) {
    // 契约 §2.12「批次属主与可见性」：创建者 = JWT 主体原样落库（字节相等，不做归一）。
    const ImportCreateBatchOutcome created =
        create_batch_ok("gm", "fill_gaps", latest_request(), "user-7f3a");
    const ImportLoadBatchOutcome loaded = make_store().load_batch(created.batch_id);
    ASSERT_EQ(loaded.status, ImportStoreStatus::Ok) << loaded.error;
    ASSERT_TRUE(loaded.batch.has_value());
    EXPECT_EQ(loaded.batch->created_by, "user-7f3a");

    // oracle：属主真的落库了（独立连接，不经过读路径）。
    RawPlatformDb oracle(db_path_);
    ASSERT_TRUE(oracle.ok());
    EXPECT_EQ(oracle.text("SELECT created_by FROM data_import_batches WHERE batch_id = " +
                          std::to_string(created.batch_id)),
              "user-7f3a");
}

TEST_F(DataImportStoreTest, CreateWithEmptyOwnerStoresNull) {
    // 空 owner（CLI 语义）= 库列 NULL，不是空串（契约：NULL ≠「所有人可用」）。
    const ImportCreateBatchOutcome created =
        create_batch_ok("gm", "fill_gaps", latest_request(), std::string_view());
    RawPlatformDb oracle(db_path_);
    ASSERT_TRUE(oracle.ok());
    EXPECT_EQ(oracle.text("SELECT COALESCE(created_by, '<null>') FROM data_import_batches "
                          "WHERE batch_id = " +
                          std::to_string(created.batch_id)),
              "<null>");
    const ImportLoadBatchOutcome loaded = make_store().load_batch(created.batch_id);
    ASSERT_EQ(loaded.status, ImportStoreStatus::Ok) << loaded.error;
    ASSERT_TRUE(loaded.batch.has_value());
    EXPECT_TRUE(loaded.batch->created_by.empty()) << "NULL 读回空串（不读成 \"null\" 文本）";
}

TEST_F(DataImportStoreTest, ListFiltersByOwnerWithLimitAfterFilter) {
    // A 两个、B 一个、无属主一个；列表只返回当前属主的批次，limit 在过滤之后生效。
    const ImportCreateBatchOutcome a_older =
        create_batch_ok("gm", "fill_gaps", latest_request(), "admin");
    const ImportCreateBatchOutcome a_newer =
        create_batch_ok("gm", "overwrite", latest_request(), "admin");
    const ImportCreateBatchOutcome b_only =
        create_batch_ok("gm", "fill_gaps", latest_request(), "admin2");
    const ImportCreateBatchOutcome legacy =
        create_batch_ok("gm", "fill_gaps", latest_request(), std::string_view());

    const ImportListBatchesOutcome a_all = make_store().list_batches(100, "admin");
    ASSERT_EQ(a_all.status, ImportStoreStatus::Ok) << a_all.error;
    ASSERT_EQ(a_all.batches.size(), 2U);
    EXPECT_EQ(a_all.batches[0].batch_id, a_newer.batch_id);
    EXPECT_EQ(a_all.batches[1].batch_id, a_older.batch_id);
    // 列表行与单条读取同源：属主列也一起映射回来了。
    EXPECT_EQ(a_all.batches[0].created_by, "admin");

    // limit=1：先过滤出 A 的两行，再取最新一行（B / 无属主batch 不占名额）。
    const ImportListBatchesOutcome a_limited = make_store().list_batches(1, "admin");
    ASSERT_EQ(a_limited.status, ImportStoreStatus::Ok) << a_limited.error;
    ASSERT_EQ(a_limited.batches.size(), 1U);
    EXPECT_EQ(a_limited.batches[0].batch_id, a_newer.batch_id);

    const ImportListBatchesOutcome b_all = make_store().list_batches(100, "admin2");
    ASSERT_EQ(b_all.status, ImportStoreStatus::Ok) << b_all.error;
    ASSERT_EQ(b_all.batches.size(), 1U);
    EXPECT_EQ(b_all.batches[0].batch_id, b_only.batch_id);

    // 无属主行对任何人不可见；空 owner 不得退化为「匹配 NULL」（契约：NULL ≠ 公共批次）。
    ASSERT_GT(legacy.batch_id, 0);
    for (const char* owner : {"", "ghost"}) {
        SCOPED_TRACE(owner);
        const ImportListBatchesOutcome listed = make_store().list_batches(100, owner);
        ASSERT_EQ(listed.status, ImportStoreStatus::Ok) << listed.error;
        EXPECT_TRUE(listed.batches.empty());
    }
}

}  // namespace
}  // namespace dztrader::webui
