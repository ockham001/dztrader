/**
 * @file td_account_online_guard_test.cpp
 * @brief 账户在线守卫纯函数（契约 rest §2.9.11 / §2.9.12 共用的唯一实现）。
 *
 * 为什么单独测纯函数（`docs/unit-test-standard.md` §1「只断言外部可观察行为」与 #549
 * spec「预检守卫是纯函数，直接单测，不通过端点间接测」）：守卫是资金刷新与手工下单两个
 * 写端点的**同一实现**与**同一套错误码**，若只经端点间接测，两条端点各测一半、守卫新增
 * 分支时容易只补一处。这里直接喂依赖，覆盖全部 6 个结果与短路顺序，并断言 REST 映射。
 *
 * 用真 `TdAccountRegistry` + 真 `ProcessMirror`（不 mock）：两者都是纯内存投影，构造零成本，
 * mock 只会引入与生产不同的行为。
 */

#include "td_session_guard.h"

#include "td_account_registry.h"

#include <drogon/HttpTypes.h>
#include <dztrader/platform/process.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <memory>
#include <string>
#include <vector>

namespace dztrader::webui {
namespace {

class TdAccountOnlineGuardTest : public ::testing::Test {
protected:
    std::shared_ptr<TdAccountRegistry> registry_;
    std::shared_ptr<ProcessMirror> process_mirror_;

    void SetUp() override {
        registry_ = std::make_shared<TdAccountRegistry>();
        process_mirror_ = std::make_shared<ProcessMirror>();
    }

    /// 目标网关注册 + Running。
    void prime_gateway(const std::string& gateway) {
        nlohmann::json configs = nlohmann::json::object();
        configs[gateway] = nlohmann::json{
            {"args", nlohmann::json::array()},
            {"env", nlohmann::json::object()},
            {"restart",
             nlohmann::json{{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}}}};
        process_mirror_->update_process_configs(configs);
        dztrader::platform::ProcessStatus status;
        status.name = gateway;
        status.state = dztrader::platform::ChildState::Running;
        process_mirror_->update_status(gateway, status);
    }

    /// 账户写进注册表并标记「收到过配置帧」（= 注册表可用）。
    void seed_account(const std::string& gateway, const std::string& account_id) {
        registry_->reconcile_gateway(gateway, {TdAccountRegistryEntry{.account_id = account_id,
                                                                      .gateway = gateway,
                                                                      .account_name = "",
                                                                      .enabled = true}});
        registry_->note_config_frame_received();
    }

