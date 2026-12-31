/**
 * @file strategy_files_test.cpp
 * @brief 策略文件工作区纯函数测试（契约 rest §2.14 / ADR 0099，issue #1313）。
 *
 * 覆盖：根相对路径校验、根解析（containment / symlink / 系统数据目录 / 存在性）、
 * 文本嗅探（扩展名 / shebang / NUL / 严格 UTF-8 / 截断尾字节）、行尾、UTF-8 边界对齐、
 * 日志尾部行对齐、Range 解析、filename percent-encode、etag 敏感性、共用打开 / 读取
 * 实现的前缀 / 分段 / 尾部读取。
 */

#include "strategy_files.h"

#include "test_temp_dir.h"

#include <dztrader/core/path.h>
#include <dztrader/platform/strategy_register.h>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace dztrader::webui {
namespace {

class StrategyFilesTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_strategy_files_test");
        std::filesystem::create_directories(dir_);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    std::filesystem::path write_file(const std::string& relative, std::string_view content) {
        const auto path = dir_ / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        ofs.close();
        return path;
    }
};

// ============================================================================
// 根相对路径校验
// ============================================================================

TEST_F(StrategyFilesTest, ValidateRelativePathAcceptsRootAndNormalPaths) {
    const auto root = validate_strategy_relative_path("");
    ASSERT_TRUE(root.has_value());
    EXPECT_EQ(*root, "");

    for (const char* path :
         // NOLINT(non-ascii-path): pure path-validation case
         {"a", "a/b.txt", "sub/dir/file.py", "foo:bar", "名字/文件.txt", "-dash", ".hidden"}) {
        SCOPED_TRACE(path);
        const auto result = validate_strategy_relative_path(path);
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(*result, path);
    }

    const std::string max_segment(4096, 'a');
    EXPECT_TRUE(validate_strategy_relative_path(max_segment).has_value());
}

TEST_F(StrategyFilesTest, ValidateRelativePathRejectsAllDisallowedForms) {
    const std::vector<std::string> bad = {
        "/abs/path",
        "//server/share",
        "/",
        "C:",
        "C:/x",
        "c:/x",
        "a/C:/b",
        "\\\\server\\share",
        "a\\b",
        "a//b",
        "a/",
        "a//",
        ".",
        "..",
        "a/.",
        "a/..",
        "a/../b",
        "a/./b",
        std::string("a\0b", 3),
        std::string(1, '\x01'),
        std::string(1, '\x1f'),
        std::string(1, '\x7f'),
        std::string("a\x7f"
                    "b",
                    3),
        std::string(4097, 'a'),
    };
    for (const std::string& path : bad) {
        SCOPED_TRACE(path);
        EXPECT_FALSE(validate_strategy_relative_path(path).has_value());
    }
}

TEST_F(StrategyFilesTest, ParseDecimalUint64) {
    std::uint64_t value = 42;
    EXPECT_TRUE(parse_strategy_uint64_decimal("0", value));
    EXPECT_EQ(value, 0u);
    EXPECT_TRUE(parse_strategy_uint64_decimal("1048576", value));
    EXPECT_EQ(value, 1048576u);
    EXPECT_TRUE(parse_strategy_uint64_decimal("18446744073709551615", value));
    EXPECT_EQ(value, 18446744073709551615ULL);

    for (const char* text :
         {"", "-1", "+1", "1a", "1.0", " 1", "1 ", "0x10", "18446744073709551616"}) {
        SCOPED_TRACE(text);
        value = 7;
        EXPECT_FALSE(parse_strategy_uint64_decimal(text, value));
        EXPECT_EQ(value, 7u);
    }
}

// ============================================================================
// 工作区根与路径解析
// ============================================================================

TEST_F(StrategyFilesTest, WorkspaceRootPrefersWorkDirThenExeParent) {
    const auto work = dir_ / "work";
    const auto exe = work / "stg_demo";
    const auto root =
        strategy_workspace_root(nlohmann::json{{"work_dir", work.string()}, {"exe", exe.string()}});
    EXPECT_EQ(root, platform::normalize_strategy_path(work));

    const auto from_exe =
        strategy_workspace_root(nlohmann::json{{"work_dir", ""}, {"exe", exe.string()}});
    EXPECT_EQ(from_exe, platform::normalize_strategy_path(work));

    const auto missing = strategy_workspace_root(nlohmann::json{{"work_dir", work.string()}});
    EXPECT_EQ(missing, platform::normalize_strategy_path(work));

    EXPECT_TRUE(strategy_workspace_root(nlohmann::json::object()).empty());
}

