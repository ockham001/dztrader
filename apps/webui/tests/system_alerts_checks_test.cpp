/**
 * @file system_alerts_checks_test.cpp
 * @brief system_alerts 登录窗口检查纯逻辑单测（#1125，契约 webui-ws §2.6）。
 *
 * 覆盖口径：
 * - `match_login_window`：enabled=false / 区间外 / 非法配置 → nullopt；日内 `[login, logout)`；
 *   跨午夜 `[login, 24:00) ∪ [00:00, logout)` 且后半段起点回溯前一天；严格 "HH:MM"；
 *   login==logout 非法；elapsed_seconds；60 秒宽限（恰 60 不宽限）；多区间重叠取最近开始。
 * - `make_system_alert_check` / JSON 序列化：warn 压 unknown 压 normal；`{key,level,text}` /
 *   `{level,issues}`（issues 恒数组）。
 * - `evaluate_md_login_check`：空网关 unknown；auto_login 缺失/非法 unknown；enabled=false、
 *   区间外、空排程无 issue；窗口内状态/进度缺失/非法 unknown；就绪无 issue（含残留 last_error）；
 *   失败态宽限内立即 warn；宽限前/边界（59s 与 60s）；掉线/未 Ready 宽限后 warn；多网关顺序与聚合。
 * - `evaluate_td_login_check`：空网关 unknown；auto_login 缺失/非法 unknown；enabled=false、
 *   区间外无 issue；仅启用账户（禁用账户失败态也跳过）；五失败态宽限内立即 warn；在线集合 /
 *   state=Ready 无 issue；状态缺失/非法 unknown；宽限前/边界（59s 与 60s）；未就绪宽限后 warn；
 *   多账户/多网关顺序与聚合。
 *
 * 时间全部用 `std::tm` + `std::mktime` 按本地时区构造，与被测实现的本地时区换算同源，
 * 因此断言与测试机时区无关。
 */

