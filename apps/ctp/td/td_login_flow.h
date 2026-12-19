#ifndef DZTRADER_CTP_TD_LOGIN_FLOW_H_
#define DZTRADER_CTP_TD_LOGIN_FLOW_H_

// LoginFlow: 账户会话的登录链职责（#978 / ADR 0089 决策 1/2/3）。
//
// 职责:
// - CTP API/SPI 生命周期与 `open()` / `disconnect()` 编排（TdSpi 创建/注册/释放、前置注册、
//   `Init` 与 API `Release`）
// - 认证 / 登录 / 结算确认（含 60 秒看门狗与重发）/ 合约加载 / 结算单查询 / 登录收尾
//   （replay → flush → Ready）
// - 登录链全部定时器（连接 / 认证 / 登录 / 结算确认 / 合约加载 / 资金查询 / 结算单查询看门狗、
//   `-3` 流控重试 1.5s 定时器与 pacer 延后重发回调）
// - 五段失败出口（认证 / 登录 / 结算确认 / 合约加载 / 持仓基准查询的重发与通知）与
//   `last_error` / `settlement_unconfirmed` 写入时机
// - 代际管理（断线 / 登出时的 `generation_` 自增与存活令牌失效）
// - 合约加载期间的回放缓冲（LoadingInstruments 缓冲；#979 OrderManager 将按 ADR 0089 决策 2
//   接管回放缓冲，本批先随「登录收尾」迁入本组件）
//
// 边界（ADR 0089 决策 3 / spec #972）:
// - 状态机、交易日、`generation_`、`request_id_` 计数器、订单映射/规则快照、与 PositionBook
//   共享的收尾状态机（`LoginFinalizer`）等跨域共享会话事实由组合根 `AccountSession` 持有，
//   按引用注入本组件（本组件不拥有所有权）。
// - 查询发送/流控/收口经 `QueryChannel`；持久化经 `PersistCoordinator`；持仓查询与复位经
//   `PositionBook`；断线/登出清理按既有顺序调用 `FundOperations` / `QueryChannel` /
//   `PositionBook` / `PersistCoordinator` 的公开复位入口。
// - 登录收尾 kReplay 阶段的重放与待推委托 flush 属订单域（#979 前仍在组合根）：本组件持有
//   构造期注入的一次性收尾步骤 `replay_reports`（非每事件路径、非每事件 `std::function`），
//   不持有 `AccountSession*` 回指、不访问其它组件私有成员。
// - 无虚接口、无事件总线、无循环依赖。

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <ThostFtdcTraderApi.h>

#include <dztrader/core/timer_queue.h>
#include <dztrader/data_type.h>

#include "common/ctp_events.h"
#include "td/td_account_session_pure.h"
#include "td/td_ctp_mapping.h"
#include "td/td_day_load.h"
#include "td/td_events.h"
#include "td/td_fund_operations.h"
#include "td/td_login_finalize.h"
#include "td/td_notify_types.h"
#include "td/td_persist_coordinator.h"
#include "td/td_position_book.h"
#include "td/td_query_channel.h"
#include "td/td_spi.h"
#include "td/td_state.h"
#include "td/td_trading_rules.h"

namespace dztrader::ctp {

/// 账户会话的登录链组件（普通具体类；无虚接口、无 `AccountSession` 回指、无事件总线）。
class LoginFlow {
public:
    /// 登录收尾 flush 屏障的**总**超时（#643 / ADR 0073 决策 6：两个写入者并行等待，
    /// 总超时 5 s 量级，不因拆库翻倍到 10 s）。超时只发 ERROR 通知并照常推进 Ready
    /// (ADR 0042 §5：持久化降级不得阻塞交易)。
    /// 单一来源在本常量；`AccountSession::kLoginFlushTotalTimeout` 为公开契约的别名。
    static constexpr std::chrono::milliseconds kLoginFlushTotalTimeout{5000};

