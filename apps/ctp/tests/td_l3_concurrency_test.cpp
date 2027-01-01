// L3 并发 / 延迟乱序专项（#911；spec #905 用户故事 29 / AC「1–2 条 L3 真实回调线程/队列并发或
// 延迟乱序专项用例」）。
//
// 本文件只有 2 条用例，是 pilot 里唯一显式启真实回调线程的地方；其余单测保持单线程
// 确定性（既有持久化/日志屏障集成用例的历史线程边界不在本票扩大，见
// docs/components/dztd_ctp.md 测试边界段）。两条用例都走真实 `TdApi` 公开入口 + 真实
// 事件通道帧 + 真实 `TdSpi` 回调线程 → 共享 MPMC 事件队列 → `TdApi::run()` 单消费者：
// 1. 多真实回调线程并发推送外部单 `OnRtnOrder`，验证共享队列不丢事件、不重复、不串账户；
// 2. 两个真实回调线程以确定性握手制造「成交先于委托回报 + 延迟重复成交 + 跨单乱序」，
//    验证乱序/重复到达后状态机与持久化终态收敛（不依赖线程调度顺序，结果确定）。

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <format>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/core_struct.h>
#include <dztrader/types.h>
#include <dztrader/platform/strategy_identity.h>
#include <dztrader/structs.h>

#include "td_api_assembly_fixture.h"

namespace dztrader::ctp {
namespace {

using test::TdApiAssemblyFixture;

class TdL3ConcurrencyTest : public TdApiAssemblyFixture {};

/// 等待两个真实回调线程同时起跑的栅栏（直接复用 mutex/condition_variable，不用 sleep）。
struct StartGate {
    std::mutex mutex;
    std::condition_variable cv;
    int ready = 0;
    int participants = 0;

    explicit StartGate(int count)
        : participants(count) {}

