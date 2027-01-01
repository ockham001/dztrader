#ifndef DZTRADER_CTP_TD_POSITION_BOOK_H_
#define DZTRADER_CTP_TD_POSITION_BOOK_H_

// PositionBook: 账户会话的持仓与基准职责（#976 / ADR 0089 决策 1/2/3）。
//
// 职责:
// - 持仓集合与 PositionHolding 操作（委托回报 / 成交 / 日切迁移 / 预冻结与释放 / 冻结推帧）
// - 持仓查询累加器（同 (instrument, direction) 多行合并）与基准重建（diff 推帧 / 全平零帧 /
//   活动委托重灌 / PositionRebuild 全量重灌落库）
// - 持仓基准就绪状态与断线/重连复位
// - 持仓查询重试与超时状态（重试预算 / 退避定时 / 单次尝试看门狗 / 失败出口）
//
// 订单侧（#979 起为 OrderManager）经组合根传入的方法参数发起预冻结/释放并消费持仓变更；
// 持仓重建所需的活动委托由调用方传入只读 `ReportFilter`（本组件不持有过滤器引用）。本组件持有组合根
// 注入的依赖引用/指针（ADR 0089 决策 3），无 AccountSession 回指、无跨组件私有成员访问、
// 无虚接口、无事件总线；仅保留一个登录阶段一次性完成回调（持仓明细异步降级收口，不在每事件
// 路径上）以驱动下一笔查询。持仓帧写出与持久化经注入的 event_writer / persist 完成。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <ThostFtdcTraderApi.h>

#include <dztrader/core/timer_queue.h>
#include <dztrader/shm/writer.h>
#include <dztrader/structs.h>

#include "td/td_account_session_pure.h"
#include "td/td_ctp_mapping.h"
#include "td/td_events.h"
#include "td/td_login_finalize.h"
#include "td/td_notify_types.h"
#include "td/td_order_plan.h"
#include "td/td_persist_coordinator.h"
#include "td/td_position.h"
#include "td/td_query_channel.h"
#include "td/td_report_filter.h"
#include "td/td_state.h"

namespace dztrader::ctp {

/// 账户会话的持仓与基准组件（普通具体类；无虚接口、无 AccountSession 回指、无事件总线）。
class PositionBook {
public:
    /// 组合根注入的跨域依赖（ADR 0089 决策 3：引用/指针，全部由 AccountSession 持有并传入）。
    struct Dependencies {
        const std::string& account_id;  ///< 日志与持久化维度
        const int32_t& trading_day;     ///< 会话交易日（持仓帧 date / 查询过滤值）
        /// 合约表只读视图（套利/组合判定、exchange 回退、合约乘数）
        const std::unordered_map<std::string, InstrumentBrief>& instruments;
        shm::MultiWriter& event_writer;            ///< 持仓帧写出
        dztrader::core::TimerQueue& timer_queue;   ///< 查询重试 / 超时定时器
        uint64_t& seq_counter;                     ///< 会话级 seq 递增计数器
        const uint64_t& generation;                ///< 会话代际（定时器回调失效检查）
        const std::shared_ptr<void>& alive_token;  ///< 存活令牌（定时器弱引用检查）
        CThostFtdcTraderApi*& api;                 ///< 会话当前 API（open/disconnect 会改）
        TdStateMachine& state_machine;             ///< 持仓查询失败出口（on_position_query_failed）
        LoginFinalizer& finalizer;                 ///< 登录收尾状态机（阶段判定 / 持仓完成与失败）
        const TdNotifyFn& notify;     ///< 既有通知缝沿用（td_notify_types.h），空 = 仅日志
        PersistCoordinator& persist;  ///< 持仓单行 upsert / 整组重灌落库
        QueryChannel& query_channel;  ///< 查询通道（发送闸门 / 在途号 / 查询代际）
        UnknownEnumCounts& unknown_enum_counts;  ///< 未知方向上报计数（共享事实）
        int64_t& unknown_enum_last_report_s;     ///< 未知枚举限频窗口（共享事实）
        int64_t unknown_enum_report_interval_s;  ///< 未知枚举通知最小间隔（秒）
    };

