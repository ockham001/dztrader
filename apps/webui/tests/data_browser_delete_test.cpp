/**
 * @file data_browser_delete_test.cpp
 * @brief 数据浏览器删除行（契约 rest §2.11.4 / §2.11.5）：业务键校验、单事务删除、
 *        复合主键、集合语义、1,000 行上限、503 原因码（not_found / schema_mismatch / busy）、
 *        不建库不降级、绑定参数防注入。
 *
 * 库一律用**真 schema** 建库（`td_market_db_fixture.h` 的 `create_market_db`——内部走
 * master 建库门面 `ensure_market_db`，不手抄 DDL）；行数据用夹具写入。写锁 busy 用
 * `HeldExclusiveLock`（另一写连接持 EXCLUSIVE 事务）。
 *
 * 每个用例同时断言**返回体形态**与**库中真实行数**：删除是写路径，「接口说删了」不等于
 * 「行没了」（契约 §2.11.4 的失败语义核心）。
 */

#include "data_browser_delete.h"
#include "td_market_db_fixture.h"
#include "td_read_db.h"
#include "test_temp_dir.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

// 契约 rest §2.11.4 / ADR 0073 决策 2：写连接 15 s 写者档、只读路径 200 ms 读档——两档
// **刻意不同**（删除是低频 admin 写操作，写者 3 个；读路径不得等 15 s 阻塞 IO 线程）。
// 任一档位漂移都让「写 15 s / 读 200 ms」的契约证据失效，这里编译期钉住。
static_assert(dztrader::webui::kMarketDbWriteBusyTimeoutMs == 15000,
              "market db write busy timeout drifted");
static_assert(dztrader::webui::kTdReadBusyTimeoutMs == 200, "market db read busy timeout drifted");

namespace dztrader::webui {
namespace {

/// 持有一个写连接上的 `EXCLUSIVE` 事务（rollback journal 模式下写者会被拒）：
/// 覆盖删除路径的 `busy` 原因码（生产里其余写者持锁时写连接 15 s 等不到锁）。
/// 与 `data_browser_query_test.cpp` 的读者版同形，但方向相反（写者等写锁）。
class HeldExclusiveLock {
public:
    HeldExclusiveLock() = default;
    ~HeldExclusiveLock() { release(); }
    HeldExclusiveLock(const HeldExclusiveLock&) = delete;
    HeldExclusiveLock& operator=(const HeldExclusiveLock&) = delete;

    /// @return 空串 = 成功；否则为可直接放进断言消息的错误描述
    std::string acquire(const std::string& db_path) {
        if (sqlite3_open(db_path.c_str(), &db_) != SQLITE_OK) {
            const std::string error = db_ != nullptr ? sqlite3_errmsg(db_) : "open failed";
            release();
            return error;
        }
        sqlite3_busy_timeout(db_, 2000);
        // WAL 下写者之间仍会串行，但 BEGIN EXCLUSIVE 只在 rollback journal 模式下阻塞读者；
        // 切成 DELETE 模式后本连接持全库排他锁，被测连接连探测 user_version 都等不到。
        std::string error = exec_locked("PRAGMA journal_mode=DELETE");
        if (error.empty()) {
            error = exec_locked("BEGIN EXCLUSIVE");
        }
        if (!error.empty()) {
            release();
        }
        return error;
    }

    void release() {
        if (db_ != nullptr) {
            (void)exec_locked("ROLLBACK");
            sqlite3_close(db_);
            db_ = nullptr;
        }
    }

private:
    std::string exec_locked(const std::string& sql) {
        char* message = nullptr;
        const int rc = sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &message);
        std::string error;
        if (rc != SQLITE_OK) {
            error = message != nullptr ? message : "sql failed";
        }
        sqlite3_free(message);
        return error;
    }

    sqlite3* db_ = nullptr;
};

/// 只读连接执行一条返回单个整数的 SQL（行数 / user_version / 单列取值）。
/// @return 执行失败或没有结果行 = -1（用例直接用 `EXPECT_EQ` 与期望值比对即可）
std::int64_t query_scalar(const std::string& db_path, const std::string& sql) {
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(db_path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        return -1;
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return -1;
    }
    std::int64_t value = -1;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        value = sqlite3_column_int64(stmt, 0);
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return value;
}

class DataBrowserDeleteTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::string market_db_path_;

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_data_browser_delete_test");
        std::filesystem::create_directories(dir_);
        market_db_path_ = (dir_ / "market.db").string();
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    /// 建行情库（master 建库门面：WAL / user_version / 四张表 + 小节种子）。
    void create_db() {
        const std::string error = dztrader::test::create_market_db(market_db_path_);
        ASSERT_TRUE(error.empty()) << error;
    }

