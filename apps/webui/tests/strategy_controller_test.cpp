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

#include "fake_ws_connection.h"
#include "ready_shm_fixture.h"
#include "strategy_domain_service.h"
#include "strategy_files.h"
#include "test_temp_dir.h"
#include "test_util.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/WebSocketConnection.h>
#include <dztrader/core/core_data_type.h>
#include <dztrader/core/path.h>
#include <dztrader/data_type.h>
#include <dztrader/platform/process.h>
#include <dztrader/platform/strategy_io.h>
#include <dztrader/shm/frame_view.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <trantor/net/InetAddress.h>

#include <sqlite3.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <regex>
#include <string>
#include <system_error>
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

struct RawInstFrame {
    bool found = false;
    std::string instance_id;
    std::string payload;
};

/// 排空 reader，返回第一个指定类型的 ext_inst 帧原始字节（UI_INPUT payload 是 raw bytes，
/// 不能经 ReadyShmFixture::capture_inst_frame 按 JSON 解析）。
RawInstFrame capture_raw_inst_frame(ReadyShmFixture& shm, DzFrameType type) {
    RawInstFrame out;
    while (const auto* raw = shm.reader->next_frame()) {
        const shm::FrameView view(raw);
        if (view.type() != type) {
            continue;
        }
        out.found = true;
        out.instance_id = view.ext_inst_id();
        const auto* data = reinterpret_cast<const char*>(view.ext_inst_payload());
        out.payload.assign(data, view.ext_inst_payload_size());
        break;
    }
    return out;
}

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
    std::filesystem::path strategy_db_path_;
    /// 控制台输入回显 spy：(strategy_id, content)
    std::vector<std::pair<std::string, std::string>> input_echoes_;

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
        strategy_db_path_ = dir_ / "strategy.db";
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
        ctrl_ = std::make_shared<StrategyCtrl>(
            repo_, shm_writer_, process_mirror_, *strategy_domain_,
            [this]() { return strategy_db_path_.string(); },
            [this](const std::string& strategy_id, const std::string& content) {
                input_echoes_.emplace_back(strategy_id, content);
            });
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
        entry["kind"] = platform::infer_strategy_kind(exe);
        entry["work_dir"] = std::filesystem::path(exe).parent_path().string();
        entry["md_source"] = md_source;
        entry["enabled"] = enabled;
        return entry;
    }

    void prime_process_config(const std::string& name, nlohmann::json entry) {
        primed_configs_[name] = std::move(entry);
        process_mirror_->update_process_configs(primed_configs_);
    }

    /// 写入指定内容的普通文件（自动创建父目录）；返回路径字符串。
    std::string make_file_with_content(const std::string& name, const std::string& content) {
        const auto path = dir_ / name;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        ofs.close();
        return path.string();
    }

    /// 以默认条目为底，覆盖字段后登记策略（绕过 master 预校验，用于构造旧配置/越界登记）。
    void prime_strategy_with(const std::string& id,
                             const std::string& exe,
                             const nlohmann::json& fields = nlohmann::json::object()) {
        auto entry = strategy_entry(exe, false);
        for (auto it = fields.begin(); it != fields.end(); ++it) {
            entry[it.key()] = it.value();
        }
        prime_process_config(id, std::move(entry));
    }

    void prime_md_source(const std::string& name = "dzmd_ctp") {
        prime_process_config(name, non_strategy_entry());
    }

    void set_status_json(const std::string& name, const nlohmann::json& status) {
        mirror_store_->update(name, "process_status", status);
    }

    // ===== 控制台历史（strategy.db，issue #1010）夹具 =====

    struct StrategyIoSeed {
        std::string strategy_id;
        std::string direction = "out";
        int64_t ts = 1700000000000;
        std::string content;
    };

    /// 用 platform::ensure_strategy_db 建真 schema 策略库（WAL、user_version=1、索引）。
    void create_strategy_db() {
        std::filesystem::create_directories(strategy_db_path_.parent_path());
        ASSERT_NO_THROW(platform::ensure_strategy_db(strategy_db_path_));
    }

    /// 对指定 sqlite 文件执行任意 SQL（建降级夹具 / 制造 id 空洞用）。
    void exec_sql(const std::filesystem::path& db_path, const std::string& sql) {
        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open(db_path.string().c_str(), &db), SQLITE_OK);
        char* error = nullptr;
        const int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error);
        if (rc != SQLITE_OK) {
            ADD_FAILURE() << "sql failed: " << (error != nullptr ? error : "unknown")
                          << " sql=" << sql;
        }
        sqlite3_free(error);
        ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    }

    /// 直接经 sqlite3 绑定写入行（显式长度保留内嵌 NUL / UTF-8 真实字节；单事务提速）。
    void insert_strategy_io_rows(const std::vector<StrategyIoSeed>& rows,
                                 std::vector<int64_t>* ids) {
        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open(strategy_db_path_.string().c_str(), &db), SQLITE_OK);
        ASSERT_EQ(sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr), SQLITE_OK);
        sqlite3_stmt* stmt = nullptr;
        const char* sql =
            "INSERT INTO strategy_io(strategy_id, direction, ts, content) VALUES(?, ?, ?, ?)";
        ASSERT_EQ(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr), SQLITE_OK) << sqlite3_errmsg(db);
        for (const auto& row : rows) {
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            sqlite3_bind_text(stmt, 1, row.strategy_id.data(),
                              static_cast<int>(row.strategy_id.size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, row.direction.data(), static_cast<int>(row.direction.size()),
                              SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 3, row.ts);
            sqlite3_bind_text(stmt, 4, row.content.data(), static_cast<int>(row.content.size()),
                              SQLITE_TRANSIENT);
            ASSERT_EQ(sqlite3_step(stmt), SQLITE_DONE) << sqlite3_errmsg(db);
            if (ids != nullptr) {
                ids->push_back(sqlite3_last_insert_rowid(db));
            }
        }
        sqlite3_finalize(stmt);
        ASSERT_EQ(sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr), SQLITE_OK);
        ASSERT_EQ(sqlite3_close(db), SQLITE_OK);
    }

    /// 控制台历史请求：非空 query 参数才设置（空 = 缺省，走 getParameter 语义）。
    drogon::HttpRequestPtr console_io_req(bool admin,
                                          const std::string& before_id = "",
                                          const std::string& limit = "") {
        auto req = admin ? admin_req() : user_req();
        if (!before_id.empty()) {
            req->setParameter("before_id", before_id);
        }
        if (!limit.empty()) {
            req->setParameter("limit", limit);
        }
        return req;
    }

    drogon::HttpResponsePtr call_console_io(const std::string& id,
                                            const std::string& before_id = "",
                                            const std::string& limit = "") {
        return invoke(&StrategyCtrl::console_io, console_io_req(true, before_id, limit), id);
    }

    drogon::HttpResponsePtr call_console_input(const std::string& id,
                                               const std::string& body,
                                               bool admin = true) {
        return invoke(&StrategyCtrl::console_input, admin ? admin_req(body) : user_req(body), id);
    }

    static nlohmann::json expect_console_io_available(const drogon::HttpResponsePtr& resp) {
        EXPECT_NE(resp.get(), nullptr);
        if (resp == nullptr) {
            return nlohmann::json();
        }
        EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
        auto body = parse_body(resp);
        EXPECT_TRUE(body.is_object());
        EXPECT_EQ(body.size(), 3u);
        EXPECT_EQ(body.value("available", false), true);
        EXPECT_TRUE(body.contains("items"));
        EXPECT_TRUE(body.contains("next_cursor"));
        EXPECT_TRUE(body.at("items").is_array());
        return body;
    }

    static void expect_console_io_degraded(const drogon::HttpResponsePtr& resp,
                                           const std::string& reason) {
        ASSERT_NE(resp.get(), nullptr);
        ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
        const auto body = parse_body(resp);
        ASSERT_TRUE(body.is_object());
        EXPECT_EQ(body.size(), 2u);
        EXPECT_TRUE(body.contains("available"));
        EXPECT_TRUE(body.contains("reason"));
        EXPECT_FALSE(body.contains("items"));
        EXPECT_FALSE(body.contains("next_cursor"));
        EXPECT_EQ(body.value("available", true), false);
        EXPECT_EQ(body.value("reason", std::string()), reason);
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

TEST_F(StrategyControllerTest, ListKindIsDerivedWithMirrorPriorityAndExeFallback) {
    const std::string upper_py = make_file("stg_upper.PY", false);
    const std::string empty_py = make_file("stg_empty.PY", false);
    const std::string typed_py = make_file("stg_typed.py", false);
    const std::string pref_py = make_file("stg_pref.PY", false);

    // 镜像缺 kind 字段 → 由 exe 派生（.PY 大小写不敏感 → python）
    auto no_kind = strategy_entry(upper_py, false);
    no_kind.erase("kind");
    prime_process_config("stg_upper", no_kind);
    // 镜像 kind 为空串 → 兜底派生
    auto empty_kind = strategy_entry(empty_py, false);
    empty_kind["kind"] = "";
    prime_process_config("stg_empty", empty_kind);
    // 镜像 kind 非字符串 → 兜底派生
    auto bad_kind = strategy_entry(typed_py, false);
    bad_kind["kind"] = 123;
    prime_process_config("stg_typed", bad_kind);
    // 镜像 kind 合法字符串优先（即便与 exe 扩展名不同也取镜像值）
    auto preferred = strategy_entry(pref_py, false);
    preferred["kind"] = "native";
    prime_process_config("stg_pref", preferred);

    auto resp = invoke(&StrategyCtrl::list, user_req());
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto items = parse_body(resp).at("items");
    ASSERT_TRUE(items.is_array());
    ASSERT_EQ(items.size(), 4u);
    EXPECT_EQ(items[0].at("name").get<std::string>(), "stg_empty");
    EXPECT_EQ(items[0].at("kind").get<std::string>(), "python");
    EXPECT_EQ(items[1].at("name").get<std::string>(), "stg_pref");
    EXPECT_EQ(items[1].at("kind").get<std::string>(), "native");
    EXPECT_EQ(items[2].at("name").get<std::string>(), "stg_typed");
    EXPECT_EQ(items[2].at("kind").get<std::string>(), "python");
    EXPECT_EQ(items[3].at("name").get<std::string>(), "stg_upper");
    EXPECT_EQ(items[3].at("kind").get<std::string>(), "python");
}

// ============================================================================
// POST /api/strategies（admin；契约 rest §2.14）
// ============================================================================

TEST_F(StrategyControllerTest, CreateAsNonAdminReturns403AdminRequired) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    prime_md_source();
    const std::string exe = make_file("stg_demo", true);

    auto resp = invoke(&StrategyCtrl::create,
                       user_req(nlohmann::json{{"exe", exe}, {"md_source", "dzmd_ctp"}}.dump()));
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
    // 派生 ID 非法：非法字符（空格）、系统保留名、段尾非法、超长 64 字节。
    for (const std::string& name :
         {std::string("bad id"), std::string("dzweb"), std::string("stg_"), std::string(64, 'a')}) {
        const std::string exe = make_file(name, true);
        auto resp =
            invoke(&StrategyCtrl::create,
                   admin_req(nlohmann::json{{"exe", exe}, {"md_source", "dzmd_ctp"}}.dump()));
        expect_code(resp, drogon::k400BadRequest, "invalid strategy id", "invalid_strategy_id");
    }
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_REQUEST_STRATEGY_REGISTER).found);
}

TEST_F(StrategyControllerTest, CreateInvalidStrategyEntryReturns400) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    prime_md_source();
    const std::string exe = make_file("stg_demo", true);

    // 缺必填字段
    auto missing_exe =
        invoke(&StrategyCtrl::create, admin_req(nlohmann::json{{"md_source", "dzmd_ctp"}}.dump()));
    expect_code(missing_exe, drogon::k400BadRequest, "invalid strategy entry",
                "invalid_strategy_entry");

    // 禁止字段：name / kind / category / enabled / display_name（由 exe 派生，不得手工设置）
    for (const char* field : {"name", "kind", "category", "enabled", "display_name"}) {
        auto body = nlohmann::json{{"exe", exe}, {"md_source", "dzmd_ctp"}};
        if (field == std::string("name")) {
            body[field] = "stg_demo";
        } else if (field == std::string("kind")) {
            body[field] = "python";
        } else if (field == std::string("enabled")) {
            body[field] = true;
        } else {
            body[field] = "x";
        }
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
    const std::string missing = (dir_ / "stg_missing_exe").string();
    const std::string directory = (dir_ / "stg_dir_exe").string();
    std::filesystem::create_directories(directory);

    for (const std::string& exe : {missing, directory}) {
        auto resp =
            invoke(&StrategyCtrl::create,
                   admin_req(nlohmann::json{{"exe", exe}, {"md_source", "dzmd_ctp"}}.dump()));
        expect_code(resp, drogon::k400BadRequest, "entry not executable", "entry_not_executable");
    }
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
        auto resp =
            invoke(&StrategyCtrl::create,
                   admin_req(nlohmann::json{{"exe", exe}, {"md_source", md_source}}.dump()));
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
            admin_req(
                nlohmann::json{{"exe", py}, {"md_source", "dzmd_ctp"}, {"python", python}}.dump()));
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

    auto resp = invoke(&StrategyCtrl::create,
                       admin_req(nlohmann::json{{"exe", exe}, {"md_source", "dzmd_ctp"}}.dump()));
    expect_code(resp, drogon::k409Conflict, "strategy exists", "strategy_exists");
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_REQUEST_STRATEGY_REGISTER).found);
}

