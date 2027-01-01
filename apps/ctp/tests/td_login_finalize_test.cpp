#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>

#include "td/td_login_finalize.h"

using namespace dztrader::ctp;

// ============================================================================
// LoginFinalizer: 登录收尾状态机纯逻辑 (spec §4.2 登录完成协议)
// 持仓查询成功 (零行也算成功) + 资金查询完结 才可进入收尾序列;
// 持仓查询重试耗尽 = 本次登录失败, 停留 kQueryPosition、不再可收尾 (ADR 0049 决策 3);
// 资金查询失败降级仍不阻塞 Ready (资金行只在持仓成功后写入, ADR 0045 决策 4).
// 收尾序列线性推进 kQueryPosition -> kQueryAccount -> kQuerySettlement -> kReplay
// -> kFlush -> kReady -> kDone (kReady 前必须经过 kFlush, 保证 flush 屏障先于 Ready;
// #739 起两笔基准查询之后多一段结算单查询, 它**非致命**: 失败也照常经
// on_settlement_done 推进, 不阻塞 Ready).
// 覆盖边界: 本文件测状态机相位 + run_flush_barrier 纯逻辑 (ADR 0042 §5: 超时发
// ERROR popup 一次后仍返回, 成功不通知); AccountSession 级接线 (实际
// enqueue_flush_signal/wait_flush) 属会话层 — 该层无测试基建 (需 CTP/SHM 全套),
// 不在本文件覆盖范围.
// ============================================================================

TEST(LoginFinalizer, TwoQueriesCompleteBeforeReplay) {
    LoginFinalizer fin;
    EXPECT_FALSE(fin.can_reach_ready());
    fin.on_position_done();
    EXPECT_FALSE(fin.can_reach_ready());
    EXPECT_EQ(Phase::kQueryAccount, fin.phase());
    fin.on_account_done();
    EXPECT_TRUE(fin.can_reach_ready());
    // #739: 两笔基准查询之后先结算单查询, 再入重放序列。
    EXPECT_EQ(Phase::kQuerySettlement, fin.phase());
    fin.on_settlement_done();
    EXPECT_EQ(Phase::kReplay, fin.phase());
    EXPECT_EQ(Phase::kFlush, fin.next());
    EXPECT_EQ(Phase::kReady, fin.next());
    EXPECT_EQ(Phase::kDone, fin.next());
    EXPECT_EQ(Phase::kDone, fin.next());  // 终态停留
}

// 持仓查询重试耗尽 = 本次登录失败 (ADR 0049 决策 3): 不再等价于 done,
// 停住不推进、不可收尾 —— 否则会带着空基准转 Ready, 把「没有持仓」伪装成正常账户.
TEST(LoginFinalizer, PositionFailureStopsFinalize) {
    LoginFinalizer fin;
    fin.on_position_failed();
    EXPECT_TRUE(fin.position_failed());
    EXPECT_FALSE(fin.can_reach_ready());
    EXPECT_EQ(Phase::kQueryPosition, fin.phase());
    EXPECT_EQ(Phase::kQueryPosition, fin.next());  // next() 不越过失败的查询阶段
    // 资金查询本就不会在持仓查询失败后发起; 即便迟到回调, 也不得让收尾从失败中复活.
    fin.on_account_done();
    EXPECT_FALSE(fin.can_reach_ready());
    EXPECT_EQ(Phase::kQueryPosition, fin.phase());
}

// 资金查询失败仍降级收尾 (ADR 0045 决策 4 保留: 资金行只在持仓成功后写入,
// 资金查询失败只是少一行资金, 不阻塞可交易).
TEST(LoginFinalizer, AccountFailureDoesNotBlockFinalize) {
    LoginFinalizer fin;
    fin.on_position_done();
    fin.on_account_failed();
    EXPECT_FALSE(fin.position_failed());
    EXPECT_TRUE(fin.can_reach_ready());
    EXPECT_EQ(Phase::kQuerySettlement, fin.phase());
    fin.on_settlement_done();
    EXPECT_EQ(Phase::kReplay, fin.phase());
}

TEST(LoginFinalizer, StaysInQueryPhaseUntilCallback) {
    LoginFinalizer fin;
    // 两查询未回调前 next() 停留 (drive_finalizer 不越过查询阶段)
    EXPECT_EQ(Phase::kQueryPosition, fin.next());
    fin.on_position_done();
    EXPECT_EQ(Phase::kQueryAccount, fin.next());
    fin.on_account_done();
    EXPECT_EQ(Phase::kQuerySettlement, fin.next());
}

TEST(LoginFinalizer, AccountDoneTwiceIsIdempotent) {
    LoginFinalizer fin;
    fin.on_position_done();
    fin.on_account_done();
    EXPECT_EQ(Phase::kQuerySettlement, fin.phase());
    fin.on_account_done();  // 迟到/重复 is_last 不破坏相位
    EXPECT_EQ(Phase::kQuerySettlement, fin.phase());
    EXPECT_TRUE(fin.can_reach_ready());
}

