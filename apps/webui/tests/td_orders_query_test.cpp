/**
 * @file td_orders_query_test.cpp
 * @brief `GET /api/td/orders` 直查实现（契约 rest §2.9.1/§2.9.2/§2.9.3/§2.9.6/§2.9.8）。
 *
 * 测试准则（docs/unit-test-standard.md）：断言外部可观察行为——响应信封、行 JSON、
 * 游标分页的稳定性、降级 reason 码。不断言 SQL 文本与私有成员。
 *
 * 库形态用**真 schema**（交易库 `tdstore::ensure_trade_db` / 行情库
 * `marketstore::ensure_market_db`（四张表含合约字典），见 `td_market_db_fixture.h`）：测试若与
 * schema 漂移（列名/列序变化）必须变红，而不是靠手抄 DDL 掩盖。委托行写入统一走共享夹具
 * `td_order_row_writer.h`（列清单的唯一实现，unit-test-standard §5.4）。
 *
 * #644 起是**双库读**：分页走交易库、`price_tick` 走行情库（两个独立只读连接，不用
 * ATTACH）。断言仍是响应体——精度字段、`market_reason`、可用性。
 */

#include "td_orders_query.h"
#include "td_market_db_fixture.h"
#include "td_order_row_writer.h"
#include "test_temp_dir.h"

#include <dztrader/tdstore/schema_catalog.h>
#include <dztrader/tdstore/trade_db.h>
#include <gtest/gtest.h>
#include <sqlite3.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace dztrader::webui {
namespace {

/// 一条委托的构造参数：字段清单来自共享夹具（`td_order_row_writer.h`），默认账户 ACC1。
using OrderSeed = dztrader::test::TdOrderRowSeed;

// dzweb 生产链接不引入 dztdstore（只读库，不需要建库/门面），schema 版本的耦合由这里守：
// `kTdOrdersReadSchemaVersion` 与建库单源声明不一致时本文件编不过，而不是运行时静默降级。
static_assert(kTdOrdersReadSchemaVersion == dztrader::tdstore::kTdSchemaVersion,
              "dzweb read schema version drifted from tdstore::kTdSchemaVersion");

int exec_sql(sqlite3* db, const char* sql) {
    char* err = nullptr;
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        const std::string message = err != nullptr ? err : sqlite3_errmsg(db);
        sqlite3_free(err);
        ADD_FAILURE() << "sqlite3_exec failed: " << message << " | sql=" << sql;
    }
    return rc;
}

class TdOrdersQueryTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::string db_path_;
    std::string market_db_path_;

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_td_orders_query_test");
        std::filesystem::create_directories(dir_);
        db_path_ = (dir_ / "trade.db").string();
        market_db_path_ = (dir_ / "market.db").string();
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    /// 真 schema 建两库（#644 双库读）：交易库 = tdstore 建库门面；行情库 = marketstore
    /// 建库门面（四张表含合约字典，见 `td_market_db_fixture.h`）。
    void create_db() {
        (void)dztrader::tdstore::ensure_trade_db(db_path_);
        const std::string error = dztrader::test::create_market_db(market_db_path_);
        ASSERT_TRUE(error.empty()) << error;
    }

    sqlite3* open() {
        sqlite3* db = nullptr;
        EXPECT_EQ(SQLITE_OK, sqlite3_open(db_path_.c_str(), &db));
        return db;
    }

    /// 写一行委托（共享夹具 `td_order_row_writer.h` 是列清单的唯一实现）。
    void insert_order(const OrderSeed& seed) {
        const std::string error = dztrader::test::insert_td_order_row(db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    /// 合约元数据写**行情库**（#644 起合约表不再在交易库读路径上）。
    void insert_instrument(const std::string& instrument_id, double price_tick) {
        const std::string error = dztrader::test::insert_market_instrument(
            market_db_path_, {.instrument_id = instrument_id, .price_tick = price_tick});
        ASSERT_TRUE(error.empty()) << error;
    }

    TdOrdersQuery query() {
        return TdOrdersQuery({.trade = [this]() { return db_path_; },
                              .market = [this]() { return market_db_path_; }},
                             200);
    }

    static std::function<std::string(std::string_view)> params(
        std::map<std::string, std::string> values) {
        return [values = std::move(values)](std::string_view key) -> std::string {
            auto it = values.find(std::string(key));
            return it == values.end() ? std::string{} : it->second;
        };
    }

    /// 以默认在线集合（ACC1/ACC2）与交易日执行查询；非法游标/参数时返回 nullopt。
    std::optional<nlohmann::json> run(const std::map<std::string, std::string>& raw,
                                      std::vector<std::string> online = {"ACC1", "ACC2"},
                                      std::optional<std::string> day = std::string("20261009")) {
        const auto parsed = TdOrdersQuery::parse(params(raw));
        if (!parsed.has_value()) {
            return std::nullopt;
        }
        return query().execute(*parsed, online, day);
    }
};

// ===== 信封与空语义（契约 rest §2.9.1/§2.9.2）=====

TEST_F(TdOrdersQueryTest, EmptyDatabaseReturnsAvailableEnvelopeWithNoItems) {
    create_db();
    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["trading_day"].get<std::string>(), "20261009");
    EXPECT_TRUE((*body)["online_accounts"].is_array());
    EXPECT_EQ((*body)["online_accounts"].size(), 2U);
    EXPECT_TRUE((*body)["items"].is_array());
    EXPECT_TRUE((*body)["items"].empty());
    EXPECT_TRUE((*body)["next_cursor"].is_null());
}

TEST_F(TdOrdersQueryTest, NoOnlineAccountsYieldsNullTradingDayAndEmptyItems) {
    create_db();
    insert_order(OrderSeed{});
    const auto body = run({}, /*online=*/{}, /*day=*/std::nullopt);
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());
    EXPECT_TRUE((*body)["trading_day"].is_null());
    EXPECT_TRUE((*body)["items"].empty());
    EXPECT_TRUE((*body)["next_cursor"].is_null());
}

TEST_F(TdOrdersQueryTest, NoOnlineAccountsStillReportsDegradationWhenDatabaseUnreadable) {
    // 无在线账户但库不存在：必须降级（不能拿空 items 冒充「今天没数据」，契约 §2.9.8）
    const auto body = run({}, /*online=*/{}, /*day=*/std::nullopt);
    ASSERT_TRUE(body.has_value());
    EXPECT_FALSE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["reason"].get<std::string>(), "not_found");
    EXPECT_FALSE((*body).contains("items"));
}

// ===== 行 schema（契约 rest §2.9.3）=====

TEST_F(TdOrdersQueryTest, RowCarriesContractFieldsWithPascalCaseEnums) {
    create_db();
    insert_instrument("rb2601", 0.5);
    OrderSeed seed;
    seed.order_id = 10231;
    seed.status = 3;  // PartTraded
    seed.volume = 2;
    seed.volume_traded = 1;
    seed.avg_price = 3512.3;
    seed.price = 3512.5;
    seed.time = 32400;
    seed.seq = 1842;
    insert_order(seed);

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    const auto& row = (*body)["items"][0];
    EXPECT_EQ(row["account_id"].get<std::string>(), "ACC1");
    EXPECT_EQ(row["date"].get<std::string>(), "20261009");
    EXPECT_EQ(row["order_id"].get<int64_t>(), 10231);
    EXPECT_EQ(row["strategy_id"].get<std::string>(), "stg1");
    EXPECT_EQ(row["instrument_id"].get<std::string>(), "rb2601");
    EXPECT_EQ(row["exchange_id"].get<std::string>(), "SHFE");
    EXPECT_EQ(row["direction"].get<std::string>(), "Long");
    EXPECT_EQ(row["position_effect"].get<std::string>(), "Open");
    EXPECT_EQ(row["price_type"].get<std::string>(), "Limit");
    EXPECT_EQ(row["status"].get<std::string>(), "PartTraded");
    EXPECT_DOUBLE_EQ(row["price"].get<double>(), 3512.5);
    EXPECT_EQ(row["volume"].get<int>(), 2);
    EXPECT_EQ(row["volume_traded"].get<int>(), 1);
    EXPECT_EQ(row["remark"].get<std::string>(), "");
    EXPECT_EQ(row["time"].get<int>(), 32400);
    EXPECT_DOUBLE_EQ(row["avg_price"].get<double>(), 3512.3);
    EXPECT_EQ(row["price_decimals"].get<int>(), 1);
    EXPECT_EQ(row["avg_price_decimals"].get<int>(), 3);
    EXPECT_EQ(row["seq"].get<uint64_t>(), 1842U);
    EXPECT_TRUE(row["sort_key"].is_string());
    EXPECT_FALSE(row["sort_key"].get<std::string>().empty());
}

