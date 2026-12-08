#include "data_browser_controller.h"

#include "data_browser_registry.h"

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
    const auto parsed = DataBrowserQuery::parse(
        [&req](std::string_view key) { return req->getParameter(std::string(key)); });
    if (!parsed.has_value()) {
        callback(error_response(drogon::k400BadRequest, "bad request"));
        return;
    }
    const DataBrowserQueryResult result = query_->execute(table, *parsed);
    callback(json_response(http_status_of(result.status), result.body));
}

}  // namespace dztrader::webui
