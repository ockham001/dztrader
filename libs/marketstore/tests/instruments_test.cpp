/**
 * @file instruments_test.cpp
 * @brief `instruments` 合约字典：表声明、真实库形态、写端契约校验与行绑定（#646 迁入本层）
 *
 * 断言分三层（都只看外部可观察量）：
 * - **声明 → 建库形态**：`ensure_market_db` 建出的表与 4 个索引必须与声明逐列/逐索引一致；
 * - **拒绝原因逐条一致**：契约 instrument §4.1/§9 的每个拒绝短码与检查优先级（#646 AC）；
 * - **表示层编码**：A/B/C 三类字段落到库里的值（哨兵、NULL、文本枚举、UTC ISO8601）。
 *
 * 用例随声明从 `libs/tdstore/tests/schema_catalog_test.cpp`（声明结构）与
 * `apps/ctp/tests/td_persist_writer_test.cpp`（bind 接缝）迁入本层：归属变了，断言口径不变。
 */
#include <gtest/gtest.h>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <dztrader/types.h>
#include <dztrader/date_time/date.h>
#include <dztrader/dbschema/table_schema.h>
#include <dztrader/marketstore/instrument_schema.h>
#include <dztrader/marketstore/instruments.h>
#include <dztrader/marketstore/market_db.h>

#include "sqlite_schema_probe.h"
#include "test_temp_dir.h"

namespace dztrader::marketstore {
namespace {

// 真库 schema 形态的只读探针（与交易存储层 schema 用例共用的唯一实现）
using dztrader::test::index_columns;
using dztrader::test::index_names;
using dztrader::test::primary_key_columns;
using dztrader::test::table_column_info;
using dztrader::test::table_columns;
using ColumnInfo = dztrader::test::ColumnInfo;

std::vector<std::string> business_key_names(const dbschema::TableSchema& table) {
    std::vector<std::string> names;
    for (const std::string_view column : dbschema::business_key_columns(table)) {
        names.emplace_back(column);
    }
    return names;
}

/// 一条合法记录（默认值 = 期货；只改关心的字段）。各用例共用，避免每处重抄 14 个字段。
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
    record.updated_at = 1700000000123;  // 2023-11-14T22:13:20Z
    return record;
}

// ============================================================================
// 声明 → 建库形态
// ============================================================================

class InstrumentsTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_instruments_test");
        std::filesystem::remove_all(dir_);
        std::filesystem::create_directories(dir_);
        path_ = dir_ / "market.db";
        // 用真实建库门面建库：断言的是「声明 -> DDL -> 物理库」这条链，而不是另抄一份 DDL。
        (void)ensure_market_db(path_);
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    [[nodiscard]] int64_t query_int(const std::string& sql) const {
        SQLite::Database db(path_.string(), SQLite::OPEN_READONLY);
        return db.execAndGet(sql).getInt64();
    }

    [[nodiscard]] std::string query_text(const std::string& sql) const {
        SQLite::Database db(path_.string(), SQLite::OPEN_READONLY);
        return db.execAndGet(sql).getString();
    }

    std::filesystem::path dir_;
    std::filesystem::path path_;
};

