#include "repository.h"
#include "db_init.h"

#include <sqlite3.h>
#include <spdlog/spdlog.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/crypto.h>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <sstream>
#include <iomanip>
#include <stdexcept>

namespace dztrader::webui {

// ---------------------------------------------------------------------------
// Password hashing (PBKDF2-SHA256)
// Format: pbkdf2_sha256$iterations$salt_hex$hash_hex
// ---------------------------------------------------------------------------

namespace {
constexpr int PBKDF2_ITERATIONS = 100000;
constexpr size_t SALT_LEN = 16;
constexpr size_t HASH_LEN = 32;  // SHA-256 output
constexpr const char* PREFIX = "pbkdf2_sha256$";
constexpr size_t PREFIX_LEN = 14;  // strlen("pbkdf2_sha256$")
}  // anonymous namespace

std::string hash_password(const std::string& password) {
    unsigned char salt[SALT_LEN];
    if (RAND_bytes(salt, SALT_LEN) != 1) {
        throw std::runtime_error("rand bytes failed");
    }
    char salt_hex[(SALT_LEN * 2) + 1];
    for (size_t i = 0; i < SALT_LEN; i++) {
        snprintf(salt_hex + (i * 2), 3, "%02x", salt[i]);
    }
    salt_hex[SALT_LEN * 2] = '\0';

    unsigned char hash[HASH_LEN];
    if (PKCS5_PBKDF2_HMAC(password.c_str(), static_cast<int>(password.size()), salt, SALT_LEN,
                          PBKDF2_ITERATIONS, EVP_sha256(), HASH_LEN, hash) != 1) {
        throw std::runtime_error("pbkdf2 hmac failed");
    }
    char hash_hex[(HASH_LEN * 2) + 1];
    for (size_t i = 0; i < HASH_LEN; i++) {
        snprintf(hash_hex + (i * 2), 3, "%02x", hash[i]);
    }
    hash_hex[HASH_LEN * 2] = '\0';

    return std::string(PREFIX) + std::to_string(PBKDF2_ITERATIONS) + "$" + salt_hex + "$" +
           hash_hex;
}

bool verify_password(const std::string& password, const std::string& hash) {
    // Format: pbkdf2_sha256$iterations$salt_hex$hash_hex
    if (hash.size() < PREFIX_LEN || hash.compare(0, PREFIX_LEN, PREFIX) != 0) {
        return false;  // unsupported format
    }

    const size_t pos1 = PREFIX_LEN - 1;  // first '$'
    const size_t pos2 = hash.find('$', pos1 + 1);
    const size_t pos3 = hash.find('$', pos2 + 1);
    if (pos2 == std::string::npos || pos3 == std::string::npos) {
        return false;
    }

    int iterations = 0;
    try {
        iterations = std::stoi(hash.substr(pos1 + 1, pos2 - pos1 - 1));
    } catch (...) {
        return false;
    }
    if (iterations <= 0 || iterations > 10000000) {
        return false;  // sanity bound
    }

    const std::string salt_hex = hash.substr(pos2 + 1, pos3 - pos2 - 1);
    std::string stored_hash_hex = hash.substr(pos3 + 1);
    if (salt_hex.size() != SALT_LEN * 2 || stored_hash_hex.size() != HASH_LEN * 2) {
        return false;
    }

    // Convert salt_hex to bytes
    unsigned char salt[SALT_LEN];
    for (size_t i = 0; i < SALT_LEN; i++) {
        unsigned int val = 0;
        if (sscanf(salt_hex.c_str() + (i * 2), "%02x", &val) != 1) {
            return false;
        }
        salt[i] = static_cast<unsigned char>(val);
    }

    unsigned char computed[HASH_LEN];
    if (PKCS5_PBKDF2_HMAC(password.c_str(), static_cast<int>(password.size()), salt, SALT_LEN,
                          iterations, EVP_sha256(), HASH_LEN, computed) != 1) {
        return false;
    }

    char computed_hex[(HASH_LEN * 2) + 1];
    for (size_t i = 0; i < HASH_LEN; i++) {
        snprintf(computed_hex + (i * 2), 3, "%02x", computed[i]);
    }
    computed_hex[HASH_LEN * 2] = '\0';

    // Constant-time comparison (CRYPTO_memcmp)
    return CRYPTO_memcmp(computed_hex, stored_hash_hex.data(), HASH_LEN * 2) == 0;
}

// ---------------------------------------------------------------------------
// Helper: extract a text column, returning empty string for NULL
// ---------------------------------------------------------------------------

namespace {

std::string col_text(sqlite3_stmt* stmt, int col) {
    const auto* ptr = sqlite3_column_text(stmt, col);
    if (ptr) {
        return reinterpret_cast<const char*>(ptr);
    }
    return {};
}

/// 写入新口令 hash 及其副作用（契约 rest §2.2）：改 hash + 自增 token_version
/// （吊销该用户全部既有 JWT/WS 会话）+ 按需置/清 must_change_password。
/// 两个调用方（管理员重置 / 自助改密）只差 must_change_password 的取值，
/// 因此合成一条 UPDATE，避免「改了 hash 忘了吊销会话」这类半截状态。
/// @param must_change_password 0=清除 / 1=置位
/// @return true=目标用户存在且已更新
bool write_password_locked(sqlite3* db,
                           int64_t id,
                           const std::string& new_password,
                           int must_change_password) {
    const std::string password_hash = hash_password(new_password);
    const std::string now = now_iso();
    const char* sql =
        "UPDATE users SET password_hash = ?, updated_at = ?, token_version = token_version + 1, "
        "must_change_password = ? WHERE id = ?";
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, password_hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, now.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, must_change_password);
    sqlite3_bind_int64(stmt, 4, id);
    sqlite3_step(stmt);
    const int changes = sqlite3_changes(db);
    sqlite3_finalize(stmt);
    // 注：旧实现在「改回系统默认口令」时重置 default_password_acknowledged。默认口令长度
    // 8 < kMinPasswordLength，经 REST 已不可能再被设置（契约 rest §1「密码策略」），该分支
    // 成为不可达代码，随 #202 一并删除。默认口令告警由配置缺省位（admin_password_is_default）
    // 与 `password_matches` 实比当前 hash **共同**决定（见 auth_controller.cpp /
    // ws_controller.cpp）， 单独任一条都不足以触发告警。
    return changes > 0;
}

}  // anonymous namespace

// ---------------------------------------------------------------------------
// Free functions declared in repository.h
// ---------------------------------------------------------------------------

void dz_prepare_v2(
    sqlite3* db, const char* sql, int n_byte, sqlite3_stmt** stmt, const char** tail) {
    const int rc = sqlite3_prepare_v2(db, sql, n_byte, stmt, tail);
    if (rc != SQLITE_OK) {
        const std::string err = sqlite3_errmsg(db);
        if (*stmt) {
            sqlite3_finalize(*stmt);
            *stmt = nullptr;
        }
        throw std::runtime_error("sqlite3_prepare_v2 failed: " + err +
                                 " (sql: " + std::string(sql) + ")");
    }
}

std::string now_iso() {
    auto now = std::chrono::system_clock::now();
    auto t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    std::ostringstream ss;
    ss << std::put_time(&tm, "%Y-%m-%dT%H:%M:%SZ");
    return ss.str();
}

// ---------------------------------------------------------------------------
// Repository
// ---------------------------------------------------------------------------

Repository::Repository(const std::filesystem::path& db_path) {
    const int rc = sqlite3_open(db_path.string().c_str(), &db_);
    if (rc != SQLITE_OK) {
        const std::string err = sqlite3_errmsg(db_);
        sqlite3_close(db_);
        throw std::runtime_error("failed to open database: " + err);
    }
    run_schema(db_);
}

Repository::~Repository() {
    if (db_) {
        sqlite3_close(db_);
    }
}

