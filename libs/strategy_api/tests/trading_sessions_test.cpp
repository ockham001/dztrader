/**
 * @file trading_sessions_test.cpp
 * @brief platform.db 交易小节的 SDK 读取面（#627 接缝 5）
 *
 * 两层被测对象，都走真实 SQLite 临时库（不 mock）：
 *
 *   1. C API `dz_db_query_trading_sessions`：公开查询面（ABI）。断言**交易日内秒**换算、
 *      竞价窗口 `session_index` 推导与四态结局（Loaded / Missing / Invalid /
 *      SourceUnavailable）；
 *   2. 内部接缝默认实现 `load_trading_session_table`：框架实际走的四条降级路径，以及
 *      「非 Loaded 时表必须是内置退化表且 `is_degraded_session_table()` 判真」。
 *
 * 临时 `DZTRADER_HOME` 在 SetUp 内自管（AGENTS.md 硬门禁 2 的 SetUp 豁免）；platform.db
 * 用 `dzplatformstore` 的 schema/种子建（同一份唯一真相源），不手写 DDL 副本。
 */
#include <gtest/gtest.h>

#include <dztrader/api.h>
#include <dztrader/bar/types.h>
#include <dztrader/bar_strategy/dependencies.h>
#include <dztrader/core/env.h>
#include <dztrader/core/path.h>
#include <dztrader/error.h>
#include <dztrader/platformstore/trading_sessions.h>

#include <sqlite3.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

#include "test_temp_dir.h"
#include "trading_sessions.h"

namespace {

namespace ps = dztrader::platformstore;
namespace deps = dztrader::bar_strategy_internal;

// C ABI 容量与 SDK POD 容量必须一致（两个头都公开，改一处漏一处会静默截断）
static_assert(DZ_MAX_TRADING_SESSIONS == dztrader::bar::TradingSessionTable::MAX_SESSIONS);
static_assert(DZ_MAX_AUCTION_WINDOWS == dztrader::bar::TradingSessionTable::MAX_AUCTIONS);
static_assert(DZ_AUCTION_OPEN == static_cast<std::int32_t>(dztrader::bar::AuctionKind::Open));

class TradingSessionsApiTest : public ::testing::Test {
protected:
    void SetUp() override {
        home_ = dztrader::test::unique_temp_dir("dz_test_trading_sessions").string();
        std::filesystem::remove_all(home_);
        std::filesystem::create_directories(home_ + "/db");
        orig_home_ = dztrader::env::get("DZTRADER_HOME");
        dztrader::env::set("DZTRADER_HOME", home_);
        dztrader::paths::reset_for_test();
        dztrader::strategy_api_internal::reset_platform_db_cache_for_test();
        platform_path_ = home_ + "/db/platform.db";
    }

    void TearDown() override {
        // 释放进程级只读连接（否则 Windows 上连接占住临时目录，remove_all 失败）
        dztrader::strategy_api_internal::reset_platform_db_cache_for_test();
        if (orig_home_.has_value()) {
            dztrader::env::set("DZTRADER_HOME", *orig_home_);
        } else {
            dztrader::env::unset("DZTRADER_HOME");
        }
        dztrader::paths::reset_for_test();
        std::error_code ec;
        std::filesystem::remove_all(home_, ec);
    }

    /// 建一份「dzweb 首次建库后」形态的 platform.db（schema + 种子）
    void create_platform_db() {
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open(platform_path_.c_str(), &raw), SQLITE_OK);
        ASSERT_NE(raw, nullptr);
        ASSERT_NO_THROW(ps::create_trading_session_schema(raw));
        ASSERT_NO_THROW(ps::seed_trading_sessions(raw));
        sqlite3_close(raw);
    }

    /// 直接对 platform.db 执行一条 SQL（造非法数据用）
    void exec_platform_sql(const std::string& sql) {
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open(platform_path_.c_str(), &raw), SQLITE_OK);
        const int rc = sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr);
        sqlite3_close(raw);
        ASSERT_EQ(rc, SQLITE_OK) << "sql: " << sql;
    }

    std::string home_;
    std::string platform_path_;
    std::optional<std::string> orig_home_;
};

// ============================================================
// C API：命中与时间换算
// ============================================================

