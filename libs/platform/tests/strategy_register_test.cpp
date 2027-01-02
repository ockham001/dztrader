// 策略注册条目业务校验（#1006 / 契约 process；路径内容校验放开见 ADR 0102）：策略 ID、
// 条目形状、入口与解释器、md_source 已注册、可选路径仅要求非空，以及 SET_PROCESS_CONFIG
// 策略业务校验。
#include <dztrader/platform/strategy_identity.h>
#include <dztrader/platform/strategy_register.h>
#include <dztrader/types.h>
#include "test_temp_dir.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace dztrader::test {

using namespace dztrader::platform;

namespace {

class StrategyRegisterValidationTest : public ::testing::Test {
protected:
    void SetUp() override {
        base_ = dztrader::test::unique_temp_dir("dz_strategy_register_test");
        std::filesystem::create_directories(base_ / "configs");
        std::filesystem::create_directories(base_ / "strat");
        exe_ = base_ / "strat" / "stg_demo";
        write_file(exe_, "#!/bin/sh\n", true);
        py_ = base_ / "strat" / "stg_py.py";
        write_file(py_, "print('hi')\n", false);
        interpreter_ = base_ / "python3";
        write_file(interpreter_, "#!/bin/sh\n", true);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(base_, ec);
    }

    static void write_file(const std::filesystem::path& path,
                           const std::string& content,
                           bool executable) {
        std::ofstream ofs(path, std::ios::binary);
        ofs << content;
        ofs.close();
#if !defined(_WIN32)
        if (executable) {
            std::filesystem::permissions(path,
                                         std::filesystem::perms::owner_exec |
                                             std::filesystem::perms::group_exec |
                                             std::filesystem::perms::others_exec,
                                         std::filesystem::perm_options::add);
        }
#else
        (void)executable;  // Windows 无 POSIX 可执行位（见 strategy_register.h 口径）
#endif
    }

    StrategyEntryContext ctx(bool md_registered = true) const {
        StrategyEntryContext context;
        context.md_source_registered = [md_registered](const std::string&) {
            return md_registered;
        };
        context.configs_dir = base_ / "configs";
        return context;
    }

    nlohmann::json minimal_entry() const {
        return nlohmann::json{{"exe", exe_.string()}, {"md_source", "dzmd_ctp"}};
    }

    std::filesystem::path base_;
    std::filesystem::path exe_;
    std::filesystem::path py_;
    std::filesystem::path interpreter_;
};

/// ASCII 大写（仅 a–z → A–Z）。
std::string ascii_upper(std::string text) {
    for (char& c : text) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    return text;
}

/// 交替大小写变体（用于验证保留名/设备名判定对混合大小写同样生效）。
std::string alternating_case(const std::string& text) {
    std::string result = text;
    bool upper = true;
    for (char& c : result) {
        if (c >= 'a' && c <= 'z' && upper) {
            c = static_cast<char>(c - 'a' + 'A');
        } else if (c >= 'A' && c <= 'Z' && !upper) {
            c = static_cast<char>(c - 'A' + 'a');
        }
        if (c != '_' && c != '.' && c != '-') {
            upper = !upper;
        }
    }
    return result;
}

}  // namespace

TEST(StrategyIdTest, AcceptsAllowedCharsetAndRejectsInvalid) {
    EXPECT_FALSE(validate_strategy_id("stg_demo").has_value());
    EXPECT_FALSE(validate_strategy_id("stg.demo-2").has_value());
    EXPECT_FALSE(validate_strategy_id(std::string(63, 'a')).has_value());
    EXPECT_TRUE(validate_strategy_id("").has_value());
    EXPECT_TRUE(validate_strategy_id(std::string(64, 'a')).has_value());
    EXPECT_TRUE(validate_strategy_id("bad/path").has_value());
    EXPECT_TRUE(validate_strategy_id("bad\\path").has_value());
    EXPECT_TRUE(validate_strategy_id("bad name").has_value());
    EXPECT_TRUE(validate_strategy_id("..").has_value());
    EXPECT_TRUE(validate_strategy_id(".").has_value());
    EXPECT_TRUE(validate_strategy_id("中文").has_value());
}

