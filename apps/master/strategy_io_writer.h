/**
 * @file strategy_io_writer.h
 * @brief 策略 I/O 独立后台写线程 + 有界队列（ADR 0090 决策 4 / 契约 strategy）。
 *
 * - `enqueue()` 只做纯内存入队（mutex + deque），绝不执行 SQLite、不阻塞调用方
 *   （io_context 线程只调它）；队列容量固定，溢出丢最旧、累计计数并限频 WARN。
 * - 独立后台写线程消费队列、自己打开 SQLite 写连接（`busy_timeout=15000`），批量短事务
 *   写入；失败 rollback + 限频 ERROR，不崩。
 * - `request_cleanup(config)` 只投递清理维护命令（单槽、最新配置覆盖），写线程在自己的
 *   SQLite 连接上执行 `platform::cleanup_strategy_io`（不在 io_context 线程执行 SQLite）。
 * - `flush(timeout)` 停止接收新入队并等待队列排空 / 无在途批 / 无在途清理，同时通知
 *   在途清理提前中止；`stop()` 停线程/关库；`flush_and_stop(timeout)` 保留为组合入口，
 *   超时返回 false 并中止剩余队列（不在本次调用 join 在途提交）。
 */
#ifndef DZTRADER_MASTER_STRATEGY_IO_WRITER_H_
#define DZTRADER_MASTER_STRATEGY_IO_WRITER_H_

#include <dztrader/platform/strategy_io.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

struct sqlite3;

namespace dztrader::master {

/// 测试注入接缝：替代真实 SQLite 批量提交（返回 false = 该批写入失败）。
using StrategyIoBatchCommit =
    std::function<bool(const std::vector<platform::StrategyIoRecord>& records)>;
/// 测试注入接缝：限频 WARN / ERROR 使用的单调时钟（空 = `steady_clock::now()`）。
using StrategyIoClock = std::function<std::chrono::steady_clock::time_point()>;

class StrategyIoWriter {
public:
    /// 生产队列容量（写死；构造参数仅为测试注入更小容量）。
    static constexpr std::size_t kDefaultQueueCapacity = 4096;
    /// 单个短事务最多写入的记录数。
    static constexpr std::size_t kDefaultBatchSize = 128;
    /// 溢出 WARN / 写失败 ERROR 的限频间隔。
    static constexpr std::chrono::milliseconds kDefaultLogInterval{5000};

    /**
     * @param db_path 策略库路径（构造不打开 DB；写线程首次提交时才打开）
     * @param queue_capacity 有界队列容量（<=0 回退默认）
     * @param log_interval 溢出 WARN / 写失败 ERROR 的最小间隔
     * @param batch_size 每批最多记录数（<=0 回退默认）
     * @param batch_commit 测试接缝；空 = 真实 SQLite 写入
     * @param clock 测试接缝；空 = `std::chrono::steady_clock::now()`
     */
    explicit StrategyIoWriter(std::filesystem::path db_path,
                              std::size_t queue_capacity = kDefaultQueueCapacity,
                              std::chrono::milliseconds log_interval = kDefaultLogInterval,
                              std::size_t batch_size = kDefaultBatchSize,
                              StrategyIoBatchCommit batch_commit = {},
                              StrategyIoClock clock = {});

    ~StrategyIoWriter();

    StrategyIoWriter(const StrategyIoWriter&) = delete;
    StrategyIoWriter& operator=(const StrategyIoWriter&) = delete;

    /// 纯内存入队（不执行 SQLite、不阻塞）。停止接收后调用被忽略；队列满时丢最旧。
    void enqueue(platform::StrategyIoRecord record);

    /// 投递一轮清理维护任务（纯内存；单槽，最新配置覆盖未执行的旧请求）。
    /// `flush`/`stop` 之后调用被忽略。
    void request_cleanup(const platform::StrategyConsoleConfig& config);

    /**
     * 停止接收新入队并等待队列排空、无在途写批次、无在途清理（不停止线程/不关库）。
     * 同时通知在途清理提前中止并丢弃尚未开始的清理请求。
     *
     * @param timeout 等待队列/在途批/在途清理完成的上限
     * @return true = 队列与在途工作全部完成；false = 超时（剩余队列中止丢弃）
     */
    bool flush(std::chrono::milliseconds timeout);

