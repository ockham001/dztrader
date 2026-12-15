// 登录链协议场景（#909）：由假 CTP 测试后端的默认 happy path / 故障注入 / 显式脚本与
// 测试端泵、虚拟时钟驱动；无 sleep、无真实时间等待、不读会话私有成员。
//
// 覆盖边界（#909）：连接 / 认证 / 登录 / 结算确认 / 合约加载 / 资金查询 / 结算单查询的
// 拒绝与超时、迟到响应、无效交易日、锁号与恢复、断线重连、单步覆盖与整段流程脚本。
// **持仓查询超时（kPositionQueryTimeout = 5 分钟）不在此文件覆盖**：生产没有对应的缩时
// 测试入口，本票不允许扩大生产测试入口，且禁止 sleep / 真实等待；其余各步超时均已覆盖。
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>
#include <vector>

#include "td/td_api_pure.h"  // TdLoginLockout（#791）
#include "td_scenario_fixture.h"

namespace dztrader::ctp {
namespace {

using test::FakeCallback;
using test::FakeCallbackKind;
using test::FakeFlowStep;
using test::FakeRequestKind;
using test::FakeStep;
using test::TdScenarioFixture;

using std::chrono::milliseconds;
using std::chrono::seconds;

bool contains(const std::vector<std::string>& values, const std::string& needle) {
    return std::find(values.begin(), values.end(), needle) != values.end();
}

/// CTP 错误响应结构（ASCII 正文：CTP ErrorMsg 在 Windows / Linux 都按 GBK 解码，非 ASCII
/// 字面量会让期望值依赖平台字节；编码转换本身由 libs/core 的 encoding_test 覆盖）。
CThostFtdcRspInfoField rsp_error_info(int error_id, const char* message) {
    CThostFtdcRspInfoField info{};
    info.ErrorID = error_id;
    std::strcpy(info.ErrorMsg, message);
    return info;
}

class TdLoginChainTest : public TdScenarioFixture {
protected:
    /// 从 Connected 走生产 `req_authenticate()`（认证超时定时器随之武装）。
    void begin_login_from_connected() {
        session_->advance_login_chain_for_test(TdState::Connected);
        ASSERT_EQ(session_->state(), TdState::Connected);
        session_->request_authenticate_for_test();
        ASSERT_EQ(session_->state(), TdState::Authenticating);
    }

    void pump_until_state(TdState target) {
        ASSERT_TRUE(pump_until([this, target] { return session_->state() == target; }))
            << "expected state " << static_cast<int>(target) << " but got "
            << static_cast<int>(session_->state());
    }

    bool pump_to_ready() {
        return pump_until([this] { return session_->is_ready(); });
    }

    /// 柜台侧错误 is_last 回调（用于在不触发重试定时器的情况下驱动尝试序列）。
    FakeCallback position_error_callback(int request_id, int error_id, const char* message) {
        FakeCallback callback;
        callback.kind = FakeCallbackKind::kRspQryInvestorPosition;
        callback.request_id = request_id;
        callback.is_last = true;
        callback.rsp_info = rsp_error_info(error_id, message);
        return callback;
    }
};

// ============================================================================
// 1. 登录全链成功（默认 happy path + 泵 / 虚拟时钟）
// ============================================================================

TEST_F(TdLoginChainTest, HappyPathDrivenByBackendPumpReachesReady) {
    session_->set_sync_instruments(true);
    session_->advance_login_chain_for_test(TdState::Connected);
    session_->request_authenticate_for_test();
    ASSERT_EQ(session_->state(), TdState::Authenticating);

    ASSERT_TRUE(pump_until([this] { return session_->is_ready(); }))
        << "default happy path must drive the login chain to Ready";

    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(session_->state_machine().status().progress_current, 10);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_FALSE(session_->state_machine().status().settlement_unconfirmed);
    EXPECT_TRUE(timer_queue_.empty());

    ASSERT_EQ(backend().authenticate_requests.size(), 1u);
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    // 查询通道最小发送间隔（虚拟时钟）: 相邻查询请求间隔 >= 1100ms。
    EXPECT_GE(backend().instrument_query_requests[0].clock_ms -
                  backend().settlement_confirm_requests[0].clock_ms,
              0);
    EXPECT_GE(backend().position_query_requests[0].clock_ms -
                  backend().instrument_query_requests[0].clock_ms,
              1100);
    EXPECT_GE(backend().trading_account_query_requests[0].clock_ms -
                  backend().position_query_requests[0].clock_ms,
              1100);
    EXPECT_GE(backend().settlement_info_query_requests[0].clock_ms -
                  backend().trading_account_query_requests[0].clock_ms,
              1100);

    ASSERT_EQ(notifications_.size(), 2u);
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_INFO);
    EXPECT_FALSE(notifications_[0].popup);
    EXPECT_EQ(notifications_[0].message, "账户 acc1 登录成功");
    EXPECT_EQ(notifications_[1].level, DZ_NOTIFY_INFO);
    EXPECT_FALSE(notifications_[1].popup);
    EXPECT_NE(notifications_[1].message.find("查询到 1 个合约"), std::string::npos)
        << notifications_[1].message;

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments WHERE instrument_id='IF2506'"),
              1);

    // SHM 帧：持仓与资金各写出一帧（公开可观察面）。
    const auto frames = read_frame_instruments();
    EXPECT_TRUE(contains(frames.positions, "IF2506"));
    EXPECT_EQ(frames.funds.size(), 1u);
    if (!frames.funds.empty()) {
        EXPECT_EQ(frames.funds[0], "acc1");
    }
}

