/**
 * @file data_import_controller_test.cpp
 * @brief 第三方导入 REST 端点（《帧契约：rest》§2.12.2–§2.12.5；#821）：创建批次 / 批次
 *        列表 / 详情与预览 / 提交 / 取消的 HTTP 信封、状态码、错误体与三种失败语义。
 *
 * 真 handler 直调 + 捕获响应（与 `data_browser_controller_test` 同型），真临时 `platform.db`
 * （`init_database` 建库、`Repository` 做 admin 判定）+ 真临时 `market.db`
 * （`marketstore::ensure_market_db` 建真 schema），子进程用同步假提交器替换（`#816` 的
 * `ProcessRunner` 的接缝）——因此不启动任何外部进程、不睡眠、可重复。
 *
 * 本文件只钉**契约**（期望值来自 §2.12 各节与 issue #821 的 AC），不按实现写期望：
 * - §2.12.2：创建 202 / 400 两档（无 code 与 `invalid_import_request`）/ 403 / 409 / 502 / 503，
 *   以及「批次头先落库、子进程启动失败时批次行可追溯」；
 * - §2.12.3：列表六字段倒序、详情 `batch` 形状、`ready` 才有 `preview`、不透明库版本令牌、
 *   计数守恒、降级不得用空预览冒充；
 * - §2.12.4：状态机先于版本比对、committed 幂等、`preview_stale`、退出码映射与
 *   「确定失败 / 结果未确认 / 正在处理中」三条语义（`commit_unconfirmed` 不得说成成功）；
 * - §2.12.5：取消只删暂存（合约表行数不变）、终态幂等、失败语义。
 */

#include "data_import_controller.h"
#include "data_import_service.h"
#include "db_init.h"
#include "repository.h"
#include "td_market_db_fixture.h"
#include "test_temp_dir.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <dztrader/marketstore/import_cli_exit_codes.h>
#include <dztrader/marketstore/import_summary_json.h>
#include <dztrader/platform/data_provider_config.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dztrader::webui {
namespace {

using Kind = ImportCommandOutcome::Kind;

/// 假命令提交器（`ProcessRunner` 的同型替身）：记录 argv、按注入的 handler 产出结果、
/// **在 submit 返回前**同步回调完成。
///
/// 为什么同步：服务把 spawn 的结果经完成回调回 HTTP（不阻塞等待）；同步替身让「提交 →
/// 子进程结论 → HTTP 响应」在一行调用内完成，测试无需等待任何线程。返回值恒 > 0（真 runner
/// 返回任务 id；0 表示 runner 已停止，服务会走 502 / 未确认分支——那属另一形态，本替身不模拟）。
struct FakeCommandRunner {
    struct Invocation {
        ImportCommandSpec spec;
    };

    std::vector<Invocation> invocations;
    std::function<ImportCommandOutcome(const ImportCommandSpec&)> handler;

    ImportCommandSubmitter submitter() {
        return [this](ImportCommandSpec spec, ImportCommandCompletion completion) -> std::uint64_t {
            invocations.push_back(Invocation{std::move(spec)});
            const ImportCommandOutcome outcome =
                handler ? handler(invocations.back().spec) : completed(marketstore::kImportExitOk);
            completion(outcome);
            return static_cast<std::uint64_t>(invocations.size());
        };
    }

    static ImportCommandOutcome completed(int exit_code,
                                          std::string stdout_data = {},
                                          std::string stderr_data = {}) {
        ImportCommandOutcome outcome;
        outcome.kind = Kind::Completed;
        outcome.exit_code = exit_code;
        outcome.stdout_data = std::move(stdout_data);
        outcome.stderr_data = std::move(stderr_data);
        return outcome;
    }

    static ImportCommandOutcome timed_out() {
        ImportCommandOutcome outcome;
        outcome.kind = Kind::TimedOut;
        return outcome;
    }

    static ImportCommandOutcome start_failed() {
        ImportCommandOutcome outcome;
        outcome.kind = Kind::StartFailed;
        return outcome;
    }
};

/// argv 里是否有 `flag` 后紧跟 `value` 的选项对（选项与取值是两个独立 argv 元素）。
[[nodiscard]] bool has_argv_option(const std::vector<std::string>& argv,
                                   std::string_view flag,
                                   std::string_view value) {
    for (std::size_t i = 0; i + 1 < argv.size(); ++i) {
        if (argv[i] == flag && argv[i + 1] == value) {
            return true;
        }
    }
    return false;
}

/// `market_version_token()` 的令牌形状（`mv1-` 是算法版本前缀；契约 §2.12.3 只把令牌定义为
/// **不透明字符串**，具体形状由 `libs/marketstore/.../market_version.h` 定义）。
[[nodiscard]] bool is_market_version_token(const std::string& token) {
    if (token.size() != 20 || token.compare(0, 4, "mv1-") != 0) {
        return false;
    }
    for (const char character : token.substr(4)) {
        const bool digit = character >= '0' && character <= '9';
        const bool lower_hex = character >= 'a' && character <= 'f';
        if (!digit && !lower_hex) {
            return false;
        }
    }
    return true;
}

/// 契约 §2.12.3 的四类计数对象（preview 与 committed 的 summary 同形）。
[[nodiscard]] nlohmann::json summary_counts(std::int64_t insert,
                                            std::int64_t fill,
                                            std::int64_t unchanged,
                                            std::int64_t reject) {
    return nlohmann::json{
        {"insert", insert}, {"fill", fill}, {"unchanged", unchanged}, {"reject", reject}};
}

class DataImportCtrlTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::string platform_db_path_;
    std::string market_db_path_;
    std::filesystem::path configs_dir_;
    std::filesystem::path provider_executable_;

    std::shared_ptr<Repository> repo_;
    FakeCommandRunner runner_;
    std::shared_ptr<DataImportService> service_;
    std::shared_ptr<DataImportCtrl> ctrl_;
    /// 契约 §2.12.4 的提交成功通知（生产 = NotifyDomainService；测试只记录 payload）。
    std::vector<nlohmann::json> notifications_;

    /// 预览 / 提交共用的「已就绪批次 + 当前库令牌」。
    struct ReadyBatch {
        std::int64_t batch_id = 0;
        std::string market_version;
    };

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_data_import_controller_test");
        std::filesystem::create_directories(dir_);

        // 真 platform.db：与 dzweb 启动同一条建库路径（`init_database` 建表 + 暂存两表断言）。
        platform_db_path_ = (dir_ / "platform.db").string();
        sqlite3* db = nullptr;
        init_database(platform_db_path_, db);
        ASSERT_NE(db, nullptr);
        sqlite3_close(db);

        // 真 market.db：master 建库门面（真 schema / WAL / user_version / 合约表）。
        market_db_path_ = (dir_ / "market.db").string();
        ASSERT_EQ(dztrader::test::create_market_db(market_db_path_), "");

        // 提供商配置：endpoint 必须是 host:port 形态、token 非空，`provider_not_configured`
        // 才只由用例显式制造（契约 §2.12.2）。
        configs_dir_ = dir_ / "configs";
        ASSERT_NO_THROW(write_provider_config("test-token"));

        // 假 `dzdp_gm`：服务在 spawn 前做一次存在性（+ POSIX 可执行位）预检。
        provider_executable_ = dir_ / "dzdp_gm";
        ASSERT_TRUE(write_executable_file(provider_executable_));

        // 真 platform.db 做 admin 判定（ControllerBase → Repository）。
        repo_ = std::make_shared<Repository>(dir_ / "platform.db");
        repo_->create_user("admin", "Administrator", "admin@test.com", "pass", "admin");
        // #838：第二个 admin —— 「同为 admin 也拿不到别人批次」的属主边界用例需要两个 admin。
        repo_->create_user("admin2", "Administrator Two", "admin2@test.com", "pass", "admin");
        repo_->create_user("regular", "Regular User", "reg@test.com", "pass", "user");

