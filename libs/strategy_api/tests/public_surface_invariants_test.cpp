/**
 * @file public_surface_invariants_test.cpp
 * @brief 公开面不变量（#165 AC4）：导出符号白名单 / C ABI / StrategyBase / 引擎入口 / 帧号 / 帧结构
 *
 * 为什么需要本探针（#165 收口）：#157–#164 一路新增 BarStrategy 能力时，策略二进制能依赖的
 * 唯一承诺就是公开面——动态库导出符号、`dz_*` C ABI、`StrategyBase` 回调、引擎入口模板、
 * 帧号与帧 payload 布局。评审能看见 diff，但没人能可靠回答「这一波有没有悄悄多导出一个
 * 符号、改一个帧号、给帧结构加一个字段」；Windows CI 也没有 nm/readelf/dumpbin 可用。
 * 于是把当前公开面机械冻结成数据表：任何变化都必须是有意识的——同提交改契约/ADR、改这里
 * 的冻结表、在 PR 说明。否则测试直接红，而不是等某个策略进程读到错位的帧。
 *
 * 八组不变量（前六组与 issue #165 AC4 一一对应；第 7 组为类型层迁移 #1336 的布局/帧常量
 * 编译期冻结；第 8 组为公开头 C++20-only 的文本扫描）：
 *   1. `exported_symbols.map` 的 version script 结构：`global:` 只有 `dz_*;`，`local:` 只有
 *      `*;`——新增导出必须走 ADR/契约评审；
 *   2. `api.h` 与 `src/api.cpp` 的 `DZ_API` 函数名集合与归一化签名 == 冻结的 49 个 `dz_*`
 *      （声明与定义必须同时存在、签名一致；新增/删除/改名/改签名即失败。枚举参数/返回为
 *      底层整数、`dz_next_*` 返回 `const dztrader::FrameHeader*`、`dz_schedule_*` 返回
 *      `TimerId`、`dz_db_query_*` 的日期参数为 `int32_t`）；
 *   3. `strategy_base.h` 的全部 `virtual` 声明（虚析构 + 11 个回调，去注释、归一化空白后按
 *      出现顺序）；
 *   4. 引擎入口（**编译期**）：`run_strategy<T>` / `run_bar_strategy<T>` 的函数指针类型、
 *      `Strategy` / `BarStrategy` concept、`sizeof(StrategyBase) == sizeof(void*)`——只取类型，
 *      不 ODR-use，因此不链接任何 C API 符号；
 *   5. 帧号：`dztrader/types.h`（策略可见帧的唯一书写位置）的
 *      `inline constexpr FrameType FRAME_*` 必须精确等于 9 项冻结映射；
 *      `libs/core/.../core_data_type.h`（平台内部帧）做存在性 + 值不变检查，允许追加新帧、
 *      禁止改旧值；两个书写位置的帧名不得重复；
 *   6. 帧 payload 结构：`structs.h` 的 11 个 `DZ_ASSERT_SHM_LAYOUT(Name, { ... });` 与
 *      `core_struct.h` 的 `dztrader::OrderReq` / `dztrader::LogicalPosition` 的字段声明有序表
 *      逐字段一致（宏本身已 static_assert 8 字节对齐/大小为 8 的倍数/无隐式 padding，
 *      字段表冻结即布局冻结）；
 *   7. 布局与帧常量（**编译期**）：`FrameType` 仍是 `int16_t` 别名、11 个 shm 帧结构的
 *      `sizeof`/`alignof`/trivially copyable/standard layout、`TradingSessionTable` 200 字节
 *      布局（保留策略 ID 的冻结断言已迁至 platform 的 `strategy_register_test`，本测试不覆盖）。
 *   8. 公开头 C++20-only（ADR 0101 决策 1/2/3/5）：C 兼容宏（`DZ_BEGIN_C_DECLS`、
 *      `DZ_END_C_DECLS`、`DZ_STATIC_ASSERT`、`DZ_SIZEOF`、`DZ_SIZEOF_PACKED`、
 *      `DZ_PACK_TYPE_BEGIN`、`DZ_PACK_TYPE_END`、`DZ_DECLARE_ALIGNED_STRUCT`）已删且不设
 *      别名；`DZ_API`、`DZ_ASSERT_SHM_LAYOUT`、`DZTRADER_SERIES_ASSERT` 与
 *      `DZTRADER_..._H_` include guard 保留；`extern "C"` 只出现在 `api.h`；
 *      `types.h`/`structs.h`/`error_code.h` 存在、旧头名不存在。
 *
 * 实现方式是**纯文本扫描**（repo_root 定位与 `public_header_coverage_test.cpp` 同款）：
 * 不依赖 git、不依赖 nm/readelf/dumpbin 等外部工具——Windows CI 也要跑，且这些工具看到的
 * 是「构建后的事实」而不是「源头的承诺」。冻结表刻意硬编码而不是从被测头文件生成：
 * 生成式冻结表恒真（把当前值抄一遍），没有捕获变更的能力；这里冻结的是**评审过的快照**。
 *
 * 已知盲区（有意）：本测试不读动态符号表，因此它冻结的是「白名单 + `DZ_API` 声明 + 帧/结构
 * 头文件」这份唯一书写源，而不是链接产物；后者由 ADR 0038 的链接器白名单执行。要发现
 * 「白名单被改坏后仍有人导出非 dz_* 符号」需要平台工具，不在跨平台单测的能力范围内。
 */
#include <gtest/gtest.h>

#include <dztrader/bar_strategy.h>
#include <dztrader/error_code.h>
#include <dztrader/types.h>
#include <dztrader/strategy_base.h>
#include <dztrader/strategy_engine.h>
#include <dztrader/structs.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

// ============================================================
// 被冻结的公开面文件（相对仓库根）
// ============================================================

/// @brief 动态库导出白名单（链接器 version script，ADR 0038 决策 7）
constexpr const char* kExportedSymbolsMap = "libs/strategy_api/exported_symbols.map";
/// @brief C ABI 唯一声明处（49 个 dz_* 函数）
constexpr const char* kCApiHeader = "libs/strategy_api/include/dztrader/api.h";
/// @brief C ABI 实现处（必须与声明一一对应）
constexpr const char* kCApiSource = "libs/strategy_api/src/api.cpp";
/// @brief StrategyBase 回调基类
constexpr const char* kStrategyBaseHeader = "libs/strategy_api/include/dztrader/strategy_base.h";
/// @brief 策略可见帧号的唯一书写位置
constexpr const char* kStrategyDataTypeHeader = "libs/strategy_api/include/dztrader/types.h";
/// @brief 平台内部帧号的唯一书写位置
constexpr const char* kCoreDataTypeHeader = "libs/core/include/dztrader/core/core_data_type.h";
/// @brief 策略可见帧 payload 结构体
constexpr const char* kStrategyStructHeader = "libs/strategy_api/include/dztrader/structs.h";
/// @brief 平台内部帧 payload 结构体（只冻结 BarStrategy 框架用到的两个）
constexpr const char* kCoreStructHeader = "libs/core/include/dztrader/core/core_struct.h";

/// @brief 有意变更公开面时的统一处置提示（#165 AC4 要求失败信息可操作）
constexpr const char* kIntentionalChangeHint =
    "if this public surface change is intentional: update the frame contract / ADR and this "
    "frozen table in the same commit, then explain the change in the PR; otherwise revert it";

/// @brief 平台内部帧的追加规则提示（只允许追加、不允许改旧值）
constexpr const char* kPlatformFrameHint =
    "platform-internal frames may be appended, but existing frame numbers must never change; if "
    "the change is intentional: update the frame contract / ADR and this frozen table in the "
    "same commit, then explain it in the PR";

// ============================================================
// 通用文本工具
// ============================================================

/// @brief 仓库根（测试从 build 目录运行，向上找 .git；写法与 public_header_coverage_test.cpp 一致）
///
/// 不抽公共测试头：这两个测试目标各自独立编译，共享 3 个 15 行 helper 会引入一个新的跨目标
/// 依赖面（头放哪、改谁验证、两个 target 的编译顺序），收益不抵成本；两处都保持"从 .git 向
/// 上找根"这一条唯一口径，写错会在本测试的 ASSERT_FALSE 上直接暴露。
std::filesystem::path repo_root() {
    std::filesystem::path dir = std::filesystem::current_path();
    for (;;) {
        if (std::filesystem::exists(dir / ".git")) {
            return dir;
        }
        if (!dir.has_parent_path() || dir.parent_path() == dir) {
            return std::filesystem::current_path();
        }
        dir = dir.parent_path();
    }
}

/// @brief 读取仓库内文本文件；文件不存在/不可读时返回空串，由调用方断言
std::string read_repo_file(const std::filesystem::path& root, const char* relative_path) {
    std::ifstream stream(root / relative_path, std::ios::binary);
    if (!stream) {
        return {};
    }
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

/// @brief 公开头目录（相对仓库根）
constexpr const char* kPublicIncludeDir = "libs/strategy_api/include";

/// @brief 列出公开头（相对 include 目录、正斜杠、已排序；排除内置第三方单头）
std::vector<std::string> list_public_headers(const std::filesystem::path& root) {
    std::vector<std::string> headers;
    const std::filesystem::path dir = root / kPublicIncludeDir;
    if (!std::filesystem::exists(dir)) {
        return headers;
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(dir)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".h") {
            continue;
        }
        const std::string relative = std::filesystem::relative(entry.path(), dir).generic_string();
        if (relative.rfind("dztrader/third_party/", 0) == 0) {
            continue;  // 内置第三方单头（nlohmann/json.hpp 等）不属公开面
        }
        headers.push_back(relative);
    }
    std::ranges::sort(headers);
    return headers;
}

/// @brief 标识符字符（用于 `DZ_API` / `virtual` 的词边界判断）
bool is_identifier_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

/// @brief 去掉 C/C++ 注释（保留换行，块注释内的行尾不丢失）
std::string strip_comments(std::string_view source) {
    std::string stripped;
    stripped.reserve(source.size());
    bool in_line_comment = false;
    bool in_block_comment = false;
    for (std::size_t i = 0; i < source.size(); ++i) {
        const char c = source[i];
        if (in_line_comment) {
            if (c == '\n') {
                in_line_comment = false;
                stripped.push_back(c);
            }
            continue;
        }
        if (in_block_comment) {
            if (c == '*' && i + 1 < source.size() && source[i + 1] == '/') {
                in_block_comment = false;
                ++i;
            } else if (c == '\n') {
                stripped.push_back(c);
            }
            continue;
        }
        if (c == '/' && i + 1 < source.size() && source[i + 1] == '/') {
            in_line_comment = true;
            ++i;
            continue;
        }
        if (c == '/' && i + 1 < source.size() && source[i + 1] == '*') {
            in_block_comment = true;
            ++i;
            continue;
        }
        stripped.push_back(c);
    }
    return stripped;
}

/// @brief 空白归一化：连续空白折叠为单空格，去掉首尾空白
std::string normalize_space(std::string_view text) {
    std::string normalized;
    normalized.reserve(text.size());
    bool pending_space = false;
    for (const char c : text) {
        if (std::isspace(static_cast<unsigned char>(c)) != 0) {
            pending_space = !normalized.empty();
            continue;
        }
        if (pending_space) {
            normalized.push_back(' ');
            pending_space = false;
        }
        normalized.push_back(c);
    }
    return normalized;
}

/// @brief 把差异列表渲染成多行失败信息（每行缩进两格，便于 gtest 输出阅读）
std::string join_problems(const std::vector<std::string>& problems) {
    std::string joined;
    for (const std::string& problem : problems) {
        joined += "  " + problem + "\n";
    }
    return joined;
}

// ============================================================
// version script 白名单解析（exported_symbols.map）
// ============================================================

/// @brief 链接器 version script 的两段白名单（已去掉注释、花括号与空 token）
struct VersionScriptWhitelist {
    bool global_found = false;                          ///< 存在 `global:` 段
    bool local_found = false;                           ///< 存在 `local:` 段
    std::vector<std::string> global_entries;            ///< `global:` 下的符号模式（不含分号）
    std::vector<std::string> local_entries;             ///< `local:` 下的符号模式（不含分号）
    std::vector<std::string> unknown_sections;          ///< 无法识别的段名（不是 global/local）
    std::vector<std::string> entries_outside_sections;  ///< 出现在任何段之外的条目
};

