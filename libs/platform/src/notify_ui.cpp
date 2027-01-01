#include <dztrader/platform/notify_ui.h>

#include <chrono>

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <dztrader/core/core_data_type.h>
#include <dztrader/shm/frame_codec.h>

namespace dztrader::platform {

namespace {

// dztrader::NotifyLevel -> 字符串，与 log level 规范全称一致（见帧契约 log）
const char* notify_level_to_string(dztrader::NotifyLevel level) {
    switch (level) {
        case dztrader::NotifyLevel::Info:
            return "info";
        case dztrader::NotifyLevel::Warn:
            return "warning";
        case dztrader::NotifyLevel::Error:
            return "error";
        default:
            return "error";
    }
}

}  // namespace

void NotifyUi::notify(dztrader::NotifyLevel level,
                      std::string msg,
                      bool popup,
                      std::string account_id) {
    try {
        nlohmann::json payload = {
            {"source", source_},
            {"level", notify_level_to_string(level)},
            {"message", std::move(msg)},
            {"timestamp", std::chrono::system_clock::to_time_t(std::chrono::system_clock::now())},
            {"popup", popup},
        };
        // 可选字段（契约 notify-ui payload 表）：缺失 = 与账户无关的进程级通知；
        // 存在时参与 dzweb 折叠指纹，保证两个账户的同类消息不被折叠成一条（ADR 0080 决策 7）。
        if (!account_id.empty()) {
            payload["account_id"] = std::move(account_id);
        }
        if (!shm::write_ext_json(writer_, dztrader::FRAME_NOTIFY_UI, payload)) {
            spdlog::error("notify_ui frame write failed | source={}", source_);
            return;
        }
        writer_.notify_subscribers();
    } catch (const std::exception& e) {
        spdlog::error("notify_ui failed | source={} err=\"{}\"", source_, e.what());
    }
}

}  // namespace dztrader::platform
