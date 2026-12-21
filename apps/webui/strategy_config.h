#ifndef DZTRADER_WEBUI_STRATEGY_CONFIG_H_
#define DZTRADER_WEBUI_STRATEGY_CONFIG_H_

#include <filesystem>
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

/// 原子写结果（契约 rest §2.14）。
struct StrategyAtomicWriteResult {
    bool ok = false;   ///< 共享原语落盘成功且写后读回 Ok
    std::string etag;  ///< 成功时为落盘内容的新 etag（与 GET 读取派生结果一致）
};

/// 原子覆盖写策略配置文件（复用 `dztrader::io::save_text_atomic`，ADR 0077）：
/// - 共享原语用同目录临时文件 + 三步流状态检查 + rename，**不做 fsync**、不创建父目录、
///   不备份损坏文件；失败清理临时文件且不破坏原文件，异常折算为 `ok == false`；
/// - 成功后读回 `read_strategy_file(..., Config)`，返回与 GET 读取同口径派生的新 etag
///   （fstat mtime/size + 内容），后续读取必须得到同一 etag。
StrategyAtomicWriteResult write_strategy_config_atomic(const std::filesystem::path& normalized_path,
                                                       std::string_view content);

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_STRATEGY_CONFIG_H_
