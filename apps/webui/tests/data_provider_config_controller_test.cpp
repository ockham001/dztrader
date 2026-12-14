/**
 * @file data_provider_config_controller_test.cpp
 * @brief 提供商配置 REST 端点（《帧契约：rest》§2.12.1；#822）：GET/PUT
 *        `/api/data-import/providers` 的权限、响应形状、脱敏、字段级 merge、校验与失败语义。
 *
 * 真 handler 直调 + 捕获响应（与 `data_import_controller_test` / `data_browser_controller_test`
 * 同型）：真临时 `platform.db`（`init_database` 建库、`Repository` 做 admin 判定）+ 真临时
 * `configs/` 目录 + 真配置模块（`libs/platform` 是唯一读写实现，测试不用任何替身），
 * 因此不启动外部进程、不睡眠、可重复。
 *
 * 本文件钉**契约**（期望值来自 §2.12.1 与 issue #851 的 AC），不按实现写期望：
 * - GET 仅 admin（403 `admin_required`）；响应含目录字段 + 三档 `status`
 *   （`configured` / `unconfigured` / `corrupt`，服务端事实，旧布尔字段 `configured` 已删除）
 *   + 脱敏 `config` + `config_error`；token 明文绝不出现在响应里；配置文件缺失时自愈生成
 *   默认值；配置损坏 → 200 + 该条目 `status=corrupt`（不回落默认值），不再整体 500。
 * - PUT 仅 admin；字段级 merge；`token` 缺失/空串/`"****"` 保留旧值；非法 provider → 400
 *   `invalid_provider`；类型/长度/值非法 → 400 无 code；读写失败 → 500
 *   `provider_config_failed`（确定失败，旧配置不变）；成功回读脱敏 + `status=configured`。
 */
#include "data_import_controller.h"
#include "data_import_service.h"
#include "db_init.h"
#include "repository.h"
#include "test_temp_dir.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <dztrader/platform/data_provider_config.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace dztrader::webui {
namespace {

using dztrader::platform::data_provider_config_path;
using dztrader::platform::DataProviderConfig;
using dztrader::platform::kDataProviderIdGm;
using dztrader::platform::kDataProviderTokenMask;
using dztrader::platform::load_or_create_data_provider_config;
using dztrader::platform::save_data_provider_config;

/// 读文件全文（断言落盘内容用；不经被测模块，避免用实现验证实现）
std::string read_file_text(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return std::string{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

/// 写文件全文（构造非法配置现场用）
void write_file_text(const std::filesystem::path& path, std::string_view text) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(text.data(), static_cast<std::streamsize>(text.size()));
}

/// 契约错误体的断言 helper（与 `data_import_controller_test` 同口径）
void expect_error(const drogon::HttpResponsePtr& response,
                  drogon::HttpStatusCode status,
                  std::string_view code,
                  std::string_view error = {}) {
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), status);
    const nlohmann::json body = nlohmann::json::parse(response->getBody());
    EXPECT_EQ(body.value("code", std::string{}), std::string(code));
    if (!error.empty()) {
        EXPECT_EQ(body.value("error", std::string{}), std::string(error));
    }
}

/// 400 无 code 的形态（契约 §2.12.1：类型 / 长度 / 校验失败不带机器码）
void expect_bad_request(const drogon::HttpResponsePtr& response) {
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k400BadRequest);
    const nlohmann::json body = nlohmann::json::parse(response->getBody());
    EXPECT_EQ(body.value("error", std::string{}), "bad request");
    EXPECT_FALSE(body.contains("code"));
}

