#include <gtest/gtest.h>

#include <SQLiteCpp/Database.h>

#include <dztrader/api.h>
#include <dztrader/db/database.h>
#include <dztrader/date_time/date.h>
#include <dztrader/error_code.h>
#include <dztrader/marketstore/instrument_import.h>
#include <dztrader/marketstore/instruments.h>
#include "td_instrument_query.h"
#include "td_schema.h"

#include <cstdint>
#include <filesystem>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "scoped_home.h"

namespace {

/// instruments 查询 SDK 接口 (dz_db_query_instruments) 测试（schema v2 / ADR 0071）。
/// 建库走 tdstore schema 平台自有声明（单源），不出现测试副本。
///
/// #645 起 `instruments` 住在行情库：合约表建在 `<DZTRADER_HOME>/db/market.db`（SDK 合约
/// 查询走句柄的**行情域**连接、按域懒打开，见 `db_database.h`）。夹具用共享 `ScopedHome`
/// 自管临时 `DZTRADER_HOME`（`docs/unit-test-standard.md` §5.4），句柄走无参入口（#648）——
/// 路径只由部署环境决定，夹具不再按路径打开库。
class DbInstrumentsTest : public ::testing::Test {
protected:
    std::unique_ptr<dztrader::test::ScopedHome> home_;
    std::string market_db_path_;
    dztrader::Database* db_ = nullptr;

    void SetUp() override {
        home_ = std::make_unique<dztrader::test::ScopedHome>("dz_test_strategy_db_instruments");
        const std::filesystem::path db_dir = home_->home() / "db";
        std::filesystem::create_directories(db_dir);
        market_db_path_ = (db_dir / "market.db").string();

        {
            auto database = dztrader::db::DatabaseBackend::open(
                dztrader::db::Config{.backend = "sqlite", .options = {{"path", market_db_path_}}},
                dztrader::db::market_schemas());
            database->migrate();
            auto session = database->session();
            // 插入序 (rb2605、rb2601) 与期望升序相反: 实现丢掉 ORDER BY instrument_id
            // 时用例必须变红。
            const std::vector<dztrader::marketstore::InstrumentRecord> records{
                make_sentinel_record("rb2605"), make_record("rb2601")};
            dztrader::strategy_api_internal::upsert_instruments(*session, records, "test_gateway");
        }

        db_ = dz_db_open();
        ASSERT_NE(nullptr, db_) << "dz_db_open failed: " << dz_errmsg();
    }

    void TearDown() override {
        if (db_ != nullptr) {
            dz_db_close(db_);
            db_ = nullptr;
        }
        home_.reset();  // 先关句柄再恢复环境（ScopedHome 析构内部先清缓存后恢复）
    }

    /// 往行情库追加合约行（生产同路径；独立连接，写完即关）
    void write_instruments(std::span<const dztrader::marketstore::InstrumentRecord> records) {
        auto database = dztrader::db::DatabaseBackend::open(
            dztrader::db::Config{.backend = "sqlite", .options = {{"path", market_db_path_}}},
            dztrader::db::market_schemas());
        auto session = database->session();
        dztrader::strategy_api_internal::upsert_instruments(*session, records, "test_gateway");
    }

    /// 全字段记录（值回读断言基准；日期为 dztrader::Date 纪元天数）。
    static dztrader::marketstore::InstrumentRecord make_record(const std::string& instrument_id) {
        dztrader::marketstore::InstrumentRecord r{};
        r.instrument_id = instrument_id;
        r.exchange_id = "SHFE";
        r.instrument_name = "螺纹钢";
        r.product_class = "futures";
        r.product_id = "rb";
        r.contract_size = 10;
        r.step_size = 1;
        r.price_tick = 0.5;
        r.list_date = dztrader::Date{2025, 1, 2}.days_since_epoch();
        r.last_trade_date = dztrader::Date{2026, 12, 31}.days_since_epoch();
        r.updated_at = 1757923200123;  // 2025-09-15T08:00:00Z
        return r;
    }

    /// 期权记录：option_type/strike/underlying 三列有值。
    static dztrader::marketstore::InstrumentRecord make_option_record(
        const std::string& instrument_id) {
        dztrader::marketstore::InstrumentRecord r = make_record(instrument_id);
        r.product_class = "option";
        r.option_type = static_cast<int32_t>(dztrader::OptionType::Call);
        r.option_strike = 4800.0;
        r.underlying_id = "SR509";
        return r;
    }

