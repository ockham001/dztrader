// 查询通道协议场景（#909）：由假 CTP 测试后端的默认 happy path / 故障注入 / 显式脚本与
// 测试端泵、虚拟时钟驱动；无 sleep、无真实时间等待、不读会话私有成员。
//
// 覆盖：串行在途 + 最小发送间隔（运行期资金刷新 / 登录链 defer）、分页与 bIsLast（含乱序
// 分片）、发送返回码 -2/-3 与失败重发/预算耗尽、OnRspError 按在途 request_id 路由、
// 运行期查询超时与登录链看门狗（合约/资金/结算单查询）。
//
// 覆盖边界（#909）：持仓查询看门狗（kPositionQueryTimeout = 5 分钟）没有缩时测试入口，
// **不在此文件覆盖**；1.5s / 3s / 10s 等非零 TimerQueue 重试定时器只断言「已排定」，
// 并由既有 test seam（request_instrument_query_for_test / request_settlement_query_for_test /
// advance_clock + pump_query_lane / expire_runtime_query_timeout_for_test）确定性触发同一
// 发送点或收口逻辑，不 sleep、不真实等待。
#include <gtest/gtest.h>

#include <chrono>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include <dztrader/platform/td_account_ops.h>

#include "td_scenario_fixture.h"

namespace dztrader::ctp {
namespace {

using std::chrono::milliseconds;
using std::chrono::seconds;

using test::FakeCallback;
using test::FakeCallbackKind;
using test::FakeInstrumentSeed;
using test::FakePositionSeed;
using test::FakeRequestKind;
using test::FakeSettlementFragmentSeed;
using test::FakeStep;
using test::FakeTradingAccountSeed;
using test::FakeTransferSerialSeed;
using test::TdScenarioFixture;

/// 合约 payload 种子（字段缺省值由 FakeCtpBackend 补齐）。
FakeInstrumentSeed instrument_seed(const std::string& instrument_id,
                                   const std::string& exchange_id,
                                   int32_t volume_multiple = 300) {
    FakeInstrumentSeed seed;
    seed.instrument_id = instrument_id;
    seed.exchange_id = exchange_id;
    seed.volume_multiple = volume_multiple;
    return seed;
}

/// 持仓 payload 种子（一行 = 一次 OnRspQryInvestorPosition 回调）。
FakePositionSeed position_seed(const std::string& instrument_id,
                               const std::string& exchange_id,
                               char posi_direction,
                               int32_t position,
                               int32_t today_position,
                               int32_t yd_position,
                               double position_cost) {
    FakePositionSeed seed;
    seed.instrument_id = instrument_id;
    seed.exchange_id = exchange_id;
    seed.posi_direction = posi_direction;
    seed.position = position;
    seed.today_position = today_position;
    seed.yd_position = yd_position;
    seed.position_cost = position_cost;
    return seed;
}

/// 资金 payload 种子（一行 = 一次 OnRspQryTradingAccount 回调）。
FakeTradingAccountSeed account_seed(double balance) {
    FakeTradingAccountSeed seed;
    seed.account_id = "acc1";
    seed.balance = balance;
    seed.available = balance * 0.85;
    seed.curr_margin = 15000.0;
    return seed;
}

/// 结算单 payload 分片种子（一片 = 一次 OnRspQrySettlementInfo 回调）。
FakeSettlementFragmentSeed settlement_fragment_seed(int sequence_no, std::string content) {
    FakeSettlementFragmentSeed seed;
    seed.sequence_no = sequence_no;
    seed.content = std::move(content);
    return seed;
}

/// 转账流水 payload 种子（#933；一行 = 一次 OnRspQryTransferSerial 回调）。
FakeTransferSerialSeed serial_seed(int plate_serial,
                                   const char* trade_code,
                                   const char* bank_serial,
                                   int future_serial,
                                   double amount,
                                   const char* trade_time = "09:30:00",
                                   char availability_flag = '1') {
    FakeTransferSerialSeed seed;
    seed.plate_serial = plate_serial;
    seed.trade_code = trade_code;
    seed.bank_serial = bank_serial;
    seed.future_serial = future_serial;
    seed.trade_amount = amount;
    seed.trade_time = trade_time;
    seed.availability_flag = availability_flag;
    return seed;
}

/// #936 银行发起转账回调字段（流水号/日期/时间由 plate_serial 派生，事件键稳定可区分）。
CThostFtdcRspTransferField bank_transfer_event_field(int plate_serial,
                                                     const char* trade_code,
                                                     double amount,
                                                     char transfer_status = THOST_FTDC_TRFS_Normal,
                                                     const char* trade_time = "10:10:00") {
    CThostFtdcRspTransferField f{};
    const std::string serial = std::to_string(plate_serial);
    std::strcpy(f.TradeCode, trade_code);
    std::strcpy(f.TradeDate, "20261009");
    std::strcpy(f.TradeTime, trade_time);
    std::strcpy(f.BankSerial, ("BS" + serial).c_str());
    f.PlateSerial = plate_serial;
    f.FutureSerial = plate_serial + 100;
    f.TradeAmount = amount;
    f.TransferStatus = transfer_status;
    f.ErrorID = 0;
    return f;
}

/// #936 冲正结果回调字段（被冲正/冲正流水号由 plate_repeal_serial 派生）。
CThostFtdcRspRepealField bank_repeal_event_field(int plate_repeal_serial,
                                                 const char* trade_code,
                                                 double amount,
                                                 int error_id = 0,
                                                 const char* trade_time = "10:20:00") {
    CThostFtdcRspRepealField f{};
    const std::string serial = std::to_string(plate_repeal_serial);
    std::strcpy(f.TradeCode, trade_code);
    std::strcpy(f.TradeDate, "20261009");
    std::strcpy(f.TradeTime, trade_time);
    std::strcpy(f.BankRepealSerial, ("BR" + serial).c_str());
    std::strcpy(f.BankSerial, ("BS" + serial).c_str());
    f.PlateRepealSerial = plate_repeal_serial;
    f.FutureRepealSerial = plate_repeal_serial + 100;
    f.PlateSerial = plate_repeal_serial + 200;
    f.FutureSerial = plate_repeal_serial + 300;
    f.RepealTimeInterval = 10;
    f.RepealedTimes = 1;
    f.TradeAmount = amount;
    f.TransferStatus = THOST_FTDC_TRFS_Normal;
    f.ErrorID = error_id;
    return f;
}

/// #936 手工冲正错误回报回显请求字段。
CThostFtdcReqRepealField bank_manual_repeal_req_field(int plate_repeal_serial,
                                                      const char* trade_code,
                                                      double amount) {
    CThostFtdcReqRepealField f{};
    const std::string serial = std::to_string(plate_repeal_serial);
    std::strcpy(f.TradeCode, trade_code);
    std::strcpy(f.TradeDate, "20261009");
    std::strcpy(f.TradeTime, "10:30:00");
    std::strcpy(f.BankRepealSerial, ("BR" + serial).c_str());
    std::strcpy(f.BankSerial, ("BS" + serial).c_str());
    f.PlateRepealSerial = plate_repeal_serial;
    f.FutureRepealSerial = plate_repeal_serial + 100;
    f.PlateSerial = plate_repeal_serial + 200;
    f.FutureSerial = plate_repeal_serial + 300;
    f.RepealTimeInterval = 10;
    f.RepealedTimes = 1;
    f.TradeAmount = amount;
    f.TransferStatus = THOST_FTDC_TRFS_Normal;
    return f;
}

/// CTP 错误响应结构（ASCII 正文：CTP ErrorMsg 按 GBK 解码，非 ASCII 字面量会让期望值
/// 依赖平台字节；编码转换本身由 libs/core 的 encoding_test 覆盖）。
CThostFtdcRspInfoField rsp_error_info(int error_id, const char* message) {
    CThostFtdcRspInfoField info{};
    info.ErrorID = error_id;
    std::strcpy(info.ErrorMsg, message);
    return info;
}

class TdQueryChannelTest : public TdScenarioFixture {
protected:
    /// 从 Connected 走生产 `req_authenticate()`（认证超时定时器随之武装）。
    void begin_login_from_connected() {
        session_->advance_login_chain_for_test(TdState::Connected);
        ASSERT_EQ(session_->state(), TdState::Connected);
        session_->request_authenticate_for_test();
        ASSERT_EQ(session_->state(), TdState::Authenticating);
    }

    /// 从 `LoadingInstruments` 走生产 `req_qry_instrument()`（合约加载看门狗随之武装）。
    void begin_loading_instruments() {
        session_->advance_login_chain_for_test(TdState::LoadingInstruments);
        ASSERT_EQ(session_->state(), TdState::LoadingInstruments);
        session_->request_instrument_query_for_test();
        ASSERT_EQ(session_->state(), TdState::LoadingInstruments);
    }

    void pump_until_state(TdState target) {
        ASSERT_TRUE(pump_until([this, target] { return session_->state() == target; }))
            << "expected state " << static_cast<int>(target) << " but got "
            << static_cast<int>(session_->state());
    }

    /// 柜台侧持仓错误 is_last 回调（同一 request_id 重复投递，不等待 3s 重试定时器）。
    FakeCallback position_error_callback(int request_id, int error_id, const char* message) {
        FakeCallback callback;
        callback.kind = FakeCallbackKind::kRspQryInvestorPosition;
        callback.request_id = request_id;
        callback.is_last = true;
        callback.rsp_info = rsp_error_info(error_id, message);
        return callback;
    }

    /// 生产登录链到 Ready（经真实回调推进；Ready 翻转会武装转账流水首查 wake）。
    void login_to_ready_production() {
        begin_login_from_connected();
        ASSERT_TRUE(pump_to_ready()) << "expected production login chain to reach Ready";
        ASSERT_EQ(session_->state(), TdState::Ready);
    }

    /// 经生产入口发一笔入金请求并注入成功 RSP（ErrorID=0 路径：只置脏转账流水，不置脏资金）。
    void send_transfer_rsp_success(int32_t platform_request_id, double amount = 1000.0) {
        platform::TransferReq req;
        req.account_id = "acc1";
        req.trade_code = "202001";
        req.bank_id = "1";
        req.bank_account = "6222020200112233";
        req.bank_password = "bank-secret";
        req.future_password = "future-secret";
        req.currency_id = "CNY";
        req.trade_amount = amount;
        req.cust_type = 0;
        req.request_id = platform_request_id;
        ASSERT_TRUE(session_->request_transfer(req).empty());
        ASSERT_FALSE(backend().from_bank_to_future_requests.empty());
        const auto& sent = backend().from_bank_to_future_requests.back();
        FakeCallback cb;
        cb.kind = FakeCallbackKind::kRspFromBankToFuture;
        cb.request_id = sent.request_id;
        cb.is_last = true;
        cb.req_transfer = sent.field;
        backend().inject_callback(cb, milliseconds(0));
    }

    /// 已发往假 CTP 后端的在途出入金登记（平台 request_id + CTP nRequestID + 请求字段）。
    struct SentTransfer {
        int32_t platform_request_id = 0;
        int ctp_request_id = 0;
        CThostFtdcReqTransferField field{};
    };

