/**
 * @file data_import_controller.cpp
 * @brief 第三方导入 REST handler（《帧契约：rest》§2.12；#821）
 */
#include "data_import_controller.h"

#include <spdlog/spdlog.h>

#include <nlohmann/json.hpp>

#include <string>
#include <utility>

namespace dztrader::webui {

namespace {

/// 领域结论 → HTTP 状态码（契约 §2.12 各端点错误表的唯一映射处；正文由服务给）。
///
/// 映射本身刻意集中在一个 switch：分散到五个 handler 里时，「同一个 code 在不同端点用了
/// 不同状态码」这种漂移只会被前端发现（契约 §1：前端只认 code，但状态码仍是契约的一部）。
drogon::HttpStatusCode http_status_of(ImportEndpointStatus status) {
    switch (status) {
        case ImportEndpointStatus::Ok:
            return drogon::k200OK;
        case ImportEndpointStatus::Accepted:
            return drogon::k202Accepted;
        case ImportEndpointStatus::BadRequest:
        case ImportEndpointStatus::InvalidImportRequest:
        case ImportEndpointStatus::InvalidBatchState:
        case ImportEndpointStatus::InvalidProvider:
            return drogon::k400BadRequest;
        case ImportEndpointStatus::NotFound:
            return drogon::k404NotFound;
        case ImportEndpointStatus::NotOwned:
            // 契约 §2.12「批次属主与可见性」：非属主（含 CLI / 遗留无属主批次）一律 403。
            return drogon::k403Forbidden;
        case ImportEndpointStatus::ProviderNotConfigured:
        case ImportEndpointStatus::BatchBusy:
        case ImportEndpointStatus::PreviewStale:
            return drogon::k409Conflict;
        case ImportEndpointStatus::ProviderSpawnFailed:
            return drogon::k502BadGateway;
        case ImportEndpointStatus::StagingUnavailable:
        case ImportEndpointStatus::StoreUnavailable:
            return drogon::k503ServiceUnavailable;
        case ImportEndpointStatus::CommitRolledBack:
        case ImportEndpointStatus::DiscardFailed:
        case ImportEndpointStatus::InternalError:
        case ImportEndpointStatus::CommitUnconfirmedNoExit:
        case ImportEndpointStatus::ProviderConfigFailed:
            return drogon::k500InternalServerError;
        case ImportEndpointStatus::CommitUnconfirmed:
            return drogon::k504GatewayTimeout;
    }
    return drogon::k500InternalServerError;
}

/// 已认证用户（JWT advice 写入的 `user_id` attribute；缺失 = `unknown`，只进日志与审计）。
[[nodiscard]] std::string authenticated_user(const drogon::HttpRequestPtr& req) {
    if (!req->getAttributes()->find("user_id")) {
        return "unknown";
    }
    const std::string user_id = req->getAttributes()->get<std::string>("user_id");
    return user_id.empty() ? "unknown" : user_id;
}

}  // namespace

std::optional<std::string> DataImportCtrl::require_admin(
    const drogon::HttpRequestPtr& req,
    const std::function<void(const drogon::HttpResponsePtr&)>& callback) {
    const std::string user = authenticated_user(req);
    if (repo_ == nullptr || !is_admin(req)) {
        SPDLOG_WARN("data import forbidden | user={} code=admin_required", user);
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return std::nullopt;
    }
    return user;
}

void DataImportCtrl::get_providers(const drogon::HttpRequestPtr& req,
                                   std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    if (service_ == nullptr) {
        SPDLOG_ERROR("data import service not wired | endpoint=providers");
        callback(json_response(drogon::k500InternalServerError,
                               nlohmann::json{{"error", "provider config failed"},
                                              {"code", "provider_config_failed"}}));
        return;
    }
    // 配置读也仅 admin（契约 §2.12：返回凭据的脱敏投影，凭据仅 admin 可见）
    if (const std::optional<std::string> user = require_admin(req, callback); !user.has_value()) {
        return;
    }
    service_->list_providers([callback = std::move(callback)](ImportEndpointResult result) mutable {
        callback(json_response(http_status_of(result.status), result.body));
    });
}

void DataImportCtrl::put_provider(const drogon::HttpRequestPtr& req,
                                  std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                                  const std::string& provider) {
    if (service_ == nullptr) {
        SPDLOG_ERROR("data import service not wired | endpoint=provider_config");
        callback(json_response(drogon::k500InternalServerError,
                               nlohmann::json{{"error", "provider config failed"},
                                              {"code", "provider_config_failed"}}));
        return;
    }
    const std::optional<std::string> user = require_admin(req, callback);
    if (!user.has_value()) {
        return;
    }
    service_->update_provider(
        provider, std::string(req->body()), *user,
        [callback = std::move(callback)](ImportEndpointResult result) mutable {
            callback(json_response(http_status_of(result.status), result.body));
        });
}

void DataImportCtrl::post_create_batch(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    if (service_ == nullptr) {
        SPDLOG_ERROR("data import service not wired | endpoint=create_batch");
        callback(json_response(drogon::k500InternalServerError,
                               nlohmann::json{{"error", "import failed"}}));
        return;
    }
    const std::optional<std::string> user = require_admin(req, callback);
    if (!user.has_value()) {
        return;
    }
    service_->create_batch(std::string(req->body()), *user,
                           [callback = std::move(callback)](ImportEndpointResult result) mutable {
                               callback(json_response(http_status_of(result.status), result.body));
                           });
}

void DataImportCtrl::get_batches(const drogon::HttpRequestPtr& req,
                                 std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    if (service_ == nullptr) {
        SPDLOG_ERROR("data import service not wired | endpoint=list_batches");
        callback(json_response(drogon::k500InternalServerError,
                               nlohmann::json{{"error", "import failed"}}));
        return;
    }
    // 列表只返回当前用户创建的批次（服务端 SQL 过滤；契约 §2.12.3，#838）。
    service_->list_batches(req->getParameter("limit"), authenticated_user(req),
                           [callback = std::move(callback)](ImportEndpointResult result) mutable {
                               callback(json_response(http_status_of(result.status), result.body));
                           });
}

void DataImportCtrl::get_batch(const drogon::HttpRequestPtr& req,
                               std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                               const std::string& batch_id) {
    if (service_ == nullptr) {
        SPDLOG_ERROR("data import service not wired | endpoint=get_batch");
        callback(json_response(drogon::k500InternalServerError,
                               nlohmann::json{{"error", "import failed"}}));
        return;
    }
    // 读端点不判 admin（JWT advice 层保证已认证），属主过滤在服务内（契约 §2.12.3，#838）。
    service_->get_batch(batch_id, authenticated_user(req),
                        [callback = std::move(callback)](ImportEndpointResult result) mutable {
                            callback(json_response(http_status_of(result.status), result.body));
                        });
}

void DataImportCtrl::post_commit(const drogon::HttpRequestPtr& req,
                                 std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                                 const std::string& batch_id) {
    if (service_ == nullptr) {
        SPDLOG_ERROR("data import service not wired | endpoint=commit");
        callback(json_response(drogon::k500InternalServerError,
                               nlohmann::json{{"error", "import failed"}}));
        return;
    }
    const std::optional<std::string> user = require_admin(req, callback);
    if (!user.has_value()) {
        return;
    }
    service_->commit(batch_id, std::string(req->body()), *user,
                     [callback = std::move(callback)](ImportEndpointResult result) mutable {
                         callback(json_response(http_status_of(result.status), result.body));
                     });
}

void DataImportCtrl::post_cancel(const drogon::HttpRequestPtr& req,
                                 std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                                 const std::string& batch_id) {
    if (service_ == nullptr) {
        SPDLOG_ERROR("data import service not wired | endpoint=cancel");
        callback(json_response(drogon::k500InternalServerError,
                               nlohmann::json{{"error", "import failed"}}));
        return;
    }
    const std::optional<std::string> user = require_admin(req, callback);
    if (!user.has_value()) {
        return;
    }
    service_->cancel(batch_id, *user,
                     [callback = std::move(callback)](ImportEndpointResult result) mutable {
                         callback(json_response(http_status_of(result.status), result.body));
                     });
}

}  // namespace dztrader::webui