/// @brief 解析 version script：只认识 `global:` / `local:` 两段与分号结尾的条目
VersionScriptWhitelist parse_version_script(std::string_view source) {
    const std::string text = strip_comments(source);
    VersionScriptWhitelist whitelist;
    enum class Section { None, Global, Local };
    Section section = Section::None;

    std::vector<std::string> tokens;
    std::string token;
    for (const char c : text) {
        if (std::isspace(static_cast<unsigned char>(c)) != 0) {
            if (!token.empty()) {
                tokens.push_back(token);
                token.clear();
            }
            continue;
        }
        token.push_back(c);
    }
    if (!token.empty()) {
        tokens.push_back(token);
    }

    for (std::string current : tokens) {
        // 只由花括号/分号组成的 token（`{`、`}`、`};`、`;`）是结构符号，不是条目
        if (current.find_first_not_of("{};") == std::string::npos) {
            continue;
        }
        if (current.back() == ':') {
            current.pop_back();
            if (current == "global") {
                whitelist.global_found = true;
                section = Section::Global;
            } else if (current == "local") {
                whitelist.local_found = true;
                section = Section::Local;
            } else {
                whitelist.unknown_sections.push_back(current);
                section = Section::None;
            }
            continue;
        }
        if (current.back() == ';') {
            current.pop_back();
        }
        switch (section) {
            case Section::Global:
                whitelist.global_entries.push_back(current);
                break;
            case Section::Local:
                whitelist.local_entries.push_back(current);
                break;
            case Section::None:
                whitelist.entries_outside_sections.push_back(current);
                break;
        }
    }
    return whitelist;
}

/// @brief 把条目列表渲染为 `a, b` 形式（空列表返回 "(none)"）
std::string describe_entries(const std::vector<std::string>& entries) {
    if (entries.empty()) {
        return "(none)";
    }
    std::string described;
    for (const std::string& entry : entries) {
        if (!described.empty()) {
            described += ", ";
        }
        described += entry;
    }
    return described;
}

// ============================================================
// C ABI / StrategyBase / 帧宏 / 结构体解析
// ============================================================

/// @brief 抽取源文本里所有 `DZ_API <返回类型> <函数名>(...)` 的函数名（签名可跨多行）
std::vector<std::string> dz_api_function_names(std::string_view source) {
    const std::string text = strip_comments(source);
    constexpr std::string_view kMarker = "DZ_API";
    std::vector<std::string> names;
    std::size_t pos = text.find(kMarker);
    while (pos != std::string::npos) {
        const std::size_t marker_end = pos + kMarker.size();
        // 排除 `DZ_API_COMPILE_STATIC` 这类同前缀标识符
        if (marker_end < text.size() && is_identifier_char(text[marker_end])) {
            pos = text.find(kMarker, marker_end);
            continue;
        }
        std::size_t cursor = marker_end;
        while (cursor < text.size() && text[cursor] != '(' && text[cursor] != ';' &&
               text[cursor] != '{') {
            ++cursor;
        }
        if (cursor < text.size() && text[cursor] == '(') {
            std::size_t name_end = cursor;
            while (name_end > marker_end &&
                   std::isspace(static_cast<unsigned char>(text[name_end - 1])) != 0) {
                --name_end;
            }
            std::size_t name_begin = name_end;
            while (name_begin > marker_end && is_identifier_char(text[name_begin - 1])) {
                --name_begin;
            }
            names.push_back(text.substr(name_begin, name_end - name_begin));
        }
        pos = text.find(kMarker, marker_end);
    }
    return names;
}

/// @brief 抽取源文本里所有 `DZ_API <返回类型> <函数名>(...)` 的归一化声明（不含结尾 `;`/`{`）
///
/// 与 `dz_api_function_names` 同一份标记扫描，但把整条声明按空白归一化冻结——枚举参数/返回
/// 退回底层整数（`int8_t`/`int32_t`）、`dz_next_*` 返回 `const dztrader::FrameHeader*`、
/// `dz_schedule_*` 返回 `TimerId` 这些 ABI 承诺都落在签名文本里，只冻结函数名看不出来。
std::vector<std::string> dz_api_signatures(std::string_view source) {
    const std::string text = strip_comments(source);
    constexpr std::string_view kMarker = "DZ_API";
    std::vector<std::string> signatures;
    std::size_t pos = text.find(kMarker);
    while (pos != std::string::npos) {
        const std::size_t marker_end = pos + kMarker.size();
        // 排除 `DZ_API_COMPILE_STATIC` 这类同前缀标识符
        if (marker_end < text.size() && is_identifier_char(text[marker_end])) {
            pos = text.find(kMarker, marker_end);
            continue;
        }
        int paren_depth = 0;
        std::size_t cursor = marker_end;
        std::size_t end = std::string::npos;
        while (cursor < text.size()) {
            const char c = text[cursor];
            if (c == '(') {
                ++paren_depth;
            } else if (c == ')') {
                --paren_depth;
            } else if (paren_depth == 0 && (c == ';' || c == '{')) {
                end = cursor;
                break;
            }
            ++cursor;
        }
        const std::size_t open_paren = text.find('(', marker_end);
        if (end != std::string::npos && open_paren != std::string::npos && open_paren < end) {
            const std::string signature =
                normalize_space(std::string_view(text).substr(marker_end, end - marker_end));
            if (!signature.empty()) {
                signatures.push_back(signature);
            }
        }
        pos = text.find(kMarker, marker_end);
    }
    return signatures;
}

/// @brief virtual 声明的结束位置（`= default;` 的分号，或内联函数体的右花括号）
std::size_t virtual_declaration_end(const std::string& text, std::size_t start) {
    int brace_depth = 0;
    for (std::size_t i = start; i < text.size(); ++i) {
        switch (text[i]) {
            case '{':
                ++brace_depth;
                break;
            case '}':
                --brace_depth;
                if (brace_depth == 0) {
                    return i + 1;
                }
                break;
            case ';':
                if (brace_depth == 0) {
                    return i + 1;
                }
                break;
            default:
                break;
        }
    }
    return std::string::npos;
}

/// @brief 抽取头文件里的全部 virtual 声明（去注释、空白归一化，按出现顺序）
std::vector<std::string> virtual_declarations(std::string_view source) {
    const std::string text = strip_comments(source);
    constexpr std::string_view kKeyword = "virtual";
    std::vector<std::string> declarations;
    std::size_t pos = text.find(kKeyword);
    while (pos != std::string::npos) {
        const std::size_t after_keyword = pos + kKeyword.size();
        const bool left_boundary = pos == 0 || !is_identifier_char(text[pos - 1]);
        const bool right_boundary =
            after_keyword >= text.size() || !is_identifier_char(text[after_keyword]);
        if (!left_boundary || !right_boundary) {
            pos = text.find(kKeyword, after_keyword);
            continue;
        }
        const std::size_t end = virtual_declaration_end(text, pos);
        if (end == std::string::npos) {
            break;
        }
        declarations.push_back(normalize_space(text.substr(pos, end - pos)));
        pos = text.find(kKeyword, end);
    }
    return declarations;
}

/// @brief 字段声明归一化：去掉类型名前的 `dztrader::` 限定（所有公开类型都在该命名空间内）
///
/// 头内字段写 `Date date`（命名空间内未限定）还是 `dztrader::Date date` 是同一类型的两
/// 种写法；冻结表只冻结「类型名 + 字段名 + 数组维度」这一语义内容，不把限定方式当契约。
std::string canonical_field(std::string_view field) {
    const std::string normalized = normalize_space(field);
    constexpr std::string_view kNamespace = "dztrader::";
    std::string result;
    std::size_t pos = 0;
    while (pos < normalized.size()) {
        const std::size_t hit = normalized.find(kNamespace, pos);
        if (hit == std::string::npos) {
            result.append(normalized, pos);
            break;
        }
        result.append(normalized, pos, hit - pos);
        pos = hit + kNamespace.size();
    }
    return result;
}

/// @brief 帧常量名→值（只认两个书写头里的 `inline constexpr FrameType FRAME_<NAME> = <value>;`）
///
/// 返回值键统一带 `dztrader::` 前缀（两个头的常量都在 `namespace dztrader` 内），与冻结表
/// 的 `dztrader::FRAME_*` 对齐。
std::vector<std::pair<std::string, int>> parse_frame_constants(std::string_view source) {
    const std::string text = strip_comments(source);
    const std::regex pattern(
        R"(inline\s+constexpr\s+FrameType\s+(FRAME_[A-Z0-9_]+)\s*=\s*(-?[0-9]+)\s*;)");
    std::vector<std::pair<std::string, int>> constants;
    for (std::sregex_iterator it(text.begin(), text.end(), pattern), end; it != end; ++it) {
        constants.emplace_back("dztrader::" + (*it)[1].str(), std::stoi((*it)[2].str()));
    }
    return constants;
}

/// @brief 结构体名 → 字段声明有序表（只认 `DZ_ASSERT_SHM_LAYOUT(Name, { ... });`）
///
/// 假设 payload 是**纯字段声明**（含数组与 `char reserved[N]`）——`DZ_ASSERT_SHM_LAYOUT`
/// 的语义就是 POD 字段集合，嵌套花括号会让该块解析为空，从而在本测试的逐字段比较中立刻暴露
/// （缺失结构体），不会静默通过。宏参数里的结构体名必须是不限定标识符（宏展开用 `##Type`
/// 拼影子结构名），所以结果键统一补上 `dztrader::` 前缀（结构体都在 `namespace dztrader`）。
std::map<std::string, std::vector<std::string>> parse_shm_layout_structs(std::string_view source) {
    const std::string text = strip_comments(source);
    const std::regex pattern(
        R"(DZ_ASSERT_SHM_LAYOUT\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*,\s*\{([^}]*)\}\s*\)\s*;)");
    std::map<std::string, std::vector<std::string>> structs;
    for (std::sregex_iterator it(text.begin(), text.end(), pattern), end; it != end; ++it) {
        std::vector<std::string> fields;
        const std::string body = (*it)[2].str();
        std::size_t field_begin = 0;
        while (field_begin <= body.size()) {
            const std::size_t field_end = body.find(';', field_begin);
            const std::size_t slice_end = field_end == std::string::npos ? body.size() : field_end;
            const std::string field = canonical_field(
                std::string_view(body).substr(field_begin, slice_end - field_begin));
            if (!field.empty()) {
                fields.push_back(field);
            }
            if (field_end == std::string::npos) {
                break;
            }
            field_begin = field_end + 1;
        }
        structs.emplace("dztrader::" + (*it)[1].str(), std::move(fields));
    }
    return structs;
}

/// @brief 普通 `struct Name { ... };` 的顶层字段声明有序表（跳过 static 常量与成员函数体）
///
/// 用于冻结 `types.h` 的共享 POD（`dztrader::TradingSession` / `AuctionWindow` /
/// `TradingSessionTable`）：它们不是 `DZ_ASSERT_SHM_LAYOUT` 结构（布局断言写在头内
/// `static_assert`），字段顺序/类型变化同样是布局变化。字段解析规则同
/// `parse_shm_layout_structs`：按顶层 `;` 切分并归一化空白，类型名去 `dztrader::` 限定。
/// 带默认成员初始化器（如 `= 0`、`= {}`）的声明连同初始化器一起冻结；成员函数体
/// （`valid()`）与 `static constexpr` 常量不是字段，不进字段表（常量单独冻结）。
std::map<std::string, std::vector<std::string>> parse_plain_structs(std::string_view source) {
    const std::string text = strip_comments(source);
    const std::regex pattern(R"(\bstruct\s+([A-Za-z_][A-Za-z0-9_]*)\s*\{)");
    std::map<std::string, std::vector<std::string>> structs;
    for (std::sregex_iterator it(text.begin(), text.end(), pattern), end; it != end; ++it) {
        const std::size_t body_begin = static_cast<std::size_t>((*it).position()) + (*it).length();
        int depth = 1;
        std::size_t body_end = body_begin;
        for (; body_end < text.size(); ++body_end) {
            if (text[body_end] == '{') {
                ++depth;
            } else if (text[body_end] == '}') {
                --depth;
                if (depth == 0) {
                    break;
                }
            }
        }
        if (body_end >= text.size()) {
            continue;
        }
        const std::string_view body(text.data() + body_begin, body_end - body_begin);
        std::vector<std::string> fields;
        std::string current;
        int inner_depth = 0;
        for (std::size_t k = 0; k < body.size(); ++k) {
            const char c = body[k];
            if (inner_depth == 0 && c == '{') {
                if (current.find('(') != std::string::npos) {
                    // 成员函数体（如 valid()）：跳到配对的右花括号，整条声明不入字段表
                    int function_depth = 0;
                    for (; k < body.size(); ++k) {
                        if (body[k] == '{') {
                            ++function_depth;
                        } else if (body[k] == '}') {
                            --function_depth;
                            if (function_depth == 0) {
                                break;
                            }
                        }
                    }
                    current.clear();
                    continue;
                }
                current.push_back(c);
                ++inner_depth;
                continue;
            }
            if (inner_depth > 0) {
                current.push_back(c);
                if (c == '}') {
                    --inner_depth;
                }
                continue;
            }
            if (c == ';') {
                const std::string declaration = normalize_space(current);
                current.clear();
                const bool is_constant_or_alias = declaration.rfind("static ", 0) == 0 ||
                                                  declaration.rfind("using ", 0) == 0 ||
                                                  declaration.rfind("typedef ", 0) == 0;
                if (!declaration.empty() && !is_constant_or_alias) {
                    fields.push_back(canonical_field(declaration));
                }
                continue;
            }
            current.push_back(c);
        }
        structs.emplace("dztrader::" + (*it)[1].str(), std::move(fields));
    }
    return structs;
}

