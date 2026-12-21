// 策略注册条目业务校验（#1006 / 契约 process）：策略 ID、条目形状、入口与解释器、
// md_source 已注册、可选路径边界，以及 SET_PROCESS_CONFIG 策略业务校验。
#include <dztrader/platform/strategy_register.h>
#include "test_temp_dir.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <string>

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
        return nlohmann::json{
            {"name", "stg_demo"}, {"exe", exe_.string()}, {"md_source", "dzmd_ctp"}};
    }

    std::filesystem::path base_;
    std::filesystem::path exe_;
    std::filesystem::path py_;
    std::filesystem::path interpreter_;
};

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
    EXPECT_FALSE(full.contains("python"));
    EXPECT_FALSE(full.contains("config_path"));
}

TEST_F(StrategyRegisterValidationTest, RejectsMissingOrProhibitedFields) {
    auto missing_name = minimal_entry();
    missing_name.erase("name");
    auto r = validate_strategy_register_entry(missing_name, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    auto non_string_name = minimal_entry();
    non_string_name["name"] = 7;
    r = validate_strategy_register_entry(non_string_name, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    auto missing_exe = minimal_entry();
    missing_exe.erase("exe");
    r = validate_strategy_register_entry(missing_exe, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    auto missing_md = minimal_entry();
    missing_md.erase("md_source");
    r = validate_strategy_register_entry(missing_md, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    for (const char* field : {"category", "enabled", "display_name"}) {
        auto e = minimal_entry();
        e[field] =
            field == std::string("enabled") ? nlohmann::json(false) : nlohmann::json("strategy");
        r = validate_strategy_register_entry(e, ctx());
        EXPECT_EQ(r.code, "invalid_strategy_entry") << field;
    }
}

TEST_F(StrategyRegisterValidationTest, RejectsInvalidStrategyId) {
    auto e = minimal_entry();
    e["name"] = "bad/id";
    auto r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_id");
    e["name"] = "";
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_id");
    e["name"] = std::string(64, 'a');
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_id");
}

TEST_F(StrategyRegisterValidationTest, RejectsEntryNotExecutableAndKindMismatch) {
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

    e = minimal_entry();
    e["name"] = "stg_py";
    e["exe"] = py_.string();
    e["kind"] = "native";
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "entry_not_executable");

    e["kind"] = "bogus";
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    e["kind"] = 123;
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");
}

TEST_F(StrategyRegisterValidationTest, PythonStrategyAndExplicitInterpreter) {
    auto e = minimal_entry();
    e["name"] = "stg_py";
    e["exe"] = py_.string();
    e["python"] = interpreter_.string();
    auto r = validate_strategy_register_entry(e, ctx());
    ASSERT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(r.full_config.at("kind").get<std::string>(), "python");
    EXPECT_EQ(r.full_config.at("python").get<std::string>(), interpreter_.string());

    // 未探测到解释器时允许登记（不提供 python）。
    auto no_python = minimal_entry();
    no_python["name"] = "stg_py";
    no_python["exe"] = py_.string();
    r = validate_strategy_register_entry(no_python, ctx());
    EXPECT_TRUE(r.ok()) << r.error;

    // 显式 python 不存在/不可执行 -> python_not_executable。
    auto bad_py = minimal_entry();
    bad_py["name"] = "stg_py";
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

TEST_F(StrategyRegisterValidationTest, OptionalPathsMustNotPointToConfigOrEntry) {
    auto e = minimal_entry();
    e["config_path"] = exe_.string();
    auto r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    e = minimal_entry();
    e["readme_path"] = (base_ / "configs" / "dztraderd.json").string();
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    e = minimal_entry();
    e["logs_dir"] = (base_ / "configs" / "logs").string();
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_EQ(r.code, "invalid_strategy_entry");

    e = minimal_entry();
    e["config_path"] = "config.json";  // 相对 work_dir，不含 .. 成分，合法
    e["readme_path"] = "docs/README.md";
    r = validate_strategy_register_entry(e, ctx());
    EXPECT_TRUE(r.ok()) << r.error;
    EXPECT_EQ(r.full_config.at("config_path").get<std::string>(), "config.json");

    // 含 .. 成分的登记路径即使规范化后不越界也拒绝
    e["readme_path"] = "docs/../README.md";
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

    r = validate_strategy_patch_business(
        current, nlohmann::json{{"config_path", (base_ / "configs" / "webui.json").string()}},
        ctx());
    EXPECT_TRUE(r.has_value());
    r = validate_strategy_patch_business(current, nlohmann::json{{"config_path", ""}}, ctx());
    EXPECT_FALSE(r.has_value());

    // 单独改 work_dir：既有相对路径改基准后落入系统配置目录 → 拒绝；仍合法 → 通过。
    nlohmann::json merged_rel = current;
    merged_rel["config_path"] = "sub/config.json";
    merged_rel["work_dir"] = (base_ / "configs").string();
    r = validate_strategy_patch_business(
        merged_rel, nlohmann::json{{"work_dir", (base_ / "configs").string()}}, ctx());
    EXPECT_TRUE(r.has_value());
    merged_rel["work_dir"] = (base_ / "strat").string();
    r = validate_strategy_patch_business(
        merged_rel, nlohmann::json{{"work_dir", (base_ / "strat").string()}}, ctx());
    EXPECT_FALSE(r.has_value());
}

}  // namespace dztrader::test
