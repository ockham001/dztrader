#ifndef DZTRADER_WEBUI_REPOSITORY_H_
#define DZTRADER_WEBUI_REPOSITORY_H_

#include <string>
#include <vector>
#include <optional>
#include <cstdint>
#include <filesystem>
#include <mutex>
struct sqlite3;
struct sqlite3_stmt;

namespace dztrader::webui {

/// Wrapper for sqlite3_prepare_v2 that throws std::runtime_error on failure.
void dz_prepare_v2(
    sqlite3* db, const char* sql, int n_byte, sqlite3_stmt** stmt, const char** tail);

/// Current UTC time in ISO 8601 format (e.g. "2026-07-12T08:30:00Z").
std::string now_iso();

// Data structure definitions

struct User {
    int64_t id = 0;
    std::string username;
    std::string display_name;
    std::string email;
    std::string role;    ///< "admin" | "user"
    std::string status;  ///< "online" | "offline" | "disabled" | "locked"
    int64_t locked_until = 0;
    int failed_login_count = 0;
    std::string last_login_at;
    std::string last_login_ip;
    std::string created_at;
    std::string updated_at;
    int default_password_acknowledged = 0;  ///< 默认密码告警确认标志(0=未确认,1=已确认)
    /// JWT 吊销版本号（契约 rest §1「会话吊销」）：签发时写入 token 的 `ver` claim，
    /// 改密/重置/禁用时自增，使既有 token 与 WS 连接立即失效
    int64_t token_version = 0;
    /// 是否必须下次登录改密（0=否,1=是）：管理员重置口令后置位，
    /// 自助改密成功后清除；置位期间除改密与 /api/user/me 外全部拒绝
    int must_change_password = 0;
};

struct LoginHistoryEntry {
    int64_t id = 0;
    std::string username;
    std::string ip;
    std::string device;
    bool success = false;
    std::string created_at;
    std::string user_agent;
    std::string reason;
};

struct IpEntry {
    int64_t id = 0;
    std::string ip;
    std::string reason;
    std::string source;  ///< "auto" | "manual"
    std::string created_at;
};

struct MarketSource {
    int64_t id = 0;
    std::string source_type;
    std::string source_name;
    std::string display_name;
    bool is_added = true;
    std::string created_at;
    std::string updated_at;
};

struct SecurityConfig {
    bool login_lockout_enabled = true;
    std::string access_mode;  ///< "auto" | "whitelist" | "blacklist"
    int max_failed_attempts = 5;
    int lockout_duration_sec = 900;
};

/// 交易账户注册表持久化行（契约 td-config §5 / rest §2.9.9）：
/// platform.db 存 `account_id → gateway` 与 `account_name` 三列；`enabled` 不持久化。
struct TdAccountRegistryRow {
    std::string account_id;
    std::string gateway;
    /// 展示名（ADR 0056 决策 3）；旧库加列迁移后为**空串**（前端回落 `account_id`，
    /// rest §2.9.9 已知降级），配置帧到达即 reconcile 出真值。
    std::string account_name;
};

/// 按用户偏好持久化行（契约 rest §2.13）：`value_json` 是偏好值的 JSON 原文；`version`
/// 是该偏好的**结构版本号**（服务端按已登记键维护，写入时落库）；`updated_at` 是最后
/// 成功写入的 UTC ISO 8601。`user_id` 的语义是 JWT 主体（当前实现 = 用户名）。
struct UserPreferenceRow {
    std::string value_json;
    int64_t version = 0;
    std::string updated_at;
};

/// 刷新令牌持久化行（契约 rest §2.1 `refresh_tokens` 表）：`token_hash` 是明文令牌的
/// SHA-256 十六进制摘要（64 字符），明文永不明文落库。时间戳均为绝对 Unix 秒。
struct RefreshTokenRow {
    std::string token_hash;
    std::string username;
    int64_t token_version = 0;
    int64_t expires_at = 0;
    int64_t created_at = 0;
    std::optional<int64_t> revoked_at;
    std::optional<std::string> replaced_by;
};

/// 有效刷新令牌校验通过后的归属信息（契约 rest §2.1 刷新校验）。
struct RefreshTokenOwner {
    int64_t user_id = 0;
    std::string username;
    int64_t token_version = 0;
};

/// 策略文件审计行（契约 rest §2.14 / issue #1316）：platform.db 的 `strategy_file_audit`
/// 表。追加式写入，不存文件内容；`ts` 为 epoch 毫秒，`size` / `sha256` 可为 NULL，
/// `reason` 空串 = 无。
struct StrategyFileAuditRow {
    int64_t id = 0;
    int64_t ts = 0;
    std::string actor;
    std::string strategy_id;
    std::string path;
    std::string action;
    std::optional<int64_t> size;
    std::optional<std::string> sha256;
    std::string result;  ///< "ok" | "failed"
    std::string reason;
};

/// 审计插入参数（无 id；其余字段语义同 `StrategyFileAuditRow`）。
struct StrategyFileAuditInsert {
    int64_t ts = 0;
    std::string actor;
    std::string strategy_id;
    std::string path;
    std::string action;
    std::optional<int64_t> size;
    std::optional<std::string> sha256;
    std::string result;
    std::string reason;
};

/// 策略文件备份元数据行（契约 rest §2.14 / issue #1316）：platform.db 的
/// `strategy_file_backups` 表。只存元数据，备份内容在独立备份区。
/// `backup_path` 是相对备份根的 `<strategy_id>/<id>`（未 finalize 前可为空串）；
/// 时间戳均为 epoch 毫秒；`state` 取值 "active" | "restored" | "purged"。
struct StrategyFileBackupRow {
    int64_t id = 0;
    std::string strategy_id;
    std::string kind;  ///< "version" | "trash"
    std::string original_path;
    std::string backup_path;
    int64_t size = 0;
    std::string sha256;
    std::string actor;
    std::string action;
    std::string reason;
    int64_t created_at = 0;
    std::optional<int64_t> expires_at;
    std::string state;
    std::optional<int64_t> restored_at;
};

/// Password hashing (PBKDF2-SHA256, format: pbkdf2_sha256$iterations$salt_hex$hash_hex).
std::string hash_password(const std::string& password);
bool verify_password(const std::string& password, const std::string& hash);

class Repository {
public:
    explicit Repository(const std::filesystem::path& db_path);
    ~Repository();

