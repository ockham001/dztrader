#ifndef DZTRADER_WEBUI_AUTH_CONTROLLER_H_
#define DZTRADER_WEBUI_AUTH_CONTROLLER_H_

#include <drogon/HttpController.h>
#include <nlohmann/json.hpp>
#include <memory>
#include "config.h"
#include "repository.h"
#include "controller_base.h"
#include "data_change_notifier.h"

namespace dztrader::webui {

class LoginCtrl : public drogon::HttpController<LoginCtrl, false>, public ControllerBase {
public:
    LoginCtrl(std::shared_ptr<WebuiConfig> cfg,
              std::shared_ptr<Repository> repo,
              DataChangeNotifier& notifier)
        : ControllerBase(std::move(repo)),
          cfg_(std::move(cfg)),
          notifier_(notifier) {}

    METHOD_LIST_BEGIN
    ADD_METHOD_TO(LoginCtrl::login, "/api/login", drogon::Post);
    ADD_METHOD_TO(LoginCtrl::refresh, "/api/auth/refresh", drogon::Post);
    ADD_METHOD_TO(LoginCtrl::logout, "/api/auth/logout", drogon::Post);
    METHOD_LIST_END

    void login(const drogon::HttpRequestPtr& req,
               std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// POST /api/auth/refresh: 用刷新令牌换新访问令牌并原子轮换刷新令牌
    /// （契约 rest §2.1；免 Bearer，全局 JWT advice 跳过路径）
    void refresh(const drogon::HttpRequestPtr& req,
                 std::function<void(const drogon::HttpResponsePtr&)>&& callback);

    /// POST /api/auth/logout: 有效刷新令牌时吊销该用户全部会话并踢 WS，幂等 200
    /// （契约 rest §2.1；免 Bearer，全局 JWT advice 跳过路径）
    void logout(const drogon::HttpRequestPtr& req,
                std::function<void(const drogon::HttpResponsePtr&)>&& callback);

private:
    std::shared_ptr<WebuiConfig> cfg_;
    DataChangeNotifier& notifier_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_AUTH_CONTROLLER_H_
