#include <gtest/gtest.h>
#include <optional>
#include <string>

#include "td/td_state.h"

using namespace dztrader::ctp;

class TdStateMachineTest : public ::testing::Test {
protected:
    TdStateMachine sm;
};

namespace {

/// 正常登录链推进到 Confirming (7/10, 已写登录信息), 供 #790 结算未确认用例复用。
void drive_to_confirming(TdStateMachine& sm) {
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_success();
    sm.on_req_login();
    sm.on_login_success("v", "20260726", "09:00:00");
    sm.on_req_settlement_confirm();
}

/// 正常登录链推进到 LoadingInstruments (8/10), 供 #790 持仓查询失败用例复用。
void drive_to_loading_instruments(TdStateMachine& sm) {
    drive_to_confirming(sm);
    sm.on_settlement_confirmed();
}

}  // namespace

// --- 初始状态 ---

TEST_F(TdStateMachineTest, InitialStateIsIdle) {
    EXPECT_EQ(sm.state(), TdState::Idle);
    EXPECT_EQ(sm.status().progress_max, 10);
    EXPECT_EQ(sm.status().progress_current, 0);
    EXPECT_EQ(sm.status().progress_desc, "未启动");
}

// --- 基本状态转移链路 ---

TEST_F(TdStateMachineTest, FullHappyPath) {
    // Idle -> Connecting
    auto notif = sm.on_connect();
    EXPECT_EQ(sm.state(), TdState::Connecting);
    EXPECT_FALSE(notif.has_value());
    EXPECT_EQ(sm.status().progress_current, 1);
    EXPECT_EQ(sm.status().progress_desc, "前置连接...");

    // Connecting -> Connected
    notif = sm.on_front_connected();
    EXPECT_EQ(sm.state(), TdState::Connected);
    ASSERT_TRUE(notif.has_value());
    EXPECT_EQ(notif->message, "交易连接成功");
    EXPECT_EQ(sm.status().progress_current, 2);
    EXPECT_EQ(sm.status().progress_desc, "已连接");

    // Connected -> Authenticating
    notif = sm.on_req_authenticate();
    EXPECT_EQ(sm.state(), TdState::Authenticating);
    EXPECT_FALSE(notif.has_value());
    EXPECT_EQ(sm.status().progress_current, 3);
    EXPECT_EQ(sm.status().progress_desc, "授权验证...");

    // Authenticating -> Authenticated
    notif = sm.on_authenticate_success();
    EXPECT_EQ(sm.state(), TdState::Authenticated);
    EXPECT_FALSE(notif.has_value());
    EXPECT_EQ(sm.status().progress_current, 4);
    EXPECT_EQ(sm.status().progress_desc, "已授权");

    // Authenticated -> LoggingIn
    notif = sm.on_req_login();
    EXPECT_EQ(sm.state(), TdState::LoggingIn);
    EXPECT_EQ(sm.status().progress_current, 5);
    EXPECT_EQ(sm.status().progress_desc, "用户登录...");

    // LoggingIn -> LoggedIn
    notif = sm.on_login_success("v1.0", "20260726", "09:00:00");
    EXPECT_EQ(sm.state(), TdState::LoggedIn);
    ASSERT_TRUE(notif.has_value());
    EXPECT_EQ(notif->message, "交易登录成功");
    EXPECT_EQ(sm.status().ext.sys_version, "v1.0");
    EXPECT_EQ(sm.status().date, "20260726");
    EXPECT_EQ(sm.status().login_time, "09:00:00");
    EXPECT_EQ(sm.status().progress_current, 6);
    EXPECT_EQ(sm.status().progress_desc, "已登录");

    // LoggedIn -> Confirming
    notif = sm.on_req_settlement_confirm();
    EXPECT_EQ(sm.state(), TdState::Confirming);
    EXPECT_EQ(sm.status().progress_current, 7);
    EXPECT_EQ(sm.status().progress_desc, "结算单确认...");

    // Confirming -> LoadingInstruments
    notif = sm.on_settlement_confirmed();
    EXPECT_EQ(sm.state(), TdState::LoadingInstruments);
    EXPECT_EQ(sm.status().progress_current, 8);
    EXPECT_EQ(sm.status().progress_desc, "加载合约...");

    // LoadingInstruments -> QueryingSettlement (#739, 9/10)
    notif = sm.on_req_settlement_query();
    EXPECT_EQ(sm.state(), TdState::QueryingSettlement);
    EXPECT_EQ(sm.status().progress_current, 9);
    EXPECT_EQ(sm.status().progress_desc, "查询结算单...");
    EXPECT_FALSE(notif.has_value());

    // QueryingSettlement -> Ready
    notif = sm.on_settlement_query_done();
    EXPECT_EQ(sm.state(), TdState::Ready);
    ASSERT_TRUE(notif.has_value());
    EXPECT_EQ(notif->message, "交易就绪");
    EXPECT_EQ(sm.status().progress_current, 10);
    EXPECT_EQ(sm.status().progress_desc, "就绪");
}

// --- 无认证路径 (Connected -> LoggingIn) ---

TEST_F(TdStateMachineTest, LoginWithoutAuth) {
    sm.on_connect();
    sm.on_front_connected();
    // 无 auth_code 时直接 login
    auto notif = sm.on_req_login();
    EXPECT_EQ(sm.state(), TdState::LoggingIn);
    EXPECT_FALSE(notif.has_value());
}

// --- 认证失败: 停在失败阶段 (ADR 0059 决策 1) ---

TEST_F(TdStateMachineTest, AuthenticateFailedStopsAtAuthFailed) {
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    ASSERT_EQ(sm.status().progress_current, 3);
    auto notif = sm.on_authenticate_failed(TdFailureCode::AuthRejected, "CTP:用户认证失败", 3);
    // 停在失败阶段: 与 Authenticating 同格 (3/10), 不回退到 Connected (2)。
    EXPECT_EQ(sm.state(), TdState::AuthFailed);
    EXPECT_EQ(sm.status().progress_current, 3);
    EXPECT_EQ(sm.status().progress_desc, "认证失败");
    ASSERT_TRUE(notif.has_value());
    EXPECT_EQ(notif->level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notif->popup);
    // 段内原因写入 last_error (契约 td-status §2.5)
    ASSERT_TRUE(sm.status().last_error.has_value());
    EXPECT_EQ(sm.status().last_error->code, "auth_rejected");
    EXPECT_EQ(sm.status().last_error->message, "CTP:用户认证失败");
    EXPECT_EQ(sm.status().last_error->error_id, 3);
    EXPECT_GT(sm.status().last_error->timestamp, 0);
}

TEST_F(TdStateMachineTest, AuthTimeoutWritesSameFailurePathAsRejection) {
    // ADR 0059 决策 5: 超时与柜台拒绝同失败态、同 last_error 写入, 只靠 code 区分。
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    auto notif = sm.on_authenticate_failed(TdFailureCode::AuthTimeout, "", 0);
    EXPECT_EQ(sm.state(), TdState::AuthFailed);
    EXPECT_EQ(sm.status().progress_current, 3);
    ASSERT_TRUE(notif.has_value());
    ASSERT_TRUE(sm.status().last_error.has_value());
    EXPECT_EQ(sm.status().last_error->code, "auth_timeout");
    EXPECT_EQ(sm.status().last_error->message, "");  // 空串 = 无详情, 前端按 code 兜底
    EXPECT_EQ(sm.status().last_error->error_id, 0);
}

TEST_F(TdStateMachineTest, AuthenticateFailedOutsideAuthenticatingIsSilentAndDoesNotTransfer) {
    // 非预期状态下收到认证失败: 不转移、不写 last_error、不推通知 (保持既有语义)。
    ASSERT_EQ(sm.state(), TdState::Idle);
    auto notif = sm.on_authenticate_failed(TdFailureCode::AuthRejected, "late", 3);
    EXPECT_FALSE(notif.has_value());
    EXPECT_EQ(sm.state(), TdState::Idle);
    EXPECT_FALSE(sm.status().last_error.has_value());
}

