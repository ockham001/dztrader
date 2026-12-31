/**
 * @file strategy_config_test.cpp
 * @brief 策略配置校验 / 可编辑判定 / 原子写纯函数测试（契约 rest §2.14，issue #1009 / #1315）。
 *
 * 覆盖：JSON / TOML / INI / YAML / TXT 语法与行列定位、空内容与 1 MiB 边界、
 * XML / 未知扩展名拒绝、`edit_block_code` 条件表、原子写（复用共享原语）内容 / etag /
 * 无临时残留 / 失败不破坏原文件、配置保存确认门禁顺序（#1315）、上传配置字节保存
 * （无 etag / 目标可不存在，`save_registered_config_bytes`，#1315）。
 */

#include "strategy_config.h"

#include "strategy_files.h"
#include "test_temp_dir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace dztrader::webui {
namespace {

constexpr std::size_t kLimit = kStrategyFileReadLimit;

class StrategyConfigTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_strategy_config_test");
        std::filesystem::create_directories(dir_);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    static std::string read_file_bytes(const std::filesystem::path& path) {
        std::ifstream ifs(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    }

    static void write_file_bytes(const std::filesystem::path& path, std::string_view content) {
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    }

    static std::vector<std::string> directory_names(const std::filesystem::path& path) {
        std::vector<std::string> names;
        for (const auto& entry : std::filesystem::directory_iterator(path)) {
            names.push_back(entry.path().filename().string());
        }
        std::sort(names.begin(), names.end());
        return names;
    }

    static std::string config_etag(const std::filesystem::path& path) {
        const auto read = read_strategy_file(path, StrategyFileKind::Config);
        return read.status == StrategyFileReadStatus::Ok ? read.etag : std::string();
    }

    static void expect_ok(const StrategyConfigValidateResult& result) {
        EXPECT_EQ(result.status, StrategyConfigValidateStatus::Ok);
        EXPECT_FALSE(result.line.has_value());
        EXPECT_FALSE(result.column.has_value());
        EXPECT_TRUE(result.error.empty());
    }

    static void expect_syntax_error(const StrategyConfigValidateResult& result,
                                    int expected_line,
                                    int expected_column) {
        EXPECT_EQ(result.status, StrategyConfigValidateStatus::InvalidSyntax);
        ASSERT_TRUE(result.line.has_value());
        ASSERT_TRUE(result.column.has_value());
        EXPECT_EQ(*result.line, expected_line);
        EXPECT_EQ(*result.column, expected_column);
        ASSERT_FALSE(result.error.empty());
        EXPECT_GE(static_cast<unsigned char>(result.error.front()), 'a');
        EXPECT_LE(static_cast<unsigned char>(result.error.front()), 'z');
        EXPECT_NE(result.error.back(), '.');
    }
};

// ============================================================================
// JSON
// ============================================================================

TEST_F(StrategyConfigTest, ValidateJsonContent) {
    expect_ok(validate_strategy_config_content("cfg.json", R"({"a": 1, "b": [true, null]})"));

    // 空内容按 JSON 语法错误拒绝（line 1, column 1）。
    expect_syntax_error(validate_strategy_config_content("cfg.json", ""), 1, 1);

    // 换行定位：第三行行首的 `}` 非法。
    expect_syntax_error(validate_strategy_config_content("cfg.json", "{\n  \"a\": \n}"), 3, 1);

    const auto trailing = validate_strategy_config_content("cfg.json", "{\"a\": 1,}");
    EXPECT_EQ(trailing.status, StrategyConfigValidateStatus::InvalidSyntax);
    ASSERT_TRUE(trailing.line.has_value());
    EXPECT_EQ(*trailing.line, 1);
    ASSERT_FALSE(trailing.error.empty());
}

// ============================================================================
// TOML
// ============================================================================

TEST_F(StrategyConfigTest, ValidateTomlContent) {
    expect_ok(validate_strategy_config_content("cfg.toml", ""));
    expect_ok(validate_strategy_config_content("cfg.toml", "key = \"value\"\n[table]\nnum = 42\n"));

    // `key =` 缺值：错误定位在等号后（line 1, column 6）。
    expect_syntax_error(validate_strategy_config_content("cfg.toml", "key ="), 1, 6);

    // 未闭合表头 `[bad`：期望 `]` 的位置（line 1, column 5）。
    expect_syntax_error(validate_strategy_config_content("cfg.toml", "[bad\nkey = 1"), 1, 5);
}

// ============================================================================
// INI（轻量自写规则）
// ============================================================================

TEST_F(StrategyConfigTest, ValidateIniContentAcceptsValidForms) {
    expect_ok(validate_strategy_config_content("cfg.ini", ""));
    expect_ok(validate_strategy_config_content("cfg.ini", "\n   \n\t\n"));
    expect_ok(validate_strategy_config_content(
        "cfg.ini", "; comment\n  # indented comment\n[server]\nhost: 127.0.0.1\nport = 8080\n"));
    // value 任意：分隔符后的内容原样接受，`=`/`:` 均可作分隔符。
    expect_ok(validate_strategy_config_content("cfg.ini", "key = a=b:c\nother: x = y\n"));
    // CRLF 行尾。
    expect_ok(validate_strategy_config_content("cfg.ini", "[s]\r\nkey = value\r\n"));
}

TEST_F(StrategyConfigTest, ValidateIniContentReportsLineColumn) {
    // 未闭合节头：行首 `[`（line 1, column 1）。
    expect_syntax_error(validate_strategy_config_content("cfg.ini", "[section\nkey = value"), 1, 1);
    // 空节名：`]` 位置（line 1, column 2）。
    expect_syntax_error(validate_strategy_config_content("cfg.ini", "[]"), 1, 2);
    // 节头同行闭合后有多余内容：多余字符起始（line 1, column 5）。
    expect_syntax_error(validate_strategy_config_content("cfg.ini", "[a] trailing"), 1, 5);
    // 节名内出现 `[`（line 1, column 3）。
    expect_syntax_error(validate_strategy_config_content("cfg.ini", "[a[b]"), 1, 3);
    // 缺分隔符：行首（line 1, column 1）。
    expect_syntax_error(validate_strategy_config_content("cfg.ini", "key"), 1, 1);
    // 空 key：分隔符位置（line 1, column 3）。
    expect_syntax_error(validate_strategy_config_content("cfg.ini", "  = value"), 1, 3);
    // 第二行错误。
    expect_syntax_error(validate_strategy_config_content("cfg.ini", "key = value\n[bad"), 2, 1);
}

// ============================================================================
// YAML
// ============================================================================

TEST_F(StrategyConfigTest, ValidateYamlContent) {
    for (const char* path : {"cfg.yaml", "cfg.yml"}) {
        expect_ok(validate_strategy_config_content(path, ""));
        expect_ok(validate_strategy_config_content(path, "key: value\nlist:\n  - 1\n  - 2\n"));
    }

    // 未闭合 flow sequence：yaml-cpp mark 为 0 起始，对外转 1 起始（mark line=1,col=0 → 2,1）。
    expect_syntax_error(validate_strategy_config_content("cfg.yaml", "key: [1, 2\n"), 2, 1);

    // 缩进缺失导致非法 map value：mark line=1,col=3 → 1 起始 2,4。
    expect_syntax_error(validate_strategy_config_content("cfg.yml", "a: b\n  c: d\n"), 2, 4);
}

// ============================================================================
// TXT（严格 UTF-8 + 非二进制）
// ============================================================================

TEST_F(StrategyConfigTest, ValidateTxtContentAcceptsUtf8AndWhitespaceControls) {
    expect_ok(validate_strategy_config_content("cfg.txt", ""));
    expect_ok(validate_strategy_config_content("cfg.txt", "hello\tworld\n\r\f"));
    // 合法多字节 UTF-8（中文 3 字节 / emoji 4 字节）。
    expect_ok(validate_strategy_config_content("cfg.txt", "策略配置 ok \xF0\x9F\x98\x80"));
}

TEST_F(StrategyConfigTest, ValidateTxtContentRejectsInvalidUtf8) {
    // 孤立续字节。
    expect_syntax_error(validate_strategy_config_content("cfg.txt", std::string("\x80", 1)), 1, 1);
    // 截断的两字节序列。
    expect_syntax_error(validate_strategy_config_content("cfg.txt", std::string("\xC3", 1)), 1, 1);
    // 过长编码（overlong `C0 AF`）。
    expect_syntax_error(validate_strategy_config_content("cfg.txt", std::string("\xC0\xAF", 2)), 1,
                        1);
    // 代理区（U+D800 编码为 `ED A0 80`）。
    expect_syntax_error(validate_strategy_config_content("cfg.txt", std::string("\xED\xA0\x80", 3)),
                        1, 1);
    // 超出 U+10FFFF（`F4 90 80 80`）。
    expect_syntax_error(
        validate_strategy_config_content("cfg.txt", std::string("\xF4\x90\x80\x80", 4)), 1, 1);

    // 第二行行首的非法字节。
    expect_syntax_error(validate_strategy_config_content("cfg.txt", std::string("ok\n\xC3\x28", 4)),
                        2, 1);
}

TEST_F(StrategyConfigTest, ValidateTxtContentRejectsNulAndBinaryControls) {
    // NUL（line 1, column 2）。
    expect_syntax_error(validate_strategy_config_content("cfg.txt", std::string("a\0b", 3)), 1, 2);
    // 未豁免的 C0 控制字节 0x01（line 1, column 4）。
    expect_syntax_error(validate_strategy_config_content("cfg.txt", std::string("a\tb\x01", 4)), 1,
                        4);
    // 豁免的 \t \n \r \f 已在合法用例覆盖；其余 C0（0x1F）拒绝。
    expect_syntax_error(validate_strategy_config_content("cfg.txt", std::string("x\x1F", 2)), 1, 2);
}

// ============================================================================
// 扩展名 / 大小边界
// ============================================================================

TEST_F(StrategyConfigTest, ValidateUnsupportedFormatsAndCaseInsensitiveExtensions) {
    for (const char* path : {"cfg.xml", "cfg.conf", "cfg", "cfg.json.bak", "cfg.ini.txt2"}) {
        const auto result = validate_strategy_config_content(path, "content");
        EXPECT_EQ(result.status, StrategyConfigValidateStatus::UnsupportedFormat) << path;
        EXPECT_FALSE(result.error.empty());
        EXPECT_FALSE(result.line.has_value());
        EXPECT_FALSE(result.column.has_value());
    }
    // 扩展名按小写匹配。
    expect_ok(validate_strategy_config_content("cfg.JSON", R"({"a": 1})"));
    expect_ok(validate_strategy_config_content("cfg.TOML", "a = 1\n"));
    expect_ok(validate_strategy_config_content("cfg.YAML", "a: 1\n"));
    expect_ok(validate_strategy_config_content("cfg.TXT", "plain text"));
}

TEST_F(StrategyConfigTest, ValidateSizeLimitTakesPrecedenceOverFormatAndSyntax) {
    // 超过 1 MiB：即使扩展名不支持 / 内容语法错误，也先报 TooLarge。
    const std::string over(kLimit + 1, ' ');
    EXPECT_EQ(validate_strategy_config_content("cfg.xml", over).status,
              StrategyConfigValidateStatus::TooLarge);
    EXPECT_EQ(validate_strategy_config_content("cfg.json", over).status,
              StrategyConfigValidateStatus::TooLarge);
    EXPECT_EQ(validate_strategy_config_content("cfg.txt", std::string(kLimit + 1, 'a')).status,
              StrategyConfigValidateStatus::TooLarge);

    // 恰好 1 MiB 的合法 JSON（trailing whitespace 合法）通过。
    std::string exact = R"({"a":1})";
    exact.append(kLimit - exact.size(), ' ');
    ASSERT_EQ(exact.size(), kLimit);
    expect_ok(validate_strategy_config_content("cfg.json", exact));

    // 恰好 1 MiB 的 TXT 通过。
    expect_ok(validate_strategy_config_content("cfg.txt", std::string(kLimit, 'a')));
}

// ============================================================================
// 可编辑条件判定
// ============================================================================

TEST_F(StrategyConfigTest, EditBlockCodeTable) {
    struct Case {
        bool enabled;
        const char* state;
        bool restart_pending;
        const char* expected;  // nullptr = allowed
    };
    const std::vector<Case> cases = {
        {false, "Stopped", false, nullptr},
        {true, "Stopped", false, "strategy_running"},
        {false, "Running", false, "strategy_running"},
        {false, "Starting", false, "strategy_running"},
        {false, "Stopping", false, "strategy_running"},
        {false, "Crashed", false, nullptr},
        {true, "Crashed", false, nullptr},
        {false, "Crashed", true, "restart_pending"},
        {false, "Running", true, "restart_pending"},
        {false, "Stopped", true, "restart_pending"},
        {true, "Stopped", true, "restart_pending"},
        {false, "", false, "strategy_running"},
        {false, "Unknown", false, "strategy_running"},
    };
    for (const auto& c : cases) {
        const auto actual = strategy_config_edit_block_code(c.enabled, c.state, c.restart_pending);
        if (c.expected == nullptr) {
            EXPECT_FALSE(actual.has_value()) << c.state;
        } else {
            ASSERT_TRUE(actual.has_value()) << c.state;
            EXPECT_EQ(*actual, c.expected) << c.state;
        }
    }
}

// ============================================================================
// 原子写
// ============================================================================

TEST_F(StrategyConfigTest, AtomicWriteUpdatesContentAndEtagMatchesReadBack) {
    const auto path = dir_ / "cfg.json";
    write_file_bytes(path, R"({"old": true})");

    const std::string first = R"({"new": 1})";
    const auto result = write_strategy_text_atomic(path, first);
    ASSERT_TRUE(result.ok);
    EXPECT_FALSE(result.etag.empty());
    EXPECT_EQ(read_file_bytes(path), first);
    const auto read = read_strategy_file(path, StrategyFileKind::Config);
    ASSERT_EQ(read.status, StrategyFileReadStatus::Ok);
    EXPECT_EQ(read.etag, result.etag);
    // 同目录无残留临时文件。
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"cfg.json"});

    // 再次写入不同内容：etag 变化且仍与读回一致。
    const std::string second = R"({"new": 2, "more": true})";
    const auto result2 = write_strategy_text_atomic(path, second);
    ASSERT_TRUE(result2.ok);
    EXPECT_NE(result2.etag, result.etag);
    EXPECT_EQ(read_file_bytes(path), second);
    EXPECT_EQ(read_strategy_file(path, StrategyFileKind::Config).etag, result2.etag);
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"cfg.json"});

    // 空内容同样可写，读回 etag 一致。
    const auto empty = write_strategy_text_atomic(path, "");
    ASSERT_TRUE(empty.ok);
    EXPECT_EQ(read_file_bytes(path), "");
    EXPECT_EQ(read_strategy_file(path, StrategyFileKind::Config).etag, empty.etag);
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"cfg.json"});
}