        rebuild_service();
    }

    void TearDown() override {
        ctrl_.reset();
        service_.reset();
        repo_.reset();
        std::error_code error_code;
        std::filesystem::remove_all(dir_, error_code);
    }

    /// 按当前 fixture 路径重建服务与控制器（改 `provider_executable_` 等装配参数后调用）。
    /// 路径提供者是读取 fixture 成员的 lambda，因此改库路径不必重建。
    /// 服务装配参数（「runner 已停止」等用例要用不同提交器重建服务，参数只在这里一份）。
    DataImportServiceOptions service_options() {
        DataImportServiceOptions options;
        options.platform_db_path = [this]() { return platform_db_path_; };
        options.market_db_path = [this]() { return market_db_path_; };
        options.configs_dir = configs_dir_;
        options.provider_executable = provider_executable_;
        options.notifier = [this](const nlohmann::json& payload) {
            notifications_.push_back(payload);
        };
        return options;
    }

    void rebuild_service() {
        service_ = std::make_shared<DataImportService>(service_options(), runner_.submitter());
        ctrl_ = std::make_shared<DataImportCtrl>(repo_, service_);
    }

    void write_provider_config(const std::string& token) {
        dztrader::platform::DataProviderConfig config;
        config.provider = std::string(dztrader::platform::kDataProviderIdGm);
        config.enabled = true;
        config.endpoint = "192.168.0.20:7001";
        config.token = token;
        dztrader::platform::save_data_provider_config(
            dztrader::platform::data_provider_config_path(configs_dir_), config);
    }

    /// 造假的提供商可执行文件（内容无关）：POSIX 需要可执行位，Windows 普通文件即可。
    static bool write_executable_file(const std::filesystem::path& path) {
        std::ofstream stream(path, std::ios::binary | std::ios::trunc);
        if (!stream) {
            return false;
        }
        stream << "#!/bin/sh\nexit 0\n";
        stream.close();
        if (!stream) {
            return false;
        }
#ifndef _WIN32
        std::error_code error_code;
        std::filesystem::permissions(path, std::filesystem::perms::owner_exec,
                                     std::filesystem::perm_options::add, error_code);
        return !error_code;
#else
        return true;
#endif
    }

    // ------------------------------------------------------------------
    // 请求构造 / handler 直调（捕获回调里的响应）
    // ------------------------------------------------------------------

    static drogon::HttpRequestPtr make_request(drogon::HttpMethod method,
                                               const std::string& path,
                                               const std::string& body,
                                               std::optional<std::string> user) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(method);
        req->setPath(path);
        // JWT pre-handling advice 的等价物：handler 只认这个 attribute。
        if (user.has_value()) {
            req->getAttributes()->insert("user_id", *user);
        }
        if (!body.empty()) {
            req->setBody(body);
        }
        return req;
    }

    static nlohmann::json body_of(const drogon::HttpResponsePtr& response) {
        return nlohmann::json::parse(response->getBody());
    }

    drogon::HttpResponsePtr post_create(const std::string& body,
                                        std::optional<std::string> user = std::string("admin")) {
        drogon::HttpResponsePtr captured;
        ctrl_->post_create_batch(
            make_request(drogon::Post, "/api/data-import/batches", body, std::move(user)),
            [&captured](const drogon::HttpResponsePtr& response) { captured = response; });
        return captured;
    }

    drogon::HttpResponsePtr get_list(const std::string& limit = {},
                                     std::optional<std::string> user = std::string("admin")) {
        auto req = make_request(drogon::Get, "/api/data-import/batches", {}, std::move(user));
        if (!limit.empty()) {
            req->setParameter("limit", limit);
        }
        drogon::HttpResponsePtr captured;
        ctrl_->get_batches(
            req, [&captured](const drogon::HttpResponsePtr& response) { captured = response; });
        return captured;
    }

    drogon::HttpResponsePtr get_detail(const std::string& batch_id,
                                       std::optional<std::string> user = std::string("admin")) {
        drogon::HttpResponsePtr captured;
        ctrl_->get_batch(
            make_request(drogon::Get, "/api/data-import/batches/" + batch_id, {}, std::move(user)),
            [&captured](const drogon::HttpResponsePtr& response) { captured = response; },
            batch_id);
        return captured;
    }

    drogon::HttpResponsePtr post_commit(const std::string& batch_id,
                                        const std::string& body,
                                        std::optional<std::string> user = std::string("admin")) {
        drogon::HttpResponsePtr captured;
        ctrl_->post_commit(
            make_request(drogon::Post, "/api/data-import/batches/" + batch_id + "/commit", body,
                         std::move(user)),
            [&captured](const drogon::HttpResponsePtr& response) { captured = response; },
            batch_id);
        return captured;
    }

    drogon::HttpResponsePtr post_cancel(const std::string& batch_id,
                                        std::optional<std::string> user = std::string("admin")) {
        drogon::HttpResponsePtr captured;
        ctrl_->post_cancel(
            make_request(drogon::Post, "/api/data-import/batches/" + batch_id + "/cancel", {},
                         std::move(user)),
            [&captured](const drogon::HttpResponsePtr& response) { captured = response; },
            batch_id);
        return captured;
    }

    // ------------------------------------------------------------------
    // 库操作：预置批次 / 暂存行 / 状态推进 / 读回
    // ------------------------------------------------------------------

    /// 契约 §2.12.2 的创建请求体（用例在副本上改字段制造非法形态）。
    static nlohmann::json base_create_body() {
        return nlohmann::json{
            {"provider", "gm"},
            {"product_classes", nlohmann::json::array({"futures"})},
            {"exchanges", nlohmann::json::array({"CZCE"})},
            {"scope", nlohmann::json{{"kind", "latest"}}},
            {"mode", "fill_gaps"},
        };
    }

    static void bind_text_or_null(sqlite3_stmt* stmt, int index, const std::string& text) {
        if (text.empty()) {
            sqlite3_bind_null(stmt, index);
            return;
        }
        sqlite3_bind_text(stmt, index, text.c_str(), -1, SQLITE_TRANSIENT);
    }

    /// 原生插入一条批次头（预置状态机各状态用；`status` 由用例指定，其余列取最小合法值）。
    ///
    /// @param created_by 批次属主（`#838`）；空串 = 列写 NULL（CLI / 遗留批次），
    ///                   这类批次对任何 REST 用户都不可见、不可操作（契约 §2.12）。
    std::int64_t insert_batch(const std::string& status,
                              const std::string& mode = "fill_gaps",
                              const nlohmann::json& summary = nlohmann::json(),
                              const nlohmann::json& failure = nlohmann::json(),
                              const std::string& committed_at = {},
                              const std::string& created_by = std::string("admin")) {
        static constexpr const char* kInsertSql =
            "INSERT INTO data_import_batches "
            "(provider, status, mode, request_json, summary_json, failure_json, created_at, "
            "updated_at, committed_at, created_by) "
            "VALUES ('gm', ?, ?, ?, ?, ?, '2026-12-12T00:00:00Z', '2026-12-12T00:00:05Z', ?, ?);";
        const nlohmann::json request = nlohmann::json{
            {"product_classes", nlohmann::json::array({"futures"})},
            {"exchanges", nlohmann::json::array({"CZCE"})},
            {"scope", nlohmann::json{{"kind", "latest"}}},
        };
        sqlite3* db = nullptr;
        if (sqlite3_open(platform_db_path_.c_str(), &db) != SQLITE_OK) {
            if (db != nullptr) {
                sqlite3_close(db);
            }
            return -1;
        }
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, kInsertSql, -1, &stmt, nullptr) != SQLITE_OK) {
            sqlite3_close(db);
            return -1;
        }
        sqlite3_bind_text(stmt, 1, status.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, mode.c_str(), -1, SQLITE_TRANSIENT);
        const std::string request_json = request.dump();
        sqlite3_bind_text(stmt, 3, request_json.c_str(), -1, SQLITE_TRANSIENT);
        bind_text_or_null(stmt, 4, summary.is_null() ? std::string() : summary.dump());
        bind_text_or_null(stmt, 5, failure.is_null() ? std::string() : failure.dump());
        bind_text_or_null(stmt, 6, committed_at);
        bind_text_or_null(stmt, 7, created_by);
        std::int64_t batch_id = -1;
        if (sqlite3_step(stmt) == SQLITE_DONE) {
            batch_id = sqlite3_last_insert_rowid(db);
        }
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return batch_id;
    }

    /// 改批次状态（预置状态机 / 模拟子进程推进状态）。
    bool set_batch_status(std::int64_t batch_id, const std::string& status) {
        static constexpr const char* kSql =
            "UPDATE data_import_batches SET status = ?, "
            "updated_at = '2026-12-12T00:00:10Z' WHERE batch_id = ?;";
        sqlite3* db = nullptr;
        if (sqlite3_open(platform_db_path_.c_str(), &db) != SQLITE_OK) {
            if (db != nullptr) {
                sqlite3_close(db);
            }
            return false;
        }
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, kSql, -1, &stmt, nullptr) != SQLITE_OK) {
            sqlite3_close(db);
            return false;
        }
        sqlite3_bind_text(stmt, 1, status.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 2, batch_id);
        const int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return rc == SQLITE_DONE;
    }

    /// 把批次置 committed 并补 summary / committed_at（模拟 `dzdp_gm commit` / `gc` 的写库）。
    bool mark_batch_committed(std::int64_t batch_id, const nlohmann::json& summary) {
        static constexpr const char* kSql =
            "UPDATE data_import_batches SET status = 'committed', summary_json = ?, "
            "failure_json = NULL, committed_at = '2026-12-13T00:00:00Z', "
            "updated_at = '2026-12-13T00:00:00Z' WHERE batch_id = ?;";
        sqlite3* db = nullptr;
        if (sqlite3_open(platform_db_path_.c_str(), &db) != SQLITE_OK) {
            if (db != nullptr) {
                sqlite3_close(db);
            }
            return false;
        }
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, kSql, -1, &stmt, nullptr) != SQLITE_OK) {
            sqlite3_close(db);
            return false;
        }
        const std::string summary_json = summary.dump();
        sqlite3_bind_text(stmt, 1, summary_json.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 2, batch_id);
        const int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return rc == SQLITE_DONE;
    }

    /// 原生插入一条暂存行。只写三列（其余列可为 NULL：暂存表把合约表非主键列放宽为可空；
    /// 缺 A 类字段的行会在预览里被判 reject——契约 §2.12.3）。
    bool insert_staging_row(std::int64_t batch_id,
                            const std::string& instrument_id,
                            const std::string& exchange_id = "CZCE") {
        static constexpr const char* kSql =
            "INSERT INTO data_import_staging (batch_id, instrument_id, exchange_id) "
            "VALUES (?, ?, ?);";
        sqlite3* db = nullptr;
        if (sqlite3_open(platform_db_path_.c_str(), &db) != SQLITE_OK) {
            if (db != nullptr) {
                sqlite3_close(db);
            }
            return false;
        }
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, kSql, -1, &stmt, nullptr) != SQLITE_OK) {
            sqlite3_close(db);
            return false;
        }
        sqlite3_bind_int64(stmt, 1, batch_id);
        sqlite3_bind_text(stmt, 2, instrument_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, exchange_id.c_str(), -1, SQLITE_TRANSIENT);
        const int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return rc == SQLITE_DONE;
    }

    static std::int64_t parse_count(const std::string& text) {
        if (text.empty()) {
            return -1;
        }
        try {
            return std::stoll(text);
        } catch (const std::exception&) {
            return -1;
        }
    }

    /// `platform.db` 上的单值查询（COUNT / 单列文本）。
    std::string query_platform_scalar(const std::string& sql,
                                      std::optional<std::int64_t> parameter = std::nullopt) {
        sqlite3* db = nullptr;
        if (sqlite3_open_v2(platform_db_path_.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) !=
            SQLITE_OK) {
            if (db != nullptr) {
                sqlite3_close(db);
            }
            return {};
        }
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            sqlite3_finalize(stmt);
            sqlite3_close(db);
            return {};
        }
        if (parameter.has_value()) {
            sqlite3_bind_int64(stmt, 1, *parameter);
        }
        std::string result;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char* text = sqlite3_column_text(stmt, 0);
            if (text != nullptr) {
                result = reinterpret_cast<const char*>(text);
            }
        }
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return result;
    }

    std::int64_t count_batches() {
        return parse_count(query_platform_scalar("SELECT COUNT(*) FROM data_import_batches;"));
    }

    std::string batch_status(std::int64_t batch_id) {
        return query_platform_scalar("SELECT status FROM data_import_batches WHERE batch_id = ?;",
                                     batch_id);
    }

    std::string batch_failure_json(std::int64_t batch_id) {
        return query_platform_scalar(
            "SELECT failure_json FROM data_import_batches WHERE batch_id = ?;", batch_id);
    }

    std::string batch_request_json(std::int64_t batch_id) {
        return query_platform_scalar(
            "SELECT request_json FROM data_import_batches WHERE batch_id = ?;", batch_id);
    }

    /// 批次属主列（NULL = 空串；「无属主」用独立的 `<null>` 查询断言，见用例）。
    std::string batch_created_by(std::int64_t batch_id) {
        return query_platform_scalar(
            "SELECT created_by FROM data_import_batches WHERE batch_id = ?;", batch_id);
    }

    /// 行情库 `instruments` 的真实行数（取消用例的「合约表一行不动」独立证据）。
    std::int64_t count_market_instruments() {
        sqlite3* db = nullptr;
        if (sqlite3_open_v2(market_db_path_.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) !=
            SQLITE_OK) {
            if (db != nullptr) {
                sqlite3_close(db);
            }
            return -1;
        }
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM instruments;", -1, &stmt, nullptr) !=
            SQLITE_OK) {
            sqlite3_finalize(stmt);
            sqlite3_close(db);
            return -1;
        }
        std::int64_t count = -1;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            count = sqlite3_column_int64(stmt, 0);
        }
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return count;
    }

    /// 造一个 ready 批次 + 一行暂存，并经真详情端点拿到当前库令牌（提交用例的前置）。
    ReadyBatch prepare_ready_batch(const std::string& instrument_id = "MA601") {
        ReadyBatch prepared;
        prepared.batch_id = insert_batch("ready");
        EXPECT_GT(prepared.batch_id, 0);
        EXPECT_TRUE(insert_staging_row(prepared.batch_id, instrument_id));
        const drogon::HttpResponsePtr detail = get_detail(std::to_string(prepared.batch_id));
        EXPECT_NE(detail, nullptr);
        if (detail == nullptr) {
            return prepared;
        }
        EXPECT_EQ(detail->getStatusCode(), drogon::k200OK);
        const nlohmann::json body = body_of(detail);
        const auto preview = body.find("preview");
        if (preview != body.end() && preview->is_object() && preview->contains("market_version")) {
            prepared.market_version = (*preview)["market_version"].get<std::string>();
        }
        EXPECT_FALSE(prepared.market_version.empty());
        return prepared;
    }

    drogon::HttpResponsePtr commit_batch(const ReadyBatch& batch) {
        return post_commit(std::to_string(batch.batch_id),
                           nlohmann::json{{"market_version", batch.market_version}}.dump());
    }

    // ------------------------------------------------------------------
    // 断言辅助
    // ------------------------------------------------------------------

    static void expect_summary_counts(const nlohmann::json& summary,
                                      std::int64_t insert,
                                      std::int64_t fill,
                                      std::int64_t unchanged,
                                      std::int64_t reject) {
        ASSERT_TRUE(summary.is_object()) << summary.dump();
        EXPECT_EQ(summary.value<std::int64_t>("insert", -1), insert) << summary.dump();
        EXPECT_EQ(summary.value<std::int64_t>("fill", -1), fill) << summary.dump();
        EXPECT_EQ(summary.value<std::int64_t>("unchanged", -1), unchanged) << summary.dump();
        EXPECT_EQ(summary.value<std::int64_t>("reject", -1), reject) << summary.dump();
    }

    /// 断言错误体为 `{"error": <message>, "code": <code>}`（契约各错误表）。
    static void expect_error(const drogon::HttpResponsePtr& response,
                             drogon::HttpStatusCode expected_status,
                             const std::string& code,
                             const std::string& error_message = {}) {
        ASSERT_NE(response, nullptr);
        EXPECT_EQ(response->getStatusCode(), expected_status);
        const nlohmann::json body = body_of(response);
        EXPECT_EQ(body.value("code", ""), code) << body.dump();
        if (!error_message.empty()) {
            EXPECT_EQ(body.value("error", ""), error_message) << body.dump();
        }
    }

    /// 断言 400 `{"error":"bad request"}` 且**无 code 键**（契约 §2.12.2 / §2.12.4）。
    static void expect_bad_request(const drogon::HttpResponsePtr& response) {
        ASSERT_NE(response, nullptr);
        EXPECT_EQ(response->getStatusCode(), drogon::k400BadRequest);
        const nlohmann::json body = body_of(response);
        EXPECT_EQ(body.value("error", ""), "bad request") << body.dump();
        EXPECT_FALSE(body.contains("code")) << body.dump();
    }
};

// ======================================================================
// POST /api/data-import/batches（契约 §2.12.2）
// ======================================================================

