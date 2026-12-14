/**
 * @file user_preference_controller_test.cpp
 * @brief 按用户偏好 REST（《帧契约：rest》§2.13；#859）：GET/PUT
 *        `/api/user/preferences/{key}` 的鉴权、响应形状、字段级合并、结构版本与失败语义。
 *
 * 真 handler 直调 + 捕获响应（与 `data_provider_config_controller_test` 同型）：真临时
 * `platform.db`（`init_database` 建库）+ 真 `Repository` / `UserPreferenceService`，
 * 不启动外部进程、不睡眠、可重复。
 *
 * 本文件钉**契约**（期望值来自 §2.13 与 ADR 0084），不按实现写期望：
 * - 任意已认证用户只读写**自己**的偏好（服务端以 JWT 主体为键，当前实现 = 用户名）；
 *   缺 `user_id` attribute / 空用户 → 401 `{"error":"unauthorized"}`。
 * - 无行 → 200 `value=null` / `updated_at=null`，`version` 仍是当前结构版本。
 * - PUT 是 RFC 7386 合并补丁（对象递归、数组/标量替换、`null` 删除字段），200 回读投影；
 *   存储行版本落后于当前结构版本时从空对象重新合并、写入当前版本（不猜测迁移）。
 * - 未登记键 → 400 `invalid_preference_key`；body / 合并后形状非法（含 `widths`）→
 *   400 `bad request` **无 code**；读 / 写失败或已存 `value_json` 损坏 → 500
 *   `preference_store_failed`（明确报错，不回落空配置）。
 * - `table-column-state` 上限：值序列化 ≤ 64 KiB、页面数 ≤ 64、每个数组 ≤ 256 项、
 *   pageId / 列 key ≤ 128 字符。
 */
#include "user_preference_controller.h"
#include "user_preference_service.h"

#include "db_init.h"
#include "repository.h"
#include "test_temp_dir.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dztrader::webui {
namespace {

using nlohmann::json;

/// 契约 §2.13 已登记键的**字面值**（不引实现常量：否则常量写错时测试会一起错）
constexpr const char* kKey = "table-column-state";

/// 契约错误体的断言 helper（与 `data_import_controller_test` 同口径）
void expect_error(const drogon::HttpResponsePtr& response,
                  drogon::HttpStatusCode status,
                  std::string_view code,
                  std::string_view error = {}) {
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), status);
    const json body = json::parse(response->getBody());
    EXPECT_EQ(body.value("code", std::string{}), std::string(code));
    if (!error.empty()) {
        EXPECT_EQ(body.value("error", std::string{}), std::string(error));
    }
}

/// 400 无 code 的形态（契约 §2.13 错误表：body / 形状 / 上限失败不带机器码）
void expect_bad_request(const drogon::HttpResponsePtr& response) {
    ASSERT_NE(response, nullptr);
    EXPECT_EQ(response->getStatusCode(), drogon::k400BadRequest);
    const json body = json::parse(response->getBody());
    EXPECT_EQ(body.value("error", std::string{}), "bad request");
    EXPECT_FALSE(body.contains("code")) << response->getBody();
}

/// 500 存储失败（契约 §2.13 错误表：明确报错，不静默回落）
void expect_store_failed(const drogon::HttpResponsePtr& response) {
    expect_error(response, drogon::k500InternalServerError, "preference_store_failed",
                 "preference store failed");
}

class UserPreferenceControllerTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_user_preference_controller_test");
        std::filesystem::create_directories(dir_);

        // 真 platform.db：与 dzweb 启动同一条建库路径（建出 user_preferences）
        db_path_ = dir_ / "platform.db";
        sqlite3* db = nullptr;
        init_database(db_path_.string(), db);
        ASSERT_NE(db, nullptr);
        sqlite3_close(db);

        repo_ = std::make_shared<Repository>(db_path_);
        rebuild_controller();
    }

    void TearDown() override {
        ctrl_.reset();
        service_.reset();
        repo_.reset();
        std::error_code error_code;
        std::filesystem::remove_all(dir_, error_code);
    }

    void rebuild_controller() {
        service_ = std::make_shared<UserPreferenceService>(repo_);
        ctrl_ = std::make_shared<UserPreferenceCtrl>(repo_, service_);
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

    static json body_of(const drogon::HttpResponsePtr& response) {
        return json::parse(response->getBody());
    }

    drogon::HttpResponsePtr get_preference(const std::string& key,
                                           std::optional<std::string> user = std::string("alice")) {
        drogon::HttpResponsePtr captured;
        ctrl_->get_preference(
            make_request(drogon::Get, "/api/user/preferences/" + key, {}, std::move(user)),
            [&captured](const drogon::HttpResponsePtr& response) { captured = response; }, key);
        return captured;
    }

    drogon::HttpResponsePtr put_preference(const std::string& key,
                                           const std::string& body,
                                           std::optional<std::string> user = std::string("alice")) {
        drogon::HttpResponsePtr captured;
        ctrl_->put_preference(
            make_request(drogon::Put, "/api/user/preferences/" + key, body, std::move(user)),
            [&captured](const drogon::HttpResponsePtr& response) { captured = response; }, key);
        return captured;
    }

    // ------------------------------------------------------------------
    // 不走被测代码的落库 / 造现场（直接 sqlite3，避免「用实现验证实现」）
    // ------------------------------------------------------------------

    void seed_row(const std::string& user,
                  const std::string& key,
                  const std::string& value_json,
                  std::int64_t version,
                  const std::string& updated_at) {
        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open(db_path_.string().c_str(), &db), SQLITE_OK);
        sqlite3_stmt* stmt = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(
                      db,
                      "INSERT INTO user_preferences (user_id, pref_key, value_json, version, "
                      "updated_at) VALUES (?, ?, ?, ?, ?) "
                      "ON CONFLICT(user_id, pref_key) DO UPDATE SET "
                      "value_json = excluded.value_json, version = excluded.version, "
                      "updated_at = excluded.updated_at",
                      -1, &stmt, nullptr),
                  SQLITE_OK);
        sqlite3_bind_text(stmt, 1, user.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, key.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, value_json.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 4, version);
        sqlite3_bind_text(stmt, 5, updated_at.c_str(), -1, SQLITE_TRANSIENT);
        const int step_rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        ASSERT_EQ(step_rc, SQLITE_DONE);
    }

    void exec_sql(const std::string& sql) {
        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open(db_path_.string().c_str(), &db), SQLITE_OK);
        char* err_msg = nullptr;
        const int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &err_msg);
        const std::string err = err_msg != nullptr ? err_msg : "";
        sqlite3_free(err_msg);
        sqlite3_close(db);
        ASSERT_EQ(rc, SQLITE_OK) << err;
    }

    /// 直接查库取单值（断言孤儿行等落库事实，不经被测 service）
    std::int64_t scalar_count(const std::string& sql) {
        sqlite3* db = nullptr;
        EXPECT_EQ(sqlite3_open(db_path_.string().c_str(), &db), SQLITE_OK);
        sqlite3_stmt* stmt = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr), SQLITE_OK);
        std::int64_t value = -1;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            value = sqlite3_column_int64(stmt, 0);
        }
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return value;
    }

    /// 128 字符且互不重复的列 key（压 64 KiB 上限用；单条 JSON 本身仍 < 64 KiB）
    static std::string unique_column_key(int index) {
        std::string key(125, 'c');
        const std::string digits = std::to_string(index);
        key += std::string(3 - digits.size(), '0');
        key += digits;
        return key;  // 长度恒为 128
    }

    static json big_page(const std::string& page_id, int item_count) {
        json order = json::array();
        for (int index = 0; index < item_count; ++index) {
            order.push_back(unique_column_key(index));
        }
        return json{{page_id, json{{"order", order}}}};
    }

    std::filesystem::path dir_;
    std::filesystem::path db_path_;
    std::shared_ptr<Repository> repo_;
    std::shared_ptr<UserPreferenceService> service_;
    std::shared_ptr<UserPreferenceCtrl> ctrl_;
};

// ===== 鉴权 / 装配 =====

