/**
 * @file td_refresh_controller_test.cpp
 * @brief 资金手动刷新 REST 端点（契约 rest §2.9.11 / 契约 td-refresh）：本文件同时覆盖
 *        单账户 `/{account_id}/refresh` 与全部账户 `refresh_all` 两个入口。
 *
 * 真 handler 直调 + 捕获响应（与 `td_account_controller_test` 同型），真 SHM 通道做帧断言，
 * 真账户注册表 + 进程镜像做预检。断言 HTTP 语义：预检失败码（404/409/503）与失败时不写帧。
 */

#include "td_data_controller.h"
#include "fake_data_change_notifier.h"
#include "frame_router.h"
#include "ready_shm_fixture.h"
#include "td_account_registry.h"
#include "td_domain_service.h"
#include "td_write_endpoint_fixture.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <dztrader/core/core_data_type.h>
#include <dztrader/platform/process.h>
#include <dztrader/structs.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace dztrader::webui {
namespace {

using test::ReadyShmFixture;

/// 记录广播的 WsBroadcaster 假实现（域服务构造需要；本文件不断言 WS）。
class NullBroadcaster : public WsBroadcaster {
public:
    void broadcast(const std::string&, const std::string&, const nlohmann::json&) override {}
};

class TdRefreshControllerTest : public ::testing::Test {
protected:
    ReadyShmFixture shm_;
    FrameRouter router_{[](std::function<void()> f) { f(); }};
    NullBroadcaster ws_;
    FakeDataChangeNotifier notifier_;
    std::shared_ptr<TdDomainService> domain_;
    std::shared_ptr<TdAccountRegistry> registry_;
    std::shared_ptr<ProcessMirror> process_mirror_;
    std::shared_ptr<ShmWriter> shm_writer_;
    std::shared_ptr<TdCtrl> ctrl_;

    void SetUp() override {
        domain_ = std::make_shared<TdDomainService>(router_, ws_, notifier_);
        registry_ = std::make_shared<TdAccountRegistry>();
        process_mirror_ = std::make_shared<ProcessMirror>();
        rebuild_ctrl();
    }

    void TearDown() override {
        ctrl_.reset();
        shm_writer_.reset();
        process_mirror_.reset();
        registry_.reset();
        domain_.reset();
    }

    /// 用指定写通道重建 Ctrl（替换 writer 的用例：nullptr = 未装配，未就绪 writer = 通道不可用）。
    void rebuild_ctrl_with_writer(std::shared_ptr<ShmWriter> writer) {
        shm_writer_ = writer;
        ctrl_ = std::make_shared<TdCtrl>(/*repo=*/nullptr, domain_, /*orders=*/nullptr,
                                         /*trades=*/nullptr, /*positions=*/nullptr,
                                         /*trading_accounts=*/nullptr, registry_, process_mirror_,
                                         shm_writer_);
    }

    /// 用当前依赖重建 Ctrl（用例中途替换 writer / 撤掉 registry 时用）。
    void rebuild_ctrl() { rebuild_ctrl_with_writer(std::make_shared<ShmWriter>(shm_.writer)); }

    /// 目标网关注册 + Running（共享实现见 td_write_endpoint_fixture.h）。
    void prime_gateway(const std::string& gateway) {
        test::prime_td_gateway_running(*process_mirror_, gateway);
    }

    /// 账户写进注册表（等价收到配置帧，契约 td-config §5）。
    void seed_account(const std::string& gateway, const std::string& account_id) {
        test::seed_td_registry_account(*registry_, gateway, account_id);
    }

    /// 账户 Ready（在线集合来源，契约 rest §2.9.1）。
    void mark_ready(const std::string& account_id) {
        test::mark_td_account_ready(*domain_, account_id);
    }

    /// 任意已认证用户（非 admin）请求：认证由 JWT advice 层负责，这里只注入 user_id。
    drogon::HttpResponsePtr invoke_refresh(const std::string& account_id) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->getAttributes()->insert("user_id", std::string("regular"));
        drogon::HttpResponsePtr captured;
        ctrl_->refresh_trading_account(
            req, [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; }, account_id);
        return captured;
    }

