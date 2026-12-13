/**
 * @file data_provider_config_test.cpp
 * @brief 数据提供商凭据配置单测（#819 / #822 共用模块）
 *
 * 全部用例走进程唯一临时目录（`dztrader::test::unique_temp_dir`），不触碰真实 home /
 * DZTRADER_HOME——本模块刻意不依赖 paths::，配置文件目录由调用方传入。
 */
#include "test_temp_dir.h"

#include <dztrader/platform/data_provider_config.h>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

namespace {

using dztrader::platform::data_provider_config_path;
using dztrader::platform::data_provider_config_problem;
using dztrader::platform::data_provider_config_safe_json;
using dztrader::platform::data_provider_config_save_problem;
using dztrader::platform::DataProviderConfig;
using dztrader::platform::default_data_provider_config;
using dztrader::platform::kDataProviderConfigFileName;
using dztrader::platform::kDataProviderIdGm;
using dztrader::platform::kDataProviderTokenMask;
using dztrader::platform::load_or_create_data_provider_config;
using dztrader::platform::redact_data_provider_token;
using dztrader::platform::save_data_provider_config;

/// 读文件全文（断言落盘内容用；不经被测模块，避免用实现验证实现）
std::string read_file_text(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return std::string{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

/// 写文件全文（构造非法配置现场用）
void write_file_text(const std::filesystem::path& path, std::string_view text) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(text.data(), static_cast<std::streamsize>(text.size()));
}

class DataProviderConfigTest : public ::testing::Test {
protected:
    std::filesystem::path configs_dir_;

    void SetUp() override {
        configs_dir_ = dztrader::test::unique_temp_dir("dz_test_data_provider_config");
        std::filesystem::remove_all(configs_dir_);
        std::filesystem::create_directories(configs_dir_);
    }

    void TearDown() override {
        std::error_code error;
        std::filesystem::remove_all(configs_dir_, error);
    }

    /// 被测模块约定的配置文件完整路径
    std::filesystem::path config_path() const { return data_provider_config_path(configs_dir_); }
};

// ===== 缺失自愈 =====

TEST_F(DataProviderConfigTest, MissingFileCreatesDefaultFile) {
    const std::filesystem::path path = config_path();
    ASSERT_FALSE(std::filesystem::exists(path));

    const DataProviderConfig created = load_or_create_data_provider_config(path);

    // 路径拼装 = <configs_dir>/<常量文件名>；文件名由常量钉住
    EXPECT_EQ(path.filename().string(), std::string(kDataProviderConfigFileName));
    EXPECT_EQ(path.parent_path(), configs_dir_);
    // 缺失自愈：默认配置已原子落盘
    ASSERT_TRUE(std::filesystem::exists(path));
    const nlohmann::json document = nlohmann::json::parse(read_file_text(path));
    ASSERT_EQ(document.size(), 4u);  // 字段固定：provider / enabled / endpoint / token
    ASSERT_TRUE(document.contains("provider"));
    ASSERT_TRUE(document.contains("enabled"));
    ASSERT_TRUE(document.contains("endpoint"));
    ASSERT_TRUE(document.contains("token"));
    EXPECT_EQ(document.at("provider").get<std::string>(), std::string(kDataProviderIdGm));
    EXPECT_TRUE(document.at("enabled").get<bool>());
    EXPECT_EQ(document.at("endpoint").get<std::string>(), "");
    EXPECT_EQ(document.at("token").get<std::string>(), "");

    // 返回值与落盘内容一致，且可重新加载
    const DataProviderConfig reloaded = load_or_create_data_provider_config(path);
    EXPECT_EQ(reloaded.provider, std::string(kDataProviderIdGm));
    EXPECT_TRUE(reloaded.enabled);
    EXPECT_TRUE(reloaded.endpoint.empty());
    EXPECT_TRUE(reloaded.token.empty());

    // default_data_provider_config() 与「缺失时落盘的值」同一口径
    const DataProviderConfig defaults = default_data_provider_config();
    EXPECT_EQ(defaults.provider, reloaded.provider);
    EXPECT_EQ(defaults.enabled, reloaded.enabled);
    EXPECT_EQ(defaults.endpoint, reloaded.endpoint);
    EXPECT_EQ(defaults.token, reloaded.token);
    EXPECT_EQ(created.provider, reloaded.provider);
    EXPECT_EQ(created.enabled, reloaded.enabled);
}

TEST_F(DataProviderConfigTest, SaveCreatesParentDirectories) {
    const std::filesystem::path nested_configs_dir = configs_dir_ / "nested" / "configs";
    const std::filesystem::path path = data_provider_config_path(nested_configs_dir);
    ASSERT_FALSE(std::filesystem::exists(nested_configs_dir));

    DataProviderConfig config = default_data_provider_config();
    config.endpoint = "localhost:8080";
    config.token = "token-value";
    save_data_provider_config(path, config);

    ASSERT_TRUE(std::filesystem::exists(path));
    const DataProviderConfig reloaded = load_or_create_data_provider_config(path);
    EXPECT_EQ(reloaded.endpoint, "localhost:8080");
    EXPECT_EQ(reloaded.token, "token-value");
}

TEST_F(DataProviderConfigTest, LoadOrCreateCreatesMissingParentDirectories) {
    // 契约：文件缺失时「自动建父目录 + 落盘默认值」。用两层不存在的目录验证
    const std::filesystem::path nested_configs_dir = configs_dir_ / "fresh" / "configs";
    const std::filesystem::path path = data_provider_config_path(nested_configs_dir);
    ASSERT_FALSE(std::filesystem::exists(nested_configs_dir));

    const DataProviderConfig config = load_or_create_data_provider_config(path);

    EXPECT_EQ(config.provider, std::string(kDataProviderIdGm));
    EXPECT_TRUE(config.enabled);
    EXPECT_TRUE(config.token.empty());
    ASSERT_TRUE(std::filesystem::exists(path));
}

// ===== 往返 / 落盘形态 =====

TEST_F(DataProviderConfigTest, SaveLoadRoundTrip) {
    DataProviderConfig original;
    original.provider = std::string(kDataProviderIdGm);
    original.enabled = false;
    original.endpoint = "10.0.0.5:7001";
    // 中文 + JSON 元字符（引号 / 反斜杠 / 制表符）：验证转义往返不丢字节
    original.token = "令牌-9f8e7d\"引号\"\\反斜杠\t制表";
    save_data_provider_config(config_path(), original);

    const DataProviderConfig reloaded = load_or_create_data_provider_config(config_path());
    EXPECT_EQ(reloaded.provider, original.provider);
    EXPECT_EQ(reloaded.enabled, original.enabled);
    EXPECT_EQ(reloaded.endpoint, original.endpoint);
    EXPECT_EQ(reloaded.token, original.token);
}

TEST_F(DataProviderConfigTest, TokenStoredAsPlaintextJson) {
    DataProviderConfig config = default_data_provider_config();
    config.token = "令牌-abc-123";  // 不含 JSON 元字符，落盘后应原样可见
    save_data_provider_config(config_path(), config);

    const std::string text = read_file_text(config_path());
    // 明文存储是设计（系统要拿 token 连提供商，不存在可逆加密的干净解法）
    EXPECT_NE(text.find(config.token), std::string::npos);
    // 且文件是标准 JSON（不是私有编码），字段可被任意 JSON 工具读取
    const nlohmann::json document = nlohmann::json::parse(text);
    EXPECT_EQ(document.at("token").get<std::string>(), config.token);
}

// ===== 非法即失败 =====

TEST_F(DataProviderConfigTest, MalformedJsonThrowsAndKeepsFile) {
    const std::filesystem::path path = config_path();
    // token 行是未闭合字符串：nlohmann 的解析错误原文会带 `last read` 片段，那段片段取自
    // 文件内容、可能含 token 前缀，故异常文本里不应出现它
    const std::string broken = R"({"provider": "gm", "token": "secret-unterminated)";
    write_file_text(path, broken);

    std::string message;
    try {
        (void)load_or_create_data_provider_config(path);
        FAIL() << "malformed config must throw";
    } catch (const std::runtime_error& error) {
        message = error.what();
    }
    EXPECT_NE(message.find("data provider config invalid"), std::string::npos) << message;
    EXPECT_NE(message.find("reason=json_parse_failed"), std::string::npos) << message;
    EXPECT_EQ(message.find("secret-unterminated"), std::string::npos) << message;
    // 非法配置不得被默认值覆盖（凭据清空比报错危险），文件保持原样等人工修正
    EXPECT_EQ(read_file_text(path), broken);
}

TEST_F(DataProviderConfigTest, FieldTypeMismatchThrows) {
    const std::filesystem::path path = config_path();

    // token 必须是字符串：数字不是合法令牌形态，且异常里不得带回原值
    write_file_text(path, R"({"provider": "gm", "enabled": true, )"
                          R"("endpoint": "localhost:8080", "token": 123456789})");
    std::string message;
    try {
        (void)load_or_create_data_provider_config(path);
        FAIL() << "token type mismatch must throw";
    } catch (const std::runtime_error& error) {
        message = error.what();
    }
    EXPECT_NE(message.find("data provider config invalid"), std::string::npos) << message;
    EXPECT_NE(message.find("type_error"), std::string::npos) << message;
    EXPECT_EQ(message.find("123456789"), std::string::npos) << message;

    // enabled 必须是布尔
    write_file_text(path, R"({"provider": "gm", "enabled": "yes", )"
                          R"("endpoint": "localhost:8080", "token": "t"})");
    EXPECT_THROW((void)load_or_create_data_provider_config(path), std::runtime_error);
}

TEST_F(DataProviderConfigTest, MissingFieldsFallBackToDefaults) {
    const std::filesystem::path path = config_path();
    const std::string content = R"({"provider": "gm", "token": "abc", "unknown_field": 42})";
    write_file_text(path, content);

    const DataProviderConfig config = load_or_create_data_provider_config(path);
    EXPECT_EQ(config.provider, std::string(kDataProviderIdGm));
    EXPECT_TRUE(config.enabled);     // 缺失 enabled → 默认 true
    EXPECT_EQ(config.endpoint, "");  // 缺失 endpoint → 默认空串
    EXPECT_EQ(config.token, "abc");  // 已有字段原样保留
    // 未知字段忽略；读取无副作用（不重写文件，缺失字段由调用方下次保存时补齐）
    EXPECT_EQ(read_file_text(path), content);
}

// ===== 可用性校验 =====

TEST_F(DataProviderConfigTest, ProblemNullWhenUsable) {
    DataProviderConfig config = default_data_provider_config();
    config.enabled = true;
    config.endpoint = "192.168.0.20:7001";
    config.token = "token-value";
    EXPECT_EQ(data_provider_config_problem(config), nullptr);
}

TEST_F(DataProviderConfigTest, ProblemProviderUnknown) {
    DataProviderConfig config = default_data_provider_config();
    config.provider = "ctp";
    config.endpoint = "192.168.0.20:7001";
    config.token = "token-value";
    EXPECT_STREQ(data_provider_config_problem(config), "provider_unknown");
}

TEST_F(DataProviderConfigTest, ProblemProviderDisabled) {
    DataProviderConfig config = default_data_provider_config();
    config.enabled = false;
    config.endpoint = "192.168.0.20:7001";
    config.token = "token-value";
    EXPECT_STREQ(data_provider_config_problem(config), "provider_disabled");
}

TEST_F(DataProviderConfigTest, ProblemTokenEmpty) {
    DataProviderConfig config = default_data_provider_config();
    config.endpoint = "192.168.0.20:7001";
    ASSERT_TRUE(config.token.empty());
    EXPECT_STREQ(data_provider_config_problem(config), "token_empty");
}

TEST_F(DataProviderConfigTest, ProblemEndpointInvalid) {
    DataProviderConfig config = default_data_provider_config();
    config.token = "token-value";
    config.endpoint = "192.168.0.20";  // 无端口
    EXPECT_STREQ(data_provider_config_problem(config), "endpoint_invalid");
}

TEST_F(DataProviderConfigTest, ProblemCodePriorityOrder) {
    // 契约顺序：provider_unknown → provider_disabled → token_empty → endpoint_invalid
    DataProviderConfig config;
    config.provider = "ctp";
    config.enabled = false;
    config.token.clear();
    config.endpoint = "bad";
    EXPECT_STREQ(data_provider_config_problem(config), "provider_unknown");

    config.provider = std::string(kDataProviderIdGm);
    EXPECT_STREQ(data_provider_config_problem(config), "provider_disabled");

    config.enabled = true;
    EXPECT_STREQ(data_provider_config_problem(config), "token_empty");

    config.token = "token-value";
    EXPECT_STREQ(data_provider_config_problem(config), "endpoint_invalid");

    config.endpoint = "localhost:8080";
    EXPECT_EQ(data_provider_config_problem(config), nullptr);
}

// ===== 保存校验（写端点口径：不判 enabled） =====

TEST_F(DataProviderConfigTest, SaveProblemAllowsDisabledProvider) {
    // 停用是合法配置：保存校验不得因 enabled=false 拒绝（取数端才拒绝）
    DataProviderConfig config = default_data_provider_config();
    config.enabled = false;
    config.endpoint = "192.168.0.20:7001";
    config.token = "token-value";
    EXPECT_EQ(data_provider_config_save_problem(config), nullptr);
}

TEST_F(DataProviderConfigTest, SaveProblemFieldCodes) {
    DataProviderConfig config = default_data_provider_config();
    config.enabled = false;  // 不参与判定
    config.provider = "ctp";
    config.token = "token-value";
    config.endpoint = "192.168.0.20:7001";
    EXPECT_STREQ(data_provider_config_save_problem(config), "provider_unknown");

    config.provider = std::string(kDataProviderIdGm);
    config.token.clear();
    EXPECT_STREQ(data_provider_config_save_problem(config), "token_empty");

    config.token = "token-value";
    config.endpoint = "192.168.0.20";  // 无端口
    EXPECT_STREQ(data_provider_config_save_problem(config), "endpoint_invalid");

    config.endpoint = "localhost:8080";
    EXPECT_EQ(data_provider_config_save_problem(config), nullptr);
}

TEST_F(DataProviderConfigTest, EndpointRuleTable) {
    DataProviderConfig config = default_data_provider_config();
    config.token = "token-value";

    const std::string_view valid_endpoints[] = {
        "192.168.0.20:7001",
        "localhost:8080",
        "127.0.0.1:1",      // 端口下界
        "127.0.0.1:65535",  // 端口上界
    };
    for (const std::string_view endpoint : valid_endpoints) {
        config.endpoint = std::string(endpoint);
        EXPECT_EQ(data_provider_config_problem(config), nullptr) << "endpoint=" << endpoint;
    }

    const std::string_view invalid_endpoints[] = {
        "",              // 空串
        "192.168.0.20",  // 无端口
        "host:0",        // 端口下界外
        "host:65536",    // 端口上界外
        "host:abc",      // 端口非数字
        "host:-1",       // 端口带符号
        "host:12a",      // 端口数字后混字符
        ":7001",         // host 为空
        "host :7001",    // host 含空白
        "host: 7001",    // 端口段含空白
        "a:b:c",         // 多个 ':'
    };
    for (const std::string_view endpoint : invalid_endpoints) {
        config.endpoint = std::string(endpoint);
        EXPECT_STREQ(data_provider_config_problem(config), "endpoint_invalid")
            << "endpoint=" << endpoint;
    }
}

// ===== 脱敏投影 / 文本脱敏 =====

TEST_F(DataProviderConfigTest, SafeJsonMasksTokenAndProjectsContractFields) {
    DataProviderConfig config;
    config.provider = std::string(kDataProviderIdGm);
    config.enabled = false;
    config.endpoint = "192.168.0.20:7001";
    config.token = "secret-token-value";

    // 契约 rest §2.12.1：config 投影只有 token + endpoint（provider 是外层键、
    // enabled 不在 REST 投影内）
    const nlohmann::json safe = data_provider_config_safe_json(config);
    ASSERT_EQ(safe.size(), 2u);
    EXPECT_EQ(safe.at("token").get<std::string>(), std::string(kDataProviderTokenMask));
    EXPECT_EQ(safe.at("endpoint").get<std::string>(), "192.168.0.20:7001");
    EXPECT_FALSE(safe.contains("provider"));
    EXPECT_FALSE(safe.contains("enabled"));
    // 整个投影（含嵌套 / 转义形态）不得出现明文 token
    EXPECT_EQ(safe.dump().find(config.token), std::string::npos);
}

TEST_F(DataProviderConfigTest, RedactReplacesEveryOccurrence) {
    DataProviderConfig config;
    config.token = "s3cr3t";
    // 末尾带后缀：覆盖「最后一个命中在串尾」之外的收尾 append 路径（否则删掉它仍绿）
    const std::string text = "connect failed token=s3cr3t endpoint=10.0.0.5:7001 retry s3cr3t.";
    EXPECT_EQ(redact_data_provider_token(text, config),
              "connect failed token=<TOKEN> endpoint=10.0.0.5:7001 retry <TOKEN>.");
}

TEST_F(DataProviderConfigTest, RedactKeepsTextWhenTokenEmpty) {
    DataProviderConfig config;
    ASSERT_TRUE(config.token.empty());
    const std::string text = "no token value here";
    EXPECT_EQ(redact_data_provider_token(text, config), text);
}

}  // namespace
