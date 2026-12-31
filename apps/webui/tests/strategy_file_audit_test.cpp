/**
 * @file strategy_file_audit_test.cpp
 * @brief 策略文件审计 / 备份基础测试（契约 rest §2.14 / issue #1316）。
 *
 * 覆盖：单文件 SHA-256 已知字面量、目录哈希确定性、版本快照保留 max 版 / 0 版不留、
 * 过期清理、回收站文件与目录备份 + 恢复（成功 / target exists / sha256 损坏拒绝 /
 * 备份缺失 / 非 active）、restore 后 state=restored 且备份内容删除、临时文件过期清理与
 * 新鲜保留、审计写入、维护线程生命周期。
 */

#include "strategy_file_audit.h"

#include "repository.h"
#include "test_temp_dir.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace dztrader::webui {
namespace {

constexpr const char* kHelloSha256 =
    "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824";
constexpr const char* kEmptySha256 =
    "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
constexpr const char* kWorldSha256 =
    "486ea46224d1bb4fb680f34f7c9ad96a8f24ec88be73ea8e5a6c65260e9cb8a7";

void write_bytes(const std::filesystem::path& path, const std::string& content) {
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path());
    }
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string read_bytes(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

/// 直接插入一条已 finalize 的备份行并把内容文件复制到备份区（维护测试夹具）。
int64_t insert_backup_with_content(Repository& repo,
                                   const std::filesystem::path& backup_root,
                                   const std::filesystem::path& source_file,
                                   const std::string& strategy_id,
                                   const std::string& kind,
                                   const std::string& original_path,
                                   std::optional<int64_t> expires_at,
                                   int64_t created_at) {
    const StrategyBackupHash hash = strategy_backup_hash_file(source_file);
    if (!hash.ok) {
        return 0;
    }
    StrategyFileBackupRow row;
    row.strategy_id = strategy_id;
    row.kind = kind;
    row.original_path = original_path;
    row.actor = "admin";
    row.action = "save";
    row.created_at = created_at;
    row.expires_at = expires_at;
    row.state = "active";
    const int64_t id = repo.insert_strategy_file_backup(row);
    const std::filesystem::path strategy_dir = backup_root / strategy_id;
    std::filesystem::create_directories(strategy_dir);
    const std::filesystem::path content = strategy_dir / std::to_string(id);
    std::filesystem::copy_file(source_file, content);
    if (!repo.finalize_strategy_file_backup(id, strategy_backup_rel_path(strategy_id, id),
                                            hash.size, hash.sha256)) {
        return 0;
    }
    return id;
}

class StrategyFileAuditTest : public ::testing::Test {
protected:
    void SetUp() override {
        temp_dir_ = std::make_unique<dztrader::test::ScopedTempDir>("dz_webui_strategy_file_audit");
        root_ = temp_dir_->path();
        backup_root_ = strategy_file_backup_root(root_ / "home");
        workspace_ = root_ / "workspace";
        std::filesystem::create_directories(backup_root_);
        std::filesystem::create_directories(workspace_);
    }

    std::unique_ptr<dztrader::test::ScopedTempDir> temp_dir_;
    std::filesystem::path root_;
    std::filesystem::path backup_root_;
    std::filesystem::path workspace_;
    Repository repo_{":memory:"};
};

TEST_F(StrategyFileAuditTest, HashFileMatchesKnownSha256AndEmptyHash) {
    const auto hello = workspace_ / "hello.txt";
    write_bytes(hello, "hello");
    const auto hash = strategy_backup_hash_file(hello);
    EXPECT_TRUE(hash.ok);
    EXPECT_EQ(hash.size, 5);
    EXPECT_EQ(hash.sha256, kHelloSha256);

    const auto empty = workspace_ / "empty.txt";
    write_bytes(empty, "");
    const auto empty_hash = strategy_backup_hash_file(empty);
    EXPECT_TRUE(empty_hash.ok);
    EXPECT_EQ(empty_hash.size, 0);
    EXPECT_EQ(empty_hash.sha256, kEmptySha256);

    // 缺失路径 / 目录不是普通文件 → ok=false。
    EXPECT_FALSE(strategy_backup_hash_file(workspace_ / "missing.txt").ok);
    EXPECT_FALSE(strategy_backup_hash_file(workspace_).ok);

#if !defined(_WIN32)
    // 符号链接本身不接受（symlink_status 要求普通文件）。
    std::error_code link_ec;
    std::filesystem::create_symlink(hello, workspace_ / "link.txt", link_ec);
    if (!link_ec) {
        EXPECT_FALSE(strategy_backup_hash_file(workspace_ / "link.txt").ok);
    }
#endif
}

TEST_F(StrategyFileAuditTest, DirectoryHashIsDeterministicAndSensitive) {
    const auto dir_a = workspace_ / "a";
    write_bytes(dir_a / "z.txt", "hello");
    write_bytes(dir_a / "sub" / "m.txt", "world");
    std::filesystem::create_directories(dir_a / "empty");

    // 与 dir_a 结构 / 内容相同，但创建顺序不同。
    const auto dir_b = workspace_ / "b";
    std::filesystem::create_directories(dir_b / "empty");
    write_bytes(dir_b / "sub" / "m.txt", "world");
    write_bytes(dir_b / "z.txt", "hello");

    const auto hash_a = strategy_backup_hash_directory(dir_a);
    const auto hash_b = strategy_backup_hash_directory(dir_b);
    ASSERT_TRUE(hash_a.ok);
    ASSERT_TRUE(hash_b.ok);
    EXPECT_EQ(hash_a.size, 10);
    EXPECT_EQ(hash_a.sha256.size(), 64u);
    EXPECT_EQ(hash_a.sha256, hash_b.sha256);

    // 再算一次稳定；内容变化 → 哈希变化。
    const auto hash_a_again = strategy_backup_hash_directory(dir_a);
    ASSERT_TRUE(hash_a_again.ok);
    EXPECT_EQ(hash_a_again.sha256, hash_a.sha256);
    write_bytes(dir_b / "z.txt", "hellO");
    const auto hash_b_changed = strategy_backup_hash_directory(dir_b);
    ASSERT_TRUE(hash_b_changed.ok);
    EXPECT_NE(hash_b_changed.sha256, hash_a.sha256);

    // 空目录 = 标准空串 sha256、size 0。
    const auto empty_dir = workspace_ / "empty_dir";
    std::filesystem::create_directories(empty_dir);
    const auto empty_hash = strategy_backup_hash_directory(empty_dir);
    ASSERT_TRUE(empty_hash.ok);
    EXPECT_EQ(empty_hash.size, 0);
    EXPECT_EQ(empty_hash.sha256, kEmptySha256);

    // 非目录 / 缺失 → ok=false。
    EXPECT_FALSE(strategy_backup_hash_directory(workspace_ / "missing").ok);
    EXPECT_FALSE(strategy_backup_hash_directory(dir_a / "z.txt").ok);

#if !defined(_WIN32)
    // 符号链接条目按目标字符串入哈希，不跟随目标内容；不计入普通文件字节。
    const auto linked = workspace_ / "linked";
    std::filesystem::create_directories(linked);
    std::error_code link_ec;
    std::filesystem::create_symlink(dir_a / "z.txt", linked / "l.txt", link_ec);
    if (!link_ec) {
        const auto link_hash = strategy_backup_hash_directory(linked);
        ASSERT_TRUE(link_hash.ok);
        EXPECT_EQ(link_hash.size, 0);
        EXPECT_NE(link_hash.sha256, kEmptySha256);
    }
#endif
}

TEST_F(StrategyFileAuditTest, VersionSnapshotKeepsMaxVersionsAndZeroKeepsNone) {
    StrategyFileRetentionConfig retention;
    retention.max_versions_per_file = 2;
    retention.version_retention_days = 30;
    retention.audit_retention_days = 90;
    const int64_t now_ms = 1'700'000'000'000LL;

    const auto source = workspace_ / "a.txt";
    write_bytes(source, "hello");
    const auto first = create_strategy_version_snapshot(repo_, backup_root_, "s1", "a.txt", source,
                                                        "admin", "save", retention, now_ms);
    ASSERT_TRUE(first.has_value());
    const int64_t id1 = first->id;
    ASSERT_GT(id1, 0);
    EXPECT_EQ(first->kind, "version");
    EXPECT_EQ(first->strategy_id, "s1");
    EXPECT_EQ(first->original_path, "a.txt");
    EXPECT_EQ(first->backup_path, strategy_backup_rel_path("s1", id1));
    EXPECT_EQ(first->size, 5);
    EXPECT_EQ(first->sha256, kHelloSha256);
    EXPECT_EQ(first->state, "active");
    EXPECT_EQ(first->actor, "admin");
    EXPECT_EQ(first->action, "save");
    ASSERT_TRUE(first->expires_at.has_value());
    EXPECT_EQ(*first->expires_at, now_ms + 30 * kStrategyFileRetentionDayMs);
    const auto content1 = backup_root_ / "s1" / std::to_string(id1);
    ASSERT_TRUE(std::filesystem::exists(content1));
    EXPECT_EQ(read_bytes(content1), "hello");

    write_bytes(source, "world");
    const auto second = create_strategy_version_snapshot(repo_, backup_root_, "s1", "a.txt", source,
                                                         "admin", "save", retention, now_ms + 1000);
    ASSERT_TRUE(second.has_value());
    EXPECT_GT(second->id, id1);
    EXPECT_EQ(second->size, 5);
    EXPECT_EQ(second->sha256, kWorldSha256);
    EXPECT_TRUE(std::filesystem::exists(backup_root_ / "s1" / std::to_string(second->id)));

    write_bytes(source, "hello world");
    const auto third = create_strategy_version_snapshot(repo_, backup_root_, "s1", "a.txt", source,
                                                        "admin", "save", retention, now_ms + 2000);
    ASSERT_TRUE(third.has_value());
    EXPECT_GT(third->id, second->id);
    EXPECT_EQ(third->size, 11);

    // max=2：最旧的 id1 被截断（元数据 purged + 内容删除），id2 / id3 仍 active。
    const auto row1 = repo_.get_strategy_file_backup(id1);
    ASSERT_TRUE(row1.has_value());
    EXPECT_EQ(row1->state, "purged");
    EXPECT_FALSE(std::filesystem::exists(content1));
    const auto row2 = repo_.get_strategy_file_backup(second->id);
    ASSERT_TRUE(row2.has_value());
    EXPECT_EQ(row2->state, "active");
    EXPECT_TRUE(std::filesystem::exists(backup_root_ / "s1" / std::to_string(second->id)));
    const auto versions = repo_.list_strategy_file_versions("s1", "a.txt");
    ASSERT_EQ(versions.size(), 2u);
    EXPECT_EQ(versions[0].id, third->id);
    EXPECT_EQ(versions[1].id, second->id);

    // 0 版不留：直接返回 nullopt，不产生元数据行 / 内容。
    StrategyFileRetentionConfig zero = retention;
    zero.max_versions_per_file = 0;
    const auto before_count = repo_.list_strategy_file_backups("s1").size();
    const auto none = create_strategy_version_snapshot(repo_, backup_root_, "s1", "a.txt", source,
                                                       "admin", "save", zero, now_ms + 3000);
    EXPECT_FALSE(none.has_value());
    EXPECT_EQ(repo_.list_strategy_file_backups("s1").size(), before_count);

    // 目录源不能做版本快照（必须普通文件）。
    const auto dir_source = workspace_ / "dir_source";
    std::filesystem::create_directories(dir_source);
    const auto dir_snapshot =
        create_strategy_version_snapshot(repo_, backup_root_, "s1", "dir_source", dir_source,
                                         "admin", "save", retention, now_ms + 4000);
    EXPECT_FALSE(dir_snapshot.has_value());
    EXPECT_EQ(repo_.list_strategy_file_backups("s1").size(), before_count);
}

TEST_F(StrategyFileAuditTest, TrashFileBackupAndRestoreLifecycle) {
    StrategyFileRetentionConfig retention;
    retention.version_retention_days = 30;
    const int64_t now_ms = 1'700'000'000'000LL;

    const auto source = workspace_ / "a.txt";
    write_bytes(source, "hello");
    const auto backup =
        create_strategy_trash_backup(repo_, backup_root_, "s1", "a.txt", source,
                                     /*is_directory=*/false, "admin", "delete", retention, now_ms);
    ASSERT_TRUE(backup.ok) << backup.error;
    EXPECT_GT(backup.backup_id, 0);
    EXPECT_EQ(backup.size, 5);
    EXPECT_EQ(backup.sha256, kHelloSha256);
    const auto row = repo_.get_strategy_file_backup(backup.backup_id);
    ASSERT_TRUE(row.has_value());
    EXPECT_EQ(row->kind, "trash");
    EXPECT_EQ(row->state, "active");
    EXPECT_EQ(row->strategy_id, "s1");
    EXPECT_EQ(row->original_path, "a.txt");
    EXPECT_EQ(row->backup_path, strategy_backup_rel_path("s1", backup.backup_id));
    EXPECT_EQ(row->actor, "admin");
    EXPECT_EQ(row->action, "delete");
    EXPECT_EQ(row->size, 5);
    EXPECT_EQ(row->sha256, kHelloSha256);
    ASSERT_TRUE(row->expires_at.has_value());
    EXPECT_EQ(*row->expires_at, now_ms + 30 * kStrategyFileRetentionDayMs);
    const auto content = backup_root_ / "s1" / std::to_string(backup.backup_id);
    ASSERT_TRUE(std::filesystem::exists(content));
    EXPECT_EQ(read_bytes(content), "hello");
    // 备份是复制：源文件仍在（删除由调用方完成）。
    EXPECT_TRUE(std::filesystem::exists(source));

    // 恢复：源被删除后才可写到原路径。
    ASSERT_TRUE(std::filesystem::remove(source));
    const int64_t restore_ms = now_ms + 5000;
    const auto restored =
        restore_strategy_file_backup(repo_, backup_root_, *row, source, restore_ms);
    EXPECT_EQ(restored.status, StrategyRestoreStatus::Ok) << restored.error;
    EXPECT_EQ(read_bytes(source), "hello");
    const auto after = repo_.get_strategy_file_backup(backup.backup_id);
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->state, "restored");
    ASSERT_TRUE(after->restored_at.has_value());
    EXPECT_EQ(*after->restored_at, restore_ms);
    EXPECT_FALSE(std::filesystem::exists(content));  // 备份内容删除、元数据保留
    EXPECT_EQ(after->backup_path, strategy_backup_rel_path("s1", backup.backup_id));

    // 已 restored → NotActive（必须以刷新后的状态行调用，旧行仍为 active）。
    const auto again = restore_strategy_file_backup(repo_, backup_root_, *after,
                                                    workspace_ / "again.txt", restore_ms);
    EXPECT_EQ(again.status, StrategyRestoreStatus::NotActive);

    // target exists → TargetExists，不改目标、不改状态、保留备份内容。
    write_bytes(source, "v2");
    const auto backup2 = create_strategy_trash_backup(repo_, backup_root_, "s1", "a.txt", source,
                                                      /*is_directory=*/false, "admin", "delete",
                                                      retention, now_ms + 6000);
    ASSERT_TRUE(backup2.ok) << backup2.error;
    const auto row2 = repo_.get_strategy_file_backup(backup2.backup_id);
    ASSERT_TRUE(row2.has_value());
    const auto conflict =
        restore_strategy_file_backup(repo_, backup_root_, *row2, source, now_ms + 7000);
    EXPECT_EQ(conflict.status, StrategyRestoreStatus::TargetExists);
    EXPECT_EQ(read_bytes(source), "v2");
    const auto row2_after = repo_.get_strategy_file_backup(backup2.backup_id);
    ASSERT_TRUE(row2_after.has_value());
    EXPECT_EQ(row2_after->state, "active");
    const auto content2 = backup_root_ / "s1" / std::to_string(backup2.backup_id);
    EXPECT_TRUE(std::filesystem::exists(content2));

    // sha256 损坏（同长度不同内容）→ Corrupt，不创建目标、不改状态、备份内容保留。
    write_bytes(content2, "v3");
    const auto corrupt_target = workspace_ / "corrupt_target.txt";
    const auto corrupt =
        restore_strategy_file_backup(repo_, backup_root_, *row2, corrupt_target, now_ms + 8000);
    EXPECT_EQ(corrupt.status, StrategyRestoreStatus::Corrupt);
    EXPECT_FALSE(std::filesystem::exists(corrupt_target));
    const auto row2_after_corrupt = repo_.get_strategy_file_backup(backup2.backup_id);
    ASSERT_TRUE(row2_after_corrupt.has_value());
    EXPECT_EQ(row2_after_corrupt->state, "active");
    EXPECT_TRUE(std::filesystem::exists(content2));

    // 备份内容缺失 → BackupMissing。
    ASSERT_TRUE(std::filesystem::remove(content2));
    const auto missing_target = workspace_ / "missing_target.txt";
    const auto missing =
        restore_strategy_file_backup(repo_, backup_root_, *row2, missing_target, now_ms + 9000);
    EXPECT_EQ(missing.status, StrategyRestoreStatus::BackupMissing);
    EXPECT_FALSE(std::filesystem::exists(missing_target));

    // 路径安全：被篡改 / 不匹配的 backup_path 解析失败。
    EXPECT_TRUE(resolve_strategy_backup_content_path(backup_root_, *row2).has_value());
    StrategyFileBackupRow tampered = *row2;
    tampered.backup_path = "../escape";
    EXPECT_FALSE(resolve_strategy_backup_content_path(backup_root_, tampered).has_value());
    tampered.backup_path = "s1/" + std::to_string(backup2.backup_id + 1);
    EXPECT_FALSE(resolve_strategy_backup_content_path(backup_root_, tampered).has_value());
    tampered.backup_path = "s1/0" + std::to_string(backup2.backup_id);
    EXPECT_FALSE(resolve_strategy_backup_content_path(backup_root_, tampered).has_value());
}

