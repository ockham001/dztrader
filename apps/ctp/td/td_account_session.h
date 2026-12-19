#ifndef DZTRADER_CTP_TD_ACCOUNT_SESSION_H_
#define DZTRADER_CTP_TD_ACCOUNT_SESSION_H_

// AccountSession: 单账户会话管理 (设计 §1.1 多账户路由)
//
// 职责:
// - 持有 CThostFtdcTraderApi + TdSpi (per-account 实例)
// - 持有 OrderRefMap + TdStateMachine + PositionHolding map + 交易规则快照
// - 处理 SPI 事件 (由 TdApi 主循环 pop 队列后调用 on_* 方法)
// - 推 SHM 帧 (DzOrderReport/DzTradeReport 通用字段) + 持久化 (OrderRecord/TradeRecord 含 CTP 扩展)
//
// 线程模型 (设计 §1.2):
// - 主线程: 处理 SPI 事件, 调用 on_* 方法, 推 SHM, 持久化
// - SPI 线程 (CTP 工作线程): 仅 push 事件到 event_queue_, 不接触 AccountSession 状态
//   多账户同进程: 每账户 1 个 SPI 线程共享 event_queue (MPMC, 多生产者单消费者)
//
// 生命周期:
// 1. 构造: 初始化成员, 不连接 CTP
// 2. open(): CreateFtdcTraderApi + RegisterSpi + RegisterFront + Init
// 3. (运行期) TdApi 主循环 pop 事件 -> 调用 on_* 方法
// 4. disconnect(): RegisterSpi(nullptr) + Release
// 5. 析构: disconnect (幂等)

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <ThostFtdcTraderApi.h>

#include <SQLiteCpp/Database.h>

#include <dztrader/core/timer_queue.h>
#include <dztrader/marketstore/instruments.h>  // InstrumentRecord（合约持久化缓冲）
#include <dztrader/platform/td_account_ops.h>  // DzTransferReq (#932)
#include <dztrader/shm/order_id_meta.h>
#include <dztrader/shm/writer.h>

#include "common/ctp_events.h"
#include "td/td_account_session_pure.h"
#include "td/td_compliance_stats.h"
#include "td/td_ctp_mapping.h"
#include "td/td_day_load.h"
#include "td/td_events.h"
#include "td/td_login_finalize.h"
#include "td/td_notify_types.h"
#include "td/td_persist_records.h"
#include "td/td_persist_writer.h"
#include "td/td_position.h"
#include "td/td_query_lane.h"
#include "td/td_query_pacer.h"
#include "td/td_report_filter.h"
#include "td/td_risk_gate.h"
#include "td/td_spi.h"
#include "td/td_state.h"
#include "td/td_trading_rules.h"

namespace dztrader::platform {
struct DzPasswordUpdateReq;
}  // namespace dztrader::platform

namespace dztrader::ctp {

/// 账户会话 UI 通知回调 (登录 flush 屏障超时等; 在 TdApi 主循环线程同步调用).
/// 别名到进程内唯一类型 TdNotifyFn (td_notify_types.h); 空 = 仅日志 (不通知 UI).
using AccountNotifyFn = TdNotifyFn;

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

class AccountSession {
public:
    /// 登录收尾 flush 屏障的**总**超时（#643 / ADR 0073 决策 6：两个写入者并行等待，
    /// 总超时 5 s 量级，不因拆库翻倍到 10 s）。超时只发 ERROR 通知并照常推进 Ready
    /// (ADR 0042 §5：持久化降级不得阻塞交易)。
    static constexpr std::chrono::milliseconds kLoginFlushTotalTimeout{5000};

    /// CTP API 创建工厂（ADR 0085 决策 2）。
    ///
    /// 空 = 生产路径：构造期不创建 `api_`，由 `open()` 调
    /// `CThostFtdcTraderApi::CreateFtdcTraderApi(flow_dir)` 创建。
    /// 非空 = 测试装配缝：构造期与 `open()` 创建 API 时都调用本工厂；返回的裸指针归会话
    /// 所有（`disconnect()` / 析构调 `api_->Release()`）；返回空指针按创建失败抛
    /// `std::runtime_error`，**不回退**真实库。
    using TraderApiFactory = std::function<CThostFtdcTraderApi*()>;

    /// 构造 (不连接 CTP).
    /// @param account_id 柜台真实投资者代码 (CTP InvestorID 与 UserID 同值, ADR 0056)
    /// @param order_id_meta 跨进程共享的 order_id 计数器 (外部拥有)
    /// @param event_writer SHM 多写入者 (外部拥有, 多账户共享)
    /// @param persist_writers 两个 SQLite 持久化 writer（交易 / 行情，外部拥有、多账户共享；
    ///   #643 / ADR 0073 决策 6：各有独立队列/线程/连接，本会话只负责把写种类路由到正确的库）
    /// @param event_queue SPI -> 主线程事件队列 (shared_ptr)
    /// @param timer_queue 定时器队列 (外部拥有)
    /// @param account_state_cb 可选账户状态通知回调 (会话内直调状态机的路径经它推送,
    ///   当前仅连接超时; 在 TdApi 主循环线程同步调用)
    /// @param seq_allocator 无会话拒单的账户级 seq 分配器 (可空; 空 = 只用 DB 播种)。
    ///   登录日装载时用 max(day_load.start_seq, 本分配器 current, 当前内存 seq_counter_)
    ///   抬高 seq 计数器（不回退）。
    /// @param notify 可选账户级 UI 通知回调 (登录 flush 屏障超时 / 登录失败原因经它转 UI;
    ///   主循环线程调用)
    /// @param api_factory 可选 CTP API 工厂 (ADR 0085 决策 2; 空 = 生产路径，构造期不创建
    ///   API，由 open() 调 CreateFtdcTraderApi；非空 = 构造期即调用它创建 `api_`，open()
    ///   创建 API 时也走它；返回空指针按创建失败抛 std::runtime_error，不回退真实库)
    AccountSession(std::string account_id,
                   shm::OrderIdMeta& order_id_meta,
                   shm::MultiWriter& event_writer,
                   PersistWriters persist_writers,
                   const MpmcQueuePtr& event_queue,
                   dztrader::core::TimerQueue& timer_queue,
                   std::function<void(DzAccountState)> account_state_cb = nullptr,
                   AccountSeqAllocator* seq_allocator = nullptr,
                   AccountNotifyFn notify = nullptr,
                   TraderApiFactory api_factory = nullptr);
    ~AccountSession();

    AccountSession(const AccountSession&) = delete;
    AccountSession& operator=(const AccountSession&) = delete;
    AccountSession(AccountSession&&) = delete;
    AccountSession& operator=(AccountSession&&) = delete;

    // === 生命周期 ===
    /// 打开 CTP 连接. 创建 TraderApi, 注册 SPI, 注册前置, Init.
    /// @param flow_dir CTP 流文件目录
    /// @param front_addrs 前置地址列表 (tcp://...)
    /// @param broker_id 经纪商代码
    /// @param password 密码
    /// @param auth_code 认证码 (空则跳过认证)
    /// @param app_id 应用 ID (认证用, 空则跳过认证)
    /// 账户身份（CTP 的 UserID 与 InvestorID）一律取构造时的 account_id（ADR 0056）。
    void open(const std::string& flow_dir,
              const std::vector<std::string>& front_addrs,
              const std::string& broker_id,
              const std::string& password,
              const std::string& auth_code = "",
              const std::string& app_id = "");

    /// 断开 CTP 连接 (幂等). Release API, 释放 SPI, 取消定时器.
    /// @param notify_user 是否为**用户主动登出**（默认 true）：true 时把状态机的
    ///   「交易已断开」通知接上，发一条「账户 {展示名} 已登出」INFO 进消息中心
    ///   （ADR 0080 决策 5）。析构与进程关闭清理（`~AccountSession` / `TdApi::~TdApi` /
    ///   `handle_shutdown`）显式传 false——那是进程退出而不是用户操作，留一条登出记录
    ///   只会让消息中心误导读者。
    void disconnect(bool notify_user = true);

    // === SPI 事件处理 (主线程, 由 TdApi 主循环 dispatch 调用) ===
    void on_front_connected();
    void on_front_disconnected(int reason);
    void on_rsp_authenticate(const OnRspAuthenticateField& f);
    void on_rsp_user_login(const OnRspTdUserLoginField& f);
    void on_rsp_settlement_confirm(const OnRspSettlementInfoConfirmField& f);
    void on_rsp_qry_instrument(const OnRspQryInstrumentField& f);
    /// 结算单查询响应 (#739)：`Content` 分片累加，`is_last` 时拼接落库并推进登录收尾。
    void on_rsp_qry_settlement_info(const OnRspQrySettlementInfoField& f);
    void on_rtn_order(const OnRtnOrderField& f);
    void on_rtn_trade(const OnRtnTradeField& f);

    // === C5: 补齐缺失的 SPI 事件处理 (Plan 7+ 完整业务逻辑, 当前先记录日志不丢数据) ===
    /// 委托查询响应 (RESTART 崩溃恢复补登, 设计 §5.6)
    void on_rsp_qry_order(const OnRspQryOrderField& f);
    /// 资金查询响应 (重连后主动查询重建)
    void on_rsp_qry_trading_account(const OnRspQryTradingAccountField& f);
    /// 转账流水查询响应 (#933)：运行期 `ReqQryTransferSerial` 的分片逐行入队落库，
    /// `is_last` 收口；业务错误 / 超时 / OnRspError 走通道失败退避（不改账户状态）。
    void on_rsp_qry_transfer_serial(const OnRspQryTransferSerialField& f);
    /// 持仓查询响应 (重连后主动查询重建)
    void on_rsp_qry_investor_position(const OnRspQryInvestorPositionField& f);
    /// 报单录入响应 (CTP 同步拒单, 设计 §11.1)
    void on_rsp_order_insert(const OnRspOrderInsertField& f);
    /// 报单操作响应 (撤单同步拒绝)
    void on_rsp_order_action(const OnRspOrderActionField& f);
    /// 报单录入错误回报 (交易所拒单, 设计 §11.1)
    void on_err_rtn_order_insert(const OnErrRtnOrderInsertField& f);
    /// 报单操作错误回报 (撤单被拒)
    void on_err_rtn_order_action(const OnErrRtnOrderActionField& f);
    /// 出入金响应（银行→期货 / 202001）
    void on_rsp_transfer(const OnRspFromBankToFutureByFutureField& f);
    /// 出入金实时通知（银行→期货 / 202001，银行权威结果）
    void on_rtn_transfer(const OnRtnFromBankToFutureByFutureField& f);
    /// 出金响应（期货→银行 / 202002，#932）
    void on_rsp_future_to_bank(const OnRspFromFutureToBankByFutureField& f);
    /// 出金实时通知（期货→银行 / 202002，银行权威结果，#932）
    void on_rtn_future_to_bank(const OnRtnFromFutureToBankByFutureField& f);
    /// 入金错误回报（#932）
    void on_err_rtn_bank_to_future(const OnErrRtnBankToFutureByFutureField& f);
    /// 出金错误回报（#932）
    void on_err_rtn_future_to_bank(const OnErrRtnFutureToBankByFutureField& f);
    /// 银行余额查询响应（#934）：`error_id==0` 不定音（保留在途等 OnRtn）；
    /// `error_id!=0` 写失败 RSP 并清理在途。
    void on_rsp_bank_balance(const OnRspQueryBankAccountMoneyByFutureField& f);
    /// 银行余额查询结果（权威，#934）：成功/失败均写一次 `DZ_FRAME_TD_BANK_BALANCE_RSP`。
    void on_rtn_bank_balance(const OnRtnQueryBankBalanceByFutureField& f);
    /// 银行余额查询错误回报（#934）：无 `nRequestID`，按回显 `RequestID` / 业务键关联。
    void on_err_rtn_bank_balance(const OnErrRtnQueryBankBalanceByFutureField& f);
    /// 银行余额查询响应直接收口入口（#934）：事件包装与单测调用。
    /// #968 起内部直调入口统一 `handle_*`，与上方 CTP 事件适配器 `on_*` 不再同名重载。
    void handle_rsp_bank_balance(int ctp_request_id,
                                 const std::optional<CThostFtdcReqQueryAccountField>& req,
                                 const std::optional<CThostFtdcRspInfoField>& rsp_info);
    /// 银行余额查询结果直接收口入口（#934）。
    void handle_rtn_bank_balance(const CThostFtdcNotifyQueryAccountField& notify);
    /// 银行余额查询错误回报直接收口入口（#934）。
    void handle_err_rtn_bank_balance(const std::optional<CThostFtdcReqQueryAccountField>& req,
                                     const std::optional<CThostFtdcRspInfoField>& rsp_info);
    // === 银行发起 / 冲正回调（#936，只作外部资金变化事件源：置脏刷新/重查 + 通知） ===
    // 这 10 个回调无本地请求：只做「去重 → 置脏资金刷新 + 转账流水重查 → 一条通知 → 日志」，
    // 不写任何帧、不写转账流水表、不碰任何 pending、不改状态机。
    /// 银行发起入金通知（202001）。
    void on_rtn_bank_to_future_by_bank(const OnRtnFromBankToFutureByBankField& f);
    /// 银行发起出金通知（202002）。
    void on_rtn_future_to_bank_by_bank(const OnRtnFromFutureToBankByBankField& f);
    /// 银行发起入金冲正结果（202001）。
    void on_rtn_repeal_bank_to_future_by_bank(const OnRtnRepealFromBankToFutureByBankField& f);
    /// 银行发起出金冲正结果（202002）。
    void on_rtn_repeal_future_to_bank_by_bank(const OnRtnRepealFromFutureToBankByBankField& f);
    /// 期货发起入金冲正结果（202001）。
    void on_rtn_repeal_bank_to_future_by_future(const OnRtnRepealFromBankToFutureByFutureField& f);
    /// 期货发起出金冲正结果（202002）。
    void on_rtn_repeal_future_to_bank_by_future(const OnRtnRepealFromFutureToBankByFutureField& f);
    /// 手工冲正入金结果（202001）。
    void on_rtn_repeal_bank_to_future_by_future_manual(
        const OnRtnRepealFromBankToFutureByFutureManualField& f);
    /// 手工冲正出金结果（202002）。
    void on_rtn_repeal_future_to_bank_by_future_manual(
        const OnRtnRepealFromFutureToBankByFutureManualField& f);
    /// 手工冲正入金错误回报（202001）。
    void on_err_rtn_repeal_bank_to_future_by_future_manual(
        const OnErrRtnRepealBankToFutureByFutureManualField& f);
    /// 手工冲正出金错误回报（202002）。
    void on_err_rtn_repeal_future_to_bank_by_future_manual(
        const OnErrRtnRepealFutureToBankByFutureManualField& f);
    /// 修改登录密码响应
    void on_rsp_user_password_update(const OnRspUserPasswordUpdateField& f);
    /// 修改资金密码响应
    void on_rsp_trading_account_password_update(const OnRspTradingAccountPasswordUpdateField& f);
    /// 通用错误响应（ADR 0055 / #457）：先把在途账户操作（银行余额 / 出入金 / 改密）的
    /// `nRequestID` 匹配项收口；再按在途查询 `nRequestID` 路由到对应失败路径，结束在途查询；
    /// 未匹配（非查询类请求的错误）只记 WARN。
    void on_rsp_error(const OnRspErrorTdField& f);

