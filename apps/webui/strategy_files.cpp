#include "strategy_files.h"

#include "log_service.h"

#include <dztrader/platform/strategy_register.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <sys/types.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace dztrader::webui {
namespace {

/// 有效工作目录：登记 work_dir；缺失时回退 exe 父目录（契约 rest §2.14，兼容旧配置）。
std::filesystem::path effective_work_dir(const nlohmann::json& config) {
    const std::string work_dir = strategy_json_string(config, "work_dir");
    if (!work_dir.empty()) {
        return std::filesystem::path(work_dir);
    }
    const std::string exe = strategy_json_string(config, "exe");
    if (!exe.empty()) {
        return std::filesystem::path(exe).parent_path();
    }
    return {};
}

/// 相对路径按有效工作目录解析（绝对路径原样返回）。
std::filesystem::path resolve_against_work_dir(const nlohmann::json& config,
                                               const std::string& raw) {
    const std::filesystem::path raw_path(raw);
    if (raw_path.is_absolute()) {
        return raw_path;
    }
    const auto work_dir = effective_work_dir(config);
    if (work_dir.empty()) {
        return raw_path;
    }
    return work_dir / raw_path;
}

/// 解析登记文件字段并完成边界校验（`..` / 系统配置 / 入口文件统一委托 platform）。
StrategyPathResult resolve_file_field(const nlohmann::json& config,
                                      const char* field,
                                      bool is_entry,
                                      const std::filesystem::path& configs_dir) {
    const std::string raw = strategy_json_string(config, field);
    if (raw.empty()) {
        return {StrategyPathStatus::NotRegistered, {}};
    }
    // entry_source 读 exe 自身：不传 exe_path（避免“指向入口文件”判定），但仍校验系统配置。
    const std::filesystem::path effective_dir =
        is_entry ? std::filesystem::path() : effective_work_dir(config);
    const std::filesystem::path exe_path =
        is_entry ? std::filesystem::path()
                 : std::filesystem::path(strategy_json_string(config, "exe"));
    if (platform::validate_strategy_path_field(field, raw, effective_dir, exe_path, configs_dir)
            .has_value()) {
        return {StrategyPathStatus::Forbidden, {}};
    }
    const std::filesystem::path resolved =
        is_entry ? std::filesystem::path(raw) : resolve_against_work_dir(config, raw);
    const auto normalized = platform::normalize_strategy_path(resolved);
    if (normalized.empty()) {
        return {StrategyPathStatus::NotRegistered, {}};
    }
    return {StrategyPathStatus::Ok, normalized};
}

/// FNV-1a 64 位内容哈希（etag 派生用）。
std::uint64_t fnv1a_64(std::string_view content, std::uint64_t seed = 14695981039346656037ULL) {
    std::uint64_t hash = seed;
    for (const unsigned char c : content) {
        hash ^= static_cast<std::uint64_t>(c);
        hash *= 1099511628211ULL;
    }
    return hash;
}

/// UTF-8 续字节（10xxxxxx）。
bool is_utf8_continuation(unsigned char byte) { return (byte & 0xC0U) == 0x80U; }

/// Windows 重解析点（junction / symlink 等）判定；非 Windows 恒 false。
bool is_reparse_point(const std::filesystem::path& path) {
#if defined(_WIN32)
    const DWORD attributes = ::GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    (void)path;
    return false;
#endif
}

/// 打开并读取普通文件的共用实现（`open` + `fstat`，Windows `_wopen` + `_fstat64`）：
/// - POSIX 先 `stat` 确认普通文件（避免对 FIFO 阻塞），打开后校验 `fstat` 的
///   dev/ino 与打开前一致（目标不被替换）；Windows 直接 `_wopen` + `_fstat64`。
/// - 生命周期结束时关闭句柄；仅经已校验句柄读取。
class OpenedRegularFile {
public:
    OpenedRegularFile() = default;
    ~OpenedRegularFile() { close_fd(); }

    OpenedRegularFile(const OpenedRegularFile&) = delete;
    OpenedRegularFile& operator=(const OpenedRegularFile&) = delete;

    OpenedRegularFile(OpenedRegularFile&& other) noexcept
        : fd_(other.fd_),
          size_(other.size_),
          mtime_sec_(other.mtime_sec_),
          mtime_nsec_(other.mtime_nsec_) {
        other.fd_ = -1;
    }

    OpenedRegularFile& operator=(OpenedRegularFile&& other) noexcept {
        if (this != &other) {
            close_fd();
            fd_ = other.fd_;
            size_ = other.size_;
            mtime_sec_ = other.mtime_sec_;
            mtime_nsec_ = other.mtime_nsec_;
            other.fd_ = -1;
        }
        return *this;
    }

