#ifndef DZTRADER_CTP_TD_ORDER_MANAGER_H_
#define DZTRADER_CTP_TD_ORDER_MANAGER_H_

// OrderManager: 账户会话的订单职责（#979 / ADR 0089 决策 1/2/3）。
//
// 职责:
// - 下单校验（枚举 / 就绪 / 暂停 / 合约表 / 风控 / 拆单规划）与逐 leg 发送
// - 单笔与批量撤单、逐 leg 撤单定位、撤单合规计数
// - 委托 / 成交回报与报单录入 / 撤单错误回报处理、重放过滤、父单聚合
// - 成交均价累计与刷新、待推委托回报合并队列
// - LoadingInstruments 期间的回放缓冲与重放
// - 合规计数 / 阈值预警 / 暂停交易状态、跨日登出请求、与回报相关的实时流 / 未知枚举统计
// - 订单侧向 PositionBook 发起预冻结 / 释放并消费持仓变更（PositionBook& 由组合根或
//   LoginFlow 以方法参数传入，不在本组件持有引用）
//
// 边界（ADR 0089 决策 3 / spec #972）:
// - 普通具体类；无虚接口、无 AccountSession 回指、无跨组件私有成员访问、无事件总线、
//   无新增每事件 std::function。
// - 共享会话事实（状态机、交易日、seq 计数器、合约表、通知缝、持久化与查询通道）由组合根
//   AccountSession 持有并按引用/指针注入；本组件不拥有它们的生命周期。
// - 订单映射 / 重放过滤器 / 成交均价 / 合规状态 / 回放缓冲等订单域状态由本组件持有，
//   组合根与测试入口只做薄转发。

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <ThostFtdcTraderApi.h>

#include <dztrader/shm/order_id_meta.h>
#include <dztrader/shm/writer.h>
#include <dztrader/structs.h>

#include "td/td_account_session_pure.h"
#include "td/td_compliance_stats.h"
#include "td/td_ctp_mapping.h"
#include "td/td_day_load.h"
#include "td/td_events.h"
#include "td/td_notify_types.h"
#include "td/td_order_plan.h"
#include "td/td_persist_coordinator.h"
#include "td/td_persist_records.h"
#include "td/td_query_channel.h"
#include "td/td_report_filter.h"
#include "td/td_state.h"

namespace dztrader::ctp {

/// 撤单处置结果（#583 / ADR 0067 决策 5）。
///
/// 语义是「td 对这笔撤单请求**做了什么**」，**不是**柜台的受理结果：柜台是否接受由随后的
/// `ORDER_REPORT` 体现（正常转 `CANCELLED`，撤单在途被成交吃掉则落 `ALL_TRADED` 等，
/// 契约 td-order「撤单定位语义」）。
///
/// 为什么必须是三态：AUTO 拆单后一个父单有 N 条 leg，撤单要对**每条未终态 leg** 各发一次
/// 请求（ADR 0067 决策 3/5）。bool 把「全部发出」与「部分 leg 本地失败」混成同一个 false，
/// 调用方无法区分「用户点了个已结束的单」（正常）和「有 leg 没撤出去」（要排查/告警）。
///
/// 公开 C API `dz_cancel_order` **不受影响**，仍是 bool —— 它表达「帧是否写入事件通道」，
/// 与柜台受理和本枚举都无关（策略侧语义不变）。
enum class CancelOutcome : uint8_t {
    /// 该父单有未终态 leg，且全部撤单请求都已发出（柜台受理与否见 ORDER_REPORT）。
    AllSent = 0,
    /// 该父单有未终态 leg，但**不是全部**请求都发了出去：某条 leg 缺定位上下文 / 定位字段
    /// 不可用 / `ReqOrderAction` 返回非 0 / 执行环境缺失（`api_` 为空）。含「一条都没发出去」
    /// ——它同样表示「有可撤的 leg 但没能全部发出去」，需要的运维动作与部分发出相同（查日志），
    /// 因此不单列第四态。**不要把这类环境故障归进 `NothingToCancel`**：那会把「该撤没撤成」
    /// 记成「本来就没得撤」，调用方（TdApi）的日志级别与排查信号会一起丢失。
    PartiallySent = 1,
    /// 没有可撤的 leg：会话未就绪 / 订单未登记（没有任何撤单定位信息）/ 全部 leg 已终态 /
    /// 基准里没有该父单且无任何定位上下文。属正常竞态（用户点撤单时单已成交/已撤）。
    NothingToCancel = 2,
};

class PositionBook;

/// 账户会话的订单组件（普通具体类；无虚接口、无 AccountSession 回指、无事件总线）。
class OrderManager {
public:
    /// 组合根注入的跨域依赖（ADR 0089 决策 3：引用/指针，全部由 AccountSession 持有并传入）。
    struct Dependencies {
        const std::string& account_id;  ///< 日志 / 通知 / 持久化维度
        /// 配置里的 `account_name` 原值（未 trim；空串 = 未设置），拒单通知正文按
        /// `account_display_name` 口径解析展示名（ADR 0056 决策 3/4 / ADR 0093 决策 2）
        const std::string& account_name;
        shm::OrderIdMeta& order_id_meta;         ///< 外部单 order_id 分配（跨进程共享）
        shm::MultiWriter& event_writer;          ///< 回报帧与风控拒绝帧写出
        const TdNotifyFn& notify;                ///< 既有通知缝沿用，空 = 仅日志
        CThostFtdcTraderApi*& api;               ///< 会话当前 API（发单 / 撤单出站）
        TdStateMachine& state_machine;           ///< 共享状态机（就绪门禁 / 缓冲判定）
        const std::string& broker_id;            ///< 会话经纪商代码（报单 / 撤单报文）
        const int32_t& trading_day;              ///< 会话交易日（回报日期 / 日切判定）
        int32_t& request_id;                     ///< 会话级 CTP nRequestID 递增计数器
        uint64_t& seq_counter;                   ///< 会话级 seq 递增计数器
        UnknownEnumCounts& unknown_enum_counts;  ///< 未知枚举上报计数（共享事实）
        int64_t& unknown_enum_last_report_s;     ///< 未知枚举限频窗口（共享事实）
        int64_t unknown_enum_report_interval_s;  ///< 未知枚举通知最小间隔（秒）
        AccountSeqAllocator* seq_allocator;      ///< 无会话拒单 seq 分配器（可空）
        PersistCoordinator& persist;             ///< 委托 / 成交 / 风控拒绝落库
        QueryChannel& query_channel;             ///< 回报过滤后置脏资金刷新
        /// 合约表只读视图（下单校验 / 拆单规划 / 风险上下文 / 拒单交易所回填）
        const std::unordered_map<std::string, InstrumentBrief>& instrument_exchange_map;
    };

