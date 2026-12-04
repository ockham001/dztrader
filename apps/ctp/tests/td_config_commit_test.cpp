/**
 * @file td_config_commit_test.cpp
 * @brief 配置变更的原子提交时序（#579 / ADR 0068 决策 4/12）。
 *
 * 本票最容易写反的是**顺序**：拍平（= 交易行为改变）必须排在配置保存成功之后。写反了不会
 * 有任何编译或运行期报错，只会在「磁盘满 / 目录只读」的那一次留下「行为已变但配置回滚」的
 * 分裂态——配置界面显示旧值，下单却按新规则走。因此顺序必须用**注入保存失败**的用例证伪，
 * 而不是读代码确认（`docs/unit-test-standard.md` §1.1 判定的失效测试形态）。
 *
 * 测的判据：
 * - 保存失败 → `*current` 不变、`on_applied` 不被调用（= 没拍平、没拆会话）；
 * - op 非法 / 校验失败 → 同上；
 * - 保存成功 → 配置生效且 `on_applied` **恰好一次**，回调看到的已是新配置；
 * - 三个新 op（全局/品种/合约层规则）同样走这条时序。
 */

#include <gtest/gtest.h>

#include <array>

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "td/td_config.h"
#include "td/td_config_commit.h"

namespace dztrader::ctp {
namespace {

/// 一份能通过 `validate()` 的最小配置（一个账户 + 必需连接参数）。
TdConfig make_valid_config() {
    TdConfig cfg;
    AccountConfig account;
    account.account_id = "acc1";
    account.ext.broker_id = "9999";
    account.ext.password = "secret";
    cfg.accounts.push_back(std::move(account));
    return cfg;
}

TdConfigOpReq make_req(TdConfigOp op, nlohmann::json params) {
    TdConfigOpReq req;
    req.op = op;
    req.params = std::move(params);
    return req;
}

/// 统计「生效回调」（生产上 = 拍平 + 拆会话）被调用的次数与最后一次看到的配置。
struct AppliedSpy {
    int calls = 0;
    TdConfig last_seen;

    ConfigAppliedFn fn() {
        return [this](const TdConfig& cfg) {
            ++calls;
            last_seen = cfg;
        };
    }
};

/// 持久化回调的注入形态：成功时把候选配置记下来（证明「落盘的确实是候选值」），
/// 失败时写入错误原因。
struct PersistSpy {
    bool ok = true;
    int calls = 0;
    TdConfig last_candidate;
    std::string error = "simulated disk failure";
    std::vector<TdConfig> written;  ///< 落盘历史（断言只写一次）

