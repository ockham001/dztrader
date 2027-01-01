/**
 * @file process_supervisor_test.cpp
 * @brief ProcessSupervisor 集成测试。
 */

#include "io_context_wait.h"
#include "process_supervisor.h"
#include "test_temp_dir.h"

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/env.h>
#include <dztrader/core/path.h>
#include <dztrader/core/this_process.h>
#include <dztrader/log/log.h>
#include <dztrader/platform/frame_codec.h>
#include <dztrader/platform/process.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>

#include <gtest/gtest.h>
#include <boost/asio/io_context.hpp>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace dztrader::master {
namespace {

/// 测试内临时覆盖环境变量，析构时恢复原值（原本未设置则 unset）。
class ScopedEnvOverride {
public:
    ScopedEnvOverride(std::string key, std::optional<std::string> value)
        : key_(std::move(key)),
          original_(dztrader::env::get(key_)) {
        if (value) {
            dztrader::env::set(key_, *value);
        } else if (dztrader::env::get(key_)) {
            dztrader::env::unset(key_);
        }
    }

    ~ScopedEnvOverride() {
        try {
            if (original_) {
                dztrader::env::set(key_, *original_);
            } else if (dztrader::env::get(key_)) {
                dztrader::env::unset(key_);
            }
        } catch (...) {
        }
    }

    ScopedEnvOverride(const ScopedEnvOverride&) = delete;
    ScopedEnvOverride& operator=(const ScopedEnvOverride&) = delete;

private:
    std::string key_;
    std::optional<std::string> original_;
};

std::string with_trailing_separator(const std::filesystem::path& dir) {
    std::string value = dir.string();
    constexpr char kSep = static_cast<char>(std::filesystem::path::preferred_separator);
    if (value.empty() || value.back() != kSep) {
        value.push_back(kSep);
    }
    return value;
}

std::vector<std::string> read_lines(const std::filesystem::path& path) {
    std::vector<std::string> lines;
    std::ifstream ifs(path);
    std::string line;
    while (std::getline(ifs, line)) {
        lines.push_back(line);
    }
    return lines;
}

class ProcessSupervisorTest : public ::testing::Test {
protected:
    static void SetUpTestSuite() {
        dztrader::log::LoggerSetup log_cfg;
        log_cfg.logger_name = "process_supervisor_test";
        log_cfg.log_dir = dztrader::test::unique_temp_dir_tracked("dz_test_logs");
        log_cfg.enable_console = true;
        log_cfg.level = spdlog::level::debug;
        dztrader::log::set_default_logger(log_cfg);
    }

    void SetUp() override {
        tmp_dir_ = dztrader::test::unique_temp_dir("dz_supervisor_test");
        std::filesystem::remove_all(tmp_dir_);
        std::filesystem::create_directories(tmp_dir_);
        orig_home_ = dztrader::env::get("DZTRADER_HOME");
        dztrader::env::set("DZTRADER_HOME", tmp_dir_.string());
        dztrader::paths::reset_for_test();  // 清空进程级缓存, 指向本用例 home

        worker_exe_ = dztrader::this_process::exe_dir() /
                      "test_worker"
#ifdef _WIN32
                      ".exe"
#endif
            ;

        // 测试用最小配置文件 (init 配置由参数注入, 文件仅供 parse_master_json 测试用)
        // shm.event 含 page_size_mb=1 (测试用小页面, 降低内存占用)
        cfg_path_ = tmp_dir_ / "dztraderd.json";
        std::ofstream ofs(cfg_path_);
        ofs << R"({"log":{}, "master":{}, "shm":{"meta_file_size":1048576,"event":{"page_size_mb":1,"preload_points":{},"check_interval_min":5,"check_pages":1,"check_bytes":0}}})";
    }

    void TearDown() override {
        if (orig_home_) {
            dztrader::env::set("DZTRADER_HOME", *orig_home_);
        } else {
            dztrader::env::unset("DZTRADER_HOME");
        }
        // 先释放 SHM 映射，再删除 tmp_dir_。
        // 若先删除文件，~ChannelMetaImpl() 析构 managed_mapped_file/ProcessMutex
        // 时会访问已删除文件，触发 SEH 0xc0000005。
        if (shm_mgr_) shm_mgr_->release_all();
        dztrader::paths::reset_for_test();
        std::filesystem::remove_all(tmp_dir_);
    }

    ProcessEntry make_strategy_entry(const std::string& name,
                                     const std::vector<std::string>& args = {}) {
        ProcessEntry entry;
        entry.name = name;
        entry.category = Category::Strategy;
        // 策略身份由入口 exe basename 派生：为每个策略 ID 准备同名入口（指向 test_worker），
        // 避免多个策略共享 worker_exe_ 导致持久化策略 ID 冲突。
        const auto bin_dir = tmp_dir_ / "strategy_bins";
        std::filesystem::create_directories(bin_dir);
        const auto strategy_exe = bin_dir / (name + worker_exe_.extension().string());
        if (!std::filesystem::exists(strategy_exe)) {
#if defined(_WIN32)
            std::filesystem::copy_file(worker_exe_, strategy_exe,
                                       std::filesystem::copy_options::overwrite_existing);
#else
            std::error_code ec;
            std::filesystem::create_symlink(worker_exe_, strategy_exe, ec);
            if (ec) {
                std::filesystem::copy_file(worker_exe_, strategy_exe,
                                           std::filesystem::copy_options::overwrite_existing);
            }
#endif
        }
        entry.exe = strategy_exe;
        entry.args = args;
        entry.work_dir = worker_exe_.parent_path().empty() ? std::filesystem::current_path()
                                                           : worker_exe_.parent_path();
        entry.start_dir = worker_exe_.parent_path().empty() ? std::filesystem::current_path()
                                                            : worker_exe_.parent_path();
        entry.restart = default_restart_policy(Category::Strategy);
        entry.restart.enabled = false;  // 测试场景禁用重启
        entry.enabled = true;           // 默认期望运行态：可被 start_all / start_process 拉起
        return entry;
    }

    ProcessEntry make_internal_entry(const std::string& name,
                                     Category category,
                                     const std::vector<std::string>& args = {}) {
        ProcessEntry entry;
        entry.name = name;
        entry.category = category;
        entry.exe = worker_exe_;
        entry.args = args;
        entry.start_dir = worker_exe_.parent_path().empty() ? std::filesystem::current_path()
                                                            : worker_exe_.parent_path();
        entry.restart = default_restart_policy(category);
        entry.restart.enabled = false;  // 测试场景禁用重启
        return entry;
    }

    /// 自动重启测试条目: 与 make_strategy_entry 同构, 仅打开 restart 策略。
    ProcessEntry make_restart_entry(const std::string& name,
                                    const std::vector<std::string>& args,
                                    int max_attempts = 3,
                                    int backoff_sec = 1) {
        auto entry = make_strategy_entry(name, args);
        entry.restart.enabled = true;
        entry.restart.max_attempts = max_attempts;
        entry.restart.backoff_sec = backoff_sec;
        return entry;
    }

    /// 事件通道进程帧: RTN_PROCESS_STATUS (ext payload) 与 SHUTDOWN (ext instance_id)。
    struct ProcessFrame {
        dztrader::FrameType type{};
        std::string target;  ///< SHUTDOWN 的 instance_id; RTN 的 payload.name
        platform::ProcessStatus status{};
        nlohmann::json payload{};  ///< RTN_PROCESS_CONFIG 的全量配置 map
    };

    shm::Reader make_event_reader(const std::string& reader_name) {
        const std::string unique_name = reader_name + "_" + dztrader::test::unique_suffix();
        return shm::Reader::create(shm::channel_name("dzevent"), dztrader::paths::shm(),
                                   unique_name);
    }

    /// 排空事件通道, 只保留进程控制相关帧 (其余帧如订阅者更新直接丢弃)。
    /// `notify_bodies` 非空时顺带收集同一批里的 NOTIFY_UI 正文（#543）：两者共用
    /// 一个 reader，分两次排空会让先调用的那次把通知帧吃掉。
    static std::vector<ProcessFrame> drain_process_frames(
        shm::Reader& reader, std::vector<std::string>* notify_bodies = nullptr) {
        std::vector<ProcessFrame> frames;
        for (int i = 0; i < 256; ++i) {
            const auto* raw = reader.next_frame();
            if (!raw) {
                break;
            }
            shm::FrameView view(raw);
            if (view.type() == dztrader::FRAME_NOTIFY_UI) {
                if (notify_bodies != nullptr && view.ext_payload_size() > 0) {
                    const auto* payload = reinterpret_cast<const char*>(view.ext_payload());
                    notify_bodies->push_back(
                        nlohmann::json::parse(payload, payload + view.ext_payload_size())
                            .value("message", std::string{}));
                }
                continue;
            }
            if (view.type() == dztrader::FRAME_SHUTDOWN) {
                ProcessFrame frame;
                frame.type = view.type();
                frame.target = view.ext_inst_id();
                frames.push_back(std::move(frame));
            } else if (view.type() == dztrader::FRAME_RTN_PROCESS_STATUS) {
                if (view.ext_payload_size() == 0) {
                    continue;
                }
                const auto* data = reinterpret_cast<const char*>(view.ext_payload());
                ProcessFrame frame;
                frame.type = view.type();
                frame.status = nlohmann::json::parse(data, data + view.ext_payload_size())
                                   .get<platform::ProcessStatus>();
                frame.target = frame.status.name;
                frames.push_back(std::move(frame));
            } else if (view.type() == dztrader::FRAME_RTN_PROCESS_CONFIG) {
                if (view.ext_payload_size() == 0) {
                    continue;
                }
                const auto* data = reinterpret_cast<const char*>(view.ext_payload());
                ProcessFrame frame;
                frame.type = view.type();
                frame.payload = nlohmann::json::parse(data, data + view.ext_payload_size());
                frames.push_back(std::move(frame));
            }
        }
        return frames;
    }

    shm::MultiWriter make_event_writer(const std::string& writer_name) {
        auto meta =
            shm::ChannelMeta::open_only(shm::channel_name("dzevent"), dztrader::paths::shm());
        return shm::MultiWriter::create(std::make_shared<shm::ChannelMeta>(std::move(meta)),
                                        writer_name);
    }

    nlohmann::json read_config_json() const {
        std::ifstream ifs(cfg_path_);
        nlohmann::json j;
        ifs >> j;
        return j;
    }

    static bool disk_strategy_enabled(const nlohmann::json& cfg,
                                      const std::string& name,
                                      bool expected) {
        if (!cfg.contains("strategy") || !cfg["strategy"].is_array()) {
            return false;
        }
        for (const auto& item : cfg["strategy"]) {
            if (!item.is_object() || !item.contains("exe") || !item["exe"].is_string()) {
                continue;
            }
            const std::string derived =
                platform::derive_strategy_id_from_exe(item["exe"].get<std::string>());
            if (platform::strategy_id_lookup_key(derived) ==
                platform::strategy_id_lookup_key(name)) {
                // 落盘条目不得再出现 name/kind（由 exe 派生）
                if (item.contains("name") || item.contains("kind")) {
                    return false;
                }
                return item.value("enabled", !expected) == expected;
            }
        }
        return false;
    }

