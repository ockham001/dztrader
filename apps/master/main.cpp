/**
 * @file main.cpp
 * @brief Master 进程入口：信号处理与进程生命周期管理。
 */

#include "market_db.h"
#include "orphan_guard.h"
#include "process_registry.h"
#include "process_supervisor.h"
#include "shm_manager.h"
#include "strategy_db.h"
#include "strategy_io_writer.h"
#include "trade_db.h"
#include "spdlog/common.h"

#include <dztrader/core/json_section.h>
#include <dztrader/core/path.h>
#include <dztrader/core/this_process.h>
#include <dztrader/log/log.h>
#include <dztrader/marketstore/market_db.h>
#include <dztrader/platform/log_config.h>
#include <dztrader/platform/strategy_io.h>
#include <dztrader/shm/page_cleaner.h>
#include <dztrader/tdstore/schema_catalog.h>

#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <csignal>
#include <cstdio>
#include <filesystem>
#include <functional>

/// CLI 子命令：清理僵尸子进程后立即退出。
/// 不启动 io_context、不启动子进程。复用 OrphanGuard::startup() + cleanup()。
/// 主进程正在运行时 file_lock 获取失败，CLI 报错退出。
static int run_cleanup_orphans() {
    // 最小日志初始化（不读 dztraderd.json）
    dztrader::log::LoggerSetup log_cfg;
    log_cfg.logger_name = dztrader::this_process::exe_stem();
    log_cfg.log_dir = dztrader::paths::logs();
    log_cfg.level = spdlog::level::info;
    log_cfg.flush_level = spdlog::level::warn;
    dztrader::log::set_default_logger(log_cfg);

    SPDLOG_INFO("cleanup-orphans started | pid={}", dztrader::this_process::pid());

    dztrader::master::OrphanGuard guard;
    try {
        // startup() 内部：
        // 1. 获取 file_lock（失败=主进程在运行，抛 dztrader::ErrorCode::MasterAlreadyRunning）
        // 2. 打开 children.db
        // 3. 读 children 表，ext::exe + exe_path 比对，terminate 僵尸
        // 4. 清空 children 表
        guard.startup();
        // cleanup() 内部：
        // 1. 释放 file_lock
        // 2. 关闭 DB
        // 3. 删除锁文件
        guard.cleanup();
    } catch (const dztrader::Exception& e) {
        SPDLOG_CRITICAL("cleanup-orphans failed | error=\"{}\"", e.what());
        fprintf(stderr, "cleanup-orphans failed: %s\n", e.what());
        return 1;
    } catch (const std::exception& e) {
        SPDLOG_CRITICAL("cleanup-orphans failed | error=\"{}\"", e.what());
        fprintf(stderr, "cleanup-orphans failed: %s\n", e.what());
        return 1;
    }

    SPDLOG_INFO("cleanup-orphans done | result=ok");
    return 0;
}

