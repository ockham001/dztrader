// td_api_pure_test: 纯函数单元测试（apply_config_op / find_current_account_in /
// find_account_in / parse_td_refresh_req 等）。这些自由函数实现在 td_api_pure.cpp,
// 不依赖 TdApi 类和 CTP 头文件, 因此测试目标无需链接 dztd_ctp_api。

#include "td/td_api_pure.h"  // 纯函数声明唯一源（不依赖 TdApi 类和 CTP 头文件）

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>
#include <magic_enum/magic_enum.hpp>
#include <nlohmann/json.hpp>

namespace dztrader::ctp {

namespace {

AccountConfig make_account(const std::string& id,
                           const std::string& broker_id = "",
                           const std::string& password = "") {
    AccountConfig a;
    a.account_id = id;
    a.ext.broker_id = broker_id;
    a.ext.password = password;
    return a;
}

TdConfigOpReq make_req(TdConfigOp op, nlohmann::json params) {
    return TdConfigOpReq{.op = op, .params = std::move(params)};
}

// ============================================================================
// apply_config_op: 全部 op case（契约 td-config §2.1）
// ============================================================================

TEST(ApplyConfigOpTest, AddAccount) {
    TdConfig cfg;
    auto req = make_req(TdConfigOp::AddAccount, {{"account_id", "a1"},
                                                 {"account_name", "主账户"},
                                                 {"enabled", true},
                                                 {"risk_control_enabled", false},
                                                 {"ext",
                                                  {{"broker_id", "9999"},
                                                   {"password", "123456"},
                                                   {"auth_code", "auth"},
                                                   {"app_id", "app"}}}});
    apply_config_op(cfg, req);
    ASSERT_EQ(cfg.accounts.size(), 1u);
    EXPECT_EQ(cfg.accounts[0].account_id, "a1");
    EXPECT_EQ(cfg.accounts[0].account_name, "主账户");
    EXPECT_EQ(cfg.accounts[0].ext.broker_id, "9999");
    EXPECT_EQ(cfg.accounts[0].ext.password, "123456");
    EXPECT_EQ(cfg.accounts[0].ext.auth_code, "auth");
    EXPECT_EQ(cfg.accounts[0].ext.app_id, "app");
}

/// account_name 是选填通用层字段（契约 td-config §2.2）：AddAccount 缺失时存空串。
TEST(ApplyConfigOpTest, AddAccountWithoutNameStoresEmpty) {
    TdConfig cfg;
    auto req = make_req(TdConfigOp::AddAccount, {{"account_id", "a1"}});
    apply_config_op(cfg, req);
    ASSERT_EQ(cfg.accounts.size(), 1u);
    EXPECT_TRUE(cfg.accounts[0].account_name.empty());
}

/// 旧请求里残留的 `currency_id` 按《帧契约：通用规则》§8 忽略，不影响其余字段
/// （ADR 0065：该键已从 AddAccount/UpdateAccount 的 params 删除，无需迁移）。
TEST(ApplyConfigOpTest, AddAccountIgnoresLegacyCurrencyId) {
    TdConfig cfg;
    auto req = make_req(TdConfigOp::AddAccount, {{"account_id", "a1"},
                                                 {"enabled", false},
                                                 {"currency_id", "USD"},
                                                 {"ext", {{"broker_id", "9999"}}}});
    EXPECT_NO_THROW(apply_config_op(cfg, req));
    ASSERT_EQ(cfg.accounts.size(), 1u);
    EXPECT_EQ(cfg.accounts[0].account_id, "a1");
    EXPECT_FALSE(cfg.accounts[0].enabled);  // 其余通用层字段照常生效
    EXPECT_EQ(cfg.accounts[0].ext.broker_id, "9999");
}

TEST(ApplyConfigOpTest, AddAccountWithMissingFields) {
    TdConfig cfg;
    auto req = make_req(TdConfigOp::AddAccount, nlohmann::json::object());
    apply_config_op(cfg, req);
    ASSERT_EQ(cfg.accounts.size(), 1u);
    EXPECT_TRUE(cfg.accounts[0].account_id.empty());
    // 通用层默认值按契约 td-config §2.2：enabled 默认 true
    EXPECT_TRUE(cfg.accounts[0].enabled);
}

TEST(ApplyConfigOpTest, AddAccountDuplicateThrows) {
    // 关键决策: AddAccount 检查 account_id 不重复, 重复抛 std::invalid_argument
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    auto req = make_req(TdConfigOp::AddAccount, {{"account_id", "a1"}});
    EXPECT_THROW(apply_config_op(cfg, req), std::invalid_argument);
    EXPECT_EQ(cfg.accounts.size(), 1u);  // 未新增
}

TEST(ApplyConfigOpTest, AddAccountEmptyIdSkipsDuplicateCheck) {
    // account_id 为空时跳过查重 (由 validate 在持久化前拦截空 id)
    TdConfig cfg;
    cfg.accounts.push_back(make_account(""));
    auto req = make_req(TdConfigOp::AddAccount, nlohmann::json::object());
    EXPECT_NO_THROW(apply_config_op(cfg, req));
    EXPECT_EQ(cfg.accounts.size(), 2u);
}

TEST(ApplyConfigOpTest, RemoveAccount) {
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    cfg.accounts.push_back(make_account("a2"));
    cfg.accounts.push_back(make_account("a3"));

    auto req = make_req(TdConfigOp::RemoveAccount, {{"account_id", "a2"}});
    apply_config_op(cfg, req);
    ASSERT_EQ(cfg.accounts.size(), 2u);
    EXPECT_EQ(cfg.accounts[0].account_id, "a1");
    EXPECT_EQ(cfg.accounts[1].account_id, "a3");
}

TEST(ApplyConfigOpTest, RemoveAccountNotFound) {
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    auto req = make_req(TdConfigOp::RemoveAccount, {{"account_id", "nonexistent"}});
    apply_config_op(cfg, req);
    EXPECT_EQ(cfg.accounts.size(), 1u);  // 不变
}

TEST(ApplyConfigOpTest, UpdateAccount) {
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1", "old_broker", "old_pass"));
    auto req = make_req(TdConfigOp::UpdateAccount,
                        {{"account_id", "a1"},
                         {"account_name", "改名后"},
                         {"ext", {{"broker_id", "9999"}, {"password", "new_pass"}}}});
    apply_config_op(cfg, req);
    EXPECT_EQ(cfg.accounts[0].ext.password, "new_pass");
    EXPECT_EQ(cfg.accounts[0].ext.broker_id, "9999");
    EXPECT_EQ(cfg.accounts[0].account_name, "改名后");
}

/// 契约 td-config §2.1 / ADR 0056 决策 3：未提供 account_name 时保留旧值。
TEST(ApplyConfigOpTest, UpdateAccountOmittedNameKeepsOld) {
    TdConfig cfg;
    AccountConfig acct = make_account("a1", "broker1", "pass1");
    acct.account_name = "旧名字";
    cfg.accounts.push_back(acct);
    auto req = make_req(TdConfigOp::UpdateAccount,
                        {{"account_id", "a1"}, {"ext", {{"password", "new_pass"}}}});
    apply_config_op(cfg, req);
    EXPECT_EQ(cfg.accounts[0].account_name, "旧名字");
}

/// 契约 td-config §2.1 / ADR 0056 决策 3：显式空串 = 清空（显示回落 account_id）。
TEST(ApplyConfigOpTest, UpdateAccountExplicitEmptyNameClears) {
    TdConfig cfg;
    AccountConfig acct = make_account("a1", "broker1", "pass1");
    acct.account_name = "旧名字";
    cfg.accounts.push_back(acct);
    auto req = make_req(TdConfigOp::UpdateAccount, {{"account_id", "a1"}, {"account_name", ""}});
    apply_config_op(cfg, req);
    EXPECT_TRUE(cfg.accounts[0].account_name.empty());
}

TEST(ApplyConfigOpTest, UpdateAccountPasswordMaskKeepsOld) {
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1", "broker1", "old_pass"));
    // password="****" 表示保留旧值（契约 td-config §2.1：脱敏值不得覆盖真实密码）
    auto req = make_req(TdConfigOp::UpdateAccount,
                        {{"account_id", "a1"}, {"ext", {{"password", "****"}}}});
    apply_config_op(cfg, req);
    EXPECT_EQ(cfg.accounts[0].ext.password, "old_pass");  // 保留旧值
}

TEST(ApplyConfigOpTest, UpdateAccountPasswordOnlyKeepsOtherExtFields) {
    TdConfig cfg;
    AccountConfig acct;
    acct.account_id = "acc1";
    acct.ext.broker_id = "broker1";
    acct.ext.product_info = "prod1";
    acct.ext.auth_code = "auth1";
    acct.ext.app_id = "app1";
    acct.ext.flow_dir = "flow1";
    acct.ext.password = "old_pass";
    BrokerFrontend fe;
    fe.address = "addr1";
    fe.label = "lbl1";
    fe.enabled = true;
    acct.ext.frontends.push_back(fe);
    cfg.accounts.push_back(acct);

    // 仅提供 password, 其他 ext 字段未提供 (应保留旧值, 不被清空)
    auto req = make_req(TdConfigOp::UpdateAccount,
                        {{"account_id", "acc1"}, {"ext", {{"password", "new_pass"}}}});
    apply_config_op(cfg, req);

    EXPECT_EQ(cfg.accounts[0].ext.password, "new_pass");
    // 其他字段应保留旧值 (字段级 merge, 不被清空为默认值)
    EXPECT_EQ(cfg.accounts[0].ext.broker_id, "broker1");
    EXPECT_EQ(cfg.accounts[0].ext.product_info, "prod1");
    EXPECT_EQ(cfg.accounts[0].ext.auth_code, "auth1");
    EXPECT_EQ(cfg.accounts[0].ext.app_id, "app1");
    EXPECT_EQ(cfg.accounts[0].ext.flow_dir, "flow1");
    ASSERT_EQ(cfg.accounts[0].ext.frontends.size(), 1u);
    EXPECT_EQ(cfg.accounts[0].ext.frontends[0].address, "addr1");
    EXPECT_EQ(cfg.accounts[0].ext.frontends[0].label, "lbl1");
    EXPECT_TRUE(cfg.accounts[0].ext.frontends[0].enabled);
}

TEST(ApplyConfigOpTest, UpdateAccountPasswordEmptyKeepsOld) {
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1", "broker1", "old_pass"));
    // password="" (空串) 表示不改
    auto req =
        make_req(TdConfigOp::UpdateAccount, {{"account_id", "a1"}, {"ext", {{"password", ""}}}});
    apply_config_op(cfg, req);
    EXPECT_EQ(cfg.accounts[0].ext.password, "old_pass");
}

TEST(ApplyConfigOpTest, UpdateAccountUpdatesExtAndCommonFields) {
    TdConfig cfg;
    AccountConfig acct = make_account("a1", "old_broker", "old_pass");
    acct.account_name = "旧名字";
    acct.ext.product_info = "old_product";
    acct.ext.auth_code = "old_auth";
    acct.ext.app_id = "old_app";
    acct.ext.flow_dir = "old_flow";
    acct.enabled = true;
    acct.risk_control_enabled = false;
    BrokerFrontend old_fe;
    old_fe.address = "old_addr";
    old_fe.label = "old_label";
    old_fe.enabled = true;
    acct.ext.frontends.push_back(old_fe);
    cfg.accounts.push_back(acct);

    nlohmann::json frontends = nlohmann::json::array();
    frontends.push_back({{"address", "new_addr"}, {"label", "new_label"}, {"enabled", false}});
    auto req = make_req(TdConfigOp::UpdateAccount, {{"account_id", "a1"},
                                                    {"account_name", "新名字"},
                                                    {"enabled", false},
                                                    {"risk_control_enabled", true},
                                                    {"ext",
                                                     {{"broker_id", "new_broker"},
                                                      {"product_info", "new_product"},
                                                      {"password", "new_pass"},
                                                      {"auth_code", "new_auth"},
                                                      {"app_id", "new_app"},
                                                      {"flow_dir", "new_flow"},
                                                      {"frontends", frontends}}}});
    apply_config_op(cfg, req);

    EXPECT_EQ(cfg.accounts[0].account_name, "新名字");
    EXPECT_EQ(cfg.accounts[0].ext.broker_id, "new_broker");
    EXPECT_EQ(cfg.accounts[0].ext.product_info, "new_product");
    EXPECT_EQ(cfg.accounts[0].ext.password, "new_pass");
    EXPECT_EQ(cfg.accounts[0].ext.auth_code, "new_auth");
    EXPECT_EQ(cfg.accounts[0].ext.app_id, "new_app");
    EXPECT_EQ(cfg.accounts[0].ext.flow_dir, "new_flow");
    EXPECT_FALSE(cfg.accounts[0].enabled);
    EXPECT_TRUE(cfg.accounts[0].risk_control_enabled);
    // frontends 提供时整体替换 (旧条目被丢弃)
    ASSERT_EQ(cfg.accounts[0].ext.frontends.size(), 1u);
    EXPECT_EQ(cfg.accounts[0].ext.frontends[0].address, "new_addr");
    EXPECT_EQ(cfg.accounts[0].ext.frontends[0].label, "new_label");
    EXPECT_FALSE(cfg.accounts[0].ext.frontends[0].enabled);
}

TEST(ApplyConfigOpTest, UpdateAccountOmittedFieldsPreserved) {
    TdConfig cfg;
    AccountConfig acct = make_account("a1", "broker1", "old_pass");
    acct.account_name = "旧名字";
    acct.ext.product_info = "prod1";
    acct.ext.auth_code = "auth";
    acct.ext.app_id = "app";
    acct.ext.flow_dir = "flow";
    acct.enabled = false;
    acct.risk_control_enabled = true;
    BrokerFrontend fe;
    fe.address = "addr1";
    fe.label = "lbl1";
    fe.enabled = true;
    acct.ext.frontends.push_back(fe);
    cfg.accounts.push_back(acct);

    // 仅更新 ext.broker_id, 其余字段 (含 frontends 与通用层) 全部缺省
    auto req =
        make_req(TdConfigOp::UpdateAccount, {{"account_id", "a1"}, {"ext", {{"broker_id", "b2"}}}});
    apply_config_op(cfg, req);

    EXPECT_EQ(cfg.accounts[0].ext.broker_id, "b2");
    EXPECT_EQ(cfg.accounts[0].account_name, "旧名字");
    EXPECT_EQ(cfg.accounts[0].ext.product_info, "prod1");
    EXPECT_EQ(cfg.accounts[0].ext.password, "old_pass");
    EXPECT_EQ(cfg.accounts[0].ext.auth_code, "auth");
    EXPECT_EQ(cfg.accounts[0].ext.app_id, "app");
    EXPECT_EQ(cfg.accounts[0].ext.flow_dir, "flow");
    EXPECT_FALSE(cfg.accounts[0].enabled);
    EXPECT_TRUE(cfg.accounts[0].risk_control_enabled);
    ASSERT_EQ(cfg.accounts[0].ext.frontends.size(), 1u);
    EXPECT_EQ(cfg.accounts[0].ext.frontends[0].address, "addr1");
}

TEST(ApplyConfigOpTest, UpdateAccountIgnoresLegacyCurrencyId) {
    // 旧请求里的 currency_id 按总则 §8 忽略；其余字段级的 merge 语义不受影响（ADR 0065）。
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1", "broker1", "pass1"));
    auto req =
        make_req(TdConfigOp::UpdateAccount,
                 {{"account_id", "a1"}, {"risk_control_enabled", true}, {"currency_id", "USD"}});
    EXPECT_NO_THROW(apply_config_op(cfg, req));
    EXPECT_TRUE(cfg.accounts[0].risk_control_enabled);
    EXPECT_EQ(cfg.accounts[0].ext.broker_id, "broker1");  // 未触及的字段保留
}

TEST(ApplyConfigOpTest, UpdateAccountEmptyParamsIsNoOp) {
    // 契约 td-config §2.1 UpdateAccount：允许任意子集；PUT 允许空对象（总则 §8 空 patch = 无操作）
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1", "broker1", "pass1"));
    const auto before = cfg.accounts[0].ext.password;
    auto req = make_req(TdConfigOp::UpdateAccount, {{"account_id", "a1"}});
    EXPECT_NO_THROW(apply_config_op(cfg, req));
    EXPECT_EQ(cfg.accounts[0].ext.password, before);
    EXPECT_EQ(cfg.accounts[0].ext.broker_id, "broker1");
}

TEST(ApplyConfigOpTest, UpdateAccountNotFoundThrows) {
    // 关键决策: UpdateAccount 不存在抛 std::invalid_argument
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1", "broker1"));
    auto req = make_req(TdConfigOp::UpdateAccount,
                        {{"account_id", "nonexistent"}, {"ext", {{"broker_id", "b1"}}}});
    EXPECT_THROW(apply_config_op(cfg, req), std::invalid_argument);
    EXPECT_EQ(cfg.accounts[0].ext.broker_id, "broker1");  // cfg 未被修改
}

/// 契约 td-config §2.3 / AC3：AddAccount 路径的组合校验——超长 account_id 由 validate
/// 拒绝（编排层在写配置前调用），不得静默截断后接受。
TEST(ApplyConfigOpTest, AddAccountOverlongIdRejectedByValidate) {
    TdConfig cfg;
    auto req = make_req(TdConfigOp::AddAccount, {{"account_id", "1234567890123"},  // 13 字节
                                                 {"ext", {{"broker_id", "9999"}}}});
    apply_config_op(cfg, req);
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("too long"), std::string::npos) << *err;
}

/// 契约 td-config §2.2 / AC3：UpdateAccount 改名撞别的账户 id 时由 validate 拒绝。
TEST(ApplyConfigOpTest, UpdateAccountNameConflictRejectedByValidate) {
    TdConfig cfg;
    cfg.accounts.push_back(make_account("00001", "9999"));
    cfg.accounts.push_back(make_account("00002", "9999"));
    auto req =
        make_req(TdConfigOp::UpdateAccount, {{"account_id", "00002"}, {"account_name", "00001"}});
    apply_config_op(cfg, req);
    auto err = validate(cfg);
    ASSERT_TRUE(err.has_value());
    EXPECT_NE(err->find("conflict"), std::string::npos) << *err;
}

TEST(ApplyConfigOpTest, SetAccountEnabled) {
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    EXPECT_TRUE(cfg.accounts[0].enabled);  // 默认 true
    auto req = make_req(TdConfigOp::SetAccountEnabled, {{"account_id", "a1"}, {"enabled", false}});
    apply_config_op(cfg, req);
    EXPECT_FALSE(cfg.accounts[0].enabled);
}

TEST(ApplyConfigOpTest, SetAccountRiskControl) {
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    EXPECT_FALSE(cfg.accounts[0].risk_control_enabled);  // 默认 false
    auto req =
        make_req(TdConfigOp::SetAccountRiskControl, {{"account_id", "a1"}, {"enabled", true}});
    apply_config_op(cfg, req);
    EXPECT_TRUE(cfg.accounts[0].risk_control_enabled);
}

TEST(ApplyConfigOpTest, SetAccountEnabledUnknownIdLeavesAllAccountsUnchanged) {
    // 目标不存在时静默 no-op: 不得误改首个/任一账户
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    cfg.accounts.push_back(make_account("a2"));
    auto req =
        make_req(TdConfigOp::SetAccountEnabled, {{"account_id", "missing"}, {"enabled", false}});
    EXPECT_NO_THROW(apply_config_op(cfg, req));
    EXPECT_EQ(cfg.accounts.size(), 2u);
    EXPECT_TRUE(cfg.accounts[0].enabled);
    EXPECT_TRUE(cfg.accounts[1].enabled);
}

TEST(ApplyConfigOpTest, SetAccountRiskControlUnknownIdLeavesAllAccountsUnchanged) {
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    cfg.accounts.push_back(make_account("a2"));
    auto req =
        make_req(TdConfigOp::SetAccountRiskControl, {{"account_id", "missing"}, {"enabled", true}});
    EXPECT_NO_THROW(apply_config_op(cfg, req));
    EXPECT_EQ(cfg.accounts.size(), 2u);
    EXPECT_FALSE(cfg.accounts[0].risk_control_enabled);
    EXPECT_FALSE(cfg.accounts[1].risk_control_enabled);
}

// ============================================================================
// 风控开关的「输入 → 有效值」（#584 / ADR 0068 决策 9）
//
// 接线链：`AccountConfig::risk_control_enabled`（输入）→ `TradingRulesSnapshot`
// （`make_rules_snapshot` 用本函数取值）→ `ResolvedRules::risk_enabled`（拍平结果）→
// `RiskContext::enabled`（`check_order_risk` 的分支）。中间这一环在 `TdApi` 上、进不了
// 测试目标，所以映射必须抽成纯函数；其后两环分别由 `td_trading_rules_test`
// （`account_risk_enabled` → `ResolvedRules::risk_enabled`）与
// `td_place_order_validation_test`（快照开关 → 拦不拦单）覆盖。
// ============================================================================

TEST(EffectiveRiskEnabledTest, MapsAccountSwitchToEffectiveValue) {
    // AC「`risk_enabled` 与 `risk_control_enabled` 是「有效值」与「输入」的关系，不存在两个
    // 独立开关」：有效值只能由账户级输入导出，没有第二个来源。
    TdConfig cfg;
    cfg.accounts.push_back(make_account("on"));
    cfg.accounts.back().risk_control_enabled = true;
    cfg.accounts.push_back(make_account("off"));
    EXPECT_TRUE(effective_risk_enabled(cfg, "on"));
    EXPECT_FALSE(effective_risk_enabled(cfg, "off"));
    // 未配置的账户 / 空 id 一律 false（未配置即不开启，与默认值一致）。
    EXPECT_FALSE(effective_risk_enabled(cfg, "missing"));
    EXPECT_FALSE(effective_risk_enabled(cfg, ""));
}

TEST(EffectiveRiskEnabledTest, FollowsConfigOpWrites) {
    // 配置 op 是唯一写入路径：`SetAccountRiskControl` 之后有效值立即跟随（下一笔下单生效）。
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    ASSERT_FALSE(effective_risk_enabled(cfg, "a1"));
    apply_config_op(cfg, make_req(TdConfigOp::SetAccountRiskControl,
                                  {{"account_id", "a1"}, {"enabled", true}}));
    EXPECT_TRUE(effective_risk_enabled(cfg, "a1"));
    apply_config_op(cfg, make_req(TdConfigOp::SetAccountRiskControl,
                                  {{"account_id", "a1"}, {"enabled", false}}));
    EXPECT_FALSE(effective_risk_enabled(cfg, "a1"));
}

// ============================================================================
// 暂停交易（合规文档 5.5.1 条 / #586 / ADR 0070 决策 7）
//
// 三个判据（对应票面 AC）：
// 1. 账户级 bool 存在且**盘中可改** → `SetTradingPaused` 的 `requires_idle` 为 false
//    （见 RequiresIdleTest）、默认 false（暂停是异常态，不能让默认值把账户关进暂停里）；
// 2. `UpdateAccount` 字段级 merge 里也支持（REST §2.9.7 的前端路径走它）；
// 3. 「输入 → 有效值」的缺省方向与风控**相反**（找不到账户 = 暂停，fail-closed）。
// 拦截行为本身（只拦报单、不拦撤单）由 `td_place_order_validation_test` 的会话级用例覆盖。
// ============================================================================

TEST(ApplyConfigOpTest, SetTradingPausedTogglesAccountFlag) {
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    // 默认 false：暂停是异常态，新账户不该一上来就拒单。
    ASSERT_FALSE(cfg.accounts[0].trading_paused);
    apply_config_op(
        cfg, make_req(TdConfigOp::SetTradingPaused, {{"account_id", "a1"}, {"paused", true}}));
    EXPECT_TRUE(cfg.accounts[0].trading_paused);
    apply_config_op(
        cfg, make_req(TdConfigOp::SetTradingPaused, {{"account_id", "a1"}, {"paused", false}}));
    EXPECT_FALSE(cfg.accounts[0].trading_paused);
}

TEST(ApplyConfigOpTest, SetTradingPausedUnknownIdIsRejectedAndLeavesConfigUnchanged) {
    // 契约 td-config §7：op 目标不存在属校验失败。停不到目标却不报错，用户会以为账户已
    // 暂停——对一个**应急止损**开关，这个方向的静默失败比拒绝更危险。
    //
    // （与同族 `SetAccountEnabled` 的宽松口径不同，见实现处注释：新 op 照契约把两个字段都
    // 当必填，旧 op 的静默 no-op 是既有行为，不在本票改动范围。）
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    cfg.accounts.push_back(make_account("a2"));
    cfg.accounts[0].trading_paused = true;
    auto req =
        make_req(TdConfigOp::SetTradingPaused, {{"account_id", "missing"}, {"paused", false}});
    EXPECT_THROW(apply_config_op(cfg, req), std::invalid_argument);
    EXPECT_EQ(cfg.accounts.size(), 2u);
    EXPECT_TRUE(cfg.accounts[0].trading_paused);  // 未被误改
    EXPECT_FALSE(cfg.accounts[1].trading_paused);
}

TEST(ApplyConfigOpTest, SetTradingPausedMissingPausedIsRejected) {
    // `paused` 是必填（契约 §2.1 的 `paused`*）。缺它时**不得**静默 no-op：调用方会以为
    // 发出去的请求生效了，而去事实是账户的暂停态一点没变（`SetProductRules` 拒绝静默缺参的
    // 同一条理由）。也**不得**静默当成「恢复交易」——那会在应急时反向执行。
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    cfg.accounts[0].trading_paused = true;
    auto req = make_req(TdConfigOp::SetTradingPaused, {{"account_id", "a1"}});
    EXPECT_THROW(apply_config_op(cfg, req), std::invalid_argument);
    EXPECT_TRUE(cfg.accounts[0].trading_paused) << "a rejected op must not change state";
}

TEST(ApplyConfigOpTest, SetTradingPausedMissingAccountIdIsRejected) {
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    auto req = make_req(TdConfigOp::SetTradingPaused, {{"paused", true}});
    EXPECT_THROW(apply_config_op(cfg, req), std::invalid_argument);
    EXPECT_FALSE(cfg.accounts[0].trading_paused);
}

TEST(ApplyConfigOpTest, UpdateAccountMergesTradingPaused) {
    // REST §2.9.7 的前端路径是 `UpdateAccount`（body 是它的 params 子集），不是
    // `SetTradingPaused` op。两条路径都必须能改暂停开关，否则「前端点了没生效」。
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    ASSERT_FALSE(cfg.accounts[0].trading_paused);
    apply_config_op(
        cfg, make_req(TdConfigOp::UpdateAccount, {{"account_id", "a1"}, {"trading_paused", true}}));
    EXPECT_TRUE(cfg.accounts[0].trading_paused);
    // 字段级 merge：没带 trading_paused 的 UpdateAccount 不得把它清成 false。
    apply_config_op(
        cfg, make_req(TdConfigOp::UpdateAccount, {{"account_id", "a1"}, {"account_name", "改名"}}));
    EXPECT_TRUE(cfg.accounts[0].trading_paused);
}

TEST(ApplyConfigOpTest, AddAccountDefaultsTradingPausedFalse) {
    // `AddAccount` 选填：缺省 false（与 `enabled` 缺省 true 不同——暂停是异常态）。
    TdConfig cfg;
    apply_config_op(cfg, make_req(TdConfigOp::AddAccount, {{"account_id", "a1"}}));
    ASSERT_EQ(cfg.accounts.size(), 1u);
    EXPECT_FALSE(cfg.accounts[0].trading_paused);
    // 显式给了就生效（导入配置时恢复暂停态）。
    apply_config_op(
        cfg, make_req(TdConfigOp::AddAccount, {{"account_id", "a2"}, {"trading_paused", true}}));
    ASSERT_EQ(cfg.accounts.size(), 2u);
    EXPECT_TRUE(cfg.accounts[1].trading_paused);
}

TEST(EffectiveTradingPausedTest, MissingAccountIsPausedFailClosed) {
    // **缺省方向与 effective_risk_enabled 相反**（实现处的注释说明了理由）：暂停是应急止损，
    // 状态不明时假定「未暂停」会把本该拦下的单发出去——那是本能力唯一不可接受的失败方向。
    // 风控的 false 是安全的中性值（找不到账户说明这条委托本来就会被更早的归属路由拦掉）。
    TdConfig cfg;
    cfg.accounts.push_back(make_account("on"));
    cfg.accounts.back().trading_paused = true;
    cfg.accounts.push_back(make_account("off"));
    EXPECT_TRUE(effective_trading_paused(cfg, "on"));
    EXPECT_FALSE(effective_trading_paused(cfg, "off"));
    EXPECT_TRUE(effective_trading_paused(cfg, "missing"));
    EXPECT_TRUE(effective_trading_paused(cfg, ""));
}

TEST(EffectiveTradingPausedTest, FollowsConfigOpWrites) {
    // 配置 op 是唯一写入路径：改完立即对下一笔下单生效（盘中可改）。
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    ASSERT_FALSE(effective_trading_paused(cfg, "a1"));
    apply_config_op(
        cfg, make_req(TdConfigOp::SetTradingPaused, {{"account_id", "a1"}, {"paused", true}}));
    EXPECT_TRUE(effective_trading_paused(cfg, "a1"));
    apply_config_op(
        cfg, make_req(TdConfigOp::SetTradingPaused, {{"account_id", "a1"}, {"paused", false}}));
    EXPECT_FALSE(effective_trading_paused(cfg, "a1"));
}

// #624 / ADR 0071 决策 5：`sync_instruments` 是账户级通用层字段（契约 td-config §2.2），
// 默认 false。三条写路径都要能改它：AddAccount / UpdateAccount（REST 走这条）/ 文件加载。

TEST(ApplyConfigOpTest, AddAccountDefaultsSyncInstrumentsFalse) {
    // 默认 false = 不落库。多账户共享 PersistWriter 时全开会让同一合约被写 N 遍。
    TdConfig cfg;
    apply_config_op(cfg, make_req(TdConfigOp::AddAccount, {{"account_id", "a1"}}));
    ASSERT_EQ(cfg.accounts.size(), 1u);
    EXPECT_FALSE(cfg.accounts[0].sync_instruments);
    // 显式给了就生效（导入配置时恢复落库账户）。
    apply_config_op(
        cfg, make_req(TdConfigOp::AddAccount, {{"account_id", "a2"}, {"sync_instruments", true}}));
    ASSERT_EQ(cfg.accounts.size(), 2u);
    EXPECT_TRUE(cfg.accounts[1].sync_instruments);
}

TEST(ApplyConfigOpTest, UpdateAccountMergesSyncInstruments) {
    // REST 契约的写路径是 `UpdateAccount`（body 是它的 params 子集），不是独立 op。
    // 字段级 merge：缺失保留旧值（与 trading_paused 同款）。
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    ASSERT_FALSE(cfg.accounts[0].sync_instruments);
    apply_config_op(cfg, make_req(TdConfigOp::UpdateAccount,
                                  {{"account_id", "a1"}, {"sync_instruments", true}}));
    EXPECT_TRUE(cfg.accounts[0].sync_instruments);
    // 不带该字段的 UpdateAccount 不得把它清成 false。
    apply_config_op(
        cfg, make_req(TdConfigOp::UpdateAccount, {{"account_id", "a1"}, {"account_name", "改名"}}));
    EXPECT_TRUE(cfg.accounts[0].sync_instruments);
}

TEST(ApplyConfigOpTest, SyncInstrumentsDoesNotRequireIdle) {
    // 它只决定**下一次登录**是否落库（本会话装载已经开始，改它不回溯），不是连接参数，
    // 因此不要求 Idle——否则「先登出再改」这条无谓的约束会挡住配置调整。
    //
    // **对照组**：同一 op 带**非空 ext** 时必须要求 Idle（契约 §2.1 状态保护）。没有这条
    // 对照，`requires_idle` 恒返回 false 的实现也会让本用例全绿（`docs/unit-test-standard.md`
    // §1.1 的失效形态）——而对 `AddAccount` 断言恒真，因为它整条分支不看 params。
    EXPECT_FALSE(requires_idle(TdConfigOp::UpdateAccount, {{"sync_instruments", true}}))
        << "a generic-layer field must not demand Idle";
    EXPECT_TRUE(requires_idle(TdConfigOp::UpdateAccount, {{"ext", {{"broker_id", "9999"}}}}))
        << "control group: connection params still demand Idle";
}

// 契约 auto-login 迁移完成: AddSchedule/RemoveSchedule/SetAutoLogin op 已移除,
// 排程单一真相源为 SET/RTN_AUTO_LOGIN 帧 (见 td_api_scheduled.cpp / auto_login_config_)
// ADR 0065: SetAccountCurrency op 已删除——账户币种不属平台配置，无该 op 可测。

// 契约 td-config §2.1：进程级柜台特有配置改用 SetExt（旧 SetLockMode 已删除，不留双实现）
TEST(ApplyConfigOpTest, SetExtIgnoresRemovedLockModeKey) {
    // ADR 0068 决策 10 / #584：`enable_lock_mode` 已删除，它的 Lock 语义由 AUTO 顺序表尾部
    // 的 Open 唯一表达。旧前端 / 旧脚本仍可能带这个键——按总则 §8「未知字段忽略」处理：
    // 不抛、不生效，且**不得**重新出现在上报 payload 里。
    TdConfig cfg;
    auto req = make_req(TdConfigOp::SetExt, {{"ext", {{"enable_lock_mode", false}}}});
    EXPECT_NO_THROW(apply_config_op(cfg, req));
    EXPECT_FALSE(cfg.to_safe_json()["ext"].contains("enable_lock_mode"));
}

TEST(ApplyConfigOpTest, SetExtMissingFieldKeepsOld) {
    // 契约 §2.1 SetExt：缺失字段保留旧值（字段级补丁）
    TdConfig cfg;
    cfg.ext.rules.max_order_volume = 7;
    auto req = make_req(TdConfigOp::SetExt, {{"ext", nlohmann::json::object()}});
    EXPECT_NO_THROW(apply_config_op(cfg, req));
    ASSERT_TRUE(cfg.ext.rules.max_order_volume.has_value());
    EXPECT_EQ(*cfg.ext.rules.max_order_volume, 7);
}

TEST(ApplyConfigOpTest, SetExtNoExtParamIsNoOp) {
    // 空 patch（总则 §8）：无操作、不抛
    TdConfig cfg;
    cfg.ext.rules.max_order_volume = 7;
    auto req = make_req(TdConfigOp::SetExt, nlohmann::json::object());
    EXPECT_NO_THROW(apply_config_op(cfg, req));
    ASSERT_TRUE(cfg.ext.rules.max_order_volume.has_value());
    EXPECT_EQ(*cfg.ext.rules.max_order_volume, 7);
}

TEST(ApplyConfigOpTest, SetQryMinInterval) {
    TdConfig cfg;
    auto req = make_req(TdConfigOp::SetQryIntervals, {{"qry_min_interval_ms", 900}});
    apply_config_op(cfg, req);
    EXPECT_EQ(cfg.qry_min_interval_ms, 900);
}

TEST(ApplyConfigOpTest, SetQryIntervalsZeroThrows) {
    // 关键决策: int_val 越界 (<=0) 抛 std::invalid_argument
    TdConfig cfg;
    auto req = make_req(TdConfigOp::SetQryIntervals, {{"qry_min_interval_ms", 0}});
    EXPECT_THROW(apply_config_op(cfg, req), std::invalid_argument);
}

TEST(ApplyConfigOpTest, SetQryIntervalsMissingFieldKeepsOldValue) {
    // 部分更新: params 不含该字段时保留旧值, 不抛异常
    TdConfig cfg;
    cfg.qry_min_interval_ms = 1200;
    auto req = make_req(TdConfigOp::SetQryIntervals, nlohmann::json::object());
    EXPECT_NO_THROW(apply_config_op(cfg, req));
    EXPECT_EQ(cfg.qry_min_interval_ms, 1200);
}

// ============================================================================
// find_current_account_in
// ============================================================================

TEST(FindCurrentAccountTest, FoundReturnsPointer) {
    std::vector<AccountConfig> accts = {make_account("a1"), make_account("a2"), make_account("a3")};
    auto* found = find_current_account_in(accts, "a2");
    ASSERT_NE(found, nullptr);
    EXPECT_EQ(found->account_id, "a2");
}

TEST(FindCurrentAccountTest, NotFoundReturnsNull) {
    std::vector<AccountConfig> accts = {make_account("a1")};
    EXPECT_EQ(find_current_account_in(accts, "nonexistent"), nullptr);
}

TEST(FindCurrentAccountTest, EmptyIdReturnsNull) {
    std::vector<AccountConfig> accts = {make_account("a1")};
    EXPECT_EQ(find_current_account_in(accts, ""), nullptr);
}

TEST(FindCurrentAccountTest, EmptyListReturnsNull) {
    std::vector<AccountConfig> accts;
    EXPECT_EQ(find_current_account_in(accts, "a1"), nullptr);
}

// ============================================================================
// find_account_in (TdConfig 接受版本, 委托给 find_current_account_in)
// ============================================================================

TEST(FindAccountInTest, FoundReturnsPointer) {
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    cfg.accounts.push_back(make_account("a2"));
    auto* found = find_account_in(cfg, "a2");
    ASSERT_NE(found, nullptr);
    EXPECT_EQ(found->account_id, "a2");
}

TEST(FindAccountInTest, NotFoundReturnsNull) {
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    EXPECT_EQ(find_account_in(cfg, "nonexistent"), nullptr);
}

TEST(FindAccountInTest, EmptyIdReturnsNull) {
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    EXPECT_EQ(find_account_in(cfg, ""), nullptr);
}

TEST(FindAccountInTest, EmptyAccountsReturnsNull) {
    TdConfig cfg;
    EXPECT_EQ(find_account_in(cfg, "a1"), nullptr);
}

// ============================================================================
// 三层交易规则 op（#579 / ADR 0068 决策 11 / 契约 td-config §2.1）
// ============================================================================

TEST(ApplyConfigOpTest, SetExtPatchesGlobalRules) {
    TdConfig cfg;
    apply_config_op(cfg,
                    make_req(TdConfigOp::SetExt,
                             {{"ext",
                               {{"rules",
                                 {{"auto_sequence", nlohmann::json::array({"CloseToday", "Open"})},
                                  {"max_order_volume", 7}}}}}}));
    ASSERT_TRUE(cfg.ext.rules.auto_sequence.has_value());
    EXPECT_EQ(*cfg.ext.rules.auto_sequence,
              (std::vector<dztrader::PositionEffect>{dztrader::PositionEffect::CloseToday,
                                                     dztrader::PositionEffect::Open}));
    EXPECT_EQ(*cfg.ext.rules.max_order_volume, 7);

    // 字段级补丁：只写一个字段时其余字段保留（缺失 = 保留旧值）。
    apply_config_op(
        cfg, make_req(TdConfigOp::SetExt, {{"ext", {{"rules", {{"max_order_volume", 9}}}}}}));
    EXPECT_EQ(*cfg.ext.rules.max_order_volume, 9);
    ASSERT_TRUE(cfg.ext.rules.auto_sequence.has_value())
        << "a partial rules patch must not clear the fields it does not mention";

    // null = 清除本层该字段的覆盖（回到继承）。
    apply_config_op(
        cfg, make_req(TdConfigOp::SetExt, {{"ext", {{"rules", {{"max_order_volume", nullptr}}}}}}));
    EXPECT_FALSE(cfg.ext.rules.max_order_volume.has_value());
    EXPECT_TRUE(cfg.ext.rules.auto_sequence.has_value());

    // ext.rules = null = 清空全局层。
    apply_config_op(cfg, make_req(TdConfigOp::SetExt, {{"ext", {{"rules", nullptr}}}}));
    EXPECT_TRUE(cfg.ext.rules.empty());
}

TEST(ApplyConfigOpTest, SetExtRejectsNonObjectExt) {
    TdConfig cfg;
    EXPECT_THROW(apply_config_op(cfg, make_req(TdConfigOp::SetExt, {{"ext", "oops"}})),
                 std::invalid_argument);
}

TEST(ApplyConfigOpTest, SetProductRulesPatchesOnlyThatProduct) {
    TdConfig cfg;
    apply_config_op(cfg, make_req(TdConfigOp::SetProductRules,
                                  {{"product_id", "IF"}, {"rules", {{"max_order_volume", 3}}}}));
    apply_config_op(cfg, make_req(TdConfigOp::SetProductRules,
                                  {{"product_id", "rb"}, {"rules", {{"max_order_value", 1e6}}}}));
    ASSERT_EQ(cfg.product_rules.size(), 2u);
    EXPECT_EQ(*cfg.product_rules.at("IF").max_order_volume, 3);
    EXPECT_DOUBLE_EQ(*cfg.product_rules.at("rb").max_order_value, 1'000'000.0);
    EXPECT_FALSE(cfg.product_rules.at("IF").max_order_value.has_value());

    // 同品种再补一项：其余字段保留，不重建整条。
    apply_config_op(cfg, make_req(TdConfigOp::SetProductRules,
                                  {{"product_id", "IF"}, {"rules", {{"max_order_value", 5e6}}}}));
    EXPECT_EQ(*cfg.product_rules.at("IF").max_order_volume, 3);
    EXPECT_DOUBLE_EQ(*cfg.product_rules.at("IF").max_order_value, 5'000'000.0);

    // rules:null = 删除该层条目（否则一旦配了覆盖就永远撤不掉）。
    apply_config_op(
        cfg, make_req(TdConfigOp::SetProductRules, {{"product_id", "IF"}, {"rules", nullptr}}));
    EXPECT_EQ(cfg.product_rules.count("IF"), 0u);
    EXPECT_EQ(cfg.product_rules.size(), 1u);
}

TEST(ApplyConfigOpTest, SetProductRulesClearingAllFieldsRemovesEntry) {
    TdConfig cfg;
    apply_config_op(cfg, make_req(TdConfigOp::SetProductRules,
                                  {{"product_id", "IF"}, {"rules", {{"max_order_volume", 3}}}}));
    apply_config_op(cfg,
                    make_req(TdConfigOp::SetProductRules,
                             {{"product_id", "IF"}, {"rules", {{"max_order_volume", nullptr}}}}));
    EXPECT_TRUE(cfg.product_rules.empty())
        << "a layer whose every field reverted to inheritance equals 'not configured'";
}

TEST(ApplyConfigOpTest, SetInstrumentRulesIsIndependentOfProductLayer) {
    TdConfig cfg;
    apply_config_op(cfg, make_req(TdConfigOp::SetProductRules,
                                  {{"product_id", "IF"}, {"rules", {{"max_order_volume", 3}}}}));
    apply_config_op(cfg,
                    make_req(TdConfigOp::SetInstrumentRules,
                             {{"instrument_id", "IF2606"}, {"rules", {{"max_order_volume", 1}}}}));
    ASSERT_EQ(cfg.product_rules.size(), 1u);
    ASSERT_EQ(cfg.instrument_rules.size(), 1u);
    EXPECT_EQ(*cfg.instrument_rules.at("IF2606").max_order_volume, 1);
    EXPECT_EQ(*cfg.product_rules.at("IF").max_order_volume, 3);
}

TEST(ApplyConfigOpTest, RulesOpsRejectMalformedParams) {
    TdConfig cfg;
    // 缺 key
    EXPECT_THROW(apply_config_op(cfg, make_req(TdConfigOp::SetProductRules,
                                               {{"rules", {{"max_order_volume", 1}}}})),
                 std::invalid_argument);
    // 缺 rules（既不是 patch 也不是清除，无法表达任何意图）
    EXPECT_THROW(apply_config_op(
                     cfg, make_req(TdConfigOp::SetInstrumentRules, {{"instrument_id", "IF2606"}})),
                 std::invalid_argument);
    // rules 非对象非 null
    EXPECT_THROW(apply_config_op(cfg, make_req(TdConfigOp::SetProductRules,
                                               {{"product_id", "IF"}, {"rules", 5}})),
                 std::invalid_argument);
    // 未知顺序表元素名
    EXPECT_THROW(
        apply_config_op(
            cfg, make_req(TdConfigOp::SetProductRules,
                          {{"product_id", "IF"},
                           {"rules", {{"auto_sequence", nlohmann::json::array({"Lock"})}}}})),
        std::invalid_argument);
    EXPECT_TRUE(cfg.product_rules.empty()) << "a rejected op must not leave a half-written layer";
}

// ============================================================================
// requires_idle（契约 td-config §2.1 状态保护）
// ============================================================================

/// 契约 td-config §2.1：`RemoveAccount` 不受状态保护——有活跃会话时照样删除，
/// 由编排层销毁会话并推 Offline（ADR 0045 决策 5），不得要求用户先登出。
TEST(RequiresIdleTest, RemoveAccountDoesNotRequireIdle) {
    EXPECT_FALSE(requires_idle(TdConfigOp::RemoveAccount, nlohmann::json::object()));
}

/// ADR 0056 决策 3：只改 account_name 等通用层字段时任意会话状态可改（不要求 Idle）。
TEST(RequiresIdleTest, UpdateAccountCommonFieldsOnlyDoesNotRequireIdle) {
    EXPECT_FALSE(
        requires_idle(TdConfigOp::UpdateAccount, {{"account_id", "a1"}, {"account_name", "改名"}}));
    EXPECT_FALSE(
        requires_idle(TdConfigOp::UpdateAccount, {{"account_id", "a1"}, {"enabled", false}}));
    EXPECT_FALSE(requires_idle(TdConfigOp::UpdateAccount,
                               {{"account_id", "a1"}, {"ext", nlohmann::json::object()}}));
}

/// 触及连接参数（`ext` 内任何键）时要求 Idle（连接参数不可热改）。
TEST(RequiresIdleTest, UpdateAccountTouchingExtRequiresIdle) {
    EXPECT_TRUE(requires_idle(TdConfigOp::UpdateAccount,
                              {{"account_id", "a1"}, {"ext", {{"password", "x"}}}}));
    EXPECT_TRUE(requires_idle(TdConfigOp::UpdateAccount,
                              {{"account_id", "a1"}, {"ext", {{"broker_id", "9999"}}}}));
}

/// `ext` 类型非法（非对象）按「触及连接参数」保守处理——真正的类型错误由 apply_config_op 报出，
/// 但状态保护必须先按最严处理，不能因解码失败前的形状问题放过热改连接参数。
TEST(RequiresIdleTest, UpdateAccountNonObjectExtRequiresIdle) {
    EXPECT_TRUE(
        requires_idle(TdConfigOp::UpdateAccount, {{"account_id", "a1"}, {"ext", "not-an-object"}}));
    EXPECT_TRUE(requires_idle(TdConfigOp::UpdateAccount, {{"account_id", "a1"}, {"ext", nullptr}}));
}

TEST(RequiresIdleTest, OtherOpsDoNotRequireIdle) {
    EXPECT_FALSE(requires_idle(TdConfigOp::AddAccount, nlohmann::json::object()));
    // 契约 auto-login 迁移完成: AddSchedule/RemoveSchedule/SetAutoLogin 已从枚举移除
    EXPECT_FALSE(requires_idle(TdConfigOp::SetExt, nlohmann::json::object()));
    EXPECT_FALSE(requires_idle(TdConfigOp::SetQryIntervals, nlohmann::json::object()));
    EXPECT_FALSE(requires_idle(TdConfigOp::SetAccountEnabled, nlohmann::json::object()));
    EXPECT_FALSE(requires_idle(TdConfigOp::SetAccountRiskControl, nlohmann::json::object()));
    // 暂停交易（#586 / 契约 td-config §2.1）：只改一个 bool，不碰连接参数 → 盘中可改。
    // 这条 AC（「账户级暂停开关存在，盘中可改」）的机械判据就在这里：把它放进
    // requires_idle 的 true 分支会让暂停在会话活跃时被拒——而那恰好是应急时唯一的使用场景。
    EXPECT_FALSE(requires_idle(TdConfigOp::SetTradingPaused, nlohmann::json::object()));
    // 三层规则 op 属盘中可改（ADR 0068 决策 13：只管下一笔下单，不碰连接参数）。
    EXPECT_FALSE(requires_idle(TdConfigOp::SetProductRules, nlohmann::json::object()));
    EXPECT_FALSE(requires_idle(TdConfigOp::SetInstrumentRules, nlohmann::json::object()));
}

}  // namespace
}  // namespace dztrader::ctp

