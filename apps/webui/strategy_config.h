#ifndef DZTRADER_WEBUI_STRATEGY_CONFIG_H_
#define DZTRADER_WEBUI_STRATEGY_CONFIG_H_

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace dztrader::webui {

/// 新配置内容校验状态（契约 rest §2.14「配置保存」）。
enum class StrategyConfigValidateStatus {
    Ok,                 ///< 大小、格式与语法校验均通过
    TooLarge,           ///< 内容超过 1 MiB（`kStrategyFileReadLimit`）
    UnsupportedFormat,  ///< 扩展名不受支持（含 `.xml` 与未知 / 无扩展名）
    InvalidSyntax,      ///< 内容不符合扩展名对应格式的语法
};

/// 新配置内容校验结果（契约 rest §2.14）。
struct StrategyConfigValidateResult {
    StrategyConfigValidateStatus status = StrategyConfigValidateStatus::Ok;
    /// 语法错误位置（1 起始）；解析器能定位时填充。
    std::optional<int> line;
    std::optional<int> column;
    /// 可读错误原因（英文小写开头、无句号）；仅拒绝时非空。
    std::string error;
};

/// 按登记配置路径扩展名校验新配置内容（纯函数，不访问磁盘）：
/// - 大小优先：`content.size() > kStrategyFileReadLimit` → `TooLarge`（先于格式 / 语法）；
/// - 扩展名（小写）决定格式：`.json` / `.toml` / `.ini` / `.yaml` / `.yml` 做语法校验，
///   `.txt` 仅校验严格 UTF-8 与非二进制（拒绝 NUL 与除 `\t` `\n` `\r` `\f` 外的 C0
///   控制字节），`.xml` 与未知 / 无扩展名 → `UnsupportedFormat`；
/// - 语法失败 → `InvalidSyntax`，`error` 为可读原因，能定位时附 1 起始 `line` / `column`；
/// - 空内容：TXT / INI / TOML / YAML 合法，JSON 按语法错误拒绝。
StrategyConfigValidateResult validate_strategy_config_content(
    const std::filesystem::path& config_path, std::string_view content);

/// 可编辑条件判定（契约 rest §2.14「配置保存」，纯函数）：
/// - `restart_pending == true` → `"restart_pending"`（优先于其余状态）；
/// - 仅当 `(enabled == false && state == "Stopped")` 或
///   `(state == "Crashed" && restart_pending == false)` 允许 → `nullopt`；
/// - 其余（`Starting` / `Running` / `Stopping`、`enabled=true && Stopped` 等）→
///   `"strategy_running"`。
std::optional<std::string> strategy_config_edit_block_code(bool enabled,
                                                           const std::string& state,
                                                           bool restart_pending);

/// 共享配置保存核心结果状态（契约 rest §2.14「配置保存」；`PUT .../config` 与工作区
/// 配置目标共用同一实现，issue #1314）。
enum class StrategyConfigSaveStatus {
    Ok,       ///< 已落盘且返回新 etag
    Blocked,  ///< 可编辑条件不满足（`block_code` 为 `restart_pending` / `strategy_running`）
    ConfirmRequired,    ///< 需强确认但未确认（409 `confirmation_required`；issue #1315）
    EtagMismatch,       ///< 乐观并发 etag 与当前配置不一致
    ExistingTooLarge,   ///< 既有配置超过 1 MiB（413 `config_too_large`）
    Missing,            ///< 既有配置不存在或不可读（404 `file_not_found`）
    TooLarge,           ///< 新内容超过 1 MiB（413 `config_too_large`）
    UnsupportedFormat,  ///< 配置扩展名不受支持（400 `unsupported_config_format`）
    InvalidSyntax,      ///< 配置语法 / 编码校验失败（400 `invalid_config_syntax`）
    WriteFailed,        ///< 原子写或写后读回失败（500 `config write failed`，无 code）
};

/// 共享配置保存核心结果（契约 rest §2.14）。
struct StrategyConfigSaveResult {
    StrategyConfigSaveStatus status = StrategyConfigSaveStatus::Ok;
    /// `Blocked` 时的拒绝码：`"restart_pending"`（优先）或 `"strategy_running"`。
    std::string block_code;
    /// 语法错误位置（1 起始）；解析器能定位时填充。
    std::optional<int> line;
    std::optional<int> column;
    /// 可读错误原因（英文小写开头、无句号）；`TooLarge` / `UnsupportedFormat` /
    /// `InvalidSyntax` 时非空。
    std::string error;
    /// `Ok` 时为落盘内容的新 etag（与 GET 读取派生结果一致）。
    std::string etag;
};

/// 配置保存钩子（issue #1316，供控制器接入版本快照与审计）：
/// - `before_write`：校验通过后、原子写前调用（旧文件仍在）；仅 `existing.status == Ok`
///   时调用（既有配置 Missing / TooLarge 时不调用）；
/// - `on_result`：所有返回分支（含失败）调用恰一次；
/// - 两个钩子内部抛异常均被吞掉并记 ERROR 日志，不改变保存结果。
struct StrategyConfigSaveHooks {
    std::function<void()> before_write;
    std::function<void(const StrategyConfigSaveResult&)> on_result;
};

/// 配置保存共享顺序（`save_registered_config_content` 与 `save_registered_config_bytes`
/// 共用同一实现，issue #1315）：
/// 1. `read_strategy_file(path, Config)`：既有配置 >1 MiB → `ExistingTooLarge`；
/// 2. 状态门禁 `strategy_config_edit_block_code(enabled, state, restart_pending)`：有拒绝码 →
///    `Blocked`（`restart_pending` 优先于 `strategy_running`，先于确认 / etag / 内容校验）；
/// 3. `require_confirm && !confirmed` → `ConfirmRequired`（先于 etag / 内容校验）；
/// 4. （仅内容入口）`expected_etag != existing.etag` → `EtagMismatch`；
/// 5. `validate_strategy_config_content(path, content)`：`TooLarge` / `UnsupportedFormat` /
///    `InvalidSyntax`（带 1 起始 `line` / `column` 与 `error`）；
/// 6. 原子写 `write_strategy_text_atomic`：失败 → `WriteFailed`；成功 → `Ok` + 新 `etag`。
/// 拒绝分支均不触碰磁盘；两入口在既有配置读取上的差异见各自说明。
///
/// 保存登记配置内容（`PUT .../config` 与工作区配置目标共用唯一实现，issue #1314）：
/// 既有配置不存在 / 不可读 → `Missing`（先于状态门禁）；随后按上述共享顺序（含 etag）。
StrategyConfigSaveResult save_registered_config_content(
    const std::filesystem::path& normalized_path,
    std::string_view content,
    const std::string& expected_etag,
    bool enabled,
    const std::string& state,
    bool restart_pending,
    bool require_confirm = false,
    bool confirmed = false,
    StrategyConfigSaveHooks hooks = {});

/// 上传配置目标专用保存（无 etag；目标可不存在；`PUT .../config` 不调用，issue #1315）：
/// 既有配置 Ok / Missing 都继续（可新建配置目标）；随后按上述共享顺序（跳过第 4 步 etag）。
StrategyConfigSaveResult save_registered_config_bytes(const std::filesystem::path& normalized_path,
                                                      std::string_view content,
                                                      bool enabled,
                                                      const std::string& state,
                                                      bool restart_pending,
                                                      bool require_confirm = false,
                                                      bool confirmed = false,
                                                      StrategyConfigSaveHooks hooks = {});

/// 原子写结果（契约 rest §2.14）。
struct StrategyAtomicWriteResult {
    bool ok = false;   ///< 共享原语落盘成功且写后读回 Ok
    std::string etag;  ///< 成功时为落盘内容的新 etag（与 GET 读取派生结果一致）
};

/// 原子覆盖写策略文本文件（配置保存与工作区非配置保存共用，issue #1314；复用
/// `dztrader::io::save_text_atomic`，ADR 0077）：
/// - 共享原语用同目录临时文件 + 三步流状态检查 + rename，**不做 fsync**、不创建父目录、
///   不备份损坏文件；失败清理临时文件且不破坏原文件，异常折算为 `ok == false`；
/// - 成功后读回 `read_strategy_file(..., Config)`，返回与 GET 读取同口径派生的新 etag
///   （fstat mtime/size + 内容），后续读取必须得到同一 etag。
StrategyAtomicWriteResult write_strategy_text_atomic(const std::filesystem::path& normalized_path,
                                                     std::string_view content);

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_STRATEGY_CONFIG_H_
