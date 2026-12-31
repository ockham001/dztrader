#include <gtest/gtest.h>
#include <dztrader/core/this_process.h>
#include <nlohmann/json.hpp>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>
#include "config.h"

namespace fs = std::filesystem;

using dztrader::webui::generate_default_config;
using dztrader::webui::is_loopback_listen;
using dztrader::webui::load_webui_config;

class WebuiConfigTest : public ::testing::Test {
protected:
    fs::path tmp_;
    void SetUp() override {
        // §3.5：ctest -j 下同二进制各用例是独立进程，固定文件名会互相覆盖
        std::random_device rd;
        tmp_ = fs::temp_directory_path() /
               ("dz_webui_config_test_" +
                std::to_string(static_cast<uint32_t>(dztrader::this_process::pid())) + "_" +
                std::to_string(rd()));
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove(tmp_, ec);
    }
    void write(const std::string& content) { std::ofstream(tmp_) << content; }
};

TEST_F(WebuiConfigTest, ParsesAllFields) {
    write(R"({
"server": {"listen": "0.0.0.0", "port": 8080},
"auth": {"jwt_secret": "test_secret_key_at_least_32_chars_long", "token_ttl_sec": 3600},
"admin": {"username": "admin", "password": "admin123"}
})");
    auto cfg = load_webui_config(tmp_);
    EXPECT_EQ(cfg.server_listen, "0.0.0.0");
    EXPECT_EQ(cfg.server_port, 8080);
    EXPECT_EQ(cfg.jwt_secret, "test_secret_key_at_least_32_chars_long");
    EXPECT_EQ(cfg.token_ttl_sec, 3600);
    EXPECT_EQ(cfg.admin_username, "admin");
    EXPECT_EQ(cfg.admin_password, "admin123");
    EXPECT_FALSE(cfg.admin_password_is_default);
}

TEST_F(WebuiConfigTest, UsesDefaultPasswordWhenPasswordMissing) {
    write(R"({
"server": {"listen": "0.0.0.0", "port": 8080},
"auth": {"jwt_secret": "test_secret_key_at_least_32_chars_long"},
"admin": {"username": "admin"}
})");
    auto cfg = load_webui_config(tmp_);
    EXPECT_EQ(cfg.admin_password, "88888888");
    EXPECT_TRUE(cfg.admin_password_is_default);
}

TEST_F(WebuiConfigTest, ThrowsOnMissingFile) {
    EXPECT_THROW(load_webui_config("/nonexistent/path.json"), std::runtime_error);
}

TEST_F(WebuiConfigTest, ThrowsOnInvalidJson) {
    write("{ not json");
    EXPECT_THROW(load_webui_config(tmp_), std::runtime_error);
}

TEST_F(WebuiConfigTest, ThrowsWhenRootIsNotObject) {
    write("[]");
    EXPECT_THROW(load_webui_config(tmp_), std::runtime_error);
}

TEST_F(WebuiConfigTest, MissingAuthSectionYieldsEmptySecretAndDefaultTtl) {
    write(R"({
"server": {"listen": "127.0.0.1", "port": 9000},
"admin": {"username": "admin"}
})");
    auto cfg = load_webui_config(tmp_);
    EXPECT_TRUE(cfg.jwt_secret.empty());  // 缺失 auth 段 = 空密钥（加载器默认值）
    EXPECT_EQ(cfg.token_ttl_sec, 3600u);
    EXPECT_EQ(cfg.refresh_ttl_sec, 604800u);
}

// 契约 rest §2.7：refresh_ttl_sec 缺省 604800s（7 天），显式配置按文件解析
TEST_F(WebuiConfigTest, RefreshTtlDefaultsToSevenDays) {
    write(R"({
"server": {"listen": "0.0.0.0", "port": 8080},
"auth": {"jwt_secret": "test_secret_key_at_least_32_chars_long", "token_ttl_sec": 3600}
})");
    auto cfg = load_webui_config(tmp_);
    EXPECT_EQ(cfg.refresh_ttl_sec, 604800u);
}