TEST_F(TdLoginChainTest, ConnectEventWithoutAuthCodeGoesDirectlyToLoginAndReachesReady) {
    // 常规测试不调 open()，auth_code_ 为空：从 Connecting 注入前置连接后，
    // on_front_connected 跳过认证直接 req_login，再经默认 happy path 走完结算确认/查询链。
    session_->advance_login_chain_for_test(TdState::Connecting);
    ASSERT_EQ(session_->state(), TdState::Connecting);
    backend().inject_front_connected();

    ASSERT_TRUE(pump_to_ready()) << "connecting event must drive the chain to Ready";
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_FALSE(session_->state_machine().status().settlement_unconfirmed);
    EXPECT_TRUE(timer_queue_.empty());

    EXPECT_TRUE(backend().authenticate_requests.empty())
        << "empty auth_code must skip authentication and call req_login directly";
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);

    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_INFO);
    EXPECT_EQ(notifications_[0].message, "账户 acc1 登录成功");

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
}

// ============================================================================
// 2. 各步拒绝（FakeStep::reject 经默认路径注入）
// ============================================================================

TEST_F(TdLoginChainTest, AuthRejectedStopsAtAuthFailedWithRejectNotification) {
    backend().push_step(FakeRequestKind::kAuthenticate, FakeStep::reject(3, "CTP:auth rejected"));
    begin_login_from_connected();

    ASSERT_TRUE(pump_one()) << "the injected reject callback must be delivered";
    EXPECT_EQ(session_->state(), TdState::AuthFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 3);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "auth_rejected");
    EXPECT_EQ(last_error->error_id, 3);
    EXPECT_EQ(last_error->message, "CTP:auth rejected");
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_ERROR);
    EXPECT_TRUE(notifications_[0].popup);
    EXPECT_NE(notifications_[0].message.find("认证失败（CTP:auth rejected）"), std::string::npos)
        << notifications_[0].message;
    EXPECT_TRUE(backend().user_login_requests.empty())
        << "an auth rejection must not send a login request";
    EXPECT_TRUE(timer_queue_.empty()) << "the auth response must cancel the auth timeout timer";
}

TEST_F(TdLoginChainTest, LoginRejectedStopsAtLoginFailedWithoutSettlementConfirm) {
    backend().push_step(FakeRequestKind::kUserLogin, FakeStep::reject(3, "CTP:wrong password"));
    begin_login_from_connected();

    pump_until_state(TdState::LoginFailed);
    EXPECT_EQ(session_->state(), TdState::LoginFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 5);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "login_rejected");
    EXPECT_EQ(last_error->error_id, 3);
    EXPECT_EQ(last_error->message, "CTP:wrong password");
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_ERROR);
    EXPECT_TRUE(notifications_[0].popup);
    EXPECT_NE(notifications_[0].message.find("交易登录失败（CTP:wrong password）"),
              std::string::npos)
        << notifications_[0].message;
    EXPECT_TRUE(backend().settlement_confirm_requests.empty())
        << "a login rejection must not send the settlement confirm request";
    EXPECT_TRUE(backend().instrument_query_requests.empty());
    EXPECT_TRUE(timer_queue_.empty()) << "the login response must cancel the login timeout timer";
}

TEST_F(TdLoginChainTest, SettlementConfirmRejectedStopsAtSettlementConfirmFailed) {
    backend().push_step(FakeRequestKind::kSettlementConfirm,
                        FakeStep::reject(31, "settlement rejected"));
    begin_login_from_connected();

    pump_until_state(TdState::SettlementConfirmFailed);
    EXPECT_EQ(session_->state(), TdState::SettlementConfirmFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 7);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "settlement_rejected");
    EXPECT_EQ(last_error->error_id, 31);
    EXPECT_EQ(last_error->message, "柜台拒绝，错误码 31：settlement rejected");
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
    EXPECT_TRUE(backend().instrument_query_requests.empty())
        << "a settlement confirm rejection must not query instruments";
    ASSERT_EQ(notifications_.size(), 2u);
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_INFO);  // 登录成功
    EXPECT_EQ(notifications_[1].level, DZ_NOTIFY_ERROR);
    EXPECT_TRUE(notifications_[1].popup);
    EXPECT_NE(notifications_[1].message.find(
                  "结算单确认失败（柜台拒绝，错误码 31：settlement rejected）"),
              std::string::npos)
        << notifications_[1].message;
    EXPECT_TRUE(timer_queue_.empty())
        << "the confirm failure must cancel the settlement confirm watchdog";
}

TEST_F(TdLoginChainTest, InstrumentsQueryRejectedStopsAtInstrumentsLoadFailed) {
    backend().push_step(FakeRequestKind::kQryInstrument, FakeStep::reject(31, "no instrument"));
    begin_login_from_connected();

    pump_until_state(TdState::InstrumentsLoadFailed);
    EXPECT_EQ(session_->state(), TdState::InstrumentsLoadFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 8);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "instruments_rejected");
    EXPECT_EQ(last_error->error_id, 31);
    EXPECT_EQ(last_error->message, "柜台拒绝，错误码 31：no instrument");
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    EXPECT_TRUE(backend().position_query_requests.empty())
        << "an instrument rejection must not query positions";
    ASSERT_EQ(notifications_.size(), 2u);
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_INFO);
    EXPECT_EQ(notifications_[1].level, DZ_NOTIFY_ERROR);
    EXPECT_TRUE(notifications_[1].popup);
    EXPECT_NE(notifications_[1].message.find("合约加载失败（柜台拒绝，错误码 31：no instrument）"),
              std::string::npos)
        << notifications_[1].message;
    EXPECT_TRUE(timer_queue_.empty()) << "the instrument rejection must cancel the load watchdog";
}