/// @brief 枚举值条目（名字 + 数值文本；数值保持源码文本，`*` 等非数字形态会自然不匹配冻结值）
struct ParsedEnumValue {
    std::string name;
    std::string value;
};

/// @brief `enum class Name : <underlying> { ... };` 的解析结果
struct ParsedEnumClass {
    bool found = false;
    bool well_formed = true;
    std::string underlying;
    std::vector<ParsedEnumValue> values;
};

/// @brief 解析指定闭集枚举的底层类型与全部枚举值（按源码顺序）
ParsedEnumClass parse_enum_class(std::string_view source, std::string_view enum_name) {
    const std::string text = strip_comments(source);
    const std::regex pattern("enum\\s+class\\s+" + std::string(enum_name) +
                             "\\s*:\\s*([A-Za-z0-9_:]+)\\s*\\{([^}]*)\\}");
    std::smatch match;
    ParsedEnumClass result;
    if (!std::regex_search(text, match, pattern)) {
        return result;
    }
    result.found = true;
    result.underlying = match[1].str();
    const std::string body = match[2].str();
    std::size_t entry_begin = 0;
    while (entry_begin <= body.size()) {
        const std::size_t comma = body.find(',', entry_begin);
        const std::size_t entry_end = comma == std::string::npos ? body.size() : comma;
        const std::string entry =
            normalize_space(std::string_view(body).substr(entry_begin, entry_end - entry_begin));
        if (!entry.empty()) {
            const std::size_t equals = entry.find('=');
            if (equals == std::string::npos) {
                result.well_formed = false;
                result.values.push_back({entry, {}});
            } else {
                result.values.push_back({normalize_space(entry.substr(0, equals)),
                                         normalize_space(entry.substr(equals + 1))});
            }
        }
        if (comma == std::string::npos) {
            break;
        }
        entry_begin = comma + 1;
    }
    return result;
}

// ============================================================
// 冻结表
// ============================================================

/// @brief 冻结的 C ABI 函数名（49 个 `dz_*`，排序后便于比对；来源 = api.h / api.cpp）
///
/// 最近一次变更（#649）：删除旧「按路径打开」`dz_db_open(path)` 与「默认库」入口
/// `dz_db_open_default`，临时名 `dz_db_open_lazy` 更名为无参的 `dz_db_open`（ADR 0074
/// 决策 1：公开面只剩一个数据库打开入口）——本表因此减二。
constexpr const char* kFrozenCApiFunctions[] = {
    "dz_cancel_order",
    "dz_db_close",
    "dz_db_open",
    "dz_db_query_bar",
    "dz_db_query_instruments",
    "dz_db_query_order",
    "dz_db_query_position",
    "dz_db_query_trade",
    "dz_db_query_trading_account",
    "dz_db_query_trading_sessions",
    "dz_errcode",
    "dz_errmsg",
    "dz_errstr",
    "dz_init",
    "dz_next_event",
    "dz_next_md",
    "dz_notify_ui",
    "dz_output_ui",
    "dz_place_order",
    "dz_query_account_status",
    "dz_release",
    "dz_resultset_close",
    "dz_resultset_column_count",
    "dz_resultset_column_name",
    "dz_resultset_column_type",
    "dz_resultset_get_bool",
    "dz_resultset_get_float64",
    "dz_resultset_get_int64",
    "dz_resultset_get_string",
    "dz_resultset_is_null",
    "dz_resultset_next",
    "dz_resultset_status",
    "dz_schedule_after",
    "dz_schedule_at",
    "dz_schedule_cancel",
    "dz_schedule_cancel_all",
    "dz_schedule_daily",
    "dz_schedule_every",
    "dz_set_logical_position",
    "dz_strategy_home",
    "dz_strategy_id",
    "dz_subscribe",
    "dz_unsubscribe",
    "dz_version_major",
    "dz_version_minor",
    "dz_version_patch",
    "dz_version_string",
    "dz_wait",
    "dz_wakeup",
};

/// @brief 冻结的 C ABI 归一化签名（49 条，与 `kFrozenCApiFunctions` 同集合；来源 = api.h）
///
/// 枚举参数/返回一律退回底层整数（`int8_t`/`int32_t`）、`dz_next_*` 返回
/// `const dztrader::FrameHeader*`、`dz_schedule_*` 返回 `dztrader::TimerId`、
/// `dz_db_query_*` 的日期参数是 `int32_t`（ADR 0101 决策 2：函数名/调用约定/原始标量不变）。
/// 归一化规则与 `dz_api_signatures()` 一致：去注释、连续空白折叠为单空格、不含结尾 `;`/`{`。
/// `api.h` 声明与 `api.cpp` 定义必须归一化后完全一致（只冻结名字看不出枚举参数退回整数）。
constexpr const char* kFrozenCApiSignatures[] = {
    "dztrader::Context* dz_init(void)",
    "void dz_release(dztrader::Context* ctx)",
    "void dz_wait(dztrader::Context* ctx)",
    "const dztrader::FrameHeader* dz_next_event(dztrader::Context* ctx)",
    "const dztrader::FrameHeader* dz_next_md(dztrader::Context* ctx)",
    "void dz_wakeup(dztrader::Context* ctx)",
    "dztrader::TimerId dz_schedule_after(dztrader::Context* ctx, int32_t delay_ms)",
    "dztrader::TimerId dz_schedule_every(dztrader::Context* ctx, int32_t delay_ms)",
    "dztrader::TimerId dz_schedule_at(dztrader::Context* ctx, int32_t time_of_day_ms)",
    "dztrader::TimerId dz_schedule_daily(dztrader::Context* ctx, int32_t time_of_day_ms)",
    "bool dz_schedule_cancel(dztrader::Context* ctx, dztrader::TimerId timer_id)",
    "bool dz_schedule_cancel_all(dztrader::Context* ctx)",
    "const char* dz_strategy_home(dztrader::Context* ctx)",
    "const char* dz_strategy_id(dztrader::Context* ctx)",
    "dztrader::OrderId dz_place_order(dztrader::Context* ctx, const char* account_id, const char* "
    "instrument_id, int8_t direction, int8_t price_type, double price, int32_t volume, int8_t "
    "position_effect)",
    "bool dz_cancel_order(dztrader::Context* ctx, const char* account_id, dztrader::OrderId "
    "order_id)",
    "bool dz_subscribe(dztrader::Context* ctx, const char* const instruments[], uint32_t count, "
    "bool replace_previous)",
    "bool dz_unsubscribe(dztrader::Context* ctx, const char* const instruments[], uint32_t count)",
    "bool dz_set_logical_position(dztrader::Context* ctx, const char* account_id, const char* "
    "instrument_id, int64_t net_volume)",
    "bool dz_query_account_status(dztrader::Context* ctx, const char* account_id)",
    "bool dz_notify_ui(dztrader::Context* ctx, int8_t level, const char* message, bool popup)",
    "bool dz_output_ui(dztrader::Context* ctx, const char* data)",
    "dztrader::Database* dz_db_open(void)",
    "bool dz_db_close(dztrader::Database* db)",
    "bool dz_resultset_next(dztrader::ResultSet* rs)",
    "int8_t dz_resultset_column_type(dztrader::ResultSet* rs, uint32_t index)",
    "bool dz_resultset_is_null(dztrader::ResultSet* rs, uint32_t index)",
    "int64_t dz_resultset_get_int64(dztrader::ResultSet* rs, uint32_t index)",
    "double dz_resultset_get_float64(dztrader::ResultSet* rs, uint32_t index)",
    "const char* dz_resultset_get_string(dztrader::ResultSet* rs, uint32_t index)",
    "bool dz_resultset_get_bool(dztrader::ResultSet* rs, uint32_t index)",
    "void dz_resultset_close(dztrader::ResultSet* rs)",
    "int32_t dz_resultset_status(dztrader::ResultSet* rs)",
    "uint32_t dz_resultset_column_count(dztrader::ResultSet* rs)",
    "const char* dz_resultset_column_name(dztrader::ResultSet* rs, uint32_t index)",
    "dztrader::ResultSet* dz_db_query_order(dztrader::Database* db, const char* account_id, const "
    "char* instrument_id, int32_t date)",
    "dztrader::ResultSet* dz_db_query_trade(dztrader::Database* db, const char* account_id, const "
    "char* instrument_id, int32_t date)",
    "dztrader::ResultSet* dz_db_query_position(dztrader::Database* db, const char* account_id, "
    "const char* instrument_id, int32_t date)",
    "dztrader::ResultSet* dz_db_query_trading_account(dztrader::Database* db, const char* "
    "account_id, int32_t date)",
    "dztrader::ResultSet* dz_db_query_bar(dztrader::Database* db, const char* instrument_id, "
    "int32_t bar_period, int8_t adjust_type, int32_t start_date, int32_t end_date)",
    "dztrader::ResultSet* dz_db_query_instruments(dztrader::Database* db, const char* "
    "instrument_id, const char* fields)",
    "int32_t dz_db_query_trading_sessions(dztrader::Database* db, const char* product_id, const "
    "char* exchange_id, dztrader::TradingSessionTable* out)",
    "int32_t dz_errcode(void)",
    "const char* dz_errstr(int32_t errcode)",
    "const char* dz_errmsg(void)",
    "int32_t dz_version_major(void)",
    "int32_t dz_version_minor(void)",
    "int32_t dz_version_patch(void)",
    "const char* dz_version_string(void)",
};

/// @brief 冻结的 StrategyBase virtual 声明（虚析构 + 11 个回调，按出现顺序）
///
/// 归一化规则与 `virtual_declarations()` 一致：去注释、连续空白折叠为单空格。内联空实现的
/// 函数体也一并冻结——默认实现同样是基类承诺的一部分（例如 on_start 的 `(void)ctx;`）。
constexpr const char* kFrozenStrategyBaseVirtuals[] = {
    "virtual ~StrategyBase() = default;",
    "virtual void on_start(dztrader::Context* ctx) { (void)ctx; }",
    "virtual void on_stop() {}",
    "virtual void on_tick(const dztrader::Tick& tick) { (void)tick; }",
    "virtual void on_trade_report(const dztrader::TradeReport& trade_report) { (void)trade_report; "
    "}",
    "virtual void on_order_report(const dztrader::OrderReport& order_report) { (void)order_report; "
    "}",
    "virtual void on_position_info(const dztrader::PositionInfo& position_info) { "
    "(void)position_info; }",
    "virtual void on_trading_account(const dztrader::TradingAccount& account) { (void)account; }",
    "virtual void on_schedule(const dztrader::ScheduleEvent& timer_event) { (void)timer_event; }",
    "virtual void on_ui_input(std::string_view data) { (void)data; }",
    "virtual void on_account_status(const dztrader::AccountStatus& status) { (void)status; }",
    "virtual void on_error(dztrader::ErrorCode errcode, std::string_view message) { (void)errcode; "
    "(void)message; }",
};

/// @brief 冻结的策略可见帧号（唯一书写位置 = dztrader/types.h，精确相等）
constexpr std::pair<std::string_view, int> kFrozenStrategyFrames[] = {
    {"dztrader::FRAME_SHUTDOWN", 24},         {"dztrader::FRAME_TICK", 64},
    {"dztrader::FRAME_ORDER_REPORT", 1002},   {"dztrader::FRAME_TRADE_REPORT", 1003},
    {"dztrader::FRAME_POSITION_INFO", 1004},  {"dztrader::FRAME_TRADING_ACCOUNT", 1005},
    {"dztrader::FRAME_ACCOUNT_STATUS", 1012}, {"dztrader::FRAME_UI_INPUT", 2000},
    {"dztrader::FRAME_SCHEDULE", 2003},
};

