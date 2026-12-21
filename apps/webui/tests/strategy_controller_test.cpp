/**
 * @file strategy_controller_test.cpp
 * @brief 策略管理 REST（契约 rest §2.14，issue #1006）与 WS 定向发送（契约 webui-ws §2.3）。
 *
 * 真 handler 直调 + 捕获响应、真镜像（ProcessMirror/MirrorStore）、真共享校验 header
 * （platform::validate_strategy_register_entry，不 mock 规则）、真 SHM 通道帧断言
 * （`ReadyShmFixture`）、真 `StrategyDomainService`（fake sender 记录投递）。
 * 覆盖：GET 列表（仅策略/排序/字段/默认状态/无 display_name/非 admin 可读）、POST
 * 预校验各 code 与重名 409、202 + 帧 payload、503（不可用/写失败无残留 pending）、
 * PATCH 404/400/不可改字段/200 + SET_PROCESS_CONFIG 帧/503；WS send_to_user 定向
 * （同用户多连接都收到、其他用户不收到、单连接异常不影响其他连接）。
 */

#include "strategy_controller.h"

#include "ready_shm_fixture.h"
#include "strategy_domain_service.h"
#include "test_temp_dir.h"
#include "test_util.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/WebSocketConnection.h>
#include <dztrader/core/core_data_type.h>
#include <dztrader/platform/process.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <trantor/net/InetAddress.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "jwt.h"
#include "md_control_domain_service.h"
#include "mirror_store.h"
#include "process_mirror.h"
#include "repository.h"
#include "td_account_registry.h"
#include "td_control_domain_service.h"
#include "ws_controller.h"

namespace dztrader::webui {
namespace {

using test::ReadyShmFixture;

class StrategyControllerTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::shared_ptr<Repository> repo_;
    std::shared_ptr<MirrorStore> mirror_store_;
    std::shared_ptr<ProcessMirror> process_mirror_;
    std::shared_ptr<ShmWriter> shm_writer_;
    std::vector<std::pair<std::string, nlohmann::json>> sent_;
    std::unique_ptr<StrategyDomainService> strategy_domain_;
    std::shared_ptr<StrategyCtrl> ctrl_;
    nlohmann::json primed_configs_ = nlohmann::json::object();

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_strategy_controller_test");
        std::filesystem::create_directories(dir_);
        repo_ = std::make_shared<Repository>(":memory:");
        repo_->create_user("admin", "Administrator", "admin@test.com", "pass", "admin");
        repo_->create_user("regular", "Regular User", "reg@test.com", "pass", "user");
        mirror_store_ = std::make_shared<MirrorStore>();
        process_mirror_ = std::make_shared<ProcessMirror>(*mirror_store_);
        // 默认未就绪 writer（目录下无 dzevent 通道）→ is_ready() false
        shm_writer_ = std::make_shared<ShmWriter>(dir_ / "no_shm");
        strategy_domain_ = std::make_unique<StrategyDomainService>(
            [this](const std::string& user_id, const nlohmann::json& payload) {
                sent_.emplace_back(user_id, payload);
            });
        rebuild_ctrl();
    }

