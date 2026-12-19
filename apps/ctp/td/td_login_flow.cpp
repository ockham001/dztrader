#include "td/td_login_flow.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <magic_enum/magic_enum.hpp>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/encoding.h>
#include <dztrader/core/string_util.h>
#include <dztrader/data_type.h>
#include <dztrader/date_time/date.h>
#include <dztrader/marketstore/instruments.h>
#include <dztrader/platform/td_account_ops.h>
#include <dztrader/struct.h>

#include "td/td_api_pure.h"  // td_is_login_lockout_error (#808: 锁号三码命中时改「已停止自动重试」)
#include "td/td_persist_records.h"

namespace dztrader::ctp {

LoginFlow::LoginFlow(Dependencies deps)
    : account_id_(deps.account_id),
      account_display_name_(deps.account_display_name),
      broker_id_(deps.broker_id),
      password_(deps.password),
      trading_day_(deps.trading_day),
      order_ref_(deps.order_ref),
      session_front_id_(deps.session_front_id),
      session_session_id_(deps.session_session_id),
      request_id_(deps.request_id),
      generation_(deps.generation),
      alive_token_(deps.alive_token),
      api_(deps.api),
      event_queue_(std::move(deps.event_queue)),
      api_factory_(std::move(deps.api_factory)),
      timer_queue_(deps.timer_queue),
      state_machine_(deps.state_machine),
      finalizer_(deps.finalizer),
      account_state_cb_(std::move(deps.account_state_cb)),
      notify_(deps.notify),
      instrument_exchange_map_(deps.instrument_exchange_map),
      rules_snapshot_(deps.rules_snapshot),
      fund_ops_(deps.fund_ops),
      persist_(deps.persist),
      query_channel_(deps.query_channel),
      position_book_(deps.position_book),
      replay_reports_(std::move(deps.replay_reports)) {
    if (!event_queue_) {
        throw std::runtime_error("account session init failed | reason=event_queue_null");
    }
    // ADR 0085 决策 2: 工厂缝 —— 非空工厂在构造期即创建 API (测试不调用 open() 也能走
    // 真实出站调用点); 空工厂保持生产现状 (构造期不创建, 由 open() 创建). 工厂返回空指针
    // 按创建失败抛错, **不回退**真实 CreateFtdcTraderApi (回退会掩盖假 CTP 库装配错误).
    if (api_factory_) {
        api_ = create_trader_api(/*flow_dir=*/"");
    }
}

std::string LoginFlow::display_name() const {
    // 口径见 account_display_name (ADR 0056 决策 3/4): 配置原值 → trim → 空回落 account_id。
    return account_display_name(account_id_, account_display_name_);
}

void LoginFlow::request_settlement_confirm_for_test() { req_settlement_confirm(); }

void LoginFlow::advance_login_chain_for_test(
    TdState target) {  // 测试夹具专用：从 Idle 逐条重放生产登录链的状态迁移，停在 target。
    // 纯状态机调用（不触网 / 不落库 / 不推帧）；迁移失败当场抛 —— 防止夹具与生产链漂移，
    // 也防止用例静默测到错误状态。
    const auto stop_at = [this, target](TdState reached) {
        if (state_machine_.state() != reached) {
            throw std::logic_error("advance_login_chain_for_test failed | reason=state_mismatch");
        }
        return reached == target;
    };
    state_machine_ = TdStateMachine{};
    state_machine_.on_connect();
    // #495: 停在 Connecting —— 前置连接超时用例的摆位点 (超时只在 Connecting 有效)。
    if (stop_at(TdState::Connecting)) return;
    state_machine_.on_front_connected();
    if (stop_at(TdState::Connected)) return;
    state_machine_.on_req_authenticate();
    if (stop_at(TdState::Authenticating)) return;
    state_machine_.on_authenticate_success();
    // #495: 认证通过但尚未发起登录 —— 登录失败用例的摆位点 (要验「不回退到 Authenticated」,
    // 必须先真的走过 Authenticated)。
    if (stop_at(TdState::Authenticated)) return;
    state_machine_.on_req_login();
    state_machine_.on_login_success(
        "test", trading_day_ > 0 ? format_day_text(trading_day_) : std::string(), "09:00:00");
    if (stop_at(TdState::LoggedIn)) return;
    state_machine_.on_req_settlement_confirm();
    if (stop_at(TdState::Confirming)) return;
    state_machine_.on_settlement_confirmed();
    if (stop_at(TdState::LoadingInstruments)) return;
    // #739: 登录收尾最后一段 —— 结算单查询段 (9/10)。停在 QueryingSettlement 可供
    // 「查询失败仍到 Ready」类用例摆位; Ready 目标必须走完收口迁移。
    state_machine_.on_req_settlement_query();
    if (stop_at(TdState::QueryingSettlement)) return;
    state_machine_.on_settlement_query_done();
    if (!stop_at(TdState::Ready)) {
        throw std::logic_error("advance_login_chain_for_test failed | reason=unsupported_target");
    }
}

void LoginFlow::expire_settlement_confirm_timeout_for_test() {
    // 生产路径由 TimerQueue 在 settlement_confirm_timeout_ 后回调；测试注入同一收口逻辑。
    on_settlement_confirm_timeout();
}

void LoginFlow::set_settlement_confirm_timeout_for_test(std::chrono::seconds timeout) {
    settlement_confirm_timeout_ = timeout;
}

void LoginFlow::request_authenticate_for_test() { req_authenticate(); }

void LoginFlow::expire_auth_timeout_for_test() { on_auth_timeout(); }

void LoginFlow::set_auth_timeout_for_test(std::chrono::seconds timeout) { auth_timeout_ = timeout; }

void LoginFlow::request_login_for_test() { req_login(); }

void LoginFlow::expire_login_timeout_for_test() { on_login_timeout(); }

void LoginFlow::set_login_timeout_for_test(std::chrono::seconds timeout) {
    login_timeout_ = timeout;
}

void LoginFlow::expire_connect_timeout_for_test() { on_connect_timeout(); }

void LoginFlow::request_instrument_query_for_test() { req_qry_instrument(); }

void LoginFlow::set_settlement_query_timeout_for_test(std::chrono::seconds timeout) {
    settlement_query_timeout_ = timeout;
}

void LoginFlow::request_settlement_query_for_test() { req_qry_settlement_info(); }

void LoginFlow::set_instruments_load_timeout_for_test(std::chrono::seconds timeout) {
    instruments_load_timeout_ = timeout;
}

void LoginFlow::set_trading_account_query_timeout_for_test(std::chrono::seconds timeout) {
    trading_account_query_timeout_ = timeout;
}

// ============================================================================
// 生命周期
// ============================================================================

void LoginFlow::open(const std::string& flow_dir,
                     const std::vector<std::string>& front_addrs,
                     const std::string& broker_id,
                     const std::string& password,
                     const std::string& auth_code,
                     const std::string& app_id) {
    if (api_ != nullptr) {
        SPDLOG_WARN("td session already opened | account={}", account_id_);
        return;
    }
    broker_id_ = broker_id;
    password_ = password;
    auth_code_ = auth_code;
    app_id_ = app_id;
    front_addrs_ = front_addrs;
    flow_dir_ = flow_dir;

    api_ = create_trader_api(flow_dir);

    // 保存 CTP API 版本, 用于 on_rsp_user_login 填充 sys_version (I1: 替代 CZCETime)
    api_version_ = CThostFtdcTraderApi::GetApiVersion();
    state_machine_.set_api_version(api_version_);

    spi_ = std::make_unique<TdSpi>(account_id_, event_queue_);
    api_->RegisterSpi(spi_.get());
    // RESTART: 重连后从断点续传, 用于回报补登 (设计 §5.3)
    api_->SubscribePrivateTopic(THOST_TERT_RESTART);
    api_->SubscribePublicTopic(THOST_TERT_RESTART);
    // 注册所有前置地址（CTP 支持多前置自动故障切换）
    for (const auto& addr : front_addrs) {
        std::string front_addr = addr;
        if (!front_addr.starts_with("tcp://") && !front_addr.starts_with("ssl://") &&
            !front_addr.starts_with("socks")) {
            front_addr = "tcp://" + front_addr;
        }
        api_->RegisterFront(const_cast<char*>(front_addr.c_str()));  // NOLINT
    }

    state_machine_.on_connect();
    SPDLOG_INFO("td connecting | account={} fronts={}", account_id_, front_addrs.size());

    // 30s 连接超时, 防止卡在 Connecting 状态
    uint64_t gen = generation_;
    connect_timer_id_ = timer_queue_.schedule_after(std::chrono::seconds(30), [this, gen]() {
        if (gen != generation_) return;  // 陈旧回调
        on_connect_timeout();
    });

    api_->Init();
}

CThostFtdcTraderApi* LoginFlow::create_trader_api(const std::string& flow_dir) {
    if (api_factory_) {
        CThostFtdcTraderApi* api = api_factory_();
        if (api == nullptr) {
            throw std::runtime_error("create trader api failed | reason=factory_returned_null");
        }
        return api;
    }
    CThostFtdcTraderApi* api = CThostFtdcTraderApi::CreateFtdcTraderApi(flow_dir.c_str());
    if (api == nullptr) {
        throw std::runtime_error("create trader api failed | reason=null");
    }
    return api;
}

void LoginFlow::cancel_session_timers() {
    cancel_connect_timer();
    cancel_login_timer();
    cancel_settlement_confirm_timer();
    cancel_instruments_load_timer();
    cancel_account_query_watchdog();
    position_book_.cancel_query_timers();
    cancel_settlement_query_watchdog();
}

void LoginFlow::reset_query_channel() {
    query_channel_.reset();
    // #739: 结算单查询属于同一条查询通道, 复位时一并作废已收分片与流控重试计数。
    settlement_query_retries_ = 0;
    settlement_content_.clear();
}

void LoginFlow::reset_unknown_exchange_stats() noexcept {
    unknown_exchange_rows_ = 0;
    unknown_exchange_first_.clear();
}

void LoginFlow::disconnect(bool notify_user) {
    if (api_ == nullptr) return;
    // 未跟踪的查询链定时器回调经弱引用检查即刻失效 (TdApi 随后 sessions_.erase,
    // 队列中按原始 this 排定的回调若不检查会 UAF).
    alive_token_.reset();
    cancel_session_timers();
    ++generation_;  // 使已挂起定时器回调失效
    fund_ops_.reset_state();
    api_->RegisterSpi(nullptr);
    api_->Release();
    api_ = nullptr;
    spi_.reset();
    const auto notif = state_machine_.on_disconnect();
    if (notify_user) {
        // ADR 0080 决策 5：用户主动登出进消息中心（与登录成功对称）。进程关闭 / 析构走
        // `notify_user=false`——那不是用户操作，留一条「已登出」只会让消息中心误导读者。
        // popup 由状态机给出（INFO / false：登出是业务事件，不打扰）。
        push_notification(notif, account_logout_message(display_name()), "td logout notify failed");
    }
    // 断线持仓基准失效: 重连后重新查询重建; 在途查询响应变陈旧 (代际已失效).
    position_book_.on_disconnect();
    // ADR 0055: 查询通道复位（在途/上次发送清空，重登后立即允许查询）。
    reset_query_channel();
    // I1: 清空缓冲, 防止重连后重放陈旧回报
    buffered_orders_.clear();
    buffered_trades_.clear();
    // #624 / ADR 0071 决策 5: 代际已失效 (上方 ++generation_), 待写合约缓冲同属旧会话 ——
    // 清掉。留在缓冲里的行都是「本轮装载没走完」的残缺快照, 落库后无法与新会话的行区分。
    persist_.clear_instrument_persist_buffer();
    SPDLOG_INFO("td disconnected | account={}", account_id_);
}

// ============================================================================
// SPI 事件处理（登录链段）
// ============================================================================

void LoginFlow::on_front_connected() {
    cancel_connect_timer();
    // 登录日装载在 on_rsp_user_login 成功之后执行 (契约 td-data-sync §3:
    // 装载先于首条重放回报); 前置连接阶段不装载.
    auto notif = state_machine_.on_front_connected();
    SPDLOG_INFO("td front connected | account={} state={}", account_id_,
                magic_enum::enum_name(state_machine_.state()));
    if (!auth_code_.empty()) {
        req_authenticate();
    } else {
        req_login();
    }
}

void LoginFlow::on_connect_timeout() {
    // 生产由 TimerQueue 在 30s 后回调; 测试经 expire_connect_timeout_for_test 注入同一收口.
    // 已离开 Connecting (前置已连上 / 已登出) 时忽略迟到超时。
    if (state_machine_.state() != TdState::Connecting) return;
    SPDLOG_ERROR("td connect timeout | account={}", account_id_);
    // #495 / ADR 0059 决策 7: 连接超时**不进失败态** (仍回 Idle), 但必须写
    // last_error.code = connect_timeout 并推通知 —— 此前这条路径既不写 last_error
    // 也丢弃了状态机返回的通知, 用户事后在卡片上看不到「上次失败：连接超时」。
    const auto notif = state_machine_.on_connect_timeout();
    push_notification(notif, connect_timeout_message(std::string(kConnectTimeoutReason)),
                      "td connect timeout notify failed");
    // 契约 account-status: 连接超时回 Offline (本路径是唯一不经 TdApi dispatch 的直调点,
    // 经状态通知回调走统一写出口)
    if (account_state_cb_) {
        account_state_cb_(DZ_ACCOUNT_OFFLINE);
    }
}

void LoginFlow::on_front_disconnected(int reason) {
    state_machine_.on_front_disconnected(reason);
    cancel_session_timers();
    ++generation_;  // 使已挂起定时器回调失效
    fund_ops_.reset_state();
    // 终检发现 1: 作废在途登录收尾查询链 (CTP 断连后在途查询响应作废)。
    // 否则首次登录已收尾 (finalizer 停在 kDone), 重连重登的持仓 is_last 被
    // phase()==kQueryPosition 门挡住不推进不发资金查询, 5min 兜底同门被挡
    // → 账户永久停在 LoadingInstruments。
    finalizer_ = LoginFinalizer{};  // 复位收尾状态机 (kQueryPosition)
    position_book_.on_front_disconnected();
    // ADR 0055: 查询通道复位（在途/上次发送清空，重登后立即允许查询）。
    reset_query_channel();
    // 清空合约表, 重连后 req_qry_instrument 重新填充 (C2 / #578)
    instrument_exchange_map_.clear();
    // #624 / ADR 0071 决策 5: 清空待写缓冲 —— `generation_` 刚自增 (上一行), 残缺批次的
    // 数据行属于旧会话, 重连后会重新全量查询; 让陈旧行落库只会污染 `updated_at` 并与新行交错。
    persist_.clear_instrument_persist_buffer();
    // #578: 未识别交易所统计随本轮装载一起作废（重连后重新装载重新统计）。
    reset_unknown_exchange_stats();
    // I1: 清空缓冲回报, 防止重连后重放陈旧回报导致状态错乱
    buffered_orders_.clear();
    buffered_trades_.clear();
    // order_ref_ 故意保留: 重连后 sync_order_ref 重新同步 (设计 §9.4)
    // order_ref_map_ 故意保留: RESTART 重传去重 (设计 §9.4)
    SPDLOG_WARN("td front disconnected | account={} reason={}", account_id_, reason);
}

void LoginFlow::on_rsp_authenticate(const OnRspAuthenticateField& f) {
    // 迟到响应窗口 (与 #488 的 on_rsp_settlement_confirm 同一形态、同一理由):
    // 10 秒认证超时已把状态转到 AuthFailed 之后, 真响应才到。此时若继续按成功分支走:
    //   on_authenticate_success() 会被状态机拒绝 (不在 Authenticating) → 状态仍是 AuthFailed,
    //   但 req_login() 照发 —— 一个没有归属的登录请求。柜台若回成功, on_login_success 的
    //   守卫同样拒绝 (不在 LoggingIn), 响应被丢弃; 账户就卡在 AuthFailed 且没人知道为什么。
    // 判据 = 状态 (此刻必须还在 Authenticating), 与 settlement 一致。
    // 守卫必须排在 cancel 之前: 排在前面会让一条被丢弃的外来响应把本链的超时定时器撤掉。
    if (state_machine_.state() != TdState::Authenticating) {
        SPDLOG_WARN("td stale authenticate response ignored | account={} state={}", account_id_,
                    magic_enum::enum_name(state_machine_.state()));
        return;
    }
    cancel_login_timer();
    bool ok = f.rsp_info && f.rsp_info->ErrorID == 0;
    if (!ok) {
        const int error_id = f.rsp_info ? f.rsp_info->ErrorID : -1;
        SPDLOG_ERROR("td authenticate failed | account={} error_id={}", account_id_, error_id);
        // #489 并入 #494: 此前丢弃状态机返回的通知, 认证失败对用户完全无痕。现在经统一
        // 出口 (#493) 上浮, 并把段内原因写进 last_error (契约 td-status §2.5)。
        // 文案不复用状态机的通用「认证失败」: 用户需要知道柜台给了什么。
        notify_auth_failed(TdFailureCode::AuthRejected,
                           f.rsp_info ? dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg)
                                      : std::string("柜台未返回错误信息"),
                           error_id);
        return;
    }
    state_machine_.on_authenticate_success();
    SPDLOG_INFO("td authenticated | account={}", account_id_);
    req_login();
}