    /// 撤单目标的内部统计（单笔撤单与批量撤单共用同一份发送实现）。
    struct CancelSendResult {
        std::size_t sent = 0;
        std::size_t failed = 0;
        /// 候选 leg 数（恒等于 sent + failed：执行环境缺失时全部计入 failed）
        std::size_t candidates = 0;
        /// 该父单**没有撤单定位上下文**，且无法从重放过滤器证明其已全部终态（`OrderRefMap`
        /// 查不到：从未回报过，或登录日装载时没有任何定位字段可重建）。此时一条都没尝试——
        /// **不是「已结束」**，批量撤单必须把它算 `failed` 而不是 `skipped`，否则用户会看到
        /// 「已跳过（已结束）」，而实际那笔单还挂着。若父单已确认全部终态（典型：本地拒单从未
        /// 发出、重启后无定位字段可重建），则不算本标记——确实没有可撤的东西，归 `skipped`。
        bool context_missing = false;
    };

    /// **批量撤单**的父单粒度计数（`cancel_orders_batch` 的返回值；契约 td-order
    /// 「批量撤单」的四个计数）。
    struct BatchCancelCounts {
        /// **是否真的执行了枚举与发送**。false = 未就绪（一条都没尝试），
        /// 此时四个计数恒 0——调用方必须据本标志报错，**不得**把 0 当成「匹配到 0 笔」。
        /// 这是契约 rest §2.9.8 的「不用 0 冒充数据」在写端点上的同一口径：`matched=0` 与
        /// 「没执行」是两件事，混起来用户会以为「确实没有可撤的单」。
        bool executed = false;
        int32_t matched = 0;
        int32_t accepted = 0;
        int32_t skipped = 0;
        int32_t failed = 0;
        int32_t leg_failed = 0;
    };

    explicit OrderManager(Dependencies deps);

    OrderManager(const OrderManager&) = delete;
    OrderManager& operator=(const OrderManager&) = delete;
    OrderManager(OrderManager&&) = delete;
    OrderManager& operator=(OrderManager&&) = delete;

    // === 下单 / 撤单 ===
    /// 下单. 内部: 枚举校验 -> 就绪/合约/指令检查 (`check_order_risk`) -> 拆单规划
    /// (`plan_order`) -> 逐 leg (order_ref 递增 -> 映射表登记 -> `ReqOrderInsert`
    /// -> 撤单定位登记). 预冻结 / 释放经传入的 `position_book` 发起。
    /// 失败 (非 Ready / 未知合约 / 枚举非法 / 风控拒绝 / instrument 未就绪 / 规划失败 /
    /// CTP 返回非 0) 记日志, 不抛异常.
    void place_order(const dztrader::OrderReq& req, PositionBook& position_book);