TEST_F(TdOrdersQueryTest, AvgPriceIsNullWhenNothingTraded) {
    create_db();
    OrderSeed seed;
    seed.volume_traded = 0;
    seed.avg_price = 0.0;
    insert_order(seed);
    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["items"][0]["avg_price"].is_null());
}

// ===== 排序（契约 rest §2.9.6：18:00 锚点、同秒 order_id 降序）=====

TEST_F(TdOrdersQueryTest, OrdersByTimeAnchorDescendingWithNightSessionAfterDaySession) {
    create_db();
    // 夜盘 21:00 = 75600 秒 → 锚点 (75600+21600)%86400 = 10800
    // 日盘 09:00 = 32400 → 锚点 54000；日盘 14:00 = 50400 → 锚点 72000
    OrderSeed day_09;
    day_09.order_id = 1;
    day_09.time = 32400;
    insert_order(day_09);
    OrderSeed day_14;
    day_14.order_id = 2;
    day_14.time = 50400;
    insert_order(day_14);
    OrderSeed night;
    night.order_id = 3;
    night.time = 75600;
    insert_order(night);

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    const auto& items = (*body)["items"];
    ASSERT_EQ(items.size(), 3U);
    // 14:00(锚点 72000) > 09:00(54000) > 夜盘(10800)：夜盘排在日盘之后
    EXPECT_EQ(items[0]["order_id"].get<int64_t>(), 2);
    EXPECT_EQ(items[1]["order_id"].get<int64_t>(), 1);
    EXPECT_EQ(items[2]["order_id"].get<int64_t>(), 3);
    // sort_key 字符串降序 = 列表顺序（契约 §2.9.6 性质 1）
    EXPECT_GT(items[0]["sort_key"].get<std::string>(), items[1]["sort_key"].get<std::string>());
    EXPECT_GT(items[1]["sort_key"].get<std::string>(), items[2]["sort_key"].get<std::string>());
}

TEST_F(TdOrdersQueryTest, SameSecondBreaksTieByOrderIdDescending) {
    create_db();
    for (int64_t order_id : {int64_t{101}, int64_t{305}, int64_t{202}}) {
        OrderSeed seed;
        seed.order_id = order_id;
        seed.time = 32400;
        insert_order(seed);
    }
    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    const auto& items = (*body)["items"];
    ASSERT_EQ(items.size(), 3U);
    EXPECT_EQ(items[0]["order_id"].get<int64_t>(), 305);
    EXPECT_EQ(items[1]["order_id"].get<int64_t>(), 202);
    EXPECT_EQ(items[2]["order_id"].get<int64_t>(), 101);
}

// ===== 分页（契约 rest §2.9.2：默认 200、上限 1000、禁 OFFSET、不重不漏）=====

TEST_F(TdOrdersQueryTest, DefaultLimitIsTwoHundredRows) {
    create_db();
    for (int32_t i = 0; i < 205; ++i) {
        OrderSeed seed;
        seed.order_id = 1000 + i;
        seed.time = 32400 + i;
        insert_order(seed);
    }
    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_EQ((*body)["items"].size(), 200U);
    EXPECT_TRUE((*body)["next_cursor"].is_string());
}

TEST_F(TdOrdersQueryTest, CursorPaginationIsStableAndLossless) {
    create_db();
    constexpr int kTotal = 25;
    for (int32_t i = 0; i < kTotal; ++i) {
        OrderSeed seed;
        seed.order_id = 1 + i;
        // 同秒 → 由 order_id 破并列，覆盖游标第二坐标
        seed.time = 32400;
        insert_order(seed);
    }

    std::vector<int64_t> seen;
    std::string cursor;
    std::string previous_sort_key;
    for (int page = 0; page < 10; ++page) {
        std::map<std::string, std::string> raw;
        raw["limit"] = "10";
        if (!cursor.empty()) {
            raw["cursor"] = cursor;
        }
        const auto body = run(raw);
        ASSERT_TRUE(body.has_value()) << "page " << page;
        EXPECT_TRUE((*body)["available"].get<bool>());
        const auto& items = (*body)["items"];
        for (const auto& row : items) {
            const int64_t order_id = row["order_id"].get<int64_t>();
            EXPECT_EQ(std::find(seen.begin(), seen.end(), order_id), seen.end())
                << "duplicate order_id across pages: " << order_id;
            if (!previous_sort_key.empty()) {
                EXPECT_LT(row["sort_key"].get<std::string>(), previous_sort_key)
                    << "sort_key must strictly decrease across the whole list";
            }
            previous_sort_key = row["sort_key"].get<std::string>();
            seen.push_back(order_id);
        }
        if ((*body)["next_cursor"].is_null()) {
            break;
        }
        cursor = (*body)["next_cursor"].get<std::string>();
    }
    EXPECT_EQ(seen.size(), static_cast<size_t>(kTotal));
    // 全序：order_id 降序（同秒）
    for (size_t i = 1; i < seen.size(); ++i) {
        EXPECT_GT(seen[i - 1], seen[i]);
    }
}

TEST_F(TdOrdersQueryTest, CursorBoundToScopeAccountsAndTradingDay) {
    create_db();
    for (int32_t i = 0; i < 5; ++i) {
        OrderSeed seed;
        seed.order_id = 1 + i;
        seed.time = 32400 + i;
        insert_order(seed);
    }
    const auto first = run({{"limit", "2"}});
    ASSERT_TRUE(first.has_value());
    const auto cursor = (*first)["next_cursor"].get<std::string>();

    // 作用域不符（accounts 变化）→ 400（nullopt）
    EXPECT_FALSE(run({{"limit", "2"}, {"cursor", cursor}, {"accounts", "ACC1"}}).has_value());
    // 作用域不符（交易日变化）→ 400
    EXPECT_FALSE(
        run({{"limit", "2"}, {"cursor", cursor}}, {"ACC1", "ACC2"}, std::string("20261010"))
            .has_value());
    // 同一作用域 → 正常续页
    EXPECT_TRUE(run({{"limit", "2"}, {"cursor", cursor}}).has_value());
}

TEST_F(TdOrdersQueryTest, MalformedCursorIsBadRequest) {
    create_db();
    EXPECT_FALSE(run({{"cursor", "not-a-cursor"}}).has_value());
    EXPECT_FALSE(run({{"cursor", "deadbeef"}}).has_value());
}

TEST_F(TdOrdersQueryTest, LimitOutOfRangeOrNonNumericIsBadRequest) {
    create_db();
    EXPECT_FALSE(run({{"limit", "0"}}).has_value());
    EXPECT_FALSE(run({{"limit", "1001"}}).has_value());
    EXPECT_FALSE(run({{"limit", "-1"}}).has_value());
    EXPECT_FALSE(run({{"limit", "abc"}}).has_value());
    EXPECT_FALSE(run({{"limit", "12abc"}}).has_value());
    // 边界值合法
    EXPECT_TRUE(run({{"limit", "1"}}).has_value());
    EXPECT_TRUE(run({{"limit", "1000"}}).has_value());
}

// ===== accounts 过滤（契约 rest §2.9.1：与在线集合求交，未知账户忽略）=====