    void TearDown() override {
        ctrl_.reset();
        strategy_domain_.reset();
        shm_writer_.reset();
        process_mirror_.reset();
        mirror_store_.reset();
        repo_.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    void rebuild_ctrl() {
        ctrl_ =
            std::make_shared<StrategyCtrl>(repo_, shm_writer_, process_mirror_, *strategy_domain_);
    }

    void use_ready_shm(ReadyShmFixture& shm) {
        shm_writer_ = std::make_shared<ShmWriter>(shm.writer);
        rebuild_ctrl();
    }

    drogon::HttpRequestPtr admin_req(const std::string& body = "") {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->getAttributes()->insert("user_id", std::string("admin"));
        if (!body.empty()) {
            req->setBody(body);
        }
        return req;
    }
    drogon::HttpRequestPtr user_req(const std::string& body = "") {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->getAttributes()->insert("user_id", std::string("regular"));
        if (!body.empty()) {
            req->setBody(body);
        }
        return req;
    }

    template <typename Fn, typename... Args>
    drogon::HttpResponsePtr invoke(Fn fn, const drogon::HttpRequestPtr& req, Args&&... args) {
        drogon::HttpResponsePtr captured;
        (ctrl_.get()->*fn)(
            req, [&captured](const drogon::HttpResponsePtr& r) { captured = r; },
            std::forward<Args>(args)...);
        return captured;
    }

    static nlohmann::json parse_body(const drogon::HttpResponsePtr& resp) {
        return nlohmann::json::parse(resp->getBody());
    }

    static void expect_code(const drogon::HttpResponsePtr& resp,
                            drogon::HttpStatusCode status,
                            const std::string& error,
                            const std::string& code) {
        ASSERT_NE(resp.get(), nullptr);
        ASSERT_EQ(resp->getStatusCode(), status);
        const auto body = parse_body(resp);
        EXPECT_EQ(body.value("error", std::string()), error);
        EXPECT_EQ(body.value("code", std::string()), code);
    }

    static void expect_no_code(const drogon::HttpResponsePtr& resp,
                               drogon::HttpStatusCode status,
                               const std::string& error) {
        ASSERT_NE(resp.get(), nullptr);
        ASSERT_EQ(resp->getStatusCode(), status);
        const auto body = parse_body(resp);
        EXPECT_EQ(body.value("error", std::string()), error);
        EXPECT_FALSE(body.contains("code"));
    }

    /// 在临时目录造文件桩；executable=true 时加可执行位（POSIX）。
    std::string make_file(const std::string& name, bool executable) {
        const auto path = dir_ / name;
        std::ofstream ofs(path, std::ios::binary);
        ofs << "#!/bin/sh\n";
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
        return path.string();
    }

    static nlohmann::json non_strategy_entry() {
        return nlohmann::json{
            {"args", nlohmann::json::array()},
            {"env", nlohmann::json::object()},
            {"restart",
             nlohmann::json{{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}}}};
    }

    static nlohmann::json strategy_entry(const std::string& exe,
                                         bool enabled,
                                         const std::string& md_source = "dzmd_ctp") {
        auto entry = non_strategy_entry();
        entry["category"] = "strategy";
        entry["exe"] = exe;
        entry["kind"] = std::filesystem::path(exe).extension() == ".py" ? "python" : "native";
        entry["work_dir"] = std::filesystem::path(exe).parent_path().string();
        entry["md_source"] = md_source;
        entry["enabled"] = enabled;
        return entry;
    }

    void prime_process_config(const std::string& name, nlohmann::json entry) {
        primed_configs_[name] = std::move(entry);
        process_mirror_->update_process_configs(primed_configs_);
    }

    void prime_md_source(const std::string& name = "dzmd_ctp") {
        prime_process_config(name, non_strategy_entry());
    }

    void set_status_json(const std::string& name, const nlohmann::json& status) {
        mirror_store_->update(name, "process_status", status);
    }
};

// ============================================================================
// GET /api/strategies（任意已认证用户；契约 rest §2.14）
// ============================================================================

TEST_F(StrategyControllerTest, ListEmptyMirrorReturnsEmptyItems) {
    auto resp = invoke(&StrategyCtrl::list, user_req());
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    ASSERT_TRUE(body.contains("items"));
    EXPECT_TRUE(body.at("items").is_array());
    EXPECT_TRUE(body.at("items").empty());
}

TEST_F(StrategyControllerTest, ListReturnsOnlyStrategiesSortedWithFieldsAndStatus) {
    const std::string exe = make_file("stg_bin", true);
    const std::string py = make_file("stg_py.py", false);

    // 非策略条目：不得出现在策略列表
    prime_process_config("dzmd_ctp", non_strategy_entry());

    // stg_zulu：enabled=false + 可选字段 + status Crashed/restart_pending=true
    auto zulu = strategy_entry(exe, false);
    zulu["python"] = make_file("python3", true);
    zulu["config_path"] = (dir_ / "zulu.json").string();
    zulu["readme_path"] = (dir_ / "zulu.md").string();
    zulu["logs_dir"] = (dir_ / "zulu_logs").string();
    zulu["display_name"] = "must not leak";  // 防御：GET item 不出现 display_name
    prime_process_config("stg_zulu", zulu);

    // stg_alpha：enabled=true + status Running（无 restart_pending → 默认 false）
    auto alpha = strategy_entry(exe, true);
    alpha["args"] = nlohmann::json::array({"--mode", "live"});
    alpha["env"] = nlohmann::json{{"DZ_KEY", "VALUE"}};
    prime_process_config("stg_alpha", alpha);

    // stg_beta：enabled=false + 无 status 镜像条目 → 默认 Stopped / pid=0 /
    // restart_pending=false / message=""
    prime_process_config("stg_beta", strategy_entry(py, false));

    set_status_json(
        "stg_alpha",
        nlohmann::json{
            {"name", "stg_alpha"}, {"state", "Running"}, {"pid", 4321}, {"message", "running ok"}});
    set_status_json("stg_zulu", nlohmann::json{{"name", "stg_zulu"},
                                               {"state", "Crashed"},
                                               {"pid", 0},
                                               {"message", "exit_code=1"},
                                               {"restart_pending", true}});

    // 非 admin（regular）也可读
    auto resp = invoke(&StrategyCtrl::list, user_req());
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    const auto& items = body.at("items");
    ASSERT_TRUE(items.is_array());
    ASSERT_EQ(items.size(), 3u);
    EXPECT_EQ(items[0].at("name").get<std::string>(), "stg_alpha");
    EXPECT_EQ(items[1].at("name").get<std::string>(), "stg_beta");
    EXPECT_EQ(items[2].at("name").get<std::string>(), "stg_zulu");

    // 字段齐全 + 无 display_name
    for (const auto& item : items) {
        EXPECT_EQ(item.at("category").get<std::string>(), "strategy");
        EXPECT_TRUE(item.contains("exe"));
        EXPECT_TRUE(item.contains("kind"));
        EXPECT_TRUE(item.contains("md_source"));
        EXPECT_TRUE(item.contains("work_dir"));
        EXPECT_TRUE(item.contains("args"));
        EXPECT_TRUE(item.contains("env"));
        EXPECT_TRUE(item.contains("restart"));
        EXPECT_TRUE(item.contains("enabled"));
        EXPECT_TRUE(item.contains("state"));
        EXPECT_TRUE(item.contains("pid"));
        EXPECT_TRUE(item.contains("restart_pending"));
        EXPECT_TRUE(item.contains("message"));
        EXPECT_FALSE(item.contains("display_name"));
    }

    // stg_alpha 状态 + 配置值
    const auto& alpha_item = items[0];
    EXPECT_TRUE(alpha_item.at("enabled").get<bool>());
    EXPECT_EQ(alpha_item.at("exe").get<std::string>(), exe);
    EXPECT_EQ(alpha_item.at("kind").get<std::string>(), "native");
    EXPECT_EQ(alpha_item.at("md_source").get<std::string>(), "dzmd_ctp");
    EXPECT_EQ(alpha_item.at("work_dir").get<std::string>(),
              std::filesystem::path(exe).parent_path().string());
    EXPECT_EQ(alpha_item.at("args"), (nlohmann::json::array({"--mode", "live"})));
    EXPECT_EQ(alpha_item.at("env"), (nlohmann::json{{"DZ_KEY", "VALUE"}}));
    EXPECT_EQ(alpha_item.at("restart").at("backoff_sec").get<int>(), 5);
    EXPECT_EQ(alpha_item.at("state").get<std::string>(), "Running");
    EXPECT_EQ(alpha_item.at("pid").get<int64_t>(), 4321);
    EXPECT_FALSE(alpha_item.at("restart_pending").get<bool>());
    EXPECT_EQ(alpha_item.at("message").get<std::string>(), "running ok");
    EXPECT_FALSE(alpha_item.contains("python"));
    EXPECT_FALSE(alpha_item.contains("config_path"));
    EXPECT_FALSE(alpha_item.contains("readme_path"));
    EXPECT_FALSE(alpha_item.contains("logs_dir"));

    // stg_beta 无状态镜像 → 默认值；python 可选字段出现
    const auto& beta_item = items[1];
    EXPECT_FALSE(beta_item.at("enabled").get<bool>());
    EXPECT_EQ(beta_item.at("kind").get<std::string>(), "python");
    EXPECT_EQ(beta_item.at("state").get<std::string>(), "Stopped");
    EXPECT_EQ(beta_item.at("pid").get<int64_t>(), 0);
    EXPECT_FALSE(beta_item.at("restart_pending").get<bool>());
    EXPECT_EQ(beta_item.at("message").get<std::string>(), "");

    // stg_zulu 可选字段 + Crashed/restart_pending=true
    const auto& zulu_item = items[2];
    EXPECT_FALSE(zulu_item.at("enabled").get<bool>());
    EXPECT_EQ(zulu_item.at("python").get<std::string>(), zulu.at("python").get<std::string>());
    EXPECT_EQ(zulu_item.at("config_path").get<std::string>(),
              zulu.at("config_path").get<std::string>());
    EXPECT_EQ(zulu_item.at("readme_path").get<std::string>(),
              zulu.at("readme_path").get<std::string>());
    EXPECT_EQ(zulu_item.at("logs_dir").get<std::string>(), zulu.at("logs_dir").get<std::string>());
    EXPECT_EQ(zulu_item.at("state").get<std::string>(), "Crashed");
    EXPECT_EQ(zulu_item.at("pid").get<int64_t>(), 0);
    EXPECT_TRUE(zulu_item.at("restart_pending").get<bool>());
    EXPECT_EQ(zulu_item.at("message").get<std::string>(), "exit_code=1");
}

// ============================================================================
// POST /api/strategies（admin；契约 rest §2.14）
// ============================================================================

TEST_F(StrategyControllerTest, CreateAsNonAdminReturns403AdminRequired) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    prime_md_source();
    const std::string exe = make_file("stg_demo", true);

