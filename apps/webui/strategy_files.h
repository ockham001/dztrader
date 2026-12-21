#ifndef DZTRADER_WEBUI_STRATEGY_FILES_H_
#define DZTRADER_WEBUI_STRATEGY_FILES_H_

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dztrader::webui {

/// 策略只读文件单次读取上限：1 MiB（契约 rest §2.14）。
inline constexpr std::size_t kStrategyFileReadLimit = 1024 * 1024;

/// 读取 JSON 对象字符串字段；缺失 / null / 非字符串返回空串（文件读取与控制器共用单一实现）。
std::string strategy_json_string(const nlohmann::json& obj, const char* key);

/// `GET /api/strategies/{id}/file?kind=...` 的文件类别。
enum class StrategyFileKind { EntrySource, Config, Readme };

/// 解析 `kind` 参数（entry_source / config / readme）；缺失或非三值之一返回 nullopt。
std::optional<StrategyFileKind> parse_strategy_file_kind(const std::string& kind);

/// 登记路径解析结果状态（未登记判定先于禁止判定）。
enum class StrategyPathStatus { Ok, NotRegistered, Forbidden };

/// 登记路径解析结果：`status == Ok` 时 `path` 为规范化后的目标路径。
struct StrategyPathResult {
    StrategyPathStatus status = StrategyPathStatus::NotRegistered;
    std::filesystem::path path;
};

/// 解析并校验 `kind` 对应的登记路径（契约 rest §2.14；供 #1008 读取与 #1009 保存复用）：
/// - `entry_source` = `exe`；`config` = `config_path`；`readme` = `readme_path`；
/// - `config_path` / `readme_path` 相对路径按 `work_dir` 解析（缺 `work_dir` 用 `exe` 父目录）；
/// - 字段缺失 / null / 空串 → `NotRegistered`；
/// - 边界判定（原始串 `..` 成分、规范化后系统配置目录内 / 系统配置文件、`config` / `readme`
///   等于入口文件）统一委托 `platform::validate_strategy_path_field`（唯一真相源）→ `Forbidden`；
///   `entry_source` 允许读 `exe` 自身，但 `exe` 落在系统配置目录仍 `Forbidden`。
StrategyPathResult resolve_strategy_file_path(const nlohmann::json& config,
                                              StrategyFileKind kind,
                                              const std::filesystem::path& configs_dir);

/// 解析并校验登记 `logs_dir`（相对路径按 `work_dir` / `exe` 父目录解析）：
/// 缺失 / null / 空串 → `NotRegistered`；边界判定（`..` 成分 / 系统配置目录 / 入口文件）
/// 统一委托 `platform::validate_strategy_path_field`（唯一真相源）→ `Forbidden`。
StrategyPathResult resolve_strategy_logs_dir_path(const nlohmann::json& config,
                                                  const std::filesystem::path& configs_dir);

/// 日志文件名单文件名校验（契约 rest §2.14）：非空、不含 `/` `\` 或 NUL、不是 `.` / `..`、
/// 以 `.log` 结尾。
bool is_valid_strategy_log_name(const std::string& name);

/// 日志目标是否仍位于 `logs_dir` 内（薄封装：调用 platform 的 `normalize_strategy_path` +
/// `path_within`；规范化后等于目录本身或越出返回 false，含符号链接逃逸判定）。
bool strategy_log_target_within_dir(const std::filesystem::path& target,
                                    const std::filesystem::path& logs_dir);

/// 打开并读取普通文件的结果状态。
enum class StrategyFileReadStatus { Ok, NotFound, TooLarge };

/// 安全读取结果（契约 rest §2.14）。
struct StrategyFileReadResult {
    StrategyFileReadStatus status = StrategyFileReadStatus::NotFound;
    std::string content;
    bool truncated = false;
    std::string etag;
};

/// 安全打开并读取普通文件（供 #1008 读取与 #1009 保存前读取复用）：
/// - 使用 `open` + `fstat`（Windows `_wopen` + `_fstat64`）：目标不存在 / 不可读 /
///   非普通文件 / 打开前后 dev/ino 不一致（目标被替换）→ `NotFound`；
/// - 只从已校验句柄读取，最多探测 `kStrategyFileReadLimit + 1` 字节；
/// - `kind == Config` 超限 → `TooLarge`（不截断）；其余 kind 超限 → 截断为前 1 MiB 且
///   `truncated = true`；
/// - `kind == Config` 成功时填充 `etag`（由 mtime + size + 内容派生；同文件稳定，
///   内容 / 大小变化则变）。
StrategyFileReadResult read_strategy_file(const std::filesystem::path& normalized_path,
                                          StrategyFileKind kind);

/// 由文件大小、mtime 与内容派生 etag（供 #1009 写盘后计算新 etag）。
std::string derive_strategy_file_etag(std::uint64_t size,
                                      std::int64_t mtime_sec,
                                      std::int64_t mtime_nsec,
                                      std::string_view content);

/// `logs_dir` 下 `*.log` 普通文件条目。
struct StrategyLogEntry {
    std::string name;
    std::uintmax_t size = 0;
    std::string mtime;  ///< 与 `/api/logs/files` 同口径（`LogService::format_file_time`）
};

/// 列出 `logs_dir` 直接子项中的 `*.log` 普通文件（`symlink_status` 排除符号链接），
/// 按 `name` 升序；目录不存在 / 不可读时返回空列表。
std::vector<StrategyLogEntry> list_strategy_logs(const std::filesystem::path& normalized_logs_dir);

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_STRATEGY_FILES_H_
