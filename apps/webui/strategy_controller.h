#ifndef DZTRADER_WEBUI_STRATEGY_CONTROLLER_H_
#define DZTRADER_WEBUI_STRATEGY_CONTROLLER_H_

#include <drogon/HttpController.h>
#include <dztrader/platform/process.h>

#include <functional>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

#include "controller_base.h"
#include "process_mirror.h"
#include "repository.h"
#include "shm_writer.h"
#include "strategy_domain_service.h"

namespace dztrader::webui {

/// 策略管理 REST（契约 rest §2.14，issue #1006）：
/// - `GET /api/strategies`（任意已认证用户）：读 `process_config` / `process_status` 镜像，
///   返回 200 `{"items":[...]}`（按 `name` 升序、仅 `category=="strategy"` 条目、含实时状态）；
/// - `POST /api/strategies`（admin）：预校验后分配 request_id、写 `REQUEST_STRATEGY_REGISTER`，
///   返回 202 `{"request_id": <int>}`（结果经 `RTN_STRATEGY_REGISTER` → WS
///   `strategy_register_result` 发给发起用户）；
/// - `PATCH /api/strategies/{id}`（admin）：拒绝不可改字段后写 `SET_PROCESS_CONFIG`
///   （target=策略 ID，config=patch），返回 200 `{"ok":true}`（仅表示已写通道）。
/// - `POST /api/strategies/{id}/start|stop` 与 `DELETE /api/strategies/{id}`（admin）：
///   限定策略类别后写 `REQUEST_PROCESS_CONTROL`（Start/Stop/Remove，target=策略 ID），
///   返回 200 `{"ok":true}`（仅表示已写通道）。
/// 其余子端点（file/config/logs/console）由 #1008–#1013 实现。
class StrategyCtrl : public drogon::HttpController<StrategyCtrl, false>, public ControllerBase {
public:
    StrategyCtrl(std::shared_ptr<Repository> repo,
                 std::shared_ptr<ShmWriter> shm_writer,
                 std::shared_ptr<ProcessMirror> process_mirror,
                 StrategyDomainService& strategy_domain);

    METHOD_LIST_BEGIN
    ADD_METHOD_TO(StrategyCtrl::list, "/api/strategies", drogon::Get);
    ADD_METHOD_TO(StrategyCtrl::create, "/api/strategies", drogon::Post);
    ADD_METHOD_TO(StrategyCtrl::patch, "/api/strategies/{1}", drogon::Patch);
    ADD_METHOD_TO(StrategyCtrl::start, "/api/strategies/{1}/start", drogon::Post);
    ADD_METHOD_TO(StrategyCtrl::stop, "/api/strategies/{1}/stop", drogon::Post);
    ADD_METHOD_TO(StrategyCtrl::remove, "/api/strategies/{1}", drogon::Delete);
    METHOD_LIST_END

    void list(const drogon::HttpRequestPtr& req,
              std::function<void(const drogon::HttpResponsePtr&)>&& callback);
    void create(const drogon::HttpRequestPtr& req,
                std::function<void(const drogon::HttpResponsePtr&)>&& callback);
    void patch(const drogon::HttpRequestPtr& req,
               std::function<void(const drogon::HttpResponsePtr&)>&& callback,
               const std::string& id);
    void start(const drogon::HttpRequestPtr& req,
               std::function<void(const drogon::HttpResponsePtr&)>&& callback,
               const std::string& id);
    void stop(const drogon::HttpRequestPtr& req,
              std::function<void(const drogon::HttpResponsePtr&)>&& callback,
              const std::string& id);
    void remove(const drogon::HttpRequestPtr& req,
                std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                const std::string& id);

private:
    /// 启动 / 停止 / 移除共用流程（契约 rest §2.14）：先 admin 403，再策略类别 404，
    /// 再写通道 503，成功写 `REQUEST_PROCESS_CONTROL` 并返回 200 `{"ok":true}`。
    void dispatch_process_control(const drogon::HttpRequestPtr& req,
                                  std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                                  const std::string& id,
                                  platform::ProcessAction action);

    std::shared_ptr<ShmWriter> shm_writer_;
    std::shared_ptr<ProcessMirror> process_mirror_;
    StrategyDomainService& strategy_domain_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_STRATEGY_CONTROLLER_H_
