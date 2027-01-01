#ifndef DZTRADER_CTP_TESTS_TD_SCENARIO_FIXTURE_H_
#define DZTRADER_CTP_TESTS_TD_SCENARIO_FIXTURE_H_

// AccountSession 协议场景测试（登录链 / 查询通道 #909、报单回报 / 会话生命周期 #910）的共享夹具。
//
// 提供「临时库 + 真 PersistWriter 双写入者 + SHM 通道 + 虚拟时钟 + TestHarness/测试后端/泵」
// 的最小完整装配，以及 SQLite / SHM / 通知 / flush 的只读断言助手。
//
// 为什么单独成头（unit-test-standard §5.2/§5.4）：`td_login_chain_test` /
// `td_query_channel_test` / `td_order_report_test` / `td_session_lifecycle_test` 都需要同一份
// 完整会话装配与断言助手；复制多份会在写入者路径 / SHM 通道 / 通知捕获 / flush 屏障等约定
// 变化时各自漂移。既有
// `td_position_lifecycle_test` 的内联夹具保持原样（不迁移，避免改动那份 256KB 既有文件）。
//
// 边界：只做装配与断言助手，不含具体业务用例；不读 AccountSession 私有成员，全部断言走
// 公开可观察面（请求记录、SHM 帧、SQLite、通知、状态机）。

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <dztrader/core/timer_queue.h>
#include <dztrader/date_time/date.h>
#include <dztrader/shm/common.h>
#include <dztrader/shm/named_semaphore.h>
#include <dztrader/shm/order_id_meta.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>

#include "fake_ctp/fake_ctp_backend.h"
#include "persist_writers_fixture.h"
#include "shm_frame_reader.h"
#include "td/td_account_session.h"
#include "td_test_harness.h"
#include "test_temp_dir.h"
#include "test_util.h"

namespace dztrader::ctp::test {

/// 登录链 / 查询通道 / 报单回报 / 会话生命周期场景用例的共享夹具。
class TdScenarioFixture : public ::testing::Test {
protected:
    /// 会话推给 UI 的通知（notify 回调捕获）。
    struct Notification {
        dztrader::NotifyLevel level = dztrader::NotifyLevel::Info;
        std::string message;
        bool popup = false;
    };

    static constexpr int32_t kDay = 20735;  ///< 20261009
    static constexpr const char* kTradingDayText = "20261009";

    std::filesystem::path dir_;
    std::string db_path_;
    std::string channel_name_;
    std::filesystem::path shm_dir_;

    std::unique_ptr<shm::NamedSemaphore> sem_;
    /// 帧读取器：Reader::create 从创建时刻的写位置开始读，必须在首个写帧动作之前建好。
    std::optional<shm::Reader> reader_;
    std::unique_ptr<shm::MultiWriter> writer_;
    std::unique_ptr<shm::OrderIdMeta> order_id_meta_;
    TwoPersistWriters writers_;
    dztrader::core::TimerQueue timer_queue_;
    TdMpmcQueuePtr queue_;
    /// 登录日装载（load_trading_day_baseline）要读交易库（ADR 0045 决策 5）。
    std::unique_ptr<SQLite::Database> read_db_;

    std::vector<Notification> notifications_;
    std::vector<dztrader::AccountState> pushed_account_states_;

    /// 会话 + 假 CTP API / 测试后端 + 虚拟时钟装配（#906 / #908 / #909）。
    std::unique_ptr<TestHarness> harness_;
    AccountSession* session_ = nullptr;

    FakeCtpBackend& backend() { return harness_->backend(); }
    const FakeCtpBackend& backend() const { return harness_->backend(); }

    /// 构造一个会话装配（多会话用例各建独立实例；每实例独立后端与虚拟时钟）。
    /// 默认 notify / 账户三态捕获写进共享的 notifications_ / pushed_account_states_；
    /// 多会话隔离用例可传入自有向量，避免两个会话的通知混在同一列表。
    std::unique_ptr<TestHarness> make_harness(
        const std::string& account_id = "acc1",
        std::vector<Notification>* notifications = nullptr,
        std::vector<dztrader::AccountState>* pushed_account_states = nullptr) {
        auto* target_notifications = notifications != nullptr ? notifications : &notifications_;
        auto* target_states =
            pushed_account_states != nullptr ? pushed_account_states : &pushed_account_states_;
        auto harness = std::make_unique<TestHarness>(
            account_id, *order_id_meta_, *writer_, writers_.writers(), queue_, timer_queue_,
            [target_states](dztrader::AccountState state) { target_states->push_back(state); },
            /*seq_allocator=*/nullptr,
            [target_notifications](dztrader::NotifyLevel level, const std::string& message,
                                   bool popup) {
                target_notifications->push_back(Notification{level, message, popup});
            });
        harness->session().set_read_db_provider(
            [this]() -> SQLite::Database* { return read_db_.get(); });
        return harness;
    }