TEST(StrategyIdTest, DerivesIdFromExeBasenameAndSuffix) {
    EXPECT_EQ(derive_strategy_id_from_exe("/x/Foo.PY"), "Foo");
    EXPECT_EQ(derive_strategy_id_from_exe("/x/foo.EXE"), "foo");
    EXPECT_EQ(derive_strategy_id_from_exe("/x/foo.txt"), "foo.txt");
    EXPECT_EQ(derive_strategy_id_from_exe("/x/foo.py.exe"), "foo.py");
    EXPECT_EQ(derive_strategy_id_from_exe("/x/foo.exe.py"), "foo.exe");
    EXPECT_EQ(derive_strategy_id_from_exe("/x/.exe"), "");
    EXPECT_EQ(derive_strategy_id_from_exe("/x/.py"), "");
    EXPECT_EQ(derive_strategy_id_from_exe("/x/Alpha"), "Alpha");
    EXPECT_EQ(derive_strategy_id_from_exe("/x/sub.dir/StgCamel.Py"), "StgCamel");
    EXPECT_EQ(derive_strategy_id_from_exe("foo.EXE"), "foo");
    EXPECT_EQ(derive_strategy_id_from_exe("/x/foo.py.bak"), "foo.py.bak");
    EXPECT_EQ(derive_strategy_id_from_exe("/x/foo.exe."), "foo.exe.");
}

TEST(StrategyIdTest, KindUsesSameSuffixRuleAsIdDerivation) {
    EXPECT_EQ(infer_strategy_kind("/x/a.py"), "python");
    EXPECT_EQ(infer_strategy_kind("/x/a.PY"), "python");
    EXPECT_EQ(infer_strategy_kind("/x/a.Py"), "python");
    EXPECT_EQ(infer_strategy_kind("/x/a.py.exe"), "native");
    EXPECT_EQ(infer_strategy_kind("/x/a.exe.py"), "python");
    EXPECT_EQ(infer_strategy_kind("/x/a"), "native");
    EXPECT_EQ(infer_strategy_kind("/x/a.txt"), "native");
    EXPECT_EQ(infer_strategy_kind("/x/a.PY.BAK"), "native");
    EXPECT_TRUE(strategy_kind_matches_exe("/x/a.PY", "python"));
    EXPECT_FALSE(strategy_kind_matches_exe("/x/a.PY", "native"));
    EXPECT_TRUE(strategy_kind_matches_exe("/x/a.EXE", "native"));
    EXPECT_FALSE(strategy_kind_matches_exe("/x/a.EXE", "python"));
}

TEST(StrategyIdTest, LookupKeyIsAsciiLower) {
    EXPECT_EQ(strategy_id_lookup_key("Stg_Demo-2.X"), "stg_demo-2.x");
    EXPECT_EQ(strategy_id_lookup_key("ABC"), "abc");
    EXPECT_EQ(strategy_id_lookup_key("123-_.x"), "123-_.x");
    EXPECT_EQ(strategy_id_lookup_key(""), "");
    EXPECT_EQ(strategy_id_lookup_key("A\xC3\x89"
                                     "B"),
              "a\xC3\x89"
              "b");
}

TEST(StrategyIdTest, SegmentShapeRules) {
    for (const char* allowed :
         {"a", "A", "a1", "1a", "1", "stg_demo", "stg.demo-2", "a.b.c", "a-b_c.d_e-f", "a--b",
          "a-_b", "foo_-bar", "stg.Foo_Bar-2", "stg.stg.demo-2"}) {
        EXPECT_FALSE(validate_strategy_id(allowed).has_value()) << allowed;
    }
    const std::string max_ok = std::string(31, 'a') + "." + std::string(31, 'a');
    ASSERT_EQ(max_ok.size(), 63u);
    EXPECT_FALSE(validate_strategy_id(max_ok).has_value());
    const std::string too_long = max_ok + "a";
    EXPECT_TRUE(validate_strategy_id(too_long).has_value());

    for (const char* rejected :
         {".",        "..",       "...",      ".foo", "foo.", "foo..bar", "foo.-bar",
          "foo-.bar", "foo._bar", "foo_.bar", "-foo", "_foo", "foo-",     "foo_",
          "a-.b",     "a.-b",     "a._b",     "a_.b", "a..b", "a.b."}) {
        EXPECT_TRUE(validate_strategy_id(rejected).has_value()) << rejected;
    }
    for (const char* rejected : {"bad/path", "bad\\path", "bad name", "bad@name", "bad+name",
                                 "bad:name", "a\tb", "\x7f", "caf\xC3\xA9"}) {
        EXPECT_TRUE(validate_strategy_id(rejected).has_value()) << rejected;
    }
}