TEST_F(StrategyFilesTest, ResolveWorkspacePathContainmentSystemDirsAndExistence) {
    const auto root = dir_ / "root";
    std::filesystem::create_directories(root / "sub");
    const auto file = write_file("root/a.txt", "hello\n");
    const auto configs_dir = dir_ / "sys" / "configs";
    const auto home_dir = dir_ / "home";
    std::filesystem::create_directories(configs_dir);
    std::filesystem::create_directories(home_dir / "db");
    std::filesystem::create_directories(home_dir / "logs");

    const nlohmann::json config = {{"work_dir", root.string()}, {"exe", (root / "stg").string()}};

    const auto root_result = resolve_strategy_workspace_path(config, "", configs_dir, home_dir);
    EXPECT_EQ(root_result.status, StrategyWorkspacePathStatus::Ok);
    EXPECT_EQ(root_result.normalized, platform::normalize_strategy_path(root));
    EXPECT_EQ(root_result.relative, "");
    EXPECT_EQ(root_result.root_norm, platform::normalize_strategy_path(root));

    const auto file_result =
        resolve_strategy_workspace_path(config, "a.txt", configs_dir, home_dir);
    EXPECT_EQ(file_result.status, StrategyWorkspacePathStatus::Ok);
    EXPECT_EQ(file_result.normalized, platform::normalize_strategy_path(file));
    EXPECT_EQ(file_result.relative, "a.txt");

    EXPECT_EQ(resolve_strategy_workspace_path(config, "sub", configs_dir, home_dir).status,
              StrategyWorkspacePathStatus::Ok);
    EXPECT_EQ(resolve_strategy_workspace_path(config, "missing.txt", configs_dir, home_dir).status,
              StrategyWorkspacePathStatus::NotFound);
    EXPECT_EQ(
        resolve_strategy_workspace_path(config, "../outside.txt", configs_dir, home_dir).status,
        StrategyWorkspacePathStatus::InvalidPath);
    EXPECT_EQ(resolve_strategy_workspace_path(config, "/abs", configs_dir, home_dir).status,
              StrategyWorkspacePathStatus::InvalidPath);

    // 系统数据目录（含目录自身）与系统配置路径一律 403；不依赖存在性。
    const nlohmann::json wide = {{"work_dir", dir_.string()}, {"exe", (dir_ / "stg").string()}};
    for (const char* path :
         {"home/db", "home/db/x.db", "home/logs", "home/logs/app.log", "home/cache", "home/flow",
          "home/flow/x", "sys/configs", "sys/configs/anything.json", "sys/configs/dztraderd.json",
          "sys/configs/webui.json"}) {
        SCOPED_TRACE(path);
        EXPECT_EQ(resolve_strategy_workspace_path(wide, path, configs_dir, home_dir).status,
                  StrategyWorkspacePathStatus::Forbidden);
    }
    EXPECT_EQ(resolve_strategy_workspace_path(wide, "other.txt", configs_dir, home_dir).status,
              StrategyWorkspacePathStatus::NotFound);
}

TEST_F(StrategyFilesTest, SystemDataDirsListAndPredicate) {
    const auto configs_dir = dir_ / "home" / "configs";
    const auto home_dir = dir_ / "home";
    const auto dirs = strategy_system_data_dirs(configs_dir, home_dir);
    EXPECT_EQ(dirs.size(), 7u);
    for (const char* name : {"configs", "db", "shm", "logs", "cache", "flow"}) {
        SCOPED_TRACE(name);
        const auto target = home_dir / name;
        EXPECT_TRUE(is_strategy_system_data_path(target, configs_dir, home_dir));
        EXPECT_TRUE(is_strategy_system_data_path(target / "child.bin", configs_dir, home_dir));
    }
    EXPECT_TRUE(is_strategy_system_data_path(configs_dir, configs_dir, home_dir));
    EXPECT_FALSE(
        is_strategy_system_data_path(home_dir / "strategies" / "stg", configs_dir, home_dir));
    EXPECT_FALSE(is_strategy_system_data_path(dir_ / "work" / "a.txt", configs_dir, home_dir));
    EXPECT_FALSE(is_strategy_system_data_path({}, configs_dir, home_dir));
}