LoginFlow::UserLoginOutcome LoginFlow::on_rsp_user_login(const OnRspTdUserLoginField& f) {
    // 迟到响应窗口 (与 #488 的 on_settlement_confirm / #494 的 on_rsp_authenticate 同一形态):
    // 10 秒登录超时已把状态转到 LoginFailed 之后, 真响应才到。此时若按成功分支继续走,
    // 会 set_trading_day → load_trading_day_baseline (重建重放过滤器 / 清空当日均价累计) →
    // on_login_success (被状态机拒绝) → req_settlement_confirm (也被拒绝) ——
    // 账户状态没变, 但**登录日基准已被一次无归属的响应重写**, 后续重放去重与均价累计
    // 建立在错误的基线上。下游守卫只是碰巧挡住最后一步, 不能靠它替上游擦屁股。
    // 判据 = 状态 (此刻必须还在 LoggingIn), 与 authenticate / settlement 一致。
    // 守卫必须排在 cancel 之前: 排在前面会让一条被丢弃的外来响应把本链的超时定时器撤掉。
    if (state_machine_.state() != TdState::LoggingIn) {
        SPDLOG_WARN("td stale login response ignored | account={} state={}", account_id_,
                    magic_enum::enum_name(state_machine_.state()));
        return UserLoginOutcome::kDone;
    }
    cancel_login_timer();
    if (!f.rsp_info || f.rsp_info->ErrorID != 0) {
        const int error_id = f.rsp_info ? f.rsp_info->ErrorID : -1;
        SPDLOG_ERROR("td login failed | account={} error_id={}", account_id_, error_id);
        // 柜台拒绝: 原因码 login_rejected (带 CTP error_id), 原因文案取 ErrorMsg 原文
        // (错误码走 last_error.error_id, 不在正文里重复; 前端把它作为「上次失败」tooltip)。
        notify_login_failed(TdFailureCode::LoginRejected,
                            f.rsp_info ? dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg)
                                       : std::string("柜台未返回错误信息"),
                            error_id);
        return UserLoginOutcome::kDone;
    }
    // 同步 order_ref (设计 §9.4): new = max(local+1, ctp_max+1)
    if (f.rsp_user_login) {
        int64_t ctp_max = parse_max_order_ref(f.rsp_user_login->MaxOrderRef);
        order_ref_ = sync_order_ref(order_ref_, ctp_max);
        // 撤单方式 B 的兜底定位字段: 本会话的 FrontID / SessionID 由登录响应给出.
        // 刚提交、柜台回报未到的委托只能靠 (FrontID, SessionID, OrderRef) 定位,
        // 这时回报还没到, 只能取登录响应的会话值 (契约 td-order「撤单定位语义」).
        session_front_id_ = f.rsp_user_login->FrontID;
        session_session_id_ = f.rsp_user_login->SessionID;
    }
    // 同步 trading_day. 解析失败按登录失败处理, 不进 LoggedIn (对齐 md 的
    // LoginParseError 分支): 会话交易日是本会话全部业务数据的时间锚, 它缺失时若继续登录,
    // 订单/成交/持仓/资金会盖上一个无效日期, 而 ACCOUNT_STATUS 帧的 date 会回落 0 ——
    // 日切感知 (status 帧 date 变化) 随之失真; 跨日会话本身已由回报 TradingDay 校验判死
    // (#423), 但那次判死同样依赖正确的会话交易日. 宁可这次登录失败,
    // 也不带着错误的会话交易日进入 Ready.
    // 注意: 失败后本进程不在同一登录链内重发登录 (状态停在 LoginFailed; 下一个登录时刻
    // 由排程自动「先登出、再登录」, #791); 该缺口见 #406.
    if (!trading_day_usable(f.days_since_epoch)) {
        const std::string raw = f.rsp_user_login ? f.rsp_user_login->TradingDay : "";
        SPDLOG_ERROR("td login trading day invalid | account={} trading_day=\"{}\"", account_id_,
                     raw);
        // 交易日无效 = 响应解析失败 (对齐 md 的 LoginParseError 分支), 不是柜台拒绝。
        notify_login_failed(TdFailureCode::LoginParseError,
                            std::format("交易日无效（原始值 \"{}\"）", raw));
        return UserLoginOutcome::kDone;
    }
    // 交易日切换与登录日基准装载是跨域编排（合规/均价/持仓日切、重放过滤器/订单映射/
    // seq 播种），由组合根按既有顺序显式执行（见 AccountSession::on_rsp_user_login）。
    return UserLoginOutcome::kNeedDayBaseline;
}

