/**
 * @file public_header_coverage_test.cpp
 * @brief 公开 SDK 头必须有「只链 `strategy_api_headers`」的编译单元覆盖（#154/#157 复用）
 *
 * 为什么需要本探针：Windows CI 曾因 `bar_strategy/config_file.h` 里的弃用 `_wfopen`
 * 变红（C4996 → /WX → C2220）。该头在 Linux 上**完全正确**（`#ifdef` 走 `std::fopen`），
 * 所以 Linux 门禁永远看不到；它被抓到纯属巧合——有人恰好把一个包含它的头加进了
 * `json_sdk_probe.cpp`，而那个探针只链 `strategy_api_headers`（没有内部库顺带给出的
 * `_CRT_SECURE_NO_WARNINGS`）。换句话说：**校验确实发生了，但没人能说清它为什么有效、
 * 也没人能发现它什么时候悄悄失效了。**
 *
 * 本探针把那份隐式覆盖变成显式契约：`libs/strategy_api/include/` 下每个公开头都必须在
 * `kSdkOnlyProbes` 里被某个「只链 strategy_api_headers」的 TU 直接包含。新增公开头
 * 却忘了纳入探针 → 本测试失败，而不是等到某天的 Windows CI。
 *
 * 实现方式是**文本扫描**而非包含：包含全部头会制造一个巨型 TU（编译时间与失败定位都变差），
 * 且本探针要断言的正是「某个 TU 包含了它」这件事本身，扫源码是最直接的证据。
 *
 * 「哪些头算公开」**不在这里维护**：CMake 侧的逐头自包含编译检查（#688，
 * `libs/strategy_api/CMakeLists.txt`）在 configure 期把分类结果生成成
 * `sdk_public_header_check_manifest.h`（实际编译检查的公开头 + 被排除的非公开头），
 * 本测试只读这份清单。于是排除判据只在 CMake 一处实现（review-checklist §2.4），
 * 本文件只做两件事：
 *   1. 探针覆盖：清单里的每个公开头都被某个 SDK-only 探针直接包含；
 *   2. 清单一致：清单（checked + excluded）必须与 include 目录里的头一一对应，且被排除
 *      的头不得出现在公开面探针里（防误排除后两处门禁一起跳过它）。
 */
#include <gtest/gtest.h>

// 生成头（build/.../header_selfcontained/）：CMake 侧逐头自包含编译检查的分类结果
#include "sdk_public_header_check_manifest.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

/// 公开头目录（相对仓库根）
constexpr const char* kPublicIncludeDir = "libs/strategy_api/include";

/**
 * @brief 「只链 `strategy_api_headers`」的探针 TU（见 libs/strategy_api/CMakeLists.txt）
 *
 * 只有这两个目标不带任何内部/第三方库：它们的编译命令里没有 `_CRT_SECURE_NO_WARNINGS`
 * 之类由内部 target 传播的宏，因此等价于「下游策略作者自己的工程」。新增这类探针时
 * 一并加进来。
 */
constexpr const char* kSdkOnlyProbes[] = {
    "libs/strategy_api/tests/json_sdk_probe.cpp",
    "libs/strategy_api/tests/aggregate_header_probe.cpp",
};

/// @brief 仓库根（测试从 build 目录运行，向上找 .git）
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

/// @brief 目录里全部头的 include 名（相对 include/ 的路径，正斜杠，已排序）
std::vector<std::string> header_includes_on_disk(const std::filesystem::path& root) {
    std::vector<std::string> includes;
    const std::filesystem::path dir = root / kPublicIncludeDir;
    if (!std::filesystem::exists(dir)) {
        return includes;
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(dir)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".h") {
            continue;
        }
        includes.push_back(std::filesystem::relative(entry.path(), dir).generic_string());
    }
    std::ranges::sort(includes);
    return includes;
}

/// @brief 探针 TU 是否直接包含了该头
bool probe_includes(const std::filesystem::path& root,
                    const char* probe,
                    std::string_view include) {
    std::ifstream stream(root / probe);
    if (!stream) {
        return false;
    }
    const std::string text((std::istreambuf_iterator<char>(stream)),
                           std::istreambuf_iterator<char>());
    const std::string quoted = "#include <" + std::string(include) + ">";
    return text.find(quoted) != std::string::npos;
}

/// @brief 把清单拼成多行缩进文本（只为失败信息可读）
std::string join_lines(const std::vector<std::string>& lines) {
    std::string joined;
    for (const std::string& line : lines) {
        joined += "  " + line + "\n";
    }
    return joined;
}

}  // namespace

/**
 * @brief 每个公开头都被某个 SDK-only 探针直接包含
 *
 * 清单来自 CMake 生成头（#688）：它与逐头自包含编译检查实际编译的是**同一份集合**。
 * 失败信息给出「哪个头没被覆盖」与「应该加进哪个探针」，而不是让人自己去猜。
 */
