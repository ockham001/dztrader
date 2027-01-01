#include "td/td_config.h"
#include "test_temp_dir.h"
#include "tests/td_config_fixture.h"
#include "unreadable_file_guard.h"

#include <gtest/gtest.h>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace dztrader::ctp {
namespace {

class TdConfigTest : public ::testing::Test {
protected:
    void SetUp() override {
        tmp_dir_ = dztrader::test::unique_temp_dir("dz_td_config_test");
        std::filesystem::create_directories(tmp_dir_);
    }
    void TearDown() override { std::filesystem::remove_all(tmp_dir_); }

    void write_json(const std::string& content) {
        path_ = tmp_dir_ / "dztd_ctp.json";
        std::ofstream ofs(path_);
        ofs << "{\"td\": " << content << "}";
    }

    /// 用夹具 seed 写 `dztd_ctp.json`：文件形态与真实配置同源（见 tests/td_config_fixture.h），
    /// 不在用例里手写 TdConfig 的形状。
    void write_config(const dztrader::test::TdConfigSeed& seed) {
        path_ = tmp_dir_ / "dztd_ctp.json";
        std::ofstream ofs(path_);
        ofs << dztrader::test::make_td_config_json(seed).dump();
    }

    std::filesystem::path tmp_dir_;
    std::filesystem::path path_;
};

/// 构造一个基础字段合法的账户（用例只改关心的字段，避免每例重复填 broker_id）。
AccountConfig make_valid_account(const std::string& account_id,
                                 const std::string& account_name = "") {
    AccountConfig acct;
    acct.account_id = account_id;
    acct.account_name = account_name;
    acct.ext.broker_id = "9999";
    return acct;
}

// --- JSON 加载（契约 td-config §2.4 通用层 + ext 分层）---

TEST_F(TdConfigTest, LoadFullConfig) {
    dztrader::test::TdConfigSeed seed;
    seed.qry_min_interval_ms = 900;  // 非默认值，确保字段确实被解析
    seed.account_name = "主账户";
    seed.frontend_address = "tcp://180.168.146.187:10130";
    seed.frontend_label = "SimNow 7x24";
    write_config(seed);

    auto cfg = TdConfig::load(path_, "td");
    EXPECT_EQ(cfg.qry_min_interval_ms, 900);
    // 进程级 ext 默认不含任何规则（`rules` 键缺省 = 全局层未配置）——#584 删除
    // `enable_lock_mode` 后，进程级 ext 唯一形态就是全局层规则。
    EXPECT_TRUE(cfg.ext.rules.empty());
    ASSERT_EQ(cfg.accounts.size(), 1u);
    EXPECT_EQ(cfg.accounts[0].account_id, "account_001");
    EXPECT_EQ(cfg.accounts[0].account_name, "主账户");
    EXPECT_EQ(cfg.accounts[0].ext.broker_id, "9999");
    EXPECT_EQ(cfg.accounts[0].ext.password, "123456");
    ASSERT_EQ(cfg.accounts[0].ext.frontends.size(), 1u);
    EXPECT_EQ(cfg.accounts[0].ext.frontends[0].address, "tcp://180.168.146.187:10130");
    EXPECT_FALSE(cfg.accounts[0].risk_control_enabled);
}

TEST_F(TdConfigTest, LoadDefaultsOmittedFields) {
    write_json(R"json({"accounts": []})json");
    auto cfg = TdConfig::load(path_, "td");
    EXPECT_EQ(cfg.qry_min_interval_ms, 1100);
    EXPECT_TRUE(cfg.ext.rules.empty());
    EXPECT_TRUE(cfg.accounts.empty());
}

TEST_F(TdConfigTest, LoadIgnoresRemovedLegacyQryIntervalFields) {
    // ADR 0055 / 契约 td-config §2.4：qry_account_interval_s / qry_flush_interval_ms 已删除。
    // 旧配置文件里的这两个字段按总则 §8「未知字段忽略」继续可加载，缺失的新字段取默认值。
    write_json(R"json({"qry_account_interval_s": 5, "qry_flush_interval_ms": 1500,
                        "accounts": []})json");
    auto cfg = TdConfig::load(path_, "td");
    EXPECT_EQ(cfg.qry_min_interval_ms, 1100);
    EXPECT_TRUE(cfg.accounts.empty());
}

TEST_F(TdConfigTest, LoadIgnoresRemovedLegacyAccountCurrency) {
    // ADR 0065 / 契约 td-config §2.2：账户通用层的 currency_id 已删除（平台不持有账户币种，
    // 资金回报的 CurrencyID 当前也未映射）。旧配置文件里的该键按《帧契约：通用规则》§8
    // 「未知字段忽略」继续可加载——不抛、不致命退出，
    // 其余通用层字段照常解析，validate() 通过。这是本票「无需迁移」承诺的回归锁。
    write_json(R"json({"accounts": [{
        "account_id": "account_001",
        "account_name": "主账户",
        "enabled": false,
        "risk_control_enabled": true,
        "currency_id": "USD",
        "ext": {"broker_id": "9999", "password": "123456"}
    }]})json");
    TdConfig cfg;
    ASSERT_NO_THROW(cfg = TdConfig::load(path_, "td"));
    ASSERT_EQ(cfg.accounts.size(), 1u);
    EXPECT_EQ(cfg.accounts[0].account_id, "account_001");
    EXPECT_EQ(cfg.accounts[0].account_name, "主账户");
    EXPECT_FALSE(cfg.accounts[0].enabled);
    EXPECT_TRUE(cfg.accounts[0].risk_control_enabled);
    EXPECT_EQ(cfg.accounts[0].ext.broker_id, "9999");
    EXPECT_EQ(validate(cfg), std::nullopt);
    // 上报 payload 里不再有该键（旧键既不解释、也不回显）
    EXPECT_FALSE(cfg.to_safe_json()["accounts"][0].contains("currency_id"));
}

