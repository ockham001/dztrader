#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <new>

#include "td/td_events.h"

using namespace dztrader::ctp;

namespace {

// 释放计数: 替换全局 operator new/delete, 精确统计 td_delete_event_data
// 是否对每种类型恰好 delete 一次. 若 switch 漏 case 走 default, 对象不会被释放,
// 仅凭 e.data == nullptr 的旧断言无法发现 (实现无条件置空).
std::atomic<bool> g_track_allocations{false};
std::atomic<int> g_live_allocations{0};
std::atomic<int> g_delete_calls{0};

/// 在统计窗口内分配并释放一个事件 data, 断言恰好释放一次.
template <typename Field>
void expect_freed_exactly_once(EventType type) {
    g_live_allocations.store(0, std::memory_order_relaxed);
    g_delete_calls.store(0, std::memory_order_relaxed);

    Event e{};
    e.type = type;
    g_track_allocations.store(true, std::memory_order_relaxed);
    e.data = new Field{};
    td_delete_event_data(e);
    g_track_allocations.store(false, std::memory_order_relaxed);

    EXPECT_EQ(e.data, nullptr) << "type=" << static_cast<int>(type);
    EXPECT_EQ(g_live_allocations.load(std::memory_order_relaxed), 0)
        << "type=" << static_cast<int>(type) << " data not freed";
    EXPECT_EQ(g_delete_calls.load(std::memory_order_relaxed), 1)
        << "type=" << static_cast<int>(type) << " delete count";
}

/// 统计窗口内的分配/释放原语 (malloc/free 成对, 避免 -Wmismatched-new-delete).
void* tracked_alloc(std::size_t size) {
    void* p = std::malloc(size);
    if (p == nullptr) {
        throw std::bad_alloc{};
    }
    if (g_track_allocations.load(std::memory_order_relaxed)) {
        g_live_allocations.fetch_add(1, std::memory_order_relaxed);
    }
    return p;
}

void tracked_free(void* p) noexcept {
    if (p != nullptr && g_track_allocations.load(std::memory_order_relaxed)) {
        g_live_allocations.fetch_sub(1, std::memory_order_relaxed);
        g_delete_calls.fetch_add(1, std::memory_order_relaxed);
    }
    std::free(p);
}

}  // namespace

void* operator new(std::size_t size) { return tracked_alloc(size); }

void* operator new[](std::size_t size) { return tracked_alloc(size); }

void operator delete(void* p) noexcept { tracked_free(p); }

void operator delete[](void* p) noexcept { tracked_free(p); }

void operator delete(void* p, std::size_t) noexcept { tracked_free(p); }

void operator delete[](void* p, std::size_t) noexcept { tracked_free(p); }

// ============================================================================
// TD 事件类型 + Field 结构测试
// ============================================================================