TEST_F(StrategyFileAuditTest, TrashDirectoryBackupAndRestoreRoundTrip) {
    StrategyFileRetentionConfig retention;
    const int64_t now_ms = 1'700'000'000'000LL;
    const auto source_dir = workspace_ / "dir";
    write_bytes(source_dir / "a.txt", "hello");
    write_bytes(source_dir / "sub" / "b.txt", "world");
    const auto source_hash = strategy_backup_hash_directory(source_dir);
    ASSERT_TRUE(source_hash.ok);
    EXPECT_EQ(source_hash.size, 10);

    const auto backup =
        create_strategy_trash_backup(repo_, backup_root_, "s1", "dir", source_dir,
                                     /*is_directory=*/true, "admin", "delete", retention, now_ms);
    ASSERT_TRUE(backup.ok) << backup.error;
    EXPECT_EQ(backup.size, 10);
    EXPECT_EQ(backup.sha256, source_hash.sha256);
    const auto row = repo_.get_strategy_file_backup(backup.backup_id);
    ASSERT_TRUE(row.has_value());
    EXPECT_EQ(row->kind, "trash");
    EXPECT_EQ(row->backup_path, strategy_backup_rel_path("s1", backup.backup_id));
    const auto content = backup_root_ / "s1" / std::to_string(backup.backup_id);
    ASSERT_TRUE(std::filesystem::is_directory(content));
    EXPECT_EQ(read_bytes(content / "a.txt"), "hello");
    EXPECT_EQ(read_bytes(content / "sub" / "b.txt"), "world");

    // 目标已存在 → TargetExists（目录）。
    const auto conflict =
        restore_strategy_file_backup(repo_, backup_root_, *row, source_dir, now_ms + 1000);
    EXPECT_EQ(conflict.status, StrategyRestoreStatus::TargetExists);

    ASSERT_TRUE(std::filesystem::remove_all(source_dir));
    const auto restored =
        restore_strategy_file_backup(repo_, backup_root_, *row, source_dir, now_ms + 2000);
    ASSERT_EQ(restored.status, StrategyRestoreStatus::Ok) << restored.error;
    EXPECT_TRUE(std::filesystem::is_directory(source_dir));
    EXPECT_EQ(read_bytes(source_dir / "a.txt"), "hello");
    EXPECT_EQ(read_bytes(source_dir / "sub" / "b.txt"), "world");
    const auto restored_hash = strategy_backup_hash_directory(source_dir);
    ASSERT_TRUE(restored_hash.ok);
    EXPECT_EQ(restored_hash.size, row->size);
    EXPECT_EQ(restored_hash.sha256, row->sha256);
    const auto row_after = repo_.get_strategy_file_backup(backup.backup_id);
    ASSERT_TRUE(row_after.has_value());
    EXPECT_EQ(row_after->state, "restored");
    EXPECT_FALSE(std::filesystem::exists(content));

    // 目录内容损坏 → Corrupt 拒绝恢复。
    const auto source_dir2 = workspace_ / "dir2";
    write_bytes(source_dir2 / "c.txt", "package");
    const auto backup2 = create_strategy_trash_backup(repo_, backup_root_, "s1", "dir2",
                                                      source_dir2, /*is_directory=*/true, "admin",
                                                      "delete", retention, now_ms + 3000);
    ASSERT_TRUE(backup2.ok) << backup2.error;
    const auto row2 = repo_.get_strategy_file_backup(backup2.backup_id);
    ASSERT_TRUE(row2.has_value());
    const auto content2 = backup_root_ / "s1" / std::to_string(backup2.backup_id);
    write_bytes(content2 / "c.txt", "package2");
    ASSERT_TRUE(std::filesystem::remove_all(source_dir2));
    const auto corrupt =
        restore_strategy_file_backup(repo_, backup_root_, *row2, source_dir2, now_ms + 4000);
    EXPECT_EQ(corrupt.status, StrategyRestoreStatus::Corrupt);
    EXPECT_FALSE(std::filesystem::exists(source_dir2));
    const auto row2_after = repo_.get_strategy_file_backup(backup2.backup_id);
    ASSERT_TRUE(row2_after.has_value());
    EXPECT_EQ(row2_after->state, "active");
}

