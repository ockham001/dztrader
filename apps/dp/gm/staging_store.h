/**
 * @file staging_store.h
 * @brief `platform.db` 导入批次头 / 暂存行的**唯一读写实现**（#819 fetch 写端；
 *        #820 commit / discard / gc 复用）
 *
 * ## 为什么由 dzdp_gm 打开 `platform.db`
 *
 * 契约 rest §2.12：`platform.db` 的批次头与批次状态由 `dzweb` 写，**暂存行**由数据提供商
 * 工具子进程写（ADR 0082 决策 3）。取数子进程要写暂存行，必须自己拿到这个库的连接；本类
 * 把「打开 / 建表断言 / 批次头 CRUD / 暂存行批量写」收敛成一份，避免 #820 再写一套。
 *
 * ## 表定义纪律
 *
 * - 表名 / 列声明 / 暂存行派生规则全部来自 `libs/marketstore` 的 `import_staging_schema.h`
 *   （`build_schema_ddl` 生成 DDL），**本文件不手写列清单**；
 * - 打开后跑 `assert_import_staging_schema()`：真实表形态与声明不一致立即失败（明确失败，
 *   不静默继续）；
 * - `platform.db` 不存在时创建文件并建这两张表（`CREATE TABLE IF NOT EXISTS`，与 dzweb
 *   建库同一份 DDL）：#812 用户故事 33 要求 CLI 能脱离 Web 界面单独跑完取数闭环，
 *   `#820` 的「纯命令行闭环」验收也依赖它。**绝不**触碰 `market.db`、**绝不**切 journal_mode。
 *
 * ## 异常安全（#819 AC）
 *
 * 取数成功 → {@link replace_staging_rows} 在**单事务**里先删本批旧行再批量写新行 →
 * {@link mark_ready} 单独把批次置就绪。两步之间崩溃 = 暂存行已落盘、批次停在 `fetching`：
 * 重跑同一 `--batch-id` 会先清掉旧行再重写（可重试），或由 `discard` / `gc` 丢弃。
 *
 * ## #820 扩展（commit / discard / gc 复用同一份实现）
 *
 * `dzdp_gm commit|discard|gc` 不重写一套 SQL，而是在本类上补四类能力：
 *
 * - {@link open_existing}：打开**既有**库（缺失 = `std::nullopt`，绝不创建），三个新子命令
 *   不得替用户凭空造库；
 * - 条件状态迁移（{@link transition_status} / {@link mark_ready_with_failure} /
 *   {@link mark_ready_clearing_failure}）：单条 `UPDATE ... WHERE status = ?`，并发下唯一
 *   赢家；返回 false 表示状态已被别人改（由调用方重新读批次决定收敛）；
 * - 平台库侧收尾（{@link finalize_commit} / {@link discard_batch} / {@link abandon_batch}）：
 *   删暂存行 + 置状态在**同一事务**里完成，崩溃不会留下「行删了、状态没改」的中间态；
 * - {@link list_batches_updated_before}：gc 的过期候选枚举。
 *
 * **批次头列**（12 列；`apps/webui/tests/trading_sessions_init_test.cpp` 钉总数）：summary /
 * failure / committed_at 落在既有列上；`skipped_json` 是 #857 追加的映射期跳过统计承载列
 * （可空，无跳过 = NULL）；`created_by` 是 #838 追加的批次属主列（可空，CLI 直接创建 /
 * 遗留批次 = NULL）。后两列对旧库都由 `migrate_import_batch_schema()` 机械补列。
 */
#ifndef DZTRADER_DP_GM_STAGING_STORE_H_
#define DZTRADER_DP_GM_STAGING_STORE_H_

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <sqlite3.h>

#include <nlohmann/json.hpp>

#include <dztrader/marketstore/import_staging_schema.h>
#include <dztrader/marketstore/instruments.h>

