#ifndef DZTRADER_WEBUI_STRATEGY_FILES_H_
#define DZTRADER_WEBUI_STRATEGY_FILES_H_

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace dztrader::webui {

/// 策略只读文件单次读取上限：1 MiB（契约 rest §2.14）。
inline constexpr std::size_t kStrategyFileReadLimit = 1024 * 1024;

/// 策略日志默认尾部预览字节数：约 256 KiB，按行对齐（契约 rest §2.14）。
inline constexpr std::size_t kStrategyLogTailLimit = 256 * 1024;

/// 工作区单次分段 / 尾部读取上限（契约 rest §2.14：1..1048576）。
inline constexpr std::size_t kStrategyFileSegmentLimit = 1024 * 1024;

/// 策略单文件上传 v1 上限：4 MiB（契约 rest §2.14 / ADR 0099，issue #1315）。
inline constexpr std::size_t kStrategyUploadLimit = 4 * 1024 * 1024;

/// 策略文件传输线程池配置（issue #1315；main.cpp 由 `webui.json` 的 strategy_files 段构造）。
struct StrategyTransferConfig {
    std::size_t max_concurrent_transfers = 2;
    std::chrono::milliseconds transfer_timeout{std::chrono::seconds(120)};
};

/// 传输任务提交结果（issue #1315）。
enum class StrategyTransferSubmitStatus { Ok, TooManyTransfers };

/// 策略文件传输线程池（issue #1315 / ADR 0099 决策 8）：独立计时线程 + worker 线程；
/// - `submit_transfer` 受 `max_concurrent_transfers` 限制：入队即占槽（排队中也算并发），
///   已满立刻返回 `TooManyTransfers` 且任务不执行；complete / on_timeout 时释放槽位；
/// - `submit_background` 不受传输并发限制，同样受 `transfer_timeout` 约束；
/// - work 在 worker 线程执行（异常吞掉，仍走 complete）；正常返回后调用 complete（worker
///   线程），恰一次；超时由计时线程调用 on_timeout，之后 work 返回不再调用 complete；
/// - `worker_count` 默认 `max(4, max_concurrent_transfers + 2)`；`transfer_timeout <= 0`
///   视为不超时（测试用）。
class StrategyTransferPool {
public:
    using WorkFn = std::function<void()>;
    using CompleteFn = std::function<void()>;

    explicit StrategyTransferPool(StrategyTransferConfig config);
    ~StrategyTransferPool();
    StrategyTransferPool(const StrategyTransferPool&) = delete;
    StrategyTransferPool& operator=(const StrategyTransferPool&) = delete;

    StrategyTransferSubmitStatus submit_transfer(WorkFn work,
                                                 CompleteFn complete,
                                                 CompleteFn on_timeout);
    StrategyTransferSubmitStatus submit_background(WorkFn work,
                                                   CompleteFn complete,
                                                   CompleteFn on_timeout);
    std::size_t active_transfers() const;
    std::size_t worker_count() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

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

/// 解析十进制非负整数（全 ASCII 数字；空 / 溢出 / 其他字符返回 false）。
bool parse_strategy_uint64_decimal(std::string_view text, std::uint64_t& out);

/// 工作区根（契约 rest §2.14）：`work_dir` 非空用它，否则 `exe` 父目录；
/// 返回规范化后的绝对路径（均为空时返回空）。
std::filesystem::path strategy_workspace_root(const nlohmann::json& config);

/// 校验工作区根相对路径（空串 = 根；`/` 分隔）：拒绝绝对路径、盘符（`X:` 形）、UNC、
/// `\`、NUL、空段（前导 / 尾随 / 连续 `/`）、`.` / `..` 段、控制字符（<0x20 / 0x7f）
/// 与 >4096 字节；合法返回原规范化相对串。
std::optional<std::string> validate_strategy_relative_path(std::string_view raw_path);

/// 工作区重命名新名单段校验（`POST .../files/rename` 的 `name`，契约 rest §2.14 /
/// ADR 0099 #1380）：非空、不含 `/` 或 `\`、不得 `.` / `..`，遵守每段语法（控制字符、
/// `< > : " | ? *`、尾随 `.` / 空格、Windows 保留设备名）；合法返回 true。
bool is_valid_strategy_workspace_rename_name(std::string_view name);

/// 逐段检查 root 下相对路径每一成分（含目标自身）是否符号链接 / 重解析点。
bool strategy_relative_path_has_symlink_component(const std::filesystem::path& root_norm,
                                                  const std::string& rel_path);

/// 逐段检查 raw_path（相对时从 base 起，绝对时从根起）的各成分是否符号链接 /
/// 重解析点（含目标自身）。
bool strategy_path_has_symlink_component(const std::filesystem::path& base,
                                         const std::string& raw_path);

/// 系统数据目录清单（`configs_dir` 与 `home_dir` 下的 configs / db / shm / logs /
/// cache / flow）。
std::vector<std::filesystem::path> strategy_system_data_dirs(
    const std::filesystem::path& configs_dir, const std::filesystem::path& home_dir);

/// 规范化路径是否落在系统数据目录内（含目录自身）。
bool is_strategy_system_data_path(const std::filesystem::path& normalized_path,
                                  const std::filesystem::path& configs_dir,
                                  const std::filesystem::path& home_dir);

/// 检查登记文件字段（entry_source / config / readme）逐段符号链接（不跟随）。
bool strategy_registered_file_has_symlink_component(const nlohmann::json& config,
                                                    StrategyFileKind kind);

/// 工作区根相对路径解析状态。
enum class StrategyWorkspacePathStatus { Ok, InvalidPath, Forbidden, NotFound };

/// 工作区路径解析结果：`Ok` 时 `normalized` 为根内规范化绝对路径，`relative` 为校验后的
/// 根相对路径（根为 ""）。
struct StrategyWorkspacePathResult {
    StrategyWorkspacePathStatus status = StrategyWorkspacePathStatus::InvalidPath;
    std::filesystem::path normalized;
    std::filesystem::path root_norm;
    std::string relative;
    bool exists = false;
    bool is_directory = false;
    bool is_regular = false;
};

/// 解析工作区根相对路径：校验（400 invalid_path）→ 符号链接（403）→ containment（403）→
/// 系统数据目录 / 系统配置（403）→ 存在性（404）。
StrategyWorkspacePathResult resolve_strategy_workspace_path(
    const nlohmann::json& config,
    const std::string& raw_path,
    const std::filesystem::path& configs_dir,
    const std::filesystem::path& home_dir);

/// 解析工作区写目标（create / upload / rename 的目标，issue #1315）：在校验链（400 invalid_path →
/// 符号链接 / containment / 系统数据目录 / 系统配置 403）基础上允许目标不存在，但父目录必须
/// 存在且为目录（否则 404）；目标已存在时填充 `exists` / `is_directory` / `is_regular`；
/// 目标为符号链接（含父成分）→ Forbidden；root 自身（raw_path 空）→ Ok + exists=true +
/// is_directory=true + relative=""。
StrategyWorkspacePathResult resolve_strategy_workspace_write_path(
    const nlohmann::json& config,
    const std::string& raw_path,
    const std::filesystem::path& configs_dir,
    const std::filesystem::path& home_dir);

/// 审计 / 备份路径标识（issue #1316）：根内 = 根相对 POSIX 路径；根外登记 =
/// `kind:<entry_source|config|readme>`；`logs_dir` 内 = `logs:<相对名>`；其余兜底文件名。
/// 空路径返回空串。
std::string strategy_audit_path_label(const nlohmann::json& config,
                                      const std::filesystem::path& normalized_path,
                                      const std::filesystem::path& configs_dir);

/// 备份 `original_path`（根相对路径或 `kind:` / `logs:` 标识）→ 恢复目标解析（issue #1316）：
/// `kind:*` / `logs:*` 解析已登记路径（`kind:` 仅接受 entry_source / config / readme；
/// `logs:` 名额须为合法日志名，目标位于 `logs_dir` 内且父目录存在）；其余按工作区写目标
/// 走 `resolve_strategy_workspace_write_path`（`InvalidPath` / `Forbidden` / `NotFound`）。
/// 空 label / 未知 `kind:` 标识 / 非法 `logs:` 名 → `InvalidPath`；未登记 → `NotFound`；
/// 符号链接成分 / 越界 → `Forbidden`。`Ok` 时填充 `normalized` / `root_norm` / `relative` /
/// `exists` / `is_directory` / `is_regular`。
StrategyWorkspacePathResult resolve_strategy_backup_target_path(
    const nlohmann::json& config,
    const std::string& label,
    const std::filesystem::path& configs_dir,
    const std::filesystem::path& home_dir);

/// 原始字节上传原子写结果（issue #1315）。
struct StrategyFileUploadWriteResult {
    bool ok = false;
    bool exists_conflict = false;  ///< replace_existing=false 且目标已存在
    std::string etag;              ///< 成功后文本文件的 etag（probe 同源）；二进制为空
};

/// 原始字节上传原子写（issue #1315）：
/// - 同目录唯一临时文件（pid + 递增序号 + 随机，O_CREAT|O_EXCL 循环重试）+ 写满 + rename
///   原子替换；失败清理临时文件、旧文件保持原样；
/// - replace_existing=true：目标存在则保留既有 POSIX 权限位（含可执行位）；目标不存在则新建；
/// - replace_existing=false：目标已存在 → exists_conflict=true（不改目标、清理临时文件）；
/// - 成功后 probe 目标：文本文件返回与 GET 同源的 etag，二进制为空。
/// 不修改 `dztrader::io::save_text_atomic`（文本保存继续走 write_strategy_text_atomic）。
StrategyFileUploadWriteResult write_strategy_upload_atomic(const std::filesystem::path& target_path,
                                                           std::string_view bytes,
                                                           bool replace_existing);

/// SHA-256 十六进制小写（issue #1315；worker 线程内上传日志 `sha256=...` 用）。
std::string strategy_sha256_hex(std::string_view bytes);

/// 应用层写目标占用表（issue #1315；不依赖 OS 锁）：`try_acquire` 对一组规范化路径
/// （`platform::normalize_strategy_path(...).generic_string()`，忽略空路径、去重）原子占位，
/// 任一已占用则全部不占并返回 false；`release` 释放同一组。
class StrategyWritePathLocks {
public:
    bool try_acquire(const std::vector<std::filesystem::path>& paths);
    void release(const std::vector<std::filesystem::path>& paths);

private:
    std::mutex mutex_;
    std::set<std::string> held_;
};

/// 文件文本嗅探（纯函数）：已知二进制扩展 → binary；前 8KiB 含 NUL 或非法 UTF-8 → binary；
/// 首行 shebang（`#!`）→ text；已知文本扩展 / 未知扩展名合法文本 → text；空文件（非已知
/// 二进制扩展）→ text。
bool is_strategy_text_file(std::string_view filename, std::string_view prefix);

/// 行尾类型。
enum class StrategyLineEnding { Lf, Crlf, Mixed };

/// 行尾检测（纯函数）：同时出现 `\r\n` 与单独 `\n` → mixed；仅 `\r\n` → crlf；
/// 否则 lf（空 / 无换行 → lf）。
StrategyLineEnding detect_strategy_line_ending(std::string_view content);

/// 行尾类型的 JSON 文本（"lf" / "crlf" / "mixed"）。
std::string_view strategy_line_ending_name(StrategyLineEnding ending);

/// UTF-8 边界对齐（纯函数）：起点落在多字节字符中间（续字节）时前移到下一字符起始；
/// 终点向下对齐到字符起始，不拆字符。
std::size_t align_strategy_utf8_start(std::string_view content, std::size_t offset);
std::size_t align_strategy_utf8_end(std::string_view content, std::size_t offset);

/// 字节区间（日志尾部 / 分段）。
struct StrategyByteRange {
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
};

/// 日志尾部行对齐（纯函数）：`suffix` 为文件从 `raw_start = file_size > tail_bytes ?
/// file_size - tail_bytes : 0` 起的字节；`raw_start > 0` 时在 `suffix` 中找第一个 `\n`
/// 并取其后为起点，找不到则退回 `raw_start`；起点落在 UTF-8 续字节时前移到下一字符
/// 起始；返回实际 `offset` 与 `length`。
StrategyByteRange align_strategy_log_tail_range(std::uint64_t file_size,
                                                std::size_t tail_bytes,
                                                std::string_view suffix);

/// 单段 Range 请求：`offset` 起 `length` 字节。
struct StrategyRangeRequest {
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
};

/// 解析 `Range` 头（纯函数）：仅支持单段 `bytes=start-end` 与 `bytes=start-`（end 省略
/// = 到文件尾）；多段、非 `bytes=`、非数字、end<start、start>=size、空文件任何 Range
/// 均返回 nullopt（416 `range_not_satisfiable`）。end 超出文件尾时夹到 size-1。
std::optional<StrategyRangeRequest> parse_strategy_range_header(std::string_view header,
                                                                std::uint64_t file_size);

/// 下载响应 `filename*=UTF-8''` 用的 percent-encode：保留 `A-Za-z0-9-._~`，
/// 其它字节按大写 `%XX` 编码（空格 `%20`、非 ASCII 逐字节）。
std::string percent_encode_strategy_filename(std::string_view filename);

/// 普通文件探测结果（工作区列目录 / stat / content 共用打开 + fstat 实现）。
struct StrategyFileProbe {
    bool ok = false;
    std::uint64_t size = 0;
    std::int64_t mtime_sec = 0;
    std::int64_t mtime_nsec = 0;
    bool is_text = false;
    /// 文本文件：≤1 MiB 全文或按 UTF-8 边界对齐的前 1 MiB 前缀（etag 派生用）。
    std::string text_prefix;
};

/// 由 probe 结果派生文本文件 etag（`derive_strategy_file_etag(probe.size, probe.mtime_sec,
/// probe.mtime_nsec, probe.text_prefix)`）：GET stat / content 与保存请求基线同源。
std::string strategy_file_etag_from_probe(const StrategyFileProbe& probe);

/// 打开普通文件并返回元数据 + 文本嗅探结果；`with_text_prefix` 为 true 且文本时读取
/// ≤1 MiB 前缀（>1 MiB 时按 UTF-8 边界向下对齐）。非普通文件 / 不可读时 `ok == false`。
StrategyFileProbe probe_strategy_regular_file(const std::filesystem::path& normalized_path,
                                              bool with_text_prefix);

/// 文件分段读取结果（按 UTF-8 字符边界对齐）。
struct StrategyFileSegmentRead {
    bool ok = false;
    std::uint64_t file_size = 0;
    std::int64_t mtime_sec = 0;
    std::int64_t mtime_nsec = 0;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
    std::string content;
};

/// 读取普通文件 `[offset, offset + limit)` 区间：起点落在续字节时前移到下一字符起始；
/// 终点不拆字符（向下对齐）；`offset >= file_size` 时返回 `offset == file_size` 空内容。
StrategyFileSegmentRead read_strategy_file_segment(const std::filesystem::path& normalized_path,
                                                   std::uint64_t offset,
                                                   std::size_t limit);

/// 文件尾部读取结果（按行对齐 + UTF-8 起点对齐）。
struct StrategyFileTailRead {
    bool ok = false;
    std::uint64_t file_size = 0;
    std::int64_t mtime_sec = 0;
    std::int64_t mtime_nsec = 0;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
    std::string content;
};

/// 读取普通文件尾部最多 `tail_bytes` 字节（按行对齐；起点续字节前移到字符起始）。
StrategyFileTailRead read_strategy_file_tail(const std::filesystem::path& normalized_path,
                                             std::size_t tail_bytes);

/// 文件最后修改时间（与 `/api/logs/files` 同口径 ISO 8601 UTC）；失败返回空串。
std::string format_strategy_file_mtime(const std::filesystem::path& normalized_path);

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_STRATEGY_FILES_H_