    /// 模拟 dzweb 写 REQUEST_PROCESS_CONTROL 帧 + notify。
    static void send_process_control(shm::MultiWriter& w,
                                     platform::ProcessAction action,
                                     const std::string& target,
                                     std::optional<nlohmann::json> config = std::nullopt) {
        platform::ProcessControlReq req{
            .action = action, .target = target, .config = std::move(config)};
        platform::write_ext_json(w, dztrader::FRAME_REQUEST_PROCESS_CONTROL, req);
        w.notify_subscribers();
    }

    static void send_query_full_snapshot(shm::MultiWriter& w) {
        (void)w.write_ext_frame(dztrader::FRAME_QUERY_FULL_SNAPSHOT, nullptr, 0);
        w.notify_subscribers();
    }

    static bool has_config_enabled(const std::vector<ProcessFrame>& frames,
                                   const std::string& name,
                                   bool enabled) {
        return std::any_of(frames.begin(), frames.end(), [&](const ProcessFrame& frame) {
            return frame.type == dztrader::FRAME_RTN_PROCESS_CONFIG &&
                   frame.payload.contains(name) &&
                   frame.payload[name].value("enabled", !enabled) == enabled;
        });
    }

    static int frame_index(const std::vector<ProcessFrame>& frames, dztrader::FrameType type) {
        for (size_t i = 0; i < frames.size(); ++i) {
            if (frames[i].type == type) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    static bool has_status(const std::vector<ProcessFrame>& frames,
                           const std::string& name,
                           ChildState state) {
        return std::any_of(frames.begin(), frames.end(), [&](const ProcessFrame& frame) {
            return frame.type == dztrader::FRAME_RTN_PROCESS_STATUS && frame.status.name == name &&
                   frame.status.state == state;
        });
    }

    static bool has_shutdown_for(const std::vector<ProcessFrame>& frames, const std::string& name) {
        return std::any_of(frames.begin(), frames.end(), [&](const ProcessFrame& frame) {
            return frame.type == dztrader::FRAME_SHUTDOWN && frame.target == name;
        });
    }

    /// #543 / review-checklist §2.6：通知正文是纯 prose，不得内嵌 `| k=v` 日志字段。
    /// 进程名仍要出现在正文里（用户得知道是哪个进程），但它必须是句子的一部分。
    static void expect_prose_notify(const std::vector<std::string>& bodies) {
        ASSERT_FALSE(bodies.empty()) << "expected at least one NOTIFY_UI frame";
        for (const auto& body : bodies) {
            EXPECT_EQ(body.find(" | "), std::string::npos)
                << "notification body must be prose, not a log line: " << body;
        }
    }

    /// 条件等待: 驱动 io_context 直到 pred 成立或超时（#335 收敛到共享实现，
    /// 语义与 `dztrader::test::run_io_until` 相同；保留本方法名以免改动全部调用点）。
    template <typename Pred>
    bool wait_for_io(std::chrono::milliseconds timeout, Pred pred) {
        return dztrader::test::run_io_until(ioc_, pred, timeout);
    }

    std::filesystem::path tmp_dir_;
    std::filesystem::path cfg_path_;
    std::optional<std::string> orig_home_;
    std::filesystem::path worker_exe_;
    boost::asio::io_context ioc_;
    ProcessRegistry registry_;
    std::unique_ptr<ShmManager> shm_mgr_;
    OrphanGuard orphan_guard_;
};

// 测试用默认配置
inline ShmGlobalConfig make_default_shm_global() { return {.meta_file_size = 1 * 1024 * 1024}; }

// stop_process 在 shutdown 进行中应被拒绝（无副作用）
TEST_F(ProcessSupervisorTest, StopProcessRejectedDuringShutdown) {
    auto entry = make_strategy_entry("longrun", {"longrun", "60"});
    registry_.register_strategy(entry);

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();

    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_);
    supervisor.start_all();
    ASSERT_EQ(supervisor.children().size(), 1u);  // 证明 spawn 真的发生
    ASSERT_EQ(supervisor.children()[0]->state(), ChildState::Running);

    auto reader = make_event_reader("reject_stop_probe");

    supervisor.shutdown();
    EXPECT_TRUE(supervisor.is_shutting_down());

    // 关闭批次同步派发: SHUTDOWN + Stopping 均须出现 (证明关闭链路执行过)
    const auto dispatched = drain_process_frames(reader);
    EXPECT_TRUE(has_shutdown_for(dispatched, "longrun"));
    EXPECT_TRUE(has_status(dispatched, "longrun", ChildState::Stopping));

    // shutdown 进行中调用 stop_process 应被忽略: 不得再写任何进程控制帧
    // (shutting_down_ 守卫被删 -> 重复 SHUTDOWN/Stopping 帧, 此处变红)
    supervisor.stop_process("longrun");
    EXPECT_TRUE(drain_process_frames(reader).empty());

    // 等关闭批次完成; 超时只是上限（事件到达即早退）
    EXPECT_TRUE(wait_for_io(std::chrono::milliseconds(15000),
                            [&] { return supervisor.children().empty(); }));

    orphan_guard_.cleanup();
}

// stop_process 找不到子进程时不崩溃且不产生状态帧
TEST_F(ProcessSupervisorTest, StopProcessNonExistentName) {
    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();

    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_);
    auto reader = make_event_reader("stop_missing_probe");
    EXPECT_NO_THROW(supervisor.stop_process("nonexistent"));
    EXPECT_TRUE(drain_process_frames(reader).empty());
    EXPECT_TRUE(supervisor.children().empty());

    orphan_guard_.cleanup();
}

// stop_process 对已停止的子进程不崩溃且不产生状态帧
TEST_F(ProcessSupervisorTest, StopProcessAlreadyStopped) {
    auto entry = make_strategy_entry("quick", {"quick", "1"});
    registry_.register_strategy(entry);

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();

    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_);
    supervisor.start_all();
    ASSERT_EQ(supervisor.children().size(), 1u);

    // 等子进程自然退出 (exit 0)
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(5000),
                            [&] { return supervisor.children().empty(); }));

    // 已退出进程不在 children_ 中: stop_process 走 not-found 分支, 无状态帧
    auto reader = make_event_reader("stop_stopped_probe");
    EXPECT_NO_THROW(supervisor.stop_process("quick"));
    EXPECT_TRUE(drain_process_frames(reader).empty());

    orphan_guard_.cleanup();
}

// 正向基线 (RestartPolicy 分支①): 崩溃后 1s 退避内被重新拉起 -> Running。
// 与下方 CancelPendingRestartPreventsRevival 同配置, 作为"未取消时会复活"的对照。
TEST_F(ProcessSupervisorTest, RestartAfterCrashSpawnsNewChild) {
    const auto marker = tmp_dir_ / "revive_crash_once.marker";
    registry_.register_strategy(
        make_restart_entry("stg_crash", {"crash_once", marker.string(), "7"}));

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();

    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_,
                                 /*single_stop_timeout_sec=*/1);
    auto reader = make_event_reader("restart_revive_probe");
    supervisor.start_all();
    ASSERT_EQ(supervisor.children().size(), 1u);
    const auto first_pid = static_cast<int>(supervisor.children()[0]->pid());
    ASSERT_NE(first_pid, 0);

    // 首次启动崩溃 (exit 7): 推送 Crashed 并挂起 1s 退避重启
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(5000),
                            [&] { return supervisor.children().empty(); }));
    std::vector<std::string> notify_bodies;
    auto observed = drain_process_frames(reader, &notify_bodies);
    ASSERT_TRUE(has_status(observed, "stg_crash", ChildState::Crashed));

    // 退避窗口内自动重启: 新 pid 的 Running 出现 (契约: 重启成功推 Running, event 缺失)
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(3000), [&] {
        auto child = supervisor.find_child("stg_crash");
        return child && child->state() == ChildState::Running &&
               static_cast<int>(child->pid()) != first_pid;
    }));
    auto restarted = drain_process_frames(reader);
    observed.insert(observed.end(), restarted.begin(), restarted.end());

    auto revived = supervisor.find_child("stg_crash");
    ASSERT_NE(revived, nullptr);
    EXPECT_EQ(revived->state(), ChildState::Running);
    EXPECT_NE(static_cast<int>(revived->pid()), first_pid);
    EXPECT_TRUE(std::filesystem::exists(marker));  // 首崩已落盘, 重启实例常驻

    // 两次 Running 对应两次 spawn (首启 + 重启), 重启帧 event 缺失 (自发状态变化)
    std::vector<int> running_pids;
    for (const auto& frame : observed) {
        if (frame.type == dztrader::FRAME_RTN_PROCESS_STATUS && frame.status.name == "stg_crash" &&
            frame.status.state == ChildState::Running) {
            running_pids.push_back(frame.status.pid);
            EXPECT_FALSE(frame.status.event.has_value());
        }
    }
    ASSERT_EQ(running_pids.size(), 2u);
    EXPECT_NE(running_pids[0], running_pids[1]);

    // #543 / review-checklist §2.6：崩溃弹窗正文是给用户读的一句话（含进程名），
    // 不是 `child crashed | name=... pid=... exit_code=...` 那一行日志。
    expect_prose_notify(notify_bodies);
    ASSERT_TRUE(std::any_of(
        notify_bodies.begin(), notify_bodies.end(),
        [](const std::string& body) { return body.find("stg_crash") != std::string::npos; }))
        << "crash notification must still name the process";

    supervisor.shutdown();
    // 等关闭批次完成（超时只是上限）
    EXPECT_TRUE(wait_for_io(std::chrono::milliseconds(10000),
                            [&] { return supervisor.children().empty(); }));

    orphan_guard_.cleanup();
}

// 内部进程重启与网关一致地收到恢复参数: 非策略进程仍追加 --recover
TEST_F(ProcessSupervisorTest, InternalProcessRestartReceivesRecoverArg) {
    const auto marker = tmp_dir_ / "internal_crash_once.marker";
    const auto argv_log = tmp_dir_ / "internal_argv.log";
    auto entry =
        make_internal_entry("dzsysmon", Category::Internal, {"crash_once", marker.string(), "7"});
    entry.restart.enabled = true;
    entry.restart.max_attempts = 2;
    entry.restart.backoff_sec = 1;
    entry.env["DZ_TEST_ARGV_DUMP"] = argv_log.string();
    registry_.register_gateway(entry);

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();

    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_,
                                 /*single_stop_timeout_sec=*/1);
    supervisor.start_all();
    // 内部进程随第二趟启动 (非 md/策略), 首启即 spawn
    ASSERT_EQ(supervisor.children().size(), 1u);
    const auto first_pid = static_cast<int>(supervisor.children()[0]->pid());
    ASSERT_NE(first_pid, 0);

    // 首崩 (exit 7) -> 1s 退避后自动重启 (重启实例读到 marker 后常驻)
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(5000),
                            [&] { return supervisor.children().empty(); }));
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(3000), [&] {
        auto child = supervisor.find_child("dzsysmon");
        return child && child->state() == ChildState::Running &&
               static_cast<int>(child->pid()) != first_pid;
    }));

    // 捕获两次 spawn 的 argv: 首启无 --recover, 重启追加 --recover。
    // master 在 spawn 成功后立即推 Running, 子进程可能尚未执行到 argv 落盘, 必须轮询文件。
    auto read_spawn_args = [&] {
        std::vector<std::string> lines;
        std::ifstream ifs(argv_log);
        std::string line;
        while (std::getline(ifs, line)) {
            lines.push_back(line);
        }
        return lines;
    };
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(3000),
                            [&] { return read_spawn_args().size() >= 2u; }));
    const auto spawn_args = read_spawn_args();
    ASSERT_EQ(spawn_args.size(), 2u);
    EXPECT_EQ(spawn_args[0].find("--recover"), std::string::npos);
    EXPECT_NE(spawn_args[1].find("--recover"), std::string::npos);

    supervisor.shutdown();
    // 等关闭批次完成（超时只是上限）
    EXPECT_TRUE(wait_for_io(std::chrono::milliseconds(10000),
                            [&] { return supervisor.children().empty(); }));

    orphan_guard_.cleanup();
}