TEST_F(WebuiConfigTest, ParsesExplicitRefreshTtl) {
    write(R"({
"server": {"listen": "0.0.0.0", "port": 8080},
"auth": {"jwt_secret": "test_secret_key_at_least_32_chars_long", "refresh_ttl_sec": 123456}
})");
    auto cfg = load_webui_config(tmp_);
    EXPECT_EQ(cfg.refresh_ttl_sec, 123456u);
}

// 默认生成配置包含 auth.refresh_ttl_sec 且等于结构体默认值
TEST_F(WebuiConfigTest, GeneratedConfigIncludesRefreshTtlDefault) {
    fs::remove(tmp_);
    generate_default_config(tmp_);
    std::ifstream ifs(tmp_);
    ASSERT_TRUE(static_cast<bool>(ifs));
    nlohmann::json data;
    ifs >> data;
    const dztrader::webui::WebuiConfig cfg{};
    EXPECT_EQ(cfg.refresh_ttl_sec, 604800u);
    ASSERT_TRUE(data["auth"].contains("refresh_ttl_sec"));
    EXPECT_EQ(data["auth"]["refresh_ttl_sec"].get<uint32_t>(), cfg.refresh_ttl_sec);
    const auto loaded = load_webui_config(tmp_);
    EXPECT_EQ(loaded.refresh_ttl_sec, cfg.refresh_ttl_sec);
}

// ---- 监听地址回环判定（#201）----
// 只有语义上仅本机可达的地址才算回环；其余（含 0.0.0.0 / :: 通配与非本机地址）一律
// 视为对外暴露 —— 方向刻意保守：宁可多报一条启动告警，不可漏报管理面暴露。
// 注意 `[::1]` / `localhost` 虽是回环语义，drogon 的 addListener 会拒绝它们（启动期 FATAL）；
// 本函数只判语义可达性，不判「该值能否启动」。

TEST(WebuiListenLoopbackTest, LoopbackLiteralsAreRecognized) {
    for (const char* listen :
         {"127.0.0.1", "127.0.0.2", "127.255.255.254", "::1", "0:0:0:0:0:0:0:1", "[::1]",
          "localhost", "LOCALHOST", " localhost "}) {
        EXPECT_TRUE(is_loopback_listen(listen)) << "listen=" << listen;
    }
}

TEST(WebuiListenLoopbackTest, WildcardAndRoutableAddressesAreExposed) {
    for (const char* listen : {"0.0.0.0", "::", "0:0:0:0:0:0:0:0", "[::]", "192.168.1.5",
                               "10.0.0.1", "example.com", ""}) {
        EXPECT_FALSE(is_loopback_listen(listen)) << "listen=" << listen;
    }
}

// 前后缀误判防线：以 127./localhost 开头但并非合法回环字面量的字符串（含带端口的
// 写法）不得被判成回环，否则 0.0.0.0 之外的暴露面会漏报。
TEST(WebuiListenLoopbackTest, PrefixLookalikesAreNotLoopback) {
    for (const char* listen : {"127.0.0.1.evil.example", "127.0.0", "127.0.0.256", "127.0.0.1:8080",
                               "localhost.example", "127.0.0.1x", "::10", "0.0.0.0.0"}) {
        EXPECT_FALSE(is_loopback_listen(listen)) << "listen=" << listen;
    }
}

