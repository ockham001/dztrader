#ifndef DZTRADER_CTP_TD_QUERY_CHANNEL_H_
#define DZTRADER_CTP_TD_QUERY_CHANNEL_H_

// QueryChannel: 账户会话的查询通道与运行期刷新职责（#977 / ADR 0089 决策 1/2/3）。
//
// 职责:
// - QueryPacer / QueryLane（查询闸门：1 笔在途 + 最小发送间隔；运行期按需查询调度）
// - 全部 ReqQry* 的发送（ReqQryInstrument / ReqQryInvestorPosition / ReqQryTradingAccount /
//   ReqQrySettlementInfo / ReqQryTransferSerial）与发送节奏（pacer 闸门 / 延后）、在途请求号、
//   查询代际快照
// - 运行期资金刷新与转账流水查询的置脏 / 合并 / 唤醒调度、10s 超时、有界退避与失败限频通知
//
// 边界（ADR 0089 决策 2 / spec #972）:
// - 登录链仍决定何时发起哪一步查询；登录阶段看门狗（合约加载 / 资金 / 结算单查询）、
//   -3 流控重试与失败出口属于登录链（#978 起随登录链迁入 LoginFlow）。本组件负责发送、
//   流控、在途号与查询代际。
// - 持仓查询的响应累加 / 重试与超时状态按 #976 票面留在 PositionBook；发送与流控经本组件。
// - 响应数据解析与领域状态归各自业务组件；本组件只提供在途号匹配与通道状态收口。
// - 无 AccountSession 回指、无跨组件私有成员访问、无虚接口、无事件总线、无新增每事件
//   std::function（仅沿用既有通知缝与查询时钟测试缝）。

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include <ThostFtdcTraderApi.h>

#include <dztrader/core/timer_queue.h>

#include "td/td_notify_types.h"
#include "td/td_query_lane.h"
#include "td/td_query_pacer.h"
#include "td/td_state.h"

namespace dztrader::ctp {

/// 账户会话的查询通道与运行期刷新组件（普通具体类）。
class QueryChannel {
public:
    using QueryClockFn = std::function<QueryPacer::TimePoint()>;

    /// 组合根注入的跨域依赖（ADR 0089 决策 3：引用/指针，全部由 AccountSession 持有并传入）。
    struct Dependencies {
        const std::string& account_id;             ///< 日志与定时器 tag 维度
        const std::string& broker_id;              ///< 转账流水查询 BrokerID
        CThostFtdcTraderApi*& api;                 ///< 会话当前 API（open/disconnect 会改）
        dztrader::core::TimerQueue& timer_queue;   ///< 延后 / 重试 / 超时 / lane 唤醒定时器
        int32_t& request_id;                       ///< 会话级 CTP nRequestID 递增计数器
        const uint64_t& generation;                ///< 会话代际（定时器回调失效检查）
        const std::shared_ptr<void>& alive_token;  ///< 存活令牌（定时器弱引用检查）
        TdStateMachine& state_machine;             ///< 运行期置脏 / 调度 / 迟到响应的 Ready 守卫
        const TdNotifyFn& notify;  ///< 既有通知缝沿用（运行期失败通知），空 = 仅日志
    };

    explicit QueryChannel(Dependencies deps);

    // === 配置与查询时钟（组合根公开入口转发） ===
    /// 更新查询通道最小发送间隔（契约 td-config `qry_min_interval_ms`，ADR 0055）。
    void set_min_interval(std::chrono::milliseconds interval);
    /// 测试注入查询时钟（空 = 生产 `steady_clock`）。
    void set_query_clock(QueryClockFn clock);

    // === 发送闸门（ADR 0055 决策 1） ===
    /// pacer 不允许立即发送时，把 retry 用 TimerQueue 延后到最早合法时刻（绝对时间，
    /// 无轮询），返回 true 表示已延后（调用方应 return）；回调带代际/存活检查。
    bool defer_query_if_pacer_busy(const std::function<void()>& retry, std::string_view query_name);

