#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <dztrader/types.h>           // dztrader::OptionType
#include <dztrader/date_time/date.h>  // Date (dztrader::Date 构造)
#include <dztrader/platform/strategy_identity.h>
#include <dztrader/marketstore/instruments.h>  // InstrumentRecord
#include <dztrader/marketstore/market_db.h>    // ensure_market_db (行情库夹具)
#include <dztrader/tdstore/schema_catalog.h>
#include <dztrader/tdstore/trade_db.h>

#include "td/td_persist_records.h"
#include "td/td_persist_rows.h"
#include "td/td_persist_writer.h"
#include "test_temp_dir.h"

namespace dztrader::ctp {
namespace {

// ============================================================================
// 外部观察 / 确定性故障注入 (独立 SQLiteCpp 连接, 不经过 PersistWriter)
//
// 测试只断言外部可观察行为: DB 已提交内容 (独立连接读) / 通知回调 / flush 返回值.
// 真 SQLite 临时库, 不 mock SQL.
// ============================================================================

/// 原生 SQL 写入 (测试播种/破坏用; 独立连接, 不经过 PersistWriter).
void raw_exec(const std::string& path, const std::string& sql) {
    SQLite::Database db(path, SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
    db.exec("PRAGMA busy_timeout=5000");
    db.exec(sql);
}

/// 只读查询连接 (WAL 库允许与 Writer 连接并发读; busy_timeout 防瞬时提交锁).
SQLite::Database open_readonly(const std::string& path) {
    SQLite::Database db(path, SQLite::OPEN_READONLY);
    db.exec("PRAGMA busy_timeout=5000");
    return db;
}

/// 原生 SQL 标量读取 (只读连接; 整数/文本列按列亲和性转换).
int64_t query_int(const std::string& path, const std::string& sql) {
    SQLite::Database db = open_readonly(path);
    SQLite::Statement query(db, sql);
    return query.executeStep() ? query.getColumn(0).getInt64() : 0;
}

double query_double(const std::string& path, const std::string& sql) {
    SQLite::Database db = open_readonly(path);
    SQLite::Statement query(db, sql);
    return query.executeStep() ? query.getColumn(0).getDouble() : 0.0;
}

std::string query_text(const std::string& path, const std::string& sql) {
    SQLite::Database db = open_readonly(path);
    SQLite::Statement query(db, sql);
    return query.executeStep() ? query.getColumn(0).getString() : "";
}

void write_file_bytes(const std::filesystem::path& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string read_file_bytes(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

/// 目录下文件名前缀匹配项 (坏库改名重建断言 `<db>.old-*` 用).
std::vector<std::filesystem::path> files_with_prefix(const std::filesystem::path& dir,
                                                     const std::string& prefix) {
    std::vector<std::filesystem::path> matched;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().filename().string().starts_with(prefix)) {
            matched.push_back(entry.path());
        }
    }
    return matched;
}

// ============================================================================
// 条件等待 (判据 §1.5: 同步用条件等待, 禁止把 sleep 当同步手段)
// ============================================================================

/// 轮询到谓词成立或超时 (超时返回 false). poll 间隔只控制观测粒度, 不承担同步语义 —
/// 判定边界是 deadline, 上层断言据此报红.
template <typename Predicate>
bool wait_until(Predicate predicate, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

/// 删除可能正被 Writer 短暂打开的库文件, 轮询到「OS 确认无其他句柄」即早退.
///
/// 为什么不能裸 `std::filesystem::remove`: 行情写入者在坏库窗口里按退避序列反复做建连
/// 探测, 每次探测都短暂打开文件; Windows 上撞上该探测窗口的删除会抛
/// `The process cannot access the file ...`, 而 POSIX 允许 unlink 打开中的文件, 所以
/// Linux 分片与本地复跑全绿 (#694)。复用上面的 `wait_until` 让 poll 节奏与 deadline
/// 口径保持单一: 谓词的副作用就是一次删除尝试, 判据是「删除成功」而不是固定等待时长
/// (flaky-tests.md 规则 4: poll 到判据成立即早退).
///
/// @return 删除成功 (或文件本就不存在) 时为空 error_code, 超时返回最后一次错误.
std::error_code remove_when_released(const std::filesystem::path& path,
                                     std::chrono::milliseconds timeout) {
    std::error_code last_error;
    (void)wait_until(
        [&path, &last_error] {
            last_error.clear();
            std::filesystem::remove(path, last_error);
            return !last_error;
        },
        timeout);
    return last_error;
}

// ============================================================================
// 通知记录器 (线程安全: 通知可能来自 Writer 线程或调用 enqueue 的线程)
// ============================================================================

struct PersistNotification {
    dztrader::NotifyLevel level = dztrader::NotifyLevel::Info;
    std::string message;
    bool popup = false;
};

class NotificationRecorder {
public:
    /// 注入 PersistWriter 的回调 (实现方须线程安全, 见 td_persist_writer.h).
    PersistNotifyFn callback() {
        return [this](dztrader::NotifyLevel level, const std::string& message, bool popup) {
            std::lock_guard<std::mutex> lk(mtx_);
            notifications_.push_back(PersistNotification{level, message, popup});
        };
    }

    std::size_t count(dztrader::NotifyLevel level) const {
        std::lock_guard<std::mutex> lk(mtx_);
        return static_cast<std::size_t>(
            std::count_if(notifications_.begin(), notifications_.end(),
                          [level](const PersistNotification& n) { return n.level == level; }));
    }

    std::vector<PersistNotification> notifications_at(dztrader::NotifyLevel level) const {
        std::lock_guard<std::mutex> lk(mtx_);
        std::vector<PersistNotification> matched;
        for (const PersistNotification& notification : notifications_) {
            if (notification.level == level) {
                matched.push_back(notification);
            }
        }
        return matched;
    }

    bool wait_for_count(dztrader::NotifyLevel level,
                        std::size_t expected,
                        std::chrono::milliseconds timeout) const {
        return wait_until([this, level, expected] { return count(level) >= expected; }, timeout);
    }

private:
    mutable std::mutex mtx_;
    std::vector<PersistNotification> notifications_;
};

// ============================================================================
// 测试策略 / 记录构造
// ============================================================================

/// 快速失败策略 (设计 §5): 短退避 + 短持续告警间隔 + 低积压阈值, 保证确定性且快.
PersistPolicy fast_policy() {
    PersistPolicy policy;
    policy.retry_delays = {std::chrono::milliseconds(10), std::chrono::milliseconds(20),
                           std::chrono::milliseconds(50)};
    policy.sustained_notify_interval = std::chrono::milliseconds(50);
    policy.backlog_warn_threshold = 8;
    return policy;
}

/// 生产默认策略的跨模块不变量（#530 M1）：持续通知间隔 5 分钟（ADR 0042 决策 4 /
/// 契约 td-data-sync §4）必须小于 dzweb 的去重冷却默认值（`apps/webui/config.h`
/// 的 notify_dedup_cooldown_sec = 600s）。跨模块关系的另一半由 webui 侧
/// `config_test.cpp` 的默认值断言锁定（两模块测试不能互相 include）。
TEST(TdPersistPolicyDefaults, SustainedNotifyIntervalIsFiveMinutes) {
    const PersistPolicy policy{};
    EXPECT_EQ(policy.sustained_notify_interval, std::chrono::minutes(5))
        << "ADR 0042 决策 4: sustained failure notification at most once per 5 minutes";
}

/// dztrader::Date (距纪元天数) -> 日期文本的测试常量: 20696 = 20260831, 20697 = 20260901.
constexpr int64_t kPrevTradingDay = 20696;
constexpr int64_t kTradingDay = 20697;

OrderRecord make_order(int64_t order_id, uint64_t seq, const char* day = "20260901") {
    OrderRecord record{};
    record.base.order_id = order_id;
    record.base.seq = seq;
    std::strcpy(record.base.account_id, "acc1");
    std::strcpy(record.trading_day, day);
    std::strcpy(record.order_ref, "000001");
    std::strcpy(record.base.instrument_id, "IF2506");
    std::strcpy(record.base.exchange_id, "CFFEX");
    record.base.direction = dztrader::Direction::Long;
    record.base.position_effect = dztrader::PositionEffect::Open;
    record.base.price_type = dztrader::PriceType::Limit;
    record.base.status = dztrader::OrderStatus::NotTraded;
    record.base.price = 3900.0;
    record.base.volume = 1;
    record.base.volume_traded = 0;
    record.base.time = dztrader::Time{34200};
    return record;
}

TradeRecord make_trade(const char* trade_id, uint64_t seq, const char* day = "20260901") {
    TradeRecord record{};
    record.base.seq = seq;
    std::strcpy(record.base.account_id, "acc1");
    std::strcpy(record.trading_day, day);
    std::strcpy(record.base.trade_id, trade_id);
    record.base.order_id = 1;
    std::strcpy(record.base.instrument_id, "IF2506");
    std::strcpy(record.base.exchange_id, "CFFEX");
    record.base.direction = dztrader::Direction::Long;
    record.base.position_effect = dztrader::PositionEffect::Open;
    record.base.price = 3900.0;
    record.base.volume = 1;
    record.base.time = dztrader::Time{34201};
    return record;
}

/// 构造持仓记录 (dztrader::PositionInfo). direction: dztrader::Direction::Long=1 / SHORT=-1.
dztrader::PositionInfo make_position(std::int64_t volume,
                                     std::int64_t seq,
                                     dztrader::Direction direction) {
    dztrader::PositionInfo position{};
    std::strcpy(position.instrument_id, "IF2506");
    std::strcpy(position.exchange_id, "CFFEX");
    std::strcpy(position.account_id, "acc1");
    position.volume = volume;
    position.frozen_volume = 0;
    position.price = 3900.0;
    position.open_price = 3890.0;
    position.yd_volume = 0;
    position.today_volume = volume;
    position.direction = direction;
    position.seq = static_cast<uint64_t>(seq);
    return position;
}

dztrader::TradingAccount make_trading_account(std::int64_t seq) {
    dztrader::TradingAccount account{};
    std::strcpy(account.account_id, "acc1");
    account.balance = 1000000.0;
    account.available = 900000.0;
    account.frozen = 0.0;
    account.commission = 0.0;
    account.margin = 0.0;
    account.withdraw_quota = 800000.0;
    account.deposit = 0.0;
    account.withdraw = 0.0;
    account.seq = static_cast<uint64_t>(seq);
    return account;
}

/// 入队 flush 哨兵并等待提交完成 (FIFO: 此前任务必已提交).
bool flush_writer(PersistWriter& writer, std::chrono::milliseconds timeout) {
    const uint64_t token = writer.enqueue_flush_signal();
    return writer.wait_flush(token, timeout);
}

// ============================================================================
// fixture: 每个用例独立临时目录 (判据 §1.5 / §3.5)
// ============================================================================

class TdPersistWriterTest : public ::testing::Test {
protected:
    void SetUp() override {
        tmp_dir_ = dztrader::test::unique_temp_dir("dz_td_persist_test");
        std::filesystem::create_directories(tmp_dir_);
        db_path_ = (tmp_dir_ / "trade.db").string();
        // 行情库由 master 建库门面造出（#643 起行情写入者只打开既有 market.db、不建库）。
        // #646 起 `ensure_market_db` 连合约表与 4 个索引一起建出，写入者不再自愈建表。
        market_db_path_ = (tmp_dir_ / "market.db").string();
        (void)dztrader::marketstore::ensure_market_db(market_db_path_);
    }

    // 删除失败只降噪、不改变红绿: 断言提前中止时 Writer 可能未 stop, Windows 上 throw
    // 的 remove_all 会叠一条同型 sharing violation 噪音.
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir_, ec);
    }

    int64_t scalar_int(const std::string& sql) { return query_int(db_path_, sql); }

    double scalar_double(const std::string& sql) { return query_double(db_path_, sql); }

    std::string scalar_text(const std::string& sql) { return query_text(db_path_, sql); }

    /// 行情库标量查询（#643：合约字典落在 market.db，不再与交易表共用连接/文件）。
    int64_t scalar_market_int(const std::string& sql) { return query_int(market_db_path_, sql); }

    double scalar_market_double(const std::string& sql) {
        return query_double(market_db_path_, sql);
    }

    std::string scalar_market_text(const std::string& sql) {
        return query_text(market_db_path_, sql);
    }

    std::filesystem::path tmp_dir_;
    std::string db_path_;
    std::string market_db_path_;
    NotificationRecorder recorder_;
};

// ============================================================================
// open + 表结构 / WAL 收敛
// ============================================================================

TEST_F(TdPersistWriterTest, OpenCreatesAllTables) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();
    // #645：trade.db 降为四张交易表（`instruments` 迁 market.db）；#739 起加结算单归档表；
    // #933 起加转账流水表 transfer_serials（六表）。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                         "name IN ('orders','trades','positions','trading_accounts',"
                         "'settlement_statements','transfer_serials')"),
              6);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                         "name = 'instruments'"),
              0);
    EXPECT_EQ(scalar_int("PRAGMA user_version"), tdstore::kTdSchemaVersion);
    writer.stop();
}

// 无锁: WAL 转换成功, 最终 journal_mode = wal (多网关共写 + 多读者前提).
TEST_F(TdPersistWriterTest, OpenConvertsToWalWhenUnlocked) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();
    EXPECT_EQ(scalar_text("PRAGMA journal_mode"), "wal");
    writer.stop();
}

