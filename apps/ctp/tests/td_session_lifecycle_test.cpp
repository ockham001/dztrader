// 会话生命周期协议场景（#910）：由假 CTP 测试后端的默认 happy path / 故障注入 / 显式脚本与
// 测试端泵、虚拟时钟 / 0 秒缩时、`TimerQueue::tick()` 驱动；无 sleep、无真实时间等待、
// 不读会话私有成员、不引入 GMock；全部断言来自公开可观察面（状态机、通知、账户三态、
// 假后端请求记录、SQLite、SHM 帧、`take_cross_day_logout_request()`、`compliance_counters()`、
// `timer_queue_.empty()/next_timeout()`）。
//
// 覆盖范围（#910 AC2 / AC3 / AC4）：
// A. 断线 / 重连：Ready 态断线重连重建完整登录链与快照、断线前在途查询的迟到响应在重连后
//    被丢弃、重复断线与 Idle 断线、`disconnect()` 用户登出（notify_user 两向）、
//    LoginFailed / AuthFailed 失败态断线重连恢复、`open()` 带 auth_code 的重连重新认证。
// B. 日切与跨交易日登出：新交易日重登写新日行并保留历史、`set_trading_day` 活持仓
//    today→yd 迁移与合规清零、Ready 态跨日 `OnRtnOrder` / `OnRtnTrade` 丢弃（一次通知 +
//    登出请求）、LoadingInstruments 阶段跨日回报不缓冲（同日对照会缓冲重放）、
//    Empty / Unparsable / SessionUnknown 三类交易日判死文案与不落库。
// C. 多账户 / 多会话隔离：双会话独立登录与通知 / DB / SHM 归属、失败隔离、共享 TimerQueue
//    下 0 秒认证超时互不干扰、共享 `OrderIdMeta` 下 #810 会话键（重连换 (FrontID,SessionID)
//    后同 OrderRef 不串 + 双会话不同会话坐标同 OrderRef 不串）、独立虚拟时钟与返回码。
// D. 连接超时与查询看门狗：`open()` 后 30s 连接定时器武装与断线取消、30s 超时收口
//    （Idle / Offline / ERROR popup）、资金查询看门狗与结算单查询看门狗在断线时被取消且
//    重连新链不继承旧看门狗、持仓查询 5min 超时窗口与 3s 重试预算耗尽、认证 0 秒超时
//    在断线时取消。
//
// 覆盖边界（诚实声明）：
// 1. 持仓查询的 5 分钟单次超时（`kPositionQueryTimeout`）与 3s 重试定时器
//    （`kPositionQueryRetryInterval`）没有缩时 / 立即触发入口，也没有新增生产测试入口：
//    仅断言其排定窗口（初始 5min、失败后 3s）与取消 / 预算耗尽行为，**不触发** 5min 到期
//    分支与 3s 定时器真正到期重发（用同一 request_id 重复投递错误 is_last 消耗重试预算）。
// 2. 连接超时 30s 定时器按真实 `steady_clock` 排定，无法用虚拟时钟推进；本文件断言
//    `open()` 后 30s 定时器武装 / 断线时取消，到期收口走既有公开 seam
//    `expire_connect_timeout_for_test()`。
// 3. TimerQueue 使用真实 `steady_clock`：本文件只对 0 秒缩时定时器调用 `tick()`；
//    非 0 定时器（30s / 10s / 5min / 3s）只断言排定与取消，不等待。
// 4. 真正的 TdApi 装配 / 事件路由 / 三态推送 / 断开由 #911 的 `td_api_assembly_test` 覆盖
//    （真实 TdSpi → 事件队列 → TdApi）；`TdApi` 自动重登排程（依赖真实墙钟登录时刻表）与
//    跨日登出标志消费后的 `disconnect_account_by_id` 仍未覆盖。本文件经 TestHarness 直调
//    `AccountSession::on_*`，验证跨日回报置位 + 一次性消费 + 会话可观察面。
// 5. 断线重连时生产 `on_front_disconnected` 会清空 `holdings_`，因此「重登新交易日」路径上
//    `set_trading_day` 的持仓 `on_day_switch` 迭代的是空表；新日行数值来自新日基准查询快照。
//    活持仓 today→yd 的 `on_day_switch` 语义由直接调用公开 `set_trading_day` 的用例单独锁定
//    （`LiveTradingDaySwitchMovesHoldingsToYesterdayAndResetsCompliance`），重登路径由
//    `NewTradingDayReloginRebuildsNewDayRowsAndResetsCompliance` 锁定。
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <dztrader/core/core_struct.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/structs.h>

#include "td_scenario_fixture.h"

namespace dztrader::ctp {
namespace {

using std::chrono::milliseconds;
using std::chrono::minutes;
using std::chrono::seconds;

using test::FakeCallback;
using test::FakeCallbackKind;
using test::FakePositionSeed;
using test::FakeRequestKind;
using test::FakeStep;
using test::TdScenarioFixture;
using test::TestHarness;

bool contains(const std::vector<std::string>& values, const std::string& needle) {
    return std::find(values.begin(), values.end(), needle) != values.end();
}

/// 有界拷贝 CTP 固定宽度字符字段（与测试后端 / 既有夹具同一写法，避免溢出与告警）。
template <std::size_t N>
void set_text(char (&dst)[N], std::string_view value) noexcept {
    static_assert(N > 0);
    const std::size_t count = value.size() < (N - 1) ? value.size() : (N - 1);
    std::memcpy(dst, value.data(), count);
    dst[count] = '\0';
}

/// CTP 错误响应结构（ASCII 正文：ErrorMsg 走 GBK 解码，非 ASCII 字面量会让期望值依赖平台字节）。
CThostFtdcRspInfoField rsp_error_info(int error_id, const char* message) {
    CThostFtdcRspInfoField info{};
    info.ErrorID = error_id;
    set_text(info.ErrorMsg, message);
    return info;
}

/// 一条字段齐全的委托回报（最小集见 #910 侦察：TradingDay / OrderRef / OrderSysID /
/// ExchangeID / InstrumentID / FrontID / SessionID / 方向 / 开平 / 价格类型 / 状态 /
/// 价格 / 数量 / 时间）。缺 TradingDay 会被跨日判定拦下，缺会话坐标会被判外部单。
CThostFtdcOrderField make_order_field(std::string_view trading_day,
                                      std::string_view order_ref = "000000000001",
                                      int front_id = 1,
                                      int session_id = 1,
                                      std::string_view order_sys_id = "    900001",
                                      char order_status = THOST_FTDC_OST_NoTradeQueueing) {
    CThostFtdcOrderField order{};
    set_text(order.BrokerID, "9999");
    set_text(order.InvestorID, "acc1");
    set_text(order.InstrumentID, "IF2506");
    set_text(order.ExchangeID, "CFFEX");
    set_text(order.OrderRef, order_ref);
    set_text(order.OrderSysID, order_sys_id);
    set_text(order.TradingDay, trading_day);
    order.FrontID = front_id;
    order.SessionID = session_id;
    order.Direction = THOST_FTDC_D_Buy;
    order.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
    order.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    order.LimitPrice = 3900.0;
    order.VolumeTotalOriginal = 1;
    order.VolumeTraded = 0;
    order.OrderStatus = order_status;
    set_text(order.InsertTime, "09:30:45");
    set_text(order.UpdateTime, "09:30:45");
    return order;
}

/// 一条字段齐全的成交回报（最小集：TradingDay / InstrumentID / ExchangeID / TradeID /
/// OrderRef / OrderSysID / TradeTime / Direction / OffsetFlag / Volume / Price 等）。
CThostFtdcTradeField make_trade_field(std::string_view trading_day,
                                      std::string_view order_ref = "000000000001",
                                      std::string_view trade_id = "T0001",
                                      std::string_view order_sys_id = "    900001",
                                      int volume = 1,
                                      double price = 3900.0) {
    CThostFtdcTradeField trade{};
    set_text(trade.InstrumentID, "IF2506");
    set_text(trade.ExchangeID, "CFFEX");
    set_text(trade.TradeID, trade_id);
    set_text(trade.OrderRef, order_ref);
    set_text(trade.OrderSysID, order_sys_id);
    set_text(trade.TradingDay, trading_day);
    set_text(trade.TradeTime, "10:00:00");
    trade.Direction = THOST_FTDC_D_Buy;
    trade.OffsetFlag = THOST_FTDC_OF_Open;
    trade.Volume = volume;
    trade.Price = price;
    trade.SettlementID = 1;
    trade.BrokerOrderSeq = 1;
    trade.SequenceNo = 1;
    return trade;
}

/// 一条合法的限价开仓多单请求（缺省 = 默认合约 IF2506）。
dztrader::OrderReq make_order_req(
    dztrader::OrderId order_id,
    std::string_view strategy_id = "strat1",
    std::string_view account_id = "acc1",
    std::string_view instrument_id = "IF2506",
    double price = 3900.0,
    dztrader::Volume volume = 1,
    dztrader::Direction direction = dztrader::Direction::Long,
    dztrader::PositionEffect effect = dztrader::PositionEffect::Open) {
    dztrader::OrderReq req{};
    req.order_id = order_id;
    set_text(req.strategy_id, strategy_id);
    set_text(req.account_id, account_id);
    set_text(req.instrument_id, instrument_id);
    req.price = price;
    req.volume = volume;
    req.direction = direction;
    req.price_type = dztrader::PriceType::Limit;
    req.position_effect = effect;
    return req;
}

class TdSessionLifecycleTest : public TdScenarioFixture {
protected:
    using Notification = TdScenarioFixture::Notification;

