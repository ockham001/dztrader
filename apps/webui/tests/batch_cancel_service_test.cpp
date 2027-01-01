/**
 * @file batch_cancel_service_test.cpp
 * @brief 批量撤单的请求-响应关联层（契约 rest §2.9.15 / 契约 td-order「批量撤单」）。
 *
 * 为什么需要这个目标：本层是 dzweb 上**第一个**需要同步拿回数值结果的写路径。它的三条判据
 * 都无法从端点级用例里看清（端点用例只能验「HTTP 码对不对」，验不到「超时与 RSP 谁先到」）：
 * 1. 兑现只发生一次（超时与 RSP 比赛，后到的必须幂等忽略）；
 * 2. 超时兑现后编号被释放并可复用（否则进程跑久了编号无限增长）；
 * 3. `abandon` 区分「本地写失败」与「td 拒绝」——两者回不同的 HTTP 码，混用会把 503 说成
 *    502（运维会去查网关，而实际是事件通道写不进去）。
 *
 * 定时器注入假实现（不碰 trantor EventLoop）：真定时器会让这些用例要么睡 5s、要么依赖
 * 事件循环线程，两者都会让测试变慢或变 flaky。
 */

#include "batch_cancel_service.h"

#include <dztrader/platform/td_batch_cancel.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

namespace dztrader::webui {
namespace {

using platform::BatchCancelRsp;

/// 可控假定时器：记录每次安排的 (延迟, 回调)，由用例决定何时「到点」。
class FakeScheduler {
public:
    void install(BatchCancelService& service) {
        service.set_timeout_scheduler([this](int delay_ms, std::function<void()> on_timeout) {
            delays_.push_back(delay_ms);
            pending_timeouts_.push_back(std::move(on_timeout));
        });
    }

    /// 触发第 `index` 个已安排的超时（按安排顺序；越界忽略，便于「已兑现后再触发」的用例）。
    void fire(std::size_t index) {
        if (index >= pending_timeouts_.size()) {
            return;
        }
        auto cb = std::move(pending_timeouts_[index]);
        pending_timeouts_[index] = nullptr;
        if (cb) {
            cb();
        }
    }

    [[nodiscard]] std::size_t scheduled() const noexcept { return delays_.size(); }
    [[nodiscard]] const std::vector<int>& delays() const noexcept { return delays_; }

private:
    std::vector<int> delays_;
    /// 用 vector 而不是 map：用例按安排顺序触发，顺序本身是断言对象（每次 begin 安排一个）。
    std::vector<std::function<void()>> pending_timeouts_;
};

/// 收集回调结果（`settled` 为真表示已兑现过一次）。
struct Capture {
    bool settled = false;
    BatchCancelOutcome outcome{};
    int calls = 0;