    /// 任意已认证用户（非 admin）POST 全部账户入口（契约 rest §2.9.11 `refresh_all`）。
    drogon::HttpResponsePtr invoke_refresh_all() {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Post);
        req->setPath("/api/td/trading_accounts/refresh_all");
        req->getAttributes()->insert("user_id", std::string("regular"));
        drogon::HttpResponsePtr captured;
        ctrl_->refresh_all_trading_accounts(
            req, [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; });
        return captured;
    }

    /// 收集通道里全部 `dztrader::FRAME_TD_REFRESH_REQ` 帧的 payload：`capture_ext_frame` 每次只排到
    /// 第一个匹配帧，多帧必须循环调用到 `found == false`。
    std::vector<nlohmann::json> captured_refresh_payloads() {
        std::vector<nlohmann::json> payloads;
        for (auto frame = shm_.capture_ext_frame(dztrader::FRAME_TD_REFRESH_REQ); frame.found;
             frame = shm_.capture_ext_frame(dztrader::FRAME_TD_REFRESH_REQ)) {
            payloads.push_back(frame.payload);
        }
        return payloads;
    }

    static nlohmann::json parse_body(const drogon::HttpResponsePtr& resp) {
        return nlohmann::json::parse(resp->getBody());
    }
};

TEST_F(TdRefreshControllerTest, DispatchesBasicJsonFrameForOnlineAccount) {
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    mark_ready("acc_a");

    auto resp = invoke_refresh("acc_a");

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}}));
    // 契约 td-refresh：JSON ext 帧、无 instance_id，payload {account_id, request_id}。
    const auto frame = shm_.capture_ext_frame(dztrader::FRAME_TD_REFRESH_REQ);
    ASSERT_TRUE(frame.found);
    EXPECT_EQ(frame.payload, (nlohmann::json{{"account_id", "acc_a"}, {"request_id", 0}}));
}

TEST_F(TdRefreshControllerTest, UnknownAccountReturns404AndWritesNoFrame) {
    prime_gateway("dztd_ctp");
    // 已收到过配置帧（注册表可用）但其中没有该账户 → 404，而不是降级 503。
    registry_->note_config_frame_received();

    auto resp = invoke_refresh("acc_missing");

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k404NotFound);
    EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "account_not_found");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdRefreshControllerTest, GatewayNotRunningReturns409AndWritesNoFrame) {
    // 注册表能解析出网关，但进程镜像里没有它的 Running 状态。
    seed_account("dztd_ctp", "acc_a");
    mark_ready("acc_a");

    auto resp = invoke_refresh("acc_a");

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k409Conflict);
    EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "gateway_not_running");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdRefreshControllerTest, OfflineAccountReturns409AndWritesNoFrame) {
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    // 不 mark_ready：注册表有账户但会话未 Ready（契约 rest §2.9.11 预检 4）。

    auto resp = invoke_refresh("acc_a");

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k409Conflict);
    EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "account_offline");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdRefreshControllerTest, DegradedRegistryReturns503BeforeAccountLookup) {
    // 注册表未收到任何配置帧（available=false）：503，且不因「账户查不到」误判 404。
    prime_gateway("dztd_ctp");
    auto resp = invoke_refresh("acc_a");
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    EXPECT_EQ(parse_body(resp).at("error").get<std::string>(), "account registry unavailable");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdRefreshControllerTest, PrecheckOrderAccountBeforeGateway) {
    // 契约 rest §2.9.11 预检顺序：账户不存在（2）先于网关 Running（3）。
    // 网关也没 Running、账户也不存在时，必须回 404 而不是 409。
    registry_->note_config_frame_received();  // 注册表可用但无该账户
    auto resp = invoke_refresh("acc_missing");
    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k404NotFound);
    EXPECT_EQ(parse_body(resp).at("code").get<std::string>(), "account_not_found");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdRefreshControllerTest, RegistryUnavailableReturns503AndWritesNoFrame) {
    registry_.reset();
    ctrl_ = std::make_shared<TdCtrl>(/*repo=*/nullptr, domain_, /*orders=*/nullptr,
                                     /*trades=*/nullptr, /*positions=*/nullptr,
                                     /*trading_accounts=*/nullptr, /*registry=*/nullptr,
                                     process_mirror_, shm_writer_);

    auto resp = invoke_refresh("acc_a");

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    EXPECT_EQ(parse_body(resp).at("error").get<std::string>(), "account registry unavailable");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdRefreshControllerTest, ShmWriterNotAvailableReturns503AndWritesNoFrame) {
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    mark_ready("acc_a");
    // 未就绪 writer（nullptr 底层 MultiWriter）→ is_ready() false（不依赖环境）。
    shm_writer_ = std::make_shared<ShmWriter>(std::shared_ptr<shm::MultiWriter>());
    ctrl_ = std::make_shared<TdCtrl>(/*repo=*/nullptr, domain_, /*orders=*/nullptr,
                                     /*trades=*/nullptr, /*positions=*/nullptr,
                                     /*trading_accounts=*/nullptr, registry_, process_mirror_,
                                     shm_writer_);

    auto resp = invoke_refresh("acc_a");

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    EXPECT_EQ(parse_body(resp).at("error").get<std::string>(), "shm writer not available");
    EXPECT_FALSE(shm_.has_any_frame());
}