    /// **撤单发送的唯一实现**（`cancel_order` 与 `cancel_orders_batch` 共用）。
    ///
    /// @param order_id 目标父单
    /// @return 发送统计；`NothingToCancel` 语义（无候选 / 无执行环境）由调用方按
    ///   `candidates == 0` 与执行环境自行判定——本函数只报事实，不翻译成三态
    CancelSendResult cancel_parent_legs(dztrader::OrderId order_id);

    /// 合规计数（#585 / ADR 0070 决策 3）：撤单笔数按**实际发出的报文**（leg）计，
    /// 重复撤单按父单判一次。
    void record_cancel_sent(dztrader::OrderId order_id, const CancelSendResult& result);

    /// 撤单: 撤该父单**全部未终态 leg**（#583 / ADR 0067 决策 5），每条 leg 各构造一次
    /// `ReqOrderAction`（契约 td-order「撤单定位语义」）。
    /// @return {@link CancelOutcome}：全部发出 / 部分发出 / 无可撤。
    CancelOutcome cancel_order(dztrader::OrderId order_id);

    /// **批量撤单**（#586 / 合规文档 5.5.2 条 / 契约 td-order「批量撤单」）：按条件（账户 +
    /// 可选合约）撤掉一批父单，并回报父单粒度的计数。
    /// @param instrument_id 合约过滤；空串 = 全账户
    /// @return 父单粒度计数（`matched == accepted + skipped + failed` 恒成立）。
    BatchCancelCounts cancel_orders_batch(const std::string& instrument_id);

    // === 回报与错误回报 ===
    /// 委托回报（设计 §5.3）：交易日判死 → 缓冲判定 → 映射/过滤器/聚合 → 队列/落库 →
    /// 均价 → 持仓 `position_book` 变更。异常不传播。
    void on_rtn_order(const OnRtnOrderField& f, PositionBook& position_book);
    /// 成交回报：交易日判死 → 缓冲判定 → 映射/过滤器 → 落库/均价 → 持仓 `position_book` 变更。
    void on_rtn_trade(const OnRtnTradeField& f, PositionBook& position_book);
    /// 报单录入响应（CTP 同步拒单，设计 §11.1）：柜台拒单按 leg 终态聚合，释放预冻结。
    void on_rsp_order_insert(const OnRspOrderInsertField& f, PositionBook& position_book);
    /// 报单录入错误回报（交易所拒单，设计 §11.1）：同上。
    void on_err_rtn_order_insert(const OnErrRtnOrderInsertField& f, PositionBook& position_book);
    /// 报单操作响应（撤单同步拒绝）：WARN 日志 + 消息中心通知。
    void on_rsp_order_action(const OnRspOrderActionField& f);
    /// 报单操作错误回报（撤单被拒）：WARN 日志 + 消息中心通知。
    void on_err_rtn_order_action(const OnErrRtnOrderActionField& f);
    /// 委托查询响应（RESTART 崩溃恢复补登，设计 §5.6）：仅记日志，不改 OrderRefMap。
    void on_rsp_qry_order(const OnRspQryOrderField& f);

    // === 待推队列 / 重推 / 基准 ===
    /// 把一个**待推**的父单聚合行排入本处理轮次的合并队列（#581 / ADR 0067 决策 8）。
    /// 合并键 = 父单 `order_id`，同键只保留最新状态；seq 与落库都在 flush 时确定。
    void queue_order_report(const OrderRecord& record);

    /// 推空全部待推的父单聚合行（一轮处理结束）：逐条**分配 seq** → 写 SHM 帧 → 落库。
    /// 分配 seq 后同步回写 `ReportFilter` 父单行与最新帧（`writeback_parent_seq`），
    /// 保证 `find_order()` / `find_latest_order()` 拿到真实 seq。
    void flush_pending_order_reports();

    /// 重推各追加流最后一条 (委托/成交, 原 seq 直接写帧, 不落库不过滤器, spec §4.2 "最后一条重推").
    void repush_last_records();

    /// 登录日装载 (契约 td-data-sync §3 / ADR 0045 决策 5): 只装当前交易日的订单/成交,
    /// 初始化 seq 计数器（取 DB / 分配器 / 当前内存值三者最大，不回退）与重放过滤器基准.
    /// 失败按登录失败路径处理 (返回 false). 只读连接读取由 `PersistCoordinator` 提供，
    /// 本函数只应用业务基准（重放过滤 / 订单映射 / 成交均价 / seq），不把领域语义塞进持久化组件.
    bool load_trading_day_baseline();