#if !defined(_WIN32)
TEST_F(StrategyFilesTest, SymlinkComponentsAreDetected) {
    const auto root = dir_ / "root";
    std::filesystem::create_directories(root / "real");
    const auto file = write_file("root/real/file.txt", "hello\n");
    const auto outside = write_file("outside/secret.txt", "secret\n");
    std::filesystem::create_directories(dir_ / "outside");
    std::error_code ec;
    std::filesystem::create_symlink(file, root / "link_in.txt", ec);
    ASSERT_FALSE(ec);
    std::filesystem::create_symlink(outside, root / "link_out.txt", ec);
    ASSERT_FALSE(ec);
    std::filesystem::create_symlink(dir_ / "outside", root / "link_dir", ec);
    ASSERT_FALSE(ec);
    std::filesystem::create_symlink(dir_ / "missing-target", root / "dangling", ec);
    ASSERT_FALSE(ec);

    EXPECT_FALSE(strategy_relative_path_has_symlink_component(root, "real/file.txt"));
    EXPECT_FALSE(strategy_relative_path_has_symlink_component(root, "missing/file.txt"));
    EXPECT_FALSE(strategy_relative_path_has_symlink_component(root, ""));
    EXPECT_TRUE(strategy_relative_path_has_symlink_component(root, "link_in.txt"));
    EXPECT_TRUE(strategy_relative_path_has_symlink_component(root, "link_out.txt"));
    EXPECT_TRUE(strategy_relative_path_has_symlink_component(root, "link_dir"));
    EXPECT_TRUE(strategy_relative_path_has_symlink_component(root, "link_dir/secret.txt"));
    EXPECT_TRUE(strategy_relative_path_has_symlink_component(root, "dangling"));

    EXPECT_TRUE(strategy_path_has_symlink_component({}, (root / "link_out.txt").string()));
    EXPECT_FALSE(strategy_path_has_symlink_component({}, (root / "real/file.txt").string()));

    const nlohmann::json config = {{"work_dir", root.string()}, {"exe", (root / "stg").string()}};
    const auto configs_dir = dir_ / "sys" / "configs";
    const auto home_dir = dir_ / "home";
    for (const char* path :
         {"link_in.txt", "link_out.txt", "link_dir", "link_dir/secret.txt", "dangling"}) {
        SCOPED_TRACE(path);
        EXPECT_EQ(resolve_strategy_workspace_path(config, path, configs_dir, home_dir).status,
                  StrategyWorkspacePathStatus::Forbidden);
    }
    EXPECT_EQ(
        resolve_strategy_workspace_path(config, "real/file.txt", configs_dir, home_dir).status,
        StrategyWorkspacePathStatus::Ok);
}
#endif

TEST_F(StrategyFilesTest, RegisteredFileSymlinkCheck) {
    const auto work = dir_ / "work";
    std::filesystem::create_directories(work);
    const auto exe = write_file("work/stg_demo", "#!/bin/sh\n");
    const auto cfg = write_file("work/cfg/app.json", "{}\n");
    const nlohmann::json config = {
        {"work_dir", work.string()}, {"exe", exe.string()}, {"config_path", "cfg/app.json"}};
    EXPECT_FALSE(strategy_registered_file_has_symlink_component(config, StrategyFileKind::Config));
    EXPECT_FALSE(
        strategy_registered_file_has_symlink_component(config, StrategyFileKind::EntrySource));
    EXPECT_FALSE(strategy_registered_file_has_symlink_component(config, StrategyFileKind::Readme));
    (void)cfg;
#if !defined(_WIN32)
    const auto link = work / "cfg" / "link.json";
    std::error_code ec;
    std::filesystem::create_symlink(cfg, link, ec);
    ASSERT_FALSE(ec);
    const nlohmann::json linked = {
        {"work_dir", work.string()}, {"exe", exe.string()}, {"config_path", "cfg/link.json"}};
    EXPECT_TRUE(strategy_registered_file_has_symlink_component(linked, StrategyFileKind::Config));

    const auto exe_link = work / "stg_link";
    std::filesystem::create_symlink(exe, exe_link, ec);
    ASSERT_FALSE(ec);
    const nlohmann::json linked_exe = {{"work_dir", work.string()}, {"exe", exe_link.string()}};
    EXPECT_TRUE(
        strategy_registered_file_has_symlink_component(linked_exe, StrategyFileKind::EntrySource));

    // 根外绝对路径的父目录中间 symlink 分量同样禁止（不只查最终项）。
    const auto ext_real = dir_ / "ext_real";
    std::filesystem::create_directories(ext_real);
    write_file("ext_real/app.json", "{}\n");
    const auto ext_link = dir_ / "ext_link";
    std::filesystem::create_symlink(ext_real, ext_link, ec);
    ASSERT_FALSE(ec);
    const nlohmann::json linked_parent = {{"work_dir", work.string()},
                                          {"exe", exe.string()},
                                          {"config_path", (ext_link / "app.json").string()}};
    EXPECT_TRUE(
        strategy_registered_file_has_symlink_component(linked_parent, StrategyFileKind::Config));
#endif
}

TEST_F(StrategyFilesTest, RegisteredFileSystemDataDirsForbidden) {
    const auto work = dir_ / "work";
    std::filesystem::create_directories(work);
    const auto exe = write_file("work/stg_demo", "#!/bin/sh\n");
    const auto configs_dir = dztrader::paths::configs();
    for (const std::filesystem::path& sys_dir :
         {dztrader::paths::db(), dztrader::paths::logs(), dztrader::paths::shm(),
          dztrader::paths::cache(), dztrader::paths::home() / "flow"}) {
        SCOPED_TRACE(sys_dir.string());
        const nlohmann::json config = {{"work_dir", work.string()},
                                       {"exe", exe.string()},
                                       {"config_path", (sys_dir / "cfg.json").string()},
                                       {"readme_path", (sys_dir / "readme.md").string()}};
        for (const auto kind : {StrategyFileKind::Config, StrategyFileKind::Readme}) {
            EXPECT_EQ(resolve_strategy_file_path(config, kind, configs_dir).status,
                      StrategyPathStatus::Forbidden);
        }
        const nlohmann::json sys_exe = {{"work_dir", work.string()},
                                        {"exe", (sys_dir / "stg_demo").string()}};
        EXPECT_EQ(
            resolve_strategy_file_path(sys_exe, StrategyFileKind::EntrySource, configs_dir).status,
            StrategyPathStatus::Forbidden);
    }
}