/// PUT 200 的契约形状（契约 §2.12.1）：`{"ok":true,"config":{…},"status":"configured"}`
/// ——保存校验保证 token 非空 + endpoint 合法，故成功保存后状态恒为 configured；回读的
/// config 与 GET 同一脱敏口径，请求里的明文 token 不得出现在响应任何位置。
void expect_put_success(const drogon::HttpResponsePtr& response, std::string_view plaintext_token) {
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(response->getBody().find(std::string(plaintext_token)), std::string::npos);
    const nlohmann::json body = nlohmann::json::parse(response->getBody());
    EXPECT_TRUE(body.value("ok", false));
    EXPECT_EQ(body.value("status", std::string{}), "configured");
    EXPECT_EQ(body.at("config").value("token", std::string{}), std::string(kDataProviderTokenMask));
}

class DataProviderConfigCtrlTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::string platform_db_path_;
    std::filesystem::path configs_dir_;

    std::shared_ptr<Repository> repo_;
    std::shared_ptr<DataImportService> service_;
    std::shared_ptr<DataImportCtrl> ctrl_;

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_data_provider_config_controller_test");
        std::filesystem::create_directories(dir_);

        // 真 platform.db：与 dzweb 启动同一条建库路径（Repository / admin 判定要真表）
        platform_db_path_ = (dir_ / "platform.db").string();
        sqlite3* db = nullptr;
        init_database(platform_db_path_, db);
        ASSERT_NE(db, nullptr);
        sqlite3_close(db);

        configs_dir_ = dir_ / "configs";

        repo_ = std::make_shared<Repository>(dir_ / "platform.db");
        repo_->create_user("admin", "Administrator", "admin@test.com", "pass", "admin");
        repo_->create_user("regular", "Regular User", "reg@test.com", "pass", "user");

        rebuild_controller();
    }

    void TearDown() override {
        ctrl_.reset();
        service_.reset();
        repo_.reset();
        std::error_code error_code;
        std::filesystem::remove_all(dir_, error_code);
    }

    DataImportServiceOptions service_options() const {
        DataImportServiceOptions options;
        options.platform_db_path = [this]() { return platform_db_path_; };
        // 提供商配置端点不碰行情库；路径仍需可构造（服务只在批次详情的预览路径使用它）
        options.market_db_path = [this]() { return (dir_ / "market.db").string(); };
        options.configs_dir = configs_dir_;
        options.provider_executable = dir_ / "dzdp_gm";
        return options;
    }

    /// 提供商配置端点不 spawn 任何子进程；提交器返回 0（未装配）即可。
    void rebuild_controller() {
        service_ = std::make_shared<DataImportService>(
            service_options(),
            [](ImportCommandSpec, ImportCommandCompletion) -> std::uint64_t { return 0; });
        ctrl_ = std::make_shared<DataImportCtrl>(repo_, service_);
    }

    std::filesystem::path config_path() const { return data_provider_config_path(configs_dir_); }

    void seed_config(const std::string& token,
                     const std::string& endpoint = "192.168.0.20:7001",
                     bool enabled = true) {
        DataProviderConfig config;
        config.provider = std::string(kDataProviderIdGm);
        config.enabled = enabled;
        config.endpoint = endpoint;
        config.token = token;
        save_data_provider_config(config_path(), config);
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

    drogon::HttpResponsePtr get_providers(std::optional<std::string> user = std::string("admin")) {
        drogon::HttpResponsePtr captured;
        ctrl_->get_providers(
            make_request(drogon::Get, "/api/data-import/providers", {}, std::move(user)),
            [&captured](const drogon::HttpResponsePtr& response) { captured = response; });
        return captured;
    }

    drogon::HttpResponsePtr put_provider(const std::string& provider,
                                         const std::string& body,
                                         std::optional<std::string> user = std::string("admin")) {
        drogon::HttpResponsePtr captured;
        ctrl_->put_provider(
            make_request(drogon::Put, "/api/data-import/providers/" + provider, body,
                         std::move(user)),
            [&captured](const drogon::HttpResponsePtr& response) { captured = response; },
            provider);
        return captured;
    }
};

// ===== GET /api/data-import/providers =====

