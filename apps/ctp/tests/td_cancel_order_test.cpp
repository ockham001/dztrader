/**
 * @file td_cancel_order_test.cpp
 * @brief td 撤单请求构造与会话定位的**会话级**行为（#553 / 契约 td-order「撤单定位语义」）。
 *
 * 为什么另起目标（与 `td_place_order_validation_test` / `td_position_lifecycle_test` 的分工）：
 * 那两个目标各钉自己的轴（委托准入枚举校验 / 持仓快照生命周期）。撤单链路的判据全在
 * `AccountSession::cancel_order()` 里 —— 两条定位方式各自的必填字段、方式 A 优先且不带
 * 会话级旧值、无可用定位字段时本地失败、登录日装载重建定位信息后重启前的挂单仍可撤。
 * 把第三个轴塞进已有文件会让「哪个用例钉哪条行为」更难读。
 *
 * 本目标只需要两个观察面：撤单发送钩子捕获到的**真正构造出的请求**、登录日装载重建后的
 * 撤单定位上下文。因此夹具是那两处的子集（真 SQLite + 真 `PersistWriter` + 真
 * `AccountSession`），不读 SHM 帧、不连柜台。
 *
 * 为什么不把夹具抽成共享头（`docs/unit-test-standard.md` §5.2）：另外两处夹具还带 SHM 帧
 * 读取 / 查询钩子 / 通知记录等本目标不用的成员，抽公共基类要同时改两个 460 / 2525 行目标
 * 的夹具，风险高于收益。**收敛方向**（登记，留给下一次动这两个目标的票）：把公共部分
 * （临时库 + PersistWriter + 会话工厂 + 发送钩子捕获）抽成 `td_account_session_fixture.h`
 * 并登记到共享测试头索引，三处继承。本票只新增第三个目标，不改两处既有夹具。
 *
 * 边界（诚实声明）：`open()` 才会创建真实 `CThostFtdcTraderApi`，本目标不调它。因此：
 * - 本目标不注入报单发送钩子（#576 新增的第 8 个钩子），订单不经 `place_order()` 建立；
 *   撤单上下文用 `seed_cancel_context_for_test` 注入 —— 与生产 `place_order()` 写入的是同一
 *   结构（该注入口存在的理由见 td_account_session.h）。**代价**：`place_order()` 那段撤单定位
 *   登记（order_ref 补零 + 登录响应的 FrontID/SessionID）在本目标没有会话级用例；纯函数层由
 *   `td_ctp_mapping_test` 断言请求字段，`order_ref -> order_id/strategy` 映射链由
 *   `td_place_order_validation_test` 的 #576 钩子用例覆盖；`CancelContext` 的**回报回填**由本
 *   目标的 `ReportFillsOrderSysIdThenCancelUsesMethodA` 覆盖，`place_order()` 的**登记取值**仍
 *   只由生产代码保证。
 * - `broker_id_` 只在 `open()` 里赋值，因此会话级请求的 `BrokerID` 在本夹具里为空；该字段
 *   的填充由纯函数测试
 * `ToInputOrderActionFieldTest.MethodAFillsAllRequiredFieldsAndOmitsSessionTriple`
 *   以配置值断言，本文件只断言其余六个必填字段。
 * - 登录链走不到 Ready（基准持仓查询解引用 `api_`），重启场景用
 *   `load_trading_day_baseline_for_test()` 驱动生产装载函数，再 `enter_ready_for_test()`。
 */

#include <gtest/gtest.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <nlohmann/json.hpp>

#include <dztrader/core/timer_queue.h>
#include <dztrader/data_type.h>
#include <dztrader/date_time/date.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/named_semaphore.h>
#include <dztrader/shm/order_id_meta.h>
#include <dztrader/shm/writer.h>
#include <dztrader/tdstore/trade_db.h>

#include "common/ctp_events.h"
#include "td/td_account_session.h"
#include "td/td_events.h"
#include "td/td_persist_writer.h"
#include "test_temp_dir.h"
#include "test_util.h"