// Fix1: 崩溃退避窗口内 cancel_pending_restart 后不得"复活"进程
// (Remove/显式停止在进程不运行路径取消挂起的退避重启定时器, 契约"remove 不重启")
TEST_F(ProcessSupervisorTest, CancelPendingRestartPreventsRevival) {
    const auto marker = tmp_dir_ / "cancel_crash_once.marker";
    // 与 RestartAfterCrashSpawnsNewChild 同配置: 未取消时 1s 退避内必被拉起
    registry_.register_strategy(
        make_restart_entry("stg_crash", {"crash_once", marker.string(), "7"}));

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();

    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_,
                                 /*single_stop_timeout_sec=*/1);
    auto reader = make_event_reader("cancel_restart_probe");
    supervisor.start_all();
    ASSERT_EQ(supervisor.children().size(), 1u);

    // 崩溃退出 -> on_child_exit 挂 1s 退避重启定时器
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(5000),
                            [&] { return supervisor.children().empty(); }));
    auto observed = drain_process_frames(reader);
    ASSERT_TRUE(has_status(observed, "stg_crash", ChildState::Crashed));

    // 移除/显式停止路径: 取消挂起的重启定时器
    supervisor.cancel_pending_restart("stg_crash");

    // 越过退避窗口验证未复活 (对照组在 RestartAfterCrashSpawnsNewChild 观察到 children 变 1)
    ioc_.restart();
    ioc_.run_for(std::chrono::seconds(3));
    auto after = drain_process_frames(reader);
    observed.insert(observed.end(), after.begin(), after.end());

    EXPECT_EQ(supervisor.children().size(), 0u);
    const auto running_frames =
        std::count_if(observed.begin(), observed.end(), [](const ProcessFrame& frame) {
            return frame.type == dztrader::FRAME_RTN_PROCESS_STATUS &&
                   frame.status.name == "stg_crash" && frame.status.state == ChildState::Running;
        });
    EXPECT_EQ(running_frames, 1);  // 只有首启那次 Running, 无复活

    orphan_guard_.cleanup();
}

// RestartPolicy 分支②: 达到 max_attempts 停止重启, 状态保持 Crashed。
// worker 4 参数模式立即以 7 退出 -> 每次 spawn 都崩溃。
TEST_F(ProcessSupervisorTest, MaxRestartAttemptsStopsRetryLoop) {
    registry_.register_strategy(
        make_restart_entry("stg_crash", {"stg_crash", "0", "7"}, /*max_attempts=*/1));

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();

    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_,
                                 /*single_stop_timeout_sec=*/1);
    auto reader = make_event_reader("max_attempts_probe");

    std::vector<ProcessFrame> observed;
    auto collect = [&] {
        auto frames = drain_process_frames(reader);
        observed.insert(observed.end(), frames.begin(), frames.end());
    };
    auto running_count = [&] {
        return std::count_if(observed.begin(), observed.end(), [](const ProcessFrame& frame) {
            return frame.type == dztrader::FRAME_RTN_PROCESS_STATUS &&
                   frame.status.name == "stg_crash" && frame.status.state == ChildState::Running;
        });
    };

    supervisor.start_all();
    ASSERT_EQ(supervisor.children().size(), 1u);

    // 首崩 -> 第 1 次重启 (第 2 次 Running) -> 再崩即达上限
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(6000), [&] {
        collect();
        return running_count() >= 2;
    }));
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(3000),
                            [&] { return supervisor.children().empty(); }));

    // 越过任何后续退避窗口: 不得再重启
    ioc_.restart();
    ioc_.run_for(std::chrono::seconds(3));
    collect();

    EXPECT_EQ(running_count(), 2);
    EXPECT_TRUE(supervisor.children().empty());
    EXPECT_TRUE(has_status(observed, "stg_crash", ChildState::Crashed));

    // 契约 RestartPolicy / RTN_PROCESS_STATUS：Crashed 的 message 含退出码与重启信息，
    // restart_pending 仅等待重启期间为 true，达上限后为 false
    std::vector<ProcessFrame> crashed_frames;
    for (const auto& frame : observed) {
        if (frame.type == dztrader::FRAME_RTN_PROCESS_STATUS && frame.status.name == "stg_crash" &&
            frame.status.state == ChildState::Crashed) {
            crashed_frames.push_back(frame);
        }
    }
    ASSERT_EQ(crashed_frames.size(), 2u);
    EXPECT_NE(crashed_frames[0].status.message.find("exit_code=7"), std::string::npos);
    EXPECT_NE(crashed_frames[0].status.message.find("will restart (attempt 1/1)"),
              std::string::npos);
    EXPECT_TRUE(crashed_frames[0].status.restart_pending);
    EXPECT_NE(crashed_frames[1].status.message.find("exit_code=7"), std::string::npos);
    EXPECT_NE(crashed_frames[1].status.message.find("restart attempts exhausted (max=1)"),
              std::string::npos);
    EXPECT_FALSE(crashed_frames[1].status.restart_pending);

    orphan_guard_.cleanup();
}

// RestartPolicy 分支③: 重启 spawn 失败终止循环 (不再重试, 状态 Crashed)。
TEST_F(ProcessSupervisorTest, RestartSpawnFailureStopsRetryLoop) {
    // 首次 spawn 用临时副本, 崩溃后删除副本 -> 重启 spawn 必失败
    const auto copied_exe = tmp_dir_ / "test_worker_crash_spawn";
    std::filesystem::copy_file(worker_exe_, copied_exe);
    auto entry = make_restart_entry("stg_crash", {"stg_crash", "0", "7"});
    entry.exe = copied_exe;
    entry.start_dir = copied_exe.parent_path();
    registry_.register_strategy(entry);

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();

    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_,
                                 /*single_stop_timeout_sec=*/1);
    auto reader = make_event_reader("spawn_fail_probe");
    supervisor.start_all();
    ASSERT_EQ(supervisor.children().size(), 1u);

    // 首崩 -> 退避重启已排定
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(5000),
                            [&] { return supervisor.children().empty(); }));
    auto observed = drain_process_frames(reader);
    ASSERT_TRUE(has_status(observed, "stg_crash", ChildState::Crashed));

    // 退避窗口内删除 exe: 重启 spawn 失败 -> Crashed(spawn child failed) 并终止循环
    std::filesystem::remove(copied_exe);
    ASSERT_FALSE(std::filesystem::exists(copied_exe));

    ioc_.restart();
    ioc_.run_for(std::chrono::seconds(3));
    std::vector<std::string> notify_bodies;
    auto after = drain_process_frames(reader, &notify_bodies);
    observed.insert(observed.end(), after.begin(), after.end());

    const bool saw_spawn_failure =
        std::any_of(observed.begin(), observed.end(), [](const ProcessFrame& frame) {
            return frame.type == dztrader::FRAME_RTN_PROCESS_STATUS &&
                   frame.status.name == "stg_crash" && frame.status.state == ChildState::Crashed &&
                   frame.status.message.find("spawn child failed") != std::string::npos;
        });
    EXPECT_TRUE(saw_spawn_failure);
    EXPECT_TRUE(supervisor.children().empty());
    // spawn 失败不会产生 Running: 全程只有首启一次
    const auto running_frames =
        std::count_if(observed.begin(), observed.end(), [](const ProcessFrame& frame) {
            return frame.type == dztrader::FRAME_RTN_PROCESS_STATUS &&
                   frame.status.name == "stg_crash" && frame.status.state == ChildState::Running;
        });
    EXPECT_EQ(running_frames, 1);

    // #543：spawn 失败与随后崩溃两条通知（都在本轮 reader 窗口内）正文必须是 prose。
    expect_prose_notify(notify_bodies);

    orphan_guard_.cleanup();
}

// RestartPolicy 分支④: 正常退出 (exit 0) 不重启。
TEST_F(ProcessSupervisorTest, NormalExitNotRestarted) {
    registry_.register_strategy(make_restart_entry("quick", {"quick", "1"}));

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();

    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_,
                                 /*single_stop_timeout_sec=*/1);
    auto reader = make_event_reader("normal_exit_probe");
    supervisor.start_all();
    ASSERT_EQ(supervisor.children().size(), 1u);

    // exit 0 -> 推 Stopped, 不安排重启
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(5000),
                            [&] { return supervisor.children().empty(); }));
    auto observed = drain_process_frames(reader);
    ASSERT_TRUE(has_status(observed, "quick", ChildState::Stopped));

    // 越过 1s 退避窗口: 正常退出不得重启
    ioc_.restart();
    ioc_.run_for(std::chrono::seconds(3));
    auto after = drain_process_frames(reader);
    observed.insert(observed.end(), after.begin(), after.end());

    EXPECT_TRUE(supervisor.children().empty());
    const auto running_frames =
        std::count_if(observed.begin(), observed.end(), [](const ProcessFrame& frame) {
            return frame.type == dztrader::FRAME_RTN_PROCESS_STATUS &&
                   frame.status.name == "quick" && frame.status.state == ChildState::Running;
        });
    EXPECT_EQ(running_frames, 1);
    EXPECT_FALSE(has_status(observed, "quick", ChildState::Crashed));

    orphan_guard_.cleanup();
}

