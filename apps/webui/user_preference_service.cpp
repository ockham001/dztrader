/**
 * @file user_preference_service.cpp
 * @brief 按用户偏好领域服务（契约 rest §2.13）：GET 投影 / RFC 7386 合并补丁 / 形状与上限
 */
#include "user_preference_service.h"

#include <spdlog/spdlog.h>

#include <cstddef>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>

namespace dztrader::webui {

namespace {

// ---------------------------------------------------------------------------
// 契约 §2.13「已登记键 table-column-state」的上限（防滥用）
// ---------------------------------------------------------------------------

/// 整个值序列化后的上限（也是 PUT 请求 body 的上限）
constexpr std::size_t kMaxPreferenceBytes = 64 * 1024;
/// 页面数上限
constexpr std::size_t kMaxColumnStatePages = 64;
/// 单个字段（`order` / `visible`）数组项数上限
constexpr std::size_t kMaxColumnListItems = 256;
/// pageId 长度上限（按 UTF-8 字节计：标识符是 ASCII 时与「字符」等价，字节口径更严）
constexpr std::size_t kMaxPageIdLength = 128;
/// 列 `key` 长度上限（同上，字节口径）
constexpr std::size_t kMaxColumnKeyLength = 128;

[[nodiscard]] PreferenceResult make_result(PreferenceStatus status, nlohmann::json body) {
    return PreferenceResult{status, std::move(body)};
}

[[nodiscard]] PreferenceResult invalid_key_result() {
    return make_result(
        PreferenceStatus::InvalidKey,
        nlohmann::json{{"error", "invalid preference key"}, {"code", "invalid_preference_key"}});
}

[[nodiscard]] PreferenceResult bad_request_result() {
    // 契约 §2.13 错误表：body / 形状 / 上限失败回 400 且**无 code**（与 §2.12.1 同口径）
    return make_result(PreferenceStatus::BadRequest, nlohmann::json{{"error", "bad request"}});
}

[[nodiscard]] PreferenceResult store_failed_result() {
    return make_result(
        PreferenceStatus::StoreFailed,
        nlohmann::json{{"error", "preference store failed"}, {"code", "preference_store_failed"}});
}

/// 已登记键的当前结构版本（`nullopt` = 未登记 → 400 `invalid_preference_key`）。
///
/// **键 → 版本的唯一登记处**：新增同类偏好只在这里加一行（契约 §2.13：结构版本由服务端
/// 按已登记键维护，只有与数据一起持久化，旧行才可能被识别为旧结构）。
[[nodiscard]] std::optional<int64_t> registered_preference_version(const std::string& key) {
    if (key == kTableColumnStatePreferenceKey) {
        return kTableColumnStatePreferenceVersion;
    }
    return std::nullopt;
}

/// 紧凑序列化（无效 UTF-8 用替换字符容忍：响应链路 controller_base 的 `json_response`
/// 同口径，避免已存坏字节让 `dump` 抛异常把 500 变成未捕获异常）。
[[nodiscard]] std::string serialize_value(const nlohmann::json& value) {
    return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

/// RFC 7386 JSON Merge Patch（单递归实现，契约 §2.13 的唯一合并语义）：
/// 对象递归合并；数组 / 标量整体替换（含把非对象目标重置为 `{}`）；`null` 删除该成员。
[[nodiscard]] nlohmann::json merge_patch(const nlohmann::json& target,
                                         const nlohmann::json& patch) {
    if (!patch.is_object()) {
        return patch;
    }
    nlohmann::json merged = target.is_object() ? target : nlohmann::json::object();
    for (auto it = patch.begin(); it != patch.end(); ++it) {
        if (it.value().is_null()) {
            merged.erase(it.key());
            continue;
        }
        const auto existing = merged.find(it.key());
        const nlohmann::json child = existing == merged.end() ? nlohmann::json(nullptr) : *existing;
        merged[it.key()] = merge_patch(child, it.value());
    }
    return merged;
}

/// 单个字段值（`order` / `visible`）：字符串数组，元素非空、不重复、≤128 字符，
/// 数组 ≤256 项（契约 §2.13「上限」）。缺失字段不调用本函数。
[[nodiscard]] bool valid_column_array(const nlohmann::json& value) {
    if (!value.is_array() || value.size() > kMaxColumnListItems) {
        return false;
    }
    std::unordered_set<std::string> seen;
    for (const auto& item : value) {
        if (!item.is_string()) {
            return false;
        }
        const std::string& column = item.get_ref<const std::string&>();
        if (column.empty() || column.size() > kMaxColumnKeyLength) {
            return false;
        }
        if (!seen.insert(column).second) {
            return false;
        }
    }
    return true;
}

/// `table-column-state` 合并后**完整值**的形状（契约 §2.13「已登记键」）。
///
/// 每次 PUT 对完整值校验而不是只校验补丁：否则旧坏数据的字段会绕过校验，且「最后写入者
/// 赢」的语义要求任何成功写入的整行都符合当前形状。页面对象只允许 `order` / `visible`
/// ——出现 `widths` 或其它未登记字段即拒绝（列宽不参与同步，ADR 0084 决策 2）。
[[nodiscard]] bool valid_table_column_state(const nlohmann::json& value) {
    if (!value.is_object() || value.size() > kMaxColumnStatePages) {
        return false;
    }
    for (const auto& [page_id, page] : value.items()) {
        if (page_id.empty() || page_id.size() > kMaxPageIdLength) {
            return false;
        }
        if (!page.is_object()) {
            return false;
        }
        for (const auto& [field, columns] : page.items()) {
            if (field != "order" && field != "visible") {
                return false;
            }
            if (!valid_column_array(columns)) {
                return false;
            }
        }
    }
    // 整个值序列化后 ≤ 64 KiB（放在形状检查之后：先拒绝结构错误，再拒绝体积过大）
    return serialize_value(value).size() <= kMaxPreferenceBytes;
}

}  // namespace

UserPreferenceService::UserPreferenceService(std::shared_ptr<Repository> repo)
    : repo_(std::move(repo)) {}

PreferenceResult UserPreferenceService::get(const std::string& user_id, const std::string& key) {
    const std::optional<int64_t> current_version = registered_preference_version(key);
    if (!current_version.has_value()) {
        SPDLOG_WARN("user preference rejected | user={} key=\"{}\" reason=invalid_key", user_id,
                    key);
        return invalid_key_result();
    }
    if (repo_ == nullptr) {
        SPDLOG_ERROR(
            "user preference repository not wired | user={} key=\"{}\" "
            "error=\"repository not wired\"",
            user_id, key);
        return store_failed_result();
    }

    std::optional<UserPreferenceRow> row;
    try {
        row = repo_->get_user_preference(user_id, key);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("user preference read failed | user={} key=\"{}\" error=\"{}\"", user_id, key,
                     e.what());
        return store_failed_result();
    }

    if (!row.has_value()) {
        // 契约 §2.13：无行也是 200，version 仍为当前结构版本（客户端据此区分空配置 / 旧结构）
        return make_result(PreferenceStatus::Ok, nlohmann::json{{"ok", true},
                                                                {"key", key},
                                                                {"value", nullptr},
                                                                {"version", *current_version},
                                                                {"updated_at", nullptr}});
    }

    const nlohmann::json stored = nlohmann::json::parse(row->value_json, nullptr, false);
    if (stored.is_discarded() || !stored.is_object()) {
        // 已存值损坏：明确报错，不静默回落成空配置（契约 §2.13 错误表最后一行）
        SPDLOG_ERROR(
            "user preference value corrupt | user={} key=\"{}\" "
            "error=\"stored value is not a json object\"",
            user_id, key);
        return store_failed_result();
    }

    // 行版本落后于当前结构版本时原样返回存储值与存储版本（不代客户端迁移）
    return make_result(PreferenceStatus::Ok, nlohmann::json{{"ok", true},
                                                            {"key", key},
                                                            {"value", stored},
                                                            {"version", row->version},
                                                            {"updated_at", row->updated_at}});
}

PreferenceResult UserPreferenceService::put(const std::string& user_id,
                                            const std::string& key,
                                            const std::string& body) {
    const std::optional<int64_t> current_version = registered_preference_version(key);
    if (!current_version.has_value()) {
        SPDLOG_WARN("user preference rejected | user={} key=\"{}\" reason=invalid_key", user_id,
                    key);
        return invalid_key_result();
    }
    if (repo_ == nullptr) {
        SPDLOG_ERROR(
            "user preference repository not wired | user={} key=\"{}\" "
            "error=\"repository not wired\"",
            user_id, key);
        return store_failed_result();
    }

    // body 上限先于解析：超限请求不进入合并（契约 §2.13「上限」）
    if (body.size() > kMaxPreferenceBytes) {
        SPDLOG_WARN("user preference rejected | user={} key=\"{}\" reason=invalid_body", user_id,
                    key);
        return bad_request_result();
    }
    const nlohmann::json patch = nlohmann::json::parse(body, nullptr, false);
    if (patch.is_discarded() || !patch.is_object()) {
        SPDLOG_WARN("user preference rejected | user={} key=\"{}\" reason=invalid_body", user_id,
                    key);
        return bad_request_result();
    }

    // 读旧行：读失败或旧行损坏都是确定失败（不把损坏行当空配置覆盖掉）
    std::optional<UserPreferenceRow> row;
    try {
        row = repo_->get_user_preference(user_id, key);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("user preference read failed | user={} key=\"{}\" error=\"{}\"", user_id, key,
                     e.what());
        return store_failed_result();
    }

    nlohmann::json base = nlohmann::json::object();
    if (row.has_value()) {
        const nlohmann::json stored = nlohmann::json::parse(row->value_json, nullptr, false);
        if (stored.is_discarded() || !stored.is_object()) {
            SPDLOG_ERROR(
                "user preference value corrupt | user={} key=\"{}\" "
                "error=\"stored value is not a json object\"",
                user_id, key);
            return store_failed_result();
        }
        // 契约 §2.13：存储行版本落后于当前结构版本时**不得**把新结构合并进旧结构——
        // 从空对象重新开始合并，并写入当前版本（旧结构按不可解释丢弃）。
        if (row->version == *current_version) {
            base = stored;
        }
    }

    const nlohmann::json merged = merge_patch(base, patch);
    if (!valid_table_column_state(merged)) {
        SPDLOG_WARN("user preference rejected | user={} key=\"{}\" reason=invalid_body", user_id,
                    key);
        return bad_request_result();
    }

    // `now_iso()` 同时用于 SQL 与响应 updated_at：响应里的时间就是这一行落库的时间
    const std::string now = now_iso();
    bool written = false;
    try {
        written = repo_->put_user_preference(user_id, key, serialize_value(merged),
                                             *current_version, now);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("user preference write failed | user={} key=\"{}\" error=\"{}\"", user_id, key,
                     e.what());
        return store_failed_result();
    }
    if (!written) {
        SPDLOG_ERROR(
            "user preference write failed | user={} key=\"{}\" error=\"write not applied\"",
            user_id, key);
        return store_failed_result();
    }

    return make_result(PreferenceStatus::Ok, nlohmann::json{{"ok", true},
                                                            {"key", key},
                                                            {"value", merged},
                                                            {"version", *current_version},
                                                            {"updated_at", now}});
}

}  // namespace dztrader::webui
