// 报单 / 撤单回报协议场景（#910）：由假 CTP 测试后端的脚本步骤 / 故障注入 / 显式回调注入
// 与测试端泵、虚拟时钟驱动；无 sleep、无真实时间等待、不读会话私有成员。
//
// 覆盖范围：
// - 报单录入同步拒绝（OnRspOrderInsert）：请求字段、通知（WARN / popup=true / 账户展示名与
//   CTP 原始错误码与原文）、REJECTED 聚合行与 ext.error_id/error_msg/remark、预冻结释放、
//   SHM 帧；唯一匹配回落与多义定位失败；
// - 撤单同步拒绝（OnRspOrderAction）：请求记录、通知 WARN/popup=false、订单行不变；
// - 异步错误回报（OnErrRtnOrderInsert / OnErrRtnOrderAction）：脚本 step 与 inject_callback
//   两路，以及缺 rsp_info / ErrorID=0 / 缺 input_order / 未知 OrderRef 边界；
// - 实时委托回报 OnRtnOrder 生命周期：NoTradeQueueing → PartTradedQueueing → AllTraded、
//   部分成交后 Canceled 的终态与 volume_canceled / 冻结释放、未知状态码 'Z' 与 Unknown('a')；
// - 实时成交回报 OnRtnTrade：trades 行 / 帧、orders.avg_price 刷新与帧序、持仓增量、
//   重复 TradeID 去重、成交先于委托回报时按唯一 OrderRef 归属本地单；
// - 外部单识别：未知 OrderRef 的 OnRtnOrder 建外部单（/external）、撤单方式 A、外部成交
//   归属同一外部 order_id；未知 OrderRef 的 OnErrRtnOrderInsert 不建外部单；
// - 跨交易日 OnRtnOrder / OnRtnTrade 丢弃：ERROR+popup 通知、一次性登出请求、无行无帧。
//
// 覆盖边界（#910）：本文件只覆盖报单 / 撤单回报协议面。会话生命周期类场景（断线 / 重连、
// 多账户隔离、连接超时、查询看门狗）见 td_session_lifecycle_test.cpp；**持仓查询 5 分钟
// 看门狗**（kPositionQueryTimeout）没有缩时测试入口，同样不在本文件覆盖；登录链各步拒绝 /
// 查询通道见 td_login_chain_test.cpp / td_query_channel_test.cpp。回报会置脏资金刷新并排定
// 定时器，本文件不假设 timer_queue_ 为空、也不做真实时间等待。
//
// 断言口径：只读公开可观察面（backend() 请求记录、notifications_、SQLite 行、SHM 帧、
// unknown_enum_counts()、take_cross_day_logout_request()）；CTP ErrorMsg 只用 ASCII 正文，
// 不对含平台编码转换的整串做全等断言。
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <dztrader/core/core_struct.h>  // dztrader::OrderReq
#include <dztrader/platform/strategy_identity.h>
#include <dztrader/shm/frame_view.h>  // shm::FrameView
#include <dztrader/structs.h>  // dztrader::OrderReport / dztrader::TradeReport / dztrader::PositionInfo

#include "td_scenario_fixture.h"

namespace dztrader::ctp {
namespace {

using test::FakeCallback;
using test::FakeCallbackKind;
using test::FakeRequestKind;
using test::FakeStep;
using test::TdScenarioFixture;

/// 登录响应 MaxOrderRef="0"：on_rsp_user_login 把 order_ref_ 同步成 sync_order_ref(0, 0)=1，
/// place_order 每条 leg 先 `++order_ref_`，所以本会话第一条 leg 的 OrderRef 是 2（12 位补零）。
constexpr const char* kFirstOrderRef = "000000000002";
constexpr const char* kNextDayText = "20261012";

/// 一条柜台错误响应（ASCII 正文：CTP ErrorMsg 按 GBK 解码，非 ASCII 字面量会让期望值依赖
/// 平台字节；编码转换本身由 libs/core 的 encoding_test 覆盖）。
CThostFtdcRspInfoField rsp_info(int error_id, const char* message) {
    CThostFtdcRspInfoField info{};
    info.ErrorID = error_id;
    std::strcpy(info.ErrorMsg, message);
    return info;
}

/// 一条回显某个报单请求的实时委托回报（OrderRef 等路由字段与请求一致）。
CThostFtdcOrderField order_report_for_input(const CThostFtdcInputOrderField& in,
                                            char order_status,
                                            int32_t volume_traded,
                                            const char* order_sys_id,
                                            const char* update_time = "09:30:45") {
    CThostFtdcOrderField o{};
    std::strcpy(o.BrokerID, "9999");
    std::strcpy(o.InvestorID, "acc1");
    std::strcpy(o.InstrumentID, in.InstrumentID);
    std::strcpy(o.ExchangeID, in.ExchangeID);
    std::strcpy(o.OrderRef, in.OrderRef);
    std::strcpy(o.OrderSysID, order_sys_id);
    std::strcpy(o.TradingDay, "20261009");
    o.FrontID = 1;
    o.SessionID = 1;
    o.Direction = in.Direction;
    o.CombOffsetFlag[0] = in.CombOffsetFlag[0];
    o.OrderPriceType = in.OrderPriceType;
    o.LimitPrice = in.LimitPrice;
    o.VolumeTotalOriginal = in.VolumeTotalOriginal;
    o.VolumeTraded = volume_traded;
    o.OrderStatus = order_status;
    std::strcpy(o.InsertTime, "09:30:45");
    std::strcpy(o.UpdateTime, update_time);
    return o;
}

/// 一条与任何本地请求无关的委托回报（外部单 / 跨交易日报酬场景）。
CThostFtdcOrderField rtn_order_field(const char* order_ref,
                                     char order_status,
                                     int32_t volume,
                                     int32_t volume_traded,
                                     const char* order_sys_id,
                                     const char* trading_day,
                                     const char* update_time = "09:30:45") {
    CThostFtdcOrderField o{};
    std::strcpy(o.BrokerID, "9999");
    std::strcpy(o.InvestorID, "acc1");
    std::strcpy(o.InstrumentID, "IF2506");
    std::strcpy(o.ExchangeID, "CFFEX");
    std::strcpy(o.OrderRef, order_ref);
    std::strcpy(o.OrderSysID, order_sys_id);
    std::strcpy(o.TradingDay, trading_day);
    o.FrontID = 1;
    o.SessionID = 1;
    o.Direction = THOST_FTDC_D_Buy;
    o.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
    o.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    o.LimitPrice = 3900.0;
    o.VolumeTotalOriginal = volume;
    o.VolumeTraded = volume_traded;
    o.OrderStatus = order_status;
    std::strcpy(o.InsertTime, "09:30:45");
    std::strcpy(o.UpdateTime, update_time);
    return o;
}

/// 一条实时成交回报（IF2506 / CFFEX；开平与方向由调用方指定）。
CThostFtdcTradeField trade_field(const char* order_ref,
                                 const char* order_sys_id,
                                 const char* trade_id,
                                 int32_t volume,
                                 double price,
                                 const char* trading_day = "20261009",
                                 const char* trade_time = "10:00:00") {
    CThostFtdcTradeField t{};
    std::strcpy(t.BrokerID, "9999");
    std::strcpy(t.InvestorID, "acc1");
    std::strcpy(t.InstrumentID, "IF2506");
    std::strcpy(t.ExchangeID, "CFFEX");
    std::strcpy(t.TradeID, trade_id);
    std::strcpy(t.OrderRef, order_ref);
    std::strcpy(t.OrderSysID, order_sys_id);
    std::strcpy(t.TradingDay, trading_day);
    std::strcpy(t.TradeTime, trade_time);
    t.Direction = THOST_FTDC_D_Buy;
    t.OffsetFlag = THOST_FTDC_OF_Open;
    t.Volume = volume;
    t.Price = price;
    t.SettlementID = 11;
    t.BrokerOrderSeq = 7;
    t.SequenceNo = 3;
    return t;
}

class TdOrderReportTest : public TdScenarioFixture {
protected:
    using Frames = std::vector<std::unique_ptr<std::byte[]>>;

    /// 走默认 happy 登录链到 Ready，清掉登录期通知并读走登录帧（后续只断言本用例动作的帧）。
    void ready_with_login() {
        begin_login_from_connected();
        ASSERT_TRUE(pump_to_ready()) << "the default happy login chain must reach Ready";
        ASSERT_EQ(session_->state(), TdState::Ready);
        notifications_.clear();
        (void)take_frames();
    }

    /// 一条合法的限价单（IF2506 / 3900）。
    static dztrader::OrderReq make_req(dztrader::Direction direction,
                                       dztrader::PositionEffect effect,
                                       dztrader::OrderId order_id,
                                       int32_t volume = 1) {
        dztrader::OrderReq r{};
        r.order_id = order_id;
        std::strcpy(r.strategy_id, "strat1");
        std::strcpy(r.account_id, "acc1");
        std::strcpy(r.instrument_id, "IF2506");
        r.price = 3900.0;
        r.volume = volume;
        r.direction = direction;
        r.price_type = dztrader::PriceType::Limit;
        r.position_effect = effect;
        return r;
    }

    int64_t current_seq(int64_t order_id) {
        return scalar_int("SELECT seq FROM orders WHERE order_id=" + std::to_string(order_id));
    }

    Frames take_frames() { return dztrader::test::read_frames(*reader_); }

    static std::vector<dztrader::OrderReport> order_reports_of(const Frames& frames) {
        std::vector<dztrader::OrderReport> out;
        for (const auto& frame : frames) {
            const shm::FrameView view{frame.get()};
            if (view.type() == dztrader::FRAME_ORDER_REPORT) {
                out.push_back(view.payload<dztrader::OrderReport>());
            }
        }
        return out;
    }

    static std::vector<dztrader::TradeReport> trade_reports_of(const Frames& frames) {
        std::vector<dztrader::TradeReport> out;
        for (const auto& frame : frames) {
            const shm::FrameView view{frame.get()};
            if (view.type() == dztrader::FRAME_TRADE_REPORT) {
                out.push_back(view.payload<dztrader::TradeReport>());
            }
        }
        return out;
    }