void LoginFlow::finish_login(const OnRspTdUserLoginField& f) {
    // I1: sys_version 改用 CTP API 版本 (CZCETime 是郑商所时间, 不是系统版本)
    const std::string& sys_version = api_version_;
    std::string trading_day_str = f.rsp_user_login ? f.rsp_user_login->TradingDay : "";
    std::string login_time = f.rsp_user_login ? f.rsp_user_login->LoginTime : "";
    // ADR 0080 决策 5: 此前状态机返回值被丢弃, 「登录成功」从未出现在任何呈现面上。
    // 现在接上并进消息中心（INFO / popup=false —— 业务事件, 不打扰）。
    // **与「交易就绪」合并为一条**: 登录链收尾转 Ready 时不再单独推送 (见 drive_finalizer
    // 的 kReady 分支), 否则每次登录刷两条高度重复的记录。
    const auto login_notif =
        state_machine_.on_login_success(sys_version, trading_day_str, login_time);
    push_notification(login_notif, account_login_success_message(display_name()),
                      "td login success notify failed");
    SPDLOG_INFO("td login success | account={} order_ref={} trading_day={}", account_id_,
                order_ref_, trading_day_str);
    req_settlement_confirm();
}

void LoginFlow::on_day_load_failed() {
    // 契约 td-data-sync §3 / ADR 0045 决策 5: 登录日基准装载失败按登录失败路径处理:
    // 空基准会让重放风暴整批误判转发, 宁可重试也不带错基准进入 Ready.
    notify_login_failed(TdFailureCode::DayLoadFailed, "当日订单/成交基准装载失败");
}

void LoginFlow::on_rsp_settlement_confirm(const OnRspSettlementInfoConfirmField& f) {
    // #790 响应接受判据: **会话代际 + 同一会话交易日** (不再用 request_id 精确匹配)。
    // 请求号在失败出口已被清零、超时重发又会换号, 继续用它会让迟到成功响应必然不匹配
    // —— 2026-12-11 现场实测有 75–199 秒的迟到成功响应就是这样被永久丢弃, 账户停在失败态。
    // 结算确认是「每交易日一次」的幂等操作, 会话代际才是正确的正确性判据。
    // 取消看门狗必须排在守卫**之后**: 排在前面会让一条被丢弃的外来响应把本链的定时器
    // 撤掉, 会话留在 Confirming 却再无回调 —— 正是本票要消灭的静默卡死形态。
    // CTP 的 OnRspSettlementInfoConfirm **没有 TradingDay 字段**(6.7.13 头文件:
    // 仅 ConfirmDate/ConfirmTime/SettlementID/AccountID/CurrencyID), 能自证「同一会话交易日」
    // 的只有 ConfirmDate(确认日期, "YYYYMMDD") —— 同会话内的确认一定发生在会话交易日当天。
    const std::string response_trading_day =
        f.settlement_info_confirm ? std::string(f.settlement_info_confirm->ConfirmDate)
                                  : std::string();
    const SettlementConfirmResponseVerdict verdict = judge_settlement_confirm_response(
        settlement_confirm_generation_ == generation_, state_machine_.state(), response_trading_day,
        state_machine_.status().date);
    if (verdict == SettlementConfirmResponseVerdict::OtherTradingDay) {
        // #790: CTP 该字段 (ConfirmDate) 的语义未经实机确认 (本票 AC14 ⏳) —— 夜盘会话的
        // 会话交易日与自然日可能不同, 严格丢弃会把正常夜盘登录误判成「未确认」。因此交易日
        // 不符只留 WARN 并**照常接受**: 宁可接受一条迟到的同会话成功响应, 也不让账户每晚降级。
        // 待实机样本确认语义后按契约 td-status §2.2 收紧。
        SPDLOG_WARN(
            "td settlement confirm response other trading day, accepting | account={} "
            "response_day=\"{}\" session_day=\"{}\" request_id={}",
            account_id_, response_trading_day, state_machine_.status().date, f.request_id);
    } else if (verdict != SettlementConfirmResponseVerdict::Accept) {
        SPDLOG_WARN(
            "td settlement confirm response ignored | account={} state={} request_id={} reason={}",
            account_id_, magic_enum::enum_name(state_machine_.state()), f.request_id,
            settlement_confirm_response_reason(verdict));
        return;
    }
    cancel_settlement_confirm_timer();
    // 本链收口: 在途 request id 与重试预算作废 (成功与失败两条分支都走这里)。
    settlement_confirm_request_id_ = 0;
    settlement_confirm_attempts_ = 0;
    // I8: 统一 rsp_info 处理: 缺失视为失败 (与 on_rsp_authenticate / on_rsp_user_login 一致)
    if (!f.rsp_info || f.rsp_info->ErrorID != 0) {
        std::string err =
            f.rsp_info ? dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg) : "rsp_info is null";
        SPDLOG_ERROR("td settlement confirm failed | account={} error_id={} error=\"{}\"",
                     account_id_, f.rsp_info ? f.rsp_info->ErrorID : -1, err);
        // #496: 停在 SettlementConfirmFailed (7/10「结算单确认失败」), 不再回退 LoggedIn。
        // 缺 rsp_info 也归 settlement_rejected —— 与 login_rejected 的缺信息口径一致。
        notify_settlement_confirm_failed(
            TdFailureCode::SettlementRejected,
            f.rsp_info ? std::format("柜台拒绝，错误码 {}：{}", f.rsp_info->ErrorID, err)
                       : std::string("柜台未返回错误信息"),
            f.rsp_info ? f.rsp_info->ErrorID : -1);
        return;
    }
    state_machine_.on_settlement_confirmed();
    SPDLOG_INFO("td settlement confirmed | account={}", account_id_);
    // C2: 启动合约查询 (设计 §7.2), 进入 LoadingInstruments 状态.
    // 合约加载完成后依次走持仓/资金/结算单查询 -> 重放 -> flush, 最后由收尾状态机转 Ready
    // (#739 起结算单查询是登录收尾的最后一段, 失败不阻塞 Ready).
    req_qry_instrument();
}