TEST_F(StrategyControllerTest, CreateDuplicateIgnoresAsciiCaseReturns409StrategyExists) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    prime_md_source();
    const std::string exe = make_file("stg_demo", true);
    // 镜像已有不同大小写的同名策略键（Stg_Demo），POST 派生 stg_demo → ASCII 小写比较命中。
    prime_process_config("Stg_Demo", strategy_entry(make_file("Stg_Demo", true), false));

    auto resp = invoke(&StrategyCtrl::create,
                       admin_req(nlohmann::json{{"exe", exe}, {"md_source", "dzmd_ctp"}}.dump()));
    expect_code(resp, drogon::k409Conflict, "strategy exists", "strategy_exists");
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_REQUEST_STRATEGY_REGISTER).found);
}

TEST_F(StrategyControllerTest, CreateSuccessReturns202AndWritesRequestFrame) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    prime_md_source();
    const std::string exe = make_file("stg_demo", true);
    const nlohmann::json body = {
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
    ASSERT_EQ(cap.payload.size(), 2u);
    EXPECT_EQ(cap.payload.at("request_id").get<int64_t>(), request_id);
    EXPECT_EQ(cap.payload.at("strategy"), body);  // strategy = 原始条目对象（原样，不含 name/kind）
    EXPECT_FALSE(cap.payload.at("strategy").contains("name"));
    EXPECT_FALSE(cap.payload.at("strategy").contains("kind"));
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
    const std::string raw = nlohmann::json{{"exe", exe}, {"md_source", "dzmd_ctp"}}.dump();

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
    const std::string raw = nlohmann::json{{"exe", exe}, {"md_source", "dzmd_ctp"}}.dump();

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

using FakeConnection = dztrader::test::FakeWebSocketConnection;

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
                                                     *md_control_, *td_control_, *process_mirror_);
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

// ============================================================================
// 策略文件只读端点（GET .../file；契约 rest §2.14，issue #1008）
// ============================================================================

TEST_F(StrategyControllerTest, FileReadAsNonAdminReturns403AdminRequiredBeforeTarget) {
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    for (const char* target : {"stg_demo", "dzmd_ctp", "stg_missing"}) {
        auto file_req = user_req();
        file_req->setParameter("kind", "bogus");
        expect_code(invoke(&StrategyCtrl::read_file, file_req, std::string(target)),
                    drogon::k403Forbidden, "admin required", "admin_required");

        auto logs_resp = invoke(&StrategyCtrl::list_logs, user_req(), std::string(target));
        expect_code(logs_resp, drogon::k403Forbidden, "admin required", "admin_required");

        auto content_req = user_req();
        content_req->setParameter("name", "../escape.log");
        expect_code(invoke(&StrategyCtrl::read_log_content, content_req, std::string(target)),
                    drogon::k403Forbidden, "admin required", "admin_required");
    }
}

TEST_F(StrategyControllerTest, FileReadUnknownOrNonStrategyReturns404StrategyNotFound) {
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    for (const char* target : {"stg_missing", "dzmd_ctp"}) {
        // 目标判定先于 kind / name 校验：缺 kind、非法 name 也回 strategy_not_found。
        expect_code(invoke(&StrategyCtrl::read_file, admin_req(), std::string(target)),
                    drogon::k404NotFound, "strategy not found", "strategy_not_found");
        expect_code(invoke(&StrategyCtrl::list_logs, admin_req(), std::string(target)),
                    drogon::k404NotFound, "strategy not found", "strategy_not_found");
        expect_code(invoke(&StrategyCtrl::read_log_content, admin_req(), std::string(target)),
                    drogon::k404NotFound, "strategy not found", "strategy_not_found");
    }
}

TEST_F(StrategyControllerTest, FileReadMissingOrInvalidKindReturns400InvalidFileKind) {
    const std::string exe = make_file("stg_demo", true);
    prime_process_config("stg_demo", strategy_entry(exe, false));

    // 缺 kind 参数
    expect_code(invoke(&StrategyCtrl::read_file, admin_req(), std::string("stg_demo")),
                drogon::k400BadRequest, "invalid file kind", "invalid_file_kind");

    for (const char* kind : {"", "bogus", "entry-source", "config_path", "entrysource"}) {
        auto req = admin_req();
        req->setParameter("kind", kind);
        expect_code(invoke(&StrategyCtrl::read_file, req, std::string("stg_demo")),
                    drogon::k400BadRequest, "invalid file kind", "invalid_file_kind");
    }
}

