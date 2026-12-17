// 银行余额查询会话层协议场景（#934）：由假 CTP 测试后端 + 测试端泵/虚拟时钟驱动，
// 无 sleep、无真实时间等待、不读会话私有成员（只经公开入口与可观察帧/通知/请求记录）。
//
// 覆盖：10 秒超时清理（`expire_bank_balance_timeout_for_test` 注入同一收口逻辑，不写帧、
// 之后可重查）；OnRsp ErrorID==0 保留在途 / OnRspError 清理；迟到 OnRtn（含超时后）写一次；
// request_id=0 内容键去重；业务键唯一匹配；QueryLane 忙时仍可查询且结果不触发资金刷新 /
// 不发通知 / 不落库；空指针回调不崩；断线清理在途并取消定时器。
#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include <dztrader/platform/td_account_ops.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/struct.h>

#include "shm_frame_reader.h"
#include "td_scenario_fixture.h"

namespace dztrader::ctp {
namespace {

using test::FakeCallback;
using test::FakeCallbackKind;
using test::FakeRequestKind;
using test::FakeStep;
using test::TdScenarioFixture;

class TdBankBalanceTest : public TdScenarioFixture {
protected:
    platform::DzBankBalanceReq make_req(int32_t request_id,
                                        const std::string& bank_id = "1",
                                        const std::string& bank_account = "6222020300112233",
                                        const std::string& currency_id = "CNY") const {
        platform::DzBankBalanceReq req;
        req.request_id = request_id;
        req.account_id = "acc1";
        req.bank_id = bank_id;
        req.bank_account = bank_account;
        req.bank_password = "bank-secret-934";
        req.future_password = "future-secret-934";
        req.currency_id = currency_id;
        req.cust_type = 0;
        return req;
    }

    static CThostFtdcNotifyQueryAccountField make_rtn(
        int32_t echoed_request_id,
        double use_amount,
        double fetch_amount,
        int error_id = 0,
        const char* error_msg = "",
        const char* trade_time = "10:11:12",
        const std::string& bank_id = "1",
        const std::string& bank_account = "6222020300112233",
        const std::string& currency_id = "CNY") {
        CThostFtdcNotifyQueryAccountField f{};
        std::strcpy(f.BankID, bank_id.c_str());
        std::strcpy(f.BankAccount, bank_account.c_str());
        std::strcpy(f.CurrencyID, currency_id.c_str());
        std::strcpy(f.TradeTime, trade_time);
        std::strcpy(f.ErrorMsg, error_msg);
        f.CustType = THOST_FTDC_CT_Person;
        f.BankUseAmount = use_amount;
        f.BankFetchAmount = fetch_amount;
        f.RequestID = echoed_request_id;
        f.ErrorID = error_id;
        return f;
    }

    int last_ctp_request_id() const {
        return backend().query_bank_balance_requests.back().request_id;
    }

    void drain_frames() {
        auto fresh = dztrader::test::read_frames(*reader_);
        for (auto& frame : fresh) {
            frames_.push_back(std::move(frame));
        }
    }

    std::vector<nlohmann::json> bank_balance_rsp_frames() {
        drain_frames();
        std::vector<nlohmann::json> out;
        for (const auto& frame : frames_) {
            const shm::FrameView view{frame.get()};
            if (view.type() != DZ_FRAME_TD_BANK_BALANCE_RSP) {
                continue;
            }
            const auto* data = view.ext_payload();
            const auto size = view.ext_payload_size();
            try {
                out.push_back(nlohmann::json::parse(reinterpret_cast<const char*>(data),
                                                    reinterpret_cast<const char*>(data) + size));
            } catch (...) {
                // 非 JSON ext 帧不匹配本 helper 的用途。
            }
        }
        return out;
    }

    std::size_t consumed_non_bank_balance_timers() const {
        // 只用于断言「超时定时器已取消」：调用方记录调用前后的 pending_count 差值。
        return timer_queue_.pending_count();
    }