    // === 全部 ReqQry* 的发送（发送节奏由调用方先经发送闸门；本方法负责在途号 / 代际 / 发送登记）
    // ===
    /// 发送合约查询；返回 CTP 返回码（0 = 已接受并登记在途，非 0 = 已清在途号）。
    [[nodiscard]] int send_instrument_query();
    /// 发送持仓查询；返回 CTP 返回码（0 = 已接受并登记在途；非 0 = 保留在途号，在途退出由
    /// PositionBook 的失败出口统一 `note_position_query_done()`）。
    [[nodiscard]] int send_position_query();
    /// 发送持仓明细查询（ADR 0092 Amend）；返回 CTP 返回码（0 = 已接受并登记在途；
    /// 非 0 = 保留在途号，由 PositionBook 的降级出口 `note_position_detail_query_done()` 收口）。
    [[nodiscard]] int send_position_detail_query();
    /// 发送登录收尾资金查询；返回 CTP 返回码（0 = 已接受并登记在途，非 0 = 已清在途号）。
    [[nodiscard]] int send_login_trading_account_query();
    /// 发送结算单查询；返回 CTP 返回码（0 = 已接受并登记在途，非 0 = 已清在途号）。
    [[nodiscard]] int send_settlement_query();

    // === 在途请求号 / 查询代际（响应匹配与 OnRspError 路由） ===
    [[nodiscard]] bool query_generation_current() const noexcept {
        return query_gen_ == generation_;
    }
    /// 发起查询时快照会话代际（结算确认发送点也同步该快照，与各查询发送点同口径）。
    void snapshot_query_generation() noexcept { query_gen_ = generation_; }
    [[nodiscard]] int instrument_request_id() const noexcept {
        return instrument_query_request_id_;
    }
    [[nodiscard]] int position_request_id() const noexcept { return position_query_request_id_; }
    [[nodiscard]] int position_detail_request_id() const noexcept {
        return position_detail_query_request_id_;
    }
    [[nodiscard]] int login_account_request_id() const noexcept {
        return account_query_request_id_;
    }
    [[nodiscard]] int runtime_account_request_id() const noexcept {
        return runtime_account_request_id_;
    }
    [[nodiscard]] int settlement_request_id() const noexcept {
        return settlement_query_request_id_;
    }
    [[nodiscard]] int runtime_transfer_serial_request_id() const noexcept {
        return runtime_transfer_serial_request_id_;
    }

    // === 在途收口（响应 is_last / 失败；幂等） ===
    /// 合约查询收口：退出在途并清在途号。
    void finish_instrument_query() noexcept;
    /// 登录资金查询收口：退出在途并清在途号。
    void finish_login_account_query() noexcept;
    /// 结算单查询收口：退出在途并清在途号。
    void finish_settlement_query() noexcept;
    /// 持仓查询收口：退出在途（在途号保留到下一次发送 / 通道复位，与拆分前一致）。
    void note_position_query_done() noexcept;
    /// 持仓明细查询收口：退出在途（在途号保留到下一次发送 / 通道复位）。
    void note_position_detail_query_done() noexcept;

    // === 运行期资金刷新与转账流水查询调度（ADR 0055 决策 2） ===
    /// 运行期资金刷新：事件置脏（仅 Ready；登录缓冲/重放/未就绪不置脏）。
    /// @return true = 已置脏；false = 非 Ready 忽略
    bool mark_fund_refresh_dirty();
    /// 运行期转账流水查询：事件置脏（仅 Ready；与资金刷新同构、共用 lane 脏序号合并）。
    bool mark_transfer_serials_dirty();
    /// 运行期查询调度驱动（lane 定时器回调；测试可直接调用以注入确定时序）。
    void pump_query_lane();
    /// 断线 / 重连 / 登出复位：取消运行期定时器、清在途号、复位 pacer/lane（幂等）。
    void reset();
    /// 测试夹具：立即触发运行期资金查询 10s 超时路径（生产由 TimerQueue 触发）。
    void expire_runtime_query_timeout_for_test();
    /// 测试夹具：立即触发运行期转账流水查询 10s 超时路径（生产由 TimerQueue 触发）。
    void expire_transfer_serial_query_timeout_for_test();

