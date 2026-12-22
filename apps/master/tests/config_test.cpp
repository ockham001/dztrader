/**
 * @file config_test.cpp
 * @brief Unit tests for config parsing (Category, RestartPolicy, ProcessEntry, JSON).
 */

#include "config.h"
#include "test_temp_dir.h"
#include "unreadable_file_guard.h"

#include <dztrader/core/env.h>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <fstream>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dztrader::master {
namespace {

/// 原样读回文件字节（含损坏 JSON 场景，不做解析）。
std::string read_file_bytes(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    return std::string{std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>()};
}

/// 测试内临时覆盖环境变量, 析构时恢复原值 (未设置则 unset)。
class ScopedEnvOverride {
public:
    ScopedEnvOverride(std::string_view key, std::string value)
        : key_(key),
          original_(dztrader::env::get(key)) {
        dztrader::env::set(key_, value);
    }

    ~ScopedEnvOverride() {
        try {
            if (original_) {
                dztrader::env::set(key_, *original_);
            } else {
                dztrader::env::unset(key_);
            }
        } catch (...) {
        }
    }

    ScopedEnvOverride(const ScopedEnvOverride&) = delete;
    ScopedEnvOverride& operator=(const ScopedEnvOverride&) = delete;

private:
    std::string key_;
    std::optional<std::string> original_;
};

class ConfigTest : public ::testing::Test {
protected:
    void SetUp() override {
        tmp_dir_ = dztrader::test::unique_temp_dir("master_config_test");
        std::filesystem::create_directories(tmp_dir_);
    }

    void TearDown() override { std::filesystem::remove_all(tmp_dir_); }

    void write_json(const std::string& content) {
        config_path_ = tmp_dir_ / "dztraderd.json";
        std::ofstream ofs(config_path_);
        ofs << content;
    }

    nlohmann::json read_json() const { return read_json(config_path_); }

    nlohmann::json read_json(const std::filesystem::path& path) const {
        std::ifstream ifs(path);
        nlohmann::json data;
        ifs >> data;
        return data;
    }

    std::filesystem::path tmp_dir_;
    std::filesystem::path config_path_;
};

TEST_F(ConfigTest, CategoryStr) {
    EXPECT_STREQ(category_str(Category::GatewayMd), "md");
    EXPECT_STREQ(category_str(Category::GatewayTd), "td");
    EXPECT_STREQ(category_str(Category::Strategy), "stg");
    EXPECT_STREQ(category_str(Category::WebUI), "webui");
    EXPECT_STREQ(category_str(Category::Internal), "internal");
}

TEST_F(ConfigTest, DefaultRestartPolicy) {
    auto md_policy = default_restart_policy(Category::GatewayMd);
    EXPECT_TRUE(md_policy.enabled);
    EXPECT_EQ(md_policy.max_attempts, 5);
    EXPECT_EQ(md_policy.backoff_sec, 5);

    auto td_policy = default_restart_policy(Category::GatewayTd);
    EXPECT_TRUE(td_policy.enabled);
    EXPECT_EQ(td_policy.max_attempts, 5);

    auto strat_policy = default_restart_policy(Category::Strategy);
    EXPECT_FALSE(strat_policy.enabled);
    EXPECT_EQ(strat_policy.max_attempts, 0);

    auto webui_policy = default_restart_policy(Category::WebUI);
    EXPECT_TRUE(webui_policy.enabled);
    EXPECT_EQ(webui_policy.max_attempts, 5);
    EXPECT_EQ(webui_policy.backoff_sec, 5);

    // 内部进程默认重启策略与既有网关一致
    auto internal_policy = default_restart_policy(Category::Internal);
    EXPECT_TRUE(internal_policy.enabled);
    EXPECT_EQ(internal_policy.max_attempts, 5);
    EXPECT_EQ(internal_policy.backoff_sec, 5);
}

TEST_F(ConfigTest, ParseMinimalJson) {
    write_json(R"({"master": {}})");
    auto cfg = parse_master_json(config_path_);
    EXPECT_EQ(cfg.master.single_stop_timeout_sec, 3);
    EXPECT_TRUE(cfg.entries.empty());
}

// ---- internal 段 (内部进程, 形制与 md/td 网关段一致) ----

TEST_F(ConfigTest, ParseInternalSection) {
    write_json(R"({
        "master": {},
        "md": {"dzmd_ctp": {"args": []}},
        "internal": {
            "dzsysmon": {
                "args": ["--config", "custom.json"],
                "env": {"DZ_SYSMON_DEBUG": "1"},
                "restart": {"enabled": true, "max_attempts": 3, "backoff_sec": 7},
                "display_name": "系统监控"
            }
        }
    })");
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 2u);
    const auto wi = std::find_if(cfg.entries.begin(), cfg.entries.end(),
                                 [](const ProcessEntry& e) { return e.name == "dzsysmon"; });
    ASSERT_NE(wi, cfg.entries.end());
    EXPECT_EQ(wi->category, Category::Internal);
    EXPECT_EQ(wi->args, (std::vector<std::string>{"--config", "custom.json"}));
    ASSERT_EQ(wi->env.count("DZ_SYSMON_DEBUG"), 1u);
    EXPECT_EQ(wi->env.at("DZ_SYSMON_DEBUG"), "1");
    EXPECT_TRUE(wi->restart.enabled);
    EXPECT_EQ(wi->restart.max_attempts, 3);
    EXPECT_EQ(wi->restart.backoff_sec, 7);
    EXPECT_EQ(wi->display_name, "系统监控");
    // 契约 process: 非策略进程 exe/start_dir 不持久化, 留空由 launch_child 扫描填充
    EXPECT_TRUE(wi->exe.empty());
    EXPECT_TRUE(wi->start_dir.empty());
}

// 段缺失 = 无内部进程; 段类型非 object 沿用既有"静默忽略"行为
TEST_F(ConfigTest, ParseMissingInternalSectionYieldsNoInternalEntries) {
    for (const char* json : {R"({"master": {}})", R"({"master": {}, "internal": []})"}) {
        write_json(json);
        auto cfg = parse_master_json(config_path_);
        EXPECT_TRUE(cfg.entries.empty()) << json;
    }
}

// 未知顶级段静默忽略 (既有行为不变, 不引入严格校验)
TEST_F(ConfigTest, ParseUnknownSectionIgnored) {
    write_json(R"({
        "master": {},
        "unknown_section": {"whatever": 1},
        "sysmon": {"dzsysmon": {"args": []}},
        "md": {"dzmd_ctp": {"args": []}}
    })");
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_EQ(cfg.entries[0].name, "dzmd_ctp");
    EXPECT_EQ(cfg.entries[0].category, Category::GatewayMd);
}

// ---- parse_master_json 错误路径 ----

TEST_F(ConfigTest, ParseMasterJsonMissingFileThrows) {
    const auto missing = tmp_dir_ / "nonexistent.json";
    ASSERT_FALSE(std::filesystem::exists(missing));
    EXPECT_THROW(parse_master_json(missing), std::runtime_error);
}

TEST_F(ConfigTest, ParseMasterJsonCorruptJsonThrows) {
    write_json("{not valid json");
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
}

TEST_F(ConfigTest, ParseMasterJsonRootArrayThrows) {
    write_json(R"([{"master": {}}])");
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
}

TEST_F(ConfigTest, ParseMasterJsonWrongFieldTypeThrows) {
    // restart.max_attempts 期望整数, 传字符串是用户编辑配置的首要故障形态
    write_json(R"({
        "md": {"dzmd_ctp": {"restart": {"max_attempts": "five"}}}
    })");
    EXPECT_THROW(parse_master_json(config_path_), nlohmann::json::type_error);
}

// 缺 exe 抛 json::out_of_range；策略 ID 由 exe 派生，配置条目不再写 name
TEST_F(ConfigTest, ParseStrategyMissingExeThrows) {
    write_json(R"({
        "strategy": [{"md_source": "dzmd_ctp"}]
    })");
    EXPECT_THROW(parse_master_json(config_path_), nlohmann::json::out_of_range);
}

// 无 name 字段的 strategy 条目正常加载（ID/kind 由 exe 派生）
TEST_F(ConfigTest, ParseStrategyDerivesIdentityFromExe) {
    write_json(R"({
        "strategy": [{"exe": "/path/to/Alpha.PY", "md_source": "dzmd_ctp"}]
    })");
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_EQ(cfg.entries[0].name, "Alpha");
    EXPECT_EQ(cfg.entries[0].kind, "python");
}

// ---- F1: remove_gateway_section 删除指定网关段 ----
TEST_F(ConfigTest, RemoveGatewaySectionDeletesEntry) {
    write_json(R"({
        "master": {},
        "md": {
            "dzmd_ctp": {
                "args": [],
                "start_dir": ".",
                "restart": {"enabled": true, "max_attempts": 5, "backoff_sec": 5}
            }
        },
        "td": {
            "dztd_ctp": {"args": []}
        }
    })");
    remove_gateway_section(config_path_, Category::GatewayMd, "dzmd_ctp");
    auto cfg = parse_master_json(config_path_);
    EXPECT_EQ(cfg.entries.size(), 1u);
    EXPECT_EQ(cfg.entries[0].name, "dztd_ctp");
}

TEST_F(ConfigTest, RemoveGatewaySectionIdempotent) {
    write_json(R"({
        "master": {"single_stop_timeout_sec": 9},
        "md": {
            "dzmd_ctp": {"args": []},
            "dzmd_other": {"args": []}
        }
    })");
    // 目标不存在: 无操作, 条目集合与 master 段值不变
    EXPECT_NO_THROW(remove_gateway_section(config_path_, Category::GatewayMd, "nonexistent"));
    auto cfg1 = parse_master_json(config_path_);
    ASSERT_EQ(cfg1.entries.size(), 2u);
    EXPECT_NE(std::find_if(cfg1.entries.begin(), cfg1.entries.end(),
                           [](const ProcessEntry& e) { return e.name == "dzmd_ctp"; }),
              cfg1.entries.end());
    EXPECT_NE(std::find_if(cfg1.entries.begin(), cfg1.entries.end(),
                           [](const ProcessEntry& e) { return e.name == "dzmd_other"; }),
              cfg1.entries.end());
    EXPECT_EQ(cfg1.master.single_stop_timeout_sec, 9);

    // 重复删除同一条目: 第二次为幂等无操作, 其余条目与 master 段值不变
    remove_gateway_section(config_path_, Category::GatewayMd, "dzmd_ctp");
    remove_gateway_section(config_path_, Category::GatewayMd, "dzmd_ctp");
    auto cfg2 = parse_master_json(config_path_);
    ASSERT_EQ(cfg2.entries.size(), 1u);
    EXPECT_EQ(cfg2.entries[0].name, "dzmd_other");
    EXPECT_EQ(cfg2.master.single_stop_timeout_sec, 9);
}