    void insert_instrument(const std::string& instrument_id) {
        dztrader::test::MarketInstrumentSeed seed;
        seed.instrument_id = instrument_id;
        const std::string error = dztrader::test::insert_market_instrument(market_db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    /// 往小节段表写一行（复合主键 key + seq；该表无共享插入夹具）。
    void insert_segment(const std::string& key, int seq, int begin_sec = 100, int end_sec = 200) {
        const std::string sql =
            "INSERT INTO trading_session_segments (key, seq, begin_sec, end_sec)"
            " VALUES ('" +
            key + "', " + std::to_string(seq) + ", " + std::to_string(begin_sec) + ", " +
            std::to_string(end_sec) + ")";
        const std::string error = dztrader::test::exec_sql(market_db_path_, sql);
        ASSERT_TRUE(error.empty()) << error;
    }

    [[nodiscard]] DataBrowserDelete make_deleter(
        int busy_timeout_ms = kMarketDbWriteBusyTimeoutMs) const {
        return DataBrowserDelete([this]() { return market_db_path_; }, busy_timeout_ms);
    }

    [[nodiscard]] DataBrowserDeleteResult execute(const std::string& table,
                                                  const nlohmann::json& body) const {
        return make_deleter().execute(table, body.dump(), "admin");
    }

    [[nodiscard]] DataBrowserDeleteResult execute_raw(const std::string& table,
                                                      const std::string& body) const {
        return make_deleter().execute(table, body, "admin");
    }

    [[nodiscard]] std::int64_t count_rows(const std::string& table) const {
        return query_scalar(market_db_path_, "SELECT COUNT(*) FROM \"" + table + "\"");
    }

    [[nodiscard]] std::int64_t user_version() const {
        return query_scalar(market_db_path_, "PRAGMA user_version");
    }

    /// 契约 rest §2.11.4：200 `{"deleted": <int>}`——唯一键、整数、可为 0。
    static void expect_deleted(const DataBrowserDeleteResult& result, std::int64_t deleted) {
        ASSERT_EQ(result.status, DataBrowserDeleteStatus::Ok) << result.body.dump();
        ASSERT_TRUE(result.body.is_object());
        EXPECT_EQ(result.body.size(), 1U) << result.body.dump();
        ASSERT_TRUE(result.body.contains("deleted"));
        EXPECT_TRUE(result.body["deleted"].is_number_integer()) << result.body.dump();
        EXPECT_EQ(result.body["deleted"].get<std::int64_t>(), deleted);
    }

    /// 契约 rest §2.11.4 的 400 / 500 错误体：只有 error / code 两个键。
    static void expect_error(const DataBrowserDeleteResult& result,
                             DataBrowserDeleteStatus status,
                             const std::string& error,
                             const std::string& code) {
        ASSERT_EQ(result.status, status) << result.body.dump();
        ASSERT_TRUE(result.body.is_object());
        EXPECT_EQ(result.body.value("error", ""), error);
        EXPECT_EQ(result.body.value("code", ""), code);
        EXPECT_EQ(result.body.size(), 2U) << result.body.dump();
    }

    /// 契约 rest §2.11.4 的 503：`{"error","code","reason"}` 三个键，**不含 available**。
    static void expect_store_unavailable(const DataBrowserDeleteResult& result,
                                         const std::string& reason) {
        ASSERT_EQ(result.status, DataBrowserDeleteStatus::StoreUnavailable) << result.body.dump();
        ASSERT_TRUE(result.body.is_object());
        EXPECT_EQ(result.body.value("error", ""), "market db unavailable");
        EXPECT_EQ(result.body.value("code", ""), "store_unavailable");
        EXPECT_EQ(result.body.value("reason", ""), reason);
        EXPECT_EQ(result.body.size(), 3U) << result.body.dump();
        EXPECT_FALSE(result.body.contains("available"));
    }
};

// ===== 单列主键 / 复合主键（契约 rest §2.11.4：WHERE 由业务键推导） =====

TEST_F(DataBrowserDeleteTest, DeletesSingleColumnPrimaryKeyRow) {
    create_db();
    insert_instrument("inst0001");
    insert_instrument("inst0002");
    insert_instrument("inst0003");

    const DataBrowserDeleteResult result =
        execute("instruments", {{"rows", {{{"instrument_id", "inst0002"}}}}});
    expect_deleted(result, 1);
    EXPECT_EQ(count_rows("instruments"), 2);
    EXPECT_EQ(query_scalar(market_db_path_,
                           "SELECT COUNT(*) FROM instruments WHERE instrument_id = 'inst0002'"),
              0);
    // 其它行仍在（删除只命中业务键）。
    EXPECT_EQ(query_scalar(market_db_path_,
                           "SELECT COUNT(*) FROM instruments"
                           " WHERE instrument_id IN ('inst0001', 'inst0003')"),
              2);
}

TEST_F(DataBrowserDeleteTest, DeletesCompositePrimaryKeyRowOnly) {
    create_db();
    // 同一 key 两行不同 seq：只删 (key, seq=1)，seq=2 必须存活。
    insert_segment("zz_delete_test", 1);
    insert_segment("zz_delete_test", 2);

    const DataBrowserDeleteResult result =
        execute("trading_session_segments", {{"rows", {{{"key", "zz_delete_test"}, {"seq", 1}}}}});
    expect_deleted(result, 1);
    EXPECT_EQ(query_scalar(market_db_path_,
                           "SELECT COUNT(*) FROM trading_session_segments"
                           " WHERE key = 'zz_delete_test'"),
              1);
    EXPECT_EQ(query_scalar(market_db_path_,
                           "SELECT seq FROM trading_session_segments"
                           " WHERE key = 'zz_delete_test'"),
              2);
}

// ===== 单行 / 批量同一路径（契约 rest §2.11.4：行标识集合在 body） =====

TEST_F(DataBrowserDeleteTest, SingleRowIsBatchSpecialCase) {
    create_db();
    insert_instrument("inst0001");
    insert_instrument("inst0002");
    insert_instrument("inst0003");

    // rows 长度 1：同一 `execute` 路径。
    expect_deleted(execute("instruments", {{"rows", {{{"instrument_id", "inst0001"}}}}}), 1);
    // rows 长度 2：批量删除，只删命中的两行。
    expect_deleted(
        execute("instruments",
                {{"rows", {{{"instrument_id", "inst0002"}}, {{"instrument_id", "inst0003"}}}}}),
        2);
    EXPECT_EQ(count_rows("instruments"), 0);
}

TEST_F(DataBrowserDeleteTest, BatchOnlyCountsExistingRows) {
    create_db();
    insert_instrument("inst0001");
    // 一半命中一半不存在：deleted = 实际删除行数（不是 rows 长度）。
    expect_deleted(
        execute("instruments",
                {{"rows", {{{"instrument_id", "inst0001"}}, {{"instrument_id", "inst_missing"}}}}}),
        1);
    EXPECT_EQ(count_rows("instruments"), 0);
}

// ===== 0 不是错误 / 集合语义（契约 rest §2.11.4） =====

TEST_F(DataBrowserDeleteTest, DeletingAlreadyDeletedRowReturnsZero) {
    create_db();
    insert_instrument("inst0001");

    expect_deleted(execute("instruments", {{"rows", {{{"instrument_id", "inst0001"}}}}}), 1);
    // 行已被（自己或并发者）删除：再删 200 `deleted:0`，不是错误。
    expect_deleted(execute("instruments", {{"rows", {{{"instrument_id", "inst0001"}}}}}), 0);
    EXPECT_EQ(count_rows("instruments"), 0);
}

TEST_F(DataBrowserDeleteTest, DuplicateBusinessKeysInRequestCountOnce) {
    create_db();
    insert_instrument("inst0001");

    // 集合语义：同一业务键重复出现不报错，效果只发生一次。
    expect_deleted(execute("instruments", {{"rows",
                                            {{{"instrument_id", "inst0001"}},
                                             {{"instrument_id", "inst0001"}},
                                             {{"instrument_id", "inst0001"}}}}}),
                   1);
    EXPECT_EQ(count_rows("instruments"), 0);
}

// ===== 1,000 行上限（契约 rest §2.11.4） =====

TEST_F(DataBrowserDeleteTest, TooManyRowsRejectedWithoutTouchingDatabase) {
    create_db();
    insert_instrument("inst0001");
    nlohmann::json rows = nlohmann::json::array();
    for (int i = 0; i < kDataBrowserDeleteMaxRows + 1; ++i) {
        rows.push_back(nlohmann::json{{"instrument_id", "inst0001"}});
    }

    const DataBrowserDeleteResult result = execute("instruments", {{"rows", rows}});
    expect_error(result, DataBrowserDeleteStatus::TooManyRows, "too many rows, split into batches",
                 "too_many_rows");
    EXPECT_EQ(count_rows("instruments"), 1);
}

TEST_F(DataBrowserDeleteTest, TooManyRowsIsDecidedBeforeOpeningDatabase) {
    // 不建库：超限是参数错误（400），不得先等锁再回 503（契约 §2.11.4 校验顺序）。
    nlohmann::json rows = nlohmann::json::array();
    for (int i = 0; i < kDataBrowserDeleteMaxRows + 1; ++i) {
        rows.push_back(nlohmann::json{{"instrument_id", "inst0001"}});
    }
    const DataBrowserDeleteResult result = execute("instruments", {{"rows", rows}});
    expect_error(result, DataBrowserDeleteStatus::TooManyRows, "too many rows, split into batches",
                 "too_many_rows");
}

// ===== 表校验（契约 rest §2.11.4：不在注册表或 deletable=false → 400） =====

TEST_F(DataBrowserDeleteTest, UnknownTableIsInvalidTable) {
    // 不建库：表校验在读库之前（未知表 400，不是 503）。
    // `deletable=false` 分支与「不在注册表」共用同一处校验（`find_browsable_table` +
    // 注册项的 `deletable` 字段）；现注册表四张表 deletable 全为 true，故以未知表覆盖该
    // 400 语义（将来出现只读表时，这里补一个 deletable=false 的注册项级用例）。
    const DataBrowserDeleteResult result = execute("trade_orders", {{"rows", {{{"order_id", 1}}}}});
    expect_error(result, DataBrowserDeleteStatus::InvalidTable, "invalid table", "invalid_table");
}

TEST_F(DataBrowserDeleteTest, SqliteInternalTableIsInvalidTable) {
    create_db();
    // 注册表之外的库内表（如 sqlite_master）同样 400：可删表清单只来自注册表。
    expect_error(execute("sqlite_master", {{"rows", {{{"name", "x"}}}}}),
                 DataBrowserDeleteStatus::InvalidTable, "invalid table", "invalid_table");
}

// ===== rows 参数校验（契约 rest §2.11.4：400 invalid_rows） =====

TEST_F(DataBrowserDeleteTest, InvalidRowsRejectedBeforeOpeningDatabase) {
    // 不建库：rows 形态错误是参数错误（400），与行情库可用性无关。
    const std::vector<std::string> bad_bodies = {
        // body 非 JSON object
        "not json",
        "[]",
        "null",
        "1",
        // rows 缺失 / 非数组 / 空数组
        "{}",
        R"({"rows":{}})",
        R"({"rows":"x"})",
        R"({"rows":[]})",
        // 元素非 object
        R"({"rows":[1]})",
        R"({"rows":[null]})",
        R"({"rows":[[]]})",
        // 缺业务键列
        R"({"rows":[{}]})",
        R"({"rows":[{"seq":1}]})",
        // 多出非业务键列（exchange_id 是真实列但不是 instruments 的业务键）
        R"({"rows":[{"instrument_id":"a","exchange_id":"SHFE"}]})",
        // 值类型不符：text 列给 number / null / boolean / array
        R"({"rows":[{"instrument_id":1}]})",
        R"({"rows":[{"instrument_id":null}]})",
        R"({"rows":[{"instrument_id":true}]})",
        R"({"rows":[{"instrument_id":["a"]}]})",
        // 一个合法元素 + 一个非法元素 → 整批 400（不部分执行）
        R"({"rows":[{"instrument_id":"a"},{"instrument_id":1}]})",
    };
    for (const auto& body : bad_bodies) {
        const DataBrowserDeleteResult result = execute_raw("instruments", body);
        EXPECT_EQ(result.status, DataBrowserDeleteStatus::InvalidRows) << " body=" << body;
        ASSERT_TRUE(result.body.is_object()) << " body=" << body;
        EXPECT_EQ(result.body.value("error", ""), "invalid rows") << " body=" << body;
        EXPECT_EQ(result.body.value("code", ""), "invalid_rows") << " body=" << body;
        EXPECT_EQ(result.body.size(), 2U) << " body=" << body;
    }
}

TEST_F(DataBrowserDeleteTest, InvalidIntegerColumnValuesAreRejected) {
    // 复合主键的 integer 列（seq）：字符串 / 浮点 / null 都不是 JSON integer。
    const std::vector<std::string> bad_bodies = {
        R"({"rows":[{"key":"a","seq":"1"}]})",
        R"({"rows":[{"key":"a","seq":1.5}]})",
        R"({"rows":[{"key":"a","seq":null}]})",
        R"({"rows":[{"key":1,"seq":1}]})",
        R"({"rows":[{"key":"a"}]})",
    };
    for (const auto& body : bad_bodies) {
        expect_error(execute_raw("trading_session_segments", body),
                     DataBrowserDeleteStatus::InvalidRows, "invalid rows", "invalid_rows");
    }
}

TEST_F(DataBrowserDeleteTest, InvalidRowsDoesNotDeleteAnything) {
    create_db();
    insert_instrument("inst0001");
    // 合法元素与非法元素混排：整批拒绝，合法那行也不能被删（单事务原子性）。
    const DataBrowserDeleteResult result = execute_raw(
        "instruments", R"({"rows":[{"instrument_id":"inst0001"},{"instrument_id":1}]})");
    expect_error(result, DataBrowserDeleteStatus::InvalidRows, "invalid rows", "invalid_rows");
    EXPECT_EQ(count_rows("instruments"), 1);
}

// ===== 库不可用（契约 rest §2.11.4：503 + reason，不降级不建库） =====

TEST_F(DataBrowserDeleteTest, MissingDatabaseIsStoreUnavailableAndNotCreated) {
    // 不建库：删除只回 503 not_found，**不创建**行情库（ADR 0073 决策 4 的边界不变）。
    const DataBrowserDeleteResult result =
        execute("instruments", {{"rows", {{{"instrument_id", "inst0001"}}}}});
    expect_store_unavailable(result, kTdMarketReasonNotFound);
    EXPECT_FALSE(std::filesystem::exists(market_db_path_));
}

TEST_F(DataBrowserDeleteTest, EmptyPathIsNotFound) {
    // 路径为空 = 未配置行情库：直接 not_found（不打开任何文件）。
    const DataBrowserDelete empty_path_deleter([]() { return std::string{}; },
                                               kMarketDbWriteBusyTimeoutMs);
    const DataBrowserDeleteResult result = empty_path_deleter.execute(
        "instruments", R"({"rows":[{"instrument_id":"inst0001"}]})", "admin");
    expect_store_unavailable(result, kTdMarketReasonNotFound);
}

TEST_F(DataBrowserDeleteTest, SchemaMismatchIsStoreUnavailableAndDatabaseUntouched) {
    create_db();
    insert_instrument("inst0001");
    ASSERT_TRUE(dztrader::test::exec_sql(market_db_path_, "PRAGMA user_version = 99").empty());

    const DataBrowserDeleteResult result =
        execute("instruments", {{"rows", {{{"instrument_id", "inst0001"}}}}});
    expect_store_unavailable(result, kTdMarketReasonSchemaMismatch);
    // 版本不符只回 503：不改 user_version、不重建表、不删行。
    EXPECT_EQ(user_version(), 99);
    EXPECT_EQ(count_rows("instruments"), 1);
}

TEST_F(DataBrowserDeleteTest, NonSqliteFileIsStoreUnavailableOpenFailed) {
    std::ofstream(market_db_path_, std::ios::binary) << "this is not a sqlite database";
    const DataBrowserDeleteResult result =
        execute("instruments", {{"rows", {{{"instrument_id", "inst0001"}}}}});
    expect_store_unavailable(result, kTdMarketReasonOpenFailed);
}

TEST_F(DataBrowserDeleteTest, BusyWriteLockIsStoreUnavailableBusy) {
    create_db();
    insert_instrument("inst0001");
    HeldExclusiveLock lock;
    ASSERT_TRUE(lock.acquire(market_db_path_).empty());

    // 注入 50 ms 等锁档（生产 15 s）：另一写者持 EXCLUSIVE 时立即归 busy。
    const DataBrowserDeleteResult result =
        make_deleter(/*busy_timeout_ms=*/50)
            .execute("instruments", R"({"rows":[{"instrument_id":"inst0001"}]})", "admin");
    lock.release();
    expect_store_unavailable(result, kTdMarketReasonBusy);
    EXPECT_EQ(count_rows("instruments"), 1);
}

// ===== SQL 注入（业务键值只走 sqlite3_bind，不拼 SQL 文本） =====

TEST_F(DataBrowserDeleteTest, InjectionStyleKeyDeletesNothingAndTableSurvives) {
    create_db();
    insert_instrument("inst0001");
    const DataBrowserDeleteResult result =
        execute("instruments", {{"rows",
                                 {{{"instrument_id", "x'; DROP TABLE instruments; --"}},
                                  {{"instrument_id", "\" OR 1=1 --"}}}}});
    expect_deleted(result, 0);
    // 表完好、数据未变（绑定参数 + 表/列名白名单）。
    EXPECT_EQ(count_rows("instruments"), 1);
}

}  // namespace
}  // namespace dztrader::webui