#if !defined(_WIN32)
TEST_F(StrategyFileAuditTest, TrashAndRestorePreserveExecutableMode) {
    StrategyFileRetentionConfig retention;
    const int64_t now_ms = 1'700'000'000'000LL;
    const auto script = workspace_ / "run.sh";
    write_bytes(script, "#!/bin/sh\n");
    ASSERT_EQ(::chmod(script.c_str(), 0755), 0);
    const auto backup =
        create_strategy_trash_backup(repo_, backup_root_, "s1", "run.sh", script,
                                     /*is_directory=*/false, "admin", "delete", retention, now_ms);
    ASSERT_TRUE(backup.ok) << backup.error;
    const auto row = repo_.get_strategy_file_backup(backup.backup_id);
    ASSERT_TRUE(row.has_value());
    ASSERT_TRUE(std::filesystem::remove(script));
    const auto restored =
        restore_strategy_file_backup(repo_, backup_root_, *row, script, now_ms + 1);
    ASSERT_EQ(restored.status, StrategyRestoreStatus::Ok) << restored.error;
    struct stat st{};
    ASSERT_EQ(::stat(script.c_str(), &st), 0);
    EXPECT_EQ(static_cast<unsigned int>(st.st_mode & 07777), 0755u);
}
#endif

TEST_F(StrategyFileAuditTest, MaintenancePurgesExpiredBackupsAndRespectsRetention) {
    StrategyFileRetentionConfig retention;
    retention.max_versions_per_file = 5;
    retention.version_retention_days = 30;
    retention.audit_retention_days = 30;
    const int64_t now_ms = 1'700'000'000'000LL;
    const int64_t day_ms = kStrategyFileRetentionDayMs;

    const auto source = workspace_ / "src.txt";
    write_bytes(source, "hello");

    // 过期（expires_at == now_ms 也视为过期）、保留期内、无过期时间、已恢复。
    const int64_t expired_id = insert_backup_with_content(
        repo_, backup_root_, source, "s1", "trash", "expired.txt", now_ms, now_ms - day_ms);
    const int64_t kept_id = insert_backup_with_content(
        repo_, backup_root_, source, "s1", "trash", "kept.txt", now_ms + day_ms, now_ms - day_ms);
    const int64_t no_expiry_id = insert_backup_with_content(
        repo_, backup_root_, source, "s1", "trash", "forever.txt", std::nullopt, now_ms - day_ms);
    const int64_t restored_id =
        insert_backup_with_content(repo_, backup_root_, source, "s1", "trash", "restored.txt",
                                   now_ms - day_ms, now_ms - 2 * day_ms);
    ASSERT_TRUE(repo_.mark_strategy_file_backup_restored(restored_id, now_ms - day_ms));

    // 审计：一条早于保留期、一条在保留期内。
    StrategyFileAuditInsert old_audit;
    old_audit.ts = now_ms - 31 * day_ms;
    old_audit.actor = "admin";
    old_audit.strategy_id = "s1";
    old_audit.path = "a.txt";
    old_audit.action = "save";
    old_audit.result = "ok";
    const int64_t old_audit_id = repo_.insert_strategy_file_audit(old_audit);
    StrategyFileAuditInsert recent_audit = old_audit;
    recent_audit.ts = now_ms - 10 * day_ms;
    const int64_t recent_audit_id = repo_.insert_strategy_file_audit(recent_audit);

    const auto result = run_strategy_file_maintenance(repo_, backup_root_, retention, {}, now_ms);
    EXPECT_EQ(result.purged_audit_rows, 1);
    EXPECT_EQ(result.purged_backups, 1);
    EXPECT_EQ(result.removed_temp_files, 0);

    const auto expired_row = repo_.get_strategy_file_backup(expired_id);
    ASSERT_TRUE(expired_row.has_value());
    EXPECT_EQ(expired_row->state, "purged");
    EXPECT_FALSE(std::filesystem::exists(backup_root_ / "s1" / std::to_string(expired_id)));
    const int64_t kept_ids[] = {kept_id, no_expiry_id, restored_id};
    for (const int64_t kept : kept_ids) {
        const auto row = repo_.get_strategy_file_backup(kept);
        ASSERT_TRUE(row.has_value());
        EXPECT_EQ(row->state, kept == restored_id ? "restored" : "active") << kept;
        EXPECT_TRUE(std::filesystem::exists(backup_root_ / "s1" / std::to_string(kept))) << kept;
    }
    bool has_more = false;
    const auto audits = repo_.list_strategy_file_audit("s1", std::nullopt, 10, has_more);
    ASSERT_EQ(audits.size(), 1u);
    EXPECT_EQ(audits[0].id, recent_audit_id);
    EXPECT_NE(audits[0].id, old_audit_id);
}