    std::vector<std::unique_ptr<std::byte[]>> frames_;
};

TEST_F(TdBankBalanceTest, TimeoutClearsInFlightWithoutFrameAndAllowsRequery) {
    session_->enter_ready_for_test();
    const auto timers_before = consumed_non_bank_balance_timers();
    ASSERT_TRUE(session_->request_bank_balance(make_req(101)).empty());
    ASSERT_EQ(backend().query_bank_balance_requests.size(), 1u);
    EXPECT_EQ(consumed_non_bank_balance_timers(), timers_before + 1)
        << "accepted bank balance query must arm the 10s timeout timer";

    // 默认 happy OnRsp（ErrorID=0）：保留在途、不写帧。
    ASSERT_TRUE(pump_one());
    EXPECT_TRUE(bank_balance_rsp_frames().empty());
    EXPECT_TRUE(notifications_.empty());

    session_->expire_bank_balance_timeout_for_test();
    EXPECT_EQ(consumed_non_bank_balance_timers(), timers_before)
        << "timeout must cancel the timer and clear the in-flight entry";
    EXPECT_TRUE(bank_balance_rsp_frames().empty()) << "timeout must not write a frame";
    EXPECT_TRUE(notifications_.empty());
    EXPECT_TRUE(backend().trading_account_query_requests.empty());
    EXPECT_TRUE(backend().transfer_serial_query_requests.empty());

    // 超时清理后可再次查询。
    ASSERT_TRUE(session_->request_bank_balance(make_req(102)).empty());
    ASSERT_EQ(backend().query_bank_balance_requests.size(), 2u);
    EXPECT_EQ(backend().query_bank_balance_requests.back().field.RequestID, 102);
    session_->expire_bank_balance_timeout_for_test();
}

TEST_F(TdBankBalanceTest, RspZeroKeepsPendingRspErrorClearsIt) {
    session_->enter_ready_for_test();
    ASSERT_TRUE(session_->request_bank_balance(make_req(201)).empty());
    const int ctp_id = last_ctp_request_id();
    ASSERT_TRUE(pump_one());  // OnRsp(ErrorID=0)
    EXPECT_TRUE(bank_balance_rsp_frames().empty());

    // 在途仍占位：再查被拒且不调 CTP。
    EXPECT_EQ(session_->request_bank_balance(make_req(202)), "银行余额查询进行中");
    EXPECT_EQ(backend().query_bank_balance_requests.size(), 1u);

    // OnRspError 命中在途：ErrorID=0/缺 rsp_info 时 fallback 1，写失败帧并清理。
    FakeCallback rsp_error;
    rsp_error.kind = FakeCallbackKind::kRspError;
    rsp_error.request_id = ctp_id;
    rsp_error.is_last = true;
    rsp_error.rsp_info = CThostFtdcRspInfoField{};
    backend().inject_callback(rsp_error);
    ASSERT_TRUE(pump_one());
    const auto rsps = bank_balance_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("request_id", 0), 201);
    EXPECT_EQ(rsps[0].value("account_id", std::string()), "acc1");
    EXPECT_EQ(rsps[0].value("bank_id", std::string()), "1");
    EXPECT_EQ(rsps[0].value("bank_account", std::string()), "6222020300112233");
    EXPECT_EQ(rsps[0].value("currency_id", std::string()), "CNY");
    EXPECT_TRUE(rsps[0].at("bank_use_amount").is_null());
    EXPECT_TRUE(rsps[0].at("bank_fetch_amount").is_null());
    EXPECT_EQ(rsps[0].value("error_id", 0), 1);
    EXPECT_EQ(rsps[0].value("error_msg", std::string()), "");
    EXPECT_EQ(rsps[0].value("time", 0), -1);
    EXPECT_TRUE(notifications_.empty());

