/**
 * @file trading_sessions_test.cpp
 * @brief 行情库交易小节的 SDK 读取面（#627 接缝 5；#650 收句柄 + 删进程级缓存）
 *
 * 两层被测对象，都走真实 SQLite 临时库（不 mock）：
 *
 *   1. C API `dz_db_query_trading_sessions`：公开查询面（ABI）。断言**交易日内秒**换算、
 *      竞价窗口 `session_index` 推导与四态结局（Loaded / Missing / Invalid /
 *      SourceUnavailable），以及「收句柄」带来的两条新契约：句柄为空是参数错误、失败记忆
 *      逐句柄而不跨线程共享；
 *   2. 内部接缝默认实现 `load_trading_session_table`：框架实际走的四条降级路径，以及
 *      「非 Loaded 时表必须是内置退化表且 `is_degraded_session_table()` 判真」。
 *
 * 临时 `DZTRADER_HOME` 在 SetUp 内自管（AGENTS.md 硬门禁 2 的 SetUp 豁免）；行情库用
 * `dzmarketstore` 的 schema/种子建（同一份唯一真相源），不手写 DDL 副本。句柄走无参入口
 * `dz_db_open()`（#649）：路径只由部署环境决定，查询内部按域懒打开行情库。
 */
#include <gtest/gtest.h>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <dztrader/api.h>
#include <dztrader/bar/types.h>
#include <dztrader/bar_strategy/dependencies.h>
#include <dztrader/core/env.h>
#include <dztrader/core/path.h>
#include <dztrader/date_time/date.h>
#include <dztrader/dbschema/table_schema.h>
#include <dztrader/error_code.h>
#include <dztrader/marketstore/instrument_schema.h>
#include <dztrader/marketstore/instruments.h>
#include <dztrader/marketstore/market_db.h>

#include <sqlite3.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>

#include "test_temp_dir.h"

namespace {

namespace ms = dztrader::marketstore;
namespace deps = dztrader::bar_strategy_internal;

// 共享类型容量/枚举值（ADR 0101 决策 6：合并为单一类型，旧 `DZ_MAX_*` 宏已删除）
static_assert(dztrader::TradingSessionTable::MAX_SESSIONS == 8);
static_assert(dztrader::TradingSessionTable::MAX_AUCTIONS == 8);
static_assert(static_cast<std::int32_t>(dztrader::AuctionKind::Open) == 0);
static_assert(static_cast<std::int32_t>(dztrader::AuctionKind::Close) == 1);

class TradingSessionsApiTest : public ::testing::Test {
protected:
    void SetUp() override {
        home_ = dztrader::test::unique_temp_dir("dz_test_trading_sessions").string();
        std::filesystem::remove_all(home_);
        std::filesystem::create_directories(home_ + "/db");
        orig_home_ = dztrader::env::get("DZTRADER_HOME");
        dztrader::env::set("DZTRADER_HOME", home_);
        dztrader::paths::reset_for_test();
        market_path_ = home_ + "/db/market.db";
        db_ = dz_db_open();
        ASSERT_NE(nullptr, db_) << "dz_db_open failed: " << dz_errmsg();
    }

    void TearDown() override {
        // 句柄必须在临时目录删除之前关闭（Windows 上未释放的连接会让 remove_all 失败）。
        if (db_ != nullptr) {
            dz_db_close(db_);
            db_ = nullptr;
        }
        if (orig_home_.has_value()) {
            dztrader::env::set("DZTRADER_HOME", *orig_home_);
        } else {
            dztrader::env::unset("DZTRADER_HOME");
        }
        dztrader::paths::reset_for_test();
        std::error_code ec;
        std::filesystem::remove_all(home_, ec);
    }

    /// 建一份「master 启动期建库后」形态的行情库（四张表 + 种子；WAL）
    void create_market_db() { (void)ms::ensure_market_db(std::filesystem::path(market_path_)); }