// 停止运行中子进程: 定向 SHUTDOWN -> Stopping -> 超时强杀 -> Crashed, children 清空。
// 覆盖 stop_single_child / on_single_stop_timeout 的派发与状态链。
TEST_F(ProcessSupervisorTest, StopRunningChildForceKilledOnTimeout) {
    registry_.register_strategy(make_strategy_entry("longrun", {"longrun", "60"}));

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();

    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_,
                                 /*single_stop_timeout_sec=*/1);
    supervisor.start_all();
    ASSERT_EQ(supervisor.children().size(), 1u);
    ASSERT_EQ(supervisor.children()[0]->state(), ChildState::Running);
    const auto pid = static_cast<int>(supervisor.children()[0]->pid());
    ASSERT_NE(pid, 0);

    auto reader = make_event_reader("stop_running_probe");
    supervisor.stop_process("longrun");

    // 同步派发: 定向 SHUTDOWN + Stopping (pid 仍为运行中 pid, event 缺失=自发)
    const auto dispatched = drain_process_frames(reader);
    EXPECT_TRUE(has_shutdown_for(dispatched, "longrun"));
    const auto stopping =
        std::find_if(dispatched.begin(), dispatched.end(), [](const ProcessFrame& frame) {
            return frame.type == dztrader::FRAME_RTN_PROCESS_STATUS &&
                   frame.status.name == "longrun" && frame.status.state == ChildState::Stopping;
        });
    ASSERT_NE(stopping, dispatched.end());
    EXPECT_EQ(stopping->status.pid, pid);
    EXPECT_FALSE(stopping->status.event.has_value());

    // worker 不读事件通道 -> SHUTDOWN 无效, 1s 超时强杀 (worker 自身 60s 才退出)
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(5000),
                            [&] { return supervisor.children().empty(); }));

    std::vector<std::string> notify_bodies;
    const auto exited = drain_process_frames(reader, &notify_bodies);
    const auto crashed = std::find_if(exited.rbegin(), exited.rend(), [](const ProcessFrame& f) {
        return f.type == dztrader::FRAME_RTN_PROCESS_STATUS && f.status.name == "longrun";
    });
    ASSERT_NE(crashed, exited.rend());
    EXPECT_EQ(crashed->status.state, ChildState::Crashed);  // 强杀 exit_code != 0
    EXPECT_NE(crashed->status.message.find("exit_code="), std::string::npos);
    EXPECT_EQ(supervisor.children().size(), 0u);

    // #543 / review-checklist §2.6：强杀 toast 的正文是给用户读的一句话，
    // 不得内嵌 `| name=...` 这类日志字段；进程名本身仍在正文里。
    expect_prose_notify(notify_bodies);
    ASSERT_TRUE(std::any_of(
        notify_bodies.begin(), notify_bodies.end(),
        [](const std::string& body) { return body.find("longrun") != std::string::npos; }))
        << "forced-kill notification must still name the process";

    orphan_guard_.cleanup();
}

// 整体关闭逆序分批 (纯函数): 策略 -> 交易 -> 行情 -> 内部进程 -> dzweb, 空批次不产生
TEST(ProcessShutdownBatches, ReverseOrderByCategory) {
    std::vector<std::pair<std::string, Category>> running{
        {"dzweb", Category::WebUI},    {"dzmd_ctp", Category::GatewayMd},
        {"stg_a", Category::Strategy}, {"dztd_ctp", Category::GatewayTd},
        {"stg_b", Category::Strategy}, {"dzsysmon", Category::Internal},
    };
    auto batches = build_shutdown_batches(running);
    ASSERT_EQ(batches.size(), 5u);
    EXPECT_EQ(batches[0], (std::vector<std::string>{"stg_a", "stg_b"}));
    EXPECT_EQ(batches[1], (std::vector<std::string>{"dztd_ctp"}));
    EXPECT_EQ(batches[2], (std::vector<std::string>{"dzmd_ctp"}));
    EXPECT_EQ(batches[3], (std::vector<std::string>{"dzsysmon"}));
    EXPECT_EQ(batches[4], (std::vector<std::string>{"dzweb"}));
}

// 内部进程批次位于行情网关之后、UI 之前 (md -> internal -> webui)
TEST(ProcessShutdownBatches, InternalBatchBetweenMdAndWebui) {
    auto batches = build_shutdown_batches({
        {"dzweb", Category::WebUI},
        {"dzsysmon", Category::Internal},
        {"dzmd_ctp", Category::GatewayMd},
    });
    ASSERT_EQ(batches.size(), 3u);
    EXPECT_EQ(batches[0], (std::vector<std::string>{"dzmd_ctp"}));
    EXPECT_EQ(batches[1], (std::vector<std::string>{"dzsysmon"}));
    EXPECT_EQ(batches[2], (std::vector<std::string>{"dzweb"}));
}

// 单一类别只产生一个批次; 空输入产生零批次
TEST(ProcessShutdownBatches, SingleCategoryAndEmpty) {
    auto one = build_shutdown_batches({{"dzmd_ctp", Category::GatewayMd}});
    ASSERT_EQ(one.size(), 1u);
    EXPECT_EQ(one[0], (std::vector<std::string>{"dzmd_ctp"}));

    EXPECT_TRUE(build_shutdown_batches({}).empty());
}

// 整体关闭事件驱动: 两个策略 (同一批次) 均退出后完成, 不依赖广播帧
TEST_F(ProcessSupervisorTest, ShutdownStopsAllChildrenSequentially) {
    registry_.register_strategy(make_strategy_entry("long_a", {"longrun", "60"}));
    registry_.register_strategy(make_strategy_entry("long_b", {"longrun", "60"}));

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();

    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_);
    supervisor.start_all();
    ASSERT_EQ(supervisor.children().size(), 2u);  // 证明 spawn 真的发生

    supervisor.shutdown();
    EXPECT_TRUE(supervisor.is_shutting_down());

    // worker 不读事件通道 -> SHUTDOWN 无效, 依赖批超时强制终止
    // (single_stop_timeout_sec 默认 3s), 全部退出后 children 清空。
    // 条件等待: 批超时本身仍是 3s, 预算只给负载留余量（超时是上限不是同步手段）
    EXPECT_TRUE(wait_for_io(std::chrono::milliseconds(20000),
                            [&] { return supervisor.children().empty(); }));

    orphan_guard_.cleanup();
}

// 整体关闭多类别逐批推进: 五类各一进程 (含内部进程), 依赖每批超时强制终止后进入下一批,
// 全部退出后 children 清空 (验证批次间 timer 重建与推进链路)
TEST_F(ProcessSupervisorTest, ShutdownStopsAllCategoriesSequentially) {
    registry_.register_strategy(make_strategy_entry("stg_a", {"longrun", "60"}));
    registry_.register_gateway(
        make_internal_entry("dztd_ctp", Category::GatewayTd, {"longrun", "60"}));
    registry_.register_gateway(
        make_internal_entry("dzmd_ctp", Category::GatewayMd, {"longrun", "60"}));
    registry_.register_gateway(
        make_internal_entry("dzsysmon", Category::Internal, {"longrun", "60"}));
    registry_.register_gateway(make_internal_entry("dzweb", Category::WebUI, {"longrun", "60"}));

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();

    // single_stop_timeout_sec=1: 每批 1s 超时, 5 批最坏 5s, 测试可控
    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_,
                                 /*single_stop_timeout_sec=*/1);
    auto reader = make_event_reader("shutdown_batches_probe");
    supervisor.start_all();
    ASSERT_EQ(supervisor.children().size(), 5u);  // 证明五类进程均 spawn

    supervisor.shutdown();
    EXPECT_TRUE(supervisor.is_shutting_down());

    // worker 不读事件通道 -> SHUTDOWN 无效, 依赖各批超时强制终止。
    // 每批 1s, 5 批最坏 5s; 条件等待的预算留足负载余量（超时只是上限）
    EXPECT_TRUE(wait_for_io(std::chrono::milliseconds(20000),
                            [&] { return supervisor.children().empty(); }));

    // #543：五批各超时一次 → 五条「批超时，已强制结束」通知。正文必须纯 prose
    // （`shutdown batch timeout, force killing | name=...` 那版会让用户读到一行日志）。
    std::vector<std::string> notify_bodies;
    (void)drain_process_frames(reader, &notify_bodies);
    expect_prose_notify(notify_bodies);
    EXPECT_EQ(notify_bodies.size(), 5u) << "one forced-kill toast per timed-out batch";

    orphan_guard_.cleanup();
}

// GatewayMd 进程退出时 master 代发 NOTIFY_MD_STOPPED (md 停止后果接线, 自检补测)
TEST_F(ProcessSupervisorTest, MdExitBroadcastsNotifyStopped) {
    registry_.register_gateway(
        make_internal_entry("dzmd_ctp", Category::GatewayMd, {"quick", "1"}));

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();

    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_);
    supervisor.start_all();

    // 独立 reader 探测事件通道 (须在子进程退出前注册)
    shm::Reader reader =
        shm::Reader::create(shm::channel_name("dzevent"), dztrader::paths::shm(),
                            "notify_stopped_probe_" + dztrader::test::unique_suffix());

    // 等子进程退出后 master 代发的 NOTIFY_MD_STOPPED; 超时只是上限
    bool saw_stopped = false;
    EXPECT_TRUE(wait_for_io(std::chrono::milliseconds(10000), [&] {
        for (int i = 0; i < 64; ++i) {
            const auto* frame = reader.next_frame();
            if (!frame) break;
            shm::FrameView view(frame);
            if (view.type() == dztrader::FRAME_NOTIFY_MD_STOPPED &&
                std::string_view(view.ext_inst_id()) == "dzmd_ctp") {
                saw_stopped = true;
            }
        }
        return saw_stopped;
    }));

    orphan_guard_.cleanup();
}

// ── 单行情源编排 (契约 4.4/4.6): pending / 晚到 STARTED 补启动 ──

// start_process 对绑定源未 ready 的策略: 进 pending (Starting + message), 不 spawn
TEST_F(ProcessSupervisorTest, StrategyStartPendingWhenMdNotReady) {
    // 策略绑定一个未配置/未 ready 的源 "missing_md"
    ProcessEntry entry;
    entry.name = "stg_pending";
    entry.category = Category::Strategy;
    entry.exe = worker_exe_;
    entry.start_dir = worker_exe_.parent_path();
    entry.restart = default_restart_policy(Category::Strategy);
    entry.restart.enabled = false;
    entry.md_source = "missing_md";
    entry.enabled = true;
    registry_.register_strategy(entry);

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();

    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_);
    shm_mgr_->set_supervisor(&supervisor);

    // 运行期 start: 源未 ready -> pending, 不 spawn
    EXPECT_FALSE(supervisor.start_process("stg_pending"));
    EXPECT_EQ(supervisor.find_child("stg_pending"), nullptr);
    std::string msg;
    EXPECT_TRUE(supervisor.is_pending_strategy("stg_pending", msg));
    EXPECT_EQ(msg, "waiting for md source missing_md");

    orphan_guard_.cleanup();
}

// on_md_channel_ready (晚到 STARTED) 启动该源全部 pending 策略并清空 pending
TEST_F(ProcessSupervisorTest, OnMdChannelReadyStartsPendingStrategies) {
    for (const auto& name : {"stg_a", "stg_b"}) {
        ProcessEntry entry;
        entry.name = name;
        entry.category = Category::Strategy;
        entry.exe = worker_exe_;
        entry.start_dir = worker_exe_.parent_path();
        entry.restart = default_restart_policy(Category::Strategy);
        entry.restart.enabled = false;
        entry.md_source = "dzmd_ctp";
        entry.enabled = true;
        registry_.register_strategy(entry);
    }

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();

    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_);
    shm_mgr_->set_supervisor(&supervisor);

    // 源未 ready: start 全部进 pending
    EXPECT_FALSE(supervisor.start_process("stg_a"));
    EXPECT_FALSE(supervisor.start_process("stg_b"));
    std::string msg;
    EXPECT_TRUE(supervisor.is_pending_strategy("stg_a", msg));
    EXPECT_TRUE(supervisor.is_pending_strategy("stg_b", msg));

    // 建通道 + 置 ready (模拟 master 编排), 触发 on_md_channel_ready 补启动
    shm_mgr_->create_md_channel("dzmd_ctp");
    auto meta = shm::ChannelMeta::open_only(shm::channel_name("dzevent"), dztrader::paths::shm());
    shm::MultiWriter writer =
        shm::MultiWriter::create(std::make_shared<shm::ChannelMeta>(std::move(meta)), "md_sim");
    platform::write_ext_inst_raw(writer, dztrader::FRAME_NOTIFY_MD_STARTED, "dzmd_ctp");
    shm_mgr_->drain_event_channel();

    // pending 已清空, 两个策略已 spawn
    EXPECT_FALSE(supervisor.is_pending_strategy("stg_a", msg));
    EXPECT_FALSE(supervisor.is_pending_strategy("stg_b", msg));
    EXPECT_NE(supervisor.find_child("stg_a"), nullptr);
    EXPECT_NE(supervisor.find_child("stg_b"), nullptr);

    // 清理
    supervisor.shutdown();
    (void)wait_for_io(std::chrono::milliseconds(15000),
                      [&] { return supervisor.children().empty(); });
    orphan_guard_.cleanup();
}

