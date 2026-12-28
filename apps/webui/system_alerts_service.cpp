/**
 * @file system_alerts_service.cpp
 * @brief dzweb 后台评估服务实现（#1125 / #1126，契约 webui-ws §2.6 / ADR 0091）。
 *
 * 调度（5 秒滑动去抖 + 30 秒周期兜底 + 启动首评）、镜像/WS 全量发布、MD/TD 输入收集、
 * 持仓匹配（STG）与检查级别跃迁通知。全部状态仅在 IO 线程访问（不加锁）；时钟/定时器/
 * 通知/在线账户集合/交易库路径由 `SystemAlertsOptions` 注入，测试用假实现。
 */

#include "system_alerts_service.h"

#include "frame_router.h"
#include "logical_position_service.h"
#include "position_matching.h"
#include "position_matching_source.h"
#include "process_mirror.h"
#include "td_account_scope.h"
#include "td_account_registry.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <initializer_list>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace dztrader::webui {
namespace {

constexpr std::string_view kMdGatewayPrefix = "dzmd_";
constexpr std::string_view kTdGatewayPrefix = "dztd_";

constexpr const char* kStgTextLogicalNotReady =
    "逻辑持仓镜像尚未完成启动同步，策略持仓匹配暂不可用";
constexpr const char* kStgTextTradeDbUnavailablePrefix = "交易库不可读，无法评估策略持仓匹配：";

bool has_prefix(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
}

/// 网关发现（MD/TD 共用）：`process_config` 顶层以 prefix 开头的条目 ∪ 镜像中含任一指定
/// domain 且实例名以 prefix 开头的实例（无排程/状态镜像的已配置网关也要进入网关集合，
/// 由检查产出 unknown，不伪装正常）。
std::set<std::string> discover_gateways(const ProcessMirror& process_mirror,
                                        const MirrorStore& mirror,
                                        std::string_view prefix,
                                        std::initializer_list<std::string_view> mirror_domains) {
    std::set<std::string> gateways;
    const auto process_configs = process_mirror.get_all_process_configs();
    if (process_configs.has_value() && process_configs->is_object()) {
        for (auto it = process_configs->begin(); it != process_configs->end(); ++it) {
            if (has_prefix(it.key(), prefix)) {
                gateways.insert(it.key());
            }
        }
    }
    const nlohmann::json& snapshot = mirror.snapshot();
    if (snapshot.is_object()) {
        for (auto it = snapshot.begin(); it != snapshot.end(); ++it) {
            if (!has_prefix(it.key(), prefix) || !it.value().is_object()) {
                continue;
            }
            for (const auto domain : mirror_domains) {
                if (it.value().find(std::string(domain)) != it.value().end()) {
                    gateways.insert(it.key());
                    break;
                }
            }
        }
    }
    return gateways;
}

std::int64_t system_clock_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string join_values(const std::vector<std::string>& values, std::string_view separator) {
    std::string result;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i > 0) {
            result.append(separator);
        }
        result.append(values[i]);
    }
    return result;
}

/// 升序去重（账户 ID / 行情源名列表按升序、顿号连接）。
std::vector<std::string> sorted_unique(std::vector<std::string> values) {
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
    return values;
}

/// 取 issue key 前缀后的标识（detail 缺失时的兜底解析）。
std::string key_suffix(const std::string& key, std::string_view prefix) {
    return has_prefix(key, prefix) ? key.substr(prefix.size()) : std::string();
}

/// MD 通知摘要（#1237 / spec #1228）：登录失败 → 登录未就绪，固定顺序用「；」连接；
/// 行情源名升序、顿号分隔。
std::string md_warn_summary(const SystemAlertCheck& check) {
    std::vector<std::string> failed;
    std::vector<std::string> not_ready;
    for (const auto& issue : check.issues) {
        if (issue.level != "warn") {
            continue;
        }
        if (has_prefix(issue.key, "md_login_failed_")) {
            const std::string gateway = !issue.detail.gateway.empty()
                                            ? issue.detail.gateway
                                            : key_suffix(issue.key, "md_login_failed_");
            if (!gateway.empty()) {
                failed.push_back(gateway);
            }
        } else if (has_prefix(issue.key, "md_not_ready_")) {
            const std::string gateway = !issue.detail.gateway.empty()
                                            ? issue.detail.gateway
                                            : key_suffix(issue.key, "md_not_ready_");
            if (!gateway.empty()) {
                not_ready.push_back(gateway);
            }
        }
    }
    std::string summary;
    if (!failed.empty()) {
        summary += "行情源登录失败：" + join_values(sorted_unique(std::move(failed)), "、");
    }
    if (!not_ready.empty()) {
        if (!summary.empty()) {
            summary += "；";
        }
        summary += "行情源登录未就绪：" + join_values(sorted_unique(std::move(not_ready)), "、") +
                   " 已超过登录宽限期";
    }
    return summary;
}

