/**
 * @file import_batch_state.h
 * @brief 导入批次状态机与失败分类的**机器码词表**（《帧契约：rest》§2.12）
 *
 * 归属：staging 数据模型的取值域。表结构在 `import_staging_schema.h`；本文件只固定
 * `status` 与 `failure.code` 的字符串取值——写端（`dzdp_gm`，#819/#820）与读端
 * （`dzweb` 的导入端点，#821）必须引用同一份常量：这些字符串是 REST 响应里的机器码，
 * 两处各写一份字面量就会在「改名」时静默分裂（`batch.status` 对不上前端分支）。
 *
 * 契约侧定义：
 * - 状态机：`fetching` → `ready` → `committing` → `committed`；终态 `discarded` /
 *   `abandoned` / `failed`；
 * - fetch 侧失败分类：`invalid_credentials` / `provider_unreachable` / `no_data_permission` /
 *   `scope_exceeded` / `rate_limited` / `provider_error` / `internal_error`；
 * - commit 侧失败分类：`commit_rolled_back` / `commit_unconfirmed`。
 *
 * 取值域由写端校验，DB 不设 `CHECK`（与 `instrument_import.h` 的模式 token 同口径）。
 */
#ifndef DZTRADER_MARKETSTORE_IMPORT_BATCH_STATE_H_
#define DZTRADER_MARKETSTORE_IMPORT_BATCH_STATE_H_

#include <array>
#include <cstdint>
#include <string_view>

namespace dztrader::marketstore {

/// 批次状态：取数中（批次头已创建、取数子进程在跑）
inline constexpr std::string_view kImportBatchStatusFetching = "fetching";
/// 批次状态：就绪（暂存行已落盘，可预览 / 提交）
inline constexpr std::string_view kImportBatchStatusReady = "ready";
/// 批次状态：提交中
inline constexpr std::string_view kImportBatchStatusCommitting = "committing";
/// 批次状态：已提交（终态）
inline constexpr std::string_view kImportBatchStatusCommitted = "committed";
/// 批次状态：已放弃（用户取消，终态）
inline constexpr std::string_view kImportBatchStatusDiscarded = "discarded";
/// 批次状态：已淘汰（gc 回收长期未推进的批次，终态）
inline constexpr std::string_view kImportBatchStatusAbandoned = "abandoned";
/// 批次状态：失败（终态；`failure_json` 给出分类）
inline constexpr std::string_view kImportBatchStatusFailed = "failed";

/// 一次导入失败的分类（契约 rest §2.12.3 / §2.12.4 的 `batch.failure.code`）
enum class ImportBatchFailure : std::uint8_t {
    InvalidCredentials,   ///< `invalid_credentials`：令牌无效 / 未配置（fetch）
    ProviderUnreachable,  ///< `provider_unreachable`：终端地址连不通（fetch）
    NoDataPermission,     ///< `no_data_permission`：账号无此数据包权限（fetch，不重试）
    ScopeExceeded,        ///< `scope_exceeded`：日期超出账号授权范围（fetch，收窄范围后可重试）
    RateLimited,          ///< `rate_limited`：提供商流控（fetch，重试需退避）
    ProviderError,        ///< `provider_error`：其余提供商侧失败（fetch）
    InternalError,        ///< `internal_error`：本地异常（fetch）
    CommitRolledBack,     ///< `commit_rolled_back`：提交事务明确回滚（commit）
    CommitUnconfirmed,    ///< `commit_unconfirmed`：提交结果未确认（commit）
};

/// 失败分类机器码（REST `batch.failure.code` 的原文）
[[nodiscard]] inline const char* import_batch_failure_token(ImportBatchFailure failure) noexcept {
    switch (failure) {
        case ImportBatchFailure::InvalidCredentials:
            return "invalid_credentials";
        case ImportBatchFailure::ProviderUnreachable:
            return "provider_unreachable";
        case ImportBatchFailure::NoDataPermission:
            return "no_data_permission";
        case ImportBatchFailure::ScopeExceeded:
            return "scope_exceeded";
        case ImportBatchFailure::RateLimited:
            return "rate_limited";
        case ImportBatchFailure::ProviderError:
            return "provider_error";
        case ImportBatchFailure::InternalError:
            return "internal_error";
        case ImportBatchFailure::CommitRolledBack:
            return "commit_rolled_back";
        case ImportBatchFailure::CommitUnconfirmed:
            return "commit_unconfirmed";
    }
    return "internal_error";
}

/// `batch.status` 取值域（写端校验 / 读端分支用同一份清单）
inline constexpr std::array<std::string_view, 7> kImportBatchStatuses = {
    kImportBatchStatusFetching,  kImportBatchStatusReady,     kImportBatchStatusCommitting,
    kImportBatchStatusCommitted, kImportBatchStatusDiscarded, kImportBatchStatusAbandoned,
    kImportBatchStatusFailed};

/// 创建批次请求的 `scope.kind` 词表（契约 rest §2.12.2：必须显式二选一，不得共有默认参数）。
///
/// CLI 的 `fetch --scope` 解析 / 批次 `request_json` 与 dzweb 的 REST 校验共用这一份；
/// 两侧各写字符串字面量会在改名时静默分裂（#821 收敛）。
inline constexpr std::string_view kImportScopeLatest = "latest";
inline constexpr std::string_view kImportScopeTradingDay = "trading_day";

/// 创建批次请求的 `product_classes` 元素词表（契约 rest §2.12.2 / instrument §6）。
///
/// 这是**请求品类**（提供商目录的可选集），不含 `etf` / `cb` / `repo` 这类行级细分：
/// 行级 `product_class` 由提供商映射层按行判定（#855），两者不是同一个维度。
inline constexpr std::string_view kImportProductClassFutures = "futures";
inline constexpr std::string_view kImportProductClassOption = "option";
inline constexpr std::string_view kImportProductClassEquity = "equity";
inline constexpr std::string_view kImportProductClassFund = "fund";
inline constexpr std::string_view kImportProductClassBond = "bond";

/// 是否合法批次状态 token
[[nodiscard]] inline bool is_import_batch_status(std::string_view status) noexcept {
    for (const std::string_view known : kImportBatchStatuses) {
        if (known == status) {
            return true;
        }
    }
    return false;
}

}  // namespace dztrader::marketstore

#endif  // DZTRADER_MARKETSTORE_IMPORT_BATCH_STATE_H_