TEST_F(TdLoginChainTest, PositionQueryRejectedRetriesThenStopsAtPositionQueryFailed) {
    // 首次失败（push_step reject）只排重试定时器；随后用 inject_callback 以同一 request_id
    // 重复投递错误 is_last 回调，驱动重试预算耗尽（1 + kPositionQueryMaxRetries 次失败），
    // 不 sleep、不等 3 秒重试定时器真正触发。
    backend().push_step(FakeRequestKind::kQryInvestorPosition,
                        FakeStep::reject(31, "position failed"));
    begin_login_from_connected();

    ASSERT_TRUE(pump_until([this] { return backend().position_query_requests.size() == 1; }));
    ASSERT_EQ(session_->state(), TdState::LoadingInstruments);
    const int position_request_id = backend().position_query_requests[0].request_id;
    ASSERT_GT(position_request_id, 0);
    ASSERT_EQ(notifications_.size(), 1u) << "premise: only the login success INFO so far";
    ASSERT_EQ(backend().pending_callback_count(), 1u);

    ASSERT_TRUE(pump_one());  // 交付首条 reject 回调
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments)
        << "the first failure must stay on the login chain and schedule a retry";
    EXPECT_FALSE(session_->position_query_ok());
    EXPECT_EQ(notifications_.size(), 1u)
        << "no failure notification while the retry budget remains";
    ASSERT_FALSE(timer_queue_.empty()) << "the first failure must schedule a retry timer";
    EXPECT_LE(timer_queue_.next_timeout(), std::chrono::seconds(3))
        << "the scheduled timer must be the 3s retry, not the 5min attempt watchdog";
    EXPECT_TRUE(backend().trading_account_query_requests.empty());

    constexpr int kTotalAttempts = 1 + kPositionQueryMaxRetries;  // 首次 + 3 次重试
    for (int attempt = 2; attempt <= kTotalAttempts; ++attempt) {
        backend().inject_callback(
            position_error_callback(position_request_id, 31, "position failed"));
        ASSERT_EQ(backend().pending_callback_count(), 1u);
        ASSERT_TRUE(pump_one());
        if (attempt < kTotalAttempts) {
            EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
            EXPECT_EQ(notifications_.size(), 1u);
            ASSERT_FALSE(timer_queue_.empty());
            EXPECT_LE(timer_queue_.next_timeout(), std::chrono::seconds(3));
        }
    }

    EXPECT_EQ(session_->state(), TdState::PositionQueryFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 8);
    EXPECT_EQ(session_->state_machine().status().progress_desc, "持仓查询失败");
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "position_rejected");
    EXPECT_EQ(last_error->error_id, 31);
    EXPECT_EQ(last_error->message, "柜台返回错误，错误码 31：position failed");
    EXPECT_FALSE(session_->position_query_ok());
    EXPECT_EQ(backend().position_query_requests.size(), 1u)
        << "the injected responses reuse the same request id (the 3s retry timer never fired)";
    EXPECT_TRUE(timer_queue_.empty()) << "no timer may remain after the retry budget is exhausted";
    ASSERT_EQ(notifications_.size(), 2u);
    EXPECT_EQ(notifications_[1].level, DZ_NOTIFY_ERROR);
    EXPECT_TRUE(notifications_[1].popup);
    EXPECT_NE(
        notifications_[1].message.find("持仓查询失败（柜台返回错误，错误码 31：position failed）"),
        std::string::npos)
        << notifications_[1].message;
    EXPECT_TRUE(backend().trading_account_query_requests.empty())
        << "no fund query may be sent after position failure";

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0);
}

TEST_F(TdLoginChainTest, TradingAccountRejectedDegradesAndStillReachesReady) {
    backend().push_step(FakeRequestKind::kQryTradingAccount,
                        FakeStep::reject(31, "account rejected"));
    begin_login_from_connected();

    ASSERT_TRUE(pump_to_ready()) << "fund query rejection must degrade, not block Ready";
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_FALSE(session_->state_machine().status().settlement_unconfirmed);
    EXPECT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u)
        << "the settlement query must still run after fund degradation";
    ASSERT_EQ(notifications_.size(), 1u) << "degradation must not raise a failure notification";
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_INFO);
    EXPECT_TRUE(timer_queue_.empty());

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0)
        << "a rejected fund query must not write a fund row";
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
}

TEST_F(TdLoginChainTest, TradingAccountFlowControlDegradesViaWatchdogToReady) {
    // 流控 -3：请求已记录但柜台未受理，1.5s 后重试的定时器排进真 TimerQueue（本用例不 sleep
    // 不等待它）；用 0 秒资金查询看门狗 + tick() 走降级收口：不阻塞 Ready，不写资金行。
    session_->set_trading_account_query_timeout_for_test(seconds(0));
    backend().trading_account_query_return_codes = {-3, 0};
    begin_login_from_connected();

    ASSERT_TRUE(
        pump_until([this] { return backend().trading_account_query_requests.size() == 1; }));
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    EXPECT_EQ(backend().pending_callback_count(), 0u)
        << "a -3 send rejection must not produce a counter callback";
    ASSERT_FALSE(timer_queue_.empty());

    // 让 QueryPacer 的最小发送间隔在虚拟时钟上已满足，tick 后结算单查询可立即发出。
    advance_clock(1100);
    timer_queue_.tick();  // 0 秒看门狗到期：资金查询降级，继续结算单查询

    EXPECT_EQ(session_->state(), TdState::QueryingSettlement);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    ASSERT_EQ(notifications_.size(), 1u) << "fund flow control degradation is silent";
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_INFO);

    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_EQ(backend().trading_account_query_requests.size(), 1u)
        << "the 1.5s retry timer must not have fired during the fast test";

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
}