// --- 登录失败: 停在失败阶段 (ADR 0059 决策 1, #495) ---

TEST_F(TdStateMachineTest, LoginRejectedStopsAtLoginFailed) {
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_success();
    sm.on_req_login();
    ASSERT_EQ(sm.status().progress_current, 5);
    auto notif = sm.on_login_failed(TdFailureCode::LoginRejected, "CTP:user not found", 3);
    // 停在失败阶段: 与 LoggingIn 同格 (5/10), 不回退到 Authenticated (4)。
    EXPECT_EQ(sm.state(), TdState::LoginFailed);
    EXPECT_EQ(sm.status().progress_current, 5);
    EXPECT_EQ(sm.status().progress_desc, "登录失败");
    ASSERT_TRUE(notif.has_value());
    EXPECT_EQ(notif->level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notif->popup);
    // 段内原因写入 last_error (契约 td-status §2.5)
    ASSERT_TRUE(sm.status().last_error.has_value());
    EXPECT_EQ(sm.status().last_error->code, "login_rejected");
    EXPECT_EQ(sm.status().last_error->message, "CTP:user not found");
    EXPECT_EQ(sm.status().last_error->error_id, 3);
    EXPECT_GT(sm.status().last_error->timestamp, 0);
}

TEST_F(TdStateMachineTest, LoginFailedWithoutAuthPathAlsoStopsAtLoginFailed) {
    // 无 auth_code 时链从 Connected 直接进 LoggingIn: 失败同样停在 5/10, 不回 Connected (2)。
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_login();
    sm.on_login_failed(TdFailureCode::LoginParseError, "交易日无效（原始值 \"00000000\"）", 0);
    EXPECT_EQ(sm.state(), TdState::LoginFailed);
    EXPECT_EQ(sm.status().progress_current, 5);
    EXPECT_EQ(sm.status().progress_desc, "登录失败");
}

TEST_F(TdStateMachineTest, LoginTimeoutWritesSameFailurePathAsRejection) {
    // ADR 0059 决策 5: 超时与柜台拒绝同失败态、同 last_error 写入, 只靠 code 区分。
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_login();
    auto notif = sm.on_login_failed(TdFailureCode::LoginTimeout, "", 0);
    EXPECT_EQ(sm.state(), TdState::LoginFailed);
    EXPECT_EQ(sm.status().progress_current, 5);
    ASSERT_TRUE(notif.has_value());
    ASSERT_TRUE(sm.status().last_error.has_value());
    EXPECT_EQ(sm.status().last_error->code, "login_timeout");
    EXPECT_EQ(sm.status().last_error->message, "");  // 空串 = 无详情, 前端按 code 兜底
    EXPECT_EQ(sm.status().last_error->error_id, 0);
}

TEST_F(TdStateMachineTest, LoginParseErrorStopsAtLoginFailed) {
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_login();
    sm.on_login_failed(TdFailureCode::LoginParseError, "登录响应缺少登录数据", 0);
    EXPECT_EQ(sm.state(), TdState::LoginFailed);
    ASSERT_TRUE(sm.status().last_error.has_value());
    EXPECT_EQ(sm.status().last_error->code, "login_parse_error");
}

TEST_F(TdStateMachineTest, DayLoadFailedStopsAtLoginFailed) {
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_login();
    sm.on_login_failed(TdFailureCode::DayLoadFailed, "当日订单/成交基准装载失败", 0);
    EXPECT_EQ(sm.state(), TdState::LoginFailed);
    ASSERT_TRUE(sm.status().last_error.has_value());
    EXPECT_EQ(sm.status().last_error->code, "day_load_failed");
}

TEST_F(TdStateMachineTest, LoginFailedClearsLoginTime) {
    // 失败后不得残留上一次的登录时间 (UI 会误显示「已登录于 …」)。
    // 必须先把 login_time 置成非空再验清空 —— 否则断言恒真 (它本来就只在成功登录时写入)。
    // 走法: 先完整登录成功一次留下 login_time, 再断线重连重新发起登录并失败。
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_success();
    sm.on_req_login();
    sm.on_login_success("v", "20260726", "09:00:00");
    ASSERT_EQ(sm.status().login_time, "09:00:00") << "premise: a successful login set it";

    sm.on_front_disconnected(0x1001);  // -> Disconnected (保留 date/login_time)
    ASSERT_EQ(sm.status().login_time, "09:00:00") << "premise: disconnect keeps it";
    sm.on_front_connected();  // -> Connected
    sm.on_req_login();        // -> LoggingIn
    sm.on_login_failed(TdFailureCode::LoginRejected, "CTP:user not found", 3);

    EXPECT_EQ(sm.state(), TdState::LoginFailed);
    EXPECT_TRUE(sm.status().login_time.empty()) << "a stale login time must be cleared on failure";
}

TEST_F(TdStateMachineTest, LoginFailedOutsideLoggingInIsSilentAndDoesNotTransfer) {
    // 非预期状态下收到登录失败: 不转移、不写 last_error、不推通知 (保持既有语义)。
    ASSERT_EQ(sm.state(), TdState::Idle);
    auto notif = sm.on_login_failed(TdFailureCode::LoginRejected, "late", 3);
    EXPECT_FALSE(notif.has_value());
    EXPECT_EQ(sm.state(), TdState::Idle);
    EXPECT_FALSE(sm.status().last_error.has_value());
}

TEST_F(TdStateMachineTest, LoginFailedRejectsInPlaceRetry) {
    // ADR 0051 决策 4: 失败态不提供原地重试 —— on_req_login 只在 Connected/Authenticated 有效。
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_login();
    sm.on_login_failed(TdFailureCode::LoginRejected, "CTP:user not found", 3);
    ASSERT_EQ(sm.state(), TdState::LoginFailed);
    // on_req_login 无论成功与否都返回 nullopt, 所以「返回值是 nullopt」证明不了任何事 ——
    // 只有状态不变才说明转移被拒 (ADR 0051 决策 4: 失败态不提供原地重试)。
    (void)sm.on_req_login();
    EXPECT_EQ(sm.state(), TdState::LoginFailed);
}

TEST_F(TdStateMachineTest, LoginFailedDoesNotRollBackProgress) {
    // 核心回归: 失败态的 current 必须等于它停住那一段的数值, 不得回退到上一段。
    // 期望值取自契约表 (td-status §2.2: LoginFailed = 5, desc = 登录失败), 不取实现自身的
    // 中间值 —— 否则 progress 表改错时断言会跟着错 (docs/unit-test-standard.md §1.3)。
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_success();
    sm.on_req_login();
    ASSERT_EQ(sm.status().progress_current, 5) << "premise: LoggingIn is 5/10";
    sm.on_login_failed(TdFailureCode::LoginTimeout, "", 0);
    EXPECT_EQ(sm.status().progress_current, 5)
        << "failure must stay at the failed stage, not fall back to Authenticated (4)";
    EXPECT_EQ(sm.status().progress_desc, "登录失败");
    EXPECT_LT(sm.status().progress_current, sm.status().progress_max)
        << "failure is not an endpoint";
    EXPECT_GT(sm.status().progress_current, sm.status().progress_min)
        << "failure is not an endpoint";
}

// --- 合约加载失败: 停在失败阶段 (#496 / ADR 0059 决策 1) ---

