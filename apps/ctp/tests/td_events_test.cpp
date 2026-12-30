#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <new>
#include <string>
#include <string_view>
#include <vector>

#include <magic_enum/magic_enum.hpp>

namespace dztrader::ctp {
enum class TdEventType : int16_t;
}  // namespace dztrader::ctp

// magic_enum 默认枚举值上限 127, 而 TdEventType 含 128–141; 只在本测试 TU 放大该枚举
// 反射范围, 使 enum_names 覆盖全集 (不改生产头). 上限留出后续编号余量, 新增编号超过
// 上限时需同步提高, 否则覆盖校验会漏检.
namespace magic_enum::customize {
template <>
struct enum_range<dztrader::ctp::TdEventType> {
    static constexpr int min = 0;
    static constexpr int max = 1024;
};
}  // namespace magic_enum::customize

#include "td/td_events.h"

using namespace dztrader::ctp;

namespace {

// 本文件与 md_events_test.cpp 镜像保留一份释放计数原语与枚举覆盖校验助手:
// 每个测试目标是独立可执行文件, 替换全局 operator new/delete 的计数原语必须在各自 TU
// 定义 (不能共享头内联), 且 #1291/#1293 限定不新增测试夹具或共享测试头; 按
// unit-test-standard §5.2 有意重复, 两处改动需同步.

// 释放计数: 替换全局 operator new/delete, 精确统计 TdEvent::delete_data()
// 是否对每种类型恰好 delete 一次. 若 switch 漏 case 走未处理路径, 对象不会被释放,
// 仅凭 e.data == nullptr 的旧断言无法发现 (实现无条件置空).
std::atomic<bool> g_track_allocations{false};
std::atomic<int> g_live_allocations{0};
std::atomic<int> g_delete_calls{0};
std::atomic<void*> g_expected_free_pointer{nullptr};
std::atomic<bool> g_expected_free_seen{false};

/// 在统计窗口内分配并释放一个事件 data, 断言恰好释放一次.
template <typename Field>
void expect_freed_exactly_once(TdEventType type) {
    g_live_allocations.store(0, std::memory_order_relaxed);
    g_delete_calls.store(0, std::memory_order_relaxed);

    TdEvent e{};
    e.type = type;
    g_track_allocations.store(true, std::memory_order_relaxed);
    e.data = new Field{};
    e.delete_data();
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
        if (p == g_expected_free_pointer.load(std::memory_order_relaxed)) {
            g_expected_free_seen.store(true, std::memory_order_relaxed);
        }
    }
    std::free(p);
}

template <typename Field>
void check_td_release(TdEventType type) {
    expect_freed_exactly_once<Field>(type);
}

struct TdReleaseCase {
    TdEventType type;
    void (*check)(TdEventType);
};

