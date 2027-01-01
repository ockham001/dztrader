/**
 * @file config_e2e_test.cpp
 * @brief #81 端到端：运行期配置的七段全量生效 / 间隔即时重排 / 组关闭 / history 运行期开关。
 *
 * 单测已覆盖快照构造（snapshot_builder_test）与配置边界（platform sysmon_test）的纯逻辑；
 * 本文件补的是**进程接线**，这些语义由 `SysmonApp::apply_sysmon_config` 的副作用顺序决定，
 * 纯函数测试观测不到：
 * 1. 一次 patch 覆盖七个配置段 → RTN 回推全量生效值、未提及字段保持默认，且成功后立即推送
 *    的快照已体现新配置（契约 sysmon §3.1.1、§4 触发 4）；
 * 2. `realtime.push_interval_sec` 运行期修改后**立即**按新间隔重排推送定时器，不等旧周期结束
 *    （契约 sysmon §3.1.1 第 2 步）；
 * 3. `sampling.groups.<key>=false` 时对应可用性为 `disabled_by_config`、数值为 null，且实时
 *    快照仍按周期到达（关闭一类指标不影响其它链路，契约 sysmon §3.1.1）；
 * 4. `history.enabled` 运行期 false→true 会建库（且**不**写 restart 标记——进程没有重启）、
 *    true→false 会 flush 并关库，两者都不影响实时快照推送（契约 sysmon §3.1.1 第 5 步）。
 *
 * 做法：起一个真实 `dzsysmon` 进程（临时 DZTRADER_HOME + 真实事件通道），用独立 reader
 * 观察帧序；每个断言都以「条件等待 + 超时即失败」表达，不用固定 sleep 当同步手段。
 *
 * 信号量与事件通道是机器全局命名空间，与 dev 栈/并行测试互扰：检测到占用时默认
 * GTEST_SKIP，`DZ_SYSMON_E2E_STRICT=1` 时 FAIL（与既有 sysmon e2e 同约定）。该用例 RUN_SERIAL。
 */

#include "sysmon_e2e_support.h"

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/env.h>
#include <dztrader/core/path.h>
#include <dztrader/platform/frame_codec.h>
#include <dztrader/platform/sysmon.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/named_semaphore.h>
#include <dztrader/shm/process_mutex.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>
#include <dztrader/sysmonstore/history_store.h>
#include <dztrader/sysmonstore/records.h>
#include <dztrader/sysmonstore/schema.h>

#include <boost/asio/io_context.hpp>
#include <boost/process/v2/process.hpp>
#include <boost/system/error_code.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace dztrader::sysmon {
namespace {

using test::e2e_strict;
using test::event_semaphore_busy;
using test::remove_semaphore;
using test::sysmon_executable;
using test::unique_suffix;

namespace process_v2 = boost::process::v2;
using namespace std::chrono_literals;

constexpr uint64_t kMB = 1024 * 1024;
/// 启动配置把推送间隔拉得很长：这样「SET 之后短窗口内出现快照」只能归因于
/// §4 触发 4 的立即推送，而不是周期推送蒙混过关。
constexpr int kLongPushIntervalSec = 300;

class ConfigE2ETest : public ::testing::Test {
protected:
    void SetUp() override {
        if (event_semaphore_busy()) {
            // 机器全局信号量被 dev 栈/其它测试实例占用：真实进程会互相唤醒错帧。
            if (e2e_strict()) {
                FAIL() << "event channel semaphore is busy";
            }
            GTEST_SKIP() << "event channel semaphore busy (dev stack or parallel test running)";
        }
        if (!std::filesystem::exists(sysmon_executable())) {
            if (e2e_strict()) {
                FAIL() << "dzsysmon executable not found: " << sysmon_executable().string();
            }
            GTEST_SKIP() << "dzsysmon executable not built: " << sysmon_executable().string();
        }

        home_ = std::filesystem::temp_directory_path() / ("dz_sysmon_cfg_e2e_" + unique_suffix());
        std::filesystem::remove_all(home_);
        std::filesystem::create_directories(home_ / "configs");
        orig_home_ = dztrader::env::get("DZTRADER_HOME");
        dztrader::env::set("DZTRADER_HOME", home_.string());
        dztrader::paths::reset_for_test();

        write_config();
        create_event_channel();
    }

    void TearDown() override {
        // 先停子进程，再释放通道映射，最后删目录（Windows 上已映射文件删不掉）
        stop_child();
        reader_.reset();
        meta_.reset();
        writer_.reset();
        // 命名信号量是机器全局资源：不 unlink 会在 /dev/shm 里随每次运行累积。
        remove_semaphore(reader_name_);
        remove_semaphore(platform::SYSMON_INSTANCE_NAME);
        dztrader::shm::ProcessMutex::remove(shm::channel_name("dzevent") + ".meta");
        dztrader::shm::ProcessMutex::remove(shm::channel_name("dzevent") + ".write");
        if (orig_home_.has_value()) {
            dztrader::env::set("DZTRADER_HOME", *orig_home_);
        } else {
            dztrader::env::unset("DZTRADER_HOME");
        }
        dztrader::paths::reset_for_test();
        std::error_code ec;
        std::filesystem::remove_all(home_, ec);
    }