void LoginFlow::on_rsp_qry_instrument(const OnRspQryInstrumentField& f) {
    // 终检发现 1: 陈旧响应防护 — 断连重连后, 旧会话事件队列中的迟到合约查询响应
    // (响应发起时快照的查询代际 ≠ 当前 generation_) 一律丢弃, 防旧 is_last
    // 二次发起查询链 / 旧行污染映射表。
    if (!query_channel_.query_generation_current()) {
        return;
    }
    if (f.request_id != query_channel_.instrument_request_id()) {
        return;  // 迟到 / 重复 / 非本链响应
    }
    // 先处理数据, 再判 is_last (避免 null instrument + is_last 时状态机卡死)
    if (f.instrument) {
        // #578: 合约表存**静态交易规则视图**——交易所 / 最小变动价位 / 品种 / 四个下单量 /
        // is_trading / split_today_yd 全部在装载时一次算好，下单热路径一次查表拿全，零次
        // 交易所判断（ADR 0069 决策 6）。
        InstrumentBrief brief = to_instrument_brief(*f.instrument);
        // #579: 该合约的拍平规则块在此挂上（装载期解析一次）。快照为空时保持 nullptr，
        // 消费方按「无规则」fail-closed。
        if (rules_snapshot_ != nullptr) {
            brief.resolved_rules =
                rules_snapshot_->resolve(brief.product_code, f.instrument->InstrumentID);
        }
        instrument_exchange_map_[f.instrument->InstrumentID] = std::move(brief);
        if (parse_exchange_id(f.instrument->ExchangeID) == Exchange::Unknown) {
            // 白名单判据：未识别交易所按「不支持今昨拆分」处理（split_today_yd 恒 false）。
            // 这里只统计，is_last 时记一条 ERROR —— CTP 新增交易所时整批合约都会命中，
            // 逐行记会把一次登录刷成上万行日志。
            if (unknown_exchange_rows_ == 0) {
                unknown_exchange_first_ = f.instrument->ExchangeID;
            }
            ++unknown_exchange_rows_;
        }
        try {
            // #624 / ADR 0071 决策 5: 持久化合约信息 (供审计/复盘/策略查询) 改**攒批**——
            // 数据行不再逐行 enqueue，而是交 PersistCoordinator 的待写缓冲，
            // `is_last` 时一次性入队整批（为什么必须攒、上限与分批 flush 见该组件）。
            // `sync_instruments_ == false`（默认）时**完全不攒**：合约照常查、照常进内存
            // 合约表（下单要用），只是不落库——避免多账户共享行情写入者时同一
            // `instrument_id` 被写 N 遍、`updated_at` 被反复刷新。
            if (sync_instruments_) {
                persist_.buffer_instrument(to_instrument_record(*f.instrument));
            }
        } catch (const std::exception& e) {
            SPDLOG_ERROR("td instrument persist failed | account={} instrument={} error=\"{}\"",
                         account_id_, f.instrument->InstrumentID, e.what());
        }
        SPDLOG_DEBUG("td instrument | account={} instrument={}", account_id_,
                     f.instrument->InstrumentID);
    } else if (f.rsp_info && f.rsp_info->ErrorID != 0) {
        // CTP 查询失败 (流控超时/权限错误等): pInstrument=null, pRspInfo={ErrorID!=0}
        SPDLOG_ERROR("td qry instrument error | account={} error_id={} error_msg=\"{}\"",
                     account_id_, f.rsp_info->ErrorID,
                     dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg));
        // #624 / ADR 0071 决策 5: **失败路径也 flush** —— 柜台在查询中途报错时，此前攒下的
        // 数据行本身仍然有效（只是这一轮查询没查完），丢掉它们等于白查。
        // 这里与 `notify_instruments_load_failed` 两处都 flush：前者管「错误行不带 is_last、
        // 查询还在继续」，后者管「查询就此终止」的全部四条失败出口（见该函数）。
        // 两处幂等，先到的那次排空、后到的 no-op。
        persist_.flush_instrument_persist_buffer();
    }
    if (f.is_last) {
        query_channel_.finish_instrument_query();  // 本查询收口（无论成功/失败）
        // #578: 未识别交易所的 ERROR 收口（每轮装载一条，见数据行分支的计数）。
        // 判据与白名单同源（parse_exchange_id）：未知交易所的 split_today_yd 恒 false，
        // 即「按不支持今昨拆分处理」，绝不猜。
        if (unknown_exchange_rows_ > 0) {
            SPDLOG_ERROR(
                "td instrument load has unrecognized exchange | account={} exchange={} rows={}",
                account_id_, unknown_exchange_first_, unknown_exchange_rows_);
            reset_unknown_exchange_stats();
        }
        // Ready 后无合约查询发起方 (定向刷新已退役, ADR 0014); 重复/迟到 is_last 一律忽略.
        if (state_machine_.state() != TdState::LoadingInstruments) {
            // #624 / ADR 0071 决策 5: 迟到的 is_last **不得**把缓冲入队 —— 本轮装载早已结束
            // （成功转走或已失败），缓冲里若还有行就是残缺快照，落库只会污染 `updated_at`。
            // 必须先于下面的 flush 清掉（判据是「是不是本轮装载」，不是「有没有数据」）。
            persist_.clear_instrument_persist_buffer();
            SPDLOG_INFO(
                "td qry instrument is_last ignored (not loading) | account={} instrument={}",
                account_id_, f.instrument ? f.instrument->InstrumentID : "");
            return;
        }
        // #624 / ADR 0071 决策 5: **整批入队**。位置是刻意的——(a) 必须排在成功分支的
        // `td instruments loaded` INFO 之前（票面要求「日志出现时数据已入队，不是稍后写」）；
        // (b) 必须排在失败判据之前，才算「失败也 flush」；(c) 必须排在上面那道
        // `!= LoadingInstruments` 守卫之后，否则迟到的 is_last 会把陈旧行入队。
        //
        // **「已入队」≠「已提交到 DB」**：Writer 是独立线程（ADR 0042），本函数返回时这批
        // 任务只在队列里。落盘由登录收尾的 flush 屏障保证（`drive_finalizer` 的 kFlush 阶段，
        // 在转 Ready 之前排空队列并等末批提交）。因此「`td instruments loaded` 瞬间查库」在
        // 极短窗口内可能仍读到旧行数——这是 ADR 0042「持久化降级不得阻塞交易」的既有取舍，
        // 本票不改变它；票面 AC 的「行数已完整」按「入队 + Ready 前屏障提交」口径满足。
        persist_.flush_instrument_persist_buffer();
        // Task 6 (spec §4.2 登录完成协议): 合约加载完成**不立即**转 Ready.
        // 留在 LoadingInstruments (缓冲分支继续生效, CTP 私有流重放期间回报继续进缓冲),
        // 进入登录收尾查询阶段: 发起持仓查询 (CTP 流控 1 次/秒, 串行 -> 资金).
        bool failed = (f.rsp_info && f.rsp_info->ErrorID != 0) || !f.instrument;
        if (failed) {
            // 合约加载失败: 停在 InstrumentsLoadFailed (8/10「合约加载失败」), 不进 Ready (#496).
            // #488: 原因改中文 —— 它会进用户弹窗 (notify_instruments_load_failed)。
            const std::string err =
                f.rsp_info ? std::format("柜台拒绝，错误码 {}：{}", f.rsp_info->ErrorID,
                                         dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg))
                           : std::string("最后一批响应未携带合约数据");
            // is_last 带错误是 instruments_rejected 的三种来源之一 (契约 td-status §2.5);
            // 缺 rsp_info 而只有「无合约数据」也算柜台侧拒绝 (与缺 rsp_info 的通用口径一致)。
            notify_instruments_load_failed(TdFailureCode::InstrumentsRejected, err,
                                           f.rsp_info ? f.rsp_info->ErrorID : -1);
            return;
        }
        // 合约加载成功: 停留在 LoadingInstruments, 发起持仓查询.
        cancel_instruments_load_timer();
        SPDLOG_INFO("td instruments loaded, start login finalize | account={} count={}",
                    account_id_, instrument_exchange_map_.size());
        // ADR 0080 决策 6 + Amend (#792): 合约查询收口进消息中心（INFO / popup=false ——
        // 业务事件, 不打扰）；推送门控见下方 `sync_instruments_` 条件。
        // **不承诺「已写入」**: `sync_instruments` 默认 false 时只查不落库（ADR 0071 决策 5）,
        // 文案只报查询条数。裸 notify_ 站点（与本文件其它直接推送处同形）自带异常兜底。
        // #792: 只在「写入合约字典」开启（`sync_instruments_ == true`）时推送 —— 默认关闭的
        // 账户既不落库、这条「查询到 N 个合约」也没有信息量，不产生这条通知（网关日志里的
        // `td instruments loaded` 仍是完整事件记录）。文案与门控互不耦合：文案本身不带
        // 「已写入」承诺，门控只决定推不推。
        if (notify_ && sync_instruments_) {
            try {
                notify_(
                    DZ_NOTIFY_INFO,
                    instruments_queried_message(display_name(), instrument_exchange_map_.size()),
                    /*popup=*/false);
            } catch (const std::exception& e) {
                SPDLOG_ERROR("td instruments loaded notify failed | account={} error=\"{}\"",
                             account_id_, e.what());
            } catch (...) {
                SPDLOG_ERROR(
                    "td instruments loaded notify failed | account={} error=unknown_exception",
                    account_id_);
            }
        }
        // 日切/重连后的持仓为绝对态: 解除基准就绪标志, 新登录链查询重建基准.
        position_book_.reset_for_login_query();
        // 终检发现 1 (双保险 b): 二次进入收尾前防御性复位收尾状态机 + ok 标志 —
        // 首次登录已 kDone 时 (断连未清残留的任何路径), 重登查询链从 kQueryPosition
        // 重走, 持仓/资金 is_last 的 phase 门才成立。
        finalizer_ = LoginFinalizer{};
        position_book_.req_qry_investor_position();
    }
}

void LoginFlow::on_rsp_qry_settlement_info(const OnRspQrySettlementInfoField& f) {
    // 陈旧响应防护: 断连重连后旧会话迟到的结算单响应按「代际 + request_id」双重丢弃,
    // 与 on_rsp_qry_instrument 同一口径。
    if (!query_channel_.query_generation_current()) {
        return;
    }
    if (query_channel_.settlement_request_id() == 0 ||
        f.request_id != query_channel_.settlement_request_id()) {
        return;  // 迟到 / 重复 / 非本链响应
    }
    // 柜台拒绝 (ErrorID != 0): 非致命失败 —— 本段没有失败态, 照常推进登录收尾
    // (契约 td-status §2.2 / #739)。
    if (f.rsp_info && f.rsp_info->ErrorID != 0) {
        const std::string err = dztrader::to_utf8_from_gbk(f.rsp_info->ErrorMsg);
        SPDLOG_WARN("td qry settlement info rejected | account={} error_id={} error=\"{}\"",
                    account_id_, f.rsp_info->ErrorID, err);
        on_settlement_query_failed("counter_rejected");
        return;
    }
    if (f.settlement_info) {
        const CThostFtdcSettlementInfoField& info = *f.settlement_info;
        // Content 是**分片**：按柜台 SequenceNo 累积原始字节，is_last 时稳定排序拼接、
        // 再统一转 UTF-8。不能逐片转码 —— 分片按字节切，GBK 多字节字符会被切在边界上。
        settlement_content_.add(info.SequenceNo, std::string(info.Content));
        // 柜台元数据：各片通常一致，以最后一片为准（日期取首个非空 TradingDay）。
        if (settlement_trading_day_.empty() && info.TradingDay[0] != '\0') {
            settlement_trading_day_ = info.TradingDay;
        }
        settlement_broker_id_ = info.BrokerID;
        settlement_currency_id_ = info.CurrencyID;
        settlement_id_ = info.SettlementID;
        settlement_sequence_no_ = info.SequenceNo;
    }
    if (!f.is_last) {
        return;
    }
    cancel_settlement_query_watchdog();
    query_channel_.finish_settlement_query();
    // is_last: 拼接完整原文并归档（同账户同日重登覆盖为最新一份, PK upsert）。
    const std::string raw_text = settlement_content_.text();
    std::string statement_day = settlement_trading_day_;
    if (statement_day.empty() && trading_day_ > 0) {
        // 柜台没给 TradingDay（理论不该发生）→ 回落会话交易日, 保证主键可用。
        statement_day = format_day_text(trading_day_);
    }
    if (raw_text.empty()) {
        SPDLOG_INFO("td settlement statement empty, nothing archived | account={}", account_id_);
    } else if (statement_day.size() != 8) {
        // 日期不可用时不落库：用伪造日期覆盖主键比少一份归档更危险（fail-closed）。
        SPDLOG_WARN("td settlement statement skipped, trading day unusable | account={} day=\"{}\"",
                    account_id_, statement_day);
    } else {
        SettlementStatementRecord rec{};
        std::copy_n(statement_day.c_str(), 9, rec.date);  // "YYYYMMDD" + '\0'
        rec.content = dztrader::to_utf8_from_gbk(raw_text);
        rec.seq = settlement_sequence_no_;
        // ext = 柜台诊断元数据（内容只给人看，读端不解析；契约 td-data-sync §4）。
        rec.ext = nlohmann::json{{"settlement_id", settlement_id_},
                                 {"broker_id", settlement_broker_id_},
                                 {"currency_id", settlement_currency_id_},
                                 {"fragments", settlement_content_.fragment_count()}}
                      .dump();
        persist_.persist_settlement_statement(std::move(rec));
        SPDLOG_INFO("td settlement statement archived | account={} date={} bytes={} fragments={}",
                    account_id_, statement_day, settlement_content_.text().size(),
                    settlement_content_.fragment_count());
    }
    // 该段非致命: 成功也走同一条收尾推进 (重放 -> flush -> Ready)。
    finalizer_.on_settlement_done();
    finalize_login();
}