TEST_F(StrategyFileAuditTest, MaintenanceTruncatesVersionsPerFileAndZeroClearsAll) {
    StrategyFileRetentionConfig retention;
    retention.max_versions_per_file = 2;
    retention.version_retention_days = 30;
    retention.audit_retention_days = 90;
    const int64_t now_ms = 1'700'000'000'000LL;
    const int64_t future = now_ms + 30 * kStrategyFileRetentionDayMs;
    const auto source = workspace_ / "src.txt";
    write_bytes(source, "hello");

    const int64_t a1 = insert_backup_with_content(repo_, backup_root_, source, "s1", "version",
                                                  "a.txt", future, now_ms - 3000);
    const int64_t a2 = insert_backup_with_content(repo_, backup_root_, source, "s1", "version",
                                                  "a.txt", future, now_ms - 2000);
    const int64_t a3 = insert_backup_with_content(repo_, backup_root_, source, "s1", "version",
                                                  "a.txt", future, now_ms - 1000);
    const int64_t b1 = insert_backup_with_content(repo_, backup_root_, source, "s1", "version",
                                                  "b.txt", future, now_ms - 3000);
    const int64_t b2 = insert_backup_with_content(repo_, backup_root_, source, "s1", "version",
                                                  "b.txt", future, now_ms - 2000);
    const int64_t c1 = insert_backup_with_content(repo_, backup_root_, source, "s2", "version",
                                                  "a.txt", future, now_ms - 3000);
    ASSERT_GT(a1, 0);
    ASSERT_GT(a2, a1);
    ASSERT_GT(a3, a2);
    ASSERT_GT(b1, a3);
    ASSERT_GT(b2, b1);
    ASSERT_GT(c1, b2);

    auto result = run_strategy_file_maintenance(repo_, backup_root_, retention, {}, now_ms);
    EXPECT_EQ(result.purged_backups, 1);
    EXPECT_EQ(result.purged_audit_rows, 0);
    const auto purged = repo_.get_strategy_file_backup(a1);
    ASSERT_TRUE(purged.has_value());
    EXPECT_EQ(purged->state, "purged");
    EXPECT_FALSE(std::filesystem::exists(backup_root_ / "s1" / std::to_string(a1)));
    const int64_t active_ids[] = {a2, a3, b1, b2, c1};
    for (const int64_t id : active_ids) {
        const auto row = repo_.get_strategy_file_backup(id);
        ASSERT_TRUE(row.has_value());
        EXPECT_EQ(row->state, "active") << id;
    }
    EXPECT_TRUE(std::filesystem::exists(backup_root_ / "s1" / std::to_string(a2)));
    EXPECT_TRUE(std::filesystem::exists(backup_root_ / "s1" / std::to_string(b2)));
    EXPECT_TRUE(std::filesystem::exists(backup_root_ / "s2" / std::to_string(c1)));

    // max=0：全部活跃版本清掉。
    retention.max_versions_per_file = 0;
    result = run_strategy_file_maintenance(repo_, backup_root_, retention, {}, now_ms);
    EXPECT_EQ(result.purged_backups, 5);
    for (const int64_t id : active_ids) {
        const auto row = repo_.get_strategy_file_backup(id);
        ASSERT_TRUE(row.has_value());
        EXPECT_EQ(row->state, "purged") << id;
        EXPECT_FALSE(std::filesystem::exists(backup_root_ / "s1" / std::to_string(id))) << id;
        EXPECT_FALSE(std::filesystem::exists(backup_root_ / "s2" / std::to_string(id))) << id;
    }
}

