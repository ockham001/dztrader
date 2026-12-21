#include "strategy_io_writer.h"

#include <spdlog/spdlog.h>
#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <exception>
#include <limits>
#include <string>
#include <utility>

namespace dztrader::master {

namespace {

bool exec_sql(sqlite3* db, const char* sql, std::string& error) {
    char* message = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &message) != SQLITE_OK) {
        error = message != nullptr ? message : sqlite3_errmsg(db);
        sqlite3_free(message);
        return false;
    }
    return true;
}

}  // namespace

StrategyIoWriter::StrategyIoWriter(std::filesystem::path db_path,
                                   std::size_t queue_capacity,
                                   std::chrono::milliseconds log_interval,
                                   std::size_t batch_size,
                                   StrategyIoBatchCommit batch_commit,
                                   StrategyIoClock clock)
    : db_path_(std::move(db_path)),
      queue_capacity_(queue_capacity > 0 ? queue_capacity : kDefaultQueueCapacity),
      log_interval_(log_interval),
      batch_size_(batch_size > 0 ? batch_size : kDefaultBatchSize),
      batch_commit_(std::move(batch_commit)),
      clock_(clock ? std::move(clock)
                   : StrategyIoClock([] { return std::chrono::steady_clock::now(); })) {
    thread_ = std::thread([this]() { writer_loop(); });
}

StrategyIoWriter::~StrategyIoWriter() { stop(); }

void StrategyIoWriter::enqueue(platform::StrategyIoRecord record) {
    bool should_warn = false;
    std::uint64_t dropped_total = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!accepting_) {
            return;
        }
        if (queue_.size() >= queue_capacity_) {
            queue_.pop_front();
            ++dropped_count_;
            const auto now = clock_();
            if (!has_drop_warn_ || now - last_drop_warn_ >= log_interval_) {
                last_drop_warn_ = now;
                has_drop_warn_ = true;
                ++drop_warn_count_;
                should_warn = true;
                dropped_total = dropped_count_;
            }
        }
        queue_.push_back(std::move(record));
    }
    cv_.notify_one();
    if (should_warn) {
        log_drop_warning(dropped_total);
    }
}

void StrategyIoWriter::request_cleanup(const platform::StrategyConsoleConfig& config) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!accepting_ || flush_called_ || stop_called_) {
            return;  // 已进入停机/排空：忽略维护命令
        }
        pending_cleanup_ = config;  // 单槽，最新配置覆盖
    }
    cv_.notify_all();
}

void StrategyIoWriter::log_drop_warning(std::uint64_t dropped_total) {
    SPDLOG_WARN("strategy io queue overflow, dropped oldest | dropped_total={} capacity={}",
                dropped_total, queue_capacity_);
}

void StrategyIoWriter::record_write_failure(const std::string& error) {
    bool should_log = false;
    std::uint64_t total_failed = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++write_error_count_;
        total_failed = write_error_count_;
        const auto now = clock_();
        if (!has_write_error_log_ || now - last_write_error_log_ >= log_interval_) {
            last_write_error_log_ = now;
            has_write_error_log_ = true;
            ++write_error_log_count_;
            should_log = true;
        }
    }
    if (should_log) {
        SPDLOG_ERROR("strategy io batch write failed | failed_batches={} error=\"{}\"",
                     total_failed, error);
    }
}