void LoginFlow::on_rsp_qry_investor_position(const OnRspQryInvestorPositionField& f) {
    try {
        if (position_book_.handle_query_response(f)) {
            req_qry_trading_account();
        }
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td on_rsp_qry_investor_position failed | account={} error=\"{}\"",
                     account_id_, e.what());
    }
}

void LoginFlow::on_login_account_query_last() {
    cancel_account_query_watchdog();
    query_channel_.finish_login_account_query();  // 本查询收口（无论成功/失败）
    // 资金查询完成 -> 进入收尾序列 (replay -> flush -> ready), 由 drive_finalizer 推进.
    // 幂等防御: 超时/失败路径已推进过 kQueryAccount 时, 迟到的 is_last 不再重复收尾.
    if (finalizer_.phase() == Phase::kQueryAccount) {
        finalizer_.on_account_done();
        finalize_login();
    }
}

// === 回放缓冲（LoadingInstruments 期间缓冲回报） ===
void LoginFlow::buffer_order_rpt(const OnRtnOrderField& f) {
    if (buffered_orders_.size() >= kMaxBuffered) {
        buffered_orders_.pop_front();
        SPDLOG_ERROR("td buffer overflow, drop oldest order | account={}", account_id_);
    }
    buffered_orders_.push_back(f);
}

void LoginFlow::buffer_trade_rpt(const OnRtnTradeField& f) {
    if (buffered_trades_.size() >= kMaxBuffered) {
        buffered_trades_.pop_front();
        SPDLOG_ERROR("td buffer overflow, drop oldest trade | account={}", account_id_);
    }
    buffered_trades_.push_back(f);
}

bool LoginFlow::begin_report_replay() {
    if (buffered_orders_.empty() && buffered_trades_.empty()) return false;
    SPDLOG_INFO("td replay buffered | account={} orders={} trades={}", account_id_,
                buffered_orders_.size(), buffered_trades_.size());
    // Task 6: 重放发生在状态机转 Ready 之前 (flush 屏障前), 状态仍是
    // LoadingInstruments, on_rtn_order/on_rtn_trade 会走缓冲分支把回报重新入缓冲.
    // 置 replaying_ 标志使缓冲分支放行, 重放完清除.
    replaying_ = true;
    return true;
}

// ============================================================================
// 内部辅助: CTP 请求
// ============================================================================

void LoginFlow::req_authenticate() {
    CThostFtdcReqAuthenticateField f{};
    copy_string(f.BrokerID, broker_id_.c_str(), true);
    fill_account_id(f.UserID, sizeof(f.UserID), account_id_);
    copy_string(f.AppID, app_id_.c_str(), true);
    copy_string(f.AuthCode, auth_code_.c_str(), true);
    int ret = api_->ReqAuthenticate(&f, ++request_id_);
    if (ret != 0) {
        SPDLOG_ERROR("td req authenticate failed | account={} ret={}", account_id_, ret);
        return;
    }
    state_machine_.on_req_authenticate();
    // 认证超时（生产 10s；测试可缩短到 0 走真 TimerQueue 回调）
    uint64_t gen = generation_;
    login_timer_id_ = timer_queue_.schedule_after(auth_timeout_, [this, gen]() {
        if (gen != generation_) return;
        on_auth_timeout();
    });
}

void LoginFlow::on_auth_timeout() {
    // 生产由 TimerQueue 在 10s 后回调; 测试经 expire_auth_timeout_for_test 注入同一收口.
    // 已离开 Authenticating (响应已到 / 已断线 / 已登出) 时忽略迟到超时: 此时弹窗对不上
    // 界面状态, 也不该把已前进的链硬拽回失败态。
    if (state_machine_.state() != TdState::Authenticating) return;
    SPDLOG_ERROR("td authenticate timeout | account={}", account_id_);
    // #489 并入 #494: 超时与柜台拒绝同等对待 (ADR 0059 决策 5) —— 同一失败态、
    // 同一 last_error 写入、同一条通知出口, 只靠 code 区分。
    notify_auth_failed(TdFailureCode::AuthTimeout, "10 秒内未收到柜台的认证响应");
}

void LoginFlow::push_notification(const std::optional<TdNotification>& notif,
                                  const std::string& message,
                                  std::string_view prose) {
    push_session_notification(notif, message, prose, account_id_, notify_);
}

void LoginFlow::notify_auth_failed(TdFailureCode code, const std::string& reason, int error_id) {
    // #489 并入 #494: 认证失败的两处调用点 (响应被拒 / 10 秒超时) 此前都丢弃状态机返回值,
    // 账户静默停在 2/10「已连接」。现在统一走本出口: 转状态 (停在 AuthFailed 3/10) +
    // 写 last_error + 弹窗, 与 #407 / #488 同类缺陷的处置一致。
    // 先转状态再通知 (与 md 一致): last_error 与状态在同一次转移写出 (ADR 0059 决策 2)。
    // #808: 锁号三码 (75 / 143 / 4060) 命中时改用「已停止自动重试, 需人工检查配置」——
    // 进程级锁号标记会拦下后续自动登录/恢复 (#791), 说成「下一个登录时刻自动恢复」是错的。
    const auto notif = state_machine_.on_authenticate_failed(code, reason, error_id);
    push_notification(notif, auth_failed_message(code, reason, td_is_login_lockout_error(error_id)),
                      "td auth failed notify failed");
}

void LoginFlow::notify_login_failed(TdFailureCode code, const std::string& reason, int error_id) {
    // 先转状态 (停在 LoginFailed 5/10) + 写 last_error, 再通知 —— 与 md 的
    // 「先 set_last_error + set_state, 再返回通知」时序一致.
    // #808: 锁号三码判定同 notify_auth_failed (登录失败侧是 75「连续登录失败次数超限」/
    // 143「IP 被禁止登入」); 其余失败走通用「下一个登录时刻自动恢复」口径。
    const auto notif = state_machine_.on_login_failed(code, reason, error_id);
    push_notification(notif,
                      login_failed_message(code, reason, td_is_login_lockout_error(error_id)),
                      "td login failed notify failed");
}

void LoginFlow::notify_settlement_confirm_failed(TdFailureCode code,
                                                 const std::string& reason,
                                                 int error_id) {
    // #488: 与 notify_login_failed 同结构 —— 先收定时器, 再转状态 (停在失败态), 再通知.
    // 看门狗收口在失败出口统一取消: 每个调用点各写一遍只会漏一处 (此前 5 个调用点
    // 全部丢弃状态机返回值, 失败无痕)。
    cancel_settlement_confirm_timer();
    // 出链即作废 (#790 起响应接受不再依赖 request_id; 保留清零用于在途判定与错误响应归位)。
    settlement_confirm_request_id_ = 0;
    settlement_confirm_attempts_ = 0;
    const auto notif = state_machine_.on_settlement_confirm_failed(code, reason, error_id);
    // #808: 后段失败本不该带锁号, 但进程级标记按五个失败态的 last_error.error_id 观察 (#791),
    // 文案与标记必须同源 —— 命中锁号三码时改说「已停止自动重试」。
    push_notification(
        notif, settlement_confirm_failed_message(reason, td_is_login_lockout_error(error_id)),
        "td settlement confirm failed notify failed");
}

void LoginFlow::notify_instruments_load_failed(TdFailureCode code,
                                               const std::string& reason,
                                               int error_id) {
    // #488: 同上 —— 收定时器 + 转状态 + 通知. #496 起 on_instruments_load_failed 停在
    // InstrumentsLoadFailed (8/10「合约加载失败」), 不再回退 LoggedIn 这个正常中间态,
    // 且不会有下一次尝试 —— 不上浮就是静默卡住.
    cancel_instruments_load_timer();
    // #624 / ADR 0071 决策 5: **失败路径也 flush**。四条失败出口全部经本函数收口
    // （发送被拒 / OnRspError 错误响应 / is_last 带错误 / 看门狗超时），因此在这里排空
    // 已攒的行最稳：写在一个出口，就不会有某条失败路径漏掉「数据本身有效」的那批行。
    // 幂等——成功路径的 is_last 与「中途错误行」已经排空时这里是 no-op。
    // 与状态转移无顺序耦合：flush 只碰持久化队列，不改状态机。
    persist_.flush_instrument_persist_buffer();
    const auto notif = state_machine_.on_instruments_load_failed(code, reason, error_id);
    push_notification(
        notif, instruments_load_failed_message(code, reason, td_is_login_lockout_error(error_id)),
        "td instruments load failed notify failed");
}