TEST_F(ConfigTest, RemoveGatewaySectionPreservesOthers) {
    write_json(R"({
        "master": {},
        "md": {"dzmd_ctp": {"args": []}}
    })");
    remove_gateway_section(config_path_, Category::GatewayMd, "dzmd_ctp");
    auto cfg = parse_master_json(config_path_);
    EXPECT_TRUE(cfg.entries.empty());
    EXPECT_EQ(cfg.master.single_stop_timeout_sec, 3);  // master 段保留
}

// ---- F2: write_gateway_section 写入网关段 ----
TEST_F(ConfigTest, WriteGatewaySectionCreatesNew) {
    write_json(R"({"master": {}})");
    platform::RestartPolicy policy{.enabled = true, .max_attempts = 5, .backoff_sec = 5};
    write_gateway_section(config_path_, Category::GatewayMd, "dzmd_ctp", {"--name", "dzmd_ctp"},
                          policy);
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_EQ(cfg.entries[0].name, "dzmd_ctp");
    // 契约 process: 内部进程 exe 和 start_dir 不持久化到 json, parse 不读取, 留空由 launch_child 调
    // find_exe_by_stem 实时填充
    EXPECT_TRUE(cfg.entries[0].exe.empty());
    EXPECT_TRUE(cfg.entries[0].start_dir.empty());
    EXPECT_EQ(cfg.entries[0].args.size(), 2u);
}

TEST_F(ConfigTest, WriteGatewaySectionOverwritesExisting) {
    write_json(R"({
        "master": {},
        "md": {"dzmd_ctp": {"args": ["old_arg"]}}
    })");
    platform::RestartPolicy policy{.enabled = false, .max_attempts = 0, .backoff_sec = 5};
    write_gateway_section(config_path_, Category::GatewayMd, "dzmd_ctp", {"--name", "dzmd_ctp"},
                          policy);
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    // 契约 process: exe 不持久化; 新写入的 gateway 段不含 exe/start_dir
    EXPECT_TRUE(cfg.entries[0].exe.empty());
    EXPECT_TRUE(cfg.entries[0].start_dir.empty());
    EXPECT_EQ(cfg.entries[0].args.size(), 2u);
    EXPECT_FALSE(cfg.entries[0].restart.enabled);
}

// ---- F2: write_webui_section 写入 [webui] 段 (契约 process: dzweb 写 webui 而非 md.dzweb) ----
TEST_F(ConfigTest, WriteWebuiSectionCreatesNew) {
    write_json(R"({"master": {}})");
    platform::RestartPolicy policy{.enabled = true, .max_attempts = 5, .backoff_sec = 5};
    write_webui_section(config_path_, {"--name", "dzweb"}, policy);
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_EQ(cfg.entries[0].name, "dzweb");
    EXPECT_EQ(cfg.entries[0].category, Category::WebUI);
    // 契约 process: dzweb 的 exe 和 start_dir 不持久化到 json, parse 不读取, 留空由 launch_child 调
    // find_exe_by_stem 实时填充
    EXPECT_TRUE(cfg.entries[0].exe.empty());
    EXPECT_TRUE(cfg.entries[0].start_dir.empty());
    EXPECT_EQ(cfg.entries[0].args.size(), 2u);

    // 直接解析 json 验证段名是 webui 而非 md.dzweb
    std::ifstream ifs(config_path_);
    nlohmann::json data;
    ifs >> data;
    ASSERT_TRUE(data.contains("webui"));
    EXPECT_FALSE(data.contains("md"));
    EXPECT_FALSE(data.contains("td"));
    EXPECT_FALSE(data.contains("gateways"));
    // 契约 process: webui 段不含 exe 和 start_dir 字段
    const auto& webui = data["webui"];
    EXPECT_FALSE(webui.contains("exe"));
    EXPECT_FALSE(webui.contains("start_dir"));
}

TEST_F(ConfigTest, WriteWebuiSectionOverwritesExisting) {
    write_json(R"({
        "master": {},
        "webui": {"args": ["old_arg"], "start_dir": "."}
    })");
    platform::RestartPolicy policy{.enabled = false, .max_attempts = 0, .backoff_sec = 5};
    write_webui_section(config_path_, {"--name", "dzweb"}, policy);
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    // 契约 process: exe 不持久化; 新写入的 webui 段不含 exe/start_dir
    EXPECT_TRUE(cfg.entries[0].exe.empty());
    EXPECT_TRUE(cfg.entries[0].start_dir.empty());
    EXPECT_EQ(cfg.entries[0].args.size(), 2u);
    EXPECT_FALSE(cfg.entries[0].restart.enabled);

    // 直接解析 json 验证 webui 段不含 exe 和 start_dir 字段 (被覆盖后不再保留旧字段)
    std::ifstream ifs(config_path_);
    nlohmann::json data;
    ifs >> data;
    ASSERT_TRUE(data.contains("webui"));
    const auto& webui = data["webui"];
    EXPECT_FALSE(webui.contains("exe"));
    EXPECT_FALSE(webui.contains("start_dir"));
}

// ---- remove_webui_section (生产在移除 dzweb 时调用) ----

TEST_F(ConfigTest, RemoveWebuiSectionDeletesSection) {
    write_json(R"({
        "master": {},
        "webui": {"args": ["--name", "dzweb"]}
    })");
    remove_webui_section(config_path_);
    auto cfg = parse_master_json(config_path_);
    EXPECT_TRUE(cfg.entries.empty());
    EXPECT_FALSE(read_json().contains("webui"));
}

// 缺 webui 段: 幂等无操作, 其他段原样保留
TEST_F(ConfigTest, RemoveWebuiSectionMissingIsIdempotent) {
    write_json(R"({
        "master": {"single_stop_timeout_sec": 9},
        "md": {"dzmd_ctp": {"args": []}}
    })");
    EXPECT_NO_THROW(remove_webui_section(config_path_));
    EXPECT_NO_THROW(remove_webui_section(config_path_));

    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_EQ(cfg.entries[0].name, "dzmd_ctp");
    EXPECT_EQ(cfg.master.single_stop_timeout_sec, 9);
}

TEST_F(ConfigTest, RemoveWebuiSectionPreservesOtherSections) {
    write_json(R"({
        "log": {"level": "debug"},
        "master": {"single_stop_timeout_sec": 7},
        "shm": {"meta_file_size": 2097152},
        "webui": {"args": []},
        "md": {"dzmd_ctp": {"args": []}}
    })");
    remove_webui_section(config_path_);

    const auto data = read_json();
    EXPECT_FALSE(data.contains("webui"));
    EXPECT_EQ(data["log"]["level"], "debug");
    EXPECT_EQ(data["master"]["single_stop_timeout_sec"], 7);
    EXPECT_EQ(data["shm"]["meta_file_size"], 2097152);
    EXPECT_TRUE(data["md"].contains("dzmd_ctp"));
}

TEST_F(ConfigTest, RemoveWebuiSectionCorruptJsonThrows) {
    write_json("{not valid json");
    EXPECT_THROW(remove_webui_section(config_path_), std::runtime_error);
}

// gateway/webui/strategy 三个写入函数都是 load-modify-save: 其他顶层段必须原样保留
TEST_F(ConfigTest, WriteSectionsPreserveOtherTopLevelSections) {
    write_json(R"({
        "log": {"level": "debug", "flush_on": "trace"},
        "master": {"single_stop_timeout_sec": 9, "md_ready_timeout_sec": 7},
        "shm": {"meta_file_size": 2097152, "event": {"page_size_mb": 64}},
        "md": {"dzmd_ctp": {"args": []}}
    })");
    const platform::RestartPolicy policy{.enabled = true, .max_attempts = 5, .backoff_sec = 5};
    write_gateway_section(config_path_, Category::GatewayMd, "dzmd_ctp2", {"--arg"}, policy);
    write_webui_section(config_path_, {"--name", "dzweb"}, policy);
    write_strategy_section(
        config_path_,
        {{"exe", "/path/to/alpha"}, {"md_source", "dzmd_ctp"}, {"args", nlohmann::json::array()}});

    const auto data = read_json();
    EXPECT_EQ(data["log"]["level"], "debug");
    EXPECT_EQ(data["log"]["flush_on"], "trace");
    EXPECT_EQ(data["master"]["single_stop_timeout_sec"], 9);
    EXPECT_EQ(data["master"]["md_ready_timeout_sec"], 7);
    EXPECT_EQ(data["shm"]["meta_file_size"], 2097152);
    EXPECT_EQ(data["shm"]["event"]["page_size_mb"], 64);
    EXPECT_TRUE(data["md"].contains("dzmd_ctp"));
    EXPECT_TRUE(data["md"].contains("dzmd_ctp2"));
    EXPECT_TRUE(data.contains("webui"));

    // 解析结果同样保持: 原配置语义没有被三个写入函数破坏
    auto cfg = parse_master_json(config_path_);
    EXPECT_EQ(cfg.master.single_stop_timeout_sec, 9);
    EXPECT_EQ(cfg.master.md_ready_timeout_sec, 7);
    EXPECT_EQ(cfg.shm_global.meta_file_size, 2097152);
    EXPECT_EQ(cfg.entries.size(), 4u);
}

// display_name 持久化往返: write 非空 display_name → parse 读回应一致
TEST_F(ConfigTest, WriteGatewaySectionPersistsDisplayName) {
    write_json(R"({"master": {}})");
    platform::RestartPolicy policy{.enabled = true, .max_attempts = 5, .backoff_sec = 5};
    write_gateway_section(config_path_, Category::GatewayMd, "dzmd_ctp", {"--name", "dzmd_ctp"},
                          policy, "CTP期货行情");
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_EQ(cfg.entries[0].display_name, "CTP期货行情");
}

// display_name 为空时: 不写入 json 字段, parse 读回为空串 (向后兼容旧 json)
TEST_F(ConfigTest, WriteGatewaySectionEmptyDisplayNameSkipped) {
    write_json(R"({"master": {}})");
    platform::RestartPolicy policy{.enabled = true, .max_attempts = 5, .backoff_sec = 5};
    write_gateway_section(config_path_, Category::GatewayMd, "dzmd_ctp", {"--name", "dzmd_ctp"},
                          policy,
                          "");  // 空 display_name
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_TRUE(cfg.entries[0].display_name.empty());

    // 直接解析 JSON: 空 display_name 与空 exe/start_dir 都不写 key
    // (仅看解析结果无法区分"写空串"与"不写字段", 解析侧两者都是空串)
    const auto data = read_json();
    ASSERT_TRUE(data.contains("md"));
    const auto& gw = data["md"]["dzmd_ctp"];
    EXPECT_FALSE(gw.contains("display_name"));
    EXPECT_FALSE(gw.contains("exe"));
    EXPECT_FALSE(gw.contains("start_dir"));
}

// 旧 json 无 display_name 字段: parse 用 value 默认空串, 向后兼容
TEST_F(ConfigTest, ParseJsonWithoutDisplayNameDefaultsEmpty) {
    write_json(R"({
        "master": {},
        "md": {"dzmd_ctp": {"args": ["--name", "dzmd_ctp"]}}
    })");
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_TRUE(cfg.entries[0].display_name.empty());
}

