/**
 * @file process_registry_test.cpp
 * @brief Unit tests for ProcessRegistry (json load + find_exe_by_stem).
 */

#include "process_registry.h"
#include "test_temp_dir.h"

#include <dztrader/core/env.h>
#include <dztrader/core/exception.h>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <fstream>
#include <filesystem>

namespace dztrader::master {
namespace {

class ProcessRegistryTest : public ::testing::Test {
protected:
    void SetUp() override {
        tmp_dir_ = dztrader::test::unique_temp_dir("master_registry_test");
        std::filesystem::remove_all(tmp_dir_);
        std::filesystem::create_directories(tmp_dir_);
        // Save original DZTRADER_HOME
        orig_home_ = dztrader::env::get("DZTRADER_HOME");
    }

    void TearDown() override {
        // Restore DZTRADER_HOME
        if (orig_home_) {
            dztrader::env::set("DZTRADER_HOME", *orig_home_);
        } else {
            dztrader::env::unset("DZTRADER_HOME");
        }
        std::filesystem::remove_all(tmp_dir_);
    }

    void set_home(const std::filesystem::path& home) {
        dztrader::env::set("DZTRADER_HOME", home.string());
    }

    void write_json(const std::string& content) {
        config_path_ = tmp_dir_ / "dztraderd.json";
        std::ofstream ofs(config_path_);
        ofs << content;
    }

    std::filesystem::path tmp_dir_;
    std::filesystem::path config_path_;
    std::optional<std::string> orig_home_;
};

TEST_F(ProcessRegistryTest, EmptyDirectoryNoError) {
    set_home(tmp_dir_);
    write_json(R"({"master": {}})");

    ProcessRegistry registry;
    // app_root() 锚点固定为构建目录；本测试验证最小配置下 load() 不抛异常（"NoError" 语义）。
    ASSERT_NO_THROW(registry.load(config_path_));
    // 空配置 → 空表, 且旧 entries 被清空（load 先 clear）
    EXPECT_TRUE(registry.entries().empty());
    EXPECT_EQ(registry.find("anything"), nullptr);
}

TEST_F(ProcessRegistryTest, StrategyFromConfig) {
    set_home(tmp_dir_);
    write_json(R"({
        "master": {},
        "strategy": [
            {"exe": "/path/to/test_strat", "md_source": "dzmd_ctp"}
        ]
    })");

    ProcessRegistry registry;
    registry.load(config_path_);

    auto* strat = registry.find("test_strat");
    ASSERT_NE(strat, nullptr);
    EXPECT_EQ(strat->category, Category::Strategy);
    EXPECT_FALSE(strat->restart.enabled);
    EXPECT_EQ(strat->md_source, "dzmd_ctp");
}

TEST_F(ProcessRegistryTest, FindNonExistent) {
    set_home(tmp_dir_);
    write_json(R"({"master": {}})");

    ProcessRegistry registry;
    registry.load(config_path_);

    EXPECT_EQ(registry.find("nonexistent"), nullptr);
}

// update_display_name: 找到条目并更新, 同值不重复更新, 未找到无操作
TEST_F(ProcessRegistryTest, UpdateDisplayName) {
    set_home(tmp_dir_);
    write_json(R"({
        "master": {},
        "md": {
            "dzmd_ctp": {
                "args": ["--name", "dzmd_ctp"]
            }
        }
    })");

    ProcessRegistry registry;
    registry.load(config_path_);

    // 初始: display_name 为空 (json 中未声明)
    const auto* entry = registry.find("dzmd_ctp");
    ASSERT_NE(entry, nullptr);
    EXPECT_TRUE(entry->display_name.empty());

    // 更新 display_name
    EXPECT_TRUE(registry.update_display_name("dzmd_ctp", "CTP期货行情"));
    EXPECT_EQ(registry.find("dzmd_ctp")->display_name, "CTP期货行情");

    // 同值再更新: 返回 false (无实际变更)
    EXPECT_FALSE(registry.update_display_name("dzmd_ctp", "CTP期货行情"));

    // 未找到条目: 返回 false, 无副作用
    EXPECT_FALSE(registry.update_display_name("nonexistent", "whatever"));
}

TEST_F(ProcessRegistryTest, RegisterUnregisterStrategy) {
    ProcessRegistry registry;

    ProcessEntry entry;
    entry.name = "dynamic_strat";
    entry.category = Category::Strategy;
    entry.exe = "/path/to/strat";
    entry.restart = default_restart_policy(Category::Strategy);

    registry.register_strategy(entry);
    ASSERT_NE(registry.find("dynamic_strat"), nullptr);

    registry.unregister("dynamic_strat");
    EXPECT_EQ(registry.find("dynamic_strat"), nullptr);
}

TEST_F(ProcessRegistryTest, RegisterDuplicateThrows) {
    ProcessRegistry registry;

    ProcessEntry entry;
    entry.name = "dup_strat";
    entry.category = Category::Strategy;
    entry.exe = "/path/to/strat";

    registry.register_strategy(entry);
    ASSERT_NE(registry.find("dup_strat"), nullptr);

    // 重复注册应抛出 dztrader::Exception(dztrader::ErrorCode::AlreadyExists)（process_registry.h
    // 承诺）
    try {
        registry.register_strategy(entry);
        FAIL() << "duplicate register_strategy should throw";
    } catch (const dztrader::Exception& e) {
        EXPECT_EQ(e.code(), dztrader::ErrorCode::AlreadyExists);
    }
    // 失败不改动注册表
    EXPECT_EQ(registry.entries().size(), 1u);
}