TEST_F(DataImportCtrlTest, CreateBatchReturns202AndSpawnsFetch) {
    const drogon::HttpResponsePtr response = post_create(base_create_body().dump());
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k202Accepted);
    const nlohmann::json body = body_of(response);

    // 契约 §2.12.2 响应：202 只表示批次已创建、取数在跑。
    ASSERT_TRUE(body.contains("batch_id"));
    ASSERT_TRUE(body["batch_id"].is_number_integer());
    const std::int64_t batch_id = body["batch_id"].get<std::int64_t>();
    EXPECT_GT(batch_id, 0);
    EXPECT_EQ(body.value("status", ""), "fetching");
    EXPECT_FALSE(body.value("created_at", "").empty());
    EXPECT_EQ(body.value("poll_after_ms", 0), 1000);
    EXPECT_EQ(batch_status(batch_id), "fetching");
    // #838：属主 = 请求的 JWT 主体（admin），且不进入响应投影（契约 §2.12 属主段）。
    EXPECT_EQ(batch_created_by(batch_id), "admin");
    EXPECT_FALSE(body.contains("created_by")) << body.dump();

    // 取数子进程恰好一次：`dzdp_gm fetch --product-class … --exchange … --scope latest
    // --mode fill_gaps --batch-id N --provider gm`。
    ASSERT_EQ(runner_.invocations.size(), 1U);
    const std::vector<std::string>& argv = runner_.invocations[0].spec.argv;
    ASSERT_GE(argv.size(), 2U);
    EXPECT_EQ(argv[0], provider_executable_.string());
    EXPECT_EQ(argv[1], "fetch");
    EXPECT_TRUE(has_argv_option(argv, "--batch-id", std::to_string(batch_id)))
        << nlohmann::json(argv).dump();
    EXPECT_TRUE(has_argv_option(argv, "--mode", "fill_gaps")) << nlohmann::json(argv).dump();
    EXPECT_TRUE(has_argv_option(argv, "--scope", "latest")) << nlohmann::json(argv).dump();
    EXPECT_TRUE(has_argv_option(argv, "--product-class", "futures")) << nlohmann::json(argv).dump();
    EXPECT_TRUE(has_argv_option(argv, "--exchange", "CZCE")) << nlohmann::json(argv).dump();
    EXPECT_TRUE(has_argv_option(argv, "--provider", "gm")) << nlohmann::json(argv).dump();
}

TEST_F(DataImportCtrlTest, CreateBatchAcceptsSecuritiesRequestTokens) {
    // 契约 rest §2.12.1 / instrument §6：请求品类扩到 5 个家族 token，交易所扩到 9 家
    // （SSE / SZSE / BSE 是证券场所）。取值域校验由提供商目录驱动：这里钉「新 token 被
    // 接受并原样传给取数子进程」，不是按实现写期望。
    nlohmann::json request = base_create_body();
    request["product_classes"] = nlohmann::json::array({"equity", "fund", "bond"});
    request["exchanges"] = nlohmann::json::array({"SSE", "SZSE", "BSE"});
    const drogon::HttpResponsePtr response = post_create(request.dump());
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k202Accepted)
        << nlohmann::json(body_of(response)).dump();
    ASSERT_EQ(runner_.invocations.size(), 1U);
    const std::vector<std::string>& argv = runner_.invocations[0].spec.argv;
    EXPECT_TRUE(has_argv_option(argv, "--product-class", "equity,fund,bond"))
        << nlohmann::json(argv).dump();
    EXPECT_TRUE(has_argv_option(argv, "--exchange", "SSE,SZSE,BSE")) << nlohmann::json(argv).dump();
}

TEST_F(DataImportCtrlTest, CreateBatchPassesTradingDayScope) {
    nlohmann::json request = base_create_body();
    request["scope"] = nlohmann::json{{"kind", "trading_day"}, {"date", "2026-12-11"}};
    const drogon::HttpResponsePtr response = post_create(request.dump());
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k202Accepted);
    const nlohmann::json body = body_of(response);
    ASSERT_TRUE(body.contains("batch_id"));
    const std::int64_t batch_id = body["batch_id"].get<std::int64_t>();

    // 契约 §2.12.2：两个范围不得共用一个默认参数，交易日的 date 原样传给子进程。
    ASSERT_EQ(runner_.invocations.size(), 1U);
    const std::vector<std::string>& argv = runner_.invocations[0].spec.argv;
    EXPECT_TRUE(has_argv_option(argv, "--scope", "trading_day")) << nlohmann::json(argv).dump();
    EXPECT_TRUE(has_argv_option(argv, "--trade-date", "2026-12-11")) << nlohmann::json(argv).dump();

    // `batch.request` 是创建参数原样回显（契约 §2.12.3），落库的 request_json 同形。
    const nlohmann::json stored = nlohmann::json::parse(batch_request_json(batch_id));
    ASSERT_TRUE(stored.contains("scope"));
    EXPECT_EQ(stored["scope"].value("kind", ""), "trading_day");
    EXPECT_EQ(stored["scope"].value("date", ""), "2026-12-11");
}

TEST_F(DataImportCtrlTest, CreateBatchRejectsNonAdmin) {
    // 契约 §2.12.2：403 `{"error":"admin required","code":"admin_required"}`。
    expect_error(post_create(base_create_body().dump(), std::string("regular")),
                 drogon::k403Forbidden, "admin_required", "admin required");
    // 无 user_id attribute（未认证）同样拒绝。
    expect_error(post_create(base_create_body().dump(), std::nullopt), drogon::k403Forbidden,
                 "admin_required");
    EXPECT_EQ(count_batches(), 0);
    EXPECT_TRUE(runner_.invocations.empty());
}

TEST_F(DataImportCtrlTest, CreateBatchRejectsMalformedBody) {
    // 契约 §2.12.2 第一行 400：请求体非法 JSON / 缺字段 / 字段类型错 / 数组为空（无 code）。
    std::vector<std::string> bodies = {
        "not json",
        "[1, 2]",
        "{}",
    };
    nlohmann::json missing_provider = base_create_body();
    missing_provider.erase("provider");
    bodies.push_back(missing_provider.dump());
    nlohmann::json missing_exchanges = base_create_body();
    missing_exchanges.erase("exchanges");
    bodies.push_back(missing_exchanges.dump());
    nlohmann::json missing_scope = base_create_body();
    missing_scope.erase("scope");
    bodies.push_back(missing_scope.dump());
    nlohmann::json missing_mode = base_create_body();
    missing_mode.erase("mode");
    bodies.push_back(missing_mode.dump());
    nlohmann::json empty_classes = base_create_body();
    empty_classes["product_classes"] = nlohmann::json::array();
    bodies.push_back(empty_classes.dump());
    nlohmann::json empty_exchanges = base_create_body();
    empty_exchanges["exchanges"] = nlohmann::json::array();
    bodies.push_back(empty_exchanges.dump());
    nlohmann::json wrong_provider_type = base_create_body();
    wrong_provider_type["provider"] = 123;
    bodies.push_back(wrong_provider_type.dump());
    nlohmann::json wrong_mode_type = base_create_body();
    wrong_mode_type["mode"] = nlohmann::json::array({"fill_gaps"});
    bodies.push_back(wrong_mode_type.dump());
    nlohmann::json wrong_scope_type = base_create_body();
    wrong_scope_type["scope"] = "latest";
    bodies.push_back(wrong_scope_type.dump());

    for (const std::string& body : bodies) {
        SCOPED_TRACE(body);
        expect_bad_request(post_create(body));
    }
    EXPECT_EQ(count_batches(), 0);
    EXPECT_TRUE(runner_.invocations.empty());
}

TEST_F(DataImportCtrlTest, CreateBatchRejectsInvalidValues) {
    // 契约 §2.12.2 第二行 400：provider / 品类 / 交易所 / mode / scope 取值不合法。
    std::vector<nlohmann::json> requests;
    nlohmann::json unknown_provider = base_create_body();
    unknown_provider["provider"] = "unknown";
    requests.push_back(unknown_provider);
    // 空串 provider 也是「不在允许集」，与 kind / mode 的空串口径一致（§2.12.2 第二行 400）。
    nlohmann::json empty_provider = base_create_body();
    empty_provider["provider"] = "";
    requests.push_back(empty_provider);
    nlohmann::json unknown_class = base_create_body();
    unknown_class["product_classes"] = nlohmann::json::array({"bonds"});
    requests.push_back(unknown_class);
    nlohmann::json unknown_exchange = base_create_body();
    unknown_exchange["exchanges"] = nlohmann::json::array({"NYSE"});
    requests.push_back(unknown_exchange);
    nlohmann::json unknown_mode = base_create_body();
    unknown_mode["mode"] = "append";
    requests.push_back(unknown_mode);
    nlohmann::json unknown_scope_kind = base_create_body();
    unknown_scope_kind["scope"] = nlohmann::json{{"kind", "all"}};
    requests.push_back(unknown_scope_kind);
    // trading_day 缺 date / date 形状非法 / 不存在的日历日（2026-02-30）。
    nlohmann::json trading_day_without_date = base_create_body();
    trading_day_without_date["scope"] = nlohmann::json{{"kind", "trading_day"}};
    requests.push_back(trading_day_without_date);
    for (const char* invalid_date :
         {"2026-02-30", "2026-13-01", "2026/12/11", "2026-2-1", "", "20261211"}) {
        nlohmann::json request = base_create_body();
        request["scope"] = nlohmann::json{{"kind", "trading_day"}, {"date", invalid_date}};
        requests.push_back(request);
    }
    // latest 不得携带 date（两个范围不共用参数）。
    nlohmann::json latest_with_date = base_create_body();
    latest_with_date["scope"] = nlohmann::json{{"kind", "latest"}, {"date", "2026-12-11"}};
    requests.push_back(latest_with_date);

    for (const nlohmann::json& request : requests) {
        SCOPED_TRACE(request.dump());
        expect_error(post_create(request.dump()), drogon::k400BadRequest, "invalid_import_request",
                     "invalid import request");
    }
    EXPECT_EQ(count_batches(), 0);
    EXPECT_TRUE(runner_.invocations.empty());
}

TEST_F(DataImportCtrlTest, CreateBatchRejectsUnconfiguredProvider) {
    // 契约 §2.12.2：409 provider_not_configured（令牌为空 = 未配置）。
    ASSERT_NO_THROW(write_provider_config(""));
    expect_error(post_create(base_create_body().dump()), drogon::k409Conflict,
                 "provider_not_configured", "provider not configured");
    EXPECT_EQ(count_batches(), 0);
    EXPECT_TRUE(runner_.invocations.empty());
}

TEST_F(DataImportCtrlTest, CreateBatchReturns502WhenProviderExecutableMissing) {
    // 契约 §2.12.2：502 provider_spawn_failed 是**确定失败**，批次行已置 failed 供追溯，
    // 合约表未动；子进程零调用。
    provider_executable_ = dir_ / "missing" / "dzdp_gm";
    rebuild_service();

    expect_error(post_create(base_create_body().dump()), drogon::k502BadGateway,
                 "provider_spawn_failed", "provider process failed to start");
    EXPECT_TRUE(runner_.invocations.empty());

    ASSERT_EQ(count_batches(), 1);
    const std::int64_t batch_id =
        parse_count(query_platform_scalar("SELECT MAX(batch_id) FROM data_import_batches;"));
    EXPECT_GT(batch_id, 0);
    EXPECT_EQ(batch_status(batch_id), "failed");
    const nlohmann::json failure = nlohmann::json::parse(batch_failure_json(batch_id));
    EXPECT_EQ(failure.value("code", ""), "internal_error") << failure.dump();
}

TEST_F(DataImportCtrlTest, CreateBatchReturns503WhenStagingUnavailable) {
    // 契约 §2.12.2：platform.db 不可用 → 503 staging_unavailable（reason 词表），批次未创建。
    platform_db_path_ = (dir_ / "missing_platform.db").string();
    rebuild_service();

    const drogon::HttpResponsePtr response = post_create(base_create_body().dump());
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k503ServiceUnavailable);
    const nlohmann::json body = body_of(response);
    EXPECT_EQ(body.value("error", ""), "staging unavailable");
    EXPECT_EQ(body.value("code", ""), "staging_unavailable");
    EXPECT_EQ(body.value("reason", ""), "not_found");
    EXPECT_TRUE(runner_.invocations.empty());
    // 不建库：库不可用不得被「顺手新建」掩盖。
    EXPECT_FALSE(std::filesystem::exists(platform_db_path_));
}

// ======================================================================
// GET /api/data-import/batches（契约 §2.12.3）
// ======================================================================