    /// 哨兵记录: `dztrader::Date` NA=0、C 类空串、非期权。
    static dztrader::marketstore::InstrumentRecord make_sentinel_record(
        const std::string& instrument_id) {
        dztrader::marketstore::InstrumentRecord r = make_record(instrument_id);
        r.instrument_name = "";
        r.product_id = "";
        r.list_date = 0;
        r.last_trade_date = 0;
        r.option_type = 0;
        r.option_strike = 0;
        r.underlying_id = "";
        return r;
    }

    /// 列名 -> 首列索引; 未找到返回列数 (越界哨兵)
    static uint32_t column_index(dztrader::ResultSet* rs, const std::string& name) {
        for (uint32_t i = 0; i < dz_resultset_column_count(rs); ++i) {
            if (name == dz_resultset_column_name(rs, i)) {
                return i;
            }
        }
        return dz_resultset_column_count(rs);
    }
};

TEST_F(DbInstrumentsTest, QueryInstrumentsAllPromisedFields) {
    dztrader::ResultSet* rs = dz_db_query_instruments(db_, nullptr, nullptr);
    ASSERT_NE(nullptr, rs) << dz_errmsg();
    ASSERT_EQ(0, dz_resultset_status(rs));
    ASSERT_EQ(14u, dz_resultset_column_count(rs));
    // 空 fields = 承诺列**声明序**（契约 instrument §7，AC 要求列序 == 声明序）：
    // 逐列钉死，任何中段顺序置换都会变红；gateway 是平台内部列，不返回。
    const char* kExpectedColumnOrder[] = {
        "instrument_id", "exchange_id",   "instrument_name", "product_class", "product_id",
        "contract_size", "step_size",     "price_tick",      "list_date",     "last_trade_date",
        "option_type",   "option_strike", "underlying_id",   "updated_at",
    };
    ASSERT_EQ(std::size(kExpectedColumnOrder), dz_resultset_column_count(rs));
    for (uint32_t i = 0; i < dz_resultset_column_count(rs); ++i) {
        EXPECT_STREQ(kExpectedColumnOrder[i], dz_resultset_column_name(rs, i)) << "column=" << i;
    }

    const auto col = [rs](const char* name) {
        const uint32_t index = column_index(rs, name);
        EXPECT_LT(index, dz_resultset_column_count(rs)) << name;
        return index;
    };
    const uint32_t instrument_id = col("instrument_id");
    const uint32_t exchange_id = col("exchange_id");
    const uint32_t instrument_name = col("instrument_name");
    const uint32_t product_class = col("product_class");
    const uint32_t product_id = col("product_id");
    const uint32_t contract_size = col("contract_size");
    const uint32_t step_size = col("step_size");
    const uint32_t price_tick = col("price_tick");
    const uint32_t list_date = col("list_date");
    const uint32_t last_trade_date = col("last_trade_date");
    const uint32_t option_type = col("option_type");
    const uint32_t option_strike = col("option_strike");
    const uint32_t underlying_id = col("underlying_id");
    const uint32_t updated_at = col("updated_at");

    // 类型映射三支: TEXT->STRING、INTEGER->INT64、REAL->FLOAT64。DB schema v2 的 instruments
    // 没有 INTEGER 列；option_type 是 TEXT（`"call"`/`"put"`），不是 INT64。
    EXPECT_EQ(static_cast<int8_t>(dztrader::ColumnType::String),
              dz_resultset_column_type(rs, instrument_id));
    EXPECT_EQ(static_cast<int8_t>(dztrader::ColumnType::String),
              dz_resultset_column_type(rs, product_class));
    EXPECT_EQ(static_cast<int8_t>(dztrader::ColumnType::String),
              dz_resultset_column_type(rs, option_type));
    EXPECT_EQ(static_cast<int8_t>(dztrader::ColumnType::Float64),
              dz_resultset_column_type(rs, contract_size));
    EXPECT_EQ(static_cast<int8_t>(dztrader::ColumnType::Float64),
              dz_resultset_column_type(rs, price_tick));

    ASSERT_TRUE(dz_resultset_next(rs));
    EXPECT_STREQ("rb2601", dz_resultset_get_string(rs, instrument_id));
    EXPECT_STREQ("SHFE", dz_resultset_get_string(rs, exchange_id));
    EXPECT_STREQ("螺纹钢", dz_resultset_get_string(rs, instrument_name));
    EXPECT_STREQ("futures", dz_resultset_get_string(rs, product_class));
    EXPECT_STREQ("rb", dz_resultset_get_string(rs, product_id));
    EXPECT_DOUBLE_EQ(10.0, dz_resultset_get_float64(rs, contract_size));
    EXPECT_DOUBLE_EQ(1.0, dz_resultset_get_float64(rs, step_size));
    EXPECT_DOUBLE_EQ(0.5, dz_resultset_get_float64(rs, price_tick));
    EXPECT_STREQ("2025-01-02", dz_resultset_get_string(rs, list_date));
    EXPECT_STREQ("2026-12-31", dz_resultset_get_string(rs, last_trade_date));
    // 期货行: option_type/strike/underlying_id 三列都是 SQL NULL，不是空串。
    EXPECT_TRUE(dz_resultset_is_null(rs, option_type));
    EXPECT_TRUE(dz_resultset_is_null(rs, option_strike));
    EXPECT_TRUE(dz_resultset_is_null(rs, underlying_id));
    EXPECT_STREQ("2025-09-15T08:00:00Z", dz_resultset_get_string(rs, updated_at));

    // 哨兵行: dztrader::Date NA -> 文本哨兵 (绝不落 1970-01-01)；C 类空串 -> NULL。
    ASSERT_TRUE(dz_resultset_next(rs));
    EXPECT_STREQ("rb2605", dz_resultset_get_string(rs, instrument_id));
    EXPECT_TRUE(dz_resultset_is_null(rs, instrument_name));
    EXPECT_TRUE(dz_resultset_is_null(rs, product_id));
    EXPECT_STREQ("1900-01-01", dz_resultset_get_string(rs, list_date));
    EXPECT_STREQ("9999-12-31", dz_resultset_get_string(rs, last_trade_date));
    EXPECT_TRUE(dz_resultset_is_null(rs, option_type));
    EXPECT_TRUE(dz_resultset_is_null(rs, option_strike));
    EXPECT_TRUE(dz_resultset_is_null(rs, underlying_id));
    EXPECT_FALSE(dz_resultset_next(rs));
    dz_resultset_close(rs);
}

TEST_F(DbInstrumentsTest, QueryInstrumentsOptionRow) {
    {
        const std::vector<dztrader::marketstore::InstrumentRecord> records{
            make_option_record("SR509C4800")};
        write_instruments(records);
    }

    dztrader::ResultSet* rs =
        dz_db_query_instruments(db_, "SR509C4800", "option_type,option_strike,underlying_id");
    ASSERT_NE(nullptr, rs) << dz_errmsg();
    ASSERT_TRUE(dz_resultset_next(rs));
    EXPECT_EQ(static_cast<int8_t>(dztrader::ColumnType::String), dz_resultset_column_type(rs, 0));
    EXPECT_STREQ("call", dz_resultset_get_string(rs, 0));
    EXPECT_DOUBLE_EQ(4800.0, dz_resultset_get_float64(rs, 1));
    EXPECT_STREQ("SR509", dz_resultset_get_string(rs, 2));
    dz_resultset_close(rs);
}

TEST_F(DbInstrumentsTest, QueryInstrumentsPutOptionType) {
    {
        dztrader::marketstore::InstrumentRecord record = make_option_record("SR509P4800");
        record.option_type = static_cast<int32_t>(dztrader::OptionType::Put);
        const std::vector<dztrader::marketstore::InstrumentRecord> records{record};
        write_instruments(records);
    }

    dztrader::ResultSet* rs = dz_db_query_instruments(db_, "SR509P4800", "option_type");
    ASSERT_NE(nullptr, rs) << dz_errmsg();
    ASSERT_TRUE(dz_resultset_next(rs));
    EXPECT_STREQ("put", dz_resultset_get_string(rs, 0));
    dz_resultset_close(rs);
}

TEST_F(DbInstrumentsTest, QueryInstrumentsProjection) {
    dztrader::ResultSet* rs = dz_db_query_instruments(db_, nullptr, "price_tick,instrument_id");
    ASSERT_NE(nullptr, rs) << dz_errmsg();
    ASSERT_EQ(2u, dz_resultset_column_count(rs));
    EXPECT_STREQ("price_tick", dz_resultset_column_name(rs, 0));
    EXPECT_STREQ("instrument_id", dz_resultset_column_name(rs, 1));

    ASSERT_TRUE(dz_resultset_next(rs));
    EXPECT_DOUBLE_EQ(0.5, dz_resultset_get_float64(rs, 0));
    EXPECT_STREQ("rb2601", dz_resultset_get_string(rs, 1));
    dz_resultset_close(rs);
}

TEST_F(DbInstrumentsTest, QueryInstrumentsUnknownField) {
    dztrader::ResultSet* rs = dz_db_query_instruments(db_, nullptr, "no_such_field");
    EXPECT_EQ(nullptr, rs);
    EXPECT_EQ(static_cast<int32_t>(dztrader::ErrorCode::InvalidParam), dz_errcode());
    EXPECT_NE(std::string::npos, std::string(dz_errmsg()).find("no_such_field"));
}

TEST_F(DbInstrumentsTest, QueryInstrumentsDuplicateField) {
    // 逗号后空格一并覆盖 parse_fields 的 trim 行为
    dztrader::ResultSet* rs = dz_db_query_instruments(db_, nullptr, "price_tick, price_tick");
    EXPECT_EQ(nullptr, rs);
    EXPECT_EQ(static_cast<int32_t>(dztrader::ErrorCode::InvalidParam), dz_errcode());
    EXPECT_NE(std::string::npos, std::string(dz_errmsg()).find("price_tick"));
}

TEST_F(DbInstrumentsTest, QueryInstrumentsRemovedFieldsRejected) {
    // 契约 instrument §8：v2 删除的 14 列 + 6 个改名列的旧名不可查询；`gateway` 平台内部列
    // 也不在承诺面（ADR 0071 决策 1）。
    for (const char* field : {"symbol",
                              "name",
                              "product_code",
                              "settle_cycle",
                              "settlement_method",
                              "is_inverse",
                              "currency",
                              "base_asset",
                              "min_limit_order_volume",
                              "max_limit_order_volume",
                              "volume_multiple",
                              "volume_step",
                              "listed_date",
                              "delisted_date",
                              "min_market_order_volume",
                              "max_market_order_volume",
                              "option_exercise_style",
                              "option_series",
                              "underlying_multiple",
                              "update_day",
                              "gateway"}) {
        dztrader::ResultSet* rs = dz_db_query_instruments(db_, nullptr, field);
        EXPECT_EQ(nullptr, rs) << field;
        EXPECT_EQ(static_cast<int32_t>(dztrader::ErrorCode::InvalidParam), dz_errcode()) << field;
        EXPECT_NE(std::string::npos, std::string(dz_errmsg()).find(field)) << field;
    }
}

TEST_F(DbInstrumentsTest, QueryInstrumentsFilterById) {
    dztrader::ResultSet* rs = dz_db_query_instruments(db_, "rb2601", nullptr);
    ASSERT_NE(nullptr, rs) << dz_errmsg();
    ASSERT_EQ(0, dz_resultset_status(rs));
    ASSERT_TRUE(dz_resultset_next(rs));
    EXPECT_STREQ("rb2601", dz_resultset_get_string(rs, 0));
    EXPECT_FALSE(dz_resultset_next(rs));
    dz_resultset_close(rs);
}

// 契约 instrument §7: 无匹配行 = 空结果集 (非错误), 列元信息仍按请求顺序/类型填充。
TEST_F(DbInstrumentsTest, QueryInstrumentsFilterByIdNoMatch) {
    dztrader::ResultSet* rs = dz_db_query_instruments(db_, "rb9999", "price_tick,instrument_id");
    ASSERT_NE(nullptr, rs) << dz_errmsg();
    EXPECT_EQ(0, dz_resultset_status(rs));
    ASSERT_EQ(2u, dz_resultset_column_count(rs));
    EXPECT_STREQ("price_tick", dz_resultset_column_name(rs, 0));
    EXPECT_STREQ("instrument_id", dz_resultset_column_name(rs, 1));
    EXPECT_EQ(static_cast<int8_t>(dztrader::ColumnType::Float64), dz_resultset_column_type(rs, 0));
    EXPECT_EQ(static_cast<int8_t>(dztrader::ColumnType::String), dz_resultset_column_type(rs, 1));
    EXPECT_FALSE(dz_resultset_next(rs));
    dz_resultset_close(rs);
}

TEST_F(DbInstrumentsTest, QueryInstrumentsEmptyFilterAllSorted) {
    // 空串 instrument_id/fields 等价 NULL: 全量、全部承诺列
    dztrader::ResultSet* rs = dz_db_query_instruments(db_, "", "");
    ASSERT_NE(nullptr, rs) << dz_errmsg();
    ASSERT_EQ(14u, dz_resultset_column_count(rs));
    EXPECT_STREQ("instrument_id", dz_resultset_column_name(rs, 0));
    EXPECT_STREQ("updated_at", dz_resultset_column_name(rs, 13));
    ASSERT_TRUE(dz_resultset_next(rs));
    EXPECT_STREQ("rb2601", dz_resultset_get_string(rs, 0));
    ASSERT_TRUE(dz_resultset_next(rs));
    EXPECT_STREQ("rb2605", dz_resultset_get_string(rs, 0));
    EXPECT_FALSE(dz_resultset_next(rs));
    dz_resultset_close(rs);
}

TEST_F(DbInstrumentsTest, QueryInstrumentsCommaOnlyFieldsReturnsAll) {
    // 只有分隔符: 空段逐项跳过, 解析结果为空 -> 与 NULL/"" 等价, 返回全部 14 列
    dztrader::ResultSet* rs = dz_db_query_instruments(db_, nullptr, ",");
    ASSERT_NE(nullptr, rs) << dz_errmsg();
    ASSERT_EQ(0, dz_resultset_status(rs));
    ASSERT_EQ(14u, dz_resultset_column_count(rs));
    EXPECT_STREQ("instrument_id", dz_resultset_column_name(rs, 0));
    ASSERT_TRUE(dz_resultset_next(rs));
    EXPECT_STREQ("rb2601", dz_resultset_get_string(rs, 0));
    dz_resultset_close(rs);
}

/// AC（#645）：合约表已迁行情库 —— 行情库缺失时查询明确失败（NULL + DB_OPEN_FAILED），
/// 不得返回「看起来正常的空结果」。失败只归因行情库：无参句柄本身不依赖任何库。
TEST_F(DbInstrumentsTest, QueryInstrumentsFailsWhenMarketDbMissing) {
    std::error_code ec;
    std::filesystem::remove(market_db_path_, ec);
    ASSERT_EQ(ec.value(), 0) << ec.message();

    dztrader::ResultSet* rs = dz_db_query_instruments(db_, "rb2601", nullptr);
    EXPECT_EQ(nullptr, rs) << "a missing market db must not masquerade as an empty result";
    EXPECT_EQ(static_cast<int32_t>(dztrader::ErrorCode::DbOpenFailed), dz_errcode());
}

/// AC（#645 的既有约定）：句柄为 NULL 是参数错误，不是数据源不可用。
TEST_F(DbInstrumentsTest, QueryInstrumentsNullHandleIsInvalidParam) {
    dztrader::ResultSet* rs = dz_db_query_instruments(nullptr, "rb2601", nullptr);
    EXPECT_EQ(nullptr, rs);
    EXPECT_EQ(static_cast<int32_t>(dztrader::ErrorCode::InvalidParam), dz_errcode());
}

/// AC（#856）：证券行经第三方导入路径落库（`product_id` 正常排除为 NULL）后，读端仍能按
/// `instrument_id` 查到该行——契约 instrument §5.2 允许证券行的 `product_id` 为空。
TEST_F(DbInstrumentsTest, QueryInstrumentsFindsImportedSecurityRowWithNullProductId) {
    dztrader::marketstore::InstrumentRecord record{};
    record.instrument_id = "600000.SSE";
    record.exchange_id = "SSE";
    record.instrument_name = "pudong development bank";
    record.product_class = "equity";
    record.product_id.clear();  // 证券品类正常排除：导入层必须写 NULL
    record.contract_size = 1;
    record.step_size = 1;
    record.price_tick = 0.01;
    record.list_date = dztrader::Date{1999, 11, 10}.days_since_epoch();
    record.last_trade_date = dztrader::Date{2026, 12, 31}.days_since_epoch();
    record.updated_at = 1757923200123;
    const std::vector<dztrader::marketstore::InstrumentRecord> batch{record};

    {
        SQLite::Database market(market_db_path_, SQLite::OPEN_READWRITE);
        const dztrader::marketstore::InstrumentImportSummary summary =
            dztrader::marketstore::apply_instrument_import(
                market, batch, dztrader::marketstore::InstrumentImportMode::FillGaps, "dzdp_gm",
                dztrader::marketstore::instrument_import_today_days());
        ASSERT_EQ(summary.counts.insert, 1);
        ASSERT_EQ(summary.counts.reject, 0);
    }

    dztrader::ResultSet* rs = dz_db_query_instruments(
        db_, "600000.SSE", "instrument_id,exchange_id,product_class,product_id");
    ASSERT_NE(nullptr, rs) << dz_errmsg();
    ASSERT_TRUE(dz_resultset_next(rs));
    EXPECT_STREQ("600000.SSE", dz_resultset_get_string(rs, 0));
    EXPECT_STREQ("SSE", dz_resultset_get_string(rs, 1));
    EXPECT_STREQ("equity", dz_resultset_get_string(rs, 2));
    EXPECT_TRUE(dz_resultset_is_null(rs, 3));
    EXPECT_FALSE(dz_resultset_next(rs));
    dz_resultset_close(rs);
}

}  // namespace
