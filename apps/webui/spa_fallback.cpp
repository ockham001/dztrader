/**
 * @file spa_fallback.cpp
 * @brief SPA fallback 默认处理器实现（#1106）
 */

#include "spa_fallback.h"

#include <functional>
#include <string>
#include <system_error>
#include <utility>

namespace dztrader::webui {
namespace {

constexpr const char* kApiNotFoundBody = R"({"error":"not found"})";
constexpr const char* kNotFoundBody = "not found";
constexpr const char* kFrontendNotBuiltBody = "frontend not built";

/// 构造 404 纯文本响应。
drogon::HttpResponsePtr make_text_404(const char* body) {
    auto resp = drogon::HttpResponse::newHttpResponse();
    resp->setStatusCode(drogon::k404NotFound);
    resp->setContentTypeString("text/plain");
    resp->setBody(body);
    return resp;
}

/// API 路径判定：`/api` 本身或 `/api/` 前缀。
bool is_api_path(const std::string& path) { return path == "/api" || path.starts_with("/api/"); }

/// 路径最后一段（最后一个 `/` 之后）是否含 `.`（带扩展名的静态资源形状）。
bool has_extension(const std::string& path) {
    const auto slash = path.rfind('/');
    const std::string last_segment = slash == std::string::npos ? path : path.substr(slash + 1);
    return last_segment.find('.') != std::string::npos;
}

}  // namespace

SpaFallbackHandler make_spa_fallback_handler(std::filesystem::path frontend_dist) {
    return [frontend_dist = std::move(frontend_dist)](
               const drogon::HttpRequestPtr& req,
               std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
        const std::string& path = req->getPath();
        // 1. API 路径（任意方法）保持 JSON 404，不被 index.html 吞掉
        if (is_api_path(path)) {
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setStatusCode(drogon::k404NotFound);
            resp->setContentTypeString("application/json");
            resp->setBody(kApiNotFoundBody);
            callback(resp);
            return;
        }
        // 2. 带扩展名的静态资源路径不返回 index.html
        if (has_extension(path)) {
            callback(make_text_404(kNotFoundBody));
            return;
        }
        // 3. 只回退 GET（旧 fallback 只注册了 GET）
        if (req->method() != drogon::Get) {
            callback(make_text_404(kNotFoundBody));
            return;
        }
        // 4. GET 前端路由：回退 index.html；前端未构建则 404（保留 api-only 模式行为）
        const auto index = frontend_dist / "index.html";
        std::error_code ec;
        if (std::filesystem::exists(index, ec)) {
            callback(drogon::HttpResponse::newFileResponse(index.string()));
        } else {
            callback(make_text_404(kFrontendNotBuiltBody));
        }
    };
}

}  // namespace dztrader::webui