    static std::vector<dztrader::PositionInfo> position_reports_of(const Frames& frames) {
        std::vector<dztrader::PositionInfo> out;
        for (const auto& frame : frames) {
            const shm::FrameView view{frame.get()};
            if (view.type() == dztrader::FRAME_POSITION_INFO) {
                out.push_back(view.payload<dztrader::PositionInfo>());
            }
        }
        return out;
    }
};

// ============================================================================
// 1. 报单录入同步拒绝（OnRspOrderInsert）
// ============================================================================

TEST_F(TdOrderReportTest, SyncOrderInsertRejectReleasesPreFreezeAndPersistsRejectedRow) {
    // 平今单触发预冻结 → 柜台同步拒绝 → 拒单行 / ext / 通知 / SHM 帧 / 冻结释放全链。
    ready_with_login();
    backend().push_step(FakeRequestKind::kOrderInsert,
                        FakeStep::reject(30, "close today position insufficient"));
    session_->place_order(
        make_req(dztrader::Direction::Short, dztrader::PositionEffect::CloseToday, 201));

    ASSERT_EQ(backend().order_insert_requests.size(), 1u)
        << "the order must reach the fake counter before it can be rejected";
    const auto& sent = backend().order_insert_requests.front();
    EXPECT_STREQ(sent.field.OrderRef, kFirstOrderRef)
        << "first OrderRef after login MaxOrderRef=0 must be the synced 1 + 1";
    EXPECT_STREQ(sent.field.InstrumentID, "IF2506");
    EXPECT_STREQ(sent.field.ExchangeID, "CFFEX");
    EXPECT_STREQ(sent.field.InvestorID, "acc1");
    EXPECT_EQ(sent.field.Direction, THOST_FTDC_D_Sell);
    EXPECT_EQ(sent.field.CombOffsetFlag[0], THOST_FTDC_OF_CloseToday);
    EXPECT_EQ(sent.field.VolumeTotalOriginal, 1);
    EXPECT_DOUBLE_EQ(sent.field.LimitPrice, 3900.0);
    EXPECT_EQ(sent.request_id, sent.field.RequestID);

    // 前置：发单即预冻结（今日多仓只有 1 手）。
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1)
        << "precondition: the close-today leg must pre-freeze today's 1 lot";

    EXPECT_EQ(pump_all(), 1u) << "the reject callback scheduled by the backend must be pumped";
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 1u);
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
    EXPECT_TRUE(n.popup) << "CTP order rejections must always pop up (ADR 0093 decision 1)";
    EXPECT_EQ(n.message, std::string("下单被拒：账户 acc1 合约 IF2506 订单引用 ") + kFirstOrderRef +
                             " 错误码 30：close today position insufficient")
        << "未设置展示名时回落账户 ID；正文带合约/订单引用与 CTP 原始码/原文";
    EXPECT_EQ(n.message.find(" | "), std::string::npos)
        << "notification body must be prose, not a log line: " << n.message;

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT order_id FROM orders"), 201);
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::Rejected));
    EXPECT_EQ(scalar_int("SELECT volume FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT volume_traded FROM orders"), 0);
    EXPECT_EQ(scalar_int("SELECT direction FROM orders"),
              static_cast<int>(dztrader::Direction::Short));
    EXPECT_EQ(scalar_int("SELECT position_effect FROM orders"),
              static_cast<int>(dztrader::PositionEffect::CloseToday));
    EXPECT_EQ(scalar_int("SELECT price_type FROM orders"),
              static_cast<int>(dztrader::PriceType::Limit));
    EXPECT_EQ(scalar_text("SELECT strategy_id FROM orders"), "strat1");
    EXPECT_EQ(scalar_text("SELECT exchange_id FROM orders"), "CFFEX");
    EXPECT_EQ(scalar_text("SELECT remark FROM orders"), "close today position insufficient");
    EXPECT_EQ(scalar_text("SELECT date FROM orders"), kTradingDayText);
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.error_id') FROM orders"), 30);
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.error_msg') FROM orders"),
              "close today position insufficient");
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.volume_canceled') FROM orders"), 1);
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.order_ref') FROM orders"), kFirstOrderRef);

    // 预冻结必须释放（拒单不走 OrderStatus 状态机）。
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 0)
        << "a counter rejection must release the pre-freeze";

    const Frames frames = take_frames();
    const auto orders = order_reports_of(frames);
    ASSERT_EQ(orders.size(), 1u);
    EXPECT_EQ(orders.front().order_id, 201);
    EXPECT_EQ(orders.front().status, dztrader::OrderStatus::Rejected);
    EXPECT_EQ(std::string(orders.front().instrument_id), "IF2506");
    EXPECT_EQ(orders.front().volume, 1);
    EXPECT_EQ(orders.front().volume_traded, 0);
    EXPECT_STREQ(orders.front().strategy_id, "strat1");
    const auto pos =
        dztrader::test::last_position_frame(frames, "IF2506", dztrader::Direction::Long);
    ASSERT_TRUE(pos.has_value()) << "the pre-freeze / release must push POSITION_INFO";
    EXPECT_EQ(pos->frozen_volume, 0) << "the rejected leg must release its pre-freeze";
}

TEST_F(TdOrderReportTest, AllOrderInsertRejectsPopUpIncludingInsufficientMoneyAndOrdinary) {
    // ADR 0093 决策 1：ErrorID=31 与普通 ErrorID=16 一律 popup=true（不再有动态判据）。
    ready_with_login();

    backend().push_step(FakeRequestKind::kOrderInsert,
                        FakeStep::reject(31, "CTP:insufficient money"));
    session_->place_order(make_req(dztrader::Direction::Long, dztrader::PositionEffect::Open, 301));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    backend().push_step(FakeRequestKind::kOrderInsert, FakeStep::reject(16, "exchange rejected"));
    session_->place_order(make_req(dztrader::Direction::Long, dztrader::PositionEffect::Open, 302));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 2u);
    EXPECT_EQ(notifications_[0].level, dztrader::NotifyLevel::Warn);
    EXPECT_TRUE(notifications_[0].popup);
    EXPECT_EQ(notifications_[0].message.find("下单被拒"), 0u) << notifications_[0].message;
    EXPECT_NE(notifications_[0].message.find("31"), std::string::npos) << notifications_[0].message;
    EXPECT_EQ(notifications_[1].level, dztrader::NotifyLevel::Warn);
    EXPECT_TRUE(notifications_[1].popup) << "ordinary rejections must pop up too";
    EXPECT_EQ(notifications_[1].message.find("下单被拒"), 0u) << notifications_[1].message;
    EXPECT_NE(notifications_[1].message.find("16"), std::string::npos) << notifications_[1].message;

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE status=" +
                         std::to_string(static_cast<int>(dztrader::OrderStatus::Rejected))),
              2);
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.error_id') FROM orders WHERE order_id=301"),
              31);
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.error_id') FROM orders WHERE order_id=302"),
              16);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE order_id=301 AND status=" +
                         std::to_string(static_cast<int>(dztrader::OrderStatus::Rejected))),
              1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE order_id=302 AND status=" +
                         std::to_string(static_cast<int>(dztrader::OrderStatus::Rejected))),
              1);
}

TEST_F(TdOrderReportTest, SyncOrderRejectMissingRspInfoStaysSilentButStillWritesRejectedRow) {
    // 报单录入路径缺 rsp_info 的既有失败口径不变（error_id=-1、error_msg="rsp_info is null"，
    // 写拒单行并释放预冻结），但按 ADR 0093 / 契约 notify-ui 不得产生通知。
    ready_with_login();
    session_->place_order(
        make_req(dztrader::Direction::Short, dztrader::PositionEffect::CloseToday, 221));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1)
        << "precondition: pre-freeze armed";

    FakeCallback cb;
    cb.kind = FakeCallbackKind::kRspOrderInsert;
    cb.input_order = backend().order_insert_requests.back().field;
    cb.request_id = backend().order_insert_requests.back().request_id;
    // 刻意不填 rsp_info。
    backend().inject_callback(cb);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    EXPECT_TRUE(notifications_.empty()) << "missing rsp_info must not produce a notification";

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT order_id FROM orders"), 221);
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::Rejected));
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.error_id') FROM orders"), -1);
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.error_msg') FROM orders"),
              "rsp_info is null");
    EXPECT_EQ(scalar_text("SELECT remark FROM orders"), "rsp_info is null");
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 0)
        << "missing-rsp_info rejection must still release the pre-freeze";

    const Frames frames = take_frames();
    const auto orders = order_reports_of(frames);
    ASSERT_EQ(orders.size(), 1u);
    EXPECT_EQ(orders.front().status, dztrader::OrderStatus::Rejected);
    EXPECT_EQ(orders.front().order_id, 221);
    const auto pos =
        dztrader::test::last_position_frame(frames, "IF2506", dztrader::Direction::Long);
    ASSERT_TRUE(pos.has_value());
    EXPECT_EQ(pos->frozen_volume, 0);
}

TEST_F(TdOrderReportTest, SyncOrderRejectBoundariesNotifyUnknownRefAndMissingInputOnly) {
    // ErrorID=0 静默；未知 OrderRef / 缺 input_order 仍通知（popup=true），但不写委托行、
    // 不释放既有冻结。
    ready_with_login();
    session_->place_order(
        make_req(dztrader::Direction::Short, dztrader::PositionEffect::CloseToday, 222));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    const CThostFtdcInputOrderField sent = backend().order_insert_requests.back().field;
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1);
    (void)take_frames();  // 丢掉预冻结帧，下面断言边界回调不产生任何帧

    FakeCallback ok;
    ok.kind = FakeCallbackKind::kRspOrderInsert;
    ok.input_order = sent;
    ok.rsp_info = rsp_info(0, "ok");
    backend().inject_callback(ok);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    CThostFtdcInputOrderField unknown_input = sent;
    std::strcpy(unknown_input.OrderRef, "000009999999");
    FakeCallback unknown;
    unknown.kind = FakeCallbackKind::kRspOrderInsert;
    unknown.input_order = unknown_input;
    unknown.rsp_info = rsp_info(30, "unknown order ref");
    backend().inject_callback(unknown);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    FakeCallback no_input;
    no_input.kind = FakeCallbackKind::kRspOrderInsert;
    no_input.rsp_info = rsp_info(30, "missing input order");
    backend().inject_callback(no_input);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 2u) << "only ErrorID=0 stays silent";
    for (const auto& n : notifications_) {
        EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
        EXPECT_TRUE(n.popup);
        EXPECT_EQ(n.message.find("下单被拒：账户 acc1"), 0u) << n.message;
    }
    EXPECT_NE(notifications_[0].message.find("IF2506"), std::string::npos)
        << notifications_[0].message;
    EXPECT_NE(notifications_[0].message.find("000009999999"), std::string::npos)
        << notifications_[0].message;
    EXPECT_NE(notifications_[0].message.find("错误码 30：unknown order ref"), std::string::npos)
        << notifications_[0].message;
    EXPECT_EQ(notifications_[1].message, "下单被拒：账户 acc1 错误码 30：missing input order")
        << "input_order 缺失时不填合约/订单引用占位";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0) << "no order row may be written";
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1)
        << "unlocated rejections must not release the live order's pre-freeze";
    const Frames frames = take_frames();
    EXPECT_TRUE(order_reports_of(frames).empty());
    EXPECT_FALSE(dztrader::test::last_position_frame(frames, "IF2506", dztrader::Direction::Long)
                     .has_value())
        << "unlocated rejections must not push POSITION_INFO";
}

