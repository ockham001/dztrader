/**
 * @file td_cancel_order_controller_test.cpp
 * @brief 手工撤单 REST 端点（契约 rest §2.9.13 / 契约 td-order）。
 *
 * 真 handler 直调 + 捕获响应（与 `td_place_order_controller_test` 同型），真 SHM 通道做帧断言，
 * 真账户注册表 + 进程镜像做预检，真 platform.db 做 admin 判定。
 *
 * 断言 HTTP 语义（200/400/403/404/409/503）、**写出的撤单帧 payload 与路径/请求体一致**、
 * 预检失败时一帧不写，以及契约 §2.9.13「不可撤 / 未知委托编号」的取舍 —— 不查库、不校验
 * 委托存在，未知编号同样 200 + 写帧（静默由 td 侧承担）。
 *
 * fixture 骨架与 `td_place_order_controller_test` 有重叠但**不抽公共基类**（unit-test-standard
 * §5.2/§5.4 要求注明不抽理由）：真正共享的预检播种已抽在 `td_write_endpoint_fixture.h`
 * （见其顶注「自由函数而非 fixture 基类」的既有决策）；两个用例的成员与断言对象不同——
 * 下单用例需要 `OrderIdMeta` 与编号断言，撤单用例刻意**不装配**它（撤单不分配/不消耗编号），
 * 抽成基类只会把 `OrderIdMeta` 耦合进撤单用例。`NullBroadcaster` / `capture_*_frame` 沿用
 * 本目录既有 controller 测试的 TU 内局部写法。
 *
 * 写帧失败 503（`{"error":"shm write failed"}`）由 `WriteFailureReturns503WithoutFrame`
 * 覆盖：经 `ReadyShmFixture::block_next_write_page` 占满当前页并阻塞下一页的页文件（确定性
 * 构造，定长 struct 帧不依赖超大 payload）；写通道不可用的 503 由
 * `ShmWriterNotReadyReturns503` 覆盖。
 */

#include "td_data_controller.h"

#include "fake_data_change_notifier.h"
#include "frame_router.h"
#include "ready_shm_fixture.h"
#include "repository.h"
#include "td_account_registry.h"
#include "td_domain_service.h"
#include "td_write_endpoint_fixture.h"
#include "test_temp_dir.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <dztrader/core/core_data_type.h>
#include <dztrader/core/core_struct.h>
#include <dztrader/platform/process.h>
#include <dztrader/structs.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace dztrader::webui {
namespace {

using test::ReadyShmFixture;

/// 记录广播的 WsBroadcaster 假实现（域服务构造需要；本文件不断言 WS）。
class NullBroadcaster : public WsBroadcaster {
public:
    void broadcast(const std::string&, const std::string&, const nlohmann::json&) override {}
};

class TdCancelOrderControllerTest : public ::testing::Test {
protected:
    ReadyShmFixture shm_;
    std::filesystem::path dir_;
    FrameRouter router_{[](std::function<void()> f) { f(); }};
    NullBroadcaster ws_;
    FakeDataChangeNotifier notifier_;
    std::shared_ptr<Repository> repo_;
    std::shared_ptr<TdDomainService> domain_;
    std::shared_ptr<TdAccountRegistry> registry_;
    std::shared_ptr<ProcessMirror> process_mirror_;
    std::shared_ptr<ShmWriter> shm_writer_;
    std::shared_ptr<TdCtrl> ctrl_;

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_td_cancel_order_test");
        std::filesystem::create_directories(dir_);
        // 真 platform.db：is_admin 走 ControllerBase → Repository::get_user_by_username
        repo_ = std::make_shared<Repository>(dir_ / "platform.db");
        repo_->create_user("admin", "Administrator", "admin@test.com", "pass", "admin");
        repo_->create_user("regular", "Regular User", "reg@test.com", "pass", "user");

        domain_ = std::make_shared<TdDomainService>(router_, ws_, notifier_);
        registry_ = std::make_shared<TdAccountRegistry>();
        process_mirror_ = std::make_shared<ProcessMirror>();
        shm_writer_ = std::make_shared<ShmWriter>(shm_.writer);
        rebuild_ctrl();
    }