    /// 最小合法 dzsysmon 配置：只参数化本文件用到的启动值，其余取契约默认值。
    ///
    /// `clock_enabled` 默认 **false**：#299 起 clock 域启用时启动即探测，默认配置里的真实
    /// NTP 服务器会让 e2e 依赖外网。只有两个 clock 专项用例显式打开它，且服务器取环回
    /// 不可路由地址（探测快速失败，不访问外网）。
    void write_config(bool history_enabled = true,
                      int push_interval_sec = kLongPushIntervalSec,
                      int measure_interval_ms = 1000,
                      bool cpu_enabled = true,
                      bool clock_enabled = false) {
        nlohmann::json cfg = {
            {"log", {{"level", "debug"}, {"flush_on", "info"}}},
            {"sampling",
             {{"measure_interval_ms", measure_interval_ms},
              {"record_interval_sec", 60},
              {"phase_offset_sec", 3},
              {"groups",
               {{"cpu", cpu_enabled},
                {"memory", true},
                {"swap", true},
                {"volumes", true},
                {"disk_io", true},
                {"network", true},
                {"temperature", true},
                {"cpu_frequency", true},
                {"clock", true}}}}},
            {"disk", {{"devices", nlohmann::json::array()}}},
            {"network", {{"hide_virtual", true}}},
            {"history",
             {{"enabled", history_enabled},
              {"raw_retention_hours", 24},
              {"max_retention_days", 30},
              {"max_bytes", 0}}},
            {"realtime", {{"push_interval_sec", push_interval_sec}}},
            {"thresholds",
             {{"cpu_sustain_used_pct", 90.0},
              {"cpu_sustain_samples", 10},
              {"memory_used_pct", 90.0},
              {"swap_used_pct", 50.0},
              {"volume_free_pct", 10.0},
              {"log_repeat_sec", 600}}},
            {"clock",
             {{"enabled", clock_enabled},
              // 环回地址：即便 clock 域被打开，也绝不访问真实 NTP 服务器（本机无监听时
              // 快速失败，结果只可能是 no_reference，不影响本文件的配置断言）。
              {"servers", nlohmann::json::array({"127.0.0.1"})},
              {"probe_times", nlohmann::json::array()},
              {"probe_timeout_ms", 1500},
              {"manual_min_interval_sec", 10},
              {"offset_warn_ms", 100},
              {"offset_error_ms", 1000},
              {"bound_alarm_ms", 200}}},
        };
        std::ofstream ofs(home_ / "configs" / "dzsysmon.json", std::ios::binary | std::ios::trunc);
        ofs << cfg.dump(2);
    }

    /// 打开 clock 域（两个 clock 专项用例用）：探测目标为环回地址，快速失败、不访问外网。
    void enable_clock_domain() {
        write_config(/*history_enabled=*/true, kLongPushIntervalSec, /*measure_interval_ms=*/1000,
                     /*cpu_enabled=*/true, /*clock_enabled=*/true);
    }

    void create_event_channel() {
        shm::ChannelConfig cfg{
            .channel_name = shm::channel_name("dzevent"),
            .shm_dir = dztrader::paths::shm(),
            .meta_file_size = 4 * kMB,
            .page_size = 1 * kMB,
            .lock_memory = false,
            .prefetch_memory = false,
        };
        meta_ = std::make_shared<shm::ChannelMeta>(shm::ChannelMeta::open_or_create(cfg));
        // reader 必须先注册：MultiWriter 构造时同步订阅者缓存，否则 notify 唤不醒本 reader。
        ASSERT_TRUE(meta_->add_reader(reader_name_, 0));
        // 生产链路由 master 的 register_subscriber(entry.name) 注册子进程；本用例自建通道，
        // 所以必须自己把 dzsysmon 登记为订阅者，否则 SET_SYSMON_CONFIG 到不了目标进程。
        ASSERT_TRUE(meta_->add_reader(platform::SYSMON_INSTANCE_NAME, 0));
        reader_ = std::make_unique<shm::Reader>(shm::Reader::create(meta_, reader_name_));
        writer_ = std::make_unique<shm::MultiWriter>(
            shm::MultiWriter::create(meta_, "dzcfg_e2e_" + unique_suffix()));
    }

    void start_child() {
        boost::system::error_code ec;
        child_ = test::spawn_dzsysmon(io_, ec);
        ASSERT_FALSE(ec) << "spawn dzsysmon failed: " << ec.message();
    }

    void stop_child() { test::stop_dzsysmon(child_); }

    /// 写一帧 SET_SYSMON_CONFIG（定向 dzsysmon）并唤醒订阅者。
    bool send_set_config(const nlohmann::json& patch) {
        // 每次发送前刷新订阅者缓存：dzsysmon 可能在上一帧之后才注册完成。
        (void)writer_->refresh_subscribers();
        const bool ok = platform::write_ext_inst_json_obj(
            *writer_, dztrader::FRAME_SET_SYSMON_CONFIG, platform::SYSMON_INSTANCE_NAME, patch);
        if (!ok) {
            return false;
        }
        writer_->notify_subscribers();
        return true;
    }

    /// 从帧视图取 payload（快照 / NOTIFY_UI 为无 instance_id 帧，配置帧带 instance_id）。
    static nlohmann::json payload_of(const shm::FrameView& view) {
        const bool broadcast = view.type() == dztrader::FRAME_RTN_SYSMON_SNAPSHOT ||
                               view.type() == dztrader::FRAME_NOTIFY_UI;
        const auto size = broadcast ? view.ext_payload_size() : view.ext_inst_payload_size();
        const auto* data = broadcast ? view.ext_payload() : view.ext_inst_payload();
        return nlohmann::json::parse(reinterpret_cast<const char*>(data),
                                     reinterpret_cast<const char*>(data) + size);
    }

    /// 在窗口内等指定类型的帧，**保留**窗口内读到的其它 JSON 帧到 `pending_`。
    ///
    /// 保留是必需的：一次 SET 会先写 RTN_SYSMON_CONFIG 再写 RTN_SYSMON_SNAPSHOT，
    /// 若等待快照时直接丢弃配置帧，后面就再也读不到它（reader 是单向游标）。
    std::optional<nlohmann::json> wait_for_frame(dztrader::FrameType type,
                                                 std::chrono::milliseconds timeout) {
        for (auto it = pending_.begin(); it != pending_.end(); ++it) {
            if (it->first == type) {
                const auto payload = it->second;
                pending_.erase(it);
                return payload;
            }
        }
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            while (const auto* raw = reader_->next_frame()) {
                const shm::FrameView view(raw);
                if (view.type() == type) {
                    return payload_of(view);
                }
                // 只缓存本用例关心的 JSON 帧：通道上还有其它二进制/控制帧，parse 会抛。
                // NOTIFY_UI 必须缓存：失败路径先发通知、后回推配置，等配置时丢弃通知
                // 会让后续等待通知永远超时。
                if (view.type() == dztrader::FRAME_RTN_SYSMON_CONFIG ||
                    view.type() == dztrader::FRAME_RTN_SYSMON_SNAPSHOT ||
                    view.type() == dztrader::FRAME_NOTIFY_UI) {
                    pending_.emplace_back(view.type(), payload_of(view));
                }
            }
            std::this_thread::sleep_for(10ms);
        }
        return std::nullopt;
    }