TEST_F(TdLoginChainTest, SettlementInfoRejectedIsNonFatalWarnAndReachesReady) {
    backend().push_step(FakeRequestKind::kQrySettlementInfo, FakeStep::reject(31, "no settlement"));
    begin_login_from_connected();

    ASSERT_TRUE(pump_to_ready()) << "settlement query rejection must not block Ready";
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    ASSERT_EQ(notifications_.size(), 2u);
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_INFO);
    EXPECT_EQ(notifications_[1].level, DZ_NOTIFY_WARN);
    EXPECT_FALSE(notifications_[1].popup);
    EXPECT_EQ(notifications_[1].message, "结算单查询失败，不影响登录");
    EXPECT_TRUE(timer_queue_.empty());

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements"), 0)
        << "a rejected settlement query must not archive a statement";
}

// ============================================================================
// 3. 各步超时（既有缩时入口 + 真 TimerQueue tick 或 expire_*_for_test，不 sleep）
// ============================================================================

TEST_F(TdLoginChainTest, ConnectTimeoutReturnsToIdleWithOfflineStateAndPopup) {
    session_->advance_login_chain_for_test(TdState::Connecting);
    ASSERT_EQ(session_->state(), TdState::Connecting);
    ASSERT_EQ(session_->state_machine().status().progress_current, 1);

    session_->expire_connect_timeout_for_test();

    EXPECT_EQ(session_->state(), TdState::Idle)
        << "connect timeout is the only path back to Idle (not a failure stage)";
    EXPECT_EQ(session_->state_machine().status().progress_current, 0);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "connect_timeout");
    EXPECT_EQ(last_error->error_id, 0);
    EXPECT_EQ(last_error->message, "30 秒内未连接上前置");
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_ERROR);
    EXPECT_TRUE(notifications_[0].popup);
    EXPECT_EQ(notifications_[0].message,
              "交易连接超时（30 秒内未连接上前置），账户保持在未登录，可直接重新登录");
    ASSERT_EQ(pushed_account_states_.size(), 1u);
    EXPECT_EQ(pushed_account_states_[0], DZ_ACCOUNT_OFFLINE);
    EXPECT_TRUE(backend().authenticate_requests.empty());
    EXPECT_TRUE(backend().user_login_requests.empty());
}

TEST_F(TdLoginChainTest, AuthTimeoutThroughRealTimerQueueStopsAtAuthFailed) {
    session_->set_auth_timeout_for_test(seconds(0));
    begin_login_from_connected();
    ASSERT_EQ(backend().authenticate_requests.size(), 1u);
    ASSERT_FALSE(timer_queue_.empty()) << "the auth timeout timer must be armed";

    timer_queue_.tick();  // 0 秒超时到点：真回调执行

    EXPECT_EQ(session_->state(), TdState::AuthFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 3);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "auth_timeout");
    EXPECT_EQ(last_error->error_id, 0);
    EXPECT_EQ(last_error->message, "10 秒内未收到柜台的认证响应");
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_ERROR);
    EXPECT_TRUE(notifications_[0].popup);
    EXPECT_NE(notifications_[0].message.find("认证超时（10 秒内未收到柜台的认证响应）"),
              std::string::npos)
        << notifications_[0].message;
    EXPECT_TRUE(backend().user_login_requests.empty());
    EXPECT_TRUE(timer_queue_.empty());
}

TEST_F(TdLoginChainTest, LoginTimeoutThroughRealTimerQueueStopsAtLoginFailed) {
    session_->set_login_timeout_for_test(seconds(0));
    session_->advance_login_chain_for_test(TdState::Authenticated);
    ASSERT_EQ(session_->state(), TdState::Authenticated);
    session_->request_login_for_test();
    ASSERT_EQ(session_->state(), TdState::LoggingIn);
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    ASSERT_FALSE(timer_queue_.empty()) << "the login timeout timer must be armed";

    timer_queue_.tick();  // 0 秒超时到点：真回调执行

    EXPECT_EQ(session_->state(), TdState::LoginFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 5);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "login_timeout");
    EXPECT_EQ(last_error->error_id, 0);
    EXPECT_EQ(last_error->message, "10 秒内未收到柜台的登录响应");
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_ERROR);
    EXPECT_TRUE(notifications_[0].popup);
    EXPECT_NE(notifications_[0].message.find("交易登录超时（10 秒内未收到柜台的登录响应）"),
              std::string::npos)
        << notifications_[0].message;
    EXPECT_TRUE(backend().settlement_confirm_requests.empty());
    EXPECT_TRUE(timer_queue_.empty());
}

TEST_F(TdLoginChainTest, SettlementConfirmTimeoutTwiceContinuesUnconfirmedToReady) {
    session_->set_settlement_confirm_timeout_for_test(seconds(0));
    backend().push_step(FakeRequestKind::kSettlementConfirm, FakeStep::timeout());
    backend().push_step(FakeRequestKind::kSettlementConfirm, FakeStep::timeout());
    begin_login_from_connected();
    pump_until_state(TdState::Confirming);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
    ASSERT_EQ(notifications_.size(), 1u) << "premise: only the login success INFO";
    ASSERT_FALSE(timer_queue_.empty());

    timer_queue_.tick();  // 第一次超时：重发一次，仍停在 Confirming，不通知
    EXPECT_EQ(session_->state(), TdState::Confirming);
    EXPECT_EQ(backend().settlement_confirm_requests.size(), 2u);
    EXPECT_EQ(notifications_.size(), 1u) << "the first timeout is not a failure";
    EXPECT_FALSE(session_->state_machine().status().settlement_unconfirmed);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());

    timer_queue_.tick();  // 第二次超时：置标记并继续登录，发起合约查询
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
    EXPECT_TRUE(session_->state_machine().status().settlement_unconfirmed);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value())
        << "unconfirmed is a flag, not a last_error";
    EXPECT_EQ(notifications_.size(), 1u) << "unconfirmed must not raise a failure popup";
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);

    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_TRUE(session_->state_machine().status().settlement_unconfirmed)
        << "the Ready transition must keep the unconfirmed flag for this session";
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_TRUE(timer_queue_.empty());
    EXPECT_EQ(backend().settlement_confirm_requests.size(), 2u);
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
}