TEST_F(StrategyConfigTest, AtomicWriteFailureLeavesNoTempAndDoesNotCorruptTarget) {
    // 不存在的父目录：失败且不创建目录。
    const auto missing = dir_ / "no_such_dir" / "cfg.json";
    const auto missing_result = write_strategy_text_atomic(missing, "content");
    EXPECT_FALSE(missing_result.ok);
    EXPECT_TRUE(missing_result.etag.empty());
    EXPECT_FALSE(std::filesystem::exists(dir_ / "no_such_dir"));

    // 目标是目录：共享原语先把内容写入 `<path>.tmp`，再 rename 覆盖目录失败并清理
    // `<path>.tmp`；目录仍在，原目录内文件完好，无临时残留。
    const auto target_dir = dir_ / "target_dir";
    std::filesystem::create_directories(target_dir);
    write_file_bytes(target_dir / "inner.txt", "inner");
    const auto dir_result = write_strategy_text_atomic(target_dir, "content");
    EXPECT_FALSE(dir_result.ok);
    EXPECT_TRUE(std::filesystem::is_directory(target_dir));
    EXPECT_EQ(read_file_bytes(target_dir / "inner.txt"), "inner");
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"target_dir"});
    EXPECT_EQ(directory_names(target_dir), std::vector<std::string>{"inner.txt"});
}