    /// 等第一帧满足 `predicate` 的快照（条件等待 + 超时即失败）。
    ///
    /// 不匹配的快照直接丢弃：旧状态的快照对「最新状态」的断言没有价值，留着只会让
    /// 后续等待命中过期数据。RTN_SYSMON_CONFIG 仍保留在 `pending_`（后续用例要读）。
    std::optional<nlohmann::json> wait_for_snapshot(
        const std::function<bool(const nlohmann::json&)>& predicate,
        std::chrono::milliseconds timeout) {
        for (auto it = pending_.begin(); it != pending_.end();) {
            if (it->first == dztrader::FRAME_RTN_SYSMON_SNAPSHOT) {
                if (predicate(it->second)) {
                    auto payload = it->second;
                    pending_.erase(it);
                    return payload;
                }
                it = pending_.erase(it);
                continue;
            }
            ++it;
        }
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            while (const auto* raw = reader_->next_frame()) {
                const shm::FrameView view(raw);
                if (view.type() == dztrader::FRAME_RTN_SYSMON_SNAPSHOT) {
                    auto payload = payload_of(view);
                    if (predicate(payload)) {
                        return payload;
                    }
                    continue;
                }
                if (view.type() == dztrader::FRAME_RTN_SYSMON_CONFIG ||
                    view.type() == dztrader::FRAME_NOTIFY_UI) {
                    pending_.emplace_back(view.type(), payload_of(view));
                }
            }
            std::this_thread::sleep_for(10ms);
        }
        return std::nullopt;
    }

    std::filesystem::path history_db() const {
        return home_ / "db" / std::string(sysmonstore::kHistoryFileName);
    }

    /// 条件等待文件出现（不用固定 sleep 当同步手段）。
    static bool wait_for_file(const std::filesystem::path& path,
                              std::chrono::milliseconds timeout) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            if (std::filesystem::exists(path)) {
                return true;
            }
            std::this_thread::sleep_for(10ms);
        }
        return std::filesystem::exists(path);
    }

    std::filesystem::path home_;
    std::optional<std::string> orig_home_;
    std::string reader_name_ = "dzmon_cfg_e2e_reader_" + unique_suffix();
    std::shared_ptr<shm::ChannelMeta> meta_;
    std::unique_ptr<shm::Reader> reader_;
    std::unique_ptr<shm::MultiWriter> writer_;
    boost::asio::io_context io_;
    std::unique_ptr<process_v2::process> child_;
    /// 已读到但本次等待不需要的帧（按到达顺序保留，供后续 wait_for_frame 消费）。
    std::vector<std::pair<dztrader::FrameType, nlohmann::json>> pending_;
};

// 契约 sysmon §3.1.1：一次 patch 覆盖七个段，全部生效；未提及字段保持默认；
// 成功后立即推送的快照已体现新配置（§4 触发 4）。
TEST_F(ConfigE2ETest, SetConfigAppliesAllSectionsAndPushesImmediateSnapshot) {
    start_child();
    const auto startup = wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 15s);
    ASSERT_TRUE(startup.has_value()) << "dzsysmon did not push the startup snapshot";
    pending_.clear();  // 丢弃启动期残留帧（旧值会满足后续断言）

    // disk.devices 的验证设备取自启动快照的真实盘名：不硬编码 `sda`（CI 主机可能只有 nvme），
    // Windows 上 disk_io 可能整体不可用（性能计数器），此时走下面的退化分支。
    std::optional<std::string> filter_device;
    const auto& startup_disk_io = (*startup)["disk_io"];
    if (startup_disk_io.is_array() && !startup_disk_io.empty()) {
        filter_device = startup_disk_io[0]["device"].get<std::string>();
    }
    const auto devices_patch = filter_device.has_value()
                                   ? nlohmann::json::array({*filter_device})
                                   : nlohmann::json::array({"no_such_device_e2e"});

    const auto patch = nlohmann::json{
        {"sampling",
         {{"measure_interval_ms", 500},
          {"record_interval_sec", 2},
          {"phase_offset_sec", 1},
          {"groups", {{"network", false}}}}},
        {"disk", {{"devices", devices_patch}}},
        {"network", {{"hide_virtual", false}}},
        {"history", {{"enabled", false}}},
        {"realtime", {{"push_interval_sec", 2}}},
        {"thresholds", {{"memory_used_pct", 42.0}}},
        // #296 第七段：一次 patch 真的覆盖全部七段（注释与事实一致，不是惰性文案）。
        // 探测时刻取非默认值以证明新值进入生效配置；这里不写 `probe_times: []`，因为该用例
        // 只断言配置回推，探测调度消费者由 #299 接线。
        {"clock",
         {{"probe_times", nlohmann::json::array({"06:15", "22:45"})},
          {"offset_warn_ms", 300},
          {"offset_error_ms", 1200}}},
    };
    ASSERT_TRUE(send_set_config(patch));

    const auto config = wait_for_frame(dztrader::FRAME_RTN_SYSMON_CONFIG, 5s);
    ASSERT_TRUE(config.has_value()) << "SET must roll the effective config back to the client";
    // 七个段的新值全部生效。
    EXPECT_EQ((*config)["sampling"]["measure_interval_ms"], 500);
    EXPECT_EQ((*config)["sampling"]["record_interval_sec"], 2);
    EXPECT_EQ((*config)["sampling"]["phase_offset_sec"], 1);
    EXPECT_EQ((*config)["sampling"]["groups"]["network"], false);
    EXPECT_EQ((*config)["disk"]["devices"], devices_patch);
    EXPECT_EQ((*config)["network"]["hide_virtual"], false);
    EXPECT_EQ((*config)["history"]["enabled"], false);
    EXPECT_EQ((*config)["realtime"]["push_interval_sec"], 2);
    EXPECT_DOUBLE_EQ((*config)["thresholds"]["memory_used_pct"].get<double>(), 42.0);
    EXPECT_EQ((*config)["clock"]["probe_times"], (nlohmann::json::array({"06:15", "22:45"})));
    EXPECT_EQ((*config)["clock"]["offset_warn_ms"], 300);
    EXPECT_EQ((*config)["clock"]["offset_error_ms"], 1200);
    // 未提及字段保持默认（patch 是 merge，不是整体替换）。
    EXPECT_EQ((*config)["sampling"]["groups"]["cpu"], true);
    EXPECT_EQ((*config)["thresholds"]["cpu_sustain_samples"], 10);
    EXPECT_EQ((*config)["history"]["raw_retention_hours"], 24);
    EXPECT_EQ((*config)["thresholds"]["log_repeat_sec"], 600);
    // clock 段未提及的键同样保持默认（不是被整段替换）。
    EXPECT_EQ((*config)["clock"]["probe_timeout_ms"], 1500);
    EXPECT_EQ((*config)["clock"]["bound_alarm_ms"], 200);

    // SET 成功后立即推送的快照必须已体现新配置。推送间隔为 2s（刚从 300s 重排），
    // 因此 1.5s 内到达的快照只能是 §4 触发 4 的立即推送，不是周期推送。
    const auto snapshot = wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 1500ms);
    ASSERT_TRUE(snapshot.has_value())
        << "SET_SYSMON_CONFIG did not trigger an immediate snapshot push (contract sysmon §4 "
           "trigger 4)";
    EXPECT_EQ(platform::SysmonSnapshot::validate(*snapshot), std::nullopt);
    EXPECT_EQ((*snapshot)["sampling"]["measure_interval_ms"], 500);
    // disk.devices 的过滤在快照构造阶段完成：本次立即推送即可体现新范围。
    // 有真实盘时过滤结果必须恰为该盘；无盘可采（Windows 计数器不可用）时域保持不可用，
    // 不得伪造空数组冒充"采集成功"——两条分支都断言，避免条件跳过式空断言。
    const auto& disk_io = (*snapshot)["disk_io"];
    if (filter_device.has_value()) {
        ASSERT_TRUE(disk_io.is_array());
        ASSERT_EQ(disk_io.size(), 1U)
            << "disk.devices filter must keep exactly the requested device";
        EXPECT_EQ(disk_io[0]["device"], *filter_device);
    } else {
        // 无真实盘可采：Windows 计数器不可用 ⇒ null；Linux 采集成功但本机无物理盘 ⇒
        // 空数组 + available=true。两者都是合法形态，不能把"无盘"当成"不可用"。
        EXPECT_TRUE(disk_io.is_null() || (disk_io.is_array() && disk_io.empty()));
    }
}