TEST_F(TdOrdersQueryTest, AccountsFilterIntersectsOnlineSetAndIgnoresUnknown) {
    create_db();
    OrderSeed a;
    a.account_id = "ACC1";
    a.order_id = 1;
    a.time = 32400;
    insert_order(a);
    OrderSeed b;
    b.account_id = "ACC2";
    b.order_id = 2;
    b.time = 32401;
    insert_order(b);
    OrderSeed offline;
    offline.account_id = "ACC3";  // 不在在线集合 → 忽略
    offline.order_id = 3;
    offline.time = 32402;
    insert_order(offline);
    OrderSeed other_day;
    other_day.account_id = "ACC1";
    other_day.order_id = 4;
    other_day.time = 32403;
    other_day.date = "20261008";  // 非当前交易日 → 不返回
    insert_order(other_day);

    const auto body = run({{"accounts", "ACC1, ACC3"}});
    ASSERT_TRUE(body.has_value());
    const auto& items = (*body)["items"];
    ASSERT_EQ(items.size(), 1U);
    EXPECT_EQ(items[0]["account_id"].get<std::string>(), "ACC1");
    EXPECT_EQ(items[0]["order_id"].get<int64_t>(), 1);

    // 空串等价缺省 = 全部在线账户
    const auto all = run({{"accounts", ""}});
    ASSERT_TRUE(all.has_value());
    EXPECT_EQ((*all)["items"].size(), 2U);
}

// ===== 精度（契约 rest §2.9.6）=====

TEST_F(TdOrdersQueryTest, PriceDecimalsDerivedFromInstrumentPriceTick) {
    create_db();
    const std::vector<std::pair<std::string, double>> ticks = {
        {"tick_half", 0.5}, {"tick_cent", 0.01}, {"tick_one", 1.0}, {"tick_micro", 0.00001}};
    for (size_t i = 0; i < ticks.size(); ++i) {
        insert_instrument(ticks[i].first, ticks[i].second);
        OrderSeed seed;
        seed.order_id = static_cast<int64_t>(i) + 1;
        seed.time = 32400 + static_cast<int>(i);
        seed.instrument_id = ticks[i].first;
        insert_order(seed);
    }
    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    const auto& items = (*body)["items"];
    ASSERT_EQ(items.size(), ticks.size());
    // 列表按 sort_key 降序（time 递增 → 倒序），逐行按 instrument 找期望值
    for (const auto& row : items) {
        const std::string instrument = row["instrument_id"].get<std::string>();
        for (const auto& [name, tick] : ticks) {
            if (name != instrument) {
                continue;
            }
            const int expected = name == "tick_half"   ? 1
                                 : name == "tick_cent" ? 2
                                 : name == "tick_one"  ? 0
                                                       : 5;
            EXPECT_EQ(row["price_decimals"].get<int>(), expected) << instrument;
            // 契约 rest §2.9.6：avg = clamp(price_decimals + 2, 2, 6)（tick_micro 会封顶到 6）
            const int expected_avg = std::clamp(expected + 2, 2, 6);
            EXPECT_EQ(row["avg_price_decimals"].get<int>(), expected_avg) << instrument;
        }
    }
}

TEST_F(TdOrdersQueryTest, PriceDecimalsFallBackToPriceDecimalDigitsWhenInstrumentMissing) {
    create_db();
    OrderSeed seed;
    seed.order_id = 1;
    seed.instrument_id = "no_such_instrument";
    seed.price = 552.0;  // 无小数 → 0 位
    seed.volume_traded = 3;
    seed.avg_price = 551.123;
    insert_order(seed);
    OrderSeed seed2;
    seed2.order_id = 2;
    seed2.time = 32401;
    seed2.instrument_id = "no_such_instrument";
    seed2.price = 552.5;  // 1 位
    insert_order(seed2);

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    const auto& items = (*body)["items"];
    ASSERT_EQ(items.size(), 2U);
    const auto& one_decimal = items[0];  // time 32401 在前
    EXPECT_EQ(one_decimal["price_decimals"].get<int>(), 1);
    EXPECT_EQ(one_decimal["avg_price_decimals"].get<int>(), 3);
    const auto& zero_decimal = items[1];
    EXPECT_EQ(zero_decimal["price_decimals"].get<int>(), 0);
    // 0 + 2 = 2，clamp 下限为 2
    EXPECT_EQ(zero_decimal["avg_price_decimals"].get<int>(), 2);
}

TEST_F(TdOrdersQueryTest, AvgPriceDecimalsClampedToSix) {
    create_db();
    insert_instrument("tick_micro", 0.00001);
    OrderSeed seed;
    seed.instrument_id = "tick_micro";
    insert_order(seed);
    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    // price_decimals = 5 → +2 = 7 → clamp 到 6
    EXPECT_EQ((*body)["items"][0]["price_decimals"].get<int>(), 5);
    EXPECT_EQ((*body)["items"][0]["avg_price_decimals"].get<int>(), 6);
}

// ===== 降级（契约 rest §2.9.8：200 + available:false + reason，不 5xx）=====

TEST_F(TdOrdersQueryTest, DegradesWhenDatabaseMissing) {
    // 不建库
    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_FALSE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["reason"].get<std::string>(), "not_found");
    EXPECT_FALSE((*body).contains("items"));
    EXPECT_FALSE((*body).contains("next_cursor"));
    EXPECT_FALSE((*body).contains("trading_day"));
    EXPECT_FALSE((*body).contains("online_accounts"));
}

TEST_F(TdOrdersQueryTest, DegradesOnSchemaVersionMismatch) {
    create_db();
    {
        sqlite3* db = open();
        EXPECT_EQ(SQLITE_OK, exec_sql(db, "PRAGMA user_version=999"));
        sqlite3_close(db);
    }
    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_FALSE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["reason"].get<std::string>(), "schema_mismatch");
}

TEST_F(TdOrdersQueryTest, DegradesOnNonSqliteFile) {
    std::ofstream out(db_path_, std::ios::binary);
    ASSERT_TRUE(out.good());
    out << "this is definitely not a sqlite database file";
    out.close();

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_FALSE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["reason"].get<std::string>(), "open_failed");
}

TEST_F(TdOrdersQueryTest, DegradesWhenReadLockCannotBeAcquired) {
    create_db();
    // 生产库是 WAL（写不影响读），读锁竞争只出现在回滚日志模式下：先把库切回 DELETE，
    // 再用另一连接持 EXCLUSIVE，只读连接在 200ms busy_timeout 内拿不到读锁 → reason=busy。
    {
        sqlite3* setup = open();
        EXPECT_EQ(SQLITE_OK, exec_sql(setup, "PRAGMA journal_mode=DELETE"));
        sqlite3_close(setup);
    }
    sqlite3* locker = nullptr;
    ASSERT_EQ(SQLITE_OK,
              sqlite3_open_v2(db_path_.c_str(), &locker, SQLITE_OPEN_READWRITE, nullptr));
    ASSERT_EQ(SQLITE_OK, exec_sql(locker, "BEGIN EXCLUSIVE"));

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_FALSE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["reason"].get<std::string>(), "busy");

    EXPECT_EQ(SQLITE_OK, exec_sql(locker, "ROLLBACK"));
    sqlite3_close(locker);
}

TEST_F(TdOrdersQueryTest, DegradesOnQueryFailure) {
    create_db();
    {
        sqlite3* db = open();
        // 版本仍为 v1，但表缺失 → 查询执行失败（不是 schema 版本问题）
        EXPECT_EQ(SQLITE_OK, exec_sql(db, "DROP TABLE orders"));
        sqlite3_close(db);
    }
    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_FALSE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["reason"].get<std::string>(), "query_failed");
}

// ===== 双库读（#644 / ADR 0073 决策 3/5/7）=====
//
// 行情库不可用是**精度降级、不是功能降级**：列表照常 available:true，只有精度字段走
// 价格兜底，并用可选字段 market_reason 提示该修行情库。下面覆盖四类不可用原因
// （缺失 / 版本不符 / 坏库 / 读锁竞争）、可用时**不带**该字段，以及「不用 ATTACH」的
// 遮蔽决策（交易库残留同名合约表时读到的必须是行情库的值）。

