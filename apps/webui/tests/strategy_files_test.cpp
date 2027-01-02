/**
 * @file strategy_files_test.cpp
 * @brief 策略文件工作区纯函数测试（契约 rest §2.14 / ADR 0099，issue #1313 / #1315）。
 *
 * 覆盖：根相对路径校验（含保留设备名 / Windows 非法字符 / 尾随点空格，issue #1315）、
 * 根解析（containment / symlink / 系统数据目录 / 存在性）、写目标解析、原始字节上传
 * 原子写（唯一临时文件 / 权限位 / 冲突 / 失败清理 / etag）、传输线程池（并发槽 / 超时 /
 * 回调恰一次 / 后台任务）、写路径占用表、sha256、文本嗅探（扩展名 / shebang / NUL /
 * 严格 UTF-8 / 截断尾字节）、行尾、UTF-8 边界对齐、日志尾部行对齐、Range 解析、filename
 * percent-encode、etag 敏感性、共用打开 / 读取实现的前缀 / 分段 / 尾部读取。
 */

#include "strategy_files.h"

#include "test_temp_dir.h"

#include <dztrader/core/path.h>
#include <dztrader/platform/strategy_register.h>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#endif

namespace dztrader::webui {
namespace {

/// 读取文件全部字节（断言用）。
std::string read_file_bytes(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

/// 目录直接子项名称（升序），用于断言无临时文件残留。
std::vector<std::string> directory_names(const std::filesystem::path& path) {
    std::vector<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator(path)) {
        names.push_back(entry.path().filename().string());
    }
    std::sort(names.begin(), names.end());
    return names;
}

/// 轮询等待条件成立（上限 timeout_ms 毫秒）；超时返回 false。
bool wait_until(const std::function<bool()>& predicate, int timeout_ms = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

/// 可阻塞 work 的闸门：work 调用 wait() 等待 release()（验证并发槽与超时）。
class Gate {
public:
    void wait() {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this] { return released_; });
    }