// update_entry 接收全量配置 JSON：非策略更新公共字段；策略更新策略可改字段并保持身份字段
TEST_F(ProcessRegistryTest, UpdateEntryAppliesFullConfig) {
    write_json(R"({
        "master": {},
        "md": {"dzmd_ctp": {"args": [], "display_name": "旧名"}},
        "strategy": [
            {"exe": "/path/to/alpha.py", "md_source": "dzmd_ctp"}
        ]
    })");
    ProcessRegistry registry;
    registry.load(config_path_);

    const nlohmann::json md_full = {
        {"args", {"--x"}},
        {"env", {{"K", "V"}}},
        {"restart", {{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}}},
        {"display_name", "新名"},
    };
    registry.update_entry("dzmd_ctp", md_full);
    const auto* md = registry.find("dzmd_ctp");
    ASSERT_NE(md, nullptr);
    EXPECT_EQ(md->args, std::vector<std::string>({"--x"}));
    ASSERT_TRUE(md->env.contains("K"));
    EXPECT_EQ(md->env.at("K"), "V");
    EXPECT_FALSE(md->restart.enabled);
    EXPECT_EQ(md->display_name, "新名");

    const auto* before = registry.find("alpha");
    ASSERT_NE(before, nullptr);
    const auto old_exe = before->exe;
    // 合法全量（kind/exe 与原条目不同，但自身一致）：update_entry 不得改动身份字段
    const nlohmann::json native_full = {
        {"category", "strategy"},
        {"exe", "/path/to/other"},
        {"kind", "native"},
        {"work_dir", "/tmp/newwork"},
        {"md_source", "dzmd_other"},
        {"enabled", true},
        {"config_path", "/tmp/c"},
        {"readme_path", "/tmp/r"},
        {"logs_dir", "/tmp/l"},
        {"args", {"--y"}},
        {"env", {{"A", "1"}}},
        {"restart", {{"enabled", true}, {"max_attempts", 2}, {"backoff_sec", 1}}},
        {"display_name", "不应写入"},
    };
    registry.update_entry("alpha", native_full);
    const auto* strat = registry.find("alpha");
    ASSERT_NE(strat, nullptr);
    EXPECT_EQ(strat->name, "alpha");
    EXPECT_EQ(strat->category, Category::Strategy);
    EXPECT_EQ(strat->exe, old_exe);    // exe 不可热改
    EXPECT_EQ(strat->kind, "python");  // kind 不可热改（解析缺省推断为 python）
    EXPECT_EQ(strat->work_dir, std::filesystem::path("/tmp/newwork"));
    EXPECT_EQ(strat->start_dir, std::filesystem::path("/tmp/newwork"));
    EXPECT_EQ(strat->md_source, "dzmd_other");
    EXPECT_TRUE(strat->enabled);
    EXPECT_TRUE(strat->python.empty());
    EXPECT_EQ(strat->config_path, "/tmp/c");
    EXPECT_EQ(strat->readme_path, "/tmp/r");
    EXPECT_EQ(strat->logs_dir, "/tmp/l");
    EXPECT_EQ(strat->args, std::vector<std::string>({"--y"}));
    ASSERT_TRUE(strat->env.contains("A"));
    EXPECT_EQ(strat->env.at("A"), "1");
    EXPECT_EQ(strat->restart.max_attempts, 2);
    EXPECT_TRUE(strat->display_name.empty());  // 策略无 display_name

    // python 策略全量：可更新 python（kind=python 且 exe 扩展名一致）
    const nlohmann::json python_full = {
        {"category", "strategy"},
        {"exe", "/path/to/other.py"},
        {"kind", "python"},
        {"work_dir", "/tmp/newwork"},
        {"md_source", "dzmd_other"},
        {"enabled", true},
        {"python", "/usr/bin/python3"},
        {"config_path", "/tmp/c"},
        {"readme_path", "/tmp/r"},
        {"logs_dir", "/tmp/l"},
        {"args", {"--y"}},
        {"env", {{"A", "1"}}},
        {"restart", {{"enabled", true}, {"max_attempts", 2}, {"backoff_sec", 1}}},
    };
    registry.update_entry("alpha", python_full);
    strat = registry.find("alpha");
    ASSERT_NE(strat, nullptr);
    EXPECT_EQ(strat->exe, old_exe);  // exe 仍不可热改
    EXPECT_EQ(strat->kind, "python");
    EXPECT_EQ(strat->python, "/usr/bin/python3");

    // 可选字段从 full 消失 = 清除
    auto cleared = python_full;
    cleared.erase("python");
    cleared.erase("config_path");
    cleared.erase("readme_path");
    cleared.erase("logs_dir");
    registry.update_entry("alpha", cleared);
    const auto* after = registry.find("alpha");
    ASSERT_NE(after, nullptr);
    EXPECT_TRUE(after->python.empty());
    EXPECT_TRUE(after->config_path.empty());
    EXPECT_TRUE(after->readme_path.empty());
    EXPECT_TRUE(after->logs_dir.empty());
}

}  // namespace
}  // namespace dztrader::master