    /// 直接对行情库执行一条 SQL（造非法数据用）
    void exec_market_sql(const std::string& sql) {
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open(market_path_.c_str(), &raw), SQLITE_OK);
        const int rc = sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr);
        sqlite3_close(raw);
        ASSERT_EQ(rc, SQLITE_OK) << "sql: " << sql;
    }

    /// 用既有写端表示层写入一条合约行（与生产 `bind_instrument` 同一份校验 / 编码）。
    void seed_instrument(const ms::InstrumentRecord& record) {
        SQLite::Database db(market_path_, SQLite::OPEN_READWRITE);
        SQLite::Statement stmt(db, dztrader::dbschema::build_upsert_sql(ms::instruments_schema()));
        ASSERT_TRUE(ms::bind_instrument(stmt, record, "dzdp_test")) << record.instrument_id;
        stmt.exec();
    }

    /// C API 查询（句柄固定为本用例的 db_）
    std::int32_t query(const char* product_id,
                       const char* exchange_id,
                       dztrader::TradingSessionTable* out) {
        return dz_db_query_trading_sessions(db_, product_id, exchange_id, out);
    }

    std::string home_;
    std::string market_path_;
    std::optional<std::string> orig_home_;
    dztrader::Database* db_ = nullptr;
};

// ============================================================
// C API：命中与时间换算
// ============================================================

/// 品种级命中：rb 的 4 段（夜盘 + 三个日盘）与 2 个开盘竞价窗口，时间换成交易日内秒
TEST_F(TradingSessionsApiTest, ProductHitConvertsClockSecondsToTradingSeconds) {
    create_market_db();
    dztrader::TradingSessionTable table{};
    ASSERT_EQ(query("rb", "SHFE", &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::Loaded))
        << dz_errmsg();
    ASSERT_EQ(table.session_count, 4);
    // 21:00–23:00 → tsec 10800–18000（18:00 锚点，夜盘跨午夜归下一交易日）
    EXPECT_EQ(table.sessions[0].begin_sec, 10800);
    EXPECT_EQ(table.sessions[0].end_sec, 18000);
    // 09:00–10:15 → 54000–58500
    EXPECT_EQ(table.sessions[1].begin_sec, 54000);
    EXPECT_EQ(table.sessions[1].end_sec, 58500);
    // 10:30–11:30 → 59400–63000
    EXPECT_EQ(table.sessions[2].begin_sec, 59400);
    EXPECT_EQ(table.sessions[2].end_sec, 63000);
    // 13:30–15:00 → 70200–75600
    EXPECT_EQ(table.sessions[3].begin_sec, 70200);
    EXPECT_EQ(table.sessions[3].end_sec, 75600);
    ASSERT_EQ(table.auction_count, 2);
    // 20:59:00–20:59:59 → 10740–10799，归属夜盘小节（index 0）
    EXPECT_EQ(table.auctions[0].kind, dztrader::AuctionKind::Open);
    EXPECT_EQ(table.auctions[0].session_index, 0);
    EXPECT_EQ(table.auctions[0].begin_sec, 10740);
    EXPECT_EQ(table.auctions[0].end_sec, 10799);
    // 08:59:00–08:59:59 → 53940–53999，归属 09:00 的小节（index 1）
    EXPECT_EQ(table.auctions[1].session_index, 1);
    EXPECT_EQ(table.auctions[1].begin_sec, 53940);
    EXPECT_EQ(table.auctions[1].end_sec, 53999);
}

/// 跨午夜换算：ag 的夜盘拆成 21:00–23:59:59 与 00:00–02:30 两行，分别落进正确 tsec
TEST_F(TradingSessionsApiTest, CrossMidnightNightSessionsConvertCorrectly) {
    create_market_db();
    dztrader::TradingSessionTable table{};
    ASSERT_EQ(query("ag", "SHFE", &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::Loaded))
        << dz_errmsg();
    ASSERT_EQ(table.session_count, 5);
    EXPECT_EQ(table.sessions[0].begin_sec, 10800);  // 21:00
    EXPECT_EQ(table.sessions[0].end_sec, 21599);    // 23:59:59
    EXPECT_EQ(table.sessions[1].begin_sec, 21600);  // 00:00（跨过午夜，tsec 继续递增）
    EXPECT_EQ(table.sessions[1].end_sec, 30600);    // 02:30
    // 08:59 竞价窗口归属 09:00 那一段（排序后 index 2）
    ASSERT_EQ(table.auction_count, 2);
    EXPECT_EQ(table.auctions[1].session_index, 2);
}

/// 交易所级默认：未在种子里的股票代码 → SSE 的 2 段 + 09:15–09:25 竞价窗口
TEST_F(TradingSessionsApiTest, ExchangeDefaultHitForStock) {
    create_market_db();
    dztrader::TradingSessionTable table{};
    ASSERT_EQ(query("600547", "SSE", &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::Loaded))
        << dz_errmsg();
    ASSERT_EQ(table.session_count, 2);
    EXPECT_EQ(table.sessions[0].begin_sec, 55800);  // 09:30
    EXPECT_EQ(table.sessions[0].end_sec, 63000);    // 11:30
    EXPECT_EQ(table.sessions[1].begin_sec, 68400);  // 13:00
    EXPECT_EQ(table.sessions[1].end_sec, 75600);    // 15:00
    ASSERT_EQ(table.auction_count, 1);
    EXPECT_EQ(table.auctions[0].begin_sec, 54900);  // 09:15
    EXPECT_EQ(table.auctions[0].end_sec, 55500);    // 09:25
    EXPECT_EQ(table.auctions[0].session_index, 0);
}

