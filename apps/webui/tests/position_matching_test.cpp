/**
 * @file position_matching_test.cpp
 * @brief 持仓匹配纯口径与只读交易库数据源测试（#1126，契约 webui-ws §2.6 / ADR 0091 决策 5）。
 *
 * 纯口径（`PositionMatchingTest`）：净仓公式（Long/Short/Net、frozen 不参与）、差值符号与
 * 无容差、多策略求和与零和键、锁仓/未挂策略/策略单边纳入、Unknown 与不可识别方向、
 * 无快照账户 unknown、范围过滤、排序、STG issues/level 与 JSON 形状、仪表盘账户范围
 * 共享 helper（`td_dashboard_account_scope`）分支。
 * 数据源（`PositionMatchingSourceTest`）：真 schema trade.db（`tdstore::ensure_trade_db` +
 * 共享行夹具），覆盖各账户锚点日（positions 与 trading_accounts 取 MAX）、非锚点日排除、
 * `volume > 0` 过滤、frozen 不影响、账户范围过滤、无快照账户、trading_accounts-only 快照、
 * 原始文本方向行，以及缺库 / 空路径 / schema 不符 / 缺表查询失败的原因码与中文原因。
 */

#include "position_matching.h"
#include "position_matching_source.h"
#include "td_account_registry.h"
#include "td_account_scope.h"
#include "td_position_row_writer.h"
#include "td_read_db.h"
#include "test_temp_dir.h"

