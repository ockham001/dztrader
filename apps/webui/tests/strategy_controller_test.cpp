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

#include <drogon/HttpAppFramework.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/WebSocketConnection.h>
#include <dztrader/core/core_data_type.h>
#include <dztrader/core/path.h>
#include <dztrader/types.h>
#include <dztrader/platform/process.h>
#include <dztrader/platform/strategy_io.h>
#include <dztrader/platform/strategy_register.h>
#include <dztrader/shm/frame_view.h>
#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <trantor/net/InetAddress.h>

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <regex>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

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

/// 异步回调捕获状态（回调可能来自 worker / 计时线程；堆上共享，避免超时后悬垂）。
struct AsyncCaptureState {
    std::mutex mutex;
    std::condition_variable cv;
    drogon::HttpResponsePtr response;
    bool done = false;
    std::thread::id callback_thread{};
};

std::function<void(const drogon::HttpResponsePtr&)> capture_callback(
    std::shared_ptr<AsyncCaptureState> state) {
    return [state = std::move(state)](const drogon::HttpResponsePtr& r) {
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->response = r;
            state->callback_thread = std::this_thread::get_id();
            state->done = true;
        }
        state->cv.notify_all();
    };
}

/// 宿主机瞬时 stall 的调度余量（issue #1394 取证）：本地全量 `ctest -j4` 同一窗口无关用例
/// 由 0.09 s / 0.12 s 拖到 5.95 s / 6.62 s；Windows runner 同一 run 的 SQLite 用例拖到
/// 25–30 s、单次 Repository 打开 17 s、被 5 s 超时打断的 save worker 15.8 s 后才完成。
/// 原 5 s 固定墙钟上界只是防挂死哨兵，却会把这些 stall 误判成回调丢失；现改为由被测
/// handler 自身超时契约推导上界（判据仍是「回调到达」事件，命中即早退，不额外消耗墙钟）。
constexpr auto kHandlerCallbackStallMargin = std::chrono::seconds(60);
/// 宿主机 stall 容忍的防挂死上界（#1394）：`transfer_timeout <= 0` 的回调等待与 pool 排空等
/// 无更紧 handler 超时契约可援引的等待共用；判据仍是可达成状态（命中即早退）。
constexpr auto kHostStallGuardBudget = std::chrono::seconds(180);

/// 超时占位响应：非空、可安全解析，调用方不会解引用空 `HttpResponsePtr`（#1394）。
drogon::HttpResponsePtr handler_callback_timeout_response() {
    auto response = drogon::HttpResponse::newHttpResponse();
    response->setStatusCode(drogon::k504GatewayTimeout);
    response->setContentTypeCode(drogon::CT_APPLICATION_JSON);
    response->setBody(
        nlohmann::json{{"error", "handler callback timeout"}, {"code", "callback_timeout"}}.dump());
    return response;
}

drogon::HttpResponsePtr wait_capture(const std::shared_ptr<AsyncCaptureState>& state,
                                     std::chrono::milliseconds timeout,
                                     const std::string& what) {
    std::unique_lock<std::mutex> lock(state->mutex);
    if (!state->cv.wait_for(lock, timeout, [&] { return state->done; })) {
        ADD_FAILURE() << "handler callback timeout | what=" << what;
        return handler_callback_timeout_response();
    }
    if (state->response == nullptr) {
        ADD_FAILURE() << "handler callback empty response | what=" << what;
        return handler_callback_timeout_response();
    }
    return state->response;
}

struct RawInstFrame {
    bool found = false;
    std::string instance_id;
    std::string payload;
};

/// 排空 reader，返回第一个指定类型的 ext_inst 帧原始字节（UI_INPUT payload 是 raw bytes，
/// 不能经 ReadyShmFixture::capture_inst_frame 按 JSON 解析）。
RawInstFrame capture_raw_inst_frame(ReadyShmFixture& shm, dztrader::FrameType type) {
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
    StrategyTransferConfig transfer_config_{};
    std::shared_ptr<StrategyTransferPool> transfer_pool_;
    std::shared_ptr<StrategyWritePathLocks> write_locks_;
    /// 策略文件备份区根（#1316：独立于 work_dir / 共享 test_home）。
    std::filesystem::path backup_root_;
    /// 审计 / 版本 / 回收站保留配置（#1316；测试可调小 max_versions 等）。
    StrategyFileRetentionConfig retention_{};

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_strategy_controller_test");
        std::filesystem::create_directories(dir_);
        backup_root_ = dir_ / "backups";
        retention_ = StrategyFileRetentionConfig{};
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
            },
            transfer_config_, transfer_pool_, write_locks_, backup_root_, retention_);
    }

    /// 修改保留配置后重建 controller（#1316 版本数量等测试用）。
    void use_retention(StrategyFileRetentionConfig retention) {
        retention_ = retention;
        rebuild_ctrl();
    }

    /// 某策略的全部审计行（id DESC；limit 取大值覆盖测试用例规模）。
    std::vector<StrategyFileAuditRow> audit_rows(const std::string& strategy_id) {
        bool has_more = false;
        return repo_->list_strategy_file_audit(strategy_id, std::nullopt, 500, has_more);
    }

    /// 某策略的全部备份元数据行（id DESC）。
    std::vector<StrategyFileBackupRow> backup_rows(const std::string& strategy_id) {
        return repo_->list_strategy_file_backups(strategy_id);
    }

    /// 注入传输池 / 写占用表后重建 controller（默认实参保持既有 6 实参测试兼容）。
    void use_transfer(StrategyTransferConfig config,
                      std::shared_ptr<StrategyTransferPool> pool = nullptr,
                      std::shared_ptr<StrategyWritePathLocks> locks = nullptr) {
        transfer_config_ = config;
        transfer_pool_ = std::move(pool);
        write_locks_ = std::move(locks);
        rebuild_ctrl();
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

    /// 回调等待上界（issue #1394）：handler 自身超时契约（`StrategyTransferPool` 的
    /// `transfer_timeout`）+ 宿主机 stall 余量；`<= 0` 时用固定防挂死上界。判据仍是回调
    /// 到达事件，正常路径命中即早退，不是把原 5 s 固定墙钟放大成另一个小常数。
    std::chrono::milliseconds handler_callback_budget() const {
        const auto handler_timeout = transfer_config_.transfer_timeout;
        if (handler_timeout.count() > 0) {
            return handler_timeout + kHandlerCallbackStallMargin;
        }
        return kHostStallGuardBudget;
    }

    template <typename Fn, typename... Args>
    drogon::HttpResponsePtr invoke(Fn fn, const drogon::HttpRequestPtr& req, Args&&... args) {
        auto state = std::make_shared<AsyncCaptureState>();
        (ctrl_.get()->*fn)(req, capture_callback(state), std::forward<Args>(args)...);
        return wait_capture(state, handler_callback_budget(), "invoke");
    }

    /// 启动 handler 但不等待回调（worker 隔离 / 并发测试用）。
    template <typename Fn, typename... Args>
    std::shared_ptr<AsyncCaptureState> start_async(Fn fn,
                                                   const drogon::HttpRequestPtr& req,
                                                   Args&&... args) {
        auto state = std::make_shared<AsyncCaptureState>();
        (ctrl_.get()->*fn)(req, capture_callback(state), std::forward<Args>(args)...);
        return state;
    }

    drogon::HttpResponsePtr wait(const std::shared_ptr<AsyncCaptureState>& state) {
        return wait_capture(state, handler_callback_budget(), "wait");
    }

    static nlohmann::json parse_body(const drogon::HttpResponsePtr& resp) {
        if (resp == nullptr) {
            ADD_FAILURE() << "parse_body on empty http response";
            return nlohmann::json::object();
        }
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

    /// 路径浏览请求：admin/user 身份 + 可选设置 path query（空串 = 显式空值）。
    drogon::HttpRequestPtr browse_req(bool admin,
                                      const std::string& path = "",
                                      bool set_path = true) {
        auto req = admin ? admin_req() : user_req();
        if (set_path) {
            req->setParameter("path", path);
        }
        return req;
    }

    drogon::HttpResponsePtr call_workspace_save(const std::string& id,
                                                const std::string& body,
                                                bool admin = true) {
        return invoke(&StrategyCtrl::save_workspace_content,
                      admin ? admin_req(body) : user_req(body), id);
    }

    drogon::HttpResponsePtr call_upload(const std::string& id,
                                        const std::string& path,
                                        const std::string& bytes,
                                        const std::string& confirm = "",
                                        bool admin = true) {
        auto req = admin ? admin_req(bytes) : user_req(bytes);
        if (!path.empty()) {
            req->setParameter("path", path);
        }
        if (!confirm.empty()) {
            req->setParameter("confirm", confirm);
        }
        return invoke(&StrategyCtrl::upload_workspace_file, req, id);
    }

    drogon::HttpResponsePtr call_create(const std::string& id, const nlohmann::json& body) {
        return invoke(&StrategyCtrl::create_workspace_file, admin_req(body.dump()), id);
    }

    drogon::HttpResponsePtr call_rename(const std::string& id, const nlohmann::json& body) {
        return invoke(&StrategyCtrl::rename_workspace_file, admin_req(body.dump()), id);
    }

    drogon::HttpResponsePtr call_delete(const std::string& id, const nlohmann::json& body) {
        return invoke(&StrategyCtrl::delete_workspace_file, admin_req(body.dump()), id);
    }

    drogon::HttpResponsePtr call_trash(const std::string& id, bool admin = true) {
        return invoke(&StrategyCtrl::list_workspace_trash, admin ? admin_req() : user_req(), id);
    }

    drogon::HttpResponsePtr call_restore(const std::string& id,
                                         const nlohmann::json& body,
                                         bool admin = true) {
        return invoke(&StrategyCtrl::restore_workspace_file,
                      admin ? admin_req(body.dump()) : user_req(body.dump()), id);
    }

    drogon::HttpResponsePtr call_audit(const std::string& id,
                                       const std::string& before_id = "",
                                       const std::string& limit = "",
                                       bool admin = true) {
        auto req = admin ? admin_req() : user_req();
        if (!before_id.empty()) {
            req->setParameter("before_id", before_id);
        }
        if (!limit.empty()) {
            req->setParameter("limit", limit);
        }
        return invoke(&StrategyCtrl::list_workspace_audit, req, id);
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

TEST_F(StrategyControllerTest, ListKindIsDerivedFromMirrorOrExeFallback) {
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
    // 镜像 kind 合法字符串（master 写入的派生值，与 exe 扩展名一致）直接返回
    auto preferred = strategy_entry(pref_py, false);
    preferred["kind"] = "python";
    prime_process_config("stg_pref", preferred);

    auto resp = invoke(&StrategyCtrl::list, user_req());
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto items = parse_body(resp).at("items");
    ASSERT_TRUE(items.is_array());
    ASSERT_EQ(items.size(), 4u);
    EXPECT_EQ(items[0].at("name").get<std::string>(), "stg_empty");
    EXPECT_EQ(items[0].at("kind").get<std::string>(), "python");
    EXPECT_EQ(items[1].at("name").get<std::string>(), "stg_pref");
    EXPECT_EQ(items[1].at("kind").get<std::string>(), "python");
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_REQUEST_STRATEGY_REGISTER).found);
}

TEST_F(StrategyControllerTest, CreateInvalidJsonReturns400InvalidJson) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    auto resp = invoke(&StrategyCtrl::create, admin_req("{not json"));
    expect_code(resp, drogon::k400BadRequest, "invalid json", "invalid_json");
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_REQUEST_STRATEGY_REGISTER).found);
}

TEST_F(StrategyControllerTest, CreateNonObjectBodyReturns400InvalidBody) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    for (const char* raw : {"[]", "\"text\"", "42"}) {
        auto resp = invoke(&StrategyCtrl::create, admin_req(raw));
        expect_code(resp, drogon::k400BadRequest, "bad request", "invalid_body");
    }
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_REQUEST_STRATEGY_REGISTER).found);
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_REQUEST_STRATEGY_REGISTER).found);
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_REQUEST_STRATEGY_REGISTER).found);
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_REQUEST_STRATEGY_REGISTER).found);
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_REQUEST_STRATEGY_REGISTER).found);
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_REQUEST_STRATEGY_REGISTER).found);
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_REQUEST_STRATEGY_REGISTER).found);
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_REQUEST_STRATEGY_REGISTER).found);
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

    auto cap = shm.capture_ext_frame(dztrader::FRAME_REQUEST_STRATEGY_REGISTER);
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

TEST_F(StrategyControllerTest, CreateAllowsArbitraryPathFieldsAndPreservesValues) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    prime_md_source();
    const std::string exe = make_file("stg_demo", true);
    const std::string configs_dir = dztrader::paths::configs().string();
    const std::string readme_path = (dztrader::paths::configs() / "dztraderd.json").string();
    const nlohmann::json body = {
        {"exe", exe},         {"md_source", "dzmd_ctp"},    {"work_dir", ".."},
        {"config_path", exe}, {"readme_path", readme_path}, {"logs_dir", configs_dir}};

    auto resp = invoke(&StrategyCtrl::create, admin_req(body.dump()));
    ASSERT_EQ(resp->getStatusCode(), drogon::k202Accepted) << resp->getBody();
    const auto resp_body = parse_body(resp);
    ASSERT_TRUE(resp_body.contains("request_id"));
    const int64_t request_id = resp_body.at("request_id").get<int64_t>();
    EXPECT_GT(request_id, 0);

    auto cap = shm.capture_ext_frame(dztrader::FRAME_REQUEST_STRATEGY_REGISTER);
    ASSERT_TRUE(cap.found) << "POST must write REQUEST_STRATEGY_REGISTER";
    ASSERT_EQ(cap.payload.size(), 2u);
    EXPECT_EQ(cap.payload.at("request_id").get<int64_t>(), request_id);
    EXPECT_EQ(cap.payload.at("strategy"), body);
    EXPECT_EQ(cap.payload.at("strategy").at("config_path").get<std::string>(), exe);
    EXPECT_EQ(cap.payload.at("strategy").at("readme_path").get<std::string>(), readme_path);
    EXPECT_EQ(cap.payload.at("strategy").at("logs_dir").get<std::string>(), configs_dir);
    EXPECT_EQ(cap.payload.at("strategy").at("work_dir").get<std::string>(), "..");
}

TEST_F(StrategyControllerTest, CreateOptionalPathFieldsMustBeNonEmptyStrings) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    prime_md_source();
    const std::string exe = make_file("stg_demo", true);

    for (const char* field : {"config_path", "readme_path", "logs_dir"}) {
        auto empty_body = nlohmann::json{{"exe", exe}, {"md_source", "dzmd_ctp"}};
        empty_body[field] = "";
        auto empty_resp = invoke(&StrategyCtrl::create, admin_req(empty_body.dump()));
        expect_code(empty_resp, drogon::k400BadRequest, "invalid strategy entry",
                    "invalid_strategy_entry");
        auto type_body = nlohmann::json{{"exe", exe}, {"md_source", "dzmd_ctp"}};
        type_body[field] = 7;
        auto type_resp = invoke(&StrategyCtrl::create, admin_req(type_body.dump()));
        expect_code(type_resp, drogon::k400BadRequest, "invalid strategy entry",
                    "invalid_strategy_entry");
    }
    // work_dir 仍只要求非空字符串。
    auto work_empty = nlohmann::json{{"exe", exe}, {"md_source", "dzmd_ctp"}, {"work_dir", ""}};
    expect_code(invoke(&StrategyCtrl::create, admin_req(work_empty.dump())), drogon::k400BadRequest,
                "invalid strategy entry", "invalid_strategy_entry");
    auto work_type = nlohmann::json{{"exe", exe}, {"md_source", "dzmd_ctp"}, {"work_dir", 7}};
    expect_code(invoke(&StrategyCtrl::create, admin_req(work_type.dump())), drogon::k400BadRequest,
                "invalid strategy entry", "invalid_strategy_entry");
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_REQUEST_STRATEGY_REGISTER).found);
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_REQUEST_STRATEGY_REGISTER).found);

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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_SET_PROCESS_CONFIG).found);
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_SET_PROCESS_CONFIG).found);
}

TEST_F(StrategyControllerTest, PatchInvalidJsonReturns400InvalidJson) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    auto resp = invoke(&StrategyCtrl::patch, admin_req("{not json"), std::string("stg_demo"));
    expect_code(resp, drogon::k400BadRequest, "invalid json", "invalid_json");
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_SET_PROCESS_CONFIG).found);
}

TEST_F(StrategyControllerTest, PatchNonObjectBodyReturns400InvalidBody) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    auto resp = invoke(&StrategyCtrl::patch, admin_req("[]"), std::string("stg_demo"));
    expect_code(resp, drogon::k400BadRequest, "bad request", "invalid_body");
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_SET_PROCESS_CONFIG).found);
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_SET_PROCESS_CONFIG).found);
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

    auto cap = shm.capture_ext_frame(dztrader::FRAME_SET_PROCESS_CONFIG);
    ASSERT_TRUE(cap.found) << "PATCH must write SET_PROCESS_CONFIG";
    EXPECT_EQ(cap.payload.at("target").get<std::string>(), "stg_demo");
    EXPECT_EQ(cap.payload.at("config"), patch);
    EXPECT_FALSE(cap.payload.contains("instance_id"));
}

TEST_F(StrategyControllerTest, PatchAllowsArbitraryPathFieldsWithoutContentValidation) {
    ReadyShmFixture shm;
    use_ready_shm(shm);
    const std::string exe = make_file("stg_demo", true);
    prime_md_source();
    prime_process_config("stg_demo", strategy_entry(exe, false));

    const nlohmann::json patch = {
        {"work_dir", ".."},
        {"config_path", exe},
        {"readme_path", (dztrader::paths::configs() / "webui.json").string()},
        {"logs_dir", dztrader::paths::configs().string()}};
    auto resp = invoke(&StrategyCtrl::patch, admin_req(patch.dump()), std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK) << resp->getBody();
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}}));

    auto cap = shm.capture_ext_frame(dztrader::FRAME_SET_PROCESS_CONFIG);
    ASSERT_TRUE(cap.found) << "PATCH must write SET_PROCESS_CONFIG";
    EXPECT_EQ(cap.payload.at("target").get<std::string>(), "stg_demo");
    EXPECT_EQ(cap.payload.at("config"), patch);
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_SET_PROCESS_CONFIG).found);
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_REQUEST_PROCESS_CONTROL).found);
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_REQUEST_PROCESS_CONTROL).found);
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_REQUEST_PROCESS_CONTROL).found);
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

    auto cap = shm.capture_ext_frame(dztrader::FRAME_REQUEST_PROCESS_CONTROL);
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

    auto cap = shm.capture_ext_frame(dztrader::FRAME_REQUEST_PROCESS_CONTROL);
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

    auto cap = shm.capture_ext_frame(dztrader::FRAME_REQUEST_PROCESS_CONTROL);
    ASSERT_TRUE(cap.found) << "remove must write REQUEST_PROCESS_CONTROL";
    EXPECT_EQ(cap.payload.at("action").get<std::string>(), "Remove");
    EXPECT_EQ(cap.payload.at("target").get<std::string>(), "stg_demo");
    EXPECT_FALSE(cap.payload.contains("config"));
    EXPECT_FALSE(cap.payload.contains("instance_id"));
}

// ============================================================================
// GET /api/strategies/path-browse（admin；契约 rest §2.14「路径浏览」/ ADR 0102）
// ============================================================================

TEST_F(StrategyControllerTest, BrowsePathAsNonAdminReturns403AdminRequired) {
    // 先判 admin：无论 path 缺失 / 非法 / 指向普通文件，非 admin 一律 403。
    expect_code(invoke(&StrategyCtrl::browse_path, browse_req(false, "", false)),
                drogon::k403Forbidden, "admin required", "admin_required");
    expect_code(invoke(&StrategyCtrl::browse_path, browse_req(false, "relative/dir")),
                drogon::k403Forbidden, "admin required", "admin_required");
    const std::string file = make_file_with_content("browse_plain.txt", "x");
    expect_code(invoke(&StrategyCtrl::browse_path, browse_req(false, file)), drogon::k403Forbidden,
                "admin required", "admin_required");
}

TEST_F(StrategyControllerTest, BrowsePathDefaultStartIsRootOnPosixOrDriveRootsOnWindows) {
    auto resp = invoke(&StrategyCtrl::browse_path, browse_req(true, "", false));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK) << resp->getBody();
    const auto body = parse_body(resp);
    ASSERT_TRUE(body.is_object());
    EXPECT_EQ(body.size(), 4u);
#if defined(_WIN32)
    EXPECT_TRUE(body.at("path").is_null());
    EXPECT_TRUE(body.at("parent").is_null());
    ASSERT_TRUE(body.at("roots").is_array());
    EXPECT_FALSE(body.at("roots").empty());
    EXPECT_TRUE(body.at("entries").is_array());
    EXPECT_TRUE(body.at("entries").empty());
#else
    EXPECT_EQ(body.at("path").get<std::string>(), "/");
    EXPECT_TRUE(body.at("parent").is_null());
    EXPECT_EQ(body.at("roots"), nlohmann::json::array({"/"}));
    EXPECT_TRUE(body.at("entries").is_array());
    // 显式空串与缺省同口径（POSIX 从 / 起）。
    auto empty_resp = invoke(&StrategyCtrl::browse_path, browse_req(true, ""));
    ASSERT_EQ(empty_resp->getStatusCode(), drogon::k200OK) << empty_resp->getBody();
    const auto empty_body = parse_body(empty_resp);
    EXPECT_EQ(empty_body.at("path").get<std::string>(), "/");
    EXPECT_TRUE(empty_body.at("parent").is_null());
    EXPECT_EQ(empty_body.at("roots"), nlohmann::json::array({"/"}));
#endif
}

TEST_F(StrategyControllerTest, BrowsePathListsAllEntriesSortedWithKinds) {
    const auto root = dir_ / "browse_root";
    const auto sub = root / "alpha_dir";
    std::filesystem::create_directories(sub);
    make_file_with_content("browse_root/beta.txt", "beta");
    make_file_with_content("browse_root/.hidden", "hidden");
    make_file_with_content("browse_root/alpha_dir/nested.txt", "nested");
#if !defined(_WIN32)
    // 符号链接按目标类型归类；悬空链接不列出。
    std::filesystem::create_symlink(root / "beta.txt", root / "link_file");
    std::filesystem::create_symlink(sub, root / "link_dir");
    std::filesystem::create_symlink(root / "missing_target", root / "dangling_link");
#endif

    auto resp = invoke(&StrategyCtrl::browse_path, browse_req(true, root.string()));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK) << resp->getBody();
    const auto body = parse_body(resp);
    const auto expected_root = root.lexically_normal();
    EXPECT_EQ(body.at("path").get<std::string>(), expected_root.string());
    EXPECT_EQ(body.at("parent").get<std::string>(), expected_root.parent_path().string());
#if !defined(_WIN32)
    EXPECT_EQ(body.at("roots"), nlohmann::json::array({"/"}));
#else
    EXPECT_TRUE(body.at("roots").is_array());
#endif

    struct ExpectedEntry {
        std::string name;
        std::string kind;
    };
    std::vector<ExpectedEntry> expected = {
        {".hidden", "file"}, {"alpha_dir", "dir"}, {"beta.txt", "file"}};
#if !defined(_WIN32)
    expected.push_back({"link_dir", "dir"});
    expected.push_back({"link_file", "file"});
#endif
    const auto entries = body.at("entries");
    ASSERT_TRUE(entries.is_array());
    ASSERT_EQ(entries.size(), expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(entries[i].at("name").get<std::string>(), expected[i].name);
        EXPECT_EQ(entries[i].at("kind").get<std::string>(), expected[i].kind);
        EXPECT_EQ(entries[i].size(), 3u);
        const auto entry_path = std::filesystem::path(entries[i].at("path").get<std::string>());
        EXPECT_TRUE(entry_path.is_absolute());
        EXPECT_EQ(entry_path, expected_root / expected[i].name);
    }

    // 尾分隔符与 .. 规范化：path/parent 去尾分隔符。
    auto normalized_resp =
        invoke(&StrategyCtrl::browse_path, browse_req(true, root.string() + "/alpha_dir/../"));
    ASSERT_EQ(normalized_resp->getStatusCode(), drogon::k200OK) << normalized_resp->getBody();
    const auto normalized_body = parse_body(normalized_resp);
    EXPECT_EQ(normalized_body.at("path").get<std::string>(), expected_root.string());
    EXPECT_EQ(normalized_body.at("parent").get<std::string>(),
              expected_root.parent_path().string());
}

TEST_F(StrategyControllerTest, BrowsePathHasNoBlacklistForSystemConfigAndDataDirs) {
    const auto root = dir_ / "browse_sys";
    std::filesystem::create_directories(root / "configs" / "nested");
    std::filesystem::create_directories(root / "db");
    std::filesystem::create_directories(root / "shm");
    std::filesystem::create_directories(root / "logs");
    std::filesystem::create_directories(root / "cache");
    std::filesystem::create_directories(root / "flow");
    make_file_with_content("browse_sys/configs/dztraderd.json", "{}");
    make_file_with_content("browse_sys/configs/webui.json", "{}");
    make_file_with_content("browse_sys/logs/run.log", "log\n");

    auto top = invoke(&StrategyCtrl::browse_path, browse_req(true, root.string()));
    ASSERT_EQ(top->getStatusCode(), drogon::k200OK) << top->getBody();
    const auto top_body = parse_body(top);
    std::vector<std::string> top_names;
    for (const auto& entry : top_body.at("entries")) {
        top_names.push_back(entry.at("name").get<std::string>());
    }
    for (const char* name : {"cache", "configs", "db", "flow", "logs", "shm"}) {
        EXPECT_NE(std::find(top_names.begin(), top_names.end(), name), top_names.end()) << name;
    }

    // 系统配置目录及其 dztraderd.json / webui.json 均可列。
    auto cfg = invoke(&StrategyCtrl::browse_path, browse_req(true, (root / "configs").string()));
    ASSERT_EQ(cfg->getStatusCode(), drogon::k200OK) << cfg->getBody();
    const auto cfg_body = parse_body(cfg);
    std::vector<std::string> cfg_names;
    for (const auto& entry : cfg_body.at("entries")) {
        cfg_names.push_back(entry.at("name").get<std::string>());
    }
    for (const char* name : {"dztraderd.json", "nested", "webui.json"}) {
        EXPECT_NE(std::find(cfg_names.begin(), cfg_names.end(), name), cfg_names.end()) << name;
    }

    auto logs = invoke(&StrategyCtrl::browse_path, browse_req(true, (root / "logs").string()));
    ASSERT_EQ(logs->getStatusCode(), drogon::k200OK) << logs->getBody();
    const auto logs_body = parse_body(logs);
    const auto log_entries = logs_body.at("entries");
    ASSERT_EQ(log_entries.size(), 1u);
    EXPECT_EQ(log_entries[0].at("name").get<std::string>(), "run.log");
    EXPECT_EQ(log_entries[0].at("kind").get<std::string>(), "file");
}

TEST_F(StrategyControllerTest, BrowsePathRejectsNonAbsoluteNulAndFileTargets) {
    const std::string file = make_file_with_content("browse_target.txt", "x");

    auto relative = invoke(&StrategyCtrl::browse_path, browse_req(true, "relative/dir"));
    expect_code(relative, drogon::k400BadRequest, "invalid path", "invalid_path");

    auto plain = invoke(&StrategyCtrl::browse_path, browse_req(true, file));
    expect_code(plain, drogon::k400BadRequest, "invalid path", "invalid_path");

    auto nul_req = admin_req();
    std::string nul_path = dir_.string();
    nul_path.push_back('\0');
    nul_path += "x";
    nul_req->setParameter("path", nul_path);
    auto nul = invoke(&StrategyCtrl::browse_path, nul_req);
    expect_code(nul, drogon::k400BadRequest, "invalid path", "invalid_path");

    auto missing =
        invoke(&StrategyCtrl::browse_path, browse_req(true, (dir_ / "browse_missing").string()));
    expect_code(missing, drogon::k404NotFound, "file not found", "file_not_found");

    // 中间成分为普通文件（父路径不是目录）-> 404 file_not_found。
    auto not_dir = invoke(&StrategyCtrl::browse_path, browse_req(true, file + "/child"));
    expect_code(not_dir, drogon::k404NotFound, "file not found", "file_not_found");
}

#if !defined(_WIN32)
TEST_F(StrategyControllerTest, BrowsePathPermissionDeniedReturns403FileForbidden) {
    if (geteuid() == 0) {
        GTEST_SKIP() << "permission denied case is not observable as root";
    }
    const auto denied = dir_ / "browse_denied";
    std::filesystem::create_directories(denied);
    std::filesystem::permissions(denied, std::filesystem::perms::none,
                                 std::filesystem::perm_options::replace);
    auto resp = invoke(&StrategyCtrl::browse_path, browse_req(true, denied.string()));
    std::filesystem::permissions(denied,
                                 std::filesystem::perms::owner_all |
                                     std::filesystem::perms::group_all |
                                     std::filesystem::perms::others_all,
                                 std::filesystem::perm_options::replace);
    expect_code(resp, drogon::k403Forbidden, "file forbidden", "file_forbidden");
}

TEST_F(StrategyControllerTest, BrowsePathSymlinkLoopReturns500WithoutCode) {
    const auto loop_link = dir_ / "browse_loop";
    std::filesystem::create_symlink(loop_link, loop_link);
    auto resp = invoke(&StrategyCtrl::browse_path, browse_req(true, loop_link.string()));
    expect_no_code(resp, drogon::k500InternalServerError, "path browse failed");
}
#endif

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
    constexpr std::size_t kTail = kStrategyLogTailLimit;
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
    EXPECT_EQ(body.at("offset").get<std::size_t>(), 0u);
    EXPECT_EQ(body.at("length").get<std::size_t>(), 12u);
    EXPECT_EQ(body.at("size").get<std::size_t>(), 12u);

    // 恰好 1 MiB 的日志按默认尾部 256 KiB（按行对齐）读取。
    req = admin_req();
    req->setParameter("name", "exact.log");
    resp = invoke(&StrategyCtrl::read_log_content, req, std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    body = parse_body(resp);
    EXPECT_TRUE(body.at("truncated").get<bool>());
    const std::string exact_content = body.at("content").get<std::string>();
    ASSERT_EQ(exact_content.size(), kTail);
    EXPECT_EQ(exact_content, std::string(kTail, 'E'));
    EXPECT_EQ(body.at("offset").get<std::size_t>(), kLimit - kTail);
    EXPECT_EQ(body.at("length").get<std::size_t>(), kTail);
    EXPECT_EQ(body.at("size").get<std::size_t>(), kLimit);

    // 超过 1 MiB 的日志同样只读尾部 256 KiB（无换行时退回 raw_start）。
    req = admin_req();
    req->setParameter("name", "big.log");
    resp = invoke(&StrategyCtrl::read_log_content, req, std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    body = parse_body(resp);
    EXPECT_TRUE(body.at("truncated").get<bool>());
    const std::string content = body.at("content").get<std::string>();
    ASSERT_EQ(content.size(), kTail);
    const std::size_t expected_offset = over_log.size() - kTail;
    EXPECT_EQ(body.at("offset").get<std::size_t>(), expected_offset);
    EXPECT_EQ(body.at("length").get<std::size_t>(), kTail);
    EXPECT_EQ(body.at("size").get<std::size_t>(), over_log.size());
    EXPECT_EQ(std::memcmp(content.data(), over_log.data() + expected_offset, kTail), 0);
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG).found);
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG).found);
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG).found);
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

    auto cap = shm.capture_ext_frame(dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG);
    ASSERT_TRUE(cap.found) << "PUT must write SET_STRATEGY_CONSOLE_CONFIG";
    EXPECT_EQ(cap.payload, payload);  // 四字段精确
    EXPECT_EQ(cap.payload.size(), 4u);
    EXPECT_FALSE(cap.payload.contains("instance_id"));

    // 额外字段不进入帧 payload（全量四字段对象发出）
    auto with_extra = payload;
    with_extra["unknown"] = 99;
    auto resp2 = invoke(&StrategyCtrl::put_console_config, admin_req(with_extra.dump()));
    ASSERT_EQ(resp2->getStatusCode(), drogon::k200OK);
    auto cap2 = shm.capture_ext_frame(dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG);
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
    EXPECT_FALSE(shm.capture_ext_frame(dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG).found);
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

    const auto frame = capture_raw_inst_frame(shm, dztrader::FRAME_UI_INPUT);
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
    const auto frame = capture_raw_inst_frame(shm, dztrader::FRAME_UI_INPUT);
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
    const auto frame = capture_raw_inst_frame(shm, dztrader::FRAME_UI_INPUT);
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
    const auto frame = capture_raw_inst_frame(shm, dztrader::FRAME_UI_INPUT);
    EXPECT_FALSE(frame.found);
    EXPECT_TRUE(input_echoes_.empty());
}

// ============================================================================
// 策略文件工作区只读端点（契约 rest §2.14 / ADR 0099，issue #1313）
// ============================================================================

static drogon::HttpRequestPtr with_param(drogon::HttpRequestPtr req,
                                         const std::string& key,
                                         const std::string& value) {
    req->setParameter(key, value);
    return req;
}

static void make_workspace_file_executable(const std::string& path) {
#if !defined(_WIN32)
    std::error_code ec;
    std::filesystem::permissions(path,
                                 std::filesystem::perms::owner_exec |
                                     std::filesystem::perms::group_exec |
                                     std::filesystem::perms::others_exec,
                                 std::filesystem::perm_options::add, ec);
    EXPECT_FALSE(ec);
#else
    (void)path;
#endif
}

static bool workspace_default_executable() {
#if defined(_WIN32)
    return true;  // Windows 无 POSIX 可执行位：普通文件即视为可执行（platform::is_executable_file）
#else
    return false;
#endif
}

static const nlohmann::json* find_workspace_entry(const nlohmann::json& body,
                                                  const std::string& name) {
    if (!body.contains("entries") || !body.at("entries").is_array()) {
        return nullptr;
    }
    for (const auto& entry : body.at("entries")) {
        if (entry.value("name", std::string()) == name) {
            return &entry;
        }
    }
    return nullptr;
}

static std::vector<std::string> workspace_entry_names(const nlohmann::json& body) {
    std::vector<std::string> names;
    for (const auto& entry : body.at("entries")) {
        names.push_back(entry.at("name").get<std::string>());
    }
    return names;
}

TEST_F(StrategyControllerTest, WorkspaceReadOnlyEndpointsAsNonAdminReturn403BeforeTargetAndParams) {
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    prime_md_source();
    prime_strategy_with("stg_demo", exe, {{"work_dir", (dir_ / "work").string()}});
    auto user_path_req = [this](const std::string& path) {
        auto req = user_req();
        req->setParameter("path", path);
        return req;
    };
    for (const char* target : {"stg_demo", "dzmd_ctp", "stg_missing"}) {
        SCOPED_TRACE(target);
        auto list_req = user_path_req("/abs");
        list_req->setParameter("show_hidden", "bogus");
        expect_code(invoke(&StrategyCtrl::list_workspace_files, list_req, std::string(target)),
                    drogon::k403Forbidden, "admin required", "admin_required");
        expect_code(
            invoke(&StrategyCtrl::stat_workspace_file, user_path_req("/abs"), std::string(target)),
            drogon::k403Forbidden, "admin required", "admin_required");
        auto content_req = user_path_req("/abs");
        content_req->setParameter("limit", "0");
        expect_code(invoke(&StrategyCtrl::read_workspace_content, content_req, std::string(target)),
                    drogon::k403Forbidden, "admin required", "admin_required");
        auto download_req = user_path_req("/abs");
        download_req->addHeader("Range", "bytes=9-0");
        expect_code(
            invoke(&StrategyCtrl::download_workspace_file, download_req, std::string(target)),
            drogon::k403Forbidden, "admin required", "admin_required");
        auto stat_req = user_req();
        stat_req->setParameter("kind", "bogus");
        expect_code(invoke(&StrategyCtrl::stat_registered_file, stat_req, std::string(target)),
                    drogon::k403Forbidden, "admin required", "admin_required");
        auto reg_dl_req = user_req();
        reg_dl_req->setParameter("kind", "bogus");
        expect_code(
            invoke(&StrategyCtrl::download_registered_file, reg_dl_req, std::string(target)),
            drogon::k403Forbidden, "admin required", "admin_required");
        auto log_dl_req = user_req();
        log_dl_req->setParameter("name", "../escape.log");
        expect_code(invoke(&StrategyCtrl::download_log, log_dl_req, std::string(target)),
                    drogon::k403Forbidden, "admin required", "admin_required");
        auto file_req = user_req();
        file_req->setParameter("kind", "bogus");
        expect_code(invoke(&StrategyCtrl::read_file, file_req, std::string(target)),
                    drogon::k403Forbidden, "admin required", "admin_required");
        auto log_req = user_req();
        log_req->setParameter("name", "../escape.log");
        expect_code(invoke(&StrategyCtrl::read_log_content, log_req, std::string(target)),
                    drogon::k403Forbidden, "admin required", "admin_required");
    }
}

