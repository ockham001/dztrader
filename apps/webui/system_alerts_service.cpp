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

constexpr const char* kMdNotifyPrefix = "行情网关（MD）检查异常：";
constexpr const char* kTdNotifyPrefix = "交易网关（TD）检查异常：";
constexpr const char* kStgNotifyPrefix = "策略持仓检查异常：";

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

/// 跃迁通知正文：中文前缀 + 本轮 warn issues 的 text 用「；」连接。
std::string warn_summary(std::string_view prefix, const SystemAlertCheck& check) {
    std::string message(prefix);
    bool first = true;
    for (const auto& issue : check.issues) {
        if (issue.level != "warn") {
            continue;
        }
        if (!first) {
            message.append("；");
        }
        message.append(issue.text);
        first = false;
    }
    return message;
}

/// 顶层 `evaluated_at` 之外的载荷内容（用于「内容变化」比较）。
nlohmann::json comparable_payload(const nlohmann::json& payload) {
    nlohmann::json comparable = payload;
    comparable.erase("evaluated_at");
    return comparable;
}

/// 单检查级别跃迁判定：仅 非 warn → warn 写一条通知；每轮都更新上一轮 level。
void dispatch_level_transition(const SystemAlertsOptions& options,
                               std::string_view check_key,
                               std::string_view notify_prefix,
                               const SystemAlertCheck& check,
                               std::int64_t now_sec,
                               std::string& previous_level) {
    if (check.level == "warn" && previous_level != "warn") {
        if (options.notify) {
            options.notify(nlohmann::json{{"source", "dzweb"},
                                          {"level", "warning"},
                                          {"message", warn_summary(notify_prefix, check)},
                                          {"timestamp", now_sec},
                                          {"popup", false}});
            SPDLOG_INFO("system alerts transition notified | check={} timestamp={}", check_key,
                        now_sec);
        } else {
            SPDLOG_DEBUG("system alerts transition skipped without notify sink | check={}",
                         check_key);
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

    dispatch_level_transition(options_, "md", kMdNotifyPrefix, evaluation.md, now_sec,
                              previous_md_level_);
    dispatch_level_transition(options_, "td", kTdNotifyPrefix, evaluation.td, now_sec,
                              previous_td_level_);
    dispatch_level_transition(options_, "stg", kStgNotifyPrefix, evaluation.stg, now_sec,
                              previous_stg_level_);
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