    void release() {
        std::lock_guard<std::mutex> lock(mutex_);
        released_ = true;
        cv_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool released_ = false;
};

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
         {"a", "a/b.txt", "sub/dir/file.py", "名字/文件.txt", "-dash", ".hidden"}) {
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

// #1315：Windows 非法字符 / 尾随点空格 / 保留设备名（大小写不敏感、可带扩展名）一律拒绝。
TEST_F(StrategyFilesTest, ValidateRelativePathRejectsReservedNamesAndWindowsInvalidChars) {
    const std::vector<std::string> bad = {
        "a:b",         "a|b",      "a?b",          "a*b",     "a<b",     "a>b",
        "a\"b",        "dir/a:b",  "dir/a|b.txt",  "CON",     "con",     "COn",
        "NUL.txt",     "nul.log",  "COM1",         "com1",    "COM9",    "LPT1",
        "lpt9.txt",    "PRN",      "AUX",          "prn.txt", "dir/CON", "dir/nul.txt",
        "CON.any.ext", "com3.log", "sub/lpt1.bin", "foo.",    "foo ",    "foo./bar",
        "foo /bar",    "dir/foo.", "dir/foo ",     "a.b.",    "a.b ",
    };
    for (const std::string& path : bad) {
        SCOPED_TRACE(path);
        EXPECT_FALSE(validate_strategy_relative_path(path).has_value()) << path;
    }
    // 合法名不误伤：保留名只作子串 / 非设备名 / 非尾随点空格 / 含内部空格。
    for (const char* path :
         {"console", "conductor.py", "COM0", "COM10", "LPT0", "LPT10", "nul_ok.txt", "a.b",
          ".hidden", "foo.bar", "name with space.txt", "sub/conductor/file.py"}) {
        SCOPED_TRACE(path);
        EXPECT_TRUE(validate_strategy_relative_path(path).has_value()) << path;
    }
}

// #1380：rename 新名单段文件名校验——复用每段语法，另要求非空且不含目录分隔符。
TEST_F(StrategyFilesTest, ValidateRenameNameIsSingleSegment) {
    for (const char* name :
         // NOLINT(non-ascii-path): pure name-validation case
         {"a", "a.txt", ".hidden", "name with space.txt", "名字.txt", "a.b", "console", "COM0",
          "nul_ok.txt"}) {
        SCOPED_TRACE(name);
        EXPECT_TRUE(is_valid_strategy_workspace_rename_name(name)) << name;
    }

    const std::vector<std::string> bad = {
        "",
        "a/b",
        "a\\b",
        "/abs",
        ".",
        "..",
        "CON",
        "con",
        "NUL.txt",
        "com1",
        "LPT9.log",
        "aux.txt",
        "a:b",
        "a|b",
        "a<b",
        "a>b",
        "a?b",
        "a*b",
        "a\"b",
        "trailing.",
        "trailing ",
        std::string("a\0b", 3),
        std::string(1, '\x01'),
        std::string(1, '\x7f'),
        std::string(4097, 'a'),
    };
    for (const std::string& name : bad) {
        SCOPED_TRACE(name);
        EXPECT_FALSE(is_valid_strategy_workspace_rename_name(name)) << name;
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

// ============================================================================
// 原始字节上传 / sha256 / 写目标解析 / 写路径占用（issue #1315）
// ============================================================================

TEST_F(StrategyFilesTest, UploadLimitIsFourMebibytes) {
    EXPECT_EQ(kStrategyUploadLimit, std::size_t{4 * 1024 * 1024});
}

TEST_F(StrategyFilesTest, Sha256HexMatchesKnownVectors) {
    EXPECT_EQ(strategy_sha256_hex(""),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(strategy_sha256_hex("abc"),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    // 含 NUL 的原始字节（非文本）按字节哈希。
    EXPECT_EQ(strategy_sha256_hex(std::string("a\0b", 3)),
              "59b271ae1bbcb1d31d41929817f4b16fb439eb4f31520b5ad1d5ce98920a7138");
    EXPECT_EQ(strategy_sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    const std::string digest = strategy_sha256_hex("abc");
    ASSERT_EQ(digest.size(), 64u);
    for (const char c : digest) {
        EXPECT_TRUE((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) << digest;
    }
}

TEST_F(StrategyFilesTest, ResolveWorkspaceWritePathTargets) {
    const auto root = dir_ / "root";
    std::filesystem::create_directories(root / "sub");
    const auto existing = write_file("root/sub/a.txt", "hello\n");
    const auto configs_dir = dir_ / "sys" / "configs";
    const auto home_dir = dir_ / "home";
    std::filesystem::create_directories(configs_dir);
    std::filesystem::create_directories(home_dir / "db");
    const nlohmann::json config = {{"work_dir", root.string()}, {"exe", (root / "stg").string()}};

    // root 自身（raw_path 空）→ Ok + exists=true + is_directory=true + relative=""。
    const auto root_result =
        resolve_strategy_workspace_write_path(config, "", configs_dir, home_dir);
    ASSERT_EQ(root_result.status, StrategyWorkspacePathStatus::Ok);
    EXPECT_EQ(root_result.normalized, platform::normalize_strategy_path(root));
    EXPECT_EQ(root_result.root_norm, platform::normalize_strategy_path(root));
    EXPECT_EQ(root_result.relative, "");
    EXPECT_TRUE(root_result.exists);
    EXPECT_TRUE(root_result.is_directory);
    EXPECT_FALSE(root_result.is_regular);

    // 已存在普通文件 → Ok exists=true is_regular=true。
    const auto file_result =
        resolve_strategy_workspace_write_path(config, "sub/a.txt", configs_dir, home_dir);
    ASSERT_EQ(file_result.status, StrategyWorkspacePathStatus::Ok);
    EXPECT_EQ(file_result.normalized, platform::normalize_strategy_path(existing));
    EXPECT_EQ(file_result.relative, "sub/a.txt");
    EXPECT_TRUE(file_result.exists);
    EXPECT_TRUE(file_result.is_regular);
    EXPECT_FALSE(file_result.is_directory);

    // 已存在目录 → Ok exists=true is_directory=true。
    const auto dir_result =
        resolve_strategy_workspace_write_path(config, "sub", configs_dir, home_dir);
    ASSERT_EQ(dir_result.status, StrategyWorkspacePathStatus::Ok);
    EXPECT_EQ(dir_result.relative, "sub");
    EXPECT_TRUE(dir_result.exists);
    EXPECT_TRUE(dir_result.is_directory);
    EXPECT_FALSE(dir_result.is_regular);

    // 父目录存在且为目录、目标不存在 → Ok exists=false（create / upload 新目标）。
    const auto new_result =
        resolve_strategy_workspace_write_path(config, "sub/new.txt", configs_dir, home_dir);
    ASSERT_EQ(new_result.status, StrategyWorkspacePathStatus::Ok);
    EXPECT_EQ(new_result.normalized, platform::normalize_strategy_path(root / "sub" / "new.txt"));
    EXPECT_EQ(new_result.relative, "sub/new.txt");
    EXPECT_FALSE(new_result.exists);
    EXPECT_FALSE(new_result.is_directory);
    EXPECT_FALSE(new_result.is_regular);

    // 父目录不存在 → NotFound。
    EXPECT_EQ(
        resolve_strategy_workspace_write_path(config, "missing/new.txt", configs_dir, home_dir)
            .status,
        StrategyWorkspacePathStatus::NotFound);
    // 父路径是普通文件（不是目录）→ NotFound。
    EXPECT_EQ(
        resolve_strategy_workspace_write_path(config, "sub/a.txt/child.txt", configs_dir, home_dir)
            .status,
        StrategyWorkspacePathStatus::NotFound);
    // 非法路径（绝对 / ..）。
    EXPECT_EQ(resolve_strategy_workspace_write_path(config, "../x", configs_dir, home_dir).status,
              StrategyWorkspacePathStatus::InvalidPath);
    EXPECT_EQ(resolve_strategy_workspace_write_path(config, "/abs", configs_dir, home_dir).status,
              StrategyWorkspacePathStatus::InvalidPath);

    // 系统数据目录 / 系统配置 → Forbidden（不依赖目标是否存在）。
    const nlohmann::json wide = {{"work_dir", dir_.string()}, {"exe", (dir_ / "stg").string()}};
    for (const char* path : {"home/db/new.db", "home/logs/new.log", "home/cache/x",
                             "sys/configs/new.json", "sys/configs/webui.json"}) {
        SCOPED_TRACE(path);
        EXPECT_EQ(resolve_strategy_workspace_write_path(wide, path, configs_dir, home_dir).status,
                  StrategyWorkspacePathStatus::Forbidden);
    }
}

#if !defined(_WIN32)
TEST_F(StrategyFilesTest, ResolveWorkspaceWritePathRejectsSymlinkTarget) {
    const auto root = dir_ / "root";
    std::filesystem::create_directories(root / "real");
    const auto existing = write_file("root/real/file.txt", "hello\n");
    const auto configs_dir = dir_ / "sys" / "configs";
    const auto home_dir = dir_ / "home";
    std::error_code ec;
    std::filesystem::create_symlink(existing, root / "link.txt", ec);
    ASSERT_FALSE(ec);
    std::filesystem::create_symlink(root / "real", root / "link_dir", ec);
    ASSERT_FALSE(ec);
    std::filesystem::create_symlink(dir_ / "missing-target", root / "dangling", ec);
    ASSERT_FALSE(ec);
    const nlohmann::json config = {{"work_dir", root.string()}, {"exe", (root / "stg").string()}};

    // 目标自身是符号链接（含悬空链接）→ Forbidden；父成分是符号链接同样 403。
    for (const char* path : {"link.txt", "dangling", "link_dir/new.txt", "link_dir/file.txt"}) {
        SCOPED_TRACE(path);
        EXPECT_EQ(resolve_strategy_workspace_write_path(config, path, configs_dir, home_dir).status,
                  StrategyWorkspacePathStatus::Forbidden);
    }
    // 正常路径仍 Ok。
    EXPECT_EQ(
        resolve_strategy_workspace_write_path(config, "real/new.txt", configs_dir, home_dir).status,
        StrategyWorkspacePathStatus::Ok);
}
#endif

TEST_F(StrategyFilesTest, UploadAtomicCreatesNewFileAndEtagMatchesGet) {
    const auto target = dir_ / "new.txt";
    const std::string bytes = "hello upload\n";
    const auto result = write_strategy_upload_atomic(target, bytes, /*replace_existing=*/false);
    ASSERT_TRUE(result.ok);
    EXPECT_FALSE(result.exists_conflict);
    ASSERT_FALSE(result.etag.empty());
    EXPECT_EQ(read_file_bytes(target), bytes);
    const auto read = read_strategy_file(target, StrategyFileKind::Config);
    ASSERT_EQ(read.status, StrategyFileReadStatus::Ok);
    EXPECT_EQ(read.etag, result.etag);
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"new.txt"});
}

TEST_F(StrategyFilesTest, UploadAtomicAcceptsEmptyNewFileAndBinaryLeavesEtagEmpty) {
    const auto empty = dir_ / "empty.txt";
    const auto empty_result = write_strategy_upload_atomic(empty, "", false);
    ASSERT_TRUE(empty_result.ok);
    EXPECT_FALSE(empty_result.etag.empty());

    const auto binary = dir_ / "data.bin";
    const std::string bytes("a\0b", 3);
    const auto binary_result = write_strategy_upload_atomic(binary, bytes, false);
    ASSERT_TRUE(binary_result.ok);
    EXPECT_FALSE(binary_result.exists_conflict);
    EXPECT_TRUE(binary_result.etag.empty());
    EXPECT_EQ(read_file_bytes(binary), bytes);
    EXPECT_EQ(directory_names(dir_), (std::vector<std::string>{"data.bin", "empty.txt"}));
}

TEST_F(StrategyFilesTest, UploadAtomicReplacesExistingAndEtagMatchesGet) {
    const auto target = write_file("cfg.json", "{\"old\": true}\n");
    const std::string bytes = "{\"new\": 1}\n";
    const auto result = write_strategy_upload_atomic(target, bytes, /*replace_existing=*/true);
    ASSERT_TRUE(result.ok);
    EXPECT_FALSE(result.exists_conflict);
    EXPECT_EQ(read_file_bytes(target), bytes);
    ASSERT_FALSE(result.etag.empty());
    const auto read = read_strategy_file(target, StrategyFileKind::Config);
    ASSERT_EQ(read.status, StrategyFileReadStatus::Ok);
    EXPECT_EQ(read.etag, result.etag);
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"cfg.json"});
}

TEST_F(StrategyFilesTest, UploadAtomicConflictWhenTargetExistsWithoutReplace) {
    const auto target = write_file("a.txt", "old");
    const auto result = write_strategy_upload_atomic(target, "new", /*replace_existing=*/false);
    EXPECT_FALSE(result.ok);
    EXPECT_TRUE(result.exists_conflict);
    EXPECT_TRUE(result.etag.empty());
    EXPECT_EQ(read_file_bytes(target), "old");
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"a.txt"});
}

TEST_F(StrategyFilesTest, UploadAtomicUsesUniqueTempFileNotFixedSuffix) {
    const auto target = dir_ / "a.txt";
    // 占住固定后缀名 `<target>.tmp`（非空目录）：唯一临时文件名不得撞上它（也不得删它）。
    write_file("a.txt.tmp/keep.txt", "keep");
    const auto result = write_strategy_upload_atomic(target, "new content", false);
    ASSERT_TRUE(result.ok);
    EXPECT_EQ(read_file_bytes(target), "new content");
    EXPECT_TRUE(std::filesystem::is_directory(dir_ / "a.txt.tmp"));
    EXPECT_EQ(read_file_bytes(dir_ / "a.txt.tmp" / "keep.txt"), "keep");
    EXPECT_EQ(directory_names(dir_), (std::vector<std::string>{"a.txt", "a.txt.tmp"}));
}

TEST_F(StrategyFilesTest, UploadAtomicFailureCleansTempAndKeepsOldTarget) {
    // 目标是目录：替换 rename 失败 → 临时文件被清理、旧目录保持原样。
    const auto target = dir_ / "target_dir";
    std::filesystem::create_directories(target);
    write_file("target_dir/inner.txt", "inner");
    const auto result = write_strategy_upload_atomic(target, "content", /*replace_existing=*/true);
    EXPECT_FALSE(result.ok);
    EXPECT_FALSE(result.exists_conflict);
    EXPECT_TRUE(result.etag.empty());
    EXPECT_TRUE(std::filesystem::is_directory(target));
    EXPECT_EQ(read_file_bytes(target / "inner.txt"), "inner");
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"target_dir"});
    EXPECT_EQ(directory_names(target), std::vector<std::string>{"inner.txt"});

