#ifndef DZTRADER_CTP_TESTS_TD_TEST_HARNESS_H_
#define DZTRADER_CTP_TESTS_TD_TEST_HARNESS_H_

// AccountSession 测试装配（#906 / ADR 0085 决策 2/3；#909 增加测试端泵；#910 增加报单/撤单
// 回报回调映射；#934 增加银行余额查询三回调映射）。
//
// 持有一份 AccountSession、构造工厂创建的假 CTP API、测试后端（FakeCtpBackend）与虚拟时钟
// （VirtualClock）。测试不调用生产 `open()`：假 API 在构造期由工厂创建；测试后端的柜台侧
// 回调（默认 happy path / 故障注入 / 显式脚本）进入待泵队列，由本夹具的泵按虚拟时钟到期
// 时刻交付到公开的 `AccountSession::on_*` 入口（不 sleep、不依赖真实时间、不启真实线程）。
// 报单/撤单回报回调（`OnRspOrderInsert` / `OnRspOrderAction` / `OnErrRtnOrderInsert` /
// `OnErrRtnOrderAction` / `OnRtnOrder` / `OnRtnTrade`）同样按此口径映射；`OnRtnOrder` /
// `OnRtnTrade` 的 `rsp_time` 置默认 `{}`（确定性，不读真实时钟）。银行余额查询回调
// （`OnRspQueryBankAccountMoneyByFuture` / `OnRtnQueryBankBalanceByFuture` /
// `OnErrRtnQueryBankBalanceByFuture`）经同一 `dispatch` 路由到会话对应公开入口。
//
// 泵接口：
// - `pump_one()`：把虚拟时钟推进到最早到期回调的时刻并交付一条（保持同刻到期回调的入队顺序）；
// - `pump_until(pred)`：逐条推进直到谓词成立或队列耗尽（步数上限防脚本自激）；
// - `pump_all()`：交付全部待交付回调（同样随到期时刻推进虚拟时钟）。
// 需要精确控制时序时用 `advance_clock` + `pump_one`，或在构造/推进后直接断言。
// 泵不自动调用 `flush_pending_order_reports_for_test()`：与生产 `TdApi::run` 批量 flush 同形，
// 需要观察订单帧/落库的用例在泵完后显式调用会话的该测试入口。
//
// **析构顺序**：成员声明顺序保证 `session_` 先于 `backend_` / `clock_` 销毁 ——
// `~AccountSession` → `disconnect()` → `api_->Release()` 会回写 `backend_`（假 CTP 库 `Release()`
// 内部 `delete this`）。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

#include <dztrader/core/timer_queue.h>
#include <dztrader/shm/order_id_meta.h>
#include <dztrader/shm/writer.h>

#include "fake_ctp/fake_ctp_backend.h"
#include "fake_ctp/fake_trader_api.h"
#include "td/td_account_session.h"
#include "td/td_ctp_mapping.h"
#include "td/td_events.h"
#include "td/td_query_pacer.h"

namespace dztrader::ctp::test {

// 默认应答延迟与查询通道最小发送间隔必须同源；改其一由编译期失败暴露，
// 避免默认 happy path 在虚拟时钟推进下被 QueryPacer 延后到真实 TimerQueue 定时器。
static_assert(FakeCtpBackend::kDefaultReplyDelay.count() == QueryPacer::kDefaultMinGapMs,
              "fake backend kDefaultReplyDelay must equal QueryPacer::kDefaultMinGapMs");

/// 确定性虚拟时钟（基于 `QueryPacer::TimePoint`；默认 `TimePoint{}`；不读真实时间、不 sleep）。
class VirtualClock {
public:
    using TimePoint = QueryPacer::TimePoint;

    [[nodiscard]] TimePoint now() const noexcept { return now_; }

    /// 当前虚拟时刻（自 `TimePoint{}` 起的毫秒数；测试后端据此给待交付回调排到期时刻）。
    [[nodiscard]] std::int64_t now_ms() const noexcept {
        return std::chrono::duration_cast<std::chrono::milliseconds>(now_.time_since_epoch())
            .count();
    }

