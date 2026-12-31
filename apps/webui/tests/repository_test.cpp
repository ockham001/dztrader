#include <gtest/gtest.h>
#include "repository.h"
#include "db_init.h"
#include "test_temp_dir.h"
#include <sqlite3.h>
#include <dztrader/core/this_process.h>
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace dztrader::webui {
namespace {

class RepositoryTest : public ::testing::Test {
protected:
    Repository repo_{":memory:"};
};

TEST_F(RepositoryTest, CreateAndGetUser) {
    const int64_t id =
        repo_.create_user("testuser", "Test User", "test@test.com", "password123", "user");
    ASSERT_GT(id, 0);

    auto user = repo_.get_user_by_username("testuser");
    ASSERT_TRUE(user.has_value());
    EXPECT_EQ(user->username, "testuser");
    EXPECT_EQ(user->display_name, "Test User");
    EXPECT_EQ(user->role, "user");
    EXPECT_EQ(user->status, "offline");
}

TEST_F(RepositoryTest, CreateUserRejectsDuplicateUsername) {
    const int64_t id = repo_.create_user("dupuser", "First", "", "pass", "user");
    ASSERT_GT(id, 0);

    // UNIQUE(username) 冲突必须显式失败，不得静默返回旧 rowid（旧实现返回首次插入的 id）
    EXPECT_THROW(repo_.create_user("dupuser", "Second", "", "pass2", "admin"), std::runtime_error);

    // 原用户与用户总数均未被改动
    const auto users = repo_.list_users("", "", "", 1, 10);
    EXPECT_EQ(users.total, 1);
    auto user = repo_.get_user_by_username("dupuser");
    ASSERT_TRUE(user.has_value());
    EXPECT_EQ(user->id, id);
    EXPECT_EQ(user->display_name, "First");
    EXPECT_EQ(user->role, "user");
}

TEST_F(RepositoryTest, PasswordHashAndVerify) {
    const std::string hash = hash_password("mypassword");
    EXPECT_TRUE(verify_password("mypassword", hash));
    EXPECT_FALSE(verify_password("wrongpassword", hash));
}

TEST_F(RepositoryTest, PasswordHashPbkdf2Format) {
    std::string hash = hash_password("test");
    EXPECT_EQ(hash.substr(0, 14), "pbkdf2_sha256$");
    // Format: pbkdf2_sha256$iterations$salt_hex$hash_hex → 3 '$' separators
    EXPECT_EQ(std::count(hash.begin(), hash.end(), '$'), 3);
}

TEST_F(RepositoryTest, PasswordHashRejectsLegacyFormat) {
    // Legacy single-pass SHA-256 format (salt_hex$hash_hex) must be rejected
    const std::string legacy =
        "0123456789abcdef0123456789abcdef$"
        "0123456789abcdef0123456789abcdef"
        "0123456789abcdef0123456789abcdef";
    EXPECT_FALSE(verify_password("anything", legacy));
}

TEST_F(RepositoryTest, PasswordHashUniqueSalts) {
    const std::string h1 = hash_password("same");
    const std::string h2 = hash_password("same");
    EXPECT_NE(h1, h2);  // different salts → different hashes
    EXPECT_TRUE(verify_password("same", h1));
    EXPECT_TRUE(verify_password("same", h2));
}

TEST_F(RepositoryTest, PasswordHashRejectsMalformed) {
    EXPECT_FALSE(verify_password("x", ""));
    EXPECT_FALSE(verify_password("x", "pbkdf2_sha256$"));
    EXPECT_FALSE(verify_password("x", "pbkdf2_sha256$abc$salt$hash"));
    EXPECT_FALSE(verify_password("x", "pbkdf2_sha256$100000$short$hash"));
}

TEST_F(RepositoryTest, ListUsersWithFilter) {
    const int64_t admin_id =
        repo_.create_user("admin_one", "Alice Admin", "a1@test.com", "pass", "admin");
    const int64_t user1 =
        repo_.create_user("user_one", "Bob O'Brien", "u1@test.com", "pass", "user");
    const int64_t user2 = repo_.create_user("user_two", "Carol 100%", "", "pass", "user");
    const int64_t user3 = repo_.create_user("user_three", "Dave", "", "pass", "user");
    ASSERT_TRUE(repo_.update_user_status(user2, "disabled"));

    // role 过滤：断言内容而非只有总数
    auto result = repo_.list_users("", "user", "", 1, 10);
    EXPECT_EQ(result.total, 3);
    ASSERT_EQ(result.users.size(), 3u);
    EXPECT_EQ(result.users[0].id, user1);
    EXPECT_EQ(result.users[1].id, user2);
    EXPECT_EQ(result.users[2].id, user3);

    auto admin_result = repo_.list_users("", "admin", "", 1, 10);
    EXPECT_EQ(admin_result.total, 1);
    ASSERT_EQ(admin_result.users.size(), 1u);
    EXPECT_EQ(admin_result.users[0].id, admin_id);

    // search 命中 username
    auto by_username = repo_.list_users("user_on", "", "", 1, 10);
    EXPECT_EQ(by_username.total, 1);
    ASSERT_EQ(by_username.users.size(), 1u);
    EXPECT_EQ(by_username.users[0].id, user1);

    // search 命中 display_name（含单引号，绑定参数而非字符串拼接）
    auto by_display = repo_.list_users("O'Brien", "", "", 1, 10);
    EXPECT_EQ(by_display.total, 1);
    ASSERT_EQ(by_display.users.size(), 1u);
    EXPECT_EQ(by_display.users[0].id, user1);

    // 注入样式输入只按字面量匹配，不得返回全量
    auto injected = repo_.list_users("' OR 1=1 --", "", "", 1, 10);
    EXPECT_EQ(injected.total, 0);
    EXPECT_TRUE(injected.users.empty());

    // search 含 %（LIKE 元字符/注入面）：输入照常绑定，不得报错或返回全量
    auto percent = repo_.list_users("100%", "", "", 1, 10);
    EXPECT_EQ(percent.total, 1);
    ASSERT_EQ(percent.users.size(), 1u);
    EXPECT_EQ(percent.users[0].id, user2);

    // status 过滤
    auto disabled = repo_.list_users("", "", "disabled", 1, 10);
    EXPECT_EQ(disabled.total, 1);
    ASSERT_EQ(disabled.users.size(), 1u);
    EXPECT_EQ(disabled.users[0].id, user2);
    EXPECT_EQ(disabled.users[0].status, "disabled");

    // page>1 切片：ORDER BY id, LIMIT/OFFSET
    auto page1 = repo_.list_users("", "", "", 1, 2);
    ASSERT_EQ(page1.total, 4);
    ASSERT_EQ(page1.users.size(), 2u);
    EXPECT_EQ(page1.users[0].id, admin_id);
    EXPECT_EQ(page1.users[1].id, user1);

    auto page2 = repo_.list_users("", "", "", 2, 2);
    ASSERT_EQ(page2.total, 4);
    ASSERT_EQ(page2.users.size(), 2u);
    EXPECT_EQ(page2.users[0].id, user2);
    EXPECT_EQ(page2.users[1].id, user3);

    auto page3 = repo_.list_users("", "", "", 3, 2);
    EXPECT_EQ(page3.total, 4);
    EXPECT_TRUE(page3.users.empty());
}

TEST_F(RepositoryTest, MutatorsRejectUnknownIdsWithoutSideEffects) {
    const int64_t uid = repo_.create_user("mutuser", "Mut User", "mut@test.com", "pass", "user");
    const int64_t src_id = repo_.create_market_source("CTP", "mut_src", "Mut Src");
    ASSERT_TRUE(repo_.add_to_blacklist("10.0.0.9", "reason", "manual"));

    const auto hash_before = repo_.get_password_hash("mutuser");
    ASSERT_TRUE(hash_before.has_value());

    constexpr int64_t kMissingId = 999999;
    EXPECT_FALSE(repo_.update_user(kMissingId, "Changed", "x@test.com", "admin"));
    EXPECT_FALSE(repo_.delete_user(kMissingId));
    EXPECT_FALSE(repo_.update_user_status(kMissingId, "disabled"));
    EXPECT_FALSE(repo_.admin_reset_password(kMissingId, "new-password"));
    EXPECT_FALSE(repo_.change_own_password(kMissingId, "new-password"));
    EXPECT_FALSE(repo_.revoke_user_tokens(kMissingId));
    EXPECT_FALSE(repo_.force_password_change_if_default(kMissingId, "pass"));
    EXPECT_FALSE(repo_.ack_default_password(kMissingId));
    EXPECT_FALSE(repo_.update_market_source(kMissingId, "Changed"));
    EXPECT_FALSE(repo_.delete_market_source(kMissingId));
    EXPECT_FALSE(repo_.set_market_source_added(kMissingId, false));
    EXPECT_FALSE(repo_.remove_from_blacklist(kMissingId));

    // 数据库状态未被改动
    auto user = repo_.get_user_by_id(uid);
    ASSERT_TRUE(user.has_value());
    EXPECT_EQ(user->display_name, "Mut User");
    EXPECT_EQ(user->email, "mut@test.com");
    EXPECT_EQ(user->role, "user");
    EXPECT_EQ(user->status, "offline");
    EXPECT_EQ(user->default_password_acknowledged, 0);
    EXPECT_EQ(repo_.get_password_hash("mutuser"), hash_before);

    auto src = repo_.get_market_source(src_id);
    ASSERT_TRUE(src.has_value());
    EXPECT_EQ(src->display_name, "Mut Src");
    EXPECT_TRUE(src->is_added);

    const auto blacklist = repo_.list_blacklist();
    ASSERT_EQ(blacklist.size(), 1u);
    EXPECT_EQ(blacklist[0].ip, "10.0.0.9");
}

// ---- #202 会话吊销与强制改密 ----

TEST_F(RepositoryTest, AdminResetPasswordBumpsVersionAndForcesChange) {
    const int64_t id = repo_.create_user("resetuser", "Reset User", "", "oldpassword123", "user");
    const auto before = repo_.get_user_by_id(id);
    ASSERT_TRUE(before.has_value());
    EXPECT_EQ(before->token_version, 0);
    EXPECT_EQ(before->must_change_password, 0);

    ASSERT_TRUE(repo_.admin_reset_password(id, "ResetPass123!"));
    const auto after = repo_.get_user_by_id(id);
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->token_version, before->token_version + 1);
    EXPECT_EQ(after->must_change_password, 1);
    // 新口令生效
    auto hash = repo_.get_password_hash("resetuser");
    ASSERT_TRUE(hash.has_value());
    EXPECT_TRUE(verify_password("ResetPass123!", *hash));
}

TEST_F(RepositoryTest, ChangeOwnPasswordBumpsVersionAndClearsForcedChange) {
    const int64_t id = repo_.create_user("ownuser", "Own User", "", "oldpassword123", "user");
    ASSERT_TRUE(repo_.admin_reset_password(id, "ResetPass123!"));
    const auto mid = repo_.get_user_by_id(id);
    ASSERT_TRUE(mid.has_value());
    ASSERT_EQ(mid->must_change_password, 1);

    ASSERT_TRUE(repo_.change_own_password(id, "MyNewPass123!"));
    const auto after = repo_.get_user_by_id(id);
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->token_version, mid->token_version + 1);
    EXPECT_EQ(after->must_change_password, 0);
    auto hash = repo_.get_password_hash("ownuser");
    ASSERT_TRUE(hash.has_value());
    EXPECT_TRUE(verify_password("MyNewPass123!", *hash));
}