#include "system_alerts_checks.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <initializer_list>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dztrader::webui {
namespace {

// === 时间构造（固定本地日期，经 mktime 得到本地时刻对应的 Unix 秒）===

/// 2026-01-15/16 的本地时刻 → Unix 秒；tm_isdst=-1 由 mktime 按本地时区判定（与 localtime 互逆）。
std::int64_t local_epoch(int month, int day, int hour, int minute, int second) {
    std::tm tm{};
    tm.tm_year = 2026 - 1900;
    tm.tm_mon = month - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_sec = second;
    tm.tm_isdst = -1;
    return static_cast<std::int64_t>(std::mktime(&tm));
}

std::int64_t jan15(int hour, int minute, int second = 0) {
    return local_epoch(1, 15, hour, minute, second);
}

std::int64_t jan16(int hour, int minute, int second = 0) {
    return local_epoch(1, 16, hour, minute, second);
}

// === JSON 构造 ===

nlohmann::json schedule_json(const std::string& login_time, const std::string& logout_time) {
    return nlohmann::json{{"login_time", login_time}, {"logout_time", logout_time}};
}

nlohmann::json make_auto_login(
    bool enabled, std::initializer_list<std::pair<std::string, std::string>> schedules) {
    nlohmann::json list = nlohmann::json::array();
    for (const auto& [login_time, logout_time] : schedules) {
        list.push_back(schedule_json(login_time, logout_time));
    }
    return nlohmann::json{{"enabled", enabled}, {"schedules", std::move(list)}};
}

/// 契约 auto-login 校验口径下的全部典型非法形态（非对象 / 缺字段 / 类型错 / 时间非法 /
/// login==logout / 合法与非法混排）。
std::vector<nlohmann::json> invalid_auto_login_configs() {
    std::vector<nlohmann::json> configs;
    configs.emplace_back("not-an-object");
    configs.emplace_back(nullptr);
    configs.emplace_back(42);
    configs.emplace_back(nlohmann::json::array());
    configs.emplace_back(nlohmann::json{{"enabled", true}});
    configs.emplace_back(
        nlohmann::json{{"schedules", nlohmann::json::array({schedule_json("08:30", "15:00")})}});
    configs.emplace_back(
        nlohmann::json{{"enabled", "true"}, {"schedules", nlohmann::json::array()}});
    configs.emplace_back(nlohmann::json{{"enabled", true}, {"schedules", "08:30-15:00"}});
    configs.emplace_back(
        nlohmann::json{{"enabled", true}, {"schedules", nlohmann::json::array({"08:30-15:00"})}});
    configs.emplace_back(nlohmann::json{
        {"enabled", true},
        {"schedules", nlohmann::json::array({nlohmann::json{{"login_time", "08:30"}}})}});
    configs.emplace_back(make_auto_login(true, {{"8:30", "15:00"}}));
    configs.emplace_back(make_auto_login(true, {{"08:30", "24:00"}}));
    configs.emplace_back(make_auto_login(true, {{"08:30", "08:60"}}));
    configs.emplace_back(make_auto_login(true, {{"0830", "15:00"}}));
    configs.emplace_back(make_auto_login(true, {{"08:30:00", "15:00"}}));
    configs.emplace_back(make_auto_login(true, {{"08:30", "08:30"}}));
    // 合法 + 非法混排：整份配置非法，不存在「忽略坏项继续用」的语义。
    nlohmann::json mixed = make_auto_login(true, {{"08:30", "15:00"}});
    mixed["schedules"].push_back(schedule_json("09:00", "09:00"));
    configs.emplace_back(std::move(mixed));
    return configs;
}

nlohmann::json make_last_error(const std::string& code, const std::string& message) {
    return nlohmann::json{
        {"code", code},
        {"message", message},
        {"error_id", 0},
        {"timestamp", 1768449600},
    };
}

nlohmann::json make_md_status_ok() { return nlohmann::json{{"last_error", nullptr}}; }

nlohmann::json make_md_status_error(const std::string& code, const std::string& message) {
    return nlohmann::json{{"last_error", make_last_error(code, message)}};
}

nlohmann::json make_progress(int min, int max, int current, const std::string& desc = {}) {
    nlohmann::json progress = nlohmann::json{{"min", min}, {"max", max}, {"current", current}};
    if (!desc.empty()) {
        progress["desc"] = desc;
    }
    return progress;
}

nlohmann::json make_td_status(const std::string& state,
                              int current,
                              int max,
                              nlohmann::json last_error) {
    return nlohmann::json{
        {"state", state},
        {"progress_current", current},
        {"progress_max", max},
        {"last_error", std::move(last_error)},
    };
}

// === 输入构造 ===

MdLoginCheckInput md_input(std::string gateway,
                           std::optional<nlohmann::json> auto_login,
                           std::optional<nlohmann::json> md_status,
                           std::optional<nlohmann::json> progress) {
    MdLoginCheckInput input;
    input.gateway = std::move(gateway);
    input.auto_login = std::move(auto_login);
    input.md_status = std::move(md_status);
    input.progress = std::move(progress);
    return input;
}

TdAccountCheckInput td_account(std::string account_id,
                               bool enabled,
                               bool online_ready,
                               std::optional<nlohmann::json> td_status) {
    TdAccountCheckInput account;
    account.account_id = std::move(account_id);
    account.enabled = enabled;
    account.online_ready = online_ready;
    account.td_status = std::move(td_status);
    return account;
}

TdLoginCheckInput td_gateway(std::string gateway,
                             std::optional<nlohmann::json> auto_login,
                             std::vector<TdAccountCheckInput> accounts) {
    TdLoginCheckInput input;
    input.gateway = std::move(gateway);
    input.auto_login = std::move(auto_login);
    input.accounts = std::move(accounts);
    return input;
}

// === 断言助手 ===

void expect_no_issues(const SystemAlertCheck& check) {
    EXPECT_EQ(check.level, "normal");
    EXPECT_TRUE(check.issues.empty());
    for (const auto& issue : check.issues) {
        ADD_FAILURE() << "unexpected issue key=" << issue.key << " level=" << issue.level
                      << " text=" << issue.text;
    }
}

void expect_single_issue(const SystemAlertCheck& check,
                         const std::string& key,
                         const std::string& level) {
    ASSERT_EQ(check.issues.size(), 1U);
    EXPECT_EQ(check.issues.front().key, key);
    EXPECT_EQ(check.issues.front().level, level);
    EXPECT_FALSE(check.issues.front().text.empty());
    EXPECT_EQ(check.level, level);
}

void expect_text_contains(const std::string& text, std::initializer_list<std::string> needles) {
    for (const auto& needle : needles) {
        EXPECT_NE(text.find(needle), std::string::npos)
            << "missing \"" << needle << "\" in: " << text;
    }
}

// === match_login_window ===

TEST(SystemAlertsChecksTest, MatchLoginWindowRejectsDisabledEmptyAndOutsideWindow) {
    // enabled=false：窗口内也不命中
    EXPECT_FALSE(
        match_login_window(make_auto_login(false, {{"08:30", "15:00"}}), jan15(10, 0)).has_value());
    // 空 schedules（配置合法）无任何区间
    EXPECT_FALSE(match_login_window(make_auto_login(true, {}), jan15(10, 0)).has_value());
    // 区间外：开始前 / 结束端点（[login, logout) 不含 logout）/ 结束之后
    const auto window = make_auto_login(true, {{"08:30", "15:00"}});
    EXPECT_FALSE(match_login_window(window, jan15(8, 29, 59)).has_value());
    EXPECT_FALSE(match_login_window(window, jan15(15, 0, 0)).has_value());
    EXPECT_FALSE(match_login_window(window, jan15(23, 0, 0)).has_value());
}

TEST(SystemAlertsChecksTest, MatchLoginWindowSameDayElapsedAndGraceBoundary) {
    const auto window = make_auto_login(true, {{"08:30", "15:00"}});

    const auto start = match_login_window(window, jan15(8, 30, 0));
    ASSERT_TRUE(start.has_value());
    EXPECT_EQ(start->login_time, "08:30");
    EXPECT_EQ(start->logout_time, "15:00");
    EXPECT_EQ(start->elapsed_seconds, 0);
    EXPECT_TRUE(start->within_grace);

    // 59 秒：宽限内
    const auto at_59 = match_login_window(window, jan15(8, 30, 59));
    ASSERT_TRUE(at_59.has_value());
    EXPECT_EQ(at_59->elapsed_seconds, 59);
    EXPECT_TRUE(at_59->within_grace);

    // 恰 60 秒：不宽限
    const auto at_60 = match_login_window(window, jan15(8, 31, 0));
    ASSERT_TRUE(at_60.has_value());
    EXPECT_EQ(at_60->elapsed_seconds, 60);
    EXPECT_FALSE(at_60->within_grace);

    // 区间最后一秒仍在区间内，elapsed 为距 login 的秒数
    const auto before_logout = match_login_window(window, jan15(14, 59, 59));
    ASSERT_TRUE(before_logout.has_value());
    EXPECT_EQ(before_logout->elapsed_seconds, (6 * 3600) + (29 * 60) + 59);
    EXPECT_FALSE(before_logout->within_grace);
}

TEST(SystemAlertsChecksTest, MatchLoginWindowCrossMidnightElapsedAndGraceBoundary) {
    const auto window = make_auto_login(true, {{"23:00", "01:00"}});

    // 前一天 23:30：区间内，elapsed 30 分钟
    const auto before_midnight = match_login_window(window, jan15(23, 30, 0));
    ASSERT_TRUE(before_midnight.has_value());
    EXPECT_EQ(before_midnight->login_time, "23:00");
    EXPECT_EQ(before_midnight->logout_time, "01:00");
    EXPECT_EQ(before_midnight->elapsed_seconds, 1800);
    EXPECT_FALSE(before_midnight->within_grace);

    // 次日 00:00：区间起点回溯到前一天 23:00，elapsed = 1 小时
    const auto at_midnight = match_login_window(window, jan16(0, 0, 0));
    ASSERT_TRUE(at_midnight.has_value());
    EXPECT_EQ(at_midnight->login_time, "23:00");
    EXPECT_EQ(at_midnight->logout_time, "01:00");
    EXPECT_EQ(at_midnight->elapsed_seconds, 3600);
    EXPECT_FALSE(at_midnight->within_grace);

    // 次日 00:30：elapsed 1.5 小时
    const auto after_midnight = match_login_window(window, jan16(0, 30, 0));
    ASSERT_TRUE(after_midnight.has_value());
    EXPECT_EQ(after_midnight->elapsed_seconds, 5400);
    EXPECT_FALSE(after_midnight->within_grace);

    // 次日 00:59:59：logout 前最后一秒仍在区间内
    const auto before_logout = match_login_window(window, jan16(0, 59, 59));
    ASSERT_TRUE(before_logout.has_value());
    EXPECT_EQ(before_logout->elapsed_seconds, 3600 + 3599);

    // 结束端点 01:00 与开始前 22:59:59 都在区间外
    EXPECT_FALSE(match_login_window(window, jan16(1, 0, 0)).has_value());
    EXPECT_FALSE(match_login_window(window, jan15(22, 59, 59)).has_value());

    // 跨午夜宽限边界：login 23:59 → logout 00:05
    const auto grace_window = make_auto_login(true, {{"23:59", "00:05"}});
    const auto at_59 = match_login_window(grace_window, jan15(23, 59, 59));
    ASSERT_TRUE(at_59.has_value());
    EXPECT_EQ(at_59->elapsed_seconds, 59);
    EXPECT_TRUE(at_59->within_grace);
    const auto at_60 = match_login_window(grace_window, jan16(0, 0, 0));
    ASSERT_TRUE(at_60.has_value());
    EXPECT_EQ(at_60->elapsed_seconds, 60);
    EXPECT_FALSE(at_60->within_grace);
}

TEST(SystemAlertsChecksTest, MatchLoginWindowRejectsInvalidConfig) {
    for (const auto& config : invalid_auto_login_configs()) {
        SCOPED_TRACE(config.dump());
        const auto match = match_login_window(config, jan15(10, 0));
        EXPECT_FALSE(match.has_value());
    }
}

TEST(SystemAlertsChecksTest, MatchLoginWindowOverlappingWindowsPickMostRecentStart) {
    // 日内重叠：05:00 开始比 04:30 更近（elapsed 1800 < 3600）
    const auto picked = match_login_window(
        make_auto_login(true, {{"04:30", "06:00"}, {"05:00", "06:00"}}), jan15(5, 30, 0));
    ASSERT_TRUE(picked.has_value());
    EXPECT_EQ(picked->login_time, "05:00");
    EXPECT_EQ(picked->logout_time, "06:00");
    EXPECT_EQ(picked->elapsed_seconds, 1800);

    // 与输入顺序无关
    const auto picked_reversed = match_login_window(
        make_auto_login(true, {{"05:00", "06:00"}, {"04:30", "06:00"}}), jan15(5, 30, 0));
    ASSERT_TRUE(picked_reversed.has_value());
    EXPECT_EQ(picked_reversed->login_time, "05:00");
    EXPECT_EQ(picked_reversed->elapsed_seconds, 1800);

    // 跨午夜 + 日内重叠：00:00-02:00（当天开始）比前一天 23:00-01:00 更近
    const auto mixed = make_auto_login(true, {{"23:00", "01:00"}, {"00:00", "02:00"}});
    const auto picked_after_midnight = match_login_window(mixed, jan16(0, 30, 0));
    ASSERT_TRUE(picked_after_midnight.has_value());
    EXPECT_EQ(picked_after_midnight->login_time, "00:00");
    EXPECT_EQ(picked_after_midnight->logout_time, "02:00");
    EXPECT_EQ(picked_after_midnight->elapsed_seconds, 1800);

    // 前一天 23:30 只有跨午夜区间命中
    const auto picked_before_midnight = match_login_window(mixed, jan15(23, 30, 0));
    ASSERT_TRUE(picked_before_midnight.has_value());
    EXPECT_EQ(picked_before_midnight->login_time, "23:00");
    EXPECT_EQ(picked_before_midnight->logout_time, "01:00");
    EXPECT_EQ(picked_before_midnight->elapsed_seconds, 1800);
}

// === make_system_alert_check / JSON ===

TEST(SystemAlertsChecksTest, MakeSystemAlertCheckAggregatesIssueLevels) {
    const auto empty = make_system_alert_check({});
    EXPECT_EQ(empty.level, "normal");
    EXPECT_TRUE(empty.issues.empty());

    const auto unknown_only = make_system_alert_check({
        SystemAlertIssue{"k1", "unknown", "文本1"},
        SystemAlertIssue{"k2", "unknown", "文本2"},
    });
    EXPECT_EQ(unknown_only.level, "unknown");
    ASSERT_EQ(unknown_only.issues.size(), 2U);
    EXPECT_EQ(unknown_only.issues[0].key, "k1");
    EXPECT_EQ(unknown_only.issues[1].key, "k2");

    // 任一 warn → warn（压过 unknown），且保持输入顺序
    const auto warn_and_unknown = make_system_alert_check({
        SystemAlertIssue{"k1", "unknown", "文本1"},
        SystemAlertIssue{"k2", "warn", "文本2"},
        SystemAlertIssue{"k3", "unknown", "文本3"},
    });
    EXPECT_EQ(warn_and_unknown.level, "warn");
    ASSERT_EQ(warn_and_unknown.issues.size(), 3U);
    EXPECT_EQ(warn_and_unknown.issues[1].key, "k2");
    EXPECT_EQ(warn_and_unknown.issues[1].level, "warn");
}

TEST(SystemAlertsChecksTest, JsonSerializationMatchesContractShape) {
    const SystemAlertIssue issue{
        "md_not_ready_dzmd_ctp",
        "warn",
        "行情源在会话区间 08:30-15:00 内已超过登录宽限期仍未就绪：当前进度 3/10",
    };
    const auto issue_json = system_alert_issue_to_json(issue);
    const nlohmann::json expected_issue_json = {
        {"key", "md_not_ready_dzmd_ctp"},
        {"level", "warn"},
        {"text", "行情源在会话区间 08:30-15:00 内已超过登录宽限期仍未就绪：当前进度 3/10"},
    };
    EXPECT_EQ(issue_json, expected_issue_json);
    EXPECT_EQ(issue_json.size(), 3U);
    EXPECT_EQ(issue_json["key"], "md_not_ready_dzmd_ctp");
    EXPECT_EQ(issue_json["level"], "warn");
    EXPECT_EQ(issue_json["text"], issue.text);

    const SystemAlertIssue second_issue{
        "td_account_not_ready_a1",
        "warn",
        "交易账户 a1 在会话区间 08:30-15:00 内已超过登录宽限期仍未就绪：当前状态 登录中",
    };
    const auto check = make_system_alert_check({issue, second_issue});
    const auto check_json = system_alert_check_to_json(check);
    const nlohmann::json expected_check_json = {
        {"level", "warn"},
        {"issues", nlohmann::json::array({issue_json, system_alert_issue_to_json(second_issue)})},
    };
    EXPECT_EQ(check_json, expected_check_json);
    EXPECT_EQ(check_json.size(), 2U);
    EXPECT_EQ(check_json["level"], "warn");
    ASSERT_TRUE(check_json["issues"].is_array());
    ASSERT_EQ(check_json["issues"].size(), 2U);
    EXPECT_EQ(check_json["issues"][0], issue_json);
    EXPECT_EQ(check_json["issues"][1]["key"], "td_account_not_ready_a1");

    // issues 恒为数组（空检查也输出 []）
    const auto empty_json = system_alert_check_to_json(make_system_alert_check({}));
    EXPECT_EQ(empty_json.size(), 2U);
    EXPECT_EQ(empty_json["level"], "normal");
    ASSERT_TRUE(empty_json["issues"].is_array());
    EXPECT_TRUE(empty_json["issues"].empty());
}

// === evaluate_md_login_check ===

TEST(SystemAlertsChecksTest, MdEmptyGatewaysYieldsNoGatewayUnknown) {
    const auto check = evaluate_md_login_check({}, jan15(10, 0));
    expect_single_issue(check, "md_no_gateway", "unknown");
    ASSERT_EQ(check.issues.size(), 1U);
    expect_text_contains(check.issues.front().text, {"未发现行情源，无法检查登录窗口"});
    EXPECT_EQ(check.issues.front().text.find("state="), std::string::npos);
    EXPECT_EQ(check.issues.front().text.find("行情网关"), std::string::npos);
}

TEST(SystemAlertsChecksTest, MdAutoLoginMissingYieldsUnknown) {
    const auto check = evaluate_md_login_check(
        {md_input("dzmd_ctp", std::nullopt, make_md_status_ok(), make_progress(0, 10, 10))},
        jan15(10, 0));
    expect_single_issue(check, "md_auto_login_missing_dzmd_ctp", "unknown");
    expect_text_contains(check.issues.front().text, {"行情源未上报自动登录配置，无法判断登录窗口"});
    EXPECT_EQ(check.issues.front().text.find("state="), std::string::npos);
    EXPECT_EQ(check.issues.front().text.find("dzmd_ctp"), std::string::npos);
    EXPECT_EQ(check.issues.front().text.find("行情网关"), std::string::npos);
}

TEST(SystemAlertsChecksTest, MdAutoLoginInvalidYieldsUnknown) {
    for (const auto& config : invalid_auto_login_configs()) {
        SCOPED_TRACE(config.dump());
        const auto check = evaluate_md_login_check(
            {md_input("dzmd_ctp", config, make_md_status_ok(), make_progress(0, 10, 10))},
            jan15(10, 0));
        expect_single_issue(check, "md_auto_login_invalid_dzmd_ctp", "unknown");
        expect_text_contains(check.issues.front().text,
                             {"行情源自动登录配置格式异常，无法判断登录窗口"});
        EXPECT_EQ(check.issues.front().text.find("state="), std::string::npos);
        EXPECT_EQ(check.issues.front().text.find("dzmd_ctp"), std::string::npos);
        EXPECT_EQ(check.issues.front().text.find("行情网关"), std::string::npos);
    }
}

TEST(SystemAlertsChecksTest, MdDisabledOrOutsideWindowYieldsNoIssues) {
    const auto failing_status = make_md_status_error("login_rejected", "密码错误");
    const auto not_ready_progress = make_progress(0, 10, 3, "登录中");

    // enabled=false：窗口内且处于失败态也不检查
    const auto disabled =
        evaluate_md_login_check({md_input("dzmd_ctp", make_auto_login(false, {{"08:30", "15:00"}}),
                                          failing_status, not_ready_progress)},
                                jan15(10, 0));
    expect_no_issues(disabled);

    // 区间外（开始前 / 结束端点 / 结束之后）：失败态也不告警
    for (const auto now : {jan15(8, 29, 59), jan15(15, 0, 0), jan15(23, 0, 0)}) {
        SCOPED_TRACE(now);
        const auto outside = evaluate_md_login_check(
            {md_input("dzmd_ctp", make_auto_login(true, {{"08:30", "15:00"}}), failing_status,
                      not_ready_progress)},
            now);
        expect_no_issues(outside);
    }

    // enabled=true 但空 schedules：无会话区间
    const auto empty_schedules = evaluate_md_login_check(
        {md_input("dzmd_ctp", make_auto_login(true, {}), failing_status, not_ready_progress)},
        jan15(10, 0));
    expect_no_issues(empty_schedules);
}

TEST(SystemAlertsChecksTest, MdReadyWithinWindowYieldsNoIssues) {
    const auto login = make_auto_login(true, {{"08:30", "15:00"}});

    // 宽限内、宽限外均已就绪
    const auto ready_in_grace = evaluate_md_login_check(
        {md_input("dzmd_ctp", login, make_md_status_ok(), make_progress(0, 10, 10))},
        jan15(8, 30, 30));
    expect_no_issues(ready_in_grace);
    const auto ready_after_grace = evaluate_md_login_check(
        {md_input("dzmd_ctp", login, make_md_status_ok(), make_progress(0, 10, 10))},
        jan15(8, 31, 0));
    expect_no_issues(ready_after_grace);

    // 非零 min 的确定进度（max > min）且 current >= max 就算就绪
    const auto nonzero_min = evaluate_md_login_check(
        {md_input("dzmd_ctp", login, make_md_status_ok(), make_progress(2, 10, 10))},
        jan15(8, 40, 0));
    expect_no_issues(nonzero_min);

    // current 超过 max 仍视为就绪
    const auto overshoot = evaluate_md_login_check(
        {md_input("dzmd_ctp", login, make_md_status_ok(), make_progress(0, 10, 11))},
        jan15(8, 40, 0));
    expect_no_issues(overshoot);

    // 就绪优先：残留的非空 last_error 不改变「已就绪无 issue」
    const auto ready_with_stale_error = evaluate_md_login_check(
        {md_input("dzmd_ctp", login, make_md_status_error("login_rejected", "密码错误"),
                  make_progress(0, 10, 10))},
        jan15(8, 31, 0));
    expect_no_issues(ready_with_stale_error);
}

TEST(SystemAlertsChecksTest, MdWithinGraceNotReadyYieldsNoIssues) {
    const auto login = make_auto_login(true, {{"08:30", "15:00"}});
    for (const auto now : {jan15(8, 30, 0), jan15(8, 30, 30), jan15(8, 30, 59)}) {
        SCOPED_TRACE(now);
        const auto check = evaluate_md_login_check(
            {md_input("dzmd_ctp", login, make_md_status_ok(), make_progress(0, 10, 3, "登录中"))},
            now);
        expect_no_issues(check);
    }
}

TEST(SystemAlertsChecksTest, MdGraceBoundary59SecondsStaysSilentAnd60SecondsWarns) {
    const auto login = make_auto_login(true, {{"08:30", "15:00"}});
    const auto silent = evaluate_md_login_check(
        {md_input("dzmd_ctp", login, make_md_status_ok(), make_progress(0, 10, 3, "登录中"))},
        jan15(8, 30, 59));
    expect_no_issues(silent);

    // 恰 60 秒不宽限：未就绪 → warn
    const auto warned = evaluate_md_login_check(
        {md_input("dzmd_ctp", login, make_md_status_ok(), make_progress(0, 10, 3, "登录中"))},
        jan15(8, 31, 0));
    expect_single_issue(warned, "md_not_ready_dzmd_ctp", "warn");
    EXPECT_EQ(warned.level, "warn");
    expect_text_contains(
        warned.issues.front().text,
        {"行情源在会话区间 08:30-15:00 内已超过登录宽限期仍未就绪：当前进度 3/10（登录中）"});
    EXPECT_EQ(warned.issues.front().text.find("state="), std::string::npos);
    EXPECT_EQ(warned.issues.front().text.find("dzmd_ctp"), std::string::npos);
    EXPECT_EQ(warned.issues.front().text.find("行情网关"), std::string::npos);
}

TEST(SystemAlertsChecksTest, MdAfterGraceNotReadyWarns) {
    const auto login = make_auto_login(true, {{"08:30", "15:00"}});

    // 会话区间内掉线/未登录（current == min）在宽限后同样 warn
    const auto disconnected = evaluate_md_login_check(
        {md_input("dzmd_ctp", login, make_md_status_ok(), make_progress(0, 10, 0))},
        jan15(8, 31, 0));
    expect_single_issue(disconnected, "md_not_ready_dzmd_ctp", "warn");
    expect_text_contains(
        disconnected.issues.front().text,
        {"行情源在会话区间 08:30-15:00 内已超过登录宽限期仍未就绪：当前进度 0/10"});
    EXPECT_EQ(disconnected.issues.front().text.find("state="), std::string::npos);
    EXPECT_EQ(disconnected.issues.front().text.find("dzmd_ctp"), std::string::npos);
    EXPECT_EQ(disconnected.issues.front().text.find("行情网关"), std::string::npos);

    // 非确定进度（max == min）不算就绪
    const auto indeterminate = evaluate_md_login_check(
        {md_input("dzmd_ctp", login, make_md_status_ok(), make_progress(5, 5, 5))},
        jan15(8, 31, 0));
    expect_single_issue(indeterminate, "md_not_ready_dzmd_ctp", "warn");
    expect_text_contains(indeterminate.issues.front().text,
                         {"行情源在会话区间 08:30-15:00 内已超过登录宽限期仍未就绪：当前进度 5/5"});
    EXPECT_EQ(indeterminate.issues.front().text.find("state="), std::string::npos);
    EXPECT_EQ(indeterminate.issues.front().text.find("dzmd_ctp"), std::string::npos);
    EXPECT_EQ(indeterminate.issues.front().text.find("行情网关"), std::string::npos);
}

TEST(SystemAlertsChecksTest, MdLoginFailureWarnsImmediatelyInsideGrace) {
    const auto login = make_auto_login(true, {{"08:30", "15:00"}});
    const auto failed =
        md_input("dzmd_ctp", login, make_md_status_error("login_rejected", "密码错误"),
                 make_progress(0, 10, 3, "登录失败"));

    // 宽限内（elapsed 10 秒）进入失败态立即 warn
    const auto inside_grace = evaluate_md_login_check({failed}, jan15(8, 30, 10));
    expect_single_issue(inside_grace, "md_login_failed_dzmd_ctp", "warn");
    EXPECT_EQ(inside_grace.level, "warn");
    expect_text_contains(inside_grace.issues.front().text,
                         {"行情源在会话区间 08:30-15:00 内登录失败：密码错误（当前进度 3/10）"});
    EXPECT_EQ(inside_grace.issues.front().text.find("state="), std::string::npos);
    EXPECT_EQ(inside_grace.issues.front().text.find("dzmd_ctp"), std::string::npos);
    EXPECT_EQ(inside_grace.issues.front().text.find("行情网关"), std::string::npos);

    // elapsed 0 秒也不等宽限
    const auto at_start = evaluate_md_login_check({failed}, jan15(8, 30, 0));
    expect_single_issue(at_start, "md_login_failed_dzmd_ctp", "warn");

    // 宽限外仍是失败态告警（不是 md_not_ready）
    const auto after_grace = evaluate_md_login_check({failed}, jan15(8, 31, 0));
    expect_single_issue(after_grace, "md_login_failed_dzmd_ctp", "warn");
    expect_text_contains(after_grace.issues.front().text,
                         {"行情源在会话区间 08:30-15:00 内登录失败：密码错误（当前进度 3/10）"});
    EXPECT_EQ(after_grace.issues.front().text.find("state="), std::string::npos);
    EXPECT_EQ(after_grace.issues.front().text.find("dzmd_ctp"), std::string::npos);
    EXPECT_EQ(after_grace.issues.front().text.find("行情网关"), std::string::npos);
}

TEST(SystemAlertsChecksTest, MdLoginFailureCodeFallbackAndMinPositionIsNotFailure) {
    const auto login = make_auto_login(true, {{"08:30", "15:00"}});

    // message 为空时按 code 映射固定中文文案（契约 md-status「失败语义（last_error）」：不得把 code
    // 原文展示给用户）
    const std::vector<std::pair<std::string, std::string>> md_codes = {
        {"connect_timeout", "连接超时（30 秒内未连接上前置）"},
        {"login_rejected", "登录被拒绝"},
        {"login_timeout", "登录超时（10 秒内未收到响应）"},
        {"login_parse_error", "登录响应解析失败"},
    };
    for (const auto& [code, chinese] : md_codes) {
        SCOPED_TRACE(code);
        const auto mapped = evaluate_md_login_check(
            {md_input("dzmd_ctp", login, make_md_status_error(code, ""), make_progress(0, 10, 5))},
            jan15(8, 30, 5));
        expect_single_issue(mapped, "md_login_failed_dzmd_ctp", "warn");
        ASSERT_EQ(mapped.issues.size(), 1u);
        expect_text_contains(
            mapped.issues.front().text,
            {"行情源在会话区间 08:30-15:00 内登录失败：" + chinese + "（当前进度 5/10）"});
        EXPECT_EQ(mapped.issues.front().text.find(code), std::string::npos) << code;
        EXPECT_EQ(mapped.issues.front().text.find("未知原因"), std::string::npos);
        EXPECT_EQ(mapped.issues.front().text.find("state="), std::string::npos);
        EXPECT_EQ(mapped.issues.front().text.find("dzmd_ctp"), std::string::npos);
        EXPECT_EQ(mapped.issues.front().text.find("行情网关"), std::string::npos);
    }
    // 未知 code 回落固定兜底文案（不展示裸 code）
    const auto unknown_code = evaluate_md_login_check(
        {md_input("dzmd_ctp", login, make_md_status_error("some_future_code", ""),
                  make_progress(0, 10, 5))},
        jan15(8, 30, 5));
    expect_single_issue(unknown_code, "md_login_failed_dzmd_ctp", "warn");
    ASSERT_EQ(unknown_code.issues.size(), 1u);
    expect_text_contains(unknown_code.issues.front().text,
                         {"行情源在会话区间 08:30-15:00 内登录失败：登录失败（当前进度 5/10）"});
    EXPECT_EQ(unknown_code.issues.front().text.find("some_future_code"), std::string::npos);
    EXPECT_EQ(unknown_code.issues.front().text.find("state="), std::string::npos);
    EXPECT_EQ(unknown_code.issues.front().text.find("dzmd_ctp"), std::string::npos);
    EXPECT_EQ(unknown_code.issues.front().text.find("行情网关"), std::string::npos);

    // current == min（回落到未登录，如 connect_timeout）不是失败态：
    // 宽限内静默；宽限后转 md_not_ready 并带上 last_error 原因
    const auto at_min =
        md_input("dzmd_ctp", login, make_md_status_error("connect_timeout", "连接超时"),
                 make_progress(0, 10, 0));
    const auto within_grace = evaluate_md_login_check({at_min}, jan15(8, 30, 30));
    expect_no_issues(within_grace);

    const auto after_grace = evaluate_md_login_check({at_min}, jan15(8, 31, 0));
    expect_single_issue(after_grace, "md_not_ready_dzmd_ctp", "warn");
    expect_text_contains(after_grace.issues.front().text,
                         {"行情源在会话区间 08:30-15:00 内已超过登录宽限期仍未就绪：当前进度 "
                          "0/10；上次失败：连接超时"});
    EXPECT_EQ(after_grace.issues.front().text.find("state="), std::string::npos);
    EXPECT_EQ(after_grace.issues.front().text.find("dzmd_ctp"), std::string::npos);
    EXPECT_EQ(after_grace.issues.front().text.find("行情网关"), std::string::npos);
}

TEST(SystemAlertsChecksTest, MdStatusMissingOrInvalidYieldsUnknown) {
    const auto login = make_auto_login(true, {{"08:30", "15:00"}});

    // 宽限内缺状态镜像：unknown（不因宽限静默），progress 即使就绪也不冒充正常
    const auto missing = evaluate_md_login_check(
        {md_input("dzmd_ctp", login, std::nullopt, make_progress(0, 10, 10))}, jan15(8, 30, 30));
    expect_single_issue(missing, "md_status_missing_dzmd_ctp", "unknown");
    expect_text_contains(
        missing.issues.front().text,
        {"行情源在会话区间 08:30-15:00 内缺少状态信息，当前状态未知，无法确认登录结果"});
    EXPECT_EQ(missing.issues.front().text.find("state="), std::string::npos);
    EXPECT_EQ(missing.issues.front().text.find("dzmd_ctp"), std::string::npos);
    EXPECT_EQ(missing.issues.front().text.find("行情网关"), std::string::npos);
    EXPECT_EQ(missing.issues.front().text.find("状态镜像"), std::string::npos);

    // 非对象 / 缺 last_error / last_error 非 null 非对象 → unknown md_status_invalid
    const std::vector<nlohmann::json> invalid_statuses = {
        nlohmann::json("not-an-object"),
        nlohmann::json::array(),
        nlohmann::json::object(),
        nlohmann::json{{"last_error", "oops"}},
        nlohmann::json{{"last_error", 42}},
        nlohmann::json{{"last_error", nlohmann::json::array()}},
        nlohmann::json{{"last_error", true}},
    };
    for (const auto& status : invalid_statuses) {
        SCOPED_TRACE(status.dump());
        const auto invalid = evaluate_md_login_check(
            {md_input("dzmd_ctp", login, status, make_progress(0, 10, 10))}, jan15(8, 40, 0));
        expect_single_issue(invalid, "md_status_invalid_dzmd_ctp", "unknown");
        expect_text_contains(
            invalid.issues.front().text,
            {"行情源在会话区间 08:30-15:00 内状态信息格式异常，当前状态未知，无法确认登录结果"});
        EXPECT_EQ(invalid.issues.front().text.find("state="), std::string::npos);
        EXPECT_EQ(invalid.issues.front().text.find("dzmd_ctp"), std::string::npos);
        EXPECT_EQ(invalid.issues.front().text.find("行情网关"), std::string::npos);
        EXPECT_EQ(invalid.issues.front().text.find("状态镜像"), std::string::npos);
    }

    // last_error == null 与 last_error 对象均为合法状态镜像（分别在其他用例覆盖）
    const auto null_error = evaluate_md_login_check(
        {md_input("dzmd_ctp", login, make_md_status_ok(), make_progress(0, 10, 3))},
        jan15(8, 40, 0));
    expect_single_issue(null_error, "md_not_ready_dzmd_ctp", "warn");
}

TEST(SystemAlertsChecksTest, MdProgressMissingOrInvalidYieldsUnknown) {
    const auto login = make_auto_login(true, {{"08:30", "15:00"}});
    const auto status_ok = make_md_status_ok();

    // 宽限内缺进度镜像 → unknown md_progress_missing
    const auto missing = evaluate_md_login_check(
        {md_input("dzmd_ctp", login, status_ok, std::nullopt)}, jan15(8, 30, 30));
    expect_single_issue(missing, "md_progress_missing_dzmd_ctp", "unknown");
    expect_text_contains(
        missing.issues.front().text,
        {"行情源在会话区间 08:30-15:00 内缺少会话进度信息，当前状态未知，无法确认是否就绪"});
    EXPECT_EQ(missing.issues.front().text.find("state="), std::string::npos);
    EXPECT_EQ(missing.issues.front().text.find("dzmd_ctp"), std::string::npos);
    EXPECT_EQ(missing.issues.front().text.find("行情网关"), std::string::npos);
    EXPECT_EQ(missing.issues.front().text.find("进度镜像"), std::string::npos);

    // 非对象 / 缺 min/max/current / 非整数（字符串、浮点、布尔、null）→ unknown md_progress_invalid
    const std::vector<nlohmann::json> invalid_progresses = {
        nlohmann::json("not-an-object"),
        nlohmann::json::array(),
        nlohmann::json::object(),
        nlohmann::json{{"min", 0}, {"max", 10}},
        nlohmann::json{{"min", 0}, {"current", 3}},
        nlohmann::json{{"max", 10}, {"current", 3}},
        nlohmann::json{{"min", 0}, {"max", 10}, {"current", "3"}},
        nlohmann::json{{"min", 0}, {"max", 10}, {"current", 3.5}},
        nlohmann::json{{"min", 0}, {"max", 10}, {"current", true}},
        nlohmann::json{{"min", 0}, {"max", nullptr}, {"current", 3}},
    };
    for (const auto& progress : invalid_progresses) {
        SCOPED_TRACE(progress.dump());
        const auto invalid = evaluate_md_login_check(
            {md_input("dzmd_ctp", login, status_ok, progress)}, jan15(8, 40, 0));
        expect_single_issue(invalid, "md_progress_invalid_dzmd_ctp", "unknown");
        expect_text_contains(invalid.issues.front().text,
                             {"行情源在会话区间 08:30-15:00 "
                              "内会话进度信息格式异常，当前状态未知，无法确认是否就绪"});
        EXPECT_EQ(invalid.issues.front().text.find("state="), std::string::npos);
        EXPECT_EQ(invalid.issues.front().text.find("dzmd_ctp"), std::string::npos);
        EXPECT_EQ(invalid.issues.front().text.find("行情网关"), std::string::npos);
        EXPECT_EQ(invalid.issues.front().text.find("进度镜像"), std::string::npos);
    }
}

TEST(SystemAlertsChecksTest, MdMultiGatewayIssuesFollowInputOrderAndAggregateLevels) {
    const auto login = make_auto_login(true, {{"08:30", "15:00"}});

    // warn + unknown + normal → warn，issues 按网关输入顺序
    const auto warn_case = evaluate_md_login_check(
        {
            md_input("dzmd_a", login, make_md_status_error("login_rejected", "认证被拒"),
                     make_progress(0, 10, 3)),
            md_input("dzmd_b", make_auto_login(false, {{"08:30", "15:00"}}), make_md_status_ok(),
                     make_progress(0, 10, 10)),
            md_input("dzmd_c", login, std::nullopt, make_progress(0, 10, 10)),
            md_input("dzmd_d", std::nullopt, make_md_status_ok(), make_progress(0, 10, 10)),
        },
        jan15(8, 31, 0));
    ASSERT_EQ(warn_case.issues.size(), 3U);
    EXPECT_EQ(warn_case.level, "warn");
    EXPECT_EQ(warn_case.issues[0].key, "md_login_failed_dzmd_a");
    EXPECT_EQ(warn_case.issues[0].level, "warn");
    EXPECT_EQ(warn_case.issues[1].key, "md_status_missing_dzmd_c");
    EXPECT_EQ(warn_case.issues[1].level, "unknown");
    EXPECT_EQ(warn_case.issues[2].key, "md_auto_login_missing_dzmd_d");
    EXPECT_EQ(warn_case.issues[2].level, "unknown");

    // 仅 unknown → unknown
    const auto unknown_case = evaluate_md_login_check(
        {
            md_input("dzmd_c", login, std::nullopt, make_progress(0, 10, 10)),
            md_input("dzmd_d", std::nullopt, make_md_status_ok(), make_progress(0, 10, 10)),
        },
        jan15(8, 31, 0));
    ASSERT_EQ(unknown_case.issues.size(), 2U);
    EXPECT_EQ(unknown_case.level, "unknown");
    EXPECT_EQ(unknown_case.issues[0].key, "md_status_missing_dzmd_c");
    EXPECT_EQ(unknown_case.issues[1].key, "md_auto_login_missing_dzmd_d");

    // 全部正常（就绪 / 禁用 / 区间外）→ normal 且无 issue
    const auto normal_case = evaluate_md_login_check(
        {
            md_input("dzmd_a", login, make_md_status_ok(), make_progress(0, 10, 10)),
            md_input("dzmd_b", make_auto_login(false, {{"08:30", "15:00"}}),
                     make_md_status_error("login_rejected", "旧错误"), make_progress(0, 10, 0)),
            md_input("dzmd_e", make_auto_login(true, {{"16:00", "17:00"}}),
                     make_md_status_error("login_rejected", "旧错误"), make_progress(0, 10, 0)),
        },
        jan15(8, 31, 0));
    expect_no_issues(normal_case);
}

// === evaluate_td_login_check ===

TEST(SystemAlertsChecksTest, TdEmptyGatewaysYieldsNoGatewayUnknown) {
    const auto check = evaluate_td_login_check({}, jan15(10, 0));
    expect_single_issue(check, "td_no_gateway", "unknown");
    ASSERT_EQ(check.issues.size(), 1U);
    expect_text_contains(check.issues.front().text, {"未发现交易接口，无法检查登录窗口"});
    EXPECT_EQ(check.issues.front().text.find("state="), std::string::npos);
    EXPECT_EQ(check.issues.front().text.find("交易网关"), std::string::npos);
}

TEST(SystemAlertsChecksTest, TdAutoLoginMissingYieldsUnknown) {
    const auto check = evaluate_td_login_check(
        {td_gateway("dztd_ctp", std::nullopt,
                    {td_account("90001", true, false,
                                make_td_status("AuthFailed", 3, 10,
                                               make_last_error("auth_rejected", "认证被拒")))})},
        jan15(10, 0));
    expect_single_issue(check, "td_auto_login_missing_dztd_ctp", "unknown");
    expect_text_contains(check.issues.front().text,
                         {"交易接口未上报自动登录配置，无法判断登录窗口"});
    EXPECT_EQ(check.issues.front().text.find("state="), std::string::npos);
    EXPECT_EQ(check.issues.front().text.find("dztd_ctp"), std::string::npos);
    EXPECT_EQ(check.issues.front().text.find("交易网关"), std::string::npos);
}

TEST(SystemAlertsChecksTest, TdAutoLoginInvalidYieldsUnknown) {
    for (const auto& config : invalid_auto_login_configs()) {
        SCOPED_TRACE(config.dump());
        const auto check = evaluate_td_login_check(
            {td_gateway(
                "dztd_ctp", config,
                {td_account("90001", true, false,
                            make_td_status("AuthFailed", 3, 10,
                                           make_last_error("auth_rejected", "认证被拒")))})},
            jan15(10, 0));
        expect_single_issue(check, "td_auto_login_invalid_dztd_ctp", "unknown");
        expect_text_contains(check.issues.front().text,
                             {"交易接口自动登录配置格式异常，无法判断登录窗口"});
        EXPECT_EQ(check.issues.front().text.find("state="), std::string::npos);
        EXPECT_EQ(check.issues.front().text.find("dztd_ctp"), std::string::npos);
        EXPECT_EQ(check.issues.front().text.find("交易网关"), std::string::npos);
    }
}

TEST(SystemAlertsChecksTest, TdDisabledGatewayOutsideWindowAndDisabledAccountsYieldNoIssues) {
    const auto failed_status =
        make_td_status("AuthFailed", 3, 10, make_last_error("auth_rejected", "认证被拒"));

    // 网关 enabled=false：窗口内且账户失败态也不检查
    const auto disabled_gateway = evaluate_td_login_check(
        {td_gateway("dztd_ctp", make_auto_login(false, {{"08:30", "15:00"}}),
                    {td_account("90001", true, false, failed_status)})},
        jan15(10, 0));
    expect_no_issues(disabled_gateway);

    // 区间外：开始前 / 结束端点 / 结束之后
    for (const auto now : {jan15(8, 29, 59), jan15(15, 0, 0), jan15(23, 0, 0)}) {
        SCOPED_TRACE(now);
        const auto outside = evaluate_td_login_check(
            {td_gateway("dztd_ctp", make_auto_login(true, {{"08:30", "15:00"}}),
                        {td_account("90001", true, false, failed_status)})},
            now);
        expect_no_issues(outside);
    }

    // enabled=true 但空 schedules
    const auto empty_schedules =
        evaluate_td_login_check({td_gateway("dztd_ctp", make_auto_login(true, {}),
                                            {td_account("90001", true, false, failed_status)})},
                                jan15(10, 0));
    expect_no_issues(empty_schedules);

    // 仅启用账户：禁用账户即使停在失败态 / 缺状态镜像也跳过
    const auto disabled_accounts =
        evaluate_td_login_check({td_gateway("dztd_ctp", make_auto_login(true, {{"08:30", "15:00"}}),
                                            {
                                                td_account("90001", false, false, failed_status),
                                                td_account("90002", false, false, std::nullopt),
                                                td_account("90003", true, true, std::nullopt),
                                            })},
                                jan15(8, 31, 0));
    expect_no_issues(disabled_accounts);
}

TEST(SystemAlertsChecksTest, TdReadySignalsYieldNoIssues) {
    const auto login = make_auto_login(true, {{"08:30", "15:00"}});
    const auto check = evaluate_td_login_check(
        {td_gateway(
            "dztd_ctp", login,
            {
                // 在线（Ready）账户集合含该账户：即使缺 td_status 也视为就绪
                td_account("90001", true, true, std::nullopt),
                // 细状态 state=Ready
                td_account("90002", true, false, make_td_status("Ready", 10, 10, nullptr)),
                // 在线集合优先于细状态的非 Ready 值
                td_account("90003", true, true, make_td_status("Disconnected", 1, 10, nullptr)),
                // 就绪优先：残留 last_error 不改变「已就绪无 issue」
                td_account(
                    "90004", true, false,
                    make_td_status("Ready", 10, 10, make_last_error("login_timeout", "旧错误"))),
            })},
        jan15(8, 31, 0));
    expect_no_issues(check);
}

TEST(SystemAlertsChecksTest, TdFailureStatesWarnImmediatelyInsideGrace) {
    const std::vector<std::string> failed_states = {
        "AuthFailed",          "LoginFailed", "SettlementConfirmFailed", "InstrumentsLoadFailed",
        "PositionQueryFailed",
    };
    const std::vector<std::string> failed_state_texts = {
        "认证失败", "登录失败", "结算单确认失败", "合约加载失败", "持仓查询失败",
    };
    ASSERT_EQ(failed_states.size(), failed_state_texts.size());
    TdLoginCheckInput gateway =
        td_gateway("dztd_ctp", make_auto_login(true, {{"08:30", "15:00"}}), {});
    for (std::size_t i = 0; i < failed_states.size(); ++i) {
        gateway.accounts.push_back(
            td_account("acct_" + std::to_string(i + 1), true, false,
                       make_td_status(failed_states[i], 3, 10,
                                      make_last_error("login_rejected", "柜台拒绝登录"))));
    }

    // 宽限内（elapsed 10 秒）进入任一失败态立即 warn，按账户输入顺序输出
    const auto inside_grace = evaluate_td_login_check({gateway}, jan15(8, 30, 10));
    ASSERT_EQ(inside_grace.issues.size(), 5U);
    EXPECT_EQ(inside_grace.level, "warn");
    for (std::size_t i = 0; i < failed_states.size(); ++i) {
        SCOPED_TRACE(failed_states[i]);
        const std::string account_id = "acct_" + std::to_string(i + 1);
        const auto& issue = inside_grace.issues[i];
        EXPECT_EQ(issue.key, "td_account_login_failed_" + account_id);
        EXPECT_EQ(issue.level, "warn");
        expect_text_contains(
            issue.text,
            {"交易账户 " + account_id + " 在会话区间 08:30-15:00 内登录失败：当前状态 " +
             failed_state_texts[i] + "，原因：柜台拒绝登录（进度 3/10）"});
        EXPECT_EQ(issue.text.find("state="), std::string::npos);
        EXPECT_EQ(issue.text.find("dztd_ctp"), std::string::npos);
        EXPECT_EQ(issue.text.find("交易网关"), std::string::npos);
        EXPECT_EQ(issue.text.find(failed_states[i]), std::string::npos);
    }

    // 宽限外仍是失败态告警（不是 td_account_not_ready）
    const auto after_grace = evaluate_td_login_check({gateway}, jan15(8, 31, 0));
    ASSERT_EQ(after_grace.issues.size(), 5U);
    EXPECT_EQ(after_grace.level, "warn");
    for (std::size_t i = 0; i < failed_states.size(); ++i) {
        EXPECT_EQ(after_grace.issues[i].key,
                  "td_account_login_failed_acct_" + std::to_string(i + 1));
    }

    // 失败态优先于在线集合：online_ready=true 且 state=AuthFailed 仍立即 warn
    const auto online_but_failed = evaluate_td_login_check(
        {td_gateway("dztd_ctp", make_auto_login(true, {{"08:30", "15:00"}}),
                    {td_account("90001", true, true,
                                make_td_status("AuthFailed", 3, 10,
                                               make_last_error("auth_rejected", "认证被拒")))})},
        jan15(8, 30, 5));
    expect_single_issue(online_but_failed, "td_account_login_failed_90001", "warn");
    expect_text_contains(online_but_failed.issues.front().text,
                         {"交易账户 90001 在会话区间 08:30-15:00 内登录失败：当前状态 "
                          "认证失败，原因：认证被拒（进度 3/10）"});
    EXPECT_EQ(online_but_failed.issues.front().text.find("state="), std::string::npos);
    EXPECT_EQ(online_but_failed.issues.front().text.find("dztd_ctp"), std::string::npos);
    EXPECT_EQ(online_but_failed.issues.front().text.find("交易网关"), std::string::npos);
    EXPECT_EQ(online_but_failed.issues.front().text.find("AuthFailed"), std::string::npos);
}

TEST(SystemAlertsChecksTest, TdFailureReasonFallsBackToCodeAndUnknown) {
    const auto login = make_auto_login(true, {{"08:30", "15:00"}});
    const auto check = evaluate_td_login_check(
        {td_gateway(
            "dztd_ctp", login,
            {
                // message 为空：用 code
                td_account(
                    "a1", true, false,
                    make_td_status("LoginFailed", 5, 10, make_last_error("login_timeout", ""))),
                // message 非空：优先 message
                td_account("a2", true, false,
                           make_td_status("AuthFailed", 3, 10,
                                          make_last_error("auth_rejected", "认证失败原因"))),
                // last_error 缺失（null）：兜底未知原因
                td_account("a3", true, false,
                           make_td_status("SettlementConfirmFailed", 7, 10, nullptr)),
            })},
        jan15(8, 30, 5));
    ASSERT_EQ(check.issues.size(), 3U);
    EXPECT_EQ(check.level, "warn");

    EXPECT_EQ(check.issues[0].key, "td_account_login_failed_a1");
    expect_text_contains(check.issues[0].text,
                         {"交易账户 a1 在会话区间 08:30-15:00 内登录失败：当前状态 "
                          "登录失败，原因：登录超时（10 秒内未收到响应）（进度 5/10）"});
    EXPECT_EQ(check.issues[0].text.find("login_timeout"), std::string::npos);
    EXPECT_EQ(check.issues[0].text.find("未知原因"), std::string::npos);
    EXPECT_EQ(check.issues[0].text.find("state="), std::string::npos);
    EXPECT_EQ(check.issues[0].text.find("dztd_ctp"), std::string::npos);
    EXPECT_EQ(check.issues[0].text.find("交易网关"), std::string::npos);
    EXPECT_EQ(check.issues[0].text.find("LoginFailed"), std::string::npos);

    EXPECT_EQ(check.issues[1].key, "td_account_login_failed_a2");
    expect_text_contains(check.issues[1].text,
                         {"交易账户 a2 在会话区间 08:30-15:00 内登录失败：当前状态 "
                          "认证失败，原因：认证失败原因（进度 3/10）"});
    EXPECT_EQ(check.issues[1].text.find("state="), std::string::npos);
    EXPECT_EQ(check.issues[1].text.find("dztd_ctp"), std::string::npos);
    EXPECT_EQ(check.issues[1].text.find("交易网关"), std::string::npos);
    EXPECT_EQ(check.issues[1].text.find("AuthFailed"), std::string::npos);

    EXPECT_EQ(check.issues[2].key, "td_account_login_failed_a3");
    expect_text_contains(check.issues[2].text,
                         {"交易账户 a3 在会话区间 08:30-15:00 内登录失败：当前状态 "
                          "结算单确认失败，原因：未知原因（进度 7/10）"});
    EXPECT_EQ(check.issues[2].text.find("state="), std::string::npos);
    EXPECT_EQ(check.issues[2].text.find("dztd_ctp"), std::string::npos);
    EXPECT_EQ(check.issues[2].text.find("交易网关"), std::string::npos);
    EXPECT_EQ(check.issues[2].text.find("SettlementConfirmFailed"), std::string::npos);

    // 全部 TD 失败码按固定中文文案映射（契约 td-status §2.5：不得展示裸 code）
    const std::vector<std::pair<std::string, std::string>> td_codes = {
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
    };
    for (const auto& [code, chinese] : td_codes) {
        SCOPED_TRACE(code);
        const auto mapped = evaluate_td_login_check(
            {td_gateway(
                "dztd_ctp", login,
                {td_account("a1", true, false,
                            make_td_status("LoginFailed", 5, 10, make_last_error(code, "")))})},
            jan15(8, 30, 5));
        expect_single_issue(mapped, "td_account_login_failed_a1", "warn");
        ASSERT_EQ(mapped.issues.size(), 1u);
        expect_text_contains(
            mapped.issues.front().text,
            {"交易账户 a1 在会话区间 08:30-15:00 内登录失败：当前状态 登录失败，原因：" + chinese +
             "（进度 5/10）"});
        EXPECT_EQ(mapped.issues.front().text.find(code), std::string::npos) << code;
        EXPECT_EQ(mapped.issues.front().text.find("state="), std::string::npos);
        EXPECT_EQ(mapped.issues.front().text.find("dztd_ctp"), std::string::npos);
        EXPECT_EQ(mapped.issues.front().text.find("交易网关"), std::string::npos);
        EXPECT_EQ(mapped.issues.front().text.find("LoginFailed"), std::string::npos);
    }
    // 未知 code 回落固定兜底文案（不展示裸 code）
    const auto unknown_code = evaluate_td_login_check(
        {td_gateway("dztd_ctp", login,
                    {td_account("a1", true, false,
                                make_td_status("LoginFailed", 5, 10,
                                               make_last_error("some_future_code", "")))})},
        jan15(8, 30, 5));
    expect_single_issue(unknown_code, "td_account_login_failed_a1", "warn");
    ASSERT_EQ(unknown_code.issues.size(), 1u);
    expect_text_contains(unknown_code.issues.front().text,
                         {"交易账户 a1 在会话区间 08:30-15:00 内登录失败：当前状态 "
                          "登录失败，原因：交易登录链失败（进度 5/10）"});
    EXPECT_EQ(unknown_code.issues.front().text.find("some_future_code"), std::string::npos);
    EXPECT_EQ(unknown_code.issues.front().text.find("state="), std::string::npos);
    EXPECT_EQ(unknown_code.issues.front().text.find("dztd_ctp"), std::string::npos);
    EXPECT_EQ(unknown_code.issues.front().text.find("交易网关"), std::string::npos);
    EXPECT_EQ(unknown_code.issues.front().text.find("LoginFailed"), std::string::npos);
}

TEST(SystemAlertsChecksTest, TdWithinGraceNotReadyYieldsNoIssues) {
    const auto login = make_auto_login(true, {{"08:30", "15:00"}});
    TdLoginCheckInput gateway = td_gateway("dztd_ctp", login, {});
    gateway.accounts.push_back(
        td_account("a1", true, false, make_td_status("LoggingIn", 5, 10, nullptr)));
    gateway.accounts.push_back(
        td_account("a2", true, false, make_td_status("Disconnected", 1, 10, nullptr)));
    gateway.accounts.push_back(
        td_account("a3", true, false, make_td_status("Idle", 0, 10, nullptr)));
    gateway.accounts.push_back(
        td_account("a4", true, false, make_td_status("Authenticating", 4, 10, nullptr)));
    gateway.accounts.push_back(
        td_account("a5", true, false, make_td_status("QueryingSettlement", 9, 10, nullptr)));

    for (const auto now : {jan15(8, 30, 0), jan15(8, 30, 30), jan15(8, 30, 59)}) {
        SCOPED_TRACE(now);
        const auto check = evaluate_td_login_check({gateway}, now);
        expect_no_issues(check);
    }
}

TEST(SystemAlertsChecksTest, TdGraceBoundary59SecondsStaysSilentAnd60SecondsWarns) {
    const auto login = make_auto_login(true, {{"08:30", "15:00"}});
    const TdLoginCheckInput gateway =
        td_gateway("dztd_ctp", login,
                   {td_account("90001", true, false, make_td_status("LoggingIn", 5, 10, nullptr))});

    const auto silent = evaluate_td_login_check({gateway}, jan15(8, 30, 59));
    expect_no_issues(silent);

    // 恰 60 秒不宽限：未就绪 → warn
    const auto warned = evaluate_td_login_check({gateway}, jan15(8, 31, 0));
    expect_single_issue(warned, "td_account_not_ready_90001", "warn");
    EXPECT_EQ(warned.level, "warn");
    expect_text_contains(warned.issues.front().text,
                         {"交易账户 90001 在会话区间 08:30-15:00 "
                          "内已超过登录宽限期仍未就绪：当前状态 登录中（进度 5/10）"});
    EXPECT_EQ(warned.issues.front().text.find("state="), std::string::npos);
    EXPECT_EQ(warned.issues.front().text.find("dztd_ctp"), std::string::npos);
    EXPECT_EQ(warned.issues.front().text.find("交易网关"), std::string::npos);
    EXPECT_EQ(warned.issues.front().text.find("LoggingIn"), std::string::npos);
}

TEST(SystemAlertsChecksTest, TdAfterGraceNotReadyWarns) {
    const auto login = make_auto_login(true, {{"08:30", "15:00"}});
    const auto check = evaluate_td_login_check(
        {td_gateway(
            "dztd_ctp", login,
            {
                // 区间内掉线（重连中）
                td_account("90001", true, false, make_td_status("Disconnected", 1, 10, nullptr)),
                // 未登录（Idle）
                td_account("90002", true, false, make_td_status("Idle", 0, 10, nullptr)),
                // 登录链中间态
                td_account("90003", true, false,
                           make_td_status("LoadingInstruments", 8, 10, nullptr)),
                // td_status 缺 progress_*：仍能判定未就绪，文本省略进度
                td_account("90004", true, false,
                           nlohmann::json{{"state", "LoggingIn"}, {"last_error", nullptr}}),
            })},
        jan15(8, 31, 0));
    ASSERT_EQ(check.issues.size(), 4U);
    EXPECT_EQ(check.level, "warn");

    EXPECT_EQ(check.issues[0].key, "td_account_not_ready_90001");
    expect_text_contains(check.issues[0].text,
                         {"交易账户 90001 在会话区间 08:30-15:00 "
                          "内已超过登录宽限期仍未就绪：当前状态 连接断开（进度 1/10）"});
    EXPECT_EQ(check.issues[0].text.find("state="), std::string::npos);
    EXPECT_EQ(check.issues[0].text.find("dztd_ctp"), std::string::npos);
    EXPECT_EQ(check.issues[0].text.find("交易网关"), std::string::npos);
    EXPECT_EQ(check.issues[0].text.find("Disconnected"), std::string::npos);
    EXPECT_EQ(check.issues[1].key, "td_account_not_ready_90002");
    expect_text_contains(check.issues[1].text,
                         {"交易账户 90002 在会话区间 08:30-15:00 "
                          "内已超过登录宽限期仍未就绪：当前状态 未启动（进度 0/10）"});
    EXPECT_EQ(check.issues[1].text.find("state="), std::string::npos);
    EXPECT_EQ(check.issues[1].text.find("dztd_ctp"), std::string::npos);
    EXPECT_EQ(check.issues[1].text.find("交易网关"), std::string::npos);
    EXPECT_EQ(check.issues[1].text.find("Idle"), std::string::npos);
    EXPECT_EQ(check.issues[2].key, "td_account_not_ready_90003");
    expect_text_contains(check.issues[2].text,
                         {"交易账户 90003 在会话区间 08:30-15:00 "
                          "内已超过登录宽限期仍未就绪：当前状态 加载合约（进度 8/10）"});
    EXPECT_EQ(check.issues[2].text.find("state="), std::string::npos);
    EXPECT_EQ(check.issues[2].text.find("dztd_ctp"), std::string::npos);
    EXPECT_EQ(check.issues[2].text.find("交易网关"), std::string::npos);
    EXPECT_EQ(check.issues[2].text.find("LoadingInstruments"), std::string::npos);
    EXPECT_EQ(check.issues[3].key, "td_account_not_ready_90004");
    expect_text_contains(
        check.issues[3].text,
        {"交易账户 90004 在会话区间 08:30-15:00 内已超过登录宽限期仍未就绪：当前状态 登录中"});
    EXPECT_EQ(check.issues[3].text.find("state="), std::string::npos);
    EXPECT_EQ(check.issues[3].text.find("dztd_ctp"), std::string::npos);
    EXPECT_EQ(check.issues[3].text.find("交易网关"), std::string::npos);
    EXPECT_EQ(check.issues[3].text.find("LoggingIn"), std::string::npos);
    EXPECT_EQ(check.issues[3].text.find("/10"), std::string::npos);
}

TEST(SystemAlertsChecksTest, TdStatusMissingOrInvalidYieldsUnknown) {
    const auto login = make_auto_login(true, {{"08:30", "15:00"}});

    // 宽限内缺 td_status → unknown（不因宽限静默）
    const TdLoginCheckInput missing =
        td_gateway("dztd_ctp", login, {td_account("90001", true, false, std::nullopt)});
    const auto missing_early = evaluate_td_login_check({missing}, jan15(8, 30, 30));
    expect_single_issue(missing_early, "td_account_status_missing_90001", "unknown");
    expect_text_contains(
        missing_early.issues.front().text,
        {"交易账户 90001 在会话区间 08:30-15:00 内缺少状态信息，当前状态未知，无法确认登录结果"});
    EXPECT_EQ(missing_early.issues.front().text.find("state="), std::string::npos);
    EXPECT_EQ(missing_early.issues.front().text.find("dztd_ctp"), std::string::npos);
    EXPECT_EQ(missing_early.issues.front().text.find("交易网关"), std::string::npos);
    EXPECT_EQ(missing_early.issues.front().text.find("状态镜像"), std::string::npos);

    // 宽限外仍为 unknown missing（不是 not_ready）
    const auto missing_late = evaluate_td_login_check({missing}, jan15(8, 31, 0));
    expect_single_issue(missing_late, "td_account_status_missing_90001", "unknown");

    // 在线集合含该账户时，即使 td_status 缺失也视为就绪（ready 优先于 missing）
    const auto missing_but_online = evaluate_td_login_check(
        {td_gateway("dztd_ctp", login, {td_account("90001", true, true, std::nullopt)})},
        jan15(8, 31, 0));
    expect_no_issues(missing_but_online);

    // 非对象 / 缺 state / state 非字符串 → unknown td_account_status_invalid
    const std::vector<nlohmann::json> invalid_statuses = {
        nlohmann::json("not-an-object"),
        nlohmann::json::array(),
        nlohmann::json(42),
        nlohmann::json::object(),
        nlohmann::json{{"state", nullptr}},
        nlohmann::json{{"state", 7}},
        nlohmann::json{{"state", true}},
        nlohmann::json{{"state", nlohmann::json::array()}},
    };
    for (const auto& status : invalid_statuses) {
        SCOPED_TRACE(status.dump());
        const auto invalid = evaluate_td_login_check(
            {td_gateway("dztd_ctp", login, {td_account("90001", true, false, status)})},
            jan15(8, 30, 30));
        expect_single_issue(invalid, "td_account_status_invalid_90001", "unknown");
        expect_text_contains(invalid.issues.front().text,
                             {"交易账户 90001 在会话区间 08:30-15:00 "
                              "内状态信息格式异常，当前状态未知，无法确认登录结果"});
        EXPECT_EQ(invalid.issues.front().text.find("state="), std::string::npos);
        EXPECT_EQ(invalid.issues.front().text.find("dztd_ctp"), std::string::npos);
        EXPECT_EQ(invalid.issues.front().text.find("交易网关"), std::string::npos);
        EXPECT_EQ(invalid.issues.front().text.find("状态镜像"), std::string::npos);
    }
}

TEST(SystemAlertsChecksTest, TdMultiAccountAndGatewayIssuesFollowInputOrderAndAggregateLevels) {
    const auto login = make_auto_login(true, {{"08:30", "15:00"}});

    // warn（失败态 + 未就绪）+ 禁用账户跳过 + 正常 + unknown → warn，issues 按输入顺序
    TdLoginCheckInput gateway_a = td_gateway("dztd_a", login, {});
    gateway_a.accounts.push_back(td_account(
        "90002", true, false,
        make_td_status("AuthFailed", 3, 10, make_last_error("auth_rejected", "认证被拒"))));
    gateway_a.accounts.push_back(td_account(
        "90003", false, false,
        make_td_status("LoginFailed", 5, 10, make_last_error("login_rejected", "登录被拒"))));
    gateway_a.accounts.push_back(
        td_account("90001", true, false, make_td_status("LoggingIn", 5, 10, nullptr)));
    const auto warn_case = evaluate_td_login_check(
        {
            gateway_a,
            td_gateway("dztd_b", std::nullopt, {}),
            td_gateway("dztd_c", login, {td_account("90004", true, true, std::nullopt)}),
        },
        jan15(8, 31, 0));
    ASSERT_EQ(warn_case.issues.size(), 3U);
    EXPECT_EQ(warn_case.level, "warn");
    EXPECT_EQ(warn_case.issues[0].key, "td_account_login_failed_90002");
    EXPECT_EQ(warn_case.issues[0].level, "warn");
    EXPECT_EQ(warn_case.issues[1].key, "td_account_not_ready_90001");
    EXPECT_EQ(warn_case.issues[1].level, "warn");
    EXPECT_EQ(warn_case.issues[2].key, "td_auto_login_missing_dztd_b");
    EXPECT_EQ(warn_case.issues[2].level, "unknown");

    // 仅 unknown（缺失 auto_login + 账户缺状态）→ unknown
    const auto unknown_case = evaluate_td_login_check(
        {
            td_gateway("dztd_b", std::nullopt, {}),
            td_gateway("dztd_d", login, {td_account("90005", true, false, std::nullopt)}),
        },
        jan15(8, 31, 0));
    ASSERT_EQ(unknown_case.issues.size(), 2U);
    EXPECT_EQ(unknown_case.level, "unknown");
    EXPECT_EQ(unknown_case.issues[0].key, "td_auto_login_missing_dztd_b");
    EXPECT_EQ(unknown_case.issues[1].key, "td_account_status_missing_90005");

    // 全部正常（启用账户在线 / 禁用网关）→ normal 且无 issue
    const auto normal_case = evaluate_td_login_check(
        {
            td_gateway("dztd_a", login, {td_account("90001", true, true, std::nullopt)}),
            td_gateway("dztd_b", make_auto_login(false, {{"08:30", "15:00"}}),
                       {td_account("90002", true, false,
                                   make_td_status("AuthFailed", 3, 10,
                                                  make_last_error("auth_rejected", "认证被拒")))}),
        },
        jan15(8, 31, 0));
    expect_no_issues(normal_case);
}

TEST(SystemAlertsChecksTest, TdStateEnumsMapToChineseWordsAndUnknownFallsBack) {
    const auto login = make_auto_login(true, {{"08:30", "15:00"}});
    struct StateCase {
        std::string state;
        std::string chinese;
        bool failed = false;
    };
    // Ready 不进入 issue 文案（命中即视为就绪），其余 16 态覆盖中文映射。
    const std::vector<StateCase> cases = {
        {"Idle", "未启动", false},
        {"Connecting", "连接中", false},
        {"Connected", "已连接", false},
        {"Authenticating", "认证中", false},
        {"AuthFailed", "认证失败", true},
        {"Authenticated", "已认证", false},
        {"LoggingIn", "登录中", false},
        {"LoginFailed", "登录失败", true},
        {"LoggedIn", "已登录", false},
        {"Confirming", "确认结算单", false},
        {"SettlementConfirmFailed", "结算单确认失败", true},
        {"LoadingInstruments", "加载合约", false},
        {"InstrumentsLoadFailed", "合约加载失败", true},
        {"PositionQueryFailed", "持仓查询失败", true},
        {"QueryingSettlement", "查询结算单", false},
        {"Disconnected", "连接断开", false},
    };
    for (const auto& item : cases) {
        SCOPED_TRACE(item.state);
        const auto check = evaluate_td_login_check(
            {td_gateway(
                "dztd_ctp", login,
                {td_account("90001", true, false, make_td_status(item.state, 5, 10, nullptr))})},
            jan15(8, 31, 0));
        expect_single_issue(
            check, item.failed ? "td_account_login_failed_90001" : "td_account_not_ready_90001",
            "warn");
        const std::string& text = check.issues.front().text;
        expect_text_contains(text, {item.chinese});
        EXPECT_NE(text.find("当前状态 " + item.chinese), std::string::npos) << text;
        EXPECT_EQ(text.find(item.state), std::string::npos) << text;
        EXPECT_EQ(text.find("state="), std::string::npos) << text;
    }

    // 未知（未来新增）状态值：回落中文兜底，不泄漏英文枚举
    const auto unknown_state = evaluate_td_login_check(
        {td_gateway(
            "dztd_ctp", login,
            {td_account("90001", true, false, make_td_status("SomeFutureState", 5, 10, nullptr))})},
        jan15(8, 31, 0));
    expect_single_issue(unknown_state, "td_account_not_ready_90001", "warn");
    expect_text_contains(unknown_state.issues.front().text, {"当前状态 未知状态"});
    EXPECT_EQ(unknown_state.issues.front().text.find("SomeFutureState"), std::string::npos);

    // Ready 命中就绪分支：不产生 issue
    const auto ready = evaluate_td_login_check(
        {td_gateway("dztd_ctp", login,
                    {td_account("90001", true, false, make_td_status("Ready", 10, 10, nullptr))})},
        jan15(8, 31, 0));
    expect_no_issues(ready);
}

}  // namespace
}  // namespace dztrader::webui
