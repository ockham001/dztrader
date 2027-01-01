/**
 * @file logical_position_test.cpp
 * @brief master 策略逻辑持仓镜像测试 (#1123 / 契约 strategy「策略逻辑持仓镜像与同步」):
 *        事件通道消费 SET_LOGICAL_POSITION、全量回帧 dztrader::FRAME_RTN_LOGICAL_POSITIONS、
 *        策略生命周期（正常退出/崩溃/移除）清空。
 */

#include "frame_test_support.h"
#include "io_context_wait.h"
#include "orphan_guard.h"
#include "process_registry.h"
#include "process_supervisor.h"
#include "shm_manager.h"
#include "test_temp_dir.h"

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/core_struct.h>
#include <dztrader/core/env.h>
#include <dztrader/core/path.h>
#include <dztrader/core/string_util.h>
#include <dztrader/core/this_process.h>
#include <dztrader/platform/frame_codec.h>
#include <dztrader/platform/process.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>

#include <gtest/gtest.h>
#include <boost/asio/io_context.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dztrader::master {
namespace {

ShmGlobalConfig make_default_shm_global() { return {.meta_file_size = 1 * 1024 * 1024}; }

/// 逻辑持仓端到端 fixture：真实 ShmManager + ProcessSupervisor + registry。
/// suite 名刻意用 LogicalPosition：匹配门禁 --test-name '^LogicalPosition'。
/// 与 ProcessSupervisorTest / StrategyRegister 的类内 fixture 同型但不抽共享头：那两处 fixture
/// 内联在各自 .cpp 的匿名命名空间，收敛需同时改既有测试并登记共享头（超出本票最小改动面）；
/// 本文件复用已登记的 frame_test_support.h / io_context_wait.h / test_temp_dir.h
/// （unit-test-standard §5.2/§5.4）。后续再增同类 master 进程 fixture 时应上收共享头。
class LogicalPosition : public ::testing::Test {
protected:
    struct FrameScan {
        std::vector<dztrader::FrameType> types;
        std::vector<nlohmann::json> logical_positions;
    };

    void SetUp() override {
        tmp_dir_ = dztrader::test::unique_temp_dir("dz_logical_position_test");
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

        // 最小 dztraderd.json（page_size_mb=1 降低内存占用）
        cfg_path_ = tmp_dir_ / "dztraderd.json";
        std::ofstream(cfg_path_)
            << R"({"log":{}, "master":{}, "shm":{"meta_file_size":1048576,"event":{"page_size_mb":1,"preload_points":{},"check_interval_min":5,"check_pages":1,"check_bytes":0}}})";
    }

    void TearDown() override {
        if (supervisor_) {
            supervisor_->force_terminate_all();
            (void)dztrader::test::run_io_until(
                ioc_, [this] { return supervisor_->children().empty(); },
                std::chrono::milliseconds(5000));
        }
        orphan_guard_.cleanup();
        // 先释放 SHM 映射，再删除 tmp_dir_（Windows 上先删文件会导致析构崩）。
        if (shm_mgr_) {
            shm_mgr_->release_all();
        }
        supervisor_.reset();
        shm_mgr_.reset();
        if (orig_home_) {
            dztrader::env::set("DZTRADER_HOME", *orig_home_);
        } else {
            dztrader::env::unset("DZTRADER_HOME");
        }
        dztrader::paths::reset_for_test();
        std::filesystem::remove_all(tmp_dir_);
    }

    /// 策略条目：复制/符号链接 test_worker 为以策略 ID 命名的可执行文件。
    /// args 约定（tests/worker.cpp）：{"<name>","1"} 约 1s 后 exit 0；
    /// {"<name>","1","1"} 立即 exit 1；{"<name>","60"} 长驻。
    ProcessEntry make_strategy_entry(const std::string& name,
                                     const std::vector<std::string>& args = {}) {
        ProcessEntry entry;
        entry.name = name;
        entry.category = Category::Strategy;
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
        entry.start_dir = entry.work_dir;
        entry.md_source = "dzmd_ctp";
        entry.restart = default_restart_policy(Category::Strategy);
        entry.restart.enabled = false;  // 测试场景禁用重启
        entry.enabled = true;
        return entry;
    }

