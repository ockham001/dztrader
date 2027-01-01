// md_subscription_test: dzmd_ctp 订阅/退订场景（#1129）——分批订阅、确认统计、重试直到
// 放弃、退订/退订全部、订阅查询与行情回调写 tick SHM。
//
// 驱动方式：真实 `REQUEST_MD_SUBSCRIBE` / `QUERY_MD_SUBSCRIPTIONS` 帧 + 真实 `MdApi::run()`
// 线程 + 假 MD 库回调泵；订阅参数由临时 `dzmd_ctp.json` 的 `md` section 注入。

#include <gtest/gtest.h>

#include <cfloat>
#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include "md_api_assembly_fixture.h"

namespace dztrader::ctp {
namespace {

using test::FakeMdRequestKind;
using test::FakeMdStep;
using test::MdApiAssemblyFixture;

class MdSubscriptionTest : public MdApiAssemblyFixture {
protected:
    static constexpr const char* kInstanceId = "stg.alpha";

    static SubscribeReq make_req(SubscribeAction action,
                                 std::vector<std::string> instruments,
                                 bool replace = false) {
        SubscribeReq req;
        req.instance_id = kInstanceId;
        req.action = action;
        req.replace = replace;
        req.instruments = std::move(instruments);
        return req;
    }

    /// 发 QUERY_MD_SUBSCRIPTIONS 并经有界条件等待取最新一条 RTN_MD_SUBSCRIPTIONS。
    std::optional<nlohmann::json> query_subscriptions(const nlohmann::json& query) {
        const auto before = ext_inst_json_frames(dztrader::FRAME_RTN_MD_SUBSCRIPTIONS).size();
        if (!write_query_md_subscriptions(query)) {
            return std::nullopt;
        }
        if (!wait_until([this, before] {
                return ext_inst_json_frames(dztrader::FRAME_RTN_MD_SUBSCRIPTIONS).size() > before;
            })) {
            return std::nullopt;
        }
        auto frames = ext_inst_json_frames(dztrader::FRAME_RTN_MD_SUBSCRIPTIONS);
        if (frames.empty()) {
            return std::nullopt;
        }
        return frames.back();
    }

