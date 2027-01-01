/**
 * @file td_password_controller_test.cpp
 * @brief 交易账户改密 REST 端点（契约 rest §2.9.18 / 契约 td-account-ops）。
 *
 * 真 handler 直调 + 捕获响应（与 `td_place_order_controller_test` /
 * `td_batch_cancel_controller_test` 同型），真 SHM 通道做帧断言，真账户注册表 + 进程镜像
 * 做预检，真 platform.db 做 admin 判定。
 *
 * 断言 HTTP 语义（200/400/403/404/409/503）、**写出的改密帧 payload 与请求逐字段一致**
 * （含服务端分配的 `request_id`）、预检失败时一帧不写，以及**响应体不回显任何密码值**。
 * 密码只在 SHM 帧内明文（契约安全约束），本文件的失败消息不展开密码值。
 *
 * 写帧失败 503（`{"error":"shm write failed"}`）由 `WriteFailureReturns503WithoutFrame`
 * 覆盖：经 `ReadyShmFixture::block_next_write_page` 占满当前页并阻塞下一页的页文件（确定性
 * 构造，不依赖超大 payload）；写通道不可用的 503 由 `ShmWriterNotWiredReturns503WithoutCode`
 * / `ShmWriterNotReadyReturns503WithoutCode` 覆盖。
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
#include "text_capturing_sink.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <dztrader/core/core_data_type.h>
#include <dztrader/platform/process.h>
#include <dztrader/platform/td_account_ops.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace dztrader::webui {
namespace {

using test::ReadyShmFixture;

/// 记录广播的 WsBroadcaster 假实现（域服务构造需要；本文件不断言 WS）。
class NullBroadcaster : public WsBroadcaster {
public:
    void broadcast(const std::string&, const std::string&, const nlohmann::json&) override {}
};

class TdPasswordControllerTest : public ::testing::Test {
protected:
    /// 测试用旧/新密码（< 12 字节：顺带证明本端点**不套用** WebUI 用户口令的 12 位最小
    /// 长度策略，契约 rest §2.9.18）。
    static constexpr const char* kOldPassword = "old-pass-1";
    static constexpr const char* kNewPassword = "new-pass-1";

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
    std::shared_ptr<TextCapturingSink> log_sink_;
    std::shared_ptr<spdlog::logger> test_logger_;
    std::shared_ptr<spdlog::logger> previous_logger_;

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_td_password_test");
        std::filesystem::create_directories(dir_);
        // 真 platform.db：is_admin 走 ControllerBase → Repository::get_user_by_username
        repo_ = std::make_shared<Repository>(dir_ / "platform.db");
        repo_->create_user("admin", "Administrator", "admin@test.com", "pass", "admin");
        repo_->create_user("regular", "Regular User", "reg@test.com", "pass", "user");

        // 捕获日志文本：断言响应体与日志均不含密码值。
        log_sink_ = std::make_shared<TextCapturingSink>();
        test_logger_ = std::make_shared<spdlog::logger>("td_password_test_sink", log_sink_);
        test_logger_->set_level(spdlog::level::trace);
        previous_logger_ = spdlog::default_logger();
        spdlog::set_default_logger(test_logger_);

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
        spdlog::set_default_logger(previous_logger_);
        test_logger_.reset();
        log_sink_.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    /// 用指定依赖重建 Ctrl（替换 domain / writer 的用例用）。
    std::shared_ptr<TdCtrl> make_ctrl(std::shared_ptr<TdDomainService> domain,
                                      std::shared_ptr<ShmWriter> writer) {
        return std::make_shared<TdCtrl>(repo_, std::move(domain), /*orders=*/nullptr,
                                        /*trades=*/nullptr, /*positions=*/nullptr,
                                        /*trading_accounts=*/nullptr, registry_, process_mirror_,
                                        std::move(writer));
    }

    void rebuild_ctrl() { ctrl_ = make_ctrl(domain_, shm_writer_); }

    void rebuild_ctrl_with_writer(std::shared_ptr<ShmWriter> writer) {
        shm_writer_ = std::move(writer);
        rebuild_ctrl();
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

    /// 合法的登录密码改密请求体（`password_type="U"`：currency_id 缺省即合法）。
    static nlohmann::json valid_body() {
        return nlohmann::json{
            {"password_type", "U"}, {"old_password", kOldPassword}, {"new_password", kNewPassword}};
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

    drogon::HttpResponsePtr invoke(const drogon::HttpRequestPtr& req,
                                   const std::string& account_id = "acc_a") {
        drogon::HttpResponsePtr captured;
        ctrl_->change_password(
            req, [&captured](const drogon::HttpResponsePtr& resp) { captured = resp; }, account_id);
        return captured;
    }

    drogon::HttpResponsePtr invoke_admin(const nlohmann::json& body,
                                         const std::string& account_id = "acc_a") {
        return invoke(req_with_body("admin", body), account_id);
    }

    static nlohmann::json parse_body(const drogon::HttpResponsePtr& resp) {
        return nlohmann::json::parse(resp->getBody());
    }

    static void expect_error(const drogon::HttpResponsePtr& resp,
                             drogon::HttpStatusCode status,
                             const std::string& error,
                             const std::string& code = {}) {
        ASSERT_NE(resp, nullptr);
        EXPECT_EQ(resp->getStatusCode(), status);
        nlohmann::json expected = {{"error", error}};
        if (!code.empty()) {
            expected["code"] = code;
        }
        EXPECT_EQ(parse_body(resp), expected);
    }

    /// 契约 rest §2.9.18：字段非法 → 400 `{"error":"bad request"}`（不带 code）、不写帧，
    /// 且响应体不回显任何密码值。
    void expect_bad_request_without_frame(const drogon::HttpResponsePtr& resp,
                                          const std::string& sensitive) {
        ASSERT_NE(resp, nullptr);
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
        const auto body = parse_body(resp);
        EXPECT_EQ(body, (nlohmann::json{{"error", "bad request"}}));
        EXPECT_FALSE(body.contains("code")) << "400 is not a machine-discriminated code";
        if (!sensitive.empty()) {
            EXPECT_EQ(resp->getBody().find(sensitive), std::string::npos)
                << "the error response must not echo password values";
        }
        EXPECT_FALSE(shm_.has_any_frame()) << "a rejected request must not write a frame";
    }

    /// 从真通道读下一帧 `TD_PASSWORD_UPDATE_REQ` 并解码 payload（JSON ext 帧，无 instance_id）。
    struct CapturedRequest {
        bool found = false;
        std::size_t frame_size = 0;
        uint32_t payload_size = 0;
        platform::PasswordUpdateReq payload{};
    };
    CapturedRequest capture_request_frame() {
        CapturedRequest out;
        while (const auto* raw = shm_.reader->next_frame()) {
            const shm::FrameView view(raw);
            if (view.type() != dztrader::FRAME_TD_PASSWORD_UPDATE_REQ) {
                continue;
            }
            const auto* begin = reinterpret_cast<const char*>(view.ext_payload());
            out.payload = nlohmann::json::parse(begin, begin + view.ext_payload_size())
                              .get<platform::PasswordUpdateReq>();
            out.frame_size = view.frame_size();
            out.payload_size = view.ext_payload_size();
            out.found = true;
            break;
        }
        return out;
    }

    /// 断言一条成功响应与对应改密帧的公共部分，返回响应里的 request_id。
    int32_t expect_dispatched(const drogon::HttpResponsePtr& resp,
                              const CapturedRequest& frame,
                              const std::string& expected_type,
                              const std::string& expected_currency) {
        EXPECT_NE(resp, nullptr);
        if (resp == nullptr) {
            return 0;
        }
        EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
        const auto body = parse_body(resp);
        EXPECT_EQ(body.size(), 2U);
        EXPECT_TRUE(body.at("ok").get<bool>());
        if (!body.contains("request_id")) {
            ADD_FAILURE() << "response is missing request_id";
            return 0;
        }
        const int32_t request_id = body.at("request_id").get<int32_t>();
        EXPECT_GT(request_id, 0);
        // 响应体不得回显任何密码值。
        EXPECT_EQ(resp->getBody().find(kOldPassword), std::string::npos);
        EXPECT_EQ(resp->getBody().find(kNewPassword), std::string::npos);

        if (!frame.found) {
            ADD_FAILURE() << "no password update frame was captured";
            return 0;
        }
        // 无 instance_id 的 JSON ext 帧：8B dztrader::ExtFrameHeader（与定向帧的 72B 头区分）。
        EXPECT_EQ(frame.frame_size, sizeof(dztrader::FrameHeader) +
                                        sizeof(dztrader::ExtFrameHeader) +
                                        static_cast<std::size_t>((frame.payload_size + 7u) & ~7u));
        EXPECT_EQ(frame.payload.account_id, "acc_a");
        EXPECT_EQ(frame.payload.password_type, expected_type);
        EXPECT_EQ(frame.payload.currency_id, expected_currency);
        EXPECT_EQ(frame.payload.request_id, request_id);
        // 密码断言用 bool 比较，失败消息不展开密码值（SHM 内明文是契约允许的）。
        EXPECT_TRUE(frame.payload.old_password == kOldPassword);
        EXPECT_TRUE(frame.payload.new_password == kNewPassword);
        return request_id;
    }
};

// ============================================================================
// 预检 1：仅 admin
// ============================================================================

TEST_F(TdPasswordControllerTest, RegularUserIsForbidden) {
    prime_ready_account();
    auto resp = invoke(req_with_body("regular", valid_body()));

    expect_error(resp, drogon::k403Forbidden, "admin required", "admin_required");
    EXPECT_EQ(resp->getBody().find(kOldPassword), std::string::npos);
    EXPECT_EQ(resp->getBody().find(kNewPassword), std::string::npos);
    EXPECT_FALSE(shm_.has_any_frame()) << "a rejected request must not write a frame";
}

TEST_F(TdPasswordControllerTest, NonAdminWithInvalidBodyIsForbiddenBeforeBodyValidation) {
    // 预检顺序：admin 先于请求体校验（403 而非 400）。
    prime_ready_account();
    auto resp = invoke(req_with_raw_body("regular", "{not json"));

    expect_error(resp, drogon::k403Forbidden, "admin required", "admin_required");
    EXPECT_FALSE(shm_.has_any_frame());
}

// ============================================================================
// 预检 2：请求体（400 bad request，不带 code，不写帧，不回显密码）
// ============================================================================

TEST_F(TdPasswordControllerTest, InvalidJsonBodyIsBadRequest) {
    prime_ready_account();
    auto resp = invoke(req_with_raw_body("admin", "{not json"));

    expect_bad_request_without_frame(resp, "");
}

TEST_F(TdPasswordControllerTest, NonObjectBodyIsBadRequest) {
    prime_ready_account();
    const std::vector<nlohmann::json> bodies = {
        nlohmann::json::array({"acc_a"}),
        nlohmann::json(nullptr),
        nlohmann::json("text"),
        nlohmann::json(5),
    };
    for (const auto& body : bodies) {
        auto resp = invoke_admin(body);
        expect_bad_request_without_frame(resp, "");
    }
}

TEST_F(TdPasswordControllerTest, InvalidBodyFieldsReturnBadRequestWithoutCodeAndWithoutFrame) {
    prime_ready_account();
    const std::string secret = "topsecret-new-pass";
    struct Case {
        const char* name;
        nlohmann::json body;
        std::string sensitive;
    };
    const std::string overlong(41, 'x');
    const std::vector<Case> cases = {
        {"missing password_type", {{"old_password", "old"}, {"new_password", secret}}, secret},
        {"non-string password_type",
         {{"password_type", 1}, {"old_password", "old"}, {"new_password", secret}},
         secret},
        {"invalid password_type",
         {{"password_type", "u"}, {"old_password", "old"}, {"new_password", secret}},
         secret},
        {"unknown password_type",
         {{"password_type", "X"}, {"old_password", "old"}, {"new_password", secret}},
         secret},
        {"missing old_password", {{"password_type", "U"}, {"new_password", secret}}, secret},
        {"missing new_password", {{"password_type", "U"}, {"old_password", secret}}, secret},
        {"empty old_password",
         {{"password_type", "U"}, {"old_password", ""}, {"new_password", secret}},
         secret},
        {"empty new_password",
         {{"password_type", "U"}, {"old_password", secret}, {"new_password", ""}},
         secret},
        {"non-string old_password",
         {{"password_type", "U"}, {"old_password", 123}, {"new_password", secret}},
         secret},
        {"non-string new_password",
         {{"password_type", "U"}, {"old_password", secret}, {"new_password", 123}},
         secret},
        {"overlong old_password (41 bytes)",
         {{"password_type", "U"}, {"old_password", overlong}, {"new_password", secret}},
         overlong},
        {"overlong new_password (41 bytes)",
         {{"password_type", "U"}, {"old_password", secret}, {"new_password", overlong}},
         overlong},
        {"A missing currency_id",
         {{"password_type", "A"}, {"old_password", "old"}, {"new_password", secret}},
         secret},
        {"A empty currency_id",
         {{"password_type", "A"},
          {"old_password", "old"},
          {"new_password", secret},
          {"currency_id", ""}},
         secret},
        {"A non-string currency_id",
         {{"password_type", "A"},
          {"old_password", "old"},
          {"new_password", secret},
          {"currency_id", 123}},
         secret},
        {"A null currency_id",
         {{"password_type", "A"},
          {"old_password", "old"},
          {"new_password", secret},
          {"currency_id", nullptr}},
         secret},
        {"A overlong currency_id (4 bytes)",
         {{"password_type", "A"},
          {"old_password", "old"},
          {"new_password", secret},
          {"currency_id", "CNYY"}},
         secret},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.name);
        auto resp = invoke_admin(c.body);
        expect_bad_request_without_frame(resp, c.sensitive);
    }
}

