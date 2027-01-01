#include "td/td_state.h"

#include <ctime>
#include <format>

#include <spdlog/spdlog.h>
#include <magic_enum/magic_enum.hpp>

namespace dztrader::ctp {

namespace {

/// 当前 Unix 秒级时间戳（契约 td-status §2.5 last_error.timestamp）
int64_t now_epoch_seconds() { return static_cast<int64_t>(std::time(nullptr)); }

}  // namespace

const char* td_failure_code_str(TdFailureCode code) {
    switch (code) {
        case TdFailureCode::ConnectTimeout:
            return "connect_timeout";
        case TdFailureCode::AuthRejected:
            return "auth_rejected";
        case TdFailureCode::AuthTimeout:
            return "auth_timeout";
        case TdFailureCode::LoginRejected:
            return "login_rejected";
        case TdFailureCode::LoginTimeout:
            return "login_timeout";
        case TdFailureCode::LoginParseError:
            return "login_parse_error";
        case TdFailureCode::DayLoadFailed:
            return "day_load_failed";
        case TdFailureCode::LoginSendFailed:
            return "login_send_failed";
        case TdFailureCode::SettlementRejected:
            return "settlement_rejected";
        case TdFailureCode::InstrumentsRejected:
            return "instruments_rejected";
        case TdFailureCode::InstrumentsTimeout:
            return "instruments_timeout";
        case TdFailureCode::PositionRejected:
            return "position_rejected";
        case TdFailureCode::PositionTimeout:
            return "position_timeout";
    }
    return "unknown";
}

// --- TdStateMachine ---

TdStateMachine::TdStateMachine() {
    // 初始状态为 Idle, 进度参数与 set_state(Idle) 保持一致
    status_.progress_desc = "未启动";
    status_.progress_min = 0;
    status_.progress_max = 10;
}

std::optional<TdNotification> TdStateMachine::on_connect() {
    if (status_.state != TdState::Idle) {
        SPDLOG_WARN("connect rejected | state={}", magic_enum::enum_name(status_.state));
        return std::nullopt;
    }
    // 新连接/登录尝试被受理: 清空最近一次失败 (契约 td-status §2.5 清空时机).
    // 与 md 的 on_connect 同一口径 —— 前端据此撤下「上次失败」展示.
    status_.last_error.reset();
    // #790: 「结算单未确认」是**本次会话**的降级标记, 新登录尝试开始时一并清空
    // (契约 td-status §2.4), 否则上一会话的降级会被新会话冒名继承。
    status_.settlement_unconfirmed = false;
    set_state(TdState::Connecting);
    return std::nullopt;
}

std::optional<TdNotification> TdStateMachine::on_disconnect() {
    if (status_.state == TdState::Idle) {
        return std::nullopt;
    }
    set_state(TdState::Idle);
    return TdNotification{
        .level = dztrader::NotifyLevel::Info, .popup = false, .message = "交易已断开"};
}

std::optional<TdNotification> TdStateMachine::on_front_connected() {
    if (status_.state != TdState::Connecting && status_.state != TdState::Disconnected) {
        SPDLOG_ERROR("connected: unexpected state | state={}",
                     magic_enum::enum_name(status_.state));
        return std::nullopt;
    }
    set_state(TdState::Connected);
    return TdNotification{
        .level = dztrader::NotifyLevel::Info, .popup = false, .message = "交易连接成功"};
}

std::optional<TdNotification> TdStateMachine::on_front_disconnected(int reason) {
    if (status_.state == TdState::Idle) {
        SPDLOG_DEBUG("disconnected in idle, ignoring");
        return std::nullopt;
    }
    if (status_.state == TdState::Disconnected) {
        // 已在 Disconnected 状态, 忽略重复回调 (CTP 重连失败可能多次触发)
        SPDLOG_DEBUG("disconnected repeat callback, ignoring | reason={}", reason);
        return std::nullopt;
    }
    set_state(TdState::Disconnected);
    // 复用 mdctp 的 disconnect_reason_str (在 md_state.h 声明, md_state.cpp 实现)
    // td_state 不依赖 md_state, 此处内联简单描述
    return TdNotification{.level = dztrader::NotifyLevel::Warn,
                          .popup = false,
                          .message = std::format("交易断开: reason={}", reason)};
}

std::optional<TdNotification> TdStateMachine::on_connect_timeout() {
    if (status_.state != TdState::Connecting) {
        SPDLOG_DEBUG("connect timeout: unexpected state | state={}",
                     magic_enum::enum_name(status_.state));
        return std::nullopt;
    }
    // 连接超时: 从未连上前置, 回退到 Idle (区别于断线回退 Disconnected)
    // 调用方 (TdApi) 负责 cleanup CTP API 并决定是否重试 open()
    //
    // 例外 (ADR 0059 决策 7): 这是唯一写 last_error 却不进失败态的失败路径。Idle 是 Offline
    // 三态成员、也是唯一允许直接发起登录的端点; 给它失败态会把「从未连上」报成「登录中」,
    // 改变 ACCOUNT_STATUS 对策略侧的语义。原因只能从 last_error.code 读。
    set_last_error(TdFailureCode::ConnectTimeout, std::string(kConnectTimeoutReason), 0);
    set_state(TdState::Idle);
    SPDLOG_ERROR("connect timeout | state=Connecting");
    return TdNotification{
        .level = dztrader::NotifyLevel::Error, .popup = /*popup=*/true, .message = "交易连接超时"};
}

std::optional<TdNotification> TdStateMachine::on_req_authenticate() {
    if (status_.state != TdState::Connected) {
        SPDLOG_WARN("authenticate req rejected | state={}", magic_enum::enum_name(status_.state));
        return std::nullopt;
    }
    set_state(TdState::Authenticating);
    return std::nullopt;
}

std::optional<TdNotification> TdStateMachine::on_authenticate_success() {
    if (status_.state != TdState::Authenticating) {
        SPDLOG_WARN("authenticate ok: unexpected state | state={}",
                    magic_enum::enum_name(status_.state));
        return std::nullopt;
    }
    set_state(TdState::Authenticated);
    return std::nullopt;
}

std::optional<TdNotification> TdStateMachine::on_authenticate_failed(TdFailureCode code,
                                                                     const std::string& message,
                                                                     int error_id) {
    if (status_.state != TdState::Authenticating) {
        SPDLOG_WARN("authenticate failed: unexpected state | state={}",
                    magic_enum::enum_name(status_.state));
        return std::nullopt;
    }
    // ADR 0059 决策 1: 停在失败阶段 (AuthFailed, 3/10「认证失败」), 不回退到 Connected (2).
    // 段内原因写 last_error (契约 td-status §2.5); message 空串 = 无详情, 前端按 code 兜底.
    set_last_error(code, message, error_id);
    set_state(TdState::AuthFailed);
    SPDLOG_ERROR("authenticate failed | code={} error_id={}", td_failure_code_str(code), error_id);
    return TdNotification{
        .level = dztrader::NotifyLevel::Error, .popup = /*popup=*/true, .message = "认证失败"};
}

std::optional<TdNotification> TdStateMachine::on_req_login() {
    if (status_.state != TdState::Connected && status_.state != TdState::Authenticated) {
        SPDLOG_WARN("login req rejected | state={}", magic_enum::enum_name(status_.state));
        return std::nullopt;
    }
    set_state(TdState::LoggingIn);
    return std::nullopt;
}

std::optional<TdNotification> TdStateMachine::on_login_success(const std::string& sys_version,
                                                               const std::string& date,
                                                               const std::string& login_time) {
    if (status_.state != TdState::LoggingIn) {
        SPDLOG_WARN("login ok: unexpected state | state={}", magic_enum::enum_name(status_.state));
        return std::nullopt;
    }
    status_.ext.sys_version = sys_version;
    status_.date = date;
    status_.login_time = login_time;
    set_state(TdState::LoggedIn);
    SPDLOG_INFO("login success | sys_version={} date={} login_time={}", sys_version, date,
                login_time);
    return TdNotification{
        .level = dztrader::NotifyLevel::Info, .popup = false, .message = "交易登录成功"};
}

std::optional<TdNotification> TdStateMachine::on_login_failed(TdFailureCode code,
                                                              const std::string& message,
                                                              int error_id) {
    if (status_.state != TdState::LoggingIn) {
        SPDLOG_WARN("login failed: unexpected state | state={}",
                    magic_enum::enum_name(status_.state));
        return std::nullopt;
    }
    // 登录失败, 清空残留的登录时间避免 UI 误显示
    status_.login_time.clear();
    // ADR 0059 决策 1: 停在失败阶段 (LoginFailed, 5/10「登录失败」), 不回退到
    // Authenticated (4) / Connected (2)。失败位置与「是否经过认证」无关 —— 链走到哪一段
    // 就停在哪一段, 不再借用回退来表达失败。
    // 段内原因写 last_error (契约 td-status §2.5); message 空串 = 无详情, 前端按 code 兜底.
    set_last_error(code, message, error_id);
    set_state(TdState::LoginFailed);
    SPDLOG_ERROR("login failed | code={} error_id={}", td_failure_code_str(code), error_id);
    // message 保留通用文案: AccountSession 侧改用 login_failed_message() 构造带场景的正文,
    // 只取本结构的 level/popup (#407).
    return TdNotification{
        .level = dztrader::NotifyLevel::Error, .popup = /*popup=*/true, .message = "交易登录失败"};
}

std::optional<TdNotification> TdStateMachine::on_req_settlement_confirm() {
    if (status_.state != TdState::LoggedIn) {
        SPDLOG_WARN("settlement confirm req rejected | state={}",
                    magic_enum::enum_name(status_.state));
        return std::nullopt;
    }
    set_state(TdState::Confirming);
    return std::nullopt;
}

std::optional<TdNotification> TdStateMachine::on_settlement_confirmed() {
    if (status_.state != TdState::Confirming) {
        SPDLOG_WARN("settlement confirmed: unexpected state | state={}",
                    magic_enum::enum_name(status_.state));
        return std::nullopt;
    }
    // #790: 确认成功即撤下降级标记 —— 若本次会话曾重发后成功 (迟到响应被接受), 标记不应
    // 残留到就绪 (契约 td-status §2.4)。
    status_.settlement_unconfirmed = false;
    set_state(TdState::LoadingInstruments);
    return std::nullopt;
}

std::optional<TdNotification> TdStateMachine::on_settlement_unconfirmed() {
    if (status_.state != TdState::Confirming) {
        SPDLOG_WARN("settlement unconfirmed: unexpected state | state={}",
                    magic_enum::enum_name(status_.state));
        return std::nullopt;
    }
    // #790: 两次尝试均无响应 —— 不伪装成正常就绪, 也不进失败态:
    // 置显式标记后照常继续登录链 (契约 td-status §2.2/§2.4)。
    // 不写 last_error: 那是「上次失败」语义、且转 Ready 时会清空, 复用会让标记丢掉。
    status_.settlement_unconfirmed = true;
    SPDLOG_WARN("settlement unconfirmed, continuing login");
    set_state(TdState::LoadingInstruments);
    return std::nullopt;
}

std::optional<TdNotification> TdStateMachine::on_settlement_confirm_failed(
    TdFailureCode code, const std::string& message, int error_id) {
    if (status_.state != TdState::Confirming) {
        SPDLOG_WARN("settlement confirm failed: unexpected state | state={}",
                    magic_enum::enum_name(status_.state));
        return std::nullopt;
    }
    // ADR 0059 决策 1: 停在失败阶段 (SettlementConfirmFailed, 7/10「结算单确认失败」),
    // 不回退到 LoggedIn (6) —— 后者是正常中间态, 界面看不出异常, 用户会以为「已登录、
    // 只是还没就绪」而实际上不会有下一次尝试 (#406)。
    // 段内原因写 last_error (契约 td-status §2.5); message 空串 = 无详情, 前端按 code 兜底.
    set_last_error(code, message, error_id);
    set_state(TdState::SettlementConfirmFailed);
    SPDLOG_ERROR("settlement confirm failed | code={} error_id={}", td_failure_code_str(code),
                 error_id);
    // message 保留通用文案: AccountSession 侧改用 settlement_confirm_failed_message()
    // 构造带场景的正文, 只取本结构的 level/popup (#488)。
    return TdNotification{.level = dztrader::NotifyLevel::Error,
                          .popup = /*popup=*/true,
                          .message = "结算单确认失败"};
}

std::optional<TdNotification> TdStateMachine::on_req_settlement_query() {
    if (status_.state != TdState::LoadingInstruments) {
        SPDLOG_WARN("settlement query req rejected | state={}",
                    magic_enum::enum_name(status_.state));
        return std::nullopt;
    }
    // #739: 登录收尾最后一步查询 (进度 9/10「查询结算单...」). 它**没有失败态** ——
    // 结算单归档失败不影响交易, 失败时调用方只记 WARN + popup=false 通知, 随后仍调
    // on_settlement_query_done() 转 Ready (契约 td-status §2.2).
    set_state(TdState::QueryingSettlement);
    return std::nullopt;
}

std::optional<TdNotification> TdStateMachine::on_settlement_query_done() {
    if (status_.state != TdState::QueryingSettlement) {
        SPDLOG_WARN("settlement query done: unexpected state | state={}",
                    magic_enum::enum_name(status_.state));
        return std::nullopt;
    }
    // 转 Ready = 本次会话建立成功: 清空最近一次失败 (契约 td-status §2.5 清空时机).
    status_.last_error.reset();
    set_state(TdState::Ready);
    SPDLOG_INFO("settlement query done, ready to trade");
    // 返回值由调用方丢弃: 「交易就绪」与登录成功合并为一条通知 (ADR 0080 决策 5),
    // 见 AccountSession::drive_finalizer 的 kReady 分支。
    return TdNotification{
        .level = dztrader::NotifyLevel::Info, .popup = false, .message = "交易就绪"};
}

std::optional<TdNotification> TdStateMachine::on_instruments_load_failed(TdFailureCode code,
                                                                         const std::string& message,
                                                                         int error_id) {
    if (status_.state != TdState::LoadingInstruments) {
        SPDLOG_WARN("instruments load failed: unexpected state | state={}",
                    magic_enum::enum_name(status_.state));
        return std::nullopt;
    }
    // ADR 0059 决策 1: 停在失败阶段 (InstrumentsLoadFailed, 8/10「合约加载失败」),
    // 不回退到 LoggedIn (6)。不进入 Ready、不接受下单, 同样不在同一登录链内自动重试
    // (#406; 下一个登录时刻由排程自动恢复, #791)。
    // 段内原因写 last_error (契约 td-status §2.5)。
    set_last_error(code, message, error_id);
    set_state(TdState::InstrumentsLoadFailed);
    SPDLOG_ERROR("instruments load failed | code={} error_id={}", td_failure_code_str(code),
                 error_id);
    return TdNotification{
        .level = dztrader::NotifyLevel::Error, .popup = /*popup=*/true, .message = "合约加载失败"};
}

std::optional<TdNotification> TdStateMachine::on_position_query_failed(TdFailureCode code,
                                                                       const std::string& message,
                                                                       int error_id) {
    if (status_.state != TdState::LoadingInstruments) {
        SPDLOG_WARN("position query failed: unexpected state | state={}",
                    magic_enum::enum_name(status_.state));
        return std::nullopt;
    }
    // #790: 登录收尾的持仓基准查询失败 (重试预算用尽) 是**真正的失败态**, 不再停在
    // LoadingInstruments (8/10) 这个「看起来还在初始化」的正常中间态:
    // 停在 PositionQueryFailed (同为 8/10, 该段没有独立进度格), 写 last_error 供卡片回看。
    set_last_error(code, message, error_id);
    set_state(TdState::PositionQueryFailed);
    SPDLOG_ERROR("position query failed | code={} error_id={}", td_failure_code_str(code),
                 error_id);
    // message 保留通用文案: AccountSession 侧改用 position_query_failed_message() 构造
    // 带场景的正文, 只取本结构的 level/popup (与其余失败态同形态)。
    return TdNotification{
        .level = dztrader::NotifyLevel::Error, .popup = /*popup=*/true, .message = "持仓查询失败"};
}

void TdStateMachine::set_state(TdState new_state) {
    auto old_state = status_.state;
    if (old_state == new_state) {
        return;
    }
    SPDLOG_INFO("state transition | old={} new={}", magic_enum::enum_name(old_state),
                magic_enum::enum_name(new_state));

    status_.state = new_state;

    // progress_max=10: Idle=0, Connecting/Disconnected=1, Connected=2,
    // Authenticating/AuthFailed=3, Authenticated=4, LoggingIn/LoginFailed=5, LoggedIn=6,
    // Confirming/SettlementConfirmFailed=7, LoadingInstruments/InstrumentsLoadFailed/
    // PositionQueryFailed=8, QueryingSettlement=9, Ready=10
    // 失败态取**它停住的那一段**的数值 (ADR 0059 决策 1): 不回退到上一段, 也不占用端点.
    // 进度必须**单调前进**: 前端把中间态 `current` 回退当作「会话尝试被主动中止」并清登录
    // pending (composable/sessionProgress.ts), 因此 9 只能排在 8 之后 —— 结算单查询放在
    // 合约加载完成后的登录收尾里 (#739).
    switch (new_state) {
        case TdState::Idle:
            status_.progress_desc = "未启动";
            status_.progress_min = 0;
            status_.progress_max = 10;
            status_.progress_current = 0;
            status_.login_time.clear();
            status_.ext.sys_version.clear();
            status_.date.clear();
            // #790: 进入 Idle = 会话结束, 「结算单未确认」只描述当前会话的降级运行状态,
            // 不跨会话保留 (与 last_error 的保留语义刻意不同, 契约 td-status §2.4)。
            status_.settlement_unconfirmed = false;
            break;
        case TdState::Connecting:
            status_.progress_desc = "前置连接...";
            status_.progress_min = 0;
            status_.progress_max = 10;
            status_.progress_current = 1;
            break;
        case TdState::Connected:
            status_.progress_desc = "已连接";
            status_.progress_min = 0;
            status_.progress_max = 10;
            status_.progress_current = 2;
            break;
        case TdState::Authenticating:
            status_.progress_desc = "授权验证...";
            status_.progress_min = 0;
            status_.progress_max = 10;
            status_.progress_current = 3;
            break;
        case TdState::AuthFailed:
            // 与 Authenticating 同格 (3/10): 停在失败发生的那一段, 不回退到 Connected (2).
            status_.progress_desc = "认证失败";
            status_.progress_min = 0;
            status_.progress_max = 10;
            status_.progress_current = 3;
            break;
        case TdState::Authenticated:
            status_.progress_desc = "已授权";
            status_.progress_min = 0;
            status_.progress_max = 10;
            status_.progress_current = 4;
            break;
        case TdState::LoggingIn:
            status_.progress_desc = "用户登录...";
            status_.progress_min = 0;
            status_.progress_max = 10;
            status_.progress_current = 5;
            break;
        case TdState::LoginFailed:
            // 与 LoggingIn 同格 (5/10): 停在失败发生的那一段, 不回退到 Authenticated (4).
            status_.progress_desc = "登录失败";
            status_.progress_min = 0;
            status_.progress_max = 10;
            status_.progress_current = 5;
            break;
        case TdState::LoggedIn:
            status_.progress_desc = "已登录";
            status_.progress_min = 0;
            status_.progress_max = 10;
            status_.progress_current = 6;
            break;
        case TdState::Confirming:
            status_.progress_desc = "结算单确认...";
            status_.progress_min = 0;
            status_.progress_max = 10;
            status_.progress_current = 7;
            break;
        case TdState::SettlementConfirmFailed:
            // 与 Confirming 同格 (7/10): 停在失败发生的那一段, 不回退到 LoggedIn (6).
            status_.progress_desc = "结算单确认失败";
            status_.progress_min = 0;
            status_.progress_max = 10;
            status_.progress_current = 7;
            break;
        case TdState::LoadingInstruments:
            status_.progress_desc = "加载合约...";
            status_.progress_min = 0;
            status_.progress_max = 10;
            status_.progress_current = 8;
            break;
        case TdState::InstrumentsLoadFailed:
            // 与 LoadingInstruments 同格 (8/10): 停在失败发生的那一段, 不回退到 LoggedIn (6).
            status_.progress_desc = "合约加载失败";
            status_.progress_min = 0;
            status_.progress_max = 10;
            status_.progress_current = 8;
            break;
        case TdState::PositionQueryFailed:
            // #790: 与 LoadingInstruments 同格 (8/10) —— 持仓基准查询是合约加载完成后的
            // 登录收尾查询段, 没有独立进度格; 停在既有格, 不回退、也不前进到结算单查询。
            status_.progress_desc = "持仓查询失败";
            status_.progress_min = 0;
            status_.progress_max = 10;
            status_.progress_current = 8;
            break;
        case TdState::QueryingSettlement:
            // #739: 登录收尾的结算单查询段 (9/10). 与其它段不同, 它**没有失败态**:
            // 失败不改变进度文案, 只记 WARN + popup=false 通知后照常转 Ready.
            status_.progress_desc = "查询结算单...";
            status_.progress_min = 0;
            status_.progress_max = 10;
            status_.progress_current = 9;
            break;
        case TdState::Ready:
            status_.progress_desc = "就绪";
            status_.progress_min = 0;
            status_.progress_max = 10;
            status_.progress_current = 10;
            break;
        case TdState::Disconnected:
            status_.progress_desc = "重连中...";
            status_.progress_min = 0;
            status_.progress_max = 10;
            status_.progress_current = 1;
            break;
    }
}

dztrader::AccountState account_state_of(TdState state) noexcept {
    switch (state) {
        case TdState::Idle:
        case TdState::Disconnected:
            return dztrader::AccountState::Offline;
        case TdState::Connecting:
        case TdState::Connected:
        case TdState::Authenticating:
        case TdState::AuthFailed:  // 失败态属会话未就绪 (契约 account-status 三态聚合)
        case TdState::Authenticated:
        case TdState::LoggingIn:
        case TdState::LoginFailed:  // 失败态属会话未就绪 (契约 account-status 三态聚合)
        case TdState::LoggedIn:
        case TdState::Confirming:
        case TdState::SettlementConfirmFailed:  // 失败态属会话未就绪
        case TdState::LoadingInstruments:
        case TdState::InstrumentsLoadFailed:  // 失败态属会话未就绪
        case TdState::PositionQueryFailed:    // 失败态属会话未就绪
        case TdState::QueryingSettlement:     // 登录收尾查询段仍属会话未就绪
            return dztrader::AccountState::LoggingIn;
        case TdState::Ready:
            return dztrader::AccountState::Ready;
    }
    return dztrader::AccountState::Offline;  // 防御: 未枚举值按 Offline
}

void TdStateMachine::set_last_error(TdFailureCode code, const std::string& message, int error_id) {
    status_.last_error =
        TdLastError{td_failure_code_str(code), message, error_id, now_epoch_seconds()};
}

nlohmann::json td_status_payload(const TdStatus& status,
                                 const UnknownEnumCounts& counts,
                                 const ComplianceCounters& compliance) {
    // 契约 td-status §2.3: 未知枚举计数挂在 ext 下按种类分开 (原因与处置都不同, 见 #367),
    // 与状态机自身的字段互不覆盖 —— 状态机不感知计数器, 拼接只在写帧这一处发生。
    // 键名刻意不复用 td_ctp_mapping.h 的 kUnknownCategory*: 该头 include CTP 头
    // (ThostFtdcUserApiStruct.h), 在 td_state.cpp 引入会把 CTP 头拖进本不链 CTP 的测试目标
    // (td_state.h 的设计说明即为此). 两份字符串必须逐字相同, 改动须同步 mapping 头的常量.
    // last_error 由 NLOHMANN 宏随 status 一起带出 (std::optional → null)，无需在此拼接。
    nlohmann::json payload = status;
    payload["ext"]["unknown_order_status"] = counts.order_status;
    payload["ext"]["unknown_direction"] = counts.direction;
    payload["ext"]["unknown_price_type"] = counts.price_type;
    payload["ext"]["unknown_position_effect"] = counts.position_effect;
    // 合规计数（#585 / 契约 td-status §2.3）：五个计数器平铺成对象，可以为零——
    // 「字段存在」本身是版本判据（缺失 = 老网关），与未知枚举计数同口径。
    payload["ext"]["compliance"] = compliance_counters_json(compliance);
    // 契约 td-status §2.5: last_error 随 NLOHMANN 宏带出, 无未清空失败时为 null
    // (std::optional 的默认序列化; 不是空对象、也不是省略键 —— 前端用「非 null +
    // timestamp 变化」作登录 pending 的清除信号, 缺键与 null 必须同义).
    return payload;
}

nlohmann::json td_status_payload_for(const TdStatus& status,
                                     const std::string& account_id,
                                     const UnknownEnumCounts& counts,
                                     const ComplianceCounters& compliance) {
    // 契约 td-status §3: account_id 必须与帧头 instance_id 逐字相等, 且不允许为空
    // (消费方按「空 = 非法帧」整帧丢弃). 状态机不持有该字段, 故在写帧点补上.
    TdStatus filled = status;
    filled.account_id = account_id;
    return td_status_payload(filled, counts, compliance);
}

}  // namespace dztrader::ctp
