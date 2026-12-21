#ifndef DZTRADER_MASTER_TESTS_STRATEGY_IO_TEST_SUPPORT_H_
#define DZTRADER_MASTER_TESTS_STRATEGY_IO_TEST_SUPPORT_H_

/**
 * @file strategy_io_test_support.h
 * @brief 策略 I/O 测试共用工具（`strategy_io_writer_test` / `strategy_io_pipeline_test`）。
 *
 * - `wait_until`：轮询等待判据成立（超时只是上限，判据成立即早退，不 sleep 固定时长）。
 * - `BlockingGate`：可重入阻塞闸门（第一次进入阻塞直到 `release_now`，之后进入立即通过），
 *   记录进入线程 id，用于证明 sink 在独立写线程执行且调用方不被阻塞。
 */
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace dztrader::master::test {

template <typename Pred>
bool wait_until(Pred pred, std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return pred();
}

struct BlockingGate {
    std::mutex mutex;
    std::condition_variable cv;
    bool entered = false;
    bool released = false;
    std::thread::id thread_id;

    void wait() {
        std::unique_lock<std::mutex> lock(mutex);
        entered = true;
        thread_id = std::this_thread::get_id();
        cv.notify_all();
        cv.wait(lock, [this]() { return released; });
    }

    void release_now() {
        std::lock_guard<std::mutex> lock(mutex);
        released = true;
        cv.notify_all();
    }

    bool wait_entered(std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, timeout, [this]() { return entered; });
    }

    std::thread::id entered_thread() {
        std::lock_guard<std::mutex> lock(mutex);
        return thread_id;
    }
};

}  // namespace dztrader::master::test

#endif  // DZTRADER_MASTER_TESTS_STRATEGY_IO_TEST_SUPPORT_H_
