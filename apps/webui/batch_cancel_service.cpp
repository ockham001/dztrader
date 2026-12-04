#include "batch_cancel_service.h"

#include <spdlog/spdlog.h>

#include <utility>

namespace dztrader::webui {

namespace {

/// 分配编号的上界保护：同时在途的批量撤单请求不可能超过这个量级（每个都是一次人类点击）。
/// 超过说明 `pending_` 泄漏（超时没兑现），直接记 ERROR 让问题可见而不是无限增编号。
constexpr int64_t kMaxPendingBatchCancel = 1024;

}  // namespace

int64_t BatchCancelService::allocate_request_id() {
    // 从 1 起找**最小**未被占用（既不在途、也未被别的分配预留）的编号。
    //
    // 为什么不用单调递增计数器：超时后编号被释放，计数器继续增长会让「进程跑很久之后的编号」
    // 与「重启后的编号」在日志里无法区分。取最小可用让编号空间保持在「同时在途数」量级上
    // ——日志与 RSP 报文都短，且 `request_id` 只在一次请求-响应往返内有意义（对端 td 不做
    // 任何持久化）。代价是每次分配一次 O(在途数) 扫描，上界是 kMaxPendingBatchCancel
    // （一次人类点击量级，可忽略）。
    //
    // **分配即预留**：把编号放进 `reserved_`，否则「连续调两次 allocate 再各自 begin」会拿到
    // 同一个号（扫描时两者都还没进 `pending_`），第二个请求的 RSP 就会兑现第一个的回调——
    // 这是本层最不能出现的错位。`begin` 或 `abandon` 时释放预留。
    for (int64_t candidate = 1; candidate <= kMaxPendingBatchCancel; ++candidate) {
        if (pending_.find(candidate) == pending_.end() &&
            reserved_.find(candidate) == reserved_.end()) {
            reserved_.insert(candidate);
            return candidate;
        }
    }
    // 全是占用中：说明在途请求已达上界（或泄漏）。返回 0 让调用方判失败，不覆盖任何在途项。
    SPDLOG_ERROR("batch cancel request id space exhausted | pending={} reserved={}",
                 pending_.size(), reserved_.size());
    return 0;
}

bool BatchCancelService::begin(int64_t request_id,
                               std::function<void(BatchCancelOutcome)> on_done) {
    if (request_id <= 0) {
        return false;
    }
    if (pending_.find(request_id) != pending_.end()) {
        reserved_.erase(request_id);  // 编号冲突：预留也一并释放，避免永久占用
        // 编号冲突 = 调用方没先 allocate（或并发同一编号）：覆盖会让前一个请求永远挂住。
        SPDLOG_ERROR("batch cancel duplicate request_id | request_id={}", request_id);
        return false;
    }
    reserved_.erase(request_id);  // 预留转为在途（幂等：不在预留表里也无害）
    pending_.emplace(request_id, Pending{.on_done = std::move(on_done), .done = false});
    if (schedule_timeout_) {
        // 超时只在本编号仍未兑现时生效（settle 会先判 done 并 erase；这里再查一次是因为
        // 定时器可能在 settle 之后才被调用——两条路径都要幂等）。
        schedule_timeout_(kBatchCancelRspTimeoutMs, [this, request_id]() {
            BatchCancelOutcome outcome;
            outcome.kind = BatchCancelOutcome::Kind::TimedOut;
            SPDLOG_WARN("batch cancel rsp timeout | request_id={} timeout_ms={}", request_id,
                        kBatchCancelRspTimeoutMs);
            settle(request_id, std::move(outcome));
        });
    }
    return true;
}

void BatchCancelService::complete(const dztrader::platform::DzBatchCancelRsp& rsp) {
    BatchCancelOutcome outcome;
    if (rsp.error_id != 0) {
        outcome.kind = BatchCancelOutcome::Kind::Failed;
        SPDLOG_WARN("batch cancel rsp failed | request_id={} account={} error_id={} error=\"{}\"",
                    rsp.request_id, rsp.account_id, rsp.error_id, rsp.error_msg);
    } else {
        outcome.kind = BatchCancelOutcome::Kind::Ok;
        SPDLOG_INFO(
            "batch cancel rsp ok | request_id={} account={} instrument={} matched={} "
            "accepted={} skipped={} failed={} leg_failed={}",
            rsp.request_id, rsp.account_id, rsp.instrument_id, rsp.matched, rsp.accepted,
            rsp.skipped, rsp.failed, rsp.leg_failed);
    }
    outcome.rsp = rsp;
    settle(rsp.request_id, std::move(outcome));
}

bool BatchCancelService::abandon(int64_t request_id) {
    reserved_.erase(request_id);
    const auto it = pending_.find(request_id);
    if (it == pending_.end()) {
        return false;
    }
    // 只摘掉，不调回调：调用方要自己回「本地写失败」，不是 RSP 语义。
    pending_.erase(it);
    return true;
}

void BatchCancelService::settle(int64_t request_id, BatchCancelOutcome outcome) {
    const auto it = pending_.find(request_id);
    if (it == pending_.end()) {
        // 已兑现过（超时先到，RSP 后到；或重复 RSP）：幂等忽略。多网关场景只有归属网关
        // 回 RSP，因此这不是正常路径，但重放与重复帧会走到，不该刷 WARN。
        SPDLOG_DEBUG("batch cancel settle ignored | reason=not_pending request_id={}", request_id);
        return;
    }
    if (it->second.done) {
        return;
    }
    it->second.done = true;
    // 先取出回调再 erase：回调里可能再次调 begin（同一 IO 线程重入），不能持有迭代器。
    auto on_done = std::move(it->second.on_done);
    pending_.erase(it);
    if (on_done) {
        on_done(std::move(outcome));
    }
}

}  // namespace dztrader::webui