// WAL 收敛 + 健康库不被误改名 (§1.2 / §5.11):
// 另一连接持 SHARED 读锁时, open() 的 WAL 转换必然失败 (转换需 EXCLUSIVE) — 新契约是
// open() 不抛、记 ERROR, 由 Writer 线程退避重连; 锁释放后自动收敛到 wal, 且全程不得
// 把健康库改名重建 (标记行必须保留).
// 耗时说明 (§4.1 成本判据): 生产建库门面 ensure_trade_db 对 WAL 转换使用
// busy_timeout=5000, 故 open() 在锁竞争下最多等待一次 5s 超时 — 这是被测"真实锁竞争 +
// 建连失败降级"语义的固有成本 (真锁、真超时), 不是测试自造等待.
TEST_F(TdPersistWriterTest, OpenConvergesToWalAfterReadLockClears) {
    // 先建库并播一行标记 (证明后续收敛不是"改名重建后的新库").
    ASSERT_NO_THROW(tdstore::ensure_trade_db(db_path_));
    raw_exec(db_path_,
             "INSERT INTO orders (account_id, date, order_id, instrument_id, exchange_id,"
             " seq, gateway) VALUES ('acc1', '20260901', 7, 'IF2506', 'CFFEX', 1, 'seed')");
    // 回到 rollback journal: 制造"WAL 转换需独占锁"的前置 (已经是 wal 时转换是 no-op).
    raw_exec(db_path_, "PRAGMA journal_mode=DELETE");
    ASSERT_EQ(scalar_text("PRAGMA journal_mode"), "delete");

    // 持 SHARED 读锁 (显式读事务): 迁移连接的 wal 转换立即失败.
    SQLite::Database reader(db_path_, SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
    reader.exec("PRAGMA busy_timeout=5000");
    reader.exec("BEGIN");
    reader.exec("SELECT COUNT(*) FROM sqlite_master");

    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade, fast_policy(),
                         recorder_.callback());
    EXPECT_NO_THROW(writer.open());  // 冷启动不得因建连失败中止 (不抛)
    ASSERT_TRUE(recorder_.wait_for_count(dztrader::NotifyLevel::Error, 1, std::chrono::seconds(2)));

    // 锁释放 → Writer 线程下一轮建连成功 → WAL 收敛 (flush 哨兵只会在提交成功后返回).
    // 日志里的 `trade db schema ensure failed ... database is locked` 是本用例主动持
    // SHARED 读锁触发的既定前置（验证锁释放后的自动收敛），不是外部锁争用。
    // 60s 是防挂死的 liveness 上界（`wait_flush` 条件等待，提交完成即早退），不是性能
    // 判据：#998 取证里 Windows runner 瞬时磁盘 stall 让同片并发 SQLite writer 测试单例
    // 耗时 11–27s，原 10s 上界在健康机器上余量很大但会被该 stall 击穿；语义断言
    // （WAL / 标记行保留 / 无改名副本）一条不松。
    reader.exec("COMMIT");
    writer.start_writer();
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(60)));
    EXPECT_EQ(scalar_text("PRAGMA journal_mode"), "wal");
    // 标记行保留 + 无备份副本: 健康库即使暂时不可读也不得被改名重建.
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE order_id=7"), 1);
    EXPECT_TRUE(files_with_prefix(tmp_dir_, "trade.db.old-").empty())
        << "healthy db must not be quarantined under lock contention";
    writer.stop();
}

// ============================================================================
// 五类任务逐列写入正确
//
// 逐列断言: 列序错位/漏绑/枚举表示错误都必须变红; 只有 COUNT(*)==1 的旧断言不会红.
// ============================================================================

TEST_F(TdPersistWriterTest, OrderPersistedColumnsExact) {
    PersistWriter writer(db_path_, "gateway_a", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    OrderRecord record{};
    record.base.order_id = 7001;
    std::strcpy(record.base.account_id, "acc1");
    std::strcpy(record.trading_day, "20260901");
    std::strcpy(record.order_ref, "000123");
    std::strcpy(record.external_order_id, "SYS-42");
    std::strcpy(record.base.strategy_id, "stg7");
    std::strcpy(record.base.instrument_id, "IF2509");
    std::strcpy(record.base.exchange_id, "CFFEX");
    record.base.direction = dztrader::Direction::Short;             // -1
    record.base.position_effect = dztrader::PositionEffect::Close;  // 2
    record.base.price_type = dztrader::PriceType::Market;           // 1
    record.base.status = dztrader::OrderStatus::AllTraded;          // 4
    record.base.price = 3901.25;
    record.base.volume = 5;
    record.base.volume_traded = 3;
    std::strcpy(record.base.remark, "remark-x");
    record.base.time = dztrader::Time{64800};
    record.base.avg_price = 3900.75;
    record.base.seq = 42;
    record.volume_canceled = 2;
    record.update_time = 1700000000;
    record.error_id = 31;
    std::strcpy(record.error_msg, "ctp error");
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Order, .data = record});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_text("SELECT account_id FROM orders"), "acc1");
    EXPECT_EQ(scalar_text("SELECT date FROM orders"), "20260901");  // trading_day 文本列
    EXPECT_EQ(scalar_int("SELECT order_id FROM orders"), 7001);
    EXPECT_EQ(scalar_text("SELECT strategy_id FROM orders"), "stg7");
    EXPECT_EQ(scalar_text("SELECT instrument_id FROM orders"), "IF2509");
    EXPECT_EQ(scalar_text("SELECT exchange_id FROM orders"), "CFFEX");
    EXPECT_EQ(scalar_int("SELECT CAST(direction AS INTEGER) FROM orders"),
              static_cast<int>(dztrader::Direction::Short));
    EXPECT_EQ(scalar_int("SELECT CAST(position_effect AS INTEGER) FROM orders"),
              static_cast<int>(dztrader::PositionEffect::Close));
    EXPECT_EQ(scalar_int("SELECT CAST(price_type AS INTEGER) FROM orders"),
              static_cast<int>(dztrader::PriceType::Market));
    EXPECT_EQ(scalar_int("SELECT CAST(status AS INTEGER) FROM orders"),
              static_cast<int>(dztrader::OrderStatus::AllTraded));
    EXPECT_DOUBLE_EQ(scalar_double("SELECT price FROM orders"), 3901.25);
    EXPECT_EQ(scalar_int("SELECT volume FROM orders"), 5);
    EXPECT_EQ(scalar_int("SELECT volume_traded FROM orders"), 3);
    EXPECT_EQ(scalar_text("SELECT remark FROM orders"), "remark-x");
    EXPECT_EQ(scalar_int("SELECT time FROM orders"), 64800);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT avg_price FROM orders"), 3900.75);
    EXPECT_EQ(scalar_int("SELECT seq FROM orders"), 42);
    EXPECT_EQ(scalar_text("SELECT gateway FROM orders"), "gateway_a");

    // CTP 柜台扩展字段走 ext JSON (schema v1 不进列); 按键取值断言, 不绑定 JSON 键序.
    nlohmann::json ext;
    ASSERT_NO_THROW(ext = nlohmann::json::parse(scalar_text("SELECT ext FROM orders")));
    ASSERT_TRUE(ext.is_object());
    EXPECT_EQ(ext.at(kOrderExtOrderRef).get<std::string>(), "000123");
    EXPECT_EQ(ext.at(kOrderExtOrderSysId).get<std::string>(), "SYS-42");
    EXPECT_EQ(ext.at(kOrderExtVolumeCanceled).get<int64_t>(), 2);
    EXPECT_EQ(ext.at(kOrderExtUpdateTime).get<int64_t>(), 1700000000);
    EXPECT_EQ(ext.at(kOrderExtErrorId).get<int64_t>(), 31);
    EXPECT_EQ(ext.at(kOrderExtErrorMessage).get<std::string>(), "ctp error");
}

// 归属由帧构造归一（#789 起落库侧不再做任何归属改写）：绑定原样写 `strategy_id` 列，因此
// 外部单的保留值 `/external` 在库里与帧里逐字相同。帧侧归一与「帧 + 库同值」的双断言在
// session 级用例（`ExternalOrderReportNormalizesStrategyIdAtFrameConstruction`）里；本用例
// 只钉「落库层不做二次改写」这一结构约束。
TEST_F(TdPersistWriterTest, OrderStrategyIdPersistedVerbatim) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    OrderRecord record = make_order(8001, 1);
    std::strcpy(record.base.strategy_id, dztrader::platform::STRATEGY_ID_EXTERNAL);
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Order, .data = record});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    EXPECT_EQ(scalar_text("SELECT strategy_id FROM orders WHERE order_id=8001"),
              dztrader::platform::STRATEGY_ID_EXTERNAL);
}

TEST_F(TdPersistWriterTest, TradeStrategyIdPersistedVerbatim) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    TradeRecord record = make_trade("T901", 44);
    std::strcpy(record.base.strategy_id, dztrader::platform::STRATEGY_ID_EXTERNAL);
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Trade, .data = record});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    EXPECT_EQ(scalar_text("SELECT strategy_id FROM trades WHERE trade_id='T901'"),
              dztrader::platform::STRATEGY_ID_EXTERNAL);
}

TEST_F(TdPersistWriterTest, TradePersistedColumnsExact) {
    PersistWriter writer(db_path_, "gateway_b", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    TradeRecord record{};
    std::strcpy(record.base.account_id, "acc1");
    std::strcpy(record.trading_day, "20260901");
    std::strcpy(record.base.trade_id, "T900");
    record.base.order_id = 7001;
    std::strcpy(record.base.strategy_id, "stg7");
    std::strcpy(record.base.instrument_id, "IF2509");
    std::strcpy(record.base.exchange_id, "CFFEX");
    record.base.direction = dztrader::Direction::Long;
    record.base.position_effect = dztrader::PositionEffect::Open;
    record.base.price = 3902.5;
    record.base.volume = 2;
    record.base.time = dztrader::Time{7200};
    record.base.seq = 43;
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Trade, .data = record});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM trades"), 1);
    EXPECT_EQ(scalar_text("SELECT account_id FROM trades"), "acc1");
    EXPECT_EQ(scalar_text("SELECT date FROM trades"), "20260901");
    EXPECT_EQ(scalar_text("SELECT trade_id FROM trades"), "T900");
    EXPECT_EQ(scalar_int("SELECT order_id FROM trades"), 7001);
    EXPECT_EQ(scalar_text("SELECT strategy_id FROM trades"), "stg7");
    EXPECT_EQ(scalar_text("SELECT instrument_id FROM trades"), "IF2509");
    EXPECT_EQ(scalar_text("SELECT exchange_id FROM trades"), "CFFEX");
    EXPECT_EQ(scalar_int("SELECT CAST(direction AS INTEGER) FROM trades"),
              static_cast<int>(dztrader::Direction::Long));
    EXPECT_EQ(scalar_int("SELECT CAST(position_effect AS INTEGER) FROM trades"),
              static_cast<int>(dztrader::PositionEffect::Open));
    EXPECT_DOUBLE_EQ(scalar_double("SELECT price FROM trades"), 3902.5);
    EXPECT_EQ(scalar_int("SELECT volume FROM trades"), 2);
    EXPECT_EQ(scalar_int("SELECT time FROM trades"), 7200);
    EXPECT_EQ(scalar_int("SELECT seq FROM trades"), 43);
    EXPECT_EQ(scalar_text("SELECT gateway FROM trades"), "gateway_b");
    // ext: 三结算字段都为 0（柜台未给）→ 空对象（契约默认值, 不是 NULL）.
    nlohmann::json ext;
    ASSERT_NO_THROW(ext = nlohmann::json::parse(scalar_text("SELECT ext FROM trades")));
    EXPECT_TRUE(ext.is_object());
    EXPECT_TRUE(ext.empty());
}

// #802: 成交结算三字段走 trades.ext（不新增列、不升 schema 版本）。JSON 键名在用例里
// **按字面量断言**（不拿生产常量当 oracle：常量写错时共享常量的断言会一起变绿）；CTP
// 字段名与类型见 third_party/ctp 的 ThostFtdcUserApiStruct.h `CThostFtdcTradeField`。
TEST_F(TdPersistWriterTest, TradeSettlementFieldsPersistedToExt) {
    PersistWriter writer(db_path_, "gateway_settle_trade", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    TradeRecord record = make_trade("T902", 45);
    record.settlement_id = 9021;   // CTP SettlementID（结算编号）
    record.broker_order_seq = 77;  // CTP BrokerOrderSeq（经纪公司报单编号）
    record.sequence_no = 123456;   // CTP SequenceNo（序号）
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Trade, .data = record});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    nlohmann::json ext;
    ASSERT_NO_THROW(
        ext = nlohmann::json::parse(scalar_text("SELECT ext FROM trades WHERE trade_id='T902'")));
    ASSERT_TRUE(ext.is_object());
    EXPECT_EQ(ext.at("settlement_id").get<int>(), 9021);
    EXPECT_EQ(ext.at("broker_order_seq").get<int>(), 77);
    EXPECT_EQ(ext.at("sequence_no").get<int>(), 123456);
}

TEST_F(TdPersistWriterTest, TradeExtOmitsZeroSettlementFields) {
    // 空值口径：CTP 三个结算字段都是 int，0 = 柜台未给 → **不写键**（与 orders.ext
    // 「缺省值不写键」同一惯例；读端缺键按 0 处理）。只有非 0 的字段出现在 ext 里。
    PersistWriter writer(db_path_, "gateway_settle_partial", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    TradeRecord record = make_trade("T903", 46);
    record.settlement_id = 9021;  // 只有结算编号有值
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Trade, .data = record});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    nlohmann::json ext;
    ASSERT_NO_THROW(
        ext = nlohmann::json::parse(scalar_text("SELECT ext FROM trades WHERE trade_id='T903'")));
    ASSERT_TRUE(ext.is_object());
    ASSERT_EQ(ext.size(), 1u);
    EXPECT_EQ(ext.at("settlement_id").get<int>(), 9021);
    EXPECT_FALSE(ext.contains("broker_order_seq"));
    EXPECT_FALSE(ext.contains("sequence_no"));
}

TEST_F(TdPersistWriterTest, PositionPersistedColumnsExact) {
    PersistWriter writer(db_path_, "gateway_c", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    dztrader::PositionInfo record{};
    std::strcpy(record.account_id, "acc1");
    std::strcpy(record.instrument_id, "IF2509");
    std::strcpy(record.exchange_id, "CFFEX");
    record.direction = dztrader::Direction::Short;  // -1
    record.volume = 9;
    record.frozen_volume = 2;
    record.today_volume = 4;
    record.yd_volume = 5;
    record.price = 3901.5;
    record.open_price = 3898.25;
    record.seq = 44;
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Position,
                               .data = std::vector<dztrader::PositionInfo>{record},
                               .account_id = "acc1",
                               .trading_day = kTradingDay});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM positions"), 1);
    EXPECT_EQ(scalar_text("SELECT account_id FROM positions"), "acc1");
    EXPECT_EQ(scalar_text("SELECT date FROM positions"), "20260901");  // dztrader::Date -> 文本列
    EXPECT_EQ(scalar_text("SELECT instrument_id FROM positions"), "IF2509");
    EXPECT_EQ(scalar_text("SELECT exchange_id FROM positions"), "CFFEX");
    EXPECT_EQ(scalar_int("SELECT CAST(direction AS INTEGER) FROM positions"),
              static_cast<int>(dztrader::Direction::Short));
    EXPECT_EQ(scalar_int("SELECT volume FROM positions"), 9);
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions"), 2);
    EXPECT_EQ(scalar_int("SELECT today_volume FROM positions"), 4);
    EXPECT_EQ(scalar_int("SELECT yd_volume FROM positions"), 5);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT price FROM positions"), 3901.5);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT open_price FROM positions"), 3898.25);
    EXPECT_EQ(scalar_int("SELECT seq FROM positions"), 44);
    EXPECT_EQ(scalar_text("SELECT gateway FROM positions"), "gateway_c");
    EXPECT_EQ(scalar_text("SELECT ext FROM positions"), "{}");
}