void LoginFlow::req_login() {
    CThostFtdcReqUserLoginField f{};
    copy_string(f.BrokerID, broker_id_.c_str(), true);
    fill_account_id(f.UserID, sizeof(f.UserID), account_id_);
    copy_string(f.Password, password_.c_str(), true);
    int ret = api_->ReqUserLogin(&f, ++request_id_);
    if (ret != 0) {
        // #495: 发送被拒也是登录段的一种失败 —— 此前只记日志后 return, 状态停在
        // Authenticated(4)/Connected(2)、定时器未武装, 账户静默卡在链上, 而前端清 pending
        // 的唯一主信号是 last_error 新身份, 这条路径永不产生 → 只能等 45s 兜底。
        // 与结算确认发送被拒同一处置 (notify_settlement_confirm_failed)。
        // 先转 LoggingIn 再走失败出口: 失败出口只在 LoggingIn 有效 (与其它四条路径同一条缝)。
        // ret 是 CTP API 返回码 (-1 网络 / -2 未登录 / -3 流控), 不是柜台裁决 —— 文案不写
        // 「柜台拒绝」, 码也用独立的 login_send_failed (不与 login_rejected 混同)。
        SPDLOG_ERROR("td req login failed | account={} ret={}", account_id_, ret);
        state_machine_.on_req_login();
        notify_login_failed(TdFailureCode::LoginSendFailed,
                            std::format("发送登录请求失败（ret={}）", ret));
        return;
    }
    state_machine_.on_req_login();
    // 登录超时（生产 10s；测试可缩短到 0 走真 TimerQueue 回调）
    uint64_t gen = generation_;
    login_timer_id_ = timer_queue_.schedule_after(login_timeout_, [this, gen]() {
        if (gen != generation_) return;
        on_login_timeout();
    });
}

void LoginFlow::on_login_timeout() {
    // 生产由 TimerQueue 在 10s 后回调; 测试经 expire_login_timeout_for_test 注入同一收口.
    // 已离开 LoggingIn (响应已到 / 已断线 / 已登出) 时忽略迟到超时: 此时弹窗对不上
    // 界面状态, 也不该把已前进的链硬拽回失败态。
    if (state_machine_.state() != TdState::LoggingIn) return;
    SPDLOG_ERROR("td login timeout | account={}", account_id_);
    // 超时与柜台拒绝同等对待 (ADR 0059 决策 5): 同一失败态、同一 last_error 写入,
    // 只靠 code 区分。
    notify_login_failed(TdFailureCode::LoginTimeout, "10 秒内未收到柜台的登录响应");
}

void LoginFlow::req_settlement_confirm() {
    // #488: 先转状态再发送 —— 发送被拒与响应失败/超时从同一状态 (Confirming) 出链,
    // 失败出口因此唯一 (notify_settlement_confirm_failed)。此前 ret != 0 只记日志:
    // 状态停在 LoggedIn、回调永不到来, 账户静默停在 6/10。
    (void)state_machine_.on_req_settlement_confirm();
    if (state_machine_.state() != TdState::Confirming) {
        // on_req_settlement_confirm() 只在状态非 LoggedIn 时拒绝转移 (已由状态机记 WARN)。
        // 此时不发送, 免得响应回来没有归属。
        SPDLOG_WARN("td settlement confirm skipped | account={} state={}", account_id_,
                    magic_enum::enum_name(state_machine_.state()));
        return;
    }
    // #790: 进入确认段的一次性收口 —— 重试预算与「会话代际」快照只在首次发送前重置;
    // 超时重发复用同一预算与同一代际 (重发不是新会话, 迟到成功响应仍要接受)。
    settlement_confirm_attempts_ = 0;
    settlement_confirm_generation_ = generation_;
    send_settlement_confirm_request();
}

void LoginFlow::send_settlement_confirm_request() {
    // #488 看门狗: 柜台不回 OnRspSettlementInfoConfirm 时状态机会停在 Confirming (7/10)。
    // 时长依据见 kSettlementConfirmTimeout (实测该响应 13.5s / 4.3s, 留 4.4 倍余量)。
    // **排在发送之前**: 发送本身也可能抛 (SDK), 那一刻状态已是 Confirming,
    // 若不先武装看门狗就会留下「无定时器、无回调」的永久 Confirming —— 正是本票要消灭的形态。
    // #790: 每次尝试各武装一条; 调用方保证先取消上一条已消费的定时器。
    uint64_t gen = generation_;
    std::weak_ptr<void> weak = alive_token_;
    settlement_confirm_timer_id_ =
        timer_queue_.schedule_after(settlement_confirm_timeout_, [this, weak, gen]() {
            // 未跟踪的回调先查存活令牌: logout 会 erase 会话, 不查就 UAF。
            if (weak.expired()) return;
            if (gen != generation_) return;  // 断线重连后旧代际的回调作废
            on_settlement_confirm_timeout();
        });
    // #790: 结算确认不属于查询链, 但它的在途号是 OnRspError 路由的一项。断线自动重连后
    // `generation_` 已自增而查询代际仍是上一代的查询快照 —— `on_rsp_error` 的
    // 「旧代际错误一律丢弃」守卫会把新链这条结算确认错误整条吞掉 (错误码丢失, 只剩看门狗
    // 两次超时后的降级标记)。发送时同步查询代际, 让该守卫对本次尝试生效 (本函数与各查询
    // 发送点同口径: 查询代际 = 发起时的 generation_)。
    query_channel_.snapshot_query_generation();
    CThostFtdcSettlementInfoConfirmField f{};
    copy_string(f.BrokerID, broker_id_.c_str(), true);
    fill_account_id(f.InvestorID, sizeof(f.InvestorID), account_id_);
    ++settlement_confirm_attempts_;
    settlement_confirm_request_id_ = ++request_id_;
    int ret = api_->ReqSettlementInfoConfirm(&f, settlement_confirm_request_id_);
    if (ret != 0) {
        SPDLOG_ERROR("td req settlement confirm failed | account={} attempt={} ret={}", account_id_,
                     settlement_confirm_attempts_, ret);
        // ret 是 CTP API 返回码 (-1 网络 / -2 未登录 / -3 流控), 不是柜台裁决 —— 文案不写成
        // 「柜台拒绝」。码仍归 settlement_rejected: 契约 td-status §2.5 把「发送被拒」与
        // 「柜台拒绝」并列为同一码 (用户看到的是同一件事: 这次确认被拒了)。
        // 看门狗由统一失败出口取消。
        notify_settlement_confirm_failed(TdFailureCode::SettlementRejected,
                                         std::format("发送结算单确认请求失败（ret={}）", ret));
        return;
    }
    // #790 AC: 发送成功必须有日志 —— 出问题时据此区分「没发出」与「柜台没回」。
    // 此前成功分支一行日志都没有, 实测现场只能靠「超时了」反推。
    SPDLOG_INFO("td settlement confirm sent | account={} request_id={} attempt={} timeout_s={}",
                account_id_, settlement_confirm_request_id_, settlement_confirm_attempts_,
                settlement_confirm_timeout_.count());
}

void LoginFlow::on_settlement_confirm_timeout() {
    // 生产路径由 TimerQueue 在 settlement_confirm_timeout_ 后回调; 测试经
    // expire_settlement_confirm_timeout_for_test 直接注入同一收口, 或用 0 延迟时长 +
    // TimerQueue::tick() 走真回调 (都不 sleep)。
    // 迟到超时 (响应已到 / 已断线 / 已登出) 一律忽略: 状态已离开 Confirming,
    // 此时重发/继续登录都会与界面状态对不上。
    if (state_machine_.state() != TdState::Confirming) return;
    // 本回调已消费; 先清 id, 重发路径会重新武装 (不先清会让 id 卡在非零状态)。
    cancel_settlement_confirm_timer();
    // #790: 第一次超时不判失败 —— 实测柜台成功响应可能晚于 60 秒看门狗 (75–199 秒),
    // 直接转失败态会让「柜台其实确认成功」永久停在失败。重发一次, 且重发期间仍接受
    // 同一会话代际 + 同一会话交易日的成功响应。
    if (settlement_confirm_attempts_ < kSettlementConfirmMaxAttempts) {
        SPDLOG_WARN("td settlement confirm timeout, resending | account={} attempt={} timeout_s={}",
                    account_id_, settlement_confirm_attempts_, settlement_confirm_timeout_.count());
        send_settlement_confirm_request();
        return;
    }
    // #790: 两次皆无响应 —— 继续登录, 但**不伪装成正常就绪**: 置状态帧的显式标记
    // (settlement_unconfirmed), 不写 last_error (那是「上次失败」语义)。
    SPDLOG_WARN("td settlement confirm unconfirmed, continuing login | account={} attempts={}",
                account_id_, settlement_confirm_attempts_);
    settlement_confirm_request_id_ = 0;
    (void)state_machine_.on_settlement_unconfirmed();
    req_qry_instrument();
}

void LoginFlow::req_qry_instrument() {
    // ADR 0055: 查询通道闸门（登录链三查询与运行期资金刷新共用）。
    if (query_channel_.defer_query_if_pacer_busy(
            [this]() {
                if (state_machine_.state() == TdState::LoadingInstruments) {
                    req_qry_instrument();
                }
            },
            "instrument")) {
        return;
    }
    // C2: 查询全部合约, 填充 instrument_exchange_map_ (设计 §7.2)
    // #578: 两条装载期 map 默认零桶，逐条插入 17465 行会反复 rehash；装载前一次性预留
    // （clear() 不缩桶，重连后为 no-op）。容量依据见 kInstrumentReserve。
    instrument_exchange_map_.reserve(kInstrumentReserve);
    position_book_.reserve_holdings(kInstrumentReserve);
    // #578: 未识别交易所统计按「本轮装载」重新开始（流控重试会重发全部合约行）。
    reset_unknown_exchange_stats();
    // #624 / ADR 0071 决策 5: 待写缓冲也按「本轮装载」重新开始 —— 流控重试会**重发全部合约
    // 行**（`-3` 分支 1.5s 后重发），若上一轮残缺批次还留在缓冲里，重发会把同一批行再攒一遍，
    // 落库后同键 upsert 虽不产生重复行，但 `updated_at` 会被无谓推进、缓冲也会翻倍。
    // 这里只是**清空**，不 flush：残缺批次的行会在本次重发里重新攒齐后由 is_last 一次性入队。
    persist_.clear_instrument_persist_buffer();
    // 发送节奏 / 在途号 / 查询代际经查询通道（#977）。
    int ret = query_channel_.send_instrument_query();
    if (ret != 0) {
        if (ret == -3) {
            // I3: 流控 (-3), 1.5s 后重试 (参考 mdctp 流控队列模式)
            SPDLOG_WARN("td qry instrument flow control, retry in 1.5s | account={}", account_id_);
            // #508: 流控重试也属于「加载合约」这一段过程, 必须保证看门狗在场——
            // 漏武装时持续流控会让账户永久停在 8/10（既不失败也不就绪）。
            // 幂等: 已经在计时就不重置 deadline, 防止无限流控靠重试续命。
            arm_instruments_load_watchdog();
            uint64_t gen = generation_;
            std::weak_ptr<void> weak = alive_token_;
            timer_queue_.schedule_after(std::chrono::milliseconds(1500), [this, weak, gen]() {
                if (weak.expired()) return;
                if (gen != generation_) return;
                if (state_machine_.state() == TdState::LoadingInstruments) {
                    req_qry_instrument();
                }
            });
            return;
        }
        // C2: 非 -3 错误, 停在 InstrumentsLoadFailed (8/10「合约加载失败」), 不进 Ready (#496);
        // #488 失败原因上浮 UI。
        // ret 是 CTP API 返回码 (-1 网络 / -2 未登录 / -3 流控), 不是柜台裁决。
        // instruments_rejected 的第一种来源 = 查询发送被拒 (契约 td-status §2.5)。
        SPDLOG_ERROR("td req qry instrument failed | account={} ret={}", account_id_, ret);
        notify_instruments_load_failed(TdFailureCode::InstrumentsRejected,
                                       std::format("发送合约查询请求失败（ret={}）", ret));
        return;
    }
    // I2: 排定 5 分钟超时, 防止 CTP 长期不回 is_last 导致卡死 (设计 §2.4.1)
    arm_instruments_load_watchdog();
}