TEST_F(UserPreferenceControllerTest, RejectsUnauthenticatedRequests) {
    const std::vector<std::optional<std::string>> unauthenticated = {std::nullopt, std::string("")};
    for (const auto& user : unauthenticated) {
        const drogon::HttpResponsePtr response = get_preference(kKey, user);
        ASSERT_NE(response, nullptr);
        EXPECT_EQ(response->getStatusCode(), drogon::k401Unauthorized);
        const json body = body_of(response);
        EXPECT_EQ(body.value("error", std::string{}), "unauthorized");
        EXPECT_FALSE(body.contains("code"));

        const drogon::HttpResponsePtr put_response =
            put_preference(kKey, R"({"trading-data:orders":{"order":["price"]}})", user);
        ASSERT_NE(put_response, nullptr);
        EXPECT_EQ(put_response->getStatusCode(), drogon::k401Unauthorized);
        EXPECT_EQ(body_of(put_response).value("error", std::string{}), "unauthorized");
    }
}

TEST_F(UserPreferenceControllerTest, FailsWhenStoreNotWired) {
    ctrl_ = std::make_shared<UserPreferenceCtrl>(repo_, nullptr);
    expect_store_failed(get_preference(kKey));
    expect_store_failed(put_preference(kKey, R"({})"));
}

// ===== GET =====

TEST_F(UserPreferenceControllerTest, GetMissingPreferenceReturnsNullValue) {
    const drogon::HttpResponsePtr response = get_preference(kKey);
    ASSERT_NE(response, nullptr);
    ASSERT_EQ(response->getStatusCode(), drogon::k200OK);
    const json body = body_of(response);
    // 契约 §2.13 的 GET 形状：五个字段，无行时 value / updated_at 为 null
    EXPECT_EQ(body.size(), 5u);
    EXPECT_TRUE(body.value("ok", false));
    EXPECT_EQ(body.value("key", std::string{}), kKey);
    EXPECT_TRUE(body.at("value").is_null());
    EXPECT_EQ(body.value("version", 0), 1);
    EXPECT_TRUE(body.at("updated_at").is_null());
}

// ===== PUT：合并与回读投影 =====

TEST_F(UserPreferenceControllerTest, PutReturnsProjectionConsistentWithGet) {
    const std::string patch =
        R"({"trading-data:orders":{"order":["price","qty"],"visible":["price"]}})";
    const drogon::HttpResponsePtr put_response = put_preference(kKey, patch);
    ASSERT_NE(put_response, nullptr);
    ASSERT_EQ(put_response->getStatusCode(), drogon::k200OK);
    const json put_body = body_of(put_response);
    EXPECT_EQ(put_body.size(), 5u);
    EXPECT_TRUE(put_body.value("ok", false));
    EXPECT_EQ(put_body.value("key", std::string{}), kKey);
    EXPECT_EQ(put_body.at("value"), json::parse(patch));
    EXPECT_EQ(put_body.value("version", 0), 1);
    ASSERT_TRUE(put_body.at("updated_at").is_string());
    const std::string updated_at = put_body.at("updated_at").get<std::string>();
    // UTC ISO 8601（"2026-12-14T12:34:56Z"）：20 字符、以 Z 结尾
    EXPECT_EQ(updated_at.size(), 20u) << updated_at;
    EXPECT_EQ(updated_at.back(), 'Z') << updated_at;

    const drogon::HttpResponsePtr get_response = get_preference(kKey);
    ASSERT_NE(get_response, nullptr);
    ASSERT_EQ(get_response->getStatusCode(), drogon::k200OK);
    // 回读投影与 GET 是同一份服务端当前值
    EXPECT_EQ(body_of(get_response), put_body);
}

TEST_F(UserPreferenceControllerTest, PutMergesFieldsPreservingUnspecified) {
    ASSERT_EQ(put_preference(
                  kKey, R"({"trading-data:orders":{"order":["price","qty"],"visible":["price"]}})")
                  ->getStatusCode(),
              drogon::k200OK);
    // 只给 visible：order 保留旧值（字段级合并，不是整页替换）
    const drogon::HttpResponsePtr response =
        put_preference(kKey, R"({"trading-data:orders":{"visible":["qty"]}})");
    ASSERT_NE(response, nullptr);
    ASSERT_EQ(response->getStatusCode(), drogon::k200OK);
    const json page = body_of(response).at("value").at("trading-data:orders");
    EXPECT_EQ(page.at("order"), json::parse(R"(["price","qty"])"));
    EXPECT_EQ(page.at("visible"), json::parse(R"(["qty"])"));
}