TEST_F(TdPersistWriterTest, TradingAccountPersistedColumnsExact) {
    PersistWriter writer(db_path_, "gateway_d", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    dztrader::TradingAccount record{};
    std::strcpy(record.account_id, "acc1");
    record.balance = 123456.5;
    record.available = 120000.25;
    record.frozen = 1000.5;
    record.commission = 12.25;
    record.margin = 4444.5;
    record.withdraw_quota = 100000.5;
    record.deposit = 5000.25;
    record.withdraw = 300.75;
    record.seq = 45;
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::TradingAccount,
                               .data = record,
                               .account_id = "acc1",
                               .trading_day = kTradingDay});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 1);
    EXPECT_EQ(scalar_text("SELECT account_id FROM trading_accounts"), "acc1");
    EXPECT_EQ(scalar_text("SELECT date FROM trading_accounts"), "20260901");
    EXPECT_DOUBLE_EQ(scalar_double("SELECT balance FROM trading_accounts"), 123456.5);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT available FROM trading_accounts"), 120000.25);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT frozen FROM trading_accounts"), 1000.5);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT commission FROM trading_accounts"), 12.25);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT margin FROM trading_accounts"), 4444.5);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT withdraw_quota FROM trading_accounts"), 100000.5);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT deposit FROM trading_accounts"), 5000.25);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT withdraw FROM trading_accounts"), 300.75);
    EXPECT_EQ(scalar_int("SELECT seq FROM trading_accounts"), 45);
    EXPECT_EQ(scalar_text("SELECT gateway FROM trading_accounts"), "gateway_d");
    EXPECT_EQ(scalar_text("SELECT ext FROM trading_accounts"), "{}");
}

// #739 结算单归档（schema v4）：逐列回读——content 原文逐字节保留（不 trim/不解析）、
// seq 是最后一片的柜台序号、gateway 是写入来源、ext 是会话侧组装的柜台扩展 JSON。
TEST_F(TdPersistWriterTest, SettlementStatementPersistedColumnsExact) {
    PersistWriter writer(db_path_, "gateway_settle", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    SettlementStatementRecord record{};
    std::strcpy(record.date, "20260901");
    record.content = "结算单\n交易日: 20260901\n客户号: 000001\n平仓盈亏: 123.45\n手续费: 6.78\n";
    record.seq = 7;
    record.ext = R"({"settlement_id":9007,"broker_id":"9999","currency_id":"CNY","fragments":3})";
    writer.enqueue(PersistTask{
        .kind = PersistTask::Kind::SettlementStatement, .data = record, .account_id = "acc1"});
    // 默认 ext（未组装柜台扩展）：落 schema 默认值 "{}"，不是 NULL。
    SettlementStatementRecord default_ext{};
    std::strcpy(default_ext.date, "20260902");
    default_ext.content = "second day statement";
    default_ext.seq = 8;
    writer.enqueue(PersistTask{
        .kind = PersistTask::Kind::SettlementStatement, .data = default_ext, .account_id = "acc1"});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements"), 2);
    EXPECT_EQ(scalar_text("SELECT account_id FROM settlement_statements WHERE date='20260901'"),
              "acc1");
    EXPECT_EQ(scalar_text("SELECT date FROM settlement_statements ORDER BY date LIMIT 1"),
              "20260901");
    // 原文是归档的唯一价值：换行/标点/空白都必须逐字节保留。
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE date='20260901'"),
              record.content);
    EXPECT_EQ(scalar_int("SELECT seq FROM settlement_statements WHERE date='20260901'"), 7);
    EXPECT_EQ(scalar_text("SELECT gateway FROM settlement_statements WHERE date='20260901'"),
              "gateway_settle");
    nlohmann::json ext;
    ASSERT_NO_THROW(ext = nlohmann::json::parse(scalar_text(
                        "SELECT ext FROM settlement_statements WHERE date='20260901'")));
    EXPECT_EQ(ext, nlohmann::json::parse(record.ext));
    EXPECT_EQ(scalar_text("SELECT ext FROM settlement_statements WHERE date='20260902'"), "{}");
}

// #933 转账流水（schema v5）：9 列逐列回读——serial_key/ext 为平台内部列，gateway 取写入者，
// time=-1 保留（缺失/非法哨兵），direction/status 为规范化枚举文本。
TEST_F(TdPersistWriterTest, TransferSerialPersistedColumnsExact) {
    PersistWriter writer(db_path_, "gateway_serial", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    TransferSerialRecord record{};
    std::strcpy(record.date, "20260901");
    record.time = -1;
    record.direction = "in";
    record.amount = 12345.67;
    record.status = "valid";
    record.serial_key = "202001|123|BS0001|456";
    record.ext =
        R"({"plate_serial":123,"trade_code":"202001","availability_flag":"1","bank_account":"6222000011112222"})";
    writer.enqueue(PersistTask{
        .kind = PersistTask::Kind::TransferSerial, .data = record, .account_id = "acc1"});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 1);
    EXPECT_EQ(scalar_text("SELECT account_id FROM transfer_serials"), "acc1");
    EXPECT_EQ(scalar_text("SELECT date FROM transfer_serials"), "20260901");
    EXPECT_EQ(scalar_int("SELECT time FROM transfer_serials"), -1);
    EXPECT_EQ(scalar_text("SELECT direction FROM transfer_serials"), "in");
    EXPECT_DOUBLE_EQ(scalar_double("SELECT amount FROM transfer_serials"), 12345.67);
    EXPECT_EQ(scalar_text("SELECT status FROM transfer_serials"), "valid");
    EXPECT_EQ(scalar_text("SELECT serial_key FROM transfer_serials"), "202001|123|BS0001|456");
    EXPECT_EQ(scalar_text("SELECT gateway FROM transfer_serials"), "gateway_serial");
    nlohmann::json ext;
    ASSERT_NO_THROW(ext = nlohmann::json::parse(scalar_text("SELECT ext FROM transfer_serials")));
    EXPECT_EQ(ext.at("plate_serial").get<int>(), 123);
    EXPECT_EQ(ext.at("trade_code").get<std::string>(), "202001");
    EXPECT_EQ(ext.at("availability_flag").get<std::string>(), "1");
    EXPECT_EQ(ext.at("bank_account").get<std::string>(), "6222000011112222");
}

// instruments（schema v2 / ADR 0071）：15 列、零 ext；逐列回读 A/B/C 三类表示层约定。
TEST_F(TdPersistWriterTest, InstrumentPersistedColumnsExact) {
    PersistWriter writer(market_db_path_, "dztd_test", PersistRole::Market);
    writer.open();
    writer.start_writer();

    marketstore::InstrumentRecord record{};
    record.instrument_id = "IF2509";
    record.exchange_id = "CFFEX";
    record.instrument_name = "hs300 index future";
    record.product_class = "futures";
    record.product_id = "IF";
    record.contract_size = 300;
    record.step_size = 1;
    record.price_tick = 0.2;
    record.list_date = dztrader::Date{2026, 1, 19}.days_since_epoch();
    record.last_trade_date = dztrader::Date{2026, 6, 19}.days_since_epoch();
    record.updated_at = 1700000000123;  // 2023-11-14T22:13:20Z
    // 合约字典只有整批入队一种形态（逐行 `Kind::Instrument` 已随 #624 删除）。
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::InstrumentBatch,
                               .data = std::vector<marketstore::InstrumentRecord>{record}});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    ASSERT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), 1);
    EXPECT_EQ(scalar_market_text("SELECT instrument_id FROM instruments"), "IF2509");
    EXPECT_EQ(scalar_market_text("SELECT exchange_id FROM instruments"), "CFFEX");
    EXPECT_EQ(scalar_market_text("SELECT instrument_name FROM instruments"), "hs300 index future");
    EXPECT_EQ(scalar_market_text("SELECT product_class FROM instruments"), "futures");
    EXPECT_EQ(scalar_market_text("SELECT product_id FROM instruments"), "IF");
    EXPECT_DOUBLE_EQ(scalar_market_double("SELECT contract_size FROM instruments"), 300.0);
    EXPECT_DOUBLE_EQ(scalar_market_double("SELECT step_size FROM instruments"), 1.0);
    EXPECT_DOUBLE_EQ(scalar_market_double("SELECT price_tick FROM instruments"), 0.2);
    // B 类：dztrader::Date -> `YYYY-MM-DD` 文本
    EXPECT_EQ(scalar_market_text("SELECT list_date FROM instruments"), "2026-01-19");
    EXPECT_EQ(scalar_market_text("SELECT last_trade_date FROM instruments"), "2026-06-19");
    // C 类：非期权行的三个期权列是 SQL NULL（不是空串/0）
    EXPECT_EQ(scalar_market_int("SELECT option_type IS NULL FROM instruments"), 1);
    EXPECT_EQ(scalar_market_int("SELECT option_strike IS NULL FROM instruments"), 1);
    EXPECT_EQ(scalar_market_int("SELECT underlying_id IS NULL FROM instruments"), 1);
    // updated_at：epoch ms -> UTC ISO8601 文本；gateway = 本 Writer 的 td 实例名
    EXPECT_EQ(scalar_market_text("SELECT updated_at FROM instruments"), "2023-11-14T22:13:20Z");
    EXPECT_EQ(scalar_market_text("SELECT gateway FROM instruments"), "dztd_test");
    // 已删除的 v1 列不存在（同上，这张表只有 15 列）
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM pragma_table_info('instruments')"), 15);
}

// 契约 instrument §4.1/§9：option_type 枚举 -> `call`/`put` 文本；非期权行恒 NULL。
TEST_F(TdPersistWriterTest, InstrumentOptionColumnsPersistedAsText) {
    PersistWriter writer(market_db_path_, "dztd_test", PersistRole::Market);
    writer.open();
    writer.start_writer();

    const auto make_option = [](std::string instrument_id, dztrader::OptionType option_type) {
        marketstore::InstrumentRecord record{};
        record.instrument_id = std::move(instrument_id);
        record.exchange_id = "CZCE";
        record.product_class = "option";
        record.product_id = "SR";
        record.contract_size = 10;
        record.step_size = 1;
        record.price_tick = 0.2;
        record.list_date = dztrader::Date{2026, 1, 19}.days_since_epoch();
        record.last_trade_date = dztrader::Date{2026, 6, 19}.days_since_epoch();
        record.option_type = static_cast<int32_t>(option_type);
        record.option_strike = 4800.0;
        record.underlying_id = "SR509";
        record.updated_at = 1700000000123;
        return record;
    };
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::InstrumentBatch,
                               .data = std::vector<marketstore::InstrumentRecord>{
                                   make_option("SR509C4800", dztrader::OptionType::Call),
                                   make_option("SR509P4800", dztrader::OptionType::Put)}});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    EXPECT_EQ(
        scalar_market_text("SELECT option_type FROM instruments WHERE instrument_id='SR509C4800'"),
        "call");
    EXPECT_EQ(
        scalar_market_text("SELECT option_type FROM instruments WHERE instrument_id='SR509P4800'"),
        "put");
    EXPECT_DOUBLE_EQ(scalar_market_double(
                         "SELECT option_strike FROM instruments WHERE instrument_id='SR509C4800'"),
                     4800.0);
    EXPECT_EQ(scalar_market_text(
                  "SELECT underlying_id FROM instruments WHERE instrument_id='SR509C4800'"),
              "SR509");
}

// 契约 instrument §4.1 B 类：`dztrader::Date` NA（0）落边界哨兵，绝不落 `1970-01-01`。
TEST_F(TdPersistWriterTest, InstrumentDateSentinelsNeverEpochDay) {
    PersistWriter writer(market_db_path_, "dztd_test", PersistRole::Market);
    writer.open();
    writer.start_writer();

    marketstore::InstrumentRecord record{};
    record.instrument_id = "SP  rb2601&rb2602";  // 套利合约：无挂牌日/最后交易日
    record.exchange_id = "SHFE";
    record.product_class = "spread";
    record.contract_size = 10;
    record.step_size = 1;
    record.price_tick = 1;
    record.list_date = 0;        // dztrader::Date::INVALID.days_since_epoch()
    record.last_trade_date = 0;  // dztrader::Date::INVALID.days_since_epoch()
    record.updated_at = 1700000000123;
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::InstrumentBatch,
                               .data = std::vector<marketstore::InstrumentRecord>{record}});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    EXPECT_EQ(scalar_market_text("SELECT list_date FROM instruments"), "1900-01-01");
    EXPECT_EQ(scalar_market_text("SELECT last_trade_date FROM instruments"), "9999-12-31");
    EXPECT_NE(scalar_market_text("SELECT list_date FROM instruments"), "1970-01-01");
    EXPECT_NE(scalar_market_text("SELECT last_trade_date FROM instruments"), "1970-01-01");
}

// 契约 instrument §4.1/§9：期货行的 underlying_id/option_strike 必须 NULL——即使柜台给了值。
TEST_F(TdPersistWriterTest, InstrumentNonOptionColumnsDroppedToNull) {
    PersistWriter writer(market_db_path_, "dztd_test", PersistRole::Market);
    writer.open();
    writer.start_writer();

    marketstore::InstrumentRecord record{};
    record.instrument_id = "rb2701";
    record.exchange_id = "SHFE";
    record.product_class = "futures";
    record.product_id = "rb";
    record.contract_size = 10;
    record.step_size = 1;
    record.price_tick = 1;
    record.list_date = dztrader::Date{2026, 1, 19}.days_since_epoch();
    record.last_trade_date = dztrader::Date{2026, 6, 19}.days_since_epoch();
    // 非期权行，但 record 里带上了柜台给的品种代码与行权价：写端必须丢弃。
    record.option_type = 0;
    record.option_strike = 123.0;
    record.underlying_id = "rb";
    record.updated_at = 1700000000123;
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::InstrumentBatch,
                               .data = std::vector<marketstore::InstrumentRecord>{record}});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    EXPECT_EQ(scalar_market_int("SELECT option_type IS NULL FROM instruments"), 1);
    EXPECT_EQ(scalar_market_int("SELECT option_strike IS NULL FROM instruments"), 1);
    EXPECT_EQ(scalar_market_int("SELECT underlying_id IS NULL FROM instruments"), 1);
}