// ============================================================================
// 共享配置保存核心（save_registered_config_content；契约 rest §2.14，issue #1314）
// ============================================================================

TEST_F(StrategyConfigTest, SaveRegisteredConfigContentOkAndEtagChains) {
    const auto path = dir_ / "cfg.json";
    write_file_bytes(path, "{\"old\": true}\n");
    const std::string old_etag = config_etag(path);
    ASSERT_FALSE(old_etag.empty());

    const std::string next = "{\"new\": 1}\n";
    const auto saved =
        save_registered_config_content(path, next, old_etag, false, "Stopped", false);
    ASSERT_EQ(saved.status, StrategyConfigSaveStatus::Ok);
    EXPECT_TRUE(saved.block_code.empty());
    EXPECT_FALSE(saved.line.has_value());
    EXPECT_FALSE(saved.column.has_value());
    EXPECT_TRUE(saved.error.empty());
    EXPECT_FALSE(saved.etag.empty());
    EXPECT_NE(saved.etag, old_etag);
    EXPECT_EQ(read_file_bytes(path), next);
    EXPECT_EQ(config_etag(path), saved.etag);
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"cfg.json"});

    // 新 etag 可继续保存；Crashed && restart_pending=false 且 enabled=true 也允许（按契约）。
    const std::string next2 = "{\"new\": 2, \"more\": true}\n";
    const auto saved2 =
        save_registered_config_content(path, next2, saved.etag, true, "Crashed", false);
    ASSERT_EQ(saved2.status, StrategyConfigSaveStatus::Ok);
    EXPECT_NE(saved2.etag, saved.etag);
    EXPECT_EQ(read_file_bytes(path), next2);
    EXPECT_EQ(config_etag(path), saved2.etag);
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"cfg.json"});
}