    // === 业务接口 ===
    /// 下单. 内部: 枚举校验 -> 就绪/合约/指令检查 (`check_order_risk`) -> 拆单规划
    /// (`plan_order`) -> 逐 leg (order_ref 递增 -> 映射表登记 -> `ReqOrderInsert`
    /// -> 撤单定位登记).
    /// **指令检查的开关与阈值全部来自拍平后的规则快照**（ADR 0068 决策 9）：
    /// `ResolvedRules::risk_enabled` 关闭时一条分支跳过全部拦截规则；未配置阈值时
    /// （默认 0）不产生任何拒单。
    /// 失败 (非 Ready / 未知合约 / 枚举非法 / 风控拒绝 / instrument 未就绪 / 规划失败 /
    /// CTP 返回非 0) 记日志, 不抛异常.
    void place_order(const DzOrderReq& req);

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

    /// **撤单发送的唯一实现**（`cancel_order` 与 `cancel_orders_batch` 共用）。
    ///
    /// 抽出本函数的唯一理由：批量撤单如果需要自己再走一遍「取候选 leg → 逐 leg 构造定位 →
    /// 发送 → 计数」，两份实现必然漂移（一处跳过终态、另一处忘了跳过，或一处用方式 A 优先、
    /// 另一处不看），而漂移的后果是「批量撤了但单笔撤不了」这种最难查的形态。因此本函数是
    /// 那条链路的唯一实现，两个入口只负责组织调用与翻译结果。
    ///
    /// @param order_id 目标父单
    /// @return 发送统计；`NothingToCancel` 语义（无候选 / 无执行环境）由调用方按
    ///   `candidates == 0` 与执行环境自行判定——本函数只报事实，不翻译成三态
    CancelSendResult cancel_parent_legs(DzOrderId order_id);

    /// 合规计数（#585 / ADR 0070 决策 3）：撤单笔数按**实际发出的报文**（leg）计，
    /// 重复撤单按父单判一次。抽出来因为两个撤单入口都要调它，且必须用同一个 `order_id`。
    void record_cancel_sent(DzOrderId order_id, const CancelSendResult& result);

    /// 撤单: 撤该父单**全部未终态 leg**（#583 / ADR 0067 决策 5），每条 leg 各构造一次
    /// `ReqOrderAction`（契约 td-order「撤单定位语义」）。已终态 leg 跳过（正常路径，不是
    /// 错误，也不占柜台撤单流控）。定位方式 = **方式 A 优先**（`OrderSysID` +
    /// `ExchangeID`，与会话无关，重连/重启后仍有效），该字段不可用（刚提交、回报未到）时退回
    /// 方式 B（`OrderRef` + `FrontID` + `SessionID`）。两种都不可用 → 该 leg 本地失败并记
    /// ERROR（不发半填请求，不静默）；其余 leg 照常发出。
    ///
    /// 候选 leg 来源：重放过滤器里该父单的**未终态** leg（含计划中尚未回报的 leg）；
    /// 过滤器没有该父单时回退到已登记的定位上下文全集（保守尝试，不因缺状态信息拒撤）。
    ///
    /// @return {@link CancelOutcome}：全部发出 / 部分发出 / 无可撤。调用方（TdApi）据此
    ///   分级日志；柜台的受理结果经 ORDER_REPORT 体现，不在返回值里。
    CancelOutcome cancel_order(DzOrderId order_id);

    /// **批量撤单**（#586 / 合规文档 5.5.2 条 / 契约 td-order「批量撤单」；UI 留证入口见
    /// ADR 0070 决策 4）：按条件（账户 + 可选合约）撤掉一批父单，并回报父单粒度的计数。
    ///
    /// 范围**按条件而非勾选**：`instrument_id` 空串 = 该账户全部可撤委托。范围按
    /// `report_filter_` 的委托表取（leg 终态的唯一真相源），**不查库**——查库会把只读路径
    /// 引入写端点，且库里只有父单聚合行、看不到「父单未终态但个别 leg 已终态」这个形态。
    ///
    /// 每个范围内的父单走与 {@link cancel_order} **完全相同**的逐 leg 发送逻辑（同一份实现，
    /// 不复制），然后按结果归入三类之一：
    /// - `accepted`：至少一条 leg 的撤单请求已发出；
    /// - `skipped`：该父单没有可撤的 leg（全部已终态，或本地拒单从未发出）——正常路径，不是错误；
    /// - `failed`：有可撤 leg 但一条都没发出去（柜台拒绝发送 / 本地定位失败）。
    ///
    /// **覆盖「部分成交」**：`PartTraded` 的 leg 有未成交余量，属未终态、可撤——跳过判据只
    /// 看终态，不看成交量（合规文档二明确要求多笔部分成交的报单也能批量撤）。
    ///
    /// @param instrument_id 合约过滤；空串 = 全账户
    /// @return 父单粒度计数（`matched == accepted + skipped + failed` 恒成立）。未就绪时
    ///   **不发送任何请求**，返回 `executed == false` 且计数全 0——调用方据此把 RSP 的
    ///   `error_id` 置非 0，而不是报「0 笔成功」（契约 rest §2.9.8 的「不用 0 冒充数据」
    ///   在写端点上的同一口径）。
    BatchCancelCounts cancel_orders_batch(const std::string& instrument_id);

    // === 修改密码（契约 td-account-ops「修改密码」/ #931） ===
    /// 发送一次改密请求（登录密码 U / 资金密码 A）。
    ///
    /// 仅 `Ready` 会话可发送（未就绪 / 无 API 时**不调用 CTP**）。分配会话内递增的
    /// `nRequestID`、构造 CTP 字段并调用 `ReqUserPasswordUpdate` /
    /// `ReqTradingAccountPasswordUpdate`，同步返回 0 时把平台 `request_id`、类型、
    /// 新密码（仅会话内存用）与当前会话代际登记进在途表，供随后的 `OnRsp*` / `OnRspError`
    /// 归位与回填。异步响应由对应 `on_rsp_*` 负责写 RSP 与通知。
    ///
    /// @return 空串 = 已发送；非空 = 本地失败原因（中文，可直接进 RSP `error_msg` 与通知正文）
    [[nodiscard]] std::string request_password_update(const platform::DzPasswordUpdateReq& req);

    // === 出入金（契约 td-account-ops「出入金」/ #932） ===
    /// 发送一次出入金请求（入金 202001 / 出金 202002）。
    ///
    /// 仅 `Ready` 会话可发送（未就绪 / 无 API 时**不调用 CTP**）。分配会话内递增的
    /// `nRequestID`、构造 `CThostFtdcReqTransferField` 并调用
    /// `ReqFromBankToFutureByFuture` / `ReqFromFutureToBankByFuture`，同步返回 0 时把平台
    /// `request_id`、方向、金额、业务键与当前会话代际登记进在途表，供随后的 `OnRsp*` /
    /// `OnRtn*` / `OnErrRtn*` / `OnRspError` 关联回填。异步结果由对应回调写帧与通知。
    ///
    /// @return 空串 = 已发送；非空 = 本地失败原因（中文，可直接进 RSP `error_msg` 与通知正文）
    [[nodiscard]] std::string request_transfer(const platform::DzTransferReq& req);

    // === 银行余额查询（契约 td-account-ops「银行余额查询」/ #934） ===
    /// 发送一次银行余额查询请求（`ReqQueryBankAccountMoneyByFuture`）。
    ///
    /// 仅 `Ready` 会话可发送；每账户同时在途至多一笔（未就绪 / 无 API / 已有在途时
    /// **不调用 CTP**）。同步返回 0 时把平台 `request_id`、银行业务键、两密码（仅脱敏用）
    /// 与当前会话代际登记进在途表并排 10 秒超时定时器；结果由 OnRsp / OnRtn / OnErrRtn /
    /// OnRspError 收口。不占 QueryLane、不置脏资金刷新、不发通知。
    ///
    /// @return 空串 = 已发送；非空 = 本地失败原因（中文，可直接进 RSP `error_msg`）
    [[nodiscard]] std::string request_bank_balance(const platform::DzBankBalanceReq& req);

    // === 状态 ===
    TdState state() const noexcept { return state_machine_.state(); }
    bool is_ready() const noexcept { return state() == TdState::Ready; }
    const std::string& account_id() const noexcept { return account_id_; }

    /// 设置账户展示名（ADR 0056 决策 3/4、ADR 0080 决策 5）。
    ///
    /// 展示名口径：`account_name` trim 后非空 → 用它；空 → 回落 `account_id`。三条账户
    /// 维度通知（「账户 X 登录成功」「账户 X 已登出」「账户 X 查询到 N 个合约」）都用它，
    /// 否则用户只能在消息中心看到一串裸投资者代码。
    ///
    /// `account_name` 是通用层字段，允许活跃会话期间热改（契约 td-config §2.1，改名不该
    /// 逼用户先登出），因此 `TdApi` 在两处下发：会话构造后、`open()` 之前（首次登录），
    /// 以及配置保存成功后的活跃会话下发循环（与合规/暂停配置同一处）。
    ///
    /// @param name 配置里的 `account_name` 原值（未 trim；空串 = 未设置）；读取时才 trim
    ///   ——配置层存原值，不做写入时规范化（ADR 0056 决策 3）
    void set_account_display_name(std::string name);
    const TdStateMachine& state_machine() const noexcept { return state_machine_; }

    /// 注入登录密码回写回调（#931）：U 改密成功且会话内存密码已更新为 `new_password` 后
    /// 同步调用；`TdApi` 用它把新密码同步进进程内配置并原子落盘。空 = 不回调。
    void set_login_password_sync(std::function<void(const std::string&)> cb) {
        login_password_sync_ = std::move(cb);
    }

    /// 设置当前交易日 (DzDate, 距纪元天数). 日切/登录时由 TdApi 调用.
    /// 对每个 PositionHolding 执行跨日迁移 (today->yd, 清挂单冻结), 变化侧按
    /// 增量规则推帧/落库 (绝对态旧日镜像不拦截新日首报, spec §4.1 跨日迁移).
    void set_trading_day(int32_t trading_day);

    /// 更新 CTP 查询通道的最小发送间隔（契约 td-config `qry_min_interval_ms`，ADR 0055）。
    /// 配置热更新时由 TdApi 对活跃会话调用；立即作用于后续调度。
    void set_query_min_interval(std::chrono::milliseconds interval);

