#ifndef DZTRADER_CTP_TD_LOGIN_FINALIZE_H_
#define DZTRADER_CTP_TD_LOGIN_FINALIZE_H_

// LoginFinalizer: 登录收尾状态机纯逻辑 (spec §4.2 登录完成协议).
// 无 CTP/SHM/DB 依赖, 可完全独立单测.
//
// 驱动: 合约加载完成后发起持仓/资金两查询 (CTP 流控 1 次/秒, 串行),
// 每个查询的 is_last 驱动对应 on_*_done.
// 收尾: 持仓查询成功 + 资金查询完结 才 can_reach_ready()==true.
// **持仓查询是登录成功的前置**——它建的是持仓基准, 没有基准就没有账 (ADR 0049
// 决策 3): 单次失败先由调用方按有限重试策略 (td_account_session_pure.h 的
// kPositionQueryMaxRetries / kPositionQueryRetryInterval) 重试, 重试耗尽后调
// on_position_failed() —— 本次登录终止, 停留 kQueryPosition, 不再进入收尾序列.
// 资金查询失败仍不阻塞 Ready (资金行只在持仓查询成功后写入, ADR 0045 决策 4).
// 收尾序列由 next() 线性推进:
//   kQueryPosition -> kQueryAccount -> kQuerySettlement -> kReplay -> kFlush -> kReady -> kDone
// #739 起在两笔基准查询之后、重放/flush 之前多一段结算单查询 (kQuerySettlement): 它**不阻塞
// Ready** —— 失败/超时由调用方按非致命处理 (WARN + popup=false 通知) 后照常调
// on_settlement_done() 推进; 归档任务在 kFlush 之前入队, 因此仍被 flush 屏障覆盖。
// kReady 前必经 kFlush —— 保证 LoginFlow（原 AccountSession）在调 on_settlement_query_done()
// (转 Ready, 状态机 QueryingSettlement -> Ready) 之前先执行 persist flush 屏障. Ready 的
// 语义是 "登录完成、可交易" (不承诺 DB 稳定): 屏障超时 5s 放行 Ready, 由 ERROR 通知表达
// 持久化降级 (ADR 0042 §5).
//
// run_flush_barrier: kFlush 阶段的屏障纯逻辑 (ADR 0042 §5). 超时只发 ERROR 通知
// 并返回 TimedOut, 由调用方照常推进 Ready —— 持久化降级不得阻塞交易.

#include <chrono>
#include <cstdint>
#include <functional>
#include <string_view>

#include "td/td_notify_types.h"  // TdNotifyFn (进程内通知唯一类型)