// ---------------------------------------------------------------------------
// User CRUD
// ---------------------------------------------------------------------------

std::optional<User> Repository::get_user_by_id(int64_t id) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT id, username, display_name, email, role, status, "
        "locked_until, failed_login_count, last_login_at, last_login_ip, "
        "created_at, updated_at, default_password_acknowledged, token_version, "
        "must_change_password FROM users WHERE id = ?";
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_int64(stmt, 1, id);

    std::optional<User> result;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        User u;
        u.id = sqlite3_column_int64(stmt, 0);
        u.username = col_text(stmt, 1);
        u.display_name = col_text(stmt, 2);
        u.email = col_text(stmt, 3);
        u.role = col_text(stmt, 4);
        u.status = col_text(stmt, 5);
        u.locked_until = sqlite3_column_int64(stmt, 6);
        u.failed_login_count = sqlite3_column_int(stmt, 7);
        u.last_login_at = col_text(stmt, 8);
        u.last_login_ip = col_text(stmt, 9);
        u.created_at = col_text(stmt, 10);
        u.updated_at = col_text(stmt, 11);
        u.default_password_acknowledged = sqlite3_column_int(stmt, 12);
        u.token_version = sqlite3_column_int64(stmt, 13);
        u.must_change_password = sqlite3_column_int(stmt, 14);
        result = u;
    }
    sqlite3_finalize(stmt);
    return result;
}

std::optional<User> Repository::get_user_by_username(const std::string& username) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT id, username, display_name, email, role, status, "
        "locked_until, failed_login_count, last_login_at, last_login_ip, "
        "created_at, updated_at, default_password_acknowledged, token_version, "
        "must_change_password FROM users WHERE username = ?";
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, username.c_str(), -1, SQLITE_TRANSIENT);

    std::optional<User> result;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        User u;
        u.id = sqlite3_column_int64(stmt, 0);
        u.username = col_text(stmt, 1);
        u.display_name = col_text(stmt, 2);
        u.email = col_text(stmt, 3);
        u.role = col_text(stmt, 4);
        u.status = col_text(stmt, 5);
        u.locked_until = sqlite3_column_int64(stmt, 6);
        u.failed_login_count = sqlite3_column_int(stmt, 7);
        u.last_login_at = col_text(stmt, 8);
        u.last_login_ip = col_text(stmt, 9);
        u.created_at = col_text(stmt, 10);
        u.updated_at = col_text(stmt, 11);
        u.default_password_acknowledged = sqlite3_column_int(stmt, 12);
        u.token_version = sqlite3_column_int64(stmt, 13);
        u.must_change_password = sqlite3_column_int(stmt, 14);
        result = u;
    }
    sqlite3_finalize(stmt);
    return result;
}

std::optional<std::string> Repository::get_password_hash(const std::string& username) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    const char* sql = "SELECT password_hash FROM users WHERE username = ?";
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, username.c_str(), -1, SQLITE_TRANSIENT);
    std::optional<std::string> result;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char* h = sqlite3_column_text(stmt, 0);
        if (h) {
            result = std::string(reinterpret_cast<const char*>(h));
        }
    }
    sqlite3_finalize(stmt);
    return result;
}

Repository::UserListResult Repository::list_users(const std::string& search,
                                                  const std::string& role_filter,
                                                  const std::string& status_filter,
                                                  int page,
                                                  int page_size) {
    std::scoped_lock lk(mutex_);

    std::string where = " WHERE 1=1";
    if (!search.empty()) {
        where += " AND (username LIKE ? OR display_name LIKE ?)";
    }
    if (!role_filter.empty()) {
        where += " AND role = ?";
    }
    if (!status_filter.empty()) {
        where += " AND status = ?";
    }

    // Count query
    const std::string count_sql = "SELECT COUNT(*) FROM users" + where;
    sqlite3_stmt* count_stmt = nullptr;
    dz_prepare_v2(db_, count_sql.c_str(), -1, &count_stmt, nullptr);
    int idx = 1;
    if (!search.empty()) {
        const std::string pattern = "%" + search + "%";
        sqlite3_bind_text(count_stmt, idx++, pattern.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(count_stmt, idx++, pattern.c_str(), -1, SQLITE_TRANSIENT);
    }
    if (!role_filter.empty()) {
        sqlite3_bind_text(count_stmt, idx++, role_filter.c_str(), -1, SQLITE_TRANSIENT);
    }
    if (!status_filter.empty()) {
        sqlite3_bind_text(count_stmt, idx++, status_filter.c_str(), -1, SQLITE_TRANSIENT);
    }

    int total = 0;
    if (sqlite3_step(count_stmt) == SQLITE_ROW) {
        total = sqlite3_column_int(count_stmt, 0);
    }
    sqlite3_finalize(count_stmt);

    // Data query
    const std::string sql =
        "SELECT id, username, display_name, email, role, status, "
        "locked_until, failed_login_count, last_login_at, last_login_ip, "
        "created_at, updated_at, default_password_acknowledged, token_version, "
        "must_change_password FROM users" +
        where + " ORDER BY id LIMIT ? OFFSET ?";
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr);
    idx = 1;
    if (!search.empty()) {
        const std::string pattern = "%" + search + "%";
        sqlite3_bind_text(stmt, idx++, pattern.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, idx++, pattern.c_str(), -1, SQLITE_TRANSIENT);
    }
    if (!role_filter.empty()) {
        sqlite3_bind_text(stmt, idx++, role_filter.c_str(), -1, SQLITE_TRANSIENT);
    }
    if (!status_filter.empty()) {
        sqlite3_bind_text(stmt, idx++, status_filter.c_str(), -1, SQLITE_TRANSIENT);
    }
    int offset = (page - 1) * page_size;
    offset = (std::max)(offset, 0);
    sqlite3_bind_int(stmt, idx++, page_size);
    sqlite3_bind_int(stmt, idx++, offset);

    UserListResult result;
    result.total = total;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        User u;
        u.id = sqlite3_column_int64(stmt, 0);
        u.username = col_text(stmt, 1);
        u.display_name = col_text(stmt, 2);
        u.email = col_text(stmt, 3);
        u.role = col_text(stmt, 4);
        u.status = col_text(stmt, 5);
        u.locked_until = sqlite3_column_int64(stmt, 6);
        u.failed_login_count = sqlite3_column_int(stmt, 7);
        u.last_login_at = col_text(stmt, 8);
        u.last_login_ip = col_text(stmt, 9);
        u.created_at = col_text(stmt, 10);
        u.updated_at = col_text(stmt, 11);
        u.default_password_acknowledged = sqlite3_column_int(stmt, 12);
        u.token_version = sqlite3_column_int64(stmt, 13);
        u.must_change_password = sqlite3_column_int(stmt, 14);
        result.users.push_back(u);
    }
    sqlite3_finalize(stmt);
    return result;
}

int64_t Repository::create_user(const std::string& username,
                                const std::string& display_name,
                                const std::string& email,
                                const std::string& password,
                                const std::string& role) {
    std::scoped_lock lk(mutex_);
    const std::string password_hash = hash_password(password);
    const std::string now = now_iso();

    const char* sql =
        "INSERT INTO users (username, display_name, email, password_hash, "
        "role, status, created_at, updated_at) VALUES (?, ?, ?, ?, ?, 'offline', ?, ?)";
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, username.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, display_name.c_str(), -1, SQLITE_TRANSIENT);
    if (email.empty()) {
        sqlite3_bind_null(stmt, 3);
    } else {
        sqlite3_bind_text(stmt, 3, email.c_str(), -1, SQLITE_TRANSIENT);
    }
    sqlite3_bind_text(stmt, 4, password_hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, role.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, now.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 7, now.c_str(), -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        // users.username UNIQUE（db_init.cpp）：冲突时 step 失败且未插入。
        // 必须显式报错——静默返回 sqlite3_last_insert_rowid 的陈旧值会被调用方
        // 当成新用户 id（REST 层已预检 409，此路径防御并发竞态）
        const std::string err = sqlite3_errmsg(db_);
        sqlite3_finalize(stmt);
        throw std::runtime_error("create user failed: " + err);
    }
    int64_t const id = sqlite3_last_insert_rowid(db_);
    sqlite3_finalize(stmt);
    return id;
}