/// TD 通知摘要（#1237 / spec #1228）：登录失败 → 登录未就绪，固定顺序用「；」连接；
/// 账户 ID 升序、顿号分隔。
std::string td_warn_summary(const SystemAlertCheck& check) {
    std::vector<std::string> failed;
    std::vector<std::string> not_ready;
    for (const auto& issue : check.issues) {
        if (issue.level != "warn") {
            continue;
        }
        if (has_prefix(issue.key, "td_account_login_failed_")) {
            const std::string account = !issue.detail.account_id.empty()
                                            ? issue.detail.account_id
                                            : key_suffix(issue.key, "td_account_login_failed_");
            if (!account.empty()) {
                failed.push_back(account);
            }
        } else if (has_prefix(issue.key, "td_account_not_ready_")) {
            const std::string account = !issue.detail.account_id.empty()
                                            ? issue.detail.account_id
                                            : key_suffix(issue.key, "td_account_not_ready_");
            if (!account.empty()) {
                not_ready.push_back(account);
            }
        }
    }
    std::string summary;
    if (!failed.empty()) {
        summary += "交易账户登录失败：" + join_values(sorted_unique(std::move(failed)), "、");
    }
    if (!not_ready.empty()) {
        if (!summary.empty()) {
            summary += "；";
        }
        summary += "交易账户登录未就绪：" + join_values(sorted_unique(std::move(not_ready)), "、") +
                   " 已超过登录宽限期";
    }
    return summary;
}

/// STG 通知摘要（#1237 / spec #1228）：全部 warn 级持仓问题聚合为
/// `策略持仓不匹配：账户 <账户 ID 列表> 共 <N> 个合约`（N = warning 级 (账户, 合约) 总数）。
std::string stg_warn_summary(const SystemAlertCheck& check) {
    std::vector<std::string> accounts;
    std::size_t count = 0;
    for (const auto& issue : check.issues) {
        if (issue.level != "warn") {
            continue;
        }
        ++count;
        if (!issue.detail.account_id.empty()) {
            accounts.push_back(issue.detail.account_id);
        }
    }
    if (count == 0) {
        return {};
    }
    return "策略持仓不匹配：账户 " + join_values(sorted_unique(std::move(accounts)), "、") +
           " 共 " + std::to_string(count) + " 个合约";
}

std::string warn_summary(std::string_view check_key, const SystemAlertCheck& check) {
    if (check_key == "md") {
        return md_warn_summary(check);
    }
    if (check_key == "td") {
        return td_warn_summary(check);
    }
    if (check_key == "stg") {
        return stg_warn_summary(check);
    }
    return {};
}

/// 追加一个日志字段（值含空格 / `=` / 引号 / 反斜杠或自由文本时双引号包裹并转义）。
void append_log_field(std::string& out,
                      std::string_view key,
                      std::string_view value,
                      bool force_quote = false) {
    if (!out.empty()) {
        out.push_back(' ');
    }
    out.append(key);
    out.push_back('=');
    bool needs_quote = force_quote || value.empty();
    for (char ch : value) {
        if (ch == ' ' || ch == '=' || ch == '"' || ch == '\\' || ch == '\t' || ch == '\n' ||
            ch == '\r') {
            needs_quote = true;
            break;
        }
    }
    if (!needs_quote) {
        out.append(value);
        return;
    }
    out.push_back('"');
    for (char ch : value) {
        switch (ch) {
            case '\\':
                out.append("\\\\");
                break;
            case '"':
                out.append("\\\"");
                break;
            case '\n':
            case '\r':
            case '\t':
                out.push_back(' ');
                break;
            default:
                out.push_back(ch);
                break;
        }
    }
    out.push_back('"');
}