/// 命中后 `LastError` 被清空：成功路径不得留下上一次失败的错误串。
TEST_F(TradingSessionsApiTest, LoadedClearsLastError) {
    create_market_db();
    dztrader::TradingSessionTable table{};
    ASSERT_EQ(query("nope", "NOPE", &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::Missing));
    ASSERT_NE(dz_errcode(), 0);
    ASSERT_EQ(query("rb", "SHFE", &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::Loaded));
    EXPECT_EQ(dz_errcode(), 0) << dz_errmsg();
}

/// 品种级命中**优先于**交易所级默认（ADR 0071 决策 6 的查找次序）：rb 既有品种级种子，
/// SSE 又有交易所级默认；两者都传时必须取品种级的 4 段表而不是股票默认的 2 段。
TEST_F(TradingSessionsApiTest, ProductHitWinsOverExchangeDefault) {
    create_market_db();
    dztrader::TradingSessionTable table{};
    ASSERT_EQ(query("rb", "SSE", &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::Loaded))
        << dz_errmsg();
    // 品种级 rb = 4 段（夜盘 + 三个日盘）；SSE 默认只有 2 段
    EXPECT_EQ(table.session_count, 4);
    EXPECT_EQ(table.sessions[0].begin_sec, 10800);
}

/// 两个查找键都为空：跳过品种级、跳过交易所级 → Missing（不是 SourceUnavailable）
TEST_F(TradingSessionsApiTest, EmptyIdentifiersReturnMissing) {
    create_market_db();
    dztrader::TradingSessionTable table{};
    EXPECT_EQ(query(nullptr, nullptr, &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::Missing));
    EXPECT_EQ(dz_errcode(), static_cast<int32_t>(dztrader::ErrorCode::NotFound));
}

/// 只给交易所键（无品种键）时走交易所级默认：空 product + 有效 exchange
TEST_F(TradingSessionsApiTest, ExchangeOnlyLookupFallsBackToExchangeDefault) {
    create_market_db();
    dztrader::TradingSessionTable table{};
    ASSERT_EQ(query(nullptr, "SSE", &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::Loaded))
        << dz_errmsg();
    EXPECT_EQ(table.session_count, 2);
}

/// AC（#856）：证券行（`product_id` 为 NULL）经策略侧「合约元数据 → 交易小节」链路命中
/// **交易所级默认时段**——不需要为证券品种单独配小节，SSE / SZSE / BSE 的默认种子已内置。
TEST_F(TradingSessionsApiTest, SecurityRowWithoutProductIdFallsBackToExchangeDefault) {
    create_market_db();
    ms::InstrumentRecord record{};
    record.instrument_id = "600000.SSE";
    record.exchange_id = "SSE";
    record.instrument_name = "pudong development bank";
    record.product_class = "equity";
    // 证券品类没有 CTP 原生值：导入层正常排除 -> 落库 NULL（不是空串、也不是占位串）。
    record.product_id.clear();
    record.contract_size = 1;
    record.step_size = 1;
    record.price_tick = 0.01;
    record.list_date = dztrader::Date{1999, 11, 10}.days_since_epoch();
    record.last_trade_date = dztrader::Date{2026, 12, 31}.days_since_epoch();
    record.updated_at = 1757923200123;
    seed_instrument(record);

    // 策略侧第一步：从合约元数据取交易小节查找键（NULL product_id -> 空串 = 跳过品种级）。
    const deps::MetadataResult metadata = deps::load_archive_metadata(db_, "600000.SSE");
    ASSERT_EQ(deps::MetadataStatus::Loaded, metadata.status) << metadata.message;
    EXPECT_TRUE(metadata.spec.product_id.empty());
    EXPECT_EQ(metadata.spec.exchange_id, "SSE");

    // 第二步：品种级未命中 -> 回退交易所级默认（契约 instrument §5.2 的读端口径）。
    const deps::SessionTableResult sessions =
        deps::load_trading_session_table(db_, metadata.spec.product_id, metadata.spec.exchange_id);
    ASSERT_EQ(deps::SessionTableStatus::Loaded, sessions.status) << sessions.message;
    ASSERT_EQ(sessions.table.session_count, 2);
    EXPECT_EQ(sessions.table.sessions[0].begin_sec, 55800);  // 09:30
    EXPECT_EQ(sessions.table.sessions[0].end_sec, 63000);    // 11:30
    EXPECT_EQ(sessions.table.sessions[1].begin_sec, 68400);  // 13:00
    EXPECT_EQ(sessions.table.sessions[1].end_sec, 75600);    // 15:00
    ASSERT_EQ(sessions.table.auction_count, 1);
    EXPECT_EQ(sessions.table.auctions[0].begin_sec, 54900);  // 09:15
    EXPECT_EQ(sessions.table.auctions[0].end_sec, 55500);    // 09:25
}