TEST_F(StrategyConfigTest, SaveRegisteredConfigContentBlockedByStateMachine) {
    const auto path = dir_ / "cfg.json";
    write_file_bytes(path, "{\"old\": true}\n");
    const std::string original = read_file_bytes(path);
    const std::string original_etag = config_etag(path);
    ASSERT_FALSE(original_etag.empty());

    struct Case {
        bool enabled;
        const char* state;
        bool restart_pending;
        const char* block_code;
    };
    const std::vector<Case> cases = {
        {false, "Starting", false, "strategy_running"},
        {false, "Running", false, "strategy_running"},
        {false, "Stopping", false, "strategy_running"},
        {true, "Stopped", false, "strategy_running"},
        {false, "Crashed", true, "restart_pending"},
        {true, "Crashed", true, "restart_pending"},
        {false, "Stopped", true, "restart_pending"},
        {true, "Stopped", true, "restart_pending"},
        {false, "Running", true, "restart_pending"},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.state);
        // 门禁先于 etag 与语法校验：错 etag + 非法内容仍报 Blocked 且不落盘。
        const auto result = save_registered_config_content(path, "{bad", "stale-etag", c.enabled,
                                                           c.state, c.restart_pending);
        EXPECT_EQ(result.status, StrategyConfigSaveStatus::Blocked) << c.state;
        EXPECT_EQ(result.block_code, c.block_code) << c.state;
        EXPECT_TRUE(result.etag.empty());
        EXPECT_EQ(read_file_bytes(path), original);
    }
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"cfg.json"});
}

TEST_F(StrategyConfigTest, SaveRegisteredConfigContentEtagMismatchBeforeValidation) {
    const auto path = dir_ / "cfg.json";
    write_file_bytes(path, "{\"old\": true}\n");
    const std::string original = read_file_bytes(path);

    const auto mismatch =
        save_registered_config_content(path, "{bad", "stale-etag", false, "Stopped", false);
    EXPECT_EQ(mismatch.status, StrategyConfigSaveStatus::EtagMismatch);
    EXPECT_TRUE(mismatch.block_code.empty());
    EXPECT_FALSE(mismatch.line.has_value());
    EXPECT_FALSE(mismatch.column.has_value());
    EXPECT_TRUE(mismatch.error.empty());
    EXPECT_TRUE(mismatch.etag.empty());
    EXPECT_EQ(read_file_bytes(path), original);
}

TEST_F(StrategyConfigTest, SaveRegisteredConfigContentValidationBranches) {
    const std::string original = "{\"old\": true}\n";

    // InvalidSyntax：带 1 起始 line / column 与可读 error。
    const auto json_path = dir_ / "bad.json";
    write_file_bytes(json_path, "old\n");
    const std::string json_etag = config_etag(json_path);
    ASSERT_FALSE(json_etag.empty());
    const auto invalid = save_registered_config_content(json_path, "{\n  \"a\": \n}", json_etag,
                                                        false, "Stopped", false);
    EXPECT_EQ(invalid.status, StrategyConfigSaveStatus::InvalidSyntax);
    ASSERT_TRUE(invalid.line.has_value());
    ASSERT_TRUE(invalid.column.has_value());
    EXPECT_EQ(*invalid.line, 3);
    EXPECT_EQ(*invalid.column, 1);
    ASSERT_FALSE(invalid.error.empty());
    EXPECT_GE(static_cast<unsigned char>(invalid.error.front()), 'a');
    EXPECT_LE(static_cast<unsigned char>(invalid.error.front()), 'z');
    EXPECT_NE(invalid.error.back(), '.');
    EXPECT_TRUE(invalid.etag.empty());
    EXPECT_EQ(read_file_bytes(json_path), "old\n");

    // TooLarge：新内容 > 1 MiB 先于语法校验。
    const auto over = std::string(kLimit + 1, ' ');
    const auto too_large =
        save_registered_config_content(json_path, over, json_etag, false, "Stopped", false);
    EXPECT_EQ(too_large.status, StrategyConfigSaveStatus::TooLarge);
    EXPECT_FALSE(too_large.error.empty());
    EXPECT_TRUE(too_large.etag.empty());
    EXPECT_EQ(read_file_bytes(json_path), "old\n");

    // UnsupportedFormat：.xml 与未知扩展名。
    for (const char* name : {"cfg.xml", "cfg.conf"}) {
        const auto path = dir_ / name;
        write_file_bytes(path, original);
        const std::string etag = config_etag(path);
        ASSERT_FALSE(etag.empty()) << name;
        const auto unsupported =
            save_registered_config_content(path, original, etag, false, "Stopped", false);
        EXPECT_EQ(unsupported.status, StrategyConfigSaveStatus::UnsupportedFormat) << name;
        EXPECT_FALSE(unsupported.error.empty()) << name;
        EXPECT_TRUE(unsupported.etag.empty()) << name;
        EXPECT_EQ(read_file_bytes(path), original) << name;
    }
    EXPECT_EQ(directory_names(dir_), (std::vector<std::string>{"bad.json", "cfg.conf", "cfg.xml"}));
}