    bool has_subscribed_count(int expected, int subscribed) {
        const auto status = latest_md_status();
        return status.is_object() && status.value("expected_subscribe_count", -1) == expected &&
               status.value("subscribed_count", -1) == subscribed;
    }
};

TEST_F(MdSubscriptionTest, SubscribeBatchesAndConfirmsAllInstruments) {
    start_gateway();
    ASSERT_TRUE(connect_and_login_success());
    const std::vector<std::string> insts = {"IF2506", "IC2506", "IH2506", "IM2506", "T2506"};
    ASSERT_TRUE(write_subscribe_req(make_req(SubscribeAction::Subscribe, insts)));

    ASSERT_TRUE(wait_until([this] { return subscribe_requests().size() >= 3; }));
    const auto sub_reqs = subscribe_requests();
    ASSERT_EQ(sub_reqs.size(), 3u);
    EXPECT_EQ(sub_reqs[0].instruments, (std::vector<std::string>{"IF2506", "IC2506"}));
    EXPECT_EQ(sub_reqs[1].instruments, (std::vector<std::string>{"IH2506", "IM2506"}));
    EXPECT_EQ(sub_reqs[2].instruments, (std::vector<std::string>{"T2506"}));
    EXPECT_EQ(pending_callback_count(), 5u);

    pump_all();
    ASSERT_TRUE(wait_until([this] { return has_subscribed_count(5, 5); }));

    auto rsp_opt = query_subscriptions(nlohmann::json{{"instruments", insts}});
    ASSERT_TRUE(rsp_opt.has_value());
    const auto& rsp = *rsp_opt;
    EXPECT_EQ(rsp.value("returned_count", -1), 5);
    EXPECT_EQ(rsp.value("total_matched", -1), 5);
    EXPECT_FALSE(rsp.value("truncated", true));
    EXPECT_TRUE(rsp["error"].is_null());
    ASSERT_EQ(rsp["subscriptions"].size(), 5u);
    for (std::size_t i = 0; i < insts.size(); ++i) {
        const auto& item = rsp["subscriptions"][i];
        EXPECT_EQ(item.value("instrument", std::string{}), insts[i]);
        EXPECT_EQ(item.value("sub_state", std::string{}), "Subscribed");
        ASSERT_EQ(item["subscribers"].size(), 1u);
        EXPECT_EQ(item["subscribers"][0], kInstanceId);
    }
}

TEST_F(MdSubscriptionTest, SubscribeRetriesBatchesUntilGiveUp) {
    seed_.subscribe_batch_size = 2;
    seed_.subscribe_batch_delay_ms = 0;
    seed_.sub_check_interval_ms = 1;
    seed_.sub_max_retry = 1;
    for (int i = 0; i < 4; ++i) {
        backend().push_step(FakeMdRequestKind::kSubscribeMarketData, FakeMdStep::timeout());
    }
    start_gateway();
    ASSERT_TRUE(connect_and_login_success());
    const std::size_t status_before = count_frames(dztrader::FRAME_RTN_MD_STATUS);

    const std::vector<std::string> insts = {"IF2506", "IC2506", "IH2506"};
    ASSERT_TRUE(write_subscribe_req(make_req(SubscribeAction::Subscribe, insts)));

    ASSERT_TRUE(wait_until([this] { return subscribe_requests().size() == 4; }));
    ASSERT_TRUE(wait_until([this, status_before] {
        return count_frames(dztrader::FRAME_RTN_MD_STATUS) > status_before;
    }));
    const auto sub_reqs = subscribe_requests();
    ASSERT_EQ(sub_reqs.size(), 4u);
    EXPECT_EQ(sub_reqs[0].instruments, (std::vector<std::string>{"IF2506", "IC2506"}));
    EXPECT_EQ(sub_reqs[1].instruments, (std::vector<std::string>{"IH2506"}));
    EXPECT_EQ(sub_reqs[2].instruments, (std::vector<std::string>{"IC2506", "IF2506"}));
    EXPECT_EQ(sub_reqs[3].instruments, (std::vector<std::string>{"IH2506"}));
    EXPECT_EQ(pending_callback_count(), 0u);
    const auto status = latest_md_status();
    ASSERT_TRUE(status.is_object());
    EXPECT_EQ(status.value("expected_subscribe_count", -1), 3);
    EXPECT_EQ(status.value("subscribed_count", -1), 0);

    auto rsp_opt = query_subscriptions(nlohmann::json{{"instruments", insts}});
    ASSERT_TRUE(rsp_opt.has_value());
    ASSERT_EQ((*rsp_opt)["subscriptions"].size(), 3u);
    for (const auto& item : (*rsp_opt)["subscriptions"]) {
        EXPECT_EQ(item.value("sub_state", std::string{}), "NotRequested");
    }
}

TEST_F(MdSubscriptionTest, UnsubscribeBatchesAndClearsSubscribers) {
    start_gateway();
    ASSERT_TRUE(connect_and_login_success());
    const std::vector<std::string> insts = {"IF2506", "IC2506", "IH2506"};
    ASSERT_TRUE(write_subscribe_req(make_req(SubscribeAction::Subscribe, insts)));
    ASSERT_TRUE(wait_until([this] { return subscribe_requests().size() == 2; }));
    pump_all();
    ASSERT_TRUE(wait_until([this] { return has_subscribed_count(3, 3); }));

    ASSERT_TRUE(write_subscribe_req(make_req(SubscribeAction::Unsubscribe, insts)));
    ASSERT_TRUE(wait_until([this] { return unsubscribe_requests().size() == 2; }));
    const auto unsub_reqs = unsubscribe_requests();
    ASSERT_EQ(unsub_reqs.size(), 2u);
    EXPECT_EQ(unsub_reqs[0].instruments, (std::vector<std::string>{"IF2506", "IC2506"}));
    EXPECT_EQ(unsub_reqs[1].instruments, (std::vector<std::string>{"IH2506"}));
    EXPECT_EQ(pending_callback_count(), 3u);
    pump_all();

    auto rsp_opt = query_subscriptions(nlohmann::json{{"instruments", insts}});
    ASSERT_TRUE(rsp_opt.has_value());
    ASSERT_EQ((*rsp_opt)["subscriptions"].size(), 3u);
    for (const auto& item : (*rsp_opt)["subscriptions"]) {
        EXPECT_EQ(item.value("sub_state", std::string{}), "NotRequested");
        EXPECT_TRUE(item["subscribers"].empty());
    }
}

TEST_F(MdSubscriptionTest, UnsubscribeAllBatchesAndClearsSubscribers) {
    start_gateway();
    ASSERT_TRUE(connect_and_login_success());
    const std::vector<std::string> insts = {"IF2506", "IC2506", "IH2506"};
    ASSERT_TRUE(write_subscribe_req(make_req(SubscribeAction::Subscribe, insts)));
    ASSERT_TRUE(wait_until([this] { return subscribe_requests().size() == 2; }));
    pump_all();
    ASSERT_TRUE(wait_until([this] { return has_subscribed_count(3, 3); }));

    ASSERT_TRUE(write_subscribe_req(make_req(SubscribeAction::UnsubscribeAll, {})));
    ASSERT_TRUE(wait_until([this] { return unsubscribe_requests().size() == 2; }));
    EXPECT_EQ(pending_callback_count(), 3u);
    pump_all();

    auto rsp_opt = query_subscriptions(nlohmann::json{{"instruments", insts}});
    ASSERT_TRUE(rsp_opt.has_value());
    ASSERT_EQ((*rsp_opt)["subscriptions"].size(), 3u);
    for (const auto& item : (*rsp_opt)["subscriptions"]) {
        EXPECT_EQ(item.value("sub_state", std::string{}), "NotRequested");
        EXPECT_TRUE(item["subscribers"].empty());
    }
}

TEST_F(MdSubscriptionTest, QuerySubscriptionsErrorAndUnsuccessfulMode) {
    start_gateway();
    ASSERT_TRUE(connect_and_login_success());

    auto ok_opt = query_subscriptions(nlohmann::json{{"query", "unsuccessful"}});
    ASSERT_TRUE(ok_opt.has_value());
    EXPECT_TRUE((*ok_opt)["error"].is_null());
    EXPECT_EQ((*ok_opt).value("returned_count", -1), 0);

    auto bad_opt = query_subscriptions(nlohmann::json{{"query", "bogus"}});
    ASSERT_TRUE(bad_opt.has_value());
    EXPECT_EQ((*bad_opt).value("error", std::string{}), "unknown_query");
    EXPECT_EQ((*bad_opt).value("returned_count", -1), 0);
    EXPECT_EQ((*bad_opt).value("total_matched", -1), 0);
}

TEST_F(MdSubscriptionTest, DepthMarketDataCallbackWritesTickFrame) {
    start_gateway();
    ASSERT_TRUE(connect_and_login_success());

    CThostFtdcDepthMarketDataField depth{};
    set_ctp_text(depth.InstrumentID, "IF2506");
    set_ctp_text(depth.ExchangeID, "CFFEX");
    set_ctp_text(depth.TradingDay, "20261009");
    set_ctp_text(depth.UpdateTime, "09:30:45");
    depth.LastPrice = 3900.5;
    depth.OpenPrice = 3890.0;
    depth.HighestPrice = 3910.0;
    depth.LowestPrice = 3880.0;
    depth.PreClosePrice = 3895.0;
    depth.Volume = 12;
    depth.Turnover = 4680600.0;
    depth.OpenInterest = 100.0;
    depth.UpdateMillisec = 500;
    depth.BidPrice1 = 3900.0;
    depth.AskPrice1 = 3901.0;
    depth.UpperLimitPrice = 4200.0;
    depth.LowerLimitPrice = 3500.0;
    backend().inject_rtn_depth_market_data(depth);
    pump_all();

    const auto ticks = read_tick_frames();
    ASSERT_EQ(ticks.size(), 1u);
    EXPECT_EQ(std::string(ticks[0].instrument_id), "IF2506");
    EXPECT_EQ(ticks[0].date, dztrader::Date{trading_day_to_days("20261009")});
    EXPECT_EQ(ticks[0].time, dztrader::Time{9 * 3600 + 30 * 60 + 45});
    EXPECT_DOUBLE_EQ(ticks[0].last_price, 3900.5);
    EXPECT_EQ(ticks[0].volume, 12);
    EXPECT_EQ(ticks[0].subseconds, 500 * 1000);
    EXPECT_EQ(ticks[0].open_interest, 100);
    EXPECT_DOUBLE_EQ(ticks[0].turnover, 4680600.0);
    EXPECT_DOUBLE_EQ(ticks[0].bid_price[0], 3900.0);
    EXPECT_DOUBLE_EQ(ticks[0].ask_price[0], 3901.0);

    // 无有效价格（DBL_MAX）的行情被生产 MdSpi 过滤，不写 tick 帧。
    CThostFtdcDepthMarketDataField bad = depth;
    bad.LastPrice = DBL_MAX;
    backend().inject_rtn_depth_market_data(bad);
    pump_all();
    EXPECT_TRUE(read_tick_frames().empty());
}

}  // namespace
}  // namespace dztrader::ctp