    static OpenedRegularFile open_regular(const std::filesystem::path& normalized_path) {
        OpenedRegularFile file;
        if (normalized_path.empty()) {
            return file;
        }
#if defined(_WIN32)
        const int fd = ::_wopen(normalized_path.c_str(), _O_RDONLY | _O_BINARY);
        if (fd < 0) {
            return file;
        }
        struct _stat64 file_stat{};
        if (::_fstat64(fd, &file_stat) != 0 || (file_stat.st_mode & _S_IFMT) != _S_IFREG) {
            ::_close(fd);
            return file;
        }
        file.fd_ = fd;
        file.size_ = file_stat.st_size > 0 ? static_cast<std::uint64_t>(file_stat.st_size) : 0;
        file.mtime_sec_ = static_cast<std::int64_t>(file_stat.st_mtime);
        file.mtime_nsec_ = 0;
#else
        struct stat pre_stat{};
        if (::stat(normalized_path.c_str(), &pre_stat) != 0) {
            return file;
        }
        // 先确认普通文件，避免对 FIFO 等特殊文件执行 open 阻塞；O_NONBLOCK 再兜底替换竞态。
        if (!S_ISREG(pre_stat.st_mode)) {
            return file;
        }
        const int fd = ::open(normalized_path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) {
            return file;
        }
        struct stat file_stat{};
        if (::fstat(fd, &file_stat) != 0 || !S_ISREG(file_stat.st_mode) ||
            file_stat.st_dev != pre_stat.st_dev || file_stat.st_ino != pre_stat.st_ino) {
            ::close(fd);
            return file;
        }
        file.fd_ = fd;
        file.size_ = file_stat.st_size > 0 ? static_cast<std::uint64_t>(file_stat.st_size) : 0;
        file.mtime_sec_ = static_cast<std::int64_t>(file_stat.st_mtim.tv_sec);
        file.mtime_nsec_ = static_cast<std::int64_t>(file_stat.st_mtim.tv_nsec);
#endif
        return file;
    }

    bool is_open() const { return fd_ >= 0; }
    std::uint64_t size() const { return size_; }
    std::int64_t mtime_sec() const { return mtime_sec_; }
    std::int64_t mtime_nsec() const { return mtime_nsec_; }

    /// 从 offset 起最多读取 want 字节（不超过 fstat size）；IO 错误返回 false，
    /// 提前到达 EOF 不算失败。
    bool read_at(std::uint64_t offset, std::size_t want, std::string& out) const {
        out.clear();
        if (fd_ < 0 || want == 0 || offset >= size_) {
            return true;
        }
        const std::uint64_t remaining = size_ - offset;
        const std::size_t to_read =
            static_cast<std::size_t>((std::min)(static_cast<std::uint64_t>(want), remaining));
        out.reserve(to_read);
#if defined(_WIN32)
        if (::_lseeki64(fd_, static_cast<__int64>(offset), SEEK_SET) < 0) {
            return false;
        }
#else
        if (::lseek(fd_, static_cast<off_t>(offset), SEEK_SET) < 0) {
            return false;
        }
#endif
        char buffer[64 * 1024];
        while (out.size() < to_read) {
            const std::size_t left = to_read - out.size();
            const std::size_t chunk = (std::min)(sizeof(buffer), left);
#if defined(_WIN32)
            const int n = ::_read(fd_, buffer, static_cast<unsigned int>(chunk));
#else
            const ssize_t n = ::read(fd_, buffer, chunk);
#endif
            if (n < 0) {
#if !defined(_WIN32)
                if (errno == EINTR) {
                    continue;
                }
#endif
                return false;
            }
            if (n == 0) {
                break;
            }
            out.append(buffer, static_cast<std::size_t>(n));
        }
        return true;
    }

private:
    void close_fd() {
        if (fd_ >= 0) {
#if defined(_WIN32)
            ::_close(fd_);
#else
            ::close(fd_);
#endif
            fd_ = -1;
        }
    }

    int fd_ = -1;
    std::uint64_t size_ = 0;
    std::int64_t mtime_sec_ = 0;
    std::int64_t mtime_nsec_ = 0;
};

/// 小写 ASCII 串（扩展名匹配用）。
std::string lowercase_ascii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        out.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
    }
    return out;
}

/// 文件名末尾扩展名（小写，含前导 `.`；无扩展名 / 仅点开头返回空）。
std::string file_extension_lower(std::string_view filename) {
    const std::size_t dot = filename.rfind('.');
    if (dot == std::string_view::npos || dot == 0) {
        return {};
    }
    return lowercase_ascii(filename.substr(dot));
}

template <std::size_t N>
bool extension_in(std::string_view ext, const std::string_view (&list)[N]) {
    for (const std::string_view item : list) {
        if (item == ext) {
            return true;
        }
    }
    return false;
}

