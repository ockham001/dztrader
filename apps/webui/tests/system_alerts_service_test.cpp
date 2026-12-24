/**
 * @file system_alerts_service_test.cpp
 * @brief dzweb 后台评估服务单元测试（#1125 / #1126，契约 webui-ws §2.6 / ADR 0091）。
 *
 * 覆盖：调度（启动首评 / 30 秒周期兜底 / 5 秒滑动去抖代数重置 / 无定时器与默认时钟降级）、
 * 载荷（evaluated_at / positions_ready / positions_reason / checks 三项 / positions）、
 * 持仓匹配集成（真 schema trade.db 数据源、逻辑未就绪与交易库不可读降级、真实
 * positions / checks.stg 输出、镜像更新与 WS 全量广播、内容不变不重播）、检查级别跃迁
 * 通知（非 warn → warn 一条、连续 warn 不重复、恢复后可再写、unknown 不写、message 为
 * 前缀 + 本轮 warn issues text 用「；」连接、无 notify 降级）、MD/TD 输入收集与登录窗口
 * 检查、触发帧集合与 FrameRouter 观察者。
 */

#include "system_alerts_service.h"

#include "frame_router.h"
#include "logical_position_service.h"
#include "mirror_store.h"
#include "process_mirror.h"
#include "system_alerts_checks.h"
#include "td_account_registry.h"
#include "td_position_row_writer.h"
#include "test_temp_dir.h"
#include "ws_broadcaster.h"

#include <dztrader/core/core_data_type.h>
#include <dztrader/platform/logical_position.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/struct.h>
#include <dztrader/tdstore/trade_db.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dztrader::webui {
namespace {

constexpr int kTestYear = 2026;
constexpr int kTestMonth = 12;
constexpr int kTestDay = 24;

/// 记录全部广播消息的假广播器（参考 notify_domain_service_test.cpp）。
class FakeBroadcaster : public WsBroadcaster {
public:
    struct Msg {
        std::string type;
        std::string instance_id;
        nlohmann::json data;
    };
    std::vector<Msg> messages;

    void broadcast(const std::string& type,
                   const std::string& instance_id,
                   const nlohmann::json& data) override {
        messages.push_back({.type = type, .instance_id = instance_id, .data = data});
    }
};

/// 可控假定时器：记录每次安排的延迟，由用例决定何时「到点」（参考 FakeScheduler）。
class FakeTimer {
public:
    SystemAlertsOptions::TimerScheduler scheduler() {
        return [this](int delay_ms, std::function<void()> on_fire) {
            delays_.push_back(delay_ms);
            pending_.push_back(std::move(on_fire));
        };
    }

    /// 触发第 index 个已安排的回调（按安排顺序；越界或已触发则忽略）。
    void fire(std::size_t index) {
        if (index >= pending_.size()) {
            return;
        }
        auto callback = std::move(pending_[index]);
        pending_[index] = nullptr;
        if (callback) {
            callback();
        }
    }

    [[nodiscard]] const std::vector<int>& delays() const noexcept { return delays_; }

private:
    std::vector<int> delays_;
    std::vector<std::function<void()>> pending_;
};

/// 本地时间（进程本地时区）→ Unix 秒；登录窗口检查按进程本地时区换算。
std::int64_t local_epoch_seconds(
    int year, int month, int day, int hour, int minute, int second = 0) {
    std::tm tm{};
    tm.tm_year = year - 1900;
    tm.tm_mon = month - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_sec = second;
    tm.tm_isdst = -1;
    return static_cast<std::int64_t>(std::mktime(&tm));
}

/// 真实内存组件 + 假时钟/定时器/广播/通知捕获的服务测试夹具。
struct Harness {
    MirrorStore mirror;
    ProcessMirror process_mirror;
    TdAccountRegistry td_accounts;
    LogicalPositionService logical_positions;
    FakeBroadcaster ws;
    FakeTimer timer;
    std::vector<nlohmann::json> notifications;
    std::vector<std::string> online_accounts;
    std::int64_t clock_ms = 0;
    std::filesystem::path dir;
    std::string trade_db_path;
    std::shared_ptr<SystemAlertsService> service;

    Harness()
        : process_mirror(mirror),
          logical_positions(process_mirror) {
        clock_ms = local_epoch_seconds(kTestYear, kTestMonth, kTestDay, 10, 0, 0) * 1000;
        dir = dztrader::test::unique_temp_dir("dz_webui_system_alerts_service_test");
        std::filesystem::create_directories(dir);
        trade_db_path = (dir / "trade.db").string();
        (void)dztrader::tdstore::ensure_trade_db(trade_db_path);
        service = make_service(/*with_timer=*/true, /*with_notify=*/true);
    }

    ~Harness() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    Harness(const Harness&) = delete;
    Harness& operator=(const Harness&) = delete;

    std::shared_ptr<SystemAlertsService> make_service(bool with_timer, bool with_notify) {
        SystemAlertsOptions options;
        options.clock = [this] { return clock_ms; };
        if (with_timer) {
            options.timer = timer.scheduler();
        }
        if (with_notify) {
            options.notify = [this](const nlohmann::json& payload) {
                notifications.push_back(payload);
            };
        }
        options.online_accounts = [this] { return online_accounts; };
        options.trade_db_path = [this] { return trade_db_path; };
        return std::make_shared<SystemAlertsService>(mirror, process_mirror, td_accounts,
                                                     logical_positions, ws, std::move(options));
    }

    /// 收到全量逻辑持仓帧 → LogicalPositionService::ready() 为 true。
    void sync_logical_positions() {
        logical_positions.on_rtn_logical_positions(
            nlohmann::json{{"positions", nlohmann::json::array()}});
    }

    /// 写入一条策略逻辑持仓（同步完成后直接生效；绝对赋值）。
    void apply_strategy_position(const std::string& strategy_id,
                                 const std::string& account_id,
                                 const std::string& instrument_id,
                                 std::int64_t net_volume) {
        logical_positions.on_set_logical_position(
            platform::LogicalPositionEntry{.strategy_id = strategy_id,
                                           .account_id = account_id,
                                           .instrument_id = instrument_id,
                                           .net_volume = net_volume});
    }

