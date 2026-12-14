#ifndef DZTRADER_WEBUI_DATA_IMPORT_CONTROLLER_H_
#define DZTRADER_WEBUI_DATA_IMPORT_CONTROLLER_H_

/**
 * @file data_import_controller.h
 * @brief 第三方导入 REST（《帧契约：rest》§2.12）：提供商配置读写 / 创建批次 / 批量列表 /
 *        详情与预览 / 提交 / 取消（#821 批次组 + #822 配置组）
 *
 * 端点组（契约 §2.12 是端点名、请求响应形状、状态码的唯一真相源）：
 * - `GET  /api/data-import/providers`（**仅 admin**）：提供商目录 + 当前配置（凭据脱敏）；
 * - `PUT  /api/data-import/providers/{provider}`（**仅 admin**）：写配置（字段级 merge）；
 * - `POST /api/data-import/batches`（**仅 admin**）：创建批次并触发取数 → 202；
 * - `GET  /api/data-import/batches`（已认证，**仅本人批次**）：最近批次列表；
 * - `GET  /api/data-import/batches/{id}`（已认证，**仅属主**）：批次详情，`ready` 时附预览；
 * - `POST /api/data-import/batches/{id}/commit`（**仅 admin + 属主**）：提交暂存；
 * - `POST /api/data-import/batches/{id}/cancel`（**仅 admin + 属主**）：取消（只删暂存）。
 *
 * 权限：沿用既有「全局统一鉴权（JWT pre-handling advice）+ handler 内判 admin」模式，
 * 不另起一套鉴权。批次读端点不判 admin（认证由 advice 层保证），但**属主边界在服务内**
 * （#838：列表只回本人批次、详情 / 提交 / 取消非属主一律 403 `batch_not_owned`）；写端点
 * 与**配置读端点**在 handler 内判 admin（配置读返回凭据的脱敏投影，契约 §2.12 明确仅
 * admin），非 admin → 403 `{"error":"admin required","code":"admin_required"}`。
 *
 * 线程：handler 只做参数转交与响应映射；业务（含子进程与配置文件落盘）在
 * {@link DataImportService} 内编排，spawn 的结果经完成回调回到本线程后再回 HTTP（不在
 * IO 线程阻塞等待子进程）。
 */

#include <drogon/HttpController.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "controller_base.h"
#include "data_import_service.h"
#include "repository.h"

namespace dztrader::webui {

/// 第三方导入 REST（契约 rest §2.12）。
class DataImportCtrl : public drogon::HttpController<DataImportCtrl, false>, public ControllerBase {
public:
    /// @param repo 用户数据源（写端点的 admin 判定）
    /// @param service 导入领域服务（nullptr = 未装配 → 500，不降级成功）
    DataImportCtrl(std::shared_ptr<Repository> repo, std::shared_ptr<DataImportService> service)
        : ControllerBase(std::move(repo)),
          service_(std::move(service)) {}

    METHOD_LIST_BEGIN
    ADD_METHOD_TO(DataImportCtrl::get_providers, "/api/data-import/providers", drogon::Get);
    ADD_METHOD_TO(DataImportCtrl::put_provider, "/api/data-import/providers/{1}", drogon::Put);
    ADD_METHOD_TO(DataImportCtrl::post_create_batch, "/api/data-import/batches", drogon::Post);
    ADD_METHOD_TO(DataImportCtrl::get_batches, "/api/data-import/batches", drogon::Get);
    ADD_METHOD_TO(DataImportCtrl::get_batch, "/api/data-import/batches/{1}", drogon::Get);
    ADD_METHOD_TO(DataImportCtrl::post_commit, "/api/data-import/batches/{1}/commit", drogon::Post);
    ADD_METHOD_TO(DataImportCtrl::post_cancel, "/api/data-import/batches/{1}/cancel", drogon::Post);
    METHOD_LIST_END

