#include "ws_strategy_output.h"

#include <dztrader/io/ext_inst_frame.h>
#include <dztrader/platform/process.h>
#include <dztrader/platform/strategy_io.h>
#include <spdlog/spdlog.h>

#include <cstddef>
#include <string_view>
#include <utility>
#include <vector>

namespace dztrader::webui {

namespace {

/// 发送一条 JSON 消息；回调缺失/抛异常/返回 false 均视为发送失败。
/// dump 用 error_handler_t::replace 容忍非法 UTF-8（content 已 sanitize，兜底）。
bool send_json(const StrategyOutputSubscriptionManager::SendFn& send, const nlohmann::json& msg) {
    if (!send) {
        return false;
    }
    try {
        return send(msg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
    } catch (...) {
        return false;
    }
}

/// 服务端主动退订通知（契约 webui-ws §2.3；无 seq）。
nlohmann::json build_unsubscribed(const std::string& strategy_id, const char* reason) {
    return {{"type", "strategy_output_unsubscribed"},
            {"payload", {{"strategy_id", strategy_id}, {"reason", reason}}}};
}

}  // namespace

std::optional<StrategyOutputFrame> parse_output_ui_frame(const shm::FrameView& view) {
    // 帧布局首字段为 dztrader::FrameHeader，&view.header() 即帧首地址；共享校验按原始帧字节读取。
    const auto check =
        io::check_ext_inst_frame(reinterpret_cast<const std::byte*>(&view.header()), true);
    const uint32_t frame_size = view.frame_size();
    switch (check.status) {
        case io::ExtInstFrameStatus::FrameTooShort:
            SPDLOG_WARN("output ui frame dropped | reason=frame_too_short frame_size={}",
                        frame_size);
            return std::nullopt;
        case io::ExtInstFrameStatus::PayloadOutOfFrame:
            SPDLOG_WARN(
                "output ui frame dropped | reason=payload_out_of_frame frame_size={} data_size={}",
                frame_size, check.data_size);
            return std::nullopt;
        case io::ExtInstFrameStatus::InstanceIdNotTerminated:
            SPDLOG_WARN(
                "output ui frame dropped | reason=instance_id_not_terminated frame_size={} "
                "data_size={}",
                frame_size, check.data_size);
            return std::nullopt;
        case io::ExtInstFrameStatus::InstanceIdEmpty:
            SPDLOG_WARN(
                "output ui frame dropped | reason=empty_instance_id frame_size={} data_size={}",
                frame_size, check.data_size);
            return std::nullopt;
        case io::ExtInstFrameStatus::Ok:
            break;
    }

    StrategyOutputFrame frame;
    frame.strategy_id.assign(check.instance_id, check.instance_id_length);
    const auto* payload = reinterpret_cast<const char*>(check.payload);
    frame.content = platform::sanitize_utf8_replace(std::string_view(payload, check.data_size));
    return frame;
}

bool StrategyOutputSubscriptionManager::handle_subscribe(const void* conn_key,
                                                         const std::string& strategy_id,
                                                         uint64_t seq,
                                                         bool is_admin,
                                                         bool strategy_exists,
                                                         const SendFn& send) {
    if (!is_admin) {
        send_json(send,
                  {{"type", "error"}, {"seq", seq}, {"payload", {{"message", "admin required"}}}});
        return false;
    }
    if (strategy_id.empty()) {
        send_json(send, {{"type", "error"},
                         {"seq", seq},
                         {"payload", {{"message", "missing strategy_id parameter"}}}});
        return false;
    }
    if (!strategy_exists) {
        send_json(
            send,
            {{"type", "error"}, {"seq", seq}, {"payload", {{"message", "strategy not found"}}}});
        return false;
    }

    Subscription sub;
    sub.strategy_id = strategy_id;
    sub.send = send;
    // 替换旧订阅（切换目标不推退订通知、重置 fail_count）
    subscriptions_[conn_key] = std::move(sub);
    send_json(send, {{"type", "subscribe_strategy_output_ack"},
                     {"seq", seq},
                     {"payload", {{"strategy_id", strategy_id}}}});
    return true;
}

void StrategyOutputSubscriptionManager::handle_unsubscribe(const void* conn_key,
                                                           uint64_t seq,
                                                           const SendFn& send) {
    subscriptions_.erase(conn_key);
    // 契约 webui-ws §2.4: unsubscribe_strategy_output_ack 载荷为 {}
    send_json(send, {{"type", "unsubscribe_strategy_output_ack"},
                     {"seq", seq},
                     {"payload", nlohmann::json::object()}});
}

void StrategyOutputSubscriptionManager::drop(const void* conn_key) {
    subscriptions_.erase(conn_key);
}

int StrategyOutputSubscriptionManager::publish_output(const std::string& strategy_id,
                                                      int64_t ts,
                                                      const std::string& content) {
    return publish(strategy_id, "out", ts, content);
}

int StrategyOutputSubscriptionManager::publish_input_echo(const std::string& strategy_id,
                                                          int64_t ts,
                                                          const std::string& content) {
    return publish(strategy_id, "in", ts, content);
}

int StrategyOutputSubscriptionManager::publish(const std::string& strategy_id,
                                               const char* direction,
                                               int64_t ts,
                                               const std::string& content) {
    const nlohmann::json msg = {{"type", "strategy_output"},
                                {"payload",
                                 {{"strategy_id", strategy_id},
                                  {"direction", direction},
                                  {"ts", ts},
                                  {"content", content}}}};
    const std::string serialized =
        msg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);