// 策略 spawn 前预注册 md 读者 (契约 4.3): on_md_channel_ready 后 readers 表含 stg.<name>
TEST_F(ProcessSupervisorTest, StrategyReaderPreRegisteredOnMdChannel) {
    ProcessEntry entry;
    entry.name = "stg_reader";
    entry.category = Category::Strategy;
    entry.exe = worker_exe_;
    entry.start_dir = worker_exe_.parent_path();
    entry.restart = default_restart_policy(Category::Strategy);
    entry.restart.enabled = false;
    entry.md_source = "dzmd_ctp";
    entry.enabled = true;
    registry_.register_strategy(entry);

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();

    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_);
    shm_mgr_->set_supervisor(&supervisor);

    // pending -> ready -> spawn
    EXPECT_FALSE(supervisor.start_process("stg_reader"));
    shm_mgr_->create_md_channel("dzmd_ctp");
    auto meta = shm::ChannelMeta::open_only(shm::channel_name("dzevent"), dztrader::paths::shm());
    shm::MultiWriter writer =
        shm::MultiWriter::create(std::make_shared<shm::ChannelMeta>(std::move(meta)), "md_sim");
    platform::write_ext_inst_raw(writer, dztrader::FRAME_NOTIFY_MD_STARTED, "dzmd_ctp");
    shm_mgr_->drain_event_channel();

    // md 通道 readers 表已含 stg.stg_reader (master 预注册)
    auto md_meta = shm::ChannelMeta::open_only("dzmd_ctp", dztrader::paths::shm());
    auto names = md_meta.reader_names();
    EXPECT_TRUE(std::find(names.begin(), names.end(), "stg.stg_reader") != names.end());

    // 清理
    supervisor.shutdown();
    (void)wait_for_io(std::chrono::milliseconds(15000),
                      [&] { return supervisor.children().empty(); });
    orphan_guard_.cleanup();
}

// ── enabled 生命周期 / restart_pending / 快照一致性（#1007，契约 process）──

// start_all 只拉起 enabled=true 的策略；被跳过的策略推 Stopped，快照也覆盖其状态
TEST_F(ProcessSupervisorTest, StartAllSkipsDisabledStrategiesAndSnapshotCoversStatus) {
    auto entry = make_strategy_entry("stg_off", {"longrun", "60"});
    entry.md_source = "dzmd_ctp";
    entry.enabled = false;
    registry_.register_strategy(entry);

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();
    auto reader = make_event_reader("stg_off_probe");
    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_, 1);
    shm_mgr_->set_supervisor(&supervisor);
    auto writer = make_event_writer("stg_off_writer");

    supervisor.start_all();
    EXPECT_TRUE(supervisor.children().empty());
    auto frames = drain_process_frames(reader);
    const bool saw_stopped = std::any_of(frames.begin(), frames.end(), [](const ProcessFrame& f) {
        return f.type == dztrader::FRAME_RTN_PROCESS_STATUS && f.status.name == "stg_off" &&
               f.status.state == ChildState::Stopped && !f.status.event.has_value();
    });
    EXPECT_TRUE(saw_stopped) << "disabled strategy must be reported Stopped on start_all";

    // 全量快照也须覆盖：config enabled=false + Stopped（event 缺失）
    send_query_full_snapshot(writer);
    shm_mgr_->drain_event_channel();
    auto snap = drain_process_frames(reader);
    EXPECT_TRUE(has_config_enabled(snap, "stg_off", false));
    const bool snap_stopped = std::any_of(snap.begin(), snap.end(), [](const ProcessFrame& f) {
        return f.type == dztrader::FRAME_RTN_PROCESS_STATUS && f.status.name == "stg_off" &&
               f.status.state == ChildState::Stopped && !f.status.event.has_value();
    });
    EXPECT_TRUE(snap_stopped);

    orphan_guard_.cleanup();
}

// Start/Stop 运行中策略：enabled 持久化 + 帧序（先 CONFIG 后 STATUS）+ 禁用后不自动重启
TEST_F(ProcessSupervisorTest, StartStopRunningStrategyPersistEnabledAndFrameOrder) {
    auto entry = make_strategy_entry("stg_life", {"longrun", "60"});
    entry.md_source = "dzmd_ctp";
    entry.enabled = false;  // 初始 disabled；Start 受理后置 true
    registry_.register_strategy(entry);

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    shm_mgr_->create_md_channel("dzmd_ctp");
    shm_mgr_->mark_md_channel_ready("dzmd_ctp");
    orphan_guard_.startup();
    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_, 1);
    shm_mgr_->set_supervisor(&supervisor);
    auto reader = make_event_reader("stg_life_probe");
    auto writer = make_event_writer("stg_life_writer");

    // 第一次 Start：CONFIG(enabled=true) 先于 STATUS(Running + StartSucceeded)
    send_process_control(writer, platform::ProcessAction::Start, "stg_life");
    shm_mgr_->drain_event_channel();
    auto start_frames = drain_process_frames(reader);
    ASSERT_FALSE(start_frames.empty());
    EXPECT_EQ(start_frames.front().type, dztrader::FRAME_RTN_PROCESS_CONFIG);
    EXPECT_TRUE(has_config_enabled(start_frames, "stg_life", true));
    const int start_cfg_idx = frame_index(start_frames, dztrader::FRAME_RTN_PROCESS_CONFIG);
    const int start_st_idx = frame_index(start_frames, dztrader::FRAME_RTN_PROCESS_STATUS);
    ASSERT_GE(start_cfg_idx, 0);
    ASSERT_GE(start_st_idx, 0);
    EXPECT_LT(start_cfg_idx, start_st_idx);
    ASSERT_FALSE(supervisor.children().empty());
    const int pid = static_cast<int>(supervisor.children()[0]->pid());
    auto last_status = [](const std::vector<ProcessFrame>& frames, const std::string& name) {
        const ProcessFrame* last = nullptr;
        for (const auto& f : frames) {
            if (f.type == dztrader::FRAME_RTN_PROCESS_STATUS && f.status.name == name) {
                last = &f;
            }
        }
        return last;
    };
    const auto* st = last_status(start_frames, "stg_life");
    ASSERT_NE(st, nullptr);
    EXPECT_EQ(st->status.state, ChildState::Running);
    EXPECT_EQ(st->status.event, platform::ProcessEvent::StartSucceeded);
    EXPECT_TRUE(disk_strategy_enabled(read_config_json(), "stg_life", true));
    ASSERT_NE(supervisor.find_registry_entry("stg_life"), nullptr);
    EXPECT_TRUE(supervisor.find_registry_entry("stg_life")->enabled);
    const auto* mirror = shm_mgr_->process_config_store().find("stg_life");
    ASSERT_NE(mirror, nullptr);
    EXPECT_EQ((*mirror)["enabled"], true);

    // 已 enabled=true 且 Running 时再次 Start：仍按受理推 CONFIG + 状态帧（幂等 StartSucceeded）
    send_process_control(writer, platform::ProcessAction::Start, "stg_life");
    shm_mgr_->drain_event_channel();
    auto again_frames = drain_process_frames(reader);
    EXPECT_TRUE(has_config_enabled(again_frames, "stg_life", true));
    EXPECT_LT(frame_index(again_frames, dztrader::FRAME_RTN_PROCESS_CONFIG),
              frame_index(again_frames, dztrader::FRAME_RTN_PROCESS_STATUS));
    const auto* st2 = last_status(again_frames, "stg_life");
    ASSERT_NE(st2, nullptr);
    EXPECT_EQ(st2->status.state, ChildState::Running);
    EXPECT_EQ(st2->status.event, platform::ProcessEvent::StartSucceeded);
    EXPECT_EQ(supervisor.children().size(), 1u);
    EXPECT_EQ(static_cast<int>(supervisor.children()[0]->pid()), pid);

    // Stop：CONFIG(enabled=false) 先于 STATUS(Stopping + StopSucceeded)
    send_process_control(writer, platform::ProcessAction::Stop, "stg_life");
    shm_mgr_->drain_event_channel();
    auto stop_frames = drain_process_frames(reader);
    EXPECT_TRUE(has_config_enabled(stop_frames, "stg_life", false));
    const int stop_cfg_idx = frame_index(stop_frames, dztrader::FRAME_RTN_PROCESS_CONFIG);
    const int stop_st_idx = frame_index(stop_frames, dztrader::FRAME_RTN_PROCESS_STATUS);
    ASSERT_GE(stop_cfg_idx, 0);
    ASSERT_GE(stop_st_idx, 0);
    EXPECT_LT(stop_cfg_idx, stop_st_idx);
    const auto* st3 = last_status(stop_frames, "stg_life");
    ASSERT_NE(st3, nullptr);
    EXPECT_EQ(st3->status.state, ChildState::Stopping);
    EXPECT_EQ(st3->status.event, platform::ProcessEvent::StopSucceeded);
    EXPECT_TRUE(disk_strategy_enabled(read_config_json(), "stg_life", false));
    ASSERT_NE(supervisor.find_registry_entry("stg_life"), nullptr);
    EXPECT_FALSE(supervisor.find_registry_entry("stg_life")->enabled);

    // worker 不读事件通道 -> 1s 超时强杀退出，Crashed 不重启（enabled=false 闸门）
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(10000),
                            [&] { return supervisor.children().empty(); }));
    auto after = drain_process_frames(reader);
    const bool saw_disabled_crash =
        std::any_of(after.begin(), after.end(), [](const ProcessFrame& f) {
            return f.type == dztrader::FRAME_RTN_PROCESS_STATUS && f.status.name == "stg_life" &&
                   f.status.state == ChildState::Crashed && !f.status.restart_pending &&
                   f.status.message.find("exit_code=") != std::string::npos &&
                   f.status.message.find("strategy disabled") != std::string::npos;
        });
    EXPECT_TRUE(saw_disabled_crash) << "Stop then crash must not restart while enabled=false";
    EXPECT_FALSE(supervisor.find_registry_entry("stg_life")->enabled);

    orphan_guard_.cleanup();
}