// ============================================================================
// 文本嗅探
// ============================================================================

TEST_F(StrategyFilesTest, SniffTextByExtensionShebangAndContent) {
    // 常见文本扩展名
    for (const char* name :
         {"a.txt",  "a.md",   "a.markdown", "a.py",   "a.c",    "a.cc",  "a.cpp",  "a.cxx", "a.h",
          "a.hh",   "a.hpp",  "a.hxx",      "a.json", "a.yaml", "a.yml", "a.toml", "a.ini", "a.cfg",
          "a.conf", "a.sh",   "a.bash",     "a.zsh",  "a.log",  "a.rs",  "a.go",   "a.js",  "a.ts",
          "a.css",  "a.html", "a.htm",      "a.xml",  "a.sql",  "a.csv"}) {
        SCOPED_TRACE(name);
        EXPECT_TRUE(is_strategy_text_file(name, "hello world\n"));
    }
    // 常见二进制扩展名：即使内容是合法 ASCII 也判二进制
    for (const char* name :
         {"a.exe", "a.dll",  "a.so",    "a.dylib",  "a.o",   "a.obj", "a.a",    "a.lib",
          "a.bin", "a.dat",  "a.db",    "a.sqlite", "a.png", "a.jpg", "a.jpeg", "a.gif",
          "a.bmp", "a.webp", "a.ico",   "a.pdf",    "a.zip", "a.gz",  "a.tar",  "a.bz2",
          "a.xz",  "a.7z",   "a.rar",   "a.mp3",    "a.mp4", "a.wav", "a.avi",  "a.mov",
          "a.pyc", "a.pyd",  "a.class", "a.jar",    "a.wasm"}) {
        SCOPED_TRACE(name);
        EXPECT_FALSE(is_strategy_text_file(name, "hello world\n"));
    }
    // 未知扩展名 / 无扩展名的合法文本回退 text；shebang 首行 text
    EXPECT_TRUE(is_strategy_text_file("a.unknownext", "plain text\n"));
    EXPECT_TRUE(is_strategy_text_file("Makefile", "all:\n\techo hi\n"));
    EXPECT_TRUE(is_strategy_text_file("README", "text\n"));
    EXPECT_TRUE(is_strategy_text_file("script.unknownext", "#!/bin/sh\necho hi\n"));
    EXPECT_TRUE(is_strategy_text_file("script.py", "#!/usr/bin/env python3\nprint(1)\n"));
    // 已知二进制扩展优先于 shebang
    EXPECT_FALSE(is_strategy_text_file("script.bin", "#!/bin/sh\necho hi\n"));

    // NUL 与严格 UTF-8 检查（含文本扩展 / shebang）
    EXPECT_FALSE(is_strategy_text_file("a.txt", std::string("hi\0there", 8)));
    EXPECT_FALSE(is_strategy_text_file("script", std::string("#!/bin/sh\0", 10)));
    EXPECT_FALSE(is_strategy_text_file("a.txt", "\xFF"));
    EXPECT_FALSE(is_strategy_text_file("a.txt", "\xC0\x80"));
    EXPECT_FALSE(is_strategy_text_file("a.txt", "\xED\xA0\x80"));
    EXPECT_FALSE(is_strategy_text_file("a.txt", "\xF4\x90\x80\x80"));
    // 截断的尾字节（前缀末尾只有不完整个字符）按宽容处理，仍判文本。
    EXPECT_TRUE(is_strategy_text_file("a.txt", "\xE4\xBD"));
    EXPECT_TRUE(is_strategy_text_file("a.txt", "\xE4\xBD\xA0\xE5\xA5\xBD"));

    // 空文件 = text（已知二进制扩展仍为 binary）
    EXPECT_TRUE(is_strategy_text_file("empty", ""));
    EXPECT_TRUE(is_strategy_text_file("empty.txt", ""));
    EXPECT_FALSE(is_strategy_text_file("empty.bin", ""));

    // 8 KiB 截断处的不完整尾字节宽容；但已完整读到的续字节必须合法
    const std::string full_prefix = std::string(8191, 'a') + "\xE4";
    EXPECT_TRUE(is_strategy_text_file("a.txt", full_prefix));
    EXPECT_TRUE(is_strategy_text_file("a.txt", full_prefix + "\xBD"));
    EXPECT_FALSE(is_strategy_text_file("a.txt", full_prefix + "x"));
}

// ============================================================================
// 行尾 / UTF-8 边界
// ============================================================================

