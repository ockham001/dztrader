/**
 * @file market_db.h
 * @brief 行情库（market.db）建库/重建门面（master 启动调用；ADR 0073）
 *
 * 职责：
 * - 首次启动建库：WAL + 四张表（`instruments` 合约字典 + 三张交易小节表）+ 90 品种/3
 *   交易所默认种子，`PRAGMA user_version = kMarketSchemaVersion`；
 * - 旧版本库 / 损坏库：改名保留（不删除）后新建空库——开发期无迁移链，旧 dev 库直接丢弃；
 * - 重复启动幂等：版本一致时先**只读探测**四张表（查 `sqlite_master`），齐全则**零写入**
 *   直接返回（不开写连接、不开事务、不写 `user_version`）；有缺失才只建缺失的表、只往
 *   新建的表播种。已存在的表与行一律不动——用户手工删掉的小节行不会复活（#697）。
 *   `instruments` 保持自愈建表。
 *
 * 只有 master 能建库与改名重建（ADR 0073 决策 4）：market.db 是多写入者文件，
 * 任一子进程各自改名重建会让持有旧 inode 的进程看到不同文件（裂脑）。
 *
 * ## 版本与表数
 *
 * v2 = 三张交易小节表（#642 落地）+ 合约字典表 `instruments`（#646 从交易库迁入声明）；
 * v1 = 只有三张交易小节表（#642）。v1 旧库按版本不符**改名重建**（无迁移链，开发期策略）。
 *
 * ## 为什么独立实现两份建库门面（不与 `dztdstore` 共用）
 *
 * 两个库的表集、版本常量、重建策略都不同（ADR 0073 决策 1）：共用会让「重建哪个库」
 * 变成运行期判断，而它必须是编译期就确定的。
 *
 * 本层直连 sqlite3 C API（与 `trading_sessions.h` 同一条依赖纪律：不依赖 SDK 私有 DB
 * 端口、不依赖任何 apps/ 代码）。合约表的**声明与写端契约**在 `instruments.h`
 * （声明本身由 `dbschema` 的通用类型表达）；建库门面按同一份声明机械建表。
 */
#ifndef DZTRADER_MARKETSTORE_MARKET_DB_H_
#define DZTRADER_MARKETSTORE_MARKET_DB_H_

#include <cstdint>
#include <filesystem>
#include <string>

namespace dztrader::marketstore {

/// 行情库 schema 版本（写入 SQLite `PRAGMA user_version`；只增不改，无迁移链）。
/// v2 = `instruments` 合约字典表迁入（#646，ADR 0073 决策 1）。
inline constexpr int kMarketSchemaVersion = 2;

/// 建库/重建结果（master 记录 ERROR/INFO 日志用）
struct MarketDbInitReport {
    enum class Status : uint8_t {
        Created,   ///< 首次建库（文件不存在）
        Existing,  ///< 已存在且版本一致（幂等启动）
        Rebuilt,   ///< 旧版本/损坏库已改名保留并新建
    };

    Status status = Status::Existing;
    int previous_version = 0;    ///< Existing/Rebuilt: 探测到的 user_version（-1=损坏/不可读）
    std::string backup_path;     ///< Rebuilt: 旧库改名后的主文件路径（空=未改名）
    std::string rebuild_reason;  ///< Rebuilt: schema_version_mismatch / corrupt_or_unreadable
};

/// 建库/重建 + 版本校验（幂等）。
///
/// 分类（ADR 0073 决策 4）：
/// - Created / Existing / Rebuilt：缺失建库、版本一致幂等自愈（#697：四张表齐全时零写入，
///   有缺失才逐表补建/补播）、旧版本或明确损坏（SQLITE_CORRUPT / SQLITE_NOTADB）改名
///   保留后新建；
/// - 可重试失败（并发锁 busy/locked、路径非普通文件、打开失败等）抛
///   std::runtime_error 且不改名、不建库 —— 调用方（master）记 ERROR 并降级启动。
///
/// @throws std::runtime_error 建库/探测失败（消息含路径与 sqlite 错误原文）
MarketDbInitReport ensure_market_db(const std::filesystem::path& path);

/// 旧库/坏库改名保留（主文件 + `-wal`/`-shm` 伴生文件一起改名，不删除旧文件）；
/// 返回改名后主文件路径（`<path>.old-<timestamp>[-N]`）。文件系统失败抛 std::runtime_error。
std::string quarantine_market_db(const std::filesystem::path& path);

}  // namespace dztrader::marketstore

#endif  // DZTRADER_MARKETSTORE_MARKET_DB_H_