TEST_F(TdOrderReportTest, OrderRejectUniqueOrderRefFallbackWritesRejectedRowAndReleasesFreeze) {
    // 当前会话坐标按 OrderRef 查不到 → 跨会话唯一匹配回落命中：照旧写 REJECTED 行、落库、
    // 释放预冻结；两条报单拒单路径都要走同一份回落。
    ready_with_login();

    session_->place_order(
        make_req(dztrader::Direction::Short, dztrader::PositionEffect::CloseToday, 223));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    const CThostFtdcInputOrderField sent = backend().order_insert_requests.back().field;
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1);
    (void)take_frames();

    // 让当前会话坐标与发单登记坐标错开：精确档与会话未知档都 miss，只剩跨会话唯一反查。
    session_->set_session_ids_for_test(/*front_id=*/7, /*session_id=*/7001);

    FakeCallback cb;
    cb.kind = FakeCallbackKind::kRspOrderInsert;
    cb.input_order = sent;
    cb.rsp_info = rsp_info(30, "fallback unique");
    backend().inject_callback(cb);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 1u);
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
    EXPECT_TRUE(n.popup);
    EXPECT_EQ(n.message, std::string("下单被拒：账户 acc1 合约 IF2506 订单引用 ") + kFirstOrderRef +
                             " 错误码 30：fallback unique");

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT order_id FROM orders"), 223);
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::Rejected));
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.error_id') FROM orders"), 30);
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 0)
        << "a uniquely matched rejection must release the pre-freeze";
    const Frames frames = take_frames();
    const auto orders = order_reports_of(frames);
    ASSERT_EQ(orders.size(), 1u);
    EXPECT_EQ(orders.front().order_id, 223);
    EXPECT_EQ(orders.front().status, dztrader::OrderStatus::Rejected);
    const auto pos =
        dztrader::test::last_position_frame(frames, "IF2506", dztrader::Direction::Long);
    ASSERT_TRUE(pos.has_value());
    EXPECT_EQ(pos->frozen_volume, 0);
}

TEST_F(TdOrderReportTest, OrderRejectAmbiguousOrderRefNotifiesWithoutTouchingLocalOrder) {
    // 跨会话同名 OrderRef 对应两个不同 order_id → 唯一反查拒绝猜测：只发通知，不写委托回报、
    // 不落库、不释放预冻结。
    ready_with_login();
    session_->place_order(
        make_req(dztrader::Direction::Short, dztrader::PositionEffect::CloseToday, 225));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    const CThostFtdcInputOrderField sent = backend().order_insert_requests.back().field;
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1);
    (void)take_frames();

    // 另一会话的同号外部单回报（FrontID=2/SessionID=2）建第二条映射；当前会话坐标切到第三档，
    // 使精确档/未知档都 miss，唯一反查面对两个不同 order_id 返回 nullptr。
    CThostFtdcOrderField external =
        order_report_for_input(sent, THOST_FTDC_OST_NoTradeQueueing, 0, "    900225");
    external.FrontID = 2;
    external.SessionID = 2;
    backend().inject_rtn_order(external);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1)
        << "premise: the external report must create its own order row";
    (void)take_frames();

    session_->set_session_ids_for_test(/*front_id=*/7, /*session_id=*/7002);
    FakeCallback cb;
    cb.kind = FakeCallbackKind::kErrRtnOrderInsert;
    cb.input_order = sent;
    cb.rsp_info = rsp_info(30, "ambiguous");
    backend().inject_callback(cb);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 1u);
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
    EXPECT_TRUE(n.popup);
    EXPECT_EQ(n.message, std::string("下单被拒：账户 acc1 合约 IF2506 订单引用 ") + kFirstOrderRef +
                             " 错误码 30：ambiguous");

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE order_id=225"), 0)
        << "an ambiguous OrderRef must not write a local order row";
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1)
        << "an ambiguous OrderRef must not release the pre-freeze";
    EXPECT_TRUE(order_reports_of(take_frames()).empty());
}

TEST_F(TdOrderReportTest,
       ErrRtnOrderRejectUniqueOrderRefFallbackWritesRejectedRowAndReleasesFreeze) {
    // 补齐 ErrRtn 路径的唯一匹配回落成功分支（与 Rsp 路径对称）：当前会话坐标 miss 后
    // 跨会话唯一反查命中，照旧写 REJECTED 行、落库、释放预冻结。
    ready_with_login();
    session_->place_order(
        make_req(dztrader::Direction::Short, dztrader::PositionEffect::CloseToday, 224));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    const CThostFtdcInputOrderField sent = backend().order_insert_requests.back().field;
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1);
    (void)take_frames();

    session_->set_session_ids_for_test(/*front_id=*/7, /*session_id=*/7003);
    FakeCallback cb;
    cb.kind = FakeCallbackKind::kErrRtnOrderInsert;
    cb.input_order = sent;
    cb.rsp_info = rsp_info(30, "err fallback unique");
    backend().inject_callback(cb);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 1u);
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
    EXPECT_TRUE(n.popup);
    EXPECT_EQ(n.message, std::string("下单被拒：账户 acc1 合约 IF2506 订单引用 ") + kFirstOrderRef +
                             " 错误码 30：err fallback unique");

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT order_id FROM orders"), 224);
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::Rejected));
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.error_id') FROM orders"), 30);
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 0)
        << "a uniquely matched rejection must release the pre-freeze";
    const Frames frames = take_frames();
    const auto orders = order_reports_of(frames);
    ASSERT_EQ(orders.size(), 1u);
    EXPECT_EQ(orders.front().order_id, 224);
    EXPECT_EQ(orders.front().status, dztrader::OrderStatus::Rejected);
    const auto pos =
        dztrader::test::last_position_frame(frames, "IF2506", dztrader::Direction::Long);
    ASSERT_TRUE(pos.has_value());
    EXPECT_EQ(pos->frozen_volume, 0);
}

TEST_F(TdOrderReportTest, RspOrderRejectAmbiguousOrderRefNotifiesWithoutTouchingLocalOrder) {
    // 补齐 Rsp 路径的多义定位失败分支（与 ErrRtn 路径对称）：跨会话同名 OrderRef 对应两个
    // 不同 order_id → 只发通知，不写委托回报、不落库、不释放预冻结。
    ready_with_login();
    session_->place_order(
        make_req(dztrader::Direction::Short, dztrader::PositionEffect::CloseToday, 226));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    const CThostFtdcInputOrderField sent = backend().order_insert_requests.back().field;
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1);
    (void)take_frames();

    CThostFtdcOrderField external =
        order_report_for_input(sent, THOST_FTDC_OST_NoTradeQueueing, 0, "    900226");
    external.FrontID = 2;
    external.SessionID = 2;
    backend().inject_rtn_order(external);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1)
        << "premise: the external report must create its own order row";
    (void)take_frames();

    session_->set_session_ids_for_test(/*front_id=*/7, /*session_id=*/7004);
    FakeCallback cb;
    cb.kind = FakeCallbackKind::kRspOrderInsert;
    cb.input_order = sent;
    cb.rsp_info = rsp_info(30, "rsp ambiguous");
    backend().inject_callback(cb);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 1u);
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
    EXPECT_TRUE(n.popup);
    EXPECT_EQ(n.message, std::string("下单被拒：账户 acc1 合约 IF2506 订单引用 ") + kFirstOrderRef +
                             " 错误码 30：rsp ambiguous");

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE order_id=226"), 0)
        << "an ambiguous OrderRef must not write a local order row";
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1)
        << "an ambiguous OrderRef must not release the pre-freeze";
    EXPECT_TRUE(order_reports_of(take_frames()).empty());
}

// ============================================================================
// 2. 撤单同步拒绝（OnRspOrderAction）
// ============================================================================

TEST_F(TdOrderReportTest, SyncCancelRejectNotifiesWithoutChangingOrder) {
    ready_with_login();
    session_->place_order(make_req(dztrader::Direction::Long, dztrader::PositionEffect::Open, 211));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    backend().inject_rtn_order(order_report_for_input(backend().order_insert_requests.back().field,
                                                      THOST_FTDC_OST_NoTradeQueueing, 0,
                                                      "    900211"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();
    (void)take_frames();
    const int64_t seq_before = current_seq(211);
    ASSERT_GT(seq_before, 0);

    backend().push_step(FakeRequestKind::kOrderAction, FakeStep::reject(25, "cancel rejected"));
    ASSERT_EQ(CancelOutcome::AllSent, session_->cancel_order(211));
    ASSERT_EQ(backend().cancel_requests.size(), 1u);
    const auto& cancel = backend().cancel_requests.front();
    EXPECT_STREQ(cancel.field.OrderSysID, "    900211") << "way A locator from the report";
    EXPECT_STREQ(cancel.field.OrderRef, "");
    EXPECT_EQ(cancel.field.FrontID, 0);
    EXPECT_EQ(cancel.field.SessionID, 0);
    EXPECT_STREQ(cancel.field.InstrumentID, "IF2506");
    EXPECT_STREQ(cancel.field.ExchangeID, "CFFEX");
    EXPECT_STREQ(cancel.field.InvestorID, "acc1");
    EXPECT_STREQ(cancel.field.UserID, "acc1");
    EXPECT_EQ(cancel.field.ActionFlag, THOST_FTDC_AF_Delete);
    EXPECT_EQ(cancel.request_id, cancel.field.RequestID);

    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 1u);
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
    EXPECT_FALSE(n.popup);
    EXPECT_EQ(n.message.find("撤单被拒"), 0u) << n.message;
    EXPECT_NE(n.message.find("25"), std::string::npos) << n.message;
    EXPECT_NE(n.message.find("cancel rejected"), std::string::npos) << n.message;

    // 撤单被拒不写委托回报：订单行状态 / seq 不变，也不新增任何行。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT order_id FROM orders"), 211);
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::NotTraded));
    EXPECT_EQ(current_seq(211), seq_before) << "a cancel rejection must not rewrite the order row";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades"), 0);
    EXPECT_TRUE(take_frames().empty()) << "a cancel rejection must not push a report frame";
}