    /// 创建 ShmManager → ProcessSupervisor → set_supervisor（载入 store 初始镜像）。
    void create_manager_stack(int single_stop_timeout_sec = 3) {
        orphan_guard_.startup();
        shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
        supervisor_ = std::make_unique<ProcessSupervisor>(ioc_, registry_, *shm_mgr_, orphan_guard_,
                                                          single_stop_timeout_sec);
        shm_mgr_->set_supervisor(supervisor_.get());
    }

    shm::Reader create_reader() {
        return shm::Reader::create(shm::channel_name("dzevent"), dztrader::paths::shm(),
                                   "lp_reader_" + std::to_string(seq_++));
    }

    shm::MultiWriter create_writer() {
        auto meta =
            shm::ChannelMeta::open_only(shm::channel_name("dzevent"), dztrader::paths::shm());
        return shm::MultiWriter::create(std::make_shared<shm::ChannelMeta>(std::move(meta)),
                                        "lp_writer_" + std::to_string(seq_++));
    }

    void drain_events() {
        for (int i = 0; i < 10; ++i) {
            shm_mgr_->drain_event_channel();
        }
    }

    /// 仅写 SET_LOGICAL_POSITION 帧（不驱动 master 消费；用于「消费前建 reader」验证不重播）。
    void write_set_logical_position_frame(shm::MultiWriter& writer,
                                          const std::string& strategy_id,
                                          const std::string& account_id,
                                          const std::string& instrument_id,
                                          dztrader::LargeVolume net_volume) {
        dztrader::LogicalPosition pos{};
        dztrader::copy_string(pos.account_id, account_id.c_str(), true);
        dztrader::copy_string(pos.instrument_id, instrument_id.c_str(), true);
        dztrader::copy_string(pos.strategy_id, strategy_id.c_str(), true);
        pos.net_volume = net_volume;
        EXPECT_TRUE(platform::write_struct(writer, dztrader::FRAME_SET_LOGICAL_POSITION, pos));
    }

    /// 写 SET_LOGICAL_POSITION 帧（含 notify）并驱动 master 消费。
    void write_set_logical_position(shm::MultiWriter& writer,
                                    const std::string& strategy_id,
                                    const std::string& account_id,
                                    const std::string& instrument_id,
                                    dztrader::LargeVolume net_volume) {
        write_set_logical_position_frame(writer, strategy_id, account_id, instrument_id,
                                         net_volume);
        drain_events();
    }

    /// 写短 payload 的 SET_LOGICAL_POSITION 帧（header + 8 字节 < header + struct）。
    void write_short_logical_position_frame(shm::MultiWriter& writer) {
        std::byte* raw = writer.open_frame(dztrader::FRAME_SET_LOGICAL_POSITION, 8);
        EXPECT_NE(raw, nullptr);
        writer.close_frame();
        writer.notify_subscribers();
        drain_events();
    }

    void write_query_full_snapshot(shm::MultiWriter& writer) {
        ASSERT_TRUE(writer.write_ext_frame(dztrader::FRAME_QUERY_FULL_SNAPSHOT, nullptr, 0));
        writer.notify_subscribers();
        drain_events();
    }

    void write_remove(shm::MultiWriter& writer, const std::string& name) {
        platform::ProcessControlReq req{
            .action = platform::ProcessAction::Remove, .target = name, .config = std::nullopt};
        ASSERT_TRUE(platform::write_ext_json(writer, dztrader::FRAME_REQUEST_PROCESS_CONTROL, req));
        drain_events();
    }