constexpr std::string_view kTextExtensions[] = {
    ".txt", ".md",    ".markdown", ".py",  ".c",     ".cc",    ".cpp",       ".cxx",
    ".h",   ".hh",    ".hpp",      ".hxx", ".json",  ".yaml",  ".yml",       ".toml",
    ".ini", ".cfg",   ".conf",     ".sh",  ".bash",  ".zsh",   ".log",       ".rs",
    ".go",  ".js",    ".ts",       ".css", ".html",  ".htm",   ".xml",       ".sql",
    ".csv", ".mjs",   ".cjs",      ".jsx", ".tsx",   ".java",  ".kt",        ".rb",
    ".php", ".lua",   ".pl",       ".cs",  ".swift", ".scala", ".ps1",       ".bat",
    ".cmd", ".cmake", ".mk",       ".rst", ".tex",   ".env",   ".gitignore",
};

constexpr std::string_view kBinaryExtensions[] = {
    ".exe", ".dll",    ".so",      ".dylib", ".o",    ".obj",   ".a",   ".lib",  ".bin",  ".dat",
    ".db",  ".sqlite", ".sqlite3", ".png",   ".jpg",  ".jpeg",  ".gif", ".bmp",  ".webp", ".ico",
    ".pdf", ".zip",    ".gz",      ".tar",   ".bz2",  ".xz",    ".7z",  ".rar",  ".mp3",  ".mp4",
    ".wav", ".avi",    ".mov",     ".pyc",   ".pyd",  ".class", ".jar", ".wasm", ".woff", ".woff2",
    ".ttf", ".otf",    ".eot",     ".mpg",   ".mpeg", ".webm",  ".flv", ".ogg",  ".flac", ".aac",
    ".m4a", ".pptx",   ".docx",    ".xlsx",  ".pkl",  ".npy",   ".npz", ".db3",
};

/// 严格 UTF-8 校验（前缀截断处宽容不完整尾字节，但其余可用字节必须是合法续字节）；
/// 拒绝 overlong、代理区与 >U+10FFFF。
bool is_valid_utf8_prefix(std::string_view bytes) {
    std::size_t i = 0;
    const std::size_t n = bytes.size();
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(bytes[i]);
        if (c < 0x80U) {
            ++i;
            continue;
        }
        std::size_t extra = 0;
        unsigned int value = 0;
        unsigned int min_value = 0;
        if ((c & 0xE0U) == 0xC0U) {
            if (c < 0xC2U) {
                return false;  // overlong 2 字节序列
            }
            extra = 1;
            value = c & 0x1FU;
            min_value = 0x80U;
        } else if ((c & 0xF0U) == 0xE0U) {
            extra = 2;
            value = c & 0x0FU;
            min_value = 0x800U;
        } else if ((c & 0xF8U) == 0xF0U) {
            if (c > 0xF4U) {
                return false;  // 超出 U+10FFFF
            }
            extra = 3;
            value = c & 0x07U;
            min_value = 0x10000U;
        } else {
            return false;
        }
        if (i + extra >= n) {
            for (std::size_t j = i + 1; j < n; ++j) {
                if (!is_utf8_continuation(static_cast<unsigned char>(bytes[j]))) {
                    return false;
                }
            }
            return true;
        }
        for (std::size_t k = 1; k <= extra; ++k) {
            const unsigned char b = static_cast<unsigned char>(bytes[i + k]);
            if (!is_utf8_continuation(b)) {
                return false;
            }
            value = (value << 6U) | (b & 0x3FU);
        }
        if (value < min_value || value > 0x10FFFFU || (value >= 0xD800U && value <= 0xDFFFU)) {
            return false;
        }
        i += extra + 1;
    }
    return true;
}

bool is_ascii_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

/// 解析十进制非负整数的内部实现（供 Range 与控制器查询参数共用）。
bool parse_decimal_digits(std::string_view text, std::uint64_t& out) {
    if (text.empty()) {
        return false;
    }
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    std::uint64_t value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc() || parsed.ptr != text.data() + text.size()) {
        return false;
    }
    out = value;
    return true;
}

/// 系统数据目录判定（递归辅助）。
bool path_within_any_system_dir(const std::filesystem::path& normalized_path,
                                const std::filesystem::path& configs_dir,
                                const std::filesystem::path& home_dir) {
    if (normalized_path.empty()) {
        return false;
    }
    const auto dirs = strategy_system_data_dirs(configs_dir, home_dir);
    for (const auto& dir : dirs) {
        if (platform::path_within(normalized_path, dir)) {
            return true;
        }
    }
    return false;
}

}  // namespace