namespace dztrader::ctp {
namespace {

class TdCancelOrderTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::string db_path_;
    std::string channel_name_;
    std::filesystem::path shm_dir_;

    std::unique_ptr<shm::NamedSemaphore> sem_;
    std::unique_ptr<shm::MultiWriter> writer_;
    std::unique_ptr<shm::OrderIdMeta> order_id_meta_;
    std::unique_ptr<PersistWriter> persist_;
    dztrader::core::TimerQueue timer_queue_;
    MpmcQueuePtr queue_;
    std::unique_ptr<AccountSession> session_;

    /// 撤单发送钩子捕获到的请求（**真正构造出的字段**）。
    /// 断言只认这些字段：钩子被调用次数不能证明字段齐全（#553 缺陷正是没有字段断言）。
    struct SentCancel {
        CThostFtdcInputOrderActionField field{};
        int request_id = -1;
    };
    std::vector<SentCancel> sent_;
    int send_ret_ = 0;  ///< 发送钩子返回码（0 = 成功；非 0 构造发送失败路径）

    static constexpr int32_t kDay = 20735;  ///< 20261009
    static constexpr const char* kTradingDayText = "20261009";

    void SetUp() override {
        ASSERT_EQ(kDay, day(2026, 10, 9)) << "kDay constant drifted from 2026-10-09";
        dir_ = dztrader::test::unique_temp_dir("dz_td_cancel_order_test");
        std::filesystem::create_directories(dir_);
        db_path_ = (dir_ / "trade.db").string();
        (void)dztrader::tdstore::ensure_trade_db(db_path_);

        channel_name_ = dztrader::shm::test::unique_channel_name("dz_td_cancel");
        shm_dir_ = dir_ / "shm";
        std::filesystem::create_directories(shm_dir_);
        const shm::ChannelConfig cfg{.channel_name = channel_name_,
                                     .shm_dir = shm_dir_,
                                     .meta_file_size = 4 * 1024 * 1024,
                                     .page_size = 1 * 1024 * 1024,
                                     .lock_memory = false,
                                     .prefetch_memory = false};
        auto meta = std::make_shared<shm::ChannelMeta>(shm::ChannelMeta::open_or_create(cfg));
        writer_ =
            std::make_unique<shm::MultiWriter>(shm::MultiWriter::create(meta, "td_cancel_test"));
        order_id_meta_ = std::make_unique<shm::OrderIdMeta>(
            shm::OrderIdMeta::open_or_create("dz_order_id_cancel_test", shm_dir_));
        sem_ = std::make_unique<shm::NamedSemaphore>(channel_name_ + "_sem");
        queue_ = std::make_shared<MpmcQueue>(sem_.get(), 1024);

        persist_ = std::make_unique<PersistWriter>(db_path_, "dztd_test");
        persist_->open();
        persist_->start_writer();

        session_ = std::make_unique<AccountSession>(
            "acc1", *order_id_meta_, *writer_, *persist_, queue_, timer_queue_,
            /*account_state_cb=*/nullptr, /*seq_allocator=*/nullptr,
            /*notify=*/nullptr);
        session_->set_trading_day(kDay);
        session_->set_order_action_send_hook(
            [this](CThostFtdcInputOrderActionField& f, int request_id) {
                SentCancel captured{};
                captured.field = f;
                captured.request_id = request_id;
                sent_.push_back(captured);
                return send_ret_;
            });
    }

    void TearDown() override {
        session_.reset();
        if (persist_) {
            persist_->stop();
        }
        persist_.reset();
        queue_.reset();
        sem_.reset();
        order_id_meta_.reset();
        writer_.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
        dztrader::shm::test::cleanup_channel(channel_name_, shm_dir_);
    }

    static int32_t day(int y, int m, int d) {
        return dztrader::Date::from_year_month_day(y, m, d).days_since_epoch();
    }