TEST_F(RepositoryTest, RevokeUserTokensOnlyBumpsVersion) {
    const int64_t id = repo_.create_user("revokeuser", "Revoke", "", "pw1234567890", "user");
    const auto hash_before = repo_.get_password_hash("revokeuser");
    ASSERT_TRUE(repo_.revoke_user_tokens(id));
    const auto after = repo_.get_user_by_id(id);
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->token_version, 1);
    EXPECT_EQ(after->must_change_password, 0);
    // 吊销不动口令
    EXPECT_EQ(repo_.get_password_hash("revokeuser"), hash_before);
}

TEST_F(RepositoryTest, ForcePasswordChangeIfDefaultOnlyForDefaultPassword) {
    const int64_t id = repo_.create_user("defuser", "Def", "", "NotTheDefault123!", "user");
    // 口令不是给定默认值 → 不置位
    EXPECT_FALSE(repo_.force_password_change_if_default(id, "88888888"));
    const auto untouched = repo_.get_user_by_id(id);
    ASSERT_TRUE(untouched.has_value());
    EXPECT_EQ(untouched->must_change_password, 0);
    // 口令正是给定默认值 → 置位
    const int64_t def_id = repo_.create_user("defuser2", "Def2", "", "88888888", "user");
    EXPECT_TRUE(repo_.force_password_change_if_default(def_id, "88888888"));
    const auto flagged = repo_.get_user_by_id(def_id);
    ASSERT_TRUE(flagged.has_value());
    EXPECT_EQ(flagged->must_change_password, 1);
}

