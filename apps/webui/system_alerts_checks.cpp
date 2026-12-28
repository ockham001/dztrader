/**
 * @file system_alerts_checks.cpp
 * @brief system_alerts 后台检查纯逻辑实现（#1125，契约 webui-ws §2.6）。
 *
 * 口径以 system_alerts_checks.h 的接口注释为唯一真相源；auto_login 配置校验复用
 * 契约 auto-login 的校验真相源 `AutoLoginConfig::validate`，不在本模块复写第二套规则。
 */

#include "system_alerts_checks.h"

#include <dztrader/platform/auto_login.h>  // AutoLoginConfig::validate（契约 auto-login 校验真相源）

#include <array>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dztrader::webui {
namespace {

constexpr std::int64_t kSecondsPerDay = 24 * 60 * 60;
/// 失败原因未知时的兜底文本（last_error 缺失/空 message 空 code）。
constexpr const char* kUnknownFailureReason = "未知原因";

/// TD 登录失败态集合（契约 td-status §2.2，五条；顺序无关）。
constexpr std::array<std::string_view, 5> kTdFailedStates = {
    "AuthFailed",          "LoginFailed", "SettlementConfirmFailed", "InstrumentsLoadFailed",
    "PositionQueryFailed",
};

/// 将已通过契约校验的 "HH:MM" 换算为当日分钟数。格式合法性（长度/冒号/数字/范围/非相等）
/// 由 `platform::AutoLoginConfig::validate`（内部用 `is_hh_mm`）唯一校验，不在此复写第二套。
int hh_mm_minutes(const std::string& text) {
    const int hh = ((text[0] - '0') * 10) + (text[1] - '0');
    const int mm = ((text[3] - '0') * 10) + (text[4] - '0');
    return (hh * 60) + mm;
}

/// 当前 Unix 秒按进程本地时区换算的当日秒数（00:00:00 起）；本地时区换算失败返回 nullopt。
std::optional<std::int64_t> local_seconds_of_day(std::int64_t now_epoch_seconds) {
    const std::time_t epoch = static_cast<std::time_t>(now_epoch_seconds);
    std::tm local{};
#ifdef _WIN32
    if (localtime_s(&local, &epoch) != 0) {
        return std::nullopt;
    }
#else
    if (localtime_r(&epoch, &local) == nullptr) {
        return std::nullopt;
    }
#endif
    return (static_cast<std::int64_t>(local.tm_hour) * 3600) +
           (static_cast<std::int64_t>(local.tm_min) * 60) + static_cast<std::int64_t>(local.tm_sec);
}

/// auto_login 是否合法（形态非法返回 false）。复用契约 auto-login 的唯一校验真相源。
bool auto_login_valid(const nlohmann::json& auto_login) {
    return !platform::AutoLoginConfig::validate(auto_login).has_value();
}

/// 会话区间可读文本（`login-logout`，用于 issue text）。
std::string window_text(const LoginWindowMatch& window) {
    return window.login_time + "-" + window.logout_time;
}

/// 失败原因码 → 固定中文文案（契约 md-status「失败语义（last_error）」/ td-status §2.5：`message`
/// 为空时按 `code` 映射固定文案，**不得把 code 原文直接展示给用户**；与前端 `MD_LAST_ERROR_TEXT` /
/// `TD_LAST_ERROR_TEXT` 同口径）。未知 code 用各侧兜底文案。
constexpr std::array<std::pair<std::string_view, std::string_view>, 4> kMdFailureCodeText = {{
    {"connect_timeout", "连接超时（30 秒内未连接上前置）"},
    {"login_rejected", "登录被拒绝"},
    {"login_timeout", "登录超时（10 秒内未收到响应）"},
    {"login_parse_error", "登录响应解析失败"},
}};

constexpr std::array<std::pair<std::string_view, std::string_view>, 13> kTdFailureCodeText = {{
    {"connect_timeout", "连接超时（30 秒内未连接上前置）"},
    {"auth_rejected", "认证被柜台拒绝"},
    {"auth_timeout", "认证超时（10 秒内未收到响应）"},
    {"login_rejected", "登录被柜台拒绝"},
    {"login_timeout", "登录超时（10 秒内未收到响应）"},
    {"login_parse_error", "登录响应解析失败"},
    {"day_load_failed", "当日订单/成交基准装载失败"},
    {"login_send_failed", "登录请求发送失败"},
    {"settlement_rejected", "结算单确认被拒"},
    {"instruments_rejected", "合约加载被拒"},
    {"instruments_timeout", "合约加载超时（5 分钟内未收到最后一批响应）"},
    {"position_rejected", "持仓查询失败"},
    {"position_timeout", "持仓查询超时"},
}};

/// TD 英文细状态 → 界面中文状态词（与前端 `TD_STATE_TEXT` 同口径；未知状态值不泄漏英文枚举）。
std::string td_state_text(std::string_view state) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 17> kTdStateText = {{
        {"Idle", "未启动"},
        {"Connecting", "连接中"},
        {"Connected", "已连接"},
        {"Authenticating", "认证中"},
        {"AuthFailed", "认证失败"},
        {"Authenticated", "已认证"},
        {"LoggingIn", "登录中"},
        {"LoginFailed", "登录失败"},
        {"LoggedIn", "已登录"},
        {"Confirming", "确认结算单"},
        {"SettlementConfirmFailed", "结算单确认失败"},
        {"LoadingInstruments", "加载合约"},
        {"InstrumentsLoadFailed", "合约加载失败"},
        {"PositionQueryFailed", "持仓查询失败"},
        {"QueryingSettlement", "查询结算单"},
        {"Ready", "就绪"},
        {"Disconnected", "连接断开"},
    }};
    for (const auto& [state_key, text] : kTdStateText) {
        if (state == state_key) {
            return std::string(text);
        }
    }
    return "未知状态";
}