TEST_F(TdPasswordControllerTest, InvalidBodyIsValidatedBeforeDomainAndAccountGuard) {
    // 预检顺序：请求体先于装配与账户在线守卫（domain 未装配也是 400 而非 503）。
    ctrl_ = make_ctrl(/*domain=*/nullptr, shm_writer_);
    auto resp = invoke_admin(nlohmann::json{{"password_type", "U"}});

    expect_bad_request_without_frame(resp, "");
}

// ============================================================================
// 成功路径：200 + request_id + 帧 payload 与请求逐字段一致
// ============================================================================

TEST_F(TdPasswordControllerTest, AdminLoginPasswordDispatchesFrameWithServerRequestId) {
    // 账户在线（trading_paused 不参与判定：controller 不查暂停状态，正常在线账户即可）。
    prime_ready_account();
    auto body = valid_body();
    // body 里的 account_id / request_id / 未知字段一律不参与：account_id 以路径为准，
    // request_id 由服务端分配，未知字段忽略（契约 rest §2.9.18）。
    body["account_id"] = "ignored-account";
    body["request_id"] = 999999;
    body["unknown_field"] = "ignored";

    auto resp = invoke_admin(body, "acc_a");
    const auto frame = capture_request_frame();

    const int32_t request_id = expect_dispatched(resp, frame, "U", "");
    EXPECT_NE(request_id, 999999);
}