TEST_F(RepositoryTest, PasswordMatchesReflectsCurrentHash) {
    const int64_t id = repo_.create_user("matchuser", "Match", "", "88888888", "user");
    EXPECT_TRUE(repo_.password_matches("matchuser", "88888888"));
    ASSERT_TRUE(repo_.change_own_password(id, "NewStrongPass1"));
    // 改密后不再匹配系统默认口令——默认口令告警据此不再谎报
    EXPECT_FALSE(repo_.password_matches("matchuser", "88888888"));
    EXPECT_TRUE(repo_.password_matches("matchuser", "NewStrongPass1"));
    // 不存在的用户
    EXPECT_FALSE(repo_.password_matches("ghost", "whatever"));
}

TEST_F(RepositoryTest, UpdateUserStatus) {
    const int64_t id = repo_.create_user("statususer", "Status User", "", "pass", "user");
    EXPECT_TRUE(repo_.update_user_status(id, "disabled"));
    auto user = repo_.get_user_by_id(id);
    ASSERT_TRUE(user.has_value());
    EXPECT_EQ(user->status, "disabled");
}

TEST_F(RepositoryTest, FailedLoginIncrement) {
    repo_.create_user("loginuser", "Login User", "", "pass", "user");
    repo_.increment_failed_login("loginuser");
    repo_.increment_failed_login("loginuser");
    auto user = repo_.get_user_by_username("loginuser");
    ASSERT_TRUE(user.has_value());
    EXPECT_EQ(user->failed_login_count, 2);

    repo_.reset_failed_login("loginuser");
    user = repo_.get_user_by_username("loginuser");
    ASSERT_TRUE(user.has_value());
    EXPECT_EQ(user->failed_login_count, 0);
}

TEST_F(RepositoryTest, SecurityConfigDefaults) {
    auto config = repo_.get_security_config();
    EXPECT_TRUE(config.login_lockout_enabled);
    EXPECT_EQ(config.access_mode, "auto");
    EXPECT_EQ(config.max_failed_attempts, 5);
}

TEST_F(RepositoryTest, IpBlacklist) {
    repo_.add_to_blacklist("192.168.1.100", "test reason", "manual");
    EXPECT_TRUE(repo_.is_ip_blacklisted("192.168.1.100"));
    EXPECT_FALSE(repo_.is_ip_blacklisted("192.168.1.101"));

    auto list = repo_.list_blacklist();
    EXPECT_EQ(list.size(), 1);
    EXPECT_EQ(list[0].ip, "192.168.1.100");
}

TEST_F(RepositoryTest, MarketSourceCRUD) {
    const int64_t id = repo_.create_market_source("CTP", "ctp_futures", "CTP期货");
    ASSERT_GT(id, 0);

    auto src = repo_.get_market_source(id);
    ASSERT_TRUE(src.has_value());
    EXPECT_EQ(src->source_type, "CTP");
    EXPECT_EQ(src->source_name, "ctp_futures");

    EXPECT_TRUE(repo_.update_market_source(id, "CTP期货更新"));
    src = repo_.get_market_source(id);
    ASSERT_TRUE(src.has_value());
    EXPECT_EQ(src->display_name, "CTP期货更新");

    auto list = repo_.list_market_sources();
    EXPECT_EQ(list.size(), 1);

    EXPECT_TRUE(repo_.delete_market_source(id));
    auto deleted = repo_.get_market_source(id);
    EXPECT_FALSE(deleted.has_value());
}

TEST_F(RepositoryTest, MarketSourceIsAddedLifecycle) {
    const int64_t id = repo_.create_market_source("ctp", "dzmd_ctp", "CTP");
    // remove 标记
    EXPECT_TRUE(repo_.set_market_source_added(id, false));
    auto s = repo_.get_market_source(id);
    ASSERT_TRUE(s.has_value());
    EXPECT_FALSE(s->is_added);
    // 再次添加：复用行并复位 is_added=1（ON CONFLICT DO UPDATE）
    const int64_t id2 = repo_.create_market_source("ctp", "dzmd_ctp", "CTP 重启");
    EXPECT_EQ(id2, id);
    auto s2 = repo_.get_market_source(id2);
    ASSERT_TRUE(s2.has_value());
    EXPECT_TRUE(s2->is_added);
    EXPECT_EQ(s2->display_name,
              "CTP");  // 复用行保留现有 display_name（再添加不覆盖——契约 rest §2.3 修订）
}

TEST_F(RepositoryTest, LoginHistory) {
    repo_.add_login_history("admin", "192.168.1.1", "Chrome/Windows", true, "UA-chrome", "");
    repo_.add_login_history("admin", "192.168.1.2", "Firefox/Linux", false, "UA-firefox",
                            "bad password");
    repo_.add_login_history("user1", "10.0.0.1", "Safari/macOS", true);

    auto result = repo_.get_login_history(1, 10);
    ASSERT_EQ(result.total, 3);
    ASSERT_EQ(result.entries.size(), 3u);

    // id DESC：最后写入的最先返回，字段逐项映射
    EXPECT_GT(result.entries[0].id, result.entries[1].id);
    EXPECT_GT(result.entries[1].id, result.entries[2].id);

    EXPECT_EQ(result.entries[0].username, "user1");
    EXPECT_EQ(result.entries[0].ip, "10.0.0.1");
    EXPECT_EQ(result.entries[0].device, "Safari/macOS");
    EXPECT_TRUE(result.entries[0].success);
    EXPECT_EQ(result.entries[0].user_agent, "");  // 未提供 → NULL → 空串
    EXPECT_EQ(result.entries[0].reason, "");

    EXPECT_EQ(result.entries[1].username, "admin");
    EXPECT_EQ(result.entries[1].ip, "192.168.1.2");
    EXPECT_EQ(result.entries[1].device, "Firefox/Linux");
    EXPECT_FALSE(result.entries[1].success);
    EXPECT_EQ(result.entries[1].user_agent, "UA-firefox");
    EXPECT_EQ(result.entries[1].reason, "bad password");

    EXPECT_EQ(result.entries[2].username, "admin");
    EXPECT_EQ(result.entries[2].ip, "192.168.1.1");
    EXPECT_TRUE(result.entries[2].success);
    EXPECT_EQ(result.entries[2].user_agent, "UA-chrome");

    // 分页
    auto page2 = repo_.get_login_history(2, 2);
    ASSERT_EQ(page2.total, 3);
    ASSERT_EQ(page2.entries.size(), 1u);
    EXPECT_EQ(page2.entries[0].ip, "192.168.1.1");

    // start/end 显式区间优先于 days
    auto in_range =
        repo_.get_login_history(1, 10, 1, "2000-01-01T00:00:00Z", "9999-12-31T23:59:59Z");
    EXPECT_EQ(in_range.total, 3);
    auto future = repo_.get_login_history(1, 10, 1, "9999-01-01T00:00:00Z", "");
    EXPECT_EQ(future.total, 0);
    auto past = repo_.get_login_history(1, 10, 1, "", "2000-01-01T00:00:00Z");
    EXPECT_EQ(past.total, 0);
}