// ---- 自动生成的默认配置说明暴露面（#201）----
// JSON 无注释语法，注释以 server._comment 承载（加载器忽略未知键）。
TEST_F(WebuiConfigTest, GeneratedConfigDocumentsListenExposure) {
    fs::remove(tmp_);
    generate_default_config(tmp_);
    ASSERT_TRUE(fs::exists(tmp_));

    std::ifstream ifs(tmp_);
    ASSERT_TRUE(static_cast<bool>(ifs));
    nlohmann::json data;
    ifs >> data;
    ASSERT_TRUE(data["server"].contains("_comment"))
        << "generated webui.json must document the listen exposure";
    // 注释不能顶替默认值：默认监听仍是 0.0.0.0:8080
    ASSERT_TRUE(data["server"]["listen"].is_string());
    EXPECT_EQ(data["server"]["listen"].get<std::string>(), "0.0.0.0");
    EXPECT_EQ(data["server"]["port"].get<int>(), 8080);

    // 注释必须同时讲清三件事：无 TLS/明文、本机场景的改法、跨机场景的缓解措施。
    // 断言到具体子串而非仅关键词——只含关键词拼接的空话不能通过。
    const auto comment = data["server"]["_comment"].get<std::string>();
    std::string lower = comment;
    for (char& c : lower) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    EXPECT_NE(lower.find("无 tls"), std::string::npos) << comment;
    EXPECT_NE(lower.find("明文"), std::string::npos) << comment;
    EXPECT_NE(comment.find("127.0.0.1"), std::string::npos) << comment;
    EXPECT_NE(lower.find("内网隔离"), std::string::npos) << comment;
    EXPECT_NE(lower.find("反向代理 tls"), std::string::npos) << comment;
    // drogon 只接受 IP 字面量：注释必须提醒别写主机名，否则用户照抄会启动失败
    EXPECT_NE(lower.find("ip 字面量"), std::string::npos) << comment;
    EXPECT_NE(comment.find("localhost"), std::string::npos) << comment;

    // 注释键不参与加载：默认值照常生效，不因多出未知键而抛
    const auto cfg = load_webui_config(tmp_);
    EXPECT_EQ(cfg.server_listen, "0.0.0.0");
    EXPECT_EQ(cfg.server_port, 8080);
}

TEST_F(WebuiConfigTest, NotifyDedupCooldownDefaultExceedsSustainedNotifyInterval) {
    // #530 M1 / ADR 0061：去重冷却默认值必须大于 td 持久化持续故障通知间隔（5 分钟，
    // ADR 0042 决策 4 / 契约 td-data-sync §4）；相等时每条通知都跨冷却成新条目、count 不折叠。
    const dztrader::webui::WebuiConfig cfg{};
    EXPECT_GT(cfg.notify_dedup_cooldown_sec, 5 * 60);

    // 生成默认配置文件里的值必须与结构体默认值一致，否则升级后行为随「是否生成过配置」漂移
    generate_default_config(tmp_);
    std::ifstream ifs(tmp_);
    ASSERT_TRUE(static_cast<bool>(ifs));
    nlohmann::json data;
    ifs >> data;
    EXPECT_EQ(data["notify"]["dedup_cooldown_sec"].get<int>(), cfg.notify_dedup_cooldown_sec);

    // #539 M1 / ADR 0064：`dedup_window_sec` 已删除（它从未参与折叠判定），默认配置里
    // 不得再生成这个键——否则用户以为它有用、改它却毫无效果。
    EXPECT_FALSE(data["notify"].contains("dedup_window_sec"))
        << "dead config key must not be generated";
}

// ---- strategy_files 段（契约 rest §2.14 / ADR 0099，issue #1315 / #1316）----
// 5 个字段：max_concurrent_transfers（1..64，默认 2）、transfer_timeout_sec（1..3600，默认
// 120）、max_versions_per_file（0..100，默认 5）、version_retention_days（1..3650，默认 30）、
// audit_retention_days（1..3650，默认 90）；非法值回退默认并打 ERROR 日志，不抛异常。

TEST_F(WebuiConfigTest, StrategyFilesDefaultsAndSectionAbsent) {
    const dztrader::webui::StrategyFilesConfig section_defaults{};
    EXPECT_EQ(section_defaults.max_concurrent_transfers, std::size_t{2});
    EXPECT_EQ(section_defaults.transfer_timeout_sec, 120);
    EXPECT_EQ(section_defaults.max_versions_per_file, 5);
    EXPECT_EQ(section_defaults.version_retention_days, 30);
    EXPECT_EQ(section_defaults.audit_retention_days, 90);
    const dztrader::webui::WebuiConfig defaults{};
    EXPECT_EQ(defaults.strategy_files.max_concurrent_transfers, std::size_t{2});
    EXPECT_EQ(defaults.strategy_files.transfer_timeout_sec, 120);
    EXPECT_EQ(defaults.strategy_files.max_versions_per_file, 5);
    EXPECT_EQ(defaults.strategy_files.version_retention_days, 30);
    EXPECT_EQ(defaults.strategy_files.audit_retention_days, 90);

    // 缺省段 → 默认值。
    write(R"({
"server": {"listen": "0.0.0.0", "port": 8080},
"admin": {"username": "admin"}
})");
    const auto cfg = load_webui_config(tmp_);
    EXPECT_EQ(cfg.strategy_files.max_concurrent_transfers, std::size_t{2});
    EXPECT_EQ(cfg.strategy_files.transfer_timeout_sec, 120);
    EXPECT_EQ(cfg.strategy_files.max_versions_per_file, 5);
    EXPECT_EQ(cfg.strategy_files.version_retention_days, 30);
    EXPECT_EQ(cfg.strategy_files.audit_retention_days, 90);
}