/// 从 last_error 对象提取可读原因：优先非空 message；message 为空时按 code 映射中文固定文案
/// （未知非空 code 用 fallback）；last_error 非对象或无 message/code 时兜底「未知原因」。
template <std::size_t N>
std::string failure_text(const nlohmann::json& last_error,
                         const std::array<std::pair<std::string_view, std::string_view>, N>& table,
                         std::string_view fallback) {
    if (!last_error.is_object()) {
        return kUnknownFailureReason;
    }
    const auto message_it = last_error.find("message");
    if (message_it != last_error.end() && message_it->is_string()) {
        const std::string message = message_it->get<std::string>();
        if (!message.empty()) {
            return message;
        }
    }
    const auto code_it = last_error.find("code");
    if (code_it != last_error.end() && code_it->is_string()) {
        const std::string code = code_it->get<std::string>();
        for (const auto& [code_key, text] : table) {
            if (code == code_key) {
                return std::string(text);
            }
        }
        if (!code.empty()) {
            return std::string(fallback);
        }
    }
    return kUnknownFailureReason;
}

/// MD 失败原因文案（契约 md-status 失败码表；未知 code → 「登录失败」）。
std::string md_failure_text(const nlohmann::json& last_error) {
    return failure_text(last_error, kMdFailureCodeText, "登录失败");
}

/// TD 失败原因文案（契约 td-status §2.5 失败码表；未知 code → 「交易登录链失败」）。
std::string td_failure_text(const nlohmann::json& last_error) {
    return failure_text(last_error, kTdFailureCodeText, "交易登录链失败");
}

/// 从 td_status 镜像取 last_error 的中文原因；last_error 缺失/非对象按未知原因处理。
std::string td_failure_text_of_status(const nlohmann::json& status) {
    const auto it = status.find("last_error");
    if (it == status.end() || !it->is_object()) {
        return kUnknownFailureReason;
    }
    return td_failure_text(*it);
}

/// MD 状态镜像解析结果：status 合法时 last_error 为 null（无失败）或对象（失败原因）。
struct MdStatusView {
    bool has_failure = false;
    std::string failure_text = {};
    std::string failure_code = {};     ///< last_error.code 原文（日志用）
    std::string failure_message = {};  ///< last_error.message 原文（日志用）
};