TEST(TdEventsTest, EventTypeValues) {
    EXPECT_EQ(static_cast<int>(EventType::OnRspAuthenticate), 100);
    EXPECT_EQ(static_cast<int>(EventType::OnRtnOrder), 110);
    EXPECT_EQ(static_cast<int>(EventType::OnRtnTrade), 111);
    EXPECT_EQ(static_cast<int>(EventType::OnRspTradingAccountPasswordUpdate), 120);
    // #932 出入金两方向回调：编号从 123 起追加，不改旧号。
    EXPECT_EQ(static_cast<int>(EventType::OnRspFromFutureToBankByFuture), 123);
    EXPECT_EQ(static_cast<int>(EventType::OnRtnFromFutureToBankByFuture), 124);
    EXPECT_EQ(static_cast<int>(EventType::OnErrRtnBankToFutureByFuture), 125);
    EXPECT_EQ(static_cast<int>(EventType::OnErrRtnFutureToBankByFuture), 126);
    // #933 转账流水查询响应：127 追加，不改旧号。
    EXPECT_EQ(static_cast<int>(EventType::OnRspQryTransferSerial), 127);
    // #934 银行余额查询三回调：128/129/130 追加，不改旧号。
    EXPECT_EQ(static_cast<int>(EventType::OnRspQueryBankAccountMoneyByFuture), 128);
    EXPECT_EQ(static_cast<int>(EventType::OnRtnQueryBankBalanceByFuture), 129);
    EXPECT_EQ(static_cast<int>(EventType::OnErrRtnQueryBankBalanceByFuture), 130);
    // #936 银行发起/冲正 10 回调：131-140 追加，不改旧号。
    EXPECT_EQ(static_cast<int>(EventType::OnRtnFromBankToFutureByBank), 131);
    EXPECT_EQ(static_cast<int>(EventType::OnRtnFromFutureToBankByBank), 132);
    EXPECT_EQ(static_cast<int>(EventType::OnRtnRepealFromBankToFutureByBank), 133);
    EXPECT_EQ(static_cast<int>(EventType::OnRtnRepealFromFutureToBankByBank), 134);
    EXPECT_EQ(static_cast<int>(EventType::OnRtnRepealFromBankToFutureByFuture), 135);
    EXPECT_EQ(static_cast<int>(EventType::OnRtnRepealFromFutureToBankByFuture), 136);
    EXPECT_EQ(static_cast<int>(EventType::OnRtnRepealFromBankToFutureByFutureManual), 137);
    EXPECT_EQ(static_cast<int>(EventType::OnRtnRepealFromFutureToBankByFutureManual), 138);
    EXPECT_EQ(static_cast<int>(EventType::OnErrRtnRepealBankToFutureByFutureManual), 139);
    EXPECT_EQ(static_cast<int>(EventType::OnErrRtnRepealFutureToBankByFutureManual), 140);
    // ADR 0092 Amend 持仓明细查询响应：141 追加（106 已 retired，不复用旧号）。
    EXPECT_EQ(static_cast<int>(EventType::OnRspQryInvestorPositionDetail), 141);
}

TEST(TdEventsTest, TransferEventFieldsHaveAccountIdAndOptionalPayload) {
    using dztrader::ctp::OnErrRtnBankToFutureByFutureField;
    using dztrader::ctp::OnErrRtnFutureToBankByFutureField;
    using dztrader::ctp::OnRspFromFutureToBankByFutureField;
    using dztrader::ctp::OnRtnFromFutureToBankByFutureField;
    OnRspFromFutureToBankByFutureField rsp{};
    rsp.account_id = "acc1";
    rsp.request_id = 77;
    rsp.is_last = true;
    EXPECT_FALSE(rsp.req_transfer.has_value());
    EXPECT_FALSE(rsp.rsp_info.has_value());
    OnRtnFromFutureToBankByFutureField rtn{};
    rtn.account_id = "acc1";
    rtn.rsp_transfer.TradeAmount = 100.0;
    EXPECT_EQ(rtn.rsp_transfer.TradeAmount, 100.0);
    OnErrRtnBankToFutureByFutureField err1{};
    err1.account_id = "acc1";
    err1.req_transfer = CThostFtdcReqTransferField{};
    EXPECT_TRUE(err1.req_transfer.has_value());
    OnErrRtnFutureToBankByFutureField err2{};
    err2.account_id = "acc1";
    err2.rsp_info = CThostFtdcRspInfoField{};
    EXPECT_TRUE(err2.rsp_info.has_value());
}

TEST(TdEventsTest, BankBalanceEventFieldsHaveAccountIdAndOptionalPayload) {
    using dztrader::ctp::OnErrRtnQueryBankBalanceByFutureField;
    using dztrader::ctp::OnRspQueryBankAccountMoneyByFutureField;
    using dztrader::ctp::OnRtnQueryBankBalanceByFutureField;
    OnRspQueryBankAccountMoneyByFutureField rsp{};
    rsp.account_id = "acc1";
    rsp.request_id = 88;
    rsp.is_last = true;
    EXPECT_FALSE(rsp.req_query_account.has_value());
    EXPECT_FALSE(rsp.rsp_info.has_value());
    OnRtnQueryBankBalanceByFutureField rtn{};
    rtn.account_id = "acc1";
    EXPECT_FALSE(rtn.notify_query_account.has_value());
    CThostFtdcNotifyQueryAccountField notify{};
    notify.BankUseAmount = 100.5;
    rtn.notify_query_account = notify;
    EXPECT_TRUE(rtn.notify_query_account.has_value());
    EXPECT_DOUBLE_EQ(rtn.notify_query_account->BankUseAmount, 100.5);
    OnErrRtnQueryBankBalanceByFutureField err{};
    err.account_id = "acc1";
    err.req_query_account = CThostFtdcReqQueryAccountField{};
    err.rsp_info = CThostFtdcRspInfoField{};
    EXPECT_TRUE(err.req_query_account.has_value());
    EXPECT_TRUE(err.rsp_info.has_value());
}