// 契约 instrument §4.1 的 A 类拒绝 + §9 的身份守卫：非法行必须被拒，同批合法行照常落库。
// ERROR 日志本身在 apps/ctp 没有断言设施；拒行的**可观察面** = 该 instrument_id 不在库里。
TEST_F(TdPersistWriterTest, InstrumentRejectedRowsAreNotPersisted) {
    PersistWriter writer(market_db_path_, "dztd_test", PersistRole::Market);
    writer.open();
    writer.start_writer();

    const auto make_row = [](std::string instrument_id, std::string exchange_id,
                             std::string product_class, double contract_size, double step_size,
                             double price_tick, int32_t option_type = 0) {
        marketstore::InstrumentRecord record{};
        record.instrument_id = std::move(instrument_id);
        record.exchange_id = std::move(exchange_id);
        record.product_class = std::move(product_class);
        record.contract_size = contract_size;
        record.step_size = step_size;
        record.price_tick = price_tick;
        record.list_date = dztrader::Date{2026, 1, 19}.days_since_epoch();
        record.last_trade_date = dztrader::Date{2026, 6, 19}.days_since_epoch();
        record.option_type = option_type;
        record.updated_at = 1700000000123;
        return record;
    };
    std::vector<marketstore::InstrumentRecord> batch{
        make_row("rb2701", "SHFE", "futures", 10, 1, 1),              // 合法
        make_row("bad_price_tick", "SHFE", "futures", 10, 1, 0),      // A 类：price_tick <= 0
        make_row("bad_contract_size", "SHFE", "futures", 0, 1, 1),    // A 类：contract_size <= 0
        make_row("bad_step_size", "SHFE", "futures", 10, 0, 1),       // A 类：step_size <= 0
        make_row("", "SHFE", "futures", 10, 1, 1),                    // A 类：instrument_id 空
        make_row("bad_exchange", "", "futures", 10, 1, 1),            // A 类：exchange_id 空
        make_row("bad_class", "SHFE", "", 10, 1, 1),                  // A 类：product_class 空
        make_row("bad_product_class", "SHFE", "futuresx", 10, 1, 1),  // 字典外取值
        make_row("rb2701.extra", "SHFE", "futures", 10, 1, 1),  // 国内期货所带后缀 -> 身份守卫
        make_row("600547", "SSE", "equity", 1, 1, 0.01),        // 非国内期货所无后缀 -> 身份守卫
        make_row(std::string(88, 'A'), "SHFE", "futures", 10, 1, 1),   // 超 87 字节
        make_row("bad_option_type", "CZCE", "option", 10, 1, 0.2, 5),  // dztrader::OptionType 之外
    };
    // `updated_at` 缺失（A 类无哨兵）同样拒行
    marketstore::InstrumentRecord no_updated_at =
        make_row("no_updated_at", "SHFE", "futures", 10, 1, 1);
    no_updated_at.updated_at = 0;
    batch.push_back(std::move(no_updated_at));
    // 非期权行给上的期权值也走同一批（应被丢弃而非拒行）
    batch[0].underlying_id = "rb";
    batch[0].option_strike = 42.0;
    writer.enqueue(
        PersistTask{.kind = PersistTask::Kind::InstrumentBatch, .data = std::move(batch)});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), 1)
        << "only the single valid row may be persisted";
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments WHERE instrument_id='rb2701'"),
              1);
    for (const char* rejected :
         {"bad_price_tick", "bad_contract_size", "bad_step_size", "bad_exchange", "bad_class",
          "bad_product_class", "rb2701.extra", "600547", "bad_option_type", "no_updated_at"}) {
        EXPECT_EQ(scalar_market_int(std::format("SELECT COUNT(*) FROM instruments WHERE "
                                                "instrument_id='{}'",
                                                rejected)),
                  0)
            << rejected;
    }
    EXPECT_EQ(scalar_market_int("SELECT option_strike IS NULL FROM instruments"), 1)
        << "non-option extra values must be dropped to NULL, not reject the row";
}

// `gateway` 是 A 类列，但 Writer 的实例名恒非空——空 gateway 只能从 bind 接缝构造，
// 因此单独在 bind 层断言「缺失即拒行」；成功分支用同一语句做正向对照。
// 未登记交易所（`is_cn_futures` fail-closed 为 false）走「非国内期货所」分支：映射层已给
// `instrument_id` 加 `.交易所id`，bind 的身份守卫必须放行并落库（拒绝形态见上一条用例）。
TEST_F(TdPersistWriterTest, InstrumentUnregisteredExchangeNamespacedRowPersists) {
    PersistWriter writer(market_db_path_, "dztd_test", PersistRole::Market);
    writer.open();
    writer.start_writer();

    marketstore::InstrumentRecord record{};
    record.instrument_id = "xx2701.NEWEX";
    record.exchange_id = "NEWEX";
    record.product_class = "futures";
    record.contract_size = 10;
    record.step_size = 1;
    record.price_tick = 1;
    record.list_date = dztrader::Date{2026, 1, 19}.days_since_epoch();
    record.last_trade_date = dztrader::Date{2026, 6, 19}.days_since_epoch();
    record.updated_at = 1700000000123;
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::InstrumentBatch,
                               .data = std::vector<marketstore::InstrumentRecord>{record}});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), 1)
        << "a namespaced row from an unregistered exchange must pass the identity guard";
    EXPECT_EQ(scalar_market_text("SELECT instrument_id FROM instruments"), "xx2701.NEWEX");
}

// 整批合约入队（#624 / ADR 0071 决策 5）：一个 `Kind::InstrumentBatch` 里 N 行必须在
// **同一个事务**里全部落库。这条用例是整个「107s → 0.4s」结论的可观察出口——
// 逐行 enqueue 的旧实现下，`synchronous=FULL` 每条一次 fsync；攒批后一次提交。
//
// 判据（#998）：**语义判据** = 一个 30k 行批次恰好 1 次写事务提交 + 结果断言（N 行都在、
// 首行/末行列值正确）。原墙钟判据 `EXPECT_LT(batch_elapsed, 3s)` 在 Windows ctp-master
// runner 的瞬时磁盘/fsync stall 下假红：run 50520479024 同一单事务提交实得 26.24s（同片
// 并发 SQLite writer 测试多例 11–27s），语义断言全过，代码仍是单事务。墙钟阈值赌的是
// 机器负载，不是语义（flaky-tests 规则 4）。提交次数经写连接的 SQLite commit hook 观测
// （`committed_transaction_count`）：逐行提交会变成 N 次提交 → 语义判据必红，与磁盘快慢
// 无关；该观测缝不改变生产写路径/提交语义。
// 批次与 flush 哨兵都在 `start_writer` 前入队 → 单个 drain 批次（同
// BatchTransactionAtomicOnFailure），排除「数据批与哨兵分两批」的调度竞态干扰事务计数。
TEST_F(TdPersistWriterTest, InstrumentBatchPersistsEveryRow) {
    PersistWriter writer(market_db_path_, "dztd_test", PersistRole::Market);
    writer.open();

    std::vector<marketstore::InstrumentRecord> batch;
    // 3 万行 = 实盘 29811 行的量级（ADR 0071 实测：华鑫期货账户 29816 行）。
    constexpr int kRows = 30000;
    batch.reserve(kRows);
    for (int i = 0; i < kRows; ++i) {
        marketstore::InstrumentRecord record{};
        record.instrument_id = std::format("IF{:05d}", i);
        record.exchange_id = "CFFEX";
        record.instrument_name = record.instrument_id;
        record.product_class = "futures";
        record.product_id = "IF";
        record.contract_size = 300;
        record.step_size = 1;
        record.price_tick = 0.2;
        record.list_date = dztrader::Date{2026, 1, 19}.days_since_epoch();
        record.last_trade_date = dztrader::Date{2026, 6, 19}.days_since_epoch();
        record.updated_at = 1700000000000LL + static_cast<int64_t>(i) * 1000;
        batch.push_back(std::move(record));
    }
    // 一批入队（等价于会话在 is_last 时的一次 flush）——不是 N 次 enqueue。
    writer.enqueue(
        PersistTask{.kind = PersistTask::Kind::InstrumentBatch, .data = std::move(batch)});
    const uint64_t flush_token = writer.enqueue_flush_signal();
    const uint64_t commits_before = writer.committed_transaction_count();
    writer.start_writer();
    // 60s 只是防挂死的 liveness 上界（条件等待，提交完成即早退），不是性能判据：
    // #998 取证里 Windows runner stall 下单批提交实得 26.24s。
    ASSERT_TRUE(writer.wait_flush(flush_token, std::chrono::seconds(60)));
    const uint64_t commits_after = writer.committed_transaction_count();
    writer.stop();

    // AC1 的规模/语义判据（#624 / #998）：3 万行一批落库必须恰好一次事务提交，不得退回
    // 逐行 fsync（旧实现同数据量 ≈147s；逐行提交会得到 N 次提交）。
    EXPECT_EQ(commits_after - commits_before, 1u)
        << "a 30k-row InstrumentBatch must commit in exactly one SQLite transaction "
           "(per-row fsync regression would commit once per row)";

    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), kRows)
        << "every row of one batch must be committed";
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments "
                                "WHERE updated_at = '2023-11-14T22:13:20Z'"),
              1)
        << "the first row must keep its own value (no cross-row binding drift)";
    EXPECT_EQ(
        scalar_market_text("SELECT product_id FROM instruments WHERE instrument_id='IF29999'"),
        "IF")
        << "the last row must be written too (loop must not stop early)";
}

// 同键重复 upsert 幂等覆盖 (RESTART 重传 / 盘中状态更新): 四表都只保留最新态, 不追加.
TEST_F(TdPersistWriterTest, UpsertOverwritesLatestStateForAllKinds) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    // ---- 第一版 ----
    {
        OrderRecord order = make_order(100, 1);
        order.base.status = dztrader::OrderStatus::PartTraded;
        order.base.volume_traded = 1;
        writer.enqueue(PersistTask{.kind = PersistTask::Kind::Order, .data = order});

        TradeRecord trade = make_trade("T001", 2);
        trade.base.price = 3900.0;
        writer.enqueue(PersistTask{.kind = PersistTask::Kind::Trade, .data = trade});

        writer.enqueue(PersistTask{.kind = PersistTask::Kind::Position,
                                   .data = std::vector<dztrader::PositionInfo>{make_position(
                                       5, 3, dztrader::Direction::Long)},
                                   .account_id = "acc1",
                                   .trading_day = kTradingDay});
        writer.enqueue(PersistTask{.kind = PersistTask::Kind::TradingAccount,
                                   .data = make_trading_account(4),
                                   .account_id = "acc1",
                                   .trading_day = kTradingDay});
    }
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));

    // ---- 第二版 (同键, 最新态) ----
    {
        OrderRecord order = make_order(100, 11);
        order.base.status = dztrader::OrderStatus::AllTraded;
        order.base.volume_traded = 2;
        writer.enqueue(PersistTask{.kind = PersistTask::Kind::Order, .data = order});

        TradeRecord trade = make_trade("T001", 12);
        trade.base.price = 3910.5;
        writer.enqueue(PersistTask{.kind = PersistTask::Kind::Trade, .data = trade});

        writer.enqueue(PersistTask{.kind = PersistTask::Kind::Position,
                                   .data = std::vector<dztrader::PositionInfo>{make_position(
                                       7, 13, dztrader::Direction::Long)},
                                   .account_id = "acc1",
                                   .trading_day = kTradingDay});
        writer.enqueue(PersistTask{.kind = PersistTask::Kind::TradingAccount,
                                   .data = make_trading_account(14),
                                   .account_id = "acc1",
                                   .trading_day = kTradingDay});
    }
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    // 每表仍 1 行 (幂等 upsert, 不是追加), 且各列是最新态.
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT CAST(status AS INTEGER) FROM orders"),
              static_cast<int>(dztrader::OrderStatus::AllTraded));
    EXPECT_EQ(scalar_int("SELECT volume_traded FROM orders"), 2);
    EXPECT_EQ(scalar_int("SELECT seq FROM orders"), 11);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades"), 1);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT price FROM trades"), 3910.5);
    EXPECT_EQ(scalar_int("SELECT seq FROM trades"), 12);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions"), 1);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions"), 7);
    EXPECT_EQ(scalar_int("SELECT seq FROM positions"), 13);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 1);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT balance FROM trading_accounts"), 1000000.0);
    EXPECT_EQ(scalar_int("SELECT seq FROM trading_accounts"), 14);
}

// ============================================================================
// 失败策略 (ADR 0042): 批事务原子 / 失败批保留 + 退避重试 + 恢复追平
// ============================================================================

// 批事务原子 (回滚): 删 trades 表注入失败 → 同批 Order 不落库; 外部只读连接只见提交后状态.
// 失败批保留重试 (不是丢弃), 故在失败批 pending 期间断言外部读不到半提交状态.
TEST_F(TdPersistWriterTest, BatchTransactionAtomicOnFailure) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade, fast_policy(),
                         recorder_.callback());
    writer.open();
    raw_exec(db_path_, "DROP TABLE trades");  // 失败注入: Trade upsert 必失败

    // start_writer() 前入队 → 单批 drain, 保证 Order/Trade 同批 (无批切分竞态).
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Order, .data = make_order(1, 1)});
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Trade, .data = make_trade("T001", 2)});
    writer.start_writer();

    // 首次失败: ERROR popup=true 仅一次 (ADR 0042 §4).
    ASSERT_TRUE(recorder_.wait_for_count(dztrader::NotifyLevel::Error, 1, std::chrono::seconds(5)));
    const std::vector<PersistNotification> errors =
        recorder_.notifications_at(dztrader::NotifyLevel::Error);
    ASSERT_EQ(errors.size(), 1u);
    EXPECT_TRUE(errors.front().popup);
    EXPECT_EQ(errors.front().message, "交易数据保存失败，数据暂未入库；正在自动重试");

    // 回滚: 同批 Order 不可见 (外部只读连接只见提交后状态).
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='trades'"),
              0);

    writer.stop();  // 失败批做过最后一次立即重试仍失败 → 丢弃并退出, 不挂死
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
}

