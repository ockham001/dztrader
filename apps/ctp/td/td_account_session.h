#ifndef DZTRADER_CTP_TD_ACCOUNT_SESSION_H_
#define DZTRADER_CTP_TD_ACCOUNT_SESSION_H_

// AccountSession: 单账户会话管理 (设计 §1.1 多账户路由)
//
// 职责:
// - 组合根与共享会话事实（TdStateMachine、交易日、seq/request 计数器、合约表与规则快照、
//   代际与存活令牌、持久化/查询通道依赖）的持有者
// - 处理 SPI 事件 (由 TdApi 主循环 pop 队列后调用 on_* 方法)，作为 CTP 回调适配器
// - 公开入口薄转发到六个职责组件；跨域流程按既有顺序显式编排（ADR 0089 决策 3）
// - 组合根保留资金行帧（DZ_FRAME_TRADING_ACCOUNT）写出；订单回报帧与订单/成交落库已归 OrderManager
// - 资金操作（改密 / 出入金 / 银行余额 / 银行发起与冲正回调）已拆入 FundOperations
//   （#974 / ADR 0089 决策 1/2/3）；本类保留公开入口与 CTP 回调适配器作组合根转发。
// - 持久化编排（双写入者路由 / 登录 flush 屏障 / 合约装载批量缓冲 / 登录日装载读取）已拆入
//   PersistCoordinator（#975 / ADR 0089 决策 1/2/3）；本类保留公开入口与组合根转发，
//   登录日装载的业务基准（重放过滤 / 订单映射 / 成交均价 / seq）由 OrderManager 应用。
// - 持仓与基准（持仓集合 / 预冻结与释放 / 冻结对账 / 持仓查询累加器 / 基准就绪与重建 /
//   跨日迁移 / 查询重试与超时）已拆入 PositionBook（#976 / ADR 0089 决策 1/2/3）；本类保留
//   公开入口、组合根转发与 CTP 回调适配器。
// - 查询通道与运行期刷新（QueryPacer / QueryLane / 全部 ReqQry* 的发送与在途号 / 查询代际 /
//   运行期资金刷新与转账流水查询调度）已拆入 QueryChannel（#977 / ADR 0089 决策 1/2/3）；
//   本类保留公开入口、组合根转发与运行期资金刷新入口。
// - 登录链（CTP API/SPI 生命周期与 open()/disconnect() 编排 / 认证 / 登录 / 结算确认 /
//   合约加载 / 结算单查询 / 登录收尾 / 相关看门狗 / 失败出口 / 代际管理）已拆入 LoginFlow
//   （#978 / ADR 0089 决策 1/2/3）；本类保留公开入口、CTP 回调适配器与组合根编排
//   （登录日切换与基准装载、OnRspError 路由）。
// - 订单（下单校验 / 风控 / 拆单 / 撤单 / 委托与成交回报 / 重放过滤 / 父单聚合 / 成交均价 /
//   待推回报队列 / 回放缓冲 / 合规计数与暂停 / 跨日登出请求）已拆入 OrderManager
//   （#979 / ADR 0089 决策 1/2/3）；本类只保留公开入口转发、CTP 回调适配器与组合根编排。
//
// 线程模型 (设计 §1.2):
// - 主线程: 处理 SPI 事件, 调用 on_* 方法, 推 SHM, 持久化
// - SPI 线程 (CTP 工作线程): 仅 push 事件到事件队列（LoginFlow 持有的 event_queue_）,
//   不接触 AccountSession 状态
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
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <ThostFtdcTraderApi.h>

#include <SQLiteCpp/Database.h>

#include <dztrader/core/timer_queue.h>
#include <dztrader/platform/td_account_ops.h>  // DzTransferReq (#932)
#include <dztrader/shm/order_id_meta.h>
#include <dztrader/shm/writer.h>

