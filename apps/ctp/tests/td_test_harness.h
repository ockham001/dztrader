#ifndef DZTRADER_CTP_TESTS_TD_TEST_HARNESS_H_
#define DZTRADER_CTP_TESTS_TD_TEST_HARNESS_H_

// AccountSession 测试装配（#906 / ADR 0085 决策 2/3）。
//
// 持有一份 AccountSession、构造工厂创建的假 CTP API、测试后端（FakeCtpBackend）与虚拟时钟
// （VirtualClock）。测试不调用生产 `open()`：假 API 在构造期由工厂创建，常规响应由用例经
// 公开 `on_*` 入口注入，不使用 sleep、不依赖真实时间。
//
// **析构顺序**：成员声明顺序保证 `session_` 先于 `backend_` / `clock_` 销毁 ——
// `~AccountSession` → `disconnect()` → `api_->Release()` 会回写 `backend_`（假 CTP 库 `Release()`
// 内部 `delete this`）。

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include <dztrader/core/timer_queue.h>
#include <dztrader/shm/order_id_meta.h>
#include <dztrader/shm/writer.h>

#include "fake_ctp/fake_ctp_backend.h"
#include "fake_ctp/fake_trader_api.h"
#include "td/td_account_session.h"
#include "td/td_query_pacer.h"

namespace dztrader::ctp::test {

/// 确定性虚拟时钟（基于 `QueryPacer::TimePoint`；默认 `TimePoint{}`；不读真实时间、不 sleep）。
class VirtualClock {
public:
    using TimePoint = QueryPacer::TimePoint;

    [[nodiscard]] TimePoint now() const noexcept { return now_; }

    /// 推进虚拟时钟（毫秒）。
    void advance(std::chrono::milliseconds delta) noexcept { now_ += delta; }

private:
    TimePoint now_{};
};

/// 测试夹具：会话 + 假 CTP API / 测试后端 + 虚拟时钟的最小装配。
///
/// 多会话隔离：每个 `TestHarness` 实例持有独立的 `FakeCtpBackend` 与 `VirtualClock`
/// （成员，非静态），实例之间不共享状态；`clock()` 返回构造期已接到 `set_query_clock`
/// 的同一虚拟时钟。
class TestHarness {
public:
    /// 与 `AccountSession` 同参（无工厂）；构造期经工厂注入假 API，会话建立后接上虚拟时钟。
    TestHarness(std::string account_id,
                shm::OrderIdMeta& order_id_meta,
                shm::MultiWriter& event_writer,
                PersistWriters persist_writers,
                const MpmcQueuePtr& event_queue,
                dztrader::core::TimerQueue& timer_queue,
                std::function<void(DzAccountState)> account_state_cb = nullptr,
                AccountSeqAllocator* seq_allocator = nullptr,
                AccountNotifyFn notify = nullptr)
        : session_(std::make_unique<AccountSession>(std::move(account_id),
                                                    order_id_meta,
                                                    event_writer,
                                                    persist_writers,
                                                    event_queue,
                                                    timer_queue,
                                                    std::move(account_state_cb),
                                                    seq_allocator,
                                                    std::move(notify),
                                                    [this]() -> CThostFtdcTraderApi* {
                                                        auto* api = new FakeTraderApi(backend_);
                                                        fake_api_ = api;
                                                        return api;
                                                    })) {
        session_->set_query_clock([this]() { return clock_.now(); });
    }

    TestHarness(const TestHarness&) = delete;
    TestHarness& operator=(const TestHarness&) = delete;
    TestHarness(TestHarness&&) = delete;
    TestHarness& operator=(TestHarness&&) = delete;
    ~TestHarness() = default;

    [[nodiscard]] AccountSession& session() noexcept { return *session_; }
    [[nodiscard]] FakeCtpBackend& backend() noexcept { return backend_; }
    [[nodiscard]] const FakeCtpBackend& backend() const noexcept { return backend_; }
    [[nodiscard]] VirtualClock& clock() noexcept { return clock_; }
    [[nodiscard]] const VirtualClock& clock() const noexcept { return clock_; }
    /// 便捷推进虚拟时钟（毫秒）。
    void advance_clock(std::chrono::milliseconds delta) noexcept { clock_.advance(delta); }
    /// 构造工厂创建的假 API 指针；仅在会话 `api_` 存活期间有效（`disconnect()` / 会话析构
    /// 调 `Release()` 后悬垂，不得解引用）。
    [[nodiscard]] FakeTraderApi* fake_api() noexcept { return fake_api_; }

private:
    // 成员声明顺序是析构契约的一部分：`session_` 最后声明 → 最先销毁（`~AccountSession`
    // 经 `disconnect()` 写 `backend_`）；`backend_` / `clock_` 必须活得比会话久。
    FakeCtpBackend backend_;
    VirtualClock clock_;
    /// 构造工厂创建的假 API（裸指针归会话所有；会话 Release 后悬垂）。
    FakeTraderApi* fake_api_ = nullptr;
    std::unique_ptr<AccountSession> session_;
};

}  // namespace dztrader::ctp::test

#endif  // DZTRADER_CTP_TESTS_TD_TEST_HARNESS_H_