TEST_F(InstrumentsTest, DeclaredColumnsMatchCreatedTable) {
    // 契约 instrument §4（schema v2 / ADR 0071）：15 列、列序即声明序。
    const std::vector<std::string> expected = {
        "instrument_id", "exchange_id",   "instrument_name", "product_class", "product_id",
        "contract_size", "step_size",     "price_tick",      "list_date",     "last_trade_date",
        "option_type",   "option_strike", "underlying_id",   "updated_at",    "gateway"};
    EXPECT_EQ(table_columns(path_, "instruments"), expected);

    struct ExpectedColumn {
        std::string_view name;
        std::string_view type;
        bool not_null;
    };
    const ExpectedColumn kExpected[] = {
        {"instrument_id", "TEXT", true},    {"exchange_id", "TEXT", true},
        {"instrument_name", "TEXT", false}, {"product_class", "TEXT", true},
        {"product_id", "TEXT", false},      {"contract_size", "REAL", true},
        {"step_size", "REAL", true},        {"price_tick", "REAL", true},
        {"list_date", "TEXT", true},        {"last_trade_date", "TEXT", true},
        {"option_type", "TEXT", false},     {"option_strike", "REAL", false},
        {"underlying_id", "TEXT", false},   {"updated_at", "TEXT", true},
        {"gateway", "TEXT", true},
    };
    const std::vector<ColumnInfo> columns = table_column_info(path_, "instruments");
    ASSERT_EQ(columns.size(), std::size(kExpected));
    for (std::size_t i = 0; i < std::size(kExpected); ++i) {
        SCOPED_TRACE(kExpected[i].name);
        EXPECT_EQ(columns[i].name, kExpected[i].name);
        EXPECT_EQ(columns[i].type, kExpected[i].type);
        EXPECT_EQ(columns[i].not_null, kExpected[i].not_null);
    }

    // instrument_id 是单列主键（SQLite 的 TEXT PK 默认允许 NULL，DDL 必须显式 NOT NULL）
    EXPECT_EQ(primary_key_columns(path_, "instruments"),
              (std::vector<std::string>{"instrument_id"}));

    // updated_at 的 DEFAULT 是 UTC ISO8601（手工插入不写该列时的兜底，契约 §4）。
    const auto updated_at =
        std::find_if(columns.begin(), columns.end(),
                     [](const ColumnInfo& column) { return column.name == "updated_at"; });
    ASSERT_NE(updated_at, columns.end());
    EXPECT_NE(updated_at->default_sql.find("strftime"), std::string::npos)
        << "default: " << updated_at->default_sql;
    EXPECT_NE(updated_at->default_sql.find("%Y-%m-%dT%H:%M:%SZ"), std::string::npos)
        << "default: " << updated_at->default_sql;
}

TEST_F(InstrumentsTest, RemovedLegacyColumnsAbsent) {
    // 契约 instrument §8：v2 删除 14 列；6 个改名列的旧名同样不得残留。
    const std::vector<std::string> columns = table_columns(path_, "instruments");
    const char* dropped[] = {
        "symbol",
        "settle_cycle",
        "settlement_method",
        "is_inverse",
        "currency",
        "base_asset",
        "min_limit_order_volume",
        "max_limit_order_volume",
        "option_exercise_style",
        "option_series",
        "update_day",
        "min_market_order_volume",
        "max_market_order_volume",
        "underlying_multiple",
        // 改名前的旧列名
        "name",
        "product_code",
        "volume_multiple",
        "volume_step",
        "listed_date",
        "delisted_date",
    };
    for (const char* column : dropped) {
        EXPECT_EQ(std::find(columns.begin(), columns.end(), column), columns.end())
            << "legacy column still present: instruments." << column;
    }
}

TEST_F(InstrumentsTest, IndexesDeclaredPerSpec) {
    // 契约 instrument §7：4 个查询维度各一个索引；exchange_id 选择性太低不建索引。
    EXPECT_EQ(
        index_names(path_, "instruments"),
        (std::set<std::string>{"idx_instruments_list_date", "idx_instruments_product_id",
                               "idx_instruments_underlying_id", "idx_instruments_product_class"}));
    EXPECT_EQ(index_columns(path_, "idx_instruments_list_date"),
              (std::vector<std::string>{"list_date"}));
    EXPECT_EQ(index_columns(path_, "idx_instruments_product_id"),
              (std::vector<std::string>{"product_id"}));
    EXPECT_EQ(index_columns(path_, "idx_instruments_underlying_id"),
              (std::vector<std::string>{"underlying_id"}));
    EXPECT_EQ(index_columns(path_, "idx_instruments_product_class"),
              (std::vector<std::string>{"product_class"}));

    // 逐索引断言：没有任何索引以 exchange_id 开头/包含它（AC：exchange_id 无索引）
    for (const char* index : {"idx_instruments_list_date", "idx_instruments_product_id",
                              "idx_instruments_underlying_id", "idx_instruments_product_class"}) {
        const std::vector<std::string> keyed = index_columns(path_, index);
        EXPECT_EQ(std::find(keyed.begin(), keyed.end(), "exchange_id"), keyed.end())
            << "exchange_id must not be indexed: " << index;
    }
}