    ConfigPersistFn fn() {
        return [this](const TdConfig& cfg, std::string* err) {
            ++calls;
            if (!ok) {
                if (err != nullptr) {
                    *err = error;
                }
                return false;
            }
            last_candidate = cfg;
            written.push_back(cfg);
            return true;
        };
    }
};

// ============================================================================
// 保存失败：行为与配置都不变
// ============================================================================

TEST(ConfigCommitTest, SaveFailureKeepsConfigAndNeverFlattens) {
    TdConfig current = make_valid_config();
    current.product_rules["IF"].max_order_volume = 10;  // 旧值
    const TdConfig before = current;

    PersistSpy persist;
    persist.ok = false;
    AppliedSpy applied;

    const auto outcome = commit_config_change(
        &current,
        make_req(TdConfigOp::SetProductRules,
                 nlohmann::json{{"product_id", "IF"}, {"rules", {{"max_order_volume", 3}}}}),
        persist.fn(), applied.fn());

    EXPECT_EQ(outcome.result, ConfigCommitResult::SaveRejected);
    EXPECT_EQ(outcome.detail, "simulated disk failure");
    // 内存配置没有被「先应用再回滚」——它从头到尾没动过。
    EXPECT_EQ(current.product_rules.at("IF").max_order_volume, 10);
    EXPECT_EQ(current.accounts.size(), before.accounts.size());
    EXPECT_EQ(current.accounts.front().account_id, before.accounts.front().account_id);
    // **拍平绝不能在保存失败时发生**（本票的核心约束）。
    EXPECT_EQ(applied.calls, 0);
    EXPECT_EQ(persist.calls, 1);
}

TEST(ConfigCommitTest, GlobalRulesChangeIsNotVisibleWhenSaveFails) {
    TdConfig current = make_valid_config();
    const auto before_sequence = current.ext.rules.auto_sequence;

    PersistSpy persist;
    persist.ok = false;
    AppliedSpy applied;

    const auto outcome = commit_config_change(
        &current,
        make_req(
            TdConfigOp::SetExt,
            nlohmann::json{
                {"ext",
                 {{"rules", {{"auto_sequence", nlohmann::json::array({"CloseToday", "Open"})}}}}}}),
        persist.fn(), applied.fn());

    EXPECT_EQ(outcome.result, ConfigCommitResult::SaveRejected);
    EXPECT_EQ(current.ext.rules.auto_sequence, before_sequence);
    EXPECT_EQ(applied.calls, 0);
}

// ============================================================================
// op 非法 / 校验失败：同样是整次不生效
// ============================================================================

TEST(ConfigCommitTest, InvalidOpKeepsConfigUnchanged) {
    TdConfig current = make_valid_config();
    PersistSpy persist;
    AppliedSpy applied;

    // 重复 AddAccount：apply_config_op 抛 invalid_argument。
    const auto outcome = commit_config_change(
        &current, make_req(TdConfigOp::AddAccount, nlohmann::json{{"account_id", "acc1"}}),
        persist.fn(), applied.fn());

    EXPECT_EQ(outcome.result, ConfigCommitResult::OpRejected);
    EXPECT_FALSE(outcome.detail.empty());
    EXPECT_EQ(current.accounts.size(), 1u);
    EXPECT_EQ(persist.calls, 0) << "an op rejected before persistence must not touch the disk";
    EXPECT_EQ(applied.calls, 0);
}

TEST(ConfigCommitTest, WrongTypedFieldIsRejectedAsOpErrorNotEscaped) {
    // **回归用例**（#586 审查收敛）：`apply_config_op` 用的是
    // `params.value("key", default)`，键存在但类型不符时抛的是 `nlohmann::json::type_error`
    // ——它不是 `std::invalid_argument`。这个异常此前会**穿过** `commit_config_change` 与
    // `TdApi::apply_config_change`（后者没有 try）一直冒到主循环，把「配置字段类型写错」
    // 炸成进程退出；而契约 td-config §7 要求的是「按内容非法拒绝」。
    //
    // 判据必须走 `commit_config_change`（生产路径的唯一入口），不是 `TdConfig::load`
    // （文件路径的强类型解码本来就抛，覆盖不到 op 路径）。
    TdConfig current = make_valid_config();
    ASSERT_FALSE(current.accounts[0].trading_paused);
    PersistSpy persist;
    AppliedSpy applied;

    // `UpdateAccount` 是 REST §2.9.7 前端改暂停开关的实际路径（body = 它的 params 子集）。
    const auto outcome = commit_config_change(
        &current,
        make_req(TdConfigOp::UpdateAccount,
                 nlohmann::json{{"account_id", "acc1"}, {"trading_paused", "yes"}}),
        persist.fn(), applied.fn());

    EXPECT_EQ(outcome.result, ConfigCommitResult::OpRejected)
        << "a wrong-typed field must be rejected, not escape as an uncaught exception";
    EXPECT_FALSE(outcome.detail.empty()) << "the failure reason must reach the log";
    EXPECT_FALSE(current.accounts[0].trading_paused) << "a rejected op must not change state";
    EXPECT_EQ(persist.calls, 0) << "an op rejected before persistence must not touch the disk";
    EXPECT_EQ(applied.calls, 0);
}

TEST(ConfigCommitTest, ValidateFailureKeepsConfigUnchanged) {
    TdConfig current = make_valid_config();
    PersistSpy persist;
    AppliedSpy applied;

    // 新增账户缺 broker_id：op 本身合法（没重复），由 validate 拒绝。
    const auto outcome = commit_config_change(
        &current, make_req(TdConfigOp::AddAccount, nlohmann::json{{"account_id", "acc2"}}),
        persist.fn(), applied.fn());

    EXPECT_EQ(outcome.result, ConfigCommitResult::ValidateRejected);
    EXPECT_EQ(current.accounts.size(), 1u);
    EXPECT_EQ(persist.calls, 0);
    EXPECT_EQ(applied.calls, 0);
}

TEST(ConfigCommitTest, StateProtectionRejectsBeforePersisting) {
    // 契约 td-config §2.1：`requires_idle` 的 op 在会话活跃时拒绝。判定必须夹在校验之后、
    // 持久化之前——否则「先落盘再拒绝」留下磁盘新值 / 内存旧值 / 界面旧值的三方分裂。
    TdConfig current = make_valid_config();
    const TdConfig before = current;
    PersistSpy persist;
    AppliedSpy applied;
    int checks = 0;

    const auto outcome = commit_config_change(
        &current,
        make_req(TdConfigOp::SetQryIntervals, nlohmann::json{{"qry_min_interval_ms", 900}}),
        persist.fn(), applied.fn(), [&checks]() -> std::optional<ConfigCommitOutcome> {
            ++checks;
            ConfigCommitOutcome rejection;
            rejection.result = ConfigCommitResult::StateRejected;
            rejection.detail = "acc1";
            return rejection;
        });

    EXPECT_EQ(outcome.result, ConfigCommitResult::StateRejected);
    EXPECT_EQ(outcome.detail, "acc1");
    EXPECT_EQ(checks, 1);
    EXPECT_EQ(persist.calls, 0) << "state protection must reject before the disk is touched";
    EXPECT_EQ(applied.calls, 0);
    EXPECT_EQ(current.qry_min_interval_ms, before.qry_min_interval_ms);
}

TEST(ConfigCommitTest, PrePersistPassIsNotCalledWhenValidationAlreadyFailed) {
    // 顺序守卫：校验先于状态保护（否则文案会从「配置非法」变成「请先登出」，用户改错方向）。
    TdConfig current = make_valid_config();
    PersistSpy persist;
    AppliedSpy applied;
    int checks = 0;

    const auto outcome = commit_config_change(
        &current, make_req(TdConfigOp::AddAccount, nlohmann::json{{"account_id", "acc2"}}),
        persist.fn(), applied.fn(), [&checks]() -> std::optional<ConfigCommitOutcome> {
            ++checks;
            return std::nullopt;
        });

    EXPECT_EQ(outcome.result, ConfigCommitResult::ValidateRejected);
    EXPECT_EQ(checks, 0) << "the pre-persist check must run after validation, not before";
    EXPECT_EQ(persist.calls, 0);
}

TEST(ConfigCommitTest, NewOpsAreValidatedAtomically) {
    TdConfig current = make_valid_config();
    PersistSpy persist;
    AppliedSpy applied;

    // 空 product_id：op 层即拒绝。
    auto outcome = commit_config_change(
        &current,
        make_req(TdConfigOp::SetProductRules,
                 nlohmann::json{{"product_id", ""}, {"rules", {{"max_order_volume", 1}}}}),
        persist.fn(), applied.fn());
    EXPECT_EQ(outcome.result, ConfigCommitResult::OpRejected);
    EXPECT_TRUE(current.product_rules.empty());

    // 负数阈值：op 层通过（类型正确），由 validate 拒绝。
    outcome = commit_config_change(&current,
                                   make_req(TdConfigOp::SetInstrumentRules,
                                            nlohmann::json{{"instrument_id", "IF2606"},
                                                           {"rules", {{"max_order_volume", -5}}}}),
                                   persist.fn(), applied.fn());
    EXPECT_EQ(outcome.result, ConfigCommitResult::ValidateRejected);
    EXPECT_TRUE(current.instrument_rules.empty());
    EXPECT_EQ(applied.calls, 0);
}

// ============================================================================
// 保存成功：配置生效 + 拍平恰好一次
// ============================================================================

TEST(ConfigCommitTest, IllegalAutoSequencesRejectTheWholeConfigOpWholesale) {
    // **票面 AC1 的端到端形态**：五条非法 AUTO 顺序表经配置 op 写入时，必须
    // (a) 被拒、(b) **整次 op 不生效**——配置内存没变、磁盘没写、拍平没跑。
    //
    // 为什么必须在 commit 层而不只在 `validate_trading_rules_layer` 层断言：写入期校验
    // 存在与否，最终要看的是「坏配置能不能进盘」。只测校验函数的话，若哪天有人把它从
    // `validate()` 里摘掉，校验函数本身仍然绿。
    const std::array<nlohmann::json, 5> illegal = {{
        nlohmann::json::array(),                                      // 空表
        nlohmann::json::array({"CloseToday"}),                        // 不以开仓结尾
        nlohmann::json::array({"CloseYesterday", "CloseToday"}),      // 同上（两元素）
        nlohmann::json::array({"CloseToday", "CloseToday", "Open"}),  // 重复
        nlohmann::json::array({"Open", "CloseToday"}),                // 开仓不在末尾
    }};
    for (const auto& sequence : illegal) {
        SCOPED_TRACE(sequence.dump());
        TdConfig current = make_valid_config();
        const auto before_sequence = current.ext.rules.auto_sequence;
        const auto before_products = current.product_rules;
        const auto before_instruments = current.instrument_rules;

        PersistSpy persist;
        AppliedSpy applied;
        const auto outcome = commit_config_change(
            &current,
            make_req(TdConfigOp::SetExt,
                     nlohmann::json{{"ext", {{"rules", {{"auto_sequence", sequence}}}}}}),
            persist.fn(), applied.fn());

        // (a) 被拒：校验失败（不是「op 参数非法」，也不是悄悄应用）。
        EXPECT_EQ(outcome.result, ConfigCommitResult::ValidateRejected) << outcome.detail;
        // (b) 整次不生效：内存三处规则都没变。
        EXPECT_EQ(current.ext.rules.auto_sequence, before_sequence);
        EXPECT_EQ(current.product_rules, before_products);
        EXPECT_EQ(current.instrument_rules, before_instruments);
        // 且没有落盘、没有拍平。
        EXPECT_EQ(persist.calls, 0) << "config must not reach disk when validation fails";
        EXPECT_EQ(applied.calls, 0) << "flattening must not run when validation fails";
    }
}

TEST(ConfigCommitTest, LegalAutoSequencesAreAccepted) {
    // 反向自证：五张合法表（四种票面配置 + `[开仓]`）都能通过，避免把整个 op 写成恒拒。
    // 没有这条，上面那条用例在「一律拒绝」的错误实现下也会全绿。
    for (const auto& sequence :
         {nlohmann::json::array({"Open"}), nlohmann::json::array({"CloseYesterday", "Open"}),
          nlohmann::json::array({"CloseToday", "Open"}),
          nlohmann::json::array({"CloseYesterday", "CloseToday", "Open"}),
          nlohmann::json::array({"CloseToday", "CloseYesterday", "Open"})}) {
        SCOPED_TRACE(sequence.dump());
        TdConfig current = make_valid_config();
        PersistSpy persist;
        AppliedSpy applied;
        const auto outcome = commit_config_change(
            &current,
            make_req(TdConfigOp::SetExt,
                     nlohmann::json{{"ext", {{"rules", {{"auto_sequence", sequence}}}}}}),
            persist.fn(), applied.fn());
        EXPECT_EQ(outcome.result, ConfigCommitResult::Applied) << outcome.detail;
    }
}

TEST(ConfigCommitTest, SaveSuccessAppliesConfigAndFlattensExactlyOnce) {
    TdConfig current = make_valid_config();
    PersistSpy persist;
    AppliedSpy applied;

    const auto outcome = commit_config_change(
        &current,
        make_req(TdConfigOp::SetProductRules,
                 nlohmann::json{{"product_id", "IF"}, {"rules", {{"max_order_volume", 3}}}}),
        persist.fn(), applied.fn());

    EXPECT_EQ(outcome.result, ConfigCommitResult::Applied);
    // 落盘的候选值就是生效值（不存在「写了一份、用的是另一份」）。
    ASSERT_EQ(persist.written.size(), 1u);
    EXPECT_EQ(persist.written[0].product_rules.at("IF").max_order_volume, 3);
    EXPECT_EQ(current.product_rules.at("IF").max_order_volume, 3);
    // 拍平恰好一次，且看得到已生效的新配置。
    EXPECT_EQ(applied.calls, 1);
    EXPECT_EQ(applied.last_seen.product_rules.at("IF").max_order_volume, 3);
}

TEST(ConfigCommitTest, NullRulesRemovesLayerEntry) {
    TdConfig current = make_valid_config();
    current.product_rules["IF"].max_order_volume = 10;
    PersistSpy persist;
    AppliedSpy applied;

    const auto outcome =
        commit_config_change(&current,
                             make_req(TdConfigOp::SetProductRules,
                                      nlohmann::json{{"product_id", "IF"}, {"rules", nullptr}}),
                             persist.fn(), applied.fn());

    EXPECT_EQ(outcome.result, ConfigCommitResult::Applied);
    EXPECT_TRUE(current.product_rules.empty()) << "rules:null must remove the whole layer entry";
    EXPECT_EQ(applied.calls, 1);
}

TEST(ConfigCommitTest, ClearingEveryFieldRemovesTheLayerEntry) {
    // 逐字段清空 = 回到「没配该层」：留一个 `"IF": {}` 会让上报 payload 里出现空层，
    // 与「显式配置成空」混淆。
    TdConfig current = make_valid_config();
    current.instrument_rules["IF2606"].max_order_value = 100.0;
    PersistSpy persist;
    AppliedSpy applied;

    const auto outcome = commit_config_change(
        &current,
        make_req(
            TdConfigOp::SetInstrumentRules,
            nlohmann::json{{"instrument_id", "IF2606"}, {"rules", {{"max_order_value", nullptr}}}}),
        persist.fn(), applied.fn());

    EXPECT_EQ(outcome.result, ConfigCommitResult::Applied);
    EXPECT_TRUE(current.instrument_rules.empty());
}

TEST(ConfigCommitTest, NullTargetIsRejectedWithoutCrash) {
    // 编程错误不应让主循环抛异常（配置变更的既有契约是「永不抛出」）。
    AppliedSpy applied;
    PersistSpy persist;
    const auto outcome = commit_config_change(
        nullptr,
        make_req(TdConfigOp::SetQryIntervals, nlohmann::json{{"qry_min_interval_ms", 900}}),
        persist.fn(), applied.fn());
    EXPECT_EQ(outcome.result, ConfigCommitResult::OpRejected);
    EXPECT_EQ(applied.calls, 0);
}

}  // namespace
}  // namespace dztrader::ctp