/// 解析 md_status；非对象、缺 last_error、或 last_error 既非 null 又非对象 → nullopt（形态非法）。
std::optional<MdStatusView> parse_md_status(const nlohmann::json& md_status) {
    if (!md_status.is_object()) {
        return std::nullopt;
    }
    const auto last_error_it = md_status.find("last_error");
    if (last_error_it == md_status.end()) {
        return std::nullopt;
    }
    if (last_error_it->is_null()) {
        return MdStatusView{false, {}};
    }
    if (!last_error_it->is_object()) {
        return std::nullopt;
    }
    MdStatusView view;
    view.has_failure = true;
    view.failure_text = md_failure_text(*last_error_it);
    const auto code_it = last_error_it->find("code");
    if (code_it != last_error_it->end() && code_it->is_string()) {
        view.failure_code = code_it->get<std::string>();
    }
    const auto message_it = last_error_it->find("message");
    if (message_it != last_error_it->end() && message_it->is_string()) {
        view.failure_message = message_it->get<std::string>();
    }
    return view;
}

/// MD 进度镜像（min/max/current 必须均为整数；desc 仅展示）。
struct MdProgressView {
    std::int64_t min = 0;
    std::int64_t max = 0;
    std::int64_t current = 0;
    std::string desc;
};

/// 解析 progress；非对象或 min/max/current 非整数（含缺失）→ nullopt（形态非法）。
std::optional<MdProgressView> parse_md_progress(const nlohmann::json& progress) {
    if (!progress.is_object()) {
        return std::nullopt;
    }
    const auto min_it = progress.find("min");
    const auto max_it = progress.find("max");
    const auto current_it = progress.find("current");
    if (min_it == progress.end() || max_it == progress.end() || current_it == progress.end()) {
        return std::nullopt;
    }
    if (!min_it->is_number_integer() || !max_it->is_number_integer() ||
        !current_it->is_number_integer()) {
        return std::nullopt;
    }
    MdProgressView view;
    view.min = min_it->get<std::int64_t>();
    view.max = max_it->get<std::int64_t>();
    view.current = current_it->get<std::int64_t>();
    const auto desc_it = progress.find("desc");
    if (desc_it != progress.end() && desc_it->is_string()) {
        view.desc = desc_it->get<std::string>();
    }
    return view;
}

/// 进度可读文本（`current/max`）。
std::string progress_text(std::int64_t current, std::int64_t max) {
    return std::to_string(current) + "/" + std::to_string(max);
}

/// 读取 TD 账户 status 的 state（对象且 state 为字符串才算合法）。
std::optional<std::string> td_state_of(const nlohmann::json& td_status) {
    if (!td_status.is_object()) {
        return std::nullopt;
    }
    const auto state_it = td_status.find("state");
    if (state_it == td_status.end() || !state_it->is_string()) {
        return std::nullopt;
    }
    return state_it->get<std::string>();
}

/// TD 账户进度文本（可选展示：`progress_current`/`progress_max` 均为整数时才写出）。
std::optional<std::string> td_progress_text_of(const nlohmann::json& td_status) {
    if (!td_status.is_object()) {
        return std::nullopt;
    }
    const auto current_it = td_status.find("progress_current");
    const auto max_it = td_status.find("progress_max");
    if (current_it == td_status.end() || max_it == td_status.end() ||
        !current_it->is_number_integer() || !max_it->is_number_integer()) {
        return std::nullopt;
    }
    return progress_text(current_it->get<std::int64_t>(), max_it->get<std::int64_t>());
}

/// TD 账户 td_status 的失败原因原文与进度：用于结构化细节（日志/摘要）与文本拼装。
struct TdStatusSummary {
    std::optional<std::string> state;     ///< 英文细状态
    std::optional<std::string> progress;  ///< `current/max`（字段为整数时）
    std::optional<std::int64_t> progress_current;
    std::optional<std::int64_t> progress_max;
    std::string error_code;
    std::string error_message;
};