TEST_F(StrategyFilesTest, DetectLineEndings) {
    EXPECT_EQ(detect_strategy_line_ending(""), StrategyLineEnding::Lf);
    EXPECT_EQ(detect_strategy_line_ending("abc"), StrategyLineEnding::Lf);
    EXPECT_EQ(detect_strategy_line_ending("\n"), StrategyLineEnding::Lf);
    EXPECT_EQ(detect_strategy_line_ending("a\nb\n"), StrategyLineEnding::Lf);
    EXPECT_EQ(detect_strategy_line_ending("a\r\nb\r\n"), StrategyLineEnding::Crlf);
    EXPECT_EQ(detect_strategy_line_ending("a\r\nb\n"), StrategyLineEnding::Mixed);
    EXPECT_EQ(detect_strategy_line_ending("a\nb\r\n"), StrategyLineEnding::Mixed);
    EXPECT_EQ(detect_strategy_line_ending("a\rb\n"), StrategyLineEnding::Lf);
    EXPECT_EQ(detect_strategy_line_ending("a\r"), StrategyLineEnding::Lf);

    EXPECT_EQ(std::string(strategy_line_ending_name(StrategyLineEnding::Lf)), "lf");
    EXPECT_EQ(std::string(strategy_line_ending_name(StrategyLineEnding::Crlf)), "crlf");
    EXPECT_EQ(std::string(strategy_line_ending_name(StrategyLineEnding::Mixed)), "mixed");
}

TEST_F(StrategyFilesTest, AlignUtf8StartAndEnd) {
    // 字节：A(0) 你(1..3) B(4) 好(5..7) C(8)
    const std::string content =
        "A\xE4\xBD\xA0"
        "B\xE5\xA5\xBD"
        "C";
    ASSERT_EQ(content.size(), 9u);

    EXPECT_EQ(align_strategy_utf8_start(content, 0), 0u);
    EXPECT_EQ(align_strategy_utf8_start(content, 1), 1u);
    EXPECT_EQ(align_strategy_utf8_start(content, 2), 4u);
    EXPECT_EQ(align_strategy_utf8_start(content, 3), 4u);
    EXPECT_EQ(align_strategy_utf8_start(content, 4), 4u);
    EXPECT_EQ(align_strategy_utf8_start(content, 5), 5u);
    EXPECT_EQ(align_strategy_utf8_start(content, 6), 8u);
    EXPECT_EQ(align_strategy_utf8_start(content, 7), 8u);
    EXPECT_EQ(align_strategy_utf8_start(content, 8), 8u);
    EXPECT_EQ(align_strategy_utf8_start(content, 9), 9u);
    EXPECT_EQ(align_strategy_utf8_start(content, 100), 9u);

    EXPECT_EQ(align_strategy_utf8_end(content, 0), 0u);
    EXPECT_EQ(align_strategy_utf8_end(content, 1), 1u);
    EXPECT_EQ(align_strategy_utf8_end(content, 2), 1u);
    EXPECT_EQ(align_strategy_utf8_end(content, 3), 1u);
    EXPECT_EQ(align_strategy_utf8_end(content, 4), 4u);
    EXPECT_EQ(align_strategy_utf8_end(content, 5), 5u);  // A你B 完整字符边界
    EXPECT_EQ(align_strategy_utf8_end(content, 6), 5u);
    EXPECT_EQ(align_strategy_utf8_end(content, 7), 5u);
    EXPECT_EQ(align_strategy_utf8_end(content, 8), 8u);
    EXPECT_EQ(align_strategy_utf8_end(content, 9), 9u);
    EXPECT_EQ(align_strategy_utf8_end(content, 100), 9u);
}

// ============================================================================
// 日志尾部行对齐 / Range / percent-encode / etag
// ============================================================================

TEST_F(StrategyFilesTest, AlignLogTailRange) {
    const std::string lines = "line1\nline2\nline3\n";  // 18 字节
    ASSERT_EQ(lines.size(), 18u);

    // raw_start=8 落在 line2 中间：找其后的第一个 \n，取下一行起始（12）。
    const auto tail10 = align_strategy_log_tail_range(18, 10, std::string_view(lines).substr(8));
    EXPECT_EQ(tail10.offset, 12u);
    EXPECT_EQ(tail10.length, 6u);
    EXPECT_EQ(std::string_view(lines).substr(12), "line3\n");

    // 请求尾部 ≥ 文件大小：全文，不做行对齐。
    const auto whole = align_strategy_log_tail_range(18, 18, lines);
    EXPECT_EQ(whole.offset, 0u);
    EXPECT_EQ(whole.length, 18u);

    // raw_start=11 恰好是换行：取其后（12）。
    const auto from_newline =
        align_strategy_log_tail_range(18, 7, std::string_view(lines).substr(11));
    EXPECT_EQ(from_newline.offset, 12u);
    EXPECT_EQ(from_newline.length, 6u);

    // 没有换行时退回 raw_start。
    const auto no_newline = align_strategy_log_tail_range(10, 4, std::string_view("ghij"));
    EXPECT_EQ(no_newline.offset, 6u);
    EXPECT_EQ(no_newline.length, 4u);

    // 起点落在多字节 UTF-8 字符中间（续字节）时前移到下一字符起始。
    // 字节：x(0) \n(1) 你(2..4) z(5)；raw_start=3（你 的续字节）。
    const std::string utf8 =
        "x\n\xE4\xBD\xA0"
        "z";
    ASSERT_EQ(utf8.size(), 6u);
    const auto aligned_tail = align_strategy_log_tail_range(6, 3, std::string_view(utf8).substr(3));
    EXPECT_EQ(aligned_tail.offset, 5u);
    EXPECT_EQ(aligned_tail.length, 1u);
    EXPECT_EQ(std::string_view(utf8).substr(5), "z");

    // 空文件。
    const auto empty = align_strategy_log_tail_range(0, 10, "");
    EXPECT_EQ(empty.offset, 0u);
    EXPECT_EQ(empty.length, 0u);
}