/// @brief 冻结的平台内部帧号（唯一书写位置 = core_data_type.h）
///
/// 平台内部帧允许**追加**（新帧取段内下一个空闲号），因此本表只做存在性 + 值不变检查：
/// 新增帧不会让测试红，改旧值/删除旧帧会失败。BarStrategy 框架直接依赖 32/33/1024 三个，
/// 但整张表一起冻结，避免「只保护自己用到的」留下静默改号空间。
constexpr std::pair<std::string_view, int> kFrozenCoreFrames[] = {
    {"dztrader::FRAME_INVALID_FILL", 0},
    {"dztrader::FRAME_PRELOAD_EVENT_SHM", 1},
    {"dztrader::FRAME_PRELOAD_MD_SHM", 2},
    {"dztrader::FRAME_UPDATE_SHM_EVENT_SUBSCRIBER", 3},
    {"dztrader::FRAME_UPDATE_SHM_MD_SUBSCRIBER", 4},
    {"dztrader::FRAME_SET_EVENT_SHM_CONFIG", 5},
    {"dztrader::FRAME_RTN_EVENT_SHM_CONFIG", 6},
    {"dztrader::FRAME_SET_MD_SHM_CONFIG", 7},
    {"dztrader::FRAME_RTN_MD_SHM_CONFIG", 8},
    {"dztrader::FRAME_SET_LOG_CONFIG", 9},
    {"dztrader::FRAME_FLUSH_LOG", 10},
    {"dztrader::FRAME_RTN_LOG_CONFIG", 11},
    {"dztrader::FRAME_NOTIFY_UI", 12},
    {"dztrader::FRAME_QUERY_FULL_SNAPSHOT", 13},
    {"dztrader::FRAME_REQUEST_PROCESS_CONTROL", 14},
    {"dztrader::FRAME_RTN_PROCESS_STATUS", 15},
    {"dztrader::FRAME_SET_PROCESS_CONFIG", 16},
    {"dztrader::FRAME_RTN_PROCESS_CONFIG", 17},
    {"dztrader::FRAME_SET_AUTO_LOGIN", 18},
    {"dztrader::FRAME_RTN_AUTO_LOGIN", 19},
    {"dztrader::FRAME_RTN_PROGRESS", 20},
    {"dztrader::FRAME_RTN_SYSMON_SNAPSHOT", 25},
    {"dztrader::FRAME_SET_SYSMON_CONFIG", 26},
    {"dztrader::FRAME_RTN_SYSMON_CONFIG", 27},
    {"dztrader::FRAME_QUERY_SYSMON_CLOCK", 28},
    {"dztrader::FRAME_SET_LOGICAL_POSITION", 32},
    {"dztrader::FRAME_OUTPUT_UI", 33},
    {"dztrader::FRAME_SET_MD_CONFIG", 65},
    {"dztrader::FRAME_RTN_MD_CONFIG", 66},
    {"dztrader::FRAME_RTN_MD_STATUS", 67},
    {"dztrader::FRAME_REQUEST_MD_CONNECT", 68},
    {"dztrader::FRAME_REQUEST_MD_DISCONNECT", 69},
    {"dztrader::FRAME_REQUEST_MD_SUBSCRIBE", 70},
    {"dztrader::FRAME_QUERY_MD_SUBSCRIPTIONS", 71},
    {"dztrader::FRAME_RTN_MD_SUBSCRIPTIONS", 72},
    {"dztrader::FRAME_REQUEST_MD_READER_REGISTER", 73},
    {"dztrader::FRAME_REQUEST_MD_READER_UNREGISTER", 74},
    {"dztrader::FRAME_RTN_MD_READER_REGISTER", 75},
    {"dztrader::FRAME_RTN_MD_READER_UNREGISTER", 76},
    {"dztrader::FRAME_NOTIFY_MD_STARTED", 1000},
    {"dztrader::FRAME_NOTIFY_MD_STOPPED", 1001},
    {"dztrader::FRAME_TD_ORDER_REQ", 1024},
    {"dztrader::FRAME_TD_ORDER_CANCEL_REQ", 1025},
    {"dztrader::FRAME_TD_REQ_MODIFY_CONFIG", 1026},
    {"dztrader::FRAME_TD_CONNECT", 1027},
    {"dztrader::FRAME_TD_DISCONNECT", 1028},
    {"dztrader::FRAME_TD_RTN_CONFIG", 1029},
    {"dztrader::FRAME_TD_RTN_STATUS", 1030},
    {"dztrader::FRAME_NOTIFY_TD_STARTED", 1031},
    {"dztrader::FRAME_NOTIFY_TD_STOPPED", 1032},
    {"dztrader::FRAME_NOTIFY_TD_CONNECTED", 1033},
    {"dztrader::FRAME_NOTIFY_TD_DISCONNECTED", 1034},
    {"dztrader::FRAME_TD_QUERY_ACCOUNT_STATUS", 1035},
    {"dztrader::FRAME_TD_RISK_REJECT", 1037},
    {"dztrader::FRAME_TD_TRANSFER_REQ", 1038},
    {"dztrader::FRAME_TD_TRANSFER_RSP", 1039},
    {"dztrader::FRAME_TD_TRANSFER_RTN", 1040},
    {"dztrader::FRAME_TD_PASSWORD_UPDATE_REQ", 1041},
    {"dztrader::FRAME_TD_PASSWORD_UPDATE_RSP", 1042},
    {"dztrader::FRAME_TD_REFRESH_REQ", 1043},
    {"dztrader::FRAME_TD_BATCH_CANCEL_REQ", 1044},
    {"dztrader::FRAME_TD_BATCH_CANCEL_RSP", 1045},
    {"dztrader::FRAME_TD_BANK_BALANCE_REQ", 1046},
    {"dztrader::FRAME_TD_BANK_BALANCE_RSP", 1047},
};

/// @brief 冻结的结构体字段表（名称 + 字段声明有序列表）
struct FrozenStruct {
    std::string_view name;
    std::vector<std::string_view> fields;
};

/// @brief 冻结的策略可见帧 payload 结构（唯一书写位置 = dztrader/structs.h）
///
/// `DZ_ASSERT_SHM_LAYOUT` 已 static_assert：8 字节对齐、大小为 8 的倍数、无隐式 padding。
/// 因此字段声明有序表相等 == 布局相等（包含 `reserved` 占位字段与数组长度）。
const FrozenStruct kFrozenStrategyStructs[] = {
    {"dztrader::Tick",
     {
         "InstrumentId instrument_id",
         "Date date",
         "Time time",
         "double last_price",
         "Volume volume",
         "Subseconds subseconds",
         "LargeVolume open_interest",
         "double turnover",
         "double pre_close_price",
         "double open_price",
         "double highest_price",
         "double lowest_price",
         "double upper_limit_price",
         "double lower_limit_price",
         "double bid_price[5]",
         "double ask_price[5]",
         "Volume bid_volume[5]",
         "Volume ask_volume[5]",
     }},
    {"dztrader::OrderReport",
     {
         "OrderId order_id",
         "StrategyId strategy_id",
         "InstrumentId instrument_id",
         "Direction direction",
         "PriceType price_type",
         "PositionEffect position_effect",
         "OrderStatus status",
         "char reserved[4]",
         "double price",
         "double avg_price",
         "Volume volume",
         "Volume volume_traded",
         "Date date",
         "Time time",
         "AccountId account_id",
         "ExchangeId exchange_id",
         "OrderRemark remark",
         "uint64_t seq",
     }},
    {"dztrader::TradeReport",
     {
         "OrderId order_id",
         "StrategyId strategy_id",
         "InstrumentId instrument_id",
         "double price",
         "Volume volume",
         "Direction direction",
         "PositionEffect position_effect",
         "char reserved[2]",
         "Date date",
         "Time time",
         "AccountId account_id",
         "ExchangeId exchange_id",
         "TradeId trade_id",
         "uint64_t seq",
     }},
    {"dztrader::PositionInfo",
     {
         "InstrumentId instrument_id",
         "ExchangeId exchange_id",
         "AccountId account_id",
         "LargeVolume volume",
         "LargeVolume frozen_volume",
         "double price",
         "double open_price",
         "LargeVolume yd_volume",
         "LargeVolume today_volume",
         "Date date",
         "Direction direction",
         "char reserved[3]",
         "uint64_t seq",
     }},
    {"dztrader::TradingAccount",
     {
         "AccountId account_id",
         "double balance",
         "double available",
         "double frozen",
         "double commission",
         "double margin",
         "double withdraw_quota",
         "double deposit",
         "double withdraw",
         "Date date",
         "char reserved[4]",
         "uint64_t seq",
     }},
    {"dztrader::FrameHeader",
     {
         "uint32_t frame_size",
         "FrameType frame_type",
         "char reserved[2]",
     }},
    {"dztrader::ExtInstFrameHeader",
     {
         "InstanceId instance_id",
         "uint32_t data_size",
         "char reserved[4]",
     }},
    {"dztrader::ExtFrameHeader",
     {
         "uint32_t data_size",
         "char reserved[4]",
     }},
    {"dztrader::ShmPreload",
     {
         "uint64_t bytes",
         "uint32_t pages",
         "uint32_t reserved",
     }},
    {"dztrader::ScheduleEvent",
     {
         "TimerId timer_id",
     }},
    {"dztrader::AccountStatus",
     {
         "AccountId account_id",
         "InstanceId gateway_name",
         "Date date",
         "AccountState state",
         "char reserved[3]",
     }},
};

/// @brief 冻结的平台内部帧 payload 结构（只冻结 BarStrategy 框架直接读写的两个）
///
/// 平台内部帧结构允许随功能追加（例如 dztrader::OrderCancelReq 的后续字段），因此这里只冻结与
/// 策略框架有直接数据交换的 `dztrader::LogicalPosition`（SET_LOGICAL_POSITION 上报）与
/// `dztrader::OrderReq`（TD_ORDER_REQ 下单）——它们的布局变化会静默改掉策略发出的帧语义。
const FrozenStruct kFrozenCoreStructs[] = {
    {"dztrader::OrderReq",
     {
         "OrderId order_id",
         "StrategyId strategy_id",
         "AccountId account_id",
         "InstrumentId instrument_id",
         "OrderRemark remark",
         "double price",
         "Volume volume",
         "Direction direction",
         "PriceType price_type",
         "PositionEffect position_effect",
         "char reserved[1]",
     }},
    {"dztrader::LogicalPosition",
     {
         "AccountId account_id",
         "InstrumentId instrument_id",
         "StrategyId strategy_id",
         "LargeVolume net_volume",
     }},
};

// ============================================================
// 引擎入口的编译期探针（#165 AC4 第 4 项）
// ============================================================

/// @brief 满足 dztrader::Strategy 的最小策略（只有必选回调 on_start）
struct ProbeStrategy {
    void on_start(dztrader::Context* ctx) { (void)ctx; }
};

/// @brief 满足 dztrader::BarStrategy 的探针策略（六个 B 回调全实现，均为空操作）
struct ProbeBarStrategy {
    void on_init(dztrader::InstrumentContext& ctx) { (void)ctx; }
    void on_bar_open(dztrader::InstrumentContext& ctx) { (void)ctx; }
    void on_bar_update(dztrader::InstrumentContext& ctx) { (void)ctx; }
    void on_bar_close(dztrader::InstrumentContext& ctx) { (void)ctx; }
    void on_params_update(dztrader::InstrumentContext& ctx) { (void)ctx; }
    void on_destroy(dztrader::InstrumentContext& ctx) { (void)ctx; }
};

// ============================================================
// 测试用比较 helper（先定义后使用；测试主体只留断言）
// ============================================================

/// @brief C ABI 集合比较：frozen 中缺失 / actual 中多出都记一条问题
void append_c_api_diff(std::vector<std::string>& problems,
                       const char* file,
                       const std::set<std::string>& frozen,
                       const std::set<std::string>& actual) {
    for (const std::string& name : frozen) {
        if (!actual.contains(name)) {
            problems.push_back("missing " + std::string(file) + ": " + name);
        }
    }
    for (const std::string& name : actual) {
        if (!frozen.contains(name)) {
            problems.push_back("unexpected " + std::string(file) + ": " + name +
                               " (not in the frozen C ABI list)");
        }
    }
}

/// @brief C ABI 签名集合比较：冻结签名缺失 / 实际签名多出都记一条问题（归一化文本比对）
void append_c_api_signature_diff(std::vector<std::string>& problems,
                                 const char* file,
                                 const std::set<std::string>& frozen,
                                 const std::set<std::string>& actual) {
    for (const std::string& signature : frozen) {
        if (!actual.contains(signature)) {
            problems.push_back("missing " + std::string(file) + ": " + signature);
        }
    }
    for (const std::string& signature : actual) {
        if (!frozen.contains(signature)) {
            problems.push_back("unexpected " + std::string(file) + ": " + signature +
                               " (not in the frozen C ABI signature list)");
        }
    }
}

/// @brief 把冻结的帧号数组转成 `name -> value` 映射
template <std::size_t N>
std::map<std::string, int> frozen_frame_map(const std::pair<std::string_view, int> (&frames)[N]) {
    std::map<std::string, int> map;
    for (const auto& [name, value] : frames) {
        map.emplace(name, value);
    }
    return map;
}

