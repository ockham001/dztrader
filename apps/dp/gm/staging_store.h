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
 */
#ifndef DZTRADER_DP_GM_STAGING_STORE_H_
#define DZTRADER_DP_GM_STAGING_STORE_H_

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <sqlite3.h>

#include <nlohmann/json.hpp>

#include <dztrader/marketstore/import_staging_schema.h>
#include <dztrader/marketstore/instruments.h>

namespace dztrader::dp::gm {

/// 批次头一行（契约 rest §2.12.3 的 `batch` 子集；时间与 JSON 列为原始文本）
struct ImportBatchRow {
    std::int64_t batch_id = 0;
    std::string provider;
    std::string status;
    std::string mode;
    std::string request_json;
    std::string summary_json;  ///< 空 = NULL
    std::string failure_json;  ///< 空 = NULL
    std::string created_at;
    std::string updated_at;
    std::string committed_at;  ///< 空 = NULL
};

/// UTC ISO8601 秒级时间戳（`YYYY-MM-DDTHH:MM:SSZ`；批次头时间列的唯一格式）。
///
/// 格式化委托 `marketstore::instrument_format_utc_iso8601()`：合约 `updated_at` 与批次头
/// 时间列必须同一格式，格式串只有那一份实现。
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

    /// 批次置 `ready`（清空 `failure_json`，推进 `updated_at`）
    void mark_ready(std::int64_t batch_id);

    /// 批次置 `failed` 并写入失败分类（`failure` 为 `provider_failure_json()` 形状）
    void mark_failed(std::int64_t batch_id, const nlohmann::json& failure);

    /// 该批次暂存行数（成功输出 / 真机取证用）
    [[nodiscard]] std::int64_t count_staging_rows(std::int64_t batch_id) const;

private:
    StagingStore() = default;

    sqlite3* db_ = nullptr;
};

}  // namespace dztrader::dp::gm

#endif  // DZTRADER_DP_GM_STAGING_STORE_H_