TEST_F(StrategyControllerTest, FileReadSuccessAndConfigEtagStableAndChanges) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\necho strategy\n");
    const std::string cfg_path = make_file_with_content("work/cfg/app.json", "{\"a\": 1}\n");
    const std::string readme_path =
        make_file_with_content("docs/readme.md", "# Demo strategy\n\nraw markdown text\n");
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", work.string()},
                         {"config_path", "cfg/app.json"},
                         {"readme_path", readme_path}});

    // entry_source = exe（允许读自身）
    auto req = admin_req();
    req->setParameter("kind", "entry_source");
    auto resp = invoke(&StrategyCtrl::read_file, req, std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    auto body = parse_body(resp);
    EXPECT_EQ(body.at("content").get<std::string>(), "#!/bin/sh\necho strategy\n");
    EXPECT_FALSE(body.at("truncated").get<bool>());
    EXPECT_FALSE(body.contains("etag"));

    // config 相对路径按 work_dir 解析；带 etag
    req = admin_req();
    req->setParameter("kind", "config");
    resp = invoke(&StrategyCtrl::read_file, req, std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    body = parse_body(resp);
    EXPECT_EQ(body.at("content").get<std::string>(), "{\"a\": 1}\n");
    EXPECT_FALSE(body.at("truncated").get<bool>());
    ASSERT_TRUE(body.contains("etag"));
    ASSERT_TRUE(body.at("etag").is_string());
    const std::string etag1 = body.at("etag").get<std::string>();
    EXPECT_FALSE(etag1.empty());

    // 同文件同 etag
    resp = invoke(&StrategyCtrl::read_file, req, std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp).at("etag").get<std::string>(), etag1);

    // 大小变化 → etag 变化
    make_file_with_content("work/cfg/app.json", "{\"a\": 2, \"long\": true}\n");
    resp = invoke(&StrategyCtrl::read_file, req, std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    body = parse_body(resp);
    EXPECT_EQ(body.at("content").get<std::string>(), "{\"a\": 2, \"long\": true}\n");
    const std::string etag2 = body.at("etag").get<std::string>();
    EXPECT_NE(etag2, etag1);

    // 同大小内容变化 → etag 仍须变化
    make_file_with_content("work/cfg/app.json", "{\"a\": 3, \"long\": true}\n");
    resp = invoke(&StrategyCtrl::read_file, req, std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    body = parse_body(resp);
    const std::string etag3 = body.at("etag").get<std::string>();
    EXPECT_NE(etag3, etag2);
    (void)cfg_path;

    // readme 绝对路径原文返回（原始 Markdown，不渲染）
    req = admin_req();
    req->setParameter("kind", "readme");
    resp = invoke(&StrategyCtrl::read_file, req, std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    body = parse_body(resp);
    EXPECT_EQ(body.at("content").get<std::string>(), "# Demo strategy\n\nraw markdown text\n");
    EXPECT_FALSE(body.at("truncated").get<bool>());
    EXPECT_FALSE(body.contains("etag"));

    // 缺 work_dir：相对 config_path 按 exe 父目录解析
    make_file_with_content("work/cfg2.json", "{\"fallback\": true}\n");
    auto no_work_dir = strategy_entry(exe, false);
    no_work_dir.erase("work_dir");
    no_work_dir["config_path"] = "cfg2.json";
    prime_process_config("stg_noworkdir", no_work_dir);
    req = admin_req();
    req->setParameter("kind", "config");
    resp = invoke(&StrategyCtrl::read_file, req, std::string("stg_noworkdir"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp).at("content").get<std::string>(), "{\"fallback\": true}\n");
}

TEST_F(StrategyControllerTest, FileReadUnregisteredAndMissingReturn404) {
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));  // 未登记 config/readme/logs

    for (const char* kind : {"config", "readme"}) {
        auto req = admin_req();
        req->setParameter("kind", kind);
        expect_code(invoke(&StrategyCtrl::read_file, req, std::string("stg_demo")),
                    drogon::k404NotFound, "file not registered", "file_not_registered");
    }
    expect_code(invoke(&StrategyCtrl::list_logs, admin_req(), std::string("stg_demo")),
                drogon::k404NotFound, "file not registered", "file_not_registered");
    auto log_req = admin_req();
    log_req->setParameter("name", "a.log");
    expect_code(invoke(&StrategyCtrl::read_log_content, log_req, std::string("stg_demo")),
                drogon::k404NotFound, "file not registered", "file_not_registered");
    // 未登记 logs_dir 先于非法 name 判定
    auto bad_log_req = admin_req();
    bad_log_req->setParameter("name", "bad");
    expect_code(invoke(&StrategyCtrl::read_log_content, bad_log_req, std::string("stg_demo")),
                drogon::k404NotFound, "file not registered", "file_not_registered");

    // null / 空串也算未登记
    prime_strategy_with("stg_demo", exe,
                        {{"config_path", nullptr}, {"readme_path", ""}, {"logs_dir", nullptr}});
    for (const char* kind : {"config", "readme"}) {
        auto req = admin_req();
        req->setParameter("kind", kind);
        expect_code(invoke(&StrategyCtrl::read_file, req, std::string("stg_demo")),
                    drogon::k404NotFound, "file not registered", "file_not_registered");
    }
    expect_code(invoke(&StrategyCtrl::list_logs, admin_req(), std::string("stg_demo")),
                drogon::k404NotFound, "file not registered", "file_not_registered");

    // 已登记但磁盘缺失 / 非普通文件
    const auto dir_target = dir_ / "readme_dir";
    std::filesystem::create_directories(dir_target);
    prime_strategy_with("stg_demo", exe,
                        {{"config_path", (dir_ / "missing.json").string()},
                         {"readme_path", (dir_ / "missing.md").string()},
                         {"logs_dir", (dir_ / "logs").string()}});
    for (const char* kind : {"config", "readme"}) {
        auto req = admin_req();
        req->setParameter("kind", kind);
        expect_code(invoke(&StrategyCtrl::read_file, req, std::string("stg_demo")),
                    drogon::k404NotFound, "file not found", "file_not_found");
    }
    prime_strategy_with("stg_demo", exe, {{"readme_path", dir_target.string()}});
    auto readme_req = admin_req();
    readme_req->setParameter("kind", "readme");
    expect_code(invoke(&StrategyCtrl::read_file, readme_req, std::string("stg_demo")),
                drogon::k404NotFound, "file not found", "file_not_found");

    // entry_source 缺失
    auto missing_exe = strategy_entry(exe, false);
    missing_exe["exe"] = (dir_ / "missing_exe").string();
    prime_process_config("stg_missing_exe", missing_exe);
    auto exe_req = admin_req();
    exe_req->setParameter("kind", "entry_source");
    expect_code(invoke(&StrategyCtrl::read_file, exe_req, std::string("stg_missing_exe")),
                drogon::k404NotFound, "file not found", "file_not_found");

    // entry_source 未登记（exe 字段为空串）→ file_not_registered
    auto no_exe_entry = strategy_entry(exe, false);
    no_exe_entry["exe"] = "";
    prime_process_config("stg_no_exe", no_exe_entry);
    exe_req = admin_req();
    exe_req->setParameter("kind", "entry_source");
    expect_code(invoke(&StrategyCtrl::read_file, exe_req, std::string("stg_no_exe")),
                drogon::k404NotFound, "file not registered", "file_not_registered");

    // 已登记 logs_dir：缺失 .log / 目录名伪装 .log → log_not_found
    const auto logs = dir_ / "logs";
    std::filesystem::create_directories(logs / "dir.log");
    prime_strategy_with("stg_demo", exe, {{"logs_dir", logs.string()}});
    for (const char* name : {"absent.log", "dir.log"}) {
        auto req = admin_req();
        req->setParameter("name", name);
        expect_code(invoke(&StrategyCtrl::read_log_content, req, std::string("stg_demo")),
                    drogon::k404NotFound, "log not found", "log_not_found");
    }
}

TEST_F(StrategyControllerTest, FileReadForbiddenForDotDotSystemConfigAndEntryAlias) {
    const auto work = dir_ / "work";
    std::filesystem::create_directories(work);
    const std::string exe = make_file_with_content("work/stg_demo", "exe");
    make_file_with_content("work/ok.json", "{}");
    const auto configs = dztrader::paths::configs();
    prime_md_source();

    // 原始登记串含 .. 成分（即使规范化后仍在 work_dir 内）
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", work.string()}, {"config_path", "sub/../ok.json"}});
    auto req = admin_req();
    req->setParameter("kind", "config");
    expect_code(invoke(&StrategyCtrl::read_file, req, std::string("stg_demo")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");

    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", work.string()}, {"readme_path", "sub/../ok.json"}});
    req = admin_req();
    req->setParameter("kind", "readme");
    expect_code(invoke(&StrategyCtrl::read_file, req, std::string("stg_demo")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");

    // 系统配置文件 / 系统配置目录内任意文件（不依赖存在性，也不创建文件）
    for (const char* sys_file : {"dztraderd.json", "webui.json", "other_strategy.json"}) {
        const std::string sys_path = (configs / sys_file).string();
        prime_strategy_with("stg_demo", exe, {{"config_path", sys_path}});
        req = admin_req();
        req->setParameter("kind", "config");
        expect_code(invoke(&StrategyCtrl::read_file, req, std::string("stg_demo")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
        prime_strategy_with("stg_demo", exe, {{"readme_path", sys_path}});
        req = admin_req();
        req->setParameter("kind", "readme");
        expect_code(invoke(&StrategyCtrl::read_file, req, std::string("stg_demo")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
    }
    // entry_source 的 exe 落在系统配置目录同样 403
    prime_strategy_with("stg_sys_exe", (configs / "dztraderd.json").string());
    req = admin_req();
    req->setParameter("kind", "entry_source");
    expect_code(invoke(&StrategyCtrl::read_file, req, std::string("stg_sys_exe")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");

    // config/readme 规范化后等于入口文件 exe → 403
    prime_strategy_with(
        "stg_demo", exe,
        {{"work_dir", work.string()}, {"config_path", exe}, {"readme_path", "stg_demo"}});
    for (const char* kind : {"config", "readme"}) {
        req = admin_req();
        req->setParameter("kind", kind);
        expect_code(invoke(&StrategyCtrl::read_file, req, std::string("stg_demo")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
    }

    // logs_dir 指向系统配置目录 / 含 .. / 等于入口文件 → 403
    prime_strategy_with("stg_demo", exe, {{"logs_dir", configs.string()}});
    expect_code(invoke(&StrategyCtrl::list_logs, admin_req(), std::string("stg_demo")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
    auto log_req = admin_req();
    log_req->setParameter("name", "a.log");
    expect_code(invoke(&StrategyCtrl::read_log_content, log_req, std::string("stg_demo")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");

    prime_strategy_with(
        "stg_demo", exe,
        {{"work_dir", work.string()}, {"logs_dir", work.string() + "/sub/../logs"}});
    expect_code(invoke(&StrategyCtrl::list_logs, admin_req(), std::string("stg_demo")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");

    prime_strategy_with("stg_demo", exe, {{"logs_dir", exe}});
    expect_code(invoke(&StrategyCtrl::list_logs, admin_req(), std::string("stg_demo")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");

#if !defined(_WIN32)
    // 符号链接规范化后命中入口文件 / 系统配置文件 → 403
    std::filesystem::create_symlink(exe, work / "alias_link.json");
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", work.string()}, {"config_path", "alias_link.json"}});
    req = admin_req();
    req->setParameter("kind", "config");
    expect_code(invoke(&StrategyCtrl::read_file, req, std::string("stg_demo")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");

    std::filesystem::create_symlink(configs / "webui.json", work / "sys_link.json");
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", work.string()}, {"config_path", "sys_link.json"}});
    req = admin_req();
    req->setParameter("kind", "config");
    expect_code(invoke(&StrategyCtrl::read_file, req, std::string("stg_demo")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
#endif
}

TEST_F(StrategyControllerTest, FileReadOneMiBlimitTruncatesOrRejectsConfig) {
    constexpr std::size_t kLimit = 1024 * 1024;
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();

    // 恰好 1 MiB：不截断
    const std::string exact(kLimit, 'R');
    prime_strategy_with("stg_demo", exe,
                        {{"readme_path", make_file_with_content("exact.md", exact)}});
    auto req = admin_req();
    req->setParameter("kind", "readme");
    auto resp = invoke(&StrategyCtrl::read_file, req, std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    auto body = parse_body(resp);
    EXPECT_FALSE(body.at("truncated").get<bool>());
    EXPECT_EQ(body.at("content").get<std::string>().size(), kLimit);

    const std::string exact_exe_path =
        make_file_with_content("exact_exe", std::string(kLimit, 'E'));
    prime_strategy_with("stg_demo", exact_exe_path);
    req = admin_req();
    req->setParameter("kind", "entry_source");
    resp = invoke(&StrategyCtrl::read_file, req, std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_FALSE(parse_body(resp).at("truncated").get<bool>());
    EXPECT_EQ(parse_body(resp).at("content").get<std::string>().size(), kLimit);

    prime_strategy_with(
        "stg_demo", exe,
        {{"config_path", make_file_with_content("exact.json", std::string(kLimit, 'C'))}});
    req = admin_req();
    req->setParameter("kind", "config");
    resp = invoke(&StrategyCtrl::read_file, req, std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    body = parse_body(resp);
    EXPECT_FALSE(body.at("truncated").get<bool>());
    EXPECT_EQ(body.at("content").get<std::string>().size(), kLimit);
    EXPECT_TRUE(body.contains("etag"));

    // readme / entry_source 超过 1 MiB：截断为前 1 MiB，truncated=true
    const std::string over_readme = std::string(kLimit + 17, 'T');
    prime_strategy_with("stg_demo", exe,
                        {{"readme_path", make_file_with_content("over.md", over_readme)}});
    req = admin_req();
    req->setParameter("kind", "readme");
    resp = invoke(&StrategyCtrl::read_file, req, std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    body = parse_body(resp);
    EXPECT_TRUE(body.at("truncated").get<bool>());
    const std::string readme_content = body.at("content").get<std::string>();
    ASSERT_EQ(readme_content.size(), kLimit);
    EXPECT_EQ(std::memcmp(readme_content.data(), over_readme.data(), kLimit), 0);

    const std::string over_exe = std::string(kLimit + 3, 'X');
    prime_strategy_with("stg_demo", make_file_with_content("over_exe", over_exe));
    req = admin_req();
    req->setParameter("kind", "entry_source");
    resp = invoke(&StrategyCtrl::read_file, req, std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    body = parse_body(resp);
    EXPECT_TRUE(body.at("truncated").get<bool>());
    const std::string exe_content = body.at("content").get<std::string>();
    ASSERT_EQ(exe_content.size(), kLimit);
    EXPECT_EQ(std::memcmp(exe_content.data(), over_exe.data(), kLimit), 0);

    // kind=config 超 1 MiB：413 config_too_large，不得截断
    prime_strategy_with(
        "stg_demo", exe,
        {{"config_path", make_file_with_content("over.json", std::string(kLimit + 1, 'D'))}});
    req = admin_req();
    req->setParameter("kind", "config");
    resp = invoke(&StrategyCtrl::read_file, req, std::string("stg_demo"));
    expect_code(resp, drogon::k413RequestEntityTooLarge, "config too large", "config_too_large");
    EXPECT_FALSE(parse_body(resp).contains("content"));
}

// ============================================================================
// 策略日志端点（GET .../logs 与 .../logs/content；契约 rest §2.14，issue #1008）
// ============================================================================

TEST_F(StrategyControllerTest, ListLogsReturnsOnlyRegularLogFilesSortedWithFields) {
    const std::string exe = make_file("stg_demo", true);
    const auto logs = dir_ / "logs";
    std::filesystem::create_directories(logs);
    make_file_with_content("logs/b.log", "bbb");
    make_file_with_content("logs/a.log", "a");
    make_file_with_content("logs/c.txt", "not a log");
    make_file_with_content("logs/d.log.bak", "not a log");
    std::filesystem::create_directories(logs / "sub.log");
#if !defined(_WIN32)
    make_file_with_content("outside.log", "outside");
    std::filesystem::create_symlink(dir_ / "outside.log", logs / "link.log");
#endif
    prime_strategy_with("stg_demo", exe, {{"logs_dir", logs.string()}});

    auto resp = invoke(&StrategyCtrl::list_logs, admin_req(), std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    ASSERT_TRUE(body.contains("items"));
    const auto& items = body.at("items");
    ASSERT_TRUE(items.is_array());
    ASSERT_EQ(items.size(), 2u);
    EXPECT_EQ(items[0].at("name").get<std::string>(), "a.log");
    EXPECT_EQ(items[1].at("name").get<std::string>(), "b.log");

    const std::regex mtime_shape(R"(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(\.\d+)?)");
    for (std::size_t i = 0; i < items.size(); ++i) {
        const auto& item = items[i];
        ASSERT_TRUE(item.contains("name"));
        ASSERT_TRUE(item.contains("size"));
        ASSERT_TRUE(item.contains("mtime"));
        EXPECT_TRUE(item.at("size").is_number_integer());
        ASSERT_TRUE(item.at("mtime").is_string());
        EXPECT_TRUE(std::regex_match(item.at("mtime").get<std::string>(), mtime_shape));
    }
    EXPECT_EQ(items[0].at("size").get<std::size_t>(), 1u);
    EXPECT_EQ(items[1].at("size").get<std::size_t>(), 3u);

    // 空目录 → items: []
    const auto empty = dir_ / "empty_logs";
    std::filesystem::create_directories(empty);
    prime_strategy_with("stg_demo", exe, {{"logs_dir", empty.string()}});
    resp = invoke(&StrategyCtrl::list_logs, admin_req(), std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto empty_body = parse_body(resp);
    ASSERT_TRUE(empty_body.contains("items"));
    EXPECT_TRUE(empty_body.at("items").is_array());
    EXPECT_TRUE(empty_body.at("items").empty());
}

TEST_F(StrategyControllerTest, ReadLogContentSuccessAndOneMiBTruncation) {
    constexpr std::size_t kLimit = 1024 * 1024;
    const std::string exe = make_file("stg_demo", true);
    const auto logs = dir_ / "logs";
    std::filesystem::create_directories(logs);
    make_file_with_content("logs/a.log", "line1\nline2\n");
    make_file_with_content("logs/exact.log", std::string(kLimit, 'E'));
    const std::string over_log = std::string(kLimit + 5, 'B');
    make_file_with_content("logs/big.log", over_log);
    prime_strategy_with("stg_demo", exe, {{"logs_dir", logs.string()}});

    auto req = admin_req();
    req->setParameter("name", "a.log");
    auto resp = invoke(&StrategyCtrl::read_log_content, req, std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    auto body = parse_body(resp);
    EXPECT_EQ(body.at("content").get<std::string>(), "line1\nline2\n");
    EXPECT_FALSE(body.at("truncated").get<bool>());
    EXPECT_FALSE(body.contains("etag"));

    req = admin_req();
    req->setParameter("name", "exact.log");
    resp = invoke(&StrategyCtrl::read_log_content, req, std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    body = parse_body(resp);
    EXPECT_FALSE(body.at("truncated").get<bool>());
    EXPECT_EQ(body.at("content").get<std::string>().size(), kLimit);

    req = admin_req();
    req->setParameter("name", "big.log");
    resp = invoke(&StrategyCtrl::read_log_content, req, std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    body = parse_body(resp);
    EXPECT_TRUE(body.at("truncated").get<bool>());
    const std::string content = body.at("content").get<std::string>();
    ASSERT_EQ(content.size(), kLimit);
    EXPECT_EQ(std::memcmp(content.data(), over_log.data(), kLimit), 0);
}

TEST_F(StrategyControllerTest, ListAndReadLogsResolveRelativeLogsDirAgainstWorkDirAndExeParent) {
    // 带 work_dir：相对 logs_dir 按 work_dir 解析
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "exe");
    make_file_with_content("work/logs/app.log", "work log content\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}, {"logs_dir", "logs"}});
    auto resp = invoke(&StrategyCtrl::list_logs, admin_req(), std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    ASSERT_EQ(body.at("items").size(), 1u);
    EXPECT_EQ(body.at("items")[0].at("name").get<std::string>(), "app.log");
    auto req = admin_req();
    req->setParameter("name", "app.log");
    resp = invoke(&StrategyCtrl::read_log_content, req, std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto content_body = parse_body(resp);
    EXPECT_EQ(content_body.at("content").get<std::string>(), "work log content\n");
    EXPECT_FALSE(content_body.at("truncated").get<bool>());

    // 缺 work_dir：相对 logs_dir 按 exe 父目录解析
    const auto work2 = dir_ / "work2";
    const std::string exe2 = make_file_with_content("work2/stg_demo2", "exe");
    make_file_with_content("work2/logs/fallback.log", "fallback content\n");
    auto entry = strategy_entry(exe2, false);
    entry.erase("work_dir");
    entry["logs_dir"] = "logs";
    prime_process_config("stg_demo2", entry);
    resp = invoke(&StrategyCtrl::list_logs, admin_req(), std::string("stg_demo2"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body2 = parse_body(resp);
    ASSERT_EQ(body2.at("items").size(), 1u);
    EXPECT_EQ(body2.at("items")[0].at("name").get<std::string>(), "fallback.log");
    req = admin_req();
    req->setParameter("name", "fallback.log");
    resp = invoke(&StrategyCtrl::read_log_content, req, std::string("stg_demo2"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp).at("content").get<std::string>(), "fallback content\n");
}

TEST_F(StrategyControllerTest, ReadLogContentInvalidNamesReturn400InvalidLogName) {
    const std::string exe = make_file("stg_demo", true);
    const auto logs = dir_ / "logs";
    std::filesystem::create_directories(logs);
    prime_strategy_with("stg_demo", exe, {{"logs_dir", logs.string()}});

    // 缺 name 参数
    expect_code(invoke(&StrategyCtrl::read_log_content, admin_req(), std::string("stg_demo")),
                drogon::k400BadRequest, "invalid log name", "invalid_log_name");

    const std::vector<std::string> bad_names = {
        "", ".", "..", "a/b.log", "a\\b.log", "a.txt", "noext", std::string("n\0.log", 6)};
    for (const std::string& name : bad_names) {
        auto req = admin_req();
        req->setParameter("name", name);
        expect_code(invoke(&StrategyCtrl::read_log_content, req, std::string("stg_demo")),
                    drogon::k400BadRequest, "invalid log name", "invalid_log_name");
    }
}

#if !defined(_WIN32)
TEST_F(StrategyControllerTest, ReadLogContentSymlinkEscapeReturns403FileForbidden) {
    const std::string exe = make_file("stg_demo", true);
    const auto logs = dir_ / "logs";
    std::filesystem::create_directories(logs);
    const std::string outside = make_file_with_content("outside/secret.log", "secret");
    const auto configs = dztrader::paths::configs();
    std::error_code ec;
    std::filesystem::create_symlink(outside, logs / "escape.log", ec);
    ASSERT_FALSE(ec);
    std::filesystem::create_symlink(dir_ / "outside" / "missing.log", logs / "dangling.log", ec);
    ASSERT_FALSE(ec);
    std::filesystem::create_symlink(configs / "dztraderd.json", logs / "sys.log", ec);
    ASSERT_FALSE(ec);
    prime_strategy_with("stg_demo", exe, {{"logs_dir", logs.string()}});

    for (const char* name : {"escape.log", "dangling.log", "sys.log"}) {
        auto req = admin_req();
        req->setParameter("name", name);
        expect_code(invoke(&StrategyCtrl::read_log_content, req, std::string("stg_demo")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
    }

    // 即使目标仍在 logs_dir 内，规范化后等于入口文件 exe → 403
    const std::string inner_exe = make_file_with_content("logs/stg_exe", "exe");
    std::filesystem::create_symlink(inner_exe, logs / "exe_link.log", ec);
    ASSERT_FALSE(ec);
    prime_strategy_with("stg_demo", inner_exe, {{"logs_dir", logs.string()}});
    auto req = admin_req();
    req->setParameter("name", "exe_link.log");
    expect_code(invoke(&StrategyCtrl::read_log_content, req, std::string("stg_demo")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
}
#endif

// ============================================================================
// 策略配置保存端点（PUT .../config；契约 rest §2.14，issue #1009）
// ============================================================================

/// 组装 PUT 配置保存请求体：`{"content": <content>, "etag": <etag>}`。
static std::string save_body(const std::string& content, const std::string& etag) {
    return nlohmann::json{{"content", content}, {"etag", etag}}.dump();
}

/// 读取磁盘文件全部字节（断言「拒绝时文件内容未变」用）。
static std::string read_disk_bytes(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

/// 目录直接子项文件名列表（断言原子写无临时文件残留用）。
static std::vector<std::string> list_dir_names(const std::filesystem::path& path) {
    std::vector<std::string> names;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(path, ec), end; !ec && it != end;
         it.increment(ec)) {
        names.push_back(it->path().filename().string());
    }
    std::sort(names.begin(), names.end());
    return names;
}

/// 经读取路径取当前配置 etag（与保存端点的乐观并发基准同源）。
static std::string disk_config_etag(const std::string& path) {
    const auto read = read_strategy_file(path, StrategyFileKind::Config);
    return read.status == StrategyFileReadStatus::Ok ? read.etag : std::string();
}

static void expect_invalid_config_syntax(const drogon::HttpResponsePtr& resp,
                                         int expected_line,
                                         int expected_column) {
    ASSERT_NE(resp.get(), nullptr);
    ASSERT_EQ(resp->getStatusCode(), drogon::k400BadRequest);
    const auto body = nlohmann::json::parse(resp->getBody());
    EXPECT_EQ(body.value("code", std::string()), "invalid_config_syntax");
    const std::string error = body.value("error", std::string());
    ASSERT_FALSE(error.empty());
    EXPECT_GE(static_cast<unsigned char>(error.front()), 'a');
    EXPECT_LE(static_cast<unsigned char>(error.front()), 'z');
    EXPECT_NE(error.back(), '.');
    ASSERT_TRUE(body.contains("line"));
    ASSERT_TRUE(body.contains("column"));
    EXPECT_EQ(body.at("line").get<int>(), expected_line);
    EXPECT_EQ(body.at("column").get<int>(), expected_column);
}

TEST_F(StrategyControllerTest, SaveConfigAsNonAdminReturns403BeforeTargetAndBody) {
    const std::string exe = make_file("stg_demo", true);
    const std::string cfg = make_file_with_content("work/cfg/app.json", "{\"old\": true}\n");
    prime_md_source();
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", (dir_ / "work").string()}, {"config_path", cfg}});
    const std::string original = read_disk_bytes(cfg);

    for (const char* target : {"stg_demo", "dzmd_ctp", "stg_missing"}) {
        // 非 admin 先于目标判定与 body 解析（此处 body 为非法 JSON）。
        expect_code(invoke(&StrategyCtrl::save_config, user_req("{bad"), std::string(target)),
                    drogon::k403Forbidden, "admin required", "admin_required");
    }
    EXPECT_EQ(read_disk_bytes(cfg), original);
}

TEST_F(StrategyControllerTest, SaveConfigUnknownOrNonStrategyReturns404BeforeBody) {
    const std::string exe = make_file("stg_demo", true);
    const std::string cfg = make_file_with_content("work/cfg/app.json", "{\"old\": true}\n");
    prime_md_source();
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", (dir_ / "work").string()}, {"config_path", cfg}});
    const std::string original = read_disk_bytes(cfg);

    for (const char* target : {"stg_missing", "dzmd_ctp"}) {
        // 非法 JSON 也先命中 404，证明目标判定先于 body 解析。
        expect_code(invoke(&StrategyCtrl::save_config, admin_req("{bad"), std::string(target)),
                    drogon::k404NotFound, "strategy not found", "strategy_not_found");
    }
    EXPECT_EQ(read_disk_bytes(cfg), original);
}

TEST_F(StrategyControllerTest, SaveConfigBodyValidationReturns400) {
    const std::string exe = make_file("stg_demo", true);
    const std::string cfg = make_file_with_content("work/cfg/app.json", "{\"old\": true}\n");
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", (dir_ / "work").string()}, {"config_path", cfg}});
    const std::string original = read_disk_bytes(cfg);

    // 非法 JSON。
    expect_code(invoke(&StrategyCtrl::save_config, admin_req("{bad"), std::string("stg_demo")),
                drogon::k400BadRequest, "invalid json", "invalid_json");

    // 非对象 / 缺字段 / 类型错误。
    const std::vector<std::string> bad_bodies = {
        "[1, 2]",
        "\"text\"",
        "42",
        nlohmann::json{{"etag", "x"}}.dump(),
        nlohmann::json{{"content", "{}"}}.dump(),
        nlohmann::json{{"content", 1}, {"etag", "x"}}.dump(),
        nlohmann::json{{"content", "{}"}, {"etag", 2}}.dump(),
        nlohmann::json{{"content", nullptr}, {"etag", "x"}}.dump(),
        nlohmann::json{{"content", "{}"}, {"etag", nullptr}}.dump(),
    };
    for (const std::string& body : bad_bodies) {
        expect_code(invoke(&StrategyCtrl::save_config, admin_req(body), std::string("stg_demo")),
                    drogon::k400BadRequest, "bad request", "invalid_body");
    }
    EXPECT_EQ(read_disk_bytes(cfg), original);
    EXPECT_EQ(list_dir_names(dir_ / "work" / "cfg"), std::vector<std::string>{"app.json"});
}

TEST_F(StrategyControllerTest, SaveConfigUnregisteredOrMissingTargetReturns404) {
    const std::string exe = make_file("stg_demo", true);
    prime_strategy_with("stg_demo", exe);
    const std::string body = save_body("{\"a\": 1}\n", "whatever");

    expect_code(invoke(&StrategyCtrl::save_config, admin_req(body), std::string("stg_demo")),
                drogon::k404NotFound, "file not registered", "file_not_registered");

    const auto missing = dir_ / "work" / "cfg" / "missing.json";
    prime_strategy_with("stg_demo", exe, {{"config_path", missing.string()}});
    expect_code(invoke(&StrategyCtrl::save_config, admin_req(body), std::string("stg_demo")),
                drogon::k404NotFound, "file not found", "file_not_found");
    EXPECT_FALSE(std::filesystem::exists(missing));
}

TEST_F(StrategyControllerTest, SaveConfigForbiddenTargetsReturn403AndLeaveFilesUntouched) {
    const auto work = dir_ / "work";
    std::filesystem::create_directories(work);
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\necho strategy\n");
    const std::string ok_json = make_file_with_content("work/ok.json", "{\"ok\": true}\n");
    const std::string exe_original = read_disk_bytes(exe);
    const std::string ok_original = read_disk_bytes(ok_json);
    const std::string body = save_body("{\"new\": true}\n", "whatever");
    const auto configs = dztrader::paths::configs();

    // 原始登记串含 `..` 成分（即使规范化后仍在 work_dir 内）。
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", work.string()}, {"config_path", "sub/../ok.json"}});
    expect_code(invoke(&StrategyCtrl::save_config, admin_req(body), std::string("stg_demo")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
    EXPECT_EQ(read_disk_bytes(ok_json), ok_original);

    // config_path 等于入口文件。
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}, {"config_path", exe}});
    expect_code(invoke(&StrategyCtrl::save_config, admin_req(body), std::string("stg_demo")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
    EXPECT_EQ(read_disk_bytes(exe), exe_original);

    // 系统配置文件 / 系统配置目录内路径（不依赖存在性，也不创建文件）。
    for (const char* sys_file : {"dztraderd.json", "webui.json", "other_strategy.json"}) {
        prime_strategy_with("stg_demo", exe, {{"config_path", (configs / sys_file).string()}});
        expect_code(invoke(&StrategyCtrl::save_config, admin_req(body), std::string("stg_demo")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
    }
    EXPECT_EQ(read_disk_bytes(exe), exe_original);
    EXPECT_EQ(read_disk_bytes(ok_json), ok_original);
    EXPECT_EQ(list_dir_names(work), (std::vector<std::string>{"ok.json", "stg_demo"}));
}

TEST_F(StrategyControllerTest, SaveConfigEditableConditionRejectsRunningAndRestartPending) {
    const std::string exe = make_file("stg_demo", true);
    const std::string cfg = make_file_with_content("work/cfg/app.json", "{\"old\": true}\n");
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", (dir_ / "work").string()}, {"config_path", cfg}});
    const std::string original = read_disk_bytes(cfg);
    const std::string etag = disk_config_etag(cfg);
    ASSERT_FALSE(etag.empty());
    const std::string new_content = "{\"new\": true}\n";

    // Starting / Running / Stopping → 409 strategy_running，文件不变。
    for (const char* state : {"Starting", "Running", "Stopping"}) {
        set_status_json("stg_demo", nlohmann::json{{"state", state}, {"restart_pending", false}});
        expect_code(invoke(&StrategyCtrl::save_config, admin_req(save_body(new_content, etag)),
                           std::string("stg_demo")),
                    drogon::k409Conflict, "strategy running", "strategy_running");
        EXPECT_EQ(read_disk_bytes(cfg), original);
    }

    // enabled=true && Stopped → 409 strategy_running。
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    prime_strategy_with(
        "stg_demo", exe,
        {{"work_dir", (dir_ / "work").string()}, {"config_path", cfg}, {"enabled", true}});
    expect_code(invoke(&StrategyCtrl::save_config, admin_req(save_body(new_content, etag)),
                       std::string("stg_demo")),
                drogon::k409Conflict, "strategy running", "strategy_running");
    EXPECT_EQ(read_disk_bytes(cfg), original);

    // restart_pending=true 优先：Crashed 与 Running 均报 409 restart_pending。
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", (dir_ / "work").string()}, {"config_path", cfg}});
    for (const char* state : {"Crashed", "Running"}) {
        set_status_json("stg_demo", nlohmann::json{{"state", state}, {"restart_pending", true}});
        expect_code(invoke(&StrategyCtrl::save_config, admin_req(save_body(new_content, etag)),
                           std::string("stg_demo")),
                    drogon::k409Conflict, "restart pending", "restart_pending");
        EXPECT_EQ(read_disk_bytes(cfg), original);
    }
    EXPECT_EQ(list_dir_names(dir_ / "work" / "cfg"), std::vector<std::string>{"app.json"});
}

TEST_F(StrategyControllerTest, SaveConfigAllowedWhenCrashedOrStoppedAndDefaultStatus) {
    const std::string exe = make_file("stg_demo", true);

    // Crashed && restart_pending=false → 允许。
    const std::string cfg1 = make_file_with_content("work/cfg1/app.json", "{\"old\": true}\n");
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", (dir_ / "work").string()}, {"config_path", cfg1}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Crashed"}, {"restart_pending", false}});
    auto resp = invoke(&StrategyCtrl::save_config,
                       admin_req(save_body("{\"new\": 1}\n", disk_config_etag(cfg1))),
                       std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(read_disk_bytes(cfg1), "{\"new\": 1}\n");

    // 状态镜像缺条目（默认 Stopped / restart_pending=false）+ enabled=false → 允许。
    const std::string cfg2 = make_file_with_content("work/cfg2/app.json", "{\"old\": true}\n");
    prime_strategy_with("stg_stopped", exe,
                        {{"work_dir", (dir_ / "work").string()}, {"config_path", cfg2}});
    resp = invoke(&StrategyCtrl::save_config,
                  admin_req(save_body("{\"new\": 2}\n", disk_config_etag(cfg2))),
                  std::string("stg_stopped"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(read_disk_bytes(cfg2), "{\"new\": 2}\n");

    // 显式 enabled=false && state=Stopped → 允许。
    const std::string cfg3 = make_file_with_content("work/cfg3/app.json", "{\"old\": true}\n");
    prime_strategy_with("stg_explicit", exe,
                        {{"work_dir", (dir_ / "work").string()}, {"config_path", cfg3}});
    set_status_json("stg_explicit",
                    nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    resp = invoke(&StrategyCtrl::save_config,
                  admin_req(save_body("{\"new\": 3}\n", disk_config_etag(cfg3))),
                  std::string("stg_explicit"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(read_disk_bytes(cfg3), "{\"new\": 3}\n");

    // 状态字段类型错（state 非 string / restart_pending 非 boolean）按默认 Stopped/false。
    const std::string cfg4 = make_file_with_content("work/cfg4/app.json", "{\"old\": true}\n");
    prime_strategy_with("stg_malformed_status", exe,
                        {{"work_dir", (dir_ / "work").string()}, {"config_path", cfg4}});
    set_status_json("stg_malformed_status",
                    nlohmann::json{{"state", 123}, {"restart_pending", "yes"}});
    resp = invoke(&StrategyCtrl::save_config,
                  admin_req(save_body("{\"new\": 4}\n", disk_config_etag(cfg4))),
                  std::string("stg_malformed_status"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(read_disk_bytes(cfg4), "{\"new\": 4}\n");
}

TEST_F(StrategyControllerTest, SaveConfigEtagConflictAndCheckOrdering) {
    const std::string exe = make_file("stg_demo", true);
    const std::string cfg = make_file_with_content("work/cfg/app.json", "{\"old\": true}\n");
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", (dir_ / "work").string()}, {"config_path", cfg}});
    const std::string original = read_disk_bytes(cfg);
    const std::string etag = disk_config_etag(cfg);
    ASSERT_FALSE(etag.empty());

    // etag 不匹配 → 409 etag_mismatch，文件不变。
    expect_code(
        invoke(&StrategyCtrl::save_config, admin_req(save_body("{\"new\": true}\n", "stale-etag")),
               std::string("stg_demo")),
        drogon::k409Conflict, "etag mismatch", "etag_mismatch");
    EXPECT_EQ(read_disk_bytes(cfg), original);

    // 运行中 + 错 etag + 语法错 → 先报 409 strategy_running（可编辑判定先于 etag / 内容校验）。
    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}, {"restart_pending", false}});
    expect_code(invoke(&StrategyCtrl::save_config, admin_req(save_body("{bad", "stale-etag")),
                       std::string("stg_demo")),
                drogon::k409Conflict, "strategy running", "strategy_running");
    EXPECT_EQ(read_disk_bytes(cfg), original);

    // restart_pending 优先于 etag 与内容校验。
    set_status_json("stg_demo", nlohmann::json{{"state", "Crashed"}, {"restart_pending", true}});
    expect_code(invoke(&StrategyCtrl::save_config, admin_req(save_body("{bad", "stale-etag")),
                       std::string("stg_demo")),
                drogon::k409Conflict, "restart pending", "restart_pending");
    EXPECT_EQ(read_disk_bytes(cfg), original);

    // 恢复可编辑：etag 匹配但语法错 → 400 invalid_config_syntax（line 3, column 1），文件不变。
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    expect_invalid_config_syntax(
        invoke(&StrategyCtrl::save_config, admin_req(save_body("{\n  \"a\": \n}", etag)),
               std::string("stg_demo")),
        3, 1);
    EXPECT_EQ(read_disk_bytes(cfg), original);
    EXPECT_EQ(list_dir_names(dir_ / "work" / "cfg"), std::vector<std::string>{"app.json"});
}

TEST_F(StrategyControllerTest, SaveConfigSuccessUpdatesDiskEtagAndAllowsSecondSave) {
    const std::string exe = make_file("stg_demo", true);
    const std::string cfg = make_file_with_content("work/cfg/app.json", "{\"old\": true}\n");
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", (dir_ / "work").string()}, {"config_path", cfg}});
    const std::string old_etag = disk_config_etag(cfg);
    ASSERT_FALSE(old_etag.empty());

    const std::string next = "{\"new\": 1}\n";
    auto resp = invoke(&StrategyCtrl::save_config, admin_req(save_body(next, old_etag)),
                       std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    EXPECT_TRUE(body.at("ok").get<bool>());
    ASSERT_TRUE(body.contains("etag"));
    ASSERT_TRUE(body.at("etag").is_string());
    const std::string new_etag = body.at("etag").get<std::string>();
    ASSERT_FALSE(new_etag.empty());
    EXPECT_NE(new_etag, old_etag);

    // 磁盘内容 == 新内容；无残留临时文件；读取路径读回同一 etag。
    EXPECT_EQ(read_disk_bytes(cfg), next);
    EXPECT_EQ(list_dir_names(dir_ / "work" / "cfg"), std::vector<std::string>{"app.json"});
    const auto read = read_strategy_file(cfg, StrategyFileKind::Config);
    ASSERT_EQ(read.status, StrategyFileReadStatus::Ok);
    EXPECT_EQ(read.content, next);
    EXPECT_EQ(read.etag, new_etag);

    // GET .../file?kind=config 也返回同一 etag 与新内容。
    auto get_req = admin_req();
    get_req->setParameter("kind", "config");
    const auto get_resp = invoke(&StrategyCtrl::read_file, get_req, std::string("stg_demo"));
    ASSERT_EQ(get_resp->getStatusCode(), drogon::k200OK);
    const auto get_body = parse_body(get_resp);
    EXPECT_EQ(get_body.at("content").get<std::string>(), next);
    EXPECT_EQ(get_body.at("etag").get<std::string>(), new_etag);

    // 用新 etag 再保存一次成功。
    const std::string next2 = "{\"new\": 2, \"more\": true}\n";
    resp = invoke(&StrategyCtrl::save_config, admin_req(save_body(next2, new_etag)),
                  std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const std::string new_etag2 = parse_body(resp).at("etag").get<std::string>();
    EXPECT_NE(new_etag2, new_etag);
    EXPECT_EQ(read_disk_bytes(cfg), next2);
    EXPECT_EQ(disk_config_etag(cfg), new_etag2);
    EXPECT_EQ(list_dir_names(dir_ / "work" / "cfg"), std::vector<std::string>{"app.json"});
}

TEST_F(StrategyControllerTest, SaveConfigSupportsAllValidatedFormats) {
    const std::string exe = make_file("stg_demo", true);
    const auto work = dir_ / "work";
    std::filesystem::create_directories(work);
    struct Case {
        const char* id;
        const char* file;
        const char* old_content;
        const char* new_content;
    };
    const std::vector<Case> cases = {
        {"fmt_json", "app.json", "{\"a\": 1}\n", "{\"a\": 2, \"b\": [1, 2]}\n"},
        {"fmt_toml", "app.toml", "a = 1\n", "a = 2\n[table]\nname = \"x\"\n"},
        {"fmt_ini", "app.ini", "[s]\nk = 1\n", "[s]\nk = 2\nflag: true\n"},
        {"fmt_yaml", "app.yaml", "key: 1\n", "key: 2\nlist:\n  - a\n"},
        {"fmt_yml", "app.yml", "key: 1\n", "key: 3\n"},
        {"fmt_txt", "app.txt", "plain\n", "plain text\nsecond line\n"},
    };
    for (const auto& c : cases) {
        const auto cfg = work / c.file;
        std::ofstream ofs(cfg, std::ios::binary | std::ios::trunc);
        ofs << c.old_content;
        ofs.close();
        prime_strategy_with(c.id, exe,
                            {{"work_dir", work.string()}, {"config_path", cfg.string()}});
        const std::string etag = disk_config_etag(cfg.string());
        ASSERT_FALSE(etag.empty()) << c.file;
        auto resp = invoke(&StrategyCtrl::save_config, admin_req(save_body(c.new_content, etag)),
                           std::string(c.id));
        ASSERT_EQ(resp->getStatusCode(), drogon::k200OK) << c.file;
        const auto body = parse_body(resp);
        ASSERT_TRUE(body.at("ok").get<bool>()) << c.file;
        EXPECT_EQ(read_disk_bytes(cfg.string()), std::string(c.new_content)) << c.file;
        EXPECT_EQ(disk_config_etag(cfg.string()), body.at("etag").get<std::string>()) << c.file;
    }
    EXPECT_EQ(list_dir_names(work), (std::vector<std::string>{"app.ini", "app.json", "app.toml",
                                                              "app.txt", "app.yaml", "app.yml"}));
}

TEST_F(StrategyControllerTest, SaveConfigInvalidSyntaxReturns400WithLineColumn) {
    const std::string exe = make_file("stg_demo", true);
    const auto work = dir_ / "work";
    std::filesystem::create_directories(work);
    struct Case {
        const char* id;
        const char* file;
        const char* invalid_content;
        int line;
        int column;
    };
    const std::vector<Case> cases = {
        {"bad_json", "bad.json", "{\n  \"a\": \n}", 3, 1},
        {"bad_toml", "bad.toml", "key =", 1, 6},
        {"bad_ini", "bad.ini", "[a] trailing", 1, 5},
        {"bad_yaml", "bad.yaml", "key: [1, 2\n", 2, 1},
    };
    for (const auto& c : cases) {
        const auto cfg = work / c.file;
        std::ofstream ofs(cfg, std::ios::binary | std::ios::trunc);
        ofs << "old\n";
        ofs.close();
        prime_strategy_with(c.id, exe,
                            {{"work_dir", work.string()}, {"config_path", cfg.string()}});
        const std::string etag = disk_config_etag(cfg.string());
        ASSERT_FALSE(etag.empty()) << c.file;
        expect_invalid_config_syntax(
            invoke(&StrategyCtrl::save_config, admin_req(save_body(c.invalid_content, etag)),
                   std::string(c.id)),
            c.line, c.column);
        EXPECT_EQ(read_disk_bytes(cfg.string()), "old\n") << c.file;
    }

    // TXT：NUL 视为二进制 → 400 invalid_config_syntax（line 1, column 2）。
    // 注：非法 UTF-8 不能作为合法 JSON 字符串传入（nlohmann 在 body 解析阶段先拒绝），
    // 因此 TXT 的非法 UTF-8 序列在 strategy_config_test.cpp 由纯函数直接覆盖。
    const auto txt = work / "bad.txt";
    std::ofstream ofs(txt, std::ios::binary | std::ios::trunc);
    ofs << "old\n";
    ofs.close();
    prime_strategy_with("bad_txt", exe,
                        {{"work_dir", work.string()}, {"config_path", txt.string()}});
    const std::string txt_etag = disk_config_etag(txt.string());
    ASSERT_FALSE(txt_etag.empty());
    expect_invalid_config_syntax(
        invoke(&StrategyCtrl::save_config, admin_req(save_body(std::string("a\0b", 3), txt_etag)),
               std::string("bad_txt")),
        1, 2);
    EXPECT_EQ(read_disk_bytes(txt.string()), "old\n");
    EXPECT_EQ(list_dir_names(work),
              (std::vector<std::string>{"bad.ini", "bad.json", "bad.toml", "bad.txt", "bad.yaml"}));
}

TEST_F(StrategyControllerTest, SaveConfigUnsupportedFormatReturns400) {
    const std::string exe = make_file("stg_demo", true);
    const auto work = dir_ / "work";
    std::filesystem::create_directories(work);
    const std::string body_with_placeholder = "{\"a\": 1}\n";

    for (const char* file : {"app.xml", "app.conf", "app_no_ext"}) {
        const auto cfg = work / file;
        std::ofstream ofs(cfg, std::ios::binary | std::ios::trunc);
        ofs << "old\n";
        ofs.close();
        prime_strategy_with("stg_demo", exe,
                            {{"work_dir", work.string()}, {"config_path", cfg.string()}});
        const std::string etag = disk_config_etag(cfg.string());
        ASSERT_FALSE(etag.empty()) << file;
        expect_code(
            invoke(&StrategyCtrl::save_config, admin_req(save_body(body_with_placeholder, etag)),
                   std::string("stg_demo")),
            drogon::k400BadRequest, "unsupported config format", "unsupported_config_format");
        EXPECT_EQ(read_disk_bytes(cfg.string()), "old\n") << file;
    }
    EXPECT_EQ(list_dir_names(work),
              (std::vector<std::string>{"app.conf", "app.xml", "app_no_ext"}));
}

TEST_F(StrategyControllerTest, SaveConfigSizeLimitsAndExactOneMiBAccepted) {
    constexpr std::size_t kLimit = kStrategyFileReadLimit;
    const std::string exe = make_file("stg_demo", true);
    const auto work = dir_ / "work";
    std::filesystem::create_directories(work);
    const auto cfg = work / "app.json";
    {
        std::ofstream ofs(cfg, std::ios::binary | std::ios::trunc);
        ofs << "{\"old\": true}\n";
    }
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", work.string()}, {"config_path", cfg.string()}});
    const std::string original = read_disk_bytes(cfg.string());
    const std::string etag = disk_config_etag(cfg.string());
    ASSERT_FALSE(etag.empty());

    // 新内容 > 1 MiB → 413 config_too_large，文件不变。
    const std::string over = std::string(kLimit + 1, ' ');
    expect_code(invoke(&StrategyCtrl::save_config, admin_req(save_body(over, etag)),
                       std::string("stg_demo")),
                drogon::k413RequestEntityTooLarge, "config too large", "config_too_large");
    EXPECT_EQ(read_disk_bytes(cfg.string()), original);

    // 正好 1 MiB 的合法 JSON 可保存（> 限值的严格语义）。
    std::string exact = "{\"a\":1}";
    exact.append(kLimit - exact.size(), ' ');
    ASSERT_EQ(exact.size(), kLimit);
    auto resp = invoke(&StrategyCtrl::save_config, admin_req(save_body(exact, etag)),
                       std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(read_disk_bytes(cfg.string()), exact);
    EXPECT_EQ(disk_config_etag(cfg.string()), parse_body(resp).at("etag").get<std::string>());
    EXPECT_EQ(list_dir_names(work), std::vector<std::string>{"app.json"});

    // 既有配置超过 1 MiB → PUT 也是 413 config_too_large（读取先于可编辑 / etag / 内容校验）。
    const auto big = work / "big.json";
    {
        std::ofstream ofs(big, std::ios::binary | std::ios::trunc);
        ofs << std::string(kLimit + 1, 'a');
    }
    prime_strategy_with("stg_big", exe,
                        {{"work_dir", work.string()}, {"config_path", big.string()}});
    expect_code(invoke(&StrategyCtrl::save_config, admin_req(save_body("{\"a\": 1}\n", "etag")),
                       std::string("stg_big")),
                drogon::k413RequestEntityTooLarge, "config too large", "config_too_large");
    EXPECT_EQ(read_disk_bytes(big.string()).size(), kLimit + 1);
    EXPECT_EQ(list_dir_names(work), (std::vector<std::string>{"app.json", "big.json"}));
}

// ============================================================================
// GET /api/strategies/{id}/console/io（admin；契约 rest §2.14「控制台历史」，#1010）
// ============================================================================

TEST_F(StrategyControllerTest, ConsoleIoNonAdminForbiddenBeforeTargetAndParams) {
    // 非 admin + 未知目标 + 非法参数：403 admin_required 先于 404 与 400。
    auto resp = invoke(&StrategyCtrl::console_io, console_io_req(false, "1", "0"),
                       std::string("stg_missing"));
    expect_code(resp, drogon::k403Forbidden, "admin required", "admin_required");

    prime_strategy_with("stg_demo", make_file("stg_demo", true));
    create_strategy_db();
    auto existing =
        invoke(&StrategyCtrl::console_io, console_io_req(false), std::string("stg_demo"));
    expect_code(existing, drogon::k403Forbidden, "admin required", "admin_required");
}

TEST_F(StrategyControllerTest, ConsoleIoUnknownOrNonStrategyTargetNotFoundBeforeParams) {
    prime_process_config("dzmd_ctp", non_strategy_entry());
    // 未知 id + 非法 limit：404 strategy_not_found 先于参数校验。
    auto missing = invoke(&StrategyCtrl::console_io, console_io_req(true, "1", "0"),
                          std::string("stg_missing"));
    expect_code(missing, drogon::k404NotFound, "strategy not found", "strategy_not_found");
    // 已注册但非策略条目同样 404（不读策略库）。
    auto non_strategy =
        invoke(&StrategyCtrl::console_io, console_io_req(true, "1", "0"), std::string("dzmd_ctp"));
    expect_code(non_strategy, drogon::k404NotFound, "strategy not found", "strategy_not_found");
    EXPECT_FALSE(std::filesystem::exists(strategy_db_path_));
}

TEST_F(StrategyControllerTest, ConsoleIoRejectsInvalidBeforeIdAndLimit) {
    prime_strategy_with("stg_demo", make_file("stg_demo", true));
    for (const char* bad : {"abc", "0", "-1", "+1", "1.5", " 1", "1 ", "9223372036854775808"}) {
        auto resp = call_console_io("stg_demo", bad, "");
        expect_code(resp, drogon::k400BadRequest, "bad request", "invalid_body");
    }
    for (const char* bad :
         {"abc", "0", "1001", "-1", "+1", "1.5", " 10", "10 ", "100000000000000000000"}) {
        auto resp = call_console_io("stg_demo", "", bad);
        expect_code(resp, drogon::k400BadRequest, "bad request", "invalid_body");
    }
    // 参数校验在查询之前：全程不得创建策略库。
    EXPECT_FALSE(std::filesystem::exists(strategy_db_path_));
}

TEST_F(StrategyControllerTest, ConsoleIoMissingDbDegradedNotFoundWithoutCreatingFile) {
    prime_strategy_with("stg_demo", make_file("stg_demo", true));
    ASSERT_FALSE(std::filesystem::exists(strategy_db_path_));

    auto resp = call_console_io("stg_demo");
    expect_console_io_degraded(resp, "not_found");
    EXPECT_FALSE(std::filesystem::exists(strategy_db_path_));

    // 合法 before_id / limit 在库缺失时同样返回降级空态，不重建库。
    auto with_params = call_console_io("stg_demo", "100", "10");
    expect_console_io_degraded(with_params, "not_found");
    EXPECT_FALSE(std::filesystem::exists(strategy_db_path_));
}

TEST_F(StrategyControllerTest, ConsoleIoReturnsDescendingItemsWithFullFieldsAndContent) {
    prime_strategy_with("stg_demo", make_file("stg_demo", true));
    create_strategy_db();

    std::string long_content = "开始 🚀 ";
    long_content.push_back('\0');
    long_content += "after-nul ";
    long_content += std::string(131072, 'x');
    long_content += " 结束";
    std::vector<StrategyIoSeed> rows = {
        {"stg_demo", "in", 1700000000100, "hello input"},
        {"stg_demo", "out", 1700000000200, long_content},
        {"stg_other", "out", 1700000000300, "other strategy"},
        {"stg_demo", "out", 1700000000400, "latest"},
    };
    std::vector<int64_t> ids;
    insert_strategy_io_rows(rows, &ids);
    ASSERT_EQ(ids.size(), 4u);

    auto resp = call_console_io("stg_demo");
    auto body = expect_console_io_available(resp);
    const auto& items = body.at("items");
    ASSERT_EQ(items.size(), 3u);
    // 倒序（最新在前）；仅按策略 ID 过滤（其他策略行不出现）。
    EXPECT_EQ(items[0].at("id").get<int64_t>(), ids[3]);
    EXPECT_EQ(items[1].at("id").get<int64_t>(), ids[1]);
    EXPECT_EQ(items[2].at("id").get<int64_t>(), ids[0]);
    for (const auto& item : items) {
        EXPECT_EQ(item.at("strategy_id").get<std::string>(), "stg_demo");
        EXPECT_NE(item.at("id").get<int64_t>(), ids[2]);
    }
    EXPECT_EQ(items[0].at("direction").get<std::string>(), "out");
    EXPECT_EQ(items[0].at("ts").get<int64_t>(), 1700000000400);
    EXPECT_EQ(items[0].at("content").get<std::string>(), "latest");
    EXPECT_EQ(items[1].at("direction").get<std::string>(), "out");
    EXPECT_EQ(items[1].at("ts").get<int64_t>(), 1700000000200);
    // 完整原文：长文本 + 内嵌 NUL + UTF-8 真实字节逐字节相等（不截断）。
    EXPECT_EQ(items[1].at("content").get<std::string>().size(), long_content.size());
    EXPECT_EQ(items[1].at("content").get<std::string>(), long_content);
    EXPECT_EQ(items[2].at("direction").get<std::string>(), "in");
    EXPECT_EQ(items[2].at("ts").get<int64_t>(), 1700000000100);
    EXPECT_EQ(items[2].at("content").get<std::string>(), "hello input");
    EXPECT_TRUE(body.at("next_cursor").is_null());
}

TEST_F(StrategyControllerTest, ConsoleIoDefaultLimitIs200AndBoundariesWork) {
    prime_strategy_with("stg_demo", make_file("stg_demo", true));
    create_strategy_db();
    std::vector<StrategyIoSeed> rows;
    rows.reserve(205);
    for (int i = 0; i < 205; ++i) {
        rows.push_back(
            StrategyIoSeed{"stg_demo", "out", 1700000000000 + i, "row " + std::to_string(i)});
    }
    std::vector<int64_t> ids;
    insert_strategy_io_rows(rows, &ids);
    ASSERT_EQ(ids.size(), 205u);

    // limit 缺省 = 200；最新在前（before_id 缺省 = 最新页）；还有更旧行 → next_cursor
    // = 本页最小 id。
    auto default_resp = call_console_io("stg_demo");
    auto default_body = expect_console_io_available(default_resp);
    const auto& default_items = default_body.at("items");
    ASSERT_EQ(default_items.size(), 200u);
    EXPECT_EQ(default_items.front().at("id").get<int64_t>(), ids.back());
    EXPECT_EQ(default_items.back().at("id").get<int64_t>(), ids[5]);
    ASSERT_TRUE(default_body.at("next_cursor").is_string());
    EXPECT_EQ(default_body.at("next_cursor").get<std::string>(), std::to_string(ids[5]));

    // limit=1 下界：只回最新一条，next_cursor 为该条 id。
    auto one_resp = call_console_io("stg_demo", "", "1");
    auto one_body = expect_console_io_available(one_resp);
    ASSERT_EQ(one_body.at("items").size(), 1u);
    EXPECT_EQ(one_body.at("items")[0].at("id").get<int64_t>(), ids.back());
    ASSERT_TRUE(one_body.at("next_cursor").is_string());
    EXPECT_EQ(one_body.at("next_cursor").get<std::string>(), std::to_string(ids.back()));

    // limit=1000 上界：全量 205 条；无更多 → next_cursor null。
    auto max_resp = call_console_io("stg_demo", "", "1000");
    auto max_body = expect_console_io_available(max_resp);
    ASSERT_EQ(max_body.at("items").size(), 205u);
    EXPECT_EQ(max_body.at("items").front().at("id").get<int64_t>(), ids.back());
    EXPECT_EQ(max_body.at("items").back().at("id").get<int64_t>(), ids.front());
    EXPECT_TRUE(max_body.at("next_cursor").is_null());

    // before_id 严格小于：before_id = 最大 id 时最新一条被排除。
    auto before_resp = call_console_io("stg_demo", std::to_string(ids.back()), "1000");
    auto before_body = expect_console_io_available(before_resp);
    ASSERT_EQ(before_body.at("items").size(), 204u);
    EXPECT_EQ(before_body.at("items").front().at("id").get<int64_t>(), ids[ids.size() - 2]);
}

TEST_F(StrategyControllerTest, ConsoleIoPaginatesWithCursorAndToleratesIdGaps) {
    prime_strategy_with("stg_demo", make_file("stg_demo", true));
    create_strategy_db();

    std::vector<StrategyIoSeed> rows;
    for (int i = 0; i < 23; ++i) {
        rows.push_back(StrategyIoSeed{"stg_demo", i % 2 == 0 ? "out" : "in", 1700000000000 + i,
                                      "row " + std::to_string(i)});
    }
    for (int i = 0; i < 3; ++i) {
        rows.push_back(
            StrategyIoSeed{"stg_other", "out", 1700000000000 + i, "other " + std::to_string(i)});
    }
    std::vector<int64_t> ids;
    insert_strategy_io_rows(rows, &ids);
    ASSERT_EQ(ids.size(), 26u);

    // 删除中间若干行制造 id 空洞（ids[3] / ids[10] / ids[11] / ids[17]）。
    const std::vector<size_t> deleted_indices = {3, 10, 11, 17};
    std::string delete_ids;
    std::vector<int64_t> remaining;
    for (size_t i = 0; i < 23; ++i) {
        if (std::find(deleted_indices.begin(), deleted_indices.end(), i) != deleted_indices.end()) {
            delete_ids += (delete_ids.empty() ? "" : ",") + std::to_string(ids[i]);
        } else {
            remaining.push_back(ids[i]);
        }
    }
    exec_sql(strategy_db_path_, "DELETE FROM strategy_io WHERE id IN (" + delete_ids + ")");
    ASSERT_EQ(remaining.size(), 19u);

    // 逐页按 next_cursor 翻完（limit=4）：无重复、无遗漏、倒序、末页 next_cursor=null。
    std::vector<int64_t> collected;
    std::string before_id;
    int pages = 0;
    while (true) {
        auto resp = call_console_io("stg_demo", before_id, "4");
        auto body = expect_console_io_available(resp);
        const auto& items = body.at("items");
        EXPECT_LE(items.size(), 4u);
        for (const auto& item : items) {
            EXPECT_EQ(item.at("strategy_id").get<std::string>(), "stg_demo");
            collected.push_back(item.at("id").get<int64_t>());
        }
        ++pages;
        if (body.at("next_cursor").is_null()) {
            break;
        }
        ASSERT_TRUE(body.at("next_cursor").is_string());
        const std::string cursor = body.at("next_cursor").get<std::string>();
        ASSERT_FALSE(cursor.empty());
        for (const char ch : cursor) {
            EXPECT_GE(ch, '0');
            EXPECT_LE(ch, '9');
        }
        ASSERT_FALSE(items.empty());
        EXPECT_EQ(cursor, std::to_string(items.back().at("id").get<int64_t>()));
        ASSERT_LT(pages, 20);
        before_id = cursor;
    }
    EXPECT_EQ(pages, 5);
    const std::vector<int64_t> expected_desc(remaining.rbegin(), remaining.rend());
    EXPECT_EQ(collected, expected_desc);
    auto sorted = collected;
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    EXPECT_EQ(sorted.size(), collected.size());

    // before_id 指向空洞 / 已存在行 / 超出最大值 / 1：条件恒为 id < before_id。
    for (const int64_t before : {ids[10], ids[18], ids[22], ids[22] + 1000, int64_t{1}}) {
        auto resp = call_console_io("stg_demo", std::to_string(before), "1000");
        auto body = expect_console_io_available(resp);
        std::vector<int64_t> expected_ids;
        for (auto it = remaining.rbegin(); it != remaining.rend(); ++it) {
            if (*it < before) {
                expected_ids.push_back(*it);
            }
        }
        std::vector<int64_t> actual_ids;
        for (const auto& item : body.at("items")) {
            actual_ids.push_back(item.at("id").get<int64_t>());
        }
        EXPECT_EQ(actual_ids, expected_ids) << "before_id=" << before;
        EXPECT_TRUE(body.at("next_cursor").is_null()) << "before_id=" << before;
    }
}

TEST_F(StrategyControllerTest, ConsoleIoSchemaMismatchDegradesWithoutRebuild) {
    prime_strategy_with("stg_demo", make_file("stg_demo", true));
    // 有效 SQLite 库但 user_version=2（版本不符）。
    exec_sql(strategy_db_path_,
             "CREATE TABLE strategy_io(id INTEGER PRIMARY KEY AUTOINCREMENT, strategy_id TEXT, "
             "direction TEXT, ts INTEGER, content TEXT); PRAGMA user_version = 2;");
    const std::string original = read_disk_bytes(strategy_db_path_.string());

    auto resp = call_console_io("stg_demo");
    expect_console_io_degraded(resp, "schema_mismatch");
    // 不重建：库文件字节不变、无改名保留备份、无伴生残留。
    EXPECT_EQ(read_disk_bytes(strategy_db_path_.string()), original);
    EXPECT_FALSE(std::filesystem::exists(strategy_db_path_.string() + "-wal"));
    EXPECT_FALSE(std::filesystem::exists(strategy_db_path_.string() + "-shm"));
    for (const auto& name : list_dir_names(dir_)) {
        EXPECT_EQ(name.find("strategy.db.old"), std::string::npos) << name;
    }
}

TEST_F(StrategyControllerTest, ConsoleIoCorruptFileDegradesOpenFailedWithoutRebuild) {
    prime_strategy_with("stg_demo", make_file("stg_demo", true));
    {
        std::ofstream ofs(strategy_db_path_, std::ios::binary | std::ios::trunc);
        ofs << "this is not a sqlite database file";
    }
    const std::string original = read_disk_bytes(strategy_db_path_.string());

    auto resp = call_console_io("stg_demo");
    expect_console_io_degraded(resp, "open_failed");
    EXPECT_EQ(read_disk_bytes(strategy_db_path_.string()), original);
    for (const auto& name : list_dir_names(dir_)) {
        EXPECT_EQ(name.find("strategy.db.old"), std::string::npos) << name;
    }
}

TEST_F(StrategyControllerTest, ConsoleIoMissingTableDegradesQueryFailed) {
    prime_strategy_with("stg_demo", make_file("stg_demo", true));
    // user_version=1 但缺 strategy_io 表：版本相符后查询失败 → query_failed。
    exec_sql(strategy_db_path_, "PRAGMA user_version = 1;");
    auto resp = call_console_io("stg_demo");
    expect_console_io_degraded(resp, "query_failed");
}

TEST_F(StrategyControllerTest, ConsoleIoBusyDegradesBusy) {
    prime_strategy_with("stg_demo", make_file("stg_demo", true));
    create_strategy_db();
    // 转成 rollback journal 并写入一行（WAL 下读者与写者可并发，无法构造 200ms 等锁）。
    exec_sql(strategy_db_path_,
             "PRAGMA journal_mode = DELETE; INSERT INTO strategy_io(strategy_id, direction, ts, "
             "content) VALUES('stg_demo', 'out', 1700000000000, 'row');");
    sqlite3* blocker = nullptr;
    ASSERT_EQ(sqlite3_open(strategy_db_path_.string().c_str(), &blocker), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(blocker, "BEGIN EXCLUSIVE", nullptr, nullptr, nullptr), SQLITE_OK);
    auto resp = call_console_io("stg_demo");
    // 先释放排他锁再做断言，避免断言中止把锁留在文件上。
    ASSERT_EQ(sqlite3_exec(blocker, "ROLLBACK", nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(blocker);
    expect_console_io_degraded(resp, "busy");
}

// ============================================================================
// GET/PUT /api/strategy-console/config（契约 rest §2.14，issue #1011）
// ============================================================================

namespace {

nlohmann::json console_config_payload() {
    return nlohmann::json{{"max_rows_per_strategy", 5000},
                          {"max_age_days", 30},
                          {"max_total_rows", 100000},
                          {"cleanup_interval_sec", 3600}};
}

}  // namespace

TEST_F(StrategyControllerTest, GetConsoleConfigAuthenticatedUsersReadMirror) {
    const auto payload = console_config_payload();
    process_mirror_->update_console_config(payload);

    // 任意已认证用户可读（非 admin 不要求 admin；JWT 认证由 advice 处理）
    auto user_resp = invoke(&StrategyCtrl::get_console_config, user_req());
    ASSERT_NE(user_resp.get(), nullptr);
    EXPECT_EQ(user_resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(user_resp), payload);

    auto admin_resp = invoke(&StrategyCtrl::get_console_config, admin_req());
    EXPECT_EQ(admin_resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(admin_resp), payload);

    // handler 不做角色/属性判断（认证由 JWT advice 处理，与 list 同口径）
    auto no_attr = invoke(&StrategyCtrl::get_console_config, drogon::HttpRequest::newHttpRequest());
    EXPECT_EQ(no_attr->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(no_attr), payload);
}

TEST_F(StrategyControllerTest, GetConsoleConfigMirrorNotReadyReturns503WithoutCode) {
    expect_no_code(invoke(&StrategyCtrl::get_console_config, user_req()),
                   drogon::k503ServiceUnavailable, "strategy console config not available");

    // 非对象镜像内容同样按未就绪处理（防御性：不把脏数据当四字段对象返回）
    mirror_store_->update("dztraderd", "strategy_console_config", nlohmann::json::array({1, 2}));
    expect_no_code(invoke(&StrategyCtrl::get_console_config, admin_req()),
                   drogon::k503ServiceUnavailable, "strategy console config not available");
}

TEST_F(StrategyControllerTest, PutConsoleConfigNonAdminReturns403BeforeBodyAndNoFrame) {
    ReadyShmFixture shm;
    use_ready_shm(shm);

    // 非 admin 先于 body 解析：非法 JSON 与合法 body 都回 403 admin_required
    expect_code(invoke(&StrategyCtrl::put_console_config, user_req("{bad")), drogon::k403Forbidden,
                "admin required", "admin_required");
    expect_code(
        invoke(&StrategyCtrl::put_console_config, user_req(console_config_payload().dump())),
        drogon::k403Forbidden, "admin required", "admin_required");
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_SET_STRATEGY_CONSOLE_CONFIG).found);
}

TEST_F(StrategyControllerTest, PutConsoleConfigInvalidJsonAndNonObjectReturn400) {
    ReadyShmFixture shm;
    use_ready_shm(shm);

    expect_code(invoke(&StrategyCtrl::put_console_config, admin_req("{not json")),
                drogon::k400BadRequest, "invalid json", "invalid_json");
    for (const char* raw : {"[1, 2]", "\"text\"", "42", "null", "true"}) {
        expect_code(invoke(&StrategyCtrl::put_console_config, admin_req(raw)),
                    drogon::k400BadRequest, "bad request", "invalid_body");
    }
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_SET_STRATEGY_CONSOLE_CONFIG).found);
}

TEST_F(StrategyControllerTest, PutConsoleConfigInvalidFieldsReturn400InvalidConsoleConfig) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const auto base = console_config_payload();
    const std::vector<const char*> fields = {"max_rows_per_strategy", "max_age_days",
                                             "max_total_rows", "cleanup_interval_sec"};

    std::vector<nlohmann::json> bad_bodies;
    for (const char* key : fields) {
        auto missing = base;
        missing.erase(key);
        bad_bodies.push_back(std::move(missing));
        for (const nlohmann::json& bad_value :
             {nlohmann::json(0), nlohmann::json(-1), nlohmann::json("5000"), nlohmann::json(5000.5),
              nlohmann::json(true), nlohmann::json(false), nlohmann::json(nullptr),
              nlohmann::json(static_cast<int64_t>(std::numeric_limits<int>::max()) + 1),
              nlohmann::json(std::numeric_limits<int64_t>::max())}) {
            auto bad = base;
            bad[key] = bad_value;
            bad_bodies.push_back(std::move(bad));
        }
    }

    for (const auto& body : bad_bodies) {
        expect_code(invoke(&StrategyCtrl::put_console_config, admin_req(body.dump())),
                    drogon::k400BadRequest, "invalid console config", "invalid_console_config");
    }
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_SET_STRATEGY_CONSOLE_CONFIG).found);
}

TEST_F(StrategyControllerTest, PutConsoleConfigSuccessWritesFrameAndReturnsOk) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    // 边界值：dzweb 不钳制 cleanup_interval_sec（由 master 钳为 60 后生效）
    const nlohmann::json payload = {{"max_rows_per_strategy", 1},
                                    {"max_age_days", 2},
                                    {"max_total_rows", 3},
                                    {"cleanup_interval_sec", 5}};
    auto resp = invoke(&StrategyCtrl::put_console_config, admin_req(payload.dump()));
    ASSERT_NE(resp.get(), nullptr);
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}}));

    auto cap = shm.capture_ext_frame(DZ_FRAME_SET_STRATEGY_CONSOLE_CONFIG);
    ASSERT_TRUE(cap.found) << "PUT must write SET_STRATEGY_CONSOLE_CONFIG";
    EXPECT_EQ(cap.payload, payload);  // 四字段精确
    EXPECT_EQ(cap.payload.size(), 4u);
    EXPECT_FALSE(cap.payload.contains("instance_id"));

    // 额外字段不进入帧 payload（全量四字段对象发出）
    auto with_extra = payload;
    with_extra["unknown"] = 99;
    auto resp2 = invoke(&StrategyCtrl::put_console_config, admin_req(with_extra.dump()));
    ASSERT_EQ(resp2->getStatusCode(), drogon::k200OK);
    auto cap2 = shm.capture_ext_frame(DZ_FRAME_SET_STRATEGY_CONSOLE_CONFIG);
    ASSERT_TRUE(cap2.found);
    EXPECT_EQ(cap2.payload, payload);
    EXPECT_EQ(cap2.payload.size(), 4u);
}

TEST_F(StrategyControllerTest, PutConsoleConfigWriterNotReadyReturns503WithoutCode) {
    // 未注入就绪 writer → 503（无 code），不写帧
    expect_no_code(
        invoke(&StrategyCtrl::put_console_config, admin_req(console_config_payload().dump())),
        drogon::k503ServiceUnavailable, "shm writer not available");
}

TEST_F(StrategyControllerTest, PutConsoleConfigWriteFailureReturns503WithoutCode) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    ASSERT_TRUE(shm.block_next_write_page().has_value());
    expect_no_code(
        invoke(&StrategyCtrl::put_console_config, admin_req(console_config_payload().dump())),
        drogon::k503ServiceUnavailable, "shm write failed");
    EXPECT_FALSE(shm.capture_ext_frame(DZ_FRAME_SET_STRATEGY_CONSOLE_CONFIG).found);
}

// ============================================================================
// POST /api/strategies/{id}/console/input（admin；契约 rest §2.14「控制台输入」）
// ============================================================================

TEST_F(StrategyControllerTest, ConsoleInputAsNonAdminReturns403BeforeTargetAndBody) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));
    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}});

    // 非 admin：即便目标不存在 / body 非法，也先回 403 admin_required
    auto unknown = call_console_input("stg_missing", "{bad", /*admin=*/false);
    expect_code(unknown, drogon::k403Forbidden, "admin required", "admin_required");
    auto valid = call_console_input("stg_demo", R"({"content":"x"})", /*admin=*/false);
    expect_code(valid, drogon::k403Forbidden, "admin required", "admin_required");
    EXPECT_FALSE(shm.has_any_frame());
    EXPECT_TRUE(input_echoes_.empty());
}

TEST_F(StrategyControllerTest, ConsoleInputUnknownOrNonStrategyReturns404BeforeBody) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    // 目标不存在 / 非策略：即使 body 非法也先回 404 strategy_not_found
    auto missing = call_console_input("stg_missing", "{bad");
    expect_code(missing, drogon::k404NotFound, "strategy not found", "strategy_not_found");
    auto non_strategy = call_console_input("dzmd_ctp", "{bad");
    expect_code(non_strategy, drogon::k404NotFound, "strategy not found", "strategy_not_found");
    EXPECT_FALSE(shm.has_any_frame());
    EXPECT_TRUE(input_echoes_.empty());
}

TEST_F(StrategyControllerTest, ConsoleInputInvalidJsonAndInvalidBodyReturn400) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    // body 校验先于状态校验：即使状态条目缺失（按 Stopped），非法 JSON 仍回 400 invalid_json
    auto invalid_json = call_console_input("stg_demo", "{bad");
    expect_code(invalid_json, drogon::k400BadRequest, "invalid json", "invalid_json");

    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}});
    for (const auto& body :
         std::vector<std::string>{"[]", "{}", R"({"content":123})", R"({"content":null})",
                                  R"({"content":["a"]})", R"({"content":true})"}) {
        auto resp = call_console_input("stg_demo", body);
        expect_code(resp, drogon::k400BadRequest, "bad request", "invalid_body");
    }
    EXPECT_FALSE(shm.has_any_frame());
    EXPECT_TRUE(input_echoes_.empty());
}

TEST_F(StrategyControllerTest, ConsoleInputNotRunningStatesReturn409WithoutFrameOrEcho) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));
    const std::string body = R"({"content":"hello"})";

    // 缺 status 条目（按 Stopped）
    auto no_status = call_console_input("stg_demo", body);
    expect_code(no_status, drogon::k409Conflict, "strategy not running", "strategy_not_running");
    // status 条目缺 state 字段 / state 非字符串（按 Stopped）
    set_status_json("stg_demo", nlohmann::json::object());
    auto no_state = call_console_input("stg_demo", body);
    expect_code(no_state, drogon::k409Conflict, "strategy not running", "strategy_not_running");
    set_status_json("stg_demo", nlohmann::json{{"state", 123}});
    auto non_string_state = call_console_input("stg_demo", body);
    expect_code(non_string_state, drogon::k409Conflict, "strategy not running",
                "strategy_not_running");
    // 四种非 Running 枚举状态
    for (const char* state : {"Starting", "Stopping", "Stopped", "Crashed"}) {
        set_status_json("stg_demo", nlohmann::json{{"state", state}});
        auto resp = call_console_input("stg_demo", body);
        expect_code(resp, drogon::k409Conflict, "strategy not running", "strategy_not_running");
    }
    EXPECT_FALSE(shm.has_any_frame());
    EXPECT_TRUE(input_echoes_.empty());
}

TEST_F(StrategyControllerTest, ConsoleInputRunningWritesRawUiInputFrameAndEchoes) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));
    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}});

    // 多行 + 内嵌 NUL + 多字节 UTF-8：必须按 content 原样字节写入，不按换行拆分、不按 C 串截断
    std::string content = "first line\nsecond line";
    content.push_back('\0');
    content += " tail \xE4\xBD\xA0\xE5\xA5\xBD";
    auto resp = call_console_input("stg_demo", nlohmann::json{{"content", content}}.dump());
    ASSERT_NE(resp.get(), nullptr);
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}}));

    const auto frame = capture_raw_inst_frame(shm, DZ_FRAME_UI_INPUT);
    ASSERT_TRUE(frame.found);
    EXPECT_EQ(frame.instance_id, "stg_demo");
    EXPECT_EQ(frame.payload.size(), content.size());
    EXPECT_EQ(frame.payload, content);

    ASSERT_EQ(input_echoes_.size(), 1u);
    EXPECT_EQ(input_echoes_[0].first, "stg_demo");
    EXPECT_EQ(input_echoes_[0].second, content);
}

TEST_F(StrategyControllerTest,
       ConsoleInputOneMiBBoundaryAcceptsExactAndRejectsOverLimitWithoutTruncation) {
    // 2 MiB 页通道：单页上限钳到 1 MiB 硬上限，1 MiB content + 帧头可写
    ReadyShmFixture shm("dz_test_webui_console_input_2mb_page", 2 * ReadyShmFixture::MB);
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));
    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}});

    // 恰好 1 MiB：受理、帧 payload 原样字节、回调收到完整内容
    const std::string exactly(1024 * 1024, 'a');
    auto ok_resp = call_console_input("stg_demo", nlohmann::json{{"content", exactly}}.dump());
    ASSERT_NE(ok_resp.get(), nullptr);
    ASSERT_EQ(ok_resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(ok_resp), (nlohmann::json{{"ok", true}}));
    const auto frame = capture_raw_inst_frame(shm, DZ_FRAME_UI_INPUT);
    ASSERT_TRUE(frame.found);
    EXPECT_EQ(frame.instance_id, "stg_demo");
    EXPECT_EQ(frame.payload.size(), exactly.size());
    EXPECT_EQ(frame.payload, exactly);
    ASSERT_EQ(input_echoes_.size(), 1u);
    EXPECT_EQ(input_echoes_[0].first, "stg_demo");
    EXPECT_EQ(input_echoes_[0].second, exactly);

    // 1 MiB + 1：400 input_too_long，不写帧、不回显、不截断
    const std::string too_long(1024 * 1024 + 1, 'b');
    auto long_resp = call_console_input("stg_demo", nlohmann::json{{"content", too_long}}.dump());
    expect_code(long_resp, drogon::k400BadRequest, "input too long", "input_too_long");
    EXPECT_FALSE(shm.has_any_frame());
    EXPECT_EQ(input_echoes_.size(), 1u);
}

TEST_F(StrategyControllerTest, ConsoleInputOneMBPageCapIsPageAwareAndExactBoundaryAccepted) {
    // 1 MB 页通道：单页上限 = (1 MB − 80) & ~7 = 1048496；恰好 cap 可写整页，cap+1 被拒。
    ReadyShmFixture shm("dz_test_webui_console_input_1mb_page", 1 * ReadyShmFixture::MB);
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));
    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}});

    constexpr std::size_t kCap = 1048496;  // (1024*1024 - 80) & ~7
    const std::string exactly(kCap, 'c');
    auto ok_resp = call_console_input("stg_demo", nlohmann::json{{"content", exactly}}.dump());
    ASSERT_NE(ok_resp.get(), nullptr);
    ASSERT_EQ(ok_resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(ok_resp), (nlohmann::json{{"ok", true}}));
    const auto frame = capture_raw_inst_frame(shm, DZ_FRAME_UI_INPUT);
    ASSERT_TRUE(frame.found);
    EXPECT_EQ(frame.instance_id, "stg_demo");
    EXPECT_EQ(frame.payload.size(), exactly.size());
    EXPECT_EQ(frame.payload, exactly);
    ASSERT_EQ(input_echoes_.size(), 1u);
    EXPECT_EQ(input_echoes_[0].first, "stg_demo");
    EXPECT_EQ(input_echoes_[0].second, exactly);

    // cap + 1：400 input_too_long，不写帧、不回显、不截断
    const std::string too_long(kCap + 1, 'd');
    auto long_resp = call_console_input("stg_demo", nlohmann::json{{"content", too_long}}.dump());
    expect_code(long_resp, drogon::k400BadRequest, "input too long", "input_too_long");
    EXPECT_FALSE(shm.has_any_frame());
    EXPECT_EQ(input_echoes_.size(), 1u);
}

TEST_F(StrategyControllerTest, ConsoleInputWriterNotReadyReturns503WithoutCodeAndNoEcho) {
    // 默认 writer 未就绪（无 dzevent 通道）
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));
    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}});

    auto resp = call_console_input("stg_demo", R"({"content":"hello"})");
    expect_no_code(resp, drogon::k503ServiceUnavailable, "shm writer not available");
    EXPECT_TRUE(input_echoes_.empty());
}

TEST_F(StrategyControllerTest, ConsoleInputWriteFailureReturns503WithoutCodeAndNoEcho) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));
    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}});

    ASSERT_TRUE(shm.block_next_write_page().has_value());
    auto resp = call_console_input("stg_demo", R"({"content":"hello"})");
    expect_no_code(resp, drogon::k503ServiceUnavailable, "shm write failed");
    // 写失败不回显、不留 UI_INPUT 帧（fixture 的页填充帧除外）
    const auto frame = capture_raw_inst_frame(shm, DZ_FRAME_UI_INPUT);
    EXPECT_FALSE(frame.found);
    EXPECT_TRUE(input_echoes_.empty());
}

}  // namespace
}  // namespace dztrader::webui