    // 父目录不存在：打开临时文件失败 → !ok，不创建目录，无目标 / 无临时残留。
    const auto missing = dir_ / "missing" / "a.txt";
    const auto missing_result = write_strategy_upload_atomic(missing, "x", false);
    EXPECT_FALSE(missing_result.ok);
    EXPECT_FALSE(missing_result.exists_conflict);
    EXPECT_FALSE(std::filesystem::exists(dir_ / "missing"));
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"target_dir"});
}

#if !defined(_WIN32)
// 写入阶段失败（RLIMIT_FSIZE 使 write 返回 EFBIG）：临时文件必须清理、旧目标保持原样。
// 只读父目录 / 目标为目录只覆盖 open / rename 失败；fchmod 与 close 失败无法在不依赖 root
// 或文件系统特殊状态的条件下确定性触发（残留风险由 review 报告登记）。
TEST_F(StrategyFilesTest, UploadAtomicWriteFailureCleansTempAndKeepsOldTarget) {
    const auto target = write_file("a.txt", "old");
    ASSERT_EQ(directory_names(dir_), std::vector<std::string>{"a.txt"});

    struct rlimit original_limit{};
    ASSERT_EQ(::getrlimit(RLIMIT_FSIZE, &original_limit), 0);
    if (original_limit.rlim_cur != RLIM_INFINITY &&
        original_limit.rlim_cur <= static_cast<rlim_t>(4)) {
        GTEST_SKIP() << "process file size limit too low to trigger write failure";
    }
    // 忽略 SIGXFSZ（默认动作是终止进程）；RAII 在断言提前返回时也恢复限制与信号处理。
    struct sigaction ignore_action{};
    ignore_action.sa_handler = SIG_IGN;
    sigemptyset(&ignore_action.sa_mask);
    ignore_action.sa_flags = 0;
    struct sigaction original_action{};
    ASSERT_EQ(::sigaction(SIGXFSZ, &ignore_action, &original_action), 0);
    struct RestoreRlimitAndSignal {
        struct rlimit limit;
        struct sigaction action;
        ~RestoreRlimitAndSignal() {
            ::setrlimit(RLIMIT_FSIZE, &limit);
            ::sigaction(SIGXFSZ, &action, nullptr);
        }
    } restore{original_limit, original_action};
    (void)restore;

    struct rlimit limited = original_limit;
    limited.rlim_cur = static_cast<rlim_t>(4);  // 首次 write 写 4 字节，下一次 write 返回 EFBIG
    ASSERT_EQ(::setrlimit(RLIMIT_FSIZE, &limited), 0);

    const std::string bytes(16, 'x');
    const auto result = write_strategy_upload_atomic(target, bytes, /*replace_existing=*/true);
    EXPECT_FALSE(result.ok);
    EXPECT_FALSE(result.exists_conflict);
    EXPECT_TRUE(result.etag.empty());
    EXPECT_EQ(read_file_bytes(target), "old");
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"a.txt"});
}