TEST_F(StrategyFileAuditTest, MaintenanceRemovesExpiredTempFilesAndKeepsFresh) {
    StrategyFileRetentionConfig retention;
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    const auto old_time = std::filesystem::file_time_type::clock::now() - std::chrono::hours(2);
    const auto fresh_time = std::filesystem::file_time_type::clock::now();

    // 备份根：过期文件 / 过期目录 / 新鲜文件 / 非临时名。
    const auto old_backup_dir = backup_root_ / ".dzweb-backup-olddir";
    write_bytes(old_backup_dir / "inner.bin", "x");
    std::filesystem::last_write_time(old_backup_dir, old_time);
    const auto old_backup_file = backup_root_ / ".dzweb-backup-oldfile";
    write_bytes(old_backup_file, "x");
    std::filesystem::last_write_time(old_backup_file, old_time);
    const auto old_restore_file = backup_root_ / ".dzweb-restore-oldfile";
    write_bytes(old_restore_file, "x");
    std::filesystem::last_write_time(old_restore_file, old_time);
    const auto fresh_restore_file = backup_root_ / ".dzweb-restore-freshfile";
    write_bytes(fresh_restore_file, "x");
    std::filesystem::last_write_time(fresh_restore_file, fresh_time);
    const auto keep_backup_file = backup_root_ / "1";
    write_bytes(keep_backup_file, "x");
    std::filesystem::last_write_time(keep_backup_file, old_time);

    // 策略工作区：过期 upload tmp、新鲜 upload tmp、过期 backup / restore 前缀、旧普通文件。
    const auto old_upload = workspace_ / ".dzweb-upload-old.tmp";
    write_bytes(old_upload, "x");
    std::filesystem::last_write_time(old_upload, old_time);
    const auto fresh_upload = workspace_ / ".dzweb-upload-new.tmp";
    write_bytes(fresh_upload, "x");
    std::filesystem::last_write_time(fresh_upload, fresh_time);
    const auto old_workspace_backup = workspace_ / ".dzweb-backup-ws";
    write_bytes(old_workspace_backup, "x");
    std::filesystem::last_write_time(old_workspace_backup, old_time);
    const auto old_workspace_restore_dir = workspace_ / ".dzweb-restore-dir";
    write_bytes(old_workspace_restore_dir / "inner.bin", "x");
    std::filesystem::last_write_time(old_workspace_restore_dir, old_time);
    const auto regular_old = workspace_ / "notes.txt";
    write_bytes(regular_old, "x");
    std::filesystem::last_write_time(regular_old, old_time);

    const std::vector<std::pair<std::string, std::filesystem::path>> roots = {{"s1", workspace_}};
    const auto result = run_strategy_file_maintenance(repo_, backup_root_, retention, roots, now_ms,
                                                      /*temp_ttl_ms=*/3600LL * 1000);
    // 过期：备份根 3（olddir / oldfile / restore-oldfile）+ 工作区 3（upload / backup / restore）=
    // 6。
    EXPECT_EQ(result.removed_temp_files, 6);
    EXPECT_FALSE(std::filesystem::exists(old_backup_dir));
    EXPECT_FALSE(std::filesystem::exists(old_backup_file));
    EXPECT_FALSE(std::filesystem::exists(old_restore_file));
    EXPECT_FALSE(std::filesystem::exists(old_upload));
    EXPECT_FALSE(std::filesystem::exists(old_workspace_backup));
    EXPECT_FALSE(std::filesystem::exists(old_workspace_restore_dir));
    // 新鲜与非临时名保留。
    EXPECT_TRUE(std::filesystem::exists(fresh_restore_file));
    EXPECT_TRUE(std::filesystem::exists(fresh_upload));
    EXPECT_TRUE(std::filesystem::exists(keep_backup_file));
    EXPECT_TRUE(std::filesystem::exists(regular_old));
}

