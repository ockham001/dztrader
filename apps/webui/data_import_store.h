#ifndef DZTRADER_WEBUI_DATA_IMPORT_STORE_H_
#define DZTRADER_WEBUI_DATA_IMPORT_STORE_H_

/**
 * @file data_import_store.h
 * @brief dzweb 侧的导入批次头读写（`platform.db`；《帧契约：rest》§2.12）——#821
 *
 * ## 分工：为什么 dzweb 有自己的一套批次头读写
 *
 * ADR 0082 决策 3 把两个库的写入权分开：`market.db` 只由数据提供商工具子进程写，
 * `platform.db` 的**批次头与批次状态由 dzweb 写**、暂存行由子进程写。因此「创建批次」
 * 必须是 dzweb 的动作——它要先落批次头（`status=fetching`）再 spawn 取数子进程，且
 * 子进程启动失败时批次行必须已经存在可供追溯（契约 §2.12.2 的 `provider_spawn_failed`）。
 * CLI 侧另有一份 `StagingStore`（`apps/dp/gm/`）：那是「纯命令行闭环」需要的能力
 * （#819 的 fetch、#820 的 commit / discard / gc 不经过 Web 也能跑）。两侧共享的是**表声明**
 * （`libs/marketstore/import_staging_schema.h`）与**状态/失败词表**
 * （`libs/marketstore/import_batch_state.h`），本类只做 REST 层需要的子集：
 * 建批次 / 读批次（单个与列表）/ 标记失败 / 读暂存行。
 *
 * ## 连接语义
 *
 * 每次操作独立打开 `platform.db`（只写打开，`SQLITE_OPEN_READWRITE`——**不建库**：
 * dzweb 启动时 `init_database` 已建好；库缺失属「暂存不可用」而不是「新建一个」）。
 * 打开后跑一次 `marketstore::find_import_staging_schema_mismatch()`，暂存表形态与声明
 * 不一致 → `schema_mismatch`（契约 §2.12.2 的 503 reason 词表），不静默继续。
 * 写档 `busy_timeout` = 15000 ms（与 #820 的 CLI 写档一致，ADR 0073 决策 2）。
 *
 * ## 降级纪律
 *
 * 所有失败都带回 {@link ImportStoreStatus}（→ 契约 §2.12.2 / §2.12.3 的 503 `reason`），
 * **不以空结果冒充成功**：库打不开 / 表漂移 / 等锁超时各有分类；只有「行不存在」是正常的
 * `Ok` + `nullopt`（端点据此回 404 `batch_not_found`）。
 */
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include <dztrader/marketstore/import_staging_schema.h>
#include <dztrader/marketstore/instrument_import.h>

namespace dztrader::webui {

/// dzweb 写 `platform.db` 的等锁档（15 s 写者档；ADR 0073 决策 2）。repo 内另有
/// `apps/dp/gm/batch_options.h` / `apps/webui/data_browser_delete.h` 的同值常量（各自写者档），
/// 本票不把它们跨端收敛（语义分属不同写者，收敛收益低）。
inline constexpr int kImportStoreBusyTimeoutMs = 15000;

/// 导入批次头行：语义定义在存储层（`marketstore::ImportBatchRow`，与表声明同源，#821 收敛），
/// 本层只保留既有类型名。
using ImportBatchRow = marketstore::ImportBatchRow;

/// `platform.db` 不可用分类 → 契约 §2.12.2 / §2.12.3 的 503 `reason` 词表。
enum class ImportStoreStatus : std::uint8_t {
    Ok,              ///< 操作成功
    NotFound,        ///< `not_found`：库文件不存在（不建库）
    SchemaMismatch,  ///< `schema_mismatch`：暂存表形态与 `libs/marketstore` 声明不一致
    OpenFailed,      ///< `open_failed`：打开 / SQL 执行失败
    Busy,            ///< `busy`：等锁超时（`SQLITE_BUSY` / `SQLITE_LOCKED`）
};

/// `ImportStoreStatus` → 契约的 503 `reason` 码；`Ok` 返回 `nullptr`。
[[nodiscard]] const char* import_store_reason(ImportStoreStatus status) noexcept;

/// 建批次的结果：`status` 为 `Ok` 时 `batch_id` 有效。
struct ImportCreateBatchOutcome {
    ImportStoreStatus status = ImportStoreStatus::OpenFailed;
    std::int64_t batch_id = 0;
    std::string created_at;  ///< 批次创建时间（UTC ISO8601；202 响应回传，省一次回读）
    std::string error;       ///< 失败时的诊断文本（不含凭据；只进日志，不进响应体）
};

/// 读单个批次的结果：`status == Ok` 时 `batch` 为 `nullopt` 表示行不存在（不是降级）。
struct ImportLoadBatchOutcome {
    ImportStoreStatus status = ImportStoreStatus::OpenFailed;
    std::optional<ImportBatchRow> batch;
    std::string error;
};

/// 读批次列表的结果：按 `batch_id` 倒序（契约 §2.12.3）。
struct ImportListBatchesOutcome {
    ImportStoreStatus status = ImportStoreStatus::OpenFailed;
    std::vector<ImportBatchRow> batches;
    std::string error;
};

/// 标记批次失败的结果：`changed == false` = 条件未命中（不是失败的取数进程写的，
/// 或者批次状态已被子进程推进——不是异常，由调用方按当前状态决定后续）。
struct ImportMarkFailedOutcome {
    ImportStoreStatus status = ImportStoreStatus::OpenFailed;
    bool changed = false;
    std::string error;
};

/// 写映射期跳过统计的结果：`changed == false` = 批次行不存在（不是异常，读详情回 404）。
struct ImportRecordSkippedOutcome {
    ImportStoreStatus status = ImportStoreStatus::OpenFailed;
    bool changed = false;
    std::string error;
};

/// 读暂存行的结果（`Ok` + 空 `rows` 是合法结果：「该范围无数据」）。
struct ImportStagingRowsOutcome {
    ImportStoreStatus status = ImportStoreStatus::OpenFailed;
    std::vector<marketstore::InstrumentRecord> rows;
    std::string error;
};

/// `platform.db` 导入批次头 / 暂存行的 REST 层读写（每次操作独立连接；见文件头）。
class DataImportStore {
public:
    /// @param platform_db_path 库路径提供者（空串 = 不可用 → `NotFound`）
    /// @param busy_timeout_ms 等锁上限（默认 15 s 写档；单测注入小值覆盖 busy 分支）
    explicit DataImportStore(std::function<std::string()> platform_db_path,
                             int busy_timeout_ms = kImportStoreBusyTimeoutMs);

