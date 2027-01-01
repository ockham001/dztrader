#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <nlohmann/json.hpp>

#include <dztrader/core/core_struct.h>
#include <dztrader/date_time/date.h>
#include <dztrader/platform/strategy_identity.h>
#include <dztrader/tdstore/trade_db.h>

#include "td/td_day_load.h"
#include "td/td_persist_records.h"
#include "td/td_persist_writer.h"
#include "test_temp_dir.h"

namespace dztrader::ctp {
namespace {

class TdDayLoadTest : public ::testing::Test {
protected:
    void SetUp() override {
        tmp_dir_ = dztrader::test::unique_temp_dir("dz_td_day_load_test");
        std::filesystem::create_directories(tmp_dir_);
        db_path_ = (tmp_dir_ / "test.db").string();
        std::filesystem::remove(db_path_);
        std::filesystem::remove(db_path_ + "-journal");
        (void)dztrader::tdstore::ensure_trade_db(db_path_);
    }
    void TearDown() override { std::filesystem::remove_all(tmp_dir_); }

    /// 已建 schema 的读写连接, 用于灌测试数据.
    SQLite::Database open_rw() {
        return SQLite::Database(db_path_, SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
    }

    /// 独立只读连接 (模拟 TdApi 的只读连接; busy_timeout 与生产一致).
    SQLite::Database open_ro() {
        SQLite::Database db(db_path_, SQLite::OPEN_READONLY);
        db.exec("PRAGMA busy_timeout=5000");
        return db;
    }

    std::filesystem::path tmp_dir_;
    std::string db_path_;
};

/// 插入 orders 行. direction/status 按写端语义存为 INTEGER (bind 侧 static_cast<int>).
/// `position_effect` 排在最后并带默认值：既有调用点全部保持原样（默认 `Open`），
/// #580 的父单语义用例显式传 `AUTO`（落库的那一列就是父单语义）。
void insert_order(SQLite::Database& db,
                  const std::string& acct,
                  const char* day,
                  int64_t order_id,
                  const char* order_ref,
                  int64_t seq,
                  dztrader::OrderStatus status,
                  int32_t vol_traded,
                  int32_t vol_canceled,
                  int64_t update_time,
                  dztrader::Direction direction,
                  const nlohmann::json& extra_ext = nlohmann::json::object(),
                  double avg_price = 0.0,
                  dztrader::PositionEffect position_effect = dztrader::PositionEffect::Open) {
    nlohmann::json ext = extra_ext;
    ext["order_ref"] = order_ref;
    if (vol_canceled != 0) {
        ext["volume_canceled"] = vol_canceled;
    }
    if (update_time != 0) {
        ext["update_time"] = update_time;
    }
    SQLite::Statement s(db,
                        "INSERT OR REPLACE INTO orders (account_id, date, order_id, instrument_id,"
                        " exchange_id, direction, status, volume, volume_traded, seq, gateway, ext,"
                        " avg_price, position_effect) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
    s.bind(1, acct);
    s.bind(2, day);
    s.bind(3, static_cast<int64_t>(order_id));
    s.bind(4, "IF2506");
    s.bind(5, "CFFEX");
    s.bind(6, static_cast<int>(direction));
    s.bind(7, static_cast<int>(status));
    s.bind(8, 5);  // volume
    s.bind(9, vol_traded);
    s.bind(10, static_cast<int64_t>(seq));
    s.bind(11, "dztd_test");
    s.bind(12, ext.dump());
    s.bind(13, avg_price);
    s.bind(14, static_cast<int>(position_effect));
    s.exec();
}

void insert_trade(SQLite::Database& db,
                  const std::string& acct,
                  const char* day,
                  const char* trade_id,
                  int64_t seq,
                  int64_t order_id,
                  double price = 3900.0,
                  int32_t volume = 1) {
    SQLite::Statement s(
        db,
        "INSERT OR REPLACE INTO trades (account_id, date, trade_id, order_id,"
        " instrument_id, exchange_id, direction, price, volume, strategy_id, seq, gateway)"
        " VALUES (?,?,?,?,?,?,?,?,?,?,?,?)");
    s.bind(1, acct);
    s.bind(2, day);
    s.bind(3, trade_id);
    s.bind(4, static_cast<int64_t>(order_id));
    s.bind(5, "IF2506");
    s.bind(6, "CFFEX");
    s.bind(7, 1);  // direction LONG
    s.bind(8, price);
    s.bind(9, static_cast<int>(volume));
    s.bind(10, "strat1");
    s.bind(11, static_cast<int64_t>(seq));
    s.bind(12, "dztd_test");
    s.exec();
}

void insert_position(SQLite::Database& db,
                     const std::string& acct,
                     const char* day,
                     const char* instrument,
                     int64_t seq,
                     dztrader::Direction direction) {
    SQLite::Statement s(
        db,
        "INSERT OR REPLACE INTO positions (account_id, date, instrument_id, exchange_id,"
        " direction, volume, frozen_volume, today_volume, yd_volume, price, seq, gateway)"
        " VALUES (?,?,?,?,?,?,?,?,?,?,?,?)");
    s.bind(1, acct);
    s.bind(2, day);
    s.bind(3, instrument);
    s.bind(4, "CFFEX");
    s.bind(5, static_cast<int>(direction));
    s.bind(6, 5);
    s.bind(7, 0);
    s.bind(8, 5);
    s.bind(9, 0);
    s.bind(10, 3900.0);
    s.bind(11, static_cast<int64_t>(seq));
    s.bind(12, "dztd_test");
    s.exec();
}

void insert_taccount(SQLite::Database& db, const std::string& acct, const char* day, int64_t seq) {
    SQLite::Statement s(
        db,
        "INSERT OR REPLACE INTO trading_accounts (account_id, date, balance, available,"
        " frozen, commission, margin, withdraw_quota, deposit, withdraw, seq, gateway)"
        " VALUES (?,?,?,?,?,?,?,?,?,?,?,?)");
    s.bind(1, acct);
    s.bind(2, day);
    s.bind(3, 100000.0);
    s.bind(4, 80000.0);
    s.bind(5, 5000.0);
    s.bind(6, 100.0);
    s.bind(7, 15000.0);
    s.bind(8, 70000.0);
    s.bind(9, 0.0);
    s.bind(10, 0.0);
    s.bind(11, static_cast<int64_t>(seq));
    s.bind(12, "dztd_test");
    s.exec();
}

/// `orders.ext.legs` 数组的一个元素（#583）。只写测试关心的键；未回报 leg 的
/// `order_sys_id` 留空、计数器留 0。
nlohmann::json make_leg_ext(const char* order_ref,
                            const char* order_sys_id,
                            dztrader::PositionEffect effect,
                            dztrader::OrderStatus status,
                            int32_t volume,
                            int32_t volume_traded) {
    nlohmann::json leg = nlohmann::json::object();
    leg[kOrderLegExtOrderRef] = order_ref;
    if (order_sys_id[0] != '\0') {
        leg[kOrderLegExtOrderSysId] = order_sys_id;
    }
    leg[kOrderLegExtPositionEffect] = static_cast<int>(effect);
    leg[kOrderLegExtStatus] = static_cast<int>(status);
    leg[kOrderLegExtVolume] = volume;
    leg[kOrderLegExtVolumeTraded] = volume_traded;
    if (status != dztrader::OrderStatus::Submitting) {
        // 已回报的 leg 带柜台时间（重启后重放去重按 leg 比这几个字段）。
        leg[kOrderLegExtTime] = 34245;
        leg[kOrderLegExtInsertTime] = 1720000000;
        leg[kOrderLegExtUpdateTime] = 1720000100;
    }
    return leg;
}

// ============================================================================
// query_max_seq: 四表取大 — 每张表各自成为最大值时都必须被计入.
// 拆四例 (而非只让 positions 当最大): 漏掉任一表时, 对应用例必然红 (§1.3).
// ============================================================================

TEST_F(TdDayLoadTest, QueryMaxSeqOrdersIsMax) {
    {
        auto db = open_rw();
        insert_order(db, "acc1", "20260901", 1, "000000000001", 20,
                     dztrader::OrderStatus::AllTraded, 5, 0, 1000, dztrader::Direction::Long);
        insert_trade(db, "acc1", "20260901", "T001", 9, 1);
        insert_position(db, "acc1", "20260901", "IF2506", 12, dztrader::Direction::Long);
        insert_taccount(db, "acc1", "20260901", 3);
    }
    auto ro = open_ro();
    EXPECT_EQ(query_max_seq(ro, "acc1"), 20u);
    EXPECT_EQ(query_max_seq(ro, "other"), 0u);  // 空账户 -> 0
}

TEST_F(TdDayLoadTest, QueryMaxSeqTradesIsMax) {
    {
        auto db = open_rw();
        insert_order(db, "acc1", "20260901", 1, "000000000001", 5, dztrader::OrderStatus::AllTraded,
                     5, 0, 1000, dztrader::Direction::Long);
        insert_trade(db, "acc1", "20260901", "T001", 20, 1);
        insert_position(db, "acc1", "20260901", "IF2506", 12, dztrader::Direction::Long);
        insert_taccount(db, "acc1", "20260901", 3);
    }
    auto ro = open_ro();
    EXPECT_EQ(query_max_seq(ro, "acc1"), 20u);
}

TEST_F(TdDayLoadTest, QueryMaxSeqPositionsIsMax) {
    {
        auto db = open_rw();
        insert_order(db, "acc1", "20260901", 1, "000000000001", 5, dztrader::OrderStatus::AllTraded,
                     5, 0, 1000, dztrader::Direction::Long);
        insert_trade(db, "acc1", "20260901", "T001", 9, 1);
        insert_position(db, "acc1", "20260901", "IF2506", 20, dztrader::Direction::Long);
        insert_taccount(db, "acc1", "20260901", 3);
    }
    auto ro = open_ro();
    EXPECT_EQ(query_max_seq(ro, "acc1"), 20u);
}

TEST_F(TdDayLoadTest, QueryMaxSeqTradingAccountsIsMax) {
    {
        auto db = open_rw();
        insert_order(db, "acc1", "20260901", 1, "000000000001", 5, dztrader::OrderStatus::AllTraded,
                     5, 0, 1000, dztrader::Direction::Long);
        insert_trade(db, "acc1", "20260901", "T001", 9, 1);
        insert_position(db, "acc1", "20260901", "IF2506", 12, dztrader::Direction::Long);
        insert_taccount(db, "acc1", "20260901", 20);
    }
    auto ro = open_ro();
    EXPECT_EQ(query_max_seq(ro, "acc1"), 20u);
}

// ============================================================================
// 边界: 缺表 / 损坏库 / 并发写锁窗口 (§1.4)
// ============================================================================

// 缺表: 老库或半迁移库 (缺 trading_accounts) -> 装载抛异常, 由调用方按登录失败处理.
TEST_F(TdDayLoadTest, QueryMaxSeqThrowsOnMissingTable) {
    {
        auto db = open_rw();
        insert_order(db, "acc1", "20260901", 1, "000000000001", 5, dztrader::OrderStatus::AllTraded,
                     5, 0, 1000, dztrader::Direction::Long);
        db.exec("DROP TABLE trading_accounts");
    }
    auto ro = open_ro();
    EXPECT_THROW((void)query_max_seq(ro, "acc1"), std::exception);
}

// 损坏库: 非 SQLite 文件 -> 抛异常 (由调用方按登录失败处理), 不得静默返回 0.
TEST_F(TdDayLoadTest, QueryMaxSeqThrowsOnCorruptDatabase) {
    {
        std::ofstream garbage(db_path_, std::ios::binary | std::ios::trunc);
        garbage << "this is not a sqlite database";
    }
    EXPECT_THROW(
        {
            SQLite::Database ro(db_path_, SQLite::OPEN_READONLY);
            (void)query_max_seq(ro, "acc1");
        },
        std::exception);
}

// 并发写窗口: 只读连接 (fixture open_ro 已设生产同款 busy_timeout=5000).
// 另一连接持 EXCLUSIVE 锁 300ms 时装载等待而非立即 database is locked.
TEST_F(TdDayLoadTest, DayLoadWaitsOutExclusiveLockWindow) {
    {
        auto db = open_rw();
        insert_order(db, "acc1", "20260901", 1, "000000000001", 7, dztrader::OrderStatus::AllTraded,
                     5, 0, 1000, dztrader::Direction::Long);
        db.exec("PRAGMA journal_mode=delete");
    }
    auto locker = open_rw();
    locker.exec("BEGIN EXCLUSIVE");
    bool release_ok = true;
    std::thread releaser([&locker, &release_ok] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        try {
            locker.exec("COMMIT");
        } catch (const std::exception&) {
            release_ok = false;
        }
    });

    auto ro = open_ro();
    uint64_t max_seq = 0;
    EXPECT_NO_THROW(max_seq = query_max_seq(ro, "acc1"));
    EXPECT_EQ(max_seq, 7u);

    releaser.join();
    EXPECT_TRUE(release_ok);
}

// ============================================================================
// 1. 登录日装载: 只返回当日行 (历史日不返回), 行序 = seq 升序
// ============================================================================

TEST_F(TdDayLoadTest, LoadTradingDayOnlyCurrentDay) {
    {
        auto db = open_rw();
        insert_order(db, "acc1", "20260901", 1, "000000000001", 11,
                     dztrader::OrderStatus::NotTraded, 0, 0, 1000, dztrader::Direction::Long);
        insert_order(db, "acc1", "20260901", 2, "000000000002", 13,
                     dztrader::OrderStatus::AllTraded, 5, 0, 2000, dztrader::Direction::Short);
        insert_order(db, "acc1", "20260831", 3, "000000000003", 5, dztrader::OrderStatus::AllTraded,
                     5, 0, 900,
                     dztrader::Direction::Long);  // 历史日
        insert_trade(db, "acc1", "20260901", "T001", 12, 1);
        insert_trade(db, "acc1", "20260831", "T002", 6, 3);  // 历史日
        insert_order(db, "other", "20260901", 9, "000000000009", 99,
                     dztrader::OrderStatus::AllTraded, 5, 0, 9000,
                     dztrader::Direction::Long);  // 其他账户
    }
    auto ro = open_ro();
    auto day = load_trading_day(ro, "acc1", "20260901");

    ASSERT_EQ(day.orders.size(), 2u);
    EXPECT_EQ(day.orders[0].base.order_id, 1);
    EXPECT_EQ(day.orders[1].base.order_id, 2);  // 行序 = seq 升序 (11 -> 13)
    EXPECT_EQ(day.orders[0].base.seq, 11u);
    ASSERT_EQ(day.trades.size(), 1u);
    EXPECT_STREQ(day.trades[0].base.trade_id, "T001");
    // 历史日行不装载, 行数远小于全史
    EXPECT_EQ(day.orders.size() + day.trades.size(), 3u);
}

// ============================================================================
// 2. start_seq = 四表 MAX(seq) (跨日, 含历史日)
// ============================================================================

TEST_F(TdDayLoadTest, StartSeqIsFourTableMaxAcrossDays) {
    {
        auto db = open_rw();
        insert_order(db, "acc1", "20260901", 1, "000000000001", 30,
                     dztrader::OrderStatus::AllTraded, 5, 0, 1000, dztrader::Direction::Long);
        insert_order(db, "acc1", "20260831", 2, "000000000002", 50,
                     dztrader::OrderStatus::AllTraded, 5, 0, 900,
                     dztrader::Direction::Long);  // 历史日更大 seq
        insert_trade(db, "acc1", "20260830", "T009", 55, 2);
        insert_position(db, "acc1", "20260901", "IF2506", 40, dztrader::Direction::Long);
        insert_taccount(db, "acc1", "20260901", 45);
    }
    auto ro = open_ro();
    auto day = load_trading_day(ro, "acc1", "20260901");
    EXPECT_EQ(day.start_seq, 55u);  // 跨日累积水位, 不因只装当日而回落
    ASSERT_EQ(day.orders.size(), 1u);
}

// ============================================================================
// 3. ext 恢复: order_ref / order_sys_id / update_time / volume_canceled / error_*
// ============================================================================

TEST_F(TdDayLoadTest, LoadRestoresOrderExt) {
    {
        auto db = open_rw();
        nlohmann::json ext = nlohmann::json::object();
        ext["order_sys_id"] = "123456";
        ext["error_id"] = 31;
        ext["error_msg"] = "ctp rejects";
        insert_order(db, "acc1", "20260901", 1, "000000000123", 8, dztrader::OrderStatus::Rejected,
                     0, 2, 1234, dztrader::Direction::Long, ext);
    }
    auto ro = open_ro();
    auto day = load_trading_day(ro, "acc1", "20260901");
    ASSERT_EQ(day.orders.size(), 1u);
    const auto& r = day.orders[0];
    EXPECT_STREQ(r.order_ref, "000000000123");
    EXPECT_STREQ(r.external_order_id, "123456");
    EXPECT_EQ(r.update_time, 1234);
    EXPECT_EQ(r.volume_canceled, 2);
    EXPECT_EQ(r.error_id, 31);
    EXPECT_STREQ(r.error_msg, "ctp rejects");
}

// direction 列读端必须按整数读 (写端 static_cast<int>).
TEST_F(TdDayLoadTest, DirectionReadAsInt) {
    {
        auto db = open_rw();
        insert_order(db, "acc1", "20260901", 1, "000000000001", 1, dztrader::OrderStatus::AllTraded,
                     5, 0, 1000, dztrader::Direction::Long);
        insert_order(db, "acc1", "20260901", 2, "000000000002", 2, dztrader::OrderStatus::AllTraded,
                     5, 0, 1000, dztrader::Direction::Short);
    }
    auto ro = open_ro();
    auto day = load_trading_day(ro, "acc1", "20260901");
    ASSERT_EQ(day.orders.size(), 2u);
    EXPECT_EQ(day.orders[0].base.direction, dztrader::Direction::Long);
    EXPECT_EQ(day.orders[1].base.direction, dztrader::Direction::Short);
}

// ============================================================================
// 4. AccountSeqAllocator: 首用播种 DB MAX、连续 next 单调、current 反映已分配;
//    库不可用 (provider -> nullptr) 回落到 1 且不抛.
// ============================================================================

TEST_F(TdDayLoadTest, SeqAllocatorSeedsFromDbMaxAndIsMonotonic) {
    {
        auto db = open_rw();
        insert_order(db, "acc1", "20260901", 1, "000000000001", 7, dztrader::OrderStatus::AllTraded,
                     5, 0, 1000, dztrader::Direction::Long);
        insert_trade(db, "acc1", "20260901", "T001", 9, 1);
    }
    auto ro = open_ro();
    AccountSeqAllocator alloc;
    alloc.set_db_provider([&ro]() -> SQLite::Database* { return &ro; });

    EXPECT_EQ(alloc.current("acc1"), 0u);  // 未分配过
    EXPECT_EQ(alloc.next("acc1"), 10u);    // DB MAX(seq)=9 -> 首个分配 10
    EXPECT_EQ(alloc.current("acc1"), 10u);
    EXPECT_EQ(alloc.next("acc1"), 11u);  // 只增不减
    EXPECT_EQ(alloc.current("acc1"), 11u);
    EXPECT_EQ(alloc.current("other"), 0u);  // 未用过的账户

    // 新分配器 (模拟 td 重启): 再次从 DB 播种, 不因内存丢失而回退
    AccountSeqAllocator fresh;
    fresh.set_db_provider([&ro]() -> SQLite::Database* { return &ro; });
    EXPECT_EQ(fresh.next("acc1"), 10u);
}

TEST_F(TdDayLoadTest, SeqAllocatorFallsBackWhenDbUnavailable) {
    AccountSeqAllocator alloc;
    alloc.set_db_provider([]() -> SQLite::Database* { return nullptr; });
    EXPECT_NO_THROW(EXPECT_EQ(alloc.next("acc1"), 1u));
    EXPECT_EQ(alloc.current("acc1"), 1u);
    EXPECT_EQ(alloc.next("acc1"), 2u);
}

// #13 AC4 的另一半: **空库** (该账户在库中没有任何行, W 不存在) 时, 无会话拒单仍必须拿到
// seq > 0 —— 从 1 起分配. 与上一条的区别: 上一条是「连接拿不到」(provider 返回 nullptr),
// 这条是「连接正常、库为空」(query_max_seq 返回 0), 是不同代码路径.
TEST_F(TdDayLoadTest, SeqAllocatorStartsAtOneForEmptyAccountInLiveDb) {
    auto ro = open_ro();
    AccountSeqAllocator alloc;
    alloc.set_db_provider([&ro]() -> SQLite::Database* { return &ro; });

    EXPECT_EQ(query_max_seq(ro, "acc_new"), 0u);  // 库可读, 但该账户无任何行
    EXPECT_EQ(alloc.next("acc_new"), 1u);         // 首个分配 = 1 (不是 0)
    EXPECT_EQ(alloc.next("acc_new"), 2u);         // 单调递增
    EXPECT_EQ(alloc.current("acc_new"), 2u);
    EXPECT_EQ(alloc.current("acc_never_used"), 0u);  // 未取号账户
}

// 会话在无会话拒单之后推进了 seq (DB 已提交) -> 分配器必须吸收该进展,
// 否则会话断线后的拒单会从旧种子续号, 与既有行撞 seq.
TEST_F(TdDayLoadTest, SeqAllocatorAbsorbsSessionProgress) {
    {
        auto db = open_rw();
        insert_order(db, "acc1", "20260901", 1, "000000000001", 3, dztrader::OrderStatus::AllTraded,
                     5, 0, 1000, dztrader::Direction::Long);
    }
    auto ro = open_ro();
    AccountSeqAllocator alloc;
    alloc.set_db_provider([&ro]() -> SQLite::Database* { return &ro; });
    EXPECT_EQ(alloc.next("acc1"), 4u);  // DB MAX(seq)=3
    EXPECT_EQ(alloc.current("acc1"), 4u);

    // 会话随后分配并提交 seq 5..9 (同一账户, 写入同一库)
    {
        auto db = open_rw();
        for (int i = 5; i <= 9; ++i) {
            insert_order(db, "acc1", "20260901", i, "000000000005", i,
                         dztrader::OrderStatus::AllTraded, 5, 0, 1000, dztrader::Direction::Long);
        }
    }
    EXPECT_EQ(alloc.next("acc1"), 10u);  // 吸收 DB MAX=9, 不撞号
}

// ============================================================================
// 5. build_no_session_reject: 字段齐全、strategy_id 原样、status=REJECTED、
//    remark、date/time 按入参
// ============================================================================

TEST_F(TdDayLoadTest, BuildNoSessionRejectFields) {
    dztrader::OrderReq req{};
    req.order_id = 12345;
    std::strcpy(req.strategy_id, "strat1");
    std::strcpy(req.account_id, "acc1");
    std::strcpy(req.instrument_id, "IF2506");
    req.direction = dztrader::Direction::Long;
    req.price_type = dztrader::PriceType::Limit;
    req.position_effect = dztrader::PositionEffect::Open;
    req.price = 3900.5;
    req.volume = 2;

    const int32_t day = dztrader::Date::from_year_month_day(2026, 9, 1).days_since_epoch();
    auto rec = build_no_session_reject(req, day, 9 * 3600 + 30 * 60 + 5, "账户未连接");

    EXPECT_EQ(rec.base.order_id, 12345);
    EXPECT_STREQ(rec.base.strategy_id, "strat1");
    EXPECT_STREQ(rec.base.account_id, "acc1");
    EXPECT_STREQ(rec.base.instrument_id, "IF2506");
    EXPECT_EQ(rec.base.direction, dztrader::Direction::Long);
    EXPECT_EQ(rec.base.price_type, dztrader::PriceType::Limit);
    EXPECT_EQ(rec.base.position_effect, dztrader::PositionEffect::Open);
    EXPECT_EQ(rec.base.price, 3900.5);
    EXPECT_EQ(rec.base.volume, 2);
    EXPECT_EQ(rec.base.volume_traded, 0);
    EXPECT_EQ(rec.base.status, dztrader::OrderStatus::Rejected);
    EXPECT_STREQ(rec.base.remark, "账户未连接");
    EXPECT_EQ(rec.base.date, dztrader::Date{day});
    EXPECT_EQ(rec.base.time, dztrader::Time{9 * 3600 + 30 * 60 + 5});
    EXPECT_STREQ(rec.trading_day, "20260901");
    EXPECT_EQ(rec.volume_canceled, 2);
    EXPECT_EQ(rec.error_id, -1);                // 本地拒单
    EXPECT_STREQ(rec.error_msg, "账户未连接");  // NOLINT(log-format)
    // seq 由调用方分配, 构造器留 0
    EXPECT_EQ(rec.base.seq, 0u);
}

// 成交字段: 不写 trade_time/trade_date/commission (schema v1 无列).
TEST_F(TdDayLoadTest, TradeRecordOnlySchemaV1Fields) {
    {
        auto db = open_rw();
        insert_trade(db, "acc1", "20260901", "T001", 3, 1);
    }
    auto ro = open_ro();
    auto day = load_trading_day(ro, "acc1", "20260901");
    ASSERT_EQ(day.trades.size(), 1u);
    EXPECT_STREQ(day.trades[0].base.trade_id, "T001");
    EXPECT_EQ(day.trades[0].base.seq, 3u);
    EXPECT_STREQ(day.trades[0].trading_day, "20260901");
}

// format_day_text: dztrader::Date -> "YYYYMMDD" 文本; 0/非法回落 "00000000"
// (登录日装载的 date 过滤值, 与拒单行 trading_day 列共用同一实现).
TEST_F(TdDayLoadTest, FormatDayText) {
    EXPECT_EQ(format_day_text(dztrader::Date::from_year_month_day(2026, 9, 1).days_since_epoch()),
              "20260901");
    EXPECT_EQ(format_day_text(0), "00000000");
    EXPECT_EQ(format_day_text(-1), "00000000");
}

// ============================================================================
// 6. OrderTradeAvgTracker: 每单成交累计 Σ价×量/Σ量 (契约 td-data-sync §3)
// ============================================================================

TEST(TdDayLoadOrderTradeAvgTest, SingleTradeAvgIsPrice) {
    OrderTradeAvgTracker t;
    t.add_trade(1, 3900.5, 3);
    ASSERT_TRUE(t.avg_price(1).has_value());
    EXPECT_DOUBLE_EQ(*t.avg_price(1), 3900.5);
    EXPECT_EQ(t.volume(1), 3);
}

TEST(TdDayLoadOrderTradeAvgTest, MultiTradeWeightedAvg) {
    OrderTradeAvgTracker t;
    t.add_trade(1, 3900.0, 1);  // 3900
    t.add_trade(1, 3903.0, 3);  // 11709
    // (3900*1 + 3903*3) / 4 = 15609 / 4 = 3902.25
    ASSERT_TRUE(t.avg_price(1).has_value());
    EXPECT_DOUBLE_EQ(*t.avg_price(1), 3902.25);
    EXPECT_EQ(t.volume(1), 4);
}

TEST(TdDayLoadOrderTradeAvgTest, OrdersIsolated) {
    OrderTradeAvgTracker t;
    t.add_trade(1, 3900.0, 2);
    t.add_trade(2, 4000.0, 5);
    EXPECT_DOUBLE_EQ(*t.avg_price(1), 3900.0);
    EXPECT_DOUBLE_EQ(*t.avg_price(2), 4000.0);
    EXPECT_EQ(t.volume(1), 2);
    EXPECT_EQ(t.volume(2), 5);
    EXPECT_FALSE(t.avg_price(3).has_value());  // 无成交
}

TEST(TdDayLoadOrderTradeAvgTest, NonPositiveVolumeIgnored) {
    OrderTradeAvgTracker t;
    t.add_trade(1, 3900.0, 0);   // 忽略
    t.add_trade(1, 3900.0, -2);  // 忽略
    EXPECT_FALSE(t.avg_price(1).has_value());
    EXPECT_EQ(t.volume(1), 0);
    t.add_trade(1, 3901.0, 1);
    EXPECT_DOUBLE_EQ(*t.avg_price(1), 3901.0);
    EXPECT_EQ(t.volume(1), 1);
}

TEST(TdDayLoadOrderTradeAvgTest, NonFinitePriceIgnored) {
    OrderTradeAvgTracker t;
    t.add_trade(1, std::numeric_limits<double>::quiet_NaN(), 1);
    t.add_trade(1, std::numeric_limits<double>::infinity(), 1);
    EXPECT_FALSE(t.avg_price(1).has_value());
    EXPECT_EQ(t.volume(1), 0);
    t.add_trade(1, 3900.0, 2);  // 有限价仍正常累计
    EXPECT_DOUBLE_EQ(*t.avg_price(1), 3900.0);
    EXPECT_EQ(t.volume(1), 2);
}

TEST(TdDayLoadOrderTradeAvgTest, NoTradesIsNulloptAndZeroVolume) {
    OrderTradeAvgTracker t;
    EXPECT_FALSE(t.avg_price(42).has_value());
    EXPECT_EQ(t.volume(42), 0);
}

TEST(TdDayLoadOrderTradeAvgTest, SeedAggregatesByOrderId) {
    std::vector<TradeRecord> trades;
    for (const auto& [order_id, price, volume] : std::vector<std::tuple<int64_t, double, int32_t>>{
             {1, 3900.0, 1}, {1, 3902.0, 3}, {2, 4000.0, 2}}) {
        TradeRecord r{};
        r.base.order_id = order_id;
        r.base.price = price;
        r.base.volume = volume;
        trades.push_back(r);
    }
    OrderTradeAvgTracker t;
    t.seed(trades);
    EXPECT_DOUBLE_EQ(*t.avg_price(1), 3901.5);  // (3900*1 + 3902*3) / 4
    EXPECT_EQ(t.volume(1), 4);
    EXPECT_DOUBLE_EQ(*t.avg_price(2), 4000.0);
    EXPECT_EQ(t.volume(2), 2);
}

TEST(TdDayLoadOrderTradeAvgTest, SeedAccumulatesOnExistingAcc) {
    OrderTradeAvgTracker t;
    t.add_trade(1, 4000.0, 1);
    TradeRecord r{};
    r.base.order_id = 1;
    r.base.price = 3900.0;
    r.base.volume = 1;
    t.seed({r});
    EXPECT_DOUBLE_EQ(*t.avg_price(1), 3950.0);  // 累加种子, 不重置
    EXPECT_EQ(t.volume(1), 2);
}

// ============================================================================
// 7. order_record_with_avg: 只改 base.avg_price, seq 与对比字段保持基准值
// ============================================================================

TEST(TdDayLoadOrderRecordWithAvgTest, OnlyAvgPriceChanges) {
    OrderRecord base{};
    base.base.order_id = 7;
    base.base.seq = 42;
    base.base.volume = 5;
    base.base.volume_traded = 2;
    base.base.status = dztrader::OrderStatus::PartTraded;
    base.base.avg_price = 0.0;
    base.update_time = 1000;
    base.volume_canceled = 1;
    std::strcpy(base.trading_day, "20260901");
    std::strcpy(base.order_ref, "000000000042");

    const OrderRecord out = order_record_with_avg(base, 3901.5);
    EXPECT_DOUBLE_EQ(out.base.avg_price, 3901.5);
    // 对比字段 (重放去重基准) 与 seq 一律不变 — 只有调用方分配 seq
    EXPECT_EQ(out.base.seq, 42u);
    EXPECT_EQ(out.update_time, 1000);
    EXPECT_EQ(out.volume_canceled, 1);
    EXPECT_EQ(out.base.volume_traded, 2);
    EXPECT_EQ(out.base.status, dztrader::OrderStatus::PartTraded);
    EXPECT_EQ(out.base.order_id, 7);
    EXPECT_STREQ(out.trading_day, "20260901");
    EXPECT_STREQ(out.order_ref, "000000000042");
    // 输入不被修改
    EXPECT_DOUBLE_EQ(base.base.avg_price, 0.0);
    EXPECT_EQ(base.base.seq, 42u);
}

// ============================================================================
// 8. load_trading_day 重建均价: 当日成交按 order_id 聚合覆盖装载委托 avg_price;
//    当日无成交的委托保留 DB 值 (不被清零; 跨日 GFD 昨日段不回填).
// ============================================================================

TEST_F(TdDayLoadTest, DayLoadRebuildsOrderAvgFromTrades) {
    {
        auto db = open_rw();
        // order 1: DB avg_price 是旧值 (昨日的 3900), 当日两笔成交 → 应被聚合均价覆盖
        insert_order(db, "acc1", "20260901", 1, "000000000001", 11,
                     dztrader::OrderStatus::PartTraded, 4, 0, 1000, dztrader::Direction::Long,
                     nlohmann::json::object(), 3900.0);
        insert_trade(db, "acc1", "20260901", "T001", 12, 1, 3900.0, 1);
        insert_trade(db, "acc1", "20260901", "T002", 13, 1, 3903.0, 3);
        // order 2: 当日无成交 (跨日 GFD 单) → 保留 DB 值, 不被清零
        insert_order(db, "acc1", "20260901", 2, "000000000002", 14,
                     dztrader::OrderStatus::NotTraded, 0, 0, 2000, dztrader::Direction::Long,
                     nlohmann::json::object(), 3888.5);
    }
    auto ro = open_ro();
    auto day = load_trading_day(ro, "acc1", "20260901");
    ASSERT_EQ(day.orders.size(), 2u);
    ASSERT_EQ(day.trades.size(), 2u);

    // 跟踪器 = 当日成交按 order_id 聚合
    ASSERT_TRUE(day.order_avgs.avg_price(1).has_value());
    EXPECT_DOUBLE_EQ(*day.order_avgs.avg_price(1), 3902.25);  // (3900*1 + 3903*3) / 4
    EXPECT_EQ(day.order_avgs.volume(1), 4);
    EXPECT_FALSE(day.order_avgs.avg_price(2).has_value());

    // 装载委托的 avg_price 与聚合均价一致
    EXPECT_DOUBLE_EQ(day.orders[0].base.avg_price, 3902.25);
    // 当日无成交的委托保留 DB 值
    EXPECT_DOUBLE_EQ(day.orders[1].base.avg_price, 3888.5);
}

TEST_F(TdDayLoadTest, DayLoadIgnoresHistoryDayTradesForAvg) {
    {
        auto db = open_rw();
        insert_order(db, "acc1", "20260901", 1, "000000000001", 11,
                     dztrader::OrderStatus::PartTraded, 4, 0, 1000, dztrader::Direction::Long,
                     nlohmann::json::object(), 3900.0);
        insert_trade(db, "acc1", "20260831", "T900", 9, 1, 3800.0, 5);  // 历史日成交
    }
    auto ro = open_ro();
    auto day = load_trading_day(ro, "acc1", "20260901");
    ASSERT_EQ(day.orders.size(), 1u);
    EXPECT_TRUE(day.trades.empty());
    // 历史日成交不参与均价重建 (契约 §3 只装当日)
    EXPECT_FALSE(day.order_avgs.avg_price(1).has_value());
    EXPECT_DOUBLE_EQ(day.orders[0].base.avg_price, 3900.0);  // 保留 DB 值
}

TEST_F(TdDayLoadTest, DayLoadEmptyAccountHasEmptyAvgTracker) {
    auto ro = open_ro();
    auto day = load_trading_day(ro, "acc_empty", "20260901");
    EXPECT_TRUE(day.orders.empty());
    EXPECT_TRUE(day.trades.empty());
    EXPECT_FALSE(day.order_avgs.avg_price(1).has_value());
    EXPECT_EQ(day.order_avgs.volume(1), 0);
}

// ============================================================================
// 9. #553: 登录日装载重建撤单定位信息 (进程重启后, 重启前的挂单仍可撤)
//
// 缺陷之所以存在: CancelContext 原先只在 place_order() 里登记, 进程重启后内存映射为空,
// 而登录日装载只重建了重放过滤器 (去重基准) —— 重启前的挂单撤不掉, 只有一条 WARN.
// 本组用真交易库 schema + 带 ext 的当日委托行, 断言重建出的:
// - order_ref -> order_id 映射 (CTP 重放旧委托时复用原 order_id, 不 generate 新号);
// - CancelContext: 方式 A 定位字段 (OrderSysID + ExchangeID) + 公共必填 InstrumentID;
// - 重建判据 = 有没有定位字段 (`has_cancel_location`, #788), **与来源无关**: 外部单 (/external)
//   只要带定位信息同样重建 (因此同样可撤); 没有定位字段的行不建映射也不建上下文.
// ============================================================================

TEST(TdDayLoadCancelLocationTest, CapabilityIsDecidedByLocationFieldsOnly) {
    // #788: 能力判据 = 有没有定位字段，与来源无关。
    OrderRecord order{};
    EXPECT_FALSE(has_cancel_location(order)) << "a row without any locator has no capability";

    std::strcpy(order.order_ref, "000000000001");
    EXPECT_TRUE(has_cancel_location(order)) << "the parent's OrderRef is a locator";

    order = OrderRecord{};
    std::strcpy(order.external_order_id, "    900001");
    EXPECT_TRUE(has_cancel_location(order)) << "the parent's OrderSysID is a locator";

    order = OrderRecord{};
    order.legs.push_back(OrderLegRecord{});
    EXPECT_FALSE(has_cancel_location(order)) << "a leg without a locator adds no capability";
    std::strcpy(order.legs.front().order_ref, "000000000002");
    EXPECT_TRUE(has_cancel_location(order)) << "any leg's OrderRef is a locator";

    order = OrderRecord{};
    order.legs.push_back(OrderLegRecord{});
    std::strcpy(order.legs.front().external_order_id, "    900002");
    EXPECT_TRUE(has_cancel_location(order)) << "any leg's OrderSysID is a locator";
}

TEST_F(TdDayLoadTest, DayLoadSeedRebuildsCancelLocatorFromExt) {
    {
        auto db = open_rw();
        // 已回报的本地挂单: order_ref 与 OrderSysID 都在 ext 里 (OrderSysID 按回报原样)
        nlohmann::json ext = nlohmann::json::object();
        ext["order_sys_id"] = "    900011";
        insert_order(db, "acc1", "20260901", 11, "000000000011", 10,
                     dztrader::OrderStatus::NotTraded, 0, 0, 1000, dztrader::Direction::Long, ext);
        // 刚提交就重启的本地单: 回报未到, ext 里没有 OrderSysID, 只有 order_ref
        insert_order(db, "acc1", "20260901", 12, "000000000012", 11,
                     dztrader::OrderStatus::Submitting, 0, 0, 0, dztrader::Direction::Long);
        // 外部单: 策略标识 /external, 不属于本系统发出的委托
        insert_order(db, "acc1", "20260901", 13, "000000000013", 12,
                     dztrader::OrderStatus::NotTraded, 0, 0, 1000, dztrader::Direction::Long);
        SQLite::Statement s(
            db, "UPDATE orders SET strategy_id = ? WHERE account_id='acc1' AND order_id=13");
        s.bind(1, dztrader::platform::STRATEGY_ID_EXTERNAL);
        s.exec();
        // 本地单的策略标识同样在列里: 重建撤单映射时一并带回 (重放回报的 strategy_id 回填依赖它)
        SQLite::Statement s2(
            db, "UPDATE orders SET strategy_id = ? WHERE account_id='acc1' AND order_id=11");
        s2.bind(1, "demo_strategy");
        s2.exec();
    }
    auto ro = open_ro();
    auto day = load_trading_day(ro, "acc1", "20260901");
    ASSERT_EQ(day.orders.size(), 3u);

    OrderRefMap map;
    rebuild_order_mappings(map, day.orders);

    // 方式 A 的定位字段齐全: OrderSysID + ExchangeID, 与会话无关 (重连/重启后仍有效)
    const CancelContext* ctx = map.find_cancel_context(11, "000000000011");
    ASSERT_NE(ctx, nullptr);
    EXPECT_EQ(ctx->order_ref, "000000000011");
    EXPECT_EQ(ctx->order_sys_id, "    900011") << "OrderSysID must be restored verbatim from ext";
    EXPECT_EQ(ctx->exchange_id, "CFFEX");
    EXPECT_EQ(ctx->instrument_id, "IF2506");
    EXPECT_EQ(ctx->front_id, 0) << "session-scoped fields are not persisted";
    EXPECT_EQ(ctx->session_id, 0);

    // 回报未到的单: 只有 order_ref; 方式 A 不可用 → cancel_order 本地失败并记录 (不静默)
    const CancelContext* pending = map.find_cancel_context(12, "000000000012");
    ASSERT_NE(pending, nullptr);
    EXPECT_EQ(pending->order_ref, "000000000012");
    EXPECT_TRUE(pending->order_sys_id.empty());

    // order_ref -> order_id: CTP 重放旧委托时复用原 order_id
    const dztrader::OrderId* by_ref = map.find_by_order_ref("000000000011");
    ASSERT_NE(by_ref, nullptr);
    EXPECT_EQ(*by_ref, 11);
    // 策略标识随映射重建: 重启后重放回报仍能按策略归因 (不落成空串)
    const std::string* strategy = map.find_strategy(11);
    ASSERT_NE(strategy, nullptr);
    EXPECT_EQ(*strategy, "demo_strategy");

    // 外部单同样参与重建（#788）：能力判定只看定位字段，与来源无关。策略列 `/external`
    // 也从库里还原（重放回报的归属回填依赖它）。
    const dztrader::OrderId* ext_by_ref = map.find_by_order_ref("000000000013");
    ASSERT_NE(ext_by_ref, nullptr);
    EXPECT_EQ(*ext_by_ref, 13);
    const std::vector<CancelContext>* ext_contexts = map.find_cancel_contexts(13);
    ASSERT_NE(ext_contexts, nullptr) << "an external row with a locator must be rebuilt";
    ASSERT_EQ(ext_contexts->size(), 1u);
    EXPECT_EQ(ext_contexts->front().order_ref, "000000000013");
    const std::string* ext_strategy = map.find_strategy(13);
    ASSERT_NE(ext_strategy, nullptr);
    EXPECT_EQ(*ext_strategy, dztrader::platform::STRATEGY_ID_EXTERNAL)
        << "the DB attribution must survive the rebuild (replay reports keep it)";
}

TEST_F(TdDayLoadTest, RebuildSkipsRowsWithoutLocationFields) {
    // #788: 能力判定只看定位字段。父单两个单值键都空、又没有 leg 数组的行无法重建定位
    // 上下文（建一条空上下文只会让批量撤单把「撤不了」误分类），因此不参与重建 ——
    // 与来源（是不是 `/external`）无关。
    {
        auto db = open_rw();
        insert_order(db, "acc1", "20260901", 14, /*order_ref=*/"", 10,
                     dztrader::OrderStatus::NotTraded, 0, 0, 0, dztrader::Direction::Long);
        SQLite::Statement s(
            db, "UPDATE orders SET strategy_id = ? WHERE account_id='acc1' AND order_id=14");
        s.bind(1, dztrader::platform::STRATEGY_ID_EXTERNAL);
        s.exec();
    }
    auto ro = open_ro();
    auto day = load_trading_day(ro, "acc1", "20260901");
    ASSERT_EQ(day.orders.size(), 1u);

    OrderRefMap map;
    rebuild_order_mappings(map, day.orders);

    EXPECT_EQ(map.size(), 0u) << "a row without any locator must not enter the ref map";
    EXPECT_EQ(map.find_cancel_contexts(14), nullptr)
        << "an empty locator context would be uncancellable but look 'known'";
    EXPECT_EQ(map.find_strategy(14), nullptr) << "nothing to rebuild for an unlocatable row";
}

// ============================================================================
// #583: 多 leg 父单 —— `orders.ext.legs` 数组逐 leg 重建
//
// 旧实现的两个后果（本组用例分别钉住）：
// 1. 撤单：`CancelContext` 是按父单单槽存的，登录日装载对每个父单只建 1 条 ——
//    AUTO 拆 3 leg 的父单重启后只能撤 1 个 leg；
// 2. 重放识别：单值 `order_ref` 只表示主 leg，另外 2 个 leg 的 `OrderRef` 没进映射，
//    CTP 重放它们时会被当成**外部单**新造 `order_id`（orders 行数虚增、成交挂错）。
// ============================================================================

TEST_F(TdDayLoadTest, RebuildRestoresAllLegCancelLocatorsFromLegArray) {
    {
        auto db = open_rw();
        // 3-leg AUTO 父单（平昨 + 平今 + 补开仓），3 条 leg 都已回报。
        // 单值键表示主 leg（第 1 条），legs 数组存全部 3 条。
        nlohmann::json ext = nlohmann::json::object();
        ext[kOrderExtOrderSysId] = "    900101";
        ext["leg_position_effect"] = static_cast<int>(dztrader::PositionEffect::CloseYesterday);
        ext[kOrderExtLegs] = nlohmann::json::array(
            {make_leg_ext("000000000101", "    900101", dztrader::PositionEffect::CloseYesterday,
                          dztrader::OrderStatus::NotTraded, 2, 0),
             make_leg_ext("000000000102", "    900102", dztrader::PositionEffect::CloseToday,
                          dztrader::OrderStatus::NotTraded, 1, 0),
             make_leg_ext("000000000103", "    900103", dztrader::PositionEffect::Open,
                          dztrader::OrderStatus::NotTraded, 2, 0)});
        insert_order(db, "acc1", "20260901", 101, "000000000101", 10,
                     dztrader::OrderStatus::NotTraded, 0, 0, 1720000100, dztrader::Direction::Short,
                     ext, /*avg_price=*/0.0, dztrader::PositionEffect::Auto);
    }
    auto ro = open_ro();
    auto day = load_trading_day(ro, "acc1", "20260901");
    ASSERT_EQ(day.orders.size(), 1u);
    ASSERT_EQ(day.orders[0].legs.size(), 3u) << "the leg array must be parsed into OrderRecord";

    OrderRefMap map;
    rebuild_order_mappings(map, day.orders);

    // 核心 AC: 父单可挂 N 个撤单定位上下文，不再互相覆盖。
    const std::vector<CancelContext>* contexts = map.find_cancel_contexts(101);
    ASSERT_NE(contexts, nullptr);
    ASSERT_EQ(contexts->size(), 3u) << "one cancel context per leg, not one per parent";
    const char* const refs[] = {"000000000101", "000000000102", "000000000103"};
    const char* const sys_ids[] = {"    900101", "    900102", "    900103"};
    for (std::size_t i = 0; i < contexts->size(); ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ((*contexts)[i].order_ref, refs[i]) << "registration order = send order";
        EXPECT_EQ((*contexts)[i].order_sys_id, sys_ids[i]);
        EXPECT_EQ((*contexts)[i].exchange_id, "CFFEX");
        EXPECT_EQ((*contexts)[i].instrument_id, "IF2506");
        EXPECT_EQ((*contexts)[i].front_id, 0) << "session-scoped fields are not persisted";
        EXPECT_EQ((*contexts)[i].session_id, 0);
    }
    // 逐 leg 的 order_ref -> order_id 映射同样恢复：CTP 重放这 3 条 leg 时
    // 全部命中本地父单，不会被当成外部单。
    for (int i = 0; i < 3; ++i) {
        const dztrader::OrderId* by_ref = map.find_by_order_ref(refs[i]);
        ASSERT_NE(by_ref, nullptr) << refs[i];
        EXPECT_EQ(*by_ref, 101);
    }
}

TEST_F(TdDayLoadTest, RebuildRestoresExternalMultiLegCancelLocators) {
    // #788: 外部单的多 leg 父单走**同一条**重建路径 —— 每个 leg 各一条映射与一条上下文，
    // 重启后可按方式 A 逐 leg 撤（来源不参与能力判定，只保留归属 `/external`）。
    {
        auto db = open_rw();
        nlohmann::json ext = nlohmann::json::object();
        ext[kOrderExtOrderSysId] = "    900701";
        ext[kOrderExtLegs] = nlohmann::json::array(
            {make_leg_ext("000000000701", "    900701", dztrader::PositionEffect::Open,
                          dztrader::OrderStatus::NotTraded, 1, 0),
             make_leg_ext("000000000702", "    900702", dztrader::PositionEffect::Open,
                          dztrader::OrderStatus::NotTraded, 1, 0)});
        insert_order(db, "acc1", "20260901", 701, "000000000701", 10,
                     dztrader::OrderStatus::NotTraded, 0, 0, 1720000100, dztrader::Direction::Long,
                     ext);
        SQLite::Statement s(
            db, "UPDATE orders SET strategy_id = ? WHERE account_id='acc1' AND order_id=701");
        s.bind(1, dztrader::platform::STRATEGY_ID_EXTERNAL);
        s.exec();
    }
    auto ro = open_ro();
    auto day = load_trading_day(ro, "acc1", "20260901");
    ASSERT_EQ(day.orders.size(), 1u);
    ASSERT_EQ(day.orders[0].legs.size(), 2u);

    OrderRefMap map;
    rebuild_order_mappings(map, day.orders);

    const std::vector<CancelContext>* contexts = map.find_cancel_contexts(701);
    ASSERT_NE(contexts, nullptr) << "an external multi-leg parent must be rebuilt too";
    ASSERT_EQ(contexts->size(), 2u) << "one cancel context per leg";
    EXPECT_EQ((*contexts)[0].order_ref, "000000000701");
    EXPECT_EQ((*contexts)[0].order_sys_id, "    900701");
    EXPECT_EQ((*contexts)[1].order_ref, "000000000702");
    EXPECT_EQ((*contexts)[1].order_sys_id, "    900702");
    for (const char* ref : {"000000000701", "000000000702"}) {
        const dztrader::OrderId* by_ref = map.find_by_order_ref(ref);
        ASSERT_NE(by_ref, nullptr) << ref;
        EXPECT_EQ(*by_ref, 701);
    }
    const std::string* strategy = map.find_strategy(701);
    ASSERT_NE(strategy, nullptr);
    EXPECT_EQ(*strategy, dztrader::platform::STRATEGY_ID_EXTERNAL);
}

TEST_F(TdDayLoadTest, RebuildSkipsLegWithoutLocatorContext) {
    // #788: 行级判据（任一 leg 有定位字段即重建）通过后，逐 leg 仍要守「两个定位键都空
    // 就不建空上下文」——空上下文撤不掉，却会让批量撤单把「上下文存在」误读成「可撤」。
    {
        auto db = open_rw();
        nlohmann::json ext = nlohmann::json::object();
        ext[kOrderExtOrderSysId] = "    900801";
        ext[kOrderExtLegs] = nlohmann::json::array(
            {make_leg_ext("000000000801", "    900801", dztrader::PositionEffect::Open,
                          dztrader::OrderStatus::NotTraded, 1, 0),
             // 第二条 leg 没有任何柜台坐标（写端损坏 / 混版残留的形态）。
             make_leg_ext("", "", dztrader::PositionEffect::Open, dztrader::OrderStatus::NotTraded,
                          1, 0)});
        insert_order(db, "acc1", "20260901", 801, "000000000801", 10,
                     dztrader::OrderStatus::NotTraded, 0, 0, 1720000100, dztrader::Direction::Long,
                     ext);
    }
    auto ro = open_ro();
    auto day = load_trading_day(ro, "acc1", "20260901");
    ASSERT_EQ(day.orders.size(), 1u);
    ASSERT_EQ(day.orders[0].legs.size(), 2u);

    OrderRefMap map;
    rebuild_order_mappings(map, day.orders);

    const std::vector<CancelContext>* contexts = map.find_cancel_contexts(801);
    ASSERT_NE(contexts, nullptr);
    ASSERT_EQ(contexts->size(), 1u) << "the locator-less leg must not register an empty context";
    EXPECT_EQ((*contexts)[0].order_ref, "000000000801");
    EXPECT_EQ((*contexts)[0].order_sys_id, "    900801");
}

TEST_F(TdDayLoadTest, RebuildPatchesPrimaryLegWhenLegArrayOmitsIt) {
    // 数组缺主 leg（写端损坏 / 混版残留）：单值键仍必须建出映射与撤单上下文 —— 否则主 leg
    // 撤不掉，且 CTP 重放它会因映射缺失被当成外部单。
    {
        auto db = open_rw();
        nlohmann::json ext = nlohmann::json::object();
        ext[kOrderExtOrderSysId] = "    900105";
        ext[kOrderExtLegs] = nlohmann::json::array(
            {make_leg_ext("000000000106", "    900106", dztrader::PositionEffect::Open,
                          dztrader::OrderStatus::NotTraded, 1, 0)});
        insert_order(db, "acc1", "20260901", 105, "000000000105", 10,
                     dztrader::OrderStatus::NotTraded, 0, 0, 1720000100, dztrader::Direction::Long,
                     ext);
    }
    auto ro = open_ro();
    auto day = load_trading_day(ro, "acc1", "20260901");
    ASSERT_EQ(day.orders.size(), 1u);

    OrderRefMap map;
    rebuild_order_mappings(map, day.orders);
    const std::vector<CancelContext>* contexts = map.find_cancel_contexts(105);
    ASSERT_NE(contexts, nullptr);
    ASSERT_EQ(contexts->size(), 2u) << "array leg + patched primary leg";
    const CancelContext* primary = map.find_cancel_context(105, "000000000105");
    ASSERT_NE(primary, nullptr);
    EXPECT_EQ(primary->order_sys_id, "    900105");
    EXPECT_NE(map.find_by_order_ref("000000000106"), nullptr);
}

TEST_F(TdDayLoadTest, LegArrayCoexistsWithLegacyKeysAndToleratesUnknownShapes) {
    // 兼容性：新数组键与旧单值键并存 —— 数组给出全部 leg，单值键仍是主 leg 的回落；
    // 未知键（模拟未来写端 / 老读端场景）与坏形状（legs 不是数组、元素不是对象）都不得
    // 让装载崩溃，按「取零值 / 忽略」处理（ADR 0041 §1）。
    {
        auto db = open_rw();
        nlohmann::json ext = nlohmann::json::object();
        ext[kOrderExtOrderSysId] = "    900201";
        ext["future_top_level_key"] = {{"nested", true}, {"count", 3}};
        nlohmann::json legs = nlohmann::json::array();
        legs.push_back(make_leg_ext("000000000201", "    900201",
                                    dztrader::PositionEffect::CloseYesterday,
                                    dztrader::OrderStatus::NotTraded, 2, 0));
        // 坏元素：不是对象 → 跳过
        legs.push_back("not-an-object");
        // 坏元素：字段类型不符 → 对应字段取零值，元素本身仍可恢复（order_ref 有效）
        nlohmann::json bad = nlohmann::json::object();
        bad["order_ref"] = "000000000202";
        bad["order_sys_id"] = 12345;  // 不是字符串 → 忽略该键
        bad["effect"] = "close";      // 不是整数 → 忽略该键
        bad["future_leg_key"] = 7;    // 未知键 → 忽略
        legs.push_back(bad);
        ext[kOrderExtLegs] = legs;
        insert_order(db, "acc1", "20260901", 201, "000000000201", 10,
                     dztrader::OrderStatus::NotTraded, 0, 0, 1720000100, dztrader::Direction::Short,
                     ext, /*avg_price=*/0.0, dztrader::PositionEffect::Auto);
        // 另一行：legs 键存在但**不是数组**（旧写端 / 损坏数据）→ 忽略，回落单值键。
        nlohmann::json bad_shape = nlohmann::json::object();
        bad_shape[kOrderExtOrderSysId] = "    900202";
        bad_shape[kOrderExtLegs] = "broken";
        insert_order(db, "acc1", "20260901", 202, "000000000202", 11,
                     dztrader::OrderStatus::NotTraded, 0, 0, 1720000100, dztrader::Direction::Long,
                     bad_shape);
    }
    auto ro = open_ro();
    auto day = load_trading_day(ro, "acc1", "20260901");
    ASSERT_EQ(day.orders.size(), 2u);
    EXPECT_EQ(day.orders[0].legs.size(), 2u)
        << "malformed array elements are skipped, valid siblings survive";
    EXPECT_EQ(day.orders[0].legs[0].order_ref, std::string("000000000201"));
    EXPECT_TRUE(day.orders[0].legs[0].external_order_id[0] != '\0');
    EXPECT_EQ(day.orders[0].legs[1].order_ref, std::string("000000000202"));
    EXPECT_EQ(std::string(day.orders[0].legs[1].external_order_id), "")
        << "wrong-typed order_sys_id is ignored (zero value), not fatal";
    EXPECT_EQ(static_cast<int>(day.orders[0].legs[1].position_effect),
              static_cast<int>(dztrader::PositionEffect::Auto))
        << "wrong-typed effect falls back to the zero value";
    // 坏形状行：legs 不是数组 → 空数组，回落单值键重建（不崩）。
    EXPECT_TRUE(day.orders[1].legs.empty());

    OrderRefMap map;
    rebuild_order_mappings(map, day.orders);
    const std::vector<CancelContext>* contexts = map.find_cancel_contexts(201);
    ASSERT_NE(contexts, nullptr);
    EXPECT_EQ(contexts->size(), 2u);
    const CancelContext* legacy = map.find_cancel_context(202, "000000000202");
    ASSERT_NE(legacy, nullptr) << "a non-array legs value must fall back to the single-value keys";
    EXPECT_EQ(legacy->order_sys_id, "    900202");
}

TEST_F(TdDayLoadTest, OrderExtLegsRoundTripThroughPersistWriter) {
    // 写读闭环：生产写端只按 `OrderRecord.legs` 落 `orders.ext.legs`，登录日装载再解析回来
    // —— 两边共用 `td_persist_records.h` 的键常量，本用例防「写端写 A、读端读 B」的静默漂移。
    OrderRecord multi{};
    std::strcpy(multi.base.account_id, "acc1");
    std::strcpy(multi.base.strategy_id, "strat1");
    std::strcpy(multi.base.instrument_id, "IF2506");
    std::strcpy(multi.base.exchange_id, "CFFEX");
    multi.base.order_id = 301;
    multi.base.direction = dztrader::Direction::Short;
    multi.base.position_effect = dztrader::PositionEffect::Auto;
    multi.base.status = dztrader::OrderStatus::PartTraded;
    multi.base.volume = 5;
    multi.base.volume_traded = 1;
    multi.base.date = dztrader::Date{20260901};
    multi.base.time = dztrader::Time{34245};
    multi.base.seq = 10;
    std::strcpy(multi.trading_day, "20260901");
    std::strcpy(multi.order_ref, "000000000301");
    std::strcpy(multi.external_order_id, "    900301");
    multi.legs.push_back(OrderLegRecord{
        .order_ref = "000000000301",
        .external_order_id = "    900301",
        .position_effect = static_cast<int8_t>(dztrader::PositionEffect::CloseYesterday),
        .status = static_cast<int8_t>(dztrader::OrderStatus::AllTraded),
        .volume = 2,
        .volume_traded = 1,
        .volume_canceled = 0,
        .time = 34245,
        .insert_time = 1720000000,
        .update_time = 1720000100,
        // #810: 各 leg 各带自己的会话坐标。**必须是不同的值**——
        // 全设 0 时写端不写键、读端缺键取 0，用例在「leg 会话键
        // 完全失效」时依然全绿（新字段被空跑覆盖）。
        .front_id = 1,
        .session_id = 1234});
    multi.legs.push_back(
        OrderLegRecord{.order_ref = "000000000302",
                       .external_order_id = "    900302",
                       .position_effect = static_cast<int8_t>(dztrader::PositionEffect::CloseToday),
                       .status = static_cast<int8_t>(dztrader::OrderStatus::NotTraded),
                       .volume = 1,
                       .volume_traded = 0,
                       .volume_canceled = 0,
                       .time = 34246,
                       .insert_time = 1720000001,
                       .update_time = 1720000101,
                       .front_id = 1,
                       .session_id = 5678});  // 换了会话（重连）
    multi.legs.push_back(
        OrderLegRecord{.order_ref = "000000000303",
                       .external_order_id = "",
                       .position_effect = static_cast<int8_t>(dztrader::PositionEffect::Open),
                       .status = static_cast<int8_t>(dztrader::OrderStatus::Submitting),
                       .volume = 2,
                       .volume_traded = 0,
                       .volume_canceled = 0,
                       .time = 0,
                       .insert_time = 0,
                       .update_time = 0,
                       // 未回报的 leg：柜台还没分配会话坐标 → 0（不写键）。
                       // 与「回报到达后回填」的真值形态一致。
                       .front_id = 0,
                       .session_id = 0});
    // 单 leg 父单：写端不落数组（单值键已完整表达），读端回落到单值键。
    OrderRecord single{};
    single.base = multi.base;
    single.base.order_id = 302;
    single.base.volume = 1;
    single.base.volume_traded = 0;
    single.base.status = dztrader::OrderStatus::NotTraded;
    std::strcpy(single.trading_day, "20260901");
    std::strcpy(single.order_ref, "000000000302");
    std::strcpy(single.external_order_id, "    900302");
    {
        PersistWriter w(db_path_, "dztd_test", PersistRole::Trade);
        w.open();
        w.start_writer();
        w.enqueue(PersistTask{.kind = PersistTask::Kind::Order, .data = multi});
        w.enqueue(PersistTask{.kind = PersistTask::Kind::Order, .data = single});
        auto token = w.enqueue_flush_signal();
        ASSERT_TRUE(w.wait_flush(token, std::chrono::seconds(5)));
        w.stop();
    }
    {
        auto db = open_ro();
        auto day = load_trading_day(db, "acc1", "20260901");
        ASSERT_EQ(day.orders.size(), 2u);
        const auto& restored = day.orders[0];
        ASSERT_EQ(restored.legs.size(), 3u);
        EXPECT_EQ(restored.legs[0].order_ref, std::string("000000000301"));
        EXPECT_EQ(restored.legs[0].external_order_id, std::string("    900301"));
        EXPECT_EQ(static_cast<int>(restored.legs[0].position_effect),
                  static_cast<int>(dztrader::PositionEffect::CloseYesterday));
        EXPECT_EQ(static_cast<int>(restored.legs[0].status),
                  static_cast<int>(dztrader::OrderStatus::AllTraded));
        EXPECT_EQ(restored.legs[0].volume, 2);
        EXPECT_EQ(restored.legs[0].volume_traded, 1);
        EXPECT_EQ(restored.legs[0].update_time, 1720000100);
        EXPECT_EQ(restored.legs[2].order_ref, std::string("000000000303"));
        EXPECT_EQ(static_cast<int>(restored.legs[2].status),
                  static_cast<int>(dztrader::OrderStatus::Submitting))
            << "a planned leg must survive the round trip (restart replay identification)";
        // #810: leg 各自的会话坐标必须往返一致。多 leg 父单重启后是按 leg 建映射键的
        // （`rebuild_order_mappings` 取 leg 自己的坐标），这两条钉住写读两端口径一致 ——
        // 只测父单主 leg 的坐标会漏掉「数组元素里的会话键写 A 读 B」。
        EXPECT_EQ(restored.legs[0].front_id, 1);
        EXPECT_EQ(restored.legs[0].session_id, 1234);
        EXPECT_EQ(restored.legs[1].front_id, 1);
        EXPECT_EQ(restored.legs[1].session_id, 5678)
            << "a leg from the reconnected session keeps its own session id";
        // 未回报的 leg 两者皆 0：写端对 0 不写键，读端缺键取 0，无法区分「写了 0」与「没写」
        // —— 这条钉的是「不得把别的 leg 的坐标串过来」，不是「0 被写对了」。
        EXPECT_EQ(restored.legs[2].front_id, 0);
        EXPECT_EQ(restored.legs[2].session_id, 0)
            << "an unreported leg has no counter session coordinate (writes no key)";
        EXPECT_EQ(day.orders[1].legs.size(), 0u)
            << "single-leg parents rely on the single-value keys (no redundant array)";
    }
    {
        // 通过真实 DB 列确认写端形状：多 leg 行有数组，单 leg 行没有。
        auto db = open_ro();
        SQLite::Statement stmt(db,
                               "SELECT json_type(ext, '$.legs') FROM orders WHERE order_id = 301");
        ASSERT_TRUE(stmt.executeStep());
        EXPECT_EQ(stmt.getColumn(0).getString(), "array");
        SQLite::Statement stmt2(db,
                                "SELECT json_type(ext, '$.legs') FROM orders WHERE order_id = 302");
        ASSERT_TRUE(stmt2.executeStep());
        EXPECT_TRUE(stmt2.getColumn(0).isNull());
    }
}

// ============================================================================
// #810: 柜台会话坐标 (FrontID, SessionID) 的持久化与重建
//
// CTP 的 `OrderRef` 唯一性作用域是 **(FrontID, SessionID)** —— 同一个 `OrderRef` 在两会话
// 是两笔不同委托（`MaxOrderRef` 按会话给，同账户重登 / 两套栈并存都会复用号段）。
// `OrderRefMap` 的键改带会话维度后，**进程重启时这一维只能从库里恢复**：不存 / 不读，
// 重建出来的映射就退回单键，跨会话同号立刻互相覆盖 —— 重放时新单被当重复 `kSkip` 吞掉
// （#803 item26 实测 orders=9 只落 3 行），或旧单被认成新 order_id 致 order_sys_id 错配。
// 本组三段各钉一端：写读闭环（ext 键）、重建（键真的带会话）、以及历史行的向后兼容。
// ============================================================================

TEST_F(TdDayLoadTest, OrderExtRoundTripsSessionCoordinates) {
    // 第一段：`orders.ext` 的 front_id / session_id 写读闭环。
    // 观察面是**生产的两端**（`PersistWriter` 落库 + `load_day_orders` 装载），不是手写 JSON
    // —— 只断言 ext 字符串形状会漏掉「写端写 A、读端读 B」的静默漂移（同 #583 数组的做法）。
    OrderRecord with_session{};
    std::strcpy(with_session.base.account_id, "acc1");
    std::strcpy(with_session.base.strategy_id, "strat1");
    std::strcpy(with_session.base.instrument_id, "IF2506");
    std::strcpy(with_session.base.exchange_id, "CFFEX");
    with_session.base.order_id = 401;
    with_session.base.direction = dztrader::Direction::Long;
    with_session.base.status = dztrader::OrderStatus::NotTraded;
    with_session.base.volume = 1;
    with_session.base.date = dztrader::Date{20260901};
    with_session.base.seq = 10;
    std::strcpy(with_session.trading_day, "20260901");
    std::strcpy(with_session.order_ref, "000000000401");
    std::strcpy(with_session.external_order_id, "    900401");
    with_session.front_id = 1;  // 会话 B（重连后）
    with_session.session_id = 5678;
    // 历史行：两个键都不写（老版本写端 / 柜台早期回报未填），读端必须得到 0/0。
    OrderRecord legacy{};
    legacy.base = with_session.base;
    legacy.base.order_id = 402;
    legacy.base.seq = 11;
    std::strcpy(legacy.trading_day, "20260901");
    std::strcpy(legacy.order_ref, "000000000402");
    std::strcpy(legacy.external_order_id, "    900402");
    {
        PersistWriter w(db_path_, "dztd_test", PersistRole::Trade);
        w.open();
        w.start_writer();
        w.enqueue(PersistTask{.kind = PersistTask::Kind::Order, .data = with_session});
        w.enqueue(PersistTask{.kind = PersistTask::Kind::Order, .data = legacy});
        auto token = w.enqueue_flush_signal();
        ASSERT_TRUE(w.wait_flush(token, std::chrono::seconds(5)));
        w.stop();
    }
    auto ro = open_ro();
    auto day = load_trading_day(ro, "acc1", "20260901");
    ASSERT_EQ(day.orders.size(), 2u);
    const auto& restored = day.orders[0];
    EXPECT_EQ(restored.base.order_id, 401);
    EXPECT_EQ(restored.front_id, 1) << "the session dimension must survive the round trip";
    EXPECT_EQ(restored.session_id, 5678)
        << "without it the rebuilt map keys by OrderRef alone (#810 regression)";
    // 向后兼容：缺键 = 会话未知，不崩、不猜（历史行的 #553 能力靠「会话未知档」保住）。
    EXPECT_EQ(day.orders[1].front_id, 0) << "missing ext keys must load as the unknown session";
    EXPECT_EQ(day.orders[1].session_id, 0);
    // 写端对 0 不写键（与其余 ext 键同口径），因此这一行根本没有这两个键。
    SQLite::Database db(db_path_, SQLite::OPEN_READONLY);
    db.exec("PRAGMA busy_timeout=5000");
    SQLite::Statement stmt(
        db,
        "SELECT json_type(ext, '$.front_id'), json_type(ext, '$.session_id') FROM orders"
        " WHERE order_id = 402");
    ASSERT_TRUE(stmt.executeStep());
    EXPECT_TRUE(stmt.getColumn(0).isNull()) << "a zero session coordinate writes no key";
    EXPECT_TRUE(stmt.getColumn(1).isNull());
}

TEST_F(TdDayLoadTest, RebuildRestoresSessionDimensionForKeyedByBothSessions) {
    // 第二段：重建后的映射**真的带会话维度**。
    // 两会话的委托行同 order_ref、不同 (front_id, session_id)、不同 order_id —— 正是
    // #803 item26 的落库形状（会话 {1,1234} 与重连后的 {1,5678} 各自复用 order_ref 3）。
    // 单键实现下第二次 insert 覆盖第一次：`size()` 变 1，且会话 A 只能查到会话 B 的 order_id。
    OrderRecord session_a{};
    std::strcpy(session_a.base.account_id, "acc1");
    std::strcpy(session_a.base.strategy_id, "strat1");
    std::strcpy(session_a.base.instrument_id, "IF2506");
    std::strcpy(session_a.base.exchange_id, "CFFEX");
    session_a.base.order_id = 1;
    session_a.base.direction = dztrader::Direction::Long;
    session_a.base.status = dztrader::OrderStatus::NotTraded;
    session_a.base.volume = 1;
    session_a.base.date = dztrader::Date{20260901};
    session_a.base.seq = 10;
    std::strcpy(session_a.trading_day, "20260901");
    std::strcpy(session_a.order_ref, "000000000003");
    std::strcpy(session_a.external_order_id, "    004114");
    session_a.front_id = 1;
    session_a.session_id = 1234;

    OrderRecord session_b = session_a;
    session_b.base.order_id = 4;
    session_b.base.seq = 11;
    std::strcpy(session_b.external_order_id, "    004121");
    session_b.front_id = 1;
    session_b.session_id = 5678;  // 同一 FrontID、新 SessionID：重连的典型形状

    std::vector<OrderRecord> rows{session_a, session_b};
    OrderRefMap map;
    rebuild_order_mappings(map, rows);

    const dztrader::OrderId* from_a = map.find_by_order_ref(
        OrderRefMap::SessionKey{.front_id = 1, .session_id = 1234}, "000000000003");
    ASSERT_NE(from_a, nullptr) << "session A's row must be rebuilt under its own session key";
    EXPECT_EQ(*from_a, 1) << "a single-key map returns 4 here (last write wins)";
    const dztrader::OrderId* from_b = map.find_by_order_ref(
        OrderRefMap::SessionKey{.front_id = 1, .session_id = 5678}, "000000000003");
    ASSERT_NE(from_b, nullptr) << "session B's row must be reachable on its own";
    EXPECT_EQ(*from_b, 4);
    EXPECT_EQ(map.size(), 2u) << "two (session, OrderRef) pairs collapse into 1 without the key";

    // 会话两维都报 0 的早期回报（柜台未填）：精确档未命中 → 回落到会话未知档。
    // 上面两行都带了会话坐标，因此这里必须查不到 —— 判据是「这条 ref 在未知档登记过没有」，
    // 不是「这条 ref 认不认识」（旧的单键实现下这里会命中，等于会话维度没起作用）。
    EXPECT_EQ(map.find_by_order_ref("000000000003"), nullptr)
        << "rows with a real session must not leak into the session-unknown bucket";
}

TEST_F(TdDayLoadTest, LegacyRowsRebuildIntoUnknownSessionAndStayReachableByFallback) {
    // 第三段：#553 非回归。历史行没有 front_id / session_id → 两维为 0 = 会话未知档，
    // 而「会话未知档」在查询里是**精确档之后的回退**，所以带真实会话坐标的回报仍能命中它。
    // 这条能力是 #810 必须在收口后保住的：集群重启后 CTP 重放的是上一会话的委托，回放的
    // `FrontID`/`SessionID` 未必等于装载出来的行（装载行本就无会话坐标可用）。
    OrderRecord legacy{};
    std::strcpy(legacy.base.account_id, "acc1");
    std::strcpy(legacy.base.strategy_id, "strat1");
    std::strcpy(legacy.base.instrument_id, "IF2506");
    std::strcpy(legacy.base.exchange_id, "CFFEX");
    legacy.base.order_id = 601;
    legacy.base.direction = dztrader::Direction::Long;
    legacy.base.status = dztrader::OrderStatus::NotTraded;
    legacy.base.volume = 1;
    legacy.base.date = dztrader::Date{20260901};
    legacy.base.seq = 10;
    std::strcpy(legacy.trading_day, "20260901");
    std::strcpy(legacy.order_ref, "000000000601");
    std::strcpy(legacy.external_order_id, "    900601");
    // front_id / session_id 保持零初始化（= 历史行的落库形状）。

    std::vector<OrderRecord> rows{legacy};
    OrderRefMap map;
    rebuild_order_mappings(map, rows);

    const dztrader::OrderId* unknown = map.find_by_order_ref("000000000601");
    ASSERT_NE(unknown, nullptr) << "a legacy row still enters the session-unknown bucket";
    EXPECT_EQ(*unknown, 601);
    // 带**真实会话坐标**的回报（7/42 与历史行毫无关系）经回退仍命中 —— 单键实现也命中，
    // 因此这条断言的作用是「改带会话维度后没有把 #553 的兜底断掉」，是回归保护不是新能力。
    const dztrader::OrderId* by_fallback = map.find_by_order_ref(
        OrderRefMap::SessionKey{.front_id = 7, .session_id = 42}, "000000000601");
    ASSERT_NE(by_fallback, nullptr)
        << "the unknown-session bucket must remain a fallback for real-session reports (#553)";
    EXPECT_EQ(*by_fallback, 601);
    EXPECT_EQ(map.size(), 1u) << "one legacy row = one entry in the unknown-session bucket";
}

// ============================================================================
// #580: 父单开平语义在重启后仍成立 (AC：策略侧只看一条父单，position_effect 保留 AUTO)
//
// 落库的 `position_effect` 列就是**父单语义**（AUTO 委托写 AUTO，leg 的真实开平不在这一列）。
// 重启后若不重建这张表，重放回报会把父单开平写成 leg 的开平（例如 CloseYesterday），
// 策略据此以为「我下的显式平仓」——ADR 0067 决策 2 规定 payload 语义不能这样漂。
// ============================================================================

TEST_F(TdDayLoadTest, RebuildRestoresParentAutoEffectForRestartReplay) {
    {
        auto db = open_rw();
        // 一笔 AUTO 父单（策略当初传的就是 AUTO），柜台 leg 实际是平昨。
        insert_order(db, "acc1", "20260901", 51, "000000000051", 20,
                     dztrader::OrderStatus::NotTraded, 0, 0, 1000, dztrader::Direction::Short,
                     nlohmann::json::object(), /*avg_price=*/0.0, dztrader::PositionEffect::Auto);
        // 一笔显式平昨父单：不登记（两者本来相同）。
        insert_order(db, "acc1", "20260901", 52, "000000000052", 21,
                     dztrader::OrderStatus::NotTraded, 0, 0, 1000, dztrader::Direction::Short,
                     nlohmann::json::object(), /*avg_price=*/0.0,
                     dztrader::PositionEffect::CloseYesterday);
    }
    auto ro = open_ro();
    auto day = load_trading_day(ro, "acc1", "20260901");
    ASSERT_EQ(day.orders.size(), 2u);

    OrderRefMap map;
    rebuild_order_mappings(map, day.orders);

    const dztrader::PositionEffect* auto_effect = map.find_parent_effect(51);
    ASSERT_NE(auto_effect, nullptr)
        << "an AUTO parent must keep its effect across a restart, else replay rewrites it";
    EXPECT_EQ(*auto_effect, dztrader::PositionEffect::Auto);
    EXPECT_EQ(map.find_parent_effect(52), nullptr)
        << "explicit offsets must not gain a parent-effect entry (report value already correct)";
}

TEST_F(TdDayLoadTest, RebuildRestoresLegOffsetForFreezeReconstruction) {
    // **重启后的冻结重建**（review finding S-B1 的重连/重启面）：`apply_position_query` 重建
    // 冻结时读的记录里必须带**leg 的真实开平**，否则 `PositionHolding::apply_order` 对 AUTO
    // 父单直接 return，在飞平仓腿的冻结凭空消失（可用量虚高 → 超平）。
    //
    // 落库形态：`position_effect` 列 = 父单语义（AUTO，策略/前端看的就是它）；
    // `ext.leg_position_effect` = 该 leg 实际发的开平（仅在 AUTO 父单下写）。
    {
        auto db = open_rw();
        // AUTO 父单，leg 实际平昨。
        insert_order(db, "acc1", "20260901", 61, "000000000061", 30,
                     dztrader::OrderStatus::NotTraded, 0, 0, 1000, dztrader::Direction::Short,
                     {{"leg_position_effect", 4}},
                     /*avg_price=*/0.0, dztrader::PositionEffect::Auto);
        // 显式平昨父单：两者相同，不写 leg_position_effect。
        insert_order(db, "acc1", "20260901", 62, "000000000062", 31,
                     dztrader::OrderStatus::NotTraded, 0, 0, 1000, dztrader::Direction::Short,
                     nlohmann::json::object(), /*avg_price=*/0.0,
                     dztrader::PositionEffect::CloseYesterday);
    }
    auto ro = open_ro();
    auto day = load_trading_day(ro, "acc1", "20260901");
    ASSERT_EQ(day.orders.size(), 2u);

    // AUTO 父单：对外仍是 AUTO，内部 leg 开平是 CloseYesterday。
    const auto& auto_parent = day.orders[0];
    EXPECT_EQ(auto_parent.base.position_effect, dztrader::PositionEffect::Auto)
        << "the persisted column keeps the parent semantics";
    EXPECT_EQ(auto_parent.leg_effect(), dztrader::PositionEffect::CloseYesterday)
        << "the leg's real offset must survive the restart (freeze reconstruction reads it)";

    // 显式父单：未写 leg 开平 → `leg_effect()` 回落到列值，两者一致。
    const auto& explicit_parent = day.orders[1];
    EXPECT_EQ(explicit_parent.base.position_effect, dztrader::PositionEffect::CloseYesterday);
    EXPECT_EQ(explicit_parent.leg_effect(), dztrader::PositionEffect::CloseYesterday)
        << "an explicit parent's leg effect falls back to the column (same value)";
}

// ============================================================================
// 10. avg_price_unchanged: 均价「变化」判定的浮点容差 (契约 §3)
//    累计值每次全量重算, 同价多笔有 1 ULP 级漂移; 裸 == 会误判成变化 → 多推 ORDER_REPORT.
// ============================================================================

TEST(TdDayLoadAvgPriceUnchangedTest, DriftedSamePriceIsUnchanged) {
    // 3512.3 非二进制精确: 3 笔同价全量重算得 3512.3000000000006 (Δ=+4.5e-13),
    // 6/7/8 笔得 3512.2999999999997 (Δ=-4.5e-13). 都不能判成「变化」.
    constexpr double kPrice = 3512.3;
    for (int n : {1, 2, 3, 4, 5, 6, 7, 8}) {
        OrderTradeAvgTracker tracker;
        for (int i = 0; i < n; ++i) {
            tracker.add_trade(1, kPrice, 1);
        }
        ASSERT_TRUE(tracker.avg_price(1).has_value()) << "n=" << n;
        const double avg = *tracker.avg_price(1);
        EXPECT_TRUE(avg_price_unchanged(avg, kPrice)) << "n=" << n << " avg=" << avg;
        EXPECT_TRUE(avg_price_unchanged(kPrice, avg)) << "n=" << n;  // 对称
    }
}

TEST(TdDayLoadAvgPriceUnchangedTest, OtherDriftingPricesAreUnchanged) {
    // 审查复现的另外两组: 3900.1×7, 3512.35×7
    for (double price : {3900.1, 3512.35}) {
        OrderTradeAvgTracker tracker;
        for (int i = 0; i < 7; ++i) {
            tracker.add_trade(1, price, 1);
        }
        ASSERT_TRUE(tracker.avg_price(1).has_value());
        EXPECT_TRUE(avg_price_unchanged(*tracker.avg_price(1), price)) << "price=" << price;
    }
}

TEST(TdDayLoadAvgPriceUnchangedTest, RealPriceDifferenceIsChanged) {
    // 真实价差 (>= 一个 tick) 必须判成变化
    EXPECT_FALSE(avg_price_unchanged(3512.3, 3512.35));
    EXPECT_FALSE(avg_price_unchanged(3900.0, 3900.5));  // tick=0.5 的合约
    EXPECT_FALSE(avg_price_unchanged(3900.0, 3901.0));
    EXPECT_FALSE(avg_price_unchanged(3500.0, 3500.001));  // 1 分钱量级
}

TEST(TdDayLoadAvgPriceUnchangedTest, ZeroAndNegativeValues) {
    EXPECT_TRUE(avg_price_unchanged(0.0, 0.0));
    EXPECT_TRUE(avg_price_unchanged(-0.0, 0.0));  // 同号零语义上无变化
    // 近零但真实变化: 容差下界 1.0 保证不会因相对误差塌成 0
    EXPECT_FALSE(avg_price_unchanged(0.0, 1e-6));
    EXPECT_TRUE(avg_price_unchanged(-3512.3, -3512.3000000000006));  // 负价对称
}

TEST(TdDayLoadAvgPriceUnchangedTest, ToleranceScalesWithPriceMagnitude) {
    // 共享容差 (td_price_tolerance.h) 是相对量级: 大价格处仍能吸收 1 ULP 漂移 (#577)
    EXPECT_TRUE(avg_price_unchanged(1e6, std::nextafter(1e6, 1e7)));
    // 失效边界也随量级放大: P=1e6 时容差约 1e-6, 超过它仍是真实变化
    EXPECT_FALSE(avg_price_unchanged(1e6, 1e6 + 2e-6));
}

TEST(TdDayLoadAvgPriceUnchangedTest, NonFiniteValues) {
    // 非有限值只认同号无限的精确相等; NaN 与任何值都判不同. add_trade 已过滤非有限价,
    // 这里锁定共享实现的语义, 避免 inf vs 有限值因 scale=inf 被误判成「未变化」
    constexpr double kInf = std::numeric_limits<double>::infinity();
    EXPECT_TRUE(avg_price_unchanged(kInf, kInf));
    EXPECT_FALSE(avg_price_unchanged(kInf, 1e308));
    EXPECT_FALSE(avg_price_unchanged(std::numeric_limits<double>::quiet_NaN(), 0.0));
}

}  // namespace
}  // namespace dztrader::ctp