// ===== 全部账户入口（POST /api/td/trading_accounts/refresh_all，契约 rest §2.9.11）=====

TEST_F(TdRefreshControllerTest,
       RefreshAllDispatchesFrameForEachOnlineAccountAndCountsSkippedOffline) {
    // 3 个已配置账户：2 个在线、1 个离线（同网关整组 reconcile 会互相覆盖 → 按网关分开播种）。
    seed_account("dztd_ctp_a", "acc_a");
    seed_account("dztd_ctp_b", "acc_b");
    seed_account("dztd_ctp_c", "acc_offline");
    mark_ready("acc_a");
    mark_ready("acc_b");

    const auto resp = invoke_refresh_all();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    EXPECT_EQ(body, (nlohmann::json{{"ok", true}, {"requested", 2}, {"skipped", 1}}));
    // 成功路径不带 `failed` 键（契约 §2.9.11：只有部分写帧失败才出现）。
    EXPECT_FALSE(body.contains("failed"));

    // 每个在线账户各一帧；顺序 = 在线集合（按 account_id 升序）。
    const auto payloads = captured_refresh_payloads();
    ASSERT_EQ(payloads.size(), 2U);
    EXPECT_EQ(payloads[0], (nlohmann::json{{"account_id", "acc_a"}, {"request_id", 0}}));
    EXPECT_EQ(payloads[1], (nlohmann::json{{"account_id", "acc_b"}, {"request_id", 0}}));
}

TEST_F(TdRefreshControllerTest, RefreshAllEmptyOnlineSetReturns200WithoutFrames) {
    // 只有已配置的离线账户：在线集合为空 → 200 requested:0，一帧不写（不是 4xx/5xx）。
    seed_account("dztd_ctp", "acc_offline");

    const auto resp = invoke_refresh_all();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"requested", 0}, {"skipped", 1}}));
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdRefreshControllerTest, RefreshAllRegistryNotAvailableCountsZeroSkippedInsteadOfGuessing) {
    // 注册表已装配但未收到配置帧（available=false）：配置集合不可信 → skipped 记 0（不猜测）。
    mark_ready("acc_a");

    const auto resp = invoke_refresh_all();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"requested", 1}, {"skipped", 0}}));
    const auto payloads = captured_refresh_payloads();
    ASSERT_EQ(payloads.size(), 1U);
    EXPECT_EQ(payloads[0], (nlohmann::json{{"account_id", "acc_a"}, {"request_id", 0}}));
}

TEST_F(TdRefreshControllerTest, RefreshAllRegistryNotWiredCountsZeroSkipped) {
    // 注册表未装配（nullptr）同样按 0 计，不是「所有账户都离线」。
    mark_ready("acc_a");
    registry_.reset();
    rebuild_ctrl();

    const auto resp = invoke_refresh_all();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"requested", 1}, {"skipped", 0}}));
    EXPECT_EQ(captured_refresh_payloads().size(), 1U);
}

TEST_F(TdRefreshControllerTest, RefreshAllDomainNotWiredReturns503AndWritesNoFrame) {
    // domain 未装配（装配故障）：503，不冒充「在线集合为空」的 200。
    ctrl_ = std::make_shared<TdCtrl>(/*repo=*/nullptr, /*domain=*/nullptr, /*orders=*/nullptr,
                                     /*trades=*/nullptr, /*positions=*/nullptr,
                                     /*trading_accounts=*/nullptr, registry_, process_mirror_,
                                     shm_writer_);

    const auto resp = invoke_refresh_all();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"error", "td domain unavailable"}}));
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdRefreshControllerTest, RefreshAllShmWriterNotWiredReturns503AndWritesNoFrame) {
    mark_ready("acc_a");
    rebuild_ctrl_with_writer(/*writer=*/nullptr);

    const auto resp = invoke_refresh_all();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"error", "shm writer not available"}}));
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdRefreshControllerTest, RefreshAllShmWriterNotReadyReturns503) {
    mark_ready("acc_a");
    mark_ready("acc_b");
    // writer 已装配但底层 MultiWriter 为空（is_ready()==false）→ 写通道不可用，与单账户
    // 入口同一文案 503 shm writer not available（不进入写帧循环）。
    rebuild_ctrl_with_writer(std::make_shared<ShmWriter>(std::shared_ptr<shm::MultiWriter>()));

    const auto resp = invoke_refresh_all();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"error", "shm writer not available"}}));
    EXPECT_FALSE(shm_.has_any_frame());
}

}  // namespace
}  // namespace dztrader::webui