// ---- F1+F2 往返: write → remove → 不存在 ----
TEST_F(ConfigTest, WriteThenRemoveGatewaySection) {
    write_json(R"({"master": {}})");
    platform::RestartPolicy policy{.enabled = true, .max_attempts = 5, .backoff_sec = 5};
    write_gateway_section(config_path_, Category::GatewayMd, "dzmd_ctp", {"--name", "dzmd_ctp"},
                          policy);
    auto cfg1 = parse_master_json(config_path_);
    EXPECT_EQ(cfg1.entries.size(), 1u);

    remove_gateway_section(config_path_, Category::GatewayMd, "dzmd_ctp");
    auto cfg2 = parse_master_json(config_path_);
    EXPECT_TRUE(cfg2.entries.empty());
    // master 段保留
    EXPECT_EQ(cfg2.master.single_stop_timeout_sec, 3);
}

TEST_F(ConfigTest, ParseGatewayEntries) {
    write_json(R"({
        "master": {},
        "md": {
            "dzmd_ctp": {
                "args": ["--verbose"],
                "env": {"LOG_LEVEL": "debug"},
                "restart": {"max_attempts": 5, "backoff_sec": 5}
            }
        },
        "td": {
            "dztd_ctp": {"args": []}
        }
    })");
    auto cfg = parse_master_json(config_path_);
    EXPECT_EQ(cfg.entries.size(), 2u);

    // Find dzmd_ctp
    const ProcessEntry* md = nullptr;
    const ProcessEntry* td = nullptr;
    for (const auto& e : cfg.entries) {
        if (e.name == "dzmd_ctp") md = &e;
        if (e.name == "dztd_ctp") td = &e;
    }
    ASSERT_NE(md, nullptr);
    ASSERT_NE(td, nullptr);

    EXPECT_EQ(md->category, Category::GatewayMd);
    EXPECT_EQ(md->args.size(), 1u);
    EXPECT_EQ(md->args[0], "--verbose");
    ASSERT_TRUE(md->env.contains("LOG_LEVEL"));
    EXPECT_EQ(md->env.at("LOG_LEVEL"), "debug");
    EXPECT_TRUE(md->restart.enabled);

    EXPECT_EQ(td->category, Category::GatewayTd);
    EXPECT_TRUE(td->args.empty());
    EXPECT_TRUE(td->restart.enabled);
}

TEST_F(ConfigTest, ParseStrategyEntries) {
    // 绝对路径必须用平台原生形式（Windows 的 /home/... 会被解析成当前盘符）。
    const auto absolute_exe = dztrader::test::unique_temp_dir("dz_config_abs") / "my_strategy";
    const nlohmann::json config = {
        {"master", nlohmann::json::object()},
        {"strategy",
         nlohmann::json::array({{{"exe", absolute_exe.string()},
                                 {"md_source", "dzmd_ctp"},
                                 {"args", {"--config", "strategy.toml"}}},
                                {{"exe", "strategies/rel_strategy"}, {"md_source", "dzmd_ctp"}}})}};
    write_json(config.dump());
    const ScopedEnvOverride home_override("DZTRADER_HOME", tmp_dir_.string());
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 2u);

    // 绝对 exe: 原样保留; 未给 start_dir 时默认取 exe 父目录
    const auto& s = cfg.entries[0];
    EXPECT_EQ(s.name, "my_strategy");
    EXPECT_EQ(s.category, Category::Strategy);
    EXPECT_EQ(s.args.size(), 2u);
    EXPECT_FALSE(s.restart.enabled);  // strategy default: no restart
    EXPECT_EQ(s.md_source, "dzmd_ctp");
    EXPECT_EQ(s.exe, absolute_exe);
    EXPECT_EQ(s.start_dir, absolute_exe.parent_path());

    // 相对 exe: 拼 DZTRADER_HOME; start_dir 默认取解析后 exe 的父目录
    const auto& rel = cfg.entries[1];
    EXPECT_EQ(rel.name, "rel_strategy");
    EXPECT_EQ(rel.exe, tmp_dir_ / "strategies" / "rel_strategy");
    EXPECT_EQ(rel.start_dir, tmp_dir_ / "strategies");
}

// 策略全字段显式解析（#1005 v1 schema）
TEST_F(ConfigTest, ParseStrategyExplicitFields) {
    const auto exe = tmp_dir_ / "strategies" / "alpha.py";
    const auto work_dir = tmp_dir_ / "strategies" / "alpha";
    const nlohmann::json config = {
        {"strategy",
         nlohmann::json::array(
             {{{"category", "strategy"},
               {"exe", exe.string()},
               {"work_dir", work_dir.string()},
               {"md_source", "dzmd_ctp"},
               {"enabled", true},
               {"python", "/usr/bin/python3"},
               {"config_path", "config.json"},
               {"readme_path", "README.md"},
               {"logs_dir", "logs"},
               {"args", {"--x"}},
               {"env", {{"K", "V"}}},
               {"restart", {{"enabled", true}, {"max_attempts", 3}, {"backoff_sec", 1}}}}})}};
    write_json(config.dump());
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    const auto& s = cfg.entries[0];
    EXPECT_EQ(s.name, "alpha");
    EXPECT_EQ(s.category, Category::Strategy);
    EXPECT_EQ(s.exe, exe);
    EXPECT_EQ(s.kind, "python");
    EXPECT_EQ(s.work_dir, work_dir);
    EXPECT_EQ(s.start_dir, work_dir);  // start_dir 同步为 work_dir
    EXPECT_EQ(s.md_source, "dzmd_ctp");
    EXPECT_TRUE(s.enabled);
    EXPECT_EQ(s.python, "/usr/bin/python3");
    EXPECT_EQ(s.config_path, "config.json");
    EXPECT_EQ(s.readme_path, "README.md");
    EXPECT_EQ(s.logs_dir, "logs");
    EXPECT_EQ(s.args, std::vector<std::string>({"--x"}));
    ASSERT_TRUE(s.env.contains("K"));
    EXPECT_EQ(s.env.at("K"), "V");
    EXPECT_TRUE(s.restart.enabled);
    EXPECT_EQ(s.restart.max_attempts, 3);
    EXPECT_EQ(s.restart.backoff_sec, 1);
    EXPECT_TRUE(s.display_name.empty());
}

// 策略字段缺省推断：kind 按扩展名、work_dir 取 exe 父目录、enabled 缺省 false、可选路径缺省空
TEST_F(ConfigTest, ParseStrategyDefaults) {
    const auto native_exe = tmp_dir_ / "strategies" / "alpha";
    const auto py_exe = tmp_dir_ / "strategies" / "beta.py";
    const nlohmann::json config = {
        {"strategy",
         nlohmann::json::array({{{"exe", native_exe.string()},
                                 {"md_source", "dzmd_ctp"},
                                 {"config_path", ""},
                                 {"readme_path", ""},
                                 {"logs_dir", ""}},
                                {{"exe", py_exe.string()}, {"md_source", "dzmd_ctp"}}})}};
    write_json(config.dump());
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 2u);
    const auto& native = cfg.entries[0];
    EXPECT_EQ(native.name, "alpha");
    EXPECT_EQ(native.kind, "native");
    EXPECT_EQ(native.work_dir, native_exe.parent_path());
    EXPECT_EQ(native.start_dir, native_exe.parent_path());
    EXPECT_FALSE(native.enabled);  // 缺省 false
    EXPECT_TRUE(native.python.empty());
    EXPECT_TRUE(native.config_path.empty());  // 空串视作缺省不存
    EXPECT_TRUE(native.readme_path.empty());
    EXPECT_TRUE(native.logs_dir.empty());

    const auto& py = cfg.entries[1];
    EXPECT_EQ(py.name, "beta");
    EXPECT_EQ(py.kind, "python");
    EXPECT_EQ(py.work_dir, py_exe.parent_path());
    EXPECT_FALSE(py.enabled);
    EXPECT_TRUE(py.python.empty());
}

// 旧字段兼容：work_dir 缺省且旧 start_dir 非空时沿用 start_dir；work_dir 出现时优先
TEST_F(ConfigTest, ParseStrategyWorkDirWithLegacyStartDir) {
    const auto legacy_exe = tmp_dir_ / "strategies" / "legacy";
    const auto explicit_exe = tmp_dir_ / "strategies" / "explicit";
    const auto legacy_dir = tmp_dir_ / "legacy_work";
    const auto explicit_dir = tmp_dir_ / "explicit_work";
    const nlohmann::json config = {
        {"strategy", nlohmann::json::array({{{"exe", legacy_exe.string()},
                                             {"start_dir", legacy_dir.string()},
                                             {"md_source", "dzmd_ctp"}},
                                            {{"exe", explicit_exe.string()},
                                             {"start_dir", legacy_dir.string()},
                                             {"work_dir", explicit_dir.string()},
                                             {"md_source", "dzmd_ctp"}}})}};
    write_json(config.dump());
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 2u);
    EXPECT_EQ(cfg.entries[0].work_dir, legacy_dir);
    EXPECT_EQ(cfg.entries[0].start_dir, legacy_dir);
    EXPECT_EQ(cfg.entries[1].work_dir, explicit_dir);
    EXPECT_EQ(cfg.entries[1].start_dir, explicit_dir);
}

// 旧配置条目出现 name 或 kind 即拒绝加载（无兼容层）
TEST_F(ConfigTest, ParseStrategyRejectsNameAndKindFields) {
    const auto native_exe = tmp_dir_ / "strategies" / "alpha";
    const auto py_exe = tmp_dir_ / "strategies" / "beta.py";
    const auto make_cfg = [&](const std::filesystem::path& exe, const nlohmann::json& extra) {
        nlohmann::json item = {{"exe", exe.string()}, {"md_source", "dzmd_ctp"}};
        item.update(extra);
        return nlohmann::json{{"strategy", nlohmann::json::array({item})}};
    };
    for (const nlohmann::json& value : {nlohmann::json("alpha"), nlohmann::json(7)}) {
        write_json(make_cfg(native_exe, nlohmann::json{{"name", value}}).dump());
        EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
    }
    for (const nlohmann::json& value : {nlohmann::json("native"), nlohmann::json("python"),
                                        nlohmann::json("ruby"), nlohmann::json(7)}) {
        write_json(make_cfg(py_exe, nlohmann::json{{"kind", value}}).dump());
        EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
    }
    write_json(make_cfg(py_exe, nlohmann::json::object()).dump());
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_EQ(cfg.entries[0].kind, "python");
}

