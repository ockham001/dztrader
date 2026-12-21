#include "strategy_config.h"

#include "strategy_files.h"

#include <nlohmann/json.hpp>
#include <toml.hpp>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <random>
#include <string>
#include <system_error>
#include <utility>

#if defined(_WIN32)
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

/// 按登记配置路径扩展名决定的语法校验格式（小写匹配）。
enum class ConfigFormat { Json, Toml, Ini, Yaml, Txt, Unsupported };

ConfigFormat config_format_from_path(const std::filesystem::path& config_path) {
    std::string ext = config_path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
        return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    });
    if (ext == ".json") {
        return ConfigFormat::Json;
    }
    if (ext == ".toml") {
        return ConfigFormat::Toml;
    }
    if (ext == ".ini") {
        return ConfigFormat::Ini;
    }
    if (ext == ".yaml" || ext == ".yml") {
        return ConfigFormat::Yaml;
    }
    if (ext == ".txt") {
        return ConfigFormat::Txt;
    }
    return ConfigFormat::Unsupported;
}

/// 归一化可读错误原因：去首尾空白与末尾句号，首字母小写（全英文小写开头、无句号约定）。
std::string normalize_error_message(std::string message) {
    auto is_space = [](unsigned char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
    };
    std::size_t begin = 0;
    std::size_t end = message.size();
    while (begin < end && is_space(static_cast<unsigned char>(message[begin]))) {
        ++begin;
    }
    while (end > begin &&
           (is_space(static_cast<unsigned char>(message[end - 1])) || message[end - 1] == '.')) {
        --end;
    }
    std::string out = message.substr(begin, end - begin);
    if (!out.empty() && out.front() >= 'A' && out.front() <= 'Z') {
        out.front() = static_cast<char>(out.front() - 'A' + 'a');
    }
    return out;
}

/// 把 `\n` 分隔文本中的 0 起始字节下标换算成 1 起始 line / column（按字节计列）。
std::pair<int, int> line_column_at(std::string_view content, std::size_t index) {
    const std::size_t clamped = (std::min)(index, content.size());
    int line = 1;
    int column = 1;
    for (std::size_t i = 0; i < clamped; ++i) {
        if (content[i] == '\n') {
            ++line;
            column = 1;
        } else {
            ++column;
        }
    }
    return {line, column};
}

StrategyConfigValidateResult make_syntax_error(std::string error) {
    StrategyConfigValidateResult result;
    result.status = StrategyConfigValidateStatus::InvalidSyntax;
    result.error = normalize_error_message(std::move(error));
    if (result.error.empty()) {
        result.error = "invalid config syntax";
    }
    return result;
}

/// JSON 语法校验：换算口径 = nlohmann `parse_error::byte`（1 起始字节下标，首字节为 1，
/// EOF 为 size+1；0 表示无位置信息）→ 该字节之前 `\n` 数 + 1 得 line，距上一 `\n` 的
/// 字节数 + 1 得 column（均 1 起始）。
StrategyConfigValidateResult validate_json_content(std::string_view content) {
    try {
        const auto parsed = nlohmann::json::parse(std::string(content));
        (void)parsed;
    } catch (const nlohmann::json::parse_error& e) {
        StrategyConfigValidateResult result = make_syntax_error("");
        if (e.byte > 0) {
            const std::size_t offset = (std::min)(e.byte - 1, content.size());
            const auto [line, column] = line_column_at(content, offset);
            result.line = line;
            result.column = column;
        }
        std::string message(e.what());
        const auto marker = message.find("parse error at ");
        if (marker != std::string::npos) {
            const auto colon = message.find(": ", marker);
            if (colon != std::string::npos) {
                message = message.substr(colon + 2);
            }
        }
        result.error = normalize_error_message(message);
        if (result.error.empty()) {
            result.error = "invalid json syntax";
        }
        return result;
    } catch (const std::exception& e) {
        return make_syntax_error(e.what());
    }
    return {};
}