namespace dztrader::dp::gm {

/// 批次头一行：语义定义在存储层（`marketstore::ImportBatchRow`，#821 收敛），CLI 侧只保留
/// 既有类型名，调用点不变。
using ImportBatchRow = marketstore::ImportBatchRow;

/// UTC ISO8601 秒级时间戳（委托 `marketstore::import_utc_now_iso8601()`：取时刻 + 格式
/// 的唯一实现；CLI 侧保留既有名称，调用点不变）。
[[nodiscard]] std::string utc_now_iso8601();

/// `platform.db` 暂存库连接（RAII；不可拷贝）。
class StagingStore {
public:
    StagingStore(const StagingStore&) = delete;
    StagingStore& operator=(const StagingStore&) = delete;
    StagingStore(StagingStore&& other) noexcept
        : db_(other.db_) {
        other.db_ = nullptr;
    }
    StagingStore& operator=(StagingStore&& other) noexcept;
    ~StagingStore();

    /// 打开 `platform.db`（缺失则创建）并确保两张暂存表存在；失败抛 `std::runtime_error`。
    ///
    /// @param platform_db_path 由调用方给（`paths::platform_db()`）；本类不依赖 `paths::`
    /// @throws std::runtime_error 打开失败 / DDL 失败 / 物理表形态与声明不一致
    [[nodiscard]] static StagingStore open(const std::filesystem::path& platform_db_path);

    /// 底层连接（只读用途：调用方给 `marketstore::load_import_staging_rows` 等共享函数）
    [[nodiscard]] sqlite3* handle() const noexcept { return db_; }

    /// 创建批次头（`status = fetching`；`batch_id` 自增）。
    /// @throws std::runtime_error SQL 失败
    [[nodiscard]] std::int64_t create_batch(std::string_view provider,
                                            std::string_view mode_token,
                                            const nlohmann::json& request);

    /// 读批次头；不存在返回 `std::nullopt`。
    [[nodiscard]] std::optional<ImportBatchRow> load_batch(std::int64_t batch_id) const;

    /// 用一批暂存行**替换**该批次的全部暂存行（单事务：先删后写；崩溃则回滚、旧行保留）。
    ///
    /// @param rows 已映射的暂存记录（空集合 = 该范围无数据，清空旧行）
    /// @throws std::runtime_error SQL 失败（已回滚）
    void replace_staging_rows(std::int64_t batch_id,
                              std::span<const marketstore::InstrumentRecord> rows);

    /// 批次置 `ready`（清空 `failure_json`，推进 `updated_at`），并写入映射期跳过统计。
    ///
    /// @param skipped_json 跳过统计的库列文本（`instrument_import_skipped_text()` 的形状；
    ///                     空串 = 无跳过，列写 NULL）。与 `status=ready` 同一条 UPDATE：
    ///                     批次一旦可读，跳过统计就已经在行上，刷新后仍可回看（#857）。
    void mark_ready(std::int64_t batch_id, std::string_view skipped_json = {});

    /// 批次置 `failed` 并写入失败分类（`failure` 为 `provider_failure_json()` 形状）
    void mark_failed(std::int64_t batch_id, const nlohmann::json& failure);

    /// 该批次暂存行数（成功输出 / 真机取证用）
    [[nodiscard]] std::int64_t count_staging_rows(std::int64_t batch_id) const;

    // ------------------------------------------------------------------
    // #820：commit / discard / gc 的读写边界（与上面 #819 取数写端共用同一个连接类）
    // ------------------------------------------------------------------

    /// 打开**既有** `platform.db`（缺失 = `std::nullopt`，**绝不创建文件、不 mkdir**）。
    ///
    /// `commit` / `discard` / `gc` 的入口：库不存在时由调用方报「暂存不可用 / 批次不存在」，
    /// 不能像 {@link open} 那样替用户造一个空库。打开后校验两张暂存表存在并跑
    /// {@link marketstore::assert_import_staging_schema}（表形态不符立即失败）；
    /// `busy_timeout` 与 {@link open} 同档（15000 ms）。
    ///
    /// @param platform_db_path 由调用方给（`paths::platform_db()`）
    /// @throws std::runtime_error 打开失败 / 表缺失 / 暂存表形态与声明不一致
    [[nodiscard]] static std::optional<StagingStore> open_existing(
        const std::filesystem::path& platform_db_path);

