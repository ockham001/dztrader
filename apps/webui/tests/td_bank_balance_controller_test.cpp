/**
 * @file td_bank_balance_controller_test.cpp
 * @brief 交易账户银行余额查询 REST 端点（契约 rest §2.9.21 / 契约 td-account-ops）。
 *
 * 真 handler 直调 + 捕获响应（与 `td_transfer_controller_test` 同型），真 SHM 通道做帧
 * 断言，真账户注册表 + 进程镜像做预检，真 platform.db 做 admin 判定。
 *
 * 断言 HTTP 语义（200/400/403/404/409/503）、**写出的查询帧 payload 与请求逐字段一致**
 * （含服务端分配的 `request_id` 与缺省 `currency_id`/`cust_type`）、预检失败时一帧不写、
 * 每账户单在途（409 `bank_balance_busy`）、RSP/10 秒超时/写帧失败后在途释放，以及
 * **响应体与日志不回显任何密码值**。密码只在 SHM 帧内明文（契约安全约束），本文件的失败
 * 消息不展开密码值。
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
#include <dztrader/platform/process.h>
#include <dztrader/platform/td_account_ops.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_view.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <spdlog/sinks/base_sink.h>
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

/// 捕获全部日志文本的测试 sink：用于断言日志不回显密码值/整 body。
class TextCapturingSink : public spdlog::sinks::base_sink<std::mutex> {
public:
    std::vector<std::string> lines;

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        lines.emplace_back(msg.payload.data(), msg.payload.size());
    }
    void flush_() override {}
};

class TdBankBalanceControllerTest : public ::testing::Test {
protected:
    /// 测试用银行密码 / 期货资金密码（敏感值，绝不落日志/响应）。
    static constexpr const char* kBankPassword = "bank-secret-1";
    static constexpr const char* kFuturePassword = "future-secret-1";

    /// 假超时调度器：记录 (延迟, 回调)，由用例手动触发（不启动真定时器）。
    struct ScheduledTimeout {
        int delay_ms = 0;
        std::function<void()> on_timeout;
    };
    std::vector<ScheduledTimeout> scheduled_;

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
        dir_ = dztrader::test::unique_temp_dir("dz_webui_td_bank_balance_test");
        std::filesystem::create_directories(dir_);
        // 真 platform.db：is_admin 走 ControllerBase → Repository::get_user_by_username
        repo_ = std::make_shared<Repository>(dir_ / "platform.db");
        repo_->create_user("admin", "Administrator", "admin@test.com", "pass", "admin");
        repo_->create_user("regular", "Regular User", "reg@test.com", "pass", "user");

        // 捕获日志文本：断言响应体与日志均不含密码值/整 body。
        log_sink_ = std::make_shared<TextCapturingSink>();
        test_logger_ = std::make_shared<spdlog::logger>("td_bank_balance_test_sink", log_sink_);
        test_logger_->set_level(spdlog::level::trace);
        previous_logger_ = spdlog::default_logger();
        spdlog::set_default_logger(test_logger_);

        domain_ = std::make_shared<TdDomainService>(router_, ws_, notifier_);
        domain_->set_bank_balance_timeout_scheduler(
            [this](int delay_ms, std::function<void()> on_timeout) {
                scheduled_.push_back({.delay_ms = delay_ms, .on_timeout = std::move(on_timeout)});
            });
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

    /// 合法的银行余额查询请求体（`currency_id` / `cust_type` 缺省即合法）。
    static nlohmann::json valid_body() {
        return nlohmann::json{
            {"bank_id", "001"},
            {"bank_account", "6222020200112233"},
            {"bank_password", kBankPassword},
            {"future_password", kFuturePassword},
        };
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
        ctrl_->bank_balance(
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

    /// 契约 rest §2.9.21：字段非法 → 400 `{"error":"bad request"}`（不带 code）、不写帧，
    /// 且响应体与日志不回显任何密码值。
    void expect_bad_request_without_frame(const drogon::HttpResponsePtr& resp,
                                          const std::string& sensitive) {
        ASSERT_NE(resp, nullptr);
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
        const auto body = parse_body(resp);
        EXPECT_EQ(body, (nlohmann::json{{"error", "bad request"}}));
        EXPECT_FALSE(body.contains("code")) << "400 is not a machine-discriminated code";
        const std::vector<std::string> secrets = {kBankPassword, kFuturePassword, sensitive};
        for (const auto& secret : secrets) {
            if (secret.empty()) {
                continue;
            }
            EXPECT_EQ(resp->getBody().find(secret), std::string::npos)
                << "the error response must not echo password values";
            for (const auto& line : log_sink_->lines) {
                EXPECT_EQ(line.find(secret), std::string::npos)
                    << "logs must not contain password values";
            }
        }
        EXPECT_FALSE(shm_.has_any_frame()) << "a rejected request must not write a frame";
    }

    /// 从真通道读下一帧 `TD_BANK_BALANCE_REQ` 并解码 payload（JSON ext 帧，无 instance_id）。
    struct CapturedRequest {
        bool found = false;
        std::size_t frame_size = 0;
        uint32_t payload_size = 0;
        nlohmann::json payload = nlohmann::json::object();
    };
    CapturedRequest capture_request_frame() {
        CapturedRequest out;
        while (const auto* raw = shm_.reader->next_frame()) {
            const shm::FrameView view(raw);
            if (view.type() != DZ_FRAME_TD_BANK_BALANCE_REQ) {
                continue;
            }
            const auto* begin = reinterpret_cast<const char*>(view.ext_payload());
            out.payload = nlohmann::json::parse(begin, begin + view.ext_payload_size());
            out.frame_size = view.frame_size();
            out.payload_size = view.ext_payload_size();
            out.found = true;
            break;
        }
        return out;
    }

    /// 断言一条成功响应与对应查询帧的公共部分，返回响应里的 request_id。
    int32_t expect_dispatched(const drogon::HttpResponsePtr& resp, const CapturedRequest& frame) {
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
        EXPECT_EQ(resp->getBody().find(kBankPassword), std::string::npos);
        EXPECT_EQ(resp->getBody().find(kFuturePassword), std::string::npos);

        if (!frame.found) {
            ADD_FAILURE() << "no bank balance frame was captured";
            return 0;
        }
        // 无 instance_id 的 JSON ext 帧：8B DzExtFrameHeader（与定向帧的 72B 头区分）。
        EXPECT_EQ(frame.frame_size, sizeof(DzFrameHeader) + sizeof(DzExtFrameHeader) +
                                        static_cast<std::size_t>((frame.payload_size + 7u) & ~7u));
        EXPECT_EQ(frame.payload.value("account_id", ""), "acc_a");
        EXPECT_EQ(frame.payload.value("request_id", 0), request_id);
        EXPECT_EQ(frame.payload.size(), 8U);
        EXPECT_FALSE(frame.payload.contains("trade_code"));
        EXPECT_FALSE(frame.payload.contains("trade_amount"));
        EXPECT_FALSE(frame.payload.contains("direction"));
        EXPECT_FALSE(frame.payload.contains("amount"));
        EXPECT_FALSE(frame.payload.contains("bank_balance"));
        return request_id;
    }
};

// ============================================================================
// 预检 1：仅 admin
// ============================================================================

TEST_F(TdBankBalanceControllerTest, RegularUserIsForbidden) {
    prime_ready_account();
    auto resp = invoke(req_with_body("regular", valid_body()));

    expect_error(resp, drogon::k403Forbidden, "admin required", "admin_required");
    EXPECT_EQ(resp->getBody().find(kBankPassword), std::string::npos);
    EXPECT_EQ(resp->getBody().find(kFuturePassword), std::string::npos);
    for (const auto& line : log_sink_->lines) {
        EXPECT_EQ(line.find(kBankPassword), std::string::npos);
        EXPECT_EQ(line.find(kFuturePassword), std::string::npos);
    }
    EXPECT_FALSE(shm_.has_any_frame()) << "a rejected request must not write a frame";
}

TEST_F(TdBankBalanceControllerTest, NonAdminWithInvalidBodyIsForbiddenBeforeBodyValidation) {
    // 预检顺序：admin 先于请求体校验（403 而非 400）。
    prime_ready_account();
    auto resp = invoke(req_with_raw_body("regular", "{not json"));

    expect_error(resp, drogon::k403Forbidden, "admin required", "admin_required");
    EXPECT_FALSE(shm_.has_any_frame());
}

// ============================================================================
// 预检 2：请求体（400 bad request，不带 code，不写帧，不回显密码）
// ============================================================================

TEST_F(TdBankBalanceControllerTest, InvalidJsonBodyIsBadRequest) {
    prime_ready_account();
    auto resp = invoke(req_with_raw_body("admin", "{not json"));

    expect_bad_request_without_frame(resp, "");
}

TEST_F(TdBankBalanceControllerTest, NonObjectBodyIsBadRequest) {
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

TEST_F(TdBankBalanceControllerTest, InvalidBodyFieldsReturnBadRequestWithoutCodeAndWithoutFrame) {
    prime_ready_account();
    struct Case {
        const char* name;
        nlohmann::json body;
        std::string sensitive;
    };
    const std::string overlong(41, 'x');
    auto with = [](const char* key, nlohmann::json value) {
        auto body = valid_body();
        body[key] = std::move(value);
        return body;
    };
    auto without = [](const char* key) {
        auto body = valid_body();
        body.erase(key);
        return body;
    };
    const std::vector<Case> cases = {
        // bank_id：非空且 ≤ 3 字节
        {"missing bank_id", without("bank_id"), kBankPassword},
        {"empty bank_id", with("bank_id", ""), kBankPassword},
        {"non-string bank_id", with("bank_id", 123), kBankPassword},
        {"null bank_id", with("bank_id", nullptr), kBankPassword},
        {"overlong bank_id (4 bytes)", with("bank_id", "1234"), kBankPassword},
        // bank_account：非空且 ≤ 40 字节
        {"missing bank_account", without("bank_account"), kBankPassword},
        {"empty bank_account", with("bank_account", ""), kBankPassword},
        {"non-string bank_account", with("bank_account", 123), kBankPassword},
        {"overlong bank_account (41 bytes)", with("bank_account", overlong), kBankPassword},
        // bank_password：非空且 ≤ 40 字节
        {"missing bank_password", without("bank_password"), kBankPassword},
        {"empty bank_password", with("bank_password", ""), kBankPassword},
        {"non-string bank_password", with("bank_password", 123), kBankPassword},
        {"overlong bank_password (41 bytes)", with("bank_password", overlong), overlong},
        // future_password：非空且 ≤ 40 字节
        {"missing future_password", without("future_password"), kFuturePassword},
        {"empty future_password", with("future_password", ""), kFuturePassword},
        {"non-string future_password", with("future_password", 123), kFuturePassword},
        {"overlong future_password (41 bytes)", with("future_password", overlong), overlong},
        // currency_id：给出时非空 string 且 ≤ 3 字节
        {"empty currency_id", with("currency_id", ""), kBankPassword},
        {"non-string currency_id", with("currency_id", 123), kBankPassword},
        {"null currency_id", with("currency_id", nullptr), kBankPassword},
        {"overlong currency_id (4 bytes)", with("currency_id", "CNYY"), kBankPassword},
        // cust_type：JSON 整数，仅 0/1
        {"out-of-range cust_type", with("cust_type", 2), kBankPassword},
        {"negative cust_type", with("cust_type", -1), kBankPassword},
        {"float cust_type", with("cust_type", 1.5), kBankPassword},
        {"string cust_type", with("cust_type", "0"), kBankPassword},
        {"bool cust_type", with("cust_type", true), kBankPassword},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.name);
        auto resp = invoke_admin(c.body);
        expect_bad_request_without_frame(resp, c.sensitive);
    }
}

TEST_F(TdBankBalanceControllerTest, InvalidBodyIsValidatedBeforeDomainAndAccountGuard) {
    // 预检顺序：请求体先于装配与账户在线守卫（domain 未装配也是 400 而非 503）。
    ctrl_ = make_ctrl(/*domain=*/nullptr, shm_writer_);
    auto resp = invoke_admin(nlohmann::json{{"bank_id", "001"}});

    expect_bad_request_without_frame(resp, "");
}