TEST_F(DataImportCtrlTest, ListBatchesReturnsRecentFirstWithSixFields) {
    const std::int64_t older = insert_batch("failed");
    const std::int64_t newer = insert_batch("discarded");
    ASSERT_GT(older, 0);
    ASSERT_GT(newer, older);

    const drogon::HttpResponsePtr response = get_list();
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k200OK);
    const nlohmann::json body = body_of(response);
    ASSERT_TRUE(body.contains("batches"));
    ASSERT_TRUE(body["batches"].is_array());
    ASSERT_EQ(body["batches"].size(), 2U);
    // batch_id 倒序（契约 §2.12.3）。
    EXPECT_EQ(body["batches"][0]["batch_id"].get<std::int64_t>(), newer);
    EXPECT_EQ(body["batches"][1]["batch_id"].get<std::int64_t>(), older);
    // 列表项恰好六个字段（不带 request / preview）。
    for (const nlohmann::json& item : body["batches"]) {
        ASSERT_TRUE(item.is_object());
        EXPECT_EQ(item.size(), 6U) << item.dump();
        for (const char* key :
             {"batch_id", "provider", "status", "mode", "created_at", "updated_at"}) {
            EXPECT_TRUE(item.contains(key)) << key << " " << item.dump();
        }
    }
    EXPECT_EQ(body["batches"][0].value("provider", ""), "gm");
    EXPECT_EQ(body["batches"][0].value("status", ""), "discarded");
    EXPECT_EQ(body["batches"][0].value("mode", ""), "fill_gaps");
    // 时间只断言「有值」（不比较具体时刻，跨时区 / 跨平台稳定）。
    EXPECT_FALSE(body["batches"][0].value("created_at", "").empty());
    EXPECT_FALSE(body["batches"][0].value("updated_at", "").empty());

    // limit=1 → 只回最近一条。
    const nlohmann::json limited = body_of(get_list("1"));
    ASSERT_EQ(limited["batches"].size(), 1U);
    EXPECT_EQ(limited["batches"][0]["batch_id"].get<std::int64_t>(), newer);
}

TEST_F(DataImportCtrlTest, ListBatchesRejectsInvalidLimit) {
    ASSERT_GT(insert_batch("failed"), 0);
    // 契约 §2.12.2 的 400 无 code（limit 非数字 / 非正）。
    for (const char* limit : {"abc", "0", "-1", "1.5", " 2"}) {
        SCOPED_TRACE(limit);
        expect_bad_request(get_list(limit));
    }
}

TEST_F(DataImportCtrlTest, ListBatchesReadableByRegularUser) {
    // 读端点已认证即可（handler 内不判 admin；契约 §2.12.3），但只返回**本人创建的**批次：
    // admin 的批次对 regular 用户不可见（#838 属主过滤）。
    ASSERT_GT(insert_batch("failed"), 0);
    const std::int64_t own = insert_batch("failed", "fill_gaps", nlohmann::json(), nlohmann::json(),
                                          std::string(), "regular");
    ASSERT_GT(own, 0);
    const drogon::HttpResponsePtr response = get_list({}, std::string("regular"));
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k200OK);
    const nlohmann::json body = body_of(response);
    ASSERT_EQ(body["batches"].size(), 1U) << body.dump();
    EXPECT_EQ(body["batches"][0]["batch_id"].get<std::int64_t>(), own);
}

// ======================================================================
// GET /api/data-import/batches/{id}（契约 §2.12.3）
// ======================================================================

TEST_F(DataImportCtrlTest, GetBatchReadyReturnsPreview) {
    const std::int64_t batch_id = insert_batch("ready");
    ASSERT_GT(batch_id, 0);
    ASSERT_TRUE(insert_staging_row(batch_id, "MA601"));

    const drogon::HttpResponsePtr response = get_detail(std::to_string(batch_id));
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k200OK);
    const nlohmann::json body = body_of(response);
    ASSERT_TRUE(body.contains("batch"));
    const nlohmann::json& batch = body["batch"];
    EXPECT_EQ(batch.value("batch_id", -1), batch_id);
    EXPECT_EQ(batch.value("status", ""), "ready");
    EXPECT_EQ(batch.value("provider", ""), "gm");
    EXPECT_EQ(batch.value("mode", ""), "fill_gaps");
    EXPECT_FALSE(batch.value("created_at", "").empty());
    EXPECT_FALSE(batch.value("updated_at", "").empty());
    // ready 批次 summary / failure 均为 null（契约 §2.12.3）。
    EXPECT_TRUE(batch["summary"].is_null());
    EXPECT_TRUE(batch["failure"].is_null());
    // request 是创建参数原样回显。
    ASSERT_TRUE(batch.contains("request"));
    EXPECT_EQ(batch["request"]["scope"].value("kind", ""), "latest");

    // preview 只在 ready 出现，且形状 / 令牌 / 计数守恒。
    ASSERT_TRUE(body.contains("preview")) << body.dump();
    const nlohmann::json& preview = body["preview"];
    ASSERT_TRUE(preview.contains("market_version"));
    ASSERT_TRUE(preview["market_version"].is_string());
    EXPECT_TRUE(is_market_version_token(preview["market_version"].get<std::string>()))
        << preview["market_version"];
    EXPECT_FALSE(preview.value("computed_at", "").empty());
    ASSERT_TRUE(preview.contains("fill_fields"));
    ASSERT_TRUE(preview["fill_fields"].is_array());
    ASSERT_TRUE(preview.contains("reject_reasons"));
    ASSERT_TRUE(preview["reject_reasons"].is_array());
    ASSERT_TRUE(preview.contains("rejects"));
    ASSERT_TRUE(preview["rejects"].is_array());
    const std::int64_t insert = preview.value<std::int64_t>("insert", -1);
    const std::int64_t fill = preview.value<std::int64_t>("fill", -1);
    const std::int64_t unchanged = preview.value<std::int64_t>("unchanged", -1);
    const std::int64_t reject = preview.value<std::int64_t>("reject", -1);
    EXPECT_GE(insert, 0);
    EXPECT_GE(fill, 0);
    EXPECT_GE(unchanged, 0);
    EXPECT_GE(reject, 0);
    // 一行缺 A 类字段的暂存行 → 被拒；四类计数之和 = 暂存行数（契约 §2.12.3）。
    EXPECT_EQ(insert + fill + unchanged + reject, 1) << preview.dump();
    EXPECT_EQ(reject, 1) << preview.dump();
}

TEST_F(DataImportCtrlTest, GetBatchFetchingHasNoPreview) {
    const std::int64_t batch_id = insert_batch("fetching");
    ASSERT_GT(batch_id, 0);
    const drogon::HttpResponsePtr response = get_detail(std::to_string(batch_id));
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k200OK);
    const nlohmann::json body = body_of(response);
    EXPECT_EQ(body["batch"].value("status", ""), "fetching");
    // 无该 key = 该状态没有预览（契约 §2.12.3）。
    EXPECT_FALSE(body.contains("preview")) << body.dump();
    EXPECT_TRUE(body["batch"]["summary"].is_null());
    EXPECT_TRUE(body["batch"]["failure"].is_null());
}

TEST_F(DataImportCtrlTest, GetBatchCommittedReturnsSummaryWithoutPreview) {
    const nlohmann::json summary = summary_counts(120, 340, 29000, 5);
    const std::int64_t batch_id =
        insert_batch("committed", "fill_gaps", summary, nlohmann::json(), "2026-12-13T00:00:00Z");
    ASSERT_GT(batch_id, 0);
    const drogon::HttpResponsePtr response = get_detail(std::to_string(batch_id));
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k200OK);
    const nlohmann::json body = body_of(response);
    EXPECT_EQ(body["batch"].value("status", ""), "committed");
    expect_summary_counts(body["batch"]["summary"], 120, 340, 29000, 5);
    EXPECT_FALSE(body.contains("preview")) << body.dump();
}

TEST_F(DataImportCtrlTest, GetBatchReturns404ForMissingOrInvalidId) {
    expect_error(get_detail(std::to_string(987654)), drogon::k404NotFound, "batch_not_found",
                 "batch not found");
    expect_error(get_detail("abc"), drogon::k404NotFound, "batch_not_found");
    expect_error(get_detail("0"), drogon::k404NotFound, "batch_not_found");
}

TEST_F(DataImportCtrlTest, GetBatchReturns503WhenMarketDbMissing) {
    const std::int64_t batch_id = insert_batch("ready");
    ASSERT_GT(batch_id, 0);
    ASSERT_TRUE(insert_staging_row(batch_id, "MA601"));
    // 预览需要读合约表：行情库不可用 → 503，不得回 200 空预览（契约 §2.12.3）。
    market_db_path_ = (dir_ / "missing_market.db").string();

    const drogon::HttpResponsePtr response = get_detail(std::to_string(batch_id));
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k503ServiceUnavailable);
    const nlohmann::json body = body_of(response);
    EXPECT_EQ(body.value("error", ""), "market db unavailable");
    EXPECT_EQ(body.value("code", ""), "store_unavailable");
    EXPECT_EQ(body.value("reason", ""), "not_found");
    EXPECT_FALSE(body.contains("preview")) << body.dump();
}

TEST_F(DataImportCtrlTest, GetBatchReturns503WhenPlatformDbMissing) {
    const std::int64_t batch_id = insert_batch("ready");
    ASSERT_GT(batch_id, 0);
    platform_db_path_ = (dir_ / "missing_platform.db").string();

    const drogon::HttpResponsePtr response = get_detail(std::to_string(batch_id));
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k503ServiceUnavailable);
    const nlohmann::json body = body_of(response);
    EXPECT_EQ(body.value("code", ""), "staging_unavailable");
    EXPECT_EQ(body.value("reason", ""), "not_found");
}

TEST_F(DataImportCtrlTest, GetBatchReconcilesUnconfirmedCommit) {
    // 契约 §2.12.4：committing + failure.code=commit_unconfirmed 的批次，下一次读详情时
    // 触发一次 gc 核对；能确定已提交 → 置 committed 并补 summary。
    const std::int64_t batch_id =
        insert_batch("committing", "fill_gaps", nlohmann::json(),
                     nlohmann::json{{"code", "commit_unconfirmed"}, {"message", "timeout"}});
    ASSERT_GT(batch_id, 0);
    const nlohmann::json summary = summary_counts(1, 2, 3, 4);
    runner_.handler = [this, batch_id, summary](const ImportCommandSpec&) {
        EXPECT_TRUE(mark_batch_committed(batch_id, summary));
        return FakeCommandRunner::completed(marketstore::kImportExitOk);
    };

    const drogon::HttpResponsePtr response = get_detail(std::to_string(batch_id));
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k200OK);
    const nlohmann::json body = body_of(response);
    EXPECT_EQ(body["batch"].value("status", ""), "committed");
    expect_summary_counts(body["batch"]["summary"], 1, 2, 3, 4);
    EXPECT_FALSE(body.contains("preview")) << body.dump();

    ASSERT_EQ(runner_.invocations.size(), 1U);
    const std::vector<std::string>& argv = runner_.invocations[0].spec.argv;
    ASSERT_GE(argv.size(), 2U);
    EXPECT_EQ(argv[1], "gc");
    EXPECT_TRUE(has_argv_option(argv, "--committing-stale-seconds", "0"))
        << nlohmann::json(argv).dump();
    EXPECT_TRUE(has_argv_option(argv, "--batch-id", std::to_string(batch_id)))
        << nlohmann::json(argv).dump();
}

TEST_F(DataImportCtrlTest, GetBatchDoesNotReconcileInFlightCommit) {
    // committing 但无 failure（提交仍在进行中）→ 不触发核对、不 spawn（契约 §2.12.4）。
    const std::int64_t batch_id = insert_batch("committing");
    ASSERT_GT(batch_id, 0);
    const drogon::HttpResponsePtr response = get_detail(std::to_string(batch_id));
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k200OK);
    const nlohmann::json body = body_of(response);
    EXPECT_EQ(body["batch"].value("status", ""), "committing");
    EXPECT_FALSE(body.contains("preview"));
    EXPECT_TRUE(body["batch"]["failure"].is_null());
    EXPECT_TRUE(runner_.invocations.empty());
}

TEST_F(DataImportCtrlTest, GetBatchReadableByRegularUser) {
    // 读端点不判 admin（认证由 advice 层保证；契约 §2.12.3），但**仅属主可读**（#838）。
    const std::int64_t batch_id = insert_batch("ready", "fill_gaps", nlohmann::json(),
                                               nlohmann::json(), std::string(), "regular");
    ASSERT_GT(batch_id, 0);
    ASSERT_TRUE(insert_staging_row(batch_id, "MA601"));
    const drogon::HttpResponsePtr response =
        get_detail(std::to_string(batch_id), std::string("regular"));
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k200OK);
    const nlohmann::json body = body_of(response);
    EXPECT_EQ(body["batch"].value("status", ""), "ready");
    EXPECT_TRUE(body.contains("preview"));
}

// ======================================================================
// POST /api/data-import/batches/{id}/commit（契约 §2.12.4）
// ======================================================================