TEST(TdEventsTest, BankInitiatedAndRepealEventFieldsHaveAccountIdAndPayload) {
    // 2 个银行发起：RspTransfer + account_id；6 个冲正结果：RspRepeal + account_id。
    OnRtnFromBankToFutureByBankField bank_in{};
    bank_in.account_id = "acc1";
    bank_in.rsp_transfer.TradeAmount = 100.0;
    EXPECT_EQ(bank_in.account_id, "acc1");
    EXPECT_DOUBLE_EQ(bank_in.rsp_transfer.TradeAmount, 100.0);
    OnRtnFromFutureToBankByBankField bank_out{};
    bank_out.account_id = "acc1";
    bank_out.rsp_transfer.TradeCode[0] = '2';
    EXPECT_EQ(bank_out.account_id, "acc1");
    EXPECT_EQ(bank_out.rsp_transfer.TradeCode[0], '2');

    OnRtnRepealFromBankToFutureByBankField repeal1{};
    repeal1.account_id = "acc1";
    repeal1.rsp_repeal.TradeAmount = 55.0;
    EXPECT_EQ(repeal1.account_id, "acc1");
    EXPECT_DOUBLE_EQ(repeal1.rsp_repeal.TradeAmount, 55.0);
    OnRtnRepealFromFutureToBankByBankField repeal2{};
    repeal2.account_id = "acc1";
    repeal2.rsp_repeal.ErrorID = 3;
    EXPECT_EQ(repeal2.rsp_repeal.ErrorID, 3);
    OnRtnRepealFromBankToFutureByFutureField repeal3{};
    repeal3.account_id = "acc1";
    repeal3.rsp_repeal.RepealedTimes = 2;
    EXPECT_EQ(repeal3.rsp_repeal.RepealedTimes, 2);
    OnRtnRepealFromFutureToBankByFutureField repeal4{};
    repeal4.account_id = "acc1";
    repeal4.rsp_repeal.TransferStatus = '1';
    EXPECT_EQ(repeal4.rsp_repeal.TransferStatus, '1');
    OnRtnRepealFromBankToFutureByFutureManualField repeal5{};
    repeal5.account_id = "acc1";
    repeal5.rsp_repeal.PlateRepealSerial = 9;
    EXPECT_EQ(repeal5.rsp_repeal.PlateRepealSerial, 9);
    OnRtnRepealFromFutureToBankByFutureManualField repeal6{};
    repeal6.account_id = "acc1";
    repeal6.rsp_repeal.BankSerial[0] = 'B';
    EXPECT_EQ(repeal6.account_id, "acc1");
    EXPECT_EQ(repeal6.rsp_repeal.BankSerial[0], 'B');

    // 2 个手工冲正错误：req_repeal / rsp_info 均可空承载，account_id 在末尾。
    OnErrRtnRepealBankToFutureByFutureManualField manual_in{};
    manual_in.account_id = "acc1";
    EXPECT_FALSE(manual_in.req_repeal.has_value());
    EXPECT_FALSE(manual_in.rsp_info.has_value());
    manual_in.req_repeal = CThostFtdcReqRepealField{};
    manual_in.rsp_info = CThostFtdcRspInfoField{};
    EXPECT_TRUE(manual_in.req_repeal.has_value());
    EXPECT_TRUE(manual_in.rsp_info.has_value());
    OnErrRtnRepealFutureToBankByFutureManualField manual_out{};
    manual_out.account_id = "acc1";
    manual_out.rsp_info = CThostFtdcRspInfoField{};
    manual_out.rsp_info->ErrorID = 17;
    EXPECT_FALSE(manual_out.req_repeal.has_value());
    ASSERT_TRUE(manual_out.rsp_info.has_value());
    EXPECT_EQ(manual_out.rsp_info->ErrorID, 17);
}

// --- Layout 测试: sizeof + offsetof 断言 (Plan 1 审查 Minor 修复) ---

