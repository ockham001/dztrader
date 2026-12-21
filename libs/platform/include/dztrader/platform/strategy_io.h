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
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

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

/// 清理间隔下限（秒）：`cleanup_interval_sec` 校验 >0，低于此值时钳为此值后生效并持久化
/// （契约 process「strategy_console 配置段」/ ADR 0090 决策 5）。
inline constexpr int kMinCleanupIntervalSec = 60;

/// 策略控制台保留配置（`dztraderd.json` 的 `strategy_console` 段；契约 process
/// 「strategy_console 配置段」/ ADR 0090 决策 5）。四字段均为正整数且全量出现。
struct StrategyConsoleConfig {
    /// 每策略最多保留的行数（默认）。
    static constexpr int kDefaultMaxRowsPerStrategy = 5000;
    /// 最长保留天数（默认）。
    static constexpr int kDefaultMaxAgeDays = 30;
    /// 全部策略合计最多保留的行数（默认）。
    static constexpr int kDefaultMaxTotalRows = 100000;
    /// 后台清理维护任务触发间隔秒数（默认）。
    static constexpr int kDefaultCleanupIntervalSec = 3600;
    /// 清理间隔下限（与命名空间常量同源）。
    static constexpr int kMinCleanupIntervalSec = dztrader::platform::kMinCleanupIntervalSec;

    int max_rows_per_strategy = kDefaultMaxRowsPerStrategy;
    int max_age_days = kDefaultMaxAgeDays;
    int max_total_rows = kDefaultMaxTotalRows;
    int cleanup_interval_sec = kDefaultCleanupIntervalSec;

    bool operator==(const StrategyConsoleConfig&) const = default;
};

/// 清理每批最多删除行数与单批事务上限（每批 `LIMIT` 件、短事务、批间让出）。
inline constexpr int kStrategyIoCleanupBatchSize = 256;
/// 清理后触发 VACUUM 的 freelist 页占比阈值（百分比，`freelist_count * 100 >= page_count * 25`）。
inline constexpr int kStrategyVacuumFreelistPercent = 25;
/// VACUUM / wal_checkpoint 前临时降低的 busy_timeout（毫秒），避免维护任务长时间阻塞只读，
/// 完成后恢复原值。
inline constexpr int kStrategyMaintenanceBusyTimeoutMs = 200;

/// 清理 SQL 单源（平台测试以 `EXPLAIN QUERY PLAN` 断言索引命中）：
/// - 超龄：`WHERE ts <?` 走 `idx_strategy_io_ts`；
/// - 每策略超限：`WHERE strategy_id=? ORDER BY id ASC` 走 `idx_strategy_io_sid_id`；
/// - 总量超限：`ORDER BY ts, id` 走 `idx_strategy_io_ts`。
/// 三条 SQL 都只操作 `strategy_io` 表，不触碰其它表 / 未来备份表。
inline constexpr char kStrategyIoDeleteAgedSql[] =
    "DELETE FROM strategy_io WHERE id IN "
    "(SELECT id FROM strategy_io WHERE ts < ? ORDER BY ts LIMIT ?)";
inline constexpr char kStrategyIoDeleteStrategyOverflowSql[] =
    "DELETE FROM strategy_io WHERE id IN "
    "(SELECT id FROM strategy_io WHERE strategy_id = ? ORDER BY id ASC LIMIT ?)";
inline constexpr char kStrategyIoDeleteTotalOverflowSql[] =
    "DELETE FROM strategy_io WHERE id IN "
    "(SELECT id FROM strategy_io ORDER BY ts ASC, id ASC LIMIT ?)";

/// 清理中止回调：返回 true 时在批间提前结束（停机 / 超时）。
using StrategyIoCleanupAbortFn = std::function<bool()>;

/// 清理维护选项（写线程注入中止回调；测试可注入相位接缝验证 BUSY 捕获）。
struct StrategyIoCleanupOptions {
    int batch_size = kStrategyIoCleanupBatchSize;
    StrategyIoCleanupAbortFn should_abort;
    /// 测试接缝：VACUUM 执行前调用（可在回调内持有写锁验证 BUSY 被捕获且不抛异常）。
    std::function<void()> before_vacuum;
};

/// 一轮清理统计（可观测：各阶段删除数、VACUUM / checkpoint 结果、中止与首条错误）。
struct StrategyIoCleanupStats {
    int64_t deleted_age = 0;            ///< 按 ts 删超龄行数
    int64_t deleted_per_strategy = 0;   ///< 每策略超 max_rows_per_strategy 删除行数
    int64_t deleted_total = 0;          ///< 总量超 max_total_rows 删除行数
    bool aborted = false;               ///< 中止回调要求提前结束
    bool vacuum_attempted = false;      ///< 满足 freelist 占比条件并尝试过 VACUUM
    bool vacuum_performed = false;      ///< VACUUM 成功
    bool vacuum_busy = false;           ///< VACUUM 因 BUSY/LOCKED 放弃（尽力而为，不记为错误）
    bool checkpoint_attempted = false;  ///< 执行过 PRAGMA wal_checkpoint(TRUNCATE)
    bool checkpoint_performed = false;  ///< checkpoint 完整完成（busy=0）
    bool checkpoint_busy = false;       ///< checkpoint 部分完成 / BUSY
    std::string error;                  ///< 首条错误（空 = 无错误；不抛异常）
};

/// 对已打开的写连接执行一轮策略 I/O 清理（不抛异常，失败记入 `stats.error`）。
///
/// 执行顺序（契约 strategy「策略 I/O 持久化与订阅」/ ADR 0090 决策 5）：
/// 1. 按 `ts` 删超龄行（`ts < now_ms - max_age_days * 86400000`）；
/// 2. 每策略超 `max_rows_per_strategy` 删最旧（按 `id` 升序，利用 `idx_strategy_io_sid_id`）；
/// 3. 总量超 `max_total_rows` 删最旧（按 `ts, id` 升序，利用 `idx_strategy_io_ts`）。
/// 每批最多 `options.batch_size` 行、每批一个短事务（`BEGIN IMMEDIATE`…`COMMIT/ROLLBACK`）、
/// 批间 `std::this_thread::yield()` 并检查 `options.should_abort` 可提前结束。
/// 清理只删 `strategy_io` 表。
///
/// 清理完成后（未中止）：先在维护阶段把 busy_timeout 临时降为
/// kStrategyMaintenanceBusyTimeoutMs（200ms，结束后恢复）；`freelist_count > 0` 且占比
/// >= 25% 时尽力 `VACUUM`（BUSY/LOCKED 记 `vacuum_busy`，不抛异常），随后执行
/// `PRAGMA wal_checkpoint(TRUNCATE)`（best-effort）。
///
/// @param db 已打开的 SQLite 写连接（由调用方保证线程归属与连接有效）
/// @param config 生效的保留配置
/// @param now_ms 当前 UTC epoch 毫秒（超龄阈值基准）
/// @param options 批次大小与中止/相位回调
StrategyIoCleanupStats cleanup_strategy_io(sqlite3* db,
                                           const StrategyConsoleConfig& config,
                                           int64_t now_ms,
                                           const StrategyIoCleanupOptions& options = {});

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