TEST_F(DataImportCtrlTest, CommitReadyBatchReturnsCommittedSummary) {
    const ReadyBatch batch = prepare_ready_batch();
    ASSERT_GT(batch.batch_id, 0);
    ASSERT_FALSE(batch.market_version.empty());
    const std::int64_t batch_id = batch.batch_id;
    runner_.invocations.clear();
    runner_.handler = [batch_id](const ImportCommandSpec&) {
        return FakeCommandRunner::completed(marketstore::kImportExitOk,
                                            nlohmann::json{{"batch_id", batch_id},
                                                           {"status", "committed"},
                                                           {"summary", summary_counts(1, 2, 3, 4)},
                                                           {"committed_at", "2026-12-13T00:00:00Z"}}
                                                .dump());
    };

    const drogon::HttpResponsePtr response = commit_batch(batch);
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k200OK);
    const nlohmann::json body = body_of(response);
    EXPECT_EQ(body.value("batch_id", -1), batch_id);
    EXPECT_EQ(body.value("status", ""), "committed");
    expect_summary_counts(body["summary"], 1, 2, 3, 4);
    EXPECT_EQ(body.value("committed_at", ""), "2026-12-13T00:00:00Z");

    // 前置的 GET 详情不 spawn；提交恰好一次，令牌原样透传给子进程。
    ASSERT_EQ(runner_.invocations.size(), 1U);
    const std::vector<std::string>& argv = runner_.invocations[0].spec.argv;
    ASSERT_GE(argv.size(), 2U);
    EXPECT_EQ(argv[1], "commit");
    EXPECT_TRUE(has_argv_option(argv, "--batch-id", std::to_string(batch_id)))
        << nlohmann::json(argv).dump();
    EXPECT_TRUE(has_argv_option(argv, "--market-version", batch.market_version))
        << nlohmann::json(argv).dump();
}

TEST_F(DataImportCtrlTest, CommitSuccessPushesSummaryNotification) {
    // 契约 §2.12.4：提交成功后经**既有通知通道**推一条汇总通知（各计数 + 拒绝原因分类），
    // 不新增帧、不建新表；幂等回放不是一次新提交，不得重复推送。
    const ReadyBatch batch = prepare_ready_batch();
    ASSERT_GT(batch.batch_id, 0);
    notifications_.clear();
    runner_.handler = [batch_id = batch.batch_id](const ImportCommandSpec&) {
        nlohmann::json summary = summary_counts(11, 12, 13, 14);
        summary["reject_reasons"] = nlohmann::json::array(
            {{{"code", "field_invalid"}, {"field", "contract_size"}, {"rows", 14}}});
        summary["fill_fields"] = nlohmann::json::array();
        summary["rejects"] = nlohmann::json::array();
        return FakeCommandRunner::completed(marketstore::kImportExitOk,
                                            nlohmann::json{{"batch_id", batch_id},
                                                           {"status", "committed"},
                                                           {"summary", summary},
                                                           {"committed_at", "2026-12-13T00:00:00Z"}}
                                                .dump());
    };

    const drogon::HttpResponsePtr response = commit_batch(batch);
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k200OK);
    ASSERT_EQ(notifications_.size(), 1U);
    const nlohmann::json& payload = notifications_[0];
    // 契约 notify-ui 的字段集：source / level / message / timestamp / popup。
    EXPECT_EQ(payload.value("source", ""), "dzweb");
    EXPECT_EQ(payload.value("level", ""), "info");
    EXPECT_FALSE(payload.value("popup", true));
    ASSERT_TRUE(payload.contains("timestamp"));
    EXPECT_TRUE(payload["timestamp"].is_number_integer());
    const std::string message = payload.value("message", "");
    for (const std::string fragment : {"11", "12", "13", "14", "field_invalid", "contract_size"}) {
        EXPECT_NE(message.find(fragment), std::string::npos) << message;
    }

    // 幂等回放（不再真正提交）不推通知：先把批次推进到 committed（模拟子进程的写库）。
    ASSERT_TRUE(mark_batch_committed(batch.batch_id, summary_counts(11, 12, 13, 14)));
    notifications_.clear();
    runner_.invocations.clear();
    const drogon::HttpResponsePtr replay =
        post_commit(std::to_string(batch.batch_id),
                    nlohmann::json{{"market_version", "mv1-00000000000000ff"}}.dump());
    ASSERT_NE(replay, nullptr);
    EXPECT_EQ(replay->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(notifications_.empty());
    EXPECT_TRUE(runner_.invocations.empty());
}

TEST_F(DataImportCtrlTest, CommitCommittedBatchIsIdempotent) {
    // 契约 §2.12.4：对 committed 批次重复提交是幂等（200 + 既有 summary，不 spawn）。
    const nlohmann::json summary = summary_counts(7, 8, 9, 10);
    const std::int64_t batch_id =
        insert_batch("committed", "fill_gaps", summary, nlohmann::json(), "2026-12-13T00:00:00Z");
    ASSERT_GT(batch_id, 0);
    const drogon::HttpResponsePtr response =
        post_commit(std::to_string(batch_id),
                    nlohmann::json{{"market_version", "mv1-00000000000000aa"}}.dump());
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k200OK);
    const nlohmann::json body = body_of(response);
    EXPECT_EQ(body.value("status", ""), "committed");
    expect_summary_counts(body["summary"], 7, 8, 9, 10);
    EXPECT_EQ(body.value("committed_at", ""), "2026-12-13T00:00:00Z");
    EXPECT_TRUE(runner_.invocations.empty());
}

TEST_F(DataImportCtrlTest, CommitRejectsInvalidBatchStates) {
    // 契约 §2.12.4：discarded / abandoned / failed → 400 invalid_batch_state（确定失败）。
    for (const char* status : {"discarded", "abandoned", "failed"}) {
        SCOPED_TRACE(status);
        const std::int64_t batch_id = insert_batch(status);
        ASSERT_GT(batch_id, 0);
        runner_.invocations.clear();
        const drogon::HttpResponsePtr response =
            post_commit(std::to_string(batch_id),
                        nlohmann::json{{"market_version", "mv1-00000000000000aa"}}.dump());
        expect_error(response, drogon::k400BadRequest, "invalid_batch_state",
                     "invalid batch state");
        EXPECT_TRUE(runner_.invocations.empty());
    }
}

TEST_F(DataImportCtrlTest, CommitReportsBusyForInFlightStates) {
    // 契约 §2.12.4：fetching / committing → 409 batch_busy + 当前 status + poll_after_ms。
    for (const char* status : {"fetching", "committing"}) {
        SCOPED_TRACE(status);
        const std::int64_t batch_id = insert_batch(status);
        ASSERT_GT(batch_id, 0);
        runner_.invocations.clear();
        const drogon::HttpResponsePtr response =
            post_commit(std::to_string(batch_id),
                        nlohmann::json{{"market_version", "mv1-00000000000000aa"}}.dump());
        ASSERT_NE(response, nullptr);
        EXPECT_EQ(response->getStatusCode(), drogon::k409Conflict);
        const nlohmann::json body = body_of(response);
        EXPECT_EQ(body.value("error", ""), "batch is being processed");
        EXPECT_EQ(body.value("code", ""), "batch_busy");
        EXPECT_EQ(body.value("status", ""), status);
        EXPECT_EQ(body.value("poll_after_ms", 0), 1000);
        EXPECT_FALSE(body.contains("summary"));
        EXPECT_TRUE(runner_.invocations.empty());
    }
}

TEST_F(DataImportCtrlTest, CommitRejectsStalePreview) {
    // 契约 §2.12.4：预览与当前库版本不符 → 409 preview_stale（确定失败、未写库、不 spawn）。
    const ReadyBatch batch = prepare_ready_batch();
    ASSERT_GT(batch.batch_id, 0);
    ASSERT_FALSE(batch.market_version.empty());

    // 改动行情库内容（token 必须变化；契约 §2.12.3）。
    dztrader::test::MarketInstrumentSeed seed;
    seed.instrument_id = "inst0001";
    ASSERT_EQ(dztrader::test::insert_market_instrument(market_db_path_, seed), "");

    runner_.invocations.clear();
    const drogon::HttpResponsePtr response = commit_batch(batch);
    expect_error(response, drogon::k409Conflict, "preview_stale",
                 "preview is stale, re-preview required");
    EXPECT_TRUE(runner_.invocations.empty());
    EXPECT_EQ(batch_status(batch.batch_id), "ready");
}

TEST_F(DataImportCtrlTest, CommitRejectsMalformedBody) {
    // 契约 §2.12.4：请求体非法 / 缺 market_version / 非字符串 → 400（无 code）。
    const std::int64_t batch_id = insert_batch("ready");
    ASSERT_GT(batch_id, 0);
    for (const char* body : {"not json", "[]", "{}", R"({"market_version": 5})",
                             R"({"market_version": ""})", R"({"market_version": null})"}) {
        SCOPED_TRACE(body);
        expect_bad_request(post_commit(std::to_string(batch_id), body));
    }
    EXPECT_TRUE(runner_.invocations.empty());
}

TEST_F(DataImportCtrlTest, CommitReturns404And403) {
    expect_error(
        post_commit("987654", nlohmann::json{{"market_version", "mv1-00000000000000aa"}}.dump()),
        drogon::k404NotFound, "batch_not_found", "batch not found");
    expect_error(
        post_commit("abc", nlohmann::json{{"market_version", "mv1-00000000000000aa"}}.dump()),
        drogon::k404NotFound, "batch_not_found");
    const std::int64_t batch_id = insert_batch("ready");
    ASSERT_GT(batch_id, 0);
    expect_error(post_commit(std::to_string(batch_id),
                             nlohmann::json{{"market_version", "mv1-00000000000000aa"}}.dump(),
                             std::string("regular")),
                 drogon::k403Forbidden, "admin_required", "admin required");
    EXPECT_TRUE(runner_.invocations.empty());
}

TEST_F(DataImportCtrlTest, CommitReturns503WhenMarketDbMissing) {
    // 契约 §2.12.4：提交前重算库版本，行情库不可用 → 503 store_unavailable（确定失败）。
    const ReadyBatch batch = prepare_ready_batch();
    ASSERT_GT(batch.batch_id, 0);
    ASSERT_FALSE(batch.market_version.empty());
    market_db_path_ = (dir_ / "missing_market.db").string();

    runner_.invocations.clear();
    const drogon::HttpResponsePtr response = commit_batch(batch);
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k503ServiceUnavailable);
    const nlohmann::json body = body_of(response);
    EXPECT_EQ(body.value("code", ""), "store_unavailable");
    EXPECT_EQ(body.value("reason", ""), "not_found");
    EXPECT_TRUE(runner_.invocations.empty());
}

TEST_F(DataImportCtrlTest, CommitMapsCliFailureExitCodes) {
    // 契约 §2.12.4 的错误表 + #820 的退出码词表（`import_cli_exit_codes.h`）。
    struct FailureCase {
        int exit_code;
        drogon::HttpStatusCode http_status;
        const char* code;
        const char* stderr_data;
    };
    const std::vector<FailureCase> cases = {
        {marketstore::kImportExitCommitRolledBack, drogon::k500InternalServerError,
         "commit_rolled_back", ""},
        {marketstore::kImportExitCommitUnconfirmed, drogon::k504GatewayTimeout,
         "commit_unconfirmed", ""},
        {marketstore::kImportExitBatchNotFound, drogon::k404NotFound, "batch_not_found", ""},
        {marketstore::kImportExitInvalidBatchState, drogon::k400BadRequest, "invalid_batch_state",
         ""},
        {marketstore::kImportExitPreviewStale, drogon::k409Conflict, "preview_stale", ""},
        {marketstore::kImportExitStoreUnavailable, drogon::k503ServiceUnavailable,
         "store_unavailable", "error: market db unavailable | reason=busy"},
    };
    for (const FailureCase& failure : cases) {
        SCOPED_TRACE("exit_code=" + std::to_string(failure.exit_code));
        const ReadyBatch batch = prepare_ready_batch();
        ASSERT_GT(batch.batch_id, 0);
        runner_.invocations.clear();
        runner_.handler = [failure](const ImportCommandSpec&) {
            return FakeCommandRunner::completed(failure.exit_code, {}, failure.stderr_data);
        };
        const drogon::HttpResponsePtr response = commit_batch(batch);
        expect_error(response, failure.http_status, failure.code);
        // 失败响应不得带成功语义（summary / committed_at / status=committed）。
        const nlohmann::json body = body_of(response);
        EXPECT_FALSE(body.contains("summary")) << body.dump();
        EXPECT_NE(body.value("status", ""), "committed") << body.dump();
        if (failure.exit_code == marketstore::kImportExitStoreUnavailable) {
            // CLI 已分类的原因从 stderr 的 reason= 透出（契约 §2.12.4 的 reason 词表）。
            EXPECT_EQ(body.value("reason", ""), "busy") << body.dump();
        }
        ASSERT_EQ(runner_.invocations.size(), 1U);
        ASSERT_GE(runner_.invocations[0].spec.argv.size(), 2U);
        EXPECT_EQ(runner_.invocations[0].spec.argv[1], "commit");
    }
}