/// TOML 语法校验：toml11 的 `source_location` 行列均已是 1 起始；取首个 error_info 的
/// 首个定位。
StrategyConfigValidateResult validate_toml_content(std::string_view content) {
    try {
        auto parsed = toml::try_parse_str(std::string(content));
        if (parsed.is_ok()) {
            return {};
        }
        StrategyConfigValidateResult result = make_syntax_error("");
        const auto errors = parsed.unwrap_err();
        if (!errors.empty()) {
            const auto& err = errors.front();
            std::string message = err.title();
            if (!err.locations().empty()) {
                const auto& loc = err.locations().front().first;
                if (loc.is_ok()) {
                    result.line = static_cast<int>(loc.first_line_number());
                    result.column = static_cast<int>(loc.first_column_number());
                }
                const auto& location_message = err.locations().front().second;
                if (!location_message.empty()) {
                    if (!message.empty()) {
                        message += ": ";
                    }
                    message += location_message;
                }
            }
            result.error = normalize_error_message(message);
        }
        if (result.error.empty()) {
            result.error = "invalid toml syntax";
        }
        return result;
    } catch (const std::exception& e) {
        return make_syntax_error(e.what());
    }
}

bool is_ini_space(char c) { return c == ' ' || c == '\t' || c == '\v' || c == '\f' || c == '\r'; }

/// INI 语法校验（轻量自写，不引入额外依赖）：
/// - 空行 / 仅空白行合法；
/// - 首个非空白字符 `;` 或 `#` 为注释行，合法；
/// - `[name]` 节头必须同行闭合、name 非空且不含 `[` / `]`，`]` 后只允许空白；
/// - 其余行必须含 `=` 或 `:` 分隔符（取首个），key 去空白后非空，value 任意；
/// - 失败时 `line` 1 起始、`column` 为该行内违规字符的 1 起始字节列。
StrategyConfigValidateResult validate_ini_content(std::string_view content) {
    auto ini_error = [](int line, std::size_t byte_column, const char* error) {
        StrategyConfigValidateResult result;
        result.status = StrategyConfigValidateStatus::InvalidSyntax;
        result.line = line;
        result.column = static_cast<int>(byte_column);
        result.error = error;
        return result;
    };

    int line_number = 0;
    std::size_t line_start = 0;
    while (true) {
        ++line_number;
        const std::size_t newline = content.find('\n', line_start);
        const std::size_t line_end = newline == std::string_view::npos ? content.size() : newline;
        std::size_t content_end = line_end;
        if (content_end > line_start && content[content_end - 1] == '\r') {
            --content_end;
        }
        std::size_t first = line_start;
        while (first < content_end && is_ini_space(content[first])) {
            ++first;
        }
        if (first < content_end) {
            const char head = content[first];
            if (head == ';' || head == '#') {
                // 注释行合法。
            } else if (head == '[') {
                std::size_t close = std::string_view::npos;
                for (std::size_t i = first + 1; i < content_end; ++i) {
                    if (content[i] == '[') {
                        return ini_error(line_number, i - line_start + 1,
                                         "unexpected '[' in ini section name");
                    }
                    if (content[i] == ']') {
                        close = i;
                        break;
                    }
                }
                if (close == std::string_view::npos) {
                    return ini_error(line_number, first - line_start + 1,
                                     "unterminated ini section header");
                }
                if (close == first + 1) {
                    return ini_error(line_number, close - line_start + 1, "empty ini section name");
                }
                for (std::size_t i = close + 1; i < content_end; ++i) {
                    if (!is_ini_space(content[i])) {
                        return ini_error(line_number, i - line_start + 1,
                                         "unexpected content after ini section header");
                    }
                }
            } else {
                std::size_t separator = std::string_view::npos;
                for (std::size_t i = first; i < content_end; ++i) {
                    if (content[i] == '=' || content[i] == ':') {
                        separator = i;
                        break;
                    }
                }
                if (separator == std::string_view::npos) {
                    return ini_error(line_number, first - line_start + 1,
                                     "missing ini key-value separator");
                }
                std::size_t key_end = separator;
                while (key_end > first && is_ini_space(content[key_end - 1])) {
                    --key_end;
                }
                if (key_end == first) {
                    return ini_error(line_number, separator - line_start + 1, "empty ini key");
                }
            }
        }
        if (newline == std::string_view::npos) {
            break;
        }
        line_start = newline + 1;
    }
    return {};
}

/// YAML 语法校验：yaml-cpp 的 `Mark` line / column 为 0 起始 → 对外转 1 起始。
StrategyConfigValidateResult validate_yaml_content(std::string_view content) {
    auto yaml_error = [](const YAML::Exception& e) {
        StrategyConfigValidateResult result;
        result.status = StrategyConfigValidateStatus::InvalidSyntax;
        if (!e.mark.is_null()) {
            result.line = e.mark.line + 1;
            result.column = e.mark.column + 1;
        }
        result.error = normalize_error_message(e.msg);
        if (result.error.empty()) {
            result.error = "invalid yaml syntax";
        }
        return result;
    };
    try {
        (void)YAML::LoadAll(std::string(content));
    } catch (const YAML::ParserException& e) {
        return yaml_error(e);
    } catch (const YAML::Exception& e) {
        return yaml_error(e);
    } catch (const std::exception& e) {
        return make_syntax_error(e.what());
    }
    return {};
}

