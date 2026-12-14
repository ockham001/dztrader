#ifndef DZTRADER_WEBUI_USER_PREFERENCE_SERVICE_H_
#define DZTRADER_WEBUI_USER_PREFERENCE_SERVICE_H_

/**
 * @file user_preference_service.h
 * @brief 按用户偏好领域服务（《帧契约：rest》§2.13；ADR 0084）
 *
 * 表 / 形状错误的**唯一裁决处**：controller 只做 `user_id` 提取、调用与状态码映射，
 * 不拼业务错误文案。读 / 写都是同步的（单条 SQLite 读 + RFC 7386 合并 + 幂等 upsert），
 * dzweb 单 IO 线程下同一 `(user_id, key)` 的写入按到达顺序串行落库（契约 §2.13
 * 「冲突与同步语义」：无 If-Match、最后写入者赢、不广播 `data_changed`）。
 */
#include <nlohmann/json.hpp>

#include <cstdint>
#include <memory>
#include <string>

#include "repository.h"

namespace dztrader::webui {

/// 已登记偏好键：交易数据页列状态（契约 rest §2.13 / §4「列定制」）。
inline constexpr const char* kTableColumnStatePreferenceKey = "table-column-state";

/// `table-column-state` 的当前结构版本号：由服务端按已登记键维护，写入时落库；
/// GET 无行时也返回它（客户端据此区分「空配置」与「旧版本结构」）。
inline constexpr int64_t kTableColumnStatePreferenceVersion = 1;

/// 偏好领域的结论（controller 映射为 HTTP 状态码，契约 §2.13 错误表）。
enum class PreferenceStatus {
    Ok,           ///< 200：body 为 GET / PUT 的回读投影
    BadRequest,   ///< 400 `{"error":"bad request"}`（无 code：body / 形状 / 上限失败）
    InvalidKey,   ///< 400 `{"error":"invalid preference key","code":"invalid_preference_key"}`
    StoreFailed,  ///< 500 `{"error":"preference store failed","code":"preference_store_failed"}`
};

/// 领域结果：`status` 决定状态码，`body` 是契约响应体（错误文案只在这里构造）。
struct PreferenceResult {
    PreferenceStatus status;
    nlohmann::json body;
};

/// 按用户的通用键值偏好存储（契约 rest §2.13）。
class UserPreferenceService {
public:
    /// @param repo platform.db 仓储（nullptr = 未装配：每次调用回 500 `store_failed`，不抛；
    ///             正常装配由 `main.cpp` 保证）
    explicit UserPreferenceService(std::shared_ptr<Repository> repo);

    UserPreferenceService(const UserPreferenceService&) = delete;
    UserPreferenceService& operator=(const UserPreferenceService&) = delete;

    /// GET 语义：无行 → `value=null` / `updated_at=null` / `version`=当前结构版本；
    /// 有行 → 原样返回存储值与**存储的**版本号（行版本落后不代客户端迁移）；
    /// 已存 `value_json` 损坏（非法 JSON / 非对象）→ 500，不静默回落空配置。
    /// @param user_id JWT 主体（当前实现 = 用户名）
    PreferenceResult get(const std::string& user_id, const std::string& key);

    /// PUT 语义：`body` 必须是 JSON 对象，作为该偏好值的 RFC 7386 合并补丁写入；
    /// 200 回读投影（`value` 为合并后的完整值）。存储行版本落后于当前结构版本时
    /// 从空对象重新开始合并并写入当前版本（旧结构按不可解释丢弃，不做猜测式迁移）。
    PreferenceResult put(const std::string& user_id,
                         const std::string& key,
                         const std::string& body);

private:
    std::shared_ptr<Repository> repo_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_USER_PREFERENCE_SERVICE_H_