// ============================================================================
// 成功路径：200 + request_id + 帧 payload 与请求逐字段一致
// ============================================================================

TEST_F(TdBankBalanceControllerTest, SuccessDispatchesFrameWithServerRequestIdAndDefaults) {
    prime_ready_account();
    auto body = valid_body();
    // body 里的 account_id / request_id / 金额 / 方向 / 未知字段一律不参与：account_id 以路径
    // 为准，request_id 由服务端分配，未知字段忽略（契约 rest §2.9.21）。
    body["account_id"] = "ignored-account";
    body["request_id"] = 999999;
    body["amount"] = 1000.0;
    body["direction"] = "in";
    body["unknown_field"] = "ignored";

    auto resp = invoke_admin(body, "acc_a");
    const auto frame = capture_request_frame();

    const int32_t request_id = expect_dispatched(resp, frame);
    EXPECT_NE(request_id, 999999);
    EXPECT_EQ(frame.payload.value("account_id", ""), "acc_a");
    EXPECT_EQ(frame.payload.value("bank_id", ""), "001");
    EXPECT_EQ(frame.payload.value("bank_account", ""), "6222020200112233");
    EXPECT_TRUE(frame.payload.value("bank_password", "") == kBankPassword);
    EXPECT_TRUE(frame.payload.value("future_password", "") == kFuturePassword);
    // 缺省值：currency_id = "CNY"、cust_type = 0。
    EXPECT_EQ(frame.payload.value("currency_id", ""), "CNY");
    EXPECT_EQ(frame.payload.value("cust_type", -1), 0);
    EXPECT_EQ(scheduled_.size(), 1U);
    EXPECT_EQ(scheduled_[0].delay_ms, 10000);
    // 在途已登记（request_id 与响应一致）。
    ASSERT_TRUE(domain_->bank_balance_pending_request_id("acc_a").has_value());
    EXPECT_EQ(*domain_->bank_balance_pending_request_id("acc_a"), request_id);
    // 日志只记非敏感字段，不含密码值。
    for (const auto& line : log_sink_->lines) {
        EXPECT_EQ(line.find(kBankPassword), std::string::npos);
        EXPECT_EQ(line.find(kFuturePassword), std::string::npos);
    }
}