/// TXT 严格 UTF-8 与非二进制校验：
/// - 拒绝非法起始字节 / 非法续字节 / 截断序列 / 过长编码 / 代理区 / >U+10FFFF；
/// - 拒绝 NUL 与除 `\t` `\n` `\r` `\f` 外的 C0 控制字节（视为二进制）；
/// - 失败位置为首个违规字节（多字节序列取起始字节）的 1 起始 line / 字节 column。
StrategyConfigValidateResult validate_txt_content(std::string_view content) {
    auto txt_error = [](std::string_view text, std::size_t index, const char* error) {
        StrategyConfigValidateResult result;
        result.status = StrategyConfigValidateStatus::InvalidSyntax;
        const auto [line, column] = line_column_at(text, index);
        result.line = line;
        result.column = column;
        result.error = error;
        return result;
    };

    std::size_t i = 0;
    while (i < content.size()) {
        const unsigned char b = static_cast<unsigned char>(content[i]);
        if (b < 0x80) {
            if (b == 0 || (b < 0x20 && b != '\t' && b != '\n' && b != '\r' && b != '\f')) {
                return txt_error(content, i, "binary control character in text config");
            }
            ++i;
            continue;
        }
        std::size_t length = 0;
        unsigned int code_point = 0;
        unsigned int min_code_point = 0;
        if ((b & 0xE0) == 0xC0) {
            length = 2;
            code_point = b & 0x1F;
            min_code_point = 0x80;
        } else if ((b & 0xF0) == 0xE0) {
            length = 3;
            code_point = b & 0x0F;
            min_code_point = 0x800;
        } else if ((b & 0xF8) == 0xF0) {
            length = 4;
            code_point = b & 0x07;
            min_code_point = 0x10000;
        } else {
            return txt_error(content, i, "invalid utf-8 leading byte");
        }
        if (i + length > content.size()) {
            return txt_error(content, i, "truncated utf-8 sequence");
        }
        for (std::size_t k = 1; k < length; ++k) {
            const unsigned char continuation = static_cast<unsigned char>(content[i + k]);
            if ((continuation & 0xC0) != 0x80) {
                return txt_error(content, i, "invalid utf-8 continuation byte");
            }
            code_point = (code_point << 6) | (continuation & 0x3F);
        }
        if (code_point < min_code_point) {
            return txt_error(content, i, "overlong utf-8 sequence");
        }
        if (code_point >= 0xD800 && code_point <= 0xDFFF) {
            return txt_error(content, i, "utf-8 surrogate code point");
        }
        if (code_point > 0x10FFFF) {
            return txt_error(content, i, "utf-8 code point out of range");
        }
        i += length;
    }
    return {};
}

/// 同目录临时文件名随机后缀（进程内计数器 + 随机数，降低碰撞概率）。
std::string temp_file_token() {
    static std::atomic<std::uint64_t> counter{0};
    static thread_local std::mt19937_64 rng(std::random_device{}());
    const std::uint64_t random = rng();
    const std::uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
    return std::format("{:016x}{:08x}", random, static_cast<std::uint32_t>(seq));
}

}  // namespace

StrategyConfigValidateResult validate_strategy_config_content(
    const std::filesystem::path& config_path, std::string_view content) {
    if (content.size() > kStrategyFileReadLimit) {
        StrategyConfigValidateResult result;
        result.status = StrategyConfigValidateStatus::TooLarge;
        result.error = "config too large";
        return result;
    }
    switch (config_format_from_path(config_path)) {
        case ConfigFormat::Json:
            return validate_json_content(content);
        case ConfigFormat::Toml:
            return validate_toml_content(content);
        case ConfigFormat::Ini:
            return validate_ini_content(content);
        case ConfigFormat::Yaml:
            return validate_yaml_content(content);
        case ConfigFormat::Txt:
            return validate_txt_content(content);
        case ConfigFormat::Unsupported:
            break;
    }
    StrategyConfigValidateResult result;
    result.status = StrategyConfigValidateStatus::UnsupportedFormat;
    result.error = "unsupported config format";
    return result;
}