TEST(StrategyIdTest, RejectsWindowsDeviceNamesInFirstSegment) {
    std::vector<std::string> devices = {"con", "prn", "aux", "nul"};
    for (int i = 1; i <= 9; ++i) {
        devices.push_back("com" + std::to_string(i));
        devices.push_back("lpt" + std::to_string(i));
    }
    for (const auto& device : devices) {
        for (const std::string& candidate :
             {device, ascii_upper(device), alternating_case(device), device + ".x",
              ascii_upper(device) + ".X", device + ".sub.name", alternating_case(device) + ".y"}) {
            EXPECT_TRUE(validate_strategy_id(candidate).has_value()) << candidate;
        }
    }
    for (const char* allowed : {"console", "conx", "con1", "com0", "com10", "lpt0", "lpt10", "prn2",
                                "stg.con", "xxx.con", "CONN"}) {
        EXPECT_FALSE(validate_strategy_id(allowed).has_value()) << allowed;
    }
}

TEST(StrategyIdTest, EveryReservedProcessNameEntryIsRejectedAndPredicateHolds) {
    bool saw_entry = false;
    for (const auto& entry : kReservedProcessNames) {
        saw_entry = true;
        const std::string base(entry.name);
        std::vector<std::string> forms;
        if (entry.match == ReservedNameMatch::Prefix) {
            // 前缀条目的裸前缀与「前缀 + 后缀」均是保留名。
            forms = {base, base + "demo"};
        } else {
            forms = {base};
        }
        for (const auto& form : forms) {
            for (const std::string& candidate :
                 {form, ascii_upper(form), dztrader::process::ascii_lower(form),
                  alternating_case(form)}) {
                EXPECT_TRUE(is_reserved_process_name(candidate)) << candidate;
                EXPECT_TRUE(validate_strategy_id(candidate).has_value()) << candidate;
            }
        }
    }
    EXPECT_TRUE(saw_entry);

    // 精确条目加后缀不属保留名；`stg.` 开头允许；非保留名合法。
    for (const char* allowed : {"dzweb2", "dzsysmonx", "dztraderdx", "stg.foo", "STG.foo"}) {
        EXPECT_FALSE(is_reserved_process_name(allowed)) << allowed;
        EXPECT_FALSE(validate_strategy_id(allowed).has_value()) << allowed;
    }
    for (const char* rejected : {"dzmd_demo", "DZMD_demo", "dztd_demo", "DzTd_Demo"}) {
        EXPECT_TRUE(is_reserved_process_name(rejected)) << rejected;
        EXPECT_TRUE(validate_strategy_id(rejected).has_value()) << rejected;
    }
    for (const char* not_reserved : {"", "dzmd", "dztd", "alpha", "DZTRADER"}) {
        EXPECT_FALSE(is_reserved_process_name(not_reserved)) << not_reserved;
    }
}
TEST_F(StrategyRegisterValidationTest, MinimalEntryFilledWithDefaults) {
    const auto r = validate_strategy_register_entry(minimal_entry(), ctx());
    ASSERT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(r.name, "stg_demo");
    const auto& full = r.full_config;
    EXPECT_EQ(full.at("category").get<std::string>(), "strategy");
    EXPECT_EQ(full.at("exe").get<std::string>(), exe_.string());
    EXPECT_EQ(full.at("kind").get<std::string>(), "native");
    EXPECT_EQ(full.at("work_dir").get<std::string>(), exe_.parent_path().string());
    EXPECT_EQ(full.at("md_source").get<std::string>(), "dzmd_ctp");
    EXPECT_FALSE(full.at("enabled").get<bool>());
    EXPECT_TRUE(full.at("args").is_array());
    EXPECT_TRUE(full.at("args").empty());
    EXPECT_TRUE(full.at("env").is_object());
    EXPECT_TRUE(full.at("env").empty());
    EXPECT_EQ(full.at("restart").at("enabled").get<bool>(), false);
    EXPECT_EQ(full.at("restart").at("max_attempts").get<int>(), 0);
    EXPECT_EQ(full.at("restart").at("backoff_sec").get<int>(), 5);
    EXPECT_FALSE(full.contains("display_name"));
    EXPECT_FALSE(full.contains("name"));
    EXPECT_FALSE(full.contains("python"));
    EXPECT_FALSE(full.contains("config_path"));
}