bool Repository::update_user(int64_t id,
                             const std::string& display_name,
                             const std::string& email,
                             const std::string& role) {
    std::scoped_lock lk(mutex_);
    const std::string now = now_iso();
    const char* sql =
        "UPDATE users SET display_name = ?, email = ?, role = ?, updated_at = ? "
        "WHERE id = ?";
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, display_name.c_str(), -1, SQLITE_TRANSIENT);
    if (email.empty()) {
        sqlite3_bind_null(stmt, 2);
    } else {
        sqlite3_bind_text(stmt, 2, email.c_str(), -1, SQLITE_TRANSIENT);
    }
    sqlite3_bind_text(stmt, 3, role.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, now.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 5, id);
    sqlite3_step(stmt);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes > 0;
}

bool Repository::delete_user(int64_t id) {
    std::scoped_lock lk(mutex_);
    // 按用户偏好以 **JWT 主体（用户名）** 为键（契约 rest §2.13），不是 users.id：删用户
    // 前先按 id 定位用户名清掉他的偏好行。否则同名重建的账户会继承被删用户的列配置，
    // 且表里留下无主行。子查询与删除同一条语句，避免两次 prepare。
    {
        sqlite3_stmt* prefs = nullptr;
        dz_prepare_v2(db_,
                      "DELETE FROM user_preferences WHERE user_id = "
                      "(SELECT username FROM users WHERE id = ?)",
                      -1, &prefs, nullptr);
        sqlite3_bind_int64(prefs, 1, id);
        sqlite3_step(prefs);
        sqlite3_finalize(prefs);
    }
    // 刷新令牌同样以用户名为关联键（契约 rest §2.1）：删用户前先按 id 定位用户名清掉其
    // 刷新令牌行，保证删除后无残留行（与上面 user_preferences 清理同一子查询口径）。
    {
        sqlite3_stmt* tokens = nullptr;
        dz_prepare_v2(db_,
                      "DELETE FROM refresh_tokens WHERE username = "
                      "(SELECT username FROM users WHERE id = ?)",
                      -1, &tokens, nullptr);
        sqlite3_bind_int64(tokens, 1, id);
        sqlite3_step(tokens);
        sqlite3_finalize(tokens);
    }
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, "DELETE FROM users WHERE id = ?", -1, &stmt, nullptr);
    sqlite3_bind_int64(stmt, 1, id);
    sqlite3_step(stmt);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes > 0;
}

bool Repository::update_user_status(int64_t id, const std::string& status) {
    std::scoped_lock lk(mutex_);
    const std::string now = now_iso();
    const char* sql = "UPDATE users SET status = ?, updated_at = ? WHERE id = ?";
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, status.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, now.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, id);
    sqlite3_step(stmt);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes > 0;
}

bool Repository::admin_reset_password(int64_t id, const std::string& new_password) {
    std::scoped_lock lk(mutex_);
    // 契约 rest §2.2：吊销既有会话 + 置强制改密
    return write_password_locked(db_, id, new_password, /*must_change_password=*/1);
}

bool Repository::change_own_password(int64_t id, const std::string& new_password) {
    std::scoped_lock lk(mutex_);
    // 契约 rest §2.2：吊销既有会话（含当前会话）+ 清除强制改密标志
    return write_password_locked(db_, id, new_password, /*must_change_password=*/0);
}

bool Repository::revoke_user_tokens(int64_t id) {
    std::scoped_lock lk(mutex_);
    const char* sql = "UPDATE users SET token_version = token_version + 1 WHERE id = ?";
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_int64(stmt, 1, id);
    sqlite3_step(stmt);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes > 0;
}

bool Repository::password_matches(const std::string& username, const std::string& plain) {
    std::optional<std::string> stored;
    {
        std::scoped_lock lk(mutex_);
        sqlite3_stmt* stmt = nullptr;
        dz_prepare_v2(db_, "SELECT password_hash FROM users WHERE username = ?", -1, &stmt,
                      nullptr);
        sqlite3_bind_text(stmt, 1, username.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char* h = sqlite3_column_text(stmt, 0);
            if (h) {
                stored = std::string(reinterpret_cast<const char*>(h));
            }
        }
        sqlite3_finalize(stmt);
    }
    // verify 在锁外：PBKDF2 是 CPU 密集的，持锁会阻塞其它 DB 访问
    return stored.has_value() && verify_password(plain, *stored);
}

bool Repository::force_password_change_if_default(int64_t id, const std::string& default_password) {
    std::scoped_lock lk(mutex_);
    std::optional<std::string> stored;
    {
        sqlite3_stmt* stmt = nullptr;
        dz_prepare_v2(db_, "SELECT password_hash FROM users WHERE id = ?", -1, &stmt, nullptr);
        sqlite3_bind_int64(stmt, 1, id);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char* h = sqlite3_column_text(stmt, 0);
            if (h) {
                stored = std::string(reinterpret_cast<const char*>(h));
            }
        }
        sqlite3_finalize(stmt);
    }
    if (!stored.has_value() || !verify_password(default_password, *stored)) {
        return false;
    }
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, "UPDATE users SET must_change_password = 1 WHERE id = ?", -1, &stmt,
                  nullptr);
    sqlite3_bind_int64(stmt, 1, id);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return true;
}

bool Repository::ack_default_password(int64_t user_id) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, "UPDATE users SET default_password_acknowledged = 1 WHERE id = ?", -1, &stmt,
                  nullptr);
    sqlite3_bind_int64(stmt, 1, user_id);
    sqlite3_step(stmt);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes > 0;
}