    // === 合规 / 暂停 / 跨日 ===
    /// 合规监测配置（#585 / ADR 0070 决策 2/8）：风控开关的**有效值** + 三个阈值。
    /// 阈值变化会触发一次「已达阈值」判定并弹一次预警（如实反映）。
    /// @param risk_enabled 风控开关有效值（false = 重复报单计数与阈值预警都不做）
    /// @param thresholds 三个阈值（0 = 该指标不检查）
    void set_compliance_config(bool risk_enabled, const ComplianceThresholds& thresholds);

    /// 暂停交易开关（#586 / 合规文档 5.5.1 条 / ADR 0070 决策 7）：`true` 时该账户的新报单
    /// 在 `place_order` 里**本地被拒**（推 `ORDER_REPORT(Rejected)`，理由可读）。
    /// **只拦报单、不拦撤单**。
    void set_trading_paused(bool paused) noexcept { trading_paused_ = paused; }

    /// 当前暂停状态（`TdApi` 推状态帧时取；测试夹具直接断言）。
    [[nodiscard]] bool trading_paused() const noexcept { return trading_paused_; }

    /// 当前合规计数器（契约 td-status §2.3 的 `ext.compliance`；`TdApi` 推送状态帧时取）。
    [[nodiscard]] const ComplianceCounters& compliance_counters() const noexcept {
        return compliance_.counters();
    }

    /// 取走「跨交易日 → 主动登出」请求 (ADR 0049 决策 5 / 契约 td-data-sync §3 §7).
    /// 回报处理路径判定回报不能自证属于当前会话交易日时置位; TdApi::dispatch 在本事件处理完、
    /// 用完本会话之后取走并走既有 disconnect 路径登出 —— 登出会 erase 会话, handler 不能自毁.
    /// 取走即清零 (单次语义: 同一会话只请求一次登出).
    bool take_cross_day_logout_request() noexcept {
        const bool requested = cross_day_logout_requested_;
        cross_day_logout_requested_ = false;
        return requested;
    }

    /// 交易日切换的订单域重置（由组合根 `set_trading_day` 在写入交易日前后按既有顺序调用）：
    /// 跨交易日清实时回报时间基准与合规计数（同日重登不清零），并清空当日成交均价累计。
    void on_trading_day_update(int32_t trading_day);

    // === 回放缓冲 / 登录协作 ===
    /// 登录收尾 kReplay 阶段：重放缓冲回报（先委托队列后成交队列），逐个处理后再弹出。
    /// 空缓冲直接返回；处理经传入的 `position_book` 消费持仓变更。
    void replay_buffered_reports(PositionBook& position_book);

    /// 清空回放缓冲（断线 / 前置断开时调用，防止重连后重放陈旧回报）。
    void clear_buffered_reports() noexcept {
        buffered_orders_.clear();
        buffered_trades_.clear();
    }

    /// 登录响应会话坐标同步：`order_ref_ = sync_order_ref(order_ref_, ctp_max)`，并写入
    /// 本会话 `FrontID` / `SessionID`（撤单方式 B 兜底定位字段）。
    void on_login_session(int64_t ctp_max_order_ref, int32_t front_id, int32_t session_id);

    /// 当前发单 OrderRef 递增器（登录成功日志读取）。
    [[nodiscard]] int64_t order_ref() const noexcept { return order_ref_; }

    /// 本会话 SessionID 引用（`FundOperations` 请求报文填 `SessionID` 用）。
    [[nodiscard]] const int32_t& session_session_id() const noexcept { return session_session_id_; }

    /// 重放过滤器只读视图（LoginFlow 持仓查询收口重建活动委托时传入 PositionBook）。
    [[nodiscard]] const ReportFilter& report_filter() const noexcept { return *report_filter_; }

    // === 测试接缝转发（AccountSession inline 入口调用；行为与原实现逐字等价） ===
    /// 把一条 `order_ref → order_id` 登记进 `order_ref_map_`。
    void seed_order_ref(const std::string& order_ref, dztrader::OrderId order_id) {
        order_ref_map_.insert_by_order_ref(order_ref, order_id);
    }
    /// 把一条 leg 的撤单定位上下文登记进 `order_ref_map_`。
    void seed_cancel_context(dztrader::OrderId order_id, const CancelContext& ctx) {
        order_ref_map_.insert_cancel_context(order_id, ctx);
    }
    /// 该父单已登记的 leg 撤单上下文 `OrderRef` 列表（登记顺序）。
    [[nodiscard]] std::vector<std::string> cancel_leg_refs(dztrader::OrderId order_id) const {
        const std::vector<CancelContext>* contexts = order_ref_map_.find_cancel_contexts(order_id);
        std::vector<std::string> refs;
        if (contexts != nullptr) {
            refs.reserve(contexts->size());
            for (const CancelContext& ctx : *contexts) {
                refs.push_back(ctx.order_ref);
            }
        }
        return refs;
    }
    /// 注入会话级 `FrontID` / `SessionID`（方式 B 撤单定位）。
    void set_session_ids(int32_t front_id, int32_t session_id) {
        session_front_id_ = front_id;
        session_session_id_ = session_id;
    }

private:
    /// 待推的父单聚合行（同父单只保留最新一行）。
    struct PendingOrderReport {
        int64_t order_id = 0;
        OrderRecord record{};
    };