// 崩溃等待重启：Crashed + restart_pending=true；等待期间 Stop 取消定时器、保持 Crashed、
// enabled=false、restart_pending=false，驱动超过退避仍无第二次 spawn；快照一致
TEST_F(ProcessSupervisorTest, CrashRestartPendingAndStopCancelsPendingRestart) {
    const auto marker = tmp_dir_ / "stop_pending_crash.marker";
    auto entry = make_restart_entry("stg_crash", {"crash_once", marker.string(), "7"},
                                    /*max_attempts=*/3, /*backoff_sec=*/3);
    entry.md_source = "dzmd_ctp";
    registry_.register_strategy(entry);

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    shm_mgr_->create_md_channel("dzmd_ctp");
    shm_mgr_->mark_md_channel_ready("dzmd_ctp");
    orphan_guard_.startup();
    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_, 1);
    shm_mgr_->set_supervisor(&supervisor);
    auto reader = make_event_reader("crash_stop_probe");
    auto writer = make_event_writer("crash_stop_writer");

    supervisor.start_all();
    ASSERT_EQ(supervisor.children().size(), 1u);
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(5000),
                            [&] { return supervisor.children().empty(); }));
    auto crash_frames = drain_process_frames(reader);
    const bool saw_will_restart =
        std::any_of(crash_frames.begin(), crash_frames.end(), [](const ProcessFrame& f) {
            return f.type == dztrader::FRAME_RTN_PROCESS_STATUS && f.status.name == "stg_crash" &&
                   f.status.state == ChildState::Crashed && f.status.restart_pending &&
                   f.status.message.find("exit_code=7") != std::string::npos &&
                   f.status.message.find("will restart (attempt 1/3)") != std::string::npos;
        });
    EXPECT_TRUE(saw_will_restart);

    // 等待重启期间快照：Crashed + restart_pending=true（仅挂起定时器期间）
    send_query_full_snapshot(writer);
    shm_mgr_->drain_event_channel();
    auto snap = drain_process_frames(reader);
    EXPECT_TRUE(has_config_enabled(snap, "stg_crash", true));
    const bool snap_waiting = std::any_of(snap.begin(), snap.end(), [](const ProcessFrame& f) {
        return f.type == dztrader::FRAME_RTN_PROCESS_STATUS && f.status.name == "stg_crash" &&
               f.status.state == ChildState::Crashed && f.status.restart_pending &&
               f.status.message.find("will restart") != std::string::npos &&
               !f.status.event.has_value();
    });
    EXPECT_TRUE(snap_waiting);

    // 等待期间 Stop：先 CONFIG(enabled=false) 再 STATUS(Crashed + StopSucceeded)
    send_process_control(writer, platform::ProcessAction::Stop, "stg_crash");
    shm_mgr_->drain_event_channel();
    auto stop_frames = drain_process_frames(reader);
    EXPECT_TRUE(has_config_enabled(stop_frames, "stg_crash", false));
    const int cfg_idx = frame_index(stop_frames, dztrader::FRAME_RTN_PROCESS_CONFIG);
    const int st_idx = frame_index(stop_frames, dztrader::FRAME_RTN_PROCESS_STATUS);
    ASSERT_GE(cfg_idx, 0);
    ASSERT_GE(st_idx, 0);
    EXPECT_LT(cfg_idx, st_idx);
    const ProcessFrame* stop_st = nullptr;
    for (const auto& f : stop_frames) {
        if (f.type == dztrader::FRAME_RTN_PROCESS_STATUS && f.status.name == "stg_crash") {
            stop_st = &f;
        }
    }
    ASSERT_NE(stop_st, nullptr);
    EXPECT_EQ(stop_st->status.state, ChildState::Crashed);
    EXPECT_EQ(stop_st->status.event, platform::ProcessEvent::StopSucceeded);
    EXPECT_FALSE(stop_st->status.restart_pending);
    EXPECT_NE(stop_st->status.message.find("exit_code=7"), std::string::npos);
    EXPECT_NE(stop_st->status.message.find("restart cancelled"), std::string::npos);
    EXPECT_EQ(stop_st->status.message.find("will restart"), std::string::npos);
    EXPECT_TRUE(disk_strategy_enabled(read_config_json(), "stg_crash", false));
    ASSERT_NE(supervisor.find_registry_entry("stg_crash"), nullptr);
    EXPECT_FALSE(supervisor.find_registry_entry("stg_crash")->enabled);

    // 驱动超过退避（3s）：无第二次 spawn、无 Running
    ioc_.restart();
    ioc_.run_for(std::chrono::seconds(5));
    EXPECT_TRUE(supervisor.children().empty());
    auto after = drain_process_frames(reader);
    EXPECT_FALSE(has_status(after, "stg_crash", ChildState::Running));

    // Stop 后快照：Crashed、restart_pending=false、enabled=false
    send_query_full_snapshot(writer);
    shm_mgr_->drain_event_channel();
    auto snap2 = drain_process_frames(reader);
    EXPECT_TRUE(has_config_enabled(snap2, "stg_crash", false));
    const bool snap_after_stop = std::any_of(snap2.begin(), snap2.end(), [](const ProcessFrame& f) {
        return f.type == dztrader::FRAME_RTN_PROCESS_STATUS && f.status.name == "stg_crash" &&
               f.status.state == ChildState::Crashed && !f.status.restart_pending &&
               f.status.message.find("restart cancelled") != std::string::npos;
    });
    EXPECT_TRUE(snap_after_stop);

    orphan_guard_.cleanup();
}

// 自动重启成功不改 enabled：重启成功推 Running（restart_pending=false、event 缺失），
// 不发配置帧、enabled 保持 true（磁盘/registry/mirror 一致）
TEST_F(ProcessSupervisorTest, RestartSuccessKeepsEnabledTrue) {
    const auto marker = tmp_dir_ / "restart_enabled.marker";
    auto entry = make_restart_entry("stg_crash", {"crash_once", marker.string(), "7"},
                                    /*max_attempts=*/2, /*backoff_sec=*/1);
    entry.md_source = "dzmd_ctp";
    entry.enabled = false;  // 初始 disabled；Start 受理后置 enabled=true 并持久化
    registry_.register_strategy(entry);

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    shm_mgr_->create_md_channel("dzmd_ctp");
    shm_mgr_->mark_md_channel_ready("dzmd_ctp");
    orphan_guard_.startup();
    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_, 1);
    shm_mgr_->set_supervisor(&supervisor);
    auto reader = make_event_reader("restart_enabled_probe");
    auto writer = make_event_writer("restart_enabled_writer");

    send_process_control(writer, platform::ProcessAction::Start, "stg_crash");
    shm_mgr_->drain_event_channel();
    ASSERT_EQ(supervisor.children().size(), 1u);
    const int first_pid = static_cast<int>(supervisor.children()[0]->pid());
    ASSERT_NE(first_pid, 0);
    EXPECT_TRUE(disk_strategy_enabled(read_config_json(), "stg_crash", true));
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(5000),
                            [&] { return supervisor.children().empty(); }));
    auto crash_frames = drain_process_frames(reader);
    EXPECT_TRUE(std::any_of(crash_frames.begin(), crash_frames.end(), [](const ProcessFrame& f) {
        return f.type == dztrader::FRAME_RTN_PROCESS_STATUS && f.status.name == "stg_crash" &&
               f.status.state == ChildState::Crashed && f.status.restart_pending;
    }));

    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(4000), [&] {
        auto child = supervisor.find_child("stg_crash");
        return child && child->state() == ChildState::Running &&
               static_cast<int>(child->pid()) != first_pid;
    }));
    auto restart_frames = drain_process_frames(reader);
    const bool saw_running =
        std::any_of(restart_frames.begin(), restart_frames.end(), [](const ProcessFrame& f) {
            return f.type == dztrader::FRAME_RTN_PROCESS_STATUS && f.status.name == "stg_crash" &&
                   f.status.state == ChildState::Running && !f.status.restart_pending &&
                   !f.status.event.has_value();
        });
    EXPECT_TRUE(saw_running);
    EXPECT_FALSE(has_config_enabled(restart_frames, "stg_crash", false));
    EXPECT_FALSE(has_config_enabled(restart_frames, "stg_crash", true));
    ASSERT_NE(supervisor.find_registry_entry("stg_crash"), nullptr);
    EXPECT_TRUE(supervisor.find_registry_entry("stg_crash")->enabled);
    const auto* mirror = shm_mgr_->process_config_store().find("stg_crash");
    ASSERT_NE(mirror, nullptr);
    EXPECT_EQ((*mirror)["enabled"], true);
    EXPECT_TRUE(disk_strategy_enabled(read_config_json(), "stg_crash", true));

    supervisor.shutdown();
    EXPECT_TRUE(wait_for_io(std::chrono::milliseconds(15000),
                            [&] { return supervisor.children().empty(); }));
    orphan_guard_.cleanup();
}

// 正常退出（exit 0）不重启、不改 enabled；状态为 Stopped（event 缺失）
TEST_F(ProcessSupervisorTest, NormalExitKeepsEnabledTrue) {
    auto entry = make_strategy_entry("quick", {"quick", "1"});
    entry.md_source = "dzmd_ctp";
    entry.restart.enabled = true;
    entry.restart.max_attempts = 2;
    entry.restart.backoff_sec = 1;
    entry.enabled = false;  // 初始 disabled；Start 受理后置 enabled=true 并持久化
    registry_.register_strategy(entry);

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    shm_mgr_->create_md_channel("dzmd_ctp");
    shm_mgr_->mark_md_channel_ready("dzmd_ctp");
    orphan_guard_.startup();
    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_, 1);
    shm_mgr_->set_supervisor(&supervisor);
    auto reader = make_event_reader("normal_exit_enabled_probe");
    auto writer = make_event_writer("normal_exit_enabled_writer");

    send_process_control(writer, platform::ProcessAction::Start, "quick");
    shm_mgr_->drain_event_channel();
    ASSERT_EQ(supervisor.children().size(), 1u);
    EXPECT_TRUE(disk_strategy_enabled(read_config_json(), "quick", true));
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(6000),
                            [&] { return supervisor.children().empty(); }));
    auto frames = drain_process_frames(reader);
    const bool saw_stopped = std::any_of(frames.begin(), frames.end(), [](const ProcessFrame& f) {
        return f.type == dztrader::FRAME_RTN_PROCESS_STATUS && f.status.name == "quick" &&
               f.status.state == ChildState::Stopped && !f.status.event.has_value();
    });
    EXPECT_TRUE(saw_stopped);
    EXPECT_FALSE(has_status(frames, "quick", ChildState::Crashed));

    // 越过退避窗口：不得重启
    ioc_.restart();
    ioc_.run_for(std::chrono::seconds(2));
    EXPECT_TRUE(supervisor.children().empty());
    auto after = drain_process_frames(reader);
    EXPECT_EQ(std::count_if(after.begin(), after.end(),
                            [](const ProcessFrame& f) {
                                return f.type == dztrader::FRAME_RTN_PROCESS_STATUS &&
                                       f.status.name == "quick" &&
                                       f.status.state == ChildState::Running;
                            }),
              0);
    ASSERT_NE(supervisor.find_registry_entry("quick"), nullptr);
    EXPECT_TRUE(supervisor.find_registry_entry("quick")->enabled);
    const auto* mirror = shm_mgr_->process_config_store().find("quick");
    ASSERT_NE(mirror, nullptr);
    EXPECT_EQ((*mirror)["enabled"], true);
    EXPECT_TRUE(disk_strategy_enabled(read_config_json(), "quick", true));

    orphan_guard_.cleanup();
}