TEST_F(TdOrdersQueryTest, MarketDbMissingKeepsListAvailableWithFallbackDecimals) {
    create_db();
    OrderSeed seed;
    seed.order_id = 1;
    seed.instrument_id = "rb2601";
    seed.price = 3512.35;  // 无 tick → 用价格自身小数位兜底 = 2
    insert_order(seed);
    std::error_code ec;
    std::filesystem::remove(market_db_path_, ec);
    ASSERT_FALSE(ec) << ec.message();

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["market_reason"].get<std::string>(), "not_found");
    ASSERT_EQ((*body)["items"].size(), 1U);
    EXPECT_EQ((*body)["items"][0]["price_decimals"].get<int>(), 2);
}

TEST_F(TdOrdersQueryTest, MarketDbSchemaVersionMismatchKeepsListAvailable) {
    create_db();
    insert_instrument("rb2601", 0.5);  // 可读时会给 1 位（与兜底的 0 位可区分）
    {
        sqlite3* db = nullptr;
        ASSERT_EQ(SQLITE_OK, sqlite3_open(market_db_path_.c_str(), &db));
        EXPECT_EQ(SQLITE_OK, exec_sql(db, "PRAGMA user_version=999"));
        sqlite3_close(db);
    }
    OrderSeed seed;
    seed.order_id = 1;
    seed.instrument_id = "rb2601";
    seed.price = 3512.0;
    insert_order(seed);

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["market_reason"].get<std::string>(), "schema_mismatch");
    ASSERT_EQ((*body)["items"].size(), 1U);
    EXPECT_EQ((*body)["items"][0]["price_decimals"].get<int>(), 0);
}

TEST_F(TdOrdersQueryTest, TradeDbResidualInstrumentTableDoesNotShadowMarketDb) {
    create_db();
    // 交易库残留同名合约表（旧值 0.5）：ATTACH 下未限定表名按主库优先解析会静默读它。
    sqlite3* db = open();
    EXPECT_EQ(SQLITE_OK, exec_sql(db, "DROP TABLE IF EXISTS instruments"));
    EXPECT_EQ(SQLITE_OK, exec_sql(db,
                                  "CREATE TABLE instruments (instrument_id TEXT PRIMARY KEY,"
                                  " price_tick REAL)"));
    EXPECT_EQ(SQLITE_OK, exec_sql(db, "INSERT INTO instruments VALUES ('rb2601', 0.5)"));
    sqlite3_close(db);
    // 行情库正确值 0.01 → 2 位；旧值 0.5 会给 1 位，兜底会给 0 位。
    insert_instrument("rb2601", 0.01);
    OrderSeed seed;
    seed.order_id = 1;
    seed.instrument_id = "rb2601";
    seed.price = 3512.0;
    insert_order(seed);

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    ASSERT_EQ((*body)["items"].size(), 1U);
    EXPECT_EQ((*body)["items"][0]["price_decimals"].get<int>(), 2);
}

TEST_F(TdOrdersQueryTest, MarketDbAvailableDoesNotEmitMarketReason) {
    create_db();
    insert_instrument("rb2601", 0.5);
    OrderSeed seed;
    seed.order_id = 1;
    seed.instrument_id = "rb2601";
    seed.price = 3512.0;
    insert_order(seed);

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());
    // 可选字段只在行情库不可用时出现：恒发会让「有降级」与「无降级」不可区分。
    EXPECT_FALSE(body->contains("market_reason"));
    ASSERT_EQ((*body)["items"].size(), 1U);
    EXPECT_EQ((*body)["items"][0]["price_decimals"].get<int>(), 1);
}

TEST_F(TdOrdersQueryTest, MarketDbWithoutInstrumentTableFallsBackSilently) {
    create_db();
    {
        // 版本匹配但合约表缺失（被手工删表 / 建库中断）：库本身可读，只是没有这份元数据
        // → 按「取不到」处理，**不**冒充库不可用原因。
        sqlite3* db = nullptr;
        ASSERT_EQ(SQLITE_OK, sqlite3_open(market_db_path_.c_str(), &db));
        EXPECT_EQ(SQLITE_OK, exec_sql(db, "DROP TABLE instruments"));
        sqlite3_close(db);
    }
    OrderSeed seed;
    seed.order_id = 1;
    seed.instrument_id = "rb2601";
    seed.price = 3512.35;  // 无 tick → 价格自身小数位兜底 = 2
    insert_order(seed);

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());
    EXPECT_FALSE(body->contains("market_reason"));
    ASSERT_EQ((*body)["items"].size(), 1U);
    EXPECT_EQ((*body)["items"][0]["price_decimals"].get<int>(), 2);
}

TEST_F(TdOrdersQueryTest, MarketDbCorruptFileKeepsListAvailable) {
    create_db();
    OrderSeed seed;
    seed.order_id = 1;
    seed.instrument_id = "rb2601";
    seed.price = 3512.25;
    insert_order(seed);
    // 把行情库换成非 SQLite 文件（WAL/SHM 伴生文件一起清掉）。
    for (const char* suffix : {"", "-wal", "-shm"}) {
        std::error_code ec;
        std::filesystem::remove(market_db_path_ + suffix, ec);
    }
    std::ofstream out(market_db_path_, std::ios::binary);
    ASSERT_TRUE(out.good());
    out << "this is definitely not a sqlite database file";
    out.close();

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["market_reason"].get<std::string>(), "open_failed");
    ASSERT_EQ((*body)["items"].size(), 1U);
    EXPECT_EQ((*body)["items"][0]["price_decimals"].get<int>(), 2);
}

TEST_F(TdOrdersQueryTest, MarketDbReadLockContentionDegradesPrecisionOnly) {
    create_db();
    OrderSeed seed;
    seed.order_id = 1;
    seed.instrument_id = "rb2601";
    seed.price = 3512.0;
    insert_order(seed);
    // 行情库切回回滚日志模式后由另一连接持 EXCLUSIVE：只读连接 200ms 内拿不到读锁。
    {
        sqlite3* setup = nullptr;
        ASSERT_EQ(SQLITE_OK, sqlite3_open(market_db_path_.c_str(), &setup));
        EXPECT_EQ(SQLITE_OK, exec_sql(setup, "PRAGMA journal_mode=DELETE"));
        sqlite3_close(setup);
    }
    sqlite3* locker = nullptr;
    ASSERT_EQ(SQLITE_OK,
              sqlite3_open_v2(market_db_path_.c_str(), &locker, SQLITE_OPEN_READWRITE, nullptr));
    ASSERT_EQ(SQLITE_OK, exec_sql(locker, "BEGIN EXCLUSIVE"));

    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["market_reason"].get<std::string>(), "busy");
    ASSERT_EQ((*body)["items"].size(), 1U);
    EXPECT_EQ((*body)["items"][0]["price_decimals"].get<int>(), 0);

    EXPECT_EQ(SQLITE_OK, exec_sql(locker, "ROLLBACK"));
    sqlite3_close(locker);
}

// ===== 纯函数（契约 rest §2.9.6 的精度与排序键性质）=====

TEST(TdOrderSortKeyTest, FixedWidthStringOrderMatchesNumericOrder) {
    // 同一秒：order_id 越大 sort_key 越大（字符串比较，前端只做字符串比较）
    EXPECT_GT(td_order_sort_key(32400, 10231), td_order_sort_key(32400, 9999));
    // 时间锚不同：锚点大者 sort_key 大
    EXPECT_GT(td_order_sort_key(50400, 1), td_order_sort_key(32400, 999999));
    // 定宽：位宽相同 → 不会出现"字符数不同导致前缀比较"的歧义
    EXPECT_EQ(td_order_sort_key(0, 0).size(), td_order_sort_key(86399, INT64_MAX).size());
}