    /// 经生产入口登记一笔在途出入金（不注入回调；由用例注入失败 RSP / OnErrRtn）。
    SentTransfer send_transfer_in_flight(int32_t platform_request_id,
                                         const char* trade_code,
                                         double amount) {
        platform::TransferReq req;
        req.account_id = "acc1";
        req.trade_code = trade_code;
        req.bank_id = "1";
        req.bank_account = "6222020200112233";
        req.bank_password = "bank-secret";
        req.future_password = "future-secret";
        req.currency_id = "CNY";
        req.trade_amount = amount;
        req.cust_type = 0;
        req.request_id = platform_request_id;
        EXPECT_TRUE(session_->request_transfer(req).empty());
        const auto& requests = std::string(trade_code) == "202002"
                                   ? backend().from_future_to_bank_requests
                                   : backend().from_bank_to_future_requests;
        if (requests.empty()) {
            return {};
        }
        return SentTransfer{platform_request_id, requests.back().request_id, requests.back().field};
    }
};

// ============================================================================
// 1. 串行在途 + 最小发送间隔
// ============================================================================

// 原冒烟用例增强（#909）：运行期资金刷新经测试后端 happy path + 泵落库，并补齐
// 「在途 1 笔 + 最小发送间隔 + 响应收口后补查」的串行协议断言与 SHM 资金帧断言。
TEST_F(TdQueryChannelTest, RuntimeFundRefreshViaBackendPumpWritesRow) {
    session_->enter_ready_for_test();
    ASSERT_TRUE(session_->request_fund_refresh());
    session_->pump_query_lane();
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    EXPECT_EQ(backend().trading_account_query_requests.front().clock_ms, 0);
    ASSERT_EQ(backend().pending_callback_count(), 1u)
        << "happy path must enqueue the counter response for the runtime query";

    // 在途期间再次置脏：lane 不得发第二笔（CTP 查询通道在途 1 笔），首笔响应仍待交付。
    ASSERT_TRUE(session_->request_fund_refresh());
    session_->pump_query_lane();
    EXPECT_EQ(backend().trading_account_query_requests.size(), 1u)
        << "an in-flight query must block a second send";
    EXPECT_EQ(backend().pending_callback_count(), 1u)
        << "the in-flight response must still be pending";

    // 第二笔响应改用新余额，证明 DB 行与 SHM 帧被后续刷新。
    backend().trading_accounts[0].balance = 222000.0;
    ASSERT_TRUE(pump_one());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT CAST(balance AS INTEGER) FROM trading_accounts"
                         " WHERE date='20261009'"),
              100000);

    // 响应收口后 lane 排 0 延迟唤醒；用真 TimerQueue::tick() 触发第二笔（非手工重入）。
    ASSERT_FALSE(timer_queue_.empty())
        << "response completion with pending dirty must arm the lane wake timer";
    timer_queue_.tick();
    ASSERT_EQ(backend().trading_account_query_requests.size(), 2u)
        << "dirty mark during in-flight must be re-queried after response";
    const auto& requests = backend().trading_account_query_requests;
    EXPECT_EQ(requests[1].clock_ms, 1100);
    EXPECT_GE(requests[1].clock_ms - requests[0].clock_ms, 1100)
        << "consecutive query sends must respect the 1100ms pacer gap";
    EXPECT_EQ(backend().pending_callback_count(), 1u);

    ASSERT_TRUE(pump_one());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT CAST(balance AS INTEGER) FROM trading_accounts"
                         " WHERE date='20261009'"),
              222000);
    const auto frames = read_frame_instruments();
    ASSERT_EQ(frames.funds.size(), 2u) << "each runtime response must push one fund frame";
    EXPECT_EQ(frames.funds[0], "acc1");
    EXPECT_EQ(frames.funds[1], "acc1");
    EXPECT_TRUE(notifications_.empty());
}

TEST_F(TdQueryChannelTest, RuntimeFundRefreshEnforcesMinSendInterval) {
    session_->enter_ready_for_test();
    backend().push_step(FakeRequestKind::kQryTradingAccount,
                        FakeStep::happy().with_delay(milliseconds(100)));
    ASSERT_TRUE(session_->request_fund_refresh());
    session_->pump_query_lane();
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    EXPECT_EQ(backend().trading_account_query_requests[0].clock_ms, 0);
    ASSERT_EQ(backend().pending_callback_count(), 1u);

    // 首笔响应在虚拟时钟 t=100 到达（早于最小发送间隔 1100ms）。
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(backend().trading_account_query_requests.size(), 1u);
    EXPECT_EQ(backend().pending_callback_count(), 0u);
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT CAST(balance AS INTEGER) FROM trading_accounts"
                         " WHERE date='20261009'"),
              100000);

    // 置脏后立即 pump_query_lane：距首笔发送仅 100ms，间隔不足不得发第二笔。
    backend().trading_accounts[0].balance = 333000.0;
    ASSERT_TRUE(session_->request_fund_refresh());
    session_->pump_query_lane();
    EXPECT_EQ(backend().trading_account_query_requests.size(), 1u)
        << "a send before the 1100ms gap must be deferred";
    EXPECT_EQ(backend().pending_callback_count(), 0u);
    ASSERT_FALSE(timer_queue_.empty()) << "the deferred wake must stay armed";
    EXPECT_LE(timer_queue_.next_timeout(), milliseconds(1000))
        << "the wake must target the earliest eligible send time";

    // 虚拟时钟推进到 t=1100（首笔发送后 1100ms）：pacer 允许第二笔。
    advance_clock(1000);
    session_->pump_query_lane();
    ASSERT_EQ(backend().trading_account_query_requests.size(), 2u)
        << "the second send must be allowed at the 1100ms boundary";
    const auto& requests = backend().trading_account_query_requests;
    EXPECT_EQ(requests[1].clock_ms, 1100);
    EXPECT_GE(requests[1].clock_ms - requests[0].clock_ms, 1100);
    EXPECT_EQ(backend().pending_callback_count(), 1u);

    ASSERT_TRUE(pump_one());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT CAST(balance AS INTEGER) FROM trading_accounts"
                         " WHERE date='20261009'"),
              333000);
    EXPECT_TRUE(notifications_.empty());
}

TEST_F(TdQueryChannelTest, LoginChainDefersSettlementQueryUntilPacerGapAllows) {
    // 资金响应延迟 100ms：其 is_last 在 t=6700 到达，距资金查询发送（t=6600）仅 100ms，
    // 结算单查询被 pacer defer 到最早合法时刻 t=7700。
    backend().push_step(FakeRequestKind::kQryTradingAccount,
                        FakeStep::happy().with_delay(milliseconds(100)));
    begin_login_from_connected();
    ASSERT_TRUE(
        pump_until([this] { return backend().trading_account_query_requests.size() == 1; }));
    ASSERT_EQ(backend().trading_account_query_requests[0].clock_ms, 6600);
    ASSERT_EQ(session_->state(), TdState::LoadingInstruments);
    ASSERT_EQ(backend().pending_callback_count(), 1u);
    EXPECT_TRUE(backend().settlement_info_query_requests.empty());

    // 资金响应在 t=6700 收口 -> 结算单查询发送点被 defer。
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(session_->state(), TdState::QueryingSettlement);
    EXPECT_EQ(session_->state_machine().status().progress_current, 9);
    EXPECT_TRUE(backend().settlement_info_query_requests.empty())
        << "the settlement query must be deferred while the pacer gap is not met";
    EXPECT_EQ(backend().pending_callback_count(), 0u);
    ASSERT_FALSE(timer_queue_.empty()) << "the deferred send must be scheduled";
    EXPECT_EQ(notifications_.size(), 1u) << "only the login success INFO so far";

    // 越过 defer 目标时刻后，用既有 test seam 重触发被 defer 的发送点（不等待真实 TimerQueue）。
    advance_clock(1000);
    session_->request_settlement_query_for_test();
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    EXPECT_EQ(session_->state(), TdState::QueryingSettlement);
    const int64_t settlement_clock = backend().settlement_info_query_requests[0].clock_ms;
    EXPECT_GE(settlement_clock - backend().trading_account_query_requests[0].clock_ms, 1100);
    EXPECT_EQ(settlement_clock - backend().trading_account_query_requests[0].clock_ms, 1100);
    EXPECT_EQ(backend().pending_callback_count(), 1u);

    ASSERT_TRUE(pump_one());
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(notifications_.size(), 1u) << "a successful settlement query emits no warning";
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
}

// ============================================================================
// 2. 分页与 bIsLast（默认 happy path payload + 逐步泵；含乱序故障注入）
// ============================================================================