    // User CRUD
    std::optional<User> get_user_by_id(int64_t id);
    std::optional<User> get_user_by_username(const std::string& username);
    /// Returns just the password hash for verification. nullopt if user not found.
    std::optional<std::string> get_password_hash(const std::string& username);
    struct UserListResult {
        std::vector<User> users;
        int total = 0;
    };
    UserListResult list_users(const std::string& search,
                              const std::string& role_filter,
                              const std::string& status_filter,
                              int page,
                              int page_size);
    /// 创建用户并返回新用户 id。
    /// @throws std::runtime_error 插入失败（如 username 唯一约束冲突）
    int64_t create_user(const std::string& username,
                        const std::string& display_name,
                        const std::string& email,
                        const std::string& password,
                        const std::string& role);
    bool update_user(int64_t id,
                     const std::string& display_name,
                     const std::string& email,
                     const std::string& role);
    bool delete_user(int64_t id);
    bool update_user_status(int64_t id, const std::string& status);
    /// 管理员重置口令（契约 rest §2.2）：改 hash + 自增 token_version（吊销既有会话）
    /// + 置 must_change_password=1（下次登录强制改密）。不需旧密码（admin 已鉴权）。
    bool admin_reset_password(int64_t id, const std::string& new_password);
    /// 自助改密（契约 rest §2.2）：改 hash + 自增 token_version（含当前会话失效）
    /// + 清除 must_change_password。不改 default_password_acknowledged。
    bool change_own_password(int64_t id, const std::string& new_password);
    /// 自增 token_version 以吊销该用户全部既有 JWT/WS 会话（禁用账户时调用）。
    /// 用户不存在返回 false。
    bool revoke_user_tokens(int64_t id);
    /// 该用户当前口令是否仍等于给定明文（用于「是否仍在使用系统默认口令」判定：
    /// 配置里的 admin_password_is_default 只说明**配置缺省**，用户改密后它仍是 true，
    /// 不能用来判断当前口令，否则默认口令告警会在改密后继续谎报）。
    /// 用户不存在或读 hash 失败返回 false。
    bool password_matches(const std::string& username, const std::string& plain);
    /// 若该用户当前口令**仍是** `default_password`，置 must_change_password=1
    /// （#202 决策：保留系统默认口令，但首次登录强制改密）。已改过口令则无操作。
    /// @return true=需要/已处于强制改密；false=口令非默认值或用户不存在
    bool force_password_change_if_default(int64_t id, const std::string& default_password);
    /// 标记用户已确认默认密码告警。返回是否成功更新。
    bool ack_default_password(int64_t user_id);
    void increment_failed_login(const std::string& username);
    void reset_failed_login(const std::string& username);
    void lock_user(int64_t id, int64_t locked_until);
    void update_last_login(int64_t id, const std::string& ip);