    /// 排空 reader 全部帧：收集帧类型序列与所有 dztrader::FRAME_RTN_LOGICAL_POSITIONS JSON 载荷。
    FrameScan scan_frames(shm::Reader& reader) {
        FrameScan scan;
        for (int i = 0; i < 512; ++i) {
            const auto* frame = reader.next_frame();
            if (!frame) {
                break;
            }
            shm::FrameView view(frame);
            scan.types.push_back(view.type());
            if (view.type() != dztrader::FRAME_RTN_LOGICAL_POSITIONS) {
                continue;
            }
            // 写端布局：无 instance_id 的 JSON ext 帧（dztrader::FrameHeader +
            // dztrader::ExtFrameHeader + 8 字节对齐 payload），不是 72B 的
            // dztrader::ExtInstFrameHeader 布局；同时核 master 测试侧帧头分类登记为
            // false（frame_test_support.h）。
            EXPECT_EQ(view.frame_size(),
                      sizeof(dztrader::FrameHeader) + sizeof(dztrader::ExtFrameHeader) +
                          static_cast<uint32_t>((view.ext_payload_size() + 7u) & ~7u));
            EXPECT_FALSE(dztrader::test::frame_has_instance_id(view.type()));
            EXPECT_GT(view.ext_payload_size(), 0u);
            if (view.ext_payload_size() == 0) {
                continue;
            }
            const auto* data = reinterpret_cast<const char*>(view.ext_payload());
            scan.logical_positions.push_back(
                nlohmann::json::parse(data, data + view.ext_payload_size()));
        }
        return scan;
    }

    static std::size_t count_frames(const std::vector<dztrader::FrameType>& types,
                                    dztrader::FrameType type) {
        return static_cast<std::size_t>(std::count(types.begin(), types.end(), type));
    }

    /// 直接调 report_full_snapshot()：断言恰好一条 dztrader::FRAME_RTN_LOGICAL_POSITIONS，返回其
    /// JSON。
    nlohmann::json report_snapshot_positions() {
        auto reader = create_reader();
        shm_mgr_->report_full_snapshot();
        auto scan = scan_frames(reader);
        EXPECT_EQ(scan.logical_positions.size(), 1u)
            << "report_full_snapshot must emit exactly one dztrader::FRAME_RTN_LOGICAL_POSITIONS";
        if (scan.logical_positions.size() != 1u) {
            return nlohmann::json::object();
        }
        return scan.logical_positions.back();
    }

    static nlohmann::json position_entry(const std::string& strategy_id,
                                         const std::string& account_id,
                                         const std::string& instrument_id,
                                         dztrader::LargeVolume net_volume) {
        return nlohmann::json{{"strategy_id", strategy_id},
                              {"account_id", account_id},
                              {"instrument_id", instrument_id},
                              {"net_volume", net_volume}};
    }