TEST_F(TdQueryChannelTest, HappyPathPaginationSendsNextQueryOnlyOnIsLast) {
    session_->set_sync_instruments(true);
    backend().instruments = {instrument_seed("IF2506", "CFFEX", 300),
                             instrument_seed("rb2510", "SHFE", 10)};
    backend().positions = {
        position_seed("IF2506", "CFFEX", THOST_FTDC_PD_Long, 2, 1, 1, 2.0 * 300.0 * 3900.0),
        position_seed("rb2510", "SHFE", THOST_FTDC_PD_Short, 6, 4, 2, 6.0 * 10.0 * 3500.0)};
    backend().trading_accounts = {account_seed(100000.0), account_seed(200000.0)};
    // 乱序分片：SequenceNo=2 先到，SequenceNo=1 后到（最后一片 is_last=true）。
    backend().settlement_fragments = {settlement_fragment_seed(2, "line two\n"),
                                      settlement_fragment_seed(1, "line one\n")};

    begin_login_from_connected();
    ASSERT_EQ(session_->state(), TdState::Authenticating);
    ASSERT_EQ(backend().pending_callback_count(), 1u);

    // 认证响应 -> 发登录；登录响应 -> 发结算确认；确认响应 -> 发合约查询。
    ASSERT_TRUE(pump_one());  // auth @1100 -> login @1100
    ASSERT_EQ(session_->state(), TdState::LoggingIn);
    ASSERT_EQ(backend().user_login_requests.size(), 1u);
    ASSERT_TRUE(pump_one());  // login @2200 -> confirm @2200
    ASSERT_EQ(session_->state(), TdState::Confirming);
    ASSERT_EQ(notifications_.size(), 1u);
    ASSERT_TRUE(pump_one());  // confirm @3300 -> instrument query @3300
    ASSERT_EQ(session_->state(), TdState::LoadingInstruments);
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    ASSERT_EQ(backend().instrument_query_requests[0].clock_ms, 3300);
    ASSERT_EQ(backend().pending_callback_count(), 2u) << "two instruments = two callbacks queued";
    EXPECT_TRUE(backend().position_query_requests.empty());

    // 合约第 1 行（非末片）：只入表，不发起下一笔查询。
    ASSERT_TRUE(pump_one());  // instrument row 1 @4400
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
    EXPECT_EQ(backend().instrument_query_requests.size(), 1u);
    EXPECT_TRUE(backend().position_query_requests.empty())
        << "a non-last instrument chunk must not trigger the next query";
    EXPECT_EQ(backend().pending_callback_count(), 1u);

    // 合约末片（is_last=true）：收口合约段并发起持仓查询。
    ASSERT_TRUE(pump_one());  // instrument row 2 (is_last) @4400 -> position @4400
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    ASSERT_EQ(backend().position_query_requests[0].clock_ms, 4400);
    EXPECT_EQ(notifications_.size(), 2u);
    EXPECT_EQ(notifications_[1].level, dztrader::NotifyLevel::Info);
    EXPECT_NE(notifications_[1].message.find("查询到 2 个合约"), std::string::npos)
        << notifications_[1].message;
    EXPECT_EQ(backend().pending_callback_count(), 2u);
    EXPECT_TRUE(backend().trading_account_query_requests.empty());

    // 持仓第 1 行（非末片）：只聚合，不发起资金查询。
    ASSERT_TRUE(pump_one());  // position row 1 @5500
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
    EXPECT_EQ(backend().position_query_requests.size(), 1u);
    EXPECT_TRUE(backend().trading_account_query_requests.empty())
        << "a non-last position chunk must not trigger the account query";
    EXPECT_EQ(backend().pending_callback_count(), 1u);

    // 持仓末片：收口并发起持仓明细查询。
    ASSERT_TRUE(pump_one());  // position row 2 (is_last) @5500 -> detail @5500
    ASSERT_EQ(backend().position_detail_query_requests.size(), 1u);
    ASSERT_EQ(backend().position_detail_query_requests[0].clock_ms, 5500);
    EXPECT_TRUE(backend().trading_account_query_requests.empty())
        << "the account query must wait for the position detail stage";
    EXPECT_EQ(backend().pending_callback_count(), 1u);

    // 明细末片（空明细 = 回退聚合批次）：收口并发起资金查询。
    ASSERT_TRUE(pump_one());  // detail response @6600 -> account @6600
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().trading_account_query_requests[0].clock_ms, 6600);
    EXPECT_TRUE(backend().settlement_info_query_requests.empty());
    EXPECT_EQ(backend().pending_callback_count(), 2u);

    // 资金第 1 行（非末片）：写一行但不推进结算单查询。
    ASSERT_TRUE(pump_one());  // account row 1 @7700
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
    EXPECT_EQ(backend().trading_account_query_requests.size(), 1u);
    EXPECT_TRUE(backend().settlement_info_query_requests.empty())
        << "a non-last trading account chunk must not trigger the settlement query";
    EXPECT_EQ(backend().pending_callback_count(), 1u);

    // 资金末片：收口 -> 进入结算单查询段（9/10）。
    ASSERT_TRUE(pump_one());  // account row 2 (is_last) @7700 -> settlement @7700
    EXPECT_EQ(session_->state(), TdState::QueryingSettlement);
    EXPECT_EQ(session_->state_machine().status().progress_current, 9);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_info_query_requests[0].clock_ms, 7700);
    EXPECT_EQ(backend().pending_callback_count(), 2u);

    // 结算单第 1 片（SequenceNo=2，非末片）：不归档、不收尾。
    ASSERT_TRUE(pump_one());  // settlement fragment seq=2 @8800
    EXPECT_EQ(session_->state(), TdState::QueryingSettlement);
    EXPECT_EQ(notifications_.size(), 2u);
    EXPECT_EQ(backend().pending_callback_count(), 1u);

    // 结算单末片（SequenceNo=1，is_last）：按 SequenceNo 排序拼接并收尾到 Ready。
    ASSERT_TRUE(pump_one());  // settlement fragment seq=1 (is_last) @8800
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(session_->state_machine().status().progress_current, 10);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_EQ(backend().pending_callback_count(), 0u);
    EXPECT_EQ(notifications_.size(), 2u);
    for (const auto& note : notifications_) {
        EXPECT_EQ(note.level, dztrader::NotifyLevel::Info);
        EXPECT_FALSE(note.popup);
    }

    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 2);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions"
                         " WHERE date='20261009' AND instrument_id='IF2506'"),
              2);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions"
                         " WHERE date='20261009' AND instrument_id='rb2510'"),
              6);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT CAST(balance AS INTEGER) FROM trading_accounts"
                         " WHERE date='20261009'"),
              200000);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements"
                          " WHERE account_id='acc1' AND date='20261009'"),
              "line one\nline two\n");
    EXPECT_EQ(scalar_int("SELECT seq FROM settlement_statements"
                         " WHERE account_id='acc1' AND date='20261009'"),
              1);
    const std::string ext = scalar_text(
        "SELECT ext FROM settlement_statements WHERE account_id='acc1' AND date='20261009'");
    const nlohmann::json ext_json = nlohmann::json::parse(ext);
    EXPECT_EQ(ext_json.at("fragments").get<int>(), 2);
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), 2);
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"
                                " WHERE instrument_id='rb2510'"),
              1);

    const auto frames = read_frame_instruments();
    EXPECT_EQ(frames.positions.size(), 2u);
    EXPECT_EQ(frames.funds.size(), 2u);
    for (const auto& account : frames.funds) {
        EXPECT_EQ(account, "acc1");
    }
}

TEST_F(TdQueryChannelTest, ReversedPaginationClosesEarlyForAllQueryKinds) {
    // 多回调响应倒序交付：每类查询的原末片（is_last=true）最先到达。
    // 真实 on_rsp_qry_* 行为：
    // - 合约/持仓：is_last 提前收口并推进链，后续分片被丢弃（合约）/ 不再应用（持仓）；
    // - 资金：is_last 提前收尾并推进到结算单查询，剩余分片因在途 id 清零被丢弃；
    // - 结算单：首片（乱序后为原末片）is_last 即归档+Ready，后续片被丢弃。
    session_->set_sync_instruments(true);
    backend().instruments = {instrument_seed("IF2506", "CFFEX", 300),
                             instrument_seed("rb2510", "SHFE", 10)};
    backend().positions = {
        position_seed("IF2506", "CFFEX", THOST_FTDC_PD_Long, 2, 1, 1, 2.0 * 300.0 * 3900.0),
        position_seed("rb2510", "SHFE", THOST_FTDC_PD_Short, 6, 4, 2, 6.0 * 10.0 * 3500.0)};
    backend().trading_accounts = {account_seed(111000.0), account_seed(222000.0)};
    backend().settlement_fragments = {settlement_fragment_seed(2, "line two\n"),
                                      settlement_fragment_seed(1, "line one\n")};
    backend().push_step(FakeRequestKind::kQryInstrument, FakeStep::happy().reversed());
    backend().push_step(FakeRequestKind::kQryInvestorPosition, FakeStep::happy().reversed());
    backend().push_step(FakeRequestKind::kQryTradingAccount, FakeStep::happy().reversed());
    backend().push_step(FakeRequestKind::kQrySettlementInfo, FakeStep::happy().reversed());

    begin_login_from_connected();
    ASSERT_TRUE(pump_until([this] { return session_->is_ready(); }))
        << "reversed callbacks must still close the login chain";
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(session_->state_machine().status().progress_current, 10);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);

    // 合约：只有最先到达的 is_last 行（rb2510）进入合约表/市场库。
    ASSERT_EQ(notifications_.size(), 2u);
    EXPECT_EQ(notifications_[0].message, "账户 acc1 登录成功");
    EXPECT_NE(notifications_[1].message.find("查询到 1 个合约"), std::string::npos)
        << notifications_[1].message;
    // 结算单：is_last 先到即 Ready，剩余的原首片（SequenceNo=2）尚在待泵队列，泵出后被丢弃。
    ASSERT_EQ(backend().pending_callback_count(), 1u)
        << "the remaining non-last settlement fragment must still be queued";
    EXPECT_EQ(pump_all(), 1u);
    EXPECT_EQ(backend().pending_callback_count(), 0u);
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(notifications_.size(), 2u);

    flush_persist();
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), 1);
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"
                                " WHERE instrument_id='rb2510'"),
              1);
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"
                                " WHERE instrument_id='IF2506'"),
              0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT instrument_id FROM positions WHERE date='20261009'"), "rb2510");
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE date='20261009'"), 6);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT CAST(balance AS INTEGER) FROM trading_accounts"
                         " WHERE date='20261009'"),
              222000);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements"
                          " WHERE account_id='acc1' AND date='20261009'"),
              "line one\n");
    const std::string ext = scalar_text(
        "SELECT ext FROM settlement_statements WHERE account_id='acc1' AND date='20261009'");
    const nlohmann::json ext_json = nlohmann::json::parse(ext);
    EXPECT_EQ(ext_json.at("fragments").get<int>(), 1);

    const auto frames = read_frame_instruments();
    EXPECT_EQ(frames.positions.size(), 1u);
    if (!frames.positions.empty()) {
        EXPECT_EQ(frames.positions[0], "rb2510");
    }
    EXPECT_EQ(frames.funds.size(), 1u);
}

// ============================================================================
// 3. 发送返回码 -2/-3 与失败重发
// ============================================================================

TEST_F(TdQueryChannelTest, RuntimeFundRefreshSendFailuresBackOffThenSucceed) {
    session_->enter_ready_for_test();
    // -3 流控（FIFO 队列）：首笔失败退避，第二笔成功。
    backend().trading_account_query_return_codes = {-3, 0};
    ASSERT_TRUE(session_->request_fund_refresh());
    session_->pump_query_lane();
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    EXPECT_EQ(backend().trading_account_query_requests[0].clock_ms, 0);
    EXPECT_TRUE(notifications_.empty()) << "flow control is not a user-visible failure";
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0);

    // 退避边界：第 1 次失败等待 min_gap = 1100ms。
    advance_clock(1099);
    session_->pump_query_lane();
    EXPECT_EQ(backend().trading_account_query_requests.size(), 1u)
        << "the backoff window must hold before the retry moment";
    advance_clock(1);
    session_->pump_query_lane();
    ASSERT_EQ(backend().trading_account_query_requests.size(), 2u);
    const auto& requests = backend().trading_account_query_requests;
    EXPECT_EQ(requests[1].clock_ms, 1100);
    EXPECT_GE(requests[1].clock_ms - requests[0].clock_ms, 1100);
    ASSERT_EQ(backend().pending_callback_count(), 1u);
    ASSERT_TRUE(pump_one());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT CAST(balance AS INTEGER) FROM trading_accounts"
                         " WHERE date='20261009'"),
              100000);
    EXPECT_TRUE(notifications_.empty());

    // -2 未登录（标量）：再次置脏发送失败 -> 同样退避 -> 恢复后成功刷新余额。
    backend().trading_account_query_return_code = -2;
    backend().trading_accounts[0].balance = 222000.0;
    ASSERT_EQ(session_->state(), TdState::Ready);
    ASSERT_TRUE(session_->request_fund_refresh());
    session_->pump_query_lane();
    ASSERT_EQ(backend().trading_account_query_requests.size(), 3u);
    EXPECT_EQ(backend().trading_account_query_requests[2].clock_ms, 2200);
    EXPECT_TRUE(notifications_.empty());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT CAST(balance AS INTEGER) FROM trading_accounts"
                         " WHERE date='20261009'"),
              100000);

    backend().trading_account_query_return_code = 0;
    advance_clock(1099);
    session_->pump_query_lane();
    EXPECT_EQ(backend().trading_account_query_requests.size(), 3u);
    advance_clock(1);
    session_->pump_query_lane();
    ASSERT_EQ(backend().trading_account_query_requests.size(), 4u);
    EXPECT_EQ(backend().trading_account_query_requests[3].clock_ms, 3300);
    EXPECT_GE(backend().trading_account_query_requests[3].clock_ms -
                  backend().trading_account_query_requests[2].clock_ms,
              1100);
    ASSERT_TRUE(pump_one());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT CAST(balance AS INTEGER) FROM trading_accounts"
                         " WHERE date='20261009'"),
              222000);
    EXPECT_TRUE(notifications_.empty());
}

