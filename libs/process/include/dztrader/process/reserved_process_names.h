#ifndef DZTRADER_PROCESS_RESERVED_PROCESS_NAMES_H_
#define DZTRADER_PROCESS_RESERVED_PROCESS_NAMES_H_

/**
 * @file reserved_process_names.h
 * @brief 系统保留进程名/前缀的唯一登记表（契约 general §5 / 契约 process）
 *
 * 四个消费方共用这一张表（唯一字面真相源）：
 * - 策略 ID 校验（libs/platform，`validate_strategy_id`）
 * - exe 扫描器（libs/process，`parse_gateway_binary`）
 * - 账户 ID 的进程名保留判断（apps/webui，`TdAccountCtrl::is_registered_process_name`）
 * - CTP 网关实例名/前缀校验（apps/ctp/common，`GatewayIdentity`）
 *
 * 表放在 libs/process 而非 libs/platform：扫描器位于 libs/process 内部且不能反向依赖
 * platform；platform 可包含本头文件。entry 记录扫描器类别（`ProcessKind`），
 * `dztraderd` 用 `Unknown` 且扫描器不识别它（它不是被扫描拉起的子进程）。
 */

#include <dztrader/process/process_kind.h>

#include <cstddef>
#include <string>
#include <string_view>

namespace dztrader::process {

/// 保留名的匹配形态（精确等值 / 前缀）。
enum class ReservedNameMatch : std::uint8_t {
    Exact,   ///< 名称必须完全相等
    Prefix,  ///< 名称以该前缀开头（后接任意字符）
};

/// 系统保留进程名/前缀条目。
struct ReservedProcessName {
    std::string_view name;    ///< 保留字面（ASCII 大小写不敏感的判据见 is_reserved_process_name）
    ReservedNameMatch match;  ///< 精确或前缀
    ProcessKind kind;         ///< 扫描器类别；Unknown = 扫描器不识别（dztraderd）
};

/// 系统保留进程名/前缀表（契约 general §5：`dztraderd` / `dzweb` / `dzsysmon` 与
/// `dzmd_` / `dztd_`）。新增条目自动被遍历全表的测试与四个消费方覆盖。
inline constexpr ReservedProcessName kReservedProcessNames[] = {
    {"dztraderd", ReservedNameMatch::Exact, ProcessKind::Unknown},
    {"dzweb", ReservedNameMatch::Exact, ProcessKind::WebUI},
    {"dzsysmon", ReservedNameMatch::Exact, ProcessKind::Internal},
    {"dzmd_", ReservedNameMatch::Prefix, ProcessKind::GatewayMd},
    {"dztd_", ReservedNameMatch::Prefix, ProcessKind::GatewayTd},
};

/// ASCII 单字符小写（仅 A–Z → a–z，不触碰非 ASCII 字节；保留名匹配与策略身份规则共用
/// 同一份实现，避免 ASCII 大小写口径漂移）。
inline constexpr char ascii_lower_char(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

/// ASCII 大小写不敏感等值。
inline constexpr bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (ascii_lower_char(a[i]) != ascii_lower_char(b[i])) {
            return false;
        }
    }
    return true;
}

/// ASCII 大小写不敏感前缀判定。
inline constexpr bool ascii_starts_with_ci(std::string_view text,
                                           std::string_view prefix) noexcept {
    if (text.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (ascii_lower_char(text[i]) != ascii_lower_char(prefix[i])) {
            return false;
        }
    }
    return true;
}

/// ASCII 大小写不敏感后缀判定。
inline constexpr bool ascii_ends_with_ci(std::string_view text, std::string_view suffix) noexcept {
    if (text.size() < suffix.size()) {
        return false;
    }
    const std::size_t offset = text.size() - suffix.size();
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        if (ascii_lower_char(text[offset + i]) != ascii_lower_char(suffix[i])) {
            return false;
        }
    }
    return true;
}

/// 仅把 A–Z 转成 a–z（保留其它字节原样）。
inline std::string ascii_lower(std::string_view text) {
    std::string result(text);
    for (char& c : result) {
        c = ascii_lower_char(c);
    }
    return result;
}

/// 是否命中系统保留进程名/前缀（ASCII 大小写不敏感：精确条目等值、前缀条目 starts_with）。
/// 供策略 ID 校验与账户 ID 保留判断共用；不用于 exe 扫描器（扫描器语义大小写敏感，
/// 见 classify_reserved_process_stem）。
inline bool is_reserved_process_name(std::string_view name) noexcept {
    for (const auto& entry : kReservedProcessNames) {
        switch (entry.match) {
            case ReservedNameMatch::Exact:
                if (ascii_iequals(name, entry.name)) {
                    return true;
                }
                break;
            case ReservedNameMatch::Prefix:
                if (ascii_starts_with_ci(name, entry.name)) {
                    return true;
                }
                break;
        }
    }
    return false;
}

/// exe 扫描器的分类判定（保持既有语义）：
/// - **大小写敏感**（精确等值 / 前缀 starts_with 按原始字节比较）；
/// - 前缀条目要求 stem 长度严格大于前缀长度（`dzmd_` 退化名不识别）；
/// - 精确条目要求 stem 与条目名完全相同；
/// - 类别为 `Unknown` 的条目（`dztraderd`）不扫描。
/// 命中时写入 name（即 stem）与 kind 并返回 true；否则返回 false。
inline bool classify_reserved_process_stem(std::string_view stem,
                                           std::string& name,
                                           ProcessKind& kind) {
    for (const auto& entry : kReservedProcessNames) {
        if (entry.kind == ProcessKind::Unknown) {
            continue;
        }
        switch (entry.match) {
            case ReservedNameMatch::Exact:
                if (stem == entry.name) {
                    name = std::string(stem);
                    kind = entry.kind;
                    return true;
                }
                break;
            case ReservedNameMatch::Prefix:
                if (stem.size() > entry.name.size() && stem.starts_with(entry.name)) {
                    name = std::string(stem);
                    kind = entry.kind;
                    return true;
                }
                break;
        }
    }
    return false;
}

}  // namespace dztrader::process

#endif  // DZTRADER_PROCESS_RESERVED_PROCESS_NAMES_H_