TEST_F(DataImportCtrlTest, CommitReportsBusyStatusFromReadBack) {
    // 契约 §2.12.4 的 batch_busy：status 是**回读到的真实状态**（fetching|committing），
    // 不是写死的 fallback。这里模拟提交请求发出后、子进程报 busy 前批次已被别的进程推进。
    const ReadyBatch batch = prepare_ready_batch();
    ASSERT_GT(batch.batch_id, 0);
    runner_.invocations.clear();
    runner_.handler = [this, batch_id = batch.batch_id](const ImportCommandSpec&) {
        EXPECT_TRUE(set_batch_status(batch_id, "fetching"));
        return FakeCommandRunner::completed(marketstore::kImportExitBatchBusy);
    };
    const drogon::HttpResponsePtr response = commit_batch(batch);
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k409Conflict);
    const nlohmann::json body = body_of(response);
    EXPECT_EQ(body.value("code", ""), "batch_busy");
    EXPECT_EQ(body.value("status", ""), "fetching");
    EXPECT_EQ(body.value("poll_after_ms", 0), 1000);
    EXPECT_FALSE(body.contains("summary"));
    ASSERT_EQ(runner_.invocations.size(), 1U);
}

TEST_F(DataImportCtrlTest, CommitReturnsUnconfirmedForUndecidableOutcomes) {
    // 契约 §2.12.4 的两行「结果未确认」：运行器超时 → 504；子进程无退出码（StartFailed）
    // → 500；退出码不可判且回读仍非 committed → 504。三者都不得说成功。
    {
        SCOPED_TRACE("runner timeout");
        const ReadyBatch batch = prepare_ready_batch();
        ASSERT_GT(batch.batch_id, 0);
        runner_.invocations.clear();
        runner_.handler = [](const ImportCommandSpec&) { return FakeCommandRunner::timed_out(); };
        const drogon::HttpResponsePtr response = commit_batch(batch);
        ASSERT_NE(response, nullptr);
        EXPECT_EQ(response->getStatusCode(), drogon::k504GatewayTimeout);
        const nlohmann::json body = body_of(response);
        EXPECT_EQ(body.value("error", ""), "commit result unconfirmed");
        EXPECT_EQ(body.value("code", ""), "commit_unconfirmed");
        EXPECT_FALSE(body.contains("summary"));
        EXPECT_NE(body.value("status", ""), "committed");
    }
    {
        SCOPED_TRACE("start failed");
        const ReadyBatch batch = prepare_ready_batch();
        ASSERT_GT(batch.batch_id, 0);
        runner_.invocations.clear();
        runner_.handler = [](const ImportCommandSpec&) {
            return FakeCommandRunner::start_failed();
        };
        const drogon::HttpResponsePtr response = commit_batch(batch);
        ASSERT_NE(response, nullptr);
        EXPECT_EQ(response->getStatusCode(), drogon::k500InternalServerError);
        const nlohmann::json body = body_of(response);
        EXPECT_EQ(body.value("code", ""), "commit_unconfirmed");
        EXPECT_FALSE(body.contains("summary"));
        EXPECT_NE(body.value("status", ""), "committed");
    }
    {
        SCOPED_TRACE("unclassified exit code");
        const ReadyBatch batch = prepare_ready_batch();
        ASSERT_GT(batch.batch_id, 0);
        runner_.invocations.clear();
        runner_.handler = [](const ImportCommandSpec&) {
            return FakeCommandRunner::completed(1);  // 未分类内部错误
        };
        const drogon::HttpResponsePtr response = commit_batch(batch);
        ASSERT_NE(response, nullptr);
        EXPECT_EQ(response->getStatusCode(), drogon::k504GatewayTimeout);
        const nlohmann::json body = body_of(response);
        EXPECT_EQ(body.value("code", ""), "commit_unconfirmed");
        EXPECT_FALSE(body.contains("summary"));
        EXPECT_NE(body.value("status", ""), "committed");
        // 回读仍非 committed：批次不能被这次调用改写成 committed。
        EXPECT_EQ(batch_status(batch.batch_id), "ready");
    }
}

TEST_F(DataImportCtrlTest, CommitReplaysCommittedBatchWhenOutputUnparsable) {
    // 契约 §2.12.4：退出码 0 但 stdout 不可解析时回读批次定结论——已 committed → 200 回放。
    const ReadyBatch batch = prepare_ready_batch();
    ASSERT_GT(batch.batch_id, 0);
    const nlohmann::json summary = summary_counts(9, 8, 7, 6);
    runner_.invocations.clear();
    runner_.handler = [this, batch_id = batch.batch_id, summary](const ImportCommandSpec&) {
        EXPECT_TRUE(mark_batch_committed(batch_id, summary));
        return FakeCommandRunner::completed(marketstore::kImportExitOk, "not-json-output");
    };
    const drogon::HttpResponsePtr response = commit_batch(batch);
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k200OK);
    const nlohmann::json body = body_of(response);
    EXPECT_EQ(body.value("status", ""), "committed");
    expect_summary_counts(body["summary"], 9, 8, 7, 6);
    EXPECT_EQ(body.value("committed_at", ""), "2026-12-13T00:00:00Z");
    ASSERT_EQ(runner_.invocations.size(), 1U);
    ASSERT_GE(runner_.invocations[0].spec.argv.size(), 2U);
    EXPECT_EQ(runner_.invocations[0].spec.argv[1], "commit");
}

// ======================================================================
// POST /api/data-import/batches/{id}/cancel（契约 §2.12.5）
// ======================================================================

TEST_F(DataImportCtrlTest, CancelReadyBatchDiscardsStagingOnly) {
    const std::int64_t batch_id = insert_batch("ready");
    ASSERT_GT(batch_id, 0);
    ASSERT_TRUE(insert_staging_row(batch_id, "MA601"));
    ASSERT_TRUE(insert_staging_row(batch_id, "MA602"));
    ASSERT_TRUE(insert_staging_row(batch_id, "RM601"));
    dztrader::test::MarketInstrumentSeed seed;
    seed.instrument_id = "inst0001";
    ASSERT_EQ(dztrader::test::insert_market_instrument(market_db_path_, seed), "");
    const std::int64_t instruments_before = count_market_instruments();
    ASSERT_EQ(instruments_before, 1);

    runner_.handler = [batch_id](const ImportCommandSpec&) {
        return FakeCommandRunner::completed(
            marketstore::kImportExitOk,
            nlohmann::json{{"batch_id", batch_id}, {"status", "discarded"}, {"discarded_rows", 3}}
                .dump());
    };
    const drogon::HttpResponsePtr response = post_cancel(std::to_string(batch_id));
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k200OK);
    const nlohmann::json body = body_of(response);
    EXPECT_EQ(body.value("batch_id", -1), batch_id);
    EXPECT_EQ(body.value("status", ""), "discarded");
    EXPECT_EQ(body.value("discarded_rows", -1), 3);

    // 取消只删该批次暂存、合约表一行不动（契约 §2.12.5）。
    ASSERT_EQ(runner_.invocations.size(), 1U);
    const std::vector<std::string>& argv = runner_.invocations[0].spec.argv;
    ASSERT_GE(argv.size(), 2U);
    EXPECT_EQ(argv[1], "discard");
    EXPECT_TRUE(has_argv_option(argv, "--batch-id", std::to_string(batch_id)))
        << nlohmann::json(argv).dump();
    EXPECT_EQ(count_market_instruments(), instruments_before);
}

TEST_F(DataImportCtrlTest, CancelIsIdempotentForDiscardedAndAbandoned) {
    // 契约 §2.12.5：discarded / abandoned 重复取消幂等（200，实际清理行数可能为 0）。
    for (const char* status : {"discarded", "abandoned"}) {
        SCOPED_TRACE(status);
        const std::int64_t batch_id = insert_batch(status);
        ASSERT_GT(batch_id, 0);
        runner_.invocations.clear();
        // CLI 对终态批次幂等清理后透传**原状态**（discarded 仍 discarded、abandoned 仍
        // abandoned）；响应体不得被硬编码成 discarded。
        runner_.handler = [batch_id, status](const ImportCommandSpec&) {
            return FakeCommandRunner::completed(
                marketstore::kImportExitOk,
                nlohmann::json{{"batch_id", batch_id}, {"status", status}, {"discarded_rows", 0}}
                    .dump());
        };
        const drogon::HttpResponsePtr response = post_cancel(std::to_string(batch_id));
        ASSERT_NE(response, nullptr);
        EXPECT_EQ(response->getStatusCode(), drogon::k200OK);
        const nlohmann::json body = body_of(response);
        EXPECT_EQ(body.value("status", ""), status);
        EXPECT_EQ(body.value("discarded_rows", -1), 0);
        EXPECT_EQ(runner_.invocations.size(), 1U);
    }
}

TEST_F(DataImportCtrlTest, CancelRejectsCommittedBatch) {
    // 契约 §2.12.5：committed → 400 invalid_batch_state（已写入的数据不能靠取消回滚）。
    const nlohmann::json summary = summary_counts(1, 2, 3, 4);
    const std::int64_t batch_id =
        insert_batch("committed", "fill_gaps", summary, nlohmann::json(), "2026-12-13T00:00:00Z");
    ASSERT_GT(batch_id, 0);
    expect_error(post_cancel(std::to_string(batch_id)), drogon::k400BadRequest,
                 "invalid_batch_state", "invalid batch state");
    EXPECT_TRUE(runner_.invocations.empty());
}

TEST_F(DataImportCtrlTest, CancelReportsBusyForInFlightStates) {
    // 契约 §2.12.5：fetching / committing → 409 batch_busy（在途取数不提供中止）。
    for (const char* status : {"fetching", "committing"}) {
        SCOPED_TRACE(status);
        const std::int64_t batch_id = insert_batch(status);
        ASSERT_GT(batch_id, 0);
        runner_.invocations.clear();
        const drogon::HttpResponsePtr response = post_cancel(std::to_string(batch_id));
        ASSERT_NE(response, nullptr);
        EXPECT_EQ(response->getStatusCode(), drogon::k409Conflict);
        const nlohmann::json body = body_of(response);
        EXPECT_EQ(body.value("code", ""), "batch_busy");
        EXPECT_EQ(body.value("status", ""), status);
        EXPECT_EQ(body.value("poll_after_ms", 0), 1000);
        EXPECT_TRUE(runner_.invocations.empty());
    }
}

TEST_F(DataImportCtrlTest, CancelReturns404And403) {
    expect_error(post_cancel("987654"), drogon::k404NotFound, "batch_not_found", "batch not found");
    expect_error(post_cancel("abc"), drogon::k404NotFound, "batch_not_found");
    const std::int64_t batch_id = insert_batch("ready");
    ASSERT_GT(batch_id, 0);
    expect_error(post_cancel(std::to_string(batch_id), std::string("regular")),
                 drogon::k403Forbidden, "admin_required", "admin required");
    EXPECT_TRUE(runner_.invocations.empty());
}

TEST_F(DataImportCtrlTest, CancelMapsCliFailureOutcomes) {
    // 契约 §2.12.5：取消的失败语义——19 / 超时 → 500 discard_failed（结果未确认）；
    // 11 → 503 staging_unavailable；16 → 503 store_unavailable（均确定失败）。
    struct FailureCase {
        ImportCommandOutcome outcome;
        drogon::HttpStatusCode http_status;
        const char* code;
    };
    const std::vector<FailureCase> cases = {
        {FakeCommandRunner::completed(marketstore::kImportExitDiscardUnconfirmed),
         drogon::k500InternalServerError, "discard_failed"},
        {FakeCommandRunner::timed_out(), drogon::k500InternalServerError, "discard_failed"},
        {FakeCommandRunner::completed(marketstore::kImportExitStaging),
         drogon::k503ServiceUnavailable, "staging_unavailable"},
        {FakeCommandRunner::completed(marketstore::kImportExitStoreUnavailable),
         drogon::k503ServiceUnavailable, "store_unavailable"},
    };
    for (const FailureCase& failure : cases) {
        SCOPED_TRACE("http=" + std::to_string(static_cast<int>(failure.http_status)));
        const std::int64_t batch_id = insert_batch("ready");
        ASSERT_GT(batch_id, 0);
        runner_.invocations.clear();
        runner_.handler = [failure](const ImportCommandSpec&) { return failure.outcome; };
        const drogon::HttpResponsePtr response = post_cancel(std::to_string(batch_id));
        expect_error(response, failure.http_status, failure.code);
        const nlohmann::json body = body_of(response);
        // 失败响应不得带「已删除」语义。
        EXPECT_FALSE(body.contains("discarded_rows")) << body.dump();
        EXPECT_NE(body.value("status", ""), "discarded") << body.dump();
        ASSERT_EQ(runner_.invocations.size(), 1U);
        ASSERT_GE(runner_.invocations[0].spec.argv.size(), 2U);
        EXPECT_EQ(runner_.invocations[0].spec.argv[1], "discard");
    }
}