TEST_F(TdQueryChannelTest, RuntimeFundRefreshExhaustsRetriesNotifiesOnceAndRearms) {
    session_->enter_ready_for_test();
    backend().trading_account_query_return_codes = {-2, -2, -2, -2};
    ASSERT_TRUE(session_->request_fund_refresh());
    // 第 n 次失败退避 = min_gap * 2^(n-1)：1100 / 2200 / 4400ms；第 4 次失败耗尽预算。
    const std::vector<int64_t> backoffs{1100, 2200, 4400};
    for (std::size_t i = 0; i < backoffs.size(); ++i) {
        session_->pump_query_lane();
        ASSERT_EQ(backend().trading_account_query_requests.size(), i + 1)
            << "attempt " << (i + 1) << " must be sent";
        EXPECT_TRUE(notifications_.empty());
        advance_clock(backoffs[i]);
    }
    session_->pump_query_lane();
    ASSERT_EQ(backend().trading_account_query_requests.size(), 4u)
        << "the 4th failed attempt exhausts the retry budget";
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, dztrader::NotifyLevel::Error);
    EXPECT_FALSE(notifications_[0].popup) << "runtime refresh failure must not pop up";
    EXPECT_NE(notifications_[0].message.find("资金刷新失败"), std::string::npos)
        << notifications_[0].message;
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0);
    EXPECT_EQ(backend().pending_callback_count(), 0u);

    // 新事件重新武装：下一笔委托/成交事件置脏后可再次查询并成功落库。
    ASSERT_TRUE(session_->request_fund_refresh());
    session_->pump_query_lane();
    ASSERT_EQ(backend().trading_account_query_requests.size(), 5u);
    ASSERT_TRUE(pump_one());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(notifications_.size(), 1u) << "a successful retry must not notify again";
}

TEST_F(TdQueryChannelTest, InstrumentQueryFlowControlRetriesThenReachesReady) {
    backend().instrument_query_return_codes = {-3, 0};
    begin_loading_instruments();
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments)
        << "flow control must not move the login chain";
    EXPECT_TRUE(notifications_.empty()) << "flow control is not a user-visible failure";
    EXPECT_EQ(backend().pending_callback_count(), 0u) << "a rejected send yields no response";
    ASSERT_FALSE(timer_queue_.empty()) << "the 1.5s retry and load watchdog must be armed";
    EXPECT_LE(timer_queue_.next_timeout(), milliseconds(1500));

    // 既有 test seam 重触发同一发送点（等价 1.5s 重试到点；不等待真实 TimerQueue）。
    session_->request_instrument_query_for_test();
    ASSERT_EQ(backend().instrument_query_requests.size(), 2u);
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
    EXPECT_EQ(backend().pending_callback_count(), 1u);
    EXPECT_TRUE(notifications_.empty());

    // 未匹配任何在途 request_id 的 OnRspError 必须被忽略：状态 / 通知 / 待交付响应 /
    // 定时器 / 请求记录都不受影响（与在途合约查询的 request_id 不相等）。
    FakeCallback unmatched;
    unmatched.kind = FakeCallbackKind::kRspError;
    unmatched.request_id = 9999;
    unmatched.rsp_info = rsp_error_info(55, "unmatched error");
    backend().inject_callback(unmatched, milliseconds(0));
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_TRUE(notifications_.empty());
    EXPECT_EQ(backend().instrument_query_requests.size(), 2u);
    EXPECT_EQ(backend().pending_callback_count(), 1u)
        << "the in-flight instrument response must remain queued";
    EXPECT_TRUE(backend().position_query_requests.empty());
    ASSERT_FALSE(timer_queue_.empty()) << "the instrument load watchdog must remain armed";

    ASSERT_TRUE(pump_until([this] { return session_->is_ready(); }))
        << "the retried instrument query must drive the login chain to Ready";
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(session_->state_machine().status().progress_current, 10);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_TRUE(notifications_.empty());
    const auto& queries = backend().instrument_query_requests;
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    EXPECT_GE(backend().position_query_requests[0].clock_ms - queries[1].clock_ms, 1100)
        << "the pacer gap must be measured from the successful send";
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
}

TEST_F(TdQueryChannelTest, TradingAccountQueryFlowControlDegradesThroughWatchdogToReady) {
    backend().trading_account_query_return_codes = {-3};
    session_->set_trading_account_query_timeout_for_test(seconds(0));
    begin_loading_instruments();
    ASSERT_TRUE(pump_one());  // instrument response @1100 -> position sent @1100
    ASSERT_TRUE(pump_one());  // position response @2200 -> detail query @2200
    ASSERT_TRUE(pump_one());  // detail response @3300 -> account send rejected (-3)
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    EXPECT_EQ(backend().trading_account_query_requests[0].clock_ms, 3300);
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments)
        << "flow control must not move the login chain";
    EXPECT_TRUE(notifications_.empty());
    EXPECT_TRUE(backend().settlement_info_query_requests.empty());
    ASSERT_FALSE(timer_queue_.empty()) << "the retry and query watchdog must be armed";

    // 0 秒看门狗到点（真 TimerQueue::tick 执行排定的回调本身；1.5s 重试尚未到期）。
    timer_queue_.tick();
    EXPECT_EQ(session_->state(), TdState::QueryingSettlement)
        << "the account watchdog must degrade into the settlement query segment";
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    EXPECT_EQ(backend().settlement_info_query_requests[0].clock_ms, 3300);
    EXPECT_EQ(backend().pending_callback_count(), 1u);
    EXPECT_TRUE(notifications_.empty());

    ASSERT_TRUE(pump_one());  // settlement response @3300 -> Ready
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_TRUE(notifications_.empty());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0)
        << "a rejected account query must not write a fund row";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
}

TEST_F(TdQueryChannelTest, SettlementQueryFlowControlRetriesThenArchives) {
    backend().settlement_info_query_return_codes = {-3, 0};
    begin_loading_instruments();
    pump_until_state(TdState::QueryingSettlement);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    const int64_t first_clock = backend().settlement_info_query_requests[0].clock_ms;
    EXPECT_EQ(session_->state_machine().status().progress_current, 9);
    EXPECT_TRUE(notifications_.empty());
    ASSERT_FALSE(timer_queue_.empty()) << "the 1.5s retry and 10s watchdog must be armed";

    // 既有 test seam 重触发被 -3 拒绝的发送点（等价 1.5s 重试到点）。
    advance_clock(1500);
    session_->request_settlement_query_for_test();
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 2u);
    EXPECT_EQ(session_->state(), TdState::QueryingSettlement);
    EXPECT_EQ(backend().settlement_info_query_requests[1].clock_ms, first_clock + 1500);
    EXPECT_GE(backend().settlement_info_query_requests[1].clock_ms - first_clock, 1100);
    EXPECT_TRUE(notifications_.empty());
    ASSERT_EQ(backend().pending_callback_count(), 1u);

    ASSERT_TRUE(pump_one());
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_TRUE(notifications_.empty());
    flush_persist();
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
}

TEST_F(TdQueryChannelTest, SettlementQueryFlowControlBudgetExhaustionNotifiesWarnAndReadies) {
    // kSettlementQueryMaxFlowControlRetries = 2：前两次 -3 重试，第三次 -3 走非致命失败。
    backend().settlement_info_query_return_codes = {-3, -3, -3};
    begin_loading_instruments();
    pump_until_state(TdState::QueryingSettlement);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    EXPECT_TRUE(notifications_.empty());

    advance_clock(1500);
    session_->request_settlement_query_for_test();
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 2u);
    EXPECT_EQ(session_->state(), TdState::QueryingSettlement);
    EXPECT_TRUE(notifications_.empty());

    advance_clock(1500);
    session_->request_settlement_query_for_test();
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 3u);
    EXPECT_EQ(session_->state(), TdState::Ready)
        << "budget exhaustion is a non-fatal failure and must finish login";
    EXPECT_EQ(session_->state_machine().status().progress_current, 10);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, dztrader::NotifyLevel::Warn);
    EXPECT_FALSE(notifications_[0].popup);
    EXPECT_EQ(notifications_[0].message, "结算单查询失败，不影响登录");
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
}

// ============================================================================
// 4. OnRspError 按在途 request_id 路由
// ============================================================================

TEST_F(TdQueryChannelTest, OnRspErrorRoutesInstrumentQueryToFailedStage) {
    backend().push_step(FakeRequestKind::kQryInstrument,
                        FakeStep::rsp_error(7, "instrument query rejected"));
    begin_loading_instruments();
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    ASSERT_EQ(backend().pending_callback_count(), 1u);

    ASSERT_TRUE(pump_one());  // rsp_error @1100
    EXPECT_EQ(session_->state(), TdState::InstrumentsLoadFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 8);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "instruments_rejected");
    EXPECT_EQ(last_error->error_id, 7);
    EXPECT_NE(last_error->message.find("instrument query rejected"), std::string::npos)
        << last_error->message;
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_[0].popup);
    EXPECT_NE(notifications_[0].message.find("合约加载失败"), std::string::npos)
        << notifications_[0].message;
    EXPECT_NE(notifications_[0].message.find("柜台返回错误，错误码 7：instrument query rejected"),
              std::string::npos)
        << notifications_[0].message;
    EXPECT_TRUE(backend().position_query_requests.empty());
    EXPECT_TRUE(timer_queue_.empty());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions"), 0);
}

TEST_F(TdQueryChannelTest, OnRspErrorRoutesSettlementConfirmToFailedStage) {
    session_->advance_login_chain_for_test(TdState::LoggedIn);
    backend().push_step(FakeRequestKind::kSettlementConfirm,
                        FakeStep::rsp_error(9, "confirm rejected"));
    session_->request_settlement_confirm_for_test();
    ASSERT_EQ(session_->state(), TdState::Confirming);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
    ASSERT_EQ(backend().pending_callback_count(), 1u);

    ASSERT_TRUE(pump_one());  // rsp_error @1100
    EXPECT_EQ(session_->state(), TdState::SettlementConfirmFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 7);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "settlement_rejected");
    EXPECT_EQ(last_error->error_id, 9);
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_[0].popup);
    EXPECT_NE(notifications_[0].message.find("结算单确认失败"), std::string::npos)
        << notifications_[0].message;
    EXPECT_NE(notifications_[0].message.find("柜台返回错误，错误码 9：confirm rejected"),
              std::string::npos)
        << notifications_[0].message;
    EXPECT_TRUE(backend().instrument_query_requests.empty());
    EXPECT_TRUE(timer_queue_.empty()) << "the failed exit must cancel the confirm watchdog";
}

TEST_F(TdQueryChannelTest, OnRspErrorRoutesSettlementQueryToWarnAndReady) {
    backend().push_step(FakeRequestKind::kQrySettlementInfo,
                        FakeStep::rsp_error(11, "settlement rejected"));
    begin_loading_instruments();
    ASSERT_TRUE(
        pump_until([this] { return backend().settlement_info_query_requests.size() == 1; }));
    ASSERT_EQ(session_->state(), TdState::QueryingSettlement);
    ASSERT_EQ(backend().pending_callback_count(), 1u);
    EXPECT_TRUE(notifications_.empty());

    ASSERT_TRUE(pump_one());  // rsp_error @4400
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(session_->state_machine().status().progress_current, 10);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, dztrader::NotifyLevel::Warn);
    EXPECT_FALSE(notifications_[0].popup);
    EXPECT_EQ(notifications_[0].message, "结算单查询失败，不影响登录");
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
}

TEST_F(TdQueryChannelTest, OnRspErrorRoutesTradingAccountToDegradeAndReady) {
    backend().push_step(FakeRequestKind::kQryTradingAccount,
                        FakeStep::rsp_error(13, "account rejected"));
    begin_loading_instruments();
    ASSERT_TRUE(
        pump_until([this] { return backend().trading_account_query_requests.size() == 1; }));
    EXPECT_EQ(backend().trading_account_query_requests[0].clock_ms, 3300);
    ASSERT_EQ(session_->state(), TdState::LoadingInstruments);
    ASSERT_EQ(backend().pending_callback_count(), 1u);
    EXPECT_TRUE(notifications_.empty());

    ASSERT_TRUE(pump_one());  // rsp_error @4400 -> degrade to settlement query @4400
    EXPECT_EQ(session_->state(), TdState::QueryingSettlement)
        << "the account error must degrade into the settlement query segment";
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    EXPECT_EQ(backend().settlement_info_query_requests[0].clock_ms, 4400);
    EXPECT_EQ(backend().pending_callback_count(), 1u);
    EXPECT_TRUE(notifications_.empty());

    ASSERT_TRUE(pump_one());  // settlement response @4400 -> Ready
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_TRUE(notifications_.empty());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0)
        << "a failed account query must not write a fund row";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
}