// ============================================================
// C API：四态结局
// ============================================================

TEST_F(TradingSessionsApiTest, MissingKeyReturnsMissing) {
    create_market_db();
    dztrader::TradingSessionTable table{};
    EXPECT_EQ(query("not_a_product", "NOT_AN_EXCHANGE", &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::Missing));
    EXPECT_EQ(table.session_count, 0);
    EXPECT_EQ(table.auction_count, 0);
    // 「查无此 key」不是失败，但 detail 仍可取（直接使用本 C API 的调用方需要）
    EXPECT_EQ(dz_errcode(), static_cast<int32_t>(dztrader::ErrorCode::NotFound));
    EXPECT_NE(std::string(dz_errmsg()).find("not_a_product"), std::string::npos);
}

/// 行情库不存在：部署级降级（不是参数错误、也不是「查无此 key」）
TEST_F(TradingSessionsApiTest, MissingMarketDbIsSourceUnavailable) {
    // 不建库：句柄可正常返回，首次行情域访问才失败
    dztrader::TradingSessionTable table{};
    EXPECT_EQ(query("rb", "SHFE", &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::SourceUnavailable));
    EXPECT_EQ(dz_errcode(), static_cast<int32_t>(dztrader::ErrorCode::DbOpenFailed));
    EXPECT_EQ(table.session_count, 0);
}

/// 失败记忆是**逐句柄**的（ADR 0074 Consequences）：同句柄不重试，新句柄可恢复。
///
/// 这是 #650 删掉进程级 `PlatformDbCache` 的核心可观察后果——旧实现的 `failed` 闩锁会让
/// 整个进程在首次失败后永久降级，新句柄也救不回来。
TEST_F(TradingSessionsApiTest, FailureIsRememberedPerHandleNotPerProcess) {
    dztrader::TradingSessionTable table{};
    EXPECT_EQ(query("rb", "SHFE", &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::SourceUnavailable));
    EXPECT_EQ(dz_errcode(), static_cast<int32_t>(dztrader::ErrorCode::DbOpenFailed));

    // 库在首次失败之后才出现：同一句柄不再重试（错误被逐句柄记住）
    create_market_db();
    EXPECT_EQ(query("rb", "SHFE", &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::SourceUnavailable));

    // 失败不跨句柄共享：新句柄重新尝试即命中
    dztrader::Database* fresh = dz_db_open();
    ASSERT_NE(nullptr, fresh) << dz_errmsg();
    ASSERT_EQ(dz_db_query_trading_sessions(fresh, "rb", "SHFE", &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::Loaded))
        << dz_errmsg();
    EXPECT_EQ(table.session_count, 4);
    dz_db_close(fresh);
}

