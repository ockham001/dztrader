#include "td/td_login_finalize.h"

#include <future>

#include <spdlog/spdlog.h>

namespace dztrader::ctp {

FlushBarrierResult run_flush_barrier(const FlushWaitFn& wait_flushed,
                                     std::chrono::milliseconds timeout,
                                     const FlushNotifyFn& notify,
                                     std::string_view account_id) {
    if (wait_flushed(timeout)) {
        return FlushBarrierResult::Committed;
    }
    // 超时放行 Ready (ADR 0042 §5): 持久化降级不得阻塞交易, 只发分级 ERROR 通知.
    // 日志与通知正文**分开**：日志保持英文 `prose | k=v`；通知正文会进常驻 toast，必须是
    // 中文纯 prose、不得内嵌 `| k=v`（review-checklist §2.6 / ADR 0080 决策 3）。
    // 正文不再带账户号：会话的 notify 回调已把 account_id 写进 payload（ADR 0080 决策 7）。
    SPDLOG_ERROR("persist flush timeout during login, proceeding to ready | account={}",
                 account_id);
    if (notify) {
        notify(dztrader::NotifyLevel::Error,
               "登录收尾：交易数据保存超时，已继续进入就绪（数据可能稍后补齐）",
               /*popup=*/true);
    }
    return FlushBarrierResult::TimedOut;
}

bool run_flush_barrier_pair(const FlushWaitFn& first,
                            const FlushWaitFn& second,
                            std::chrono::milliseconds timeout) {
    // 显式 launch::async：默认的 deferred 策略会把 second 推迟到 get() 时才执行，那样又变成
    // 串行等待（正是本函数要避免的）。两个 wait 各自持有完整 timeout，但并发执行 →
    // 总等待上界仍是 timeout 量级，而不是 2×timeout。
    std::future<bool> second_committed =
        std::async(std::launch::async, [&second, timeout]() { return second(timeout); });
    const bool first_committed = first(timeout);
    return first_committed && second_committed.get();
}

void LoginFinalizer::on_position_done() noexcept {
    if (phase_ != Phase::kQueryPosition) {
        // 防重复/乱序回调: 非查询阶段到达时忽略 (不破坏线性推进).
        return;
    }
    position_done_ = true;
    // 持仓完成后进入资金查询阶段 (CTP 流控 1 次/秒, 串行发起).
    phase_ = Phase::kQueryAccount;
}

void LoginFinalizer::on_position_failed() noexcept {
    if (phase_ != Phase::kQueryPosition) {
        // 防重复/乱序回调: 非查询阶段到达时忽略 (不破坏线性推进).
        return;
    }
    // 重试预算已由调用方在调本方法前用尽 (td_account_session_pure.h 的
    // kPositionQueryMaxRetries). 停在 kQueryPosition: next() 不推进,
    // can_reach_ready() 恒 false —— 本次登录终止, 等用户处理.
    position_failed_ = true;
}

void LoginFinalizer::on_account_done() noexcept {
    if (phase_ != Phase::kQueryAccount) {
        // 防重复/乱序回调: 迟到/重复 is_last 到达时忽略, 不破坏相位 (幂等).
        return;
    }
    account_done_ = true;
    // #739: 两笔基准查询完成后进入结算单查询段 —— 它非致命 (失败也照常收尾), 但仍在
    // kFlush 之前, 归档任务因此被 flush 屏障覆盖。
    phase_ = Phase::kQuerySettlement;
}

void LoginFinalizer::on_settlement_done() noexcept {
    if (phase_ != Phase::kQuerySettlement) {
        // 防重复/乱序回调: 迟到/重复的结算单响应 (或超时与真响应竞争) 忽略 (幂等).
        return;
    }
    phase_ = Phase::kReplay;  // 结算单查询收口, 进入收尾序列
}

bool LoginFinalizer::can_reach_ready() const noexcept {
    // 持仓查询必须成功 (它建的是持仓基准, ADR 0049 决策 3);
    // 资金查询失败降级不阻塞 Ready (资金行只在持仓成功后写入, ADR 0045 决策 4).
    return position_done_ && !position_failed_ && account_done_;
}

Phase LoginFinalizer::next() noexcept {
    switch (phase_) {
        case Phase::kQueryPosition:
        case Phase::kQueryAccount:
        case Phase::kQuerySettlement:
            // 查询未完成: 停留 (等 SPI 回调 / 失败降级推进).
            break;
        case Phase::kReplay:
            // 缓冲重放后进入 flush 屏障阶段 (kReady 前必经 kFlush).
            phase_ = Phase::kFlush;
            break;
        case Phase::kFlush:
            // flush 屏障完成后才转 Ready.
            phase_ = Phase::kReady;
            break;
        case Phase::kReady:
            // Ready 翻转后收尾完成.
            phase_ = Phase::kDone;
            break;
        case Phase::kDone:
            // 终态: 停留, 不再回退.
            break;
    }
    return phase_;
}

}  // namespace dztrader::ctp