TEST_F(DataProviderConfigCtrlTest, GetProvidersRejectsNonAdmin) {
    seed_config("secret-token");
    expect_error(get_providers("regular"), drogon::k403Forbidden, "admin_required",
                 "admin required");
    // 未认证（无 user_id attribute）同样 403：配置读仅 admin
    expect_error(get_providers(std::nullopt), drogon::k403Forbidden, "admin_required");
}

TEST_F(DataProviderConfigCtrlTest, GetProvidersReturnsCatalogAndMaskedConfig) {
    seed_config("secret-token-822");
    const drogon::HttpResponsePtr response = get_providers();
    ASSERT_NE(response, nullptr);
    ASSERT_EQ(response->getStatusCode(), drogon::k200OK);

    // 明文 token 不得出现在响应任何位置（含转义形态）
    EXPECT_EQ(response->getBody().find("secret-token-822"), std::string::npos);

    const nlohmann::json body = body_of(response);
    ASSERT_TRUE(body.contains("providers"));
    ASSERT_TRUE(body.at("providers").is_array());
    ASSERT_EQ(body.at("providers").size(), 1u);  // v1 只有 gm（契约 §2.12.1）

    const nlohmann::json& provider = body.at("providers").at(0);
    EXPECT_EQ(provider.value("id", std::string{}), "gm");
    EXPECT_EQ(provider.value("name", std::string{}), "掘金量化");
    // status 是服务端下发的事实（契约 §2.12.1）：精确字符串，且旧布尔字段已删除
    EXPECT_EQ(provider.value("status", std::string{}), "configured");
    EXPECT_FALSE(provider.contains("configured"));
    EXPECT_TRUE(provider.at("config_error").is_null());
    EXPECT_TRUE(provider.at("sdk_version").is_null());

    // config 投影：只有 token + endpoint，token 恒为脱敏占位符
    const nlohmann::json& config = provider.at("config");
    ASSERT_TRUE(config.is_object());
    EXPECT_EQ(config.size(), 2u);
    EXPECT_EQ(config.value("token", std::string{}), std::string(kDataProviderTokenMask));
    EXPECT_EQ(config.value("endpoint", std::string{}), "192.168.0.20:7001");
    EXPECT_FALSE(config.contains("provider"));
    EXPECT_FALSE(config.contains("enabled"));

    const nlohmann::json& product_classes = provider.at("product_classes");
    // 契约 rest §2.12.1 / instrument §6：请求品类 = 五个家族 token（不含行级细分）
    ASSERT_EQ(product_classes.size(), 5u);
    const std::string expected_product_classes[] = {"futures", "option", "equity", "fund", "bond"};
    for (std::size_t index = 0; index < 5; ++index) {
        EXPECT_EQ(product_classes.at(index).get<std::string>(), expected_product_classes[index]);
    }

    // 禁用品类：本期不导入的两个家族，原因只陈述真实原因（旧文案「没有合约语义字段」
    // 已被 #843 真机探针推翻，不得复活）。
    const nlohmann::json& disabled = provider.at("disabled_product_classes");
    ASSERT_EQ(disabled.size(), 2u);
    EXPECT_EQ(disabled.at(0).value("id", std::string{}), "index");
    EXPECT_EQ(disabled.at(0).value("reason", std::string{}), "not imported in this release");
    EXPECT_EQ(disabled.at(1).value("id", std::string{}), "concept");
    EXPECT_EQ(disabled.at(1).value("reason", std::string{}), "no matching product class value");

    // 交易所：契约 rest §2.12.1 = 平台注册表 9 家（国内六所 + SSE / SZSE / BSE）
    const nlohmann::json& exchanges = provider.at("exchanges");
    ASSERT_EQ(exchanges.size(), 9u);
    for (const char* expected :
         {"SHFE", "INE", "CFFEX", "DCE", "CZCE", "GFEX", "SSE", "SZSE", "BSE"}) {
        EXPECT_NE(std::find(exchanges.begin(), exchanges.end(), expected), exchanges.end())
            << expected;
    }
    const nlohmann::json& scopes = provider.at("scopes");
    ASSERT_EQ(scopes.size(), 2u);
    const nlohmann::json& modes = provider.at("modes");
    ASSERT_EQ(modes.size(), 2u);
}