TEST_F(StrategyControllerTest,
       WorkspaceReadOnlyEndpointsUnknownOrNonStrategyReturn404BeforeParams) {
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    prime_md_source();
    prime_strategy_with("stg_demo", exe, {{"work_dir", (dir_ / "work").string()}});
    for (const char* target : {"stg_missing", "dzmd_ctp"}) {
        SCOPED_TRACE(target);
        auto list_req = with_param(admin_req(), "path", "/abs");
        list_req->setParameter("show_hidden", "bogus");
        expect_code(invoke(&StrategyCtrl::list_workspace_files, list_req, std::string(target)),
                    drogon::k404NotFound, "strategy not found", "strategy_not_found");
        expect_code(invoke(&StrategyCtrl::stat_workspace_file,
                           with_param(admin_req(), "path", "/abs"), std::string(target)),
                    drogon::k404NotFound, "strategy not found", "strategy_not_found");
        auto content_req = with_param(admin_req(), "path", "/abs");
        content_req->setParameter("offset", "bad");
        content_req->setParameter("tail", "10");
        expect_code(invoke(&StrategyCtrl::read_workspace_content, content_req, std::string(target)),
                    drogon::k404NotFound, "strategy not found", "strategy_not_found");
        auto download_req = with_param(admin_req(), "path", "../escape");
        download_req->addHeader("Range", "bytes=9-0");
        expect_code(
            invoke(&StrategyCtrl::download_workspace_file, download_req, std::string(target)),
            drogon::k404NotFound, "strategy not found", "strategy_not_found");
        auto stat_req = with_param(admin_req(), "kind", "bogus");
        expect_code(invoke(&StrategyCtrl::stat_registered_file, stat_req, std::string(target)),
                    drogon::k404NotFound, "strategy not found", "strategy_not_found");
        auto reg_dl_req = with_param(admin_req(), "kind", "bogus");
        expect_code(
            invoke(&StrategyCtrl::download_registered_file, reg_dl_req, std::string(target)),
            drogon::k404NotFound, "strategy not found", "strategy_not_found");
        auto log_dl_req = with_param(admin_req(), "name", "../escape.log");
        expect_code(invoke(&StrategyCtrl::download_log, log_dl_req, std::string(target)),
                    drogon::k404NotFound, "strategy not found", "strategy_not_found");
        auto file_req = with_param(admin_req(), "kind", "bogus");
        expect_code(invoke(&StrategyCtrl::read_file, file_req, std::string(target)),
                    drogon::k404NotFound, "strategy not found", "strategy_not_found");
        auto log_req = with_param(admin_req(), "name", "bad");
        expect_code(invoke(&StrategyCtrl::read_log_content, log_req, std::string(target)),
                    drogon::k404NotFound, "strategy not found", "strategy_not_found");
    }
}

TEST_F(StrategyControllerTest, WorkspaceQueryShapeErrorsReturn400InvalidBody) {
    const auto work = dir_ / "work";
    make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    make_file_with_content("work/ok.txt", "hello\n");
    make_file_with_content("work/app.log", "line1\nline2\n");
    prime_strategy_with("stg_demo", (work / "stg_demo").string(), {{"work_dir", work.string()}});

    for (const char* show : {"2", "true", "01", "yes", "-1"}) {
        SCOPED_TRACE(show);
        auto req = with_param(admin_req(), "path", "/abs");
        req->setParameter("show_hidden", show);
        expect_code(invoke(&StrategyCtrl::list_workspace_files, req, std::string("stg_demo")),
                    drogon::k400BadRequest, "bad request", "invalid_body");
    }
    // show_hidden 缺省 / 空 / "0" / "1" 合法（默认隐藏文件不列）。
    for (const char* show : {"", "0", "1"}) {
        auto req = with_param(admin_req(), "path", "");
        req->setParameter("show_hidden", show);
        auto resp = invoke(&StrategyCtrl::list_workspace_files, req, std::string("stg_demo"));
        ASSERT_EQ(resp->getStatusCode(), drogon::k200OK) << show;
    }

    // 参数形状先于路径校验：同一请求路径为绝对路径仍先回 invalid_body。
    for (const char* value : {"abc", "-1", "1.5", "+1", "", "18446744073709551616"}) {
        SCOPED_TRACE(value);
        auto offset_req = with_param(admin_req(), "path", "/abs");
        offset_req->setParameter("offset", value);
        expect_code(
            invoke(&StrategyCtrl::read_workspace_content, offset_req, std::string("stg_demo")),
            drogon::k400BadRequest, "bad request", "invalid_body");
    }
    for (const char* value : {"0", "1048577", "x", ""}) {
        SCOPED_TRACE(value);
        auto limit_req = with_param(admin_req(), "path", "/abs");
        limit_req->setParameter("limit", value);
        expect_code(
            invoke(&StrategyCtrl::read_workspace_content, limit_req, std::string("stg_demo")),
            drogon::k400BadRequest, "bad request", "invalid_body");
        auto tail_req = with_param(admin_req(), "path", "/abs");
        tail_req->setParameter("tail", value);
        expect_code(
            invoke(&StrategyCtrl::read_workspace_content, tail_req, std::string("stg_demo")),
            drogon::k400BadRequest, "bad request", "invalid_body");
    }
    // tail 与 offset / limit 同时出现 → invalid_body。
    for (const char* key : {"offset", "limit"}) {
        auto req = with_param(admin_req(), "path", "/abs");
        req->setParameter("tail", "10");
        req->setParameter(key, std::string(key) == "offset" ? "0" : "10");
        expect_code(invoke(&StrategyCtrl::read_workspace_content, req, std::string("stg_demo")),
                    drogon::k400BadRequest, "bad request", "invalid_body");
    }
    // tail 仅对日志文件有效：非日志文本 → invalid_body。
    auto non_log_tail = with_param(admin_req(), "path", "ok.txt");
    non_log_tail->setParameter("tail", "10");
    expect_code(
        invoke(&StrategyCtrl::read_workspace_content, non_log_tail, std::string("stg_demo")),
        drogon::k400BadRequest, "bad request", "invalid_body");

    // 合法形状可用：日志 tail / 文本显式 offset（segment）。
    auto log_req = with_param(admin_req(), "path", "app.log");
    log_req->setParameter("tail", "10");
    auto log_resp = invoke(&StrategyCtrl::read_workspace_content, log_req, std::string("stg_demo"));
    ASSERT_EQ(log_resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(log_resp).at("mode").get<std::string>(), "tail");
    auto segment_req = with_param(admin_req(), "path", "ok.txt");
    segment_req->setParameter("offset", "0");
    auto segment_resp =
        invoke(&StrategyCtrl::read_workspace_content, segment_req, std::string("stg_demo"));
    ASSERT_EQ(segment_resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(segment_resp).at("mode").get<std::string>(), "segment");
}

TEST_F(StrategyControllerTest, WorkspaceInvalidPathsReturn400AndMissingTargets404) {
    const auto work = dir_ / "work";
    make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    make_file_with_content("work/ok.txt", "hello\n");
    std::filesystem::create_directories(work / "subdir");
    prime_strategy_with("stg_demo", (work / "stg_demo").string(), {{"work_dir", work.string()}});

    const std::vector<std::string> bad_paths = {
        "/abs",
        "//server/share",
        "C:",
        "C:/x",
        "a/C:/b",
        "\\\\server\\share",
        "a\\b",
        "a//b",
        "a/",
        ".",
        "..",
        "a/.",
        "a/..",
        "a/./b",
        "a/../b",
        std::string("a\0b", 3),
        std::string(1, '\x01'),
        std::string(1, '\x7f'),
        std::string(4097, 'a'),
    };
    for (const std::string& path : bad_paths) {
        SCOPED_TRACE(path);
        expect_code(invoke(&StrategyCtrl::list_workspace_files,
                           with_param(admin_req(), "path", path), std::string("stg_demo")),
                    drogon::k400BadRequest, "invalid path", "invalid_path");
        expect_code(invoke(&StrategyCtrl::stat_workspace_file,
                           with_param(admin_req(), "path", path), std::string("stg_demo")),
                    drogon::k400BadRequest, "invalid path", "invalid_path");
        expect_code(invoke(&StrategyCtrl::read_workspace_content,
                           with_param(admin_req(), "path", path), std::string("stg_demo")),
                    drogon::k400BadRequest, "invalid path", "invalid_path");
        auto download_req = with_param(admin_req(), "path", path);
        download_req->addHeader("Range", "bytes=9-0");
        expect_code(
            invoke(&StrategyCtrl::download_workspace_file, download_req, std::string("stg_demo")),
            drogon::k400BadRequest, "invalid path", "invalid_path");
    }

    // 语法合法但目标不存在：404 file_not_found（路径校验先于 Range 校验）。
    expect_code(invoke(&StrategyCtrl::list_workspace_files,
                       with_param(admin_req(), "path", "missing.txt"), std::string("stg_demo")),
                drogon::k404NotFound, "file not found", "file_not_found");
    expect_code(invoke(&StrategyCtrl::stat_workspace_file,
                       with_param(admin_req(), "path", "missing.txt"), std::string("stg_demo")),
                drogon::k404NotFound, "file not found", "file_not_found");
    expect_code(invoke(&StrategyCtrl::read_workspace_content,
                       with_param(admin_req(), "path", "missing.txt"), std::string("stg_demo")),
                drogon::k404NotFound, "file not found", "file_not_found");
    auto missing_dl = with_param(admin_req(), "path", "missing.txt");
    missing_dl->addHeader("Range", "bytes=9-0");
    expect_code(invoke(&StrategyCtrl::download_workspace_file, missing_dl, std::string("stg_demo")),
                drogon::k404NotFound, "file not found", "file_not_found");

    // 列目录指向已存在文件 → 400 invalid_path（实现约定，写测固定）。
    expect_code(invoke(&StrategyCtrl::list_workspace_files,
                       with_param(admin_req(), "path", "ok.txt"), std::string("stg_demo")),
                drogon::k400BadRequest, "invalid path", "invalid_path");

    // 目录：列目录 / stat 成功，content → 400 not_text_file，download → 404 file_not_found。
    auto list_dir = invoke(&StrategyCtrl::list_workspace_files,
                           with_param(admin_req(), "path", "subdir"), std::string("stg_demo"));
    ASSERT_EQ(list_dir->getStatusCode(), drogon::k200OK);
    const auto dir_body = parse_body(list_dir);
    EXPECT_EQ(dir_body.at("path").get<std::string>(), "subdir");
    EXPECT_TRUE(dir_body.at("entries").is_array());
    EXPECT_TRUE(dir_body.at("entries").empty());

    auto stat_dir = invoke(&StrategyCtrl::stat_workspace_file,
                           with_param(admin_req(), "path", "subdir"), std::string("stg_demo"));
    ASSERT_EQ(stat_dir->getStatusCode(), drogon::k200OK);
    const auto stat_dir_body = parse_body(stat_dir);
    EXPECT_EQ(stat_dir_body.at("type").get<std::string>(), "directory");
    expect_code(invoke(&StrategyCtrl::read_workspace_content,
                       with_param(admin_req(), "path", "subdir"), std::string("stg_demo")),
                drogon::k400BadRequest, "not text file", "not_text_file");
    expect_code(invoke(&StrategyCtrl::download_workspace_file,
                       with_param(admin_req(), "path", "subdir"), std::string("stg_demo")),
                drogon::k404NotFound, "file not found", "file_not_found");
}

TEST_F(StrategyControllerTest, WorkspaceForbiddenPathsSymlinksAndSystemDirsReturn403) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    make_file_with_content("work/ok.txt", "hello\n");
    make_file_with_content("outside/secret.txt", "secret\n");
    const auto configs = dztrader::paths::configs();
    const auto home = dztrader::paths::home();
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});