TEST_F(TdOrderReportTest, SyncCancelRejectZeroErrorAndMissingRspInfoAreSilent) {
    ready_with_login();
    CThostFtdcInputOrderActionField action{};
    std::strcpy(action.InstrumentID, "IF2506");
    std::strcpy(action.ExchangeID, "CFFEX");
    std::strcpy(action.OrderRef, "000000000078");

    FakeCallback zero;
    zero.kind = FakeCallbackKind::kRspOrderAction;
    zero.input_order_action = action;
    zero.rsp_info = rsp_info(0, "ok");
    backend().inject_callback(zero);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    FakeCallback missing_rsp;
    missing_rsp.kind = FakeCallbackKind::kRspOrderAction;
    missing_rsp.input_order_action = action;
    backend().inject_callback(missing_rsp);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    EXPECT_TRUE(notifications_.empty())
        << "ErrorID=0 or missing rsp_info on the action path must be a silent no-op";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
    EXPECT_TRUE(take_frames().empty());
}

TEST_F(TdOrderReportTest, SyncCancelRejectWithoutActionFieldStillNotifies) {
    ready_with_login();
    FakeCallback no_action;
    no_action.kind = FakeCallbackKind::kRspOrderAction;
    no_action.rsp_info = rsp_info(25, "cancel rejected");
    backend().inject_callback(no_action);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 1u);
    {
        const auto& n = notifications_.front();
        EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
        EXPECT_FALSE(n.popup);
        EXPECT_EQ(n.message.find("撤单被拒"), 0u) << n.message;
        EXPECT_NE(n.message.find("错误码 25"), std::string::npos) << n.message;
        EXPECT_NE(n.message.find("cancel rejected"), std::string::npos) << n.message;
    }

    // 撤单被拒两路不查 OrderRefMap：未知 OrderRef 仍然通知且不改订单表（生产实际语义）。
    CThostFtdcInputOrderActionField action{};
    std::strcpy(action.InstrumentID, "IF2506");
    std::strcpy(action.ExchangeID, "CFFEX");
    std::strcpy(action.OrderRef, "000009999999");
    FakeCallback unknown;
    unknown.kind = FakeCallbackKind::kRspOrderAction;
    unknown.input_order_action = action;
    unknown.rsp_info = rsp_info(25, "unknown order ref");
    backend().inject_callback(unknown);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 2u);
    EXPECT_EQ(notifications_[1].level, dztrader::NotifyLevel::Warn);
    EXPECT_FALSE(notifications_[1].popup);
    EXPECT_EQ(notifications_[1].message.find("撤单被拒"), 0u) << notifications_[1].message;
    EXPECT_NE(notifications_[1].message.find("000009999999"), std::string::npos)
        << notifications_[1].message;
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
    EXPECT_TRUE(take_frames().empty());
}

// ============================================================================
// 3. 交易所异步错误回报（OnErrRtnOrderInsert / OnErrRtnOrderAction）
// ============================================================================

TEST_F(TdOrderReportTest, ErrRtnOrderInsertFromScriptRejectsAndReleasesPreFreeze) {
    ready_with_login();
    backend().push_step(FakeRequestKind::kOrderInsert, FakeStep::err_rtn(16, "exchange rejected"));
    session_->place_order(
        make_req(dztrader::Direction::Short, dztrader::PositionEffect::CloseToday, 231));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1);

    EXPECT_EQ(pump_all(), 1u) << "the async error report scheduled by err_rtn must be delivered";
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 1u);
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
    EXPECT_TRUE(n.popup);
    EXPECT_EQ(n.message.find("下单被拒"), 0u) << n.message;
    EXPECT_NE(n.message.find("16"), std::string::npos) << n.message;
    EXPECT_NE(n.message.find("exchange rejected"), std::string::npos) << n.message;

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT order_id FROM orders"), 231);
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::Rejected));
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.error_id') FROM orders"), 16);
    EXPECT_EQ(scalar_text("SELECT remark FROM orders"), "exchange rejected");
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 0)
        << "an exchange rejection must release the pre-freeze";

    const Frames frames = take_frames();
    const auto orders = order_reports_of(frames);
    ASSERT_EQ(orders.size(), 1u);
    EXPECT_EQ(orders.front().order_id, 231);
    EXPECT_EQ(orders.front().status, dztrader::OrderStatus::Rejected);
    const auto pos =
        dztrader::test::last_position_frame(frames, "IF2506", dztrader::Direction::Long);
    ASSERT_TRUE(pos.has_value());
    EXPECT_EQ(pos->frozen_volume, 0);
}

TEST_F(TdOrderReportTest, ErrRtnOrderInsertInjectedHandlesInputOrderAndRspInfo) {
    ready_with_login();
    session_->place_order(make_req(dztrader::Direction::Long, dztrader::PositionEffect::Open, 232));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    const CThostFtdcInputOrderField sent = backend().order_insert_requests.back().field;
    (void)take_frames();

    FakeCallback cb;
    cb.kind = FakeCallbackKind::kErrRtnOrderInsert;
    cb.input_order = sent;
    cb.rsp_info = rsp_info(16, "exchange rejected");
    backend().inject_callback(cb);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Warn);
    EXPECT_TRUE(notifications_.front().popup);
    EXPECT_EQ(notifications_.front().message.find("下单被拒"), 0u)
        << notifications_.front().message;
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT order_id FROM orders"), 232);
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::Rejected));
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.error_id') FROM orders"), 16);
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.error_msg') FROM orders"),
              "exchange rejected");
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.order_ref') FROM orders"), kFirstOrderRef);

    const Frames frames = take_frames();
    const auto orders = order_reports_of(frames);
    ASSERT_EQ(orders.size(), 1u);
    EXPECT_EQ(orders.front().order_id, 232);
    EXPECT_EQ(orders.front().status, dztrader::OrderStatus::Rejected);
    EXPECT_EQ(std::string(orders.front().instrument_id), "IF2506");
}

TEST_F(TdOrderReportTest, ErrRtnOrderInsertBoundariesNotifyErrorOnlyAndNeverCreateExternalOrder) {
    // rsp_info 缺失 / ErrorID=0 静默；缺 input_order / 未知 OrderRef 仍通知（popup=true），
    // 但不写委托回报、不把未知 OrderRef 当外部单。
    ready_with_login();
    session_->place_order(make_req(dztrader::Direction::Long, dztrader::PositionEffect::Open, 233));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    const CThostFtdcInputOrderField sent = backend().order_insert_requests.back().field;
    (void)take_frames();

    FakeCallback no_rsp;
    no_rsp.kind = FakeCallbackKind::kErrRtnOrderInsert;
    no_rsp.input_order = sent;
    backend().inject_callback(no_rsp);
    ASSERT_EQ(pump_all(), 1u);

    FakeCallback ok;
    ok.kind = FakeCallbackKind::kErrRtnOrderInsert;
    ok.input_order = sent;
    ok.rsp_info = rsp_info(0, "ok");
    backend().inject_callback(ok);
    ASSERT_EQ(pump_all(), 1u);

    FakeCallback no_input;
    no_input.kind = FakeCallbackKind::kErrRtnOrderInsert;
    no_input.rsp_info = rsp_info(16, "missing input order");
    backend().inject_callback(no_input);
    ASSERT_EQ(pump_all(), 1u);

    CThostFtdcInputOrderField unknown_input = sent;
    std::strcpy(unknown_input.OrderRef, "000009999999");
    FakeCallback unknown;
    unknown.kind = FakeCallbackKind::kErrRtnOrderInsert;
    unknown.input_order = unknown_input;
    unknown.rsp_info = rsp_info(16, "exchange rejected");
    backend().inject_callback(unknown);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 2u) << "no-rsp / ErrorID=0 are silent; the other two notify";
    for (const auto& n : notifications_) {
        EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
        EXPECT_TRUE(n.popup);
        EXPECT_EQ(n.message.find("下单被拒：账户 acc1"), 0u) << n.message;
    }
    EXPECT_EQ(notifications_[0].message, "下单被拒：账户 acc1 错误码 16：missing input order")
        << "input_order 缺失时不填合约/订单引用占位";
    EXPECT_EQ(notifications_[1].message,
              std::string("下单被拒：账户 acc1 合约 IF2506 订单引用 000009999999 错误码 16："
                          "exchange rejected"));
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0)
        << "an unknown OrderRef must not be adopted as an external order";
    EXPECT_TRUE(order_reports_of(take_frames()).empty());
}

TEST_F(TdOrderReportTest, ErrRtnOrderActionFromScriptNotifiesAndLeavesOrderUntouched) {
    ready_with_login();
    session_->place_order(make_req(dztrader::Direction::Long, dztrader::PositionEffect::Open, 241));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    backend().inject_rtn_order(order_report_for_input(backend().order_insert_requests.back().field,
                                                      THOST_FTDC_OST_NoTradeQueueing, 0,
                                                      "    900241"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();
    (void)take_frames();
    const int64_t seq_before = current_seq(241);
    ASSERT_GT(seq_before, 0);

    backend().push_step(FakeRequestKind::kOrderAction, FakeStep::err_rtn(26, "cancel err rtn"));
    ASSERT_EQ(CancelOutcome::AllSent, session_->cancel_order(241));
    ASSERT_EQ(backend().cancel_requests.size(), 1u);
    EXPECT_STREQ(backend().cancel_requests.front().field.OrderSysID, "    900241");
    EXPECT_STREQ(backend().cancel_requests.front().field.OrderRef, "");

    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 1u);
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
    EXPECT_FALSE(n.popup);
    EXPECT_EQ(n.message.find("撤单被拒"), 0u) << n.message;
    EXPECT_NE(n.message.find("26"), std::string::npos) << n.message;
    EXPECT_NE(n.message.find("cancel err rtn"), std::string::npos) << n.message;

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT status FROM orders WHERE order_id=241"),
              static_cast<int>(dztrader::OrderStatus::NotTraded));
    EXPECT_EQ(current_seq(241), seq_before);
    EXPECT_TRUE(take_frames().empty());
}