std::string strategy_json_string(const nlohmann::json& obj, const char* key) {
    const auto it = obj.find(key);
    return it != obj.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::optional<StrategyFileKind> parse_strategy_file_kind(const std::string& kind) {
    if (kind == "entry_source") {
        return StrategyFileKind::EntrySource;
    }
    if (kind == "config") {
        return StrategyFileKind::Config;
    }
    if (kind == "readme") {
        return StrategyFileKind::Readme;
    }
    return std::nullopt;
}

bool parse_strategy_uint64_decimal(std::string_view text, std::uint64_t& out) {
    return parse_decimal_digits(text, out);
}

bool strategy_log_target_within_dir(const std::filesystem::path& target,
                                    const std::filesystem::path& logs_dir) {
    if (target.empty() || logs_dir.empty()) {
        return false;
    }
    const auto target_norm = platform::normalize_strategy_path(target);
    const auto dir_norm = platform::normalize_strategy_path(logs_dir);
    if (target_norm.empty() || dir_norm.empty() || target_norm == dir_norm) {
        return false;
    }
    return platform::path_within(target_norm, dir_norm);
}

StrategyPathResult resolve_strategy_file_path(const nlohmann::json& config,
                                              StrategyFileKind kind,
                                              const std::filesystem::path& configs_dir) {
    switch (kind) {
        case StrategyFileKind::EntrySource:
            return resolve_file_field(config, "exe", /*is_entry=*/true, configs_dir);
        case StrategyFileKind::Config:
            return resolve_file_field(config, "config_path", /*is_entry=*/false, configs_dir);
        case StrategyFileKind::Readme:
            return resolve_file_field(config, "readme_path", /*is_entry=*/false, configs_dir);
    }
    return {StrategyPathStatus::NotRegistered, {}};
}

StrategyPathResult resolve_strategy_logs_dir_path(const nlohmann::json& config,
                                                  const std::filesystem::path& configs_dir) {
    const std::string raw = strategy_json_string(config, "logs_dir");
    if (raw.empty()) {
        return {StrategyPathStatus::NotRegistered, {}};
    }
    const auto work_dir = effective_work_dir(config);
    const std::filesystem::path exe_path(strategy_json_string(config, "exe"));
    if (platform::validate_strategy_path_field("logs_dir", raw, work_dir, exe_path, configs_dir)
            .has_value()) {
        return {StrategyPathStatus::Forbidden, {}};
    }
    const std::filesystem::path raw_path(raw);
    const std::filesystem::path resolved =
        raw_path.is_absolute() ? raw_path : (work_dir.empty() ? raw_path : work_dir / raw_path);
    const auto normalized = platform::normalize_strategy_path(resolved);
    if (normalized.empty()) {
        return {StrategyPathStatus::NotRegistered, {}};
    }
    return {StrategyPathStatus::Ok, normalized};
}

bool is_valid_strategy_log_name(const std::string& name) {
    if (name.empty() || name == "." || name == "..") {
        return false;
    }
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos ||
        name.find('\0') != std::string::npos) {
        return false;
    }
    return name.size() >= 4 && name.ends_with(".log");
}

std::string derive_strategy_file_etag(std::uint64_t size,
                                      std::int64_t mtime_sec,
                                      std::int64_t mtime_nsec,
                                      std::string_view content) {
    std::uint64_t hash = fnv1a_64(content);
    auto mix = [&hash](std::uint64_t value) {
        hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
    };
    mix(size);
    mix(static_cast<std::uint64_t>(mtime_sec));
    mix(static_cast<std::uint64_t>(mtime_nsec));
    return std::format("{:016x}", hash);
}

std::filesystem::path strategy_workspace_root(const nlohmann::json& config) {
    const std::string work_dir = strategy_json_string(config, "work_dir");
    std::filesystem::path raw;
    if (!work_dir.empty()) {
        raw = std::filesystem::path(work_dir);
    } else {
        const std::string exe = strategy_json_string(config, "exe");
        if (exe.empty()) {
            return {};
        }
        raw = std::filesystem::path(exe).parent_path();
        if (raw.empty()) {
            return {};
        }
    }
    return platform::normalize_strategy_path(raw);
}

std::optional<std::string> validate_strategy_relative_path(std::string_view raw_path) {
    if (raw_path.size() > 4096) {
        return std::nullopt;
    }
    if (raw_path.empty()) {
        return std::string();
    }
    if (raw_path.front() == '/') {
        return std::nullopt;  // 绝对路径（含 // UNC）
    }
    if (raw_path.find('\\') != std::string_view::npos) {
        return std::nullopt;
    }
    for (const char ch : raw_path) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c < 0x20U || c == 0x7FU) {
            return std::nullopt;
        }
    }
    std::size_t pos = 0;
    while (true) {
        const std::size_t slash = raw_path.find('/', pos);
        const std::size_t end = slash == std::string_view::npos ? raw_path.size() : slash;
        const std::string_view segment = raw_path.substr(pos, end - pos);
        if (segment.empty() || segment == "." || segment == "..") {
            return std::nullopt;
        }
        if (segment.size() >= 2 && is_ascii_alpha(segment[0]) && segment[1] == ':') {
            return std::nullopt;  // 盘符（X: 形）
        }
        if (slash == std::string_view::npos) {
            break;
        }
        pos = slash + 1;
        if (pos == raw_path.size()) {
            return std::nullopt;  // 尾随 `/`
        }
    }
    return std::string(raw_path);
}