/// 首次转入 warn 的结构化 WARN 日志字段（英文 `prose | k=v`；只含 warn 级 issue 细节；
/// 不写 issues[].text 或中文通知正文）。
std::string warn_log_detail(const SystemAlertCheck& check) {
    std::string out;
    std::size_t index = 0;
    for (const auto& issue : check.issues) {
        if (issue.level != "warn") {
            continue;
        }
        const std::string prefix = "issue_" + std::to_string(index) + "_";
        append_log_field(out, prefix + "key", issue.key);
        const SystemAlertIssueDetail& detail = issue.detail;
        if (!detail.gateway.empty()) {
            append_log_field(out, prefix + "gateway", detail.gateway);
        }
        if (!detail.account_id.empty()) {
            append_log_field(out, prefix + "account", detail.account_id);
        }
        if (!detail.instrument_id.empty()) {
            append_log_field(out, prefix + "instrument", detail.instrument_id);
        }
        if (!detail.state.empty()) {
            append_log_field(out, prefix + "state", detail.state);
        }
        if (!detail.stage.empty()) {
            append_log_field(out, prefix + "stage", detail.stage, /*force_quote=*/true);
        }
        if (detail.progress_current.has_value() && detail.progress_max.has_value()) {
            append_log_field(out, prefix + "progress",
                             std::to_string(*detail.progress_current) + "/" +
                                 std::to_string(*detail.progress_max));
        }
        if (detail.actual_net.has_value()) {
            append_log_field(out, prefix + "actual_net", std::to_string(*detail.actual_net));
        }
        if (detail.strategy_net.has_value()) {
            append_log_field(out, prefix + "strategy_net", std::to_string(*detail.strategy_net));
        }
        if (detail.position_diff.has_value()) {
            append_log_field(out, prefix + "position_diff", std::to_string(*detail.position_diff));
        }
        if (detail.unknown_direction) {
            append_log_field(out, prefix + "unknown_direction", "true");
        }
        if (!detail.error_code.empty()) {
            append_log_field(out, prefix + "error_code", detail.error_code);
        }
        if (!detail.error_message.empty()) {
            append_log_field(out, prefix + "error_message", detail.error_message,
                             /*force_quote=*/true);
        }
        ++index;
    }
    return out;
}

/// 顶层 `evaluated_at` 之外的载荷内容（用于「内容变化」比较）。
nlohmann::json comparable_payload(const nlohmann::json& payload) {
    nlohmann::json comparable = payload;
    comparable.erase("evaluated_at");
    return comparable;
}

/// 单检查级别跃迁判定：仅 非 warn → warn 写一条通知与一条结构化 WARN 日志；
/// 每轮都更新上一轮 level。unknown 跃迁不写；持续 warn 不重复。
void dispatch_level_transition(const SystemAlertsOptions& options,
                               std::string_view check_key,
                               const SystemAlertCheck& check,
                               std::int64_t now_sec,
                               std::string& previous_level) {
    if (check.level == "warn" && previous_level != "warn") {
        std::size_t warn_count = 0;
        for (const auto& issue : check.issues) {
            if (issue.level == "warn") {
                ++warn_count;
            }
        }
        if (options.notify) {
            options.notify(nlohmann::json{{"source", "dzweb"},
                                          {"level", "warning"},
                                          {"message", warn_summary(check_key, check)},
                                          {"timestamp", now_sec},
                                          {"popup", false}});
            SPDLOG_INFO("system alerts transition notified | check={} timestamp={}", check_key,
                        now_sec);
        } else {
            SPDLOG_DEBUG("system alerts transition skipped without notify sink | check={}",
                         check_key);
        }
        if (warn_count > 0) {
            SPDLOG_WARN("system alerts check entered warn | check={} warn_count={} {}", check_key,
                        warn_count, warn_log_detail(check));
        }
    }
    previous_level = check.level;
}

}  // namespace

SystemAlertsService::SystemAlertsService(MirrorStore& mirror,
                                         ProcessMirror& process_mirror,
                                         TdAccountRegistry& td_accounts,
                                         LogicalPositionService& logical_positions,
                                         WsBroadcaster& ws,
                                         SystemAlertsOptions options)
    : mirror_(mirror),
      process_mirror_(process_mirror),
      td_accounts_(td_accounts),
      logical_positions_(logical_positions),
      ws_(ws),
      options_(std::move(options)) {
    if (!options_.clock) {
        options_.clock = [] { return system_clock_now_ms(); };
    }
}