// 失败批不丢、恢复后自动追平 (§5.3): 删表 → 首错 ERROR popup 一次 → ensure_trade_db
// 幂等自愈出缺失表 → 退避重试自动提交同一批; flush token 最终 true, 数据齐全,
// 恢复 INFO 一次; token 已 erase (不泄漏).
TEST_F(TdPersistWriterTest, FailedBatchRetriedUntilRecovery) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade, fast_policy(),
                         recorder_.callback());
    writer.open();
    raw_exec(db_path_, "DROP TABLE trades");

    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Order, .data = make_order(100, 1)});
    const uint64_t pending_token = writer.enqueue_flush_signal();
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Trade, .data = make_trade("T001", 2)});
    writer.start_writer();

    // 首错: ERROR popup=true 且仅一次 (持续失败不重复弹 ERROR).
    ASSERT_TRUE(recorder_.wait_for_count(dztrader::NotifyLevel::Error, 1, std::chrono::seconds(5)));
    EXPECT_TRUE(recorder_.notifications_at(dztrader::NotifyLevel::Error).front().popup);
    // 失败批的 token 在重试期间保持 pending: 不得超时误报成功 (wait 只等 100ms, 批必失败).
    EXPECT_FALSE(writer.wait_flush(pending_token, std::chrono::milliseconds(100)));
    // ADR 0060 决策 2/5: 持续失败**不降级成 WARN** —— 级别恒为 ERROR（同一事件一个级别），
    // 持续性由 dzweb 的 count 折叠表达。fast_policy interval=50ms，持续期会再发 ERROR。
    // 关键断言: 通知级别里**不出现 WARN**（旧行为是持续期发 WARN，那正是「同一事件两个级别」）。
    ASSERT_TRUE(recorder_.wait_for_count(dztrader::NotifyLevel::Error, 2, std::chrono::seconds(5)));
    EXPECT_EQ(recorder_.count(dztrader::NotifyLevel::Warn), 0u)
        << "sustained failure must not degrade to WARN";
    // 首报与持续期的 notify 正文必须**逐字相同**：否则 dzweb 的指纹不同，折叠失效。
    const auto errors = recorder_.notifications_at(dztrader::NotifyLevel::Error);
    ASSERT_GE(errors.size(), 2u);
    EXPECT_EQ(errors[0].message, errors[1].message)
        << "same event must be foldable (identical text)";
    EXPECT_EQ(errors[0].message, "交易数据保存失败，数据暂未入库；正在自动重试");
    // #539 M5 / review-checklist §2.6：通知正文是给用户看的**纯 prose**，不得内嵌日志形态
    // （`| path=… error="…"`）。路径与底层错误只留在日志行，正文只说明发生了什么。
    EXPECT_EQ(errors[0].message.find(" | "), std::string::npos)
        << "notification body must not embed log k=v fields: " << errors[0].message;

    // 首报 + 至少一次持续期重申（ADR 0060：持续期不降级，全部 ERROR）。
    ASSERT_GE(recorder_.count(dztrader::NotifyLevel::Error), 2u);

    // 自愈: ensure_trade_db 幂等补建缺失表 (真实数据库, 不 mock).
    ASSERT_NO_THROW(tdstore::ensure_trade_db(db_path_));

    // 退避重试自动追平: 自愈后新入队的 flush 哨兵 FIFO 排在同批之后 → true 时同批必已提交.
    // (同一 pending token 不支持二次等待: get_future 只可取一次; 已提交 token 被 erase,
    //  再次 wait_flush 按"未知 token=已消费"返回 true — 下方以此断言无 token 泄漏.)
    const uint64_t recovered_token = writer.enqueue_flush_signal();
    ASSERT_TRUE(writer.wait_flush(recovered_token, std::chrono::seconds(10)));
    EXPECT_TRUE(writer.wait_flush(pending_token, std::chrono::milliseconds(0)))
        << "committed flush token must be erased (no pending_flushes_ leak)";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT order_id FROM orders"), 100);
    EXPECT_EQ(scalar_text("SELECT trade_id FROM trades"), "T001");
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades"), 1);

    // 恢复 INFO popup=false 仅一次.
    ASSERT_TRUE(recorder_.wait_for_count(dztrader::NotifyLevel::Info, 1, std::chrono::seconds(2)));
    const std::vector<PersistNotification> infos =
        recorder_.notifications_at(dztrader::NotifyLevel::Info);
    ASSERT_EQ(infos.size(), 1u);
    EXPECT_FALSE(infos.front().popup);
    EXPECT_EQ(infos.front().message, "交易数据保存已恢复，数据正常入库");
    EXPECT_EQ(infos.front().message.find(" | "), std::string::npos)
        << "recovered notification body must be prose: " << infos.front().message;
    // 恢复后 ERROR 不再新增（failing_ 已复位；新增即状态机 bug）。
    // 取 INFO 到达后的基线，再等超过一个通知节拍（fast_policy=50ms）确认不再增长——
    // 避免「恢复与下一个 50ms 节拍竞争」造成的假红（#530 审查：unit-test §1.5）。
    const std::size_t errors_at_recovery = recorder_.count(dztrader::NotifyLevel::Error);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    EXPECT_EQ(recorder_.count(dztrader::NotifyLevel::Error), errors_at_recovery)
        << "no new ERROR notification after recovery";
    writer.stop();
}

// ============================================================================
// 队列: 无上限、入队不阻塞 / 积压阈值告警
// ============================================================================

// 队列无上限不阻塞 (§5.4, 替代已废的 QueueLimitBlocksEnqueue): Writer 未启动时入队
// 1000 条必须立即返回 (旧实现队列满会阻塞调用线程); 启动后全部落库.
TEST_F(TdPersistWriterTest, PersistQueueUnboundedDoesNotBlock) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);  // 生产默认策略: 无队列上限
    writer.open();

    constexpr int kCount = 1000;
    const auto enqueue_start = std::chrono::steady_clock::now();
    for (int i = 1; i <= kCount; ++i) {
        writer.enqueue(PersistTask{.kind = PersistTask::Kind::Order,
                                   .data = make_order(i, static_cast<uint64_t>(i))});
    }
    const auto enqueue_elapsed = std::chrono::steady_clock::now() - enqueue_start;
    // 负断言: 1000 次纯内存入队应远低于 1s; 旧实现在上限处阻塞调用线程 (永不返回).
    EXPECT_LT(enqueue_elapsed, std::chrono::seconds(1))
        << "enqueue blocked while writer is not running";

    writer.start_writer();
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), kCount);
}

// 积压阈值告警 (§5.5): 队列不设上限, 越过 backlog_warn_threshold 只 WARN 一次.
TEST_F(TdPersistWriterTest, BacklogThresholdWarnsOnce) {
    PersistPolicy policy = fast_policy();  // backlog_warn_threshold = 8
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade, policy, recorder_.callback());
    writer.open();  // 不启动 Writer: 队列持续堆积

    // 未达阈值: 不告警.
    for (int i = 1; i < static_cast<int>(policy.backlog_warn_threshold); ++i) {
        writer.enqueue(PersistTask{.kind = PersistTask::Kind::Order,
                                   .data = make_order(i, static_cast<uint64_t>(i))});
    }
    EXPECT_EQ(recorder_.count(dztrader::NotifyLevel::Warn), 0u);

    // 第 8 条越过阈值: WARN popup=false 一次 (来自调用 enqueue 的线程).
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Order, .data = make_order(8, 8)});
    ASSERT_TRUE(recorder_.wait_for_count(dztrader::NotifyLevel::Warn, 1, std::chrono::seconds(2)));
    const std::vector<PersistNotification> warns =
        recorder_.notifications_at(dztrader::NotifyLevel::Warn);
    ASSERT_EQ(warns.size(), 1u);
    EXPECT_FALSE(warns.front().popup);
    EXPECT_FALSE(warns.front().message.empty());
    EXPECT_EQ(warns.front().message, "交易数据保存积压，写入速度跟不上；正在继续排队，未丢数据");
    // #539 M5：积压告警同样是给用户看的 prose，不带 `| queued>=N` 这类日志字段。
    EXPECT_EQ(warns.front().message.find(" | "), std::string::npos)
        << "backlog notification body must be prose: " << warns.front().message;

    // 积压期内继续入队不再重复告警.
    for (int i = 9; i <= 20; ++i) {
        writer.enqueue(PersistTask{.kind = PersistTask::Kind::Order,
                                   .data = make_order(i, static_cast<uint64_t>(i))});
    }
    EXPECT_EQ(recorder_.count(dztrader::NotifyLevel::Warn), 1u);

    writer.start_writer();
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 20);
}

// ============================================================================
// 建连失败策略: 坏库改名重建 / 打开失败退避重连
// ============================================================================

// 坏库改名重建 (§5.6): 垃圾字节写入 db 路径 → open() 重建 (旧文件 .old-* 保留 + ERROR),
// 随后任务照常落库 (交易路径未阻塞).
TEST_F(TdPersistWriterTest, CorruptDbQuarantinedAndRebuilt) {
    const std::string garbage = "this is definitely not a sqlite database file";
    write_file_bytes(db_path_, garbage);

    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade, fast_policy(),
                         recorder_.callback());
    EXPECT_NO_THROW(writer.open());  // 坏库重建不得抛给交易路径
    // 旧文件改名保留 (主文件 *.old-*), 内容不删除 (供排查).
    const std::vector<std::filesystem::path> backups = files_with_prefix(tmp_dir_, "trade.db.old-");
    ASSERT_EQ(backups.size(), 1u);
    EXPECT_EQ(read_file_bytes(backups.front()), garbage);
    // 重建事件 ERROR 通知 (ADR 0042 §3/§4: 坏库改名重建记 ERROR).
    ASSERT_TRUE(recorder_.wait_for_count(dztrader::NotifyLevel::Error, 1, std::chrono::seconds(2)));
    EXPECT_TRUE(recorder_.notifications_at(dztrader::NotifyLevel::Error).front().popup);
    EXPECT_EQ(recorder_.notifications_at(dztrader::NotifyLevel::Error).front().message,
              "交易数据文件损坏已重建，旧文件已备份保留；数据正常入库");
    // #539 M5：坏库重建也是用户可见通知，正文必须是纯 prose（路径/原因/备份名留日志）。
    EXPECT_EQ(recorder_.notifications_at(dztrader::NotifyLevel::Error).front().message.find(" | "),
              std::string::npos)
        << "rebuilt notification body must be prose: "
        << recorder_.notifications_at(dztrader::NotifyLevel::Error).front().message;
    // 新库 schema 完整（#645：trade.db 降为四张交易表，`instruments` 迁 market.db；
    // #739 起加 settlement_statements；#933 起加 transfer_serials，六表）.
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                         "name IN ('orders','trades','positions','trading_accounts',"
                         "'settlement_statements','transfer_serials')"),
              6);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                         "name = 'instruments'"),
              0);

    // 交易路径未阻塞: 启动后任务照常落库.
    writer.start_writer();
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Order, .data = make_order(5, 1)});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    EXPECT_EQ(scalar_int("SELECT order_id FROM orders"), 5);
    writer.stop();
}

// 打开失败退避重连 (§5.7): db_path 指向目录 (确定性"打不开") → open() 不抛 + ERROR 通知;
// 故障期间入队的任务保留; 移除故障后 Writer 线程重连 (内部走 ensure_trade_db 建库) 并追平积压.
TEST_F(TdPersistWriterTest, OpenFailureRetriesUntilPathRecovers) {
    const std::filesystem::path blocked_path = tmp_dir_ / "blocked.db";
    std::filesystem::create_directories(blocked_path);  // 目录不是交易库文件
    const std::string blocked_db = blocked_path.string();

    PersistWriter writer(blocked_db, "dztd_test", PersistRole::Trade, fast_policy(),
                         recorder_.callback());
    EXPECT_NO_THROW(writer.open());  // 建连失败不抛 (ADR 0042 §5: 降级不得阻塞交易)
    ASSERT_TRUE(recorder_.wait_for_count(dztrader::NotifyLevel::Error, 1, std::chrono::seconds(2)));
    EXPECT_TRUE(recorder_.notifications_at(dztrader::NotifyLevel::Error).front().popup);

    // 故障期间入队: 任务保留在内存队列, flush 不误报成功.
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Order, .data = make_order(1, 1)});
    const uint64_t pending_token = writer.enqueue_flush_signal();
    writer.start_writer();
    EXPECT_FALSE(writer.wait_flush(pending_token, std::chrono::milliseconds(200)));

    // 移除故障 → Writer 线程下一轮建连走 ensure_trade_db 自动建库 → 自动追平积压.
    // 新哨兵 FIFO 排在此前积压之后: 它返回 true 即证明积压任务已提交.
    ASSERT_TRUE(std::filesystem::remove(blocked_path));
    const uint64_t recovered_token = writer.enqueue_flush_signal();
    ASSERT_TRUE(writer.wait_flush(recovered_token, std::chrono::seconds(10)));
    EXPECT_TRUE(writer.wait_flush(pending_token, std::chrono::milliseconds(0)));
    EXPECT_EQ(query_int(blocked_db, "SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(query_int(blocked_db, "SELECT order_id FROM orders"), 1);
    writer.stop();
}

// ============================================================================
// flush 屏障 (FIFO 哨兵) / stop 排空
// ============================================================================

// FIFO 哨兵: 入队哨兵保证此前任务先提交 (wait_flush 返回 ⇒ 数据已提交可见).
TEST_F(TdPersistWriterTest, FlushWaitsForPriorTasksCommitted) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Order, .data = make_order(1, 1)});
    OrderRecord second = make_order(2, 2);
    std::strcpy(second.order_ref, "000002");
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Order, .data = second});

    const uint64_t token = writer.enqueue_flush_signal();
    ASSERT_TRUE(writer.wait_flush(token, std::chrono::seconds(10)));  // 上限仅作挂死兜底
    // 此刻 DB 已含 2 行 (此前任务必已提交 — FIFO 哨兵语义).
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 2);
    writer.stop();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 2);
}

// 失败批 pending 期间 wait_flush 超时返回 false (不误报成功).
TEST_F(TdPersistWriterTest, FlushTimesOutWhileBatchPending) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade, fast_policy(),
                         recorder_.callback());
    writer.open();
    raw_exec(db_path_, "DROP TABLE trades");  // 失败注入

    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Order, .data = make_order(1, 1)});
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Trade, .data = make_trade("T001", 2)});
    const uint64_t token = writer.enqueue_flush_signal();
    writer.start_writer();
    ASSERT_TRUE(recorder_.wait_for_count(dztrader::NotifyLevel::Error, 1, std::chrono::seconds(5)));

    // 批未提交: 等待上限 100ms 内必超时 (重试期间 token 保持 pending).
    EXPECT_FALSE(writer.wait_flush(token, std::chrono::milliseconds(100)));
    writer.stop();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
}

// stop() 后入队哨兵丢弃路径须立即 set: 哨兵被"消费"即视为提交完成, wait 恒 true.
TEST_F(TdPersistWriterTest, FlushAfterStopSucceedsImmediately) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();
    writer.start_writer();
    const uint64_t token = writer.enqueue_flush_signal();
    ASSERT_TRUE(writer.wait_flush(token, std::chrono::seconds(2)));
    writer.stop();
    // stop() 后再入队哨兵: 丢弃分支立即 set_value, 不得死锁/超时假负.
    const uint64_t token_after_stop = writer.enqueue_flush_signal();
    EXPECT_TRUE(writer.wait_flush(token_after_stop, std::chrono::milliseconds(500)));
}

// 退出排空: 启动 Writer 前入队 100 条 → stop() 必须全部落库.
TEST_F(TdPersistWriterTest, StopDrainsResidualTasks) {
    {
        PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
        writer.open();
        for (int i = 1; i <= 100; ++i) {
            writer.enqueue(PersistTask{.kind = PersistTask::Kind::Order,
                                       .data = make_order(i, static_cast<uint64_t>(i))});
        }
        writer.start_writer();
        writer.stop();  // 排空残留
    }
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 100);
}