    // 清理后可再查。
    ASSERT_TRUE(session_->request_bank_balance(make_req(203)).empty());
    EXPECT_EQ(backend().query_bank_balance_requests.size(), 2u);
    session_->expire_bank_balance_timeout_for_test();
}

TEST_F(TdBankBalanceTest, LateRtnAfterTimeoutWritesOnceAndZeroContentKeyDedups) {
    session_->enter_ready_for_test();
    ASSERT_TRUE(session_->request_bank_balance(make_req(301)).empty());
    const int ctp_id_301 = last_ctp_request_id();
    session_->expire_bank_balance_timeout_for_test();
    EXPECT_TRUE(bank_balance_rsp_frames().empty());

    // 超时后迟到 OnRtn（回显 >0）：仍写一次帧（按回显关联），第二次同内容被去重。
    const auto late = make_rtn(301, 888.0, 777.0, 0, "", "12:00:00");
    backend().inject_rtn_query_bank_balance_by_future(late);
    ASSERT_TRUE(pump_one());
    auto rsps = bank_balance_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("request_id", 0), 301);
    EXPECT_EQ(rsps[0].value("error_id", 0), 0);
    EXPECT_DOUBLE_EQ(rsps[0].value("bank_use_amount", 0.0), 888.0);
    EXPECT_DOUBLE_EQ(rsps[0].value("bank_fetch_amount", 0.0), 777.0);
    EXPECT_EQ(rsps[0].value("time", -1), 12 * 3600);
    backend().inject_rtn_query_bank_balance_by_future(late);
    ASSERT_TRUE(pump_one());
    rsps = bank_balance_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u) << "duplicate OnRtn must not write a second frame";
    (void)ctp_id_301;

    // request_id=0 且无在途匹配：按内容键去重。
    ASSERT_TRUE(session_->request_bank_balance(make_req(302)).empty());
    session_->expire_bank_balance_timeout_for_test();
    const auto zero_rtn = make_rtn(0, 0.0, 0.0, 77, "zero err", "");
    backend().inject_rtn_query_bank_balance_by_future(zero_rtn);
    ASSERT_TRUE(pump_one());
    rsps = bank_balance_rsp_frames();
    ASSERT_EQ(rsps.size(), 2u);
    EXPECT_EQ(rsps[1].value("request_id", 0), 0);
    EXPECT_EQ(rsps[1].value("error_id", 0), 77);
    EXPECT_EQ(rsps[1].value("error_msg", std::string()), "zero err");
    EXPECT_TRUE(rsps[1].at("bank_use_amount").is_null());
    EXPECT_EQ(rsps[1].value("time", 0), -1);
    backend().inject_rtn_query_bank_balance_by_future(zero_rtn);
    ASSERT_TRUE(pump_one());
    rsps = bank_balance_rsp_frames();
    ASSERT_EQ(rsps.size(), 2u) << "request_id=0 content key must dedup identical result";

    // 业务键唯一匹配（回显 0 但在途存在）：取平台号并清理在途。
    ASSERT_TRUE(session_->request_bank_balance(make_req(303)).empty());
    const int ctp_id_303 = last_ctp_request_id();
    backend().inject_rtn_query_bank_balance_by_future(make_rtn(0, 333.0, 222.0, 0, "", "12:01:00"));
    ASSERT_TRUE(pump_one());
    rsps = bank_balance_rsp_frames();
    ASSERT_EQ(rsps.size(), 3u);
    EXPECT_EQ(rsps[2].value("request_id", 0), 303);
    EXPECT_DOUBLE_EQ(rsps[2].value("bank_use_amount", 0.0), 333.0);
    // 在途已清：可立即再查。
    ASSERT_TRUE(session_->request_bank_balance(make_req(304)).empty());
    EXPECT_EQ(backend().query_bank_balance_requests.size(), 4u);
    session_->expire_bank_balance_timeout_for_test();
    (void)ctp_id_303;
}

TEST_F(TdBankBalanceTest, QueryLaneBusyAllowsBankBalanceAndResultTouchesNoFunds) {
    session_->enter_ready_for_test();
    ASSERT_TRUE(session_->request_fund_refresh());
    session_->pump_query_lane();
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u)
        << "fund refresh must occupy the QueryLane";
    const auto notify_before = notifications_.size();

    // QueryLane 在途时发起余额查询：不受占用影响，正常发往 CTP。
    ASSERT_TRUE(session_->request_bank_balance(make_req(401)).empty());
    ASSERT_EQ(backend().query_bank_balance_requests.size(), 1u);
    // 直接经公开收口入口注入 OnRtn 成功结果（QueryLane 的资金查询响应仍未交付、仍在途）。
    session_->on_rtn_bank_balance(make_rtn(401, 5000.0, 4500.0, 0, "", "13:00:00"));

    const auto rsps = bank_balance_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("request_id", 0), 401);
    EXPECT_EQ(rsps[0].value("error_id", 0), 0);
    EXPECT_DOUBLE_EQ(rsps[0].value("bank_use_amount", 0.0), 5000.0);
    EXPECT_EQ(rsps[0].value("time", -1), 13 * 3600);
    // 余额查询结果不触发任何额外查询、不置脏资金刷新、不发通知、不落库。
    EXPECT_EQ(backend().trading_account_query_requests.size(), 1u)
        << "bank balance result must not trigger a fund refresh";
    EXPECT_EQ(backend().transfer_serial_query_requests.size(), 0u);
    EXPECT_EQ(notifications_.size(), notify_before);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), 0);
}