void Repository::increment_failed_login(const std::string& username) {
    std::scoped_lock lk(mutex_);
    const char* sql =
        "UPDATE users SET failed_login_count = failed_login_count + 1 WHERE username = ?";
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, username.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

void Repository::reset_failed_login(const std::string& username) {
    std::scoped_lock lk(mutex_);
    const char* sql = "UPDATE users SET failed_login_count = 0 WHERE username = ?";
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, username.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

void Repository::lock_user(int64_t id, int64_t locked_until) {
    std::scoped_lock lk(mutex_);
    const std::string now = now_iso();
    const char* sql =
        "UPDATE users SET status = 'locked', locked_until = ?, updated_at = ? WHERE id = ?";
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_int64(stmt, 1, locked_until);
    sqlite3_bind_text(stmt, 2, now.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, id);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

void Repository::update_last_login(int64_t id, const std::string& ip) {
    std::scoped_lock lk(mutex_);
    const std::string now = now_iso();
    const char* sql =
        "UPDATE users SET last_login_at = ?, last_login_ip = ?, status = 'online', "
        "updated_at = ? WHERE id = ?";
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, now.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, ip.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, now.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, id);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

// ---------------------------------------------------------------------------
// Login history
// ---------------------------------------------------------------------------

void Repository::add_login_history(const std::string& username,
                                   const std::string& ip,
                                   const std::string& device,
                                   bool success,
                                   const std::string& user_agent,
                                   const std::string& reason) {
    std::scoped_lock lk(mutex_);
    const std::string now = now_iso();
    const char* sql =
        "INSERT INTO login_history (username, ip, device, success, created_at, user_agent, reason) "
        "VALUES (?, ?, ?, ?, ?, ?, ?)";
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, username.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, ip.c_str(), -1, SQLITE_TRANSIENT);
    if (device.empty()) {
        sqlite3_bind_null(stmt, 3);
    } else {
        sqlite3_bind_text(stmt, 3, device.c_str(), -1, SQLITE_TRANSIENT);
    }
    sqlite3_bind_int(stmt, 4, success ? 1 : 0);
    sqlite3_bind_text(stmt, 5, now.c_str(), -1, SQLITE_TRANSIENT);
    if (user_agent.empty()) {
        sqlite3_bind_null(stmt, 6);
    } else {
        sqlite3_bind_text(stmt, 6, user_agent.c_str(), -1, SQLITE_TRANSIENT);
    }
    if (reason.empty()) {
        sqlite3_bind_null(stmt, 7);
    } else {
        sqlite3_bind_text(stmt, 7, reason.c_str(), -1, SQLITE_TRANSIENT);
    }
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

Repository::LoginHistoryResult Repository::get_login_history(
    int page, int page_size, int days, const std::string& start, const std::string& end) {
    std::scoped_lock lk(mutex_);

    // Build the WHERE clause. When explicit start/end ISO timestamps are
    // provided they take precedence over the days-based filter; otherwise we
    // fall back to "last N days" using SQLite's datetime() modifier.
    std::string where;
    const bool use_range = !start.empty() || !end.empty();
    if (use_range) {
        where = "WHERE ";
        std::vector<std::string> conds;
        if (!start.empty()) {
            conds.emplace_back("created_at >= ?");
        }
        if (!end.empty()) {
            conds.emplace_back("created_at <= ?");
        }
        for (size_t i = 0; i < conds.size(); i++) {
            if (i > 0) {
                where += " AND ";
            }
            where += conds[i];
        }
    } else {
        const int safe_days = days > 0 ? days : 1;
        where = "WHERE created_at >= datetime('now', '-" + std::to_string(safe_days) + " days')";
    }

    // Count
    const std::string count_sql = "SELECT COUNT(*) FROM login_history " + where;
    sqlite3_stmt* count_stmt = nullptr;
    dz_prepare_v2(db_, count_sql.c_str(), -1, &count_stmt, nullptr);
    int bind_idx = 1;
    if (use_range && !start.empty()) {
        sqlite3_bind_text(count_stmt, bind_idx++, start.c_str(), -1, SQLITE_TRANSIENT);
    }
    if (use_range && !end.empty()) {
        sqlite3_bind_text(count_stmt, bind_idx++, end.c_str(), -1, SQLITE_TRANSIENT);
    }
    int total = 0;
    if (sqlite3_step(count_stmt) == SQLITE_ROW) {
        total = sqlite3_column_int(count_stmt, 0);
    }
    sqlite3_finalize(count_stmt);

    // Data
    int offset = (page - 1) * page_size;
    offset = (std::max)(offset, 0);
    const std::string sql =
        "SELECT id, username, ip, device, success, created_at, user_agent, reason "
        "FROM login_history " +
        where + " ORDER BY id DESC LIMIT ? OFFSET ?";
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr);
    bind_idx = 1;
    if (use_range && !start.empty()) {
        sqlite3_bind_text(stmt, bind_idx++, start.c_str(), -1, SQLITE_TRANSIENT);
    }
    if (use_range && !end.empty()) {
        sqlite3_bind_text(stmt, bind_idx++, end.c_str(), -1, SQLITE_TRANSIENT);
    }
    sqlite3_bind_int(stmt, bind_idx++, page_size);
    sqlite3_bind_int(stmt, bind_idx++, offset);

    LoginHistoryResult result;
    result.total = total;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        LoginHistoryEntry e;
        e.id = sqlite3_column_int64(stmt, 0);
        e.username = col_text(stmt, 1);
        e.ip = col_text(stmt, 2);
        e.device = col_text(stmt, 3);
        e.success = sqlite3_column_int(stmt, 4) != 0;
        e.created_at = col_text(stmt, 5);
        e.user_agent = col_text(stmt, 6);
        e.reason = col_text(stmt, 7);
        result.entries.push_back(e);
    }
    sqlite3_finalize(stmt);
    return result;
}

// ---------------------------------------------------------------------------
// Security config
// ---------------------------------------------------------------------------

SecurityConfig Repository::get_security_config() {
    std::scoped_lock lk(mutex_);
    SecurityConfig config;
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, "SELECT value FROM security_config WHERE key = ?", -1, &stmt, nullptr);

    auto get_value = [&](const std::string& key) -> std::string {
        sqlite3_bind_text(stmt, 1, key.c_str(), -1, SQLITE_TRANSIENT);
        std::string val;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            val = col_text(stmt, 0);
        }
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
        return val;
    };

    config.login_lockout_enabled = get_value("login_lockout_enabled") == "true";
    config.access_mode = get_value("access_mode");
    const std::string max_attempts = get_value("max_failed_attempts");
    config.max_failed_attempts = max_attempts.empty() ? 5 : std::stoi(max_attempts);
    const std::string lockout_dur = get_value("lockout_duration_sec");
    config.lockout_duration_sec = lockout_dur.empty() ? 900 : std::stoi(lockout_dur);

    sqlite3_finalize(stmt);
    return config;
}

bool Repository::set_security_config(const SecurityConfig& config) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, "INSERT OR REPLACE INTO security_config (key, value) VALUES (?, ?)", -1,
                  &stmt, nullptr);

    auto set_value = [&](const std::string& key, const std::string& value) {
        sqlite3_bind_text(stmt, 1, key.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, value.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(stmt);
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
    };

    set_value("login_lockout_enabled", config.login_lockout_enabled ? "true" : "false");
    set_value("access_mode", config.access_mode);
    set_value("max_failed_attempts", std::to_string(config.max_failed_attempts));
    set_value("lockout_duration_sec", std::to_string(config.lockout_duration_sec));

    sqlite3_finalize(stmt);
    return true;
}

// ---------------------------------------------------------------------------
// IP blacklist / whitelist
// ---------------------------------------------------------------------------

std::vector<IpEntry> Repository::list_blacklist() {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    const char* sql = "SELECT id, ip, reason, source, created_at FROM ip_blacklist ORDER BY id";
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);

    std::vector<IpEntry> result;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        IpEntry e;
        e.id = sqlite3_column_int64(stmt, 0);
        e.ip = col_text(stmt, 1);
        e.reason = col_text(stmt, 2);
        e.source = col_text(stmt, 3);
        e.created_at = col_text(stmt, 4);
        result.push_back(e);
    }
    sqlite3_finalize(stmt);
    return result;
}

bool Repository::add_to_blacklist(const std::string& ip,
                                  const std::string& reason,
                                  const std::string& source) {
    std::scoped_lock lk(mutex_);
    const std::string now = now_iso();
    const char* sql =
        "INSERT OR IGNORE INTO ip_blacklist (ip, reason, source, created_at) "
        "VALUES (?, ?, ?, ?)";
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, ip.c_str(), -1, SQLITE_TRANSIENT);
    if (reason.empty()) {
        sqlite3_bind_null(stmt, 2);
    } else {
        sqlite3_bind_text(stmt, 2, reason.c_str(), -1, SQLITE_TRANSIENT);
    }
    sqlite3_bind_text(stmt, 3, source.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, now.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes > 0;
}

bool Repository::remove_from_blacklist(int64_t id) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, "DELETE FROM ip_blacklist WHERE id = ?", -1, &stmt, nullptr);
    sqlite3_bind_int64(stmt, 1, id);
    sqlite3_step(stmt);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes > 0;
}

