/**
 * @file db_handle_lazy_test.cpp
 * @brief SDK 无参打开入口与「按域懒打开」句柄（ADR 0074 决策 1/2；#647）
 *
 * 只断言对外可观察行为：句柄能否返回、首个查询的结局与错误码、库文件是否被占用、
 * 白名单是否按域隔离、多句柄是否互不干扰。不测「开了几个连接」这类实现细节。
 *
 * 覆盖的 AC（#647）：
 *   - 无参入口返回的句柄不打开任何数据库文件；
 *   - 第一次访问某域时才打开对应库（建库发生在打开句柄之后，首查仍成功）；
 *   - 关闭句柄释放它已打开的全部库（访问两个域后关闭，部署目录可整目录删除）；
 *   - schema 白名单拆两份、每库只注册自己那份，跨域查询在查询前以
 *     「collection not registered」失败；
 *   - 多线程各持一个句柄互不干扰。
 *
 * 旧的显式路径入口与默认库入口仍可用：「既有全部 SDK 测试零修改通过」由 gate test 保证，
 * 本文件不重复覆盖（只在夹具里用旧入口建库，与生产建库同路径）。
 */
#include <gtest/gtest.h>

#include <dztrader/api.h>
#include <dztrader/core/exception.h>
#include <dztrader/date_time/date_time.h>
#include <dztrader/db/database.h>
#include <dztrader/error.h>
#include <dztrader/marketstore/instruments.h>
#include <dztrader/marketstore/market_db.h>
#include <dztrader/tdstore/trade_db.h>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "db_database.h"
#include "scoped_home.h"
#include "td_instrument_query.h"
#include "td_schema.h"

namespace {

/// 交易日字面量助手: `day(2026, 9, 1)` = 距纪元天数 (DzDate)
DzDate day(int y, int m, int d) {
    return dztrader::Date::from_year_month_day(y, m, d).days_since_epoch();
}

/// 无参入口 + 按域懒打开。临时 `DZTRADER_HOME` 用共享 `ScopedHome`（AGENTS 硬门禁 2 的
/// SetUp 豁免）；库由两个存储层的建库门面创建（与 master 同路径，不手写 DDL 副本）。
class DbHandleLazyTest : public ::testing::Test {
protected:
    void SetUp() override {
        home_ = std::make_unique<dztrader::test::ScopedHome>("dz_test_db_handle_lazy");
        std::filesystem::create_directories(db_dir());
    }

    // 句柄必须在用例内关闭：Windows 上未释放的连接会让 ScopedHome 删不掉临时目录。
    void TearDown() override { home_.reset(); }

    [[nodiscard]] std::filesystem::path db_dir() const { return home_->home() / "db"; }
    [[nodiscard]] std::string trade_db_path() const { return (db_dir() / "trade.db").string(); }
    [[nodiscard]] std::string market_db_path() const { return (db_dir() / "market.db").string(); }

    /// 建交易库（tdstore 建库门面）并写一行委托（account=A / order_id=1001）
    void create_trade_db() {
        (void)dztrader::tdstore::ensure_trade_db(trade_db_path());
        SQLite::Database db(trade_db_path(), SQLite::OPEN_READWRITE);
        SQLite::Statement insert(
            db,
            "INSERT INTO orders (account_id, date, order_id, instrument_id, exchange_id,"
            " direction, status, price, volume, seq, gateway)"
            " VALUES ('A', '20260901', 1001, 'rb2601', 'SHFE', '0', 'a', 3800.5, 2, 1,"
            " 'dztd_test')");
        insert.exec();
    }

    /// 建行情库（master 建库门面）并写一条合约（rb2601 / price_tick=0.5）
    void create_market_db() {
        (void)dztrader::marketstore::ensure_market_db(std::filesystem::path(market_db_path()));
        auto database = dztrader::db::Database::open(
            dztrader::db::Config{.backend = "sqlite", .options = {{"path", market_db_path()}}},
            dztrader::db::market_schemas());
        auto session = database->session();
        dztrader::marketstore::InstrumentRecord record{};
        record.instrument_id = "rb2601";
        record.exchange_id = "SHFE";
        record.product_class = "futures";
        record.contract_size = 10;
        record.step_size = 1;
        record.price_tick = 0.5;
        record.list_date = day(2025, 1, 2);
        record.last_trade_date = day(2026, 12, 31);
        record.updated_at = 1757923200123;  // 2025-09-15T08:00:00Z
        const std::span<const dztrader::marketstore::InstrumentRecord> records{&record, 1};
        dztrader::strategy_api_internal::upsert_instruments(*session, records, "dztd_test");
    }