TEST_F(StrategyFilesTest, ParseRangeHeader) {
    const auto expect_range = [](std::string_view header, std::uint64_t size, std::uint64_t offset,
                                 std::uint64_t length) {
        const auto parsed = parse_strategy_range_header(header, size);
        ASSERT_TRUE(parsed.has_value()) << header;
        EXPECT_EQ(parsed->offset, offset) << header;
        EXPECT_EQ(parsed->length, length) << header;
    };
    expect_range("bytes=0-9", 100, 0, 10);
    expect_range("bytes=90-", 100, 90, 10);
    expect_range("bytes=0-99", 100, 0, 100);
    expect_range("bytes=0-200", 100, 0, 100);
    expect_range("bytes=10-10", 100, 10, 1);
    expect_range("  bytes=1-2 ", 100, 1, 2);
    expect_range("bytes=0-", 100, 0, 100);

    for (const char* header : {"", "items=0-1", "bytes=", "bytes=-", "bytes=-5", "bytes=abc-5",
                               "bytes=0-xyz", "bytes=10-5", "bytes=100-101", "bytes=100-",
                               "bytes=0-1,2-3", "bytes=0-1-2", "bytes= 0-1", "bytes=0 -1"}) {
        SCOPED_TRACE(header);
        EXPECT_FALSE(parse_strategy_range_header(header, 100).has_value());
    }
    // 空文件任何 Range 均非法。
    for (const char* header : {"bytes=0-0", "bytes=0-", "bytes=0-1", ""}) {
        SCOPED_TRACE(header);
        EXPECT_FALSE(parse_strategy_range_header(header, 0).has_value());
    }
}

TEST_F(StrategyFilesTest, PercentEncodeFilename) {
    EXPECT_EQ(percent_encode_strategy_filename("plain-_.~AZaz09.txt"), "plain-_.~AZaz09.txt");
    EXPECT_EQ(percent_encode_strategy_filename("a b.txt"), "a%20b.txt");
    // NOLINT(non-ascii-path): pure percent-encode case
    EXPECT_EQ(percent_encode_strategy_filename("中文 名.txt"),
              "%E4%B8%AD%E6%96%87%20%E5%90%8D.txt");
    EXPECT_EQ(percent_encode_strategy_filename("a%?&=#[]"), "a%25%3F%26%3D%23%5B%5D");
    EXPECT_EQ(percent_encode_strategy_filename("目录/文件"),
              "%E7%9B%AE%E5%BD%95%2F%E6%96%87%E4%BB%B6");
}

TEST_F(StrategyFilesTest, DeriveEtagSensitiveToSizeTimeAndContent) {
    const std::string content = "abcd";
    const std::string etag = derive_strategy_file_etag(4, 100, 200, content);
    EXPECT_FALSE(etag.empty());
    EXPECT_EQ(etag.size(), 16u);
    EXPECT_EQ(derive_strategy_file_etag(4, 100, 200, content), etag);
    EXPECT_NE(derive_strategy_file_etag(5, 100, 200, content), etag);
    EXPECT_NE(derive_strategy_file_etag(4, 101, 200, content), etag);
    EXPECT_NE(derive_strategy_file_etag(4, 100, 201, content), etag);
    EXPECT_NE(derive_strategy_file_etag(4, 100, 200, "abce"), etag);
}

// ============================================================================
// 共用打开 / 读取实现：probe / segment / tail / read_strategy_file
// ============================================================================