    /// 推进虚拟时钟（毫秒）。
    void advance(std::chrono::milliseconds delta) noexcept { now_ += delta; }

private:
    TimePoint now_{};
};

/// 测试夹具：会话 + 假 CTP API / 测试后端 + 虚拟时钟的最小装配。
///
/// 多会话隔离：每个 `TestHarness` 实例持有独立的 `FakeCtpBackend` 与 `VirtualClock`
/// （成员，非静态），实例之间不共享状态；`clock()` 返回构造期已接到 `set_query_clock`
/// 的同一虚拟时钟，测试后端也接到同一时钟。
class TestHarness {
public:
    /// 与 `AccountSession` 同参（无工厂）；构造期经工厂注入假 API，会话建立后接上虚拟时钟。
    TestHarness(std::string account_id,
                shm::OrderIdMeta& order_id_meta,
                shm::MultiWriter& event_writer,
                PersistWriters persist_writers,
                const TdMpmcQueuePtr& event_queue,
                dztrader::core::TimerQueue& timer_queue,
                std::function<void(dztrader::AccountState)> account_state_cb = nullptr,
                AccountSeqAllocator* seq_allocator = nullptr,
                AccountNotifyFn notify = nullptr)
        : session_(std::make_unique<AccountSession>(std::move(account_id),
                                                    order_id_meta,
                                                    event_writer,
                                                    persist_writers,
                                                    event_queue,
                                                    timer_queue,
                                                    std::move(account_state_cb),
                                                    seq_allocator,
                                                    std::move(notify),
                                                    [this]() -> CThostFtdcTraderApi* {
                                                        auto* api = new FakeTraderApi(backend_);
                                                        fake_api_ = api;
                                                        return api;
                                                    })) {
        session_->set_query_clock([this]() { return clock_.now(); });
        backend_.set_clock([this]() { return clock_.now_ms(); });
    }

    TestHarness(const TestHarness&) = delete;
    TestHarness& operator=(const TestHarness&) = delete;
    TestHarness(TestHarness&&) = delete;
    TestHarness& operator=(TestHarness&&) = delete;
    ~TestHarness() = default;

    [[nodiscard]] AccountSession& session() noexcept { return *session_; }
    [[nodiscard]] FakeCtpBackend& backend() noexcept { return backend_; }
    [[nodiscard]] const FakeCtpBackend& backend() const noexcept { return backend_; }
    [[nodiscard]] VirtualClock& clock() noexcept { return clock_; }
    [[nodiscard]] const VirtualClock& clock() const noexcept { return clock_; }
    /// 便捷推进虚拟时钟（毫秒）。
    void advance_clock(std::chrono::milliseconds delta) noexcept { clock_.advance(delta); }
    /// 构造工厂创建的假 API 指针；仅在会话 `api_` 存活期间有效（`disconnect()` / 会话析构
    /// 调 `Release()` 后悬垂，不得解引用）。
    [[nodiscard]] FakeTraderApi* fake_api() noexcept { return fake_api_; }

    // === 测试端泵（#909）===

    /// 把虚拟时钟推进到最早到期回调的时刻并交付一条柜台侧回调给会话的公开 `on_*` 入口。
    /// 无待交付回调时返回 false（不推进时钟）。
    bool pump_one() {
        const auto due = backend_.next_callback_due_ms();
        if (!due.has_value()) {
            return false;
        }
        const std::int64_t now = backend_.now_ms();
        if (*due > now) {
            advance_clock(std::chrono::milliseconds(*due - now));
        }
        auto callback = backend_.take_next_callback(backend_.now_ms());
        if (!callback.has_value()) {
            return false;
        }
        dispatch(*callback);
        return true;
    }

    /// 逐条推进泵直到谓词成立或队列耗尽；步数上限防脚本自激（超限抛异常）。
    /// 返回谓词最终结果。
    template <typename Predicate>
    bool pump_until(Predicate&& predicate, int max_steps = 1024) {
        for (int step = 0; step < max_steps; ++step) {
            if (predicate()) {
                return true;
            }
            if (!pump_one()) {
                return predicate();
            }
        }
        if (predicate()) {
            return true;
        }
        throw std::runtime_error("test harness pump_until exceeded step limit");
    }