namespace dztrader::ctp {

// ============================================================================
// parse_td_refresh_req（契约 td-refresh §校验 / #459）
// ============================================================================

TEST(ParseTdRefreshReqTest, ValidPayload) {
    TdRefreshReq req;
    std::string error;
    ASSERT_TRUE(parse_td_refresh_req(R"({"account_id":"acc_a","request_id":42})", &req, &error))
        << error;
    EXPECT_EQ(req.account_id, "acc_a");
    EXPECT_EQ(req.request_id, 42);
}

TEST(ParseTdRefreshReqTest, MissingRequestIdDefaultsToZero) {
    TdRefreshReq req;
    std::string error;
    ASSERT_TRUE(parse_td_refresh_req(R"({"account_id":"acc_a"})", &req, &error)) << error;
    EXPECT_EQ(req.request_id, 0);
}

TEST(ParseTdRefreshReqTest, UnknownFieldsIgnoredPerGeneralRule) {
    TdRefreshReq req;
    std::string error;
    ASSERT_TRUE(parse_td_refresh_req(R"({"account_id":"acc_a","extra":true})", &req, &error))
        << error;
}

TEST(ParseTdRefreshReqTest, RejectsInvalidJson) {
    TdRefreshReq req;
    std::string error;
    EXPECT_FALSE(parse_td_refresh_req("{not-json", &req, &error));
    EXPECT_EQ(error, "invalid_json");
}

TEST(ParseTdRefreshReqTest, RejectsNonObjectPayload) {
    TdRefreshReq req;
    std::string error;
    EXPECT_FALSE(parse_td_refresh_req("[1,2,3]", &req, &error));
    EXPECT_EQ(error, "payload_not_object");
}

TEST(ParseTdRefreshReqTest, RejectsMissingOrEmptyOrNonStringAccountId) {
    TdRefreshReq req;
    std::string error;
    EXPECT_FALSE(parse_td_refresh_req(R"({})", &req, &error));
    EXPECT_EQ(error, "invalid_account_id");
    EXPECT_FALSE(parse_td_refresh_req(R"({"account_id":""})", &req, &error));
    EXPECT_EQ(error, "invalid_account_id");
    EXPECT_FALSE(parse_td_refresh_req(R"({"account_id":123})", &req, &error));
    EXPECT_EQ(error, "invalid_account_id");
}

TEST(ParseTdRefreshReqTest, RejectsNonIntegerRequestId) {
    // 契约 td-refresh §校验：request_id 非整数 → 整帧忽略，不得静默当 0 受理。
    TdRefreshReq req;
    std::string error;
    EXPECT_FALSE(parse_td_refresh_req(R"({"account_id":"acc_a","request_id":"x"})", &req, &error));
    EXPECT_EQ(error, "invalid_request_id");
}

// ============================================================================
// parse_td_password_update_req（契约 td-account-ops「修改密码」/ #931）
// ============================================================================

namespace {

nlohmann::json make_password_update_json() {
    return nlohmann::json{{"account_id", "acc1"},
                          {"password_type", "U"},
                          {"old_password", "old-secret"},
                          {"new_password", "new-secret"},
                          {"request_id", 7}};
}

std::string dump_password_update(const nlohmann::json& j) { return j.dump(); }

}  // namespace

TEST(ParseTdPasswordUpdateReqTest, ValidUserPasswordPayload) {
    TdPasswordUpdateReq req;
    std::string error;
    ASSERT_TRUE(parse_td_password_update_req(
        R"({"account_id":"acc1","password_type":"U","old_password":"old","new_password":"new","request_id":42})",
        &req, &error))
        << error;
    EXPECT_EQ(req.account_id, "acc1");
    EXPECT_EQ(req.password_type, "U");
    EXPECT_EQ(req.old_password, "old");
    EXPECT_EQ(req.new_password, "new");
    EXPECT_EQ(req.currency_id, "");
    EXPECT_EQ(req.request_id, 42);
}

TEST(ParseTdPasswordUpdateReqTest, ValidTradingPasswordWithCurrency) {
    TdPasswordUpdateReq req;
    std::string error;
    ASSERT_TRUE(parse_td_password_update_req(
        R"({"account_id":"acc1","password_type":"A","old_password":"old","new_password":"new","currency_id":"CNY","request_id":2147483647})",
        &req, &error))
        << error;
    EXPECT_EQ(req.password_type, "A");
    EXPECT_EQ(req.currency_id, "CNY");
    EXPECT_EQ(req.request_id, 2147483647);
}

TEST(ParseTdPasswordUpdateReqTest, UserPasswordIgnoresCurrencyField) {
    // 契约 td-account-ops：currency_id 在 U 时忽略（缺省 / 字符串 / 非字符串均不影响解析）。
    for (const auto& currency : {nlohmann::json("USD"), nlohmann::json(""), nlohmann::json(123),
                                 nlohmann::json(nullptr), nlohmann::json::object()}) {
        auto j = make_password_update_json();
        j["currency_id"] = currency;
        TdPasswordUpdateReq req;
        std::string error;
        ASSERT_TRUE(parse_td_password_update_req(dump_password_update(j), &req, &error))
            << "currency=" << currency.dump() << " error=" << error;
        EXPECT_EQ(req.currency_id, "");
    }
}

TEST(ParseTdPasswordUpdateReqTest, AccountIdBoundsAndTypes) {
    TdPasswordUpdateReq req;
    std::string error;
    // 12 字节接受（InvestorID[13] 上限），13 字节拒绝且不截断。
    auto ok = make_password_update_json();
    ok["account_id"] = "123456789012";
    ASSERT_TRUE(parse_td_password_update_req(dump_password_update(ok), &req, &error)) << error;
    EXPECT_EQ(req.account_id, "123456789012");

    auto too_long = make_password_update_json();
    too_long["account_id"] = "1234567890123";
    EXPECT_FALSE(parse_td_password_update_req(dump_password_update(too_long), &req, &error));
    EXPECT_EQ(error, "invalid_account_id");

    for (const auto& bad :
         {nlohmann::json(""), nlohmann::json(123), nlohmann::json(nullptr), nlohmann::json(true)}) {
        auto j = make_password_update_json();
        j["account_id"] = bad;
        EXPECT_FALSE(parse_td_password_update_req(dump_password_update(j), &req, &error));
        EXPECT_EQ(error, "invalid_account_id");
    }
    auto missing = make_password_update_json();
    missing.erase("account_id");
    EXPECT_FALSE(parse_td_password_update_req(dump_password_update(missing), &req, &error));
    EXPECT_EQ(error, "invalid_account_id");
}

TEST(ParseTdPasswordUpdateReqTest, PasswordTypeValidation) {
    TdPasswordUpdateReq req;
    std::string error;
    for (const auto& bad :
         {nlohmann::json(""), nlohmann::json("X"), nlohmann::json("u"), nlohmann::json("a"),
          nlohmann::json(1), nlohmann::json(nullptr), nlohmann::json(true)}) {
        auto j = make_password_update_json();
        j["password_type"] = bad;
        EXPECT_FALSE(parse_td_password_update_req(dump_password_update(j), &req, &error));
        EXPECT_EQ(error, "invalid_password_type");
    }
    auto missing = make_password_update_json();
    missing.erase("password_type");
    EXPECT_FALSE(parse_td_password_update_req(dump_password_update(missing), &req, &error));
    EXPECT_EQ(error, "invalid_password_type");
}

TEST(ParseTdPasswordUpdateReqTest, OldAndNewPasswordLengthAndTypeRejection) {
    TdPasswordUpdateReq req;
    std::string error;
    // 40 字节接受（PasswordType[41] 上限），41 字节拒绝（不静默截断）。
    const std::string max40(40, 'P');
    auto ok = make_password_update_json();
    ok["old_password"] = max40;
    ok["new_password"] = max40;
    ASSERT_TRUE(parse_td_password_update_req(dump_password_update(ok), &req, &error)) << error;
    EXPECT_EQ(req.old_password, max40);
    EXPECT_EQ(req.new_password, max40);

    const std::string len41(41, 'Q');
    auto long_old = make_password_update_json();
    long_old["old_password"] = len41;
    EXPECT_FALSE(parse_td_password_update_req(dump_password_update(long_old), &req, &error));
    EXPECT_EQ(error, "invalid_old_password");
    EXPECT_EQ(error.find("QQQQ"), std::string::npos) << "error must not echo password value";

    auto long_new = make_password_update_json();
    long_new["new_password"] = len41;
    EXPECT_FALSE(parse_td_password_update_req(dump_password_update(long_new), &req, &error));
    EXPECT_EQ(error, "invalid_new_password");
    EXPECT_EQ(error.find("QQQQ"), std::string::npos) << "error must not echo password value";

    for (const char* key : {"old_password", "new_password"}) {
        const bool is_old = std::string_view(key) == "old_password";
        const std::string expected = is_old ? "invalid_old_password" : "invalid_new_password";
        for (const auto& bad : {nlohmann::json(""), nlohmann::json(123), nlohmann::json(nullptr),
                                nlohmann::json(false)}) {
            auto j = make_password_update_json();
            j[key] = bad;
            EXPECT_FALSE(parse_td_password_update_req(dump_password_update(j), &req, &error));
            EXPECT_EQ(error, expected);
        }
        auto missing = make_password_update_json();
        missing.erase(key);
        EXPECT_FALSE(parse_td_password_update_req(dump_password_update(missing), &req, &error));
        EXPECT_EQ(error, expected);
    }
}

TEST(ParseTdPasswordUpdateReqTest, RequestIdMustBePositiveJsonInteger) {
    TdPasswordUpdateReq req;
    std::string error;
    for (const auto& bad : {nlohmann::json(0), nlohmann::json(-1), nlohmann::json(-2147483648),
                            nlohmann::json(2147483648LL), nlohmann::json(42.0), nlohmann::json(1.5),
                            nlohmann::json("42"), nlohmann::json(true), nlohmann::json(false),
                            nlohmann::json(nullptr)}) {
        auto j = make_password_update_json();
        j["request_id"] = bad;
        EXPECT_FALSE(parse_td_password_update_req(dump_password_update(j), &req, &error))
            << "request_id=" << bad.dump();
        EXPECT_EQ(error, "invalid_request_id");
    }
    auto missing = make_password_update_json();
    missing.erase("request_id");
    EXPECT_FALSE(parse_td_password_update_req(dump_password_update(missing), &req, &error));
    EXPECT_EQ(error, "invalid_request_id");
    // 巨大无符号整数（> INT64_MAX）不得触发 get<int64_t> 异常，按非法 request_id 拒绝。
    const std::string huge =
        R"({"account_id":"acc1","password_type":"U","old_password":"o","new_password":"n","request_id":18446744073709551615})";
    EXPECT_FALSE(parse_td_password_update_req(huge, &req, &error));
    EXPECT_EQ(error, "invalid_request_id");

    auto one = make_password_update_json();
    one["request_id"] = 1;
    ASSERT_TRUE(parse_td_password_update_req(dump_password_update(one), &req, &error)) << error;
    EXPECT_EQ(req.request_id, 1);
}

TEST(ParseTdPasswordUpdateReqTest, TradingPasswordRequiresCurrency) {
    TdPasswordUpdateReq req;
    std::string error;
    auto base = make_password_update_json();
    base["password_type"] = "A";
    for (const auto& bad : {nlohmann::json(""), nlohmann::json("CNYY"), nlohmann::json(123),
                            nlohmann::json(nullptr), nlohmann::json(true)}) {
        auto j = base;
        j["currency_id"] = bad;
        EXPECT_FALSE(parse_td_password_update_req(dump_password_update(j), &req, &error))
            << "currency=" << bad.dump();
        EXPECT_EQ(error, "invalid_currency_id");
    }
    auto missing = base;
    EXPECT_FALSE(parse_td_password_update_req(dump_password_update(missing), &req, &error));
    EXPECT_EQ(error, "invalid_currency_id");
    auto usd = base;
    usd["currency_id"] = "USD";
    ASSERT_TRUE(parse_td_password_update_req(dump_password_update(usd), &req, &error)) << error;
    EXPECT_EQ(req.currency_id, "USD");
}

TEST(ParseTdPasswordUpdateReqTest, UnknownFieldsIgnoredAndInvalidShapesRejected) {
    TdPasswordUpdateReq req;
    std::string error;
    auto with_extra = make_password_update_json();
    with_extra["extra"] = nlohmann::json::object({{"nested", true}});
    ASSERT_TRUE(parse_td_password_update_req(dump_password_update(with_extra), &req, &error))
        << error;

    EXPECT_FALSE(parse_td_password_update_req("{not-json", &req, &error));
    EXPECT_EQ(error, "invalid_json");
    for (const char* payload : {"null", "[]", "\"text\"", "123", "true"}) {
        EXPECT_FALSE(parse_td_password_update_req(payload, &req, &error)) << payload;
        EXPECT_EQ(error, "payload_not_object") << payload;
    }
    EXPECT_FALSE(parse_td_password_update_req(
        R"({"account_id":"acc1","password_type":"U","old_password":"o","new_password":"n","request_id":9})",
        nullptr, &error));
    EXPECT_EQ(error, "null_output");
}

// ============================================================================
// session_should_be_reaped: 连接超时后会话是否应被拆除 (#495 / ADR 0059 决策 7)
//
// 这条判据决定一个**不可逆**动作 (销毁会话), 且它的反面是账户死锁 —— 必须有可失败的
// 断言, 不能只靠注释论证 (td_api.cpp 不参与任何测试目标)。
// ============================================================================

TEST(SessionShouldBeReapedTest, IdleIsTerminal) {
    EXPECT_TRUE(session_should_be_reaped(TdState::Idle))
        << "connect timeout leaves the session at Idle; not reaping deadlocks the account";
}

TEST(SessionShouldBeReapedTest, LiveStatesAreNotReaped) {
    // 其余任何状态都还在链上或已就绪: 拆掉它们等于把正常会话连坐。
    // #790: 新增 PositionQueryFailed (失败态属会话未就绪, 不是可拆的端点)。
    const std::vector<TdState> live_states{TdState::Connecting,
                                           TdState::Connected,
                                           TdState::Authenticating,
                                           TdState::AuthFailed,
                                           TdState::Authenticated,
                                           TdState::LoggingIn,
                                           TdState::LoginFailed,
                                           TdState::LoggedIn,
                                           TdState::Confirming,
                                           TdState::SettlementConfirmFailed,
                                           TdState::LoadingInstruments,
                                           TdState::InstrumentsLoadFailed,
                                           TdState::PositionQueryFailed,
                                           TdState::QueryingSettlement,
                                           TdState::Ready,
                                           TdState::Disconnected};
    for (const TdState state : live_states) {
        EXPECT_FALSE(session_should_be_reaped(state))
            << "must not reap a live session: " << magic_enum::enum_name(state);
    }
    // 名单必须与 TdState 枚举一一对应（Idle 是唯一可拆状态）: 新增状态漏进名单 = 漏测,
    // 若它被误判可拆就会销毁活会话。逐值集合比对 + 计数让「枚举加值却忘补名单」可失败。
    EXPECT_EQ(live_states.size() + 1u, magic_enum::enum_count<TdState>())
        << "live list + Idle must cover every TdState; enum_count="
        << magic_enum::enum_count<TdState>();
    for (const TdState state : magic_enum::enum_values<TdState>()) {
        if (state == TdState::Idle) {
            continue;
        }
        EXPECT_NE(std::find(live_states.begin(), live_states.end(), state), live_states.end())
            << "state missing from the live list: " << magic_enum::enum_name(state);
    }
}

}  // namespace dztrader::ctp