// 派生策略 ID 非法（空/设备名/点分段/超长/保留名为负例）→ 拒绝加载
TEST_F(ConfigTest, ParseStrategyRejectsInvalidDerivedId) {
    const auto make_cfg = [&](const std::filesystem::path& exe) {
        return nlohmann::json{{"strategy", nlohmann::json::array({{{"exe", exe.string()},
                                                                   {"md_source", "dzmd_ctp"}}})}};
    };
    const auto strategies = tmp_dir_ / "strategies";
    for (const std::filesystem::path& exe :
         {strategies / "con", strategies / "a..b", strategies / ".exe", strategies / "DZMD_foo",
          strategies / std::string(64, 'a')}) {
        write_json(make_cfg(exe).dump());
        EXPECT_THROW(parse_master_json(config_path_), std::runtime_error) << exe.string();
    }
}

// 其它扩展名保留（alpha.txt → name alpha.txt, kind native）；.PY 大小写不敏感 → python
TEST_F(ConfigTest, ParseStrategyExeExtensionDerivation) {
    const auto strategies = tmp_dir_ / "strategies";
    const auto txt_exe = strategies / "alpha.txt";
    const auto py_exe = strategies / "Alpha.PY";
    const auto upper_exe = strategies / "Beta.EXE";
    const nlohmann::json config = {
        {"strategy",
         nlohmann::json::array({{{"exe", txt_exe.string()}, {"md_source", "dzmd_ctp"}},
                                {{"exe", py_exe.string()}, {"md_source", "dzmd_ctp"}},
                                {{"exe", upper_exe.string()}, {"md_source", "dzmd_ctp"}}})}};
    write_json(config.dump());
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 3u);
    EXPECT_EQ(cfg.entries[0].name, "alpha.txt");
    EXPECT_EQ(cfg.entries[0].kind, "native");
    EXPECT_EQ(cfg.entries[1].name, "Alpha");
    EXPECT_EQ(cfg.entries[1].kind, "python");
    EXPECT_EQ(cfg.entries[2].name, "Beta");
    EXPECT_EQ(cfg.entries[2].kind, "native");
}

// 忽略 ASCII 大小写重名（Alpha 与 alpha）→ 拒绝加载
TEST_F(ConfigTest, ParseStrategyRejectsDuplicateIdCaseInsensitive) {
    const auto strategies = tmp_dir_ / "strategies";
    const nlohmann::json config = {
        {"strategy",
         nlohmann::json::array(
             {{{"exe", (strategies / "Alpha").string()}, {"md_source", "dzmd_ctp"}},
              {{"exe", (strategies / "alpha.exe").string()}, {"md_source", "dzmd_ctp"}}})}};
    write_json(config.dump());
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
}

// 策略 ID 与其它进程共用镜像键空间：与非策略进程名 ASCII 大小写冲突 → 拒绝加载
TEST_F(ConfigTest, ParseStrategyRejectsNonStrategyProcessNameConflictCaseInsensitive) {
    const auto strategies = tmp_dir_ / "strategies";
    const nlohmann::json config = {
        {"md", {{"dzmd_ctp", nlohmann::json::object()}}},
        {"internal", {{"Alpha", nlohmann::json::object()}}},
        {"strategy", nlohmann::json::array(
                         {{{"exe", (strategies / "alpha").string()}, {"md_source", "dzmd_ctp"}}})}};
    write_json(config.dump());
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
}

// 策略 ID 允许点分段与 stg. 前缀
TEST_F(ConfigTest, ParseStrategyAllowsDottedAndPrefixedId) {
    const auto strategies = tmp_dir_ / "strategies";
    const nlohmann::json config = {
        {"strategy", nlohmann::json::array({{{"exe", (strategies / "stg.demo-v2").string()},
                                             {"md_source", "dzmd_ctp"}}})}};
    write_json(config.dump());
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_EQ(cfg.entries[0].name, "stg.demo-v2");
}

// python 字段仅 kind=python 可出现，且必须非空 string
TEST_F(ConfigTest, ParseStrategyPythonRestrictions) {
    const auto native_exe = tmp_dir_ / "strategies" / "alpha";
    const auto py_exe = tmp_dir_ / "strategies" / "beta.py";
    const auto make_cfg = [&](const std::filesystem::path& exe, const nlohmann::json& python) {
        nlohmann::json item = {
            {"exe", exe.string()}, {"md_source", "dzmd_ctp"}, {"python", python}};
        return nlohmann::json{{"strategy", nlohmann::json::array({item})}};
    };
    write_json(make_cfg(native_exe, "/usr/bin/python3").dump());
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
    write_json(make_cfg(py_exe, "").dump());
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
    write_json(make_cfg(py_exe, 7).dump());
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
    write_json(make_cfg(py_exe, "/usr/bin/python3").dump());
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_EQ(cfg.entries[0].python, "/usr/bin/python3");
}

// 策略 display_name 出现即拒绝；category 必须为 "strategy"；enabled 必须 bool；work_dir 必须非空
TEST_F(ConfigTest, ParseStrategyRejectsDisplayNameCategoryEnabledAndWorkDir) {
    const auto exe = tmp_dir_ / "strategies" / "alpha";
    const auto make_cfg = [&](const nlohmann::json& extra) {
        nlohmann::json item = {{"exe", exe.string()}, {"md_source", "dzmd_ctp"}};
        item.update(extra);
        return nlohmann::json{{"strategy", nlohmann::json::array({item})}};
    };
    write_json(make_cfg(nlohmann::json{{"display_name", "策略显示名"}}).dump());
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
    write_json(make_cfg(nlohmann::json{{"category", "other"}}).dump());
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
    write_json(make_cfg(nlohmann::json{{"category", 7}}).dump());
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
    write_json(make_cfg(nlohmann::json{{"enabled", "true"}}).dump());
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
    write_json(make_cfg(nlohmann::json{{"work_dir", ""}}).dump());
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
    write_json(make_cfg(nlohmann::json{{"work_dir", 7}}).dump());
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
    for (const char* field : {"config_path", "readme_path", "logs_dir"}) {
        write_json(make_cfg(nlohmann::json{{field, 7}}).dump());
        EXPECT_THROW(parse_master_json(config_path_), std::runtime_error) << field;
    }
    write_json(make_cfg(nlohmann::json{{"category", "strategy"}}).dump());
    EXPECT_NO_THROW(parse_master_json(config_path_));
}

// 非策略条目（md/td/internal/webui）出现任一策略专用字段即配置错误（含 exe）
TEST_F(ConfigTest, NonStrategyEntriesRejectAllStrategyFields) {
    const std::vector<std::pair<std::string, nlohmann::json>> fields = {
        {"category", "strategy"},
        {"exe", "x"},
        {"kind", "native"},
        {"work_dir", "/tmp"},
        {"md_source", "dzmd_ctp"},
        {"enabled", false},
        {"python", "/usr/bin/python3"},
        {"config_path", "/tmp/c"},
        {"readme_path", "/tmp/r"},
        {"logs_dir", "/tmp/l"},
    };
    for (const auto& [field, value] : fields) {
        nlohmann::json entry = {{"args", nlohmann::json::array()}, {field, value}};
        write_json(nlohmann::json{{"md", {{"dzmd_ctp", entry}}}}.dump());
        EXPECT_THROW(parse_master_json(config_path_), std::runtime_error) << "md." << field;
        write_json(nlohmann::json{{"td", {{"dztd_ctp", entry}}}}.dump());
        EXPECT_THROW(parse_master_json(config_path_), std::runtime_error) << "td." << field;
        write_json(nlohmann::json{{"internal", {{"dzsysmon", entry}}}}.dump());
        EXPECT_THROW(parse_master_json(config_path_), std::runtime_error) << "internal." << field;
        write_json(nlohmann::json{{"webui", entry}}.dump());
        EXPECT_THROW(parse_master_json(config_path_), std::runtime_error) << "webui." << field;
    }
    // start_dir 不是策略专用字段：非策略条目继续静默忽略
    write_json(nlohmann::json{{"md", {{"dzmd_ctp", {{"start_dir", "."}}}}}}.dump());
    EXPECT_NO_THROW(parse_master_json(config_path_));
    write_json(nlohmann::json{{"webui", {{"start_dir", "."}}}}.dump());
    EXPECT_NO_THROW(parse_master_json(config_path_));
}

// 策略携带 md_source: 解析进 ProcessEntry, 供启动编排与 env 注入
TEST_F(ConfigTest, ParseStrategyWithMdSource) {
    write_json(R"({
        "strategy": [
            {
                "exe": "/path/to/alpha",
                "md_source": "dzmd_ctp"
            }
        ]
    })");
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_EQ(cfg.entries[0].md_source, "dzmd_ctp");
}

// 策略缺 md_source: 配置错误 (解析抛异常)
TEST_F(ConfigTest, ParseStrategyMissingMdSourceThrows) {
    write_json(R"({
        "strategy": [
            {"exe": "/path/to/alpha"}
        ]
    })");
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
}

// 策略 md_source 为空串: 配置错误
TEST_F(ConfigTest, ParseStrategyEmptyMdSourceThrows) {
    write_json(R"({
        "strategy": [
            {"exe": "/path/to/alpha", "md_source": ""}
        ]
    })");
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
}

// 策略 md_source 含非法字符 (/): 配置错误
TEST_F(ConfigTest, ParseStrategyMdSourceInvalidCharThrows) {
    write_json(R"({
        "strategy": [
            {"exe": "/path/to/alpha", "md_source": "a/b"}
        ]
    })");
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
}

// 策略 md_source 过长 (>63): 配置错误
TEST_F(ConfigTest, ParseStrategyMdSourceTooLongThrows) {
    write_json(R"({
        "strategy": [
            {"exe": "/path/to/alpha",
             "md_source": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}
        ]
    })");
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
}

// 非 Strategy 条目携带 md_source: 配置错误 (契约 4.1 规则 6)
TEST_F(ConfigTest, ParseGatewayWithMdSourceThrows) {
    write_json(R"({
        "md": {
            "dzmd_ctp": {"args": [], "md_source": "ignored"}
        }
    })");
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
}

// webui 条目携带 md_source: 同样配置错误
TEST_F(ConfigTest, ParseWebuiWithMdSourceThrows) {
    write_json(R"({
        "webui": {"args": [], "md_source": "ignored"}
    })");
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
}

// ---- 策略条目持久化 (strategy section 数组) ----

// write_strategy_section 新增策略条目 (strategy section 从无到有)
TEST_F(ConfigTest, WriteStrategySectionCreatesEntry) {
    write_json(R"({"master": {}})");
    nlohmann::json entry = {
        {"exe", "/path/to/alpha"},
        {"args", nlohmann::json::array()},
        {"md_source", "dzmd_ctp"},
    };
    write_strategy_section(config_path_, entry);
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_EQ(cfg.entries[0].name, "alpha");
    EXPECT_EQ(cfg.entries[0].md_source, "dzmd_ctp");
    const auto data = read_json();
    ASSERT_EQ(data["strategy"].size(), 1u);
    EXPECT_FALSE(data["strategy"][0].contains("name"));
    EXPECT_FALSE(data["strategy"][0].contains("kind"));
}