    /// 主会话从 Connecting 经前置连接（auth_code 为空跳过认证）走默认 happy path 到 Ready。
    void login_main_to_ready() {
        session_->advance_login_chain_for_test(TdState::Connecting);
        ASSERT_EQ(session_->state(), TdState::Connecting);
        backend().inject_front_connected();
        ASSERT_TRUE(pump_to_ready()) << "default happy path must drive the main session to Ready";
        ASSERT_EQ(session_->state(), TdState::Ready);
    }

    /// 额外 harness 走同一条默认 happy path（每 harness 独立后端 / 时钟，泵须用其自身方法）。
    void login_harness_to_ready(TestHarness& harness) {
        harness.session().advance_login_chain_for_test(TdState::Connecting);
        ASSERT_EQ(harness.session().state(), TdState::Connecting);
        harness.backend().inject_front_connected();
        ASSERT_TRUE(harness.pump_until([&harness] { return harness.session().is_ready(); }))
            << "default happy path must drive session " << harness.session().account_id()
            << " to Ready";
        ASSERT_EQ(harness.session().state(), TdState::Ready);
    }

    /// 额外 harness 从 Connected 走认证（0 秒认证超时也可用）。
    void begin_auth_on_harness(TestHarness& harness) {
        harness.session().advance_login_chain_for_test(TdState::Connected);
        ASSERT_EQ(harness.session().state(), TdState::Connected);
        harness.session().request_authenticate_for_test();
        ASSERT_EQ(harness.session().state(), TdState::Authenticating);
    }

    /// 向主会话泵入一条 0 延迟 `OnFrontDisconnected` 并消费。
    void deliver_front_disconnected(int reason) {
        backend().inject_front_disconnected(reason);
        ASSERT_TRUE(pump_one()) << "the injected front-disconnected callback must be delivered";
    }

    /// 向主会话泵入一条 0 延迟 `OnFrontConnected` 并消费（重连路径统一入口）。
    void deliver_front_connected() {
        backend().inject_front_connected();
        ASSERT_TRUE(pump_one()) << "the injected front-connected callback must be delivered";
    }

    // === 失败态断言辅助 ===

    static void expect_notification(const Notification& notification,
                                    dztrader::NotifyLevel level,
                                    bool popup,
                                    std::string_view message_substring) {
        EXPECT_EQ(notification.level, level);
        EXPECT_EQ(notification.popup, popup);
        EXPECT_NE(notification.message.find(message_substring), std::string::npos)
            << notification.message;
    }
};

// ============================================================================
// A. 断线 / 重连
// ============================================================================

TEST_F(TdSessionLifecycleTest, ReadyDisconnectThenReconnectRebuildsLoginChain) {
    login_main_to_ready();
    flush_persist();
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].message, "账户 acc1 登录成功");
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    expect_ready_transfer_serial_wake_armed();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);

    // Ready 态断线：生产丢弃状态机返回的 WARN 通知（不断线通知），只改状态并取消全部定时器。
    deliver_front_disconnected(3);
    EXPECT_EQ(session_->state(), TdState::Disconnected);
    EXPECT_EQ(session_->state_machine().status().progress_current, 1);
    EXPECT_EQ(session_->state_machine().status().progress_desc, "重连中...");
    ASSERT_EQ(notifications_.size(), 1u) << "disconnect must not push a notification";
    EXPECT_TRUE(timer_queue_.empty()) << "disconnect must cancel every scheduled timer";

    // 断线重连：auth_code 为空 → 直接 req_login，再走默认 happy path 到 Ready。
    deliver_front_connected();
    ASSERT_TRUE(pump_to_ready()) << "reconnect must rebuild the login chain to Ready";
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_FALSE(session_->state_machine().status().settlement_unconfirmed);
    expect_ready_transfer_serial_wake_armed();

    // 两条链各发一次登录链请求（认证未经过：auth_code 为空）。
    EXPECT_TRUE(backend().authenticate_requests.empty());
    ASSERT_EQ(backend().user_login_requests.size(), 2u);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 2u);
    ASSERT_EQ(backend().instrument_query_requests.size(), 2u);
    ASSERT_EQ(backend().position_query_requests.size(), 2u);
    ASSERT_EQ(backend().trading_account_query_requests.size(), 2u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 2u);

    ASSERT_EQ(notifications_.size(), 2u);
    EXPECT_EQ(notifications_[0].level, dztrader::NotifyLevel::Info);
    EXPECT_EQ(notifications_[0].message, "账户 acc1 登录成功");
    EXPECT_EQ(notifications_[1].level, dztrader::NotifyLevel::Info);
    EXPECT_EQ(notifications_[1].message, "账户 acc1 登录成功");

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1)
        << "reconnect snapshot must replace the same-day position row in place";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");

    const auto frames = read_frame_instruments();
    EXPECT_TRUE(contains(frames.positions, "IF2506"));
    EXPECT_EQ(frames.funds.size(), 2u) << "one fund frame per completed login chain";
    EXPECT_EQ(frames.funds[0], "acc1");
    EXPECT_EQ(frames.funds[1], "acc1");
}

TEST_F(TdSessionLifecycleTest, LateQueryResponseFromBeforeDisconnectIsDroppedAfterReconnect) {
    // 结算单查询响应延后 20s：重连新链会在它到期前走完并 Ready，旧响应随后交付必须被丢弃
    // （查询代际失效 + 新链 request_id 不匹配）。
    backend().push_step(FakeRequestKind::kQrySettlementInfo,
                        FakeStep::happy().with_delay(milliseconds(20000)));
    session_->advance_login_chain_for_test(TdState::Connecting);
    backend().inject_front_connected();
    ASSERT_TRUE(pump_until([this] {
        return session_->state() == TdState::QueryingSettlement &&
               backend().settlement_info_query_requests.size() == 1;
    }));
    ASSERT_EQ(session_->state(), TdState::QueryingSettlement);
    ASSERT_EQ(notifications_.size(), 1u) << "premise: only the login success INFO so far";
    ASSERT_EQ(backend().pending_callback_count(), 1u);
    const std::int64_t old_query_clock = backend().settlement_info_query_requests[0].clock_ms;
    const std::optional<std::int64_t> old_due = backend().next_callback_due_ms();
    ASSERT_TRUE(old_due.has_value());
    EXPECT_EQ(*old_due, old_query_clock + 20000);

    // 断线时旧结算单查询仍在途；重连走全新登录链。
    deliver_front_disconnected(3);
    EXPECT_EQ(session_->state(), TdState::Disconnected);
    EXPECT_EQ(notifications_.size(), 1u);
    EXPECT_TRUE(timer_queue_.empty());

    deliver_front_connected();
    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    ASSERT_EQ(notifications_.size(), 2u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 2u);
    ASSERT_EQ(backend().pending_callback_count(), 1u)
        << "the old delayed settlement response must still be pending after the new chain is Ready";
    ASSERT_LT(harness_->clock().now_ms(), *old_due)
        << "premise: the new chain must reach Ready before the stale response is due";

    flush_persist();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements WHERE account_id='acc1'"), 1);
    const std::size_t notifications_at_ready = notifications_.size();
    const std::int64_t clock_at_ready = harness_->clock().now_ms();

    // 交付旧迟到响应：代际已失效，状态 / 通知 / 落库均不得变化。
    ASSERT_TRUE(pump_one()) << "the stale settlement response must still be delivered";
    EXPECT_GE(harness_->clock().now_ms(), *old_due);
    EXPECT_GT(harness_->clock().now_ms(), clock_at_ready);
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(notifications_.size(), notifications_at_ready);
    EXPECT_FALSE(session_->take_cross_day_logout_request());
    expect_ready_transfer_serial_wake_armed();
    EXPECT_EQ(backend().pending_callback_count(), 0u);

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements WHERE account_id='acc1'"), 1)
        << "a stale settlement response must not archive a second statement";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
}

TEST_F(TdSessionLifecycleTest, RepeatedDisconnectIgnoredAndIdleDisconnectIsNoop) {
    login_main_to_ready();
    ASSERT_EQ(notifications_.size(), 1u);
    expect_ready_transfer_serial_wake_armed();

    deliver_front_disconnected(3);
    ASSERT_EQ(session_->state(), TdState::Disconnected);
    ASSERT_EQ(notifications_.size(), 1u);
    ASSERT_TRUE(timer_queue_.empty());

    // 重复断线：状态机忽略重复回调，无通知、无状态变化。
    deliver_front_disconnected(3);
    EXPECT_EQ(session_->state(), TdState::Disconnected);
    EXPECT_EQ(session_->state_machine().status().progress_desc, "重连中...");
    EXPECT_EQ(notifications_.size(), 1u);
    EXPECT_TRUE(timer_queue_.empty());

    // 从 Idle（未连接）注入断线：状态机忽略，仍 Idle、无通知。
    reset_session();
    ASSERT_EQ(session_->state(), TdState::Idle);
    const std::size_t notifications_before_idle = notifications_.size();
    deliver_front_disconnected(3);
    EXPECT_EQ(session_->state(), TdState::Idle);
    EXPECT_EQ(session_->state_machine().status().progress_current, 0);
    EXPECT_EQ(notifications_.size(), notifications_before_idle);
    EXPECT_FALSE(session_->take_cross_day_logout_request());
    EXPECT_TRUE(timer_queue_.empty());
}