// 释放用例的唯一真相源: 每个可入队并被 TdEvent::delete_data 释放的 TdEventType 在此
// 登记对应 Field. TdDeleteEventDataAllTdTypes 逐项执行本表, TdEventTypeCoverage 用
// 本表名称与 magic_enum::enum_names 全集比对 — 新增枚举成员未归类即测试失败.
constexpr std::array<TdReleaseCase, 40> kTdReleaseCases{{
    // 值 1/2: td 版本 Field 含 account_id, 与行情源侧同名枚举值对应 Field 分离.
    {TdEventType::OnFrontConnected, &check_td_release<OnTdFrontConnectedField>},
    {TdEventType::OnFrontDisconnected, &check_td_release<OnTdFrontDisconnectedField>},
    {TdEventType::OnRspAuthenticate, &check_td_release<OnRspAuthenticateField>},
    {TdEventType::OnTdRspUserLogin, &check_td_release<OnTdRspUserLoginField>},
    {TdEventType::OnRspSettlementInfoConfirm, &check_td_release<OnRspSettlementInfoConfirmField>},
    {TdEventType::OnRspQryInstrument, &check_td_release<OnRspQryInstrumentField>},
    {TdEventType::OnRspQryTradingAccount, &check_td_release<OnRspQryTradingAccountField>},
    {TdEventType::OnRspQryInvestorPosition, &check_td_release<OnRspQryInvestorPositionField>},
    {TdEventType::OnRspQryInvestorPositionDetail,
     &check_td_release<OnRspQryInvestorPositionDetailField>},
    {TdEventType::OnRspQrySettlementInfo, &check_td_release<OnRspQrySettlementInfoField>},
    {TdEventType::OnRspQryOrder, &check_td_release<OnRspQryOrderField>},
    {TdEventType::OnRspQryTransferSerial, &check_td_release<OnRspQryTransferSerialField>},
    {TdEventType::OnRtnOrder, &check_td_release<OnRtnOrderField>},
    {TdEventType::OnRtnTrade, &check_td_release<OnRtnTradeField>},
    {TdEventType::OnRspOrderInsert, &check_td_release<OnRspOrderInsertField>},
    {TdEventType::OnRspOrderAction, &check_td_release<OnRspOrderActionField>},
    {TdEventType::OnErrRtnOrderInsert, &check_td_release<OnErrRtnOrderInsertField>},
    {TdEventType::OnErrRtnOrderAction, &check_td_release<OnErrRtnOrderActionField>},
    {TdEventType::OnRspFromBankToFutureByFuture,
     &check_td_release<OnRspFromBankToFutureByFutureField>},
    {TdEventType::OnRtnFromBankToFutureByFuture,
     &check_td_release<OnRtnFromBankToFutureByFutureField>},
    {TdEventType::OnRspFromFutureToBankByFuture,
     &check_td_release<OnRspFromFutureToBankByFutureField>},
    {TdEventType::OnRtnFromFutureToBankByFuture,
     &check_td_release<OnRtnFromFutureToBankByFutureField>},
    {TdEventType::OnErrRtnBankToFutureByFuture,
     &check_td_release<OnErrRtnBankToFutureByFutureField>},
    {TdEventType::OnErrRtnFutureToBankByFuture,
     &check_td_release<OnErrRtnFutureToBankByFutureField>},
    {TdEventType::OnRspQueryBankAccountMoneyByFuture,
     &check_td_release<OnRspQueryBankAccountMoneyByFutureField>},
    {TdEventType::OnRtnQueryBankBalanceByFuture,
     &check_td_release<OnRtnQueryBankBalanceByFutureField>},
    {TdEventType::OnErrRtnQueryBankBalanceByFuture,
     &check_td_release<OnErrRtnQueryBankBalanceByFutureField>},
    {TdEventType::OnRtnFromBankToFutureByBank, &check_td_release<OnRtnFromBankToFutureByBankField>},
    {TdEventType::OnRtnFromFutureToBankByBank, &check_td_release<OnRtnFromFutureToBankByBankField>},
    {TdEventType::OnRtnRepealFromBankToFutureByBank,
     &check_td_release<OnRtnRepealFromBankToFutureByBankField>},
    {TdEventType::OnRtnRepealFromFutureToBankByBank,
     &check_td_release<OnRtnRepealFromFutureToBankByBankField>},
    {TdEventType::OnRtnRepealFromBankToFutureByFuture,
     &check_td_release<OnRtnRepealFromBankToFutureByFutureField>},
    {TdEventType::OnRtnRepealFromFutureToBankByFuture,
     &check_td_release<OnRtnRepealFromFutureToBankByFutureField>},
    {TdEventType::OnRtnRepealFromBankToFutureByFutureManual,
     &check_td_release<OnRtnRepealFromBankToFutureByFutureManualField>},
    {TdEventType::OnRtnRepealFromFutureToBankByFutureManual,
     &check_td_release<OnRtnRepealFromFutureToBankByFutureManualField>},
    {TdEventType::OnErrRtnRepealBankToFutureByFutureManual,
     &check_td_release<OnErrRtnRepealBankToFutureByFutureManualField>},
    {TdEventType::OnErrRtnRepealFutureToBankByFutureManual,
     &check_td_release<OnErrRtnRepealFutureToBankByFutureManualField>},
    {TdEventType::OnRspUserPasswordUpdate, &check_td_release<OnRspUserPasswordUpdateField>},
    {TdEventType::OnRspTradingAccountPasswordUpdate,
     &check_td_release<OnRspTradingAccountPasswordUpdateField>},
    {TdEventType::OnTdRspError, &check_td_release<OnTdRspErrorField>},
}};

