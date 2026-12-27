#include "auth_controller.h"
#include "jwt.h"
#include "ws_controller.h"

#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <spdlog/spdlog.h>
#include <ctime>
#include <optional>
#include <stdexcept>
#include <string>

namespace dztrader::webui {

using Json = nlohmann::json;

namespace {

/// 登录失败错误体（契约 rest §1/§2.1）：{"error": <human message>, "code": <machine code>}。
/// `error` 全站唯一语义是人类可读消息（小写英文、无句号），机器码只出现在 `code`——
/// 前端按 `code` 分支映射文案，绝不解析或回显 `error`。
Json login_error_body(const std::string& code, const std::string& message) {
    return Json{{"error", message}, {"code", code}};
}

/// 账户锁定错误体：login_error_body + `locked_until`（**绝对 Unix 秒级时间戳**，契约 rest §1）。
/// 两个锁定站点（已锁定 / 失败次数达阈值触发锁定）共用，避免形状漂移。
Json account_locked_body(int64_t locked_until) {
    Json body = login_error_body("account_locked", "account locked");
    body["locked_until"] = locked_until;
    return body;
}

/// 刷新令牌失败错误体（契约 rest §2.1 错误表）：所有失效原因统一同一响应，不区分原因。
Json invalid_refresh_token_body() {
    return login_error_body("invalid_refresh_token", "invalid refresh token");
}

/// 生成刷新令牌明文：32 字节密码学随机数（RAND_bytes）→ 64 位小写 hex 高熵不透明串。
/// 明文绝不落库、不进日志、不进错误消息（契约 rest §1「访问令牌与刷新令牌」/ ADR 0094）。
std::string generate_refresh_token() {
    constexpr size_t kRefreshTokenBytes = 32;
    unsigned char bytes[kRefreshTokenBytes];
    if (RAND_bytes(bytes, static_cast<int>(kRefreshTokenBytes)) != 1) {
        throw std::runtime_error("rand bytes failed");
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(kRefreshTokenBytes * 2);
    for (const unsigned char b : bytes) {
        out.push_back(kHex[(b >> 4) & 0x0F]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

/// 刷新令牌存储哈希（契约 rest §2.1 `refresh_tokens.token_hash`）：SHA-256 小写 hex（64 位）。
std::string refresh_token_hash(const std::string& token) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_len = 0;
    if (EVP_Digest(token.data(), token.size(), digest, &digest_len, EVP_sha256(), nullptr) != 1 ||
        digest_len != 32) {
        throw std::runtime_error("refresh token hash failed");
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (unsigned int i = 0; i < digest_len; ++i) {
        out.push_back(kHex[(digest[i] >> 4) & 0x0F]);
        out.push_back(kHex[digest[i] & 0x0F]);
    }
    return out;
}

/// 解析刷新 / 登出共用的请求体（契约 rest §2.1）：必须是 JSON 对象且 `refresh_token` 字段
/// 存在且为 string；非法 JSON / 非对象 / 缺字段 / 类型错返回 nullopt（→ 400 bad request）。
/// 空字符串是合法 string（走 401 / 幂等 200 语义，不判 400）。
std::optional<std::string> parse_refresh_token_body(const drogon::HttpRequestPtr& req) {
    Json body;
    try {
        body = Json::parse(req->getBody());
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (!body.is_object()) {
        return std::nullopt;
    }
    const auto it = body.find("refresh_token");
    if (it == body.end() || !it->is_string()) {
        return std::nullopt;
    }
    return it->get<std::string>();
}

}  // namespace

// ---------------------------------------------------------------------------
// POST /api/login
// ---------------------------------------------------------------------------

void LoginCtrl::login(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& callback) {  // NOLINT
    // 1. Parse body
    // 400 统一出口（契约 rest §1：请求体形状非法一律 400 {"error":"bad request"}）
    const auto reply_bad_request = [&callback]() {
        callback(json_response(drogon::k400BadRequest, Json{{"error", "bad request"}}));
    };
    Json body;
    try {
        body = Json::parse(req->getBody());
    } catch (const std::exception&) {
        reply_bad_request();
        return;
    }
    // 契约 rest §1: 请求体必须是含 string 类型 username/password 的 JSON 对象；
    // 合法 JSON 但非对象（如 []）或字段类型错（如数字）同样是 bad request（不得 500）
    if (!body.is_object()) {
        reply_bad_request();
        return;
    }
    const auto username_it = body.find("username");
    const auto password_it = body.find("password");
    if (username_it == body.end() || !username_it->is_string() || password_it == body.end() ||
        !password_it->is_string()) {
        reply_bad_request();
        return;
    }
    const std::string username = username_it->get<std::string>();
    const std::string password = password_it->get<std::string>();
    if (username.empty() || password.empty()) {
        reply_bad_request();
        return;
    }

    // 2. Query user
    auto user = repo_->get_user_by_username(username);
    if (!user.has_value()) {
        callback(json_response(drogon::k401Unauthorized,
                               login_error_body("invalid_credentials", "invalid credentials")));
        return;
    }

    // 3. Check account status
    const auto now_epoch = static_cast<int64_t>(std::time(nullptr));
    if (user->status == "disabled") {
        callback(json_response(drogon::k401Unauthorized,
                               login_error_body("account_disabled", "account disabled")));
        return;
    }
    if (user->status == "locked" || user->locked_until > now_epoch) {
        // 契约 rest §1: 登录错误体 locked_until 为绝对 Unix 秒级时间戳（与 User.locked_until
        // 同语义），前端按 locked_until - now 计算剩余分钟
        callback(json_response(drogon::k423Locked, account_locked_body(user->locked_until)));
        return;
    }

    // 4. Check IP ban
    const std::string client_ip = req->getPeerAddr().toIp();
    const std::string user_agent = req->getHeader("User-Agent");
    auto security = repo_->get_security_config();
    if (security.access_mode == "blacklist" && repo_->is_ip_blacklisted(client_ip)) {
        callback(
            json_response(drogon::k401Unauthorized, login_error_body("ip_banned", "ip banned")));
        return;
    }
    if (security.access_mode == "whitelist" && !repo_->is_ip_whitelisted(client_ip)) {
        callback(
            json_response(drogon::k401Unauthorized, login_error_body("ip_banned", "ip banned")));
        return;
    }

    // 5. Verify password
    auto hash = repo_->get_password_hash(username);
    if (!hash.has_value()) {
        // Should not happen since we already fetched the user, but guard anyway
        callback(json_response(drogon::k401Unauthorized,
                               login_error_body("invalid_credentials", "invalid credentials")));
        return;
    }
    if (!verify_password(password, *hash)) {
        // 6. Failure handling
        repo_->increment_failed_login(username);
        auto updated = repo_->get_user_by_username(username);
        auto config = repo_->get_security_config();
        if (updated && config.login_lockout_enabled &&
            updated->failed_login_count >= config.max_failed_attempts) {
            repo_->lock_user(updated->id, now_epoch + config.lockout_duration_sec);
            repo_->add_login_history(username, client_ip, "web", false, user_agent,
                                     "account_locked");
            notifier_.broadcast_data_changed("login_history");
            notifier_.broadcast_data_changed("users");
            // 契约 rest §1: locked_until 为绝对 Unix 秒级时间戳
            callback(json_response(drogon::k423Locked,
                                   account_locked_body(now_epoch + config.lockout_duration_sec)));
            return;
        }
        repo_->add_login_history(username, client_ip, "web", false, user_agent,
                                 "invalid_credentials");
        notifier_.broadcast_data_changed("login_history");
        callback(json_response(drogon::k401Unauthorized,
                               login_error_body("invalid_credentials", "invalid credentials")));
        return;
    }

    // 7. Success
    repo_->reset_failed_login(username);
    repo_->update_last_login(user->id, client_ip);
    repo_->add_login_history(username, client_ip, "web", true, user_agent);
    notifier_.broadcast_data_changed("login_history");
    notifier_.broadcast_data_changed("users");

    std::string token =
        jwt_sign(username, cfg_->token_ttl_sec, cfg_->jwt_secret, user->token_version);
    // Re-fetch the user so the response reflects the updated last_login fields
    auto refreshed = repo_->get_user_by_username(username);
    // 契约 rest §1/§2.1：刷新令牌 = 高熵不透明随机串（不经 JWT），库中只存 SHA-256 哈希；
    // 明文仅在本次登录响应下发，绝不明文落库。expires_at 为绝对 Unix 秒。
    const auto now_refresh = static_cast<int64_t>(std::time(nullptr));
    const int64_t refresh_token_version =
        refreshed ? refreshed->token_version : user->token_version;
    const std::string refresh_token = generate_refresh_token();
    repo_->insert_refresh_token(refresh_token_hash(refresh_token), username, refresh_token_version,
                                now_refresh + static_cast<int64_t>(cfg_->refresh_ttl_sec),
                                now_refresh);
    Json user_json = user_to_json(refreshed ? *refreshed : *user);
    // 默认密码告警：文案唯一真相源是后端常量，前端直接展示（契约 rest §2.1 / webui-ws §2.3）。
    // 判定看**当前口令是否仍是系统默认口令**，而不是只看配置缺省标志——admin_password_is_default
    // 只说明配置文件没写 password，用户改密后它依然是 true；只看它会让告警在改密后继续谎报。
    const bool is_default_password = cfg_->admin_password_is_default && refreshed &&
                                     refreshed->role == "admin" &&
                                     refreshed->default_password_acknowledged == 0 &&
                                     repo_->password_matches(username, kDefaultAdminPassword);
    Json default_password_warning = nullptr;
    if (is_default_password) {
        default_password_warning = Json{{"message", kDefaultPasswordWarningMessage}};
    }
    // 契约 rest §1「强制改密」：被管理员重置过口令的账户登录后只能改密
    const bool must_change = refreshed ? refreshed->must_change_password != 0 : false;
    callback(
        json_response(drogon::k200OK, Json{{"token", token},
                                           {"expires_in", cfg_->token_ttl_sec},
                                           {"refresh_token", refresh_token},
                                           {"refresh_expires_in", cfg_->refresh_ttl_sec},
                                           {"user", user_json},
                                           {"default_password_warning", default_password_warning},
                                           {"must_change_password", must_change}}));
}

// ---------------------------------------------------------------------------
// POST /api/auth/refresh
// ---------------------------------------------------------------------------

void LoginCtrl::refresh(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    const auto refresh_token = parse_refresh_token_body(req);
    if (!refresh_token.has_value()) {
        callback(json_response(drogon::k400BadRequest, Json{{"error", "bad request"}}));
        return;
    }
    const auto reject_invalid = [&callback]() {
        callback(json_response(drogon::k401Unauthorized, invalid_refresh_token_body()));
    };
    try {
        const std::string old_hash = refresh_token_hash(*refresh_token);
        const auto now = static_cast<int64_t>(std::time(nullptr));
        // 契约 rest §2.1 刷新校验：行存在、未吊销、未过期、token_version 一致、用户存在且
        // 未禁用（全部条件在 Repository::validate_refresh_token 单条 SQL 内判定）。
        const auto owner = repo_->validate_refresh_token(old_hash, now);
        if (!owner.has_value()) {
            reject_invalid();
            return;
        }
        // 新刷新令牌与旧行轮换必须在同一事务内：并发轮换同一令牌只有一个能成功
        const std::string new_token = generate_refresh_token();
        const std::string new_hash = refresh_token_hash(new_token);
        const int64_t refresh_ttl = static_cast<int64_t>(cfg_->refresh_ttl_sec);
        if (!repo_->rotate_refresh_token(old_hash, new_hash, now + refresh_ttl, now)) {
            reject_invalid();
            return;
        }
        // 新访问令牌按当前 token_version 签发（校验时已确认与行 token_version 一致）
        const std::string token =
            jwt_sign(owner->username, cfg_->token_ttl_sec, cfg_->jwt_secret, owner->token_version);
        SPDLOG_INFO("refresh token rotated | user={}", owner->username);
        callback(
            json_response(drogon::k200OK, Json{{"token", token},
                                               {"expires_in", cfg_->token_ttl_sec},
                                               {"refresh_token", new_token},
                                               {"refresh_expires_in", cfg_->refresh_ttl_sec}}));
    } catch (const std::exception& e) {
        // 刷新失败一律 fail-closed 为 invalid_refresh_token（日志不打印令牌 / 哈希值）
        SPDLOG_WARN("refresh token failed | error=\"{}\"", e.what());
        reject_invalid();
    }
}

// ---------------------------------------------------------------------------
// POST /api/auth/logout
// ---------------------------------------------------------------------------

void LoginCtrl::logout(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    const auto refresh_token = parse_refresh_token_body(req);
    if (!refresh_token.has_value()) {
        callback(json_response(drogon::k400BadRequest, Json{{"error", "bad request"}}));
        return;
    }
    try {
        const std::string token_hash = refresh_token_hash(*refresh_token);
        const auto now = static_cast<int64_t>(std::time(nullptr));
        // 与刷新同口径校验：无效 / 已吊销 / 已轮换 / 过期 / 未知一律无副作用，幂等 200
        const auto owner = repo_->validate_refresh_token(token_hash, now);
        if (owner.has_value()) {
            // 契约 rest §2.1：自增 token_version（访问令牌 / WS / 刷新令牌全部失效）、
            // 吊销该用户全部刷新令牌行（含当前行），并踢其 WS 连接下线
            repo_->revoke_user_tokens(owner->user_id);
            repo_->revoke_all_refresh_tokens(owner->username, now);
            notifier_.kick_user(owner->username);
            SPDLOG_INFO("refresh token logged out | user={}", owner->username);
        }
    } catch (const std::exception& e) {
        SPDLOG_WARN("logout failed | error=\"{}\"", e.what());
        callback(error_response(drogon::k500InternalServerError, "logout failed"));
        return;
    }
    callback(json_response(drogon::k200OK, Json{{"ok", true}}));
}

}  // namespace dztrader::webui
