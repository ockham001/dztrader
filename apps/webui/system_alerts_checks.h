#ifndef DZTRADER_WEBUI_SYSTEM_ALERTS_CHECKS_H_
#define DZTRADER_WEBUI_SYSTEM_ALERTS_CHECKS_H_

/**
 * @file system_alerts_checks.h
 * @brief system_alerts 后台检查的纯逻辑（#1125，契约 webui-ws §2.6 / ADR 0091 决策 6）。
 *
 * 本模块不读取镜像、不依赖线程与真实时钟：调用方提取好输入与当前 Unix 秒（按进程本地
 * 时区换算本地时间/日期），返回检查项列表，便于确定性单测。镜像读取、调度、发布与
 * 状态跃迁通知由 `SystemAlertsService` 承担。
 *
 * 登录窗口检查（MD / TD）口径（契约 webui-ws §2.6「checks.md / checks.td」）：
 * - 仅当网关 `auto_login` 镜像 `enabled=true` 且当前本地时间位于任一
 *   `[login_time, logout_time)` 会话区间（含跨午夜 `[login_time, 24:00) ∪ [00:00, logout_time)`）
 *   内才检查；区间外或 `enabled=false` 不产生任何 issue（检查级别 `normal`）。
 * - 宽限：从当前区间 `login_time` 起 60 秒；宽限内未就绪不告警。
 * - 进入登录失败态立即 `warn`（不等宽限）：
 *   - MD：`progress` 停在登录链中间态（`current > min`）且 `md_status.last_error` 非空；
 *   - TD：账户 `td_status.state` 属于五个失败态之一
 *     （AuthFailed / LoginFailed / SettlementConfirmFailed / InstrumentsLoadFailed /
 *     PositionQueryFailed）。
 * - 宽限后仍未就绪 / 区间内掉线（未 Ready）→ `warn`：
 *   - MD 就绪 = `progress` 为确定进度（`max > min`）且 `current >= max`；
 *   - TD 账户就绪 = 在线（Ready）账户集合含该账户，或 `td_status.state == "Ready"`。
 * - TD 只检查启用账户（`enabled=true`）；禁用账户跳过。
 * - 无可用排程/状态镜像、或网关集合为空 → `unknown`，不伪装正常。
 * - `issues` 的 `key` 为稳定 `snake_case` 机器标识（按网关/账户冻结在 key 里），`text`
 *   为面向交易员的中文可读说明（#1237 文案规范：中文自然句、状态用中文界面词、使用
 *   「交易接口 / 行情源 / 会话区间 / 登录宽限期」术语，不出现 `state=` / 英文状态枚举 /
 *   网关进程名 / 机器结构；保留账户 ID、会话区间、状态中文名、进度当前/总、失败原因）；
 *   `level` 仅 `"warn"` 或 `"unknown"`。
 * - `detail` 是内部结构化排障细节（不序列化进 `system_alerts` 载荷）：服务侧据此聚合
 *   通知摘要并在首次转入 warn 时写结构化 WARN 日志。
 */

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace dztrader::webui {

/// 登录窗口宽限时长（秒）：从当前区间 `login_time` 起算（契约 webui-ws §2.6）。
inline constexpr std::int64_t kLoginWindowGraceSeconds = 60;
/// 网关集合为空时的检查 issue key（unknown，不伪装正常）：见 evaluate_*_login_check。
inline constexpr const char* kMdIssueNoGateway = "md_no_gateway";
inline constexpr const char* kTdIssueNoGateway = "td_no_gateway";

/// 检查项结构化排障细节（不进入 WS 载荷；供通知摘要聚合与首次转入 warn 的 WARN 日志消费）。
struct SystemAlertIssueDetail {
    std::string gateway;        ///< MD/TD 网关（行情源/交易接口）进程名
    std::string account_id;     ///< TD 账户 ID / STG 账户 ID
    std::string instrument_id;  ///< STG 合约代码
    std::string state;          ///< TD 英文细状态（日志用）
    std::string stage;          ///< MD 登录进度说明（progress.desc）
    std::string error_code;     ///< last_error.code 原文（日志用）
    std::string error_message;  ///< last_error.message 原文（日志用；可能为空）
    std::optional<std::int64_t> progress_current;
    std::optional<std::int64_t> progress_max;
    std::optional<std::int64_t> actual_net;
    std::optional<std::int64_t> strategy_net;
    std::optional<std::int64_t> position_diff;
    bool unknown_direction = false;  ///< STG 未知方向保守判不匹配
};

/// 检查项（`checks.{md,td,stg}.issues[]` 元素）。
struct SystemAlertIssue {
    std::string key;                     ///< 稳定 snake_case 机器标识
    std::string level;                   ///< "warn" 或 "unknown"
    std::string text;                    ///< 可读中文展示文本
    SystemAlertIssueDetail detail = {};  ///< 结构化排障细节（不序列化进载荷）
};

/// 单个检查（`checks.md` / `checks.td` / `checks.stg`）。
/// `level` 由 `issues` 聚合：任一 `warn` → `warn`；否则任一 `unknown` → `unknown`；
/// 否则 `normal`。调用方不得自定义 `level`（统一经 {@link make_system_alert_check}）。
struct SystemAlertCheck {
    std::string level = "normal";
    std::vector<SystemAlertIssue> issues;
};

/// 按聚合规则生成检查（level 只由 issues 决定）。
SystemAlertCheck make_system_alert_check(std::vector<SystemAlertIssue> issues);

/// 转 JSON（契约 webui-ws §2.6 字段形状：`{key, level, text}` / `{level, issues}`）。
nlohmann::json system_alert_issue_to_json(const SystemAlertIssue& issue);
nlohmann::json system_alert_check_to_json(const SystemAlertCheck& check);

/// 当前本地时刻命中的会话区间。
struct LoginWindowMatch {
    std::string login_time;            ///< 当前区间 login_time（"HH:MM"）
    std::string logout_time;           ///< 当前区间 logout_time（"HH:MM"）
    std::int64_t elapsed_seconds = 0;  ///< 当前本地时刻距当前区间起点的秒数（>= 0）
    bool within_grace = false;         ///< elapsed_seconds < kLoginWindowGraceSeconds
};

/// 按 `auto_login` 镜像（`{enabled, schedules:[{login_time, logout_time}]}`）与当前
/// Unix 秒（按进程本地时区换算本地时间/日期）判断当前是否位于某个会话区间。
///
/// - `enabled=false`、区间外、或配置形态非法（非对象 / `enabled` 非布尔 / `schedules`
///   非数组 / 时间非合法 "HH:MM" / `login_time == logout_time`）→ `nullopt`；
/// - 跨午夜（`login_time > logout_time`）的区间为 `[login_time, 24:00) ∪ [00:00, logout_time)`，
///   当前在 `[00:00, logout_time)` 时区间起点回溯到前一天；
/// - 多个区间同时命中时取 **最近开始** 的区间（宽限最小）。
std::optional<LoginWindowMatch> match_login_window(const nlohmann::json& auto_login,
                                                   std::int64_t now_epoch_seconds);

/// MD 单网关登录窗口检查输入（全部为可选镜像快照，`nullopt` = 尚未收到该域）。
struct MdLoginCheckInput {
    std::string gateway;                       ///< 行情网关进程名（如 `dzmd_ctp`）
    std::optional<nlohmann::json> auto_login;  ///< 镜像 `auto_login` 域
    std::optional<nlohmann::json> md_status;   ///< 镜像 `md_status` 域（`last_error` 失败原因）
    std::optional<nlohmann::json> progress;    ///< 镜像 `progress` 域（min/max/current/desc）
};

/// MD 检查（`checks.md`）：按网关逐个产出 issues 并聚合。网关顺序按输入顺序。
/// `gateways` 为空 → 返回 `md_no_gateway`（unknown）。
///
/// 稳定 key（`<gateway>` 为输入里的网关名）：
/// - `md_auto_login_missing_<gateway>`（unknown）：未收到 auto_login 镜像；
/// - `md_auto_login_invalid_<gateway>`（unknown）：auto_login 形态非法；
/// - `md_status_missing_<gateway>` / `md_progress_missing_<gateway>`（unknown）：
///   窗口内缺状态/进度镜像；
/// - `md_status_invalid_<gateway>` / `md_progress_invalid_<gateway>`（unknown）：形态非法；
/// - `md_login_failed_<gateway>`（warn）：失败态，立即告警；
/// - `md_not_ready_<gateway>`（warn）：宽限后仍未就绪（含区间内掉线）。
SystemAlertCheck evaluate_md_login_check(const std::vector<MdLoginCheckInput>& gateways,
                                         std::int64_t now_epoch_seconds);

/// TD 单一账户检查输入。
struct TdAccountCheckInput {
    std::string account_id;
    bool enabled = true;                      ///< 注册表启用标记；false 跳过检查
    bool online_ready = false;                ///< 在线（Ready）账户集合是否含该账户
    std::optional<nlohmann::json> td_status;  ///< 镜像 `td_status` 域（state/last_error）
};

/// TD 单网关检查输入。
struct TdLoginCheckInput {
    std::string gateway;                        ///< 交易网关进程名（如 `dztd_ctp`）
    std::optional<nlohmann::json> auto_login;   ///< 镜像 `auto_login` 域
    std::vector<TdAccountCheckInput> accounts;  ///< 该网关的账户（含启用状态）
};

/// TD 检查（`checks.td`）：仅检查启用账户；逐个账户产出 issues 并聚合。
/// `gateways` 为空 → 返回 `td_no_gateway`（unknown）。
///
/// 稳定 key（`<gateway>` / `<account_id>` 为输入里的网关名/账户 ID）：
/// - `td_auto_login_missing_<gateway>`（unknown）：未收到 auto_login 镜像；
/// - `td_auto_login_invalid_<gateway>`（unknown）：auto_login 形态非法；
/// - `td_account_status_missing_<account_id>`（unknown）：窗口内未收到该账户 td_status；
/// - `td_account_status_invalid_<account_id>`（unknown）：td_status 形态非法；
/// - `td_account_login_failed_<account_id>`（warn）：失败态，立即告警；
/// - `td_account_not_ready_<account_id>`（warn）：宽限后仍未就绪（含区间内掉线）。
SystemAlertCheck evaluate_td_login_check(const std::vector<TdLoginCheckInput>& gateways,
                                         std::int64_t now_epoch_seconds);

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_SYSTEM_ALERTS_CHECKS_H_