    /// 写入一条当日委托行（schema v1 列清单；只填重建撤单定位需要的列）。
    /// 等价于「td 进程重启前这笔委托已经落库」，ext 里带 CTP 回报的 order_ref / OrderSysID。
    void insert_day_order(int64_t order_id,
                          const std::string& order_ref,
                          const std::string& order_sys_id) {
        SQLite::Database db(db_path_, SQLite::OPEN_READWRITE);
        db.exec("PRAGMA busy_timeout=5000");
        nlohmann::json ext = {{"order_ref", order_ref}};
        if (!order_sys_id.empty()) {
            ext["order_sys_id"] = order_sys_id;
        }
        SQLite::Statement s(
            db,
            "INSERT OR REPLACE INTO orders (account_id, date, order_id, strategy_id,"
            " instrument_id, exchange_id, direction, status, volume, volume_traded, seq,"
            " gateway, ext) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)");
        s.bind(1, "acc1");
        s.bind(2, kTradingDayText);
        s.bind(3, order_id);
        s.bind(4, "strat1");
        s.bind(5, "IF2506");
        s.bind(6, "CFFEX");
        s.bind(7, static_cast<int>(DZ_DIRECTION_LONG));
        s.bind(8, static_cast<int>(DZ_ORDER_NOT_TRADED));
        s.bind(9, 1);          // volume
        s.bind(10, 0);         // volume_traded
        s.bind(11, order_id);  // seq
        s.bind(12, "dztd_test");
        s.bind(13, ext.dump());
        s.exec();
    }

