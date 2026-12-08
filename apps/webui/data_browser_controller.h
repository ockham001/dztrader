#ifndef DZTRADER_WEBUI_DATA_BROWSER_CONTROLLER_H_
#define DZTRADER_WEBUI_DATA_BROWSER_CONTROLLER_H_

/**
 * @file data_browser_controller.h
 * @brief 数据浏览器 REST（契约 rest §2.11）：只读直查行情库四张可浏览表。
 *
 * 两个端点：
 * - `GET /api/data-browser/tables`：表清单（编译期注册表，**不打开库**、无降级体）；
 * - `GET /api/data-browser/tables/{table}/rows`：行查询（offset / limit / sort / dir / filters；
 *   库不可用走 200 降级）。
 *
 * 权限：两个读端点对**所有已认证用户**可读——认证在 JWT advice 层完成，handler 内不判
 * 权限（与 §2.9 读端点同型）。删除端点（§2.11.4）不在本票范围（#700）。
 *
 * 不继承 `ControllerBase`：基类携带 `Repository`（用户数据源 + admin 判定），而本票只有两个
 * 读端点、不需要角色判断；空 `Repository` 只会留下 `is_admin()` 的空指针地雷。#700 的删除
 * 端点需要 admin 时再按当时的依赖形态引入。
 *
 * 线程：drogon 固定单 IO 线程、同步只读查询（每请求独立只读连接 + 200 ms busy 档），
 * 与 §2.9 读路径同型；无共享可变状态。
 */

#include <drogon/HttpController.h>

#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "data_browser_query.h"

namespace dztrader::webui {

/// 数据浏览器 REST（契约 rest §2.11.2 / §2.11.3）。
class DataBrowserCtrl : public drogon::HttpController<DataBrowserCtrl, false> {
public:
    /// @param query 行情库行查询（只读直查；nullptr = 未装配 → 行查询回 500 query failed）
    explicit DataBrowserCtrl(std::shared_ptr<DataBrowserQuery> query)
        : query_(std::move(query)) {}

    METHOD_LIST_BEGIN
    ADD_METHOD_TO(DataBrowserCtrl::get_tables, "/api/data-browser/tables", drogon::Get);
    ADD_METHOD_TO(DataBrowserCtrl::get_rows, "/api/data-browser/tables/{1}/rows", drogon::Get);
    METHOD_LIST_END

    /// GET `/api/data-browser/tables`：200 `{"tables":[...]}`（契约 §2.11.2；无 available 字段）。
    void get_tables(const drogon::HttpRequestPtr& req,
                    std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// GET `/api/data-browser/tables/{table}/rows`：参数 `offset`（默认 0，≥ 0）、
    /// `limit`（默认 200，1..1000）、`sort`（列名，缺省 = 业务键）、`dir`（asc / desc，仅在给出
    /// `sort` 时生效）、`filters`（URL 编码 JSON 数组，缺省或空数组 = 无过滤；多列 AND）。
    /// - 200：`{"available":true,"total":N,"items":[...]}`，或降级
    ///   `{"available":false,"reason":<code>}`（只有两个键）；
    /// - 400：`invalid_table` / `bad request`（无 code）/ `deep_offset_forbidden`；
    /// - 500：`query failed`；504：`query_timeout`（契约 rest §2.11.3 错误表）。
    void get_rows(const drogon::HttpRequestPtr& req,
                  std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                  const std::string& table);

private:
    std::shared_ptr<DataBrowserQuery> query_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_DATA_BROWSER_CONTROLLER_H_