TEST(TdEventsTest, OnRtnOrderFieldLayout) {
    static_assert(sizeof(OnRtnOrderField) >= sizeof(CThostFtdcOrderField),
                  "OnRtnOrderField must hold CThostFtdcOrderField");
    static_assert(offsetof(OnRtnOrderField, order) == 0, "order should be first field");
    OnRtnOrderField f{};
    f.order.OrderRef[0] = '1';
    f.rsp_time = std::chrono::system_clock::now();
    EXPECT_EQ(f.order.OrderRef[0], '1');
}

TEST(TdEventsTest, OnRspAuthenticateFieldLayout) {
    static_assert(offsetof(OnRspAuthenticateField, request_id) > 0,
                  "request_id should not be first (after optionals)");
    static_assert(offsetof(OnRspAuthenticateField, is_last) > 0, "is_last should not be first");
    OnRspAuthenticateField f{};
    f.request_id = 42;
    f.is_last = true;
    EXPECT_EQ(f.request_id, 42);
    EXPECT_TRUE(f.is_last);
}

// --- td_delete_event_data 测试 ---

TEST(TdEventsTest, TdDeleteEventDataOnRtnOrder) {
    // 恰好释放一次 (不是"不崩溃"或"指针被置空")
    expect_freed_exactly_once<OnRtnOrderField>(EventType::OnRtnOrder);
}

TEST(TdEventsTest, TdDeleteEventDataOnUnknown) {
    Event e{};
    e.type = EventType::Unknown;
    e.data = nullptr;
    td_delete_event_data(e);  // 不应崩溃, data 保持 nullptr
    EXPECT_EQ(e.data, nullptr);
}

// 错误路径: md 类型误传 + 非 nullptr data (Plan 1 审查 Minor 修复)
TEST(TdEventsTest, TdDeleteEventDataOnMdTypeWithNonNullData) {
    Event e{};
    e.type = EventType::OnRspUserLogin;  // md 类型 (值=4), td_delete_event_data 不处理
    // 分配一个占位指针 (不实际使用, 仅验证不崩溃且 data 被置 nullptr)
    // 注意: td_delete_event_data 对 md 类型走 default 分支, 不 delete, 但置 nullptr
    // 为避免内存泄漏, 用 new int 然后在调用前保存指针
    int* leaked = new int(42);
    e.data = leaked;
    td_delete_event_data(e);
    // td_delete_event_data 不释放 md 类型数据, 但会置 e.data=nullptr
    // 调用方应负责释放 md 类型数据 (通过 Event::delete_data())
    // 此处手动释放避免泄漏
    delete leaked;
    EXPECT_EQ(e.data, nullptr);
}