// 库不可恢复时 stop 只记 ERROR 不挂死 (ADR 0042 §6: 未提交积压丢弃为已知限制).
TEST_F(TdPersistWriterTest, StopWithUnrecoverableBatchReturnsWithoutHang) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade, fast_policy(),
                         recorder_.callback());
    writer.open();
    raw_exec(db_path_, "DROP TABLE trades");
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Order, .data = make_order(1, 1)});
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Trade, .data = make_trade("T001", 2)});
    writer.start_writer();
    ASSERT_TRUE(recorder_.wait_for_count(dztrader::NotifyLevel::Error, 1, std::chrono::seconds(5)));

    const auto stop_start = std::chrono::steady_clock::now();
    writer.stop();  // 最后一次立即重试仍失败 → 记 ERROR 后退出
    const auto stop_elapsed = std::chrono::steady_clock::now() - stop_start;
    EXPECT_LT(stop_elapsed, std::chrono::seconds(5)) << "stop hung on unrecoverable batch";
    // 未提交积压丢弃: 失败批已回滚, 外部无残留行.
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
}

// ============================================================================
// PositionRebuild 语义 (ADR 0045 §持仓重建)
// ============================================================================

// 单事务重灌: 清该账户**当日**持仓行 + upsert 本组; 历史交易日行不可变.
TEST_F(TdPersistWriterTest, PositionRebuildReplacesCurrentDayOnly) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    // 先灌 trading_day=20260831 的 1 行 (旧日).
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Position,
                               .data = std::vector<dztrader::PositionInfo>{make_position(
                                   5, 10, dztrader::Direction::Long)},
                               .account_id = "acc1",
                               .trading_day = kPrevTradingDay});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(2)));
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc1'"), 1);

    // rebuild{day=20260901, 2 行}: 同账户两个不同 (instrument, direction).
    std::vector<dztrader::PositionInfo> group;
    group.push_back(make_position(8, 11, dztrader::Direction::Long));  // IF2506 多
    dztrader::PositionInfo short_position =
        make_position(3, 12, dztrader::Direction::Short);  // rb2510 空
    std::strcpy(short_position.instrument_id, "rb2510");
    std::strcpy(short_position.exchange_id, "SHFE");
    group.push_back(short_position);
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::PositionRebuild,
                               .data = std::move(group),
                               .account_id = "acc1",
                               .trading_day = kTradingDay});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(2)));

    // 历史日行原样保留, 当日 2 行在 (同事务原子切换, 无中间态).
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc1'"), 3);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20260831'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20260901'"), 2);
    writer.stop();
}

// 同事务原子性: rebuild 的 remove+upsert 位于批事务内 — 批内后续任务失败时整体回滚
// (旧行原样保留). 失败批保留重试期间外部读者也只见提交后状态.
TEST_F(TdPersistWriterTest, PositionRebuildRollsBackWhenBatchFails) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade, fast_policy(),
                         recorder_.callback());
    writer.open();
    // 原生连接播种旧日 1 行 (不经 Writer, 便于在 start_writer 前完成).
    raw_exec(db_path_,
             "INSERT INTO positions (account_id, date, instrument_id, exchange_id,"
             " direction, volume, frozen_volume, today_volume, yd_volume, price, seq, gateway)"
             " VALUES ('acc1', '20260831', 'IF2506', 'CFFEX', 1, 5, 0, 5, 0, 3900.0, 10,"
             " 'dztd_test')");
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc1'"), 1);

    // 失败注入: 删 trades 表 — 排在 rebuild 之后的 Trade 任务必然失败.
    raw_exec(db_path_, "DROP TABLE trades");
    // start_writer() 前全部入队 → 单批: [PositionRebuild, Trade].
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::PositionRebuild,
                               .data = std::vector<dztrader::PositionInfo>{make_position(
                                   8, 11, dztrader::Direction::Long)},
                               .account_id = "acc1",
                               .trading_day = kTradingDay});
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Trade, .data = make_trade("T001", 12)});
    writer.start_writer();
    ASSERT_TRUE(recorder_.wait_for_count(dztrader::NotifyLevel::Error, 1, std::chrono::seconds(5)));

    // 整批回滚: 旧日行原样保留, rebuild 的当日行未提交.
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc1'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20260831'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20260901'"), 0);
    writer.stop();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20260831'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20260901'"), 0);
}

// 盘中全平: 当日持仓通过 Kind::Position upsert 入 DB, CTP 全平后查询响应不再含该合约 →
// 空组 PositionRebuild 必须清除当日行, 否则幽灵持仓永驻.
TEST_F(TdPersistWriterTest, PositionRebuildClearsClosedCurrentDayRows) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    // 当日开仓: 单行 upsert (模拟盘中已落库的持仓).
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Position,
                               .data = std::vector<dztrader::PositionInfo>{make_position(
                                   5, 10, dztrader::Direction::Long)},
                               .account_id = "acc1",
                               .trading_day = kTradingDay});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(2)));
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc1'"), 1);

    // 全平: 空组 PositionRebuild (当日).
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::PositionRebuild,
                               .data = std::vector<dztrader::PositionInfo>{},
                               .account_id = "acc1",
                               .trading_day = kTradingDay});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(2)));

    // 当日行也被删除 → 幽灵持仓清除.
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc1'"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20260901'"), 0);
    writer.stop();
}

// FIFO 原位语义 (load-bearing): 批内任务按原始序生效 — 早于 Rebuild 的 Position 行被
// Rebuild 清除, 晚于 Rebuild 的 Position 行覆盖 Rebuild 结果. 若实现把所有 delete
// 提前到所有 upsert 之前, 早于 Rebuild 的行会意外存活 (本用例可区分).
TEST_F(TdPersistWriterTest, PositionRebuildRespectsTaskOrderWithinBatch) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();

    // start_writer() 前全部入队 → 单批 drain, 强制三任务同批处理.
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Position,
                               .data = std::vector<dztrader::PositionInfo>{make_position(
                                   5, 10, dztrader::Direction::Long)},
                               .account_id = "acc1",
                               .trading_day = kTradingDay});
    dztrader::PositionInfo rebuild_position = make_position(8, 11, dztrader::Direction::Short);
    std::strcpy(rebuild_position.instrument_id, "rb2510");
    std::strcpy(rebuild_position.exchange_id, "SHFE");
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::PositionRebuild,
                               .data = std::vector<dztrader::PositionInfo>{rebuild_position},
                               .account_id = "acc1",
                               .trading_day = kTradingDay});
    dztrader::PositionInfo late_position = make_position(9, 12, dztrader::Direction::Short);
    std::strcpy(late_position.instrument_id, "rb2510");
    std::strcpy(late_position.exchange_id, "SHFE");
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Position,
                               .data = std::vector<dztrader::PositionInfo>{late_position},
                               .account_id = "acc1",
                               .trading_day = kTradingDay});

    writer.start_writer();
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(2)));

    // 早于 Rebuild 的 IF2506 行被清除; rb2510 为晚到 Position 的覆盖值 9.
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE instrument_id='IF2506'"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc1'"), 1);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE instrument_id='rb2510'"), 9);
    writer.stop();
}

// ============================================================================
// #249 持仓快照生命周期 (契约 td-data-sync §3 / §7, ADR 0045 / ADR 0046)
// ============================================================================

/// `volume=0` 的单行增量 upsert 必须真的落成一行 `volume=0`：不能因为"零量"被跳过、
/// 也不能被当作删除。这是「全平后增量可查」的写入端保证（契约 §3 路径 (b) 明文含
/// `volume=0`；读端 REST 用 `volume>0` 过滤，行本身必须存在，否则「当日全平」与
/// 「从未查询过」在库里不可区分 —— ADR 0046 的锚点日语义依赖这个区分）。
TEST_F(TdPersistWriterTest, ZeroVolumePositionUpsertWritesQueryableRow) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    // 先有持仓 (重启后基准里的一行)...
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Position,
                               .data = std::vector<dztrader::PositionInfo>{make_position(
                                   5, 10, dztrader::Direction::Long)},
                               .account_id = "acc1",
                               .trading_day = kTradingDay});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(2)));
    ASSERT_EQ(scalar_int("SELECT volume FROM positions WHERE account_id='acc1'"), 5);

    // ...盘中全平: 日内增量路径写 volume=0 的单行 upsert (同键覆盖).
    dztrader::PositionInfo closed = make_position(0, 11, dztrader::Direction::Long);
    closed.today_volume = 0;
    closed.yd_volume = 0;
    closed.price = 0.0;
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Position,
                               .data = std::vector<dztrader::PositionInfo>{closed},
                               .account_id = "acc1",
                               .trading_day = kTradingDay});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(2)));

    // 行仍在 (未被"零量"跳过), volume=0, seq 前移到零帧 seq.
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc1'"), 1);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE account_id='acc1'"), 0);
    EXPECT_EQ(scalar_int("SELECT today_volume FROM positions WHERE account_id='acc1'"), 0);
    EXPECT_EQ(scalar_int("SELECT yd_volume FROM positions WHERE account_id='acc1'"), 0);
    EXPECT_EQ(scalar_int("SELECT seq FROM positions WHERE account_id='acc1'"), 11);
    writer.stop();
}

/// 重建的作用域是「该账户 + 当日」：同库其他账户的当日行、同账户的历史交易日行都不动
/// （契约 §3「重建只碰当日行，历史交易日行不可变」；ADR 0045 决策 5）。在仓的账户行
/// 被原地替换，不在本组里的合约行被删除 —— 三者必须在同一事务内一次生效。
TEST_F(TdPersistWriterTest, PositionRebuildScopedToAccountAndCurrentDay) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    // 历史日 1 行 (acc1) + 当日 acc1 旧行 2 行 + 当日 acc2 1 行.
    // 注意: `Kind::Position` 是**单行** upsert（`data.front()`），两行必须分成两个任务。
    dztrader::PositionInfo prev_day = make_position(4, 5, dztrader::Direction::Long);
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Position,
                               .data = std::vector<dztrader::PositionInfo>{prev_day},
                               .account_id = "acc1",
                               .trading_day = kPrevTradingDay});
    writer.enqueue(PersistTask{
        .kind = PersistTask::Kind::Position,
        .data = std::vector<dztrader::PositionInfo>{make_position(9, 7, dztrader::Direction::Long)},
        .account_id = "acc1",
        .trading_day = kTradingDay});
    dztrader::PositionInfo acc1_stale_short = make_position(3, 6, dztrader::Direction::Short);
    std::strcpy(acc1_stale_short.instrument_id, "rb2510");
    std::strcpy(acc1_stale_short.exchange_id, "SHFE");
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Position,
                               .data = std::vector<dztrader::PositionInfo>{acc1_stale_short},
                               .account_id = "acc1",
                               .trading_day = kTradingDay});
    dztrader::PositionInfo acc2_row = make_position(6, 8, dztrader::Direction::Long);
    std::strcpy(acc2_row.account_id, "acc2");
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Position,
                               .data = std::vector<dztrader::PositionInfo>{acc2_row},
                               .account_id = "acc2",
                               .trading_day = kTradingDay});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(2)));
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM positions"), 4);

    // acc1 当日重建为单行 IF2506 volume=2 (盘口收缩到一行, 消失的 rb2510 必须被删).
    writer.enqueue(PersistTask{
        .kind = PersistTask::Kind::PositionRebuild,
        .data = std::vector<dztrader::PositionInfo>{make_position(2, 9, dztrader::Direction::Long)},
        .account_id = "acc1",
        .trading_day = kTradingDay});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(2)));

    // 历史日行 (acc1/20260831) 原样保留.
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE account_id='acc1' AND "
                         "date='20260831'"),
              4);
    EXPECT_EQ(scalar_int("SELECT seq FROM positions WHERE account_id='acc1' AND date='20260831'"),
              5);
    // acc1 当日只剩重建组那一行.
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc1' AND "
                         "date='20260901'"),
              1);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE account_id='acc1' AND "
                         "date='20260901'"),
              2);
    // 其他账户当日行不受影响 (不串账户).
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE account_id='acc2'"), 6);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc2'"), 1);
    writer.stop();
}

/// 「删户重加 / 盘中换柜台」在库侧的形态：同一 `account_id` 二次登录后再次整组重建,
/// 结果集整组替换而不是累加 —— 不产生重复行 (唯一键), 不残留上一轮独有的合约,
/// 历史交易日行不变 (契约 §7「账户删除/重加、盘中换柜台」；ADR 0045 决策 5)。
TEST_F(TdPersistWriterTest, PositionRebuildTwiceSameDayReplacesGroup) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    // 前一日快照 (跨会话保留的"上次已知快照").
    writer.enqueue(PersistTask{
        .kind = PersistTask::Kind::Position,
        .data = std::vector<dztrader::PositionInfo>{make_position(7, 4, dztrader::Direction::Long)},
        .account_id = "acc1",
        .trading_day = kPrevTradingDay});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(2)));

    // 第一轮登录后的首个完整成功查询: IF2506 多 8 + rb2510 空 3.
    dztrader::PositionInfo short_row = make_position(3, 6, dztrader::Direction::Short);
    std::strcpy(short_row.instrument_id, "rb2510");
    std::strcpy(short_row.exchange_id, "SHFE");
    writer.enqueue(PersistTask{
        .kind = PersistTask::Kind::PositionRebuild,
        .data = std::vector<dztrader::PositionInfo>{make_position(8, 5, dztrader::Direction::Long),
                                                    short_row},
        .account_id = "acc1",
        .trading_day = kTradingDay});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(2)));
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20260901'"), 2);

    // 删户重加 (同 account_id 二次登录) → 第二次完整成功查询: 只剩 IF2506 多 1.
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::PositionRebuild,
                               .data = std::vector<dztrader::PositionInfo>{make_position(
                                   1, 12, dztrader::Direction::Long)},
                               .account_id = "acc1",
                               .trading_day = kTradingDay});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(2)));

    // 当日整组替换: 1 行、无重复、上一轮独有的 rb2510 消失.
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc1' AND "
                         "date='20260901'"),
              1);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE account_id='acc1' AND "
                         "date='20260901'"),
              1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE instrument_id='rb2510'"), 0);
    // 历史日行与 seq 不变.
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20260831'"), 1);
    EXPECT_EQ(scalar_int("SELECT seq FROM positions WHERE date='20260831'"), 4);
    writer.stop();
}

