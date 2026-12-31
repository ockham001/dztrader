#ifndef DZTRADER_WEBUI_STRATEGY_FILE_AUDIT_H_
#define DZTRADER_WEBUI_STRATEGY_FILE_AUDIT_H_

#include "repository.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dztrader::webui {

/// 策略文件审计 / 备份保留配置（契约 rest §2.14 / issue #1316）；默认值与
/// `StrategyFilesConfig` 的对应字段一致。
struct StrategyFileRetentionConfig {
    int max_versions_per_file = 5;    ///< 每个文件保留的活跃版本快照上限（0 = 不留版本）
    int version_retention_days = 30;  ///< 版本快照 / 回收站保留天数
    int audit_retention_days = 90;    ///< 审计行保留天数
};

/// 一天毫秒数（保留期换算；时间戳统一 epoch 毫秒）。
inline constexpr int64_t kStrategyFileRetentionDayMs = 24LL * 60 * 60 * 1000;

/// 备份区根：`<DZTRADER_HOME>/strategy_file_backups`。
std::filesystem::path strategy_file_backup_root(const std::filesystem::path& home_dir);

/// 备份内容相对备份根的路径：`<strategy_id>/<backup_id>`。
std::string strategy_backup_rel_path(const std::string& strategy_id, int64_t backup_id);

/// 解析备份内容绝对路径（安全校验）：
/// `row.backup_path` 必须恰为 `<row.strategy_id>/<row.id>`（两段、`strategy_id` 单段合法、
/// 第二段纯十进制 = id），逐段无符号链接且落在 `backup_root` 内；否则返回 nullopt。
/// 不检查内容是否存在（由删除 / 恢复流程各自检查）。
std::optional<std::filesystem::path> resolve_strategy_backup_content_path(
    const std::filesystem::path& backup_root, const StrategyFileBackupRow& row);

/// 备份内容哈希结果：`ok=false` 表示路径不可读 / 非常规文件 / 不支持的目录条目。
struct StrategyBackupHash {
    bool ok = false;
    int64_t size = 0;
    std::string sha256;
};

/// 单文件流式 SHA-256（EVP_sha256，64 hex 小写）；要求普通文件（symlink_status，拒绝符号
/// 链接）；空文件得到标准空串 sha256；`size` = 实际读到的字节数。
StrategyBackupHash strategy_backup_hash_file(const std::filesystem::path& path);

/// 目录确定性哈希：递归按相对 POSIX 路径字典序，逐条目喂入类型标记 + 相对路径 + NUL +
/// 内容/目标（`D` 目录 / `F` 文件：8 字节小端大小 + 字节 / `L` 符号链接：目标字符串）；
/// `size` = 递归普通文件总字节。不跟随符号链接；创建与校验共用同一函数。
StrategyBackupHash strategy_backup_hash_directory(const std::filesystem::path& dir);

/// 写审计行（DB + 结构化日志）；失败不抛，返回是否 DB 写入成功。
bool record_strategy_file_audit(Repository& repo, const StrategyFileAuditInsert& row);

/// 版本快照（覆盖 / 保存前旧版）：best effort。`max_versions_per_file==0` 返回 nullopt；
/// 插入元数据 → 复制 source 到备份区（临时名 + rename，保留权限位）→ 哈希 → finalize →
/// 按 `list_strategy_file_versions` 截断超量最旧版本。任何一步失败清理半成品、删元数据行、
/// 记 ERROR 日志并返回 nullopt。`source_path` 必须为普通文件。
std::optional<StrategyFileBackupRow> create_strategy_version_snapshot(
    Repository& repo,
    const std::filesystem::path& backup_root,
    const std::string& strategy_id,
    const std::string& original_path,
    const std::filesystem::path& source_path,
    const std::string& actor,
    const std::string& action,
    const StrategyFileRetentionConfig& retention,
    int64_t now_ms);

/// 回收站备份结果（删除进回收站：内容复制到备份区，原内容由调用方删除）。
struct StrategyTrashBackupResult {
    bool ok = false;
    int64_t backup_id = 0;
    int64_t size = 0;
    std::string sha256;
    std::string error;
};