int main(int argc, char* argv[]) {
    // CLI 子命令：单独清理僵尸进程（不启动主进程）
    if (argc > 1 && std::string(argv[1]) == "--cleanup-orphans") {
        return run_cleanup_orphans();
    }

    // 1. 确定配置文件路径
    //    默认: $DZTRADER_HOME/configs/dztraderd.json
    //    覆盖: argv[1]
    std::filesystem::path config_path;
    if (argc > 1) {
        config_path = argv[1];
    } else {
        config_path = dztrader::paths::configs() / "dztraderd.json";
    }

    // 配置不存在则自动生成(日志尚未初始化,用 stderr)
    if (!std::filesystem::exists(config_path)) {
        fprintf(stderr, "配置文件不存在,自动生成默认配置: %s\n", config_path.string().c_str());
        try {
            dztrader::master::generate_default_config(config_path);
        } catch (const std::exception& e) {
            fprintf(stderr, "生成配置失败: %s\n", e.what());
            return 1;
        }
    }

    // 2. 先解析配置以获取日志级别
    dztrader::master::Config cfg;
    try {
        cfg = dztrader::master::parse_master_json(config_path);
    } catch (const std::exception& e) {
        // 日志尚未初始化，使用 spdlog 默认 logger 输出到 stderr
        SPDLOG_ERROR("config parse failed | error=\"{}\"", e.what());
        return 1;
    }

    // 3. 加载 log section 为 JSON (不依赖 struct LogConfig, 启动期只需 level/flush_on 字符串)
    nlohmann::json log_json;
    try {
        log_json = dztrader::core::load_json_section<nlohmann::json>(config_path, "log");
    } catch (const std::exception&) {
        // 文件损坏用空 object, 后续用默认值
        log_json = nlohmann::json::object();
    }
    // 配置存在但无 log 段/文件不可读时 load_json_section 返回 null,
    // 直接 value() 会抛异常崩溃; 补 null 路径: 缺配置用默认值 + 警告
    std::string log_level = "debug";
    std::string log_flush_on = "info";
    if (log_json.is_object()) {
        log_level = log_json.value("level", log_level);
        log_flush_on = log_json.value("flush_on", log_flush_on);
    } else {
        SPDLOG_WARN("log config missing, using defaults | path={}", config_path.string());
    }

    // 4. 用 log_level/log_flush_on 填充 LoggerSetup -> set_default_logger
    //    统一用 LogConfig::parse_level 校验 (契约 log), 非法回落 info
    dztrader::log::LoggerSetup log_setup;
    log_setup.logger_name = dztrader::this_process::exe_stem();
    log_setup.log_dir = dztrader::paths::logs();
    log_setup.level =
        dztrader::platform::LogConfig::parse_level(log_level).value_or(spdlog::level::info);
    log_setup.flush_level =
        dztrader::platform::LogConfig::parse_level(log_flush_on).value_or(spdlog::level::info);
    dztrader::log::set_default_logger(log_setup);
    SPDLOG_INFO("master starting | pid={}", dztrader::this_process::pid());

    // 5. OrphanGuard：获取 file_lock + 清理残留子进程
    dztrader::master::OrphanGuard orphan_guard;
    try {
        orphan_guard.startup();
    } catch (const std::exception& e) {
        SPDLOG_CRITICAL("orphan guard startup failed | error=\"{}\"", e.what());
        return 1;
    }

    // 6. ProcessRegistry：加载 dztraderd.json + 扫描 gateways/
    dztrader::master::ProcessRegistry registry;
    try {
        registry.load(config_path);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("process registry load failed | path={} error=\"{}\"", config_path.string(),
                     e.what());
        return 1;
    }

    // 6.5 交易库地基（ADR 0041）：建库/重建 trade.db + 按 MAX(order_id) 播种共享
    //     order_id 计数器，先于任何子进程启动。失败只记 ERROR 并降级启动：
    //     交易库不是交易真相源，DB 不可用不应阻塞交易（ADR 0042）。
    try {
        const dztrader::master::TradeDbStartupResult trade_db =
            dztrader::master::initialize_trade_db();
        switch (trade_db.init.status) {
            case dztrader::tdstore::TradeDbInitReport::Status::Created:
                SPDLOG_INFO("trade db created | path={} schema_version={}",
                            dztrader::paths::trade_db().string(),
                            dztrader::tdstore::kTdSchemaVersion);
                break;
            case dztrader::tdstore::TradeDbInitReport::Status::Existing:
                SPDLOG_INFO("trade db ready | path={} schema_version={}",
                            dztrader::paths::trade_db().string(),
                            dztrader::tdstore::kTdSchemaVersion);
                break;
            case dztrader::tdstore::TradeDbInitReport::Status::Rebuilt:
                // 旧版本/损坏库：改名保留 + 新建（不删除旧文件，ERROR 可查，ADR 0041）
                SPDLOG_ERROR("trade db rebuilt | path={} previous_version={} reason={} backup={}",
                             dztrader::paths::trade_db().string(), trade_db.init.previous_version,
                             trade_db.init.rebuild_reason, trade_db.init.backup_path);
                break;
        }
        SPDLOG_INFO("order id counter seeded | db_max={} counter_before={} counter_after={}",
                    trade_db.db_max_order_id, trade_db.counter_before, trade_db.counter_after);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("trade db init failed, data layer degraded | error=\"{}\"", e.what());
    }

    // 6.6 行情库地基（ADR 0073 决策 4）：建库/重建 market.db（合约字典 + 三张交易小节表）
    //     与小节播种，同样先于任何子进程——子进程启动时库与表必然齐全。**只有 master 能建库
    //     与改名重建**（多写入者文件，子进程各自重建会造成裂脑，同一决策）。
    //     失败**不阻塞启动**：行情元数据缺失的代价远小于整个平台起不来（否则 td 也起不来，
    //     交易直接中断）。initialize_market_db 内部已把失败转成返回值，不抛异常。
    {
        const dztrader::master::MarketDbStartupResult market_db =
            dztrader::master::initialize_market_db();
        if (!market_db.ok) {
            SPDLOG_ERROR("market db init failed, market metadata degraded | path={} error=\"{}\"",
                         dztrader::paths::market_db().string(), market_db.error);
        } else {
            switch (market_db.report.status) {
                case dztrader::marketstore::MarketDbInitReport::Status::Created:
                    SPDLOG_INFO("market db created | path={} schema_version={}",
                                dztrader::paths::market_db().string(),
                                dztrader::marketstore::kMarketSchemaVersion);
                    break;
                case dztrader::marketstore::MarketDbInitReport::Status::Existing:
                    SPDLOG_INFO("market db ready | path={} schema_version={}",
                                dztrader::paths::market_db().string(),
                                dztrader::marketstore::kMarketSchemaVersion);
                    break;
                case dztrader::marketstore::MarketDbInitReport::Status::Rebuilt:
                    // 旧版本/损坏库：改名保留 + 新建（不删除旧文件，ERROR 可查，ADR 0073 决策 4）
                    SPDLOG_ERROR(
                        "market db rebuilt | path={} previous_version={} reason={} backup={}",
                        dztrader::paths::market_db().string(), market_db.report.previous_version,
                        market_db.report.rebuild_reason, market_db.report.backup_path);
                    break;
            }
        }
    }

    // 6.7 策略库地基（ADR 0090 决策 4 / 契约 strategy「策略 I/O 持久化与订阅」）：
    //     启动期先于 SHM 与子进程建库/重建 strategy.db；主进程是唯一写者（dzweb 只读）。
    //     失败只记 ERROR 并降级启动（不创建写线程，ShmManager 收到策略 I/O 帧安全忽略）。
    //     writer 在 shm_mgr 之前声明、之后析构，保证释放顺序先于 writer 析构。
    std::unique_ptr<dztrader::master::StrategyIoWriter> strategy_io_writer;
    {
        const dztrader::master::StrategyDbStartupResult strategy_db =
            dztrader::master::initialize_strategy_db();
        if (!strategy_db.ok) {
            SPDLOG_ERROR("strategy db init failed, console history degraded | path={} error=\"{}\"",
                         dztrader::paths::strategy_db().string(), strategy_db.error);
        } else {
            switch (strategy_db.report.status) {
                case dztrader::platform::StrategyDbInitReport::Status::Created:
                    SPDLOG_INFO("strategy db created | path={} schema_version={}",
                                dztrader::paths::strategy_db().string(),
                                dztrader::platform::kStrategySchemaVersion);
                    break;
                case dztrader::platform::StrategyDbInitReport::Status::Existing:
                    SPDLOG_INFO("strategy db ready | path={} schema_version={}",
                                dztrader::paths::strategy_db().string(),
                                dztrader::platform::kStrategySchemaVersion);
                    break;
                case dztrader::platform::StrategyDbInitReport::Status::Rebuilt:
                    // 旧版本/损坏库：改名保留 + 新建（不删除旧文件，ERROR 可查，ADR 0090 决策 4）
                    SPDLOG_ERROR(
                        "strategy db rebuilt | path={} previous_version={} reason={} backup={}",
                        dztrader::paths::strategy_db().string(),
                        strategy_db.report.previous_version, strategy_db.report.rebuild_reason,
                        strategy_db.report.backup_path);
                    break;
            }
            try {
                strategy_io_writer = std::make_unique<dztrader::master::StrategyIoWriter>(
                    dztrader::paths::strategy_db());
            } catch (const std::exception& e) {
                SPDLOG_ERROR(
                    "strategy io writer start failed, console history disabled | error=\"{}\"",
                    e.what());
            }
        }
    }

    // 7. ShmManager：创建事件通道 + md 通道 (构造即初始化, 失败抛异常)
    //    log_config_ 在 ShmManager 构造体内从 cfg_path 的 "log" section 自行加载
    std::unique_ptr<dztrader::master::ShmManager> shm_mgr;
    try {
        shm_mgr = std::make_unique<dztrader::master::ShmManager>(
            cfg.shm_global, config_path,
            dztrader::shm::CleanupPolicy{
                .max_page_count = cfg.master.cleanup_max_page_count,
                .max_page_age_hours = cfg.master.cleanup_max_page_age_hours});
    } catch (const std::exception& e) {
        SPDLOG_CRITICAL("shm manager init failed | error=\"{}\"", e.what());
        return 1;
    }
    if (strategy_io_writer) {
        shm_mgr->set_strategy_io_writer(strategy_io_writer.get());
    }

    // 8. 创建 io_context 和 ProcessSupervisor
    //    single_stop_timeout_sec / md_ready_timeout_sec / python_executable 从
    //    dztraderd.json [master] 段读取 (前两者默认 3 / 5；前者控制
    //    on_single_stop_timeout 强制 kill 的超时阈值 (失败路径 C), 后者控制 start_all
    //    第三趟等待 md ready 的时长与 md ready watchdog；python_executable 为策略
    //    Python 解释器解析顺序的第三档，缺省空串)。
    boost::asio::io_context ioc;
    auto work_guard = boost::asio::make_work_guard(ioc);
    dztrader::master::ProcessSupervisor supervisor(
        ioc, registry, *shm_mgr, orphan_guard, cfg.master.single_stop_timeout_sec,
        cfg.master.md_ready_timeout_sec, cfg.master.python_executable);

    // 注入 supervisor 到 ShmManager，使 PROCESS_CONTROL 帧能调用 start_process/stop_process
    shm_mgr->set_supervisor(&supervisor);

    // 启动 shm 周期任务 (60s PageCleaner + event channel 信号量监听 + event 通道维护任务)
    shm_mgr->start_periodic_tasks(ioc);
    shm_mgr->start_event_shm_maintenance(ioc);
    // 策略 I/O 清理维护定时器（低频维护，只向写线程投递清理命令；未注入写线程时不启动）
    shm_mgr->start_strategy_cleanup(ioc);

    // 9. 并行启动所有子进程（单个失败不阻止其他进程）
    supervisor.start_all();

    // 启动完成后推送完整快照 (与 mdctp 的 report_full_snapshot 对称):
    // master 自己的 config + 逻辑持仓全量 (dztrader::FRAME_RTN_LOGICAL_POSITIONS)
    // + 所有子进程的 ProcessStatus (含刚拉起的 Starting 状态)
    shm_mgr->report_full_snapshot();

    // 10. 注册信号处理（SIGINT, SIGTERM）
    //    首次信号：优雅关闭。二次信号：强制退出。
    //    boost::asio::signal_set::async_wait 是 one-shot — 首次回调触发后 signal_set 解除武装,
    //    第二次 Ctrl+C 会落到 SIG_DFL, 绕过 release_all()/orphan_guard.cleanup()。
    //    故在首次信号分支末尾重新 async_wait 同一 handler (递归重武装), 让二次信号进入 force-exit
    //    分支。
    boost::asio::signal_set signals(ioc, SIGINT, SIGTERM);
    std::function<void(const boost::system::error_code&, int)> signal_handler;
    signal_handler = [&supervisor, &shm_mgr, &orphan_guard, &ioc, &signals, &signal_handler](
                         const boost::system::error_code& ec, int sig) {
        if (ec) {
            return;
        }
        try {
            if (supervisor.is_shutting_down()) {
                SPDLOG_CRITICAL("second signal received, force terminating children | sig={}", sig);
                // 强制终止所有子进程 (避免孤儿)
                try {
                    supervisor.force_terminate_all();
                } catch (const std::exception& e) {
                    SPDLOG_CRITICAL("force_terminate_all error | error=\"{}\"", e.what());
                }
                shm_mgr->release_all();
                orphan_guard.cleanup();
                ioc.stop();
                return;
            }

            SPDLOG_INFO("signal received | sig={}", sig);

            auto cleanup_timer =
                std::make_shared<boost::asio::steady_timer>(ioc, std::chrono::seconds(10));

            supervisor.set_shutdown_callback([cleanup_timer, &shm_mgr, &orphan_guard, &ioc]() {
                try {
                    cleanup_timer->cancel();
                    shm_mgr->release_all();
                    orphan_guard.cleanup();
                    ioc.stop();
                } catch (const std::exception& e) {
                    SPDLOG_CRITICAL("shutdown callback error | error=\"{}\"", e.what());
                    ioc.stop();
                }
            });

            supervisor.shutdown();

            cleanup_timer->async_wait(
                [&shm_mgr, &orphan_guard, &supervisor, &ioc](const boost::system::error_code& ec) {
                    if (!ec) {
                        try {
                            SPDLOG_WARN("hard timeout, forced exit");
                            // 先强杀剩余子进程, 避免逐批关闭最坏超时后残留孤儿
                            // (整体关闭最坏 5 批 × 默认 3s = 15s > 本 10s 硬超时;
                            //  全部子进程卡死时尾批可能未收到定向 SHUTDOWN 即被强杀,
                            //  硬超时仅保证总时长有界且无孤儿, 既有语义不变)
                            supervisor.force_terminate_all();
                            shm_mgr->release_all();
                            orphan_guard.cleanup();
                        } catch (const std::exception& e) {
                            SPDLOG_CRITICAL("hard timeout cleanup error | error=\"{}\"", e.what());
                        }
                        ioc.stop();
                    }
                });

            // 重新武装 signal_set, 使第二次 Ctrl+C 触发上面的强制退出分支。
            signals.async_wait(signal_handler);
        } catch (const std::exception& e) {
            SPDLOG_CRITICAL("signal handler error | sig={} error=\"{}\"", sig, e.what());
        }
    };
    signals.async_wait(signal_handler);

    // 11. 运行事件循环
    //    异常不退出：数据进程不可断，宁可持续运行也不终止
    while (true) {
        try {
            ioc.run();
            break;
        } catch (const std::exception& e) {
            SPDLOG_CRITICAL("uncaught exception in event loop | error=\"{}\"", e.what());
        }
    }

    SPDLOG_INFO("master exited");
    return 0;
}