TEST_F(DataProviderConfigCtrlTest, GetProvidersUnconfiguredHasNullConfig) {
    // 文件缺失：模块自愈生成默认值（AGENTS §一.6），响应为「未配置」
    ASSERT_FALSE(std::filesystem::exists(config_path()));
    const drogon::HttpResponsePtr response = get_providers();
    ASSERT_NE(response, nullptr);
    ASSERT_EQ(response->getStatusCode(), drogon::k200OK);
    const nlohmann::json provider = body_of(response).at("providers").at(0);
    EXPECT_EQ(provider.value("status", std::string{}), "unconfigured");
    EXPECT_TRUE(provider.at("config").is_null());
    EXPECT_TRUE(provider.at("config_error").is_null());

    // 自愈落盘：文件已存在且内容是默认值（仓库无模板文件）
    ASSERT_TRUE(std::filesystem::exists(config_path()));
    const DataProviderConfig persisted = load_or_create_data_provider_config(config_path());
    EXPECT_EQ(persisted.provider, std::string(kDataProviderIdGm));
    EXPECT_TRUE(persisted.enabled);
    EXPECT_TRUE(persisted.endpoint.empty());
    EXPECT_TRUE(persisted.token.empty());
}

TEST_F(DataProviderConfigCtrlTest, GetProvidersReportsCorruptConfig) {
    std::filesystem::create_directories(configs_dir_);
    // 损坏的 token 行（缺右花括号）：响应与日志都不得把明文片段带出去
    write_file_text(config_path(), R"({"provider":"gm","token":"leaky-token-822")");
    const std::string corrupt_bytes = read_file_text(config_path());

    const drogon::HttpResponsePtr response = get_providers();
    ASSERT_NE(response, nullptr);
    // 配置损坏不再是端点级失败：整页仍可用于查看其它提供商与定位原因（契约 §2.12.1）
    ASSERT_EQ(response->getStatusCode(), drogon::k200OK);
    // 判别力断言：响应体内不得出现损坏文件里的明文片段（实现若把 parse 错误原文带出即红）
    EXPECT_EQ(response->getBody().find("leaky-token-822"), std::string::npos);

    const nlohmann::json body = body_of(response);
    ASSERT_TRUE(body.at("providers").is_array());
    ASSERT_EQ(body.at("providers").size(), 1u);
    const nlohmann::json& provider = body.at("providers").at(0);
    EXPECT_EQ(provider.value("id", std::string{}), "gm");
    EXPECT_EQ(provider.value("status", std::string{}), "corrupt");
    EXPECT_TRUE(provider.at("config").is_null());
    // config_error 保留可定位信息：配置文件路径 + 解析原因，且不含 token 明文
    const std::string config_error = provider.value("config_error", std::string{});
    EXPECT_NE(config_error.find("json_parse_failed"), std::string::npos);
    EXPECT_NE(config_error.find("dzdp_gm.json"), std::string::npos);
    EXPECT_EQ(config_error.find("leaky-token-822"), std::string::npos);

    // 损坏文件字节保持不变：不得被默认值覆盖（否则损坏证据与旧 token 一起丢失）
    EXPECT_EQ(read_file_text(config_path()), corrupt_bytes);
}

TEST_F(DataProviderConfigCtrlTest, GetProvidersReportsCorruptRootNotObject) {
    std::filesystem::create_directories(configs_dir_);
    // 合法 JSON 但根不是 object：同样按损坏处理（配置模块的 root_not_object 原因码）
    write_file_text(config_path(), R"(["gm","leaky-token-822"])");
    const drogon::HttpResponsePtr response = get_providers();
    ASSERT_NE(response, nullptr);
    ASSERT_EQ(response->getStatusCode(), drogon::k200OK);
    const nlohmann::json provider = body_of(response).at("providers").at(0);
    EXPECT_EQ(provider.value("status", std::string{}), "corrupt");
    EXPECT_TRUE(provider.at("config").is_null());
    const std::string config_error = provider.value("config_error", std::string{});
    EXPECT_NE(config_error.find("root_not_object"), std::string::npos);
    EXPECT_EQ(response->getBody().find("leaky-token-822"), std::string::npos);
}