TdStatusSummary summarize_td_status(const std::optional<nlohmann::json>& td_status) {
    TdStatusSummary summary;
    if (!td_status.has_value()) {
        return summary;
    }
    summary.state = td_state_of(*td_status);
    summary.progress = td_progress_text_of(*td_status);
    if (td_status->is_object()) {
        const auto current_it = td_status->find("progress_current");
        const auto max_it = td_status->find("progress_max");
        if (current_it != td_status->end() && max_it != td_status->end() &&
            current_it->is_number_integer() && max_it->is_number_integer()) {
            summary.progress_current = current_it->get<std::int64_t>();
            summary.progress_max = max_it->get<std::int64_t>();
        }
        const auto error_it = td_status->find("last_error");
        if (error_it != td_status->end() && error_it->is_object()) {
            const auto code_it = error_it->find("code");
            if (code_it != error_it->end() && code_it->is_string()) {
                summary.error_code = code_it->get<std::string>();
            }
            const auto message_it = error_it->find("message");
            if (message_it != error_it->end() && message_it->is_string()) {
                summary.error_message = message_it->get<std::string>();
            }
        }
    }
    return summary;
}

bool is_td_failed_state(std::string_view state) {
    for (const auto& failed : kTdFailedStates) {
        if (state == failed) {
            return true;
        }
    }
    return false;
}

/// 在会话区间内产生状态相关 issue 时附上会话区间文本。
std::string with_window(const std::string& prefix, const LoginWindowMatch& window) {
    return prefix + "在会话区间 " + window_text(window) + " 内";
}

}  // namespace

SystemAlertCheck make_system_alert_check(std::vector<SystemAlertIssue> issues) {
    bool has_warn = false;
    bool has_unknown = false;
    for (const auto& issue : issues) {
        if (issue.level == "warn") {
            has_warn = true;
        } else if (issue.level == "unknown") {
            has_unknown = true;
        }
    }
    SystemAlertCheck check;
    check.level = has_warn ? "warn" : (has_unknown ? "unknown" : "normal");
    check.issues = std::move(issues);
    return check;
}

nlohmann::json system_alert_issue_to_json(const SystemAlertIssue& issue) {
    return nlohmann::json{
        {"key", issue.key},
        {"level", issue.level},
        {"text", issue.text},
    };
}

nlohmann::json system_alert_check_to_json(const SystemAlertCheck& check) {
    nlohmann::json issues = nlohmann::json::array();
    for (const auto& issue : check.issues) {
        issues.push_back(system_alert_issue_to_json(issue));
    }
    return nlohmann::json{
        {"level", check.level},
        {"issues", std::move(issues)},
    };
}

std::optional<LoginWindowMatch> match_login_window(const nlohmann::json& auto_login,
                                                   std::int64_t now_epoch_seconds) {
    if (!auto_login_valid(auto_login)) {
        return std::nullopt;
    }
    if (!auto_login.at("enabled").get<bool>()) {
        return std::nullopt;
    }
    const auto now_seconds = local_seconds_of_day(now_epoch_seconds);
    if (!now_seconds.has_value()) {
        return std::nullopt;
    }
    std::optional<LoginWindowMatch> best;
    for (const auto& schedule : auto_login.at("schedules")) {
        // auto_login_valid（AutoLoginConfig::validate）已保证 "HH:MM" 合法且 login != logout
        const std::string& login_time = schedule.at("login_time").get_ref<const std::string&>();
        const std::string& logout_time = schedule.at("logout_time").get_ref<const std::string&>();
        const std::int64_t login_seconds =
            static_cast<std::int64_t>(hh_mm_minutes(login_time)) * 60;
        const std::int64_t logout_seconds =
            static_cast<std::int64_t>(hh_mm_minutes(logout_time)) * 60;
        std::optional<std::int64_t> elapsed;
        if (login_seconds < logout_seconds) {
            // 日内区间 [login, logout)
            if (*now_seconds >= login_seconds && *now_seconds < logout_seconds) {
                elapsed = *now_seconds - login_seconds;
            }
        } else {
            // 跨午夜区间 [login, 24:00) ∪ [00:00, logout)；[00:00, logout) 的起点回溯到前一天
            if (*now_seconds >= login_seconds) {
                elapsed = *now_seconds - login_seconds;
            } else if (*now_seconds < logout_seconds) {
                elapsed = (kSecondsPerDay - login_seconds) + *now_seconds;
            }
        }
        if (!elapsed.has_value()) {
            continue;
        }
        // 多个区间同时命中时取最近开始的区间（elapsed 最小）；并列时保留先出现的。
        if (!best.has_value() || *elapsed < best->elapsed_seconds) {
            best = LoginWindowMatch{
                login_time,
                logout_time,
                *elapsed,
                *elapsed < kLoginWindowGraceSeconds,
            };
        }
    }
    return best;
}