TEST_F(TdSessionLifecycleTest, DisconnectNotifiesLogoutAndReleasesApi) {
    login_main_to_ready();
    ASSERT_EQ(notifications_.size(), 1u);
    expect_ready_transfer_serial_wake_armed();
    ASSERT_FALSE(backend().released);

    session_->disconnect();  // notify_user 默认 true：用户主动登出
    EXPECT_EQ(session_->state(), TdState::Idle);
    EXPECT_EQ(session_->state_machine().status().progress_current, 0);
    EXPECT_TRUE(session_->state_machine().status().date.empty());
    EXPECT_TRUE(session_->state_machine().status().login_time.empty());
    EXPECT_TRUE(backend().released) << "disconnect must RegisterSpi(nullptr) + Release the API";
    EXPECT_TRUE(timer_queue_.empty());
    EXPECT_FALSE(session_->take_cross_day_logout_request());
    EXPECT_EQ(backend().user_login_requests.size(), 1u) << "disconnect must not send a request";

    ASSERT_EQ(notifications_.size(), 2u);
    EXPECT_EQ(notifications_[1].level, dztrader::NotifyLevel::Info);
    EXPECT_FALSE(notifications_[1].popup);
    EXPECT_EQ(notifications_[1].message, "账户 acc1 已登出");

    // disconnect 幂等：API 已释放，再次调用不重复通知。
    session_->disconnect();
    EXPECT_EQ(notifications_.size(), 2u);
    EXPECT_EQ(session_->state(), TdState::Idle);
}

TEST_F(TdSessionLifecycleTest, DisconnectWithoutNotifyIsSilent) {
    login_main_to_ready();
    ASSERT_EQ(notifications_.size(), 1u);
    ASSERT_FALSE(backend().released);

    session_->disconnect(/*notify_user=*/false);
    EXPECT_EQ(session_->state(), TdState::Idle);
    EXPECT_TRUE(backend().released);
    EXPECT_TRUE(timer_queue_.empty());
    EXPECT_EQ(notifications_.size(), 1u) << "notify_user=false must not push a logout notice";
}

TEST_F(TdSessionLifecycleTest, LoginFailedDisconnectThenReconnectReachesReady) {
    backend().push_step(FakeRequestKind::kUserLogin, FakeStep::reject(3, "CTP:wrong password"));
    session_->advance_login_chain_for_test(TdState::Connecting);
    backend().inject_front_connected();
    pump_until_state(TdState::LoginFailed);
    EXPECT_EQ(session_->state(), TdState::LoginFailed);
    const auto& failed_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(failed_error.has_value());
    EXPECT_EQ(failed_error->code, "login_rejected");
    EXPECT_EQ(failed_error->error_id, 3);
    ASSERT_EQ(notifications_.size(), 1u);
    expect_notification(notifications_[0], dztrader::NotifyLevel::Error, true,
                        "交易登录失败（CTP:wrong password）");
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    EXPECT_TRUE(backend().settlement_confirm_requests.empty());
    EXPECT_TRUE(timer_queue_.empty());

    // 失败态断线：不推通知、保留 last_error，进入 Disconnected。
    deliver_front_disconnected(3);
    EXPECT_EQ(session_->state(), TdState::Disconnected);
    EXPECT_EQ(notifications_.size(), 1u);
    EXPECT_TRUE(timer_queue_.empty());

    // 重连从 Connected 直接 req_login（auth_code 为空），失败步骤已消费 → 第二次登录走默认 happy。
    deliver_front_connected();
    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value())
        << "reaching Ready must clear the previous login failure";
    expect_ready_transfer_serial_wake_armed();
    ASSERT_EQ(backend().authenticate_requests.size(), 0u);
    ASSERT_EQ(backend().user_login_requests.size(), 2u);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    ASSERT_EQ(notifications_.size(), 2u);
    expect_notification(notifications_[1], dztrader::NotifyLevel::Info, false,
                        "账户 acc1 登录成功");

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
}

TEST_F(TdSessionLifecycleTest, AuthFailedDisconnectThenReconnectReachesReady) {
    backend().push_step(FakeRequestKind::kAuthenticate, FakeStep::reject(3, "CTP:auth rejected"));
    begin_login_from_connected();
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(session_->state(), TdState::AuthFailed);
    const auto& failed_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(failed_error.has_value());
    EXPECT_EQ(failed_error->code, "auth_rejected");
    EXPECT_EQ(failed_error->error_id, 3);
    ASSERT_EQ(notifications_.size(), 1u);
    expect_notification(notifications_[0], dztrader::NotifyLevel::Error, true,
                        "认证失败（CTP:auth rejected）");
    EXPECT_TRUE(backend().user_login_requests.empty());
    EXPECT_TRUE(timer_queue_.empty());

    deliver_front_disconnected(3);
    EXPECT_EQ(session_->state(), TdState::Disconnected);
    EXPECT_EQ(notifications_.size(), 1u);
    EXPECT_TRUE(timer_queue_.empty());

    // 重连：auth_code 为空 → on_front_connected 直接 req_login（不再认证），走到 Ready。
    deliver_front_connected();
    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    expect_ready_transfer_serial_wake_armed();
    ASSERT_EQ(backend().authenticate_requests.size(), 1u);
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    ASSERT_EQ(notifications_.size(), 2u);
    expect_notification(notifications_[1], dztrader::NotifyLevel::Info, false,
                        "账户 acc1 登录成功");

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
}

TEST_F(TdSessionLifecycleTest, OpenWithAuthCodeReauthenticatesOnReconnect) {
    // 构造工厂已在构造期创建假 API；open() 要求 api_ 为空，先 disconnect(false) 释放。
    session_->disconnect(/*notify_user=*/false);
    ASSERT_EQ(session_->state(), TdState::Idle);
    ASSERT_TRUE(timer_queue_.empty());
    ASSERT_FALSE(backend().init_called);

    session_->open(".", {"tcp://1.2.3.4"}, "9999", "secret", "authcode1", "appid1");
    EXPECT_EQ(session_->state(), TdState::Connecting);
    EXPECT_TRUE(backend().init_called);
    EXPECT_TRUE(contains(backend().registered_fronts, "tcp://1.2.3.4"));
    ASSERT_FALSE(timer_queue_.empty()) << "open() must arm the 30s connect timeout timer";
    EXPECT_LE(timer_queue_.next_timeout(), seconds(30));

    // 前置连接：auth_code 非空 → 先 ReqAuthenticate（再次武装 10s 认证超时），再登录到 Ready。
    deliver_front_connected();
    EXPECT_EQ(session_->state(), TdState::Authenticating);
    ASSERT_EQ(backend().authenticate_requests.size(), 1u);
    EXPECT_EQ(std::string(backend().authenticate_requests[0].field.AuthCode), "authcode1");
    EXPECT_EQ(std::string(backend().authenticate_requests[0].field.AppID), "appid1");
    EXPECT_EQ(std::string(backend().authenticate_requests[0].field.BrokerID), "9999");
    EXPECT_EQ(std::string(backend().authenticate_requests[0].field.UserID), "acc1");
    ASSERT_FALSE(timer_queue_.empty());
    EXPECT_LE(timer_queue_.next_timeout(), seconds(10));

    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    expect_ready_transfer_serial_wake_armed();
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    EXPECT_EQ(std::string(backend().user_login_requests[0].field.Password), "secret");
    EXPECT_EQ(std::string(backend().user_login_requests[0].field.BrokerID), "9999");
    EXPECT_EQ(std::string(backend().user_login_requests[0].field.UserID), "acc1");
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].message, "账户 acc1 登录成功");

    // 断线重连：auth_code_ 保留 → 再次认证 → 再登录到 Ready。
    deliver_front_disconnected(3);
    EXPECT_EQ(session_->state(), TdState::Disconnected);
    EXPECT_EQ(notifications_.size(), 1u);
    EXPECT_TRUE(timer_queue_.empty());

    deliver_front_connected();
    EXPECT_EQ(session_->state(), TdState::Authenticating);
    ASSERT_EQ(backend().authenticate_requests.size(), 2u);
    EXPECT_EQ(std::string(backend().authenticate_requests[1].field.AuthCode), "authcode1");
    EXPECT_EQ(std::string(backend().authenticate_requests[1].field.AppID), "appid1");
    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    expect_ready_transfer_serial_wake_armed();
    ASSERT_EQ(backend().user_login_requests.size(), 2u);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 2u);
    ASSERT_EQ(backend().instrument_query_requests.size(), 2u);
    ASSERT_EQ(backend().position_query_requests.size(), 2u);
    ASSERT_EQ(backend().trading_account_query_requests.size(), 2u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 2u);
    ASSERT_EQ(notifications_.size(), 2u);
    expect_notification(notifications_[1], dztrader::NotifyLevel::Info, false,
                        "账户 acc1 登录成功");

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
}