bool StrategyIoWriter::ensure_db_open(std::string& error) {
    if (db_ != nullptr) {
        return true;
    }
    sqlite3* db = nullptr;
    const int rc = sqlite3_open_v2(db_path_.string().c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
    if (rc != SQLITE_OK) {
        error = db != nullptr ? sqlite3_errmsg(db) : "sqlite open failed";
        if (db != nullptr) {
            sqlite3_close(db);
        }
        return false;
    }
    if (sqlite3_busy_timeout(db, platform::kStrategyWriteBusyTimeoutMs) != SQLITE_OK) {
        error = sqlite3_errmsg(db);
        sqlite3_close(db);
        return false;
    }
    db_ = db;
    return true;
}

void StrategyIoWriter::close_db() noexcept {
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

bool StrategyIoWriter::commit_batch(const std::vector<platform::StrategyIoRecord>& batch,
                                    std::string& error) {
    if (batch.empty()) {
        return true;
    }
    if (batch_commit_) {
        return batch_commit_(batch);
    }
    if (!ensure_db_open(error)) {
        return false;
    }

    auto rollback = [this]() {
        std::string ignored;
        (void)exec_sql(db_, "ROLLBACK", ignored);
    };

    if (!exec_sql(db_, "BEGIN IMMEDIATE", error)) {
        return false;
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, platform::kStrategyIoInsertSql, -1, &stmt, nullptr) != SQLITE_OK) {
        error = sqlite3_errmsg(db_);
        sqlite3_finalize(stmt);
        rollback();
        return false;
    }

    const int max_int = (std::numeric_limits<int>::max)();
    bool ok = true;
    for (const auto& record : batch) {
        if (record.strategy_id.size() > static_cast<std::size_t>(max_int) ||
            record.direction.size() > static_cast<std::size_t>(max_int) ||
            record.content.size() > static_cast<std::size_t>(max_int)) {
            error = "record content exceeds sqlite bind limit";
            ok = false;
            break;
        }
        int bind_rc =
            sqlite3_bind_text(stmt, 1, record.strategy_id.data(),
                              static_cast<int>(record.strategy_id.size()), SQLITE_TRANSIENT);
        if (bind_rc == SQLITE_OK) {
            bind_rc =
                sqlite3_bind_text(stmt, 2, record.direction.data(),
                                  static_cast<int>(record.direction.size()), SQLITE_TRANSIENT);
        }
        if (bind_rc == SQLITE_OK) {
            bind_rc = sqlite3_bind_int64(stmt, 3, record.ts);
        }
        if (bind_rc == SQLITE_OK) {
            bind_rc = sqlite3_bind_text(stmt, 4, record.content.data(),
                                        static_cast<int>(record.content.size()), SQLITE_TRANSIENT);
        }
        if (bind_rc != SQLITE_OK) {
            error = sqlite3_errmsg(db_);
            ok = false;
            break;
        }
        const int step_rc = sqlite3_step(stmt);
        if (step_rc != SQLITE_DONE) {
            error = sqlite3_errmsg(db_);
            ok = false;
            break;
        }
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
    }
    sqlite3_finalize(stmt);
    if (!ok) {
        rollback();
        return false;
    }
    if (!exec_sql(db_, "COMMIT", error)) {
        rollback();
        return false;
    }
    return true;
}

void StrategyIoWriter::run_cleanup(const platform::StrategyConsoleConfig& config) {
    platform::StrategyIoCleanupStats stats;
    try {
        std::string error;
        if (!ensure_db_open(error)) {
            stats.error = error.empty() ? "strategy db open failed" : error;
        } else {
            platform::StrategyIoCleanupOptions options;
            options.should_abort = [this]() {
                return cleanup_abort_.load(std::memory_order_acquire);
            };
            const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::system_clock::now().time_since_epoch())
                                       .count();
            stats = platform::cleanup_strategy_io(db_, config, now_ms, options);
        }
    } catch (const std::exception& e) {
        stats.error = e.what();
    } catch (...) {
        stats.error = "unknown exception";
    }
    std::uint64_t run = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++cleanup_run_count_;
        run = cleanup_run_count_;
        last_cleanup_stats_ = stats;
        cleanup_in_flight_ = false;
    }
    if (!stats.error.empty()) {
        SPDLOG_ERROR(
            "strategy io cleanup failed | run={} deleted_age={} deleted_per_strategy={} "
            "deleted_total={} error=\"{}\"",
            run, stats.deleted_age, stats.deleted_per_strategy, stats.deleted_total, stats.error);
    } else {
        SPDLOG_INFO(
            "strategy io cleanup completed | run={} deleted_age={} deleted_per_strategy={} "
            "deleted_total={} vacuum_attempted={} vacuum_performed={} vacuum_busy={} "
            "checkpoint_performed={} checkpoint_busy={} aborted={}",
            run, stats.deleted_age, stats.deleted_per_strategy, stats.deleted_total,
            stats.vacuum_attempted, stats.vacuum_performed, stats.vacuum_busy,
            stats.checkpoint_performed, stats.checkpoint_busy, stats.aborted);
    }
    cv_.notify_all();
}

