#include "td/td_status_publish.h"

#include <gtest/gtest.h>

#include <unordered_map>
#include <vector>

using namespace dztrader::ctp;

// ============================================================================
// td_status_publish_key：哪些字段变化需要重推状态帧（契约 td-status §3 触发场景 1）
// ============================================================================

namespace {

TdStatus make_status(TdState state,
                     int progress_current,
                     const std::string& date,
                     const std::string& login_time,
                     const std::string& desc = "") {
    TdStatus status;
    status.state = state;
    status.progress_current = progress_current;
    status.date = date;
    status.login_time = login_time;
    status.progress_desc = desc;
    return status;
}

}  // namespace

TEST(TdStatusPublishKeyTest, StateTransitionChangesKey) {
    // 登录链每一档状态翻转都必须触发重推（否则 #409 的登录按钮/pending 不随结果变化）
    const auto idle = td_status_publish_key(make_status(TdState::Idle, 0, "", ""));
    const auto connecting = td_status_publish_key(make_status(TdState::Connecting, 1, "", ""));
    const auto authenticating =
        td_status_publish_key(make_status(TdState::Authenticating, 3, "", ""));
    const auto ready =
        td_status_publish_key(make_status(TdState::Ready, 10, "20261122", "2026-11-22 08:45:32"));
    EXPECT_FALSE(idle == connecting);
    EXPECT_FALSE(connecting == authenticating);
    EXPECT_FALSE(authenticating == ready);
    EXPECT_FALSE(ready == idle);
}

TEST(TdStatusPublishKeyTest, SameStateSameFieldsDoesNotChangeKey) {
    // 同一状态重复回报（SPI 重发/定时扫描）不得制造重复状态帧
    const auto a = td_status_publish_key(make_status(TdState::Ready, 10, "20261122", "08:45:32"));
    const auto b = td_status_publish_key(make_status(TdState::Ready, 10, "20261122", "08:45:32"));
    EXPECT_TRUE(a == b);
}

TEST(TdStatusPublishKeyTest, DateAndLoginTimeChangesChangeKey) {
    // 契约 td-status §3 触发场景 1：登录信息填充/清空、交易日变化都是状态字段变化
    const auto no_login = td_status_publish_key(make_status(TdState::Ready, 10, "", ""));
    const auto logged_in =
        td_status_publish_key(make_status(TdState::Ready, 10, "20261122", "2026-11-22 08:45:32"));
    const auto next_day =
        td_status_publish_key(make_status(TdState::Ready, 10, "20261123", "2026-11-22 08:45:32"));
    EXPECT_FALSE(no_login == logged_in);
    EXPECT_FALSE(logged_in == next_day);
    // 登出会清空 date 与 login_time（契约 td-connection：current 回到 min）；
    // 链内失败停在失败阶段、不清这些字段也不回退（ADR 0059）
    EXPECT_FALSE(logged_in == no_login);
}

TEST(TdStatusPublishKeyTest, ProgressChangeAloneChangesKey) {
    const auto at_9 = td_status_publish_key(make_status(TdState::LoadingInstruments, 9, "", ""));
    const auto at_10 = td_status_publish_key(make_status(TdState::Ready, 10, "", ""));
    EXPECT_TRUE(at_9 == at_9);
    EXPECT_FALSE(at_9 == at_10);
}

TEST(TdStatusPublishKeyTest, ExtFieldsDoNotChangeKey) {
    // ext.sys_version / api_version 不是状态字段：不得让登录响应填充 ext 时多推一帧
    // （同一批状态字段变化里状态帧已经会带出 ext）。
    auto a = make_status(TdState::Ready, 10, "20261122", "08:45:32");
    auto b = a;
    b.ext.sys_version = "v6.7.2";
    b.ext.api_version = "v6.7.2";
    EXPECT_TRUE(td_status_publish_key(a) == td_status_publish_key(b));
}

// ============================================================================
// last_error.timestamp 参与重推判定（契约 td-status §2.5 重推判据）
// ============================================================================