TEST_F(WebuiConfigTest, ParsesExplicitStrategyFilesSection) {
    write(R"({
"server": {"listen": "0.0.0.0", "port": 8080},
"strategy_files": {"max_concurrent_transfers": 8, "transfer_timeout_sec": 300,
  "max_versions_per_file": 12, "version_retention_days": 45, "audit_retention_days": 180}
})");
    const auto cfg = load_webui_config(tmp_);
    EXPECT_EQ(cfg.strategy_files.max_concurrent_transfers, std::size_t{8});
    EXPECT_EQ(cfg.strategy_files.transfer_timeout_sec, 300);
    EXPECT_EQ(cfg.strategy_files.max_versions_per_file, 12);
    EXPECT_EQ(cfg.strategy_files.version_retention_days, 45);
    EXPECT_EQ(cfg.strategy_files.audit_retention_days, 180);
}

TEST_F(WebuiConfigTest, AcceptsStrategyFilesBoundaryValues) {
    struct Case {
        int transfers;
        int timeout;
        int versions;
        int version_days;
        int audit_days;
    };
    for (const Case& c : {Case{1, 1, 0, 1, 1}, Case{64, 3600, 100, 3650, 3650}}) {
        write(R"({"strategy_files": {"max_concurrent_transfers": )" + std::to_string(c.transfers) +
              R"(, "transfer_timeout_sec": )" + std::to_string(c.timeout) +
              R"(, "max_versions_per_file": )" + std::to_string(c.versions) +
              R"(, "version_retention_days": )" + std::to_string(c.version_days) +
              R"(, "audit_retention_days": )" + std::to_string(c.audit_days) + "}}");
        SCOPED_TRACE(c.transfers);
        const auto cfg = load_webui_config(tmp_);
        EXPECT_EQ(cfg.strategy_files.max_concurrent_transfers,
                  static_cast<std::size_t>(c.transfers));
        EXPECT_EQ(cfg.strategy_files.transfer_timeout_sec, c.timeout);
        EXPECT_EQ(cfg.strategy_files.max_versions_per_file, c.versions);
        EXPECT_EQ(cfg.strategy_files.version_retention_days, c.version_days);
        EXPECT_EQ(cfg.strategy_files.audit_retention_days, c.audit_days);
    }
}

TEST_F(WebuiConfigTest, PartialStrategyFilesSectionKeepsDefaultsForMissingField) {
    write(R"({"strategy_files": {"max_concurrent_transfers": 5}})");
    auto cfg = load_webui_config(tmp_);
    EXPECT_EQ(cfg.strategy_files.max_concurrent_transfers, std::size_t{5});
    EXPECT_EQ(cfg.strategy_files.transfer_timeout_sec, 120);
    EXPECT_EQ(cfg.strategy_files.max_versions_per_file, 5);
    EXPECT_EQ(cfg.strategy_files.version_retention_days, 30);
    EXPECT_EQ(cfg.strategy_files.audit_retention_days, 90);

    write(
        R"({"strategy_files": {"transfer_timeout_sec": 60, "max_versions_per_file": 0, "version_retention_days": 7, "audit_retention_days": 14}})");
    cfg = load_webui_config(tmp_);
    EXPECT_EQ(cfg.strategy_files.max_concurrent_transfers, std::size_t{2});
    EXPECT_EQ(cfg.strategy_files.transfer_timeout_sec, 60);
    EXPECT_EQ(cfg.strategy_files.max_versions_per_file, 0);
    EXPECT_EQ(cfg.strategy_files.version_retention_days, 7);
    EXPECT_EQ(cfg.strategy_files.audit_retention_days, 14);
}