TEST_F(TdConfigTest, LoadIgnoresRemovedLockModeKey) {
    // ADR 0068 决策 10 / #584：进程级 `ext.enable_lock_mode` 已删除（Lock 语义由 AUTO 顺序表
    // 尾部的 Open 唯一表达）。旧配置文件里的该键按总则 §8「未知字段忽略」继续可加载——
    // 不抛、不致命退出，同 section 里的全局层规则照常解析。这是「无需迁移」承诺的回归锁。
    write_json(R"json({"accounts": [{"account_id": "account_001",
                                     "ext": {"broker_id": "9999", "password": "123456"}}],
                        "ext": {"enable_lock_mode": false,
                                "rules": {"max_order_volume": 12}}})json");
    TdConfig cfg;
    ASSERT_NO_THROW(cfg = TdConfig::load(path_, "td"));
    ASSERT_TRUE(cfg.ext.rules.max_order_volume.has_value());
    EXPECT_EQ(*cfg.ext.rules.max_order_volume, 12);
    EXPECT_EQ(validate(cfg), std::nullopt);
    // 上报 payload 里不再有该键（旧键既不解释、也不回显）
    EXPECT_FALSE(cfg.to_safe_json()["ext"].contains("enable_lock_mode"));
    // 下一次 save() 落盘时该键消失（load → save 是配置 op 的通用落盘路径）。
    path_ = tmp_dir_ / "roundtrip.json";
    cfg.save(path_, "td");
    auto reloaded = TdConfig::load(path_, "td");
    EXPECT_FALSE(reloaded.to_safe_json()["ext"].contains("enable_lock_mode"));
}

TEST_F(TdConfigTest, LoadFileNotExistsReturnsDefaults) {
    const auto missing = tmp_dir_ / "nonexistent.json";
    auto cfg = TdConfig::load(missing, "td");
    EXPECT_TRUE(cfg.accounts.empty());
    EXPECT_EQ(cfg.qry_min_interval_ms, 1100);
    EXPECT_TRUE(cfg.ext.rules.empty());
}

/// 契约 td-config §6「文件缺失」路径：自愈写回，使下次启动拿到可编辑的文件。
TEST_F(TdConfigTest, LoadFileNotExistsRepairsFile) {
    const auto missing = tmp_dir_ / "nonexistent.json";
    ASSERT_FALSE(std::filesystem::exists(missing));
    (void)TdConfig::load(missing, "td");
    ASSERT_TRUE(std::filesystem::exists(missing));

    std::ifstream ifs(missing);
    nlohmann::json j;
    ifs >> j;
    ASSERT_TRUE(j.contains("td"));
    EXPECT_TRUE(j["td"].contains("ext"));
    EXPECT_TRUE(j["td"]["accounts"].is_array());
}

TEST_F(TdConfigTest, LoadMalformedJsonThrowsWithPath) {
    path_ = tmp_dir_ / "dztd_ctp.json";
    std::ofstream ofs(path_);
    ofs << R"json({"td": {"qry_min_interval_ms": )json";  // 截断的非法 JSON
    ofs.close();

    try {
        auto cfg = TdConfig::load(path_, "td");
        (void)cfg;
        FAIL() << "expected std::runtime_error for malformed json";
    } catch (const std::runtime_error& e) {
        const std::string msg = e.what();
        EXPECT_NE(msg.find("parse failed"), std::string::npos) << msg;
        EXPECT_NE(msg.find(path_.string()), std::string::npos) << msg;
    }
}

TEST_F(TdConfigTest, LoadSectionMissingReturnsDefaults) {
    path_ = tmp_dir_ / "dztd_ctp.json";
    std::ofstream ofs(path_);
    ofs << R"json({"log": {"level": "info"}})json";
    ofs.close();  // 显式关闭, 确保数据落盘后再 load
    auto cfg = TdConfig::load(path_, "td");
    EXPECT_TRUE(cfg.accounts.empty());
    EXPECT_EQ(cfg.qry_min_interval_ms, 1100);
    EXPECT_TRUE(cfg.ext.rules.empty());
}

/// 契约 td-config §6「section 缺失」也走自愈：补出 td section，且保留同文件其他 section。
TEST_F(TdConfigTest, LoadSectionMissingRepairsFilePreservingOtherSections) {
    path_ = tmp_dir_ / "dztd_ctp.json";
    {
        std::ofstream ofs(path_);
        ofs << R"json({"log": {"level": "info"}})json";
    }
    (void)TdConfig::load(path_, "td");

    std::ifstream ifs(path_);
    nlohmann::json j;
    ifs >> j;
    EXPECT_TRUE(j.contains("td"));
    ASSERT_TRUE(j.contains("log"));
    EXPECT_EQ(j["log"]["level"], "info");
}

/// 契约 td-config §6 + 总则 §8：旧扁平格式（连接参数直接在账户对象上）不再兼容。
/// 未知字段按总则 §8 忽略，因此解码**不报错**——但账户的 `ext` 为空，`validate()` 以
/// `broker_id empty` 拒绝，`td_main` 据此致命退出（旧文件按 §6「校验失败」处理）。
TEST_F(TdConfigTest, LoadLegacyFlatAccountFormatIsRejectedByValidate) {
    write_json(R"json({
  "qry_min_interval_ms": 1100,
  "accounts": [
    {
      "account_id": "account_001",
      "broker": {"name": "simnow", "broker_id": "9999", "password": "123456"}
    }
  ]
})json");

    auto cfg = TdConfig::load(path_, "td");  // 解码宽容：未知字段 broker 被忽略（总则 §8）
    ASSERT_EQ(cfg.accounts.size(), 1u);
    EXPECT_EQ(cfg.accounts[0].account_id, "account_001");
    EXPECT_TRUE(cfg.accounts[0].ext.broker_id.empty());  // 连接参数丢失

    // 关键断言：旧格式的文件不会被静默接受——校验失败，启动方走致命退出（契约 §6）
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("broker_id empty"), std::string::npos) << *err;
}