TEST_F(StrategyFilesTest, UploadAtomicReplacePreservesPosixModeBits) {
    // 入口 exe：替换为二进制字节并保留可执行位，且不返回 etag（二进制）。
    const std::string old_binary("#!/bin/sh\0old", 13);
    const auto exe = write_file("stg_demo", old_binary);
    ASSERT_EQ(::chmod(exe.c_str(), 0755), 0);
    const std::string new_binary(
        "\x7f"
        "ELF\0new",
        8);
    const auto replaced = write_strategy_upload_atomic(exe, new_binary, /*replace_existing=*/true);
    ASSERT_TRUE(replaced.ok);
    EXPECT_TRUE(replaced.etag.empty());
    EXPECT_EQ(read_file_bytes(exe), new_binary);
    struct stat st{};
    ASSERT_EQ(::stat(exe.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 07777, 0755);
    EXPECT_NE(st.st_mode & S_IXUSR, 0);
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"stg_demo"});

    // 普通文本文件权限位（0640）同样原样保留。
    const auto cfg = write_file("a.conf", "old\n");
    ASSERT_EQ(::chmod(cfg.c_str(), 0640), 0);
    ASSERT_TRUE(write_strategy_upload_atomic(cfg, "new\n", true).ok);
    ASSERT_EQ(::stat(cfg.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 07777, 0640);
    EXPECT_EQ(read_file_bytes(cfg), "new\n");
}
#endif

