/**
 * @file db_handle_lazy_test.cpp
 * @brief SDK 无参打开入口与「按域懒打开」句柄（ADR 0074 决策 1/2；#647）
 *
 * 只断言对外可观察行为：句柄能否返回、首个查询的结局与错误码、库文件是否被占用、
 * 多句柄是否互不干扰。唯一例外是白名单拆分：白名单内容没有公开观测面（C API 按
 * 函数名路由到域），该用例直接断言 SDK 私有 DB 层的投影契约 + 句柄真实连接的跨域拒绝。
 *
 * 覆盖的 AC（#647）：
 *   - 无参入口返回的句柄不打开任何数据库文件；
 *   - 第一次访问某域时才打开对应库（建库发生在打开句柄之后，首查仍成功）；
 *   - 关闭句柄释放它已打开的全部库（访问两个域后关闭，部署目录可整目录删除）；
 *   - schema 白名单拆两份、每库只注册自己那份，跨域查询在查询前以
 *     「collection not registered」失败；
 *   - 多线程各持一个句柄互不干扰。
 *
 * #649 起公开面只有这一个无参打开入口；本文件只按生产建库门面建库。
 */
#include <gtest/gtest.h>

#include <dztrader/api.h>
#include <dztrader/core/exception.h>
#include <dztrader/date_time/date_time.h>
#include <dztrader/db/database.h>
#include <dztrader/error_code.h>
#include <dztrader/marketstore/instruments.h>
#include <dztrader/marketstore/market_db.h>
#include <dztrader/tdstore/trade_db.h>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <set>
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