TEST_F(UserPreferenceControllerTest, PutMergesPagesWithoutClobberingOtherPages) {
    ASSERT_EQ(put_preference(kKey, R"({"trading-data:orders":{"order":["price","qty"]}})")
                  ->getStatusCode(),
              drogon::k200OK);
    ASSERT_EQ(
        put_preference(kKey, R"({"trading-data:trades":{"visible":["price"]}})")->getStatusCode(),
        drogon::k200OK);

    const json value = body_of(get_preference(kKey)).at("value");
    ASSERT_TRUE(value.is_object());
    EXPECT_EQ(value.size(), 2u);
    EXPECT_EQ(value.at("trading-data:orders"), json::parse(R"({"order":["price","qty"]})"));
    EXPECT_EQ(value.at("trading-data:trades"), json::parse(R"({"visible":["price"]})"));
}

TEST_F(UserPreferenceControllerTest, PutDeletesFieldWhenPatchValueIsNull) {
    ASSERT_EQ(put_preference(
                  kKey, R"({"trading-data:orders":{"order":["price","qty"],"visible":["price"]}})")
                  ->getStatusCode(),
              drogon::k200OK);
    // RFC 7386：null 删除该字段，其余字段保留
    const drogon::HttpResponsePtr response =
        put_preference(kKey, R"({"trading-data:orders":{"order":null}})");
    ASSERT_NE(response, nullptr);
    ASSERT_EQ(response->getStatusCode(), drogon::k200OK);
    const json page = body_of(response).at("value").at("trading-data:orders");
    EXPECT_FALSE(page.contains("order"));
    EXPECT_EQ(page.at("visible"), json::parse(R"(["price"])"));
}

// ===== 按用户隔离 =====