std::vector<IpEntry> Repository::list_whitelist() {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT id, ip, reason, '' AS source, created_at FROM ip_whitelist ORDER BY id";
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);

    std::vector<IpEntry> result;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        IpEntry e;
        e.id = sqlite3_column_int64(stmt, 0);
        e.ip = col_text(stmt, 1);
        e.reason = col_text(stmt, 2);
        e.created_at = col_text(stmt, 4);
        result.push_back(e);
    }
    sqlite3_finalize(stmt);
    return result;
}

bool Repository::add_to_whitelist(const std::string& ip, const std::string& reason) {
    std::scoped_lock lk(mutex_);
    const std::string now = now_iso();
    const char* sql =
        "INSERT OR IGNORE INTO ip_whitelist (ip, reason, created_at) VALUES (?, ?, ?)";
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, ip.c_str(), -1, SQLITE_TRANSIENT);
    if (reason.empty()) {
        sqlite3_bind_null(stmt, 2);
    } else {
        sqlite3_bind_text(stmt, 2, reason.c_str(), -1, SQLITE_TRANSIENT);
    }
    sqlite3_bind_text(stmt, 3, now.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes > 0;
}

bool Repository::remove_from_whitelist(int64_t id) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, "DELETE FROM ip_whitelist WHERE id = ?", -1, &stmt, nullptr);
    sqlite3_bind_int64(stmt, 1, id);
    sqlite3_step(stmt);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes > 0;
}

bool Repository::is_ip_blacklisted(const std::string& ip) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, "SELECT 1 FROM ip_blacklist WHERE ip = ?", -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, ip.c_str(), -1, SQLITE_TRANSIENT);
    const bool result = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    return result;
}

bool Repository::is_ip_whitelisted(const std::string& ip) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, "SELECT 1 FROM ip_whitelist WHERE ip = ?", -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, ip.c_str(), -1, SQLITE_TRANSIENT);
    const bool result = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    return result;
}

// ---------------------------------------------------------------------------
// Market sources
// ---------------------------------------------------------------------------

std::vector<MarketSource> Repository::list_market_sources() {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT id, source_type, source_name, display_name, is_added, "
        "created_at, updated_at FROM market_sources ORDER BY id";
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);

    std::vector<MarketSource> result;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        MarketSource s;
        s.id = sqlite3_column_int64(stmt, 0);
        s.source_type = col_text(stmt, 1);
        s.source_name = col_text(stmt, 2);
        s.display_name = col_text(stmt, 3);
        s.is_added = sqlite3_column_int(stmt, 4) != 0;
        s.created_at = col_text(stmt, 5);
        s.updated_at = col_text(stmt, 6);
        result.push_back(s);
    }
    sqlite3_finalize(stmt);
    return result;
}

std::optional<MarketSource> Repository::get_market_source(int64_t id) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT id, source_type, source_name, display_name, is_added, "
        "created_at, updated_at FROM market_sources WHERE id = ?";
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_int64(stmt, 1, id);

    std::optional<MarketSource> result;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        MarketSource s;
        s.id = sqlite3_column_int64(stmt, 0);
        s.source_type = col_text(stmt, 1);
        s.source_name = col_text(stmt, 2);
        s.display_name = col_text(stmt, 3);
        s.is_added = sqlite3_column_int(stmt, 4) != 0;
        s.created_at = col_text(stmt, 5);
        s.updated_at = col_text(stmt, 6);
        result = s;
    }
    sqlite3_finalize(stmt);
    return result;
}

std::optional<MarketSource> Repository::find_market_source_by_source_name(
    const std::string& source_name) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT id, source_type, source_name, display_name, is_added, "
        "created_at, updated_at FROM market_sources WHERE source_name = ?";
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, source_name.c_str(), -1, SQLITE_TRANSIENT);

    std::optional<MarketSource> result;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        MarketSource s;
        s.id = sqlite3_column_int64(stmt, 0);
        s.source_type = col_text(stmt, 1);
        s.source_name = col_text(stmt, 2);
        s.display_name = col_text(stmt, 3);
        s.is_added = sqlite3_column_int(stmt, 4) != 0;
        s.created_at = col_text(stmt, 5);
        s.updated_at = col_text(stmt, 6);
        result = s;
    }
    sqlite3_finalize(stmt);
    return result;
}

int64_t Repository::create_market_source(const std::string& source_type,
                                         const std::string& source_name,
                                         const std::string& display_name) {
    std::scoped_lock lk(mutex_);
    const std::string now = now_iso();
    // 幂等创建/复用: source_name 已存在（UNIQUE 冲突，如 remove 后再次添加）时复位 is_added=1
    // 并刷新 updated_at；display_name 保留 DB 现值不覆盖（用户自定义名不因再添加丢失——
    // available 预填进程名，覆盖会静默丢名）
    const char* sql =
        "INSERT INTO market_sources (source_type, source_name, display_name, "
        "is_added, created_at, updated_at) "
        "VALUES (?, ?, ?, 1, ?, ?) "
        "ON CONFLICT(source_name) DO UPDATE SET "
        "is_added = 1, updated_at = excluded.updated_at";
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, source_type.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, source_name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, display_name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, now.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, now.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    // DO UPDATE 路径不产生新 rowid (last_insert_rowid 为陈旧值),
    // 统一按 source_name 回查 id (幂等复用行)
    int64_t id = 0;
    const char* sel = "SELECT id FROM market_sources WHERE source_name = ?";
    dz_prepare_v2(db_, sel, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, source_name.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        id = sqlite3_column_int64(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return id;
}

bool Repository::update_market_source(int64_t id, const std::string& display_name) {
    std::scoped_lock lk(mutex_);
    const std::string now = now_iso();
    const char* sql =
        "UPDATE market_sources SET display_name = ?, updated_at = ? "
        "WHERE id = ?";
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, display_name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, now.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, id);
    sqlite3_step(stmt);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes > 0;
}

bool Repository::set_market_source_added(int64_t id, bool added) {
    std::scoped_lock lk(mutex_);
    const char* sql = "UPDATE market_sources SET is_added = ?, updated_at = ? WHERE id = ?";
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_int(stmt, 1, added ? 1 : 0);
    sqlite3_bind_text(stmt, 2, now_iso().c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, id);
    sqlite3_step(stmt);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes > 0;
}

bool Repository::delete_market_source(int64_t id) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, "DELETE FROM market_sources WHERE id = ?", -1, &stmt, nullptr);
    sqlite3_bind_int64(stmt, 1, id);
    sqlite3_step(stmt);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes > 0;
}

// ---------------------------------------------------------------------------
// 交易账户注册表（契约 td-config §5 / rest §2.9.9）
// 持久层存 account_id → gateway 与 account_name 三列；enabled 由配置帧覆盖，不落库。
// ---------------------------------------------------------------------------

std::vector<TdAccountRegistryRow> Repository::list_td_account_registry() {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_,
                  "SELECT account_id, gateway, account_name FROM td_account_registry "
                  "ORDER BY account_id",
                  -1, &stmt, nullptr);
    std::vector<TdAccountRegistryRow> result;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        TdAccountRegistryRow row;
        row.account_id = col_text(stmt, 0);
        row.gateway = col_text(stmt, 1);
        row.account_name = col_text(stmt, 2);
        result.push_back(std::move(row));
    }
    sqlite3_finalize(stmt);
    return result;
}