TEST(RepositoryLoginHistoryFilterTest, DaysFilterExcludesOldEntries) {
    // 作用域退出即删除临时库文件（含 ASSERT 提前返回路径）
    struct TempDbFileGuard {
        std::filesystem::path path;
        ~TempDbFileGuard() {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    };

    std::random_device rd;
    TempDbFileGuard db_guard{std::filesystem::temp_directory_path() /
                             ("dz_webui_repo_history_" +
                              std::to_string(static_cast<uint32_t>(dztrader::this_process::pid())) +
                              "_" + std::to_string(rd()))};
    const auto& db_path = db_guard.path;
    std::filesystem::remove_all(db_path);

    {
        Repository repo(db_path);

        // 直接写入一条 2000 年的旧记录（Repository 没有自定义时间入口）
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open(db_path.string().c_str(), &raw), SQLITE_OK);
        char* err = nullptr;
        const int rc = sqlite3_exec(
            raw,
            "INSERT INTO login_history (username, ip, device, success, created_at, user_agent, "
            "reason) VALUES ('old', '1.2.3.4', 'old-device', 1, '2000-01-01T00:00:00Z', NULL, "
            "NULL)",
            nullptr, nullptr, &err);
        if (err != nullptr) {
            sqlite3_free(err);
        }
        sqlite3_close(raw);
        ASSERT_EQ(rc, SQLITE_OK);

        repo.add_login_history("now", "5.6.7.8", "new-device", true);

        const auto recent = repo.get_login_history(1, 10, /*days=*/1);
        EXPECT_EQ(recent.total, 1);
        ASSERT_EQ(recent.entries.size(), 1u);
        EXPECT_EQ(recent.entries[0].username, "now");

        const auto wide = repo.get_login_history(1, 10, /*days=*/100000);
        EXPECT_EQ(wide.total, 2);
        ASSERT_EQ(wide.entries.size(), 2u);
        EXPECT_EQ(wide.entries[0].username, "now");  // id DESC
        EXPECT_EQ(wide.entries[1].username, "old");
    }
}

// ---- 刷新令牌（契约 rest §2.1 `refresh_tokens` 表 / ADR 0094）----

// `refresh_tokens` 表与索引存在（真实临时文件 DB 构造两次确认幂等），列名 / 类型 / 主键与契约一致
TEST(RepositoryRefreshTokensSchemaTest, TableAndIndexExistAndSchemaIsIdempotent) {
    struct TempDbFileGuard {
        std::filesystem::path path;
        ~TempDbFileGuard() {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    };
    std::random_device rd;
    TempDbFileGuard db_guard{std::filesystem::temp_directory_path() /
                             ("dz_webui_repo_refresh_" +
                              std::to_string(static_cast<uint32_t>(dztrader::this_process::pid())) +
                              "_" + std::to_string(rd()))};
    const auto& db_path = db_guard.path;
    std::filesystem::remove_all(db_path);

    // 同一库文件构造两次：run_schema 幂等（CREATE TABLE/INDEX IF NOT EXISTS），不报错
    {
        Repository first(db_path);
    }
    Repository second(db_path);

    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open(db_path.string().c_str(), &raw), SQLITE_OK);
    struct ColumnInfo {
        std::string name;
        std::string type;
        int pk = 0;
    };
    sqlite3_stmt* stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(raw, "PRAGMA table_info(refresh_tokens)", -1, &stmt, nullptr),
              SQLITE_OK);
    std::vector<ColumnInfo> cols;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto* name = sqlite3_column_text(stmt, 1);
        const auto* type = sqlite3_column_text(stmt, 2);
        cols.push_back(ColumnInfo{name ? reinterpret_cast<const char*>(name) : "",
                                  type ? reinterpret_cast<const char*>(type) : "",
                                  sqlite3_column_int(stmt, 5)});
    }
    sqlite3_finalize(stmt);
    const std::vector<ColumnInfo> expected = {
        {"token_hash", "TEXT", 1},    {"username", "TEXT", 0},      {"token_version", "INTEGER", 0},
        {"expires_at", "INTEGER", 0}, {"created_at", "INTEGER", 0}, {"revoked_at", "INTEGER", 0},
        {"replaced_by", "TEXT", 0},
    };
    ASSERT_EQ(cols.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(cols[i].name, expected[i].name) << i;
        EXPECT_EQ(cols[i].type, expected[i].type) << i;
        EXPECT_EQ(cols[i].pk, expected[i].pk) << i;
    }

    ASSERT_EQ(sqlite3_prepare_v2(raw, "PRAGMA index_list(refresh_tokens)", -1, &stmt, nullptr),
              SQLITE_OK);
    std::vector<std::string> indexes;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto* name = sqlite3_column_text(stmt, 1);
        indexes.emplace_back(name ? reinterpret_cast<const char*>(name) : "");
    }
    sqlite3_finalize(stmt);
    sqlite3_close(raw);
    EXPECT_NE(std::find(indexes.begin(), indexes.end(), "idx_refresh_tokens_username"),
              indexes.end());
}

TEST_F(RepositoryTest, InsertAndGetRefreshTokenRow) {
    ASSERT_TRUE(repo_.insert_refresh_token("hash_1", "alice", 3, 2000, 1000));
    auto row = repo_.get_refresh_token("hash_1");
    ASSERT_TRUE(row.has_value());
    EXPECT_EQ(row->token_hash, "hash_1");
    EXPECT_EQ(row->username, "alice");
    EXPECT_EQ(row->token_version, 3);
    EXPECT_EQ(row->expires_at, 2000);
    EXPECT_EQ(row->created_at, 1000);
    EXPECT_FALSE(row->revoked_at.has_value());
    EXPECT_FALSE(row->replaced_by.has_value());
    EXPECT_FALSE(repo_.get_refresh_token("missing").has_value());
}