/// 契约 td-config §6 / ADR 0056：「含已删除的 `ext.user_id`」属内容非法，必须致命退出。
/// 未知字段本会按总则 §8 静默忽略，但那样旧账户会以自造 id 启动、登录必失败——所以
/// load 阶段显式检测该字段（删掉 td section 自愈重生成后重新添加账户即可恢复）。
TEST_F(TdConfigTest, LoadLegacyExtUserIdIsFatal) {
    write_json(R"json({
  "qry_min_interval_ms": 1100,
  "accounts": [
    {
      "account_id": "account_001",
      "ext": {
        "broker_id": "9999",
        "user_id": "00001",
        "password": "123456"
      }
    }
  ]
})json");

    try {
        auto cfg = TdConfig::load(path_, "td");
        (void)cfg;
        FAIL() << "expected std::runtime_error for removed ext.user_id";
    } catch (const std::runtime_error& e) {
        const std::string msg = e.what();
        EXPECT_NE(msg.find("ext.user_id"), std::string::npos) << msg;
        EXPECT_NE(msg.find(path_.string()), std::string::npos) << msg;
    }

    // 非法内容不写回文件（用户仍能按契约 §6 自行删 section 修复）
    std::ifstream ifs(path_);
    nlohmann::json j;
    ifs >> j;
    ASSERT_TRUE(j.contains("td"));
    EXPECT_TRUE(j["td"]["accounts"][0]["ext"].contains("user_id"));
}

/// 契约 td-config §6：**内容非法致命**——类型不符（不是 JSON 语法错）必须抛异常，
/// 而不是静默回落默认值把账户配置清空。
TEST_F(TdConfigTest, LoadTypeMismatchIsFatal) {
    write_json(R"json({"accounts": "not-an-array"})json");
    try {
        auto cfg = TdConfig::load(path_, "td");
        (void)cfg;
        FAIL() << "expected std::runtime_error for type mismatch";
    } catch (const std::runtime_error& e) {
        const std::string msg = e.what();
        EXPECT_NE(msg.find("invalid"), std::string::npos) << msg;
        EXPECT_NE(msg.find(path_.string()), std::string::npos) << msg;
    }
}

/// 非法内容不写回文件（避免把坏文件覆盖成默认值，用户失去修复依据）。
TEST_F(TdConfigTest, LoadInvalidContentDoesNotOverwriteFile) {
    write_json(R"json({"qry_min_interval_ms": "not-a-number"})json");
    std::string before;
    {
        std::ifstream ifs(path_);
        before.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    }
    EXPECT_THROW((void)TdConfig::load(path_, "td"), std::runtime_error);
    std::string after;
    {
        std::ifstream ifs(path_);
        after.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    }
    EXPECT_EQ(before, after);
}

/// 契约 td-config §6（#900）：文件存在但无法打开/读取按其「内容非法/不可用」致命抛错，
/// **不得**走「缺失」自愈路径（不调用 repair_file、不写回），避免把运维配置覆盖成默认值。
TEST_F(TdConfigTest, LoadUnreadableFileThrowsAndDoesNotOverwriteFile) {
    path_ = tmp_dir_ / "dztd_ctp.json";
    {
        std::ofstream ofs(path_);
        ofs << R"json({
            "log": {"level": "info"},
            "td": {"qry_min_interval_ms": 900, "accounts": []}
        })json";
    }
    std::string before;
    {
        std::ifstream ifs(path_);
        before.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    }

    bool keeps_original = false;
    bool threw = false;
    std::string message;
    {
        dztrader::test::UnreadableFileGuard guard(path_);
        ASSERT_TRUE(guard.active());
        keeps_original = guard.keeps_original_file();
        try {
            auto cfg = TdConfig::load(path_, "td");
            (void)cfg;
        } catch (const std::runtime_error& e) {
            threw = true;
            message = e.what();
        }
        EXPECT_TRUE(threw) << "expected std::runtime_error for unreadable config file";
        EXPECT_NE(message.find("unreadable"), std::string::npos) << message;
        EXPECT_NE(message.find(path_.string()), std::string::npos) << message;
        if (!guard.keeps_original_file()) {
            EXPECT_TRUE(std::filesystem::is_directory(path_))
                << "unreadable file must not be replaced by repair_file";
        }
    }
    if (keeps_original) {
        std::string after;
        {
            std::ifstream ifs(path_);
            after.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
        }
        EXPECT_EQ(after, before);
    }
}

// --- Save + Load 往返 ---

TEST_F(TdConfigTest, SaveAndLoadRoundTrip) {
    TdConfig cfg;
    cfg.qry_min_interval_ms = 900;
    cfg.ext.rules.max_order_volume = 55;
    AccountConfig acct;
    acct.account_id = "test_001";
    acct.account_name = "测试账户";
    acct.ext.broker_id = "8888";
    acct.ext.password = "secret";
    acct.ext.auth_code = "auth";
    acct.ext.app_id = "app";
    acct.risk_control_enabled = true;
    cfg.accounts.push_back(std::move(acct));

    path_ = tmp_dir_ / "dztd_ctp.json";
    cfg.save(path_, "td");

    auto loaded = TdConfig::load(path_, "td");
    EXPECT_EQ(loaded.qry_min_interval_ms, 900);
    ASSERT_TRUE(loaded.ext.rules.max_order_volume.has_value());
    EXPECT_EQ(*loaded.ext.rules.max_order_volume, 55);
    ASSERT_EQ(loaded.accounts.size(), 1u);
    EXPECT_EQ(loaded.accounts[0].account_id, "test_001");
    EXPECT_EQ(loaded.accounts[0].account_name, "测试账户");
    EXPECT_EQ(loaded.accounts[0].ext.broker_id, "8888");
    EXPECT_EQ(loaded.accounts[0].ext.password, "secret");
    EXPECT_EQ(loaded.accounts[0].ext.auth_code, "auth");
    EXPECT_EQ(loaded.accounts[0].ext.app_id, "app");
    EXPECT_TRUE(loaded.accounts[0].risk_control_enabled);
}