bool strategy_path_has_symlink_component(const std::filesystem::path& base,
                                         const std::string& raw_path) {
    if (raw_path.empty()) {
        return false;
    }
    const std::filesystem::path raw(raw_path);
    std::filesystem::path current;
    if (raw.is_absolute()) {
        current = raw.root_path();
    } else {
        if (base.empty()) {
            return false;
        }
        current = base;
    }
    for (const auto& component : raw.relative_path()) {
        const std::string part = component.string();
        if (part.empty() || part == ".") {
            continue;
        }
        current /= component;
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(current, ec);
        if (ec) {
            break;
        }
        if (status.type() == std::filesystem::file_type::symlink || is_reparse_point(current)) {
            return true;
        }
        if (!std::filesystem::exists(status)) {
            break;
        }
    }
    return false;
}

bool strategy_relative_path_has_symlink_component(const std::filesystem::path& root_norm,
                                                  const std::string& rel_path) {
    if (root_norm.empty() || rel_path.empty()) {
        return false;
    }
    return strategy_path_has_symlink_component(root_norm, rel_path);
}

std::vector<std::filesystem::path> strategy_system_data_dirs(
    const std::filesystem::path& configs_dir, const std::filesystem::path& home_dir) {
    std::vector<std::filesystem::path> dirs;
    auto add = [&dirs](const std::filesystem::path& path) {
        if (!path.empty()) {
            dirs.push_back(path);
        }
    };
    add(configs_dir);
    if (!home_dir.empty()) {
        add(home_dir / "configs");
        add(home_dir / "db");
        add(home_dir / "shm");
        add(home_dir / "logs");
        add(home_dir / "cache");
        add(home_dir / "flow");
    }
    return dirs;
}

bool is_strategy_system_data_path(const std::filesystem::path& normalized_path,
                                  const std::filesystem::path& configs_dir,
                                  const std::filesystem::path& home_dir) {
    return path_within_any_system_dir(normalized_path, configs_dir, home_dir);
}

bool strategy_registered_file_has_symlink_component(const nlohmann::json& config,
                                                    StrategyFileKind kind) {
    const char* field = "exe";
    if (kind == StrategyFileKind::Config) {
        field = "config_path";
    } else if (kind == StrategyFileKind::Readme) {
        field = "readme_path";
    }
    const std::string raw = strategy_json_string(config, field);
    if (raw.empty()) {
        return false;
    }
    const std::filesystem::path raw_path(raw);
    const auto work_norm = platform::normalize_strategy_path(effective_work_dir(config));
    if (!raw_path.is_absolute()) {
        return !work_norm.empty() && strategy_path_has_symlink_component(work_norm, raw);
    }
    if (!work_norm.empty()) {
        const auto relative = raw_path.lexically_normal().lexically_relative(work_norm);
        const std::string relative_string = relative.generic_string();
        if (!relative_string.empty() && relative_string != "." && relative_string != ".." &&
            !relative_string.starts_with("../")) {
            return strategy_path_has_symlink_component(work_norm, relative_string);
        }
    }
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(raw_path, ec);
    if (ec) {
        return false;
    }
    return status.type() == std::filesystem::file_type::symlink || is_reparse_point(raw_path);
}

StrategyWorkspacePathResult resolve_strategy_workspace_path(
    const nlohmann::json& config,
    const std::string& raw_path,
    const std::filesystem::path& configs_dir,
    const std::filesystem::path& home_dir) {
    StrategyWorkspacePathResult result;
    const auto validated = validate_strategy_relative_path(raw_path);
    if (!validated.has_value()) {
        result.status = StrategyWorkspacePathStatus::InvalidPath;
        return result;
    }
    result.relative = *validated;
    result.root_norm = strategy_workspace_root(config);
    if (result.root_norm.empty()) {
        result.status = StrategyWorkspacePathStatus::NotFound;
        return result;
    }
    if (strategy_relative_path_has_symlink_component(result.root_norm, result.relative)) {
        result.status = StrategyWorkspacePathStatus::Forbidden;
        return result;
    }
    std::filesystem::path target = result.root_norm;
    if (!result.relative.empty()) {
        target /= std::filesystem::path(result.relative);
    }
    const auto normalized = platform::normalize_strategy_path(target);
    if (normalized.empty() || !platform::path_within(normalized, result.root_norm) ||
        is_strategy_system_data_path(normalized, configs_dir, home_dir) ||
        platform::is_system_config_path(normalized, configs_dir)) {
        result.status = StrategyWorkspacePathStatus::Forbidden;
        return result;
    }
    result.normalized = normalized;
    std::error_code ec;
    const auto status = std::filesystem::status(normalized, ec);
    if (ec || !std::filesystem::exists(status)) {
        result.status = StrategyWorkspacePathStatus::NotFound;
        return result;
    }
    result.status = StrategyWorkspacePathStatus::Ok;
    return result;
}