// write_strategy_section 更新条目带 exe 但省略 md_source 时保留旧必填字段 md_source；
// 生产持久化传全量条目，未携带的可选字段按清除处理（见下方用例）
TEST_F(ConfigTest, WriteStrategySectionPreservesMdSourceOnUpdate) {
    write_json(R"({
        "strategy": [
            {"exe": "/path/to/alpha", "md_source": "dzmd_ctp", "args": ["old"]}
        ]
    })");
    // 兼容路径：仅提供 exe/args/restart（非生产持久化；生产路径恒带全量 exe）
    nlohmann::json entry = {
        {"exe", "/path/to/alpha"},
        {"args", nlohmann::json::array({"new_arg"})},
        {"restart", {{"enabled", true}, {"max_attempts", 5}, {"backoff_sec", 5}}},
    };
    write_strategy_section(config_path_, entry);
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_EQ(cfg.entries[0].name, "alpha");
    // 既有 md_source/exe 保留 (修复: 误写 md.<name> 段会把 md_source 写丢)
    EXPECT_EQ(cfg.entries[0].md_source, "dzmd_ctp");
    EXPECT_EQ(cfg.entries[0].args, std::vector<std::string>({"new_arg"}));
}

// write_strategy_section 输入缺 exe 或派生 ID 非法 → 抛 std::runtime_error
TEST_F(ConfigTest, WriteStrategySectionRequiresValidDerivedId) {
    write_json(R"({"master": {}})");
    EXPECT_THROW(write_strategy_section(config_path_, {{"md_source", "dzmd_ctp"}}),
                 std::runtime_error);
    EXPECT_THROW(write_strategy_section(config_path_, {{"exe", "/x/con"}}), std::runtime_error);
    EXPECT_THROW(write_strategy_section(config_path_, {{"exe", "/x/a..b"}}), std::runtime_error);
    // 非法输入不得落盘
    const auto data = read_json();
    EXPECT_FALSE(data.contains("strategy"));
}

// write_strategy_section 持久化全量策略字段；旧条目 display_name 合并后必须清除
TEST_F(ConfigTest, WriteStrategySectionPersistsAllFieldsAndDropsDisplayName) {
    const auto exe = tmp_dir_ / "strategies" / "alpha.py";
    const auto work_dir = tmp_dir_ / "strategies" / "alpha";
    write_json(R"({
        "strategy": [
            {"name": "alpha", "kind": "native", "exe": "/path/to/ALPHA.exe",
             "md_source": "dzmd_ctp", "display_name": "旧显示名", "start_dir": "/legacy",
             "args": ["old"]}
        ]
    })");
    const nlohmann::json entry = {
        {"category", "strategy"},
        {"exe", exe.string()},
        {"kind", "python"},
        {"work_dir", work_dir.string()},
        {"md_source", "dzmd_other"},
        {"enabled", true},
        {"python", "/usr/bin/python3"},
        {"config_path", "config.json"},
        {"readme_path", "README.md"},
        {"logs_dir", "logs"},
        {"args", nlohmann::json::array({"--x"})},
        {"env", {{"K", "V"}}},
        {"restart", {{"enabled", true}, {"max_attempts", 3}, {"backoff_sec", 1}}},
        {"display_name", "策略显示名"},
    };
    write_strategy_section(config_path_, entry);

    const auto data = read_json();
    ASSERT_TRUE(data.contains("strategy"));
    ASSERT_TRUE(data["strategy"].is_array());
    ASSERT_EQ(data["strategy"].size(), 1u);
    const auto& item = data["strategy"][0];
    for (const char* field : {"name", "kind", "display_name", "start_dir"}) {
        EXPECT_FALSE(item.contains(field)) << field;
    }
    EXPECT_EQ(item["category"], "strategy");
    EXPECT_EQ(item["exe"], exe.string());
    EXPECT_EQ(item["work_dir"], work_dir.string());
    EXPECT_EQ(item["md_source"], "dzmd_other");
    EXPECT_EQ(item["enabled"], true);
    EXPECT_EQ(item["python"], "/usr/bin/python3");
    EXPECT_EQ(item["config_path"], "config.json");
    EXPECT_EQ(item["readme_path"], "README.md");
    EXPECT_EQ(item["logs_dir"], "logs");
    EXPECT_EQ(item["args"], nlohmann::json::array({"--x"}));
    EXPECT_EQ(item["env"]["K"], "V");
    EXPECT_EQ(item["restart"]["max_attempts"], 3);

    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    const auto& s = cfg.entries[0];
    EXPECT_EQ(s.name, "alpha");
    EXPECT_TRUE(s.display_name.empty());
    EXPECT_EQ(s.exe, exe);
    EXPECT_EQ(s.kind, "python");
    EXPECT_EQ(s.work_dir, work_dir);
    EXPECT_EQ(s.start_dir, work_dir);
    EXPECT_EQ(s.md_source, "dzmd_other");
    EXPECT_TRUE(s.enabled);
    EXPECT_EQ(s.python, "/usr/bin/python3");
    EXPECT_EQ(s.config_path, "config.json");
    EXPECT_EQ(s.readme_path, "README.md");
    EXPECT_EQ(s.logs_dir, "logs");
}

// write_strategy_section 新增条目不携带 display_name
TEST_F(ConfigTest, WriteStrategySectionNewEntryDropsDisplayName) {
    write_json(R"({"master": {}})");
    const auto exe = tmp_dir_ / "strategies" / "beta";
    const nlohmann::json entry = {
        {"exe", exe.string()},
        {"md_source", "dzmd_ctp"},
        {"args", nlohmann::json::array()},
        {"display_name", "不应持久化"},
    };
    write_strategy_section(config_path_, entry);
    const auto data = read_json();
    ASSERT_TRUE(data.contains("strategy") && data["strategy"].is_array());
    ASSERT_EQ(data["strategy"].size(), 1u);
    EXPECT_FALSE(data["strategy"][0].contains("display_name"));
    EXPECT_FALSE(data["strategy"][0].contains("name"));
    EXPECT_FALSE(data["strategy"][0].contains("kind"));
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_TRUE(cfg.entries[0].display_name.empty());
    EXPECT_EQ(cfg.entries[0].name, "beta");
}

// 全量条目未携带可选字段 = 清除（SET 空串清除的落盘语义）；同时清除 display_name/start_dir
TEST_F(ConfigTest, WriteStrategySectionClearsAbsentOptionalFieldsAndLegacyKeys) {
    write_json(R"({
        "strategy": [
            {"name": "alpha", "exe": "/path/to/alpha.py", "md_source": "dzmd_ctp",
             "kind": "python", "work_dir": "/old", "python": "/usr/bin/python3",
             "config_path": "c.json", "readme_path": "README.md", "logs_dir": "logs",
             "display_name": "旧显示名", "start_dir": "/legacy", "args": ["old"]}
        ]
    })");
    const nlohmann::json full = {
        {"category", "strategy"},
        {"exe", "/path/to/alpha.py"},
        {"kind", "python"},
        {"work_dir", "/new"},
        {"md_source", "dzmd_ctp"},
        {"enabled", false},
        {"args", nlohmann::json::array()},
        {"env", nlohmann::json::object()},
        {"restart", {{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}}},
    };
    write_strategy_section(config_path_, full);

    const auto data = read_json();
    ASSERT_TRUE(data.contains("strategy") && data["strategy"].is_array());
    ASSERT_EQ(data["strategy"].size(), 1u);
    const auto& item = data["strategy"][0];
    for (const char* field : {"python", "config_path", "readme_path", "logs_dir", "display_name",
                              "start_dir", "name", "kind"}) {
        EXPECT_FALSE(item.contains(field)) << field;
    }

    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    const auto& e = cfg.entries[0];
    EXPECT_EQ(e.work_dir, "/new");
    EXPECT_TRUE(e.python.empty());
    EXPECT_TRUE(e.config_path.empty());
    EXPECT_TRUE(e.readme_path.empty());
    EXPECT_TRUE(e.logs_dir.empty());
    EXPECT_TRUE(e.display_name.empty());
}

// remove_strategy_section 删除指定策略条目, 其他条目保留
TEST_F(ConfigTest, RemoveStrategySectionDeletesEntry) {
    write_json(R"({
        "strategy": [
            {"exe": "/x/ALPHA", "md_source": "dzmd_ctp"},
            {"exe": "/x/beta", "md_source": "dzmd_ctp"}
        ]
    })");
    // 按 exe 派生 ID 做 ASCII 大小写不敏感匹配（ALPHA 命中 alpha）
    remove_strategy_section(config_path_, "alpha");
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_EQ(cfg.entries[0].name, "beta");
    const auto data = read_json();
    ASSERT_TRUE(data["strategy"].is_array());
    ASSERT_EQ(data["strategy"].size(), 1u);
    EXPECT_FALSE(data["strategy"][0].contains("name"));
    EXPECT_FALSE(data["strategy"][0].contains("kind"));
}

// remove_strategy_section 目标不存在: 无操作不抛
TEST_F(ConfigTest, RemoveStrategySectionIdempotent) {
    write_json(R"({"strategy": [{"exe": "/x/alpha", "md_source": "dzmd_ctp"}]})");
    EXPECT_NO_THROW(remove_strategy_section(config_path_, "nonexistent"));
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_EQ(cfg.entries[0].name, "alpha");
}

// remove_strategy_section 不按 name 字段匹配（只按 exe 派生 ID）
TEST_F(ConfigTest, RemoveStrategySectionIgnoresNameField) {
    write_json(R"({
        "strategy": [{"name": "alpha", "exe": "/x/beta", "md_source": "dzmd_ctp"}]
    })");
    remove_strategy_section(config_path_, "alpha");
    const auto data = read_json();
    ASSERT_TRUE(data["strategy"].is_array());
    EXPECT_EQ(data["strategy"].size(), 1u);
    remove_strategy_section(config_path_, "beta");
    const auto after = read_json();
    EXPECT_TRUE(after["strategy"].empty());
}

// ---- MasterConfig.md_ready_timeout_sec ----

TEST_F(ConfigTest, MasterConfigMdReadyTimeoutDefault) {
    // 旧文件无该字段 -> 默认 5
    auto cfg = MasterConfig::load(tmp_dir_ / "nonexistent.json");
    EXPECT_EQ(cfg.md_ready_timeout_sec, 5);
}

TEST_F(ConfigTest, MasterConfigSingleStopTimeoutLoadAndClamp) {
    write_json(R"({"master": {"single_stop_timeout_sec": 0}})");
    auto zero_cfg = parse_master_json(config_path_);
    EXPECT_EQ(zero_cfg.master.single_stop_timeout_sec, 1);

    write_json(R"({"master": {"single_stop_timeout_sec": -1}})");
    auto negative_cfg = parse_master_json(config_path_);
    EXPECT_EQ(negative_cfg.master.single_stop_timeout_sec, 1);
}