/// 品种级命中：rb 的 4 段（夜盘 + 三个日盘）与 2 个开盘竞价窗口，时间换成交易日内秒
TEST_F(TradingSessionsApiTest, ProductHitConvertsClockSecondsToTradingSeconds) {
    create_platform_db();
    DzTradingSessionTable table{};
    ASSERT_EQ(dz_db_query_trading_sessions("rb", "SHFE", &table), DZ_TRADING_SESSION_LOADED)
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
    EXPECT_EQ(table.auctions[0].kind, DZ_AUCTION_OPEN);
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
    create_platform_db();
    DzTradingSessionTable table{};
    ASSERT_EQ(dz_db_query_trading_sessions("ag", "SHFE", &table), DZ_TRADING_SESSION_LOADED)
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
    create_platform_db();
    DzTradingSessionTable table{};
    ASSERT_EQ(dz_db_query_trading_sessions("600547", "SSE", &table), DZ_TRADING_SESSION_LOADED)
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

// ============================================================
// C API：四态结局
// ============================================================

TEST_F(TradingSessionsApiTest, MissingKeyReturnsMissing) {
    create_platform_db();
    DzTradingSessionTable table{};
    EXPECT_EQ(dz_db_query_trading_sessions("not_a_product", "NOT_AN_EXCHANGE", &table),
              DZ_TRADING_SESSION_MISSING);
    EXPECT_EQ(table.session_count, 0);
    EXPECT_EQ(table.auction_count, 0);
    // 「查无此 key」不是失败，但 detail 仍可取（直接使用本 C API 的调用方需要）
    EXPECT_EQ(dz_errcode(), DZ_EC_NOT_FOUND);
    EXPECT_NE(std::string(dz_errmsg()).find("not_a_product"), std::string::npos);
}

TEST_F(TradingSessionsApiTest, MissingPlatformDbIsSourceUnavailableAndOpensOnlyOnce) {
    // 库不存在：部署级降级；且同一路径只尝试打开一次（重启进程才重试）
    DzTradingSessionTable table{};
    EXPECT_EQ(dz_db_query_trading_sessions("rb", "SHFE", &table),
              DZ_TRADING_SESSION_SOURCE_UNAVAILABLE);
    EXPECT_EQ(dz_errcode(), DZ_EC_DB_OPEN_FAILED);
    EXPECT_EQ(dz_db_query_trading_sessions("cu", "SHFE", &table),
              DZ_TRADING_SESSION_SOURCE_UNAVAILABLE);
    EXPECT_EQ(dztrader::strategy_api_internal::platform_db_open_attempts_for_test(), 1ULL);
}

TEST_F(TradingSessionsApiTest, LegacyPlatformDbWithoutTablesIsSourceUnavailable) {
    // 老部署（dzweb 未升级）：platform.db 存在但没有三张表 → 部署级降级，不是配置错
    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open(platform_path_.c_str(), &raw), SQLITE_OK);
    ASSERT_EQ(
        sqlite3_exec(raw, "CREATE TABLE users (id INTEGER PRIMARY KEY)", nullptr, nullptr, nullptr),
        SQLITE_OK);
    sqlite3_close(raw);
    DzTradingSessionTable table{};
    EXPECT_EQ(dz_db_query_trading_sessions("rb", "SHFE", &table),
              DZ_TRADING_SESSION_SOURCE_UNAVAILABLE);
}

TEST_F(TradingSessionsApiTest, NullOutputIsInvalidParam) {
    create_platform_db();
    EXPECT_EQ(dz_db_query_trading_sessions("rb", "SHFE", nullptr), DZ_TRADING_SESSION_INVALID);
    EXPECT_EQ(dz_errcode(), DZ_EC_INVALID_PARAM);
}

TEST_F(TradingSessionsApiTest, OutOfRangeSecondsIsInvalid) {
    create_platform_db();
    exec_platform_sql(
        "UPDATE trading_session_segments SET begin_sec = 90000 WHERE key = 'rb' "
        "AND seq = 0");
    DzTradingSessionTable table{};
    EXPECT_EQ(dz_db_query_trading_sessions("rb", "SHFE", &table), DZ_TRADING_SESSION_INVALID);
    EXPECT_EQ(dz_errcode(), DZ_EC_DB_QUERY_FAILED);
    EXPECT_EQ(table.session_count, 0);
}

TEST_F(TradingSessionsApiTest, OverlappingSessionsAreInvalid) {
    create_platform_db();
    // 让第 2 段起点换算后落进夜盘小节内部（80000 = 22:13 → tsec 15200 < 18000）→ 重叠
    exec_platform_sql(
        "UPDATE trading_session_segments SET begin_sec = 80000 WHERE key = 'rb' "
        "AND seq = 1");
    DzTradingSessionTable table{};
    EXPECT_EQ(dz_db_query_trading_sessions("rb", "SHFE", &table), DZ_TRADING_SESSION_INVALID);
}