TEST_F(StrategyConfigTest, SaveRegisteredConfigContentExistingTooLargeAndMissing) {
    // 既有配置 > 1 MiB → ExistingTooLarge（读取先于可编辑门禁 / etag / 内容校验）。
    const auto big = dir_ / "big.json";
    write_file_bytes(big, std::string(kLimit + 1, 'a'));
    const auto existing_too_large =
        save_registered_config_content(big, "{\"a\": 1}\n", "stale-etag", false, "Running", true);
    EXPECT_EQ(existing_too_large.status, StrategyConfigSaveStatus::ExistingTooLarge);
    EXPECT_TRUE(existing_too_large.etag.empty());
    EXPECT_EQ(read_file_bytes(big).size(), kLimit + 1);

    // 目标不存在 → Missing（同样先于门禁 / etag / 内容校验）。
    const auto missing = dir_ / "missing.json";
    const auto missing_result = save_registered_config_content(
        missing, "{\"a\": 1}\n", "stale-etag", false, "Running", true);
    EXPECT_EQ(missing_result.status, StrategyConfigSaveStatus::Missing);
    EXPECT_TRUE(missing_result.etag.empty());
    EXPECT_FALSE(std::filesystem::exists(missing));
    EXPECT_EQ(directory_names(dir_), (std::vector<std::string>{"big.json"}));
}

TEST_F(StrategyConfigTest, SaveRegisteredConfigContentWriteFailedKeepsOldFile) {
    const auto path = dir_ / "cfg.json";
    write_file_bytes(path, "{\"old\": true}\n");
    const std::string etag = config_etag(path);
    ASSERT_FALSE(etag.empty());
    // 目标旁的非空目录占住 `<path>.tmp`：落盘原语打开失败，不得破坏旧文件或清理该目录。
    const auto temp_dir = dir_ / "cfg.json.tmp";
    std::filesystem::create_directories(temp_dir);
    write_file_bytes(temp_dir / "keep.txt", "keep");

    const auto result =
        save_registered_config_content(path, "{\"new\": 1}\n", etag, false, "Stopped", false);
    EXPECT_EQ(result.status, StrategyConfigSaveStatus::WriteFailed);
    EXPECT_TRUE(result.etag.empty());
    EXPECT_EQ(read_file_bytes(path), "{\"old\": true}\n");
    EXPECT_TRUE(std::filesystem::is_directory(temp_dir));
    EXPECT_EQ(read_file_bytes(temp_dir / "keep.txt"), "keep");
    EXPECT_EQ(directory_names(temp_dir), std::vector<std::string>{"keep.txt"});
    EXPECT_EQ(directory_names(dir_), (std::vector<std::string>{"cfg.json", "cfg.json.tmp"}));
}

// ============================================================================
// 配置保存确认门禁（save_registered_config_content，issue #1315）
// ============================================================================

TEST_F(StrategyConfigTest, SaveRegisteredConfigContentConfirmGateOrder) {
    const auto path = dir_ / "cfg.json";
    write_file_bytes(path, "{\"old\": true}\n");
    const std::string original = read_file_bytes(path);
    const std::string etag = config_etag(path);
    ASSERT_FALSE(etag.empty());

    // 状态门禁先于确认门禁：运行态 + 未确认 → Blocked，不是 ConfirmRequired。
    const auto blocked = save_registered_config_content(path, "{\"new\": 1}\n", etag, false,
                                                        "Running", false, /*require_confirm=*/true,
                                                        /*confirmed=*/false);
    EXPECT_EQ(blocked.status, StrategyConfigSaveStatus::Blocked);
    EXPECT_EQ(blocked.block_code, "strategy_running");
    EXPECT_TRUE(blocked.etag.empty());
    EXPECT_EQ(read_file_bytes(path), original);

    // 确认门禁先于 etag 与内容校验：错 etag + 非法内容 + 未确认 → ConfirmRequired。
    const auto confirm = save_registered_config_content(path, "{bad", "stale-etag", false,
                                                        "Stopped", false, /*require_confirm=*/true,
                                                        /*confirmed=*/false);
    EXPECT_EQ(confirm.status, StrategyConfigSaveStatus::ConfirmRequired);
    EXPECT_TRUE(confirm.block_code.empty());
    EXPECT_FALSE(confirm.line.has_value());
    EXPECT_FALSE(confirm.column.has_value());
    EXPECT_TRUE(confirm.error.empty());
    EXPECT_TRUE(confirm.etag.empty());
    EXPECT_EQ(read_file_bytes(path), original);

    // 确认后正常走 etag → 校验 → 落盘，新 etag 与读回一致。
    const auto confirmed = save_registered_config_content(
        path, "{\"new\": 1}\n", etag, false, "Stopped", false, /*require_confirm=*/true,
        /*confirmed=*/true);
    ASSERT_EQ(confirmed.status, StrategyConfigSaveStatus::Ok);
    EXPECT_FALSE(confirmed.etag.empty());
    EXPECT_EQ(read_file_bytes(path), "{\"new\": 1}\n");
    EXPECT_EQ(config_etag(path), confirmed.etag);
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"cfg.json"});

    // 已确认仍受 etag 与语法校验约束。
    const auto mismatch = save_registered_config_content(path, "{\"new\": 2}\n", "stale-etag",
                                                         false, "Stopped", false, true, true);
    EXPECT_EQ(mismatch.status, StrategyConfigSaveStatus::EtagMismatch);
    EXPECT_TRUE(mismatch.etag.empty());
    const auto invalid = save_registered_config_content(path, "{bad", confirmed.etag, false,
                                                        "Stopped", false, true, true);
    EXPECT_EQ(invalid.status, StrategyConfigSaveStatus::InvalidSyntax);
    EXPECT_EQ(read_file_bytes(path), "{\"new\": 1}\n");
}