TEST_F(InstrumentsTest, TradableWindowQueryUsesListDateIndex) {
    // 契约 instrument §7 的「某天可交易」查询形态：`list_date <= :d AND last_trade_date >= :d`。
    // AC（#626）：EXPLAIN QUERY PLAN 必须显示 SEARCH（走索引），不是全表 SCAN。
    SQLite::Database db(path_.string(), SQLite::OPEN_READONLY);
    SQLite::Statement plan(db,
                           "EXPLAIN QUERY PLAN SELECT instrument_id FROM instruments "
                           "WHERE list_date <= '2026-12-05' AND last_trade_date >= '2026-12-05'");
    std::string details;
    while (plan.executeStep()) {
        details += plan.getColumn(3).getString();
        details += '\n';
    }
    EXPECT_NE(details.find("SEARCH"), std::string::npos) << details;
    EXPECT_NE(details.find("idx_instruments_list_date"), std::string::npos) << details;
}

// 平台内部列（`gateway`）必须声明在表尾：`strategy_visible_columns()` 以「可见列是声明序的
// 一段前缀」实现（span 直接指向声明本身，不复制），夹在中间的内部列会抛异常。
// 这条把「策略可见列」与声明序绑死（ADR 0044 决策 2/4）。
TEST_F(InstrumentsTest, PlatformInternalColumnIsDeclaredLast) {
    const dbschema::TableSchema& declared = instruments_schema();
    ASSERT_EQ(declared.columns.size(), 15u);
    EXPECT_TRUE(declared.columns.back().platform_internal) << declared.columns.back().name;
    EXPECT_EQ(std::string(declared.columns.back().name), "gateway");

    const std::span<const dbschema::ColumnSchema> visible =
        dbschema::strategy_visible_columns(declared);
    EXPECT_EQ(visible.size(), 14u);
    for (const dbschema::ColumnSchema& column : visible) {
        EXPECT_FALSE(column.platform_internal) << column.name;
    }
}

TEST_F(InstrumentsTest, BusinessKeyIsInstrumentId) {
    EXPECT_EQ(business_key_names(instruments_schema()),
              (std::vector<std::string>{"instrument_id"}));
    // 业务键必须与真库强制的唯一键同序（生成 SQL 的冲突目标与约束是同一份声明）
    EXPECT_EQ(primary_key_columns(path_, "instruments"),
              (std::vector<std::string>{"instrument_id"}));
}

// ============================================================================
// 写端契约校验：拒绝原因逐条一致（契约 instrument §4.1 A 类 + §9；#646 AC）
// ============================================================================

TEST_F(InstrumentsTest, RejectionReasonReturnsNullForValidRow) {
    EXPECT_EQ(instrument_rejection_reason(make_record("rb2701"), "dztd_test"), nullptr);
}

TEST_F(InstrumentsTest, ProductClassDictionaryIncludesRepoForTreasuryRepo) {
    // 契约 instrument §6：字典 18 值，`repo` 承载国债逆回购（**不是** `bond`）。写端取值域
    // 以本清单为准；C++ `dztrader::ProductClass` 保持 16 值，不要求扩公开 C API 枚举（ADR 0071
    // 决策 4 的 Amend 已登记 #844 的这次新增）。
    EXPECT_EQ(std::size(kInstrumentProductClasses), 18U);
    EXPECT_TRUE(is_known_product_class("repo"));
    EXPECT_TRUE(is_known_product_class("cb"));
    EXPECT_TRUE(is_known_product_class("equity"));
    EXPECT_FALSE(is_known_product_class("lof"));  // LOF 落 `fund`，不是字典值

    // 逆回购行是合法写端取值：同一行除品类（与证券行正常排除的 product_id）外都合法。
    InstrumentRecord record = make_record("204001.SSE");
    record.exchange_id = "SSE";
    record.product_class = "repo";
    record.product_id.clear();  // 契约 §5.2：证券品类写 NULL（应用层规则，归 #856）
    record.contract_size = 1;
    record.price_tick = 0.005;
    EXPECT_EQ(instrument_rejection_reason(record, "dzdp_gm"), nullptr);
}