namespace dztrader::ctp {

// ============================================================================
// 合规监测阈值（#585 / 契约 td-config §2.2；ADR 0070 决策 8/10）
// ============================================================================

TEST(ApplyConfigOpTest, AddAccountCarriesComplianceThresholds) {
    TdConfig cfg;
    auto req =
        make_req(TdConfigOp::AddAccount,
                 {{"account_id", "a1"},
                  {"compliance_thresholds",
                   {{"order_count", 5}, {"order_cancel_count", 8}, {"duplicate_count", 2}}}});
    apply_config_op(cfg, req);
    ASSERT_EQ(cfg.accounts.size(), 1u);
    EXPECT_EQ(cfg.accounts[0].compliance_thresholds.order_count, 5);
    EXPECT_EQ(cfg.accounts[0].compliance_thresholds.order_cancel_count, 8);
    EXPECT_EQ(cfg.accounts[0].compliance_thresholds.duplicate_count, 2);
}

TEST(ApplyConfigOpTest, AddAccountWithoutThresholdsDefaultsToNoCheck) {
    TdConfig cfg;
    apply_config_op(cfg, make_req(TdConfigOp::AddAccount, {{"account_id", "a1"}}));
    ASSERT_EQ(cfg.accounts.size(), 1u);
    EXPECT_EQ(cfg.accounts[0].compliance_thresholds, ComplianceThresholds{});
}

TEST(ApplyConfigOpTest, UpdateAccountMergesComplianceThresholdsFieldLevel) {
    // 字段级 merge（契约 td-config §2.1）：只改一个字段不得把另两个静默清零。
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    cfg.accounts[0].compliance_thresholds =
        ComplianceThresholds{.order_count = 5, .order_cancel_count = 8, .duplicate_count = 2};
    apply_config_op(
        cfg, make_req(TdConfigOp::UpdateAccount,
                      {{"account_id", "a1"}, {"compliance_thresholds", {{"order_count", 7}}}}));
    EXPECT_EQ(cfg.accounts[0].compliance_thresholds.order_count, 7);
    EXPECT_EQ(cfg.accounts[0].compliance_thresholds.order_cancel_count, 8);
    EXPECT_EQ(cfg.accounts[0].compliance_thresholds.duplicate_count, 2);
}

TEST(ApplyConfigOpTest, UpdateAccountRejectsNonIntegerThreshold) {
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    auto req =
        make_req(TdConfigOp::UpdateAccount,
                 {{"account_id", "a1"}, {"compliance_thresholds", {{"order_count", "five"}}}});
    EXPECT_THROW(apply_config_op(cfg, req), std::invalid_argument);
    EXPECT_EQ(cfg.accounts[0].compliance_thresholds, ComplianceThresholds{});
}

TEST(ApplyConfigOpTest, UpdateAccountRejectsNonObjectThresholds) {
    TdConfig cfg;
    cfg.accounts.push_back(make_account("a1"));
    auto req =
        make_req(TdConfigOp::UpdateAccount, {{"account_id", "a1"}, {"compliance_thresholds", 5}});
    EXPECT_THROW(apply_config_op(cfg, req), std::invalid_argument);
}

}  // namespace dztrader::ctp