TEST_F(TdStateMachineTest, InstrumentsLoadFailedStopsAtFailedStage) {
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_success();
    sm.on_req_login();
    sm.on_login_success("v", "d", "t");
    sm.on_req_settlement_confirm();
    sm.on_settlement_confirmed();
    ASSERT_EQ(sm.status().progress_current, 8) << "premise: LoadingInstruments is 8/10";
    auto notif =
        sm.on_instruments_load_failed(TdFailureCode::InstrumentsRejected, "未到合约加载时段", 7);
    // 停在失败阶段: 与 LoadingInstruments 同格 (8/10), 不回退到 LoggedIn (6)。
    EXPECT_EQ(sm.state(), TdState::InstrumentsLoadFailed);
    ASSERT_TRUE(notif.has_value());
    EXPECT_EQ(notif->level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notif->popup);
    // 段内原因写入 last_error (契约 td-status §2.5)
    ASSERT_TRUE(sm.status().last_error.has_value());
    EXPECT_EQ(sm.status().last_error->code, "instruments_rejected");
    EXPECT_EQ(sm.status().last_error->message, "未到合约加载时段");
    EXPECT_EQ(sm.status().last_error->error_id, 7);
    EXPECT_GT(sm.status().last_error->timestamp, 0);
    EXPECT_EQ(sm.status().progress_current, 8);
    EXPECT_EQ(sm.status().progress_desc, "合约加载失败");
    // 失败态不占端点 (ADR 0059 决策 1)
    EXPECT_LT(sm.status().progress_current, sm.status().progress_max);
    EXPECT_GT(sm.status().progress_current, sm.status().progress_min);
}

TEST_F(TdStateMachineTest, InstrumentsLoadTimeoutStopsAtFailedStage) {
    // 超时与柜台拒绝同等对待 (ADR 0059 决策 5): 同一失败态、同一 last_error 写入,
    // 只靠 code 区分。
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_success();
    sm.on_req_login();
    sm.on_login_success("v", "d", "t");
    sm.on_req_settlement_confirm();
    sm.on_settlement_confirmed();
    sm.on_instruments_load_failed(TdFailureCode::InstrumentsTimeout, "", 0);
    EXPECT_EQ(sm.state(), TdState::InstrumentsLoadFailed);
    ASSERT_TRUE(sm.status().last_error.has_value());
    EXPECT_EQ(sm.status().last_error->code, "instruments_timeout");
    EXPECT_EQ(sm.status().last_error->error_id, 0) << "a timeout has no CTP error id";
    EXPECT_EQ(sm.status().progress_current, 8);
    EXPECT_EQ(sm.status().progress_desc, "合约加载失败");
}

TEST_F(TdStateMachineTest, InstrumentsLoadFailedFromNonLoadingRejected) {
    sm.on_connect();
    sm.on_front_connected();
    auto notif =
        sm.on_instruments_load_failed(TdFailureCode::InstrumentsRejected, "err", 1);  // Connected
    EXPECT_EQ(sm.state(), TdState::Connected);
    EXPECT_FALSE(notif.has_value());
    EXPECT_FALSE(sm.status().last_error.has_value()) << "a rejected transfer must not record";
}

// --- 持仓基准查询失败: 停在 8/10 失败态 (#790 / ADR 0049 决策 3) ---

TEST_F(TdStateMachineTest, PositionQueryFailedStopsAtFailedStage) {
    drive_to_loading_instruments(sm);
    ASSERT_EQ(sm.status().progress_current, 8) << "premise: LoadingInstruments is 8/10";

    const auto notif = sm.on_position_query_failed(TdFailureCode::PositionRejected,
                                                   "柜台返回错误，错误码 3：查询不可用", 3);

    // 停在失败阶段: 与 LoadingInstruments 同格 (8/10), 不回退也不前进到结算单查询 (9/10)。
    EXPECT_EQ(sm.state(), TdState::PositionQueryFailed);
    EXPECT_EQ(sm.status().progress_current, 8);
    EXPECT_EQ(sm.status().progress_desc, "持仓查询失败");
    // 失败态不占端点 (ADR 0059 决策 1)
    EXPECT_LT(sm.status().progress_current, sm.status().progress_max);
    EXPECT_GT(sm.status().progress_current, sm.status().progress_min);
    ASSERT_TRUE(notif.has_value());
    EXPECT_EQ(notif->level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notif->popup);
    EXPECT_EQ(notif->message, "持仓查询失败");
    // 段内原因写入 last_error (契约 td-status §2.5)
    ASSERT_TRUE(sm.status().last_error.has_value());
    EXPECT_EQ(sm.status().last_error->code, "position_rejected");
    EXPECT_EQ(sm.status().last_error->message, "柜台返回错误，错误码 3：查询不可用");
    EXPECT_EQ(sm.status().last_error->error_id, 3);
    EXPECT_GT(sm.status().last_error->timestamp, 0);
    // 失败态不移除登录信息 (会话仍有效), 也不把结算未确认标记误置位
    EXPECT_EQ(sm.status().date, "20260726");
    EXPECT_EQ(sm.status().login_time, "09:00:00");
    EXPECT_FALSE(sm.status().settlement_unconfirmed);
}

TEST_F(TdStateMachineTest, PositionQueryTimeoutWritesSameFailurePathAsRejection) {
    // 超时与柜台拒绝同等对待 (ADR 0059 决策 5): 同一失败态、同一 last_error 写入,
    // 只靠 code 区分。
    drive_to_loading_instruments(sm);
    sm.on_position_query_failed(TdFailureCode::PositionTimeout, "", 0);
    EXPECT_EQ(sm.state(), TdState::PositionQueryFailed);
    ASSERT_TRUE(sm.status().last_error.has_value());
    EXPECT_EQ(sm.status().last_error->code, "position_timeout");
    EXPECT_EQ(sm.status().last_error->message, "");  // 空串 = 无详情, 前端按 code 兜底
    EXPECT_EQ(sm.status().last_error->error_id, 0) << "a timeout has no CTP error id";
    EXPECT_EQ(sm.status().progress_current, 8);
    EXPECT_EQ(sm.status().progress_desc, "持仓查询失败");
}

TEST_F(TdStateMachineTest, PositionQueryFailedFromNonLoadingRejected) {
    // Idle: 拒绝 —— 不转移、不写 last_error、不推通知
    EXPECT_FALSE(
        sm.on_position_query_failed(TdFailureCode::PositionRejected, "err", 1).has_value());
    EXPECT_EQ(sm.state(), TdState::Idle);
    EXPECT_FALSE(sm.status().last_error.has_value()) << "a rejected transfer writes nothing";

    // Confirming (登录链上另一个非 LoadingInstruments 中间态) 同样拒绝
    drive_to_confirming(sm);
    ASSERT_EQ(sm.state(), TdState::Confirming);
    EXPECT_FALSE(
        sm.on_position_query_failed(TdFailureCode::PositionRejected, "err", 1).has_value());
    EXPECT_EQ(sm.state(), TdState::Confirming);
    EXPECT_EQ(sm.status().progress_current, 7);
    EXPECT_FALSE(sm.status().last_error.has_value());
}

TEST_F(TdStateMachineTest, PositionQueryFailedDoesNotAutoRecover) {
    // 失败态不自动恢复 (ADR 0049 决策 3 / ADR 0059): 后续登录收尾步骤不得把它推进过去。
    drive_to_loading_instruments(sm);
    sm.on_position_query_failed(TdFailureCode::PositionTimeout, "", 0);
    ASSERT_EQ(sm.state(), TdState::PositionQueryFailed);
    EXPECT_FALSE(sm.on_req_settlement_query().has_value())
        << "a failed position query must not advance to the settlement query step";
    EXPECT_EQ(sm.state(), TdState::PositionQueryFailed);
    EXPECT_EQ(sm.status().progress_current, 8);
}

// --- 结算单确认失败: 停在失败阶段 (#496 / ADR 0059 决策 1) ---