TEST_F(TdBankBalanceTest, NullPointerCallbacksDoNotCrash) {
    session_->enter_ready_for_test();
    ASSERT_TRUE(session_->request_bank_balance(make_req(501)).empty());
    const int ctp_id = last_ctp_request_id();

    // OnRsp 缺 req 与 rsp_info：按 ErrorID==0 处理（保留在途、不写帧）。
    FakeCallback rsp_null;
    rsp_null.kind = FakeCallbackKind::kRspQueryBankAccountMoneyByFuture;
    rsp_null.request_id = ctp_id;
    rsp_null.is_last = true;
    backend().inject_callback(rsp_null);
    ASSERT_TRUE(pump_one());
    EXPECT_TRUE(bank_balance_rsp_frames().empty());

    // OnRtn 缺 notify 字段：不崩、不写帧。
    FakeCallback rtn_null;
    rtn_null.kind = FakeCallbackKind::kRtnQueryBankBalanceByFuture;
    backend().inject_callback(rtn_null);
    ASSERT_TRUE(pump_one());
    EXPECT_TRUE(bank_balance_rsp_frames().empty());

    // OnErrRtn 缺 req 与 rsp_info：写 request_id=0 / error_id=1 失败帧，不误清在途。
    FakeCallback err_null;
    err_null.kind = FakeCallbackKind::kErrRtnQueryBankBalanceByFuture;
    backend().inject_callback(err_null);
    ASSERT_TRUE(pump_one());
    auto rsps = bank_balance_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("request_id", 0), 0);
    EXPECT_EQ(rsps[0].value("error_id", 0), 1);
    EXPECT_EQ(rsps[0].value("error_msg", std::string()), "");
    EXPECT_TRUE(rsps[0].at("bank_use_amount").is_null());
    EXPECT_EQ(rsps[0].value("time", 0), -1);
    // 在途未清：再次请求仍 busy。
    EXPECT_EQ(session_->request_bank_balance(make_req(502)), "银行余额查询进行中");
    session_->expire_bank_balance_timeout_for_test();
}

TEST_F(TdBankBalanceTest, DisconnectClearsPendingAndCancelsTimer) {
    session_->enter_ready_for_test();
    const auto timers_before = consumed_non_bank_balance_timers();
    ASSERT_TRUE(session_->request_bank_balance(make_req(601)).empty());
    const int ctp_id = last_ctp_request_id();
    ASSERT_EQ(consumed_non_bank_balance_timers(), timers_before + 1);

    session_->disconnect(/*notify_user=*/false);
    EXPECT_EQ(consumed_non_bank_balance_timers(), timers_before)
        << "disconnect must cancel the bank balance timeout timer";

    // 断线后迟到的 OnRsp 错误：在途已清 → 未命中丢弃，不写帧。
    FakeCallback late_rsp;
    late_rsp.kind = FakeCallbackKind::kRspQueryBankAccountMoneyByFuture;
    late_rsp.request_id = ctp_id;
    late_rsp.is_last = true;
    late_rsp.rsp_info = CThostFtdcRspInfoField{};
    late_rsp.rsp_info->ErrorID = 99;
    std::strcpy(late_rsp.rsp_info->ErrorMsg, "late after disconnect");
    backend().inject_callback(late_rsp);
    ASSERT_TRUE(pump_one());
    EXPECT_TRUE(bank_balance_rsp_frames().empty());
}

}  // namespace
}  // namespace dztrader::ctp