TEST_F(DataProviderConfigCtrlTest, GetProvidersReportsCorruptFieldType) {
    std::filesystem::create_directories(configs_dir_);
    // 合法 JSON、字段类型非法（token 写成数字）：同属「损坏」而非「未配置」——读取端不得
    // 回落默认值，config_error 保留可定位原因（配置模块的类型错误说明，不含字段值）
    write_file_text(config_path(), R"({"provider":"gm","token":123})");
    const std::string corrupt_bytes = read_file_text(config_path());

    const drogon::HttpResponsePtr response = get_providers();
    ASSERT_NE(response, nullptr);
    ASSERT_EQ(response->getStatusCode(), drogon::k200OK);
    const nlohmann::json provider = body_of(response).at("providers").at(0);
    EXPECT_EQ(provider.value("status", std::string{}), "corrupt");
    EXPECT_TRUE(provider.at("config").is_null());
    const std::string config_error = provider.value("config_error", std::string{});
    EXPECT_NE(config_error.find("dzdp_gm.json"), std::string::npos);
    EXPECT_NE(config_error.find("type_error"), std::string::npos);
    EXPECT_EQ(config_error.find("leaky-token-822"), std::string::npos);

    // 损坏文件字节保持不变：不得被默认值覆盖
    EXPECT_EQ(read_file_text(config_path()), corrupt_bytes);
}

TEST_F(DataProviderConfigCtrlTest, GetProvidersProjectsConfigOnlyToItsOwnProvider) {
    // 手改文件把 provider 写成别的提供商：该配置不属于 gm，不得投影到 gm 的行上
    // （契约 §2.12.1「按提供商隔离」——一家提供商的配置不会显示到另一家的行上）
    DataProviderConfig config;
    config.provider = "ctp";
    config.endpoint = "192.168.0.20:7001";
    config.token = "leaky-token-822";
    save_data_provider_config(config_path(), config);

    const drogon::HttpResponsePtr response = get_providers();
    ASSERT_NE(response, nullptr);
    ASSERT_EQ(response->getStatusCode(), drogon::k200OK);
    // 即使已脱敏，这份配置也不得出现在 gm 行的投影里（token 明文更不行）
    EXPECT_EQ(response->getBody().find("leaky-token-822"), std::string::npos);

    const nlohmann::json provider = body_of(response).at("providers").at(0);
    EXPECT_EQ(provider.value("id", std::string{}), "gm");
    EXPECT_EQ(provider.value("status", std::string{}), "unconfigured");
    EXPECT_TRUE(provider.at("config").is_null());
    EXPECT_TRUE(provider.at("config_error").is_null());
}

TEST_F(DataProviderConfigCtrlTest, GetProvidersConfiguredIgnoresEnabledFlag) {
    // 契约 §2.12.1 的定义：configured = token 与 endpoint 均非空（enabled 只约束取数）
    seed_config("secret-token", "192.168.0.20:7001", /*enabled=*/false);
    const nlohmann::json provider = body_of(get_providers()).at("providers").at(0);
    EXPECT_EQ(provider.value("status", std::string{}), "configured");
    EXPECT_FALSE(provider.at("config").is_null());
    EXPECT_TRUE(provider.at("config_error").is_null());
}

// ===== PUT /api/data-import/providers/{provider} =====