    // 拷贝 key：自动退订会 erase 当前项，直接遍历会导致迭代器失效
    std::vector<const void*> keys;
    keys.reserve(subscriptions_.size());
    for (const auto& [key, sub] : subscriptions_) {
        keys.push_back(key);
    }

    int succeeded = 0;
    for (const void* key : keys) {
        auto it = subscriptions_.find(key);
        if (it == subscriptions_.end()) {
            continue;
        }
        Subscription& sub = it->second;
        if (sub.strategy_id != strategy_id) {
            continue;  // 只发订阅该策略的连接，其他连接零输出
        }
        bool ok = false;
        if (sub.send) {
            try {
                ok = sub.send(serialized);
            } catch (...) {
                ok = false;
            }
        }
        if (ok) {
            sub.fail_count = 0;  // 发送成功重置连续失败计数
            ++succeeded;
            continue;
        }
        ++sub.fail_count;
        if (sub.fail_count >= kMaxSendFailures) {
            const int fails = sub.fail_count;
            SendFn notify_send = sub.send;
            SPDLOG_WARN("auto-unsubscribe strategy output | strategy_id={} fails={}", strategy_id,
                        fails);
            subscriptions_.erase(it);
            // 连接已连续失败，退订通知本身也是尽力而为
            send_json(notify_send, build_unsubscribed(strategy_id, kReasonSendFailures));
        }
    }
    return succeeded;
}

void StrategyOutputSubscriptionManager::on_process_config_updated(const nlohmann::json& full_map) {
    if (!full_map.is_object()) {
        return;
    }
    // 拷贝 key：清除订阅会 erase 当前项，直接遍历会导致迭代器失效
    std::vector<const void*> keys;
    keys.reserve(subscriptions_.size());
    for (const auto& [key, sub] : subscriptions_) {
        keys.push_back(key);
    }
    for (const void* key : keys) {
        auto it = subscriptions_.find(key);
        if (it == subscriptions_.end()) {
            continue;
        }
        Subscription& sub = it->second;
        const auto entry = full_map.find(sub.strategy_id);
        const bool still_strategy =
            entry != full_map.end() && platform::is_strategy_process_config(*entry);
        if (still_strategy) {
            continue;  // 策略仍在，保持订阅
        }
        const std::string strategy_id = sub.strategy_id;
        SendFn notify_send = sub.send;
        SPDLOG_DEBUG("strategy output subscription dropped | strategy_id={}", strategy_id);
        subscriptions_.erase(it);
        send_json(notify_send, build_unsubscribed(strategy_id, kReasonStrategyRemoved));
    }
}

}  // namespace dztrader::webui