TEST_F(TdStateMachineTest, SettlementConfirmFailedStopsAtFailedStage) {
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_success();
    sm.on_req_login();
    sm.on_login_success("v", "20260726", "09:00:00");
    sm.on_req_settlement_confirm();
    ASSERT_EQ(sm.status().progress_current, 7) << "premise: Confirming is 7/10";
    auto notif =
        sm.on_settlement_confirm_failed(TdFailureCode::SettlementRejected, "结算单未确认", 3);
    // 停在失败阶段: 与 Confirming 同格 (7/10), 不回退到 LoggedIn (6)。
    EXPECT_EQ(sm.state(), TdState::SettlementConfirmFailed);
    ASSERT_TRUE(notif.has_value());
    EXPECT_EQ(notif->level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notif->popup);
    ASSERT_TRUE(sm.status().last_error.has_value());
    EXPECT_EQ(sm.status().last_error->code, "settlement_rejected");
    EXPECT_EQ(sm.status().last_error->message, "结算单未确认");
    EXPECT_EQ(sm.status().last_error->error_id, 3);
    EXPECT_EQ(sm.status().progress_current, 7);
    EXPECT_EQ(sm.status().progress_desc, "结算单确认失败");
    EXPECT_LT(sm.status().progress_current, sm.status().progress_max);
    EXPECT_GT(sm.status().progress_current, sm.status().progress_min);
    // 失败态不移除登录信息 (会话仍有效, 只是链没走完)
    EXPECT_EQ(sm.status().date, "20260726");
    EXPECT_EQ(sm.status().login_time, "09:00:00");
}

TEST_F(TdStateMachineTest, SettlementConfirmFailedFromNonConfirmingRejected) {
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_success();
    sm.on_req_login();
    sm.on_login_success("v", "20260726", "09:00:00");
    // LoggedIn (非 Confirming) 拒绝
    auto notif = sm.on_settlement_confirm_failed(TdFailureCode::SettlementRejected, "err");
    EXPECT_EQ(sm.state(), TdState::LoggedIn);
    EXPECT_FALSE(notif.has_value());
    EXPECT_EQ(sm.status().progress_current, 6);
    EXPECT_FALSE(sm.status().last_error.has_value());
    // Idle 同样拒绝
    TdStateMachine idle_sm;
    EXPECT_FALSE(
        idle_sm.on_settlement_confirm_failed(TdFailureCode::SettlementRejected, "err").has_value());
    EXPECT_EQ(idle_sm.state(), TdState::Idle);
}

// --- 结算单未确认: 继续登录并置降级标记 (#790 / 契约 td-status §2.2/§2.4) ---
//
// #790 起结算确认超时**不再进失败态、也不写 last_error**: 第一次超时重发一次, 两次皆无
// 响应时置 settlement_unconfirmed 标记后照常继续登录链。失败态只由柜台明确拒绝覆盖。

TEST_F(TdStateMachineTest, SettlementUnconfirmedContinuesLoginWithMarker) {
    drive_to_confirming(sm);
    ASSERT_EQ(sm.state(), TdState::Confirming);
    ASSERT_EQ(sm.status().progress_current, 7);
    ASSERT_FALSE(sm.status().settlement_unconfirmed) << "premise: fresh session starts clear";

    const auto notif = sm.on_settlement_unconfirmed();

    // 不是失败: 不推通知、不写 last_error, 照常进合约加载段 (8/10)
    EXPECT_FALSE(notif.has_value()) << "unconfirmed is a degraded success, not a failure";
    EXPECT_EQ(sm.state(), TdState::LoadingInstruments);
    EXPECT_EQ(sm.status().progress_current, 8);
    EXPECT_EQ(sm.status().progress_desc, "加载合约...");
    EXPECT_TRUE(sm.status().settlement_unconfirmed)
        << "operators must see that this session runs with an unconfirmed settlement";
    EXPECT_FALSE(sm.status().last_error.has_value())
        << "the marker is not a failure reason; reusing last_error would be cleared on Ready";
    // 登录信息保留: 会话仍有效, 只是结算确认这一步没有回音
    EXPECT_EQ(sm.status().date, "20260726");
    EXPECT_EQ(sm.status().login_time, "09:00:00");
    // 标记进 RTN_TD_STATUS 顶层 (NLOHMANN 宏路径), 不是 ext
    const nlohmann::json j = sm.status();
    EXPECT_TRUE(j["settlement_unconfirmed"].get<bool>());
    EXPECT_FALSE(j["ext"].contains("settlement_unconfirmed"));
}

TEST_F(TdStateMachineTest, SettlementUnconfirmedSurvivesUntilReady) {
    // 标记必须能活到 Ready: 「可以交易, 但本次会话的结算确认没有回音」正是要展示给运维的
    // 状态。与 last_error 分开的理由也在这里 —— last_error 转 Ready 时被清空 (契约 §2.5),
    // 复用它会让降级标记在账户就绪那一刻消失。
    drive_to_confirming(sm);
    sm.on_settlement_unconfirmed();
    sm.on_req_settlement_query();
    ASSERT_EQ(sm.state(), TdState::QueryingSettlement);
    ASSERT_TRUE(sm.status().settlement_unconfirmed) << "premise: still set mid-chain";

    sm.on_settlement_query_done();
    ASSERT_EQ(sm.state(), TdState::Ready);
    EXPECT_TRUE(sm.status().settlement_unconfirmed)
        << "a Ready account must still advertise the degraded settlement confirmation";
    EXPECT_FALSE(sm.status().last_error.has_value()) << "premise: last_error is cleared on Ready";
    // 降级不等于不可交易: 三态聚合仍是 Ready (运维从标记看风险, 策略侧照常可用)
    EXPECT_EQ(account_state_of(sm.state()), dztrader::AccountState::Ready);
}

TEST_F(TdStateMachineTest, SettlementUnconfirmedRejectedOutsideConfirming) {
    // Idle: 拒绝 —— 不转移、不置标记
    EXPECT_FALSE(sm.on_settlement_unconfirmed().has_value());
    EXPECT_EQ(sm.state(), TdState::Idle);
    EXPECT_FALSE(sm.status().settlement_unconfirmed);

    // LoadingInstruments (正常中间态): 也拒绝, 只允许从 Confirming 出链
    drive_to_loading_instruments(sm);
    ASSERT_EQ(sm.state(), TdState::LoadingInstruments);
    EXPECT_FALSE(sm.on_settlement_unconfirmed().has_value());
    EXPECT_EQ(sm.state(), TdState::LoadingInstruments);
    EXPECT_EQ(sm.status().progress_current, 8);
    EXPECT_FALSE(sm.status().settlement_unconfirmed);
}

TEST_F(TdStateMachineTest, SettlementUnconfirmedClearedOnEnteringIdle) {
    drive_to_confirming(sm);
    sm.on_settlement_unconfirmed();
    ASSERT_TRUE(sm.status().settlement_unconfirmed);

    sm.on_disconnect();  // 进入 Idle = 会话结束

    EXPECT_EQ(sm.state(), TdState::Idle);
    EXPECT_FALSE(sm.status().settlement_unconfirmed)
        << "the marker describes this session only; it must not leak into the next one";
    // 与 last_error 的保留语义刻意不同: last_error 进 Idle 不清空 (ADR 0059 决策 6)
    // 下一次登录尝试被受理 (on_connect) 时同样不继承标记 —— 这是第二道防线
    // (经公开 API 进入 Idle 已清空, 单测无法单独隔离 on_connect 分支的赋值)。
    sm.on_connect();
    EXPECT_EQ(sm.state(), TdState::Connecting);
    EXPECT_FALSE(sm.status().settlement_unconfirmed);
}

TEST_F(TdStateMachineTest, SettlementUnconfirmedClearedWhenConfirmSucceedsLater) {
    // 断线重连后, 同一会话交易日内的迟到成功响应被接受时降级标记必须撤下 (契约 §2.4),
    // 否则账户会带着「结算未确认」永久降级运行。
    drive_to_confirming(sm);
    sm.on_settlement_unconfirmed();
    ASSERT_TRUE(sm.status().settlement_unconfirmed);
    ASSERT_EQ(sm.state(), TdState::LoadingInstruments);

    // 断线 (Disconnected 不清空标记: 它不是会话结束) → 重连 → 重新走登录链到 Confirming
    sm.on_front_disconnected(0x1001);
    ASSERT_EQ(sm.state(), TdState::Disconnected);
    ASSERT_TRUE(sm.status().settlement_unconfirmed)
        << "premise: only Idle clears the marker; a disconnect must keep it";
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_success();
    sm.on_req_login();
    sm.on_login_success("v", "20260726", "09:00:00");
    sm.on_req_settlement_confirm();
    ASSERT_EQ(sm.state(), TdState::Confirming);
    ASSERT_TRUE(sm.status().settlement_unconfirmed) << "premise: still set before the success";

    sm.on_settlement_confirmed();
    EXPECT_EQ(sm.state(), TdState::LoadingInstruments);
    EXPECT_FALSE(sm.status().settlement_unconfirmed)
        << "a late but accepted confirm success must retract the degraded marker";
}

