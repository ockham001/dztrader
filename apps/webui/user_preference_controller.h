#ifndef DZTRADER_WEBUI_USER_PREFERENCE_CONTROLLER_H_
#define DZTRADER_WEBUI_USER_PREFERENCE_CONTROLLER_H_

/**
 * @file user_preference_controller.h
 * @brief 按用户偏好 REST（《帧契约：rest》§2.13；#859 / ADR 0084）
 *
 * 端点组（契约 §2.13 是端点名、响应形状与状态码的唯一真相源）：
 * - `GET /api/user/preferences/{key}`（任意已认证用户）：读取当前用户的已登记偏好键，
 *   不存在也是 200（`value=null`）；
 * - `PUT /api/user/preferences/{key}`（任意已认证用户）：RFC 7386 合并补丁写入，
 *   200 回读投影。
 *
 * 权限：路径里没有用户标识，服务端一律以 **JWT 主体**为键（`user_id` attribute，当前
 * 实现 = 用户名），因此不存在「读别人偏好」的路径。未认证由全局 JWT advice 拦成 401
 * （契约 §1）；handler 内只在 attribute 缺失 / 为空时兜底 401。
 *
 * 线程：服务是同步实现（单条 SQLite 读 + 合并 + 幂等 upsert），handler 只做 `user_id`
 * 提取、调用与状态码映射——业务错误文案由 {@link UserPreferenceService} 构造，handler
 * 不拼文案。dzweb 单 IO 线程下同一 `(user_id, key)` 的写入按到达顺序串行落库
 * （契约 §2.13「冲突与同步语义」）。
 */
#include <drogon/HttpController.h>

#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "controller_base.h"
#include "repository.h"
#include "user_preference_service.h"

namespace dztrader::webui {

/// 按用户偏好 REST（契约 rest §2.13）。
class UserPreferenceCtrl : public drogon::HttpController<UserPreferenceCtrl, false>,
                           public ControllerBase {
public:
    /// @param repo    用户数据源（ControllerBase 的既有依赖；本组端点不判 admin）
    /// @param service 偏好领域服务（nullptr = 未装配 → 500，不降级成功）
    UserPreferenceCtrl(std::shared_ptr<Repository> repo,
                       std::shared_ptr<UserPreferenceService> service)
        : ControllerBase(std::move(repo)),
          service_(std::move(service)) {}

    METHOD_LIST_BEGIN
    ADD_METHOD_TO(UserPreferenceCtrl::get_preference, "/api/user/preferences/{1}", drogon::Get);
    ADD_METHOD_TO(UserPreferenceCtrl::put_preference, "/api/user/preferences/{1}", drogon::Put);
    METHOD_LIST_END

    /// GET `/api/user/preferences/{key}`（契约 §2.13）：200 投影；400
    /// `invalid_preference_key`；500 `preference_store_failed`。
    void get_preference(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                        const std::string& key);

    /// PUT `/api/user/preferences/{key}`（契约 §2.13）：body 是合并补丁；
    /// 200 回读投影；400 无 code / `invalid_preference_key`；500
    /// `preference_store_failed`。
    void put_preference(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                        const std::string& key);

private:
    /// 服务未装配时的契约 500 响应：`{"error":"preference store failed",
    /// "code":"preference_store_failed"}`（契约 §2.13 错误表；装配失败也回同一形状，
    /// 不降级成 200）。业务错误的判定与文案在 service。
    [[nodiscard]] static drogon::HttpResponsePtr store_failed_response();

    std::shared_ptr<UserPreferenceService> service_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_USER_PREFERENCE_CONTROLLER_H_
