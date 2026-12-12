/**
 * @file provider_error.h
 * @brief 提供商错误码分流：GM `status()` → 契约批次失败分类 / 重试策略 / CLI 退出码（#819）
 *
 * ## 为什么必须分流（#819 AC / 契约 rest §2.12.3「失败批次的错误分类」）
 *
 * 「无此数据包权限」是**能力缺失**（重试无意义、直接降级），「超出业务授权范围」是**参数
 * 问题**（收窄日期/范围后重试有用）。混为一谈会把可修的参数问题误报成权限故障，或让用户对
 * 无权限的请求反复重试。契约把两者的机器码固定为 `no_data_permission` / `scope_exceeded`；
 * 词表本身在 `libs/marketstore/import_batch_state.h`（写端 #819/#820 与读端 #821 共用一份）。
 *
 * 另外 `1026`（更新令牌错误）与 `3001`（流控）/`1023`（过于频繁）/`1022`（超时）是**偶发可
 * 重试**：`docs/components/dzdp_gm.md` §3.1 实测上百次调用里 1026 出现 2 次、重试均成功，
 * 不能当鉴权失败降级。
 *
 * ## 退出码表（**取值**的唯一真相源是
 * `libs/marketstore/include/dztrader/marketstore/import_cli_exit_codes.h`； 本文件的 `kExit*`
 * 是别名。usage 文本与组件文档同步引用）
 *
 * | 码 | 含义 |
 * |----|------|
 * | 0  | 成功（批次 ready；0 行也是合法的「该范围无数据」） |
 * | 1  | 未分类内部错误 |
 * | 2  | 用法错误 |
 * | 3  | `DZTRADER_HOME` 未设置 / 不是绝对路径 / 不是目录 |
 * | 4  | 提供商配置缺失或不可用（token 空 / 端点非法 / 禁用 / 文件损坏） |
 * | 5  | 鉴权失败（`invalid_credentials`，GM 1000） |
 * | 6  | 账号无此数据包权限（`no_data_permission`，GM 2001）——不重试 |
 * | 7  | 查询范围超出账号授权（`scope_exceeded`，GM 2002）——收窄范围后可重试 |
 * | 8  | 提供商暂时性失败重试耗尽（`rate_limited`：GM 1023/1026/3001） |
 * | 9  | 其它提供商错误（`provider_unreachable` / `provider_error`） |
 * | 10 | 本地看门狗超时（批次停在 fetching，可重试或丢弃） |
 * | 11 | 本地暂存 / 数据库错误（`internal_error`） |
 * | 12 | 批次不存在（`batch_not_found`，#820） |
 * | 13 | 批次状态非法（`invalid_batch_state`，#820） |
 * | 14 | 批次正在处理中（`batch_busy`：fetching / committing，#820） |
 * | 15 | 预览过期（`preview_stale`：库版本与预览令牌不符，需重新预览，#820） |
 * | 16 | 行情库不可用（`store_unavailable`：not_found / schema_mismatch / open_failed / busy，
 *      含提交写锁等锁超时，#820） |
 * | 17 | 提交事务明确回滚（`commit_rolled_back`：合约表一行未改、暂存保留，#820） |
 * | 18 | 提交结果未确认（`commit_unconfirmed`：批次留在 committing，由 gc 收敛，#820） |
 * | 19 | 取消结果未确认（`discard_failed`：暂存是否清干净未知，#820） |
 *
 * 12–19 是 #820 补 commit / discard / gc 时按契约 rest §2.12.4 / §2.12.5 的错误分类拆出的
 * 码：#821 的 REST 端点据此把子进程退出码映射回 400 / 404 / 409 / 500 / 503 / 504，
 * 不需要再解析 stderr 文本。0–11 的原有含义与取值不变。
 */
#ifndef DZTRADER_DP_GM_PROVIDER_ERROR_H_
#define DZTRADER_DP_GM_PROVIDER_ERROR_H_

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include <dztrader/marketstore/import_batch_state.h>
#include <dztrader/marketstore/import_cli_exit_codes.h>