// ============================================================================
// B. 日切与跨交易日登出
// ============================================================================

TEST_F(TdSessionLifecycleTest, NewTradingDayReloginRebuildsNewDayRowsAndResetsCompliance) {
    login_main_to_ready();
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    ASSERT_EQ(scalar_int("SELECT today_volume FROM positions WHERE date='20261009'"), 1);
    ASSERT_EQ(scalar_int("SELECT yd_volume FROM positions WHERE date='20261009'"), 1);
    ASSERT_EQ(session_->compliance_counters().order_count, 0);

    // 日切前下一笔报单，合规计数 = 1。
    session_->place_order(make_order_req(/*order_id=*/501));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    ASSERT_EQ(session_->compliance_counters().order_count, 1);

    // 同日重登对照：set_trading_day 同值不清零合规计数。
    deliver_front_disconnected(3);
    deliver_front_connected();
    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(session_->compliance_counters().order_count, 1)
        << "relogin on the same trading day must not reset compliance counters";
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT today_volume FROM positions WHERE date='20261009'"), 1);

    // 新交易日重登：登录响应驱动 set_trading_day(20261012)；新日基准持仓快照为全昨仓。
    // 生产 on_front_disconnected 会清空 holdings_，故 on_day_switch 在重登路径上迭代空表；
    // 活持仓 today→yd 迁移由下一条 LiveTradingDaySwitch 用例单独锁定。
    backend().login_trading_day = "20261012";
    FakePositionSeed new_day_position;
    new_day_position.position = 2;
    new_day_position.today_position = 0;
    new_day_position.yd_position = 2;
    new_day_position.position_cost = 2.0 * 300.0 * 3900.0;
    backend().positions = {new_day_position};

    deliver_front_disconnected(3);
    deliver_front_connected();
    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    const int32_t next_day = day(2026, 10, 12);
    EXPECT_EQ(session_->trading_day_for_test(), next_day);
    EXPECT_EQ(session_->state_machine().status().date, "20261012");
    EXPECT_EQ(session_->state_machine().status().login_time, "09:00:00");
    EXPECT_EQ(session_->compliance_counters().order_count, 0)
        << "a trading-day rollover through re-login must reset compliance counters";
    expect_ready_transfer_serial_wake_armed();

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1)
        << "the previous trading-day rows must be preserved";
    EXPECT_EQ(scalar_int("SELECT today_volume FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT yd_volume FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261012'"), 1);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE date='20261012'"), 2);
    EXPECT_EQ(scalar_int("SELECT today_volume FROM positions WHERE date='20261012'"), 0);
    EXPECT_EQ(scalar_int("SELECT yd_volume FROM positions WHERE date='20261012'"), 2);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261012'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements WHERE account_id='acc1' "
                         "AND date='20261009'"),
              1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements WHERE account_id='acc1' "
                         "AND date='20261012'"),
              1);

    // SHM 帧：新日 POSITION_INFO（新日基准）与新日 TRADING_ACCOUNT 均写出。
    bool saw_new_day_position = false;
    bool saw_new_day_funds = false;
    const auto frames = dztrader::test::read_frames(*reader_);
    for (const auto& raw : frames) {
        const shm::FrameView view{raw.get()};
        if (view.type() == dztrader::FRAME_POSITION_INFO) {
            const dztrader::PositionInfo& pos = view.payload<dztrader::PositionInfo>();
            if (pos.date == dztrader::Date{next_day} &&
                std::string(pos.instrument_id) == "IF2506" &&
                pos.direction == dztrader::Direction::Long) {
                saw_new_day_position = true;
                EXPECT_EQ(pos.volume, 2);
                EXPECT_EQ(pos.today_volume, 0);
                EXPECT_EQ(pos.yd_volume, 2);
            }
        } else if (view.type() == dztrader::FRAME_TRADING_ACCOUNT) {
            const dztrader::TradingAccount& account = view.payload<dztrader::TradingAccount>();
            if (account.date == dztrader::Date{next_day} &&
                std::string(account.account_id) == "acc1") {
                saw_new_day_funds = true;
            }
        }
    }
    EXPECT_TRUE(saw_new_day_position) << "a new-day POSITION_INFO frame must be pushed";
    EXPECT_TRUE(saw_new_day_funds) << "a new-day TRADING_ACCOUNT frame must be pushed";
}

TEST_F(TdSessionLifecycleTest, LiveTradingDaySwitchMovesHoldingsToYesterdayAndResetsCompliance) {
    login_main_to_ready();
    flush_persist();
    session_->place_order(make_order_req(/*order_id=*/502));
    ASSERT_EQ(session_->compliance_counters().order_count, 1);
    ASSERT_EQ(scalar_int("SELECT today_volume FROM positions WHERE date='20261009'"), 1);
    ASSERT_EQ(scalar_int("SELECT yd_volume FROM positions WHERE date='20261009'"), 1);

    // 活持仓日切（公开 set_trading_day，生产由 TdApi 在登录/日切点调用）：
    // today→yd、清冻结/活动委托、推新日 POSITION_INFO、落新日行、合规计数清零。
    const int32_t next_day = day(2026, 10, 12);
    session_->set_trading_day(next_day);
    EXPECT_EQ(session_->trading_day_for_test(), next_day);
    EXPECT_EQ(session_->compliance_counters().order_count, 0)
        << "trading-day rollover is the sole compliance reset point";

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1)
        << "the old trading-day row must stay untouched";
    EXPECT_EQ(scalar_int("SELECT today_volume FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT yd_volume FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261012'"), 1);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE date='20261012'"), 2);
    EXPECT_EQ(scalar_int("SELECT today_volume FROM positions WHERE date='20261012'"), 0);
    EXPECT_EQ(scalar_int("SELECT yd_volume FROM positions WHERE date='20261012'"), 2);

    bool saw_new_day_position = false;
    const auto frames = dztrader::test::read_frames(*reader_);
    for (const auto& raw : frames) {
        const shm::FrameView view{raw.get()};
        if (view.type() != dztrader::FRAME_POSITION_INFO) continue;
        const dztrader::PositionInfo& pos = view.payload<dztrader::PositionInfo>();
        if (pos.date == dztrader::Date{next_day} && std::string(pos.instrument_id) == "IF2506" &&
            pos.direction == dztrader::Direction::Long) {
            saw_new_day_position = true;
            EXPECT_EQ(pos.volume, 2);
            EXPECT_EQ(pos.today_volume, 0);
            EXPECT_EQ(pos.yd_volume, 2);
        }
    }
    EXPECT_TRUE(saw_new_day_position) << "on_day_switch must push a new-day POSITION_INFO frame";
}

TEST_F(TdSessionLifecycleTest, ReadyCrossDayRtnOrderIsDiscardedAndRequestsLogoutOnce) {
    login_main_to_ready();
    ASSERT_EQ(notifications_.size(), 1u);

    backend().inject_rtn_order(make_order_field("20261012", "000000000001", /*front_id=*/1,
                                                /*session_id=*/1, "    900001"));
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(session_->state(), TdState::Ready);
    ASSERT_EQ(notifications_.size(), 2u);
    expect_notification(notifications_.back(), dztrader::NotifyLevel::Error, true,
                        "回报交易日与会话交易日不一致");
    EXPECT_EQ(notifications_.back().message,
              "回报交易日与会话交易日不一致（会话 20261009 / 回报 20261012），已主动登出，"
              "账户将保持离线到下次自动登录");

    // 未取走前的第二条跨日回报：单次通知语义。
    backend().inject_rtn_order(make_order_field("20261012", "000000000002", 1, 1, "    900003"));
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(notifications_.size(), 2u)
        << "cross-day logout notification must be single-shot within the session";
    EXPECT_TRUE(session_->take_cross_day_logout_request());
    EXPECT_FALSE(session_->take_cross_day_logout_request());
    EXPECT_EQ(session_->state(), TdState::Ready)
        << "the account session itself does not disconnect; TdApi dispatch does (#911)";

    flush_order_reports();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE account_id='acc1'"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades WHERE account_id='acc1'"), 0);
    const auto frames = read_frame_instruments();
    EXPECT_TRUE(frames.orders.empty()) << "a cross-day order report must not push ORDER_REPORT";
    EXPECT_TRUE(frames.trades.empty());
    EXPECT_TRUE(contains(frames.positions, "IF2506"));
}

TEST_F(TdSessionLifecycleTest, ReadyCrossDayRtnTradeIsDiscardedAndRequestsLogout) {
    login_main_to_ready();
    ASSERT_EQ(notifications_.size(), 1u);

    backend().inject_rtn_trade(
        make_trade_field("20261012", "000000000001", "T-CROSS", "    900011"));
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(session_->state(), TdState::Ready);
    ASSERT_EQ(notifications_.size(), 2u);
    expect_notification(notifications_.back(), dztrader::NotifyLevel::Error, true,
                        "回报交易日与会话交易日不一致");
    EXPECT_EQ(notifications_.back().message,
              "回报交易日与会话交易日不一致（会话 20261009 / 回报 20261012），已主动登出，"
              "账户将保持离线到下次自动登录");
    EXPECT_TRUE(session_->take_cross_day_logout_request());
    EXPECT_FALSE(session_->take_cross_day_logout_request());

    flush_order_reports();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades WHERE account_id='acc1'"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE account_id='acc1'"), 0);
    const auto frames = read_frame_instruments();
    EXPECT_TRUE(frames.trades.empty()) << "a cross-day trade report must not push TRADE_REPORT";
    EXPECT_TRUE(frames.orders.empty());
}