#include "common/ctp_events.h"
#include "td/td_account_session_pure.h"
#include "td/td_compliance_stats.h"
#include "td/td_ctp_mapping.h"
#include "td/td_day_load.h"
#include "td/td_events.h"
#include "td/td_fund_operations.h"
#include "td/td_login_finalize.h"
#include "td/td_login_flow.h"
#include "td/td_notify_types.h"
#include "td/td_order_manager.h"
#include "td/td_persist_coordinator.h"
#include "td/td_persist_records.h"
#include "td/td_persist_writer.h"
#include "td/td_position_book.h"
#include "td/td_query_channel.h"
#include "td/td_query_pacer.h"
#include "td/td_state.h"
#include "td/td_trading_rules.h"

namespace dztrader::platform {
struct DzPasswordUpdateReq;
}  // namespace dztrader::platform

namespace dztrader::ctp {

/// 账户会话 UI 通知回调 (登录 flush 屏障超时等; 在 TdApi 主循环线程同步调用).
/// 别名到进程内唯一类型 TdNotifyFn (td_notify_types.h); 空 = 仅日志 (不通知 UI).
using AccountNotifyFn = TdNotifyFn;

class AccountSession {
public:
    /// 登录收尾 flush 屏障的**总**超时（#643 / ADR 0073 决策 6：两个写入者并行等待，
    /// 总超时 5 s 量级，不因拆库翻倍到 10 s）。超时只发 ERROR 通知并照常推进 Ready
    /// (ADR 0042 §5：持久化降级不得阻塞交易)。
    /// 单一来源为 {@link LoginFlow::kLoginFlushTotalTimeout}；本常量保留为公开契约别名。
    static constexpr std::chrono::milliseconds kLoginFlushTotalTimeout =
        LoginFlow::kLoginFlushTotalTimeout;

    /// CTP API 创建工厂（ADR 0085 决策 2）。
    ///
    /// 空 = 生产路径：构造期不创建 `api_`，由 `open()` 调
    /// `CThostFtdcTraderApi::CreateFtdcTraderApi(flow_dir)` 创建。
    /// 非空 = 测试装配缝：构造期与 `open()` 创建 API 时都调用本工厂；返回的裸指针归会话
    /// 所有（`disconnect()` / 析构调 `api_->Release()`）；返回空指针按创建失败抛
    /// `std::runtime_error`，**不回退**真实库。
    using TraderApiFactory = LoginFlow::TraderApiFactory;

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
    /// 持仓明细查询响应（ADR 0092 Amend）：登录基准逐笔批次查询，best-effort 补齐开仓均价。
    void on_rsp_qry_investor_position_detail(const OnRspQryInvestorPositionDetailField& f);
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
    /// 实现位于 `OrderManager`（#979）；本入口薄转发并传入组合根的 `position_book_`。
    void place_order(const DzOrderReq& req);

    /// 撤单目标的内部统计（定义位于 `OrderManager`；保留本别名保持源码兼容）。
    using CancelSendResult = OrderManager::CancelSendResult;

    /// **批量撤单**的父单粒度计数（定义位于 `OrderManager`；保留本别名保持源码兼容）。
    using BatchCancelCounts = OrderManager::BatchCancelCounts;

    /// **撤单发送的唯一实现**（`cancel_order` 与 `cancel_orders_batch` 共用）。
    /// 实现位于 `OrderManager`（#979）；本入口薄转发。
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
    /// 实现位于 `OrderManager`（#979）；本入口薄转发。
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
    /// 实现位于 `OrderManager`（#979）；本入口薄转发。
    CancelOutcome cancel_order(DzOrderId order_id);