    void SetUp() override {
        ASSERT_EQ(kDay, day(2026, 10, 9)) << "kDay constant drifted from 2026-10-09";
        ASSERT_EQ(dztrader::Date{kDay}.to_string("%Y%m%d"), std::string(kTradingDayText))
            << "kTradingDayText drifted from kDay";
        dir_ = dztrader::test::unique_temp_dir("dz_td_scenario_test");
        std::filesystem::create_directories(dir_);

        channel_name_ = dztrader::shm::test::unique_channel_name("dz_td_scenario");
        shm_dir_ = dir_ / "shm";
        std::filesystem::create_directories(shm_dir_);
        const shm::ChannelConfig cfg{.channel_name = channel_name_,
                                     .shm_dir = shm_dir_,
                                     .meta_file_size = 4 * 1024 * 1024,
                                     .page_size = 1 * 1024 * 1024,
                                     .lock_memory = false,
                                     .prefetch_memory = false};
        auto meta = std::make_shared<shm::ChannelMeta>(shm::ChannelMeta::open_or_create(cfg));
        writer_ = std::make_unique<shm::MultiWriter>(shm::MultiWriter::create(meta, "td_scenario"));
        order_id_meta_ = std::make_unique<shm::OrderIdMeta>(
            shm::OrderIdMeta::open_or_create("dz_order_id_scenario_test", shm_dir_));
        sem_ = std::make_unique<shm::NamedSemaphore>(channel_name_ + "_sem");
        queue_ = std::make_shared<TdMpmcQueue>(sem_.get(), 1024);

        writers_.start(dir_);
        db_path_ = writers_.trade_db_path();
        read_db_ = std::make_unique<SQLite::Database>(db_path_, SQLite::OPEN_READONLY);
        read_db_->exec("PRAGMA busy_timeout=5000");

        harness_ = make_harness();
        ASSERT_NE(harness_->fake_api(), nullptr)
            << "TestHarness must hold the fake CTP API created by the constructor factory";
        session_ = &harness_->session();
        // 交易日固定，避免断言随真实当天漂移。
        session_->set_trading_day(kDay);
        // 帧读取器必须在任何写帧动作之前创建（见成员注释）。
        reader_.emplace(
            shm::Reader::create(channel_name_, shm_dir_, channel_name_ + ".scenario_reader"));
    }

    void TearDown() override {
        session_ = nullptr;
        harness_.reset();  // 先触发会话析构（disconnect → api_->Release()），再停 writers
        reader_.reset();
        read_db_.reset();
        writers_.stop();
        queue_.reset();
        sem_.reset();
        order_id_meta_.reset();
        writer_.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
        dztrader::shm::test::cleanup_channel(channel_name_, shm_dir_);
    }

    /// 销毁当前会话并重建一个（重连 / 恢复路径用例）；调用方随后按需设交易日。
    void reset_session() {
        session_ = nullptr;
        harness_.reset();
        harness_ = make_harness();
        session_ = &harness_->session();
        session_->set_trading_day(kDay);
    }

    static int32_t day(int y, int m, int d) {
        return dztrader::Date::from_year_month_day(y, m, d).days_since_epoch();
    }

    // === 泵 / 虚拟时钟 ===

    void advance_clock(int64_t ms) { harness_->advance_clock(std::chrono::milliseconds(ms)); }

    bool pump_one() { return harness_->pump_one(); }

    std::size_t pump_all(int max_steps = 4096) { return harness_->pump_all(max_steps); }

    template <typename Predicate>
    bool pump_until(Predicate&& predicate, int max_steps = 1024) {
        return harness_->pump_until(std::forward<Predicate>(predicate), max_steps);
    }

    /// 从 Connected 走生产 `req_authenticate()`（认证超时定时器随之武装）。
    void begin_login_from_connected() {
        session_->advance_login_chain_for_test(TdState::Connected);
        ASSERT_EQ(session_->state(), TdState::Connected);
        session_->request_authenticate_for_test();
        ASSERT_EQ(session_->state(), TdState::Authenticating);
    }