    explicit PositionBook(Dependencies deps);

    // === 持仓集合与 PositionHolding 操作 ===
    /// 确保 holdings_ 中存在该合约的 PositionHolding (缺则创建).
    /// exchange_hint 为空时回退查合约表.
    PositionHolding* ensure_holding(const std::string& instrument_id,
                                    const std::string& exchange_hint = {});

    /// 查现有持仓, **不创建**（缺则返回 nullptr）。
    ///
    /// 与 `ensure_holding` 的区别在「没有该合约持仓」时的副作用：创建一条 `volume=0` 的
    /// 空持仓会让 `push_position` 写出/落库一行**幽灵持仓**（`positions` 表按方向 upsert）。
    /// 只读语义的路径（如「释放一个可能根本不存在的预冻结」）必须走本函数。
    PositionHolding* find_holding(const std::string& instrument_id) noexcept {
        const auto it = holdings_.find(instrument_id);
        return it != holdings_.end() ? &it->second : nullptr;
    }

    /// 该合约是否为套利 / 组合合约 (product_class == dztrader::ProductClass::Spread).
    /// 组合合约不参与持仓统计 (ADR 0049 决策 6): 持仓查询行 / 成交 / 委托冻结一律跳过;
    /// 合约表未命中 (未加载) 返回 false —— 按普通合约处理, 不猜.
    bool is_spread_instrument(const std::string& instrument_id) const;

    /// 委托回报驱动持仓冻结重算（原 on_rtn_order 的持仓分支）：
    /// 确保持仓 → `apply_order` → 两侧变更按方向推帧。
    void apply_order_update(const ActiveOrderUpdate& upd, const std::string& exchange_hint);

    /// 成交回报驱动持仓增量（原 on_rtn_trade 的持仓分支）：
    /// 确保持仓 → `apply_trade` → 两侧变更按方向推帧。
    void apply_trade(const dztrader::TradeReport& trade);

    /// 对每个 PositionHolding 执行跨日迁移 (today->yd, 清挂单冻结), 变化侧按增量规则推帧/落库
    /// (原 set_trading_day 的 holdings 循环).
    void on_day_switch();

    /// 预留持仓表容量（装载期一次性预留，避免逐条插入反复 rehash；`clear()` 不缩桶）。
    void reserve_holdings(size_t count) { holdings_.reserve(count); }

    /// 当前持仓表桶数（测试夹具用于证伪「装载前预留」）。
    size_t holding_bucket_count() const noexcept { return holdings_.bucket_count(); }

    // === 本地预冻结 / 释放 / 冻结推帧 ===
    /// **本地预冻结**（#582）：把一条即将发出的 leg 写进该合约的活动委托表。
    ///
    /// `place_order` 在 `ReqOrderInsert` **之前**逐 leg 调用它 —— 这一刻柜台可能已受理但
    /// 回报还没到（可能几十毫秒）。这段窗口里如果不冻，第二个平仓请求查到的可用量还没扣掉
    /// 第一笔，于是它按偏大的可用量算出 leg 并被柜台以「平仓不足」拒掉（本票要消除的竞态）。
    /// 放在发送之前而不是 `ret == 0` 之后，是因为等待发送结果本身就在那个窗口里。
    ///
    /// 三个前置条件由调用方保证（都不在本函数里重复判断）：
    /// - 会话 Ready（`place_order` 已门禁）；
    /// - `position_baseline_ready_`（基准查询前没有可冻的持仓口径，与 `on_rtn_order` 同门）；
    /// - 非套利/组合合约（持仓行本身不入账，冻结推导只对单腿合约有意义，同 `on_rtn_order`）。
    ///
    /// 开仓与未知开平不冻结（由 `PositionHolding::apply_pre_freeze` 决定），因此多笔开仓
    /// 可以并发提交。
    ///
    /// @param holding 该合约的持仓对象（`nullptr` = 会话尚无该合约持仓，无可冻）
    /// @param order_ref 该 leg 的柜台 `OrderRef`（内部按 CTP 12 位补零形态归一化）
    /// @param leg 该 leg 的拆单决策（方向 / 真实开平 / 手数 —— 与发往柜台的报文同源）
    void pre_freeze_leg(PositionHolding* holding,
                        const std::string& order_ref,
                        const PlannedLeg& leg);

