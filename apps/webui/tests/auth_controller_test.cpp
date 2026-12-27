#include <gtest/gtest.h>
#include "auth_controller.h"
#include "repository.h"
#include "jwt.h"
#include "config.h"
#include "session_guard.h"
#include "fake_data_change_notifier.h"

#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <ctime>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace dztrader::webui {
namespace {

class AuthControllerTest : public ::testing::Test {
protected:
    std::shared_ptr<Repository> repo_;
    std::shared_ptr<WebuiConfig> cfg_;
    std::shared_ptr<FakeDataChangeNotifier> notifier_;
    std::shared_ptr<LoginCtrl> ctrl_;

    void SetUp() override {
        repo_ = std::make_shared<Repository>(":memory:");
        cfg_ = std::make_shared<WebuiConfig>();
        cfg_->jwt_secret = "test_secret";
        cfg_->token_ttl_sec = 3600;
        cfg_->admin_username = "admin";
        cfg_->admin_password = "admin_pass";
        notifier_ = std::make_shared<FakeDataChangeNotifier>();
        // Create a test user with the default security config (lockout enabled, max=5, dur=900)
        repo_->create_user("testuser", "Test User", "test@test.com", "password123", "user");
        ctrl_ = std::make_shared<LoginCtrl>(cfg_, repo_, *notifier_);
    }

    drogon::HttpResponsePtr do_login(const std::string& username, const std::string& password) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Post);
        req->setPath("/api/login");
        const nlohmann::json body = {{"username", username}, {"password", password}};
        req->setBody(body.dump());
        req->setContentTypeString("application/nlohmann::json");
        drogon::HttpResponsePtr captured;
        ctrl_->login(req, [&captured](const drogon::HttpResponsePtr& r) { captured = r; });
        return captured;
    }

    drogon::HttpResponsePtr do_login_raw(const std::string& body) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Post);
        req->setPath("/api/login");
        req->setBody(body);
        req->setContentTypeString("application/nlohmann::json");
        drogon::HttpResponsePtr captured;
        ctrl_->login(req, [&captured](const drogon::HttpResponsePtr& r) { captured = r; });
        return captured;
    }

    /// 调用刷新 / 登出端点（两条端点共享同一请求体校验口径）
    drogon::HttpResponsePtr post_auth(const std::string& path, const std::string& raw) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Post);
        req->setPath(path);
        req->setBody(raw);
        req->setContentTypeString("application/json");
        drogon::HttpResponsePtr captured;
        if (path == "/api/auth/refresh") {
            ctrl_->refresh(req, [&captured](const drogon::HttpResponsePtr& r) { captured = r; });
        } else {
            ctrl_->logout(req, [&captured](const drogon::HttpResponsePtr& r) { captured = r; });
        }
        return captured;
    }

    drogon::HttpResponsePtr do_refresh(const std::string& token) {
        return post_auth("/api/auth/refresh", nlohmann::json{{"refresh_token", token}}.dump());
    }

    drogon::HttpResponsePtr do_logout(const std::string& token) {
        return post_auth("/api/auth/logout", nlohmann::json{{"refresh_token", token}}.dump());
    }

    drogon::HttpResponsePtr do_refresh_raw(const std::string& raw) {
        return post_auth("/api/auth/refresh", raw);
    }

    drogon::HttpResponsePtr do_logout_raw(const std::string& raw) {
        return post_auth("/api/auth/logout", raw);
    }

    /// 测试内独立用 OpenSSL EVP 计算 SHA-256 小写 hex（不调用生产 helper）
    static std::string test_sha256_hex(const std::string& input) {
        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned int len = 0;
        if (EVP_Digest(input.data(), input.size(), digest, &len, EVP_sha256(), nullptr) != 1) {
            return {};
        }
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out;
        out.reserve(static_cast<size_t>(len) * 2);
        for (unsigned int i = 0; i < len; ++i) {
            out.push_back(kHex[(digest[i] >> 4) & 0x0F]);
            out.push_back(kHex[digest[i] & 0x0F]);
        }
        return out;
    }

    /// 断言刷新失败错误体（契约 rest §2.1 错误表）：所有失效原因统一 401，不区分原因。
    static void expect_invalid_refresh(const drogon::HttpResponsePtr& resp) {
        EXPECT_EQ(resp->getStatusCode(), drogon::k401Unauthorized);
        const auto body = parse_body(resp);
        ASSERT_TRUE(body.contains("error")) << body.dump();
        EXPECT_EQ(body["error"].get<std::string>(), "invalid refresh token");
        ASSERT_TRUE(body.contains("code")) << body.dump();
        EXPECT_EQ(body["code"].get<std::string>(), "invalid_refresh_token");
    }

    /// 走一次成功登录并返回刷新令牌明文（失败返回空串，由调用方 ASSERT_FALSE 兜底）
    std::string login_refresh_token(const std::string& username, const std::string& password) {
        auto resp = do_login(username, password);
        EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
        if (resp->getStatusCode() != drogon::k200OK) {
            return {};
        }
        const auto body = parse_body(resp);
        if (!body.contains("refresh_token") || !body["refresh_token"].is_string()) {
            return {};
        }
        return body["refresh_token"].get<std::string>();
    }

    static nlohmann::json parse_body(const drogon::HttpResponsePtr& resp) {
        return nlohmann::json::parse(resp->getBody());
    }

    /// 断言 400 形状（契约 rest §1）：请求体非法是通用失败，只有 error、**无 code**。
    static void expect_bad_request(const drogon::HttpResponsePtr& resp) {
        EXPECT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
        const auto body = parse_body(resp);
        EXPECT_EQ(body["error"].get<std::string>(), "bad request");
        EXPECT_FALSE(body.contains("code")) << body.dump();
    }

    /// 断言登录失败错误体形状（契约 rest §1/§2.1）：
    /// {"error": <human message>, "code": <snake_case machine code>}。
    /// 机器码只出现在 `code`；`error` 是人类可读消息，不得再承载机器码。
    static void expect_login_error(const drogon::HttpResponsePtr& resp,
                                   drogon::HttpStatusCode status,
                                   const std::string& code) {
        EXPECT_EQ(resp->getStatusCode(), status);
        const auto body = parse_body(resp);
        ASSERT_TRUE(body.contains("code")) << body.dump();
        EXPECT_EQ(body["code"].get<std::string>(), code);
        ASSERT_TRUE(body.contains("error")) << body.dump();
        ASSERT_TRUE(body["error"].is_string()) << body.dump();
        const auto message = body["error"].get<std::string>();
        EXPECT_FALSE(message.empty());
        EXPECT_NE(message, code);  // error 是消息，不是机器码
    }
};