bool Repository::replace_td_account_registry_for_gateway(
    const std::string& gateway, const std::vector<TdAccountRegistryRow>& rows) {
    std::scoped_lock lk(mutex_);
    // 单事务：整组替换要么全生效要么全回滚，避免"删了旧的没插新的"这种半截状态
    sqlite3_exec(db_, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr);
    const auto rollback = [this] { sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr); };

    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, "DELETE FROM td_account_registry WHERE gateway = ?", -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, gateway.c_str(), -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        rollback();
        return false;
    }

    // account_id 是主键（全局唯一，契约 td-config §5）：跨网关冲突时整组失败而不是静默
    // 覆盖——静默覆盖会让另一个网关持久层的账户凭空消失（同 id 属两个网关本就是错误状态，
    // 配置帧 reconcile 会以帧为权威先自愈，这里只需不制造额外损伤）。
    dz_prepare_v2(db_,
                  "INSERT INTO td_account_registry (account_id, gateway, account_name) "
                  "VALUES (?, ?, ?) "
                  "ON CONFLICT(account_id) DO UPDATE SET gateway = excluded.gateway, "
                  "account_name = excluded.account_name",
                  -1, &stmt, nullptr);
    bool ok = true;
    for (const auto& row : rows) {
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
        sqlite3_bind_text(stmt, 1, row.account_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, gateway.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, row.account_name.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            ok = false;
            break;
        }
    }
    sqlite3_finalize(stmt);
    if (!ok) {
        rollback();
        return false;
    }
    const int commit_rc = sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr);
    return commit_rc == SQLITE_OK;
}

bool Repository::delete_td_account_registry_by_gateway(const std::string& gateway) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, "DELETE FROM td_account_registry WHERE gateway = ?", -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, gateway.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes > 0;
}

// ---------------------------------------------------------------------------
// 用户偏好（契约 rest §2.13；ADR 0084）
// 持久层只做行读写；value_json 的解释 / RFC 7386 合并 / 形状校验在 UserPreferenceService。
// `user_id` 是 JWT 主体（当前实现 = 用户名），不是 users.id——列名沿用契约存储形状。
// ---------------------------------------------------------------------------

std::optional<UserPreferenceRow> Repository::get_user_preference(const std::string& user_id,
                                                                 const std::string& pref_key) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_,
                  "SELECT value_json, version, updated_at FROM user_preferences "
                  "WHERE user_id = ? AND pref_key = ?",
                  -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, user_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, pref_key.c_str(), -1, SQLITE_TRANSIENT);

    std::optional<UserPreferenceRow> result;
    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        UserPreferenceRow row;
        row.value_json = col_text(stmt, 0);
        row.version = sqlite3_column_int64(stmt, 1);
        row.updated_at = col_text(stmt, 2);
        result = row;
    } else if (rc != SQLITE_DONE) {
        // 读失败不得悄悄当成「没有这一行」：调用方（service）要能区分「空配置」与
        // 「存储不可用」，并回 500 而不是 200 value=null（契约 §2.13 错误表）。
        const std::string err = sqlite3_errmsg(db_);
        sqlite3_finalize(stmt);
        throw std::runtime_error("sqlite3_step failed: " + err);
    }
    sqlite3_finalize(stmt);
    return result;
}

bool Repository::put_user_preference(const std::string& user_id,
                                     const std::string& pref_key,
                                     const std::string& value_json,
                                     int64_t version,
                                     const std::string& updated_at) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_,
                  "INSERT INTO user_preferences (user_id, pref_key, value_json, version, "
                  "updated_at) VALUES (?, ?, ?, ?, ?) "
                  "ON CONFLICT(user_id, pref_key) DO UPDATE SET "
                  "value_json = excluded.value_json, version = excluded.version, "
                  "updated_at = excluded.updated_at",
                  -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, user_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, pref_key.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, value_json.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, version);
    sqlite3_bind_text(stmt, 5, updated_at.c_str(), -1, SQLITE_TRANSIENT);
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        const std::string err = sqlite3_errmsg(db_);
        sqlite3_finalize(stmt);
        throw std::runtime_error("sqlite3_step failed: " + err);
    }
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes > 0;
}

// ---------------------------------------------------------------------------
// 刷新令牌（契约 rest §2.1 / ADR 0094）
// 持久层只按 token_hash（SHA-256 哈希）读写行，不接触明文令牌。
// ---------------------------------------------------------------------------

bool Repository::insert_refresh_token(const std::string& token_hash,
                                      const std::string& username,
                                      int64_t token_version,
                                      int64_t expires_at,
                                      int64_t created_at) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_,
                  "INSERT INTO refresh_tokens "
                  "(token_hash, username, token_version, expires_at, created_at) "
                  "VALUES (?, ?, ?, ?, ?)",
                  -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, token_hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, username.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, token_version);
    sqlite3_bind_int64(stmt, 4, expires_at);
    sqlite3_bind_int64(stmt, 5, created_at);
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        const std::string err = sqlite3_errmsg(db_);
        sqlite3_finalize(stmt);
        throw std::runtime_error("insert refresh token failed: " + err);
    }
    sqlite3_finalize(stmt);
    return true;
}

std::optional<RefreshTokenRow> Repository::get_refresh_token(const std::string& token_hash) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_,
                  "SELECT token_hash, username, token_version, expires_at, created_at, "
                  "revoked_at, replaced_by FROM refresh_tokens WHERE token_hash = ?",
                  -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, token_hash.c_str(), -1, SQLITE_TRANSIENT);
    std::optional<RefreshTokenRow> result;
    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        RefreshTokenRow row;
        row.token_hash = col_text(stmt, 0);
        row.username = col_text(stmt, 1);
        row.token_version = sqlite3_column_int64(stmt, 2);
        row.expires_at = sqlite3_column_int64(stmt, 3);
        row.created_at = sqlite3_column_int64(stmt, 4);
        if (sqlite3_column_type(stmt, 5) != SQLITE_NULL) {
            row.revoked_at = sqlite3_column_int64(stmt, 5);
        }
        if (sqlite3_column_type(stmt, 6) != SQLITE_NULL) {
            row.replaced_by = col_text(stmt, 6);
        }
        result = std::move(row);
    } else if (rc != SQLITE_DONE) {
        const std::string err = sqlite3_errmsg(db_);
        sqlite3_finalize(stmt);
        throw std::runtime_error("sqlite3_step failed: " + err);
    }
    sqlite3_finalize(stmt);
    return result;
}

std::optional<RefreshTokenOwner> Repository::validate_refresh_token(const std::string& token_hash,
                                                                    int64_t now) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_,
                  "SELECT u.id, rt.username, rt.token_version FROM refresh_tokens rt "
                  "JOIN users u ON u.username = rt.username "
                  "WHERE rt.token_hash = ? AND rt.revoked_at IS NULL AND rt.expires_at > ? "
                  "AND rt.token_version = u.token_version AND u.status != 'disabled'",
                  -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, token_hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, now);
    std::optional<RefreshTokenOwner> result;
    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        RefreshTokenOwner owner;
        owner.user_id = sqlite3_column_int64(stmt, 0);
        owner.username = col_text(stmt, 1);
        owner.token_version = sqlite3_column_int64(stmt, 2);
        result = std::move(owner);
    } else if (rc != SQLITE_DONE) {
        const std::string err = sqlite3_errmsg(db_);
        sqlite3_finalize(stmt);
        throw std::runtime_error("sqlite3_step failed: " + err);
    }
    sqlite3_finalize(stmt);
    return result;
}