/// 交易日字面量助手: `day(2026, 9, 1)` = 距纪元天数（C ABI 的 `int32_t date` 参数与 DB 的
/// `int32_t` 日期列；`Date` 到线上整数的换算在此显式完成）
int32_t day(int y, int m, int d) {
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
        auto database = dztrader::db::DatabaseBackend::open(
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
    static bool query_single_order(dztrader::Database* db) {
        dztrader::ResultSet* rs = dz_db_query_order(db, "A", nullptr, day(2026, 9, 1));
        const bool ok = rs != nullptr && dz_resultset_status(rs) == 0 && dz_resultset_next(rs) &&
                        dz_resultset_get_int64(rs, 2) == 1001 && !dz_resultset_next(rs);
        if (rs != nullptr) {
            dz_resultset_close(rs);
        }
        return ok;
    }

    /// 查询合约: rb2601 的 price_tick=0.5
    static bool query_single_instrument(dztrader::Database* db) {
        dztrader::ResultSet* rs = dz_db_query_instruments(db, "rb2601", "instrument_id,price_tick");
        const bool ok = rs != nullptr && dz_resultset_status(rs) == 0 &&
                        dz_resultset_column_count(rs) == 2 && dz_resultset_next(rs) &&
                        std::string(dz_resultset_get_string(rs, 0)) == "rb2601" &&
                        dz_resultset_get_float64(rs, 1) == 0.5 && !dz_resultset_next(rs);
        if (rs != nullptr) {
            dz_resultset_close(rs);
        }
        return ok;
    }

#if defined(__linux__)
    /// 当前进程打开的、指向该库文件的 fd 数（含 `-wal` / `-shm` 伴生文件）。
    ///
    /// Linux 用 `/proc/self/fd` 观察「关闭后无遗留文件句柄」；Windows 没有等价的可移植
    /// 观测面，由用例末尾 `remove_all` 的占用语义覆盖（打开中的库文件删不掉）。
    static int open_db_fd_count(const std::filesystem::path& db_path) {
        const std::string prefix = db_path.filename().string();
        int count = 0;
        std::error_code ec;
        for (const std::filesystem::directory_entry& entry :
             std::filesystem::directory_iterator("/proc/self/fd", ec)) {
            const std::filesystem::path target = std::filesystem::read_symlink(entry.path(), ec);
            if (ec) {
                ec.clear();
                continue;
            }
            if (target.filename().string().rfind(prefix, 0) == 0) {
                ++count;
            }
        }
        return count;
    }
#endif

    /// 跨域查询必须在**查询前**被白名单拒绝（不落到 SQL、不以 no such table 出现）
    static void expect_collection_not_registered(dztrader::db::Session& session,
                                                 const char* collection) {
        try {
            (void)session.find(collection);
            FAIL() << "cross-domain collection must be rejected before query | collection="
                   << collection;
        } catch (const dztrader::Exception& e) {
            EXPECT_EQ(dztrader::ErrorCode::DbQueryFailed, e.code()) << "collection=" << collection;
            EXPECT_NE(std::string::npos, std::string(e.what()).find("collection not registered"))
                << e.what();
        }
    }

    std::unique_ptr<dztrader::test::ScopedHome> home_;
};

// AC1: 无参入口返回空句柄——不打开任何库、不要求库存在、不创建文件。
TEST_F(DbHandleLazyTest, OpenLazyDoesNotOpenAnyLibrary) {
    dztrader::Database* db = dz_db_open();
    ASSERT_NE(nullptr, db) << dz_errmsg();
    // 两个库都还不存在也能拿到句柄 = 打开入口没有连任何库；db 目录仍为空 = 没建任何文件。
    EXPECT_FALSE(std::filesystem::exists(trade_db_path()));
    EXPECT_FALSE(std::filesystem::exists(market_db_path()));
    EXPECT_TRUE(std::filesystem::is_empty(db_dir()));
    dz_db_close(db);
}

// AC2: 第一次访问某域时才打开对应库——句柄打开之后才建库，首个查询仍能看到。
TEST_F(DbHandleLazyTest, FirstAccessAfterOpenSeesNewlyCreatedLibraries) {
    dztrader::Database* db = dz_db_open();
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
    dztrader::Database* db = dz_db_open();
    ASSERT_NE(nullptr, db) << dz_errmsg();
    EXPECT_TRUE(query_single_order(db)) << dz_errmsg();
    EXPECT_EQ(nullptr, dz_db_query_instruments(db, nullptr, nullptr));
    EXPECT_EQ(static_cast<int32_t>(dztrader::ErrorCode::DbOpenFailed), dz_errcode());
    // 行情域打开失败没有污染交易域
    EXPECT_TRUE(query_single_order(db)) << dz_errmsg();
    dz_db_close(db);
}

// 空槽访问失败是「数据源不可用」，不是参数错误；错误码与既有入口同语义。
TEST_F(DbHandleLazyTest, MissingLibraryFailsWithOpenError) {
    dztrader::Database* db = dz_db_open();
    ASSERT_NE(nullptr, db) << dz_errmsg();
    EXPECT_EQ(nullptr, dz_db_query_order(db, "A", nullptr, day(2026, 9, 1)));
    EXPECT_EQ(static_cast<int32_t>(dztrader::ErrorCode::DbOpenFailed), dz_errcode());
    EXPECT_EQ(nullptr, dz_db_query_instruments(db, nullptr, nullptr));
    EXPECT_EQ(static_cast<int32_t>(dztrader::ErrorCode::DbOpenFailed), dz_errcode());
    dz_db_close(db);
}

// 失败是逐句柄的（ADR 0074 Consequences）：同一句柄不重试，新句柄可恢复。
TEST_F(DbHandleLazyTest, FailedDomainIsRememberedPerHandle) {
    dztrader::Database* failed = dz_db_open();
    ASSERT_NE(nullptr, failed) << dz_errmsg();
    EXPECT_EQ(nullptr, dz_db_query_order(failed, "A", nullptr, day(2026, 9, 1)));
    EXPECT_EQ(static_cast<int32_t>(dztrader::ErrorCode::DbOpenFailed), dz_errcode());

    create_trade_db();  // 库在首次失败之后才出现
    // 同一句柄不再重试：错误被逐句柄记住（重试要新开句柄）
    EXPECT_EQ(nullptr, dz_db_query_order(failed, "A", nullptr, day(2026, 9, 1)));
    EXPECT_EQ(static_cast<int32_t>(dztrader::ErrorCode::DbOpenFailed), dz_errcode());
    dz_db_close(failed);

    // 失败不跨句柄共享：新句柄重新尝试即成功
    dztrader::Database* fresh = dz_db_open();
    ASSERT_NE(nullptr, fresh) << dz_errmsg();
    EXPECT_TRUE(query_single_order(fresh)) << dz_errmsg();
    dz_db_close(fresh);
}

// AC4: 白名单拆两份、每库只注册自己那份；跨域查询在查询前以「集合未注册」失败。
//
// 白名单内容没有公开观测面（C API 按函数名路由到域），这一条直接断言 SDK 私有 DB 层的
// 投影契约；句柄的真实连接再验证跨域拒绝，两者合起来才是 AC4 的完整语义。
TEST_F(DbHandleLazyTest, SchemaWhitelistIsSplitPerDomain) {
    // 交易域 = 恰好六张交易表（不含合约表；#933 新增 transfer_serials）
    std::set<std::string> trade_tables;
    for (const dztrader::db::ResourceSchema& schema : dztrader::db::td_schemas()) {
        trade_tables.insert(std::string(schema.name));
    }
    const std::set<std::string> expected_trade{
        "orders",          "positions", "trades", "trading_accounts", "settlement_statements",
        "transfer_serials"};
    EXPECT_EQ(expected_trade, trade_tables);

    // 行情域 = 行情库的四张表（合约表 + 交易小节三表，#650 起小节表接进句柄），
    // 且不含任何交易表
    std::set<std::string> market_tables;
    for (const dztrader::db::ResourceSchema& schema : dztrader::db::market_schemas()) {
        market_tables.insert(std::string(schema.name));
    }
    const std::set<std::string> expected_market{
        "instruments",
        "trading_sessions",
        "trading_session_segments",
        "auction_windows",
    };
    EXPECT_EQ(expected_market, market_tables);
    for (const std::string& trade_table : expected_trade) {
        EXPECT_FALSE(market_tables.contains(trade_table)) << trade_table;
    }

    // 句柄的真实连接只认自己那份：跨域查询在查询前失败，不会落到 SQL
    create_trade_db();
    create_market_db();
    dztrader::Database* db = dz_db_open();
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
    dztrader::Database* db = dz_db_open();
    ASSERT_NE(nullptr, db) << dz_errmsg();
    ASSERT_TRUE(query_single_order(db)) << dz_errmsg();
    ASSERT_TRUE(query_single_instrument(db)) << dz_errmsg();

#if defined(__linux__)
    // 访问两个域后各自建立了连接（Linux 可直接观察文件句柄）
    ASSERT_GE(open_db_fd_count(trade_db_path()), 1);
    ASSERT_GE(open_db_fd_count(market_db_path()), 1);
#endif

    dz_db_close(db);

#if defined(__linux__)
    // 关闭后不得残留指向两个库（含 -wal / -shm）的文件句柄
    EXPECT_EQ(0, open_db_fd_count(trade_db_path())) << "closed handle leaked trade.db file handles";
    EXPECT_EQ(0, open_db_fd_count(market_db_path()))
        << "closed handle leaked market.db file handles";
#endif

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
            dztrader::Database* db = dz_db_open();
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