/// 线程 A 的查询失败不影响线程 B（#650 AC4：逐句柄失败记忆的并发形态）。
///
/// 两个线程**各持自己的句柄**（契约：句柄非线程安全共享，一线程一句柄），并发查询：
///   - 线程 A 用「已在库缺失时失败过」的句柄 → 仍报 `SOURCE_UNAVAILABLE`（失败被逐句柄记住，
///     不会被别人后来的成功治愈）；
///   - 线程 B 用新句柄首次访问 → 命中。
/// 若失败记忆是进程级的（旧 `PlatformDbCache` 的一次性 `failed` 闩锁），线程 B 也会被永久
/// 降级 —— 这个用例就会红。
TEST_F(TradingSessionsApiTest, FailureOnOneHandleDoesNotDegradeAnotherHandle) {
    // 句柄 A 在库存在之前首次访问 → 失败并记住（该句柄此后只在本测试的线程 A 内使用）
    dztrader::Database* failing = dz_db_open();
    ASSERT_NE(nullptr, failing) << dz_errmsg();
    dztrader::TradingSessionTable prewarm{};
    ASSERT_EQ(dz_db_query_trading_sessions(failing, "rb", "SHFE", &prewarm),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::SourceUnavailable));

    // 库建好后两个句柄并发查询（各自线程各持一个）
    create_market_db();
    dztrader::Database* healthy = dz_db_open();
    ASSERT_NE(nullptr, healthy) << dz_errmsg();

    std::int32_t status_failing = -1;
    std::int32_t status_healthy = -1;
    std::int32_t healthy_session_count = -1;
    std::thread thread_a([failing, &status_failing] {
        dztrader::TradingSessionTable table{};
        status_failing = dz_db_query_trading_sessions(failing, "rb", "SHFE", &table);
    });
    std::thread thread_b([healthy, &status_healthy, &healthy_session_count] {
        dztrader::TradingSessionTable table{};
        status_healthy = dz_db_query_trading_sessions(healthy, "rb", "SHFE", &table);
        healthy_session_count = table.session_count;
    });
    thread_a.join();
    thread_b.join();

    EXPECT_EQ(status_failing,
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::SourceUnavailable))
        << "a per-handle failure must stay on its own handle";
    EXPECT_EQ(status_healthy,
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::Loaded))
        << "another handle must not be degraded by the first one's failure";
    EXPECT_EQ(healthy_session_count, 4);

    dz_db_close(healthy);
    dz_db_close(failing);
}

TEST_F(TradingSessionsApiTest, LegacyMarketDbWithoutTablesIsSourceUnavailable) {
    // 库存在但没有任何小节表（例如手工删表/旧库）：数据源不可用，不是「查无此 key」
    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open(market_path_.c_str(), &raw), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(raw, "CREATE TABLE unrelated (id INTEGER PRIMARY KEY)", nullptr, nullptr,
                           nullptr),
              SQLITE_OK);
    sqlite3_close(raw);
    dztrader::TradingSessionTable table{};
    EXPECT_EQ(query("rb", "SHFE", &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::SourceUnavailable));
}

/// 句柄为空是**参数错误**，不是数据源不可用（与 `dz_db_query_instruments` 同口径）
TEST_F(TradingSessionsApiTest, NullHandleIsInvalidParam) {
    create_market_db();
    dztrader::TradingSessionTable table{};
    EXPECT_EQ(dz_db_query_trading_sessions(nullptr, "rb", "SHFE", &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::Invalid));
    EXPECT_EQ(dz_errcode(), static_cast<int32_t>(dztrader::ErrorCode::InvalidParam));
}

TEST_F(TradingSessionsApiTest, NullOutputIsInvalidParam) {
    create_market_db();
    EXPECT_EQ(query("rb", "SHFE", nullptr),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::Invalid));
    EXPECT_EQ(dz_errcode(), static_cast<int32_t>(dztrader::ErrorCode::InvalidParam));
}

TEST_F(TradingSessionsApiTest, OutOfRangeSecondsIsInvalid) {
    create_market_db();
    exec_market_sql(
        "UPDATE trading_session_segments SET begin_sec = 90000 WHERE key = 'rb' "
        "AND seq = 0");
    dztrader::TradingSessionTable table{};
    EXPECT_EQ(query("rb", "SHFE", &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::Invalid));
    EXPECT_EQ(dz_errcode(), static_cast<int32_t>(dztrader::ErrorCode::DbQueryFailed));
    EXPECT_EQ(table.session_count, 0);
}

TEST_F(TradingSessionsApiTest, OverlappingSessionsAreInvalid) {
    create_market_db();
    // 让第 2 段起点换算后落进夜盘小节内部（80000 = 22:13 → tsec 15200 < 18000）→ 重叠
    exec_market_sql(
        "UPDATE trading_session_segments SET begin_sec = 80000 WHERE key = 'rb' "
        "AND seq = 1");
    dztrader::TradingSessionTable table{};
    EXPECT_EQ(query("rb", "SHFE", &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::Invalid));
}

TEST_F(TradingSessionsApiTest, UnknownAuctionKindIsInvalid) {
    create_market_db();
    exec_market_sql("UPDATE auction_windows SET kind = 'lunch' WHERE key = 'rb' AND seq = 0");
    dztrader::TradingSessionTable table{};
    EXPECT_EQ(query("rb", "SHFE", &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::Invalid));
}