TEST_F(TdBankBalanceControllerTest, ExplicitCurrencyAndCustTypeAreForwarded) {
    prime_ready_account();
    auto body = valid_body();
    body["currency_id"] = "USD";
    body["cust_type"] = 1;

    auto resp = invoke_admin(body);
    const auto frame = capture_request_frame();

    expect_dispatched(resp, frame);
    EXPECT_EQ(frame.payload.value("currency_id", ""), "USD");
    EXPECT_EQ(frame.payload.value("cust_type", -1), 1);
}

TEST_F(TdBankBalanceControllerTest, BoundaryLengthsAreAccepted) {
    // 容量边界：bank_id 3 字节、账号与两个密码各 40 字节、币种 3 字节可接受；超长由字段
    // 用例拒绝。
    prime_ready_account();
    const std::string bank_id(3, 'b');
    const std::string bank_account(40, 'a');
    const std::string bank_password(40, 'p');
    const std::string future_password(40, 'f');
    auto body = valid_body();
    body["bank_id"] = bank_id;
    body["bank_account"] = bank_account;
    body["bank_password"] = bank_password;
    body["future_password"] = future_password;
    body["currency_id"] = "CNY";

    auto resp = invoke_admin(body);
    const auto frame = capture_request_frame();

    ASSERT_NE(resp, nullptr);
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    const int32_t request_id = parse_body(resp).at("request_id").get<int32_t>();
    ASSERT_TRUE(frame.found);
    EXPECT_EQ(frame.payload.value("request_id", 0), request_id);
    EXPECT_EQ(frame.payload.value("bank_id", "").size(), 3U);
    EXPECT_EQ(frame.payload.value("bank_account", "").size(), 40U);
    EXPECT_TRUE(frame.payload.value("bank_password", "") == bank_password);
    EXPECT_TRUE(frame.payload.value("future_password", "") == future_password);
    for (const auto& line : log_sink_->lines) {
        EXPECT_EQ(line.find(bank_password), std::string::npos);
        EXPECT_EQ(line.find(future_password), std::string::npos);
    }
}

