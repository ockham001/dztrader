#include "data_browser_controller.h"

#include "data_browser_registry.h"

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <string>
#include <string_view>

namespace dztrader::webui {

namespace {

/// 行查询状态 → HTTP 状态码（契约 rest §2.11.3 错误表；正文由查询对象给）。
drogon::HttpStatusCode http_status_of(DataBrowserQueryStatus status) {
    switch (status) {
        case DataBrowserQueryStatus::Ok:
            return drogon::k200OK;
        case DataBrowserQueryStatus::InvalidTable:
        case DataBrowserQueryStatus::BadRequest:
        case DataBrowserQueryStatus::DeepOffsetForbidden:
            return drogon::k400BadRequest;
        case DataBrowserQueryStatus::QueryFailed:
            return drogon::k500InternalServerError;
        case DataBrowserQueryStatus::QueryTimeout:
            return drogon::k504GatewayTimeout;
    }
    return drogon::k500InternalServerError;
}

/// 删除状态 → HTTP 状态码（契约 rest §2.11.4 错误表；正文由删除对象给）。
drogon::HttpStatusCode http_status_of(DataBrowserDeleteStatus status) {
    switch (status) {
        case DataBrowserDeleteStatus::Ok:
            return drogon::k200OK;
        case DataBrowserDeleteStatus::InvalidTable:
        case DataBrowserDeleteStatus::InvalidRows:
        case DataBrowserDeleteStatus::TooManyRows:
            return drogon::k400BadRequest;
        case DataBrowserDeleteStatus::StoreUnavailable:
            return drogon::k503ServiceUnavailable;
        case DataBrowserDeleteStatus::DeleteFailed:
            return drogon::k500InternalServerError;
    }
    return drogon::k500InternalServerError;
}

}  // namespace

void DataBrowserCtrl::get_tables(const drogon::HttpRequestPtr& req,
                                 std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    (void)req;  // 认证由 JWT advice 处理；本端点无参数、不打开库（契约 rest §2.11.2）。
    callback(json_response(drogon::k200OK, data_browser_tables_body()));
}

void DataBrowserCtrl::get_rows(const drogon::HttpRequestPtr& req,
                               std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                               const std::string& table) {
    if (!query_) {
        // 装配缺失（测试/异常装配）：真错误而非降级——契约 §2.11.3 的 500 只表达查询失败，
        // 不把「服务端没接好」伪装成「库不可用」。
        SPDLOG_ERROR("data browser query not wired | table={}", table);
        callback(json_response(drogon::k500InternalServerError,
                               nlohmann::json{{"error", "query failed"}}));
        return;
    }
    // 参数校验的唯一实现在查询对象（契约 rest §2.11.3）：非法 → 400 且无 code。
    // 正文复用查询层的同一份定义（`data_browser_bad_request_body`），不在此手写第二份。
    const auto parsed = DataBrowserQuery::parse(
        [&req](std::string_view key) { return req->getParameter(std::string(key)); });
    if (!parsed.has_value()) {
        callback(json_response(drogon::k400BadRequest, data_browser_bad_request_body()));
        return;
    }
    const DataBrowserQueryResult result = query_->execute(table, *parsed);
    callback(json_response(http_status_of(result.status), result.body));
}

void DataBrowserCtrl::post_delete_rows(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& table) {
    // 操作人来自 JWT advice 写入的 `user_id` attribute；缺失 / 空串 = 未认证身份（`unknown`）。
    std::string user = "unknown";
    if (req->getAttributes()->find("user_id")) {
        const std::string user_id = req->getAttributes()->get<std::string>("user_id");
        if (!user_id.empty()) {
            user = user_id;
        }
    }
    // 契约 rest §2.11.4：删除端点**仅 admin**（读端点不判权限，行为一字不变）。
    // `repo_` 空时 is_admin 会解引用空指针，故先短路（装配缺失按非 admin 处理）。
    if (repo_ == nullptr || !is_admin(req)) {
        // table 是 URL 路径段（未进注册表白名单），日志里按自由文本加引号，
        // 避免含空格 / 等号的值破坏 `prose | k=v` 行结构（审查 finding）。
        SPDLOG_WARN("data browser delete forbidden | table=\"{}\" user={} code=admin_required",
                    table, user);
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    if (!deleter_) {
        // 装配缺失（测试/异常装配）：真错误而非降级（与 get_rows 的 query_ 空处理同型）。
        SPDLOG_ERROR("data browser delete not wired | table=\"{}\"", table);
        callback(
            json_response(drogon::k500InternalServerError,
                          nlohmann::json{{"error", "delete failed"}, {"code", "delete_failed"}}));
        return;
    }
    const DataBrowserDeleteResult result = deleter_->execute(table, std::string(req->body()), user);
    callback(json_response(http_status_of(result.status), result.body));
}

}  // namespace dztrader::webui