    /// **撤销预冻结**（#582）：按 `order_ref` 释放该 leg 的冻结。
    ///
    /// 两条调用路径，都是「这个 leg 不会有真实委托在柜台上」的情形：
    /// 1. `ReqOrderInsert` 返回非 0（发送失败）；
    /// 2. 柜台/交易所拒单（`on_rsp_order_insert` / `on_err_rtn_order_insert`）——
    ///    拒单不走 `OrderStatus` 状态机（ADR 0067 决策 6），所以 `apply_order` 永远见不到它，
    ///    必须在这里显式释放，否则冻结永久残留。
    ///
    /// 只删该 `order_ref` 一条 —— 同父单其它 leg 已真实发出，它们的冻结必须留着。
    /// 未登记的 `order_ref` 是无操作（幂等），两条拒单路径先后到达同一条也不会重复释放。
    void release_pre_freeze(PositionHolding* holding, const std::string& order_ref);

    // === 持仓查询响应 / 重试 / 失败出口 ===
    /// 持仓查询响应收口（原 on_rsp_qry_investor_position 主体）：
    /// 登录收尾阶段一 (spec §4.2 查询链路响应侧): 逐行累加 (同 key 多行合并), is_last 收口应用 —
    /// 聚合模型 diff 推帧 / 全平零帧 / 活动委托重灌 / PositionRebuild 全量重灌落库.
    /// 失败按有限重试处理 (ADR 0049 决策 3); 成功后才发起资金查询 (CTP 流控串行).
    /// @param report_filter 重放过滤器只读视图（活动委托 / 冻结重建源，由调用方传入）
    /// @return true = 持仓阶段完成（已 `on_position_done`），调用方应发起资金查询；否则 false
    bool handle_query_response(const OnRspQryInvestorPositionField& f,
                               const ReportFilter& report_filter);

    /// 持仓明细查询响应收口（ADR 0092 Amend）：`is_last` 无错且与聚合快照对账一致时按
    /// 逐笔批次覆盖建桶；任一环节失败（错误分片 / 超时 / 行不合规 / 量或成本对账不一致 /
    /// 明细缺失）则回退聚合批次（WARN 留证，不阻塞登录）。
    /// @return true = 持仓阶段完成（已 `on_position_done`），调用方应发起资金查询；否则 false
    bool handle_detail_response(const OnRspQryInvestorPositionDetailField& f,
                                const ReportFilter& report_filter);

    /// 发起基准持仓查询链 (登录收尾阶段一, CTP 流控串行): 重置重试预算后开始首次尝试.
    void req_qry_investor_position();

    /// OnRspError 命中在途持仓查询时的错误收口（原 handle_query_error_position）.
    void handle_query_error(int ctp_request_id, int error_id, const std::string& error_msg);