// --- 连接超时: 回 Idle, 不进失败态 (ADR 0059 决策 7 的例外) ---

TEST_F(TdStateMachineTest, ConnectTimeoutRollsBackToIdle) {
    sm.on_connect();
    ASSERT_EQ(sm.state(), TdState::Connecting);
    auto notif = sm.on_connect_timeout();
    EXPECT_EQ(sm.state(), TdState::Idle);
    ASSERT_TRUE(notif.has_value());
    EXPECT_EQ(notif->level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notif->popup);
    EXPECT_EQ(notif->message, "交易连接超时");
    EXPECT_EQ(sm.status().progress_current, 0);
    EXPECT_EQ(sm.status().progress_desc, "未启动");
}

TEST_F(TdStateMachineTest, ConnectTimeoutWritesConnectTimeoutCode) {
    // ADR 0059 决策 7 / #495 AC: 连接超时**不加失败态** (仍是 Idle = Offline 三态),
    // 只写 last_error.code = connect_timeout —— 原因只能从这里读。
    sm.on_connect();
    sm.on_connect_timeout();
    ASSERT_EQ(sm.state(), TdState::Idle) << "connect timeout must stay at the offline endpoint";
    EXPECT_EQ(account_state_of(sm.state()), dztrader::AccountState::Offline)
        << "a failure stage here would report 'logging in' for a front that never connected";
    ASSERT_TRUE(sm.status().last_error.has_value());
    EXPECT_EQ(sm.status().last_error->code, "connect_timeout");
    EXPECT_EQ(sm.status().last_error->message, kConnectTimeoutReason);
    EXPECT_EQ(sm.status().last_error->error_id, 0);
    EXPECT_GT(sm.status().last_error->timestamp, 0);
}

TEST_F(TdStateMachineTest, ConnectTimeoutFromNonConnectingRejected) {
    // Idle 拒绝
    EXPECT_FALSE(sm.on_connect_timeout().has_value());
    EXPECT_EQ(sm.state(), TdState::Idle);
    EXPECT_FALSE(sm.status().last_error.has_value()) << "a rejected transition writes nothing";

    // Connected 拒绝 (已连上, 超时定时器不应回退状态)
    sm.on_connect();
    sm.on_front_connected();
    EXPECT_FALSE(sm.on_connect_timeout().has_value());
    EXPECT_EQ(sm.state(), TdState::Connected);
    EXPECT_EQ(sm.status().progress_current, 2);
    EXPECT_FALSE(sm.status().last_error.has_value());
}

// --- 断线 ---

TEST_F(TdStateMachineTest, FrontDisconnectedFromAnyState) {
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_success();
    sm.on_req_login();
    sm.on_login_success("v", "d", "t");
    auto notif = sm.on_front_disconnected(0x1001);
    EXPECT_EQ(sm.state(), TdState::Disconnected);
    ASSERT_TRUE(notif.has_value());
    EXPECT_EQ(notif->level, dztrader::NotifyLevel::Warn);
    EXPECT_EQ(sm.status().progress_current, 1);
    EXPECT_EQ(sm.status().progress_desc, "重连中...");
}

TEST_F(TdStateMachineTest, FrontDisconnectedFromIdleIgnored) {
    auto notif = sm.on_front_disconnected(0x1001);
    EXPECT_EQ(sm.state(), TdState::Idle);
    EXPECT_FALSE(notif.has_value());
}

TEST_F(TdStateMachineTest, FrontDisconnectedFromDisconnectedIgnored) {
    sm.on_connect();
    sm.on_front_connected();
    auto first = sm.on_front_disconnected(0x1001);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(sm.state(), TdState::Disconnected);
    // 重复回调应被忽略
    auto repeat = sm.on_front_disconnected(0x1002);
    EXPECT_EQ(sm.state(), TdState::Disconnected);
    EXPECT_FALSE(repeat.has_value());
}

// --- 重连后从 Disconnected 恢复 ---

TEST_F(TdStateMachineTest, ReconnectFromDisconnected) {
    sm.on_connect();
    sm.on_front_connected();
    sm.on_front_disconnected(0x1001);
    EXPECT_EQ(sm.state(), TdState::Disconnected);
    auto notif = sm.on_front_connected();
    EXPECT_EQ(sm.state(), TdState::Connected);
    ASSERT_TRUE(notif.has_value());
    EXPECT_EQ(notif->message, "交易连接成功");
}

// --- 非法转移被拒绝 ---

TEST_F(TdStateMachineTest, ConnectFromNonIdleRejected) {
    sm.on_connect();               // Idle -> Connecting
    auto notif = sm.on_connect();  // 被拒绝
    EXPECT_EQ(sm.state(), TdState::Connecting);
    EXPECT_FALSE(notif.has_value());
}

TEST_F(TdStateMachineTest, LoginFromIdleRejected) {
    auto notif = sm.on_req_login();
    EXPECT_EQ(sm.state(), TdState::Idle);
    EXPECT_FALSE(notif.has_value());
}

TEST_F(TdStateMachineTest, AuthenticateFromLoggingInRejected) {
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_success();
    sm.on_req_login();
    auto notif = sm.on_req_authenticate();  // LoggingIn 状态拒绝
    EXPECT_EQ(sm.state(), TdState::LoggingIn);
    EXPECT_FALSE(notif.has_value());
}

TEST_F(TdStateMachineTest, SettlementQueryFromNonLoadingRejected) {
    sm.on_connect();
    sm.on_front_connected();
    auto notif = sm.on_req_settlement_query();  // Connected 状态拒绝
    EXPECT_EQ(sm.state(), TdState::Connected);
    EXPECT_FALSE(notif.has_value());
}

/// #739: 结算单查询段进度 9/10「查询结算单...」，且**没有失败态** —— 状态机只有
/// 「发起 -> Ready」两步，任何非线路由都不会把它推进到失败态。
TEST_F(TdStateMachineTest, SettlementQueryStepHasProgressNineAndNoFailureState) {
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_success();
    sm.on_req_login();
    sm.on_login_success("v", "20260726", "09:00:00");
    sm.on_req_settlement_confirm();
    sm.on_settlement_confirmed();
    const auto notif = sm.on_req_settlement_query();
    EXPECT_FALSE(notif.has_value());
    EXPECT_EQ(sm.state(), TdState::QueryingSettlement);
    EXPECT_EQ(sm.status().progress_current, 9);
    EXPECT_EQ(sm.status().progress_max, 10);
    EXPECT_EQ(sm.status().progress_desc, "查询结算单...");
    // 失败态集合不含它（契约 td-status §2.2：它是唯一没有失败态的登录段）。
    EXPECT_FALSE(sm.status().last_error.has_value());
}

TEST_F(TdStateMachineTest, SettlementQueryDoneFromNonQueryingRejected) {
    sm.on_connect();
    sm.on_front_connected();
    auto notif = sm.on_settlement_query_done();  // Connected 状态拒绝
    EXPECT_EQ(sm.state(), TdState::Connected);
    EXPECT_FALSE(notif.has_value());
}

// --- disconnect 从任意状态 ---

TEST_F(TdStateMachineTest, DisconnectFromAnyState) {
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_success();
    auto notif = sm.on_disconnect();
    EXPECT_EQ(sm.state(), TdState::Idle);
    ASSERT_TRUE(notif.has_value());
    EXPECT_EQ(notif->message, "交易已断开");
    // Idle 状态字段清空
    EXPECT_TRUE(sm.status().login_time.empty());
    EXPECT_TRUE(sm.status().ext.sys_version.empty());
    EXPECT_TRUE(sm.status().date.empty());
    EXPECT_EQ(sm.status().progress_current, 0);
}