/// 日切 (契约 §3「日切」)：today→yd 后的当日行以 `today_volume=0 / yd_volume=全部` 落库,
/// 上一交易日的行保持它自己当时的今昨拆分 (历史行不可变).
TEST_F(TdPersistWriterTest, DaySwitchPersistsTodayAsYesterday) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    // 前一日: 今仓 5 (当日盘中开仓形态).
    dztrader::PositionInfo prev = make_position(5, 10, dztrader::Direction::Long);
    prev.today_volume = 5;
    prev.yd_volume = 0;
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::Position,
                               .data = std::vector<dztrader::PositionInfo>{prev},
                               .account_id = "acc1",
                               .trading_day = kPrevTradingDay});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(2)));

    // 日切后首个完整成功查询: today→yd, 量不变.
    dztrader::PositionInfo switched = make_position(5, 11, dztrader::Direction::Long);
    switched.today_volume = 0;
    switched.yd_volume = 5;
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::PositionRebuild,
                               .data = std::vector<dztrader::PositionInfo>{switched},
                               .account_id = "acc1",
                               .trading_day = kTradingDay});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(2)));

    // 两日并存: 前一日仍是今仓 5, 当日是昨仓 5 (重建只碰当日, 历史行不可变).
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc1'"), 2);
    EXPECT_EQ(scalar_int("SELECT today_volume FROM positions WHERE date='20260831'"), 5);
    EXPECT_EQ(scalar_int("SELECT yd_volume FROM positions WHERE date='20260831'"), 0);
    EXPECT_EQ(scalar_int("SELECT today_volume FROM positions WHERE date='20260901'"), 0);
    EXPECT_EQ(scalar_int("SELECT yd_volume FROM positions WHERE date='20260901'"), 5);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE date='20260901'"), 5);
    writer.stop();
}

// Kind::Position / Kind::TradingAccount 单行 upsert (盘中有变化时走它).
// 每列用互不相同的非零值 + 逐列断言: 列序错位 (frozen↔yd、seq 丢失等) 或漏绑必然变红.
TEST_F(TdPersistWriterTest, SingleUpsertPositionAndTradingAccount) {
    {
        PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
        writer.open();
        writer.start_writer();

        dztrader::PositionInfo position{};
        std::strcpy(position.instrument_id, "IF2506");
        std::strcpy(position.exchange_id, "CFFEX");
        std::strcpy(position.account_id, "acc1");
        position.volume = 6;
        position.frozen_volume = 1;
        position.yd_volume = 2;
        position.today_volume = 4;  // 6 = 4 + 2
        position.price = 3900.5;
        position.direction = dztrader::Direction::Long;
        position.seq = 21;
        writer.enqueue(PersistTask{.kind = PersistTask::Kind::Position,
                                   .data = std::vector<dztrader::PositionInfo>{position},
                                   .account_id = "acc1",
                                   .trading_day = kTradingDay});

        dztrader::TradingAccount account{};
        std::strcpy(account.account_id, "acc1");
        account.balance = 987654.25;
        account.available = 900000.5;
        account.frozen = 20000.25;
        account.commission = 123.5;
        account.margin = 54321.75;
        account.withdraw_quota = 800000.5;
        account.deposit = 1000.25;
        account.withdraw = 500.5;
        account.seq = 22;
        writer.enqueue(PersistTask{.kind = PersistTask::Kind::TradingAccount,
                                   .data = account,
                                   .account_id = "acc1",
                                   .trading_day = kTradingDay});

        ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));

        EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc1'"), 1);
        EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE instrument_id='IF2506'"), 6);
        EXPECT_EQ(scalar_int("SELECT today_volume FROM positions WHERE instrument_id='IF2506'"), 4);
        EXPECT_EQ(scalar_int("SELECT yd_volume FROM positions WHERE instrument_id='IF2506'"), 2);
        EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"),
                  1);
        EXPECT_DOUBLE_EQ(scalar_double("SELECT price FROM positions WHERE instrument_id='IF2506'"),
                         3900.5);
        EXPECT_EQ(scalar_int("SELECT seq FROM positions WHERE instrument_id='IF2506'"), 21);
        EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE account_id='acc1'"), 1);
        EXPECT_DOUBLE_EQ(
            scalar_double("SELECT balance FROM trading_accounts WHERE account_id='acc1'"),
            987654.25);
        EXPECT_DOUBLE_EQ(scalar_double("SELECT available FROM trading_accounts"), 900000.5);
        EXPECT_DOUBLE_EQ(scalar_double("SELECT frozen FROM trading_accounts"), 20000.25);
        EXPECT_DOUBLE_EQ(scalar_double("SELECT commission FROM trading_accounts"), 123.5);
        EXPECT_DOUBLE_EQ(scalar_double("SELECT margin FROM trading_accounts"), 54321.75);
        EXPECT_DOUBLE_EQ(scalar_double("SELECT withdraw_quota FROM trading_accounts"), 800000.5);
        EXPECT_DOUBLE_EQ(scalar_double("SELECT deposit FROM trading_accounts"), 1000.25);
        EXPECT_DOUBLE_EQ(scalar_double("SELECT withdraw FROM trading_accounts"), 500.5);
        EXPECT_EQ(scalar_int("SELECT seq FROM trading_accounts WHERE account_id='acc1'"), 22);
        writer.stop();
    }
}

// ============================================================================
// #250: 资金多日快照——业务键 (account_id, date) 的作用域
// ============================================================================

// 资金行按 (account_id, date) 累积: 新交易日另起一行、历史日行不变; 更新某一天
// 不波及其他天（重连/日切后写新日行、迟到的旧日补写都只碰自己的行）。
TEST_F(TdPersistWriterTest, TradingAccountRowsAreScopedToAccountAndTradingDay) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    // D1 两版（同一行），D2 一版。
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::TradingAccount,
                               .data = make_trading_account(1),
                               .account_id = "acc1",
                               .trading_day = kTradingDay});
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::TradingAccount,
                               .data = make_trading_account(2),
                               .account_id = "acc1",
                               .trading_day = kTradingDay});
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::TradingAccount,
                               .data = make_trading_account(3),
                               .account_id = "acc1",
                               .trading_day = kTradingDay + 1});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 2)
        << "one row per (account_id, date); D1 is upserted, D2 appended";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20260901'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20260902'"), 1);
    EXPECT_EQ(scalar_int("SELECT seq FROM trading_accounts WHERE date='20260901'"), 2);
    EXPECT_EQ(scalar_int("SELECT seq FROM trading_accounts WHERE date='20260902'"), 3);

    // 迟到补写 D1（异步 persist 管道里旧任务晚到）：只覆盖 D1 行，D2 行原样。
    dztrader::TradingAccount later = make_trading_account(9);
    later.balance = 1234567.0;
    writer.enqueue(PersistTask{.kind = PersistTask::Kind::TradingAccount,
                               .data = later,
                               .account_id = "acc1",
                               .trading_day = kTradingDay});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 2);
    EXPECT_EQ(scalar_int("SELECT seq FROM trading_accounts WHERE date='20260901'"), 9);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT balance FROM trading_accounts WHERE date='20260901'"),
                     1234567.0);
    EXPECT_EQ(scalar_int("SELECT seq FROM trading_accounts WHERE date='20260902'"), 3)
        << "writing one day must not touch another day's row";
    EXPECT_DOUBLE_EQ(scalar_double("SELECT balance FROM trading_accounts WHERE date='20260902'"),
                     1000000.0);
}

// ============================================================================
// #739：结算单归档——业务键 (account_id, date) 的覆盖 / 多行语义
// ============================================================================

// AC（#739）：同账户同日两次落库只留一行，且 content/seq/ext 是最新一份（重登覆盖，不追加）。
TEST_F(TdPersistWriterTest, SettlementStatementSameAccountSameDateKeepsLatestContent) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    const auto enqueue = [&writer](const char* date, const char* content, int64_t seq,
                                   const char* ext) {
        SettlementStatementRecord record{};
        std::strcpy(record.date, date);
        record.content = content;
        record.seq = seq;
        record.ext = ext;
        writer.enqueue(PersistTask{.kind = PersistTask::Kind::SettlementStatement,
                                   .data = std::move(record),
                                   .account_id = "acc1"});
    };

    enqueue("20260901", "old statement", 3, R"({"fragments":1})");
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    // premise：第一份真的落成了一行（否则下面的「只有一行」断言不成立）。
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements"), 1);
    ASSERT_EQ(scalar_text("SELECT content FROM settlement_statements"), "old statement");

    enqueue("20260901", "new statement", 9, R"({"fragments":4})");
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements"), 1)
        << "same (account_id, date) must overwrite, not append";
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements"), "new statement");
    EXPECT_EQ(scalar_int("SELECT seq FROM settlement_statements"), 9);
    nlohmann::json ext;
    ASSERT_NO_THROW(
        ext = nlohmann::json::parse(scalar_text("SELECT ext FROM settlement_statements")));
    EXPECT_EQ(ext.at("fragments").get<int>(), 4);
}

// #739：业务键作用域 = (account_id, date)——不同交易日、不同账户各占一行，互不覆盖。
TEST_F(TdPersistWriterTest, SettlementStatementRowsAreScopedToAccountAndDate) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    const auto enqueue = [&writer](const char* account_id, const char* date, const char* content,
                                   int64_t seq) {
        SettlementStatementRecord record{};
        std::strcpy(record.date, date);
        record.content = content;
        record.seq = seq;
        writer.enqueue(PersistTask{.kind = PersistTask::Kind::SettlementStatement,
                                   .data = std::move(record),
                                   .account_id = account_id});
    };
    enqueue("acc1", "20260901", "acc1 d1", 1);
    enqueue("acc1", "20260902", "acc1 d2", 2);
    enqueue("acc2", "20260901", "acc2 d1", 3);
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements"), 3);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1' "
                          "AND date='20260901'"),
              "acc1 d1");
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1' "
                          "AND date='20260902'"),
              "acc1 d2");
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc2' "
                          "AND date='20260901'"),
              "acc2 d1");
}

// ============================================================================
// #933：转账流水——唯一键 (account_id, date, serial_key) 的 upsert / 多行语义
// ============================================================================

// 同账户+日期+serial_key 两次写入 → 1 行；第二次冲正（AvailabilityFlag '2' → reversed）
// 覆盖 status/ext/amount/time。
TEST_F(TdPersistWriterTest, TransferSerialUpsertUpdatesStatusAndExtOnSameKey) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    const auto enqueue = [&writer](const char* status, int32_t time, double amount,
                                   const char* ext) {
        TransferSerialRecord record{};
        std::strcpy(record.date, "20261009");
        record.time = time;
        record.direction = "in";
        record.amount = amount;
        record.status = status;
        record.serial_key = "202001|123|BS0001|456";
        record.ext = ext;
        writer.enqueue(PersistTask{.kind = PersistTask::Kind::TransferSerial,
                                   .data = std::move(record),
                                   .account_id = "acc1"});
    };

    enqueue("valid", 34245, 1000.0, R"({"availability_flag":"1","plate_serial":123})");
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    // premise：第一笔真的落成了一行（否则下面的「只有一行」断言不成立）。
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 1);
    ASSERT_EQ(scalar_text("SELECT status FROM transfer_serials"), "valid");

    enqueue("reversed", 34246, 2000.5, R"({"availability_flag":"2","plate_serial":123})");
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 1)
        << "same (account_id, date, serial_key) must upsert, not append";
    EXPECT_EQ(scalar_text("SELECT status FROM transfer_serials"), "reversed");
    EXPECT_EQ(scalar_int("SELECT time FROM transfer_serials"), 34246);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT amount FROM transfer_serials"), 2000.5);
    nlohmann::json ext;
    ASSERT_NO_THROW(ext = nlohmann::json::parse(scalar_text("SELECT ext FROM transfer_serials")));
    EXPECT_EQ(ext.at("availability_flag").get<std::string>(), "2");
}

// 不同 serial_key / 不同账户 / 不同日期 → 各自成行，互不覆盖。
TEST_F(TdPersistWriterTest, TransferSerialRowsAreScopedToAccountDateAndSerialKey) {
    PersistWriter writer(db_path_, "dztd_test", PersistRole::Trade);
    writer.open();
    writer.start_writer();

    const auto enqueue = [&writer](const char* account_id, const char* date, const char* serial_key,
                                   double amount) {
        TransferSerialRecord record{};
        std::strcpy(record.date, date);
        record.time = 3600;
        record.direction = "in";
        record.amount = amount;
        record.status = "valid";
        record.serial_key = serial_key;
        writer.enqueue(PersistTask{.kind = PersistTask::Kind::TransferSerial,
                                   .data = std::move(record),
                                   .account_id = account_id});
    };
    enqueue("acc1", "20261009", "202001|1|BS1|1", 100.0);
    enqueue("acc1", "20261009", "202001|2|BS2|2", 200.0);  // 不同 serial_key
    enqueue("acc1", "20261008", "202001|1|BS1|1", 300.0);  // 不同日期
    enqueue("acc2", "20261009", "202001|1|BS1|1", 400.0);  // 不同账户
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(10)));
    writer.stop();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 4);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT amount FROM transfer_serials WHERE account_id='acc1' "
                                   "AND date='20261009' AND serial_key='202001|1|BS1|1'"),
                     100.0);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT amount FROM transfer_serials WHERE account_id='acc1' "
                                   "AND date='20261009' AND serial_key='202001|2|BS2|2'"),
                     200.0);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT amount FROM transfer_serials WHERE account_id='acc1' "
                                   "AND date='20261008' AND serial_key='202001|1|BS1|1'"),
                     300.0);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT amount FROM transfer_serials WHERE account_id='acc2' "
                                   "AND date='20261009' AND serial_key='202001|1|BS1|1'"),
                     400.0);
}

// ============================================================================
// #643：td 拆两个独立写入者（交易 / 行情，ADR 0073 决策 6）
//
// 断言面：两个库各自的**已提交内容**与**文件系统状态**（备份副本），不是内部队列/线程数。
// ============================================================================