/// @brief 把解析出的帧常量数组转成 `name -> value` 映射
std::map<std::string, int> to_frame_map(const std::vector<std::pair<std::string, int>>& constants) {
    std::map<std::string, int> map;
    for (const auto& [name, value] : constants) {
        map.emplace(name, value);
    }
    return map;
}

/// @brief 帧号精确比较：缺项 / 改值 / 新增都算失败（策略可见帧表必须一字不差）
void append_frame_diff_exact(std::vector<std::string>& problems,
                             const std::map<std::string, int>& expected,
                             const std::map<std::string, int>& actual) {
    for (const auto& [name, value] : expected) {
        const auto it = actual.find(name);
        if (it == actual.end()) {
            problems.push_back("missing `" + name + "` (frozen value " + std::to_string(value) +
                               ")");
        } else if (it->second != value) {
            problems.push_back("changed `" + name + "` expected=" + std::to_string(value) +
                               " actual=" + std::to_string(it->second));
        }
    }
    for (const auto& [name, value] : actual) {
        if (!expected.contains(name)) {
            problems.push_back("unexpected `" + name + "`=" + std::to_string(value) +
                               " (new strategy-visible frame needs contract review)");
        }
    }
}

/// @brief 帧号存在性 + 值比较：允许新增（平台内部帧追加），缺项 / 改值失败
void append_frame_diff_existing(std::vector<std::string>& problems,
                                const std::map<std::string, int>& expected,
                                const std::map<std::string, int>& actual) {
    for (const auto& [name, value] : expected) {
        const auto it = actual.find(name);
        if (it == actual.end()) {
            problems.push_back("missing `" + name + "` (frozen value " + std::to_string(value) +
                               ")");
        } else if (it->second != value) {
            problems.push_back("changed `" + name + "` expected=" + std::to_string(value) +
                               " actual=" + std::to_string(it->second));
        }
    }
}

/// @brief 结构体字段表逐字段比较：结构体缺失 / 字段数量 / 字段序号内容都记一条问题
void append_struct_diff(std::vector<std::string>& problems,
                        const char* file,
                        const FrozenStruct& frozen,
                        const std::map<std::string, std::vector<std::string>>& actual_structs) {
    const auto it = actual_structs.find(std::string(frozen.name));
    if (it == actual_structs.end()) {
        problems.push_back("missing struct `" + std::string(frozen.name) + "` in " + file);
        return;
    }
    const std::vector<std::string>& actual = it->second;
    if (actual.size() != frozen.fields.size()) {
        problems.push_back("struct `" + std::string(frozen.name) +
                           "` field count expected=" + std::to_string(frozen.fields.size()) +
                           " actual=" + std::to_string(actual.size()));
    }
    const std::size_t common = std::min(actual.size(), frozen.fields.size());
    for (std::size_t i = 0; i < common; ++i) {
        if (actual[i] != frozen.fields[i]) {
            problems.push_back("struct `" + std::string(frozen.name) + "` field[" +
                               std::to_string(i) + "] expected=`" + std::string(frozen.fields[i]) +
                               "` actual=`" + actual[i] + "`");
        }
    }
    for (std::size_t i = common; i < frozen.fields.size(); ++i) {
        problems.push_back("struct `" + std::string(frozen.name) + "` missing field[" +
                           std::to_string(i) + "] `" + std::string(frozen.fields[i]) + "`");
    }
    for (std::size_t i = common; i < actual.size(); ++i) {
        problems.push_back("struct `" + std::string(frozen.name) + "` unexpected field[" +
                           std::to_string(i) + "] `" + actual[i] + "`");
    }
}

// ============================================================
// 测试
// ============================================================

/// @brief 冻结的闭集枚举（名字 + 底层类型 + 全部枚举值）
struct FrozenEnumValue {
    std::string_view name;
    std::string_view value;
};
struct FrozenEnum {
    std::string_view name;
    std::string_view underlying;
    std::vector<FrozenEnumValue> values;
};

/// @brief 冻结的交易小节闭集枚举（types.h，ADR 0101 决策 6）
const FrozenEnum kFrozenTradingSessionEnums[] = {
    {"AuctionKind", "int32_t", {{"Open", "0"}, {"Close", "1"}}},
    {"TradingSessionQueryStatus",
     "int32_t",
     {{"Loaded", "0"}, {"Missing", "1"}, {"Invalid", "2"}, {"SourceUnavailable", "3"}}},
};

/// @brief 闭集枚举比较：底层类型 / 值数量 / 每项名字与数值都记一条问题
void append_enum_diff(std::vector<std::string>& problems,
                      const char* file,
                      const FrozenEnum& frozen,
                      std::string_view source) {
    const ParsedEnumClass actual = parse_enum_class(source, frozen.name);
    if (!actual.found) {
        problems.push_back("missing enum `enum class " + std::string(frozen.name) + " : " +
                           std::string(frozen.underlying) + " { ... }` in " + file);
        return;
    }
    if (actual.underlying != frozen.underlying) {
        problems.push_back("enum `" + std::string(frozen.name) + "` underlying type expected=`" +
                           std::string(frozen.underlying) + "` actual=`" + actual.underlying + "`");
    }
    if (!actual.well_formed || actual.values.size() != frozen.values.size()) {
        problems.push_back("enum `" + std::string(frozen.name) +
                           "` value count expected=" + std::to_string(frozen.values.size()) +
                           " actual=" + std::to_string(actual.values.size()));
    }
    const std::size_t common = std::min(actual.values.size(), frozen.values.size());
    for (std::size_t i = 0; i < common; ++i) {
        if (actual.values[i].name != frozen.values[i].name ||
            actual.values[i].value != frozen.values[i].value) {
            problems.push_back("enum `" + std::string(frozen.name) + "` value[" +
                               std::to_string(i) + "] expected=`" +
                               std::string(frozen.values[i].name) + " = " +
                               std::string(frozen.values[i].value) + "` actual=`" +
                               actual.values[i].name + " = " + actual.values[i].value + "`");
        }
    }
    for (std::size_t i = common; i < frozen.values.size(); ++i) {
        problems.push_back("enum `" + std::string(frozen.name) + "` missing value[" +
                           std::to_string(i) + "] `" + std::string(frozen.values[i].name) + " = " +
                           std::string(frozen.values[i].value) + "`");
    }
    for (std::size_t i = common; i < actual.values.size(); ++i) {
        problems.push_back("enum `" + std::string(frozen.name) + "` unexpected value[" +
                           std::to_string(i) + "] `" + actual.values[i].name + " = " +
                           actual.values[i].value + "`");
    }
}

/// @brief 冻结的交易小节共享 POD（#627 起；#1336 上提为顶层 dztrader:: 共享类型）
constexpr const char* kFrozenTradingSessionFields[] = {
    "int32_t begin_sec",
    "int32_t end_sec",
};
constexpr const char* kFrozenAuctionWindowFields[] = {
    "AuctionKind kind",
    "int32_t session_index",
    "int32_t begin_sec",
    "int32_t end_sec",
};
constexpr const char* kFrozenTradingSessionTableFields[] = {
    "int32_t session_count = 0",
    "int32_t auction_count = 0",
    "TradingSession sessions[MAX_SESSIONS] = {}",
    "AuctionWindow auctions[MAX_AUCTIONS] = {}",
};

/// @brief 共享类型布局编译期冻结：TradingSessionTable 200 字节 / 4 对齐 / POD 不变量
static_assert(sizeof(dztrader::TradingSession) == 8, "TradingSession layout changed");
static_assert(sizeof(dztrader::AuctionWindow) == 16, "AuctionWindow layout changed");
static_assert(sizeof(dztrader::TradingSessionTable) == 200,
              "TradingSessionTable must stay 200 bytes (ADR 0031/0101)");
static_assert(alignof(dztrader::TradingSessionTable) == 4, "TradingSessionTable alignment changed");
static_assert(std::is_trivially_copyable_v<dztrader::TradingSessionTable>,
              "TradingSessionTable must stay trivially copyable");
static_assert(std::is_standard_layout_v<dztrader::TradingSessionTable>,
              "TradingSessionTable must stay standard layout");

/// @brief 交易小节共享面冻结：字段序 + 容量常量 + 闭集枚举（底层类型与数值）
///
/// `TradingSession*` 五类型是 top-level `dztrader::` 共享类型（types.h，ADR 0101 决策 6）：
/// 导出符号白名单只冻结函数名，POD 布局与常量/枚举值是调用方按编译期布局与常量比较的 ABI
/// 面，因此单独冻结。新增/调整这些类型必须先走 ADR（#627 的记录见 ADR 0072）。
TEST(PublicSurfaceInvariants, TradingSessionCApiSurfaceIsFrozen) {
    const std::filesystem::path root = repo_root();
    const std::string header_text = read_repo_file(root, kStrategyDataTypeHeader);
    ASSERT_FALSE(header_text.empty())
        << "cannot read " << kStrategyDataTypeHeader << " under " << root.generic_string();

    const auto structs = parse_plain_structs(header_text);
    const std::map<std::string, std::vector<std::string>> expected{
        {"dztrader::TradingSession",
         {std::begin(kFrozenTradingSessionFields), std::end(kFrozenTradingSessionFields)}},
        {"dztrader::AuctionWindow",
         {std::begin(kFrozenAuctionWindowFields), std::end(kFrozenAuctionWindowFields)}},
        {"dztrader::TradingSessionTable",
         {std::begin(kFrozenTradingSessionTableFields),
          std::end(kFrozenTradingSessionTableFields)}},
    };
    std::vector<std::string> problems;
    for (const auto& [name, fields] : expected) {
        const auto found = structs.find(name);
        if (found == structs.end()) {
            problems.push_back("missing POD `" + name + "` (parser expects `struct " + name +
                               " { ... };` in " + kStrategyDataTypeHeader + ")");
            continue;
        }
        if (found->second == fields) {
            continue;
        }
        problems.push_back("POD `" + name + "` fields changed: expected [" +
                           describe_entries(fields) + "] actual [" +
                           describe_entries(found->second) + "]");
    }

    // 容量常量冻结：`TradingSessionTable::MAX_SESSIONS/MAX_AUCTIONS` 取代旧宏，值仍是 8。
    const std::string text = strip_comments(header_text);
    const std::string normalized = normalize_space(text);
    const auto expect_constant = [&normalized, &problems](std::string_view declaration) {
        if (normalized.find(declaration) == std::string::npos) {
            problems.push_back("missing/changed constant declaration `" + std::string(declaration) +
                               "`");
        }
    };
    expect_constant("static constexpr int32_t MAX_SESSIONS = 8;");
    expect_constant("static constexpr int32_t MAX_AUCTIONS = 8;");

    // 闭集枚举冻结：`AuctionKind` / `TradingSessionQueryStatus` 的底层类型与全部数值。
    for (const FrozenEnum& frozen : kFrozenTradingSessionEnums) {
        append_enum_diff(problems, kStrategyDataTypeHeader, frozen, header_text);
    }

    EXPECT_TRUE(problems.empty()) << "the trading-session shared-type surface changed:\n"
                                  << join_problems(problems) << kIntentionalChangeHint;
}

/**
 * @brief 动态库只导出 dz_* C ABI：version script 白名单结构被冻结
 *
 * ADR 0038 决策 7 用链接器白名单（而非 -fvisibility=hidden）把内部 C++ 与第三方符号本地化。
 * 白名单一旦被「顺手」扩成 `*;` 或加进非 dz_* 前缀条目，导出面就回到 13038 个符号——链接器
 * 不会报错，只有本测试会。新增公开导出属于契约变更，必须先走 ADR/契约评审。
 */
TEST(PublicSurfaceInvariants, ExportedSymbolWhitelistIsCAbiOnly) {
    const std::filesystem::path root = repo_root();
    const std::string text = read_repo_file(root, kExportedSymbolsMap);
    ASSERT_FALSE(text.empty()) << "cannot read " << kExportedSymbolsMap << " under "
                               << root.generic_string();

    const VersionScriptWhitelist whitelist = parse_version_script(text);
    std::vector<std::string> problems;
    if (!whitelist.global_found) {
        problems.emplace_back("`global:` section is missing");
    }
    if (!whitelist.local_found) {
        problems.emplace_back("`local:` section is missing");
    }
    if (!(whitelist.global_entries.size() == 1 && whitelist.global_entries.front() == "dz_*")) {
        problems.push_back("`global:` must contain exactly one entry `dz_*`; actual entries: [" +
                           describe_entries(whitelist.global_entries) + "]");
    }
    if (!(whitelist.local_entries.size() == 1 && whitelist.local_entries.front() == "*")) {
        problems.push_back("`local:` must contain exactly one entry `*`; actual entries: [" +
                           describe_entries(whitelist.local_entries) + "]");
    }
    for (const std::string& section : whitelist.unknown_sections) {
        problems.push_back("unknown version-script section `" + section +
                           ":` (only `global:` and `local:` are recognized)");
    }
    for (const std::string& entry : whitelist.entries_outside_sections) {
        problems.push_back("entry `" + entry + "` appears outside any section");
    }

    EXPECT_TRUE(problems.empty()) << "the dynamic-library export whitelist changed ("
                                  << kExportedSymbolsMap << "):\n"
                                  << join_problems(problems)
                                  << "new exports must go through ADR / contract review: "
                                  << kIntentionalChangeHint;
}