TEST_F(StrategyFileAuditTest, RecordAuditWritesRowAndHandlesMissingOptionals) {
    StrategyFileAuditInsert ok_row;
    ok_row.ts = 1234;
    ok_row.actor = "alice";
    ok_row.strategy_id = "s1";
    ok_row.path = "a.txt";
    ok_row.action = "upload";
    ok_row.size = int64_t{5};
    ok_row.sha256 = std::string{kHelloSha256};
    ok_row.result = "ok";
    EXPECT_TRUE(record_strategy_file_audit(repo_, ok_row));

    StrategyFileAuditInsert failed_row;
    failed_row.ts = 2345;
    failed_row.actor = "alice";
    failed_row.strategy_id = "s1";
    failed_row.path = "a.txt";
    failed_row.action = "delete";
    failed_row.result = "failed";
    failed_row.reason = "strategy read only";
    EXPECT_TRUE(record_strategy_file_audit(repo_, failed_row));

    bool has_more = false;
    const auto rows = repo_.list_strategy_file_audit("s1", std::nullopt, 10, has_more);
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(rows[0].ts, 2345);
    EXPECT_EQ(rows[0].result, "failed");
    EXPECT_EQ(rows[0].reason, "strategy read only");
    EXPECT_FALSE(rows[0].size.has_value());
    EXPECT_FALSE(rows[0].sha256.has_value());
    EXPECT_EQ(rows[1].ts, 1234);
    EXPECT_EQ(rows[1].result, "ok");
    ASSERT_TRUE(rows[1].size.has_value());
    EXPECT_EQ(*rows[1].size, 5);
    ASSERT_TRUE(rows[1].sha256.has_value());
    EXPECT_EQ(*rows[1].sha256, kHelloSha256);
}

