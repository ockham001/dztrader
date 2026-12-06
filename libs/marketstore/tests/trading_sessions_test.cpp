/**
 * @file trading_sessions_test.cpp
 * @brief market.db 交易小节三表：schema、种子数据、版本更新策略与只读查找
 *
 * 用真 SQLite 临时库（不是 mock）：本库的全部价值就是「写进去的形状」与「读出来的语义」，
 * 断言只针对外部可观察行为（`sqlite_master` / 行数 / 行值 / 查找结果）。
 */
#include <gtest/gtest.h>

#include <dztrader/marketstore/trading_sessions.h>

#include <sqlite3.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "sqlite_probe.h"
#include "test_temp_dir.h"

namespace {

namespace ms = dztrader::marketstore;

using ms::test::exec_sql;
using ms::test::query_count;
using ms::test::query_scalar;
using ms::test::SqliteDb;
using ms::test::table_exists;

/// 种子数据的结构不变量：所有 pattern 的段与竞价端点必须落在墙钟秒域内
void expect_pattern_shape_valid(const ms::SessionPattern& pattern) {
    ASSERT_GE(pattern.session_count, 1);
    ASSERT_LE(pattern.session_count, ms::kMaxSessions);
    ASSERT_LE(pattern.auction_count, ms::kMaxAuctionWindows);
    for (std::int32_t i = 0; i < pattern.session_count; ++i) {
        const ms::TimeRange& range = pattern.sessions[static_cast<std::size_t>(i)];
        EXPECT_GE(range.begin_sec, 0);
        EXPECT_LT(range.begin_sec, range.end_sec);
        EXPECT_LE(range.end_sec, 86399);
    }
    for (std::int32_t i = 0; i < pattern.auction_count; ++i) {
        const ms::TimeRange& range = pattern.auctions[static_cast<std::size_t>(i)];
        EXPECT_GE(range.begin_sec, 0);
        EXPECT_LE(range.begin_sec, range.end_sec);
        EXPECT_LE(range.end_sec, 86399);
    }
}

/// 建一个临时 platform.db（真文件：SRC 与 WAL 行为对齐生产）
class TradingSessionsTest : public ::testing::Test {
protected:
    void SetUp() override {
        // 共享 helper 只取名不建目录（见 test_temp_dir.h 的 unique_temp_dir 注释）：目录由本
        // fixture 的下一行显式创建。`remove_all` 保留的是「上一次同进程用例残留」的防御，
        // 与本地副本时代行为一致。
        dir_ = dztrader::test::unique_temp_dir("dz_marketstore");
        std::filesystem::remove_all(dir_);
        std::filesystem::create_directories(dir_);
        db_path_ = dir_ / "platform.db";
    }
    void TearDown() override {
        // 成员 db_ 在 TearDown **之后**才析构，必须先手动释放 SQLite 句柄：Windows 上打开中的
        // .db 会让 remove_all 抛异常（Linux 允许 unlink 已打开文件，所以只有 Windows 会红——
        // 这是 PR #632 首轮 Windows (libs-rest) 全红的原因）。删除本身也不抛（error_code）。
        db_.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    /// 打开测试库并建三张表（大多数用例的起点；seed 由用例决定是否调用）
    void open_with_schema() {
        db_ = std::make_unique<SqliteDb>(db_path_);
        ASSERT_TRUE(db_->ok()) << "sqlite open failed";
        ASSERT_NO_THROW(ms::create_trading_session_schema(db_->get()));
    }

    void open_and_seed() {
        open_with_schema();
        ASSERT_NO_THROW(ms::seed_trading_sessions(db_->get()));
    }

    std::filesystem::path dir_;
    std::filesystem::path db_path_;
    std::unique_ptr<SqliteDb> db_;
};

// ============================================================
// schema
// ============================================================

TEST_F(TradingSessionsTest, CreatesThreeTablesIdempotently) {
    open_with_schema();
    EXPECT_TRUE(table_exists(db_->get(), "trading_sessions"));
    EXPECT_TRUE(table_exists(db_->get(), "trading_session_segments"));
    EXPECT_TRUE(table_exists(db_->get(), "auction_windows"));
    // 幂等：二次建表不抛错
    EXPECT_NO_THROW(ms::create_trading_session_schema(db_->get()));
}

/// 建表把连接的写等待超时抬到下限，不再是 `busy_timeout=0`（#642 顺带修复）。
///
/// 断言的是连接级可观察状态（`PRAGMA busy_timeout`，非实现细节）：调用后不得为 0，
/// 否则多写入者（master 建库 + td 写端）下并发建表会立即以 SQLITE_BUSY 失败。
TEST_F(TradingSessionsTest, CreateSchemaRaisesBusyTimeoutFromZero) {
    db_ = std::make_unique<SqliteDb>(db_path_);
    ASSERT_TRUE(db_->ok());
    // sqlite 驱动默认值不确定：先显式清零，才谈得上「被抬起来」
    sqlite3_busy_timeout(db_->get(), 0);
    ASSERT_EQ(query_scalar(db_->get(), "PRAGMA busy_timeout").integer, 0);

    EXPECT_NO_THROW(ms::create_trading_session_schema(db_->get()));

    // 下限是 5 s（不是「大于 0」）：回归到 1 ms 也必须红
    EXPECT_GE(query_scalar(db_->get(), "PRAGMA busy_timeout").integer, 5000);
}

/// 下限语义：调用方（master 建库）已把超时设成 15 s 时，本层不得把它降回 5 s
/// （ADR 0073 决策 2 的「写连接 15000 ms」档）。
TEST_F(TradingSessionsTest, CreateSchemaDoesNotLowerCallerBusyTimeout) {
    db_ = std::make_unique<SqliteDb>(db_path_);
    ASSERT_TRUE(db_->ok());
    sqlite3_busy_timeout(db_->get(), 15000);

    EXPECT_NO_THROW(ms::create_trading_session_schema(db_->get()));

    EXPECT_EQ(query_scalar(db_->get(), "PRAGMA busy_timeout").integer, 15000);
    // 播种同样不降级
    EXPECT_NO_THROW(ms::seed_trading_sessions(db_->get()));
    EXPECT_EQ(query_scalar(db_->get(), "PRAGMA busy_timeout").integer, 15000);
}

/// 真并发：另一个连接持写锁时，建表调用必须**等锁**并最终成功，而不是立即失败。
///
/// 同步用条件等待而非 sleep（`docs/unit-test-standard.md` §1.5）：worker 线程发起 DDL，
/// 主线程轮询「worker 是否仍在跑」——仍在跑说明它正在等锁（没立刻失败）；确认在等之后
/// 才释放锁，worker 必须成功。若 busy_timeout 回归到 0，worker 会在等锁之前就抛错退出，
/// 主线程观测到「已结束且带异常」即判红（此文件仅用于判断，不依赖具体墙钟时长）。
TEST_F(TradingSessionsTest, CreateSchemaWaitsForBusyTimeoutInsteadOfFailingImmediately) {
    // rollback journal 下 BEGIN EXCLUSIVE 才会阻塞另一个连接的 DDL（WAL 下不阻塞）
    db_ = std::make_unique<SqliteDb>(db_path_);
    ASSERT_TRUE(db_->ok());
    sqlite3_exec(db_->get(), "PRAGMA journal_mode=DELETE", nullptr, nullptr, nullptr);

    SqliteDb locker(db_path_);
    ASSERT_TRUE(locker.ok());
    ASSERT_EQ(sqlite3_exec(locker.get(), "BEGIN EXCLUSIVE", nullptr, nullptr, nullptr), SQLITE_OK);

    std::atomic<bool> finished{false};
    std::atomic<bool> threw{false};
    std::thread worker([&] {
        try {
            ms::create_trading_session_schema(db_->get());
        } catch (...) {
            threw = true;
        }
        finished = true;
    });

    // 条件等待：worker 还在跑 ⇒ 它在等锁（busy_timeout 生效）。最多等 2 s 让它进入等待态。
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!finished.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    const bool waited_for_lock = !finished.load();
    // 释放锁，worker 必须能继续并成功
    ASSERT_EQ(sqlite3_exec(locker.get(), "ROLLBACK", nullptr, nullptr, nullptr), SQLITE_OK);
    worker.join();

    EXPECT_TRUE(waited_for_lock) << "create schema did not wait for the lock (busy_timeout=0?)";
    EXPECT_FALSE(threw.load());
    EXPECT_TRUE(table_exists(db_->get(), "trading_sessions"));
}

TEST_F(TradingSessionsTest, SessionTableHasSpecifiedColumns) {
    open_with_schema();
    const std::string sql =
        "SELECT COUNT(*) FROM pragma_table_info('trading_sessions') WHERE name IN "
        "('key','key_type','exchange_id','created_at','updated_at')";
    EXPECT_EQ(query_count(db_->get(), sql), 5);
    const std::string segments =
        "SELECT COUNT(*) FROM pragma_table_info('trading_session_segments') WHERE name IN "
        "('key','seq','begin_sec','end_sec')";
    EXPECT_EQ(query_count(db_->get(), segments), 4);
    const std::string auctions =
        "SELECT COUNT(*) FROM pragma_table_info('auction_windows') WHERE name IN "
        "('key','seq','kind','begin_sec','end_sec')";
    EXPECT_EQ(query_count(db_->get(), auctions), 5);
}

// ============================================================
// 种子数据
// ============================================================

TEST_F(TradingSessionsTest, SeedWrites90ProductsAnd3ExchangeDefaults) {
    open_and_seed();
    EXPECT_EQ(
        query_count(db_->get(), "SELECT COUNT(*) FROM trading_sessions WHERE key_type='product'"),
        90);
    EXPECT_EQ(
        query_count(db_->get(), "SELECT COUNT(*) FROM trading_sessions WHERE key_type='exchange'"),
        3);
    // 交易所默认 = SSE / SZSE / BSE
    for (const char* key : {"SSE", "SZSE", "BSE"}) {
        EXPECT_EQ(query_count(db_->get(), std::string("SELECT COUNT(*) FROM trading_sessions "
                                                      "WHERE key='") +
                                              key + "' AND key_type='exchange'"),
                  1)
            << key;
    }
}

TEST_F(TradingSessionsTest, ProductSeedsMatchSourcePatterns) {
    open_and_seed();
    // rb：夜盘 21:00–23:00 + 三个日盘段（墙钟秒），交易所 SHFE，品种级一行
    EXPECT_EQ(query_count(db_->get(),
                          "SELECT COUNT(*) FROM trading_sessions WHERE key='rb' AND "
                          "key_type='product' AND exchange_id='SHFE'"),
              1);
    EXPECT_EQ(
        query_count(db_->get(), "SELECT COUNT(*) FROM trading_session_segments WHERE key='rb'"), 4);
    EXPECT_EQ(query_scalar(db_->get(),
                           "SELECT begin_sec FROM trading_session_segments WHERE key='rb' AND "
                           "seq=0")
                  .integer,
              75600);  // 21:00
    EXPECT_EQ(query_scalar(db_->get(),
                           "SELECT end_sec FROM trading_session_segments WHERE key='rb' AND "
                           "seq=0")
                  .integer,
              82800);  // 23:00
    // ag：夜盘跨午夜拆成两行（21:00–23:59:59 / 00:00–02:30）
    EXPECT_EQ(
        query_count(db_->get(), "SELECT COUNT(*) FROM trading_session_segments WHERE key='ag'"), 5);
    EXPECT_EQ(query_scalar(db_->get(),
                           "SELECT end_sec FROM trading_session_segments WHERE key='ag' AND "
                           "seq=0")
                  .integer,
              86399);  // 23:59:59
    EXPECT_EQ(query_scalar(db_->get(),
                           "SELECT begin_sec FROM trading_session_segments WHERE key='ag' AND "
                           "seq=1")
                  .integer,
              0);  // 00:00:00
    EXPECT_EQ(query_scalar(db_->get(),
                           "SELECT end_sec FROM trading_session_segments WHERE key='ag' AND "
                           "seq=1")
                  .integer,
              9000);  // 02:30:00
}

TEST_F(TradingSessionsTest, WrAuctionIsCorrectedTo0859) {
    open_and_seed();
    // wr 源表 callAuction1=20:59 但无夜盘小节；修正后只有一个 08:59 竞价窗口
    EXPECT_EQ(query_count(db_->get(), "SELECT COUNT(*) FROM auction_windows WHERE key='wr'"), 1);
    EXPECT_EQ(
        query_scalar(db_->get(), "SELECT begin_sec FROM auction_windows WHERE key='wr' AND seq=0")
            .integer,
        32340);  // 08:59:00
    EXPECT_EQ(
        query_scalar(db_->get(), "SELECT kind FROM auction_windows WHERE key='wr' AND seq=0").text,
        "open");
    // 有夜盘的品种保留两个开盘竞价窗口（20:59 夜盘 + 08:59 日盘）
    EXPECT_EQ(query_count(db_->get(), "SELECT COUNT(*) FROM auction_windows WHERE key='rb'"), 2);
}

TEST_F(TradingSessionsTest, AllSeedPatternsAreWellFormed) {
    ASSERT_EQ(ms::session_patterns().size(), 6U);
    ASSERT_EQ(ms::product_seeds().size(), 90U);
    ASSERT_EQ(ms::exchange_seeds().size(), 3U);
    for (const ms::SessionPattern& pattern : ms::session_patterns()) {
        expect_pattern_shape_valid(pattern);
    }
    for (const ms::ExchangeSessionSeed& seed : ms::exchange_seeds()) {
        expect_pattern_shape_valid(seed.pattern);
    }
    // key 唯一（品种 + 交易所默认两个命名空间合计）
    std::set<std::string> keys;
    for (const ms::ProductSessionSeed& seed : ms::product_seeds()) {
        EXPECT_TRUE(keys.insert(std::string(seed.key)).second) << seed.key;
    }
    for (const ms::ExchangeSessionSeed& seed : ms::exchange_seeds()) {
        EXPECT_TRUE(keys.insert(std::string(seed.key)).second) << seed.key;
    }
}

/// 种子与源表（旧系统 `commonAttribute` 2026-12-03 版）的形状一致性
///
/// 90 个品种只有 6 种「小节 + 竞价」组合：这里锁定 6 个模式的端点、每模式品种数、交易所归属
/// 分布与几个代表品种的映射——锁数据的**形状**而不是把 90 行再抄一遍（抄一遍只会镜像种子的
/// 笔误）。`wr` 归入 day-only 模式即「callAuction1 修正」的可观测证据。
TEST_F(TradingSessionsTest, SeedPatternsAndDistributionMatchSourceTable) {
    const auto patterns = ms::session_patterns();
    ASSERT_EQ(patterns.size(), 6U);

    // P0 NightDay：夜盘 21:00–23:00 + 三个日盘段；两个开盘竞价（20:59 / 08:59）
    EXPECT_EQ(patterns[0].session_count, 4);
    EXPECT_EQ(patterns[0].sessions[0].begin_sec, 75600);
    EXPECT_EQ(patterns[0].sessions[0].end_sec, 82800);
    EXPECT_EQ(patterns[0].sessions[1].begin_sec, 32400);
    EXPECT_EQ(patterns[0].sessions[3].end_sec, 54000);
    EXPECT_EQ(patterns[0].auction_count, 2);
    EXPECT_EQ(patterns[0].auctions[0].begin_sec, 32340);  // 08:59
    EXPECT_EQ(patterns[0].auctions[1].begin_sec, 75540);  // 20:59

    // P1 DayOnly（含修正后的 wr）：无夜盘，一个 08:59 竞价
    EXPECT_EQ(patterns[1].session_count, 3);
    EXPECT_EQ(patterns[1].sessions[0].begin_sec, 32400);
    EXPECT_EQ(patterns[1].auction_count, 1);

    // P2 NightTo2359：21:00–23:59:59 + 00:00–01:00 + 三个日盘段
    EXPECT_EQ(patterns[2].session_count, 5);
    EXPECT_EQ(patterns[2].sessions[0].end_sec, 86399);
    EXPECT_EQ(patterns[2].sessions[1].begin_sec, 0);
    EXPECT_EQ(patterns[2].sessions[1].end_sec, 3600);

    // P3 NightTo0230：同 P2 但次段到 02:30
    EXPECT_EQ(patterns[3].sessions[1].end_sec, 9000);

    // P4 CffexBond：09:30–11:30 + 13:00–15:15，一个 09:29 竞价
    EXPECT_EQ(patterns[4].session_count, 2);
    EXPECT_EQ(patterns[4].sessions[0].begin_sec, 34200);
    EXPECT_EQ(patterns[4].sessions[1].end_sec, 54900);
    EXPECT_EQ(patterns[4].auctions[0].begin_sec, 34140);

    // P5 CffexIndex：09:30–11:30 + 13:00–15:00
    EXPECT_EQ(patterns[5].sessions[1].end_sec, 54000);

    // 每模式品种数（源表分布）
    std::array<int, 6> pattern_counts{};
    std::map<std::string, int> exchange_counts;
    for (const ms::ProductSessionSeed& seed : ms::product_seeds()) {
        ++pattern_counts[static_cast<std::size_t>(seed.pattern)];
        ++exchange_counts[std::string(seed.exchange_id)];
    }
    EXPECT_EQ(pattern_counts[0], 45);
    EXPECT_EQ(pattern_counts[1], 22);
    EXPECT_EQ(pattern_counts[2], 10);
    EXPECT_EQ(pattern_counts[3], 5);
    EXPECT_EQ(pattern_counts[4], 4);
    EXPECT_EQ(pattern_counts[5], 4);
    // 交易所归属（源表 allSymbol 推导；国内 6 个期货所）
    EXPECT_EQ(exchange_counts["CZCE"], 28);
    EXPECT_EQ(exchange_counts["DCE"], 23);
    EXPECT_EQ(exchange_counts["SHFE"], 20);
    EXPECT_EQ(exchange_counts["CFFEX"], 8);
    EXPECT_EQ(exchange_counts["GFEX"], 6);
    EXPECT_EQ(exchange_counts["INE"], 5);

    // 代表品种 → 模式映射（含 P2/P3 的跨午夜品种与 CFFEX 两种收盘时间）
    const std::map<std::string, ms::ProductPattern> expected{
        {"rb", ms::ProductPattern::NightDay},    {"cu", ms::ProductPattern::NightTo2359},
        {"ag", ms::ProductPattern::NightTo0230}, {"T", ms::ProductPattern::CffexBond},
        {"IF", ms::ProductPattern::CffexIndex},  {"wr", ms::ProductPattern::DayOnly},
    };
    for (const ms::ProductSessionSeed& seed : ms::product_seeds()) {
        const auto it = expected.find(std::string(seed.key));
        if (it != expected.end()) {
            EXPECT_EQ(seed.pattern, it->second) << seed.key;
        }
    }
}

// ============================================================
// 版本更新策略：只补缺失 key，已存在的行一律不动
// ============================================================

TEST_F(TradingSessionsTest, ReseedOnlyFillsMissingKeysAndKeepsUserEdits) {
    open_and_seed();

    // 模拟用户手改 rb 第 0 段、并删掉 hc 的整组行（主表 + 段 + 竞价）
    ASSERT_EQ(sqlite3_exec(db_->get(),
                           "UPDATE trading_session_segments SET begin_sec=12345 "
                           "WHERE key='rb' AND seq=0",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db_->get(), "DELETE FROM trading_session_segments WHERE key='hc'",
                           nullptr, nullptr, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db_->get(), "DELETE FROM auction_windows WHERE key='hc'", nullptr,
                           nullptr, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db_->get(), "DELETE FROM trading_sessions WHERE key='hc'", nullptr,
                           nullptr, nullptr),
              SQLITE_OK);

    ASSERT_NO_THROW(ms::seed_trading_sessions(db_->get()));

    // 用户改过的行不被覆盖
    EXPECT_EQ(query_scalar(db_->get(),
                           "SELECT begin_sec FROM trading_session_segments WHERE key='rb' AND "
                           "seq=0")
                  .integer,
              12345);
    // 被删掉的 key 补齐
    EXPECT_EQ(query_count(db_->get(),
                          "SELECT COUNT(*) FROM trading_sessions WHERE key='hc' AND "
                          "key_type='product'"),
              1);
    EXPECT_EQ(query_count(db_->get(),
                          "SELECT COUNT(*) FROM trading_session_segments WHERE "
                          "key='hc'"),
              4);
    EXPECT_EQ(query_count(db_->get(), "SELECT COUNT(*) FROM auction_windows WHERE key='hc'"), 2);
    // 总数不因二次 seed 翻倍
    EXPECT_EQ(
        query_count(db_->get(), "SELECT COUNT(*) FROM trading_sessions WHERE key_type='product'"),
        90);
}

TEST_F(TradingSessionsTest, SeedWithoutSchemaThrows) {
    db_ = std::make_unique<SqliteDb>(db_path_);
    ASSERT_TRUE(db_->ok());
    EXPECT_THROW(ms::seed_trading_sessions(db_->get()), std::runtime_error);
}

/// 用户只删主表行、子行残留：seed 必须跳过该 key 而不是撞子表主键让整次启动失败
TEST_F(TradingSessionsTest, ReseedToleratesPartiallyDeletedKey) {
    open_and_seed();
    {
        // 模拟手工改库：rb 主表行没了，但段/竞价行还在
        ASSERT_EQ(sqlite3_exec(db_->get(), "DELETE FROM trading_sessions WHERE key='rb'", nullptr,
                               nullptr, nullptr),
                  SQLITE_OK);
        EXPECT_EQ(
            query_count(db_->get(), "SELECT COUNT(*) FROM trading_session_segments WHERE key='rb'"),
            4);
    }
    // 二次启动不得抛（此前会撞 `(key, seq)` 主键 → 整个种子事务回滚 → dzweb 启动失败）
    ASSERT_NO_THROW(ms::seed_trading_sessions(db_->get()));
    // 残留形态按「已存在、不动」处理：不复活主表行，也不改子行；该 key 的查找按 Missing 降级
    EXPECT_EQ(query_count(db_->get(), "SELECT COUNT(*) FROM trading_sessions WHERE key='rb'"), 0);
    EXPECT_EQ(
        query_count(db_->get(), "SELECT COUNT(*) FROM trading_session_segments WHERE key='rb'"), 4);
    const ms::SessionLookupResult result = ms::lookup_trading_sessions(db_->get(), "rb", "SHFE");
    EXPECT_EQ(result.status, ms::SessionLookupStatus::Missing);
    // 其它 key 的补齐不受影响
    EXPECT_EQ(
        query_count(db_->get(), "SELECT COUNT(*) FROM trading_sessions WHERE key_type='product'"),
        89);
}

// ============================================================
// 三级查找
// ============================================================

TEST_F(TradingSessionsTest, LookupProductReturnsRealSessionsAndAuctions) {
    open_and_seed();
    const ms::SessionLookupResult result = ms::lookup_trading_sessions(db_->get(), "rb", "SHFE");
    ASSERT_EQ(result.status, ms::SessionLookupStatus::Loaded);
    EXPECT_FALSE(result.exchange_default);
    ASSERT_EQ(result.sessions.size(), 4U);
    // 墙钟秒（DB 原始表示）：夜盘在前，然后三个日盘段
    EXPECT_EQ(result.sessions[0].begin_sec, 75600);
    EXPECT_EQ(result.sessions[0].end_sec, 82800);
    EXPECT_EQ(result.sessions[1].begin_sec, 32400);
    ASSERT_EQ(result.auctions.size(), 2U);
    // 行序 = seq 序（种子按墙钟升序写：08:59 在前、20:59 在后）；SDK 侧再按交易日内秒重排
    EXPECT_EQ(result.auctions[0].kind, "open");
    EXPECT_EQ(result.auctions[0].begin_sec, 32340);  // 08:59
    EXPECT_EQ(result.auctions[1].begin_sec, 75540);  // 20:59
}

TEST_F(TradingSessionsTest, LookupFallsBackToExchangeDefault) {
    open_and_seed();
    // 未在品种种子里的股票 → SSE 交易所默认（不逐只配置）
    const ms::SessionLookupResult result = ms::lookup_trading_sessions(db_->get(), "600547", "SSE");
    ASSERT_EQ(result.status, ms::SessionLookupStatus::Loaded);
    EXPECT_TRUE(result.exchange_default);
    ASSERT_EQ(result.sessions.size(), 2U);
    EXPECT_EQ(result.sessions[0].begin_sec, 34200);  // 09:30
    EXPECT_EQ(result.sessions[0].end_sec, 41400);    // 11:30
    EXPECT_EQ(result.sessions[1].begin_sec, 46800);  // 13:00
    EXPECT_EQ(result.sessions[1].end_sec, 54000);    // 15:00
    ASSERT_EQ(result.auctions.size(), 1U);
    EXPECT_EQ(result.auctions[0].begin_sec, 33300);  // 09:15
    EXPECT_EQ(result.auctions[0].end_sec, 33900);    // 09:25
}

TEST_F(TradingSessionsTest, LookupProductHitWinsOverExchangeDefault) {
    open_and_seed();
    const ms::SessionLookupResult result = ms::lookup_trading_sessions(db_->get(), "rb", "SSE");
    ASSERT_EQ(result.status, ms::SessionLookupStatus::Loaded);
    EXPECT_FALSE(result.exchange_default);
    EXPECT_EQ(result.sessions.size(), 4U);
}

TEST_F(TradingSessionsTest, LookupMissingReturnsMissingWithDiagnostic) {
    open_and_seed();
    const ms::SessionLookupResult result =
        ms::lookup_trading_sessions(db_->get(), "not_a_product", "NOT_AN_EXCHANGE");
    EXPECT_EQ(result.status, ms::SessionLookupStatus::Missing);
    EXPECT_TRUE(result.sessions.empty());
    EXPECT_TRUE(result.auctions.empty());
    EXPECT_FALSE(result.message.empty());
}

TEST_F(TradingSessionsTest, LookupEmptyIdentifiersReturnsMissing) {
    open_and_seed();
    const ms::SessionLookupResult result = ms::lookup_trading_sessions(db_->get(), "", "");
    EXPECT_EQ(result.status, ms::SessionLookupStatus::Missing);
}

TEST_F(TradingSessionsTest, LookupNullHandleIsSourceUnavailable) {
    const ms::SessionLookupResult result = ms::lookup_trading_sessions(nullptr, "rb", "SHFE");
    EXPECT_EQ(result.status, ms::SessionLookupStatus::SourceUnavailable);
    EXPECT_FALSE(result.message.empty());
}

TEST_F(TradingSessionsTest, LookupLegacyDatabaseWithoutTablesIsSourceUnavailable) {
    // 老部署（dzweb 未升级）的 platform.db 没有三张表：按数据源不可用降级，不是配置错
    db_ = std::make_unique<SqliteDb>(db_path_);
    ASSERT_TRUE(db_->ok());
    ASSERT_EQ(sqlite3_exec(db_->get(), "CREATE TABLE users (id INTEGER PRIMARY KEY)", nullptr,
                           nullptr, nullptr),
              SQLITE_OK);
    const ms::SessionLookupResult result = ms::lookup_trading_sessions(db_->get(), "rb", "SHFE");
    EXPECT_EQ(result.status, ms::SessionLookupStatus::SourceUnavailable);
    EXPECT_FALSE(result.message.empty());
}

}  // namespace