TEST_F(TdStateMachineTest, DisconnectFromIdleNoOp) {
    auto notif = sm.on_disconnect();
    EXPECT_EQ(sm.state(), TdState::Idle);
    EXPECT_FALSE(notif.has_value());
}

TEST_F(TdStateMachineTest, DisconnectFromDisconnected) {
    sm.on_connect();
    sm.on_front_connected();
    sm.on_front_disconnected(0x1001);
    EXPECT_EQ(sm.state(), TdState::Disconnected);
    auto notif = sm.on_disconnect();
    EXPECT_EQ(sm.state(), TdState::Idle);
    ASSERT_TRUE(notif.has_value());
    EXPECT_EQ(notif->message, "交易已断开");
    // 重连后走无认证路径登录: 失败同样停在 5/10「登录失败」——失败位置与「认证过没有」
    // 无关 (ADR 0059 决策 1), 唯一的失败态就是它自己那一段。
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_login();
    auto login_failed = sm.on_login_failed(TdFailureCode::LoginRejected, "CTP:user not found", 3);
    EXPECT_EQ(sm.state(), TdState::LoginFailed);
    ASSERT_TRUE(login_failed.has_value());
    EXPECT_EQ(login_failed->level, dztrader::NotifyLevel::Error);
    EXPECT_EQ(sm.status().progress_current, 5);
}

// --- Ready 状态 progress_current=10 (max) ---

TEST_F(TdStateMachineTest, ReadyStateProgressIsMax) {
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_success();
    sm.on_req_login();
    sm.on_login_success("v", "d", "t");
    sm.on_req_settlement_confirm();
    sm.on_settlement_confirmed();
    sm.on_req_settlement_query();
    sm.on_settlement_query_done();
    EXPECT_EQ(sm.status().progress_current, sm.status().progress_max);
    EXPECT_EQ(sm.status().progress_current, 10);
}

// --- last_error 清空时机 (契约 td-status §2.5) ---

namespace {

/// 把状态机推进到 AuthFailed 并返回 (夹具: on_connect 会清 last_error, 故先转再写)。
void drive_to_auth_failed(TdStateMachine& sm, int error_id = 3) {
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_failed(TdFailureCode::AuthRejected, "CTP:用户认证失败", error_id);
}

}  // namespace

TEST_F(TdStateMachineTest, LastErrorClearedOnNextLoginAttempt) {
    drive_to_auth_failed(sm);
    ASSERT_TRUE(sm.status().last_error.has_value());

    // 先登出 (进 Idle): last_error 不清空 —— 保留供回看 (ADR 0059 决策 6)
    sm.on_disconnect();
    EXPECT_EQ(sm.state(), TdState::Idle);
    ASSERT_TRUE(sm.status().last_error.has_value()) << "logout must keep the last failure";
    EXPECT_EQ(sm.status().last_error->code, "auth_rejected");

    // 下一次登录尝试被受理 = on_connect: 清空
    sm.on_connect();
    EXPECT_FALSE(sm.status().last_error.has_value());
}

TEST_F(TdStateMachineTest, LastErrorClearedOnReady) {
    drive_to_auth_failed(sm);
    ASSERT_TRUE(sm.status().last_error.has_value());

    // 重来一遍走到 Ready: 转 Ready 时清空
    sm.on_disconnect();
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_success();
    sm.on_req_login();
    sm.on_login_success("v1.0", "20260726", "09:00:00");
    sm.on_req_settlement_confirm();
    sm.on_settlement_confirmed();
    sm.on_req_settlement_query();
    sm.on_settlement_query_done();
    ASSERT_EQ(sm.state(), TdState::Ready);
    EXPECT_FALSE(sm.status().last_error.has_value());
}

TEST_F(TdStateMachineTest, LastErrorKeptAcrossDisconnect) {
    // 断线 (Disconnected) 不是「新尝试受理」也不是「就绪」: last_error 保留,
    // 用户仍能看到上次失败的原因。
    drive_to_auth_failed(sm);
    sm.on_front_disconnected(0x1001);
    EXPECT_EQ(sm.state(), TdState::Disconnected);
    ASSERT_TRUE(sm.status().last_error.has_value());
    EXPECT_EQ(sm.status().last_error->code, "auth_rejected");
}

TEST_F(TdStateMachineTest, AuthFailedDoesNotRollBackProgress) {
    // 核心回归: 失败态的 current 必须等于它停住那一段的数值, 不得回退到上一段。
    sm.on_connect();
    sm.on_front_connected();
    const int at_connected = sm.status().progress_current;
    sm.on_req_authenticate();
    const int at_authenticating = sm.status().progress_current;
    sm.on_authenticate_failed(TdFailureCode::AuthTimeout, "", 0);
    EXPECT_EQ(sm.status().progress_current, at_authenticating);
    EXPECT_NE(at_authenticating, at_connected)
        << "test premise: auth stage must differ from connected";
    EXPECT_LT(sm.status().progress_current, sm.status().progress_max)
        << "failure is not an endpoint";
    EXPECT_GT(sm.status().progress_current, sm.status().progress_min)
        << "failure is not an endpoint";
}

// --- TdState -> dztrader::AccountState 三态聚合映射 (契约 account-status) ---

TEST(AccountStateMapping, TripleStateAggregation) {
    using namespace dztrader::ctp;
    EXPECT_EQ(account_state_of(TdState::Idle), dztrader::AccountState::Offline);
    EXPECT_EQ(account_state_of(TdState::Disconnected), dztrader::AccountState::Offline);
    EXPECT_EQ(account_state_of(TdState::Connecting), dztrader::AccountState::LoggingIn);
    EXPECT_EQ(account_state_of(TdState::Connected), dztrader::AccountState::LoggingIn);
    EXPECT_EQ(account_state_of(TdState::Authenticating), dztrader::AccountState::LoggingIn);
    EXPECT_EQ(account_state_of(TdState::AuthFailed), dztrader::AccountState::LoggingIn);
    EXPECT_EQ(account_state_of(TdState::Authenticated), dztrader::AccountState::LoggingIn);
    EXPECT_EQ(account_state_of(TdState::LoggingIn), dztrader::AccountState::LoggingIn);
    EXPECT_EQ(account_state_of(TdState::LoginFailed), dztrader::AccountState::LoggingIn);
    EXPECT_EQ(account_state_of(TdState::LoggedIn), dztrader::AccountState::LoggingIn);
    EXPECT_EQ(account_state_of(TdState::Confirming), dztrader::AccountState::LoggingIn);
    EXPECT_EQ(account_state_of(TdState::SettlementConfirmFailed),
              dztrader::AccountState::LoggingIn);
    EXPECT_EQ(account_state_of(TdState::LoadingInstruments), dztrader::AccountState::LoggingIn);
    EXPECT_EQ(account_state_of(TdState::InstrumentsLoadFailed), dztrader::AccountState::LoggingIn);
    EXPECT_EQ(account_state_of(TdState::PositionQueryFailed), dztrader::AccountState::LoggingIn);
    EXPECT_EQ(account_state_of(TdState::QueryingSettlement), dztrader::AccountState::LoggingIn);
    EXPECT_EQ(account_state_of(TdState::Ready), dztrader::AccountState::Ready);
}

/// #790: 枚举全集必须与聚合断言同步 —— 逐值断言不会因为「多了一个状态」而红,
/// 只有计数 + 逐值循环能钉住漏映射 (account_state_of 的 switch 无 default 分支)。
TEST(AccountStateMapping, EveryStateIsEnumerated) {
    using namespace dztrader::ctp;
    int mapped = 0;
    for (const auto state : magic_enum::enum_values<TdState>()) {
        const auto aggregated = account_state_of(state);
        EXPECT_TRUE(aggregated == dztrader::AccountState::Offline ||
                    aggregated == dztrader::AccountState::LoggingIn ||
                    aggregated == dztrader::AccountState::Ready)
            << "unexpected aggregation for " << magic_enum::enum_name(state);
        ++mapped;
    }
    EXPECT_EQ(mapped, 17) << "contract td-status §2.2 lists 17 states; keep them in sync";
}