// 1. Valid credentials → 200, body has token, expires_in, user with correct fields
TEST_F(AuthControllerTest, LoginSuccessReturns200) {
    auto resp = do_login("testuser", "password123");
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    auto body = parse_body(resp);
    EXPECT_TRUE(body.contains("token"));
    EXPECT_EQ(body["expires_in"].get<uint32_t>(), cfg_->token_ttl_sec);
    EXPECT_TRUE(body.contains("user"));
    auto user = body["user"];
    EXPECT_EQ(user["username"].get<std::string>(), "testuser");
    EXPECT_EQ(user["display_name"].get<std::string>(), "Test User");
    EXPECT_EQ(user["email"].get<std::string>(), "test@test.com");
    EXPECT_EQ(user["role"].get<std::string>(), "user");
    // password_hash must never appear in the response
    EXPECT_FALSE(user.contains("password_hash"));
    // 普通用户不触发默认密码告警（契约 rest §2.1：文案由后端下发，无告警时为 null）
    EXPECT_TRUE(body["default_password_warning"].is_null());
    EXPECT_FALSE(body["must_change_password"].get<bool>());
}

// 1b. 登录成功响应成对下发刷新令牌（契约 rest §2.1 / ADR 0094）
TEST_F(AuthControllerTest, LoginSuccessReturnsRefreshTokenFields) {
    auto resp = do_login("testuser", "password123");
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
    auto body = parse_body(resp);
    ASSERT_TRUE(body.contains("refresh_token")) << body.dump();
    EXPECT_TRUE(body["refresh_token"].is_string());
    EXPECT_FALSE(body["refresh_token"].get<std::string>().empty());
    ASSERT_TRUE(body.contains("refresh_expires_in")) << body.dump();
    EXPECT_EQ(body["refresh_expires_in"].get<uint32_t>(), 604800);
}

// 2. Wrong password → 401 invalid_credentials
TEST_F(AuthControllerTest, LoginWrongPasswordReturns401) {
    auto resp = do_login("testuser", "wrongpassword");
    // 契约 rest §1/§2.1: 错误体 {"error": <human message>, "code": <machine code>}
    expect_login_error(resp, drogon::k401Unauthorized, "invalid_credentials");
}

// 3. User doesn't exist → 401 invalid_credentials
TEST_F(AuthControllerTest, LoginNonexistentUserReturns401) {
    auto resp = do_login("ghost", "whatever");
    expect_login_error(resp, drogon::k401Unauthorized, "invalid_credentials");
}

// 4. Disabled user → 401 account_disabled
TEST_F(AuthControllerTest, LoginDisabledUserReturns401) {
    auto user = repo_->get_user_by_username("testuser");
    repo_->update_user_status(user->id, "disabled");
    auto resp = do_login("testuser", "password123");
    expect_login_error(resp, drogon::k401Unauthorized, "account_disabled");
}

// 5. Locked user → 423 account_locked with locked_until (绝对 Unix 秒级时间戳)
TEST_F(AuthControllerTest, LoginLockedUserReturns423) {
    auto user = repo_->get_user_by_username("testuser");
    const int64_t future = static_cast<int64_t>(std::time(nullptr)) + 600;
    repo_->lock_user(user->id, future);
    auto resp = do_login("testuser", "password123");
    expect_login_error(resp, drogon::k423Locked, "account_locked");
    auto body = parse_body(resp);
    EXPECT_TRUE(body.contains("locked_until"));
    // 契约 rest §1: locked_until 为绝对 Unix 秒级时间戳（与 User.locked_until 同语义）
    EXPECT_EQ(body["locked_until"].get<int64_t>(), future);
}