    /// 该父单是否有待推行（`refresh_order_avg` 据此决定「更新待推行」还是「立即写出」）。
    PendingOrderReport* find_pending_order_report(int64_t order_id) noexcept;

    /// 本会话坐标（#810）：`OrderRefMap` 的键必须带会话维度，否则跨会话同 `OrderRef`
    /// 互相覆盖。登录响应到达前两维为 0（= 会话未知档），登记与旧行为等价。
    [[nodiscard]] OrderRefMap::SessionKey session_key() const noexcept {
        return OrderRefMap::SessionKey{.front_id = session_front_id_,
                                       .session_id = session_session_id_};
    }

    /// 是否就绪（`place_order` / 撤单入口门禁，等价组合根 `AccountSession::is_ready`）。
    [[nodiscard]] bool is_ready() const noexcept {
        return state_machine_.state() == TdState::Ready;
    }

    /// 推送一条跨日登出状态机通知（`request_cross_day_logout` 唯一使用；登录链失败出口的
    /// 推送实现已随登录链迁入 `LoginFlow::push_notification`）。
    ///
    /// `!notif`（状态机拒绝转移）或 `notify_` 为空时早退；`notify_` 抛异常只记日志，由共享
    /// 实现 `push_session_notification` 兜底。异常不逃逸（通知是辅助通道）。
    ///
    /// **静态覆盖** (#506): `scripts/check_log_format.py` 把本调用纳入扫描, R3/R5 (非英文 /
    ///   prose 大小写与句号) 对第三实参生效; 提取口径是「实参表内首个字符串字面量」, 因此
    ///   前两个实参须保持变量/表达式形态 (message 由 `*_failed_message` 构造), 不要在实参里
    ///   直接写字面量。prose 与调用起始跨行也被覆盖。
    void push_notification(const std::optional<TdNotification>& notif,
                           const std::string& message,
                           std::string_view prose);

    /// 合规阈值越限统一出口（#585 / ADR 0070 决策 8）：逐条记 WARN 日志 + `NOTIFY_UI` 弹窗。
    ///
    /// **不复用风控拒绝帧**（ADR 0070 决策 8）：`dztrader::FRAME_TD_RISK_REJECT` 承载「拦截」语义，
    /// 预警是「没拦、只提醒」，混用会让下游把预警误读成单被拒。因此这里只有通知通道。
    /// `popup = true`：验收要求「对接警示」可截图（常驻 toast），非 toast 的通知只有消息
    /// 中心可见——ADR 0070 / TZQX-0004 的验收形态依赖它，属 ADR 0080 白名单之外的既有强制项。
    /// 异常不逃逸（通知是辅助通道；与 `notify_order_rejected` 同口径）。
    void emit_compliance_alerts(const std::vector<ComplianceAlert>& alerts);

    /// 柜台拒单统一出口（契约 notify-ui / ADR 0060 决策 1 白名单）：级别 WARN。
    ///
    /// 覆盖四条路径：`OnRspOrderInsert`（同步拒单）、`OnErrRtnOrderInsert`（交易所拒单）、
    /// `OnRspOrderAction` / `OnErrRtnOrderAction`（撤单被拒）。此前这些路径**只写日志**，
    /// 拒单原因（如「CTP:平今仓位不足」）到不了 UI——用户看不到策略为什么没成交。
    ///
    /// 是否出常驻 toast 由调用点在产生侧显式声明（ADR 0093 / 契约 notify-ui 白名单表）：
    /// 下单拒单站点一律字面 `/*popup=*/` + `true`（常驻 toast，不再按错误码/文本分类），
    /// 撤单被拒站点 `/*popup=*/false`（只进消息中心）。payload 的 `account_id` 由组合根
    /// （TdApi 构造 AccountSession 时传入的 lambda）写入，会话内不需要重复携带。
    /// **账户阶段门（#1226 / ADR 0093 Amend）**：只有账户当前处于 `Ready` 后收到的拒单
    /// 才产生通知；未 `Ready`（登录链中间态 / 断线 / 失败态）时抑制 `NOTIFY_UI` 并记一条
    /// DEBUG（账户、当前状态、popup），既有 WARN / ERROR 日志与委托回报处理不变。判据只看
    /// 当前状态，不追溯事件来源（重放迟到至 `Ready` 后按实时事件处理）。
    /// **与 `notify_order_failed` 的分工（ADR 0098 决策 3/4）**：本函数保留账户阶段门，
    /// 只服务 `OnRspOrderInsert` / `OnErrRtnOrderInsert` 与撤单被拒四条 CTP 回调路径；本地
    /// 拒单、发送失败、风控拦截与无会话失败走 `notify_order_failed`（不设阶段门）。
    /// 去重折叠由 dzweb 统一做（ADR 0060 决策 4），本函数不限频。异常不逃逸（通知是辅助通道）。
    ///
    /// @param message 已拼好的中文通知正文（纯 prose，不含 `| k=v`）
    /// @param popup 是否出常驻 toast（false = 只进消息中心）
    void notify_order_rejected(const std::string& message, bool popup);