/// 收盘竞价（kind='close'）也支持：窗口位于小节内、按普通 tick 处理（ADR 0032 决策 5）
TEST_F(TradingSessionsApiTest, CloseAuctionWindowInsideSessionIsSupported) {
    create_market_db();
    // rb 日盘 13:30–15:00（墙钟秒 48600–54000）；收盘竞价窗口 14:45–14:59:59（53100–53999）
    exec_market_sql(
        "INSERT INTO auction_windows(key, seq, kind, begin_sec, end_sec) "
        "VALUES('rb', 9, 'close', 53100, 53999)");
    dztrader::TradingSessionTable table{};
    ASSERT_EQ(query("rb", "SHFE", &table),
              static_cast<std::int32_t>(dztrader::TradingSessionQueryStatus::Loaded))
        << dz_errmsg();
    ASSERT_EQ(table.auction_count, 3);
    // 按交易日内秒排序后，收盘竞价排在两个开盘竞价之后（74700）
    EXPECT_EQ(table.auctions[2].kind, dztrader::AuctionKind::Close);
    EXPECT_EQ(table.auctions[2].begin_sec, 74700);
    EXPECT_EQ(table.auctions[2].end_sec, 75599);
    // 归属 13:30–15:00 那一段（rb 夜盘之后第 4 段，下标 3）
    EXPECT_EQ(table.auctions[2].session_index, 3);
}

// ============================================================
// 内部接缝默认实现（框架实际路径）：Loaded / Missing / Invalid / SourceUnavailable
// ============================================================

TEST_F(TradingSessionsApiTest, SeamProductHitLoaded) {
    create_market_db();
    const deps::SessionTableResult result = deps::load_trading_session_table(db_, "rb", "SHFE");
    ASSERT_EQ(result.status, deps::SessionTableStatus::Loaded);
    EXPECT_TRUE(result.table.valid());
    EXPECT_EQ(result.table.session_count, 4);
    EXPECT_FALSE(dztrader::is_degraded_session_table(result.table));
}

TEST_F(TradingSessionsApiTest, SeamExchangeDefaultLoaded) {
    create_market_db();
    const deps::SessionTableResult result = deps::load_trading_session_table(db_, "600547", "SSE");
    ASSERT_EQ(result.status, deps::SessionTableStatus::Loaded);
    EXPECT_EQ(result.table.session_count, 2);
    EXPECT_EQ(result.table.auction_count, 1);
}

TEST_F(TradingSessionsApiTest, SeamMissingFallsBackToBuiltinTable) {
    create_market_db();
    const deps::SessionTableResult result =
        deps::load_trading_session_table(db_, "not_a_product", "NOT_AN_EXCHANGE");
    ASSERT_EQ(result.status, deps::SessionTableStatus::Missing);
    EXPECT_TRUE(dztrader::is_degraded_session_table(result.table));
    EXPECT_FALSE(result.message.empty());
}

TEST_F(TradingSessionsApiTest, SeamInvalidFallsBackToBuiltinTable) {
    create_market_db();
    exec_market_sql(
        "UPDATE trading_session_segments SET begin_sec = 90000 WHERE key = 'rb' "
        "AND seq = 0");
    const deps::SessionTableResult result = deps::load_trading_session_table(db_, "rb", "SHFE");
    ASSERT_EQ(result.status, deps::SessionTableStatus::Invalid);
    EXPECT_TRUE(dztrader::is_degraded_session_table(result.table));
    EXPECT_FALSE(result.message.empty());
}

TEST_F(TradingSessionsApiTest, SeamSourceUnavailableFallsBackToBuiltinTable) {
    // 不建行情库：部署级降级
    const deps::SessionTableResult result = deps::load_trading_session_table(db_, "rb", "SHFE");
    ASSERT_EQ(result.status, deps::SessionTableStatus::SourceUnavailable);
    EXPECT_TRUE(dztrader::is_degraded_session_table(result.table));
    EXPECT_FALSE(result.message.empty());
}

/// 句柄不可用（`nullptr`）：默认 loader 直接按 `SourceUnavailable` 降级，不调用 C API
TEST_F(TradingSessionsApiTest, SeamNullHandleIsSourceUnavailable) {
    create_market_db();
    const deps::SessionTableResult result = deps::load_trading_session_table(nullptr, "rb", "SHFE");
    ASSERT_EQ(result.status, deps::SessionTableStatus::SourceUnavailable);
    EXPECT_TRUE(dztrader::is_degraded_session_table(result.table));
    EXPECT_FALSE(result.message.empty());
}

}  // namespace