void StrategyIoWriter::writer_loop() {
    for (;;) {
        std::vector<platform::StrategyIoRecord> batch;
        std::optional<platform::StrategyConsoleConfig> cleanup_config;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this]() {
                return !queue_.empty() || pending_cleanup_.has_value() || stop_requested_ ||
                       abort_requested_;
            });
            if (abort_requested_) {
                queue_.clear();
                pending_cleanup_.reset();
                break;
            }
            if (!queue_.empty()) {
                // 写优先：先落已入队记录，再执行清理（避免清理先于先入队数据）
                const std::size_t take = std::min(queue_.size(), batch_size_);
                batch.reserve(take);
                for (std::size_t index = 0; index < take; ++index) {
                    batch.push_back(std::move(queue_.front()));
                    queue_.pop_front();
                }
                batch_in_flight_ = true;
            } else if (pending_cleanup_.has_value() && !stop_requested_) {
                cleanup_config = pending_cleanup_;
                pending_cleanup_.reset();
                cleanup_abort_.store(false, std::memory_order_release);
                cleanup_in_flight_ = true;
            } else {
                // stop_requested_ 且队列已排空 / 无待执行清理：正常退出
                pending_cleanup_.reset();
                break;
            }
        }

        if (batch.empty()) {
            if (cleanup_config.has_value()) {
                run_cleanup(*cleanup_config);
            }
            continue;
        }

        std::string error;
        bool ok = false;
        try {
            ok = commit_batch(batch, error);
        } catch (const std::exception& e) {
            error = e.what();
        } catch (...) {
            error = "unknown exception";
        }
        if (ok) {
            std::lock_guard<std::mutex> lock(mutex_);
            written_count_ += static_cast<std::uint64_t>(batch.size());
            batch_in_flight_ = false;
            if (abort_requested_) {
                queue_.clear();
            }
        } else {
            record_write_failure(error);
            std::lock_guard<std::mutex> lock(mutex_);
            batch_in_flight_ = false;
            if (abort_requested_) {
                queue_.clear();
            }
        }
        cv_.notify_all();
    }

    close_db();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        exited_ = true;
    }
    cv_.notify_all();
}

bool StrategyIoWriter::flush(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    const auto drained_pred = [this]() {
        return queue_.empty() && !batch_in_flight_ && !cleanup_in_flight_ &&
               !pending_cleanup_.has_value();
    };
    if (flush_called_) {
        const bool drained = drained_pred() || cv_.wait_for(lock, timeout, drained_pred);
        return !flush_failed_ && drained;
    }

    flush_called_ = true;
    accepting_ = false;
    cleanup_abort_.store(true, std::memory_order_release);
    pending_cleanup_.reset();
    cv_.notify_all();

    const bool drained = drained_pred() || cv_.wait_for(lock, timeout, drained_pred);
    if (!drained) {
        // 超时：让写线程中止剩余队列；在途提交结束后线程自行退出/关库（stop/析构 join）。
        abort_requested_ = true;
        flush_failed_ = true;
        queue_.clear();
        pending_cleanup_.reset();
        cv_.notify_all();
        return false;
    }
    return true;
}

void StrategyIoWriter::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        accepting_ = false;
        stop_requested_ = true;
        stop_called_ = true;
        cleanup_abort_.store(true, std::memory_order_release);
        pending_cleanup_.reset();
        if (flush_failed_) {
            abort_requested_ = true;
        }
    }
    cv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

bool StrategyIoWriter::flush_and_stop(std::chrono::milliseconds timeout) {
    const bool drained = flush(timeout);
    if (!drained) {
        // 保留既有超时语义：本次调用不 join 在途提交（线程在提交结束后自行退出），
        // 重复调用/析构再 join；同时请求写线程在清空队列后退出。
        std::unique_lock<std::mutex> lock(mutex_);
        stop_called_ = true;
        stop_requested_ = true;
        accepting_ = false;
        cleanup_abort_.store(true, std::memory_order_release);
        pending_cleanup_.reset();
        if (flush_failed_) {
            abort_requested_ = true;
        }
        const bool exited = exited_;
        if (exited && thread_.joinable()) {
            lock.unlock();
            thread_.join();
        }
        return false;
    }
    stop();
    return !flush_failed_;
}

std::uint64_t StrategyIoWriter::cleanup_run_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cleanup_run_count_;
}

platform::StrategyIoCleanupStats StrategyIoWriter::last_cleanup_stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_cleanup_stats_;
}

bool StrategyIoWriter::cleanup_in_flight() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cleanup_in_flight_;
}

bool StrategyIoWriter::flush_requested() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return flush_called_ || stop_called_;
}

bool StrategyIoWriter::stopped() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stop_called_ && exited_;
}

std::uint64_t StrategyIoWriter::dropped_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return dropped_count_;
}

std::uint64_t StrategyIoWriter::drop_warn_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return drop_warn_count_;
}

std::uint64_t StrategyIoWriter::write_error_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return write_error_count_;
}

std::uint64_t StrategyIoWriter::write_error_log_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return write_error_log_count_;
}

std::uint64_t StrategyIoWriter::written_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return written_count_;
}

std::size_t StrategyIoWriter::queue_size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

}  // namespace dztrader::master