    // === 运行期资金刷新（ADR 0055 / #458） ===
    /// 查询时钟（测试注入；空 = `steady_clock`）。确定性用例用它消除 sleep。
    using QueryClockFn = std::function<QueryPacer::TimePoint()>;
    void set_query_clock(QueryClockFn clock);
    /// 测试夹具专用：驱动生产 `req_settlement_confirm()`（会话须先在 `LoggedIn`）。
    /// 用它才能在真会话上验「看门狗被排定」与「发送被拒时停在失败态 + 弹窗」；
    /// 发送请求由假 CTP 库记录在 `FakeCtpBackend::settlement_confirm_requests`。
    void request_settlement_confirm_for_test();
    /// 测试夹具专用：从 Idle 重放生产登录链的状态迁移，停在 target（生产由 CTP 回调驱动）。
    /// 覆盖登录链各段（`Connected` / `Authenticating` / `Authenticated` / 认证后各段直到
    /// `Ready`）的用例用它把会话摆到失败发生前一步；迁移失败当场抛，防止夹具与生产链漂移。
    /// @note 停在 `Authenticating` 时 10 秒超时定时器**未**武装（武装在 `req_authenticate()`
    ///   里）；需要验证超时收口的用例应从 `Connected` 走 `request_authenticate_for_test()`。
    void advance_login_chain_for_test(TdState target);
    /// 测试夹具专用：把会话推进到 Ready（生产由登录收尾链进入）。
    /// @param position_ok 同时置/清持仓基准就绪标志（覆盖写路径守卫用例）
    void enter_ready_for_test(bool position_ok = true);
    /// 运行期查询调度驱动（lane 定时器回调；测试可直接调用以注入确定时序）。
    void pump_query_lane();
    /// 测试夹具专用：立即触发运行期资金查询的 10s 超时路径（生产由 TimerQueue 触发）。
    void expire_runtime_query_timeout_for_test();
    /// 测试夹具专用：立即触发运行期转账流水查询的 10s 超时路径（生产由 TimerQueue 触发）。
    void expire_transfer_serial_query_timeout_for_test();
    /// 测试夹具专用：立即触发银行余额查询的 10s 超时收口（生产由 TimerQueue 触发）。
    void expire_bank_balance_timeout_for_test();
    /// 测试夹具专用：立即触发结算单确认看门狗的超时收口（生产由 TimerQueue 触发）。
    void expire_settlement_confirm_timeout_for_test();
    /// 测试夹具专用：缩短结算单确认看门狗时长（默认 `kSettlementConfirmTimeout`）。
    ///
    /// 用途是让「真 TimerQueue 回调」可测：用 `std::chrono::milliseconds(0)` 武装后
    /// `timer_queue_.tick()` 即触发——否则只能验证「定时器排上了」，而排上的回调是空壳
    /// 也会绿（`docs/unit-test-standard.md` §1.1 断言能失败）。
    void set_settlement_confirm_timeout_for_test(std::chrono::seconds timeout);
    /// 测试夹具专用：驱动生产 `req_authenticate()`（会话须已在 `Connected`）。
    /// 与 `request_settlement_confirm_for_test` 配套：它才会**武装认证超时定时器**。
    void request_authenticate_for_test();
    /// 测试夹具专用：立即触发认证超时的收口（生产由 TimerQueue 回调）。
    /// 与 `expire_settlement_confirm_timeout_for_test` 同用途：走同一收口逻辑，不 sleep。
    void expire_auth_timeout_for_test();
    /// 测试夹具专用：缩短认证超时时长（默认 10s）。
    /// 与 `set_settlement_confirm_timeout_for_test` 同用途：让「真 TimerQueue 回调」可测——
    /// 用 `0` 武装后 `timer_queue_.tick()` 即触发，否则只能验证「定时器排上了」，而排上的
    /// lambda 是空壳也会绿（`docs/unit-test-standard.md` §1.1 断言能失败）。
    void set_auth_timeout_for_test(std::chrono::seconds timeout);
    /// 测试夹具专用：驱动生产 `req_login()`（会话须已在 `Connected` / `Authenticated`）。
    /// 它才会**武装登录超时定时器**。
    void request_login_for_test();
    /// 测试夹具专用：立即触发登录超时的收口（生产由 TimerQueue 回调）。
    /// 与 `expire_auth_timeout_for_test` 同用途：走同一收口逻辑，不 sleep。
    void expire_login_timeout_for_test();
    /// 测试夹具专用：缩短登录超时时长（默认 10s），让「真 TimerQueue 回调」可测。
    void set_login_timeout_for_test(std::chrono::seconds timeout);
    /// 测试夹具专用：立即触发 30 s 连接超时的收口（生产由 TimerQueue 回调）。
    /// 与 `expire_login_timeout_for_test` 同用途：走同一收口逻辑，不 sleep。
    void expire_connect_timeout_for_test();
    /// 测试夹具专用：读当前会话交易日。
    /// 存在的唯一理由：迟到登录响应（#495）的副作用全部落在内部状态（会话交易日、重放
    /// 过滤器基准、order_ref），没有它们就没有可失败的断言——用「状态机没变」断言的话，
    /// 无论有没有守卫都会绿（docs/unit-test-standard.md §1.1 的失效测试形态）。
    int32_t trading_day_for_test() const noexcept { return trading_day_; }
    /// 测试夹具专用：把一条 `order_ref → order_id` 登记进 `order_ref_map_`。
    /// 存在的唯一理由：**下单被拒的两路**（`on_rsp_order_insert` /
    /// `on_err_rtn_order_insert`）先按 OrderRef 查本地单，查不到就直接返回、不写回报也不
    /// 通知。生产里这条映射由 `place_order()` 在 `ReqOrderInsert` 之前写入；#907 起测试经
    /// 假 CTP 库在无柜台环境驱动 `place_order()`，但只验「柜台拒单回来以后」这段的夹具不必
    /// 先造一笔已发委托，直接注入同一条映射（生产时序不变：映射先于回报）。
    /// 没有本注入口，「下单被拒进消息中心」在真会话上无法驱动——正是 #522 AC4「新增单测覆盖」
    /// 落空的原因（#539 B3）。
    ///
    /// **撤单被拒的两路不查表**（`on_rsp_order_action` / `on_err_rtn_order_action` 只看
    /// `rsp_info->ErrorID`，因为撤单通知不构建委托回报、不需要 order_id），它们的用例
    /// 无需调用本函数。
    void seed_order_ref_for_test(const std::string& order_ref, DzOrderId order_id) {
        order_ref_map_.insert_by_order_ref(order_ref, order_id);
    }
    /// 测试夹具专用：驱动生产 `flush_pending_order_reports()`（生产由 `TdApi::run` 每批
    /// 事件之后调用）。本夹具不跑 `TdApi::run`，因此「同一父单多 leg 变化只推一帧」必须显式
    /// 走到这个轮末收口点——否则读到的是「一帧都没有」，断言退化成空转。
    void flush_pending_order_reports_for_test() { flush_pending_order_reports(); }
    /// 测试夹具专用：驱动生产 `req_qry_instrument()`（会话须在 `LoadingInstruments`）。
    void request_instrument_query_for_test();

    /// 测试夹具专用：驱动生产结算单查询（会话须在 `QueryingSettlement`）。
    void request_settlement_query_for_test();
    /// 测试夹具专用：缩短结算单查询看门狗（生产 = kSettlementQueryTimeout）。
    /// 与 `set_settlement_confirm_timeout_for_test` 同一手法：用 0 时长让真 TimerQueue
    /// `tick()` 立即触发，验证的是真回调而不是「定时器排上了」。
    void set_settlement_query_timeout_for_test(std::chrono::seconds timeout);

    /// 待写缓冲的**内存上限**（#624 / ADR 0071 决策 5）：10 万行，约 20MB。
    ///
    /// 达到上限时 `on_rsp_qry_instrument` 当场把已攒的行作为一个事务入队并清空缓冲，再继续
    /// 攒下一批——**不是**无限增长。正常路径（国内最多约 3 万行）永不触发；设置它的理由是
    /// 「异常大的响应不能把内存吃光」，触发时说明柜台返回量远超预期，值得一条 WARN。
    ///
    /// **公开**是因为它是生产默认值的**单一来源**：成员 `instrument_persist_batch_max_` 的
    /// NSDMI 直接引用它，避免「常量 10 万 / 成员初值 8 万」这类两处定义漂移。用例不直接
    /// 喂满这个量级（10 万次完整回调太慢），而是经
    /// {@link set_instrument_persist_batch_max_for_test} 缩小上限来覆盖多轮 flush。
    static constexpr size_t kInstrumentPersistBatchMax = 100000;

    /// 测试夹具专用：把待写缓冲上限缩到指定行数（#624）。
    ///
    /// 存在的唯一理由：默认上限是 10 万行，喂满一轮要走 10 万次完整的回调（`std::format`
    /// + 规则解析 + map 插入），单个用例数秒——而它要证明的只是「到上限就 flush」这个
    /// 分支判据。缩小上限让多轮 flush 也能廉价覆盖（`docs/unit-test-standard.md` §4.1：
    /// 用例耗时须与价值匹配；与 `set_instruments_load_timeout_for_test` 同一手法）。
    void set_instrument_persist_batch_max_for_test(size_t max) noexcept {
        instrument_persist_batch_max_ = max;
    }

    /// 测试夹具专用：当前待写合约缓冲的行数（#624）。
    ///
    /// 存在的唯一理由：攒批的**入队时机**本身没有业务可观察出口（数据最终都会落库，区别
    /// 只在「一次事务还是 N 次」）。本出口让用例能断言「数据行到达后缓冲在长、is_last 时
    /// 被一次性清空」，从而在不依赖墙钟时间的前提下钉住攒批行为。消费方接入后可回收。
    size_t instrument_persist_buffer_size_for_test() const noexcept {
        return instrument_persist_buffer_.size();
    }

    /// 测试夹具专用：读合约表的紧凑视图（#578）。
    ///
    /// 存在的唯一理由：`split_today_yd` 与四个下单量是**装载期预计算**的表内值，当前唯一
    /// 写入路径是 `on_rsp_qry_instrument`；其读取方由 #580（AUTO 单 leg）/#581（完整拆单）
    /// 与 #584（风控接线与指令检查）接入。没有本出口，「值来自装载而非现场推导」只能靠读
    /// 代码确认（`docs/unit-test-standard.md` §1.1 判定的失效测试形态）。消费方接入后应回收
    /// 本出口，改从业务可观察面断言。
    /// @return 未装载该合约时返回 nullptr
    const InstrumentBrief* instrument_brief_for_test(
        const std::string& instrument_id) const noexcept;
    /// 测试夹具专用：两个装载期 map（合约表 / 持仓表）的当前桶数（#578）。
    ///
    /// `reserve()` 是纯性能优化，没有业务可观察出口；桶数是唯一能证伪「没预留」的判据
    /// （未预留时逐条插入 17465 行会反复 rehash）。返回 {合约表桶数, 持仓表桶数}。
    std::pair<size_t, size_t> instrument_table_bucket_counts_for_test() const noexcept;
    /// 测试夹具专用：本轮合约装载统计到的「未识别交易所」行数（#578）。
    ///
    /// is_last 时据此记一条 ERROR（逐行记会把一次登录刷成上万行）；计数器是那条 ERROR
    /// 唯一可断言的出口。装载开始 / 断连时清零。
    int32_t unknown_exchange_rows_for_test() const noexcept { return unknown_exchange_rows_; }
    /// 注入/替换三层交易规则的拍平快照（#579 / ADR 0068 决策 3-6）。
    ///
    /// 由 `TdApi` 在两处调用：会话创建时（装配本次登录要用的规则）、配置保存成功后
    /// （整体替换为刚拍平的新快照）。**必须在一个处理轮次内紧凑完成**：本函数会给当前
    /// 已装载的每个合约重挂规则指针（实测 17465 条），期间不处理回报（ADR 0068
    /// Consequences：拍平会短暂占用主循环）。
    ///
    /// 单线程约束：与 `place_order` 同线程（`TdApi::run` 单事件循环），不加锁。
    /// 「替换」是原子的：重挂在同一函数内完成，不存在「一半合约用新规则、一半用旧规则」的
    /// 可见状态；旧快照降为 retired **再保留一代**（双缓冲），让替换瞬间仍持有旧指针的读者
    /// 不会悬垂。
    ///
    /// @param snapshot 新快照；nullptr = 清空（此后每合约的 `resolved_rules` 为 nullptr，
    ///   消费方须按「无规则」fail-closed）
    void set_trading_rules(std::shared_ptr<const TradingRulesSnapshot> snapshot);

    /// 合规监测配置（#585 / ADR 0070 决策 2/8）：风控开关的**有效值** + 三个阈值。
    ///
    /// 由 `TdApi` 在会话建立与配置保存成功后下发（`risk_enabled` 与规则快照同源：
    /// `effective_risk_enabled(config, account_id)`，不存在第二个独立开关）。
    /// 阈值变化会触发一次「已达阈值」判定：开关从关→开、或阈值下调到当前值以下时，
    /// 若当前计数已达阈值且本次越限尚未报过，会经 `notify_` 弹一次预警（如实反映）。
    ///
    /// @param risk_enabled 风控开关有效值（false = 重复报单计数与阈值预警都不做）
    /// @param thresholds 三个阈值（0 = 该指标不检查）
    void set_compliance_config(bool risk_enabled, const ComplianceThresholds& thresholds);

    /// 暂停交易开关（#586 / 合规文档 5.5.1 条 / ADR 0070 决策 7）：`true` 时该账户的新报单
    /// 在 `place_order` 里**本地被拒**（推 `ORDER_REPORT(Rejected)`，理由可读）。
    ///
    /// **只拦报单、不拦撤单**：`cancel_order` 不看本标志。暂停的目的是应急处置，应急时往往
    /// 更需要撤单来降低敞口——把撤单一起拦掉会在最需要降风险的时刻堵死唯一手段。
    /// 同理不拦回报处理、持仓/资金查询、行情。
    ///
    /// 由 `TdApi` 在会话建立与配置保存成功后下发（`effective_trading_paused(config,
    /// account_id)`）。不参与三层拍平：它是账户级止损开关，不是每合约下单规则。
    ///
    /// @param paused true = 暂停；false = 恢复
    void set_trading_paused(bool paused) noexcept { trading_paused_ = paused; }

    /// 当前暂停状态（`TdApi` 推状态帧时取；测试夹具直接断言）。
    [[nodiscard]] bool trading_paused() const noexcept { return trading_paused_; }

    /// 合约字典持久化开关（#624 / ADR 0071 决策 5 / 契约 td-config §2.2 的 `sync_instruments`）。
    ///
    /// `true` = 本账户登录时查询到的合约写进 `market.db` 的 `instruments` 表（#643 起行情
    /// 库；此前在 `trade.db`）；`false`（默认）
    /// = 照常查询、照常填内存 `instrument_exchange_map_`（下单要用），**只是不落库**。
    ///
    /// **为什么需要这个开关**：`instruments` 是登录时全量覆盖的字典表，而行情写入者
    /// 是**多账户共享**的——多个账户同时登录时同一 `instrument_id` 会被写 N 遍、
    /// `updated_at` 被反复刷新。通常只配一个账户为 `true`，其余作备用。
    ///
    /// 由 `TdApi` 在会话建立时下发（`find_account_in(config_, account_id)->sync_instruments`）。
    /// **不影响合约加载链的其余部分**：无论开不开，`is_last` 都照常收口、照常进登录收尾。
    ///
    /// **同时门控合约查询收口通知**（#792 / ADR 0080 决策 6 + Amend (#792)）：`true` 才推送「账户 X
    /// 查询到 N 个合约」；默认 `false` 的账户不落库、这条通知也没有信息量，因此不推送。文案本身
    /// 不承诺「已写入」（ADR 0071 决策 5），门控只决定推不推。
    ///
    /// @param sync true = 落库；false = 只填内存
    void set_sync_instruments(bool sync) noexcept { sync_instruments_ = sync; }

    /// 当前合约持久化开关（测试夹具直接断言）。
    [[nodiscard]] bool sync_instruments() const noexcept { return sync_instruments_; }

    /// 当前合规计数器（契约 td-status §2.3 的 `ext.compliance`；`TdApi` 推送状态帧时取）。
    [[nodiscard]] const ComplianceCounters& compliance_counters() const noexcept {
        return compliance_.counters();
    }