bool is_strategy_text_file(std::string_view filename, std::string_view prefix) {
    const std::string ext = file_extension_lower(filename);
    if (!ext.empty() && extension_in(ext, kBinaryExtensions)) {
        return false;
    }
    if (prefix.find('\0') != std::string_view::npos) {
        return false;
    }
    if (!is_valid_utf8_prefix(prefix)) {
        return false;
    }
    if (prefix.size() >= 2 && prefix[0] == '#' && prefix[1] == '!') {
        return true;
    }
    if (ext.empty()) {
        return true;
    }
    if (extension_in(ext, kTextExtensions)) {
        return true;
    }
    return true;  // 未知扩展名合法文本回退 text
}

StrategyLineEnding detect_strategy_line_ending(std::string_view content) {
    bool has_crlf = false;
    bool has_lf_only = false;
    for (std::size_t i = 0; i < content.size(); ++i) {
        if (content[i] == '\r') {
            if (i + 1 < content.size() && content[i + 1] == '\n') {
                has_crlf = true;
                ++i;
            }
        } else if (content[i] == '\n') {
            has_lf_only = true;
        }
    }
    if (has_crlf && has_lf_only) {
        return StrategyLineEnding::Mixed;
    }
    if (has_crlf) {
        return StrategyLineEnding::Crlf;
    }
    return StrategyLineEnding::Lf;
}

std::string_view strategy_line_ending_name(StrategyLineEnding ending) {
    switch (ending) {
        case StrategyLineEnding::Crlf:
            return "crlf";
        case StrategyLineEnding::Mixed:
            return "mixed";
        case StrategyLineEnding::Lf:
            return "lf";
    }
    return "lf";
}

std::size_t align_strategy_utf8_start(std::string_view content, std::size_t offset) {
    if (offset >= content.size()) {
        return content.size();
    }
    while (offset < content.size() &&
           is_utf8_continuation(static_cast<unsigned char>(content[offset]))) {
        ++offset;
    }
    return offset;
}

std::size_t align_strategy_utf8_end(std::string_view content, std::size_t offset) {
    const std::size_t clamped = (std::min)(offset, content.size());
    if (clamped == 0) {
        return 0;
    }
    std::size_t pos = clamped - 1;
    std::size_t back = 0;
    while (pos > 0 && back < 3 && is_utf8_continuation(static_cast<unsigned char>(content[pos]))) {
        --pos;
        ++back;
    }
    const unsigned char lead = static_cast<unsigned char>(content[pos]);
    std::size_t need = 0;
    if (lead < 0x80U) {
        need = 1;
    } else if ((lead & 0xE0U) == 0xC0U) {
        need = 2;
    } else if ((lead & 0xF0U) == 0xE0U) {
        need = 3;
    } else if ((lead & 0xF8U) == 0xF0U) {
        need = 4;
    } else {
        return clamped;
    }
    if (need > 1 && pos + need > clamped) {
        return pos;
    }
    return clamped;
}

StrategyByteRange align_strategy_log_tail_range(std::uint64_t file_size,
                                                std::size_t tail_bytes,
                                                std::string_view suffix) {
    StrategyByteRange range;
    if (file_size == 0) {
        return range;
    }
    const std::uint64_t tail_u64 = static_cast<std::uint64_t>(tail_bytes);
    const std::uint64_t raw_start = file_size > tail_u64 ? file_size - tail_u64 : 0;
    std::uint64_t offset = raw_start;
    if (raw_start > 0 && !suffix.empty()) {
        const std::size_t newline = suffix.find('\n');
        if (newline != std::string_view::npos) {
            offset = raw_start + static_cast<std::uint64_t>(newline) + 1;
        }
    }
    while (offset < file_size) {
        const std::uint64_t index = offset - raw_start;
        if (index >= static_cast<std::uint64_t>(suffix.size())) {
            offset = file_size;
            break;
        }
        if (!is_utf8_continuation(
                static_cast<unsigned char>(suffix[static_cast<std::size_t>(index)]))) {
            break;
        }
        ++offset;
    }
    if (offset > file_size) {
        offset = file_size;
    }
    range.offset = offset;
    range.length = file_size - offset;
    return range;
}