// ============================================================================
// 预检 3–4：装配 / 账户在线守卫 / 写通道（失败不写帧）
// ============================================================================

TEST_F(TdBankBalanceControllerTest, RegistryUnavailableReturns503WithoutCodeWithoutFrame) {
    // 注册表未收到任何配置帧（available=false）→ 503，不误判 404/409。
    prime_gateway("dztd_ctp");
    auto resp = invoke_admin(valid_body());

    expect_error(resp, drogon::k503ServiceUnavailable, "account registry unavailable");
    EXPECT_FALSE(shm_.has_any_frame());
    EXPECT_EQ(domain_->bank_balance_pending_count(), 0U);
}

TEST_F(TdBankBalanceControllerTest, UnknownAccountReturns404AccountNotFound) {
    prime_gateway("dztd_ctp");
    // 注册表可用但不含该账户 → 404 account_not_found（不是注册表降级 503）。
    registry_->note_config_frame_received();
    auto resp = invoke_admin(valid_body());

    expect_error(resp, drogon::k404NotFound, "account not found", "account_not_found");
    EXPECT_FALSE(shm_.has_any_frame());
    EXPECT_EQ(domain_->bank_balance_pending_count(), 0U);
}

TEST_F(TdBankBalanceControllerTest, GatewayNotRunningReturns409GatewayNotRunning) {
    // 注册表能解析出网关，但进程镜像里没有它的 Running 状态。
    seed_account("dztd_ctp", "acc_a");
    mark_ready("acc_a");
    auto resp = invoke_admin(valid_body());

    expect_error(resp, drogon::k409Conflict, "td gateway not running", "gateway_not_running");
    EXPECT_FALSE(shm_.has_any_frame());
    EXPECT_EQ(domain_->bank_balance_pending_count(), 0U);
}