TEST_F(DataProviderConfigCtrlTest, PutProviderSavesAndReturnsMaskedConfig) {
    seed_config("old-token");
    const drogon::HttpResponsePtr response =
        put_provider("gm", R"({"token":"new-token-822","endpoint":"10.0.0.9:7050"})");
    expect_put_success(response, "new-token-822");

    const nlohmann::json body = body_of(response);
    EXPECT_EQ(body.at("config").value("endpoint", std::string{}), "10.0.0.9:7050");

    // 落盘是明文（系统要拿它去连提供商，契约 §2.12.1「明文存储」），读取投影脱敏
    const std::string persisted = read_file_text(config_path());
    EXPECT_NE(persisted.find("new-token-822"), std::string::npos);
    EXPECT_NE(persisted.find("10.0.0.9:7050"), std::string::npos);
    const nlohmann::json stored = nlohmann::json::parse(persisted);
    EXPECT_EQ(stored.value("token", std::string{}), "new-token-822");
    EXPECT_EQ(stored.value("provider", std::string{}), "gm");

    // 回读是脱敏投影
    const nlohmann::json provider = body_of(get_providers()).at("providers").at(0);
    EXPECT_EQ(provider.value("status", std::string{}), "configured");
    EXPECT_EQ(provider.at("config").value("token", std::string{}),
              std::string(kDataProviderTokenMask));
    EXPECT_EQ(provider.at("config").value("endpoint", std::string{}), "10.0.0.9:7050");
}

TEST_F(DataProviderConfigCtrlTest, PutProviderKeepsOldTokenOnPlaceholder) {
    seed_config("old-token-822");
    // "****" = 保留旧值（与交易接口密码占位符同口径）；endpoint 照常更新
    expect_put_success(put_provider("gm", R"({"token":"****","endpoint":"10.0.0.10:7001"})"),
                       "old-token-822");
    const DataProviderConfig persisted = load_or_create_data_provider_config(config_path());
    EXPECT_EQ(persisted.token, "old-token-822");
    EXPECT_EQ(persisted.endpoint, "10.0.0.10:7001");
}

TEST_F(DataProviderConfigCtrlTest, PutProviderKeepsOldTokenOnEmptyOrMissingToken) {
    seed_config("old-token-822");
    expect_put_success(put_provider("gm", R"({"token":"","endpoint":"10.0.0.11:7001"})"),
                       "old-token-822");
    EXPECT_EQ(load_or_create_data_provider_config(config_path()).token, "old-token-822");

    expect_put_success(put_provider("gm", R"({"endpoint":"10.0.0.12:7001"})"), "old-token-822");
    const DataProviderConfig persisted = load_or_create_data_provider_config(config_path());
    EXPECT_EQ(persisted.token, "old-token-822");
    EXPECT_EQ(persisted.endpoint, "10.0.0.12:7001");
}

TEST_F(DataProviderConfigCtrlTest, PutProviderKeepsOldEndpointWhenMissing) {
    seed_config("old-token", "192.168.0.20:7001");
    expect_put_success(put_provider("gm", R"({"token":"new-token"})"), "new-token");
    const DataProviderConfig persisted = load_or_create_data_provider_config(config_path());
    EXPECT_EQ(persisted.token, "new-token");
    EXPECT_EQ(persisted.endpoint, "192.168.0.20:7001");
}

TEST_F(DataProviderConfigCtrlTest, PutProviderRejectsNonAdmin) {
    seed_config("old-token");
    expect_error(put_provider("gm", R"({"token":"attacker"})", "regular"), drogon::k403Forbidden,
                 "admin_required", "admin required");
    expect_error(put_provider("gm", R"({"token":"attacker"})", std::nullopt), drogon::k403Forbidden,
                 "admin_required");
    // 未授权请求不得落盘
    EXPECT_EQ(load_or_create_data_provider_config(config_path()).token, "old-token");
}

TEST_F(DataProviderConfigCtrlTest, PutProviderRejectsUnknownProvider) {
    seed_config("old-token");
    expect_error(put_provider("ctp", R"({"token":"new-token","endpoint":"10.0.0.9:7001"})"),
                 drogon::k400BadRequest, "invalid_provider", "invalid provider");
    // 目录外的 provider 不得改动任何配置
    EXPECT_EQ(load_or_create_data_provider_config(config_path()).token, "old-token");
}