TEST_F(TdQueryChannelTest, OnRspErrorRoutesPositionToRetryThenExhausts) {
    backend().push_step(FakeRequestKind::kQryInvestorPosition,
                        FakeStep::rsp_error(21, "position rejected"));
    begin_loading_instruments();
    ASSERT_TRUE(pump_one());  // instrument response @1100 -> position query @1100
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    ASSERT_EQ(backend().pending_callback_count(), 1u);
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
    EXPECT_TRUE(notifications_.empty());

    // 首次 OnRspError：只进入重试调度（预算内），不通知、不转失败态。
    ASSERT_TRUE(pump_one());  // rsp_error @2200
    ASSERT_EQ(backend().position_query_requests.size(), 1u);
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
    EXPECT_TRUE(notifications_.empty());
    ASSERT_FALSE(timer_queue_.empty()) << "the 3s retry timer must be armed";
    EXPECT_TRUE(backend().trading_account_query_requests.empty());

    // 用同一 request_id 重复投递持仓错误 is_last 回调，耗尽重试预算（3 次重试）。
    const int request_id = backend().position_query_requests.back().request_id;
    ASSERT_GT(request_id, 0);
    const auto error_callback = position_error_callback(request_id, 21, "position retry error");
    for (int i = 0; i < 2; ++i) {
        backend().inject_callback(error_callback, milliseconds(0));
        ASSERT_TRUE(pump_one());
        EXPECT_EQ(session_->state(), TdState::LoadingInstruments)
            << "retry " << (i + 1) << " stays within the retry budget";
        EXPECT_TRUE(notifications_.empty());
    }
    backend().inject_callback(error_callback, milliseconds(0));
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(session_->state(), TdState::PositionQueryFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 8);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "position_rejected");
    EXPECT_EQ(last_error->error_id, 21);
    EXPECT_NE(last_error->message.find("position retry error"), std::string::npos)
        << last_error->message;
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_[0].popup);
    EXPECT_NE(notifications_[0].message.find("持仓查询失败"), std::string::npos)
        << notifications_[0].message;
    EXPECT_NE(notifications_[0].message.find("position retry error"), std::string::npos)
        << notifications_[0].message;
    EXPECT_TRUE(backend().trading_account_query_requests.empty());
    EXPECT_TRUE(backend().settlement_info_query_requests.empty());
    EXPECT_TRUE(timer_queue_.empty()) << "exhaustion must leave no retry timer armed";
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions"), 0);
}

TEST_F(TdQueryChannelTest, OnRspErrorRoutesRuntimeFundRefreshToBackoff) {
    backend().push_step(FakeRequestKind::kQryTradingAccount,
                        FakeStep::rsp_error(31, "fund query rejected"));
    session_->enter_ready_for_test();
    ASSERT_TRUE(session_->request_fund_refresh());
    session_->pump_query_lane();
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().pending_callback_count(), 1u);
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0);

    // 首笔 OnRspError：必须路由到运行期失败分支（撤超时、进入退避、不写行）。
    ASSERT_TRUE(pump_one());  // rsp_error @1100
    EXPECT_EQ(backend().trading_account_query_requests.size(), 1u);
    EXPECT_TRUE(notifications_.empty());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0);
    ASSERT_FALSE(timer_queue_.empty()) << "the failure backoff wake must be armed";

    // 退避后第二笔成功：若 OnRspError 被忽略（在途悬挂），这里不会发出第二笔。
    advance_clock(1100);
    session_->pump_query_lane();
    ASSERT_EQ(backend().trading_account_query_requests.size(), 2u)
        << "the runtime failure branch must have released the in-flight query";
    EXPECT_EQ(backend().trading_account_query_requests[1].clock_ms, 2200);
    EXPECT_GE(backend().trading_account_query_requests[1].clock_ms -
                  backend().trading_account_query_requests[0].clock_ms,
              1100);
    ASSERT_EQ(backend().pending_callback_count(), 1u);
    ASSERT_TRUE(pump_one());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT CAST(balance AS INTEGER) FROM trading_accounts"
                         " WHERE date='20261009'"),
              100000);
    EXPECT_TRUE(notifications_.empty());
}

// ============================================================================
// 5. 超时与失败重发 / 迟到响应
// ============================================================================

TEST_F(TdQueryChannelTest, RuntimeFundQueryTimeoutEntersBackoffAndRetries) {
    backend().push_step(FakeRequestKind::kQryTradingAccount, FakeStep::timeout());
    session_->enter_ready_for_test();
    ASSERT_TRUE(session_->request_fund_refresh());
    session_->pump_query_lane();
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    EXPECT_EQ(backend().pending_callback_count(), 0u) << "timeout step yields no response";

    // 响应丢失 -> 10s 超时收口（测试注入同一收口逻辑，不 sleep）：不写行、进入退避。
    session_->expire_runtime_query_timeout_for_test();
    EXPECT_EQ(backend().trading_account_query_requests.size(), 1u);
    EXPECT_TRUE(notifications_.empty());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0);
    ASSERT_FALSE(timer_queue_.empty()) << "the failure backoff wake must be armed";

    advance_clock(1100);
    session_->pump_query_lane();
    ASSERT_EQ(backend().trading_account_query_requests.size(), 2u)
        << "timeout must not stop the runtime query channel";
    const auto& requests = backend().trading_account_query_requests;
    EXPECT_EQ(requests[1].clock_ms, 1100);
    EXPECT_GE(requests[1].clock_ms - requests[0].clock_ms, 1100);
    ASSERT_EQ(backend().pending_callback_count(), 1u);
    ASSERT_TRUE(pump_one());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT CAST(balance AS INTEGER) FROM trading_accounts"
                         " WHERE date='20261009'"),
              100000);
    EXPECT_TRUE(notifications_.empty());
}

TEST_F(TdQueryChannelTest, SettlementQueryWatchdogTimeoutAndLateResponseIgnored) {
    session_->set_settlement_query_timeout_for_test(seconds(0));
    // 响应排入队列但迟到（5s 后到期）：看门狗先收尾，迟到响应随后到达必须被忽略。
    backend().push_step(FakeRequestKind::kQrySettlementInfo,
                        FakeStep::happy().with_delay(milliseconds(5000)));
    begin_loading_instruments();
    pump_until_state(TdState::QueryingSettlement);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    ASSERT_EQ(backend().pending_callback_count(), 1u)
        << "the late settlement response must be queued";
    EXPECT_TRUE(notifications_.empty());
    ASSERT_FALSE(timer_queue_.empty()) << "the 0s settlement watchdog must be armed";

    timer_queue_.tick();  // 看门狗到点
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(session_->state_machine().status().progress_current, 10);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, dztrader::NotifyLevel::Warn);
    EXPECT_FALSE(notifications_[0].popup);
    EXPECT_EQ(notifications_[0].message, "结算单查询失败，不影响登录");
    expect_ready_transfer_serial_wake_armed();
    EXPECT_EQ(backend().pending_callback_count(), 1u);
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements"), 0);

    // 泵出迟到响应：request_id 已清零 -> 被忽略（无归档、无二次通知、状态仍 Ready）。
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(session_->state_machine().status().progress_current, 10);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_EQ(notifications_.size(), 1u) << "a late response must not emit a second warning";
    EXPECT_EQ(backend().pending_callback_count(), 0u);
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
}

TEST_F(TdQueryChannelTest, SettlementQueryWatchdogTimeoutNotifiesWarnAndReadies) {
    session_->set_settlement_query_timeout_for_test(seconds(0));
    backend().push_step(FakeRequestKind::kQrySettlementInfo, FakeStep::timeout());
    begin_loading_instruments();
    pump_until_state(TdState::QueryingSettlement);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    EXPECT_EQ(session_->state_machine().status().progress_current, 9);
    EXPECT_EQ(backend().pending_callback_count(), 0u) << "timeout step yields no response";
    EXPECT_TRUE(notifications_.empty());
    ASSERT_FALSE(timer_queue_.empty()) << "the 0s settlement watchdog must be armed";

    timer_queue_.tick();  // 看门狗到点
    EXPECT_EQ(session_->state(), TdState::Ready)
        << "a settlement query timeout must not block login readiness";
    EXPECT_EQ(session_->state_machine().status().progress_current, 10);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, dztrader::NotifyLevel::Warn);
    EXPECT_FALSE(notifications_[0].popup);
    EXPECT_EQ(notifications_[0].message, "结算单查询失败，不影响登录");
    expect_ready_transfer_serial_wake_armed();
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
}

TEST_F(TdQueryChannelTest, InstrumentLoadWatchdogTimeoutNotifiesAndFails) {
    session_->set_instruments_load_timeout_for_test(seconds(0));
    backend().push_step(FakeRequestKind::kQryInstrument, FakeStep::timeout());
    begin_loading_instruments();
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
    EXPECT_EQ(backend().pending_callback_count(), 0u);
    EXPECT_TRUE(notifications_.empty());
    ASSERT_FALSE(timer_queue_.empty()) << "the 0s instruments watchdog must be armed";

    timer_queue_.tick();
    EXPECT_EQ(session_->state(), TdState::InstrumentsLoadFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 8);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "instruments_timeout");
    EXPECT_EQ(last_error->error_id, 0);
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_[0].popup);
    EXPECT_NE(notifications_[0].message.find("合约加载超时"), std::string::npos)
        << notifications_[0].message;
    EXPECT_NE(notifications_[0].message.find("查询 0 秒未收到最后一批响应"), std::string::npos)
        << notifications_[0].message;
    EXPECT_TRUE(backend().position_query_requests.empty());
    EXPECT_TRUE(timer_queue_.empty());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions"), 0);
}

TEST_F(TdQueryChannelTest, TradingAccountQueryWatchdogTimeoutDegradesToSettlementAndReady) {
    session_->set_trading_account_query_timeout_for_test(seconds(0));
    backend().push_step(FakeRequestKind::kQryTradingAccount, FakeStep::timeout());
    begin_loading_instruments();
    ASSERT_TRUE(pump_one());  // instrument response @1100 -> position sent @1100
    ASSERT_TRUE(pump_one());  // position response @2200 -> detail query @2200
    ASSERT_TRUE(pump_one());  // detail response @3300 -> account query @3300 (no response)
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
    ASSERT_EQ(backend().trading_account_query_requests[0].clock_ms, 3300);
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments);
    EXPECT_EQ(backend().pending_callback_count(), 0u);
    EXPECT_TRUE(notifications_.empty());
    ASSERT_FALSE(timer_queue_.empty()) << "the 0s account watchdog must be armed";

    // 账户查询已成功发出（pacer 记了发送时刻 3300）；推进虚拟时钟越过最小间隔，
    // 看门狗降级发起的结算单查询才不会被 pacer 再 defer。
    advance_clock(1100);
    timer_queue_.tick();
    EXPECT_EQ(session_->state(), TdState::QueryingSettlement)
        << "the account timeout must degrade into the settlement query segment";
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    EXPECT_EQ(backend().settlement_info_query_requests[0].clock_ms, 4400);
    EXPECT_EQ(backend().pending_callback_count(), 1u);
    EXPECT_TRUE(notifications_.empty());

    ASSERT_TRUE(pump_one());  // settlement response @4400 -> Ready
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_TRUE(notifications_.empty());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0)
        << "a timed-out account query must not write a fund row";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "settlement\n");
}

// ============================================================================
// 6. 转账流水查询通道（#933）
// ============================================================================