    /// 条件状态迁移（单条 `UPDATE ... WHERE batch_id = ? AND status = ?`，原子）。
    ///
    /// @return `sqlite3_changes() > 0`；false = 状态已被别人改 / 批次不存在（并发下唯一赢家，
    ///         不是异常——调用方据此重新读批次决定收敛）
    [[nodiscard]] bool transition_status(std::int64_t batch_id,
                                         std::string_view expected_status,
                                         std::string_view new_status);

    /// 提交失败收敛：条件 `committing` → `ready`，同时写入 `failure_json`、推进 `updated_at`
    /// （单条 UPDATE，原子）。
    ///
    /// @return 是否命中；false = 状态已变 / 批次不存在（不抛）
    [[nodiscard]] bool mark_ready_with_failure(std::int64_t batch_id,
                                               const nlohmann::json& failure);

    /// 提交未生效的收敛（gc 用）：条件 `committing` → `ready`，同时把 `failure_json` 置 NULL、
    /// 推进 `updated_at`（单条 UPDATE，原子）。
    ///
    /// @return 是否命中；false = 状态已变 / 批次不存在（不抛）
    [[nodiscard]] bool mark_ready_clearing_failure(std::int64_t batch_id);

    /// 只写 `failure_json` + `updated_at`，状态不变（用于在 `committing` 上标
    /// `commit_unconfirmed`，供人工核对）。
    ///
    /// @throws std::runtime_error 批次不存在
    void write_failure(std::int64_t batch_id, const nlohmann::json& failure);

    /// 提交成功的平台库侧原子收尾（单事务 `BEGIN IMMEDIATE`）：DELETE 该批暂存行 +
    /// 置 `committed`、写 `summary_json` / `committed_at`、清 `failure_json`。
    ///
    /// @return 删除的暂存行数
    /// @throws std::runtime_error 批次不存在或状态不是 `committing`（**已回滚**；消息含
    ///         batch_id 与当前状态，调用方据此归 `commit_unconfirmed`）
    [[nodiscard]] std::int64_t finalize_commit(std::int64_t batch_id,
                                               const nlohmann::json& summary);

    /// 取消（discard）单事务：DELETE 该批暂存行；`ready` / `failed` 时置 `discarded`；
    /// `discarded` / `abandoned` 时保留原状态（重复取消幂等）；其它状态抛异常。
    ///
    /// @return 删除的暂存行数
    /// @throws std::runtime_error 批次不存在 / 状态不允许取消（**已回滚**）
    [[nodiscard]] std::int64_t discard_batch(std::int64_t batch_id);

    /// gc 回收单事务：**条件**更新为 `abandoned`（`batch_id` + 期望状态 + `updated_at < cutoff`）
    /// 命中后才 DELETE 暂存行，二者同一事务原子生效。
    ///
    /// 条件写是契约 rest §2.12.4「不得静默删暂存」的落实：候选查询与回收之间批次可能被
    /// 并发推进（如 `ready` → `committing`），此时命中 0 行 → 回滚抛错，由 gc 记入 `errors`
    /// 而不是删掉一个正在提交的批次的暂存行。
    ///
    /// @param expected_status 候选查询时的状态（只接受 `fetching` / `ready`）
    /// @param cutoff_utc 与候选查询相同的 `updated_at` 截止时间（UTC ISO8601 文本）
    /// @return 删除的暂存行数
    /// @throws std::runtime_error 批次不存在 / 状态已变 / 批量不属于可回收状态（**已回滚**）
    [[nodiscard]] std::int64_t abandon_batch(std::int64_t batch_id,
                                             std::string_view expected_status,
                                             std::string_view cutoff_utc);

    /// 按状态 + `updated_at` 早于 cutoff（UTC ISO8601 文本，字典序即时间序）列批次，
    /// 按 `batch_id` 升序。gc 的过期候选枚举。
    [[nodiscard]] std::vector<ImportBatchRow> list_batches_updated_before(
        std::string_view status, std::string_view cutoff_utc) const;

private:
    StagingStore() = default;

    sqlite3* db_ = nullptr;
};

}  // namespace dztrader::dp::gm

#endif  // DZTRADER_DP_GM_STAGING_STORE_H_