TEST_F(TradingSessionsApiTest, UnknownAuctionKindIsInvalid) {
    create_platform_db();
    exec_platform_sql("UPDATE auction_windows SET kind = 'lunch' WHERE key = 'rb' AND seq = 0");
    DzTradingSessionTable table{};
    EXPECT_EQ(dz_db_query_trading_sessions("rb", "SHFE", &table), DZ_TRADING_SESSION_INVALID);
}

/// 收盘竞价（kind='close'）也支持：窗口位于小节内、按普通 tick 处理（ADR 0032 决策 5）
TEST_F(TradingSessionsApiTest, CloseAuctionWindowInsideSessionIsSupported) {
    create_platform_db();
    // rb 日盘 13:30–15:00（墙钟秒 48600–54000）；收盘竞价窗口 14:45–14:59:59（53100–53999）
    exec_platform_sql(
        "INSERT INTO auction_windows(key, seq, kind, begin_sec, end_sec) "
        "VALUES('rb', 9, 'close', 53100, 53999)");
    DzTradingSessionTable table{};
    ASSERT_EQ(dz_db_query_trading_sessions("rb", "SHFE", &table), DZ_TRADING_SESSION_LOADED)
        << dz_errmsg();
    ASSERT_EQ(table.auction_count, 3);
    // 按交易日内秒排序后，收盘竞价排在两个开盘竞价之后（74700）
    EXPECT_EQ(table.auctions[2].kind, DZ_AUCTION_CLOSE);
    EXPECT_EQ(table.auctions[2].begin_sec, 74700);
    EXPECT_EQ(table.auctions[2].end_sec, 75599);
    // 归属 13:30–15:00 那一段（rb 夜盘之后第 4 段，下标 3）
    EXPECT_EQ(table.auctions[2].session_index, 3);
}

// ============================================================
// 内部接缝默认实现（框架实际路径）：Loaded / Missing / Invalid / SourceUnavailable
// ============================================================

TEST_F(TradingSessionsApiTest, SeamProductHitLoaded) {
    create_platform_db();
    const deps::SessionTableResult result = deps::load_trading_session_table("rb", "SHFE");
    ASSERT_EQ(result.status, deps::SessionTableStatus::Loaded);
    EXPECT_TRUE(result.table.valid());
    EXPECT_EQ(result.table.session_count, 4);
    EXPECT_FALSE(dztrader::is_degraded_session_table(result.table));
}

TEST_F(TradingSessionsApiTest, SeamExchangeDefaultLoaded) {
    create_platform_db();
    const deps::SessionTableResult result = deps::load_trading_session_table("600547", "SSE");
    ASSERT_EQ(result.status, deps::SessionTableStatus::Loaded);
    EXPECT_EQ(result.table.session_count, 2);
    EXPECT_EQ(result.table.auction_count, 1);
}

TEST_F(TradingSessionsApiTest, SeamMissingFallsBackToBuiltinTable) {
    create_platform_db();
    const deps::SessionTableResult result =
        deps::load_trading_session_table("not_a_product", "NOT_AN_EXCHANGE");
    ASSERT_EQ(result.status, deps::SessionTableStatus::Missing);
    EXPECT_TRUE(dztrader::is_degraded_session_table(result.table));
    EXPECT_FALSE(result.message.empty());
}

TEST_F(TradingSessionsApiTest, SeamInvalidFallsBackToBuiltinTable) {
    create_platform_db();
    exec_platform_sql(
        "UPDATE trading_session_segments SET begin_sec = 90000 WHERE key = 'rb' "
        "AND seq = 0");
    const deps::SessionTableResult result = deps::load_trading_session_table("rb", "SHFE");
    ASSERT_EQ(result.status, deps::SessionTableStatus::Invalid);
    EXPECT_TRUE(dztrader::is_degraded_session_table(result.table));
    EXPECT_FALSE(result.message.empty());
}

TEST_F(TradingSessionsApiTest, SeamSourceUnavailableFallsBackToBuiltinTable) {
    // 不建 platform.db：部署级降级
    const deps::SessionTableResult result = deps::load_trading_session_table("rb", "SHFE");
    ASSERT_EQ(result.status, deps::SessionTableStatus::SourceUnavailable);
    EXPECT_TRUE(dztrader::is_degraded_session_table(result.table));
    EXPECT_FALSE(result.message.empty());
}

}  // namespace