TEST_F(StrategyConfigTest, SaveRegisteredConfigContentReadExistingPrecedesConfirmGate) {
    // 既有配置 > 1 MiB → ExistingTooLarge（先于状态 / 确认门禁），未确认也不返回 ConfirmRequired。
    const auto big = dir_ / "big.json";
    write_file_bytes(big, std::string(kLimit + 1, 'a'));
    const auto existing_too_large = save_registered_config_content(
        big, "{\"a\": 1}\n", "stale-etag", false, "Stopped", false, /*require_confirm=*/true,
        /*confirmed=*/false);
    EXPECT_EQ(existing_too_large.status, StrategyConfigSaveStatus::ExistingTooLarge);
    EXPECT_TRUE(existing_too_large.etag.empty());
    EXPECT_EQ(read_file_bytes(big).size(), kLimit + 1);

    // 目标不存在 → Missing（先于状态 / 确认门禁）。
    const auto missing = dir_ / "missing.json";
    const auto missing_result = save_registered_config_content(
        missing, "{\"a\": 1}\n", "stale-etag", false, "Running", true, /*require_confirm=*/true,
        /*confirmed=*/false);
    EXPECT_EQ(missing_result.status, StrategyConfigSaveStatus::Missing);
    EXPECT_TRUE(missing_result.etag.empty());
    EXPECT_FALSE(std::filesystem::exists(missing));
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"big.json"});
}

// ============================================================================
// 上传配置字节保存（save_registered_config_bytes，issue #1315）
// ============================================================================

TEST_F(StrategyConfigTest, SaveRegisteredConfigBytesCreatesNewAndReplacesWithEtag) {
    const auto path = dir_ / "cfg.json";
    const std::string first = "{\"new\": 1}\n";
    const auto created = save_registered_config_bytes(path, first, false, "Stopped", false);
    ASSERT_EQ(created.status, StrategyConfigSaveStatus::Ok);
    EXPECT_TRUE(created.block_code.empty());
    EXPECT_TRUE(created.error.empty());
    EXPECT_FALSE(created.line.has_value());
    EXPECT_FALSE(created.column.has_value());
    ASSERT_FALSE(created.etag.empty());
    EXPECT_EQ(read_file_bytes(path), first);
    const auto read = read_strategy_file(path, StrategyFileKind::Config);
    ASSERT_EQ(read.status, StrategyFileReadStatus::Ok);
    EXPECT_EQ(read.etag, created.etag);
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"cfg.json"});

    // 既有目标同样可替换（字节保存接口不要求先读取 etag）。
    const std::string second = "{\"new\": 2, \"more\": true}\n";
    const auto replaced = save_registered_config_bytes(path, second, false, "Stopped", false);
    ASSERT_EQ(replaced.status, StrategyConfigSaveStatus::Ok);
    EXPECT_NE(replaced.etag, created.etag);
    EXPECT_EQ(read_file_bytes(path), second);
    EXPECT_EQ(config_etag(path), replaced.etag);
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"cfg.json"});

    // 新建空 txt 配置合法（TXT 只校验 UTF-8 / 大小）。
    const auto txt = dir_ / "notes.txt";
    const auto txt_saved = save_registered_config_bytes(txt, "", false, "Stopped", false);
    ASSERT_EQ(txt_saved.status, StrategyConfigSaveStatus::Ok);
    EXPECT_EQ(read_file_bytes(txt), "");
    EXPECT_FALSE(txt_saved.etag.empty());
    EXPECT_EQ(config_etag(txt), txt_saved.etag);
}

TEST_F(StrategyConfigTest, SaveRegisteredConfigBytesGateAndConfirmOrder) {
    const auto path = dir_ / "cfg.json";
    write_file_bytes(path, "{\"old\": true}\n");
    const std::string original = read_file_bytes(path);

    struct GateCase {
        bool enabled;
        const char* state;
        bool restart_pending;
        const char* code;
    };
    const std::vector<GateCase> cases = {
        {false, "Starting", false, "strategy_running"},
        {false, "Running", false, "strategy_running"},
        {false, "Stopping", false, "strategy_running"},
        {true, "Stopped", false, "strategy_running"},
        {false, "Crashed", true, "restart_pending"},
        {true, "Crashed", true, "restart_pending"},
        {false, "Running", true, "restart_pending"},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.state);
        // 状态门禁先于确认门禁：即使未确认也先报 Blocked 与对应 block_code。
        const auto result = save_registered_config_bytes(
            path, "{\"new\": 1}\n", c.enabled, c.state, c.restart_pending, /*require_confirm=*/true,
            /*confirmed=*/false);
        EXPECT_EQ(result.status, StrategyConfigSaveStatus::Blocked) << c.state;
        EXPECT_EQ(result.block_code, c.code) << c.state;
        EXPECT_TRUE(result.etag.empty()) << c.state;
        EXPECT_EQ(read_file_bytes(path), original) << c.state;
    }

    // 确认门禁先于内容校验：未确认 + 非法内容 → ConfirmRequired。
    const auto confirm = save_registered_config_bytes(path, "{bad", false, "Stopped", false,
                                                      /*require_confirm=*/true,
                                                      /*confirmed=*/false);
    EXPECT_EQ(confirm.status, StrategyConfigSaveStatus::ConfirmRequired);
    EXPECT_TRUE(confirm.block_code.empty());
    EXPECT_FALSE(confirm.line.has_value());
    EXPECT_FALSE(confirm.column.has_value());
    EXPECT_TRUE(confirm.error.empty());
    EXPECT_TRUE(confirm.etag.empty());
    EXPECT_EQ(read_file_bytes(path), original);

    // 允许态 + 已确认 → 校验并落盘。
    const auto saved = save_registered_config_bytes(path, "{\"new\": 1}\n", false, "Stopped", false,
                                                    /*require_confirm=*/true, /*confirmed=*/true);
    ASSERT_EQ(saved.status, StrategyConfigSaveStatus::Ok);
    EXPECT_EQ(read_file_bytes(path), "{\"new\": 1}\n");
    EXPECT_EQ(config_etag(path), saved.etag);

    // Crashed && restart_pending=false 且 enabled=true 同样允许。
    const auto crashed =
        save_registered_config_bytes(path, "{\"new\": 2}\n", true, "Crashed", false, false, false);
    ASSERT_EQ(crashed.status, StrategyConfigSaveStatus::Ok);
    EXPECT_EQ(read_file_bytes(path), "{\"new\": 2}\n");
    EXPECT_EQ(config_etag(path), crashed.etag);
}