    /// CTP API 创建工厂（ADR 0085 决策 2）。
    ///
    /// 空 = 生产路径：构造期不创建 `api_`，由 `open()` 调
    /// `CThostFtdcTraderApi::CreateFtdcTraderApi(flow_dir)` 创建。
    /// 非空 = 测试装配缝：构造期与 `open()` 创建 API 时都调用本工厂；返回的裸指针归会话
    /// 所有（`disconnect()` / 析构调 `api_->Release()`）；返回空指针按创建失败抛
    /// `std::runtime_error`，**不回退**真实库。
    using TraderApiFactory = std::function<CThostFtdcTraderApi*()>;

    /// 组合根注入的跨域依赖（ADR 0089 决策 3：引用/指针，全部由 AccountSession 持有并传入）。
    struct Dependencies {
        const std::string& account_id;            ///< 日志/通知维度（ADR 0056 决策 3/4 展示名用）
        const std::string& account_display_name;  ///< 配置原值（经纯函数归一）
        std::string& broker_id;                   ///< 会话经纪商代码（open 写入，查询/资金共用）
        std::string& password;                    ///< 会话内存登录密码（U 改密成功会回写）
        int32_t& trading_day;                     ///< 会话交易日（DzDate）
        int64_t& order_ref;                       ///< 发单 OrderRef 递增器（登录响应同步）
        int32_t& session_front_id;                ///< 登录响应给出的 FrontID
        int32_t& session_session_id;              ///< 登录响应给出的 SessionID
        int32_t& request_id;                      ///< 会话级 CTP nRequestID 递增计数器
        uint64_t& generation;                     ///< 会话代际（定时器回调失效 / 响应接受判据）
        std::shared_ptr<void>& alive_token;       ///< 存活令牌（logout erase 后回调失效）
        CThostFtdcTraderApi*& api;                ///< 会话当前 API（open/disconnect 会改）
        MpmcQueuePtr event_queue;                 ///< SPI -> 主线程事件队列（TdSpi 用）
        TraderApiFactory api_factory;             ///< CTP API 工厂缝（ADR 0085 决策 2）
        dztrader::core::TimerQueue& timer_queue;  ///< 登录链定时器
        TdStateMachine& state_machine;            ///< 共享状态机（登录阶段推进 / 失败态）
        LoginFinalizer& finalizer;                ///< 收尾状态机（与 PositionBook 共享）
        std::function<void(DzAccountState)> account_state_cb;  ///< 账户状态通知（连接超时）
        const TdNotifyFn& notify;                              ///< 既有通知缝沿用，空 = 仅日志
        std::unordered_map<std::string, InstrumentBrief>& instrument_exchange_map;  ///< 合约表
        const std::shared_ptr<const TradingRulesSnapshot>& rules_snapshot;          ///< 规则快照
        FundOperations& fund_ops;     ///< 断线/登出复位（reset_state）
        PersistCoordinator& persist;  ///< 合约缓冲 / flush 屏障 / 结算单归档
        QueryChannel& query_channel;  ///< 查询发送 / 流控 / 在途收口
        PositionBook& position_book;  ///< 持仓查询发起 / 复位
        /// kReplay 阶段的一次性组合根步骤：重放缓冲回报 + flush 待推委托（订单域，#979 前
        /// 仍在 AccountSession）。非每事件路径，不持有 AccountSession 对象/不访问其私有成员。
        std::function<void()> replay_reports;
    };

    /// `on_rsp_user_login` 的结果：组合根据此编排「交易日切换 + 登录日基准装载」这一段。
    enum class UserLoginOutcome : uint8_t {
        /// 响应已收口（守卫丢弃 / 失败出口已走），组合根不再继续。
        kDone = 0,
        /// 交易日有效：组合根需先 `set_trading_day` → `load_trading_day_baseline`，成功后调
        /// `finish_login()`（失败调 `on_day_load_failed()`）。
        kNeedDayBaseline = 1,
    };

    explicit LoginFlow(Dependencies deps);