TEST_F(TdQueryChannelTest, ReadyFirstQuerySendsTransferSerialOnceAndEmptyResultSucceeds) {
    backend().transfer_serials.clear();  // 空种子 = 空结果成功
    login_to_ready_production();
    const std::size_t notify_baseline = notifications_.size();
    EXPECT_TRUE(backend().transfer_serial_query_requests.empty())
        << "Ready flip only marks dirty and arms the lane wake";
    ASSERT_FALSE(timer_queue_.empty()) << "Ready flip must arm the transfer serial lane wake";

    // 经真 TimerQueue::tick 触发 Ready 首查（生产由主循环 tick 驱动）。
    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 1u);
    const auto& req = backend().transfer_serial_query_requests[0];
    EXPECT_STREQ(req.field.AccountID, "acc1");
    EXPECT_STREQ(req.field.BrokerID, "")
        << "broker_id_ is only assigned by open(); TestHarness never opens";
    EXPECT_STREQ(req.field.BankID, "") << "no bank filter";
    EXPECT_STREQ(req.field.CurrencyID, "") << "no currency filter";
    EXPECT_EQ(req.clock_ms, 8800);
    ASSERT_EQ(backend().pending_callback_count(), 1u)
        << "empty seed yields one null+is_last callback";

    // 空结果成功：不写行、不通知、状态仍 Ready。
    ASSERT_TRUE(pump_one());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 0);
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(notifications_.size(), notify_baseline);
    EXPECT_EQ(backend().pending_callback_count(), 0u);

    // 不轮询：推进时钟并 tick 不再额外查询。
    advance_clock(30000);
    timer_queue_.tick();
    session_->pump_query_lane();
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), 1u)
        << "transfer serial query must not poll periodically";
}

TEST_F(TdQueryChannelTest, TransferSerialFragmentsUpsertRowsAndRequeryUpdatesStatus) {
    backend().transfer_serials = {serial_seed(11, "202001", "BS11", 101, 1000.0, "09:30:00", '1'),
                                  serial_seed(12, "202002", "BS12", 102, 2000.5, "09:30:00", '1')};
    login_to_ready_production();
    const std::size_t notify_baseline = notifications_.size();

    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 1u);
    ASSERT_EQ(backend().pending_callback_count(), 2u) << "one callback per seeded row";

    // 第 1 片（非末片）：该行已入队落库，但通道不提前收口（第二片仍挂起）。
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(backend().pending_callback_count(), 1u);
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 1);
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), 1u);

    // 第 2 片（is_last）：收口，两行齐。
    ASSERT_TRUE(pump_one());
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 2);
    EXPECT_EQ(scalar_text("SELECT account_id FROM transfer_serials ORDER BY serial_key LIMIT 1"),
              "acc1");
    EXPECT_EQ(scalar_text("SELECT date FROM transfer_serials ORDER BY serial_key LIMIT 1"),
              "20261009");
    EXPECT_EQ(scalar_int("SELECT time FROM transfer_serials"
                         " WHERE serial_key='202001|11|BS11|101'"),
              9 * 3600 + 30 * 60);
    EXPECT_EQ(scalar_text("SELECT direction FROM transfer_serials"
                          " WHERE serial_key='202001|11|BS11|101'"),
              "in");
    EXPECT_EQ(scalar_text("SELECT direction FROM transfer_serials"
                          " WHERE serial_key='202002|12|BS12|102'"),
              "out");
    EXPECT_DOUBLE_EQ(scalar_double("SELECT amount FROM transfer_serials"
                                   " WHERE serial_key='202001|11|BS11|101'"),
                     1000.0);
    EXPECT_EQ(scalar_text("SELECT status FROM transfer_serials"
                          " WHERE serial_key='202001|11|BS11|101'"),
              "valid");
    EXPECT_EQ(scalar_text("SELECT gateway FROM transfer_serials"
                          " WHERE serial_key='202001|11|BS11|101'"),
              "dztd_test");
    const nlohmann::json ext = nlohmann::json::parse(
        scalar_text("SELECT ext FROM transfer_serials WHERE serial_key='202001|11|BS11|101'"));
    EXPECT_EQ(ext.at("plate_serial").get<int>(), 11);
    EXPECT_EQ(ext.at("bank_serial").get<std::string>(), "BS11");
    EXPECT_EQ(ext.at("availability_flag").get<std::string>(), "1");
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(notifications_.size(), notify_baseline);

    // 冲正/状态变化：改种子（AvailabilityFlag='2'、金额与时间变化），经本端出入金成功 RSP 置脏。
    backend().transfer_serials[0].availability_flag = '2';
    backend().transfer_serials[0].trade_amount = 1500.0;
    backend().transfer_serials[0].trade_time = "09:31:00";
    send_transfer_rsp_success(1);
    ASSERT_TRUE(pump_one());  // OnRsp success -> mark TransferSerial dirty
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), 1u)
        << "dirty is scheduled on the lane wake, not sent inline";
    ASSERT_FALSE(timer_queue_.empty());
    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 2u);
    EXPECT_EQ(backend().transfer_serial_query_requests[1].clock_ms, 9900);
    ASSERT_EQ(backend().pending_callback_count(), 2u);
    ASSERT_TRUE(pump_one());
    ASSERT_TRUE(pump_one());
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 2)
        << "re-query must upsert, not append";
    EXPECT_EQ(scalar_text("SELECT status FROM transfer_serials"
                          " WHERE serial_key='202001|11|BS11|101'"),
              "reversed");
    EXPECT_DOUBLE_EQ(scalar_double("SELECT amount FROM transfer_serials"
                                   " WHERE serial_key='202001|11|BS11|101'"),
                     1500.0);
    EXPECT_EQ(scalar_int("SELECT time FROM transfer_serials"
                         " WHERE serial_key='202001|11|BS11|101'"),
              9 * 3600 + 31 * 60);
    const nlohmann::json ext2 = nlohmann::json::parse(
        scalar_text("SELECT ext FROM transfer_serials WHERE serial_key='202001|11|BS11|101'"));
    EXPECT_EQ(ext2.at("availability_flag").get<std::string>(), "2");
    EXPECT_EQ(session_->state(), TdState::Ready);
}

TEST_F(TdQueryChannelTest, TransferEventsCoalesceDirtyAndDuplicateOrLateEventsDoNotRequery) {
    backend().transfer_serials.clear();
    login_to_ready_production();
    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 1u);
    ASSERT_TRUE(pump_one());  // 空结果收口
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 0);

    // 同窗口两个已接受 RSP 事件：合并为一次转账流水查询（不逐事件发）。
    send_transfer_rsp_success(1, 100.0);
    send_transfer_rsp_success(2, 200.0);
    ASSERT_TRUE(pump_one());
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), 1u)
        << "two events before the lane wake must coalesce";
    ASSERT_FALSE(timer_queue_.empty());
    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 2u);
    EXPECT_EQ(backend().transfer_serial_query_requests[1].clock_ms, 9900);
    ASSERT_EQ(backend().pending_callback_count(), 1u);

    // 在途期间再来一个已接受事件：只置脏不并发发送；响应收口后补一笔。
    send_transfer_rsp_success(3, 300.0);
    ASSERT_TRUE(pump_one());  // RSP -> dirty while in-flight
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), 2u)
        << "in-flight transfer serial query must block a second send";
    session_->pump_query_lane();
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), 2u);
    ASSERT_TRUE(pump_one());  // 转账流水响应收口
    ASSERT_FALSE(timer_queue_.empty()) << "pending dirty must arm the follow-up wake";
    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 3u);
    ASSERT_TRUE(pump_one());  // 补查响应收口
    flush_persist();

    // 迟到/未匹配 RSP（request_id 不在在途表）不置脏、不触发查询。
    FakeCallback late_rsp;
    late_rsp.kind = FakeCallbackKind::kRspFromBankToFuture;
    late_rsp.request_id = 99999;
    late_rsp.is_last = true;
    late_rsp.req_transfer = CThostFtdcReqTransferField{};
    std::strcpy(late_rsp.req_transfer->TradeCode, "202001");
    backend().inject_callback(late_rsp, milliseconds(0));
    ASSERT_TRUE(pump_one());
    timer_queue_.tick();
    session_->pump_query_lane();
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), 3u)
        << "unmatched/late RSP must not mark dirty";

    // 重复 RTN（同业务键第二次）：第一次接受置脏，第二次去重丢弃；各自只触发一次补查。
    CThostFtdcRspTransferField rtn{};
    std::strcpy(rtn.TradeCode, "202001");
    std::strcpy(rtn.BankID, "1");
    std::strcpy(rtn.BankAccount, "6222020200112233");
    std::strcpy(rtn.AccountID, "acc1");
    std::strcpy(rtn.CurrencyID, "CNY");
    rtn.CustType = THOST_FTDC_CT_Person;
    rtn.TradeAmount = 1000.0;
    rtn.RequestID = 0;
    rtn.ErrorID = 0;
    rtn.TransferStatus = '\0';
    std::strcpy(rtn.TradeTime, "09:30:00");
    const std::size_t account_before = backend().trading_account_query_requests.size();
    const std::size_t serial_before = backend().transfer_serial_query_requests.size();
    backend().inject_rtn_from_bank_to_future(rtn, milliseconds(0));
    backend().inject_rtn_from_bank_to_future(rtn, milliseconds(0));
    ASSERT_TRUE(pump_one());  // RTN #1 接受：置脏资金刷新 + 转账流水
    ASSERT_TRUE(pump_one());  // RTN #2 去重丢弃
    // 资金刷新（枚举序 0）先发，响应收口后再发转账流水（枚举序 1）。
    timer_queue_.tick();
    ASSERT_EQ(backend().trading_account_query_requests.size(), account_before + 1);
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), serial_before);
    ASSERT_TRUE(pump_one());  // 资金响应收口
    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), serial_before + 1);
    ASSERT_TRUE(pump_one());  // 转账流水响应收口
    timer_queue_.tick();
    session_->pump_query_lane();
    EXPECT_EQ(backend().trading_account_query_requests.size(), account_before + 1)
        << "duplicate RTN must not cause a second fund refresh";
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), serial_before + 1)
        << "duplicate RTN must not cause a second transfer serial query";
    EXPECT_EQ(session_->state(), TdState::Ready);
}

TEST_F(TdQueryChannelTest, TransferSerialFailureBackoffExhaustsAndNotifiesRateLimited) {
    // 两轮耗尽共 8 次发送失败（每轮 4 次：初始 + 3 次重试）。
    backend().transfer_serial_query_return_codes = {-2, -2, -2, -2, -2, -2, -2, -2};
    login_to_ready_production();
    const std::size_t notify_baseline = notifications_.size();

    // 第 n 次失败退避 = min_gap * 2^(n-1)：1100 / 2200 / 4400ms；第 4 次失败耗尽预算。
    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 1u);
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(notifications_.size(), notify_baseline);
    const std::vector<int64_t> backoffs{1100, 2200, 4400};
    for (std::size_t i = 0; i < backoffs.size(); ++i) {
        advance_clock(backoffs[i]);
        session_->pump_query_lane();
        ASSERT_EQ(backend().transfer_serial_query_requests.size(), i + 2)
            << "attempt " << (i + 2) << " must be sent after backoff";
        if (i < backoffs.size() - 1) {
            EXPECT_EQ(notifications_.size(), notify_baseline);
        }
    }
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 4u);
    ASSERT_EQ(notifications_.size(), notify_baseline + 1);
    const auto& note = notifications_.back();
    EXPECT_EQ(note.level, dztrader::NotifyLevel::Error);
    EXPECT_FALSE(note.popup);
    EXPECT_EQ(note.message,
              "转账流水查询失败：柜台查询连续失败，本轮查询暂停；下一笔出入金事件会再次触发，"
              "持续失败请检查柜台连接。");
    EXPECT_EQ(session_->state(), TdState::Ready) << "exhaustion must not change account state";
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 0);

    // 耗尽后不再自动重查。
    advance_clock(10000);
    timer_queue_.tick();
    session_->pump_query_lane();
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), 4u)
        << "exhausted budget must stop automatic retries";

    // 下一笔出入金事件重新置脏（重新武装）：再次 4 次失败耗尽，5 分钟限频窗口内不重复通知。
    send_transfer_rsp_success(9, 500.0);
    ASSERT_TRUE(pump_one());
    ASSERT_FALSE(timer_queue_.empty());
    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 5u);
    for (const int64_t backoff : backoffs) {
        advance_clock(backoff);
        session_->pump_query_lane();
    }
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 8u);
    EXPECT_EQ(notifications_.size(), notify_baseline + 1)
        << "second exhaustion inside the 300s window must be rate limited";
    EXPECT_EQ(session_->state(), TdState::Ready);
}