TEST_F(ConfigTest, MasterConfigMdReadyTimeoutLoadAndClamp) {
    write_json(R"({"master": {"md_ready_timeout_sec": 0}})");
    auto zero_cfg = parse_master_json(config_path_);
    // <1 clamp 到 1 (与 single_stop_timeout_sec 同规则)
    EXPECT_EQ(zero_cfg.master.md_ready_timeout_sec, 1);

    write_json(R"({"master": {"md_ready_timeout_sec": -1}})");
    auto negative_cfg = parse_master_json(config_path_);
    EXPECT_EQ(negative_cfg.master.md_ready_timeout_sec, 1);
}

TEST_F(ConfigTest, MasterConfigSavePreservesMdReadyTimeout) {
    nlohmann::json full = {
        {"master", {{"single_stop_timeout_sec", 3}, {"md_ready_timeout_sec", 7}}}};
    auto path = tmp_dir_ / "master_md_ready.json";
    std::ofstream(path) << full.dump(2);

    MasterConfig cfg;
    cfg.md_ready_timeout_sec = 9;
    cfg.save(path);

    std::ifstream ifs(path);
    nlohmann::json saved;
    ifs >> saved;
    EXPECT_EQ(saved["master"]["md_ready_timeout_sec"], 9);
    EXPECT_EQ(saved["master"]["single_stop_timeout_sec"], 3);
}

TEST_F(ConfigTest, ParseStrategyWithRestart) {
    write_json(R"({
        "strategy": [
            {
                "exe": "/path/to/strat",
                "md_source": "dzmd_ctp",
                "restart": {"enabled": true, "max_attempts": 3, "backoff_sec": 10}
            }
        ]
    })");
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);

    const auto& s = cfg.entries[0];
    EXPECT_EQ(s.name, "strat");
    EXPECT_TRUE(s.restart.enabled);
    EXPECT_EQ(s.restart.max_attempts, 3);
    EXPECT_EQ(s.restart.backoff_sec, 10);
}

TEST_F(ConfigTest, GatewayEntryWithExeThrows) {
    // 契约 process: 非策略条目不得出现策略专用字段 (含 exe)
    write_json(R"({
        "md": {"dzmd_ctp": {"exe": "dzmd_ctp"}}
    })");
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
}

TEST_F(ConfigTest, GatewayEntryIgnoresStartDir) {
    // 契约 process: start_dir 不是策略专用字段, 非策略条目继续静默忽略;
    // entry.exe 和 entry.start_dir 留空, 由 launch_child 调 find_exe_by_stem 实时填充
    write_json(R"({
        "md": {"dzmd_ctp": {"args": [], "start_dir": "."}}
    })");
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);

    const auto& e = cfg.entries[0];
    EXPECT_TRUE(e.exe.empty());
    EXPECT_TRUE(e.start_dir.empty());
}

TEST_F(ConfigTest, DefaultLogLevel) {
    write_json(R"({"master": {}})");
    auto cfg = parse_master_json(config_path_);
    EXPECT_EQ(cfg.master.single_stop_timeout_sec, 3);
}

TEST_F(ConfigTest, EmptyJson) {
    // 空 JSON object 等价于空配置, 所有字段使用默认值
    write_json(R"({})");
    auto cfg = parse_master_json(config_path_);
    EXPECT_EQ(cfg.master.single_stop_timeout_sec, 3);
    EXPECT_TRUE(cfg.entries.empty());
}

TEST_F(ConfigTest, ParseWebuiEntry) {
    // 契约 process: webui 段的 start_dir 字段被静默忽略 (exe 属策略专用字段, 出现即拒绝)
    // entry.name 内部统一为 "dzweb"
    write_json(R"({
        "webui": {
            "args": [],
            "start_dir": ".",
            "restart": {"enabled": true, "max_attempts": 5, "backoff_sec": 5}
        }
    })");
    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);

    const auto& w = cfg.entries[0];
    EXPECT_EQ(w.name, "dzweb");
    EXPECT_EQ(w.category, Category::WebUI);
    // exe 不从 json 读取, start_dir 静默忽略; 均留空由 launch_child 调 find_exe_by_stem 实时填充
    EXPECT_TRUE(w.exe.empty());
    EXPECT_TRUE(w.start_dir.empty());
    EXPECT_TRUE(w.args.empty());
    EXPECT_TRUE(w.restart.enabled);
    EXPECT_EQ(w.restart.max_attempts, 5);
}

TEST_F(ConfigTest, ParseWebuiEntryWithExeThrows) {
    // 契约 process: 非策略条目不得出现策略专用字段 (含 exe)
    write_json(R"({
        "webui": {"exe": "dzweb"}
    })");
    EXPECT_THROW(parse_master_json(config_path_), std::runtime_error);
}

TEST_F(ConfigTest, NoWebuiEntryMeansNoWebuiStart) {
    write_json(R"({"master": {}})");
    auto cfg = parse_master_json(config_path_);
    EXPECT_TRUE(cfg.entries.empty());
}

// ---- md/td section 拆分新测试 ----

TEST_F(ConfigTest, ParseMdAndTdSections) {
    write_json(R"({
        "md": {
            "dzmd_ctp": {"args": [], "restart": {"enabled": true, "max_attempts": 5, "backoff_sec": 5}}
        },
        "td": {
            "dztd_ctp": {"args": [], "restart": {"enabled": true, "max_attempts": 5, "backoff_sec": 5}}
        }
    })");
    auto cfg = parse_master_json(config_path_);
    EXPECT_EQ(cfg.entries.size(), 2u);
    auto md = std::find_if(cfg.entries.begin(), cfg.entries.end(),
                           [](const ProcessEntry& e) { return e.name == "dzmd_ctp"; });
    ASSERT_NE(md, cfg.entries.end());
    EXPECT_EQ(md->category, Category::GatewayMd);
    auto td = std::find_if(cfg.entries.begin(), cfg.entries.end(),
                           [](const ProcessEntry& e) { return e.name == "dztd_ctp"; });
    ASSERT_NE(td, cfg.entries.end());
    EXPECT_EQ(td->category, Category::GatewayTd);
}

TEST_F(ConfigTest, ParseLogSection) {
    write_json(R"({"log": {"level": "debug", "flush_on": "trace"}})");
    // log section 不再由 parse_master_json 加载到 Config 结构体,
    // 而是由 ShmManager 内部的 LogConfig 类用 core::load_json_section 自行加载
    auto log_json = dztrader::core::load_json_section<nlohmann::json>(config_path_, "log");
    EXPECT_EQ(log_json["level"], "debug");
    EXPECT_EQ(log_json["flush_on"], "trace");
}

TEST_F(ConfigTest, ParseShmSections) {
    write_json(R"({
        "shm": {
            "meta_file_size": 2097152,
            "event": {"page_size_mb": 64, "check_interval_min": 10}
        }
    })");
    auto cfg = parse_master_json(config_path_);
    EXPECT_EQ(cfg.shm_global.meta_file_size, 2097152);
    // event 子段不在此结构体中——ShmManager 内部的 EventShmConfig 类自行加载
}

// ---- write/remove gateway section with Category 参数 ----

TEST_F(ConfigTest, WriteGatewaySectionMdAndTd) {
    write_json(R"({"md": {}, "td": {}})");
    write_gateway_section(config_path_, Category::GatewayMd, "dzmd_ctp", {"--arg1"},
                          {.enabled = true, .max_attempts = 3, .backoff_sec = 5}, "CTP");
    write_gateway_section(config_path_, Category::GatewayTd, "dztd_ctp", {"--arg2"},
                          {.enabled = true, .max_attempts = 5, .backoff_sec = 10}, "");

    auto cfg = parse_master_json(config_path_);
    EXPECT_EQ(cfg.entries.size(), 2u);

    auto md = std::find_if(cfg.entries.begin(), cfg.entries.end(),
                           [](const ProcessEntry& e) { return e.name == "dzmd_ctp"; });
    ASSERT_NE(md, cfg.entries.end());
    EXPECT_EQ(md->category, Category::GatewayMd);
    EXPECT_EQ(md->args.size(), 1u);
    EXPECT_EQ(md->args[0], "--arg1");
    EXPECT_TRUE(md->restart.enabled);
    EXPECT_EQ(md->restart.max_attempts, 3);
    EXPECT_EQ(md->restart.backoff_sec, 5);
    EXPECT_EQ(md->display_name, "CTP");

    auto td = std::find_if(cfg.entries.begin(), cfg.entries.end(),
                           [](const ProcessEntry& e) { return e.name == "dztd_ctp"; });
    ASSERT_NE(td, cfg.entries.end());
    EXPECT_EQ(td->category, Category::GatewayTd);
    EXPECT_EQ(td->args.size(), 1u);
    EXPECT_EQ(td->args[0], "--arg2");
    EXPECT_EQ(td->restart.max_attempts, 5);
    EXPECT_EQ(td->restart.backoff_sec, 10);
    EXPECT_TRUE(td->display_name.empty());
}

TEST_F(ConfigTest, RemoveGatewaySectionByCategory) {
    write_json(R"({
        "md": {"dzmd_ctp": {"args": []}},
        "td": {"dztd_ctp": {"args": []}}
    })");
    remove_gateway_section(config_path_, Category::GatewayMd, "dzmd_ctp");

    auto cfg = parse_master_json(config_path_);
    EXPECT_EQ(cfg.entries.size(), 1u);
    EXPECT_EQ(cfg.entries[0].name, "dztd_ctp");
    EXPECT_EQ(cfg.entries[0].category, Category::GatewayTd);
}

// ---- internal 段持久化: 写入/删除按类别路由到 internal (不误写 md/td) ----

TEST_F(ConfigTest, WriteInternalSectionRoutesToInternalSection) {
    write_json(R"({"master": {}})");
    write_gateway_section(config_path_, Category::Internal, "dzsysmon", {"--config", "x.json"},
                          {.enabled = true, .max_attempts = 3, .backoff_sec = 7}, "系统监控");

    const auto data = read_json();
    ASSERT_TRUE(data.contains("internal"));
    ASSERT_TRUE(data["internal"].contains("dzsysmon"));
    EXPECT_FALSE(data.contains("md"));
    EXPECT_FALSE(data.contains("td"));
    const auto& entry = data["internal"]["dzsysmon"];
    EXPECT_FALSE(entry.contains("exe"));
    EXPECT_FALSE(entry.contains("start_dir"));
    EXPECT_EQ(entry["display_name"], "系统监控");

    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_EQ(cfg.entries[0].name, "dzsysmon");
    EXPECT_EQ(cfg.entries[0].category, Category::Internal);
    EXPECT_EQ(cfg.entries[0].args.size(), 2u);
    EXPECT_EQ(cfg.entries[0].restart.max_attempts, 3);
}

TEST_F(ConfigTest, RemoveInternalSectionByCategory) {
    write_json(R"({
        "internal": {
            "dzsysmon": {"args": []},
            "other_internal": {"args": []}
        }
    })");
    remove_gateway_section(config_path_, Category::Internal, "dzsysmon");

    auto cfg = parse_master_json(config_path_);
    ASSERT_EQ(cfg.entries.size(), 1u);
    EXPECT_EQ(cfg.entries[0].name, "other_internal");
    EXPECT_EQ(cfg.entries[0].category, Category::Internal);
}