// 6. After N failed attempts (max_failed_attempts), account gets locked → 423
TEST_F(AuthControllerTest, LoginFailedAttemptsLockAccount) {
    auto config = repo_->get_security_config();
    ASSERT_TRUE(config.login_lockout_enabled);
    const int max_attempts = config.max_failed_attempts;
    ASSERT_GT(max_attempts, 0);

    // Trigger (max_attempts - 1) failures: each should be 401 invalid_credentials
    for (int i = 0; i < max_attempts - 1; ++i) {
        auto resp = do_login("testuser", "badpwd");
        expect_login_error(resp, drogon::k401Unauthorized, "invalid_credentials");
    }

    // The Nth failure should trigger lockout → 423
    const int64_t before = static_cast<int64_t>(std::time(nullptr));
    auto resp = do_login("testuser", "badpwd");
    const int64_t after = static_cast<int64_t>(std::time(nullptr));
    expect_login_error(resp, drogon::k423Locked, "account_locked");
    auto body = parse_body(resp);
    // 契约 rest §1: locked_until 为绝对 Unix 秒级时间戳 = 锁定时刻 + 锁定时长
    const int64_t locked_until = body["locked_until"].get<int64_t>();
    EXPECT_GE(locked_until, before + config.lockout_duration_sec);
    EXPECT_LE(locked_until, after + config.lockout_duration_sec);

    // Verify the user is now locked in the DB
    auto user = repo_->get_user_by_username("testuser");
    EXPECT_EQ(user->status, "locked");
    EXPECT_GT(user->locked_until, static_cast<int64_t>(std::time(nullptr)));
}

// 7. Successful login resets failed_login_count to 0
TEST_F(AuthControllerTest, LoginSuccessResetsFailedCount) {
    // Build up some failed attempts first
    do_login("testuser", "bad1");
    do_login("testuser", "bad2");
    auto user = repo_->get_user_by_username("testuser");
    EXPECT_EQ(user->failed_login_count, 2);

    // Now log in successfully
    auto resp = do_login("testuser", "password123");
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);

    auto refreshed = repo_->get_user_by_username("testuser");
    EXPECT_EQ(refreshed->failed_login_count, 0);
}

// 8. Successful login records a history entry (success=true)
TEST_F(AuthControllerTest, LoginSuccessRecordsHistory) {
    auto resp = do_login("testuser", "password123");
    EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);

    auto history = repo_->get_login_history(1, 50);
    bool found_success = false;
    for (const auto& e : history.entries) {
        if (e.username == "testuser" && e.success) {
            found_success = true;
            break;
        }
    }
    EXPECT_TRUE(found_success);
}

// 9. Invalid JSON body → 400
TEST_F(AuthControllerTest, LoginBadJsonReturns400) {
    auto resp = do_login_raw("not valid nlohmann::json {{{");
    expect_bad_request(resp);
}

// 9a. 合法 JSON 但非对象 / 字段类型错 → 400（契约 rest §1：bad request 不得 500）
TEST_F(AuthControllerTest, LoginNonObjectOrNonStringBodyReturns400) {
    const std::vector<std::string> cases = {
        "[]",
        "123",
        R"({"username":123,"password":"password123"})",
        R"({"username":"testuser","password":123})",
        R"({"username":"testuser"})",
        R"({"password":"password123"})",
    };
    for (const auto& raw : cases) {
        auto resp = do_login_raw(raw);
        expect_bad_request(resp);
    }
}

// 9b. 空 username / 空 password → 400（契约 rest §2.1 校验）
TEST_F(AuthControllerTest, LoginEmptyFieldsReturn400) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"", "password123"},
        {"testuser", ""},
        {"", ""},
    };
    for (const auto& [username, password] : cases) {
        auto resp = do_login(username, password);
        expect_bad_request(resp);
    }
}

// 9c. IP 限制（契约 rest §2.2: access_mode + 黑白名单）
TEST_F(AuthControllerTest, LoginBlacklistedIpReturns401IpBanned) {
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Post);
    const std::string peer_ip = req->getPeerAddr().toIp();
    ASSERT_TRUE(repo_->add_to_blacklist(peer_ip, "test ban", "manual"));

    auto sec = repo_->get_security_config();
    sec.access_mode = "blacklist";
    ASSERT_TRUE(repo_->set_security_config(sec));

    req->setBody(R"({"username":"testuser","password":"password123"})");
    drogon::HttpResponsePtr captured;
    ctrl_->login(req, [&captured](const drogon::HttpResponsePtr& r) { captured = r; });
    ASSERT_NE(captured.get(), nullptr);
    expect_login_error(captured, drogon::k401Unauthorized, "ip_banned");
}

