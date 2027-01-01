#include <gtest/gtest.h>

#include <dztrader/core/exception.h>
#include <dztrader/db/database.h>
#include <dztrader/date_time/date.h>
#include <dztrader/marketstore/instruments.h>
#include "td_instrument_query.h"
#include "td_schema.h"

#include <filesystem>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include "test_temp_dir.h"

namespace dztrader::strategy_api_internal {
namespace {

class TdInstrumentQueryTest : public ::testing::Test {
protected:
    void SetUp() override {
        path_ = dztrader::test::unique_temp_path("dz_td_store", "db");
        // #645 起 `instruments` 住在行情库（trade.db 现为六张账户交易表，#739 加结算单、
        // #933 加转账流水）：本用例只测 SDK 私有 DB 层的编解码/投影，直接按行情域白名单
        // 建库；行情库路径由部署环境决定属 `db` 层测试之外（C API 侧见 `db_instruments_test`）。
        database_ = dztrader::db::DatabaseBackend::open(
            dztrader::db::Config{.backend = "sqlite", .options = {{"path", path_.string()}}},
            dztrader::db::market_schemas());
        database_->migrate();
        session_ = database_->session();
    }
    void TearDown() override {
        session_.reset();
        database_.reset();
        std::filesystem::remove(path_);
        std::filesystem::remove(path_.string() + "-wal");
        std::filesystem::remove(path_.string() + "-shm");
    }
    std::filesystem::path path_;
    std::unique_ptr<dztrader::db::DatabaseBackend> database_;
    std::unique_ptr<dztrader::db::Session> session_;
};

/// `db::Row` 的 NULL 表示 = `std::monostate`（`Row` 没有 is_null 便捷方法）。
bool row_value_is_null(const dztrader::db::Row& row, std::size_t index) {
    return std::holds_alternative<std::monostate>(row.values()[index]);
}

TEST_F(TdInstrumentQueryTest, UpsertInstrumentIsIdempotentAndQueryable) {
    marketstore::InstrumentRecord r{};
    r.instrument_id = "cu2601";
    r.exchange_id = "SHFE";
    r.instrument_name = "沪铜2601";
    r.product_class = "futures";
    r.product_id = "cu";
    r.contract_size = 5.0;
    r.step_size = 1.0;
    r.price_tick = 10.0;
    r.list_date = dztrader::Date{2025, 1, 2}.days_since_epoch();
    r.last_trade_date = dztrader::Date{2026, 12, 31}.days_since_epoch();
    r.updated_at = 1757923200000;  // 2025-09-15T08:00:00Z
    const marketstore::InstrumentRecord first = r;
    strategy_api_internal::upsert_instruments(
        *session_, std::span<const marketstore::InstrumentRecord>(&first, 1), "test_gateway");
    r.updated_at = 1757923201000;  // 2025-09-15T08:00:01Z
    const marketstore::InstrumentRecord second = r;
    strategy_api_internal::upsert_instruments(
        *session_, std::span<const marketstore::InstrumentRecord>(&second, 1), "test_gateway");

    // 空投影 = schema 全列（15，含平台内部列 `gateway`；C API 的承诺列投影是 14，见
    // db_instruments_test）。
    const auto result = strategy_api_internal::query_instruments(*session_, "cu2601", {});
    ASSERT_EQ(result.size(), 1u);
    ASSERT_EQ(result.columns().size(), 15u);
    EXPECT_EQ(result.columns()[0].name, "instrument_id");
    EXPECT_EQ(result.columns()[14].name, "gateway");
    EXPECT_EQ(result.rows()[0].get<std::string>(13), "2025-09-15T08:00:01Z");  // updated_at 推进
    EXPECT_EQ(result.rows()[0].get<std::string>(14), "test_gateway");
}

TEST_F(TdInstrumentQueryTest, QueryInstrumentsProjectionFollowsRequest) {
    marketstore::InstrumentRecord r{};
    r.instrument_id = "cu2601";
    r.exchange_id = "SHFE";
    r.product_class = "futures";
    r.contract_size = 5.0;
    r.step_size = 1.0;
    r.price_tick = 10.0;
    r.list_date = dztrader::Date{2025, 1, 2}.days_since_epoch();
    r.last_trade_date = dztrader::Date{2026, 12, 31}.days_since_epoch();
    r.updated_at = 1757923200000;
    const marketstore::InstrumentRecord record = r;
    strategy_api_internal::upsert_instruments(
        *session_, std::span<const marketstore::InstrumentRecord>(&record, 1), "test_gateway");

    const std::vector<std::string> fields = {"price_tick", "instrument_id"};
    const auto result = strategy_api_internal::query_instruments(*session_, "", fields);
    ASSERT_EQ(result.columns().size(), 2u);
    EXPECT_EQ(result.columns()[0].name, "price_tick");
    EXPECT_EQ(result.columns()[1].name, "instrument_id");
    ASSERT_EQ(result.size(), 1u);
    EXPECT_DOUBLE_EQ(result.rows()[0].get<double>(0), 10.0);
    EXPECT_EQ(result.rows()[0].get<std::string>(1), "cu2601");
}

TEST_F(TdInstrumentQueryTest, QueryInstrumentsEmptyResultKeepsColumnMeta) {
    const std::vector<std::string> fields = {"price_tick", "instrument_id"};
    const auto result = strategy_api_internal::query_instruments(*session_, "", fields);
    ASSERT_EQ(result.columns().size(), 2u);
    EXPECT_EQ(result.columns()[0].name, "price_tick");
    EXPECT_EQ(result.columns()[0].type, dztrader::db::ValueType::Float64);
    EXPECT_EQ(result.columns()[1].name, "instrument_id");
    EXPECT_EQ(result.columns()[1].type, dztrader::db::ValueType::String);
    EXPECT_TRUE(result.rows().empty());
}

TEST_F(TdInstrumentQueryTest, QueryInstrumentsUnknownFieldThrows) {
    const std::vector<std::string> fields = {"nope"};
    try {
        (void)strategy_api_internal::query_instruments(*session_, "", fields);
        FAIL() << "query_instruments should reject unknown field";
    } catch (const dztrader::Exception& e) {
        EXPECT_EQ(e.code(), dztrader::ErrorCode::InvalidParam);
        EXPECT_NE(std::string(e.what()).find("nope"), std::string::npos) << "error=" << e.what();
    }
}

TEST_F(TdInstrumentQueryTest, QueryInstrumentsDuplicateFieldThrows) {
    const std::vector<std::string> fields = {"price_tick", "price_tick"};
    try {
        (void)strategy_api_internal::query_instruments(*session_, "", fields);
        FAIL() << "query_instruments should reject duplicate field";
    } catch (const dztrader::Exception& e) {
        EXPECT_EQ(e.code(), dztrader::ErrorCode::InvalidParam);
        EXPECT_NE(std::string(e.what()).find("price_tick"), std::string::npos)
            << "error=" << e.what();
    }
}

TEST_F(TdInstrumentQueryTest, ToValueCharUsesCharacterCode) {
    EXPECT_EQ(std::get<int64_t>(strategy_api_internal::to_value('B')), 66);
    EXPECT_EQ(std::get<int64_t>(strategy_api_internal::to_value(static_cast<char>(0xFF))), 255);
}

/// 位置编码锁定：`make_instrument_row` 必须按 schema 声明序产出 15 个值（契约 instrument
/// §4 的列序），并且表示层转换（日期文本、option_type 文本、C 类 NULL、updated_at ISO）
/// 逐列可见。期望值来自契约，不是从实现里抄的。
TEST_F(TdInstrumentQueryTest, MakeInstrumentRowMatchesSchemaOrder) {
    marketstore::InstrumentRecord r{};
    r.instrument_id = "cu2601";
    r.exchange_id = "SHFE";
    r.instrument_name = "沪铜2601";
    r.product_class = "futures";
    r.product_id = "cu";
    r.contract_size = 5.0;
    r.step_size = 1.0;
    r.price_tick = 10.0;
    r.list_date = dztrader::Date{2025, 1, 2}.days_since_epoch();
    r.last_trade_date = dztrader::Date{2026, 12, 31}.days_since_epoch();
    r.option_type = 0;             // 非期权
    r.updated_at = 1757923200123;  // 2025-09-15T08:00:00Z

    const auto row = strategy_api_internal::make_instrument_row(r, "test_gateway");
    ASSERT_EQ(row.size(), 15u);
    EXPECT_EQ(row.get<std::string>(0), "cu2601");
    EXPECT_EQ(row.get<std::string>(1), "SHFE");
    EXPECT_EQ(row.get<std::string>(2), "沪铜2601");
    EXPECT_EQ(row.get<std::string>(3), "futures");
    EXPECT_EQ(row.get<std::string>(4), "cu");
    EXPECT_DOUBLE_EQ(row.get<double>(5), 5.0);
    EXPECT_DOUBLE_EQ(row.get<double>(6), 1.0);
    EXPECT_DOUBLE_EQ(row.get<double>(7), 10.0);
    EXPECT_EQ(row.get<std::string>(8), "2025-01-02");
    EXPECT_EQ(row.get<std::string>(9), "2026-12-31");
    EXPECT_TRUE(row_value_is_null(row, 10)) << "non-option row: option_type must be NULL";
    EXPECT_TRUE(row_value_is_null(row, 11)) << "non-option row: option_strike must be NULL";
    EXPECT_TRUE(row_value_is_null(row, 12)) << "non-option row: underlying_id must be NULL";
    EXPECT_EQ(row.get<std::string>(13), "2025-09-15T08:00:00Z");
    EXPECT_EQ(row.get<std::string>(14), "test_gateway");
}

/// 期权行的三列 + 哨兵日期（dztrader::Date NA -> 文本哨兵，不落 1970-01-01）。
TEST_F(TdInstrumentQueryTest, MakeInstrumentRowOptionAndDateSentinels) {
    marketstore::InstrumentRecord r{};
    r.instrument_id = "SR509C4800";
    r.exchange_id = "CZCE";
    r.product_class = "option";
    r.contract_size = 10.0;
    r.step_size = 1.0;
    r.price_tick = 0.2;
    r.list_date = 0;        // dztrader::Date NA
    r.last_trade_date = 0;  // dztrader::Date NA
    r.option_type = static_cast<int32_t>(dztrader::OptionType::Put);
    r.option_strike = 4800.0;
    r.underlying_id = "SR509";
    r.updated_at = 1757923200123;

    const auto row = strategy_api_internal::make_instrument_row(r, "test_gateway");
    EXPECT_EQ(row.get<std::string>(8), "1900-01-01");
    EXPECT_EQ(row.get<std::string>(9), "9999-12-31");
    EXPECT_EQ(row.get<std::string>(10), "put");
    EXPECT_DOUBLE_EQ(row.get<double>(11), 4800.0);
    EXPECT_EQ(row.get<std::string>(12), "SR509");
}

}  // namespace
}  // namespace dztrader::strategy_api_internal