TEST_F(TdQueryChannelTest, TransferSerialQueryTimeoutEntersBackoffAndRetries) {
    backend().push_step(FakeRequestKind::kQryTransferSerial, FakeStep::timeout());
    login_to_ready_production();
    const std::size_t notify_baseline = notifications_.size();

    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 1u);
    EXPECT_EQ(backend().pending_callback_count(), 0u) << "timeout step yields no response";
    EXPECT_EQ(session_->state(), TdState::Ready);

    // 响应丢失 -> 10s 超时收口（测试注入同一收口逻辑，不 sleep）：进入退避，不改状态。
    session_->expire_transfer_serial_query_timeout_for_test();
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), 1u);
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_EQ(notifications_.size(), notify_baseline);

    advance_clock(1100);
    session_->pump_query_lane();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 2u)
        << "timeout must not stop the transfer serial query channel";
    const auto& requests = backend().transfer_serial_query_requests;
    EXPECT_EQ(requests[1].clock_ms, 9900);
    EXPECT_GE(requests[1].clock_ms - requests[0].clock_ms, 1100);
    ASSERT_EQ(backend().pending_callback_count(), 1u);
    ASSERT_TRUE(pump_one());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 0);
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(notifications_.size(), notify_baseline);
}

TEST_F(TdQueryChannelTest, TransferSerialBusinessErrorBacksOffThenRetries) {
    backend().push_step(FakeRequestKind::kQryTransferSerial,
                        FakeStep::reject(41, "serial query rejected"));
    login_to_ready_production();
    const std::size_t notify_baseline = notifications_.size();

    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 1u);
    ASSERT_EQ(backend().pending_callback_count(), 1u);
    // 业务错误（OnRspQryTransferSerial 携带 ErrorID != 0）：不写行、进入退避、不改状态。
    ASSERT_TRUE(pump_one());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 0);
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(notifications_.size(), notify_baseline);

    advance_clock(1100);
    session_->pump_query_lane();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 2u);
    ASSERT_EQ(backend().pending_callback_count(), 1u);
    ASSERT_TRUE(pump_one());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 0);
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(notifications_.size(), notify_baseline);
}

TEST_F(TdQueryChannelTest, OnRspErrorRoutesRuntimeTransferSerialToBackoff) {
    backend().push_step(FakeRequestKind::kQryTransferSerial,
                        FakeStep::rsp_error(31, "serial query rejected"));
    login_to_ready_production();
    const std::size_t notify_baseline = notifications_.size();

    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 1u);
    ASSERT_EQ(backend().pending_callback_count(), 1u);
    // OnRspError 按在途 request_id 路由到 TransferSerial：释放通道、进入退避、不改状态。
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_EQ(notifications_.size(), notify_baseline);
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 0);

    advance_clock(1100);
    session_->pump_query_lane();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 2u)
        << "OnRspError must have released the in-flight transfer serial query";
    const auto& requests = backend().transfer_serial_query_requests;
    EXPECT_EQ(requests[1].clock_ms, 11000);
    EXPECT_GE(requests[1].clock_ms - requests[0].clock_ms, 1100);
    ASSERT_EQ(backend().pending_callback_count(), 1u);
    ASSERT_TRUE(pump_one());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 0);
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(notifications_.size(), notify_baseline);
}

TEST_F(TdQueryChannelTest, TransferSerialAndFundRefreshShareChannelInEnumOrder) {
    backend().transfer_serials.clear();
    login_to_ready_production();
    // Ready 首查已置脏转账流水；再置脏运行期资金刷新 → 两种同时待查。
    ASSERT_TRUE(session_->request_fund_refresh());
    const std::size_t account_before = backend().trading_account_query_requests.size();
    timer_queue_.tick();
    // 枚举序：TradingAccount(0) 先于 TransferSerial(1)，且同一时刻只发 1 笔。
    ASSERT_EQ(backend().trading_account_query_requests.size(), account_before + 1u);
    EXPECT_EQ(backend().trading_account_query_requests.back().clock_ms, 8800);
    EXPECT_TRUE(backend().transfer_serial_query_requests.empty())
        << "an in-flight fund query must block the transfer serial send";
    ASSERT_EQ(backend().pending_callback_count(), 1u);

    // 资金响应收口 -> lane 唤醒 -> 才发转账流水查询。
    ASSERT_TRUE(pump_one());
    ASSERT_FALSE(timer_queue_.empty());
    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 1u);
    EXPECT_EQ(backend().transfer_serial_query_requests[0].clock_ms, 9900);
    ASSERT_EQ(backend().pending_callback_count(), 1u);
    ASSERT_TRUE(pump_one());
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 0);
    EXPECT_EQ(session_->state(), TdState::Ready);
}

TEST_F(TdQueryChannelTest, TransferFailureRspAndErrRtnEventsTriggerCoalescedRequery) {
    backend().transfer_serials.clear();
    login_to_ready_production();
    // 先让 Ready 首查的转账流水空结果收口。
    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 1u);
    ASSERT_TRUE(pump_one());
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 0);
    ASSERT_EQ(backend().pending_callback_count(), 0u);

    // 1) 失败 RSP（ErrorID != 0，命中在途 nRequestID）：失败结果被接受后置脏资金刷新 +
    //    转账流水（枚举序：资金刷新先发、转账流水后发），不内联发查询。
    const std::size_t notify_after_ready = notifications_.size();
    const SentTransfer deposit = send_transfer_in_flight(1, "202001", 1000.0);
    ASSERT_GT(deposit.ctp_request_id, 0);
    FakeCallback rsp_failure;
    rsp_failure.kind = FakeCallbackKind::kRspFromBankToFuture;
    rsp_failure.request_id = deposit.ctp_request_id;
    rsp_failure.is_last = true;
    rsp_failure.req_transfer = deposit.field;
    rsp_failure.rsp_info = rsp_error_info(51, "transfer rejected");
    backend().inject_callback(rsp_failure, milliseconds(0));
    ASSERT_TRUE(pump_one());  // OnRsp 失败结果被接受
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), 1u)
        << "failure RSP must only mark dirty, not send inline";
    EXPECT_EQ(notifications_.size(), notify_after_ready + 1u)
        << "failure RSP emits one popup=false error notification";
    EXPECT_EQ(session_->state(), TdState::Ready);
    const std::size_t account_before = backend().trading_account_query_requests.size();
    timer_queue_.tick();
    ASSERT_EQ(backend().trading_account_query_requests.size(), account_before + 1u)
        << "enum order: fund refresh (0) goes before transfer serial (1)";
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), 1u);
    ASSERT_TRUE(pump_one());  // 资金查询收口
    ASSERT_FALSE(timer_queue_.empty());
    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 2u)
        << "failure RSP acceptance must trigger a transfer serial re-query";
    ASSERT_TRUE(pump_one());  // 转账流水空结果收口
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    flush_persist();

    // 2) OnErrRtn（异步错误回报，回显请求字段命中在途）：同样置脏资金刷新 + 转账流水。
    const SentTransfer err_deposit = send_transfer_in_flight(2, "202001", 500.0);
    ASSERT_GT(err_deposit.ctp_request_id, 0);
    backend().inject_err_rtn_bank_to_future(err_deposit.field,
                                            rsp_error_info(52, "err rtn rejected"));
    ASSERT_TRUE(pump_one());  // OnErrRtn 被接受
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), 2u)
        << "error RTN must only mark dirty, not send inline";
    EXPECT_EQ(notifications_.size(), notify_after_ready + 2u)
        << "error RTN emits one popup=false error notification";
    EXPECT_EQ(session_->state(), TdState::Ready);
    const std::size_t account_before_err = backend().trading_account_query_requests.size();
    timer_queue_.tick();
    ASSERT_EQ(backend().trading_account_query_requests.size(), account_before_err + 1u);
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), 2u);
    ASSERT_TRUE(pump_one());  // 资金查询收口
    ASSERT_FALSE(timer_queue_.empty());
    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 3u)
        << "error RTN acceptance must trigger a transfer serial re-query";
    ASSERT_TRUE(pump_one());  // 转账流水空结果收口
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    flush_persist();
}

TEST_F(TdQueryChannelTest, TransferSerialInvalidRowsAreSkippedWhileQuerySucceeds) {
    backend().transfer_serials = {serial_seed(21, "202001", "BS21", 121, 1000.0, "09:30:00", '1'),
                                  serial_seed(22, "202001", "BS22", 122, 200.0, "09:31:00", '1'),
                                  serial_seed(23, "202002", "BS23", 123, 300.0, "09:32:00", '2')};
    // 第 2 行坏日期（TradingDay / TradeDate 均空）→ to_transfer_serial_record 返回 nullopt。
    backend().transfer_serials[1].trading_day.clear();
    backend().transfer_serials[1].trade_date.clear();
    // 第 3 行非有限金额（NaN）→ nullopt。
    backend().transfer_serials[2].trade_amount = std::numeric_limits<double>::quiet_NaN();

    login_to_ready_production();
    const std::size_t notify_baseline = notifications_.size();
    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 1u);
    ASSERT_EQ(backend().pending_callback_count(), 3u) << "one callback per seeded row";
    ASSERT_TRUE(pump_one());
    ASSERT_TRUE(pump_one());
    ASSERT_TRUE(pump_one());
    flush_persist();

    // 仅有效行落库（坏日期 / 非有限金额行跳过），查询整体成功、无通知、无失败态。
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 1);
    EXPECT_EQ(scalar_text("SELECT serial_key FROM transfer_serials"), "202001|21|BS21|121");
    EXPECT_EQ(scalar_text("SELECT account_id FROM transfer_serials"), "acc1");
    EXPECT_EQ(scalar_text("SELECT date FROM transfer_serials"), "20261009");
    EXPECT_EQ(scalar_int("SELECT time FROM transfer_serials"), 9 * 3600 + 30 * 60);
    EXPECT_EQ(scalar_text("SELECT direction FROM transfer_serials"), "in");
    EXPECT_DOUBLE_EQ(scalar_double("SELECT amount FROM transfer_serials"), 1000.0);
    EXPECT_EQ(scalar_text("SELECT status FROM transfer_serials"), "valid");
    EXPECT_EQ(notifications_.size(), notify_baseline)
        << "skipping bad rows must not raise any user-visible notification";
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_EQ(backend().pending_callback_count(), 0u);
    EXPECT_TRUE(timer_queue_.empty())
        << "successful query must not leave retry/backoff timers armed";

    // 跳过坏行不触发重试/退避/重查：推进时钟并再次驱动 lane 仍只有首查这一笔。
    advance_clock(5000);
    timer_queue_.tick();
    session_->pump_query_lane();
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), 1u);
    EXPECT_TRUE(timer_queue_.empty());
}

