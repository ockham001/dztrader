#include "strategy_domain_service.h"

#include <spdlog/spdlog.h>

#include <exception>
#include <utility>

namespace dztrader::webui {

StrategyDomainService::StrategyDomainService(Sender sender)
    : sender_(std::move(sender)) {}

int64_t StrategyDomainService::create_request(const std::string& user_id) {
    const int64_t request_id = next_request_id_++;
    pending_[request_id] = user_id;
    SPDLOG_DEBUG("strategy register request created | request_id={} user={}", request_id, user_id);
    return request_id;
}

void StrategyDomainService::cancel_request(int64_t request_id) {
    pending_.erase(request_id);
    SPDLOG_DEBUG("strategy register request cancelled | request_id={}", request_id);
}

void StrategyDomainService::on_rtn_strategy_register(const nlohmann::json& payload) {
    if (!payload.is_object() || !payload.contains("request_id") ||
        !payload["request_id"].is_number_integer() || !payload.contains("ok") ||
        !payload["ok"].is_boolean()) {
        SPDLOG_WARN("strategy register result dropped: invalid payload");
        return;
    }
    int64_t request_id = 0;
    try {
        request_id = payload["request_id"].get<int64_t>();
    } catch (const std::exception&) {
        SPDLOG_WARN("strategy register result dropped: invalid request id");
        return;
    }
    const auto it = pending_.find(request_id);
    if (it == pending_.end()) {
        SPDLOG_WARN("strategy register result dropped: unknown request | request_id={}",
                    request_id);
        return;
    }
    const std::string user_id = it->second;
    pending_.erase(it);

    const bool ok = payload["ok"].get<bool>();
    nlohmann::json result = nlohmann::json::object();
    result["request_id"] = request_id;
    result["ok"] = ok;
    if (!ok) {
        if (payload.contains("code") && payload["code"].is_string()) {
            result["code"] = payload["code"];
        }
        if (payload.contains("error") && payload["error"].is_string()) {
            result["error"] = payload["error"];
        }
    }
    if (!sender_) {
        SPDLOG_WARN("strategy register result dropped: sender not configured | request_id={}",
                    request_id);
        return;
    }
    try {
        sender_(user_id, result);
        SPDLOG_DEBUG("strategy register result dispatched | request_id={} ok={} user={}",
                     request_id, ok, user_id);
    } catch (const std::exception& e) {
        SPDLOG_WARN("strategy register result send failed | request_id={} error=\"{}\"", request_id,
                    e.what());
    } catch (...) {
        SPDLOG_WARN("strategy register result send failed | request_id={} reason=unknown_exception",
                    request_id);
    }
}

}  // namespace dztrader::webui