// 有效刷新令牌校验一次检查全部条件：存在 / 未吊销 / expires_at > now（严格）/ 版本一致 /
// 用户存在且未禁用
TEST_F(RepositoryTest, ValidateRefreshTokenChecksAllConditions) {
    const int64_t uid = repo_.create_user("alice", "Alice", "", "AlicePass123!", "user");
    ASSERT_TRUE(repo_.insert_refresh_token("hash_ok", "alice", 0, 2000, 100));
    auto owner = repo_.validate_refresh_token("hash_ok", 1999);
    ASSERT_TRUE(owner.has_value());
    EXPECT_EQ(owner->user_id, uid);
    EXPECT_EQ(owner->username, "alice");
    EXPECT_EQ(owner->token_version, 0);
    // 边界：expires_at == now 不满足严格大于
    EXPECT_FALSE(repo_.validate_refresh_token("hash_ok", 2000).has_value());
    // 未知行
    EXPECT_FALSE(repo_.validate_refresh_token("unknown", 100).has_value());

    // token_version 不符（版本自增后旧行失效）
    ASSERT_TRUE(repo_.revoke_user_tokens(uid));
    EXPECT_FALSE(repo_.validate_refresh_token("hash_ok", 1999).has_value());

    // 行版本与用户当前版本一致但用户被禁用 → 仍拒绝
    ASSERT_TRUE(repo_.insert_refresh_token("hash_disabled", "alice", 1, 2000, 100));
    ASSERT_TRUE(repo_.validate_refresh_token("hash_disabled", 1999).has_value());
    ASSERT_TRUE(repo_.update_user_status(uid, "disabled"));
    EXPECT_FALSE(repo_.validate_refresh_token("hash_disabled", 1999).has_value());
    ASSERT_TRUE(repo_.update_user_status(uid, "offline"));

    // 用户不存在（孤儿行）→ 拒绝
    ASSERT_TRUE(repo_.insert_refresh_token("hash_orphan", "ghost", 0, 2000, 100));
    EXPECT_FALSE(repo_.validate_refresh_token("hash_orphan", 1999).has_value());

    // 已吊销行 → 拒绝（alice 三行未吊销：hash_ok / hash_disabled / hash_revoked）
    ASSERT_TRUE(repo_.insert_refresh_token("hash_revoked", "alice", 1, 2000, 100));
    ASSERT_EQ(repo_.revoke_all_refresh_tokens("alice", 500), 3);
    EXPECT_FALSE(repo_.validate_refresh_token("hash_revoked", 1999).has_value());
}

// 原子轮换：旧行置 revoked_at + replaced_by，新行沿用 username /
// token_version；重复轮换失败且无副作用
TEST_F(RepositoryTest, RotateRefreshTokenAtomically) {
    const int64_t uid = repo_.create_user("bob", "Bob", "", "BobPass123!", "user");
    const auto user = repo_.get_user_by_id(uid);
    ASSERT_TRUE(user.has_value());
    ASSERT_TRUE(repo_.insert_refresh_token("old_hash", "bob", user->token_version, 1000, 100));
    ASSERT_TRUE(repo_.rotate_refresh_token("old_hash", "new_hash", 5000, 1500));

    auto old_row = repo_.get_refresh_token("old_hash");
    ASSERT_TRUE(old_row.has_value());
    ASSERT_TRUE(old_row->revoked_at.has_value());
    EXPECT_EQ(*old_row->revoked_at, 1500);
    ASSERT_TRUE(old_row->replaced_by.has_value());
    EXPECT_EQ(*old_row->replaced_by, "new_hash");

    auto new_row = repo_.get_refresh_token("new_hash");
    ASSERT_TRUE(new_row.has_value());
    EXPECT_EQ(new_row->username, "bob");
    EXPECT_EQ(new_row->token_version, user->token_version);
    EXPECT_EQ(new_row->expires_at, 5000);
    EXPECT_EQ(new_row->created_at, 1500);
    EXPECT_FALSE(new_row->revoked_at.has_value());
    EXPECT_FALSE(new_row->replaced_by.has_value());

    // 旧行已吊销：再次轮换失败，不改写 replaced_by、不插入新行
    EXPECT_FALSE(repo_.rotate_refresh_token("old_hash", "third_hash", 6000, 1600));
    auto old_again = repo_.get_refresh_token("old_hash");
    ASSERT_TRUE(old_again.has_value());
    ASSERT_TRUE(old_again->replaced_by.has_value());
    EXPECT_EQ(*old_again->replaced_by, "new_hash");
    EXPECT_FALSE(repo_.get_refresh_token("third_hash").has_value());
    // 未知旧行轮换失败
    EXPECT_FALSE(repo_.rotate_refresh_token("missing_hash", "fourth_hash", 6000, 1600));
    EXPECT_FALSE(repo_.get_refresh_token("fourth_hash").has_value());
}

// 全吊销只影响目标用户；已吊销行保留首次 revoked_at
TEST_F(RepositoryTest, RevokeAllRefreshTokensIsScopedAndKeepsFirstTimestamp) {
    const int64_t alice_id = repo_.create_user("alice", "Alice", "", "AlicePass123!", "user");
    repo_.create_user("carol", "Carol", "", "CarolPass123!", "user");
    const auto alice = repo_.get_user_by_id(alice_id);
    ASSERT_TRUE(alice.has_value());
    ASSERT_TRUE(repo_.insert_refresh_token("a1", "alice", alice->token_version, 5000, 100));
    ASSERT_TRUE(repo_.insert_refresh_token("a2", "alice", alice->token_version, 5000, 100));
    ASSERT_TRUE(repo_.insert_refresh_token("c1", "carol", 0, 5000, 100));

    EXPECT_EQ(repo_.revoke_all_refresh_tokens("alice", 900), 2);
    auto a1 = repo_.get_refresh_token("a1");
    ASSERT_TRUE(a1.has_value());
    ASSERT_TRUE(a1->revoked_at.has_value());
    EXPECT_EQ(*a1->revoked_at, 900);
    auto c1 = repo_.get_refresh_token("c1");
    ASSERT_TRUE(c1.has_value());
    EXPECT_FALSE(c1->revoked_at.has_value());

    // 再次吊销不覆盖首次 revoked_at，且已吊销行不计入受影响行数
    EXPECT_EQ(repo_.revoke_all_refresh_tokens("alice", 999), 0);
    auto a1_again = repo_.get_refresh_token("a1");
    ASSERT_TRUE(a1_again.has_value());
    ASSERT_TRUE(a1_again->revoked_at.has_value());
    EXPECT_EQ(*a1_again->revoked_at, 900);
}