std::optional<std::string> strategy_config_edit_block_code(bool enabled,
                                                           const std::string& state,
                                                           bool restart_pending) {
    if (restart_pending) {
        return "restart_pending";
    }
    if ((!enabled && state == "Stopped") || (state == "Crashed" && !restart_pending)) {
        return std::nullopt;
    }
    return "strategy_running";
}

StrategyAtomicWriteResult write_strategy_config_atomic(const std::filesystem::path& normalized_path,
                                                       std::string_view content) {
    StrategyAtomicWriteResult result;
    if (normalized_path.empty()) {
        return result;
    }
    const std::string filename = normalized_path.filename().string();
    if (filename.empty()) {
        return result;
    }
    const std::filesystem::path directory = normalized_path.has_parent_path()
                                                ? normalized_path.parent_path()
                                                : std::filesystem::path(".");

#if !defined(_WIN32)
    // POSIX 保留原文件权限位；stat 失败（或目标不是普通文件）回退 0644。
    mode_t file_mode = static_cast<mode_t>(0644);
    struct stat pre_stat{};
    if (::stat(normalized_path.c_str(), &pre_stat) == 0) {
        file_mode = static_cast<mode_t>(pre_stat.st_mode & 07777);
    }
#endif

    std::filesystem::path temp_path;
    int fd = -1;
    for (int attempt = 0; attempt < 8; ++attempt) {
        temp_path = directory / (filename + ".tmp." + temp_file_token());
#if defined(_WIN32)
        fd = ::_wopen(temp_path.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                      _S_IREAD | _S_IWRITE);
#else
        fd = ::open(temp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
#endif
        if (fd >= 0) {
            break;
        }
#if !defined(_WIN32)
        if (errno != EEXIST) {
            break;
        }
#endif
    }
    if (fd < 0) {
        return result;
    }

    auto fail = [&]() {
        if (fd >= 0) {
#if defined(_WIN32)
            ::_close(fd);
#else
            ::close(fd);
#endif
            fd = -1;
        }
        std::error_code ec;
        std::filesystem::remove(temp_path, ec);
        return StrategyAtomicWriteResult{};
    };

#if !defined(_WIN32)
    if (::fchmod(fd, file_mode) != 0) {
        return fail();
    }
#endif

    std::size_t written = 0;
    while (written < content.size()) {
        const std::size_t remaining = content.size() - written;
#if defined(_WIN32)
        const unsigned int chunk = static_cast<unsigned int>(
            (std::min)(remaining, static_cast<std::size_t>((std::numeric_limits<int>::max)())));
        const int n = ::_write(fd, content.data() + written, chunk);
#else
        const ssize_t n = ::write(fd, content.data() + written, remaining);
#endif
        if (n < 0) {
#if !defined(_WIN32)
            if (errno == EINTR) {
                continue;
            }
#endif
            return fail();
        }
        if (n == 0) {
            return fail();
        }
        written += static_cast<std::size_t>(n);
    }

#if defined(_WIN32)
    if (::_commit(fd) != 0) {
        return fail();
    }
    struct _stat64 file_stat{};
    if (::_fstat64(fd, &file_stat) != 0) {
        return fail();
    }
    const std::int64_t mtime_sec = static_cast<std::int64_t>(file_stat.st_mtime);
    const std::int64_t mtime_nsec = 0;
    const int close_rc = ::_close(fd);
#else
    if (::fsync(fd) != 0) {
        return fail();
    }
    struct stat file_stat{};
    if (::fstat(fd, &file_stat) != 0) {
        return fail();
    }
    const std::int64_t mtime_sec = static_cast<std::int64_t>(file_stat.st_mtim.tv_sec);
    const std::int64_t mtime_nsec = static_cast<std::int64_t>(file_stat.st_mtim.tv_nsec);
    const int close_rc = ::close(fd);
#endif
    fd = -1;
    if (close_rc != 0) {
        std::error_code ec;
        std::filesystem::remove(temp_path, ec);
        return result;
    }

    std::error_code rename_ec;
    std::filesystem::rename(temp_path, normalized_path, rename_ec);
    if (rename_ec) {
        std::error_code ec;
        std::filesystem::remove(temp_path, ec);
        return result;
    }
    result.ok = true;
    result.etag = derive_strategy_file_etag(static_cast<std::uint64_t>(content.size()), mtime_sec,
                                            mtime_nsec, content);
    return result;
}

}  // namespace dztrader::webui