TEST_F(TdConfigTest, SavePreservesOtherSections) {
    path_ = tmp_dir_ / "dztd_ctp.json";
    // 先写一个含 log section 的文件
    std::ofstream ofs(path_);
    ofs << R"json({"log": {"level": "info", "flush_on": "warning"}})json";
    ofs.close();

    // 保存 td section
    TdConfig cfg;
    cfg.accounts.push_back({});
    cfg.accounts[0].account_id = "a1";
    cfg.save(path_, "td");

    // 验证 log section 仍在
    std::ifstream ifs(path_);
    nlohmann::json j;
    ifs >> j;
    EXPECT_TRUE(j.contains("log"));
    EXPECT_EQ(j["log"]["level"], "info");
    EXPECT_TRUE(j.contains("td"));
}

// --- to_safe_json 脱敏（契约 td-config §2.3：回报中 password 恒为 "****"）---

TEST_F(TdConfigTest, ToSafeJsonMasksPasswords) {
    TdConfig cfg;
    AccountConfig acct;
    acct.account_id = "a1";
    acct.ext.password = "super_secret";
    cfg.accounts.push_back(acct);

    auto j = cfg.to_safe_json();
    ASSERT_TRUE(j.contains("accounts"));
    ASSERT_EQ(j["accounts"].size(), 1u);
    EXPECT_EQ(j["accounts"][0]["ext"]["password"], "****");
}

TEST_F(TdConfigTest, ToSafeJsonDoesNotModifyOriginal) {
    TdConfig cfg;
    cfg.accounts.push_back({});
    cfg.accounts[0].ext.password = "original";
    auto j = cfg.to_safe_json();
    EXPECT_EQ(j["accounts"][0]["ext"]["password"], "****");
    // 原对象未被修改
    EXPECT_EQ(cfg.accounts[0].ext.password, "original");
}

TEST_F(TdConfigTest, ToSafeJsonKeepsTopLevelProcessExt) {
    TdConfig cfg;
    cfg.ext.rules.max_order_volume = 7;
    auto j = cfg.to_safe_json();
    ASSERT_TRUE(j.contains("ext"));
    EXPECT_EQ(j["ext"]["rules"]["max_order_volume"], 7);
    // #584：已删除的 `enable_lock_mode` 不得重新出现在上报 payload 里（dzweb / 前端镜像
    // 以该 payload 为准，多一个键会让它们以为配置面还有这个开关）。
    EXPECT_FALSE(j["ext"].contains("enable_lock_mode"));
}

/// 契约 td-config §2.4：回报 payload 的全量结构（通用层 + ext 分层）。
/// 这是 dzweb 注册表 reconcile 与前端配置页解析的输入，形状漂移会让它们静默读空。
TEST_F(TdConfigTest, ToSafeJsonMatchesContractFullShape) {
    TdConfig cfg;
    cfg.qry_min_interval_ms = 800;
    cfg.ext.rules.max_order_volume = 7;
    AccountConfig acct;
    acct.account_id = "00001";
    acct.account_name = "主账户";
    acct.enabled = true;
    acct.risk_control_enabled = true;
    acct.ext.broker_id = "9999";
    acct.ext.password = "123456";
    acct.ext.product_info = "prod";
    acct.ext.auth_code = "auth";
    acct.ext.app_id = "app";
    acct.ext.flow_dir = "";
    acct.ext.frontends.push_back({"tcp://127.0.0.1:1", "label", true});
    cfg.accounts.push_back(acct);

    const auto j = cfg.to_safe_json();

    // 契约 §2.4 顶层键
    EXPECT_EQ(j["qry_min_interval_ms"], 800);
    ASSERT_TRUE(j["ext"].is_object());
    EXPECT_EQ(j["ext"]["rules"]["max_order_volume"], 7);
    EXPECT_FALSE(j["ext"].contains("enable_lock_mode"))
        << "removed key must not reappear in the reported config mirror (#584)";
    ASSERT_TRUE(j["accounts"].is_array());
    ASSERT_EQ(j["accounts"].size(), 1u);

    // 契约 §2.2 账户通用层
    const auto& a = j["accounts"][0];
    EXPECT_EQ(a["account_id"], "00001");
    EXPECT_EQ(a["account_name"], "主账户");
    EXPECT_TRUE(a["enabled"].get<bool>());
    EXPECT_TRUE(a["risk_control_enabled"].get<bool>());
    // ADR 0065：账户币种不属平台配置，回报 payload 里不再有该键
    EXPECT_FALSE(a.contains("currency_id"));

    // 契约 §2.3 账户 ext：连接参数在 ext 内，且密码脱敏；已删除的 user_id 不再出现
    ASSERT_TRUE(a["ext"].is_object());
    EXPECT_EQ(a["ext"]["broker_id"], "9999");
    EXPECT_EQ(a["ext"]["password"], "****");
    EXPECT_EQ(a["ext"]["product_info"], "prod");
    EXPECT_EQ(a["ext"]["auth_code"], "auth");
    EXPECT_EQ(a["ext"]["app_id"], "app");
    EXPECT_FALSE(a["ext"].contains("user_id"));
    ASSERT_EQ(a["ext"]["frontends"].size(), 1u);
    EXPECT_EQ(a["ext"]["frontends"][0]["address"], "tcp://127.0.0.1:1");

    // 旧的扁平位置不再出现（避免 dzweb 按旧形状读空）
    EXPECT_FALSE(a.contains("broker"));
    EXPECT_FALSE(a.contains("auth_code"));
    EXPECT_FALSE(a.contains("flow_dir"));
}

// --- validate: account_id（契约 td-config §2.2 / §2.3 / §7）---

TEST_F(TdConfigTest, ValidatePassesForValidConfig) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001", "主账户"));
    EXPECT_EQ(validate(cfg), std::nullopt);
}

TEST_F(TdConfigTest, ValidateRejectsEmptyAccountId) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account(""));  // 空
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("account_id"), std::string::npos);
}

TEST_F(TdConfigTest, ValidateRejectsDuplicateAccountId) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("dup"));
    cfg.accounts.push_back(make_valid_account("dup"));
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("duplicate"), std::string::npos);
}