    /// 往测试交易库写一行持仓（真 schema；共享行夹具）。
    void insert_position(dztrader::test::TdPositionRowSeed seed) {
        const std::string error = dztrader::test::insert_td_position_row(trade_db_path, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    /// 往测试交易库写一行资金（用于制造 trading_accounts-only 快照）。
    void insert_account(dztrader::test::TdTradingAccountRowSeed seed) {
        const std::string error =
            dztrader::test::insert_td_trading_account_row(trade_db_path, seed);
        ASSERT_TRUE(error.empty()) << error;
    }
};

nlohmann::json auto_login_config(bool enabled,
                                 const std::string& login = "09:30",
                                 const std::string& logout = "15:00") {
    return nlohmann::json{
        {"enabled", enabled},
        {"schedules",
         nlohmann::json::array({nlohmann::json{{"login_time", login}, {"logout_time", logout}}})}};
}

nlohmann::json md_ok_status() { return nlohmann::json{{"last_error", nullptr}}; }

nlohmann::json md_failed_status() {
    return nlohmann::json{{"last_error",
                           {{"code", "login_rejected"},
                            {"message", "登录被拒"},
                            {"error_id", 3},
                            {"timestamp", 1766541600}}}};
}

nlohmann::json md_progress(std::int64_t min,
                           std::int64_t max,
                           std::int64_t current,
                           const std::string& desc = {}) {
    nlohmann::json progress{{"min", min}, {"max", max}, {"current", current}};
    if (!desc.empty()) {
        progress["desc"] = desc;
    }
    return progress;
}

nlohmann::json td_status_json(const std::string& state, const std::string& account_id = "acc_a") {
    return nlohmann::json{{"account_id", account_id},
                          {"state", state},
                          {"date", "20261224"},
                          {"login_time", ""},
                          {"progress_desc", ""},
                          {"progress_min", 0},
                          {"progress_max", 10},
                          {"progress_current", 0},
                          {"last_error", nullptr},
                          {"settlement_unconfirmed", false},
                          {"ext", nlohmann::json::object()}};
}

void set_process_configs(Harness& h, std::initializer_list<std::string> names) {
    nlohmann::json configs = nlohmann::json::object();
    for (const auto& name : names) {
        configs[name] = nlohmann::json::object();
    }
    h.process_mirror.update_process_configs(configs);
}

void set_accounts(Harness& h,
                  const std::string& gateway,
                  std::initializer_list<std::pair<std::string, bool>> accounts) {
    std::vector<TdAccountRegistryEntry> entries;
    for (const auto& [account_id, enabled] : accounts) {
        entries.push_back(TdAccountRegistryEntry{
            .account_id = account_id, .gateway = gateway, .account_name = "", .enabled = enabled});
    }
    h.td_accounts.reconcile_gateway(gateway, entries);
}

const nlohmann::json* find_issue(const nlohmann::json& check, std::string_view key) {
    if (!check.is_object()) {
        return nullptr;
    }
    const auto issues_it = check.find("issues");
    if (issues_it == check.end() || !issues_it->is_array()) {
        return nullptr;
    }
    for (const auto& issue : *issues_it) {
        if (issue.is_object() && std::string_view(issue.value("key", std::string())) == key) {
            return &issue;
        }
    }
    return nullptr;
}

bool has_issue(const nlohmann::json& check, std::string_view key) {
    return find_issue(check, key) != nullptr;
}

bool issues_mention(const nlohmann::json& check, std::string_view needle) {
    if (!check.is_object()) {
        return false;
    }
    const auto issues_it = check.find("issues");
    if (issues_it == check.end() || !issues_it->is_array()) {
        return false;
    }
    const std::string needle_text(needle);
    for (const auto& issue : *issues_it) {
        if (!issue.is_object()) {
            continue;
        }
        if (issue.value("key", std::string()).find(needle_text) != std::string::npos) {
            return true;
        }
        if (issue.value("text", std::string()).find(needle_text) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool notification_mentions(const std::vector<nlohmann::json>& notifications,
                           std::string_view needle) {
    const std::string needle_text(needle);
    for (const auto& notification : notifications) {
        if (notification.value("message", std::string()).find(needle_text) != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::vector<std::byte> make_ext_json_frame(DzFrameType type, const nlohmann::json& payload) {
    const std::string json = payload.dump();
    const auto unpadded = static_cast<std::uint32_t>(json.size());
    const std::uint32_t padded = (unpadded + 7u) & ~7u;
    const std::size_t total = sizeof(DzFrameHeader) + sizeof(DzExtFrameHeader) + padded;
    std::vector<std::byte> bytes(total, std::byte{0});
    DzFrameHeader header{};
    header.frame_size = static_cast<std::uint32_t>(total);
    header.frame_type = type;
    std::memcpy(bytes.data(), &header, sizeof(header));
    DzExtFrameHeader ext{};
    ext.data_size = unpadded;
    std::memcpy(bytes.data() + sizeof(DzFrameHeader), &ext, sizeof(ext));
    if (!json.empty()) {
        std::memcpy(bytes.data() + sizeof(DzFrameHeader) + sizeof(DzExtFrameHeader), json.data(),
                    json.size());
    }
    return bytes;
}

std::vector<std::byte> make_ext_inst_json_frame(DzFrameType type,
                                                std::string_view instance_id,
                                                const nlohmann::json& payload) {
    const std::string json = payload.dump();
    const auto unpadded = static_cast<std::uint32_t>(json.size());
    const std::uint32_t padded = (unpadded + 7u) & ~7u;
    const std::size_t total = sizeof(DzFrameHeader) + sizeof(DzExtInstFrameHeader) + padded;
    std::vector<std::byte> bytes(total, std::byte{0});
    DzFrameHeader header{};
    header.frame_size = static_cast<std::uint32_t>(total);
    header.frame_type = type;
    std::memcpy(bytes.data(), &header, sizeof(header));
    DzExtInstFrameHeader ext{};
    const std::size_t id_len = std::min(instance_id.size(), sizeof(ext.instance_id) - 1);
    if (id_len > 0) {
        std::memcpy(ext.instance_id, instance_id.data(), id_len);
    }
    ext.data_size = unpadded;
    std::memcpy(bytes.data() + sizeof(DzFrameHeader), &ext, sizeof(ext));
    if (!json.empty()) {
        std::memcpy(bytes.data() + sizeof(DzFrameHeader) + sizeof(DzExtInstFrameHeader),
                    json.data(), json.size());
    }
    return bytes;
}

// ===== 调度 =====

TEST(SystemAlertsServiceTest, StartSchedulesImmediateAndFallbackIdempotently) {
    Harness h;
    h.service->start();
    ASSERT_EQ(h.timer.delays(), (std::vector<int>{0, kSystemAlertsFallbackMs}));
    h.service->start();
    EXPECT_EQ(h.timer.delays().size(), 2u);
    EXPECT_EQ(h.service->evaluation_count(), 0u);

    h.timer.fire(0);
    EXPECT_EQ(h.service->evaluation_count(), 1u);
    EXPECT_TRUE(h.service->last_published().has_value());

    h.timer.fire(1);
    EXPECT_EQ(h.service->evaluation_count(), 2u);
    ASSERT_EQ(h.timer.delays().size(), 3u);
    EXPECT_EQ(h.timer.delays()[2], kSystemAlertsFallbackMs);

    h.timer.fire(2);
    EXPECT_EQ(h.service->evaluation_count(), 3u);
    ASSERT_EQ(h.timer.delays().size(), 4u);
    EXPECT_EQ(h.timer.delays()[3], kSystemAlertsFallbackMs);
}

TEST(SystemAlertsServiceTest, NoTimerDegradesToManualEvaluation) {
    Harness h;
    auto service = h.make_service(/*with_timer=*/false, /*with_notify=*/true);
    service->start();
    service->start();
    service->touch();
    service->touch();
    EXPECT_TRUE(h.timer.delays().empty());
    EXPECT_EQ(service->evaluation_count(), 0u);

    service->evaluate_now();
    EXPECT_EQ(service->evaluation_count(), 1u);
    EXPECT_TRUE(service->last_published().has_value());
}

TEST(SystemAlertsServiceTest, DefaultsClockToSystemClockAndToleratesMissingDependencies) {
    MirrorStore mirror;
    ProcessMirror process_mirror(mirror);
    TdAccountRegistry td_accounts;
    LogicalPositionService logical_positions(process_mirror);
    FakeBroadcaster ws;
    const std::int64_t before_ms =
        static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::system_clock::now().time_since_epoch())
                                      .count());
    SystemAlertsService service(mirror, process_mirror, td_accounts, logical_positions, ws);
    service.start();
    service.touch();
    service.evaluate_now();
    const std::int64_t after_ms =
        static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::system_clock::now().time_since_epoch())
                                      .count());

    ASSERT_TRUE(service.last_published().has_value());
    const auto evaluated_at = service.last_published()->at("evaluated_at").get<std::int64_t>();
    EXPECT_GE(evaluated_at, before_ms);
    EXPECT_LE(evaluated_at, after_ms);
    EXPECT_EQ(service.evaluation_count(), 1u);
    EXPECT_EQ(ws.messages.size(), 1u);
}

TEST(SystemAlertsServiceTest, TouchResetsDebounceAndOnlyLatestGenerationEvaluates) {
    Harness h;
    h.service->touch();
    h.service->touch();
    h.service->touch();
    ASSERT_EQ(h.timer.delays(), (std::vector<int>{kSystemAlertsDebounceMs, kSystemAlertsDebounceMs,
                                                  kSystemAlertsDebounceMs}));
    EXPECT_EQ(h.service->evaluation_count(), 0u);

    // 旧代回调到期：no-op
    h.timer.fire(0);
    EXPECT_EQ(h.service->evaluation_count(), 0u);
    h.timer.fire(1);
    EXPECT_EQ(h.service->evaluation_count(), 0u);

    // 最新代回调到期：评估一次
    h.timer.fire(2);
    EXPECT_EQ(h.service->evaluation_count(), 1u);

    // 新 touch 安排新的 5000ms 去抖并再次可评估
    h.service->touch();
    ASSERT_EQ(h.timer.delays().size(), 4u);
    EXPECT_EQ(h.timer.delays()[3], kSystemAlertsDebounceMs);
    h.timer.fire(3);
    EXPECT_EQ(h.service->evaluation_count(), 2u);
}

// ===== 载荷、持仓匹配与发布 =====

TEST(SystemAlertsServiceTest, PayloadNotReadyWhenLogicalPositionsNotSynced) {
    Harness h;
    // 交易库里放真实持仓；逻辑持仓未就绪时不得查库或伪造匹配
    h.insert_position(
        {.account_id = "acc_a", .instrument_id = "rb2601", .direction = 1, .volume = 2});
    h.service->evaluate_now();
    ASSERT_TRUE(h.service->last_published().has_value());
    const auto& payload = *h.service->last_published();

    EXPECT_EQ(payload.at("evaluated_at").get<std::int64_t>(), h.clock_ms);
    EXPECT_FALSE(payload.at("positions_ready").get<bool>());
    EXPECT_EQ(payload.at("positions_reason").get<std::string>(), kPositionsReasonLogicalNotReady);
    ASSERT_TRUE(payload.at("positions").is_array());
    EXPECT_TRUE(payload.at("positions").empty());

    const auto& checks = payload.at("checks");
    ASSERT_TRUE(checks.is_object());
    for (const char* key : {"md", "td", "stg"}) {
        ASSERT_TRUE(checks.contains(key)) << key;
        const auto& check = checks.at(key);
        ASSERT_TRUE(check.is_object()) << key;
        EXPECT_TRUE(check.at("level").is_string()) << key;
        ASSERT_TRUE(check.at("issues").is_array()) << key;
        for (const auto& issue : check.at("issues")) {
            ASSERT_TRUE(issue.is_object());
            EXPECT_TRUE(issue.contains("key"));
            EXPECT_TRUE(issue.contains("level"));
            EXPECT_TRUE(issue.contains("text"));
            EXPECT_FALSE(issue.value("text", std::string()).empty());
        }
    }
    EXPECT_EQ(checks.at("stg").at("level").get<std::string>(), "unknown");
    EXPECT_TRUE(has_issue(checks.at("stg"), kStgIssueLogicalNotReady));
    const auto* logical_issue = find_issue(checks.at("stg"), kStgIssueLogicalNotReady);
    ASSERT_NE(logical_issue, nullptr);
    EXPECT_NE(logical_issue->value("text", std::string()).find("逻辑持仓镜像尚未完成启动同步"),
              std::string::npos);
    EXPECT_FALSE(has_issue(checks.at("stg"), kStgIssueTradeDbUnavailable));
    // 无网关时 md/td 不得伪装正常（契约 webui-ws §2.6）
    EXPECT_EQ(checks.at("md").at("level").get<std::string>(), "unknown");
    EXPECT_EQ(checks.at("td").at("level").get<std::string>(), "unknown");
}

TEST(SystemAlertsServiceTest, PayloadReadyOmitsReasonWhenLogicalSyncedAndDbReadable) {
    Harness h;
    h.service->evaluate_now();
    h.sync_logical_positions();
    h.clock_ms += 1000;
    h.service->evaluate_now();

    const auto& payload = *h.service->last_published();
    EXPECT_EQ(payload.at("evaluated_at").get<std::int64_t>(), h.clock_ms);
    EXPECT_TRUE(payload.at("positions_ready").get<bool>());
    EXPECT_FALSE(payload.contains("positions_reason"));
    ASSERT_TRUE(payload.at("positions").is_array());
    EXPECT_TRUE(payload.at("positions").empty());
    const auto& stg = payload.at("checks").at("stg");
    EXPECT_EQ(stg.at("level").get<std::string>(), "normal");
    EXPECT_TRUE(stg.at("issues").empty());
    EXPECT_FALSE(has_issue(stg, kStgIssueLogicalNotReady));
    EXPECT_FALSE(has_issue(stg, kStgIssueTradeDbUnavailable));
    EXPECT_EQ(h.ws.messages.size(), 2u);
}

TEST(SystemAlertsServiceTest, ReadyEvaluationProducesRealPositionsAndStgNormal) {
    Harness h;
    set_accounts(h, "dztd_ctp", {{"acc_a", true}});
    h.insert_position(
        {.account_id = "acc_a", .instrument_id = "rb2601", .direction = 1, .volume = 2});
    h.sync_logical_positions();
    h.apply_strategy_position("strat_a", "acc_a", "rb2601", 2);
    h.service->evaluate_now();

    const auto& payload = *h.service->last_published();
    EXPECT_TRUE(payload.at("positions_ready").get<bool>());
    EXPECT_FALSE(payload.contains("positions_reason"));
    ASSERT_EQ(payload.at("positions").size(), 1u);
    const auto& position = payload.at("positions")[0];
    EXPECT_EQ(position.at("account_id").get<std::string>(), "acc_a");
    EXPECT_EQ(position.at("instrument_id").get<std::string>(), "rb2601");
    EXPECT_EQ(position.at("actual_net").get<std::int64_t>(), 2);
    EXPECT_EQ(position.at("strategy_net").get<std::int64_t>(), 2);
    EXPECT_EQ(position.at("position_diff").get<std::int64_t>(), 0);
    EXPECT_EQ(position.at("status").get<std::string>(), "matched");
    EXPECT_FALSE(position.contains("unknown_direction"));
    const auto& stg = payload.at("checks").at("stg");
    EXPECT_EQ(stg.at("level").get<std::string>(), "normal");
    EXPECT_TRUE(stg.at("issues").empty());
}

TEST(SystemAlertsServiceTest, RawOnlineAccountsFormScopeWhenRegistryUnavailable) {
    Harness h;
    // 注册表不可用（available()==false）→ 仪表盘账户范围回退在线（Ready）集合
    h.online_accounts = {"acc_online"};
    h.insert_position(
        {.account_id = "acc_online", .instrument_id = "rb2601", .direction = 1, .volume = 2});
    h.insert_position(
        {.account_id = "acc_out_of_scope", .instrument_id = "rb2601", .direction = 1, .volume = 5});
    h.sync_logical_positions();
    h.service->evaluate_now();

    const auto& payload = *h.service->last_published();
    EXPECT_TRUE(payload.at("positions_ready").get<bool>());
    ASSERT_EQ(payload.at("positions").size(), 1u);
    EXPECT_EQ(payload.at("positions")[0].at("account_id").get<std::string>(), "acc_online");
    EXPECT_EQ(payload.at("positions")[0].at("actual_net").get<std::int64_t>(), 2);
    EXPECT_EQ(payload.at("positions")[0].at("strategy_net").get<std::int64_t>(), 0);
    EXPECT_EQ(payload.at("positions")[0].at("position_diff").get<std::int64_t>(), -2);
    EXPECT_EQ(payload.at("positions")[0].at("status").get<std::string>(), "mismatched");
    const auto& stg = payload.at("checks").at("stg");
    EXPECT_EQ(stg.at("level").get<std::string>(), "warn");
    ASSERT_TRUE(has_issue(stg, "stg_position_mismatch_acc_online_rb2601"));
    EXPECT_FALSE(issues_mention(stg, "acc_out_of_scope"));
}

TEST(SystemAlertsServiceTest, DisabledAndOfflineAccountsInRegistryScopeAreIncluded) {
    Harness h;
    set_accounts(h, "dztd_ctp", {{"acc_enabled", true}, {"acc_disabled", false}});
    h.insert_position(
        {.account_id = "acc_disabled", .instrument_id = "rb2601", .direction = 1, .volume = 2});
    h.sync_logical_positions();
    h.apply_strategy_position("strat_a", "acc_disabled", "rb2601", 2);
    h.service->evaluate_now();

    const auto& payload = *h.service->last_published();
    EXPECT_TRUE(payload.at("positions_ready").get<bool>());
    ASSERT_EQ(payload.at("positions").size(), 1u);
    EXPECT_EQ(payload.at("positions")[0].at("account_id").get<std::string>(), "acc_disabled");
    EXPECT_EQ(payload.at("positions")[0].at("actual_net").get<std::int64_t>(), 2);
    EXPECT_EQ(payload.at("positions")[0].at("status").get<std::string>(), "matched");
    EXPECT_EQ(payload.at("checks").at("stg").at("level").get<std::string>(), "normal");
}

TEST(SystemAlertsServiceTest, SnapshotOnlyAccountWithoutPositionsYieldsNormal) {
    Harness h;
    set_accounts(h, "dztd_ctp", {{"acc_a", true}});
    h.insert_account({.account_id = "acc_a", .date = "20261009", .seq = 1});
    h.sync_logical_positions();
    h.service->evaluate_now();

    const auto& payload = *h.service->last_published();
    EXPECT_TRUE(payload.at("positions_ready").get<bool>());
    EXPECT_FALSE(payload.contains("positions_reason"));
    EXPECT_TRUE(payload.at("positions").empty());
    const auto& stg = payload.at("checks").at("stg");
    EXPECT_EQ(stg.at("level").get<std::string>(), "normal");
    EXPECT_TRUE(stg.at("issues").empty());
}

TEST(SystemAlertsServiceTest, ReadyPositionsUpdateMirrorBroadcastAndUnchangedSkips) {
    Harness h;
    set_accounts(h, "dztd_ctp", {{"acc_a", true}});
    h.insert_position(
        {.account_id = "acc_a", .instrument_id = "rb2601", .direction = 1, .volume = 2});
    // 范围外（已删除）账户的实际行不参与：范围来自注册表
    h.insert_position(
        {.account_id = "acc_deleted", .instrument_id = "rb2601", .direction = 1, .volume = 9});
    h.sync_logical_positions();
    h.service->evaluate_now();

    ASSERT_EQ(h.ws.messages.size(), 1u);
    const auto& first_message = h.ws.messages[0];
    EXPECT_EQ(first_message.type, "system_alerts");
    EXPECT_TRUE(first_message.instance_id.empty());
    EXPECT_TRUE(first_message.data.at("positions_ready").get<bool>());
    ASSERT_EQ(first_message.data.at("positions").size(), 1u);
    EXPECT_EQ(first_message.data.at("positions")[0].at("actual_net").get<std::int64_t>(), 2);
    EXPECT_EQ(first_message.data.at("positions")[0].at("status").get<std::string>(), "mismatched");
    EXPECT_EQ(first_message.data.at("checks").at("stg").at("level").get<std::string>(), "warn");
    EXPECT_EQ(h.mirror.instance(std::string(kMasterInstance)).at("system_alerts"),
              first_message.data);
    EXPECT_EQ(h.mirror.snapshot().at("dztraderd").at("system_alerts"), first_message.data);
    const std::int64_t first_evaluated_at =
        first_message.data.at("evaluated_at").get<std::int64_t>();

    // 内容不变：不重复广播，镜像与 last_published 保持首份
    h.clock_ms += 5000;
    h.service->evaluate_now();
    EXPECT_EQ(h.ws.messages.size(), 1u);
    EXPECT_EQ(h.service->last_published()->at("evaluated_at").get<std::int64_t>(),
              first_evaluated_at);
    EXPECT_EQ(h.mirror.instance(std::string(kMasterInstance))
                  .at("system_alerts")
                  .at("evaluated_at")
                  .get<std::int64_t>(),
              first_evaluated_at);

    // 持仓变化 → 内容变化：更新镜像并广播新载荷（snapshot 可恢复）
    h.insert_position(
        {.account_id = "acc_a", .instrument_id = "rb2610", .direction = 1, .volume = 3});
    h.clock_ms += 1000;
    h.service->evaluate_now();
    ASSERT_EQ(h.ws.messages.size(), 2u);
    const auto& second_message = h.ws.messages[1];
    EXPECT_EQ(second_message.data.at("evaluated_at").get<std::int64_t>(), h.clock_ms);
    ASSERT_EQ(second_message.data.at("positions").size(), 2u);
    EXPECT_EQ(second_message.data.at("positions")[1].at("instrument_id").get<std::string>(),
              "rb2610");
    EXPECT_EQ(h.mirror.instance(std::string(kMasterInstance)).at("system_alerts"),
              second_message.data);
    EXPECT_EQ(h.mirror.snapshot().at("dztraderd").at("system_alerts"), second_message.data);
    EXPECT_EQ(*h.service->last_published(), second_message.data);
}

TEST(SystemAlertsServiceTest, FirstEvaluationUpdatesMirrorAndBroadcastsOnce) {
    Harness h;
    h.service->evaluate_now();

    ASSERT_TRUE(h.service->last_published().has_value());
    ASSERT_EQ(h.ws.messages.size(), 1u);
    const auto& message = h.ws.messages[0];
    EXPECT_EQ(message.type, "system_alerts");
    EXPECT_TRUE(message.instance_id.empty());
    EXPECT_EQ(message.data, *h.service->last_published());
    EXPECT_EQ(h.mirror.instance(std::string(kMasterInstance)).at("system_alerts"),
              *h.service->last_published());
    // 连接 snapshot = MirrorStore 全量：dztraderd.system_alerts 自动进入快照（契约 webui-ws §2.1）
    EXPECT_EQ(h.mirror.snapshot().at("dztraderd").at("system_alerts"), message.data);
}

TEST(SystemAlertsServiceTest, UnchangedContentDoesNotRebroadcastOrUpdateMirror) {
    Harness h;
    h.service->evaluate_now();
    const std::int64_t first_evaluated_at =
        h.service->last_published()->at("evaluated_at").get<std::int64_t>();

    h.clock_ms += 5000;
    h.service->evaluate_now();
    EXPECT_EQ(h.service->evaluation_count(), 2u);
    EXPECT_EQ(h.ws.messages.size(), 1u);
    EXPECT_EQ(h.mirror.instance(std::string(kMasterInstance))
                  .at("system_alerts")
                  .at("evaluated_at")
                  .get<std::int64_t>(),
              first_evaluated_at);
    EXPECT_EQ(h.service->last_published()->at("evaluated_at").get<std::int64_t>(),
              first_evaluated_at);
}

TEST(SystemAlertsServiceTest, ChangedContentBroadcastsAndUpdatesMirror) {
    Harness h;
    h.service->evaluate_now();
    ASSERT_EQ(h.ws.messages.size(), 1u);
    const std::int64_t first_evaluated_at =
        h.service->last_published()->at("evaluated_at").get<std::int64_t>();

    // 填入 MD 网关状态使 md 从 unknown 变为 warn（内容变化）
    set_process_configs(h, {"dzmd_ctp"});
    h.mirror.update("dzmd_ctp", "auto_login", auto_login_config(true));
    h.mirror.update("dzmd_ctp", "md_status", md_ok_status());
    h.mirror.update("dzmd_ctp", "progress", md_progress(0, 10, 5));
    h.clock_ms += 1000;
    h.service->evaluate_now();

    ASSERT_EQ(h.ws.messages.size(), 2u);
    const auto& message = h.ws.messages[1];
    EXPECT_EQ(message.type, "system_alerts");
    EXPECT_TRUE(message.instance_id.empty());
    EXPECT_EQ(message.data.at("checks").at("md").at("level").get<std::string>(), "warn");
    EXPECT_EQ(message.data.at("evaluated_at").get<std::int64_t>(), h.clock_ms);
    EXPECT_NE(message.data.at("evaluated_at").get<std::int64_t>(), first_evaluated_at);
    EXPECT_EQ(h.mirror.instance(std::string(kMasterInstance)).at("system_alerts"), message.data);
    EXPECT_EQ(*h.service->last_published(), message.data);
}

// ===== 检查级别跃迁通知 =====

TEST(SystemAlertsServiceTest, MdTransitionNotifiesOnceAndRepeatsAfterRecovery) {
    Harness h;
    set_process_configs(h, {"dzmd_ctp"});
    h.mirror.update("dzmd_ctp", "auto_login", auto_login_config(true));
    h.mirror.update("dzmd_ctp", "md_status", md_ok_status());
    h.mirror.update("dzmd_ctp", "progress", md_progress(0, 10, 5));

    // 未见 → warn：写一条
    h.service->evaluate_now();
    ASSERT_EQ(h.notifications.size(), 1u);
    const auto& first = h.notifications[0];
    EXPECT_EQ(first.value("source", std::string()), "dzweb");
    EXPECT_EQ(first.value("level", std::string()), "warning");
    EXPECT_FALSE(first.value("popup", true));
    EXPECT_EQ(first.value("timestamp", std::int64_t{0}), h.clock_ms / 1000);
    EXPECT_FALSE(first.contains("account_id"));
    EXPECT_FALSE(first.contains("count"));
    const std::string first_message = first.value("message", std::string());
    EXPECT_FALSE(first_message.empty());
    EXPECT_EQ(first_message.rfind("行情网关（MD）检查异常：", 0), 0u);
    EXPECT_NE(first_message.find("dzmd_ctp"), std::string::npos);
    ASSERT_EQ(h.ws.messages.size(), 1u);
    EXPECT_EQ(h.ws.messages[0].data.at("checks").at("md").at("level").get<std::string>(), "warn");

    // 连续 warn 但内容变化（新增第二个 warn 网关）：不重复写通知
    set_process_configs(h, {"dzmd_ctp", "dzmd_ctp2"});
    h.mirror.update("dzmd_ctp2", "auto_login", auto_login_config(true));
    h.mirror.update("dzmd_ctp2", "md_status", md_ok_status());
    h.mirror.update("dzmd_ctp2", "progress", md_progress(0, 10, 5));
    h.clock_ms += 1000;
    h.service->evaluate_now();
    EXPECT_EQ(h.ws.messages.size(), 2u);
    EXPECT_EQ(h.notifications.size(), 1u);
    EXPECT_EQ(h.ws.messages[1].data.at("checks").at("md").at("level").get<std::string>(), "warn");
    EXPECT_TRUE(has_issue(h.ws.messages[1].data.at("checks").at("md"), "md_not_ready_dzmd_ctp2"));

    // warn → normal：不写
    h.mirror.update("dzmd_ctp", "auto_login", auto_login_config(false));
    h.mirror.update("dzmd_ctp2", "auto_login", auto_login_config(false));
    h.clock_ms += 1000;
    h.service->evaluate_now();
    EXPECT_EQ(h.notifications.size(), 1u);
    EXPECT_EQ(h.ws.messages.size(), 3u);
    EXPECT_EQ(h.ws.messages[2].data.at("checks").at("md").at("level").get<std::string>(), "normal");

    // normal → warn：恢复后再写一条
    h.mirror.update("dzmd_ctp", "auto_login", auto_login_config(true));
    h.mirror.update("dzmd_ctp2", "auto_login", auto_login_config(true));
    h.clock_ms += 1000;
    h.service->evaluate_now();
    ASSERT_EQ(h.notifications.size(), 2u);
    EXPECT_EQ(h.notifications[1].value("source", std::string()), "dzweb");
    EXPECT_EQ(h.notifications[1].value("level", std::string()), "warning");
    EXPECT_FALSE(h.notifications[1].value("popup", true));
    EXPECT_EQ(h.notifications[1].value("timestamp", std::int64_t{0}), h.clock_ms / 1000);
    EXPECT_EQ(
        h.notifications[1].value("message", std::string()).rfind("行情网关（MD）检查异常：", 0),
        0u);
}

TEST(SystemAlertsServiceTest, TdTransitionHandlesNormalUnknownWarnAndRecovery) {
    Harness h;
    set_process_configs(h, {"dztd_ctp"});
    set_accounts(h, "dztd_ctp", {{"acc_a", true}});
    h.mirror.update("acc_a", "td_status", td_status_json("Idle"));
    h.mirror.update("dztd_ctp", "auto_login", auto_login_config(false));

    const auto td_level = [&h] {
        return h.service->last_published()->at("checks").at("td").at("level").get<std::string>();
    };

    // normal：不写
    h.service->evaluate_now();
    EXPECT_EQ(td_level(), "normal");
    EXPECT_TRUE(h.notifications.empty());

    // normal → unknown：不写
    set_process_configs(h, {});
    h.mirror.erase("dztd_ctp", "auto_login");
    h.clock_ms += 1000;
    h.service->evaluate_now();
    EXPECT_EQ(td_level(), "unknown");
    EXPECT_TRUE(has_issue(h.service->last_published()->at("checks").at("td"),
                          "td_auto_login_missing_dztd_ctp"));
    EXPECT_TRUE(h.notifications.empty());

    // unknown → warn：写一条
    h.mirror.update("dztd_ctp", "auto_login", auto_login_config(true));
    h.clock_ms += 1000;
    h.service->evaluate_now();
    ASSERT_EQ(td_level(), "warn");
    ASSERT_EQ(h.notifications.size(), 1u);
    const auto& first = h.notifications[0];
    EXPECT_EQ(first.value("source", std::string()), "dzweb");
    EXPECT_EQ(first.value("level", std::string()), "warning");
    EXPECT_FALSE(first.value("popup", true));
    EXPECT_EQ(first.value("timestamp", std::int64_t{0}), h.clock_ms / 1000);
    EXPECT_FALSE(first.contains("account_id"));
    EXPECT_FALSE(first.contains("count"));
    const std::string first_message = first.value("message", std::string());
    EXPECT_FALSE(first_message.empty());
    EXPECT_EQ(first_message.rfind("交易网关（TD）检查异常：", 0), 0u);
    EXPECT_NE(first_message.find("acc_a"), std::string::npos);

    // 连续 warn 但内容变化（状态变化）：不重复写
    h.mirror.update("acc_a", "td_status", td_status_json("Connecting"));
    h.clock_ms += 1000;
    h.service->evaluate_now();
    EXPECT_EQ(td_level(), "warn");
    EXPECT_EQ(h.notifications.size(), 1u);

    // warn → normal：不写
    h.mirror.update("dztd_ctp", "auto_login", auto_login_config(false));
    h.clock_ms += 1000;
    h.service->evaluate_now();
    EXPECT_EQ(td_level(), "normal");
    EXPECT_EQ(h.notifications.size(), 1u);

    // normal → warn：再写
    h.mirror.update("dztd_ctp", "auto_login", auto_login_config(true));
    h.clock_ms += 1000;
    h.service->evaluate_now();
    EXPECT_EQ(td_level(), "warn");
    ASSERT_EQ(h.notifications.size(), 2u);

    // warn → unknown：不写
    h.mirror.erase("dztd_ctp", "auto_login");
    h.clock_ms += 1000;
    h.service->evaluate_now();
    EXPECT_EQ(td_level(), "unknown");
    EXPECT_EQ(h.notifications.size(), 2u);

    // unknown → warn：再写
    h.mirror.update("dztd_ctp", "auto_login", auto_login_config(true));
    h.clock_ms += 1000;
    h.service->evaluate_now();
    EXPECT_EQ(td_level(), "warn");
    ASSERT_EQ(h.notifications.size(), 3u);
    EXPECT_EQ(
        h.notifications[2].value("message", std::string()).rfind("交易网关（TD）检查异常：", 0),
        0u);
}

TEST(SystemAlertsServiceTest, StgWarnTransitionNotifiesOnceRepeatsAfterRecoveryAndJoinsTexts) {
    Harness h;
    set_accounts(h, "dztd_ctp", {{"acc_a", true}});
    h.insert_position(
        {.account_id = "acc_a", .instrument_id = "rb2601", .direction = 1, .volume = 2});
    h.insert_position(
        {.account_id = "acc_a", .instrument_id = "rb2610", .direction = -1, .volume = 1});
    h.sync_logical_positions();

    // 两处不匹配 → stg warn；首次进入 warn 写一条，message = 前缀 + warn texts 用「；」连接
    h.service->evaluate_now();
    const auto& stg = h.service->last_published()->at("checks").at("stg");
    EXPECT_EQ(stg.at("level").get<std::string>(), "warn");
    ASSERT_EQ(stg.at("issues").size(), 2u);
    const auto& issue0 = stg.at("issues")[0];
    const auto& issue1 = stg.at("issues")[1];
    EXPECT_EQ(issue0.at("key").get<std::string>(), "stg_position_mismatch_acc_a_rb2601");
    EXPECT_EQ(issue0.at("level").get<std::string>(), "warn");
    EXPECT_NE(issue0.at("text").get<std::string>().find("实际净仓 2"), std::string::npos);
    EXPECT_NE(issue0.at("text").get<std::string>().find("策略净仓 0"), std::string::npos);
    EXPECT_NE(issue0.at("text").get<std::string>().find("差值 -2"), std::string::npos);
    EXPECT_EQ(issue1.at("key").get<std::string>(), "stg_position_mismatch_acc_a_rb2610");
    EXPECT_EQ(issue1.at("level").get<std::string>(), "warn");
    EXPECT_NE(issue1.at("text").get<std::string>().find("实际净仓 -1"), std::string::npos);
    const std::string expected_message = "策略持仓检查异常：" +
                                         issue0.at("text").get<std::string>() + "；" +
                                         issue1.at("text").get<std::string>();

    ASSERT_EQ(h.notifications.size(), 1u);
    const auto& first = h.notifications[0];
    EXPECT_EQ(first.value("source", std::string()), "dzweb");
    EXPECT_EQ(first.value("level", std::string()), "warning");
    EXPECT_FALSE(first.value("popup", true));
    EXPECT_EQ(first.value("timestamp", std::int64_t{0}), h.clock_ms / 1000);
    EXPECT_EQ(first.value("message", std::string()), expected_message);
    EXPECT_FALSE(first.contains("account_id"));
    EXPECT_FALSE(first.contains("count"));

    // 连续 warn 但内容变化（新增第三条不匹配）：发布更新、通知不重复
    h.insert_position(
        {.account_id = "acc_a", .instrument_id = "rb2602", .direction = 1, .volume = 1});
    h.clock_ms += 1000;
    h.service->evaluate_now();
    EXPECT_EQ(h.ws.messages.size(), 2u);
    ASSERT_EQ(h.service->last_published()->at("checks").at("stg").at("issues").size(), 3u);
    EXPECT_EQ(h.service->last_published()->at("checks").at("stg").at("level").get<std::string>(),
              "warn");
    EXPECT_EQ(h.notifications.size(), 1u);

    // 恢复（策略净仓对齐实际净仓）：warn → normal 不写通知
    h.apply_strategy_position("strat_a", "acc_a", "rb2601", 2);
    h.apply_strategy_position("strat_a", "acc_a", "rb2610", -1);
    h.apply_strategy_position("strat_a", "acc_a", "rb2602", 1);
    h.clock_ms += 1000;
    h.service->evaluate_now();
    EXPECT_EQ(h.ws.messages.size(), 3u);
    const auto& normal_stg = h.service->last_published()->at("checks").at("stg");
    EXPECT_EQ(normal_stg.at("level").get<std::string>(), "normal");
    EXPECT_TRUE(normal_stg.at("issues").empty());
    EXPECT_EQ(h.notifications.size(), 1u);

    // normal → warn：恢复后再进入 warn 再写一条
    h.apply_strategy_position("strat_a", "acc_a", "rb2601", 5);
    h.clock_ms += 1000;
    h.service->evaluate_now();
    EXPECT_EQ(h.ws.messages.size(), 4u);
    const auto& warn_stg = h.service->last_published()->at("checks").at("stg");
    EXPECT_EQ(warn_stg.at("level").get<std::string>(), "warn");
    ASSERT_EQ(warn_stg.at("issues").size(), 1u);
    EXPECT_EQ(warn_stg.at("issues")[0].at("key").get<std::string>(),
              "stg_position_mismatch_acc_a_rb2601");
    ASSERT_EQ(h.notifications.size(), 2u);
    const auto& second = h.notifications[1];
    EXPECT_EQ(second.value("source", std::string()), "dzweb");
    EXPECT_EQ(second.value("level", std::string()), "warning");
    EXPECT_FALSE(second.value("popup", true));
    EXPECT_EQ(second.value("timestamp", std::int64_t{0}), h.clock_ms / 1000);
    EXPECT_EQ(second.value("message", std::string()),
              "策略持仓检查异常：" + warn_stg.at("issues")[0].at("text").get<std::string>());
}

TEST(SystemAlertsServiceTest, StgUnknownPositionDoesNotNotifyAndUnknownToWarnWritesOnce) {
    Harness h;
    set_accounts(h, "dztd_ctp", {{"acc_no_snapshot", true}});
    h.sync_logical_positions();
    h.apply_strategy_position("strat_a", "acc_no_snapshot", "rb2601", 2);
    h.service->evaluate_now();

    const auto& payload = *h.service->last_published();
    EXPECT_TRUE(payload.at("positions_ready").get<bool>());
    ASSERT_EQ(payload.at("positions").size(), 1u);
    const auto& position = payload.at("positions")[0];
    EXPECT_TRUE(position.at("actual_net").is_null());
    EXPECT_TRUE(position.at("position_diff").is_null());
    EXPECT_EQ(position.at("strategy_net").get<std::int64_t>(), 2);
    EXPECT_EQ(position.at("status").get<std::string>(), "unknown");
    EXPECT_FALSE(position.contains("unknown_direction"));
    const auto& stg = payload.at("checks").at("stg");
    EXPECT_EQ(stg.at("level").get<std::string>(), "unknown");
    ASSERT_TRUE(has_issue(stg, "stg_position_unknown_acc_no_snapshot_rb2601"));
    const auto* unknown_issue = find_issue(stg, "stg_position_unknown_acc_no_snapshot_rb2601");
    ASSERT_NE(unknown_issue, nullptr);
    EXPECT_EQ(unknown_issue->at("level").get<std::string>(), "unknown");
    EXPECT_TRUE(h.notifications.empty());
    EXPECT_FALSE(notification_mentions(h.notifications, "策略持仓检查异常"));

    // unknown → warn：账户出现快照且不匹配，写一条通知
    h.insert_position(
        {.account_id = "acc_no_snapshot", .instrument_id = "rb2601", .direction = 1, .volume = 5});
    h.clock_ms += 1000;
    h.service->evaluate_now();
    const auto& warn_stg = h.service->last_published()->at("checks").at("stg");
    EXPECT_EQ(warn_stg.at("level").get<std::string>(), "warn");
    ASSERT_TRUE(has_issue(warn_stg, "stg_position_mismatch_acc_no_snapshot_rb2601"));
    ASSERT_EQ(h.notifications.size(), 1u);
    EXPECT_EQ(h.notifications[0].value("message", std::string()),
              "策略持仓检查异常：" + warn_stg.at("issues")[0].at("text").get<std::string>());
}

TEST(SystemAlertsServiceTest, StgMixedWarnAndUnknownAggregatesWarnAndNotifiesWarnTextOnly) {
    Harness h;
    set_accounts(h, "dztd_ctp", {{"acc_a", true}, {"acc_old", true}});
    h.insert_position(
        {.account_id = "acc_a", .instrument_id = "rb2601", .direction = 1, .volume = 2});
    h.sync_logical_positions();
    h.apply_strategy_position("strat_a", "acc_old", "rb2602", 1);
    h.service->evaluate_now();

    const auto& payload = *h.service->last_published();
    EXPECT_TRUE(payload.at("positions_ready").get<bool>());
    ASSERT_EQ(payload.at("positions").size(), 2u);
    const auto& stg = payload.at("checks").at("stg");
    EXPECT_EQ(stg.at("level").get<std::string>(), "warn");
    ASSERT_EQ(stg.at("issues").size(), 2u);
    EXPECT_EQ(stg.at("issues")[0].at("key").get<std::string>(),
              "stg_position_mismatch_acc_a_rb2601");
    EXPECT_EQ(stg.at("issues")[0].at("level").get<std::string>(), "warn");
    EXPECT_EQ(stg.at("issues")[1].at("key").get<std::string>(),
              "stg_position_unknown_acc_old_rb2602");
    EXPECT_EQ(stg.at("issues")[1].at("level").get<std::string>(), "unknown");
    ASSERT_EQ(h.notifications.size(), 1u);
    const std::string message = h.notifications[0].value("message", std::string());
    EXPECT_EQ(message, "策略持仓检查异常：" + stg.at("issues")[0].at("text").get<std::string>());
    EXPECT_EQ(message.find(stg.at("issues")[1].at("text").get<std::string>()), std::string::npos);
}

TEST(SystemAlertsServiceTest, StgUnknownWhenTradeDbUnavailableAndNeverFakesMatching) {
    Harness h;
    set_accounts(h, "dztd_ctp", {{"acc_a", true}});
    h.trade_db_path = (h.dir / "missing.db").string();
    h.sync_logical_positions();
    h.service->evaluate_now();

    const auto& payload = *h.service->last_published();
    EXPECT_FALSE(payload.at("positions_ready").get<bool>());
    EXPECT_EQ(payload.at("positions_reason").get<std::string>(),
              kPositionsReasonTradeDbUnavailable);
    ASSERT_TRUE(payload.at("positions").is_array());
    EXPECT_TRUE(payload.at("positions").empty());
    const auto& stg = payload.at("checks").at("stg");
    EXPECT_EQ(stg.at("level").get<std::string>(), "unknown");
    ASSERT_TRUE(has_issue(stg, kStgIssueTradeDbUnavailable));
    const auto* issue = find_issue(stg, kStgIssueTradeDbUnavailable);
    ASSERT_NE(issue, nullptr);
    EXPECT_EQ(issue->value("level", std::string()), "unknown");
    EXPECT_NE(issue->value("text", std::string()).find("交易库不可读"), std::string::npos);
    EXPECT_NE(issue->value("text", std::string()).find("交易库不存在"), std::string::npos);
    EXPECT_FALSE(has_issue(stg, kStgIssueLogicalNotReady));
    EXPECT_TRUE(h.notifications.empty());

    // 路径未配置：同样降级为 trade_db_unavailable，文本写明具体原因
    h.trade_db_path.clear();
    h.clock_ms += 1000;
    h.service->evaluate_now();
    const auto& empty_path_payload = *h.service->last_published();
    EXPECT_FALSE(empty_path_payload.at("positions_ready").get<bool>());
    EXPECT_EQ(empty_path_payload.at("positions_reason").get<std::string>(),
              kPositionsReasonTradeDbUnavailable);
    EXPECT_TRUE(empty_path_payload.at("positions").empty());
    const auto& empty_path_stg = empty_path_payload.at("checks").at("stg");
    EXPECT_EQ(empty_path_stg.at("level").get<std::string>(), "unknown");
    const auto* empty_path_issue = find_issue(empty_path_stg, kStgIssueTradeDbUnavailable);
    ASSERT_NE(empty_path_issue, nullptr);
    EXPECT_NE(empty_path_issue->value("text", std::string()).find("交易库路径未配置"),
              std::string::npos);
    EXPECT_TRUE(h.notifications.empty());
}

TEST(SystemAlertsServiceTest, LogicalNotReadyTakesPriorityOverUnreadableTradeDb) {
    Harness h;
    h.trade_db_path = (h.dir / "missing.db").string();
    h.service->evaluate_now();

    const auto& payload = *h.service->last_published();
    EXPECT_FALSE(payload.at("positions_ready").get<bool>());
    EXPECT_EQ(payload.at("positions_reason").get<std::string>(), kPositionsReasonLogicalNotReady);
    EXPECT_TRUE(payload.at("positions").empty());
    const auto& stg = payload.at("checks").at("stg");
    EXPECT_EQ(stg.at("level").get<std::string>(), "unknown");
    EXPECT_TRUE(has_issue(stg, kStgIssueLogicalNotReady));
    EXPECT_FALSE(has_issue(stg, kStgIssueTradeDbUnavailable));
    EXPECT_TRUE(h.notifications.empty());
}

TEST(SystemAlertsServiceTest, MissingNotifySinkStillEvaluatesWithoutCrash) {
    Harness h;
    auto service = h.make_service(/*with_timer=*/true, /*with_notify=*/false);
    set_process_configs(h, {"dzmd_ctp"});
    h.mirror.update("dzmd_ctp", "auto_login", auto_login_config(true));
    h.mirror.update("dzmd_ctp", "md_status", md_ok_status());
    h.mirror.update("dzmd_ctp", "progress", md_progress(0, 10, 5));

    service->evaluate_now();
    ASSERT_TRUE(service->last_published().has_value());
    EXPECT_EQ(service->last_published()->at("checks").at("md").at("level").get<std::string>(),
              "warn");
    EXPECT_TRUE(h.notifications.empty());

    h.clock_ms += 1000;
    service->evaluate_now();
    EXPECT_EQ(service->evaluation_count(), 2u);
}

// ===== MD / TD 输入收集与登录窗口检查 =====

TEST(SystemAlertsServiceTest, MdCheckWarnsInWindowAfterGraceWhenNotReady) {
    Harness h;
    set_process_configs(h, {"dzmd_ctp"});
    h.mirror.update("dzmd_ctp", "auto_login", auto_login_config(true));
    h.mirror.update("dzmd_ctp", "md_status", md_ok_status());
    h.mirror.update("dzmd_ctp", "progress", md_progress(0, 10, 5, "登录中"));
    h.service->evaluate_now();

    const auto& md = h.service->last_published()->at("checks").at("md");
    EXPECT_EQ(md.at("level").get<std::string>(), "warn");
    const auto* issue = find_issue(md, "md_not_ready_dzmd_ctp");
    ASSERT_NE(issue, nullptr);
    EXPECT_EQ(issue->value("level", std::string()), "warn");
    const std::string text = issue->value("text", std::string());
    EXPECT_FALSE(text.empty());
    EXPECT_NE(text.find("dzmd_ctp"), std::string::npos);
}

TEST(SystemAlertsServiceTest, MdCheckWarnsImmediatelyOnLoginFailureWithinGrace) {
    Harness h;
    h.clock_ms = local_epoch_seconds(kTestYear, kTestMonth, kTestDay, 9, 30, 10) * 1000;
    set_process_configs(h, {"dzmd_ctp"});
    h.mirror.update("dzmd_ctp", "auto_login", auto_login_config(true));
    h.mirror.update("dzmd_ctp", "md_status", md_failed_status());
    h.mirror.update("dzmd_ctp", "progress", md_progress(0, 10, 5));
    h.service->evaluate_now();

    const auto& md = h.service->last_published()->at("checks").at("md");
    EXPECT_EQ(md.at("level").get<std::string>(), "warn");
    const auto* issue = find_issue(md, "md_login_failed_dzmd_ctp");
    ASSERT_NE(issue, nullptr);
    EXPECT_EQ(issue->value("level", std::string()), "warn");
    EXPECT_NE(issue->value("text", std::string()).find("登录被拒"), std::string::npos);
}

TEST(SystemAlertsServiceTest, MdCheckNormalOutsideWindowOrDisabled) {
    Harness h;
    h.clock_ms = local_epoch_seconds(kTestYear, kTestMonth, kTestDay, 20, 0, 0) * 1000;
    set_process_configs(h, {"dzmd_ctp"});
    h.mirror.update("dzmd_ctp", "auto_login", auto_login_config(true));
    h.mirror.update("dzmd_ctp", "md_status", md_ok_status());
    h.mirror.update("dzmd_ctp", "progress", md_progress(0, 10, 5));
    h.service->evaluate_now();
    {
        const auto& md = h.service->last_published()->at("checks").at("md");
        EXPECT_EQ(md.at("level").get<std::string>(), "normal");
        EXPECT_TRUE(md.at("issues").empty());
    }

    h.clock_ms = local_epoch_seconds(kTestYear, kTestMonth, kTestDay, 10, 0, 0) * 1000;
    h.mirror.update("dzmd_ctp", "auto_login", auto_login_config(false));
    h.service->evaluate_now();
    {
        const auto& md = h.service->last_published()->at("checks").at("md");
        EXPECT_EQ(md.at("level").get<std::string>(), "normal");
        EXPECT_TRUE(md.at("issues").empty());
    }
}

TEST(SystemAlertsServiceTest, ChecksAreUnknownWhenNoGatewaysDiscovered) {
    Harness h;
    h.service->evaluate_now();
    const auto& checks = h.service->last_published()->at("checks");
    EXPECT_EQ(checks.at("md").at("level").get<std::string>(), "unknown");
    EXPECT_TRUE(has_issue(checks.at("md"), kMdIssueNoGateway));
    EXPECT_EQ(checks.at("td").at("level").get<std::string>(), "unknown");
    EXPECT_TRUE(has_issue(checks.at("td"), kTdIssueNoGateway));
    EXPECT_EQ(checks.at("stg").at("level").get<std::string>(), "unknown");
    EXPECT_TRUE(h.notifications.empty());
}

TEST(SystemAlertsServiceTest, TdCheckOnlyChecksEnabledAccountsAndUsesOnlineProvider) {
    Harness h;
    set_process_configs(h, {"dztd_ctp"});
    set_accounts(h, "dztd_ctp", {{"acc_disabled", false}, {"acc_ready", true}});
    h.mirror.update("dztd_ctp", "auto_login", auto_login_config(true));
    // 禁用账户即使处于失败态也不得报告；启用账户 state=Ready 即就绪
    h.mirror.update("acc_disabled", "td_status", td_status_json("LoginFailed", "acc_disabled"));
    h.mirror.update("acc_ready", "td_status", td_status_json("Ready", "acc_ready"));
    h.service->evaluate_now();
    {
        const auto& td = h.service->last_published()->at("checks").at("td");
        EXPECT_EQ(td.at("level").get<std::string>(), "normal");
        EXPECT_TRUE(td.at("issues").empty());
    }

    // 启用账户超出宽限仍未就绪 → warn；禁用账户仍不报告
    set_accounts(h, "dztd_ctp", {{"acc_disabled", false}, {"acc_off", true}, {"acc_ready", true}});
    h.mirror.update("acc_off", "td_status", td_status_json("Idle", "acc_off"));
    h.clock_ms += 1000;
    h.service->evaluate_now();
    {
        const auto& td = h.service->last_published()->at("checks").at("td");
        EXPECT_EQ(td.at("level").get<std::string>(), "warn");
        ASSERT_TRUE(has_issue(td, "td_account_not_ready_acc_off"));
        EXPECT_FALSE(issues_mention(td, "acc_disabled"));
        EXPECT_FALSE(issues_mention(td, "acc_ready"));
    }

    // 在线（Ready）账户集合含该账户 → 就绪
    h.online_accounts = {"acc_off"};
    h.clock_ms += 1000;
    h.service->evaluate_now();
    EXPECT_EQ(h.service->last_published()->at("checks").at("td").at("level").get<std::string>(),
              "normal");
}

TEST(SystemAlertsServiceTest, TdCheckWarnsImmediatelyOnFailedStateWithinGrace) {
    Harness h;
    h.clock_ms = local_epoch_seconds(kTestYear, kTestMonth, kTestDay, 9, 30, 10) * 1000;
    set_process_configs(h, {"dztd_ctp"});
    set_accounts(h, "dztd_ctp", {{"acc_a", true}});
    h.mirror.update("dztd_ctp", "auto_login", auto_login_config(true));
    h.mirror.update("acc_a", "td_status", td_status_json("LoginFailed"));
    h.service->evaluate_now();

    const auto& td = h.service->last_published()->at("checks").at("td");
    EXPECT_EQ(td.at("level").get<std::string>(), "warn");
    const auto* issue = find_issue(td, "td_account_login_failed_acc_a");
    ASSERT_NE(issue, nullptr);
    EXPECT_EQ(issue->value("level", std::string()), "warn");
    EXPECT_NE(issue->value("text", std::string()).find("acc_a"), std::string::npos);
}

TEST(SystemAlertsServiceTest, CollectsGatewaysFromProcessConfigsMirrorDomainsAndRegistry) {
    Harness h;
    set_process_configs(h, {"dzmd_config_only", "dztd_config_proc"});
    h.mirror.update("dzmd_progress_only", "progress", md_progress(0, 10, 0));
    h.mirror.update("dzmd_status_only", "md_status", md_ok_status());
    h.mirror.update("dzmd_auto_only", "auto_login", auto_login_config(false));
    h.mirror.update("dztd_config_only", "td_config",
                    nlohmann::json{{"accounts", nlohmann::json::array()}});
    h.mirror.update("dztd_auto_only", "auto_login", auto_login_config(false));
    set_accounts(h, "dztd_registry_only", {{"acc_reg", true}});

    h.service->evaluate_now();
    const auto& checks = h.service->last_published()->at("checks");

    const auto& md = checks.at("md");
    EXPECT_EQ(md.at("level").get<std::string>(), "unknown");
    EXPECT_FALSE(has_issue(md, kMdIssueNoGateway));
    EXPECT_TRUE(has_issue(md, "md_auto_login_missing_dzmd_progress_only"));
    EXPECT_TRUE(has_issue(md, "md_auto_login_missing_dzmd_status_only"));
    EXPECT_TRUE(has_issue(md, "md_auto_login_missing_dzmd_config_only"));
    EXPECT_FALSE(issues_mention(md, "dzmd_auto_only"));

    const auto& td = checks.at("td");
    EXPECT_EQ(td.at("level").get<std::string>(), "unknown");
    EXPECT_FALSE(has_issue(td, kTdIssueNoGateway));
    EXPECT_TRUE(has_issue(td, "td_auto_login_missing_dztd_config_only"));
    EXPECT_TRUE(has_issue(td, "td_auto_login_missing_dztd_config_proc"));
    EXPECT_TRUE(has_issue(td, "td_auto_login_missing_dztd_registry_only"));
    EXPECT_FALSE(issues_mention(td, "dztd_auto_only"));
}

// ===== 触发帧与 FrameRouter 观察者 =====

TEST(SystemAlertsServiceTest, TriggerFrameSetMatchesContract) {
    const std::vector<DzFrameType> triggers = {
        DZ_FRAME_ORDER_REPORT,          DZ_FRAME_TRADE_REPORT,       DZ_FRAME_POSITION_INFO,
        DZ_FRAME_TRADING_ACCOUNT,       DZ_FRAME_ACCOUNT_STATUS,     DZ_FRAME_SET_LOGICAL_POSITION,
        DZ_FRAME_RTN_LOGICAL_POSITIONS, DZ_FRAME_RTN_PROCESS_CONFIG, DZ_FRAME_RTN_PROCESS_STATUS,
        DZ_FRAME_RTN_AUTO_LOGIN,        DZ_FRAME_RTN_MD_STATUS,      DZ_FRAME_RTN_PROGRESS,
        DZ_FRAME_TD_RTN_CONFIG,         DZ_FRAME_TD_RTN_STATUS,
    };
    for (const auto type : triggers) {
        EXPECT_TRUE(is_system_alerts_trigger_frame(type)) << static_cast<int>(type);
    }
    const std::vector<DzFrameType> non_triggers = {
        DZ_FRAME_RTN_LOG_CONFIG,        DZ_FRAME_NOTIFY_UI,
        DZ_FRAME_RTN_MD_CONFIG,         DZ_FRAME_OUTPUT_UI,
        DZ_FRAME_RTN_STRATEGY_REGISTER, DZ_FRAME_SHUTDOWN,
        DZ_FRAME_RTN_MD_SHM_CONFIG,     DZ_FRAME_RTN_SYSMON_SNAPSHOT,
    };
    for (const auto type : non_triggers) {
        EXPECT_FALSE(is_system_alerts_trigger_frame(type)) << static_cast<int>(type);
    }
}

TEST(SystemAlertsServiceTest, RegisterTriggersKeepsExistingHandlerAndDebounces) {
    Harness h;
    FrameRouter router([](std::function<void()> f) { f(); });
    int handler_calls = 0;
    std::string last_source;
    nlohmann::json last_payload;
    router.register_json<nlohmann::json>(
        DZ_FRAME_RTN_MD_STATUS, /*has_instance_id=*/true,
        [&](const std::string& source, const nlohmann::json& payload) {
            ++handler_calls;
            last_source = source;
            last_payload = payload;
        });
    register_system_alerts_triggers(router, h.service);

    // 触发帧：既有 handler 仍执行 + 观察者安排一次 5000ms 去抖
    const nlohmann::json status_payload = md_ok_status();
    const auto trigger_frame =
        make_ext_inst_json_frame(DZ_FRAME_RTN_MD_STATUS, "dzmd_ctp", status_payload);
    router.dispatch(shm::FrameView(trigger_frame.data()));
    EXPECT_EQ(handler_calls, 1);
    EXPECT_EQ(last_source, "dzmd_ctp");
    EXPECT_EQ(last_payload, status_payload);
    ASSERT_EQ(h.timer.delays().size(), 1u);
    EXPECT_EQ(h.timer.delays()[0], kSystemAlertsDebounceMs);

    // 无关帧：不触发去抖
    const auto unrelated_frame = make_ext_inst_json_frame(DZ_FRAME_RTN_MD_CONFIG, "dzmd_ctp",
                                                          nlohmann::json{{"source", "dzmd_ctp"}});
    router.dispatch(shm::FrameView(unrelated_frame.data()));
    EXPECT_EQ(handler_calls, 1);
    EXPECT_EQ(h.timer.delays().size(), 1u);

    // 无 instance_id 的触发帧同样经观察者投递
    const auto config_trigger = make_ext_json_frame(
        DZ_FRAME_RTN_PROCESS_CONFIG, nlohmann::json{{"dzmd_ctp", nlohmann::json::object()}});
    router.dispatch(shm::FrameView(config_trigger.data()));
    ASSERT_EQ(h.timer.delays().size(), 2u);
    EXPECT_EQ(h.timer.delays()[1], kSystemAlertsDebounceMs);

    // 去抖语义：旧代回调 no-op，最新代执行评估
    h.timer.fire(0);
    EXPECT_EQ(h.service->evaluation_count(), 0u);
    h.timer.fire(1);
    EXPECT_EQ(h.service->evaluation_count(), 1u);
}

TEST(SystemAlertsServiceTest, TriggerObserverPostsTouchToRouterPosterAndMergesTriggers) {
    Harness h;
    std::vector<std::function<void()>> posted;
    // 延迟 poster：模拟监听线程 -> IO 线程投递，锁住「IO 线程串行、不在监听线程改服务状态」
    FrameRouter router([&posted](std::function<void()> f) { posted.push_back(std::move(f)); });
    int handler_calls = 0;
    router.register_json<nlohmann::json>(
        DZ_FRAME_RTN_MD_STATUS, /*has_instance_id=*/true,
        [&](const std::string&, const nlohmann::json&) { ++handler_calls; });
    register_system_alerts_triggers(router, h.service);

    const auto first_frame =
        make_ext_inst_json_frame(DZ_FRAME_RTN_MD_STATUS, "dzmd_ctp", md_ok_status());
    router.dispatch(shm::FrameView(first_frame.data()));
    // 监听线程只负责投递：handler 与观察者 touch 均排队等待 IO 线程，未安排去抖定时器
    EXPECT_EQ(handler_calls, 0);
    EXPECT_TRUE(h.timer.delays().empty());
    ASSERT_EQ(posted.size(), 2u);  // 既有 handler 投递 + 观察者 touch 投递，互不覆盖
    posted[0]();
    EXPECT_EQ(handler_calls, 1);
    EXPECT_TRUE(h.timer.delays().empty());
    posted[1]();
    ASSERT_EQ(h.timer.delays().size(), 1u);
    EXPECT_EQ(h.timer.delays()[0], kSystemAlertsDebounceMs);

    // 第二次触发重置同一个 5 秒滑动去抖（多触发合并：旧代回调 no-op，仅最新代到期评估）
    const auto second_frame =
        make_ext_inst_json_frame(DZ_FRAME_RTN_MD_STATUS, "dzmd_ctp", md_ok_status());
    router.dispatch(shm::FrameView(second_frame.data()));
    ASSERT_EQ(posted.size(), 4u);
    posted[2]();
    posted[3]();
    EXPECT_EQ(handler_calls, 2);
    ASSERT_EQ(h.timer.delays().size(), 2u);
    EXPECT_EQ(h.timer.delays()[1], kSystemAlertsDebounceMs);
    h.timer.fire(0);
    EXPECT_EQ(h.service->evaluation_count(), 0u);
    h.timer.fire(1);
    EXPECT_EQ(h.service->evaluation_count(), 1u);
}

}  // namespace
}  // namespace dztrader::webui