    // Login history
    void add_login_history(const std::string& username,
                           const std::string& ip,
                           const std::string& device,
                           bool success,
                           const std::string& user_agent = "",
                           const std::string& reason = "");
    struct LoginHistoryResult {
        std::vector<LoginHistoryEntry> entries;
        int total = 0;
    };
    LoginHistoryResult get_login_history(int page,
                                         int page_size,
                                         int days = 1,
                                         const std::string& start = "",
                                         const std::string& end = "");

    // Security config
    SecurityConfig get_security_config();
    bool set_security_config(const SecurityConfig& config);

    // IP blacklist / whitelist
    std::vector<IpEntry> list_blacklist();
    bool add_to_blacklist(const std::string& ip,
                          const std::string& reason,
                          const std::string& source);
    bool remove_from_blacklist(int64_t id);
    std::vector<IpEntry> list_whitelist();
    bool add_to_whitelist(const std::string& ip, const std::string& reason);
    bool remove_from_whitelist(int64_t id);
    bool is_ip_blacklisted(const std::string& ip);
    bool is_ip_whitelisted(const std::string& ip);

    // Market sources
    std::vector<MarketSource> list_market_sources();
    std::optional<MarketSource> get_market_source(int64_t id);
    /// 按 source_name 查找 (用于启动时与 dztraderd.json reconcile)
    std::optional<MarketSource> find_market_source_by_source_name(const std::string& source_name);
    int64_t create_market_source(const std::string& source_type,
                                 const std::string& source_name,
                                 const std::string& display_name);
    bool update_market_source(int64_t id, const std::string& display_name);
    /// 标记行情源生命周期（契约 rest: remove 下发成功置 false，再次添加复位 true）
    bool set_market_source_added(int64_t id, bool added);
    bool delete_market_source(int64_t id);

    // 交易账户注册表（契约 td-config §5）：platform.db 尽力持久化，存 account_id → gateway
    // 与展示名 account_name（ADR 0056 决策 9）。
    // 全部方法在失败时抛异常（dz_prepare_v2 / step 失败），"写失败只记 ERROR 不阻塞"
    // 的尽力而为语义由 `TdAccountRegistry` 的 catch 承担——持久层不吞错，便于单测直接观测。
    std::vector<TdAccountRegistryRow> list_td_account_registry();
    /// 整组覆盖某网关的持久化条目（单事务：先删该网关全部行，再插入给定账户集合）。
    /// 与内存 reconcile 同步调用，使重启后能恢复该网关的账户集合（契约 td-config §5）。
    /// @param gateway 归属网关；写入时以此为准（`rows[i].gateway` 不参与 SQL 绑定）
    /// @param rows    账户与展示名（只读 `account_id` / `account_name`）
    bool replace_td_account_registry_for_gateway(const std::string& gateway,
                                                 const std::vector<TdAccountRegistryRow>& rows);
    /// 删除某网关全部持久化条目（网关被移除时调用，契约 td-config §5）。
    bool delete_td_account_registry_by_gateway(const std::string& gateway);

    // 用户偏好（契约 rest §2.13；ADR 0084）：platform.db 的 user_preferences 表。
    // 持久层只做行读写、不解释 value_json / 不吞错——解析、RFC 7386 合并与形状裁决在
    // `UserPreferenceService`（表 / 形状错误的唯一裁决处）。

    /// 读一行偏好。
    /// @param user_id  **JWT 主体**（当前实现 = 用户名），不是 `users.id`
    /// @param pref_key 已登记偏好键（`table-column-state` 等）
    std::optional<UserPreferenceRow> get_user_preference(const std::string& user_id,
                                                         const std::string& pref_key);
    /// 幂等写入一行偏好（`INSERT ... ON CONFLICT(user_id, pref_key) DO UPDATE`）。
    /// @return true=已写入；false=SQLite 报告未变更（正常路径恒 true）
    /// @throws std::runtime_error SQL 准备 / 执行失败（调用方映射成 500 store_failed）
    bool put_user_preference(const std::string& user_id,
                             const std::string& pref_key,
                             const std::string& value_json,
                             int64_t version,
                             const std::string& updated_at);

    // 刷新令牌（契约 rest §2.1 / ADR 0094）：platform.db 的 refresh_tokens 表。
    // 明文令牌由控制器生成并只把 SHA-256 哈希交给持久层；本层不生成、不记录明文。