bool Repository::rotate_refresh_token(const std::string& old_hash,
                                      const std::string& new_hash,
                                      int64_t expires_at,
                                      int64_t now) {
    std::scoped_lock lk(mutex_);
    // 单事务：旧行吊销 + 新行插入要么全生效要么全回滚，并发轮换同一令牌只有一个能成功
    if (sqlite3_exec(db_, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK) {
        return false;
    }
    const auto rollback = [this] { sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr); };

    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_,
                  "UPDATE refresh_tokens SET revoked_at = ?, replaced_by = ? "
                  "WHERE token_hash = ? AND revoked_at IS NULL",
                  -1, &stmt, nullptr);
    sqlite3_bind_int64(stmt, 1, now);
    sqlite3_bind_text(stmt, 2, new_hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, old_hash.c_str(), -1, SQLITE_TRANSIENT);
    const int update_rc = sqlite3_step(stmt);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    if (update_rc != SQLITE_DONE || changes != 1) {
        rollback();
        return false;
    }

    // 以旧行的 username / token_version 派生新行（契约 rest §2.1：同 token_version）
    std::string username;
    int64_t token_version = 0;
    dz_prepare_v2(db_, "SELECT username, token_version FROM refresh_tokens WHERE token_hash = ?",
                  -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, old_hash.c_str(), -1, SQLITE_TRANSIENT);
    const int select_rc = sqlite3_step(stmt);
    if (select_rc == SQLITE_ROW) {
        username = col_text(stmt, 0);
        token_version = sqlite3_column_int64(stmt, 1);
    }
    sqlite3_finalize(stmt);
    if (select_rc != SQLITE_ROW) {
        rollback();
        return false;
    }

    dz_prepare_v2(db_,
                  "INSERT INTO refresh_tokens "
                  "(token_hash, username, token_version, expires_at, created_at) "
                  "VALUES (?, ?, ?, ?, ?)",
                  -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, new_hash.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, username.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, token_version);
    sqlite3_bind_int64(stmt, 4, expires_at);
    sqlite3_bind_int64(stmt, 5, now);
    const int insert_rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (insert_rc != SQLITE_DONE) {
        rollback();
        return false;
    }

    const int commit_rc = sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr);
    if (commit_rc != SQLITE_OK) {
        rollback();
        return false;
    }
    return true;
}

int Repository::revoke_all_refresh_tokens(const std::string& username, int64_t now) {
    std::scoped_lock lk(mutex_);
    const char* sql =
        "UPDATE refresh_tokens SET revoked_at = ? WHERE username = ? AND revoked_at IS NULL";
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, sql, -1, &stmt, nullptr);
    sqlite3_bind_int64(stmt, 1, now);
    sqlite3_bind_text(stmt, 2, username.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes;
}

// ---------------------------------------------------------------------------
// 策略文件审计 / 备份元数据（契约 rest §2.14 / issue #1316）
// 文件内容永不进 SQLite：本层只读写审计与备份元数据行。
// ---------------------------------------------------------------------------

namespace {

StrategyFileAuditRow read_strategy_file_audit_row(sqlite3_stmt* stmt) {
    StrategyFileAuditRow row;
    row.id = sqlite3_column_int64(stmt, 0);
    row.ts = sqlite3_column_int64(stmt, 1);
    row.actor = col_text(stmt, 2);
    row.strategy_id = col_text(stmt, 3);
    row.path = col_text(stmt, 4);
    row.action = col_text(stmt, 5);
    if (sqlite3_column_type(stmt, 6) != SQLITE_NULL) {
        row.size = sqlite3_column_int64(stmt, 6);
    }
    if (sqlite3_column_type(stmt, 7) != SQLITE_NULL) {
        row.sha256 = col_text(stmt, 7);
    }
    row.result = col_text(stmt, 8);
    row.reason = col_text(stmt, 9);
    return row;
}

StrategyFileBackupRow read_strategy_file_backup_row(sqlite3_stmt* stmt) {
    StrategyFileBackupRow row;
    row.id = sqlite3_column_int64(stmt, 0);
    row.strategy_id = col_text(stmt, 1);
    row.kind = col_text(stmt, 2);
    row.original_path = col_text(stmt, 3);
    row.backup_path = col_text(stmt, 4);
    row.size = sqlite3_column_int64(stmt, 5);
    row.sha256 = col_text(stmt, 6);
    row.actor = col_text(stmt, 7);
    row.action = col_text(stmt, 8);
    row.reason = col_text(stmt, 9);
    row.created_at = sqlite3_column_int64(stmt, 10);
    if (sqlite3_column_type(stmt, 11) != SQLITE_NULL) {
        row.expires_at = sqlite3_column_int64(stmt, 11);
    }
    row.state = col_text(stmt, 12);
    if (sqlite3_column_type(stmt, 13) != SQLITE_NULL) {
        row.restored_at = sqlite3_column_int64(stmt, 13);
    }
    return row;
}

void throw_step_failure(sqlite3* db, sqlite3_stmt* stmt, const char* what) {
    const std::string err = sqlite3_errmsg(db);
    sqlite3_finalize(stmt);
    throw std::runtime_error(std::string(what) + ": " + err);
}

}  // namespace

int64_t Repository::insert_strategy_file_audit(const StrategyFileAuditInsert& row) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_,
                  "INSERT INTO strategy_file_audit "
                  "(ts, actor, strategy_id, path, action, size, sha256, result, reason) "
                  "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)",
                  -1, &stmt, nullptr);
    sqlite3_bind_int64(stmt, 1, row.ts);
    sqlite3_bind_text(stmt, 2, row.actor.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, row.strategy_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, row.path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, row.action.c_str(), -1, SQLITE_TRANSIENT);
    if (row.size.has_value()) {
        sqlite3_bind_int64(stmt, 6, *row.size);
    } else {
        sqlite3_bind_null(stmt, 6);
    }
    if (row.sha256.has_value()) {
        sqlite3_bind_text(stmt, 7, row.sha256->c_str(), -1, SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(stmt, 7);
    }
    sqlite3_bind_text(stmt, 8, row.result.c_str(), -1, SQLITE_TRANSIENT);
    if (row.reason.empty()) {
        sqlite3_bind_null(stmt, 9);
    } else {
        sqlite3_bind_text(stmt, 9, row.reason.c_str(), -1, SQLITE_TRANSIENT);
    }
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        throw_step_failure(db_, stmt, "insert strategy file audit failed");
    }
    const int64_t id = sqlite3_last_insert_rowid(db_);
    sqlite3_finalize(stmt);
    return id;
}

std::vector<StrategyFileAuditRow> Repository::list_strategy_file_audit(
    const std::string& strategy_id, std::optional<int64_t> before_id, int limit, bool& has_more) {
    std::scoped_lock lk(mutex_);
    has_more = false;
    std::vector<StrategyFileAuditRow> rows;
    if (limit <= 0) {
        return rows;
    }
    sqlite3_stmt* stmt = nullptr;
    if (before_id.has_value()) {
        dz_prepare_v2(db_,
                      "SELECT id, ts, actor, strategy_id, path, action, size, sha256, result, "
                      "reason FROM strategy_file_audit WHERE strategy_id = ? AND id < ? "
                      "ORDER BY id DESC LIMIT ?",
                      -1, &stmt, nullptr);
        sqlite3_bind_text(stmt, 1, strategy_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 2, *before_id);
        sqlite3_bind_int64(stmt, 3, static_cast<int64_t>(limit) + 1);
    } else {
        dz_prepare_v2(db_,
                      "SELECT id, ts, actor, strategy_id, path, action, size, sha256, result, "
                      "reason FROM strategy_file_audit WHERE strategy_id = ? "
                      "ORDER BY id DESC LIMIT ?",
                      -1, &stmt, nullptr);
        sqlite3_bind_text(stmt, 1, strategy_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 2, static_cast<int64_t>(limit) + 1);
    }
    int rc = SQLITE_ROW;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        rows.push_back(read_strategy_file_audit_row(stmt));
    }
    if (rc != SQLITE_DONE) {
        throw_step_failure(db_, stmt, "list strategy file audit failed");
    }
    sqlite3_finalize(stmt);
    const auto max_rows = static_cast<std::size_t>(limit);
    if (rows.size() > max_rows) {
        rows.resize(max_rows);
        has_more = true;
    }
    return rows;
}

int64_t Repository::purge_strategy_file_audit_before(int64_t cutoff_ts) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, "DELETE FROM strategy_file_audit WHERE ts < ?", -1, &stmt, nullptr);
    sqlite3_bind_int64(stmt, 1, cutoff_ts);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        throw_step_failure(db_, stmt, "delete strategy file audit failed");
    }
    const int64_t changes = static_cast<int64_t>(sqlite3_changes(db_));
    sqlite3_finalize(stmt);
    return changes;
}