// 契约 sysmon §3.1.1 第 2 步：推送间隔运行期修改后立即重排，不等旧周期（300s）结束。
TEST_F(ConfigE2ETest, PushIntervalChangeReschedulesTimerImmediately) {
    start_child();
    ASSERT_TRUE(wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 15s).has_value());
    pending_.clear();

    // 启动间隔 300s：SET 之后 5s 内出现的任何快照都只能来自重排/立即推送。
    ASSERT_TRUE(send_set_config({{"realtime", {{"push_interval_sec", 1}}}}));

    const auto immediate = wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 5s);
    ASSERT_TRUE(immediate.has_value())
        << "SET did not trigger an immediate snapshot push (contract sysmon §4 trigger 4)";

    // 第二帧必须是重排后的 1s 周期推送：若定时器仍等旧 300s，这里 5s 内不可能有帧。
    // 上界取 5s 而不是紧贴 1s：CI 负载下定时器抖动空间很大，5s 已足以证明"没有等 300s"。
    const auto periodic = wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 5000ms);
    ASSERT_TRUE(periodic.has_value())
        << "push timer was not rescheduled to the new interval immediately (contract sysmon "
           "§3.1.1 step 2)";
    // 用快照自带的生成时刻判断两帧间隔（而不是测试线程的读取时刻——两帧可能已同时缓冲，
    // 读到的先后顺序不与生成时刻成正比）。新间隔 1s：间隔应在一个周期左右。
    const auto interval_ms =
        (*periodic)["timestamp"].get<int64_t>() - (*immediate)["timestamp"].get<int64_t>();
    EXPECT_GE(interval_ms, 400);
    EXPECT_LE(interval_ms, 5000);
    EXPECT_EQ(platform::SysmonSnapshot::validate(*periodic), std::nullopt);
}

// 契约 sysmon §3.1.1 第 2 步：**计量**间隔同样立即重排（与推送共用 `restart_timers()`）。
// 观测手段：启动计量间隔 60s 时首帧 `last_sample_unix_ms=0`（第一次成功采样要到 60s 后）；
// SET 成 100ms 后若定时器没重排，5s 内不可能有成功样本——有则证明计量定时器已按新间隔重排。
TEST_F(ConfigE2ETest, MeasureIntervalChangeReschedulesTimerImmediately) {
    write_config(/*history_enabled=*/true, /*push_interval_sec=*/1,
                 /*measure_interval_ms=*/60000);
    start_child();
    const auto startup = wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 15s);
    ASSERT_TRUE(startup.has_value());
    EXPECT_EQ((*startup)["sampling"]["last_sample_unix_ms"].get<int64_t>(), 0)
        << "startup measure interval is 60s: the first successful sample must not exist yet";
    pending_.clear();

    ASSERT_TRUE(send_set_config({{"sampling", {{"measure_interval_ms", 100}}}}));
    // SET 会立即推一帧（契约 §4 触发 4）：它本身可能还没等到重排后的第一个 tick。
    const auto immediate = wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 5s);
    ASSERT_TRUE(immediate.has_value());

    const auto ticking = wait_for_snapshot(
        [](const nlohmann::json& payload) {
            return payload["sampling"]["last_sample_unix_ms"].get<int64_t>() > 0;
        },
        5s);
    ASSERT_TRUE(ticking.has_value())
        << "measure timer was not rescheduled to the new interval immediately (contract sysmon "
           "§3.1.1 step 2)";
    EXPECT_EQ(platform::SysmonSnapshot::validate(*ticking), std::nullopt);
}