TEST_F(TdOrderReportTest, ErrRtnOrderActionInjectedNotifiesAndZeroErrorStaysSilent) {
    ready_with_login();
    CThostFtdcOrderActionField action{};
    std::strcpy(action.InstrumentID, "IF2506");
    std::strcpy(action.ExchangeID, "CFFEX");
    std::strcpy(action.OrderRef, "000000000077");
    std::strcpy(action.OrderSysID, "    900777");

    FakeCallback err;
    err.kind = FakeCallbackKind::kErrRtnOrderAction;
    err.order_action = action;
    err.rsp_info = rsp_info(26, "cancel err rtn");
    backend().inject_callback(err);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 1u);
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
    EXPECT_FALSE(n.popup);
    EXPECT_EQ(n.message.find("撤单被拒"), 0u) << n.message;
    EXPECT_NE(n.message.find("000000000077"), std::string::npos) << n.message;
    EXPECT_NE(n.message.find("26"), std::string::npos) << n.message;
    EXPECT_NE(n.message.find("cancel err rtn"), std::string::npos) << n.message;
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
    EXPECT_TRUE(take_frames().empty());

    FakeCallback ok;
    ok.kind = FakeCallbackKind::kErrRtnOrderAction;
    ok.order_action = action;
    ok.rsp_info = rsp_info(0, "ok");
    backend().inject_callback(ok);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();
    EXPECT_EQ(notifications_.size(), 1u) << "ErrorID=0 on the async action error path is silent";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
    EXPECT_TRUE(take_frames().empty());
}

// ============================================================================
// 3.5 登录阶段门（#1226 / ADR 0093 Amend）：仅账户 Ready 后收到的拒单才通知
// ============================================================================

TEST_F(TdOrderReportTest, NonReadyFourRejectCallbacksProduceNoNotification) {
    // #1226 账户阶段门：账户尚未 Ready（初始 Idle、登录链各中间态、登录失败态）时，
    // 四类拒单回调（ErrorID != 0）一律不产生 NOTIFY_UI、不写委托行、不推帧。
    CThostFtdcInputOrderField input{};
    std::strcpy(input.InstrumentID, "IF2506");
    std::strcpy(input.ExchangeID, "CFFEX");
    std::strcpy(input.OrderRef, "000009999999");
    input.Direction = THOST_FTDC_D_Buy;
    input.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
    input.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    input.LimitPrice = 3900.0;
    input.VolumeTotalOriginal = 1;

    CThostFtdcInputOrderActionField input_action{};
    std::strcpy(input_action.InstrumentID, "IF2506");
    std::strcpy(input_action.ExchangeID, "CFFEX");
    std::strcpy(input_action.OrderRef, "000009999999");

    CThostFtdcOrderActionField order_action{};
    std::strcpy(order_action.InstrumentID, "IF2506");
    std::strcpy(order_action.ExchangeID, "CFFEX");
    std::strcpy(order_action.OrderRef, "000009999999");

    FakeCallback rsp_insert;
    rsp_insert.kind = FakeCallbackKind::kRspOrderInsert;
    rsp_insert.input_order = input;
    rsp_insert.rsp_info = rsp_info(30, "rsp reject");

    FakeCallback err_insert;
    err_insert.kind = FakeCallbackKind::kErrRtnOrderInsert;
    err_insert.input_order = input;
    err_insert.rsp_info = rsp_info(16, "err rtn reject");

    FakeCallback rsp_action;
    rsp_action.kind = FakeCallbackKind::kRspOrderAction;
    rsp_action.input_order_action = input_action;
    rsp_action.rsp_info = rsp_info(25, "rsp cancel reject");

    FakeCallback err_action;
    err_action.kind = FakeCallbackKind::kErrRtnOrderAction;
    err_action.order_action = order_action;
    err_action.rsp_info = rsp_info(26, "err rtn cancel reject");

    auto inject_all = [&] {
        for (const FakeCallback& callback : {rsp_insert, err_insert, rsp_action, err_action}) {
            backend().inject_callback(callback);
            ASSERT_EQ(pump_all(), 1u);
            flush_order_reports();
        }
    };

    // 初始 Idle（本地无委托映射 → 走查不到 / 缺 input_order 分支，仍只留日志）。
    ASSERT_EQ(session_->state(), TdState::Idle);
    notifications_.clear();
    (void)take_frames();
    inject_all();
    EXPECT_TRUE(notifications_.empty()) << "state=0 (Idle)";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
    EXPECT_TRUE(order_reports_of(take_frames()).empty());

    for (const TdState state :
         {TdState::Connecting, TdState::Authenticating, TdState::Authenticated, TdState::LoggedIn,
          TdState::Confirming, TdState::LoadingInstruments, TdState::QueryingSettlement}) {
        session_->advance_login_chain_for_test(state);
        ASSERT_EQ(session_->state(), state);
        notifications_.clear();
        (void)take_frames();
        inject_all();
        EXPECT_TRUE(notifications_.empty()) << "state=" << static_cast<int>(state);
        EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
        EXPECT_TRUE(order_reports_of(take_frames()).empty());
    }

    // 登录失败态：真实登录链失败后的拒单回调同样零通知；登录失败通知本身不受影响。
    backend().push_step(FakeRequestKind::kUserLogin, FakeStep::reject(3, "bad password"));
    session_->advance_login_chain_for_test(TdState::Connected);
    session_->request_authenticate_for_test();
    ASSERT_TRUE(pump_until([this] { return session_->state() == TdState::LoginFailed; }))
        << "login rejection must stop at LoginFailed";
    ASSERT_FALSE(notifications_.empty())
        << "login chain failure notification must not be affected by the reject gate";
    notifications_.clear();
    (void)take_frames();
    inject_all();
    EXPECT_TRUE(notifications_.empty()) << "state=LoginFailed";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
    EXPECT_TRUE(order_reports_of(take_frames()).empty());
}