namespace dztrader::dp::gm {

// ---- CLI 退出码：**取值**的唯一真相源是 `libs/marketstore/import_cli_exit_codes.h` ----
//
// #821 的 REST 端点与 dzdp_* 子进程共享同一张码表（dzweb 据此把退出码映射成 HTTP 状态码 /
// 机器码），两侧各写一份字面量必然在改一处时静默错位。这里只保留 CLI 侧既有 `kExit*` 名称
// 作为别名，调用点与 usage 文本一字不变；新增 / 改值只改 libs 那份。
inline constexpr int kExitOk = marketstore::kImportExitOk;
inline constexpr int kExitInternal = marketstore::kImportExitInternal;
inline constexpr int kExitUsage = marketstore::kImportExitUsage;
inline constexpr int kExitHome = marketstore::kImportExitHome;
inline constexpr int kExitConfig = marketstore::kImportExitConfig;
inline constexpr int kExitInvalidCredentials = marketstore::kImportExitInvalidCredentials;
inline constexpr int kExitNoDataPermission = marketstore::kImportExitNoDataPermission;
inline constexpr int kExitScopeExceeded = marketstore::kImportExitScopeExceeded;
inline constexpr int kExitProviderTransient = marketstore::kImportExitProviderTransient;
inline constexpr int kExitProviderError = marketstore::kImportExitProviderError;
inline constexpr int kExitTimeout = marketstore::kImportExitTimeout;
inline constexpr int kExitStaging = marketstore::kImportExitStaging;
// #820 commit / discard / gc（契约 rest §2.12.4 / §2.12.5 的错误分类）
inline constexpr int kExitBatchNotFound = marketstore::kImportExitBatchNotFound;
inline constexpr int kExitInvalidBatchState = marketstore::kImportExitInvalidBatchState;
inline constexpr int kExitBatchBusy = marketstore::kImportExitBatchBusy;
inline constexpr int kExitPreviewStale = marketstore::kImportExitPreviewStale;
inline constexpr int kExitStoreUnavailable = marketstore::kImportExitStoreUnavailable;
inline constexpr int kExitCommitRolledBack = marketstore::kImportExitCommitRolledBack;
inline constexpr int kExitCommitUnconfirmed = marketstore::kImportExitCommitUnconfirmed;
inline constexpr int kExitDiscardUnconfirmed = marketstore::kImportExitDiscardUnconfirmed;

/// 一次提供商失败。
struct ProviderFailure {
    marketstore::ImportBatchFailure failure_class = marketstore::ImportBatchFailure::ProviderError;
    int status = 0;          ///< GM `status()` 数值；本地失败（暂存 / 超时）= 0
    std::string message;     ///< 提供商错误文本（未经脱敏；调用方落盘前必须脱敏 token）
    bool retryable = false;  ///< 同一命令稍后重试是否有意义（面向用户提示用）
};

/// 是否值得**进程内**重试的状态码：偶发 / 流控类。
///
/// 注意 `2002`（超出业务授权）**不在**此列：它是参数问题，进程内重试同一请求不会变好
/// （契约「可重试：收窄范围」指用户换范围重发），因此直接归 `scope_exceeded`。
[[nodiscard]] bool provider_status_is_retryable(int status) noexcept;

/// GM `status()` 数值 + 错误文本 → 失败分类。
[[nodiscard]] ProviderFailure classify_provider_status(int status, std::string_view message);

/// 失败 → 批次 `failure_json`（含契约机器码；`message` 由调用方脱敏后写入）
[[nodiscard]] nlohmann::json provider_failure_json(const ProviderFailure& failure);

/// 失败分类 → CLI 退出码
[[nodiscard]] int provider_failure_exit_code(
    marketstore::ImportBatchFailure failure_class) noexcept;

/// 进程内重试参数：最多 4 次尝试，退避 1 s / 3 s / 6 s（只对 {@link provider_status_is_retryable}
/// 生效）。
///
/// 退避跨度取到 ~10 s 是因为 1026（令牌刷新）实测会连续失败数秒后自愈：2026-12-13 真机
/// 一次 trading_day 取数里 3 次尝试（t=0/1/3 s）全 1026，随后几分钟内的调用全部正常。
/// 1026 的失败是**立即返回**的，加长退避不会拖慢挂死场景（那种由本地看门狗兜底）。
inline constexpr int kProviderMaxAttempts = 4;
inline constexpr std::array<int, 3> kProviderRetryDelayMs = {1000, 3000, 6000};

}  // namespace dztrader::dp::gm

#endif  // DZTRADER_DP_GM_PROVIDER_ERROR_H_