    /// 测试夹具专用：缩短合约加载超时时长（默认 5 分钟）。
    /// 与 `set_settlement_confirm_timeout_for_test` 同用途：让「真 TimerQueue 回调」可测，
    /// 而不是只验「定时器排上了」（排上的 lambda 是空壳也会绿）。
    void set_instruments_load_timeout_for_test(std::chrono::seconds timeout);
    /// 测试夹具专用：缩短资金查询看门狗时长（默认 5 分钟）。
    /// 与 `set_instruments_load_timeout_for_test` 同用途：让「真 TimerQueue 回调」可测。
    void set_trading_account_query_timeout_for_test(std::chrono::seconds timeout);
    /// 测试夹具专用：把一条 leg 的撤单定位上下文登记进 `order_ref_map_`（可多次调用以模拟
    /// 多 leg 父单 —— 每次登记一条 leg，互不覆盖）。
    ///
    /// 存在的唯一理由：生产里这条上下文由 `place_order()` 在每条 leg 发单成功后登记；撤单夹具
    /// 不需要先发一笔真委托，直接用本入口注入同一结构。没有它，`cancel_order()` 在真会话上只能
    /// 测到「未就绪 / 订单未登记」两条早退路径，正好漏掉本票要钉的字段构造、定位方式选择与
    /// 「N 个 leg 各发一次」。
    /// 注入的结构与 `place_order()` 写入的完全一致（见 td_account_session_pure.h）。
    void seed_cancel_context_for_test(DzOrderId order_id, const CancelContext& ctx) {
        order_ref_map_.insert_cancel_context(order_id, ctx);
    }
    /// 测试夹具专用：该父单已登记的 leg 撤单上下文 `OrderRef` 列表（登记顺序）。
    ///
    /// 为什么需要（#583 AC）：重启后 3 leg 的撤单请求走**方式 A**，而方式 A 的请求按契约
    /// 不带 `OrderRef`（会话级字段不得混进方式 A）——「三条请求的 `OrderRef` 各不相同」这条
    /// AC 在线上报文层只能表现为「三条 `OrderSysID` 各不相同」。leg 身份的另一半（每条 leg
    /// 自己的 `OrderRef` 各占一条、互不覆盖）在这一层断言，两层合起来才等于 AC 的本意。
    std::vector<std::string> cancel_leg_refs_for_test(DzOrderId order_id) const {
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
    /// 测试夹具专用：注入会话级 `FrontID` / `SessionID`（方式 B 撤单定位）。
    ///
    /// 生产由登录响应写入；无柜台环境的用例要覆盖「刚提交、回报未到 → 方式 B 撤单」只能
    /// 显式注入——否则 front/session 恒 0，方式 B 永远不可用，多 leg 撤单在**会话内**的
    /// 「逐 leg 各发一次」就没有可证伪的观察面（只能靠 seed 上下文的旁路）。
    void set_session_ids_for_test(int32_t front_id, int32_t session_id) {
        session_front_id_ = front_id;
        session_session_id_ = session_id;
    }
    /// 测试夹具专用：驱动生产 `load_trading_day_baseline()`（会话须先 `set_trading_day`）。
    ///
    /// 存在的唯一理由（#553）：重启后重建撤单定位信息的逻辑只在登录链里执行；撤单测试
    /// 只验「进程重启 → 登录日装载重建 → 重启前的挂单仍可撤」，不必驱动完整登录链
    /// （假 CTP 库 / TestHarness 已可在无柜台环境驱动登录链，见 #906/#908）。本函数直接走
    /// 装载入口且不碰 `api_`；装载失败返回 false（生产由 `on_rsp_user_login` 按登录失败处理）。
    bool load_trading_day_baseline_for_test() { return load_trading_day_baseline(); }

    /// 手动刷新请求（契约 td-refresh）：Ready 时置脏一次并返回 true；
    /// 非 Ready / 已离开会话返回 false（调用方记 WARN，不改变账户状态）。
    /// 实际发送仍受账户查询通道的在途 / 最小间隔约束。
    bool request_fund_refresh();

    /// 最近一轮持仓查询是否成功 (未知方向使整轮快照不可信时置 false).
    /// 与「登录收尾是否完成」分开暴露: 会话未登录 / 收尾未完成时本标志可能恒为 false,
    /// 拿它断言「未知方向按查询失败处置」会恒真 (issue #367 审查 F9).
    bool position_query_ok() const noexcept { return position_query_ok_; }

    /// 取走「跨交易日 → 主动登出」请求 (ADR 0049 决策 5 / 契约 td-data-sync §3 §7).
    /// 回报处理路径判定回报不能自证属于当前会话交易日时置位; TdApi::dispatch 在本事件处理完、
    /// 用完本会话之后取走并走既有 disconnect 路径登出 —— 登出会 erase 会话, handler 不能自毁.
    /// 取走即清零 (单次语义: 同一会话只请求一次登出).
    bool take_cross_day_logout_request() noexcept {
        const bool requested = cross_day_logout_requested_;
        cross_day_logout_requested_ = false;
        return requested;
    }

    /// 未知枚举累计计数 (按种类). TdApi 在拼状态帧 ext 时读取.
    const UnknownEnumCounts& unknown_enum_counts() const noexcept { return unknown_enum_counts_; }

    /// 重推各追加流最后一条 (委托/成交, 原 seq 直接写帧, 不落库不过滤器,
    /// spec §4.2 "最后一条重推"). 由 TdApi 在 Ready 广播之后调用.
    void repush_last_records();

    /// 注入独立只读连接提供器 (TdApi 注入, 供登录日装载用; 可空).
    /// 返回 nullptr 表示库不可用, 登录日装载失败按登录失败路径处理 (ADR 0045).
    void set_read_db_provider(std::function<SQLite::Database*()> provider) {
        read_db_provider_ = std::move(provider);
    }

    /// 释放 td 事件 (主线程 drain 队列时调用, type >= 100 走 td_delete_event_data).
    /// 非 td 事件调 event.delete_data(). data 为 nullptr 时 no-op.
    static void delete_event(Event& event) noexcept;

private:
    // === 内部辅助 ===
    void req_authenticate();
    void req_login();
    void req_settlement_confirm();

    /// 发出一次结算单确认请求 (首次 / 超时后重发, #790)。
    ///
    /// 与 `req_settlement_confirm()` 分开: 后者负责「进入 Confirming」的一次性收口,
    /// 本函数只负责「第 N 次尝试」——超时重发要复用同一条发送 + 看门狗武装路径,
    /// 否则重发路径会缺看门狗 (账户永久停在 Confirming) 或缺请求号 (响应无法归位)。
    /// 失败出口仍唯一: 发送被拒与响应失败/超时都经 `notify_settlement_confirm_failed`。
    void send_settlement_confirm_request();

    /// 推送一条状态机通知 (td 登录链失败出口的**唯一**推送实现, #493).
    ///
    /// 五条登录链失败助手 (#407 登录 / #488 结算确认 / #488 合约加载 / #790 持仓查询等)
    /// 原本各自逐字重复 「取状态机转移返回值 → 判空 → 判 notify_ → 拼消息 → 调 notify_ → 两层
    /// catch」; 每加一条失败路径就要再拷一份。收敛到这里后, 各出口只剩「转状态 (含收定时器)
    /// + 拼消息 + 调本函数」。
    ///
    /// 两个早退对应原本各写一遍的两处判断:
    /// - `!notif`: 状态机拒绝了这次转移 (此刻不在该出口对应的那一段状态, 具体是哪一段由各
    ///   调用点说明; 典型为已断线 / 已登出, 状态机已记 WARN) —— 此刻弹窗对不上界面状态,
    ///   不推送。注意这不等于「只有真实登录尝试才推送」: 该情形同样静默, 是有意取舍
    ///   (断线场景由 Offline / 重连反馈兜底)。
    /// - `!notify_`: 未注入 (测试 / 无 UI) —— 状态已转移, 仅少一条通知, 不产生日志噪音。
    ///
    /// 异常兜底: `notify_` 可能抛 (UI 通道故障), 必须在此吞掉 —— 调用点在 TdApi 主循环与
    /// TimerQueue 回调上, 异常逃逸会中断状态机流程 / 打穿主循环。
    ///
    /// **范围**: 覆盖「消费状态机转移返回值」的登录链失败出口，以及跨日登出通知
    /// （`request_cross_day_logout` 构造 `TdNotification` 后经本出口推送，正常路径仍为
    /// ERROR + popup）。本类另有若干直接 `notify_(字面量 level, ...)` 的通知 (合规告警 /
    /// 运行期资金刷新失败 / 合约加载完成 / 结算单查询失败 / 拒单通知 / 未知枚举 /
    /// 回放外部告警) —— 它们各自带异常兜底, 形态不同, 不在本 helper 范围。
    ///
    /// @param notif 状态机转移返回的通知 (level / popup 由状态机决定)
    /// @param message 已拼好的中文通知正文 (各出口用对应的 `*_failed_message` 纯函数构造)
    /// @param prose 异常兜底日志格式串的 prose 部分 (各出口沿用自己收敛前那句 lower-case
    ///   English 措辞, 使日志行与收敛前逐字一致)。
    ///   **静态覆盖** (#506): `scripts/check_log_format.py` 把本调用纳入扫描, R3/R5 (非英文 /
    ///   prose 大小写与句号) 对第三实参生效; 提取口径是「实参表内首个字符串字面量」, 因此
    ///   前两个实参须保持变量/表达式形态 (message 由 `*_failed_message` 构造), 不要在实参里
    ///   直接写字面量。prose 与调用起始跨行 (本类三处) 也被覆盖。
    void push_notification(const std::optional<TdNotification>& notif,
                           const std::string& message,
                           std::string_view prose);

    /// 有界终态去重键集合（#932 / #934 / #936 共用）：保留最近 `kMaxKeys`（64）条键及其
    /// FIFO 顺序；重复键返回 false 且不改动集合，新键登记并在超出上限时驱逐最旧键。
    struct BoundedKeySet {
        static constexpr std::size_t kMaxKeys = 64;

        /// 尝试登记 key：已存在返回 false（重复）；新键登记并驱逐超出上限的最旧键，返回 true。
        [[nodiscard]] bool insert(const std::string& key) {
            if (keys.contains(key)) {
                return false;
            }
            order.push_back(key);
            keys.insert(key);
            while (order.size() > kMaxKeys) {
                keys.erase(order.front());
                order.pop_front();
            }
            return true;
        }

        /// 清空全部已登记键（断线/登出）。
        void clear() {
            order.clear();
            keys.clear();
        }

        std::deque<std::string> order;
        std::unordered_set<std::string> keys;
    };

    /// 改密在途项（#931）：按键 = CTP `nRequestID`。`generation` 用于兜底拒绝跨会话代际的
    /// 迟到响应（断线/重连时在途表已清空，此字段是纵深防御）。
    struct PendingPasswordUpdate {
        int32_t platform_request_id = 0;  ///< 平台请求 `request_id`（RSP 原样回填）
        std::string password_type;        ///< "U" / "A"
        std::string old_password;         ///< 旧密码（仅失败原因脱敏用，不得落日志）
        /// 新密码（U 成功回写会话内存 + 失败原因脱敏用，不得落日志/通知/RSP 明文）
        std::string new_password;
        uint64_t generation = 0;  ///< 发起时的 `generation_`
    };

    /// 改密结果统一出口（#931）：写 `DZ_FRAME_TD_PASSWORD_UPDATE_RSP` → U 成功回写会话内存
    /// 密码并同步配置 → 发一条结果 `NOTIFY_UI`（成功 INFO / 失败 ERROR，popup=false）。
    /// @param pending 已从在途表取出的在途项
    /// @param error_id 0 = 成功；非 0 = 失败（CTP ErrorID 或本地兜底 1）
    /// @param error_msg 失败原因（UTF-8，可为空；成功时传空串）
    void handle_password_update_result(const PendingPasswordUpdate& pending,
                                       int error_id,
                                       const std::string& error_msg);
    /// OnRspUserPasswordUpdate / OnRspTradingAccountPasswordUpdate 共用收口（#931）：
    /// 按 `nRequestID` 查在途表；未命中（迟到 / 重复 / 非本会话）只记 WARN 并返回（不写
    /// RSP、不通知、不改会话/配置）。命中则回填平台 `request_id` 与类型、erase 后交统一出口。
    void handle_password_update_rsp(std::string_view expected_password_type,
                                    int ctp_request_id,
                                    const std::optional<CThostFtdcRspInfoField>& rsp_info);

    /// 出入金在途项（#932）：键 = CTP `nRequestID`。`generation` 用于拒绝跨会话代际的迟到
    /// 响应（断线/重连时在途表已清空，此字段是纵深防御）。
    struct PendingTransfer {
        int32_t platform_request_id = 0;  ///< 平台请求 `request_id`（RSP/RTN 原样回填）
        std::string trade_code;           ///< "202001" 入金 / "202002" 出金
        double trade_amount = 0.0;        ///< 金额
        std::string bank_id;              ///< 业务键回退用
        std::string bank_account;         ///< 业务键回退用
        std::string currency_id;          ///< 业务键回退用
        int32_t cust_type = 0;            ///< 业务键回退用（0 个人 / 1 机构）
        /// 仅用于对柜台 ErrorMsg 做失败原因脱敏（#932 R1）；不得落日志 / 帧。
        std::string bank_password;
        std::string future_password;
        uint64_t generation = 0;  ///< 发起时的 `generation_`
    };

    /// 出入金业务键（#932）：RTN / ErrRtn 无 `RequestID` 回显时的关联回退维度。
    struct TransferBusinessKey {
        std::string trade_code;
        double trade_amount = 0.0;
        std::string bank_id;
        std::string bank_account;
        std::string currency_id;
        int32_t cust_type = 0;
    };

    /// 终态去重（#932）：键已见过返回 true 并丢弃（不写帧/不通知/不改在途）；否则登记并
    /// 保留最近 64 条已结算键。`dedup_request_id` 传 `resolve_transfer_pending` 解析出的
    /// `platform_request_id`（唯一命中在途时 = 平台编号；未解析到/歧义时为 0），不得传 CTP
    /// 原始回显（回显 0 的连续两笔合法请求会被误判重复）。
    [[nodiscard]] bool transfer_result_is_duplicate(int32_t dedup_request_id,
                                                    std::string_view trade_code,
                                                    double trade_amount,
                                                    int error_id,
                                                    std::string_view transfer_status,
                                                    int32_t time);

    /// 出入金在途关联（#932）：回显 `RequestID` 优先（在途表按 platform_request_id 唯一
    /// 命中 → 回填并返回在途键；无在途项但回显 > 0 → 仍以回显为 request_id，返回 0），
    /// 否则按业务键唯一匹配回退；歧义/无匹配 → request_id=0 且返回 0（不清理在途）。
    [[nodiscard]] int resolve_transfer_pending(const TransferBusinessKey& keys,
                                               int32_t echoed_request_id,
                                               int32_t* platform_request_id);
    /// 从在途表删除指定键（幂等）。
    void erase_transfer_pending(int ctp_request_id);

    /// 银行余额查询在途项（#934）：键 = CTP `nRequestID`。`generation` 用于拒绝跨会话
    /// 代际的迟到响应（断线/重连时在途表已清空，此字段是纵深防御）。
    struct PendingBankBalance {
        int32_t platform_request_id = 0;  ///< 平台请求 `request_id`（RSP 原样回填）
        std::string bank_id;              ///< 业务键 / RSP 回填
        std::string bank_account;         ///< 业务键 / RSP 回填
        std::string currency_id;          ///< 业务键 / RSP 回填（归一后的币种）
        int32_t cust_type = 0;            ///< 业务键（0 个人 / 1 机构）
        /// 仅用于对柜台 ErrorMsg 做失败原因脱敏（#934）；不得落日志 / 帧。
        std::string bank_password;
        std::string future_password;
        uint64_t generation = 0;  ///< 发起时的 `generation_`
    };

    /// 银行余额查询业务键（#934）：OnRtn / OnErrRtn 无 `RequestID` 回显时的关联回退维度。
    struct BankBalanceBusinessKey {
        std::string bank_id;
        std::string bank_account;
        std::string currency_id;
        int32_t cust_type = -1;
    };

    /// 银行余额查询结果去重（#934）：已见过返回 true；否则登记并保留最近 64 条。
    /// `request_id > 0` 以平台编号为键；`request_id == 0` 用内容键。
    [[nodiscard]] bool bank_balance_result_is_duplicate(int32_t dedup_request_id,
                                                        std::string_view bank_id,
                                                        std::string_view bank_account,
                                                        int error_id,
                                                        std::optional<double> bank_use_amount,
                                                        std::optional<double> bank_fetch_amount,
                                                        int32_t time);

    /// 银行余额查询在途关联（#934）：回显 `RequestID > 0` 直接作为 request_id（在途命中
    /// 平台号则一并返回清理键）；否则按业务键唯一匹配回退；歧义/无匹配 → 0（不清理在途）。
    [[nodiscard]] int resolve_bank_balance_pending(const BankBalanceBusinessKey& keys,
                                                   int32_t echoed_request_id,
                                                   int32_t* platform_request_id);

    /// 银行余额查询统一写帧出口（#934）：写 `DZ_FRAME_TD_BANK_BALANCE_RSP` 一次。
    /// 不落库、不刷新资金、不发通知。
    void emit_bank_balance_rsp(int32_t platform_request_id,
                               std::string_view bank_id,
                               std::string_view bank_account,
                               std::string_view currency_id,
                               int error_id,
                               const std::string& error_msg,
                               std::optional<double> bank_use_amount,
                               std::optional<double> bank_fetch_amount,
                               int32_t time);
    /// 10 秒超时收口（#934）：只清在途并记 WARN，不写帧。
    void on_bank_balance_timeout(int ctp_request_id);
    /// 取消银行余额查询超时定时器（幂等）。
    void cancel_bank_balance_timer();

    // === OnRspError 收口（#968：从 on_rsp_error 拆出的命名辅助） ===
    /// OnRspError 命中在途银行余额项时收口；返回 true = 已消费（调用方 return）。
    [[nodiscard]] bool handle_bank_balance_rsp_error(
        int ctp_request_id, const std::optional<CThostFtdcRspInfoField>& rsp_info);
    /// OnRspError 命中在途出入金项时收口；返回 true = 已消费（调用方 return）。
    [[nodiscard]] bool handle_transfer_rsp_error(
        int ctp_request_id, const std::optional<CThostFtdcRspInfoField>& rsp_info);
    /// OnRspError 命中在途改密项时收口；返回 true = 已消费（调用方 return）。
    [[nodiscard]] bool handle_password_update_rsp_error(
        int ctp_request_id, const std::optional<CThostFtdcRspInfoField>& rsp_info);
    /// OnRspError 查询类错误统一入口：代际守卫 → error_id/error_msg 计算 → route_query_error。
    void handle_query_rsp_error(int ctp_request_id,
                                const std::optional<CThostFtdcRspInfoField>& rsp_info);
    void handle_query_error_instrument(int ctp_request_id,
                                       int error_id,
                                       const std::string& error_msg);
    void handle_query_error_position(int ctp_request_id,
                                     int error_id,
                                     const std::string& error_msg);
    void handle_query_error_trading_account(int ctp_request_id,
                                            int error_id,
                                            const std::string& error_msg);
    void handle_query_error_transfer_serial(int ctp_request_id,
                                            int error_id,
                                            const std::string& error_msg);
    void handle_query_error_settlement(int ctp_request_id,
                                       int error_id,
                                       const std::string& error_msg);
    void handle_query_error_settlement_confirm(int ctp_request_id,
                                               int error_id,
                                               const std::string& error_msg);
    void handle_query_error_unmatched(int ctp_request_id,
                                      int error_id,
                                      const std::string& error_msg);

    /// 出入金统一失败出口（#932）：写 `DZ_FRAME_TD_TRANSFER_RSP` → 置脏资金刷新 → 发一条
    /// ERROR `NOTIFY_UI`（popup=false）。异常不逃逸。
    void emit_transfer_failure(int32_t platform_request_id,
                               std::string_view trade_code,
                               double trade_amount,
                               int error_id,
                               const std::string& error_msg);
    /// OnRspFromBankToFuture / OnRspFromFutureToBank 共用收口（#932）。
    void handle_transfer_rsp(std::string_view expected_trade_code,
                             int ctp_request_id,
                             const std::optional<CThostFtdcRspInfoField>& rsp_info);
    /// OnErrRtnBankToFuture / OnErrRtnFutureToBank 共用收口（#932）。
    void handle_transfer_err_rtn(std::string_view expected_trade_code,
                                 const std::optional<CThostFtdcReqTransferField>& req_transfer,
                                 const std::optional<CThostFtdcRspInfoField>& rsp_info);
    /// OnRtnFromBankToFuture / OnRtnFromFutureToBank 共用收口（#932）：
    /// 关联 → 去重 → 写 `DZ_FRAME_TD_TRANSFER_RTN` + 置脏刷新 + 结果通知。
    void handle_transfer_rtn(const CThostFtdcRspTransferField& rsp_transfer);

    /// 银行发起/冲正事件去重（#936）：键已见过返回 true（重复只记日志丢弃，不置脏/不通知）；
    /// 否则登记并保留最近 64 条业务键（FIFO）。
    [[nodiscard]] bool bank_event_is_duplicate(const std::string& key);
    /// 银行发起/冲正公共通知出口（#936）：`notify_` 非空时调用一次（popup=false），
    /// 异常不逃逸；通知与去重不依赖 Ready。
    void notify_bank_event(DzNotifyLevel level,
                           const std::string& message,
                           std::string_view event_name);
    /// 银行发起转账回调公用收口（#936，2 个回调共用）：去重 → 置脏资金刷新 + 转账流水重查 →
    /// 一条通知（成功 INFO / 失败 ERROR / 已被冲正 WARN）→ 日志。
    /// @param event_name 回调名（去重键与日志用）
    /// @param direction_trade_code 回调名决定的方向业务码（"202001" 入金 / "202002" 出金）
    void on_bank_transfer_rtn(std::string_view event_name,
                              std::string_view direction_trade_code,
                              const CThostFtdcRspTransferField& rsp_transfer);
    /// 冲正结果回调公用收口（#936，6 个回调共用）：去重 → 置脏 → 一条通知（成功 WARN /
    /// 失败 ERROR）→ 日志。
    void on_bank_repeal_rtn(std::string_view event_name,
                            std::string_view direction_trade_code,
                            const CThostFtdcRspRepealField& rsp_repeal);
    /// 手工冲正错误回报公用收口（#936，2 个回调共用）：去重 → 置脏 → 一条 ERROR 通知 → 日志。
    void on_bank_manual_repeal_err(std::string_view event_name,
                                   std::string_view direction_trade_code,
                                   const std::optional<CThostFtdcReqRepealField>& req_repeal,
                                   const std::optional<CThostFtdcRspInfoField>& rsp_info);

    /// 合规阈值越限统一出口（#585 / ADR 0070 决策 8）：逐条记 WARN 日志 + `NOTIFY_UI` 弹窗。
    ///
    /// **不复用风控拒绝帧**（ADR 0070 决策 8）：`DZ_FRAME_TD_RISK_REJECT` 承载「拦截」语义，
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
    /// 是否出常驻 toast 由 {@link is_insufficient_funds_reject} 判据在调用点决定
    /// （ADR 0080 决策 3 的 toast 白名单）：柜台「资金不足」类拒单需要操作员第一时间补资金，
    /// 传 `popup = true`；其余拒单（策略试探、跨期套利的高频同类拒单）只进消息中心
    /// （`popup = false`），常驻会把界面堆满。去重折叠由 dzweb 统一做（ADR 0060 决策 4），
    /// 本函数不限频。异常不逃逸（通知是辅助通道）。
    ///
    /// @param message 已拼好的中文通知正文（纯 prose，不含 `| k=v`）
    /// @param popup 是否出常驻 toast（false = 只进消息中心）
    void notify_order_rejected(const std::string& message, bool popup);

    /// 账户展示名（ADR 0056 决策 3/4）：`account_display_name_` trim 后非空则用它，
    /// 空则回落 `account_id_`。只给通知正文用，不参与路由 / 交易库 / 状态机。
    [[nodiscard]] std::string display_name() const;

    /// 认证失败统一出口 (#489 并入 #494): 状态机转 AuthFailed + 写 last_error + 上浮 UI 通知.
    ///
    /// 与 notify_login_failed 同一问题形态: 两个调用点 (OnRspAuthenticate 被拒 / 10 秒超时)
    /// 此前都丢弃了状态机返回值, 账户静默停在 2/10「已连接」——用户只看到连接成功, 不知道
    /// 认证已经失败, 而这正是本该修复的缺陷。本票同时把失败位置改对: 停在 3/10「认证失败」
    /// (ADR 0059 决策 1), 不再回退。
    ///
    /// 超时与柜台拒绝走同一出口 (ADR 0059 决策 5): 同一失败态、同一 last_error 写入,
    /// 由 code 区分。
    ///
    /// @param code 段内原因码 (auth_rejected 带 CTP error_id / auth_timeout)
    /// @param reason 失败场景 (中文, 供 last_error.message 与通知正文)。柜台拒绝时传 CTP
    ///   `ErrorMsg` 原文 (如「CTP:用户认证失败」, 错误码走 error_id 字段不在正文重复);
    ///   超时传固定文案「10 秒内未收到柜台的认证响应」; 无详情传空串 (前端按 code 兜底)。
    ///   不复用状态机的通用文案「认证失败」——只说失败不说原因, 用户拿不到可用信息。
    /// 时序: 必须先 on_authenticate_failed() 转状态再通知 (与 md 一致)。异常不逃逸
    /// (push_notification 兜底)。状态机拒绝转移 (此刻不在 Authenticating, 如前置已断线或
    /// 已登出) 时不推送, 见 push_notification 的 `!notif` 说明。
    void notify_auth_failed(TdFailureCode code, const std::string& reason, int error_id = 0);

    /// 登录失败统一出口 (#407 / #495): 状态机停在 `LoginFailed` + 写 last_error + 上浮 UI 通知.
    ///
    /// 失败后停在 5/10「登录失败」这个失败态 (ADR 0059 决策 1), 界面本身已显示异常;
    /// 但状态帧的 `state` 只回答「停在哪一段」, 段内原因 (柜台拒绝 / 超时 / 交易日无效 /
    /// 基准装载失败) 由 `last_error.code` 回答, 二者在同一次转移写出 (契约 td-status §2.5)。
    /// 本进程不在同一登录链内重发登录 (#406; 下一个登录时刻由排程自动「先登出、再登录」,
    /// #791), 所以失败也必须让用户看见, 否则账户会静默卡住。
    ///
    /// @param code 段内原因码 (login_rejected / login_timeout / login_parse_error /
    ///   day_load_failed / login_send_failed)。它与 reason 一起写进 last_error,
    ///   并决定通知前缀措辞。
    /// @param reason 失败场景 (中文, 供 last_error.message 与通知正文)。柜台拒绝时传 CTP
    ///   `ErrorMsg` 原文 (错误码走 error_id 字段, 不在正文重复); 超时 / 解析 / 装载失败传
    ///   固定文案; 无详情传空串 (前端按 code 兜底)。不复用状态机的通用文案
    ///   「交易登录失败」——只说失败不说原因, 用户拿不到可用信息。
    /// @param error_id CTP ErrorID (仅 login_rejected 有意义, 无 rsp_info 时为 -1;
    ///   其余传 0 —— 0 在契约里表示「无 CTP 错误码」)。
    ///
    /// 时序: 必须先 on_login_failed() 转状态再通知 (与 md 一致)。异常不逃逸 (push_notification
    /// 兜底)。状态机拒绝转移 (此刻不在 LoggingIn, 如前置已断线或已登出) 时不推送, 见
    /// push_notification 的 `!notif` 说明。
    void notify_login_failed(TdFailureCode code, const std::string& reason, int error_id = 0);

    /// 结算单确认失败统一出口 (#488 / #496): 取消看门狗 + 状态机转失败态 + 失败原因上浮 UI.
    ///
    /// 与 notify_login_failed 同一问题形态: on_settlement_confirm_failed() 停在
    /// `SettlementConfirmFailed` (进度 7/10「结算单确认失败」, #496 起不再回退 LoggedIn)。
    /// 本进程不在同一登录链内自动重试 (#406; 下一个登录时刻由排程自动恢复, #791),
    /// 不上浮就是静默停下。调用方不再各自处置状态机返回值
    /// (此前 5 个调用点全部丢弃了通知, 失败无痕)。
    ///
    /// @param code 段内原因码 (**只有** settlement_rejected; 超时不再进本出口, 见
    ///   `on_settlement_confirm_timeout`)。它与 reason 一起写进 last_error。
    /// @param reason 失败场景 (中文, 供 last_error.message 与通知正文; 如「柜台拒绝，错误码
    ///   3：...」)。柜台拒绝以外的发送被拒也归 `settlement_rejected`
    ///   (契约 td-status §2.5: 发送被拒不是柜台裁决, 但同属「被拒」)。
    /// @param error_id CTP ErrorID (仅柜台拒绝响应有意义, 其余传 0)
    /// 时序: 必须先 on_settlement_confirm_failed() 转状态再通知 (与 md 一致)。异常不逃逸。
    /// 状态机拒绝转移 (此刻不在 Confirming: 已断线 / 已登出 / 看门狗已收口后又来了迟到失败)
    /// 时不推送, 见 push_notification 的 `!notif` 说明。
    void notify_settlement_confirm_failed(TdFailureCode code,
                                          const std::string& reason,
                                          int error_id = 0);

    /// 合约加载失败统一出口 (#488 / #496): 取消加载定时器 + 状态机转失败态 + 失败原因上浮.
    ///
    /// 同上: 停在 `InstrumentsLoadFailed` (8/10「合约加载失败」), 且不会有下一次尝试 ——
    /// 必须让用户看见。
    /// @param code 段内原因码 (instruments_rejected / instruments_timeout)。其中
    ///   `instruments_rejected` 覆盖三种来源 (查询发送被拒 / `OnRspError` 错误响应 /
    ///   `is_last` 带错误) —— 三者对用户是同一件事: 柜台侧拒绝了这次加载。
    /// @param reason 失败场景 (中文; 如「柜台拒绝，错误码 3：...」/「查询 5 分钟未收到最后一批
    ///   响应」/「发送合约查询请求失败（ret=-2）」)。状态机拒绝转移 (此刻不在
    ///   LoadingInstruments) 时不推送, 见 push_notification 的 `!notif` 说明。
    /// @param error_id CTP ErrorID (仅柜台错误响应有意义, 其余传 0)
    void notify_instruments_load_failed(TdFailureCode code,
                                        const std::string& reason,
                                        int error_id = 0);

    /// 认证 10 s 超时收口 (#489 并入 #494): 生产由 TimerQueue 回调, 测试经
    /// `expire_auth_timeout_for_test` 注入同一条路径 (不 sleep)。
    /// 已离开 Authenticating (响应已到 / 已断线 / 已登出) 时忽略迟到超时。
    void on_auth_timeout();

    /// 登录 10 s 超时收口 (#495): 生产由 TimerQueue 回调, 测试经
    /// `expire_login_timeout_for_test` 注入同一条路径 (不 sleep)。
    /// 已离开 LoggingIn (响应已到 / 已断线 / 已登出) 时忽略迟到超时。
    void on_login_timeout();

    /// 连接 30 s 超时收口 (#495): 生产由 TimerQueue 回调, 测试经
    /// `expire_connect_timeout_for_test` 注入同一条路径 (不 sleep)。
    /// 例外路径 (ADR 0059 决策 7): 回 `Idle` 不进失败态, 只写 last_error + 通知。
    /// 已离开 Connecting (前置已连上 / 已登出) 时忽略迟到超时。
    void on_connect_timeout();

    /// 结算单确认看门狗超时收口 (#488; #790 起重发一次): 生产由 TimerQueue 回调, 测试经
    /// `expire_settlement_confirm_timeout_for_test` 注入同一条路径 (不 sleep)。
    ///
    /// 预算内 (kSettlementConfirmMaxAttempts) → 保持 `Confirming` 并重发一次 (迟到成功响应
    /// 仍会被接受, 不再误判成失败); 预算用尽 → `on_settlement_unconfirmed()` 置「结算单
    /// 未确认」标记并继续登录链 (Confirming -> LoadingInstruments)。
    /// 已离开 Confirming (响应已到 / 已断线 / 已登出) 时忽略迟到超时。
    void on_settlement_confirm_timeout();

    /// 触发合约查询 (设计 §7.2), 进入 LoadingInstruments 状态.
    /// 失败/超时调 notify_instruments_load_failed，停在 InstrumentsLoadFailed (8/10
    /// 「合约加载失败」)，不回退 LoggedIn (#496)。
    void req_qry_instrument();
    void cancel_connect_timer();
    void cancel_login_timer();
    /// 取消合约加载超时定时器 (I2)
    void cancel_instruments_load_timer();
    /// 武装合约加载看门狗（幂等：已在计时则不动）。
    ///
    /// 看门狗计的是「**这一整段加载过程**的总时长」，不是单次请求——流控 `-3` 的 1.5s 重试
    /// 属于这段过程内，不该无限续命。因此本函数只在**尚未武装**时排一次定时器，
    /// 每条重试路径都调它不会把 deadline 往后推（#508：`-3` 分支此前完全不武装，
    /// 持续流控会让账户永久停在 8/10）。
    void arm_instruments_load_watchdog();
    /// 武装资金查询看门狗（幂等：本次会话已在计时则不动）。
    ///
    /// 与 {@link arm_instruments_load_watchdog} 同型：量的是整段查询过程的 5 分钟上限，
    /// 流控 `-3` 的 1.5s 重试不续命（#508）。用**本会话独占的 timer id**（见成员注释），
    /// 清理点与合约看门狗一致：断连 / 前置断开 / 查询收口 / 失败收口。
    void arm_account_query_watchdog();
    /// 取消资金查询看门狗（查询收口、断连、登出时清理，不留残留定时器）
    void cancel_account_query_watchdog();
    /// 取消结算单确认看门狗定时器 (#488; 收到响应 / 断连 / 登出时清理).
    void cancel_settlement_confirm_timer();
    /// 取消基准持仓查询的重试定时器 (查询成功 / 重试耗尽 / 断连时清理, 不留残留定时器).
    void cancel_position_query_retry_timer();
    /// 取消基准持仓查询单次尝试的超时定时器.
    void cancel_position_query_timeout_timer();

    // === 登录收尾：结算单查询 (#739, 契约 td-status §2.2 / td-data-sync §4) ===
    /// 由登录收尾状态机进入 `kQuerySettlement` 时调用：状态机 LoadingInstruments ->
    /// QueryingSettlement (9/10) 并发起 `ReqQrySettlementInfo`。
    void begin_settlement_query();
    /// 发起结算单查询（与合约/持仓/资金查询共用 pacer 闸门 + request_id + 看门狗）。
    /// `TradingDay` 留空 = 查柜台当前交易日的结算单；落库日期取响应里的 TradingDay。
    void req_qry_settlement_info();
    /// 结算单查询失败/超时收口（**非致命**）：WARN + 一条 popup=false 通知，随后照常
    /// 推进登录收尾到 Ready（契约 td-status §2.2）。重复调用幂等。
    void on_settlement_query_failed(std::string_view reason);
    /// 武装结算单查询看门狗（幂等：已在计时则不动；流控 -3 重试不续命）。
    void arm_settlement_query_watchdog();
    /// 取消结算单查询看门狗（查询收口 / 断连 / 登出时清理）。
    void cancel_settlement_query_watchdog();

    /// 推 DzOrderReport 到 SHM (DZ_FRAME_ORDER_REPORT, 通用字段, 不含 CTP 特有).
    void write_order_rpt(const DzOrderReport& rpt);

public:
    /// 把一个**待推**的父单聚合行排入本处理轮次的合并队列（#581 / ADR 0067 决策 8）。
    ///
    /// 为什么必须合并：AUTO 拆 3 leg 时同一父单在一个处理轮次内会产生最多 3 次状态变化。
    /// 逐次推帧会让帧量变成拆单前数倍，而下游每帧 JSON 构造 + dump 的成本远高于 td 侧写帧
    /// （实测 2439 ns vs 42.6 ns，ADR 0067 决策 8）。合并键 = 父单 `order_id`，同键只保留**最新**
    /// 状态（帧语义是「该父单的当前态」，不是事件流）。
    ///
    /// **seq 与落库都在 flush 时确定**（不在入队时）：
    /// - seq 必须是**写出那一刻**分配的，才能满足契约 td-data-sync §2 的两条不变量
    ///   「shm 帧序 = seq 序」与「同一事件帧与 DB 行同 seq」。若入队时就取号，同批次里
    ///   紧跟着写的 `POSITION_INFO`（`push_position` 现场取号）或成交帧会拿到更大的 seq 抢先
    ///   写出，随后 flush 出的这条父单帧 seq 更小 → 消费端 `admit` 按 `seq <= last_applied`
    ///   直接吞掉（`libs/trading/src/td_ingest.cpp`），**这条带最新状态的帧静默丢失**。
    /// - 落库也必须在 flush 时做同一件事，否则 DB 行的 seq 与帧 seq 分叉，回补覆盖区间算错。
    ///
    /// 由 `TdApi::run` 在每一批事件处理完之后调用 {@link flush_pending_order_reports}。
    /// 测试夹具必须显式调用它（见 `flush_pending_order_reports_for_test`）。
    void queue_order_report(const OrderRecord& record);

    /// 推空全部待推的父单聚合行（一轮处理结束）：逐条**分配 seq** → 写 SHM 帧 → 落库。
    /// 分配 seq 后同步回写 `ReportFilter` 父单行与最新帧（`writeback_parent_seq`），
    /// 保证 `find_order()` / `find_latest_order()` 拿到真实 seq。
    /// 生产由 `TdApi::run` 在每个事件批次之后调用；顺序 = 入队顺序（同键已折叠）。
    void flush_pending_order_reports();

private:
    /// 按装配缝创建 CTP API（ADR 0085 决策 2）的唯一实现点。
    /// 非空工厂调用工厂（返回空指针抛创建失败，不回退真实库）；空工厂调
    /// `CreateFtdcTraderApi(flow_dir)`。构造期（仅非空工厂）与 `open()` 共用。
    [[nodiscard]] CThostFtdcTraderApi* create_trader_api(const std::string& flow_dir);

    /// 待推的父单聚合行（同父单只保留最新一行）。
    struct PendingOrderReport {
        int64_t order_id = 0;
        OrderRecord record{};
    };
    std::vector<PendingOrderReport> pending_order_reports_;

    /// 该父单是否有待推行（`refresh_order_avg` 据此决定「更新待推行」还是「立即写出」）。
    PendingOrderReport* find_pending_order_report(int64_t order_id) noexcept;

    /// 推 DzTradeReport 到 SHM (DZ_FRAME_TRADE_REPORT, 通用字段).
    void write_trade_rpt(const DzTradeReport& rpt);

    /// C3: 推拒绝订单回报到 SHM (status=REJECTED), 让策略进程感知拒单.
    /// @param req 原始下单请求 (含 order_id / instrument_id / direction 等)
    /// @param reason 拒绝原因 (中文, 写入 remark 字段)
    void reject_order(const DzOrderReq& req, const std::string& reason);

    /// C3: 推风控拒绝帧到 SHM (DZ_FRAME_TD_RISK_REJECT, 设计 §8.2)
    void write_risk_reject(const std::string& account_id,
                           const std::string& rule_name,
                           const std::string& reason);

    // === place_order 阶段辅助（#968：行为等价拆分，热路径不新增查找/拷贝/间接调用） ===
    /// 出账前枚举闸门（价格类型 → 开平 → 方向）。不合法时按原顺序记 WARN + reject_order，
    /// 返回 true = 已拒单（调用方 return）。必须排在就绪检查之前。
    [[nodiscard]] bool reject_unsupported_order_enums(const DzOrderReq& req);
    /// 父单骨架 + 全部计划 leg 的预登记（任何 `ReqOrderInsert` 之前完成）。
    /// @param first_order_ref 首条 leg 使用的 order_ref 基数（`order_ref_ + 1`）
    void seed_order_plan(const DzOrderReq& req,
                         const std::string& exchange_id,
                         const OrderPlan& plan,
                         int64_t first_order_ref);
    /// 冷路径：丢弃计划集中 [from_index, leg_count) 的 leg 槽（映射失败 / 发送失败共用）。
    void drop_planned_legs_from(DzOrderId order_id,
                                int64_t first_order_ref,
                                std::size_t from_index,
                                std::size_t leg_count);
    /// 冷路径：父单级映射回滚（`strategy_id` 与父单开平语义的父单级登记）。
    void rollback_parent_mappings(DzOrderId order_id);

    /// 持久化 OrderRecord (enqueue 到 PersistWriter, 含 CTP 扩展字段).
    void persist_order(const OrderRecord& r);

    /// 上报一条回报里的未知枚举: 每个种类计一次数 + ERROR 日志 + notify_ui (popup=false)
    /// (issue #367 上报口径). 只计数与通知, **不触发任何查询** (ADR 0049: 持仓无周期查询,
    /// 未知枚举由运维可观测性承接, 不由"重查纠正"承接).
    /// 通知按最小间隔限频 (kUnknownEnumReportIntervalS): 未知枚举可能每条回报都带,
    /// 逐条通知会刷爆前端通知环; 间隔内只计数与记日志.
    /// 只记日志不猜值; 调用方已把对应字段落成 UNKNOWN.
    void report_unknown_enums(const UnknownEnumSink& unknown);

    /// 持久化 TradeRecord.
    void persist_trade(const TradeRecord& r);

    /// 确保 holdings_ 中存在该合约的 PositionHolding (缺则创建).
    /// exchange_hint 为空时回退查 instrument_exchange_map_.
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

    /// 该合约是否为套利 / 组合合约 (product_class == DZ_PRODUCT_SPREAD).
    /// 组合合约不参与持仓统计 (ADR 0049 决策 6): 持仓查询行 / 成交 / 委托冻结一律跳过;
    /// 合约表未命中 (未加载) 返回 false —— 按普通合约处理, 不猜.
    bool is_spread_instrument(const std::string& instrument_id) const;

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

    /// 用 PositionHolding 单方向状态填充 DzPositionInfo (account/trading_day/seq).
    void fill_position_info(DzPositionInfo& pos, const PositionHolding& h, DzDirection dir);

    /// 推 DZ_FRAME_POSITION_INFO (2002): 分配 seq + 更新方向 seq + 可选持久化单行 upsert.
    void push_position(PositionHolding& h, DzDirection dir, bool persist = true);

    /// is_last 收口: 应用本轮查询累加器 (diff 推帧/零帧/活动委托重灌/PositionRebuild).
    void apply_position_query();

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

    /// 把一次冻结变更按方向推 `POSITION_INFO`（`apply_pre_freeze` / `release_freeze` 共用）。
    /// 无变更时什么都不做 —— 契约 §3 要求「未变化不推不落」。
    void push_freeze_change(PositionHolding& h, const SideChange& change);

    /// 登录日装载 (契约 td-data-sync §3 / ADR 0045 决策 5): 只装当前交易日的订单/成交,
    /// 初始化 seq 计数器（取 DB / 分配器 / 当前内存值三者最大，不回退）与重放过滤器基准.
    /// 失败按登录失败路径处理 (返回 false).
    bool load_trading_day_baseline();

    /// 成交后刷新委托记录（契约 §3：每笔成交且均价变化 → 新 seq + 推帧 + 落库，不依赖柜台顺序）。
    /// 基准无该 order_id（外部单/委托回报尚未到达）→ 只保留累计，等委托回报带走均价。
    /// 均价未变化 → 不推不落不分配 seq。
    void refresh_order_avg(int64_t order_id);

    /// LoadingInstruments 期间缓冲回报 (设计 §5.3)
    void buffer_order_rpt(const OnRtnOrderField& f);
    void buffer_trade_rpt(const OnRtnTradeField& f);
    void replay_buffered_reports();

    /// 发起基准持仓查询链 (登录收尾阶段一, CTP 流控串行): 重置重试预算后开始首次尝试.
    void req_qry_investor_position();
    /// 发起一次基准持仓查询尝试 (首次或重试; 由 req_qry_investor_position 与重试定时器调用).
    void req_qry_investor_position_once();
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
    /// 发起资金查询 (登录收尾阶段二; 只在持仓查询成功后发起).
    void req_qry_trading_account();
    /// 持仓查询成功 + 资金查询完结后的统一收尾:
    /// 结算单查询 -> 缓冲重放并 flush 待推委托 -> flush 屏障 -> on_settlement_query_done
    /// 转 Ready (#739)。
    /// 查询阶段未完成时调用 no-op (防御: 持仓查询重试耗尽后不会走到这里).
    void finalize_login();

    /// 尝试推进登录收尾状态机并执行对应阶段动作; 未达前置时停留.
    void drive_finalizer();

    /// 登录 flush 屏障的「两个写入者」等待（#643 / ADR 0073 决策 6）：先各自入队哨兵，
    /// 再并行等待两者排空（总超时 timeout，不因串行翻倍）。返回 true = 两个库的此前任务
    /// 都已提交。
    [[nodiscard]] bool wait_persist_flush_both(std::chrono::milliseconds timeout);

    /// 资金行写入来源（只影响日志，不影响写入语义）。
    enum class TradingAccountWriteSource { kLogin, kRuntime };
    /// 资金行唯一写入点（ADR 0045 决策 4）：持仓基准守卫 + 当日行 upsert + 新 seq +
    /// 推帧 + persist；登录收尾与运行期刷新共用。
    void apply_trading_account_row(const CThostFtdcTradingAccountField& row,
                                   TradingAccountWriteSource source);
    /// 查询通道复位（断线 / 重连 / 登出共用一处）：取消运行期定时器、清在途与请求 id。
    void reset_query_channel();
    /// 取消本会话的查询 / 登录 / 看门狗定时器（`disconnect` 与 `on_front_disconnected` 共用）。
    /// 不含银行余额超时定时器：它在 `reset_account_op_state` 里按原顺序取消。
    void cancel_session_timers();
    /// 作废在途账户操作状态（改密 / 出入金 / 银行余额及各自去重集合）；清银行余额表前
    /// 取消其超时定时器（保持既有顺序）；须在 `generation_` 递增之后调用。
    void reset_account_op_state();
    /// 运行期资金刷新：事件置脏（仅 Ready；登录缓冲/重放/未就绪不置脏）。
    /// @return true = 已置脏；false = 非 Ready 忽略
    bool mark_fund_refresh_dirty();
    /// 运行期转账流水查询：事件置脏（仅 Ready；与资金刷新同构、共用 lane 脏序号合并）。
    /// @return true = 已置脏；false = 非 Ready 忽略
    bool mark_transfer_serials_dirty();
    /// 按 lane 的 next_wake 排绝对时间定时器（无轮询；无待查则取消）。
    void schedule_query_lane_pump();
    /// 发送一笔运行期资金查询（经 lane 闸门；成功 note_sent + 10s 超时）。
    void send_runtime_trading_account(QueryKind kind, QueryPacer::TimePoint now);
    /// 发送一笔运行期转账流水查询（经 lane 闸门；成功 note_sent + 10s 超时）。
    void send_runtime_transfer_serial(QueryKind kind, QueryPacer::TimePoint now);
    /// 运行期查询失败收口：耗尽通知（限频 ERROR, popup=false）+ 安排下次退避。
    void handle_runtime_query_failure(QueryKind kind);
    /// 失败通知限频（每账户 5 分钟，单调时钟）。
    void notify_runtime_fund_failure();
    void notify_runtime_transfer_serial_failure();
    /// 10s 超时收口（生产由 TimerQueue 回调；测试经 `expire_runtime_query_timeout_for_test`）。
    void on_runtime_query_timeout(int request_id, QueryKind kind);
    void cancel_runtime_query_timeout();
    void cancel_runtime_transfer_serial_query_timeout();
    [[nodiscard]] QueryPacer::TimePoint query_now() const;

    /// 查询发送闸门（ADR 0055 决策 1）：pacer 不允许立即发送时，把 retry 用 TimerQueue
    /// 延后到最早合法时刻（绝对时间，无轮询），返回 true 表示已延后（调用方应 return）。
    /// 回调带代际/存活检查，断线重登后自动失效。
    bool defer_query_if_pacer_busy(const std::function<void()>& retry, std::string_view query_name);
    /// 查询已被 CTP 接受后登记在途（与 `note_query_done` 配对）。
    void note_query_sent();
    /// 查询收口（响应 / 失败 / 超时）退出在途；幂等。
    void note_query_done();
    /// 把当前规则快照重新解析到合约表的每个条目上（#579）。
    ///
    /// 只在 `set_trading_rules` 内调用：配置变更后整表重挂。指针来自快照内部的
    /// 按内容去重 arena，因此同一份规则在表中是**同一个指针**（换规则 = 换指针，不是改块）。
    void rebuild_instrument_rules();

    /// 清零本轮「未识别交易所」装载统计（#578）。
    /// 装载开始 / `is_last` 收口 / 断连三处共用 —— 两个成员字段手写三遍必然漂移，
    /// 而「is_last 清零」漏一处会让计数跨登录累积、ERROR 日志报错数字。
    void reset_unknown_exchange_stats() noexcept;

    /// 把待写合约缓冲**一次性**入队并清空（#624 / ADR 0071 决策 5）。
    ///
    /// 三个调用点共用（缓冲满 / `is_last` 收口 / 失败路径收口）：手写多遍必然漂移，而漏掉
    /// 失败路径那处会让「柜台中途报错时已攒的有效数据行」静默丢失。
    ///
    /// 缓冲为空时 no-op（不产生空事务、不刷日志）。`sync_instruments_ == false` 时缓冲本就
    /// 恒空，因此两个开关不会打架——判据只用「缓冲是否为空」，不再重复判开关（两处判据
    /// 迟早分叉）。
    void flush_instrument_persist_buffer();

    /// 清空待写合约缓冲（#624 / ADR 0071 决策 5）。
    ///
    /// `generation_` 变化（断连重连）时调用：上一轮的合约行属于**旧会话**，重连后会重新
    /// 全量查询，把陈旧数据落库只会污染 `updated_at` 并可能与新数据交错。
    void clear_instrument_persist_buffer() noexcept { instrument_persist_buffer_.clear(); }

    // === 成员 ===
    std::string account_id_;
    /// 配置里的 `account_name` 原值（未 trim；空串 = 未设置）。只供 `display_name()` 读取，
    /// 见 ADR 0056 决策 3/4 的展示回落口径。
    std::string account_display_name_;
    shm::OrderIdMeta& order_id_meta_;
    shm::MultiWriter& event_writer_;
    PersistWriters persist_writers_;
    MpmcQueuePtr event_queue_;
    dztrader::core::TimerQueue& timer_queue_;
    /// 账户状态通知回调 (可空; 会话内直调状态机的路径经它推送 2018, 契约 account-status)
    std::function<void(DzAccountState)> account_state_cb_;
    /// 账户级 UI 通知回调 (可空; 登录失败原因 / 登录 flush 屏障超时 ERROR 经它转 UI,
    /// 空则仅日志)
    AccountNotifyFn notify_;
    /// CTP API 创建工厂 (ADR 0085 决策 2; 空 = 生产走 CreateFtdcTraderApi, 非空 = 测试注入).
    TraderApiFactory api_factory_;

    CThostFtdcTraderApi* api_ = nullptr;
    std::unique_ptr<TdSpi> spi_;

    TdStateMachine state_machine_;
    /// 三层交易规则的拍平快照（#579）。可空 = 尚无规则（消费方 fail-closed）。由 `TdApi`
    /// 注入并在配置保存成功后整体替换。
    std::shared_ptr<const TradingRulesSnapshot> rules_snapshot_;
    /// **上一代**快照（双缓冲）。存在的理由：`InstrumentBrief::resolved_rules` 指向快照内部的
    /// arena，若替换时立即释放旧快照，任何在替换瞬间仍持有旧指针的读者都会读到已释放内存
    /// （ADR 0068 决策 6 要求「正在处理的那笔下单读到的是完整的一份旧规则或新规则」）。
    /// 保留一代即可覆盖「一个处理轮次内」的读者；**消费方不得把指针缓存超过一个处理轮次**
    /// （下一轮替换后本字段也会被换掉）。
    std::shared_ptr<const TradingRulesSnapshot> retired_rules_snapshot_;
    OrderRefMap order_ref_map_;
    int64_t order_ref_ = 0;
    int32_t request_id_ = 0;
    /// 改密在途表（#931）：key = CTP `nRequestID`。收到对应终态 OnRsp / OnRspError 后 erase；
    /// `disconnect()` 与 `on_front_disconnected()` 清空（断线后迟到的响应不回写会话/配置）。
    std::unordered_map<int, PendingPasswordUpdate> password_pending_;
    /// 出入金在途表（#932）：key = CTP `nRequestID`；断线/重连与改密同在途清理处清空。
    std::unordered_map<int, PendingTransfer> transfer_pending_;
    /// 出入金终态去重（#932）：保留最近 64 条已结算键及其 FIFO 顺序。
    BoundedKeySet transfer_settled_;
    /// 银行余额查询在途表（#934）：key = CTP `nRequestID`；每账户同时在途至多一笔。
    std::unordered_map<int, PendingBankBalance> bank_balance_pending_;
    /// 银行余额查询终态去重（#934）：保留最近 64 条已结算键及其 FIFO 顺序。
    BoundedKeySet bank_balance_settled_;
    /// 银行发起/冲正事件去重（#936）：保留最近 64 条业务键及其 FIFO 顺序。
    BoundedKeySet bank_event_settled_;
    /// 银行余额查询 10 秒超时定时器 id（0 = 无挂起）。
    dztrader::core::TimerQueue::TimerId bank_balance_timer_id_ = 0;
    /// 登录密码回写回调（#931；空 = 不回调）：
    /// `TdApi::connect_account_by_id` 注入 `sync_account_password(account_id, new_password)`。
    std::function<void(const std::string&)> login_password_sync_;
    /// 登录响应给出的本会话 FrontID / SessionID（撤单方式 B 兜底定位用）.
    /// 二者是**会话级**字段（重连 / 进程重启后重新分配）, 因此只用于「本会话刚提交、
    /// 柜台回报未到」的委托; 已回报的委托优先走方式 A（OrderSysID + ExchangeID）.
    int32_t session_front_id_ = 0;
    int32_t session_session_id_ = 0;
    /// 本会话坐标（#810）：`OrderRefMap` 的键必须带会话维度，否则跨会话同 `OrderRef`
    /// 互相覆盖。登录响应到达前两维为 0（= 会话未知档），登记与旧行为等价。
    /// 派生一次而不是每处各拼一遍，避免「发单登记用一套、回报查询用另一套」的漂移。
    [[nodiscard]] OrderRefMap::SessionKey session_key() const noexcept {
        return OrderRefMap::SessionKey{.front_id = session_front_id_,
                                       .session_id = session_session_id_};
    }
    /// 撤单请求的报单操作引用 (`OrderActionRef`): 会话内递增, 与 order_ref_ / request_id_ 同形态.
    /// CTP 必填且要求递增; 它标识「这一次撤单操作」, 与要撤的那笔委托的 OrderRef 无关.
    int32_t order_action_ref_ = 0;
    int32_t trading_day_ = 0;  ///< 当前交易日 (DzDate, 距纪元天数)
    /// 合规计数与阈值状态机（#585 / ADR 0070）：报撤单计数永远在跑、重复报单在开关后面、
    /// 阈值穿越产 `NOTIFY_UI` 预警。日切由 `set_trading_day` 清零（唯一重置点）。
    ComplianceStats compliance_;
    /// 暂停交易（#586 / 合规 5.5.1 / ADR 0070 决策 7）：true = 新报单本地被拒，撤单不受影响。
    /// 由 `TdApi` 在会话建立与配置保存成功后下发（`effective_trading_paused`）。
    ///
    /// 默认 `false`（与 `AccountConfig::trading_paused` 的默认一致）。**fail-closed 的保护
    /// 不在这里，而在 `effective_trading_paused`**：那里「配置里找不到该账户 → 暂停」。放在
    /// 配置层是因为配置是暂停开关的唯一真相源——会话成员只承载「已下发的有效值」，让它在
    /// 构造时为真会与配置默认值不一致，且每个测试夹具都得先显式清一次才能正常下单（那反而
    /// 让「这个用例是否关心暂停」变得不可读）。
    bool trading_paused_ = false;
    /// 合约字典持久化开关（#624 / ADR 0071 决策 5）：true = 本轮装载的合约写进
    /// `market.db` 的 `instruments` 表（#643 起行情库）；false = 只填内存合约表（下单要用）。
    /// 默认 false —— 与契约 td-config §2.2 的字段默认值一致（多账户时避免同一行被写 N 遍）。
    bool sync_instruments_ = false;
    /// **本轮合约装载的待写缓冲**（#624 / ADR 0071 决策 5）。
    ///
    /// 只有 `sync_instruments_ == true` 时才往里攒。数据行到达时只做内存 map 填充 + 攒这条
    /// 缓冲，`is_last` 时**一次性**入队整批（`Kind::InstrumentBatch`）——替代此前逐行
    /// `enqueue`。这是「107s → 0.4s」的全部来源：逐行入队时消费者比生产者快，批次永远只有
    /// 约 10 行，`synchronous=FULL` 下每批一次 fsync（29811 行 ≈ 2981 次 fsync ≈ 107s）；
    /// 攒成一批后同一份数据只提交一次事务、一次 fsync。
    ///
    /// **上限**见 {@link kInstrumentPersistBatchMax}：超限就分批 flush，正常路径（国内最多
    /// 3 万行）永不触发。
    std::vector<marketstore::InstrumentRecord> instrument_persist_buffer_;
    /// 待写缓冲上限（生产恒为 {@link kInstrumentPersistBatchMax}；测试夹具可缩小）。
    size_t instrument_persist_batch_max_ = kInstrumentPersistBatchMax;

    /// 跨交易日登出请求 (ADR 0049 决策 5): 回报判死后置位, 由 TdApi::dispatch 在本次事件
    /// 处理完后取走并主动登出; 单次语义 + 首次通知 (见 take_cross_day_logout_request).
    bool cross_day_logout_requested_ = false;

    /// 账户级状态变更 seq 计数器 (spec §2.2: 主线程分配, 无需原子).
    /// 跨日累积单调, 同一事件 shm 帧与 DB 行带同一 seq.
    uint64_t seq_counter_ = 0;
    /// 未知枚举累计计数 (按种类; 见 UnknownEnumCounts). 由 report_unknown_enums 递增.
    UnknownEnumCounts unknown_enum_counts_;
    /// 未知枚举「通知」的最小间隔 (5 分钟, 与 docs/components/dztd_ctp.md
    /// 通知分级的持续性异常限频同量级). 间隔内的未知枚举只计数与记日志.
    static constexpr int64_t kUnknownEnumReportIntervalS = 300;
    /// 上次通知的时刻 (steady_clock 秒; 0 = 尚未发生过).
    int64_t unknown_enum_last_report_s_ = 0;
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
    struct PositionQueryAgg {
        std::string exchange_id;  // 查询行自带 (holding 交易所回退来源)
        int64_t volume = 0;
        int64_t yd = 0;
        double cost = 0.0;
        double volume_multiple = 0.0;  // 合约乘数 (均价换算: cost / (volume * multiple))
        int64_t ctp_frozen = 0;        // LongFrozen+ShortFrozen, 仅冻结对账 WARN
    };
    std::unordered_map<PositionQueryKey, PositionQueryAgg, PositionQueryKeyHash>
        position_query_agg_;
    /// 基准就绪: 首个成功查询应用后置位; 断线清空. 无周期查询, 只在登录链重建.
    bool position_baseline_ready_ = false;
    /// 持仓查询在途 (同一时刻只允许一条查询链: CTP 在途查询流控只有 1 笔).
    bool position_query_in_flight_ = false;
    /// 每请求 token: 超时定时器只对其对应的查询生效 (防误清新查询的 in_flight).
    uint64_t position_query_token_ = 0;
    /// 当前持仓查询的 CTP request_id: 迟到响应 (超时后被下一轮取代) 据此丢弃.
    int position_query_request_id_ = 0;
    /// 本轮持仓查询明细组 (is_last 时由累加器物化, 供 PositionRebuild 重灌, spec §3.2).
    std::vector<DzPositionInfo> position_query_group_;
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
    /// 登录收尾状态机 (spec §4.2): 持仓查询成功 + 资金查询完结才可收尾;
    /// 持仓查询重试耗尽 → 失败终态, 不转 Ready (ADR 0049 决策 3).
    LoginFinalizer finalizer_;
    /// 最近一轮持仓查询是否成功 (未知方向使整轮快照不可信时置 false; 资金行守卫读它).
    bool position_query_ok_ = false;
    /// 基准查询已重试次数 (登录/重连链起点清零; 预算见 kPositionQueryMaxRetries).
    int position_query_retries_ = 0;
    /// 独立只读连接提供器 (TdApi 注入; 登录日装载用, 可空则装载失败).
    std::function<SQLite::Database*()> read_db_provider_;
    /// 无会话拒单 seq 分配器 (可空; 登录日装载据此抬高 seq 计数器).
    AccountSeqAllocator* seq_allocator_ = nullptr;

    /// 持仓 map: instrument_id -> PositionHolding (设计 §6)
    std::unordered_map<std::string, PositionHolding> holdings_;

    /// 合约表装载预留容量（#578）：实测生产库 17465 条（`.dztrader_dev/db/trade.db`，6 家
    /// 交易所），取整到 2 万 —— 同量级预留，一次性消除载入期反复 rehash。两条装载期 map
    /// （合约表 / 持仓表）同量级预留：`clear()` 不缩桶，重连后预留是 no-op。
    static constexpr size_t kInstrumentReserve = 20000;

    /// 合约 -> 静态交易规则视图（#578 / ADR 0068 决策 5）。由 `on_rsp_qry_instrument` 在
    /// 装载时填充，`place_order` 一次查表拿全（交易所 / 最小变动价位 / 品种 / 下单量 /
    /// `split_today_yd`），不再是只有交易所与 tick 的窄表。
    /// `on_front_disconnected` 清空（重连后重新查询）。
    std::unordered_map<std::string, InstrumentBrief> instrument_exchange_map_;

    /// 本轮合约装载命中的「未识别交易所」统计（#578）：CTP 新增交易所时整批合约都会命中，
    /// 逐行记 ERROR 会把一次登录刷成上万行日志 —— 只计数，`on_rsp_qry_instrument` 的 is_last
    /// 收口记一条。`unknown_exchange_first_` 留首个交易所代码作诊断线索。
    int32_t unknown_exchange_rows_ = 0;
    std::string unknown_exchange_first_;

    /// 缓冲回报 (LoadingInstruments 期间, 设计 §5.3)
    std::deque<OnRtnOrderField> buffered_orders_;
    std::deque<OnRtnTradeField> buffered_trades_;
    /// 重放进行中标志: 重放时状态仍是 LoadingInstruments, on_rtn_order/trade 的
    /// 缓冲分支须跳过, 否则重放会把这些回报重新入缓冲 (无限循环). Task 6.
    bool replaying_ = false;
    static constexpr size_t kMaxBuffered = 100000;

    /// 定时器 id (0 = 无挂起)
    dztrader::core::TimerQueue::TimerId connect_timer_id_ = 0;
    dztrader::core::TimerQueue::TimerId login_timer_id_ = 0;
    /// 结算单确认看门狗定时器 id (#488; kSettlementConfirmTimeout, 收到响应后取消)
    dztrader::core::TimerQueue::TimerId settlement_confirm_timer_id_ = 0;
    /// I2: 合约加载超时定时器 id (5 分钟, 设计 §2.4.1 流控持续 -3 超时)
    dztrader::core::TimerQueue::TimerId instruments_load_timer_id_ = 0;
    /// 资金查询超时定时器 id (5 分钟, 登录收尾链; 0 = 无挂起)。
    ///
    /// 必须是**本会话独占的 id**，不能用 `TimerQueue` 的 tag 去重：队列是进程级共享的
    /// （一进程多账户），tag 全局唯一会让第二个账户的武装被静默忽略（#508 审查发现）。
    dztrader::core::TimerQueue::TimerId account_query_timer_id_ = 0;
    /// 基准持仓查询重试定时器 id (失败后 3s 重试; 0 = 无挂起)
    dztrader::core::TimerQueue::TimerId position_query_retry_timer_id_ = 0;
    /// 基准持仓查询单次尝试的超时定时器 id (5 分钟; 响应/失败后取消)
    dztrader::core::TimerQueue::TimerId position_query_timeout_timer_id_ = 0;
    /// 会话存活令牌: 未跟踪的查询链定时器回调先检查它, 防 logout erase 后 UAF.
    std::shared_ptr<void> alive_token_ = std::make_shared<int>(0);
    /// 代际失效: 断线时自增, 使已挂起定时器回调失效 (避免陈旧回调误触发)
    uint64_t generation_ = 0;
    /// 查询链代际 (终检发现 1): 每次查询发起时快照 generation_, 响应处理校验
    /// query_gen_ == generation_ 才继续 — 断连重连后旧会话迟到的查询响应 (含
    /// 数据行与 is_last) 一律丢弃, 防旧响应污染新链 (重灌错行/重复收尾/seq 污染),
    /// 彻底覆盖 "查询在途断连重连" 交错。
    uint64_t query_gen_ = 0;

    /// CTP 查询闸门（ADR 0055 决策 1）：登录链查询与运行期资金刷新共用
    /// 「同一时刻至多 1 笔在途 + 任意两笔发送间隔 >= 最小间隔」。
    QueryPacer query_pacer_;
    /// 运行期按需查询调度（ADR 0055 决策 2；#458 已接入运行期资金刷新触发源）。
    QueryLane query_lane_;
    /// 各查询链在途请求 id（OnRspError 路由 + 响应关联；0 = 未在途）。
    int instrument_query_request_id_ = 0;
    int account_query_request_id_ = 0;
    /// 运行期资金查询在途 request id（0 = 未在途；与登录链共用请求计数器）。
    int runtime_account_request_id_ = 0;
    /// 运行期资金查询 10s 超时定时器 id。
    dztrader::core::TimerQueue::TimerId runtime_account_timeout_timer_id_ = 0;
    /// 运行期转账流水查询在途 request id（0 = 未在途；与资金刷新共享 pacer/lane）。
    int runtime_transfer_serial_request_id_ = 0;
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
    /// 认证超时时长（生产 = 10s；测试可缩短）。
    std::chrono::seconds auth_timeout_ = std::chrono::seconds(10);
    /// 登录超时时长（生产 = 10s；测试可缩短）。
    std::chrono::seconds login_timeout_ = std::chrono::seconds(10);
    /// 结算单确认看门狗时长（生产 = kSettlementConfirmTimeout；测试可缩短）。
    std::chrono::seconds settlement_confirm_timeout_ = kSettlementConfirmTimeout;
    /// 合约加载超时时长（生产 = 5 分钟；测试可缩短）。
    std::chrono::seconds instruments_load_timeout_ = std::chrono::minutes(5);
    /// 资金查询看门狗时长（生产 = 5 分钟；测试可缩短）。
    std::chrono::seconds trading_account_query_timeout_ = std::chrono::minutes(5);
    /// 结算单确认在途 request id（0 = 未在途）。用途: OnRspError 归位 (#790) 与在途判定。
    ///
    /// **不再**用作响应接受判据 (#790): 超时重发会换号、失败出口会清零, 迟到成功响应
    /// 必然对不上 —— 接受判据改为「会话代际 + 同一会话交易日」, 见
    /// `judge_settlement_confirm_response`。
    int settlement_confirm_request_id_ = 0;
    /// 本次登录已发出的结算确认尝试次数 (#790; 0 = 尚未发送; 上限 kSettlementConfirmMaxAttempts)。
    int settlement_confirm_attempts_ = 0;
    /// 结算确认发送时的会话代际快照 (#790): 响应接受判据「同一会话」的一半 (纵深防御)。
    ///
    /// 生产上进入 `Confirming` 必经 `req_settlement_confirm()`, 它每次都刷新本快照 —— 因此在
    /// 等待窗口内本判据恒成立; 响应接受判据是「会话代际 + 状态仍是 Confirming」，**不含
    /// request_id / 在途号**（`ConfirmDate` 交易日不符只 WARN 并照常接受，#790 临时口径；
    /// 见 `on_rsp_settlement_confirm` / `judge_settlement_confirm_response`）。
    /// `settlement_confirm_request_id_` 仅用于 OnRspError 路由与在途判定。保留本字段让
    /// 「同一会话代际」这一条件显式可断言, 并防止将来把快照刷新点挪走。
    uint64_t settlement_confirm_generation_ = 0;

    // === 登录收尾：结算单查询 (#739) ===
    /// 结算单查询看门狗时长（生产 = kSettlementQueryTimeout；测试可缩短）。
    std::chrono::seconds settlement_query_timeout_ = kSettlementQueryTimeout;
    /// 结算单查询在途 request id（0 = 未在途）。响应/OnRspError 侧校验它。
    int settlement_query_request_id_ = 0;
    /// 结算单查询 `-3` 流控重试计数（本段最多 kSettlementQueryMaxFlowControlRetries 次）。
    int settlement_query_retries_ = 0;
    /// 结算单查询看门狗定时器 id（0 = 无挂起；本会话独占，理由同 account_query_timer_id_）。
    dztrader::core::TimerQueue::TimerId settlement_query_timer_id_ = 0;
    /// 结算单正文分片累积器：按**原始字节**累积（GBK 分片可能切在多字节字符中间，
    /// 逐片转码会在边界产生替换符），`is_last` 时一次拼接再统一转 UTF-8（#739）。
    SettlementStatementAccumulator settlement_content_;
    /// 结算单查询响应携带的柜台元数据（最后一片为准；落 `settlement_statements.ext`）。
    std::string settlement_trading_day_;  ///< 柜台返回的结算单交易日 "YYYYMMDD"（落库 date）
    std::string settlement_broker_id_;    ///< 柜台 BrokerID（诊断）
    std::string settlement_currency_id_;  ///< 柜台币种（诊断）
    int64_t settlement_id_ = 0;           ///< 柜台 SettlementID（结算编号，诊断）
    int64_t settlement_sequence_no_ = 0;  ///< 最后一片的柜台 SequenceNo（落库 seq）

    /// CTP 登录诊断字段 (open 时保存, 用于 ReqAuthenticate/ReqUserLogin)
    std::string broker_id_;
    std::string password_;
    std::string auth_code_;
    std::string app_id_;
    std::vector<std::string> front_addrs_;
    std::string flow_dir_;
    /// CTP API 版本 (open 时保存, 用于 on_rsp_user_login 填充 sys_version)
    std::string api_version_;
};

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_ACCOUNT_SESSION_H_