TEST_F(TdLoginChainTest, LateSettlementConfirmSuccessAfterFirstTimeoutIsAccepted) {
    session_->set_settlement_confirm_timeout_for_test(seconds(0));
    begin_login_from_connected();
    pump_until_state(TdState::Confirming);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
    // 默认 happy 在首次请求时就已排定响应（虚拟时钟 +1100ms）；先 tick 第一次超时再泵。
    ASSERT_EQ(backend().pending_callback_count(), 1u);

    timer_queue_.tick();  // 第一次超时 → 重发（再排一条 happy 响应）
    EXPECT_EQ(session_->state(), TdState::Confirming);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 2u);
    ASSERT_EQ(backend().pending_callback_count(), 2u);

    ASSERT_TRUE(pump_one());  // 交付迟到（相对首次超时）的成功响应
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments)
        << "the late success response within the same session generation must be accepted";
    EXPECT_FALSE(session_->state_machine().status().settlement_unconfirmed);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_EQ(notifications_.size(), 1u);
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);

    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().settlement_unconfirmed)
        << "a confirmed session must not keep the unconfirmed flag";
    EXPECT_EQ(backend().settlement_confirm_requests.size(), 2u);
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
}

TEST_F(TdLoginChainTest, InstrumentsLoadTimeoutStopsAtInstrumentsLoadFailed) {
    session_->set_instruments_load_timeout_for_test(seconds(0));
    backend().push_step(FakeRequestKind::kQryInstrument, FakeStep::timeout());
    begin_login_from_connected();

    ASSERT_TRUE(pump_until([this] {
        return session_->state() == TdState::LoadingInstruments &&
               !backend().instrument_query_requests.empty();
    }));
    ASSERT_EQ(backend().pending_callback_count(), 0u)
        << "timeout step must not produce a counter response";
    ASSERT_FALSE(timer_queue_.empty());

    timer_queue_.tick();  // 0 秒看门狗到点

    EXPECT_EQ(session_->state(), TdState::InstrumentsLoadFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 8);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "instruments_timeout");
    EXPECT_EQ(last_error->error_id, 0);
    EXPECT_EQ(last_error->message, "查询 0 秒未收到最后一批响应");
    EXPECT_TRUE(backend().position_query_requests.empty());
    ASSERT_EQ(notifications_.size(), 2u);
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_INFO);
    EXPECT_EQ(notifications_[1].level, DZ_NOTIFY_ERROR);
    EXPECT_TRUE(notifications_[1].popup);
    EXPECT_NE(notifications_[1].message.find("合约加载超时（查询 0 秒未收到最后一批响应）"),
              std::string::npos)
        << notifications_[1].message;
    EXPECT_TRUE(timer_queue_.empty());
}

TEST_F(TdLoginChainTest, TradingAccountQueryTimeoutDegradesAndReachesReady) {
    session_->set_trading_account_query_timeout_for_test(seconds(0));
    backend().push_step(FakeRequestKind::kQryTradingAccount, FakeStep::timeout());
    begin_login_from_connected();

    ASSERT_TRUE(
        pump_until([this] { return backend().trading_account_query_requests.size() == 1; }));
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
    ASSERT_FALSE(timer_queue_.empty());

    // 虚拟时钟满足 QueryPacer 最小间隔后 tick 资金查询看门狗
    advance_clock(1100);
    timer_queue_.tick();

    EXPECT_EQ(session_->state(), TdState::QueryingSettlement);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());

    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_FALSE(session_->state_machine().status().settlement_unconfirmed);
    ASSERT_EQ(notifications_.size(), 1u) << "fund query timeout degradation is silent";
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_INFO);
    EXPECT_TRUE(timer_queue_.empty());

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0)
        << "a timed-out fund query must not write a fund row";
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
}

TEST_F(TdLoginChainTest, SettlementQueryTimeoutIsNonFatalWarnAndReachesReady) {
    session_->set_settlement_query_timeout_for_test(seconds(0));
    backend().push_step(FakeRequestKind::kQrySettlementInfo, FakeStep::timeout());
    begin_login_from_connected();

    pump_until_state(TdState::QueryingSettlement);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    ASSERT_EQ(backend().pending_callback_count(), 0u);
    ASSERT_FALSE(timer_queue_.empty());

    timer_queue_.tick();  // 0 秒结算单查询看门狗到点

    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    ASSERT_EQ(notifications_.size(), 2u);
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_INFO);
    EXPECT_EQ(notifications_[1].level, DZ_NOTIFY_WARN);
    EXPECT_FALSE(notifications_[1].popup);
    EXPECT_EQ(notifications_[1].message, "结算单查询失败，不影响登录");
    EXPECT_TRUE(timer_queue_.empty());

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements"), 0);
}