TEST_F(StrategyFilesTest, WritePathLocksAcquireReleaseAndAtomicGroup) {
    StrategyWritePathLocks locks;
    const auto p1 = dir_ / "a.txt";
    const auto p2 = dir_ / "b.txt";
    const auto p3 = dir_ / "c.txt";
    ASSERT_TRUE(locks.try_acquire({p1, p2}));
    // 任一已占用 → 整组不占：p3 未被占（单独拿 p3 成功），p2 仍被原持有者占着。
    EXPECT_FALSE(locks.try_acquire({p2, p3}));
    EXPECT_FALSE(locks.try_acquire({p2}));
    EXPECT_TRUE(locks.try_acquire({p3}));
    locks.release({p3});
    locks.release({p1, p2});

    // 释放后可重新占；同一批重复路径去重。
    EXPECT_TRUE(locks.try_acquire({p1, p1, p2}));
    EXPECT_FALSE(locks.try_acquire({p1}));
    locks.release({p1, p2});
    EXPECT_TRUE(locks.try_acquire({p2, p3}));
    locks.release({p2, p3});
    EXPECT_TRUE(locks.try_acquire({p1}));
    locks.release({p1});
}

TEST_F(StrategyFilesTest, WritePathLocksNormalizesPathsAndDeduplicates) {
    const auto root = dir_ / "root";
    std::filesystem::create_directories(root / "sub");
    const auto target = write_file("root/sub/file.txt", "x");
    StrategyWritePathLocks locks;
    ASSERT_TRUE(locks.try_acquire({target, target}));
    // 未规范化写法（含 `.` / `..` 成分）必须命中同一占用。
    EXPECT_FALSE(locks.try_acquire({root / "sub" / "." / "file.txt"}));
    EXPECT_FALSE(locks.try_acquire({root / "sub" / ".." / "sub" / "file.txt"}));
    locks.release({platform::normalize_strategy_path(target)});
    EXPECT_TRUE(locks.try_acquire({root / "sub" / "file.txt"}));
    locks.release({root / "sub" / "file.txt"});
}

TEST_F(StrategyFilesTest, WritePathLocksRejectFromOtherThread) {
    StrategyWritePathLocks locks;
    const auto p = dir_ / "a.txt";
    ASSERT_TRUE(locks.try_acquire({p}));
    std::atomic<bool> acquired{true};
    std::thread worker([&locks, &p, &acquired] { acquired.store(locks.try_acquire({p})); });
    worker.join();
    EXPECT_FALSE(acquired.load());
    locks.release({p});
    EXPECT_TRUE(locks.try_acquire({p}));
    locks.release({p});
}

// ============================================================================
// 传输线程池（issue #1315）
// ============================================================================

TEST_F(StrategyFilesTest, TransferPoolDefaultsAndWorkerCount) {
    StrategyTransferConfig defaults;
    EXPECT_EQ(defaults.max_concurrent_transfers, std::size_t{2});
    EXPECT_EQ(defaults.transfer_timeout.count(), 120000);

    {
        StrategyTransferPool pool(StrategyTransferConfig{});
        EXPECT_EQ(pool.worker_count(), std::size_t{4});
        EXPECT_EQ(pool.active_transfers(), std::size_t{0});
    }
    {
        StrategyTransferConfig cfg;
        cfg.max_concurrent_transfers = 8;
        StrategyTransferPool pool(cfg);
        EXPECT_EQ(pool.worker_count(), std::size_t{10});  // max(4, max+2)
    }
    {
        StrategyTransferConfig cfg;
        cfg.max_concurrent_transfers = 1;
        StrategyTransferPool pool(cfg);
        EXPECT_EQ(pool.worker_count(), std::size_t{4});
    }
}