int64_t Repository::insert_strategy_file_backup(const StrategyFileBackupRow& row) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_,
                  "INSERT INTO strategy_file_backups "
                  "(strategy_id, kind, original_path, backup_path, size, sha256, actor, action, "
                  "reason, created_at, expires_at, state, restored_at) "
                  "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
                  -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, row.strategy_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, row.kind.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, row.original_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, row.backup_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 5, row.size);
    sqlite3_bind_text(stmt, 6, row.sha256.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 7, row.actor.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 8, row.action.c_str(), -1, SQLITE_TRANSIENT);
    if (row.reason.empty()) {
        sqlite3_bind_null(stmt, 9);
    } else {
        sqlite3_bind_text(stmt, 9, row.reason.c_str(), -1, SQLITE_TRANSIENT);
    }
    sqlite3_bind_int64(stmt, 10, row.created_at);
    if (row.expires_at.has_value()) {
        sqlite3_bind_int64(stmt, 11, *row.expires_at);
    } else {
        sqlite3_bind_null(stmt, 11);
    }
    sqlite3_bind_text(stmt, 12, row.state.c_str(), -1, SQLITE_TRANSIENT);
    if (row.restored_at.has_value()) {
        sqlite3_bind_int64(stmt, 13, *row.restored_at);
    } else {
        sqlite3_bind_null(stmt, 13);
    }
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        throw_step_failure(db_, stmt, "insert strategy file backup failed");
    }
    const int64_t id = sqlite3_last_insert_rowid(db_);
    sqlite3_finalize(stmt);
    return id;
}

bool Repository::finalize_strategy_file_backup(int64_t id,
                                               const std::string& backup_path,
                                               int64_t size,
                                               const std::string& sha256) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_,
                  "UPDATE strategy_file_backups SET backup_path = ?, size = ?, sha256 = ? "
                  "WHERE id = ?",
                  -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, backup_path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, size);
    sqlite3_bind_text(stmt, 3, sha256.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        throw_step_failure(db_, stmt, "finalize strategy file backup failed");
    }
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes > 0;
}

bool Repository::delete_strategy_file_backup(int64_t id) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_, "DELETE FROM strategy_file_backups WHERE id = ?", -1, &stmt, nullptr);
    sqlite3_bind_int64(stmt, 1, id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        throw_step_failure(db_, stmt, "delete strategy file backup failed");
    }
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes > 0;
}

std::optional<StrategyFileBackupRow> Repository::get_strategy_file_backup(int64_t id) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_,
                  "SELECT id, strategy_id, kind, original_path, backup_path, size, sha256, actor, "
                  "action, reason, created_at, expires_at, state, restored_at "
                  "FROM strategy_file_backups WHERE id = ?",
                  -1, &stmt, nullptr);
    sqlite3_bind_int64(stmt, 1, id);
    std::optional<StrategyFileBackupRow> result;
    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        result = read_strategy_file_backup_row(stmt);
    } else if (rc != SQLITE_DONE) {
        throw_step_failure(db_, stmt, "get strategy file backup failed");
    }
    sqlite3_finalize(stmt);
    return result;
}

std::vector<StrategyFileBackupRow> Repository::list_strategy_file_backups(
    const std::string& strategy_id) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_,
                  "SELECT id, strategy_id, kind, original_path, backup_path, size, sha256, actor, "
                  "action, reason, created_at, expires_at, state, restored_at "
                  "FROM strategy_file_backups WHERE strategy_id = ? ORDER BY id DESC",
                  -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, strategy_id.c_str(), -1, SQLITE_TRANSIENT);
    std::vector<StrategyFileBackupRow> rows;
    int rc = SQLITE_ROW;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        rows.push_back(read_strategy_file_backup_row(stmt));
    }
    if (rc != SQLITE_DONE) {
        throw_step_failure(db_, stmt, "list strategy file backups failed");
    }
    sqlite3_finalize(stmt);
    return rows;
}

bool Repository::mark_strategy_file_backup_restored(int64_t id, int64_t restored_at) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_,
                  "UPDATE strategy_file_backups SET state = 'restored', restored_at = ? "
                  "WHERE id = ? AND state = 'active'",
                  -1, &stmt, nullptr);
    sqlite3_bind_int64(stmt, 1, restored_at);
    sqlite3_bind_int64(stmt, 2, id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        throw_step_failure(db_, stmt, "mark strategy file backup restored failed");
    }
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes > 0;
}

bool Repository::mark_strategy_file_backup_purged(int64_t id) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_,
                  "UPDATE strategy_file_backups SET state = 'purged' "
                  "WHERE id = ? AND state = 'active'",
                  -1, &stmt, nullptr);
    sqlite3_bind_int64(stmt, 1, id);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        throw_step_failure(db_, stmt, "mark strategy file backup purged failed");
    }
    const int changes = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return changes > 0;
}

std::vector<StrategyFileBackupRow> Repository::list_expired_strategy_file_backups(int64_t now_ms) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_,
                  "SELECT id, strategy_id, kind, original_path, backup_path, size, sha256, actor, "
                  "action, reason, created_at, expires_at, state, restored_at "
                  "FROM strategy_file_backups "
                  "WHERE state = 'active' AND expires_at IS NOT NULL AND expires_at <= ? "
                  "ORDER BY id ASC",
                  -1, &stmt, nullptr);
    sqlite3_bind_int64(stmt, 1, now_ms);
    std::vector<StrategyFileBackupRow> rows;
    int rc = SQLITE_ROW;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        rows.push_back(read_strategy_file_backup_row(stmt));
    }
    if (rc != SQLITE_DONE) {
        throw_step_failure(db_, stmt, "list expired strategy file backups failed");
    }
    sqlite3_finalize(stmt);
    return rows;
}

std::vector<StrategyFileBackupRow> Repository::list_strategy_file_versions(
    const std::string& strategy_id, const std::string& original_path) {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_,
                  "SELECT id, strategy_id, kind, original_path, backup_path, size, sha256, actor, "
                  "action, reason, created_at, expires_at, state, restored_at "
                  "FROM strategy_file_backups "
                  "WHERE state = 'active' AND kind = 'version' AND strategy_id = ? "
                  "AND original_path = ? ORDER BY created_at DESC, id DESC",
                  -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, strategy_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, original_path.c_str(), -1, SQLITE_TRANSIENT);
    std::vector<StrategyFileBackupRow> rows;
    int rc = SQLITE_ROW;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        rows.push_back(read_strategy_file_backup_row(stmt));
    }
    if (rc != SQLITE_DONE) {
        throw_step_failure(db_, stmt, "list strategy file versions failed");
    }
    sqlite3_finalize(stmt);
    return rows;
}

std::vector<StrategyFileBackupRow> Repository::list_all_active_strategy_file_versions() {
    std::scoped_lock lk(mutex_);
    sqlite3_stmt* stmt = nullptr;
    dz_prepare_v2(db_,
                  "SELECT id, strategy_id, kind, original_path, backup_path, size, sha256, actor, "
                  "action, reason, created_at, expires_at, state, restored_at "
                  "FROM strategy_file_backups WHERE state = 'active' AND kind = 'version' "
                  "ORDER BY strategy_id ASC, original_path ASC, created_at DESC, id DESC",
                  -1, &stmt, nullptr);
    std::vector<StrategyFileBackupRow> rows;
    int rc = SQLITE_ROW;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        rows.push_back(read_strategy_file_backup_row(stmt));
    }
    if (rc != SQLITE_DONE) {
        throw_step_failure(db_, stmt, "list active strategy file versions failed");
    }
    sqlite3_finalize(stmt);
    return rows;
}

}  // namespace dztrader::webui