TEST_F(StrategyFilesTest, ProbeRegularFileTextBinaryAndPrefix) {
    const auto text = write_file("text.txt", "hello\r\nworld\r\n");
    const auto text_probe = probe_strategy_regular_file(text, true);
    ASSERT_TRUE(text_probe.ok);
    EXPECT_TRUE(text_probe.is_text);
    EXPECT_EQ(text_probe.size, 14u);
    EXPECT_EQ(text_probe.text_prefix, "hello\r\nworld\r\n");

    const auto binary = write_file("data.bin", std::string("a\0b", 3));
    const auto binary_probe = probe_strategy_regular_file(binary, true);
    ASSERT_TRUE(binary_probe.ok);
    EXPECT_FALSE(binary_probe.is_text);
    EXPECT_TRUE(binary_probe.text_prefix.empty());

    const auto missing = dir_ / "missing.txt";
    EXPECT_FALSE(probe_strategy_regular_file(missing, true).ok);

    const auto directory = dir_ / "subdir";
    std::filesystem::create_directories(directory);
    EXPECT_FALSE(probe_strategy_regular_file(directory, true).ok);

    // >1 MiB 文本：前缀恰为前 1 MiB。
    const auto big = write_file("big.txt", std::string(kStrategyFileReadLimit + 5, 'A'));
    const auto big_probe = probe_strategy_regular_file(big, true);
    ASSERT_TRUE(big_probe.ok);
    EXPECT_TRUE(big_probe.is_text);
    EXPECT_EQ(big_probe.size, kStrategyFileReadLimit + 5);
    EXPECT_EQ(big_probe.text_prefix.size(), kStrategyFileReadLimit);
    EXPECT_EQ(probe_strategy_regular_file(big, false).text_prefix.size(), 0u);

    // 1 MiB 截断处落在多字节字符中间：前缀向下对齐，不拆字符。
    const std::string split_content = std::string(kStrategyFileReadLimit - 1, 'a') + "\xE4\xBD\xA0";
    const auto split = write_file("split.txt", split_content);
    const auto split_probe = probe_strategy_regular_file(split, true);
    ASSERT_TRUE(split_probe.ok);
    EXPECT_TRUE(split_probe.is_text);
    EXPECT_EQ(split_probe.text_prefix.size(), kStrategyFileReadLimit - 1);
}

TEST_F(StrategyFilesTest, ReadSegmentAndTailThroughSharedReader) {
    // 字节：A(0) 你(1..3) B(4) 好(5..7) C(8)
    const std::string utf8 =
        "A\xE4\xBD\xA0"
        "B\xE5\xA5\xBD"
        "C";
    const auto file = write_file("utf8.txt", utf8);
    ASSERT_EQ(utf8.size(), 9u);

    const auto whole = read_strategy_file_segment(file, 0, 9);
    ASSERT_TRUE(whole.ok);
    EXPECT_EQ(whole.offset, 0u);
    EXPECT_EQ(whole.length, 9u);
    EXPECT_EQ(whole.content, utf8);
    EXPECT_EQ(whole.file_size, 9u);

    // 终点拆字符：向下对齐到字符起始（只返回 "A"）。
    const auto split_end = read_strategy_file_segment(file, 0, 2);
    ASSERT_TRUE(split_end.ok);
    EXPECT_EQ(split_end.offset, 0u);
    EXPECT_EQ(split_end.length, 1u);
    EXPECT_EQ(split_end.content, "A");

    // 起点落在续字节：前移到下一字符起始（offset 2 -> 4），终点按请求窗口对齐。
    const auto mid_start = read_strategy_file_segment(file, 2, 5);
    ASSERT_TRUE(mid_start.ok);
    EXPECT_EQ(mid_start.offset, 4u);
    EXPECT_EQ(mid_start.length, 1u);
    EXPECT_EQ(mid_start.content, "B");

    // 起点在字符起始但 limit 拆字符：该字符整个不返回。
    const auto zero_length = read_strategy_file_segment(file, 1, 2);
    ASSERT_TRUE(zero_length.ok);
    EXPECT_EQ(zero_length.offset, 1u);
    EXPECT_EQ(zero_length.length, 0u);
    EXPECT_TRUE(zero_length.content.empty());

    const auto from_a0 = read_strategy_file_segment(file, 3, 100);
    ASSERT_TRUE(from_a0.ok);
    EXPECT_EQ(from_a0.offset, 4u);
    EXPECT_EQ(from_a0.length, 5u);
    EXPECT_EQ(from_a0.content,
              "B\xE5\xA5\xBD"
              "C");

    const auto at_end = read_strategy_file_segment(file, 9, 3);
    ASSERT_TRUE(at_end.ok);
    EXPECT_EQ(at_end.offset, 9u);
    EXPECT_EQ(at_end.length, 0u);
    EXPECT_TRUE(at_end.content.empty());

    const auto beyond_end = read_strategy_file_segment(file, 100, 3);
    ASSERT_TRUE(beyond_end.ok);
    EXPECT_EQ(beyond_end.offset, 9u);
    EXPECT_EQ(beyond_end.length, 0u);
    EXPECT_TRUE(beyond_end.content.empty());

    EXPECT_FALSE(read_strategy_file_segment(dir_ / "missing.txt", 0, 10).ok);

    // 尾部读取：与 align_strategy_log_tail_range 同一规则。
    const auto log = write_file("app.log", "line1\nline2\nline3\n");
    const auto tail = read_strategy_file_tail(log, 10);
    ASSERT_TRUE(tail.ok);
    EXPECT_EQ(tail.file_size, 18u);
    EXPECT_EQ(tail.offset, 12u);
    EXPECT_EQ(tail.length, 6u);
    EXPECT_EQ(tail.content, "line3\n");

    const auto whole_tail = read_strategy_file_tail(log, 18);
    ASSERT_TRUE(whole_tail.ok);
    EXPECT_EQ(whole_tail.offset, 0u);
    EXPECT_EQ(whole_tail.length, 18u);
    EXPECT_EQ(whole_tail.content, "line1\nline2\nline3\n");

    const auto empty = write_file("empty.log", "");
    const auto empty_tail = read_strategy_file_tail(empty, 10);
    ASSERT_TRUE(empty_tail.ok);
    EXPECT_EQ(empty_tail.file_size, 0u);
    EXPECT_EQ(empty_tail.offset, 0u);
    EXPECT_EQ(empty_tail.length, 0u);
    EXPECT_TRUE(empty_tail.content.empty());

    EXPECT_FALSE(read_strategy_file_tail(dir_ / "missing.log", 10).ok);
}