// 所有 TD 类型均恰好释放一次 (批量验证; 漏 case 会泄漏并在此失败)
TEST(TdEventsTest, TdDeleteEventDataAllTdTypes) {
    expect_freed_exactly_once<OnRspAuthenticateField>(EventType::OnRspAuthenticate);
    expect_freed_exactly_once<OnRspTdUserLoginField>(EventType::OnRspTdUserLogin);
    expect_freed_exactly_once<OnRspSettlementInfoConfirmField>(
        EventType::OnRspSettlementInfoConfirm);
    expect_freed_exactly_once<OnRspQryInstrumentField>(EventType::OnRspQryInstrument);
    expect_freed_exactly_once<OnRspQryTradingAccountField>(EventType::OnRspQryTradingAccount);
    expect_freed_exactly_once<OnRspQryInvestorPositionField>(EventType::OnRspQryInvestorPosition);
    expect_freed_exactly_once<OnRspQryInvestorPositionDetailField>(
        EventType::OnRspQryInvestorPositionDetail);
    expect_freed_exactly_once<OnRspQryOrderField>(EventType::OnRspQryOrder);
    // #933 新事件类型：delete_data 必须恰好释放一次。
    expect_freed_exactly_once<OnRspQryTransferSerialField>(EventType::OnRspQryTransferSerial);
    expect_freed_exactly_once<OnRtnOrderField>(EventType::OnRtnOrder);
    expect_freed_exactly_once<OnRtnTradeField>(EventType::OnRtnTrade);
    expect_freed_exactly_once<OnRspOrderInsertField>(EventType::OnRspOrderInsert);
    expect_freed_exactly_once<OnRspOrderActionField>(EventType::OnRspOrderAction);
    expect_freed_exactly_once<OnErrRtnOrderInsertField>(EventType::OnErrRtnOrderInsert);
    expect_freed_exactly_once<OnErrRtnOrderActionField>(EventType::OnErrRtnOrderAction);
    expect_freed_exactly_once<OnRspFromBankToFutureByFutureField>(
        EventType::OnRspFromBankToFutureByFuture);
    expect_freed_exactly_once<OnRtnFromBankToFutureByFutureField>(
        EventType::OnRtnFromBankToFutureByFuture);
    expect_freed_exactly_once<OnRspFromFutureToBankByFutureField>(
        EventType::OnRspFromFutureToBankByFuture);
    expect_freed_exactly_once<OnRtnFromFutureToBankByFutureField>(
        EventType::OnRtnFromFutureToBankByFuture);
    expect_freed_exactly_once<OnErrRtnBankToFutureByFutureField>(
        EventType::OnErrRtnBankToFutureByFuture);
    expect_freed_exactly_once<OnErrRtnFutureToBankByFutureField>(
        EventType::OnErrRtnFutureToBankByFuture);
    // #934 银行余额查询三事件：delete_data 必须恰好释放一次。
    expect_freed_exactly_once<OnRspQueryBankAccountMoneyByFutureField>(
        EventType::OnRspQueryBankAccountMoneyByFuture);
    expect_freed_exactly_once<OnRtnQueryBankBalanceByFutureField>(
        EventType::OnRtnQueryBankBalanceByFuture);
    expect_freed_exactly_once<OnErrRtnQueryBankBalanceByFutureField>(
        EventType::OnErrRtnQueryBankBalanceByFuture);
    // #936 银行发起/冲正 10 事件：delete_data 必须恰好释放一次。
    expect_freed_exactly_once<OnRtnFromBankToFutureByBankField>(
        EventType::OnRtnFromBankToFutureByBank);
    expect_freed_exactly_once<OnRtnFromFutureToBankByBankField>(
        EventType::OnRtnFromFutureToBankByBank);
    expect_freed_exactly_once<OnRtnRepealFromBankToFutureByBankField>(
        EventType::OnRtnRepealFromBankToFutureByBank);
    expect_freed_exactly_once<OnRtnRepealFromFutureToBankByBankField>(
        EventType::OnRtnRepealFromFutureToBankByBank);
    expect_freed_exactly_once<OnRtnRepealFromBankToFutureByFutureField>(
        EventType::OnRtnRepealFromBankToFutureByFuture);
    expect_freed_exactly_once<OnRtnRepealFromFutureToBankByFutureField>(
        EventType::OnRtnRepealFromFutureToBankByFuture);
    expect_freed_exactly_once<OnRtnRepealFromBankToFutureByFutureManualField>(
        EventType::OnRtnRepealFromBankToFutureByFutureManual);
    expect_freed_exactly_once<OnRtnRepealFromFutureToBankByFutureManualField>(
        EventType::OnRtnRepealFromFutureToBankByFutureManual);
    expect_freed_exactly_once<OnErrRtnRepealBankToFutureByFutureManualField>(
        EventType::OnErrRtnRepealBankToFutureByFutureManual);
    expect_freed_exactly_once<OnErrRtnRepealFutureToBankByFutureManualField>(
        EventType::OnErrRtnRepealFutureToBankByFutureManual);
    expect_freed_exactly_once<OnRspUserPasswordUpdateField>(EventType::OnRspUserPasswordUpdate);
    expect_freed_exactly_once<OnRspTradingAccountPasswordUpdateField>(
        EventType::OnRspTradingAccountPasswordUpdate);
    expect_freed_exactly_once<OnRspErrorTdField>(EventType::OnRspErrorTd);
}

// td 版本 FrontConnected/Disconnected (含 account_id) 不能走 md 的 Event::delete_data,
// 必须由 td_delete_event_data 释放; 这是该函数存在的首要特例.
TEST(TdEventsTest, TdDeleteEventDataFrontConnectedAndDisconnected) {
    expect_freed_exactly_once<OnTdFrontConnectedField>(EventType::OnFrontConnected);
    expect_freed_exactly_once<OnTdFrontDisconnectedField>(EventType::OnFrontDisconnected);
}