    /// 停止写线程并关闭策略库（应在 flush 之后调用；未 flush 时排空剩余队列后退出）。
    /// 幂等；若 flush 已超时失败则中止剩余队列；join 在途提交（最坏受 busy_timeout 约束）。
    void stop();

    /**
     * 停止接收新入队并排空队列，然后停写线程/关库。
     *
     * @param timeout 等待队列排空且当前批次写完的上限
     * @return true = 队列与在途批次全部处理完并已停线程；false = 超时（剩余队列由写
     *         线程中止丢弃，线程在在途提交结束后退出；析构仍会 join）
     */
    bool flush_and_stop(std::chrono::milliseconds timeout);

    /// 已完成的清理轮数（含打开库失败/错误的轮次）。
    [[nodiscard]] std::uint64_t cleanup_run_count() const;
    /// 最近一轮清理统计（未运行过为默认值；清理在写线程执行）。
    [[nodiscard]] platform::StrategyIoCleanupStats last_cleanup_stats() const;
    /// 清理维护是否在写线程执行中（进入清理至结算之间；可观测状态）。
    [[nodiscard]] bool cleanup_in_flight() const;
    /// 是否已进入 flush/停机（与清理中止标志置位同一临界区；可观测状态）。
    [[nodiscard]] bool flush_requested() const;
    /// 写线程是否已停止并退出（stop 完成后为 true；可观测状态）。
    [[nodiscard]] bool stopped() const;

    [[nodiscard]] std::uint64_t dropped_count() const;
    [[nodiscard]] std::uint64_t drop_warn_count() const;
    /// 失败批次累计数（真实 SQLite 提交失败或测试接缝返回 false）。
    [[nodiscard]] std::uint64_t write_error_count() const;
    /// 已发出的写失败 ERROR 日志条数（限频）。
    [[nodiscard]] std::uint64_t write_error_log_count() const;
    /// 已成功提交的记录数。
    [[nodiscard]] std::uint64_t written_count() const;
    [[nodiscard]] std::size_t queue_size() const;
    [[nodiscard]] std::size_t queue_capacity() const noexcept { return queue_capacity_; }

private:
    void writer_loop();
    void run_cleanup(const platform::StrategyConsoleConfig& config);
    bool commit_batch(const std::vector<platform::StrategyIoRecord>& batch, std::string& error);
    bool ensure_db_open(std::string& error);
    void close_db() noexcept;
    void record_write_failure(const std::string& error);
    void log_drop_warning(std::uint64_t dropped_total);

    const std::filesystem::path db_path_;
    const std::size_t queue_capacity_;
    const std::chrono::milliseconds log_interval_;
    const std::size_t batch_size_;
    const StrategyIoBatchCommit batch_commit_;
    const StrategyIoClock clock_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<platform::StrategyIoRecord> queue_;
    bool accepting_ = true;
    bool stop_requested_ = false;
    bool abort_requested_ = false;
    bool batch_in_flight_ = false;
    bool cleanup_in_flight_ = false;
    bool exited_ = false;
    bool flush_called_ = false;
    bool stop_called_ = false;
    bool flush_failed_ = false;
    std::optional<platform::StrategyConsoleConfig> pending_cleanup_;

    std::uint64_t dropped_count_ = 0;
    std::uint64_t drop_warn_count_ = 0;
    std::uint64_t write_error_count_ = 0;
    std::uint64_t write_error_log_count_ = 0;
    std::uint64_t written_count_ = 0;
    std::uint64_t cleanup_run_count_ = 0;
    platform::StrategyIoCleanupStats last_cleanup_stats_;
    std::chrono::steady_clock::time_point last_drop_warn_{};
    std::chrono::steady_clock::time_point last_write_error_log_{};
    bool has_drop_warn_ = false;
    bool has_write_error_log_ = false;

    /// SQLite 连接只在写线程打开/使用/关闭；构造与 enqueue 不触碰。
    sqlite3* db_ = nullptr;
    std::atomic<bool> cleanup_abort_{false};
    std::thread thread_;
};

}  // namespace dztrader::master

#endif  // DZTRADER_MASTER_STRATEGY_IO_WRITER_H_