    auto resp = invoke(
        &StrategyCtrl::create,
        user_req(
            nlohmann::json{{"name", "stg_demo"}, {"exe", exe}, {"md_source", "dzmd_ctp"}}.dump()));
    expect_code(resp, drogon::k403Forbidden, "admin required", "admin_required");
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_REQUEST_STRATEGY_REGISTER).found);
}

TEST_F(StrategyControllerTest, CreateInvalidJsonReturns400InvalidJson) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    auto resp = invoke(&StrategyCtrl::create, admin_req("{not json"));
    expect_code(resp, drogon::k400BadRequest, "invalid json", "invalid_json");
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_REQUEST_STRATEGY_REGISTER).found);
}

TEST_F(StrategyControllerTest, CreateNonObjectBodyReturns400InvalidBody) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    for (const char* raw : {"[]", "\"text\"", "42"}) {
        auto resp = invoke(&StrategyCtrl::create, admin_req(raw));
        expect_code(resp, drogon::k400BadRequest, "bad request", "invalid_body");
    }
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_REQUEST_STRATEGY_REGISTER).found);
}

TEST_F(StrategyControllerTest, CreateInvalidStrategyIdReturns400) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    prime_md_source();
    const std::string exe = make_file("stg_demo", true);

    auto resp = invoke(
        &StrategyCtrl::create,
        admin_req(
            nlohmann::json{{"name", "bad/id"}, {"exe", exe}, {"md_source", "dzmd_ctp"}}.dump()));
    expect_code(resp, drogon::k400BadRequest, "invalid strategy id", "invalid_strategy_id");
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_REQUEST_STRATEGY_REGISTER).found);
}