std::optional<StrategyRangeRequest> parse_strategy_range_header(std::string_view header,
                                                                std::uint64_t file_size) {
    if (file_size == 0) {
        return std::nullopt;
    }
    while (!header.empty() && (header.front() == ' ' || header.front() == '\t')) {
        header.remove_prefix(1);
    }
    while (!header.empty() && (header.back() == ' ' || header.back() == '\t')) {
        header.remove_suffix(1);
    }
    constexpr std::string_view kPrefix = "bytes=";
    if (!header.starts_with(kPrefix)) {
        return std::nullopt;
    }
    const std::string_view rest = header.substr(kPrefix.size());
    if (rest.empty() || rest.find(',') != std::string_view::npos) {
        return std::nullopt;
    }
    const std::size_t dash = rest.find('-');
    if (dash == std::string_view::npos || rest.find('-', dash + 1) != std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view start_text = rest.substr(0, dash);
    const std::string_view end_text = rest.substr(dash + 1);
    std::uint64_t start = 0;
    if (!parse_decimal_digits(start_text, start) || start >= file_size) {
        return std::nullopt;
    }
    std::uint64_t end = 0;
    if (end_text.empty()) {
        end = file_size - 1;
    } else {
        if (!parse_decimal_digits(end_text, end)) {
            return std::nullopt;
        }
    }
    if (end < start) {
        return std::nullopt;
    }
    if (end >= file_size) {
        end = file_size - 1;
    }
    StrategyRangeRequest request;
    request.offset = start;
    request.length = end - start + 1;
    return request;
}

std::string percent_encode_strategy_filename(std::string_view filename) {
    constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(filename.size());
    for (const char ch : filename) {
        const unsigned char c = static_cast<unsigned char>(ch);
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
                                c == '~';
        if (unreserved) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0FU]);
        }
    }
    return out;
}

StrategyFileProbe probe_strategy_regular_file(const std::filesystem::path& normalized_path,
                                              bool with_text_prefix) {
    StrategyFileProbe probe;
    auto file = OpenedRegularFile::open_regular(normalized_path);
    if (!file.is_open()) {
        return probe;
    }
    probe.ok = true;
    probe.size = file.size();
    probe.mtime_sec = file.mtime_sec();
    probe.mtime_nsec = file.mtime_nsec();

    const std::uint64_t sniff_u64 = (std::min)(file.size(), static_cast<std::uint64_t>(8192));
    const std::size_t sniff_len = static_cast<std::size_t>(sniff_u64);
    std::string sniff;
    if (sniff_len > 0 && !file.read_at(0, sniff_len, sniff)) {
        probe.ok = false;
        return probe;
    }
    probe.is_text = is_strategy_text_file(normalized_path.filename().string(), sniff);
    if (!with_text_prefix || !probe.is_text) {
        return probe;
    }
    if (file.size() <= static_cast<std::uint64_t>(8192)) {
        probe.text_prefix = std::move(sniff);
        return probe;
    }
    const std::uint64_t prefix_u64 =
        (std::min)(file.size(), static_cast<std::uint64_t>(kStrategyFileReadLimit));
    std::string raw;
    if (!file.read_at(0, static_cast<std::size_t>(prefix_u64), raw)) {
        probe.ok = false;
        return probe;
    }
    if (file.size() > static_cast<std::uint64_t>(kStrategyFileReadLimit)) {
        raw.resize(align_strategy_utf8_end(raw, raw.size()));
    }
    probe.text_prefix = std::move(raw);
    return probe;
}

StrategyFileSegmentRead read_strategy_file_segment(const std::filesystem::path& normalized_path,
                                                   std::uint64_t offset,
                                                   std::size_t limit) {
    StrategyFileSegmentRead result;
    auto file = OpenedRegularFile::open_regular(normalized_path);
    if (!file.is_open()) {
        return result;
    }
    result.ok = true;
    result.file_size = file.size();
    result.mtime_sec = file.mtime_sec();
    result.mtime_nsec = file.mtime_nsec();
    if (limit == 0 || offset >= file.size()) {
        result.offset = offset >= file.size() ? file.size() : offset;
        return result;
    }
    const std::uint64_t remaining = file.size() - offset;
    const std::uint64_t raw_end = remaining < static_cast<std::uint64_t>(limit)
                                      ? file.size()
                                      : offset + static_cast<std::uint64_t>(limit);
    const std::size_t end_limit = static_cast<std::size_t>(raw_end - offset);
    // 起点对齐可能需要在请求窗口之后多看至多 3 个续字节（limit 很小时仍能定位字符起始）。
    const std::size_t lookahead = 3;
    const std::size_t want = static_cast<std::size_t>(
        (std::min)(static_cast<std::uint64_t>(end_limit + lookahead), remaining));
    std::string buffer;
    if (!file.read_at(offset, want, buffer)) {
        result.ok = false;
        return result;
    }
    std::size_t skip = 0;
    while (skip < buffer.size() && skip < lookahead &&
           is_utf8_continuation(static_cast<unsigned char>(buffer[skip]))) {
        ++skip;
    }
    if (skip >= end_limit) {
        result.offset = offset + static_cast<std::uint64_t>(skip);
        result.length = 0;
        return result;
    }
    const std::size_t available = (std::min)(buffer.size() - skip, end_limit - skip);
    const std::string_view window(buffer.data() + skip, available);
    const std::size_t aligned_length = align_strategy_utf8_end(window, window.size());
    result.offset = offset + static_cast<std::uint64_t>(skip);
    result.length = static_cast<std::uint64_t>(aligned_length);
    result.content = buffer.substr(skip, aligned_length);
    return result;
}