TEST_F(TdBankBalanceControllerTest, OfflineAccountReturns409AccountOffline) {
    // 注册表有账户、网关 Running，但账户未 Ready（契约 rest §2.9.21 预检 4）。
    prime_gateway("dztd_ctp");
    seed_account("dztd_ctp", "acc_a");
    auto resp = invoke_admin(valid_body());

    expect_error(resp, drogon::k409Conflict, "account offline", "account_offline");
    EXPECT_FALSE(shm_.has_any_frame());
    EXPECT_EQ(domain_->bank_balance_pending_count(), 0U);
}

TEST_F(TdBankBalanceControllerTest, DomainNotWiredReturns503WithoutCode) {
    prime_ready_account();
    ctrl_ = make_ctrl(/*domain=*/nullptr, shm_writer_);
    auto resp = invoke_admin(valid_body());

    expect_error(resp, drogon::k503ServiceUnavailable, "td domain unavailable");
    EXPECT_FALSE(shm_.has_any_frame());
}

TEST_F(TdBankBalanceControllerTest, ShmWriterNotWiredReturns503WithoutCode) {
    prime_ready_account();
    rebuild_ctrl_with_writer(/*writer=*/nullptr);
    auto resp = invoke_admin(valid_body());

    expect_error(resp, drogon::k503ServiceUnavailable, "shm writer not available");
    EXPECT_FALSE(shm_.has_any_frame());
    EXPECT_EQ(domain_->bank_balance_pending_count(), 0U);
}

TEST_F(TdBankBalanceControllerTest, ShmWriterNotReadyReturns503WithoutCode) {
    // writer 已装配但底层 MultiWriter 为空（is_ready()==false）→ 写通道不可用。
    prime_ready_account();
    rebuild_ctrl_with_writer(std::make_shared<ShmWriter>(std::shared_ptr<shm::MultiWriter>()));
    auto resp = invoke_admin(valid_body());

    expect_error(resp, drogon::k503ServiceUnavailable, "shm writer not available");
    EXPECT_FALSE(shm_.has_any_frame());
    EXPECT_EQ(domain_->bank_balance_pending_count(), 0U);
}

// ============================================================================
// 每账户单在途：409 bank_balance_busy / RSP 与超时释放 / 写帧失败释放
// ============================================================================