    /// 全部通过的场景：网关 Running + 账户已登记 + 在线 + 写通道就绪。
    TdAccountOnlineGuard evaluate_ready_case() {
        prime_gateway("dztd_ctp");
        seed_account("dztd_ctp", "acc_a");
        return evaluate_td_account_online_guard(registry_.get(), process_mirror_.get(), "acc_a",
                                                /*account_online=*/true,
                                                /*writer_ready=*/true);
    }
};

// 全部通过
TEST_F(TdAccountOnlineGuardTest, OkWhenAllConditionsHold) {
    EXPECT_EQ(evaluate_ready_case(), TdAccountOnlineGuard::Ok);
    EXPECT_FALSE(td_account_online_guard_error(TdAccountOnlineGuard::Ok).has_value());
}

// 注册表未装配（nullptr）→ RegistryUnavailable（不是 404：无法判定账户是否存在）
TEST_F(TdAccountOnlineGuardTest, NullRegistryIsUnavailable) {
    prime_gateway("dztd_ctp");
    EXPECT_EQ(evaluate_td_account_online_guard(nullptr, process_mirror_.get(), "acc_a", true, true),
              TdAccountOnlineGuard::RegistryUnavailable);
}

// 注册表降级（从未收到配置帧、也无持久化条目）→ RegistryUnavailable 而非 AccountInvalid
TEST_F(TdAccountOnlineGuardTest, DegradedRegistryIsUnavailableNotAccountInvalid) {
    prime_gateway("dztd_ctp");
    EXPECT_FALSE(registry_->available());
    EXPECT_EQ(evaluate_td_account_online_guard(registry_.get(), process_mirror_.get(), "acc_a",
                                               true, true),
              TdAccountOnlineGuard::RegistryUnavailable);
}

// 空 account_id → AccountInvalid（不查注册表）
TEST_F(TdAccountOnlineGuardTest, EmptyAccountIdIsInvalid) {
    prime_gateway("dztd_ctp");
    registry_->note_config_frame_received();
    EXPECT_EQ(
        evaluate_td_account_online_guard(registry_.get(), process_mirror_.get(), "", true, true),
        TdAccountOnlineGuard::AccountInvalid);
}

// 注册表可用但没有该账户 → AccountInvalid（404，不是降级 503）
TEST_F(TdAccountOnlineGuardTest, UnknownAccountIsInvalid) {
    prime_gateway("dztd_ctp");
    registry_->note_config_frame_received();
    EXPECT_EQ(evaluate_td_account_online_guard(registry_.get(), process_mirror_.get(),
                                               "acc_missing", true, true),
              TdAccountOnlineGuard::AccountInvalid);
}

// 注册表能解析网关，但进程镜像里没有该网关 → GatewayNotRunning
TEST_F(TdAccountOnlineGuardTest, UnregisteredGatewayIsNotRunning) {
    seed_account("dztd_ctp", "acc_a");
    // 不 prime_gateway：进程配置镜像里没有 dztd_ctp
    EXPECT_EQ(evaluate_td_account_online_guard(registry_.get(), process_mirror_.get(), "acc_a",
                                               true, true),
              TdAccountOnlineGuard::GatewayNotRunning);
}

// 网关已注册但镜像状态非 Running（Stopped）→ GatewayNotRunning
TEST_F(TdAccountOnlineGuardTest, StoppedGatewayIsNotRunning) {
    seed_account("dztd_ctp", "acc_a");
    nlohmann::json configs = nlohmann::json::object();
    configs["dztd_ctp"] = nlohmann::json{
        {"args", nlohmann::json::array()},
        {"env", nlohmann::json::object()},
        {"restart", nlohmann::json{{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}}}};
    process_mirror_->update_process_configs(configs);
    dztrader::platform::ProcessStatus status;
    status.name = "dztd_ctp";
    status.state = dztrader::platform::ChildState::Stopped;
    process_mirror_->update_status("dztd_ctp", status);

    EXPECT_EQ(evaluate_td_account_online_guard(registry_.get(), process_mirror_.get(), "acc_a",
                                               true, true),
              TdAccountOnlineGuard::GatewayNotRunning);
}

// 进程镜像未装配（nullptr）→ GatewayNotRunning（保守拒绝）
TEST_F(TdAccountOnlineGuardTest, NullProcessMirrorIsNotRunning) {
    seed_account("dztd_ctp", "acc_a");
    EXPECT_EQ(evaluate_td_account_online_guard(registry_.get(), nullptr, "acc_a", true, true),
              TdAccountOnlineGuard::GatewayNotRunning);
}

// 网关 Running 但账户离线 → AccountOffline
TEST_F(TdAccountOnlineGuardTest, OfflineAccountIsOffline) {
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    EXPECT_EQ(evaluate_td_account_online_guard(registry_.get(), process_mirror_.get(), "acc_a",
                                               /*account_online=*/false, true),
              TdAccountOnlineGuard::AccountOffline);
}

// 其余全通但写通道未就绪 → ChannelUnavailable
TEST_F(TdAccountOnlineGuardTest, WriterNotReadyIsChannelUnavailable) {
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    EXPECT_EQ(evaluate_td_account_online_guard(registry_.get(), process_mirror_.get(), "acc_a",
                                               true, /*writer_ready=*/false),
              TdAccountOnlineGuard::ChannelUnavailable);
}

// 短路顺序：注册表降级优先于账户/网关/通道的其余失败
TEST_F(TdAccountOnlineGuardTest, RegistryFailureShortCircuitsEverything) {
    // 注册表未收到配置帧（降级）、进程镜像空、账户离线、写通道未就绪 —— 第一失败必须是注册表
    EXPECT_EQ(evaluate_td_account_online_guard(registry_.get(), nullptr, "", false, false),
              TdAccountOnlineGuard::RegistryUnavailable);
}

// 短路顺序：账户未登记优先于网关未运行（契约 §2.9.11/§2.9.12 预检序号）
TEST_F(TdAccountOnlineGuardTest, AccountLookupPrecedesGatewayCheck) {
    registry_->note_config_frame_received();  // 注册表可用但无该账户
    // 网关也没 Running：必须回 404 语义而不是 409
    EXPECT_EQ(evaluate_td_account_online_guard(registry_.get(), process_mirror_.get(),
                                               "acc_missing", true, true),
              TdAccountOnlineGuard::AccountInvalid);
}

// 短路顺序：网关未运行优先于账户离线
TEST_F(TdAccountOnlineGuardTest, GatewayCheckPrecedesAccountOnline) {
    seed_account("dztd_ctp", "acc_a");  // 未 prime_gateway
    EXPECT_EQ(evaluate_td_account_online_guard(registry_.get(), process_mirror_.get(), "acc_a",
                                               /*account_online=*/false, true),
              TdAccountOnlineGuard::GatewayNotRunning);
}

// ============================================================================
// REST 错误映射（唯一实现：状态码 + error + 可选 code）
// ============================================================================

TEST(TdAccountOnlineGuardErrorTest, MapsEveryNonOkResult) {
    // 注册表降级：503，**不带** code（基础设施失败，契约 rest §1）
    {
        const auto err = td_account_online_guard_error(TdAccountOnlineGuard::RegistryUnavailable);
        ASSERT_TRUE(err.has_value());
        EXPECT_EQ(err->status, drogon::k503ServiceUnavailable);
        EXPECT_EQ(err->error, "account registry unavailable");
        EXPECT_TRUE(err->code.empty());
    }
    // 账户未登记：404 account_not_found
    {
        const auto err = td_account_online_guard_error(TdAccountOnlineGuard::AccountInvalid);
        ASSERT_TRUE(err.has_value());
        EXPECT_EQ(err->status, drogon::k404NotFound);
        EXPECT_EQ(err->error, "account not found");
        EXPECT_EQ(err->code, "account_not_found");
    }
    // 网关未运行：409 gateway_not_running
    {
        const auto err = td_account_online_guard_error(TdAccountOnlineGuard::GatewayNotRunning);
        ASSERT_TRUE(err.has_value());
        EXPECT_EQ(err->status, drogon::k409Conflict);
        EXPECT_EQ(err->error, "td gateway not running");
        EXPECT_EQ(err->code, "gateway_not_running");
    }
    // 账户离线：409 account_offline
    {
        const auto err = td_account_online_guard_error(TdAccountOnlineGuard::AccountOffline);
        ASSERT_TRUE(err.has_value());
        EXPECT_EQ(err->status, drogon::k409Conflict);
        EXPECT_EQ(err->error, "account offline");
        EXPECT_EQ(err->code, "account_offline");
    }
    // 写通道不可用：503，**不带** code
    {
        const auto err = td_account_online_guard_error(TdAccountOnlineGuard::ChannelUnavailable);
        ASSERT_TRUE(err.has_value());
        EXPECT_EQ(err->status, drogon::k503ServiceUnavailable);
        EXPECT_EQ(err->error, "shm writer not available");
        EXPECT_TRUE(err->code.empty());
    }
    // Ok 没有错误映射
    EXPECT_FALSE(td_account_online_guard_error(TdAccountOnlineGuard::Ok).has_value());
}

}  // namespace
}  // namespace dztrader::webui
