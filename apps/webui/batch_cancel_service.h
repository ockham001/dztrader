#ifndef DZTRADER_WEBUI_BATCH_CANCEL_SERVICE_H_
#define DZTRADER_WEBUI_BATCH_CANCEL_SERVICE_H_

/**
 * @file batch_cancel_service.h
 * @brief 批量撤单的**请求-响应关联层**（契约 rest §2.9.15 / 契约 td-order「批量撤单」）。
 *
 * dzweb 到 td 的写端点一直是 fire-and-forget（`{"ok":true}` + WS 生效信号），批量撤单是
 * **第一个需要同步拿回数值结果**的端点：合规留证物要求「已受理 n 笔 / 已跳过 m 笔」，而
 * 「跳过」的判据只在 td 进程内（leg 终态的唯一真相源是 `ReportFilter` 的 leg 槽）。
 *
 * ## 为什么单独成层而不住在 controller 里
 *
 * 关联状态（`request_id → 在途回调`）必须**跨两次 IO 线程回调**存活：REST handler 写帧后
 * 挂起，`TD_BATCH_CANCEL_RSP` 到达时才兑现。若把 map 放在 controller 里，controller 的
 * 生命周期与 drogon 注册方式绑定，且测试要构造整个 controller 才能验关联逻辑。抽成
 * 独立对象后，`request_id` 生成、超时、兑现三件事都能在无 drogon 的测试里断言。
 *
 * ## 线程语义
 *
 * 全部方法只在 **IO 线程**（`drogon::app().getIOLoop(0)`）调用：REST 回调、帧 handler 经
 * `FrameRouter::poster()` 投递、超时定时器也跑在同一循环上。因此内部 map 无锁。
 * 这与 `TdDomainService` 的约定同源（见其头文件的「线程语义」段）。
 *
 * ## 超时
 *
 * 定时器**不**依赖 trantor 的内部计时器接口（那会把这个类的测试绑到真 EventLoop 上）：
 * 调用方注入 `set_timeout_scheduler`（生产实现用 `loop->runAfter`，测试用同步假实现）。
 * 超时的语义见 `timeout_handler` —— 它必须让等待方拿到明确结果（504），不能让 REST 请求
 * 一直挂着：客户端有 10s 超时（契约 rest §1），服务端挂更久只会让「结果不明」变成「两次
 * 超时」。
 */

#include <dztrader/platform/td_batch_cancel.h>

#include <cstdint>
#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace dztrader::webui {

/// 批量撤单 RSP 等待超时（毫秒）。
///
/// 与客户端 10s 超时（契约 rest §1）的关系：本值**必须小于**客户端超时，否则前端先超时、
/// 服务端后回 504——那 504 会落在一个已断开的连接上，用户什么也看不到。取 5s：批量撤单在
/// td 侧是「遍历活委托表 + 逐 leg 发请求」的同步动作，正常在同一轮主循环内完成（实测毫秒
/// 级）；5s 只兜「网关进程已死 / 帧丢失」。
inline constexpr int kBatchCancelRspTimeoutMs = 5000;

/// 批量撤单的最终结果（REST 层据此选状态码）。
struct BatchCancelOutcome {
    enum class Kind {
        Ok,        ///< 收到 RSP 且 `error_id == 0` → 200 + 计数
        Failed,    ///< 收到 RSP 但 `error_id != 0`（td 侧无会话 / 未就绪）→ 502
        TimedOut,  ///< 等不到 RSP → 504。**结果不明**：请求可能已发出
    };
    Kind kind = Kind::TimedOut;
    /// RSP 的计数（`kind == Ok` 时有效；其他情况全 0）
    dztrader::platform::DzBatchCancelRsp rsp{};
};

/// 批量撤单请求-响应关联。
class BatchCancelService {
public:
    /// 超时调度器：`(延迟毫秒, 回调)`。生产实现投 `trantor::EventLoop::runAfter`；
    /// 测试注入同步假实现（立即或手动触发）以避开真定时器。空 = 不安排超时（只用于
    /// 「RSP 一定会到」的测试；生产必须在装配处注入）。
    using TimeoutScheduler = std::function<void(int delay_ms, std::function<void()> on_timeout)>;