/// ADR 0073 决策 7 的既有映射修正：只读 / 无法打开归 open_failed（不再误报查询失败）。
TEST(TdSqliteErrorReasonTest, OpenClassErrorsMapToOpenFailed) {
    EXPECT_STREQ(td_sqlite_error_reason(SQLITE_READONLY), "open_failed");
    EXPECT_STREQ(td_sqlite_error_reason(SQLITE_CANTOPEN), "open_failed");
    EXPECT_STREQ(td_sqlite_error_reason(SQLITE_CORRUPT), "open_failed");
    EXPECT_STREQ(td_sqlite_error_reason(SQLITE_NOTADB), "open_failed");
    EXPECT_STREQ(td_sqlite_error_reason(SQLITE_BUSY), "busy");
    EXPECT_STREQ(td_sqlite_error_reason(SQLITE_LOCKED), "busy");
    EXPECT_STREQ(td_sqlite_error_reason(SQLITE_ERROR), "query_failed");
    // 扩展码按主 result code 分类（扩展码 = 主码 | 高位标志）。
    EXPECT_STREQ(td_sqlite_error_reason(SQLITE_READONLY | (1 << 8)), "open_failed");
}

TEST(TdPriceDecimalsTest, DerivesFromTickAndFallsBackToPrice) {
    EXPECT_EQ(td_price_decimals(0.5, 0.0), 1);
    EXPECT_EQ(td_price_decimals(0.01, 0.0), 2);
    EXPECT_EQ(td_price_decimals(1.0, 0.0), 0);
    EXPECT_EQ(td_price_decimals(0.00001, 0.0), 5);
    // tick 缺失/非正 → 用该行价格的最短十进制表示小数位
    EXPECT_EQ(td_price_decimals(0.0, 552.0), 0);
    EXPECT_EQ(td_price_decimals(0.0, 552.5), 1);
    EXPECT_EQ(td_price_decimals(-1.0, 3512.35), 2);
    // 大价格下的浮点尾差不得让兜底误判（对 ×10^d 做绝对容差会在这一档给出错误结果）
    EXPECT_EQ(td_price_decimals(0.0, 123456.789), 3);
    // 无法确定 → 0
    EXPECT_EQ(td_price_decimals(0.0, 0.0), 0);
}

TEST(TdAvgPriceDecimalsTest, ClampsIntoTwoToSix) {
    EXPECT_EQ(td_avg_price_decimals(0), 2);
    EXPECT_EQ(td_avg_price_decimals(1), 3);
    EXPECT_EQ(td_avg_price_decimals(4), 6);
    EXPECT_EQ(td_avg_price_decimals(5), 6);
    EXPECT_EQ(td_avg_price_decimals(8), 6);
}

// ===== 历史直查：date 参数（契约 rest §2.9.1/§2.9.2）=====

TEST_F(TdOrdersQueryTest, InvalidDateIsBadRequest) {
    create_db();
    // 契约 §2.9.2：非 8 位数字 / 非真实日历日 → parse 失败（controller 回 400）。
    for (const char* bad : {"2026-11-03", "2026113", "20261301", "20261309", "20260230", "abcd"}) {
        EXPECT_FALSE(run({{"date", bad}}).has_value()) << bad;
    }
    // 空串等价缺省：不是错误。
    const auto parsed = TdOrdersQuery::parse(params({{"date", ""}}));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_FALSE(parsed->date.has_value());
}

TEST_F(TdOrdersQueryTest, HistoricalDateReturnsRowsForOfflineAccountWithoutOnlineIntersection) {
    create_db();
    // 该日只有 ACC9 的委托；ACC9 从不在线（已登出 / 已删除）。在线集合只有 ACC1。
    OrderSeed seed;
    seed.account_id = "ACC9";
    seed.date = "20261008";
    seed.order_id = 7;
    insert_order(seed);

    const auto body = run({{"date", "20261008"}}, /*online=*/{"ACC1"});
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());
    // 历史模式信封 trading_day = 请求日；online_accounts 仍是实时在线集合。
    EXPECT_EQ((*body)["trading_day"].get<std::string>(), "20261008");
    ASSERT_EQ((*body)["online_accounts"].size(), 1U);
    EXPECT_EQ((*body)["online_accounts"][0].get<std::string>(), "ACC1");
    ASSERT_EQ((*body)["items"].size(), 1U);
    EXPECT_EQ((*body)["items"][0]["account_id"].get<std::string>(), "ACC9");
    EXPECT_EQ((*body)["items"][0]["date"].get<std::string>(), "20261008");
}

TEST_F(TdOrdersQueryTest, DefaultPathStillUsesCurrentTradingDayOnly) {
    create_db();
    OrderSeed previous;
    previous.date = "20261008";
    previous.order_id = 1;
    insert_order(previous);
    OrderSeed current;
    current.date = "20261009";
    current.order_id = 2;
    insert_order(current);

    // 缺省路径（无 date）行为不变：只返回当前交易日 20261009 的行。
    const auto body = run({});
    ASSERT_TRUE(body.has_value());
    EXPECT_EQ((*body)["trading_day"].get<std::string>(), "20261009");
    ASSERT_EQ((*body)["items"].size(), 1U);
    EXPECT_EQ((*body)["items"][0]["date"].get<std::string>(), "20261009");
}

TEST_F(TdOrdersQueryTest, HistoricalDateAccountsFilterDoesNotIntersectOnlineSet) {
    create_db();
    OrderSeed row;
    row.account_id = "ACC_GONE";
    row.date = "20261008";
    row.order_id = 1;
    insert_order(row);

    // accounts 过滤按请求参数本身生效：离线 / 已删除账户也能查。
    const auto selected = run({{"date", "20261008"}, {"accounts", "ACC_GONE"}},
                              /*online=*/{"ACC1"});
    ASSERT_TRUE(selected.has_value());
    ASSERT_EQ((*selected)["items"].size(), 1U);
    EXPECT_EQ((*selected)["items"][0]["account_id"].get<std::string>(), "ACC_GONE");

    // 请求了别的账户 → 自然无行（未知账户忽略，不报错）。
    const auto other = run({{"date", "20261008"}, {"accounts", "ACC1"}}, /*online=*/{"ACC1"});
    ASSERT_TRUE(other.has_value());
    EXPECT_TRUE((*other)["items"].empty());
}

TEST_F(TdOrdersQueryTest, HistoricalEmptyDayReturnsAvailableEnvelopeEvenWithoutOnlineAccounts) {
    create_db();
    // 无在线账户（trading_day = nullopt）且该日无数据：历史模式仍必须正常查库。
    const auto body = run({{"date", "20261007"}}, /*online=*/{}, /*day=*/std::nullopt);
    ASSERT_TRUE(body.has_value());
    EXPECT_TRUE((*body)["available"].get<bool>());  // 不是降级
    EXPECT_EQ((*body)["trading_day"].get<std::string>(), "20261007");
    EXPECT_TRUE((*body)["items"].is_array());
    EXPECT_TRUE((*body)["items"].empty());
    EXPECT_TRUE((*body)["next_cursor"].is_null());
}

TEST_F(TdOrdersQueryTest, HistoricalModeDegradesOnlyWhenDatabaseUnreadable) {
    // 未建库：库不可读 → 降级（不是空列表）。
    const auto body = run({{"date", "20261008"}});
    ASSERT_TRUE(body.has_value());
    EXPECT_FALSE((*body)["available"].get<bool>());
    EXPECT_EQ((*body)["reason"].get<std::string>(), "not_found");
}

