// 策略注册帧（#1006 / 契约 process）master 侧端到端测试：
// REQUEST_STRATEGY_REGISTER 成功/失败族、帧顺序与持久化、SET_PROCESS_CONFIG 策略业务校验。
#include "frame_test_support.h"
#include "orphan_guard.h"
#include "process_registry.h"
#include "process_supervisor.h"
#include "shm_manager.h"
#include "test_temp_dir.h"

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/core_struct.h>
#include <dztrader/core/env.h>
#include <dztrader/core/path.h>
#include <dztrader/platform/frame_codec.h>
#include <dztrader/platform/process.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_codec.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>

#include <gtest/gtest.h>
#include <boost/asio/io_context.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dztrader::master {
namespace {

ShmGlobalConfig make_default_shm_global() { return {.meta_file_size = 1 * 1024 * 1024}; }

nlohmann::json gateway_section(const std::string& display_name) {
    return nlohmann::json{
        {"args", nlohmann::json::array()},
        {"env", nlohmann::json::object()},
        {"restart", {{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}}},
        {"display_name", display_name},
    };
}

std::string read_file_bytes(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

/// 策略注册端到端 fixture：真实 ShmManager + ProcessSupervisor + registry（不 spawn 子进程）。
/// suite 名刻意用 StrategyRegister（不带 Test 后缀）：匹配门禁 --test-name
/// '^(StrategyRegister|ConfigTest|ProcessConfigStoreTest)\.'。
class StrategyRegister : public ::testing::Test {
protected:
    struct FrameBatch {
        std::vector<dztrader::FrameType> order;
        std::map<dztrader::FrameType, std::vector<nlohmann::json>> frames;
    };

    static void write_file(const std::filesystem::path& path,
                           const std::string& content,
                           bool executable) {
        std::ofstream ofs(path, std::ios::binary);
        ofs << content;
        ofs.close();
#if !defined(_WIN32)
        if (executable) {
            std::filesystem::permissions(path,
                                         std::filesystem::perms::owner_exec |
                                             std::filesystem::perms::group_exec |
                                             std::filesystem::perms::others_exec,
                                         std::filesystem::perm_options::add);
        }
#else
        (void)executable;  // Windows 无 POSIX 可执行位（见 platform/strategy_register.h）
#endif
    }

    void SetUp() override {
        tmp_dir_ = dztrader::test::unique_temp_dir("dz_stg_register_test");
        std::filesystem::remove_all(tmp_dir_);
        std::filesystem::create_directories(tmp_dir_);
        orig_home_ = dztrader::env::get("DZTRADER_HOME");
        dztrader::env::set("DZTRADER_HOME", tmp_dir_.string());
        dztrader::paths::reset_for_test();

        // 入口/解释器文件：可执行 native、只读 native（不可执行）、可读 .py、显式 python
        strategies_dir_ = tmp_dir_ / "strategies";
        bin_dir_ = tmp_dir_ / "bin";
        std::filesystem::create_directories(strategies_dir_);
        std::filesystem::create_directories(bin_dir_);
        write_file(strategies_dir_ / "stg_demo", "#!/bin/sh\n", true);
        write_file(strategies_dir_ / "stg_demo2", "#!/bin/sh\n", true);
        write_file(strategies_dir_ / "Stg_Demo", "#!/bin/sh\n", true);
        for (const char* name : {"stg_life", "stg_cfg", "stg_cfg2", "stg_stop", "stg_fail",
                                 "stg_bad_md", "stg_td_md", "stg_native_py", "stg_bad_path"}) {
            write_file(strategies_dir_ / name, "#!/bin/sh\n", true);
        }
        write_file(strategies_dir_ / "stg_py.py", "print('hi')\n", false);
        write_file(strategies_dir_ / "stg_bad_py.py", "print('hi')\n", false);
        write_file(strategies_dir_ / "stg_bad_py_perm.py", "print('hi')\n", false);
        write_file(strategies_dir_ / "plain_bin", "not executable\n", false);
        write_file(bin_dir_ / "python3", "#!/bin/sh\n", true);
        write_file(bin_dir_ / "python3.12", "#!/bin/sh\n", true);
        write_file(bin_dir_ / "python_noexec", "not executable\n", false);
        // 非普通文件（目录）负例：跨平台「不可执行」（Windows 无 X_OK 位，普通文件即视为可执行）。
        std::filesystem::create_directories(strategies_dir_ / "noexec_exe_dir");
        std::filesystem::create_directories(bin_dir_ / "python_noexec_dir");

        // dztraderd.json：md section 注册 dzmd_ctp / dzmd_ctp2；td section 注册 dztd_ctp
        // （用于验证 md_source 必须是 GatewayMd 类别）
        cfg_path_ = tmp_dir_ / "dztraderd.json";
        nlohmann::json initial = {
            {"log", nlohmann::json::object()},
            {"master", nlohmann::json::object()},
            {"shm",
             {{"meta_file_size", 1048576},
              {"event",
               {{"page_size_mb", 1},
                {"preload_points", nlohmann::json::object()},
                {"check_interval_min", 5},
                {"check_pages", 1},
                {"check_bytes", 0}}}}},
            {"md",
             {{"dzmd_ctp", gateway_section("CTP行情")},
              {"dzmd_ctp2", gateway_section("CTP行情2")}}},
            {"td", {{"dztd_ctp", gateway_section("CTP交易")}}},
        };
        std::ofstream(cfg_path_) << initial.dump(2);
        registry_.load(cfg_path_);
        shm_mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
        supervisor_ =
            std::make_unique<ProcessSupervisor>(ioc_, registry_, *shm_mgr_, orphan_guard_);
        shm_mgr_->set_supervisor(supervisor_.get());
    }

    void TearDown() override {
        if (supervisor_) {
            supervisor_->force_terminate_all();
        }
        shm_mgr_.reset();
        supervisor_.reset();
        if (orig_home_) {
            dztrader::env::set("DZTRADER_HOME", *orig_home_);
        } else {
            dztrader::env::unset("DZTRADER_HOME");
        }
        dztrader::paths::reset_for_test();
        std::filesystem::remove_all(tmp_dir_);
    }

    shm::Reader create_reader() {
        return shm::Reader::create(shm::channel_name("dzevent"), dztrader::paths::shm(),
                                   "stg_reg_reader_" + std::to_string(seq_++));
    }

    shm::MultiWriter create_writer() {
        auto meta =
            shm::ChannelMeta::open_only(shm::channel_name("dzevent"), dztrader::paths::shm());
        return shm::MultiWriter::create(std::make_shared<shm::ChannelMeta>(std::move(meta)),
                                        "stg_reg_writer_" + std::to_string(seq_++));
    }

    FrameBatch drain_all(shm::Reader& reader) {
        FrameBatch batch;
        for (int i = 0; i < 128; ++i) {
            const auto* frame = reader.next_frame();
            if (!frame) {
                break;
            }
            shm::FrameView view(frame);
            // 跳过本测试自己注入的请求帧（reader 与请求 writer 同通道可见回环帧）
            if (view.type() == dztrader::FRAME_REQUEST_STRATEGY_REGISTER ||
                view.type() == dztrader::FRAME_SET_PROCESS_CONFIG ||
                view.type() == dztrader::FRAME_REQUEST_PROCESS_CONTROL) {
                continue;
            }
            batch.order.push_back(view.type());
            const bool has_inst = dztrader::test::frame_has_instance_id(view.type());
            const auto* data = reinterpret_cast<const char*>(has_inst ? view.ext_inst_payload()
                                                                      : view.ext_payload());
            const auto size = has_inst ? view.ext_inst_payload_size() : view.ext_payload_size();
            if (size == 0) {
                batch.frames[view.type()].emplace_back();
                continue;
            }
            batch.frames[view.type()].push_back(nlohmann::json::parse(data, data + size));
        }
        return batch;
    }

    void drain_events() {
        for (int i = 0; i < 10; ++i) {
            shm_mgr_->drain_event_channel();
        }
    }

    FrameBatch send_register_json(const nlohmann::json& payload) {
        auto reader = create_reader();
        auto writer = create_writer();
        EXPECT_TRUE(
            platform::write_ext_json(writer, dztrader::FRAME_REQUEST_STRATEGY_REGISTER, payload));
        drain_events();
        return drain_all(reader);
    }

    FrameBatch send_register_raw(const std::string& raw) {
        auto reader = create_reader();
        auto writer = create_writer();
        EXPECT_TRUE(writer.write_ext_frame(dztrader::FRAME_REQUEST_STRATEGY_REGISTER,
                                           reinterpret_cast<const std::byte*>(raw.data()),
                                           static_cast<uint32_t>(raw.size())));
        writer.notify_subscribers();
        drain_events();
        return drain_all(reader);
    }

    FrameBatch send_set_process_config(const std::string& target, const nlohmann::json& patch) {
        auto reader = create_reader();
        auto writer = create_writer();
        platform::SetProcessConfigReq req{.target = target, .config = patch};
        EXPECT_TRUE(platform::write_ext_json(writer, dztrader::FRAME_SET_PROCESS_CONFIG, req));
        drain_events();
        return drain_all(reader);
    }

    FrameBatch send_process_control(platform::ProcessAction action,
                                    const std::string& target,
                                    std::optional<nlohmann::json> config = std::nullopt) {
        auto reader = create_reader();
        auto writer = create_writer();
        platform::ProcessControlReq req{
            .action = action, .target = target, .config = std::move(config)};
        EXPECT_TRUE(platform::write_ext_json(writer, dztrader::FRAME_REQUEST_PROCESS_CONTROL, req));
        drain_events();
        return drain_all(reader);
    }

    nlohmann::json read_config_json() const {
        std::ifstream ifs(cfg_path_);
        nlohmann::json j;
        ifs >> j;
        return j;
    }

    nlohmann::json native_registration(const std::string& name, int64_t request_id) const {
        return nlohmann::json{
            {"request_id", request_id},
            {"strategy",
             {{"exe", (strategies_dir_ / name).string()},
              {"md_source", "dzmd_ctp"},
              {"config_path", (strategies_dir_ / (name + ".d") / "config.json").string()},
              {"readme_path", (strategies_dir_ / (name + ".d") / "README.md").string()},
              {"logs_dir", (strategies_dir_ / (name + ".d") / "logs").string()}}},
        };
    }

    nlohmann::json python_registration(const std::string& name, int64_t request_id) const {
        return nlohmann::json{
            {"request_id", request_id},
            {"strategy",
             {{"exe", (strategies_dir_ / (name + ".py")).string()},
              {"python", (bin_dir_ / "python3").string()},
              {"md_source", "dzmd_ctp"},
              {"args", nlohmann::json::array({"--x"})},
              {"env", {{"K", "V"}}},
              {"restart", {{"enabled", true}, {"max_attempts", 2}, {"backoff_sec", 3}}}}},
        };
    }

    /// 注册成功并排空其配置/状态/结果帧（供 SET 用例准备策略条目）。
    void register_python_strategy(const std::string& name, int64_t request_id) {
        const auto batch = send_register_json(python_registration(name, request_id));
        auto it = batch.frames.find(dztrader::FRAME_RTN_STRATEGY_REGISTER);
        ASSERT_NE(it, batch.frames.end());
        ASSERT_EQ(it->second.back().value("ok", false), true);
    }

    /// 失败族公共断言：仅回一条 RTN_STRATEGY_REGISTER ok=false + code；无配置/状态帧；
    /// dztraderd.json 字节不变；registry/store 无新条目（strategy_name 非空时检查）。
    void expect_register_failure(const nlohmann::json& payload,
                                 const std::string& expected_code,
                                 const std::string& strategy_name = "") {
        const std::string file_before = read_file_bytes(cfg_path_);
        const size_t registry_before = supervisor_->registry_entries().size();
        const auto batch = send_register_json(payload);
        ASSERT_EQ(batch.frames.size(), 1u)
            << "failure must reply exactly one frame, got order=" << batch.order.size();
        const auto it = batch.frames.find(dztrader::FRAME_RTN_STRATEGY_REGISTER);
        ASSERT_NE(it, batch.frames.end());
        ASSERT_EQ(it->second.size(), 1u);
        const auto& resp = it->second.back();
        EXPECT_EQ(resp.value("request_id", static_cast<int64_t>(0)),
                  payload.value("request_id", static_cast<int64_t>(0)));
        EXPECT_EQ(resp.value("ok", true), false);
        EXPECT_EQ(resp.value("code", std::string()), expected_code);
        ASSERT_TRUE(resp.contains("error"));
        ASSERT_TRUE(resp["error"].is_string());
        EXPECT_FALSE(resp["error"].get<std::string>().empty());
        EXPECT_EQ(batch.frames.find(dztrader::FRAME_RTN_PROCESS_CONFIG), batch.frames.end());
        EXPECT_EQ(batch.frames.find(dztrader::FRAME_RTN_PROCESS_STATUS), batch.frames.end());
        EXPECT_EQ(read_file_bytes(cfg_path_), file_before);
        EXPECT_EQ(supervisor_->registry_entries().size(), registry_before);
        if (!strategy_name.empty()) {
            EXPECT_EQ(supervisor_->find_registry_entry(strategy_name), nullptr);
            EXPECT_EQ(shm_mgr_->process_config_store().find(strategy_name), nullptr);
            EXPECT_EQ(supervisor_->find_child(strategy_name), nullptr);
        }
    }

    std::filesystem::path tmp_dir_;
    std::filesystem::path cfg_path_;
    std::filesystem::path strategies_dir_;
    std::filesystem::path bin_dir_;
    std::optional<std::string> orig_home_;
    boost::asio::io_context ioc_;
    ProcessRegistry registry_;
    OrphanGuard orphan_guard_;
    std::unique_ptr<ProcessSupervisor> supervisor_;
    std::unique_ptr<ShmManager> shm_mgr_;
    uint32_t seq_ = 0;
};

// 成功注册：全量帧顺序、默认补齐、registry/store/磁盘、不启动进程
TEST_F(StrategyRegister, RegistersNativeStrategyWithDefaultsAndOrderedFrames) {
    const auto payload = native_registration("stg_demo", 42);
    const auto batch = send_register_json(payload);
    ASSERT_EQ(batch.order,
              (std::vector<dztrader::FrameType>{dztrader::FRAME_RTN_PROCESS_CONFIG,
                                                dztrader::FRAME_RTN_PROCESS_STATUS,
                                                dztrader::FRAME_RTN_STRATEGY_REGISTER}));

    const std::string exe_str = (strategies_dir_ / "stg_demo").string();
    const std::string work_dir_str = strategies_dir_.string();
    const std::string config_path_str = (strategies_dir_ / "stg_demo.d" / "config.json").string();
    const std::string readme_path_str = (strategies_dir_ / "stg_demo.d" / "README.md").string();
    const std::string logs_dir_str = (strategies_dir_ / "stg_demo.d" / "logs").string();
    const nlohmann::json default_restart = {
        {"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}};

    // 帧 1: RTN_PROCESS_CONFIG 全量含新条目，字段补齐/可选字段正确、无 display_name/name
    const auto cit = batch.frames.find(dztrader::FRAME_RTN_PROCESS_CONFIG);
    ASSERT_NE(cit, batch.frames.end());
    const auto& map = cit->second.back();
    ASSERT_TRUE(map.contains("stg_demo"));
    const auto& cfg = map["stg_demo"];
    EXPECT_EQ(cfg["category"], "strategy");
    EXPECT_EQ(cfg["exe"], exe_str);
    EXPECT_EQ(cfg["kind"], "native");
    EXPECT_EQ(cfg["work_dir"], work_dir_str);
    EXPECT_EQ(cfg["md_source"], "dzmd_ctp");
    EXPECT_EQ(cfg["enabled"], false);
    EXPECT_EQ(cfg["args"], nlohmann::json::array());
    EXPECT_EQ(cfg["env"], nlohmann::json::object());
    EXPECT_EQ(cfg["restart"], default_restart);
    EXPECT_EQ(cfg["config_path"], config_path_str);
    EXPECT_EQ(cfg["readme_path"], readme_path_str);
    EXPECT_EQ(cfg["logs_dir"], logs_dir_str);
    EXPECT_FALSE(cfg.contains("display_name"));
    EXPECT_FALSE(cfg.contains("name"));
    EXPECT_FALSE(cfg.contains("python"));
    // 既有 md/td 条目仍在全量 map 中
    EXPECT_TRUE(map.contains("dzmd_ctp"));
    EXPECT_TRUE(map.contains("dzmd_ctp2"));
    EXPECT_TRUE(map.contains("dztd_ctp"));

    // 帧 2: RTN_PROCESS_STATUS（Stopped/pid=0/无 event/display_name 空）
    const auto sit = batch.frames.find(dztrader::FRAME_RTN_PROCESS_STATUS);
    ASSERT_NE(sit, batch.frames.end());
    const auto& status = sit->second.back();
    EXPECT_EQ(status["name"], "stg_demo");
    EXPECT_EQ(status["state"], "Stopped");
    EXPECT_EQ(status["pid"], 0);
    EXPECT_FALSE(status.contains("event"));
    EXPECT_TRUE(!status.contains("display_name") || status["display_name"] == "") << status.dump();
    EXPECT_TRUE(!status.contains("message") || status["message"] == "");

    // 帧 3: RTN_STRATEGY_REGISTER 成功，ok=true 不得带 code/error
    const auto rit = batch.frames.find(dztrader::FRAME_RTN_STRATEGY_REGISTER);
    ASSERT_NE(rit, batch.frames.end());
    const auto& resp = rit->second.back();
    EXPECT_EQ(resp["request_id"], 42);
    EXPECT_EQ(resp["ok"], true);
    EXPECT_FALSE(resp.contains("code"));
    EXPECT_FALSE(resp.contains("error"));
    EXPECT_FALSE(resp.contains("name"));
    EXPECT_FALSE(resp.contains("kind"));

    // registry 条目
    const auto* reg = supervisor_->find_registry_entry("stg_demo");
    ASSERT_NE(reg, nullptr);
    EXPECT_TRUE(reg->category == Category::Strategy);
    EXPECT_EQ(reg->exe, std::filesystem::path(exe_str));
    EXPECT_EQ(reg->kind, "native");
    EXPECT_EQ(reg->work_dir, std::filesystem::path(work_dir_str));
    EXPECT_EQ(reg->start_dir, std::filesystem::path(work_dir_str));
    EXPECT_EQ(reg->md_source, "dzmd_ctp");
    EXPECT_FALSE(reg->enabled);
    EXPECT_TRUE(reg->args.empty());
    EXPECT_TRUE(reg->env.empty());
    EXPECT_FALSE(reg->restart.enabled);
    EXPECT_EQ(reg->restart.max_attempts, 0);
    EXPECT_EQ(reg->restart.backoff_sec, 5);
    EXPECT_EQ(reg->config_path, config_path_str);
    EXPECT_EQ(reg->readme_path, readme_path_str);
    EXPECT_EQ(reg->logs_dir, logs_dir_str);
    EXPECT_TRUE(reg->python.empty());
    EXPECT_TRUE(reg->display_name.empty());

    // store 镜像条目
    const auto* mirror = shm_mgr_->process_config_store().find("stg_demo");
    ASSERT_NE(mirror, nullptr);
    EXPECT_EQ(mirror->dump(), cfg.dump());
    EXPECT_EQ(shm_mgr_->display_name_of("stg_demo"), "");

    // dztraderd.json strategy 数组条目：全量字段、无 display_name、无 start_dir
    const auto disk = read_config_json();
    ASSERT_TRUE(disk.contains("strategy") && disk["strategy"].is_array());
    bool found = false;
    for (const auto& item : disk["strategy"]) {
        if (item.value("exe", std::string()) != exe_str) {
            continue;
        }
        found = true;
        EXPECT_EQ(item.value("category", std::string()), "strategy");
        EXPECT_EQ(item.value("exe", std::string()), exe_str);
        EXPECT_EQ(item.value("work_dir", std::string()), work_dir_str);
        EXPECT_EQ(item.value("md_source", std::string()), "dzmd_ctp");
        EXPECT_EQ(item.value("enabled", true), false);
        EXPECT_EQ(item.at("args"), nlohmann::json::array());
        EXPECT_EQ(item.at("env"), nlohmann::json::object());
        EXPECT_EQ(item.at("restart"), default_restart);
        EXPECT_EQ(item.value("config_path", std::string()), config_path_str);
        EXPECT_EQ(item.value("readme_path", std::string()), readme_path_str);
        EXPECT_EQ(item.value("logs_dir", std::string()), logs_dir_str);
        EXPECT_FALSE(item.contains("display_name"));
        EXPECT_FALSE(item.contains("start_dir"));
        EXPECT_FALSE(item.contains("name"));
        EXPECT_FALSE(item.contains("kind"));
    }
    EXPECT_TRUE(found) << "strategy entry missing from strategy section";
    // 不得误写 md/td 段
    EXPECT_FALSE(disk["md"].contains("stg_demo"));
    EXPECT_FALSE(disk["td"].contains("stg_demo"));
    // 注册成功不启动进程
    EXPECT_EQ(supervisor_->find_child("stg_demo"), nullptr);
}

// 成功注册（python 策略）：kind=python、显式 python 与 args/env/restart 持久化
TEST_F(StrategyRegister, RegistersPythonStrategyWithExplicitInterpreter) {
    const auto batch = send_register_json(python_registration("stg_py", 43));
    ASSERT_EQ(batch.order,
              (std::vector<dztrader::FrameType>{dztrader::FRAME_RTN_PROCESS_CONFIG,
                                                dztrader::FRAME_RTN_PROCESS_STATUS,
                                                dztrader::FRAME_RTN_STRATEGY_REGISTER}));
    const auto cit = batch.frames.find(dztrader::FRAME_RTN_PROCESS_CONFIG);
    ASSERT_NE(cit, batch.frames.end());
    const auto& cfg = cit->second.back().at("stg_py");
    EXPECT_EQ(cfg["kind"], "python");
    EXPECT_EQ(cfg["python"], (bin_dir_ / "python3").string());
    EXPECT_EQ(cfg["args"], nlohmann::json::array({"--x"}));
    EXPECT_EQ(cfg["env"], nlohmann::json::object({{"K", "V"}}));
    EXPECT_EQ(cfg["restart"],
              nlohmann::json({{"enabled", true}, {"max_attempts", 2}, {"backoff_sec", 3}}));
    EXPECT_EQ(cfg["enabled"], false);
    EXPECT_EQ(cfg["work_dir"], strategies_dir_.string());
    EXPECT_FALSE(cfg.contains("display_name"));
    const auto rit = batch.frames.find(dztrader::FRAME_RTN_STRATEGY_REGISTER);
    ASSERT_NE(rit, batch.frames.end());
    EXPECT_EQ(rit->second.back()["ok"], true);
    EXPECT_EQ(rit->second.back()["request_id"], 43);

    const auto* reg = supervisor_->find_registry_entry("stg_py");
    ASSERT_NE(reg, nullptr);
    EXPECT_EQ(reg->kind, "python");
    EXPECT_EQ(reg->python, (bin_dir_ / "python3").string());
    EXPECT_EQ(reg->md_source, "dzmd_ctp");
    EXPECT_EQ(reg->args, (std::vector<std::string>({"--x"})));
    EXPECT_EQ(reg->env.at("K"), "V");
    EXPECT_TRUE(reg->restart.enabled);
    EXPECT_EQ(reg->restart.max_attempts, 2);
    EXPECT_EQ(reg->restart.backoff_sec, 3);
    ASSERT_NE(shm_mgr_->process_config_store().find("stg_py"), nullptr);

    const auto disk = read_config_json();
    ASSERT_TRUE(disk.contains("strategy") && disk["strategy"].is_array());
    bool found = false;
    for (const auto& item : disk["strategy"]) {
        if (item.value("exe", std::string()) != (strategies_dir_ / "stg_py.py").string()) {
            continue;
        }
        found = true;
        EXPECT_EQ(item.value("python", std::string()), (bin_dir_ / "python3").string());
        EXPECT_FALSE(item.contains("name"));
        EXPECT_FALSE(item.contains("kind"));
    }
    EXPECT_TRUE(found);
}

// 重名：已存在同名策略 -> strategy_exists；配置/镜像/文件不变
TEST_F(StrategyRegister, DuplicateNameRejectedAsStrategyExists) {
    register_python_strategy("stg_py", 50);
    const std::string file_before = read_file_bytes(cfg_path_);
    const size_t registry_before = supervisor_->registry_entries().size();
    const nlohmann::json payload = python_registration("stg_py", 51);
    const auto batch = send_register_json(payload);
    ASSERT_EQ(batch.frames.size(), 1u);
    const auto it = batch.frames.find(dztrader::FRAME_RTN_STRATEGY_REGISTER);
    ASSERT_NE(it, batch.frames.end());
    const auto& resp = it->second.back();
    EXPECT_EQ(resp["request_id"], 51);
    EXPECT_EQ(resp["ok"], false);
    EXPECT_EQ(resp["code"], "strategy_exists");
    EXPECT_TRUE(resp.contains("error") && resp["error"].is_string());
    EXPECT_EQ(batch.frames.find(dztrader::FRAME_RTN_PROCESS_CONFIG), batch.frames.end());
    EXPECT_EQ(batch.frames.find(dztrader::FRAME_RTN_PROCESS_STATUS), batch.frames.end());
    EXPECT_EQ(read_file_bytes(cfg_path_), file_before);
    EXPECT_EQ(supervisor_->registry_entries().size(), registry_before);
    // 原条目保持不变
    const auto* reg = supervisor_->find_registry_entry("stg_py");
    ASSERT_NE(reg, nullptr);
    EXPECT_EQ(reg->python, (bin_dir_ / "python3").string());
    const auto disk = read_config_json();
    ASSERT_TRUE(disk.contains("strategy") && disk["strategy"].is_array());
    EXPECT_EQ(disk["strategy"].size(), 1u);
}

// 忽略 ASCII 大小写重名 -> strategy_exists（先注册 Stg_Demo，再请求 stg_demo）；无副作用
TEST_F(StrategyRegister, DuplicateNameCaseInsensitiveRejectedAsStrategyExists) {
    const auto first = send_register_json(native_registration("Stg_Demo", 52));
    const auto fit = first.frames.find(dztrader::FRAME_RTN_STRATEGY_REGISTER);
    ASSERT_NE(fit, first.frames.end());
    EXPECT_EQ(fit->second.back()["ok"], true);
    ASSERT_NE(supervisor_->find_registry_entry("Stg_Demo"), nullptr);
    const std::string file_before = read_file_bytes(cfg_path_);
    const size_t registry_before = supervisor_->registry_entries().size();

    const auto second = send_register_json(native_registration("stg_demo", 53));
    ASSERT_EQ(second.frames.size(), 1u);
    const auto it = second.frames.find(dztrader::FRAME_RTN_STRATEGY_REGISTER);
    ASSERT_NE(it, second.frames.end());
    const auto& resp = it->second.back();
    EXPECT_EQ(resp["request_id"], 53);
    EXPECT_EQ(resp["ok"], false);
    EXPECT_EQ(resp["code"], "strategy_exists");
    EXPECT_EQ(second.frames.find(dztrader::FRAME_RTN_PROCESS_CONFIG), second.frames.end());
    EXPECT_EQ(second.frames.find(dztrader::FRAME_RTN_PROCESS_STATUS), second.frames.end());
    EXPECT_EQ(read_file_bytes(cfg_path_), file_before);
    EXPECT_EQ(supervisor_->registry_entries().size(), registry_before);
    EXPECT_EQ(supervisor_->find_registry_entry("stg_demo"), nullptr);
    EXPECT_EQ(shm_mgr_->process_config_store().find("stg_demo"), nullptr);
    const auto disk = read_config_json();
    ASSERT_TRUE(disk.contains("strategy") && disk["strategy"].is_array());
    EXPECT_EQ(disk["strategy"].size(), 1u);
}

// 非法派生策略 ID -> invalid_strategy_id（exe 文件名派生）
TEST_F(StrategyRegister, InvalidStrategyIdRejected) {
    int64_t request_id = 60;
    for (const std::filesystem::path& bad_exe :
         {strategies_dir_ / "con", strategies_dir_ / "a..b", strategies_dir_ / ".exe",
          strategies_dir_ / std::string(64, 'a'), strategies_dir_ / "DZMD_foo"}) {
        auto payload = native_registration("stg_demo", request_id++);
        payload["strategy"]["exe"] = bad_exe.string();
        expect_register_failure(payload, "invalid_strategy_id");
    }
}

// 缺字段 / 禁用字段 / strategy 非对象 -> invalid_strategy_entry
TEST_F(StrategyRegister, InvalidStrategyEntryRejected) {
    // 缺 exe / md_source
    {
        auto payload = native_registration("stg_missing", 71);
        payload["strategy"].erase("exe");
        expect_register_failure(payload, "invalid_strategy_entry", "stg_missing");
    }
    {
        auto payload = native_registration("stg_missing", 72);
        payload["strategy"].erase("md_source");
        expect_register_failure(payload, "invalid_strategy_entry", "stg_missing");
    }
    // 携带 name / kind / category / enabled / display_name
    for (const char* field : {"name", "kind", "category", "enabled", "display_name"}) {
        auto payload = native_registration("stg_prohibited", 73);
        if (std::string(field) == "name") {
            payload["strategy"][field] = "stg_prohibited";
        } else if (std::string(field) == "kind") {
            payload["strategy"][field] = "native";
        } else if (std::string(field) == "category") {
            payload["strategy"][field] = "strategy";
        } else if (std::string(field) == "enabled") {
            payload["strategy"][field] = true;
        } else {
            payload["strategy"][field] = "显示名";
        }
        expect_register_failure(payload, "invalid_strategy_entry", "stg_prohibited");
    }
    // strategy 非对象 / 缺失
    expect_register_failure(nlohmann::json{{"request_id", 74}, {"strategy", "not-an-object"}},
                            "invalid_strategy_entry");
    expect_register_failure(nlohmann::json{{"request_id", 75}}, "invalid_strategy_entry");
}

// 入口不存在 / 不可执行 -> entry_not_executable
TEST_F(StrategyRegister, EntryNotExecutableRejected) {
    {
        // 入口文件不存在（derived ID = stg_missing_exe）
        auto payload = native_registration("stg_missing_exe", 80);
        expect_register_failure(payload, "entry_not_executable", "stg_missing_exe");
    }
    {
        auto payload = native_registration("stg_noexec", 81);
        payload["strategy"]["exe"] = (strategies_dir_ / "noexec_exe_dir").string();
        expect_register_failure(payload, "entry_not_executable", "noexec_exe_dir");
    }
#if !defined(_WIN32)
    {
        auto payload = native_registration("stg_noexec_perm", 811);
        payload["strategy"]["exe"] = (strategies_dir_ / "plain_bin").string();
        expect_register_failure(payload, "entry_not_executable", "plain_bin");
    }
#endif
    {
        // .py 入口不可读（不存在路径）→ entry_not_executable
        auto payload = python_registration("stg_bad_py", 82);
        payload["strategy"].erase("python");
        payload["strategy"]["exe"] = (strategies_dir_ / "does_not_exist.py").string();
        expect_register_failure(payload, "entry_not_executable", "does_not_exist");
    }
}

// md_source 未注册 / 非 GatewayMd 类别 -> md_source_not_registered
TEST_F(StrategyRegister, MdSourceNotRegisteredRejected) {
    {
        auto payload = native_registration("stg_bad_md", 90);
        payload["strategy"]["md_source"] = "dzmd_unknown";
        expect_register_failure(payload, "md_source_not_registered", "stg_bad_md");
    }
    {
        // td 进程已注册但不是行情源（category != GatewayMd）
        auto payload = native_registration("stg_td_md", 91);
        payload["strategy"]["md_source"] = "dztd_ctp";
        expect_register_failure(payload, "md_source_not_registered", "stg_td_md");
    }
}

// 显式 python 不存在/不可执行 -> python_not_executable
TEST_F(StrategyRegister, PythonNotExecutableRejected) {
    {
        auto payload = python_registration("stg_bad_py", 100);
        payload["strategy"]["python"] = (bin_dir_ / "python_missing").string();
        expect_register_failure(payload, "python_not_executable", "stg_bad_py");
    }
    {
        auto payload = python_registration("stg_bad_py", 101);
        payload["strategy"]["python"] = (bin_dir_ / "python_noexec_dir").string();
        expect_register_failure(payload, "python_not_executable", "stg_bad_py");
    }
#if !defined(_WIN32)
    {
        auto payload = python_registration("stg_bad_py_perm", 103);
        payload["strategy"]["python"] = (bin_dir_ / "python_noexec").string();
        expect_register_failure(payload, "python_not_executable", "stg_bad_py_perm");
    }
#endif
    {
        // 显式 python 仅 kind=python 可出现
        auto payload = native_registration("stg_native_py", 102);
        payload["strategy"]["python"] = (bin_dir_ / "python3").string();
        expect_register_failure(payload, "invalid_strategy_entry", "stg_native_py");
    }
}

// 可选路径只要求非空字符串（ADR 0102）：指向入口文件/系统配置/系统配置目录的路径均接受并持久化
TEST_F(StrategyRegister, OptionalPathsAcceptedWithoutContentValidation) {
    const std::string entry_path = (strategies_dir_ / "stg_bad_path").string();
    const std::string sys_config = (dztrader::paths::configs() / "dztraderd.json").string();
    const std::string sys_config_dir = (dztrader::paths::configs() / "sub").string();
    auto payload = native_registration("stg_bad_path", 110);
    payload["strategy"]["config_path"] = entry_path;
    payload["strategy"]["readme_path"] = sys_config;
    payload["strategy"]["logs_dir"] = sys_config_dir;
    payload["strategy"]["work_dir"] = "..";
    const auto batch = send_register_json(payload);
    const auto it = batch.frames.find(dztrader::FRAME_RTN_STRATEGY_REGISTER);
    ASSERT_NE(it, batch.frames.end());
    EXPECT_EQ(it->second.back().value("ok", false), true);
    const auto* reg = supervisor_->find_registry_entry("stg_bad_path");
    ASSERT_NE(reg, nullptr);
    EXPECT_EQ(reg->work_dir, std::filesystem::path(".."));
    EXPECT_EQ(reg->config_path, entry_path);
    EXPECT_EQ(reg->readme_path, sys_config);
    EXPECT_EQ(reg->logs_dir, sys_config_dir);

    bool found = false;
    const auto disk = read_config_json();
    ASSERT_TRUE(disk.contains("strategy") && disk["strategy"].is_array());
    for (const auto& item : disk["strategy"]) {
        if (item.value("exe", std::string()) != entry_path) {
            continue;
        }
        found = true;
        EXPECT_EQ(item.value("work_dir", std::string()), "..");
        EXPECT_EQ(item.value("config_path", std::string()), entry_path);
        EXPECT_EQ(item.value("readme_path", std::string()), sys_config);
        EXPECT_EQ(item.value("logs_dir", std::string()), sys_config_dir);
    }
    EXPECT_TRUE(found) << "strategy entry missing from strategy section";

    // 可选路径仍须非空字符串：空串仍触发 invalid_strategy_entry。
    for (const char* field : {"config_path", "readme_path", "logs_dir"}) {
        auto empty = native_registration("stg_fail", 111);
        empty["strategy"][field] = "";
        expect_register_failure(empty, "invalid_strategy_entry", "stg_fail");
    }
}

// 信封非法（非法 JSON/非对象/request_id 缺失或非正整数）：不崩、不推帧、无副作用
TEST_F(StrategyRegister, MalformedEnvelopeRejectedWithoutFrame) {
    const std::string file_before = read_file_bytes(cfg_path_);
    const size_t registry_before = supervisor_->registry_entries().size();
    const std::vector<std::string> raw_cases = {
        "{not json",
        "[]",
        "null",
        R"({"strategy":{"exe":"/x/stg_demo","md_source":"dzmd_ctp"}})",
        R"({"request_id":0,"strategy":{"exe":"/x/stg_demo","md_source":"dzmd_ctp"}})",
        R"({"request_id":-1,"strategy":{"exe":"/x/stg_demo","md_source":"dzmd_ctp"}})",
        R"({"request_id":"42","strategy":{"exe":"/x/stg_demo","md_source":"dzmd_ctp"}})",
        R"({"request_id":true,"strategy":{"exe":"/x/stg_demo","md_source":"dzmd_ctp"}})",
        R"({"request_id":1.5,"strategy":{"exe":"/x/stg_demo","md_source":"dzmd_ctp"}})",
    };
    for (const auto& raw : raw_cases) {
        const auto batch = send_register_raw(raw);
        EXPECT_TRUE(batch.frames.empty()) << "raw payload must not push a frame: " << raw;
    }
    EXPECT_EQ(read_file_bytes(cfg_path_), file_before);
    EXPECT_EQ(supervisor_->registry_entries().size(), registry_before);
    EXPECT_EQ(supervisor_->find_registry_entry("stg_demo"), nullptr);
    EXPECT_EQ(shm_mgr_->process_config_store().find("stg_demo"), nullptr);
}

// 持久化失败：回 config_persist_failed；registry 回滚、store/文件不变、无配置/状态帧
TEST_F(StrategyRegister, PersistFailureRollsBackAndRepliesConfigPersistFailed) {
    // 让原子写的临时路径 dztraderd.json.tmp 成为目录，触发 write 失败
    const auto blocker = std::filesystem::path(cfg_path_.string() + ".tmp");
    std::filesystem::create_directories(blocker);
    const std::string file_before = read_file_bytes(cfg_path_);
    const size_t registry_before = supervisor_->registry_entries().size();

    const auto batch = send_register_json(native_registration("stg_fail", 130));
    ASSERT_EQ(batch.frames.size(), 1u) << "persist failure must only reply result frame";
    const auto it = batch.frames.find(dztrader::FRAME_RTN_STRATEGY_REGISTER);
    ASSERT_NE(it, batch.frames.end());
    const auto& resp = it->second.back();
    EXPECT_EQ(resp["request_id"], 130);
    EXPECT_EQ(resp["ok"], false);
    EXPECT_EQ(resp["code"], "config_persist_failed");
    EXPECT_TRUE(resp.contains("error") && resp["error"].is_string());
    EXPECT_EQ(read_file_bytes(cfg_path_), file_before);
    EXPECT_EQ(supervisor_->registry_entries().size(), registry_before);
    EXPECT_EQ(supervisor_->find_registry_entry("stg_fail"), nullptr);  // registry 已回滚
    EXPECT_EQ(shm_mgr_->process_config_store().find("stg_fail"), nullptr);
    EXPECT_EQ(supervisor_->find_child("stg_fail"), nullptr);

    // 移除阻塞后重试成功，证明回滚无残留 ghost 条目
    std::filesystem::remove_all(blocker);
    const auto retry = send_register_json(native_registration("stg_fail", 131));
    const auto rit = retry.frames.find(dztrader::FRAME_RTN_STRATEGY_REGISTER);
    ASSERT_NE(rit, retry.frames.end());
    EXPECT_EQ(rit->second.back()["ok"], true);
    ASSERT_NE(supervisor_->find_registry_entry("stg_fail"), nullptr);
}

// SET_PROCESS_CONFIG 策略业务校验失败：回旧 RTN_PROCESS_CONFIG + NOTIFY_UI（四件套），
// 镜像/持久化/状态均不变
TEST_F(StrategyRegister, SetProcessConfigRejectsInvalidStrategyBusinessFields) {
    register_python_strategy("stg_py", 140);
    const auto* mirror_before_opt = shm_mgr_->process_config_store().find("stg_py");
    ASSERT_NE(mirror_before_opt, nullptr);
    const std::string mirror_before = mirror_before_opt->dump();
    const std::string file_before = read_file_bytes(cfg_path_);
    const auto* reg_before = supervisor_->find_registry_entry("stg_py");
    ASSERT_NE(reg_before, nullptr);
    const std::string md_before = reg_before->md_source;
    const std::string py_before = reg_before->python;

    const std::vector<nlohmann::json> bad_patches = {
        nlohmann::json{{"md_source", "dzmd_unknown"}},
        nlohmann::json{{"python", (bin_dir_ / "python_noexec_dir").string()}},
    };
    for (const auto& patch : bad_patches) {
        const auto batch = send_set_process_config("stg_py", patch);
        EXPECT_EQ(batch.frames.find(dztrader::FRAME_RTN_PROCESS_STATUS), batch.frames.end())
            << patch.dump();
        const auto cit = batch.frames.find(dztrader::FRAME_RTN_PROCESS_CONFIG);
        ASSERT_NE(cit, batch.frames.end()) << patch.dump();
        ASSERT_TRUE(cit->second.back().contains("stg_py")) << patch.dump();
        EXPECT_EQ(cit->second.back()["stg_py"].dump(), mirror_before) << patch.dump();
        const auto nit = batch.frames.find(dztrader::FRAME_NOTIFY_UI);
        ASSERT_NE(nit, batch.frames.end()) << patch.dump();
        EXPECT_EQ(nit->second.back()["level"], "error") << patch.dump();
        const std::string message = nit->second.back().value("message", std::string());
        EXPECT_FALSE(message.empty());
        EXPECT_EQ(message.find(" | "), std::string::npos);
        // 镜像/文件/registry/子进程状态均不变
        const auto* mirror_after = shm_mgr_->process_config_store().find("stg_py");
        ASSERT_NE(mirror_after, nullptr);
        EXPECT_EQ(mirror_after->dump(), mirror_before) << patch.dump();
        EXPECT_EQ(read_file_bytes(cfg_path_), file_before) << patch.dump();
        const auto* reg_after = supervisor_->find_registry_entry("stg_py");
        ASSERT_NE(reg_after, nullptr);
        EXPECT_EQ(reg_after->md_source, md_before);
        EXPECT_EQ(reg_after->python, py_before);
        EXPECT_FALSE(reg_after->enabled);
        EXPECT_EQ(supervisor_->find_child("stg_py"), nullptr);
    }
}

// SET_PROCESS_CONFIG 合法修改策略字段：args/md_source/python/config_path 生效并持久化
TEST_F(StrategyRegister, SetProcessConfigPersistsLegalStrategyPatch) {
    register_python_strategy("stg_py", 150);
    const std::string new_config_path = (strategies_dir_ / "stg_py.d" / "config.json").string();
    const nlohmann::json patch = {
        {"args", nlohmann::json::array({"--fast", "--verbose"})},
        {"md_source", "dzmd_ctp2"},
        {"python", (bin_dir_ / "python3.12").string()},
        {"config_path", new_config_path},
    };
    const auto batch = send_set_process_config("stg_py", patch);
    EXPECT_EQ(batch.frames.find(dztrader::FRAME_RTN_PROCESS_STATUS), batch.frames.end());
    EXPECT_EQ(batch.frames.find(dztrader::FRAME_NOTIFY_UI), batch.frames.end());
    const auto cit = batch.frames.find(dztrader::FRAME_RTN_PROCESS_CONFIG);
    ASSERT_NE(cit, batch.frames.end());
    const auto& full = cit->second.back().at("stg_py");
    EXPECT_EQ(full["args"], nlohmann::json::array({"--fast", "--verbose"}));
    EXPECT_EQ(full["md_source"], "dzmd_ctp2");
    EXPECT_EQ(full["python"], (bin_dir_ / "python3.12").string());
    EXPECT_EQ(full["config_path"], new_config_path);
    // 身份字段与 enabled 不变
    EXPECT_EQ(full["category"], "strategy");
    EXPECT_EQ(full["exe"], (strategies_dir_ / "stg_py.py").string());
    EXPECT_EQ(full["kind"], "python");
    EXPECT_EQ(full["enabled"], false);
    EXPECT_FALSE(full.contains("display_name"));

    const auto* mirror = shm_mgr_->process_config_store().find("stg_py");
    ASSERT_NE(mirror, nullptr);
    EXPECT_EQ(mirror->dump(), full.dump());
    const auto* reg = supervisor_->find_registry_entry("stg_py");
    ASSERT_NE(reg, nullptr);
    EXPECT_EQ(reg->args, (std::vector<std::string>({"--fast", "--verbose"})));
    EXPECT_EQ(reg->md_source, "dzmd_ctp2");
    EXPECT_EQ(reg->python, (bin_dir_ / "python3.12").string());
    EXPECT_EQ(reg->config_path, new_config_path);
    EXPECT_FALSE(reg->enabled);
    EXPECT_EQ(supervisor_->find_child("stg_py"), nullptr);

    const auto disk = read_config_json();
    ASSERT_TRUE(disk.contains("strategy") && disk["strategy"].is_array());
    bool found = false;
    for (const auto& item : disk["strategy"]) {
        if (item.value("exe", std::string()) != (strategies_dir_ / "stg_py.py").string()) {
            continue;
        }
        found = true;
        EXPECT_EQ(item.at("args"), nlohmann::json::array({"--fast", "--verbose"}));
        EXPECT_EQ(item.value("md_source", std::string()), "dzmd_ctp2");
        EXPECT_EQ(item.value("python", std::string()), (bin_dir_ / "python3.12").string());
        EXPECT_EQ(item.value("config_path", std::string()), new_config_path);
        EXPECT_EQ(item.value("enabled", true), false);
        EXPECT_FALSE(item.contains("display_name"));
        EXPECT_FALSE(item.contains("name"));
        EXPECT_FALSE(item.contains("kind"));
    }
    EXPECT_TRUE(found);
}

// SET_PROCESS_CONFIG 路径字段只要求非空（ADR 0102）：任意路径内容被接受并持久化
TEST_F(StrategyRegister, SetProcessConfigAllowsArbitraryPathContent) {
    register_python_strategy("stg_py", 151);
    const std::string entry_path = (strategies_dir_ / "stg_py.py").string();
    const std::string sys_config = (dztrader::paths::configs() / "webui.json").string();
    const std::string sys_config_dir = (dztrader::paths::configs() / "sub").string();
    const nlohmann::json patch = {
        {"work_dir", ".."},
        {"config_path", entry_path},
        {"readme_path", sys_config},
        {"logs_dir", sys_config_dir},
    };
    const auto batch = send_set_process_config("stg_py", patch);
    EXPECT_EQ(batch.frames.find(dztrader::FRAME_RTN_PROCESS_STATUS), batch.frames.end());
    EXPECT_EQ(batch.frames.find(dztrader::FRAME_NOTIFY_UI), batch.frames.end());
    const auto cit = batch.frames.find(dztrader::FRAME_RTN_PROCESS_CONFIG);
    ASSERT_NE(cit, batch.frames.end());
    const auto& full = cit->second.back().at("stg_py");
    EXPECT_EQ(full["work_dir"], "..");
    EXPECT_EQ(full["config_path"], entry_path);
    EXPECT_EQ(full["readme_path"], sys_config);
    EXPECT_EQ(full["logs_dir"], sys_config_dir);
    const auto* reg = supervisor_->find_registry_entry("stg_py");
    ASSERT_NE(reg, nullptr);
    EXPECT_EQ(reg->work_dir, std::filesystem::path(".."));
    EXPECT_EQ(reg->config_path, entry_path);
    EXPECT_EQ(reg->readme_path, sys_config);
    EXPECT_EQ(reg->logs_dir, sys_config_dir);
    EXPECT_EQ(supervisor_->find_child("stg_py"), nullptr);

    const auto disk = read_config_json();
    ASSERT_TRUE(disk.contains("strategy") && disk["strategy"].is_array());
    bool found = false;
    for (const auto& item : disk["strategy"]) {
        if (item.value("exe", std::string()) != entry_path) {
            continue;
        }
        found = true;
        EXPECT_EQ(item.value("work_dir", std::string()), "..");
        EXPECT_EQ(item.value("config_path", std::string()), entry_path);
        EXPECT_EQ(item.value("readme_path", std::string()), sys_config);
        EXPECT_EQ(item.value("logs_dir", std::string()), sys_config_dir);
    }
    EXPECT_TRUE(found);
}

// 策略 Start/Stop 期望运行态持久化与帧顺序：
// 注册后 enabled=false；Start（md 未就绪 -> pending）[:,CONFIG, STATUS(Starting+StartSucceeded)]；
// 已 enabled=true 再 Start 仍推 CONFIG + 状态帧；Stop -> CONFIG(enabled=false) +
// Stopped+StopSucceeded， pending 清空；随后 md ready 不再 spawn、不再推 Running。
TEST_F(StrategyRegister, StrategyStartStopPersistsEnabledAndClearsPending) {
    const auto reg_batch = send_register_json(native_registration("stg_life", 200));
    ASSERT_EQ(reg_batch.frames.at(dztrader::FRAME_RTN_STRATEGY_REGISTER).back()["ok"], true);
    const auto initial_disk = read_config_json();
    ASSERT_TRUE(initial_disk.contains("strategy") && initial_disk["strategy"].is_array());
    bool initial_found = false;
    for (const auto& item : initial_disk["strategy"]) {
        if (item.value("exe", std::string()) == (strategies_dir_ / "stg_life").string()) {
            initial_found = true;
            EXPECT_EQ(item.value("enabled", true), false);
            EXPECT_FALSE(item.contains("name"));
            EXPECT_FALSE(item.contains("kind"));
        }
    }
    EXPECT_TRUE(initial_found);
    ASSERT_NE(supervisor_->find_registry_entry("stg_life"), nullptr);
    EXPECT_FALSE(supervisor_->find_registry_entry("stg_life")->enabled);
    const auto* initial_mirror = shm_mgr_->process_config_store().find("stg_life");
    ASSERT_NE(initial_mirror, nullptr);
    EXPECT_EQ((*initial_mirror)["enabled"], false);

    // Start（md 未就绪 -> pending）：帧序 [CONFIG, STATUS]，config enabled=true，
    // status Starting+StartSucceeded
    auto start_batch = send_process_control(platform::ProcessAction::Start, "stg_life");
    ASSERT_EQ(start_batch.order,
              (std::vector<dztrader::FrameType>{dztrader::FRAME_RTN_PROCESS_CONFIG,
                                                dztrader::FRAME_RTN_PROCESS_STATUS}));
    const auto& start_cfg = start_batch.frames.at(dztrader::FRAME_RTN_PROCESS_CONFIG).back();
    ASSERT_TRUE(start_cfg.contains("stg_life"));
    EXPECT_EQ(start_cfg["stg_life"]["enabled"], true);
    const auto& start_st = start_batch.frames.at(dztrader::FRAME_RTN_PROCESS_STATUS).back();
    EXPECT_EQ(start_st["name"], "stg_life");
    EXPECT_EQ(start_st["state"], "Starting");
    EXPECT_EQ(start_st["event"], "StartSucceeded");
    EXPECT_FALSE(start_st.contains("restart_pending"));
    EXPECT_EQ(supervisor_->find_child("stg_life"), nullptr);
    std::string pending_msg;
    EXPECT_TRUE(supervisor_->is_pending_strategy("stg_life", pending_msg));
    EXPECT_NE(pending_msg.find("dzmd_ctp"), std::string::npos);

    auto disk_after_start = read_config_json();
    bool disk_enabled = false;
    for (const auto& item : disk_after_start["strategy"]) {
        if (item.value("exe", std::string()) == (strategies_dir_ / "stg_life").string()) {
            disk_enabled = item.value("enabled", false);
        }
    }
    EXPECT_TRUE(disk_enabled);
    ASSERT_NE(supervisor_->find_registry_entry("stg_life"), nullptr);
    EXPECT_TRUE(supervisor_->find_registry_entry("stg_life")->enabled);
    const auto* mirror_after_start = shm_mgr_->process_config_store().find("stg_life");
    ASSERT_NE(mirror_after_start, nullptr);
    EXPECT_EQ((*mirror_after_start)["enabled"], true);

    // 已 enabled=true 再 Start：仍按受理推 CONFIG + 状态帧（Starting+StartSucceeded）
    auto again_batch = send_process_control(platform::ProcessAction::Start, "stg_life");
    ASSERT_EQ(again_batch.order,
              (std::vector<dztrader::FrameType>{dztrader::FRAME_RTN_PROCESS_CONFIG,
                                                dztrader::FRAME_RTN_PROCESS_STATUS}));
    EXPECT_EQ(
        again_batch.frames.at(dztrader::FRAME_RTN_PROCESS_CONFIG).back()["stg_life"]["enabled"],
        true);
    const auto& again_st = again_batch.frames.at(dztrader::FRAME_RTN_PROCESS_STATUS).back();
    EXPECT_EQ(again_st["state"], "Starting");
    EXPECT_EQ(again_st["event"], "StartSucceeded");

    // Stop pending：CONFIG(enabled=false) + STATUS(Stopped+StopSucceeded)，pending 清空
    auto stop_batch = send_process_control(platform::ProcessAction::Stop, "stg_life");
    ASSERT_EQ(stop_batch.order,
              (std::vector<dztrader::FrameType>{dztrader::FRAME_RTN_PROCESS_CONFIG,
                                                dztrader::FRAME_RTN_PROCESS_STATUS}));
    EXPECT_EQ(
        stop_batch.frames.at(dztrader::FRAME_RTN_PROCESS_CONFIG).back()["stg_life"]["enabled"],
        false);
    const auto& stop_st = stop_batch.frames.at(dztrader::FRAME_RTN_PROCESS_STATUS).back();
    EXPECT_EQ(stop_st["name"], "stg_life");
    EXPECT_EQ(stop_st["state"], "Stopped");
    EXPECT_EQ(stop_st["event"], "StopSucceeded");
    EXPECT_FALSE(stop_st.contains("restart_pending"));
    EXPECT_FALSE(supervisor_->is_pending_strategy("stg_life", pending_msg));
    EXPECT_EQ(supervisor_->find_child("stg_life"), nullptr);
    auto disk_after_stop = read_config_json();
    bool disk_disabled = false;
    for (const auto& item : disk_after_stop["strategy"]) {
        if (item.value("exe", std::string()) == (strategies_dir_ / "stg_life").string()) {
            disk_disabled = !item.value("enabled", true);
        }
    }
    EXPECT_TRUE(disk_disabled);
    EXPECT_FALSE(supervisor_->find_registry_entry("stg_life")->enabled);
    const auto* mirror_after_stop = shm_mgr_->process_config_store().find("stg_life");
    ASSERT_NE(mirror_after_stop, nullptr);
    EXPECT_EQ((*mirror_after_stop)["enabled"], false);

    // 随后触发 md ready（NOTIFY_MD_STARTED）：pending 已清，不再 spawn、不再推 Running
    auto ready_reader = create_reader();
    auto ready_writer = create_writer();
    shm_mgr_->create_md_channel("dzmd_ctp");
    platform::write_ext_inst_raw(ready_writer, dztrader::FRAME_NOTIFY_MD_STARTED, "dzmd_ctp");
    ready_writer.notify_subscribers();
    drain_events();
    auto ready_batch = drain_all(ready_reader);
    EXPECT_EQ(ready_batch.frames.find(dztrader::FRAME_RTN_PROCESS_STATUS),
              ready_batch.frames.end());
    EXPECT_EQ(supervisor_->find_child("stg_life"), nullptr);
}

// Start 携带非法 config：配置与 enabled=true 一起失败（旧 CONFIG + StartFailed，不启动）
TEST_F(StrategyRegister, StrategyStartInvalidConfigKeepsEnabledAndRepliesOldConfig) {
    const auto reg_batch = send_register_json(native_registration("stg_cfg", 210));
    ASSERT_EQ(reg_batch.frames.at(dztrader::FRAME_RTN_STRATEGY_REGISTER).back()["ok"], true);
    const std::string file_before = read_file_bytes(cfg_path_);
    const auto* mirror_before_opt = shm_mgr_->process_config_store().find("stg_cfg");
    ASSERT_NE(mirror_before_opt, nullptr);
    const std::string mirror_before = mirror_before_opt->dump();

    const std::vector<nlohmann::json> bad_patches = {
        nlohmann::json{{"restart", nullptr}},
        nlohmann::json{{"md_source", "dzmd_unknown"}},
        nlohmann::json{{"enabled", true}},
    };
    for (const auto& patch : bad_patches) {
        const auto batch = send_process_control(platform::ProcessAction::Start, "stg_cfg", patch);
        const auto cit = batch.frames.find(dztrader::FRAME_RTN_PROCESS_CONFIG);
        ASSERT_NE(cit, batch.frames.end()) << patch.dump();
        ASSERT_TRUE(cit->second.back().contains("stg_cfg"));
        EXPECT_EQ(cit->second.back()["stg_cfg"].dump(), mirror_before) << patch.dump();
        EXPECT_EQ(cit->second.back()["stg_cfg"]["enabled"], false) << patch.dump();
        const auto sit = batch.frames.find(dztrader::FRAME_RTN_PROCESS_STATUS);
        ASSERT_NE(sit, batch.frames.end()) << patch.dump();
        const auto& st = sit->second.back();
        EXPECT_EQ(st["name"], "stg_cfg") << patch.dump();
        EXPECT_EQ(st["state"], "Crashed") << patch.dump();
        EXPECT_EQ(st["event"], "StartFailed") << patch.dump();
        ASSERT_NE(batch.frames.find(dztrader::FRAME_NOTIFY_UI), batch.frames.end()) << patch.dump();
        // 帧序：CONFIG 先于 STATUS
        const auto cfg_pos =
            std::find(batch.order.begin(), batch.order.end(), dztrader::FRAME_RTN_PROCESS_CONFIG);
        const auto st_pos =
            std::find(batch.order.begin(), batch.order.end(), dztrader::FRAME_RTN_PROCESS_STATUS);
        ASSERT_NE(cfg_pos, batch.order.end());
        ASSERT_NE(st_pos, batch.order.end());
        EXPECT_LT(cfg_pos, st_pos) << patch.dump();
        // enabled 不变、磁盘/镜像/registry 不变、未启动
        EXPECT_EQ(read_file_bytes(cfg_path_), file_before) << patch.dump();
        ASSERT_NE(supervisor_->find_registry_entry("stg_cfg"), nullptr);
        EXPECT_FALSE(supervisor_->find_registry_entry("stg_cfg")->enabled) << patch.dump();
        const auto* mirror_after = shm_mgr_->process_config_store().find("stg_cfg");
        ASSERT_NE(mirror_after, nullptr);
        EXPECT_EQ(mirror_after->dump(), mirror_before) << patch.dump();
        EXPECT_EQ(supervisor_->find_child("stg_cfg"), nullptr) << patch.dump();
        std::string msg;
        EXPECT_FALSE(supervisor_->is_pending_strategy("stg_cfg", msg)) << patch.dump();
    }
}

// Start 携带合法 config：配置与 enabled=true 一起生效（CONFIG 含 patch 后全量 + enabled=true）
TEST_F(StrategyRegister, StrategyStartWithConfigAppliesConfigAndEnabledTogether) {
    const auto reg_batch = send_register_json(native_registration("stg_cfg2", 220));
    ASSERT_EQ(reg_batch.frames.at(dztrader::FRAME_RTN_STRATEGY_REGISTER).back()["ok"], true);
    const auto batch = send_process_control(
        platform::ProcessAction::Start, "stg_cfg2",
        nlohmann::json{{"args", nlohmann::json::array({"--fast", "--verbose"})}});
    ASSERT_EQ(batch.order, (std::vector<dztrader::FrameType>{dztrader::FRAME_RTN_PROCESS_CONFIG,
                                                             dztrader::FRAME_RTN_PROCESS_STATUS}));
    const auto& full = batch.frames.at(dztrader::FRAME_RTN_PROCESS_CONFIG).back().at("stg_cfg2");
    EXPECT_EQ(full["args"], nlohmann::json::array({"--fast", "--verbose"}));
    EXPECT_EQ(full["enabled"], true);
    EXPECT_EQ(full["category"], "strategy");
    EXPECT_EQ(full["md_source"], "dzmd_ctp");
    const auto& st = batch.frames.at(dztrader::FRAME_RTN_PROCESS_STATUS).back();
    EXPECT_EQ(st["state"], "Starting");
    EXPECT_EQ(st["event"], "StartSucceeded");
    const auto* reg = supervisor_->find_registry_entry("stg_cfg2");
    ASSERT_NE(reg, nullptr);
    EXPECT_TRUE(reg->enabled);
    EXPECT_EQ(reg->args, (std::vector<std::string>({"--fast", "--verbose"})));
    auto disk = read_config_json();
    ASSERT_TRUE(disk.contains("strategy") && disk["strategy"].is_array());
    bool found = false;
    for (const auto& item : disk["strategy"]) {
        if (item.value("exe", std::string()) != (strategies_dir_ / "stg_cfg2").string()) {
            continue;
        }
        found = true;
        EXPECT_EQ(item["args"], nlohmann::json::array({"--fast", "--verbose"}));
        EXPECT_EQ(item.value("enabled", false), true);
        EXPECT_FALSE(item.contains("name"));
        EXPECT_FALSE(item.contains("kind"));
    }
    EXPECT_TRUE(found);

    // 清理：Stop 清 pending
    const auto stop = send_process_control(platform::ProcessAction::Stop, "stg_cfg2");
    ASSERT_EQ(stop.order, (std::vector<dztrader::FrameType>{dztrader::FRAME_RTN_PROCESS_CONFIG,
                                                            dztrader::FRAME_RTN_PROCESS_STATUS}));
    EXPECT_EQ(stop.frames.at(dztrader::FRAME_RTN_PROCESS_CONFIG).back()["stg_cfg2"]["enabled"],
              false);
}

// Stop 目标不存在 -> StopFailed（不改 enabled、不推 CONFIG）；
// Stop 持久化失败 -> 旧 CONFIG + StopFailed，enabled/pending/磁盘不变
TEST_F(StrategyRegister, StrategyStopFailureKeepsEnabledAndRepliesFailed) {
    const auto reg_batch = send_register_json(native_registration("stg_stop", 230));
    ASSERT_EQ(reg_batch.frames.at(dztrader::FRAME_RTN_STRATEGY_REGISTER).back()["ok"], true);

    // 未注册目标 Stop：StopFailed + NOTIFY_UI，无 CONFIG 帧
    {
        const auto batch = send_process_control(platform::ProcessAction::Stop, "no_such_stg");
        EXPECT_EQ(batch.frames.find(dztrader::FRAME_RTN_PROCESS_CONFIG), batch.frames.end());
        const auto sit = batch.frames.find(dztrader::FRAME_RTN_PROCESS_STATUS);
        ASSERT_NE(sit, batch.frames.end());
        const auto& st = sit->second.back();
        EXPECT_EQ(st["name"], "no_such_stg");
        EXPECT_EQ(st["event"], "StopFailed");
        ASSERT_NE(batch.frames.find(dztrader::FRAME_NOTIFY_UI), batch.frames.end());
        EXPECT_EQ(batch.frames.at(dztrader::FRAME_NOTIFY_UI).back()["level"], "error");
    }

    // 先合法 Start -> enabled=true 且进入 pending
    const auto start = send_process_control(platform::ProcessAction::Start, "stg_stop");
    ASSERT_EQ(start.order, (std::vector<dztrader::FrameType>{dztrader::FRAME_RTN_PROCESS_CONFIG,
                                                             dztrader::FRAME_RTN_PROCESS_STATUS}));
    EXPECT_EQ(start.frames.at(dztrader::FRAME_RTN_PROCESS_CONFIG).back()["stg_stop"]["enabled"],
              true);
    ASSERT_NE(supervisor_->find_registry_entry("stg_stop"), nullptr);
    EXPECT_TRUE(supervisor_->find_registry_entry("stg_stop")->enabled);
    std::string pending_msg;
    ASSERT_TRUE(supervisor_->is_pending_strategy("stg_stop", pending_msg));

    // 阻塞持久化（dztraderd.json.tmp 变目录）-> Stop 被拒：旧 CONFIG + StopFailed
    const std::string file_before = read_file_bytes(cfg_path_);
    const auto blocker = std::filesystem::path(cfg_path_.string() + ".tmp");
    std::filesystem::create_directories(blocker);
    const auto failed = send_process_control(platform::ProcessAction::Stop, "stg_stop");
    const auto cit = failed.frames.find(dztrader::FRAME_RTN_PROCESS_CONFIG);
    ASSERT_NE(cit, failed.frames.end());
    EXPECT_EQ(cit->second.back()["stg_stop"]["enabled"], true);  // 旧值
    const auto sit = failed.frames.find(dztrader::FRAME_RTN_PROCESS_STATUS);
    ASSERT_NE(sit, failed.frames.end());
    const auto& st = sit->second.back();
    EXPECT_EQ(st["name"], "stg_stop");
    EXPECT_EQ(st["event"], "StopFailed");
    ASSERT_NE(failed.frames.find(dztrader::FRAME_NOTIFY_UI), failed.frames.end());
    EXPECT_EQ(read_file_bytes(cfg_path_), file_before);
    ASSERT_NE(supervisor_->find_registry_entry("stg_stop"), nullptr);
    EXPECT_TRUE(supervisor_->find_registry_entry("stg_stop")->enabled);
    const auto* mirror = shm_mgr_->process_config_store().find("stg_stop");
    ASSERT_NE(mirror, nullptr);
    EXPECT_EQ((*mirror)["enabled"], true);
    EXPECT_TRUE(supervisor_->is_pending_strategy("stg_stop", pending_msg));
    EXPECT_EQ(supervisor_->find_child("stg_stop"), nullptr);

    // 移除阻塞后重试 Stop 成功：CONFIG(enabled=false) + Stopped+StopSucceeded
    std::filesystem::remove_all(blocker);
    const auto ok = send_process_control(platform::ProcessAction::Stop, "stg_stop");
    ASSERT_EQ(ok.order, (std::vector<dztrader::FrameType>{dztrader::FRAME_RTN_PROCESS_CONFIG,
                                                          dztrader::FRAME_RTN_PROCESS_STATUS}));
    EXPECT_EQ(ok.frames.at(dztrader::FRAME_RTN_PROCESS_CONFIG).back()["stg_stop"]["enabled"],
              false);
    const auto& ok_st = ok.frames.at(dztrader::FRAME_RTN_PROCESS_STATUS).back();
    EXPECT_EQ(ok_st["state"], "Stopped");
    EXPECT_EQ(ok_st["event"], "StopSucceeded");
    EXPECT_FALSE(supervisor_->is_pending_strategy("stg_stop", pending_msg));
    EXPECT_FALSE(supervisor_->find_registry_entry("stg_stop")->enabled);
}

}  // namespace
}  // namespace dztrader::master