TEST_F(WebuiConfigTest, InvalidStrategyFilesFieldsFallBackToDefaultsWithoutThrowing) {
    // 越界 / 非整数 / bool / 浮点 / 字符串 / null：回退默认值且不抛异常（不拒绝启动）。
    const std::vector<std::string> invalid_sections = {
        R"({"max_concurrent_transfers": 0, "transfer_timeout_sec": 120})",
        R"({"max_concurrent_transfers": 65, "transfer_timeout_sec": 120})",
        R"({"max_concurrent_transfers": -1, "transfer_timeout_sec": 120})",
        R"({"max_concurrent_transfers": true, "transfer_timeout_sec": 120})",
        R"({"max_concurrent_transfers": 2.5, "transfer_timeout_sec": 120})",
        R"({"max_concurrent_transfers": "2", "transfer_timeout_sec": 120})",
        R"({"max_concurrent_transfers": null, "transfer_timeout_sec": 120})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 0})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 3601})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": -5})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": true})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 1.5})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": "120"})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": null})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 120, "max_versions_per_file": -1})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 120, "max_versions_per_file": 101})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 120, "max_versions_per_file": true})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 120, "max_versions_per_file": 2.5})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 120, "max_versions_per_file": "5"})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 120, "max_versions_per_file": null})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 120, "version_retention_days": 0})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 120, "version_retention_days": 3651})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 120, "version_retention_days": -1})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 120, "version_retention_days": "30"})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 120, "version_retention_days": null})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 120, "audit_retention_days": 0})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 120, "audit_retention_days": 3651})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 120, "audit_retention_days": -3})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 120, "audit_retention_days": true})",
        R"({"max_concurrent_transfers": 2, "transfer_timeout_sec": 120, "audit_retention_days": null})",
    };
    for (const std::string& section : invalid_sections) {
        write(R"({"strategy_files": )" + section + "}");
        SCOPED_TRACE(section);
        dztrader::webui::WebuiConfig cfg;
        EXPECT_NO_THROW(cfg = load_webui_config(tmp_));
        EXPECT_EQ(cfg.strategy_files.max_concurrent_transfers, std::size_t{2});
        EXPECT_EQ(cfg.strategy_files.transfer_timeout_sec, 120);
        EXPECT_EQ(cfg.strategy_files.max_versions_per_file, 5);
        EXPECT_EQ(cfg.strategy_files.version_retention_days, 30);
        EXPECT_EQ(cfg.strategy_files.audit_retention_days, 90);
    }
}