    void TearDown() override {
        ctrl_.reset();
        shm_writer_.reset();
        process_mirror_.reset();
        registry_.reset();
        domain_.reset();
        repo_.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    void rebuild_ctrl() { ctrl_ = make_ctrl(domain_); }

    /// 撤单端点只依赖前半段依赖（**不装配委托编号计数器**：撤单不分配编号）。本文件所有用例
    /// 都经此构造（`order_id_meta` 恒为 nullptr），因此 200 用例同时证明撤单项不依赖、也不
    /// 消耗编号计数器。
    std::shared_ptr<TdCtrl> make_ctrl(std::shared_ptr<TdDomainService> domain) {
        return std::make_shared<TdCtrl>(repo_, std::move(domain), /*orders=*/nullptr,
                                        /*trades=*/nullptr, /*positions=*/nullptr,
                                        /*trading_accounts=*/nullptr, registry_, process_mirror_,
                                        shm_writer_);
    }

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

    /// 全部预检通过的场景（成功路径的基线）。
    void prime_ready_account() {
        prime_gateway("dztd_ctp");
        seed_account("dztd_ctp", "acc_a");
        mark_ready("acc_a");
    }

    drogon::HttpRequestPtr req_with_body(const std::string& user, const nlohmann::json& body) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->getAttributes()->insert("user_id", user);
        req->setBody(body.dump());
        return req;
    }

    drogon::HttpRequestPtr req_with_raw_body(const std::string& user, const std::string& body) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->getAttributes()->insert("user_id", user);
        req->setBody(body);
        return req;
    }

    drogon::HttpResponsePtr invoke(const drogon::HttpRequestPtr& req, const std::string& order_id) {
        drogon::HttpResponsePtr captured;
        ctrl_->cancel_order(
            req, [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; }, order_id);
        return captured;
    }

    /// 成功路径的默认调用：admin + 合法 body + 合法 order_id。
    drogon::HttpResponsePtr invoke_admin(const std::string& order_id = "4242") {
        return invoke(req_with_body("admin", nlohmann::json{{"account_id", "acc_a"}}), order_id);
    }

    static nlohmann::json parse_body(const drogon::HttpResponsePtr& resp) {
        return nlohmann::json::parse(resp->getBody());
    }

    /// 从真通道读第一帧 `TD_ORDER_CANCEL_REQ` 并解码 payload（basic 帧，无 instance_id）。
    struct CapturedCancel {
        bool found = false;
        dztrader::OrderCancelReq payload{};
    };
    CapturedCancel capture_cancel_frame() {
        CapturedCancel out;
        while (const auto* raw = shm_.reader->next_frame()) {
            const shm::FrameView view(raw);
            if (view.type() != dztrader::FRAME_TD_ORDER_CANCEL_REQ) {
                continue;
            }
            EXPECT_GE(view.frame_size(),
                      sizeof(dztrader::FrameHeader) + sizeof(dztrader::OrderCancelReq));
            std::memcpy(&out.payload, &view.payload<dztrader::OrderCancelReq>(),
                        sizeof(dztrader::OrderCancelReq));
            out.found = true;
            break;
        }
        return out;
    }
};

// ============================================================================
// 成功路径：200 + 撤单帧 payload 与路径/请求体逐字段一致（契约 rest §2.9.13）
// ============================================================================

TEST_F(TdCancelOrderControllerTest, DispatchesCancelFrameAndReturnsOk) {
    prime_ready_account();

    auto resp = invoke_admin("4242");

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(parse_body(resp).at("ok").get<bool>());

    // 契约 td-order：basic 帧，payload = dztrader::OrderCancelReq（既有 order_id + 路由
    // account_id）。
    const auto frame = capture_cancel_frame();
    ASSERT_TRUE(frame.found);
    EXPECT_EQ(frame.payload.order_id, 4242);
    EXPECT_STREQ(frame.payload.account_id, "acc_a");
}

TEST_F(TdCancelOrderControllerTest, LargeOrderIdIsCarriedVerbatim) {
    prime_ready_account();
    // int64 上界：路径参数 → payload 的转换不得截断/丢符号位
    auto resp = invoke_admin("9223372036854775807");

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto frame = capture_cancel_frame();
    ASSERT_TRUE(frame.found);
    EXPECT_EQ(frame.payload.order_id, 9223372036854775807LL);
    EXPECT_STREQ(frame.payload.account_id, "acc_a");
}