// --- TdStatus JSON 形状（契约 td-status §2.1：通用层 + ext 分层）---

TEST(TdStatusJsonTest, PayloadMatchesContractShape) {
    using namespace dztrader::ctp;
    TdStateMachine sm;
    sm.set_api_version("v6.7.2");
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_success();
    sm.on_req_login();
    sm.on_login_success("v6.7.2_20240105", "20260808", "2026-08-08 08:45:32");

    nlohmann::json j = sm.status();

    // 通用层（契约 td-status §2.1）：date / login_time / state / progress_* 在顶层
    EXPECT_EQ(j["date"], "20260808");
    EXPECT_EQ(j["login_time"], "2026-08-08 08:45:32");
    EXPECT_EQ(j["state"], "LoggedIn");
    EXPECT_EQ(j["progress_max"], 10);

    // 柜台特有字段进 ext（§2.3），不再在顶层
    ASSERT_TRUE(j.contains("ext"));
    EXPECT_EQ(j["ext"]["api_version"], "v6.7.2");
    EXPECT_EQ(j["ext"]["sys_version"], "v6.7.2_20240105");
    EXPECT_FALSE(j.contains("api_version"));
    EXPECT_FALSE(j.contains("sys_version"));
}

TEST(TdStatusJsonTest, IdleClearsSessionFieldsInsideExt) {
    using namespace dztrader::ctp;
    TdStateMachine sm;
    sm.set_api_version("v6.7.2");
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_success();
    sm.on_req_login();
    sm.on_login_success("sys_ver", "20260808", "2026-08-08 08:45:32");
    sm.on_disconnect();

    EXPECT_TRUE(sm.status().date.empty());
    EXPECT_TRUE(sm.status().login_time.empty());
    EXPECT_TRUE(sm.status().ext.sys_version.empty());
    // api_version 是进程生命周期常量，Idle 时保留
    EXPECT_EQ(sm.status().ext.api_version, "v6.7.2");
}

// ============================================================================
// RTN_TD_STATUS payload: 未知枚举计数进 ext（契约 td-status §2.3，issue #367）
// ============================================================================

TEST(TdStatusPayloadTest, AddsUnknownEnumCountersUnderExt) {
    using namespace dztrader::ctp;
    TdStatus status;
    status.account_id = "acc1";
    status.state = TdState::Ready;
    status.ext.api_version = "v6.7.2";

    UnknownEnumCounts counts;
    counts.order_status = 3;
    counts.direction = 1;
    counts.price_type = 0;
    counts.position_effect = 2;
    EXPECT_EQ(counts.total(), 6u);

    const nlohmann::json j = td_status_payload(status, counts);
    // 按种类分开计数：合并成一个总数会让运维无法判断该补映射还是该查数据源。
    EXPECT_EQ(j["ext"]["unknown_order_status"], 3);
    EXPECT_EQ(j["ext"]["unknown_direction"], 1);
    EXPECT_EQ(j["ext"]["unknown_price_type"], 0);
    EXPECT_EQ(j["ext"]["unknown_position_effect"], 2);
    // 既有字段不被覆盖
    EXPECT_EQ(j["ext"]["api_version"], "v6.7.2");
    EXPECT_EQ(j["state"], "Ready");
    EXPECT_EQ(j["account_id"], "acc1");
}

TEST(TdStatusPayloadTest, ZeroCountsStillEmitted) {
    using namespace dztrader::ctp;
    // 计数为 0 也必须出现（前端与运维靠字段是否存在判断网关版本，缺失 = 老网关）。
    const nlohmann::json j = td_status_payload(TdStatus{}, UnknownEnumCounts{});
    ASSERT_TRUE(j.contains("ext"));
    EXPECT_EQ(j["ext"]["unknown_order_status"], 0);
    EXPECT_EQ(j["ext"]["unknown_direction"], 0);
    EXPECT_EQ(j["ext"]["unknown_price_type"], 0);
    EXPECT_EQ(j["ext"]["unknown_position_effect"], 0);
}

// ============================================================================
// RTN_TD_STATUS payload: last_error（契约 td-status §2.5）
// ============================================================================

TEST(TdStatusPayloadTest, LastErrorIsNullWhenNoFailure) {
    using namespace dztrader::ctp;
    // 无未清空失败时必须是显式 null（不是缺键、不是空对象）：前端用「非 null + timestamp
    // 变化」作登录 pending 清除信号，缺键与 null 必须同义。
    const nlohmann::json j = td_status_payload(TdStatus{}, UnknownEnumCounts{});
    ASSERT_TRUE(j.contains("last_error"));
    EXPECT_TRUE(j["last_error"].is_null());
}