SystemAlertCheck evaluate_md_login_check(const std::vector<MdLoginCheckInput>& gateways,
                                         std::int64_t now_epoch_seconds) {
    std::vector<SystemAlertIssue> issues;
    if (gateways.empty()) {
        issues.push_back(SystemAlertIssue{
            kMdIssueNoGateway,
            "unknown",
            "未发现行情源，无法检查登录窗口",
            {},
        });
        return make_system_alert_check(std::move(issues));
    }
    for (const auto& gateway : gateways) {
        const std::string& name = gateway.gateway;
        SystemAlertIssueDetail detail;
        detail.gateway = name;
        if (!gateway.auto_login.has_value()) {
            issues.push_back(SystemAlertIssue{
                "md_auto_login_missing_" + name,
                "unknown",
                "行情源未上报自动登录配置，无法判断登录窗口",
                std::move(detail),
            });
            continue;
        }
        if (!auto_login_valid(*gateway.auto_login)) {
            issues.push_back(SystemAlertIssue{
                "md_auto_login_invalid_" + name,
                "unknown",
                "行情源自动登录配置格式异常，无法判断登录窗口",
                std::move(detail),
            });
            continue;
        }
        const auto window = match_login_window(*gateway.auto_login, now_epoch_seconds);
        if (!window.has_value()) {
            // enabled=false、空排程或不在任何会话区间内：不产生 issue
            continue;
        }
        if (!gateway.md_status.has_value()) {
            issues.push_back(SystemAlertIssue{
                "md_status_missing_" + name,
                "unknown",
                with_window("行情源", *window) + "缺少状态信息，当前状态未知，无法确认登录结果",
                std::move(detail),
            });
            continue;
        }
        const auto status = parse_md_status(*gateway.md_status);
        if (!status.has_value()) {
            issues.push_back(SystemAlertIssue{
                "md_status_invalid_" + name,
                "unknown",
                with_window("行情源", *window) + "状态信息格式异常，当前状态未知，无法确认登录结果",
                std::move(detail),
            });
            continue;
        }
        if (!gateway.progress.has_value()) {
            issues.push_back(SystemAlertIssue{
                "md_progress_missing_" + name,
                "unknown",
                with_window("行情源", *window) + "缺少会话进度信息，当前状态未知，无法确认是否就绪",
                std::move(detail),
            });
            continue;
        }
        const auto progress = parse_md_progress(*gateway.progress);
        if (!progress.has_value()) {
            issues.push_back(SystemAlertIssue{
                "md_progress_invalid_" + name,
                "unknown",
                with_window("行情源", *window) +
                    "会话进度信息格式异常，当前状态未知，无法确认是否就绪",
                std::move(detail),
            });
            continue;
        }
        const bool ready = progress->max > progress->min && progress->current >= progress->max;
        if (ready) {
            continue;
        }
        detail.progress_current = progress->current;
        detail.progress_max = progress->max;
        if (!progress->desc.empty()) {
            detail.stage = progress->desc;
        }
        if (status->has_failure) {
            detail.error_code = status->failure_code;
            detail.error_message = status->failure_message;
        }
        if (status->has_failure && progress->current > progress->min) {
            // 失败态立即告警（不等宽限）：停在登录链中间态且 last_error 非空
            issues.push_back(SystemAlertIssue{
                "md_login_failed_" + name,
                "warn",
                with_window("行情源", *window) + "登录失败：" + status->failure_text +
                    "（当前进度 " + progress_text(progress->current, progress->max) + "）",
                std::move(detail),
            });
            continue;
        }
        if (!window->within_grace) {
            std::string text = with_window("行情源", *window) +
                               "已超过登录宽限期仍未就绪：当前进度 " +
                               progress_text(progress->current, progress->max);
            if (!progress->desc.empty()) {
                text += "（" + progress->desc + "）";
            }
            if (status->has_failure) {
                text += "；上次失败：" + status->failure_text;
            }
            issues.push_back(SystemAlertIssue{
                "md_not_ready_" + name,
                "warn",
                std::move(text),
                std::move(detail),
            });
        }
    }
    return make_system_alert_check(std::move(issues));
}