std::int64_t SystemAlertsService::now_ms() const {
    return options_.clock ? options_.clock() : system_clock_now_ms();
}

void SystemAlertsService::start() {
    if (started_) {
        return;
    }
    started_ = true;
    if (!options_.timer) {
        return;
    }
    options_.timer(0, [this] { evaluate_now(); });
    schedule_fallback();
}

void SystemAlertsService::schedule_fallback() {
    if (!options_.timer) {
        return;
    }
    options_.timer(kSystemAlertsFallbackMs, [this] {
        evaluate_now();
        schedule_fallback();
    });
}

void SystemAlertsService::touch() {
    ++debounce_generation_;
    if (!options_.timer) {
        return;
    }
    const std::uint64_t generation = debounce_generation_;
    options_.timer(kSystemAlertsDebounceMs, [this, generation] {
        if (generation != debounce_generation_) {
            return;
        }
        evaluate_now();
    });
}

SystemAlertsService::Evaluation SystemAlertsService::build_evaluation(
    std::int64_t now_ms_value) const {
    const std::int64_t now_sec = now_ms_value / 1000;
    Evaluation evaluation;
    evaluation.md = evaluate_md_login_check(collect_md_inputs(), now_sec);
    evaluation.td = evaluate_td_login_check(collect_td_inputs(), now_sec);

    bool positions_ready = false;
    std::optional<std::string> positions_reason;
    nlohmann::json positions = nlohmann::json::array();
    if (!logical_positions_.ready()) {
        // 逻辑持仓镜像未完成启动同步：STG unknown，且不查交易库（契约 webui-ws §2.6）。
        positions_reason = kPositionsReasonLogicalNotReady;
        evaluation.stg = make_system_alert_check(
            {SystemAlertIssue{kStgIssueLogicalNotReady, "unknown", kStgTextLogicalNotReady}});
    } else {
        std::vector<std::string> online_accounts;
        if (options_.online_accounts) {
            online_accounts = options_.online_accounts();
        }
        const std::vector<std::string> scope_accounts =
            td_dashboard_account_scope(&td_accounts_, online_accounts);
        const std::string trade_db_path =
            options_.trade_db_path ? options_.trade_db_path() : std::string();
        const PositionSourceResult source = read_position_snapshot(trade_db_path, scope_accounts);
        if (!source.ok) {
            // 交易库不可读/查询失败：不伪造 0 或匹配。
            positions_reason = kPositionsReasonTradeDbUnavailable;
            const std::string text =
                std::format("{}{}", kStgTextTradeDbUnavailablePrefix, source.reason_text);
            evaluation.stg = make_system_alert_check(
                {SystemAlertIssue{kStgIssueTradeDbUnavailable, "unknown", text}});
        } else {
            positions_ready = true;
            PositionMatchingResult matching =
                evaluate_position_matching(source.rows, source.snapshot_accounts,
                                           logical_positions_.aggregate(), scope_accounts);
            evaluation.stg = std::move(matching.stg);
            for (const auto& match : matching.positions) {
                positions.push_back(position_match_to_json(match));
            }
        }
    }

    evaluation.payload = nlohmann::json{{"evaluated_at", now_ms_value},
                                        {"positions_ready", positions_ready},
                                        {"checks",
                                         {{"md", system_alert_check_to_json(evaluation.md)},
                                          {"td", system_alert_check_to_json(evaluation.td)},
                                          {"stg", system_alert_check_to_json(evaluation.stg)}}},
                                        {"positions", std::move(positions)}};
    if (positions_reason.has_value()) {
        evaluation.payload["positions_reason"] = *positions_reason;
    }
    return evaluation;
}

std::vector<MdLoginCheckInput> SystemAlertsService::collect_md_inputs() const {
    const std::set<std::string> gateways = discover_gateways(
        process_mirror_, mirror_, kMdGatewayPrefix, {"auto_login", "md_status", "progress"});

    std::vector<MdLoginCheckInput> inputs;
    inputs.reserve(gateways.size());
    for (const auto& gateway : gateways) {
        MdLoginCheckInput input;
        input.gateway = gateway;
        input.auto_login = process_mirror_.get_auto_login(gateway);
        input.md_status = process_mirror_.get_gateway_status(gateway);
        const auto instance = mirror_.instance(gateway);
        const auto progress_it = instance.find(std::string(kDomainProgress));
        if (progress_it != instance.end()) {
            input.progress = *progress_it;
        }
        inputs.push_back(std::move(input));
    }
    return inputs;
}