    // === 运行期响应通道状态收口（组合根在响应数据解析 / 持久化后调用） ===
    /// 该 request_id 是否为该种类的运行期在途请求。
    [[nodiscard]] bool matches_runtime_request(QueryKind kind, int request_id) const noexcept;
    /// 该 request_id 是否为登录收尾资金查询的在途请求。
    [[nodiscard]] bool matches_login_account_request(int request_id) const noexcept;
    /// 运行期在途收口（响应收口 / 失败前）：取消 10s 超时并清在途号。
    void finish_runtime_request(QueryKind kind) noexcept;
    /// 运行期响应成功收口：退出在途、清尝试次数；发送后置脏则继续待查。
    void note_runtime_response(QueryKind kind);
    /// 运行期响应失败收口：进入退避 / 耗尽通知（含限频失败通知）。
    void note_runtime_failure(QueryKind kind);
    /// 离开 Ready（登出 / 日切）后的迟到运行期响应：复位通道，不写表不推帧。
    void abandon_runtime_query(QueryKind kind);

private:
    void schedule_query_lane_pump();
    void send_runtime_trading_account(QueryKind kind, QueryPacer::TimePoint now);
    void send_runtime_transfer_serial(QueryKind kind, QueryPacer::TimePoint now);
    void on_runtime_query_timeout(int request_id, QueryKind kind);
    void handle_runtime_query_failure(QueryKind kind);
    void notify_runtime_fund_failure();
    void notify_runtime_transfer_serial_failure();
    void cancel_runtime_query_timeout();
    void cancel_runtime_transfer_serial_query_timeout();
    [[nodiscard]] QueryPacer::TimePoint query_now() const;

    // === 注入依赖 ===
    const std::string& account_id_;
    const std::string& broker_id_;
    CThostFtdcTraderApi*& api_;
    dztrader::core::TimerQueue& timer_queue_;
    int32_t& request_id_;
    const uint64_t& generation_;
    const std::shared_ptr<void>& alive_token_;
    TdStateMachine& state_machine_;
    const TdNotifyFn& notify_;

    // === 查询通道自有状态（原 AccountSession 字段原样搬移） ===
    /// CTP 查询闸门（ADR 0055 决策 1）：登录链查询与运行期资金刷新共用
    /// 「同一时刻至多 1 笔在途 + 任意两笔发送间隔 >= 最小间隔」。
    QueryPacer pacer_;
    /// 运行期按需查询调度（ADR 0055 决策 2；#458 已接入运行期资金刷新触发源）。
    QueryLane lane_;
    /// 查询链代际（终检发现 1）：每次查询发起时快照 generation_，响应处理校验
    /// query_gen_ == generation_ 才继续 — 断连重连后旧会话迟到的查询响应一律丢弃。
    uint64_t query_gen_ = 0;
    /// 各查询链在途请求 id（响应匹配 + OnRspError 路由；0 = 未在途）。
    int instrument_query_request_id_ = 0;
    /// 持仓查询在途请求 id（#976 起重试/超时状态在 PositionBook，在途号归本组件）。
    int position_query_request_id_ = 0;
    /// 持仓明细查询在途请求 id（ADR 0092 Amend；在途/重试状态在 PositionBook）。
    int position_detail_query_request_id_ = 0;
    int account_query_request_id_ = 0;
    /// 运行期资金查询在途 request id（0 = 未在途；与登录链共用请求计数器）。
    int runtime_account_request_id_ = 0;
    /// 运行期转账流水查询在途 request id（0 = 未在途；与资金刷新共享 pacer/lane）。
    int runtime_transfer_serial_request_id_ = 0;
    /// 结算单查询在途 request id（0 = 未在途）。
    int settlement_query_request_id_ = 0;
    /// 运行期资金查询 10s 超时定时器 id。
    dztrader::core::TimerQueue::TimerId runtime_account_timeout_timer_id_ = 0;
    /// 运行期转账流水查询 10s 超时定时器 id。
    dztrader::core::TimerQueue::TimerId runtime_transfer_serial_timeout_timer_id_ = 0;
    /// lane 唤醒定时器 id（tag 去重，绝对时间）。
    dztrader::core::TimerQueue::TimerId query_lane_timer_id_ = 0;
    /// 已排 lane 定时器的目标时刻（用于热路径避免每笔回报重排同一定时器）。
    QueryPacer::TimePoint query_lane_timer_deadline_{};
    /// 运行期失败通知上次发出时刻（单调秒；-1 = 尚未发过）。
    int64_t runtime_failure_notify_last_s_ = -1;
    /// 运行期转账流水失败通知上次发出时刻（独立 5 分钟窗口；-1 = 尚未发过）。
    int64_t runtime_transfer_serial_failure_notify_last_s_ = -1;
    /// 测试注入的查询时钟（空 = 生产 `steady_clock`）。
    QueryClockFn query_clock_;
};

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_QUERY_CHANNEL_H_