    LoginFlow(const LoginFlow&) = delete;
    LoginFlow& operator=(const LoginFlow&) = delete;
    LoginFlow(LoginFlow&&) = delete;
    LoginFlow& operator=(LoginFlow&&) = delete;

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

    // === SPI 事件处理（登录链段） ===
    void on_front_connected();
    void on_front_disconnected(int reason);
    void on_rsp_authenticate(const OnRspAuthenticateField& f);
    /// 登录响应处理（守卫 / 拒绝 / 交易日校验 / 会话坐标同步）；返回 `kNeedDayBaseline`
    /// 表示组合根需执行交易日切换与登录日基准装载后再调 `finish_login()`。
    [[nodiscard]] UserLoginOutcome on_rsp_user_login(const OnRspTdUserLoginField& f);
    /// 登录日基准装载成功后的收尾（状态机 on_login_success + 通知 + 日志 + 发起结算确认）。
    void finish_login(const OnRspTdUserLoginField& f);
    /// 登录日基准装载失败：走登录失败出口（day_load_failed）。
    void on_day_load_failed();
    void on_rsp_settlement_confirm(const OnRspSettlementInfoConfirmField& f);
    void on_rsp_qry_instrument(const OnRspQryInstrumentField& f);
    /// 结算单查询响应 (#739)：`Content` 分片累加，`is_last` 时拼接落库并推进登录收尾。
    void on_rsp_qry_settlement_info(const OnRspQrySettlementInfoField& f);
    /// 持仓查询响应（登录收尾阶段一）：交给 PositionBook 收口，持仓阶段完成时发起资金查询。
    void on_rsp_qry_investor_position(const OnRspQryInvestorPositionField& f);
    /// 登录收尾资金查询 `is_last` 收口（组合根在写完资金行之后调用）。
    void on_login_account_query_last();

    // === OnRspError 命中登录链在途请求时的收口 ===
    /// 合约查询错误响应：停在 InstrumentsLoadFailed + 通知（instruments_rejected）。
    void handle_query_error_instrument(int ctp_request_id,
                                       int error_id,
                                       const std::string& error_msg);
    /// 登录收尾资金查询错误响应：按失败降级继续收尾（资金查询失败不阻塞 Ready）。
    void handle_query_error_trading_account(int ctp_request_id,
                                            int error_id,
                                            const std::string& error_msg);
    /// 结算单查询错误响应：非致命，WARN + 通知后照常收尾。
    void handle_query_error_settlement(int ctp_request_id,
                                       int error_id,
                                       const std::string& error_msg);
    /// 结算确认错误响应：按在途号归位并走结算失败出口。
    void handle_query_error_settlement_confirm(int ctp_request_id,
                                               int error_id,
                                               const std::string& error_msg);
    /// 结算确认在途 request id（0 = 未在途；OnRspError 路由用）。
    [[nodiscard]] int settlement_confirm_request_id() const noexcept {
        return settlement_confirm_request_id_;
    }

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