// 运行中策略 enabled 被改 false 后崩溃：Crashed 含退出码与 strategy disabled，不自动重启
TEST_F(ProcessSupervisorTest, CrashWithStrategyDisabledDoesNotRestart) {
    const auto marker = tmp_dir_ / "disabled_crash.marker";
    auto entry = make_restart_entry("stg_dis", {"crash_once", marker.string(), "7"},
                                    /*max_attempts=*/3, /*backoff_sec=*/2);
    entry.md_source = "dzmd_ctp";
    registry_.register_strategy(entry);

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    shm_mgr_->create_md_channel("dzmd_ctp");
    shm_mgr_->mark_md_channel_ready("dzmd_ctp");
    orphan_guard_.startup();
    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_, 1);
    shm_mgr_->set_supervisor(&supervisor);
    auto reader = make_event_reader("disabled_crash_probe");

    supervisor.start_all();
    ASSERT_NE(supervisor.find_child("stg_dis"), nullptr);
    // 退出回调尚未驱动前，用 update_entry_config 把运行中策略 enabled 改 false
    const auto* mirror = shm_mgr_->process_config_store().find("stg_dis");
    ASSERT_NE(mirror, nullptr);
    nlohmann::json full = *mirror;
    full["enabled"] = false;
    supervisor.update_entry_config("stg_dis", full);

    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(5000),
                            [&] { return supervisor.children().empty(); }));
    auto frames = drain_process_frames(reader);
    const bool saw_disabled_crash =
        std::any_of(frames.begin(), frames.end(), [](const ProcessFrame& f) {
            return f.type == dztrader::FRAME_RTN_PROCESS_STATUS && f.status.name == "stg_dis" &&
                   f.status.state == ChildState::Crashed && !f.status.restart_pending &&
                   f.status.message.find("exit_code=7") != std::string::npos &&
                   f.status.message.find("strategy disabled") != std::string::npos &&
                   f.status.message.find("will restart") == std::string::npos;
        });
    EXPECT_TRUE(saw_disabled_crash);

    ioc_.restart();
    ioc_.run_for(std::chrono::seconds(4));
    EXPECT_TRUE(supervisor.children().empty());
    auto after = drain_process_frames(reader);
    EXPECT_FALSE(has_status(after, "stg_dis", ChildState::Running));

    orphan_guard_.cleanup();
}

// 挂起重启定时器触发时再查 registry：失败前 enabled 改 false -> 忽略、清计数、不 spawn
TEST_F(ProcessSupervisorTest, RestartTimerRechecksDisabledBeforeSpawn) {
    const auto marker = tmp_dir_ / "timer_disabled.marker";
    auto entry = make_restart_entry("stg_timer", {"crash_once", marker.string(), "7"},
                                    /*max_attempts=*/3, /*backoff_sec=*/2);
    entry.md_source = "dzmd_ctp";
    registry_.register_strategy(entry);

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    shm_mgr_->create_md_channel("dzmd_ctp");
    shm_mgr_->mark_md_channel_ready("dzmd_ctp");
    orphan_guard_.startup();
    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_, 1);
    shm_mgr_->set_supervisor(&supervisor);
    auto reader = make_event_reader("timer_disabled_probe");
    auto writer = make_event_writer("timer_disabled_writer");

    supervisor.start_all();
    ASSERT_EQ(supervisor.children().size(), 1u);
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(5000),
                            [&] { return supervisor.children().empty(); }));
    auto crash_frames = drain_process_frames(reader);
    const bool saw_waiting =
        std::any_of(crash_frames.begin(), crash_frames.end(), [](const ProcessFrame& f) {
            return f.type == dztrader::FRAME_RTN_PROCESS_STATUS && f.status.name == "stg_timer" &&
                   f.status.state == ChildState::Crashed && f.status.restart_pending;
        });
    ASSERT_TRUE(saw_waiting);

    const auto* mirror = shm_mgr_->process_config_store().find("stg_timer");
    ASSERT_NE(mirror, nullptr);
    nlohmann::json full = *mirror;
    full["enabled"] = false;
    supervisor.update_entry_config("stg_timer", full);

    // 驱动 io_context 越过 2s 退避：定时器触发时查 registry 发现 enabled=false -> 不 spawn
    ioc_.restart();
    ioc_.run_for(std::chrono::seconds(4));
    EXPECT_TRUE(supervisor.children().empty());
    auto after = drain_process_frames(reader);
    EXPECT_FALSE(has_status(after, "stg_timer", ChildState::Running));
    const bool saw_skipped = std::any_of(after.begin(), after.end(), [](const ProcessFrame& f) {
        return f.type == dztrader::FRAME_RTN_PROCESS_STATUS && f.status.name == "stg_timer" &&
               f.status.state == ChildState::Crashed && !f.status.restart_pending &&
               f.status.message.find("strategy disabled") != std::string::npos;
    });
    EXPECT_TRUE(saw_skipped);

    // 快照不再声称等待重启
    send_query_full_snapshot(writer);
    shm_mgr_->drain_event_channel();
    auto snap = drain_process_frames(reader);
    const bool snap_not_waiting = std::any_of(snap.begin(), snap.end(), [](const ProcessFrame& f) {
        return f.type == dztrader::FRAME_RTN_PROCESS_STATUS && f.status.name == "stg_timer" &&
               f.status.state == ChildState::Crashed && !f.status.restart_pending &&
               f.status.message.find("strategy disabled") != std::string::npos;
    });
    EXPECT_TRUE(snap_not_waiting);

    orphan_guard_.cleanup();
}

// spawn 失败（无 child 的 Crashed）在快照中报告 Crashed + message + restart_pending=false
TEST_F(ProcessSupervisorTest, SpawnFailureSnapshotReportsCrashed) {
    auto entry = make_strategy_entry("stg_bad", {"longrun", "60"});
    entry.md_source = "dzmd_ctp";
    entry.enabled = true;
    entry.exe = tmp_dir_ / "no_such_worker";
    entry.start_dir = tmp_dir_;
    registry_.register_strategy(entry);

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    shm_mgr_->create_md_channel("dzmd_ctp");
    shm_mgr_->mark_md_channel_ready("dzmd_ctp");
    orphan_guard_.startup();
    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_, 1);
    shm_mgr_->set_supervisor(&supervisor);
    auto reader = make_event_reader("spawn_fail_snap_probe");
    auto writer = make_event_writer("spawn_fail_snap_writer");

    supervisor.start_all();
    EXPECT_TRUE(supervisor.children().empty());
    (void)drain_process_frames(reader);

    send_query_full_snapshot(writer);
    shm_mgr_->drain_event_channel();
    auto snap = drain_process_frames(reader);
    EXPECT_TRUE(has_config_enabled(snap, "stg_bad", true));
    const bool snap_spawn_failed = std::any_of(snap.begin(), snap.end(), [](const ProcessFrame& f) {
        return f.type == dztrader::FRAME_RTN_PROCESS_STATUS && f.status.name == "stg_bad" &&
               f.status.state == ChildState::Crashed && !f.status.restart_pending &&
               f.status.message.find("spawn child failed") != std::string::npos &&
               !f.status.event.has_value();
    });
    EXPECT_TRUE(snap_spawn_failed);

    orphan_guard_.cleanup();
}

// Python 解释器解析顺序（契约 process ProcessConfig.python）：
// 显式 python → DZTRADER_PYTHON → [master].python_executable → PATH 探测 python3/python。
TEST_F(ProcessSupervisorTest, ResolvePythonInterpreterPriorityOrderAndPathFallback) {
#if defined(_WIN32)
    constexpr const char* kExeSuffix = ".exe";
#else
    constexpr const char* kExeSuffix = "";
#endif
#if !defined(_WIN32)
    const auto all_exec = std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec |
                          std::filesystem::perms::others_exec;
#endif
    const auto make_exec = [&](const std::filesystem::path& path) {
        std::filesystem::copy_file(worker_exe_, path,
                                   std::filesystem::copy_options::overwrite_existing);
#if !defined(_WIN32)
        std::filesystem::permissions(path, all_exec, std::filesystem::perm_options::add);
#endif
        return path;
    };
    const auto explicit_path = make_exec(tmp_dir_ / "explicit_python");
    const auto env_path = make_exec(tmp_dir_ / "env_python");
    const auto configured_path = make_exec(tmp_dir_ / "configured_python");
    const auto path_python3_dir = tmp_dir_ / "path_python3";
    const auto path_python_dir = tmp_dir_ / "path_python";
    const auto path_empty_dir = tmp_dir_ / "path_empty";
    std::filesystem::create_directories(path_python3_dir);
    std::filesystem::create_directories(path_python_dir);
    std::filesystem::create_directories(path_empty_dir);
    const auto python3_exe = make_exec(path_python3_dir / ("python3" + std::string(kExeSuffix)));
    const auto python_exe = make_exec(path_python_dir / ("python" + std::string(kExeSuffix)));
#if !defined(_WIN32)
    // 存在但不可执行（POSIX X_OK 失败）：高优先候选跳过并继续下一档
    const auto non_exec_path = tmp_dir_ / "non_exec_python";
    std::ofstream(non_exec_path) << "#!/bin/sh\n";
    std::filesystem::permissions(non_exec_path, all_exec, std::filesystem::perm_options::remove);
#endif

    ScopedEnvOverride path_guard("PATH", path_python3_dir.string());
    {
        ScopedEnvOverride py_guard("DZTRADER_PYTHON", env_path.string());
        EXPECT_EQ(resolve_python_interpreter(explicit_path.string(), configured_path.string()),
                  explicit_path.string());
        EXPECT_EQ(resolve_python_interpreter("", configured_path.string()), env_path.string());
        // 不可用的高优先候选记日志后继续下一档
        EXPECT_EQ(resolve_python_interpreter((tmp_dir_ / "missing_python").string(), ""),
                  env_path.string());
#if !defined(_WIN32)
        EXPECT_EQ(resolve_python_interpreter(non_exec_path.string(), ""), env_path.string());
#endif
    }
    {
        ScopedEnvOverride py_guard("DZTRADER_PYTHON", std::string{});
        EXPECT_EQ(resolve_python_interpreter("", configured_path.string()),
                  configured_path.string());
        const auto resolved = resolve_python_interpreter("", "");
        ASSERT_TRUE(resolved.has_value());
        std::error_code ec;
        EXPECT_TRUE(std::filesystem::equivalent(std::filesystem::path(*resolved), python3_exe, ec))
            << "resolved=" << *resolved << " expected=" << python3_exe.string() << " error=\""
            << ec.message() << "\"";
    }
    {
        ScopedEnvOverride py_guard("DZTRADER_PYTHON", std::nullopt);
        EXPECT_EQ(resolve_python_interpreter("", configured_path.string()),
                  configured_path.string());
        const auto resolved = resolve_python_interpreter("", "");
        ASSERT_TRUE(resolved.has_value());
        std::error_code ec;
        EXPECT_TRUE(std::filesystem::equivalent(std::filesystem::path(*resolved), python3_exe, ec))
            << "resolved=" << *resolved << " expected=" << python3_exe.string() << " error=\""
            << ec.message() << "\"";
    }
    {
        ScopedEnvOverride py_guard("DZTRADER_PYTHON", std::nullopt);
        ScopedEnvOverride path_guard2("PATH", path_python_dir.string());
        const auto resolved = resolve_python_interpreter("", "");
        ASSERT_TRUE(resolved.has_value());
        std::error_code ec;
        EXPECT_TRUE(std::filesystem::equivalent(std::filesystem::path(*resolved), python_exe, ec))
            << "resolved=" << *resolved << " expected=" << python_exe.string() << " error=\""
            << ec.message() << "\"";
    }
    {
        ScopedEnvOverride py_guard("DZTRADER_PYTHON", std::nullopt);
        ScopedEnvOverride path_guard2("PATH", path_empty_dir.string());
        EXPECT_FALSE(resolve_python_interpreter("", "").has_value());
    }
}