TEST_F(StrategyConfigTest, SaveRegisteredConfigBytesValidationBranches) {
    // TooLarge：新内容 > 1 MiB 先于语法校验，不创建目标。
    const auto over_path = dir_ / "big.json";
    const auto too_large = save_registered_config_bytes(over_path, std::string(kLimit + 1, ' '),
                                                        false, "Stopped", false);
    EXPECT_EQ(too_large.status, StrategyConfigSaveStatus::TooLarge);
    EXPECT_FALSE(too_large.error.empty());
    EXPECT_TRUE(too_large.etag.empty());
    EXPECT_FALSE(std::filesystem::exists(over_path));

    // UnsupportedFormat：.xml 与未知扩展名不创建目标。
    for (const char* name : {"cfg.xml", "cfg.conf"}) {
        SCOPED_TRACE(name);
        const auto path = dir_ / name;
        const auto unsupported =
            save_registered_config_bytes(path, "content", false, "Stopped", false);
        EXPECT_EQ(unsupported.status, StrategyConfigSaveStatus::UnsupportedFormat);
        EXPECT_FALSE(unsupported.error.empty());
        EXPECT_TRUE(unsupported.etag.empty());
        EXPECT_FALSE(std::filesystem::exists(path));
    }

    // InvalidSyntax：带 1 起始 line / column 与可读 error，既有目标保持原样。
    const auto existing = dir_ / "bad.json";
    write_file_bytes(existing, "old\n");
    const auto invalid =
        save_registered_config_bytes(existing, "{\n  \"a\": \n}", false, "Stopped", false);
    EXPECT_EQ(invalid.status, StrategyConfigSaveStatus::InvalidSyntax);
    ASSERT_TRUE(invalid.line.has_value());
    ASSERT_TRUE(invalid.column.has_value());
    EXPECT_EQ(*invalid.line, 3);
    EXPECT_EQ(*invalid.column, 1);
    ASSERT_FALSE(invalid.error.empty());
    EXPECT_GE(static_cast<unsigned char>(invalid.error.front()), 'a');
    EXPECT_LE(static_cast<unsigned char>(invalid.error.front()), 'z');
    EXPECT_NE(invalid.error.back(), '.');
    EXPECT_TRUE(invalid.etag.empty());
    EXPECT_EQ(read_file_bytes(existing), "old\n");
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"bad.json"});
}

TEST_F(StrategyConfigTest, SaveRegisteredConfigBytesExistingTooLargePrecedesGate) {
    const auto big = dir_ / "big.json";
    write_file_bytes(big, std::string(kLimit + 1, 'a'));
    // 既有配置 > 1 MiB → ExistingTooLarge（先于状态门禁 / 确认门禁），不覆盖既有内容。
    const auto result = save_registered_config_bytes(big, "{\"a\": 1}\n", false, "Running", true,
                                                     /*require_confirm=*/true, /*confirmed=*/false);
    EXPECT_EQ(result.status, StrategyConfigSaveStatus::ExistingTooLarge);
    EXPECT_TRUE(result.etag.empty());
    EXPECT_EQ(read_file_bytes(big).size(), kLimit + 1);
    EXPECT_EQ(directory_names(dir_), std::vector<std::string>{"big.json"});
}

TEST_F(StrategyConfigTest, SaveRegisteredConfigBytesWriteFailedKeepsTargetAbsent) {
    // 父目录不存在：原子写失败 → WriteFailed，不创建父目录 / 目标 / 临时残留。
    const auto path = dir_ / "missing_dir" / "cfg.json";
    const auto result = save_registered_config_bytes(path, "{\"a\": 1}\n", false, "Stopped", false);
    EXPECT_EQ(result.status, StrategyConfigSaveStatus::WriteFailed);
    EXPECT_TRUE(result.etag.empty());
    EXPECT_FALSE(std::filesystem::exists(dir_ / "missing_dir"));
    EXPECT_TRUE(directory_names(dir_).empty());
}

// ============================================================================
// 配置保存钩子（StrategyConfigSaveHooks，issue #1316）
// ============================================================================