/**
 * @brief C ABI 冻结：api.h 声明与 api.cpp 定义都精确等于 49 个冻结的 dz_*（名字 + 签名）
 *
 * 两个方向都查：删函数（声明没了/定义没了）与加函数（多一个 dz_*）都会失败；签名同样
 * 归一化后集合比对——枚举参数退回底层整数（`int8_t`/`int32_t`）、`dz_next_*` 返回
 * `const dztrader::FrameHeader*`、`dz_schedule_*` 返回 `TimerId` 都写在签名文本里
 * （ADR 0101 决策 2）。名字+签名集合相等也隐含了「声明与定义一一对应」——只加声明不实现、
 * 或只实现不声明、或两处签名漂移，都会在这里红。
 * Windows 侧无法用 nm/dumpbin 检查 dll 导出，因此「源头冻结」是跨平台可执行的唯一形态。
 */
TEST(PublicSurfaceInvariants, CApiSurfaceIsFrozen) {
    const std::filesystem::path root = repo_root();
    const std::string header_text = read_repo_file(root, kCApiHeader);
    ASSERT_FALSE(header_text.empty())
        << "cannot read " << kCApiHeader << " under " << root.generic_string();
    const std::string source_text = read_repo_file(root, kCApiSource);
    ASSERT_FALSE(source_text.empty())
        << "cannot read " << kCApiSource << " under " << root.generic_string();

    const std::vector<std::string> header_names = dz_api_function_names(header_text);
    const std::vector<std::string> source_names = dz_api_function_names(source_text);
    ASSERT_FALSE(header_names.empty()) << "no DZ_API function names parsed from " << kCApiHeader
                                       << " (parser expects `DZ_API <return-type> dz_name(...)`)";
    ASSERT_FALSE(source_names.empty()) << "no DZ_API function names parsed from " << kCApiSource
                                       << " (parser expects `DZ_API <return-type> dz_name(...) {`)";

    const std::set<std::string> header_set(header_names.begin(), header_names.end());
    const std::set<std::string> source_set(source_names.begin(), source_names.end());
    const std::set<std::string> frozen_set(std::begin(kFrozenCApiFunctions),
                                           std::end(kFrozenCApiFunctions));

    std::vector<std::string> problems;
    append_c_api_diff(problems, kCApiHeader, frozen_set, header_set);
    append_c_api_diff(problems, kCApiSource, frozen_set, source_set);

    const std::vector<std::string> header_signatures = dz_api_signatures(header_text);
    const std::vector<std::string> source_signatures = dz_api_signatures(source_text);
    ASSERT_FALSE(header_signatures.empty()) << "no DZ_API signatures parsed from " << kCApiHeader;
    ASSERT_FALSE(source_signatures.empty()) << "no DZ_API signatures parsed from " << kCApiSource;
    const std::set<std::string> header_signature_set(header_signatures.begin(),
                                                     header_signatures.end());
    const std::set<std::string> source_signature_set(source_signatures.begin(),
                                                     source_signatures.end());
    const std::set<std::string> frozen_signature_set(std::begin(kFrozenCApiSignatures),
                                                     std::end(kFrozenCApiSignatures));
    append_c_api_signature_diff(problems, kCApiHeader, frozen_signature_set, header_signature_set);
    append_c_api_signature_diff(problems, kCApiSource, frozen_signature_set, source_signature_set);

    EXPECT_TRUE(problems.empty()) << "the C ABI surface changed (frozen list has "
                                  << frozen_set.size() << " dz_* functions):\n"
                                  << join_problems(problems) << kIntentionalChangeHint;
}

/**
 * @brief StrategyBase 冻结：虚析构 + 11 个回调的声明序列不变
 *
 * 基类是引擎鸭子类型协议的可选「省写空实现」载体，回调签名/顺序/默认实现都是公开面。
 * 去注释、空白归一化后按出现顺序比较——插入、删除、重排、改签名、改默认实现都会失败。
 * 新增回调必须先确认引擎有对应探测与分发（跨头文件变更），因此同样需要契约评审。
 */
TEST(PublicSurfaceInvariants, StrategyBaseSurfaceIsFrozen) {
    const std::filesystem::path root = repo_root();
    const std::string text = read_repo_file(root, kStrategyBaseHeader);
    ASSERT_FALSE(text.empty()) << "cannot read " << kStrategyBaseHeader << " under "
                               << root.generic_string();

    const std::vector<std::string> actual = virtual_declarations(text);
    ASSERT_FALSE(actual.empty()) << "no virtual declarations parsed from " << kStrategyBaseHeader;

    std::vector<std::string> problems;
    const std::size_t frozen_count = std::size(kFrozenStrategyBaseVirtuals);
    const std::size_t common = std::min(frozen_count, actual.size());
    for (std::size_t i = 0; i < common; ++i) {
        if (actual[i] != kFrozenStrategyBaseVirtuals[i]) {
            problems.push_back("virtual declaration[" + std::to_string(i) + "] expected=`" +
                               kFrozenStrategyBaseVirtuals[i] + "` actual=`" + actual[i] + "`");
        }
    }
    for (std::size_t i = common; i < frozen_count; ++i) {
        problems.push_back("missing virtual declaration[" + std::to_string(i) + "] `" +
                           kFrozenStrategyBaseVirtuals[i] + "`");
    }
    for (std::size_t i = common; i < actual.size(); ++i) {
        problems.push_back("unexpected virtual declaration[" + std::to_string(i) + "] `" +
                           actual[i] + "`");
    }

    EXPECT_TRUE(problems.empty()) << "the StrategyBase callback surface changed ("
                                  << kStrategyBaseHeader << "):\n"
                                  << join_problems(problems) << kIntentionalChangeHint;
}

/**
 * @brief 引擎入口冻结（编译期）：模板签名 / concept / StrategyBase 大小
 *
 * 只取函数指针类型与 concept，不调用入口、不 ODR-use，因此本测试**不链接**任何 dz_* 符号
 * （它不属于 SDK_API_TESTS，也不该属于）。`run_strategy` 与 `run_bar_strategy` 的返回类型、
 * 参数形态是策略 `main()` 直接依赖的契约：改签名会让所有下游策略二进制编译失败，必须在
 * 契约层评审后才能动。
 */
TEST(PublicSurfaceInvariants, EngineEntryPointsAreFrozen) {
    static_assert(dztrader::Strategy<ProbeStrategy>,
                  "run_strategy entry contract changed: ProbeStrategy no longer satisfies "
                  "dztrader::Strategy");
    static_assert(dztrader::BarStrategy<ProbeBarStrategy>,
                  "run_bar_strategy entry contract changed: ProbeBarStrategy no longer satisfies "
                  "dztrader::BarStrategy");
    static_assert(std::is_same_v<decltype(&dztrader::run_strategy<ProbeStrategy>),
                                 std::int32_t (*)(ProbeStrategy&)>,
                  "dztrader::run_strategy signature changed (expected int32_t(Strategy&))");
    static_assert(
        std::is_same_v<decltype(&dztrader::run_bar_strategy<ProbeBarStrategy>), std::int32_t (*)()>,
        "dztrader::run_bar_strategy signature changed (expected int32_t())");
    static_assert(sizeof(dztrader::StrategyBase) == sizeof(void*),
                  "StrategyBase layout changed: it must stay a plain vptr-only base class");

    // 运行时再断言一次：只有 static_assert 的 TEST 在运行期是空壳（失败只会出现在编译期），
    // 读测试日志的人看不出它到底检了什么。这里让「检查过」本身也出现在用例输出里。
    EXPECT_TRUE((std::is_same_v<decltype(&dztrader::run_strategy<ProbeStrategy>),
                                std::int32_t (*)(ProbeStrategy&)>));
    EXPECT_TRUE((std::is_same_v<decltype(&dztrader::run_bar_strategy<ProbeBarStrategy>),
                                std::int32_t (*)()>));
    EXPECT_TRUE(dztrader::Strategy<ProbeStrategy>);
    EXPECT_TRUE(dztrader::BarStrategy<ProbeBarStrategy>);
    EXPECT_EQ(sizeof(dztrader::StrategyBase), sizeof(void*));
}

/**
 * @brief 帧号冻结：策略可见帧精确相等，平台内部帧存在且旧值不变
 *
 * 帧号的值只写在两个头文件里（types.h / core_data_type.h 的「唯一书写位置」约定），
 * 书写形式是 `namespace dztrader` 内的 `inline constexpr FrameType FRAME_* = N;`；契约、
 * 注释、测试其余位置一律引用名字。这里扫描的正是那两处书写源：
 *   - 策略可见帧（types.h）：**精确相等**，新增/删除/改值都失败——增删帧号是协议变更；
 *   - 平台内部帧（core_data_type.h）：存在性 + 值不变，**允许追加**（段内下一个空闲号）；
 *   - 两个书写位置的帧名不得重复（每帧只能有一个书写位置）。
 */
TEST(PublicSurfaceInvariants, FrameNumbersAreFrozen) {
    const std::filesystem::path root = repo_root();

    // ── 策略可见帧：精确相等 ──
    const std::string strategy_text = read_repo_file(root, kStrategyDataTypeHeader);
    ASSERT_FALSE(strategy_text.empty())
        << "cannot read " << kStrategyDataTypeHeader << " under " << root.generic_string();
    const std::vector<std::pair<std::string, int>> parsed_strategy =
        parse_frame_constants(strategy_text);
    const std::map<std::string, int> actual_strategy = to_frame_map(parsed_strategy);
    ASSERT_FALSE(actual_strategy.empty())
        << "no `inline constexpr FrameType FRAME_*` constants parsed from "
        << kStrategyDataTypeHeader;
    // map.emplace 会静默吞掉同名重复项：同一书写位置里把一帧写两次也破坏「每帧一个书写位置」。
    ASSERT_EQ(parsed_strategy.size(), actual_strategy.size())
        << "duplicate FRAME_* constants in " << kStrategyDataTypeHeader
        << " (each frame must be defined exactly once in its single writing location)";

    const std::map<std::string, int> frozen_strategy = frozen_frame_map(kFrozenStrategyFrames);
    std::vector<std::string> strategy_problems;
    append_frame_diff_exact(strategy_problems, frozen_strategy, actual_strategy);
    EXPECT_TRUE(strategy_problems.empty())
        << "strategy-visible frame numbers changed (" << kStrategyDataTypeHeader << "):\n"
        << join_problems(strategy_problems)
        << "a new or removed strategy-visible frame is a protocol change: "
        << kIntentionalChangeHint;

    // ── 平台内部帧：存在 + 旧值不变（允许追加） ──
    const std::string core_text = read_repo_file(root, kCoreDataTypeHeader);
    ASSERT_FALSE(core_text.empty())
        << "cannot read " << kCoreDataTypeHeader << " under " << root.generic_string();
    const std::vector<std::pair<std::string, int>> parsed_core = parse_frame_constants(core_text);
    const std::map<std::string, int> actual_core = to_frame_map(parsed_core);
    ASSERT_FALSE(actual_core.empty())
        << "no `inline constexpr FrameType FRAME_*` constants parsed from " << kCoreDataTypeHeader;
    ASSERT_EQ(parsed_core.size(), actual_core.size())
        << "duplicate FRAME_* constants in " << kCoreDataTypeHeader
        << " (each frame must be defined exactly once in its single writing location)";

    const std::map<std::string, int> frozen_core = frozen_frame_map(kFrozenCoreFrames);
    std::vector<std::string> core_problems;
    append_frame_diff_existing(core_problems, frozen_core, actual_core);
    EXPECT_TRUE(core_problems.empty())
        << "existing platform-internal frame numbers changed (" << kCoreDataTypeHeader << "):\n"
        << join_problems(core_problems) << kPlatformFrameHint;

    // ── 两个唯一书写位置不允许重复定义同名帧 ──
    std::vector<std::string> duplicate_problems;
    for (const auto& [name, value] : actual_core) {
        if (actual_strategy.contains(name)) {
            duplicate_problems.push_back("frame `" + name + "` is defined in both " +
                                         kStrategyDataTypeHeader + " and " + kCoreDataTypeHeader +
                                         " (each frame must have exactly one writing location)");
            (void)value;
        }
    }
    EXPECT_TRUE(duplicate_problems.empty())
        << "frame writing-location invariant broken:\n"
        << join_problems(duplicate_problems) << kIntentionalChangeHint;
}