TEST_F(DataProviderConfigCtrlTest, PutProviderRejectsMalformedBody) {
    seed_config("old-token");
    // 非 JSON / 根不是 object / 字段类型非法 → 400 bad request（无 code）
    expect_bad_request(put_provider("gm", "not-json"));
    expect_bad_request(put_provider("gm", R"([])"));
    expect_bad_request(put_provider("gm", R"({"token":123})"));
    expect_bad_request(put_provider("gm", R"({"endpoint":{"host":"10.0.0.9"}})"));
    // 长度非法（契约 §2.12.1「类型或长度非法」）：超长 token
    expect_bad_request(put_provider("gm", R"({"token":")" + std::string(5000, 'a') + R"("})"));
    // 校验失败（值非法）也是 400 bad request：endpoint 形态非法 / 空 token（未配置时）
    expect_bad_request(put_provider("gm", R"({"token":"new-token","endpoint":"10.0.0.9"})"));
    // 旧配置保持不变（确定失败）
    const DataProviderConfig persisted = load_or_create_data_provider_config(config_path());
    EXPECT_EQ(persisted.token, "old-token");
    EXPECT_EQ(persisted.endpoint, "192.168.0.20:7001");
}

TEST_F(DataProviderConfigCtrlTest, PutProviderRejectsEmptyTokenWhenUnconfigured) {
    // 未配置 + 只给 endpoint：merge 后 token 仍为空 → 400（token_empty）
    expect_bad_request(put_provider("gm", R"({"endpoint":"10.0.0.9:7001"})"));
    EXPECT_FALSE(std::filesystem::exists(config_path()));
}

TEST_F(DataProviderConfigCtrlTest, PutProviderFailsWhenExistingConfigMalformed) {
    std::filesystem::create_directories(configs_dir_);
    write_file_text(config_path(), R"({"token":"truncated)");
    const std::string corrupt_bytes = read_file_text(config_path());
    expect_error(put_provider("gm", R"({"token":"new-token","endpoint":"10.0.0.9:7001"})"),
                 drogon::k500InternalServerError, "provider_config_failed",
                 "provider config failed");
    // 损坏文件保持原样（不得静默用默认值覆盖运维资产）
    EXPECT_EQ(read_file_text(config_path()), corrupt_bytes);
}

TEST_F(DataProviderConfigCtrlTest, PutProviderNormalizesProviderFieldFromPath) {
    // 手改文件把 provider 写错时，经写端点保存应归一为路径 id（provider 是冗余字段）
    DataProviderConfig config;
    config.provider = "ctp";
    config.endpoint = "192.168.0.20:7001";
    config.token = "old-token";
    save_data_provider_config(config_path(), config);

    expect_put_success(put_provider("gm", R"({"token":"new-token","endpoint":"10.0.0.9:7001"})"),
                       "new-token");
    const DataProviderConfig persisted = load_or_create_data_provider_config(config_path());
    EXPECT_EQ(persisted.provider, "gm");
    EXPECT_EQ(persisted.token, "new-token");
}

TEST_F(DataProviderConfigCtrlTest, PutProviderWithoutConfigFileCreatesIt) {
    // 文件缺失时写端点同样走「缺失自愈 + merge + 落盘」，不需要先 GET
    ASSERT_FALSE(std::filesystem::exists(config_path()));
    expect_put_success(put_provider("gm", R"({"token":"fresh-token","endpoint":"10.0.0.9:7001"})"),
                       "fresh-token");
    const DataProviderConfig persisted = load_or_create_data_provider_config(config_path());
    EXPECT_EQ(persisted.token, "fresh-token");
    EXPECT_EQ(persisted.endpoint, "10.0.0.9:7001");
    EXPECT_TRUE(persisted.enabled);  // 默认值
}

}  // namespace
}  // namespace dztrader::webui