// kind=python 启动转换：解释器 + 入口脚本 + 参数；work_dir 作为子进程 cwd；
// 子进程收到 DZTRADER_STRATEGY_ID / DZTRADER_STRATEGY_HOME（带尾分隔符）。
TEST_F(ProcessSupervisorTest, PythonStrategyLaunchesInterpreterScriptArgsAndWorkDir) {
    const auto script = tmp_dir_ / "stg_py.py";
    std::ofstream(script) << "print('hello')\n";
    const auto work_dir = tmp_dir_ / "py_work";
    std::filesystem::create_directories(work_dir);
    const auto argv_log = tmp_dir_ / "py_argv.log";
    const auto env_log = tmp_dir_ / "py_env.log";

    auto entry = make_strategy_entry("stg_py", {"60"});
    entry.kind = "python";
    entry.exe = script;
    entry.python = worker_exe_.string();
    entry.work_dir = work_dir;
    entry.start_dir = work_dir;
    entry.env["DZ_TEST_ARGV_DUMP"] = argv_log.string();
    entry.env["DZ_TEST_ENV_DUMP"] = env_log.string();
    registry_.register_strategy(entry);

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();
    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_,
                                 /*single_stop_timeout_sec=*/1);
    supervisor.start_all();
    ASSERT_EQ(supervisor.children().size(), 1u);
    EXPECT_EQ(supervisor.children()[0]->entry().exe, worker_exe_);
    ASSERT_EQ(supervisor.children()[0]->entry().args.size(), 2u);
    EXPECT_EQ(supervisor.children()[0]->entry().args[0], script.string());
    EXPECT_EQ(supervisor.children()[0]->entry().args[1], "60");

    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(5000), [&] {
        return !read_lines(argv_log).empty() && !read_lines(env_log).empty();
    }));
    const auto argv_lines = read_lines(argv_log);
    const auto env_lines = read_lines(env_log);
    ASSERT_FALSE(argv_lines.empty());
    ASSERT_FALSE(env_lines.empty());
    EXPECT_EQ(argv_lines[0], std::format("{} 60", script.string()));
    EXPECT_NE(env_lines[0].find("id=stg_py"), std::string::npos) << env_lines[0];
    EXPECT_NE(env_lines[0].find("home=" + with_trailing_separator(work_dir)), std::string::npos)
        << env_lines[0];
    EXPECT_NE(env_lines[0].find("cwd=" + work_dir.string()), std::string::npos) << env_lines[0];
    EXPECT_NE(env_lines[0].find("recover=<unset>"), std::string::npos) << env_lines[0];

    supervisor.shutdown();
    EXPECT_TRUE(wait_for_io(std::chrono::milliseconds(10000),
                            [&] { return supervisor.children().empty(); }));
    orphan_guard_.cleanup();
}

// 解释器解析第三档 [master].python_executable 生效（无显式 python、无 DZTRADER_PYTHON、
// PATH 不可用）；work_dir 缺省为入口目录并作为子进程 cwd + DZTRADER_STRATEGY_HOME。
TEST_F(ProcessSupervisorTest, PythonStrategyUsesConfiguredInterpreterAndDefaultsWorkDirToEntryDir) {
    ScopedEnvOverride path_guard("PATH", std::string{});
    ScopedEnvOverride py_guard("DZTRADER_PYTHON", std::nullopt);
    const auto script = tmp_dir_ / "entry_dir_default.py";
    std::ofstream(script) << "print('hi')\n";
    const auto argv_log = tmp_dir_ / "default_work_argv.log";
    const auto env_log = tmp_dir_ / "default_work_env.log";
    auto entry = make_strategy_entry("stg_py_default", {"60"});
    entry.kind = "python";
    entry.exe = script;
    entry.python.clear();
    entry.work_dir.clear();
    entry.start_dir.clear();
    entry.env["DZ_TEST_ARGV_DUMP"] = argv_log.string();
    entry.env["DZ_TEST_ENV_DUMP"] = env_log.string();
    registry_.register_strategy(entry);

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();
    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_,
                                 /*single_stop_timeout_sec=*/1, /*md_ready_timeout_sec=*/5,
                                 /*python_executable=*/worker_exe_.string());
    supervisor.start_all();
    ASSERT_EQ(supervisor.children().size(), 1u);
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(5000), [&] {
        return !read_lines(argv_log).empty() && !read_lines(env_log).empty();
    }));
    const auto argv_lines = read_lines(argv_log);
    const auto env_lines = read_lines(env_log);
    ASSERT_FALSE(argv_lines.empty());
    ASSERT_FALSE(env_lines.empty());
    EXPECT_EQ(argv_lines[0], std::format("{} 60", script.string()));
    EXPECT_NE(env_lines[0].find("id=stg_py_default"), std::string::npos) << env_lines[0];
    EXPECT_NE(env_lines[0].find("home=" + with_trailing_separator(script.parent_path())),
              std::string::npos)
        << env_lines[0];
    EXPECT_NE(env_lines[0].find("cwd=" + script.parent_path().string()), std::string::npos)
        << env_lines[0];

    supervisor.shutdown();
    EXPECT_TRUE(wait_for_io(std::chrono::milliseconds(10000),
                            [&] { return supervisor.children().empty(); }));
    orphan_guard_.cleanup();
}

// 策略自动重启：注入 DZTRADER_STRATEGY_RECOVER=1，不向 args 追加 --recover
// （非策略进程保持 --recover 由 InternalProcessRestartReceivesRecoverArg 覆盖）。
TEST_F(ProcessSupervisorTest, StrategyRestartInjectsRecoverEnvWithoutAppendingArg) {
    ScopedEnvOverride recover_guard("DZTRADER_STRATEGY_RECOVER", std::nullopt);
    const auto marker = tmp_dir_ / "strategy_recover_once.marker";
    const auto argv_log = tmp_dir_ / "strategy_recover_argv.log";
    const auto env_log = tmp_dir_ / "strategy_recover_env.log";
    auto entry = make_restart_entry("stg_recover", {"crash_once", marker.string(), "7"});
    entry.env["DZ_TEST_ARGV_DUMP"] = argv_log.string();
    entry.env["DZ_TEST_ENV_DUMP"] = env_log.string();
    registry_.register_strategy(entry);

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    orphan_guard_.startup();
    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_,
                                 /*single_stop_timeout_sec=*/1);
    supervisor.start_all();
    ASSERT_EQ(supervisor.children().size(), 1u);
    const auto first_pid = static_cast<int>(supervisor.children()[0]->pid());
    ASSERT_NE(first_pid, 0);

    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(5000),
                            [&] { return supervisor.children().empty(); }));
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(4000), [&] {
        auto child = supervisor.find_child("stg_recover");
        return child && child->state() == ChildState::Running &&
               static_cast<int>(child->pid()) != first_pid;
    }));
    ASSERT_TRUE(wait_for_io(std::chrono::milliseconds(3000), [&] {
        return read_lines(argv_log).size() >= 2u && read_lines(env_log).size() >= 2u;
    }));

    const auto argv_lines = read_lines(argv_log);
    const auto env_lines = read_lines(env_log);
    ASSERT_GE(argv_lines.size(), 2u);
    ASSERT_GE(env_lines.size(), 2u);
    EXPECT_EQ(argv_lines[0].find("--recover"), std::string::npos);
    EXPECT_EQ(argv_lines[1].find("--recover"), std::string::npos);
    EXPECT_NE(env_lines[0].find("recover=<unset>"), std::string::npos) << env_lines[0];
    EXPECT_NE(env_lines[1].find("recover=1"), std::string::npos) << env_lines[1];
    EXPECT_NE(env_lines[1].find("id=stg_recover"), std::string::npos) << env_lines[1];
    EXPECT_NE(env_lines[1].find("home=" + with_trailing_separator(worker_exe_.parent_path())),
              std::string::npos)
        << env_lines[1];

    supervisor.shutdown();
    EXPECT_TRUE(wait_for_io(std::chrono::milliseconds(10000),
                            [&] { return supervisor.children().empty(); }));
    orphan_guard_.cleanup();
}

// Python 解释器未找到：Start 帧回 Crashed + event=StartFailed，message 含
// `python interpreter not found`（契约 process）。
TEST_F(ProcessSupervisorTest, PythonStrategyMissingInterpreterStartFailedMessage) {
    ScopedEnvOverride path_guard("PATH", std::string{});
    ScopedEnvOverride py_guard("DZTRADER_PYTHON", std::nullopt);
    const auto script = tmp_dir_ / "missing_interp.py";
    std::ofstream(script) << "print('hi')\n";
    const auto work_dir = tmp_dir_ / "missing_interp_work";
    std::filesystem::create_directories(work_dir);

    auto entry = make_strategy_entry("stg_no_python", {});
    entry.kind = "python";
    entry.exe = script;
    entry.work_dir = work_dir;
    entry.start_dir = work_dir;
    entry.md_source = "dzmd_ctp";
    entry.enabled = false;
    entry.python.clear();
    registry_.register_strategy(entry);

    shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
    shm_mgr_->create_md_channel("dzmd_ctp");
    shm_mgr_->mark_md_channel_ready("dzmd_ctp");
    orphan_guard_.startup();
    ProcessSupervisor supervisor(ioc_, registry_, *shm_mgr_, orphan_guard_,
                                 /*single_stop_timeout_sec=*/1,
                                 /*md_ready_timeout_sec=*/5, /*python_executable=*/"");
    shm_mgr_->set_supervisor(&supervisor);
    auto reader = make_event_reader("py_missing_probe");
    auto writer = make_event_writer("py_missing_writer");

    send_process_control(writer, platform::ProcessAction::Start, "stg_no_python");
    shm_mgr_->drain_event_channel();
    auto frames = drain_process_frames(reader);
    EXPECT_TRUE(supervisor.children().empty());
    const bool failed = std::any_of(frames.begin(), frames.end(), [](const ProcessFrame& frame) {
        return frame.type == dztrader::FRAME_RTN_PROCESS_STATUS &&
               frame.status.name == "stg_no_python" && frame.status.state == ChildState::Crashed &&
               frame.status.event == platform::ProcessEvent::StartFailed &&
               frame.status.message.find("python interpreter not found") != std::string::npos;
    });
    EXPECT_TRUE(failed);
    EXPECT_FALSE(has_status(frames, "stg_no_python", ChildState::Running));
    const auto crash = supervisor.crash_state("stg_no_python");
    ASSERT_TRUE(crash.has_value());
    EXPECT_NE(crash->message.find("python interpreter not found"), std::string::npos);

    orphan_guard_.cleanup();
}

}  // namespace
}  // namespace dztrader::master