/// 12 字节 = `TThostFtdcInvestorIDType[13]` 的可用上限（12 字符 + NUL），必须可通过。
TEST_F(TdConfigTest, ValidateAcceptsTwelveByteAccountId) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("123456789012"));
    EXPECT_EQ(validate(cfg), std::nullopt);
}

/// 契约 td-config §2.3：超长必须报错而不是静默截断——截断会把订单打到不存在的账户。
TEST_F(TdConfigTest, ValidateRejectsAccountIdTooLong) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("1234567890123"));  // 13 字节
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("account_id"), std::string::npos) << *err;
    EXPECT_NE(err->find("too long"), std::string::npos) << *err;
}

TEST_F(TdConfigTest, ValidateRejectsAccountIdWithSpace) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("000 01"));
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("charset invalid"), std::string::npos) << *err;
}

/// 契约 td-config §2.2：account_id 禁 `:`（与 REST 路径 / 账户级 instance_id 约定一致）。
TEST_F(TdConfigTest, ValidateRejectsAccountIdWithColon) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("000:01"));
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("charset invalid"), std::string::npos) << *err;
}

/// 契约 td-config §2.2 / §7、ADR 0057：account_id 是 td 网关的 CTP 流文件目录名——
/// `/`、`\` 可穿越目录，`.` / `..` 与 Windows 尾点归一可造成目录碰撞，一律拒绝。
TEST_F(TdConfigTest, ValidateRejectsAccountIdWithPathSeparatorOrDot) {
    for (const char* id : {"000/01", "000\\01", "000.01", ".", "..", "00001.", ".00001"}) {
        TdConfig cfg;
        cfg.accounts.push_back(make_valid_account(id));
        auto err = validate(cfg);
        ASSERT_TRUE(err.has_value()) << "id=" << id;
        EXPECT_NE(err->find("charset invalid"), std::string::npos) << "id=" << id << " " << *err;
    }
}

TEST_F(TdConfigTest, ValidateRejectsNonAsciiAccountId) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001账户"));
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("charset invalid"), std::string::npos) << *err;
}

/// 契约 td-config §2.3：broker_id 非空（连接参数是必填项）。
TEST_F(TdConfigTest, ValidateRejectsEmptyBrokerId) {
    TdConfig cfg;
    auto acct = make_valid_account("acc1");
    acct.ext.broker_id = "";
    cfg.accounts.push_back(acct);
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("broker_id"), std::string::npos);
}

TEST_F(TdConfigTest, ValidateRejectsZeroQryMinInterval) {
    TdConfig cfg;
    cfg.qry_min_interval_ms = 0;  // 0 应被拒绝 (会导致忙循环)
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("qry_min_interval_ms"), std::string::npos);
}

TEST_F(TdConfigTest, ValidateRejectsNegativeQryMinInterval) {
    TdConfig cfg;
    cfg.qry_min_interval_ms = -1;
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("qry_min_interval_ms"), std::string::npos);
}

// --- validate: account_name（契约 td-config §2.2 / §7 / ADR 0056 决策 4）---

TEST_F(TdConfigTest, ValidateAcceptsEmptyAccountName) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001"));  // 留空 = 回落 account_id
    EXPECT_EQ(validate(cfg), std::nullopt);
}

TEST_F(TdConfigTest, ValidateAcceptsAccountNameAtSixtyFourBytes) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001", std::string(64, 'a')));
    EXPECT_EQ(validate(cfg), std::nullopt);
}

/// `trim` 后 ≤64 字节：首尾空白不计入长度。
TEST_F(TdConfigTest, ValidateRejectsAccountNameTooLongAfterTrim) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001", "  " + std::string(65, 'a') + "  "));
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("account_name"), std::string::npos) << *err;
    EXPECT_NE(err->find("too long"), std::string::npos) << *err;
}

TEST_F(TdConfigTest, ValidateRejectsAccountNameWithControlChars) {
    const std::vector<std::string> invalid_names = {
        std::string("a\tb"),    // TAB
        std::string("a\rb"),    // CR
        std::string("a\nb"),    // LF
        std::string("a\x01b"),  // C0 控制字符
        std::string("a\x7F"
                    "b"),  // DEL
        std::string("a\xC2\x80"
                    "b"),  // C1 控制字符 U+0080
    };
    for (const auto& name : invalid_names) {
        TdConfig cfg;
        cfg.accounts.push_back(make_valid_account("00001", name));
        auto err = validate(cfg);
        ASSERT_TRUE(err.has_value()) << "name with control char should be rejected";
        EXPECT_NE(err->find("account_name"), std::string::npos) << *err;
    }
}

TEST_F(TdConfigTest, ValidateRejectsAccountNameInvalidUtf8) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001", "\xFF"));
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("account_name"), std::string::npos) << *err;
}

TEST_F(TdConfigTest, ValidateRejectsDuplicateAccountName) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001", "主账户"));
    cfg.accounts.push_back(make_valid_account("00002", "主账户"));
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("conflict"), std::string::npos) << *err;
}

/// trim 后比较：首尾空白不同但主体相同的名字算冲突。
TEST_F(TdConfigTest, ValidateTrimsAccountNameBeforeComparing) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001", "主账户"));
    cfg.accounts.push_back(make_valid_account("00002", "  主账户  "));
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("conflict"), std::string::npos) << *err;
}

/// ADR 0056 决策 4：比较前做 NFC 规范化——预组合 "é"(U+00E9) 与分解形式 "e"+U+0301
/// 渲染相同，必须判为冲突。
TEST_F(TdConfigTest, ValidateRejectsNfcEquivalentAccountNames) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001", "\xC3\xA9"));   // U+00E9
    cfg.accounts.push_back(make_valid_account("00002", "e\xCC\x81"));  // e + U+0301
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("conflict"), std::string::npos) << *err;
}

/// 大小写敏感（不做折叠）：大小写不同的名字不算冲突。
TEST_F(TdConfigTest, ValidateAccountNameIsCaseSensitive) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001", "Main"));
    cfg.accounts.push_back(make_valid_account("00002", "main"));
    EXPECT_EQ(validate(cfg), std::nullopt);
}