TEST_F(AuthControllerTest, LoginWhitelistModeRejectsUnlistedIp) {
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setMethod(drogon::Post);
    const std::string peer_ip = req->getPeerAddr().toIp();

    auto sec = repo_->get_security_config();
    sec.access_mode = "whitelist";
    ASSERT_TRUE(repo_->set_security_config(sec));

    req->setBody(R"({"username":"testuser","password":"password123"})");
    drogon::HttpResponsePtr rejected;
    ctrl_->login(req, [&rejected](const drogon::HttpResponsePtr& r) { rejected = r; });
    ASSERT_NE(rejected.get(), nullptr);
    expect_login_error(rejected, drogon::k401Unauthorized, "ip_banned");

    // 白名单放行后正常登录
    ASSERT_TRUE(repo_->add_to_whitelist(peer_ip, "test allow"));
    auto req2 = drogon::HttpRequest::newHttpRequest();
    req2->setMethod(drogon::Post);
    req2->setBody(R"({"username":"testuser","password":"password123"})");
    drogon::HttpResponsePtr allowed;
    ctrl_->login(req2, [&allowed](const drogon::HttpResponsePtr& r) { allowed = r; });
    ASSERT_NE(allowed.get(), nullptr);
    EXPECT_EQ(allowed->getStatusCode(), drogon::k200OK);
}