StrategyFileTailRead read_strategy_file_tail(const std::filesystem::path& normalized_path,
                                             std::size_t tail_bytes) {
    StrategyFileTailRead result;
    auto file = OpenedRegularFile::open_regular(normalized_path);
    if (!file.is_open()) {
        return result;
    }
    result.ok = true;
    result.file_size = file.size();
    result.mtime_sec = file.mtime_sec();
    result.mtime_nsec = file.mtime_nsec();
    if (file.size() == 0) {
        return result;
    }
    const std::uint64_t size = file.size();
    const std::uint64_t tail_u64 = static_cast<std::uint64_t>(tail_bytes);
    const std::uint64_t raw_start = size > tail_u64 ? size - tail_u64 : 0;
    std::string suffix;
    if (!file.read_at(raw_start, static_cast<std::size_t>(size - raw_start), suffix)) {
        result.ok = false;
        return result;
    }
    const StrategyByteRange range = align_strategy_log_tail_range(size, tail_bytes, suffix);
    result.offset = range.offset;
    const std::size_t range_length = static_cast<std::size_t>(range.length);
    if (range.offset >= raw_start && range.offset <= size) {
        const std::size_t begin = static_cast<std::size_t>(range.offset - raw_start);
        if (begin < suffix.size()) {
            result.content = suffix.substr(begin);
            if (result.content.size() > range_length) {
                result.content.resize(range_length);
            }
        }
    }
    result.length = static_cast<std::uint64_t>(result.content.size());
    return result;
}

std::string format_strategy_file_mtime(const std::filesystem::path& normalized_path) {
    std::error_code ec;
    const auto write_time = std::filesystem::last_write_time(normalized_path, ec);
    if (ec) {
        return {};
    }
    return LogService::format_file_time(write_time);
}

StrategyFileReadResult read_strategy_file(const std::filesystem::path& normalized_path,
                                          StrategyFileKind kind) {
    StrategyFileReadResult result;
    auto file = OpenedRegularFile::open_regular(normalized_path);
    if (!file.is_open()) {
        return result;
    }
    constexpr std::size_t kRejectThreshold = kStrategyFileReadLimit + 1;
    std::string content;
    if (!file.read_at(0, kRejectThreshold, content)) {
        return result;
    }
    const bool over_limit = content.size() > kStrategyFileReadLimit;
    if (over_limit && kind == StrategyFileKind::Config) {
        result.status = StrategyFileReadStatus::TooLarge;
        return result;
    }
    if (over_limit) {
        content.resize(kStrategyFileReadLimit);
        result.truncated = true;
    }
    result.status = StrategyFileReadStatus::Ok;
    result.content = std::move(content);
    if (kind == StrategyFileKind::Config) {
        result.etag =
            derive_strategy_file_etag(static_cast<std::uint64_t>(result.content.size()),
                                      file.mtime_sec(), file.mtime_nsec(), result.content);
    }
    return result;
}

std::vector<StrategyLogEntry> list_strategy_logs(const std::filesystem::path& normalized_logs_dir) {
    std::vector<StrategyLogEntry> entries;
    if (normalized_logs_dir.empty()) {
        return entries;
    }
    std::error_code ec;
    for (std::filesystem::directory_iterator it(normalized_logs_dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        const auto& entry = *it;
        const std::string name = entry.path().filename().string();
        if (name.size() < 4 || !name.ends_with(".log")) {
            continue;
        }
        std::error_code sec;
        const auto status = std::filesystem::symlink_status(entry.path(), sec);
        if (sec || status.type() != std::filesystem::file_type::regular) {
            continue;  // 仅普通文件（symlink_status 排除符号链接）
        }
        std::error_code fec;
        const auto size = std::filesystem::file_size(entry.path(), fec);
        if (fec) {
            continue;
        }
        std::error_code tec;
        const auto ftime = std::filesystem::last_write_time(entry.path(), tec);
        if (tec) {
            continue;
        }
        entries.push_back(StrategyLogEntry{name, size, LogService::format_file_time(ftime)});
    }
    std::sort(entries.begin(), entries.end(),
              [](const StrategyLogEntry& lhs, const StrategyLogEntry& rhs) {
                  return lhs.name < rhs.name;
              });
    return entries;
}

}  // namespace dztrader::webui