TEST_F(InstrumentsTest, RejectionReasonsMatchContractCodes) {
    struct Case {
        const char* expected;
        InstrumentRecord record;
        std::string gateway = "dztd_test";
    };
    auto reject = [](std::string instrument_id, std::string exchange_id, std::string product_class,
                     double contract_size, double step_size, double price_tick) {
        InstrumentRecord record = make_record(std::move(instrument_id));
        record.exchange_id = std::move(exchange_id);
        record.product_class = std::move(product_class);
        record.contract_size = contract_size;
        record.step_size = step_size;
        record.price_tick = price_tick;
        return record;
    };

    std::vector<Case> cases;
    cases.push_back({"empty_instrument_id", reject("", "SHFE", "futures", 10, 1, 1)});
    cases.push_back(
        {"instrument_id_too_long", reject(std::string(88, 'A'), "SHFE", "futures", 10, 1, 1)});
    cases.push_back({"empty_exchange_id", reject("rb2701", "", "futures", 10, 1, 1)});
    cases.push_back({"empty_product_class", reject("rb2701", "SHFE", "", 10, 1, 1)});
    cases.push_back(
        {"product_class_outside_dictionary", reject("rb2701", "SHFE", "futuresx", 10, 1, 1)});
    cases.push_back({"invalid_contract_size", reject("rb2701", "SHFE", "futures", 0, 1, 1)});
    cases.push_back({"invalid_step_size", reject("rb2701", "SHFE", "futures", 10, 0, 1)});
    cases.push_back({"invalid_price_tick", reject("rb2701", "SHFE", "futures", 10, 1, 0)});
    {
        InstrumentRecord record = make_record("bad_option_type");
        record.product_class = "option";
        record.option_type = 5;  // 既非 0（非期权）也非 CALL/PUT
        cases.push_back({"invalid_option_type", std::move(record)});
    }
    {
        InstrumentRecord record = make_record("no_updated_at");
        record.updated_at = 0;
        cases.push_back({"invalid_updated_at", std::move(record)});
    }
    {
        Case empty_gateway{"empty_gateway", make_record("rb2701")};
        empty_gateway.gateway.clear();
        cases.push_back(std::move(empty_gateway));
    }
    // 身份守卫（ADR 0071 决策 2）：国内期货所不得带后缀、非国内期货所必须带后缀。
    cases.push_back({"namespace_mismatch_cn_futures_has_suffix",
                     reject("rb2701.extra", "SHFE", "futures", 10, 1, 1)});
    cases.push_back({"namespace_mismatch_non_cn_futures_no_suffix",
                     reject("600547", "SSE", "equity", 1, 1, 0.01)});

    for (const Case& one : cases) {
        const char* reason = instrument_rejection_reason(one.record, one.gateway);
        ASSERT_NE(reason, nullptr) << one.expected;
        EXPECT_STREQ(reason, one.expected) << one.record.instrument_id;
    }
}

/// 检查顺序即优先级：一行同时踩多条时，先命中哪条就报哪条（迁入前后逐条一致）。
TEST_F(InstrumentsTest, RejectionReasonPriorityIsStable) {
    // 空 instrument_id 优先于其余一切
    InstrumentRecord record = make_record("");
    record.exchange_id.clear();
    record.contract_size = 0;
    EXPECT_STREQ(instrument_rejection_reason(record, ""), "empty_instrument_id");

    // 字典外 product_class 优先于数值校验
    record = make_record("rb2701");
    record.product_class = "futuresx";
    record.contract_size = -1;
    EXPECT_STREQ(instrument_rejection_reason(record, "dztd_test"),
                 "product_class_outside_dictionary");

    // 数值校验优先于身份守卫
    record = make_record("rb2701.extra");
    record.price_tick = 0;
    EXPECT_STREQ(instrument_rejection_reason(record, "dztd_test"), "invalid_price_tick");

    // 身份守卫优先于 gateway 空？不——gateway 在前（顺序即契约）。
    record = make_record("rb2701.extra");
    EXPECT_STREQ(instrument_rejection_reason(record, ""), "empty_gateway");
}

/// 非有限值（NaN/Inf）也是 A 类非法值：`std::isfinite` 与 `> 0` 双重检查都在契约内。
TEST_F(InstrumentsTest, NonFiniteNumericValuesAreRejected) {
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    InstrumentRecord record = make_record("rb2701");
    record.contract_size = nan;
    EXPECT_STREQ(instrument_rejection_reason(record, "dztd_test"), "invalid_contract_size");
    record = make_record("rb2701");
    record.step_size = inf;
    EXPECT_STREQ(instrument_rejection_reason(record, "dztd_test"), "invalid_step_size");
    record = make_record("rb2701");
    record.price_tick = nan;
    EXPECT_STREQ(instrument_rejection_reason(record, "dztd_test"), "invalid_price_tick");
}