// ======================================================================
// 装配缺失（服务未注入）
// ======================================================================

TEST_F(DataImportCtrlTest, UnconfirmedCommitIsRecordedAndNextDetailReconciles) {
    // 契约 §2.12.3：「结果未确认时 batch.failure 也会有值」；§2.12.4：dzweb 在下一次读取
    // 批次详情时核对结果。子进程超时（CLI 没来得及写失败分类）时 dzweb 必须补记
    // `commit_unconfirmed`，否则读详情不会触发 gc 核对、批次卡在 committing 且无恢复路径。
    const ReadyBatch batch = prepare_ready_batch();
    ASSERT_GT(batch.batch_id, 0);
    const std::int64_t batch_id = batch.batch_id;
    runner_.handler = [this, batch_id](const ImportCommandSpec& spec) {
        if (spec.argv.size() > 1 && spec.argv[1] == "commit") {
            // 模拟 CLI 已把批次推进到 committing 后在 apply 期间被杀（来不及写 failure）。
            EXPECT_TRUE(set_batch_status(batch_id, "committing"));
            return FakeCommandRunner::timed_out();
        }
        if (spec.argv.size() > 1 && spec.argv[1] == "gc") {
            EXPECT_TRUE(mark_batch_committed(batch_id, summary_counts(3, 0, 0, 0)));
            return FakeCommandRunner::completed(marketstore::kImportExitOk, "");
        }
        return FakeCommandRunner::completed(marketstore::kImportExitOk, "");
    };

    const drogon::HttpResponsePtr response = commit_batch(batch);
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k504GatewayTimeout);
    EXPECT_EQ(body_of(response).value("code", ""), "commit_unconfirmed");

    // 下一次读详情：dzweb 应看到补记的 failure 并用 gc 核对 → 收敛为 committed。
    runner_.invocations.clear();
    const drogon::HttpResponsePtr detail = get_detail(std::to_string(batch_id));
    ASSERT_NE(detail, nullptr);
    EXPECT_EQ(detail->getStatusCode(), drogon::k200OK);
    ASSERT_EQ(runner_.invocations.size(), 1U);
    ASSERT_GE(runner_.invocations[0].spec.argv.size(), 2U);
    EXPECT_EQ(runner_.invocations[0].spec.argv[1], "gc");
    EXPECT_TRUE(
        has_argv_option(runner_.invocations[0].spec.argv, "--committing-stale-seconds", "0"));
    EXPECT_EQ(body_of(detail)["batch"].value("status", ""), "committed");
}

TEST_F(DataImportCtrlTest, FetchSuccessParsesSkippedStatsIntoBatch) {
    // #857 AC：**取数成功路径**由 dzweb 解析导入工具 stdout 的 `skipped` 并写进批次
    // （CLI 自己也会写同一列；这里证明服务端这条链路独立成立）。契约 §2.12.3 的
    // `batch.skipped` 形状 = {原因码: 行数}。
    runner_.handler = [](const ImportCommandSpec&) {
        return FakeCommandRunner::completed(
            marketstore::kImportExitOk,
            R"({"batch_id":1,"status":"ready","staged_rows":0,)"
            R"("skipped":{"virtual_contract":659,"unsupported_exchange":3}})");
    };
    const drogon::HttpResponsePtr created = post_create(base_create_body().dump());
    ASSERT_NE(created, nullptr);
    ASSERT_EQ(created->getStatusCode(), drogon::k202Accepted);
    const std::int64_t batch_id = body_of(created).value("batch_id", -1);
    ASSERT_GT(batch_id, 0);

    // 落库（oracle：独立读平台库列，不是读接口自报）。
    const std::string stored = query_platform_scalar(
        "SELECT skipped_json FROM data_import_batches WHERE batch_id = ?;", batch_id);
    const marketstore::ImportSkipCounts expected = {
        {"virtual_contract", 659},
        {"unsupported_exchange", 3},
    };
    EXPECT_EQ(marketstore::instrument_import_skipped_from_text(stored), expected);

    // 真实子进程会自己把批次置 ready；假 runner 不写库，这里补推状态后读详情。
    ASSERT_TRUE(set_batch_status(batch_id, "ready"));
    const drogon::HttpResponsePtr detail = get_detail(std::to_string(batch_id));
    ASSERT_NE(detail, nullptr);
    ASSERT_EQ(detail->getStatusCode(), drogon::k200OK);
    const nlohmann::json body = body_of(detail);
    ASSERT_TRUE(body["batch"].contains("skipped")) << body.dump();
    EXPECT_EQ(body["batch"]["skipped"], marketstore::instrument_import_skipped_json(expected));
    // 0 行批次（暂存空）：preview 四个计数全 0，同时 batch.skipped 非空——界面据此说明
    // 「跳过导致」而不是「提供商没有数据」（契约 §2.12.3）。
    ASSERT_TRUE(body.contains("preview")) << body.dump();
    EXPECT_EQ(body["preview"].value<std::int64_t>("insert", -1), 0);
    EXPECT_EQ(body["preview"].value<std::int64_t>("reject", -1), 0);
}

TEST_F(DataImportCtrlTest, FetchSuccessWithoutSkippedOmitsBatchSkippedKey) {
    // 契约 §2.12.3：无跳过 = **省略** `batch.skipped`（不写 `{}` / `null`）。stdout 里的
    // 词表外 token / 0 行项也不是跳过（词表闭合，不得落入兜底码）——整批都无效时列写 NULL。
    runner_.handler = [](const ImportCommandSpec&) {
        return FakeCommandRunner::completed(
            marketstore::kImportExitOk,
            R"({"batch_id":1,"status":"ready","skipped":{"unmapped":7,"virtual_contract":0}})");
    };
    const drogon::HttpResponsePtr created = post_create(base_create_body().dump());
    ASSERT_NE(created, nullptr);
    ASSERT_EQ(created->getStatusCode(), drogon::k202Accepted);
    const std::int64_t batch_id = body_of(created).value("batch_id", -1);
    ASSERT_GT(batch_id, 0);

    EXPECT_EQ(
        query_platform_scalar("SELECT COALESCE(skipped_json, '<null>') FROM data_import_batches "
                              "WHERE batch_id = ?;",
                              batch_id),
        "<null>");
    ASSERT_TRUE(set_batch_status(batch_id, "ready"));
    const drogon::HttpResponsePtr detail = get_detail(std::to_string(batch_id));
    ASSERT_NE(detail, nullptr);
    ASSERT_EQ(detail->getStatusCode(), drogon::k200OK);
    const nlohmann::json batch = body_of(detail)["batch"];
    EXPECT_FALSE(batch.contains("skipped")) << "无跳过时必须省略键（不是 {} / null）";
}

TEST_F(DataImportCtrlTest, FetchFailureExitCodesAreClassifiedOnBatch) {
    // 契约 §2.12.3 的 fetch 侧失败分类：子进程退出码 → batch.failure.code（取数失败路径
    // 由 dzweb 在 completion 里补记；成功路径由 CLI 自己写 ready）。
    struct FailureCase {
        int exit_code;
        const char* code;
        bool retryable;
    };
    const FailureCase cases[] = {
        {marketstore::kImportExitInvalidCredentials, "invalid_credentials", false},
        {marketstore::kImportExitNoDataPermission, "no_data_permission", false},
        {marketstore::kImportExitScopeExceeded, "scope_exceeded", false},
        {marketstore::kImportExitProviderTransient, "rate_limited", true},
        {marketstore::kImportExitProviderError, "provider_error", false},
        {marketstore::kImportExitTimeout, "provider_unreachable", false},
        {marketstore::kImportExitInternal, "internal_error", false},
    };
    for (const FailureCase& expected : cases) {
        SCOPED_TRACE(expected.code);
        runner_.handler = [expected](const ImportCommandSpec&) {
            return FakeCommandRunner::completed(expected.exit_code);
        };
        const drogon::HttpResponsePtr created = post_create(base_create_body().dump());
        ASSERT_NE(created, nullptr);
        ASSERT_EQ(created->getStatusCode(), drogon::k202Accepted);
        const std::int64_t batch_id = body_of(created).value("batch_id", -1);
        ASSERT_GT(batch_id, 0);
        const drogon::HttpResponsePtr detail = get_detail(std::to_string(batch_id));
        ASSERT_NE(detail, nullptr);
        ASSERT_EQ(detail->getStatusCode(), drogon::k200OK);
        const nlohmann::json body = body_of(detail);
        EXPECT_EQ(body["batch"].value("status", ""), "failed");
        ASSERT_TRUE(body["batch"]["failure"].is_object()) << body.dump();
        EXPECT_EQ(body["batch"]["failure"].value("code", ""), expected.code);
        EXPECT_EQ(body["batch"]["failure"].value("retryable", !expected.retryable),
                  expected.retryable);
    }
    // 运行器超时（子进程被终止、没有退出码）同样要留下可追溯分类。
    runner_.handler = [](const ImportCommandSpec&) { return FakeCommandRunner::timed_out(); };
    const drogon::HttpResponsePtr created = post_create(base_create_body().dump());
    ASSERT_NE(created, nullptr);
    ASSERT_EQ(created->getStatusCode(), drogon::k202Accepted);
    const std::int64_t batch_id = body_of(created).value("batch_id", -1);
    const drogon::HttpResponsePtr detail = get_detail(std::to_string(batch_id));
    ASSERT_NE(detail, nullptr);
    EXPECT_EQ(body_of(detail)["batch"].value("status", ""), "failed");
    EXPECT_EQ(body_of(detail)["batch"]["failure"].value("code", ""), "internal_error");
}

TEST_F(DataImportCtrlTest, RunnerStoppedFailsDeterministically) {
    // ProcessRunner 已停止（关停窗口）：命令不会被提交，必须按「未发生 / 未确认」的确定形态
    // 回落，不得静默成功（create → 502 且批次行置 failed；commit → 500 unconfirmed；
    // cancel → 500 discard_failed）。
    auto stopped_service = std::make_shared<DataImportService>(
        service_options(),
        [](ImportCommandSpec, ImportCommandCompletion) { return std::uint64_t{0}; });
    DataImportCtrl stopped_ctrl(repo_, stopped_service);

    auto invoke_create = [this, &stopped_ctrl](const std::string& body) {
        drogon::HttpResponsePtr captured;
        stopped_ctrl.post_create_batch(
            make_request(drogon::Post, "/api/data-import/batches", body, std::string("admin")),
            [&captured](const drogon::HttpResponsePtr& response) { captured = response; });
        return captured;
    };
    const drogon::HttpResponsePtr created = invoke_create(base_create_body().dump());
    ASSERT_NE(created, nullptr);
    EXPECT_EQ(created->getStatusCode(), drogon::k502BadGateway);
    EXPECT_EQ(body_of(created).value("code", ""), "provider_spawn_failed");
    // 批次行已落库并置 failed（可追溯，不依赖响应体里的 batch_id）。
    const drogon::HttpResponsePtr list = get_list();
    ASSERT_NE(list, nullptr);
    ASSERT_EQ(list->getStatusCode(), drogon::k200OK);
    ASSERT_GE(body_of(list)["batches"].size(), 1U);
    EXPECT_EQ(body_of(list)["batches"][0].value("status", ""), "failed");

    // commit：runner 停 → 无退出码的不可判形态 → 500 commit_unconfirmed（没说成功）。
    const ReadyBatch batch = prepare_ready_batch();
    drogon::HttpResponsePtr commit_captured;
    stopped_ctrl.post_commit(
        make_request(
            drogon::Post, "/api/data-import/batches/" + std::to_string(batch.batch_id) + "/commit",
            nlohmann::json{{"market_version", batch.market_version}}.dump(), std::string("admin")),
        [&commit_captured](const drogon::HttpResponsePtr& response) { commit_captured = response; },
        std::to_string(batch.batch_id));
    ASSERT_NE(commit_captured, nullptr);
    EXPECT_EQ(commit_captured->getStatusCode(), drogon::k500InternalServerError);
    EXPECT_EQ(body_of(commit_captured).value("code", ""), "commit_unconfirmed");

    // cancel：runner 停 → 暂存是否清干净未知 → 500 discard_failed。
    const ReadyBatch cancel_batch = prepare_ready_batch("MA602");
    drogon::HttpResponsePtr cancel_captured;
    stopped_ctrl.post_cancel(
        make_request(
            drogon::Post,
            "/api/data-import/batches/" + std::to_string(cancel_batch.batch_id) + "/cancel", {},
            std::string("admin")),
        [&cancel_captured](const drogon::HttpResponsePtr& response) { cancel_captured = response; },
        std::to_string(cancel_batch.batch_id));
    ASSERT_NE(cancel_captured, nullptr);
    EXPECT_EQ(cancel_captured->getStatusCode(), drogon::k500InternalServerError);
    EXPECT_EQ(body_of(cancel_captured).value("code", ""), "discard_failed");
}

