/**
 * @file strategy_io_writer_test.cpp
 * @brief 策略 I/O 独立后台写线程与有界队列测试（ADR 0090 决策 4）。
 */
#include "scoped_home.h"
#include "strategy_io_writer.h"
#include "strategy_io_test_support.h"

#include <dztrader/core/path.h>
#include <dztrader/platform/strategy_io.h>

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <atomic>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace dztrader::master {
namespace {

using platform::StrategyIoAvailability;
using platform::StrategyIoRecord;
using test::BlockingGate;
using test::wait_until;

using namespace std::chrono_literals;

StrategyIoRecord make_record(std::string strategy_id,
                             std::string direction,
                             int64_t ts,
                             std::string content) {
    StrategyIoRecord record;
    record.strategy_id = std::move(strategy_id);
    record.direction = std::move(direction);
    record.ts = ts;
    record.content = std::move(content);
    return record;
}

int64_t now_epoch_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void seed_strategy_rows(const std::filesystem::path& path,
                        const std::string& strategy_id,
                        int count,
                        int64_t base_ts,
                        const std::string& content_prefix) {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(path.string().c_str(), &db, SQLITE_OPEN_READWRITE, nullptr),
              SQLITE_OK);
    char* error = nullptr;
    ASSERT_EQ(sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, &error), SQLITE_OK)
        << (error != nullptr ? error : "");
    sqlite3_free(error);
    sqlite3_stmt* stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db,
                                 "INSERT INTO strategy_io(strategy_id,direction,ts,content) "
                                 "VALUES(?,?,?,?)",
                                 -1, &stmt, nullptr),
              SQLITE_OK)
        << sqlite3_errmsg(db);
    for (int index = 0; index < count; ++index) {
        const std::string content = content_prefix + std::to_string(index + 1);
        sqlite3_bind_text(stmt, 1, strategy_id.data(), static_cast<int>(strategy_id.size()),
                          SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, "out", 3, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 3, base_ts + index);
        sqlite3_bind_text(stmt, 4, content.data(), static_cast<int>(content.size()),
                          SQLITE_TRANSIENT);
        ASSERT_EQ(sqlite3_step(stmt), SQLITE_DONE) << sqlite3_errmsg(db);
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
    }
    sqlite3_finalize(stmt);
    ASSERT_EQ(sqlite3_exec(db, "COMMIT", nullptr, nullptr, &error), SQLITE_OK)
        << (error != nullptr ? error : "");
    sqlite3_free(error);
    sqlite3_close(db);
}

class StrategyIoWriterTest : public ::testing::Test {
protected:
    void SetUp() override {
        home_ = std::make_unique<dztrader::test::ScopedHome>("dz_strategy_io_writer_test");
        db_path_ = dztrader::paths::strategy_db();
    }

    void TearDown() override { home_.reset(); }

    std::unique_ptr<dztrader::test::ScopedHome> home_;
    std::filesystem::path db_path_;
};

TEST_F(StrategyIoWriterTest, HookRunsOnIndependentWriterThread) {
    auto gate = std::make_shared<BlockingGate>();
    std::mutex seen_mutex;
    std::vector<StrategyIoRecord> seen;
    StrategyIoWriter writer(
        db_path_, 8, 5s, 4,
        [gate, &seen_mutex, &seen](const std::vector<StrategyIoRecord>& records) {
            gate->wait();
            std::lock_guard<std::mutex> lock(seen_mutex);
            seen.insert(seen.end(), records.begin(), records.end());
            return true;
        });

    writer.enqueue(make_record("stg_a", "out", 11, "hello"));
    ASSERT_TRUE(gate->wait_entered());
    EXPECT_NE(gate->entered_thread(), std::this_thread::get_id());
    EXPECT_EQ(writer.written_count(), 0u);

    gate->release_now();
    ASSERT_TRUE(wait_until([&writer]() { return writer.written_count() == 1; }));
    EXPECT_TRUE(writer.flush_and_stop(5000ms));
    ASSERT_EQ(seen.size(), 1u);
    EXPECT_EQ(seen[0].strategy_id, "stg_a");
    EXPECT_EQ(seen[0].content, "hello");
}