// ============================================================================
// 行绑定：表示层编码与 upsert 冲突行为（契约 instrument §4.1 A/B/C 三类）
// ============================================================================

class BindInstrumentTest : public InstrumentsTest {
protected:
    /// 在真库上执行一次「bind + upsert」（复用生产 SQL 生成器与声明）。
    [[nodiscard]] bool bind_and_upsert(const InstrumentRecord& record,
                                       std::string_view gateway = "dztd_test") {
        SQLite::Database db(path_.string(), SQLite::OPEN_READWRITE);
        SQLite::Statement stmt(db, dbschema::build_upsert_sql(instruments_schema()));
        if (!bind_instrument(stmt, record, gateway)) {
            return false;
        }
        stmt.exec();
        return true;
    }
};

TEST_F(BindInstrumentTest, AllColumnsRoundTrip) {
    InstrumentRecord record = make_record("IF2509");
    record.exchange_id = "CFFEX";
    record.instrument_name = "hs300 index future";
    record.product_id = "IF";
    record.contract_size = 300;
    record.price_tick = 0.2;
    record.updated_at = 1700000000123;  // 2023-11-14T22:13:20Z
    ASSERT_TRUE(bind_and_upsert(record));

    EXPECT_EQ(query_int("SELECT COUNT(*) FROM instruments"), 1);
    EXPECT_EQ(query_text("SELECT instrument_id FROM instruments"), "IF2509");
    EXPECT_EQ(query_text("SELECT exchange_id FROM instruments"), "CFFEX");
    EXPECT_EQ(query_text("SELECT instrument_name FROM instruments"), "hs300 index future");
    EXPECT_EQ(query_text("SELECT product_class FROM instruments"), "futures");
    EXPECT_EQ(query_text("SELECT product_id FROM instruments"), "IF");
    EXPECT_EQ(query_int("SELECT CAST(contract_size AS INTEGER) FROM instruments"), 300);
    // B 类：dztrader::Date -> `YYYY-MM-DD` 文本
    EXPECT_EQ(query_text("SELECT list_date FROM instruments"), "2026-01-19");
    EXPECT_EQ(query_text("SELECT last_trade_date FROM instruments"), "2026-06-19");
    // C 类：非期权行的三个期权列是 SQL NULL（不是空串/0）
    EXPECT_EQ(query_int("SELECT option_type IS NULL FROM instruments"), 1);
    EXPECT_EQ(query_int("SELECT option_strike IS NULL FROM instruments"), 1);
    EXPECT_EQ(query_int("SELECT underlying_id IS NULL FROM instruments"), 1);
    // updated_at：epoch ms -> UTC ISO8601 文本；gateway = 写入方实例名
    EXPECT_EQ(query_text("SELECT updated_at FROM instruments"), "2023-11-14T22:13:20Z");
    EXPECT_EQ(query_text("SELECT gateway FROM instruments"), "dztd_test");
}

/// 契约 instrument §4.1/§9：option_type 枚举 -> `call`/`put` 文本；期权列有值。
TEST_F(BindInstrumentTest, OptionColumnsPersistedAsText) {
    const auto make_option = [](std::string instrument_id, int32_t option_type) {
        InstrumentRecord record = make_record(std::move(instrument_id));
        record.exchange_id = "CZCE";
        record.product_class = "option";
        record.product_id = "SR";
        record.price_tick = 0.2;
        record.option_type = option_type;
        record.option_strike = 4800.0;
        record.underlying_id = "SR509";
        return record;
    };
    ASSERT_TRUE(bind_and_upsert(
        make_option("SR509C4800", static_cast<int32_t>(dztrader::OptionType::Call))));
    ASSERT_TRUE(bind_and_upsert(
        make_option("SR509P4800", static_cast<int32_t>(dztrader::OptionType::Put))));

    EXPECT_EQ(query_text("SELECT option_type FROM instruments WHERE instrument_id='SR509C4800'"),
              "call");
    EXPECT_EQ(query_text("SELECT option_type FROM instruments WHERE instrument_id='SR509P4800'"),
              "put");
    EXPECT_EQ(query_int("SELECT CAST(option_strike AS INTEGER) FROM instruments "
                        "WHERE instrument_id='SR509C4800'"),
              4800);
    EXPECT_EQ(query_text("SELECT underlying_id FROM instruments WHERE instrument_id='SR509C4800'"),
              "SR509");
}

