/**
 * @file user_preference_controller.cpp
 * @brief 按用户偏好 REST handler（《帧契约：rest》§2.13；#859）
 */
#include "user_preference_controller.h"

#include <spdlog/spdlog.h>

#include <optional>

namespace dztrader::webui {

namespace {

/// 领域结论 → HTTP 状态码（契约 §2.13 错误表的唯一映射处；正文由 service 给）。
drogon::HttpStatusCode http_status_of(PreferenceStatus status) {
    switch (status) {
        case PreferenceStatus::Ok:
            return drogon::k200OK;
        case PreferenceStatus::BadRequest:
        case PreferenceStatus::InvalidKey:
            return drogon::k400BadRequest;
        case PreferenceStatus::StoreFailed:
            return drogon::k500InternalServerError;
    }
    // 不可达（-Wswitch + -Werror 会让新增枚举值在编译期暴露）；兜底按存储失败处理。
    return drogon::k500InternalServerError;
}

/// 已认证用户（JWT advice 写入的 `user_id` attribute）：缺失 / 空 → `nullopt` → 401。
///
/// 正常流量不会走到 401 分支（全局 JWT pre-handling advice 已拦截）；这里是 handler 的
/// 兜底，避免直接调用 / advice 配置漂移时拿空字符串去查别人的偏好行。
[[nodiscard]] std::optional<std::string> authenticated_user(const drogon::HttpRequestPtr& req) {
    if (!req->getAttributes()->find("user_id")) {
        return std::nullopt;
    }
    std::string user_id = req->getAttributes()->get<std::string>("user_id");
    if (user_id.empty()) {
        return std::nullopt;
    }
    return user_id;
}

}  // namespace

drogon::HttpResponsePtr UserPreferenceCtrl::store_failed_response() {
    return json_response(
        drogon::k500InternalServerError,
        nlohmann::json{{"error", "preference store failed"}, {"code", "preference_store_failed"}});
}

void UserPreferenceCtrl::get_preference(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& key) {
    if (service_ == nullptr) {
        SPDLOG_ERROR("user preference service not wired | endpoint=get");
        callback(store_failed_response());
        return;
    }
    const std::optional<std::string> user_id = authenticated_user(req);
    if (!user_id.has_value()) {
        SPDLOG_WARN("user preference request unauthenticated | endpoint=get");
        callback(error_response(drogon::k401Unauthorized, "unauthorized"));
        return;
    }
    const PreferenceResult result = service_->get(*user_id, key);
    callback(json_response(http_status_of(result.status), result.body));
}

void UserPreferenceCtrl::put_preference(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& key) {
    if (service_ == nullptr) {
        SPDLOG_ERROR("user preference service not wired | endpoint=put");
        callback(store_failed_response());
        return;
    }
    const std::optional<std::string> user_id = authenticated_user(req);
    if (!user_id.has_value()) {
        SPDLOG_WARN("user preference request unauthenticated | endpoint=put");
        callback(error_response(drogon::k401Unauthorized, "unauthorized"));
        return;
    }
    const PreferenceResult result = service_->put(*user_id, key, std::string(req->body()));
    callback(json_response(http_status_of(result.status), result.body));
}

}  // namespace dztrader::webui