SystemAlertCheck evaluate_td_login_check(const std::vector<TdLoginCheckInput>& gateways,
                                         std::int64_t now_epoch_seconds) {
    std::vector<SystemAlertIssue> issues;
    if (gateways.empty()) {
        issues.push_back(SystemAlertIssue{
            kTdIssueNoGateway,
            "unknown",
            "未发现交易接口，无法检查登录窗口",
            {},
        });
        return make_system_alert_check(std::move(issues));
    }
    for (const auto& gateway : gateways) {
        const std::string& name = gateway.gateway;
        SystemAlertIssueDetail gateway_detail;
        gateway_detail.gateway = name;
        if (!gateway.auto_login.has_value()) {
            issues.push_back(SystemAlertIssue{
                "td_auto_login_missing_" + name,
                "unknown",
                "交易接口未上报自动登录配置，无法判断登录窗口",
                std::move(gateway_detail),
            });
            continue;
        }
        if (!auto_login_valid(*gateway.auto_login)) {
            issues.push_back(SystemAlertIssue{
                "td_auto_login_invalid_" + name,
                "unknown",
                "交易接口自动登录配置格式异常，无法判断登录窗口",
                std::move(gateway_detail),
            });
            continue;
        }
        const auto window = match_login_window(*gateway.auto_login, now_epoch_seconds);
        if (!window.has_value()) {
            // enabled=false、空排程或不在任何会话区间内：不产生 issue
            continue;
        }
        for (const auto& account : gateway.accounts) {
            if (!account.enabled) {
                continue;  // TD 只检查启用账户
            }
            const std::string label = "交易账户 " + account.account_id;
            const std::string window_label = label + " ";
            SystemAlertIssueDetail detail = gateway_detail;
            detail.account_id = account.account_id;
            const TdStatusSummary summary = summarize_td_status(account.td_status);
            detail.state = summary.state.value_or("");
            detail.progress_current = summary.progress_current;
            detail.progress_max = summary.progress_max;
            detail.error_code = summary.error_code;
            detail.error_message = summary.error_message;
            const std::string progress_suffix =
                summary.progress.has_value() ? "（进度 " + *summary.progress + "）" : "";
            if (summary.state.has_value() && is_td_failed_state(*summary.state)) {
                // 进入登录失败态立即告警（不等宽限）
                issues.push_back(SystemAlertIssue{
                    "td_account_login_failed_" + account.account_id,
                    "warn",
                    with_window(window_label, *window) + "登录失败：当前状态 " +
                        td_state_text(*summary.state) + "，原因：" +
                        td_failure_text_of_status(*account.td_status) + progress_suffix,
                    std::move(detail),
                });
                continue;
            }
            if (account.online_ready || (summary.state.has_value() && *summary.state == "Ready")) {
                continue;
            }
            if (!account.td_status.has_value()) {
                issues.push_back(SystemAlertIssue{
                    "td_account_status_missing_" + account.account_id,
                    "unknown",
                    with_window(window_label, *window) +
                        "缺少状态信息，当前状态未知，无法确认登录结果",
                    std::move(detail),
                });
                continue;
            }
            if (!summary.state.has_value()) {
                issues.push_back(SystemAlertIssue{
                    "td_account_status_invalid_" + account.account_id,
                    "unknown",
                    with_window(window_label, *window) +
                        "状态信息格式异常，当前状态未知，无法确认登录结果",
                    std::move(detail),
                });
                continue;
            }
            if (!window->within_grace) {
                issues.push_back(SystemAlertIssue{
                    "td_account_not_ready_" + account.account_id,
                    "warn",
                    with_window(window_label, *window) + "已超过登录宽限期仍未就绪：当前状态 " +
                        td_state_text(*summary.state) + progress_suffix,
                    std::move(detail),
                });
            }
        }
    }
    return make_system_alert_check(std::move(issues));
}

}  // namespace dztrader::webui