// #739: 结算单查询段的收口回调幂等 —— 迟到的重复 is_last / 超时与真响应竞争时,
// 已进入重放/收尾序列的相位不得被打回查询阶段。
TEST(LoginFinalizer, SettlementDoneTwiceIsIdempotent) {
    LoginFinalizer fin;
    fin.on_position_done();
    fin.on_account_done();
    ASSERT_EQ(Phase::kQuerySettlement, fin.phase());
    fin.on_settlement_done();
    ASSERT_EQ(Phase::kReplay, fin.phase());
    fin.on_settlement_done();  // 迟到/重复: 不破坏相位
    EXPECT_EQ(Phase::kReplay, fin.phase());
    EXPECT_EQ(Phase::kFlush, fin.next());
}

// #739: 结算单查询**没有失败态** —— 该段失败也照常走同一条推进 (非致命),
// 因此 on_settlement_done 无论来自成功响应、柜台拒绝还是看门狗超时都等价推进。
TEST(LoginFinalizer, SettlementQueryFailureStillAdvancesToReplay) {
    LoginFinalizer fin;
    fin.on_position_done();
    fin.on_account_done();
    EXPECT_TRUE(fin.can_reach_ready()) << "结算单段不得改变 Ready 前置条件";
    fin.on_settlement_done();
    EXPECT_EQ(Phase::kReplay, fin.phase());
    EXPECT_TRUE(fin.can_reach_ready());
}

// §2.2 缺失: 重复/迟到的持仓 is_last — on_rsp_qry_investor_position 的
// phase_ != kQueryPosition 忽略分支 (含 kReplay 后再次到达) 不得把相位打回查询阶段.
TEST(LoginFinalizer, PositionDoneTwiceIsIdempotent) {
    LoginFinalizer fin;
    fin.on_position_done();
    EXPECT_EQ(Phase::kQueryAccount, fin.phase());
    fin.on_position_done();  // 迟到/重复 is_last: 相位不回退
    EXPECT_EQ(Phase::kQueryAccount, fin.phase());

    fin.on_account_done();
    ASSERT_EQ(Phase::kQuerySettlement, fin.phase());
    fin.on_settlement_done();
    ASSERT_EQ(Phase::kReplay, fin.phase());
    fin.on_position_done();  // kReplay 后再次到达: 不破坏收尾相位
    EXPECT_EQ(Phase::kReplay, fin.phase());
    EXPECT_TRUE(fin.can_reach_ready());
}

// 终检发现 1: 重连后二次收尾 — 断连作废在途查询链 = 整体重置 LoginFinalizer
// (td_account_session.cpp on_front_disconnected / on_rsp_qry_instrument is_last):
// kDone 后重新默认构造, phase 回 kQueryPosition, 两查询重新齐备可再次收尾。
TEST(LoginFinalizer, ReassignmentAfterDoneRestartsQueryPhase) {
    LoginFinalizer fin;
    fin.on_position_done();
    fin.on_account_done();
    fin.on_settlement_done();
    (void)fin.next();  // kFlush
    (void)fin.next();  // kReady
    (void)fin.next();  // kDone
    ASSERT_EQ(Phase::kDone, fin.phase());

    fin = LoginFinalizer{};
    EXPECT_EQ(Phase::kQueryPosition, fin.phase());
    EXPECT_FALSE(fin.can_reach_ready());

    fin.on_position_done();
    fin.on_account_done();
    EXPECT_TRUE(fin.can_reach_ready());
    EXPECT_EQ(Phase::kQuerySettlement, fin.phase());
    fin.on_settlement_done();
    EXPECT_EQ(Phase::kReplay, fin.phase());
}

// ============================================================================
// run_flush_barrier: 登录 flush 屏障纯逻辑 (ADR 0042 §5 / 契约 td-data-sync §4)
// ============================================================================

namespace {

/// 通知记录器: 断言级别/文本/popup 次数.
struct NotifyRecord {
    dztrader::NotifyLevel level = dztrader::NotifyLevel::Info;
    std::string message;
    bool popup = false;
};

class NotifyRecorder {
public:
    FlushNotifyFn callback() {
        return [this](dztrader::NotifyLevel level, const std::string& message, bool popup) {
            records_.push_back(NotifyRecord{level, message, popup});
        };
    }

    const std::vector<NotifyRecord>& records() const { return records_; }

private:
    std::vector<NotifyRecord> records_;
};

}  // namespace

