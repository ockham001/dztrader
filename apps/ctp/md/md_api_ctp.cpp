#include "md/md_api.h"

#include <spdlog/spdlog.h>
#include <magic_enum/magic_enum.hpp>
#include <ThostFtdcMdApi.h>

#include <dztrader/data_type.h>
#include <dztrader/struct.h>
#include <dztrader/core/encoding.h>
#include <dztrader/core/string_util.h>
#include <dztrader/date_time/date_time.h>
#include <dztrader/shm/frame_codec.h>
#include <dztrader/log/log.h>

namespace dztrader::ctp {

using namespace dztrader::shm;

// md_api_ctp.cpp: CTP 接口实现
// - 连接管理: connect / disconnect
// - 登录: req_user_login / try_recover_login
// - CTP SPI 回调 (保留 on_* 前缀, CTP 接口约定):
//   on_front_connected / on_front_disconnected / on_heartbeat_warning
//   on_rsp_user_login / on_rsp_user_logout / on_rsp_error

void MdApi::connect(bool user_initiated) {
    const auto state = state_machine_.state();
    // 已连接/登录失败态: REQUEST_MD_CONNECT 等价于重新登录（契约 md-status 失败语义:
    // 失败后可直接重试，不要求先登出）；不重建 API 实例。
    if (state_machine_.can_login()) {
        SPDLOG_INFO("connect request treated as relogin | state={}", magic_enum::enum_name(state));
        req_user_login(user_initiated);
        return;
    }
    if (state == MdState::Disconnected) {
        // 网络断线重连中: CTP SDK 自动重连，重连成功后 on_front_connected 会自动重新登录，
        // 此时不接受新的连接请求。用户主动发起时给明确反馈，不静默拒绝（#203 审查修复）。
        SPDLOG_WARN("connect rejected | reason=\"reconnecting\" state={}",
                    magic_enum::enum_name(state));
        if (user_initiated) notify_ui_.warn("行情断线重连中，请稍后重试");
        return;
    }
    if (state != MdState::Idle) {
        SPDLOG_WARN("connect rejected | state={}", magic_enum::enum_name(state));
        if (user_initiated) notify_ui_.warn("行情正在连接或登录中，请稍后重试");
        return;
    }

    if (ctp_md_config_.config().current_broker_name.empty()) {
        SPDLOG_WARN("connect rejected | reason=\"no_current_broker\"");
        if (user_initiated) notify_ui_.warn("行情登录失败: 未配置当前经纪商");
        return;
    }

    const dztrader::platform::CtpBrokerEntry* current_broker = find_current_broker();
    if (current_broker == nullptr) {
        SPDLOG_WARN("connect rejected | reason=\"current_broker_not_found\" value=\"{}\"",
                    ctp_md_config_.config().current_broker_name);
        if (user_initiated) notify_ui_.warn("行情登录失败: 当前经纪商不存在");
        return;
    }

    // 检查是否有 enabled 前置（在创建 api 之前，避免创建后无前置可注册）
    bool has_enabled = false;
    for (const auto& fe : current_broker->frontends) {
        if (fe.enabled) {
            has_enabled = true;
            break;
        }
    }
    if (!has_enabled) {
        SPDLOG_WARN("connect rejected | reason=\"no_enabled_frontend\" broker=\"{}\"",
                    current_broker->name);
        if (user_initiated) notify_ui_.warn("行情登录失败: 当前经纪商无可用前置地址");
        return;
    }

    // 工厂缝（ADR 0085 Amend (#1117) / #1129）：空工厂走真实创建；非空工厂仅调工厂，
    // 返回 nullptr 走下方创建失败路径，绝不回退真实库。
    api_ = api_factory_ ? api_factory_()
                        : CThostFtdcMdApi::CreateFtdcMdApi(flow_dir_.string().c_str());
    if (api_ == nullptr) {
        SPDLOG_ERROR("create api failed");
        if (user_initiated) notify_ui_.error("行情登录失败: 创建 CTP API 失败");
        return;
    }
    api_->RegisterSpi(&spi_);
    // 注册所有 enabled 前置地址（CTP 支持多前置自动故障切换）
    for (const auto& fe : current_broker->frontends) {
        if (!fe.enabled) continue;
        std::string front_addr = fe.address;
        if (!front_addr.starts_with("tcp://") && !front_addr.starts_with("ssl://") &&
            !front_addr.starts_with("socks")) {
            front_addr = "tcp://" + front_addr;
        }
        api_->RegisterFront(const_cast<char*>(front_addr.c_str()));  // NOLINT
    }
    api_->Init();
    // 跨 OnFrontConnected 异步边界保存「用户发起」语义：初次登录的 ReqUserLogin 同步拒绝
    // 也要给 UI 反馈（on_front_connected 消费后复位）
    user_initiated_connect_ = user_initiated;
    state_machine_.on_connect();
    // 新尝试开始已清空 last_error，先推状态帧让前端撤下「上次失败」展示（契约 md-status）
    report_md_status();
    report_progress();
    // 30s 连接超时: 未收到 OnFrontConnected 则记录失败原因并 disconnect 回 Idle
    connect_timer_id_ =
        timer_queue_.schedule_after_replace("connect_timeout", connect_timeout_, [this]() {
            if (state_machine_.state() == MdState::Connecting) {
                SPDLOG_WARN("connect timeout, disconnecting | timeout=30s");
                // on_connect_timeout 记录 last_error 并回 Idle；disconnect 负责 Release API
                if (auto n = state_machine_.on_connect_timeout()) notify_ui(*n);
                disconnect();
            }
        });
}

void MdApi::cancel_login_timer() {
    if (login_timer_id_ != 0) {
        timer_queue_.cancel(login_timer_id_);
        login_timer_id_ = 0;
    }
}

void MdApi::req_user_login(bool user_initiated) {
    if (api_ == nullptr) {
        SPDLOG_WARN("login api is null");
        return;
    }
    const auto state = state_machine_.state();
    if (!state_machine_.can_login()) {
        SPDLOG_WARN("login rejected | state={}", magic_enum::enum_name(state));
        return;
    }

    if (ctp_md_config_.config().current_broker_name.empty()) {
        SPDLOG_WARN("login rejected | reason=\"no_current_broker\"");
        return;
    }

    const dztrader::platform::CtpBrokerEntry* current_broker = find_current_broker();
    if (current_broker == nullptr) {
        SPDLOG_WARN("login rejected | reason=\"current_broker_not_found\" value=\"{}\"",
                    ctp_md_config_.config().current_broker_name);
        return;
    }

    CThostFtdcReqUserLoginField req{};
    copy_string(req.BrokerID, current_broker->broker_id.c_str(), true);
    // ADR 0056 决策 2 / 契约 md-config BrokerEntry.account_id：CTP 登录账号就是经纪商的
    // account_id（唯一填充点），不存独立 user_id 字段。
    copy_string(req.UserID, current_broker->account_id.c_str(), true);
    copy_string(req.Password, current_broker->password.c_str(), true);

    ++request_id_;
    auto ret = api_->ReqUserLogin(&req, request_id_);
    if (ret != 0) {
        SPDLOG_WARN("login req failed | ret={} request_id={} account_id={}", ret, request_id_,
                    req.UserID);
        // 请求被 CTP API 同步拒绝：用户请求路径给 UI 反馈，避免只写日志（#203）；
        // 自动调度/重连补登路径只记日志避免重复打扰。状态未转移，仍在 Connected/LoginFailed，
        // 可由自动调度或用户重试
        if (user_initiated) {
            notify_ui_.warn("行情登录请求失败: 返回码 " + std::to_string(ret));
        }
        return;
    }
    // ReqUserLogin 成功后才转移状态, 避免失败时永久 stuck LoggingIn
    state_machine_.on_req_login();
    // 新登录尝试开始已清空 last_error，先推状态帧让前端撤下「上次失败」展示（契约 md-status）
    report_md_status();
    // 登录超时: 10s 内未收到 OnRspUserLogin 则记录失败原因并转登录失败态（可直接重试）
    login_timer_id_ =
        timer_queue_.schedule_after_replace("login_timeout", login_timeout_, [this]() {
            if (state_machine_.state() == MdState::LoggingIn) {
                SPDLOG_WARN("login timeout, fallback | timeout=10s");
                if (auto n = state_machine_.on_login_failed(MdFailureCode::LoginTimeout,
                                                            "10 秒内未收到登录响应")) {
                    notify_ui(*n);
                }
                report_md_status();
                report_progress();
            }
        });
    report_progress();
    SPDLOG_DEBUG("login req sent | request_id={} account_id={}", request_id_, req.UserID);
}

void MdApi::on_front_connected(const OnFrontConnectedField& rsp [[maybe_unused]]) {
    if (connect_timer_id_ != 0) {
        timer_queue_.cancel(connect_timer_id_);
        connect_timer_id_ = 0;
    }
    SPDLOG_INFO("connected");
    if (auto n = state_machine_.on_front_connected()) notify_ui(*n);
    report_progress();
    // 消费并复位「用户发起」标记：初次登录（连接成功后立即发起）同步拒绝时给 UI 反馈
    const bool user_initiated = user_initiated_connect_;
    user_initiated_connect_ = false;
    req_user_login(user_initiated);
}

// ============================================================================
// 会话断开的三种路径
//
// 三个函数都执行"清理订阅链路 + report_md_status() + report_progress()",
// 但触发场景和清理范围不同, 修改时务必同步检查三者一致性:
//
// - on_front_disconnected: CTP 前置网络断开 (OnFrontDisconnected 回调)。
//   不 Release API (CTP SDK 自动重连)。状态 -> Disconnected。
//   需取消 connect/login/sub 三个定时器 (断线可能发生在任意阶段)。
//   sub_manager_.on_session_lost(): 重置 sub_state + 清零 count, 不清理条目。
//
// - disconnect: 主动断开 (UI 登出按钮 / 自动调度 Logout)。
//   强制 Release API + 状态 -> Idle。可重复调用 (幂等)。
//   需取消 connect/login/sub 定时器, Release API。
//   sub_manager_.on_idle(): 重置 sub_state + 清理空订阅者条目 + 清零 count。
//
// - on_rsp_user_logout: CTP 服务器主动登出 (OnRspUserLogout 回调)。
//   不 Release API (前置仍连接, on_sched_timer 可经 req_user_login 恢复)。
//   状态 -> Connected (非 Idle), set_state(Connected) 不触碰订阅状态,
//   故需 sub_manager_.on_session_lost() 重置 sub_state + 清零 count。
//   不取消 connect/login 定时器 (服务器登出时前置存活, 二者不可能挂起)。
//
// 共同的订阅链路清理 (5 项, 三处一致, 修改时务必同步):
//   pending_batches_.clear() / sub_check_active_=false / sub_retry_count_=0 /
//   cancel(sub_timer_id_) / ++sub_generation_
//
// 保留不触碰的定时器: auto_sched / md_shm_maint / event_shm_maint
// ============================================================================

void MdApi::on_front_disconnected(const OnFrontDisconnectedField& rsp) {
    SPDLOG_WARN("disconnected | reason={} desc={}", rsp.reason, disconnect_reason_str(rsp.reason));
    if (auto n = state_machine_.on_front_disconnected(rsp.reason)) notify_ui(*n);
    sub_manager_.on_session_lost();
    // 清理批次队列, 重置补订链路状态, 取消挂起的定时器并使回调失效
    pending_batches_.clear();
    sub_check_active_ = false;
    sub_retry_count_ = 0;
    if (sub_timer_id_ != 0) {
        timer_queue_.cancel(sub_timer_id_);
        sub_timer_id_ = 0;
        SPDLOG_DEBUG("sub timer cancelled | on disconnect");
    }
    cancel_login_timer();  // 断线时取消可能挂起的登录超时
    // 取消可能挂起的连接超时 (Connecting -> Disconnected 场景)
    if (connect_timer_id_ != 0) {
        timer_queue_.cancel(connect_timer_id_);
        connect_timer_id_ = 0;
        SPDLOG_DEBUG("connect timer cancelled | on disconnect");
    }
    ++sub_generation_;  // 双保险: 使 cancel 前已被 tick 取出的回调也失效
    report_md_status();
    report_progress();
}

void MdApi::disconnect() {
    if (connect_timer_id_ != 0) {
        timer_queue_.cancel(connect_timer_id_);
        connect_timer_id_ = 0;
    }
    // 主动断开/连接超时后复位「用户发起」标记，避免陈旧标记影响后续自动重连的登录反馈
    user_initiated_connect_ = false;
    cancel_login_timer();  // 取消可能挂起的登录超时
    if (api_ != nullptr) {
        api_->Release();
        api_ = nullptr;
    }
    if (auto n = state_machine_.on_disconnect()) notify_ui(*n);
    sub_manager_.on_idle();
    // 清理订阅链路 (与 on_front_disconnected 一致), 保留 auto_sched/md_shm_maint 等无关定时器
    pending_batches_.clear();
    sub_check_active_ = false;
    sub_retry_count_ = 0;
    if (sub_timer_id_ != 0) {
        timer_queue_.cancel(sub_timer_id_);
        sub_timer_id_ = 0;
    }
    ++sub_generation_;  // 双保险: 使 cancel 前已被 tick 取出的回调也失效
    report_md_status();
    report_progress();
}

void MdApi::on_rsp_user_logout(const OnRspUserLogoutField& rsp) {
    if (!rsp.rsp_info.has_value()) {
        SPDLOG_ERROR("logout rsp_info missing");
        return;
    }
    if (rsp.rsp_info->ErrorID != 0) {
        SPDLOG_ERROR("logout rejected | error_id={} error_msg=\"{}\"", rsp.rsp_info->ErrorID,
                     dztrader::to_utf8_from_gbk(rsp.rsp_info->ErrorMsg));
        return;
    }
    SPDLOG_INFO("logout ok");
    if (auto n = state_machine_.on_server_logout()) notify_ui(*n);
    sub_manager_.on_session_lost();
    // 服务器登出后会话失效, 订阅全部无效, 清理订阅链路 (与 on_front_disconnected 一致),
    // 保留 auto_sched/md_shm_maint 等无关定时器
    pending_batches_.clear();
    sub_check_active_ = false;
    sub_retry_count_ = 0;
    if (sub_timer_id_ != 0) {
        timer_queue_.cancel(sub_timer_id_);
        sub_timer_id_ = 0;
    }
    ++sub_generation_;  // 双保险: 使 cancel 前已被 tick 取出的回调也失效
    report_md_status();
    report_progress();
}

void MdApi::on_heartbeat_warning(const OnHeartBeatWarningField& rsp) {
    // CTP 官方称此回调"暂不启用"。保持仅日志, 不重置 sub_state。
    // 真正的断线由 OnFrontDisconnected 兜底处理, 会重置所有 sub_state 并触发重订阅。
    SPDLOG_WARN("heartbeat | time_lapse={}", rsp.time_lapse);
}

void MdApi::on_rsp_user_login(const OnRspUserLoginField& rsp) {
    if (state_machine_.state() != MdState::LoggingIn) {
        SPDLOG_WARN("login unexpected state | state={}",
                    magic_enum::enum_name(state_machine_.state()));
        return;
    }
    cancel_login_timer();  // 收到任何登录响应, 取消超时
    if (!rsp.rsp_info.has_value()) {
        SPDLOG_ERROR("login rsp_info missing, fallback to login failed");
        if (auto n = state_machine_.on_login_failed(MdFailureCode::LoginParseError,
                                                    "登录响应缺少错误信息")) {
            notify_ui(*n);
        }
        report_md_status();
        report_progress();
        return;
    }
    if (rsp.rsp_info->ErrorID != 0) {
        SPDLOG_ERROR("login rejected | error_id={} error_msg=\"{}\"", rsp.rsp_info->ErrorID,
                     dztrader::to_utf8_from_gbk(rsp.rsp_info->ErrorMsg));
        // CTP 拒绝原因（ErrorMsg 为 GBK 中文）进 last_error / 通知，不再只写日志（#203）
        if (auto n = state_machine_.on_login_failed(
                MdFailureCode::LoginRejected, dztrader::to_utf8_from_gbk(rsp.rsp_info->ErrorMsg),
                rsp.rsp_info->ErrorID)) {
            notify_ui(*n);
        }
        report_md_status();
        report_progress();
        return;
    }
    if (!rsp.rsp_user_login.has_value()) {
        SPDLOG_ERROR("login rsp_user_login missing, fallback to login failed");
        if (auto n = state_machine_.on_login_failed(MdFailureCode::LoginParseError,
                                                    "登录响应缺少登录数据")) {
            notify_ui(*n);
        }
        report_md_status();
        report_progress();
        return;
    }
    if (rsp.trading_day_parse_error.has_value()) {
        SPDLOG_ERROR(
            "login trading day parse failed | trading_day={} days_since_epoch={} error=\"{}\"",
            rsp.rsp_user_login->TradingDay, rsp.days_since_epoch,
            rsp.trading_day_parse_error.value());
        if (auto n = state_machine_.on_login_failed(MdFailureCode::LoginParseError,
                                                    "登录响应交易日解析失败")) {
            notify_ui(*n);
        }
        report_md_status();
        report_progress();
        return;
    }

    std::string login_time;
    try {
        login_time =
            DateTime::system_to_local(
                DateTime::from_timestamp(std::chrono::system_clock::to_time_t(rsp.rsp_time)))
                .to_string();
    } catch (const std::exception& e) {
        SPDLOG_WARN("login time parse failed, use empty | error=\"{}\"", e.what());
        // login_time 保持空串, 继续执行 on_login_success 确保状态转移
    }

    if (auto n = state_machine_.on_login_success(rsp.rsp_user_login->SysVersion,
                                                 rsp.rsp_user_login->TradingDay, login_time)) {
        notify_ui(*n);
    }

    SPDLOG_INFO("login ok | trading_day={} days_since_epoch={}", rsp.rsp_user_login->TradingDay,
                rsp.days_since_epoch);

    // 订阅链路: on_logged_in 内部完成清孤儿 -> 全量重置 -> 收集重订
    auto plan = sub_manager_.on_logged_in();
    if (!plan.to_unsubscribe.empty()) {
        SPDLOG_INFO("orphan cleanup | unsub_count={}", plan.to_unsubscribe.size());
        batch_unsubscribe(plan.to_unsubscribe);
    }
    pending_batches_.clear();
    sub_check_active_ = false;
    sub_retry_count_ = 0;
    if (sub_timer_id_ != 0) {
        timer_queue_.cancel(sub_timer_id_);
        sub_timer_id_ = 0;
        SPDLOG_DEBUG("sub timer cancelled | on relogin");
    }
    ++sub_generation_;
    if (!plan.to_resubscribe.empty()) {
        sub_manager_.mark_pending(plan.to_resubscribe);
        enqueue_batches(std::move(plan.to_resubscribe));
        if (!sub_check_active_) {
            sub_check_active_ = true;
            send_next_batch();
        }
    }
    SPDLOG_INFO("relogin sub done | orphan_unsub={} resub={} expected={}",
                plan.to_unsubscribe.size(), plan.to_resubscribe.size(),
                sub_manager_.expected_subscribe_count());
    report_md_status();
    report_progress();
}

void MdApi::on_rsp_error(const OnRspErrorField& rsp) {
    if (!rsp.rsp_info.has_value()) {
        SPDLOG_ERROR("error rsp rsp_info missing");
        return;
    }
    if (rsp.rsp_info->ErrorID != 0) {
        SPDLOG_ERROR("error rsp | error_id={} error_msg=\"{}\"", rsp.rsp_info->ErrorID,
                     dztrader::to_utf8_from_gbk(rsp.rsp_info->ErrorMsg));
    }
}

void MdApi::try_recover_login() {
    auto now = DateTime::local_now();
    auto hh_mm = now.to_string("%H:%M");
    int weekday = static_cast<int>(now.weekday());

    // 星期过滤
    if (!is_trading_window(weekday, hh_mm)) {
        SPDLOG_INFO("recover skipped | reason=\"non_trading_window\" time={} weekday={}", hh_mm,
                    weekday);
        return;
    }

    // 会话区间判断（排程单一真相源：auto_login_config_）
    auto sched = to_sched_view(auto_login_config_.config());
    if (!should_be_logged_in(sched, hh_mm)) {
        SPDLOG_INFO("recover skipped | reason=\"not_in_session\" time={}", hh_mm);
        return;
    }

    // 当前已登录则不重复
    if (state_machine_.state() != MdState::Idle) {
        SPDLOG_INFO("recover skipped | reason=\"not_idle\" state={}",
                    magic_enum::enum_name(state_machine_.state()));
        return;
    }

    SPDLOG_INFO("recover login | time={} weekday={}", hh_mm, weekday);
    connect();
}

}  // namespace dztrader::ctp