// === 登录收尾：结算单查询 (#739, 契约 td-status §2.2 / td-data-sync §4) ===
void LoginFlow::begin_settlement_query() {
    // 登录收尾进入结算单查询段 (#739): 状态机 LoadingInstruments -> QueryingSettlement
    // (9/10「查询结算单...」). 与持仓/资金查询同为登录链查询, 共用同一条 pacer 闸门。
    if (state_machine_.state() == TdState::LoadingInstruments) {
        (void)state_machine_.on_req_settlement_query();
    }
    settlement_query_retries_ = 0;
    req_qry_settlement_info();
}

void LoginFlow::req_qry_settlement_info() {
    // ADR 0055: 查询通道闸门 —— 与合约/持仓/资金查询共用「在途 1 笔 + 最小发送间隔」。
    if (query_channel_.defer_query_if_pacer_busy(
            [this]() {
                if (state_machine_.state() == TdState::QueryingSettlement) {
                    req_qry_settlement_info();
                }
            },
            "settlement")) {
        return;
    }
    // 交易接口缺失 = 环境异常：按非致命失败收口（结算单查询失败不影响登录）。
    if (api_ == nullptr) {
        on_settlement_query_failed("api_not_available");
        return;
    }
    // 新一轮查询: 清掉流控重试轮次可能残留的分片与元数据.
    settlement_content_.clear();
    settlement_trading_day_.clear();
    settlement_broker_id_.clear();
    settlement_currency_id_.clear();
    settlement_id_ = 0;
    settlement_sequence_no_ = 0;
    // 发送节奏 / 在途号 / 查询代际经查询通道（#977）；TradingDay 留空 = 查询柜台当前交易日。
    int ret = query_channel_.send_settlement_query();
    if (ret != 0) {
        if (ret == -3 && settlement_query_retries_ < kSettlementQueryMaxFlowControlRetries) {
            // 流控 (-3): 1.5s 后重发（与合约查询同一形态）。看门狗幂等 ——
            // 流控重试不续命，整段仍受 10s 上限封顶。
            ++settlement_query_retries_;
            query_channel_.finish_settlement_query();
            SPDLOG_WARN("td qry settlement info flow control, retry in 1.5s | account={} retry={}",
                        account_id_, settlement_query_retries_);
            arm_settlement_query_watchdog();
            uint64_t gen = generation_;
            std::weak_ptr<void> weak = alive_token_;
            timer_queue_.schedule_after(std::chrono::milliseconds(1500), [this, weak, gen]() {
                if (weak.expired()) return;
                if (gen != generation_) return;
                // 断连 / 已收尾时不再重试 (与持仓查询重试同一道防御).
                if (state_machine_.state() == TdState::QueryingSettlement) {
                    req_qry_settlement_info();
                }
            });
            return;
        }
        // 非 -3 或重试预算用尽: 非致命失败, WARN + 通知后照常收尾 (#739).
        // 日志只写英文码（AGENTS §四）；中文原因只进用户可见的通知正文。
        SPDLOG_WARN("td qry settlement info send rejected | account={} ret={}", account_id_, ret);
        on_settlement_query_failed("send_rejected");
        return;
    }
    arm_settlement_query_watchdog();
}

void LoginFlow::on_settlement_query_failed(std::string_view reason) {
    // 幂等: 超时、OnRspError 与迟到响应可能先后到达, 只收口一次。
    if (finalizer_.phase() != Phase::kQuerySettlement) {
        return;
    }
    cancel_settlement_query_watchdog();
    query_channel_.finish_settlement_query();
    // #739 / 契约 td-status §2.2: **非致命** —— 结算单归档不影响交易, 只记 WARN + 一条
    // popup=false 通知（消息中心可见、不打扰盯盘）, 然后照常进入重放/flush/Ready。
    SPDLOG_WARN("td settlement info query failed, continuing login | account={} reason={}",
                account_id_, reason);
    if (notify_) {
        try {
            notify_(DZ_NOTIFY_WARN, "结算单查询失败，不影响登录", /*popup=*/false);
        } catch (const std::exception& e) {
            SPDLOG_ERROR("td settlement query failed notify failed | account={} error=\"{}\"",
                         account_id_, e.what());
        } catch (...) {
            SPDLOG_ERROR(
                "td settlement query failed notify failed | account={} error=unknown_exception",
                account_id_);
        }
    }
    finalizer_.on_settlement_done();
    finalize_login();
}

void LoginFlow::arm_settlement_query_watchdog() {
    // 幂等: 已在计时就不动 deadline —— 看门狗量的是整段查询过程, 流控 -3 重试不续命。
    if (settlement_query_timer_id_ != 0) {
        return;
    }
    uint64_t gen = generation_;
    settlement_query_timer_id_ =
        timer_queue_.schedule_after(settlement_query_timeout_, [this, gen]() {
            // 先清 id: 本回调已消费, 无论后续是否收口都不能让 id 卡在非零状态。
            settlement_query_timer_id_ = 0;
            if (gen != generation_) return;
            if (state_machine_.state() != TdState::QueryingSettlement) return;
            SPDLOG_WARN("td qry settlement info timeout | account={} timeout_s={}", account_id_,
                        settlement_query_timeout_.count());
            on_settlement_query_failed("query_timeout");
        });
}

void LoginFlow::cancel_settlement_query_watchdog() {
    if (settlement_query_timer_id_ != 0) {
        timer_queue_.cancel(settlement_query_timer_id_);
        settlement_query_timer_id_ = 0;
    }
}

void LoginFlow::cancel_connect_timer() {
    if (connect_timer_id_ != 0) {
        timer_queue_.cancel(connect_timer_id_);
        connect_timer_id_ = 0;
    }
}

void LoginFlow::req_qry_trading_account() {
    // Task 6 (spec §4.2 登录收尾): 持仓完成后发起资金查询 (CTP 流控串行).
    // 交易接口缺失 = 环境异常：按失败降级（资金查询失败不阻塞 Ready）。
    if (api_ == nullptr) {
        cancel_account_query_watchdog();
        finalizer_.on_account_failed();
        finalize_login();
        return;
    }
    // ADR 0055: 查询通道闸门（不足最小间隔时延后到合法时刻再发）。
    if (query_channel_.defer_query_if_pacer_busy(
            [this]() {
                if (state_machine_.state() == TdState::LoadingInstruments &&
                    finalizer_.phase() == Phase::kQueryAccount) {
                    req_qry_trading_account();
                }
            },
            "trading_account")) {
        return;
    }
    // 发送节奏 / 在途号 / 查询代际经查询通道（#977）。
    int ret = query_channel_.send_login_trading_account_query();
    if (ret != 0) {
        if (ret == -3) {
            SPDLOG_WARN("td qry account flow control, retry in 1.5s | account={}", account_id_);
            // #508: 与合约查询同型——流控重试路径也必须保证收尾看门狗在场,
            // 否则持续流控会让账户永久停在 8/10（既不失败也不就绪）。
            arm_account_query_watchdog();
            uint64_t gen = generation_;
            std::weak_ptr<void> weak = alive_token_;
            timer_queue_.schedule_after(std::chrono::milliseconds(1500), [this, weak, gen]() {
                if (weak.expired()) return;
                if (gen != generation_) return;
                if (finalizer_.phase() == Phase::kQueryAccount) {
                    req_qry_trading_account();
                }
            });
            return;
        }
        SPDLOG_ERROR("td req qry account failed | account={} ret={}", account_id_, ret);
        cancel_account_query_watchdog();
        finalizer_.on_account_failed();
        finalize_login();
        return;
    }
    // 超时兜底: 登录阶段 5 分钟 (查询只在登录收尾链发起).
    arm_account_query_watchdog();
}

void LoginFlow::arm_account_query_watchdog() {
    // 与合约看门狗同型：量的是整段查询过程，多次流控重试不续命。
    // 用本会话独占的 timer id（不是 TimerQueue tag）：队列进程级共享、一进程多账户，
    // tag 全局唯一会让第二个账户的武装被静默忽略，等于没有看门狗（#508 审查发现）。
    if (account_query_timer_id_ != 0) {
        return;
    }
    uint64_t gen = generation_;
    std::weak_ptr<void> weak = alive_token_;
    account_query_timer_id_ =
        timer_queue_.schedule_after(trading_account_query_timeout_, [this, weak, gen]() {
            // 先查存活令牌：会话已销毁时 `this` 不可再解引用（写成员也是 UAF）。
            // 会话析构/disconnect 会先 cancel，这里只是兜底。
            if (weak.expired()) return;
            // 再清 id：本回调已消费，无论后续是否收口都不能让 id 卡在非零状态
            account_query_timer_id_ = 0;
            if (gen != generation_) return;
            if (state_machine_.state() == TdState::LoadingInstruments &&
                finalizer_.phase() == Phase::kQueryAccount) {
                SPDLOG_ERROR("td qry account timeout, degrade | account={}", account_id_);
                query_channel_.finish_login_account_query();
                finalizer_.on_account_failed();
                finalize_login();
            }
        });
}

