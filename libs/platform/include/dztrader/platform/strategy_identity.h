#ifndef DZTRADER_PLATFORM_STRATEGY_IDENTITY_H_
#define DZTRADER_PLATFORM_STRATEGY_IDENTITY_H_

/**
 * @file strategy_identity.h
 * @brief 策略身份共享实现（契约 process / 契约 strategy「身份边界」）：
 *        - 策略 ID 由入口 `exe` 的 basename 派生（剥离末尾 `.exe` / `.py`，大小写不敏感，
 *          其它扩展名保留，原样保留大小写）
 *        - `kind` 与 ID 共用同一扩展名判定（`.py` → python，其余 → native）
 *        - 唯一性查重键 = ASCII 小写
 *        - 系统保留进程名/前缀的共享 predicate（来自 libs/process 唯一登记表）
 *
 * 本头文件被 `platform/process.h` 包含：既有调用方只需包含 process.h 即可继续调用
 * `infer_strategy_kind` / `strategy_kind_matches_exe`。不依赖 process.h，避免循环包含。
 */

#include <dztrader/process/reserved_process_names.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace dztrader::platform {

using dztrader::process::is_reserved_process_name;
using dztrader::process::kReservedProcessNames;
using dztrader::process::ReservedNameMatch;
using dztrader::process::ReservedProcessName;

/* 保留策略标识（契约 td-order）：非任何策略所下的订单用这些值表达，不参与策略过滤、
 * 也不作为策略身份出现在 SDK/UI 的策略维度。以 '/' 开头，与策略可执行文件名天然不冲突。 */

/** @brief 保留策略标识：外部终端订单 */
inline constexpr char STRATEGY_ID_EXTERNAL[] = "/external";

/** @brief 保留策略标识：平台手工订单 */
inline constexpr char STRATEGY_ID_MANUAL[] = "/manual";

/** @brief 保留策略标识：一键同步订单 */
inline constexpr char STRATEGY_ID_SYNC[] = "/sync";

/// 入口文件名末尾可识别扩展类别（ASCII 大小写不敏感）。
/// ID 剥离与 kind 判定共用这一份扩展名规则。
enum class StrategyExeSuffix : std::uint8_t {
    Other,  ///< 末尾不是 .exe / .py（保留扩展名）
    Exe,    ///< 末尾 .exe（大小写不敏感）
    Py,     ///< 末尾 .py（大小写不敏感）
};

/// 判定 basename 的末尾扩展类别（仅看末尾 `.exe` / `.py`，两者都命中时以末尾后缀为准：
/// `foo.py.exe` → Exe，`foo.exe.py` → Py）。
inline StrategyExeSuffix strategy_exe_suffix(std::string_view filename) noexcept {
    if (dztrader::process::ascii_ends_with_ci(filename, ".exe")) {
        return StrategyExeSuffix::Exe;
    }
    if (dztrader::process::ascii_ends_with_ci(filename, ".py")) {
        return StrategyExeSuffix::Py;
    }
    return StrategyExeSuffix::Other;
}

/// 从入口路径派生策略 ID：取 basename，剥离末尾 `.exe` / `.py`（ASCII 大小写不敏感），
/// 其它扩展名保留，保留原大小写。例：`/x/Foo.PY` → `Foo`，`/x/foo.EXE` → `foo`，
/// `/x/foo.txt` → `foo.txt`，`/x/foo.py.exe` → `foo.py`，`/x/.exe` → 空串。
inline std::string derive_strategy_id_from_exe(std::string_view exe) {
    const std::string filename = std::filesystem::path(std::string(exe)).filename().string();
    switch (strategy_exe_suffix(filename)) {
        case StrategyExeSuffix::Exe:
            return filename.substr(0, filename.size() - 4);
        case StrategyExeSuffix::Py:
            return filename.substr(0, filename.size() - 3);
        case StrategyExeSuffix::Other:
            return filename;
    }
    return filename;
}

/// 策略入口类型推断（契约 process）：`.py`（ASCII 大小写不敏感）→ python，其余 → native。
inline std::string infer_strategy_kind(std::string_view exe) {
    const std::string filename = std::filesystem::path(std::string(exe)).filename().string();
    return strategy_exe_suffix(filename) == StrategyExeSuffix::Py ? "python" : "native";
}

/// kind 与入口扩展名是否一致（契约 process）：`.py` ↔ python，其余 ↔ native。
inline bool strategy_kind_matches_exe(std::string_view exe, std::string_view kind) {
    return kind == infer_strategy_kind(exe);
}

/// 策略 ID 唯一性查重键：仅 ASCII A–Z → a–z，其它字节原样保留。
/// 配置加载重名、注册查重、持久化匹配、REST 镜像预检统一使用这一份键。
inline std::string strategy_id_lookup_key(std::string_view id) {
    return dztrader::process::ascii_lower(id);
}

}  // namespace dztrader::platform

#endif  // DZTRADER_PLATFORM_STRATEGY_IDENTITY_H_