// 契约 sysmon §3.1.1：组关闭后可用性为 disabled_by_config、数值为 null；
// 实时链路其余部分照常（快照继续按周期到达）。
TEST_F(ConfigE2ETest, DisabledGroupKeepsRealtimeStreamAndReportsDisabledByConfig) {
    start_child();
    ASSERT_TRUE(wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 15s).has_value());
    pending_.clear();

    // 计量 200ms、推送 1s：关闭 memory 组后最多一个推送周期即可在周期快照上看到效果。
    ASSERT_TRUE(send_set_config(
        {{"sampling", {{"measure_interval_ms", 200}, {"groups", {{"memory", false}}}}},
         {"realtime", {{"push_interval_sec", 1}}}}));

    const auto snapshot = wait_for_snapshot(
        [](const nlohmann::json& payload) {
            const auto& metrics = payload.at("availability").at("metrics");
            return metrics.contains("memory") &&
                   metrics.at("memory").value("available", true) == false;
        },
        5s);
    ASSERT_TRUE(snapshot.has_value())
        << "no snapshot reported memory as disabled after SET groups.memory=false";
    const auto& memory_entry = (*snapshot)["availability"]["metrics"]["memory"];
    EXPECT_EQ(memory_entry.value("available", true), false);
    EXPECT_EQ(memory_entry.value("reason", std::string()), "disabled_by_config");
    EXPECT_TRUE((*snapshot)["memory"].is_null());
    EXPECT_EQ(platform::SysmonSnapshot::validate(*snapshot), std::nullopt);

    // 实时链路正常：关闭一类指标后快照仍按周期（1s）继续推送。
    const auto next = wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 2500ms);
    ASSERT_TRUE(next.has_value()) << "realtime snapshot stream stopped after disabling a group";
    EXPECT_EQ(next->at("availability").at("metrics").at("memory").value("available", true), false);
}

// 契约 sysmon §3.1.1 第 5 步：`history.enabled` 运行期切换。
// - false→true：建库（且不写 restart 标记——进程没有重启）；
// - true→false：flush 并关库，实时快照推送不受影响（SET 后立即推送仍会到达）。
TEST_F(ConfigE2ETest, HistoryEnableDisableAtRuntimeKeepsRealtime) {
    // 启动时历史关闭（本用例的起点，见 history_e2e 的启动期用例互补）。
    write_config(/*history_enabled=*/false);
    start_child();
    ASSERT_TRUE(wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 15s).has_value());
    pending_.clear();
    ASSERT_FALSE(std::filesystem::exists(history_db()))
        << "history.enabled=false must not create the history database";

    // ---- 运行期开启：建库、RTN 回推 true，且不得写 restart 标记 ----
    ASSERT_TRUE(
        send_set_config({{"history", {{"enabled", true}}},
                         {"sampling", {{"measure_interval_ms", 200}, {"record_interval_sec", 1}}},
                         {"realtime", {{"push_interval_sec", kLongPushIntervalSec}}}}));
    const auto enabled = wait_for_frame(dztrader::FRAME_RTN_SYSMON_CONFIG, 5s);
    ASSERT_TRUE(enabled.has_value()) << "SET history.enabled=true did not roll back the config";
    EXPECT_EQ((*enabled)["history"]["enabled"], true);
    EXPECT_EQ((*enabled)["sampling"]["record_interval_sec"], 1);
    EXPECT_EQ((*enabled)["sampling"]["measure_interval_ms"], 200);
    // 消费掉本次 SET 的立即快照，保证后续等待不会命中"开启前"的残留帧。
    ASSERT_TRUE(wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 5s).has_value());

    ASSERT_TRUE(wait_for_file(history_db(), 10s))
        << "history.enabled=true at runtime did not create the history database";
    {
        auto opened = sysmonstore::HistoryReader::open(history_db());
        ASSERT_EQ(opened.first, sysmonstore::HistoryAvailability::Ok);
        const auto marks = opened.second->query_marks(0, std::numeric_limits<int64_t>::max(), 100);
        // 运行期开启历史不是进程重启：写 restart 标记会把这段存储伪造成采集中断。
        EXPECT_TRUE(std::none_of(marks.begin(), marks.end(),
                                 [](const sysmonstore::HistoryMark& mark) {
                                     return mark.kind == sysmonstore::kMarkRestart;
                                 }))
            << "runtime history enable must not write a restart mark";
    }

    // ---- 运行期关闭：RTN 回推 false，库文件保留（不删除已有数据），实时推送照常 ----
    ASSERT_TRUE(send_set_config({{"history", {{"enabled", false}}}}));
    const auto disabled = wait_for_frame(dztrader::FRAME_RTN_SYSMON_CONFIG, 5s);
    ASSERT_TRUE(disabled.has_value()) << "SET history.enabled=false did not roll back the config";
    EXPECT_EQ((*disabled)["history"]["enabled"], false);
    // 关闭历史不影响实时链路：SET 成功后仍会立即推送一帧快照（推送间隔是 300s，
    // 因此 5s 内到达只能来自触发 4）。
    const auto snapshot = wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 5s);
    ASSERT_TRUE(snapshot.has_value())
        << "realtime snapshot push stopped after disabling history at runtime";
    EXPECT_EQ(platform::SysmonSnapshot::validate(*snapshot), std::nullopt);
    EXPECT_TRUE(std::filesystem::exists(history_db()))
        << "disabling history must not delete the existing history database";
}