TEST_F(TdSessionLifecycleTest, CrossDayReportInLoadingInstrumentsIsRejectedAndNotBuffered) {
    // 合约查询响应延后 20s，使会话稳定停在 LoadingInstruments（replaying_ == false）。
    backend().push_step(FakeRequestKind::kQryInstrument,
                        FakeStep::happy().with_delay(milliseconds(20000)));
    session_->advance_login_chain_for_test(TdState::Connecting);
    backend().inject_front_connected();
    ASSERT_TRUE(pump_until([this] {
        return session_->state() == TdState::LoadingInstruments &&
               backend().instrument_query_requests.size() == 1;
    }));
    ASSERT_EQ(notifications_.size(), 1u) << "premise: only the login success INFO so far";
    ASSERT_EQ(backend().position_query_requests.size(), 0u);

    // LoadingInstruments 期间的两条跨日回报：必须在缓冲分支之前被判死。
    backend().inject_rtn_trade(make_trade_field("20261012", "000000000001", "T-CROSS"));
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
    ASSERT_EQ(notifications_.size(), 2u);
    expect_notification(notifications_.back(), dztrader::NotifyLevel::Error, true,
                        "回报交易日与会话交易日不一致");
    backend().inject_rtn_order(make_order_field("20261012", "000000000002", 1, 1, "    900022"));
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
    EXPECT_EQ(notifications_.size(), 2u)
        << "repeated cross-day reports must not notify again before the request is taken";
    EXPECT_TRUE(session_->take_cross_day_logout_request());
    EXPECT_FALSE(session_->take_cross_day_logout_request());

    // 重建登录链到 Ready；旧延迟上限不缓冲该回报，重放阶段也不得出现它。
    deliver_front_disconnected(3);
    ASSERT_EQ(session_->state(), TdState::Disconnected);
    deliver_front_connected();
    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    ASSERT_EQ(backend().pending_callback_count(), 1u)
        << "the stale delayed instrument response must still be pending";
    const std::size_t notifications_at_ready = notifications_.size();
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(notifications_.size(), notifications_at_ready);

    flush_order_reports();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE account_id='acc1'"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades WHERE account_id='acc1'"), 0);
    const auto frames = read_frame_instruments();
    EXPECT_TRUE(frames.orders.empty());
    EXPECT_TRUE(frames.trades.empty());
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
}

TEST_F(TdSessionLifecycleTest, SameDayReportInLoadingInstrumentsIsBufferedAndReplayed) {
    session_->advance_login_chain_for_test(TdState::Connecting);
    backend().inject_front_connected();
    ASSERT_TRUE(pump_until([this] {
        return session_->state() == TdState::LoadingInstruments &&
               backend().instrument_query_requests.size() == 1;
    }));
    ASSERT_EQ(backend().pending_callback_count(), 1u)
        << "premise: the default happy instrument response is still pending";

    // 同日成交在 LoadingInstruments 缓冲；对照证明缓冲分支确实生效（非恒真断言）。
    backend().inject_rtn_trade(make_trade_field(kTradingDayText, "000000000001", "T0001"));
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments)
        << "a same-day report must be buffered while LoadingInstruments";
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_TRUE(backend().position_query_requests.empty())
        << "a buffered report must not be processed before login finalization";

    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    flush_order_reports();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades WHERE account_id='acc1' AND date='20261009'"),
              1);
    EXPECT_EQ(scalar_text("SELECT trade_id FROM trades WHERE account_id='acc1'"), "T0001");
    const auto frames = read_frame_instruments();
    EXPECT_TRUE(contains(frames.trades, "IF2506"))
        << "the buffered same-day trade must be replayed as TRADE_REPORT";
}

TEST_F(TdSessionLifecycleTest, EmptyReportTradingDayOnOrderIsRejectedWithEmptyReason) {
    login_main_to_ready();
    ASSERT_EQ(notifications_.size(), 1u);

    backend().inject_rtn_order(
        make_order_field(/*trading_day=*/"", "000000000001", 1, 1, "    900031"));
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(session_->state(), TdState::Ready);
    ASSERT_EQ(notifications_.size(), 2u);
    expect_notification(notifications_.back(), dztrader::NotifyLevel::Error, true,
                        "回报未携带交易日");
    EXPECT_EQ(
        notifications_.back().message,
        "回报未携带交易日，无法确认属于当前会话交易日，已主动登出，账户将保持离线到下次自动登录");
    EXPECT_TRUE(session_->take_cross_day_logout_request());
    EXPECT_FALSE(session_->take_cross_day_logout_request());

    flush_order_reports();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE account_id='acc1'"), 0);
    const auto frames = read_frame_instruments();
    EXPECT_TRUE(frames.orders.empty());
}

TEST_F(TdSessionLifecycleTest, UnparsableReportTradingDayOnTradeIsRejectedWithReason) {
    login_main_to_ready();
    ASSERT_EQ(notifications_.size(), 1u);

    backend().inject_rtn_trade(make_trade_field("2026100X", "000000000001", "T-BAD", "    900032"));
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(session_->state(), TdState::Ready);
    ASSERT_EQ(notifications_.size(), 2u);
    expect_notification(notifications_.back(), dztrader::NotifyLevel::Error, true,
                        "回报交易日无法解析");
    EXPECT_EQ(
        notifications_.back().message,
        "回报交易日无法解析（原始值 \"2026100X\"），已主动登出，账户将保持离线到下次自动登录");
    EXPECT_TRUE(session_->take_cross_day_logout_request());
    EXPECT_FALSE(session_->take_cross_day_logout_request());

    flush_order_reports();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades WHERE account_id='acc1'"), 0);
    const auto frames = read_frame_instruments();
    EXPECT_TRUE(frames.trades.empty());
}

TEST_F(TdSessionLifecycleTest, SessionUnknownReportTradingDayOnBareSessionIsRejectedWithReason) {
    // 未调用 set_trading_day 的额外会话：trading_day_ 为 0（不可用）→ SessionUnknown。
    std::vector<Notification> notes2;
    std::vector<dztrader::AccountState> states2;
    auto second = make_harness("acc2", &notes2, &states2);
    ASSERT_EQ(second->session().trading_day_for_test(), 0);
    ASSERT_EQ(second->session().state(), TdState::Idle);

    second->backend().inject_rtn_order(
        make_order_field("20261009", "000000000001", 1, 1, "    900033"));
    ASSERT_TRUE(second->pump_one());
    EXPECT_EQ(second->session().state(), TdState::Idle);
    ASSERT_EQ(notes2.size(), 1u);
    EXPECT_EQ(notes2[0].level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notes2[0].popup);
    EXPECT_EQ(notes2[0].message,
              "会话交易日未建立时收到回报，已主动登出，账户将保持离线到下次自动登录");
    EXPECT_TRUE(second->session().take_cross_day_logout_request());
    EXPECT_FALSE(second->session().take_cross_day_logout_request());
    EXPECT_TRUE(states2.empty());

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE account_id='acc2'"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades WHERE account_id='acc2'"), 0);
}

// ============================================================================
// C. 多账户 / 多会话隔离
// ============================================================================

TEST_F(TdSessionLifecycleTest, TwoSessionsLoginIndependentlyAndIsolateStorage) {
    std::vector<Notification> notes2;
    std::vector<dztrader::AccountState> states2;
    auto second = make_harness("acc2", &notes2, &states2);

    login_main_to_ready();
    login_harness_to_ready(*second);

    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(second->session().state(), TdState::Ready);
    // 两个会话共享同一 TimerQueue，各自 Ready 翻转各排定一条转账流水首查 lane 唤醒：
    // pending_count()==2 证明只余这两条唤醒（全部登录链看门狗已撤掉）。
    ASSERT_FALSE(timer_queue_.empty());
    EXPECT_EQ(timer_queue_.pending_count(), 2u)
        << "one transfer serial lane wake per Ready session, no leftover login watchdogs";
    EXPECT_LE(timer_queue_.next_timeout(), milliseconds(1100));

    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].message, "账户 acc1 登录成功");
    ASSERT_EQ(notes2.size(), 1u);
    EXPECT_EQ(notes2[0].message, "账户 acc2 登录成功");
    EXPECT_TRUE(states2.empty());

    // 每个后端只记录自己账户的请求；登录 / 确认请求的账户字段归属正确。
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    ASSERT_EQ(second->backend().user_login_requests.size(), 1u);
    EXPECT_EQ(std::string(backend().user_login_requests[0].field.UserID), "acc1");
    EXPECT_EQ(std::string(second->backend().user_login_requests[0].field.UserID), "acc2");
    EXPECT_TRUE(backend().authenticate_requests.empty());
    EXPECT_TRUE(second->backend().authenticate_requests.empty());
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
    ASSERT_EQ(second->backend().settlement_confirm_requests.size(), 1u);
    EXPECT_EQ(std::string(backend().settlement_confirm_requests[0].field.InvestorID), "acc1");
    EXPECT_EQ(std::string(second->backend().settlement_confirm_requests[0].field.InvestorID),
              "acc2");
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    ASSERT_EQ(second->backend().instrument_query_requests.size(), 1u);
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    ASSERT_EQ(second->backend().position_query_requests.size(), 1u);
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(second->backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    ASSERT_EQ(second->backend().settlement_info_query_requests.size(), 1u);

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc1' "
                         "AND date='20261009'"),
              1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc2' "
                         "AND date='20261009'"),
              1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE account_id='acc1' "
                         "AND date='20261009'"),
              1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE account_id='acc2' "
                         "AND date='20261009'"),
              1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements WHERE account_id='acc2'"), 1);

    const auto frames = read_frame_instruments();
    EXPECT_EQ(frames.funds.size(), 2u);
    EXPECT_TRUE(contains(frames.funds, "acc1"));
    EXPECT_TRUE(contains(frames.funds, "acc2"));
    EXPECT_EQ(frames.positions.size(), 2u);
}

