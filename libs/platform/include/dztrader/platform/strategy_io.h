#ifndef DZTRADER_PLATFORM_STRATEGY_IO_H_
#define DZTRADER_PLATFORM_STRATEGY_IO_H_

/**
 * @file strategy_io.h
 * @brief 策略库（strategy.db）的 schema 门面、UTF-8 清洗与只读查询共享接口。
 *
 * 归属（ADR 0090 决策 4 / 契约 strategy「策略 I/O 持久化与订阅」）：
 * - 主进程是 `$DZTRADER_HOME/db/strategy.db` 的唯一写者：启动期 `ensure_strategy_db()`
 *   建库/迁移（WAL、`user_version=1`、`strategy_io` 表与两个索引）；版本不符或损坏时
 *   连同 `-wal` / `-shm` 改名保留后新建，失败由调用方降级（不阻塞启动）。
 * - dzweb 只读查询 `query_strategy_io()`：库缺失 / 版本不符 / 损坏 / 等锁 / 查询失败
 *   返回降级原因码，**不创建、不重建**库。
 * - 写端与 dzweb 共用同一份 schema 常量与原因码，避免表名/版本/原因码出现第二份定义。
 */

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dztrader::platform {

/// 策略库 schema 版本（写入 SQLite `PRAGMA user_version`；只增不改，无迁移链）。
/// v1 = `strategy_io` 表 + `idx_strategy_io_sid_id` / `idx_strategy_io_ts`（ADR 0090 决策 4）。
inline constexpr int kStrategySchemaVersion = 1;

/// 写端等锁上限（契约 strategy「策略 I/O 持久化与订阅」/ ADR 0090 决策 4）。
inline constexpr int kStrategyWriteBusyTimeoutMs = 15000;

/// dzweb 只读连接等锁上限（契约 strategy / ADR 0090 决策 4）。
inline constexpr int kStrategyReadBusyTimeoutMs = 200;

/// 策略 I/O 写端批量 INSERT 的唯一 SQL 文本（列清单与占位符；master 写线程共用）。
inline constexpr char kStrategyIoInsertSql[] =
    "INSERT INTO strategy_io (strategy_id, direction, ts, content) VALUES (?, ?, ?, ?)";

/// 策略库建库/重建结果（master 记录 INFO / ERROR 日志用）。
struct StrategyDbInitReport {
    enum class Status : uint8_t {
        Created,   ///< 首次建库（文件不存在）
        Existing,  ///< 已存在且版本一致（幂等启动，零写入）
        Rebuilt,   ///< 旧版本 / 损坏库已改名保留并新建
    };

    Status status = Status::Existing;
    int previous_version = 0;    ///< Existing/Rebuilt：探测到的 user_version（-1 = 损坏/不可读）
    std::string backup_path;     ///< Rebuilt：旧库改名后的主文件路径（空 = 未改名）
    std::string rebuild_reason;  ///< Rebuilt：schema_version_mismatch / corrupt_or_unreadable
};

/// 建库 / 版本校验 / 改名重建（幂等）。
///
/// 分类：
/// - 文件不存在 → 建库（WAL + `strategy_io` 表 + 两个索引 + `user_version=1`）→ Created；
/// - 版本一致且表存在 → 零写入 → Existing；
/// - 版本不符 / 明确损坏（SQLITE_CORRUPT / SQLITE_NOTADB） / 版本一致但表缺失 →
///   连同 `-wal` / `-shm` 改名保留后新建 → Rebuilt（历史丢失，ADR 0090 已接受）；
/// - 可重试失败（并发锁 busy/locked、路径非普通文件、打开失败等）抛
///   `std::runtime_error` 且不改名、不建库 —— 调用方（master）记 ERROR 并降级启动。
///
/// @throws std::runtime_error 建库 / 探测失败（消息含路径与 sqlite 错误原文）
StrategyDbInitReport ensure_strategy_db(const std::filesystem::path& path);

/// 旧库 / 坏库改名保留：主文件与 `-wal` / `-shm` 伴生文件一起改名（不删除旧文件）；
/// 返回改名后主文件路径（`<path>.old-<timestamp>[-N]`）。文件系统失败抛 std::runtime_error。
std::string quarantine_strategy_db(const std::filesystem::path& path);

/// 把非法 UTF-8 字节序列替换为 U+FFFD（EF BF BD），合法序列与内嵌 NUL 原样保留。
///
/// 按 Unicode §3.9 建议的「最大合法子部分」（maximal subpart）判定：一个不完整或非法的
/// 多字节序列里，能构成合法前缀的字节合起来替换为一个 U+FFFD，其余非法字节各自替换。
/// 本函数不做 NFC 规范化、不拒绝内嵌 NUL。
std::string sanitize_utf8_replace(std::string_view input);

/// 策略 I/O 记录（`strategy_io` 一行）。
struct StrategyIoRecord {
    int64_t id = 0;
    std::string strategy_id;
    std::string direction;  ///< "in" / "out"
    int64_t ts = 0;         ///< UTC epoch 毫秒（主进程收到帧的时刻）
    std::string content;    ///< 完整原文（不截断；可能含内嵌 NUL）
};

/// 只读查询可用性（契约 rest §2.14 / §2.9.8 五码）。
enum class StrategyIoAvailability : uint8_t {
    Ok,
    NotFound,        ///< not_found：库文件不存在（不创建）
    SchemaMismatch,  ///< schema_mismatch：user_version != kStrategySchemaVersion
    OpenFailed,      ///< open_failed：打开失败 / 损坏 / 非 SQLite / 只读不可用
    Busy,            ///< busy：busy_timeout 内未取得读锁
    QueryFailed,     ///< query_failed：查询执行失败
};

/// 可用性 → 契约 reason 码（Ok 返回 nullptr）。
const char* strategy_io_reason_text(StrategyIoAvailability availability);

/// 只读查询结果：`Ok` 时 `items` / `next_cursor` 有效；其余 `availability` 为降级原因。
struct StrategyIoQueryResult {
    StrategyIoAvailability availability = StrategyIoAvailability::Ok;
    std::vector<StrategyIoRecord> items;  ///< 按 id 倒序（最新在前）
    std::optional<int64_t> next_cursor;   ///< 下一页 before_id（= 本页最小 id）；无更多为 nullopt
};

/// 只读游标分页查询（dzweb 按策略 ID 查询；**不创建、不重建库**）。
///
/// - 条件：`strategy_id = ?` 且（给了 `before_id` 时）`id < before_id`；
/// - `ORDER BY id DESC LIMIT limit`（调用方负责校验 limit ∈ [1,1000]）；
/// - 为判定 `next_cursor` 多取一行：存在更旧行则 `next_cursor` = 本页返回的最小 id
///   （客户端原样回传作为下一页 `before_id`），否则 nullopt；清理造成的 id 空洞天然容忍；
/// - `busy_timeout_ms` 默认 `kStrategyReadBusyTimeoutMs`（200ms）；
/// - 任何失败都返回降级原因，不抛异常。
StrategyIoQueryResult query_strategy_io(const std::filesystem::path& path,
                                        const std::string& strategy_id,
                                        std::optional<int64_t> before_id,
                                        int limit,
                                        int busy_timeout_ms = kStrategyReadBusyTimeoutMs);

}  // namespace dztrader::platform

#endif  // DZTRADER_PLATFORM_STRATEGY_IO_H_