// 契约 §2.9.13「不可撤 / 未知委托编号」：端点不查库、不校验委托存在与归属 —— 未知编号也 200 +
// 写帧， 静默由 td 侧承担（无定位上下文 → WARN，不回报、不进消息中心）。
TEST_F(TdCancelOrderControllerTest, UnknownOrderIdIsAcceptedWithoutPreQuery) {
    prime_ready_account();

    auto resp = invoke_admin("999999");

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto frame = capture_cancel_frame();
    ASSERT_TRUE(frame.found);
    EXPECT_EQ(frame.payload.order_id, 999999);
}

// ============================================================================
// 403：仅 admin（契约 rest §2.9.13 预检 1）
// ============================================================================

TEST_F(TdCancelOrderControllerTest, NonAdminReturns403AndWritesNoFrame) {
    prime_ready_account();

    auto resp = invoke(req_with_body("regular", nlohmann::json{{"account_id", "acc_a"}}), "4242");

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k403Forbidden);
    const auto body = parse_body(resp);
    EXPECT_EQ(body.at("error").get<std::string>(), "admin required");
    EXPECT_EQ(body.at("code").get<std::string>(), "admin_required");
    EXPECT_FALSE(shm_.has_any_frame());
}

// ============================================================================
// 400：路径与请求体校验（契约 rest §2.9.13 预检 2），不带 code
// ============================================================================

TEST_F(TdCancelOrderControllerTest, InvalidOrderIdPathReturns400) {
    prime_ready_account();
    // 只接受纯十进制正整数：符号 / 小数 / 空白 / 非数字 / 0 / 越界全部 400
    for (const char* order_id : {"abc", "0", "-1", "1.5", " 1", "1x", "9223372036854775808"}) {
        auto resp = invoke_admin(order_id);
        ASSERT_NE(resp, nullptr) << "order_id=" << order_id;
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest) << "order_id=" << order_id;
        EXPECT_EQ(parse_body(resp).at("error").get<std::string>(), "bad request") << order_id;
        EXPECT_FALSE(parse_body(resp).contains("code")) << "order_id=" << order_id;
        EXPECT_FALSE(shm_.has_any_frame()) << "order_id=" << order_id;
    }
}

TEST_F(TdCancelOrderControllerTest, InvalidJsonReturns400) {
    prime_ready_account();

    auto resp = invoke(req_with_raw_body("admin", "{not json"), "4242");

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
    EXPECT_FALSE(parse_body(resp).contains("code"));
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdCancelOrderControllerTest, NonObjectBodyReturns400) {
    prime_ready_account();

    auto resp = invoke(req_with_raw_body("admin", "[1,2,3]"), "4242");

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdCancelOrderControllerTest, MissingOrEmptyAccountIdReturns400) {
    prime_ready_account();
    const nlohmann::json bodies[] = {
        nlohmann::json::object(),            // 缺 account_id
        nlohmann::json{{"account_id", ""}},  // 空串
        nlohmann::json{{"account_id", 42}},  // 类型不符
        nlohmann::json{{"account_id", std::string(sizeof(dztrader::AccountId), 'x')}},  // 超长
    };
    for (const auto& body : bodies) {
        auto resp = invoke(req_with_body("admin", body), "4242");
        ASSERT_NE(resp, nullptr) << body.dump();
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest) << body.dump();
        EXPECT_FALSE(shm_.has_any_frame()) << body.dump();
    }
}

// ============================================================================
// 404 / 409 / 503：账户在线守卫（与刷新 / 下单端点同一实现与同一套错误码）
// ============================================================================