TEST_F(TdOrdersQueryTest, HistoricalCursorPaginatesAndIsRejectedAcrossDates) {
    create_db();
    for (int i = 0; i < 3; ++i) {
        OrderSeed seed;
        seed.date = "20261008";
        seed.order_id = 100 + i;
        seed.time = 32400 + i;
        insert_order(seed);
    }
    const auto first = run({{"date", "20261008"}, {"limit", "2"}});
    ASSERT_TRUE(first.has_value());
    ASSERT_EQ((*first)["items"].size(), 2U);
    const auto cursor = (*first)["next_cursor"].get<std::string>();

    // 同 date + 同 accounts：游标有效，第二页无重复。
    const auto second = run({{"date", "20261008"}, {"limit", "2"}, {"cursor", cursor}});
    ASSERT_TRUE(second.has_value());
    ASSERT_EQ((*second)["items"].size(), 1U);
    EXPECT_TRUE((*second)["next_cursor"].is_null());

    // 跨 date：作用域变化 → 游标被拒（nullopt → 400，契约 §2.9.2）。
    EXPECT_FALSE(run({{"date", "20261009"}, {"limit", "2"}, {"cursor", cursor}}).has_value());
    // 历史游标拿到实时模式（无 date）：同样被拒。
    EXPECT_FALSE(run({{"limit", "2"}, {"cursor", cursor}}).has_value());
}

// ===== 行排序 sort / dir（契约 rest §2.9.2/§2.9.6）=====

TEST_F(TdOrdersQueryTest, SortWhitelistAcceptsAllContractColumnsIncludingDate) {
    create_db();
    for (const char* key : {"date", "account_id", "order_id", "strategy_id", "instrument_id",
                            "exchange_id", "direction", "position_effect", "price_type", "status",
                            "price", "volume", "volume_traded", "remark", "time", "avg_price"}) {
        EXPECT_TRUE(TdOrdersQuery::parse(params({{"sort", key}})).has_value()) << key;
        EXPECT_TRUE(
            TdOrdersQuery::parse(params({{"sort", std::string(" ") + key + " "}})).has_value())
            << key;
        EXPECT_TRUE(TdOrdersQuery::parse(params({{"sort", key}, {"dir", "asc"}})).has_value())
            << key;
        EXPECT_TRUE(TdOrdersQuery::parse(params({{"sort", key}, {"dir", "desc"}})).has_value())
            << key;
    }
}

TEST_F(TdOrdersQueryTest, UnknownOrDerivedSortKeysAreBadRequest) {
    create_db();
    for (const char* key : {"sort_key", "seq", "price_decimals", "avg_price_decimals", "bogus",
                            "Price", "ORDER_ID", "gateway", "ext", "order_id,"}) {
        EXPECT_FALSE(TdOrdersQuery::parse(params({{"sort", key}})).has_value()) << key;
    }
}

TEST_F(TdOrdersQueryTest, InvalidDirIsBadRequestEvenWithoutSort) {
    create_db();
    for (const char* dir : {"ascx", "ASC", "Asc", "descending", "up", "0", " asc x"}) {
        EXPECT_FALSE(TdOrdersQuery::parse(params({{"dir", dir}})).has_value()) << dir;
        EXPECT_FALSE(TdOrdersQuery::parse(params({{"sort", "price"}, {"dir", dir}})).has_value())
            << dir;
    }
    // 合法 dir 给缺省 sort：忽略，不报错；空 sort/dir 等价缺省。
    EXPECT_TRUE(TdOrdersQuery::parse(params({{"dir", "desc"}})).has_value());
    EXPECT_TRUE(TdOrdersQuery::parse(params({{"sort", ""}, {"dir", "desc"}})).has_value());
    EXPECT_TRUE(TdOrdersQuery::parse(params({{"sort", "   "}, {"dir", " desc "}})).has_value());
}

TEST_F(TdOrdersQueryTest, DirWithoutSortKeepsDefaultOrderAndCursor) {
    create_db();
    for (int i = 0; i < 3; ++i) {
        OrderSeed seed;
        seed.order_id = 1 + i;
        seed.time = 32400 + i;
        insert_order(seed);
    }
    const auto base = run({{"limit", "1"}});
    ASSERT_TRUE(base.has_value());
    const auto with_dir = run({{"limit", "1"}, {"dir", "desc"}});
    ASSERT_TRUE(with_dir.has_value());
    const auto empty_sort = run({{"limit", "1"}, {"sort", ""}, {"dir", "desc"}});
    ASSERT_TRUE(empty_sort.has_value());
    const auto blank_sort = run({{"limit", "1"}, {"sort", "   "}, {"dir", "desc"}});
    ASSERT_TRUE(blank_sort.has_value());
    EXPECT_EQ(*with_dir, *base);
    EXPECT_EQ(*empty_sort, *base);
    EXPECT_EQ(*blank_sort, *base);
}

TEST_F(TdOrdersQueryTest, SortByPriceUsesNumericOrderWithOrderIdTieBreakAscending) {
    create_db();
    const std::vector<std::pair<int64_t, double>> rows = {{1, 20.0}, {2, 2.0}, {3, 2.0}, {4, 10.0}};
    for (const auto& [order_id, price] : rows) {
        OrderSeed seed;
        seed.order_id = order_id;
        seed.price = price;
        seed.time = 32400;  // 同秒：默认序 = order_id 降序
        insert_order(seed);
    }
    const auto ids_of = [](const nlohmann::json& body) {
        std::vector<int64_t> ids;
        for (const auto& item : body["items"]) {
            ids.push_back(item["order_id"].get<int64_t>());
        }
        return ids;
    };
    const auto asc = run({{"sort", "price"}, {"dir", "asc"}});
    ASSERT_TRUE(asc.has_value());
    EXPECT_EQ(ids_of(*asc), (std::vector<int64_t>{2, 3, 4, 1}));
    const auto desc = run({{"sort", "price"}, {"dir", "desc"}});
    ASSERT_TRUE(desc.has_value());
    EXPECT_EQ(ids_of(*desc), (std::vector<int64_t>{1, 4, 2, 3}));
    // 缺省 dir = asc
    const auto default_dir = run({{"sort", "price"}});
    ASSERT_TRUE(default_dir.has_value());
    EXPECT_EQ(*default_dir, *asc);
}

TEST_F(TdOrdersQueryTest, SortByOrderIdAndVolumeUseNumericComparison) {
    create_db();
    for (const int id : {2, 10, 1}) {
        OrderSeed seed;
        seed.order_id = id;
        seed.volume = id;
        seed.time = 32400;
        insert_order(seed);
    }
    const auto ids_of = [](const nlohmann::json& body) {
        std::vector<int64_t> ids;
        for (const auto& item : body["items"]) {
            ids.push_back(item["order_id"].get<int64_t>());
        }
        return ids;
    };
    const auto by_order = run({{"sort", "order_id"}, {"dir", "asc"}});
    ASSERT_TRUE(by_order.has_value());
    EXPECT_EQ(ids_of(*by_order), (std::vector<int64_t>{1, 2, 10}));
    const auto desc = run({{"sort", "order_id"}, {"dir", "desc"}});
    ASSERT_TRUE(desc.has_value());
    EXPECT_EQ(ids_of(*desc), (std::vector<int64_t>{10, 2, 1}));
    const auto by_volume = run({{"sort", "volume"}, {"dir", "asc"}});
    ASSERT_TRUE(by_volume.has_value());
    EXPECT_EQ(ids_of(*by_volume), (std::vector<int64_t>{1, 2, 10}));
}

TEST_F(TdOrdersQueryTest, SortByTextColumnsUsesUtf8ByteOrder) {
    create_db();
    struct Row {
        int64_t order_id;
        std::string account_id;
        std::string remark;
    };
    for (const Row& row : {Row{30, "ACC1", "b"}, Row{10, "ACC10", "a"}, Row{20, "ACC2", "ab"}}) {
        OrderSeed seed;
        seed.order_id = row.order_id;
        seed.account_id = row.account_id;
        seed.remark = row.remark;
        seed.time = 32400;
        insert_order(seed);
    }
    const auto ids_of = [](const nlohmann::json& body) {
        std::vector<int64_t> ids;
        for (const auto& item : body["items"]) {
            ids.push_back(item["order_id"].get<int64_t>());
        }
        return ids;
    };
    const std::vector<std::string> online = {"ACC1", "ACC10", "ACC2"};
    const auto by_account = run({{"sort", "account_id"}, {"dir", "asc"}}, online);
    ASSERT_TRUE(by_account.has_value());
    EXPECT_EQ(ids_of(*by_account), (std::vector<int64_t>{30, 10, 20}));
    const auto by_account_desc = run({{"sort", "account_id"}, {"dir", "desc"}}, online);
    ASSERT_TRUE(by_account_desc.has_value());
    EXPECT_EQ(ids_of(*by_account_desc), (std::vector<int64_t>{20, 10, 30}));
    const auto by_remark = run({{"sort", "remark"}, {"dir", "asc"}}, online);
    ASSERT_TRUE(by_remark.has_value());
    EXPECT_EQ(ids_of(*by_remark), (std::vector<int64_t>{10, 20, 30}));
}

