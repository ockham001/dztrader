/**
 * @file import_cli_exit_codes.h
 * @brief 数据提供商工具（`dzdp_*`）退出码的**唯一取值源**（《帧契约：rest》§2.12.4 / §2.12.5）
 *
 * ## 为什么在存储层（`libs/marketstore`）
 *
 * 退出码是 dzweb（REST 端点）与数据提供商工具子进程之间的**进程间契约**：`dzweb` 据此把
 * 子进程结论映射成 HTTP 状态码与机器码（#821），`dzdp_gm` 据此返回文档化结论（#819/#820）。
 * 两侧各写一份字面量，改一处就会在另一侧静默错位——把 HTTP 502 当成「结果未确认」或反过来
 * 把未确认说成成功，都是这个特性最危险的错误。因此取值只在这里定义一次；CLI 侧的
 * `apps/dp/gm/provider_error.h` 用别名引用（那边的 `kExit*` 名称保持调用点不变）。
 *
 * 12–19 是 #820 补 commit / discard / gc 时按契约 §2.12.4 / §2.12.5 的错误分类拆出的码：
 * `dzweb` 的 REST 端点据此把子进程退出码映射回 400 / 404 / 409 / 500 / 503 / 504，不需要
 * 解析 stderr 文本。0–11 是 #819 取数命令的既有含义与取值，不变。
 *
 * 取值与契约的对应关系（`dzweb` 侧映射的输入）：
 *
 * | 码 | 含义 | REST 映射（#821） |
 * |----|------|-------------------|
 * | 0  | 成功（含 committed / discarded 的幂等回放） | 200 |
 * | 1  | 未分类内部错误 | 未确认（504 / 500） |
 * | 2  | 用法错误 | 未确认（504） |
 * | 3  | `DZTRADER_HOME` 未设置 / 非法 | 未确认（504） |
 * | 4  | 提供商配置缺失或不可用 | 取数侧 `invalid_credentials` 分类 |
 * | 5  | 鉴权失败（`invalid_credentials`） | 取数侧 `invalid_credentials` 分类 |
 * | 6  | 账号无此数据包权限（`no_data_permission`） | 取数侧同分类（不重试） |
 * | 7  | 查询范围超出授权（`scope_exceeded`） | 取数侧同分类（收窄可重试） |
 * | 8  | 提供商暂时性失败重试耗尽（`rate_limited`） | 取数侧同分类 |
 * | 9  | 其它提供商错误 | 取数侧 `provider_error` 分类 |
 * | 10 | 本地看门狗超时（批次停在 fetching） | 取数侧 `provider_unreachable` 分类 |
 * | 11 | 暂存 / 内部错误 | 503 `staging_unavailable`（commit / discard） |
 * | 12 | 批次不存在 | 404 `batch_not_found` |
 * | 13 | 批次状态非法 | 400 `invalid_batch_state` |
 * | 14 | 批次正在处理中 | 409 `batch_busy` |
 * | 15 | 预览过期 | 409 `preview_stale` |
 * | 16 | 行情库不可用（含写锁等锁超时） | 503 `store_unavailable` |
 * | 17 | 提交事务明确回滚（合约表一行未改） | 500 `commit_rolled_back` |
 * | 18 | 提交结果未确认 | 504 `commit_unconfirmed` |
 * | 19 | 取消结果未确认 | 500 `discard_failed` |
 */
#ifndef DZTRADER_MARKETSTORE_IMPORT_CLI_EXIT_CODES_H_
#define DZTRADER_MARKETSTORE_IMPORT_CLI_EXIT_CODES_H_

namespace dztrader::marketstore {

/// 成功 / 幂等回放（`committed` 重复提交、`discarded` 重复取消）。
inline constexpr int kImportExitOk = 0;
/// 未分类内部错误。
inline constexpr int kImportExitInternal = 1;
/// 用法错误。
inline constexpr int kImportExitUsage = 2;
/// `DZTRADER_HOME` 未设置 / 非绝对路径 / 不是目录。
inline constexpr int kImportExitHome = 3;
/// 提供商配置缺失或不可用。
inline constexpr int kImportExitConfig = 4;
/// 鉴权失败（`invalid_credentials`）。
inline constexpr int kImportExitInvalidCredentials = 5;
/// 账号无此数据包权限（`no_data_permission`，不重试）。
inline constexpr int kImportExitNoDataPermission = 6;
/// 查询范围超出账号授权（`scope_exceeded`，收窄范围后可重试）。
inline constexpr int kImportExitScopeExceeded = 7;
/// 提供商暂时性失败重试耗尽（`rate_limited`）。
inline constexpr int kImportExitProviderTransient = 8;
/// 其它提供商错误（`provider_unreachable` / `provider_error`）。
inline constexpr int kImportExitProviderError = 9;
/// 本地看门狗超时（批次停在 `fetching`，可重试或丢弃）。
inline constexpr int kImportExitTimeout = 10;
/// 本地暂存 / 数据库错误（`internal_error`）。
inline constexpr int kImportExitStaging = 11;
/// 批次不存在（`batch_not_found`）。
inline constexpr int kImportExitBatchNotFound = 12;
/// 批次状态非法（`invalid_batch_state`）。
inline constexpr int kImportExitInvalidBatchState = 13;
/// 批次正在处理中（`batch_busy`：`fetching` / `committing`）。
inline constexpr int kImportExitBatchBusy = 14;
/// 预览过期（`preview_stale`：库版本与预览令牌不符，需重新预览）。
inline constexpr int kImportExitPreviewStale = 15;
/// 行情库不可用（`store_unavailable`：not_found / schema_mismatch / open_failed / busy，
/// 含提交写锁等锁超时）。
inline constexpr int kImportExitStoreUnavailable = 16;
/// 提交事务明确回滚（`commit_rolled_back`：合约表一行未改、暂存保留）。
inline constexpr int kImportExitCommitRolledBack = 17;
/// 提交结果未确认（`commit_unconfirmed`：批次留在 `committing`，由 gc 收敛）。
inline constexpr int kImportExitCommitUnconfirmed = 18;
/// 取消结果未确认（`discard_failed`：暂存是否清干净未知）。
inline constexpr int kImportExitDiscardUnconfirmed = 19;

}  // namespace dztrader::marketstore

#endif  // DZTRADER_MARKETSTORE_IMPORT_CLI_EXIT_CODES_H_