/// 留空的名字按 account_id 参与判定：name 撞别人的 id 要拒绝（展平判定）。
TEST_F(TdConfigTest, ValidateRejectsNameCollidingWithOtherAccountId) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001"));           // 留空 = 按 00001 参与
    cfg.accounts.push_back(make_valid_account("00002", "00001"));  // name 撞别人 id
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("conflict"), std::string::npos) << *err;
}

/// 同一账户允许 name == 自己的 id（ADR 0056 决策 3：不做写入时规范化，
/// 「未设置」与「设置成和 id 一样」是两件事）。
TEST_F(TdConfigTest, ValidateAllowsAccountNameEqualToOwnId) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001", "00001"));
    EXPECT_EQ(validate(cfg), std::nullopt);
}

/// 契约 §6：配置加载（解码宽容）交给启动校验——超长 account_id 必须被 validate 拒绝，
/// 由 td_main 致命退出，而不是静默截断启动。
TEST_F(TdConfigTest, LoadThenValidateRejectsOverlongAccountId) {
    dztrader::test::TdConfigSeed seed;
    seed.account_id = "1234567890123";  // 13 字节，超出 CTP InvestorID 容量
    write_config(seed);

    auto cfg = TdConfig::load(path_, "td");  // 解码本身不报错
    auto err = validate(cfg);                // td_main 的启动校验据此致命退出
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("too long"), std::string::npos) << *err;
}

/// 旧配置检测要扫完整个账户数组：`ext.user_id` 出现在第二个账户同样致命。
TEST_F(TdConfigTest, LoadLegacyExtUserIdInLaterAccountIsFatal) {
    write_json(R"json({
  "accounts": [
    {"account_id": "00001", "ext": {"broker_id": "9999", "password": "123456"}},
    {"account_id": "00002", "ext": {"broker_id": "9999", "user_id": "00002"}}
  ]
})json");
    EXPECT_THROW((void)TdConfig::load(path_, "td"), std::runtime_error);
}

/// AC4：account_name 留空存空串（不做写入时规范化 / 不回落成 id 再存）。
TEST_F(TdConfigTest, SaveAndLoadKeepsEmptyAccountName) {
    TdConfig cfg;
    AccountConfig acct = make_valid_account("00001");
    acct.account_name.clear();
    cfg.accounts.push_back(acct);

    path_ = tmp_dir_ / "dztd_ctp.json";
    cfg.save(path_, "td");
    auto loaded = TdConfig::load(path_, "td");
    ASSERT_EQ(loaded.accounts.size(), 1u);
    EXPECT_TRUE(loaded.accounts[0].account_name.empty());
}

/// 旧配置缺 account_name 字段时按默认空串解码（契约 §2.2 选填）。
TEST_F(TdConfigTest, LoadMissingAccountNameDefaultsToEmpty) {
    write_json(R"json({"accounts": [{"account_id": "00001", "ext": {"broker_id": "9999"}}]})json");
    auto cfg = TdConfig::load(path_, "td");
    ASSERT_EQ(cfg.accounts.size(), 1u);
    EXPECT_TRUE(cfg.accounts[0].account_name.empty());
    EXPECT_EQ(validate(cfg), std::nullopt);
}

// ============================================================================
// 三层交易规则：持久化与回读（#579 / ADR 0068 / 契约 td-config §2.3/§2.4）
// ============================================================================

/// 三层规则全部落盘后能原样读回（AC「持久化后重启能读回」）。
TEST_F(TdConfigTest, RulesTiersSurviveSaveAndLoad) {
    dztrader::test::TdConfigSeed seed;

    // 全局层：只配顺序表，阈值留空（= 继承，即默认 0 = 不检查）。
    seed.global_rules.auto_sequence = std::vector<dztrader::PositionEffect>{
        dztrader::PositionEffect::CloseToday, dztrader::PositionEffect::Open};

    // 品种层：只配手数上限（其余继承全局）。
    seed.product_rules["IF"].max_order_volume = 5;

    // 合约层：只配金额上限（double，超 int32 量级）。
    seed.instrument_rules["IF2606"].max_order_value = 123'456'789.0;

    write_config(seed);
    auto cfg = TdConfig::load(path_, "td");
    ASSERT_EQ(validate(cfg), std::nullopt);

    ASSERT_TRUE(cfg.ext.rules.auto_sequence.has_value());
    EXPECT_EQ(*cfg.ext.rules.auto_sequence,
              (std::vector<dztrader::PositionEffect>{dztrader::PositionEffect::CloseToday,
                                                     dztrader::PositionEffect::Open}));
    EXPECT_FALSE(cfg.ext.rules.max_order_volume.has_value());

    ASSERT_EQ(cfg.product_rules.count("IF"), 1u);
    EXPECT_EQ(*cfg.product_rules.at("IF").max_order_volume, 5);
    EXPECT_FALSE(cfg.product_rules.at("IF").auto_sequence.has_value())
        << "an unset field must stay absent after reload, not become a default";

    ASSERT_EQ(cfg.instrument_rules.count("IF2606"), 1u);
    EXPECT_DOUBLE_EQ(*cfg.instrument_rules.at("IF2606").max_order_value, 123'456'789.0);
}

/// 老配置文件（没有三个新键）必须能正常加载：三层为空 = 未配置（总则 §8 未知字段忽略的
/// 反向兼容面）。这条钉住「升级不要求用户改配置」。
TEST_F(TdConfigTest, LoadAcceptsConfigWithoutRulesKeys) {
    write_json(R"json({
  "qry_min_interval_ms": 900,
  "accounts": [{"account_id": "00001", "ext": {"broker_id": "9999"}}]
})json");
    auto cfg = TdConfig::load(path_, "td");
    EXPECT_TRUE(cfg.ext.rules.empty());
    EXPECT_TRUE(cfg.product_rules.empty());
    EXPECT_TRUE(cfg.instrument_rules.empty());
    EXPECT_EQ(validate(cfg), std::nullopt);
}