TEST_F(TdSessionLifecycleTest, FailedSessionDoesNotAffectReadySession) {
    login_main_to_ready();
    ASSERT_EQ(notifications_.size(), 1u);
    ASSERT_EQ(session_->state(), TdState::Ready);

    std::vector<Notification> notes2;
    auto second = make_harness("acc2", &notes2);
    second->backend().push_step(FakeRequestKind::kAuthenticate,
                                FakeStep::reject(3, "CTP:auth rejected"));
    begin_auth_on_harness(*second);
    ASSERT_TRUE(second->pump_one());

    // acc2 停在 AuthFailed，只有认证请求，后续登录链请求一条不发。
    EXPECT_EQ(second->session().state(), TdState::AuthFailed);
    const auto& second_error = second->session().state_machine().status().last_error;
    ASSERT_TRUE(second_error.has_value());
    EXPECT_EQ(second_error->code, "auth_rejected");
    EXPECT_EQ(second_error->error_id, 3);
    ASSERT_EQ(second->backend().authenticate_requests.size(), 1u);
    EXPECT_TRUE(second->backend().user_login_requests.empty());
    EXPECT_TRUE(second->backend().settlement_confirm_requests.empty());
    EXPECT_TRUE(second->backend().instrument_query_requests.empty());
    EXPECT_TRUE(second->backend().position_query_requests.empty());
    EXPECT_TRUE(second->backend().trading_account_query_requests.empty());
    EXPECT_TRUE(second->backend().settlement_info_query_requests.empty());
    ASSERT_EQ(notes2.size(), 1u);
    EXPECT_EQ(notes2[0].level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notes2[0].popup);
    EXPECT_NE(notes2[0].message.find("认证失败（CTP:auth rejected）"), std::string::npos);

    // acc1 状态 / 后台请求 / 通知 / 落库均不受影响。
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_TRUE(session_->is_ready());
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].message, "账户 acc1 登录成功");
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    EXPECT_TRUE(backend().authenticate_requests.empty());
    expect_ready_transfer_serial_wake_armed();

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc1'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc2'"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE account_id='acc2'"), 0);
}

TEST_F(TdSessionLifecycleTest, SharedTimerQueueAuthTimeoutIsolation) {
    std::vector<Notification> notes2;
    auto second = make_harness("acc2", &notes2);
    session_->set_auth_timeout_for_test(seconds(0));
    second->session().set_auth_timeout_for_test(seconds(0));
    // acc2 认证无响应（保持 0 秒定时器）；acc1 走默认 happy 响应。
    second->backend().push_step(FakeRequestKind::kAuthenticate, FakeStep::timeout());

    session_->advance_login_chain_for_test(TdState::Connected);
    second->session().advance_login_chain_for_test(TdState::Connected);
    session_->request_authenticate_for_test();
    second->session().request_authenticate_for_test();
    ASSERT_EQ(session_->state(), TdState::Authenticating);
    ASSERT_EQ(second->session().state(), TdState::Authenticating);
    ASSERT_FALSE(timer_queue_.empty());
    EXPECT_EQ(timer_queue_.next_timeout(), std::chrono::steady_clock::duration::zero());
    ASSERT_EQ(backend().pending_callback_count(), 1u) << "acc1 default happy auth response";
    ASSERT_EQ(second->backend().pending_callback_count(), 0u)
        << "acc2 timeout step has no response";

    // acc1 先收到认证成功：只取消 acc1 自己的 0 秒认证超时，acc2 的定时器仍在。
    ASSERT_TRUE(harness_->pump_one());
    EXPECT_EQ(session_->state(), TdState::LoggingIn);
    ASSERT_EQ(backend().authenticate_requests.size(), 1u);
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    EXPECT_EQ(notifications_.size(), 0u);
    ASSERT_FALSE(timer_queue_.empty())
        << "cancelling acc1's timer must not cancel acc2's scheduled 0s auth timeout";
    EXPECT_EQ(timer_queue_.next_timeout(), std::chrono::steady_clock::duration::zero());

    // 一次 tick 只让 acc2 的 0 秒认证超时到点：acc2 AuthFailed，acc1 不受影响。
    timer_queue_.tick();
    EXPECT_EQ(second->session().state(), TdState::AuthFailed);
    const auto& second_error = second->session().state_machine().status().last_error;
    ASSERT_TRUE(second_error.has_value());
    EXPECT_EQ(second_error->code, "auth_timeout");
    EXPECT_EQ(second_error->message, "10 秒内未收到柜台的认证响应");
    ASSERT_EQ(notes2.size(), 1u);
    EXPECT_EQ(notes2[0].level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notes2[0].popup);
    EXPECT_NE(notes2[0].message.find("认证超时（10 秒内未收到柜台的认证响应）"), std::string::npos);
    EXPECT_EQ(session_->state(), TdState::LoggingIn)
        << "acc2's timeout must not change acc1's state";
    EXPECT_EQ(notifications_.size(), 0u);

    // acc1 继续泵到 Ready（登录响应取消其 10 秒登录定时器）。
    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    expect_ready_transfer_serial_wake_armed();
    ASSERT_EQ(backend().authenticate_requests.size(), 1u);
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].message, "账户 acc1 登录成功");
    EXPECT_EQ(second->session().state(), TdState::AuthFailed);
}

TEST_F(TdSessionLifecycleTest, ReconnectWithNewSessionCoordinatesKeepsOldOrderAndAddsExternal) {
    login_main_to_ready();
    session_->place_order(make_order_req(/*order_id=*/501, "strat1"));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    const std::string order_ref(backend().order_insert_requests[0].field.OrderRef);
    ASSERT_FALSE(order_ref.empty());

    // 会话坐标 (1,1) 的本地单回报 → 归属本地 order_id 501。
    backend().inject_rtn_order(make_order_field(kTradingDayText, order_ref, /*front_id=*/1,
                                                /*session_id=*/1, "    900001"));
    ASSERT_TRUE(pump_one());
    flush_order_reports();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE account_id='acc1' "
                         "AND date='20261009'"),
              1);
    ASSERT_EQ(scalar_int("SELECT order_id FROM orders WHERE order_id=501"), 501);
    EXPECT_EQ(scalar_text("SELECT strategy_id FROM orders WHERE order_id=501"), "strat1");
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.order_sys_id') FROM orders "
                          "WHERE order_id=501"),
              "    900001");
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.order_ref') FROM orders "
                          "WHERE order_id=501"),
              order_ref);

    // 释放旧 API 后 open() 重新建连（Idle → Connecting），登录响应换成新会话坐标 (2,2)。
    session_->disconnect(/*notify_user=*/false);
    ASSERT_EQ(session_->state(), TdState::Idle);
    backend().login_front_id = 2;
    backend().login_session_id = 2;
    session_->open(".", {"tcp://1.2.3.4"}, "9999", "secret");
    ASSERT_EQ(session_->state(), TdState::Connecting);
    deliver_front_connected();
    ASSERT_TRUE(pump_to_ready());
    ASSERT_EQ(session_->state(), TdState::Ready);
    expect_ready_transfer_serial_wake_armed();

    // 新会话 (2,2) 下注入同一 OrderRef 文本：不得命中旧会话 (1,1) 的本地单，按外部单新建行。
    backend().inject_rtn_order(make_order_field(kTradingDayText, order_ref, /*front_id=*/2,
                                                /*session_id=*/2, "    900002"));
    ASSERT_TRUE(pump_one());
    flush_order_reports();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE account_id='acc1' "
                         "AND date='20261009'"),
              2);
    EXPECT_EQ(scalar_text("SELECT strategy_id FROM orders WHERE order_id=501"), "strat1")
        << "the old local order row must stay unchanged";
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.order_sys_id') FROM orders "
                          "WHERE order_id=501"),
              "    900001");
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE strategy_id='/external'"), 1);
    const int64_t external_id =
        scalar_int("SELECT order_id FROM orders WHERE strategy_id='/external'");
    EXPECT_NE(external_id, 501);
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.order_ref') FROM orders "
                          "WHERE strategy_id='/external'"),
              order_ref);
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.order_sys_id') FROM orders "
                          "WHERE strategy_id='/external'"),
              "    900002");
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.front_id') FROM orders "
                         "WHERE strategy_id='/external'"),
              2);
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.session_id') FROM orders "
                         "WHERE strategy_id='/external'"),
              2);

    const auto frames = read_frame_instruments();
    EXPECT_EQ(frames.orders.size(), 2u) << "one ORDER_REPORT per injected order report";
    EXPECT_TRUE(contains(frames.orders, "IF2506"));
}