// 契约 sysmon §3.1.1：`sampling.groups.cpu=false` 时**启动首帧**（§4 触发 1，发生在第一个
// 计量 tick 之前）就必须清空 CPU 数值并标 `disabled_by_config`，不得等一个计量间隔。
// 这条覆盖的是「生产者侧」把配置读进测量结果，纯函数测试（手工设 CpuMetrics.disabled）
// 覆盖不到。
TEST_F(ConfigE2ETest, CpuGroupDisabledAtStartupReportsDisabledByConfig) {
    write_config(/*history_enabled=*/true, kLongPushIntervalSec, /*measure_interval_ms=*/1000,
                 /*cpu_enabled=*/false);
    start_child();

    const auto startup = wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 15s);
    ASSERT_TRUE(startup.has_value());
    EXPECT_EQ(platform::SysmonSnapshot::validate(*startup), std::nullopt);
    const auto& metrics = (*startup)["availability"]["metrics"];
    for (const char* key : {"cpu.total", "cpu.cores", "cpu.load_average", "cpu.context_switches"}) {
        ASSERT_TRUE(metrics.contains(key)) << key;
        EXPECT_EQ(metrics[key].value("available", true), false) << key;
        EXPECT_EQ(metrics[key].value("reason", std::string()), "disabled_by_config") << key;
    }
    // 数值清空（不是 0、也不是旧值）；系统信息与逻辑核数不受 cpu 组影响。
    EXPECT_TRUE((*startup)["cpu"]["total"]["usage_ratio"].is_null());
    EXPECT_TRUE((*startup)["cpu"]["cores"].empty());
    EXPECT_TRUE((*startup)["cpu"]["load_average"].is_null());
    EXPECT_TRUE((*startup)["cpu"]["saturated_cores"].empty());
    EXPECT_GT((*startup)["system"]["logical_cores"].get<int>(), 0);
    // 前端据此显示「已在配置中关闭」而不是 0（契约 §2.5 的 disabled_by_config 语义）。

    pending_.clear();
    // 运行期重新开启：计量 200ms / 推送 1s，等一帧可用性恢复的快照（能力标记恢复即可，
    // 首个样本的 usage 仍可为 null 直到下一 tick）。
    ASSERT_TRUE(
        send_set_config({{"sampling", {{"measure_interval_ms", 200}, {"groups", {{"cpu", true}}}}},
                         {"realtime", {{"push_interval_sec", 1}}}}));
    const auto enabled = wait_for_snapshot(
        [](const nlohmann::json& payload) {
            return payload["availability"]["metrics"]["cpu.total"].value("available", false);
        },
        5s);
    ASSERT_TRUE(enabled.has_value()) << "cpu group re-enable did not restore availability";
    EXPECT_EQ(platform::SysmonSnapshot::validate(*enabled), std::nullopt);
    // 注：这里不额外断言「cores 长度 == logical_cores」——快照构造在每核非空时会把
    // logical_cores 覆盖为 cores.size()，该断言恒真、不构成覆盖。生产者侧的「关闭时保留
    // 已知核 index」由代码保证（main.cpp 的 disabled 分支只清数值不清 index），其失效只会在
    // 「重新开启后首个 tick 采集失败」的窗口暴露，e2e 无法确定性构造该失败。

    // 运行期再次关闭：下一次周期快照必须回到 disabled_by_config + 空数值（不是旧值）。
    pending_.clear();
    ASSERT_TRUE(send_set_config({{"sampling", {{"groups", {{"cpu", false}}}}}}));
    const auto reverted = wait_for_snapshot(
        [](const nlohmann::json& payload) {
            return payload["availability"]["metrics"]["cpu.total"].value("available", true) ==
                   false;
        },
        5s);
    ASSERT_TRUE(reverted.has_value()) << "runtime cpu group disable did not take effect";
    EXPECT_EQ((*reverted)["availability"]["metrics"]["cpu.total"].value("reason", std::string()),
              "disabled_by_config");
    EXPECT_TRUE((*reverted)["cpu"]["total"]["usage_ratio"].is_null());
    EXPECT_TRUE((*reverted)["cpu"]["cores"].empty());
    EXPECT_EQ(platform::SysmonSnapshot::validate(*reverted), std::nullopt);
}

// 契约 sysmon §3.1.1 第 5 步：`history.enabled` true→false 时必须先 flush **当前进行中**
// 的记录窗口再关库。记录窗口取 3600s（远长于本用例）：关闭时窗口必然未结算，若实现漏掉
// flush，库里就不会出现任何原始记录（自然结算要等一小时，测试窗口内不可能发生）。
TEST_F(ConfigE2ETest, RuntimeHistoryDisableFlushesOpenWindow) {
    write_config(/*history_enabled=*/false, kLongPushIntervalSec, /*measure_interval_ms=*/200);
    start_child();
    ASSERT_TRUE(wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 15s).has_value());
    pending_.clear();

    ASSERT_TRUE(send_set_config(
        {{"history", {{"enabled", true}}},
         {"sampling", {{"record_interval_sec", 3600}, {"measure_interval_ms", 200}}},
         {"realtime", {{"push_interval_sec", 1}}}}));
    const auto enabled = wait_for_frame(dztrader::FRAME_RTN_SYSMON_CONFIG, 5s);
    ASSERT_TRUE(enabled.has_value());
    EXPECT_EQ((*enabled)["history"]["enabled"], true);
    ASSERT_TRUE(wait_for_file(history_db(), 10s));

    // 等计量 tick 已产出样本（周期快照的 last_sample_unix_ms 非 0）后立刻关闭。
    const auto ticking = wait_for_snapshot(
        [](const nlohmann::json& payload) {
            return payload["sampling"]["last_sample_unix_ms"].get<int64_t>() > 0;
        },
        5s);
    ASSERT_TRUE(ticking.has_value()) << "measure ticks did not produce samples before disable";

    ASSERT_TRUE(send_set_config({{"history", {{"enabled", false}}}}));
    const auto disabled = wait_for_frame(dztrader::FRAME_RTN_SYSMON_CONFIG, 5s);
    ASSERT_TRUE(disabled.has_value());
    EXPECT_EQ((*disabled)["history"]["enabled"], false);

    // flush 证据：条件等待库中出现首个原始桶（关闭时已同步 flush + 关库，数据应立即可读）。
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    bool has_record = false;
    while (std::chrono::steady_clock::now() < deadline) {
        auto opened = sysmonstore::HistoryReader::open(history_db());
        if (opened.first == sysmonstore::HistoryAvailability::Ok &&
            opened.second->latest_bucket_ts(sysmonstore::kLevelRaw).has_value()) {
            has_record = true;
            break;
        }
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_TRUE(has_record)
        << "disabling history at runtime did not flush the in-progress record window";
}