TEST_F(StrategyControllerTest, CreateInvalidStrategyEntryReturns400) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    prime_md_source();
    const std::string exe = make_file("stg_demo", true);

    // 缺必填字段
    auto missing_exe =
        invoke(&StrategyCtrl::create,
               admin_req(nlohmann::json{{"name", "stg_demo"}, {"md_source", "dzmd_ctp"}}.dump()));
    expect_code(missing_exe, drogon::k400BadRequest, "invalid strategy entry",
                "invalid_strategy_entry");

    // 禁止字段 category / enabled / display_name
    for (const char* field : {"category", "enabled", "display_name"}) {
        auto body = nlohmann::json{{"name", "stg_demo"}, {"exe", exe}, {"md_source", "dzmd_ctp"}};
        body[field] = field == std::string("enabled") ? nlohmann::json(true) : nlohmann::json("x");
        auto resp = invoke(&StrategyCtrl::create, admin_req(body.dump()));
        expect_code(resp, drogon::k400BadRequest, "invalid strategy entry",
                    "invalid_strategy_entry");
    }
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_REQUEST_STRATEGY_REGISTER).found);
}

TEST_F(StrategyControllerTest, CreateEntryNotExecutableReturns400) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    prime_md_source();
    const std::string exe = make_file("stg_demo", true);
    const std::string missing = (dir_ / "stg_missing_exe").string();

    auto not_found = invoke(
        &StrategyCtrl::create,
        admin_req(nlohmann::json{{"name", "stg_demo"}, {"exe", missing}, {"md_source", "dzmd_ctp"}}
                      .dump()));
    expect_code(not_found, drogon::k400BadRequest, "entry not executable", "entry_not_executable");

    // kind 与扩展名不匹配
    auto kind_mismatch = invoke(
        &StrategyCtrl::create,
        admin_req(nlohmann::json{
            {"name", "stg_demo"}, {"exe", exe}, {"kind", "python"}, {"md_source", "dzmd_ctp"}}
                      .dump()));
    expect_code(kind_mismatch, drogon::k400BadRequest, "entry not executable",
                "entry_not_executable");
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_REQUEST_STRATEGY_REGISTER).found);
}

TEST_F(StrategyControllerTest, CreateMdSourceNotRegisteredReturns400) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source("dzmd_ctp");
    // 前缀不符（镜像有该条目但不是 dzmd_ 前缀）
    prime_process_config("plain_source", non_strategy_entry());
    // category=="strategy" 的条目不算行情源
    prime_process_config("dzmd_strategy", strategy_entry(exe, false));

    for (const char* md_source : {"dzmd_missing", "plain_source", "dzmd_strategy"}) {
        auto resp = invoke(
            &StrategyCtrl::create,
            admin_req(nlohmann::json{{"name", "stg_demo"}, {"exe", exe}, {"md_source", md_source}}
                          .dump()));
        expect_code(resp, drogon::k400BadRequest, "md source not registered",
                    "md_source_not_registered");
    }
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_REQUEST_STRATEGY_REGISTER).found);
}

TEST_F(StrategyControllerTest, CreatePythonNotExecutableReturns400) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    prime_md_source();
    const std::string py = make_file("stg_py.py", false);
    // 非普通文件（目录）：跨平台「不可执行」（Windows 无 X_OK 位，普通文件即视为可执行）。
    const std::string bad_python = (dir_ / "python_noexec_dir").string();
    std::filesystem::create_directories(bad_python);
    const std::string missing_python = (dir_ / "python_missing").string();

    for (const std::string& python : {bad_python, missing_python}) {
        auto resp = invoke(
            &StrategyCtrl::create,
            admin_req(nlohmann::json{
                {"name", "stg_py"}, {"exe", py}, {"md_source", "dzmd_ctp"}, {"python", python}}
                          .dump()));
        expect_code(resp, drogon::k400BadRequest, "python not executable", "python_not_executable");
    }
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_REQUEST_STRATEGY_REGISTER).found);
}

TEST_F(StrategyControllerTest, CreateDuplicateReturns409StrategyExists) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    prime_md_source();
    const std::string exe = make_file("stg_demo", true);
    prime_process_config("stg_demo", strategy_entry(exe, false));

    auto resp = invoke(
        &StrategyCtrl::create,
        admin_req(
            nlohmann::json{{"name", "stg_demo"}, {"exe", exe}, {"md_source", "dzmd_ctp"}}.dump()));
    expect_code(resp, drogon::k409Conflict, "strategy exists", "strategy_exists");
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_REQUEST_STRATEGY_REGISTER).found);
}