TEST_F(TdOrdersQueryTest, SortByDirectionUsesDefinitionOrderWithUnknownAndAbnormalLast) {
    create_db();
    const std::vector<std::pair<int64_t, int>> rows = {{1, 1},    {2, -1}, {3, 0},
                                                       {4, -128}, {5, 99}, {6, 1}};
    for (const auto& [order_id, direction] : rows) {
        OrderSeed seed;
        seed.order_id = order_id;
        seed.direction = direction;
        seed.time = 32400;
        insert_order(seed);
    }
    const auto ids_of = [](const nlohmann::json& body) {
        std::vector<int64_t> ids;
        for (const auto& item : body["items"]) {
            ids.push_back(item["order_id"].get<int64_t>());
        }
        return ids;
    };
    const auto asc = run({{"sort", "direction"}, {"dir", "asc"}});
    ASSERT_TRUE(asc.has_value());
    // 定义序 Long(1) -> Short(-1) -> Net(0) -> Unknown/其它；同 rank 按 order_id ASC。
    EXPECT_EQ(ids_of(*asc), (std::vector<int64_t>{1, 6, 2, 3, 4, 5}));
    const auto desc = run({{"sort", "direction"}, {"dir", "desc"}});
    ASSERT_TRUE(desc.has_value());
    EXPECT_EQ(ids_of(*desc), (std::vector<int64_t>{4, 5, 3, 2, 1, 6}));
}

TEST_F(TdOrdersQueryTest, SortByPositionEffectUsesDefinitionOrderWithUnknownLast) {
    create_db();
    const std::vector<std::pair<int64_t, int>> rows = {{1, 0}, {2, 1},    {3, 2}, {4, 3},
                                                       {5, 4}, {6, -128}, {7, 77}};
    for (const auto& [order_id, position_effect] : rows) {
        OrderSeed seed;
        seed.order_id = order_id;
        seed.position_effect = position_effect;
        seed.time = 32400;
        insert_order(seed);
    }
    const auto ids_of = [](const nlohmann::json& body) {
        std::vector<int64_t> ids;
        for (const auto& item : body["items"]) {
            ids.push_back(item["order_id"].get<int64_t>());
        }
        return ids;
    };
    const auto asc = run({{"sort", "position_effect"}, {"dir", "asc"}});
    ASSERT_TRUE(asc.has_value());
    EXPECT_EQ(ids_of(*asc), (std::vector<int64_t>{1, 2, 3, 4, 5, 6, 7}));
    const auto desc = run({{"sort", "position_effect"}, {"dir", "desc"}});
    ASSERT_TRUE(desc.has_value());
    EXPECT_EQ(ids_of(*desc), (std::vector<int64_t>{6, 7, 5, 4, 3, 2, 1}));
}

TEST_F(TdOrdersQueryTest, SortByPriceTypeUsesDefinitionOrderWithUnknownLast) {
    create_db();
    const std::vector<std::pair<int64_t, int>> rows = {{1, 0}, {2, 1}, {3, 2},    {4, 3},
                                                       {5, 4}, {6, 5}, {7, -128}, {8, 88}};
    for (const auto& [order_id, price_type] : rows) {
        OrderSeed seed;
        seed.order_id = order_id;
        seed.price_type = price_type;
        seed.time = 32400;
        insert_order(seed);
    }
    const auto ids_of = [](const nlohmann::json& body) {
        std::vector<int64_t> ids;
        for (const auto& item : body["items"]) {
            ids.push_back(item["order_id"].get<int64_t>());
        }
        return ids;
    };
    const auto asc = run({{"sort", "price_type"}, {"dir", "asc"}});
    ASSERT_TRUE(asc.has_value());
    EXPECT_EQ(ids_of(*asc), (std::vector<int64_t>{1, 2, 3, 4, 5, 6, 7, 8}));
    const auto desc = run({{"sort", "price_type"}, {"dir", "desc"}});
    ASSERT_TRUE(desc.has_value());
    EXPECT_EQ(ids_of(*desc), (std::vector<int64_t>{7, 8, 6, 5, 4, 3, 2, 1}));
}

TEST_F(TdOrdersQueryTest, SortByStatusUsesDefinitionOrderWithUnknownLast) {
    create_db();
    const std::vector<std::pair<int64_t, int>> rows = {{1, 1}, {2, 2}, {3, 3},    {4, 4}, {5, 5},
                                                       {6, 6}, {7, 7}, {8, -128}, {9, 55}};
    for (const auto& [order_id, status] : rows) {
        OrderSeed seed;
        seed.order_id = order_id;
        seed.status = status;
        seed.time = 32400;
        insert_order(seed);
    }
    const auto ids_of = [](const nlohmann::json& body) {
        std::vector<int64_t> ids;
        for (const auto& item : body["items"]) {
            ids.push_back(item["order_id"].get<int64_t>());
        }
        return ids;
    };
    const auto asc = run({{"sort", "status"}, {"dir", "asc"}});
    ASSERT_TRUE(asc.has_value());
    EXPECT_EQ(ids_of(*asc), (std::vector<int64_t>{1, 2, 3, 4, 5, 6, 7, 8, 9}));
    const auto desc = run({{"sort", "status"}, {"dir", "desc"}});
    ASSERT_TRUE(desc.has_value());
    EXPECT_EQ(ids_of(*desc), (std::vector<int64_t>{8, 9, 7, 6, 5, 4, 3, 2, 1}));
}

TEST_F(TdOrdersQueryTest, SortByTimeUsesIntradaySecondsWithMinusOneFirstAndNightBeforeMidnight) {
    create_db();
    const std::vector<std::pair<int64_t, int>> rows = {{1, 32400}, {2, 75600}, {3, 3600}, {4, -1}};
    for (const auto& [order_id, time] : rows) {
        OrderSeed seed;
        seed.order_id = order_id;
        seed.time = time;
        insert_order(seed);
    }
    const auto ids_of = [](const nlohmann::json& body) {
        std::vector<int64_t> ids;
        for (const auto& item : body["items"]) {
            ids.push_back(item["order_id"].get<int64_t>());
        }
        return ids;
    };
    const auto asc = run({{"sort", "time"}, {"dir", "asc"}});
    ASSERT_TRUE(asc.has_value());
    // 交易日内秒：-1 < 21:00(10800) < 次日 01:00(25200) < 09:00(54000)
    EXPECT_EQ(ids_of(*asc), (std::vector<int64_t>{4, 2, 3, 1}));
    const auto desc = run({{"sort", "time"}, {"dir", "desc"}});
    ASSERT_TRUE(desc.has_value());
    EXPECT_EQ(ids_of(*desc), (std::vector<int64_t>{1, 3, 2, 4}));
}