TEST_F(TdBankBalanceControllerTest, ConcurrentSecondQueryReturns409BusyWithoutFrame) {
    prime_ready_account();
    auto first_resp = invoke_admin(valid_body());
    const auto first_frame = capture_request_frame();
    const int32_t first_id = expect_dispatched(first_resp, first_frame);
    ASSERT_GT(first_id, 0);

    // 同账户第二笔并发：409 bank_balance_busy，不写帧，不覆盖在途。
    auto second_resp = invoke_admin(valid_body());
    expect_error(second_resp, drogon::k409Conflict, "bank balance query in progress",
                 "bank_balance_busy");
    EXPECT_EQ(second_resp->getBody().find(kBankPassword), std::string::npos);
    EXPECT_EQ(second_resp->getBody().find(kFuturePassword), std::string::npos);
    EXPECT_FALSE(capture_request_frame().found) << "a busy rejection must not write a frame";
    ASSERT_TRUE(domain_->bank_balance_pending_request_id("acc_a").has_value());
    EXPECT_EQ(*domain_->bank_balance_pending_request_id("acc_a"), first_id);

    // 不匹配 request_id 的 RSP 不释放该账户在途（仍忙）。
    platform::DzBankBalanceRsp mismatched;
    mismatched.request_id = first_id + 1000;
    mismatched.account_id = "acc_a";
    mismatched.error_id = 1;
    mismatched.error_msg = "unrelated";
    mismatched.time = -1;
    domain_->on_bank_balance_rsp(mismatched);
    auto still_busy = invoke_admin(valid_body());
    expect_error(still_busy, drogon::k409Conflict, "bank balance query in progress",
                 "bank_balance_busy");
    EXPECT_FALSE(capture_request_frame().found);

    // 其它账户的 RSP 不释放该账户在途。
    platform::DzBankBalanceRsp other_account;
    other_account.request_id = 0;
    other_account.account_id = "acc_b";
    other_account.error_id = 1;
    other_account.error_msg = "other";
    other_account.time = -1;
    domain_->on_bank_balance_rsp(other_account);
    ASSERT_TRUE(domain_->bank_balance_pending_request_id("acc_a").has_value());

    // 匹配 request_id 的 RSP 释放在途 → 可再次查询并写帧。
    platform::DzBankBalanceRsp matched;
    matched.request_id = first_id;
    matched.account_id = "acc_a";
    matched.error_id = 0;
    matched.bank_use_amount = 10.0;
    matched.bank_fetch_amount = 20.0;
    matched.time = 120;
    domain_->on_bank_balance_rsp(matched);
    EXPECT_EQ(domain_->bank_balance_pending_count(), 0U);

    auto third_resp = invoke_admin(valid_body());
    const auto third_frame = capture_request_frame();
    const int32_t third_id = expect_dispatched(third_resp, third_frame);
    EXPECT_GT(third_id, first_id);
}

TEST_F(TdBankBalanceControllerTest, RspRequestIdZeroDoesNotReleaseAccountPending) {
    prime_ready_account();
    auto first_resp = invoke_admin(valid_body());
    const auto first_frame = capture_request_frame();
    const int32_t first_id = expect_dispatched(first_resp, first_frame);
    ASSERT_GT(first_id, 0);

    // request_id=0 是 td 无法唯一关联的结果：原样转发但不释放该账户在途占用
    // （否则会提前放开 busy，而 td 侧在途仍保留到 10 秒超时）。
    platform::DzBankBalanceRsp rsp;
    rsp.request_id = 0;
    rsp.account_id = "acc_a";
    rsp.error_id = 1;
    rsp.error_msg = "failed";
    rsp.time = -1;
    domain_->on_bank_balance_rsp(rsp);
    EXPECT_EQ(domain_->bank_balance_pending_count(), 1U);
    ASSERT_TRUE(domain_->bank_balance_pending_request_id("acc_a").has_value());
    EXPECT_EQ(*domain_->bank_balance_pending_request_id("acc_a"), first_id);

    // 在途未释放：第二笔仍被 409 busy 拒绝，不写帧。
    auto busy_resp = invoke_admin(valid_body());
    EXPECT_EQ(busy_resp->getStatusCode(), drogon::k409Conflict);
    const auto busy_body = nlohmann::json::parse(busy_resp->getBody());
    EXPECT_EQ(busy_body["code"], "bank_balance_busy");
    EXPECT_FALSE(capture_request_frame().found);

    // 匹配 request_id 的结果才释放占用；随后可重新查询。
    platform::DzBankBalanceRsp matched;
    matched.request_id = first_id;
    matched.account_id = "acc_a";
    matched.error_id = 0;
    matched.time = 100;
    domain_->on_bank_balance_rsp(matched);
    EXPECT_EQ(domain_->bank_balance_pending_count(), 0U);
    auto second_resp = invoke_admin(valid_body());
    const auto second_frame = capture_request_frame();
    expect_dispatched(second_resp, second_frame);
}