#if !defined(_WIN32)
    std::error_code link_ec;
    std::filesystem::create_symlink(dir_ / "outside" / "secret.txt", work / "link_out.txt",
                                    link_ec);
    ASSERT_FALSE(link_ec);
    std::filesystem::create_symlink(work / "ok.txt", work / "link_in.txt", link_ec);
    ASSERT_FALSE(link_ec);
    std::filesystem::create_symlink(dir_ / "outside", work / "link_dir", link_ec);
    ASSERT_FALSE(link_ec);
    std::filesystem::create_symlink(dir_ / "missing-target.txt", work / "dangling.txt", link_ec);
    ASSERT_FALSE(link_ec);
    for (const char* path :
         {"link_out.txt", "link_in.txt", "link_dir", "link_dir/secret.txt", "dangling.txt"}) {
        SCOPED_TRACE(path);
        expect_code(invoke(&StrategyCtrl::list_workspace_files,
                           with_param(admin_req(), "path", path), std::string("stg_demo")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
        expect_code(invoke(&StrategyCtrl::stat_workspace_file,
                           with_param(admin_req(), "path", path), std::string("stg_demo")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
        expect_code(invoke(&StrategyCtrl::read_workspace_content,
                           with_param(admin_req(), "path", path), std::string("stg_demo")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
        expect_code(invoke(&StrategyCtrl::download_workspace_file,
                           with_param(admin_req(), "path", path), std::string("stg_demo")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
    }
#endif

    // 系统数据目录禁止作为根内可浏览区 / 直接访问目标（含目录自身与不存在路径）。
    (void)dztrader::paths::db();
    (void)dztrader::paths::shm();
    (void)dztrader::paths::logs();
    (void)dztrader::paths::cache();
    prime_strategy_with("stg_home", exe, {{"work_dir", home.string()}});
    for (const char* path : {"configs", "configs/webui.json", "db", "db/x.db", "shm", "shm/x",
                             "logs", "logs/app.log", "cache", "cache/x", "flow", "flow/x"}) {
        SCOPED_TRACE(path);
        expect_code(invoke(&StrategyCtrl::list_workspace_files,
                           with_param(admin_req(), "path", path), std::string("stg_home")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
        expect_code(invoke(&StrategyCtrl::stat_workspace_file,
                           with_param(admin_req(), "path", path), std::string("stg_home")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
        expect_code(invoke(&StrategyCtrl::read_workspace_content,
                           with_param(admin_req(), "path", path), std::string("stg_home")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
        expect_code(invoke(&StrategyCtrl::download_workspace_file,
                           with_param(admin_req(), "path", path), std::string("stg_home")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
    }
    // 列根目录时过滤系统数据目录条目。
    auto home_list = invoke(&StrategyCtrl::list_workspace_files,
                            with_param(admin_req(), "path", ""), std::string("stg_home"));
    ASSERT_EQ(home_list->getStatusCode(), drogon::k200OK);
    const auto home_names = workspace_entry_names(parse_body(home_list));
    for (const char* hidden_dir : {"configs", "db", "shm", "logs", "cache", "flow"}) {
        SCOPED_TRACE(hidden_dir);
        EXPECT_EQ(std::find(home_names.begin(), home_names.end(), hidden_dir), home_names.end());
    }

    // 根自身落在系统数据目录 → 403。
    prime_strategy_with("stg_sysroot", exe, {{"work_dir", dztrader::paths::logs().string()}});
    for (const char* path : {"", "x.log"}) {
        SCOPED_TRACE(path);
        expect_code(invoke(&StrategyCtrl::list_workspace_files,
                           with_param(admin_req(), "path", path), std::string("stg_sysroot")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
        expect_code(invoke(&StrategyCtrl::stat_workspace_file,
                           with_param(admin_req(), "path", path), std::string("stg_sysroot")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
        expect_code(invoke(&StrategyCtrl::read_workspace_content,
                           with_param(admin_req(), "path", path), std::string("stg_sysroot")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
        expect_code(invoke(&StrategyCtrl::download_workspace_file,
                           with_param(admin_req(), "path", path), std::string("stg_sysroot")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
    }

    // 登记 config / readme 指向入口 exe（即使旧配置已登记）→ 快捷入口全部 403。
    prime_strategy_with(
        "stg_alias", exe,
        {{"work_dir", work.string()}, {"config_path", exe}, {"readme_path", "stg_demo"}});
    for (const char* kind : {"config", "readme"}) {
        SCOPED_TRACE(kind);
        expect_code(invoke(&StrategyCtrl::read_file, with_param(admin_req(), "kind", kind),
                           std::string("stg_alias")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
        expect_code(invoke(&StrategyCtrl::stat_registered_file,
                           with_param(admin_req(), "kind", kind), std::string("stg_alias")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
        expect_code(invoke(&StrategyCtrl::download_registered_file,
                           with_param(admin_req(), "kind", kind), std::string("stg_alias")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
    }

    // 登记 exe / config / readme 指向系统数据目录（logs/db/flow 等）→ 快捷入口全部 403。
    for (const std::filesystem::path& sys_dir :
         {dztrader::paths::db(), dztrader::paths::logs(), home / "flow"}) {
        SCOPED_TRACE(sys_dir.string());
        prime_strategy_with("stg_sys_kind", exe,
                            {{"work_dir", work.string()},
                             {"config_path", (sys_dir / "cfg.json").string()},
                             {"readme_path", (sys_dir / "readme.md").string()}});
        for (const char* kind : {"config", "readme"}) {
            SCOPED_TRACE(kind);
            expect_code(invoke(&StrategyCtrl::read_file, with_param(admin_req(), "kind", kind),
                               std::string("stg_sys_kind")),
                        drogon::k403Forbidden, "file forbidden", "file_forbidden");
            expect_code(invoke(&StrategyCtrl::stat_registered_file,
                               with_param(admin_req(), "kind", kind), std::string("stg_sys_kind")),
                        drogon::k403Forbidden, "file forbidden", "file_forbidden");
            expect_code(invoke(&StrategyCtrl::download_registered_file,
                               with_param(admin_req(), "kind", kind), std::string("stg_sys_kind")),
                        drogon::k403Forbidden, "file forbidden", "file_forbidden");
        }
        prime_strategy_with("stg_sys_exe", (sys_dir / "stg_demo").string(),
                            {{"work_dir", work.string()}});
        expect_code(
            invoke(&StrategyCtrl::read_file, with_param(admin_req(), "kind", "entry_source"),
                   std::string("stg_sys_exe")),
            drogon::k403Forbidden, "file forbidden", "file_forbidden");
        expect_code(
            invoke(&StrategyCtrl::stat_registered_file,
                   with_param(admin_req(), "kind", "entry_source"), std::string("stg_sys_exe")),
            drogon::k403Forbidden, "file forbidden", "file_forbidden");
        expect_code(
            invoke(&StrategyCtrl::download_registered_file,
                   with_param(admin_req(), "kind", "entry_source"), std::string("stg_sys_exe")),
            drogon::k403Forbidden, "file forbidden", "file_forbidden");
    }

#if !defined(_WIN32)
    // 根外绝对登记路径的父目录中间 symlink 分量 → 快捷入口全部 403。
    const auto ext_real = dir_ / "ext_real";
    std::filesystem::create_directories(ext_real);
    make_file_with_content("ext_real/app.json", "{}\n");
    std::error_code ext_ec;
    std::filesystem::create_symlink(ext_real, dir_ / "ext_link", ext_ec);
    ASSERT_FALSE(ext_ec);
    prime_strategy_with(
        "stg_extlink", exe,
        {{"work_dir", work.string()}, {"config_path", (dir_ / "ext_link" / "app.json").string()}});
    expect_code(invoke(&StrategyCtrl::read_file, with_param(admin_req(), "kind", "config"),
                       std::string("stg_extlink")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
    expect_code(invoke(&StrategyCtrl::stat_registered_file,
                       with_param(admin_req(), "kind", "config"), std::string("stg_extlink")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
    expect_code(invoke(&StrategyCtrl::download_registered_file,
                       with_param(admin_req(), "kind", "config"), std::string("stg_extlink")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
#endif

    // 登记 logs_dir 落在系统数据目录 → 列表 / 内容 / 下载均 403。
    for (const std::filesystem::path& sys_dir : {dztrader::paths::logs(), home / "flow", configs}) {
        prime_strategy_with("stg_logs_sys", exe,
                            {{"work_dir", work.string()}, {"logs_dir", sys_dir.string()}});
        expect_code(invoke(&StrategyCtrl::list_logs, admin_req(), std::string("stg_logs_sys")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
        expect_code(invoke(&StrategyCtrl::read_log_content,
                           with_param(admin_req(), "name", "a.log"), std::string("stg_logs_sys")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
        expect_code(invoke(&StrategyCtrl::download_log, with_param(admin_req(), "name", "a.log"),
                           std::string("stg_logs_sys")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
    }
}

TEST_F(StrategyControllerTest, ListWorkspaceFilesEntriesHiddenSortingAndState) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\necho strategy\n");
    make_workspace_file_executable(exe);
    make_file_with_content("work/a.txt", "hello\n");
    make_file_with_content("work/b.py", "#!/usr/bin/env python3\nprint(1)\n");
    make_file_with_content("work/big.txt", std::string(kStrategyFileReadLimit + 1, 'A'));
    make_file_with_content("work/data.bin", std::string("a\0b", 3));
    make_file_with_content("work/run.log", "line1\nline2\n");
    make_file_with_content("work/subdir/child.txt", "child\n");
    make_file_with_content("work/.hidden.txt", "hidden\n");
    prime_strategy_with(
        "stg_demo", exe,
        {{"work_dir", work.string()}, {"config_path", "a.txt"}, {"readme_path", "b.py"}});

    const std::regex mtime_shape(R"(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(\.\d+)?)");
    auto list_root = [this](const std::string& show_hidden) {
        if (show_hidden == "unset") {
            return invoke(&StrategyCtrl::list_workspace_files, with_param(admin_req(), "path", ""),
                          std::string("stg_demo"));
        }
        auto req = with_param(admin_req(), "path", "");
        req->setParameter("show_hidden", show_hidden);
        return invoke(&StrategyCtrl::list_workspace_files, req, std::string("stg_demo"));
    };

    auto resp = list_root("unset");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    EXPECT_EQ(body.at("path").get<std::string>(), "");
    EXPECT_EQ(body.at("state").get<std::string>(), "writable");
    const std::vector<std::string> expected = {"a.txt",   "b.py",     "big.txt", "data.bin",
                                               "run.log", "stg_demo", "subdir"};
    EXPECT_EQ(workspace_entry_names(body), expected);

    const auto* a_entry = find_workspace_entry(body, "a.txt");
    ASSERT_NE(a_entry, nullptr);
    EXPECT_EQ(a_entry->at("type"), "file");
    EXPECT_EQ(a_entry->at("path"), "a.txt");
    EXPECT_EQ(a_entry->at("size").get<std::size_t>(), 6u);
    EXPECT_TRUE(std::regex_match(a_entry->at("mtime").get<std::string>(), mtime_shape));
    EXPECT_EQ(a_entry->at("text"), true);
    EXPECT_EQ(a_entry->at("binary"), false);
    EXPECT_EQ(a_entry->at("is_log"), false);
    EXPECT_EQ(a_entry->at("registered"), true);
    EXPECT_EQ(a_entry->at("executable").get<bool>(), workspace_default_executable());
    EXPECT_EQ(a_entry->at("editable"), true);
    EXPECT_FALSE(a_entry->contains("read_only_reason"));

    const auto* b_entry = find_workspace_entry(body, "b.py");
    ASSERT_NE(b_entry, nullptr);
    EXPECT_EQ(b_entry->at("registered"), true);
    EXPECT_EQ(b_entry->at("text"), true);
    EXPECT_EQ(b_entry->at("editable"), true);
    EXPECT_FALSE(b_entry->contains("read_only_reason"));

    const auto* big_entry = find_workspace_entry(body, "big.txt");
    ASSERT_NE(big_entry, nullptr);
    EXPECT_EQ(big_entry->at("size").get<std::size_t>(), kStrategyFileReadLimit + 1);
    EXPECT_EQ(big_entry->at("text"), true);
    EXPECT_EQ(big_entry->at("binary"), false);
    EXPECT_EQ(big_entry->at("editable"), false);
    EXPECT_EQ(big_entry->at("read_only_reason"), "too_large");
    EXPECT_EQ(big_entry->at("registered"), false);
    EXPECT_EQ(big_entry->at("is_log"), false);

    const auto* bin_entry = find_workspace_entry(body, "data.bin");
    ASSERT_NE(bin_entry, nullptr);
    EXPECT_EQ(bin_entry->at("text"), false);
    EXPECT_EQ(bin_entry->at("binary"), true);
    EXPECT_EQ(bin_entry->at("editable"), false);
    EXPECT_EQ(bin_entry->at("read_only_reason"), "binary");
    EXPECT_EQ(bin_entry->at("is_log"), false);
    EXPECT_EQ(bin_entry->at("executable").get<bool>(), workspace_default_executable());
    EXPECT_EQ(bin_entry->at("registered"), false);

    const auto* log_entry = find_workspace_entry(body, "run.log");
    ASSERT_NE(log_entry, nullptr);
    EXPECT_EQ(log_entry->at("text"), true);
    EXPECT_EQ(log_entry->at("binary"), false);
    EXPECT_EQ(log_entry->at("is_log"), true);
    EXPECT_EQ(log_entry->at("editable"), true);
    EXPECT_FALSE(log_entry->contains("read_only_reason"));

    const auto* exe_entry = find_workspace_entry(body, "stg_demo");
    ASSERT_NE(exe_entry, nullptr);
    EXPECT_EQ(exe_entry->at("text"), true);
    EXPECT_EQ(exe_entry->at("editable"), false);
    EXPECT_EQ(exe_entry->at("read_only_reason"), "entry_exe");
    EXPECT_EQ(exe_entry->at("registered"), true);
    EXPECT_EQ(exe_entry->at("executable"), true);

    const auto* dir_entry = find_workspace_entry(body, "subdir");
    ASSERT_NE(dir_entry, nullptr);
    EXPECT_EQ(dir_entry->at("type"), "directory");
    EXPECT_EQ(dir_entry->at("path"), "subdir");
    EXPECT_EQ(dir_entry->at("registered"), false);
    EXPECT_EQ(dir_entry->at("editable"), false);
    EXPECT_EQ(dir_entry->at("read_only_reason"), "not_text");
    EXPECT_FALSE(dir_entry->contains("size"));
    EXPECT_FALSE(dir_entry->contains("text"));
    EXPECT_FALSE(dir_entry->contains("binary"));
    EXPECT_FALSE(dir_entry->contains("is_log"));
    EXPECT_FALSE(dir_entry->contains("executable"));
    ASSERT_TRUE(dir_entry->contains("mtime"));
    EXPECT_TRUE(std::regex_match(dir_entry->at("mtime").get<std::string>(), mtime_shape));

    // 隐藏文件默认不列；show_hidden=1 时列入并按 name 升序；显式 0 与缺省一致。
    auto hidden_resp = list_root("1");
    ASSERT_EQ(hidden_resp->getStatusCode(), drogon::k200OK);
    const auto hidden_body = parse_body(hidden_resp);
    const auto hidden_names = workspace_entry_names(hidden_body);
    ASSERT_FALSE(hidden_names.empty());
    EXPECT_EQ(hidden_names.front(), ".hidden.txt");
    EXPECT_EQ(hidden_names.size(), expected.size() + 1);
    const auto* hidden_entry = find_workspace_entry(hidden_body, ".hidden.txt");
    ASSERT_NE(hidden_entry, nullptr);
    EXPECT_EQ(hidden_entry->at("type"), "file");
    EXPECT_EQ(hidden_entry->at("text"), true);
    EXPECT_EQ(hidden_entry->at("editable"), true);
    EXPECT_EQ(hidden_entry->at("registered"), false);
    auto zero_resp = list_root("0");
    ASSERT_EQ(zero_resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(workspace_entry_names(parse_body(zero_resp)), expected);
    auto empty_show_resp = list_root("");
    ASSERT_EQ(empty_show_resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(workspace_entry_names(parse_body(empty_show_resp)), expected);

    // 子目录列表：path 为根相对累计路径。
    auto sub_resp = invoke(&StrategyCtrl::list_workspace_files,
                           with_param(admin_req(), "path", "subdir"), std::string("stg_demo"));
    ASSERT_EQ(sub_resp->getStatusCode(), drogon::k200OK);
    const auto sub_body = parse_body(sub_resp);
    EXPECT_EQ(sub_body.at("path").get<std::string>(), "subdir");
    EXPECT_EQ(workspace_entry_names(sub_body), (std::vector<std::string>{"child.txt"}));
    const auto* child = find_workspace_entry(sub_body, "child.txt");
    ASSERT_NE(child, nullptr);
    EXPECT_EQ(child->at("path"), "subdir/child.txt");
    EXPECT_EQ(child->at("editable"), true);

    // 状态机：writable 当且仅当 (!enabled && Stopped) 或 (Crashed && !restart_pending)。
    struct StateCase {
        bool enabled;
        const char* state;
        bool restart_pending;
        bool writable;
    };
    const std::vector<StateCase> cases = {
        {false, "Stopped", false, true},   {false, "Running", false, false},
        {false, "Starting", false, false}, {false, "Stopping", false, false},
        {true, "Stopped", false, false},   {false, "Crashed", false, true},
        {true, "Crashed", false, true},    {false, "Crashed", true, false},
        {true, "Crashed", true, false},
    };
    for (const auto& state_case : cases) {
        SCOPED_TRACE(std::string(state_case.state) +
                     (state_case.enabled ? "+enabled" : "+disabled") +
                     (state_case.restart_pending ? "+pending" : ""));
        prime_strategy_with("stg_demo", exe,
                            {{"work_dir", work.string()},
                             {"config_path", "a.txt"},
                             {"readme_path", "b.py"},
                             {"enabled", state_case.enabled}});
        set_status_json("stg_demo",
                        nlohmann::json{{"state", state_case.state},
                                       {"restart_pending", state_case.restart_pending}});
        auto state_resp = invoke(&StrategyCtrl::list_workspace_files,
                                 with_param(admin_req(), "path", ""), std::string("stg_demo"));
        ASSERT_EQ(state_resp->getStatusCode(), drogon::k200OK);
        const auto state_body = parse_body(state_resp);
        EXPECT_EQ(state_body.at("state").get<std::string>(),
                  state_case.writable ? "writable" : "read_only");
        const auto* state_a = find_workspace_entry(state_body, "a.txt");
        ASSERT_NE(state_a, nullptr);
        EXPECT_EQ(state_a->at("editable").get<bool>(), state_case.writable);
        if (state_case.writable) {
            EXPECT_FALSE(state_a->contains("read_only_reason"));
        } else {
            EXPECT_EQ(state_a->at("read_only_reason").get<std::string>(), "state_protected");
        }
        // 优先级：entry_exe / binary / too_large 不受状态门影响。
        const auto* state_exe = find_workspace_entry(state_body, "stg_demo");
        ASSERT_NE(state_exe, nullptr);
        EXPECT_EQ(state_exe->at("read_only_reason").get<std::string>(), "entry_exe");
        const auto* state_bin = find_workspace_entry(state_body, "data.bin");
        ASSERT_NE(state_bin, nullptr);
        EXPECT_EQ(state_bin->at("read_only_reason").get<std::string>(), "binary");
        const auto* state_big = find_workspace_entry(state_body, "big.txt");
        ASSERT_NE(state_big, nullptr);
        EXPECT_EQ(state_big->at("read_only_reason").get<std::string>(), "too_large");
        const auto* state_log = find_workspace_entry(state_body, "run.log");
        ASSERT_NE(state_log, nullptr);
        EXPECT_EQ(state_log->at("editable").get<bool>(), state_case.writable);
        if (state_case.writable) {
            EXPECT_FALSE(state_log->contains("read_only_reason"));
        } else {
            EXPECT_EQ(state_log->at("read_only_reason").get<std::string>(), "state_protected");
        }
    }

    // enabled 非 bool 按 false；状态缺省 / 缺 state 按 Stopped → writable。
    prime_strategy_with(
        "stg_demo", exe,
        {{"work_dir", work.string()}, {"config_path", "a.txt"}, {"enabled", "yes"}});
    set_status_json("stg_demo", nlohmann::json::object());
    auto default_resp = invoke(&StrategyCtrl::list_workspace_files,
                               with_param(admin_req(), "path", ""), std::string("stg_demo"));
    ASSERT_EQ(default_resp->getStatusCode(), drogon::k200OK);
    const auto default_body = parse_body(default_resp);
    EXPECT_EQ(default_body.at("state").get<std::string>(), "writable");
    const auto* default_a = find_workspace_entry(default_body, "a.txt");
    ASSERT_NE(default_a, nullptr);
    EXPECT_EQ(default_a->at("editable"), true);
    EXPECT_FALSE(default_a->contains("read_only_reason"));
}

#if !defined(_WIN32)
TEST_F(StrategyControllerTest, ListWorkspaceFilesListsSymlinkEntries) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    make_file_with_content("work/a.txt", "hello\n");
    std::error_code ec;
    std::filesystem::create_symlink(work / "a.txt", work / "link.txt", ec);
    ASSERT_FALSE(ec);
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});

    auto resp = invoke(&StrategyCtrl::list_workspace_files, with_param(admin_req(), "path", ""),
                       std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    EXPECT_EQ(workspace_entry_names(body),
              (std::vector<std::string>{"a.txt", "link.txt", "stg_demo"}));
    const auto* link = find_workspace_entry(body, "link.txt");
    ASSERT_NE(link, nullptr);
    EXPECT_EQ(link->at("type"), "symlink");
    EXPECT_EQ(link->at("path"), "link.txt");
    EXPECT_EQ(link->at("registered"), false);
    EXPECT_EQ(link->at("editable"), false);
    EXPECT_EQ(link->at("read_only_reason"), "not_text");
    EXPECT_FALSE(link->contains("size"));
    EXPECT_FALSE(link->contains("text"));
    EXPECT_FALSE(link->contains("binary"));
    EXPECT_FALSE(link->contains("is_log"));
    EXPECT_FALSE(link->contains("executable"));
}
#endif

TEST_F(StrategyControllerTest, WorkspaceStatTextBinaryExeTooLargeDirectoryAndState) {
    const auto work = dir_ / "work";
    const std::string elf = std::string(
                                "\x7f"
                                "ELF",
                                4) +
                            std::string(8, '\0');
    const std::string exe = make_file_with_content("work/stg_demo", elf);
    make_workspace_file_executable(exe);
    const std::string text_path = make_file_with_content("work/text.txt", "a\r\nb\r\n");
    make_file_with_content("work/lf.txt", "a\nb\n");
    make_file_with_content("work/mixed.txt", "a\nb\r\n");
    make_file_with_content("work/data.bin", std::string("a\0b", 3));
    make_file_with_content("work/big.txt", std::string(kStrategyFileReadLimit + 10, 'A'));
    const std::string cfg_path = make_file_with_content("work/cfg.json", "{\"a\": 1}\n");
    std::filesystem::create_directories(work / "subdir");
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", work.string()}, {"config_path", "cfg.json"}});
    const std::regex mtime_shape(R"(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(\.\d+)?)");

    auto stat = [this](const std::string& path) {
        return invoke(&StrategyCtrl::stat_workspace_file, with_param(admin_req(), "path", path),
                      std::string("stg_demo"));
    };

    auto text_resp = stat("text.txt");
    ASSERT_EQ(text_resp->getStatusCode(), drogon::k200OK);
    const auto text_body = parse_body(text_resp);
    EXPECT_EQ(text_body.at("name"), "text.txt");
    EXPECT_EQ(text_body.at("path"), "text.txt");
    EXPECT_EQ(text_body.at("type"), "file");
    EXPECT_EQ(text_body.at("registered"), false);
    EXPECT_EQ(text_body.at("size").get<std::size_t>(), 6u);
    EXPECT_TRUE(std::regex_match(text_body.at("mtime").get<std::string>(), mtime_shape));
    EXPECT_EQ(text_body.at("text"), true);
    EXPECT_EQ(text_body.at("binary"), false);
    EXPECT_EQ(text_body.at("is_log"), false);
    EXPECT_EQ(text_body.at("executable").get<bool>(), workspace_default_executable());
    EXPECT_EQ(text_body.at("editable"), true);
    EXPECT_FALSE(text_body.contains("read_only_reason"));
    EXPECT_EQ(text_body.at("etag").get<std::string>().size(), 16u);
    EXPECT_EQ(text_body.at("encoding"), "utf-8");
    EXPECT_EQ(text_body.at("line_ending"), "crlf");
    (void)text_path;

    EXPECT_EQ(parse_body(stat("lf.txt")).at("line_ending").get<std::string>(), "lf");
    EXPECT_EQ(parse_body(stat("mixed.txt")).at("line_ending").get<std::string>(), "mixed");

    auto cfg_resp = stat("cfg.json");
    ASSERT_EQ(cfg_resp->getStatusCode(), drogon::k200OK);
    const auto cfg_body = parse_body(cfg_resp);
    EXPECT_EQ(cfg_body.at("registered"), true);
    EXPECT_EQ(cfg_body.at("editable"), true);
    EXPECT_EQ(cfg_body.at("encoding"), "utf-8");
    EXPECT_EQ(cfg_body.at("line_ending"), "lf");
    const std::string cfg_etag = cfg_body.at("etag").get<std::string>();
    EXPECT_EQ(cfg_etag, disk_config_etag(cfg_path));
    EXPECT_EQ(parse_body(invoke(&StrategyCtrl::read_file, with_param(admin_req(), "kind", "config"),
                                std::string("stg_demo")))
                  .at("etag")
                  .get<std::string>(),
              cfg_etag);

    auto bin_resp = stat("data.bin");
    ASSERT_EQ(bin_resp->getStatusCode(), drogon::k200OK);
    const auto bin_body = parse_body(bin_resp);
    EXPECT_EQ(bin_body.at("type"), "file");
    EXPECT_EQ(bin_body.at("size").get<std::size_t>(), 3u);
    EXPECT_EQ(bin_body.at("text"), false);
    EXPECT_EQ(bin_body.at("binary"), true);
    EXPECT_EQ(bin_body.at("editable"), false);
    EXPECT_EQ(bin_body.at("read_only_reason"), "binary");
    EXPECT_EQ(bin_body.at("is_log"), false);
    EXPECT_EQ(bin_body.at("executable").get<bool>(), workspace_default_executable());
    EXPECT_FALSE(bin_body.contains("etag"));
    EXPECT_FALSE(bin_body.contains("encoding"));
    EXPECT_FALSE(bin_body.contains("line_ending"));

    auto big_resp = stat("big.txt");
    ASSERT_EQ(big_resp->getStatusCode(), drogon::k200OK);
    const auto big_body = parse_body(big_resp);
    EXPECT_EQ(big_body.at("size").get<std::size_t>(), kStrategyFileReadLimit + 10);
    EXPECT_EQ(big_body.at("text"), true);
    EXPECT_EQ(big_body.at("binary"), false);
    EXPECT_EQ(big_body.at("editable"), false);
    EXPECT_EQ(big_body.at("read_only_reason"), "too_large");
    EXPECT_TRUE(big_body.contains("etag"));
    EXPECT_EQ(big_body.at("encoding"), "utf-8");
    EXPECT_EQ(big_body.at("line_ending"), "lf");

    auto exe_resp = stat("stg_demo");
    ASSERT_EQ(exe_resp->getStatusCode(), drogon::k200OK);
    const auto exe_body = parse_body(exe_resp);
    EXPECT_EQ(exe_body.at("registered"), true);
    EXPECT_EQ(exe_body.at("size").get<std::size_t>(), elf.size());
    EXPECT_EQ(exe_body.at("text"), false);
    EXPECT_EQ(exe_body.at("binary"), true);
    EXPECT_EQ(exe_body.at("editable"), false);
    EXPECT_EQ(exe_body.at("read_only_reason"), "entry_exe");
    EXPECT_EQ(exe_body.at("executable"), true);
    EXPECT_EQ(exe_body.at("is_log"), false);
    EXPECT_FALSE(exe_body.contains("etag"));
    EXPECT_FALSE(exe_body.contains("encoding"));
    EXPECT_FALSE(exe_body.contains("line_ending"));

    auto dir_resp = stat("subdir");
    ASSERT_EQ(dir_resp->getStatusCode(), drogon::k200OK);
    const auto dir_body = parse_body(dir_resp);
    EXPECT_EQ(dir_body.at("type"), "directory");
    EXPECT_EQ(dir_body.at("name"), "subdir");
    EXPECT_EQ(dir_body.at("path"), "subdir");
    EXPECT_EQ(dir_body.at("registered"), false);
    EXPECT_EQ(dir_body.at("editable"), false);
    EXPECT_EQ(dir_body.at("read_only_reason"), "not_text");
    ASSERT_TRUE(dir_body.contains("mtime"));
    EXPECT_TRUE(std::regex_match(dir_body.at("mtime").get<std::string>(), mtime_shape));
    EXPECT_FALSE(dir_body.contains("etag"));
    EXPECT_FALSE(dir_body.contains("encoding"));
    EXPECT_FALSE(dir_body.contains("line_ending"));

    auto root_resp = stat("");
    ASSERT_EQ(root_resp->getStatusCode(), drogon::k200OK);
    const auto root_body = parse_body(root_resp);
    EXPECT_EQ(root_body.at("name"), "work");
    EXPECT_EQ(root_body.at("path"), "");
    EXPECT_EQ(root_body.at("type"), "directory");
    EXPECT_EQ(root_body.at("editable"), false);
    EXPECT_EQ(root_body.at("read_only_reason"), "not_text");
    ASSERT_TRUE(root_body.contains("mtime"));

    expect_code(stat("missing.txt"), drogon::k404NotFound, "file not found", "file_not_found");

    // 只读态（Running）：文本 editable=false + state_protected；etag 仍返回。
    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}, {"restart_pending", false}});
    auto ro_resp = stat("text.txt");
    ASSERT_EQ(ro_resp->getStatusCode(), drogon::k200OK);
    const auto ro_body = parse_body(ro_resp);
    EXPECT_EQ(ro_body.at("editable"), false);
    EXPECT_EQ(ro_body.at("read_only_reason"), "state_protected");
    EXPECT_TRUE(ro_body.contains("etag"));
    const auto ro_big = parse_body(stat("big.txt"));
    EXPECT_EQ(ro_big.at("read_only_reason"), "too_large");
    const auto ro_bin = parse_body(stat("data.bin"));
    EXPECT_EQ(ro_bin.at("read_only_reason"), "binary");
    const auto ro_exe = parse_body(stat("stg_demo"));
    EXPECT_EQ(ro_exe.at("read_only_reason"), "entry_exe");

    // Crashed && !restart_pending → writable；writable 文本 editable=true 且无 reason。
    set_status_json("stg_demo", nlohmann::json{{"state", "Crashed"}, {"restart_pending", true}});
    auto pending_body = parse_body(stat("text.txt"));
    EXPECT_EQ(pending_body.at("editable"), false);
    EXPECT_EQ(pending_body.at("read_only_reason"), "state_protected");
    set_status_json("stg_demo", nlohmann::json{{"state", "Crashed"}, {"restart_pending", false}});
    auto writable_resp = stat("text.txt");
    ASSERT_EQ(writable_resp->getStatusCode(), drogon::k200OK);
    const auto writable_body = parse_body(writable_resp);
    EXPECT_EQ(writable_body.at("editable"), true);
    EXPECT_FALSE(writable_body.contains("read_only_reason"));

    // 旧快捷入口 /file/stat?kind=：形状同工作区 stat；根内路径给根相对 path。
    auto stat_kind = [this](const std::string& kind) {
        return invoke(&StrategyCtrl::stat_registered_file, with_param(admin_req(), "kind", kind),
                      std::string("stg_demo"));
    };
    auto exe_stat_resp = stat_kind("entry_source");
    ASSERT_EQ(exe_stat_resp->getStatusCode(), drogon::k200OK);
    const auto exe_stat = parse_body(exe_stat_resp);
    EXPECT_EQ(exe_stat.at("name"), "stg_demo");
    EXPECT_EQ(exe_stat.at("path"), "stg_demo");
    EXPECT_EQ(exe_stat.at("registered"), true);
    EXPECT_EQ(exe_stat.at("type"), "file");
    EXPECT_EQ(exe_stat.at("binary"), true);
    EXPECT_EQ(exe_stat.at("editable"), false);
    EXPECT_EQ(exe_stat.at("read_only_reason"), "entry_exe");
    EXPECT_EQ(exe_stat.at("executable"), true);
    EXPECT_FALSE(exe_stat.contains("etag"));

    auto cfg_stat_resp = stat_kind("config");
    ASSERT_EQ(cfg_stat_resp->getStatusCode(), drogon::k200OK);
    const auto cfg_stat = parse_body(cfg_stat_resp);
    EXPECT_EQ(cfg_stat.at("name"), "cfg.json");
    EXPECT_EQ(cfg_stat.at("path"), "cfg.json");
    EXPECT_EQ(cfg_stat.at("registered"), true);
    EXPECT_EQ(cfg_stat.at("text"), true);
    EXPECT_EQ(cfg_stat.at("editable"), true);
    EXPECT_EQ(cfg_stat.at("etag").get<std::string>(), cfg_etag);
    EXPECT_EQ(cfg_stat.at("encoding"), "utf-8");
    EXPECT_EQ(cfg_stat.at("line_ending"), "lf");

    expect_code(stat_kind("readme"), drogon::k404NotFound, "file not registered",
                "file_not_registered");
    expect_code(stat_kind("bogus"), drogon::k400BadRequest, "invalid file kind",
                "invalid_file_kind");

    // 已登记但磁盘缺失 → 404 file_not_found；符号链接目标 → 403（POSIX）。
    prime_strategy_with(
        "stg_missing", exe,
        {{"work_dir", work.string()}, {"config_path", (dir_ / "missing.json").string()}});
    expect_code(invoke(&StrategyCtrl::stat_registered_file,
                       with_param(admin_req(), "kind", "config"), std::string("stg_missing")),
                drogon::k404NotFound, "file not found", "file_not_found");
    expect_code(invoke(&StrategyCtrl::download_registered_file,
                       with_param(admin_req(), "kind", "config"), std::string("stg_missing")),
                drogon::k404NotFound, "file not found", "file_not_found");
#if !defined(_WIN32)
    std::error_code link_ec;
    std::filesystem::create_symlink(cfg_path, work / "link_cfg.json", link_ec);
    ASSERT_FALSE(link_ec);
    prime_strategy_with("stg_link", exe,
                        {{"work_dir", work.string()}, {"config_path", "link_cfg.json"}});
    expect_code(invoke(&StrategyCtrl::stat_registered_file,
                       with_param(admin_req(), "kind", "config"), std::string("stg_link")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
    expect_code(invoke(&StrategyCtrl::download_registered_file,
                       with_param(admin_req(), "kind", "config"), std::string("stg_link")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
    expect_code(invoke(&StrategyCtrl::read_file, with_param(admin_req(), "kind", "config"),
                       std::string("stg_link")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
#endif
}

static void expect_json_strings_have_no_path_separator(const nlohmann::json& value) {
    if (value.is_string()) {
        const std::string text = value.get<std::string>();
        EXPECT_EQ(text.find('/'), std::string::npos) << text;
        EXPECT_EQ(text.find('\\'), std::string::npos) << text;
    } else if (value.is_object()) {
        for (auto it = value.begin(); it != value.end(); ++it) {
            expect_json_strings_have_no_path_separator(it.value());
        }
    } else if (value.is_array()) {
        for (const auto& item : value) {
            expect_json_strings_have_no_path_separator(item);
        }
    }
}

TEST_F(StrategyControllerTest, WorkspaceContentFullSegmentTailLineEndingsAndConfigLimits) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    make_file_with_content("work/plain.txt", "hello\nworld\n");
    make_file_with_content("work/crlf.txt", "a\r\nb\r\n");
    make_file_with_content("work/mixed.txt", "a\nb\r\n");
    make_file_with_content("work/bom.txt", std::string("\xEF\xBB\xBFhello\n", 9));
    const std::string utf8 =
        "A\xE4\xBD\xA0"
        "B\xE5\xA5\xBD"
        "C";
    make_file_with_content("work/utf8.txt", utf8);
    std::string log_content;
    for (int i = 0; i < 30000; ++i) {
        log_content += "line-000\n";
    }
    ASSERT_EQ(log_content.size(), 270000u);
    make_file_with_content("work/app.log", log_content);
    make_file_with_content("work/small.log", "line1\nline2\nline3\n");
    make_file_with_content("work/big.txt", std::string(kStrategyFileReadLimit + 10, 'A'));
    make_file_with_content("work/exact.txt", std::string(kStrategyFileReadLimit, 'Z'));
    make_file_with_content("work/binary.dat", std::string("a\0b", 3));
    std::filesystem::create_directories(work / "subdir");
    make_file_with_content("work/cfg.json", "{\"a\": 1}\n");
    make_file_with_content("work/bigcfg.json", std::string(kStrategyFileReadLimit + 1, 'Q'));
    make_file_with_content("work/bigbin.json", std::string(kStrategyFileReadLimit + 1, '\0'));
    const std::string cfg_path = (work / "cfg.json").string();
    prime_strategy_with("stg_main", exe,
                        {{"work_dir", work.string()}, {"config_path", "cfg.json"}});
    prime_strategy_with("stg_overcfg", exe,
                        {{"work_dir", work.string()}, {"config_path", "bigcfg.json"}});
    prime_strategy_with("stg_overbin", exe,
                        {{"work_dir", work.string()}, {"config_path", "bigbin.json"}});

    auto content_params = [this](const std::string& id, const std::string& path,
                                 const std::vector<std::pair<std::string, std::string>>& params) {
        auto req = with_param(admin_req(), "path", path);
        for (const auto& [key, value] : params) {
            req->setParameter(key, value);
        }
        return invoke(&StrategyCtrl::read_workspace_content, req, id);
    };
    auto content = [&content_params](const std::string& id, const std::string& path) {
        return content_params(id, path, {});
    };
    auto stat_etag = [this](const std::string& id, const std::string& path) {
        auto resp =
            invoke(&StrategyCtrl::stat_workspace_file, with_param(admin_req(), "path", path), id);
        EXPECT_EQ(resp->getStatusCode(), drogon::k200OK) << path;
        return parse_body(resp).at("etag").get<std::string>();
    };

    auto plain_resp = content("stg_main", "plain.txt");
    ASSERT_EQ(plain_resp->getStatusCode(), drogon::k200OK);
    const auto plain = parse_body(plain_resp);
    EXPECT_EQ(plain.at("content").get<std::string>(), "hello\nworld\n");
    EXPECT_EQ(plain.at("mode").get<std::string>(), "full");
    EXPECT_EQ(plain.at("offset").get<std::size_t>(), 0u);
    EXPECT_EQ(plain.at("length").get<std::size_t>(), 12u);
    EXPECT_EQ(plain.at("size").get<std::size_t>(), 12u);
    EXPECT_EQ(plain.at("truncated"), false);
    EXPECT_EQ(plain.at("encoding").get<std::string>(), "utf-8");
    EXPECT_EQ(plain.at("line_ending").get<std::string>(), "lf");
    EXPECT_EQ(plain.at("etag").get<std::string>().size(), 16u);
    EXPECT_EQ(plain.at("etag").get<std::string>(), stat_etag("stg_main", "plain.txt"));

    EXPECT_EQ(parse_body(content("stg_main", "crlf.txt")).at("line_ending").get<std::string>(),
              "crlf");
    EXPECT_EQ(parse_body(content("stg_main", "mixed.txt")).at("line_ending").get<std::string>(),
              "mixed");
    auto bom_resp = content("stg_main", "bom.txt");
    ASSERT_EQ(bom_resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(bom_resp).at("content").get<std::string>(),
              std::string("\xEF\xBB\xBFhello\n", 9));

    // 登记配置 ≤1 MiB：全文 + etag 与 stat / 磁盘读回同源。
    auto cfg_resp = content("stg_main", "cfg.json");
    ASSERT_EQ(cfg_resp->getStatusCode(), drogon::k200OK);
    const auto cfg_body = parse_body(cfg_resp);
    EXPECT_EQ(cfg_body.at("mode").get<std::string>(), "full");
    EXPECT_EQ(cfg_body.at("content").get<std::string>(), "{\"a\": 1}\n");
    EXPECT_EQ(cfg_body.at("truncated"), false);
    EXPECT_EQ(cfg_body.at("etag").get<std::string>(), disk_config_etag(cfg_path));
    EXPECT_EQ(cfg_body.at("etag").get<std::string>(), stat_etag("stg_main", "cfg.json"));

    // 日志默认尾部 256 KiB 行对齐：raw_start=7856（换行）→ offset=7857。
    auto log_resp = content("stg_main", "app.log");
    ASSERT_EQ(log_resp->getStatusCode(), drogon::k200OK);
    const auto log_body = parse_body(log_resp);
    EXPECT_EQ(log_body.at("mode").get<std::string>(), "tail");
    EXPECT_EQ(log_body.at("size").get<std::size_t>(), 270000u);
    EXPECT_EQ(log_body.at("offset").get<std::size_t>(), 7857u);
    EXPECT_EQ(log_body.at("length").get<std::size_t>(), 262143u);
    EXPECT_EQ(log_body.at("truncated"), true);
    EXPECT_EQ(log_body.at("content").get<std::string>(), log_content.substr(7857));
    EXPECT_EQ(log_body.at("etag").get<std::string>(), stat_etag("stg_main", "app.log"));

    // 小日志（< 256 KiB）：尾部即全文，offset=0、truncated=false。
    auto small_resp = content("stg_main", "small.log");
    ASSERT_EQ(small_resp->getStatusCode(), drogon::k200OK);
    const auto small_body = parse_body(small_resp);
    EXPECT_EQ(small_body.at("mode").get<std::string>(), "tail");
    EXPECT_EQ(small_body.at("offset").get<std::size_t>(), 0u);
    EXPECT_EQ(small_body.at("length").get<std::size_t>(), 18u);
    EXPECT_EQ(small_body.at("size").get<std::size_t>(), 18u);
    EXPECT_EQ(small_body.at("truncated"), false);
    EXPECT_EQ(small_body.at("content").get<std::string>(), "line1\nline2\nline3\n");

    // 显式 tail：按行对齐。
    auto tail10 = parse_body(content_params("stg_main", "small.log", {{"tail", "10"}}));
    EXPECT_EQ(tail10.at("mode").get<std::string>(), "tail");
    EXPECT_EQ(tail10.at("offset").get<std::size_t>(), 12u);
    EXPECT_EQ(tail10.at("length").get<std::size_t>(), 6u);
    EXPECT_EQ(tail10.at("size").get<std::size_t>(), 18u);
    EXPECT_EQ(tail10.at("truncated"), true);
    EXPECT_EQ(tail10.at("content").get<std::string>(), "line3\n");
    auto tail18 = parse_body(content_params("stg_main", "small.log", {{"tail", "18"}}));
    EXPECT_EQ(tail18.at("offset").get<std::size_t>(), 0u);
    EXPECT_EQ(tail18.at("length").get<std::size_t>(), 18u);
    EXPECT_EQ(tail18.at("truncated"), false);
    EXPECT_EQ(tail18.at("content").get<std::string>(), "line1\nline2\nline3\n");
    auto tail7 = parse_body(content_params("stg_main", "small.log", {{"tail", "7"}}));
    EXPECT_EQ(tail7.at("offset").get<std::size_t>(), 12u);
    EXPECT_EQ(tail7.at("length").get<std::size_t>(), 6u);
    EXPECT_EQ(tail7.at("truncated"), true);
    EXPECT_EQ(tail7.at("content").get<std::string>(), "line3\n");
    auto app_tail100 = parse_body(content_params("stg_main", "app.log", {{"tail", "100"}}));
    EXPECT_EQ(app_tail100.at("offset").get<std::size_t>(), 269901u);
    EXPECT_EQ(app_tail100.at("length").get<std::size_t>(), 99u);
    EXPECT_EQ(app_tail100.at("truncated"), true);
    EXPECT_EQ(app_tail100.at("content").get<std::string>(), log_content.substr(269901));

    // 显式 offset / limit（任一出现即 segment），UTF-8 字符边界对齐。
    auto seg_whole =
        parse_body(content_params("stg_main", "utf8.txt", {{"offset", "0"}, {"limit", "9"}}));
    EXPECT_EQ(seg_whole.at("mode").get<std::string>(), "segment");
    EXPECT_EQ(seg_whole.at("offset").get<std::size_t>(), 0u);
    EXPECT_EQ(seg_whole.at("length").get<std::size_t>(), 9u);
    EXPECT_EQ(seg_whole.at("truncated"), false);
    EXPECT_EQ(seg_whole.at("content").get<std::string>(), utf8);

    auto seg_split_end =
        parse_body(content_params("stg_main", "utf8.txt", {{"offset", "0"}, {"limit", "2"}}));
    EXPECT_EQ(seg_split_end.at("mode").get<std::string>(), "segment");
    EXPECT_EQ(seg_split_end.at("offset").get<std::size_t>(), 0u);
    EXPECT_EQ(seg_split_end.at("length").get<std::size_t>(), 1u);
    EXPECT_EQ(seg_split_end.at("truncated"), true);
    EXPECT_EQ(seg_split_end.at("content").get<std::string>(), "A");

    auto seg_mid_start =
        parse_body(content_params("stg_main", "utf8.txt", {{"offset", "2"}, {"limit", "5"}}));
    EXPECT_EQ(seg_mid_start.at("offset").get<std::size_t>(), 4u);
    EXPECT_EQ(seg_mid_start.at("length").get<std::size_t>(), 1u);
    EXPECT_EQ(seg_mid_start.at("truncated"), true);
    EXPECT_EQ(seg_mid_start.at("content").get<std::string>(), "B");

    auto seg_zero =
        parse_body(content_params("stg_main", "utf8.txt", {{"offset", "1"}, {"limit", "2"}}));
    EXPECT_EQ(seg_zero.at("offset").get<std::size_t>(), 1u);
    EXPECT_EQ(seg_zero.at("length").get<std::size_t>(), 0u);
    EXPECT_EQ(seg_zero.at("truncated"), true);
    EXPECT_EQ(seg_zero.at("content").get<std::string>(), "");

    auto seg_from_cont =
        parse_body(content_params("stg_main", "utf8.txt", {{"offset", "3"}, {"limit", "100"}}));
    EXPECT_EQ(seg_from_cont.at("offset").get<std::size_t>(), 4u);
    EXPECT_EQ(seg_from_cont.at("length").get<std::size_t>(), 5u);
    EXPECT_EQ(seg_from_cont.at("truncated"), true);
    EXPECT_EQ(seg_from_cont.at("content").get<std::string>(),
              "B\xE5\xA5\xBD"
              "C");

    auto seg_offset_only = parse_body(content_params("stg_main", "plain.txt", {{"offset", "0"}}));
    EXPECT_EQ(seg_offset_only.at("mode").get<std::string>(), "segment");
    EXPECT_EQ(seg_offset_only.at("offset").get<std::size_t>(), 0u);
    EXPECT_EQ(seg_offset_only.at("length").get<std::size_t>(), 12u);
    EXPECT_EQ(seg_offset_only.at("truncated"), false);
    EXPECT_EQ(seg_offset_only.at("content").get<std::string>(), "hello\nworld\n");

    auto seg_limit_only = parse_body(content_params("stg_main", "plain.txt", {{"limit", "5"}}));
    EXPECT_EQ(seg_limit_only.at("mode").get<std::string>(), "segment");
    EXPECT_EQ(seg_limit_only.at("offset").get<std::size_t>(), 0u);
    EXPECT_EQ(seg_limit_only.at("length").get<std::size_t>(), 5u);
    EXPECT_EQ(seg_limit_only.at("truncated"), true);
    EXPECT_EQ(seg_limit_only.at("content").get<std::string>(), "hello");

    auto seg_big = parse_body(
        content_params("stg_main", "big.txt", {{"offset", "1048570"}, {"limit", "100"}}));
    EXPECT_EQ(seg_big.at("offset").get<std::size_t>(), 1048570u);
    EXPECT_EQ(seg_big.at("length").get<std::size_t>(), 16u);
    EXPECT_EQ(seg_big.at("truncated"), true);
    EXPECT_EQ(seg_big.at("content").get<std::string>(), std::string(16, 'A'));

    auto seg_past_end =
        parse_body(content_params("stg_main", "big.txt", {{"offset", "1048586"}, {"limit", "10"}}));
    EXPECT_EQ(seg_past_end.at("offset").get<std::size_t>(), 1048586u);
    EXPECT_EQ(seg_past_end.at("length").get<std::size_t>(), 0u);
    EXPECT_EQ(seg_past_end.at("content").get<std::string>(), "");

    // 非日志 >1 MiB：只读前 1 MiB（长度 ≤1 MiB）并 truncated=true；恰好 1 MiB 不截断。
    auto big_resp = content("stg_main", "big.txt");
    ASSERT_EQ(big_resp->getStatusCode(), drogon::k200OK);
    const auto big = parse_body(big_resp);
    EXPECT_EQ(big.at("mode").get<std::string>(), "full");
    EXPECT_EQ(big.at("offset").get<std::size_t>(), 0u);
    EXPECT_EQ(big.at("length").get<std::size_t>(), kStrategyFileReadLimit);
    EXPECT_EQ(big.at("size").get<std::size_t>(), kStrategyFileReadLimit + 10);
    EXPECT_EQ(big.at("truncated"), true);
    EXPECT_EQ(big.at("content").get<std::string>().size(), kStrategyFileReadLimit);
    EXPECT_EQ(big.at("etag").get<std::string>(), stat_etag("stg_main", "big.txt"));

    auto exact_resp = content("stg_main", "exact.txt");
    ASSERT_EQ(exact_resp->getStatusCode(), drogon::k200OK);
    const auto exact = parse_body(exact_resp);
    EXPECT_EQ(exact.at("mode").get<std::string>(), "full");
    EXPECT_EQ(exact.at("offset").get<std::size_t>(), 0u);
    EXPECT_EQ(exact.at("length").get<std::size_t>(), kStrategyFileReadLimit);
    EXPECT_EQ(exact.at("size").get<std::size_t>(), kStrategyFileReadLimit);
    EXPECT_EQ(exact.at("truncated"), false);
    EXPECT_EQ(exact.at("etag").get<std::string>(), stat_etag("stg_main", "exact.txt"));

    // 登记配置 >1 MiB：413 config_too_large（大小优先于二进制嗅探；不截断）。
    expect_code(content("stg_overcfg", "bigcfg.json"), drogon::k413RequestEntityTooLarge,
                "config too large", "config_too_large");
    expect_code(content("stg_overbin", "bigbin.json"), drogon::k413RequestEntityTooLarge,
                "config too large", "config_too_large");
    expect_code(invoke(&StrategyCtrl::read_file, with_param(admin_req(), "kind", "config"),
                       std::string("stg_overcfg")),
                drogon::k413RequestEntityTooLarge, "config too large", "config_too_large");
    expect_code(invoke(&StrategyCtrl::read_file, with_param(admin_req(), "kind", "config"),
                       std::string("stg_overbin")),
                drogon::k413RequestEntityTooLarge, "config too large", "config_too_large");

    // 二进制 / 目录 / 根 / 缺失。
    expect_code(content("stg_main", "binary.dat"), drogon::k400BadRequest, "not text file",
                "not_text_file");
    expect_code(content("stg_main", "subdir"), drogon::k400BadRequest, "not text file",
                "not_text_file");
    expect_code(content("stg_main", ""), drogon::k400BadRequest, "not text file", "not_text_file");
    expect_code(content("stg_main", "missing.txt"), drogon::k404NotFound, "file not found",
                "file_not_found");
}

TEST_F(StrategyControllerTest, WorkspaceDownloadFullRangeHeadersAndErrors) {
    const auto work = dir_ / "work";
    const std::string elf = std::string(
                                "\x7f"
                                "ELF",
                                4) +
                            std::string(4, '\0');
    const std::string exe = make_file_with_content("work/stg_demo", elf);
    make_workspace_file_executable(exe);
    const std::string content = std::string(
        "0123\0"
        "456789",
        10);
    ASSERT_EQ(content.size(), 10u);
    make_file_with_content("work/content.bin", content);
    make_file_with_content("work/name with space.txt", "text\n");
    make_file_with_content("work/empty.bin", "");
    std::filesystem::create_directories(work / "subdir");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});

    auto download = [this](const std::string& path, const std::string& range) {
        auto req = with_param(admin_req(), "path", path);
        if (!range.empty()) {
            req->addHeader("Range", range);
        }
        return invoke(&StrategyCtrl::download_workspace_file, req, std::string("stg_demo"));
    };

    auto full = download("content.bin", "");
    ASSERT_EQ(full->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(full->body(), content);
    EXPECT_NE(full->contentTypeString().find("application/octet-stream"), std::string::npos);
    EXPECT_EQ(full->getHeader("Content-Disposition"), "attachment; filename*=UTF-8''content.bin");
    EXPECT_EQ(full->getHeader("X-Content-Type-Options"), "nosniff");
    EXPECT_EQ(full->getHeader("Accept-Ranges"), "bytes");
    EXPECT_TRUE(full->getHeader("Content-Range").empty());
    EXPECT_TRUE(full->sendfileName().empty());

    struct RangeCase {
        const char* header;
        std::string body;
        std::string content_range;
    };
    const std::vector<RangeCase> range_cases = {
        {"bytes=2-5", content.substr(2, 4), "bytes 2-5/10"},
        {"bytes=7-", content.substr(7), "bytes 7-9/10"},
        {"bytes=0-4", content.substr(0, 5), "bytes 0-4/10"},
        {"bytes=0-9", content, "bytes 0-9/10"},
        {"bytes=8-99", content.substr(8), "bytes 8-9/10"},
    };
    for (const auto& range_case : range_cases) {
        SCOPED_TRACE(range_case.header);
        auto resp = download("content.bin", range_case.header);
        ASSERT_EQ(resp->getStatusCode(), drogon::k206PartialContent);
        EXPECT_EQ(resp->body(), range_case.body);
        EXPECT_EQ(resp->getHeader("Content-Range"), range_case.content_range);
        EXPECT_EQ(resp->getHeader("Content-Disposition"),
                  "attachment; filename*=UTF-8''content.bin");
        EXPECT_EQ(resp->getHeader("X-Content-Type-Options"), "nosniff");
        EXPECT_EQ(resp->getHeader("Accept-Ranges"), "bytes");
        EXPECT_NE(resp->contentTypeString().find("application/octet-stream"), std::string::npos);
    }

    for (const char* header : {"bytes=10-12", "bytes=5-2", "bytes=0-1,3-4", "items=0-1",
                               "bytes=x-y", "bytes=-5", "bytes=0-1-2"}) {
        SCOPED_TRACE(header);
        auto resp = download("content.bin", header);
        expect_code(resp, drogon::k416RequestedRangeNotSatisfiable, "range not satisfiable",
                    "range_not_satisfiable");
        EXPECT_NE(resp->contentTypeString().find("application/json"), std::string::npos);
    }

    // 空文件：200 空 body、无 Content-Range；任何 Range → 416。
    auto empty_resp = download("empty.bin", "");
    ASSERT_EQ(empty_resp->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(empty_resp->body().empty());
    EXPECT_EQ(empty_resp->getHeader("Content-Disposition"),
              "attachment; filename*=UTF-8''empty.bin");
    EXPECT_TRUE(empty_resp->getHeader("Content-Range").empty());
    EXPECT_NE(empty_resp->contentTypeString().find("application/octet-stream"), std::string::npos);
    for (const char* header : {"bytes=0-0", "bytes=0-"}) {
        SCOPED_TRACE(header);
        expect_code(download("empty.bin", header), drogon::k416RequestedRangeNotSatisfiable,
                    "range not satisfiable", "range_not_satisfiable");
    }

    // 文件名含空格：filename*=UTF-8'' percent-encode（中文 percent-encode 由
    // strategy_files_test 的纯函数用例覆盖，避免 Windows 窄路径编码差异）。
    auto name_resp = download("name with space.txt", "");
    ASSERT_EQ(name_resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(name_resp->body(), "text\n");
    EXPECT_EQ(name_resp->getHeader("Content-Disposition"),
              "attachment; filename*=UTF-8''name%20with%20space.txt");

    // 二进制入口 exe 允许下载原始字节。
    auto exe_resp = download("stg_demo", "");
    ASSERT_EQ(exe_resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(exe_resp->body(), elf);
    EXPECT_EQ(exe_resp->getHeader("Content-Disposition"), "attachment; filename*=UTF-8''stg_demo");

    // 目录 / 缺失 → 404；路径非法 → 400（路径校验先于 Range）。
    expect_code(download("subdir", ""), drogon::k404NotFound, "file not found", "file_not_found");
    expect_code(download("missing.bin", "bytes=0-0"), drogon::k404NotFound, "file not found",
                "file_not_found");
    expect_code(download("/abs", "bytes=9-0"), drogon::k400BadRequest, "invalid path",
                "invalid_path");
    expect_code(download("../escape", "bytes=0-0"), drogon::k400BadRequest, "invalid path",
                "invalid_path");
}

TEST_F(StrategyControllerTest, FileReadSniffsBinaryNotTextAndUtf8BoundaryTruncation) {
    const auto work = dir_ / "work";
    const std::string native_exe =
        make_file_with_content("work/native_stg", std::string("\x7f"
                                                              "ELF",
                                                              4) +
                                                      std::string(4, '\0'));
    make_workspace_file_executable(native_exe);
    prime_strategy_with("stg_native", native_exe, {{"work_dir", work.string()}});
    expect_code(invoke(&StrategyCtrl::read_file, with_param(admin_req(), "kind", "entry_source"),
                       std::string("stg_native")),
                drogon::k400BadRequest, "not text file", "not_text_file");

    // 二进制内容即使扩展名是 .py 仍按内容嗅探判 not_text_file。
    const std::string native_py = make_file_with_content("work/native.py", std::string("x\0y", 3));
    prime_strategy_with("stg_native_py", native_py, {{"work_dir", work.string()}});
    expect_code(invoke(&StrategyCtrl::read_file, with_param(admin_req(), "kind", "entry_source"),
                       std::string("stg_native_py")),
                drogon::k400BadRequest, "not text file", "not_text_file");

    // 文本入口（.py）正常返回文本；不带 etag。
    const std::string py_content = "#!/usr/bin/env python3\nprint(1)\n";
    const std::string py_entry = make_file_with_content("work/entry.py", py_content);
    prime_strategy_with("stg_py", py_entry, {{"work_dir", work.string()}});
    auto py_resp = invoke(&StrategyCtrl::read_file, with_param(admin_req(), "kind", "entry_source"),
                          std::string("stg_py"));
    ASSERT_EQ(py_resp->getStatusCode(), drogon::k200OK);
    const auto py_body = parse_body(py_resp);
    EXPECT_EQ(py_body.at("content").get<std::string>(), py_content);
    EXPECT_EQ(py_body.at("truncated"), false);
    EXPECT_FALSE(py_body.contains("etag"));

    // config 二进制（小）→ 400 not_text_file；>1 MiB → 413 config_too_large（大小优先）。
    const std::string bin_cfg = make_file_with_content("work/bin.json", std::string("a\0b", 3));
    prime_strategy_with("stg_bin_cfg", py_entry,
                        {{"work_dir", work.string()}, {"config_path", "bin.json"}});
    expect_code(invoke(&StrategyCtrl::read_file, with_param(admin_req(), "kind", "config"),
                       std::string("stg_bin_cfg")),
                drogon::k400BadRequest, "not text file", "not_text_file");
    (void)bin_cfg;

    const std::string big_bin_cfg =
        make_file_with_content("work/bigbin.json", std::string(kStrategyFileReadLimit + 1, '\0'));
    prime_strategy_with("stg_big_bin_cfg", py_entry,
                        {{"work_dir", work.string()}, {"config_path", "bigbin.json"}});
    expect_code(invoke(&StrategyCtrl::read_file, with_param(admin_req(), "kind", "config"),
                       std::string("stg_big_bin_cfg")),
                drogon::k413RequestEntityTooLarge, "config too large", "config_too_large");
    (void)big_bin_cfg;

    // readme >1 MiB 且 1 MiB 截断处落在多字节字符中间：向下对齐，不拆字符。
    const std::string split_readme =
        std::string(kStrategyFileReadLimit - 1, 'a') + "\xE4\xBD\xA0" + "B";
    make_file_with_content("work/split.md", split_readme);
    prime_strategy_with("stg_readme_big", py_entry,
                        {{"work_dir", work.string()}, {"readme_path", "split.md"}});
    auto split_resp = invoke(&StrategyCtrl::read_file, with_param(admin_req(), "kind", "readme"),
                             std::string("stg_readme_big"));
    ASSERT_EQ(split_resp->getStatusCode(), drogon::k200OK);
    const auto split_body = parse_body(split_resp);
    EXPECT_EQ(split_body.at("truncated"), true);
    const std::string split_content = split_body.at("content").get<std::string>();
    ASSERT_EQ(split_content.size(), kStrategyFileReadLimit - 1);
    EXPECT_EQ(split_content, std::string(kStrategyFileReadLimit - 1, 'a'));
    EXPECT_FALSE(split_body.contains("etag"));

    // readme 恰好 1 MiB：不截断。
    make_file_with_content("work/exact.md", std::string(kStrategyFileReadLimit, 'R'));
    prime_strategy_with("stg_readme_exact", py_entry,
                        {{"work_dir", work.string()}, {"readme_path", "exact.md"}});
    auto exact_resp = invoke(&StrategyCtrl::read_file, with_param(admin_req(), "kind", "readme"),
                             std::string("stg_readme_exact"));
    ASSERT_EQ(exact_resp->getStatusCode(), drogon::k200OK);
    const auto exact_body = parse_body(exact_resp);
    EXPECT_EQ(exact_body.at("truncated"), false);
    EXPECT_EQ(exact_body.at("content").get<std::string>().size(), kStrategyFileReadLimit);
}

TEST_F(StrategyControllerTest, WorkspaceShortcutsInRootAndRegistrationFlags) {
    const auto root = dir_ / "strategy_root";
    const std::string in_exe = make_file_with_content("strategy_root/stg_inroot", "#!/bin/sh\n");
    make_workspace_file_executable(in_exe);
    make_file_with_content("strategy_root/cfg/app.json", "{\"in\": true}\n");
    make_file_with_content("strategy_root/README.md", "# In root\n");
    prime_strategy_with("stg_inroot", in_exe,
                        {{"work_dir", root.string()},
                         {"config_path", "cfg/app.json"},
                         {"readme_path", "README.md"},
                         {"logs_dir", root.string()}});
    auto resp = invoke(&StrategyCtrl::list_workspace_files, with_param(admin_req(), "path", ""),
                       std::string("stg_inroot"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    const auto& shortcuts = body.at("shortcuts");
    ASSERT_EQ(shortcuts.size(), 4u);
    const std::vector<std::string> keys = {"entry_source", "config", "readme", "logs"};
    const std::vector<std::string> labels = {"入口源码", "配置", "简介", "日志"};
    const std::vector<std::string> kinds = {"file", "file", "file", "log_dir"};
    const std::vector<std::string> paths = {"stg_inroot", "cfg/app.json", "README.md", ""};
    for (std::size_t i = 0; i < 4; ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(shortcuts[i].at("key").get<std::string>(), keys[i]);
        EXPECT_EQ(shortcuts[i].at("label").get<std::string>(), labels[i]);
        EXPECT_EQ(shortcuts[i].at("kind").get<std::string>(), kinds[i]);
        EXPECT_EQ(shortcuts[i].at("registered"), true);
        EXPECT_EQ(shortcuts[i].at("in_root"), true);
        ASSERT_TRUE(shortcuts[i].contains("path"));
        EXPECT_EQ(shortcuts[i].at("path").get<std::string>(), paths[i]);
    }

    // 根内登记文件在 entries 中 registered=true；目录条目按自身路径登记。
    const auto* readme_entry = find_workspace_entry(body, "README.md");
    ASSERT_NE(readme_entry, nullptr);
    EXPECT_EQ(readme_entry->at("registered"), true);
    const auto* exe_entry = find_workspace_entry(body, "stg_inroot");
    ASSERT_NE(exe_entry, nullptr);
    EXPECT_EQ(exe_entry->at("registered"), true);
    EXPECT_EQ(exe_entry->at("read_only_reason").get<std::string>(), "entry_exe");
    const auto* dir_entry = find_workspace_entry(body, "cfg");
    ASSERT_NE(dir_entry, nullptr);
    EXPECT_EQ(dir_entry->at("type"), "directory");
    EXPECT_EQ(dir_entry->at("registered"), false);

    auto cfg_resp = invoke(&StrategyCtrl::list_workspace_files,
                           with_param(admin_req(), "path", "cfg"), std::string("stg_inroot"));
    ASSERT_EQ(cfg_resp->getStatusCode(), drogon::k200OK);
    const auto cfg_body = parse_body(cfg_resp);
    const auto* app_entry = find_workspace_entry(cfg_body, "app.json");
    ASSERT_NE(app_entry, nullptr);
    EXPECT_EQ(app_entry->at("path"), "cfg/app.json");
    EXPECT_EQ(app_entry->at("registered"), true);

    // 仅登记 config 字段为系统配置文件（legacy）：快捷入口出现但不返回绝对路径。
    const std::string ext_exe =
        make_file_with_content("bin/stg_shortcut_ext", std::string("\x7f"
                                                                   "ELF",
                                                                   4) +
                                                           std::string(4, '\0'));
    prime_strategy_with("stg_forbidden_cfg", ext_exe,
                        {{"work_dir", root.string()},
                         {"config_path", (dztrader::paths::configs() / "webui.json").string()}});
    auto forbidden_resp =
        invoke(&StrategyCtrl::list_workspace_files, with_param(admin_req(), "path", ""),
               std::string("stg_forbidden_cfg"));
    ASSERT_EQ(forbidden_resp->getStatusCode(), drogon::k200OK);
    const auto forbidden_body = parse_body(forbidden_resp);
    const auto& forbidden_shortcuts = forbidden_body.at("shortcuts");
    ASSERT_EQ(forbidden_shortcuts.size(), 2u);
    EXPECT_EQ(forbidden_shortcuts[1].at("key").get<std::string>(), "config");
    EXPECT_EQ(forbidden_shortcuts[1].at("in_root"), false);
    EXPECT_FALSE(forbidden_shortcuts[1].contains("path"));
    expect_json_strings_have_no_path_separator(forbidden_shortcuts);

    // exe 字段为空：entry_source 恒有（in_root=false 且无 path）。
    prime_strategy_with("stg_noexe", "", {{"work_dir", root.string()}});
    auto noexe_resp = invoke(&StrategyCtrl::list_workspace_files,
                             with_param(admin_req(), "path", ""), std::string("stg_noexe"));
    ASSERT_EQ(noexe_resp->getStatusCode(), drogon::k200OK);
    const auto noexe_body = parse_body(noexe_resp);
    ASSERT_EQ(noexe_body.at("shortcuts").size(), 1u);
    EXPECT_EQ(noexe_body.at("shortcuts")[0].at("key").get<std::string>(), "entry_source");
    EXPECT_EQ(noexe_body.at("shortcuts")[0].at("registered"), true);
    EXPECT_EQ(noexe_body.at("shortcuts")[0].at("in_root"), false);
    EXPECT_FALSE(noexe_body.at("shortcuts")[0].contains("path"));
}

TEST_F(StrategyControllerTest, ExternalShortcutsStatDownloadAndLogDownload) {
    const auto root = dir_ / "strategy_root";
    std::filesystem::create_directories(root);
    const std::string ext_elf = std::string(
                                    "\x7f"
                                    "ELF",
                                    4) +
                                std::string(4, '\0');
    const std::string ext_exe = make_file_with_content("bin/stg_ext", ext_elf);
    make_workspace_file_executable(ext_exe);
    const std::string cfg_content = "{\"a\": 1}\n";
    const std::string ext_cfg = make_file_with_content("cfg/app.json", cfg_content);
    const std::string ext_readme = make_file_with_content("docs/readme.md", "# Readme\n");
    make_file_with_content("logs/a.log", "line1\nline2\n");
    std::filesystem::create_directories(dir_ / "logs" / "dir.log");
    make_file_with_content("outside/secret.log", "secret\n");
    prime_strategy_with("stg_ext", ext_exe,
                        {{"work_dir", root.string()},
                         {"config_path", ext_cfg},
                         {"readme_path", ext_readme},
                         {"logs_dir", (dir_ / "logs").string()}});
    const std::regex mtime_shape(R"(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(\.\d+)?)");

    // 根外快捷入口：in_root=false、无 path、不返回绝对路径。
    auto list_resp = invoke(&StrategyCtrl::list_workspace_files,
                            with_param(admin_req(), "path", ""), std::string("stg_ext"));
    ASSERT_EQ(list_resp->getStatusCode(), drogon::k200OK);
    const auto list_body = parse_body(list_resp);
    const auto& shortcuts = list_body.at("shortcuts");
    ASSERT_EQ(shortcuts.size(), 4u);
    const std::vector<std::string> keys = {"entry_source", "config", "readme", "logs"};
    const std::vector<std::string> labels = {"入口源码", "配置", "简介", "日志"};
    const std::vector<std::string> kinds = {"file", "file", "file", "log_dir"};
    for (std::size_t i = 0; i < 4; ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(shortcuts[i].at("key").get<std::string>(), keys[i]);
        EXPECT_EQ(shortcuts[i].at("label").get<std::string>(), labels[i]);
        EXPECT_EQ(shortcuts[i].at("kind").get<std::string>(), kinds[i]);
        EXPECT_EQ(shortcuts[i].at("registered"), true);
        EXPECT_EQ(shortcuts[i].at("in_root"), false);
        EXPECT_FALSE(shortcuts[i].contains("path"));
    }
    expect_json_strings_have_no_path_separator(shortcuts);
    EXPECT_TRUE(list_body.at("entries").empty());

    auto stat_kind = [this](const std::string& id, const std::string& kind) {
        return invoke(&StrategyCtrl::stat_registered_file, with_param(admin_req(), "kind", kind),
                      id);
    };

    auto exe_stat_resp = stat_kind("stg_ext", "entry_source");
    ASSERT_EQ(exe_stat_resp->getStatusCode(), drogon::k200OK);
    const auto exe_stat = parse_body(exe_stat_resp);
    EXPECT_EQ(exe_stat.at("name").get<std::string>(), "stg_ext");
    EXPECT_FALSE(exe_stat.contains("path"));
    EXPECT_EQ(exe_stat.at("registered"), true);
    EXPECT_EQ(exe_stat.at("type").get<std::string>(), "file");
    EXPECT_EQ(exe_stat.at("size").get<std::size_t>(), ext_elf.size());
    EXPECT_TRUE(std::regex_match(exe_stat.at("mtime").get<std::string>(), mtime_shape));
    EXPECT_EQ(exe_stat.at("text"), false);
    EXPECT_EQ(exe_stat.at("binary"), true);
    EXPECT_EQ(exe_stat.at("is_log"), false);
    EXPECT_EQ(exe_stat.at("executable"), true);
    EXPECT_EQ(exe_stat.at("editable"), false);
    EXPECT_EQ(exe_stat.at("read_only_reason").get<std::string>(), "entry_exe");
    EXPECT_FALSE(exe_stat.contains("etag"));
    EXPECT_FALSE(exe_stat.contains("encoding"));
    EXPECT_FALSE(exe_stat.contains("line_ending"));
    expect_json_strings_have_no_path_separator(exe_stat);

    auto cfg_stat_resp = stat_kind("stg_ext", "config");
    ASSERT_EQ(cfg_stat_resp->getStatusCode(), drogon::k200OK);
    const auto cfg_stat = parse_body(cfg_stat_resp);
    EXPECT_EQ(cfg_stat.at("name").get<std::string>(), "app.json");
    EXPECT_FALSE(cfg_stat.contains("path"));
    EXPECT_EQ(cfg_stat.at("registered"), true);
    EXPECT_EQ(cfg_stat.at("type").get<std::string>(), "file");
    EXPECT_EQ(cfg_stat.at("size").get<std::size_t>(), cfg_content.size());
    EXPECT_EQ(cfg_stat.at("text"), true);
    EXPECT_EQ(cfg_stat.at("binary"), false);
    EXPECT_EQ(cfg_stat.at("is_log"), false);
    EXPECT_EQ(cfg_stat.at("executable").get<bool>(), workspace_default_executable());
    EXPECT_EQ(cfg_stat.at("editable"), true);
    EXPECT_FALSE(cfg_stat.contains("read_only_reason"));
    EXPECT_EQ(cfg_stat.at("etag").get<std::string>(), disk_config_etag(ext_cfg));
    EXPECT_EQ(cfg_stat.at("encoding").get<std::string>(), "utf-8");
    EXPECT_EQ(cfg_stat.at("line_ending").get<std::string>(), "lf");
    expect_json_strings_have_no_path_separator(cfg_stat);

    auto readme_stat_resp = stat_kind("stg_ext", "readme");
    ASSERT_EQ(readme_stat_resp->getStatusCode(), drogon::k200OK);
    const auto readme_stat = parse_body(readme_stat_resp);
    EXPECT_EQ(readme_stat.at("name").get<std::string>(), "readme.md");
    EXPECT_FALSE(readme_stat.contains("path"));
    EXPECT_EQ(readme_stat.at("registered"), true);
    EXPECT_EQ(readme_stat.at("text"), true);
    EXPECT_EQ(readme_stat.at("editable"), true);
    EXPECT_EQ(readme_stat.at("etag").get<std::string>(), disk_config_etag(ext_readme));
    expect_json_strings_have_no_path_separator(readme_stat);

    expect_code(stat_kind("stg_ext", "bogus"), drogon::k400BadRequest, "invalid file kind",
                "invalid_file_kind");
    expect_code(invoke(&StrategyCtrl::download_registered_file,
                       with_param(admin_req(), "kind", "bogus"), std::string("stg_ext")),
                drogon::k400BadRequest, "invalid file kind", "invalid_file_kind");

    prime_strategy_with("stg_noreg", ext_exe, {{"work_dir", root.string()}});
    expect_code(stat_kind("stg_noreg", "config"), drogon::k404NotFound, "file not registered",
                "file_not_registered");
    expect_code(invoke(&StrategyCtrl::download_registered_file,
                       with_param(admin_req(), "kind", "config"), std::string("stg_noreg")),
                drogon::k404NotFound, "file not registered", "file_not_registered");
    expect_code(invoke(&StrategyCtrl::download_log, with_param(admin_req(), "name", "bad.log"),
                       std::string("stg_noreg")),
                drogon::k404NotFound, "file not registered", "file_not_registered");

    // 旧快捷入口下载：原始字节流 + 头 + 单段 Range。
    auto exe_dl = invoke(&StrategyCtrl::download_registered_file,
                         with_param(admin_req(), "kind", "entry_source"), std::string("stg_ext"));
    ASSERT_EQ(exe_dl->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(exe_dl->body(), ext_elf);
    EXPECT_EQ(exe_dl->getHeader("Content-Disposition"), "attachment; filename*=UTF-8''stg_ext");
    EXPECT_EQ(exe_dl->getHeader("X-Content-Type-Options"), "nosniff");
    EXPECT_EQ(exe_dl->getHeader("Accept-Ranges"), "bytes");
    EXPECT_NE(exe_dl->contentTypeString().find("application/octet-stream"), std::string::npos);

    auto cfg_dl_req = with_param(admin_req(), "kind", "config");
    cfg_dl_req->addHeader("Range", "bytes=0-4");
    auto cfg_dl =
        invoke(&StrategyCtrl::download_registered_file, cfg_dl_req, std::string("stg_ext"));
    ASSERT_EQ(cfg_dl->getStatusCode(), drogon::k206PartialContent);
    EXPECT_EQ(cfg_dl->body(), cfg_content.substr(0, 5));
    EXPECT_EQ(cfg_dl->getHeader("Content-Range"),
              "bytes 0-4/" + std::to_string(cfg_content.size()));
    EXPECT_EQ(cfg_dl->getHeader("Content-Disposition"), "attachment; filename*=UTF-8''app.json");
    auto bad_range_req = with_param(admin_req(), "kind", "config");
    bad_range_req->addHeader("Range", "bytes=0-1,2-3");
    expect_code(
        invoke(&StrategyCtrl::download_registered_file, bad_range_req, std::string("stg_ext")),
        drogon::k416RequestedRangeNotSatisfiable, "range not satisfiable", "range_not_satisfiable");

    // 日志快捷入口下载：headers / Range / 错误顺序。
    auto log_dl = invoke(&StrategyCtrl::download_log, with_param(admin_req(), "name", "a.log"),
                         std::string("stg_ext"));
    ASSERT_EQ(log_dl->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(log_dl->body(), "line1\nline2\n");
    EXPECT_EQ(log_dl->getHeader("Content-Disposition"), "attachment; filename*=UTF-8''a.log");
    EXPECT_EQ(log_dl->getHeader("X-Content-Type-Options"), "nosniff");
    EXPECT_EQ(log_dl->getHeader("Accept-Ranges"), "bytes");
    EXPECT_NE(log_dl->contentTypeString().find("application/octet-stream"), std::string::npos);

    auto log_range_req = with_param(admin_req(), "name", "a.log");
    log_range_req->addHeader("Range", "bytes=0-4");
    auto log_range = invoke(&StrategyCtrl::download_log, log_range_req, std::string("stg_ext"));
    ASSERT_EQ(log_range->getStatusCode(), drogon::k206PartialContent);
    EXPECT_EQ(log_range->body(), "line1");
    EXPECT_EQ(log_range->getHeader("Content-Range"), "bytes 0-4/12");

    for (const std::string& bad_name :
         {std::string(), std::string("a.txt"), std::string("../escape.log"), std::string("a/b.log"),
          std::string("a\\b.log"), std::string("n\0.log", 6)}) {
        SCOPED_TRACE(bad_name);
        expect_code(invoke(&StrategyCtrl::download_log, with_param(admin_req(), "name", bad_name),
                           std::string("stg_ext")),
                    drogon::k400BadRequest, "invalid log name", "invalid_log_name");
    }
    for (const char* name : {"missing.log", "dir.log"}) {
        SCOPED_TRACE(name);
        expect_code(invoke(&StrategyCtrl::download_log, with_param(admin_req(), "name", name),
                           std::string("stg_ext")),
                    drogon::k404NotFound, "log not found", "log_not_found");
    }
    auto bad_log_range = with_param(admin_req(), "name", "a.log");
    bad_log_range->addHeader("Range", "bytes=0-1,2-3");
    expect_code(invoke(&StrategyCtrl::download_log, bad_log_range, std::string("stg_ext")),
                drogon::k416RequestedRangeNotSatisfiable, "range not satisfiable",
                "range_not_satisfiable");

    prime_strategy_with(
        "stg_logs_forbidden", ext_exe,
        {{"work_dir", root.string()}, {"logs_dir", dztrader::paths::configs().string()}});
    expect_code(invoke(&StrategyCtrl::download_log, with_param(admin_req(), "name", "a.log"),
                       std::string("stg_logs_forbidden")),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");

#if !defined(_WIN32)
    std::error_code link_ec;
    std::filesystem::create_symlink(dir_ / "outside" / "secret.log", dir_ / "logs" / "escape.log",
                                    link_ec);
    ASSERT_FALSE(link_ec);
    std::filesystem::create_symlink(dztrader::paths::configs() / "webui.json",
                                    dir_ / "logs" / "sys.log", link_ec);
    ASSERT_FALSE(link_ec);
    std::filesystem::create_symlink(ext_exe, dir_ / "logs" / "exe_link.log", link_ec);
    ASSERT_FALSE(link_ec);
    for (const char* name : {"escape.log", "sys.log", "exe_link.log"}) {
        SCOPED_TRACE(name);
        expect_code(invoke(&StrategyCtrl::download_log, with_param(admin_req(), "name", name),
                           std::string("stg_ext")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
        expect_code(invoke(&StrategyCtrl::read_log_content, with_param(admin_req(), "name", name),
                           std::string("stg_ext")),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
    }
#endif
}

// ============================================================================
// 策略文件工作区保存端点（PUT .../files/content；契约 rest §2.14，issue #1314）
// ============================================================================

/// 组装工作区保存请求体：`{"path": <path>, "content": <content>, "etag": <etag>}`。
static std::string workspace_save_body(const std::string& path,
                                       const std::string& content,
                                       const std::string& etag) {
    return nlohmann::json{{"path", path}, {"content", content}, {"etag", etag}}.dump();
}

/// 经工作区读取同源 probe 派生磁盘文件当前 etag（保存请求基线）。
static std::string workspace_file_etag(const std::filesystem::path& path) {
    const auto probe = probe_strategy_regular_file(path, /*with_text_prefix=*/true);
    return probe.ok ? strategy_file_etag_from_probe(probe) : std::string();
}

/// 组装带显式 confirm 字段的工作区保存请求体。
static std::string workspace_save_body_with_confirm(const std::string& path,
                                                    const std::string& content,
                                                    const std::string& etag,
                                                    bool confirm) {
    return nlohmann::json{
        {"path", path}, {"content", content}, {"etag", etag}, {"confirm", confirm}}
        .dump();
}

/// 受保护目标 / 配置目标保存用：带 `confirm:true`。
static std::string workspace_save_body_confirmed(const std::string& path,
                                                 const std::string& content,
                                                 const std::string& etag) {
    return workspace_save_body_with_confirm(path, content, etag, /*confirm=*/true);
}

TEST_F(StrategyControllerTest, WorkspaceSaveAsNonAdminReturns403BeforeTargetAndBody) {
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/note.txt", "old\n");
    prime_md_source();
    prime_strategy_with("stg_demo", exe, {{"work_dir", (dir_ / "work").string()}});
    const std::string original = read_disk_bytes(note);

    for (const char* target : {"stg_demo", "dzmd_ctp", "stg_missing"}) {
        // 非 admin 先于目标判定与 body 解析（此处 body 为非法 JSON）。
        expect_code(call_workspace_save(target, "{bad", false), drogon::k403Forbidden,
                    "admin required", "admin_required");
    }
    EXPECT_EQ(read_disk_bytes(note), original);
}

TEST_F(StrategyControllerTest, WorkspaceSaveUnknownOrNonStrategyReturns404BeforeBody) {
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/note.txt", "old\n");
    prime_md_source();
    prime_strategy_with("stg_demo", exe, {{"work_dir", (dir_ / "work").string()}});
    const std::string original = read_disk_bytes(note);

    for (const char* target : {"stg_missing", "dzmd_ctp"}) {
        // 非法 JSON 也先命中 404，证明目标判定先于 body 解析。
        expect_code(call_workspace_save(target, "{bad"), drogon::k404NotFound, "strategy not found",
                    "strategy_not_found");
    }
    EXPECT_EQ(read_disk_bytes(note), original);
}

TEST_F(StrategyControllerTest, WorkspaceSaveBodyValidationReturns400) {
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/note.txt", "old\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", (dir_ / "work").string()}});
    const std::string original = read_disk_bytes(note);
    const std::string etag = workspace_file_etag(note);
    ASSERT_FALSE(etag.empty());

    expect_code(call_workspace_save("stg_demo", "{bad"), drogon::k400BadRequest, "invalid json",
                "invalid_json");

    // 非对象 / 缺字段 / 类型错误 / confirm 非 bool。
    const std::vector<std::string> bad_bodies = {
        "[1, 2]",
        "\"text\"",
        "42",
        "null",
        nlohmann::json{{"content", "new\n"}, {"etag", etag}}.dump(),
        nlohmann::json{{"path", "note.txt"}, {"etag", etag}}.dump(),
        nlohmann::json{{"path", "note.txt"}, {"content", "new\n"}}.dump(),
        nlohmann::json{{"path", 1}, {"content", "new\n"}, {"etag", etag}}.dump(),
        nlohmann::json{{"path", nullptr}, {"content", "new\n"}, {"etag", etag}}.dump(),
        nlohmann::json{{"path", "note.txt"}, {"content", 1}, {"etag", etag}}.dump(),
        nlohmann::json{{"path", "note.txt"}, {"content", nullptr}, {"etag", etag}}.dump(),
        nlohmann::json{{"path", "note.txt"}, {"content", "new\n"}, {"etag", 2}}.dump(),
        nlohmann::json{{"path", "note.txt"}, {"content", "new\n"}, {"etag", nullptr}}.dump(),
        nlohmann::json{
            {"path", "note.txt"}, {"content", "new\n"}, {"etag", etag}, {"confirm", "yes"}}
            .dump(),
        nlohmann::json{{"path", "note.txt"}, {"content", "new\n"}, {"etag", etag}, {"confirm", 1}}
            .dump(),
        nlohmann::json{
            {"path", "note.txt"}, {"content", "new\n"}, {"etag", etag}, {"confirm", nullptr}}
            .dump(),
        nlohmann::json{{"path", "note.txt"},
                       {"content", "new\n"},
                       {"etag", etag},
                       {"confirm", nlohmann::json::object()}}
            .dump(),
    };
    for (const std::string& body : bad_bodies) {
        SCOPED_TRACE(body);
        expect_code(call_workspace_save("stg_demo", body), drogon::k400BadRequest, "bad request",
                    "invalid_body");
    }
    EXPECT_EQ(read_disk_bytes(note), original);
    EXPECT_EQ(list_dir_names(dir_ / "work"), (std::vector<std::string>{"note.txt", "stg_demo"}));
}

TEST_F(StrategyControllerTest, WorkspaceSaveInvalidPathsReturn400) {
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/note.txt", "old\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", (dir_ / "work").string()}});
    const std::string original = read_disk_bytes(note);
    const std::string etag = workspace_file_etag(note);

    const std::vector<std::string> bad_paths = {
        "/abs/path", "../escape.txt",        "a/..", "a/./b", "a\\b", "a//b", ".",
        "C:/x",      std::string("a\0b", 3),
    };
    for (const std::string& path : bad_paths) {
        SCOPED_TRACE(path);
        expect_code(call_workspace_save("stg_demo", workspace_save_body(path, "new\n", etag)),
                    drogon::k400BadRequest, "invalid path", "invalid_path");
    }
    EXPECT_EQ(read_disk_bytes(note), original);
    EXPECT_EQ(list_dir_names(dir_ / "work"), (std::vector<std::string>{"note.txt", "stg_demo"}));
}

TEST_F(StrategyControllerTest, WorkspaceSaveForbiddenTargetsReturn403) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\necho strategy\n");
    const std::string py =
        make_file_with_content("work/entry.py", "#!/usr/bin/env python3\nprint(1)\n");
    const std::string bin_exe = make_file_with_content("work/bin_exe", std::string("a\0b", 3));
    make_file_with_content("work/note.txt", "old\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    prime_strategy_with("stg_py", py, {{"work_dir", work.string()}});
    prime_strategy_with("stg_bin", bin_exe, {{"work_dir", work.string()}});
    const std::string exe_original = read_disk_bytes(exe);
    const std::string py_original = read_disk_bytes(py);
    const std::string bin_original = read_disk_bytes(bin_exe);

    // 入口 exe：文本入口（.py）与二进制入口均在文本 / 二进制判定之前 403。
    expect_code(call_workspace_save(
                    "stg_py", workspace_save_body("entry.py", "new\n", workspace_file_etag(py))),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
    expect_code(call_workspace_save(
                    "stg_demo", workspace_save_body("stg_demo", "new\n", workspace_file_etag(exe))),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
    expect_code(
        call_workspace_save("stg_bin", workspace_save_body("bin_exe", "new\n", "stale-etag")),
        drogon::k403Forbidden, "file forbidden", "file_forbidden");
    EXPECT_EQ(read_disk_bytes(py), py_original);
    EXPECT_EQ(read_disk_bytes(exe), exe_original);
    EXPECT_EQ(read_disk_bytes(bin_exe), bin_original);

#if !defined(_WIN32)
    // 最终项为符号链接（含指向根内普通文件）→ resolve 403 file_forbidden，目标不变。
    const std::string link_target = make_file_with_content("work/link_target.txt", "target\n");
    const auto link = work / "link.txt";
    std::error_code link_ec;
    std::filesystem::create_symlink(link_target, link, link_ec);
    ASSERT_FALSE(link_ec);
    const std::string target_original = read_disk_bytes(link_target);
    expect_code(
        call_workspace_save(
            "stg_demo", workspace_save_body("link.txt", "new\n", workspace_file_etag(link_target))),
        drogon::k403Forbidden, "file forbidden", "file_forbidden");
    EXPECT_EQ(read_disk_bytes(link_target), target_original);
#endif
    for (const auto& name : list_dir_names(work)) {
        EXPECT_FALSE(name.ends_with(".tmp")) << name;
    }
}

TEST_F(StrategyControllerTest, WorkspaceSaveMissingTargetReturns404) {
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    make_file_with_content("work/note.txt", "old\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", (dir_ / "work").string()}});

    for (const char* path : {"missing.txt", "sub/missing.txt"}) {
        SCOPED_TRACE(path);
        expect_code(call_workspace_save("stg_demo", workspace_save_body(path, "new\n", "etag")),
                    drogon::k404NotFound, "file not found", "file_not_found");
    }
    EXPECT_EQ(list_dir_names(dir_ / "work"), (std::vector<std::string>{"note.txt", "stg_demo"}));
}

TEST_F(StrategyControllerTest, WorkspaceSaveDirectoryAndBinaryReturn400NotTextFile) {
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    make_file_with_content("work/subdir/child.txt", "child\n");
    const std::string binary = make_file_with_content("work/data.bin", std::string("a\0b", 3));
    make_file_with_content("work/nul_content.txt", std::string("a\0b", 3));
    prime_strategy_with("stg_demo", exe, {{"work_dir", (dir_ / "work").string()}});
    const std::string binary_original = read_disk_bytes(binary);

    for (const char* path : {"subdir", "", "data.bin", "nul_content.txt"}) {
        SCOPED_TRACE(path);
        expect_code(call_workspace_save("stg_demo", workspace_save_body(path, "new\n", "etag")),
                    drogon::k400BadRequest, "not text file", "not_text_file");
    }
    EXPECT_EQ(read_disk_bytes(binary), binary_original);
    EXPECT_EQ(list_dir_names(dir_ / "work"),
              (std::vector<std::string>{"data.bin", "nul_content.txt", "stg_demo", "subdir"}));
}

TEST_F(StrategyControllerTest, WorkspaceSaveStateMatrix) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string state_file = make_file_with_content("work/state.txt", "old\n");
    const std::string writable_file = make_file_with_content("work/writable.txt", "old\n");
    const std::string crashed_file = make_file_with_content("work/crashed.txt", "old\n");
    const std::string default_file = make_file_with_content("work/default.txt", "old\n");
    prime_strategy_with("stg_state", exe, {{"work_dir", work.string()}});
    prime_strategy_with("stg_writable", exe, {{"work_dir", work.string()}});
    prime_strategy_with("stg_crashed_enabled", exe,
                        {{"work_dir", work.string()}, {"enabled", true}});
    prime_strategy_with("stg_default", exe, {{"work_dir", work.string()}});
    const std::string state_original = read_disk_bytes(state_file);
    const std::string state_etag = workspace_file_etag(state_file);
    ASSERT_FALSE(state_etag.empty());

    // Starting / Running / Stopping → 409 strategy_read_only，内容不变。
    for (const char* state : {"Starting", "Running", "Stopping"}) {
        SCOPED_TRACE(state);
        set_status_json("stg_state", nlohmann::json{{"state", state}, {"restart_pending", false}});
        expect_code(
            call_workspace_save("stg_state", workspace_save_body("state.txt", "new\n", state_etag)),
            drogon::k409Conflict, "strategy read only", "strategy_read_only");
        EXPECT_EQ(read_disk_bytes(state_file), state_original);
    }

    // Crashed + restart_pending=true → 409 strategy_read_only。
    set_status_json("stg_state", nlohmann::json{{"state", "Crashed"}, {"restart_pending", true}});
    expect_code(
        call_workspace_save("stg_state", workspace_save_body("state.txt", "new\n", state_etag)),
        drogon::k409Conflict, "strategy read only", "strategy_read_only");
    EXPECT_EQ(read_disk_bytes(state_file), state_original);

    // Stopped + enabled=true → 409 strategy_read_only。
    prime_strategy_with("stg_enabled_stopped", exe,
                        {{"work_dir", work.string()}, {"enabled", true}});
    set_status_json("stg_enabled_stopped",
                    nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    expect_code(call_workspace_save("stg_enabled_stopped",
                                    workspace_save_body("state.txt", "new\n", state_etag)),
                drogon::k409Conflict, "strategy read only", "strategy_read_only");
    EXPECT_EQ(read_disk_bytes(state_file), state_original);

    // Stopped + enabled=false → 200 且内容更新。
    set_status_json("stg_writable",
                    nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    auto resp = call_workspace_save(
        "stg_writable",
        workspace_save_body("writable.txt", "new-writable\n", workspace_file_etag(writable_file)));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(read_disk_bytes(writable_file), "new-writable\n");

    // Crashed + restart_pending=false 且 enabled=true 也 writable（按契约）→ 200。
    set_status_json("stg_crashed_enabled",
                    nlohmann::json{{"state", "Crashed"}, {"restart_pending", false}});
    resp = call_workspace_save(
        "stg_crashed_enabled",
        workspace_save_body("crashed.txt", "new-crashed\n", workspace_file_etag(crashed_file)));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(read_disk_bytes(crashed_file), "new-crashed\n");

    // 缺状态条目默认 Stopped / restart_pending=false → 200。
    resp = call_workspace_save(
        "stg_default",
        workspace_save_body("default.txt", "new-default\n", workspace_file_etag(default_file)));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(read_disk_bytes(default_file), "new-default\n");

    // 状态字段类型错 → 按默认 Stopped / restart_pending=false 可写。
    set_status_json("stg_default", nlohmann::json{{"state", 123}, {"restart_pending", "yes"}});
    resp = call_workspace_save(
        "stg_default",
        workspace_save_body("default.txt", "new-default-2\n", workspace_file_etag(default_file)));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(read_disk_bytes(default_file), "new-default-2\n");

    EXPECT_EQ(read_disk_bytes(state_file), state_original);
    for (const auto& name : list_dir_names(work)) {
        EXPECT_FALSE(name.ends_with(".tmp")) << name;
    }
}

TEST_F(StrategyControllerTest, WorkspaceSaveEtagConflictSuccessAndGetConsistency) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/note.txt", "old\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    const std::string old_etag = workspace_file_etag(note);
    ASSERT_FALSE(old_etag.empty());
    const std::string original = read_disk_bytes(note);

    // 错 etag → 409 etag_mismatch，内容与目录不变。
    expect_code(
        call_workspace_save("stg_demo", workspace_save_body("note.txt", "new\n", "stale-etag")),
        drogon::k409Conflict, "etag mismatch", "etag_mismatch");
    EXPECT_EQ(read_disk_bytes(note), original);
    EXPECT_EQ(list_dir_names(work), (std::vector<std::string>{"note.txt", "stg_demo"}));

    // 成功：新 etag ≠ 旧 etag，磁盘更新，无 .tmp 残留。
    const std::string next = "new line\n";
    auto resp = call_workspace_save("stg_demo", workspace_save_body("note.txt", next, old_etag));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    EXPECT_TRUE(body.at("ok").get<bool>());
    ASSERT_TRUE(body.contains("etag"));
    ASSERT_TRUE(body.at("etag").is_string());
    const std::string new_etag = body.at("etag").get<std::string>();
    ASSERT_FALSE(new_etag.empty());
    EXPECT_NE(new_etag, old_etag);
    EXPECT_EQ(read_disk_bytes(note), next);
    EXPECT_EQ(list_dir_names(work), (std::vector<std::string>{"note.txt", "stg_demo"}));

    // GET stat / content 返回同一新 etag。
    auto stat_resp = invoke(&StrategyCtrl::stat_workspace_file,
                            with_param(admin_req(), "path", "note.txt"), std::string("stg_demo"));
    ASSERT_EQ(stat_resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(stat_resp).at("etag").get<std::string>(), new_etag);
    auto content_resp =
        invoke(&StrategyCtrl::read_workspace_content, with_param(admin_req(), "path", "note.txt"),
               std::string("stg_demo"));
    ASSERT_EQ(content_resp->getStatusCode(), drogon::k200OK);
    const auto content_body = parse_body(content_resp);
    EXPECT_EQ(content_body.at("etag").get<std::string>(), new_etag);
    EXPECT_EQ(content_body.at("content").get<std::string>(), next);

    // 新 etag 可继续保存。
    const std::string next2 = "third line\n";
    resp = call_workspace_save("stg_demo", workspace_save_body("note.txt", next2, new_etag));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const std::string new_etag2 = parse_body(resp).at("etag").get<std::string>();
    EXPECT_NE(new_etag2, new_etag);
    EXPECT_EQ(read_disk_bytes(note), next2);
    EXPECT_EQ(workspace_file_etag(note), new_etag2);
    EXPECT_EQ(list_dir_names(work), (std::vector<std::string>{"note.txt", "stg_demo"}));
}

TEST_F(StrategyControllerTest, WorkspaceSaveContentValidationAndLimits) {
    constexpr std::size_t kLimit = kStrategyFileReadLimit;
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/note.txt", "old\n");
    const std::string exact = make_file_with_content("work/exact.txt", "old\n");
    const std::string crlf = make_file_with_content("work/crlf.txt", "old\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    const std::string original = read_disk_bytes(note);
    const std::string etag = workspace_file_etag(note);

    // 含 NUL → 400 invalid_text_content，内容不变。
    expect_code(call_workspace_save("stg_demo",
                                    workspace_save_body("note.txt", std::string("a\0b", 3), etag)),
                drogon::k400BadRequest, "invalid text content", "invalid_text_content");
    EXPECT_EQ(read_disk_bytes(note), original);

    // >1 MiB → 413 file_too_large，内容不变。
    const std::string over(kLimit + 1, 'a');
    expect_code(call_workspace_save("stg_demo", workspace_save_body("note.txt", over, etag)),
                drogon::k413RequestEntityTooLarge, "file too large", "file_too_large");
    EXPECT_EQ(read_disk_bytes(note), original);

    // 既有文件 >1 MiB：即使新内容 ≤1 MiB 且 etag 正确也拒绝，旧文件不被截断覆盖。
    const std::string big = make_file_with_content("work/big.txt", std::string(kLimit + 10, 'B'));
    const std::string big_original = read_disk_bytes(big);
    const std::string big_etag = workspace_file_etag(big);
    ASSERT_FALSE(big_etag.empty());
    expect_code(
        call_workspace_save("stg_demo", workspace_save_body("big.txt", "small\n", big_etag)),
        drogon::k413RequestEntityTooLarge, "file too large", "file_too_large");
    EXPECT_EQ(read_disk_bytes(big), big_original);
    // 只读态下既有 >1 MiB 同样先报 413（与 entry too_large 优先于 state_protected 同口径）。
    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}, {"restart_pending", false}});
    expect_code(
        call_workspace_save("stg_demo", workspace_save_body("big.txt", "small\n", big_etag)),
        drogon::k413RequestEntityTooLarge, "file too large", "file_too_large");
    EXPECT_EQ(read_disk_bytes(big), big_original);
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    // 正好 1 MiB 可保存。
    const std::string exact_content(kLimit, 'Z');
    ASSERT_EQ(exact_content.size(), kLimit);
    auto resp = call_workspace_save(
        "stg_demo", workspace_save_body("exact.txt", exact_content, workspace_file_etag(exact)));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const std::string exact_etag = parse_body(resp).at("etag").get<std::string>();
    EXPECT_EQ(read_disk_bytes(exact), exact_content);
    EXPECT_EQ(workspace_file_etag(exact), exact_etag);

    // CRLF 字节原样保存。
    const std::string crlf_content = "a\r\nb\r\n";
    resp = call_workspace_save(
        "stg_demo", workspace_save_body("crlf.txt", crlf_content, workspace_file_etag(crlf)));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(read_disk_bytes(crlf), crlf_content);
    EXPECT_EQ(parse_body(resp).at("etag").get<std::string>(), workspace_file_etag(crlf));

    EXPECT_EQ(list_dir_names(work), (std::vector<std::string>{"big.txt", "crlf.txt", "exact.txt",
                                                              "note.txt", "stg_demo"}));
}

TEST_F(StrategyControllerTest, WorkspaceSaveWriteFailureReturns500WithCode) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/note.txt", "old\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    const std::string etag = workspace_file_etag(note);
    ASSERT_FALSE(etag.empty());
    // 非空目录占住 `<target>.tmp`：原子写打开临时文件失败，旧文件保持原样。
    make_file_with_content("work/note.txt.tmp/keep.txt", "keep");
    const std::string original = read_disk_bytes(note);

    expect_code(call_workspace_save("stg_demo", workspace_save_body("note.txt", "new\n", etag)),
                drogon::k500InternalServerError, "file write failed", "file_write_failed");
    EXPECT_EQ(read_disk_bytes(note), original);
    EXPECT_EQ(read_disk_bytes((work / "note.txt.tmp" / "keep.txt").string()), "keep");
    EXPECT_EQ(list_dir_names(work),
              (std::vector<std::string>{"note.txt", "note.txt.tmp", "stg_demo"}));
    EXPECT_EQ(list_dir_names(work / "note.txt.tmp"), std::vector<std::string>{"keep.txt"});
}

TEST_F(StrategyControllerTest, WorkspaceSaveConfirmRequiredForLogsReadmeAndConfig) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/note.txt", "old\n");
    const std::string log = make_file_with_content("work/app.log", "line\n");
    const std::string readme = make_file_with_content("work/README.md", "readme\n");
    const std::string cfg = make_file_with_content("work/cfg.json", "{\"old\": true}\n");
    prime_strategy_with(
        "stg_demo", exe,
        {{"work_dir", work.string()}, {"readme_path", readme}, {"config_path", cfg}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    // 普通非受保护目标：缺省 confirm 仍可保存。
    auto resp = call_workspace_save(
        "stg_demo", workspace_save_body("note.txt", "new\n", workspace_file_etag(note)));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(read_disk_bytes(note), "new\n");

    // 日志 / 登记 readme / 根内配置目标：缺省或 false 的 confirm → 409 confirmation_required。
    struct ProtectedCase {
        const char* path;
        const char* new_content;
    };
    const ProtectedCase cases[] = {
        {"app.log", "line2\n"}, {"README.md", "readme2\n"}, {"cfg.json", "{\"new\": 1}\n"}};
    for (const auto& item : cases) {
        SCOPED_TRACE(item.path);
        const std::string target = (work / item.path).string();
        const std::string original = read_disk_bytes(target);
        const std::string etag = workspace_file_etag(target);
        ASSERT_FALSE(etag.empty());

        expect_code(
            call_workspace_save("stg_demo", workspace_save_body(item.path, item.new_content, etag)),
            drogon::k409Conflict, "confirmation required", "confirmation_required");
        EXPECT_EQ(read_disk_bytes(target), original);

        expect_code(call_workspace_save("stg_demo", workspace_save_body_with_confirm(
                                                        item.path, item.new_content, etag, false)),
                    drogon::k409Conflict, "confirmation required", "confirmation_required");
        EXPECT_EQ(read_disk_bytes(target), original);

        // 带 confirm:true 成功，etag 更新且与 GET 同源。
        resp = call_workspace_save(
            "stg_demo", workspace_save_body_with_confirm(item.path, item.new_content, etag, true));
        ASSERT_EQ(resp->getStatusCode(), drogon::k200OK) << item.path;
        const auto body = parse_body(resp);
        EXPECT_TRUE(body.at("ok").get<bool>());
        const std::string new_etag = body.at("etag").get<std::string>();
        EXPECT_NE(new_etag, etag);
        EXPECT_EQ(read_disk_bytes(target), item.new_content);
        EXPECT_EQ(workspace_file_etag(target), new_etag);
    }

    EXPECT_EQ(list_dir_names(work), (std::vector<std::string>{"README.md", "app.log", "cfg.json",
                                                              "note.txt", "stg_demo"}));
    for (const auto& name : list_dir_names(work)) {
        EXPECT_FALSE(name.ends_with(".tmp")) << name;
    }
}

TEST_F(StrategyControllerTest, WorkspaceSaveConfigTargetStateEtagAndSuccess) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string cfg = make_file_with_content("work/cfg.json", "{\"old\": true}\n");
    prime_strategy_with("stg_cfg", exe, {{"work_dir", work.string()}, {"config_path", cfg}});
    const std::string original = read_disk_bytes(cfg);
    const std::string old_etag = disk_config_etag(cfg);
    ASSERT_FALSE(old_etag.empty());
    EXPECT_EQ(workspace_file_etag(cfg), old_etag);
    const std::string next = "{\"new\": 1}\n";

    // Starting / Running / Stopping → 409 strategy_running（配置目标走配置可编辑门禁）。
    for (const char* state : {"Starting", "Running", "Stopping"}) {
        SCOPED_TRACE(state);
        set_status_json("stg_cfg", nlohmann::json{{"state", state}, {"restart_pending", false}});
        expect_code(call_workspace_save("stg_cfg", workspace_save_body("cfg.json", next, old_etag)),
                    drogon::k409Conflict, "strategy running", "strategy_running");
        EXPECT_EQ(read_disk_bytes(cfg), original);
    }

    // Crashed + restart_pending=true → 409 restart_pending。
    set_status_json("stg_cfg", nlohmann::json{{"state", "Crashed"}, {"restart_pending", true}});
    expect_code(
        call_workspace_save("stg_cfg", workspace_save_body_confirmed("cfg.json", next, old_etag)),
        drogon::k409Conflict, "restart pending", "restart_pending");
    EXPECT_EQ(read_disk_bytes(cfg), original);

    // enabled=true && Stopped → 409 strategy_running。
    prime_strategy_with("stg_cfg", exe,
                        {{"work_dir", work.string()}, {"config_path", cfg}, {"enabled", true}});
    set_status_json("stg_cfg", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    expect_code(
        call_workspace_save("stg_cfg", workspace_save_body_confirmed("cfg.json", next, old_etag)),
        drogon::k409Conflict, "strategy running", "strategy_running");
    EXPECT_EQ(read_disk_bytes(cfg), original);

    // 关键：enabled=false && Stopped && restart_pending=true → 409 restart_pending
    // （配置门禁优先于非配置的 strategy_read_only 门禁）。
    prime_strategy_with("stg_cfg", exe, {{"work_dir", work.string()}, {"config_path", cfg}});
    set_status_json("stg_cfg", nlohmann::json{{"state", "Stopped"}, {"restart_pending", true}});
    expect_code(
        call_workspace_save("stg_cfg", workspace_save_body_confirmed("cfg.json", next, old_etag)),
        drogon::k409Conflict, "restart pending", "restart_pending");
    EXPECT_EQ(read_disk_bytes(cfg), original);

    // 可编辑态 + 错 etag → 409 etag_mismatch（先于语法 / 内容校验）。
    set_status_json("stg_cfg", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    expect_code(call_workspace_save(
                    "stg_cfg", workspace_save_body_confirmed("cfg.json", "{bad", "stale-etag")),
                drogon::k409Conflict, "etag mismatch", "etag_mismatch");
    EXPECT_EQ(read_disk_bytes(cfg), original);

    // 非法 JSON 语法 → 400 invalid_config_syntax（line 3, column 1）。
    expect_invalid_config_syntax(
        call_workspace_save("stg_cfg",
                            workspace_save_body_confirmed("cfg.json", "{\n  \"a\": \n}", old_etag)),
        3, 1);
    EXPECT_EQ(read_disk_bytes(cfg), original);

    // 成功 → 200 {ok:true, etag}、落盘、与 GET 同 etag。
    auto resp =
        call_workspace_save("stg_cfg", workspace_save_body_confirmed("cfg.json", next, old_etag));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    EXPECT_TRUE(body.at("ok").get<bool>());
    const std::string new_etag = body.at("etag").get<std::string>();
    ASSERT_FALSE(new_etag.empty());
    EXPECT_NE(new_etag, old_etag);
    EXPECT_EQ(read_disk_bytes(cfg), next);
    EXPECT_EQ(disk_config_etag(cfg), new_etag);
    EXPECT_EQ(workspace_file_etag(cfg), new_etag);
    EXPECT_EQ(list_dir_names(work), (std::vector<std::string>{"cfg.json", "stg_demo"}));

    auto stat_resp = invoke(&StrategyCtrl::stat_workspace_file,
                            with_param(admin_req(), "path", "cfg.json"), std::string("stg_cfg"));
    ASSERT_EQ(stat_resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(stat_resp).at("etag").get<std::string>(), new_etag);
    auto content_resp = invoke(&StrategyCtrl::read_workspace_content,
                               with_param(admin_req(), "path", "cfg.json"), std::string("stg_cfg"));
    ASSERT_EQ(content_resp->getStatusCode(), drogon::k200OK);
    const auto content_body = parse_body(content_resp);
    EXPECT_EQ(content_body.at("etag").get<std::string>(), new_etag);
    EXPECT_EQ(content_body.at("content").get<std::string>(), next);
    auto file_req = with_param(admin_req(), "kind", "config");
    const auto file_resp = invoke(&StrategyCtrl::read_file, file_req, std::string("stg_cfg"));
    ASSERT_EQ(file_resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(file_resp).at("etag").get<std::string>(), new_etag);

    // 新 etag 可继续保存。
    const std::string next2 = "{\"new\": 2}\n";
    resp =
        call_workspace_save("stg_cfg", workspace_save_body_confirmed("cfg.json", next2, new_etag));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const std::string new_etag2 = parse_body(resp).at("etag").get<std::string>();
    EXPECT_NE(new_etag2, new_etag);
    EXPECT_EQ(read_disk_bytes(cfg), next2);
    EXPECT_EQ(disk_config_etag(cfg), new_etag2);
    EXPECT_EQ(list_dir_names(work), (std::vector<std::string>{"cfg.json", "stg_demo"}));
}

TEST_F(StrategyControllerTest, WorkspaceSaveConfigTargetFormatAndSizeLimits) {
    constexpr std::size_t kLimit = kStrategyFileReadLimit;
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");

    // .xml → 400 unsupported_config_format。
    const std::string xml = make_file_with_content("work/bad.xml", "<a/>\n");
    prime_strategy_with("stg_xml", exe, {{"work_dir", work.string()}, {"config_path", xml}});
    set_status_json("stg_xml", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    const std::string xml_original = read_disk_bytes(xml);
    const std::string xml_etag = disk_config_etag(xml);
    ASSERT_FALSE(xml_etag.empty());
    expect_code(call_workspace_save(
                    "stg_xml", workspace_save_body_confirmed("bad.xml", "{\"a\": 1}\n", xml_etag)),
                drogon::k400BadRequest, "unsupported config format", "unsupported_config_format");
    EXPECT_EQ(read_disk_bytes(xml), xml_original);

    // 新内容 > 1 MiB → 413 config_too_large。
    const std::string cfg_new = make_file_with_content("work/cfg_new.json", "{\"old\": true}\n");
    prime_strategy_with("stg_new", exe, {{"work_dir", work.string()}, {"config_path", cfg_new}});
    set_status_json("stg_new", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    const std::string new_original = read_disk_bytes(cfg_new);
    const std::string over(kLimit + 1, ' ');
    expect_code(
        call_workspace_save("stg_new", workspace_save_body_confirmed("cfg_new.json", over,
                                                                     disk_config_etag(cfg_new))),
        drogon::k413RequestEntityTooLarge, "config too large", "config_too_large");
    EXPECT_EQ(read_disk_bytes(cfg_new), new_original);

    // 既有配置 > 1 MiB → 413 config_too_large（读取先于可编辑 / etag / 内容校验）。
    const std::string cfg_big =
        make_file_with_content("work/big.json", std::string(kLimit + 1, 'a'));
    prime_strategy_with("stg_big", exe, {{"work_dir", work.string()}, {"config_path", cfg_big}});
    set_status_json("stg_big", nlohmann::json{{"state", "Running"}, {"restart_pending", true}});
    expect_code(call_workspace_save("stg_big", workspace_save_body_confirmed(
                                                   "big.json", "{\"a\": 1}\n", "stale-etag")),
                drogon::k413RequestEntityTooLarge, "config too large", "config_too_large");
    EXPECT_EQ(read_disk_bytes(cfg_big).size(), kLimit + 1);
    EXPECT_EQ(list_dir_names(work),
              (std::vector<std::string>{"bad.xml", "big.json", "cfg_new.json", "stg_demo"}));
}

TEST_F(StrategyControllerTest, WorkspaceSaveConfigTargetWriteFailureReturns500WithoutCode) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string cfg = make_file_with_content("work/cfg.json", "{\"old\": true}\n");
    prime_strategy_with("stg_cfg", exe, {{"work_dir", work.string()}, {"config_path", cfg}});
    set_status_json("stg_cfg", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    const std::string etag = disk_config_etag(cfg);
    ASSERT_FALSE(etag.empty());
    make_file_with_content("work/cfg.json.tmp/keep.txt", "keep");
    const std::string original = read_disk_bytes(cfg);

    expect_no_code(call_workspace_save("stg_cfg", workspace_save_body_confirmed(
                                                      "cfg.json", "{\"new\": 1}\n", etag)),
                   drogon::k500InternalServerError, "config write failed");
    EXPECT_EQ(read_disk_bytes(cfg), original);
    EXPECT_EQ(read_disk_bytes((work / "cfg.json.tmp" / "keep.txt").string()), "keep");
    EXPECT_EQ(list_dir_names(work),
              (std::vector<std::string>{"cfg.json", "cfg.json.tmp", "stg_demo"}));
}

// ============================================================================
// 策略文件工作区管理端点（POST .../files/create|rename|delete|upload；
// 契约 rest §2.14 / ADR 0099，issue #1315）
// ============================================================================

/// 阻塞 work / 回调用的可释放闸门：占满 worker 或 transfer 槽位后测试再放行。
struct WorkerBlocker {
    std::mutex mutex;
    std::condition_variable cv;
    bool released = false;

    void release() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            released = true;
        }
        cv.notify_all();
    }

    void wait() {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [this] { return released; });
    }
};

/// 测试收尾自动放行，避免 pool 析构等待阻塞 worker。
struct WorkerBlockerGuard {
    std::shared_ptr<WorkerBlocker> blocker = std::make_shared<WorkerBlocker>();
    ~WorkerBlockerGuard() { blocker->release(); }
    WorkerBlockerGuard() = default;
    WorkerBlockerGuard(const WorkerBlockerGuard&) = delete;
    WorkerBlockerGuard& operator=(const WorkerBlockerGuard&) = delete;
};

/// 用阻塞 work 占满 pool 全部 worker 线程（释放前 handler 提交的磁盘任务不会执行）。
static void block_all_workers(const std::shared_ptr<StrategyTransferPool>& pool,
                              const std::shared_ptr<WorkerBlocker>& blocker) {
    ASSERT_NE(pool.get(), nullptr);
    const std::size_t count = pool->worker_count();
    ASSERT_GE(count, 1u);
    for (std::size_t i = 0; i < count; ++i) {
        const auto status = pool->submit_background([blocker]() { blocker->wait(); }, [] {}, [] {});
        EXPECT_EQ(status, StrategyTransferSubmitStatus::Ok);
    }
}

/// 占用 transfer 槽位（入队即占位；用于 429 too_many_transfers 确定性测试）。
static void occupy_transfer_slots(const std::shared_ptr<StrategyTransferPool>& pool,
                                  std::size_t count,
                                  const std::shared_ptr<WorkerBlocker>& blocker) {
    ASSERT_NE(pool.get(), nullptr);
    for (std::size_t i = 0; i < count; ++i) {
        const auto status = pool->submit_transfer([blocker]() { blocker->wait(); }, [] {}, [] {});
        EXPECT_EQ(status, StrategyTransferSubmitStatus::Ok);
    }
}

/// 等待 transfer 槽位随 complete / on_timeout 释放归零（上界为 stall 容忍防挂死预算，命中即早退）。
static bool wait_for_transfers_zero(const std::shared_ptr<StrategyTransferPool>& pool) {
    const auto deadline = std::chrono::steady_clock::now() + kHostStallGuardBudget;
    while (pool->active_transfers() != 0) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

/// 等待 pool 把已入队任务处理完（避免超时取消后测试收尾与迟到 worker 竞态）。
static void drain_pool(const std::shared_ptr<StrategyTransferPool>& pool) {
    struct DrainState {
        std::mutex mutex;
        std::condition_variable cv;
        std::size_t finished = 0;
    };
    ASSERT_NE(pool.get(), nullptr);
    const std::size_t count = pool->worker_count();
    auto state = std::make_shared<DrainState>();
    const auto finish = [state]() {
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            ++state->finished;
        }
        state->cv.notify_all();
    };
    for (std::size_t i = 0; i < count; ++i) {
        const auto status = pool->submit_background([] {}, finish, finish);
        EXPECT_EQ(status, StrategyTransferSubmitStatus::Ok);
    }
    std::unique_lock<std::mutex> lock(state->mutex);
    const bool ok =
        state->cv.wait_for(lock, kHostStallGuardBudget, [&] { return state->finished >= count; });
    EXPECT_TRUE(ok) << "pool drain timeout";
}

static drogon::HttpRequestPtr workspace_upload_request(const std::string& path,
                                                       const std::string& body,
                                                       const std::string& confirm,
                                                       bool admin) {
    auto req = drogon::HttpRequest::newHttpRequest();
    req->getAttributes()->insert("user_id", std::string(admin ? "admin" : "regular"));
    req->setBody(body);
    if (!path.empty()) {
        req->setParameter("path", path);
    }
    if (!confirm.empty()) {
        req->setParameter("confirm", confirm);
    }
    return req;
}

TEST_F(StrategyControllerTest,
       WorkspaceManagementEndpointsAsNonAdminReturn403BeforeTargetAndParams) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    make_file_with_content("work/note.txt", "old\n");
    prime_md_source();
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});

    for (const char* target : {"stg_demo", "dzmd_ctp", "stg_missing"}) {
        SCOPED_TRACE(target);
        auto upload = workspace_upload_request("/abs/path", "bytes", "bogus", /*admin=*/false);
        expect_code(invoke(&StrategyCtrl::upload_workspace_file, upload, std::string(target)),
                    drogon::k403Forbidden, "admin required", "admin_required");
        expect_code(
            invoke(&StrategyCtrl::create_workspace_file, user_req("{bad"), std::string(target)),
            drogon::k403Forbidden, "admin required", "admin_required");
        expect_code(
            invoke(&StrategyCtrl::rename_workspace_file, user_req("{bad"), std::string(target)),
            drogon::k403Forbidden, "admin required", "admin_required");
        expect_code(
            invoke(&StrategyCtrl::delete_workspace_file, user_req("{bad"), std::string(target)),
            drogon::k403Forbidden, "admin required", "admin_required");
    }
}

TEST_F(StrategyControllerTest,
       WorkspaceManagementEndpointsUnknownOrNonStrategyReturn404BeforeParams) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    prime_md_source();
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});

    for (const char* target : {"stg_missing", "dzmd_ctp"}) {
        SCOPED_TRACE(target);
        // query / body 均非法：策略目标 404 先于形状校验。
        auto upload = workspace_upload_request("/abs/path", "bytes", "bogus", /*admin=*/true);
        expect_code(invoke(&StrategyCtrl::upload_workspace_file, upload, std::string(target)),
                    drogon::k404NotFound, "strategy not found", "strategy_not_found");
        expect_code(
            invoke(&StrategyCtrl::create_workspace_file, admin_req("{bad"), std::string(target)),
            drogon::k404NotFound, "strategy not found", "strategy_not_found");
        expect_code(
            invoke(&StrategyCtrl::rename_workspace_file, admin_req("{bad"), std::string(target)),
            drogon::k404NotFound, "strategy not found", "strategy_not_found");
        expect_code(
            invoke(&StrategyCtrl::delete_workspace_file, admin_req("{bad"), std::string(target)),
            drogon::k404NotFound, "strategy not found", "strategy_not_found");
    }
}

TEST_F(StrategyControllerTest, WorkspaceCreateBodyValidationReturns400) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    expect_code(
        invoke(&StrategyCtrl::create_workspace_file, admin_req("{bad"), std::string("stg_demo")),
        drogon::k400BadRequest, "invalid json", "invalid_json");

    const std::vector<std::string> bad_bodies = {
        "[]",
        "\"text\"",
        "42",
        "null",
        nlohmann::json{{"kind", "file"}}.dump(),
        nlohmann::json{{"path", 1}, {"kind", "file"}}.dump(),
        nlohmann::json{{"path", nullptr}, {"kind", "file"}}.dump(),
        nlohmann::json{{"path", "ok.txt"}}.dump(),
        nlohmann::json{{"path", "ok.txt"}, {"kind", 1}}.dump(),
        nlohmann::json{{"path", "ok.txt"}, {"kind", nullptr}}.dump(),
        nlohmann::json{{"path", "ok.txt"}, {"kind", "symlink"}}.dump(),
        nlohmann::json{{"path", "ok.txt"}, {"kind", ""}}.dump(),
        nlohmann::json{{"path", "ok.txt"}, {"kind", "FILE"}}.dump(),
    };
    for (const std::string& body : bad_bodies) {
        SCOPED_TRACE(body);
        expect_code(
            invoke(&StrategyCtrl::create_workspace_file, admin_req(body), std::string("stg_demo")),
            drogon::k400BadRequest, "bad request", "invalid_body");
    }
    EXPECT_EQ(list_dir_names(work), std::vector<std::string>{"stg_demo"});
}

TEST_F(StrategyControllerTest, WorkspaceCreateInvalidAndReservedPathsReturn400) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}, {"restart_pending", false}});

    const std::vector<std::string> bad_paths = {
        "",
        "/abs/path",
        "../escape.txt",
        "a/..",
        "a/./b",
        "a\\b",
        "a//b",
        ".",
        "C:/x",
        std::string("a\0b", 3),
        "CON",
        "con",
        "aux.txt",
        "nul",
        "COM1.log",
        "LPT9",
        "a:b",
        "a<b",
        "a>b",
        "a\"b",
        "a|b",
        "a?b",
        "a*b",
        "trailing.",
        "trailing ",
        "dir/end.",
        "dir/end ",
        "dir/COM1",
        std::string(4097, 'a'),
    };
    for (const std::string& path : bad_paths) {
        for (const char* kind : {"file", "directory"}) {
            SCOPED_TRACE(path + " kind=" + kind);
            expect_code(call_create("stg_demo", nlohmann::json{{"path", path}, {"kind", kind}}),
                        drogon::k400BadRequest, "invalid path", "invalid_path");
        }
    }
    EXPECT_EQ(list_dir_names(work), std::vector<std::string>{"stg_demo"});
}

TEST_F(StrategyControllerTest, WorkspaceCreateSymlinkAndSystemDirReturn403) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});

#if !defined(_WIN32)
    std::error_code link_ec;
    std::filesystem::create_directories(dir_ / "outside");
    std::filesystem::create_symlink(dir_ / "outside", work / "link_dir", link_ec);
    ASSERT_FALSE(link_ec);
    for (const char* kind : {"file", "directory"}) {
        SCOPED_TRACE(kind);
        expect_code(
            call_create("stg_demo", nlohmann::json{{"path", "link_dir/new_item"}, {"kind", kind}}),
            drogon::k403Forbidden, "file forbidden", "file_forbidden");
    }
    EXPECT_TRUE(list_dir_names(dir_ / "outside").empty());
#endif

    const auto home = dztrader::paths::home();
    (void)dztrader::paths::configs();
    (void)dztrader::paths::db();
    (void)dztrader::paths::shm();
    (void)dztrader::paths::logs();
    (void)dztrader::paths::cache();
    prime_strategy_with("stg_home", exe, {{"work_dir", home.string()}});
    for (const char* path : {"configs/new.json", "db/new.db", "shm/new_item", "logs/new.log",
                             "cache/new_item", "flow/new_item"}) {
        SCOPED_TRACE(path);
        expect_code(call_create("stg_home", nlohmann::json{{"path", path}, {"kind", "file"}}),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
    }
    prime_strategy_with("stg_sysroot", exe, {{"work_dir", dztrader::paths::logs().string()}});
    expect_code(call_create("stg_sysroot", nlohmann::json{{"path", "new.txt"}, {"kind", "file"}}),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
}

TEST_F(StrategyControllerTest, WorkspaceCreateExistingAndMissingParentReturn409And404) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    make_file_with_content("work/note.txt", "old\n");
    make_file_with_content("work/subdir/keep.txt", "keep\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}, {"restart_pending", false}});

    // 目标已存在 → 409 file_exists（文件 / 目录；kind 不改变冲突判定）。
    const std::vector<nlohmann::json> existing_bodies = {
        nlohmann::json{{"path", "note.txt"}, {"kind", "file"}},
        nlohmann::json{{"path", "note.txt"}, {"kind", "directory"}},
        nlohmann::json{{"path", "subdir"}, {"kind", "directory"}},
        nlohmann::json{{"path", "subdir"}, {"kind", "file"}},
    };
    for (const auto& body : existing_bodies) {
        SCOPED_TRACE(body.dump());
        expect_code(call_create("stg_demo", body), drogon::k409Conflict, "file exists",
                    "file_exists");
    }

    // 父目录不存在 / 父项不是目录 → 404 file_not_found。
    const std::vector<nlohmann::json> missing_parent_bodies = {
        nlohmann::json{{"path", "missing/child.txt"}, {"kind", "file"}},
        nlohmann::json{{"path", "missing/sub"}, {"kind", "directory"}},
        nlohmann::json{{"path", "note.txt/child.txt"}, {"kind", "file"}},
        nlohmann::json{{"path", "note.txt/sub"}, {"kind", "directory"}},
    };
    for (const auto& body : missing_parent_bodies) {
        SCOPED_TRACE(body.dump());
        expect_code(call_create("stg_demo", body), drogon::k404NotFound, "file not found",
                    "file_not_found");
    }
    EXPECT_EQ(list_dir_names(work), (std::vector<std::string>{"note.txt", "stg_demo", "subdir"}));
}

TEST_F(StrategyControllerTest, WorkspaceCreateSucceedsInReadOnlyAndWritableStates) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});

    // read_only（Running）：新建空文件与目录仍允许。
    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}, {"restart_pending", false}});
    auto resp = call_create("stg_demo", nlohmann::json{{"path", "ro_file.txt"}, {"kind", "file"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k201Created);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"path", "ro_file.txt"}}));
    EXPECT_TRUE(std::filesystem::is_regular_file(work / "ro_file.txt"));
    EXPECT_EQ(read_disk_bytes((work / "ro_file.txt").string()), "");

    resp = call_create("stg_demo", nlohmann::json{{"path", "ro_dir"}, {"kind", "directory"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k201Created);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"path", "ro_dir"}}));
    EXPECT_TRUE(std::filesystem::is_directory(work / "ro_dir"));

    // 父目录已存在：单层新建下一层允许（不递归创建缺失父级）。
    resp = call_create("stg_demo", nlohmann::json{{"path", "ro_dir/child"}, {"kind", "directory"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k201Created);
    EXPECT_TRUE(std::filesystem::is_directory(work / "ro_dir" / "child"));

    // Crashed + restart_pending=true（read_only）：新建仍允许。
    set_status_json("stg_demo", nlohmann::json{{"state", "Crashed"}, {"restart_pending", true}});
    resp = call_create("stg_demo", nlohmann::json{{"path", "crashed_ro.txt"}, {"kind", "file"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k201Created);

    // writable（Stopped && enabled=false）：新建允许。
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    resp = call_create("stg_demo", nlohmann::json{{"path", "rw_file.txt"}, {"kind", "file"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k201Created);
    EXPECT_EQ(parse_body(resp).at("path").get<std::string>(), "rw_file.txt");
    EXPECT_TRUE(std::filesystem::is_regular_file(work / "rw_file.txt"));
    EXPECT_EQ(read_disk_bytes((work / "rw_file.txt").string()), "");
}

#if !defined(_WIN32)
TEST_F(StrategyControllerTest, WorkspaceCreateFailureReturns500FileWriteFailed) {
    if (::geteuid() == 0) {
        GTEST_SKIP() << "root bypasses directory permissions";
    }
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const auto ro_dir = work / "ro";
    std::filesystem::create_directories(ro_dir);
    std::error_code perms_ec;
    std::filesystem::permissions(
        ro_dir, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec,
        std::filesystem::perm_options::replace, perms_ec);
    ASSERT_FALSE(perms_ec);
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    expect_code(call_create("stg_demo", nlohmann::json{{"path", "ro/new.txt"}, {"kind", "file"}}),
                drogon::k500InternalServerError, "file write failed", "file_write_failed");
    expect_code(
        call_create("stg_demo", nlohmann::json{{"path", "ro/newdir"}, {"kind", "directory"}}),
        drogon::k500InternalServerError, "file write failed", "file_write_failed");
    EXPECT_TRUE(list_dir_names(ro_dir).empty());
    const auto audits = audit_rows("stg_demo");
    ASSERT_GE(audits.size(), 2u);
    EXPECT_EQ(audits[0].action, "create");
    EXPECT_EQ(audits[0].result, "failed");
    EXPECT_EQ(audits[0].reason, "write_failed");
    std::filesystem::permissions(ro_dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, perms_ec);
}
#endif

TEST_F(StrategyControllerTest, WorkspaceUploadQueryShapeAndPathErrorsReturn400And413) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    make_file_with_content("work/subdir/keep.txt", "keep\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    const std::string original_exe = read_disk_bytes(exe);

    // confirm 非法值 → 400 invalid_body；文件不落盘。
    for (const char* confirm : {"true", "2", "-1", "yes", "01"}) {
        SCOPED_TRACE(confirm);
        expect_code(call_upload("stg_demo", "new.txt", "hello\n", confirm), drogon::k400BadRequest,
                    "bad request", "invalid_body");
    }
    // confirm 存在但为空串 → 400 invalid_body（缺省才默认 0），文件不落盘。
    auto empty_confirm_req = admin_req("hello\n");
    empty_confirm_req->setParameter("path", "new.txt");
    empty_confirm_req->setParameter("confirm", "");
    expect_code(
        invoke(&StrategyCtrl::upload_workspace_file, empty_confirm_req, std::string("stg_demo")),
        drogon::k400BadRequest, "bad request", "invalid_body");
    EXPECT_FALSE(std::filesystem::exists(work / "new.txt"));
    // confirm 缺省（默认 0）与显式 0 / 1 均合法。
    auto default_confirm_req = admin_req("hello\n");
    default_confirm_req->setParameter("path", "confirm_default.txt");
    auto confirm_resp =
        invoke(&StrategyCtrl::upload_workspace_file, default_confirm_req, std::string("stg_demo"));
    ASSERT_EQ(confirm_resp->getStatusCode(), drogon::k201Created);
    EXPECT_TRUE(std::filesystem::exists(work / "confirm_default.txt"));
    confirm_resp = call_upload("stg_demo", "confirm_zero.txt", "hello\n", "0");
    ASSERT_EQ(confirm_resp->getStatusCode(), drogon::k201Created);
    EXPECT_TRUE(std::filesystem::exists(work / "confirm_zero.txt"));
    confirm_resp = call_upload("stg_demo", "confirm_one.txt", "hello\n", "1");
    ASSERT_EQ(confirm_resp->getStatusCode(), drogon::k201Created);
    EXPECT_TRUE(std::filesystem::exists(work / "confirm_one.txt"));
    // path 为空（缺省 / 显式空）→ 400 invalid_path。
    expect_code(call_upload("stg_demo", "", "hello\n", "1"), drogon::k400BadRequest, "invalid path",
                "invalid_path");
    auto empty_path_req = admin_req("hello\n");
    empty_path_req->setParameter("path", "");
    empty_path_req->setParameter("confirm", "1");
    expect_code(
        invoke(&StrategyCtrl::upload_workspace_file, empty_path_req, std::string("stg_demo")),
        drogon::k400BadRequest, "invalid path", "invalid_path");

    // 超过 4 MiB → 413 file_too_large（同步拒绝，不占传输槽）。
    const std::string over(kStrategyUploadLimit + 1, 'x');
    expect_code(call_upload("stg_demo", "big.txt", over, "1"), drogon::k413RequestEntityTooLarge,
                "file too large", "file_too_large");
    EXPECT_FALSE(std::filesystem::exists(work / "big.txt"));
    EXPECT_FALSE(std::filesystem::exists(work / "new.txt"));

    // 正好 4 MiB 可上传（新目标 201）。
    const std::string exact(kStrategyUploadLimit, 'y');
    auto resp = call_upload("stg_demo", "exact.txt", exact, "1");
    ASSERT_EQ(resp->getStatusCode(), drogon::k201Created);
    EXPECT_EQ(read_disk_bytes((work / "exact.txt").string()), exact);

    // 目标为目录 → 400 not_text_file。
    expect_code(call_upload("stg_demo", "subdir", "x", "1"), drogon::k400BadRequest,
                "not text file", "not_text_file");
    // 父目录缺失 → 404 file_not_found。
    expect_code(call_upload("stg_demo", "missing/new.txt", "x", "1"), drogon::k404NotFound,
                "file not found", "file_not_found");

    // 路径形状非法 → 400 invalid_path；保留名同样拒绝。
    for (const char* path : {"/abs/path", "../escape.txt", "a/..", "a/./b", "a\\b", "a//b", ".",
                             "C:/x", "CON", "aux.txt", "a:b", "trailing."}) {
        SCOPED_TRACE(path);
        expect_code(call_upload("stg_demo", path, "x", "1"), drogon::k400BadRequest, "invalid path",
                    "invalid_path");
    }

#if !defined(_WIN32)
    // 目标被符号链接占据 → 403 file_forbidden。
    std::error_code link_ec;
    std::filesystem::create_symlink(work / "subdir" / "keep.txt", work / "link.txt", link_ec);
    ASSERT_FALSE(link_ec);
    expect_code(call_upload("stg_demo", "link.txt", "x", "1"), drogon::k403Forbidden,
                "file forbidden", "file_forbidden");
#endif

    // 系统数据目录 → 403 file_forbidden。
    const auto home = dztrader::paths::home();
    (void)dztrader::paths::configs();
    (void)dztrader::paths::db();
    (void)dztrader::paths::logs();
    prime_strategy_with("stg_home", exe, {{"work_dir", home.string()}});
    for (const char* path : {"configs/webui.json", "db/x", "logs/app.log"}) {
        SCOPED_TRACE(path);
        expect_code(call_upload("stg_home", path, "x", "1"), drogon::k403Forbidden,
                    "file forbidden", "file_forbidden");
    }
    EXPECT_EQ(read_disk_bytes(exe), original_exe);
}

TEST_F(StrategyControllerTest, WorkspaceUploadNewTargetSucceedsRawBytesInBothStates) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});

    // read_only（Running）：上传新文件（目标不存在）允许；原始字节含 NUL / 非 UTF-8 原样落盘。
    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}, {"restart_pending", false}});
    const std::string raw("a\0b\n\xff\xfe", 6);
    auto resp = call_upload("stg_demo", "new.bin", raw);
    ASSERT_EQ(resp->getStatusCode(), drogon::k201Created);
    auto body = parse_body(resp);
    EXPECT_TRUE(body.at("ok").get<bool>());
    EXPECT_FALSE(body.at("replaced").get<bool>());
    EXPECT_FALSE(body.contains("etag"));  // 二进制无 etag（为空时省略字段）。
    EXPECT_EQ(read_disk_bytes((work / "new.bin").string()), raw);

    // 文本新目标：201 + etag（与 GET stat 同源）。
    const std::string text = "{\"not\": \"parsed as json\"}\n";
    resp = call_upload("stg_demo", "new.txt", text);
    ASSERT_EQ(resp->getStatusCode(), drogon::k201Created);
    body = parse_body(resp);
    EXPECT_TRUE(body.at("ok").get<bool>());
    EXPECT_FALSE(body.at("replaced").get<bool>());
    ASSERT_TRUE(body.contains("etag"));
    EXPECT_EQ(body.at("etag").get<std::string>(), workspace_file_etag(work / "new.txt"));
    EXPECT_EQ(read_disk_bytes((work / "new.txt").string()), text);

    // Crashed + restart_pending=true（read_only）同样允许新目标。
    set_status_json("stg_demo", nlohmann::json{{"state", "Crashed"}, {"restart_pending", true}});
    resp = call_upload("stg_demo", "crashed.txt", "crashed\n");
    ASSERT_EQ(resp->getStatusCode(), drogon::k201Created);
    EXPECT_EQ(read_disk_bytes((work / "crashed.txt").string()), "crashed\n");

    // writable（Stopped && enabled=false）：新目标允许。
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    resp = call_upload("stg_demo", "writable.txt", "writable\n");
    ASSERT_EQ(resp->getStatusCode(), drogon::k201Created);
    EXPECT_EQ(read_disk_bytes((work / "writable.txt").string()), "writable\n");
}

TEST_F(StrategyControllerTest, WorkspaceUploadReplaceRequiresWritableState) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/note.txt", "old\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    prime_strategy_with("stg_enabled_stopped", exe,
                        {{"work_dir", work.string()}, {"enabled", true}});
    const std::string original = read_disk_bytes(note);

    // read_only 状态矩阵：覆盖上传 → 409 strategy_read_only，内容不变。
    struct ReadOnlyCase {
        const char* target;
        const char* state;
        bool restart_pending;
    };
    const ReadOnlyCase denied[] = {
        {"stg_demo", "Starting", false},           {"stg_demo", "Running", false},
        {"stg_demo", "Stopping", false},           {"stg_demo", "Crashed", true},
        {"stg_enabled_stopped", "Stopped", false},
    };
    for (const auto& item : denied) {
        SCOPED_TRACE(std::string(item.target) + "/" + item.state);
        set_status_json(item.target, nlohmann::json{{"state", item.state},
                                                    {"restart_pending", item.restart_pending}});
        expect_code(call_upload(item.target, "note.txt", "blocked\n", "1"), drogon::k409Conflict,
                    "strategy read only", "strategy_read_only");
        EXPECT_EQ(read_disk_bytes(note), original);
    }

    // writable（Stopped && enabled=false）→ 200 replaced:true + 新 etag。
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    auto resp = call_upload("stg_demo", "note.txt", "new-disabled\n", "0");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    auto body = parse_body(resp);
    EXPECT_TRUE(body.at("ok").get<bool>());
    EXPECT_TRUE(body.at("replaced").get<bool>());
    ASSERT_TRUE(body.contains("etag"));
    EXPECT_EQ(body.at("etag").get<std::string>(), workspace_file_etag(note));
    EXPECT_EQ(read_disk_bytes(note), "new-disabled\n");

    // Crashed + restart_pending=false 也 writable（含 enabled=true 组合）→ 200。
    set_status_json("stg_demo", nlohmann::json{{"state", "Crashed"}, {"restart_pending", false}});
    resp = call_upload("stg_demo", "note.txt", "new-crashed\n", "0");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(parse_body(resp).at("replaced").get<bool>());
    EXPECT_EQ(read_disk_bytes(note), "new-crashed\n");

    set_status_json("stg_enabled_stopped",
                    nlohmann::json{{"state", "Crashed"}, {"restart_pending", false}});
    resp = call_upload("stg_enabled_stopped", "note.txt", "new-crashed-enabled\n", "0");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(parse_body(resp).at("replaced").get<bool>());
    EXPECT_EQ(read_disk_bytes(note), "new-crashed-enabled\n");
}

TEST_F(StrategyControllerTest, WorkspaceUploadProtectedTargetsRequireConfirm) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    make_workspace_file_executable(exe);
    const std::string log = make_file_with_content("work/app.log", "line\n");
    const std::string readme = make_file_with_content("work/README.md", "readme\n");
    const auto logs_dir = work / "logs";
    const std::string logs_file = make_file_with_content("work/logs/run.txt", "run\n");
    const std::string cfg = make_file_with_content("work/cfg.json", "{\"old\": true}\n");
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", work.string()},
                         {"readme_path", readme},
                         {"logs_dir", logs_dir.string()},
                         {"config_path", cfg}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    const std::string exe_original = read_disk_bytes(exe);
    const std::string log_original = read_disk_bytes(log);
    const std::string readme_original = read_disk_bytes(readme);
    const std::string logs_original = read_disk_bytes(logs_file);
    const std::string cfg_original = read_disk_bytes(cfg);

    struct ProtectedUpload {
        const char* path;
        std::string content;
        const std::string* original;
    };
    const ProtectedUpload cases[] = {
        {"stg_demo",
         std::string("\x7f"
                     "ELF\x02\x01\x00",
                     7),
         &exe_original},
        {"app.log", "line2\n", &log_original},
        {"README.md", "readme2\n", &readme_original},
        {"logs/run.txt", "run2\n", &logs_original},
        {"cfg.json", "{\"new\": 1}\n", &cfg_original},
    };
    for (const auto& item : cases) {
        SCOPED_TRACE(item.path);
        expect_code(call_upload("stg_demo", item.path, item.content), drogon::k409Conflict,
                    "confirmation required", "confirmation_required");
        expect_code(call_upload("stg_demo", item.path, item.content, "0"), drogon::k409Conflict,
                    "confirmation required", "confirmation_required");
        const std::string target = (work / item.path).string();
        EXPECT_EQ(read_disk_bytes(target), *item.original);

        auto resp = call_upload("stg_demo", item.path, item.content, "1");
        ASSERT_EQ(resp->getStatusCode(), drogon::k200OK) << item.path;
        const auto body = parse_body(resp);
        EXPECT_TRUE(body.at("ok").get<bool>());
        EXPECT_TRUE(body.at("replaced").get<bool>());
        EXPECT_EQ(read_disk_bytes(target), item.content);
        if (std::string(item.path) == "stg_demo") {
            EXPECT_FALSE(body.contains("etag"));  // 二进制入口 exe 无文本 etag。
#if !defined(_WIN32)
            const auto perms = std::filesystem::status(work / "stg_demo").permissions();
            EXPECT_NE((perms & std::filesystem::perms::owner_exec), std::filesystem::perms::none);
#endif
            EXPECT_TRUE(platform::is_executable_file(work / "stg_demo"));
        }
    }

    EXPECT_EQ(list_dir_names(work),
              (std::vector<std::string>{"README.md", "app.log", "cfg.json", "logs", "stg_demo"}));
    EXPECT_EQ(list_dir_names(logs_dir), std::vector<std::string>{"run.txt"});
    for (const auto& name : list_dir_names(work)) {
        EXPECT_FALSE(name.ends_with(".tmp")) << name;
    }
}

TEST_F(StrategyControllerTest, WorkspaceUploadConfigTargetGateValidationAndSize) {
    constexpr std::size_t kLimit = kStrategyFileReadLimit;
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string cfg = make_file_with_content("work/cfg.json", "{\"old\": true}\n");
    prime_strategy_with("stg_cfg", exe, {{"work_dir", work.string()}, {"config_path", cfg}});
    const std::string original = read_disk_bytes(cfg);
    const std::string valid_next = "{\"new\": 1}\n";

    // 可编辑态但缺 confirm → 409 confirmation_required（配置目标 require_confirm=true）。
    set_status_json("stg_cfg", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    expect_code(call_upload("stg_cfg", "cfg.json", valid_next), drogon::k409Conflict,
                "confirmation required", "confirmation_required");
    expect_code(call_upload("stg_cfg", "cfg.json", valid_next, "0"), drogon::k409Conflict,
                "confirmation required", "confirmation_required");
    EXPECT_EQ(read_disk_bytes(cfg), original);

    // 状态门禁先于 confirm：Running → strategy_running；Crashed+restart_pending → restart_pending。
    set_status_json("stg_cfg", nlohmann::json{{"state", "Running"}, {"restart_pending", false}});
    expect_code(call_upload("stg_cfg", "cfg.json", valid_next), drogon::k409Conflict,
                "strategy running", "strategy_running");
    set_status_json("stg_cfg", nlohmann::json{{"state", "Crashed"}, {"restart_pending", true}});
    expect_code(call_upload("stg_cfg", "cfg.json", valid_next, "1"), drogon::k409Conflict,
                "restart pending", "restart_pending");
    EXPECT_EQ(read_disk_bytes(cfg), original);

    // 可写态 + confirm=1：语法校验 / 1 MiB 限制 / 成功。
    set_status_json("stg_cfg", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    expect_invalid_config_syntax(call_upload("stg_cfg", "cfg.json", "{\n  \"a\": \n}", "1"), 3, 1);
    EXPECT_EQ(read_disk_bytes(cfg), original);
    const std::string over(kLimit + 1, ' ');
    expect_code(call_upload("stg_cfg", "cfg.json", over, "1"), drogon::k413RequestEntityTooLarge,
                "config too large", "config_too_large");
    EXPECT_EQ(read_disk_bytes(cfg), original);

    auto resp = call_upload("stg_cfg", "cfg.json", valid_next, "1");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    EXPECT_TRUE(body.at("ok").get<bool>());
    EXPECT_TRUE(body.at("replaced").get<bool>());
    const std::string new_etag = body.at("etag").get<std::string>();
    EXPECT_EQ(new_etag, disk_config_etag(cfg));
    EXPECT_EQ(read_disk_bytes(cfg), valid_next);

    // 新配置目标（尚不存在）：缺省 confirm 也允许（require_confirm=false），状态门禁仍生效。
    const auto new_cfg = work / "newcfg.json";
    prime_strategy_with("stg_newcfgs", exe,
                        {{"work_dir", work.string()}, {"config_path", new_cfg.string()}});
    set_status_json("stg_newcfgs",
                    nlohmann::json{{"state", "Running"}, {"restart_pending", false}});
    expect_code(call_upload("stg_newcfgs", "newcfg.json", valid_next), drogon::k409Conflict,
                "strategy running", "strategy_running");
    EXPECT_FALSE(std::filesystem::exists(new_cfg));
    set_status_json("stg_newcfgs",
                    nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    // 缺失配置目标仍过格式 / 语法校验。
    expect_invalid_config_syntax(call_upload("stg_newcfgs", "newcfg.json", "{\n  \"a\": \n}"), 3,
                                 1);
    EXPECT_FALSE(std::filesystem::exists(new_cfg));
    resp = call_upload("stg_newcfgs", "newcfg.json", valid_next);
    ASSERT_EQ(resp->getStatusCode(), drogon::k201Created);
    const auto new_body = parse_body(resp);
    EXPECT_TRUE(new_body.at("ok").get<bool>());
    EXPECT_FALSE(new_body.at("replaced").get<bool>());
    EXPECT_TRUE(new_body.contains("etag"));
    EXPECT_EQ(read_disk_bytes(new_cfg.string()), valid_next);
    EXPECT_TRUE(std::filesystem::exists(new_cfg));
}

#if !defined(_WIN32)
TEST_F(StrategyControllerTest, WorkspaceUploadFailureReturns500FileWriteFailed) {
    if (::geteuid() == 0) {
        GTEST_SKIP() << "root bypasses directory permissions";
    }
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const auto ro_dir = work / "ro";
    std::filesystem::create_directories(ro_dir);
    std::error_code perms_ec;
    std::filesystem::permissions(
        ro_dir, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec,
        std::filesystem::perm_options::replace, perms_ec);
    ASSERT_FALSE(perms_ec);
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    expect_code(call_upload("stg_demo", "ro/new.txt", "data", "1"), drogon::k500InternalServerError,
                "file write failed", "file_write_failed");
    EXPECT_TRUE(list_dir_names(ro_dir).empty());
    std::filesystem::permissions(ro_dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, perms_ec);
}
#endif

TEST_F(StrategyControllerTest, WorkspaceRenameBodyValidationReturns400) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    make_file_with_content("work/note.txt", "old\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    expect_code(
        invoke(&StrategyCtrl::rename_workspace_file, admin_req("{bad"), std::string("stg_demo")),
        drogon::k400BadRequest, "invalid json", "invalid_json");
    auto audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 1u);
    EXPECT_EQ(audits[0].action, "rename");
    EXPECT_EQ(audits[0].result, "failed");
    EXPECT_EQ(audits[0].reason, "invalid_json");
    EXPECT_EQ(audits[0].path, "");

    const std::vector<std::string> bad_bodies = {
        "[]",
        "\"text\"",
        "42",
        "null",
        nlohmann::json::object().dump(),
        nlohmann::json{{"name", "renamed.txt"}}.dump(),
        nlohmann::json{{"path", "note.txt"}}.dump(),
        nlohmann::json{{"path", 1}, {"name", "renamed.txt"}}.dump(),
        nlohmann::json{{"path", "note.txt"}, {"name", nullptr}}.dump(),
        nlohmann::json{{"path", "note.txt"}, {"name", "renamed.txt"}, {"confirm", "yes"}}.dump(),
        nlohmann::json{{"path", "note.txt"}, {"name", "renamed.txt"}, {"confirm", 1}}.dump(),
        nlohmann::json{{"path", "note.txt"}, {"name", "renamed.txt"}, {"confirm", nullptr}}.dump(),
        nlohmann::json{
            {"path", "note.txt"}, {"name", "renamed.txt"}, {"confirm", nlohmann::json::object()}}
            .dump(),
    };
    for (const auto& body : bad_bodies) {
        SCOPED_TRACE(body);
        expect_code(
            invoke(&StrategyCtrl::rename_workspace_file, admin_req(body), std::string("stg_demo")),
            drogon::k400BadRequest, "bad request", "invalid_body");
    }
    EXPECT_EQ(list_dir_names(work), (std::vector<std::string>{"note.txt", "stg_demo"}));
    audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 1u + bad_bodies.size());
    for (const auto& row : audits) {
        EXPECT_EQ(row.action, "rename");
        EXPECT_EQ(row.result, "failed");
        EXPECT_FALSE(row.size.has_value());
        EXPECT_FALSE(row.sha256.has_value());
    }
}

TEST_F(StrategyControllerTest, WorkspaceRenameInvalidPathsRootAndConflictsReturnExpectedCodes) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/note.txt", "note\n");
    make_file_with_content("work/other.txt", "other\n");
    make_file_with_content("work/subdir/child.txt", "child\n");
    make_file_with_content("work/subdir/extra.txt", "extra\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    const std::string note_original = read_disk_bytes(note);

    // path 语法非法 → 400 invalid_path。
    const std::vector<std::string> bad_paths = {
        "/abs",
        "../escape",
        "a/..",
        "a/./b",
        "a\\b",
        "a//b",
        ".",
        "C:/x",
        std::string("a\0b", 3),
        "CON",
        "aux.txt",
        "a:b",
        "trailing.",
        std::string(4097, 'a'),
    };
    for (const std::string& path : bad_paths) {
        SCOPED_TRACE(path);
        expect_code(
            call_rename("stg_demo", nlohmann::json{{"path", path}, {"name", "renamed.txt"}}),
            drogon::k400BadRequest, "invalid path", "invalid_path");
    }
    // name 单段文件名非法形态 → 400 invalid_path。
    const std::vector<std::string> bad_names = {
        "",
        "a/b",
        "a\\b",
        "/abs",
        ".",
        "..",
        "CON",
        "con",
        "NUL.txt",
        "com1",
        "LPT9.log",
        "aux.txt",
        "a:b",
        "a|b",
        "a<b",
        "a>b",
        "a?b",
        "a*b",
        "a\"b",
        "trailing.",
        "trailing ",
        std::string("a\0b", 3),
        std::string(1, '\x01'),
        std::string(4097, 'a'),
    };
    for (const std::string& name : bad_names) {
        SCOPED_TRACE(name);
        expect_code(call_rename("stg_demo", nlohmann::json{{"path", "note.txt"}, {"name", name}}),
                    drogon::k400BadRequest, "invalid path", "invalid_path");
    }
    // 形状校验先于源存在性。
    expect_code(call_rename("stg_demo", nlohmann::json{{"path", "missing.txt"}, {"name", "../x"}}),
                drogon::k400BadRequest, "invalid path", "invalid_path");
    expect_code(call_rename("stg_demo", nlohmann::json{{"path", "../x"}, {"name", "renamed.txt"}}),
                drogon::k400BadRequest, "invalid path", "invalid_path");

    // 源为根 → 403 file_forbidden（path 语法与 name 校验先于根判定）。
    expect_code(call_rename("stg_demo", nlohmann::json{{"path", ""}, {"name", "renamed.txt"}}),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
    expect_code(
        call_rename("stg_demo",
                    nlohmann::json{{"path", ""}, {"name", "renamed.txt"}, {"confirm", true}}),
        drogon::k403Forbidden, "file forbidden", "file_forbidden");
    expect_code(call_rename("stg_demo", nlohmann::json{{"path", ""}, {"name", "a/b"}}),
                drogon::k400BadRequest, "invalid path", "invalid_path");

    // 源缺失 → 404 file_not_found。
    expect_code(
        call_rename("stg_demo", nlohmann::json{{"path", "missing.txt"}, {"name", "renamed.txt"}}),
        drogon::k404NotFound, "file not found", "file_not_found");
    expect_code(
        call_rename("stg_demo", nlohmann::json{{"path", "subdir/missing.txt"}, {"name", "x.txt"}}),
        drogon::k404NotFound, "file not found", "file_not_found");

    // 目标已存在（文件 / 目录 / 同名 / 子目录内）→ 409 file_exists。
    expect_code(
        call_rename("stg_demo", nlohmann::json{{"path", "note.txt"}, {"name", "other.txt"}}),
        drogon::k409Conflict, "file exists", "file_exists");
    expect_code(call_rename("stg_demo", nlohmann::json{{"path", "note.txt"}, {"name", "note.txt"}}),
                drogon::k409Conflict, "file exists", "file_exists");
    expect_code(call_rename("stg_demo", nlohmann::json{{"path", "note.txt"}, {"name", "subdir"}}),
                drogon::k409Conflict, "file exists", "file_exists");
    expect_code(call_rename("stg_demo", nlohmann::json{{"path", "subdir"}, {"name", "other.txt"}}),
                drogon::k409Conflict, "file exists", "file_exists");
    expect_code(call_rename("stg_demo",
                            nlohmann::json{{"path", "subdir/child.txt"}, {"name", "extra.txt"}}),
                drogon::k409Conflict, "file exists", "file_exists");

    // 所有拒绝分支不动磁盘。
    EXPECT_EQ(read_disk_bytes(note), note_original);
    EXPECT_EQ(list_dir_names(work),
              (std::vector<std::string>{"note.txt", "other.txt", "stg_demo", "subdir"}));
    EXPECT_EQ(list_dir_names(work / "subdir"),
              (std::vector<std::string>{"child.txt", "extra.txt"}));
    // 失败均记 rename 审计。
    const auto audits = audit_rows("stg_demo");
    ASSERT_FALSE(audits.empty());
    for (const auto& row : audits) {
        EXPECT_EQ(row.action, "rename");
        EXPECT_EQ(row.result, "failed");
    }
}

TEST_F(StrategyControllerTest, WorkspaceRenameSymlinkAndSystemPathsReturn403) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/note.txt", "note\n");
    make_file_with_content("work/other.txt", "other\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

#if !defined(_WIN32)
    std::error_code link_ec;
    std::filesystem::create_directories(dir_ / "outside");
    std::filesystem::create_symlink(note, work / "link.txt", link_ec);
    ASSERT_FALSE(link_ec);
    std::filesystem::create_symlink(dir_ / "outside", work / "link_dir", link_ec);
    ASSERT_FALSE(link_ec);
    // 源为符号链接 → 403 file_forbidden。
    expect_code(
        call_rename("stg_demo", nlohmann::json{{"path", "link.txt"}, {"name", "renamed.txt"}}),
        drogon::k403Forbidden, "file forbidden", "file_forbidden");
    expect_code(
        call_rename("stg_demo", nlohmann::json{{"path", "link_dir"}, {"name", "renamed_dir"}}),
        drogon::k403Forbidden, "file forbidden", "file_forbidden");
    // 目标为符号链接 → 403 file_forbidden。
    expect_code(
        call_rename("stg_demo", nlohmann::json{{"path", "other.txt"}, {"name", "link.txt"}}),
        drogon::k403Forbidden, "file forbidden", "file_forbidden");
    EXPECT_TRUE(list_dir_names(dir_ / "outside").empty());
#endif

    // 系统数据目录作为源或目标 → 403 file_forbidden。
    const auto home = dztrader::paths::home();
    (void)dztrader::paths::configs();
    (void)dztrader::paths::db();
    (void)dztrader::paths::logs();
    std::filesystem::create_directories(home);
    make_file_with_content((home / "ok_home.txt").string(), "ok\n");
    prime_strategy_with("stg_home", exe, {{"work_dir", home.string()}});
    set_status_json("stg_home", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    expect_code(
        call_rename("stg_home", nlohmann::json{{"path", "configs/webui.json"}, {"name", "x.json"}}),
        drogon::k403Forbidden, "file forbidden", "file_forbidden");
    expect_code(
        call_rename("stg_home", nlohmann::json{{"path", "ok_home.txt"}, {"name", "configs"}}),
        drogon::k403Forbidden, "file forbidden", "file_forbidden");
    expect_code(call_rename("stg_home", nlohmann::json{{"path", "ok_home.txt"}, {"name", "db"}}),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
    expect_code(call_rename("stg_home", nlohmann::json{{"path", "db"}, {"name", "db2"}}),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
    prime_strategy_with("stg_sysroot", exe, {{"work_dir", dztrader::paths::logs().string()}});
    set_status_json("stg_sysroot",
                    nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    expect_code(call_rename("stg_sysroot", nlohmann::json{{"path", "x.log"}, {"name", "y.log"}}),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
    EXPECT_FALSE(std::filesystem::exists(home / "configs" / "x.json"));
    EXPECT_TRUE(std::filesystem::exists(home / "ok_home.txt"));
}

TEST_F(StrategyControllerTest, WorkspaceRenameStateMatrix) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string deny_src = make_file_with_content("work/deny_src.txt", "deny\n");
    const std::string rename_src = make_file_with_content("work/rename_src.txt", "rename\n");
    const std::string crashed_src = make_file_with_content("work/crashed_src.txt", "crashed\n");
    const std::string default_src = make_file_with_content("work/default_src.txt", "default\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    prime_strategy_with("stg_enabled_stopped", exe,
                        {{"work_dir", work.string()}, {"enabled", true}});
    prime_strategy_with("stg_default", exe, {{"work_dir", work.string()}});
    const std::string deny_original = read_disk_bytes(deny_src);

    // read_only 状态矩阵 → 409 strategy_read_only，源不动、目标不出现。
    struct ReadOnlyCase {
        const char* target;
        const char* state;
        bool restart_pending;
    };
    const ReadOnlyCase denied[] = {
        {"stg_demo", "Starting", false},           {"stg_demo", "Running", false},
        {"stg_demo", "Stopping", false},           {"stg_demo", "Crashed", true},
        {"stg_enabled_stopped", "Stopped", false},
    };
    for (const auto& item : denied) {
        SCOPED_TRACE(std::string(item.target) + "/" + item.state);
        set_status_json(item.target, nlohmann::json{{"state", item.state},
                                                    {"restart_pending", item.restart_pending}});
        expect_code(call_rename(item.target,
                                nlohmann::json{{"path", "deny_src.txt"}, {"name", "denied.txt"}}),
                    drogon::k409Conflict, "strategy read only", "strategy_read_only");
        EXPECT_EQ(read_disk_bytes(deny_src), deny_original);
        EXPECT_FALSE(std::filesystem::exists(work / "denied.txt"));
    }
    auto audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 4u);
    for (const auto& row : audits) {
        EXPECT_EQ(row.action, "rename");
        EXPECT_EQ(row.result, "failed");
        EXPECT_EQ(row.reason, "strategy_read_only");
        EXPECT_EQ(row.path, "denied.txt");
    }

    // writable（Stopped && enabled=false）→ 200。
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    auto resp = call_rename("stg_demo",
                            nlohmann::json{{"path", "rename_src.txt"}, {"name", "renamed.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"path", "renamed.txt"}}));
    EXPECT_FALSE(std::filesystem::exists(rename_src));
    EXPECT_EQ(read_disk_bytes((work / "renamed.txt").string()), "rename\n");

    // Crashed + restart_pending=false 且 enabled=true 也 writable → 200。
    set_status_json("stg_enabled_stopped",
                    nlohmann::json{{"state", "Crashed"}, {"restart_pending", false}});
    resp = call_rename("stg_enabled_stopped", nlohmann::json{{"path", "crashed_src.txt"},
                                                             {"name", "crashed_renamed.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(read_disk_bytes((work / "crashed_renamed.txt").string()), "crashed\n");

    // 缺状态条目默认 Stopped / restart_pending=false → writable。
    resp = call_rename("stg_default", nlohmann::json{{"path", "default_src.txt"},
                                                     {"name", "default_renamed.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(read_disk_bytes((work / "default_renamed.txt").string()), "default\n");
    // 成功 rename 审计（目标路径 + 目标文件 size/sha）。
    audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 5u);
    EXPECT_EQ(audits[0].action, "rename");
    EXPECT_EQ(audits[0].path, "renamed.txt");
    EXPECT_EQ(audits[0].result, "ok");
    ASSERT_TRUE(audits[0].size.has_value());
    EXPECT_EQ(*audits[0].size, 7);
    ASSERT_TRUE(audits[0].sha256.has_value());
    EXPECT_EQ(*audits[0].sha256, strategy_sha256_hex("rename\n"));
}

TEST_F(StrategyControllerTest, WorkspaceRenameFileAndDirectorySucceed) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/note.txt", "hello\n");
    make_file_with_content("work/docs/readme.md", "doc\n");
    make_file_with_content("work/nested/inner/child.txt", "child\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    // 同目录文件改名。
    auto resp =
        call_rename("stg_demo", nlohmann::json{{"path", "note.txt"}, {"name", "note2.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"path", "note2.txt"}}));
    EXPECT_FALSE(std::filesystem::exists(note));
    EXPECT_EQ(read_disk_bytes((work / "note2.txt").string()), "hello\n");

    // 内部空格文件名合法。
    resp =
        call_rename("stg_demo", nlohmann::json{{"path", "note2.txt"}, {"name", "Note Final.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"path", "Note Final.txt"}}));
    EXPECT_EQ(read_disk_bytes((work / "Note Final.txt").string()), "hello\n");

    // 子目录内文件改名（只改文件名，父目录不变）。
    resp =
        call_rename("stg_demo", nlohmann::json{{"path", "docs/readme.md"}, {"name", "readme2.md"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"path", "docs/readme2.md"}}));
    EXPECT_FALSE(std::filesystem::exists(work / "docs" / "readme.md"));
    EXPECT_EQ(read_disk_bytes((work / "docs" / "readme2.md").string()), "doc\n");

    // 目录改名（子项随迁）。
    resp = call_rename("stg_demo", nlohmann::json{{"path", "docs"}, {"name", "docs2"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"path", "docs2"}}));
    EXPECT_FALSE(std::filesystem::exists(work / "docs"));
    EXPECT_EQ(read_disk_bytes((work / "docs2" / "readme2.md").string()), "doc\n");

    // 嵌套目录改名（保持父目录）。
    resp = call_rename("stg_demo", nlohmann::json{{"path", "nested/inner"}, {"name", "inner2"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"path", "nested/inner2"}}));
    EXPECT_FALSE(std::filesystem::exists(work / "nested" / "inner"));
    EXPECT_EQ(read_disk_bytes((work / "nested" / "inner2" / "child.txt").string()), "child\n");
    EXPECT_EQ(list_dir_names(work),
              (std::vector<std::string>{"Note Final.txt", "docs2", "nested", "stg_demo"}));
    EXPECT_EQ(list_dir_names(work / "nested"), std::vector<std::string>{"inner2"});
    for (const auto& name : list_dir_names(work)) {
        EXPECT_FALSE(name.ends_with(".tmp")) << name;
    }
}

TEST_F(StrategyControllerTest, WorkspaceRenameProtectedPathsRequireConfirm) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/bin/stg_demo", "#!/bin/sh\n");
    make_file_with_content("work/stg_other", "#!/bin/sh\n");
    const std::string log = make_file_with_content("work/app.log", "line\n");
    const std::string readme = make_file_with_content("work/README.md", "readme\n");
    const std::string logs_file = make_file_with_content("work/logs/run.txt", "run\n");
    const std::string cfg = make_file_with_content("work/cfg.json", "{\"old\": true}\n");
    const std::string normal = make_file_with_content("work/normal.txt", "normal\n");
    make_file_with_content("work/plain/keep.txt", "keep\n");
    const auto missing_cfg = work / "missing_cfg.json";
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", work.string()},
                         {"readme_path", readme},
                         {"logs_dir", (work / "logs").string()},
                         {"config_path", cfg}});
    prime_strategy_with("stg_newcfg", (work / "stg_other").string(),
                        {{"work_dir", work.string()}, {"config_path", missing_cfg.string()}});
    prime_strategy_with(
        "stg_plaincfg", (work / "stg_other").string(),
        {{"work_dir", work.string()}, {"config_path", (work / "future" / "cfg.json").string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    set_status_json("stg_newcfg", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    set_status_json("stg_plaincfg",
                    nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    // 未带 confirm：受保护源 / 受保护目录 / 日志 / 登记路径 / 目标命中受保护集合 → 409。
    const std::vector<nlohmann::json> denied_bodies = {
        nlohmann::json{{"path", "bin/stg_demo"}, {"name", "stg_demo2"}},
        nlohmann::json{{"path", "bin"}, {"name", "bin2"}},
        nlohmann::json{{"path", "app.log"}, {"name", "app2.log"}},
        nlohmann::json{{"path", "README.md"}, {"name", "README2.md"}},
        nlohmann::json{{"path", "logs"}, {"name", "logs2"}},
        nlohmann::json{{"path", "logs/run.txt"}, {"name", "run2.txt"}},
        nlohmann::json{{"path", "cfg.json"}, {"name", "cfg2.json"}},
        nlohmann::json{{"path", "normal.txt"}, {"name", "x.log"}},
    };
    for (const auto& body : denied_bodies) {
        SCOPED_TRACE(body.dump());
        expect_code(call_rename("stg_demo", body), drogon::k409Conflict, "confirmation required",
                    "confirmation_required");
    }
    // 拒绝分支不改磁盘：全部源仍在、目标不出现。
    EXPECT_TRUE(std::filesystem::exists(exe));
    EXPECT_TRUE(std::filesystem::exists(log));
    EXPECT_TRUE(std::filesystem::exists(readme));
    EXPECT_TRUE(std::filesystem::exists(logs_file));
    EXPECT_TRUE(std::filesystem::exists(cfg));
    EXPECT_TRUE(std::filesystem::exists(normal));
    EXPECT_FALSE(std::filesystem::exists(work / "bin2"));
    EXPECT_FALSE(std::filesystem::exists(work / "app2.log"));
    EXPECT_FALSE(std::filesystem::exists(work / "logs2"));
    EXPECT_FALSE(std::filesystem::exists(work / "cfg2.json"));
    EXPECT_FALSE(std::filesystem::exists(work / "x.log"));

    // confirm:true 后逐一放行（目录含登记 exe / logs_dir 本身 / logs 子树 / 配置 / 日志）。
    auto confirmed_rename = [this](const std::string& id, const std::string& from,
                                   const std::string& to, const std::string& expected_path) {
        auto resp =
            call_rename(id, nlohmann::json{{"path", from}, {"name", to}, {"confirm", true}});
        EXPECT_EQ(resp->getStatusCode(), drogon::k200OK) << from << " -> " << to;
        if (resp->getStatusCode() == drogon::k200OK) {
            EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"path", expected_path}}));
        }
        return resp;
    };
    confirmed_rename("stg_demo", "app.log", "app2.log", "app2.log");
    confirmed_rename("stg_demo", "README.md", "README2.md", "README2.md");
    confirmed_rename("stg_demo", "logs/run.txt", "run2.txt", "logs/run2.txt");
    confirmed_rename("stg_demo", "cfg.json", "cfg2.json", "cfg2.json");
    confirmed_rename("stg_demo", "bin", "bin2", "bin2");
    EXPECT_TRUE(std::filesystem::exists(work / "bin2" / "stg_demo"));
    confirmed_rename("stg_demo", "logs", "logs2", "logs2");
    EXPECT_TRUE(std::filesystem::exists(work / "logs2" / "run2.txt"));
    EXPECT_FALSE(std::filesystem::exists(work / "logs"));

    // 目标属于受保护登记路径（缺失的 config_path）且无 confirm → 409；confirm 后放行。
    expect_code(call_rename("stg_newcfg",
                            nlohmann::json{{"path", "normal.txt"}, {"name", "missing_cfg.json"}}),
                drogon::k409Conflict, "confirmation required", "confirmation_required");
    EXPECT_FALSE(std::filesystem::exists(missing_cfg));
    auto resp =
        confirmed_rename("stg_newcfg", "normal.txt", "missing_cfg.json", "missing_cfg.json");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(read_disk_bytes(missing_cfg.string()), "normal\n");

    // 目标目录作为登记路径祖先：源目录本身不受保护也需 confirm。
    expect_code(call_rename("stg_plaincfg", nlohmann::json{{"path", "plain"}, {"name", "future"}}),
                drogon::k409Conflict, "confirmation required", "confirmation_required");
    EXPECT_TRUE(std::filesystem::exists(work / "plain" / "keep.txt"));
    EXPECT_FALSE(std::filesystem::exists(work / "future"));
    resp = confirmed_rename("stg_plaincfg", "plain", "future", "future");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(std::filesystem::exists(work / "future" / "keep.txt"));
    EXPECT_FALSE(std::filesystem::exists(work / "plain"));
}

#if !defined(_WIN32)
TEST_F(StrategyControllerTest, WorkspaceRenameFailureReturns500FileWriteFailed) {
    if (::geteuid() == 0) {
        GTEST_SKIP() << "root bypasses directory permissions";
    }
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/ro/note.txt", "note\n");
    const auto ro_dir = work / "ro";
    std::error_code perms_ec;
    std::filesystem::permissions(
        ro_dir, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec,
        std::filesystem::perm_options::replace, perms_ec);
    ASSERT_FALSE(perms_ec);
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    expect_code(
        call_rename("stg_demo", nlohmann::json{{"path", "ro/note.txt"}, {"name", "renamed.txt"}}),
        drogon::k500InternalServerError, "file write failed", "file_write_failed");
    EXPECT_EQ(read_disk_bytes(note), "note\n");
    EXPECT_EQ(list_dir_names(ro_dir), std::vector<std::string>{"note.txt"});
    const auto audits = audit_rows("stg_demo");
    ASSERT_FALSE(audits.empty());
    EXPECT_EQ(audits[0].action, "rename");
    EXPECT_EQ(audits[0].result, "failed");
    EXPECT_EQ(audits[0].reason, "write_failed");
    EXPECT_EQ(audits[0].path, "ro/renamed.txt");
    std::filesystem::permissions(ro_dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, perms_ec);
}
#endif

TEST_F(StrategyControllerTest, WorkspaceDeleteBodyValidationAndInvalidPaths) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/note.txt", "old\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    expect_code(
        invoke(&StrategyCtrl::delete_workspace_file, admin_req("{bad"), std::string("stg_demo")),
        drogon::k400BadRequest, "invalid json", "invalid_json");
    const std::vector<std::string> bad_bodies = {
        "[]",
        "\"text\"",
        "42",
        "null",
        nlohmann::json::object().dump(),
        nlohmann::json{{"path", 1}}.dump(),
        nlohmann::json{{"path", nullptr}}.dump(),
        nlohmann::json{{"path", "note.txt"}, {"confirm", "yes"}}.dump(),
        nlohmann::json{{"path", "note.txt"}, {"confirm", 1}}.dump(),
        nlohmann::json{{"path", "note.txt"}, {"confirm", nullptr}}.dump(),
        nlohmann::json{{"path", "note.txt"}, {"confirm", nlohmann::json::object()}}.dump(),
    };
    for (const auto& body : bad_bodies) {
        SCOPED_TRACE(body);
        expect_code(
            invoke(&StrategyCtrl::delete_workspace_file, admin_req(body), std::string("stg_demo")),
            drogon::k400BadRequest, "bad request", "invalid_body");
    }

    // 根路径（空串）→ 403 file_forbidden（无论是否带 confirm）。
    expect_code(call_delete("stg_demo", nlohmann::json{{"path", ""}}), drogon::k403Forbidden,
                "file forbidden", "file_forbidden");
    expect_code(call_delete("stg_demo", nlohmann::json{{"path", ""}, {"confirm", true}}),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");

    const std::vector<std::string> bad_paths = {
        "/abs",
        "../escape",
        "a/..",
        "a/./b",
        "a\\b",
        "a//b",
        ".",
        "C:/x",
        std::string("a\0b", 3),
        "CON",
        "aux.txt",
        "a:b",
        "trailing.",
        std::string(4097, 'a'),
    };
    for (const std::string& path : bad_paths) {
        SCOPED_TRACE(path);
        expect_code(call_delete("stg_demo", nlohmann::json{{"path", path}}), drogon::k400BadRequest,
                    "invalid path", "invalid_path");
    }
    EXPECT_EQ(read_disk_bytes(note), "old\n");
    EXPECT_EQ(list_dir_names(work), (std::vector<std::string>{"note.txt", "stg_demo"}));
}

TEST_F(StrategyControllerTest, WorkspaceDeleteMissingSymlinkAndSystemTargetsReturn404And403) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/note.txt", "note\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    expect_code(call_delete("stg_demo", nlohmann::json{{"path", "missing.txt"}}),
                drogon::k404NotFound, "file not found", "file_not_found");
    expect_code(call_delete("stg_demo", nlohmann::json{{"path", "missing/child.txt"}}),
                drogon::k404NotFound, "file not found", "file_not_found");

#if !defined(_WIN32)
    std::error_code link_ec;
    std::filesystem::create_symlink(note, work / "link.txt", link_ec);
    ASSERT_FALSE(link_ec);
    expect_code(call_delete("stg_demo", nlohmann::json{{"path", "link.txt"}}),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
    EXPECT_TRUE(std::filesystem::exists(note));
#endif

    // 系统数据目录作为目标 → 403 file_forbidden（含目录自身与子项）。
    const auto home = dztrader::paths::home();
    (void)dztrader::paths::configs();
    (void)dztrader::paths::db();
    (void)dztrader::paths::logs();
    std::filesystem::create_directories(home);
    prime_strategy_with("stg_home", exe, {{"work_dir", home.string()}});
    set_status_json("stg_home", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    for (const char* path : {"configs", "configs/webui.json", "db", "logs/app.log"}) {
        SCOPED_TRACE(path);
        expect_code(call_delete("stg_home", nlohmann::json{{"path", path}, {"confirm", true}}),
                    drogon::k403Forbidden, "file forbidden", "file_forbidden");
    }
    prime_strategy_with("stg_sysroot", exe, {{"work_dir", dztrader::paths::logs().string()}});
    set_status_json("stg_sysroot",
                    nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    expect_code(call_delete("stg_sysroot", nlohmann::json{{"path", "x.log"}, {"confirm", true}}),
                drogon::k403Forbidden, "file forbidden", "file_forbidden");
    EXPECT_TRUE(std::filesystem::exists(note));
}

TEST_F(StrategyControllerTest, WorkspaceDeleteStateMatrix) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string deny_file = make_file_with_content("work/deny.txt", "deny\n");
    const std::string writable_file = make_file_with_content("work/writable.txt", "w\n");
    const std::string crashed_file = make_file_with_content("work/crashed.txt", "c\n");
    const std::string default_file = make_file_with_content("work/default.txt", "d\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    prime_strategy_with("stg_enabled_stopped", exe,
                        {{"work_dir", work.string()}, {"enabled", true}});
    prime_strategy_with("stg_default", exe, {{"work_dir", work.string()}});

    struct ReadOnlyCase {
        const char* target;
        const char* state;
        bool restart_pending;
    };
    const ReadOnlyCase denied[] = {
        {"stg_demo", "Starting", false},           {"stg_demo", "Running", false},
        {"stg_demo", "Stopping", false},           {"stg_demo", "Crashed", true},
        {"stg_enabled_stopped", "Stopped", false},
    };
    for (const auto& item : denied) {
        SCOPED_TRACE(std::string(item.target) + "/" + item.state);
        set_status_json(item.target, nlohmann::json{{"state", item.state},
                                                    {"restart_pending", item.restart_pending}});
        expect_code(call_delete(item.target, nlohmann::json{{"path", "deny.txt"}}),
                    drogon::k409Conflict, "strategy read only", "strategy_read_only");
        EXPECT_EQ(read_disk_bytes(deny_file), "deny\n");
    }

    // writable（Stopped && enabled=false）→ 200 {"ok":true}（无其它字段）。
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    auto resp = call_delete("stg_demo", nlohmann::json{{"path", "writable.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}}));
    EXPECT_FALSE(std::filesystem::exists(writable_file));

    // Crashed + restart_pending=false 且 enabled=true 也 writable → 200。
    set_status_json("stg_enabled_stopped",
                    nlohmann::json{{"state", "Crashed"}, {"restart_pending", false}});
    resp = call_delete("stg_enabled_stopped", nlohmann::json{{"path", "crashed.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_FALSE(std::filesystem::exists(crashed_file));

    // 缺状态条目默认 Stopped / restart_pending=false → writable。
    resp = call_delete("stg_default", nlohmann::json{{"path", "default.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_FALSE(std::filesystem::exists(default_file));
    EXPECT_TRUE(std::filesystem::exists(deny_file));
}

TEST_F(StrategyControllerTest, WorkspaceDeleteFileAndDirectoryRecursiveSuccess) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string file = make_file_with_content("work/a.txt", "a\n");
    make_file_with_content("work/tree/nested/two.txt", "two\n");
    make_file_with_content("work/tree/one.txt", "one\n");
    std::filesystem::create_directories(work / "empty");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    // 常规文件删除。
    auto resp = call_delete("stg_demo", nlohmann::json{{"path", "a.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto body = parse_body(resp);
    EXPECT_EQ(body, (nlohmann::json{{"ok", true}}));
    EXPECT_EQ(body.size(), 1u);
    EXPECT_FALSE(std::filesystem::exists(file));

    // 目录递归删除（含子目录）。
    resp = call_delete("stg_demo", nlohmann::json{{"path", "tree"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}}));
    EXPECT_FALSE(std::filesystem::exists(work / "tree"));
    EXPECT_FALSE(std::filesystem::exists(work / "tree" / "nested" / "two.txt"));

#if !defined(_WIN32)
    // 递归删除不跟随内部符号链接：链接目标（根外）保持原样。
    const std::string outside = make_file_with_content("outside/keep.txt", "keep\n");
    make_file_with_content("work/tree2/inside.txt", "inside\n");
    std::error_code link_ec;
    std::filesystem::create_symlink(outside, work / "tree2" / "link_out.txt", link_ec);
    ASSERT_FALSE(link_ec);
    resp = call_delete("stg_demo", nlohmann::json{{"path", "tree2"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_FALSE(std::filesystem::exists(work / "tree2"));
    EXPECT_TRUE(std::filesystem::exists(outside));
    EXPECT_EQ(read_disk_bytes(outside), "keep\n");
#endif

    // 空目录删除。
    resp = call_delete("stg_demo", nlohmann::json{{"path", "empty"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_FALSE(std::filesystem::exists(work / "empty"));
    EXPECT_EQ(list_dir_names(work), std::vector<std::string>{"stg_demo"});
}

TEST_F(StrategyControllerTest, WorkspaceDeleteProtectedTargetsRequireConfirm) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/bin/stg_demo", "#!/bin/sh\n");
    const std::string log = make_file_with_content("work/app.log", "line\n");
    const std::string readme = make_file_with_content("work/README.md", "readme\n");
    const std::string logs_file = make_file_with_content("work/logs/run.txt", "run\n");
    const std::string cfg = make_file_with_content("work/cfg.json", "{\"old\": true}\n");
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", work.string()},
                         {"readme_path", readme},
                         {"logs_dir", (work / "logs").string()},
                         {"config_path", cfg}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    const std::vector<std::string> protected_paths = {
        "bin/stg_demo", "bin", "app.log", "README.md", "cfg.json", "logs/run.txt", "logs",
    };
    for (const auto& path : protected_paths) {
        SCOPED_TRACE(path);
        expect_code(call_delete("stg_demo", nlohmann::json{{"path", path}}), drogon::k409Conflict,
                    "confirmation required", "confirmation_required");
        expect_code(call_delete("stg_demo", nlohmann::json{{"path", path}, {"confirm", false}}),
                    drogon::k409Conflict, "confirmation required", "confirmation_required");
    }
    // 拒绝分支不删任何内容。
    for (const std::string& path : protected_paths) {
        SCOPED_TRACE(path);
        EXPECT_TRUE(std::filesystem::exists(work / path));
    }

    // confirm:true 后逐一放行。
    for (const char* path : {"app.log", "README.md", "logs/run.txt", "cfg.json", "bin", "logs"}) {
        SCOPED_TRACE(path);
        auto resp = call_delete("stg_demo", nlohmann::json{{"path", path}, {"confirm", true}});
        ASSERT_EQ(resp->getStatusCode(), drogon::k200OK) << path;
        EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}}));
        EXPECT_FALSE(std::filesystem::exists(work / path)) << path;
    }
    EXPECT_TRUE(list_dir_names(work).empty());
    EXPECT_TRUE(std::filesystem::exists(exe) == false);
    EXPECT_TRUE(std::filesystem::exists(log) == false);
    EXPECT_TRUE(std::filesystem::exists(readme) == false);
    EXPECT_TRUE(std::filesystem::exists(logs_file) == false);
    EXPECT_TRUE(std::filesystem::exists(cfg) == false);
}

#if !defined(_WIN32)
TEST_F(StrategyControllerTest, WorkspaceDeleteFailureReturns500FileWriteFailed) {
    if (::geteuid() == 0) {
        GTEST_SKIP() << "root bypasses directory permissions";
    }
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string victim = make_file_with_content("work/ro/victim.txt", "victim\n");
    const auto ro_dir = work / "ro";
    std::error_code perms_ec;
    std::filesystem::permissions(
        ro_dir, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec,
        std::filesystem::perm_options::replace, perms_ec);
    ASSERT_FALSE(perms_ec);
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    expect_code(call_delete("stg_demo", nlohmann::json{{"path", "ro/victim.txt"}}),
                drogon::k500InternalServerError, "file write failed", "file_write_failed");
    EXPECT_TRUE(std::filesystem::exists(victim));
    const auto audits = audit_rows("stg_demo");
    ASSERT_FALSE(audits.empty());
    EXPECT_EQ(audits[0].action, "delete");
    EXPECT_EQ(audits[0].result, "failed");
    EXPECT_EQ(audits[0].reason, "write_failed");
    EXPECT_TRUE(backup_rows("stg_demo").empty() || backup_rows("stg_demo")[0].state == "purged");
    std::filesystem::permissions(ro_dir, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, perms_ec);
}
#endif

TEST_F(StrategyControllerTest, WorkspaceTransfersOverSlotLimitReturn429TooManyTransfers) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    make_file_with_content("work/note.txt", "note\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}, {"restart_pending", false}});

    StrategyTransferConfig config;
    config.max_concurrent_transfers = 2;
    config.transfer_timeout = std::chrono::seconds(10);
    auto pool = std::make_shared<StrategyTransferPool>(config);
    use_transfer(config, pool, nullptr);

    WorkerBlockerGuard guard;
    occupy_transfer_slots(pool, 2, guard.blocker);
    EXPECT_EQ(pool->active_transfers(), 2u);

    // 上传（transfer 槽位已满）→ 429 too_many_transfers。
    expect_code(call_upload("stg_demo", "new.txt", "data\n"), drogon::k429TooManyRequests,
                "too many transfers", "too_many_transfers");
    // 下载同样计入 transfer 槽位 → 429。
    expect_code(invoke(&StrategyCtrl::download_workspace_file,
                       with_param(admin_req(), "path", "note.txt"), std::string("stg_demo")),
                drogon::k429TooManyRequests, "too many transfers", "too_many_transfers");
    // 背景读不受传输并发限制（仍有空闲 worker）→ 200。
    auto list_resp = invoke(&StrategyCtrl::list_workspace_files,
                            with_param(admin_req(), "path", ""), std::string("stg_demo"));
    ASSERT_EQ(list_resp->getStatusCode(), drogon::k200OK);

    // 释放槽位后上传 / 下载恢复。
    guard.blocker->release();
    ASSERT_TRUE(wait_for_transfers_zero(pool));
    auto upload_resp = call_upload("stg_demo", "new.txt", "data\n");
    ASSERT_EQ(upload_resp->getStatusCode(), drogon::k201Created);
    auto dl_resp = invoke(&StrategyCtrl::download_workspace_file,
                          with_param(admin_req(), "path", "note.txt"), std::string("stg_demo"));
    ASSERT_EQ(dl_resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(dl_resp->body(), "note\n");
    drain_pool(pool);
}

TEST_F(StrategyControllerTest, WorkspaceTransferTimeoutReturns504WithoutCodeAndReleasesLocks) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    make_file_with_content("work/note.txt", "note\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    StrategyTransferConfig config;
    config.max_concurrent_transfers = 2;
    config.transfer_timeout = std::chrono::milliseconds(120);
    auto pool = std::make_shared<StrategyTransferPool>(config);
    auto locks = std::make_shared<StrategyWritePathLocks>();
    use_transfer(config, pool, locks);

    WorkerBlockerGuard guard;
    block_all_workers(pool, guard.blocker);

    // 上传超时 → 504 {"error":"transfer timeout"}（无 code），写占用恰好释放一次。
    const auto target_norm = platform::normalize_strategy_path(work / "new.txt");
    auto upload_req = workspace_upload_request("new.txt", "data\n", "1", /*admin=*/true);
    auto resp = invoke(&StrategyCtrl::upload_workspace_file, upload_req, std::string("stg_demo"));
    expect_no_code(resp, drogon::k504GatewayTimeout, "transfer timeout");
    {
        const std::vector<std::filesystem::path> paths = {target_norm};
        ASSERT_TRUE(locks->try_acquire(paths)) << "write lock must be released on timeout";
        locks->release(paths);
    }

    // 读取（background）超时同样 504 无 code。
    auto list_resp = invoke(&StrategyCtrl::list_workspace_files,
                            with_param(admin_req(), "path", ""), std::string("stg_demo"));
    expect_no_code(list_resp, drogon::k504GatewayTimeout, "transfer timeout");

    guard.blocker->release();
    drain_pool(pool);
}

TEST_F(StrategyControllerTest, WorkspaceWriteBusyReturns409FileBusyAndConfigLock) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/note.txt", "old\n");
    const std::string victim = make_file_with_content("work/victim.txt", "victim\n");
    const std::string src = make_file_with_content("work/src.txt", "src\n");
    make_file_with_content("work/dst.txt", "dst\n");
    const std::string cfg = make_file_with_content("work/cfg.json", "{\"old\": true}\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}, {"config_path", cfg}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    auto locks = std::make_shared<StrategyWritePathLocks>();
    use_transfer(StrategyTransferConfig{}, nullptr, locks);

    auto lock_paths_for = [](const std::filesystem::path& p) {
        return std::vector<std::filesystem::path>{platform::normalize_strategy_path(p)};
    };
    auto is_unlocked = [&locks](const std::vector<std::filesystem::path>& paths) {
        auto copy = paths;
        const bool acquired = locks->try_acquire(copy);
        if (acquired) {
            locks->release(copy);
        }
        return acquired;
    };

    // 工作区保存：目标占用 → 409 file_busy；释放后可保存且成功后锁已释放。
    {
        auto paths = lock_paths_for(work / "note.txt");
        ASSERT_TRUE(locks->try_acquire(paths));
        expect_code(call_workspace_save("stg_demo", workspace_save_body("note.txt", "new\n",
                                                                        workspace_file_etag(note))),
                    drogon::k409Conflict, "file busy", "file_busy");
        EXPECT_EQ(read_disk_bytes(note), "old\n");
        locks->release(paths);
        EXPECT_TRUE(is_unlocked(paths));
        auto resp = call_workspace_save(
            "stg_demo", workspace_save_body("note.txt", "new\n", workspace_file_etag(note)));
        ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
        EXPECT_TRUE(is_unlocked(paths));
    }
    // 上传：目标占用 → 409 file_busy。
    {
        auto paths = lock_paths_for(work / "note.txt");
        ASSERT_TRUE(locks->try_acquire(paths));
        expect_code(call_upload("stg_demo", "note.txt", "up\n", "1"), drogon::k409Conflict,
                    "file busy", "file_busy");
        locks->release(paths);
        EXPECT_TRUE(is_unlocked(paths));
    }
    // create：目标占用 → 409 file_busy，不落盘。
    {
        auto paths = lock_paths_for(work / "new.txt");
        ASSERT_TRUE(locks->try_acquire(paths));
        expect_code(call_create("stg_demo", nlohmann::json{{"path", "new.txt"}, {"kind", "file"}}),
                    drogon::k409Conflict, "file busy", "file_busy");
        locks->release(paths);
        EXPECT_FALSE(std::filesystem::exists(work / "new.txt"));
    }
    // delete：目标占用 → 409 file_busy，文件保持。
    {
        auto paths = lock_paths_for(work / "victim.txt");
        ASSERT_TRUE(locks->try_acquire(paths));
        expect_code(call_delete("stg_demo", nlohmann::json{{"path", "victim.txt"}}),
                    drogon::k409Conflict, "file busy", "file_busy");
        EXPECT_TRUE(std::filesystem::exists(victim));
        locks->release(paths);
    }
    // rename：源或目标任一占用 → 409 file_busy；空出后成功且两目标锁释放。
    {
        auto from_paths = lock_paths_for(work / "src.txt");
        ASSERT_TRUE(locks->try_acquire(from_paths));
        expect_code(call_rename("stg_demo",
                                nlohmann::json{{"path", "src.txt"}, {"name", "renamed_src.txt"}}),
                    drogon::k409Conflict, "file busy", "file_busy");
        locks->release(from_paths);

        auto to_paths = lock_paths_for(work / "renamed_src.txt");
        ASSERT_TRUE(locks->try_acquire(to_paths));
        expect_code(call_rename("stg_demo",
                                nlohmann::json{{"path", "src.txt"}, {"name", "renamed_src.txt"}}),
                    drogon::k409Conflict, "file busy", "file_busy");
        EXPECT_TRUE(std::filesystem::exists(src));
        locks->release(to_paths);
        EXPECT_TRUE(is_unlocked(from_paths));
        EXPECT_TRUE(is_unlocked(to_paths));

        auto resp = call_rename("stg_demo",
                                nlohmann::json{{"path", "src.txt"}, {"name", "renamed_src.txt"}});
        ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
        EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"path", "renamed_src.txt"}}));
        EXPECT_EQ(read_disk_bytes((work / "renamed_src.txt").string()), "src\n");
        EXPECT_TRUE(is_unlocked(from_paths));
        EXPECT_TRUE(is_unlocked(to_paths));
    }
    // PUT /config：config 目标占用 → 409 file_busy。
    {
        auto paths = lock_paths_for(cfg);
        ASSERT_TRUE(locks->try_acquire(paths));
        const std::string body =
            nlohmann::json{{"content", "{\"new\": 1}\n"}, {"etag", disk_config_etag(cfg)}}.dump();
        expect_code(invoke(&StrategyCtrl::save_config, admin_req(body), std::string("stg_demo")),
                    drogon::k409Conflict, "file busy", "file_busy");
        locks->release(paths);
        EXPECT_TRUE(is_unlocked(paths));
    }
}

TEST_F(StrategyControllerTest, WorkspaceHandlersRunOnWorkerAndCallbackArrivesLater) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    make_file_with_content("work/note.txt", "note\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}, {"restart_pending", false}});

    StrategyTransferConfig config;
    config.max_concurrent_transfers = 2;
    config.transfer_timeout = std::chrono::seconds(10);
    auto pool = std::make_shared<StrategyTransferPool>(config);
    auto locks = std::make_shared<StrategyWritePathLocks>();
    use_transfer(config, pool, locks);

    // 阶段 1：worker 全阻塞时上传 handler 立即返回、回调尚未到达；释放后回调在 worker 线程。
    WorkerBlockerGuard guard1;
    block_all_workers(pool, guard1.blocker);
    auto upload_req = workspace_upload_request("new.txt", "hello\n", "1", /*admin=*/true);
    auto state =
        start_async(&StrategyCtrl::upload_workspace_file, upload_req, std::string("stg_demo"));
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        EXPECT_FALSE(state->done) << "handler must not run disk work on the IO thread";
    }
    guard1.blocker->release();
    auto resp = wait(state);
    ASSERT_NE(resp.get(), nullptr);
    ASSERT_EQ(resp->getStatusCode(), drogon::k201Created);
    EXPECT_NE(state->callback_thread, std::this_thread::get_id());
    EXPECT_EQ(read_disk_bytes((work / "new.txt").string()), "hello\n");
    {
        std::vector<std::filesystem::path> paths{
            platform::normalize_strategy_path(work / "new.txt")};
        EXPECT_TRUE(locks->try_acquire(paths));
        locks->release(paths);
    }
    drain_pool(pool);

    // 阶段 2：读取类 handler（背景任务）同样经 worker：阻塞时不回调，释放后在 worker 线程回调。
    WorkerBlockerGuard guard2;
    block_all_workers(pool, guard2.blocker);
    auto read_state =
        start_async(&StrategyCtrl::stat_workspace_file, with_param(admin_req(), "path", "note.txt"),
                    std::string("stg_demo"));
    {
        std::lock_guard<std::mutex> lock(read_state->mutex);
        EXPECT_FALSE(read_state->done);
    }
    guard2.blocker->release();
    auto read_resp = wait(read_state);
    ASSERT_NE(read_resp.get(), nullptr);
    ASSERT_EQ(read_resp->getStatusCode(), drogon::k200OK);
    EXPECT_NE(read_state->callback_thread, std::this_thread::get_id());
    drain_pool(pool);
}

// ============================================================================
// 策略文件审计 / 版本快照 / 回收站 / 恢复（契约 rest §2.14 / issue #1316）
// ============================================================================

TEST_F(StrategyControllerTest, WorkspaceSaveConfigAndUploadCreateVersionSnapshotsAndAudit) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string old_cfg = "{\"old\": true}\n";
    const std::string cfg = make_file_with_content("work/cfg.json", old_cfg);
    const std::string note = make_file_with_content("work/note.txt", "old\n");
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", work.string()}, {"config_path", "cfg.json"}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    // 1) PUT /config：before_write 产生旧版本快照，on_result 写 ok 审计。
    const auto read_cfg = read_strategy_file(std::filesystem::path(cfg), StrategyFileKind::Config);
    ASSERT_EQ(read_cfg.status, StrategyFileReadStatus::Ok);
    const std::string next = "{\"new\": 1}\n";
    auto resp = invoke(&StrategyCtrl::save_config,
                       admin_req(nlohmann::json{{"content", next}, {"etag", read_cfg.etag}}.dump()),
                       std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(read_disk_bytes(cfg), next);
    auto audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 1u);
    EXPECT_EQ(audits[0].actor, "admin");
    EXPECT_EQ(audits[0].strategy_id, "stg_demo");
    EXPECT_EQ(audits[0].action, "save");
    EXPECT_EQ(audits[0].path, "cfg.json");
    EXPECT_EQ(audits[0].result, "ok");
    EXPECT_TRUE(audits[0].reason.empty());
    ASSERT_TRUE(audits[0].size.has_value());
    EXPECT_EQ(*audits[0].size, static_cast<std::int64_t>(next.size()));
    ASSERT_TRUE(audits[0].sha256.has_value());
    EXPECT_EQ(*audits[0].sha256, strategy_sha256_hex(next));
    auto backups = backup_rows("stg_demo");
    ASSERT_EQ(backups.size(), 1u);
    EXPECT_EQ(backups[0].kind, "version");
    EXPECT_EQ(backups[0].state, "active");
    EXPECT_EQ(backups[0].original_path, "cfg.json");
    EXPECT_EQ(backups[0].actor, "admin");
    EXPECT_EQ(backups[0].action, "save");
    EXPECT_EQ(backups[0].size, static_cast<std::int64_t>(old_cfg.size()));
    EXPECT_EQ(backups[0].sha256, strategy_sha256_hex(old_cfg));
    ASSERT_TRUE(backups[0].expires_at.has_value());
    EXPECT_GT(*backups[0].expires_at, backups[0].created_at);
    EXPECT_EQ(backups[0].backup_path, "stg_demo/" + std::to_string(backups[0].id));
    EXPECT_EQ(read_disk_bytes((backup_root_ / backups[0].backup_path).string()), old_cfg);

    // 2) 工作区保存非配置：读前快照旧内容 + ok 审计（path=根相对）。
    const std::string note_old = "old\n";
    const std::string note_next = "new line\n";
    const std::string note_etag = workspace_file_etag(note);
    ASSERT_FALSE(note_etag.empty());
    resp = call_workspace_save("stg_demo", workspace_save_body("note.txt", note_next, note_etag));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 2u);
    EXPECT_EQ(audits[0].action, "save");
    EXPECT_EQ(audits[0].path, "note.txt");
    EXPECT_EQ(audits[0].result, "ok");
    EXPECT_EQ(audits[0].actor, "admin");
    ASSERT_TRUE(audits[0].size.has_value());
    EXPECT_EQ(*audits[0].size, static_cast<std::int64_t>(note_next.size()));
    ASSERT_TRUE(audits[0].sha256.has_value());
    EXPECT_EQ(*audits[0].sha256, strategy_sha256_hex(note_next));
    backups = backup_rows("stg_demo");
    ASSERT_EQ(backups.size(), 2u);
    EXPECT_EQ(backups[0].kind, "version");
    EXPECT_EQ(backups[0].original_path, "note.txt");
    EXPECT_EQ(backups[0].action, "save");
    EXPECT_EQ(backups[0].size, static_cast<std::int64_t>(note_old.size()));
    EXPECT_EQ(backups[0].sha256, strategy_sha256_hex(note_old));
    EXPECT_EQ(read_disk_bytes((backup_root_ / backups[0].backup_path).string()), note_old);

    // 3) 上传覆盖非配置：写前快照当前内容（note_next），ok 审计 action=upload。
    const std::string uploaded = "uploaded\n";
    resp = call_upload("stg_demo", "note.txt", uploaded, "0");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 3u);
    EXPECT_EQ(audits[0].action, "upload");
    EXPECT_EQ(audits[0].path, "note.txt");
    EXPECT_EQ(audits[0].result, "ok");
    ASSERT_TRUE(audits[0].size.has_value());
    EXPECT_EQ(*audits[0].size, static_cast<std::int64_t>(uploaded.size()));
    ASSERT_TRUE(audits[0].sha256.has_value());
    EXPECT_EQ(*audits[0].sha256, strategy_sha256_hex(uploaded));
    backups = backup_rows("stg_demo");
    ASSERT_EQ(backups.size(), 3u);
    EXPECT_EQ(backups[0].kind, "version");
    EXPECT_EQ(backups[0].original_path, "note.txt");
    EXPECT_EQ(backups[0].action, "upload");
    EXPECT_EQ(backups[0].size, static_cast<std::int64_t>(note_next.size()));
    EXPECT_EQ(backups[0].sha256, strategy_sha256_hex(note_next));
    EXPECT_EQ(read_disk_bytes((backup_root_ / backups[0].backup_path).string()), note_next);

    // 4) 上传新目标：不产生版本快照，仍写 ok 审计（201）。
    resp = call_upload("stg_demo", "fresh.txt", "fresh\n");
    ASSERT_EQ(resp->getStatusCode(), drogon::k201Created);
    backups = backup_rows("stg_demo");
    ASSERT_EQ(backups.size(), 3u);
    audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 4u);
    EXPECT_EQ(audits[0].action, "upload");
    EXPECT_EQ(audits[0].path, "fresh.txt");
    EXPECT_EQ(audits[0].result, "ok");
    EXPECT_EQ(read_disk_bytes((work / "fresh.txt").string()), "fresh\n");

    // 5) 工作区保存配置目标：同一配置核心钩子（action=save，path=cfg.json）。
    const std::string cfg_next = "{\"w\": 2}\n";
    const auto cfg_read = read_strategy_file(std::filesystem::path(cfg), StrategyFileKind::Config);
    ASSERT_EQ(cfg_read.status, StrategyFileReadStatus::Ok);
    resp = call_workspace_save("stg_demo",
                               workspace_save_body_confirmed("cfg.json", cfg_next, cfg_read.etag));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    backups = backup_rows("stg_demo");
    ASSERT_EQ(backups.size(), 4u);
    EXPECT_EQ(backups[0].kind, "version");
    EXPECT_EQ(backups[0].original_path, "cfg.json");
    EXPECT_EQ(backups[0].action, "save");
    EXPECT_EQ(backups[0].sha256, strategy_sha256_hex(next));
    audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 5u);
    EXPECT_EQ(audits[0].action, "save");
    EXPECT_EQ(audits[0].path, "cfg.json");
    EXPECT_EQ(audits[0].result, "ok");
    ASSERT_TRUE(audits[0].sha256.has_value());
    EXPECT_EQ(*audits[0].sha256, strategy_sha256_hex(cfg_next));
}

TEST_F(StrategyControllerTest, WorkspaceSaveFailuresRecordFailedAudit) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/note.txt", "old\n");
    const std::string log = make_file_with_content("work/app.log", "line\n");
    const std::string cfg = make_file_with_content("work/cfg.json", "{\"old\": true}\n");
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", work.string()}, {"config_path", "cfg.json"}});
    const std::string etag = workspace_file_etag(note);
    ASSERT_FALSE(etag.empty());

    // 只读态保存 → 409 strategy_read_only + failed 审计。
    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}, {"restart_pending", false}});
    expect_code(call_workspace_save("stg_demo", workspace_save_body("note.txt", "new\n", etag)),
                drogon::k409Conflict, "strategy read only", "strategy_read_only");
    auto audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 1u);
    EXPECT_EQ(audits[0].result, "failed");
    EXPECT_EQ(audits[0].reason, "strategy_read_only");
    EXPECT_EQ(audits[0].action, "save");
    EXPECT_EQ(audits[0].path, "note.txt");
    EXPECT_EQ(audits[0].actor, "admin");
    EXPECT_FALSE(audits[0].size.has_value());
    EXPECT_FALSE(audits[0].sha256.has_value());
    EXPECT_EQ(read_disk_bytes(note), "old\n");

    // 配置目标只读态被配置核心拒绝 → failed 审计 reason=strategy_running。
    const auto cfg_read = read_strategy_file(std::filesystem::path(cfg), StrategyFileKind::Config);
    ASSERT_EQ(cfg_read.status, StrategyFileReadStatus::Ok);
    expect_code(call_workspace_save("stg_demo", workspace_save_body_confirmed(
                                                    "cfg.json", "{\"n\": 1}\n", cfg_read.etag)),
                drogon::k409Conflict, "strategy running", "strategy_running");
    audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 2u);
    EXPECT_EQ(audits[0].result, "failed");
    EXPECT_EQ(audits[0].reason, "strategy_running");
    EXPECT_EQ(audits[0].path, "cfg.json");

    // 可写态：受保护日志缺 confirm → failed confirmation_required。
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    const std::string log_etag = workspace_file_etag(log);
    expect_code(call_workspace_save("stg_demo", workspace_save_body("app.log", "next\n", log_etag)),
                drogon::k409Conflict, "confirmation required", "confirmation_required");
    // etag 冲突 → failed etag_mismatch。
    expect_code(call_workspace_save("stg_demo", workspace_save_body("note.txt", "new\n", "stale")),
                drogon::k409Conflict, "etag mismatch", "etag_mismatch");
    // 写失败 → failed write_failed（原子写临时文件被目录占住）。
    make_file_with_content("work/note.txt.tmp/keep.txt", "keep");
    expect_code(call_workspace_save("stg_demo", workspace_save_body("note.txt", "new\n", etag)),
                drogon::k500InternalServerError, "file write failed", "file_write_failed");
    audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 5u);
    EXPECT_EQ(audits[0].result, "failed");
    EXPECT_EQ(audits[0].reason, "write_failed");
    EXPECT_EQ(audits[0].action, "save");
    EXPECT_EQ(audits[0].path, "note.txt");
    EXPECT_EQ(audits[1].reason, "etag_mismatch");
    EXPECT_EQ(audits[2].reason, "confirmation_required");
    EXPECT_EQ(audits[2].path, "app.log");
    EXPECT_EQ(read_disk_bytes(note), "old\n");
    // 写失败不产生版本快照（快照在写前；写失败前已产生？断言仅 0 个 version 行）
    // 注意：保存的版本快照在 write 前创建，因此这里恰好有 1 个 version 行仍为 active。
    EXPECT_EQ(backup_rows("stg_demo").size(), 1u);

    // 上传失败：只读态覆盖 → failed strategy_read_only（action=upload）。
    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}, {"restart_pending", false}});
    expect_code(call_upload("stg_demo", "note.txt", "blocked\n", "0"), drogon::k409Conflict,
                "strategy read only", "strategy_read_only");
    audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 6u);
    EXPECT_EQ(audits[0].action, "upload");
    EXPECT_EQ(audits[0].path, "note.txt");
    EXPECT_EQ(audits[0].result, "failed");
    EXPECT_EQ(audits[0].reason, "strategy_read_only");
    EXPECT_EQ(read_disk_bytes(note), "old\n");

    // 上传受保护目标缺 confirm → failed confirmation_required。
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    expect_code(call_upload("stg_demo", "app.log", "next\n", "0"), drogon::k409Conflict,
                "confirmation required", "confirmation_required");
    audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 7u);
    EXPECT_EQ(audits[0].action, "upload");
    EXPECT_EQ(audits[0].path, "app.log");
    EXPECT_EQ(audits[0].reason, "confirmation_required");
    EXPECT_EQ(read_disk_bytes(log), "line\n");
}

TEST_F(StrategyControllerTest, WorkspaceDeleteMovesToTrashAndRecordsAudit) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string file_a = make_file_with_content("work/a.txt", "a\n");
    make_file_with_content("work/tree/one.txt", "one\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    auto resp = call_delete("stg_demo", nlohmann::json{{"path", "a.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}}));
    EXPECT_FALSE(std::filesystem::exists(file_a));
    auto backups = backup_rows("stg_demo");
    ASSERT_EQ(backups.size(), 1u);
    EXPECT_EQ(backups[0].kind, "trash");
    EXPECT_EQ(backups[0].state, "active");
    EXPECT_EQ(backups[0].original_path, "a.txt");
    EXPECT_EQ(backups[0].actor, "admin");
    EXPECT_EQ(backups[0].action, "delete");
    EXPECT_EQ(backups[0].size, 2);
    EXPECT_EQ(backups[0].sha256, strategy_sha256_hex("a\n"));
    ASSERT_TRUE(backups[0].expires_at.has_value());
    EXPECT_EQ(read_disk_bytes((backup_root_ / backups[0].backup_path).string()), "a\n");
    auto audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 1u);
    EXPECT_EQ(audits[0].action, "delete");
    EXPECT_EQ(audits[0].result, "ok");
    EXPECT_EQ(audits[0].path, "a.txt");
    EXPECT_EQ(audits[0].actor, "admin");
    ASSERT_TRUE(audits[0].size.has_value());
    EXPECT_EQ(*audits[0].size, 2);
    ASSERT_TRUE(audits[0].sha256.has_value());
    EXPECT_EQ(*audits[0].sha256, strategy_sha256_hex("a\n"));

    // 目录递归删除同样进回收站，响应仍严格单字段 {"ok":true}。
    resp = call_delete("stg_demo", nlohmann::json{{"path", "tree"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto tree_body = parse_body(resp);
    EXPECT_EQ(tree_body, (nlohmann::json{{"ok", true}}));
    EXPECT_EQ(tree_body.size(), 1u);
    EXPECT_FALSE(std::filesystem::exists(work / "tree"));
    backups = backup_rows("stg_demo");
    ASSERT_EQ(backups.size(), 2u);
    EXPECT_EQ(backups[0].kind, "trash");
    EXPECT_EQ(backups[0].state, "active");
    EXPECT_EQ(backups[0].original_path, "tree");
    EXPECT_EQ(backups[0].action, "delete");
    EXPECT_EQ(backups[0].size, 4);
    EXPECT_FALSE(backups[0].sha256.empty());
    EXPECT_EQ(read_disk_bytes((backup_root_ / backups[0].backup_path / "one.txt").string()),
              "one\n");
    audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 2u);
    EXPECT_EQ(audits[0].action, "delete");
    EXPECT_EQ(audits[0].path, "tree");
    EXPECT_EQ(audits[0].result, "ok");
    ASSERT_TRUE(audits[0].sha256.has_value());
    EXPECT_EQ(*audits[0].sha256, backups[0].sha256);
}

TEST_F(StrategyControllerTest, WorkspaceTrashListsRowsNewestFirstWithFields) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string file_a = make_file_with_content("work/a.txt", "old\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    ASSERT_FALSE(workspace_file_etag(file_a).empty());

    // 先保存（产生 version 行），再删除（产生 trash 行）。
    const std::string saved_next = "new\n";
    auto resp = call_workspace_save(
        "stg_demo", workspace_save_body("a.txt", saved_next, workspace_file_etag(file_a)));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    resp = call_delete("stg_demo", nlohmann::json{{"path", "a.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);

    resp = call_trash("stg_demo");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    auto body = parse_body(resp);
    ASSERT_TRUE(body.contains("items"));
    const auto items = body.at("items");
    ASSERT_EQ(items.size(), 2u);
    const auto& newest = items[0];
    const auto& older = items[1];
    EXPECT_GT(newest.at("id").get<std::int64_t>(), older.at("id").get<std::int64_t>());
    EXPECT_EQ(newest.at("kind").get<std::string>(), "trash");
    EXPECT_EQ(newest.at("original_path").get<std::string>(), "a.txt");
    EXPECT_EQ(newest.at("size").get<std::int64_t>(), static_cast<std::int64_t>(saved_next.size()));
    EXPECT_EQ(newest.at("sha256").get<std::string>(), strategy_sha256_hex(saved_next));
    EXPECT_EQ(newest.at("actor").get<std::string>(), "admin");
    EXPECT_EQ(newest.at("action").get<std::string>(), "delete");
    EXPECT_FALSE(newest.contains("reason"));
    EXPECT_GT(newest.at("created_at").get<std::int64_t>(), 0);
    ASSERT_TRUE(newest.contains("expires_at"));
    EXPECT_GT(newest.at("expires_at").get<std::int64_t>(),
              newest.at("created_at").get<std::int64_t>());
    EXPECT_EQ(newest.at("state").get<std::string>(), "active");

    EXPECT_EQ(older.at("kind").get<std::string>(), "version");
    EXPECT_EQ(older.at("original_path").get<std::string>(), "a.txt");
    EXPECT_EQ(older.at("size").get<std::int64_t>(), 4);
    EXPECT_EQ(older.at("sha256").get<std::string>(), strategy_sha256_hex("old\n"));
    EXPECT_EQ(older.at("actor").get<std::string>(), "admin");
    EXPECT_EQ(older.at("action").get<std::string>(), "save");
    EXPECT_FALSE(older.contains("reason"));
    EXPECT_EQ(older.at("state").get<std::string>(), "active");
}

TEST_F(StrategyControllerTest, WorkspaceRestoreRestoresContentMarksStateAndAudits) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string old_content = "old\n";
    const std::string saved_next = "new line\n";
    const std::string note = make_file_with_content("work/a.txt", old_content);
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    auto resp = call_workspace_save(
        "stg_demo", workspace_save_body("a.txt", saved_next, workspace_file_etag(note)));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    resp = call_delete("stg_demo", nlohmann::json{{"path", "a.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    auto backups = backup_rows("stg_demo");
    ASSERT_EQ(backups.size(), 2u);
    const std::int64_t trash_id = backups[0].id;
    const std::int64_t version_id = backups[1].id;

    // 恢复版本快照到原路径：内容还原、state=restored、备份内容删除、审计 restore ok。
    resp = call_restore("stg_demo", nlohmann::json{{"backup_id", version_id}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    auto body = parse_body(resp);
    EXPECT_EQ(body, (nlohmann::json{{"ok", true}, {"path", "a.txt"}}));
    EXPECT_EQ(read_disk_bytes(note), old_content);
    auto restored_row = repo_->get_strategy_file_backup(version_id);
    ASSERT_TRUE(restored_row.has_value());
    EXPECT_EQ(restored_row->state, "restored");
    ASSERT_TRUE(restored_row->restored_at.has_value());
    EXPECT_GT(*restored_row->restored_at, 0);
    EXPECT_FALSE(std::filesystem::exists(backup_root_ / restored_row->backup_path));
    auto audits = audit_rows("stg_demo");
    ASSERT_FALSE(audits.empty());
    EXPECT_EQ(audits[0].action, "restore");
    EXPECT_EQ(audits[0].result, "ok");
    EXPECT_EQ(audits[0].path, "a.txt");
    EXPECT_EQ(audits[0].actor, "admin");
    ASSERT_TRUE(audits[0].size.has_value());
    EXPECT_EQ(*audits[0].size, static_cast<std::int64_t>(old_content.size()));
    ASSERT_TRUE(audits[0].sha256.has_value());
    EXPECT_EQ(*audits[0].sha256, strategy_sha256_hex(old_content));

    // 回收站备份恢复到显式 target：内容还原到新路径。
    resp =
        call_restore("stg_demo", nlohmann::json{{"backup_id", trash_id}, {"target", "moved.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    body = parse_body(resp);
    EXPECT_EQ(body, (nlohmann::json{{"ok", true}, {"path", "moved.txt"}}));
    EXPECT_EQ(read_disk_bytes((work / "moved.txt").string()), saved_next);
    const auto trash_row = repo_->get_strategy_file_backup(trash_id);
    ASSERT_TRUE(trash_row.has_value());
    EXPECT_EQ(trash_row->state, "restored");
    EXPECT_FALSE(std::filesystem::exists(backup_root_ / trash_row->backup_path));
    audits = audit_rows("stg_demo");
    EXPECT_EQ(audits[0].action, "restore");
    EXPECT_EQ(audits[0].path, "moved.txt");
    EXPECT_EQ(audits[0].result, "ok");

    // 已恢复（非 active）的备份再次恢复到另一目标 → 404 + failed backup_not_active。
    resp = call_restore("stg_demo",
                        nlohmann::json{{"backup_id", version_id}, {"target", "other.txt"}});
    expect_code(resp, drogon::k404NotFound, "file not found", "file_not_found");
    audits = audit_rows("stg_demo");
    EXPECT_EQ(audits[0].action, "restore");
    EXPECT_EQ(audits[0].result, "failed");
    EXPECT_EQ(audits[0].reason, "backup_not_active");
    EXPECT_EQ(audits[0].path, "other.txt");
    EXPECT_FALSE(std::filesystem::exists(work / "other.txt"));
}

TEST_F(StrategyControllerTest, WorkspaceRestoreRejectsExistingTargetInvalidTargetAndReadOnly) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/a.txt", "old\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    auto resp = call_workspace_save(
        "stg_demo", workspace_save_body("a.txt", "new\n", workspace_file_etag(note)));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    resp = call_delete("stg_demo", nlohmann::json{{"path", "a.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    auto backups = backup_rows("stg_demo");
    ASSERT_EQ(backups.size(), 2u);
    const std::int64_t trash_id = backups[0].id;
    const std::int64_t version_id = backups[1].id;

    // 目标已存在 → 409 file_exists（不覆盖现有内容；默认 target=original_path）。
    make_file_with_content("work/a.txt", "blocker\n");
    resp = call_restore("stg_demo", nlohmann::json{{"backup_id", version_id}});
    expect_code(resp, drogon::k409Conflict, "file exists", "file_exists");
    EXPECT_EQ(read_disk_bytes(note), "blocker\n");
    auto audits = audit_rows("stg_demo");
    EXPECT_EQ(audits[0].action, "restore");
    EXPECT_EQ(audits[0].result, "failed");
    EXPECT_EQ(audits[0].reason, "file_exists");
    EXPECT_EQ(audits[0].path, "a.txt");

    make_file_with_content("work/target.txt", "blocker\n");
    resp =
        call_restore("stg_demo", nlohmann::json{{"backup_id", trash_id}, {"target", "target.txt"}});
    expect_code(resp, drogon::k409Conflict, "file exists", "file_exists");
    EXPECT_EQ(read_disk_bytes((work / "target.txt").string()), "blocker\n");
    audits = audit_rows("stg_demo");
    EXPECT_EQ(audits[0].reason, "file_exists");
    EXPECT_EQ(audits[0].path, "target.txt");

    // 非法 target（越界 / 显式空串 / 含 .. 段）→ 400 invalid_path。
    for (const char* bad : {"../escape.txt", "", "a/../b.txt", "abs/../x"}) {
        SCOPED_TRACE(bad);
        resp = call_restore("stg_demo", nlohmann::json{{"backup_id", version_id}, {"target", bad}});
        expect_code(resp, drogon::k400BadRequest, "invalid path", "invalid_path");
        audits = audit_rows("stg_demo");
        EXPECT_EQ(audits[0].action, "restore");
        EXPECT_EQ(audits[0].result, "failed");
        EXPECT_EQ(audits[0].reason, "invalid_path");
    }

    // 只读态 → 409 strategy_read_only。
    set_status_json("stg_demo", nlohmann::json{{"state", "Running"}, {"restart_pending", false}});
    resp = call_restore("stg_demo",
                        nlohmann::json{{"backup_id", version_id}, {"target", "fresh.txt"}});
    expect_code(resp, drogon::k409Conflict, "strategy read only", "strategy_read_only");
    audits = audit_rows("stg_demo");
    EXPECT_EQ(audits[0].reason, "strategy_read_only");
    EXPECT_EQ(audits[0].path, "fresh.txt");
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    // backup 不存在 → 404 file_not_found + failed 审计（审计写入先于响应）。
    resp = call_restore("stg_demo", nlohmann::json{{"backup_id", 999999}});
    expect_code(resp, drogon::k404NotFound, "file not found", "file_not_found");
    audits = audit_rows("stg_demo");
    EXPECT_EQ(audits[0].action, "restore");
    EXPECT_EQ(audits[0].result, "failed");
    EXPECT_EQ(audits[0].reason, "file_not_found");
    EXPECT_EQ(audits[0].path, "");

    // body 校验：非整数 backup_id / 0 / target 非字符串 / 非对象 / 非法 JSON → 400。
    expect_code(call_restore("stg_demo", nlohmann::json{{"backup_id", "1"}}),
                drogon::k400BadRequest, "bad request", "invalid_body");
    expect_code(call_restore("stg_demo", nlohmann::json{{"backup_id", 0}}), drogon::k400BadRequest,
                "bad request", "invalid_body");
    expect_code(call_restore("stg_demo", nlohmann::json{{"backup_id", -3}}), drogon::k400BadRequest,
                "bad request", "invalid_body");
    expect_code(
        call_restore("stg_demo", nlohmann::json{{"backup_id", version_id}, {"target", 123}}),
        drogon::k400BadRequest, "bad request", "invalid_body");
    expect_code(call_restore("stg_demo", nlohmann::json::array()), drogon::k400BadRequest,
                "bad request", "invalid_body");
    expect_code(invoke(&StrategyCtrl::restore_workspace_file, admin_req("not json"),
                       std::string("stg_demo")),
                drogon::k400BadRequest, "invalid json", "invalid_json");
    // 缺 backup_id → 400 invalid_body。
    expect_code(call_restore("stg_demo", nlohmann::json{{"target", "x.txt"}}),
                drogon::k400BadRequest, "bad request", "invalid_body");
}

TEST_F(StrategyControllerTest, WorkspaceRestoreConfigGateCorruptBackupAndMissingBackup) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string old_cfg = "{\"old\": true}\n";
    const std::string cfg = make_file_with_content("work/cfg.json", old_cfg);
    const std::string victim = make_file_with_content("work/victim.txt", "victim\n");
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", work.string()}, {"config_path", "cfg.json"}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    auto resp = call_delete("stg_demo", nlohmann::json{{"path", "cfg.json"}, {"confirm", true}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    resp = call_delete("stg_demo", nlohmann::json{{"path", "victim.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    auto backups = backup_rows("stg_demo");
    ASSERT_EQ(backups.size(), 2u);
    const std::int64_t victim_backup_id = backups[0].id;
    const std::int64_t cfg_backup_id = backups[1].id;

    // 配置目标状态门：Stopped + restart_pending=true（writable）→ 409 restart_pending。
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", true}});
    resp = call_restore("stg_demo", nlohmann::json{{"backup_id", cfg_backup_id}});
    expect_code(resp, drogon::k409Conflict, "restart pending", "restart_pending");
    EXPECT_FALSE(std::filesystem::exists(cfg));
    auto audits = audit_rows("stg_demo");
    EXPECT_EQ(audits[0].action, "restore");
    EXPECT_EQ(audits[0].result, "failed");
    EXPECT_EQ(audits[0].reason, "restart_pending");
    EXPECT_EQ(audits[0].path, "cfg.json");

    // 备份内容被篡改（大小 / sha256 与元数据不符）→ 500 file_write_failed + backup_corrupt。
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    const auto victim_row = repo_->get_strategy_file_backup(victim_backup_id);
    ASSERT_TRUE(victim_row.has_value());
    const auto victim_backup_path = backup_root_ / victim_row->backup_path;
    {
        std::ofstream ofs(victim_backup_path, std::ios::binary | std::ios::trunc);
        ofs << "tampered\n";
        ofs.close();
    }
    resp = call_restore("stg_demo", nlohmann::json{{"backup_id", victim_backup_id}});
    expect_code(resp, drogon::k500InternalServerError, "file write failed", "file_write_failed");
    EXPECT_FALSE(std::filesystem::exists(victim));
    audits = audit_rows("stg_demo");
    EXPECT_EQ(audits[0].action, "restore");
    EXPECT_EQ(audits[0].result, "failed");
    EXPECT_EQ(audits[0].reason, "backup_corrupt");
    EXPECT_EQ(audits[0].path, "victim.txt");

    // 状态门解除后配置目标可恢复：内容还原 + 200 {"ok":true,"path":"cfg.json"}。
    resp = call_restore("stg_demo", nlohmann::json{{"backup_id", cfg_backup_id}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"path", "cfg.json"}}));
    EXPECT_EQ(read_disk_bytes(cfg), old_cfg);
}

TEST_F(StrategyControllerTest, WorkspaceRestoreRejectsBackupOfOtherStrategy) {
    const auto work_a = dir_ / "work_a";
    const auto work_b = dir_ / "work_b";
    const std::string exe_a = make_file_with_content("work_a/stg_a", "#!/bin/sh\n");
    const std::string exe_b = make_file_with_content("work_b/stg_b", "#!/bin/sh\n");
    make_file_with_content("work_a/secret.txt", "alpha-secret\n");
    prime_strategy_with("stg_a", exe_a, {{"work_dir", work_a.string()}});
    prime_strategy_with("stg_b", exe_b, {{"work_dir", work_b.string()}});
    set_status_json("stg_a", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    set_status_json("stg_b", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    auto resp = call_delete("stg_a", nlohmann::json{{"path", "secret.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    const auto backups = backup_rows("stg_a");
    ASSERT_EQ(backups.size(), 1u);
    const std::int64_t other_id = backups[0].id;

    // 以 stg_b 名义恢复 stg_a 的备份 → 404 file_not_found；不落盘、不改他人备份状态。
    resp = call_restore("stg_b", nlohmann::json{{"backup_id", other_id}, {"target", "stolen.txt"}});
    expect_code(resp, drogon::k404NotFound, "file not found", "file_not_found");
    EXPECT_FALSE(std::filesystem::exists(work_b / "stolen.txt"));
    const auto still = repo_->get_strategy_file_backup(other_id);
    ASSERT_TRUE(still.has_value());
    EXPECT_EQ(still->state, "active");
    const auto audits_b = audit_rows("stg_b");
    ASSERT_FALSE(audits_b.empty());
    EXPECT_EQ(audits_b[0].action, "restore");
    EXPECT_EQ(audits_b[0].result, "failed");
    EXPECT_EQ(audits_b[0].reason, "file_not_found");
    EXPECT_EQ(audit_rows("stg_a").size(), 1u);
}

TEST_F(StrategyControllerTest, WorkspaceAuditQueryPaginationAndValidation) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    auto resp = call_create("stg_demo", nlohmann::json{{"path", "f1.txt"}, {"kind", "file"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k201Created);
    resp = call_create("stg_demo", nlohmann::json{{"path", "f2.txt"}, {"kind", "file"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k201Created);
    resp = call_create("stg_demo", nlohmann::json{{"path", "dir1"}, {"kind", "directory"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k201Created);

    // 默认查询：id 倒序；next_cursor=null；size/sha256 字段恒在。
    resp = call_audit("stg_demo");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    auto body = parse_body(resp);
    ASSERT_TRUE(body.contains("items"));
    ASSERT_TRUE(body.contains("next_cursor"));
    EXPECT_TRUE(body.at("next_cursor").is_null());
    auto items = body.at("items");
    ASSERT_EQ(items.size(), 3u);
    const std::int64_t id_dir = items[0].at("id").get<std::int64_t>();
    const std::int64_t id_f2 = items[1].at("id").get<std::int64_t>();
    const std::int64_t id_f1 = items[2].at("id").get<std::int64_t>();
    EXPECT_GT(id_dir, id_f2);
    EXPECT_GT(id_f2, id_f1);
    EXPECT_EQ(items[0].at("actor").get<std::string>(), "admin");
    EXPECT_EQ(items[0].at("action").get<std::string>(), "create");
    EXPECT_EQ(items[0].at("path").get<std::string>(), "dir1");
    EXPECT_EQ(items[0].at("result").get<std::string>(), "ok");
    EXPECT_GT(items[0].at("ts").get<std::int64_t>(), 0);
    EXPECT_FALSE(items[0].contains("reason"));
    EXPECT_EQ(items[0].at("size").get<std::int64_t>(), 0);
    EXPECT_TRUE(items[0].at("sha256").is_null());
    EXPECT_EQ(items[1].at("path").get<std::string>(), "f2.txt");
    EXPECT_TRUE(items[1].at("sha256").is_string());
    EXPECT_EQ(items[1].at("sha256").get<std::string>(), strategy_sha256_hex(""));
    EXPECT_EQ(items[2].at("path").get<std::string>(), "f1.txt");

    // limit=2 分页：next_cursor = 本页最后一条 id 字符串；下一页不重复、保持倒序。
    resp = call_audit("stg_demo", "", "2");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    body = parse_body(resp);
    items = body.at("items");
    ASSERT_EQ(items.size(), 2u);
    ASSERT_TRUE(body.at("next_cursor").is_string());
    const std::string cursor = body.at("next_cursor").get<std::string>();
    EXPECT_EQ(cursor, std::to_string(items[1].at("id").get<std::int64_t>()));
    resp = call_audit("stg_demo", cursor, "2");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    body = parse_body(resp);
    items = body.at("items");
    ASSERT_EQ(items.size(), 1u);
    EXPECT_TRUE(body.at("next_cursor").is_null());
    EXPECT_EQ(items[0].at("id").get<std::int64_t>(), id_f1);

    // before_id / limit 参数非法 → 400 invalid_body。
    for (const char* bad : {"abc", "0", "-1", "1.5", "99999999999999999999999999"}) {
        SCOPED_TRACE(std::string("before_id=") + bad);
        expect_code(call_audit("stg_demo", bad, ""), drogon::k400BadRequest, "bad request",
                    "invalid_body");
    }
    for (const char* bad : {"abc", "0", "-5", "501", "99999999999999999999999999"}) {
        SCOPED_TRACE(std::string("limit=") + bad);
        expect_code(call_audit("stg_demo", "", bad), drogon::k400BadRequest, "bad request",
                    "invalid_body");
    }
    // 显式空串参数同样 400（缺省与存在但有值区分）。
    expect_code(invoke(&StrategyCtrl::list_workspace_audit,
                       with_param(admin_req(), "before_id", ""), std::string("stg_demo")),
                drogon::k400BadRequest, "bad request", "invalid_body");
    expect_code(invoke(&StrategyCtrl::list_workspace_audit, with_param(admin_req(), "limit", ""),
                       std::string("stg_demo")),
                drogon::k400BadRequest, "bad request", "invalid_body");

    // 边界：limit=500 合法；before_id 指向最旧 id（id < 该值无行）→ 空 items + null 游标；
    // before_id 大于所有 id 时返回全部更早行（条件恒为 id < before_id）。
    resp = call_audit("stg_demo", "", "500");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    resp = call_audit("stg_demo", std::to_string(id_f1), "");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    body = parse_body(resp);
    EXPECT_TRUE(body.at("items").empty());
    EXPECT_TRUE(body.at("next_cursor").is_null());
    resp = call_audit("stg_demo", "99999", "");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    body = parse_body(resp);
    EXPECT_EQ(body.at("items").size(), 3u);
    EXPECT_TRUE(body.at("next_cursor").is_null());
}

TEST_F(StrategyControllerTest, WorkspaceNewEndpointsAdminOnlyReturn403) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    expect_code(call_trash("stg_demo", /*admin=*/false), drogon::k403Forbidden, "admin required",
                "admin_required");
    expect_code(call_restore("stg_demo", nlohmann::json{{"backup_id", 1}}, /*admin=*/false),
                drogon::k403Forbidden, "admin required", "admin_required");
    expect_code(call_audit("stg_demo", "", "", /*admin=*/false), drogon::k403Forbidden,
                "admin required", "admin_required");
    // 非 admin 且策略不存在：403 先于目标解析。
    expect_code(call_trash("missing_strategy", /*admin=*/false), drogon::k403Forbidden,
                "admin required", "admin_required");
    expect_code(call_restore("missing_strategy", nlohmann::json{{"backup_id", 1}}, /*admin=*/false),
                drogon::k403Forbidden, "admin required", "admin_required");
    expect_code(call_audit("missing_strategy", "", "", /*admin=*/false), drogon::k403Forbidden,
                "admin required", "admin_required");
    // 预检失败不记审计。
    EXPECT_TRUE(audit_rows("stg_demo").empty());

    // admin 且策略不存在 → 404 strategy_not_found。
    expect_code(call_trash("missing_strategy"), drogon::k404NotFound, "strategy not found",
                "strategy_not_found");
    expect_code(call_restore("missing_strategy", nlohmann::json{{"backup_id", 1}}),
                drogon::k404NotFound, "strategy not found", "strategy_not_found");
    expect_code(call_audit("missing_strategy"), drogon::k404NotFound, "strategy not found",
                "strategy_not_found");
}

// #1380：路由表 / 方法表回归——`/files/rename` 注册、`/files/move` 不存在（无兼容层）。
TEST_F(StrategyControllerTest, WorkspaceRoutesExposeRenameAndNotMove) {
    StrategyCtrl::initPathRouting();
    bool has_rename = false;
    bool has_move = false;
    for (const auto& [path, method, description] : drogon::app().getHandlersInfo()) {
        if (method != drogon::Post) {
            continue;
        }
        if (path == "/api/strategies/{1}/files/rename") {
            has_rename = true;
            EXPECT_NE(description.find("rename_workspace_file"), std::string::npos) << description;
        }
        if (path == "/api/strategies/{1}/files/move") {
            has_move = true;
        }
    }
    EXPECT_TRUE(has_rename);
    EXPECT_FALSE(has_move);
}

TEST_F(StrategyControllerTest, WorkspaceCreateRenameAndDownloadRecordAudits) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string cfg_content = "{\"k\": 1}\n";
    make_file_with_content("work/cfg.json", cfg_content);
    make_file_with_content("work/logs/app.log", "line\n");
    prime_strategy_with("stg_demo", exe,
                        {{"work_dir", work.string()},
                         {"config_path", "cfg.json"},
                         {"logs_dir", (work / "logs").string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    auto resp = call_create("stg_demo", nlohmann::json{{"path", "a.txt"}, {"kind", "file"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k201Created);
    resp = call_create("stg_demo", nlohmann::json{{"path", "folder"}, {"kind", "directory"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k201Created);
    resp = call_rename("stg_demo", nlohmann::json{{"path", "a.txt"}, {"name", "b.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"path", "b.txt"}}));
    resp = call_rename("stg_demo", nlohmann::json{{"path", "folder"}, {"name", "folder2"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"path", "folder2"}}));

    auto audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 4u);
    EXPECT_EQ(audits[0].action, "rename");
    EXPECT_EQ(audits[0].path, "folder2");
    EXPECT_EQ(audits[0].result, "ok");
    EXPECT_EQ(audits[0].actor, "admin");
    EXPECT_FALSE(audits[0].size.has_value());
    EXPECT_FALSE(audits[0].sha256.has_value());
    EXPECT_EQ(audits[1].action, "rename");
    EXPECT_EQ(audits[1].path, "b.txt");
    EXPECT_EQ(audits[1].result, "ok");
    EXPECT_EQ(audits[1].actor, "admin");
    ASSERT_TRUE(audits[1].size.has_value());
    EXPECT_EQ(*audits[1].size, 0);
    ASSERT_TRUE(audits[1].sha256.has_value());
    EXPECT_EQ(*audits[1].sha256, strategy_sha256_hex(""));
    EXPECT_EQ(audits[2].action, "create");
    EXPECT_EQ(audits[2].path, "folder");
    EXPECT_EQ(audits[2].result, "ok");
    ASSERT_TRUE(audits[2].size.has_value());
    EXPECT_EQ(*audits[2].size, 0);
    EXPECT_FALSE(audits[2].sha256.has_value());
    EXPECT_EQ(audits[3].action, "create");
    EXPECT_EQ(audits[3].path, "a.txt");
    ASSERT_TRUE(audits[3].sha256.has_value());
    EXPECT_EQ(*audits[3].sha256, strategy_sha256_hex(""));

    // 工作区下载成功写 ok 审计（size=文件大小，sha256 不计算）。
    resp = invoke(&StrategyCtrl::download_workspace_file, with_param(admin_req(), "path", "b.txt"),
                  std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 5u);
    EXPECT_EQ(audits[0].action, "download");
    EXPECT_EQ(audits[0].path, "b.txt");
    EXPECT_EQ(audits[0].result, "ok");
    ASSERT_TRUE(audits[0].size.has_value());
    EXPECT_EQ(*audits[0].size, 0);
    EXPECT_FALSE(audits[0].sha256.has_value());

    // 下载 Range 416 → failed range_not_satisfiable。
    auto range_req = with_param(admin_req(), "path", "b.txt");
    range_req->addHeader("Range", "bytes=0-0");
    resp = invoke(&StrategyCtrl::download_workspace_file, range_req, std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k416RequestedRangeNotSatisfiable);
    audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 6u);
    EXPECT_EQ(audits[0].action, "download");
    EXPECT_EQ(audits[0].result, "failed");
    EXPECT_EQ(audits[0].reason, "range_not_satisfiable");
    EXPECT_EQ(audits[0].path, "b.txt");

    // 登记文件下载（旧快捷入口）写 download 审计，path=kind:config。
    resp = invoke(&StrategyCtrl::download_registered_file,
                  with_param(admin_req(), "kind", "config"), std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 7u);
    EXPECT_EQ(audits[0].action, "download");
    EXPECT_EQ(audits[0].path, "kind:config");
    EXPECT_EQ(audits[0].result, "ok");
    ASSERT_TRUE(audits[0].size.has_value());
    EXPECT_EQ(*audits[0].size, static_cast<std::int64_t>(cfg_content.size()));

    // 日志下载写 download 审计，path=logs:app.log。
    resp = invoke(&StrategyCtrl::download_log, with_param(admin_req(), "name", "app.log"),
                  std::string("stg_demo"));
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    audits = audit_rows("stg_demo");
    ASSERT_EQ(audits.size(), 8u);
    EXPECT_EQ(audits[0].action, "download");
    EXPECT_EQ(audits[0].path, "logs:app.log");
    EXPECT_EQ(audits[0].result, "ok");
    ASSERT_TRUE(audits[0].size.has_value());
    EXPECT_EQ(*audits[0].size, 5);
}

TEST_F(StrategyControllerTest, WorkspaceAuditListsHistoricalMoveRows) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    make_file_with_content("work/note.txt", "note\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});

    // #1380 前的历史 move 审计行：直接写入审计表模拟遗留数据（不迁移 / 不改写）。
    StrategyFileAuditInsert historical;
    historical.ts = 1700000000000;
    historical.actor = "admin";
    historical.strategy_id = "stg_demo";
    historical.path = "folder/a.txt";
    historical.action = "move";
    historical.result = "ok";
    historical.size = 5;
    historical.sha256 = strategy_sha256_hex("note\n");
    ASSERT_GT(repo_->insert_strategy_file_audit(historical), 0);

    auto resp = call_audit("stg_demo", "", "");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    auto body = parse_body(resp);
    ASSERT_EQ(body.at("items").size(), 1u);
    const auto& item = body.at("items")[0];
    EXPECT_EQ(item.at("action").get<std::string>(), "move");
    EXPECT_EQ(item.at("path").get<std::string>(), "folder/a.txt");
    EXPECT_EQ(item.at("result").get<std::string>(), "ok");
    ASSERT_TRUE(item.contains("size"));
    EXPECT_EQ(item.at("size").get<std::int64_t>(), 5);
    EXPECT_EQ(item.at("sha256").get<std::string>(), strategy_sha256_hex("note\n"));

    // 新增 rename 审计行排在历史 move 行之前，历史行仍可查询。
    resp = call_rename("stg_demo", nlohmann::json{{"path", "note.txt"}, {"name", "note2.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    resp = call_audit("stg_demo", "", "");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    body = parse_body(resp);
    ASSERT_EQ(body.at("items").size(), 2u);
    EXPECT_EQ(body.at("items")[0].at("action").get<std::string>(), "rename");
    EXPECT_EQ(body.at("items")[0].at("path").get<std::string>(), "note2.txt");
    const auto& old = body.at("items")[1];
    EXPECT_EQ(old.at("action").get<std::string>(), "move");
    EXPECT_EQ(old.at("path").get<std::string>(), "folder/a.txt");
    EXPECT_EQ(old.at("ts").get<std::int64_t>(), 1700000000000);
}

TEST_F(StrategyControllerTest, WorkspaceVersionRetentionAndPersistentRepoReopen) {
    // 真实 DB 文件验证审计 / 备份跨 Repository 重开仍可见并可恢复。
    const auto db_path = dir_ / "platform.db";
    auto file_repo = std::make_shared<Repository>(db_path.string());
    file_repo->create_user("admin", "Administrator", "admin@test.com", "pass", "admin");
    file_repo->create_user("regular", "Regular User", "reg@test.com", "pass", "user");
    repo_ = file_repo;
    file_repo.reset();
    StrategyFileRetentionConfig retention;
    retention.max_versions_per_file = 1;
    use_retention(retention);

    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    const std::string note = make_file_with_content("work/note.txt", "v1\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    set_status_json("stg_demo", nlohmann::json{{"state", "Stopped"}, {"restart_pending", false}});
    for (const char* next : {"v2\n", "v3\n"}) {
        auto resp = call_workspace_save(
            "stg_demo", workspace_save_body("note.txt", next, workspace_file_etag(note)));
        ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    }
    auto backups = backup_rows("stg_demo");
    int active_versions = 0;
    int purged_versions = 0;
    for (const auto& row : backups) {
        if (row.kind != "version") {
            continue;
        }
        if (row.state == "active") {
            ++active_versions;
        } else if (row.state == "purged") {
            ++purged_versions;
        }
    }
    EXPECT_EQ(active_versions, 1);
    EXPECT_GE(purged_versions, 1);

    auto resp = call_delete("stg_demo", nlohmann::json{{"path", "note.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    ASSERT_FALSE(std::filesystem::exists(note));
    const std::size_t audit_before_reopen = audit_rows("stg_demo").size();
    ASSERT_EQ(audit_before_reopen, 3u);

    // 关闭 controller / repo 后重新打开同一 DB 文件。
    ctrl_.reset();
    repo_.reset();
    repo_ = std::make_shared<Repository>(db_path.string());
    rebuild_ctrl();
    EXPECT_EQ(audit_rows("stg_demo").size(), 3u);

    resp = call_trash("stg_demo");
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    auto body = parse_body(resp);
    auto items = body.at("items");
    ASSERT_EQ(items.size(), backups.size() + 1u);
    std::int64_t active_version_id = 0;
    std::int64_t trash_id = 0;
    for (const auto& item : items) {
        if (item.at("kind").get<std::string>() == "version" &&
            item.at("state").get<std::string>() == "active") {
            active_version_id = item.at("id").get<std::int64_t>();
        }
        if (item.at("kind").get<std::string>() == "trash" &&
            item.at("state").get<std::string>() == "active") {
            trash_id = item.at("id").get<std::int64_t>();
        }
    }
    ASSERT_NE(active_version_id, 0);
    ASSERT_NE(trash_id, 0);

    // 重启后版本快照内容仍可恢复（保存 v3 前的旧内容是 v2）。
    resp = call_restore("stg_demo", nlohmann::json{{"backup_id", active_version_id}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"path", "note.txt"}}));
    EXPECT_EQ(read_disk_bytes(note), "v2\n");
    // 重启后回收站内容仍可恢复到显式目标（删除时内容是 v3）。
    resp = call_restore("stg_demo",
                        nlohmann::json{{"backup_id", trash_id}, {"target", "restored.txt"}});
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(parse_body(resp), (nlohmann::json{{"ok", true}, {"path", "restored.txt"}}));
    EXPECT_EQ(read_disk_bytes((work / "restored.txt").string()), "v3\n");
    EXPECT_EQ(audit_rows("stg_demo").size(), 5u);
}

TEST_F(StrategyControllerTest, FileMaintenanceRunsAuditPurgeWithControllerRetention) {
    const auto work = dir_ / "work";
    const std::string exe = make_file_with_content("work/stg_demo", "#!/bin/sh\n");
    prime_strategy_with("stg_demo", exe, {{"work_dir", work.string()}});
    ASSERT_NE(ctrl_->file_maintenance(), nullptr);

    // 一条远早于默认 90 天保留期的审计行 → run_once 清理。
    const auto now_ms =
        static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::system_clock::now().time_since_epoch())
                                      .count());
    StrategyFileAuditInsert stale;
    stale.ts = now_ms - 200 * kStrategyFileRetentionDayMs;
    stale.actor = "admin";
    stale.strategy_id = "stg_demo";
    stale.path = "note.txt";
    stale.action = "save";
    stale.result = "ok";
    ASSERT_GT(repo_->insert_strategy_file_audit(stale), 0);
    ASSERT_EQ(audit_rows("stg_demo").size(), 1u);

    const auto result = ctrl_->file_maintenance()->run_once();
    EXPECT_GE(result.purged_audit_rows, 1);
    EXPECT_TRUE(audit_rows("stg_demo").empty());
}

// ============================================================================
// wait_capture 超时路径硬化（issue #1394）
// ============================================================================

TEST(StrategyControllerWaitCaptureTest, TimeoutFailsWithoutReturningEmptyResponse) {
    auto state = std::make_shared<AsyncCaptureState>();
    drogon::HttpResponsePtr resp;
    EXPECT_NONFATAL_FAILURE(
        { resp = wait_capture(state, std::chrono::milliseconds(1), "inject"); },
        "handler callback timeout | what=inject");
    ASSERT_NE(resp.get(), nullptr) << "timeout must not hand a null response to callers";
    EXPECT_EQ(resp->getStatusCode(), drogon::k504GatewayTimeout);
    const auto body = nlohmann::json::parse(resp->getBody());
    EXPECT_EQ(body.value("error", std::string()), "handler callback timeout");
    EXPECT_EQ(body.value("code", std::string()), "callback_timeout");
}

TEST(StrategyControllerWaitCaptureTest, CompletedWithEmptyResponseFailsCleanly) {
    auto state = std::make_shared<AsyncCaptureState>();
    capture_callback(state)(drogon::HttpResponsePtr{});
    drogon::HttpResponsePtr resp;
    EXPECT_NONFATAL_FAILURE(
        { resp = wait_capture(state, std::chrono::milliseconds(1), "empty"); },
        "handler callback empty response | what=empty");
    ASSERT_NE(resp.get(), nullptr) << "empty callback response must not reach callers";
    EXPECT_EQ(resp->getStatusCode(), drogon::k504GatewayTimeout);
}

TEST_F(StrategyControllerTest, ParseBodyOnEmptyResponseFailsCleanly) {
    nlohmann::json body;
    EXPECT_NONFATAL_FAILURE(
        { body = parse_body(drogon::HttpResponsePtr{}); }, "parse_body on empty http response");
    EXPECT_TRUE(body.is_object());
}

}  // namespace
}  // namespace dztrader::webui