// 契约 sysmon §3.1.1 第 5 步的失败降级：运行期开启历史失败时**不回滚配置**（配置表达意图），
// 按四件套记 ERROR + NOTIFY_UI error+popup，实时链路继续。
// 失败注入：把历史库路径做成目录（跨平台稳定，不依赖文件权限语义）。
TEST_F(ConfigE2ETest, RuntimeHistoryEnableFailureNotifiesAndKeepsRealtime) {
    write_config(/*history_enabled=*/false);
    std::filesystem::create_directories(history_db());
    start_child();
    ASSERT_TRUE(wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 15s).has_value());
    pending_.clear();

    ASSERT_TRUE(send_set_config({{"history", {{"enabled", true}}}}));

    // 配置保持 true（持久化成功 = 意图成立；失败是运行期降级，不伪造回滚）。
    const auto config = wait_for_frame(dztrader::FRAME_RTN_SYSMON_CONFIG, 5s);
    ASSERT_TRUE(config.has_value());
    EXPECT_EQ((*config)["history"]["enabled"], true);

    // 错误通知（四件套之一）：error 级 + **不弹窗**（ADR 0080 决策 2 起 popup 默认 false：
    // 运行期历史降级只需进消息中心，不必打断盯盘）。通知本身仍必发。
    const auto notify = wait_for_frame(dztrader::FRAME_NOTIFY_UI, 5s);
    ASSERT_TRUE(notify.has_value()) << "history open failure must notify the ui";
    EXPECT_EQ(notify->value("source", std::string()), "dzsysmon");
    EXPECT_EQ(notify->value("level", std::string()), "error");
    EXPECT_FALSE(notify->value("popup", true));

    // 实时链路继续：SET 成功后仍立即推送一帧合法快照。
    const auto snapshot = wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 5s);
    ASSERT_TRUE(snapshot.has_value())
        << "realtime snapshot push stopped after a runtime history open failure";
    EXPECT_EQ(platform::SysmonSnapshot::validate(*snapshot), std::nullopt);

    // 失败可重试（契约 sysmon §3.1.1 第 5 步）：去掉注入的阻塞后，下一次 SET（即使
    // `enabled` 没有状态切换）应再次尝试建库并成功，无需先关再开或重启进程。
    std::error_code remove_ec;
    std::filesystem::remove_all(history_db(), remove_ec);
    ASSERT_FALSE(remove_ec) << "failed to remove injected blocking directory";
    pending_.clear();
    ASSERT_TRUE(send_set_config({{"thresholds", {{"memory_used_pct", 91.0}}}}));
    ASSERT_TRUE(wait_for_frame(dztrader::FRAME_RTN_SYSMON_CONFIG, 5s).has_value());
    ASSERT_TRUE(wait_for_file(history_db(), 5s))
        << "a later SET did not retry opening the history database";
    EXPECT_TRUE(std::filesystem::is_regular_file(history_db()))
        << "retry must create the database file, not leave the blocking directory";
}

// ===== #296：clock 配置段的运行期生效 =====

// AC5：`sampling.groups.clock=false` 时 `clock` 域为 `null` 且可用性为 `disabled_by_config`；
// 重新开启后立即回到域内空态（不是 null），两键不再是 disabled_by_config。
// 这条覆盖「生产者侧把配置读进测量结果」——纯函数测试（手工设 ClockMetrics.disabled）
// 覆盖不到配置读取与关闭取或的合并。
TEST_F(ConfigE2ETest, ClockGroupDisableAndReEnableAtRuntime) {
    enable_clock_domain();
    start_child();
    const auto startup = wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 15s);
    ASSERT_TRUE(startup.has_value());
    pending_.clear();

    // 开启态基线：clock 域是「尚未探测」空态（不是 null），两键存在。
    ASSERT_FALSE((*startup)["clock"].is_null())
        << "clock domain must be an in-domain empty state when enabled, not null";
    EXPECT_EQ((*startup)["availability"]["metrics"].at("clock.offset").value("available", true),
              false);
    EXPECT_EQ(
        (*startup)["availability"]["metrics"].at("clock.offset").value("reason", std::string()),
        "no_reference");

    // 关闭 clock 大类（两层入口之一）：计量 200ms / 推送 1s，最多一个推送周期即可见。
    ASSERT_TRUE(send_set_config(
        {{"sampling", {{"measure_interval_ms", 200}, {"groups", {{"clock", false}}}}},
         {"realtime", {{"push_interval_sec", 1}}}}));

    const auto disabled = wait_for_snapshot(
        [](const nlohmann::json& payload) {
            const auto& metrics = payload.at("availability").at("metrics");
            return metrics.contains("clock.offset") &&
                   metrics.at("clock.offset").value("available", true) == false &&
                   metrics.at("clock.offset").value("reason", std::string()) ==
                       "disabled_by_config";
        },
        5s);
    ASSERT_TRUE(disabled.has_value())
        << "no snapshot reported clock.offset as disabled_by_config after groups.clock=false";
    // 域为 null + 两键均为 disabled_by_config（契约 §2.5 / §3.1.1）。
    EXPECT_TRUE((*disabled)["clock"].is_null())
        << "clock domain must be null when the group is disabled";
    for (const char* key : {"clock.offset", "clock.sync_service"}) {
        const auto& entry = (*disabled)["availability"]["metrics"].at(key);
        EXPECT_EQ(entry.value("available", true), false) << key;
        EXPECT_EQ(entry.value("reason", std::string()), "disabled_by_config") << key;
    }
    EXPECT_EQ(platform::SysmonSnapshot::validate(*disabled), std::nullopt);

    // 重新开启：域回到空态、clock.offset 回到 no_reference（不是 disabled_by_config）。
    pending_.clear();
    ASSERT_TRUE(send_set_config({{"sampling", {{"groups", {{"clock", true}}}}}}));
    const auto reenabled = wait_for_snapshot(
        [](const nlohmann::json& payload) { return !payload.at("clock").is_null(); }, 5s);
    ASSERT_TRUE(reenabled.has_value()) << "re-enabling groups.clock did not restore the domain";
    EXPECT_EQ(
        (*reenabled)["availability"]["metrics"].at("clock.offset").value("reason", std::string()),
        "no_reference");
    EXPECT_EQ(platform::SysmonSnapshot::validate(*reenabled), std::nullopt);
}