TEST_F(TdOrderReportTest, LoginReplayRejectStillWritesRowReleasesFreezeButSkipsNotify) {
    // 盘中重连重放期（QueryingSettlement，未 Ready）：查不到本地委托 / 缺失 input_order 的
    // 拒单只留 WARN / ERROR、零通知、不造委托行、不释放既有预冻结；能定位本地委托的两路
    // 下单拒单（OnRspOrderInsert / OnErrRtnOrderInsert）照旧写 Rejected 行、释放预冻结、
    // 分配 seq、推帧并落库，但不发通知。
    ready_with_login();
    session_->place_order(
        make_req(dztrader::Direction::Short, dztrader::PositionEffect::CloseToday, 202));
    session_->place_order(make_req(dztrader::Direction::Long, dztrader::PositionEffect::Open, 203));
    ASSERT_EQ(backend().order_insert_requests.size(), 2u);
    const CThostFtdcInputOrderField sent_sync = backend().order_insert_requests[0].field;
    const CThostFtdcInputOrderField sent_async = backend().order_insert_requests[1].field;
    // 柜台受理挂单：落库两条活动委托行，供重连后的登录日装载与活动腿冻结重建使用。
    backend().inject_rtn_order(
        order_report_for_input(sent_sync, THOST_FTDC_OST_NoTradeQueueing, 0, "    900202"));
    backend().inject_rtn_order(
        order_report_for_input(sent_async, THOST_FTDC_OST_NoTradeQueueing, 0, "    900203"));
    ASSERT_EQ(pump_all(), 2u);
    flush_order_reports();
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 2);
    ASSERT_EQ(scalar_int("SELECT status FROM orders WHERE order_id=202"),
              static_cast<int>(dztrader::OrderStatus::NotTraded));
    ASSERT_EQ(scalar_int("SELECT status FROM orders WHERE order_id=203"),
              static_cast<int>(dztrader::OrderStatus::NotTraded));
    ASSERT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1);
    const int64_t seq_before_sync = current_seq(202);
    const int64_t seq_before_async = current_seq(203);
    ASSERT_GT(seq_before_sync, 0);
    ASSERT_GT(seq_before_async, 0);
    (void)take_frames();
    notifications_.clear();

    // 断线重连：重走登录链停在 QueryingSettlement（尚未 Ready）；持仓查询已重建活动腿冻结。
    backend().inject_front_disconnected(3);
    ASSERT_TRUE(pump_one());
    ASSERT_EQ(session_->state(), TdState::Disconnected);
    backend().inject_front_connected();
    ASSERT_TRUE(pump_until([this] { return session_->state() == TdState::QueryingSettlement; }))
        << "reconnect login chain must stop at QueryingSettlement";
    ASSERT_FALSE(session_->is_ready());
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1)
        << "reconnect position snapshot must rebuild the active leg pre-freeze";
    notifications_.clear();
    (void)take_frames();

    // 查不到本地委托：只留 WARN、零通知、不造委托行、不释放既有预冻结。
    CThostFtdcInputOrderField unknown_input = sent_sync;
    std::strcpy(unknown_input.OrderRef, "000009999999");
    FakeCallback unknown;
    unknown.kind = FakeCallbackKind::kRspOrderInsert;
    unknown.input_order = unknown_input;
    unknown.rsp_info = rsp_info(30, "unknown order ref");
    backend().inject_callback(unknown);
    ASSERT_TRUE(pump_one());
    flush_order_reports();
    EXPECT_EQ(session_->state(), TdState::QueryingSettlement);
    EXPECT_TRUE(notifications_.empty());
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 2);
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1);
    EXPECT_TRUE(order_reports_of(take_frames()).empty());

    // 缺失 input_order（同步路径）：只留 ERROR、零通知、不造行、不释放既有预冻结。
    FakeCallback no_input;
    no_input.kind = FakeCallbackKind::kRspOrderInsert;
    no_input.rsp_info = rsp_info(30, "missing input order");
    backend().inject_callback(no_input);
    ASSERT_TRUE(pump_one());
    flush_order_reports();
    EXPECT_EQ(session_->state(), TdState::QueryingSettlement);
    EXPECT_TRUE(notifications_.empty());
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 2);
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1);
    EXPECT_TRUE(order_reports_of(take_frames()).empty());

    // 缺失 input_order（异步路径）：同样只留 ERROR、零通知、不造行、不释放既有预冻结。
    FakeCallback async_no_input;
    async_no_input.kind = FakeCallbackKind::kErrRtnOrderInsert;
    async_no_input.rsp_info = rsp_info(16, "missing input order");
    backend().inject_callback(async_no_input);
    ASSERT_TRUE(pump_one());
    flush_order_reports();
    EXPECT_EQ(session_->state(), TdState::QueryingSettlement);
    EXPECT_TRUE(notifications_.empty());
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 2);
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1);
    EXPECT_TRUE(order_reports_of(take_frames()).empty());

    // OnRspOrderInsert 能定位本地委托：照旧写 Rejected 行、释放预冻结、分配 seq、推帧并落库。
    FakeCallback replay_sync;
    replay_sync.kind = FakeCallbackKind::kRspOrderInsert;
    replay_sync.input_order = sent_sync;
    replay_sync.rsp_info = rsp_info(30, "login replay sync reject");
    backend().inject_callback(replay_sync);
    ASSERT_TRUE(pump_one());
    flush_order_reports();
    flush_persist();
    EXPECT_EQ(session_->state(), TdState::QueryingSettlement);
    EXPECT_TRUE(notifications_.empty()) << "non-Ready reject must not produce NOTIFY_UI";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 2);
    EXPECT_EQ(scalar_int("SELECT status FROM orders WHERE order_id=202"),
              static_cast<int>(dztrader::OrderStatus::Rejected));
    EXPECT_EQ(scalar_int("SELECT status FROM orders WHERE order_id=203"),
              static_cast<int>(dztrader::OrderStatus::NotTraded));
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.error_id') FROM orders WHERE order_id=202"),
              30);
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.error_msg') FROM orders WHERE order_id=202"),
              "login replay sync reject");
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 0)
        << "replay rejection must release the pre-freeze rebuilt from the active leg";
    const int64_t seq_after_sync = current_seq(202);
    EXPECT_GT(seq_after_sync, seq_before_sync);
    const Frames sync_frames = take_frames();
    const auto sync_orders = order_reports_of(sync_frames);
    ASSERT_EQ(sync_orders.size(), 1u);
    EXPECT_EQ(sync_orders.front().order_id, 202);
    EXPECT_EQ(sync_orders.front().status, dztrader::OrderStatus::Rejected);
    EXPECT_EQ(sync_orders.front().seq, static_cast<uint64_t>(seq_after_sync));
    const auto pos =
        dztrader::test::last_position_frame(sync_frames, "IF2506", dztrader::Direction::Long);
    ASSERT_TRUE(pos.has_value());
    EXPECT_EQ(pos->frozen_volume, 0);

    // OnErrRtnOrderInsert 能定位本地委托：同样写 Rejected 行、分配 seq、推帧并落库。
    FakeCallback replay_async;
    replay_async.kind = FakeCallbackKind::kErrRtnOrderInsert;
    replay_async.input_order = sent_async;
    replay_async.rsp_info = rsp_info(16, "login replay async reject");
    backend().inject_callback(replay_async);
    ASSERT_TRUE(pump_one());
    flush_order_reports();
    flush_persist();
    EXPECT_EQ(session_->state(), TdState::QueryingSettlement);
    EXPECT_TRUE(notifications_.empty()) << "non-Ready reject must not produce NOTIFY_UI";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 2);
    EXPECT_EQ(scalar_int("SELECT status FROM orders WHERE order_id=203"),
              static_cast<int>(dztrader::OrderStatus::Rejected));
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.error_id') FROM orders WHERE order_id=203"),
              16);
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.error_msg') FROM orders WHERE order_id=203"),
              "login replay async reject");
    const int64_t seq_after_async = current_seq(203);
    EXPECT_GT(seq_after_async, seq_before_async);
    const Frames async_frames = take_frames();
    const auto async_orders = order_reports_of(async_frames);
    ASSERT_EQ(async_orders.size(), 1u);
    EXPECT_EQ(async_orders.front().order_id, 203);
    EXPECT_EQ(async_orders.front().status, dztrader::OrderStatus::Rejected);
    EXPECT_EQ(async_orders.front().seq, static_cast<uint64_t>(seq_after_async));
}

// ============================================================================
// 4. 实时委托回报生命周期（OnRtnOrder）
// ============================================================================

TEST_F(TdOrderReportTest, RtnOrderLifecycleProgressesNotTradedToPartTradedToAllTraded) {
    ready_with_login();
    session_->place_order(
        make_req(dztrader::Direction::Long, dztrader::PositionEffect::Open, 251, 2));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    const CThostFtdcInputOrderField sent = backend().order_insert_requests.back().field;
    EXPECT_STREQ(sent.OrderRef, kFirstOrderRef);

    // ① 已受理挂单：NoTradeQueueing 0/2。
    backend().inject_rtn_order(
        order_report_for_input(sent, THOST_FTDC_OST_NoTradeQueueing, 0, "    900251", "09:30:45"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT order_id FROM orders"), 251);
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::NotTraded));
    EXPECT_EQ(scalar_int("SELECT volume FROM orders"), 2);
    EXPECT_EQ(scalar_int("SELECT volume_traded FROM orders"), 0);
    EXPECT_EQ(scalar_int("SELECT time FROM orders"), 34245);
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.front_id') FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.session_id') FROM orders"), 1);
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.order_ref') FROM orders"), kFirstOrderRef);
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.order_sys_id') FROM orders"), "    900251");
    const int64_t seq_after_rest = current_seq(251);
    EXPECT_GT(seq_after_rest, 0);
    {
        const Frames frames = take_frames();
        const auto orders = order_reports_of(frames);
        ASSERT_EQ(orders.size(), 1u);
        EXPECT_EQ(orders.front().order_id, 251);
        EXPECT_EQ(orders.front().status, dztrader::OrderStatus::NotTraded);
        EXPECT_EQ(orders.front().volume, 2);
        EXPECT_EQ(orders.front().volume_traded, 0);
        EXPECT_EQ(std::string(orders.front().instrument_id), "IF2506");
        EXPECT_STREQ(orders.front().strategy_id, "strat1");
        EXPECT_EQ(orders.front().seq, static_cast<uint64_t>(seq_after_rest));
    }

    // ② 部分成交：PartTradedQueueing 1/2。
    backend().inject_rtn_order(order_report_for_input(sent, THOST_FTDC_OST_PartTradedQueueing, 1,
                                                      "    900251", "09:30:46"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::PartTraded));
    EXPECT_EQ(scalar_int("SELECT volume_traded FROM orders"), 1);
    const int64_t seq_after_partial = current_seq(251);
    EXPECT_GT(seq_after_partial, seq_after_rest);
    {
        const Frames frames = take_frames();
        const auto orders = order_reports_of(frames);
        ASSERT_EQ(orders.size(), 1u);
        EXPECT_EQ(orders.front().status, dztrader::OrderStatus::PartTraded);
        EXPECT_EQ(orders.front().volume_traded, 1);
        EXPECT_EQ(orders.front().seq, static_cast<uint64_t>(seq_after_partial));
    }

    // ③ 全部成交：AllTraded 2/2。
    backend().inject_rtn_order(
        order_report_for_input(sent, THOST_FTDC_OST_AllTraded, 2, "    900251", "09:30:47"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::AllTraded));
    EXPECT_EQ(scalar_int("SELECT volume FROM orders"), 2);
    EXPECT_EQ(scalar_int("SELECT volume_traded FROM orders"), 2);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT avg_price FROM orders"), 0.0);
    EXPECT_GT(current_seq(251), seq_after_partial);
    {
        const Frames frames = take_frames();
        const auto orders = order_reports_of(frames);
        ASSERT_EQ(orders.size(), 1u);
        EXPECT_EQ(orders.front().status, dztrader::OrderStatus::AllTraded);
        EXPECT_EQ(orders.front().volume_traded, 2);
        EXPECT_EQ(orders.front().seq, static_cast<uint64_t>(current_seq(251)));
    }
    EXPECT_TRUE(notifications_.empty()) << "normal order reports must not raise notifications";
}

TEST_F(TdOrderReportTest, PartialFillThenCancelEndsPartTradedCancelledAndReleasesFreeze) {
    ready_with_login();
    session_->place_order(
        make_req(dztrader::Direction::Short, dztrader::PositionEffect::Close, 252, 2));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    const CThostFtdcInputOrderField sent = backend().order_insert_requests.back().field;
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 2)
        << "a close order for the whole 2-lot long position pre-freezes both lots";
    (void)take_frames();

    // ① 部分成交 1/2（非终态）：余量 1 手继续冻结。
    backend().inject_rtn_order(order_report_for_input(sent, THOST_FTDC_OST_PartTradedQueueing, 1,
                                                      "    900252", "09:30:45"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::PartTraded));
    EXPECT_EQ(scalar_int("SELECT volume_traded FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1)
        << "a partially filled close leg only freezes its remaining quantity";
    (void)take_frames();

    // ② 剩余 1 手被撤（终态 5）：单 leg 部分成交后终止 → 父单 PART_TRADED_CANCELLED。
    backend().inject_rtn_order(
        order_report_for_input(sent, THOST_FTDC_OST_Canceled, 1, "    900252", "09:30:46"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::PartTradedCancelled));
    EXPECT_EQ(scalar_int("SELECT volume FROM orders"), 2);
    EXPECT_EQ(scalar_int("SELECT volume_traded FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.volume_canceled') FROM orders"), 1)
        << "volume_canceled = original volume - volume traded";
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 0)
        << "a terminal cancel must release the remaining freeze";
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE instrument_id='IF2506'"), 2)
        << "the order reports alone must not change the position volume";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades"), 0);

    const Frames frames = take_frames();
    const auto orders = order_reports_of(frames);
    ASSERT_EQ(orders.size(), 1u);
    EXPECT_EQ(orders.front().status, dztrader::OrderStatus::PartTradedCancelled);
    EXPECT_EQ(orders.front().volume_traded, 1);
    const auto pos =
        dztrader::test::last_position_frame(frames, "IF2506", dztrader::Direction::Long);
    ASSERT_TRUE(pos.has_value()) << "the released freeze must be pushed as POSITION_INFO";
    EXPECT_EQ(pos->frozen_volume, 0);
}