TEST(TdStatusPayloadTest, LastErrorCarriesCodeMessageErrorIdAndTimestamp) {
    using namespace dztrader::ctp;
    TdStatus status;
    status.account_id = "acc1";
    status.state = TdState::AuthFailed;
    status.last_error = TdLastError{"auth_rejected", "CTP:用户认证失败", 3, 1'700'000'000};

    const nlohmann::json j = td_status_payload(status, UnknownEnumCounts{});
    ASSERT_TRUE(j["last_error"].is_object());
    EXPECT_EQ(j["last_error"]["code"], "auth_rejected");
    EXPECT_EQ(j["last_error"]["message"], "CTP:用户认证失败");
    EXPECT_EQ(j["last_error"]["error_id"], 3);
    EXPECT_EQ(j["last_error"]["timestamp"], 1'700'000'000);
}

TEST(TdStatusPayloadTest, SettlementUnconfirmedIsTopLevelBooleanBothWays) {
    using namespace dztrader::ctp;
    // 契约 td-status §2.1: 标记是**通用层**字段, 在 payload 顶层 (不是 ext); 前端/运维按它
    // 判断「本次会话降级运行」, 因此 true / false 两向都必须显式带出。
    TdStatus status;
    status.state = TdState::LoadingInstruments;
    status.progress_current = 8;

    const nlohmann::json confirmed = td_status_payload(status, UnknownEnumCounts{});
    ASSERT_TRUE(confirmed.contains("settlement_unconfirmed"));
    EXPECT_FALSE(confirmed["settlement_unconfirmed"].get<bool>());
    EXPECT_FALSE(confirmed["ext"].contains("settlement_unconfirmed"))
        << "a generic status field must not be smuggled under ext";

    status.settlement_unconfirmed = true;
    const nlohmann::json unconfirmed = td_status_payload(status, UnknownEnumCounts{});
    ASSERT_TRUE(unconfirmed.contains("settlement_unconfirmed"));
    EXPECT_TRUE(unconfirmed["settlement_unconfirmed"].get<bool>());
}

TEST(TdStatusPayloadTest, PositionFailureCodesSerializeToWireStrings) {
    using namespace dztrader::ctp;
    // 新码的线上字符串即协议 (契约 td-status §2.5): 从**状态机真实失败出口**到 payload 的
    // 链路逐字校验 —— 手搓 TdLastError 会绕过 td_failure_code_str, 漏掉「枚举 → 字符串」映射。
    struct Case {
        TdFailureCode code;
        const char* wire;
        int error_id;
    };
    for (const Case& c : {Case{TdFailureCode::PositionRejected, "position_rejected", 3},
                          Case{TdFailureCode::PositionTimeout, "position_timeout", 0}}) {
        TdStateMachine sm;
        drive_to_loading_instruments(sm);
        sm.on_position_query_failed(c.code, "detail", c.error_id);
        ASSERT_EQ(sm.state(), TdState::PositionQueryFailed);

        const nlohmann::json j = td_status_payload(sm.status(), UnknownEnumCounts{});
        ASSERT_TRUE(j["last_error"].is_object());
        EXPECT_EQ(j["last_error"]["code"], c.wire);
        EXPECT_EQ(j["last_error"]["error_id"], c.error_id);
        EXPECT_EQ(j["state"], "PositionQueryFailed");
        EXPECT_EQ(j["progress_current"], 8);
        EXPECT_EQ(j["progress_desc"], "持仓查询失败");
    }
}

TEST(TdStatusJsonTest, LastErrorIsSerializedWithStatus) {
    using namespace dztrader::ctp;
    // NLOHMANN 宏路径也要能带出 last_error（Payload 构造里 json = status 走这条）。
    TdStateMachine sm;
    sm.on_connect();
    sm.on_front_connected();
    sm.on_req_authenticate();
    sm.on_authenticate_failed(TdFailureCode::AuthTimeout, "10 秒内未收到响应", 0);

    const nlohmann::json j = sm.status();
    ASSERT_TRUE(j["last_error"].is_object());
    EXPECT_EQ(j["last_error"]["code"], "auth_timeout");
    EXPECT_EQ(j["last_error"]["error_id"], 0);
}

TEST(TdStatusPayloadTest, PayloadForFillsAccountIdFromFrameInstance) {
    using namespace dztrader::ctp;
    // #508：状态机不持有 account_id（per-account 实例由 AccountSession 管理），
    // 写帧点必须补上；空值会被前端当作「非法帧」整帧丢弃，导致交易日 / 登录时间 /
    // 上次失败全部显示为占位符。契约 td-status §3 要求该字段与帧头 instance_id 逐字相等。
    TdStatus from_state_machine;  // 状态机直出的快照：account_id 本来就是空串
    ASSERT_TRUE(from_state_machine.account_id.empty());

    const nlohmann::json j =
        td_status_payload_for(from_state_machine, "116949", UnknownEnumCounts{});
    EXPECT_EQ(j["account_id"], "116949");
    EXPECT_FALSE(j["account_id"].get<std::string>().empty())
        << "an empty account_id is not 'optional' — consumers drop the whole frame";
    // 其余状态字段照常带出（补 account_id 不得吞掉状态快照）
    EXPECT_EQ(j["state"], "Idle");
    EXPECT_TRUE(j.contains("last_error"));
    EXPECT_TRUE(j["last_error"].is_null());
}

TEST(TdStatusPayloadTest, PayloadForDoesNotMutateCallerStatus) {
    using namespace dztrader::ctp;
    // 取副本赋值：调用方（状态机）不该因为写帧而"记住"账户标识。
    TdStatus origin;
    origin.state = TdState::Ready;
    (void)td_status_payload_for(origin, "116949", UnknownEnumCounts{});
    EXPECT_TRUE(origin.account_id.empty()) << "filling the payload must not write back";
}

TEST(TdFailureCodeTest, CodeStringsMatchContract) {
    using namespace dztrader::ctp;
    // 线上码表（契约 td-status §2.5）：字符串即协议, 改名是破坏性变更。
    // #790: settlement_timeout 已删除 —— 结算确认超时改为重发一次, 两次皆无响应时继续登录
    // 并置 settlement_unconfirmed 标记 (不写 last_error), 该码不再可达。
    EXPECT_EQ(std::string(td_failure_code_str(TdFailureCode::ConnectTimeout)), "connect_timeout");
    EXPECT_EQ(std::string(td_failure_code_str(TdFailureCode::AuthRejected)), "auth_rejected");
    EXPECT_EQ(std::string(td_failure_code_str(TdFailureCode::AuthTimeout)), "auth_timeout");
    EXPECT_EQ(std::string(td_failure_code_str(TdFailureCode::LoginRejected)), "login_rejected");
    EXPECT_EQ(std::string(td_failure_code_str(TdFailureCode::LoginTimeout)), "login_timeout");
    EXPECT_EQ(std::string(td_failure_code_str(TdFailureCode::LoginParseError)),
              "login_parse_error");
    EXPECT_EQ(std::string(td_failure_code_str(TdFailureCode::DayLoadFailed)), "day_load_failed");
    EXPECT_EQ(std::string(td_failure_code_str(TdFailureCode::LoginSendFailed)),
              "login_send_failed");
    EXPECT_EQ(std::string(td_failure_code_str(TdFailureCode::SettlementRejected)),
              "settlement_rejected");
    EXPECT_EQ(std::string(td_failure_code_str(TdFailureCode::InstrumentsRejected)),
              "instruments_rejected");
    EXPECT_EQ(std::string(td_failure_code_str(TdFailureCode::InstrumentsTimeout)),
              "instruments_timeout");
    EXPECT_EQ(std::string(td_failure_code_str(TdFailureCode::PositionRejected)),
              "position_rejected");
    EXPECT_EQ(std::string(td_failure_code_str(TdFailureCode::PositionTimeout)), "position_timeout");
}

TEST(TdFailureCodeTest, EveryCodeIsCoveredByTheContractTable) {
    // 契约 td-status §2.5 码表是 13 项 (#790: 删 settlement_timeout, 增 position_rejected /
    // position_timeout)；枚举漏一个码或改名, 上面那条逐项断言会红, 但「新增枚举值却忘了
    // 补契约表」只有计数能钉住 —— 逐项断言不会因为多了一个值而失败。
    int reachable = 0;
    for (const auto code : magic_enum::enum_values<TdFailureCode>()) {
        EXPECT_NE(std::string(td_failure_code_str(code)), "unknown")
            << "every enum value must have a wire string: " << magic_enum::enum_name(code);
        ++reachable;
    }
    EXPECT_EQ(reachable, 13) << "contract td-status §2.5 lists 13 codes; keep them in sync";
}

// ============================================================================
// RTN_TD_STATUS payload: 合规计数进 ext.compliance（#585 / 契约 td-status §2.3）
// ============================================================================

TEST(TdStatusPayloadTest, ComplianceCountersSerializedUnderExt) {
    using namespace dztrader::ctp;
    ComplianceCounters counters;
    counters.order_count = 7;
    counters.cancel_count = 2;
    counters.duplicate_open_count = 1;
    counters.duplicate_close_count = 3;
    counters.duplicate_cancel_count = 4;

    const nlohmann::json j = td_status_payload(TdStatus{}, UnknownEnumCounts{}, counters);
    ASSERT_TRUE(j["ext"].contains("compliance"));
    const auto& c = j["ext"]["compliance"];
    EXPECT_EQ(c["order_count"], 7);
    EXPECT_EQ(c["cancel_count"], 2);
    EXPECT_EQ(c["duplicate_open_count"], 1);
    EXPECT_EQ(c["duplicate_close_count"], 3);
    EXPECT_EQ(c["duplicate_cancel_count"], 4);
    // 既有 ext 字段不被覆盖（同一份 payload 里两类计数并存）。
    EXPECT_TRUE(j["ext"].contains("unknown_order_status"));
}

TEST(TdStatusPayloadTest, ComplianceCountersZeroStillEmitted) {
    using namespace dztrader::ctp;
    // 计数为 0 也必须出现：字段存在性是「网关有合规计数能力」的版本判据，
    // 与未知枚举计数同口径（缺失 = 老网关，前端/运维不得把缺失当 0）。
    const nlohmann::json j = td_status_payload(TdStatus{}, UnknownEnumCounts{});
    ASSERT_TRUE(j["ext"].contains("compliance"));
    EXPECT_EQ(j["ext"]["compliance"]["order_count"], 0);
    EXPECT_EQ(j["ext"]["compliance"]["cancel_count"], 0);
    EXPECT_EQ(j["ext"]["compliance"]["duplicate_cancel_count"], 0);
}

TEST(TdStatusPayloadTest, PayloadForCarriesComplianceCounters) {
    using namespace dztrader::ctp;
    ComplianceCounters counters;
    counters.order_count = 2;
    const nlohmann::json j =
        td_status_payload_for(TdStatus{}, "116949", UnknownEnumCounts{}, counters);
    EXPECT_EQ(j["account_id"], "116949");
    EXPECT_EQ(j["ext"]["compliance"]["order_count"], 2);
}