TEST_F(StrategyFilesTest, TransferPoolLimitsTransfersAndInvokesCallbacksOnce) {
    StrategyTransferConfig cfg;
    cfg.max_concurrent_transfers = 1;
    cfg.transfer_timeout = std::chrono::milliseconds(5000);
    StrategyTransferPool pool(cfg);
    auto gate = std::make_shared<Gate>();
    std::atomic<int> work_calls{0};
    std::atomic<int> complete_calls{0};
    std::atomic<int> timeout_calls{0};

    ASSERT_EQ(pool.submit_transfer(
                  [gate, &work_calls] {
                      work_calls.fetch_add(1);
                      gate->wait();
                  },
                  [&complete_calls] { complete_calls.fetch_add(1); },
                  [&timeout_calls] { timeout_calls.fetch_add(1); }),
              StrategyTransferSubmitStatus::Ok);
    EXPECT_EQ(pool.active_transfers(), std::size_t{1});

    // 第二个 transfer 在入队时即占槽（排队中也算并发）：已满 → TooManyTransfers 且 work 不执行。
    std::atomic<int> rejected_work{0};
    ASSERT_EQ(pool.submit_transfer([&rejected_work] { rejected_work.fetch_add(1); }, [] {}, [] {}),
              StrategyTransferSubmitStatus::TooManyTransfers);
    EXPECT_EQ(pool.active_transfers(), std::size_t{1});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(rejected_work.load(), 0);

    // 后台任务不占传输槽：传输槽已满仍能提交并完成，传输槽计数不变。
    std::atomic<bool> background_done{false};
    ASSERT_EQ(
        pool.submit_background([] {}, [&background_done] { background_done.store(true); }, [] {}),
        StrategyTransferSubmitStatus::Ok);
    EXPECT_TRUE(wait_until([&background_done] { return background_done.load(); }));
    EXPECT_EQ(pool.active_transfers(), std::size_t{1});

    // 传输 work 正常返回 → complete 恰一次，on_timeout 不触发，槽位释放。
    gate->release();
    EXPECT_TRUE(wait_until([&complete_calls] { return complete_calls.load() == 1; }));
    EXPECT_TRUE(wait_until([&pool] { return pool.active_transfers() == 0; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(work_calls.load(), 1);
    EXPECT_EQ(complete_calls.load(), 1);
    EXPECT_EQ(timeout_calls.load(), 0);

    // 槽位释放后可再次提交。
    std::atomic<bool> second_done{false};
    ASSERT_EQ(pool.submit_transfer([] {}, [&second_done] { second_done.store(true); }, [] {}),
              StrategyTransferSubmitStatus::Ok);
    EXPECT_TRUE(wait_until([&second_done] { return second_done.load(); }));
    EXPECT_TRUE(wait_until([&pool] { return pool.active_transfers() == 0; }));
}

TEST_F(StrategyFilesTest, TransferPoolTimeoutFiresOnceAndLateCompleteIsSuppressed) {
    StrategyTransferConfig cfg;
    cfg.max_concurrent_transfers = 1;
    cfg.transfer_timeout = std::chrono::milliseconds(50);
    StrategyTransferPool pool(cfg);
    auto gate = std::make_shared<Gate>();
    std::atomic<int> complete_calls{0};
    std::atomic<int> timeout_calls{0};
    std::atomic<int> work_done{0};

    ASSERT_EQ(pool.submit_transfer(
                  [gate, &work_done] {
                      gate->wait();
                      work_done.fetch_add(1);
                  },
                  [&complete_calls] { complete_calls.fetch_add(1); },
                  [&timeout_calls] { timeout_calls.fetch_add(1); }),
              StrategyTransferSubmitStatus::Ok);
    EXPECT_TRUE(wait_until([&timeout_calls] { return timeout_calls.load() == 1; }));
    EXPECT_TRUE(wait_until([&pool] { return pool.active_transfers() == 0; }));

    // 超时后 work 才返回：不得再调用 complete（complete / on_timeout 恰一次），槽位只释放一次。
    gate->release();
    EXPECT_TRUE(wait_until([&work_done] { return work_done.load() == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(timeout_calls.load(), 1);
    EXPECT_EQ(complete_calls.load(), 0);
    EXPECT_EQ(pool.active_transfers(), std::size_t{0});

    // 槽位仍可重新占用（不会因重复释放而错乱）。
    std::atomic<bool> next_done{false};
    ASSERT_EQ(pool.submit_transfer([] {}, [&next_done] { next_done.store(true); }, [] {}),
              StrategyTransferSubmitStatus::Ok);
    EXPECT_TRUE(wait_until([&next_done] { return next_done.load(); }));
    EXPECT_TRUE(wait_until([&pool] { return pool.active_transfers() == 0; }));
}

TEST_F(StrategyFilesTest, TransferPoolBackgroundTimesOut) {
    StrategyTransferConfig cfg;
    cfg.transfer_timeout = std::chrono::milliseconds(50);
    StrategyTransferPool pool(cfg);
    auto gate = std::make_shared<Gate>();
    std::atomic<int> complete_calls{0};
    std::atomic<int> timeout_calls{0};
    std::atomic<int> work_done{0};

    ASSERT_EQ(pool.submit_background(
                  [gate, &work_done] {
                      gate->wait();
                      work_done.fetch_add(1);
                  },
                  [&complete_calls] { complete_calls.fetch_add(1); },
                  [&timeout_calls] { timeout_calls.fetch_add(1); }),
              StrategyTransferSubmitStatus::Ok);
    EXPECT_TRUE(wait_until([&timeout_calls] { return timeout_calls.load() == 1; }));
    gate->release();
    EXPECT_TRUE(wait_until([&work_done] { return work_done.load() == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(complete_calls.load(), 0);
    EXPECT_EQ(timeout_calls.load(), 1);
    // 后台任务不占传输槽。
    EXPECT_EQ(pool.active_transfers(), std::size_t{0});
}

TEST_F(StrategyFilesTest, TransferPoolWorkExceptionStillCompletesOnce) {
    StrategyTransferConfig cfg;
    cfg.transfer_timeout = std::chrono::milliseconds(5000);
    StrategyTransferPool pool(cfg);
    std::atomic<int> complete_calls{0};
    std::atomic<int> timeout_calls{0};

    ASSERT_EQ(pool.submit_transfer([] { throw std::runtime_error("work failed"); },
                                   [&complete_calls] { complete_calls.fetch_add(1); },
                                   [&timeout_calls] { timeout_calls.fetch_add(1); }),
              StrategyTransferSubmitStatus::Ok);
    EXPECT_TRUE(wait_until([&complete_calls] { return complete_calls.load() == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(complete_calls.load(), 1);
    EXPECT_EQ(timeout_calls.load(), 0);
    EXPECT_TRUE(wait_until([&pool] { return pool.active_transfers() == 0; }));
}

TEST_F(StrategyFilesTest, TransferPoolZeroTimeoutDisablesTimeout) {
    StrategyTransferConfig cfg;
    cfg.transfer_timeout = std::chrono::milliseconds(0);
    StrategyTransferPool pool(cfg);
    auto gate = std::make_shared<Gate>();
    std::atomic<int> complete_calls{0};
    std::atomic<int> timeout_calls{0};

    ASSERT_EQ(pool.submit_transfer([gate] { gate->wait(); },
                                   [&complete_calls] { complete_calls.fetch_add(1); },
                                   [&timeout_calls] { timeout_calls.fetch_add(1); }),
              StrategyTransferSubmitStatus::Ok);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    EXPECT_EQ(timeout_calls.load(), 0);
    EXPECT_EQ(pool.active_transfers(), std::size_t{1});
    gate->release();
    EXPECT_TRUE(wait_until([&complete_calls] { return complete_calls.load() == 1; }));
    EXPECT_EQ(timeout_calls.load(), 0);
    EXPECT_TRUE(wait_until([&pool] { return pool.active_transfers() == 0; }));
}

// ============================================================================
// 审计路径标识 / 备份恢复目标解析（issue #1316）
// ============================================================================

TEST_F(StrategyFilesTest, AuditPathLabelRootKindLogsAndFallback) {
    const auto work = dir_ / "work";
    const auto configs_dir = dir_ / "configs";
    const auto out_bin = dir_ / "out_bin";
    const auto out_cfg = dir_ / "out_cfg";
    const auto out_logs = dir_ / "out_logs";
    std::filesystem::create_directories(work / "src");
    std::filesystem::create_directories(configs_dir);
    std::filesystem::create_directories(out_bin);
    std::filesystem::create_directories(out_cfg);
    std::filesystem::create_directories(out_logs / "sub");
    const auto exe = write_file("out_bin/stg", "#!/bin/sh\n");
    const auto cfg = write_file("out_cfg/cfg.json", "{\"a\": 1}\n");
    const auto readme = write_file("work/README.md", "readme\n");
    write_file("out_logs/app.log", "line\n");
    write_file("out_logs/sub/x.log", "x\n");
    const nlohmann::json config = {
        {"exe", exe.string()},           {"work_dir", work.string()},
        {"config_path", cfg.string()},   {"readme_path", "README.md"},
        {"logs_dir", out_logs.string()},
    };
    const auto label = [&](const std::filesystem::path& path) {
        return strategy_audit_path_label(config, path, configs_dir);
    };
    EXPECT_EQ(label(work / "src" / "main.py"), "src/main.py");
    EXPECT_EQ(label(readme), "README.md");
    EXPECT_EQ(label(work), "");
    EXPECT_EQ(label(exe), "kind:entry_source");
    EXPECT_EQ(label(cfg), "kind:config");
    EXPECT_EQ(label(out_logs / "app.log"), "logs:app.log");
    EXPECT_EQ(label(out_logs / "sub" / "x.log"), "logs:sub/x.log");
    EXPECT_EQ(label(dir_ / "elsewhere" / "notes.bin"), "notes.bin");
    EXPECT_EQ(label(std::filesystem::path()), "");

    // 无工作区根（无 work_dir 且无 exe）：根外登记与 logs 仍给 kind:/logs:，其余兜底文件名。
    const auto out_readme = write_file("out_readme.md", "readme\n");
    const nlohmann::json no_root = {
        {"config_path", cfg.string()},
        {"readme_path", out_readme.string()},
        {"logs_dir", out_logs.string()},
    };
    EXPECT_EQ(strategy_audit_path_label(no_root, cfg, configs_dir), "kind:config");
    EXPECT_EQ(strategy_audit_path_label(no_root, out_readme, configs_dir), "kind:readme");
    EXPECT_EQ(strategy_audit_path_label(no_root, out_logs / "app.log", configs_dir),
              "logs:app.log");
    EXPECT_EQ(strategy_audit_path_label(no_root, dir_ / "poems" / "verse.txt", configs_dir),
              "verse.txt");
}

TEST_F(StrategyFilesTest, ResolveBackupTargetPathRelativeKindLogsAndErrors) {
    const auto work = dir_ / "work";
    const auto configs_dir = dir_ / "configs";
    const auto home_dir = dir_ / "home";
    const auto out_logs = dir_ / "out_logs";
    std::filesystem::create_directories(work / "sub");
    std::filesystem::create_directories(configs_dir);
    std::filesystem::create_directories(home_dir);
    const auto exe = write_file("out_bin/stg", "#!/bin/sh\n");
    const auto cfg = write_file("out_cfg/cfg.json", "{\"a\": 1}\n");
    const auto readme = write_file("out_readme.md", "readme\n");
    const auto existing = write_file("work/a.txt", "a\n");
    write_file("out_logs/app.log", "line\n");
    const nlohmann::json config = {
        {"exe", exe.string()},           {"work_dir", work.string()},
        {"config_path", cfg.string()},   {"readme_path", readme.string()},
        {"logs_dir", out_logs.string()},
    };
    const auto resolve = [&](const nlohmann::json& cfg_json, const std::string& label) {
        return resolve_strategy_backup_target_path(cfg_json, label, configs_dir, home_dir);
    };
    const auto resolve_one = [&](const std::string& label) { return resolve(config, label); };

    // 根相对路径：已存在文件 / 待新建文件（父目录存在）。
    const auto ok = resolve_one("a.txt");
    ASSERT_EQ(ok.status, StrategyWorkspacePathStatus::Ok);
    EXPECT_EQ(ok.normalized, platform::normalize_strategy_path(existing));
    EXPECT_EQ(ok.relative, "a.txt");
    EXPECT_TRUE(ok.exists);
    EXPECT_TRUE(ok.is_regular);
    EXPECT_FALSE(ok.is_directory);

    const auto fresh = resolve_one("sub/new.txt");
    ASSERT_EQ(fresh.status, StrategyWorkspacePathStatus::Ok);
    EXPECT_FALSE(fresh.exists);
    EXPECT_EQ(fresh.relative, "sub/new.txt");

    // 非法 label：空 / 越界 / 绝对 / 空段 / 未知 kind / 非法 logs 名。
    for (const char* bad : {"", "../escape.txt", "/abs/path", "a//b", "a/../b", "kind:bogus",
                            "logs:", "logs:notlog.txt", "logs:../x.log", "logs:a/b.log"}) {
        SCOPED_TRACE(bad);
        EXPECT_EQ(resolve_one(bad).status, StrategyWorkspacePathStatus::InvalidPath);
    }

    // 已登记路径 kind:entry_source / kind:config / kind:readme。
    const auto entry = resolve_one("kind:entry_source");
    ASSERT_EQ(entry.status, StrategyWorkspacePathStatus::Ok);
    EXPECT_EQ(entry.normalized, platform::normalize_strategy_path(exe));
    EXPECT_TRUE(entry.exists);
    EXPECT_TRUE(entry.is_regular);
    const auto cfg_target = resolve_one("kind:config");
    ASSERT_EQ(cfg_target.status, StrategyWorkspacePathStatus::Ok);
    EXPECT_EQ(cfg_target.normalized, platform::normalize_strategy_path(cfg));
    EXPECT_TRUE(cfg_target.exists);
    const auto readme_target = resolve_one("kind:readme");
    ASSERT_EQ(readme_target.status, StrategyWorkspacePathStatus::Ok);
    EXPECT_EQ(readme_target.normalized, platform::normalize_strategy_path(readme));
    EXPECT_TRUE(readme_target.exists);

    // logs:<name> 目标解析为 logs_dir 下的已登记日志文件。
    const auto log_target = resolve_one("logs:app.log");
    ASSERT_EQ(log_target.status, StrategyWorkspacePathStatus::Ok);
    EXPECT_EQ(log_target.normalized, platform::normalize_strategy_path(out_logs / "app.log"));
    EXPECT_TRUE(log_target.exists);
    EXPECT_TRUE(log_target.is_regular);

    // 未登记（字段缺失）→ NotFound。
    nlohmann::json no_config = config;
    no_config.erase("config_path");
    EXPECT_EQ(resolve(no_config, "kind:config").status, StrategyWorkspacePathStatus::NotFound);
    nlohmann::json no_readme = config;
    no_readme.erase("readme_path");
    EXPECT_EQ(resolve(no_readme, "kind:readme").status, StrategyWorkspacePathStatus::NotFound);
    nlohmann::json no_logs = config;
    no_logs.erase("logs_dir");
    EXPECT_EQ(resolve(no_logs, "logs:app.log").status, StrategyWorkspacePathStatus::NotFound);

    // logs_dir 物理目录缺失 → NotFound。
    nlohmann::json missing_logs_dir = config;
    missing_logs_dir["logs_dir"] = (dir_ / "absent_logs").string();
    EXPECT_EQ(resolve(missing_logs_dir, "logs:app.log").status,
              StrategyWorkspacePathStatus::NotFound);

    // 登记路径指向入口 exe（config == exe）→ Forbidden。
    nlohmann::json forbidden = config;
    forbidden["config_path"] = exe.string();
    EXPECT_EQ(resolve(forbidden, "kind:config").status, StrategyWorkspacePathStatus::Forbidden);

#if !defined(_WIN32)
    // 相对路径目标为符号链接 → Forbidden。
    std::error_code link_ec;
    std::filesystem::create_symlink(existing, work / "link.txt", link_ec);
    ASSERT_FALSE(link_ec);
    EXPECT_EQ(resolve_one("link.txt").status, StrategyWorkspacePathStatus::Forbidden);
#endif
}

}  // namespace
}  // namespace dztrader::webui