TEST_F(TdOrderReportTest, UnknownOrderStatusDoesNotBecomeRejectedOrCancelledAndKeepsFreeze) {
    ready_with_login();
    session_->place_order(
        make_req(dztrader::Direction::Short, dztrader::PositionEffect::Close, 261, 1));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    const CThostFtdcInputOrderField sent = backend().order_insert_requests.back().field;
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1);
    (void)take_frames();

    backend().inject_rtn_order(
        order_report_for_input(sent, /*order_status=*/'Z', 0, "    900261", "09:30:45"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 1u);
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Error);
    EXPECT_FALSE(n.popup) << "unknown enums are a persistent condition, not a blocking toast";
    EXPECT_NE(n.message.find("未知委托状态"), std::string::npos) << n.message;
    EXPECT_NE(n.message.find("90"), std::string::npos) << n.message;
    EXPECT_EQ(session_->unknown_enum_counts().order_status, 1u);
    EXPECT_EQ(session_->unknown_enum_counts().total(), 1u);

    // 单 leg 的 UNKNOWN 非终态 → 父单聚合为 NOT_TRADED（既不是 REJECTED 也不是 CANCELLED）。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT order_id FROM orders"), 261);
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::NotTraded));
    EXPECT_NE(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::Rejected));
    EXPECT_NE(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::Cancelled));
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1)
        << "an unreadable status is non-terminal and must keep the active close order's freeze";

    const Frames frames = take_frames();
    const auto orders = order_reports_of(frames);
    ASSERT_EQ(orders.size(), 1u);
    EXPECT_EQ(orders.front().order_id, 261);
    EXPECT_EQ(orders.front().status, dztrader::OrderStatus::NotTraded);
    EXPECT_STREQ(orders.front().strategy_id, "strat1");
}

TEST_F(TdOrderReportTest, CounterUnknownStatusMapsToSubmitting) {
    ready_with_login();
    session_->place_order(
        make_req(dztrader::Direction::Long, dztrader::PositionEffect::Open, 262, 1));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    const CThostFtdcInputOrderField sent = backend().order_insert_requests.back().field;
    (void)take_frames();

    backend().inject_rtn_order(
        order_report_for_input(sent, THOST_FTDC_OST_Unknown, 0, "    900262", "09:30:45"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    EXPECT_TRUE(notifications_.empty()) << "'a' is a known CTP status, not an unknown enum";
    EXPECT_EQ(session_->unknown_enum_counts().order_status, 0u);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT order_id FROM orders"), 262);
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::Submitting));
    EXPECT_EQ(scalar_int("SELECT volume_traded FROM orders"), 0);

    const Frames frames = take_frames();
    const auto orders = order_reports_of(frames);
    ASSERT_EQ(orders.size(), 1u);
    EXPECT_EQ(orders.front().order_id, 262);
    EXPECT_EQ(orders.front().status, dztrader::OrderStatus::Submitting);
    EXPECT_STREQ(orders.front().strategy_id, "strat1");
    EXPECT_EQ(orders.front().seq, static_cast<uint64_t>(current_seq(262)));
}

// ============================================================================
// 5. 实时成交回报生命周期（OnRtnTrade）
// ============================================================================

TEST_F(TdOrderReportTest, RtnTradePersistsUpdatesAvgAndPositionAndDeduplicatesTradeId) {
    ready_with_login();
    session_->place_order(
        make_req(dztrader::Direction::Long, dztrader::PositionEffect::Open, 253, 2));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    const CThostFtdcInputOrderField sent = backend().order_insert_requests.back().field;
    backend().inject_rtn_order(
        order_report_for_input(sent, THOST_FTDC_OST_NoTradeQueueing, 0, "    900253", "09:30:45"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();
    (void)take_frames();
    ASSERT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::NotTraded));

    const CThostFtdcTradeField trade = trade_field(sent.OrderRef, "    900253", "T9001", 1, 3900.0);
    backend().inject_rtn_trade(trade);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM trades"), 1);
    EXPECT_EQ(scalar_text("SELECT trade_id FROM trades"), "T9001");
    EXPECT_EQ(scalar_int("SELECT order_id FROM trades"), 253);
    EXPECT_EQ(scalar_text("SELECT strategy_id FROM trades"), "strat1");
    EXPECT_EQ(scalar_text("SELECT instrument_id FROM trades"), "IF2506");
    EXPECT_EQ(scalar_text("SELECT exchange_id FROM trades"), "CFFEX");
    EXPECT_EQ(scalar_int("SELECT direction FROM trades"),
              static_cast<int>(dztrader::Direction::Long));
    EXPECT_EQ(scalar_int("SELECT position_effect FROM trades"),
              static_cast<int>(dztrader::PositionEffect::Open));
    EXPECT_DOUBLE_EQ(scalar_double("SELECT price FROM trades"), 3900.0);
    EXPECT_EQ(scalar_int("SELECT volume FROM trades"), 1);
    EXPECT_EQ(scalar_int("SELECT time FROM trades"), 36000);
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.settlement_id') FROM trades"), 11);
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.broker_order_seq') FROM trades"), 7);
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.sequence_no') FROM trades"), 3);

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT avg_price FROM orders WHERE order_id=253"), 3900.0);
    // 多头 2 → 3，今仓 1 → 2，昨仓不变。
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE instrument_id='IF2506'"), 3);
    EXPECT_EQ(scalar_int("SELECT today_volume FROM positions WHERE instrument_id='IF2506'"), 2);
    EXPECT_EQ(scalar_int("SELECT yd_volume FROM positions WHERE instrument_id='IF2506'"), 1);
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 0);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT price FROM positions WHERE instrument_id='IF2506'"),
                     3900.0);

    const Frames frames = take_frames();
    const auto trades = trade_reports_of(frames);
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades.front().order_id, 253);
    EXPECT_EQ(std::string(trades.front().trade_id), "T9001");
    EXPECT_EQ(std::string(trades.front().instrument_id), "IF2506");
    EXPECT_STREQ(trades.front().strategy_id, "strat1");
    EXPECT_DOUBLE_EQ(trades.front().price, 3900.0);
    EXPECT_EQ(trades.front().volume, 1);
    EXPECT_EQ(trades.front().direction, dztrader::Direction::Long);
    EXPECT_EQ(trades.front().position_effect, dztrader::PositionEffect::Open);

    const auto orders = order_reports_of(frames);
    ASSERT_EQ(orders.size(), 1u)
        << "a trade that changes the average must refresh the order with exactly one ORDER_REPORT";
    EXPECT_EQ(orders.front().order_id, 253);
    EXPECT_DOUBLE_EQ(orders.front().avg_price, 3900.0);
    EXPECT_EQ(orders.front().status, dztrader::OrderStatus::NotTraded);
    EXPECT_LT(trades.front().seq, orders.front().seq)
        << "the trade frame must be written before its avg-refresh order frame";

    const auto positions = position_reports_of(frames);
    ASSERT_FALSE(positions.empty()) << "a filled open trade must push POSITION_INFO";
    EXPECT_EQ(positions.back().volume, 3);
    EXPECT_EQ(positions.back().today_volume, 2);
    EXPECT_EQ(positions.back().yd_volume, 1);
    EXPECT_EQ(positions.back().frozen_volume, 0);
    EXPECT_LT(orders.front().seq, positions.back().seq);

    // 重复同 TradeID（同交易日/交易所/成交号）被去重：不新增行、不推任何帧、不改持仓。
    backend().inject_rtn_trade(trade);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades"), 1);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE instrument_id='IF2506'"), 3);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT avg_price FROM orders WHERE order_id=253"), 3900.0);
    const Frames dup_frames = take_frames();
    EXPECT_TRUE(trade_reports_of(dup_frames).empty());
    EXPECT_TRUE(order_reports_of(dup_frames).empty());
    EXPECT_TRUE(position_reports_of(dup_frames).empty());
    EXPECT_TRUE(notifications_.empty());
}

