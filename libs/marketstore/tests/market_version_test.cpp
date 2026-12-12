/**
 * @file market_version_test.cpp
 * @brief `market_version_token()`：合约表内容令牌的确定性 / 敏感度 / 形状 / 只读（#820）
 *
 * 断言口径（全部只看外部可观察量）：
 * - **真实 SQLite 临时库**：`ensure_market_db()` 建真库，不 mock SQL 层；
 * - 写行一律走既有写端表示层（`bind_instrument()` + `dbschema::build_upsert_sql()`），
 *   不手写第二份列清单；
 * - 令牌每次都在**独立的只读连接**上计算（`SQLITE_OPEN_READONLY`）：本函数若试图写库 /
 *   开写事务会当场抛错，比事后对比更硬；
 * - 期望关系取自契约 rest §2.12.3 的令牌语义（内容变 → 令牌变；同内容 → 令牌同），
 *   不把被测实现的输出当 oracle。
 *
 * 契约：《帧契约：rest》§2.12.3（`preview.market_version` 不透明令牌，任何影响预览内容
 * 的合约表写入都应使它变化）/ §2.12.4（提交时原样带回，不符 = 409 preview_stale）。
 */
#include <gtest/gtest.h>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>
#include <sqlite3.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <dztrader/date_time/date.h>
#include <dztrader/dbschema/table_schema.h>
#include <dztrader/marketstore/instrument_schema.h>
#include <dztrader/marketstore/instruments.h>
#include <dztrader/marketstore/market_db.h>
#include <dztrader/marketstore/market_version.h>

#include "test_temp_dir.h"

namespace dztrader::marketstore {
namespace {

using dztrader::test::unique_temp_dir;

/// 存量行的 `gateway`（td 写入路径的实例名语义；`gateway` 也是合约表列，参与内容摘要）
constexpr std::string_view kExistingGateway = "dztd_market_version";
/// 固定 `updated_at`（epoch ms）：同一内容在不同库里必须得到同一令牌，时间戳不能漂移
constexpr std::int64_t kUpdatedAtMs = 1700000000123;

/// 一条合法期货记录（默认值 = 期货；只改关心的字段）。
InstrumentRecord make_record(std::string instrument_id) {
    InstrumentRecord record{};
    record.instrument_id = std::move(instrument_id);
    record.exchange_id = "SHFE";
    record.instrument_name = "rebar";
    record.product_class = "futures";
    record.product_id = "rb";
    record.contract_size = 10;
    record.step_size = 1;
    record.price_tick = 1;
    record.list_date = dztrader::Date{2026, 1, 19}.days_since_epoch();
    record.last_trade_date = dztrader::Date{2026, 6, 19}.days_since_epoch();
    record.updated_at = kUpdatedAtMs;
    return record;
}

/// 令牌形状：`mv1-` + 16 位小写十六进制（契约 rest §2.12.3 的「不透明字符串」具体化）。
bool is_well_shaped_token(std::string_view token) {
    constexpr std::string_view kPrefix = "mv1-";
    if (token.size() != kPrefix.size() + 16 || token.substr(0, kPrefix.size()) != kPrefix) {
        return false;
    }
    for (std::size_t i = kPrefix.size(); i < token.size(); ++i) {
        const char ch = token[i];
        const bool lower_hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        if (!lower_hex) {
            return false;
        }
    }
    return true;
}

// ============================================================================
// fixture：每个用例独立临时目录 + 真实行情库
// ============================================================================

class MarketVersionTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = unique_temp_dir("dz_market_version_test");
        std::filesystem::remove_all(dir_);
        std::filesystem::create_directories(dir_);
        path_ = dir_ / "market.db";
        (void)ensure_market_db(path_);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    [[nodiscard]] std::string market_path() const { return path_.string(); }

    /// 独立只读连接上算令牌：被测函数若写库会直接抛 SQLITE_READONLY。
    [[nodiscard]] std::string token() const {
        SQLite::Database db(market_path(), SQLITE_OPEN_READONLY);
        return market_version_token(db);
    }