namespace dztrader::ctp {

/// 登录收尾阶段 (线性推进).
enum class Phase : uint8_t {
    kQueryPosition,    ///< 持仓查询发起/响应中
    kQueryAccount,     ///< 资金查询发起/响应中 (持仓完成后发起)
    kQuerySettlement,  ///< 结算单查询发起/响应中 (#739；两笔基准查询之后、重放之前)
    kReplay,           ///< 缓冲回报重放 (经过滤器)
    kFlush,            ///< persist flush 屏障 (排空后才允许 Ready)
    kReady,            ///< 状态机翻转 Ready (on_settlement_query_done)
    kDone,             ///< 收尾完成
};

// ============================================================================
// 登录 flush 屏障纯逻辑 (ADR 0042 §5: 5s 超时放行 Ready, 只发 ERROR 通知)
// ============================================================================

/// flush 屏障结果. 两者调用方都照常推进 Ready, 仅供日志/测试区分.
enum class FlushBarrierResult : uint8_t {
    Committed,  ///< 队列已排空且末批已提交
    TimedOut,   ///< 超时放行 (已发 ERROR 通知)
};

/// 等待 persist 排空 (返回 true = 末批已提交). timeout 为本次等待上限.
using FlushWaitFn = std::function<bool(std::chrono::milliseconds timeout)>;

/// 持久化通知回调 (别名到进程内唯一类型 TdNotifyFn).
/// 本头不 include writer 头: 保持登录收尾纯逻辑无 tdstore/CTP/SQLite 依赖, 可独立单测.
using FlushNotifyFn = TdNotifyFn;

/// 登录 flush 屏障: 等待 persist 排空. 超时发 ERROR 通知 (popup=true) 并返回 TimedOut
/// (调用方照常推进 Ready; ADR 0042 §5). 日志与通知正文**分离**：日志保持英文
/// `prose | k=v`（带 account_id）；通知正文是中文纯 prose（它进常驻 toast，不得内嵌
/// `| k=v`，review-checklist §2.6），账户维度由会话的 notify 回调写进 payload
/// （ADR 0080 决策 7），正文不重复账户号。notify 为空仅日志.
[[nodiscard]] FlushBarrierResult run_flush_barrier(const FlushWaitFn& wait_flushed,
                                                   std::chrono::milliseconds timeout,
                                                   const FlushNotifyFn& notify,
                                                   std::string_view account_id);

/// 并行等待两个 flush 屏障（#643 / ADR 0073 决策 6：拆库后「此前全部任务已提交」不再由
/// 单个哨兵覆盖，交易库与行情库各一个哨兵）。
///
/// 为什么并行而不是串行：串行最坏是 `2 × timeout`（两个库各自超时），登录速度直接翻倍；
/// 并行时总耗时由较慢的一个决定，上界仍是 `timeout` 量级。**不是**用「先等一个再等另一个，
/// 各自 timeout/2」——那会让两个库各只拿到一半预算。
///
/// 两组等待各自负责「入队自己的哨兵 + 等它被消费」；本函数只负责并发调度与结果合并。
/// @return 两者都返回 true 才 true（任一超时即屏障失败，调用方照常推进 Ready）。
[[nodiscard]] bool run_flush_barrier_pair(const FlushWaitFn& first,
                                          const FlushWaitFn& second,
                                          std::chrono::milliseconds timeout);

/// 收尾状态机. 调用方按 next() 推进并执行对应阶段的动作.
class LoginFinalizer {
public:
    LoginFinalizer() = default;

    /// 当前阶段. 初始 kQueryPosition.
    [[nodiscard]] Phase phase() const noexcept { return phase_; }

    /// 持仓查询成功: is_last 到达且无 ErrorID. **零行也算成功** (空账户合法).
    void on_position_done() noexcept;
    /// 持仓查询重试耗尽: 本次登录终止, 停留 kQueryPosition 且不再可收尾.
    void on_position_failed() noexcept;
    /// 本次登录是否已判定为「持仓基准查询失败」(重试耗尽).
    [[nodiscard]] bool position_failed() const noexcept { return position_failed_; }

    /// 资金查询完成 (is_last 或失败降级).
    void on_account_done() noexcept;
    /// 资金查询失败 (等价 done; 资金查询失败不阻塞 Ready).
    void on_account_failed() noexcept { on_account_done(); }

    /// 结算单查询收口 (#739): 成功 / 柜台拒绝 / 超时**都**调用 —— 该段失败非致命,
    /// 只影响结算单归档, 不影响 Ready。kQuerySettlement -> kReplay。
    void on_settlement_done() noexcept;

    /// 持仓查询成功 + 资金查询完结 才 true —— 持仓查询失败后恒 false.
    [[nodiscard]] bool can_reach_ready() const noexcept;

    /// 线性推进到下一阶段. 未满足前置 (两查询未齐 / 阶段顺序) 时停留当前阶段.
    /// 已到 kDone 后调用返回 kDone (不再回退).
    [[nodiscard]] Phase next() noexcept;

private:
    Phase phase_ = Phase::kQueryPosition;
    bool position_done_ = false;    ///< 持仓查询成功 (零行也算成功)
    bool position_failed_ = false;  ///< 持仓查询重试耗尽: 本次登录失败终态
    bool account_done_ = false;     ///< 资金查询已完结 (成功或失败降级)
};

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_LOGIN_FINALIZE_H_
