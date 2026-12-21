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

StrategyIoWriter::~StrategyIoWriter() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        accepting_ = false;
        stop_requested_ = true;
        if (flush_failed_) {
            abort_requested_ = true;
        }
    }
    cv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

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

void StrategyIoWriter::writer_loop() {
    for (;;) {
        std::vector<platform::StrategyIoRecord> batch;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock,
                     [this]() { return !queue_.empty() || stop_requested_ || abort_requested_; });
            if (abort_requested_) {
                queue_.clear();
                break;
            }
            if (queue_.empty()) {
                // stop_requested_ 且队列已排空：正常退出
                break;
            }
            const std::size_t take = std::min(queue_.size(), batch_size_);
            batch.reserve(take);
            for (std::size_t index = 0; index < take; ++index) {
                batch.push_back(std::move(queue_.front()));
                queue_.pop_front();
            }
            batch_in_flight_ = true;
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

bool StrategyIoWriter::flush_and_stop(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (stop_called_) {
        // 重复调用（幂等）：等待写线程退出后 join，返回首次调用的排空结果。
        const bool done = exited_ || cv_.wait_for(lock, timeout, [this]() { return exited_; });
        if (done && thread_.joinable()) {
            lock.unlock();
            thread_.join();
        }
        return !flush_failed_;
    }

    stop_called_ = true;
    accepting_ = false;
    stop_requested_ = true;
    cv_.notify_all();

    const bool drained =
        cv_.wait_for(lock, timeout, [this]() { return queue_.empty() && !batch_in_flight_; });
    if (!drained) {
        // 超时：让写线程中止剩余队列；在途提交结束后线程自行退出/关库（析构会 join）。
        abort_requested_ = true;
        flush_failed_ = true;
        queue_.clear();
        cv_.notify_all();
        if (exited_ && thread_.joinable()) {
            lock.unlock();
            thread_.join();
        }
        return false;
    }

    lock.unlock();
    if (thread_.joinable()) {
        thread_.join();
    }
    return true;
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
