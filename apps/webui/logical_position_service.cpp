#include "logical_position_service.h"

#include <magic_enum/magic_enum.hpp>
#include <spdlog/spdlog.h>

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/core_struct.h>
#include <dztrader/platform/process.h>
#include <dztrader/platform/strategy_register.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/structs.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "frame_router.h"

namespace dztrader::webui {

namespace {

/// 定长 char 数组字段的有界读取：以 NUL 或字段容量为界，不越界读到相邻字段。
/// 注意：与 apps/master/shm_manager_frame.cpp 的 bounded_field / handle_logical_position_frame
/// 的短帧校验与定长解码同形（同一事实两处定义）；本票 libs/platform/ 零改动未上收，
/// 后续票再抽到 platform/logical_position.h 共用。
std::string bounded_field(const char* data, std::size_t capacity) {
    const auto* end = static_cast<const char*>(std::memchr(data, '\0', capacity));
    if (end == nullptr) {
        return std::string(data, capacity);
    }
    return std::string(data, static_cast<std::size_t>(end - data));
}

}  // namespace

LogicalPositionService::LogicalPositionService(ProcessMirror& process_mirror,
                                               QuerySender query_sender,
                                               RetryScheduler retry_scheduler)
    : process_mirror_(process_mirror),
      query_sender_(std::move(query_sender)),
      retry_scheduler_(std::move(retry_scheduler)) {}

void LogicalPositionService::schedule_retry(std::uint64_t generation) {
    if (!retry_scheduler_) {
        return;
    }
    retry_scheduler_(kLogicalPositionSyncRetryMs, [this, generation]() {
        if (synced_ || generation_ != generation) {
            return;
        }
        SPDLOG_WARN("logical positions sync timeout, retrying query | retry_ms={}",
                    kLogicalPositionSyncRetryMs);
        if (query_sender_) {
            query_sender_();
        }
        schedule_retry(generation);
    });
}

void LogicalPositionService::begin_sync() {
    if (synced_ || sync_started_) {
        return;
    }
    sync_started_ = true;
    ++generation_;
    schedule_retry(generation_);
}

void LogicalPositionService::on_set_logical_position(const platform::LogicalPositionEntry& entry) {
    if (entry.strategy_id.empty() ||
        platform::validate_strategy_id(entry.strategy_id).has_value()) {
        SPDLOG_WARN(
            "logical position frame ignored | reason=invalid_strategy_id strategy_id=\"{}\"",
            entry.strategy_id);
        return;
    }
    if (!synced_) {
        pending_.push_back(entry);
        return;
    }
    store_.apply(entry.strategy_id, entry.account_id, entry.instrument_id, entry.net_volume);
}

void LogicalPositionService::on_rtn_logical_positions(const nlohmann::json& payload) {
    if (synced_) {
        SPDLOG_DEBUG("logical positions snapshot ignored | reason=already_synced");
        return;
    }
    std::string error;
    auto parsed = platform::parse_logical_positions_json(payload, &error);
    if (!parsed.has_value()) {
        SPDLOG_WARN("logical positions snapshot rejected | error=\"{}\"", error);
        return;
    }
    if (!store_.replace_all(*parsed)) {
        SPDLOG_WARN("logical positions snapshot rejected | error=\"replace failed\"");
        return;
    }
    for (const auto& entry : pending_) {
        store_.apply(entry.strategy_id, entry.account_id, entry.instrument_id, entry.net_volume);
    }
    const std::size_t replayed = pending_.size();
    pending_.clear();
    synced_ = true;
    ++generation_;
    after_sync_cleanup();
    SPDLOG_INFO("logical positions synced | entries={} replayed={}", store_.size(), replayed);
}

void LogicalPositionService::on_process_status(const nlohmann::json& payload) {
    platform::ProcessStatus status;
    try {
        status = payload.get<platform::ProcessStatus>();
    } catch (const std::exception& e) {
        SPDLOG_WARN("process status ignored for logical positions | error=\"{}\"", e.what());
        return;
    }
    if (status.state == platform::ChildState::Running) {
        return;
    }
    const std::size_t entries = store_.clear_strategy(status.name);
    if (entries > 0) {
        SPDLOG_INFO("logical positions cleared | strategy_id={} state={} entries={}", status.name,
                    magic_enum::enum_name(status.state), entries);
    }
}

void LogicalPositionService::on_process_config(const nlohmann::json& full_map) {
    if (!full_map.is_object()) {
        SPDLOG_WARN("process config ignored for logical positions | reason=payload_not_object");
        return;
    }
    std::set<std::string> current;
    for (auto it = full_map.begin(); it != full_map.end(); ++it) {
        if (platform::is_strategy_process_config(it.value())) {
            current.insert(it.key());
        }
    }
    if (config_seen_) {
        for (const auto& strategy_id : strategy_ids_) {
            if (current.contains(strategy_id)) {
                continue;
            }
            if (synced_) {
                clear_strategy(strategy_id, "removed");
            } else {
                removed_while_syncing_.insert(strategy_id);
            }
        }
    }
    for (const auto& strategy_id : current) {
        removed_while_syncing_.erase(strategy_id);
    }
    if (synced_) {
        // 已同步后按全量配置核对：镜像中已不在注册策略集的策略视为已移除。覆盖真实帧序
        // （master report_full_snapshot 先写 RTN_LOGICAL_POSITIONS 再写 RTN_PROCESS_CONFIG，
        // 同步完成瞬间 ProcessMirror 里还没有本次配置/状态）以及首次配置帧即缺策略的情形。
        std::set<std::string> mirrored;
        for (const auto& entry : store_.snapshot()) {
            mirrored.insert(entry.strategy_id);
        }
        for (const auto& strategy_id : mirrored) {
            if (!current.contains(strategy_id)) {
                clear_strategy(strategy_id, "removed");
            }
        }
    }
    strategy_ids_ = std::move(current);
    config_seen_ = true;
}

bool LogicalPositionService::ready() const noexcept { return synced_; }

std::vector<platform::LogicalPositionEntry> LogicalPositionService::snapshot() const {
    return store_.snapshot();
}

std::vector<platform::LogicalPositionAggregate> LogicalPositionService::aggregate() const {
    return store_.aggregate();
}

std::size_t LogicalPositionService::size() const noexcept { return store_.size(); }

void LogicalPositionService::clear_strategy(std::string_view strategy_id, std::string_view reason) {
    const std::size_t entries = store_.clear_strategy(strategy_id);
    if (entries > 0) {
        SPDLOG_INFO("logical positions cleared | strategy_id={} reason={} entries={}", strategy_id,
                    reason, entries);
    }
}

void LogicalPositionService::after_sync_cleanup() {
    for (const auto& strategy_id : removed_while_syncing_) {
        clear_strategy(strategy_id, "removed");
    }
    removed_while_syncing_.clear();
    std::string last_strategy;
    for (const auto& entry : store_.snapshot()) {
        if (entry.strategy_id == last_strategy) {
            continue;
        }
        last_strategy = entry.strategy_id;
        const auto status = process_mirror_.get_status(entry.strategy_id);
        if (status.has_value() && status->state != platform::ChildState::Running) {
            clear_strategy(entry.strategy_id, "process_not_running");
        }
    }
}

std::optional<platform::LogicalPositionEntry> parse_logical_position_frame(
    const shm::FrameView& view) {
    constexpr std::size_t kMinFrameSize =
        sizeof(dztrader::FrameHeader) + sizeof(dztrader::LogicalPosition);
    if (view.frame_size() < kMinFrameSize) {
        SPDLOG_WARN("logical position frame rejected | reason=short_payload frame_size={}",
                    view.frame_size());
        return std::nullopt;
    }
    dztrader::LogicalPosition pos;
    std::memcpy(&pos, &view.payload<dztrader::LogicalPosition>(), sizeof(pos));
    platform::LogicalPositionEntry entry;
    entry.strategy_id = bounded_field(pos.strategy_id, sizeof(pos.strategy_id));
    entry.account_id = bounded_field(pos.account_id, sizeof(pos.account_id));
    entry.instrument_id = bounded_field(pos.instrument_id, sizeof(pos.instrument_id));
    entry.net_volume = pos.net_volume;
    return entry;
}

void register_logical_position_routes(FrameRouter& router,
                                      std::shared_ptr<LogicalPositionService> service) {
    if (!service) {
        return;
    }
    const auto poster = router.poster();
    router.register_raw(
        dztrader::FRAME_SET_LOGICAL_POSITION, [service, poster](const shm::FrameView& view) {
            try {
                auto entry = parse_logical_position_frame(view);
                if (!entry.has_value()) {
                    return;
                }
                poster([service, entry = std::move(*entry)]() {
                    service->on_set_logical_position(entry);
                });
            } catch (const std::exception& e) {
                SPDLOG_WARN("logical position frame dropped | error=\"{}\"", e.what());
            }
        });
    router.register_json<nlohmann::json>(
        dztrader::FRAME_RTN_LOGICAL_POSITIONS, false,
        [service](const std::string&, const nlohmann::json& payload) {
            service->on_rtn_logical_positions(payload);
        });
}

}  // namespace dztrader::webui