TEST_F(DataImportCtrlTest, EndpointsReturn500WhenServiceNotWired) {
    // 契约未覆盖的装配错误：服务未注入是服务端错误（500），不得降级成成功。
    auto unwired = std::make_shared<DataImportCtrl>(repo_, nullptr);
    const auto expect_import_failed = [](const drogon::HttpResponsePtr& response) {
        ASSERT_NE(response, nullptr);
        EXPECT_EQ(response->getStatusCode(), drogon::k500InternalServerError);
        const nlohmann::json body = nlohmann::json::parse(response->getBody());
        EXPECT_EQ(body.value("error", ""), "import failed");
        EXPECT_FALSE(body.contains("code"));
    };
    {
        drogon::HttpResponsePtr captured;
        unwired->post_create_batch(
            make_request(drogon::Post, "/api/data-import/batches", "{}", std::string("admin")),
            [&captured](const drogon::HttpResponsePtr& response) { captured = response; });
        expect_import_failed(captured);
    }
    {
        drogon::HttpResponsePtr captured;
        unwired->get_batches(
            make_request(drogon::Get, "/api/data-import/batches", {}, std::string("admin")),
            [&captured](const drogon::HttpResponsePtr& response) { captured = response; });
        expect_import_failed(captured);
    }
    {
        drogon::HttpResponsePtr captured;
        unwired->get_batch(
            make_request(drogon::Get, "/api/data-import/batches/1", {}, std::string("admin")),
            [&captured](const drogon::HttpResponsePtr& response) { captured = response; }, "1");
        expect_import_failed(captured);
    }
    {
        drogon::HttpResponsePtr captured;
        unwired->post_commit(
            make_request(drogon::Post, "/api/data-import/batches/1/commit", "{}",
                         std::string("admin")),
            [&captured](const drogon::HttpResponsePtr& response) { captured = response; }, "1");
        expect_import_failed(captured);
    }
    {
        drogon::HttpResponsePtr captured;
        unwired->post_cancel(
            make_request(drogon::Post, "/api/data-import/batches/1/cancel", {},
                         std::string("admin")),
            [&captured](const drogon::HttpResponsePtr& response) { captured = response; }, "1");
        expect_import_failed(captured);
    }
}

// ======================================================================
// 批次属主与可见性（契约 §2.12「批次属主与可见性（#838）」）
// ======================================================================

TEST_F(DataImportCtrlTest, ListOnlyReturnsOwnBatchesAndFiltersBeforeLimit) {
    // A(admin) 两个批次、B(admin2) 一个批次；列表按当前用户过滤，`limit` 在过滤之后生效
    // （契约 §2.12.3：不泄露他人批次的存在与 ID）。
    const std::int64_t a_older = insert_batch("failed");
    const std::int64_t a_newer = insert_batch("ready");
    const std::int64_t b_own = insert_batch("failed", "fill_gaps", nlohmann::json(),
                                            nlohmann::json(), std::string(), "admin2");
    ASSERT_GT(a_older, 0);
    ASSERT_GT(a_newer, a_older);
    ASSERT_GT(b_own, a_newer);

    const nlohmann::json a_all = body_of(get_list({}, std::string("admin")));
    ASSERT_EQ(a_all["batches"].size(), 2U) << a_all.dump();
    EXPECT_EQ(a_all["batches"][0]["batch_id"].get<std::int64_t>(), a_newer);
    EXPECT_EQ(a_all["batches"][1]["batch_id"].get<std::int64_t>(), a_older);

    // limit=1：先按属主过滤出 A 的两个，再取最新一个（B 的批次不得占掉名额）。
    const nlohmann::json a_limited = body_of(get_list("1", std::string("admin")));
    ASSERT_EQ(a_limited["batches"].size(), 1U) << a_limited.dump();
    EXPECT_EQ(a_limited["batches"][0]["batch_id"].get<std::int64_t>(), a_newer);

    const nlohmann::json b_all = body_of(get_list({}, std::string("admin2")));
    ASSERT_EQ(b_all["batches"].size(), 1U) << b_all.dump();
    EXPECT_EQ(b_all["batches"][0]["batch_id"].get<std::int64_t>(), b_own);
}

TEST_F(DataImportCtrlTest, NonOwnerDetailIsForbiddenBeforePreviewAndReconcile) {
    // ready 批次：B 拿不到详情 / 预览（判定先于预览重算，不 spawn 任何子进程）。
    const std::int64_t ready_id = insert_batch("ready");
    ASSERT_GT(ready_id, 0);
    ASSERT_TRUE(insert_staging_row(ready_id, "MA601"));
    runner_.invocations.clear();
    const drogon::HttpResponsePtr forbidden =
        get_detail(std::to_string(ready_id), std::string("admin2"));
    expect_error(forbidden, drogon::k403Forbidden, "batch_not_owned", "batch not owned");
    EXPECT_FALSE(body_of(forbidden).contains("preview")) << body_of(forbidden).dump();
    EXPECT_TRUE(runner_.invocations.empty());

    // 「结果未确认」批次：B 的详情同样 403，且判定先于核对 —— gc 不得被 spawn。
    const std::int64_t unconfirmed =
        insert_batch("committing", "fill_gaps", nlohmann::json(),
                     nlohmann::json{{"code", "commit_unconfirmed"}, {"message", "timeout"}});
    ASSERT_GT(unconfirmed, 0);
    expect_error(get_detail(std::to_string(unconfirmed), std::string("admin2")),
                 drogon::k403Forbidden, "batch_not_owned", "batch not owned");
    EXPECT_TRUE(runner_.invocations.empty()) << "非属主详情不得触发结果核对子进程";

    // A（属主）仍可读，ready 批次照常带 preview。
    const drogon::HttpResponsePtr own_detail = get_detail(std::to_string(ready_id));
    ASSERT_NE(own_detail, nullptr);
    EXPECT_EQ(own_detail->getStatusCode(), drogon::k200OK);
    const nlohmann::json own_body = body_of(own_detail);
    EXPECT_TRUE(own_body.contains("preview"));
    // created_by 是服务端内部字段，不出现在任何 REST 响应投影里（契约 §2.12 属主段）。
    EXPECT_FALSE(own_body["batch"].contains("created_by")) << own_body.dump();
}

TEST_F(DataImportCtrlTest, NonOwnerCommitAndCancelAreForbiddenWithoutSpawning) {
    const ReadyBatch batch = prepare_ready_batch();
    ASSERT_GT(batch.batch_id, 0);
    ASSERT_FALSE(batch.market_version.empty());
    const std::string id_text = std::to_string(batch.batch_id);
    runner_.invocations.clear();

    // B 提交：403 batch_not_owned，且不 spawn、状态不变（契约 §2.12.4 判序）。
    expect_error(
        post_commit(id_text, nlohmann::json{{"market_version", batch.market_version}}.dump(),
                    std::string("admin2")),
        drogon::k403Forbidden, "batch_not_owned", "batch not owned");
    // B 取消：同样 403，不 spawn、不删暂存（契约 §2.12.5 判序）。
    expect_error(post_cancel(id_text, std::string("admin2")), drogon::k403Forbidden,
                 "batch_not_owned", "batch not owned");
    EXPECT_TRUE(runner_.invocations.empty()) << "非属主的提交 / 取消不得触发子进程";
    EXPECT_EQ(batch_status(batch.batch_id), "ready") << "非属主操作不得推进状态机";

    // A（属主）仍可提交：证明 403 来自属主边界而不是端点坏了。
    runner_.handler = [batch_id = batch.batch_id](const ImportCommandSpec&) {
        return FakeCommandRunner::completed(marketstore::kImportExitOk,
                                            nlohmann::json{{"batch_id", batch_id},
                                                           {"status", "committed"},
                                                           {"summary", summary_counts(1, 0, 0, 0)},
                                                           {"committed_at", "2026-12-13T00:00:00Z"}}
                                                .dump());
    };
    const drogon::HttpResponsePtr committed = commit_batch(batch);
    ASSERT_NE(committed, nullptr);
    EXPECT_EQ(committed->getStatusCode(), drogon::k200OK);
    ASSERT_EQ(runner_.invocations.size(), 1U);
    ASSERT_GE(runner_.invocations[0].spec.argv.size(), 2U);
    EXPECT_EQ(runner_.invocations[0].spec.argv[1], "commit");
}

TEST_F(DataImportCtrlTest, OwnershipCheckPrecedesStateMachine) {
    // 契约 §2.12.4 / §2.12.5：属主判定**先于**状态判定 —— B 对 A 的 discarded 批次提交 / 取消
    // 必须仍是 403 batch_not_owned，而不是 400 invalid_batch_state（不泄露批次状态）。
    const std::int64_t discarded = insert_batch("discarded");
    ASSERT_GT(discarded, 0);
    const std::string id_text = std::to_string(discarded);
    runner_.invocations.clear();
    expect_error(
        post_commit(id_text, nlohmann::json{{"market_version", "mv1-00000000000000aa"}}.dump(),
                    std::string("admin2")),
        drogon::k403Forbidden, "batch_not_owned", "batch not owned");
    expect_error(post_cancel(id_text, std::string("admin2")), drogon::k403Forbidden,
                 "batch_not_owned", "batch not owned");
    EXPECT_TRUE(runner_.invocations.empty());
}

TEST_F(DataImportCtrlTest, LegacyBatchWithoutOwnerIsInvisibleAndForbidden) {
    // CLI 直接创建 / #838 之前的遗留批次：created_by 列为 NULL。契约 §2.12：NULL 不等于
    // 「所有人可用」——对所有 REST 用户不可见、不可操作（与「属主是别人」同一个 403）。
    const std::int64_t legacy = insert_batch("ready", "fill_gaps", nlohmann::json(),
                                             nlohmann::json(), std::string(), std::string());
    ASSERT_GT(legacy, 0);
    ASSERT_TRUE(insert_staging_row(legacy, "MA601"));
    // oracle：列确实是 NULL（不是空串）。
    EXPECT_EQ(
        query_platform_scalar("SELECT COALESCE(created_by, '<null>') FROM data_import_batches "
                              "WHERE batch_id = ?;",
                              legacy),
        "<null>");

    const std::string id_text = std::to_string(legacy);
    for (const char* user : {"admin", "admin2", "regular"}) {
        SCOPED_TRACE(user);
        const drogon::HttpResponsePtr list = get_list({}, std::string(user));
        ASSERT_NE(list, nullptr);
        EXPECT_EQ(list->getStatusCode(), drogon::k200OK);
        EXPECT_TRUE(body_of(list)["batches"].empty()) << "无属主批次不得出现在任何用户列表";
        expect_error(get_detail(id_text, std::string(user)), drogon::k403Forbidden,
                     "batch_not_owned", "batch not owned");
    }
    runner_.invocations.clear();
    expect_error(
        post_commit(id_text, nlohmann::json{{"market_version", "mv1-00000000000000aa"}}.dump(),
                    std::string("admin")),
        drogon::k403Forbidden, "batch_not_owned", "batch not owned");
    expect_error(post_cancel(id_text, std::string("admin")), drogon::k403Forbidden,
                 "batch_not_owned", "batch not owned");
    EXPECT_TRUE(runner_.invocations.empty());

    // 对照：A 自己的批次仍在自己的列表里（过滤不是「全空」）。
    ASSERT_GT(insert_batch("failed"), 0);
    EXPECT_EQ(body_of(get_list({}, std::string("admin")))["batches"].size(), 1U);
}

TEST_F(DataImportCtrlTest, OwnerComparisonIsByteExact) {
    // 契约 §2.12：属主比较是字节相等（不做大小写折叠 / 别名归一）。
    const std::int64_t batch_id = insert_batch("failed", "fill_gaps", nlohmann::json(),
                                               nlohmann::json(), std::string(), "Admin");
    ASSERT_GT(batch_id, 0);
    const std::string id_text = std::to_string(batch_id);
    expect_error(get_detail(id_text, std::string("admin")), drogon::k403Forbidden,
                 "batch_not_owned", "batch not owned");
    const drogon::HttpResponsePtr own_detail = get_detail(id_text, std::string("Admin"));
    ASSERT_NE(own_detail, nullptr);
    EXPECT_EQ(own_detail->getStatusCode(), drogon::k200OK);
}

}  // namespace
}  // namespace dztrader::webui