// ---- MasterConfig (master section, 仅 single_stop_timeout_sec) ----

TEST_F(ConfigTest, MasterConfigLoadDefault) {
    // 文件不存在 -> 默认值
    auto cfg = MasterConfig::load(tmp_dir_ / "nonexistent.json");
    EXPECT_EQ(cfg.single_stop_timeout_sec, 3);
}

TEST_F(ConfigTest, MasterConfigLoadFromSection) {
    nlohmann::json full = {{"master", {{"single_stop_timeout_sec", 10}}}};
    auto path = tmp_dir_ / "master_test.json";
    std::ofstream(path) << full.dump(2);

    auto cfg = MasterConfig::load(path);
    EXPECT_EQ(cfg.single_stop_timeout_sec, 10);
}

TEST_F(ConfigTest, MasterConfigSavePreservesOtherFields) {
    // 初始文件: master 段含 single_stop_timeout_sec + 自定义字段 other_field
    nlohmann::json full = {{"master", {{"single_stop_timeout_sec", 5}, {"other_field", "keep_me"}}},
                           {"log", {{"level", "info"}}}};
    auto path = tmp_dir_ / "master_save_test.json";
    std::ofstream(path) << full.dump(2);

    // 修改 single_stop_timeout_sec 后 save
    MasterConfig cfg;
    cfg.single_stop_timeout_sec = 99;
    cfg.save(path);

    // 验证: master.single_stop_timeout_sec 已更新, other_field 保留, log 段保留
    std::ifstream ifs(path);
    nlohmann::json saved;
    ifs >> saved;
    EXPECT_EQ(saved["master"]["single_stop_timeout_sec"], 99);
    EXPECT_EQ(saved["master"]["other_field"], "keep_me");
    EXPECT_EQ(saved["log"]["level"], "info");
}

// [master] 段清理策略字段: 旧文件无字段走默认 (与旧硬编码 200/24 一致); 双 0 往返
TEST_F(ConfigTest, MasterConfigCleanupPolicyRoundTrip) {
    // 旧配置文件无此字段 -> WITH_DEFAULT 补默认值 (自愈)
    write_json(R"({"master": {}})");
    auto old_cfg = MasterConfig::load(config_path_);
    EXPECT_EQ(old_cfg.cleanup_max_page_count, 200u);
    EXPECT_EQ(old_cfg.cleanup_max_page_age_hours, 24u);

    // 显式双 0 (不清理) 写入配置文件后 load 读回验证 (模拟人工改配置后重启读取)
    write_json(R"({"master": {"cleanup_max_page_count": 0, "cleanup_max_page_age_hours": 0}})");
    auto cfg = MasterConfig::load(config_path_);
    EXPECT_EQ(cfg.cleanup_max_page_count, 0u);
    EXPECT_EQ(cfg.cleanup_max_page_age_hours, 0u);
}

// [master] python_executable: 缺省空串; 显式配置读回; save 保留该字段
TEST_F(ConfigTest, MasterConfigPythonExecutableRoundTrip) {
    write_json(R"({"master": {}})");
    EXPECT_TRUE(MasterConfig::load(config_path_).python_executable.empty());

    write_json(R"({"master": {"python_executable": "/opt/python3/bin/python3.12"}})");
    auto cfg = MasterConfig::load(config_path_);
    EXPECT_EQ(cfg.python_executable, "/opt/python3/bin/python3.12");

    cfg.single_stop_timeout_sec = 9;
    cfg.save(config_path_);
    const auto saved = read_json();
    EXPECT_EQ(saved["master"]["python_executable"], "/opt/python3/bin/python3.12");
    EXPECT_EQ(saved["master"]["single_stop_timeout_sec"], 9);
}

// ---- ShmGlobalConfig (shm section, 仅 meta_file_size) ----

TEST_F(ConfigTest, ShmGlobalConfigLoadDefault) {
    auto cfg = ShmGlobalConfig::load(tmp_dir_ / "nonexistent.json");
    EXPECT_EQ(cfg.meta_file_size, 1 * 1024 * 1024);
}

TEST_F(ConfigTest, ShmGlobalConfigLoadFromSection) {
    nlohmann::json full = {{"shm",
                            {
                                {"meta_file_size", 2 * 1024 * 1024},
                                {"event", {{"page_size_mb", 32}}}  // event 子段应被忽略
                            }}};
    auto path = tmp_dir_ / "shm_global_test.json";
    std::ofstream(path) << full.dump(2);

    auto cfg = ShmGlobalConfig::load(path);
    EXPECT_EQ(cfg.meta_file_size, 2 * 1024 * 1024);
}

TEST_F(ConfigTest, ShmGlobalConfigSavePreservesEventSubsection) {
    // 初始: shm.meta_file_size=1MB + shm.event={page_size_mb:32,...}
    nlohmann::json full = {{"shm",
                            {{"meta_file_size", 1 * 1024 * 1024},
                             {"event", {{"page_size_mb", 32}, {"check_interval_min", 5}}}}}};
    auto path = tmp_dir_ / "shm_global_save_test.json";
    std::ofstream(path) << full.dump(2);

    // 修改 meta_file_size 后 save
    ShmGlobalConfig cfg;
    cfg.meta_file_size = 4 * 1024 * 1024;
    cfg.save(path);

    // 验证: meta_file_size 更新, event 子段保留
    std::ifstream ifs(path);
    nlohmann::json saved;
    ifs >> saved;
    EXPECT_EQ(saved["shm"]["meta_file_size"], 4 * 1024 * 1024);
    EXPECT_EQ(saved["shm"]["event"]["page_size_mb"], 32);
    EXPECT_EQ(saved["shm"]["event"]["check_interval_min"], 5);
}

// ---- 默认配置生成: 包含 webui 段 (默认启动 dzweb 后台) ----

TEST_F(ConfigTest, DefaultConfigIncludesWebui) {
    auto path = tmp_dir_ / "default_dztraderd.json";
    generate_default_config(path);
    ASSERT_TRUE(std::filesystem::exists(path));

    auto cfg = parse_master_json(path);
    const auto it = std::find_if(cfg.entries.begin(), cfg.entries.end(),
                                 [](const ProcessEntry& e) { return e.name == "dzweb"; });
    ASSERT_NE(it, cfg.entries.end());
    const auto& w = *it;
    EXPECT_EQ(w.category, Category::WebUI);
    // 契约 process: exe 和 start_dir 不持久化, 留空由 launch_child 填充
    EXPECT_TRUE(w.exe.empty());
    EXPECT_TRUE(w.start_dir.empty());
    EXPECT_TRUE(w.restart.enabled);
    EXPECT_EQ(w.restart.max_attempts, 5);
}

TEST_F(ConfigTest, DefaultConfigCreatesParentDirectoriesAndDefaults) {
    const auto path = tmp_dir_ / "nested" / "configs" / "dztraderd.json";
    ASSERT_FALSE(std::filesystem::exists(path.parent_path()));
    generate_default_config(path);
    ASSERT_TRUE(std::filesystem::exists(path));

    // 默认文件是仓库无 *.example 模板时唯一的默认配置守卫
    const auto data = read_json(path);
    EXPECT_EQ(data["log"]["level"], "info");
    EXPECT_EQ(data["log"]["flush_on"], "warning");
    EXPECT_EQ(data["master"]["single_stop_timeout_sec"], 3);
    EXPECT_EQ(data["shm"]["meta_file_size"], 1 * 1024 * 1024);
    EXPECT_EQ(data["shm"]["event"]["page_size_mb"], 32);
    EXPECT_EQ(data["shm"]["event"]["check_interval_min"], 5);

    auto cfg = parse_master_json(path);
    EXPECT_EQ(cfg.master.single_stop_timeout_sec, 3);
    EXPECT_EQ(cfg.master.md_ready_timeout_sec, 5);
    EXPECT_EQ(cfg.shm_global.meta_file_size, 1 * 1024 * 1024);
    // 默认条目: dzweb + internal.dzsysmon
    ASSERT_EQ(cfg.entries.size(), 2u);
    EXPECT_EQ(std::count_if(cfg.entries.begin(), cfg.entries.end(),
                            [](const ProcessEntry& e) { return e.name == "dzweb"; }),
              1);
    EXPECT_EQ(std::count_if(cfg.entries.begin(), cfg.entries.end(),
                            [](const ProcessEntry& e) { return e.name == "dzsysmon"; }),
              1);
}

TEST_F(ConfigTest, DefaultConfigNotOverwriteExisting) {
    auto path = tmp_dir_ / "default_dztraderd.json";
    std::ofstream(path) << R"({"master": {"single_stop_timeout_sec": 10}})";
    generate_default_config(path);
    auto cfg = parse_master_json(path);
    EXPECT_EQ(cfg.master.single_stop_timeout_sec, 10);
    EXPECT_TRUE(cfg.entries.empty());  // 已有文件不含 webui 段, 不覆盖
}

// 默认配置生成器写入 internal.dzsysmon 默认条目（issue #70: 随可执行文件一起加入）
TEST_F(ConfigTest, DefaultConfigIncludesDzsysmonInternalEntry) {
    auto path = tmp_dir_ / "default_internal.json";
    generate_default_config(path);
    const auto data = read_json(path);
    ASSERT_TRUE(data.contains("internal"));
    ASSERT_TRUE(data["internal"].is_object());
    ASSERT_TRUE(data["internal"].contains("dzsysmon"));
    EXPECT_TRUE(data["internal"]["dzsysmon"]["args"].is_array());

    auto cfg = parse_master_json(path);
    const auto it = std::find_if(cfg.entries.begin(), cfg.entries.end(), [](const ProcessEntry& e) {
        return e.category == Category::Internal;
    });
    ASSERT_NE(it, cfg.entries.end());
    EXPECT_EQ(it->name, "dzsysmon");
    EXPECT_TRUE(it->restart.enabled);
    EXPECT_EQ(it->restart.max_attempts, 5);
    EXPECT_EQ(it->restart.backoff_sec, 5);
}

// #900：目标文件存在但无法打开/读取时拒绝写回，既有其它 section 不被清空/覆盖。
TEST_F(ConfigTest, SaveJsonSectionUnreadableFileThrowsAndPreservesOtherSections) {
    write_json(R"({
        "log": {"level": "debug"},
        "master": {"single_stop_timeout_sec": 9},
        "td": {"qry_min_interval_ms": 1100, "accounts": []}
    })");
    const std::string before = read_file_bytes(config_path_);

    bool keeps_original = false;
    bool threw = false;
    std::string message;
    {
        dztrader::test::UnreadableFileGuard guard(config_path_);
        ASSERT_TRUE(guard.active());
        keeps_original = guard.keeps_original_file();
        try {
            dztrader::core::save_json_section<nlohmann::json>(
                config_path_, "master", nlohmann::json{{"single_stop_timeout_sec", 42}});
        } catch (const std::runtime_error& e) {
            threw = true;
            message = e.what();
        }
        EXPECT_TRUE(threw) << "expected std::runtime_error for unreadable config file";
        EXPECT_NE(message.find("config read failed"), std::string::npos) << message;
        EXPECT_NE(message.find(config_path_.string()), std::string::npos) << message;
        if (!guard.keeps_original_file()) {
            EXPECT_TRUE(std::filesystem::is_directory(config_path_))
                << "unreadable file must not be overwritten";
        }
    }
    if (keeps_original) {
        EXPECT_EQ(read_file_bytes(config_path_), before);
        const auto data = read_json();
        EXPECT_EQ(data["log"]["level"], "debug");
        EXPECT_EQ(data["td"]["qry_min_interval_ms"], 1100);
        EXPECT_EQ(data["master"]["single_stop_timeout_sec"], 9);
    }
}