    /// 查询委托: 恰好一行 order_id=1001（列序 2 = order_id，见 C API 列承诺）
    static bool query_single_order(DzDatabase* db) {
        DzResultSet* rs = dz_db_query_order(db, "A", nullptr, day(2026, 9, 1));
        const bool ok = rs != nullptr && dz_resultset_status(rs) == 0 && dz_resultset_next(rs) &&
                        dz_resultset_get_int64(rs, 2) == 1001 && !dz_resultset_next(rs);
        if (rs != nullptr) {
            dz_resultset_close(rs);
        }
        return ok;
    }

    /// 查询合约: rb2601 的 price_tick=0.5
    static bool query_single_instrument(DzDatabase* db) {
        DzResultSet* rs = dz_db_query_instruments(db, "rb2601", "instrument_id,price_tick");
        const bool ok = rs != nullptr && dz_resultset_status(rs) == 0 &&
                        dz_resultset_column_count(rs) == 2 && dz_resultset_next(rs) &&
                        std::string(dz_resultset_get_string(rs, 0)) == "rb2601" &&
                        dz_resultset_get_float64(rs, 1) == 0.5 && !dz_resultset_next(rs);
        if (rs != nullptr) {
            dz_resultset_close(rs);
        }
        return ok;
    }

    /// 跨域查询必须在**查询前**被白名单拒绝（不落到 SQL、不以 no such table 出现）
    static void expect_collection_not_registered(dztrader::db::Session& session,
                                                 const char* collection) {
        try {
            (void)session.find(collection);
            FAIL() << "cross-domain collection must be rejected before query | collection="
                   << collection;
        } catch (const dztrader::Exception& e) {
            EXPECT_EQ(DZ_EC_DB_QUERY_FAILED, e.code()) << "collection=" << collection;
            EXPECT_NE(std::string::npos, std::string(e.what()).find("collection not registered"))
                << e.what();
        }
    }