    /// 下单失败补齐通知统一出口（ADR 0098 决策 3/4；#1310）：级别固定 WARN。
    ///
    /// **不设账户阶段门**——#1225 的 Ready 阶段门只属于四类 CTP 拒单回调
    /// （`notify_order_rejected`）；本地拒单 / 风控拦截 / 发送失败在未 Ready 时也必须进消息
    /// 中心。是否出常驻 toast 由产生侧显式声明：风控拦截与发送失败用 `popup` 正向字面标记
    /// （`true` 前放标记注释），本地输入/状态校验类用负向标记 `false`（只进消息中心）。
    /// 异常不逃逸（通知是辅助通道），失败记 ERROR 日志。
    ///
    /// @param message 已拼好的中文通知正文（`order_failed_message` 的返回值，纯 prose）
    /// @param popup 是否出常驻 toast（false = 只进消息中心）
    void notify_order_failed(const std::string& message, bool popup);

    /// 推 dztrader::OrderReport 到 SHM (dztrader::FRAME_ORDER_REPORT, 通用字段, 不含 CTP 特有).
    void write_order_rpt(const dztrader::OrderReport& rpt);

    /// 推 dztrader::TradeReport 到 SHM (dztrader::FRAME_TRADE_REPORT, 通用字段).
    void write_trade_rpt(const dztrader::TradeReport& rpt);

    /// C3: 推拒绝订单回报到 SHM (status=REJECTED), 让策略进程感知拒单.
    /// 落帧 / 落库完成（或异常兜底）后经 `notify_order_failed` 补发恰好一条 `NOTIFY_UI`
    /// （ADR 0098 决策 3/4；在 try/catch 之后发，异常不丢通知）。
    /// @param req 原始下单请求 (含 order_id / instrument_id / direction 等)
    /// @param reason 拒绝原因 (中文, 写入 remark 字段与通知正文)
    /// @param popup 是否出常驻 toast（产生侧显式声明；本地校验类 false）
    /// @param order_ref 通知正文的订单引用（可得时填；不写入 remark / 落库）
    /// @param notification_reason 通知正文的用户可读原因（空 = 复用 reason；remark 保留
    ///   机读形态时用它换成不含英文状态枚举 / key=value 的自然句，见 notify-ui 文案规范）
    void reject_order(const dztrader::OrderReq& req,
                      const std::string& reason,
                      bool popup,
                      std::string_view order_ref = {},
                      std::string_view notification_reason = {});

    /// C3: 推风控拒绝帧到 SHM (dztrader::FRAME_TD_RISK_REJECT, 设计 §8.2)
    void write_risk_reject(const std::string& account_id,
                           const std::string& rule_name,
                           const std::string& reason);

    // === place_order 阶段辅助（#968：行为等价拆分，热路径不新增查找/拷贝/间接调用） ===
    /// 出账前枚举闸门（价格类型 → 开平 → 方向）。不合法时按原顺序记 WARN + reject_order，
    /// 返回 true = 已拒单（调用方 return）。必须排在就绪检查之前。
    [[nodiscard]] bool reject_unsupported_order_enums(const dztrader::OrderReq& req);
    /// 父单骨架 + 全部计划 leg 的预登记（任何 `ReqOrderInsert` 之前完成）。
    /// @param first_order_ref 首条 leg 使用的 order_ref 基数（`order_ref_ + 1`）
    void seed_order_plan(const dztrader::OrderReq& req,
                         const std::string& exchange_id,
                         const OrderPlan& plan,
                         int64_t first_order_ref);
    /// 冷路径：丢弃计划集中 [from_index, leg_count) 的 leg 槽（映射失败 / 发送失败共用）。
    void drop_planned_legs_from(dztrader::OrderId order_id,
                                int64_t first_order_ref,
                                std::size_t from_index,
                                std::size_t leg_count);
    /// 冷路径：父单级映射回滚（`strategy_id` 与父单开平语义的父单级登记）。
    void rollback_parent_mappings(dztrader::OrderId order_id);