/// 契约 instrument §4.1 B 类：`dztrader::Date` NA（0）落边界哨兵，绝不落 `1970-01-01`。
TEST_F(BindInstrumentTest, DateSentinelsNeverEpochDay) {
    InstrumentRecord record = make_record("SP  rb2601&rb2602");  // 套利合约：无挂牌日/最后交易日
    record.product_class = "spread";
    record.list_date = 0;        // dztrader::Date::INVALID
    record.last_trade_date = 0;  // dztrader::Date::INVALID
    ASSERT_TRUE(bind_and_upsert(record));

    EXPECT_EQ(query_text("SELECT list_date FROM instruments"), "1900-01-01");
    EXPECT_EQ(query_text("SELECT last_trade_date FROM instruments"), "9999-12-31");
}

/// 契约 instrument §4.1/§9：期货行的 underlying_id/option_strike 必须 NULL——即使给了值。
TEST_F(BindInstrumentTest, NonOptionColumnsDroppedToNull) {
    InstrumentRecord record = make_record("rb2701");
    record.option_type = 0;
    record.option_strike = 123.0;
    record.underlying_id = "rb";
    ASSERT_TRUE(bind_and_upsert(record));

    EXPECT_EQ(query_int("SELECT option_type IS NULL FROM instruments"), 1);
    EXPECT_EQ(query_int("SELECT option_strike IS NULL FROM instruments"), 1);
    EXPECT_EQ(query_int("SELECT underlying_id IS NULL FROM instruments"), 1);
}

/// C 类空串 -> NULL（禁止空串落库）；NULL 值经同一 upsert 语句绑定。
TEST_F(BindInstrumentTest, EmptyTextColumnsBecomeNull) {
    InstrumentRecord record = make_record("rb2701");
    record.instrument_name.clear();
    record.product_id.clear();
    ASSERT_TRUE(bind_and_upsert(record));

    EXPECT_EQ(query_int("SELECT instrument_name IS NULL FROM instruments"), 1);
    EXPECT_EQ(query_int("SELECT product_id IS NULL FROM instruments"), 1);
}

/// 同键再写 = 覆盖（upsert 冲突目标是声明的业务键 instrument_id），不产生重复行。
TEST_F(BindInstrumentTest, UpsertSameKeyOverwrites) {
    InstrumentRecord first = make_record("rb2701");
    first.price_tick = 1;
    ASSERT_TRUE(bind_and_upsert(first));

    InstrumentRecord second = make_record("rb2701");
    second.price_tick = 2;
    second.updated_at = 1700000100123;  // 2023-11-14T22:15:00Z（比首行晚 100 s，可区分）
    ASSERT_TRUE(bind_and_upsert(second));

    EXPECT_EQ(query_int("SELECT COUNT(*) FROM instruments"), 1);
    EXPECT_EQ(query_text("SELECT updated_at FROM instruments"), "2023-11-14T22:15:00Z");
}

/// 拒绝行不得落库（bind 返回 false 时调用方跳过 SQL）；同批合法行照常写。
TEST_F(BindInstrumentTest, RejectedRowIsNotPersisted) {
    InstrumentRecord bad = make_record("bad_price_tick");
    bad.price_tick = 0;
    EXPECT_FALSE(bind_and_upsert(bad));
    EXPECT_EQ(query_int("SELECT COUNT(*) FROM instruments"), 0);

    EXPECT_TRUE(bind_and_upsert(make_record("rb2701")));
    EXPECT_EQ(query_int("SELECT COUNT(*) FROM instruments"), 1);
}