// 11. default_password_warning 分支（前端 stores/auth.ts 依赖它展示默认密码告警）。
// 契约 rest §2.1：文案由后端下发（唯一真相源 kDefaultPasswordWarningMessage），前端不硬编码。
TEST_F(AuthControllerTest, LoginAdminWithUnackedDefaultPasswordCarriesWarning) {
    cfg_->admin_password_is_default = true;
    // 告警的判定条件是「当前口令**仍是**系统默认口令」，因此这里必须真的用默认口令建号；
    // 配置缺省标志为 true 但实际口令已被改过时不得告警（见下一条用例）
    repo_->create_user("admin", "Administrator", "", kDefaultAdminPassword, "admin");

    auto resp = do_login("admin", kDefaultAdminPassword);
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    auto body = parse_body(resp);
    ASSERT_FALSE(body["default_password_warning"].is_null());
    EXPECT_EQ(body["default_password_warning"]["message"].get<std::string>(),
              kDefaultPasswordWarningMessage);

    // 确认告警后不再提示
    auto admin = repo_->get_user_by_username("admin");
    ASSERT_TRUE(admin.has_value());
    ASSERT_TRUE(repo_->ack_default_password(admin->id));
    auto resp2 = do_login("admin", kDefaultAdminPassword);
    ASSERT_EQ(resp2->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(parse_body(resp2)["default_password_warning"].is_null());
}

// 配置缺省标志为 true、但管理员**已经改过口令**时不得再告警（否则 banner 在改密后继续谎报）
TEST_F(AuthControllerTest, LoginAdminAfterChangingDefaultPasswordHasNoWarning) {
    cfg_->admin_password_is_default = true;
    auto id = repo_->create_user("admin", "Administrator", "", kDefaultAdminPassword, "admin");
    // 改密（不 ack 告警，排除 ack 标志的干扰）
    ASSERT_TRUE(repo_->change_own_password(id, "MyNewStrongPass1"));

    auto resp = do_login("admin", "MyNewStrongPass1");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(parse_body(resp)["default_password_warning"].is_null());
}

TEST_F(AuthControllerTest, LoginAdminWithCustomPasswordHasNoWarning) {
    // 配置已改非默认密码 -> 即便 admin 未 ack 也不告警
    cfg_->admin_password_is_default = false;
    repo_->create_user("admin", "Administrator", "", "admin_pass", "admin");
    auto resp = do_login("admin", "admin_pass");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(parse_body(resp)["default_password_warning"].is_null());
}

// 契约 rest §1「强制改密」：管理员重置后的账户登录响应带 must_change_password=true
TEST_F(AuthControllerTest, LoginReportsMustChangePassword) {
    auto user = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(user.has_value());
    ASSERT_TRUE(repo_->admin_reset_password(user->id, "ResetPass123!"));

    auto resp = do_login("testuser", "ResetPass123!");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(parse_body(resp)["must_change_password"].get<bool>());
}

TEST_F(AuthControllerTest, LoginWithoutForcedChangeReportsFalse) {
    auto resp = do_login("testuser", "password123");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_FALSE(parse_body(resp)["must_change_password"].get<bool>());
}

// 契约 rest §1「会话吊销」：token 携带签发时的 token_version，改密后旧 token 的 ver 过时
TEST_F(AuthControllerTest, LoginTokenCarriesCurrentTokenVersion) {
    auto user = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(user.has_value());
    ASSERT_TRUE(repo_->revoke_user_tokens(user->id));
    const auto bumped = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(bumped.has_value());

    auto resp = do_login("testuser", "password123");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const std::string token = parse_body(resp)["token"].get<std::string>();
    int64_t version = -1;
    std::string sub;
    ASSERT_TRUE(jwt_verify(token, cfg_->jwt_secret, sub, &version));
    EXPECT_EQ(sub, "testuser");
    EXPECT_EQ(version, bumped->token_version);
}

// 10. The token in the response can be verified with jwt_verify
TEST_F(AuthControllerTest, LoginSuccessReturnsValidJWT) {
    auto resp = do_login("testuser", "password123");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    auto body = parse_body(resp);
    const std::string token = body["token"].get<std::string>();
    ASSERT_FALSE(token.empty());

    std::string user_id;
    const bool ok = jwt_verify(token, cfg_->jwt_secret, user_id);
    EXPECT_TRUE(ok);
    EXPECT_EQ(user_id, "testuser");

    // A token signed with a different secret should not verify
    std::string user_id2;
    const bool ok2 = jwt_verify(token, "wrong_secret", user_id2);
    EXPECT_FALSE(ok2);
}

// ---- 刷新令牌（契约 rest §1「访问令牌与刷新令牌」/ §2.1 刷新 / 登出端点；ADR 0094）----

// 登录成功：库中只存 sha256(明文) 哈希与元数据，明文绝不落库
TEST_F(AuthControllerTest, LoginStoresRefreshTokenHashNotPlaintext) {
    const int64_t before = static_cast<int64_t>(std::time(nullptr));
    auto resp = do_login("testuser", "password123");
    const int64_t after = static_cast<int64_t>(std::time(nullptr));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    ASSERT_TRUE(body["refresh_token"].is_string());
    const std::string plain = body["refresh_token"].get<std::string>();
    ASSERT_EQ(plain.size(), 64u);
    const std::string hash = test_sha256_hex(plain);
    ASSERT_EQ(hash.size(), 64u);
    EXPECT_NE(hash, plain);
    // 明文本身不是任何一行的 token_hash
    EXPECT_FALSE(repo_->get_refresh_token(plain).has_value());

    auto row = repo_->get_refresh_token(hash);
    ASSERT_TRUE(row.has_value());
    EXPECT_EQ(row->token_hash, hash);
    EXPECT_EQ(row->username, "testuser");
    const auto user = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(user.has_value());
    EXPECT_EQ(row->token_version, user->token_version);
    EXPECT_GE(row->expires_at, before + 604800);
    EXPECT_LE(row->expires_at, after + 604800);
    EXPECT_GE(row->created_at, before);
    EXPECT_LE(row->created_at, after);
    EXPECT_FALSE(row->revoked_at.has_value());
    EXPECT_FALSE(row->replaced_by.has_value());
}

// 登录失败 / 禁用 / 锁定路径不产生刷新令牌字段
TEST_F(AuthControllerTest, LoginFailuresDoNotIssueRefreshToken) {
    for (const auto& resp :
         {do_login("testuser", "wrongpassword"), do_login("ghost", "whatever")}) {
        const auto body = parse_body(resp);
        EXPECT_FALSE(body.contains("refresh_token")) << body.dump();
        EXPECT_FALSE(body.contains("refresh_expires_in")) << body.dump();
    }
    const auto user = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(user.has_value());
    ASSERT_TRUE(repo_->update_user_status(user->id, "disabled"));
    auto disabled = do_login("testuser", "password123");
    EXPECT_FALSE(parse_body(disabled).contains("refresh_token"));
    ASSERT_TRUE(repo_->update_user_status(user->id, "offline"));
    repo_->lock_user(user->id, static_cast<int64_t>(std::time(nullptr)) + 600);
    auto locked = do_login("testuser", "password123");
    EXPECT_FALSE(parse_body(locked).contains("refresh_token"));
}

// 刷新成功：200 + 四个响应字段；轮换旧行 + 插入新行；新 JWT 可验签；旧令牌失效、新令牌可继续刷新
TEST_F(AuthControllerTest, RefreshRotatesTokenAndIssuesNewJwt) {
    auto login_resp = do_login("testuser", "password123");
    ASSERT_EQ(login_resp->getStatusCode(), drogon::k200OK);
    const auto login_body = parse_body(login_resp);
    const std::string old_plain = login_body["refresh_token"].get<std::string>();
    const auto user = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(user.has_value());

    const int64_t before = static_cast<int64_t>(std::time(nullptr));
    auto resp = do_refresh(old_plain);
    const int64_t after = static_cast<int64_t>(std::time(nullptr));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    ASSERT_TRUE(body.contains("token"));
    ASSERT_TRUE(body.contains("expires_in"));
    ASSERT_TRUE(body.contains("refresh_token"));
    ASSERT_TRUE(body.contains("refresh_expires_in"));
    EXPECT_EQ(body["expires_in"].get<uint32_t>(), cfg_->token_ttl_sec);
    EXPECT_EQ(body["refresh_expires_in"].get<uint32_t>(), cfg_->refresh_ttl_sec);
    const std::string new_plain = body["refresh_token"].get<std::string>();
    EXPECT_FALSE(new_plain.empty());
    EXPECT_NE(new_plain, old_plain);

    // 新 JWT 验签通过且 ver == 当前 token_version
    int64_t ver = -1;
    std::string sub;
    ASSERT_TRUE(jwt_verify(body["token"].get<std::string>(), cfg_->jwt_secret, sub, &ver));
    EXPECT_EQ(sub, "testuser");
    EXPECT_EQ(ver, user->token_version);

    // 旧行 revoked_at 非空且 replaced_by == sha256(新明文)
    const std::string old_hash = test_sha256_hex(old_plain);
    const std::string new_hash = test_sha256_hex(new_plain);
    auto old_row = repo_->get_refresh_token(old_hash);
    ASSERT_TRUE(old_row.has_value());
    ASSERT_TRUE(old_row->revoked_at.has_value());
    EXPECT_GE(*old_row->revoked_at, before);
    EXPECT_LE(*old_row->revoked_at, after);
    ASSERT_TRUE(old_row->replaced_by.has_value());
    EXPECT_EQ(*old_row->replaced_by, new_hash);

    // 新行存在、同 token_version、未吊销、过期时间 ≈ now + refresh_ttl_sec
    auto new_row = repo_->get_refresh_token(new_hash);
    ASSERT_TRUE(new_row.has_value());
    EXPECT_EQ(new_row->username, "testuser");
    EXPECT_EQ(new_row->token_version, user->token_version);
    EXPECT_FALSE(new_row->revoked_at.has_value());
    EXPECT_FALSE(new_row->replaced_by.has_value());
    EXPECT_GE(new_row->expires_at, before + 604800);
    EXPECT_LE(new_row->expires_at, after + 604800);
    EXPECT_GE(new_row->created_at, before);
    EXPECT_LE(new_row->created_at, after);

    // 旧令牌再次刷新 → 401 invalid_refresh_token；新令牌可继续刷新
    expect_invalid_refresh(do_refresh(old_plain));
    auto resp2 = do_refresh(new_plain);
    ASSERT_EQ(resp2->getStatusCode(), drogon::k200OK);
    EXPECT_NE(parse_body(resp2)["refresh_token"].get<std::string>(), new_plain);
}

// 未知 / 空字符串令牌刷新 → 统一 401（空串是合法 string，不是 400）
TEST_F(AuthControllerTest, RefreshRejectsUnknownOrEmptyToken) {
    expect_invalid_refresh(do_refresh("not-a-real-token"));
    expect_invalid_refresh(do_refresh(""));
}

// 过期（含 expires_at == now 严格边界）→ 401；未来有效对照可刷新
TEST_F(AuthControllerTest, RefreshRejectsExpiredTokenIncludingBoundary) {
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    const std::string boundary_plain = "boundary_expired_token";
    ASSERT_TRUE(
        repo_->insert_refresh_token(test_sha256_hex(boundary_plain), "testuser", 0, now, now));
    expect_invalid_refresh(do_refresh(boundary_plain));

    const std::string past_plain = "past_expired_token";
    ASSERT_TRUE(repo_->insert_refresh_token(test_sha256_hex(past_plain), "testuser", 0, now - 10,
                                            now - 20));
    expect_invalid_refresh(do_refresh(past_plain));

    // 对照：expires_at > now 的有效行可刷新（排除校验条件写反）
    const std::string valid_plain = "future_valid_token";
    ASSERT_TRUE(
        repo_->insert_refresh_token(test_sha256_hex(valid_plain), "testuser", 0, now + 120, now));
    ASSERT_EQ(do_refresh(valid_plain)->getStatusCode(), drogon::k200OK);
}

// token_version 不符（改密 / 重置 / 禁用 / 降权 / 登出等版本自增后）→ 401
TEST_F(AuthControllerTest, RefreshRejectsTokenVersionMismatch) {
    const std::string token = login_refresh_token("testuser", "password123");
    ASSERT_FALSE(token.empty());
    const auto user = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(user.has_value());
    ASSERT_TRUE(repo_->revoke_user_tokens(user->id));
    expect_invalid_refresh(do_refresh(token));
}

// 已吊销（revoked_at 非空）→ 401
TEST_F(AuthControllerTest, RefreshRejectsRevokedToken) {
    const std::string token = login_refresh_token("testuser", "password123");
    ASSERT_FALSE(token.empty());
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    EXPECT_EQ(repo_->revoke_all_refresh_tokens("testuser", now), 1);
    expect_invalid_refresh(do_refresh(token));
}

// 用户禁用（版本未变也拒绝）→ 401
TEST_F(AuthControllerTest, RefreshRejectsDisabledUser) {
    const std::string token = login_refresh_token("testuser", "password123");
    ASSERT_FALSE(token.empty());
    const auto user = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(user.has_value());
    ASSERT_TRUE(repo_->update_user_status(user->id, "disabled"));
    expect_invalid_refresh(do_refresh(token));
}

// 用户不存在（删除后行已清理 / 直接插入无主孤儿行）→ 401
TEST_F(AuthControllerTest, RefreshRejectsDeletedUserAndOrphanRow) {
    const std::string token = login_refresh_token("testuser", "password123");
    ASSERT_FALSE(token.empty());
    const auto user = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(user.has_value());
    ASSERT_TRUE(repo_->delete_user(user->id));
    EXPECT_FALSE(repo_->get_refresh_token(test_sha256_hex(token)).has_value());
    expect_invalid_refresh(do_refresh(token));

    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    const std::string orphan_plain = "orphan_token_without_user";
    ASSERT_TRUE(
        repo_->insert_refresh_token(test_sha256_hex(orphan_plain), "ghost", 0, now + 3600, now));
    expect_invalid_refresh(do_refresh(orphan_plain));
}

// 刷新请求体非法 → 400 {"error":"bad request"} 无 code（契约 rest §2.1 错误表）
TEST_F(AuthControllerTest, RefreshInvalidBodyReturns400) {
    const std::vector<std::string> cases = {
        "not json {{{",
        "[]",
        R"("just a string")",
        "123",
        "{}",
        R"({"refresh_token":123})",
        R"({"refresh_token":null})",
        R"({"refresh_token":["a"]})",
        R"({"other":"field"})",
    };
    for (const auto& raw : cases) {
        expect_bad_request(do_refresh_raw(raw));
    }
}

// 登出请求体非法 → 400 {"error":"bad request"} 无 code（与刷新同口径）
TEST_F(AuthControllerTest, LogoutInvalidBodyReturns400) {
    const std::vector<std::string> cases = {
        "not json {{{",
        "[]",
        R"("just a string")",
        "123",
        "{}",
        R"({"refresh_token":123})",
        R"({"refresh_token":null})",
        R"({"refresh_token":["a"]})",
        R"({"other":"field"})",
    };
    for (const auto& raw : cases) {
        expect_bad_request(do_logout_raw(raw));
    }
}

// 登出有效令牌：版本自增、该用户全部刷新行吊销、其它用户不受影响、踢 WS、旧访问令牌失效、
// 刷新失败；重复登出同一令牌幂等 200 且不再增版本 / 不再 kick
TEST_F(AuthControllerTest, LogoutValidTokenRevokesSessionsAndIsIdempotent) {
    repo_->create_user("other", "Other", "o@test.com", "otherpass123", "user");
    auto login1 = do_login("testuser", "password123");
    ASSERT_EQ(login1->getStatusCode(), drogon::k200OK);
    const auto login1_body = parse_body(login1);
    const std::string access_token = login1_body["token"].get<std::string>();
    const std::string refresh1 = login1_body["refresh_token"].get<std::string>();
    const std::string refresh2 = login_refresh_token("testuser", "password123");
    const std::string other_refresh = login_refresh_token("other", "otherpass123");
    ASSERT_FALSE(refresh1.empty());
    ASSERT_FALSE(refresh2.empty());
    ASSERT_FALSE(other_refresh.empty());
    const auto before_user = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(before_user.has_value());

    auto resp = do_logout(refresh1);
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    ASSERT_TRUE(body.contains("ok"));
    EXPECT_TRUE(body["ok"].get<bool>());

    // 用户 token_version 自增 1
    const auto after_user = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(after_user.has_value());
    EXPECT_EQ(after_user->token_version, before_user->token_version + 1);

    // 该用户全部刷新行 revoked_at 非空（含当前行与同用户另一行）
    auto row1 = repo_->get_refresh_token(test_sha256_hex(refresh1));
    ASSERT_TRUE(row1.has_value());
    ASSERT_TRUE(row1->revoked_at.has_value());
    auto row2 = repo_->get_refresh_token(test_sha256_hex(refresh2));
    ASSERT_TRUE(row2.has_value());
    ASSERT_TRUE(row2->revoked_at.has_value());
    // 其它用户刷新行不受影响
    auto other_row = repo_->get_refresh_token(test_sha256_hex(other_refresh));
    ASSERT_TRUE(other_row.has_value());
    EXPECT_FALSE(other_row->revoked_at.has_value());

    // 踢 WS 连接
    ASSERT_EQ(notifier_->kicked.size(), 1u);
    EXPECT_EQ(notifier_->kicked[0], "testuser");

    // 原访问令牌经 check_session 变为 InvalidToken
    std::string sub;
    int64_t ver = -1;
    ASSERT_TRUE(jwt_verify(access_token, cfg_->jwt_secret, sub, &ver));
    EXPECT_EQ(check_session(*repo_, sub, ver), SessionState::InvalidToken);

    // 原刷新令牌刷新 → 401 invalid_refresh_token（该用户两行都失效）
    expect_invalid_refresh(do_refresh(refresh1));
    expect_invalid_refresh(do_refresh(refresh2));
    // 其它用户刷新仍可用
    ASSERT_EQ(do_refresh(other_refresh)->getStatusCode(), drogon::k200OK);

    // 幂等：重复登出同一令牌 → 仍 200，不再增版本、不再 kick
    auto repeat = do_logout(refresh1);
    ASSERT_EQ(repeat->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(parse_body(repeat)["ok"].get<bool>());
    const auto after_repeat = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(after_repeat.has_value());
    EXPECT_EQ(after_repeat->token_version, after_user->token_version);
    EXPECT_EQ(notifier_->kicked.size(), 1u);
}

// 未知 / 空字符串 / 过期令牌登出 → 幂等 200 且无任何副作用（不增版本、不 kick、不吊销其它行）
TEST_F(AuthControllerTest, LogoutInvalidOrExpiredTokenIsIdempotentNoop) {
    const auto before = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(before.has_value());
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    const std::string expired_plain = "expired_logout_token";
    ASSERT_TRUE(repo_->insert_refresh_token(test_sha256_hex(expired_plain), "testuser", 0, now - 1,
                                            now - 10));

    for (const std::string& token : {std::string("never-issued"), std::string(), expired_plain}) {
        auto resp = do_logout(token);
        ASSERT_EQ(resp->getStatusCode(), drogon::k200OK) << token;
        EXPECT_TRUE(parse_body(resp)["ok"].get<bool>());
    }
    const auto after = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->token_version, before->token_version);
    EXPECT_TRUE(notifier_->kicked.empty());

    // 已吊销令牌再登出也走幂等分支，不再增版本 / 不再 kick
    const std::string live = login_refresh_token("testuser", "password123");
    ASSERT_FALSE(live.empty());
    ASSERT_EQ(do_logout(live)->getStatusCode(), drogon::k200OK);
    ASSERT_EQ(notifier_->kicked.size(), 1u);
    const auto mid = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(mid.has_value());
    auto again = do_logout(live);
    ASSERT_EQ(again->getStatusCode(), drogon::k200OK);
    const auto end = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(end.has_value());
    EXPECT_EQ(end->token_version, mid->token_version);
    EXPECT_EQ(notifier_->kicked.size(), 1u);
}

// 失效联动：改密 / 管理员重置 / 禁用后既有刷新令牌均无法刷新
TEST_F(AuthControllerTest, RefreshFailsAfterChangeOwnPassword) {
    const std::string token = login_refresh_token("testuser", "password123");
    ASSERT_FALSE(token.empty());
    const auto user = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(user.has_value());
    ASSERT_TRUE(repo_->change_own_password(user->id, "MyNewStrongPass1"));
    expect_invalid_refresh(do_refresh(token));
}

TEST_F(AuthControllerTest, RefreshFailsAfterAdminReset) {
    const std::string token = login_refresh_token("testuser", "password123");
    ASSERT_FALSE(token.empty());
    const auto user = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(user.has_value());
    ASSERT_TRUE(repo_->admin_reset_password(user->id, "ResetPass123!"));
    expect_invalid_refresh(do_refresh(token));
}

TEST_F(AuthControllerTest, RefreshFailsAfterDisable) {
    const std::string token = login_refresh_token("testuser", "password123");
    ASSERT_FALSE(token.empty());
    const auto user = repo_->get_user_by_username("testuser");
    ASSERT_TRUE(user.has_value());
    ASSERT_TRUE(repo_->update_user_status(user->id, "disabled"));
    ASSERT_TRUE(repo_->revoke_user_tokens(user->id));
    expect_invalid_refresh(do_refresh(token));
}

// 配置热生效：共享 cfg_ 的 refresh_ttl_sec / token_ttl_sec 在下一次登录 / 刷新按新值计算
TEST_F(AuthControllerTest, RefreshUsesCurrentTtlConfig) {
    auto login1 = do_login("testuser", "password123");
    ASSERT_EQ(login1->getStatusCode(), drogon::k200OK);
    auto body1 = parse_body(login1);
    EXPECT_EQ(body1["refresh_expires_in"].get<uint32_t>(), 604800u);
    const std::string token1 = body1["refresh_token"].get<std::string>();

    cfg_->refresh_ttl_sec = 7200;
    const int64_t before_refresh = static_cast<int64_t>(std::time(nullptr));
    auto fresh = do_refresh(token1);
    const int64_t after_refresh = static_cast<int64_t>(std::time(nullptr));
    ASSERT_EQ(fresh->getStatusCode(), drogon::k200OK);
    auto fresh_body = parse_body(fresh);
    EXPECT_EQ(fresh_body["refresh_expires_in"].get<uint32_t>(), 7200u);
    const std::string token2 = fresh_body["refresh_token"].get<std::string>();
    auto row2 = repo_->get_refresh_token(test_sha256_hex(token2));
    ASSERT_TRUE(row2.has_value());
    EXPECT_GE(row2->expires_at, before_refresh + 7200);
    EXPECT_LE(row2->expires_at, after_refresh + 7200);

    // 下一次登录响应 / 库中 expires_at 也按新值
    const int64_t before_login = static_cast<int64_t>(std::time(nullptr));
    auto login2 = do_login("testuser", "password123");
    const int64_t after_login = static_cast<int64_t>(std::time(nullptr));
    ASSERT_EQ(login2->getStatusCode(), drogon::k200OK);
    auto body2 = parse_body(login2);
    EXPECT_EQ(body2["refresh_expires_in"].get<uint32_t>(), 7200u);
    auto row_login =
        repo_->get_refresh_token(test_sha256_hex(body2["refresh_token"].get<std::string>()));
    ASSERT_TRUE(row_login.has_value());
    EXPECT_GE(row_login->expires_at, before_login + 7200);
    EXPECT_LE(row_login->expires_at, after_login + 7200);

    // token_ttl_sec 热改同样作用于刷新签发的访问令牌
    cfg_->token_ttl_sec = 7200;
    auto fresh2 = do_refresh(token2);
    ASSERT_EQ(fresh2->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(fresh2)["expires_in"].get<uint32_t>(), 7200u);
}

}  // anonymous namespace
}  // namespace dztrader::webui