/// 写连接超时 15 s（ADR 0073 决策 2，两个写入者同档位）：断言它**真的落到了连接上**，
/// 而不是只断言常量（后者在 apply_write_pragmas 改回 10 s 时仍然绿，是重言式）。
TEST_F(TdPersistWriterTest, WriteConnectionPragmasApplyFifteenSecondTimeout) {
    const std::string path = (tmp_dir_ / "pragma.db").string();
    SQLite::Database db(path, SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
    PersistWriter::apply_write_pragmas(db);
    EXPECT_EQ(db.execAndGet("PRAGMA busy_timeout").getInt(), 15000);
    // synchronous=FULL(2)：两个写入者都要求断电抗性（ADR 0041 A4 / 0073）。
    EXPECT_EQ(db.execAndGet("PRAGMA synchronous").getInt(), 2);
}

/// 一行合法的合约字典记录（各用例共用，避免每处重抄 15 列构造）。
marketstore::InstrumentRecord make_instrument_row(const std::string& instrument_id,
                                                  const char* exchange_id = "SHFE") {
    marketstore::InstrumentRecord record{};
    record.instrument_id = instrument_id;
    record.exchange_id = exchange_id;
    record.product_class = "futures";
    record.product_id = "rb";
    record.contract_size = 10;
    record.step_size = 1;
    record.price_tick = 1;
    record.list_date = dztrader::Date{2026, 1, 19}.days_since_epoch();
    record.last_trade_date = dztrader::Date{2026, 6, 19}.days_since_epoch();
    record.updated_at = 1700000000123;
    return record;
}

/// 每个写入者只认自己的写种类：路由错误记 ERROR 后丢弃，不得落进错误的库（#643）。
TEST_F(TdPersistWriterTest, WritersRejectKindsTheyDoNotOwn) {
    PersistWriter trade(db_path_, "dztd_test", PersistRole::Trade, fast_policy(),
                        recorder_.callback());
    PersistWriter market(market_db_path_, "dztd_test", PersistRole::Market, fast_policy(),
                         recorder_.callback());
    trade.open();
    trade.start_writer();
    market.open();
    market.start_writer();

    // 交易写入者收到合约批次 → 拒（trade.db 里没有合约行）。
    trade.enqueue(PersistTask{
        .kind = PersistTask::Kind::InstrumentBatch,
        .data = std::vector<marketstore::InstrumentRecord>{make_instrument_row("RB643")}});
    // 行情写入者收到委托 → 拒（market.db 里没有委托表，更没有行）。
    market.enqueue(PersistTask{PersistTask::Kind::Order, make_order(643, 1)});
    // 结算单归档是交易写入者的写种类（#739）→ 行情写入者同样拒（行情库没有这张表）。
    SettlementStatementRecord statement{};
    std::strcpy(statement.date, "20260901");
    statement.content = "settlement";
    market.enqueue(PersistTask{.kind = PersistTask::Kind::SettlementStatement,
                               .data = std::move(statement),
                               .account_id = "acc1"});

    ASSERT_TRUE(flush_writer(trade, std::chrono::seconds(5)));
    ASSERT_TRUE(flush_writer(market, std::chrono::seconds(5)));
    trade.stop();
    market.stop();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0)
        << "an order routed to the market writer must not be persisted";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements"), 0)
        << "a settlement statement routed to the market writer must not be persisted";
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), 0)
        << "an instrument batch routed to the trade writer must not be persisted";
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                                "name='orders'"),
              0)
        << "the market database must never grow a trade table";
}

/// 合约表由 master 建库门面建出（#646）：行情写入者打开既有库后直接可写，不再自愈建表。
TEST_F(TdPersistWriterTest, MarketWriterWritesIntoMasterBuiltInstrumentsTable) {
    // premise：`ensure_market_db` 已按行情存储层的声明建出表与 4 个索引（AC：#646）。
    ASSERT_EQ(scalar_market_int("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                                "name='instruments'"),
              1)
        << "master's ensure_market_db must create the instruments table";
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND "
                                "name IN ('idx_instruments_list_date','idx_instruments_product_id',"
                                "'idx_instruments_underlying_id','idx_instruments_product_class')"),
              4);
    PersistWriter writer(market_db_path_, "dztd_test", PersistRole::Market);
    writer.open();
    writer.start_writer();

    // 交易库里不得出现合约表相关写入（#645 起 trade.db 根本没有合约表，本用例固定写端口径）。
    writer.enqueue(PersistTask{
        .kind = PersistTask::Kind::InstrumentBatch,
        .data = std::vector<marketstore::InstrumentRecord>{make_instrument_row("rb2643")}});
    ASSERT_TRUE(flush_writer(writer, std::chrono::seconds(5)));
    writer.stop();
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), 1);
    EXPECT_FALSE(std::filesystem::exists(db_path_))
        << "the market writer must not even create/touch trade.db";
}

/// 行情写入者**不建库**（ADR 0073 决策 4：只有 master 能建库/重建）：文件缺失时退避重连。
TEST_F(TdPersistWriterTest, MarketWriterNeverCreatesMissingDatabase) {
    const std::string missing = (tmp_dir_ / "missing-market.db").string();
    PersistWriter writer(missing, "dztd_test", PersistRole::Market, fast_policy(),
                         recorder_.callback());
    EXPECT_NO_THROW(writer.open()) << "建连失败不得抛给交易路径 (ADR 0042 §5)";
    writer.start_writer();
    writer.enqueue(PersistTask{
        .kind = PersistTask::Kind::InstrumentBatch,
        .data = std::vector<marketstore::InstrumentRecord>{make_instrument_row("rb2643")}});
    const uint64_t token = writer.enqueue_flush_signal();
    EXPECT_FALSE(writer.wait_flush(token, std::chrono::milliseconds(300)))
        << "a missing market db must degrade (no commit), not be created by td";
    EXPECT_FALSE(std::filesystem::exists(missing))
        << "td must never create market.db (master-only responsibility)";
    writer.stop();
}

/// 行情库损坏时只降级、不改名重建（ADR 0073 决策 4：只有 master 能改名重建）。
TEST_F(TdPersistWriterTest, MarketWriterDoesNotRebuildCorruptDatabase) {
    const std::string garbage = "this is definitely not a sqlite database file";
    // WAL 伴生文件会干扰「把主文件写坏」的场景构造；建库门面关闭连接后它们本应已删除。
    std::filesystem::remove(market_db_path_ + "-wal");
    std::filesystem::remove(market_db_path_ + "-shm");
    write_file_bytes(market_db_path_, garbage);

    PersistWriter writer(market_db_path_, "dztd_test", PersistRole::Market, fast_policy(),
                         recorder_.callback());
    EXPECT_NO_THROW(writer.open());
    writer.start_writer();
    writer.enqueue(PersistTask{
        .kind = PersistTask::Kind::InstrumentBatch,
        .data = std::vector<marketstore::InstrumentRecord>{make_instrument_row("rb2643")}});
    const uint64_t token = writer.enqueue_flush_signal();
    EXPECT_FALSE(writer.wait_flush(token, std::chrono::milliseconds(300)));
    writer.stop();

    // td 侧不做任何破坏性动作：不改名、不覆盖、不产生备份副本。
    EXPECT_TRUE(files_with_prefix(tmp_dir_, "market.db.old-").empty())
        << "td must not quarantine/rebuild market.db (master-only)";
    EXPECT_EQ(read_file_bytes(market_db_path_), garbage)
        << "the corrupt market db file must be left untouched for master to rebuild";
}

/// 行情库版本不符（旧 v1 库）：写入者只降级、不改名重建。#646 起写入者不再自愈建表——
/// 旧版本库缺合约表，必须由 master 按版本不符重建（ADR 0073 决策 4）。
TEST_F(TdPersistWriterTest, MarketWriterRejectsStaleSchemaVersionWithoutRebuilding) {
    {
        SQLite::Database db(market_db_path_, SQLite::OPEN_READWRITE);
        db.exec("PRAGMA user_version=1");
    }
    PersistWriter writer(market_db_path_, "dztd_test", PersistRole::Market, fast_policy(),
                         recorder_.callback());
    EXPECT_NO_THROW(writer.open()) << "建连失败不得抛给交易路径 (ADR 0042 §5)";
    writer.start_writer();
    writer.enqueue(PersistTask{
        .kind = PersistTask::Kind::InstrumentBatch,
        .data = std::vector<marketstore::InstrumentRecord>{make_instrument_row("rb2643")}});
    const uint64_t token = writer.enqueue_flush_signal();
    EXPECT_FALSE(writer.wait_flush(token, std::chrono::milliseconds(300)))
        << "a stale-version market db must degrade (no commit)";
    writer.stop();

    // td 侧不做任何破坏性动作：不改名、不覆盖、不改版本（重建归 master，ADR 0073 决策 4）。
    EXPECT_TRUE(files_with_prefix(tmp_dir_, "market.db.old-").empty())
        << "td must not quarantine/rebuild market.db (master-only)";
    SQLite::Database db(market_db_path_, SQLite::OPEN_READONLY);
    EXPECT_EQ(db.execAndGet("PRAGMA user_version").getInt(), 1)
        << "td must not rewrite the market db schema version";
}

/// 行情库损坏时 td 只降级不重建；master 重建后写入者按路径重新打开并追平积压（ADR 0073
/// 决策 4 的恢复闭环：重建动作归 master，td 只消费结果）。
TEST_F(TdPersistWriterTest, MarketWriterRecoversWhenMasterRebuildsDatabase) {
    const std::string garbage = "this is definitely not a sqlite database file";
    std::filesystem::remove(market_db_path_ + "-wal");
    std::filesystem::remove(market_db_path_ + "-shm");
    write_file_bytes(market_db_path_, garbage);

    PersistWriter writer(market_db_path_, "dztd_test", PersistRole::Market, fast_policy(),
                         recorder_.callback());
    EXPECT_NO_THROW(writer.open());
    writer.start_writer();
    writer.enqueue(PersistTask{
        .kind = PersistTask::Kind::InstrumentBatch,
        .data = std::vector<marketstore::InstrumentRecord>{make_instrument_row("rb2643")}});
    const uint64_t pending = writer.enqueue_flush_signal();
    EXPECT_FALSE(writer.wait_flush(pending, std::chrono::milliseconds(200)))
        << "a corrupt market db must degrade (no commit) while td does not rebuild it";
    EXPECT_TRUE(files_with_prefix(tmp_dir_, "market.db.old-").empty())
        << "premise: td must not quarantine/rebuild the corrupt market db";
    ASSERT_TRUE(recorder_.wait_for_count(dztrader::NotifyLevel::Error, 1, std::chrono::seconds(5)));
    EXPECT_EQ(recorder_.notifications_at(dztrader::NotifyLevel::Error).front().message,
              "合约字典保存失败，暂未入库；正在自动重试");

    // 模拟 master 重建：坏文件被移走、新库由建库门面建出（td 不参与这一步）。
    // 删除用 poll-with-timeout（#694）：Writer 正对坏文件退避重连，Windows 上探测窗口内
    // 会短暂持有文件句柄；判据是「删除成功」，不放大固定 sleep。fast_policy 退避封顶
    // 50ms，10s 观测窗口留足余量，超时即说明句柄真的没释放。
    const std::error_code remove_ec =
        remove_when_released(market_db_path_, std::chrono::seconds(10));
    ASSERT_FALSE(remove_ec) << "the corrupt market db must become removable once the writer's "
                               "failed connect probe releases the file handle: "
                            << remove_ec.message();
    ASSERT_NO_THROW(dztrader::marketstore::ensure_market_db(market_db_path_));

    // 写入者下一轮重连按路径打开新库，并追平故障期间积压的任务。
    const uint64_t recovered = writer.enqueue_flush_signal();
    ASSERT_TRUE(writer.wait_flush(recovered, std::chrono::seconds(10)))
        << "the market writer must recover after master rebuilds the db";
    EXPECT_TRUE(writer.wait_flush(pending, std::chrono::milliseconds(0)))
        << "the backlog accumulated while the db was corrupt must be committed after recovery";
    ASSERT_TRUE(recorder_.wait_for_count(dztrader::NotifyLevel::Info, 1, std::chrono::seconds(5)));
    EXPECT_EQ(recorder_.notifications_at(dztrader::NotifyLevel::Info).front().message,
              "合约字典保存已恢复，数据正常入库");
    writer.stop();
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), 1);
}

/// 两个写入者互不阻塞：行情写入者卡在退避重连时，交易写入者照常提交（独立队列/线程/连接）。
TEST_F(TdPersistWriterTest, StuckMarketWriterDoesNotBlockTradeWrites) {
    const std::string missing = (tmp_dir_ / "missing-market.db").string();
    PersistWriter trade(db_path_, "dztd_test", PersistRole::Trade, fast_policy(),
                        recorder_.callback());
    PersistWriter market(missing, "dztd_test", PersistRole::Market, fast_policy(),
                         recorder_.callback());
    trade.open();
    trade.start_writer();
    market.open();
    market.start_writer();

    // 行情写入者的任务永远提交不了（库缺失）。
    market.enqueue(PersistTask{
        .kind = PersistTask::Kind::InstrumentBatch,
        .data = std::vector<marketstore::InstrumentRecord>{make_instrument_row("rb2643")}});
    // 交易写入者不受影响。
    trade.enqueue(PersistTask{PersistTask::Kind::Order, make_order(643, 1)});
    ASSERT_TRUE(flush_writer(trade, std::chrono::seconds(5)));
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE order_id=643"), 1)
        << "the trade writer must commit while the market writer is stuck";
    EXPECT_FALSE(flush_writer(market, std::chrono::milliseconds(200)))
        << "the stuck market writer must still be uncommitted";

    trade.stop();
    market.stop();
}

/// 损坏重建按库隔离（#643 AC）：交易库损坏只重建交易库，行情库文件与写入者不受影响。
TEST_F(TdPersistWriterTest, CorruptionRebuildIsIsolatedPerDatabase) {
    const std::string garbage = "this is definitely not a sqlite database file";

    // 两个库先各落一行，确认都健康。
    {
        PersistWriter trade(db_path_, "dztd_test", PersistRole::Trade);
        trade.open();
        trade.start_writer();
        trade.enqueue(PersistTask{PersistTask::Kind::Order, make_order(1, 1)});
        ASSERT_TRUE(flush_writer(trade, std::chrono::seconds(5)));
        trade.stop();

        PersistWriter market(market_db_path_, "dztd_test", PersistRole::Market);
        market.open();
        market.start_writer();
        market.enqueue(PersistTask{
            .kind = PersistTask::Kind::InstrumentBatch,
            .data = std::vector<marketstore::InstrumentRecord>{make_instrument_row("rb2643")}});
        ASSERT_TRUE(flush_writer(market, std::chrono::seconds(5)));
        market.stop();
    }

    // 只把交易库写坏（WAL 伴生文件先清掉，构造「主文件损坏」）。
    std::filesystem::remove(db_path_ + "-wal");
    std::filesystem::remove(db_path_ + "-shm");
    write_file_bytes(db_path_, garbage);

    // 交易写入者：走建库门面改名重建 + 新库落回数据。
    PersistWriter trade(db_path_, "dztd_test", PersistRole::Trade, fast_policy(),
                        recorder_.callback());
    trade.open();
    trade.start_writer();
    trade.enqueue(PersistTask{PersistTask::Kind::Order, make_order(2, 2)});
    ASSERT_TRUE(flush_writer(trade, std::chrono::seconds(5)));
    trade.stop();
    EXPECT_EQ(files_with_prefix(tmp_dir_, "trade.db.old-").size(), 1u)
        << "the corrupt trade db must be quarantined (per-database rebuild)";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE order_id=2"), 1);

    // 行情库完全不受影响：没有备份副本、旧行还在、写入者照常提交。
    EXPECT_TRUE(files_with_prefix(tmp_dir_, "market.db.old-").empty())
        << "rebuilding trade.db must never touch market.db";
    PersistWriter market(market_db_path_, "dztd_test", PersistRole::Market, fast_policy(),
                         recorder_.callback());
    market.open();
    market.start_writer();
    market.enqueue(PersistTask{
        .kind = PersistTask::Kind::InstrumentBatch,
        .data = std::vector<marketstore::InstrumentRecord>{make_instrument_row("rb2644")}});
    ASSERT_TRUE(flush_writer(market, std::chrono::seconds(5)));
    market.stop();
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), 2)
        << "the market rows written before the trade-db rebuild must survive";
}

}  // namespace
}  // namespace dztrader::ctp