    // === 配置与测试入口（组合根公开入口转发） ===
    /// 合约字典持久化开关（#624 / ADR 0071 决策 5 / 契约 td-config §2.2 的 `sync_instruments`）。
    /// true = 本账户登录时查询到的合约写进 `market.db` 的 `instruments` 表（#643 起行情库）；
    /// false（默认）= 照常查询、照常填内存 `instrument_exchange_map_`，只是不落库。
    void set_sync_instruments(bool sync) noexcept { sync_instruments_ = sync; }
    /// 当前合约持久化开关（测试夹具直接断言）。
    [[nodiscard]] bool sync_instruments() const noexcept { return sync_instruments_; }
    /// 本轮合约装载统计到的「未识别交易所」行数（#578）。
    [[nodiscard]] int32_t unknown_exchange_rows() const noexcept { return unknown_exchange_rows_; }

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
    /// 测试夹具专用：缩短登录超时时长（默认 10s）。
    /// 与 `set_settlement_confirm_timeout_for_test` 同用途：让「真 TimerQueue 回调」可测。
    void set_login_timeout_for_test(std::chrono::seconds timeout);
    /// 测试夹具专用：立即触发 30 s 连接超时的收口（生产由 TimerQueue 回调）。
    /// 与 `expire_login_timeout_for_test` 同用途：走同一收口逻辑，不 sleep。
    void expire_connect_timeout_for_test();
    /// 测试夹具专用：驱动生产 `req_qry_instrument()`（会话须在 `LoadingInstruments`）。
    void request_instrument_query_for_test();
    /// 测试夹具专用：驱动生产结算单查询（会话须在 `QueryingSettlement`）。
    void request_settlement_query_for_test();
    /// 测试夹具专用：缩短结算单查询看门狗（生产 = kSettlementQueryTimeout）。
    /// 与 `set_settlement_confirm_timeout_for_test` 同一手法：用 0 时长让真 TimerQueue
    /// `tick()` 立即触发，验证的是真回调而不是「定时器排上了」。
    void set_settlement_query_timeout_for_test(std::chrono::seconds timeout);
    /// 测试夹具专用：缩短合约加载超时时长（默认 5 分钟）。
    /// 与 `set_settlement_confirm_timeout_for_test` 同用途：让「真 TimerQueue 回调」可测，
    /// 而不是只验「定时器排上了」（排上的 lambda 是空壳也会绿）。
    void set_instruments_load_timeout_for_test(std::chrono::seconds timeout);
    /// 测试夹具专用：缩短资金查询看门狗时长（默认 5 分钟）。
    /// 与 `set_instruments_load_timeout_for_test` 同用途：让「真 TimerQueue 回调」可测。
    void set_trading_account_query_timeout_for_test(std::chrono::seconds timeout);

private:
    // === 内部辅助 ===
    [[nodiscard]] std::string display_name() const;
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
    /// 原本各自逐字重复「取状态机转移返回值 → 判空 → 判 notify_ → 拼消息 → 调 notify_ → 两层
    /// catch」; 每加一条失败路径就要再拷一份。收敛到这里后, 各出口只剩「转状态 (含收定时器)
    /// + 拼消息 + 调本函数」；本组件沿用组合根的 `push_session_notification` 共享实现。
    void push_notification(const std::optional<TdNotification>& notif,
                           const std::string& message,
                           std::string_view prose);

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

    /// 认证 10 s 超时收口 (#489 并入 #494)。
    /// 生产由 TimerQueue 回调, 测试经 `expire_auth_timeout_for_test` 注入同一条路径 (不 sleep)。
    /// 已离开 Authenticating (响应已到 / 已断线 / 已登出) 时忽略迟到超时。
    void on_auth_timeout();
    /// 登录 10 s 超时收口 (#495)。
    /// 生产由 TimerQueue 回调, 测试经 `expire_login_timeout_for_test` 注入同一条路径 (不 sleep)。
    /// 已离开 LoggingIn (响应已到 / 已断线 / 已登出) 时忽略迟到超时。
    void on_login_timeout();
    /// 连接 30 s 超时收口 (#495)。
    /// 生产由 TimerQueue 回调, 测试经 `expire_connect_timeout_for_test` 注入同一条路径.
    /// 例外路径 (ADR 0059 决策 7): 回 `Idle` 不进失败态, 只写 last_error + 通知。
    /// 已离开 Connecting (前置已连上 / 已登出) 时忽略迟到超时。
    void on_connect_timeout();
    /// 结算单确认看门狗超时收口 (#488; #790 起重发一次)。
    /// 生产由 TimerQueue 回调, 测试经 `expire_settlement_confirm_timeout_for_test` 注入同一
    /// 路径 (不 sleep)。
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

    /// 发起资金查询 (登录收尾阶段二; 只在持仓查询成功后发起).
    void req_qry_trading_account();
    /// 尝试推进登录收尾状态机并执行对应阶段动作; 未达前置时停留.
    void drive_finalizer();
    /// 持仓查询成功 + 资金查询完结后的统一收尾（结算单查询 -> 重放并 flush 待推委托 ->
    /// flush 屏障 -> on_settlement_query_done 转 Ready）。
    /// 查询阶段未完成时调用 no-op (防御: 持仓查询重试耗尽后不会走到这里).
    void finalize_login();