TEST_F(StrategyControllerTest, CreateSuccessReturns202AndWritesRequestFrame) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    prime_md_source();
    const std::string exe = make_file("stg_demo", true);
    const nlohmann::json body = {
        {"name", "stg_demo"},
        {"exe", exe},
        {"md_source", "dzmd_ctp"},
        {"args", nlohmann::json::array({"--mode", "test"})},
        {"env", nlohmann::json{{"DZ_KEY", "value"}}},
        {"restart", nlohmann::json{{"enabled", true}, {"max_attempts", 3}, {"backoff_sec", 5}}},
        {"config_path", (dir_ / "stg_demo.json").string()}};

    auto resp = invoke(&StrategyCtrl::create, admin_req(body.dump()));
    ASSERT_EQ(resp->getStatusCode(), drogon::k202Accepted);
    const auto resp_body = parse_body(resp);
    ASSERT_EQ(resp_body.size(), 1u);
    ASSERT_TRUE(resp_body.contains("request_id"));
    ASSERT_TRUE(resp_body.at("request_id").is_number_integer());
    const int64_t request_id = resp_body.at("request_id").get<int64_t>();
    EXPECT_GT(request_id, 0);

    auto cap = shm.capture_ext_frame(DZ_FRAME_REQUEST_STRATEGY_REGISTER);
    ASSERT_TRUE(cap.found) << "POST must write REQUEST_STRATEGY_REGISTER";
    EXPECT_EQ(cap.payload.at("request_id").get<int64_t>(), request_id);
    EXPECT_EQ(cap.payload.at("strategy"), body);  // strategy = 原始条目对象（原样）
    EXPECT_FALSE(cap.payload.contains("instance_id"));

    // 结果链路：request_id 已登记到发起用户（admin），伪 RTN 只投递 admin
    strategy_domain_->on_rtn_strategy_register(
        nlohmann::json{{"request_id", request_id}, {"ok", true}});
    ASSERT_EQ(sent_.size(), 1u);
    EXPECT_EQ(sent_[0].first, "admin");
    EXPECT_EQ(sent_[0].second, (nlohmann::json{{"request_id", request_id}, {"ok", true}}));
}

TEST_F(StrategyControllerTest, CreateWriterNotReadyReturns503WithoutCodeAndNoPending) {
    prime_md_source();
    const std::string exe = make_file("stg_demo", true);
    const std::string raw =
        nlohmann::json{{"name", "stg_demo"}, {"exe", exe}, {"md_source", "dzmd_ctp"}}.dump();

    // 未注入就绪 writer → 503（无 code），未分配 request_id、不写帧
    auto resp = invoke(&StrategyCtrl::create, admin_req(raw));
    expect_no_code(resp, drogon::k503ServiceUnavailable, "shm writer not available");
    strategy_domain_->on_rtn_strategy_register(nlohmann::json{{"request_id", 1}, {"ok", true}});
    EXPECT_TRUE(sent_.empty());

    // 就绪后首次成功请求必须拿到 id=1（未就绪分支没有消耗 request_id）
    ReadyShmFixture shm;
    use_ready_shm(shm);
    auto ok_resp = invoke(&StrategyCtrl::create, admin_req(raw));
    ASSERT_EQ(ok_resp->getStatusCode(), drogon::k202Accepted);
    EXPECT_EQ(parse_body(ok_resp).at("request_id").get<int64_t>(), 1);
}

TEST_F(StrategyControllerTest, CreateWriteFailureReturns503AndCancelsPending) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    prime_md_source();
    const std::string exe = make_file("stg_demo", true);
    const std::string raw =
        nlohmann::json{{"name", "stg_demo"}, {"exe", exe}, {"md_source", "dzmd_ctp"}}.dump();

    // writer 就绪但下一页面被目录阻塞 → 写帧失败 → 503（无 code），取消 pending
    ASSERT_TRUE(shm.block_next_write_page().has_value());
    auto resp = invoke(&StrategyCtrl::create, admin_req(raw));
    expect_no_code(resp, drogon::k503ServiceUnavailable, "shm write failed");
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_REQUEST_STRATEGY_REGISTER).found);

    // 失败请求分配的 id=1 已取消：伪 RTN 不投递
    strategy_domain_->on_rtn_strategy_register(nlohmann::json{{"request_id", 1}, {"ok", true}});
    EXPECT_TRUE(sent_.empty());

    // 下一次成功请求的 id=2（证明失败请求确实分配并消耗了 id=1）
    ReadyShmFixture shm2;
    use_ready_shm(shm2);
    auto ok_resp = invoke(&StrategyCtrl::create, admin_req(raw));
    ASSERT_EQ(ok_resp->getStatusCode(), drogon::k202Accepted);
    EXPECT_EQ(parse_body(ok_resp).at("request_id").get<int64_t>(), 2);
}

// ============================================================================
// PATCH /api/strategies/{id}（admin；契约 rest §2.14）
// ============================================================================

TEST_F(StrategyControllerTest, PatchAsNonAdminReturns403AdminRequired) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    auto resp =
        invoke(&StrategyCtrl::patch, user_req(R"({"args":["--x"]})"), std::string("stg_demo"));
    expect_code(resp, drogon::k403Forbidden, "admin required", "admin_required");
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_SET_PROCESS_CONFIG).found);
}

TEST_F(StrategyControllerTest, PatchUnknownOrNonStrategyReturns404) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    auto missing =
        invoke(&StrategyCtrl::patch, admin_req(R"({"args":["--x"]})"), std::string("stg_missing"));
    expect_code(missing, drogon::k404NotFound, "strategy not found", "strategy_not_found");

    auto non_strategy =
        invoke(&StrategyCtrl::patch, admin_req(R"({"args":["--x"]})"), std::string("dzmd_ctp"));
    expect_code(non_strategy, drogon::k404NotFound, "strategy not found", "strategy_not_found");
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_SET_PROCESS_CONFIG).found);
}