    /// GET `/api/data-import/providers`（**仅 admin**，契约 §2.12.1）：200
    /// `{"providers":[{id,name,status,config,config_error,sdk_version,product_classes,
    /// disabled_product_classes,exchanges,scopes,modes}]}`；`status` 是三档服务端事实
    /// `configured` / `unconfigured` / `corrupt`（前端不推导）；`config` 为 null 或
    /// `{token:"****",endpoint}`；`config_error` 仅 `corrupt` 非 null（路径 + 解析 / 字段
    /// 类型错误说明，不含 token）。配置损坏**不**让端点失败（只体现在条目上）；500
    /// `provider_config_failed` 仅服务端装配错误。
    void get_providers(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// PUT `/api/data-import/providers/{provider}`（**仅 admin**，契约 §2.12.1）：
    /// body `{"token":"…","endpoint":"host:port"}`，字段级 merge、`token` 缺失 / 空串 /
    /// `"****"` = 保留旧值。200 `{"ok":true,"config":{…},"status":"configured"}`（保存
    /// 校验保证成功保存后恒 configured）；400 `invalid_provider` / 无 code 的
    /// `bad request`；500 `provider_config_failed`（读写失败，旧配置不变）。
    void put_provider(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                      const std::string& provider);

    /// POST `/api/data-import/batches`：body 形如
    /// `{"provider":"gm","product_classes":["futures"],"exchanges":["CZCE"],
    ///   "scope":{"kind":"latest"},"mode":"fill_gaps"}`（契约 §2.12.2）。
    /// - 202：`{"batch_id","status":"fetching","created_at","poll_after_ms"}`；
    /// - 400 无 code / `invalid_import_request`；403 `admin_required`；
    /// - 409 `provider_not_configured`；502 `provider_spawn_failed`；503 `staging_unavailable`。
    void post_create_batch(const drogon::HttpRequestPtr& req,
                           std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// GET `/api/data-import/batches?limit=N`（默认 20、上限 100；倒序）：
    /// 200 `{"batches":[{"batch_id","provider","status","mode","created_at","updated_at"}]}`。
    void get_batches(const drogon::HttpRequestPtr& req,
                     std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// GET `/api/data-import/batches/{batch_id}`：200
    /// `{"batch":{...,"summary":...|null,"failure":...|null},"preview":{...}}`（`preview`
    /// 只在 `ready` 时出现）；404 `batch_not_found`；503 `staging_unavailable` /
    /// `store_unavailable`（预览需要读合约表）。
    void get_batch(const drogon::HttpRequestPtr& req,
                   std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                   const std::string& batch_id);

    /// POST `/api/data-import/batches/{batch_id}/commit`：body `{"market_version":"…"}`
    /// （契约 §2.12.4）。三种失败语义：400 / 404 / 409 / 500 `commit_rolled_back` /
    /// 503 / 504 `commit_unconfirmed` / 409 `batch_busy`。
    void post_commit(const drogon::HttpRequestPtr& req,
                     std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                     const std::string& batch_id);

    /// POST `/api/data-import/batches/{batch_id}/cancel`：200
    /// `{"batch_id","status":"discarded","discarded_rows":N}`（契约 §2.12.5）。
    void post_cancel(const drogon::HttpRequestPtr& req,
                     std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                     const std::string& batch_id);

private:
    /// 写端点 / 配置读端点的统一前置：admin 判定 + 操作人提取（`nullopt` = 拒绝，已回调 403）。
    ///
    /// 这是本控制器内 admin 判定的**唯一调用点**：七个 handler 里五个需要 admin（三个批次
    /// 写端点 + 两个提供商配置端点，配置读也仅 admin），避免五份「取 user_id + 调 is_admin
    /// + 拼 403」的复制。
    std::optional<std::string> require_admin(
        const drogon::HttpRequestPtr& req,
        const std::function<void(const drogon::HttpResponsePtr&)>& callback);

    std::shared_ptr<DataImportService> service_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_DATA_IMPORT_CONTROLLER_H_
