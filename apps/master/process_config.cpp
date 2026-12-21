#include "process_config.h"

#include <dztrader/core/core_data_type.h>  // DZ_FRAME_RTN_PROCESS_CONFIG

#include <spdlog/spdlog.h>

#include <stdexcept>
#include <utility>

namespace dztrader::master {

using dztrader::platform::apply_process_config_patch;
using dztrader::platform::validate_process_config_full;
using dztrader::platform::validate_process_config_patch;

ProcessConfigStore::ProcessConfigStore(shm::MultiWriter& event_writer,
                                       PersistFn persist_fn,
                                       PersistFn apply_fn,
                                       StrategyPatchValidator strategy_validator)
    : event_writer_(event_writer),
      persist_fn_(std::move(persist_fn)),
      apply_fn_(std::move(apply_fn)),
      strategy_validator_(std::move(strategy_validator)) {}

void ProcessConfigStore::load(const nlohmann::json& initial_map) {
    if (!initial_map.is_object()) {
        SPDLOG_ERROR("process config load failed: initial map must be an object");
        return;
    }
    for (auto it = initial_map.begin(); it != initial_map.end(); ++it) {
        const std::string& name = it.key();
        if (auto err = validate_process_config_full(it.value())) {
            SPDLOG_ERROR("process config load skipped invalid entry | name={} error=\"{}\"", name,
                         *err);
            continue;
        }
        cfg_map_[name] = it.value();
    }
}

void ProcessConfigStore::set_process_config(const std::string& target,
                                            const nlohmann::json& patch) {
    // 契约 process: target 不存在时校验失败
    auto it = cfg_map_.find(target);
    if (it == cfg_map_.end()) {
        throw std::runtime_error("target not registered | target=" + target);
    }
    // 增量角色校验（契约 process: SET / Start 携带的 config 同规则）
    // 以当前条目全量配置判策略/非策略字段规则（category=="strategy" 唯一判据）
    if (auto err = validate_process_config_patch(patch, it->second)) {
        throw std::runtime_error("invalid process config patch | target=" + target +
                                 " error=" + *err);
    }
    // 在副本上合并（抛异常时镜像不变, 强保证）
    nlohmann::json merged = apply_process_config_patch(it->second, patch);
    // 策略条目业务校验（md_source 已注册 / 显式 python 可执行 / 可选路径合法；
    // 由 ShmManager 注入 platform::validate_strategy_patch_business）。SET 与 Start
    // 携带 config 共用本入口，失败时镜像/持久化均不变。
    if (platform::is_strategy_process_config(it->second) && strategy_validator_) {
        if (auto err = strategy_validator_(merged, patch)) {
            throw std::runtime_error("strategy config validation failed | target=" + target +
                                     " error=" + *err);
        }
    }
    // 先持久化后应用（副作用窗口见头文件注释）
    persist_fn_(target, merged);
    apply_fn_(target, merged);
    cfg_map_[target] = std::move(merged);
}

void ProcessConfigStore::register_process(const std::string& name,
                                          const nlohmann::json& full_config) {
    if (cfg_map_.contains(name)) {
        throw std::runtime_error("already registered | target=" + name);
    }
    if (auto err = validate_process_config_full(full_config)) {
        throw std::runtime_error("invalid process config | target=" + name + " error=" + *err);
    }
    // 先持久化后应用（副作用窗口见头文件注释）
    persist_fn_(name, full_config);
    apply_fn_(name, full_config);
    cfg_map_[name] = full_config;
}

void ProcessConfigStore::set_strategy_enabled(const std::string& target,
                                              bool enabled,
                                              const std::optional<nlohmann::json>& patch) {
    // 契约 process: target 不存在 / 非策略条目不接受该入口
    auto it = cfg_map_.find(target);
    if (it == cfg_map_.end()) {
        throw std::runtime_error("target not registered | target=" + target);
    }
    if (!platform::is_strategy_process_config(it->second)) {
        throw std::runtime_error("target is not a strategy entry | target=" + target);
    }
    // 在副本上合并（抛异常时镜像不变, 强保证）
    nlohmann::json merged = it->second;
    if (patch) {
        if (auto err = validate_process_config_patch(*patch, it->second)) {
            throw std::runtime_error("invalid process config patch | target=" + target +
                                     " error=" + *err);
        }
        merged = apply_process_config_patch(it->second, *patch);
        // 策略条目业务校验（与 set_process_config 同规则：md_source 已注册 /
        // 显式 python 可执行 / 可选路径合法）；失败时镜像/持久化均不变
        if (strategy_validator_) {
            if (auto err = strategy_validator_(merged, *patch)) {
                throw std::runtime_error("strategy config validation failed | target=" + target +
                                         " error=" + *err);
            }
        }
    }
    // 配置与 enabled 一起生效/一起失败（契约 process：Start 携带 config 时语义）
    merged["enabled"] = enabled;
    // 先持久化后应用（副作用窗口见头文件注释）
    persist_fn_(target, merged);
    apply_fn_(target, merged);
    cfg_map_[target] = std::move(merged);
}

void ProcessConfigStore::remove(const std::string& name) {
    if (!cfg_map_.contains(name)) {
        throw std::runtime_error("target not registered | target=" + name);
    }
    // null 表示删除条目（契约: 条目消失 = 进程已移除）
    persist_fn_(name, nlohmann::json());
    apply_fn_(name, nlohmann::json());
    cfg_map_.erase(name);  // 最后更新镜像（回调失败时镜像不变）
}

void ProcessConfigStore::rtn_process_config() {
    // 始终全量镜像（契约 process），无 error 字段，无 instance_id（契约 process）
    try {
        const auto str = nlohmann::json(cfg_map_).dump();
        if (!event_writer_.write_ext_frame(DZ_FRAME_RTN_PROCESS_CONFIG,
                                           reinterpret_cast<const std::byte*>(str.data()),
                                           static_cast<uint32_t>(str.size()))) {
            SPDLOG_ERROR("process config rtn write failed");
            return;
        }
        event_writer_.notify_subscribers();
    } catch (const std::exception& e) {
        SPDLOG_ERROR("process config rtn serialize failed | error=\"{}\"", e.what());
    }
}

const nlohmann::json* ProcessConfigStore::find(const std::string& name) const {
    auto it = cfg_map_.find(name);
    return it == cfg_map_.end() ? nullptr : &it->second;
}

}  // namespace dztrader::master