TEST_F(StrategyIoWriterTest, EnqueueReturnsImmediatelyWhileSinkBlocked) {
    auto gate = std::make_shared<BlockingGate>();
    StrategyIoWriter writer(db_path_, 16, 5s, 4, [gate](const std::vector<StrategyIoRecord>&) {
        gate->wait();
        return true;
    });

    writer.enqueue(make_record("stg_a", "out", 1, "gate"));
    ASSERT_TRUE(gate->wait_entered());

    std::atomic<bool> enqueued{false};
    std::thread producer([&writer, &enqueued]() {
        for (int index = 1; index <= 8; ++index) {
            writer.enqueue(make_record("stg_a", "out", index, "r" + std::to_string(index)));
        }
        enqueued.store(true, std::memory_order_release);
    });
    const bool returned_while_sink_blocked =
        wait_until([&enqueued]() { return enqueued.load(std::memory_order_acquire); });
    // 释放闸门前断言：sink 仍阻塞时入队已完成、无丢弃且写线程尚未落库
    EXPECT_EQ(writer.dropped_count(), 0u);
    EXPECT_EQ(writer.written_count(), 0u);
    // 先释放闸门再 join，避免阻塞实现下测试线程永久挂死
    gate->release_now();
    producer.join();
    EXPECT_TRUE(returned_while_sink_blocked);

    EXPECT_TRUE(writer.flush_and_stop(5000ms));
    EXPECT_EQ(writer.written_count(), 9u);
}

TEST_F(StrategyIoWriterTest, OverflowDropsOldestAndKeepsNewest) {
    auto gate = std::make_shared<BlockingGate>();
    std::mutex committed_mutex;
    std::vector<std::string> committed;
    StrategyIoWriter writer(
        db_path_, 3, 5s, 1,
        [gate, &committed_mutex, &committed](const std::vector<StrategyIoRecord>& records) {
            gate->wait();
            std::lock_guard<std::mutex> lock(committed_mutex);
            for (const auto& record : records) {
                committed.push_back(record.content);
            }
            return true;
        });

    writer.enqueue(make_record("stg_a", "out", 0, "gate"));
    ASSERT_TRUE(gate->wait_entered());
    for (int index = 1; index <= 5; ++index) {
        writer.enqueue(make_record("stg_a", "out", index, "r" + std::to_string(index)));
    }
    EXPECT_EQ(writer.dropped_count(), 2u);
    EXPECT_EQ(writer.queue_size(), 3u);
    EXPECT_EQ(writer.queue_capacity(), 3u);

    gate->release_now();
    EXPECT_TRUE(writer.flush_and_stop(5000ms));
    EXPECT_EQ(writer.written_count(), 4u);
    EXPECT_EQ(committed, (std::vector<std::string>{"gate", "r3", "r4", "r5"}));
}

TEST_F(StrategyIoWriterTest, DropWarnIsRateLimited) {
    auto gate = std::make_shared<BlockingGate>();
    auto fake_ms = std::make_shared<std::atomic<int64_t>>(0);
    const auto fake_clock = [fake_ms]() {
        return std::chrono::steady_clock::time_point{} +
               std::chrono::milliseconds(fake_ms->load(std::memory_order_relaxed));
    };
    StrategyIoWriter writer(
        db_path_, 1, 500ms, 1,
        [gate](const std::vector<StrategyIoRecord>&) {
            gate->wait();
            return true;
        },
        fake_clock);

    writer.enqueue(make_record("stg_a", "out", 0, "gate"));
    ASSERT_TRUE(gate->wait_entered());

    writer.enqueue(make_record("stg_a", "out", 1, "r1"));
    writer.enqueue(make_record("stg_a", "out", 2, "r2"));  // 首次溢出：立即 WARN
    writer.enqueue(make_record("stg_a", "out", 3, "r3"));  // 间隔内：不 WARN
    EXPECT_EQ(writer.dropped_count(), 2u);
    EXPECT_EQ(writer.drop_warn_count(), 1u);

    fake_ms->store(600, std::memory_order_relaxed);        // 推进 600ms，越过 500ms 限频间隔
    writer.enqueue(make_record("stg_a", "out", 4, "r4"));  // 再次 WARN
    EXPECT_EQ(writer.dropped_count(), 3u);
    EXPECT_EQ(writer.drop_warn_count(), 2u);

    gate->release_now();
    EXPECT_TRUE(writer.flush_and_stop(5000ms));
}

