// td_api_pure_test: 纯函数单元测试（apply_config_op / find_current_account_in /
// find_account_in / parse_td_refresh_req 等）。这些自由函数实现在 td_api_pure.cpp,
// 不依赖 TdApi 类和 CTP 头文件, 因此测试目标无需链接 dztd_ctp_api。

#include "td/td_api_pure.h"  // 纯函数声明唯一源（不依赖 TdApi 类和 CTP 头文件）

#include <algorithm>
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
    EXPECT_EQ(
        *cfg.ext.rules.auto_sequence,
        (std::vector<DzPositionEffect>{DZ_POSITION_EFFECT_CLOSE_TODAY, DZ_POSITION_EFFECT_OPEN}));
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