TEST_F(StrategyControllerTest, PatchInvalidJsonReturns400InvalidJson) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    auto resp = invoke(&StrategyCtrl::patch, admin_req("{not json"), std::string("stg_demo"));
    expect_code(resp, drogon::k400BadRequest, "invalid json", "invalid_json");
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_SET_PROCESS_CONFIG).found);
}

TEST_F(StrategyControllerTest, PatchNonObjectBodyReturns400InvalidBody) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    auto resp = invoke(&StrategyCtrl::patch, admin_req("[]"), std::string("stg_demo"));
    expect_code(resp, drogon::k400BadRequest, "bad request", "invalid_body");
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_SET_PROCESS_CONFIG).found);
}

TEST_F(StrategyControllerTest, PatchImmutableFieldsReturn400ImmutableField) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    const std::vector<std::pair<std::string, nlohmann::json>> immutable_fields = {
        {"name", "stg_other"}, {"exe", "/opt/other"},    {"kind", "native"},
        {"enabled", true},     {"category", "strategy"}, {"display_name", "x"}};
    for (const auto& [field, value] : immutable_fields) {
        const auto body = nlohmann::json{{field, value}}.dump();
        auto resp = invoke(&StrategyCtrl::patch, admin_req(body), std::string("stg_demo"));
        expect_code(resp, drogon::k400BadRequest, "immutable field", "immutable_field");
    }
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_SET_PROCESS_CONFIG).found);
}

TEST_F(StrategyControllerTest, PatchSuccessReturns200AndWritesSetProcessConfig) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    const nlohmann::json patch = {
        {"args", nlohmann::json::array({"--new-arg"})},
        {"env", nlohmann::json{{"DZ_MODE", "paper"}}},
        {"restart", nlohmann::json{{"enabled", true}, {"max_attempts", 2}, {"backoff_sec", 5}}},
        {"md_source", "dzmd_ctp"},
        {"work_dir", dir_.string()}};
    auto resp = invoke(&StrategyCtrl::patch, admin_req(patch.dump()), std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}}));

    auto cap = shm.capture_ext_frame(DZ_FRAME_SET_PROCESS_CONFIG);
    ASSERT_TRUE(cap.found) << "PATCH must write SET_PROCESS_CONFIG";
    EXPECT_EQ(cap.payload.at("target").get<std::string>(), "stg_demo");
    EXPECT_EQ(cap.payload.at("config"), patch);
    EXPECT_FALSE(cap.payload.contains("instance_id"));
}

TEST_F(StrategyControllerTest, PatchWriterNotReadyReturns503WithoutCode) {
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    auto resp =
        invoke(&StrategyCtrl::patch, admin_req(R"({"args":["--x"]})"), std::string("stg_demo"));
    expect_no_code(resp, drogon::k503ServiceUnavailable, "shm writer not available");
}

TEST_F(StrategyControllerTest, PatchWriteFailureReturns503WithoutCode) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    ASSERT_TRUE(shm.block_next_write_page().has_value());
    auto resp =
        invoke(&StrategyCtrl::patch, admin_req(R"({"args":["--x"]})"), std::string("stg_demo"));
    expect_no_code(resp, drogon::k503ServiceUnavailable, "shm write failed");
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_SET_PROCESS_CONFIG).found);
}

// ============================================================================
// POST /api/strategies/{id}/start|stop、DELETE /api/strategies/{id}
// （admin；契约 rest §2.14）
// ============================================================================

namespace {

using StrategyControlHandler =
    void (StrategyCtrl::*)(const drogon::HttpRequestPtr&,
                           std::function<void(const drogon::HttpResponsePtr&)>&&,
                           const std::string&);

const std::vector<StrategyControlHandler> kStrategyControlHandlers = {
    &StrategyCtrl::start, &StrategyCtrl::stop, &StrategyCtrl::remove};

}  // namespace

TEST_F(StrategyControllerTest, ControlAsNonAdminReturns403AdminRequiredBeforeTarget) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    // 先判 admin 再判目标：有效策略、网关条目、不存在目标在非 admin 下一律 403。
    for (const auto handler : kStrategyControlHandlers) {
        for (const char* target : {"stg_demo", "dzmd_ctp", "stg_missing"}) {
            auto resp = invoke(handler, user_req(), std::string(target));
            expect_code(resp, drogon::k403Forbidden, "admin required", "admin_required");
        }
    }
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_REQUEST_PROCESS_CONTROL).found);
}

TEST_F(StrategyControllerTest, ControlUnknownOrNonStrategyReturns404StrategyNotFound) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    for (const auto handler : kStrategyControlHandlers) {
        auto missing = invoke(handler, admin_req(), std::string("stg_missing"));
        expect_code(missing, drogon::k404NotFound, "strategy not found", "strategy_not_found");
        auto gateway = invoke(handler, admin_req(), std::string("dzmd_ctp"));
        expect_code(gateway, drogon::k404NotFound, "strategy not found", "strategy_not_found");
    }
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_REQUEST_PROCESS_CONTROL).found);
}

