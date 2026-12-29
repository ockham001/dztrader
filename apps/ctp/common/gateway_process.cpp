#include "common/gateway_process.h"

#include <atomic>
#include <csignal>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <dztrader/core/encoding.h>
#include <dztrader/core/json_section.h>
#include <dztrader/core/path.h>
#include <dztrader/core/this_process.h>
#include <dztrader/log/log.h>
#include <dztrader/platform/log_config.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/named_semaphore.h>

namespace dztrader::ctp {
namespace {

// 进程级唯一信号状态: 信号触发的优雅退出标志, 主循环检查后 break
std::atomic<bool> g_shutdown_requested{false};
// event_sem 指针, 信号处理器通过它唤醒主循环的 event_queue_->wait()
// atomic 保证信号处理器与主线程的读写无 UB (仅退出路径, 不在热路径)
std::atomic<shm::NamedSemaphore*> g_event_sem{nullptr};

// 信号处理器只做异步信号安全操作, 这两个原子必须是 lock-free
static_assert(std::atomic<bool>::is_always_lock_free,
              "gateway shutdown flag must be lock-free for async-signal safety");
static_assert(std::atomic<shm::NamedSemaphore*>::is_always_lock_free,
              "gateway event semaphore pointer must be lock-free for async-signal safety");

// 信号处理: SIGTERM/SIGINT 触发优雅退出
// 仅调用异步信号安全操作: atomic store + notify (sem_post 封装)
extern "C" void signal_handler(int sig) {
    g_shutdown_requested.store(true, std::memory_order_relaxed);
    if (auto* sem = g_event_sem.load(std::memory_order_relaxed)) {
        sem->notify();  // 唤醒主循环的 event_queue_->wait()
    }
    std::signal(sig, SIG_DFL);  // 恢复默认处理, 二次 Ctrl+C 直接终止
}

}  // namespace

namespace gateway_process_internal {

bool parse_gateway_recover_flag(int argc, char* argv[]) {
    bool recover = false;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "--recover") {
            recover = true;
        }
    }
    return recover;
}

std::optional<GatewayIdentity> derive_gateway_identity(GatewayInterface interface) {
    // 网关实例身份 = 可执行文件名 (不含扩展名) 派生, 用于 logger 名 / 配置文件名 / SHM
    // 通道命名。重命名 exe (如 dzmd_ctp_02 / dztd_ctp_v769) 即自动作为新网关, 无需命令行
    // 参数; 名字不符合《帧契约：general》§5 命名约束时启动失败。
    const auto& exe_stem = dztrader::this_process::exe_stem();
    GatewayNameError id_error;
    auto identity = GatewayIdentity::derive(exe_stem, paths::home(), interface, id_error);
    if (!identity) {
        SPDLOG_ERROR("gateway instance name invalid | name=\"{}\" error=\"{}\"", exe_stem,
                     id_error.message);
    }
    return identity;
}

bool ensure_gateway_directories(const GatewayIdentity& identity) {
    // flow 目录: $DZTRADER_HOME/flow/<name>/, 隔离每个网关的 CTP 流文件
    // (td 每账户子目录 flow_dir/<account_id>/ 由 AccountSession 在 open 时创建)
    std::error_code mk_ec;
    std::filesystem::create_directories(identity.flow_dir(), mk_ec);
    if (mk_ec) {
        SPDLOG_ERROR("create flow dir failed | path={} error=\"{}\"", identity.flow_dir().string(),
                     dztrader::to_utf8_from_system(mk_ec.message()));
        return false;
    }

    // 确保 $DZTRADER_HOME/configs 目录存在（旧实现经 paths::configs() 间接创建；
    // 缺配置自愈写回依赖父目录已存在），路径本身仍由 identity 统一派生。
    paths::configs();
    return true;
}

bool init_gateway_logging(const GatewayIdentity& identity) {
    // 加载 log section 为 JSON (不依赖 struct LogConfig, 启动期只需 level/flush_on 字符串)
    // log_config_ 在各 API 构造体内从配置文件的 "log" section 自行加载 (失败用默认值自愈)
    nlohmann::json log_json;
    try {
        log_json = dztrader::core::load_json_section<nlohmann::json>(identity.config_path(), "log");
    } catch (const std::exception& e) {
        SPDLOG_ERROR("log config load failed | error=\"{}\"", e.what());
        return false;
    }
    // 配置文件缺失/无 log 段时 load_json_section 返回 null, 直接 value() 会抛异常崩溃;
    // 自愈: 缺配置用默认值 + 警告日志; 坏配置(解析失败)仍按现状报错退出
    std::string log_level = "debug";
    std::string log_flush_on = "info";
    if (log_json.is_object()) {
        log_level = log_json.value("level", log_level);
        log_flush_on = log_json.value("flush_on", log_flush_on);
    } else {
        SPDLOG_WARN("log config missing, using defaults | path={}",
                    identity.config_path().string());
    }
    // 统一用 LogConfig::parse_level 校验 (与 master main.cpp 一致), 非法回落 info
    auto lvl = dztrader::platform::LogConfig::parse_level(log_level).value_or(spdlog::level::info);
    auto flush_lvl =
        dztrader::platform::LogConfig::parse_level(log_flush_on).value_or(spdlog::level::info);

    dztrader::log::LoggerSetup setup{
        .logger_name = identity.logger_name(),
        .log_dir = paths::logs(),
        .level = lvl,
        .flush_level = flush_lvl,
        .max_files = 30,  // 7x24 长期运行每天一个日志文件, 保留 30 天, 超出自动删除最旧文件
    };
    dztrader::log::set_default_logger(setup);
    return true;
}

std::shared_ptr<shm::ChannelMeta> open_gateway_event_channel() {
    // 打开 event channel (master 已创建, open_only)
    try {
        auto meta = shm::ChannelMeta::open_only(shm::channel_name("dzevent"), paths::shm());
        return std::make_shared<shm::ChannelMeta>(std::move(meta));
    } catch (const std::exception& e) {
        SPDLOG_CRITICAL("open event channel failed | error=\"{}\"", e.what());
        return nullptr;
    }
}

void install_gateway_signal_handlers(shm::NamedSemaphore* event_sem) {
    // 注册信号处理: SIGTERM/SIGINT 触发优雅退出
    g_event_sem.store(event_sem, std::memory_order_relaxed);
    std::signal(SIGTERM, signal_handler);
    std::signal(SIGINT, signal_handler);
}

void clear_gateway_signal_semaphore() noexcept {
    g_event_sem.store(nullptr, std::memory_order_relaxed);
}

std::atomic<bool>* gateway_shutdown_flag() noexcept { return &g_shutdown_requested; }

}  // namespace gateway_process_internal
}  // namespace dztrader::ctp