TEST_F(TdPasswordControllerTest, TwoRequestsGetDistinctPositiveRequestIds) {
    prime_ready_account();

    auto first = invoke_admin(valid_body());
    const auto first_frame = capture_request_frame();
    const int32_t first_id = expect_dispatched(first, first_frame, "U", "");

    auto second = invoke_admin(valid_body());
    const auto second_frame = capture_request_frame();
    const int32_t second_id = expect_dispatched(second, second_frame, "U", "");

    EXPECT_GT(first_id, 0);
    EXPECT_GT(second_id, 0);
    EXPECT_NE(first_id, second_id);
    EXPECT_EQ(first_frame.payload.request_id, first_id);
    EXPECT_EQ(second_frame.payload.request_id, second_id);
}

TEST_F(TdPasswordControllerTest, LoginPasswordIgnoresCurrencyId) {
    // `password_type="U"` 时 currency_id 一律忽略（不校验类型/长度），帧内恒为空串。
    prime_ready_account();

    auto with_currency = valid_body();
    with_currency["currency_id"] = "CNY";
    auto resp1 = invoke_admin(with_currency);
    const auto frame1 = capture_request_frame();
    expect_dispatched(resp1, frame1, "U", "");

    auto with_non_string_currency = valid_body();
    with_non_string_currency["currency_id"] = 123;
    auto resp2 = invoke_admin(with_non_string_currency);
    const auto frame2 = capture_request_frame();
    expect_dispatched(resp2, frame2, "U", "");
}