TEST_F(WebuiConfigTest, InvalidStrategyFilesFieldFallsBackIndependently) {
    // 单字段非法只回退该字段，同段其它合法字段保留。
    write(
        R"({"strategy_files": {"max_concurrent_transfers": 0, "transfer_timeout_sec": 300, "max_versions_per_file": 9, "version_retention_days": 10, "audit_retention_days": 20}})");
    auto cfg = load_webui_config(tmp_);
    EXPECT_EQ(cfg.strategy_files.max_concurrent_transfers, std::size_t{2});
    EXPECT_EQ(cfg.strategy_files.transfer_timeout_sec, 300);
    EXPECT_EQ(cfg.strategy_files.max_versions_per_file, 9);
    EXPECT_EQ(cfg.strategy_files.version_retention_days, 10);
    EXPECT_EQ(cfg.strategy_files.audit_retention_days, 20);

    write(
        R"({"strategy_files": {"max_concurrent_transfers": 8, "transfer_timeout_sec": 0, "max_versions_per_file": 9, "version_retention_days": 10, "audit_retention_days": 20}})");
    cfg = load_webui_config(tmp_);
    EXPECT_EQ(cfg.strategy_files.max_concurrent_transfers, std::size_t{8});
    EXPECT_EQ(cfg.strategy_files.transfer_timeout_sec, 120);
    EXPECT_EQ(cfg.strategy_files.max_versions_per_file, 9);
    EXPECT_EQ(cfg.strategy_files.version_retention_days, 10);
    EXPECT_EQ(cfg.strategy_files.audit_retention_days, 20);

    write(
        R"({"strategy_files": {"max_concurrent_transfers": 8, "transfer_timeout_sec": 300, "max_versions_per_file": 101, "version_retention_days": 10, "audit_retention_days": 20}})");
    cfg = load_webui_config(tmp_);
    EXPECT_EQ(cfg.strategy_files.max_versions_per_file, 5);
    EXPECT_EQ(cfg.strategy_files.version_retention_days, 10);
    EXPECT_EQ(cfg.strategy_files.audit_retention_days, 20);

    write(
        R"({"strategy_files": {"max_concurrent_transfers": 8, "transfer_timeout_sec": 300, "max_versions_per_file": 9, "version_retention_days": 0, "audit_retention_days": 20}})");
    cfg = load_webui_config(tmp_);
    EXPECT_EQ(cfg.strategy_files.version_retention_days, 30);
    EXPECT_EQ(cfg.strategy_files.audit_retention_days, 20);

    write(
        R"({"strategy_files": {"max_concurrent_transfers": 8, "transfer_timeout_sec": 300, "max_versions_per_file": 9, "version_retention_days": 10, "audit_retention_days": 0}})");
    cfg = load_webui_config(tmp_);
    EXPECT_EQ(cfg.strategy_files.version_retention_days, 10);
    EXPECT_EQ(cfg.strategy_files.audit_retention_days, 90);
}

TEST_F(WebuiConfigTest, NonObjectStrategyFilesSectionFallsBackToDefaults) {
    for (const char* section : {"[1, 2, 3]", "\"oops\"", "123", "null"}) {
        write(std::string(R"({"strategy_files": )") + section + "}");
        SCOPED_TRACE(section);
        dztrader::webui::WebuiConfig cfg;
        EXPECT_NO_THROW(cfg = load_webui_config(tmp_));
        EXPECT_EQ(cfg.strategy_files.max_concurrent_transfers, std::size_t{2});
        EXPECT_EQ(cfg.strategy_files.transfer_timeout_sec, 120);
        EXPECT_EQ(cfg.strategy_files.max_versions_per_file, 5);
        EXPECT_EQ(cfg.strategy_files.version_retention_days, 30);
        EXPECT_EQ(cfg.strategy_files.audit_retention_days, 90);
    }
}

TEST_F(WebuiConfigTest, GeneratedConfigIncludesStrategyFilesDefaults) {
    fs::remove(tmp_);
    generate_default_config(tmp_);
    std::ifstream ifs(tmp_);
    ASSERT_TRUE(static_cast<bool>(ifs));
    nlohmann::json data;
    ifs >> data;
    ASSERT_TRUE(data.contains("strategy_files"));
    ASSERT_TRUE(data["strategy_files"].is_object());
    EXPECT_EQ(data["strategy_files"].size(), 5u);  // #1316 起生成 5 字段
    EXPECT_EQ(data["strategy_files"]["max_concurrent_transfers"].get<int>(), 2);
    EXPECT_EQ(data["strategy_files"]["transfer_timeout_sec"].get<int>(), 120);
    EXPECT_EQ(data["strategy_files"]["max_versions_per_file"].get<int>(), 5);
    EXPECT_EQ(data["strategy_files"]["version_retention_days"].get<int>(), 30);
    EXPECT_EQ(data["strategy_files"]["audit_retention_days"].get<int>(), 90);

    const auto loaded = load_webui_config(tmp_);
    EXPECT_EQ(loaded.strategy_files.max_concurrent_transfers, std::size_t{2});
    EXPECT_EQ(loaded.strategy_files.transfer_timeout_sec, 120);
    EXPECT_EQ(loaded.strategy_files.max_versions_per_file, 5);
    EXPECT_EQ(loaded.strategy_files.version_retention_days, 30);
    EXPECT_EQ(loaded.strategy_files.audit_retention_days, 90);
}