TEST_F(StrategyIoWriterTest, FlushAndStopDrainsQueuedBatchesInOrder) {
    std::mutex seen_mutex;
    std::vector<StrategyIoRecord> committed;
    std::vector<std::size_t> batch_sizes;
    StrategyIoWriter writer(
        db_path_, 32, 5s, 4,
        [&seen_mutex, &committed, &batch_sizes](const std::vector<StrategyIoRecord>& records) {
            std::lock_guard<std::mutex> lock(seen_mutex);
            batch_sizes.push_back(records.size());
            committed.insert(committed.end(), records.begin(), records.end());
            return true;
        });

    for (int index = 0; index < 10; ++index) {
        writer.enqueue(make_record("stg_a", "out", index, "n" + std::to_string(index)));
    }
    EXPECT_TRUE(writer.flush_and_stop(5000ms));
    EXPECT_EQ(writer.written_count(), 10u);
    // 幂等：再次调用返回同一排空结果且不挂死
    EXPECT_TRUE(writer.flush_and_stop(5000ms));

    ASSERT_EQ(committed.size(), 10u);
    for (int index = 0; index < 10; ++index) {
        EXPECT_EQ(committed[static_cast<std::size_t>(index)].content, "n" + std::to_string(index));
    }
    std::size_t batch_total = 0;
    for (const std::size_t size : batch_sizes) {
        EXPECT_GE(size, 1u);
        EXPECT_LE(size, 4u);
        batch_total += size;
    }
    EXPECT_EQ(batch_total, 10u);
    EXPECT_GE(batch_sizes.size(), 3u);  // 每批最多 4 条：10 条至少 3 批
}

TEST_F(StrategyIoWriterTest, FlushAndStopTimesOutAndAbortsRemaining) {
    auto gate = std::make_shared<BlockingGate>();
    std::mutex seen_mutex;
    std::vector<StrategyIoRecord> seen;
    StrategyIoWriter writer(
        db_path_, 8, 5s, 4,
        [gate, &seen_mutex, &seen](const std::vector<StrategyIoRecord>& records) {
            gate->wait();
            std::lock_guard<std::mutex> lock(seen_mutex);
            seen.insert(seen.end(), records.begin(), records.end());
            return true;
        });

    writer.enqueue(make_record("stg_a", "out", 1, "r1"));
    ASSERT_TRUE(gate->wait_entered());
    writer.enqueue(make_record("stg_a", "out", 2, "r2"));

    EXPECT_FALSE(writer.flush_and_stop(50ms));

    gate->release_now();
    // 第二次调用等待写线程退出并 join，返回首次调用记录的失败结果
    EXPECT_FALSE(writer.flush_and_stop(5000ms));
    EXPECT_EQ(writer.written_count(), 1u);
    EXPECT_EQ(writer.queue_size(), 0u);
    EXPECT_EQ(seen.size(), 1u);  // 超时后剩余的 r2 被中止丢弃
}

TEST_F(StrategyIoWriterTest, CommitFailureIsRateLimitedAndDoesNotCrash) {
    auto gate = std::make_shared<BlockingGate>();
    auto fake_ms = std::make_shared<std::atomic<int64_t>>(0);
    const auto fake_clock = [fake_ms]() {
        return std::chrono::steady_clock::time_point{} +
               std::chrono::milliseconds(fake_ms->load(std::memory_order_relaxed));
    };
    std::mutex hook_mutex;
    int call_index = 0;
    StrategyIoWriter writer(
        db_path_, 8, 500ms, 1,
        [gate, &hook_mutex, &call_index](const std::vector<StrategyIoRecord>&) {
            int current = 0;
            {
                std::lock_guard<std::mutex> lock(hook_mutex);
                current = ++call_index;
            }
            if (current == 1) {
                gate->wait();
            }
            return false;
        },
        fake_clock);

    writer.enqueue(make_record("stg_a", "out", 1, "bad1"));
    ASSERT_TRUE(gate->wait_entered());
    writer.enqueue(make_record("stg_a", "out", 2, "bad2"));
    gate->release_now();
    ASSERT_TRUE(wait_until([&writer]() { return writer.write_error_count() == 2; }));
    EXPECT_EQ(writer.write_error_log_count(), 1u);  // 间隔内第二次失败不再记 ERROR
    EXPECT_EQ(writer.written_count(), 0u);

    fake_ms->store(600, std::memory_order_relaxed);
    writer.enqueue(make_record("stg_a", "out", 3, "bad3"));
    ASSERT_TRUE(wait_until([&writer]() { return writer.write_error_count() == 3; }));
    EXPECT_EQ(writer.write_error_log_count(), 2u);
    EXPECT_TRUE(writer.flush_and_stop(5000ms));
    EXPECT_EQ(writer.written_count(), 0u);
}