    /// **批量撤单**（#586 / 合规文档 5.5.2 条 / 契约 td-order「批量撤单」；UI 留证入口见
    /// ADR 0070 决策 4）：按条件（账户 + 可选合约）撤掉一批父单，并回报父单粒度的计数。
    ///
    /// 范围**按条件而非勾选**：`instrument_id` 空串 = 该账户全部可撤委托。范围按
    /// `OrderManager` 重放过滤器的委托表取（leg 终态的唯一真相源），**不查库**——查库会把
    /// 只读路径引入写端点，且库里只有父单聚合行、看不到「父单未终态但个别 leg 已终态」这个形态。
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
    /// 实现位于 `OrderManager`（#979）；本入口薄转发。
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
        fund_ops_.set_login_password_sync(std::move(cb));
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
    /// 测试夹具专用：驱动生产 `req_settlement_confirm()`（LoginFlow 实现；会话须先在
    /// `LoggedIn`）。
    /// 用它才能在真会话上验「看门狗被排定」与「发送被拒时停在失败态 + 弹窗」；
    /// 发送请求由假 CTP 库记录在 `FakeCtpBackend::settlement_confirm_requests`。
    void request_settlement_confirm_for_test();
    /// 测试夹具专用：从 Idle 重放生产登录链的状态迁移，停在 target（生产由 CTP 回调驱动）。
    /// 覆盖登录链各段（`Connected` / `Authenticating` / `Authenticated` / 认证后各段直到
    /// `Ready`）的用例用它把会话摆到失败发生前一步；迁移失败当场抛，防止夹具与生产链漂移。
    /// @note 停在 `Authenticating` 时 10 秒超时定时器**未**武装（武装在
    ///   `LoginFlow::req_authenticate()` 里）；需要验证超时收口的用例应从 `Connected` 走
    ///   `request_authenticate_for_test()`。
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
    /// 测试夹具专用：驱动生产 `req_authenticate()`（LoginFlow 实现；会话须已在 `Connected`）。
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
    /// 测试夹具专用：驱动生产 `req_login()`（LoginFlow 实现；会话须已在 `Connected` /
    /// `Authenticated`）。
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
    /// 测试夹具专用：把一条 `order_ref → order_id` 登记进订单映射（`OrderManager` 持有）。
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
        order_manager_.seed_order_ref(order_ref, order_id);
    }
    /// 测试夹具专用：驱动生产 `flush_pending_order_reports()`（生产由 `TdApi::run` 每批
    /// 事件之后调用）。本夹具不跑 `TdApi::run`，因此「同一父单多 leg 变化只推一帧」必须显式
    /// 走到这个轮末收口点——否则读到的是「一帧都没有」，断言退化成空转。
    void flush_pending_order_reports_for_test() { order_manager_.flush_pending_order_reports(); }
    /// 测试夹具专用：驱动生产 `req_qry_instrument()`（LoginFlow 实现；会话须在
    /// `LoadingInstruments`）。
    void request_instrument_query_for_test();

    /// 测试夹具专用：驱动生产结算单查询（会话须在 `QueryingSettlement`）。
    void request_settlement_query_for_test();
    /// 测试夹具专用：缩短结算单查询看门狗（生产 = kSettlementQueryTimeout）。
    /// 与 `set_settlement_confirm_timeout_for_test` 同一手法：用 0 时长让真 TimerQueue
    /// `tick()` 立即触发，验证的是真回调而不是「定时器排上了」。
    void set_settlement_query_timeout_for_test(std::chrono::seconds timeout);

    /// 测试夹具专用：把待写缓冲上限缩到指定行数（#624）。
    ///
    /// 存在的唯一理由：默认上限是 10 万行，喂满一轮要走 10 万次完整的回调（`std::format`
    /// + 规则解析 + map 插入），单个用例数秒——而它要证明的只是「到上限就 flush」这个
    /// 分支判据。缩小上限让多轮 flush 也能廉价覆盖（`docs/unit-test-standard.md` §4.1：
    /// 用例耗时须与价值匹配；与 `set_instruments_load_timeout_for_test` 同一手法）。
    /// 上限的状态与生产默认值归 `PersistCoordinator`（单一来源
    /// `PersistCoordinator::kInstrumentPersistBatchMax`），本入口只做组合根转发。
    void set_instrument_persist_batch_max_for_test(size_t max) noexcept {
        persist_.set_instrument_persist_batch_max(max);
    }