/**
 * @brief 帧 payload 结构冻结：字段声明有序表逐字段一致
 *
 * `DZ_ASSERT_SHM_LAYOUT` 已把「8 字节对齐 / 无 padding / 大小为 8 的倍数」变成编译期约束，
 * 所以在字段表层面比较即等价于布局比较（字段类型名去掉 `dztrader::` 限定后比对，表内
 * 冻结的正是头内写的类型名 + 字段名 + 数组维度）。失败信息给出结构体名、字段序号、期望与
 * 实际，便于直接定位是哪个结构体、第几个字段变了（含 `reserved` 占位与数组长度）。
 */
TEST(PublicSurfaceInvariants, FramePayloadStructsAreFrozen) {
    const std::filesystem::path root = repo_root();

    const std::string strategy_text = read_repo_file(root, kStrategyStructHeader);
    ASSERT_FALSE(strategy_text.empty())
        << "cannot read " << kStrategyStructHeader << " under " << root.generic_string();
    const std::map<std::string, std::vector<std::string>> strategy_structs =
        parse_shm_layout_structs(strategy_text);
    ASSERT_FALSE(strategy_structs.empty())
        << "no DZ_ASSERT_SHM_LAYOUT blocks parsed from " << kStrategyStructHeader;

    // 冻结表是「完整集合」：structs.h 是策略可见帧 payload 的唯一书写位置，新增一个
    // DZ_ASSERT_SHM_LAYOUT 结构体就是新增一种公开帧布局——必须同提交更新冻结表（不存在
    // "合法新增但无需登记"的路径）。
    std::vector<std::string> unexpected_structs;
    for (const auto& [name, fields] : strategy_structs) {
        const bool frozen =
            std::ranges::any_of(kFrozenStrategyStructs,
                                [&name](const FrozenStruct& entry) { return entry.name == name; });
        if (!frozen) {
            unexpected_structs.push_back(name + " (" + std::to_string(fields.size()) + " fields)");
        }
    }
    EXPECT_TRUE(unexpected_structs.empty())
        << kStrategyStructHeader << " contains aligned structs missing from the frozen table:\n"
        << join_problems(unexpected_structs)
        << "a new frame payload struct is a public surface change: " << kIntentionalChangeHint;

    std::vector<std::string> strategy_problems;
    for (const FrozenStruct& frozen : kFrozenStrategyStructs) {
        append_struct_diff(strategy_problems, kStrategyStructHeader, frozen, strategy_structs);
    }
    EXPECT_TRUE(strategy_problems.empty())
        << "frame payload structures changed (" << kStrategyStructHeader << "):\n"
        << join_problems(strategy_problems) << kIntentionalChangeHint;

    const std::string core_text = read_repo_file(root, kCoreStructHeader);
    ASSERT_FALSE(core_text.empty())
        << "cannot read " << kCoreStructHeader << " under " << root.generic_string();
    const std::map<std::string, std::vector<std::string>> core_structs =
        parse_shm_layout_structs(core_text);
    ASSERT_FALSE(core_structs.empty())
        << "no DZ_ASSERT_SHM_LAYOUT blocks parsed from " << kCoreStructHeader;

    std::vector<std::string> core_problems;
    for (const FrozenStruct& frozen : kFrozenCoreStructs) {
        append_struct_diff(core_problems, kCoreStructHeader, frozen, core_structs);
    }
    EXPECT_TRUE(core_problems.empty())
        << "frame payload structures changed (" << kCoreStructHeader << "):\n"
        << join_problems(core_problems) << kIntentionalChangeHint;
}

/**
 * @brief 布局与帧常量冻结（编译期）：FrameType 别名 / 策略帧常量 / shm 帧结构大小与对齐
 *
 * ADR 0101 决策 4/7/9：`FrameType` 仍是 `int16_t` 别名、策略可见帧常量是
 * `inline constexpr FrameType FRAME_*`（与文本冻结表双重确认）、11 个 shm 帧结构保持
 * 8 字节对齐 / trivially copyable / standard layout，且 `sizeof` 不变（字段表冻结字段序与
 * 类型，`DZ_ASSERT_SHM_LAYOUT` 的无 padding 影子结构断言保证偏移，大小断言再把总长度钉死）。
 * `TradingSession*` 的 200 字节布局断言在交易小节冻结段（上面）。只取类型/大小/常量，
 * 不链接任何符号。
 */
TEST(PublicSurfaceInvariants, LayoutsAndFrameConstantsAreFrozen) {
    static_assert(std::is_same_v<dztrader::FrameType, int16_t>,
                  "FrameType must stay the int16_t alias (ADR 0101 decision 4)");
    static_assert(
        dztrader::FRAME_SHUTDOWN == 24 && dztrader::FRAME_TICK == 64 &&
            dztrader::FRAME_ORDER_REPORT == 1002 && dztrader::FRAME_TRADE_REPORT == 1003 &&
            dztrader::FRAME_POSITION_INFO == 1004 && dztrader::FRAME_TRADING_ACCOUNT == 1005 &&
            dztrader::FRAME_ACCOUNT_STATUS == 1012 && dztrader::FRAME_UI_INPUT == 2000 &&
            dztrader::FRAME_SCHEDULE == 2003,
        "strategy-visible frame constants changed");

#define DZ_ASSERT_SHM_LAYOUT_FROZEN(Type, Size)                                               \
    static_assert(sizeof(Type) == Size, #Type " size changed");                               \
    static_assert(alignof(Type) == 8, #Type " alignment changed");                            \
    static_assert(std::is_trivially_copyable_v<Type>, #Type " must stay trivially copyable"); \
    static_assert(std::is_standard_layout_v<Type>, #Type " must stay standard layout")
    DZ_ASSERT_SHM_LAYOUT_FROZEN(dztrader::Tick, 296);
    DZ_ASSERT_SHM_LAYOUT_FROZEN(dztrader::OrderReport, 320);
    DZ_ASSERT_SHM_LAYOUT_FROZEN(dztrader::TradeReport, 272);
    DZ_ASSERT_SHM_LAYOUT_FROZEN(dztrader::PositionInfo, 200);
    DZ_ASSERT_SHM_LAYOUT_FROZEN(dztrader::TradingAccount, 112);
    DZ_ASSERT_SHM_LAYOUT_FROZEN(dztrader::FrameHeader, 8);
    DZ_ASSERT_SHM_LAYOUT_FROZEN(dztrader::ExtInstFrameHeader, 72);
    DZ_ASSERT_SHM_LAYOUT_FROZEN(dztrader::ExtFrameHeader, 8);
    DZ_ASSERT_SHM_LAYOUT_FROZEN(dztrader::ShmPreload, 16);
    DZ_ASSERT_SHM_LAYOUT_FROZEN(dztrader::ScheduleEvent, 8);
    DZ_ASSERT_SHM_LAYOUT_FROZEN(dztrader::AccountStatus, 104);
#undef DZ_ASSERT_SHM_LAYOUT_FROZEN

    // 运行时再断言一次：只有 static_assert 的 TEST 在运行期是空壳，让「检查过」本身可见。
    EXPECT_TRUE((std::is_same_v<dztrader::FrameType, int16_t>));
    EXPECT_EQ(static_cast<int>(dztrader::FRAME_TICK), 64);
    EXPECT_EQ(sizeof(dztrader::Tick), 296U);
    EXPECT_EQ(alignof(dztrader::Tick), 8U);
    EXPECT_TRUE(std::is_trivially_copyable_v<dztrader::Tick>);
    EXPECT_TRUE(std::is_standard_layout_v<dztrader::Tick>);
}

/**
 * @brief 闭集枚举底层宽度与数值冻结（ADR 0101 决策 3）
 *
 * 10 个 `int8_t` + 3 个 `int32_t`（含 `ErrorCode` 79 项全部公开）；枚举值与旧 `DZ_*` /
 * `DZ_EC_*` 常量逐项相同。只取类型/枚举值，不链接任何符号。
 */
TEST(PublicSurfaceInvariants, ClosedEnumsAreFrozen) {
#define DZ_ASSERT_ENUM_UNDERLYING(Enum, Underlying)                                   \
    static_assert(std::is_same_v<std::underlying_type_t<dztrader::Enum>, Underlying>, \
                  #Enum " must keep underlying type " #Underlying)
    DZ_ASSERT_ENUM_UNDERLYING(Direction, int8_t);
    DZ_ASSERT_ENUM_UNDERLYING(PositionEffect, int8_t);
    DZ_ASSERT_ENUM_UNDERLYING(OrderStatus, int8_t);
    DZ_ASSERT_ENUM_UNDERLYING(PriceType, int8_t);
    DZ_ASSERT_ENUM_UNDERLYING(OptionType, int8_t);
    DZ_ASSERT_ENUM_UNDERLYING(ProductClass, int8_t);
    DZ_ASSERT_ENUM_UNDERLYING(AdjustType, int8_t);
    DZ_ASSERT_ENUM_UNDERLYING(ColumnType, int8_t);
    DZ_ASSERT_ENUM_UNDERLYING(NotifyLevel, int8_t);
    DZ_ASSERT_ENUM_UNDERLYING(AccountState, int8_t);
    DZ_ASSERT_ENUM_UNDERLYING(AuctionKind, int32_t);
    DZ_ASSERT_ENUM_UNDERLYING(TradingSessionQueryStatus, int32_t);
    DZ_ASSERT_ENUM_UNDERLYING(ErrorCode, int32_t);
#undef DZ_ASSERT_ENUM_UNDERLYING

    static_assert(static_cast<int32_t>(dztrader::Direction::Short) == -1);
    static_assert(static_cast<int32_t>(dztrader::Direction::Net) == 0);
    static_assert(static_cast<int32_t>(dztrader::Direction::Long) == 1);
    static_assert(static_cast<int32_t>(dztrader::Direction::Unknown) == -128);
    static_assert(static_cast<int32_t>(dztrader::PositionEffect::Auto) == 0);
    static_assert(static_cast<int32_t>(dztrader::PositionEffect::Open) == 1);
    static_assert(static_cast<int32_t>(dztrader::PositionEffect::Close) == 2);
    static_assert(static_cast<int32_t>(dztrader::PositionEffect::CloseToday) == 3);
    static_assert(static_cast<int32_t>(dztrader::PositionEffect::CloseYesterday) == 4);
    static_assert(static_cast<int32_t>(dztrader::PositionEffect::Unknown) == -128);
    static_assert(static_cast<int32_t>(dztrader::OrderStatus::Submitting) == 1);
    static_assert(static_cast<int32_t>(dztrader::OrderStatus::NotTraded) == 2);
    static_assert(static_cast<int32_t>(dztrader::OrderStatus::PartTraded) == 3);
    static_assert(static_cast<int32_t>(dztrader::OrderStatus::AllTraded) == 4);
    static_assert(static_cast<int32_t>(dztrader::OrderStatus::Cancelled) == 5);
    static_assert(static_cast<int32_t>(dztrader::OrderStatus::Rejected) == 6);
    static_assert(static_cast<int32_t>(dztrader::OrderStatus::PartTradedCancelled) == 7);
    static_assert(static_cast<int32_t>(dztrader::OrderStatus::Unknown) == -128);
    static_assert(static_cast<int32_t>(dztrader::PriceType::Limit) == 0);
    static_assert(static_cast<int32_t>(dztrader::PriceType::Market) == 1);
    static_assert(static_cast<int32_t>(dztrader::PriceType::Stop) == 2);
    static_assert(static_cast<int32_t>(dztrader::PriceType::Fak) == 3);
    static_assert(static_cast<int32_t>(dztrader::PriceType::Fok) == 4);
    static_assert(static_cast<int32_t>(dztrader::PriceType::Rfq) == 5);
    static_assert(static_cast<int32_t>(dztrader::PriceType::Unknown) == -128);
    static_assert(static_cast<int32_t>(dztrader::OptionType::Put) == -1);
    static_assert(static_cast<int32_t>(dztrader::OptionType::Call) == 1);
    static_assert(static_cast<int32_t>(dztrader::ProductClass::Unknown) == 0);
    static_assert(static_cast<int32_t>(dztrader::ProductClass::Futures) == 1);
    static_assert(static_cast<int32_t>(dztrader::ProductClass::Option) == 2);
    static_assert(static_cast<int32_t>(dztrader::ProductClass::Perpetual) == 3);
    static_assert(static_cast<int32_t>(dztrader::ProductClass::Spread) == 4);
    static_assert(static_cast<int32_t>(dztrader::ProductClass::Equity) == 5);
    static_assert(static_cast<int32_t>(dztrader::ProductClass::Etf) == 6);
    static_assert(static_cast<int32_t>(dztrader::ProductClass::Fund) == 7);
    static_assert(static_cast<int32_t>(dztrader::ProductClass::Bond) == 8);
    static_assert(static_cast<int32_t>(dztrader::ProductClass::Cb) == 9);
    static_assert(static_cast<int32_t>(dztrader::ProductClass::Warrant) == 10);
    static_assert(static_cast<int32_t>(dztrader::ProductClass::Index) == 11);
    static_assert(static_cast<int32_t>(dztrader::ProductClass::Forex) == 12);
    static_assert(static_cast<int32_t>(dztrader::ProductClass::Spot) == 13);
    static_assert(static_cast<int32_t>(dztrader::ProductClass::Cfd) == 14);
    static_assert(static_cast<int32_t>(dztrader::ProductClass::Tas) == 15);
    static_assert(static_cast<int32_t>(dztrader::AdjustType::Forward) == -1);
    static_assert(static_cast<int32_t>(dztrader::AdjustType::None) == 0);
    static_assert(static_cast<int32_t>(dztrader::AdjustType::Backward) == 1);
    static_assert(static_cast<int32_t>(dztrader::ColumnType::Null) == 0);
    static_assert(static_cast<int32_t>(dztrader::ColumnType::Bool) == 1);
    static_assert(static_cast<int32_t>(dztrader::ColumnType::Int64) == 2);
    static_assert(static_cast<int32_t>(dztrader::ColumnType::Float64) == 3);
    static_assert(static_cast<int32_t>(dztrader::ColumnType::String) == 4);
    static_assert(static_cast<int32_t>(dztrader::NotifyLevel::Info) == 2);
    static_assert(static_cast<int32_t>(dztrader::NotifyLevel::Warn) == 3);
    static_assert(static_cast<int32_t>(dztrader::NotifyLevel::Error) == 4);
    static_assert(static_cast<int32_t>(dztrader::AccountState::Offline) == 0);
    static_assert(static_cast<int32_t>(dztrader::AccountState::LoggingIn) == 1);
    static_assert(static_cast<int32_t>(dztrader::AccountState::Ready) == 2);
    static_assert(static_cast<int32_t>(dztrader::AuctionKind::Open) == 0);
    static_assert(static_cast<int32_t>(dztrader::AuctionKind::Close) == 1);
    static_assert(static_cast<int32_t>(dztrader::TradingSessionQueryStatus::Loaded) == 0);
    static_assert(static_cast<int32_t>(dztrader::TradingSessionQueryStatus::Missing) == 1);
    static_assert(static_cast<int32_t>(dztrader::TradingSessionQueryStatus::Invalid) == 2);
    static_assert(static_cast<int32_t>(dztrader::TradingSessionQueryStatus::SourceUnavailable) ==
                  3);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::Ok) == 0);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::Internal) == -1);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::InvalidParam) == -2);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::NullPtr) == -3);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::BufferTooSmall) == -4);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::NotFound) == -5);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::AlreadyExists) == -6);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::PermissionDenied) == -7);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::Timeout) == -8);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::System) == -9);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::NotImplemented) == -10);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmCreateFailed) == -1001);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmOpenFailed) == -1002);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmMapFailed) == -1003);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmUnmapFailed) == -1004);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmFileNotFound) == -1005);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmFileTooSmall) == -1006);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmAlignError) == -1007);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmWriteOverflow) == -1008);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmReadInvalid) == -1009);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmChannelClosed) == -1010);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmChannelFull) == -1011);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmLockFailed) == -1012);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmLockTimeout) == -1013);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmLockAbandoned) == -1014);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmSemCreateFailed) == -1015);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmSemWaitFailed) == -1016);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmSemPostFailed) == -1017);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmFrameInvalid) == -1018);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmFrameSizeMismatch) == -1019);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmVersionMismatch) == -1020);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmInitFailed) == -1021);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmWriteFailed) == -1022);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmNoSpace) == -1023);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmSubscriberFailed) == -1024);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmProcessListFull) == -1025);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmSemOpenFailed) == -1026);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmFileRemoveFailed) == -1027);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::ShmOrderIdAccessFailed) == -1028);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::StrategyAlreadyInitialized) == -2002);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::StrategyInitFailed) == -2003);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::StrategyReleaseFailed) == -2004);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::StrategyNotifyFailed) == -2005);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::StrategyHomeNotFound) == -2006);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::TimerNotFound) == -2007);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::TradeInsertFailed) == -3001);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::TradeCancelFailed) == -3002);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::TradeQueryFailed) == -3003);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::TradeOrderRejected) == -3004);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::TradeOrderNotFound) == -3005);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::TradeAccountNotFound) == -3006);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::TradeAccountDisabled) == -3007);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::TradeInsufficientMargin) == -3008);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::TradeInsufficientVolume) == -3009);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::TradePriceInvalid) == -3010);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::TradeVolumeInvalid) == -3011);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::TradePositionInvalid) == -3012);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::TradeGatewayNotConnected) == -3013);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::TradeGatewayError) == -3014);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::TradeRiskLimit) == -3015);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::MdSubscribeFailed) == -4001);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::MdUnsubscribeFailed) == -4002);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::MdQueryFailed) == -4003);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::MdInstrumentNotFound) == -4004);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::MdGatewayNotConnected) == -4005);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::MdGatewayError) == -4006);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::MdNoData) == -4007);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::MdSourceNotConfigured) == -4008);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::MasterLockFailed) == -5001);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::MasterAlreadyRunning) == -5002);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::MasterDbFailed) == -5003);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::DbOpenFailed) == -6001);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::DbClosed) == -6002);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::DbQueryFailed) == -6003);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::DbWriteFailed) == -6004);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::DbMigrateFailed) == -6005);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::DbUnsupportedBackend) == -6006);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::DbUnsupportedCapability) == -6007);
    static_assert(static_cast<int32_t>(dztrader::ErrorCode::DbTransactionFailed) == -6008);

    // 运行时再断言一次：只有 static_assert 的 TEST 在运行期是空壳，让「检查过」本身可见。
    EXPECT_TRUE((std::is_same_v<std::underlying_type_t<dztrader::Direction>, int8_t>));
    EXPECT_TRUE((std::is_same_v<std::underlying_type_t<dztrader::ErrorCode>, int32_t>));
    EXPECT_EQ(sizeof(dztrader::Direction), 1U);
    EXPECT_EQ(sizeof(dztrader::ErrorCode), 4U);
    EXPECT_EQ(static_cast<int32_t>(dztrader::PositionEffect::CloseYesterday), 4);
    EXPECT_EQ(static_cast<int32_t>(dztrader::ErrorCode::InvalidParam), -2);
    EXPECT_EQ(static_cast<int32_t>(dztrader::ErrorCode::DbTransactionFailed), -6008);
}