TEST_F(TdSessionLifecycleTest, TwoSessionsSameOrderRefWithDistinctSessionCoordsStayIsolated) {
    std::vector<Notification> notes2;
    auto second = make_harness("acc2", &notes2);
    second->backend().login_front_id = 2;
    second->backend().login_session_id = 2;
    login_main_to_ready();
    login_harness_to_ready(*second);

    session_->place_order(make_order_req(/*order_id=*/501, "stratA", "acc1"));
    second->session().place_order(make_order_req(/*order_id=*/601, "stratB", "acc2"));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    ASSERT_EQ(second->backend().order_insert_requests.size(), 1u);
    const std::string order_ref(backend().order_insert_requests[0].field.OrderRef);
    ASSERT_FALSE(order_ref.empty());
    EXPECT_EQ(std::string(second->backend().order_insert_requests[0].field.OrderRef), order_ref)
        << "both sessions allocate the same OrderRef text from a fresh login";

    // 两会话各自用自己的 (FrontID, SessionID) 坐标回报同一 OrderRef：不得串到对方账户。
    backend().inject_rtn_order(make_order_field(kTradingDayText, order_ref, /*front_id=*/1,
                                                /*session_id=*/1, "    900001"));
    second->backend().inject_rtn_order(make_order_field(kTradingDayText, order_ref, /*front_id=*/2,
                                                        /*session_id=*/2, "    900002"));
    ASSERT_TRUE(pump_one());
    ASSERT_TRUE(second->pump_one());
    flush_order_reports();
    flush_order_reports(second->session());

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE account_id='acc1'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE account_id='acc2'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE strategy_id='/external'"), 0);
    EXPECT_EQ(scalar_text("SELECT strategy_id FROM orders WHERE order_id=501"), "stratA");
    EXPECT_EQ(scalar_text("SELECT strategy_id FROM orders WHERE order_id=601"), "stratB");
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.order_sys_id') FROM orders "
                          "WHERE order_id=501"),
              "    900001");
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.order_sys_id') FROM orders "
                          "WHERE order_id=601"),
              "    900002");
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.front_id') FROM orders WHERE order_id=501"),
              1);
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.front_id') FROM orders WHERE order_id=601"),
              2);
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.session_id') FROM orders "
                         "WHERE order_id=501"),
              1);
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.session_id') FROM orders "
                         "WHERE order_id=601"),
              2);
}

TEST_F(TdSessionLifecycleTest, IndependentVirtualClocksAndReturnCodes) {
    std::vector<Notification> notes2;
    auto second = make_harness("acc2", &notes2);

    // 每个 harness 的虚拟时钟独立推进。
    harness_->advance_clock(milliseconds(5000));
    EXPECT_EQ(harness_->clock().now_ms(), 5000);
    EXPECT_EQ(second->clock().now_ms(), 0);
    second->advance_clock(milliseconds(100));
    EXPECT_EQ(harness_->clock().now_ms(), 5000);
    EXPECT_EQ(second->clock().now_ms(), 100);

    // 返回码独立：主会话合约查询发送返回 -1 → InstrumentsLoadFailed；acc2 仍正常 Ready。
    backend().instrument_query_return_code = -1;
    session_->advance_login_chain_for_test(TdState::Connecting);
    backend().inject_front_connected();
    pump_until_state(TdState::InstrumentsLoadFailed);
    EXPECT_EQ(session_->state(), TdState::InstrumentsLoadFailed);
    const auto& main_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(main_error.has_value());
    EXPECT_EQ(main_error->code, "instruments_rejected");
    EXPECT_EQ(main_error->message, "发送合约查询请求失败（返回码 -1）");
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    EXPECT_EQ(backend().user_login_requests[0].clock_ms, 5000)
        << "acc1's request timestamps must use acc1's virtual clock";
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    // 时间线：login@5000 → 登录响应 +1100 到 6100 → 结算确认发出@6100 + 响应 +1100 到
    // 7200 → 合约查询发出@7200（返回 -1，无响应）。用默认应答延迟常量表达，避免魔术数。
    EXPECT_EQ(backend().instrument_query_requests[0].clock_ms,
              5000 + 2 * test::FakeCtpBackend::kDefaultReplyDelay.count());
    EXPECT_EQ(backend().instrument_query_return_code, -1);
    EXPECT_EQ(second->backend().instrument_query_return_code, 0);

    begin_auth_on_harness(*second);
    ASSERT_TRUE(second->pump_until([&second] { return second->session().is_ready(); }));
    EXPECT_EQ(second->session().state(), TdState::Ready);
    ASSERT_EQ(second->backend().authenticate_requests.size(), 1u);
    EXPECT_EQ(second->backend().authenticate_requests[0].clock_ms, 100);
    ASSERT_EQ(second->backend().user_login_requests.size(), 1u);
    EXPECT_LT(second->backend().user_login_requests[0].clock_ms, 5000)
        << "acc2's request timestamps must use acc2's independent virtual clock";
    ASSERT_EQ(second->backend().instrument_query_requests.size(), 1u);
    EXPECT_LT(second->backend().instrument_query_requests[0].clock_ms, 5000);
    EXPECT_EQ(session_->state(), TdState::InstrumentsLoadFailed)
        << "acc2's login chain must not change acc1's state";
    expect_ready_transfer_serial_wake_armed();

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc2'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE account_id='acc2'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc1'"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE account_id='acc1'"), 0);
}

// ============================================================================
// D. 连接超时与查询看门狗
// ============================================================================

TEST_F(TdSessionLifecycleTest, OpenArmsConnectTimeoutTimerAndDisconnectCancelsIt) {
    session_->disconnect(/*notify_user=*/false);
    ASSERT_EQ(session_->state(), TdState::Idle);
    ASSERT_TRUE(timer_queue_.empty());

    session_->open(".", {"tcp://1.2.3.4"}, "9999", "secret");
    EXPECT_EQ(session_->state(), TdState::Connecting);
    EXPECT_EQ(session_->state_machine().status().progress_current, 1);
    EXPECT_TRUE(backend().init_called);
    ASSERT_FALSE(timer_queue_.empty());
    EXPECT_LE(timer_queue_.next_timeout(), seconds(30));
    EXPECT_GT(timer_queue_.next_timeout(), seconds(20))
        << "open() must arm the 30s connect timeout timer";
    EXPECT_TRUE(backend().authenticate_requests.empty());
    EXPECT_TRUE(backend().user_login_requests.empty());

    // 从未连上就断线：取消连接定时器，进入 Disconnected，无通知、无认证 / 登录请求。
    deliver_front_disconnected(3);
    EXPECT_EQ(session_->state(), TdState::Disconnected);
    EXPECT_EQ(session_->state_machine().status().progress_desc, "重连中...");
    EXPECT_TRUE(timer_queue_.empty()) << "disconnect must cancel the 30s connect timeout timer";
    EXPECT_TRUE(notifications_.empty());
    EXPECT_TRUE(backend().authenticate_requests.empty());
    EXPECT_TRUE(backend().user_login_requests.empty());

    timer_queue_.tick();  // 已取消的连接定时器不得在 tick 后触发
    EXPECT_EQ(session_->state(), TdState::Disconnected);
    EXPECT_TRUE(notifications_.empty());
}

TEST_F(TdSessionLifecycleTest, ConnectTimeoutClosesToIdleWithOfflineState) {
    session_->disconnect(/*notify_user=*/false);
    session_->open(".", {"tcp://1.2.3.4"}, "9999", "secret");
    ASSERT_EQ(session_->state(), TdState::Connecting);
    ASSERT_FALSE(timer_queue_.empty()) << "premise: the 30s connect timeout timer is armed";

    // 30s 真实计时不能由虚拟时钟推进；走既有公开 seam 注入同一收口路径。
    session_->expire_connect_timeout_for_test();

    EXPECT_EQ(session_->state(), TdState::Idle);
    EXPECT_EQ(session_->state_machine().status().progress_current, 0);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "connect_timeout");
    EXPECT_EQ(last_error->error_id, 0);
    EXPECT_EQ(last_error->message, "30 秒内未连接上前置");
    ASSERT_EQ(notifications_.size(), 1u);
    expect_notification(notifications_[0], dztrader::NotifyLevel::Error, true, "交易连接超时");
    EXPECT_EQ(notifications_[0].message,
              "交易连接超时（30 秒内未连接上前置），账户保持在未登录，可直接重新登录");
    ASSERT_EQ(pushed_account_states_.size(), 1u);
    EXPECT_EQ(pushed_account_states_[0], dztrader::AccountState::Offline);
    EXPECT_TRUE(backend().authenticate_requests.empty());
    EXPECT_TRUE(backend().user_login_requests.empty());
}