TEST_F(StrategyIoWriterTest, ConstructorDoesNotOpenOrCreateDb) {
    ASSERT_FALSE(std::filesystem::exists(db_path_));
    {
        StrategyIoWriter writer(db_path_, 8, 5s, 4);
        EXPECT_FALSE(std::filesystem::exists(db_path_));
        EXPECT_TRUE(writer.flush_and_stop(5000ms));
    }
    EXPECT_FALSE(std::filesystem::exists(db_path_));
}

TEST_F(StrategyIoWriterTest, RealSqlitePersistsCompleteRecordsAcrossBatches) {
    ASSERT_EQ(platform::ensure_strategy_db(db_path_).status,
              platform::StrategyDbInitReport::Status::Created);

    StrategyIoWriter writer(db_path_, 16, 5s, 2);
    std::string nul_content = "hello";
    nul_content.push_back('\0');
    nul_content += "world 中文 😀";
    std::string long_content(256 * 1024, 'x');
    long_content.replace(0, 5, "START");
    long_content.replace(long_content.size() - 4, 4, "TAIL");

    writer.enqueue(make_record("stg_alpha", "out", 1700000000123, nul_content));
    writer.enqueue(make_record("stg_beta", "in", 1700000000456, long_content));
    writer.enqueue(make_record("stg_alpha", "in", 1700000000789, "second"));
    ASSERT_TRUE(writer.flush_and_stop(5000ms));
    EXPECT_EQ(writer.written_count(), 3u);
    EXPECT_EQ(writer.write_error_count(), 0u);

    const platform::StrategyIoQueryResult alpha =
        platform::query_strategy_io(db_path_, "stg_alpha", std::nullopt, 10);
    ASSERT_EQ(alpha.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(alpha.items.size(), 2u);
    EXPECT_GT(alpha.items[0].id, alpha.items[1].id);
    EXPECT_EQ(alpha.items[0].direction, "in");
    EXPECT_EQ(alpha.items[0].ts, 1700000000789);
    EXPECT_EQ(alpha.items[0].content, "second");
    EXPECT_EQ(alpha.items[1].direction, "out");
    EXPECT_EQ(alpha.items[1].ts, 1700000000123);
    EXPECT_EQ(alpha.items[1].content.size(), nul_content.size());
    EXPECT_EQ(alpha.items[1].content, nul_content);
    EXPECT_EQ(alpha.items[1].content.find('\0'), 5u);

    const platform::StrategyIoQueryResult beta =
        platform::query_strategy_io(db_path_, "stg_beta", std::nullopt, 10);
    ASSERT_EQ(beta.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(beta.items.size(), 1u);
    EXPECT_EQ(beta.items[0].direction, "in");
    EXPECT_EQ(beta.items[0].ts, 1700000000456);
    EXPECT_EQ(beta.items[0].content.size(), long_content.size());
    EXPECT_EQ(beta.items[0].content, long_content);
}

TEST_F(StrategyIoWriterTest, RealSqliteRollsBackFailedBatchAndRecovers) {
    ASSERT_EQ(platform::ensure_strategy_db(db_path_).status,
              platform::StrategyDbInitReport::Status::Created);

    StrategyIoWriter writer(db_path_, 8, 5s, 4);
    // 非法 direction 触发 CHECK 约束失败：事务 rollback，写线程不崩且继续可用。
    writer.enqueue(make_record("stg_bad", "sideways", 1, "rejected"));
    ASSERT_TRUE(wait_until([&writer]() { return writer.write_error_count() == 1; }));
    EXPECT_EQ(writer.written_count(), 0u);

    const platform::StrategyIoQueryResult after_failure =
        platform::query_strategy_io(db_path_, "stg_bad", std::nullopt, 10);
    ASSERT_EQ(after_failure.availability, StrategyIoAvailability::Ok);
    EXPECT_TRUE(after_failure.items.empty());

    writer.enqueue(make_record("stg_good", "out", 42, "accepted"));
    ASSERT_TRUE(wait_until([&writer]() { return writer.written_count() == 1; }));
    EXPECT_TRUE(writer.flush_and_stop(5000ms));
    EXPECT_EQ(writer.write_error_count(), 1u);

    const platform::StrategyIoQueryResult good =
        platform::query_strategy_io(db_path_, "stg_good", std::nullopt, 10);
    ASSERT_EQ(good.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(good.items.size(), 1u);
    EXPECT_EQ(good.items[0].direction, "out");
    EXPECT_EQ(good.items[0].ts, 42);
    EXPECT_EQ(good.items[0].content, "accepted");
}

// ===== 清理维护任务：单槽最新配置、写线程执行、flush 中止结算 =====

TEST_F(StrategyIoWriterTest, RequestCleanupRunsOnWriterConnectionWithLatestConfig) {
    ASSERT_EQ(platform::ensure_strategy_db(db_path_).status,
              platform::StrategyDbInitReport::Status::Created);
    const int64_t now = now_epoch_ms();
    seed_strategy_rows(db_path_, "stg_a", 5, now - 1000, "a");

    auto gate = std::make_shared<BlockingGate>();
    StrategyIoWriter writer(db_path_, 8, 5s, 1, [gate](const std::vector<StrategyIoRecord>&) {
        gate->wait();
        return true;
    });
    writer.enqueue(make_record("stg_other", "out", now, "other"));
    ASSERT_TRUE(gate->wait_entered());

    platform::StrategyConsoleConfig wide;  // max_rows_per_strategy=5000：不删
    platform::StrategyConsoleConfig narrow;
    narrow.max_rows_per_strategy = 2;  // 5 → 2 删 3 条最旧
    writer.request_cleanup(wide);
    writer.request_cleanup(narrow);  // 单槽最新覆盖
    gate->release_now();

    ASSERT_TRUE(wait_until([&writer]() { return writer.cleanup_run_count() == 1; }));
    const platform::StrategyIoCleanupStats stats = writer.last_cleanup_stats();
    EXPECT_EQ(stats.error, "");
    EXPECT_FALSE(stats.aborted);
    EXPECT_EQ(stats.deleted_age, 0);
    EXPECT_EQ(stats.deleted_per_strategy, 3);
    EXPECT_EQ(stats.deleted_total, 0);

    const platform::StrategyIoQueryResult remaining =
        platform::query_strategy_io(db_path_, "stg_a", std::nullopt, 10);
    ASSERT_EQ(remaining.availability, platform::StrategyIoAvailability::Ok);
    ASSERT_EQ(remaining.items.size(), 2u);
    EXPECT_EQ(remaining.items[0].content, "a5");
    EXPECT_EQ(remaining.items[1].content, "a4");
    EXPECT_TRUE(writer.flush_and_stop(5000ms));
}

TEST_F(StrategyIoWriterTest, FlushSignalsInFlightCleanupToAbortAndWaits) {
    ASSERT_EQ(platform::ensure_strategy_db(db_path_).status,
              platform::StrategyDbInitReport::Status::Created);
    const int64_t now = now_epoch_ms();
    seed_strategy_rows(db_path_, "stg_old", 1000, now - 2 * 86400000LL, "o");

    // 外部连接持写锁：清理首批 BEGIN IMMEDIATE 阻塞，稳定处于 in-flight 等待态
    sqlite3* blocker = nullptr;
    ASSERT_EQ(sqlite3_open_v2(db_path_.string().c_str(), &blocker, SQLITE_OPEN_READWRITE, nullptr),
              SQLITE_OK);
    char* error = nullptr;
    ASSERT_EQ(sqlite3_exec(blocker, "BEGIN IMMEDIATE", nullptr, nullptr, &error), SQLITE_OK)
        << (error != nullptr ? error : "");
    sqlite3_free(error);

    StrategyIoWriter writer(db_path_);
    platform::StrategyConsoleConfig config;
    config.max_age_days = 1;
    writer.request_cleanup(config);
    // 等写线程取走命令、重置 abort 标志并阻塞在 SQLite 写锁上（可观测状态，不 sleep 固定时长）
    ASSERT_TRUE(wait_until([&writer]() { return writer.cleanup_in_flight(); }));

    std::atomic<bool> flushed{false};
    std::thread flusher([&writer, &flushed]() { flushed.store(writer.flush(5000ms)); });
    // flush 在同一临界区置 flush_called_ 与 cleanup_abort_；观察到后释放写锁
    const bool flush_started = wait_until([&writer]() { return writer.flush_requested(); });
    ASSERT_EQ(sqlite3_exec(blocker, "ROLLBACK", nullptr, nullptr, &error), SQLITE_OK)
        << (error != nullptr ? error : "");
    sqlite3_free(error);
    sqlite3_close(blocker);
    flusher.join();
    EXPECT_TRUE(flush_started);
    EXPECT_TRUE(flushed.load());

    ASSERT_TRUE(wait_until([&writer]() { return writer.cleanup_run_count() == 1; }));
    const platform::StrategyIoCleanupStats stats = writer.last_cleanup_stats();
    EXPECT_TRUE(stats.aborted);
    EXPECT_EQ(stats.error, "");
    EXPECT_EQ(stats.deleted_age, 256);  // 首批提交后批间中止
    EXPECT_EQ(writer.cleanup_run_count(), 1u);
    writer.stop();

    const platform::StrategyIoQueryResult remaining =
        platform::query_strategy_io(db_path_, "stg_old", std::nullopt, 10);
    ASSERT_EQ(remaining.availability, platform::StrategyIoAvailability::Ok);
    EXPECT_EQ(remaining.items.size(), 10u);  // 查询 limit=10，实际剩余 744 行
    sqlite3* verify = nullptr;
    ASSERT_EQ(sqlite3_open_v2(db_path_.string().c_str(), &verify, SQLITE_OPEN_READONLY, nullptr),
              SQLITE_OK);
    sqlite3_stmt* stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(verify, "SELECT COUNT(*) FROM strategy_io", -1, &stmt, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(stmt, 0), 744);
    sqlite3_finalize(stmt);
    sqlite3_close(verify);
}

TEST_F(StrategyIoWriterTest, FlushDropsPendingCleanupWithoutRunningIt) {
    ASSERT_EQ(platform::ensure_strategy_db(db_path_).status,
              platform::StrategyDbInitReport::Status::Created);
    auto gate = std::make_shared<BlockingGate>();
    StrategyIoWriter writer(db_path_, 8, 5s, 1, [gate](const std::vector<StrategyIoRecord>&) {
        gate->wait();
        return true;
    });
    writer.enqueue(make_record("stg_a", "out", 1, "blocker"));
    ASSERT_TRUE(gate->wait_entered());
    writer.request_cleanup(platform::StrategyConsoleConfig{});
    EXPECT_FALSE(writer.flush(50ms));  // 在途批阻塞 → 超时；未开始的清理请求被丢弃

    gate->release_now();
    writer.stop();
    EXPECT_EQ(writer.cleanup_run_count(), 0u);
    EXPECT_EQ(writer.written_count(), 1u);
}

TEST_F(StrategyIoWriterTest, RequestCleanupOnMissingDbRecordsErrorWithoutCrash) {
    ASSERT_FALSE(std::filesystem::exists(db_path_));
    StrategyIoWriter writer(db_path_);
    writer.request_cleanup(platform::StrategyConsoleConfig{});
    ASSERT_TRUE(wait_until([&writer]() { return writer.cleanup_run_count() == 1; }));
    const platform::StrategyIoCleanupStats stats = writer.last_cleanup_stats();
    EXPECT_FALSE(stats.error.empty());
    EXPECT_TRUE(writer.flush_and_stop(5000ms));
    EXPECT_FALSE(std::filesystem::exists(db_path_));
}

}  // namespace
}  // namespace dztrader::master