    /// 交付全部待交付回调（虚拟时钟随每条到期时刻推进）；返回交付条数。
    /// 回调生成循环失控时抛异常（步数上限）。
    std::size_t pump_all(int max_steps = 4096) {
        std::size_t delivered = 0;
        while (delivered < static_cast<std::size_t>(max_steps) && pump_one()) {
            ++delivered;
        }
        if (backend_.pending_callback_count() != 0) {
            throw std::runtime_error("test harness pump_all exceeded step limit");
        }
        return delivered;
    }

private:
    /// 把一条柜台侧回调转成 `AccountSession` 的公开 SPI 事件入口调用。
    void dispatch(const FakeCallback& callback) {
        const std::string& account_id = session_->account_id();
        switch (callback.kind) {
            case FakeCallbackKind::kFrontConnected:
                session_->on_front_connected();
                return;
            case FakeCallbackKind::kFrontDisconnected:
                session_->on_front_disconnected(callback.disconnect_reason);
                return;
            case FakeCallbackKind::kRspAuthenticate: {
                OnRspAuthenticateField field{};
                field.rsp_authenticate = callback.rsp_authenticate;
                field.rsp_info = callback.rsp_info;
                field.request_id = callback.request_id;
                field.is_last = callback.is_last;
                field.account_id = account_id;
                session_->on_rsp_authenticate(field);
                return;
            }
            case FakeCallbackKind::kRspUserLogin: {
                OnTdRspUserLoginField field{};
                field.rsp_user_login = callback.rsp_user_login;
                field.rsp_info = callback.rsp_info;
                field.request_id = callback.request_id;
                field.is_last = callback.is_last;
                field.days_since_epoch = std::numeric_limits<std::int32_t>::min();
                // 与 TdSpi::OnRspUserLogin 同一转换口径：成功响应才解析交易日。
                // （夹具不经 TdSpi 事件队列；#911 的真 TdSpi→事件队列→TdApi 装配用例兜底。）
                if (field.rsp_info && field.rsp_user_login && field.rsp_info->ErrorID == 0) {
                    const dztrader::Date parsed = parse_ctp_date(field.rsp_user_login->TradingDay);
                    if (parsed == dztrader::Date::INVALID) {
                        field.trading_day_parse_error =
                            std::string("invalid TradingDay: ") + field.rsp_user_login->TradingDay;
                    } else {
                        field.days_since_epoch = parsed.days_since_epoch();
                    }
                }
                field.account_id = account_id;
                session_->on_rsp_user_login(field);
                return;
            }
            case FakeCallbackKind::kRspSettlementInfoConfirm: {
                OnRspSettlementInfoConfirmField field{};
                field.settlement_info_confirm = callback.settlement_confirm;
                field.rsp_info = callback.rsp_info;
                field.request_id = callback.request_id;
                field.is_last = callback.is_last;
                field.account_id = account_id;
                session_->on_rsp_settlement_confirm(field);
                return;
            }
            case FakeCallbackKind::kRspQryInstrument: {
                OnRspQryInstrumentField field{};
                field.instrument = callback.instrument;
                field.rsp_info = callback.rsp_info;
                field.request_id = callback.request_id;
                field.is_last = callback.is_last;
                field.account_id = account_id;
                session_->on_rsp_qry_instrument(field);
                return;
            }
            case FakeCallbackKind::kRspQryInvestorPosition: {
                OnRspQryInvestorPositionField field{};
                field.investor_position = callback.investor_position;
                field.rsp_info = callback.rsp_info;
                field.request_id = callback.request_id;
                field.is_last = callback.is_last;
                field.account_id = account_id;
                session_->on_rsp_qry_investor_position(field);
                return;
            }
            case FakeCallbackKind::kRspQryInvestorPositionDetail: {
                OnRspQryInvestorPositionDetailField field{};
                field.investor_position_detail = callback.investor_position_detail;
                field.rsp_info = callback.rsp_info;
                field.request_id = callback.request_id;
                field.is_last = callback.is_last;
                field.account_id = account_id;
                session_->on_rsp_qry_investor_position_detail(field);
                return;
            }
            case FakeCallbackKind::kRspQryTradingAccount: {
                OnRspQryTradingAccountField field{};
                field.trading_account = callback.trading_account;
                field.rsp_info = callback.rsp_info;
                field.request_id = callback.request_id;
                field.is_last = callback.is_last;
                field.account_id = account_id;
                session_->on_rsp_qry_trading_account(field);
                return;
            }
            case FakeCallbackKind::kRspQryTransferSerial: {
                OnRspQryTransferSerialField field{};
                field.transfer_serial = callback.transfer_serial;
                field.rsp_info = callback.rsp_info;
                field.request_id = callback.request_id;
                field.is_last = callback.is_last;
                field.account_id = account_id;
                session_->on_rsp_qry_transfer_serial(field);
                return;
            }
            case FakeCallbackKind::kRspQrySettlementInfo: {
                OnRspQrySettlementInfoField field{};
                field.settlement_info = callback.settlement_info;
                field.rsp_info = callback.rsp_info;
                field.request_id = callback.request_id;
                field.is_last = callback.is_last;
                field.account_id = account_id;
                session_->on_rsp_qry_settlement_info(field);
                return;
            }
            case FakeCallbackKind::kRspError: {
                OnTdRspErrorField field{};
                field.rsp_info = callback.rsp_info;
                field.request_id = callback.request_id;
                field.account_id = account_id;
                session_->on_rsp_error(field);
                return;
            }
            case FakeCallbackKind::kRspOrderInsert: {
                OnRspOrderInsertField field{};
                field.input_order = callback.input_order;
                field.rsp_info = callback.rsp_info;
                field.request_id = callback.request_id;
                field.is_last = callback.is_last;
                field.account_id = account_id;
                session_->on_rsp_order_insert(field);
                return;
            }
            case FakeCallbackKind::kRspOrderAction: {
                OnRspOrderActionField field{};
                field.input_order_action = callback.input_order_action;
                field.rsp_info = callback.rsp_info;
                field.request_id = callback.request_id;
                field.is_last = callback.is_last;
                field.account_id = account_id;
                session_->on_rsp_order_action(field);
                return;
            }
            case FakeCallbackKind::kErrRtnOrderInsert: {
                OnErrRtnOrderInsertField field{};
                field.input_order = callback.input_order;
                field.rsp_info = callback.rsp_info;
                field.account_id = account_id;
                session_->on_err_rtn_order_insert(field);
                return;
            }
            case FakeCallbackKind::kErrRtnOrderAction: {
                OnErrRtnOrderActionField field{};
                field.order_action = callback.order_action;
                field.rsp_info = callback.rsp_info;
                field.account_id = account_id;
                session_->on_err_rtn_order_action(field);
                return;
            }
            case FakeCallbackKind::kRtnOrder: {
                OnRtnOrderField field{};
                field.order = callback.rtn_order.value_or(CThostFtdcOrderField{});
                field.rsp_time = {};
                field.account_id = account_id;
                session_->on_rtn_order(field);
                return;
            }
            case FakeCallbackKind::kRtnTrade: {
                OnRtnTradeField field{};
                field.trade = callback.rtn_trade.value_or(CThostFtdcTradeField{});
                field.rsp_time = {};
                field.account_id = account_id;
                session_->on_rtn_trade(field);
                return;
            }
            case FakeCallbackKind::kRspUserPasswordUpdate: {
                OnRspUserPasswordUpdateField field{};
                field.password_update = callback.user_password_update;
                field.rsp_info = callback.rsp_info;
                field.request_id = callback.request_id;
                field.is_last = callback.is_last;
                field.account_id = account_id;
                session_->on_rsp_user_password_update(field);
                return;
            }
            case FakeCallbackKind::kRspTradingAccountPasswordUpdate: {
                OnRspTradingAccountPasswordUpdateField field{};
                field.password_update = callback.trading_account_password_update;
                field.rsp_info = callback.rsp_info;
                field.request_id = callback.request_id;
                field.is_last = callback.is_last;
                field.account_id = account_id;
                session_->on_rsp_trading_account_password_update(field);
                return;
            }
            case FakeCallbackKind::kRspFromBankToFuture: {
                OnRspFromBankToFutureByFutureField field{};
                field.req_transfer = callback.req_transfer;
                field.rsp_info = callback.rsp_info;
                field.request_id = callback.request_id;
                field.is_last = callback.is_last;
                field.account_id = account_id;
                session_->on_rsp_transfer(field);
                return;
            }
            case FakeCallbackKind::kRspFromFutureToBank: {
                OnRspFromFutureToBankByFutureField field{};
                field.req_transfer = callback.req_transfer;
                field.rsp_info = callback.rsp_info;
                field.request_id = callback.request_id;
                field.is_last = callback.is_last;
                field.account_id = account_id;
                session_->on_rsp_future_to_bank(field);
                return;
            }
            case FakeCallbackKind::kRtnFromBankToFuture: {
                OnRtnFromBankToFutureByFutureField field{};
                field.rsp_transfer = callback.rsp_transfer.value_or(CThostFtdcRspTransferField{});
                field.account_id = account_id;
                session_->on_rtn_transfer(field);
                return;
            }
            case FakeCallbackKind::kRtnFromFutureToBank: {
                OnRtnFromFutureToBankByFutureField field{};
                field.rsp_transfer = callback.rsp_transfer.value_or(CThostFtdcRspTransferField{});
                field.account_id = account_id;
                session_->on_rtn_future_to_bank(field);
                return;
            }
            case FakeCallbackKind::kErrRtnBankToFuture: {
                OnErrRtnBankToFutureByFutureField field{};
                field.req_transfer = callback.req_transfer;
                field.rsp_info = callback.rsp_info;
                field.account_id = account_id;
                session_->on_err_rtn_bank_to_future(field);
                return;
            }
            case FakeCallbackKind::kErrRtnFutureToBank: {
                OnErrRtnFutureToBankByFutureField field{};
                field.req_transfer = callback.req_transfer;
                field.rsp_info = callback.rsp_info;
                field.account_id = account_id;
                session_->on_err_rtn_future_to_bank(field);
                return;
            }
            case FakeCallbackKind::kRspQueryBankAccountMoneyByFuture: {
                OnRspQueryBankAccountMoneyByFutureField field{};
                field.req_query_account = callback.req_query_account;
                field.rsp_info = callback.rsp_info;
                field.request_id = callback.request_id;
                field.is_last = callback.is_last;
                field.account_id = account_id;
                session_->on_rsp_bank_balance(field);
                return;
            }
            case FakeCallbackKind::kRtnQueryBankBalanceByFuture: {
                OnRtnQueryBankBalanceByFutureField field{};
                field.notify_query_account = callback.notify_query_account;
                field.account_id = account_id;
                session_->on_rtn_bank_balance(field);
                return;
            }
            case FakeCallbackKind::kErrRtnQueryBankBalanceByFuture: {
                OnErrRtnQueryBankBalanceByFutureField field{};
                field.req_query_account = callback.req_query_account;
                field.rsp_info = callback.rsp_info;
                field.account_id = account_id;
                session_->on_err_rtn_bank_balance(field);
                return;
            }
            // #936 银行发起 / 冲正 10 回调
            case FakeCallbackKind::kRtnFromBankToFutureByBank: {
                OnRtnFromBankToFutureByBankField field{};
                field.rsp_transfer = callback.rsp_transfer.value_or(CThostFtdcRspTransferField{});
                field.account_id = account_id;
                session_->on_rtn_bank_to_future_by_bank(field);
                return;
            }
            case FakeCallbackKind::kRtnFromFutureToBankByBank: {
                OnRtnFromFutureToBankByBankField field{};
                field.rsp_transfer = callback.rsp_transfer.value_or(CThostFtdcRspTransferField{});
                field.account_id = account_id;
                session_->on_rtn_future_to_bank_by_bank(field);
                return;
            }
            case FakeCallbackKind::kRtnRepealFromBankToFutureByBank: {
                OnRtnRepealFromBankToFutureByBankField field{};
                field.rsp_repeal = callback.rsp_repeal.value_or(CThostFtdcRspRepealField{});
                field.account_id = account_id;
                session_->on_rtn_repeal_bank_to_future_by_bank(field);
                return;
            }
            case FakeCallbackKind::kRtnRepealFromFutureToBankByBank: {
                OnRtnRepealFromFutureToBankByBankField field{};
                field.rsp_repeal = callback.rsp_repeal.value_or(CThostFtdcRspRepealField{});
                field.account_id = account_id;
                session_->on_rtn_repeal_future_to_bank_by_bank(field);
                return;
            }
            case FakeCallbackKind::kRtnRepealFromBankToFutureByFuture: {
                OnRtnRepealFromBankToFutureByFutureField field{};
                field.rsp_repeal = callback.rsp_repeal.value_or(CThostFtdcRspRepealField{});
                field.account_id = account_id;
                session_->on_rtn_repeal_bank_to_future_by_future(field);
                return;
            }
            case FakeCallbackKind::kRtnRepealFromFutureToBankByFuture: {
                OnRtnRepealFromFutureToBankByFutureField field{};
                field.rsp_repeal = callback.rsp_repeal.value_or(CThostFtdcRspRepealField{});
                field.account_id = account_id;
                session_->on_rtn_repeal_future_to_bank_by_future(field);
                return;
            }
            case FakeCallbackKind::kRtnRepealFromBankToFutureByFutureManual: {
                OnRtnRepealFromBankToFutureByFutureManualField field{};
                field.rsp_repeal = callback.rsp_repeal.value_or(CThostFtdcRspRepealField{});
                field.account_id = account_id;
                session_->on_rtn_repeal_bank_to_future_by_future_manual(field);
                return;
            }
            case FakeCallbackKind::kRtnRepealFromFutureToBankByFutureManual: {
                OnRtnRepealFromFutureToBankByFutureManualField field{};
                field.rsp_repeal = callback.rsp_repeal.value_or(CThostFtdcRspRepealField{});
                field.account_id = account_id;
                session_->on_rtn_repeal_future_to_bank_by_future_manual(field);
                return;
            }
            case FakeCallbackKind::kErrRtnRepealBankToFutureByFutureManual: {
                OnErrRtnRepealBankToFutureByFutureManualField field{};
                field.req_repeal = callback.req_repeal;
                field.rsp_info = callback.rsp_info;
                field.account_id = account_id;
                session_->on_err_rtn_repeal_bank_to_future_by_future_manual(field);
                return;
            }
            case FakeCallbackKind::kErrRtnRepealFutureToBankByFutureManual: {
                OnErrRtnRepealFutureToBankByFutureManualField field{};
                field.req_repeal = callback.req_repeal;
                field.rsp_info = callback.rsp_info;
                field.account_id = account_id;
                session_->on_err_rtn_repeal_future_to_bank_by_future_manual(field);
                return;
            }
        }
    }

    // 成员声明顺序是析构契约的一部分：`session_` 最后声明 → 最先销毁（`~AccountSession`
    // 经 `disconnect()` 写 `backend_`）；`clock_` 声明在 `backend_` 之前，保证 `backend_`
    // 的时钟 lambda（捕获 `this` 读 `clock_`）在销毁期也落在 `clock_` 之前；
    // `backend_` / `clock_` 必须活得比会话久。
    VirtualClock clock_;
    FakeCtpBackend backend_;
    /// 构造工厂创建的假 API（裸指针归会话所有；会话 Release 后悬垂）。
    FakeTraderApi* fake_api_ = nullptr;
    std::unique_ptr<AccountSession> session_;
};

}  // namespace dztrader::ctp::test

#endif  // DZTRADER_CTP_TESTS_TD_TEST_HARNESS_H_