// #900 回归：JSON 损坏时仍备份原文件并以空 object 起步（不丢备份、不静默清空现场）。
TEST_F(ConfigTest, SaveJsonSectionCorruptJsonBacksUpAndStartsEmpty) {
    const std::string corrupt = R"({"log": {"level": "debug"}, )";
    write_json(corrupt);

    EXPECT_NO_THROW(dztrader::core::save_json_section<nlohmann::json>(
        config_path_, "master", nlohmann::json{{"single_stop_timeout_sec", 7}}));

    const auto data = read_json();
    EXPECT_EQ(data["master"]["single_stop_timeout_sec"], 7);
    EXPECT_FALSE(data.contains("log"));

    std::optional<std::filesystem::path> backup;
    int backup_count = 0;
    const std::string prefix = config_path_.filename().string() + ".corrupt.";
    for (const auto& entry : std::filesystem::directory_iterator(tmp_dir_)) {
        if (entry.path().filename().string().rfind(prefix, 0) == 0) {
            ++backup_count;
            backup = entry.path();
        }
    }
    ASSERT_EQ(backup_count, 1);
    ASSERT_TRUE(backup.has_value());
    EXPECT_EQ(read_file_bytes(*backup), corrupt);
}

// ===== strategy_console 配置段（#1011）=====

TEST_F(ConfigTest, StrategyConsoleConfigLoadsValidAndClampsInterval) {
    write_json(R"({
        "log": {"level": "debug"},
        "strategy_console": {
            "max_rows_per_strategy": 123,
            "max_age_days": 7,
            "max_total_rows": 4567,
            "cleanup_interval_sec": 10
        }
    })");
    const platform::StrategyConsoleConfig config = load_strategy_console_config(config_path_);
    EXPECT_EQ(config.max_rows_per_strategy, 123);
    EXPECT_EQ(config.max_age_days, 7);
    EXPECT_EQ(config.max_total_rows, 4567);
    EXPECT_EQ(config.cleanup_interval_sec, 60);  // 10 钳为 60 后生效

    const auto data = read_json();
    EXPECT_EQ(data["log"]["level"], "debug");
    EXPECT_EQ(data["strategy_console"]["cleanup_interval_sec"], 60);
    EXPECT_EQ(data["strategy_console"]["max_rows_per_strategy"], 123);
    EXPECT_EQ(data["strategy_console"].size(), 4u);
}

TEST_F(ConfigTest, StrategyConsoleConfigMissingSectionSelfHealsDefaults) {
    write_json(R"({
        "log": {"level": "info"},
        "master": {"single_stop_timeout_sec": 9}
    })");
    const platform::StrategyConsoleConfig config = load_strategy_console_config(config_path_);
    EXPECT_EQ(config.max_rows_per_strategy, 5000);
    EXPECT_EQ(config.max_age_days, 30);
    EXPECT_EQ(config.max_total_rows, 100000);
    EXPECT_EQ(config.cleanup_interval_sec, 3600);

    const auto data = read_json();
    ASSERT_TRUE(data.contains("strategy_console"));
    ASSERT_TRUE(data["strategy_console"].is_object());
    EXPECT_EQ(data["strategy_console"].size(), 4u);
    EXPECT_EQ(data["strategy_console"]["max_rows_per_strategy"], 5000);
    EXPECT_EQ(data["strategy_console"]["max_age_days"], 30);
    EXPECT_EQ(data["strategy_console"]["max_total_rows"], 100000);
    EXPECT_EQ(data["strategy_console"]["cleanup_interval_sec"], 3600);
    EXPECT_FALSE(data["strategy_console"].contains("flush_interval_ms"));
    // 其它 section 保留
    EXPECT_EQ(data["log"]["level"], "info");
    EXPECT_EQ(data["master"]["single_stop_timeout_sec"], 9);
}

TEST_F(ConfigTest, StrategyConsoleConfigInvalidSectionSelfHealsDefaults) {
    const std::vector<std::string> invalid_sections = {
        R"({"max_rows_per_strategy": 100, "max_age_days": 7, "max_total_rows": 1000})",
        R"({"max_rows_per_strategy": "100", "max_age_days": 7, "max_total_rows": 1000, "cleanup_interval_sec": 60})",
        R"({"max_rows_per_strategy": 100.5, "max_age_days": 7, "max_total_rows": 1000, "cleanup_interval_sec": 60})",
        R"({"max_rows_per_strategy": 0, "max_age_days": 7, "max_total_rows": 1000, "cleanup_interval_sec": 60})",
        R"({"max_rows_per_strategy": 100, "max_age_days": -1, "max_total_rows": 1000, "cleanup_interval_sec": 60})",
        R"({"max_rows_per_strategy": 100, "max_age_days": 7, "max_total_rows": 1000, "cleanup_interval_sec": 0})",
        R"({"max_rows_per_strategy": true, "max_age_days": 7, "max_total_rows": 1000, "cleanup_interval_sec": 60})",
        R"({"max_rows_per_strategy": 100, "max_age_days": 7, "max_total_rows": 1000, "cleanup_interval_sec": 2147483648})",
        R"([])",
    };
    for (const std::string& section : invalid_sections) {
        write_json(R"({"log": {"level": "info"}, "strategy_console": )" + section + "}");
        const platform::StrategyConsoleConfig config = load_strategy_console_config(config_path_);
        EXPECT_EQ(config.max_rows_per_strategy, 5000) << section;
        EXPECT_EQ(config.max_age_days, 30) << section;
        EXPECT_EQ(config.max_total_rows, 100000) << section;
        EXPECT_EQ(config.cleanup_interval_sec, 3600) << section;

        const auto data = read_json();
        EXPECT_EQ(data["log"]["level"], "info") << section;
        EXPECT_EQ(data["strategy_console"]["max_rows_per_strategy"], 5000) << section;
        EXPECT_EQ(data["strategy_console"]["max_age_days"], 30) << section;
        EXPECT_EQ(data["strategy_console"]["max_total_rows"], 100000) << section;
        EXPECT_EQ(data["strategy_console"]["cleanup_interval_sec"], 3600) << section;
        EXPECT_EQ(data["strategy_console"].size(), 4u) << section;
    }
}

TEST_F(ConfigTest, StrategyConsoleConfigParseRejectsInvalidPayloads) {
    const nlohmann::json valid = {{"max_rows_per_strategy", 5000},
                                  {"max_age_days", 30},
                                  {"max_total_rows", 100000},
                                  {"cleanup_interval_sec", 3600}};
    const auto ok = parse_strategy_console_config(valid);
    ASSERT_TRUE(ok.ok);
    EXPECT_FALSE(ok.clamped);
    EXPECT_EQ(ok.config, platform::StrategyConsoleConfig{});

    for (const char* key :
         {"max_rows_per_strategy", "max_age_days", "max_total_rows", "cleanup_interval_sec"}) {
        nlohmann::json missing = valid;
        missing.erase(key);
        EXPECT_FALSE(parse_strategy_console_config(missing).ok) << key;

        for (const nlohmann::json& bad :
             {nlohmann::json("5"), nlohmann::json(5.5), nlohmann::json(true), nlohmann::json(0),
              nlohmann::json(-3), nlohmann::json(nullptr)}) {
            nlohmann::json invalid = valid;
            invalid[key] = bad;
            const auto result = parse_strategy_console_config(invalid);
            EXPECT_FALSE(result.ok) << key << "=" << bad.dump();
        }
    }
    EXPECT_FALSE(parse_strategy_console_config(nlohmann::json::array()).ok);
    EXPECT_FALSE(parse_strategy_console_config(nlohmann::json("x")).ok);

    nlohmann::json low = valid;
    low["cleanup_interval_sec"] = 10;
    const auto clamped = parse_strategy_console_config(low);
    ASSERT_TRUE(clamped.ok);
    EXPECT_TRUE(clamped.clamped);
    EXPECT_EQ(clamped.requested_cleanup_interval_sec, 10);
    EXPECT_EQ(clamped.config.cleanup_interval_sec, 60);
}

TEST_F(ConfigTest, StrategyConsoleConfigSaveWritesOnlyFourFieldsAndPreservesOthers) {
    write_json(R"({
        "log": {"level": "debug"},
        "strategy_console": {
            "max_rows_per_strategy": 1,
            "max_age_days": 1,
            "max_total_rows": 1,
            "cleanup_interval_sec": 1,
            "flush_interval_ms": 500
        }
    })");
    platform::StrategyConsoleConfig config;
    config.max_rows_per_strategy = 42;
    config.max_age_days = 3;
    config.max_total_rows = 999;
    config.cleanup_interval_sec = 120;
    save_strategy_console_config(config_path_, config);

    const auto data = read_json();
    EXPECT_EQ(data["log"]["level"], "debug");
    ASSERT_TRUE(data["strategy_console"].is_object());
    EXPECT_EQ(data["strategy_console"].size(), 4u);
    EXPECT_FALSE(data["strategy_console"].contains("flush_interval_ms"));
    EXPECT_EQ(data["strategy_console"]["max_rows_per_strategy"], 42);
    EXPECT_EQ(data["strategy_console"]["max_age_days"], 3);
    EXPECT_EQ(data["strategy_console"]["max_total_rows"], 999);
    EXPECT_EQ(data["strategy_console"]["cleanup_interval_sec"], 120);
}

TEST_F(ConfigTest, DefaultConfigIncludesStrategyConsoleDefaults) {
    auto path = tmp_dir_ / "default_strategy_console.json";
    generate_default_config(path);
    const auto data = read_json(path);
    ASSERT_TRUE(data.contains("strategy_console"));
    ASSERT_TRUE(data["strategy_console"].is_object());
    EXPECT_EQ(data["strategy_console"].size(), 4u);
    EXPECT_EQ(data["strategy_console"]["max_rows_per_strategy"], 5000);
    EXPECT_EQ(data["strategy_console"]["max_age_days"], 30);
    EXPECT_EQ(data["strategy_console"]["max_total_rows"], 100000);
    EXPECT_EQ(data["strategy_console"]["cleanup_interval_sec"], 3600);
    EXPECT_FALSE(data["strategy_console"].contains("flush_interval_ms"));
}

}  // namespace
}  // namespace dztrader::master