// delete_user 清理该用户全部刷新令牌行，不影响其它用户
TEST_F(RepositoryTest, DeleteUserCleansRefreshTokens) {
    const int64_t uid = repo_.create_user("dave", "Dave", "", "DavePass123!", "user");
    repo_.create_user("erin", "Erin", "", "ErinPass123!", "user");
    ASSERT_TRUE(repo_.insert_refresh_token("d1", "dave", 0, 5000, 100));
    ASSERT_TRUE(repo_.insert_refresh_token("d2", "dave", 0, 5000, 100));
    ASSERT_TRUE(repo_.insert_refresh_token("e1", "erin", 0, 5000, 100));

    ASSERT_TRUE(repo_.delete_user(uid));
    EXPECT_FALSE(repo_.get_refresh_token("d1").has_value());
    EXPECT_FALSE(repo_.get_refresh_token("d2").has_value());
    EXPECT_TRUE(repo_.get_refresh_token("e1").has_value());
}

// ---- 策略文件审计 / 备份元数据两表（契约 rest §2.14 / issue #1316）----

// 两表与索引存在（真实临时文件 DB 构造两次确认幂等），列名 / 类型 / 主键与契约一致。
TEST(RepositoryStrategyFileSchemaTest, TablesAndIndexesExistAndSchemaIsIdempotent) {
    dztrader::test::ScopedTempDir temp_dir("dz_webui_repo_strategy_file_schema");
    const auto db_path = temp_dir.path() / "platform.db";

    // 同一库文件构造两次：run_schema 幂等（CREATE TABLE/INDEX IF NOT EXISTS），不报错。
    {
        Repository first(db_path);
    }
    Repository second(db_path);

    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open(db_path.string().c_str(), &raw), SQLITE_OK);

    struct ColumnInfo {
        std::string name;
        std::string type;
        int pk = 0;
    };
    const auto read_columns = [raw](const char* table) {
        std::vector<ColumnInfo> cols;
        sqlite3_stmt* stmt = nullptr;
        const std::string sql = std::string("PRAGMA table_info(") + table + ")";
        if (sqlite3_prepare_v2(raw, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            return cols;
        }
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const auto* name = sqlite3_column_text(stmt, 1);
            const auto* type = sqlite3_column_text(stmt, 2);
            cols.push_back(ColumnInfo{name ? reinterpret_cast<const char*>(name) : "",
                                      type ? reinterpret_cast<const char*>(type) : "",
                                      sqlite3_column_int(stmt, 5)});
        }
        sqlite3_finalize(stmt);
        return cols;
    };
    const auto check_columns = [](const std::vector<ColumnInfo>& actual,
                                  const std::vector<ColumnInfo>& expected) {
        EXPECT_EQ(actual.size(), expected.size());
        if (actual.size() != expected.size()) {
            return;
        }
        for (size_t i = 0; i < expected.size(); ++i) {
            EXPECT_EQ(actual[i].name, expected[i].name) << i;
            EXPECT_EQ(actual[i].type, expected[i].type) << i;
            EXPECT_EQ(actual[i].pk, expected[i].pk) << i;
        }
    };

    check_columns(read_columns("strategy_file_audit"), {{"id", "INTEGER", 1},
                                                        {"ts", "INTEGER", 0},
                                                        {"actor", "TEXT", 0},
                                                        {"strategy_id", "TEXT", 0},
                                                        {"path", "TEXT", 0},
                                                        {"action", "TEXT", 0},
                                                        {"size", "INTEGER", 0},
                                                        {"sha256", "TEXT", 0},
                                                        {"result", "TEXT", 0},
                                                        {"reason", "TEXT", 0}});
    check_columns(read_columns("strategy_file_backups"), {{"id", "INTEGER", 1},
                                                          {"strategy_id", "TEXT", 0},
                                                          {"kind", "TEXT", 0},
                                                          {"original_path", "TEXT", 0},
                                                          {"backup_path", "TEXT", 0},
                                                          {"size", "INTEGER", 0},
                                                          {"sha256", "TEXT", 0},
                                                          {"actor", "TEXT", 0},
                                                          {"action", "TEXT", 0},
                                                          {"reason", "TEXT", 0},
                                                          {"created_at", "INTEGER", 0},
                                                          {"expires_at", "INTEGER", 0},
                                                          {"state", "TEXT", 0},
                                                          {"restored_at", "INTEGER", 0}});

    std::vector<std::string> indexes;
    sqlite3_stmt* idx_stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(raw,
                                 "SELECT name FROM sqlite_master WHERE type = 'index' AND "
                                 "name LIKE 'idx_strategy_file_%'",
                                 -1, &idx_stmt, nullptr),
              SQLITE_OK);
    while (sqlite3_step(idx_stmt) == SQLITE_ROW) {
        const auto* name = sqlite3_column_text(idx_stmt, 0);
        indexes.emplace_back(name ? reinterpret_cast<const char*>(name) : "");
    }
    sqlite3_finalize(idx_stmt);
    sqlite3_close(raw);
    for (const char* expected_index :
         {"idx_strategy_file_audit_strategy_ts", "idx_strategy_file_audit_ts",
          "idx_strategy_file_backups_strategy_created",
          "idx_strategy_file_backups_state_expires"}) {
        EXPECT_NE(std::find(indexes.begin(), indexes.end(), expected_index), indexes.end())
            << expected_index;
    }
}

