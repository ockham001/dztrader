#ifndef DZTRADER_WEBUI_TESTS_TD_WRITE_ENDPOINT_FIXTURE_H_
#define DZTRADER_WEBUI_TESTS_TD_WRITE_ENDPOINT_FIXTURE_H_

/**
 * @file td_write_endpoint_fixture.h
 * @brief 交易写端点用例（资金刷新 §2.9.11 / 手工下单 §2.9.12 / 手工撤单 §2.9.13）共用的
 *        **预检播种**辅助函数的唯一实现。
 *
 * 为什么必须只有一份（`docs/unit-test-standard.md` §5.2/§5.4）：三个写端点共用同一个账户
 * 在线守卫（`td_session_guard.h`），而守卫的四个前置条件（注册表可用 / 网关已注册且
 * Running / 账户 Ready / 写通道就绪）要用同一批播种调用才能构造。此前
 * `td_refresh_controller_test` / `td_account_online_guard_test` /
 * `td_place_order_controller_test` / `td_cancel_order_controller_test` 各抄一份
 * `prime_gateway` / `seed_account` / `mark_ready`——一旦进程镜像或注册表的接口变化，只修
 * 一份的副本会让另一份静默测着旧形状（同 #409 的 `ready_shm_fixture.h` 分叉）。
 *
 * **header-only**：`apps/webui/CMakeLists.txt` 为 `tests/` 下每个测试源文件建一个 target，
 * 没有共享测试库；与 `libs/` 各模块的共享夹具一样用 inline 头。
 *
 * 这些是自由函数而非 fixture 基类：用例的 fixture 各自还持有别的成员（SHM 通道、
 * Repository…），要求它们继承共同基类会把不相关的依赖耦合进来。调用方把仓储指针传进来。
 */

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/string_util.h>
#include <dztrader/platform/process.h>
#include <nlohmann/json.hpp>

#include <string>

#include "process_mirror.h"
#include "td_account_registry.h"
#include "td_domain_service.h"

namespace dztrader::test {

/// 契约 process 要求的进程配置条目形状（`restart` 段必填，否则镜像不认）。
inline nlohmann::json td_gateway_process_config_entry() {
    return nlohmann::json{
        {"args", nlohmann::json::array()},
        {"env", nlohmann::json::object()},
        {"restart", nlohmann::json{{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}}}};
}

/// 目标网关注册 + Running（契约 rest §2.9.11 预检 3 / §2.9.12 预检 4 / §2.9.13 预检 4）。
/// 只 priming 单个网关；多次调用会累积（镜像的 process_configs 是全量映射）。
inline void prime_td_gateway_running(webui::ProcessMirror& process_mirror,
                                     const std::string& gateway) {
    nlohmann::json configs = nlohmann::json::object();
    configs[gateway] = td_gateway_process_config_entry();
    process_mirror.update_process_configs(configs);
    dztrader::platform::ProcessStatus status;
    status.name = gateway;
    status.state = dztrader::platform::ChildState::Running;
    process_mirror.update_status(gateway, status);
}

/// 目标网关注册但状态非 Running（预检「网关未运行」分支的构造）。
inline void prime_td_gateway_stopped(webui::ProcessMirror& process_mirror,
                                     const std::string& gateway) {
    nlohmann::json configs = nlohmann::json::object();
    configs[gateway] = td_gateway_process_config_entry();
    process_mirror.update_process_configs(configs);
    dztrader::platform::ProcessStatus status;
    status.name = gateway;
    status.state = dztrader::platform::ChildState::Stopped;
    process_mirror.update_status(gateway, status);
}

/// 账户写进注册表并标记「收到过配置帧」（等价收到配置帧，契约 td-config §5）——
/// 即注册表 `available()` 为 true。守卫的「账户未登记 → 404」分支必须在此之后测，
/// 否则会先命中「注册表降级 → 503」。
inline void seed_td_registry_account(webui::TdAccountRegistry& registry,
                                     const std::string& gateway,
                                     const std::string& account_id) {
    registry.reconcile_gateway(
        gateway,
        {webui::TdAccountRegistryEntry{
            .account_id = account_id, .gateway = gateway, .account_name = "", .enabled = true}});
    registry.note_config_frame_received();
}

/// 账户 Ready（在线集合来源，契约 rest §2.9.1）。
inline void mark_td_account_ready(webui::TdDomainService& domain, const std::string& account_id) {
    DzAccountStatus status{};
    dztrader::copy_string(status.account_id, account_id.c_str(), true);
    status.state = DZ_ACCOUNT_READY;
    status.date = 20735;  // 任意有效交易日；守卫只看 state
    domain.on_account_status(status);
}

}  // namespace dztrader::test

#endif  // DZTRADER_WEBUI_TESTS_TD_WRITE_ENDPOINT_FIXTURE_H_