    /// 插入一条刷新令牌行（`revoked_at` / `replaced_by` 为 NULL）。
    /// @return true=已插入；插入失败抛 std::runtime_error
    bool insert_refresh_token(const std::string& token_hash,
                              const std::string& username,
                              int64_t token_version,
                              int64_t expires_at,
                              int64_t created_at);
    /// 按 `token_hash` 读回一行（含已吊销 / 已轮换行）：持久层只读查询 API
    /// （供状态核对与审计断言；有效令牌校验走 `validate_refresh_token`）。
    std::optional<RefreshTokenRow> get_refresh_token(const std::string& token_hash);
    /// 有效刷新令牌校验（契约 rest §2.1）：单条 SQL 一次检查全部条件——行存在、
    /// `revoked_at IS NULL`、`expires_at > now`（严格大于）、行 `token_version` 等于该用户
    /// 当前 `users.token_version`、用户存在且 `status != 'disabled'`。
    /// @return 全部满足时返回归属信息；否则 nullopt
    std::optional<RefreshTokenOwner> validate_refresh_token(const std::string& token_hash,
                                                            int64_t now);
    /// 原子轮换：单事务内把旧行置 `revoked_at = now` + `replaced_by = new_hash`
    /// （`WHERE token_hash = ? AND revoked_at IS NULL`，受影响行数必须为 1，否则回滚返回
    /// false），并以旧行的 `username` / `token_version` 插入新行
    /// （`created_at = now`，`expires_at` 参数）。失败一律回滚。
    bool rotate_refresh_token(const std::string& old_hash,
                              const std::string& new_hash,
                              int64_t expires_at,
                              int64_t now);
    /// 吊销该用户全部未吊销刷新令牌行（已吊销行保留首次 `revoked_at`）。
    /// @return 受影响行数
    int revoke_all_refresh_tokens(const std::string& username, int64_t now);

    // 策略文件审计 / 备份元数据（契约 rest §2.14 / issue #1316）：platform.db 的
    // `strategy_file_audit` 与 `strategy_file_backups` 两表。文件内容永不进 SQLite。

    /// 追加一条审计行。
    /// @return 新行 id
    int64_t insert_strategy_file_audit(const StrategyFileAuditInsert& row);
    /// 审计倒序分页查询（`id DESC`）。`before_id` 有值时只取 `id < before_id` 的行；
    /// 查询 `limit + 1` 行判断 `has_more`（最多返回 `limit` 行）。
    std::vector<StrategyFileAuditRow> list_strategy_file_audit(const std::string& strategy_id,
                                                               std::optional<int64_t> before_id,
                                                               int limit,
                                                               bool& has_more);
    /// 删除 `ts < cutoff_ts` 的审计行。
    /// @return 受影响行数
    int64_t purge_strategy_file_audit_before(int64_t cutoff_ts);

    /// 插入一条备份元数据行（`backup_path` 可空串、`size` 可 0、`sha256` 可空串；
    /// `expires_at` / `restored_at` 为 nullopt 时绑定 NULL）。
    /// @return 新行 id
    int64_t insert_strategy_file_backup(const StrategyFileBackupRow& row);
    /// 写入备份内容路径、大小与 sha256（备份内容落盘后调用）。
    /// @return true=目标行存在并已更新
    bool finalize_strategy_file_backup(int64_t id,
                                       const std::string& backup_path,
                                       int64_t size,
                                       const std::string& sha256);
    /// 删除一条备份元数据行。
    /// @return true=目标行存在并已删除
    bool delete_strategy_file_backup(int64_t id);
    std::optional<StrategyFileBackupRow> get_strategy_file_backup(int64_t id);
    /// 某策略的全部备份行（`id DESC`）。
    std::vector<StrategyFileBackupRow> list_strategy_file_backups(const std::string& strategy_id);
    /// 标记恢复完成（`state='restored'`, `restored_at=?`），仅当 `state='active'`。
    bool mark_strategy_file_backup_restored(int64_t id, int64_t restored_at);
    /// 标记备份内容已清理（`state='purged'`），仅当 `state='active'`。
    bool mark_strategy_file_backup_purged(int64_t id);
    /// 已过期且仍活跃的备份：`state='active' AND expires_at IS NOT NULL AND
    /// expires_at <= now_ms`，`id ASC`。
    std::vector<StrategyFileBackupRow> list_expired_strategy_file_backups(int64_t now_ms);
    /// 某策略某原路径的活跃版本快照：`state='active' AND kind='version'`，
    /// `created_at DESC, id DESC`。
    std::vector<StrategyFileBackupRow> list_strategy_file_versions(
        const std::string& strategy_id, const std::string& original_path);
    /// 全部活跃版本快照（维护清理分组用）：`strategy_id, original_path, created_at DESC,
    /// id DESC`。
    std::vector<StrategyFileBackupRow> list_all_active_strategy_file_versions();

private:
    sqlite3* db_ = nullptr;
    std::mutex mutex_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_REPOSITORY_H_