TEST_F(TdPasswordControllerTest, AdminTradingPasswordDispatchesFrameWithCurrency) {
    prime_ready_account();
    auto body = valid_body();
    body["password_type"] = "A";
    body["currency_id"] = "CNY";

    auto resp = invoke_admin(body);
    const auto frame = capture_request_frame();

    expect_dispatched(resp, frame, "A", "CNY");
}

TEST_F(TdPasswordControllerTest, PasswordsAtMaxBoundaryOfFortyBytesAreAccepted) {
    // 容量边界：40 字节可接受（41 字节由字段用例拒绝）；且 40 字节不触发 WebUI 的
    // 12 位最小长度策略以外的任何口径（本端点根本没有最小长度策略）。
    prime_ready_account();
    const std::string old_password(40, 'o');
    const std::string new_password(40, 'n');
    auto body = valid_body();
    body["old_password"] = old_password;
    body["new_password"] = new_password;

    auto resp = invoke_admin(body);
    const auto frame = capture_request_frame();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const int32_t request_id = parse_body(resp).at("request_id").get<int32_t>();
    ASSERT_TRUE(frame.found);
    EXPECT_EQ(frame.payload.request_id, request_id);
    EXPECT_EQ(frame.payload.old_password.size(), 40U);
    EXPECT_EQ(frame.payload.new_password.size(), 40U);
    EXPECT_TRUE(frame.payload.old_password == old_password);
    EXPECT_TRUE(frame.payload.new_password == new_password);
}