TEST_F(TdSessionLifecycleTest, TradingAccountWatchdogCancelledByDisconnectAndReconnectSucceeds) {
    session_->set_trading_account_query_timeout_for_test(seconds(0));
    backend().push_step(FakeRequestKind::kQryTradingAccount, FakeStep::timeout());
    session_->advance_login_chain_for_test(TdState::Connecting);
    backend().inject_front_connected();

    ASSERT_TRUE(
        pump_until([this] { return backend().trading_account_query_requests.size() == 1; }));
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
    ASSERT_EQ(notifications_.size(), 1u) << "premise: only the login success INFO so far";
    ASSERT_FALSE(timer_queue_.empty());
    EXPECT_EQ(timer_queue_.next_timeout(), std::chrono::steady_clock::duration::zero())
        << "the 0s fund query watchdog must be the scheduled timer";

    // 断线取消资金查询看门狗；tick 后旧回调不得产生降级 / 状态变化。
    deliver_front_disconnected(3);
    EXPECT_EQ(session_->state(), TdState::Disconnected);
    EXPECT_TRUE(timer_queue_.empty())
        << "disconnect must cancel the armed trading-account query watchdog";
    EXPECT_EQ(notifications_.size(), 1u);
    timer_queue_.tick();
    EXPECT_EQ(session_->state(), TdState::Disconnected);
    EXPECT_EQ(notifications_.size(), 1u);

    // 重连新链不继承旧看门狗与旧 timeout 步骤（已消费）：默认 happy 路走完并写资金行。
    deliver_front_connected();
    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    expect_ready_transfer_serial_wake_armed();
    ASSERT_EQ(backend().trading_account_query_requests.size(), 2u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    ASSERT_EQ(notifications_.size(), 2u);
    expect_notification(notifications_[1], dztrader::NotifyLevel::Info, false,
                        "账户 acc1 登录成功");

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE account_id='acc1' "
                         "AND date='20261009'"),
              1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE account_id='acc1' "
                         "AND date='20261009'"),
              1)
        << "the reconnected chain's successful fund query must persist the fund row";
}

TEST_F(TdSessionLifecycleTest, SettlementQueryWatchdogCancelledByDisconnect) {
    session_->set_settlement_query_timeout_for_test(seconds(0));
    backend().push_step(FakeRequestKind::kQrySettlementInfo, FakeStep::timeout());
    session_->advance_login_chain_for_test(TdState::Connecting);
    backend().inject_front_connected();

    ASSERT_TRUE(pump_until([this] {
        return session_->state() == TdState::QueryingSettlement &&
               backend().settlement_info_query_requests.size() == 1;
    }));
    ASSERT_EQ(notifications_.size(), 1u);
    ASSERT_FALSE(timer_queue_.empty());
    EXPECT_EQ(timer_queue_.next_timeout(), std::chrono::steady_clock::duration::zero())
        << "the 0s settlement query watchdog must be the scheduled timer";

    deliver_front_disconnected(3);
    EXPECT_EQ(session_->state(), TdState::Disconnected);
    EXPECT_TRUE(timer_queue_.empty())
        << "disconnect must cancel the armed settlement query watchdog";
    EXPECT_EQ(notifications_.size(), 1u)
        << "the cancelled watchdog must not push the degradation WARN notice";
    timer_queue_.tick();
    EXPECT_EQ(session_->state(), TdState::Disconnected);
    EXPECT_EQ(notifications_.size(), 1u);

    deliver_front_connected();
    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    expect_ready_transfer_serial_wake_armed();
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 2u);
    ASSERT_EQ(notifications_.size(), 2u);
    expect_notification(notifications_[1], dztrader::NotifyLevel::Info, false,
                        "账户 acc1 登录成功");

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements WHERE account_id='acc1'"), 1);
}

TEST_F(TdSessionLifecycleTest, PositionQueryTimeoutWindowAndRetryExhaustion) {
    // 5min 单次超时（kPositionQueryTimeout）与 3s 重试（kPositionQueryRetryInterval）
    // 都没有缩时 / 立即触发入口：只断言排定窗口、被响应取消、以及同一 request_id 重复
    // 错误响应耗尽重试预算；不触发也不等待 5min 到期分支（见文件头覆盖边界）。
    backend().push_step(FakeRequestKind::kQryInvestorPosition,
                        FakeStep::reject(31, "position failed"));
    session_->advance_login_chain_for_test(TdState::Connecting);
    backend().inject_front_connected();
    ASSERT_TRUE(pump_until([this] { return backend().position_query_requests.size() == 1; }));
    ASSERT_EQ(session_->state(), TdState::LoadingInstruments);
    const int position_request_id = backend().position_query_requests[0].request_id;
    ASSERT_GT(position_request_id, 0);
    ASSERT_EQ(backend().pending_callback_count(), 1u);
    ASSERT_FALSE(timer_queue_.empty());
    EXPECT_GT(timer_queue_.next_timeout(), seconds(3));
    EXPECT_LE(timer_queue_.next_timeout(), minutes(5))
        << "before any response the per-attempt 5min timeout is the only position timer";

    // 未到期的 5min 看门狗不得被 tick 提前触发。
    timer_queue_.tick();
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
    EXPECT_EQ(notifications_.size(), 1u);

    // 首条拒单响应：5min 超时被取消，改排 3s 重试；仍停在 LoadingInstruments、不通知。
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
    EXPECT_FALSE(session_->position_query_ok());
    ASSERT_EQ(notifications_.size(), 1u) << "premise: only the login success INFO so far";
    ASSERT_FALSE(timer_queue_.empty());
    EXPECT_LE(timer_queue_.next_timeout(), seconds(3));
    EXPECT_GT(timer_queue_.next_timeout(), seconds(1))
        << "the 5min attempt watchdog must be replaced by the 3s retry timer";

    // 用同一 request_id 重复投递错误 is_last 消费重试预算（不等待 3s 定时器真正触发）。
    constexpr int kTotalAttempts = 1 + kPositionQueryMaxRetries;
    for (int attempt = 2; attempt <= kTotalAttempts; ++attempt) {
        FakeCallback callback;
        callback.kind = FakeCallbackKind::kRspQryInvestorPosition;
        callback.request_id = position_request_id;
        callback.is_last = true;
        callback.rsp_info = rsp_error_info(31, "position failed");
        backend().inject_callback(callback);
        ASSERT_EQ(backend().pending_callback_count(), 1u);
        ASSERT_TRUE(pump_one());
        if (attempt < kTotalAttempts) {
            EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
            EXPECT_EQ(notifications_.size(), 1u);
            ASSERT_FALSE(timer_queue_.empty());
            EXPECT_LE(timer_queue_.next_timeout(), seconds(3));
        }
    }

    EXPECT_EQ(session_->state(), TdState::PositionQueryFailed);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "position_rejected");
    EXPECT_EQ(last_error->error_id, 31);
    EXPECT_EQ(last_error->message, "柜台返回错误，错误码 31：position failed");
    EXPECT_TRUE(timer_queue_.empty()) << "no timer may remain after the retry budget is exhausted";
    ASSERT_EQ(notifications_.size(), 2u);
    expect_notification(notifications_[1], dztrader::NotifyLevel::Error, true,
                        "持仓查询失败（柜台返回错误，错误码 31：position failed）");
    EXPECT_TRUE(backend().trading_account_query_requests.empty());
    EXPECT_EQ(backend().position_query_requests.size(), 1u)
        << "the 3s retry timer never fired; the injected failures reused the same request id";
}

TEST_F(TdSessionLifecycleTest, DisconnectCancelsAuthTimeoutAndStaleTimerDoesNotFire) {
    session_->set_auth_timeout_for_test(seconds(0));
    backend().push_step(FakeRequestKind::kAuthenticate, FakeStep::timeout());
    begin_login_from_connected();
    ASSERT_EQ(session_->state(), TdState::Authenticating);
    ASSERT_EQ(backend().authenticate_requests.size(), 1u);
    ASSERT_EQ(backend().pending_callback_count(), 0u) << "timeout step produces no response";
    ASSERT_FALSE(timer_queue_.empty());
    EXPECT_EQ(timer_queue_.next_timeout(), std::chrono::steady_clock::duration::zero());

    deliver_front_disconnected(3);
    EXPECT_EQ(session_->state(), TdState::Disconnected);
    EXPECT_TRUE(timer_queue_.empty()) << "disconnect must cancel the 0s auth timeout timer";
    EXPECT_TRUE(notifications_.empty());
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());

    timer_queue_.tick();  // 取消后的旧认证超时回调不得触发
    EXPECT_EQ(session_->state(), TdState::Disconnected);
    EXPECT_TRUE(notifications_.empty());
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());

    // 重连（auth_code 为空）直接登录到 Ready；旧认证超时不产生 AuthFailed。
    deliver_front_connected();
    ASSERT_TRUE(pump_to_ready());
    EXPECT_EQ(session_->state(), TdState::Ready);
    expect_ready_transfer_serial_wake_armed();
    ASSERT_EQ(backend().authenticate_requests.size(), 1u);
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].message, "账户 acc1 登录成功");
}

}  // namespace
}  // namespace dztrader::ctp