/**
 * @brief 公开头 C++20-only：C 兼容宏已删、导出/断言宏与 include guard 保留
 *
 * ADR 0101 决策 1/2/3/5：公开头只由 C++20 编译器消费，撤销纯 C 可编译承诺。C 兼容宏
 * （`DZ_BEGIN_C_DECLS`/`DZ_END_C_DECLS`/`DZ_STATIC_ASSERT`/`DZ_SIZEOF`/`DZ_SIZEOF_PACKED`/
 * `DZ_PACK_TYPE_BEGIN`/`DZ_PACK_TYPE_END`/`DZ_DECLARE_ALIGNED_STRUCT`）删除且不设别名；
 * `DZ_API`（导出）、`DZ_ASSERT_SHM_LAYOUT`（shm 布局断言）、`DZTRADER_SERIES_ASSERT`
 * （序列断言）与每个公开头的 `DZTRADER_..._H_` include guard 保留。`extern "C"` 只允许
 * 出现在 `api.h`（`dz_*` 声明的唯一锚点）；旧头名 `data_type.h`/`struct.h`/`error.h`
 * 不存在，新头名 `types.h`/`structs.h`/`error_code.h` 存在（决策 5）。内置第三方单头不扫。
 */
TEST(PublicSurfaceInvariants, PublicHeadersAreCppOnly) {
    const std::filesystem::path root = repo_root();
    const std::vector<std::string> headers = list_public_headers(root);
    ASSERT_FALSE(headers.empty()) << "public header dir not found under " << root;

    constexpr std::string_view kRemovedCCompatMacros[] = {
        "DZ_BEGIN_C_DECLS", "DZ_END_C_DECLS",     "DZ_STATIC_ASSERT", "DZ_SIZEOF",
        "DZ_SIZEOF_PACKED", "DZ_PACK_TYPE_BEGIN", "DZ_PACK_TYPE_END", "DZ_DECLARE_ALIGNED_STRUCT",
    };
    constexpr std::string_view kRemovedHeaderNames[] = {
        "dztrader/data_type.h",
        "dztrader/struct.h",
        "dztrader/error.h",
    };
    constexpr std::string_view kRequiredHeaderNames[] = {
        "dztrader/types.h", "dztrader/structs.h",       "dztrader/error_code.h",
        "dztrader/api.h",   "dztrader/strategy_base.h", "dztrader/version.h",
    };

    std::vector<std::string> problems;
    bool has_dz_api = false;
    bool has_dz_assert_shm_layout = false;
    bool has_series_assert = false;
    for (const std::string& relative : headers) {
        const std::string text =
            read_repo_file(root, (std::string(kPublicIncludeDir) + "/" + relative).c_str());
        ASSERT_FALSE(text.empty()) << "cannot read public header " << relative;
        const std::string code = strip_comments(text);

        for (const std::string_view macro : kRemovedCCompatMacros) {
            const std::string name(macro);
            std::size_t pos = code.find(name);
            while (pos != std::string::npos) {
                const std::size_t end = pos + name.size();
                const bool left_boundary = pos == 0 || !is_identifier_char(code[pos - 1]);
                const bool right_boundary = end >= code.size() || !is_identifier_char(code[end]);
                if (left_boundary && right_boundary) {
                    problems.push_back(relative + ": removed C-compat macro `" + name +
                                       "` is still present");
                    break;
                }
                pos = code.find(name, pos + 1);
            }
        }

        // include guard：每个公开头必须 `#ifndef DZTRADER_..._H_` 并有配套 `#define`
        const std::regex guard_ifndef(
            R"(^\s*#ifndef\s+(DZTRADER_[A-Z0-9_]*H_)\s*$)",
            std::regex_constants::ECMAScript | std::regex_constants::multiline);
        const std::regex guard_define(
            R"(^\s*#define\s+(DZTRADER_[A-Z0-9_]*H_)\s*$)",
            std::regex_constants::ECMAScript | std::regex_constants::multiline);
        std::smatch match;
        if (!std::regex_search(text, match, guard_ifndef)) {
            problems.push_back(relative + ": missing `DZTRADER_..._H_` include guard");
        } else {
            const std::string guard = match[1].str();
            if (!std::regex_search(text, guard_define) ||
                code.find("#define " + guard) == std::string::npos) {
                problems.push_back(relative + ": include guard `" + guard +
                                   "` has no matching `#define`");
            }
        }

        // `extern "C"` 只允许在 api.h（dz_* 声明的唯一锚点）
        if (relative != "dztrader/api.h" && code.find("extern \"C\"") != std::string::npos) {
            problems.push_back(relative +
                               ": `extern \"C\"` outside `dztrader/api.h` (public headers are "
                               "C++20-only)");
        }

        if (relative == "dztrader/types.h") {
            has_dz_api = has_dz_api || code.find("DZ_API") != std::string::npos;
            has_dz_assert_shm_layout = code.find("DZ_ASSERT_SHM_LAYOUT") != std::string::npos;
        }
        if (relative == "dztrader/api.h") {
            has_dz_api = has_dz_api || code.find("DZ_API") != std::string::npos;
        }
        if (relative == "dztrader/series.h") {
            has_series_assert = code.find("DZTRADER_SERIES_ASSERT") != std::string::npos;
        }
    }

    if (!has_dz_api) {
        problems.push_back("missing retained `DZ_API` export macro in public headers");
    }
    if (!has_dz_assert_shm_layout) {
        problems.push_back(
            "dztrader/types.h: missing retained `DZ_ASSERT_SHM_LAYOUT` layout macro");
    }
    if (!has_series_assert) {
        problems.push_back(
            "dztrader/series.h: missing retained `DZTRADER_SERIES_ASSERT` assertion macro");
    }
    for (const std::string_view removed : kRemovedHeaderNames) {
        if (std::ranges::find(headers, std::string(removed)) != headers.end()) {
            problems.push_back("legacy public header name still present: `" + std::string(removed) +
                               "`");
        }
    }
    for (const std::string_view required : kRequiredHeaderNames) {
        if (std::ranges::find(headers, std::string(required)) == headers.end()) {
            problems.push_back("missing public header: `" + std::string(required) + "`");
        }
    }

    EXPECT_TRUE(problems.empty()) << "the public header C++20-only contract changed:\n"
                                  << join_problems(problems) << kIntentionalChangeHint;
}

}  // namespace