TEST_F(StrategyControllerTest, ControlWriterNotReadyReturns503WithoutCode) {
    // 默认 fixture 的 writer 未就绪（无 dzevent 通道）。
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    for (const auto handler : kStrategyControlHandlers) {
        auto resp = invoke(handler, admin_req(), std::string("stg_demo"));
        expect_no_code(resp, drogon::k503ServiceUnavailable, "shm writer not available");
    }
}

TEST_F(StrategyControllerTest, ControlWriteFailureReturns503WithoutCode) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    // writer 就绪但下一页面被目录阻塞 → 写帧失败 → 503（无 code），重复尝试仍失败。
    ASSERT_TRUE(shm.block_next_write_page().has_value());
    for (const auto handler : kStrategyControlHandlers) {
        auto resp = invoke(handler, admin_req(), std::string("stg_demo"));
        expect_no_code(resp, drogon::k503ServiceUnavailable, "shm write failed");
    }
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_REQUEST_PROCESS_CONTROL).found);
}

TEST_F(StrategyControllerTest, StartSuccessReturns200AndWritesStartFrame) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    auto resp = invoke(&StrategyCtrl::start, admin_req(), std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}}));

    auto cap = shm.capture_ext_frame(DZ_FRAME_REQUEST_PROCESS_CONTROL);
    ASSERT_TRUE(cap.found) << "start must write REQUEST_PROCESS_CONTROL";
    EXPECT_EQ(cap.payload.at("action").get<std::string>(), "Start");
    EXPECT_EQ(cap.payload.at("target").get<std::string>(), "stg_demo");
    EXPECT_FALSE(cap.payload.contains("config"));
    EXPECT_FALSE(cap.payload.contains("instance_id"));
}

TEST_F(StrategyControllerTest, StopSuccessReturns200AndWritesStopFrame) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, true));

    auto resp = invoke(&StrategyCtrl::stop, admin_req(), std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}}));

    auto cap = shm.capture_ext_frame(DZ_FRAME_REQUEST_PROCESS_CONTROL);
    ASSERT_TRUE(cap.found) << "stop must write REQUEST_PROCESS_CONTROL";
    EXPECT_EQ(cap.payload.at("action").get<std::string>(), "Stop");
    EXPECT_EQ(cap.payload.at("target").get<std::string>(), "stg_demo");
    EXPECT_FALSE(cap.payload.contains("config"));
    EXPECT_FALSE(cap.payload.contains("instance_id"));
}

TEST_F(StrategyControllerTest, RemoveSuccessReturns200AndWritesRemoveFrame) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    // DELETE 不解析请求体（契约 rest §2.14）：非法 JSON body 也照常写 Remove 帧。
    auto resp = invoke(&StrategyCtrl::remove, admin_req("{not json"), std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}}));

    auto cap = shm.capture_ext_frame(DZ_FRAME_REQUEST_PROCESS_CONTROL);
    ASSERT_TRUE(cap.found) << "remove must write REQUEST_PROCESS_CONTROL";
    EXPECT_EQ(cap.payload.at("action").get<std::string>(), "Remove");
    EXPECT_EQ(cap.payload.at("target").get<std::string>(), "stg_demo");
    EXPECT_FALSE(cap.payload.contains("config"));
    EXPECT_FALSE(cap.payload.contains("instance_id"));
}

// ============================================================================
// WsController::send_to_user（契约 webui-ws §2.3 strategy_register_result 定向发送）
// ============================================================================

/// 假 WS 连接：记录 send 文本；throw_on_send=true 时抛异常（测试单连接失败隔离）。
class FakeConnection : public drogon::WebSocketConnection {
public:
    std::vector<std::string> sent;
    bool throw_on_send = false;

    void send(const char* msg, uint64_t len, drogon::WebSocketMessageType) override {
        if (throw_on_send) {
            throw std::runtime_error("fake send failure");
        }
        sent.emplace_back(msg, static_cast<size_t>(len));
    }
    void send(std::string_view msg, drogon::WebSocketMessageType) override {
        if (throw_on_send) {
            throw std::runtime_error("fake send failure");
        }
        sent.emplace_back(msg);
    }
    void sendJson(const Json::Value&, drogon::WebSocketMessageType) override {}
    const trantor::InetAddress& localAddr() const override { return address_; }
    const trantor::InetAddress& peerAddr() const override { return address_; }
    bool connected() const override { return true; }
    bool disconnected() const override { return false; }
    void shutdown(drogon::CloseCode, const std::string&) override {}
    void forceClose() override {}
    void setPingMessage(const std::string&, const std::chrono::duration<double>&) override {}
    void disablePing() override {}

    trantor::InetAddress address_;
};

class StrategyControllerWsSendTest : public ::testing::Test {
protected:
    std::shared_ptr<Repository> repo_;
    std::unique_ptr<MirrorStore> mirror_;
    std::unique_ptr<ProcessMirror> process_mirror_;
    std::unique_ptr<MdControlDomainService> md_control_;
    std::unique_ptr<TdAccountRegistry> td_registry_;
    std::unique_ptr<TdControlDomainService> td_control_;
    std::shared_ptr<WsController> controller_;
    WebuiConfig cfg_;