TEST(PublicHeaderCoverageTest, EveryPublicHeaderIsCompiledByAnSdkOnlyProbe) {
    const std::filesystem::path root = repo_root();
    ASSERT_FALSE(dztrader::sdk_header_check::SDK_CHECKED_INCLUDES.empty())
        << "generated public-header manifest is empty — did configure run? (see "
           "libs/strategy_api/CMakeLists.txt, #688)";

    std::vector<std::string> uncovered;
    for (const std::string_view include : dztrader::sdk_header_check::SDK_CHECKED_INCLUDES) {
        const bool covered = std::ranges::any_of(kSdkOnlyProbes, [&](const char* probe) {
            return probe_includes(root, probe, include);
        });
        if (!covered) {
            uncovered.push_back(std::string(include) + "  (add `#include <" + std::string(include) +
                                ">` to one of the SDK-only probes)");
        }
    }

    EXPECT_TRUE(uncovered.empty())
        << "public SDK headers without an SDK-only compile unit (these are never built the "
           "way a downstream strategy builds them, so MSVC-only breakage in them can only "
           "surface in CI):\n"
        << join_lines(uncovered);
}

/**
 * @brief 生成清单与 include 目录一致，且排除分类与公开面探针不矛盾
 *
 * 两道断言：
 *   1. **并集闭合**：checked + excluded == 目录 .h 全集——防「目录内容与 configure 期
 *      glob 的漂移」（新增 / 删除头后未重新 configure，或 glob 规则本身改动）留下谁都
 *      没覆盖的洞；
 *   2. **排除不误判**：被 CMake 判为非公开的头不得出现在公开面探针里——误排除时并集仍
 *      完整（该头只是从 checked 滑进 excluded），单靠 1 发现不了：它不再被逐头编译，
 *      而探针仍声称覆盖公开面。探针清单是既有的公开面声明，作为独立 oracle
 *      （review-checklist §2.2）。
 * 两侧仍不各写一份判据：本测试不实现排除规则，只核对分类结果的一致性与闭合性；划分判据
 * 只有 CMake 一处。修法：改了头之后重新 configure（glob 是 CONFIGURE_DEPENDS，正常构建会
 * 自动重跑）；改排除规则或探针清单则改对应文件。
 */
TEST(PublicHeaderCoverageTest, SelfContainedCheckManifestMatchesIncludeDir) {
    const std::filesystem::path root = repo_root();
    const std::vector<std::string> on_disk = header_includes_on_disk(root);
    ASSERT_FALSE(on_disk.empty()) << "public header dir not found under " << root;

    std::set<std::string> manifest;
    for (const std::string_view include : dztrader::sdk_header_check::SDK_CHECKED_INCLUDES) {
        manifest.emplace(std::string(include));
    }
    for (const std::string_view include : dztrader::sdk_header_check::SDK_EXCLUDED_INCLUDES) {
        manifest.emplace(std::string(include));
    }
    const std::set<std::string> actual(on_disk.begin(), on_disk.end());

    std::vector<std::string> never_checked;  // 目录里有、生成清单里没有
    for (const std::string& include : actual) {
        if (!manifest.contains(include)) {
            never_checked.push_back(include);
        }
    }
    std::vector<std::string> stale;  // 生成清单里有、目录里没有（configure 之后被删的残留）
    for (const std::string& include : manifest) {
        if (!actual.contains(include)) {
            stale.push_back(include);
        }
    }

    EXPECT_TRUE(never_checked.empty() && stale.empty())
        << "generated public-header manifest != include dir content (#688); re-run configure "
           "after changing headers, or fix the glob in libs/strategy_api/CMakeLists.txt\n"
        << "on disk but not in manifest (never self-contained-checked by CMake):\n"
        << join_lines(never_checked) << "in manifest but not on disk (stale configure?):\n"
        << join_lines(stale);

    std::vector<std::string> excluded_but_probed;
    for (const std::string_view include : dztrader::sdk_header_check::SDK_EXCLUDED_INCLUDES) {
        const bool probed = std::ranges::any_of(kSdkOnlyProbes, [&](const char* probe) {
            return probe_includes(root, probe, include);
        });
        if (probed) {
            excluded_but_probed.push_back(std::string(include));
        }
    }

    EXPECT_TRUE(excluded_but_probed.empty())
        << "headers classified as non-public by CMake are still included by the SDK-only "
           "probes (#688): they are no longer self-contained-checked while the probes still "
           "claim public-surface coverage. Fix the exclusion list in "
           "libs/strategy_api/CMakeLists.txt:\n"
        << join_lines(excluded_but_probed);
}