TEST_F(StrategyFilesTest, ConfigReadEtagMatchesDerivedPrefixEtag) {
    const auto cfg = write_file("cfg/app.json", "{\"a\": 1}\n");
    const auto read = read_strategy_file(cfg, StrategyFileKind::Config);
    ASSERT_EQ(read.status, StrategyFileReadStatus::Ok);
    EXPECT_FALSE(read.truncated);
    const auto probe = probe_strategy_regular_file(cfg, true);
    ASSERT_TRUE(probe.ok);
    ASSERT_TRUE(probe.is_text);
    EXPECT_EQ(read.etag, derive_strategy_file_etag(probe.size, probe.mtime_sec, probe.mtime_nsec,
                                                   probe.text_prefix));
    EXPECT_FALSE(format_strategy_file_mtime(cfg).empty());

    // Config 超 1 MiB → TooLarge；非 Config → 截断 1 MiB 且 truncated=true。
    const auto big_cfg = write_file("cfg/big.json", std::string(kStrategyFileReadLimit + 1, 'J'));
    const auto too_large = read_strategy_file(big_cfg, StrategyFileKind::Config);
    EXPECT_EQ(too_large.status, StrategyFileReadStatus::TooLarge);
    EXPECT_TRUE(too_large.content.empty());

    const auto big_readme = write_file("big.md", std::string(kStrategyFileReadLimit + 5, 'R'));
    const auto truncated_read = read_strategy_file(big_readme, StrategyFileKind::Readme);
    EXPECT_EQ(truncated_read.status, StrategyFileReadStatus::Ok);
    EXPECT_TRUE(truncated_read.truncated);
    EXPECT_EQ(truncated_read.content.size(), kStrategyFileReadLimit);

    EXPECT_EQ(read_strategy_file(dir_ / "missing.json", StrategyFileKind::Config).status,
              StrategyFileReadStatus::NotFound);
}

TEST_F(StrategyFilesTest, EtagFromProbeMatchesConfigReadAndTracksChanges) {
    const auto cfg = write_file("cfg/app.json", "{\"a\": 1}\n");
    const auto probe = probe_strategy_regular_file(cfg, /*with_text_prefix=*/true);
    ASSERT_TRUE(probe.ok);
    ASSERT_TRUE(probe.is_text);
    const std::string etag = strategy_file_etag_from_probe(probe);
    EXPECT_EQ(etag.size(), 16u);
    // 独立读取路径 `read_strategy_file(Config)` 的 etag 与 probe 派生同值（GET 读取口径）。
    const auto read = read_strategy_file(cfg, StrategyFileKind::Config);
    ASSERT_EQ(read.status, StrategyFileReadStatus::Ok);
    EXPECT_EQ(read.etag, etag);

    // 内容变化 → probe 派生 etag 与读回口径同步变化（且不同于旧值）。
    write_file("cfg/app.json", "{\"a\": 2}\n");
    const auto changed_probe = probe_strategy_regular_file(cfg, /*with_text_prefix=*/true);
    ASSERT_TRUE(changed_probe.ok);
    const std::string changed_etag = strategy_file_etag_from_probe(changed_probe);
    EXPECT_NE(changed_etag, etag);
    const auto changed_read = read_strategy_file(cfg, StrategyFileKind::Config);
    ASSERT_EQ(changed_read.status, StrategyFileReadStatus::Ok);
    EXPECT_EQ(changed_read.etag, changed_etag);

    // 二进制文件（前缀为空）与失败探测：返回稳定 16 位十六进制串且互不相同。
    const auto binary = write_file("data.bin", std::string("a\0b", 3));
    const auto binary_probe = probe_strategy_regular_file(binary, /*with_text_prefix=*/true);
    ASSERT_TRUE(binary_probe.ok);
    EXPECT_FALSE(binary_probe.is_text);
    const std::string binary_etag = strategy_file_etag_from_probe(binary_probe);
    EXPECT_EQ(binary_etag.size(), 16u);
    EXPECT_NE(binary_etag, changed_etag);
    StrategyFileProbe failed_probe;
    const std::string failed_etag = strategy_file_etag_from_probe(failed_probe);
    EXPECT_EQ(failed_etag.size(), 16u);
    EXPECT_NE(failed_etag, binary_etag);
}

}  // namespace
}  // namespace dztrader::webui