    /// 上报一条回报里的未知枚举: 每个种类计一次数 + ERROR 日志 + notify_ui (popup=false)
    /// (issue #367 上报口径). 只计数与通知, **不触发任何查询** (ADR 0049: 持仓无周期查询,
    /// 未知枚举由运维可观测性承接, 不由"重查纠正"承接).
    /// 通知按最小间隔限频: 未知枚举可能每条回报都带, 逐条通知会刷爆前端通知环;
    /// 间隔内只计数与记日志. 只记日志不猜值; 调用方已把对应字段落成 UNKNOWN.
    void report_unknown_enums(const UnknownEnumSink& unknown);

    /// 回报交易日判死时的登出请求 (ADR 0049 决策 5): 首次判死置位 + 推 ERROR 通知并返回 true
    /// (调用方据此记 ERROR 日志并丢弃该回报); 已判死过返回 false (静默丢弃, 不重复通知).
    /// 判定本身在 judge_report_trading_day (纯函数, 可单测).
    /// @param verdict judge_report_trading_day 的判定值 (调用方已确认 != Match)
    /// @param report_day 回报自带的原始 TradingDay (仅用于通知文案与日志)
    bool request_cross_day_logout(ReportTradingDayVerdict verdict, const char* report_day);

    /// 记录一条**实时流**回报的柜台时间 (交易日 × 86400 + HH:MM:SS 秒; 0 = 未知不记).
    /// 登录重放回报不调用. 供外部单「只在登录重放出现」告警比对 (ADR 0049 外部单假设).
    void note_live_report_time(int64_t report_epoch_s);

    /// 外部单「只在登录重放中出现」告警 (ADR 0049 外部单假设的运行期可观测性):
    /// 重放到达、且柜台时间不晚于最后一条实时回报的外部委托 → ERROR + 限频通知.
    /// 必须在重放过滤器之后调用 (已在基准里的记录不构成假设失效证据).
    void check_replay_external_order(const OrderRecord& rpt);

    /// 成交后刷新委托记录（契约 §3：每笔成交且均价变化 → 新 seq + 推帧 + 落库，不依赖柜台顺序）。
    /// 基准无该 order_id（外部单/委托回报尚未到达）→ 只保留累计，等委托回报带走均价。
    /// 均价未变化 → 不推不落不分配 seq。
    void refresh_order_avg(int64_t order_id);

    // === 回放缓冲（LoadingInstruments 期间回报缓冲） ===
    /// 回报是否应进入登录缓冲（状态为 `LoadingInstruments` 且不在重放中）。
    [[nodiscard]] bool should_buffer_reports() const noexcept {
        return state_machine_.state() == TdState::LoadingInstruments && !replaying_;
    }
    /// 重放进行中标志（`on_rtn_order` / `on_rtn_trade` 放行缓冲分支与实时流/持仓判定用）。
    [[nodiscard]] bool replaying() const noexcept { return replaying_; }
    void buffer_order_rpt(const OnRtnOrderField& f);
    void buffer_trade_rpt(const OnRtnTradeField& f);
    /// 开始一次缓冲重放（空缓冲返回 false 且不置标志；否则记日志并置 `replaying_`）。
    [[nodiscard]] bool begin_report_replay();
    /// 队首缓冲委托 / 成交；调用方处理后必须 `pop_buffered_*`（与拆分前先处理再弹出的顺序一致）。
    [[nodiscard]] const OnRtnOrderField& buffered_order_front() const noexcept {
        return buffered_orders_.front();
    }
    [[nodiscard]] const OnRtnTradeField& buffered_trade_front() const noexcept {
        return buffered_trades_.front();
    }
    [[nodiscard]] std::size_t buffered_order_count() const noexcept {
        return buffered_orders_.size();
    }
    [[nodiscard]] std::size_t buffered_trade_count() const noexcept {
        return buffered_trades_.size();
    }
    void pop_buffered_order() noexcept { buffered_orders_.pop_front(); }
    void pop_buffered_trade() noexcept { buffered_trades_.pop_front(); }
    void end_report_replay() noexcept { replaying_ = false; }