    /// 泵推进直到会话进入 `target` 状态（断言失败时打印实际状态码）。
    void pump_until_state(TdState target) {
        ASSERT_TRUE(pump_until([this, target] { return session_->state() == target; }))
            << "expected state " << static_cast<int>(target) << " but got "
            << static_cast<int>(session_->state());
    }

    /// 泵推进直到会话 Ready（默认 happy path 登录链）。
    bool pump_to_ready() {
        return pump_until([this] { return session_->is_ready(); });
    }

    /// #933：账户进入 Ready 会置脏转账流水首查并排定 lane 唤醒定时器（无轮询）。
    /// 登录链看门狗（10s / 60s / 5min）在 Ready 时必须全部撤掉：`pending_count() == 1`
    /// 证明队列里只余这一个 lane 唤醒、无残留看门狗；其下次超时必 <= QueryPacer 默认
    /// 最小发送间隔 1100ms（0 延迟或等 pacer 间隔）。
    void expect_ready_transfer_serial_wake_armed() {
        EXPECT_FALSE(timer_queue_.empty())
            << "Ready flip must arm the transfer serial first-query wake";
        EXPECT_EQ(timer_queue_.pending_count(), 1u)
            << "only the transfer serial lane wake may remain after Ready "
               "(all login-chain watchdogs must be cleared)";
        if (!timer_queue_.empty()) {
            EXPECT_LE(timer_queue_.next_timeout(), std::chrono::milliseconds(1100))
                << "only the transfer serial lane wake may remain after Ready";
        }
    }

    // === 持久化 / 断言 ===

    /// 等两个 persist 队列都排空且末批已提交（确定性同步点，不用 sleep）。
    void flush_persist() {
        const uint64_t trade_token = writers_.trade().enqueue_flush_signal();
        ASSERT_TRUE(writers_.trade().wait_flush(trade_token, std::chrono::seconds(5)));
        const uint64_t market_token = writers_.market().enqueue_flush_signal();
        ASSERT_TRUE(writers_.market().wait_flush(market_token, std::chrono::seconds(5)));
    }

    int64_t scalar_int(const std::string& sql) {
        SQLite::Database db(db_path_, SQLite::OPEN_READONLY);
        db.exec("PRAGMA busy_timeout=5000");
        SQLite::Statement q(db, sql);
        if (q.executeStep()) {
            return q.getColumn(0).getInt64();
        }
        return 0;
    }

    std::string scalar_text(const std::string& sql) {
        SQLite::Database db(db_path_, SQLite::OPEN_READONLY);
        db.exec("PRAGMA busy_timeout=5000");
        SQLite::Statement q(db, sql);
        if (q.executeStep()) {
            return q.getColumn(0).getString();
        }
        return {};
    }

    double scalar_double(const std::string& sql) {
        SQLite::Database db(db_path_, SQLite::OPEN_READONLY);
        db.exec("PRAGMA busy_timeout=5000");
        SQLite::Statement q(db, sql);
        if (q.executeStep()) {
            return q.getColumn(0).getDouble();
        }
        return 0.0;
    }

    int64_t scalar_market_int(const std::string& sql) {
        SQLite::Database db(writers_.market_db_path(), SQLite::OPEN_READONLY);
        db.exec("PRAGMA busy_timeout=5000");
        SQLite::Statement q(db, sql);
        if (q.executeStep()) {
            return q.getColumn(0).getInt64();
        }
        return 0;
    }

    /// 驱动生产 `flush_pending_order_reports()`（订单聚合行的推帧/落库收口点，
    /// 生产由 TdApi 每批事件之后调用；测试端显式调用）再等两写入者 flush 完成。
    void flush_order_reports(AccountSession& session) {
        session.flush_pending_order_reports_for_test();
        flush_persist();
    }

    /// 驱动主会话的 `flush_pending_order_reports()` 再 flush 持久化。
    void flush_order_reports() { flush_order_reports(*session_); }

    /// SHM 帧读取（Reader 只前进不回头，一次性读出并分类）。
    struct FrameInstruments {
        std::vector<std::string> positions;
        std::vector<std::string> trades;
        std::vector<std::string> orders;
        std::vector<std::string> funds;
    };

    FrameInstruments read_frame_instruments() {
        const auto frames = dztrader::test::read_frames(*reader_);
        return FrameInstruments{dztrader::test::position_frame_instruments(frames),
                                dztrader::test::trade_frame_instruments(frames),
                                dztrader::test::order_frame_instruments(frames),
                                dztrader::test::trading_account_frame_accounts(frames)};
    }
};

}  // namespace dztrader::ctp::test

#endif  // DZTRADER_CTP_TESTS_TD_SCENARIO_FIXTURE_H_
