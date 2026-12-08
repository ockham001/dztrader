#ifndef DZTRADER_WEBUI_DATA_BROWSER_CONTROLLER_H_
#define DZTRADER_WEBUI_DATA_BROWSER_CONTROLLER_H_

/**
 * @file data_browser_controller.h
 * @brief 数据浏览器 REST（契约 rest §2.11）：只读直查行情库四张可浏览表 + admin 删除行。
 *
 * 三个端点：
 * - `GET /api/data-browser/tables`：表清单（编译期注册表，**不打开库**、无降级体）；
 * - `GET /api/data-browser/tables/{table}/rows`：行查询（offset / limit / sort / dir / filters；
 *   库不可用走 200 降级）；
 * - `POST /api/data-browser/tables/{table}/rows/delete`：删除行（**仅 admin**；单事务、
 *   不降级、不广播，契约 §2.11.4）。
 *
 * 权限（契约 §2.11）：两个读端点对**所有已认证用户**可读——认证在 JWT advice 层完成，
 * handler 内不判权限（与 §2.9 读端点同型）。删除端点仅 admin，非 admin → 403
 * `{"error":"admin required","code":"admin_required"}`；该判断只在删除 handler 内，
 * 读端点的行为与权限判断一字不变。admin 判定需要 `Repository`，故本类继承 `ControllerBase`。
 *
 * 线程：drogon 固定单 IO 线程、同步查询/删除（每请求独立连接），与 §2.9 路径同型；
 * 无共享可变状态。
 */

#include <drogon/HttpController.h>

#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "controller_base.h"
#include "data_browser_delete.h"
#include "data_browser_query.h"
#include "repository.h"

namespace dztrader::webui {

/// 数据浏览器 REST（契约 rest §2.11.2 / §2.11.3 / §2.11.4）。
class DataBrowserCtrl : public drogon::HttpController<DataBrowserCtrl, false>,
                        public ControllerBase {
public:
    /// @param repo 用户数据源（删除端点的 admin 判定；读端点不使用）
    /// @param query 行情库行查询（只读直查；nullptr = 未装配 → 行查询回 500 query failed）
    /// @param deleter 行情库删除行（写路径；nullptr = 未装配 → 删除回 500 delete_failed）
    DataBrowserCtrl(std::shared_ptr<Repository> repo,
                    std::shared_ptr<DataBrowserQuery> query,
                    std::shared_ptr<DataBrowserDelete> deleter)
        : ControllerBase(std::move(repo)),
          query_(std::move(query)),
          deleter_(std::move(deleter)) {}

    METHOD_LIST_BEGIN
    ADD_METHOD_TO(DataBrowserCtrl::get_tables, "/api/data-browser/tables", drogon::Get);
    ADD_METHOD_TO(DataBrowserCtrl::get_rows, "/api/data-browser/tables/{1}/rows", drogon::Get);
    ADD_METHOD_TO(DataBrowserCtrl::post_delete_rows,
                  "/api/data-browser/tables/{1}/rows/delete",
                  drogon::Post);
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

    /// POST `/api/data-browser/tables/{table}/rows/delete`：body `{"rows":[{<业务键>:值}, ...]}`
    /// （≤ 1,000 行，集合语义）。**仅 admin**（非 admin / 无用户身份 → 403 admin_required）。
    /// - 200：`{"deleted":N}`（N 可为 0，不是错误）；
    /// - 400：`invalid_table` / `invalid_rows` / `too_many_rows`；
    /// - 503：`{"error":"market db unavailable","code":"store_unavailable","reason":<code>}`
    ///   （不降级、不建库）；500：`delete failed`（契约 rest §2.11.4 错误表）。
    void post_delete_rows(const drogon::HttpRequestPtr& req,
                          std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                          const std::string& table);

private:
    std::shared_ptr<DataBrowserQuery> query_;
    std::shared_ptr<DataBrowserDelete> deleter_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_DATA_BROWSER_CONTROLLER_H_