    // === 状态与查询通道复位（组合根 / 测试小接口） ===
    /// 最近一轮持仓查询是否成功 (未知方向使整轮快照不可信时置 false; 资金行守卫读它).
    bool query_ok() const noexcept { return position_query_ok_; }
    /// 持仓基准是否就绪（首个成功查询应用后置位; 断线/重登清空）.
    bool baseline_ready() const noexcept { return position_baseline_ready_; }
    /// 当前持仓查询的 CTP request_id（0 = 无在途）.
    int query_request_id() const noexcept {
        if (position_query_stage_ == PositionQueryStage::kDetail &&
            query_channel_.position_detail_request_id() != 0) {
            return query_channel_.position_detail_request_id();
        }
        return query_channel_.position_request_id();
    }
    /// 测试夹具：同时置/清持仓查询成功与基准就绪标志（原 enter_ready_for_test 两行）.
    void set_ready_for_test(bool position_ok);
    /// 登录/重连/日切进入持仓查询前复位（原 on_rsp_qry_instrument is_last 的 position 复位）.
    void reset_for_login_query();
    /// 断线：持仓基准失效、在途查询作废（原 disconnect 两行复位）.
    void on_disconnect();
    /// 前置断开：持仓相关全部复位并清空持仓表（原 on_front_disconnected 的复位块）.
    void on_front_disconnected();
    /// 取消本组件持有的三个定时器（重试 / 超时 / 持仓明细超时）.
    void cancel_query_timers();
    /// 登录阶段完成回调（由 LoginFlow 构造期注入；异步降级收口后推动资金查询）。
    void set_position_stage_done_callback(std::function<void()> cb) {
        position_stage_done_cb_ = std::move(cb);
    }
    /// 测试夹具：缩短持仓明细查询看门狗时长（生产由 TimerQueue 按 10s 触发）。
    void set_position_detail_query_timeout_for_test(std::chrono::seconds timeout) {
        position_detail_timeout_ = timeout;
    }

private:
    /// 登录基准查询阶段：kAggregate 等聚合响应，kDetail 等明细响应（或明细降级收口）。
    enum class PositionQueryStage : uint8_t {
        kIdle = 0,
        kAggregate = 1,
        kDetail = 2,
    };
    /// 一条持仓明细行的内部映射（仅保留成本批次需要的字段 + 对账证据）。
    struct PositionDetailRow {
        std::string instrument_id;
        int8_t direction = 0;
        int32_t open_date =
            0;  // dztrader::Date；解析失败时为 dztrader::Date::INVALID.days_since_epoch()
        std::string trade_id;
        char hedge_flag = '\0';
        char trade_type = '\0';
        int64_t volume = 0;
        double open_price = 0.0;
        size_t arrival_order = 0;
    };

    /// 持仓查询累加器 (同一 (instrument, direction) 多行合并; 仅主线程).
    struct PositionQueryKey {
        std::string instrument_id;
        int8_t direction = 0;
        bool operator==(const PositionQueryKey&) const = default;
    };
    struct PositionQueryKeyHash {
        size_t operator()(const PositionQueryKey& k) const noexcept {
            size_t h = std::hash<std::string>{}(k.instrument_id);
            h ^= static_cast<size_t>(static_cast<uint8_t>(k.direction)) + 0x9e3779b9u + (h << 6) +
                 (h >> 2);
            return h;
        }
    };
    /// 单个成本桶（今仓或昨仓）的聚合金额. 金额换算成均价需除以 `volume × volume_multiple`.
    struct PositionQueryBucket {
        int64_t volume = 0;
        double position_cost = 0.0;  // Σ PositionCost（持仓成本，逐日盯市）
        double open_cost = 0.0;      // Σ OpenCost（开仓成本，实际开仓价）
    };
    struct PositionQueryAgg {
        std::string exchange_id;  // 查询行自带 (holding 交易所回退来源)
        int64_t volume = 0;
        int64_t yd = 0;
        PositionQueryBucket today;      // 今仓桶
        PositionQueryBucket yd_bucket;  // 昨仓桶
        double volume_multiple = 0.0;   // 合约乘数 (均价换算: cost / (volume * multiple))
        int64_t ctp_frozen = 0;         // LongFrozen+ShortFrozen, 仅冻结对账 WARN
    };
    /// 成本桶金额 → 两套均价（唯一换算；量或乘数非正时留 0）。
    static PositionPricePair bucket_price_pair(const PositionQueryBucket& bucket,
                                               double volume_multiple) noexcept;