std::vector<TdLoginCheckInput> SystemAlertsService::collect_td_inputs() const {
    std::set<std::string> gateways =
        discover_gateways(process_mirror_, mirror_, kTdGatewayPrefix, {"auto_login", "td_config"});
    const auto entries = td_accounts_.entries();
    for (const auto& entry : entries) {
        if (!entry.gateway.empty()) {
            gateways.insert(entry.gateway);
        }
    }

    std::set<std::string> online_accounts;
    if (options_.online_accounts) {
        const auto online = options_.online_accounts();
        online_accounts.insert(online.begin(), online.end());
    }

    std::vector<TdLoginCheckInput> inputs;
    inputs.reserve(gateways.size());
    for (const auto& gateway : gateways) {
        TdLoginCheckInput input;
        input.gateway = gateway;
        input.auto_login = process_mirror_.get_auto_login(gateway);
        for (const auto& entry : entries) {
            if (entry.gateway != gateway) {
                continue;
            }
            TdAccountCheckInput account;
            account.account_id = entry.account_id;
            account.enabled = entry.enabled;
            account.online_ready = online_accounts.contains(entry.account_id);
            const auto instance = mirror_.instance(entry.account_id);
            const auto status_it = instance.find(std::string(kDomainTdStatus));
            if (status_it != instance.end()) {
                account.td_status = *status_it;
            }
            input.accounts.push_back(std::move(account));
        }
        std::sort(input.accounts.begin(), input.accounts.end(),
                  [](const TdAccountCheckInput& lhs, const TdAccountCheckInput& rhs) {
                      return lhs.account_id < rhs.account_id;
                  });
        inputs.push_back(std::move(input));
    }
    return inputs;
}

void SystemAlertsService::evaluate_now() {
    ++evaluation_count_;
    const std::int64_t now = now_ms();
    const std::int64_t now_sec = now / 1000;
    const Evaluation evaluation = build_evaluation(now);

    bool changed = true;
    if (last_published_.has_value()) {
        changed = comparable_payload(*last_published_) != comparable_payload(evaluation.payload);
    }
    if (changed) {
        mirror_.update(std::string(kMasterInstance), kDomainSystemAlerts, evaluation.payload);
        ws_.broadcast("system_alerts", "", evaluation.payload);
        last_published_ = evaluation.payload;
        SPDLOG_INFO("system alerts published | evaluated_at={} md={} td={} stg={}", now,
                    evaluation.md.level, evaluation.td.level, evaluation.stg.level);
    } else {
        SPDLOG_DEBUG("system alerts unchanged | evaluated_at={}", now);
    }

    dispatch_level_transition(options_, "md", evaluation.md, now_sec, previous_md_level_);
    dispatch_level_transition(options_, "td", evaluation.td, now_sec, previous_td_level_);
    dispatch_level_transition(options_, "stg", evaluation.stg, now_sec, previous_stg_level_);
}

bool is_system_alerts_trigger_frame(DzFrameType type) {
    switch (type) {
        case DZ_FRAME_ORDER_REPORT:
        case DZ_FRAME_TRADE_REPORT:
        case DZ_FRAME_POSITION_INFO:
        case DZ_FRAME_TRADING_ACCOUNT:
        case DZ_FRAME_ACCOUNT_STATUS:
        case DZ_FRAME_SET_LOGICAL_POSITION:
        case DZ_FRAME_RTN_LOGICAL_POSITIONS:
        case DZ_FRAME_RTN_PROCESS_CONFIG:
        case DZ_FRAME_RTN_PROCESS_STATUS:
        case DZ_FRAME_RTN_AUTO_LOGIN:
        case DZ_FRAME_RTN_MD_STATUS:
        case DZ_FRAME_RTN_PROGRESS:
        case DZ_FRAME_TD_RTN_CONFIG:
        case DZ_FRAME_TD_RTN_STATUS:
            return true;
        default:
            return false;
    }
}

void register_system_alerts_triggers(FrameRouter& router,
                                     std::shared_ptr<SystemAlertsService> service) {
    if (!service) {
        return;
    }
    router.add_observer([poster = router.poster(), service](DzFrameType type) {
        if (!is_system_alerts_trigger_frame(type)) {
            return;
        }
        poster([service] { service->touch(); });
    });
}

}  // namespace dztrader::webui
