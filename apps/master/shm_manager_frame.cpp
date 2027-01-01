#include "shm_manager.h"

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/core_struct.h>
#include <dztrader/core/encoding.h>
#include <dztrader/core/exception.h>
#include <dztrader/core/string_util.h>
#include <dztrader/types.h>
#include <dztrader/io/ext_inst_frame.h>
#include <dztrader/log/log.h>
#include <dztrader/platform/frame_codec.h>
#include <dztrader/platform/strategy_io.h>
#include <dztrader/platform/strategy_register.h>
#include <dztrader/shm/frame_codec.h>
#include <dztrader/shm/frame_view.h>

#include <magic_enum/magic_enum.hpp>
#include <spdlog/spdlog.h>

#include <chrono>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include "process_supervisor.h"
#include "strategy_io_writer.h"

namespace dztrader::master {

namespace {

// event 与 action/成功 的映射（契约 process ProcessEvent 表）
platform::ProcessEvent process_event_of(platform::ProcessAction action, bool ok) {
    using platform::ProcessAction;
    using platform::ProcessEvent;
    switch (action) {
        case ProcessAction::Start:
            return ok ? ProcessEvent::StartSucceeded : ProcessEvent::StartFailed;
        case ProcessAction::Stop:
            return ok ? ProcessEvent::StopSucceeded : ProcessEvent::StopFailed;
        case ProcessAction::Remove:
            return ok ? ProcessEvent::RemoveSucceeded : ProcessEvent::RemoveFailed;
    }
    return ok ? ProcessEvent::StartSucceeded : ProcessEvent::StartFailed;  // unreachable
}

/// 注册请求的 request_id 解析：仅接受正整数（契约 process，类型 int）。
std::optional<int64_t> positive_request_id(const nlohmann::json& v) {
    if (v.is_number_unsigned()) {
        const auto u = v.get<uint64_t>();
        if (u > 0 && u <= static_cast<uint64_t>((std::numeric_limits<int64_t>::max)())) {
            return static_cast<int64_t>(u);
        }
        return std::nullopt;
    }
    if (v.is_number_integer()) {
        const auto i = v.get<int64_t>();
        return i > 0 ? std::optional<int64_t>(i) : std::nullopt;
    }
    return std::nullopt;
}

/// 由校验器产出的全量策略配置构造 registry 条目（name/category/exe/... 字段齐全）。
ProcessEntry strategy_entry_from_full(const std::string& name, const nlohmann::json& full) {
    ProcessEntry entry;
    entry.name = name;
    entry.category = Category::Strategy;
    entry.exe = full.at("exe").get<std::string>();
    entry.work_dir = full.at("work_dir").get<std::string>();
    entry.start_dir = entry.work_dir;
    entry.kind = full.at("kind").get<std::string>();
    entry.md_source = full.at("md_source").get<std::string>();
    entry.enabled = full.at("enabled").get<bool>();
    entry.args = full.at("args").get<std::vector<std::string>>();
    for (auto it = full.at("env").begin(); it != full.at("env").end(); ++it) {
        entry.env[it.key()] = it.value().get<std::string>();
    }
    entry.restart = full.at("restart").get<platform::RestartPolicy>();
    if (full.contains("python")) {
        entry.python = full["python"].get<std::string>();
    }
    if (full.contains("config_path")) {
        entry.config_path = full["config_path"].get<std::string>();
    }
    if (full.contains("readme_path")) {
        entry.readme_path = full["readme_path"].get<std::string>();
    }
    if (full.contains("logs_dir")) {
        entry.logs_dir = full["logs_dir"].get<std::string>();
    }
    return entry;
}

/// 定长 char 数组字段的有界读取: 以 NUL 或字段容量 cap 为界, 不越界读到相邻字段。
std::string bounded_field(const char* data, std::size_t cap) {
    const auto* end = static_cast<const char*>(std::memchr(data, '\0', cap));
    if (end == nullptr) {
        return std::string(data, cap);
    }
    return std::string(data, static_cast<std::size_t>(end - data));
}

}  // namespace

void ShmManager::drain_event_channel() {
    // 信号量唤醒后排空已到达的帧，无上限
    // (master 只有一个事件源，不像 mdctp 需在 shm 帧与事件队列间分配时间片)
    while (true) {
        const auto* frame = event_reader_.next_frame();
        if (!frame) {
            break;
        }
        handle_frame(frame);
    }
}

void ShmManager::handle_frame(const std::byte* frame) {
    try {
        shm::FrameView view(frame);
        // 第一层: 无 instance_id 帧 (不做目标匹配)
        switch (view.type()) {
            case dztrader::FRAME_QUERY_FULL_SNAPSHOT: {
                // 全量刷新: 上报 master 自己的配置与逻辑持仓 + 推送所有进程状态
                // 子进程收到 QUERY_FULL_SNAPSHOT 后各自上报自己的配置 (RTN_*_CONFIG)
                report_full_snapshot();
                return;
            }
            case dztrader::FRAME_REQUEST_PROCESS_CONTROL: {
                handle_process_control(view);
                return;
            }
            case dztrader::FRAME_SET_PROCESS_CONFIG: {
                handle_set_process_config(view);
                return;
            }
            case dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG: {
                // 策略控制台保留配置：无 instance_id，第一层处理（契约 process）
                handle_set_strategy_console_config(view);
                return;
            }
            case dztrader::FRAME_SET_LOGICAL_POSITION: {
                // 策略逻辑持仓（basic 帧，无 instance_id，策略身份在 payload strategy_id）：
                // 仅更新 master 镜像，不写任何重播增量（契约 strategy）。
                handle_logical_position_frame(frame);
                return;
            }
            case dztrader::FRAME_REQUEST_STRATEGY_REGISTER: {
                // 策略注册：无 instance_id，第一层处理（契约 process）
                handle_strategy_register(view);
                return;
            }
            case dztrader::FRAME_OUTPUT_UI:
            case dztrader::FRAME_UI_INPUT: {
                // 策略 I/O：含 instance_id (= 策略 ID) 帧，第一层处理（契约 strategy）。
                // 只做纯内存入队，SQLite 由独立写线程执行。
                handle_strategy_io_frame(view);
                return;
            }
            case dztrader::FRAME_REQUEST_MD_READER_REGISTER: {
                // 消费方为 master: instance_id = 目标行情通道名 (非 name_), 必须在第一层处理
                handle_md_reader_register(view);
                return;
            }
            case dztrader::FRAME_REQUEST_MD_READER_UNREGISTER: {
                handle_md_reader_unregister(view);
                return;
            }
            case dztrader::FRAME_ACCOUNT_STATUS: {
                // 契约 account-status: master 消费 2018 维护 网关→账户集 镜像
                handle_account_status(frame);
                return;
            }
            case dztrader::FRAME_TD_QUERY_ACCOUNT_STATUS: {
                // 契约 account-status: 2115 兜底应答 (镜像未命中回 Offline, gateway_name="")
                handle_query_account_status(frame);
                return;
            }
            case dztrader::FRAME_NOTIFY_MD_STARTED: {
                // 行情进程就绪宣告 (instance_id=行情进程名=通道名, 非 name_,
                // 必须第一层处理): 置位通道就绪, 此后读者接入可通过校验 (契约 shm)
                mark_md_channel_ready(view.ext_inst_id());
                return;
            }
            case dztrader::FRAME_SET_EVENT_SHM_CONFIG: {
                // 无 instance_id (dztrader::ExtFrameHeader): 目标唯一为 master。
                // 流程: decode -> set_shm_config (内部 validate+merge+save) -> rtn
                // 失败: catch -> 日志 + notify_ui -> rtn (旧值)
                try {
                    event_shm_config_.set_shm_config(shm::decode_ext_json<nlohmann::json>(view));
                } catch (const std::exception& e) {
                    SPDLOG_ERROR("set event shm config failed | error=\"{}\"", e.what());
                    // 正文纯 prose（review-checklist §2.6）：e.what() 是日志形态
                    // （`prose | k=v`），拼进正文等于把日志行端给用户。
                    notify_ui_.error("事件通道配置更新失败，已保留原有配置");
                }
                event_shm_config_.rtn_shm_config();
                reschedule_event_shm_maintenance();
                return;
            }
            default:
                break;
        }
        // 网关: 含 instance_id 帧必须匹配 instance_id == name_ (与 exe stem 一致)
        if (std::string_view(view.ext_inst_id()) != name_) {
            return;
        }
        // 第二层: 含 instance_id 帧 (instance_id == name_)
        switch (view.type()) {
            case dztrader::FRAME_SET_LOG_CONFIG: {
                // 帧头 instance_id == name_。payload = JSON patch。
                // 流程: decode -> set_log_config -> rtn
                // 失败: catch -> 日志 + notify_ui -> rtn (旧值)
                try {
                    log_config_.set_log_config(shm::decode_ext_inst_json<nlohmann::json>(view));
                } catch (const std::exception& e) {
                    SPDLOG_ERROR("set log config failed | error=\"{}\"", e.what());
                    // 同上：e.what() 带 `| k=v`，不能进用户正文。
                    notify_ui_.error("日志配置更新失败，已保留原有配置");
                }
                log_config_.rtn_log_config(event_writer_);
                return;
            }
            case dztrader::FRAME_FLUSH_LOG: {
                spdlog::default_logger()->flush();
                SPDLOG_INFO("log flushed by request");
                return;
            }
            default:
                break;
        }
    } catch (const std::exception& e) {
        SPDLOG_ERROR("handle_frame unexpected exception | error=\"{}\"", e.what());
    } catch (...) {
        SPDLOG_ERROR("handle_frame unexpected non-std exception");
    }
}

void ShmManager::handle_strategy_io_frame(const shm::FrameView& view) {
    // 帧布局首字段为 dztrader::FrameHeader，&view.header() 即帧首地址；共享校验按原始帧字节读取。
    const auto check =
        io::check_ext_inst_frame(reinterpret_cast<const std::byte*>(&view.header()), true);
    const uint32_t frame_size = view.frame_size();
    switch (check.status) {
        case io::ExtInstFrameStatus::FrameTooShort:
            SPDLOG_WARN("strategy io frame dropped | reason=frame_too_short frame_size={}",
                        frame_size);
            return;
        case io::ExtInstFrameStatus::PayloadOutOfFrame:
            SPDLOG_WARN(
                "strategy io frame dropped | reason=payload_out_of_frame frame_size={} "
                "data_size={}",
                frame_size, check.data_size);
            return;
        case io::ExtInstFrameStatus::InstanceIdNotTerminated:
            SPDLOG_WARN(
                "strategy io frame dropped | reason=instance_id_not_terminated frame_size={}",
                frame_size);
            return;
        case io::ExtInstFrameStatus::InstanceIdEmpty:
            SPDLOG_WARN("strategy io frame dropped | reason=empty_instance_id frame_size={}",
                        frame_size);
            return;
        case io::ExtInstFrameStatus::Ok:
            break;
    }
    if (strategy_io_writer_ == nullptr) {
        // 策略库降级启动（未注入写线程）：安全忽略策略 I/O 帧
        return;
    }

    platform::StrategyIoRecord record;
    record.strategy_id.assign(check.instance_id, check.instance_id_length);
    record.direction = view.type() == dztrader::FRAME_OUTPUT_UI ? "out" : "in";
    record.ts = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count();
    const auto* payload = reinterpret_cast<const char*>(check.payload);
    record.content = platform::sanitize_utf8_replace(std::string_view(payload, check.data_size));
    strategy_io_writer_->enqueue(std::move(record));
}

void ShmManager::handle_logical_position_frame(const std::byte* frame) {
    try {
        const shm::FrameView view(frame);
        constexpr auto kMin = sizeof(dztrader::FrameHeader) + sizeof(dztrader::LogicalPosition);
        if (view.frame_size() < kMin) {
            SPDLOG_WARN("logical position frame rejected | reason=short_payload frame_size={}",
                        view.frame_size());
            return;
        }
        dztrader::LogicalPosition pos;
        std::memcpy(&pos, &view.payload<dztrader::LogicalPosition>(), sizeof(pos));
        // 定长 char 数组字段有界读取（未以 NUL 结尾时取满容量，不越界读相邻字段）
        const std::string account_id = bounded_field(pos.account_id, sizeof(pos.account_id));
        const std::string instrument_id =
            bounded_field(pos.instrument_id, sizeof(pos.instrument_id));
        const std::string strategy_id = bounded_field(pos.strategy_id, sizeof(pos.strategy_id));
        if (!logical_positions_.apply(strategy_id, account_id, instrument_id, pos.net_volume)) {
            SPDLOG_WARN(
                "logical position frame ignored | reason=invalid_strategy_id "
                "strategy_id=\"{}\"",
                strategy_id);
            return;
        }
    } catch (const std::exception& e) {
        SPDLOG_ERROR("handle logical position failed | error=\"{}\"", e.what());
    } catch (...) {
        SPDLOG_ERROR("handle logical position failed | error=\"unknown exception\"");
    }
}

void ShmManager::handle_account_status(const std::byte* frame) {
    try {
        const shm::FrameView view(frame);
        constexpr auto kMin = sizeof(dztrader::FrameHeader) + sizeof(dztrader::AccountStatus);
        if (view.frame_size() < kMin) {
            SPDLOG_WARN("account status frame rejected | reason=short_payload frame_size={}",
                        view.frame_size());
            return;
        }
        dztrader::AccountStatus status;
        std::memcpy(&status, &view.payload<dztrader::AccountStatus>(), sizeof(status));
        const std::string gateway(status.gateway_name);
        if (gateway.empty()) {
            // gateway_name 空串 = 平台生成帧 (查询兜底 / td 退出代推), 无网关归属, 整帧不入镜像
            // (ADR 0058); 这同时保证 master 自己的回声不会污染镜像
            return;
        }
        if (status.state == dztrader::AccountState::Offline) {
            // Offline = 账户退出该网关的管理 (td 断开 / 删账户 / 退出前自推): 从镜像移除。
            // 否则 dead-td 下残留镜像会抑制 dztrader::FRAME_TD_QUERY_ACCOUNT_STATUS 兜底,
            // 策略静默挂死 (audit A-F1); 重启后 td 快照 (LoggingIn/Ready) 重建镜像
            auto git = td_account_mirror_.find(gateway);
            if (git != td_account_mirror_.end()) {
                git->second.erase(std::string(status.account_id));
                if (git->second.empty()) {
                    td_account_mirror_.erase(git);
                }
            }
            return;
        }
        td_account_mirror_[gateway].insert(std::string(status.account_id));
        SPDLOG_DEBUG("account mirror updated | gateway={} account={} state={}", gateway,
                     std::string_view(status.account_id), static_cast<int>(status.state));
    } catch (const std::exception& e) {
        SPDLOG_ERROR("handle account status failed | error=\"{}\"", e.what());
    }
}

void ShmManager::handle_query_account_status(const std::byte* frame) {
    try {
        const shm::FrameView view(frame);
        constexpr auto kMin = sizeof(dztrader::FrameHeader) + sizeof(dztrader::AccountStatusReq);
        if (view.frame_size() < kMin) {
            return;
        }
        dztrader::AccountStatusReq req;
        std::memcpy(&req, &view.payload<dztrader::AccountStatusReq>(), sizeof(req));
        const std::string queried(req.account_id);
        if (queried.empty()) {
            return;  // 全量查询交给各 td 权威应答, master 不兜底
        }
        for (const auto& [gateway, accounts] : td_account_mirror_) {
            if (accounts.count(queried) > 0) {
                return;  // 该账户归属某网关, td 会权威应答
            }
        }
        // 无任何运行中网关管理该账户: 兜底 Offline (gateway_name 空串 = 平台生成帧, ADR 0058)
        dztrader::AccountStatus fallback{};
        dztrader::copy_string(fallback.account_id, queried.c_str(), true);
        fallback.state = dztrader::AccountState::Offline;
        fallback.date = dztrader::Date::INVALID;
        platform::write_struct(event_writer_, dztrader::FRAME_ACCOUNT_STATUS, fallback);
        SPDLOG_INFO("account status fallback | account={} reason=no_gateway_manages", queried);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("handle query account status failed | error=\"{}\"", e.what());
    }
}

void ShmManager::notify_td_stopped(std::string_view gateway_name) {
    auto it = td_account_mirror_.find(std::string(gateway_name));
    if (it == td_account_mirror_.end()) {
        return;  // 无镜像 (td 从未上报) 为 no-op
    }
    for (const auto& account : it->second) {
        dztrader::AccountStatus status{};
        dztrader::copy_string(status.account_id, account.c_str(), true);
        // ADR 0058: 平台生成的帧 gateway_name 留空串 (非权威兜底; 空串 ⇔ 平台生成)
        status.state = dztrader::AccountState::Offline;
        status.date = dztrader::Date::INVALID;
        platform::write_struct(event_writer_, dztrader::FRAME_ACCOUNT_STATUS, status);
    }
    SPDLOG_INFO("td stopped, accounts marked offline | gateway={} count={}", gateway_name,
                it->second.size());
    // 推完 Offline 即清镜像 (契约 account-status: 镜像 = 运行中网关当前管理的账户集;
    // td 已退出不再"管理"任何账户 —— 保留会抑制 2115 兜底, dead-td 下策略静默挂死)
    forget_td_accounts(gateway_name);
}

void ShmManager::forget_td_accounts(std::string_view gateway_name) {
    if (td_account_mirror_.erase(std::string(gateway_name)) > 0) {
        SPDLOG_INFO("td account mirror cleared | gateway={}", gateway_name);
    }
}

void ShmManager::handle_process_control(const shm::FrameView& view) {
    platform::ProcessControlReq req;
    try {
        req = shm::decode_ext_json<platform::ProcessControlReq>(view);
    } catch (const std::exception& e) {
        // 坏 payload（非 JSON / 缺 action/target / 枚举非法 / config=null）：
        // 无法配对 event（action/target 未知），仅日志 + NOTIFY_UI 弹窗；
        // 前端 pending 按总则 §7 超时兜底
        SPDLOG_ERROR("process control decode failed | error=\"{}\"", e.what());
        // 正文纯 prose（review-checklist §2.6）：e.what() 是日志形态，详情留在日志里。
        notify_ui_.error("进程控制请求无效，已忽略");
        return;
    }
    SPDLOG_INFO("process control received | action={} target={}", magic_enum::enum_name(req.action),
                req.target);
    if (!supervisor_ || !process_config_store_) {
        const std::string err =
            std::format("process control unavailable | supervisor={} store={}",
                        static_cast<bool>(supervisor_), static_cast<bool>(process_config_store_));
        SPDLOG_WARN("{}", err);
        if (supervisor_) {
            supervisor_->send_process_status(req.target, ChildState::Crashed, 0, err,
                                             process_event_of(req.action, false));
        }
        return;
    }
    switch (req.action) {
        case platform::ProcessAction::Start:
            handle_process_start(req);
            return;
        case platform::ProcessAction::Stop:
            handle_process_stop(req);
            return;
        case platform::ProcessAction::Remove:
            handle_process_remove(req);
            return;
    }
}

void ShmManager::handle_process_start(const platform::ProcessControlReq& req) {
    // 0. 整体关闭期间拒绝 Start: 避免动态注册写入配置却不启动 (半应用副作用),
    //    以及新进程不在关闭批次内导致关闭悬停 (自检收尾)。与 stop_process 守卫对称。
    if (supervisor_->is_shutting_down()) {
        const std::string err =
            std::format("start rejected, full shutdown in progress | target={}", req.target);
        SPDLOG_WARN("{}", err);
        // 正文纯 prose（review-checklist §2.6）：`err` 仍按日志形态进日志与 status。
        notify_ui_.error(std::format("正在关闭，无法启动进程 {}", req.target));
        supervisor_->send_process_status(req.target, ChildState::Crashed, 0, err,
                                         platform::ProcessEvent::StartFailed);
        return;
    }
    // 1. 未注册 target（契约 process修订）: 实时扫描 App Root, 找到同名网关 exe 则
    //    动态注册（registry + dztraderd.json + store 镜像）后继续启动流程;
    //    exe 不存在或非网关进程（策略有独立注册流程）才回 StartFailed。
    bool dynamically_registered = false;
    if (!supervisor_->find_registry_entry(req.target)) {
        const auto* scanned = supervisor_->find_exe_by_stem(req.target);
        if (!scanned) {
            const std::string err =
                std::format("target not registered and exe not found | target={}", req.target);
            SPDLOG_WARN("{}", err);
            notify_ui_.error(std::format("未注册的进程 {} 找不到对应的可执行文件", req.target));
            supervisor_->send_process_status(req.target, ChildState::Crashed, 0, err,
                                             platform::ProcessEvent::StartFailed);
            return;
        }
        if (scanned->category != Category::GatewayMd && scanned->category != Category::GatewayTd) {
            // 非网关进程（策略等）有独立注册流程, 不在 Start 时动态注册
            const std::string err =
                std::format("target not registered and not a gateway | target={}", req.target);
            SPDLOG_WARN("{}", err);
            notify_ui_.error(std::format("{} 不是网关进程，不能从进程控制启动", req.target));
            supervisor_->send_process_status(req.target, ChildState::Crashed, 0, err,
                                             platform::ProcessEvent::StartFailed);
            return;
        }
        try {
            register_dynamic_gateway(*scanned);
            dynamically_registered = true;
        } catch (const std::exception& e) {
            const std::string err = std::format("dynamic register failed | target={} error=\"{}\"",
                                                req.target, e.what());
            SPDLOG_ERROR("{}", err);
            notify_ui_.error(std::format("进程 {} 注册失败，请检查配置文件", req.target));
            supervisor_->send_process_status(req.target, ChildState::Crashed, 0, err,
                                             platform::ProcessEvent::StartFailed);
            return;
        }
    }
    const auto* registered_entry = supervisor_->find_registry_entry(req.target);
    const bool is_strategy =
        registered_entry != nullptr && registered_entry->category == Category::Strategy;
    if (is_strategy) {
        // 策略条目（契约 process「期望运行态（enabled）」）：Start 被受理 -> 配置 patch（若有）
        // 与 enabled=true 一起持久化并应用（失败强保证不变、不启动）；随后推全量配置帧，
        // 再推状态帧（帧顺序固定：先 RTN_PROCESS_CONFIG 后 RTN_PROCESS_STATUS）。
        try {
            process_config_store_->set_strategy_enabled(req.target, true, req.config);
        } catch (const std::exception& e) {
            const std::string err = std::format(
                "start config apply failed | target={} error=\"{}\"", req.target, e.what());
            SPDLOG_ERROR("{}", err);
            notify_ui_.error(std::format("进程 {} 的配置未能应用，启动已取消", req.target));
            process_config_store_->rtn_process_config();  // 回滚旧值（enabled 保持不变）
            supervisor_->send_process_status(req.target, ChildState::Crashed, 0, err,
                                             platform::ProcessEvent::StartFailed);
            return;  // 不启动（契约 process）
        }
        process_config_store_->rtn_process_config();  // 全量新值（enabled=true）
    } else if (req.config) {
        // 2. 携带 config：先应用（等价 SET），帧顺序：先 dztrader::FRAME_RTN_PROCESS_CONFIG 后
        // dztrader::FRAME_RTN_PROCESS_STATUS（契约 process）
        try {
            process_config_store_->set_process_config(req.target, *req.config);
        } catch (const std::exception& e) {
            const std::string err = std::format(
                "start config apply failed | target={} error=\"{}\"", req.target, e.what());
            SPDLOG_ERROR("{}", err);
            notify_ui_.error(std::format("进程 {} 的配置未能应用，启动已取消", req.target));
            process_config_store_->rtn_process_config();  // 回滚旧值（store 强保证内部不变）
            supervisor_->send_process_status(req.target, ChildState::Crashed, 0, err,
                                             platform::ProcessEvent::StartFailed);
            return;  // 不启动（契约 process）
        }
        process_config_store_->rtn_process_config();  // 全量新值
    } else if (dynamically_registered) {
        // 动态注册的新条目同步给 dzweb（注册守卫依赖 process_config 条目, 必须先于 116）
        process_config_store_->rtn_process_config();
    }
    // 幂等：已在运行（契约 process，重试安全；已 Running/Stopping 均视为成功）
    if (auto existing = supervisor_->find_child(req.target);
        existing && existing->state() != ChildState::Stopped) {
        supervisor_->send_process_status(req.target, existing->state(),
                                         static_cast<int>(existing->pid()), "",
                                         platform::ProcessEvent::StartSucceeded);
        return;
    }
    // 3. 启动（page_size 走配置文件读取，不再有 override）
    try {
        // md 通道由 launch_child 在启动 GatewayMd 时创建（唯一入口）
        bool started = supervisor_->start_process(req.target);
        // 仅 md 网关需要刷新行情通道订阅者缓存 (策略/td/web 不订阅行情通道,
        // 策略读者由 pre_register_strategy_reader 独立处理)
        const auto* entry = supervisor_->find_registry_entry(req.target);
        if (entry && entry->category == Category::GatewayMd) {
            notify_md_channel_subscriber_update(req.target);
        }
        if (started) {
            // 真实 pid：从 supervisor 的 child 查询（契约示例第 162 行 pid: 12345）
            const auto child = supervisor_->find_child(req.target);
            supervisor_->send_process_status(req.target, ChildState::Running,
                                             child ? static_cast<int>(child->pid()) : 0, "",
                                             platform::ProcessEvent::StartSucceeded);
            return;
        }
        // start_process 返回 false 可能因策略进 pending (等待行情源) 或 spawn 失败
        // (Crashed 已推)。pending 场景: start 请求已被受理, 回 StartSucceeded +
        // Starting + message (契约 process: Starting 用于启动流程存在可感知延迟的
        // 场景; event 缺失会让前端 startPending 悬挂到超时兜底)。
        if (entry && entry->category == Category::Strategy) {
            std::string pending_msg;
            if (supervisor_->is_pending_strategy(req.target, pending_msg)) {
                SPDLOG_INFO("strategy start deferred, md source pending | target={} msg=\"{}\"",
                            req.target, pending_msg);
                supervisor_->send_process_status(req.target, ChildState::Starting, 0, pending_msg,
                                                 platform::ProcessEvent::StartSucceeded);
                return;
            }
        }
        // spawn 失败：配置保留（契约 process；118 已推新值）
        // 失败原因取 launch_child 已记录到 crash_state 的具体 message（如
        // python interpreter not found / spawn child failed），无记录再退回通用文案。
        std::string err = std::format("start_process returned false | target={}", req.target);
        if (const auto crash = supervisor_->crash_state(req.target);
            crash && !crash->message.empty()) {
            err = crash->message;
        }
        SPDLOG_WARN("{}", err);
        // 与下面 catch 分支是同一件事（启动没成），措辞保持一致（复审 finding：同一文件里
        // 「未能启动」/「启动失败」两种说法并存）。
        notify_ui_.error(std::format("进程 {} 启动失败，请查看日志了解原因", req.target));
        supervisor_->send_process_status(req.target, ChildState::Crashed, 0, err,
                                         platform::ProcessEvent::StartFailed);
    } catch (const std::exception& e) {
        const std::string err =
            std::format("start failed | target={} error=\"{}\"", req.target, e.what());
        SPDLOG_ERROR("{}", err);
        notify_ui_.error(std::format("进程 {} 启动失败，请查看日志了解原因", req.target));
        supervisor_->send_process_status(req.target, ChildState::Crashed, 0, err,
                                         platform::ProcessEvent::StartFailed);
    }
}

void ShmManager::handle_process_stop(const platform::ProcessControlReq& req) {
    const auto* entry = supervisor_->find_registry_entry(req.target);
    if (!entry) {
        const std::string err = std::format("target not registered | target={}", req.target);
        SPDLOG_WARN("{}", err);
        notify_ui_.error(std::format("未注册的进程 {} 无法停止", req.target));
        supervisor_->send_process_status(req.target, ChildState::Stopped, 0, err,
                                         platform::ProcessEvent::StopFailed);
        return;
    }
    if (entry->category == Category::Strategy) {
        // 策略条目（契约 process「期望运行态（enabled）」）：Stop 被受理 -> enabled=false
        // 持久化并推配置帧（先于状态帧）；持久化失败 -> enabled 不变 + 旧配置帧 + StopFailed。
        try {
            process_config_store_->set_strategy_enabled(req.target, false);
        } catch (const std::exception& e) {
            const std::string err = std::format("stop config apply failed | target={} error=\"{}\"",
                                                req.target, e.what());
            SPDLOG_ERROR("{}", err);
            notify_ui_.error(std::format("进程 {} 停止失败，请查看日志了解原因", req.target));
            process_config_store_->rtn_process_config();  // 旧值（enabled 保持不变）
            auto child = supervisor_->find_child(req.target);
            ChildState state = ChildState::Stopped;
            std::string msg = err;
            int pid = 0;
            bool restart_pending = false;
            if (child) {
                state = child->state();
                msg = err;
                pid = static_cast<int>(child->pid());
            } else {
                std::string pending_msg;
                if (supervisor_->is_pending_strategy(req.target, pending_msg)) {
                    state = ChildState::Starting;
                    msg = pending_msg;
                } else if (auto crash = supervisor_->crash_state(req.target)) {
                    state = ChildState::Crashed;
                    msg = crash->message;
                    restart_pending = crash->restart_pending;
                }
            }
            supervisor_->send_process_status(req.target, state, pid, msg,
                                             platform::ProcessEvent::StopFailed, restart_pending);
            return;
        }
        process_config_store_->rtn_process_config();  // 全量新值（enabled=false）
        supervisor_->remove_pending_strategy(req.target);
        auto child = supervisor_->find_child(req.target);
        if (!child) {
            // 无 child：清 pending（等待行情源）与挂起重启定时器/崩溃记录
            auto crash = supervisor_->cancel_pending_restart_for_stop(req.target);
            if (crash) {
                // 等待重启的 Crashed：取消定时器、restart_pending=false、状态保持 Crashed
                supervisor_->send_process_status(req.target, ChildState::Crashed, 0, crash->message,
                                                 platform::ProcessEvent::StopSucceeded, false);
            } else {
                // pending（等待行情源）或已 Stopped：移除 pending 后推 Stopped
                supervisor_->send_process_status(req.target, ChildState::Stopped, 0, "",
                                                 platform::ProcessEvent::StopSucceeded);
            }
            return;
        }
        try {
            // 成功受理的 Stop 同时取消挂起重启（若有）与计数
            supervisor_->cancel_pending_restart(req.target);
            supervisor_->stop_process(req.target);
            auto after = supervisor_->find_child(req.target);
            supervisor_->send_process_status(req.target, ChildState::Stopping,
                                             after ? static_cast<int>(after->pid()) : 0, "",
                                             platform::ProcessEvent::StopSucceeded);
        } catch (const std::exception& e) {
            const std::string err =
                std::format("stop failed | target={} error=\"{}\"", req.target, e.what());
            SPDLOG_ERROR("{}", err);
            notify_ui_.error(std::format("进程 {} 停止失败，请查看日志了解原因", req.target));
            supervisor_->send_process_status(req.target, ChildState::Stopping, 0, err,
                                             platform::ProcessEvent::StopFailed);
        }
        return;
    }
    // 幂等：无 child（未运行）→ 直接成功（契约 process）
    if (!supervisor_->find_child(req.target)) {
        // 显式停止取消挂起的退避重启 (崩溃退避窗口内 Stop 后不应再被定时器拉起)
        supervisor_->cancel_pending_restart(req.target);
        supervisor_->send_process_status(req.target, ChildState::Stopped, 0, "",
                                         platform::ProcessEvent::StopSucceeded);
        return;
    }
    try {
        supervisor_->stop_process(req.target);
        auto child = supervisor_->find_child(req.target);
        supervisor_->send_process_status(req.target, ChildState::Stopping,
                                         child ? static_cast<int>(child->pid()) : 0, "",
                                         platform::ProcessEvent::StopSucceeded);
    } catch (const std::exception& e) {
        const std::string err =
            std::format("stop failed | target={} error=\"{}\"", req.target, e.what());
        SPDLOG_ERROR("{}", err);
        notify_ui_.error(std::format("进程 {} 停止失败，请查看日志了解原因", req.target));
        supervisor_->send_process_status(req.target, ChildState::Stopping, 0, err,
                                         platform::ProcessEvent::StopFailed);
    }
}

void ShmManager::handle_process_remove(const platform::ProcessControlReq& req) {
    auto child = supervisor_->find_child(req.target);
    const auto* entry = supervisor_->find_registry_entry(req.target);
    if (!child && !entry) {
        const std::string err = std::format("target not found | name={}", req.target);
        SPDLOG_WARN("{}", err);
        // 契约 process: Remove 对未注册 target 必须发 NOTIFY_UI 错误级别通知（四件套，
        // 总则 §8）。ADR 0080 起默认只进消息中心、不出 toast（本条属配置/校验类失败，
        // 不在 toast 白名单），因此不传 popup。
        // 正文纯 prose（review-checklist §2.6）：err 仍按日志形态进日志与 status。
        notify_ui_.error(std::format("未注册的进程 {} 无法移除", req.target));
        supervisor_->send_process_status(
            req.target, ChildState::Stopped, 0, err,
            platform::ProcessEvent::RemoveFailed);  // 不幂等（契约 process）
        return;
    }
    // category 按值拷贝: store remove 经 apply 回调会 erase registry vector 条目,
    // 使 entry 指针失效 (悬空解引用会读到错误类别, 最坏误删 td 源的 shm 目录)
    const Category category = entry ? entry->category : Category::GatewayMd;
    // 先删配置并推 118（条目消失 = 移除完成的权威信号，契约 process）
    try {
        process_config_store_->remove(req.target);
    } catch (const std::exception& e) {
        const std::string err =
            std::format("remove config failed | target={} error=\"{}\"", req.target, e.what());
        SPDLOG_ERROR("{}", err);
        notify_ui_.error(std::format("进程 {} 的配置未能删除，移除已取消", req.target));
        supervisor_->send_process_status(req.target, ChildState::Stopped, 0, err,
                                         platform::ProcessEvent::RemoveFailed);
        return;
    }
    process_config_store_->rtn_process_config();
    // 清除策略 pending 与挂起重启定时器/崩溃记录，避免移除后遗留定时器把已移除进程复活
    supervisor_->remove_pending_strategy(req.target);
    supervisor_->cancel_pending_restart(req.target);
    // 停止/兜底（防御性 catch：异常时仍回 RemoveFailed，契约 process）
    try {
        supervisor_->mark_remove_pending(req.target);
        if (!child) {
            supervisor_->notify_removed_for_inactive(req.target, category);
        } else {
            supervisor_->stop_process(req.target);
        }
        supervisor_->send_process_status(req.target,
                                         child ? ChildState::Stopping : ChildState::Stopped,
                                         child ? static_cast<int>(child->pid()) : 0, "",
                                         platform::ProcessEvent::RemoveSucceeded);
    } catch (const std::exception& e) {
        const std::string err =
            std::format("remove stop failed | target={} error=\"{}\"", req.target, e.what());
        SPDLOG_ERROR("{}", err);
        notify_ui_.error(std::format("进程 {} 移除过程中停止失败，请查看日志了解原因", req.target));
        supervisor_->send_process_status(
            req.target, child ? ChildState::Stopping : ChildState::Stopped,
            child ? static_cast<int>(child->pid()) : 0, err, platform::ProcessEvent::RemoveFailed);
    }
}

void ShmManager::handle_set_process_config(const shm::FrameView& view) {
    platform::SetProcessConfigReq req;
    try {
        req = shm::decode_ext_json<platform::SetProcessConfigReq>(view);
    } catch (const std::exception& e) {
        // 坏 payload（config 缺失/null、target 缺失/非字符串）：四件套
        // （日志 + NOTIFY_UI 弹窗 + 回 RTN_PROCESS_CONFIG 旧值，store 镜像不变）
        SPDLOG_ERROR("set process config decode failed | error=\"{}\"", e.what());
        // 正文纯 prose（review-checklist §2.6）：e.what() 自身是 `prose | k=v` 形态
        // （如 "invalid process config patch | target=… error=…"），直接拼进正文就是
        // 把日志行原样端给用户。错误详情留在上面那行日志里。
        notify_ui_.error("进程配置更新失败，请求内容无法解析");
        if (process_config_store_) {
            process_config_store_->rtn_process_config();
        }
        return;
    }
    if (!process_config_store_) {
        SPDLOG_WARN("process config store not set, ignoring set process config");
        return;
    }
    try {
        process_config_store_->set_process_config(req.target, req.config);
        SPDLOG_INFO("process config updated | target={}", req.target);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("set process config failed | target={} error=\"{}\"", req.target, e.what());
        // 同上：e.what() 带 `| k=v`，不能拼进用户正文；告知「哪件事失败了 + 配置已回滚」。
        notify_ui_.error(std::format("进程 {} 的配置更新失败，已保留原有配置", req.target));
        // store 强保证：内部不变，推 118 为回滚旧值
    }
    process_config_store_->rtn_process_config();  // 成功推新值 / 失败推旧值（契约 process）
}

void ShmManager::handle_set_strategy_console_config(const shm::FrameView& view) {
    nlohmann::json payload;
    try {
        payload = shm::decode_ext_json<nlohmann::json>(view);
    } catch (const std::exception& e) {
        // 非法 JSON：四件套处理（日志 + NOTIFY_UI + 回全量旧值；配置不变）
        SPDLOG_ERROR("set strategy console config decode failed | error=\"{}\"", e.what());
        notify_ui_.error("策略控制台配置更新失败，已保留原有配置");
        report_strategy_console_config();
        return;
    }
    if (!payload.is_object()) {
        SPDLOG_ERROR("set strategy console config rejected | reason=payload_not_object");
        notify_ui_.error("策略控制台配置更新失败，已保留原有配置");
        report_strategy_console_config();
        return;
    }
    const StrategyConsoleConfigParseResult parsed = parse_strategy_console_config(payload);
    if (!parsed.ok) {
        SPDLOG_ERROR("set strategy console config rejected | reason=invalid_config error=\"{}\"",
                     parsed.error);
        notify_ui_.error("策略控制台配置更新失败，已保留原有配置");
        report_strategy_console_config();
        return;
    }
    try {
        save_strategy_console_config(config_path_, parsed.config);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("set strategy console config persist failed | error=\"{}\"", e.what());
        notify_ui_.error("策略控制台配置保存失败，已保留原有配置");
        report_strategy_console_config();
        return;
    }
    // 持久化成功后才更新内存生效值：新间隔立即用于下一次定时触发（下一轮清理）。
    strategy_console_config_ = parsed.config;
    reschedule_strategy_cleanup();
    if (parsed.clamped) {
        SPDLOG_INFO("strategy console config updated, interval clamped | requested={} clamped={}",
                    parsed.requested_cleanup_interval_sec,
                    strategy_console_config_.cleanup_interval_sec);
    } else {
        SPDLOG_INFO(
            "strategy console config updated | max_rows_per_strategy={} max_age_days={} "
            "max_total_rows={} cleanup_interval_sec={}",
            strategy_console_config_.max_rows_per_strategy, strategy_console_config_.max_age_days,
            strategy_console_config_.max_total_rows, strategy_console_config_.cleanup_interval_sec);
    }
    report_strategy_console_config();
}

void ShmManager::handle_strategy_register(const shm::FrameView& view) {
    nlohmann::json payload;
    try {
        payload = shm::decode_ext_json<nlohmann::json>(view);
    } catch (const std::exception& e) {
        // 非法 JSON：无法关联 request_id，仅记日志（不推帧）
        SPDLOG_ERROR("strategy register decode failed | error=\"{}\"", e.what());
        return;
    }
    if (!payload.is_object()) {
        SPDLOG_ERROR("strategy register rejected | reason=payload_not_object");
        return;
    }
    const std::optional<int64_t> request_id =
        payload.contains("request_id") ? positive_request_id(payload["request_id"]) : std::nullopt;
    if (!request_id) {
        // request_id 缺失/非正整数：无法配对响应，仅记日志（不推帧）
        SPDLOG_ERROR("strategy register rejected | reason=invalid_request_id");
        return;
    }
    const auto reply_failure = [this, request_id = *request_id](const std::string& code,
                                                                const std::string& error) {
        nlohmann::json resp = {
            {"request_id", request_id}, {"ok", false}, {"code", code}, {"error", error}};
        platform::write_ext_json(event_writer_, dztrader::FRAME_RTN_STRATEGY_REGISTER, resp);
    };
    // request_id 合法后，任何失败只回 RTN_STRATEGY_REGISTER 失败结果，无副作用
    const nlohmann::json strategy =
        payload.contains("strategy") ? payload["strategy"] : nlohmann::json();
    const auto result =
        platform::validate_strategy_register_entry(strategy, strategy_entry_context());
    if (!result.ok()) {
        const std::string code = result.code.value_or("invalid_strategy_entry");
        SPDLOG_WARN(
            "strategy register validation failed | request_id={} name={} code={} error=\"{}\"",
            *request_id, result.name, code, result.error);
        reply_failure(code, result.error);
        return;
    }
    const std::string& name = result.name;
    // 重名检查按 ASCII 大小写不敏感：遍历 registry 全部条目（含非策略条目，防止镜像键
    // 冲突；registry 与 process_config_store 同步维护）。命中即拒绝且不改配置/registry/文件。
    const std::string lookup_key = platform::strategy_id_lookup_key(name);
    bool name_taken = false;
    if (supervisor_) {
        for (const auto& existing : supervisor_->registry_entries()) {
            if (platform::strategy_id_lookup_key(existing.name) == lookup_key) {
                name_taken = true;
                break;
            }
        }
    }
    if (name_taken) {
        SPDLOG_WARN("strategy register rejected, already exists | request_id={} name={}",
                    *request_id, name);
        reply_failure("strategy_exists", "strategy already exists: " + name);
        return;
    }
    if (!supervisor_ || !process_config_store_) {
        SPDLOG_ERROR("strategy register unavailable | request_id={} name={} supervisor={} store={}",
                     *request_id, name, static_cast<bool>(supervisor_),
                     static_cast<bool>(process_config_store_));
        reply_failure("config_persist_failed", "strategy registration unavailable");
        return;
    }
    const ProcessEntry entry = strategy_entry_from_full(name, result.full_config);
    try {
        // 先注册 registry：persist_process_config 依赖 registry 条目判定 category=Strategy
        supervisor_->register_strategy(entry);
    } catch (const Exception& e) {
        const bool duplicate = e.code() == dztrader::ErrorCode::AlreadyExists;
        SPDLOG_ERROR("strategy registry register failed | request_id={} name={} error=\"{}\"",
                     *request_id, name, e.what());
        reply_failure(
            duplicate ? "strategy_exists" : "config_persist_failed",
            duplicate ? "strategy already exists: " + name : "strategy registration failed");
        return;
    } catch (const std::exception& e) {
        SPDLOG_ERROR("strategy registry register failed | request_id={} name={} error=\"{}\"",
                     *request_id, name, e.what());
        reply_failure("config_persist_failed", "strategy registration failed");
        return;
    }
    try {
        // store 注册：持久化写 dztraderd.json strategy 数组 + apply 更新 registry + 镜像
        process_config_store_->register_process(name, result.full_config);
    } catch (const std::exception& e) {
        // 回滚 registry（store 强保证镜像/文件未改），避免 ghost 条目
        supervisor_->unregister_entry(name);
        SPDLOG_ERROR("strategy persist failed | request_id={} name={} error=\"{}\"", *request_id,
                     name, e.what());
        reply_failure("config_persist_failed", "failed to persist strategy config");
        return;
    }
    // 成功帧顺序固定：RTN_PROCESS_CONFIG 全量 → RTN_PROCESS_STATUS → RTN_STRATEGY_REGISTER
    process_config_store_->rtn_process_config();
    supervisor_->send_process_status(name, ChildState::Stopped, 0, "", std::nullopt);
    nlohmann::json resp = {{"request_id", *request_id}, {"ok", true}};
    platform::write_ext_json(event_writer_, dztrader::FRAME_RTN_STRATEGY_REGISTER, resp);
    SPDLOG_INFO("strategy registered | request_id={} name={} md_source={}", *request_id, name,
                entry.md_source);
}

void ShmManager::send_shutdown(std::string_view target) {
    // 写 SHUTDOWN 帧：instance_id 为 target（仅匹配的进程执行）
    // 必须通知订阅者: 子进程阻塞在 event_queue->wait() (信号量等待),
    // 不 notify 的话子进程永远收不到 SHUTDOWN, master 超时后强制 terminate,
    // exit_code 非 0 触发 restart 策略, 进程被重新拉起, 导致 UI "删除此行情源" 删不掉
    platform::write_ext_inst_raw(event_writer_, dztrader::FRAME_SHUTDOWN, target);
}

void ShmManager::report_log_config() { log_config_.rtn_log_config(event_writer_); }

void ShmManager::report_shm_config() { event_shm_config_.rtn_shm_config(); }

void ShmManager::report_strategy_console_config() {
    // 无 instance_id 帧，全量四字段（契约 process dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG）
    platform::write_ext_json(event_writer_, dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG,
                             strategy_console_config_json(strategy_console_config_));
}

void ShmManager::report_logical_positions() {
    // 无 instance_id 帧（JSON ext），全量非零条目（契约 strategy
    // dztrader::FRAME_RTN_LOGICAL_POSITIONS）
    platform::write_ext_json(event_writer_, dztrader::FRAME_RTN_LOGICAL_POSITIONS,
                             platform::logical_positions_to_json(logical_positions_.snapshot()));
}

void ShmManager::clear_logical_positions(std::string_view strategy_id) {
    const auto removed = logical_positions_.clear_strategy(strategy_id);
    if (removed > 0) {
        SPDLOG_INFO("logical positions cleared | strategy_id={} entries={}", strategy_id, removed);
    }
}

void ShmManager::report_full_snapshot() {
    report_log_config();
    report_shm_config();
    report_strategy_console_config();
    report_logical_positions();
    // 进程配置全量（118，契约 process）
    if (process_config_store_) {
        process_config_store_->rtn_process_config();
    }
    // 每个注册进程一条状态（116，event 缺失=自发，契约 process）
    if (supervisor_) {
        for (const auto& entry : supervisor_->registry_entries()) {
            auto child = supervisor_->find_child(entry.name);
            // pending 策略: 仅 enabled=true 时保持 Starting + message (契约 4.4 快照一致性,
            // 不能因 find_child 为 null 回退成 Stopped)
            std::string pending_msg;
            if (!child && entry.category == Category::Strategy && entry.enabled &&
                supervisor_->is_pending_strategy(entry.name, pending_msg)) {
                supervisor_->send_process_status(entry.name, ChildState::Starting, 0, pending_msg);
                continue;
            }
            if (!child) {
                // 无 child 且最近一次为崩溃/等待重启（含达上限、enabled=false、spawn 失败）:
                // 推 Crashed + 对应 message + restart_pending（仅挂起定时器期间 true）
                if (auto crash = supervisor_->crash_state(entry.name)) {
                    supervisor_->send_process_status(entry.name, ChildState::Crashed, 0,
                                                     crash->message, std::nullopt,
                                                     crash->restart_pending);
                    continue;
                }
            }
            supervisor_->send_process_status(entry.name,
                                             child ? child->state() : ChildState::Stopped,
                                             child ? static_cast<int>(child->pid()) : 0);
        }
        SPDLOG_INFO("full snapshot reported | configs + logical positions + {} processes",
                    supervisor_->registry_entries().size());
    } else {
        SPDLOG_WARN("full snapshot reported, supervisor not set, configs + logical positions only");
    }
}

void ShmManager::write_process_status(const platform::ProcessStatus& status) {
    try {
        platform::write_ext_json(event_writer_, dztrader::FRAME_RTN_PROCESS_STATUS, status);
    } catch (const std::exception& e) {
        SPDLOG_WARN("failed to write process status | name={} error=\"{}\"", status.name, e.what());
    }
}

void ShmManager::remove_reader(std::string_view name) {
    // 兜底清理订阅者: 仅调 event_meta_->remove_reader, 不通知子进程
    // (子进程已不运行, 无需通知; 与 unregister_subscriber 的差异见头文件注释)
    if (!event_meta_) {
        return;
    }
    try {
        event_meta_->remove_reader(std::string(name));
    } catch (const std::exception& e) {
        SPDLOG_WARN("failed to remove reader | name={} error=\"{}\"", name, e.what());
    }
}

}  // namespace dztrader::master