    /// 用 PositionHolding 单方向状态填充 dztrader::PositionInfo (account/trading_day/seq).
    void fill_position_info(dztrader::PositionInfo& pos,
                            const PositionHolding& h,
                            dztrader::Direction dir);

    /// 推 dztrader::FRAME_POSITION_INFO (2002): 分配 seq + 更新方向 seq + 可选持久化单行 upsert.
    void push_position(PositionHolding& h, dztrader::Direction dir, bool persist = true);

    /// is_last 收口: 应用本轮查询累加器 (diff 推帧/零帧/活动委托重灌/PositionRebuild).
    void apply_position_query(const ReportFilter& report_filter);

    /// 把一次冻结变更按方向推 `POSITION_INFO`（`apply_pre_freeze` / `release_freeze` 共用）。
    /// 无变更时什么都不做 —— 契约 §3 要求「未变化不推不落」。
    void push_freeze_change(PositionHolding& h, const SideChange& change);

    /// 发起一次基准持仓查询尝试 (首次或重试; 由 req_qry_investor_position 与重试定时器调用).
    void req_qry_investor_position_once();

    /// 开始逐笔明细查询（聚合快照成功后）：pacer 忙则延后；发送失败直接回退聚合。
    /// @return true = 发送失败已同步降级完成（持仓阶段已完成）；false = 明细查询在途/已延后
    bool begin_position_detail_query(const ReportFilter& report_filter);
    /// 发起一次持仓明细查询发送（首次或 pacer 延后到点）；异步失败走降级 + 完成回调。
    void req_qry_position_detail_once();
    /// 取消持仓明细查询超时定时器。
    void cancel_position_detail_timeout_timer();
    /// 复位持仓明细查询的累加行 / 批次 / 粘滞标记 / 看门狗（不改变 position_query_stage_）。
    void reset_position_detail_state();
    /// 明细不可用时的统一降级收口：WARN + 聚合快照应用 + 基线就绪 + 收尾推进。
    /// 不调用完成回调（异步调用方负责调用；同步响应路径由返回值通知 LoginFlow）。
    void finish_position_query_fallback(const ReportFilter& report_filter,
                                        std::string_view log_reason);
    /// 明细查询超时收口（TimerQueue 到点触发）。
    void on_position_detail_timeout();
    /// 明细响应行与聚合快照对账，产出 (instrument, direction) → 逐笔批次；对账失败的
    /// key 不入表（由应用侧回退聚合批次）。
    std::unordered_map<PositionQueryKey, PositionSideLots, PositionQueryKeyHash>
    reconcile_position_detail();

    /// 一次基准持仓查询尝试失败: 预算内退避重试 (kPositionQueryMaxRetries /
    /// kPositionQueryRetryInterval), 预算用尽则判本次登录失败 —— 停在
    /// `PositionQueryFailed` (8/10「持仓查询失败」)、写 last_error、推 ERROR 通知,
    /// 且不排任何定时器 (ADR 0049 决策 3; 失败态见 #790).
    ///
    /// 失败判据 (ADR 0049 决策 3; 判定分散在执行侧, 本函数只统一做计数/重试/停住):
    /// - `ReqQryInvestorPosition` 返回非 0 (含 -3 流控, 同样计入预算);
    /// - `is_last` 带错误 (`rsp_info` 存在且 `ErrorID != 0`; 缺少 `rsp_info` 不是错误, #885);
    /// - 任一分片带错误 (粘滞标记, 不被后续干净分片覆盖);
    /// - 单次尝试超时 (kPositionQueryTimeout);
    /// - 未知方向使整轮快照不可信 (等价「查询结果不可用」).
    /// 「查不到」不是失败: `is_last` 无错且零行 = 成功, 不经过本函数.
    /// @param code 失败原因码 (position_rejected / position_timeout)
    /// @param message 用户可读原因 (中文; 进 last_error.message 与失败通知)
    /// @param log_reason 英文简短原因 (仅日志; 不是判据)
    /// @param error_id CTP ErrorID (OnRspError 无 rsp_info 时为 -1; 超时 / 发送被拒 / 未知方向传 0)
    void on_position_query_attempt_failed(TdFailureCode code,
                                          std::string message,
                                          std::string_view log_reason,
                                          int error_id = 0);

