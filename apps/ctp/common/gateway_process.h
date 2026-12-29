#ifndef DZTRADER_CTP_GATEWAY_PROCESS_H_
#define DZTRADER_CTP_GATEWAY_PROCESS_H_

/**
 * @file gateway_process.h
 * @brief CTP 网关共享冷路径进程壳（issue #1281）
 *
 * md / td 网关入口共用的冷路径生命周期：身份派生、目录准备、日志引导、event 通道 /
 * 信号量 / 队列装配、信号安装、API 构造与运行重试、关停顺序。网关只提供两个编译期
 * 冷路径 hook：
 * - prepare：日志引导之后、event 通道打开之前调用（td 加载并校验配置；md 无操作）
 * - make_api：通道 / 队列就绪后构造 API（td 在工厂内 set_configs）
 *
 * 壳不接管 `run()` 的帧 / 事件循环，不引入类型擦除回调、虚调用、锁或额外分配；
 * 进程级信号状态只有一份（定义在 gateway_process.cpp）。
 */

#include <atomic>
#include <chrono>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <string_view>
#include <thread>

#include <spdlog/spdlog.h>

#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/named_semaphore.h>

#include "common/gateway_identity.h"

namespace dztrader::ctp {

/// 进程壳非模板 helper（定义在 gateway_process.cpp）。
namespace gateway_process_internal {

/// 解析命令行 `--recover` 标志（argv[1..] 任一参数等于 `--recover` 即 true，忽略其它参数）。
bool parse_gateway_recover_flag(int argc, char* argv[]);

/// 从可执行文件名派生实例身份；非法名字输出错误日志并返回 nullopt。
std::optional<GatewayIdentity> derive_gateway_identity(GatewayInterface interface);

/// 创建实例 flow 目录并确保 `$DZTRADER_HOME/configs` 目录存在；失败输出错误日志。
bool ensure_gateway_directories(const GatewayIdentity& identity);

/// 加载 log section 并安装默认 logger；配置加载失败返回 false。
bool init_gateway_logging(const GatewayIdentity& identity);

/// 打开 master 创建的 event 通道（open_only）；失败输出错误日志并返回空指针。
std::shared_ptr<shm::ChannelMeta> open_gateway_event_channel();

/// 记录信号处理器要唤醒的信号量并安装 SIGTERM / SIGINT 处理器。
void install_gateway_signal_handlers(shm::NamedSemaphore* event_sem);

/// 清空信号处理器引用的信号量指针（在信号量析构前调用）。
void clear_gateway_signal_semaphore() noexcept;

/// 进程级信号退出标志（`run()` 外部 shutdown 标志与主循环检查共用）。
std::atomic<bool>* gateway_shutdown_flag() noexcept;

}  // namespace gateway_process_internal

/// 运行网关进程壳：按既有可观察顺序启动、运行 `Api::run()`、按安全顺序关停。
/// 启动失败返回 1，正常结束返回 0。
/// @param argc / argv 进程参数（只解析 `--recover`）
/// @param interface 网关接口类型（决定实例名前缀校验）
/// @param api_label API 初始化失败日志前缀（`"md"` / `"td"`）
/// @param prepare 冷路径 hook：日志之后、event 通道之前，返回 false 表示启动失败
/// @param make_api 冷路径 hook：通道/队列就绪后构造 API（可抛 std::exception）
template <typename Api, typename Queue, typename Prepare, typename MakeApi>
int run_gateway_process(int argc,
                        char* argv[],
                        GatewayInterface interface,
                        std::string_view api_label,
                        Prepare&& prepare,
                        MakeApi&& make_api) {
    const bool recover = gateway_process_internal::parse_gateway_recover_flag(argc, argv);

    const auto identity_opt = gateway_process_internal::derive_gateway_identity(interface);
    if (!identity_opt) {
        return 1;
    }
    const GatewayIdentity& identity = *identity_opt;

    if (!gateway_process_internal::ensure_gateway_directories(identity)) {
        return 1;
    }
    if (!gateway_process_internal::init_gateway_logging(identity)) {
        return 1;
    }

    SPDLOG_INFO("start | name={} flow={}", identity.name(), identity.flow_dir().string());

    if (!prepare(identity)) {
        return 1;
    }

    auto event_meta = gateway_process_internal::open_gateway_event_channel();
    if (!event_meta) {
        return 1;
    }

    // 共用信号量 (名字 = reader_name = 实例名, 无 pid 后缀): master 的
    // make_subscriber_name 用 entry.name (= exe_stem) 构造订阅者名, 必须与之一致;
    // 该信号量同时被 SPI 线程的 push 通知, 主线程 wait 它即可响应两种事件源.
    auto event_sem = std::make_shared<shm::NamedSemaphore>(identity.reader_name());
    gateway_process_internal::install_gateway_signal_handlers(event_sem.get());

    // 构造 event_queue (SPI 线程 -> 主线程, 共用 event_sem)
    auto event_queue = std::make_shared<Queue>(event_sem.get(), 4096);

    std::unique_ptr<Api> api;
    try {
        api = make_api(identity, event_meta, event_queue);
    } catch (const std::exception& e) {
        SPDLOG_CRITICAL("{} api init failed | error=\"{}\"", api_label, e.what());
        gateway_process_internal::clear_gateway_signal_semaphore();
        return 1;
    }
    if (!api) {
        SPDLOG_CRITICAL("{} api init failed | error=\"api factory returned null\"", api_label);
        gateway_process_internal::clear_gateway_signal_semaphore();
        return 1;
    }
    api->set_recover(recover);

    auto* shutdown_flag = gateway_process_internal::gateway_shutdown_flag();
    api->set_external_shutdown_flag(shutdown_flag);

    // 主循环 (异常不退出: catch + 日志 + sleep + 继续)
    while (true) {
        try {
            api->run();
            // run 返回后: 若是信号触发的退出则正常结束, 否则 (收到 DZ_FRAME_SHUTDOWN) 也结束
            if (shutdown_flag->load(std::memory_order_relaxed)) {
                SPDLOG_INFO("shutdown requested by signal");
            }
            break;
        } catch (const std::exception& e) {
            SPDLOG_CRITICAL("run loop exception, continuing | error=\"{}\"", e.what());
            if (shutdown_flag->load(std::memory_order_relaxed)) {
                break;  // 信号期间异常, 直接退出
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    SPDLOG_INFO("stop");
    // 清空信号处理器引用的信号量指针, 防止信号处理器在析构后访问悬垂指针
    gateway_process_internal::clear_gateway_signal_semaphore();
    // 必须先析构 API 再关全局 logger：~MdApi 会打日志（入口的关停锚点；异常路径的
    // Release() 抛出 catch 与 drain Unknown 事件），~TdApi -> PersistWriter::stop()
    // 在"已经停止"的确认路径上也会打 info 日志；而 spdlog::shutdown() 之后 default
    // logger 为 null，SPDLOG_* 解引用空指针 → 进程 SIGSEGV 退出（td 侧 #440 实测
    // exit=11）。后果：正常关停被 master 误报 Crashed 并弹「child crashed」错误通知。
    // td 侧 #440、md 侧 #449 的历史修复由本共享壳统一保证。
    api.reset();
    spdlog::shutdown();
    return 0;
}

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_GATEWAY_PROCESS_H_