/// 回收站备份：`source_path` 为文件或目录（`is_directory` 必须与真实类型一致）；失败清理
/// 半成品与元数据行，返回 `ok=false` 与 `error`。
StrategyTrashBackupResult create_strategy_trash_backup(Repository& repo,
                                                       const std::filesystem::path& backup_root,
                                                       const std::string& strategy_id,
                                                       const std::string& original_path,
                                                       const std::filesystem::path& source_path,
                                                       bool is_directory,
                                                       const std::string& actor,
                                                       const std::string& action,
                                                       const StrategyFileRetentionConfig& retention,
                                                       int64_t now_ms);

/// 恢复结果状态（`BackupNotFound` 由调用方在查不到备份行时给出）。
enum class StrategyRestoreStatus {
    Ok,
    BackupNotFound,
    NotActive,
    BackupMissing,
    Corrupt,
    TargetExists,
    WriteFailed,
};

/// 恢复结果。
struct StrategyRestoreResult {
    StrategyRestoreStatus status = StrategyRestoreStatus::BackupNotFound;
    std::string error;
};

/// 恢复备份。调用方必须已校验 `target_path` 合法；本函数再校验目标不存在（TargetExists）。
/// 流程：校验 state active → 目标不存在 → 解析备份路径（安全）→ 校验备份内容存在 →
/// 重算 size+sha256 与元数据一致 → 复制到目标同目录唯一临时文件/目录（保留权限位）→
/// rename 到目标 → mark restored + restored_at → 删除备份内容（保留元数据；失败只 WARN）。
/// 失败清理临时文件、不改目标、不改状态。
StrategyRestoreResult restore_strategy_file_backup(Repository& repo,
                                                   const std::filesystem::path& backup_root,
                                                   const StrategyFileBackupRow& row,
                                                   const std::filesystem::path& target_path,
                                                   int64_t now_ms);

/// 删除备份内容（不删元数据行）。路径非法返回 false；内容已不存在视为成功。
bool remove_strategy_backup_content(const std::filesystem::path& backup_root,
                                    const StrategyFileBackupRow& row);

/// 一次维护运行的结果计数。
struct StrategyFileMaintenanceResult {
    int64_t purged_audit_rows = 0;
    int purged_backups = 0;
    int removed_temp_files = 0;
};

/// 清理维护（同步执行一次）：
/// 1. 审计保留期清理（`audit_retention_days <= 0` 时跳过）；
/// 2. 过期备份：删内容 → mark purged；
/// 3. 超量版本：按 (strategy_id, original_path) 分组保留最多 `max_versions_per_file` 个
///    最新活跃版本（0 = 全清），其余删内容 → mark purged；
/// 4. 过期临时文件：备份根与各策略工作区递归按名字与 mtime 清理（不跟随符号链接）；
///    mtime 在 `now_ms - temp_ttl_ms` 之后的保留。
StrategyFileMaintenanceResult run_strategy_file_maintenance(
    Repository& repo,
    const std::filesystem::path& backup_root,
    const StrategyFileRetentionConfig& retention,
    const std::vector<std::pair<std::string, std::filesystem::path>>& strategy_roots,
    int64_t now_ms,
    int64_t temp_ttl_ms = 3600LL * 1000);

/// 后台维护线程：`start()` 先跑一次再每 `interval` 跑一次（异常捕获记 ERROR），`stop()`
/// join；析构 stop。`run_once()` 同步执行一次。
class StrategyFileMaintenance {
public:
    using RootsProvider =
        std::function<std::vector<std::pair<std::string, std::filesystem::path>>()>;

    StrategyFileMaintenance(std::shared_ptr<Repository> repo,
                            std::filesystem::path backup_root,
                            StrategyFileRetentionConfig retention,
                            RootsProvider roots_provider,
                            std::chrono::milliseconds interval = std::chrono::minutes(10));
    ~StrategyFileMaintenance();

    StrategyFileMaintenance(const StrategyFileMaintenance&) = delete;
    StrategyFileMaintenance& operator=(const StrategyFileMaintenance&) = delete;

    void start();
    void stop();
    StrategyFileMaintenanceResult run_once();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_STRATEGY_FILE_AUDIT_H_