TEST_F(RepositoryTest, StrategyFileAuditInsertListCursorAndPurge) {
    StrategyFileAuditInsert first;
    first.ts = 1000;
    first.actor = "admin";
    first.strategy_id = "s1";
    first.path = "a.txt";
    first.action = "save";
    first.size = int64_t{5};
    first.sha256 = std::string{"2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824"};
    first.result = "ok";
    const int64_t id1 = repo_.insert_strategy_file_audit(first);
    ASSERT_GT(id1, 0);

    // 失败操作同样留痕（reason 落库）；size/sha256 缺失绑定 NULL。
    StrategyFileAuditInsert failed;
    failed.ts = 2000;
    failed.actor = "admin";
    failed.strategy_id = "s1";
    failed.path = "a.txt";
    failed.action = "save";
    failed.result = "failed";
    failed.reason = "etag mismatch";
    const int64_t id2 = repo_.insert_strategy_file_audit(failed);
    ASSERT_GT(id2, id1);

    StrategyFileAuditInsert other;
    other.ts = 3000;
    other.actor = "viewer";
    other.strategy_id = "s2";
    other.path = "b.txt";
    other.action = "delete";
    other.result = "ok";
    const int64_t id3 = repo_.insert_strategy_file_audit(other);
    ASSERT_GT(id3, id2);

    // 倒序 + limit 1：拿 id2，has_more=true；再用 before_id=id2 拿 id1，has_more=false。
    bool has_more = true;
    const auto page1 = repo_.list_strategy_file_audit("s1", std::nullopt, 1, has_more);
    ASSERT_EQ(page1.size(), 1u);
    EXPECT_TRUE(has_more);
    EXPECT_EQ(page1[0].id, id2);
    EXPECT_EQ(page1[0].ts, 2000);
    EXPECT_EQ(page1[0].actor, "admin");
    EXPECT_EQ(page1[0].strategy_id, "s1");
    EXPECT_EQ(page1[0].path, "a.txt");
    EXPECT_EQ(page1[0].action, "save");
    EXPECT_FALSE(page1[0].size.has_value());
    EXPECT_FALSE(page1[0].sha256.has_value());
    EXPECT_EQ(page1[0].result, "failed");
    EXPECT_EQ(page1[0].reason, "etag mismatch");

    const auto page2 = repo_.list_strategy_file_audit("s1", id2, 1, has_more);
    ASSERT_EQ(page2.size(), 1u);
    EXPECT_FALSE(has_more);
    EXPECT_EQ(page2[0].id, id1);
    EXPECT_EQ(page2[0].ts, 1000);
    ASSERT_TRUE(page2[0].size.has_value());
    EXPECT_EQ(*page2[0].size, 5);
    ASSERT_TRUE(page2[0].sha256.has_value());
    EXPECT_EQ(*page2[0].sha256, "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824");
    EXPECT_EQ(page2[0].result, "ok");
    EXPECT_EQ(page2[0].reason, "");

    // 同策略恰 2 行时 limit=2：has_more=false，不回多。
    const auto all_s1 = repo_.list_strategy_file_audit("s1", std::nullopt, 2, has_more);
    ASSERT_EQ(all_s1.size(), 2u);
    EXPECT_FALSE(has_more);
    EXPECT_EQ(all_s1[0].id, id2);
    EXPECT_EQ(all_s1[1].id, id1);

    // 策略隔离：s2 只看到自己的行。
    const auto s2_rows = repo_.list_strategy_file_audit("s2", std::nullopt, 10, has_more);
    ASSERT_EQ(s2_rows.size(), 1u);
    EXPECT_EQ(s2_rows[0].id, id3);
    EXPECT_EQ(s2_rows[0].actor, "viewer");

    // limit<=0 防御：空结果、has_more=false。
    const auto empty_page = repo_.list_strategy_file_audit("s1", std::nullopt, 0, has_more);
    EXPECT_TRUE(empty_page.empty());
    EXPECT_FALSE(has_more);

    // 保留期清理：ts < cutoff 的行被删，其余保留。
    StrategyFileAuditInsert old;
    old.ts = 100;
    old.actor = "admin";
    old.strategy_id = "s1";
    old.path = "old.txt";
    old.action = "save";
    old.result = "ok";
    const int64_t old_id = repo_.insert_strategy_file_audit(old);
    ASSERT_GT(old_id, id3);
    EXPECT_EQ(repo_.purge_strategy_file_audit_before(500), 1);
    EXPECT_EQ(repo_.purge_strategy_file_audit_before(50), 0);
    const auto remaining = repo_.list_strategy_file_audit("s1", std::nullopt, 10, has_more);
    ASSERT_EQ(remaining.size(), 2u);
    EXPECT_EQ(remaining[0].id, id2);
    EXPECT_EQ(remaining[1].id, id1);
}