    /// 一条 CTP 委托回报（正常字段齐全；order_sys_id 可空 = 尚未被交易所接受）。
    static OnRtnOrderField make_rtn_order(const char* order_ref,
                                          const char* order_sys_id,
                                          int32_t front_id,
                                          int32_t session_id) {
        OnRtnOrderField f{};
        std::strcpy(f.order.BrokerID, "9999");
        std::strcpy(f.order.InvestorID, "acc1");
        std::strcpy(f.order.InstrumentID, "IF2506");
        std::strcpy(f.order.ExchangeID, "CFFEX");
        std::strcpy(f.order.OrderRef, order_ref);
        std::strcpy(f.order.OrderSysID, order_sys_id);
        std::strcpy(f.order.TradingDay, kTradingDayText);
        f.order.FrontID = front_id;
        f.order.SessionID = session_id;
        f.order.Direction = THOST_FTDC_D_Buy;
        f.order.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
        f.order.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
        f.order.LimitPrice = 3900.0;
        f.order.VolumeTotalOriginal = 1;
        f.order.OrderStatus = THOST_FTDC_OST_NoTradeQueueing;
        std::strcpy(f.order.InsertTime, "09:30:45");
        std::strcpy(f.order.UpdateTime, "09:30:45");
        f.account_id = "acc1";
        return f;
    }
};

// ============================================================================
// AC(#553): 撤单请求包含 CTP 要求的全部必填字段；方式 A 优先、方式 B 兜底
// ============================================================================

TEST_F(TdCancelOrderTest, CancelUsesOrderSysIdLocatorAndFillsRequiredFields) {
    // 连接前建立的挂单：定位上下文来自柜台回报（OrderSysID + ExchangeID），
    // front/session 是旧会话值 —— 重连后这两个字段已作废，不能用它们定位。
    session_->seed_cancel_context_for_test(
        /*order_id=*/7, CancelContext{.order_ref = "000000000001",
                                      .order_sys_id = "    900001",
                                      .exchange_id = "CFFEX",
                                      .instrument_id = "IF2506",
                                      .front_id = 11,  // 旧会话值
                                      .session_id = 222});
    session_->enter_ready_for_test();

    ASSERT_TRUE(session_->cancel_order(7));
    ASSERT_EQ(sent_.size(), 1u) << "a ready cancel with a usable locator must reach ReqOrderAction";
    const auto& f = sent_.front().field;

    // 公共必填（CTP 原文）：BrokerID / InvestorID / UserID / InstrumentID / ExchangeID /
    // ActionFlag / OrderActionRef。其中 UserID / InstrumentID / ExchangeID / OrderActionRef
    // 正是 #553 之前缺失的四个字段。BrokerID 由 open() 从配置填入（本夹具不调 open，故此处
    // 不断言；该字段的填充由纯函数测试 ToInputOrderActionFieldTest 以配置值断言）。
    EXPECT_STREQ(f.InvestorID, "acc1");
    EXPECT_STREQ(f.UserID, "acc1");
    EXPECT_STREQ(f.InstrumentID, "IF2506");
    EXPECT_STREQ(f.ExchangeID, "CFFEX");
    EXPECT_EQ(f.ActionFlag, THOST_FTDC_AF_Delete);
    EXPECT_EQ(f.OrderActionRef, 1);
    EXPECT_EQ(sent_.front().request_id, f.RequestID)
        << "the nRequestID argument and the struct RequestID must be the same request";

    // 方式 A 的定位字段按回报原样（含前导空格，CTP 要求不可增减）
    EXPECT_STREQ(f.OrderSysID, "    900001");
    // 会话级字段不得混进方式 A 的请求：否则柜台按方式 B 理解，重连后的旧值必然定位失败
    EXPECT_STREQ(f.OrderRef, "");
    EXPECT_EQ(f.FrontID, 0);
    EXPECT_EQ(f.SessionID, 0);
}

TEST_F(TdCancelOrderTest, CancelFallsBackToOrderRefBeforeReportArrives) {
    // 刚提交、回报未到：没有 OrderSysID，只能退回方式 B（本会话的 front/session + order_ref）
    session_->seed_cancel_context_for_test(
        /*order_id=*/8, CancelContext{.order_ref = "000000000002",
                                      .order_sys_id = {},
                                      .exchange_id = "SHFE",
                                      .instrument_id = "rb2510",
                                      .front_id = 5,
                                      .session_id = 1234});
    session_->enter_ready_for_test();

    ASSERT_TRUE(session_->cancel_order(8));
    ASSERT_EQ(sent_.size(), 1u);
    const auto& f = sent_.front().field;

    EXPECT_STREQ(f.InvestorID, "acc1");
    EXPECT_STREQ(f.UserID, "acc1");
    EXPECT_STREQ(f.InstrumentID, "rb2510");
    EXPECT_STREQ(f.ExchangeID, "SHFE");
    EXPECT_EQ(f.ActionFlag, THOST_FTDC_AF_Delete);
    EXPECT_EQ(f.OrderActionRef, 1);
    // 方式 B 的定位字段
    EXPECT_STREQ(f.OrderRef, "000000000002");
    EXPECT_EQ(f.FrontID, 5);
    EXPECT_EQ(f.SessionID, 1234);
    EXPECT_STREQ(f.OrderSysID, "");
}

TEST_F(TdCancelOrderTest, ReportFillsOrderSysIdThenCancelUsesMethodA) {
    // 下单后先登记方式 B 的上下文；柜台回报到达后补上 OrderSysID —— 之后撤单改走方式 A。
    // 这是「重连后仍能撤销连接前建立的挂单」的运行期来源（AC3）：定位字段来自回报，
    // 不再依赖会话级三元组。
    session_->seed_cancel_context_for_test(
        /*order_id=*/9, CancelContext{.order_ref = "000000000001",
                                      .order_sys_id = {},
                                      .exchange_id = "CFFEX",
                                      .instrument_id = "IF2506",
                                      .front_id = 5,
                                      .session_id = 1234});
    session_->seed_order_ref_for_test("000000000001", 9);
    session_->on_rtn_order(make_rtn_order("000000000001", "    900009", 5, 1234));
    session_->enter_ready_for_test();

    ASSERT_TRUE(session_->cancel_order(9));
    ASSERT_EQ(sent_.size(), 1u);
    const auto& f = sent_.front().field;
    EXPECT_STREQ(f.OrderSysID, "    900009") << "the report's OrderSysID must be adopted verbatim";
    EXPECT_STREQ(f.OrderRef, "") << "method A must win once the report carries an OrderSysID";
    EXPECT_EQ(f.FrontID, 0);
    EXPECT_EQ(f.SessionID, 0);
}

TEST_F(TdCancelOrderTest, EarlyReportFillsSessionTripleThenCancelUsesMethodB) {
    // 柜台回报早于 OrderSysID 可用：回报只带 FrontID/SessionID（尚未被交易所接受）。
    // 撤单上下文按回报覆盖后，三元组齐 → 走方式 B。这条钉住「回报也是方式 B 定位字段的来源」，
    // 不只下单登记那一路。
    session_->seed_cancel_context_for_test(
        /*order_id=*/12, CancelContext{.order_ref = "000000000001",
                                       .order_sys_id = {},
                                       .exchange_id = "CFFEX",
                                       .instrument_id = "IF2506"});
    session_->seed_order_ref_for_test("000000000001", 12);
    session_->on_rtn_order(make_rtn_order("000000000001", /*order_sys_id=*/"", 5, 1234));
    session_->enter_ready_for_test();

    ASSERT_TRUE(session_->cancel_order(12));
    ASSERT_EQ(sent_.size(), 1u);
    const auto& f = sent_.front().field;
    EXPECT_STREQ(f.OrderSysID, "");
    EXPECT_STREQ(f.OrderRef, "000000000001");
    EXPECT_EQ(f.FrontID, 5) << "the session triple learned from the report must be used";
    EXPECT_EQ(f.SessionID, 1234);
}

TEST_F(TdCancelOrderTest, CancelAfterReconnectStillUsesSessionIndependentLocator) {
    // 直接覆盖 AC3：连接前建立的挂单（上下文已在 map 里）在断线后仍然可撤。
    // 设计 §9.4 要求断线保留 order_ref_map_（重放去重 / 撤单定位都靠它）；本用例在会话级
    // 钉住「断线 → 重连进入 Ready → 撤单仍按回报告的 OrderSysID 走方式 A」，
    // 不把「旧会话 FrontID/SessionID 还能用」当假设。
    session_->seed_cancel_context_for_test(
        /*order_id=*/51, CancelContext{.order_ref = "000000000051",
                                       .order_sys_id = "    900051",
                                       .exchange_id = "CFFEX",
                                       .instrument_id = "IF2506",
                                       .front_id = 5,  // 断线前的会话值
                                       .session_id = 1234});
    session_->seed_order_ref_for_test("000000000051", 51);
    session_->enter_ready_for_test();

    session_->on_front_disconnected(/*reason=*/0);
    ASSERT_NE(session_->state(), TdState::Ready) << "premise: disconnect leaves Ready";
    // 重连后的登录链由 on_rsp_user_login → 收尾链驱动（本目标不驱动它，见文件头边界）；
    // 这里直接重放登录链到 Ready，被验证的是「映射保留 + 定位与会话无关」。
    session_->enter_ready_for_test();

    ASSERT_TRUE(session_->cancel_order(51))
        << "an order created before the reconnect must stay cancellable";
    ASSERT_EQ(sent_.size(), 1u);
    const auto& f = sent_.front().field;
    EXPECT_STREQ(f.OrderSysID, "    900051");
    EXPECT_STREQ(f.OrderRef, "") << "the stale session triple must not be sent as method B";
    EXPECT_EQ(f.FrontID, 0);
    EXPECT_EQ(f.SessionID, 0);
}

TEST_F(TdCancelOrderTest, CancelFailsLocallyWhenNoLocatorUsable) {
    // 回报未到（无 OrderSysID）且会话三元组不齐：本地失败，**不发半填请求**。
    // 「不静默」的落点是 cancel_order 的 ERROR 日志（含各定位字段现场）；可观察的失败面 =
    // 返回 false + 钩子未被调用（半填请求只会被柜台拒绝，还白占流控配额）。
    session_->seed_cancel_context_for_test(
        /*order_id=*/10, CancelContext{.order_ref = "000000000003",
                                       .order_sys_id = {},
                                       .exchange_id = "CFFEX",
                                       .instrument_id = "IF2506",
                                       .front_id = 0,
                                       .session_id = 0});
    session_->enter_ready_for_test();

    EXPECT_FALSE(session_->cancel_order(10));
    EXPECT_TRUE(sent_.empty()) << "an incomplete cancel request must never reach the counter";
}

TEST_F(TdCancelOrderTest, CancelFailsLocallyAndDoesNotSendWhenOrderUnknown) {
    session_->enter_ready_for_test();
    EXPECT_FALSE(session_->cancel_order(404));
    EXPECT_TRUE(sent_.empty());
}

TEST_F(TdCancelOrderTest, CancelRejectedWhenNotReadyDoesNotSend) {
    // 未就绪守卫仍在：会话停在 Idle 时撤单不发送（状态帧语义：未就绪不接受业务请求）
    session_->seed_cancel_context_for_test(
        /*order_id=*/11, CancelContext{.order_ref = "000000000001",
                                       .order_sys_id = "    900011",
                                       .exchange_id = "CFFEX",
                                       .instrument_id = "IF2506"});
    EXPECT_FALSE(session_->cancel_order(11));
    EXPECT_TRUE(sent_.empty());
}

TEST_F(TdCancelOrderTest, OrderActionRefIncrementsPerSentRequest) {
    // CTP 要求 OrderActionRef 会话内递增；两次撤单必须拿到递增的操作引用。
    session_->seed_cancel_context_for_test(
        /*order_id=*/21, CancelContext{.order_ref = "000000000021",
                                       .order_sys_id = "    900021",
                                       .exchange_id = "CFFEX",
                                       .instrument_id = "IF2506"});
    session_->seed_cancel_context_for_test(
        /*order_id=*/22, CancelContext{.order_ref = "000000000022",
                                       .order_sys_id = "    900022",
                                       .exchange_id = "CFFEX",
                                       .instrument_id = "IF2506"});
    session_->enter_ready_for_test();

    ASSERT_TRUE(session_->cancel_order(21));
    ASSERT_TRUE(session_->cancel_order(22));
    ASSERT_EQ(sent_.size(), 2u);
    EXPECT_EQ(sent_[0].field.OrderActionRef, 1);
    EXPECT_EQ(sent_[1].field.OrderActionRef, 2);
    EXPECT_NE(sent_[0].request_id, sent_[1].request_id)
        << "each cancel is a separate request (nRequestID must not repeat)";
}

TEST_F(TdCancelOrderTest, SendFailureIsReportedToCaller) {
    // 发送返回非 0（-1 网络 / -2 未登录 / -3 流控）：cancel_order 返回 false，让调用方感知。
    send_ret_ = -3;
    session_->seed_cancel_context_for_test(
        /*order_id=*/31, CancelContext{.order_ref = "000000000031",
                                       .order_sys_id = "    900031",
                                       .exchange_id = "CFFEX",
                                       .instrument_id = "IF2506"});
    session_->enter_ready_for_test();

    EXPECT_FALSE(session_->cancel_order(31));
    EXPECT_EQ(sent_.size(), 1u) << "the request was attempted; only the send result failed";
}

// ============================================================================
// AC(#553): td 进程重启后，登录日装载重建撤单定位信息，重启前的挂单仍可撤
// ============================================================================

TEST_F(TdCancelOrderTest, RestartDayLoadRebuildsLocatorAndCancelStillWorks) {
    // 进程重启前：柜台回报已到，委托行落库（ext 带 order_ref + OrderSysID）。
    insert_day_order(/*order_id=*/101, "000000000101", "    900101");
    // 重启后登录：登录日装载从当日委托行重建撤单定位（生产由 on_rsp_user_login 调用同一函数）。
    SQLite::Database ro(db_path_, SQLite::OPEN_READONLY);
    ro.exec("PRAGMA busy_timeout=5000");
    session_->set_read_db_provider([&ro]() -> SQLite::Database* { return &ro; });
    ASSERT_TRUE(session_->load_trading_day_baseline_for_test()) << "day load must succeed";
    session_->enter_ready_for_test();

    ASSERT_TRUE(session_->cancel_order(101))
        << "an order created before td restart must be cancellable";
    ASSERT_EQ(sent_.size(), 1u);
    const auto& f = sent_.front().field;
    // 方式 A：定位字段来自重启前的委托行，与会话无关（front/session 没有持久化，也未参与）
    EXPECT_STREQ(f.OrderSysID, "    900101");
    EXPECT_STREQ(f.ExchangeID, "CFFEX");
    EXPECT_STREQ(f.InstrumentID, "IF2506");
    EXPECT_STREQ(f.UserID, "acc1");
    EXPECT_STREQ(f.OrderRef, "");
    EXPECT_EQ(f.FrontID, 0);
    EXPECT_EQ(f.SessionID, 0);
}

TEST_F(TdCancelOrderTest, RestartDayLoadKeepsReportOnlyOrdersUncancellableLocally) {
    // 重启前刚提交、回报未到就重启：委托行里只有 order_ref（没有 OrderSysID），
    // 重建后的上下文没有可用定位字段 → 本地失败并记录（不静默、不发半填请求）。
    insert_day_order(/*order_id=*/102, "000000000102", /*order_sys_id=*/"");
    SQLite::Database ro(db_path_, SQLite::OPEN_READONLY);
    ro.exec("PRAGMA busy_timeout=5000");
    session_->set_read_db_provider([&ro]() -> SQLite::Database* { return &ro; });
    ASSERT_TRUE(session_->load_trading_day_baseline_for_test());
    session_->enter_ready_for_test();

    EXPECT_FALSE(session_->cancel_order(102))
        << "no OrderSysID and no session triple means the counter cannot locate the order";
    EXPECT_TRUE(sent_.empty());
}

TEST_F(TdCancelOrderTest, ReconnectDayLoadDoesNotOverwriteRuntimeLocator) {
    // 盘中重连也会跑登录日装载，但此时 order_ref_map_ 被保留（设计 §9.4）且比库内行**新**：
    // 持久化是异步的，库可能落后于刚收到的回报。重建若用旧行覆盖，会把刚拿到的 OrderSysID
    // 抹掉 —— 那条委托就再也撤不掉了。因此重建只在映射为空（进程重启）时执行。
    session_->seed_cancel_context_for_test(
        /*order_id=*/41, CancelContext{.order_ref = "000000000041",
                                       .order_sys_id = "    900041",
                                       .exchange_id = "CFFEX",
                                       .instrument_id = "IF2506",
                                       .front_id = 5,
                                       .session_id = 1234});
    session_->seed_order_ref_for_test("000000000041", 41);
    // 库内行落后：还没有 OrderSysID（该回报尚在持久化队列里 / 尚未提交）
    insert_day_order(/*order_id=*/41, "000000000041", /*order_sys_id=*/"");
    SQLite::Database ro(db_path_, SQLite::OPEN_READONLY);
    ro.exec("PRAGMA busy_timeout=5000");
    session_->set_read_db_provider([&ro]() -> SQLite::Database* { return &ro; });
    ASSERT_TRUE(session_->load_trading_day_baseline_for_test());
    session_->enter_ready_for_test();

    ASSERT_TRUE(session_->cancel_order(41));
    ASSERT_EQ(sent_.size(), 1u);
    EXPECT_STREQ(sent_.front().field.OrderSysID, "    900041")
        << "a stale DB row must not overwrite the locator learned from the live report";
}

}  // namespace
}  // namespace dztrader::ctp