    std::filesystem::path tmp_dir_;
    std::filesystem::path cfg_path_;
    std::filesystem::path worker_exe_;
    std::optional<std::string> orig_home_;
    boost::asio::io_context ioc_;
    ProcessRegistry registry_;
    OrphanGuard orphan_guard_;
    std::unique_ptr<ShmManager> shm_mgr_;
    std::unique_ptr<ProcessSupervisor> supervisor_;
    uint32_t seq_ = 0;
};

// 1. 消费 + 镜像 + 排序 + 快照（QUERY 与直调一致）；增量不重播、快照响应无
//    dztrader::FRAME_SET_LOGICAL_POSITION。
TEST_F(LogicalPosition, ConsumesSetFramesMirrorsSortedSnapshotAndDoesNotReplay) {
    create_manager_stack();
    auto writer = create_writer();

    // 增量帧先写入通道（master 尚未消费），再建 reader：若 master 消费时写出任何
    // 重播增量（dztrader::FRAME_SET_LOGICAL_POSITION）或全量帧（dztrader::FRAME_RTN_LOGICAL_POSITIONS），
    // reader 都会看到。
    write_set_logical_position_frame(writer, "stg_b", "ACC1", "rb2601", 5);
    write_set_logical_position_frame(writer, "stg_a", "ACC1", "rb2601", 2);
    write_set_logical_position_frame(writer, "stg_a", "ACC1", "rb2601", 3);  // 同键更新
    write_set_logical_position_frame(writer, "stg_a", "ACC1", "ag2601", 1);
    write_set_logical_position_frame(writer, "stg_a", "ACC2", "rb2601", 4);
    write_set_logical_position_frame(writer, "stg_a", "ACC2", "ag2601", -4);
    write_set_logical_position_frame(writer, "stg_a", "ACC2", "ag2601", 0);  // 0 删除
    write_set_logical_position_frame(writer, "stg_b", "ACC2", "rb2601", 7);

    auto reader = create_reader();
    drain_events();

    // 不重播：消费增量期间 reader 不得出现 dztrader::FRAME_SET_LOGICAL_POSITION 或
    // dztrader::FRAME_RTN_LOGICAL_POSITIONS
    const auto incremental = scan_frames(reader);
    EXPECT_EQ(count_frames(incremental.types, dztrader::FRAME_SET_LOGICAL_POSITION), 0u);
    EXPECT_EQ(count_frames(incremental.types, dztrader::FRAME_RTN_LOGICAL_POSITIONS), 0u);

    const nlohmann::json expected = {
        {"positions", nlohmann::json::array({position_entry("stg_a", "ACC1", "ag2601", 1),
                                             position_entry("stg_a", "ACC1", "rb2601", 3),
                                             position_entry("stg_a", "ACC2", "rb2601", 4),
                                             position_entry("stg_b", "ACC1", "rb2601", 5),
                                             position_entry("stg_b", "ACC2", "rb2601", 7)})}};

    // QUERY_FULL_SNAPSHOT 响应：恰好一条 dztrader::FRAME_RTN_LOGICAL_POSITIONS，
    // 精确等于期望（排序/非零/字段映射），无 dztrader::FRAME_SET_LOGICAL_POSITION
    write_query_full_snapshot(writer);
    const auto snapshot = scan_frames(reader);
    EXPECT_EQ(count_frames(snapshot.types, dztrader::FRAME_SET_LOGICAL_POSITION), 0u);
    ASSERT_EQ(snapshot.logical_positions.size(), 1u);
    EXPECT_EQ(snapshot.logical_positions.back(), expected);

    // 直调 report_full_snapshot() 路径输出一致
    EXPECT_EQ(report_snapshot_positions(), expected);
}

// 2. 空镜像：report_full_snapshot() 恰好一条 dztrader::FRAME_RTN_LOGICAL_POSITIONS 且为
//    {"positions":[]}（JSON ext 无 instance_id）。
TEST_F(LogicalPosition, EmptyMirrorSnapshotEmitsEmptyPositions) {
    create_manager_stack();
    const auto positions = report_snapshot_positions();
    const nlohmann::json empty_positions = {{"positions", nlohmann::json::array()}};
    EXPECT_EQ(positions, empty_positions);
}

// 3. 通配清零（经帧消费）+ 非法/空 strategy_id 忽略 + 短帧不崩且镜像不变。
TEST_F(LogicalPosition, WildcardAndInvalidFramesUpdateMirror) {
    create_manager_stack();
    auto writer = create_writer();

    write_set_logical_position(writer, "stg_a", "ACC1", "rb2601", 2);
    write_set_logical_position(writer, "stg_a", "ACC1", "ag2601", 3);
    write_set_logical_position(writer, "stg_a", "ACC2", "rb2601", 4);
    write_set_logical_position(writer, "stg_a", "ACC2", "ag2601", 5);
    write_set_logical_position(writer, "stg_b", "ACC1", "rb2601", 6);
    write_set_logical_position(writer, "stg_b", "ACC2", "ag2601", 7);

    const nlohmann::json all_entries = {
        {"positions", nlohmann::json::array({position_entry("stg_a", "ACC1", "ag2601", 3),
                                             position_entry("stg_a", "ACC1", "rb2601", 2),
                                             position_entry("stg_a", "ACC2", "ag2601", 5),
                                             position_entry("stg_a", "ACC2", "rb2601", 4),
                                             position_entry("stg_b", "ACC1", "rb2601", 6),
                                             position_entry("stg_b", "ACC2", "ag2601", 7)})}};
    EXPECT_EQ(report_snapshot_positions(), all_entries);

    // 非空账户 + 空合约：清该策略该账户全部；通配帧 net_volume 非 0 被忽略
    write_set_logical_position(writer, "stg_a", "ACC1", "", 123);
    const nlohmann::json without_stg_a_acc1 = {
        {"positions", nlohmann::json::array({position_entry("stg_a", "ACC2", "ag2601", 5),
                                             position_entry("stg_a", "ACC2", "rb2601", 4),
                                             position_entry("stg_b", "ACC1", "rb2601", 6),
                                             position_entry("stg_b", "ACC2", "ag2601", 7)})}};
    EXPECT_EQ(report_snapshot_positions(), without_stg_a_acc1);

    // 空账户：清该策略全部（instrument_id 与 net_volume 忽略）；其它策略保留
    write_set_logical_position(writer, "stg_a", "", "anything", 99);
    const nlohmann::json only_stg_b = {
        {"positions", nlohmann::json::array({position_entry("stg_b", "ACC1", "rb2601", 6),
                                             position_entry("stg_b", "ACC2", "ag2601", 7)})}};
    EXPECT_EQ(report_snapshot_positions(), only_stg_b);

    // 双空清整策略
    write_set_logical_position(writer, "stg_c", "ACC9", "cu2601", 8);
    write_set_logical_position(writer, "stg_c", "", "", 0);
    EXPECT_EQ(report_snapshot_positions(), only_stg_b);

    // 空/非法 strategy_id 忽略、镜像不变
    write_set_logical_position(writer, "", "ACC1", "rb2601", 100);
    write_set_logical_position(writer, "bad/path", "ACC1", "rb2601", 100);
    write_set_logical_position(writer, "stg..a", "ACC1", "rb2601", 100);
    EXPECT_EQ(report_snapshot_positions(), only_stg_b);

    // 短帧（header + 8 字节）不崩且镜像不变
    write_short_logical_position_frame(writer);
    EXPECT_EQ(report_snapshot_positions(), only_stg_b);
}

// 4. 策略正常退出：该策略条目全部清空，其它策略保留。
TEST_F(LogicalPosition, NormalStrategyExitClearsLogicalPositions) {
    registry_.register_strategy(make_strategy_entry("stg_exit", {"stg_exit", "1"}));
    registry_.register_strategy(make_strategy_entry("stg_keep", {"stg_keep", "60"}));
    create_manager_stack();
    shm_mgr_->create_md_channel("dzmd_ctp");
    shm_mgr_->mark_md_channel_ready("dzmd_ctp");

    auto writer = create_writer();
    write_set_logical_position(writer, "stg_exit", "ACC1", "rb2601", 2);
    write_set_logical_position(writer, "stg_keep", "ACC1", "rb2601", 5);

    const nlohmann::json before = {
        {"positions", nlohmann::json::array({position_entry("stg_exit", "ACC1", "rb2601", 2),
                                             position_entry("stg_keep", "ACC1", "rb2601", 5)})}};
    EXPECT_EQ(report_snapshot_positions(), before);

    ASSERT_TRUE(supervisor_->start_process("stg_exit"));
    ASSERT_TRUE(dztrader::test::run_io_until(
        ioc_, [this] { return supervisor_->children().empty(); },
        std::chrono::milliseconds(15000)));

    const nlohmann::json expected = {
        {"positions", nlohmann::json::array({position_entry("stg_keep", "ACC1", "rb2601", 5)})}};
    EXPECT_EQ(report_snapshot_positions(), expected);
}

// 5. 策略崩溃退出：该策略条目全部清空，其它策略保留。
TEST_F(LogicalPosition, CrashStrategyExitClearsLogicalPositions) {
    registry_.register_strategy(make_strategy_entry("stg_crash", {"stg_crash", "1", "1"}));
    registry_.register_strategy(make_strategy_entry("stg_keep", {"stg_keep", "60"}));
    create_manager_stack();
    shm_mgr_->create_md_channel("dzmd_ctp");
    shm_mgr_->mark_md_channel_ready("dzmd_ctp");

    auto writer = create_writer();
    write_set_logical_position(writer, "stg_crash", "ACC1", "rb2601", -2);
    write_set_logical_position(writer, "stg_keep", "ACC2", "ag2601", 9);

    const nlohmann::json before = {
        {"positions", nlohmann::json::array({position_entry("stg_crash", "ACC1", "rb2601", -2),
                                             position_entry("stg_keep", "ACC2", "ag2601", 9)})}};
    EXPECT_EQ(report_snapshot_positions(), before);

    ASSERT_TRUE(supervisor_->start_process("stg_crash"));
    ASSERT_TRUE(dztrader::test::run_io_until(
        ioc_, [this] { return supervisor_->children().empty(); },
        std::chrono::milliseconds(15000)));

    const nlohmann::json expected = {
        {"positions", nlohmann::json::array({position_entry("stg_keep", "ACC2", "ag2601", 9)})}};
    EXPECT_EQ(report_snapshot_positions(), expected);
}

// 6. 策略移除：运行中（超时强制终止触发 on_child_exit remove 路径）与未运行兜底
//    （notify_removed_for_inactive）两条路径均清空该策略条目。
TEST_F(LogicalPosition, RemoveStrategyClearsLogicalPositionsForRunningAndInactive) {
    registry_.register_strategy(make_strategy_entry("stg_rm", {"stg_rm", "60"}));
    registry_.register_strategy(make_strategy_entry("stg_idle", {"stg_idle", "60"}));
    create_manager_stack(/*single_stop_timeout_sec=*/1);
    shm_mgr_->create_md_channel("dzmd_ctp");
    shm_mgr_->mark_md_channel_ready("dzmd_ctp");

    auto writer = create_writer();
    write_set_logical_position(writer, "stg_rm", "ACC1", "rb2601", 2);
    write_set_logical_position(writer, "stg_rm", "ACC2", "ag2601", 3);
    write_set_logical_position(writer, "stg_idle", "ACC1", "rb2601", 4);

    const nlohmann::json before = {
        {"positions", nlohmann::json::array({position_entry("stg_idle", "ACC1", "rb2601", 4),
                                             position_entry("stg_rm", "ACC1", "rb2601", 2),
                                             position_entry("stg_rm", "ACC2", "ag2601", 3)})}};
    EXPECT_EQ(report_snapshot_positions(), before);

    // 运行中策略移除：Remove 帧 → 超时强杀 → on_child_exit remove 路径清空
    ASSERT_TRUE(supervisor_->start_process("stg_rm"));
    write_remove(writer, "stg_rm");
    ASSERT_TRUE(dztrader::test::run_io_until(
        ioc_, [this] { return supervisor_->children().empty(); },
        std::chrono::milliseconds(15000)));

    const nlohmann::json after_running_remove = {
        {"positions", nlohmann::json::array({position_entry("stg_idle", "ACC1", "rb2601", 4)})}};
    EXPECT_EQ(report_snapshot_positions(), after_running_remove);

    // 未运行策略移除：走 notify_removed_for_inactive 兜底路径同样清空
    write_remove(writer, "stg_idle");
    const nlohmann::json empty_positions = {{"positions", nlohmann::json::array()}};
    EXPECT_EQ(report_snapshot_positions(), empty_positions);
}

}  // namespace
}  // namespace dztrader::master