TEST_F(TdBankBalanceControllerTest, TimeoutReleasesBusyAndStaleTimerDoesNotClearNewQuery) {
    prime_ready_account();
    auto first_resp = invoke_admin(valid_body());
    const auto first_frame = capture_request_frame();
    const int32_t first_id = expect_dispatched(first_resp, first_frame);
    ASSERT_EQ(scheduled_.size(), 1U);
    EXPECT_EQ(scheduled_[0].delay_ms, 10000);

    // 10 秒超时清除占用（不写帧、不广播）；随后可重新查询。
    scheduled_[0].on_timeout();
    EXPECT_EQ(domain_->bank_balance_pending_count(), 0U);
    EXPECT_FALSE(capture_request_frame().found);

    auto second_resp = invoke_admin(valid_body());
    const auto second_frame = capture_request_frame();
    const int32_t second_id = expect_dispatched(second_resp, second_frame);
    EXPECT_GT(second_id, first_id);
    ASSERT_EQ(scheduled_.size(), 2U);
    ASSERT_TRUE(domain_->bank_balance_pending_request_id("acc_a").has_value());
    EXPECT_EQ(*domain_->bank_balance_pending_request_id("acc_a"), second_id);

    // 旧定时器再次触发不得误清新请求（代数守卫）。
    scheduled_[0].on_timeout();
    ASSERT_TRUE(domain_->bank_balance_pending_request_id("acc_a").has_value());
    EXPECT_EQ(*domain_->bank_balance_pending_request_id("acc_a"), second_id);
    auto third_resp = invoke_admin(valid_body());
    expect_error(third_resp, drogon::k409Conflict, "bank balance query in progress",
                 "bank_balance_busy");

    // 新定时器到期清除。
    scheduled_[1].on_timeout();
    EXPECT_EQ(domain_->bank_balance_pending_count(), 0U);
    auto fourth_resp = invoke_admin(valid_body());
    const auto fourth_frame = capture_request_frame();
    expect_dispatched(fourth_resp, fourth_frame);
}

TEST_F(TdBankBalanceControllerTest, WriteFailureReturns503AndReleasesBusy) {
    // 构造确定性写帧失败：先用一个刚好占满 page 0 的帧把 writer 推进到 page 1，再在 page 1
    // 的页文件路径放一个目录 → get_page(1) 失败 → write_ext_json 返回 false。这是 guard
    // 通过（writer 就绪）后唯一能走到 `shm write failed` 的路径。
    prime_ready_account();
    const uint64_t page_size = shm_.meta->page_size();
    const uint64_t write_pos = shm_.writer->write_position();
    const uint64_t remaining = page_size - (write_pos % page_size);
    const auto fill_size =
        static_cast<uint32_t>(remaining - sizeof(DzFrameHeader) - sizeof(DzExtFrameHeader));
    std::vector<std::byte> fill(fill_size);
    ASSERT_TRUE(shm_.writer->write_ext_frame(DZ_FRAME_INVALID_FILL, fill.data(), fill_size));
    ASSERT_EQ(shm_.writer->write_position(), page_size);
    const auto page_dir = shm_.meta->page_dir();
    const auto blocked_page = page_dir / "00000001.dat";
    ASSERT_TRUE(std::filesystem::create_directories(blocked_page));

    auto failed_resp = invoke_admin(valid_body());
    expect_error(failed_resp, drogon::k503ServiceUnavailable, "shm write failed");
    EXPECT_EQ(failed_resp->getBody().find(kBankPassword), std::string::npos);
    EXPECT_EQ(failed_resp->getBody().find(kFuturePassword), std::string::npos);
    // 写帧失败立即释放该账户占用（不等 10 秒超时），随后的请求不是 409 busy。
    EXPECT_EQ(domain_->bank_balance_pending_count(), 0U);
    EXPECT_FALSE(domain_->bank_balance_pending_request_id("acc_a").has_value());
    for (const auto& line : log_sink_->lines) {
        EXPECT_EQ(line.find(kBankPassword), std::string::npos);
        EXPECT_EQ(line.find(kFuturePassword), std::string::npos);
    }
    EXPECT_EQ(scheduled_.size(), 1U);

    // 解除阻塞后再次请求成功（不是 409 busy），且只写出一帧查询（失败那次未写）。
    ASSERT_TRUE(std::filesystem::remove(blocked_page));
    auto retry_resp = invoke_admin(valid_body());
    const auto frame = capture_request_frame();
    expect_dispatched(retry_resp, frame);
    EXPECT_EQ(frame.payload.value("account_id", ""), "acc_a");
}

}  // namespace
}  // namespace dztrader::webui