#include <dztrader/tdstore/trade_db.h>
#include <gtest/gtest.h>
#include <sqlite3.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace dztrader::webui {
namespace {

ActualPositionRow make_row(std::string account_id,
                           std::string instrument_id,
                           std::string direction,
                           std::int64_t volume) {
    return ActualPositionRow{.account_id = std::move(account_id),
                             .instrument_id = std::move(instrument_id),
                             .direction = std::move(direction),
                             .volume = volume};
}

platform::LogicalPositionAggregate make_aggregate(std::string account_id,
                                                  std::string instrument_id,
                                                  std::int64_t net_volume) {
    return platform::LogicalPositionAggregate{.account_id = std::move(account_id),
                                              .instrument_id = std::move(instrument_id),
                                              .net_volume = net_volume};
}

void expect_position(const PositionMatch& match,
                     const std::string& account_id,
                     const std::string& instrument_id,
                     std::optional<std::int64_t> actual_net,
                     std::int64_t strategy_net,
                     std::optional<std::int64_t> position_diff,
                     const std::string& status,
                     bool unknown_direction = false) {
    EXPECT_EQ(match.account_id, account_id);
    EXPECT_EQ(match.instrument_id, instrument_id);
    EXPECT_EQ(match.actual_net, actual_net);
    EXPECT_EQ(match.strategy_net, strategy_net);
    EXPECT_EQ(match.position_diff, position_diff);
    EXPECT_EQ(match.status, status);
    EXPECT_EQ(match.unknown_direction, unknown_direction);
}

const SystemAlertIssue* find_issue(const SystemAlertCheck& check, std::string_view key) {
    for (const auto& issue : check.issues) {
        if (issue.key == key) {
            return &issue;
        }
    }
    return nullptr;
}

bool issues_mention(const SystemAlertCheck& check, std::string_view needle) {
    for (const auto& issue : check.issues) {
        if (issue.key.find(needle) != std::string::npos ||
            issue.text.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// ===== 纯口径 =====

TEST(PositionMatchingTest, ParseDirectionAcceptsNumericAndNameText) {
    EXPECT_EQ(parse_position_direction("1"), PositionDirection::Long);
    EXPECT_EQ(parse_position_direction("Long"), PositionDirection::Long);
    EXPECT_EQ(parse_position_direction("-1"), PositionDirection::Short);
    EXPECT_EQ(parse_position_direction("Short"), PositionDirection::Short);
    EXPECT_EQ(parse_position_direction("0"), PositionDirection::Net);
    EXPECT_EQ(parse_position_direction("Net"), PositionDirection::Net);
    EXPECT_EQ(parse_position_direction("-128"), PositionDirection::Unknown);
    EXPECT_EQ(parse_position_direction("Unknown"), PositionDirection::Unknown);
    EXPECT_EQ(parse_position_direction(""), PositionDirection::Unrecognized);
    EXPECT_EQ(parse_position_direction("Long "), PositionDirection::Unrecognized);
    EXPECT_EQ(parse_position_direction("Bogus"), PositionDirection::Unrecognized);
}

TEST(PositionMatchingTest, DashboardAccountScopeUsesRegistryWhenAvailableElseOnline) {
    TdAccountRegistry registry;
    const std::vector<std::string> online = {"acc_b", "acc_a"};
    // 未装配（空指针）或注册表不可用（无配置帧且无条目）→ 回退在线（Ready）集合
    EXPECT_EQ(td_dashboard_account_scope(nullptr, online), online);
    EXPECT_EQ(td_dashboard_account_scope(&registry, online), online);

    // 注册表可用 → 取 account_ids（按 account_id 升序；不看启用状态、不混入在线集合）
    std::vector<TdAccountRegistryEntry> entries = {
        TdAccountRegistryEntry{
            .account_id = "acc_b", .gateway = "dztd_ctp", .account_name = "", .enabled = true},
        TdAccountRegistryEntry{
            .account_id = "acc_a", .gateway = "dztd_ctp", .account_name = "", .enabled = false},
    };
    (void)registry.reconcile_gateway("dztd_ctp", entries);
    EXPECT_EQ(td_dashboard_account_scope(&registry, {"acc_online"}),
              (std::vector<std::string>{"acc_a", "acc_b"}));
}

TEST(PositionMatchingTest, SourceOpenFailureReasonTextCoversCodes) {
    EXPECT_EQ(position_source_open_failure_text(kTdReasonNotFound), "交易库不存在");
    EXPECT_EQ(position_source_open_failure_text(kTdReasonSchemaMismatch), "交易库 schema 版本不符");
    EXPECT_EQ(position_source_open_failure_text(kTdReasonOpenFailed), "交易库打开失败");
    EXPECT_EQ(position_source_open_failure_text(kTdReasonBusy), "交易库繁忙");
    EXPECT_EQ(position_source_open_failure_text(kTdReasonQueryFailed), "交易库查询失败");
    EXPECT_EQ(position_source_open_failure_text("unexpected_reason"), "交易库打开失败");
}

TEST(PositionMatchingTest, NetFormulaIncludesLongShortAndNetRows) {
    const std::vector<ActualPositionRow> rows = {
        make_row("acc_a", "rb2601", "1", 2),
        make_row("acc_a", "rb2601", "1", 3),
        make_row("acc_a", "rb2601", "-1", 1),
        make_row("acc_a", "rb2601", "0", 4),
    };
    const std::vector<platform::LogicalPositionAggregate> aggregates = {
        make_aggregate("acc_a", "rb2601", 8),
    };
    const PositionMatchingResult result =
        evaluate_position_matching(rows, std::set<std::string>{"acc_a"}, aggregates, {"acc_a"});

    ASSERT_EQ(result.positions.size(), 1u);
    // actual = (2 + 3) - 1 + 4 = 8；strategy = 8 → diff 0（无容差）
    expect_position(result.positions[0], "acc_a", "rb2601", 8, 8, 0, kPositionStatusMatched);
    EXPECT_EQ(result.stg.level, "normal");
    EXPECT_TRUE(result.stg.issues.empty());
}

TEST(PositionMatchingTest, DiffSignAndZeroTolerance) {
    const std::vector<ActualPositionRow> rows = {
        make_row("acc_a", "rb2601", "1", 2),
        make_row("acc_a", "rb2602", "1", 5),
        make_row("acc_a", "rb2603", "1", 2),
        make_row("acc_a", "rb2604", "1", 1),
    };
    const std::vector<platform::LogicalPositionAggregate> aggregates = {
        make_aggregate("acc_a", "rb2601", 5),
        make_aggregate("acc_a", "rb2602", 2),
        make_aggregate("acc_a", "rb2603", 3),
        make_aggregate("acc_a", "rb2604", 1),
    };
    const PositionMatchingResult result =
        evaluate_position_matching(rows, std::set<std::string>{"acc_a"}, aggregates, {"acc_a"});

    ASSERT_EQ(result.positions.size(), 4u);
    // 正差值 = 需买；负差值 = 需卖；差 1 即不匹配（无容差）
    expect_position(result.positions[0], "acc_a", "rb2601", 2, 5, 3, kPositionStatusMismatched);
    expect_position(result.positions[1], "acc_a", "rb2602", 5, 2, -3, kPositionStatusMismatched);
    expect_position(result.positions[2], "acc_a", "rb2603", 2, 3, 1, kPositionStatusMismatched);
    expect_position(result.positions[3], "acc_a", "rb2604", 1, 1, 0, kPositionStatusMatched);
    EXPECT_EQ(result.stg.level, "warn");
    ASSERT_EQ(result.stg.issues.size(), 3u);
    const SystemAlertIssue* buy_issue =
        find_issue(result.stg, "stg_position_mismatch_acc_a_rb2601");
    ASSERT_NE(buy_issue, nullptr);
    EXPECT_EQ(buy_issue->level, "warn");
    EXPECT_NE(buy_issue->text.find("账户 acc_a"), std::string::npos);
    EXPECT_NE(buy_issue->text.find("合约 rb2601"), std::string::npos);
    EXPECT_NE(buy_issue->text.find("实际净仓 2"), std::string::npos);
    EXPECT_NE(buy_issue->text.find("策略净仓 5"), std::string::npos);
    EXPECT_NE(buy_issue->text.find("差值 3"), std::string::npos);
    EXPECT_NE(buy_issue->text.find("需买"), std::string::npos);
    const SystemAlertIssue* sell_issue =
        find_issue(result.stg, "stg_position_mismatch_acc_a_rb2602");
    ASSERT_NE(sell_issue, nullptr);
    EXPECT_NE(sell_issue->text.find("差值 -3"), std::string::npos);
    EXPECT_NE(sell_issue->text.find("需卖"), std::string::npos);
}

TEST(PositionMatchingTest, MultiStrategySumsAndZeroSumKeyIncluded) {
    // rb2601：多策略 5 + (-3) = 2，与实际 2 匹配
    // rb2602：多策略 3 + (-3) = 0（零和键仍输出）→ 纳入并匹配
    // rb2603：仅策略 4 + (-1) = 3（无实际行）→ 合成行，actual 0，不匹配
    const std::vector<ActualPositionRow> rows = {
        make_row("acc_a", "rb2601", "1", 2),
    };
    const std::vector<platform::LogicalPositionAggregate> aggregates = {
        make_aggregate("acc_a", "rb2601", 5), make_aggregate("acc_a", "rb2601", -3),
        make_aggregate("acc_a", "rb2602", 3), make_aggregate("acc_a", "rb2602", -3),
        make_aggregate("acc_a", "rb2603", 4), make_aggregate("acc_a", "rb2603", -1),
    };
    const PositionMatchingResult result =
        evaluate_position_matching(rows, std::set<std::string>{"acc_a"}, aggregates, {"acc_a"});

    ASSERT_EQ(result.positions.size(), 3u);
    expect_position(result.positions[0], "acc_a", "rb2601", 2, 2, 0, kPositionStatusMatched);
    expect_position(result.positions[1], "acc_a", "rb2602", 0, 0, 0, kPositionStatusMatched);
    expect_position(result.positions[2], "acc_a", "rb2603", 0, 3, 3, kPositionStatusMismatched);
    EXPECT_EQ(result.stg.level, "warn");
    ASSERT_EQ(result.stg.issues.size(), 1u);
    EXPECT_EQ(result.stg.issues[0].key, "stg_position_mismatch_acc_a_rb2603");
}

TEST(PositionMatchingTest, LockedPositionNetZeroIncludedAndMatched) {
    const std::vector<ActualPositionRow> rows = {
        make_row("acc_a", "rb2601", "1", 2),
        make_row("acc_a", "rb2601", "-1", 2),
    };
    const PositionMatchingResult result =
        evaluate_position_matching(rows, std::set<std::string>{"acc_a"}, {}, {"acc_a"});

    ASSERT_EQ(result.positions.size(), 1u);
    expect_position(result.positions[0], "acc_a", "rb2601", 0, 0, 0, kPositionStatusMatched);
    EXPECT_EQ(result.stg.level, "normal");
    EXPECT_TRUE(result.stg.issues.empty());
}

TEST(PositionMatchingTest, AccountWithoutStrategyStillIncluded) {
    const std::vector<ActualPositionRow> rows = {
        make_row("acc_nostrategy", "rb2601", "1", 2),
    };
    const PositionMatchingResult result = evaluate_position_matching(
        rows, std::set<std::string>{"acc_nostrategy"}, {}, {"acc_nostrategy"});

    ASSERT_EQ(result.positions.size(), 1u);
    expect_position(result.positions[0], "acc_nostrategy", "rb2601", 2, 0, -2,
                    kPositionStatusMismatched);
    EXPECT_EQ(result.stg.level, "warn");
    ASSERT_EQ(result.stg.issues.size(), 1u);
    EXPECT_EQ(result.stg.issues[0].key, "stg_position_mismatch_acc_nostrategy_rb2601");
}

TEST(PositionMatchingTest, StrategyOnlyKeySynthesizedMismatched) {
    const std::vector<platform::LogicalPositionAggregate> aggregates = {
        make_aggregate("acc_a", "rb2601", 2),
    };
    const PositionMatchingResult result =
        evaluate_position_matching({}, std::set<std::string>{"acc_a"}, aggregates, {"acc_a"});

    ASSERT_EQ(result.positions.size(), 1u);
    expect_position(result.positions[0], "acc_a", "rb2601", 0, 2, 2, kPositionStatusMismatched);
    EXPECT_EQ(result.stg.level, "warn");
}

TEST(PositionMatchingTest, ScopeFiltersActualRowsAndStrategyKeys) {
    // 离线 / 未启用账户只要在仪表盘账户范围内就参与（范围不看在线/启用状态）
    const std::vector<ActualPositionRow> rows = {
        make_row("acc_offline", "rb2601", "1", 1),
        make_row("acc_deleted", "rb2601", "1", 9),
    };
    const std::vector<platform::LogicalPositionAggregate> aggregates = {
        make_aggregate("acc_offline", "rb2601", 1),
        make_aggregate("acc_deleted", "rb2601", 9),
        make_aggregate("acc_out_of_scope", "rb2601", 7),
    };
    const PositionMatchingResult result = evaluate_position_matching(
        rows, std::set<std::string>{"acc_offline", "acc_deleted"}, aggregates, {"acc_offline"});

    ASSERT_EQ(result.positions.size(), 1u);
    expect_position(result.positions[0], "acc_offline", "rb2601", 1, 1, 0, kPositionStatusMatched);
    EXPECT_FALSE(issues_mention(result.stg, "acc_deleted"));
    EXPECT_FALSE(issues_mention(result.stg, "acc_out_of_scope"));
}

TEST(PositionMatchingTest, UnknownAndUnrecognizedDirectionsAreConservativeMismatch) {
    const std::vector<ActualPositionRow> rows = {
        make_row("acc_a", "rb2601", "-128", 2),
        make_row("acc_a", "rb2602", "Unknown", 1),
        make_row("acc_a", "rb2603", "Bogus", 3),
        make_row("acc_a", "rb2604", "1", 1),
    };
    const std::vector<platform::LogicalPositionAggregate> aggregates = {
        make_aggregate("acc_a", "rb2601", 3),
        make_aggregate("acc_a", "rb2604", 1),
    };
    const PositionMatchingResult result =
        evaluate_position_matching(rows, std::set<std::string>{"acc_a"}, aggregates, {"acc_a"});

    ASSERT_EQ(result.positions.size(), 4u);
    // Unknown 方向：actual/diff 为null、status mismatched、unknown_direction=true（不折算 0）
    expect_position(result.positions[0], "acc_a", "rb2601", std::nullopt, 3, std::nullopt,
                    kPositionStatusMismatched, true);
    expect_position(result.positions[1], "acc_a", "rb2602", std::nullopt, 0, std::nullopt,
                    kPositionStatusMismatched, true);
    expect_position(result.positions[2], "acc_a", "rb2603", std::nullopt, 0, std::nullopt,
                    kPositionStatusMismatched, true);
    expect_position(result.positions[3], "acc_a", "rb2604", 1, 1, 0, kPositionStatusMatched);
    EXPECT_EQ(result.stg.level, "warn");
    ASSERT_EQ(result.stg.issues.size(), 3u);

    const SystemAlertIssue* unknown_direction_issue =
        find_issue(result.stg, "stg_position_unknown_direction_acc_a_rb2601");
    ASSERT_NE(unknown_direction_issue, nullptr);
    EXPECT_EQ(unknown_direction_issue->level, "warn");
    EXPECT_NE(unknown_direction_issue->text.find("账户 acc_a"), std::string::npos);
    EXPECT_NE(unknown_direction_issue->text.find("合约 rb2601"), std::string::npos);
    EXPECT_NE(unknown_direction_issue->text.find("未知方向"), std::string::npos);
    EXPECT_NE(unknown_direction_issue->text.find("不可判定"), std::string::npos);
    EXPECT_NE(unknown_direction_issue->text.find("策略净仓 3"), std::string::npos);
    EXPECT_EQ(unknown_direction_issue->text.find("null"), std::string::npos);
    EXPECT_FALSE(find_issue(result.stg, "stg_position_mismatch_acc_a_rb2601") != nullptr);
}

TEST(PositionMatchingTest, UnknownDirectionWithLongRowStillConservativeMismatch) {
    // 同一键既有 Long 又有 Unknown：不得折算 0 或忽略 Unknown 行
    const std::vector<ActualPositionRow> rows = {
        make_row("acc_a", "rb2601", "1", 2),
        make_row("acc_a", "rb2601", "-128", 1),
    };
    const PositionMatchingResult result =
        evaluate_position_matching(rows, std::set<std::string>{"acc_a"}, {}, {"acc_a"});

    ASSERT_EQ(result.positions.size(), 1u);
    expect_position(result.positions[0], "acc_a", "rb2601", std::nullopt, 0, std::nullopt,
                    kPositionStatusMismatched, true);
}

TEST(PositionMatchingTest, NoSnapshotAccountWithStrategyIsUnknown) {
    const std::vector<platform::LogicalPositionAggregate> aggregates = {
        make_aggregate("acc_old", "rb2601", 2),
    };
    const PositionMatchingResult result =
        evaluate_position_matching({}, {}, aggregates, {"acc_old"});

    ASSERT_EQ(result.positions.size(), 1u);
    expect_position(result.positions[0], "acc_old", "rb2601", std::nullopt, 2, std::nullopt,
                    kPositionStatusUnknown);
    EXPECT_EQ(result.stg.level, "unknown");
    ASSERT_EQ(result.stg.issues.size(), 1u);
    EXPECT_EQ(result.stg.issues[0].key, "stg_position_unknown_acc_old_rb2601");
    EXPECT_EQ(result.stg.issues[0].level, "unknown");
    EXPECT_NE(result.stg.issues[0].text.find("账户 acc_old"), std::string::npos);
    EXPECT_NE(result.stg.issues[0].text.find("合约 rb2601"), std::string::npos);
    EXPECT_NE(result.stg.issues[0].text.find("无持仓快照"), std::string::npos);
    EXPECT_NE(result.stg.issues[0].text.find("不可判定"), std::string::npos);
    EXPECT_NE(result.stg.issues[0].text.find("策略净仓 2"), std::string::npos);
    EXPECT_EQ(result.stg.issues[0].text.find("null"), std::string::npos);
}

TEST(PositionMatchingTest, NoSnapshotAndNoStrategyProducesNoRow) {
    const PositionMatchingResult result =
        evaluate_position_matching({}, /*snapshot_accounts=*/{}, {}, {"acc_old"});
    EXPECT_TRUE(result.positions.empty());
    EXPECT_TRUE(result.stg.issues.empty());
    EXPECT_EQ(result.stg.level, "normal");
}

TEST(PositionMatchingTest, RowsSortedByAccountThenInstrument) {
    const std::vector<ActualPositionRow> rows = {
        make_row("acc_b", "rb2601", "1", 1),
        make_row("acc_a", "rb2610", "1", 1),
        make_row("acc_a", "rb2601", "1", 1),
    };
    const std::vector<platform::LogicalPositionAggregate> aggregates = {
        make_aggregate("acc_b", "rb2601", 1),
        make_aggregate("acc_a", "rb2610", 1),
        make_aggregate("acc_a", "rb2601", 1),
    };
    const PositionMatchingResult result = evaluate_position_matching(
        rows, std::set<std::string>{"acc_a", "acc_b"}, aggregates, {"acc_a", "acc_b"});

    ASSERT_EQ(result.positions.size(), 3u);
    expect_position(result.positions[0], "acc_a", "rb2601", 1, 1, 0, kPositionStatusMatched);
    expect_position(result.positions[1], "acc_a", "rb2610", 1, 1, 0, kPositionStatusMatched);
    expect_position(result.positions[2], "acc_b", "rb2601", 1, 1, 0, kPositionStatusMatched);
}

TEST(PositionMatchingTest, StgLevelNormalUnknownAndMixedAggregation) {
    // 仅 unknown → unknown
    const PositionMatchingResult only_unknown =
        evaluate_position_matching({}, {}, {make_aggregate("acc_old", "rb2601", 2)}, {"acc_old"});
    EXPECT_EQ(only_unknown.stg.level, "unknown");
    ASSERT_EQ(only_unknown.stg.issues.size(), 1u);
    EXPECT_EQ(only_unknown.stg.issues[0].level, "unknown");

    // unknown + mismatch → warn（任一 warn 聚合为 warn），两项 issue 都保留
    const PositionMatchingResult mixed = evaluate_position_matching(
        {make_row("acc_a", "rb2601", "1", 2)}, {"acc_a"},
        {make_aggregate("acc_a", "rb2601", 0), make_aggregate("acc_old", "rb2610", 1)},
        {"acc_a", "acc_old"});
    EXPECT_EQ(mixed.stg.level, "warn");
    ASSERT_EQ(mixed.stg.issues.size(), 2u);
    EXPECT_EQ(mixed.stg.issues[0].key, "stg_position_mismatch_acc_a_rb2601");
    EXPECT_EQ(mixed.stg.issues[0].level, "warn");
    EXPECT_EQ(mixed.stg.issues[1].key, "stg_position_unknown_acc_old_rb2610");
    EXPECT_EQ(mixed.stg.issues[1].level, "unknown");
}

TEST(PositionMatchingTest, JsonShapeOmitsUnknownDirectionUnlessTrue) {
    const PositionMatchingResult result = evaluate_position_matching(
        {make_row("acc_a", "rb0001", "1", 2), make_row("acc_a", "rb0002", "-128", 1),
         make_row("acc_a", "rb0003", "1", 1)},
        {"acc_a"}, {make_aggregate("acc_a", "rb0001", 2), make_aggregate("acc_old", "rb0004", 1)},
        {"acc_a", "acc_old"});
    ASSERT_EQ(result.positions.size(), 4u);

    const nlohmann::json matched = position_match_to_json(result.positions[0]);
    EXPECT_EQ(matched.at("account_id").get<std::string>(), "acc_a");
    EXPECT_EQ(matched.at("instrument_id").get<std::string>(), "rb0001");
    EXPECT_EQ(matched.at("actual_net").get<std::int64_t>(), 2);
    EXPECT_EQ(matched.at("strategy_net").get<std::int64_t>(), 2);
    EXPECT_EQ(matched.at("position_diff").get<std::int64_t>(), 0);
    EXPECT_EQ(matched.at("status").get<std::string>(), "matched");
    EXPECT_FALSE(matched.contains("unknown_direction"));

    const nlohmann::json unknown_direction = position_match_to_json(result.positions[1]);
    EXPECT_TRUE(unknown_direction.at("actual_net").is_null());
    EXPECT_TRUE(unknown_direction.at("position_diff").is_null());
    EXPECT_EQ(unknown_direction.at("status").get<std::string>(), "mismatched");
    EXPECT_TRUE(unknown_direction.at("unknown_direction").get<bool>());

    const nlohmann::json mismatch = position_match_to_json(result.positions[2]);
    EXPECT_EQ(mismatch.at("actual_net").get<std::int64_t>(), 1);
    EXPECT_EQ(mismatch.at("strategy_net").get<std::int64_t>(), 0);
    EXPECT_EQ(mismatch.at("position_diff").get<std::int64_t>(), -1);
    EXPECT_EQ(mismatch.at("status").get<std::string>(), "mismatched");
    EXPECT_FALSE(mismatch.contains("unknown_direction"));

    const nlohmann::json unknown = position_match_to_json(result.positions[3]);
    EXPECT_TRUE(unknown.at("actual_net").is_null());
    EXPECT_EQ(unknown.at("strategy_net").get<std::int64_t>(), 1);
    EXPECT_TRUE(unknown.at("position_diff").is_null());
    EXPECT_EQ(unknown.at("status").get<std::string>(), "unknown");
    EXPECT_FALSE(unknown.contains("unknown_direction"));
}

// ===== 只读交易库数据源（真 schema） =====

std::string insert_position_raw_direction(const std::string& db_path,
                                          const std::string& account_id,
                                          const std::string& date,
                                          const std::string& instrument_id,
                                          const std::string& direction_text,
                                          int volume) {
    constexpr const char* kSql =
        "INSERT INTO positions (account_id, date, instrument_id, exchange_id, direction,"
        " volume, frozen_volume, today_volume, yd_volume, price, seq, gateway, ext)"
        " VALUES (?,?,?,?,?,?,?,?,?,?,?,?,'{}')";
    sqlite3* db = nullptr;
    if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) {
        const std::string error = db != nullptr ? sqlite3_errmsg(db) : "open failed";
        if (db != nullptr) {
            sqlite3_close(db);
        }
        return "open trade db failed: " + error;
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, kSql, -1, &stmt, nullptr) != SQLITE_OK) {
        const std::string error = sqlite3_errmsg(db);
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return "prepare insert positions failed: " + error;
    }
    sqlite3_bind_text(stmt, 1, account_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, date.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, instrument_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, "SHFE", -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 5, direction_text.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 6, volume);
    sqlite3_bind_int(stmt, 7, 0);
    sqlite3_bind_int(stmt, 8, 0);
    sqlite3_bind_int(stmt, 9, 0);
    sqlite3_bind_double(stmt, 10, 3500.0);
    sqlite3_bind_int64(stmt, 11, 1);
    sqlite3_bind_text(stmt, 12, "dztd_ctp", -1, SQLITE_STATIC);
    std::string error;
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        error = std::string("insert positions failed: ") + sqlite3_errmsg(db);
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return error;
}

class PositionMatchingSourceTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::string db_path_;

    void SetUp() override {
        dir_ = dztrader::test::unique_temp_dir("dz_webui_position_matching_test");
        std::filesystem::create_directories(dir_);
        db_path_ = (dir_ / "trade.db").string();
        (void)dztrader::tdstore::ensure_trade_db(db_path_);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    void insert_position(dztrader::test::TdPositionRowSeed seed) {
        const std::string error = dztrader::test::insert_td_position_row(db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    void insert_position_raw(const std::string& account_id,
                             const std::string& date,
                             const std::string& instrument_id,
                             const std::string& direction_text,
                             int volume) {
        const std::string error = insert_position_raw_direction(
            db_path_, account_id, date, instrument_id, direction_text, volume);
        ASSERT_TRUE(error.empty()) << error;
    }

    void insert_account(dztrader::test::TdTradingAccountRowSeed seed) {
        const std::string error = dztrader::test::insert_td_trading_account_row(db_path_, seed);
        ASSERT_TRUE(error.empty()) << error;
    }

    void exec_sql(const std::string& sql) {
        sqlite3* db = nullptr;
        ASSERT_EQ(SQLITE_OK, sqlite3_open(db_path_.c_str(), &db));
        char* error = nullptr;
        const int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error);
        if (rc != SQLITE_OK) {
            const std::string message = error != nullptr ? error : sqlite3_errmsg(db);
            sqlite3_free(error);
            ADD_FAILURE() << "sqlite3_exec failed: " << message << " | sql=" << sql;
        }
        sqlite3_close(db);
    }
};

TEST_F(PositionMatchingSourceTest, ReadsAnchorDayRowsAndExcludesOtherDaysAndZeroVolume) {
    // ACC1 锚点日 = 20261009（positions 与 trading_accounts 的 MAX(date)）
    insert_position({.account_id = "ACC1",
                     .date = "20261008",
                     .instrument_id = "rb2601",
                     .direction = 1,
                     .volume = 9,
                     .seq = 1});
    insert_position({.account_id = "ACC1",
                     .date = "20261009",
                     .instrument_id = "rb2601",
                     .direction = 1,
                     .volume = 2,
                     .frozen_volume = 1,
                     .seq = 2});
    insert_position({.account_id = "ACC1",
                     .date = "20261009",
                     .instrument_id = "rb2601",
                     .direction = -1,
                     .volume = 1,
                     .frozen_volume = 0,
                     .seq = 3});
    insert_position({.account_id = "ACC1",
                     .date = "20261009",
                     .instrument_id = "rb_zero",
                     .direction = 1,
                     .volume = 0,
                     .seq = 4});

    const PositionSourceResult result = read_position_snapshot(db_path_, {"ACC1"});

    ASSERT_TRUE(result.ok) << result.reason_code << " " << result.reason_text;
    EXPECT_EQ(result.snapshot_accounts, (std::set<std::string>{"ACC1"}));
    ASSERT_EQ(result.rows.size(), 2u);
    // 非锚点日行（20261008）与 volume=0 行（rb_zero）排除；volume 含冻结不扣（2 而非 1）
    // 同键多方向按 direction 文本升序：Short("-1") < Long("1")
    EXPECT_EQ(result.rows[0].account_id, "ACC1");
    EXPECT_EQ(result.rows[0].instrument_id, "rb2601");
    EXPECT_EQ(result.rows[0].direction, "-1");
    EXPECT_EQ(result.rows[0].volume, 1);
    EXPECT_EQ(result.rows[1].account_id, "ACC1");
    EXPECT_EQ(result.rows[1].instrument_id, "rb2601");
    EXPECT_EQ(result.rows[1].direction, "1");
    EXPECT_EQ(result.rows[1].volume, 2);
}

TEST_F(PositionMatchingSourceTest, AnchorDayMergesBothSnapshotTablesAndDetectsSnapshots) {
    // ACC_POS：positions 在 20261009、trading_accounts 在 20261010 → 锚点日 20261010，
    // 09 日的持仓行不属于锚点日，被排除；账户有快照。
    insert_position({.account_id = "ACC_POS",
                     .date = "20261009",
                     .instrument_id = "rb2601",
                     .direction = 1,
                     .volume = 1,
                     .seq = 1});
    insert_account({.account_id = "ACC_POS", .date = "20261010", .seq = 1});
    // ACC_TASSONLY：只有资金快照 → 有快照、无持仓行
    insert_account({.account_id = "ACC_TASSONLY", .date = "20261011", .seq = 1});
    // ACC_ROW：只有持仓快照，锚点日 20261009，会在 09 日被取到
    insert_position({.account_id = "ACC_ROW",
                     .date = "20261009",
                     .instrument_id = "rb2610",
                     .direction = 1,
                     .volume = 4,
                     .seq = 1});
    // ACC_NONE：范围内但两张表都无行 → 无快照（不在 snapshot_accounts）

    const PositionSourceResult result =
        read_position_snapshot(db_path_, {"ACC_POS", "ACC_TASSONLY", "ACC_ROW", "ACC_NONE"});

    ASSERT_TRUE(result.ok) << result.reason_code << " " << result.reason_text;
    EXPECT_EQ(result.snapshot_accounts,
              (std::set<std::string>{"ACC_POS", "ACC_TASSONLY", "ACC_ROW"}));
    ASSERT_EQ(result.rows.size(), 1u);
    EXPECT_EQ(result.rows[0].account_id, "ACC_ROW");
    EXPECT_EQ(result.rows[0].instrument_id, "rb2610");
    EXPECT_EQ(result.rows[0].volume, 4);
}

TEST_F(PositionMatchingSourceTest, ScopeFiltersAccountsOutsideDashboardRange) {
    insert_position({.account_id = "ACC1",
                     .date = "20261009",
                     .instrument_id = "rb2601",
                     .direction = 1,
                     .volume = 2,
                     .seq = 1});
    insert_position({.account_id = "ACC2",
                     .date = "20261009",
                     .instrument_id = "rb2601",
                     .direction = 1,
                     .volume = 5,
                     .seq = 2});
    insert_account({.account_id = "ACC2", .date = "20261009", .seq = 2});

    const PositionSourceResult result = read_position_snapshot(db_path_, {"ACC1"});

    ASSERT_TRUE(result.ok) << result.reason_code << " " << result.reason_text;
    EXPECT_EQ(result.snapshot_accounts, (std::set<std::string>{"ACC1"}));
    ASSERT_EQ(result.rows.size(), 1u);
    EXPECT_EQ(result.rows[0].account_id, "ACC1");
    EXPECT_EQ(result.rows[0].volume, 2);
}

TEST_F(PositionMatchingSourceTest, RawTextDirectionRowsFeedMatcherBoundaries) {
    insert_position_raw("ACC1", "20261009", "rb2601", "Long", 2);
    insert_position_raw("ACC1", "20261009", "rb2602", "Unknown", 1);
    insert_position_raw("ACC1", "20261009", "rb2603", "Bogus", 3);

    const PositionSourceResult source = read_position_snapshot(db_path_, {"ACC1"});
    ASSERT_TRUE(source.ok) << source.reason_code << " " << source.reason_text;
    ASSERT_EQ(source.rows.size(), 3u);
    EXPECT_EQ(source.rows[0].direction, "Long");
    EXPECT_EQ(source.rows[1].direction, "Unknown");
    EXPECT_EQ(source.rows[2].direction, "Bogus");

    const PositionMatchingResult matching = evaluate_position_matching(
        source.rows, source.snapshot_accounts, {make_aggregate("ACC1", "rb2601", 2)}, {"ACC1"});
    ASSERT_EQ(matching.positions.size(), 3u);
    expect_position(matching.positions[0], "ACC1", "rb2601", 2, 2, 0, kPositionStatusMatched);
    expect_position(matching.positions[1], "ACC1", "rb2602", std::nullopt, 0, std::nullopt,
                    kPositionStatusMismatched, true);
    expect_position(matching.positions[2], "ACC1", "rb2603", std::nullopt, 0, std::nullopt,
                    kPositionStatusMismatched, true);
    EXPECT_EQ(matching.stg.level, "warn");
}

TEST_F(PositionMatchingSourceTest, EmptyScopeStillVerifiesDatabaseAvailability) {
    const PositionSourceResult ok_result = read_position_snapshot(db_path_, {});
    ASSERT_TRUE(ok_result.ok);
    EXPECT_TRUE(ok_result.rows.empty());
    EXPECT_TRUE(ok_result.snapshot_accounts.empty());

    const PositionSourceResult missing_result =
        read_position_snapshot((dir_ / "missing.db").string(), {});
    EXPECT_FALSE(missing_result.ok);
    EXPECT_EQ(missing_result.reason_code, kTdReasonNotFound);
    EXPECT_EQ(missing_result.reason_text, "交易库不存在");
}

TEST_F(PositionMatchingSourceTest, MissingAndEmptyPathReportReadableReasons) {
    const PositionSourceResult missing =
        read_position_snapshot((dir_ / "missing.db").string(), {"ACC1"});
    EXPECT_FALSE(missing.ok);
    EXPECT_EQ(missing.reason_code, kTdReasonNotFound);
    EXPECT_EQ(missing.reason_text, "交易库不存在");
    EXPECT_TRUE(missing.rows.empty());
    EXPECT_TRUE(missing.snapshot_accounts.empty());

    const PositionSourceResult empty_path = read_position_snapshot("", {"ACC1"});
    EXPECT_FALSE(empty_path.ok);
    EXPECT_EQ(empty_path.reason_code, kPositionSourceReasonPathNotConfigured);
    EXPECT_EQ(empty_path.reason_text, "交易库路径未配置");
    EXPECT_TRUE(empty_path.rows.empty());
    EXPECT_TRUE(empty_path.snapshot_accounts.empty());
}

TEST_F(PositionMatchingSourceTest, SchemaMismatchReportsReadableReason) {
    exec_sql("PRAGMA user_version = 1");

    const PositionSourceResult result = read_position_snapshot(db_path_, {"ACC1"});
    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.reason_code, kTdReasonSchemaMismatch);
    EXPECT_EQ(result.reason_text, "交易库 schema 版本不符");
    EXPECT_TRUE(result.rows.empty());
}

TEST_F(PositionMatchingSourceTest, MissingTableReportsQueryFailed) {
    exec_sql("DROP TABLE positions");

    const PositionSourceResult result = read_position_snapshot(db_path_, {"ACC1"});
    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.reason_code, kTdReasonQueryFailed);
    EXPECT_EQ(result.reason_text, "交易库查询失败");
    EXPECT_TRUE(result.rows.empty());
}

}  // namespace
}  // namespace dztrader::webui