TEST_F(TdOrderReportTest, TradeBeforeOrderReportMatchesUniqueOrderRefThenOrderCarriesAvg) {
    ready_with_login();
    session_->place_order(
        make_req(dztrader::Direction::Long, dztrader::PositionEffect::Open, 254, 2));
    ASSERT_EQ(backend().order_insert_requests.size(), 1u);
    const CThostFtdcInputOrderField sent = backend().order_insert_requests.back().field;
    (void)take_frames();

    // 没有先序委托回报：成交以 OrderSysID 空 + 唯一 OrderRef 定位到本地单（不是外部单）。
    backend().inject_rtn_trade(
        trade_field(sent.OrderRef, "", "T9101", 1, 3910.0, "20261009", "10:00:00"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM trades"), 1);
    EXPECT_EQ(scalar_int("SELECT order_id FROM trades"), 254);
    EXPECT_EQ(scalar_text("SELECT strategy_id FROM trades"), "strat1");
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE strategy_id='/external'"), 0);
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE order_id=254"), 1);
    EXPECT_EQ(scalar_int("SELECT status FROM orders WHERE order_id=254"),
              static_cast<int>(dztrader::OrderStatus::Submitting))
        << "the seeded parent has not received its first counter order report yet";
    EXPECT_DOUBLE_EQ(scalar_double("SELECT avg_price FROM orders WHERE order_id=254"), 3910.0);
    (void)take_frames();

    // 随后委托回报到达：带上成交累计均价，状态推进到 PART_TRADED。
    backend().inject_rtn_order(order_report_for_input(sent, THOST_FTDC_OST_PartTradedQueueing, 1,
                                                      "    900254", "09:30:45"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT status FROM orders WHERE order_id=254"),
              static_cast<int>(dztrader::OrderStatus::PartTraded));
    EXPECT_EQ(scalar_int("SELECT volume_traded FROM orders WHERE order_id=254"), 1);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT avg_price FROM orders WHERE order_id=254"), 3910.0);
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.order_sys_id') FROM orders"), "    900254");
    {
        const Frames frames = take_frames();
        const auto orders = order_reports_of(frames);
        ASSERT_EQ(orders.size(), 1u);
        EXPECT_EQ(orders.front().order_id, 254);
        EXPECT_EQ(orders.front().status, dztrader::OrderStatus::PartTraded);
        EXPECT_DOUBLE_EQ(orders.front().avg_price, 3910.0);
    }

    // 委托回报建立 OrderSysID 索引后，后续成交只带 OrderSysID（OrderRef 为空）也能归属本地单。
    backend().inject_rtn_trade(
        trade_field("", "    900254", "T9102", 1, 3905.0, "20261009", "10:00:01"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades"), 2);
    EXPECT_EQ(scalar_int("SELECT order_id FROM trades WHERE trade_id='T9102'"), 254);
    EXPECT_EQ(scalar_text("SELECT strategy_id FROM trades WHERE trade_id='T9102'"), "strat1");
    EXPECT_DOUBLE_EQ(scalar_double("SELECT avg_price FROM orders WHERE order_id=254"), 3907.5);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1)
        << "both trades must stay on the single local parent row";
    (void)take_frames();
}

// ============================================================================
// 6. 外部单识别与撤单定位
// ============================================================================

TEST_F(TdOrderReportTest, ExternalRtnOrderCreatesExternalRowAndCancelUsesReportSysId) {
    ready_with_login();
    // 生产由启动链按 DB MAX(order_id)+1 播种；空库等价于从 1 开始。
    order_id_meta_->ensure_at_least(1);

    backend().inject_rtn_order(rtn_order_field("000000000777", THOST_FTDC_OST_NoTradeQueueing, 1, 0,
                                               "    900787", "20261009", "09:30:45"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    const int64_t external_order_id = scalar_int("SELECT order_id FROM orders");
    EXPECT_GT(external_order_id, 0);
    EXPECT_EQ(scalar_text("SELECT strategy_id FROM orders"),
              dztrader::platform::STRATEGY_ID_EXTERNAL);
    EXPECT_EQ(scalar_text("SELECT instrument_id FROM orders"), "IF2506");
    EXPECT_EQ(scalar_text("SELECT exchange_id FROM orders"), "CFFEX");
    EXPECT_EQ(scalar_int("SELECT direction FROM orders"),
              static_cast<int>(dztrader::Direction::Long));
    EXPECT_EQ(scalar_int("SELECT position_effect FROM orders"),
              static_cast<int>(dztrader::PositionEffect::Open));
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::NotTraded));
    EXPECT_EQ(scalar_int("SELECT volume FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT volume_traded FROM orders"), 0);
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.order_ref') FROM orders"), "000000000777");
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.order_sys_id') FROM orders"), "    900787");
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.front_id') FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.session_id') FROM orders"), 1);

    {
        const Frames frames = take_frames();
        const auto orders = order_reports_of(frames);
        ASSERT_EQ(orders.size(), 1u);
        EXPECT_EQ(orders.front().order_id, external_order_id);
        EXPECT_EQ(orders.front().seq, static_cast<uint64_t>(scalar_int("SELECT seq FROM orders")));
        EXPECT_STREQ(orders.front().strategy_id, dztrader::platform::STRATEGY_ID_EXTERNAL);
        EXPECT_STREQ(orders.front().instrument_id, "IF2506");
        EXPECT_EQ(orders.front().status, dztrader::OrderStatus::NotTraded);
        EXPECT_EQ(orders.front().volume, 1);
    }

    // 外部单也登记撤单定位：后续撤单走方式 A（回报里的 OrderSysID 原样）。
    ASSERT_EQ(CancelOutcome::AllSent, session_->cancel_order(external_order_id));
    ASSERT_EQ(backend().cancel_requests.size(), 1u);
    const auto& action = backend().cancel_requests.front().field;
    EXPECT_STREQ(action.OrderSysID, "    900787");
    EXPECT_STREQ(action.OrderRef, "");
    EXPECT_EQ(action.FrontID, 0);
    EXPECT_EQ(action.SessionID, 0);
    EXPECT_STREQ(action.ExchangeID, "CFFEX");
    EXPECT_STREQ(action.InstrumentID, "IF2506");
    EXPECT_EQ(action.ActionFlag, THOST_FTDC_AF_Delete);
    EXPECT_EQ(pump_all(), 0u) << "a happy cancel request schedules no callback";
    EXPECT_TRUE(take_frames().empty()) << "an accepted cancel request writes no order report";
    EXPECT_TRUE(notifications_.empty());
}

TEST_F(TdOrderReportTest, ExternalTradeBelongsToExternalOrderAndUnknownErrRtnNotifiesWithoutRow) {
    ready_with_login();
    order_id_meta_->ensure_at_least(1);
    backend().inject_rtn_order(rtn_order_field("000000000777", THOST_FTDC_OST_NoTradeQueueing, 1, 0,
                                               "    900787", "20261009", "09:30:45"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();
    const int64_t external_order_id = scalar_int("SELECT order_id FROM orders");
    ASSERT_GT(external_order_id, 0);
    ASSERT_EQ(scalar_text("SELECT strategy_id FROM orders"),
              dztrader::platform::STRATEGY_ID_EXTERNAL);
    (void)take_frames();

    backend().inject_rtn_trade(
        trade_field("000000000777", "    900787", "T9201", 1, 3900.0, "20261009", "10:00:00"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM trades"), 1);
    EXPECT_EQ(scalar_int("SELECT order_id FROM trades"), external_order_id);
    EXPECT_EQ(scalar_text("SELECT strategy_id FROM trades"),
              dztrader::platform::STRATEGY_ID_EXTERNAL);
    EXPECT_EQ(scalar_text("SELECT instrument_id FROM trades"), "IF2506");
    EXPECT_EQ(scalar_text("SELECT trade_id FROM trades"), "T9201");
    {
        const Frames frames = take_frames();
        const auto trades = trade_reports_of(frames);
        ASSERT_EQ(trades.size(), 1u);
        EXPECT_EQ(trades.front().order_id, external_order_id);
        EXPECT_STREQ(trades.front().strategy_id, dztrader::platform::STRATEGY_ID_EXTERNAL);
        EXPECT_EQ(std::string(trades.front().trade_id), "T9201");
    }

    // 未知 OrderRef 的异步错误回报：仍发通知（popup=true，ADR 0093 决策 3），但不建外部单、
    // 不落新行、不推委托帧。
    CThostFtdcInputOrderField unknown_input{};
    std::strcpy(unknown_input.InstrumentID, "IF2506");
    std::strcpy(unknown_input.ExchangeID, "CFFEX");
    std::strcpy(unknown_input.OrderRef, "000009999999");
    unknown_input.Direction = THOST_FTDC_D_Buy;
    unknown_input.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
    unknown_input.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    unknown_input.LimitPrice = 3900.0;
    unknown_input.VolumeTotalOriginal = 1;
    FakeCallback unknown;
    unknown.kind = FakeCallbackKind::kErrRtnOrderInsert;
    unknown.input_order = unknown_input;
    unknown.rsp_info = rsp_info(16, "exchange rejected");
    backend().inject_callback(unknown);
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 1u);
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
    EXPECT_TRUE(n.popup);
    EXPECT_EQ(n.message,
              "下单被拒：账户 acc1 合约 IF2506 订单引用 000009999999 错误码 16：exchange rejected");
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1)
        << "an unknown-OrderRef error report must not create an external order row";
    EXPECT_EQ(scalar_int("SELECT order_id FROM orders"), external_order_id);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades"), 1);
    EXPECT_TRUE(order_reports_of(take_frames()).empty());
}

// ============================================================================
// 7. 跨交易日回报丢弃
// ============================================================================

TEST_F(TdOrderReportTest, CrossDayRtnOrderIsDroppedNotifiesAndRequestsLogoutOnce) {
    ready_with_login();
    backend().inject_rtn_order(rtn_order_field(kFirstOrderRef, THOST_FTDC_OST_NoTradeQueueing, 1, 0,
                                               "    900901", kNextDayText, "09:30:45"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();
    // 同一会话再来一条跨日回报：只通知/请求一次。
    backend().inject_rtn_order(rtn_order_field(kFirstOrderRef, THOST_FTDC_OST_PartTradedQueueing, 1,
                                               0, "    900902", kNextDayText, "09:30:46"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 1u);
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(n.popup) << "forced logout is destructive: it must pop up";
    EXPECT_NE(n.message.find("不一致"), std::string::npos) << n.message;
    EXPECT_TRUE(session_->take_cross_day_logout_request());
    EXPECT_FALSE(session_->take_cross_day_logout_request()) << "one-shot per session";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades"), 0);
    const auto frames_after = read_frame_instruments();
    EXPECT_TRUE(frames_after.orders.empty()) << "a rejected cross-day report must not be pushed";
    EXPECT_TRUE(frames_after.trades.empty());
}

TEST_F(TdOrderReportTest, CrossDayRtnTradeIsDroppedNotifiesAndRequestsLogoutOnce) {
    ready_with_login();
    backend().inject_rtn_trade(
        trade_field(kFirstOrderRef, "    900902", "T9301", 1, 3900.0, kNextDayText, "10:00:00"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();
    backend().inject_rtn_trade(
        trade_field(kFirstOrderRef, "    900902", "T9302", 1, 3900.0, kNextDayText, "10:00:01"));
    ASSERT_EQ(pump_all(), 1u);
    flush_order_reports();

    ASSERT_EQ(notifications_.size(), 1u);
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(n.popup) << "forced logout is destructive: it must pop up";
    EXPECT_NE(n.message.find("不一致"), std::string::npos) << n.message;
    EXPECT_TRUE(session_->take_cross_day_logout_request());
    EXPECT_FALSE(session_->take_cross_day_logout_request()) << "one-shot per session";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
    const auto frames_after = read_frame_instruments();
    EXPECT_TRUE(frames_after.trades.empty()) << "a rejected cross-day report must not be pushed";
    EXPECT_TRUE(frames_after.orders.empty());
}

}  // namespace
}  // namespace dztrader::ctp