    /// 任意路径（含第二个临时库）上的独立只读令牌，用于「跨库同内容」判定。
    [[nodiscard]] static std::string token_at(const std::filesystem::path& path) {
        SQLite::Database db(path.string(), SQLITE_OPEN_READONLY);
        return market_version_token(db);
    }

    /// 用既有写端表示层写入一行（真实库中已存在的合约行形态）。
    void seed_row(const InstrumentRecord& record) const {
        SQLite::Database db(market_path(), SQLITE_OPEN_READWRITE);
        SQLite::Statement stmt(db, dbschema::build_upsert_sql(instruments_schema()));
        ASSERT_TRUE(bind_instrument(stmt, record, kExistingGateway)) << record.instrument_id;
        stmt.exec();
    }

    /// 直接改库（模拟「别的写路径改了值 / 删了行」；令牌必须对内容变化敏感）。
    void exec_sql(const std::string& sql) const {
        SQLite::Database db(market_path(), SQLITE_OPEN_READWRITE);
        db.exec(sql);
    }

    [[nodiscard]] std::int64_t count_instruments() const {
        SQLite::Database db(market_path(), SQLITE_OPEN_READONLY);
        return db.execAndGet("SELECT COUNT(*) FROM instruments").getInt64();
    }

    std::filesystem::path dir_;
    std::filesystem::path path_;
};

/// 一条合法期货记录里只改 id 的批量行（性能面的库内容）。
InstrumentRecord make_bulk_record(int index) { return make_record(std::format("rb{:05d}", index)); }

// ============================================================================
// 1. 空表：稳定、非空、形状合法
// ============================================================================

TEST_F(MarketVersionTest, EmptyTableTokenIsStableNonEmptyAndWellShaped) {
    const std::string first = token();
    const std::string second = token();

    // 空表也要有稳定令牌（契约 rest §2.12.3：令牌任何时候都可计算，预览不因空库不可用）。
    EXPECT_EQ(first, second);
    EXPECT_FALSE(first.empty());
    EXPECT_TRUE(is_well_shaped_token(first)) << "token=" << first;
    // 两个不同内容的空库（两个独立文件）也必须同令牌：令牌只由内容决定。
    const std::filesystem::path other_path = dir_ / "other_empty.db";
    (void)ensure_market_db(other_path);
    EXPECT_EQ(first, token_at(other_path));
}

// ============================================================================
// 2. INSERT / UPDATE / DELETE 均改变令牌
// ============================================================================

TEST_F(MarketVersionTest, InsertChangesToken) {
    const std::string before = token();
    seed_row(make_record("rb2701"));
    const std::string after_insert = token();

    EXPECT_NE(before, after_insert);
    // 同内容在**新连接**上重算稳定（跨进程 / 重启确定的代理：连接不携带状态）。
    EXPECT_EQ(after_insert, token());
}

TEST_F(MarketVersionTest, UpdateInstrumentNameChangesToken) {
    seed_row(make_record("rb2701"));
    const std::string before = token();

    exec_sql(
        "UPDATE instruments SET instrument_name = 'hot rolled coil' "
        "WHERE instrument_id = 'rb2701'");
    const std::string after = token();

    EXPECT_NE(before, after);
    EXPECT_TRUE(is_well_shaped_token(after));
}

TEST_F(MarketVersionTest, UpdateNumericColumnChangesToken) {
    seed_row(make_record("rb2701"));
    const std::string before = token();

    // REAL 列用 SQLite 文本表示参与摘要：值的文本形态变化必须反映到令牌。
    exec_sql("UPDATE instruments SET price_tick = 0.5 WHERE instrument_id = 'rb2701'");
    EXPECT_NE(before, token());
}

TEST_F(MarketVersionTest, NullAndEmptyStringAreDistinct) {
    // `product_id` 空串经写端编码为 NULL；这里显式对比 NULL -> '' -> NULL 三种库状态。
    InstrumentRecord record = make_record("rb2701");
    record.product_id.clear();  // 写端把空串编码为 NULL
    seed_row(record);
    const std::string null_token = token();

    exec_sql("UPDATE instruments SET product_id = '' WHERE instrument_id = 'rb2701'");
    const std::string empty_token = token();
    ASSERT_NE(null_token, empty_token) << "NULL 与空串必须区分（契约 rest §2.12.3 令牌语义）";

    exec_sql("UPDATE instruments SET product_id = NULL WHERE instrument_id = 'rb2701'");
    EXPECT_EQ(token(), null_token) << "改回同一内容必须回到同一令牌";
}

TEST_F(MarketVersionTest, DeleteChangesToken) {
    seed_row(make_record("rb2701"));
    seed_row(make_record("hc2701"));
    const std::string before = token();

    exec_sql("DELETE FROM instruments WHERE instrument_id = 'rb2701'");
    const std::string after = token();

    EXPECT_NE(before, after);
    EXPECT_TRUE(is_well_shaped_token(after));
}

// ============================================================================
// 3. 同内容 -> 同令牌：与「写入顺序 / 连接 / 库文件」无关
// ============================================================================

TEST_F(MarketVersionTest, SameContentInDifferentInsertOrderHasSameToken) {
    // 库 A：rb2701 先、hc2701 后；库 B：反过来。内容相同 => 令牌必须相同。
    seed_row(make_record("rb2701"));
    seed_row(make_record("hc2701"));
    const std::string token_a = token();

    const std::filesystem::path other_path = dir_ / "reversed.db";
    (void)ensure_market_db(other_path);
    {
        SQLite::Database db(other_path.string(), SQLITE_OPEN_READWRITE);
        SQLite::Statement stmt(db, dbschema::build_upsert_sql(instruments_schema()));
        ASSERT_TRUE(bind_instrument(stmt, make_record("hc2701"), kExistingGateway));
        stmt.exec();
        stmt.reset();
        ASSERT_TRUE(bind_instrument(stmt, make_record("rb2701"), kExistingGateway));
        stmt.exec();
    }
    EXPECT_EQ(token_a, token_at(other_path));
}

TEST_F(MarketVersionTest, RepeatedCallsOnUnchangedContentAreStable) {
    seed_row(make_record("rb2701"));
    seed_row(make_record("hc2701"));
    std::vector<std::string> tokens;
    for (int i = 0; i < 3; ++i) {
        tokens.push_back(token());
    }
    EXPECT_EQ(tokens[0], tokens[1]);
    EXPECT_EQ(tokens[1], tokens[2]);
}

// ============================================================================
// 4. 30k 行量级：可用、稳定、对插入敏感（不测时长——契约只要求「百毫秒级可接受」，
//    在共享 CI 机器上写数值断言会变成 flaky；这里只钉「能算完且结果正确」）
// ============================================================================

TEST_F(MarketVersionTest, ThirtyThousandRowsTokenIsStableAndShapeValid) {
    constexpr int kRowCount = 30000;
    const std::string empty_token = token();

    {
        SQLite::Database db(market_path(), SQLITE_OPEN_READWRITE);
        SQLite::Statement stmt(db, dbschema::build_upsert_sql(instruments_schema()));
        db.exec("BEGIN IMMEDIATE");
        for (int i = 0; i < kRowCount; ++i) {
            ASSERT_TRUE(bind_instrument(stmt, make_bulk_record(i), kExistingGateway))
                << "instrument index=" << i;
            stmt.exec();
            stmt.reset();
        }
        db.exec("COMMIT");
    }
    ASSERT_EQ(count_instruments(), kRowCount);

    const std::string bulk_token = token();
    EXPECT_TRUE(is_well_shaped_token(bulk_token)) << "token=" << bulk_token;
    EXPECT_NE(empty_token, bulk_token);
    // 30k 行内容不变时重算稳定（同时覆盖「大表上不依赖连接缓存」）。
    EXPECT_EQ(bulk_token, token());
}

}  // namespace
}  // namespace dztrader::marketstore