TEST_F(TdCancelOrderControllerTest, UnknownAccountReturns404AndWritesNoFrame) {
    prime_gateway("dztd_ctp");
    registry_->note_config_frame_received();  // 注册表可用但不含该账户

    auto resp = invoke_admin();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k404NotFound);
    const auto body = parse_body(resp);
    EXPECT_EQ(body.at("error").get<std::string>(), "account not found");
    EXPECT_EQ(body.at("code").get<std::string>(), "account_not_found");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdCancelOrderControllerTest, GatewayNotRunningReturns409AndWritesNoFrame) {
    seed_account("dztd_ctp", "acc_a");
    mark_ready("acc_a");
    // 不 prime_gateway：进程镜像里没有 Running 状态

    auto resp = invoke_admin();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k409Conflict);
    const auto body = parse_body(resp);
    EXPECT_EQ(body.at("error").get<std::string>(), "td gateway not running");
    EXPECT_EQ(body.at("code").get<std::string>(), "gateway_not_running");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdCancelOrderControllerTest, OfflineAccountReturns409AndWritesNoFrame) {
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    // 不 mark_ready：账户未 Ready

    auto resp = invoke_admin();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k409Conflict);
    const auto body = parse_body(resp);
    EXPECT_EQ(body.at("error").get<std::string>(), "account offline");
    EXPECT_EQ(body.at("code").get<std::string>(), "account_offline");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdCancelOrderControllerTest, DegradedRegistryReturns503) {
    prime_gateway("dztd_ctp");
    // 注册表未收到任何配置帧（available=false）→ 503，不因「查不到」误判 404

    auto resp = invoke_admin();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    const auto body = parse_body(resp);
    EXPECT_EQ(body.at("error").get<std::string>(), "account registry unavailable");
    EXPECT_FALSE(body.contains("code"));
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdCancelOrderControllerTest, ShmWriterNotReadyReturns503) {
    prime_ready_account();
    // 未就绪 writer（nullptr 底层 MultiWriter）→ is_ready() false
    shm_writer_ = std::make_shared<ShmWriter>(std::shared_ptr<shm::MultiWriter>());
    rebuild_ctrl();

    auto resp = invoke_admin();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    const auto body = parse_body(resp);
    EXPECT_EQ(body.at("error").get<std::string>(), "shm writer not available");
    EXPECT_FALSE(body.contains("code"));
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdCancelOrderControllerTest, WriteFailureReturns503WithoutFrame) {
    // 确定性写帧失败：占满当前页 + 阻塞下一页（见 ready_shm_fixture.h）。
    prime_ready_account();
    auto blocked = shm_.block_next_write_page();
    ASSERT_TRUE(blocked.has_value());
    const uint64_t blocked_pos = shm_.writer->write_position();

    auto failed_resp = invoke_admin("4242");

    ASSERT_NE(failed_resp, nullptr);
    EXPECT_EQ(failed_resp->getStatusCode(), drogon::k503ServiceUnavailable);
    const auto failed_body = parse_body(failed_resp);
    EXPECT_EQ(failed_body.at("error").get<std::string>(), "shm write failed");
    EXPECT_FALSE(failed_body.contains("code"));
    EXPECT_EQ(shm_.writer->write_position(), blocked_pos);

    // 解除阻塞：reader 会跳过 fill 帧，若失败请求真写了帧会被发现。
    ASSERT_TRUE(std::filesystem::remove(*blocked));
    EXPECT_FALSE(shm_.has_any_frame()) << "a failed write must not produce a frame";

    auto retry_resp = invoke_admin("4242");
    ASSERT_NE(retry_resp, nullptr);
    EXPECT_EQ(retry_resp->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(parse_body(retry_resp).at("ok").get<bool>());
    const auto frame = capture_cancel_frame();
    ASSERT_TRUE(frame.found);
    EXPECT_EQ(frame.payload.order_id, 4242);
    EXPECT_STREQ(frame.payload.account_id, "acc_a");
    EXPECT_FALSE(shm_.has_any_frame()) << "the retry must produce exactly one frame";
}

TEST_F(TdCancelOrderControllerTest, TdDomainNotWiredReturns503) {
    prime_ready_account();
    ctrl_ = make_ctrl(/*domain=*/nullptr);

    auto resp = invoke_admin();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k503ServiceUnavailable);
    const auto body = parse_body(resp);
    EXPECT_EQ(body.at("error").get<std::string>(), "td domain unavailable");
    EXPECT_FALSE(body.contains("code"));
    EXPECT_FALSE(shm_.has_any_frame());
}

// ============================================================================
// 预检顺序：与 §2.9.12 一致（admin → 请求校验 → 账户守卫）
// ============================================================================

TEST_F(TdCancelOrderControllerTest, AdminPrecedesValidation) {
    prime_ready_account();

    auto resp = invoke(req_with_raw_body("regular", "{not json"), "abc");

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k403Forbidden);
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdCancelOrderControllerTest, ValidationPrecedesAccountGuard) {
    prime_gateway("dztd_ctp");
    registry_->note_config_frame_received();
    // body 缺 account_id + 账户未登记：应命中 400 而不是 404
    auto resp = invoke(req_with_body("admin", nlohmann::json::object()), "4242");

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
    EXPECT_FALSE(shm_.has_any_frame());
}

}  // namespace
}  // namespace dztrader::webui