TEST_F(RepositoryTest, StrategyFileBackupInsertFinalizeListAndGet) {
    StrategyFileBackupRow version1;
    version1.strategy_id = "s1";
    version1.kind = "version";
    version1.original_path = "a.txt";
    version1.actor = "admin";
    version1.action = "save";
    version1.created_at = 1000;
    version1.expires_at = int64_t{5000};
    version1.state = "active";
    const int64_t id1 = repo_.insert_strategy_file_backup(version1);
    ASSERT_GT(id1, 0);

    // 未 finalize：backup_path/sha256 空串、size=0、restored_at NULL。
    const auto pending = repo_.get_strategy_file_backup(id1);
    ASSERT_TRUE(pending.has_value());
    EXPECT_EQ(pending->backup_path, "");
    EXPECT_EQ(pending->size, 0);
    EXPECT_EQ(pending->sha256, "");
    EXPECT_EQ(pending->reason, "");
    ASSERT_TRUE(pending->expires_at.has_value());
    EXPECT_EQ(*pending->expires_at, 5000);
    EXPECT_FALSE(pending->restored_at.has_value());
    EXPECT_EQ(pending->state, "active");
    EXPECT_FALSE(repo_.get_strategy_file_backup(99999).has_value());

    ASSERT_TRUE(repo_.finalize_strategy_file_backup(id1, "s1/1", 5, "hash-a"));
    const auto finalized = repo_.get_strategy_file_backup(id1);
    ASSERT_TRUE(finalized.has_value());
    EXPECT_EQ(finalized->backup_path, "s1/1");
    EXPECT_EQ(finalized->size, 5);
    EXPECT_EQ(finalized->sha256, "hash-a");
    EXPECT_FALSE(repo_.finalize_strategy_file_backup(99999, "x", 0, ""));

    // 同策略同原路径的第二个版本（更新、无过期时间）。
    StrategyFileBackupRow version2 = version1;
    version2.created_at = 2000;
    version2.expires_at = std::nullopt;
    const int64_t id2 = repo_.insert_strategy_file_backup(version2);
    ASSERT_GT(id2, id1);
    ASSERT_TRUE(repo_.finalize_strategy_file_backup(id2, "s1/2", 7, "hash-b"));

    // 回收站备份（kind=trash），不计入版本查询。
    StrategyFileBackupRow trash = version1;
    trash.kind = "trash";
    trash.original_path = "dir";
    trash.created_at = 2100;
    trash.expires_at = int64_t{4000};
    const int64_t id3 = repo_.insert_strategy_file_backup(trash);
    ASSERT_GT(id3, id2);
    ASSERT_TRUE(repo_.finalize_strategy_file_backup(id3, "s1/3", 9, "hash-c"));

    // 另一策略的版本，用于验证分组排序。
    StrategyFileBackupRow other_version = version1;
    other_version.strategy_id = "s2";
    other_version.created_at = 1500;
    other_version.expires_at = int64_t{4000};
    const int64_t id4 = repo_.insert_strategy_file_backup(other_version);
    ASSERT_GT(id4, id3);
    ASSERT_TRUE(repo_.finalize_strategy_file_backup(id4, "s2/4", 3, "hash-d"));

    const auto all = repo_.list_strategy_file_backups("s1");
    ASSERT_EQ(all.size(), 3u);
    EXPECT_EQ(all[0].id, id3);
    EXPECT_EQ(all[1].id, id2);
    EXPECT_EQ(all[2].id, id1);

    // 版本查询：state=active AND kind=version AND original_path 匹配，created_at DESC, id DESC。
    const auto versions = repo_.list_strategy_file_versions("s1", "a.txt");
    ASSERT_EQ(versions.size(), 2u);
    EXPECT_EQ(versions[0].id, id2);
    EXPECT_EQ(versions[1].id, id1);

    // 全部活跃版本：strategy_id, original_path, created_at DESC, id DESC。
    const auto all_versions = repo_.list_all_active_strategy_file_versions();
    ASSERT_EQ(all_versions.size(), 3u);
    EXPECT_EQ(all_versions[0].id, id2);
    EXPECT_EQ(all_versions[1].id, id1);
    EXPECT_EQ(all_versions[2].id, id4);

    // 过期查询：active AND expires_at IS NOT NULL AND expires_at <= now，id ASC。
    const auto expired_at_5000 = repo_.list_expired_strategy_file_backups(5000);
    ASSERT_EQ(expired_at_5000.size(), 3u);
    EXPECT_EQ(expired_at_5000[0].id, id1);
    EXPECT_EQ(expired_at_5000[1].id, id3);
    EXPECT_EQ(expired_at_5000[2].id, id4);
    // 边界：3999 时全部未过期（expires_at=4000/5000 严格大于 now）。
    EXPECT_TRUE(repo_.list_expired_strategy_file_backups(3999).empty());

    // mark restored：仅 active 生效；已 restored 不再可 purged，也不出现在过期查询。
    ASSERT_TRUE(repo_.mark_strategy_file_backup_restored(id3, 7000));
    const auto restored = repo_.get_strategy_file_backup(id3);
    ASSERT_TRUE(restored.has_value());
    EXPECT_EQ(restored->state, "restored");
    ASSERT_TRUE(restored->restored_at.has_value());
    EXPECT_EQ(*restored->restored_at, 7000);
    EXPECT_FALSE(repo_.mark_strategy_file_backup_restored(id3, 8000));
    EXPECT_FALSE(repo_.mark_strategy_file_backup_purged(id3));
    EXPECT_EQ(repo_.list_strategy_file_backups("s1").size(), 3u);
    const auto expired_after_restore = repo_.list_expired_strategy_file_backups(5000);
    ASSERT_EQ(expired_after_restore.size(), 2u);
    EXPECT_EQ(expired_after_restore[0].id, id1);
    EXPECT_EQ(expired_after_restore[1].id, id4);

    // mark purged：版本查询与全部活跃版本查询都排除已清理行。
    ASSERT_TRUE(repo_.mark_strategy_file_backup_purged(id2));
    EXPECT_FALSE(repo_.mark_strategy_file_backup_purged(id2));
    EXPECT_FALSE(repo_.mark_strategy_file_backup_restored(id2, 9000));
    const auto versions_after = repo_.list_strategy_file_versions("s1", "a.txt");
    ASSERT_EQ(versions_after.size(), 1u);
    EXPECT_EQ(versions_after[0].id, id1);
    const auto all_after = repo_.list_all_active_strategy_file_versions();
    ASSERT_EQ(all_after.size(), 2u);
    EXPECT_EQ(all_after[0].id, id1);
    EXPECT_EQ(all_after[1].id, id4);

    // 删除元数据行。
    ASSERT_TRUE(repo_.delete_strategy_file_backup(id4));
    EXPECT_FALSE(repo_.get_strategy_file_backup(id4).has_value());
    EXPECT_FALSE(repo_.delete_strategy_file_backup(id4));
}

// 真库文件重开：审计与备份元数据跨重启可见。
TEST(RepositoryStrategyFilePersistenceTest, AuditAndBackupSurviveReopen) {
    dztrader::test::ScopedTempDir temp_dir("dz_webui_repo_strategy_file_persist");
    const auto db_path = temp_dir.path() / "platform.db";
    int64_t audit_id = 0;
    int64_t backup_id = 0;
    {
        Repository repo(db_path);
        StrategyFileAuditInsert audit;
        audit.ts = 100;
        audit.actor = "alice";
        audit.strategy_id = "s1";
        audit.path = "a.txt";
        audit.action = "save";
        audit.size = int64_t{5};
        audit.sha256 = std::string{"deadbeef"};
        audit.result = "ok";
        audit_id = repo.insert_strategy_file_audit(audit);
        ASSERT_GT(audit_id, 0);

        StrategyFileBackupRow backup;
        backup.strategy_id = "s1";
        backup.kind = "version";
        backup.original_path = "a.txt";
        backup.actor = "alice";
        backup.action = "save";
        backup.created_at = 100;
        backup.expires_at = int64_t{12345};
        backup.state = "active";
        backup_id = repo.insert_strategy_file_backup(backup);
        ASSERT_GT(backup_id, 0);
        ASSERT_TRUE(repo.finalize_strategy_file_backup(backup_id, "s1/1", 5, "deadbeef"));
    }
    Repository reopened(db_path);
    bool has_more = false;
    const auto rows = reopened.list_strategy_file_audit("s1", std::nullopt, 10, has_more);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].id, audit_id);
    EXPECT_EQ(rows[0].actor, "alice");
    ASSERT_TRUE(rows[0].sha256.has_value());
    EXPECT_EQ(*rows[0].sha256, "deadbeef");
    const auto backup = reopened.get_strategy_file_backup(backup_id);
    ASSERT_TRUE(backup.has_value());
    EXPECT_EQ(backup->backup_path, "s1/1");
    EXPECT_EQ(backup->state, "active");
    ASSERT_TRUE(backup->expires_at.has_value());
    EXPECT_EQ(*backup->expires_at, 12345);
}

}  // anonymous namespace
}  // namespace dztrader::webui