/// 新版本写的文件被老版本读取时不崩（总则 §8 未知字段忽略）：这里用「TdConfig 不认识的键」
/// 反证同一条规则。回滚时老版本 `save()` 会静默丢新键——这一点登记在 `td_config.h`。
TEST_F(TdConfigTest, UnknownRuleKeysAreIgnoredOnLoad) {
    write_json(R"json({
  "accounts": [{"account_id": "00001", "ext": {"broker_id": "9999"}}],
  "product_rules": {"IF": {"max_order_volume": 5, "future_field": 1}},
  "future_layer": {"x": 1}
})json");
    auto cfg = TdConfig::load(path_, "td");
    ASSERT_EQ(cfg.product_rules.count("IF"), 1u);
    EXPECT_EQ(*cfg.product_rules.at("IF").max_order_volume, 5);
    EXPECT_EQ(validate(cfg), std::nullopt);
}

/// 非法顺序表元素名 == 内容非法（致命退出，与 md 配置「内容非法不回退默认」同口径）。
TEST_F(TdConfigTest, LoadRejectsUnknownAutoSequenceElement) {
    write_json(R"json({
  "accounts": [{"account_id": "00001", "ext": {"broker_id": "9999"}}],
  "ext": {"rules": {"auto_sequence": ["CloseYesterday", "Lock"]}}
})json");
    EXPECT_THROW((void)TdConfig::load(path_, "td"), std::runtime_error);
}

/// 上报 payload（`to_safe_json`）带三层规则，且未配置字段不写 `null`（契约 §2.4）。
TEST_F(TdConfigTest, SafeJsonIncludesRulesWithoutNulls) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001"));
    cfg.ext.rules.auto_sequence =
        std::vector<dztrader::PositionEffect>{dztrader::PositionEffect::Open};
    cfg.product_rules["IF"].max_order_volume = 5;

    const nlohmann::json j = cfg.to_safe_json();
    ASSERT_TRUE(j.contains("ext"));
    ASSERT_TRUE(j["ext"].contains("rules"));
    EXPECT_EQ(j["ext"]["rules"]["auto_sequence"], nlohmann::json::array({"Open"}));
    EXPECT_FALSE(j["ext"]["rules"].contains("max_order_volume"))
        << "unset rule fields must be omitted, not serialized as null";
    ASSERT_TRUE(j.contains("product_rules"));
    EXPECT_EQ(j["product_rules"]["IF"]["max_order_volume"], 5);
    EXPECT_TRUE(j.contains("instrument_rules"));
    // 密码仍然脱敏（既有语义不受影响）。
    EXPECT_EQ(j["accounts"][0]["ext"]["password"], "****");
}

/// 品种/合约层的静态校验（契约 §7）：非法键与非法阈值都必须在落盘前被拒。
TEST_F(TdConfigTest, ValidateRejectsInvalidRulesTiers) {
    TdConfig base;
    base.accounts.push_back(make_valid_account("00001"));

    {
        TdConfig cfg = base;
        cfg.product_rules[""] = TradingRulesLayer{};
        EXPECT_TRUE(validate(cfg).has_value());
    }
    {
        TdConfig cfg = base;
        cfg.product_rules["IF 2606"].max_order_volume = 1;  // 含空格
        auto err = validate(cfg);
        ASSERT_TRUE(err.has_value());
        EXPECT_NE(err->find("charset"), std::string::npos) << *err;
    }
    {
        TdConfig cfg = base;
        cfg.instrument_rules[std::string(81, 'X')].max_order_volume = 1;  // 超 80 字节
        auto err = validate(cfg);
        ASSERT_TRUE(err.has_value());
        EXPECT_NE(err->find("too long"), std::string::npos) << *err;
    }
    {
        TdConfig cfg = base;
        cfg.instrument_rules["IF2606"].max_order_value = -1.0;
        EXPECT_TRUE(validate(cfg).has_value());
    }
    {
        // 空层与「没配」等价，不该留在配置里（上报会多一个 {}，无法与显式清空区分）。
        TdConfig cfg = base;
        cfg.product_rules["IF"] = TradingRulesLayer{};
        EXPECT_TRUE(validate(cfg).has_value());
    }
}

TEST_F(TdConfigTest, ValidateRejectsNegativeComplianceThreshold) {
    // 负数阈值没有语义（日累计计数恒 >= 0，永远不会触发），按「内容非法」拒绝而不是
    // 静默当 0 —— 「配了 -1」与「没配」必须可区分（#585 / 契约 td-config §7）。
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001"));
    cfg.accounts[0].compliance_thresholds.duplicate_count = -1;
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("compliance_thresholds"), std::string::npos);
    EXPECT_NE(err->find("duplicate_count"), std::string::npos);
}

TEST_F(TdConfigTest, ValidatePassesNonNegativeComplianceThreshold) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001"));
    cfg.accounts[0].compliance_thresholds.order_count = 10;
    EXPECT_EQ(validate(cfg), std::nullopt);
}

TEST_F(TdConfigTest, ComplianceThresholdsSurviveSaveLoadRoundTrip) {
    // 配置持久化：新字段写进文件后重新加载必须原样回来（否则重登一次阈值就丢）。
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001"));
    cfg.accounts[0].compliance_thresholds =
        ComplianceThresholds{.order_count = 5, .order_cancel_count = 8, .duplicate_count = 2};
    path_ = tmp_dir_ / "dztd_ctp.json";
    cfg.save(path_);
    const TdConfig loaded = TdConfig::load(path_);
    ASSERT_EQ(loaded.accounts.size(), 1u);
    EXPECT_EQ(loaded.accounts[0].compliance_thresholds, cfg.accounts[0].compliance_thresholds);
}