TEST_F(StrategyRegisterValidationTest, RejectsMissingOrProhibitedFields) {
    // 注册载荷不得含 name/kind（由 exe 派生）及 master 写入字段（契约 process）。
    for (const char* field : {"name", "kind", "category", "enabled", "display_name"}) {
        auto e = minimal_entry();
        e[field] = field == std::string("enabled") ? nlohmann::json(false) : nlohmann::json("x");
        const auto r = validate_strategy_register_entry(e, ctx());
        EXPECT_EQ(r.code, "invalid_strategy_entry") << field;
    }

    auto missing_exe = minimal_entry();
    missing_exe.erase("exe");
    auto r = validate_strategy_register_entry(missing_exe, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    auto non_string_exe = minimal_entry();
    non_string_exe["exe"] = 7;
    r = validate_strategy_register_entry(non_string_exe, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    auto empty_exe = minimal_entry();
    empty_exe["exe"] = "";
    r = validate_strategy_register_entry(empty_exe, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    auto relative_exe = minimal_entry();
    relative_exe["exe"] = "strat/stg_demo";
    r = validate_strategy_register_entry(relative_exe, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    auto missing_md = minimal_entry();
    missing_md.erase("md_source");
    r = validate_strategy_register_entry(missing_md, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    auto non_string_md = minimal_entry();
    non_string_md["md_source"] = 7;
    r = validate_strategy_register_entry(non_string_md, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");
}

TEST_F(StrategyRegisterValidationTest, RejectsInvalidStrategyId) {
    // 派生 ID 非法 → invalid_strategy_id（先于入口存在性检查，路径无需真实存在）。
    auto e = minimal_entry();
    e["exe"] = (base_ / "strat" / "bad id").string();
    auto r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_id");

    e["exe"] = (base_ / "strat" / std::string(64, 'a')).string();
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_id");

    e["exe"] = (base_ / "con").string();  // Windows 设备名（首段）
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_id");

    e["exe"] = (base_ / "DZWEB").string();  // 系统保留进程名（大小写不敏感）
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_id");

    e["exe"] = (base_ / "dzmd_demo").string();  // 系统保留前缀
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_id");

    e["exe"] = (base_ / ".exe").string();  // 剥离 .exe 后 ID 为空串
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_id");
}

TEST_F(StrategyRegisterValidationTest, RejectsEntryNotExecutableAndManualNameKind) {
    auto e = minimal_entry();
    e["exe"] = (base_ / "strat" / "missing").string();
    auto r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "entry_not_executable");

    // 非普通文件（目录）在所有平台都会被拒。
    const auto not_a_file = base_ / "strat" / "not_a_file";
    std::filesystem::create_directories(not_a_file);
    e = minimal_entry();
    e["exe"] = not_a_file.string();
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "entry_not_executable");

#if !defined(_WIN32)
    // POSIX：普通文件但无 X_OK 位同样被拒。
    auto non_exec = base_ / "strat" / "plain_bin";
    write_file(non_exec, "x", false);
    e = minimal_entry();
    e["exe"] = non_exec.string();
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "entry_not_executable");
#endif

    // 手工 name/kind 不再读取：出现即 invalid_strategy_entry（不再有 kind-mismatch 分支）。
    e = minimal_entry();
    e["exe"] = py_.string();
    e["kind"] = "native";
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    e.erase("kind");
    e["name"] = "stg_py";
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    e.erase("name");
    e["kind"] = "bogus";
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    e["kind"] = 123;
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");
}

TEST_F(StrategyRegisterValidationTest, DerivesNameAndKindFromExeSuffix) {
    // 非 .exe/.py 扩展名保留在 ID 上；kind 为 native。
    const auto txt = base_ / "strat" / "alpha.txt";
    write_file(txt, "x", true);
    auto e = minimal_entry();
    e["exe"] = txt.string();
    auto r = validate_strategy_register_entry(e, ctx());
    ASSERT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(r.name, "alpha.txt");
    EXPECT_EQ(r.full_config.at("kind").get<std::string>(), "native");
    EXPECT_FALSE(r.full_config.contains("name"));

    // .PY 大小写不敏感剥离：Alpha.PY → name Alpha，kind python。
    const auto py_upper = base_ / "strat" / "Alpha.PY";
    write_file(py_upper, "print('hi')\n", false);
    e = minimal_entry();
    e["exe"] = py_upper.string();
    r = validate_strategy_register_entry(e, ctx());
    ASSERT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(r.name, "Alpha");
    EXPECT_EQ(r.full_config.at("kind").get<std::string>(), "python");
    EXPECT_FALSE(r.full_config.contains("name"));

    // 驼峰原样保留；.EXE 大小写不敏感剥离。
    const auto camel = base_ / "strat" / "StgCamel.EXE";
    write_file(camel, "x", true);
    e = minimal_entry();
    e["exe"] = camel.string();
    r = validate_strategy_register_entry(e, ctx());
    ASSERT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(r.name, "StgCamel");
    EXPECT_EQ(r.full_config.at("kind").get<std::string>(), "native");

    // foo.py.exe → name foo.py、kind native（kind 与 ID 同源判定末尾后缀）。
    const auto py_exe = base_ / "strat" / "foo.py.exe";
    write_file(py_exe, "x", true);
    e = minimal_entry();
    e["exe"] = py_exe.string();
    r = validate_strategy_register_entry(e, ctx());
    ASSERT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(r.name, "foo.py");
    EXPECT_EQ(r.full_config.at("kind").get<std::string>(), "native");
}

TEST_F(StrategyRegisterValidationTest, PythonStrategyAndExplicitInterpreter) {
    auto e = minimal_entry();
    e["exe"] = py_.string();
    e["python"] = interpreter_.string();
    auto r = validate_strategy_register_entry(e, ctx());
    ASSERT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(r.name, "stg_py");
    EXPECT_EQ(r.full_config.at("kind").get<std::string>(), "python");
    EXPECT_EQ(r.full_config.at("python").get<std::string>(), interpreter_.string());

    // 未探测到解释器时允许登记（不提供 python）。
    auto no_python = minimal_entry();
    no_python["exe"] = py_.string();
    r = validate_strategy_register_entry(no_python, ctx());
    EXPECT_TRUE(r.ok()) << r.error;

    // 显式 python 不存在/不可执行 -> python_not_executable。
    auto bad_py = minimal_entry();
    bad_py["exe"] = py_.string();
    bad_py["python"] = (base_ / "python_missing").string();
    r = validate_strategy_register_entry(bad_py, ctx());
    EXPECT_EQ(r.code, "python_not_executable");

    bad_py["python"] = (base_ / "strat" / "not_a_file");
    std::filesystem::create_directories(base_ / "strat" / "not_a_file");
    r = validate_strategy_register_entry(bad_py, ctx());
    EXPECT_EQ(r.code, "python_not_executable");

#if !defined(_WIN32)
    auto noexec_py = base_ / "strat" / "python_plain_bin";
    write_file(noexec_py, "x", false);
    bad_py["python"] = noexec_py.string();
    r = validate_strategy_register_entry(bad_py, ctx());
    EXPECT_EQ(r.code, "python_not_executable");
#endif

    // python 仅 kind=python 合法。
    auto native_with_python = minimal_entry();
    native_with_python["python"] = interpreter_.string();
    r = validate_strategy_register_entry(native_with_python, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");
}

TEST_F(StrategyRegisterValidationTest, MdSourceMustBeRegistered) {
    const auto r = validate_strategy_register_entry(minimal_entry(), ctx(false));
    EXPECT_EQ(r.code, "md_source_not_registered");

    auto bad_format = minimal_entry();
    bad_format["md_source"] = "bad/source";
    const auto r2 = validate_strategy_register_entry(bad_format, ctx(true));
    EXPECT_EQ(r2.code, "invalid_strategy_entry");
}

TEST_F(StrategyRegisterValidationTest, OptionalPathsRequireOnlyNonEmptyStrings) {
    // ADR 0102：可选路径只要求非空字符串，不做路径内容校验（不拒绝 ..、入口 exe、系统配置）。
    auto e = minimal_entry();
    e["config_path"] = exe_.string();
    e["readme_path"] = (base_ / "configs" / "dztraderd.json").string();
    e["logs_dir"] = (base_ / "configs").string();
    e["work_dir"] = "..";
    auto r = validate_strategy_register_entry(e, ctx());
    ASSERT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(r.full_config.at("config_path").get<std::string>(), exe_.string());
    EXPECT_EQ(r.full_config.at("readme_path").get<std::string>(),
              (base_ / "configs" / "dztraderd.json").string());
    EXPECT_EQ(r.full_config.at("logs_dir").get<std::string>(), (base_ / "configs").string());
    EXPECT_EQ(r.full_config.at("work_dir").get<std::string>(), "..");

    // 相对路径 / 含 .. 成分 / 指向 webui.json 全部接受，原样保留在 full_config。
    e = minimal_entry();
    e["config_path"] = "config.json";
    e["readme_path"] = "docs/../README.md";
    e["logs_dir"] = "logs";
    r = validate_strategy_register_entry(e, ctx());
    ASSERT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(r.full_config.at("config_path").get<std::string>(), "config.json");
    EXPECT_EQ(r.full_config.at("readme_path").get<std::string>(), "docs/../README.md");
    EXPECT_EQ(r.full_config.at("logs_dir").get<std::string>(), "logs");
    e["readme_path"] = (base_ / "configs" / "webui.json").string();
    r = validate_strategy_register_entry(e, ctx());
    ASSERT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(r.full_config.at("readme_path").get<std::string>(),
              (base_ / "configs" / "webui.json").string());

    // work_dir 任意非空内容（相对 / 绝对）接受。
    e = minimal_entry();
    e["work_dir"] = "relative/work";
    r = validate_strategy_register_entry(e, ctx());
    ASSERT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(r.full_config.at("work_dir").get<std::string>(), "relative/work");
    e["work_dir"] = base_.string();
    r = validate_strategy_register_entry(e, ctx());
    ASSERT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(r.full_config.at("work_dir").get<std::string>(), base_.string());

    // 可选路径出现时必须是非空字符串（空串 / 非字符串 → invalid_strategy_entry）。
    for (const char* field : {"config_path", "readme_path", "logs_dir"}) {
        e = minimal_entry();
        e[field] = "";
        r = validate_strategy_register_entry(e, ctx());
        EXPECT_EQ(r.code, "invalid_strategy_entry") << field;
        e[field] = 7;
        r = validate_strategy_register_entry(e, ctx());
        EXPECT_EQ(r.code, "invalid_strategy_entry") << field;
    }
    // work_dir 空串 / 非字符串仍拒绝。
    e = minimal_entry();
    e["work_dir"] = "";
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");
    e = minimal_entry();
    e["work_dir"] = 7;
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");
}

TEST_F(StrategyRegisterValidationTest, PathFieldRejectsParentReferenceAndForbiddenTargets) {
    const auto work = base_ / "strat";
    const auto configs = base_ / "configs";

    EXPECT_TRUE(has_parent_reference_component(std::filesystem::path("sub/../config.json")));
    EXPECT_TRUE(has_parent_reference_component(std::filesystem::path("../config.json")));
    EXPECT_FALSE(has_parent_reference_component(std::filesystem::path("sub/..config.json")));
    EXPECT_FALSE(has_parent_reference_component(std::filesystem::path("config.json")));
    EXPECT_FALSE(has_parent_reference_component(std::filesystem::path()));

    // `..` 路径成分即使规范化后仍在 work_dir 内也拒绝
    const auto err =
        validate_strategy_path_field("config_path", "sub/../config.json", work, exe_, configs);
    EXPECT_TRUE(err.has_value());
    if (err.has_value()) {
        EXPECT_NE(err->find("parent directory references"), std::string::npos);
    }
    EXPECT_FALSE(validate_strategy_path_field("config_path", "config.json", work, exe_, configs)
                     .has_value());

    // 入口文件 / 系统配置文件 / 系统配置目录内任意路径（含目录自身与不存在文件）拒绝
    for (const auto& p : {exe_, configs / "dztraderd.json", configs / "webui.json",
                          configs / "nested" / "other.json", configs}) {
        EXPECT_TRUE(validate_strategy_path_field("config_path", p.string(), work, exe_, configs)
                        .has_value())
            << p.string();
    }
    // 相对路径规范化后落入系统配置目录
    EXPECT_TRUE(validate_strategy_path_field("config_path", "configs/nested/other.json", base_,
                                             exe_, configs)
                    .has_value());

    // 系统配置判定 helper（含目录自身 / 不存在文件 / 空 configs_dir）
    EXPECT_TRUE(
        is_system_config_path(normalize_strategy_path(configs / "dztraderd.json"), configs));
    EXPECT_TRUE(is_system_config_path(normalize_strategy_path(configs / "webui.json"), configs));
    EXPECT_TRUE(
        is_system_config_path(normalize_strategy_path(configs / "nested" / "other.json"), configs));
    EXPECT_TRUE(is_system_config_path(normalize_strategy_path(configs), configs));
    EXPECT_FALSE(is_system_config_path(normalize_strategy_path(work / "config.json"), configs));
    EXPECT_FALSE(is_system_config_path(normalize_strategy_path(configs), {}));

#if !defined(_WIN32)
    // 悬空符号链接指向系统配置文件：规范化后必须命中禁止目标
    const auto sys_link = work / "sys_link.json";
    std::filesystem::create_symlink(configs / "webui.json", sys_link);
    EXPECT_TRUE(validate_strategy_path_field("config_path", "sys_link.json", work, exe_, configs)
                    .has_value());
#endif
}

#if !defined(_WIN32)
TEST_F(StrategyRegisterValidationTest, NormalizeResolvesDanglingSymlinkAndPathWithinDetectsEscape) {
    const auto work = base_ / "strat";
    const auto outside = base_ / "outside";
    std::filesystem::create_directories(outside);
    const auto target = outside / "missing_target";
    const auto link = work / "dangling_link";
    std::filesystem::create_symlink(target, link);
    ASSERT_TRUE(std::filesystem::is_symlink(std::filesystem::symlink_status(link)));

    const auto norm = normalize_strategy_path(link);
    EXPECT_EQ(norm, normalize_strategy_path(target));
    EXPECT_TRUE(path_within(norm, outside));
    EXPECT_FALSE(path_within(link, work));
    EXPECT_TRUE(path_within(work / "config.json", work));
}
#endif

TEST_F(StrategyRegisterValidationTest, ArgsEnvRestartShapeValidated) {
    auto e = minimal_entry();
    e["args"] = nlohmann::json::array({"a", 1});
    auto r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    e = minimal_entry();
    e["env"] = {{"K", nullptr}};
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    e = minimal_entry();
    e["restart"] = {{"enabled", true}};
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    e = minimal_entry();
    e["restart"] = {{"enabled", true}, {"max_attempts", 3}, {"backoff_sec", 5}};
    r = validate_strategy_register_entry(e, ctx());
    ASSERT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(r.full_config.at("restart").at("max_attempts").get<int>(), 3);
}

TEST_F(StrategyRegisterValidationTest, PatchBusinessValidationSharesRules) {
    nlohmann::json current = minimal_entry();
    current["category"] = "strategy";
    current["kind"] = "native";
    current["enabled"] = false;
    current["args"] = nlohmann::json::array();
    current["env"] = nlohmann::json::object();
    current["restart"] = {{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}};

    auto r = validate_strategy_patch_business(current, nlohmann::json{{"args", {"x"}}}, ctx());
    EXPECT_FALSE(r.has_value());

    r = validate_strategy_patch_business(current, nlohmann::json{{"md_source", "dzmd_x"}},
                                         ctx(false));
    EXPECT_TRUE(r.has_value());

    nlohmann::json merged_python = current;
    merged_python["kind"] = "python";
    merged_python["exe"] = py_.string();
    r = validate_strategy_patch_business(merged_python,
                                         nlohmann::json{{"python", interpreter_.string()}}, ctx());
    EXPECT_FALSE(r.has_value());
    r = validate_strategy_patch_business(
        merged_python, nlohmann::json{{"python", (base_ / "nope").string()}}, ctx());
    EXPECT_TRUE(r.has_value());
    r = validate_strategy_patch_business(merged_python, nlohmann::json{{"python", ""}}, ctx());
    EXPECT_FALSE(r.has_value());

    // 路径内容不再校验（ADR 0102）：config_path 指向 webui.json / 入口 exe 均通过。
    r = validate_strategy_patch_business(
        current, nlohmann::json{{"config_path", (base_ / "configs" / "webui.json").string()}},
        ctx());
    EXPECT_FALSE(r.has_value());
    r = validate_strategy_patch_business(current,
                                         nlohmann::json{{"work_dir", ".."},
                                                        {"config_path", exe_.string()},
                                                        {"readme_path", "docs/../README.md"},
                                                        {"logs_dir", (base_ / "configs").string()}},
                                         ctx());
    EXPECT_FALSE(r.has_value());
    r = validate_strategy_patch_business(current, nlohmann::json{{"config_path", ""}}, ctx());
    EXPECT_FALSE(r.has_value());

    // 单独改 work_dir：既有相对 config_path 改基准后落入系统配置目录 → 路径内容不再校验，通过。
    nlohmann::json merged_rel = current;
    merged_rel["config_path"] = "sub/config.json";
    merged_rel["work_dir"] = (base_ / "configs").string();
    r = validate_strategy_patch_business(
        merged_rel, nlohmann::json{{"work_dir", (base_ / "configs").string()}}, ctx());
    EXPECT_FALSE(r.has_value());
    merged_rel["work_dir"] = (base_ / "strat").string();
    r = validate_strategy_patch_business(
        merged_rel, nlohmann::json{{"work_dir", (base_ / "strat").string()}}, ctx());
    EXPECT_FALSE(r.has_value());
}

/**
 * @brief 保留策略标识取值冻结（契约 td-order）
 *
 * 非策略单用 `dztrader::StrategyId` 保留值表达：外部单 `/external`、平台手工单 `/manual`、
 * 一键同步单 `/sync`。保留值以 `/` 开头，策略 ID 不允许以 `/` 开头，二者天然不冲突；
 * 策略 SDK 按 `strategy_id` == 本策略裸名过滤，这些值一律拦截、不投递给任何策略。
 * 取值变化会让跨层来源标识语义漂移，因此随公开面一起冻结。
 */
TEST(PublicSurfaceInvariants, ReservedStrategyIdsAreFrozen) {
    EXPECT_STREQ(dztrader::platform::STRATEGY_ID_EXTERNAL, "/external");
    EXPECT_STREQ(dztrader::platform::STRATEGY_ID_MANUAL, "/manual");
    EXPECT_STREQ(dztrader::platform::STRATEGY_ID_SYNC, "/sync");
    static_assert(sizeof(dztrader::platform::STRATEGY_ID_EXTERNAL) <= sizeof(dztrader::StrategyId));
    static_assert(sizeof(dztrader::platform::STRATEGY_ID_MANUAL) <= sizeof(dztrader::StrategyId));
    static_assert(sizeof(dztrader::platform::STRATEGY_ID_SYNC) <= sizeof(dztrader::StrategyId));
}

}  // namespace dztrader::test