namespace dztrader::ctp {

// ============================================================================
// #791 登录失败自动恢复与柜台锁号
// （契约《帧契约：交易账户连接控制》「登录失败自动恢复」/《帧契约：自动登录/登出排程》
//   「运行时排程语义」）
//
// 恢复机制只有一条判据链：失败态 → 登录时刻 → Recover；锁号三码 → 停止自动重试。
// 判错的两个方向都不可接受 —— 漏判失败态 = 账户挂死到登出时刻（#791 实测 1 小时 15 分钟）；
// 误判进行中态 = 恢复动作把正常登录打断。判据的接线在 td_api.cpp（不参与任何测试目标），
// 所以本文件的纯函数断言是它唯一的回归网。
// ============================================================================

namespace {

// 三组状态清单（顺序 = TdState 声明顺序；magic_enum::enum_values 亦按值升序）。
// 「清单数量 + 另一侧数量 = enum_count」的断言让「枚举新增状态却忘补判据」可失败。
constexpr std::array<TdState, 5> kLoginFailureStates{
    TdState::AuthFailed,
    TdState::LoginFailed,
    TdState::SettlementConfirmFailed,
    TdState::InstrumentsLoadFailed,
    TdState::PositionQueryFailed,
};

constexpr std::array<TdState, 9> kLoginInProgressStates{
    TdState::Connecting,    TdState::Connected,          TdState::Authenticating,
    TdState::Authenticated, TdState::LoggingIn,          TdState::LoggedIn,
    TdState::Confirming,    TdState::LoadingInstruments, TdState::QueryingSettlement,
};

constexpr std::array<TdState, 8> kLoginEstablishedStates{
    TdState::LoggedIn,
    TdState::Confirming,
    TdState::SettlementConfirmFailed,
    TdState::LoadingInstruments,
    TdState::InstrumentsLoadFailed,
    TdState::PositionQueryFailed,
    TdState::QueryingSettlement,
    TdState::Ready,
};

/// 构造单段自动登录排程视图；`enable = false` 用于「关闭自动登录 = 零动作」用例。
AutoLoginSchedView make_td_auto_login_sched(const std::string& login,
                                            const std::string& logout,
                                            bool enable = true) {
    AutoLoginSchedView sched;
    sched.enable_auto_login_logout = enable;
    sched.schedules.push_back({login, logout});
    return sched;
}

}  // namespace

// ============================================================================
// 失败态集合（契约 td-status §2.2 五态）
// ============================================================================

/// 失败态是自动恢复的唯一触发条件：恢复机制只在这五个状态动手。
TEST(TdStateIsLoginFailureTest, FiveFailureStatesReturnTrue) {
    for (const TdState state : kLoginFailureStates) {
        EXPECT_TRUE(td_state_is_login_failure(state)) << magic_enum::enum_name(state);
    }
}

TEST(TdStateIsLoginFailureTest, OtherTwelveStatesReturnFalse) {
    const std::vector<TdState> non_failure_states{
        TdState::Idle,
        TdState::Connecting,
        TdState::Connected,
        TdState::Authenticating,
        TdState::Authenticated,
        TdState::LoggingIn,
        TdState::LoggedIn,
        TdState::Confirming,
        TdState::LoadingInstruments,
        TdState::QueryingSettlement,
        TdState::Ready,
        TdState::Disconnected,
    };
    for (const TdState state : non_failure_states) {
        EXPECT_FALSE(td_state_is_login_failure(state)) << magic_enum::enum_name(state);
    }
    // 5 + 12 必须覆盖全部 17 态：新增状态若两边都没进，判据的默认值会把它静默归入
    // 「非失败态」——恢复动作永远不会为它触发，这正是本票要修的死锁形态。
    EXPECT_EQ(kLoginFailureStates.size() + non_failure_states.size(),
              magic_enum::enum_count<TdState>());
}

TEST(TdStateIsLoginFailureTest, EnumerationHitsExactlyFiveStates) {
    // 17 态穷举（magic_enum::enum_values 遍历全部枚举值）：这样能同时防住两类回归——
    // 实现少写一个 case（漏判 → 恢复不触发）与多写一个 case（误判 → 打断正常登录）。
    // 只断言上面的手写清单无法发现「清单对而实现错」。
    std::vector<TdState> hits;
    for (const TdState state : magic_enum::enum_values<TdState>()) {
        if (td_state_is_login_failure(state)) {
            hits.push_back(state);
        }
    }
    EXPECT_EQ(hits, std::vector<TdState>(kLoginFailureStates.begin(), kLoginFailureStates.end()));
    EXPECT_EQ(hits.size(), 5u) << "enum_values hit count must stay at the five documented states";
}

// ============================================================================
// 进行中态集合（连接中 → 收尾查询）
// ============================================================================

/// 恢复机制**只**在失败态动手：这些状态为真的一律不得打断。
TEST(TdStateIsLoginInProgressTest, InProgressStatesReturnTrue) {
    for (const TdState state : kLoginInProgressStates) {
        EXPECT_TRUE(td_state_is_login_in_progress(state)) << magic_enum::enum_name(state);
    }
}

TEST(TdStateIsLoginInProgressTest, IdleFailuresReadyAndDisconnectedReturnFalse) {
    const std::vector<TdState> non_in_progress{
        TdState::Idle,
        TdState::AuthFailed,
        TdState::LoginFailed,
        TdState::SettlementConfirmFailed,
        TdState::InstrumentsLoadFailed,
        TdState::PositionQueryFailed,
        TdState::Ready,
        TdState::Disconnected,
    };
    for (const TdState state : non_in_progress) {
        EXPECT_FALSE(td_state_is_login_in_progress(state)) << magic_enum::enum_name(state);
    }
    EXPECT_EQ(kLoginInProgressStates.size() + non_in_progress.size(),
              magic_enum::enum_count<TdState>());
}

TEST(TdStateIsLoginInProgressTest, DisjointFromLoginFailureSet) {
    // 不变量：没有任何状态同时是「失败态」和「进行中态」。两个判据若相交，同一状态会
    // 既被判「该恢复」又被判「不得打断」——恢复规则自相矛盾，而两条规则都不可放松。
    for (const TdState state : magic_enum::enum_values<TdState>()) {
        EXPECT_FALSE(td_state_is_login_failure(state) && td_state_is_login_in_progress(state))
            << magic_enum::enum_name(state);
    }
}

// ============================================================================
// 登录已建立集合（越过柜台受理 ReqUserLogin 的成功点：LoggedIn 及其后链段）
// ============================================================================

TEST(TdStateLoginEstablishedTest, EstablishedStatesReturnTrue) {
    for (const TdState state : kLoginEstablishedStates) {
        EXPECT_TRUE(td_state_login_established(state)) << magic_enum::enum_name(state);
    }
}

TEST(TdStateLoginEstablishedTest, BeforeLoginSuccessReturnFalse) {
    const std::vector<TdState> not_established{
        TdState::Idle,           TdState::Connecting,  TdState::Connected,
        TdState::Authenticating, TdState::AuthFailed,  TdState::Authenticated,
        TdState::LoggingIn,      TdState::LoginFailed, TdState::Disconnected,
    };
    for (const TdState state : not_established) {
        EXPECT_FALSE(td_state_login_established(state)) << magic_enum::enum_name(state);
    }
    EXPECT_EQ(kLoginEstablishedStates.size() + not_established.size(),
              magic_enum::enum_count<TdState>());
}

TEST(TdStateLoginEstablishedTest, FailureOverlapIsExactlyPostLoginStates) {
    // 失败态与「登录已建立」**不是**互斥的：登录链后段的三态（结算确认 / 合约加载 /
    // 持仓基准查询）都发生在柜台受理登录之后，所以同时是「失败态」与「登录已建立」。
    // 这个交集正是 TdLoginLockout 的关键：后段失败不得被当成「本次登录成功」这条迁移
    // 去清锁号标记（见 TdLoginLockoutTest.PostLoginFailureDoesNotCountAsLoginEstablished）。
    // 只有登录前失败的两态（认证被拒 / 登录被拒）从未建立过登录。
    const std::vector<TdState> pre_login_failures{TdState::AuthFailed, TdState::LoginFailed};
    const std::vector<TdState> post_login_failures{TdState::SettlementConfirmFailed,
                                                   TdState::InstrumentsLoadFailed,
                                                   TdState::PositionQueryFailed};
    for (const TdState state : pre_login_failures) {
        EXPECT_TRUE(td_state_is_login_failure(state)) << magic_enum::enum_name(state);
        EXPECT_FALSE(td_state_login_established(state)) << magic_enum::enum_name(state);
    }
    for (const TdState state : post_login_failures) {
        EXPECT_TRUE(td_state_is_login_failure(state)) << magic_enum::enum_name(state);
        EXPECT_TRUE(td_state_login_established(state)) << magic_enum::enum_name(state);
    }
    EXPECT_EQ(pre_login_failures.size() + post_login_failures.size(), kLoginFailureStates.size());
    // 逐态统计交集：必须恰好等于后段失败的三态。少一个 = 判据把已建立的链段错判成未建立
    // （锁号标记会被一次「登录成功之前」的快照误清）；多一个 = 有新的登录后失败态没登记，
    // 锁号标记同样会在它上面被误清。
    std::vector<TdState> both;
    for (const TdState state : magic_enum::enum_values<TdState>()) {
        if (td_state_is_login_failure(state) && td_state_login_established(state)) {
            both.push_back(state);
        }
    }
    EXPECT_EQ(both, post_login_failures);
}

// ============================================================================
// 柜台锁号错误码（third_party/ctp/{linux,windows}/error.xml，两平台同值同文案）
// ============================================================================

TEST(TdIsLoginLockoutErrorTest, ThreeLockoutCodesReturnTrue) {
    // 常量是 CTP 码表值，钉住它们防止「适配别的柜台」时静默漂移。
    EXPECT_EQ(kCtpLoginForbiddenErrorId, 75);
    EXPECT_EQ(kCtpIpForbiddenErrorId, 143);
    EXPECT_EQ(kCtpAuthIpForbiddenErrorId, 4060);
    for (const int code :
         {kCtpLoginForbiddenErrorId, kCtpIpForbiddenErrorId, kCtpAuthIpForbiddenErrorId}) {
        EXPECT_TRUE(td_is_login_lockout_error(code)) << "code=" << code;
    }
}

TEST(TdIsLoginLockoutErrorTest, OtherErrorCodesReturnFalse) {
    // 144 = IP_BLACK「当前IP在黑名单中」**不纳入**：issue #791 拍板只列三码（失败次数超限 /
    // IP 被禁止登入 / 认证失败次数过多）。144 是黑名单封禁，不是「重试把失败计数打得更死」，
    // 停止自动重试的理由不同，归人工处理。相邻的 142 / 4059 / 4061 同样不是锁号码。
    const std::vector<int> non_lockout_codes{0, -1, 1, 3, 31, 74, 76, 142, 144, 4059, 4061};
    for (const int code : non_lockout_codes) {
        EXPECT_FALSE(td_is_login_lockout_error(code)) << "code=" << code;
    }
}

TEST(TdIsLoginLockoutErrorTest, ReasonNamesTheLockoutStage) {
    // 原因文案是 NOTIFY_UI 正文的一部分（用户靠它知道要人工改配置 / 联系柜台）。
    // 这些是纯函数返回的源码字面量（UTF-8，不经过柜台 GBK 转换），可安全逐字断言。
    const std::string login_forbidden = std::string(td_login_lockout_reason(75));
    ASSERT_FALSE(login_forbidden.empty());
    EXPECT_NE(login_forbidden.find("连续登录失败次数超限"), std::string::npos) << login_forbidden;

    const std::string ip_forbidden = std::string(td_login_lockout_reason(143));
    ASSERT_FALSE(ip_forbidden.empty());
    EXPECT_NE(ip_forbidden.find("IP 被禁止登入"), std::string::npos) << ip_forbidden;

    const std::string auth_ip_forbidden = std::string(td_login_lockout_reason(4060));
    ASSERT_FALSE(auth_ip_forbidden.empty());
    EXPECT_NE(auth_ip_forbidden.find("认证失败次数过多"), std::string::npos) << auth_ip_forbidden;
}

TEST(TdIsLoginLockoutErrorTest, ReasonForNonLockoutCodeIsEmpty) {
    for (const int code : {0, -1, 31, 144, 4061}) {
        EXPECT_TRUE(td_login_lockout_reason(code).empty()) << "code=" << code;
    }
}

// ============================================================================
// TdLoginLockout 状态机（进程级标记，跨会话保持，只在登录成功后清除）
// ============================================================================

TEST(TdLoginLockoutTest, StartsUnlocked) {
    TdLoginLockout lockout;
    EXPECT_FALSE(lockout.locked());
    // 未置位时任何迁移都不构成「清除」——返回值语义是「本次是否清除」。
    EXPECT_FALSE(lockout.observe_login_established(TdState::Connecting, TdState::LoggedIn));
    EXPECT_FALSE(lockout.locked());
}

TEST(TdLoginLockoutTest, LocksOnEveryFailureStateWithEveryLockoutCode) {
    // 置位条件 = 「失败态」且「锁号码」，两者缺一不可；矩阵覆盖 5 个失败态 × 3 个锁号码。
    for (const TdState state : kLoginFailureStates) {
        for (const int code :
             {kCtpLoginForbiddenErrorId, kCtpIpForbiddenErrorId, kCtpAuthIpForbiddenErrorId}) {
            TdLoginLockout lockout;
            EXPECT_TRUE(lockout.observe_login_failure(state, code))
                << magic_enum::enum_name(state) << " code=" << code;
            EXPECT_TRUE(lockout.locked()) << magic_enum::enum_name(state) << " code=" << code;
        }
    }
}

TEST(TdLoginLockoutTest, AlreadyLockedFailureIsNotReportedTwice) {
    // 返回值语义是「本次是否**新置位**」：调用方据此只推一条告知（已置位时不重复打扰），
    // 而不是每轮 sweep 都弹一次窗。
    TdLoginLockout lockout;
    ASSERT_TRUE(lockout.observe_login_failure(TdState::LoginFailed, kCtpLoginForbiddenErrorId));
    EXPECT_FALSE(lockout.observe_login_failure(TdState::AuthFailed, kCtpAuthIpForbiddenErrorId));
    EXPECT_FALSE(lockout.observe_login_failure(TdState::LoginFailed, kCtpIpForbiddenErrorId));
    EXPECT_TRUE(lockout.locked());
}

TEST(TdLoginLockoutTest, IgnoresNonLockoutError) {
    // 普通登录失败（0 = 无失败记录、31 = 前置不合法等）不置位：自动重试仍是正确动作。
    TdLoginLockout lockout;
    EXPECT_FALSE(lockout.observe_login_failure(TdState::LoginFailed, 0));
    EXPECT_FALSE(lockout.observe_login_failure(TdState::LoginFailed, 31));
    // 144 IP_BLACK 按 #791 拍板不纳入锁号三码（见 OtherErrorCodesReturnFalse 的注释）。
    EXPECT_FALSE(lockout.observe_login_failure(TdState::LoginFailed, 144));
    EXPECT_FALSE(lockout.locked());
}

TEST(TdLoginLockoutTest, IgnoresLockoutErrorOutsideFailureState) {
    // 锁号码只对「停在失败阶段」有意义：正常链上的快照即使带锁号码也不置位——否则一次
    // 误解析的 error_id 会把整个进程的自动恢复永久关掉。
    const std::vector<TdState> non_failure_states{TdState::Idle, TdState::Connecting,
                                                  TdState::LoggedIn, TdState::Ready};
    for (const TdState state : non_failure_states) {
        TdLoginLockout lockout;
        EXPECT_FALSE(lockout.observe_login_failure(state, kCtpLoginForbiddenErrorId))
            << magic_enum::enum_name(state);
        EXPECT_FALSE(lockout.locked()) << magic_enum::enum_name(state);
    }
}

TEST(TdLoginLockoutTest, KeepsLockedAcrossSessionTeardown) {
    // 标记是进程级：会话对象登出即销毁（失败态 -> Idle），而柜台锁号不会因本地登出解除——
    // 标记放会话里等于每次重登就忘掉，自动重试继续打柜台。
    TdLoginLockout lockout;
    ASSERT_TRUE(lockout.observe_login_failure(TdState::LoginFailed, kCtpLoginForbiddenErrorId));
    EXPECT_FALSE(lockout.observe_login_established(TdState::AuthFailed, TdState::Idle));
    EXPECT_TRUE(lockout.locked());
    // 之后的 sweep 只看得到「无会话」：既不是失败态也不是已建立态，标记保持。
    EXPECT_FALSE(lockout.observe_login_failure(TdState::Idle, 0));
    EXPECT_FALSE(lockout.observe_login_established(TdState::Idle, TdState::Idle));
    EXPECT_TRUE(lockout.locked());
}

TEST(TdLoginLockoutTest, DoesNotClearBeforeLoginEstablished) {
    // 清除判据是**迁移**「未建立 -> 已建立」，不是当前态：置位后的下一轮 sweep 若看到的是
    // 连接 / 认证 / 登录中的快照，按当前态判定会把标记立刻清掉，等于没置位。
    TdLoginLockout lockout;
    ASSERT_TRUE(lockout.observe_login_failure(TdState::LoginFailed, kCtpIpForbiddenErrorId));
    struct Transition {
        TdState previous;
        TdState current;
    };
    const std::vector<Transition> transitions{
        {TdState::Connecting, TdState::Authenticating},
        {TdState::Idle, TdState::Connecting},
        {TdState::LoggingIn, TdState::LoginFailed},
        {TdState::Ready, TdState::Disconnected},
        {TdState::Ready, TdState::Ready},
        {TdState::AuthFailed, TdState::LoginFailed},
    };
    for (const Transition& transition : transitions) {
        EXPECT_FALSE(lockout.observe_login_established(transition.previous, transition.current))
            << magic_enum::enum_name(transition.previous) << " -> "
            << magic_enum::enum_name(transition.current);
        EXPECT_TRUE(lockout.locked());
    }
}

TEST(TdLoginLockoutTest, ClearsOnLoginEstablishedTransition) {
    TdLoginLockout lockout;
    ASSERT_TRUE(lockout.observe_login_failure(TdState::LoginFailed, kCtpLoginForbiddenErrorId));
    EXPECT_TRUE(lockout.observe_login_established(TdState::Connecting, TdState::LoggedIn));
    EXPECT_FALSE(lockout.locked());
    // 已是已建立态之间的迁移不再算「登录成功」：清除只发生一次。
    EXPECT_FALSE(lockout.observe_login_established(TdState::LoggedIn, TdState::Ready));
    EXPECT_FALSE(lockout.observe_login_established(TdState::Ready, TdState::Ready));
    EXPECT_FALSE(lockout.locked());
}

TEST(TdLoginLockoutTest, PostLoginFailureDoesNotCountAsLoginEstablished) {
    // 后段失败态（结算确认 / 合约加载 / 持仓查询）本身属于「登录已建立」，从已建立态转入
    // 它们不构成「未建立 -> 已建立」的登录成功迁移，因此不得清除锁号标记。
    TdLoginLockout lockout;
    ASSERT_TRUE(lockout.observe_login_failure(TdState::LoginFailed, kCtpAuthIpForbiddenErrorId));
    EXPECT_FALSE(
        lockout.observe_login_established(TdState::LoggedIn, TdState::SettlementConfirmFailed));
    EXPECT_FALSE(
        lockout.observe_login_established(TdState::Confirming, TdState::InstrumentsLoadFailed));
    EXPECT_FALSE(lockout.observe_login_established(TdState::LoadingInstruments,
                                                   TdState::PositionQueryFailed));
    EXPECT_TRUE(lockout.locked());
}

TEST(TdLoginLockoutTest, CanRelockAfterCleared) {
    // 清除后可再次置位：柜台失败计数随登录成功复位，之后再打满仍要停止重试。
    TdLoginLockout lockout;
    ASSERT_TRUE(lockout.observe_login_failure(TdState::LoginFailed, kCtpLoginForbiddenErrorId));
    ASSERT_TRUE(lockout.observe_login_established(TdState::Idle, TdState::LoggedIn));
    ASSERT_FALSE(lockout.locked());
    EXPECT_TRUE(lockout.observe_login_failure(TdState::LoginFailed, kCtpLoginForbiddenErrorId));
    EXPECT_TRUE(lockout.locked());
}

TEST(TdLoginLockoutTest, UnlockedDoesNotReportEstablished) {
    TdLoginLockout lockout;
    EXPECT_FALSE(lockout.observe_login_established(TdState::Connecting, TdState::LoggedIn));
    EXPECT_FALSE(lockout.observe_login_established(TdState::Idle, TdState::Ready));
    EXPECT_FALSE(lockout.locked());
}

// ============================================================================
// evaluate_td_sched_decision（契约《帧契约：自动登录/登出排程》「运行时排程语义」）
//
// 正常语义与 evaluate_sched_action 逐字一致；#791 只新增 Recover 分支：登录时刻已有会话、
// 且其中有会话停在登录链失败态 → 只对失败态会话执行「先登出、再登录」。
// 核心回归是「有会话 + 有失败」在登录时刻曾返回 None——判据把「会话对象存在」当
// 「已登录」，账户挂到登出时刻（issue 实测 1 小时 15 分钟）。
// ============================================================================

TEST(EvaluateTdSchedDecisionTest, DisabledAutoLoginReturnsNone) {
    const AutoLoginSchedView sched = make_td_auto_login_sched("09:00", "15:30", false);
    // 关闭自动登录 = 零动作：4 种 (has_any_session, has_failed_session) 组合都不得动手，
    // 包括新增的恢复分支。
    for (const bool has_any_session : {false, true}) {
        for (const bool has_failed_session : {false, true}) {
            EXPECT_EQ(
                evaluate_td_sched_decision(sched, 2, "09:00", has_any_session, has_failed_session),
                TdSchedDecision::None)
                << "has_any_session=" << has_any_session
                << " has_failed_session=" << has_failed_session;
        }
    }
    // 登出时刻同样零动作（既有语义：enable=false 时 evaluate_sched_action 恒 None）。
    EXPECT_EQ(evaluate_td_sched_decision(sched, 2, "15:30", true, true), TdSchedDecision::None);
}

TEST(EvaluateTdSchedDecisionTest, NonTradingWindowReturnsNone) {
    const AutoLoginSchedView sched = make_td_auto_login_sched("09:00", "15:30");
    // 交易日窗口 = 周一 06:00 ~ 周六 06:00 前；周日全天与周六 06:00 起都在窗口外。
    for (const bool has_failed_session : {false, true}) {
        EXPECT_EQ(evaluate_td_sched_decision(sched, 7, "09:00", false, has_failed_session),
                  TdSchedDecision::None)
            << "sunday has_failed_session=" << has_failed_session;
        EXPECT_EQ(evaluate_td_sched_decision(sched, 6, "06:00", false, has_failed_session),
                  TdSchedDecision::None)
            << "saturday has_failed_session=" << has_failed_session;
    }
    // 窗口外的失败态会话同样不动手（既不是登录时刻，也不是登出时刻）。
    EXPECT_EQ(evaluate_td_sched_decision(sched, 7, "09:00", true, true), TdSchedDecision::None);
}

TEST(EvaluateTdSchedDecisionTest, LoginTimeWithoutSessionReturnsLogin) {
    const AutoLoginSchedView sched = make_td_auto_login_sched("09:00", "15:30");
    EXPECT_EQ(evaluate_td_sched_decision(sched, 2, "09:00", false, false), TdSchedDecision::Login);
    // 非登录时刻：无会话也没有要恢复的东西。
    EXPECT_EQ(evaluate_td_sched_decision(sched, 2, "10:00", false, false), TdSchedDecision::None);
}

TEST(EvaluateTdSchedDecisionTest, LoginTimeWithHealthySessionReturnsNone) {
    // 「失败态以外不动手」：就绪 / 进行中的会话不重建（打断进行中 = 把正常登录打断）。
    const AutoLoginSchedView sched = make_td_auto_login_sched("09:00", "15:30");
    EXPECT_EQ(evaluate_td_sched_decision(sched, 2, "09:00", true, false), TdSchedDecision::None);
}

TEST(EvaluateTdSchedDecisionTest, LoginTimeWithFailedSessionReturnsRecover) {
    // #791 核心回归：此前这里返回 None——「会话对象存在」被当成「已登录」，账户在失败态
    // 一路挂到 15:30 登出时刻。现在登录时刻发现失败态会话即进 Recover（先登出、再登录）。
    const AutoLoginSchedView sched = make_td_auto_login_sched("09:00", "15:30");
    EXPECT_EQ(evaluate_td_sched_decision(sched, 2, "09:00", true, true), TdSchedDecision::Recover);
}

TEST(EvaluateTdSchedDecisionTest, LogoutTimeKeepsExistingSemantics) {
    const AutoLoginSchedView sched = make_td_auto_login_sched("09:00", "15:30");
    // 登出优先于恢复：15:30 有失败态会话仍是 Logout（既有行为逐字不变）。
    EXPECT_EQ(evaluate_td_sched_decision(sched, 2, "15:30", true, true), TdSchedDecision::Logout);
    EXPECT_EQ(evaluate_td_sched_decision(sched, 2, "15:30", true, false), TdSchedDecision::Logout);
    // 登出判据是「存在会话」而不是「就绪」：失败态会话也必须在登出时刻清理。
    EXPECT_EQ(evaluate_td_sched_decision(sched, 2, "15:30", false, false), TdSchedDecision::None);
}

TEST(EvaluateTdSchedDecisionTest, FailedSessionOutsideLoginTimeReturnsNone) {
    // 失败态只在登录时刻恢复，不做周期重试：排程本身每天多个登录时刻就是天然的重试节奏，
    // 额外定时器只会掩盖「配置错了」这个真实原因（issue 明确不做）。
    const AutoLoginSchedView sched = make_td_auto_login_sched("09:00", "15:30");
    EXPECT_EQ(evaluate_td_sched_decision(sched, 2, "10:00", true, true), TdSchedDecision::None);
    EXPECT_EQ(evaluate_td_sched_decision(sched, 2, "08:59", true, true), TdSchedDecision::None);
}

TEST(EvaluateTdSchedDecisionTest, CrossMidnightLoginTimeReturnsLoginOrRecover) {
    const AutoLoginSchedView sched = make_td_auto_login_sched("21:00", "02:30");
    // 21:00 登录时刻：无会话 → Login；有失败态会话 → Recover。
    EXPECT_EQ(evaluate_td_sched_decision(sched, 2, "21:00", false, false), TdSchedDecision::Login);
    EXPECT_EQ(evaluate_td_sched_decision(sched, 2, "21:00", true, true), TdSchedDecision::Recover);
    // 23:00 不是登录时刻：失败态不动手。
    EXPECT_EQ(evaluate_td_sched_decision(sched, 2, "23:00", true, true), TdSchedDecision::None);
}

TEST(EvaluateTdSchedDecisionTest, CrossMidnightLogoutTimeAndIdleMinutes) {
    const AutoLoginSchedView sched = make_td_auto_login_sched("21:00", "02:30");
    // 02:30 是跨午夜后的登出时刻（已进入次日周三）：有会话（含失败态）→ Logout。
    EXPECT_EQ(evaluate_td_sched_decision(sched, 3, "02:30", true, true), TdSchedDecision::Logout);
    // 01:00 位于 [21:00, 02:30) 区间内但不是登录时刻：失败态不动手。
    EXPECT_EQ(evaluate_td_sched_decision(sched, 3, "01:00", true, true), TdSchedDecision::None);
}

TEST(EvaluateTdSchedDecisionTest, MatchesEvaluateSchedActionForNormalScheduling) {
    // 既有行为等价性（AC「正常排程行为逐字不变」）：has_failed_session=false 时，td 决策
    // 必须与 evaluate_sched_action 的既有语义逐项一致（Login / Logout / None 三值）。
    //
    // 期望值**手写**，不拿 evaluate_sched_action 当 oracle：被测实现内部就调用它，用同一份
    // 排程逻辑两边对比等于恒真——两边一起写错（例如登出优先级被改反）仍会「一致」通过，
    // 钉不住这条 AC。
    const AutoLoginSchedView sched = make_td_auto_login_sched("09:00", "15:30");
    struct Sample {
        int weekday;
        const char* hh_mm;
        bool has_any_session;
        TdSchedDecision expected;
    };
    const std::vector<Sample> samples{
        {2, "09:00", false, TdSchedDecision::Login},  // 登录时刻且无会话
        {2, "09:00", true, TdSchedDecision::None},    // 已有会话: 不重建
        {2, "10:00", false, TdSchedDecision::None},   // 非登录/登出时刻
        {2, "10:00", true, TdSchedDecision::None},
        {2, "15:30", true, TdSchedDecision::Logout},  // 登出时刻且有会话
        {2, "15:30", false, TdSchedDecision::None},   // 无会话: 无需登出
        {1, "05:59", false, TdSchedDecision::None},   // 周一 06:00 窗口前
        {1, "06:00", false, TdSchedDecision::None},   // 窗口内但非登录时刻
        {6, "05:59", true, TdSchedDecision::None},    // 周六 05:59 仍在窗口内, 无匹配时刻
        {6, "06:00", true, TdSchedDecision::None},    // 周六 06:00 = 窗口结束 (不含)
        {7, "09:00", false, TdSchedDecision::None},   // 周日窗口外
        {7, "15:30", true, TdSchedDecision::None},    // 周日窗口外
    };
    for (const Sample& sample : samples) {
        EXPECT_EQ(evaluate_td_sched_decision(sched, sample.weekday, sample.hh_mm,
                                             sample.has_any_session, false),
                  sample.expected)
            << "weekday=" << sample.weekday << " hh_mm=" << sample.hh_mm
            << " has_any_session=" << sample.has_any_session;
    }
}

}  // namespace dztrader::ctp