// AC5（第二层入口）：`clock.enabled=false` 与 `sampling.groups.clock=false` **关闭取或**——
// 任一层关闭即整域关闭；两层都打开才恢复。RTN 各自如实回推持久化值（不做镜像同步）。
TEST_F(ConfigE2ETest, ClockSectionEnabledIsOrOfTwoSwitches) {
    enable_clock_domain();
    start_child();
    ASSERT_TRUE(wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 15s).has_value());
    pending_.clear();

    // 只关 clock 段（groups.clock 仍为 true）→ 域同样为 null。
    ASSERT_TRUE(send_set_config(
        {{"clock", {{"enabled", false}}}, {"realtime", {{"push_interval_sec", 1}}}}));
    const auto section_off = wait_for_frame(dztrader::FRAME_RTN_SYSMON_CONFIG, 5s);
    ASSERT_TRUE(section_off.has_value());
    EXPECT_EQ((*section_off)["clock"]["enabled"], false);
    // 两层入口各自如实回推：groups.clock 仍是 true（没有被镜像同步成 false）。
    EXPECT_EQ((*section_off)["sampling"]["groups"]["clock"], true);

    const auto disabled = wait_for_snapshot(
        [](const nlohmann::json& payload) { return payload.at("clock").is_null(); }, 5s);
    ASSERT_TRUE(disabled.has_value())
        << "clock.enabled=false must null the domain even when groups.clock is true";
    EXPECT_EQ(
        (*disabled)["availability"]["metrics"].at("clock.offset").value("reason", std::string()),
        "disabled_by_config");

    // 只开段（groups.clock 仍为 true）→ 恢复。
    pending_.clear();
    ASSERT_TRUE(send_set_config({{"clock", {{"enabled", true}}}}));
    const auto restored = wait_for_snapshot(
        [](const nlohmann::json& payload) { return !payload.at("clock").is_null(); }, 5s);
    ASSERT_TRUE(restored.has_value());
}

// AC2/AC3（进程级）：非法 `probe_times` 与 `offset_error_ms <= offset_warn_ms` 的 SET
// 必须走四件套——失败**不**触发立即快照，回推的配置是**旧值**（运行期改不动）。
TEST_F(ConfigE2ETest, InvalidClockPatchRejectedAndRolledBack) {
    start_child();
    ASSERT_TRUE(wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 15s).has_value());
    // 丢弃启动期残留帧：启动推送的配置帧也是默认值，会让「回滚」断言被旧帧满足。
    pending_.clear();

    const struct {
        const char* label;
        nlohmann::json patch;
    } rejected[] = {
        {"probe_times 25:00", nlohmann::json{{"clock", {{"probe_times", {"25:00"}}}}}},
        {"probe_times 8:3", nlohmann::json{{"clock", {{"probe_times", {"8:3"}}}}}},
        {"probe_times empty string", nlohmann::json{{"clock", {{"probe_times", {""}}}}}},
        {"offset_error_ms equal to warn",
         nlohmann::json{{"clock", {{"offset_warn_ms", 500}, {"offset_error_ms", 500}}}}},
        {"offset_error_ms below warn",
         nlohmann::json{{"clock", {{"offset_warn_ms", 500}, {"offset_error_ms", 400}}}}},
    };

    for (const auto& item : rejected) {
        ASSERT_TRUE(send_set_config(item.patch)) << item.label;

        // 四件套之一：error 级通知（ADR 0080 决策 2 起 popup 默认 false = 只进消息中心；
        // 非法配置 SET 不是需要打断盯盘的故障），且能归因到本次配置失败。
        //
        // 等待预算取 15s：预算只是**上限**（条件等待命中即早退，正常路径不增加墙钟），
        // 而 CI / 与构建并行的机器上帧推送可能被调度延迟数秒（#335 的 flaky 取证）。
        const auto notify = wait_for_frame(dztrader::FRAME_NOTIFY_UI, 15s);
        ASSERT_TRUE(notify.has_value()) << "rejected SET must notify the ui: " << item.label;
        EXPECT_EQ(notify->value("level", std::string()), "error") << item.label;
        EXPECT_FALSE(notify->value("popup", true)) << item.label;
        // 通知必须能归因到本次配置失败，而不是任意一条 dzsysmon error
        // （否则断言对别的故障也成立）。
        const std::string body = notify->value("message", std::string());
        EXPECT_NE(body.find("监控配置未能生效"), std::string::npos) << item.label;
        // #543 / review-checklist §2.6：正文是纯 prose，不是 `... | error="..."` 那行日志。
        EXPECT_EQ(body.find(" | "), std::string::npos)
            << "config failure body must be prose: " << body;

        // 回推旧值：夹具写入的 `probe_times: []` 与默认阈值原样保留（不是补丁里的非法值，
        // 也不是契约默认时刻）。夹具默认关闭 clock 域（`clock.enabled=false`）——#299 起
        // 启用即启动首探，关闭它是本文件不测探测的用例避免访问网络的方式；探测本身由
        // `clock_e2e_test` 用注入替身覆盖。
        const auto config = wait_for_frame(dztrader::FRAME_RTN_SYSMON_CONFIG, 15s);
        ASSERT_TRUE(config.has_value()) << item.label;
        EXPECT_TRUE((*config)["clock"]["probe_times"].empty()) << item.label;
        EXPECT_EQ((*config)["clock"]["offset_warn_ms"], 100) << item.label;
        EXPECT_EQ((*config)["clock"]["offset_error_ms"], 1000) << item.label;
        // 失败路径不推快照（契约 §4 触发 4 明确「成功后」）。这是**负向**断言，窗口本身
        // 是语义的一部分（只能靠等待观察「什么都没发生」），故保持 2s；若命中则打印载荷，
        // 便于区分「真推了快照」与「无关的迟到快照被误判」（#335 的取证要求）。
        const auto unexpected_snapshot = wait_for_frame(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, 2s);
        EXPECT_FALSE(unexpected_snapshot.has_value())
            << "a rejected SET must not trigger an immediate snapshot push: " << item.label
            << " snapshot="
            << (unexpected_snapshot ? unexpected_snapshot->dump() : std::string("null"));
        pending_.clear();
    }

    // 合法 patch 仍然生效（证明上面的拒绝来自校验，不是整段不可写）。
    ASSERT_TRUE(send_set_config({{"clock", {{"probe_times", {"06:15", "22:45"}}}}}));
    const auto applied = wait_for_frame(dztrader::FRAME_RTN_SYSMON_CONFIG, 15s);
    ASSERT_TRUE(applied.has_value());
    EXPECT_EQ((*applied)["clock"]["probe_times"], (nlohmann::json::array({"06:15", "22:45"})))
        << applied->dump();
}

}  // namespace
}  // namespace dztrader::sysmon