/// 未登记交易所（`is_cn_futures` fail-closed = false）走「非国内期货所」分支：映射层已给
/// `instrument_id` 加 `.交易所id`，身份守卫必须放行（拒绝形态见上一条用例）。
TEST_F(BindInstrumentTest, UnregisteredExchangeNamespacedRowPasses) {
    InstrumentRecord record = make_record("xx2701.NEWEX");
    record.exchange_id = "NEWEX";
    EXPECT_EQ(instrument_rejection_reason(record, "dztd_test"), nullptr);

    ASSERT_TRUE(bind_and_upsert(record));
    EXPECT_EQ(query_text("SELECT instrument_id FROM instruments"), "xx2701.NEWEX");
}

// ============================================================================
// 表示层编码公开面（#837：SDK 投影路径与写端共用同一份实现）
// ============================================================================

// 这两条只调纯函数、不碰库，用 `TEST` 而非 `TEST_F(BindInstrumentTest)`——后者每次用例都要
// 建一个真库（`ensure_market_db`）再删掉，白白付一次建库。

/// 契约 instrument §4.1 B 类：两列哨兵**不同且不可互换**，公开面必须按列各给一个入口。
///
/// 锁定的是「哪列落哪个哨兵」这一决策本身——若有人把两个函数合并成一个「落给定哨兵」的
/// 通用入口，或把两列的哨兵写反，本用例立刻报警（写端 `DateSentinelsNeverEpochDay` 锁的是
/// 库里的值，锁不住这里的按列选择）。
TEST(DateEncodingPublicFaceTest, PicksSentinelPerColumn) {
    // days <= 0（dztrader::Date::INVALID）：各列落自己的哨兵，绝不落 1970-01-01。
    EXPECT_EQ(instrument_format_list_date_text(0), "1900-01-01");
    EXPECT_EQ(instrument_format_last_trade_date_text(0), "9999-12-31");
    EXPECT_EQ(instrument_format_list_date_text(-1), "1900-01-01");
    EXPECT_EQ(instrument_format_last_trade_date_text(-1), "9999-12-31");

    // days > 0：两列各自编成 `YYYY-MM-DD`（硬编码期望值，不用被测实现互算）。
    EXPECT_EQ(instrument_format_list_date_text(dztrader::Date{2026, 1, 19}.days_since_epoch()),
              "2026-01-19");
    EXPECT_EQ(
        instrument_format_last_trade_date_text(dztrader::Date{1999, 12, 31}.days_since_epoch()),
        "1999-12-31");
}

/// 契约要的是**定宽** `YYYY-MM-DD`（`{:04d}`）。年份 >= 1000 时 `{:d}` 与 `{:04d}` 输出逐字
/// 相同，抓不出「补零被去掉」这类回归——必须用四位以内的年份才钉得住（`0001-01-01` vs
/// `1-01-01`）。公元 1 年的天数计数是负数（-719162），喂给按列入口会被当成
/// `dztrader::Date::INVALID` 落哨兵（B 类列本就无法表示 1970
/// 年之前），所以只测**不处理哨兵**的通用入口。
TEST(DateEncodingPublicFaceTest, YearIsZeroPadded) {
    EXPECT_EQ(instrument_format_date_text(dztrader::Date{1, 1, 1}.days_since_epoch()),
              "0001-01-01");
}

/// `instrument_format_date_text` 的契约是**不处理哨兵**（由 `days > 0` 的普通日期路径直接
/// 外推），调用方不得指望它替 B 类列挑哨兵。这条钉住该否定语义：有人给它加上
/// `days <= 0 -> 哨兵` 的分支、想用它顶替按列入口时，会立刻变红。
TEST(DateEncodingPublicFaceTest, GeneralDateTextDoesNotHandleSentinel) {
    EXPECT_EQ(instrument_format_date_text(0), "1970-01-01");
    EXPECT_EQ(instrument_format_date_text(-1), "1969-12-31");
}

/// 契约 §4 的 `updated_at` 表示：epoch ms -> UTC ISO8601（秒级截断、无小数、`Z` 后缀）。
TEST(DateEncodingPublicFaceTest, UtcIso8601) {
    EXPECT_EQ(instrument_format_utc_iso8601(1700000000123), "2023-11-14T22:13:20Z");
    EXPECT_EQ(instrument_format_utc_iso8601(0), "1970-01-01T00:00:00Z");
}

}  // namespace
}  // namespace dztrader::marketstore