TEST_F(StrategyFileAuditTest, MaintenanceVersionGroupingKeyKeepsStrategyPathSeparate) {
    const auto source = workspace_ / "v.txt";
    write_bytes(source, "data");
    // 无分隔符拼接时 ("s","1a") 与 ("s1","a") 会撞成同一键；分组键必须区分两组。
    const int64_t id_a = insert_backup_with_content(repo_, backup_root_, source, "s", "version",
                                                    "1a", std::nullopt, 1'700'000'000'000LL);
    const int64_t id_b = insert_backup_with_content(repo_, backup_root_, source, "s1", "version",
                                                    "a", std::nullopt, 1'700'000'000'001LL);
    ASSERT_GT(id_a, 0);
    ASSERT_GT(id_b, 0);

    StrategyFileRetentionConfig retention;
    retention.max_versions_per_file = 1;
    retention.version_retention_days = 30;
    const auto result = run_strategy_file_maintenance(repo_, backup_root_, retention, {},
                                                      1'700'000'000'010LL, 3600LL * 1000);
    EXPECT_EQ(result.purged_backups, 0);
    const auto row_a = repo_.get_strategy_file_backup(id_a);
    const auto row_b = repo_.get_strategy_file_backup(id_b);
    ASSERT_TRUE(row_a.has_value());
    ASSERT_TRUE(row_b.has_value());
    EXPECT_EQ(row_a->state, "active");
    EXPECT_EQ(row_b->state, "active");
}