TEST_F(UserPreferenceControllerTest, PreferencesAreIsolatedPerUser) {
    ASSERT_EQ(put_preference(kKey, R"({"trading-data:orders":{"order":["price"]}})", "alice")
                  ->getStatusCode(),
              drogon::k200OK);

    // bob 从未写过：读到空配置，不是 alice 的值
    const drogon::HttpResponsePtr bob_get = get_preference(kKey, "bob");
    ASSERT_NE(bob_get, nullptr);
    ASSERT_EQ(bob_get->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(body_of(bob_get).at("value").is_null());

    ASSERT_EQ(put_preference(kKey, R"({"trading-data:positions":{"visible":["qty"]}})", "bob")
                  ->getStatusCode(),
              drogon::k200OK);

    // bob 的写入不影响 alice
    const json alice_value = body_of(get_preference(kKey, "alice")).at("value");
    EXPECT_EQ(alice_value, json::parse(R"({"trading-data:orders":{"order":["price"]}})"));
    EXPECT_EQ(body_of(get_preference(kKey, "bob")).at("value"),
              json::parse(R"({"trading-data:positions":{"visible":["qty"]}})"));
}

// ===== 错误表：未登记键 / body / 形状 =====

TEST_F(UserPreferenceControllerTest, RejectsUnknownPreferenceKey) {
    expect_error(get_preference("unknown-key"), drogon::k400BadRequest, "invalid_preference_key",
                 "invalid preference key");
    expect_error(put_preference("unknown-key", R"({})"), drogon::k400BadRequest,
                 "invalid_preference_key", "invalid preference key");
}

TEST_F(UserPreferenceControllerTest, RejectsMalformedBody) {
    // 非法 JSON / 非对象 / 空 body → 400 bad request（无 code）
    for (const std::string& body :
         std::vector<std::string>{"not-json", "[]", R"("x")", "42", "null", ""}) {
        expect_bad_request(put_preference(kKey, body));
    }
}

TEST_F(UserPreferenceControllerTest, RejectsWidthsAndUnregisteredPageFields) {
    // 列宽不参与同步：任何页面对象里出现 widths（或其它未登记字段）→ 400
    expect_bad_request(put_preference(kKey, R"({"trading-data:orders":{"widths":{"price":100}}})"));
    expect_bad_request(put_preference(
        kKey, R"({"trading-data:orders":{"order":["price"],"widths":{"price":100}}})"));
    expect_bad_request(
        put_preference(kKey, R"({"trading-data:orders":{"order":["price"],"hidden":["qty"]}})"));
}

TEST_F(UserPreferenceControllerTest, RejectsInvalidColumnArrays) {
    const std::vector<std::string> bodies = {
        R"({"trading-data:orders":{"order":"price"}})",            // 非数组
        R"({"trading-data:orders":{"order":["price",1]}})",        // 含非字符串
        R"({"trading-data:orders":{"order":["price","price"]}})",  // 元素重复
        R"({"trading-data:orders":{"order":[""]}})",               // 空串
        R"({"trading-data:orders":{"visible":"price"}})",          // visible 同一形状规则
    };
    for (const std::string& body : bodies) {
        expect_bad_request(put_preference(kKey, body));
    }
}

TEST_F(UserPreferenceControllerTest, RejectsOverlongPageIdAndColumnKey) {
    const std::string long_page_id(129, 'p');
    expect_bad_request(
        put_preference(kKey, json{{long_page_id, json{{"order", json::array({"price"})}}}}.dump()));
    // pageId 非空是契约要求
    expect_bad_request(put_preference(kKey, R"({"":{"order":["price"]}})"));

    const std::string long_column_key(129, 'c');
    expect_bad_request(put_preference(
        kKey,
        json{{"trading-data:orders", json{{"order", json::array({long_column_key})}}}}.dump()));
}

TEST_F(UserPreferenceControllerTest, RejectsTooManyColumnItems) {
    json order = json::array();
    for (int index = 0; index < 257; ++index) {
        order.push_back("column-" + std::to_string(index));
    }
    expect_bad_request(
        put_preference(kKey, json{{"trading-data:orders", json{{"order", order}}}}.dump()));
}

TEST_F(UserPreferenceControllerTest, EnforcesPageCountLimit) {
    // 契约 §2.13「上限」：页面数 ≤ 64——上限内允许，第 65 页 → 400
    json at_limit = json::object();
    for (int index = 0; index < 64; ++index) {
        at_limit["trading-data:page-" + std::to_string(index)] =
            json{{"order", json::array({"price"})}};
    }
    ASSERT_EQ(put_preference(kKey, at_limit.dump())->getStatusCode(), drogon::k200OK);

    json over_limit = at_limit;
    over_limit["trading-data:page-64"] = json{{"order", json::array({"price"})}};
    expect_bad_request(put_preference(kKey, over_limit.dump()));

    // 被拒绝的补丁不得落库：服务端仍是 64 页
    EXPECT_EQ(body_of(get_preference(kKey)).at("value").size(), 64u);
}

TEST_F(UserPreferenceControllerTest, RejectsValueExceeding64KiB) {
    // 每个数组 256 项、每项 128 字符（均在上限内），单页面约 33 KiB；
    // 第二个页面合并后完整值超过 64 KiB → 400（拒绝的是**合并后的值**，不是单请求 body）。
    const std::string first_page = big_page("page-a", 256).dump();
    ASSERT_EQ(put_preference(kKey, first_page)->getStatusCode(), drogon::k200OK);

    const std::string second_page = big_page("page-b", 256).dump();
    ASSERT_LT(second_page.size(), 64u * 1024u) << second_page.size();
    expect_bad_request(put_preference(kKey, second_page));

    // 被拒绝的补丁不得落库
    const json value = body_of(get_preference(kKey)).at("value");
    EXPECT_TRUE(value.contains("page-a"));
    EXPECT_FALSE(value.contains("page-b"));
}

TEST_F(UserPreferenceControllerTest, RejectsOversizedRequestBody) {
    // 契约 §2.13「上限」：body > 64 KiB 直接 400（不进入合并）
    const std::string oversized =
        R"({"trading-data:orders":{"order":[")" + std::string(64u * 1024u, 'a') + R"("]}})";
    ASSERT_GT(oversized.size(), 64u * 1024u);
    expect_bad_request(put_preference(kKey, oversized));
}

// ===== 结构版本 =====

TEST_F(UserPreferenceControllerTest, OldVersionRowIsReturnedAsStoredAndRestartedOnPut) {
    // 旧结构行（version=0 + 新结构无法解释的形状）：GET 原样返回存储值与存储版本
    seed_row("alice", kKey, R"({"columns":["legacy"]})", 0, "2026-01-01T00:00:00Z");
    const drogon::HttpResponsePtr get_response = get_preference(kKey);
    ASSERT_NE(get_response, nullptr);
    ASSERT_EQ(get_response->getStatusCode(), drogon::k200OK);
    const json get_body = body_of(get_response);
    EXPECT_EQ(get_body.value("version", -1), 0);
    EXPECT_EQ(get_body.at("value"), json::parse(R"({"columns":["legacy"]})"));
    EXPECT_EQ(get_body.value("updated_at", std::string{}), "2026-01-01T00:00:00Z");

    // PUT：不得把新结构合并进旧结构——从空对象重新开始，旧字段被丢弃，写入当前版本
    const drogon::HttpResponsePtr put_response =
        put_preference(kKey, R"({"trading-data:trades":{"visible":["price"]}})");
    ASSERT_NE(put_response, nullptr);
    ASSERT_EQ(put_response->getStatusCode(), drogon::k200OK);
    const json put_body = body_of(put_response);
    EXPECT_EQ(put_body.value("version", 0), 1);
    EXPECT_EQ(put_body.at("value"),
              json::parse(R"({"trading-data:trades":{"visible":["price"]}})"));
}

// ===== 存储失败 =====

TEST_F(UserPreferenceControllerTest, CorruptStoredValueFailsExplicitly) {
    // 已存 value_json 损坏（非法 JSON / 合法 JSON 但非对象）：GET 与 PUT 都 500
    seed_row("alice", kKey, "not-json", 1, "2026-01-01T00:00:00Z");
    seed_row("bob", kKey, "[1,2]", 1, "2026-01-01T00:00:00Z");
    expect_store_failed(get_preference(kKey, "alice"));
    expect_store_failed(get_preference(kKey, "bob"));

    // 损坏行不得被静默覆盖成空配置：PUT 也失败（不回落、不「自愈」）
    expect_store_failed(
        put_preference(kKey, R"({"trading-data:orders":{"order":["price"]}})", "alice"));
    expect_store_failed(get_preference(kKey, "alice"));
}

TEST_F(UserPreferenceControllerTest, StoreFailureReturns500) {
    exec_sql("DROP TABLE user_preferences");
    expect_store_failed(put_preference(kKey, R"({"trading-data:orders":{"order":["price"]}})"));
    expect_store_failed(get_preference(kKey));
}

/// 删除用户时一并删除其偏好行（契约 §2.13 的键是 JWT 主体 = 用户名，不是 users.id）：
/// 否则同名重建的账户会继承被删用户的列配置，且留下无主行。
TEST_F(UserPreferenceControllerTest,
       DeletingUserRemovesPreferencesSoRecreatedUserStartsWithNothing) {
    const int64_t alice_id = repo_->create_user("alice", "Alice", "", "pass", "user");
    ASSERT_GT(alice_id, 0);
    ASSERT_EQ(
        put_preference(kKey, R"({"trading-data:orders":{"order":["price"]}})")->getStatusCode(),
        drogon::k200OK);

    ASSERT_TRUE(repo_->delete_user(alice_id));
    // 无主行一并清掉（键是用户名，与 users.id 不同键）
    EXPECT_EQ(scalar_count("SELECT COUNT(*) FROM user_preferences WHERE user_id = 'alice'"), 0);

    // 同名重建：账户 id 不同、用户名相同——偏好不得被继承
    const int64_t recreated_id = repo_->create_user("alice", "Alice", "", "pass", "user");
    ASSERT_GT(recreated_id, 0);
    const drogon::HttpResponsePtr response = get_preference(kKey);
    ASSERT_NE(response, nullptr);
    ASSERT_EQ(response->getStatusCode(), drogon::k200OK);
    EXPECT_TRUE(body_of(response).at("value").is_null());
}

/// 服务未装配 repository（nullptr）时明确失败、不抛：GET / PUT 都回 500
/// `preference_store_failed`（契约 §2.13 错误表；不静默回落成 200 空配置）。
TEST_F(UserPreferenceControllerTest, ServiceWithoutRepositoryFailsExplicitly) {
    UserPreferenceService unwired(nullptr);
    const PreferenceResult get_result = unwired.get("alice", kKey);
    EXPECT_EQ(get_result.status, PreferenceStatus::StoreFailed);
    EXPECT_EQ(get_result.body.value("code", std::string{}), "preference_store_failed");

    const PreferenceResult put_result =
        unwired.put("alice", kKey, R"({"trading-data:orders":{"order":["price"]}})");
    EXPECT_EQ(put_result.status, PreferenceStatus::StoreFailed);
    EXPECT_EQ(put_result.body.value("code", std::string{}), "preference_store_failed");
}

}  // namespace
}  // namespace dztrader::webui