// ============================================================================
// 7. 银行发起/冲正 10 回调事件源（#936）
// ============================================================================

TEST_F(TdQueryChannelTest, BankEventsCoalesceFundRefreshAndTransferRequery) {
    backend().transfer_serials = {serial_seed(31, "202001", "BS31", 131, 1000.0, "09:30:00", '1')};
    login_to_ready_production();
    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 1u);
    ASSERT_TRUE(pump_one());
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 1);
    ASSERT_EQ(scalar_text("SELECT status FROM transfer_serials"
                          " WHERE serial_key='202001|31|BS31|131'"),
              "valid");
    const std::size_t notify_baseline = notifications_.size();
    const std::size_t account_before = backend().trading_account_query_requests.size();
    const std::size_t serial_before = backend().transfer_serial_query_requests.size();
    ASSERT_EQ(serial_before, 1u);

    // 同一窗口 4 类事件：银行发起两方向 + 冲正结果 + 手工冲正错误。
    backend().inject_rtn_from_bank_to_future_by_bank(
        bank_transfer_event_field(41, "202001", 1000.0), milliseconds(0));
    backend().inject_rtn_from_future_to_bank_by_bank(
        bank_transfer_event_field(42, "202002", 200.0, THOST_FTDC_TRFS_Normal, "10:10:01"),
        milliseconds(0));
    backend().inject_rtn_repeal_from_bank_to_future_by_bank(
        bank_repeal_event_field(51, "202001", 50.0), milliseconds(0));
    backend().inject_err_rtn_repeal_future_to_bank_by_future_manual(
        bank_manual_repeal_req_field(61, "202002", 60.0), rsp_error_info(33, "manual rejected"),
        milliseconds(0));
    ASSERT_TRUE(pump_one());
    ASSERT_TRUE(pump_one());
    ASSERT_TRUE(pump_one());
    ASSERT_TRUE(pump_one());
    ASSERT_EQ(notifications_.size(), notify_baseline + 4u);
    EXPECT_EQ(notifications_[notify_baseline].level, dztrader::NotifyLevel::Info);
    EXPECT_EQ(notifications_[notify_baseline].message, "交易账户 acc1 银行发起入金 1000.00 元成功");
    EXPECT_EQ(notifications_[notify_baseline + 1u].level, dztrader::NotifyLevel::Info);
    EXPECT_EQ(notifications_[notify_baseline + 1u].message,
              "交易账户 acc1 银行发起出金 200.00 元成功");
    EXPECT_EQ(notifications_[notify_baseline + 2u].level, dztrader::NotifyLevel::Warn);
    EXPECT_EQ(notifications_[notify_baseline + 2u].message, "交易账户 acc1 入金 50.00 元已被冲正");
    EXPECT_EQ(notifications_[notify_baseline + 3u].level, dztrader::NotifyLevel::Error);
    EXPECT_EQ(notifications_[notify_baseline + 3u].message,
              "交易账户 acc1 出金 60.00 元手工冲正失败：manual rejected");
    for (std::size_t i = notify_baseline; i < notifications_.size(); ++i) {
        EXPECT_FALSE(notifications_[i].popup);
    }
    // 事件只置脏，不内联发查询；同一窗口多事件合并。
    EXPECT_EQ(backend().trading_account_query_requests.size(), account_before);
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), serial_before);

    // 枚举序 0：先发资金刷新；资金响应收口前不发转账流水重查。
    timer_queue_.tick();
    ASSERT_EQ(backend().trading_account_query_requests.size(), account_before + 1u);
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), serial_before);
    ASSERT_EQ(backend().pending_callback_count(), 1u);
    ASSERT_TRUE(pump_one());  // 资金刷新响应收口
    ASSERT_FALSE(timer_queue_.empty());
    // 修改后端种子：重查落库必须来自查询结果（而非回调/旧数据直写）。
    backend().transfer_serials[0].trade_amount = 1500.0;
    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), serial_before + 1u)
        << "all events in one window must coalesce into a single transfer serial re-query";
    ASSERT_EQ(backend().pending_callback_count(), 1u);
    ASSERT_TRUE(pump_one());  // 转账流水响应收口
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 1);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT amount FROM transfer_serials"
                                   " WHERE serial_key='202001|31|BS31|131'"),
                     1500.0);
    EXPECT_EQ(scalar_text("SELECT status FROM transfer_serials"
                          " WHERE serial_key='202001|31|BS31|131'"),
              "valid");

    // 重复同一事件：去重丢弃 → 0 通知、0 额外查询。
    const std::size_t notify_after_events = notifications_.size();
    const std::size_t account_after = backend().trading_account_query_requests.size();
    const std::size_t serial_after = backend().transfer_serial_query_requests.size();
    backend().inject_rtn_from_bank_to_future_by_bank(
        bank_transfer_event_field(41, "202001", 1000.0), milliseconds(0));
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(notifications_.size(), notify_after_events);
    timer_queue_.tick();
    session_->pump_query_lane();
    EXPECT_EQ(backend().trading_account_query_requests.size(), account_after);
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), serial_after);
    EXPECT_EQ(session_->state(), TdState::Ready);
}

TEST_F(TdQueryChannelTest, BankRepealEventDoesNotWriteLedgerAndStatusFollowsAvailabilityFlag) {
    backend().transfer_serials = {serial_seed(11, "202001", "BS11", 101, 1000.0, "09:30:00", '1')};
    login_to_ready_production();
    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), 1u);
    ASSERT_TRUE(pump_one());
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 1);
    ASSERT_EQ(scalar_text("SELECT status FROM transfer_serials"
                          " WHERE serial_key='202001|11|BS11|101'"),
              "valid");
    const std::size_t notify_before = notifications_.size();
    const std::size_t account_before = backend().trading_account_query_requests.size();
    const std::size_t serial_before = backend().transfer_serial_query_requests.size();

    backend().inject_rtn_repeal_from_bank_to_future_by_bank(
        bank_repeal_event_field(11, "202001", 1000.0), milliseconds(0));
    ASSERT_TRUE(pump_one());
    // 回调只通知 + 置脏：不直接改写流水表，也不内联发查询。
    ASSERT_EQ(notifications_.size(), notify_before + 1u);
    EXPECT_EQ(notifications_[notify_before].level, dztrader::NotifyLevel::Warn);
    EXPECT_FALSE(notifications_[notify_before].popup);
    EXPECT_EQ(notifications_[notify_before].message, "交易账户 acc1 入金 1000.00 元已被冲正");
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 1);
    EXPECT_EQ(scalar_text("SELECT status FROM transfer_serials"
                          " WHERE serial_key='202001|11|BS11|101'"),
              "valid")
        << "repeal callback must not directly rewrite ledger status";
    EXPECT_EQ(backend().trading_account_query_requests.size(), account_before);
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), serial_before);

    // AvailabilityFlag 变 '2'：完成置脏重查窗口后状态随查询结果更新（upsert 不新增行）。
    backend().transfer_serials[0].availability_flag = '2';
    timer_queue_.tick();
    ASSERT_EQ(backend().trading_account_query_requests.size(), account_before + 1u);
    ASSERT_TRUE(pump_one());  // 资金刷新响应收口
    ASSERT_FALSE(timer_queue_.empty());
    timer_queue_.tick();
    ASSERT_EQ(backend().transfer_serial_query_requests.size(), serial_before + 1u);
    ASSERT_TRUE(pump_one());  // 转账流水响应收口
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 1)
        << "re-query must upsert, not append";
    EXPECT_EQ(scalar_text("SELECT status FROM transfer_serials"
                          " WHERE serial_key='202001|11|BS11|101'"),
              "reversed");
    EXPECT_EQ(session_->state(), TdState::Ready);
}

TEST_F(TdQueryChannelTest, BankEventsBeforeReadyNotifyButDoNotMarkDirty) {
    session_->advance_login_chain_for_test(TdState::Connected);
    ASSERT_EQ(session_->state(), TdState::Connected);
    const std::size_t notify_before = notifications_.size();
    backend().inject_rtn_from_bank_to_future_by_bank(
        bank_transfer_event_field(71, "202001", 1000.0), milliseconds(0));
    ASSERT_TRUE(pump_one());
    ASSERT_EQ(notifications_.size(), notify_before + 1u);
    EXPECT_EQ(notifications_[notify_before].level, dztrader::NotifyLevel::Info);
    EXPECT_FALSE(notifications_[notify_before].popup);
    EXPECT_EQ(notifications_[notify_before].message, "交易账户 acc1 银行发起入金 1000.00 元成功");
    timer_queue_.tick();
    session_->pump_query_lane();
    EXPECT_TRUE(backend().trading_account_query_requests.empty());
    EXPECT_TRUE(backend().transfer_serial_query_requests.empty());
    EXPECT_TRUE(timer_queue_.empty());
    EXPECT_EQ(session_->state(), TdState::Connected);
}

TEST_F(TdQueryChannelTest, BankEventDedupResetsOnFrontDisconnectAndDisconnect) {
    session_->advance_login_chain_for_test(TdState::Connected);
    ASSERT_EQ(session_->state(), TdState::Connected);
    const auto event = bank_transfer_event_field(81, "202001", 1000.0);
    const std::size_t notify_before = notifications_.size();

    // 首次注入 → 1 条通知；重复同一事件 → 去重丢弃，通知不增。
    backend().inject_rtn_from_bank_to_future_by_bank(event, milliseconds(0));
    ASSERT_TRUE(pump_one());
    ASSERT_EQ(notifications_.size(), notify_before + 1u);
    backend().inject_rtn_from_bank_to_future_by_bank(event, milliseconds(0));
    ASSERT_TRUE(pump_one());
    EXPECT_EQ(notifications_.size(), notify_before + 1u);

    // on_front_disconnected 清空去重集合 → 同一事件再次通知（+1）。
    session_->on_front_disconnected(0);
    EXPECT_EQ(session_->state(), TdState::Disconnected);
    ASSERT_EQ(notifications_.size(), notify_before + 1u);
    backend().inject_rtn_from_bank_to_future_by_bank(event, milliseconds(0));
    ASSERT_TRUE(pump_one());
    ASSERT_EQ(notifications_.size(), notify_before + 2u);

    // disconnect(false) 同样清空去重集合 → 同一事件再次通知（+1）。
    session_->disconnect(/*notify_user=*/false);
    EXPECT_EQ(session_->state(), TdState::Idle);
    ASSERT_EQ(notifications_.size(), notify_before + 2u);
    backend().inject_rtn_from_bank_to_future_by_bank(event, milliseconds(0));
    ASSERT_TRUE(pump_one());
    ASSERT_EQ(notifications_.size(), notify_before + 3u);

    // 断线后状态非 Ready：每次重置后的通知都仍是该事件，且不置脏/不发查询。
    for (std::size_t i = notify_before; i < notifications_.size(); ++i) {
        EXPECT_EQ(notifications_[i].level, dztrader::NotifyLevel::Info);
        EXPECT_FALSE(notifications_[i].popup);
        EXPECT_EQ(notifications_[i].message, "交易账户 acc1 银行发起入金 1000.00 元成功");
    }
    timer_queue_.tick();
    session_->pump_query_lane();
    EXPECT_TRUE(backend().trading_account_query_requests.empty());
    EXPECT_TRUE(backend().transfer_serial_query_requests.empty());
    EXPECT_TRUE(timer_queue_.empty());
}

}  // namespace
}  // namespace dztrader::ctp