void LoginFlow::cancel_account_query_watchdog() {
    if (account_query_timer_id_ != 0) {
        timer_queue_.cancel(account_query_timer_id_);
        account_query_timer_id_ = 0;
    }
}

void LoginFlow::drive_finalizer() {
    // 登录收尾状态机线性推进 (spec §4.2).
    // 每个阶段动作完成后调 next() 取下一阶段; 未满足前置时 next() 停留.
    // 查询阶段由 SPI 回调驱动: 资金 is_last 处 on_account_done 已使 phase 进入
    // kReplay, 随后 finalize_login() 由此推进 replay -> flush -> ready.
    while (finalizer_.phase() != Phase::kDone) {
        switch (finalizer_.phase()) {
            case Phase::kQueryPosition:
            case Phase::kQueryAccount:
                // 查询阶段由 SPI 回调 (on_rsp_qry_* is_last/失败) 驱动, 这里不推进.
                return;
            case Phase::kQuerySettlement:
                // #739: 结算单查询 —— 状态机进 QueryingSettlement (9/10) 并发起查询;
                // 收口由 SPI 回调 / 看门狗 / 发送失败驱动 (都调 on_settlement_done 后
                // 再回到本函数继续 kReplay -> kFlush -> kReady)。**非致命**: 失败不改变
                // 收尾路径 (契约 td-status §2.2)。
                begin_settlement_query();
                return;
            case Phase::kReplay:
                // 缓冲重放 + 待推委托 flush 属订单域（#979 前由组合根注入步骤执行）：
                // 重放转发的新委托只进了待推队列；在 flush 屏障与 Ready / 重推之前
                // 完成取号、写帧、落库（契约 td-data-sync §4：persist flush → Ready → 重推）。
                replay_reports_();
                break;
            case Phase::kFlush:
                // flush 屏障（#643 / ADR 0073 决策 6）：拆库后单个哨兵不再覆盖合约字典，
                // 必须等**两个写入者**都排空且末批提交后才转 Ready；两个哨兵并行等待，
                // 总超时仍是 5 s（串行最坏 2×5 s，登录速度直接翻倍）。
                // 登录不在 30μs 热路径, 几 ms 可接受; 5s 超时兜底 (超时仍继续, 不阻塞
                // Ready; ADR 0042 §5) —— 超时的 ERROR 通知由 run_flush_barrier 统一发出.
                (void)persist_.run_login_flush_barrier(kLoginFlushTotalTimeout);
                break;
            case Phase::kReady:
                // flush 屏障已放行 (成功提交或超时降级). Ready 语义 = 登录完成、可交易,
                // 不承诺 DB 稳定 (ADR 0042 §5). 状态机翻转 Ready (设计 §5.8);
                // handler 返回后 TdApi 检测 Ready 翻转 -> 广播 2018.
                // #739: 走完结算单查询段后状态是 QueryingSettlement; 由
                // on_settlement_query_done() 转 Ready (并清 last_error)。
                if (state_machine_.state() == TdState::QueryingSettlement) {
                    // 返回值刻意丢弃（ADR 0080 决策 5）：「交易就绪」与「登录成功」合并为
                    // 一条，登录成功时已推送；这里再发一条高度重复的 INFO 只是刷屏。
                    (void)state_machine_.on_settlement_query_done();
                    // #933：进入 Ready 时首查一次转账流水（不加入登录状态机/收尾链；
                    // 失败非致命，不改账户状态）。
                    if (state_machine_.state() == TdState::Ready) {
                        query_channel_.mark_transfer_serials_dirty();
                    }
                }
                break;
            case Phase::kDone:
                return;
        }
        (void)finalizer_.next();
    }
}

void LoginFlow::finalize_login() {
    // 持仓查询成功 + 资金查询完结后才进入收尾序列. 防御: 未达前置时 no-op
    // (持仓查询重试耗尽时 can_reach_ready() 恒 false → 不转 Ready).
    if (!finalizer_.can_reach_ready()) {
        return;
    }
    drive_finalizer();
}

void LoginFlow::cancel_login_timer() {
    if (login_timer_id_ != 0) {
        timer_queue_.cancel(login_timer_id_);
        login_timer_id_ = 0;
    }
}

void LoginFlow::cancel_settlement_confirm_timer() {
    if (settlement_confirm_timer_id_ != 0) {
        timer_queue_.cancel(settlement_confirm_timer_id_);
        settlement_confirm_timer_id_ = 0;
    }
}

void LoginFlow::cancel_instruments_load_timer() {
    if (instruments_load_timer_id_ != 0) {
        timer_queue_.cancel(instruments_load_timer_id_);
        instruments_load_timer_id_ = 0;
    }
}

void LoginFlow::arm_instruments_load_watchdog() {
    // 幂等: 已在计时就不动 deadline —— 看门狗量的是整段加载过程, 不是单次请求。
    // 每条重试路径都调它（首次发送 / 流控 -3 重发）不会把 5 分钟往后推。
    if (instruments_load_timer_id_ != 0) {
        return;
    }
    uint64_t gen = generation_;
    instruments_load_timer_id_ =
        timer_queue_.schedule_after(instruments_load_timeout_, [this, gen]() {
            // 先清 id：本回调已消费，无论后续是否收口都不能让 id 卡在非零状态
            // （否则同一会话下一次登录的武装会被幂等守卫吞掉）。
            instruments_load_timer_id_ = 0;
            if (gen != generation_) return;
            if (state_machine_.state() == TdState::LoadingInstruments) {
                SPDLOG_ERROR("td instruments load timeout | account={} timeout_s={}", account_id_,
                             instruments_load_timeout_.count());
                query_channel_.finish_instrument_query();
                // #488: 原因改中文 —— 它会进用户弹窗。时长随实际配置, 与看门狗同源。
                notify_instruments_load_failed(
                    TdFailureCode::InstrumentsTimeout,
                    std::format("查询 {} 秒未收到最后一批响应", instruments_load_timeout_.count()));
            }
        });
}

// === OnRspError 命中登录链在途请求时的收口 ===
void LoginFlow::handle_query_error_instrument(int ctp_request_id,
                                              int error_id,
                                              const std::string& error_msg) {
    if (state_machine_.state() != TdState::LoadingInstruments ||
        query_channel_.instrument_request_id() == 0) {
        SPDLOG_WARN(
            "td stale instrument query error ignored | account={} request_id={} "
            "state={}",
            account_id_, ctp_request_id, static_cast<int>(state_machine_.state()));
        return;
    }
    SPDLOG_ERROR("td qry instrument error response | account={} error_id={} error=\"{}\"",
                 account_id_, error_id, error_msg);
    query_channel_.finish_instrument_query();
    // #488: on_instruments_load_failed 的通知从 notify_instruments_load_failed
    // 统一上浮; 原因用柜台原文 (中文弹窗)。 #496: instruments_rejected 的第二种来源 =
    // OnRspError 错误响应 (契约 td-status §2.5)。
    notify_instruments_load_failed(TdFailureCode::InstrumentsRejected,
                                   std::format("柜台返回错误，错误码 {}：{}", error_id, error_msg),
                                   error_id);
}

void LoginFlow::handle_query_error_trading_account(int ctp_request_id,
                                                   int error_id,
                                                   const std::string& error_msg) {
    if (finalizer_.phase() != Phase::kQueryAccount ||
        query_channel_.login_account_request_id() == 0) {
        SPDLOG_WARN("td stale account query error ignored | account={} request_id={}", account_id_,
                    ctp_request_id);
        return;
    }
    SPDLOG_ERROR("td qry account error response | account={} error_id={} error=\"{}\"", account_id_,
                 error_id, error_msg);
    cancel_account_query_watchdog();
    query_channel_.finish_login_account_query();
    finalizer_.on_account_failed();
    finalize_login();
}

void LoginFlow::handle_query_error_settlement(int ctp_request_id,
                                              int error_id,
                                              const std::string& error_msg) {
    // #739: 结算单查询被 OnRspError 拒绝（如「查询未就绪」）。该段非致命 ——
    // WARN + 通知后照常收尾；迟到错误（已收口 / 已断连）按 request_id + phase 忽略。
    if (query_channel_.settlement_request_id() == 0 ||
        finalizer_.phase() != Phase::kQuerySettlement) {
        SPDLOG_WARN("td stale settlement query error ignored | account={} request_id={}",
                    account_id_, ctp_request_id);
        return;
    }
    SPDLOG_WARN("td qry settlement info error response | account={} error_id={} error=\"{}\"",
                account_id_, error_id, error_msg);
    on_settlement_query_failed("counter_error_response");
}

void LoginFlow::handle_query_error_settlement_confirm(int ctp_request_id,
                                                      int error_id,
                                                      const std::string& error_msg) {
    // #790: 柜台经错误响应拒绝结算确认（如「未到结算确认时间」「流控」）。
    // 此前本请求号不在路由表里 → 错误被整条丢弃, 只能等 60 秒看门狗报「超时」,
    // 柜台给的真实错误码与原因全部丢失。现在按在途号归位, 走结算失败出口并保留错误码。
    if (settlement_confirm_request_id_ == 0 || state_machine_.state() != TdState::Confirming) {
        SPDLOG_WARN(
            "td stale settlement confirm error ignored | account={} request_id={} "
            "state={}",
            account_id_, ctp_request_id, magic_enum::enum_name(state_machine_.state()));
        return;
    }
    SPDLOG_ERROR("td settlement confirm error response | account={} error_id={} error=\"{}\"",
                 account_id_, error_id, error_msg);
    notify_settlement_confirm_failed(
        TdFailureCode::SettlementRejected,
        std::format("柜台返回错误，错误码 {}：{}", error_id, error_msg), error_id);
}

}  // namespace dztrader::ctp