// 未纳入释放用例的 TdEventType: 仅 Unknown (delete_data 无法确定构造类型, 只记日志不释放).
constexpr std::array<TdEventType, 1> kTdExcludedTypes{TdEventType::Unknown};

std::string join_names(const std::vector<std::string_view>& names) {
    std::string joined;
    for (std::string_view name : names) {
        if (!joined.empty()) {
            joined += ", ";
        }
        joined += name;
    }
    return joined;
}

/// 枚举覆盖校验: 已测释放类型 + 显式未入队/预留类型必须恰好覆盖 enum_names 全集.
template <std::size_t N>
void expect_enum_fully_classified(std::string_view enum_label,
                                  const std::array<std::string_view, N>& all_names,
                                  const std::vector<std::string_view>& covered_names,
                                  const std::vector<std::string_view>& excluded_names) {
    std::vector<std::string_view> actual(all_names.begin(), all_names.end());
    std::vector<std::string_view> covered = covered_names;
    std::vector<std::string_view> excluded = excluded_names;
    std::sort(actual.begin(), actual.end());
    std::sort(covered.begin(), covered.end());
    std::sort(excluded.begin(), excluded.end());

    EXPECT_EQ(std::adjacent_find(covered.begin(), covered.end()), covered.end())
        << enum_label << ": duplicate covered members";
    EXPECT_EQ(std::adjacent_find(excluded.begin(), excluded.end()), excluded.end())
        << enum_label << ": duplicate excluded members";

    std::vector<std::string_view> overlap;
    std::set_intersection(covered.begin(), covered.end(), excluded.begin(), excluded.end(),
                          std::back_inserter(overlap));
    EXPECT_TRUE(overlap.empty()) << enum_label
                                 << ": both covered and excluded: " << join_names(overlap);

    std::vector<std::string_view> not_covered;
    std::set_difference(actual.begin(), actual.end(), covered.begin(), covered.end(),
                        std::back_inserter(not_covered));
    std::vector<std::string_view> unclassified;
    std::set_difference(not_covered.begin(), not_covered.end(), excluded.begin(), excluded.end(),
                        std::back_inserter(unclassified));
    EXPECT_TRUE(unclassified.empty())
        << enum_label << ": unclassified member(s): " << join_names(unclassified);

    std::vector<std::string_view> covered_unknown;
    std::set_difference(covered.begin(), covered.end(), actual.begin(), actual.end(),
                        std::back_inserter(covered_unknown));
    std::vector<std::string_view> excluded_unknown;
    std::set_difference(excluded.begin(), excluded.end(), actual.begin(), actual.end(),
                        std::back_inserter(excluded_unknown));
    std::vector<std::string_view> stale = covered_unknown;
    stale.insert(stale.end(), excluded_unknown.begin(), excluded_unknown.end());
    EXPECT_TRUE(stale.empty()) << enum_label << ": entries not in enum: " << join_names(stale);

    std::vector<std::string_view> classified;
    std::set_union(covered.begin(), covered.end(), excluded.begin(), excluded.end(),
                   std::back_inserter(classified));
    EXPECT_EQ(classified, actual) << enum_label << ": coverage mismatch";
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
    EXPECT_EQ(static_cast<int>(TdEventType::OnRspAuthenticate), 100);
    EXPECT_EQ(static_cast<int>(TdEventType::OnRtnOrder), 110);
    EXPECT_EQ(static_cast<int>(TdEventType::OnRtnTrade), 111);
    EXPECT_EQ(static_cast<int>(TdEventType::OnRspTradingAccountPasswordUpdate), 120);
    // #932 出入金两方向回调：编号从 123 起追加，不改旧号。
    EXPECT_EQ(static_cast<int>(TdEventType::OnRspFromFutureToBankByFuture), 123);
    EXPECT_EQ(static_cast<int>(TdEventType::OnRtnFromFutureToBankByFuture), 124);
    EXPECT_EQ(static_cast<int>(TdEventType::OnErrRtnBankToFutureByFuture), 125);
    EXPECT_EQ(static_cast<int>(TdEventType::OnErrRtnFutureToBankByFuture), 126);
    // #933 转账流水查询响应：127 追加，不改旧号。
    EXPECT_EQ(static_cast<int>(TdEventType::OnRspQryTransferSerial), 127);
    // #934 银行余额查询三回调：128/129/130 追加，不改旧号。
    EXPECT_EQ(static_cast<int>(TdEventType::OnRspQueryBankAccountMoneyByFuture), 128);
    EXPECT_EQ(static_cast<int>(TdEventType::OnRtnQueryBankBalanceByFuture), 129);
    EXPECT_EQ(static_cast<int>(TdEventType::OnErrRtnQueryBankBalanceByFuture), 130);
    // #936 银行发起/冲正 10 回调：131-140 追加，不改旧号。
    EXPECT_EQ(static_cast<int>(TdEventType::OnRtnFromBankToFutureByBank), 131);
    EXPECT_EQ(static_cast<int>(TdEventType::OnRtnFromFutureToBankByBank), 132);
    EXPECT_EQ(static_cast<int>(TdEventType::OnRtnRepealFromBankToFutureByBank), 133);
    EXPECT_EQ(static_cast<int>(TdEventType::OnRtnRepealFromFutureToBankByBank), 134);
    EXPECT_EQ(static_cast<int>(TdEventType::OnRtnRepealFromBankToFutureByFuture), 135);
    EXPECT_EQ(static_cast<int>(TdEventType::OnRtnRepealFromFutureToBankByFuture), 136);
    EXPECT_EQ(static_cast<int>(TdEventType::OnRtnRepealFromBankToFutureByFutureManual), 137);
    EXPECT_EQ(static_cast<int>(TdEventType::OnRtnRepealFromFutureToBankByFutureManual), 138);
    EXPECT_EQ(static_cast<int>(TdEventType::OnErrRtnRepealBankToFutureByFutureManual), 139);
    EXPECT_EQ(static_cast<int>(TdEventType::OnErrRtnRepealFutureToBankByFutureManual), 140);
    // ADR 0092 Amend 持仓明细查询响应：141 追加（106 已 retired，不复用旧号）。
    EXPECT_EQ(static_cast<int>(TdEventType::OnRspQryInvestorPositionDetail), 141);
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

// --- TdEvent::delete_data 测试 ---

TEST(TdEventsTest, TdDeleteEventDataOnRtnOrder) {
    // 恰好释放一次 (不是"不崩溃"或"指针被置空")
    expect_freed_exactly_once<OnRtnOrderField>(TdEventType::OnRtnOrder);
}

TEST(TdEventsTest, TdDeleteEventDataOnRspQrySettlementInfo) {
    // 人工清单曾漏掉 122 (#739 引入); 恰好释放一次, 漏 case 会泄漏.
    expect_freed_exactly_once<OnRspQrySettlementInfoField>(TdEventType::OnRspQrySettlementInfo);
}

TEST(TdEventsTest, TdDeleteEventDataOnUnknown) {
    // Unknown 无法确定构造类型, delete_data 只置空 data, 不释放 payload.
    auto* payload = new OnTdFrontConnectedField{};
    TdEvent e{};
    e.type = TdEventType::Unknown;
    e.data = payload;
    g_expected_free_pointer.store(payload, std::memory_order_relaxed);
    g_expected_free_seen.store(false, std::memory_order_relaxed);
    g_track_allocations.store(true, std::memory_order_relaxed);
    e.delete_data();
    g_track_allocations.store(false, std::memory_order_relaxed);
    g_expected_free_pointer.store(nullptr, std::memory_order_relaxed);

    EXPECT_EQ(e.data, nullptr);
    EXPECT_FALSE(g_expected_free_seen.load(std::memory_order_relaxed))
        << "Unknown must not free data";
    delete payload;
}

TEST(TdEventsTest, TdDeleteEventDataOnInvalidValue) {
    // 99 不是 TdEventType 成员, 走 switch 之后的非法数值路径 (不释放、不崩溃、置空 data).
    auto* payload = new OnTdFrontConnectedField{};
    TdEvent e{};
    e.type = static_cast<TdEventType>(99);
    e.data = payload;
    g_expected_free_pointer.store(payload, std::memory_order_relaxed);
    g_expected_free_seen.store(false, std::memory_order_relaxed);
    g_track_allocations.store(true, std::memory_order_relaxed);
    e.delete_data();
    g_track_allocations.store(false, std::memory_order_relaxed);
    g_expected_free_pointer.store(nullptr, std::memory_order_relaxed);

    EXPECT_EQ(e.data, nullptr);
    EXPECT_FALSE(g_expected_free_seen.load(std::memory_order_relaxed))
        << "invalid value must not free data";
    delete payload;
}

// 所有 TD 类型均恰好释放一次 (批量验证; 漏 case 会泄漏并在此失败)
TEST(TdEventsTest, TdDeleteEventDataAllTdTypes) {
    for (const auto& release_case : kTdReleaseCases) {
        release_case.check(release_case.type);
    }
}

// td 版本 FrontConnected/Disconnected (含 account_id) 由 TdEvent::delete_data 释放,
// 与行情源侧同名枚举值对应的 Field 类型分离.
TEST(TdEventsTest, TdDeleteEventDataFrontConnectedAndDisconnected) {
    expect_freed_exactly_once<OnTdFrontConnectedField>(TdEventType::OnFrontConnected);
    expect_freed_exactly_once<OnTdFrontDisconnectedField>(TdEventType::OnFrontDisconnected);
}

// 枚举覆盖校验: 释放用例表 + 显式未入队成员必须恰好覆盖 TdEventType 全集;
// 新增枚举成员未加入 kTdReleaseCases 或 kTdExcludedTypes 时此用例失败.
TEST(TdEventsTest, TdEventTypeCoverage) {
    std::vector<std::string_view> covered_names;
    covered_names.reserve(kTdReleaseCases.size());
    for (const auto& release_case : kTdReleaseCases) {
        const std::string_view name = magic_enum::enum_name(release_case.type);
        ASSERT_FALSE(name.empty()) << "type=" << static_cast<int>(release_case.type);
        covered_names.push_back(name);
    }
    std::vector<std::string_view> excluded_names;
    excluded_names.reserve(kTdExcludedTypes.size());
    for (TdEventType type : kTdExcludedTypes) {
        const std::string_view name = magic_enum::enum_name(type);
        ASSERT_FALSE(name.empty()) << "type=" << static_cast<int>(type);
        excluded_names.push_back(name);
    }
    expect_enum_fully_classified("TdEventType", magic_enum::enum_names<TdEventType>(),
                                 covered_names, excluded_names);
}

// 命名约定 (ADR 0097 Amend #1297): td 域消歧的枚举成员与 Field 统一把 Td 标记置于 On 之后
// (OnTd<Callback>[Field]). magic_enum::enum_name 日志文本随枚举改名由旧名变为新名.
TEST(TdEventsTest, TdEventTypeNamesUseTdAfterOn) {
    const auto names = magic_enum::enum_names<TdEventType>();
    auto has_name = [&](std::string_view name) {
        return std::find(names.begin(), names.end(), name) != names.end();
    };
    EXPECT_TRUE(has_name("OnTdRspUserLogin"));
    EXPECT_TRUE(has_name("OnTdRspError"));
    // 改名不动编号: 新名仍绑定 101 / 121.
    EXPECT_EQ(magic_enum::enum_name(static_cast<TdEventType>(101)), "OnTdRspUserLogin");
    EXPECT_EQ(magic_enum::enum_name(static_cast<TdEventType>(121)), "OnTdRspError");
}