    BatchCancelService() = default;

    // 含在途回调表，禁拷贝/移动
    BatchCancelService(const BatchCancelService&) = delete;
    BatchCancelService& operator=(const BatchCancelService&) = delete;
    BatchCancelService(BatchCancelService&&) = delete;
    BatchCancelService& operator=(BatchCancelService&&) = delete;

    /// 注入超时调度器（生产 = IO 线程的 `EventLoop::runAfter`，见 `main.cpp` 装配；
    /// 空 = 不安排超时，只用于「RSP 必然到达」的测试）。必须在第一次 `begin` 之前设置。
    void set_timeout_scheduler(TimeoutScheduler scheduler) {
        schedule_timeout_ = std::move(scheduler);
    }

    /// 分配一个未被占用的 `request_id`（从 1 递增，跳过在途编号）。
    ///
    /// 为什么不用单调计数器直接返回：超时后编号会被释放，计数器继续增长会让「进程跑了很久
    /// 之后的编号」与「重启后的编号」在日志里无法区分。这里的做法是**复用已释放的编号**
    /// （取最小可用），让编号空间保持在「同时在途的请求数」量级上——日志与 RSP 报文都短，
    /// 且 `request_id` 只在一次请求-响应往返内有意义（对端 td 不做任何持久化）。
    [[nodiscard]] int64_t allocate_request_id();

    /// 登记一次在途请求。`request_id` 必须是 {@link allocate_request_id} 刚返回的值。
    ///
    /// 安排超时：`kBatchCancelRspTimeoutMs` 后若仍未兑现，回调以 `TimedOut` 兑现并释放编号。
    /// 重复登记同一编号 = 编程错误（会覆盖前一个回调，让前一个 REST 请求永远挂住），因此
    /// 断言层面直接拒绝（记 ERROR 并返回 false）。
    /// @return true = 已登记（调用方可以写帧了）；false = 编号冲突（调用方应回 500）
    bool begin(int64_t request_id, std::function<void(BatchCancelOutcome)> on_done);

    /// 兑现一次在途请求（帧 handler 调）。找不到该编号 = 已超时兑现 / 不是我们的请求：
    /// 记 DEBUG 后忽略（**多网关会各回一条 RSP**？不会——只有归属网关回，但重放/重复帧
    /// 仍可能让同一条 RSP 到达两次，必须幂等）。
    void complete(const dztrader::platform::DzBatchCancelRsp& rsp);

    /// 在途请求数（测试与诊断用）。
    [[nodiscard]] std::size_t pending_count() const noexcept { return pending_.size(); }

    /// 丢弃一次在途请求**且不兑现回调**（释放编号）。
    ///
    /// 用于「登记之后、写帧就失败了」的路径：那种失败是本地的（帧确实没写出去），调用方
    /// 要回自己的错误码（503），而不是让 on_done 按 RSP 语义翻译成 502。先用本方法摘掉
    /// 在途项再自行回应，避免回调被调用两次（一次立刻、一次超时）。
    ///
    /// @return true = 摘掉了一项；false = 该编号本就不在途（已兑现 / 非法编号）
    bool abandon(int64_t request_id);

private:
    /// 在途请求：回调 + 超时兑现用的同一份状态（保证只兑现一次）。
    struct Pending {
        std::function<void(BatchCancelOutcome)> on_done;
        /// 已兑现标志：超时与 RSP 都可能触发，只有第一个生效。
        bool done = false;
    };

    /// 兑现并释放编号（超时与 RSP 共用）。`outcome` 由调用方构造。
    void settle(int64_t request_id, BatchCancelOutcome outcome);

    TimeoutScheduler schedule_timeout_;
    std::unordered_map<int64_t, Pending> pending_;
    /// 已分配但尚未 `begin` 的编号（分配即预留，防「连续两次 allocate 拿到同一个号」）。
    /// `begin` / `abandon` 释放；`settle` 之后该编号既不在 pending 也不在 reserved，可被复用。
    std::unordered_set<int64_t> reserved_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_BATCH_CANCEL_SERVICE_H_