TEST_F(TdOrdersQueryTest, SortByAvgPriceTreatsUntradedAsNull) {
    create_db();
    struct Row {
        int64_t order_id;
        int volume_traded;
        double avg_price;
    };
    for (const Row& row : {Row{1, 0, 0.0}, Row{2, 1, 10.5}, Row{3, 2, 2.25}, Row{4, 0, 99.0}}) {
        OrderSeed seed;
        seed.order_id = row.order_id;
        seed.volume_traded = row.volume_traded;
        seed.avg_price = row.avg_price;
        seed.time = 32400;
        insert_order(seed);
    }
    const auto ids_of = [](const nlohmann::json& body) {
        std::vector<int64_t> ids;
        for (const auto& item : body["items"]) {
            ids.push_back(item["order_id"].get<int64_t>());
        }
        return ids;
    };
    const auto asc = run({{"sort", "avg_price"}, {"dir", "asc"}});
    ASSERT_TRUE(asc.has_value());
    // 空值（volume_traded=0）升序最前；同为空值按 order_id ASC。
    EXPECT_EQ(ids_of(*asc), (std::vector<int64_t>{1, 4, 3, 2}));
    const auto desc = run({{"sort", "avg_price"}, {"dir", "desc"}});
    ASSERT_TRUE(desc.has_value());
    // 空值降序最后。
    EXPECT_EQ(ids_of(*desc), (std::vector<int64_t>{2, 3, 1, 4}));
}

TEST_F(TdOrdersQueryTest, SortPaginationAscDescIsLosslessWithTiesAndNullSortKeys) {
    create_db();
    struct Row {
        int64_t order_id;
        int volume_traded;
        double avg_price;
    };
    for (const Row& row : {Row{1, 0, 9.0}, Row{2, 1, 2.5}, Row{3, 1, 2.5}, Row{4, 2, 10.0},
                           Row{5, 0, 1.0}, Row{6, 1, 2.5}, Row{7, 0, 3.0}}) {
        OrderSeed seed;
        seed.order_id = row.order_id;
        seed.volume_traded = row.volume_traded;
        seed.avg_price = row.avg_price;
        seed.time = 32400;
        insert_order(seed);
    }
    const auto collect = [this](std::map<std::string, std::string> raw) {
        std::vector<int64_t> ids;
        std::optional<std::string> cursor;
        int pages = 0;
        while (true) {
            raw["limit"] = "2";
            if (cursor.has_value()) {
                raw["cursor"] = *cursor;
            }
            const auto body = run(raw);
            if (!body.has_value()) {
                ADD_FAILURE() << "page failed";
                break;
            }
            for (const auto& item : (*body)["items"]) {
                ids.push_back(item["order_id"].get<int64_t>());
            }
            ++pages;
            if ((*body)["next_cursor"].is_null()) {
                break;
            }
            cursor = (*body)["next_cursor"].get<std::string>();
            if (pages > 20) {
                ADD_FAILURE() << "runaway pagination";
                break;
            }
        }
        EXPECT_EQ(pages, 4) << "7 rows with limit 2 must take 4 pages";
        return ids;
    };
    const auto asc = collect({{"sort", "avg_price"}, {"dir", "asc"}});
    EXPECT_EQ(asc, (std::vector<int64_t>{1, 5, 7, 2, 3, 6, 4}));
    const auto desc = collect({{"sort", "avg_price"}, {"dir", "desc"}});
    EXPECT_EQ(desc, (std::vector<int64_t>{4, 2, 3, 6, 1, 5, 7}));
}

TEST_F(TdOrdersQueryTest, CursorScopeIncludesSortAndDirection) {
    create_db();
    for (int i = 0; i < 3; ++i) {
        OrderSeed seed;
        seed.order_id = 100 + i;
        seed.price = 10.0 + i;
        seed.volume = 3 - i;
        seed.time = 32400 + i;
        insert_order(seed);
    }
    const auto first = run({{"sort", "price"}, {"dir", "asc"}, {"limit", "1"}});
    ASSERT_TRUE(first.has_value());
    ASSERT_FALSE((*first)["next_cursor"].is_null());
    const auto cursor = (*first)["next_cursor"].get<std::string>();

    // 同作用域 → 续页正常
    EXPECT_TRUE(
        run({{"sort", "price"}, {"dir", "asc"}, {"limit", "1"}, {"cursor", cursor}}).has_value());
    // 跨方向 / 跨排序 / 排序游标拿到默认端点 / 默认游标拿到排序请求 → 全部 400（nullopt）。
    EXPECT_FALSE(
        run({{"sort", "price"}, {"dir", "desc"}, {"limit", "1"}, {"cursor", cursor}}).has_value());
    EXPECT_FALSE(
        run({{"sort", "volume"}, {"dir", "asc"}, {"limit", "1"}, {"cursor", cursor}}).has_value());
    EXPECT_FALSE(run({{"limit", "1"}, {"cursor", cursor}}).has_value());

    const auto default_first = run({{"limit", "1"}});
    ASSERT_TRUE(default_first.has_value());
    ASSERT_FALSE((*default_first)["next_cursor"].is_null());
    const auto default_cursor = (*default_first)["next_cursor"].get<std::string>();
    EXPECT_FALSE(
        run({{"sort", "price"}, {"dir", "asc"}, {"limit", "1"}, {"cursor", default_cursor}})
            .has_value());

    // sort 给出但 dir 缺省 = asc：与显式 dir=asc 同作用域；与 desc 不同作用域。
    const auto implicit_asc = run({{"sort", "price"}, {"limit", "1"}});
    ASSERT_TRUE(implicit_asc.has_value());
    ASSERT_FALSE((*implicit_asc)["next_cursor"].is_null());
    const auto implicit_cursor = (*implicit_asc)["next_cursor"].get<std::string>();
    EXPECT_TRUE(
        run({{"sort", "price"}, {"dir", "asc"}, {"limit", "1"}, {"cursor", implicit_cursor}})
            .has_value());
    EXPECT_FALSE(
        run({{"sort", "price"}, {"dir", "desc"}, {"limit", "1"}, {"cursor", implicit_cursor}})
            .has_value());
}

TEST_F(TdOrdersQueryTest, HistoricalModeSortScopeIncludesDateAndSort) {
    create_db();
    for (int i = 0; i < 3; ++i) {
        OrderSeed seed;
        seed.date = "20261008";
        seed.order_id = 100 + i;
        seed.price = 10.0 + i;
        seed.time = 32400 + i;
        insert_order(seed);
    }
    const auto first =
        run({{"date", "20261008"}, {"sort", "price"}, {"dir", "asc"}, {"limit", "1"}});
    ASSERT_TRUE(first.has_value());
    const auto cursor = (*first)["next_cursor"].get<std::string>();
    EXPECT_TRUE(run({{"date", "20261008"},
                     {"sort", "price"},
                     {"dir", "asc"},
                     {"limit", "1"},
                     {"cursor", cursor}})
                    .has_value());
    EXPECT_FALSE(run({{"date", "20261008"},
                      {"sort", "price"},
                      {"dir", "desc"},
                      {"limit", "1"},
                      {"cursor", cursor}})
                     .has_value());
    EXPECT_FALSE(run({{"date", "20261009"},
                      {"sort", "price"},
                      {"dir", "asc"},
                      {"limit", "1"},
                      {"cursor", cursor}})
                     .has_value());
    EXPECT_FALSE(
        run({{"sort", "price"}, {"dir", "asc"}, {"limit", "1"}, {"cursor", cursor}}).has_value());
}

TEST_F(TdOrdersQueryTest, SortKeyIsIndependentOfSortAndDirection) {
    create_db();
    for (int i = 0; i < 3; ++i) {
        OrderSeed seed;
        seed.order_id = 100 + i;
        seed.price = 10.0 + i;
        seed.time = 32400 + i;
        insert_order(seed);
    }
    const auto base = run({});
    ASSERT_TRUE(base.has_value());
    const auto sorted = run({{"sort", "price"}, {"dir", "desc"}});
    ASSERT_TRUE(sorted.has_value());
    std::map<int64_t, std::string> expected;
    for (const auto& item : (*base)["items"]) {
        expected[item["order_id"].get<int64_t>()] = item["sort_key"].get<std::string>();
    }
    ASSERT_EQ(expected.size(), 3U);
    for (const auto& item : (*sorted)["items"]) {
        EXPECT_EQ(item["sort_key"].get<std::string>(), expected[item["order_id"].get<int64_t>()]);
    }
}

}  // namespace
}  // namespace dztrader::webui