    void SetUp() override {
        repo_ = std::make_shared<Repository>(":memory:");
        repo_->create_user("alice", "Alice", "alice@test.com", "Password!1234", "user");
        repo_->create_user("bob", "Bob", "bob@test.com", "Password!1234", "user");
        mirror_ = std::make_unique<MirrorStore>();
        process_mirror_ = std::make_unique<ProcessMirror>();
        md_control_ = std::make_unique<MdControlDomainService>(*process_mirror_, nullptr);
        td_registry_ = std::make_unique<TdAccountRegistry>(
            std::make_unique<RepositoryTdAccountRegistryStore>(*repo_));
        td_control_ =
            std::make_unique<TdControlDomainService>(*td_registry_, *process_mirror_, nullptr);
        cfg_.jwt_secret = "test_secret_strategy_send_to_user";
        cfg_.admin_password_is_default = false;
        controller_ = std::make_shared<WsController>(cfg_, repo_, nullptr, nullptr, *mirror_,
                                                     *md_control_, *td_control_);
    }

    void TearDown() override {
        controller_.reset();
        td_control_.reset();
        td_registry_.reset();
        md_control_.reset();
        process_mirror_.reset();
        mirror_.reset();
        repo_.reset();
    }

    drogon::HttpRequestPtr authenticated_request(const std::string& username) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setParameter("token", jwt_sign(username, cfg_.token_ttl_sec, cfg_.jwt_secret,
                                            /*token_version=*/0));
        return req;
    }

    static std::vector<nlohmann::json> messages_of_type(const FakeConnection& conn,
                                                        const std::string& type) {
        std::vector<nlohmann::json> out;
        for (const auto& raw : conn.sent) {
            const auto parsed = nlohmann::json::parse(raw, nullptr, /*allow_exceptions=*/false);
            if (parsed.is_discarded() || !parsed.is_object()) {
                continue;
            }
            if (parsed.value("type", "") == type) {
                out.push_back(parsed);
            }
        }
        return out;
    }
};

TEST_F(StrategyControllerWsSendTest, SendToUserDeliversAllConnectionsOfUserOnly) {
    auto alice1 = std::make_shared<FakeConnection>();
    auto alice2 = std::make_shared<FakeConnection>();
    auto bob = std::make_shared<FakeConnection>();
    controller_->handleNewConnection(authenticated_request("alice"), alice1);
    controller_->handleNewConnection(authenticated_request("alice"), alice2);
    controller_->handleNewConnection(authenticated_request("bob"), bob);
    alice1->sent.clear();
    alice2->sent.clear();
    bob->sent.clear();

    const nlohmann::json payload = {{"request_id", 7}, {"ok", true}};
    controller_->send_to_user("alice", "strategy_register_result", payload);

    const auto a1 = messages_of_type(*alice1, "strategy_register_result");
    const auto a2 = messages_of_type(*alice2, "strategy_register_result");
    const auto b = messages_of_type(*bob, "strategy_register_result");
    ASSERT_EQ(a1.size(), 1u);
    ASSERT_EQ(a2.size(), 1u);
    EXPECT_TRUE(b.empty()) << "other users must not receive strategy_register_result";
    EXPECT_EQ(a1[0], (nlohmann::json{{"type", "strategy_register_result"}, {"payload", payload}}));
    EXPECT_EQ(a2[0], a1[0]);
    EXPECT_FALSE(a1[0].contains("data"));

    // 未知用户名：零投递
    controller_->send_to_user("nobody", "strategy_register_result", payload);
    EXPECT_EQ(messages_of_type(*alice1, "strategy_register_result").size(), 1u);
    EXPECT_EQ(messages_of_type(*bob, "strategy_register_result").size(), 0u);
}

TEST_F(StrategyControllerWsSendTest, SendToUserSingleConnectionFailureDoesNotBlockOthers) {
    auto alice1 = std::make_shared<FakeConnection>();
    auto alice2 = std::make_shared<FakeConnection>();
    auto bob = std::make_shared<FakeConnection>();
    controller_->handleNewConnection(authenticated_request("alice"), alice1);
    controller_->handleNewConnection(authenticated_request("alice"), alice2);
    controller_->handleNewConnection(authenticated_request("bob"), bob);
    alice1->sent.clear();
    alice2->sent.clear();
    bob->sent.clear();
    alice1->throw_on_send = true;

    const nlohmann::json payload = {{"request_id", 9},
                                    {"ok", false},
                                    {"code", "strategy_exists"},
                                    {"error", "strategy already exists: stg_demo"}};
    controller_->send_to_user("alice", "strategy_register_result", payload);

    // alice1 抛异常被 catch，alice2 仍收到，bob 不收到
    EXPECT_EQ(messages_of_type(*alice1, "strategy_register_result").size(), 0u);
    const auto a2 = messages_of_type(*alice2, "strategy_register_result");
    ASSERT_EQ(a2.size(), 1u);
    EXPECT_EQ(a2[0].at("payload"), payload);
    EXPECT_TRUE(messages_of_type(*bob, "strategy_register_result").empty());
}

}  // namespace
}  // namespace dztrader::webui