TEST_F(StrategyConfigTest, SaveRegisteredConfigHooksOrderOnOkAndExceptionSafety) {
    const auto path = dir_ / "cfg.json";
    write_file_bytes(path, "{\"old\": true}\n");
    const std::string etag = config_etag(path);
    std::vector<std::string> events;
    std::string seen_before_write;
    StrategyConfigSaveHooks hooks;
    hooks.before_write = [&]() {
        events.push_back("before_write");
        seen_before_write = read_file_bytes(path);
    };
    hooks.on_result = [&](const StrategyConfigSaveResult& result) {
        events.push_back(result.status == StrategyConfigSaveStatus::Ok ? "on_result:ok"
                                                                       : "on_result:other");
    };
    const auto saved = save_registered_config_content(path, "{\"new\": 1}\n", etag, false,
                                                      "Stopped", false, false, false, hooks);
    ASSERT_EQ(saved.status, StrategyConfigSaveStatus::Ok);
    EXPECT_EQ(seen_before_write, "{\"old\": true}\n");
    EXPECT_EQ(events, (std::vector<std::string>{"before_write", "on_result:ok"}));
    EXPECT_EQ(read_file_bytes(path), "{\"new\": 1}\n");

    // bytes 入口：既有 Ok 先 before_write 再 on_result:ok。
    events.clear();
    const auto replaced = save_registered_config_bytes(path, "{\"new\": 2}\n", false, "Stopped",
                                                       false, false, false, hooks);
    ASSERT_EQ(replaced.status, StrategyConfigSaveStatus::Ok);
    EXPECT_EQ(events, (std::vector<std::string>{"before_write", "on_result:ok"}));
    EXPECT_EQ(read_file_bytes(path), "{\"new\": 2}\n");

    // bytes 入口新目标（既有 Missing）：不调用 before_write，只 on_result:ok。
    events.clear();
    const auto fresh = dir_ / "fresh.json";
    const auto created = save_registered_config_bytes(fresh, "{\"a\": 1}\n", false, "Stopped",
                                                      false, false, false, hooks);
    ASSERT_EQ(created.status, StrategyConfigSaveStatus::Ok);
    EXPECT_EQ(events, (std::vector<std::string>{"on_result:ok"}));
    EXPECT_EQ(read_file_bytes(fresh), "{\"a\": 1}\n");

    // 钩子抛异常被吞掉，不改变保存结果与落盘内容。
    StrategyConfigSaveHooks throwing;
    throwing.before_write = []() { throw std::runtime_error("before boom"); };
    throwing.on_result = [](const StrategyConfigSaveResult&) {
        throw std::runtime_error("result boom");
    };
    const auto still = save_registered_config_content(path, "{\"new\": 3}\n", replaced.etag, false,
                                                      "Stopped", false, false, false, throwing);
    ASSERT_EQ(still.status, StrategyConfigSaveStatus::Ok);
    EXPECT_FALSE(still.etag.empty());
    EXPECT_EQ(read_file_bytes(path), "{\"new\": 3}\n");
}

TEST_F(StrategyConfigTest, SaveRegisteredConfigHooksOnResultOncePerFailureBranch) {
    const auto path = dir_ / "cfg.json";
    write_file_bytes(path, "{\"old\": true}\n");
    const std::string original = read_file_bytes(path);
    const std::string etag = config_etag(path);
    int before_count = 0;
    std::vector<StrategyConfigSaveStatus> statuses;
    StrategyConfigSaveHooks hooks;
    hooks.before_write = [&]() { ++before_count; };
    hooks.on_result = [&](const StrategyConfigSaveResult& result) {
        statuses.push_back(result.status);
    };

    const auto blocked = save_registered_config_content(path, "{\"new\": 1}\n", etag, false,
                                                        "Running", false, false, false, hooks);
    EXPECT_EQ(blocked.status, StrategyConfigSaveStatus::Blocked);
    const auto confirm = save_registered_config_content(path, "{\"new\": 1}\n", etag, false,
                                                        "Stopped", false, true, false, hooks);
    EXPECT_EQ(confirm.status, StrategyConfigSaveStatus::ConfirmRequired);
    const auto mismatch = save_registered_config_content(path, "{\"new\": 1}\n", "bad", false,
                                                         "Stopped", false, false, false, hooks);
    EXPECT_EQ(mismatch.status, StrategyConfigSaveStatus::EtagMismatch);
    const auto syntax = save_registered_config_content(path, "{bad", etag, false, "Stopped", false,
                                                       false, false, hooks);
    EXPECT_EQ(syntax.status, StrategyConfigSaveStatus::InvalidSyntax);
    const auto missing = save_registered_config_content(
        dir_ / "missing.json", "{\"a\": 1}\n", "", false, "Stopped", false, false, false, hooks);
    EXPECT_EQ(missing.status, StrategyConfigSaveStatus::Missing);
    const auto too_large = save_registered_config_bytes(path, std::string(kLimit + 1, ' '), false,
                                                        "Stopped", false, false, false, hooks);
    EXPECT_EQ(too_large.status, StrategyConfigSaveStatus::TooLarge);
    const auto unsupported = save_registered_config_bytes(dir_ / "cfg.xml", "x", false, "Stopped",
                                                          false, false, false, hooks);
    EXPECT_EQ(unsupported.status, StrategyConfigSaveStatus::UnsupportedFormat);
    const auto write_failed = save_registered_config_bytes(
        dir_ / "no_dir" / "cfg.json", "{\"a\": 1}\n", false, "Stopped", false, false, false, hooks);
    EXPECT_EQ(write_failed.status, StrategyConfigSaveStatus::WriteFailed);
    const auto big = dir_ / "big.json";
    write_file_bytes(big, std::string(kLimit + 1, 'a'));
    const auto existing_big = save_registered_config_bytes(big, "{\"a\": 1}\n", false, "Stopped",
                                                           false, false, false, hooks);
    EXPECT_EQ(existing_big.status, StrategyConfigSaveStatus::ExistingTooLarge);

    EXPECT_EQ(before_count, 0);
    const std::vector<StrategyConfigSaveStatus> expected = {
        StrategyConfigSaveStatus::Blocked,           StrategyConfigSaveStatus::ConfirmRequired,
        StrategyConfigSaveStatus::EtagMismatch,      StrategyConfigSaveStatus::InvalidSyntax,
        StrategyConfigSaveStatus::Missing,           StrategyConfigSaveStatus::TooLarge,
        StrategyConfigSaveStatus::UnsupportedFormat, StrategyConfigSaveStatus::WriteFailed,
        StrategyConfigSaveStatus::ExistingTooLarge,
    };
    EXPECT_EQ(statuses, expected);
    EXPECT_EQ(read_file_bytes(path), original);
    EXPECT_EQ(read_file_bytes(big).size(), kLimit + 1);
}

}  // namespace
}  // namespace dztrader::webui