// ============================================================================
// 预检 3–5：装配 / 账户在线守卫 / 写通道（失败不写帧）
// ============================================================================

TEST_F(TdPasswordControllerTest, RegistryUnavailableReturns503WithoutCodeWithoutFrame) {
    // 注册表未收到任何配置帧（available=false）→ 503，不误判 404/409。
    prime_gateway("dztd_ctp");
    auto resp = invoke_admin(valid_body());

    expect_error(resp, drogon::k503ServiceUnavailable, "account registry unavailable");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdPasswordControllerTest, UnknownAccountReturns404AccountNotFound) {
    prime_gateway("dztd_ctp");
    // 注册表可用但不含该账户 → 404 account_not_found（不是注册表降级 503）。
    registry_->note_config_frame_received();
    auto resp = invoke_admin(valid_body());

    expect_error(resp, drogon::k404NotFound, "account not found", "account_not_found");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdPasswordControllerTest, GatewayNotRunningReturns409GatewayNotRunning) {
    // 注册表能解析出网关，但进程镜像里没有它的 Running 状态。
    seed_account("dztd_ctp", "acc_a");
    mark_ready("acc_a");
    auto resp = invoke_admin(valid_body());

    expect_error(resp, drogon::k409Conflict, "td gateway not running", "gateway_not_running");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdPasswordControllerTest, OfflineAccountReturns409AccountOffline) {
    // 注册表有账户、网关 Running，但账户未 Ready（契约 rest §2.9.18 预检 4）。
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    auto resp = invoke_admin(valid_body());

    expect_error(resp, drogon::k409Conflict, "account offline", "account_offline");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdPasswordControllerTest, DomainNotWiredReturns503WithoutCode) {
    prime_ready_account();
    ctrl_ = make_ctrl(/*domain=*/nullptr, shm_writer_);
    auto resp = invoke_admin(valid_body());

    expect_error(resp, drogon::k503ServiceUnavailable, "td domain unavailable");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdPasswordControllerTest, ShmWriterNotWiredReturns503WithoutCode) {
    prime_ready_account();
    rebuild_ctrl_with_writer(/*writer=*/nullptr);
    auto resp = invoke_admin(valid_body());

    expect_error(resp, drogon::k503ServiceUnavailable, "shm writer not available");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdPasswordControllerTest, ShmWriterNotReadyReturns503WithoutCode) {
    // writer 已装配但底层 MultiWriter 为空（is_ready()==false）→ 写通道不可用。
    prime_ready_account();
    rebuild_ctrl_with_writer(std::make_shared<ShmWriter>(std::shared_ptr<shm::MultiWriter>()));
    auto resp = invoke_admin(valid_body());

    expect_error(resp, drogon::k503ServiceUnavailable, "shm writer not available");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdPasswordControllerTest, WriteFailureReturns503WithoutFrame) {
    // 确定性写帧失败：占满当前页 + 阻塞下一页（见 ready_shm_fixture.h）。
    prime_ready_account();
    auto blocked = shm_.block_next_write_page();
    ASSERT_TRUE(blocked.has_value());
    const uint64_t blocked_pos = shm_.writer->write_position();

    auto failed_resp = invoke_admin(valid_body());

    expect_error(failed_resp, drogon::k503ServiceUnavailable, "shm write failed");
    EXPECT_EQ(failed_resp->getBody().find(kOldPassword), std::string::npos);
    EXPECT_EQ(failed_resp->getBody().find(kNewPassword), std::string::npos);
    ASSERT_FALSE(log_sink_->lines.empty());
    for (const auto& line : log_sink_->lines) {
        EXPECT_EQ(line.find(kOldPassword), std::string::npos);
        EXPECT_EQ(line.find(kNewPassword), std::string::npos);
    }
    EXPECT_EQ(shm_.writer->write_position(), blocked_pos);

    // 解除阻塞：reader 会跳过 fill 帧，若失败请求真写了帧会被发现。
    ASSERT_TRUE(std::filesystem::remove(*blocked));
    EXPECT_FALSE(shm_.has_any_frame()) << "a failed write must not produce a frame";

    auto retry_resp = invoke_admin(valid_body());
    const auto frame = capture_request_frame();
    expect_dispatched(retry_resp, frame, "U", "");
    EXPECT_FALSE(shm_.has_any_frame()) << "the retry must produce exactly one frame";
}

}  // namespace
}  // namespace dztrader::webui