    // === 注入依赖（成员名与原 AccountSession 字段一致以便逐字搬移函数体） ===
    const std::string& account_id_;
    const std::string& account_name_;
    shm::OrderIdMeta& order_id_meta_;
    shm::MultiWriter& event_writer_;
    const TdNotifyFn& notify_;
    CThostFtdcTraderApi*& api_;
    TdStateMachine& state_machine_;
    const std::string& broker_id_;
    const int32_t& trading_day_;
    int32_t& request_id_;
    uint64_t& seq_counter_;
    UnknownEnumCounts& unknown_enum_counts_;
    int64_t& unknown_enum_last_report_s_;
    int64_t unknown_enum_report_interval_s_;
    AccountSeqAllocator* seq_allocator_ = nullptr;
    PersistCoordinator& persist_;
    QueryChannel& query_channel_;
    const std::unordered_map<std::string, InstrumentBrief>& instrument_exchange_map_;

    // === 订单域自有状态（原 AccountSession 字段原样搬移） ===
    /// 订单映射（order_ref / 会话坐标 / 撤单定位 / 父单开平语义）。
    OrderRefMap order_ref_map_;
    /// 发单 OrderRef 递增器（登录响应同步，设计 §9.4）。
    int64_t order_ref_ = 0;
    /// 登录响应给出的本会话 FrontID / SessionID（撤单方式 B 兜底定位用）.
    /// 二者是**会话级**字段（重连 / 进程重启后重新分配）, 因此只用于「本会话刚提交、
    /// 柜台回报未到」的委托; 已回报的委托优先走方式 A（OrderSysID + ExchangeID）.
    int32_t session_front_id_ = 0;
    int32_t session_session_id_ = 0;
    /// 撤单请求的报单操作引用 (`OrderActionRef`): 会话内递增, 与 order_ref_ / request_id_ 同形态.
    /// CTP 必填且要求递增; 它标识「这一次撤单操作」, 与要撤的那笔委托的 OrderRef 无关.
    int32_t order_action_ref_ = 0;
    /// 合规计数与阈值状态机（#585 / ADR 0070）：报撤单计数永远在跑、重复报单在开关后面、
    /// 阈值穿越产 `NOTIFY_UI` 预警。日切由 `on_trading_day_update` 清零（唯一重置点）。
    ComplianceStats compliance_;
    /// 暂停交易（#586 / 合规 5.5.1 / ADR 0070 决策 7）：true = 新报单本地被拒，撤单不受影响。
    /// 由 `TdApi` 在会话建立与配置保存成功后下发（`effective_trading_paused`）。
    bool trading_paused_ = false;
    /// 跨交易日登出请求 (ADR 0049 决策 5): 回报判死后置位, 由 TdApi::dispatch 在本次事件
    /// 处理完后取走并主动登出; 单次语义 + 首次通知 (见 take_cross_day_logout_request).
    bool cross_day_logout_requested_ = false;
    /// 最近一条**实时流**回报的柜台时间 (交易日 × 86400 + HH:MM:SS 秒; 0 = 尚未观测).
    /// 跨登录重连保留 (会话对象不变); 登录重放回报不更新它. 外部单「只在登录重放出现」的
    /// 判据基准 —— 晚于它的无法判定 (可能是断线窗口内别的终端下的单), 不告警 (ADR 0049).
    int64_t last_live_report_epoch_s_ = 0;
    /// 外部单「只在登录重放出现」告警的通知限频窗口 (steady_clock 秒; 0 = 尚未告警过).
    int64_t replay_external_last_alert_s_ = 0;
    /// 该告警命中的累计笔数 (日志/通知取证).
    int64_t replay_external_missed_count_ = 0;
    /// 告警通知最小间隔 (5 分钟, 与未知枚举同量级; 假设失效时重放会成批命中, 逐笔通知会刷屏).
    static constexpr int64_t kReplayExternalAlertIntervalS = 300;
    /// 重放过滤器基准 (登录/重连时 CTP 私有流去重, spec §4.1). 构造即建立，恒非空.
    std::unique_ptr<ReportFilter> report_filter_;
    /// 每单成交累计 (委托成交均价的唯一累源; 登录日装载时由当日成交重建, 契约 §3).
    OrderTradeAvgTracker order_avgs_;
    /// 待推的父单聚合行（同父单只保留最新一行）。
    std::vector<PendingOrderReport> pending_order_reports_;
    /// 缓冲回报 (LoadingInstruments 期间, 设计 §5.3)
    std::deque<OnRtnOrderField> buffered_orders_;
    std::deque<OnRtnTradeField> buffered_trades_;
    /// 重放进行中标志: 重放时状态仍是 LoadingInstruments, on_rtn_order/trade 的
    /// 缓冲分支须跳过, 否则重放会把这些回报重新入缓冲 (无限循环). Task 6.
    bool replaying_ = false;
    static constexpr size_t kMaxBuffered = 100000;
};

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_ORDER_MANAGER_H_