    /// 重试预算用尽的通知 (ERROR + popup=true; 文案见 position_query_failed_message).
    void notify_position_query_failed(TdFailureCode code,
                                      const std::string& reason,
                                      int error_id = 0);

    /// 取消基准持仓查询的重试定时器 (查询成功 / 重试耗尽 / 断连时清理, 不留残留定时器).
    void cancel_position_query_retry_timer();

    /// 取消基准持仓查询单次尝试的超时定时器.
    void cancel_position_query_timeout_timer();

    // === 注入依赖（成员名保持与原 AccountSession 字段一致以便逐字搬移函数体） ===
    const std::string& account_id_;
    const int32_t& trading_day_;
    const std::unordered_map<std::string, InstrumentBrief>& instruments_;
    shm::MultiWriter& event_writer_;
    dztrader::core::TimerQueue& timer_queue_;
    uint64_t& seq_counter_;
    const uint64_t& generation_;
    const std::shared_ptr<void>& alive_token_;
    CThostFtdcTraderApi*& api_;
    TdStateMachine& state_machine_;
    LoginFinalizer& finalizer_;
    const TdNotifyFn& notify_;
    PersistCoordinator& persist_;
    QueryChannel& query_channel_;
    UnknownEnumCounts& unknown_enum_counts_;
    int64_t& unknown_enum_last_report_s_;
    int64_t unknown_enum_report_interval_s_;

    // === 自有状态（原 AccountSession 字段原样搬移） ===
    /// 持仓 map: instrument_id -> PositionHolding (设计 §6)
    std::unordered_map<std::string, PositionHolding> holdings_;