    /// 创建批次头（`status = fetching`，`created_at = updated_at = now`；`batch_id` 自增）。
    ///
    /// @param provider 提供商 id（`gm`）
    /// @param mode_token 导入模式机器码（`fill_gaps` / `overwrite`）
    /// @param request 创建请求的回显形状（契约 §2.12.2：`{product_classes,exchanges,scope}`）
    /// @param created_by 批次属主（创建时的 JWT 主体原样落库；#838）。空串 = 库列写 NULL，
    ///                  这类批次对 REST 不可见、不可操作（契约 §2.12「批次属主与可见性」）
    [[nodiscard]] ImportCreateBatchOutcome create_batch(std::string_view provider,
                                                        std::string_view mode_token,
                                                        const nlohmann::json& request,
                                                        std::string_view created_by) const;

    /// 读一个批次头；不存在 = `Ok` + `nullopt`。
    [[nodiscard]] ImportLoadBatchOutcome load_batch(std::int64_t batch_id) const;

    /// 最近批次（`batch_id` 倒序；`limit` 已由调用方夹到 1..100）。
    ///
    /// 只返回 `created_by == owner` 的批次（契约 §2.12.3：不泄露他人批次的存在与 ID）。
    /// @param owner 当前用户（空串 = 没有属主上下文 → 空结果；**不**匹配 SQL NULL，
    ///              NULL 是 CLI / 遗留批次，对任何 REST 用户都不可见）
    [[nodiscard]] ImportListBatchesOutcome list_batches(int limit, std::string_view owner) const;

    /// 把批次置 `failed` 并写失败分类；**条件**更新（只命中 `status = fetching`，
    /// 避免覆盖子进程已经写好的终态 / 分类）。
    ///
    /// @param failure 契约 §2.12.3 的 `batch.failure` 形状（JSON 落 `failure_json` 列）
    [[nodiscard]] ImportMarkFailedOutcome mark_failed(std::int64_t batch_id,
                                                      const nlohmann::json& failure) const;

    /// 记录映射期跳过统计（#857）：取数成功路径解析子进程 stdout 后写入批次头。
    ///
    /// CLI 已在 `mark_ready` 时写过同一份事实；dzweb 再覆盖写一次，使「服务端解析导入工具
    /// 输出 → 落库」这条链路独立成立（CLI 版本较老、批次由手工命令行创建时也收敛到同一列）。
    ///
    /// @param skipped_json 跳过统计的库列文本（`instrument_import_skipped_text()` 形状）；
    ///                     空串 = 无跳过 → 列写 NULL（REST 投影据此省略 `batch.skipped`）
    [[nodiscard]] ImportRecordSkippedOutcome record_skipped(std::int64_t batch_id,
                                                            std::string_view skipped_json) const;

    /// 提交**结果未确认**：条件更新 `WHERE status = committing`，只写 `failure_json` +
    /// `updated_at`（状态不变，仍是 `committing`）。
    ///
    /// dzweb 在子进程超时 / 无退出码 / 退出码不可判（CLI 没来得及写失败分类）时用它补记
    /// `failure.code=commit_unconfirmed`：契约 §2.12.4 要求这种情况下「下一次读取批次详情或
    /// 执行 gc 时核对结果」，而 dzweb 的读详情核对只在能看到该失败码时触发（§2.12.3
    /// `batch.failure`「结果未确认时也会有值」）。
    ///
    /// @return `changed == false` = 状态已不是 `committing`（CLI 已自行收敛），不是异常
    [[nodiscard]] ImportMarkFailedOutcome mark_unconfirmed(std::int64_t batch_id,
                                                           const nlohmann::json& failure) const;

    /// 读一个批次的全部暂存行（列映射由 `marketstore::load_import_staging_rows()` 单源提供）。
    [[nodiscard]] ImportStagingRowsOutcome load_staging_rows(std::int64_t batch_id) const;

private:
    std::function<std::string()> platform_db_path_;
    int busy_timeout_ms_ = kImportStoreBusyTimeoutMs;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_DATA_IMPORT_STORE_H_