// 注：持仓查询超时（kPositionQueryTimeout = 5 分钟）没有缩时测试入口，且本票禁止新增
// 生产测试入口或 sleep 真实等待，故不写该超时用例（覆盖边界见文件头）。

// ============================================================================
// 4. 迟到响应（超时收口后再到成功响应：状态/通知/后续请求均不变）
// ============================================================================

TEST_F(TdLoginChainTest, LateAuthSuccessAfterTimeoutIsIgnored) {
    session_->set_auth_timeout_for_test(seconds(0));
    backend().push_step(FakeRequestKind::kAuthenticate,
                        FakeStep::happy().with_delay(milliseconds(1500)));
    begin_login_from_connected();
    timer_queue_.tick();
    ASSERT_EQ(session_->state(), TdState::AuthFailed);
    ASSERT_TRUE(timer_queue_.empty());
    ASSERT_EQ(notifications_.size(), 1u);
    const auto failed_at = session_->state_machine().status().last_error;
    ASSERT_TRUE(failed_at.has_value());

    ASSERT_TRUE(pump_one()) << "the delayed auth success must still be pending";
    EXPECT_EQ(session_->state(), TdState::AuthFailed)
        << "a late success must not resurrect the login chain";
    EXPECT_EQ(notifications_.size(), 1u) << "a late response must not raise another notification";
    ASSERT_TRUE(session_->state_machine().status().last_error.has_value());
    EXPECT_EQ(session_->state_machine().status().last_error->code, failed_at->code);
    EXPECT_EQ(session_->state_machine().status().last_error->error_id, failed_at->error_id);
    EXPECT_TRUE(backend().user_login_requests.empty())
        << "a late auth success must not send a login request";
    EXPECT_TRUE(timer_queue_.empty()) << "no new timer may be armed for a stale response";
    EXPECT_EQ(backend().pending_callback_count(), 0u);
}

TEST_F(TdLoginChainTest, LateLoginSuccessAfterTimeoutIsIgnored) {
    session_->set_login_timeout_for_test(seconds(0));
    backend().push_step(FakeRequestKind::kUserLogin,
                        FakeStep::happy().with_delay(milliseconds(1500)));
    session_->advance_login_chain_for_test(TdState::Authenticated);
    session_->request_login_for_test();
    ASSERT_EQ(session_->state(), TdState::LoggingIn);
    timer_queue_.tick();
    ASSERT_EQ(session_->state(), TdState::LoginFailed);
    ASSERT_TRUE(timer_queue_.empty());
    ASSERT_EQ(notifications_.size(), 1u);
    const auto failed_at = session_->state_machine().status().last_error;
    ASSERT_TRUE(failed_at.has_value());

    ASSERT_TRUE(pump_one()) << "the delayed login success must still be pending";
    EXPECT_EQ(session_->state(), TdState::LoginFailed)
        << "a late success must not resurrect the login chain";
    EXPECT_EQ(notifications_.size(), 1u) << "a late response must not raise another notification";
    ASSERT_TRUE(session_->state_machine().status().last_error.has_value());
    EXPECT_EQ(session_->state_machine().status().last_error->code, failed_at->code);
    EXPECT_EQ(session_->state_machine().status().last_error->error_id, failed_at->error_id);
    EXPECT_TRUE(backend().settlement_confirm_requests.empty())
        << "a late login success must not send the settlement confirm request";
    EXPECT_TRUE(timer_queue_.empty()) << "no new timer may be armed for a stale response";
    EXPECT_EQ(backend().pending_callback_count(), 0u);
}

// ============================================================================
// 5. 无效交易日
// ============================================================================

TEST_F(TdLoginChainTest, InvalidTradingDayStopsAtLoginFailedWithParseError) {
    backend().login_trading_day = "20261399";
    begin_login_from_connected();

    pump_until_state(TdState::LoginFailed);
    EXPECT_EQ(session_->state(), TdState::LoginFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 5);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "login_parse_error");
    EXPECT_EQ(last_error->error_id, 0);
    EXPECT_NE(last_error->message.find("交易日无效"), std::string::npos) << last_error->message;
    EXPECT_NE(last_error->message.find("20261399"), std::string::npos) << last_error->message;
    EXPECT_TRUE(backend().settlement_confirm_requests.empty())
        << "an invalid trading day must not advance to settlement confirm";
    EXPECT_TRUE(backend().instrument_query_requests.empty());
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_ERROR);
    EXPECT_TRUE(notifications_[0].popup);
    EXPECT_NE(notifications_[0].message.find("交易日无效"), std::string::npos)
        << notifications_[0].message;
    EXPECT_TRUE(timer_queue_.empty());
}

// ============================================================================
// 6. 锁号与恢复（#791 / #808：TdLoginLockout 观察失败置位，登录成功迁移清除）
// ============================================================================