TEST_F(StrategyFileAuditTest, MaintenanceClassRunOnceAndThreadLifecycle) {
    auto repo = std::make_shared<Repository>(":memory:");
    StrategyFileAuditInsert stale;
    stale.ts = 1;
    stale.actor = "admin";
    stale.strategy_id = "s1";
    stale.path = "a.txt";
    stale.action = "save";
    stale.result = "ok";
    ASSERT_GT(repo->insert_strategy_file_audit(stale), 0);

    const auto old_temp = backup_root_ / ".dzweb-backup-stale";
    write_bytes(old_temp, "x");
    std::filesystem::last_write_time(
        old_temp, std::filesystem::file_time_type::clock::now() - std::chrono::hours(2));

    StrategyFileRetentionConfig retention;
    retention.max_versions_per_file = 5;
    retention.version_retention_days = 30;
    retention.audit_retention_days = 1;
    int provider_calls = 0;
    StrategyFileMaintenance maintenance(
        repo, backup_root_, retention,
        [&provider_calls, this] {
            ++provider_calls;
            return std::vector<std::pair<std::string, std::filesystem::path>>{{"s1", workspace_}};
        },
        std::chrono::milliseconds(50));

    const auto first = maintenance.run_once();
    EXPECT_EQ(provider_calls, 1);
    EXPECT_EQ(first.purged_audit_rows, 1);
    EXPECT_EQ(first.removed_temp_files, 1);
    EXPECT_FALSE(std::filesystem::exists(old_temp));

    // start() 后台线程先跑一次再等待 interval；stop() join 不挂死。
    maintenance.start();
    maintenance.stop();
    EXPECT_GE(provider_calls, 2);
    // 重复 stop 安全；析构再 stop 也安全。
    maintenance.stop();
}

}  // namespace
}  // namespace dztrader::webui