    std::unordered_map<PositionQueryKey, PositionQueryAgg, PositionQueryKeyHash>
        position_query_agg_;
    /// 基准就绪: 首个成功查询应用后置位; 断线清空. 无周期查询, 只在登录链重建.
    bool position_baseline_ready_ = false;
    /// 持仓查询在途 (同一时刻只允许一条查询链: CTP 在途查询流控只有 1 笔).
    bool position_query_in_flight_ = false;
    /// 每请求 token: 超时定时器只对其对应的查询生效 (防误清新查询的 in_flight).
    uint64_t position_query_token_ = 0;
    /// 本轮持仓查询明细组 (is_last 时由累加器物化, 供 PositionRebuild 重灌, spec §3.2).
    std::vector<dztrader::PositionInfo> position_query_group_;
    /// 登录基准查询阶段（聚合 / 明细 / 空闲）。
    PositionQueryStage position_query_stage_ = PositionQueryStage::kIdle;
    /// 本轮聚合快照已 is_last 封口（迟到/重复聚合分片不得改写）。
    bool position_aggregate_sealed_ = false;
    /// 本轮持仓明细累加行（is_last 收口对账）。
    std::vector<PositionDetailRow> position_detail_rows_;
    /// 对账成功后的逐笔批次（仅 is_last 应用前有值）。
    std::unordered_map<PositionQueryKey, PositionSideLots, PositionQueryKeyHash>
        position_detail_lots_;
    /// 明细阶段借用的重放过滤器（登录阶段内有效，收口后置空）。
    const ReportFilter* position_detail_report_filter_ = nullptr;
    /// 本轮明细查询出现过错误分片（粘滞）。
    bool position_detail_error_sticky_ = false;
    /// 本轮明细查询出现过不可用行（未知方向 / 非法日期 / 非正开仓价 / 重复键等）。
    bool position_detail_unusable_ = false;
    /// 明细查询超时 token（每次发送递增，迟到超时作废）。
    uint64_t position_detail_token_ = 0;
    /// 持仓明细查询超时定时器 id。
    dztrader::core::TimerQueue::TimerId position_detail_timeout_timer_id_ = 0;
    /// 持仓明细查询看门狗时长（测试可缩时；默认 10s）。
    std::chrono::seconds position_detail_timeout_{kPositionDetailQueryTimeout};
    /// 登录阶段完成回调（异步降级收口时推动资金查询）。
    std::function<void()> position_stage_done_cb_;
    /// 本轮是否已 enqueue PositionRebuild (幂等防御: 迟到的重复 is_last 不得用已消费的
    /// 空组再次重灌清空 DB).
    bool position_rebuild_consumed_ = false;
    /// 本轮持仓查询出现过读不懂的方向: 整轮快照不可信, is_last 时按查询失败处置
    /// (不改表、保留上次已知快照).
    bool position_query_unknown_direction_ = false;
    /// 本轮持仓查询收到过带 `rsp_info` 且 `ErrorID != 0` 的任意分片 (#790 / #885): 任一分片
    /// 命中即置, 后续干净分片**不得覆盖** —— 错误已经发生, 整轮结果的可用性已不可信。
    /// 空 `rsp_info` 不是错误信息, 不置本标记。
    bool position_query_error_sticky_ = false;
    /// 粘滞错误的 CTP ErrorID (仅来自带 `rsp_info` 且 `ErrorID != 0` 的分片;
    /// 默认 0 不会被该路径置位).
    int position_query_error_id_ = 0;
    /// 粘滞错误的中文原因 (进 last_error.message 与失败通知; 英文日志原因另传)。
    std::string position_query_error_message_;
    /// 最近一轮持仓查询是否成功 (未知方向使整轮快照不可信时置 false; 资金行守卫读它).
    bool position_query_ok_ = false;
    /// 基准查询已重试次数 (登录/重连链起点清零; 预算见 kPositionQueryMaxRetries).
    int position_query_retries_ = 0;
    /// 基准持仓查询重试定时器 id (失败后 3s 重试; 0 = 无挂起)
    dztrader::core::TimerQueue::TimerId position_query_retry_timer_id_ = 0;
    /// 基准持仓查询单次尝试的超时定时器 id (5 分钟; 响应/失败后取消)
    dztrader::core::TimerQueue::TimerId position_query_timeout_timer_id_ = 0;
};

// === 组合根与 PositionBook 共用的自由函数（同一逻辑只保留一份定义） ===

/// 上报一条回报里的未知枚举: 每个种类计一次数 + ERROR 日志 + notify_ui (popup=false)
/// (issue #367 上报口径). 只计数与通知, **不触发任何查询** (ADR 0049: 持仓无周期查询,
/// 未知枚举由运维可观测性承接, 不由"重查纠正"承接).
/// 通知按最小间隔限频 (interval_s): 未知枚举可能每条回报都带,
/// 逐条通知会刷爆前端通知环; 间隔内只计数与记日志.
/// 只记日志不猜值; 调用方已把对应字段落成 UNKNOWN.
void report_unknown_enum_sink(const UnknownEnumSink& unknown,
                              const std::string& account_id,
                              UnknownEnumCounts& counts,
                              int64_t& last_report_s,
                              const TdNotifyFn& notify,
                              int64_t interval_s);

/// 推送一条状态机通知（原 `AccountSession::push_notification` 的唯一实现）：
/// `!notif` 或 notify 为空时早退；notify 抛异常只记日志（prose 由调用点给定）。
/// 组合根与 PositionBook 的失败/事件通知共用本实现。
void push_session_notification(const std::optional<TdNotification>& notif,
                               const std::string& message,
                               std::string_view prose,
                               const std::string& account_id,
                               const TdNotifyFn& notify);

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_POSITION_BOOK_H_