TEST_F(TdLoginChainTest, AuthLockout4060SetsLockoutAndFreshSessionRecoveryClears) {
    backend().push_step(FakeRequestKind::kAuthenticate,
                        FakeStep::reject(4060, "CTP:auth ip forbidden"));
    begin_login_from_connected();
    ASSERT_TRUE(pump_one());
    ASSERT_EQ(session_->state(), TdState::AuthFailed);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->error_id, 4060);
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_ERROR);
    EXPECT_TRUE(notifications_[0].popup);
    EXPECT_NE(notifications_[0].message.find("已停止自动重试，需人工检查配置"), std::string::npos)
        << notifications_[0].message;
    EXPECT_EQ(notifications_[0].message.find("下一个登录时刻"), std::string::npos)
        << "a lockout must not promise scheduled auto-recovery: " << notifications_[0].message;

    TdLoginLockout lockout;
    EXPECT_TRUE(lockout.observe_login_failure(session_->state(), last_error->error_id));
    EXPECT_TRUE(lockout.locked());
    EXPECT_FALSE(lockout.observe_login_failure(session_->state(), last_error->error_id))
        << "an already locked flag must not report a new lockout";
    EXPECT_TRUE(lockout.locked());

    // 恢复接缝：reset_session() 重建会话与测试后端（回到默认 happy path），
    // 再经公开测试入口整体摆到 Connected 后走认证 → 完整登录链。
    reset_session();
    ASSERT_EQ(session_->state(), TdState::Idle);
    const std::size_t notifications_before_recovery = notifications_.size();
    session_->advance_login_chain_for_test(TdState::Connected);
    session_->request_authenticate_for_test();
    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_TRUE(lockout.observe_login_established(TdState::AuthFailed, session_->state()));
    EXPECT_FALSE(lockout.locked());
    // 已清除后再次观察不重复报告
    EXPECT_FALSE(lockout.observe_login_established(TdState::AuthFailed, TdState::Ready));

    ASSERT_EQ(backend().authenticate_requests.size(), 1u);
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    ASSERT_EQ(notifications_.size(), notifications_before_recovery + 1u);
    EXPECT_EQ(notifications_.back().level, DZ_NOTIFY_INFO);
    EXPECT_EQ(notifications_.back().message, "账户 acc1 登录成功");

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
}

TEST_F(TdLoginChainTest, LoginLockout75SetsLockoutAndInSessionRecoveryClears) {
    backend().push_step(FakeRequestKind::kUserLogin, FakeStep::reject(75, "CTP:login forbidden"));
    begin_login_from_connected();
    pump_until_state(TdState::LoginFailed);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "login_rejected");
    EXPECT_EQ(last_error->error_id, 75);
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_ERROR);
    EXPECT_TRUE(notifications_[0].popup);
    EXPECT_NE(notifications_[0].message.find("已停止自动重试，需人工检查配置"), std::string::npos)
        << notifications_[0].message;
    EXPECT_EQ(notifications_[0].message.find("下一个登录时刻"), std::string::npos)
        << "a lockout must not promise scheduled auto-recovery: " << notifications_[0].message;

    TdLoginLockout lockout;
    EXPECT_TRUE(lockout.observe_login_failure(session_->state(), last_error->error_id));
    EXPECT_TRUE(lockout.locked());

    // 恢复接缝：同会话先 on_front_disconnected（复位代际/收尾/查询通道），再用公开测试入口
    // advance_login_chain_for_test(Connected) + request_authenticate_for_test() 重新走链；
    // 失败的 login 注入步骤已在首次请求消费，后续回落默认 happy path。
    session_->on_front_disconnected(0);
    ASSERT_EQ(session_->state(), TdState::Disconnected);
    session_->advance_login_chain_for_test(TdState::Connected);
    session_->request_authenticate_for_test();
    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_TRUE(lockout.observe_login_established(TdState::LoginFailed, session_->state()));
    EXPECT_FALSE(lockout.locked());

    ASSERT_EQ(backend().authenticate_requests.size(), 2u);
    ASSERT_EQ(backend().user_login_requests.size(), 2u);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    ASSERT_EQ(notifications_.size(), 2u);
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_ERROR);
    EXPECT_EQ(notifications_[1].level, DZ_NOTIFY_INFO);
    EXPECT_EQ(notifications_[1].message, "账户 acc1 登录成功");

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
}

// ============================================================================
// 7. 断线 / 重连
// ============================================================================

TEST_F(TdLoginChainTest, DisconnectDuringInstrumentQueryThenReconnectReachesReady) {
    session_->set_sync_instruments(true);
    backend().push_step(FakeRequestKind::kQryInstrument, FakeStep::disconnect(2));
    begin_login_from_connected();

    pump_until_state(TdState::Disconnected);
    EXPECT_EQ(session_->state(), TdState::Disconnected);
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    EXPECT_EQ(backend().pending_callback_count(), 0u);
    EXPECT_TRUE(timer_queue_.empty()) << "disconnect must cancel every login-chain timer";
    // 生产 AccountSession::on_front_disconnected 丢弃状态机返回的断开通知（本票不改生产），
    // 公开通知面只看到此前的一条登录成功；断线断言落在外态与在途作废上。
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_INFO);

    // 重连：auth_code_ 为空 → 直接 req_login，再走结算确认 / 查询链（默认 happy path）。
    backend().inject_front_connected();
    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_FALSE(session_->state_machine().status().settlement_unconfirmed);
    EXPECT_TRUE(timer_queue_.empty());

    // 首次链：认证/登录/确认/合约查询（断线于合约响应）；重连链：直接登录 → 确认 → 查询链。
    ASSERT_EQ(backend().authenticate_requests.size(), 1u);
    ASSERT_EQ(backend().user_login_requests.size(), 2u);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 2u);
    ASSERT_EQ(backend().instrument_query_requests.size(), 2u);
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);

    ASSERT_EQ(notifications_.size(), 3u);
    EXPECT_EQ(notifications_[0].message, "账户 acc1 登录成功");
    EXPECT_EQ(notifications_[1].message, "账户 acc1 登录成功");
    EXPECT_EQ(notifications_[2].level, DZ_NOTIFY_INFO);
    EXPECT_NE(notifications_[2].message.find("查询到 1 个合约"), std::string::npos)
        << notifications_[2].message;

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments WHERE instrument_id='IF2506'"),
              1);
}

// ============================================================================
// 8. 显式脚本覆盖（单步 push_step / 整段 set_flow_script）
// ============================================================================