    /// 按装配缝创建 CTP API（ADR 0085 决策 2）的唯一实现点。
    /// 非空工厂调用工厂（返回空指针抛创建失败，不回退真实库）；空工厂调
    /// `CreateFtdcTraderApi(flow_dir)`。构造期（仅非空工厂）与 `open()` 共用。
    [[nodiscard]] CThostFtdcTraderApi* create_trader_api(const std::string& flow_dir);

    /// 取消本会话的登录链定时器与持仓查询定时器（`disconnect` 与 `on_front_disconnected` 共用）。
    /// 不含银行余额超时定时器：它在 `fund_ops_.reset_state()` 里按原顺序取消。
    void cancel_session_timers();
    /// 查询通道复位（断线 / 重连 / 登出共用一处）：复位查询通道并作废结算单查询分片与重试计数。
    void reset_query_channel();
    /// 清零本轮「未识别交易所」装载统计（#578）。
    /// 装载开始 / `is_last` 收口 / 断连三处共用 —— 两个成员字段手写三遍必然漂移，
    /// 而「is_last 清零」漏一处会让计数跨登录累积、ERROR 日志报错数字。
    void reset_unknown_exchange_stats() noexcept;

    // === 注入依赖（成员名与原 AccountSession 字段一致以便逐字搬移函数体） ===
    const std::string& account_id_;
    const std::string& account_display_name_;
    std::string& broker_id_;
    std::string& password_;
    int32_t& trading_day_;
    int64_t& order_ref_;
    int32_t& session_front_id_;
    int32_t& session_session_id_;
    int32_t& request_id_;
    uint64_t& generation_;
    std::shared_ptr<void>& alive_token_;
    CThostFtdcTraderApi*& api_;
    MpmcQueuePtr event_queue_;
    TraderApiFactory api_factory_;
    dztrader::core::TimerQueue& timer_queue_;
    TdStateMachine& state_machine_;
    LoginFinalizer& finalizer_;
    std::function<void(DzAccountState)> account_state_cb_;
    const TdNotifyFn& notify_;
    std::unordered_map<std::string, InstrumentBrief>& instrument_exchange_map_;
    const std::shared_ptr<const TradingRulesSnapshot>& rules_snapshot_;
    FundOperations& fund_ops_;
    PersistCoordinator& persist_;
    QueryChannel& query_channel_;
    PositionBook& position_book_;
    std::function<void()> replay_reports_;

    // === 登录链自有状态（原 AccountSession 字段原样搬移） ===
    std::unique_ptr<TdSpi> spi_;
    /// 合约字典持久化开关（#624 / ADR 0071 决策 5）：true = 本轮装载的合约写进
    /// `market.db` 的 `instruments` 表（#643 起行情库）；false = 只填内存合约表（下单要用）。
    bool sync_instruments_ = false;
    /// 本轮合约装载命中的「未识别交易所」统计（#578）。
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
    /// 结算单查询 `-3` 流控重试计数（本段最多 kSettlementQueryMaxFlowControlRetries 次）。
    int settlement_query_retries_ = 0;
    /// 结算单查询看门狗定时器 id（0 = 无挂起；本会话独占）。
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
    std::string auth_code_;
    std::string app_id_;
    std::vector<std::string> front_addrs_;
    std::string flow_dir_;
    /// CTP API 版本 (open 时保存, 用于 on_rsp_user_login 填充 sys_version)
    std::string api_version_;

    /// 合约表装载预留容量（#578）：实测生产库 17465 条，取整到 2 万 —— 同量级预留，
    /// 一次性消除载入期反复 rehash。
    static constexpr size_t kInstrumentReserve = 20000;
};

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_LOGIN_FLOW_H_