    std::function<void(BatchCancelOutcome)> callback() {
        return [this](BatchCancelOutcome o) {
            ++calls;
            settled = true;
            outcome = std::move(o);
        };
    }
};

TEST(BatchCancelServiceTest, AllocatesDistinctIdsWhilePending) {
    BatchCancelService service;
    FakeScheduler scheduler;
    scheduler.install(service);

    Capture c1;
    Capture c2;
    const int64_t id1 = service.allocate_request_id();
    const int64_t id2 = service.allocate_request_id();
    EXPECT_NE(id1, id2) << "concurrent pending requests must not share a request id";
    EXPECT_GT(id1, 0);
    ASSERT_TRUE(service.begin(id1, c1.callback()));
    ASSERT_TRUE(service.begin(id2, c2.callback()));
    EXPECT_EQ(service.pending_count(), 2u);
    // 每次 begin 安排一个超时（生产靠它兜「网关没回」）。
    EXPECT_EQ(scheduler.scheduled(), 2u);
    EXPECT_EQ(scheduler.delays().front(), kBatchCancelRspTimeoutMs)
        << "the timeout must be the contract constant, not an ad-hoc value";
}

TEST(BatchCancelServiceTest, CompleteDeliversCountsToWaitingRequest) {
    BatchCancelService service;
    FakeScheduler scheduler;
    scheduler.install(service);

    Capture capture;
    const int64_t id = service.allocate_request_id();
    ASSERT_TRUE(service.begin(id, capture.callback()));

    dztrader::platform::BatchCancelRsp rsp;
    rsp.request_id = id;
    rsp.account_id = "acc_a";
    rsp.instrument_id = "rb2601";
    rsp.matched = 5;
    rsp.accepted = 3;
    rsp.skipped = 2;
    rsp.failed = 0;
    rsp.leg_failed = 1;
    service.complete(rsp);

    ASSERT_TRUE(capture.settled);
    EXPECT_EQ(capture.outcome.kind, BatchCancelOutcome::Kind::Ok);
    EXPECT_EQ(capture.outcome.rsp.matched, 5);
    EXPECT_EQ(capture.outcome.rsp.accepted, 3);
    EXPECT_EQ(capture.outcome.rsp.skipped, 2);
    EXPECT_EQ(capture.outcome.rsp.leg_failed, 1);
    EXPECT_EQ(service.pending_count(), 0u) << "a settled request must leave the pending table";

    // 迟到的超时（已兑现）：幂等忽略，不得再调一次回调（那会让 REST 回调被触发两次）。
    scheduler.fire(0);
    EXPECT_EQ(capture.calls, 1) << "the timeout must not fire again after an RSP settled it";
    EXPECT_EQ(capture.outcome.kind, BatchCancelOutcome::Kind::Ok) << "outcome must not be replaced";
}

TEST(BatchCancelServiceTest, ErrorIdSurfacesAsFailed) {
    // td 侧明确拒绝（无会话 / 未就绪）→ Failed（REST 层翻译成 502）。与超时（504）分开：
    // 前者能证明「没执行」，后者不能证明任何事。
    BatchCancelService service;
    FakeScheduler scheduler;
    scheduler.install(service);

    Capture capture;
    const int64_t id = service.allocate_request_id();
    ASSERT_TRUE(service.begin(id, capture.callback()));

    dztrader::platform::BatchCancelRsp rsp;
    rsp.request_id = id;
    rsp.error_id = 1;
    rsp.error_msg = "no_session";
    service.complete(rsp);

    ASSERT_TRUE(capture.settled);
    EXPECT_EQ(capture.outcome.kind, BatchCancelOutcome::Kind::Failed);
}

TEST(BatchCancelServiceTest, TimeoutSettlesOnceAndReleasesIdForReuse) {
    BatchCancelService service;
    FakeScheduler scheduler;
    scheduler.install(service);

    Capture capture;
    const int64_t id = service.allocate_request_id();
    ASSERT_TRUE(service.begin(id, capture.callback()));

    scheduler.fire(0);
    ASSERT_TRUE(capture.settled);
    EXPECT_EQ(capture.outcome.kind, BatchCancelOutcome::Kind::TimedOut);
    EXPECT_EQ(service.pending_count(), 0u);

    // 编号被释放 → 下一次分配会复用它（编号空间保持在「同时在途数」量级，日志与报文都短）。
    const int64_t reused = service.allocate_request_id();
    EXPECT_EQ(reused, id)
        << "a released request id must be reused instead of growing without bound";
    // 上面那一次分配**预留**了该编号（分配即预留，见头注释）：不 begin 就再分配会拿到下一个。
    EXPECT_NE(service.allocate_request_id(), reused)
        << "two allocations before begin must not return the same id";
    service.abandon(reused);

    // 迟到的 RSP（td 在超时之后才处理完）：幂等忽略，不得再调回调。
    dztrader::platform::BatchCancelRsp late_rsp;
    late_rsp.request_id = id;
    late_rsp.matched = 9;
    service.complete(late_rsp);
    EXPECT_EQ(capture.calls, 1) << "a late RSP must not settle an already-timed-out request";
}

TEST(BatchCancelServiceTest, CompleteUnknownIdIsIgnored) {
    // 重复 RSP / 别人的编号：不得崩、不得新建在途项。
    BatchCancelService service;
    dztrader::platform::BatchCancelRsp rsp;
    rsp.request_id = 42;
    EXPECT_NO_THROW(service.complete(rsp));
    EXPECT_EQ(service.pending_count(), 0u);
}

TEST(BatchCancelServiceTest, AbandonDropsWithoutCallingBack) {
    // 「登记之后、写帧就失败」：调用方要回 503（本地基础设施失败），不是 502（td 拒绝）。
    // 若走 complete 的同一个出口，回调会按 RSP 语义回 502——运维看了会去查网关。
    BatchCancelService service;
    FakeScheduler scheduler;
    scheduler.install(service);

    Capture capture;
    const int64_t id = service.allocate_request_id();
    ASSERT_TRUE(service.begin(id, capture.callback()));
    ASSERT_TRUE(service.abandon(id));
    EXPECT_EQ(service.pending_count(), 0u);
    EXPECT_EQ(capture.calls, 0) << "abandon must not invoke the callback";

    // 编号已释放：后续超时触发也不得回调（在途项已不存在）。
    scheduler.fire(0);
    EXPECT_EQ(capture.calls, 0);

    // 已不在途的编号：abandon 返回 false（幂等，调用方可安全重试）。
    EXPECT_FALSE(service.abandon(id));
}

TEST(BatchCancelServiceTest, BeginRejectsIdZeroAndDuplicates) {
    BatchCancelService service;
    FakeScheduler scheduler;
    scheduler.install(service);

    Capture capture;
    // 编号 0 = `allocate_request_id` 的失败返回值（编号空间耗尽）；RSP 侧也把 <=0 当非法。
    EXPECT_FALSE(service.begin(0, capture.callback()));
    EXPECT_FALSE(service.begin(-1, capture.callback()));

    const int64_t id = service.allocate_request_id();
    ASSERT_TRUE(service.begin(id, capture.callback()));
    // 同一编号重复登记会覆盖前一个回调 → 前一个 REST 请求永远挂住；必须拒绝。
    Capture second;
    EXPECT_FALSE(service.begin(id, second.callback()));
    EXPECT_EQ(service.pending_count(), 1u);
}

}  // namespace
}  // namespace dztrader::webui