namespace dztrader::ctp {

// ============================================================================
// parse_td_transfer_req（契约 td-account-ops「出入金」/ #932）
// ============================================================================

namespace {

nlohmann::json make_transfer_json() {
    return nlohmann::json{{"account_id", "acc1"},
                          {"trade_code", "202001"},
                          {"bank_id", "1"},
                          {"bank_account", "6222020200112233"},
                          {"bank_password", "bank-secret"},
                          {"future_password", "future-secret"},
                          {"trade_amount", 10000.0},
                          {"request_id", 42}};
}

std::string dump_transfer(const nlohmann::json& j) { return j.dump(); }

}  // namespace

TEST(ParseTdTransferReqTest, ValidDepositAndWithdrawWithDefaults) {
    TdTransferReq req;
    std::string error;
    ASSERT_TRUE(parse_td_transfer_req(dump_transfer(make_transfer_json()), &req, &error)) << error;
    EXPECT_EQ(req.account_id, "acc1");
    EXPECT_EQ(req.trade_code, "202001");
    EXPECT_EQ(req.bank_id, "1");
    EXPECT_EQ(req.bank_account, "6222020200112233");
    EXPECT_EQ(req.bank_password, "bank-secret");
    EXPECT_EQ(req.future_password, "future-secret");
    EXPECT_EQ(req.trade_amount, 10000.0);
    EXPECT_EQ(req.request_id, 42);
    EXPECT_EQ(req.currency_id, "CNY") << "missing currency_id normalizes to CNY";
    EXPECT_EQ(req.cust_type, 0);

    auto withdraw = make_transfer_json();
    withdraw["trade_code"] = "202002";
    withdraw["currency_id"] = "";
    withdraw["cust_type"] = 1;
    withdraw["request_id"] = 2147483647;
    ASSERT_TRUE(parse_td_transfer_req(dump_transfer(withdraw), &req, &error)) << error;
    EXPECT_EQ(req.trade_code, "202002");
    EXPECT_EQ(req.currency_id, "CNY") << "empty currency_id normalizes to CNY";
    EXPECT_EQ(req.cust_type, 1);
    EXPECT_EQ(req.request_id, 2147483647);
}

TEST(ParseTdTransferReqTest, RequestIdMustBePositiveJsonInteger) {
    TdTransferReq req;
    std::string error;
    for (const auto& bad : {nlohmann::json(0), nlohmann::json(-1), nlohmann::json(2147483648LL),
                            nlohmann::json(1.5), nlohmann::json("42"), nlohmann::json(true),
                            nlohmann::json(false), nlohmann::json(nullptr)}) {
        auto j = make_transfer_json();
        j["request_id"] = bad;
        EXPECT_FALSE(parse_td_transfer_req(dump_transfer(j), &req, &error))
            << "request_id=" << bad.dump();
        EXPECT_EQ(error, "invalid_request_id");
    }
    auto missing = make_transfer_json();
    missing.erase("request_id");
    EXPECT_FALSE(parse_td_transfer_req(dump_transfer(missing), &req, &error));
    EXPECT_EQ(error, "invalid_request_id");
    // 巨大无符号整数（> INT64_MAX）不得触发 get<int64_t> 异常。
    const std::string huge =
        R"({"account_id":"acc1","trade_code":"202001","bank_id":"1","bank_account":"6222020200112233","bank_password":"b","future_password":"f","trade_amount":1,"request_id":18446744073709551615})";
    EXPECT_FALSE(parse_td_transfer_req(huge, &req, &error));
    EXPECT_EQ(error, "invalid_request_id");
}

TEST(ParseTdTransferReqTest, TradeCodeOnlyAcceptsDepositAndWithdraw) {
    TdTransferReq req;
    std::string error;
    for (const auto& bad : {nlohmann::json("204002"), nlohmann::json("202003"), nlohmann::json(""),
                            nlohmann::json(202001), nlohmann::json(nullptr)}) {
        auto j = make_transfer_json();
        j["trade_code"] = bad;
        EXPECT_FALSE(parse_td_transfer_req(dump_transfer(j), &req, &error))
            << "trade_code=" << bad.dump();
        EXPECT_EQ(error, "invalid_trade_code");
    }
    auto missing = make_transfer_json();
    missing.erase("trade_code");
    EXPECT_FALSE(parse_td_transfer_req(dump_transfer(missing), &req, &error));
    EXPECT_EQ(error, "invalid_trade_code");
}

TEST(ParseTdTransferReqTest, TradeAmountMustBePositiveFiniteNumber) {
    TdTransferReq req;
    std::string error;
    for (const auto& bad : {nlohmann::json(0), nlohmann::json(0.0), nlohmann::json(-1.0),
                            nlohmann::json("100"), nlohmann::json(true), nlohmann::json(nullptr)}) {
        auto j = make_transfer_json();
        j["trade_amount"] = bad;
        EXPECT_FALSE(parse_td_transfer_req(dump_transfer(j), &req, &error))
            << "trade_amount=" << bad.dump();
        EXPECT_EQ(error, "invalid_trade_amount");
    }
    auto missing = make_transfer_json();
    missing.erase("trade_amount");
    EXPECT_FALSE(parse_td_transfer_req(dump_transfer(missing), &req, &error));
    EXPECT_EQ(error, "invalid_trade_amount");
}

TEST(ParseTdTransferReqTest, CustTypeMustBeZeroOrOneInteger) {
    TdTransferReq req;
    std::string error;
    for (const auto& bad : {nlohmann::json(2), nlohmann::json(-1), nlohmann::json(1.5),
                            nlohmann::json("0"), nlohmann::json(true), nlohmann::json(nullptr)}) {
        auto j = make_transfer_json();
        j["cust_type"] = bad;
        EXPECT_FALSE(parse_td_transfer_req(dump_transfer(j), &req, &error))
            << "cust_type=" << bad.dump();
        EXPECT_EQ(error, "invalid_cust_type");
    }
    auto ok0 = make_transfer_json();
    ok0["cust_type"] = 0;
    ASSERT_TRUE(parse_td_transfer_req(dump_transfer(ok0), &req, &error)) << error;
    EXPECT_EQ(req.cust_type, 0);
    auto ok1 = make_transfer_json();
    ok1["cust_type"] = 1;
    ASSERT_TRUE(parse_td_transfer_req(dump_transfer(ok1), &req, &error)) << error;
    EXPECT_EQ(req.cust_type, 1);
}

TEST(ParseTdTransferReqTest, FieldLengthBoundsAndEmptyStrings) {
    TdTransferReq req;
    std::string error;
    struct Case {
        const char* key;
        std::size_t max_len;
        const char* error_code;
    };
    const Case cases[] = {
        {"account_id", 12, "invalid_account_id"},
        {"bank_id", 3, "invalid_bank_id"},
        {"bank_account", 40, "invalid_bank_account"},
        {"bank_password", 40, "invalid_bank_password"},
        {"future_password", 40, "invalid_future_password"},
        {"currency_id", 3, "invalid_currency_id"},
    };
    for (const Case& c : cases) {
        auto ok = make_transfer_json();
        ok[c.key] = std::string(c.max_len, 'x');
        ASSERT_TRUE(parse_td_transfer_req(dump_transfer(ok), &req, &error))
            << c.key << " error=" << error;

        auto too_long = make_transfer_json();
        too_long[c.key] = std::string(c.max_len + 1, 'y');
        EXPECT_FALSE(parse_td_transfer_req(dump_transfer(too_long), &req, &error)) << c.key;
        EXPECT_EQ(error, c.error_code) << c.key;
        EXPECT_EQ(error.find("yyyy"), std::string::npos) << "error must not echo field value";

        auto empty = make_transfer_json();
        empty[c.key] = "";
        if (std::string_view(c.key) == "currency_id") {
            ASSERT_TRUE(parse_td_transfer_req(dump_transfer(empty), &req, &error)) << error;
            EXPECT_EQ(req.currency_id, "CNY");
        } else {
            EXPECT_FALSE(parse_td_transfer_req(dump_transfer(empty), &req, &error)) << c.key;
            EXPECT_EQ(error, c.error_code) << c.key;
        }

        for (const auto& bad_type : {nlohmann::json(123), nlohmann::json(true),
                                     nlohmann::json(nullptr), nlohmann::json::object()}) {
            auto wrong_type = make_transfer_json();
            wrong_type[c.key] = bad_type;
            if (std::string_view(c.key) == "currency_id") {
                EXPECT_FALSE(parse_td_transfer_req(dump_transfer(wrong_type), &req, &error))
                    << c.key;
                EXPECT_EQ(error, "invalid_currency_id");
            } else {
                EXPECT_FALSE(parse_td_transfer_req(dump_transfer(wrong_type), &req, &error))
                    << c.key;
                EXPECT_EQ(error, c.error_code) << c.key;
            }
        }
    }
}

TEST(ParseTdTransferReqTest, PasswordNeverAppearsInError) {
    TdTransferReq req;
    std::string error;
    // 超长密码拒绝：原因码不得回显密码值。
    auto long_bank = make_transfer_json();
    long_bank["bank_password"] = std::string(41, 'B');
    EXPECT_FALSE(parse_td_transfer_req(dump_transfer(long_bank), &req, &error));
    EXPECT_EQ(error, "invalid_bank_password");
    EXPECT_EQ(error.find('B'), std::string::npos);
    auto long_future = make_transfer_json();
    long_future["future_password"] = std::string(41, 'F');
    EXPECT_FALSE(parse_td_transfer_req(dump_transfer(long_future), &req, &error));
    EXPECT_EQ(error, "invalid_future_password");
    EXPECT_EQ(error.find('F'), std::string::npos);
    // null 密码字段：错误信息也不得回显任何密码值（按字段专属原因码拒绝）。
    auto null_pass = make_transfer_json();
    null_pass["bank_password"] = nullptr;
    EXPECT_FALSE(parse_td_transfer_req(dump_transfer(null_pass), &req, &error));
    EXPECT_EQ(error, "invalid_bank_password");
}

TEST(ParseTdTransferReqTest, UnknownFieldsIgnoredAndInvalidShapesRejected) {
    TdTransferReq req;
    std::string error;
    auto with_extra = make_transfer_json();
    with_extra["extra"] = nlohmann::json::object({{"nested", true}});
    with_extra["another"] = "ignored";
    ASSERT_TRUE(parse_td_transfer_req(dump_transfer(with_extra), &req, &error)) << error;

    EXPECT_FALSE(parse_td_transfer_req("{not-json", &req, &error));
    EXPECT_EQ(error, "invalid_json");
    for (const char* payload : {"null", "[]", "\"text\"", "123", "true"}) {
        EXPECT_FALSE(parse_td_transfer_req(payload, &req, &error)) << payload;
        EXPECT_EQ(error, "payload_not_object") << payload;
    }
    // 任意位置 null 一律拒绝（含未知嵌套字段）。
    auto nested_null = make_transfer_json();
    nested_null["extra"] = nlohmann::json{{"a", nlohmann::json::array({1, nullptr})}};
    EXPECT_FALSE(parse_td_transfer_req(dump_transfer(nested_null), &req, &error));
    EXPECT_EQ(error, "invalid_json");
    EXPECT_FALSE(parse_td_transfer_req(dump_transfer(make_transfer_json()), nullptr, &error));
    EXPECT_EQ(error, "null_output");
}

// ============================================================================
// parse_td_bank_balance_req（契约 td-account-ops「银行余额查询」/ #934）
// ============================================================================

namespace {

nlohmann::json make_bank_balance_json() {
    return nlohmann::json{{"request_id", 42},
                          {"account_id", "acc1"},
                          {"bank_id", "1"},
                          {"bank_account", "6222020200112233"},
                          {"bank_password", "bank-secret"},
                          {"future_password", "future-secret"}};
}

std::string dump_bank_balance(const nlohmann::json& j) { return j.dump(); }

}  // namespace

TEST(ParseTdBankBalanceReqTest, ValidDefaultsAndNormalization) {
    TdBankBalanceReq req;
    std::string error;
    ASSERT_TRUE(
        parse_td_bank_balance_req(dump_bank_balance(make_bank_balance_json()), &req, &error))
        << error;
    EXPECT_EQ(req.request_id, 42);
    EXPECT_EQ(req.account_id, "acc1");
    EXPECT_EQ(req.bank_id, "1");
    EXPECT_EQ(req.bank_account, "6222020200112233");
    EXPECT_EQ(req.bank_password, "bank-secret");
    EXPECT_EQ(req.future_password, "future-secret");
    EXPECT_EQ(req.currency_id, "CNY") << "missing currency_id normalizes to CNY";
    EXPECT_EQ(req.cust_type, 0);

    auto j = make_bank_balance_json();
    j["currency_id"] = "";
    j["cust_type"] = 1;
    j["request_id"] = 2147483647;
    ASSERT_TRUE(parse_td_bank_balance_req(dump_bank_balance(j), &req, &error)) << error;
    EXPECT_EQ(req.currency_id, "CNY") << "empty currency_id normalizes to CNY";
    EXPECT_EQ(req.cust_type, 1);
    EXPECT_EQ(req.request_id, 2147483647);

    auto explicit_currency = make_bank_balance_json();
    explicit_currency["currency_id"] = "USD";
    explicit_currency["cust_type"] = 0;
    ASSERT_TRUE(parse_td_bank_balance_req(dump_bank_balance(explicit_currency), &req, &error))
        << error;
    EXPECT_EQ(req.currency_id, "USD");
    EXPECT_EQ(req.cust_type, 0);
}

TEST(ParseTdBankBalanceReqTest, RequestIdMustBePositiveJsonInteger) {
    TdBankBalanceReq req;
    std::string error;
    for (const auto& bad : {nlohmann::json(0), nlohmann::json(-1), nlohmann::json(2147483648LL),
                            nlohmann::json(1.5), nlohmann::json("42"), nlohmann::json(true),
                            nlohmann::json(false), nlohmann::json(nullptr)}) {
        auto j = make_bank_balance_json();
        j["request_id"] = bad;
        EXPECT_FALSE(parse_td_bank_balance_req(dump_bank_balance(j), &req, &error))
            << "request_id=" << bad.dump();
        EXPECT_EQ(error, "invalid_request_id");
    }
    auto missing = make_bank_balance_json();
    missing.erase("request_id");
    EXPECT_FALSE(parse_td_bank_balance_req(dump_bank_balance(missing), &req, &error));
    EXPECT_EQ(error, "invalid_request_id");
    // 巨大无符号整数（> INT64_MAX）不得触发 get<int64_t> 异常。
    const std::string huge =
        R"({"request_id":18446744073709551615,"account_id":"acc1","bank_id":"1","bank_account":"6222020200112233","bank_password":"b","future_password":"f"})";
    EXPECT_FALSE(parse_td_bank_balance_req(huge, &req, &error));
    EXPECT_EQ(error, "invalid_request_id");
}

TEST(ParseTdBankBalanceReqTest, CustTypeMustBeZeroOrOneInteger) {
    TdBankBalanceReq req;
    std::string error;
    for (const auto& bad : {nlohmann::json(2), nlohmann::json(-1), nlohmann::json(1.5),
                            nlohmann::json("0"), nlohmann::json(true), nlohmann::json(nullptr)}) {
        auto j = make_bank_balance_json();
        j["cust_type"] = bad;
        EXPECT_FALSE(parse_td_bank_balance_req(dump_bank_balance(j), &req, &error))
            << "cust_type=" << bad.dump();
        EXPECT_EQ(error, "invalid_cust_type");
    }
    auto ok0 = make_bank_balance_json();
    ok0["cust_type"] = 0;
    ASSERT_TRUE(parse_td_bank_balance_req(dump_bank_balance(ok0), &req, &error)) << error;
    EXPECT_EQ(req.cust_type, 0);
    auto ok1 = make_bank_balance_json();
    ok1["cust_type"] = 1;
    ASSERT_TRUE(parse_td_bank_balance_req(dump_bank_balance(ok1), &req, &error)) << error;
    EXPECT_EQ(req.cust_type, 1);
}

TEST(ParseTdBankBalanceReqTest, FieldLengthBoundsAndEmptyStrings) {
    TdBankBalanceReq req;
    std::string error;
    struct Case {
        const char* key;
        std::size_t max_len;
        const char* error_code;
    };
    const Case cases[] = {
        {"account_id", 12, "invalid_account_id"},
        {"bank_id", 3, "invalid_bank_id"},
        {"bank_account", 40, "invalid_bank_account"},
        {"bank_password", 40, "invalid_bank_password"},
        {"future_password", 40, "invalid_future_password"},
        {"currency_id", 3, "invalid_currency_id"},
    };
    for (const Case& c : cases) {
        auto ok = make_bank_balance_json();
        ok[c.key] = std::string(c.max_len, 'x');
        ASSERT_TRUE(parse_td_bank_balance_req(dump_bank_balance(ok), &req, &error))
            << c.key << " error=" << error;

        auto too_long = make_bank_balance_json();
        too_long[c.key] = std::string(c.max_len + 1, 'y');
        EXPECT_FALSE(parse_td_bank_balance_req(dump_bank_balance(too_long), &req, &error)) << c.key;
        EXPECT_EQ(error, c.error_code) << c.key;
        EXPECT_EQ(error.find("yyyy"), std::string::npos) << "error must not echo field value";

        auto empty = make_bank_balance_json();
        empty[c.key] = "";
        if (std::string_view(c.key) == "currency_id") {
            ASSERT_TRUE(parse_td_bank_balance_req(dump_bank_balance(empty), &req, &error)) << error;
            EXPECT_EQ(req.currency_id, "CNY");
        } else {
            EXPECT_FALSE(parse_td_bank_balance_req(dump_bank_balance(empty), &req, &error))
                << c.key;
            EXPECT_EQ(error, c.error_code) << c.key;
        }

        for (const auto& bad_type : {nlohmann::json(123), nlohmann::json(true),
                                     nlohmann::json(nullptr), nlohmann::json::object()}) {
            auto wrong_type = make_bank_balance_json();
            wrong_type[c.key] = bad_type;
            EXPECT_FALSE(parse_td_bank_balance_req(dump_bank_balance(wrong_type), &req, &error))
                << c.key;
            EXPECT_EQ(error, c.error_code) << c.key;
        }
    }
}

TEST(ParseTdBankBalanceReqTest, PasswordNeverAppearsInError) {
    TdBankBalanceReq req;
    std::string error;
    auto long_bank = make_bank_balance_json();
    long_bank["bank_password"] = std::string(41, 'B');
    EXPECT_FALSE(parse_td_bank_balance_req(dump_bank_balance(long_bank), &req, &error));
    EXPECT_EQ(error, "invalid_bank_password");
    EXPECT_EQ(error.find('B'), std::string::npos);
    auto long_future = make_bank_balance_json();
    long_future["future_password"] = std::string(41, 'F');
    EXPECT_FALSE(parse_td_bank_balance_req(dump_bank_balance(long_future), &req, &error));
    EXPECT_EQ(error, "invalid_future_password");
    EXPECT_EQ(error.find('F'), std::string::npos);
    auto null_pass = make_bank_balance_json();
    null_pass["bank_password"] = nullptr;
    EXPECT_FALSE(parse_td_bank_balance_req(dump_bank_balance(null_pass), &req, &error));
    EXPECT_EQ(error, "invalid_bank_password");
}

TEST(ParseTdBankBalanceReqTest, UnknownFieldsIgnoredAndInvalidShapesRejected) {
    TdBankBalanceReq req;
    std::string error;
    auto with_extra = make_bank_balance_json();
    with_extra["extra"] = nlohmann::json::object({{"nested", true}});
    with_extra["another"] = "ignored";
    ASSERT_TRUE(parse_td_bank_balance_req(dump_bank_balance(with_extra), &req, &error)) << error;

    EXPECT_FALSE(parse_td_bank_balance_req("{not-json", &req, &error));
    EXPECT_EQ(error, "invalid_json");
    for (const char* payload : {"null", "[]", "\"text\"", "123", "true"}) {
        EXPECT_FALSE(parse_td_bank_balance_req(payload, &req, &error)) << payload;
        EXPECT_EQ(error, "payload_not_object") << payload;
    }
    // 任意位置 null 一律拒绝（含未知嵌套字段）。
    auto nested_null = make_bank_balance_json();
    nested_null["extra"] = nlohmann::json{{"a", nlohmann::json::array({1, nullptr})}};
    EXPECT_FALSE(parse_td_bank_balance_req(dump_bank_balance(nested_null), &req, &error));
    EXPECT_EQ(error, "invalid_json");
    // 失败不修改 *out。
    TdBankBalanceReq untouched;
    untouched.request_id = 777;
    untouched.account_id = "keep";
    auto bad = make_bank_balance_json();
    bad["bank_id"] = "";
    EXPECT_FALSE(parse_td_bank_balance_req(dump_bank_balance(bad), &untouched, &error));
    EXPECT_EQ(untouched.request_id, 777);
    EXPECT_EQ(untouched.account_id, "keep");
    EXPECT_FALSE(
        parse_td_bank_balance_req(dump_bank_balance(make_bank_balance_json()), nullptr, &error));
    EXPECT_EQ(error, "null_output");
}

}  // namespace dztrader::ctp
