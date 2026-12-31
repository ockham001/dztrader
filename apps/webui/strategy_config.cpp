#include "strategy_config.h"

#include "strategy_files.h"

#include <dztrader/io/atomic_file.h>

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <toml.hpp>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cstddef>
#include <exception>
#include <string>
#include <string_view>
#include <utility>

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

/// 把新内容校验结果映射到配置保存结果（失败分支填充状态 / 行列 / error）；返回是否通过。
bool apply_config_validation(StrategyConfigSaveResult& result,
                             const StrategyConfigValidateResult& validation) {
    switch (validation.status) {
        case StrategyConfigValidateStatus::TooLarge:
            result.status = StrategyConfigSaveStatus::TooLarge;
            result.error = validation.error;
            return false;
        case StrategyConfigValidateStatus::UnsupportedFormat:
            result.status = StrategyConfigSaveStatus::UnsupportedFormat;
            result.error = validation.error;
            return false;
        case StrategyConfigValidateStatus::InvalidSyntax:
            result.status = StrategyConfigSaveStatus::InvalidSyntax;
            result.line = validation.line;
            result.column = validation.column;
            result.error = validation.error;
            return false;
        case StrategyConfigValidateStatus::Ok:
            return true;
    }
    return false;
}

/// 配置保存共享核心（`save_registered_config_content` 与 `save_registered_config_bytes`
/// 的唯一实现，issue #1315）：读既有 → 状态门禁 → 确认门禁 →（可选 etag）→ 内容校验 → 原子写。
/// - `expected_etag == nullptr` 跳过乐观并发 etag 校验（上传配置字节保存）；
/// - `require_existing == true` 时既有配置不存在 / 不可读 → `Missing`（`PUT .../config` 与
///   工作区保存）；false 时 Ok / Missing 都继续（上传可新建配置目标）。
StrategyConfigSaveResult save_registered_config_core(const std::filesystem::path& normalized_path,
                                                     std::string_view content,
                                                     const std::string* expected_etag,
                                                     bool require_existing,
                                                     bool enabled,
                                                     const std::string& state,
                                                     bool restart_pending,
                                                     bool require_confirm,
                                                     bool confirmed,
                                                     StrategyConfigSaveHooks hooks) {
    // `on_result` 在所有返回分支恰调用一次；钩子抛异常只记 ERROR，不改变保存结果。
    auto finish = [&hooks](StrategyConfigSaveResult out) {
        if (hooks.on_result) {
            try {
                hooks.on_result(out);
            } catch (const std::exception& e) {
                SPDLOG_ERROR("strategy config save on_result hook failed | error=\"{}\"", e.what());
            } catch (...) {
                SPDLOG_ERROR("strategy config save on_result hook failed | error=\"unknown\"");
            }
        }
        return out;
    };
    StrategyConfigSaveResult result;
    const auto existing = read_strategy_file(normalized_path, StrategyFileKind::Config);
    if (existing.status == StrategyFileReadStatus::TooLarge) {
        result.status = StrategyConfigSaveStatus::ExistingTooLarge;
        return finish(result);
    }
    if (require_existing && existing.status != StrategyFileReadStatus::Ok) {
        result.status = StrategyConfigSaveStatus::Missing;
        return finish(result);
    }
    if (const auto block = strategy_config_edit_block_code(enabled, state, restart_pending)) {
        result.status = StrategyConfigSaveStatus::Blocked;
        result.block_code = *block;
        return finish(result);
    }
    if (require_confirm && !confirmed) {
        result.status = StrategyConfigSaveStatus::ConfirmRequired;
        return finish(result);
    }
    if (expected_etag != nullptr && *expected_etag != existing.etag) {
        result.status = StrategyConfigSaveStatus::EtagMismatch;
        return finish(result);
    }
    if (!apply_config_validation(result,
                                 validate_strategy_config_content(normalized_path, content))) {
        return finish(result);
    }
    // 校验通过后、原子写前：仅既有配置为 Ok（旧文件仍在）时触发快照钩子。
    if (existing.status == StrategyFileReadStatus::Ok && hooks.before_write) {
        try {
            hooks.before_write();
        } catch (const std::exception& e) {
            SPDLOG_ERROR("strategy config save before_write hook failed | error=\"{}\"", e.what());
        } catch (...) {
            SPDLOG_ERROR("strategy config save before_write hook failed | error=\"unknown\"");
        }
    }
    const auto written = write_strategy_text_atomic(normalized_path, content);
    if (!written.ok) {
        result.status = StrategyConfigSaveStatus::WriteFailed;
        return finish(result);
    }
    result.status = StrategyConfigSaveStatus::Ok;
    result.etag = written.etag;
    return finish(result);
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

StrategyConfigSaveResult save_registered_config_content(
    const std::filesystem::path& normalized_path,
    std::string_view content,
    const std::string& expected_etag,
    bool enabled,
    const std::string& state,
    bool restart_pending,
    bool require_confirm,
    bool confirmed,
    StrategyConfigSaveHooks hooks) {
    return save_registered_config_core(normalized_path, content, &expected_etag,
                                       /*require_existing=*/true, enabled, state, restart_pending,
                                       require_confirm, confirmed, std::move(hooks));
}

StrategyConfigSaveResult save_registered_config_bytes(const std::filesystem::path& normalized_path,
                                                      std::string_view content,
                                                      bool enabled,
                                                      const std::string& state,
                                                      bool restart_pending,
                                                      bool require_confirm,
                                                      bool confirmed,
                                                      StrategyConfigSaveHooks hooks) {
    return save_registered_config_core(normalized_path, content, /*expected_etag=*/nullptr,
                                       /*require_existing=*/false, enabled, state, restart_pending,
                                       require_confirm, confirmed, std::move(hooks));
}

StrategyAtomicWriteResult write_strategy_text_atomic(const std::filesystem::path& normalized_path,
                                                     std::string_view content) {
    StrategyAtomicWriteResult result;
    if (normalized_path.empty()) {
        return result;
    }
    // 落盘原语复用 ADR 0077 的共享实现（同目录临时文件 + 三步流状态检查 + rename，不做
    // 额外持久化刷新；失败时清理临时文件且不破坏原文件）；异常统一折算为 ok=false。
    try {
        dztrader::io::save_text_atomic(normalized_path, content);
    } catch (const std::exception&) {
        return result;
    }
    // 写后读回用与 GET `kind=config` 同口径的 `read_strategy_file` 派生 etag（fstat
    // mtime/size + 内容）：内容已通过校验且 rename 已完成，读回应为 Ok，从而保证响应
    // etag 与后续 GET 读取一致。
    const auto read = read_strategy_file(normalized_path, StrategyFileKind::Config);
    if (read.status != StrategyFileReadStatus::Ok) {
        return result;
    }
    result.ok = true;
    result.etag = read.etag;
    return result;
}

}  // namespace dztrader::webui