    /// 测试夹具专用：当前待写合约缓冲的行数（#624）。
    ///
    /// 存在的唯一理由：攒批的**入队时机**本身没有业务可观察出口（数据最终都会落库，区别
    /// 只在「一次事务还是 N 次」）。本出口让用例能断言「数据行到达后缓冲在长、is_last 时
    /// 被一次性清空」，从而在不依赖墙钟时间的前提下钉住攒批行为。消费方接入后可回收。
    size_t instrument_persist_buffer_size_for_test() const noexcept {
        return persist_.instrument_persist_buffer_size();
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
    /// 唯一可断言的出口。装载开始 / 断连时清零。状态归 LoginFlow，本入口为组合根转发。
    int32_t unknown_exchange_rows_for_test() const noexcept {
        return login_flow_.unknown_exchange_rows();
    }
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
    void set_trading_paused(bool paused) noexcept { order_manager_.set_trading_paused(paused); }

    /// 当前暂停状态（`TdApi` 推状态帧时取；测试夹具直接断言）。
    [[nodiscard]] bool trading_paused() const noexcept { return order_manager_.trading_paused(); }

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
    /// @param sync true = 落库；false = 只填内存（状态归 LoginFlow，本入口为组合根转发）
    void set_sync_instruments(bool sync) noexcept { login_flow_.set_sync_instruments(sync); }

    /// 当前合约持久化开关（测试夹具直接断言；组合根转发）。
    [[nodiscard]] bool sync_instruments() const noexcept { return login_flow_.sync_instruments(); }

    /// 当前合规计数器（契约 td-status §2.3 的 `ext.compliance`；`TdApi` 推送状态帧时取）。
    [[nodiscard]] const ComplianceCounters& compliance_counters() const noexcept {
        return order_manager_.compliance_counters();
    }

    /// 测试夹具专用：缩短合约加载超时时长（默认 5 分钟）。
    /// 与 `set_settlement_confirm_timeout_for_test` 同用途：让「真 TimerQueue 回调」可测，
    /// 而不是只验「定时器排上了」（排上的 lambda 是空壳也会绿）。
    void set_instruments_load_timeout_for_test(std::chrono::seconds timeout);
    /// 测试夹具专用：缩短资金查询看门狗时长（默认 5 分钟）。
    /// 与 `set_instruments_load_timeout_for_test` 同用途：让「真 TimerQueue 回调」可测。
    void set_trading_account_query_timeout_for_test(std::chrono::seconds timeout);
    /// 测试夹具专用：把一条 leg 的撤单定位上下文登记进订单映射（可多次调用以模拟
    /// 多 leg 父单 —— 每次登记一条 leg，互不覆盖）。
    ///
    /// 存在的唯一理由：生产里这条上下文由 `place_order()` 在每条 leg 发单成功后登记；撤单夹具
    /// 不需要先发一笔真委托，直接用本入口注入同一结构。没有它，`cancel_order()` 在真会话上只能
    /// 测到「未就绪 / 订单未登记」两条早退路径，正好漏掉本票要钉的字段构造、定位方式选择与
    /// 「N 个 leg 各发一次」。
    /// 注入的结构与 `place_order()` 写入的完全一致（见 td_account_session_pure.h）。
    void seed_cancel_context_for_test(DzOrderId order_id, const CancelContext& ctx) {
        order_manager_.seed_cancel_context(order_id, ctx);
    }
    /// 测试夹具专用：该父单已登记的 leg 撤单上下文 `OrderRef` 列表（登记顺序）。
    ///
    /// 为什么需要（#583 AC）：重启后 3 leg 的撤单请求走**方式 A**，而方式 A 的请求按契约
    /// 不带 `OrderRef`（会话级字段不得混进方式 A）——「三条请求的 `OrderRef` 各不相同」这条
    /// AC 在线上报文层只能表现为「三条 `OrderSysID` 各不相同」。leg 身份的另一半（每条 leg
    /// 自己的 `OrderRef` 各占一条、互不覆盖）在这一层断言，两层合起来才等于 AC 的本意。
    std::vector<std::string> cancel_leg_refs_for_test(DzOrderId order_id) const {
        return order_manager_.cancel_leg_refs(order_id);
    }
    /// 测试夹具专用：注入会话级 `FrontID` / `SessionID`（方式 B 撤单定位）。
    ///
    /// 生产由登录响应写入；无柜台环境的用例要覆盖「刚提交、回报未到 → 方式 B 撤单」只能
    /// 显式注入——否则 front/session 恒 0，方式 B 永远不可用，多 leg 撤单在**会话内**的
    /// 「逐 leg 各发一次」就没有可证伪的观察面（只能靠 seed 上下文的旁路）。
    void set_session_ids_for_test(int32_t front_id, int32_t session_id) {
        order_manager_.set_session_ids(front_id, session_id);
    }
    /// 测试夹具专用：驱动生产 `load_trading_day_baseline()`（会话须先 `set_trading_day`）。
    ///
    /// 存在的唯一理由（#553）：重启后重建撤单定位信息的逻辑只在登录链里执行；撤单测试
    /// 只验「进程重启 → 登录日装载重建 → 重启前的挂单仍可撤」，不必驱动完整登录链
    /// （假 CTP 库 / TestHarness 已可在无柜台环境驱动登录链，见 #906/#908）。本函数直接走
    /// 装载入口且不碰 `api_`；装载失败返回 false（生产由 `on_rsp_user_login` 按登录失败处理）。
    bool load_trading_day_baseline_for_test() { return order_manager_.load_trading_day_baseline(); }

    /// 手动刷新请求（契约 td-refresh）：Ready 时置脏一次并返回 true；
    /// 非 Ready / 已离开会话返回 false（调用方记 WARN，不改变账户状态）。
    /// 实际发送仍受账户查询通道的在途 / 最小间隔约束。
    bool request_fund_refresh();

    /// 最近一轮持仓查询是否成功 (未知方向使整轮快照不可信时置 false).
    /// 与「登录收尾是否完成」分开暴露: 会话未登录 / 收尾未完成时本标志可能恒为 false,
    /// 拿它断言「未知方向按查询失败处置」会恒真 (issue #367 审查 F9).
    bool position_query_ok() const noexcept { return position_book_.query_ok(); }
    /// 测试夹具：缩短持仓明细查询看门狗时长（生产由 TimerQueue 按 10s 触发）。
    void set_position_detail_query_timeout_for_test(std::chrono::seconds timeout) {
        position_book_.set_position_detail_query_timeout_for_test(timeout);
    }

    /// 取走「跨交易日 → 主动登出」请求 (ADR 0049 决策 5 / 契约 td-data-sync §3 §7).
    /// 回报处理路径判定回报不能自证属于当前会话交易日时置位; TdApi::dispatch 在本事件处理完、
    /// 用完本会话之后取走并走既有 disconnect 路径登出 —— 登出会 erase 会话, handler 不能自毁.
    /// 取走即清零 (单次语义: 同一会话只请求一次登出).
    bool take_cross_day_logout_request() noexcept {
        return order_manager_.take_cross_day_logout_request();
    }

    /// 未知枚举累计计数 (按种类). TdApi 在拼状态帧 ext 时读取.
    const UnknownEnumCounts& unknown_enum_counts() const noexcept { return unknown_enum_counts_; }

    /// 重推各追加流最后一条 (委托/成交, 原 seq 直接写帧, 不落库不过滤器,
    /// spec §4.2 "最后一条重推"). 由 TdApi 在 Ready 广播之后调用.
    /// 实现位于 `OrderManager`（#979）；本入口薄转发。
    void repush_last_records();

    /// 注入独立只读连接提供器 (TdApi 注入, 供登录日装载用; 可空).
    /// 返回 nullptr 表示库不可用, 登录日装载失败按登录失败路径处理 (ADR 0045).
    void set_read_db_provider(std::function<SQLite::Database*()> provider) {
        persist_.set_read_db_provider(std::move(provider));
    }

    /// 释放 td 事件 (主线程 drain 队列时调用, type >= 100 走 td_delete_event_data).
    /// 非 td 事件调 event.delete_data(). data 为 nullptr 时 no-op.
    static void delete_event(Event& event) noexcept;

private:
    // === 内部辅助 ===
    // === OnRspError 收口（#968：从 on_rsp_error 拆出的命名辅助） ===
    /// OnRspError 查询类错误统一入口：代际守卫 → error_id/error_msg 计算 → route_query_error。
    void handle_query_rsp_error(int ctp_request_id,
                                const std::optional<CThostFtdcRspInfoField>& rsp_info);
    /// 资金查询错误响应：先判运行期在途，未命中时转发 LoginFlow 的登录收尾分支。
    void handle_query_error_trading_account(int ctp_request_id,
                                            int error_id,
                                            const std::string& error_msg);
    void handle_query_error_transfer_serial(int ctp_request_id,
                                            int error_id,
                                            const std::string& error_msg);
    void handle_query_error_unmatched(int ctp_request_id,
                                      int error_id,
                                      const std::string& error_msg);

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
    ///   紧跟着写的 `POSITION_INFO`（`PositionBook::push_position` 现场取号）或成交帧会拿到
    ///   更大的 seq 抢先写出，随后 flush 出的这条父单帧 seq 更小 → 消费端 `admit` 按
    ///   `seq <= last_applied` 直接吞掉（`libs/trading/src/td_ingest.cpp`），**这条带最新
    ///   状态的帧静默丢失**。
    /// - 落库也必须在 flush 时做同一件事，否则 DB 行的 seq 与帧 seq 分叉，回补覆盖区间算错。
    ///
    /// 由 `TdApi::run` 在每一批事件处理完之后调用 {@link flush_pending_order_reports}。
    /// 测试夹具必须显式调用它（见 `flush_pending_order_reports_for_test`）。
    /// 实现位于 `OrderManager`（#979）；本入口薄转发。
    void queue_order_report(const OrderRecord& record);

    /// 推空全部待推的父单聚合行（一轮处理结束）：逐条**分配 seq** → 写 SHM 帧 → 落库。
    /// 分配 seq 后同步回写 `ReportFilter` 父单行与最新帧（`writeback_parent_seq`），
    /// 保证 `find_order()` / `find_latest_order()` 拿到真实 seq。
    /// 生产由 `TdApi::run` 在每个事件批次之后调用；顺序 = 入队顺序（同键已折叠）。
    /// 实现位于 `OrderManager`（#979）；本入口薄转发。
    void flush_pending_order_reports();

private:
    /// 资金行写入来源（只影响日志，不影响写入语义）。
    enum class TradingAccountWriteSource { kLogin, kRuntime };
    /// 资金行唯一写入点（ADR 0045 决策 4）：持仓基准守卫 + 当日行 upsert + 新 seq +
    /// 推帧 + persist；登录收尾与运行期刷新共用。
    void apply_trading_account_row(const CThostFtdcTradingAccountField& row,
                                   TradingAccountWriteSource source);
    /// 消费 FundOperations 记下的查询置脏意图并按既有顺序置脏查询通道
    /// （先资金刷新后转账流水，与拆分前调用顺序一致）。
    void apply_fund_dirty();
    /// 把当前规则快照重新解析到合约表的每个条目上（#579）。
    ///
    /// 只在 `set_trading_rules` 内调用：配置变更后整表重挂。指针来自快照内部的
    /// 按内容去重 arena，因此同一份规则在表中是**同一个指针**（换规则 = 换指针，不是改块）。
    void rebuild_instrument_rules();

    // === 成员 ===
    std::string account_id_;
    /// 配置里的 `account_name` 原值（未 trim；空串 = 未设置）。供 LoginFlow 的展示名计算读取
    /// （ADR 0056 决策 3/4 的展示回落口径）。
    std::string account_display_name_;
    shm::MultiWriter& event_writer_;
    dztrader::core::TimerQueue& timer_queue_;
    /// 账户级 UI 通知回调 (可空; 登录失败原因 / 登录 flush 屏障超时 ERROR 经它转 UI,
    /// 空则仅日志)
    AccountNotifyFn notify_;

    /// 会话当前 CTP API（生命周期由 LoginFlow 拥有：open/disconnect 创建与释放）。
    CThostFtdcTraderApi* api_ = nullptr;

    /// 共享状态机（组合根持有；按引用注入 LoginFlow / FundOperations / QueryChannel /
    /// PositionBook / OrderManager）。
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
    int32_t request_id_ = 0;
    int32_t trading_day_ = 0;  ///< 当前交易日 (DzDate, 距纪元天数)

    /// 账户级状态变更 seq 计数器 (spec §2.2: 主线程分配, 无需原子).
    /// 跨日累积单调, 同一事件 shm 帧与 DB 行带同一 seq.
    uint64_t seq_counter_ = 0;
    /// 未知枚举累计计数 (按种类; 见 UnknownEnumCounts). 由共享 `report_unknown_enum_sink`
    /// 递增（OrderManager 回报路径与 PositionBook 持仓查询路径共用同一实现）.
    UnknownEnumCounts unknown_enum_counts_;
    /// 未知枚举「通知」的最小间隔 (5 分钟, 与 docs/components/dztd_ctp.md
    /// 通知分级的持续性异常限频同量级). 间隔内的未知枚举只计数与记日志.
    static constexpr int64_t kUnknownEnumReportIntervalS = 300;
    /// 上次通知的时刻 (steady_clock 秒; 0 = 尚未发生过).
    int64_t unknown_enum_last_report_s_ = 0;
    /// 登录收尾状态机 (spec §4.2): 持仓查询成功 + 资金查询完结才可收尾;
    /// 持仓查询重试耗尽 → 失败终态, 不转 Ready (ADR 0049 决策 3).
    /// 与 PositionBook 共享（持仓查询阶段直接推进它）；由组合根持有并按引用注入 LoginFlow。
    LoginFinalizer finalizer_;
    /// 合约 -> 静态交易规则视图（#578 / ADR 0068 决策 5）。由 `on_rsp_qry_instrument` 在
    /// 装载时填充，`OrderManager::place_order` 一次查表拿全（交易所 / 最小变动价位 / 品种 /
    /// 下单量 / `split_today_yd`），不再是只有交易所与 tick 的窄表。
    /// `on_front_disconnected` 清空（重连后重新查询）。
    std::unordered_map<std::string, InstrumentBrief> instrument_exchange_map_;

    /// 会话存活令牌: 未跟踪的查询链定时器回调先检查它, 防 logout erase 后 UAF.
    std::shared_ptr<void> alive_token_ = std::make_shared<int>(0);
    /// 代际失效: 断线时自增, 使已挂起定时器回调失效 (避免陈旧回调误触发)
    uint64_t generation_ = 0;

    /// CTP 登录诊断字段 (open 时保存, 用于 ReqAuthenticate/ReqUserLogin)
    std::string broker_id_;
    std::string password_;
    /// 持久化编排组件（#975 / ADR 0089 决策 1/2/3）：构造期注入本会话依赖引用与两个外部
    /// 写入者引用（所有权不变）；声明在全部被注入成员之后，保证初始化/析构顺序。
    PersistCoordinator persist_;
    /// 查询通道与运行期刷新组件（#977 / ADR 0089 决策 1/2/3）：构造期注入本会话依赖引用；
    /// 声明在全部被注入成员之后、OrderManager / FundOperations 之前（二者依赖它）。
    QueryChannel query_channel_;
    /// 订单组件（#979 / ADR 0089 决策 1/2/3）：构造期注入本会话依赖引用、合约表与持久化/
    /// 查询通道；声明在持久化/查询通道之后、FundOperations 之前（FundOperations 绑定
    /// `order_manager_.session_session_id()` 引用，保证初始化顺序满足依赖）。
    OrderManager order_manager_;
    /// 资金操作组件（#974 / ADR 0089 决策 1/2/3）：构造期注入本会话依赖引用/指针；
    /// 声明在全部被注入成员与 persist_ / query_channel_ / order_manager_ 之后，保证初始化
    /// 顺序满足依赖。
    FundOperations fund_ops_;
    /// 持仓与基准组件（#976 / ADR 0089 决策 1/2/3）：构造期注入本会话依赖引用；声明在
    /// 全部被注入成员与 persist_ / query_channel_ / order_manager_ 之后，保证初始化/析构
    /// 顺序满足依赖。
    PositionBook position_book_;
    /// 登录链组件（#978 / ADR 0089 决策 1/2/3）：构造期注入本会话依赖引用与兄弟组件
    /// （FundOperations / PersistCoordinator / QueryChannel / OrderManager / PositionBook）；
    /// 声明在全部被注入成员与兄弟组件之后，保证初始化/析构顺序满足依赖。
    LoginFlow login_flow_;
};

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_ACCOUNT_SESSION_H_