TEST(TdStatusPublishKeyTest, LastErrorTimestampChangeAloneChangesKey) {
    // 关键场景：同一失败态下「原因变了」（先柜台拒绝、重试后超时）——state 与进度都不变，
    // 若 last_error 不进键，新原因永远到不了前端（卡片一直显示旧原因）。
    auto rejected = make_status(TdState::AuthFailed, 3, "", "", "认证失败");
    rejected.last_error = TdLastError{"auth_rejected", "CTP:用户认证失败", 3, 1'700'000'000};
    auto timed_out = rejected;
    timed_out.last_error = TdLastError{"auth_timeout", "10 秒内未收到响应", 0, 1'700'000'100};

    const auto a = td_status_publish_key(rejected);
    const auto b = td_status_publish_key(timed_out);
    EXPECT_EQ(a.state, b.state);
    EXPECT_EQ(a.progress_current, b.progress_current);
    EXPECT_FALSE(a == b) << "same state with a new failure reason must still be republished";
}

TEST(TdStatusPublishKeyTest, LastErrorClearedChangesKey) {
    // 清空 last_error（下一次尝试被受理 / 转 Ready）也必须触发重推：前端据此撤下
    // 「上次失败」展示，等下一帧推送才生效会残留旧原因。
    // 关键：**除 last_error 外所有字段都相同**——否则 state/进度变化本身就足以让断言通过，
    // 这条用例就证明不了 last_error 进了键（docs/unit-test-standard.md §1.1）。
    auto failed = make_status(TdState::AuthFailed, 3, "", "", "认证失败");
    failed.last_error = TdLastError{"auth_rejected", "CTP:用户认证失败", 3, 1'700'000'000};
    auto cleared = failed;
    cleared.last_error.reset();  // 只清 last_error

    const auto with_error = td_status_publish_key(failed);
    const auto without_error = td_status_publish_key(cleared);
    EXPECT_EQ(with_error.state, without_error.state) << "premise: state must be identical";
    EXPECT_EQ(with_error.progress_current, without_error.progress_current) << "premise";
    EXPECT_FALSE(with_error == without_error) << "clearing last_error alone must republish";
    EXPECT_TRUE(without_error.last_error_identity.empty());
}

TEST(TdStatusPublishKeyTest, ReasonChangeWithinSameSecondStillChangesKey) {
    // 时间戳只有秒级精度: 同一秒内「先柜台拒绝、重试后超时」时 timestamp 相同,
    // 若键只比 timestamp, 新原因既不重推、前端也不清 pending —— 正是本判据要覆盖的场景。
    auto rejected = make_status(TdState::AuthFailed, 3, "", "", "认证失败");
    rejected.last_error = TdLastError{"auth_rejected", "CTP:用户认证失败", 3, 1'700'000'000};
    auto timed_out = rejected;
    timed_out.last_error = TdLastError{"auth_timeout", "", 0, 1'700'000'000};  // 同一秒

    const auto a = td_status_publish_key(rejected);
    const auto b = td_status_publish_key(timed_out);
    EXPECT_EQ(a.state, b.state);
    EXPECT_FALSE(a == b) << "a different failure code in the same second must republish";
}

TEST(TdStatusPublishKeyTest, LoginFailedIsDistinctFromLoggingInDespiteSameProgress) {
    // #495 / ADR 0059 决策 1: LoginFailed 与 LoggingIn 同格 (5/10) —— 若重推键只看进度,
    // 这次翻转就推不出去, 界面会一直停在「登录中」。state 进键是这条的保证。
    const auto logging_in = td_status_publish_key(make_status(TdState::LoggingIn, 5, "", ""));
    const auto login_failed =
        td_status_publish_key(make_status(TdState::LoginFailed, 5, "", "", "登录失败"));
    EXPECT_EQ(logging_in.progress_current, login_failed.progress_current)
        << "premise: the two states share the same progress cell";
    EXPECT_FALSE(logging_in == login_failed) << "the state alone must republish";
}

TEST(TdStatusPublishKeyTest, SettlementAndInstrumentsFailuresAreDistinctFromTheirStages) {
    // #496 / ADR 0059 决策 1: 结算确认失败与合约加载失败各自与「正常阶段」同格
    // (7/10、8/10)。若重推键只看进度, 这两次翻转推不出去, 界面会一直停在
    // 「结算单确认...」/「加载合约...」而看不到失败 —— state 进键是这条的保证。
    const auto confirming = td_status_publish_key(make_status(TdState::Confirming, 7, "", ""));
    const auto settlement_failed = td_status_publish_key(
        make_status(TdState::SettlementConfirmFailed, 7, "", "", "结算单确认失败"));
    EXPECT_EQ(confirming.progress_current, settlement_failed.progress_current)
        << "premise: the two states share the same progress cell";
    EXPECT_FALSE(confirming == settlement_failed) << "the state alone must republish";

    const auto loading = td_status_publish_key(make_status(TdState::LoadingInstruments, 8, "", ""));
    const auto instruments_failed = td_status_publish_key(
        make_status(TdState::InstrumentsLoadFailed, 8, "", "", "合约加载失败"));
    EXPECT_EQ(loading.progress_current, instruments_failed.progress_current)
        << "premise: the two states share the same progress cell";
    EXPECT_FALSE(loading == instruments_failed) << "the state alone must republish";
}

TEST(TdStatusPublishKeyTest, PositionQueryFailureIsDistinctFromLoadingStage) {
    // #790: PositionQueryFailed 与 LoadingInstruments 同格 (8/10, 登录收尾查询段没有独立
    // 进度格)。若重推键只看进度, 这次翻转推不出去, 界面会一直停在「加载合约...」而看不到
    // 「持仓查询失败」—— state 进键是这条的保证。
    const auto loading = td_status_publish_key(make_status(TdState::LoadingInstruments, 8, "", ""));
    const auto position_failed =
        td_status_publish_key(make_status(TdState::PositionQueryFailed, 8, "", "", "持仓查询失败"));
    EXPECT_EQ(loading.progress_current, position_failed.progress_current)
        << "premise: the two states share the same progress cell";
    EXPECT_FALSE(loading == position_failed) << "the state alone must republish";
}

TEST(TdStatusPublishKeyTest, ConnectTimeoutPublishesThroughLastErrorAlone) {
    // #495 / ADR 0059 决策 7: 连接超时回 Idle —— state/progress/date/login_time 与
    // 「从未发起过登录」完全相同, 只有 last_error 能表达「刚刚失败过」。若 last_error
    // 不进键, 这一帧推不出去, 前端就永远看不到「上次失败：连接超时」。
    auto idle = make_status(TdState::Idle, 0, "", "");
    auto timed_out = idle;
    timed_out.last_error = TdLastError{"connect_timeout", "30 秒内未连接上前置", 0, 1'700'000'000};

    const auto before = td_status_publish_key(idle);
    const auto after = td_status_publish_key(timed_out);
    EXPECT_EQ(before.state, after.state) << "premise: the exception keeps the state at Idle";
    EXPECT_EQ(before.progress_current, after.progress_current) << "premise: progress is min";
    EXPECT_FALSE(before == after) << "the reason must still reach the frontend";
}

TEST(TdStatusPublishKeyTest, SameLastErrorDoesNotChangeKey) {
    // 同一次失败被重复观察（主循环每轮比较）不得制造重复状态帧。
    auto failed = make_status(TdState::AuthFailed, 3, "", "", "认证失败");
    failed.last_error = TdLastError{"auth_rejected", "CTP:用户认证失败", 3, 1'700'000'000};
    auto same = failed;
    EXPECT_TRUE(td_status_publish_key(failed) == td_status_publish_key(same));
}

// ============================================================================
// settlement_unconfirmed 进键（#790 / 契约 td-status §2.1/§2.4）
// ============================================================================

TEST(TdStatusPublishKeyTest, SettlementUnconfirmedAloneChangesKey) {
    // 标记可以在 state / 进度 / last_error **全都不变**时被置位: 两次确认尝试皆无响应后
    // 继续登录, 账户照常走到 LoadingInstruments。不进键 = 前端永远看不到「本次会话降级」。
    auto confirmed = make_status(TdState::LoadingInstruments, 8, "20261122", "2026-11-22 08:45:32");
    auto unconfirmed = confirmed;
    unconfirmed.settlement_unconfirmed = true;

    const auto before = td_status_publish_key(confirmed);
    const auto after = td_status_publish_key(unconfirmed);
    // 前提: 除标记外所有字段相同 —— 否则状态/进度变化本身就能让断言通过, 证明不了进键。
    EXPECT_EQ(before.state, after.state) << "premise";
    EXPECT_EQ(before.progress_current, after.progress_current) << "premise";
    EXPECT_EQ(before.date, after.date) << "premise";
    EXPECT_EQ(before.login_time, after.login_time) << "premise";
    EXPECT_EQ(before.last_error_identity, after.last_error_identity) << "premise";
    EXPECT_FALSE(before == after) << "the marker alone must republish";
    // 这不是「只有合规计数变化」: 标记是状态字段, 进度帧必须一并重推。
    EXPECT_FALSE(td_status_only_compliance_changed(before, after));
}

TEST(TdStatusPublishKeyTest, SameSettlementUnconfirmedDoesNotChangeKey) {
    // 标记未变时不得每轮 sweep 都重推（否则主循环变成定时灌帧）。
    auto unconfirmed = make_status(TdState::LoadingInstruments, 8, "20261122", "2026-11-22");
    unconfirmed.settlement_unconfirmed = true;
    auto same = unconfirmed;
    EXPECT_TRUE(td_status_publish_key(unconfirmed) == td_status_publish_key(same));
}

// ============================================================================
// publish_changed_accounts：主循环 sweep 的判据
// ============================================================================

TEST(PublishChangedAccountsTest, NewSessionsArePublished) {
    const std::vector<TdSessionStatusSnapshot> sessions{
        {"account_001", td_status_publish_key(make_status(TdState::Connecting, 1, "", ""))},
    };
    const std::unordered_map<std::string, TdStatusPublishKey> published;
    EXPECT_EQ(publish_changed_accounts(sessions, published),
              std::vector<std::string>{"account_001"});
}

TEST(PublishChangedAccountsTest, UnchangedSessionsAreSkipped) {
    const auto key = td_status_publish_key(make_status(TdState::Ready, 10, "20261122", "08:45:32"));
    const std::vector<TdSessionStatusSnapshot> sessions{{"account_001", key}};
    const std::unordered_map<std::string, TdStatusPublishKey> published{{"account_001", key}};
    EXPECT_TRUE(publish_changed_accounts(sessions, published).empty());
}

TEST(PublishChangedAccountsTest, OnlyChangedSessionsArePublished) {
    const auto steady =
        td_status_publish_key(make_status(TdState::Ready, 10, "20261122", "08:45:32"));
    const std::vector<TdSessionStatusSnapshot> sessions{
        {"account_001", steady},
        {"account_002", td_status_publish_key(make_status(TdState::Disconnected, 1, "", ""))},
    };
    const std::unordered_map<std::string, TdStatusPublishKey> published{{"account_001", steady}};
    EXPECT_EQ(publish_changed_accounts(sessions, published),
              std::vector<std::string>{"account_002"});
}

TEST(PublishChangedAccountsTest, LogoutRollbackChangesArePublished) {
    // 登出（主动中止）：current 从 10 回到 0 也必须推（前端据此清 pending 并恢复登录按钮）
    const std::vector<TdSessionStatusSnapshot> sessions{
        {"account_001", td_status_publish_key(make_status(TdState::Idle, 0, "", ""))},
    };
    const std::unordered_map<std::string, TdStatusPublishKey> published{
        {"account_001",
         td_status_publish_key(make_status(TdState::Ready, 10, "20261122", "08:45:32"))},
    };
    EXPECT_EQ(publish_changed_accounts(sessions, published),
              std::vector<std::string>{"account_001"});
}

TEST(PublishChangedAccountsTest, SettlementUnconfirmedChangeIsPublished) {
    // #790: 走真实 sweep 入口 —— 只有 settlement_unconfirmed 翻转时, 该账户必须进待重推
    // 名单。这个标记能在所有其它状态字段不变时出现, 是它进键的唯一目的。
    auto confirmed = make_status(TdState::LoadingInstruments, 8, "20261122", "2026-11-22 08:45:32");
    auto unconfirmed = confirmed;
    unconfirmed.settlement_unconfirmed = true;

    const std::vector<TdSessionStatusSnapshot> sessions{
        {"account_001", td_status_publish_key(unconfirmed)},
    };
    const std::unordered_map<std::string, TdStatusPublishKey> published{
        {"account_001", td_status_publish_key(confirmed)},
    };
    EXPECT_EQ(publish_changed_accounts(sessions, published),
              std::vector<std::string>{"account_001"})
        << "the marker can flip without any other state field changing";
}

// ============================================================================
// 合规计数进键（#585 / 契约 td-status §2.3）：报撤单计数变化必须重推状态帧
// ============================================================================

namespace {

ComplianceCounters counters_with_order(int order_count,
                                       int cancel_count = 0,
                                       int duplicate_open = 0,
                                       int duplicate_close = 0,
                                       int duplicate_cancel = 0) {
    ComplianceCounters counters;
    counters.order_count = order_count;
    counters.cancel_count = cancel_count;
    counters.duplicate_open_count = duplicate_open;
    counters.duplicate_close_count = duplicate_close;
    counters.duplicate_cancel_count = duplicate_cancel;
    return counters;
}

}  // namespace

TEST(TdStatusPublishKeyTest, ComplianceCountersChangeKey) {
    // 合规 §5.2.3 要求「实时统计」：报撤单计数变化必须让状态帧重推（计数在 ext 里），
    // 否则 dzweb / 前端只能等下一个状态转移才看到新数字。
    const auto status = make_status(TdState::Ready, 10, "20261122", "08:45:32");
    const auto before = td_status_publish_key(status, counters_with_order(3));
    const auto after = td_status_publish_key(status, counters_with_order(4));
    EXPECT_FALSE(before == after) << "order counter growth must republish the status frame";

    const auto canceled = td_status_publish_key(status, counters_with_order(4, /*cancel=*/1));
    EXPECT_FALSE(after == canceled) << "cancel counter growth must republish too";

    // 三个 duplicate_* 也必须进键：漏掉任一个，重复报单的实时统计就不会刷新。
    const auto duplicate_open =
        td_status_publish_key(status, counters_with_order(4, 1, /*duplicate_open=*/1));
    const auto duplicate_close =
        td_status_publish_key(status, counters_with_order(4, 1, 1, /*duplicate_close=*/1));
    const auto duplicate_cancel =
        td_status_publish_key(status, counters_with_order(4, 1, 1, 1, /*duplicate_cancel=*/1));
    EXPECT_FALSE(canceled == duplicate_open);
    EXPECT_FALSE(duplicate_open == duplicate_close);
    EXPECT_FALSE(duplicate_close == duplicate_cancel);
}

TEST(TdStatusPublishKeyTest, UnchangedComplianceCountersAreNotRepublished) {
    // 计数未变时不得每轮 sweep 都重推（否则主循环变成定时灌帧）。判据走真实的 sweep
    // 入口 `publish_changed_accounts`，不是「两个相同入参生成相同键」的恒真比较。
    const auto status = make_status(TdState::Ready, 10, "20261122", "08:45:32");
    const std::vector<TdSessionStatusSnapshot> sessions{
        {"account_001", td_status_publish_key(status, counters_with_order(3, 1, 1))},
    };
    const std::unordered_map<std::string, TdStatusPublishKey> published{
        {"account_001", td_status_publish_key(status, counters_with_order(3, 1, 1))},
    };
    EXPECT_TRUE(publish_changed_accounts(sessions, published).empty());

    // 计数变了 → sweep 必须把该账户列为待重推。
    const std::vector<TdSessionStatusSnapshot> bumped{
        {"account_001", td_status_publish_key(status, counters_with_order(4, 1, 1))},
    };
    EXPECT_EQ(publish_changed_accounts(bumped, published), std::vector<std::string>{"account_001"});
}

TEST(TdStatusPublishKeyTest, OnlyComplianceChangedIsDetected) {
    // 状态字段全同、只有计数变化 → 只重推状态帧（不重复推进度帧）。
    const auto status = make_status(TdState::Ready, 10, "20261122", "08:45:32");
    const auto before = td_status_publish_key(status, counters_with_order(0));
    const auto only_counters = td_status_publish_key(status, counters_with_order(1));
    EXPECT_TRUE(td_status_only_compliance_changed(before, only_counters));

    // 状态字段也变 → 不是「只有计数变化」，进度帧要照常推。
    auto ready_to_next = make_status(TdState::Ready, 10, "20261123", "08:45:32");
    EXPECT_FALSE(td_status_only_compliance_changed(
        before, td_status_publish_key(ready_to_next, counters_with_order(1))));

    // 计数没变 → 也不是「只有计数变化」。
    EXPECT_FALSE(td_status_only_compliance_changed(before, before));
}