    std::unique_ptr<dztrader::test::ScopedHome> home_;
};

// AC1: 无参入口返回空句柄——不打开任何库、不要求库存在、不创建文件。
TEST_F(DbHandleLazyTest, OpenLazyDoesNotOpenAnyLibrary) {
    DzDatabase* db = dz_db_open_lazy();
    ASSERT_NE(nullptr, db) << dz_errmsg();
    // 两个库都还不存在也能拿到句柄 = 打开入口没有连任何库；db 目录仍为空 = 没建任何文件。
    EXPECT_FALSE(std::filesystem::exists(trade_db_path()));
    EXPECT_FALSE(std::filesystem::exists(market_db_path()));
    EXPECT_TRUE(std::filesystem::is_empty(db_dir()));
    dz_db_close(db);
}

// AC2: 第一次访问某域时才打开对应库——句柄打开之后才建库，首个查询仍能看到。
TEST_F(DbHandleLazyTest, FirstAccessAfterOpenSeesNewlyCreatedLibraries) {
    DzDatabase* db = dz_db_open_lazy();
    ASSERT_NE(nullptr, db) << dz_errmsg();
    // 句柄打开时两个库都还不存在；若实现在 open 时就建立连接，下面的查询必然失败。
    create_trade_db();
    create_market_db();
    EXPECT_TRUE(query_single_order(db)) << dz_errmsg();
    EXPECT_TRUE(query_single_instrument(db)) << dz_errmsg();
    dz_db_close(db);
}

// 单域策略不被另一个库的不可用牵连（ADR 0074 决策 1 的理由）：交易域可用、行情域缺失时
// 委托查询照常成功，行情域查询明确失败。
TEST_F(DbHandleLazyTest, DomainsAreIndependent) {
    create_trade_db();
    DzDatabase* db = dz_db_open_lazy();
    ASSERT_NE(nullptr, db) << dz_errmsg();
    EXPECT_TRUE(query_single_order(db)) << dz_errmsg();
    EXPECT_EQ(nullptr, dz_db_query_instruments(db, nullptr, nullptr));
    EXPECT_EQ(DZ_EC_DB_OPEN_FAILED, dz_errcode());
    // 行情域打开失败没有污染交易域
    EXPECT_TRUE(query_single_order(db)) << dz_errmsg();
    dz_db_close(db);
}

// 空槽访问失败是「数据源不可用」，不是参数错误；错误码与既有入口同语义。
TEST_F(DbHandleLazyTest, MissingLibraryFailsWithOpenError) {
    DzDatabase* db = dz_db_open_lazy();
    ASSERT_NE(nullptr, db) << dz_errmsg();
    EXPECT_EQ(nullptr, dz_db_query_order(db, "A", nullptr, day(2026, 9, 1)));
    EXPECT_EQ(DZ_EC_DB_OPEN_FAILED, dz_errcode());
    EXPECT_EQ(nullptr, dz_db_query_instruments(db, nullptr, nullptr));
    EXPECT_EQ(DZ_EC_DB_OPEN_FAILED, dz_errcode());
    dz_db_close(db);
}

// 失败是逐句柄的（ADR 0074 Consequences）：同一句柄不重试，新句柄可恢复。
TEST_F(DbHandleLazyTest, FailedDomainIsRememberedPerHandle) {
    DzDatabase* failed = dz_db_open_lazy();
    ASSERT_NE(nullptr, failed) << dz_errmsg();
    EXPECT_EQ(nullptr, dz_db_query_order(failed, "A", nullptr, day(2026, 9, 1)));
    EXPECT_EQ(DZ_EC_DB_OPEN_FAILED, dz_errcode());

    create_trade_db();  // 库在首次失败之后才出现
    // 同一句柄不再重试：错误被逐句柄记住（重试要新开句柄）
    EXPECT_EQ(nullptr, dz_db_query_order(failed, "A", nullptr, day(2026, 9, 1)));
    EXPECT_EQ(DZ_EC_DB_OPEN_FAILED, dz_errcode());
    dz_db_close(failed);

    // 失败不跨句柄共享：新句柄重新尝试即成功
    DzDatabase* fresh = dz_db_open_lazy();
    ASSERT_NE(nullptr, fresh) << dz_errmsg();
    EXPECT_TRUE(query_single_order(fresh)) << dz_errmsg();
    dz_db_close(fresh);
}

// AC4: 白名单拆两份、每库只注册自己那份；跨域查询在查询前以「集合未注册」失败。
TEST_F(DbHandleLazyTest, SchemaWhitelistIsSplitPerDomain) {
    // 拆分本身：交易域四张交易表（不含合约表）/ 行情域合约表（不含交易表）
    const std::span<const dztrader::db::ResourceSchema> trade = dztrader::db::td_schemas();
    ASSERT_EQ(4u, trade.size());
    for (const dztrader::db::ResourceSchema& schema : trade) {
        EXPECT_NE("instruments", std::string(schema.name));
    }
    const std::span<const dztrader::db::ResourceSchema> market = dztrader::db::market_schemas();
    ASSERT_EQ(1u, market.size());
    EXPECT_EQ("instruments", std::string(market.front().name));

    // 句柄的真实连接只认自己那份：跨域查询在查询前失败，不会落到 SQL
    create_trade_db();
    create_market_db();
    DzDatabase* db = dz_db_open_lazy();
    ASSERT_NE(nullptr, db) << dz_errmsg();
    dztrader::db::Session& trade_db_session = dztrader::strategy_api_internal::trade_session(*db);
    dztrader::db::Session& market_db_session = dztrader::strategy_api_internal::market_session(*db);
    expect_collection_not_registered(trade_db_session, "instruments");
    expect_collection_not_registered(market_db_session, "orders");
    dz_db_close(db);
}

// AC3: 关闭句柄释放它已打开的全部库——访问两个域后关闭，无遗留文件句柄/锁。
TEST_F(DbHandleLazyTest, CloseReleasesAllOpenedLibraries) {
    create_trade_db();
    create_market_db();
    DzDatabase* db = dz_db_open_lazy();
    ASSERT_NE(nullptr, db) << dz_errmsg();
    ASSERT_TRUE(query_single_order(db)) << dz_errmsg();
    ASSERT_TRUE(query_single_instrument(db)) << dz_errmsg();
    dz_db_close(db);

    // 没有遗留文件句柄: 整个部署目录可一次性删除（Windows 上被占用会失败）。
    std::error_code ec;
    const bool removed = std::filesystem::remove_all(home_->home(), ec);
    EXPECT_TRUE(removed) << "close must release every opened db | path=" << home_->home()
                         << " error=" << ec.message();
    EXPECT_FALSE(std::filesystem::exists(home_->home()));
}

// AC: 多线程各持一个句柄互不干扰（句柄内连接非线程安全，一线程一句柄是契约用法）。
TEST_F(DbHandleLazyTest, ConcurrentHandlesAreIndependent) {
    create_trade_db();
    create_market_db();

    constexpr int kThreads = 4;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&failures] {
            DzDatabase* db = dz_db_open_lazy();
            if (db == nullptr) {
                ++failures;
                return;
            }
            if (!query_single_order(db) || !query_single_instrument(db)) {
                ++failures;
            }
            dz_db_close(db);
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    EXPECT_EQ(0, failures.load()) << "handles must be independent across threads";
}

}  // namespace