TEST_F(TdLoginChainTest, SingleStepOverrideDelaysOnlyLoginWhileOthersUseDefaultHappyPath) {
    // 仅把登录响应延后到 500ms；其余步骤全部走默认 happy path（1100ms）。
    backend().push_step(FakeRequestKind::kUserLogin,
                        FakeStep::happy().with_delay(milliseconds(500)));
    begin_login_from_connected();

    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_TRUE(timer_queue_.empty());

    ASSERT_EQ(backend().authenticate_requests.size(), 1u);
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    const auto& auth_request = backend().authenticate_requests[0];
    const auto& login_request = backend().user_login_requests[0];
    const auto& confirm_request = backend().settlement_confirm_requests[0];
    const auto& instrument_request = backend().instrument_query_requests[0];
    EXPECT_EQ(login_request.clock_ms - auth_request.clock_ms, 1100)
        << "auth response must keep the default happy delay";
    EXPECT_EQ(confirm_request.clock_ms - login_request.clock_ms, 500)
        << "only the login step was overridden to 500ms";
    EXPECT_EQ(instrument_request.clock_ms - confirm_request.clock_ms, 1100)
        << "steps after the login override must fall back to the default happy delay";
    EXPECT_GE(backend().position_query_requests[0].clock_ms - instrument_request.clock_ms, 1100);
    EXPECT_GE(backend().trading_account_query_requests[0].clock_ms -
                  backend().position_query_requests[0].clock_ms,
              1100);
    EXPECT_GE(backend().settlement_info_query_requests[0].clock_ms -
                  backend().trading_account_query_requests[0].clock_ms,
              1100);

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
}

TEST_F(TdLoginChainTest, FlowScriptDrivesFullHappyPathWithDefaultsForUnlistedSteps) {
    backend().set_flow_script({
        {FakeRequestKind::kAuthenticate, FakeStep::happy().with_delay(milliseconds(200))},
        {FakeRequestKind::kUserLogin, FakeStep::happy().with_delay(milliseconds(300))},
        // kSettlementConfirm 未列：回落默认 happy path（1100ms）
        {FakeRequestKind::kQryInstrument, FakeStep::happy().with_delay(milliseconds(1300))},
        {FakeRequestKind::kQryInvestorPosition, FakeStep::happy().with_delay(milliseconds(1200))},
        // kQryTradingAccount 未列：回落默认 happy path（1100ms）
        {FakeRequestKind::kQrySettlementInfo, FakeStep::happy().with_delay(milliseconds(1400))},
    });
    begin_login_from_connected();

    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_FALSE(session_->state_machine().status().settlement_unconfirmed);
    EXPECT_TRUE(timer_queue_.empty());

    ASSERT_EQ(backend().authenticate_requests.size(), 1u);
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    // 显式脚本按序消费 + 虚拟时钟按脚本延迟推进：未列步骤回落默认 1100ms。
    EXPECT_EQ(backend().authenticate_requests[0].clock_ms, 0);
    EXPECT_EQ(backend().user_login_requests[0].clock_ms, 200);
    EXPECT_EQ(backend().settlement_confirm_requests[0].clock_ms, 500);
    EXPECT_EQ(backend().instrument_query_requests[0].clock_ms, 1600);
    EXPECT_EQ(backend().position_query_requests[0].clock_ms, 2900);
    EXPECT_EQ(backend().trading_account_query_requests[0].clock_ms, 4100);
    EXPECT_EQ(backend().settlement_info_query_requests[0].clock_ms, 5200);
    EXPECT_EQ(harness_->clock().now_ms(), 6600)
        << "virtual clock must land on the last scripted response due time";

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
}

TEST_F(TdLoginChainTest, FlowScriptRejectStepStopsChainInScriptOrder) {
    backend().set_flow_script({
        {FakeRequestKind::kAuthenticate, FakeStep::happy().with_delay(milliseconds(200))},
        {FakeRequestKind::kUserLogin, FakeStep::happy().with_delay(milliseconds(300))},
        {FakeRequestKind::kSettlementConfirm, FakeStep::reject(31, "settlement rejected")},
    });
    begin_login_from_connected();

    pump_until_state(TdState::SettlementConfirmFailed);
    EXPECT_EQ(session_->state(), TdState::SettlementConfirmFailed);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "settlement_rejected");
    EXPECT_EQ(last_error->error_id, 31);
    ASSERT_EQ(backend().authenticate_requests.size(), 1u);
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
    EXPECT_EQ(backend().authenticate_requests[0].clock_ms, 0);
    EXPECT_EQ(backend().user_login_requests[0].clock_ms, 200);
    EXPECT_EQ(backend().settlement_confirm_requests[0].clock_ms, 500);
    EXPECT_TRUE(backend().instrument_query_requests.empty());
    EXPECT_TRUE(backend().position_query_requests.empty());
    EXPECT_TRUE(backend().trading_account_query_requests.empty());
    EXPECT_TRUE(backend().settlement_info_query_requests.empty());
    EXPECT_EQ(backend().pending_callback_count(), 0u);
    ASSERT_EQ(notifications_.size(), 2u);
    EXPECT_EQ(notifications_[0].level, DZ_NOTIFY_INFO);
    EXPECT_EQ(notifications_[1].level, DZ_NOTIFY_ERROR);
    EXPECT_TRUE(notifications_[1].popup);
    EXPECT_NE(notifications_[1].message.find(
                  "结算单确认失败（柜台拒绝，错误码 31：settlement rejected）"),
              std::string::npos)
        << notifications_[1].message;
    EXPECT_TRUE(timer_queue_.empty());
}

}  // namespace
}  // namespace dztrader::ctp