    void arrive_and_wait() {
        std::unique_lock<std::mutex> lock(mutex);
        ++ready;
        cv.notify_all();
        cv.wait(lock, [this] { return ready == participants; });
    }
};

TEST_F(TdL3ConcurrencyTest, ConcurrentCallbackThreadsPushExternalOrdersThroughSharedQueue) {
    ASSERT_TRUE(connect_and_login_to_ready())
        << "login chain must reach Ready before concurrent callback storm (last state="
        << latest_td_state() << ")";
    CThostFtdcTraderSpi* const spi_ptr = spi();
    ASSERT_NE(spi_ptr, nullptr);

    constexpr int kThreads = 4;
    constexpr int kOrdersPerThread = 16;
    constexpr int kTotalOrders = kThreads * kOrdersPerThread;

    StartGate gate(kThreads);
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int thread_index = 0; thread_index < kThreads; ++thread_index) {
        threads.emplace_back([this, spi_ptr, thread_index, &gate] {
            gate.arrive_and_wait();
            for (int i = 0; i < kOrdersPerThread; ++i) {
                const int index = thread_index * kOrdersPerThread + i + 1;
                const std::string order_ref = std::format("{:012d}", index);
                const std::string order_sys_id = std::format("  {:010d}", index);
                // 每条回报都是真实 TdSpi 虚方法调用：在线程内分配事件并 push 进共享 MPMC
                // 队列（与多账户 SPI 线程并发写同一队列同形），随后由 TdApi 单消费者处理。
                CThostFtdcOrderField order = test::make_external_rtn_order(
                    order_ref.c_str(), order_sys_id.c_str(), THOST_FTDC_OST_NoTradeQueueing, 1, 0);
                spi_ptr->OnRtnOrder(&order);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }

    const auto external_reports = [this] {
        std::vector<dztrader::OrderReport> result;
        for (const auto& report : order_report_frames()) {
            if (std::string(report.strategy_id) == dztrader::platform::STRATEGY_ID_EXTERNAL) {
                result.push_back(report);
            }
        }
        return result;
    };
    ASSERT_TRUE(wait_until(
        [&] {
            return static_cast<int>(external_reports().size()) == kTotalOrders &&
                   scalar_int("SELECT COUNT(*) FROM orders WHERE strategy_id='/external'") ==
                       kTotalOrders;
        },
        std::chrono::seconds(20)))
        << "all " << kTotalOrders << " concurrent callbacks must reach TdApi and persist; "
        << "frames=" << external_reports().size() << " state=" << latest_td_state();

    // SHM 可观察面：帧数 = 回调数、无重复无丢失、账号/合约/状态/序号正确。
    const auto reports = external_reports();
    ASSERT_EQ(static_cast<int>(reports.size()), kTotalOrders);
    std::vector<std::int64_t> order_ids;
    order_ids.reserve(reports.size());
    for (std::size_t i = 0; i < reports.size(); ++i) {
        EXPECT_EQ(std::string(reports[i].account_id), kAccountId);
        EXPECT_EQ(std::string(reports[i].instrument_id), "IF2506");
        EXPECT_EQ(std::string(reports[i].strategy_id), dztrader::platform::STRATEGY_ID_EXTERNAL);
        EXPECT_EQ(reports[i].status, dztrader::OrderStatus::NotTraded);
        EXPECT_EQ(reports[i].volume, 1);
        order_ids.push_back(reports[i].order_id);
        if (i > 0) {
            EXPECT_GT(reports[i].seq, reports[i - 1].seq)
                << "order report seq must be strictly increasing in frame order";
        }
    }
    std::sort(order_ids.begin(), order_ids.end());
    EXPECT_EQ(static_cast<int>(std::unique(order_ids.begin(), order_ids.end()) - order_ids.begin()),
              kTotalOrders)
        << "each concurrent callback must get its own order_id (no merging/loss)";

    // SQLite 可观察面：全部 64 笔外部单落库、本账户无串号、每条 OrderSysID 唯一。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE strategy_id='/external' AND "
                         "account_id='acc1'"),
              kTotalOrders);
    EXPECT_EQ(scalar_int("SELECT COUNT(DISTINCT order_id) FROM orders"), kTotalOrders);
    EXPECT_EQ(scalar_int("SELECT COUNT(DISTINCT json_extract(ext, '$.order_sys_id')) FROM orders"),
              kTotalOrders);
    EXPECT_EQ(latest_td_state(), "Ready") << "callback storm must not disturb Ready state";

    shutdown_via_frame_and_join();
}

TEST_F(TdL3ConcurrencyTest, OutOfOrderAndDelayedCallbacksFromTwoThreadsConverge) {
    ASSERT_TRUE(connect_and_login_to_ready())
        << "login chain must reach Ready before out-of-order callbacks (last state="
        << latest_td_state() << ")";
    CThostFtdcTraderSpi* const spi_ptr = spi();
    ASSERT_NE(spi_ptr, nullptr);

    // 通过真实 TD_ORDER_REQ 帧下两笔本地单（父单登记与 order_ref 映射由生产路径建立，
    // 才能在成交先于委托回报时按唯一 OrderRef 归属本地单）。
    ASSERT_TRUE(write_order_req(test::make_order_req(9011, 2)));
    ASSERT_TRUE(wait_until([this] {
        auto guard = backend().lock();
        return backend().order_insert_requests.size() == 1;
    }));
    CThostFtdcInputOrderField input1{};
    {
        auto guard = backend().lock();
        input1 = backend().order_insert_requests[0].field;
    }
    ASSERT_TRUE(write_order_req(test::make_order_req(9012, 1)));
    ASSERT_TRUE(wait_until([this] {
        auto guard = backend().lock();
        return backend().order_insert_requests.size() == 2;
    }));
    CThostFtdcInputOrderField input2{};
    {
        auto guard = backend().lock();
        input2 = backend().order_insert_requests[1].field;
    }

    CThostFtdcTradeField trade1 = test::make_rtn_trade_for_input(input1, "T9101", 1, 3910.0);
    CThostFtdcOrderField order1_report = test::make_rtn_order_for_input(
        input1, THOST_FTDC_OST_PartTradedQueueing, 1, "    900911", kTradingDayText, "09:30:47");
    CThostFtdcOrderField order2_not_traded = test::make_rtn_order_for_input(
        input2, THOST_FTDC_OST_NoTradeQueueing, 0, "    900912", kTradingDayText, "09:30:45");
    CThostFtdcTradeField trade2 = test::make_rtn_trade_for_input(input2, "T9102", 1, 3900.0);
    CThostFtdcOrderField order2_all_traded = test::make_rtn_order_for_input(
        input2, THOST_FTDC_OST_AllTraded, 1, "    900912", kTradingDayText, "09:30:46");

    // 确定性延迟/乱序编排（两个真实回调线程，无墙钟 sleep）：
    // 线程 A：先推 order1 的成交（成交先于委托回报），等线程 B 把 order2 的委托/成交/
    //         全成回报推完，再推同一笔成交的重复回报（延迟到达，应被 TradeID 去重），
    //         最后推延迟的 order1 委托回报（PartTraded）；
    // 线程 B：按正常顺序推 order2 的 NoTrade → 成交 → AllTraded，然后通知线程 A。
    // 跨线程入队顺序可任意交错，但每个线程内 FIFO 由 MPMC 队列保持；终态与 TdApi 消费
    // 顺序无关（本地单按 OrderRef 映射、成交按 (trading_day, trade_id) 去重）。
    std::mutex handshake_mutex;
    std::condition_variable handshake_cv;
    bool order2_pushed = false;
    StartGate gate(2);
    std::thread thread_a([&] {
        gate.arrive_and_wait();
        spi_ptr->OnRtnTrade(&trade1);
        {
            std::unique_lock<std::mutex> lock(handshake_mutex);
            handshake_cv.wait(lock, [&] { return order2_pushed; });
        }
        CThostFtdcTradeField duplicate_trade1 = trade1;
        spi_ptr->OnRtnTrade(&duplicate_trade1);
        spi_ptr->OnRtnOrder(&order1_report);
    });
    std::thread thread_b([&] {
        gate.arrive_and_wait();
        spi_ptr->OnRtnOrder(&order2_not_traded);
        spi_ptr->OnRtnTrade(&trade2);
        spi_ptr->OnRtnOrder(&order2_all_traded);
        {
            std::lock_guard<std::mutex> lock(handshake_mutex);
            order2_pushed = true;
        }
        handshake_cv.notify_all();
    });
    thread_a.join();
    thread_b.join();

    ASSERT_TRUE(wait_until(
        [&] {
            bool saw_order1_final = false;
            bool saw_order2_final = false;
            for (const auto& report : order_report_frames()) {
                if (report.order_id == 9011 && report.status == dztrader::OrderStatus::PartTraded &&
                    report.avg_price == 3910.0) {
                    saw_order1_final = true;
                }
                if (report.order_id == 9012 && report.status == dztrader::OrderStatus::AllTraded &&
                    report.avg_price == 3900.0) {
                    saw_order2_final = true;
                }
            }
            return saw_order1_final && saw_order2_final && trade_report_frames().size() == 2 &&
                   scalar_int("SELECT COUNT(*) FROM trades") == 2 &&
                   scalar_int("SELECT status FROM orders WHERE order_id=9011") ==
                       static_cast<int>(dztrader::OrderStatus::PartTraded) &&
                   scalar_int("SELECT status FROM orders WHERE order_id=9012") ==
                       static_cast<int>(dztrader::OrderStatus::AllTraded);
        },
        std::chrono::seconds(20)))
        << "out-of-order callbacks must converge to deterministic final state; state="
        << latest_td_state();

    // 成交回报：重复 T9101 被 (trading_day, trade_id) 去重，仅 2 条成交帧/行。
    const auto trades = trade_report_frames();
    ASSERT_EQ(trades.size(), 2u);
    for (const auto& report : trades) {
        const std::string trade_id(report.trade_id);
        if (trade_id == "T9101") {
            EXPECT_EQ(report.order_id, 9011);
            EXPECT_EQ(report.volume, 1);
            EXPECT_DOUBLE_EQ(report.price, 3910.0);
        } else if (trade_id == "T9102") {
            EXPECT_EQ(report.order_id, 9012);
            EXPECT_EQ(report.volume, 1);
            EXPECT_DOUBLE_EQ(report.price, 3900.0);
        } else {
            ADD_FAILURE() << "unexpected trade_id in TRADE_REPORT frames: " << trade_id;
        }
    }

    // SQLite 终态：两笔本地单各一行，状态/累计成交/均价按乱序到达后的最终事实收敛。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 2);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades"), 2);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades WHERE trade_id='T9101'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades WHERE trade_id='T9102'"), 1);
    EXPECT_EQ(scalar_int("SELECT order_id FROM trades WHERE trade_id='T9101'"), 9011);
    EXPECT_EQ(scalar_int("SELECT order_id FROM trades WHERE trade_id='T9102'"), 9012);
    EXPECT_EQ(scalar_int("SELECT status FROM orders WHERE order_id=9011"),
              static_cast<int>(dztrader::OrderStatus::PartTraded));
    EXPECT_EQ(scalar_int("SELECT volume_traded FROM orders WHERE order_id=9011"), 1);
    EXPECT_EQ(scalar_int("SELECT volume FROM orders WHERE order_id=9011"), 2);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT avg_price FROM orders WHERE order_id=9011"), 3910.0);
    EXPECT_EQ(scalar_int("SELECT status FROM orders WHERE order_id=9012"),
              static_cast<int>(dztrader::OrderStatus::AllTraded));
    EXPECT_EQ(scalar_int("SELECT volume_traded FROM orders WHERE order_id=9012"), 1);
    EXPECT_EQ(scalar_int("SELECT volume FROM orders WHERE order_id=9012"), 1);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT avg_price FROM orders WHERE order_id=9012"), 3900.0);
    EXPECT_EQ(latest_td_state(), "Ready");

    shutdown_via_frame_and_join();
}

}  // namespace
}  // namespace dztrader::ctp