TEST(LoginFlushBarrier, TimeoutReturnsTimedOutAndEmitsErrorOnce) {
    NotifyRecorder recorder;
    const auto result = run_flush_barrier([](std::chrono::milliseconds) { return false; },
                                          std::chrono::seconds(5), recorder.callback(), "acc1");

    EXPECT_EQ(result, FlushBarrierResult::TimedOut);
    ASSERT_EQ(recorder.records().size(), 1u);
    const auto& rec = recorder.records().front();
    // 白名单行为不变：级别 ERROR + popup=true（ADR 0042 §5 / ADR 0080 决策 3）。
    EXPECT_EQ(rec.level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(rec.popup);
    // 正文是**中文纯 prose**（进常驻 toast，review-checklist §2.6）：不得内嵌日志
    // `| k=v`，也不再重复账户号——账户维度由会话的 notify 回调写进 payload（ADR 0080
    // 决策 7），正文里带一次既冗余又会被折叠指纹归一化成 `#`。
    EXPECT_EQ(rec.message, "登录收尾：交易数据保存超时，已继续进入就绪（数据可能稍后补齐）");
    EXPECT_EQ(rec.message.find(" | "), std::string::npos) << rec.message;
    EXPECT_EQ(rec.message.find("account="), std::string::npos) << rec.message;
}

TEST(LoginFlushBarrier, CommittedReturnsCommittedWithoutNotification) {
    NotifyRecorder recorder;
    int wait_calls = 0;
    std::chrono::milliseconds observed_timeout{0};
    const auto result = run_flush_barrier(
        [&wait_calls, &observed_timeout](std::chrono::milliseconds timeout) {
            ++wait_calls;
            observed_timeout = timeout;
            return true;
        },
        std::chrono::milliseconds(500), recorder.callback(), "acc2");

    EXPECT_EQ(result, FlushBarrierResult::Committed);
    EXPECT_EQ(wait_calls, 1);
    EXPECT_EQ(observed_timeout, std::chrono::milliseconds(500));
    EXPECT_TRUE(recorder.records().empty());
}

TEST(LoginFlushBarrier, TimeoutWithEmptyNotifyStillTimesOut) {
    // notify 为空仅日志 (ADR 0042 §5): 不通知 UI, 但结果语义不变.
    const auto result = run_flush_barrier([](std::chrono::milliseconds) { return false; },
                                          std::chrono::seconds(5), {}, "acc3");
    EXPECT_EQ(result, FlushBarrierResult::TimedOut);
}

// ============================================================================
// run_flush_barrier_pair: 两个写入者的并行等待 (#643 / ADR 0073 决策 6)
// ============================================================================

TEST(LoginFlushBarrierPair, WaitsBothInParallelNotSerially) {
    // 判据不依赖墙钟：两个等待互相「等对方先开始」——并行时都立刻看到对方已启动并返回
    // true；串行实现下第一个等满 timeout 也看不到第二次调用开始，直接返回 false。
    // 因此串行实现会让本条变红，而不是只变得「慢一点」（不用耗时阈值当判据：
    // unit-test-standard §1.5 禁止把墙钟当同步手段）。
    std::mutex mutex;
    std::condition_variable cv;
    bool first_started = false;
    bool second_started = false;
    std::chrono::milliseconds first_budget{0};
    std::chrono::milliseconds second_budget{0};

    const auto make_wait = [&](bool& self, bool& other, std::chrono::milliseconds& budget) {
        return [&, self_ptr = &self, other_ptr = &other,
                budget_ptr = &budget](std::chrono::milliseconds timeout) {
            *budget_ptr = timeout;
            std::unique_lock<std::mutex> lock(mutex);
            *self_ptr = true;
            cv.notify_all();
            return cv.wait_for(lock, timeout, [other_ptr] { return *other_ptr; });
        };
    };

    const bool both = run_flush_barrier_pair(
        make_wait(first_started, second_started, first_budget),
        make_wait(second_started, first_started, second_budget), std::chrono::milliseconds(200));

    EXPECT_TRUE(both) << "both waits must observe the other one running (parallel dispatch)";
    // 并行不等于「把预算对半分」：两个等待各自拿到完整 timeout，总上界才是 1×timeout。
    EXPECT_EQ(first_budget, std::chrono::milliseconds(200));
    EXPECT_EQ(second_budget, std::chrono::milliseconds(200));
}

TEST(LoginFlushBarrierPair, ReturnsFalseWhenEitherWaitFails) {
    // 任一库超时 = 屏障整体失败（调用方照常推进 Ready 并只发一条 ERROR 通知）。
    EXPECT_FALSE(run_flush_barrier_pair([](std::chrono::milliseconds) { return false; },
                                        [](std::chrono::milliseconds) { return true; },
                                        std::chrono::milliseconds(50)));
    EXPECT_FALSE(run_flush_barrier_pair([](std::chrono::milliseconds) { return true; },
                                        [](std::chrono::milliseconds) { return false; },
                                        std::chrono::milliseconds(50)));
    EXPECT_TRUE(run_flush_barrier_pair([](std::chrono::milliseconds) { return true; },
                                       [](std::chrono::milliseconds) { return true; },
                                       std::chrono::milliseconds(50)));
}