TEST_F(TdConfigTest, TradingPausedSurvivesSaveLoadRoundTrip) {
    // 暂停交易开关必须持久化（#586 / 契约 td-config §2.2）：应急时设了暂停，进程重启后
    // 若静默变回「未暂停」，账户就会在无人注意时恢复报单——这与本开关的目的完全相反。
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001"));
    cfg.accounts[0].trading_paused = true;
    path_ = tmp_dir_ / "dztd_ctp.json";
    cfg.save(path_);
    const TdConfig loaded = TdConfig::load(path_);
    ASSERT_EQ(loaded.accounts.size(), 1u);
    EXPECT_TRUE(loaded.accounts[0].trading_paused);
}

TEST_F(TdConfigTest, TradingPausedDefaultsToFalseWhenKeyAbsentFromFile) {
    // 老配置文件里**根本没有**该键 → 默认 false（未暂停）。
    //
    // 必须手写一份不带该键的 JSON 才能证伪（先 `cfg.save()` 再 load 的写法恒真：
    // `NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT` 会把该字段序列化出去，读回来的文件
    // 一定带这个键，删掉成员默认值也照绿——unit-test-standard §1.1 的失效形态）。
    //
    // 默认值必须与 `enabled` 的 `true` 相反：暂停是异常态，读一个没有该键的老配置不该把
    // 账户关进暂停里。
    write_json(R"({
        "qry_min_interval_ms": 1100,
        "accounts": [{
            "account_id": "00001",
            "enabled": true,
            "ext": {"broker_id": "9999", "password": "pw"}
        }],
        "ext": {}
    })");
    const TdConfig loaded = TdConfig::load(path_);
    ASSERT_EQ(loaded.accounts.size(), 1u);
    EXPECT_FALSE(loaded.accounts[0].trading_paused)
        << "an old config without the key must not read back as paused";
}

TEST_F(TdConfigTest, ValidateRejectsNonBooleanTradingPausedFromFile) {
    // 契约 td-config §7：`trading_paused` 非 bool 按「内容非法」拒绝，**不静默转 false**——
    // 把「配了非 bool」当成「恢复交易」会在应急时反向执行。
    //
    // 判据走**文件加载**路径（不是 op 补丁）：手改配置文件是生产上真实存在的入口
    // （契约 §5「手工修改配置文件可绕过平台校验，属用户自担风险」），因此这条必须由
    // 解码或校验挡住，而不是只在 `SetTradingPaused` 里判。
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001"));
    path_ = tmp_dir_ / "dztd_ctp.json";
    cfg.save(path_);
    // 手改：把 trading_paused 换成字符串。
    nlohmann::json raw;
    {
        std::ifstream in(path_);
        ASSERT_TRUE(in.good());
        in >> raw;
    }
    raw["td"]["accounts"][0]["trading_paused"] = "yes";
    {
        std::ofstream out(path_);
        ASSERT_TRUE(out.good());
        out << raw.dump(2) << std::endl;
    }
    // nlohmann 的类型化解码会抛 type_error（不是静默取默认值），这正是我们想要的失败可见性。
    EXPECT_THROW((void)TdConfig::load(path_), std::exception);
}

// #624 / ADR 0071 决策 5：`sync_instruments` 必须持久化（契约 td-config §2.2）。
// 它决定下一次登录是否落库，进程重启后静默变回默认值会让「配了 true 的账户」不再写合约表
// ——诊断起来是「合约表不更新了」，与本配置项的意图完全相反。
TEST_F(TdConfigTest, SyncInstrumentsSurvivesSaveLoadRoundTrip) {
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001"));
    cfg.accounts[0].sync_instruments = true;
    path_ = tmp_dir_ / "dztd_ctp.json";
    cfg.save(path_);
    const TdConfig loaded = TdConfig::load(path_);
    ASSERT_EQ(loaded.accounts.size(), 1u);
    EXPECT_TRUE(loaded.accounts[0].sync_instruments);
}

TEST_F(TdConfigTest, SyncInstrumentsDefaultsToFalseWhenKeyAbsentFromFile) {
    // 老配置文件里没有该键 → 默认 false（不落库）。**必须手写不带该键的 JSON**：先 save
    // 再 load 的写法恒真（宏会把字段序列化出去），删掉成员默认值也照绿
    // （`docs/unit-test-standard.md` §1.1 的失效形态）。
    //
    // 默认 false 是契约要求（多账户共享 PersistWriter，全开会让同一合约被写 N 遍）。
    write_json(R"({
        "qry_min_interval_ms": 1100,
        "accounts": [{
            "account_id": "00001",
            "enabled": true,
            "ext": {"broker_id": "9999", "password": "pw"}
        }],
        "ext": {}
    })");
    const TdConfig loaded = TdConfig::load(path_);
    ASSERT_EQ(loaded.accounts.size(), 1u);
    EXPECT_FALSE(loaded.accounts[0].sync_instruments)
        << "an old config without the key must read back as not-syncing";
}

TEST_F(TdConfigTest, ValidateRejectsNonBooleanSyncInstrumentsFromFile) {
    // 契约 td-config §7：`sync_instruments` 非 bool 按「内容非法」拒绝，**不静默转 false**
    // ——静默转 false 会让「配了落库」的账户悄悄停止更新合约表，而该字段存在的理由正是
    // 区分「谁负责写合约表」。
    //
    // 判据走**文件加载**路径：手改配置文件是生产上真实存在的入口（契约 §5「手工修改配置
    // 文件可绕过平台校验，属用户自担风险」），因此必须由解码挡住，而不是只在 op 补丁里判。
    TdConfig cfg;
    cfg.accounts.push_back(make_valid_account("00001"));
    path_ = tmp_dir_ / "dztd_ctp.json";
    cfg.save(path_);
    nlohmann::json raw;
    {
        std::ifstream in(path_);
        ASSERT_TRUE(in.good());
        in >> raw;
    }
    raw["td"]["accounts"][0]["sync_instruments"] = "yes";
    {
        std::ofstream out(path_);
        ASSERT_TRUE(out.good());
        out << raw.dump(2) << std::endl;
    }
    // nlohmann 的类型化解码会抛 type_error（不是静默取默认值）。
    EXPECT_THROW((void)TdConfig::load(path_), std::exception);
}

}  // namespace
}  // namespace dztrader::ctp
