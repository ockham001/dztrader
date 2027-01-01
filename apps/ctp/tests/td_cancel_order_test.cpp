/**
 * @file td_cancel_order_test.cpp
 * @brief td 撤单请求构造与会话定位的**会话级**行为（#553 / #583 / 契约 td-order「撤单定位语义」）。
 *
 * 为什么另起目标（与 `td_place_order_validation_test` / `td_position_lifecycle_test` 的分工）：
 * 那两个目标各钉自己的轴（委托准入枚举校验 / 持仓快照生命周期）。撤单链路的判据全在
 * `AccountSession::cancel_order()` 里 —— 两条定位方式各自的必填字段、方式 A 优先且不带
 * 会话级旧值、无可用定位字段时本地失败、登录日装载重建定位信息后重启前的挂单仍可撤，
 * 以及 #583 的核心：**一次撤单要对该父单的全部未终态 leg 各发一次请求**（已终态 leg 跳过），
 * 重启后从 `orders.ext.legs` 数组恢复全部 leg 的坐标。
 * 把第三个轴塞进已有文件会让「哪个用例钉哪条行为」更难读。
 *
 * 本目标只需要两个观察面：假 CTP 库测试后端记录到的**真正构造出的撤单请求**
 * （`FakeCtpBackend::cancel_requests` 的 `.field` / `.request_id`，经生产
 * `api_->ReqOrderAction` 调用点）、登录日装载重建后的撤单定位上下文。夹具由
 * `TestHarness`（会话 + 假 CTP API / 测试后端 + 虚拟时钟）加真 SQLite + 真
 * `PersistWriter` 组成，不读 SHM 帧（重放识别回归用例读帧，用同一通道的 Reader），
 * 不连柜台。
 *
 * 测试端装配（#906 / ADR 0085）：`TestHarness` 经 `AccountSession` 的构造工厂在构造期注入
 * 假 `CThostFtdcTraderApi`，撤单请求走真实出站调用点；本目标不调用生产 `open()`（仅工厂缝
 * 用例显式验证 `open()`），常规响应由用例经公开 `on_*` 注入。共享的 `TestHarness` 由本票
 * 首用，其余两个 AccountSession 目标在 #907/#908 迁移；本文件保留自己的 SQLite / SHM /
 * 登录日装载辅助，不抽公共基类。
 *
 * 边界（诚实声明）：常规用例不调 `open()`，因此：
 * - 本目标不走 `place_order()`，订单不经 `place_order()` 建立；撤单上下文用
 *   `seed_cancel_context_for_test` 注入，或经登录日装载从委托行重建 —— 与生产
 *   `place_order()` / `rebuild_order_mappings` 写入的是同一结构（该注入口存在的理由见
 *   td_account_session.h）。**代价**：`place_order()` 那段撤单定位登记在本目标没有会话级
 *   用例；纯函数层由 `td_ctp_mapping_test` 断言请求字段，`order_ref -> order_id/strategy`
 *   映射链与多 leg 登记形态由 `td_place_order_validation_test` / `td_day_load_test` 覆盖。
 * - `broker_id_` 只在 `open()` 里赋值，因此常规用例的会话级请求 `BrokerID` 为空；该字段
 *   的填充由纯函数测试
 *   `ToInputOrderActionFieldTest.MethodAFillsAllRequiredFieldsAndOmitsSessionTriple`
 *   以配置值断言，本文件只断言其余六个必填字段。
 * - 登录链在此不由响应驱动到 Ready，重启/就绪场景用
 *   `load_trading_day_baseline_for_test()` 驱动生产装载函数，再 `enter_ready_for_test()`。
 */

#include <gtest/gtest.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <nlohmann/json.hpp>

#include <dztrader/core/timer_queue.h>
#include <dztrader/types.h>
#include <dztrader/date_time/date.h>
#include <dztrader/platform/strategy_identity.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/named_semaphore.h>
#include <dztrader/shm/order_id_meta.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>
#include <dztrader/marketstore/market_db.h>  // ensure_market_db（#643 两个写入者的库夹具）
#include <dztrader/tdstore/trade_db.h>

#include "fake_ctp/fake_ctp_backend.h"
#include "fake_ctp/fake_trader_api.h"
#include "persist_writers_fixture.h"
#include "shm_frame_reader.h"
#include "td/td_account_session.h"
#include "td/td_events.h"
#include "td/td_persist_writer.h"
#include "td_test_harness.h"
#include "test_temp_dir.h"
#include "test_util.h"

namespace dztrader::ctp {
namespace {

class TdCancelOrderTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::string db_path_;
    std::string market_db_path_;
    std::string channel_name_;
    std::filesystem::path shm_dir_;

    std::unique_ptr<shm::NamedSemaphore> sem_;
    std::unique_ptr<shm::MultiWriter> writer_;
    std::unique_ptr<shm::OrderIdMeta> order_id_meta_;
    dztrader::ctp::test::TwoPersistWriters writers_;
    dztrader::core::TimerQueue timer_queue_;
    TdMpmcQueuePtr queue_;
    std::unique_ptr<test::TestHarness> harness_;
    AccountSession* session_ = nullptr;  ///< 便捷访问；生命周期由 harness_ 持有
    /// 重放识别回归用例用：从创建时刻起读帧（在喂重放回报之前创建）。
    std::optional<shm::Reader> reader_;
    /// 模拟「进程重启后的登录日装载」的只读库连接（生命周期要覆盖整个用例）。
    std::unique_ptr<SQLite::Database> read_db_;

    /// 假 CTP 测试后端记录到的撤单请求（**真正构造出的字段**）。
    /// 断言只认这些字段：调用次数不能证明字段齐全（#553 缺陷正是没有字段断言）。
    std::vector<test::FakeCancelRequest>& sent() { return harness_->backend().cancel_requests; }
    test::FakeCtpBackend& backend() { return harness_->backend(); }

    static constexpr int32_t kDay = 20735;  ///< 20261009
    static constexpr const char* kTradingDayText = "20261009";
    /// 回报 `InsertTime` / `UpdateTime` = 09:30:45 对应的「交易日 + 秒」时刻（与
    /// `to_order_record` 落库口径一致，用于让重放基准精确命中）。
    static constexpr int64_t kReportEpoch = static_cast<int64_t>(kDay) * 86400 + 34245;

    void SetUp() override {
        ASSERT_EQ(kDay, day(2026, 10, 9)) << "kDay constant drifted from 2026-10-09";
        dir_ = dztrader::test::unique_temp_dir("dz_td_cancel_order_test");
        std::filesystem::create_directories(dir_);
        db_path_ = (dir_ / "trade.db").string();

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
        queue_ = std::make_shared<TdMpmcQueue>(sem_.get(), 1024);

        writers_.start(dir_);

        harness_ = std::make_unique<test::TestHarness>(
            "acc1", *order_id_meta_, *writer_, writers_.writers(), queue_, timer_queue_,
            /*account_state_cb=*/nullptr, /*seq_allocator=*/nullptr,
            /*notify=*/nullptr);
        ASSERT_NE(harness_->fake_api(), nullptr)
            << "TestHarness must hold the fake CTP API created by the constructor factory";
        session_ = &harness_->session();
        session_->set_trading_day(kDay);
    }

    void TearDown() override {
        session_ = nullptr;
        harness_.reset();  // 先触发会话析构（disconnect → api_->Release()），再停 writers
        read_db_.reset();
        writers_.stop();
        queue_.reset();
        sem_.reset();
        order_id_meta_.reset();
        writer_.reset();
        reader_.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
        dztrader::shm::test::cleanup_channel(channel_name_, shm_dir_);
    }

    static int32_t day(int y, int m, int d) {
        return dztrader::Date::from_year_month_day(y, m, d).days_since_epoch();
    }

    /// 写入一条当日委托行（schema v1 列清单；只填重建撤单定位需要的列）。
    /// 等价于「td 进程重启前这笔委托已经落库」，ext 里带 CTP 回报的 order_ref / OrderSysID。
    /// `strategy_id` 默认本地单；#788 的外部单用例显式传 `/external`（装载按该列还原归属）。
    void insert_day_order(int64_t order_id,
                          const std::string& order_ref,
                          const std::string& order_sys_id,
                          const nlohmann::json& extra_ext = nlohmann::json::object(),
                          dztrader::OrderStatus status = dztrader::OrderStatus::NotTraded,
                          int32_t volume = 1,
                          const char* strategy_id = "strat1",
                          int32_t volume_traded = 0) {
        SQLite::Database db(db_path_, SQLite::OPEN_READWRITE);
        db.exec("PRAGMA busy_timeout=5000");
        nlohmann::json ext = extra_ext;
        ext[kOrderExtOrderRef] = order_ref;
        if (!order_sys_id.empty()) {
            ext[kOrderExtOrderSysId] = order_sys_id;
        }
        SQLite::Statement s(
            db,
            "INSERT OR REPLACE INTO orders (account_id, date, order_id, strategy_id,"
            " instrument_id, exchange_id, direction, status, volume, volume_traded, seq,"
            " gateway, ext) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)");
        s.bind(1, "acc1");
        s.bind(2, kTradingDayText);
        s.bind(3, order_id);
        s.bind(4, strategy_id);
        s.bind(5, "IF2506");
        s.bind(6, "CFFEX");
        s.bind(7, static_cast<int>(dztrader::Direction::Long));
        s.bind(8, static_cast<int>(status));
        s.bind(9, volume);
        s.bind(10, volume_traded);  // #810: 重放去重比 volume_traded, 建模已部分成交的行要用
        s.bind(11, order_id);       // seq
        s.bind(12, "dztd_test");
        s.bind(13, ext.dump());
        s.exec();
    }

    /// 一条 leg 的落库事实（`orders.ext.legs` 数组元素）。
    struct TestLeg {
        std::string order_ref;
        std::string order_sys_id;  ///< 空 = 回报未到（方式 A 不可用）
        dztrader::OrderStatus status = dztrader::OrderStatus::NotTraded;   ///< 柜台状态
        dztrader::PositionEffect effect = dztrader::PositionEffect::Open;  ///< 该 leg 的真实开平
        int32_t volume = 1;
        int32_t volume_traded = 0;
        int32_t volume_canceled = 0;
    };

    /// 写入一条**多 leg 父单**委托行（#583）：单值键表示主 leg，`ext.legs` 数组存全部 leg。
    /// 等价于「AUTO 拆 N leg 的父单在 td 进程重启前已落库」。
    void insert_multi_leg_day_order(int64_t order_id, const std::vector<TestLeg>& legs) {
        nlohmann::json ext = nlohmann::json::object();
        nlohmann::json arr = nlohmann::json::array();
        int32_t parent_volume = 0;
        for (const TestLeg& leg : legs) {
            nlohmann::json item = nlohmann::json::object();
            item[kOrderLegExtOrderRef] = leg.order_ref;
            if (!leg.order_sys_id.empty()) {
                item[kOrderLegExtOrderSysId] = leg.order_sys_id;
            }
            item[kOrderLegExtPositionEffect] = static_cast<int>(leg.effect);
            item[kOrderLegExtStatus] = static_cast<int>(leg.status);
            item[kOrderLegExtVolume] = leg.volume;
            item[kOrderLegExtVolumeTraded] = leg.volume_traded;
            if (leg.volume_canceled != 0) {
                item[kOrderLegExtVolumeCanceled] = leg.volume_canceled;
            }
            if (leg.status != dztrader::OrderStatus::Submitting) {
                // 已回报 leg 的柜台时间（重启后重放去重按 leg 比这几个字段）
                item[kOrderLegExtTime] = 34245;
                item[kOrderLegExtInsertTime] = kReportEpoch;
                item[kOrderLegExtUpdateTime] = kReportEpoch;
            }
            arr.push_back(std::move(item));
            parent_volume += leg.volume;
        }
        ext[kOrderExtLegs] = std::move(arr);
        insert_day_order(order_id, legs.front().order_ref, legs.front().order_sys_id, ext,
                         dztrader::OrderStatus::NotTraded, parent_volume);
    }

    /// 模拟进程重启后的登录日装载：新建只读连接 → 生产 `load_trading_day_baseline` → Ready。
    void load_day_for_restart() {
        read_db_ = std::make_unique<SQLite::Database>(db_path_, SQLite::OPEN_READONLY);
        read_db_->exec("PRAGMA busy_timeout=5000");
        session_->set_read_db_provider([this]() -> SQLite::Database* { return read_db_.get(); });
        ASSERT_TRUE(session_->load_trading_day_baseline_for_test());
        session_->enter_ready_for_test();
    }

    /// 等 persist 队列排空且末批已提交（确定性同步点，不用 sleep）。
    void flush_persist() {
        const uint64_t token = writers_.trade().enqueue_flush_signal();
        ASSERT_TRUE(writers_.trade().wait_flush(token, std::chrono::seconds(5)));
    }

    int64_t scalar_int(const std::string& sql) {
        SQLite::Database db(db_path_, SQLite::OPEN_READONLY);
        db.exec("PRAGMA busy_timeout=5000");
        SQLite::Statement q(db, sql);
        return q.executeStep() ? q.getColumn(0).getInt64() : 0;
    }

    /// 一条 3-leg AUTO 父单的落库事实（全部已回报、未终态）。
    static std::vector<TestLeg> three_active_legs() {
        return {TestLeg{.order_ref = "000000000201",
                        .order_sys_id = "    900201",
                        .status = dztrader::OrderStatus::NotTraded,
                        .effect = dztrader::PositionEffect::CloseYesterday,
                        .volume = 2},
                TestLeg{.order_ref = "000000000202",
                        .order_sys_id = "    900202",
                        .status = dztrader::OrderStatus::NotTraded,
                        .effect = dztrader::PositionEffect::CloseToday,
                        .volume = 1},
                TestLeg{.order_ref = "000000000203",
                        .order_sys_id = "    900203",
                        .status = dztrader::OrderStatus::NotTraded,
                        .effect = dztrader::PositionEffect::Open,
                        .volume = 2}};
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

    /// 带**成交进度 / 柜台状态 / 限价**的委托回报变体（#810 用例专用；其余字段同上）。
    ///
    /// 为什么必须在测试类内加它：`make_rtn_order` 固定 `VolumeTraded=0` +
    /// `NoTradeQueueing`，两会话的落库基准因此**完全相等**；而重放去重的判据是
    /// `same_order_fields` = `{update_time, volume_traded, volume_canceled, status}` ——
    /// 基准相等时「跨会话认错 order_id」在去重面看不出来（错配到另一条同值基准上仍然
    /// kSkip）。让两条基准在这组字段上不等，错配才会表现为「字段不等 → kForward」，
    /// 用例才具备证伪能力。
    static OnRtnOrderField make_rtn_order_with_progress(const char* order_ref,
                                                        const char* order_sys_id,
                                                        int32_t front_id,
                                                        int32_t session_id,
                                                        double limit_price,
                                                        int32_t volume_traded,
                                                        char ctp_order_status) {
        OnRtnOrderField f = make_rtn_order(order_ref, order_sys_id, front_id, session_id);
        f.order.LimitPrice = limit_price;
        f.order.VolumeTraded = volume_traded;
        f.order.OrderStatus = ctp_order_status;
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

    ASSERT_EQ(CancelOutcome::AllSent, session_->cancel_order(7));
    ASSERT_EQ(sent().size(), 1u)
        << "a ready cancel with a usable locator must reach ReqOrderAction";
    const auto& f = sent().front().field;

    // 公共必填（CTP 原文）：BrokerID / InvestorID / UserID / InstrumentID / ExchangeID /
    // ActionFlag / OrderActionRef。其中 UserID / InstrumentID / ExchangeID / OrderActionRef
    // 正是 #553 之前缺失的四个字段。BrokerID 由 open() 从配置填入（本目标常规用例不调 open()，
    // 故此处不断言；该字段的填充由纯函数测试 ToInputOrderActionFieldTest 以配置值断言）。
    EXPECT_STREQ(f.InvestorID, "acc1");
    EXPECT_STREQ(f.UserID, "acc1");
    EXPECT_STREQ(f.InstrumentID, "IF2506");
    EXPECT_STREQ(f.ExchangeID, "CFFEX");
    EXPECT_EQ(f.ActionFlag, THOST_FTDC_AF_Delete);
    EXPECT_EQ(f.OrderActionRef, 1);
    EXPECT_EQ(sent().front().request_id, f.RequestID)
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

    ASSERT_EQ(CancelOutcome::AllSent, session_->cancel_order(8));
    ASSERT_EQ(sent().size(), 1u);
    const auto& f = sent().front().field;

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

    ASSERT_EQ(CancelOutcome::AllSent, session_->cancel_order(9));
    ASSERT_EQ(sent().size(), 1u);
    const auto& f = sent().front().field;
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

    ASSERT_EQ(CancelOutcome::AllSent, session_->cancel_order(12));
    ASSERT_EQ(sent().size(), 1u);
    const auto& f = sent().front().field;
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

    ASSERT_EQ(CancelOutcome::AllSent, session_->cancel_order(51))
        << "an order created before the reconnect must stay cancellable";
    ASSERT_EQ(sent().size(), 1u);
    const auto& f = sent().front().field;
    EXPECT_STREQ(f.OrderSysID, "    900051");
    EXPECT_STREQ(f.OrderRef, "") << "the stale session triple must not be sent as method B";
    EXPECT_EQ(f.FrontID, 0);
    EXPECT_EQ(f.SessionID, 0);
}

TEST_F(TdCancelOrderTest, CancelFailsLocallyWhenNoLocatorUsable) {
    // 回报未到（无 OrderSysID）且会话三元组不齐：本地失败，**不发半填请求**。
    // 「不静默」的落点是 cancel_order 的 ERROR 日志（含各定位字段现场）；可观察的失败面 =
    // 假 CTP 测试后端没有记录到撤单请求（半填请求只会被柜台拒绝，还白占流控配额）+ 返回值
    // 不是 AllSent。
    // 语义：这条 leg 是**未终态、本应可撤**，只是定位字段不可用 → PartiallySent（一条都没发出）。
    session_->seed_cancel_context_for_test(
        /*order_id=*/10, CancelContext{.order_ref = "000000000003",
                                       .order_sys_id = {},
                                       .exchange_id = "CFFEX",
                                       .instrument_id = "IF2506",
                                       .front_id = 0,
                                       .session_id = 0});
    session_->enter_ready_for_test();

    EXPECT_EQ(CancelOutcome::PartiallySent, session_->cancel_order(10));
    EXPECT_TRUE(sent().empty()) << "an incomplete cancel request must never reach the counter";
}

TEST_F(TdCancelOrderTest, CancelFailsLocallyAndDoesNotSendWhenOrderUnknown) {
    session_->enter_ready_for_test();
    EXPECT_EQ(CancelOutcome::NothingToCancel, session_->cancel_order(404));
    EXPECT_TRUE(sent().empty());
}

TEST_F(TdCancelOrderTest, CancelRejectedWhenNotReadyDoesNotSend) {
    // 未就绪守卫仍在：会话停在 Idle 时撤单不发送（状态帧语义：未就绪不接受业务请求）
    session_->seed_cancel_context_for_test(
        /*order_id=*/11, CancelContext{.order_ref = "000000000001",
                                       .order_sys_id = "    900011",
                                       .exchange_id = "CFFEX",
                                       .instrument_id = "IF2506"});
    EXPECT_EQ(CancelOutcome::NothingToCancel, session_->cancel_order(11));
    EXPECT_TRUE(sent().empty());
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

    ASSERT_EQ(CancelOutcome::AllSent, session_->cancel_order(21));
    ASSERT_EQ(CancelOutcome::AllSent, session_->cancel_order(22));
    ASSERT_EQ(sent().size(), 2u);
    EXPECT_EQ(sent()[0].field.OrderActionRef, 1);
    EXPECT_EQ(sent()[1].field.OrderActionRef, 2);
    EXPECT_NE(sent()[0].request_id, sent()[1].request_id)
        << "each cancel is a separate request (nRequestID must not repeat)";
}

TEST_F(TdCancelOrderTest, ApiMissingReportsPartiallySentNotNothingToCancel) {
    // 执行环境缺失（生产 Ready 态必有 api_，走到这里说明环境异常）：有可撤 leg 却一条都发不
    // 出去 → PartiallySent。归进 NothingToCancel 会把「该撤没撤成」记成「本来就没得撤」，
    // TdApi 的日志级别会从 WARN 降成 INFO，故障信号丢失（#583 审查收敛）。
    //
    // #906: 本用例构造**不注入假 API** 的裸会话（空工厂、不调 open()，构造后 api_ 为空），
    // 而不是夹具里经工厂注入了假 CTP 库的会话。测试目标仍链着假 CTP 库（定义了静态
    // CreateFtdcTraderApi），但空工厂下构造函数不得创建 API，撤单因此走「执行环境缺失」出口。
    AccountSession bare("acc1", *order_id_meta_, *writer_, writers_.writers(), queue_,
                        timer_queue_);
    bare.seed_cancel_context_for_test(
        /*order_id=*/32, CancelContext{.order_ref = "000000000032",
                                       .order_sys_id = "    900032",
                                       .exchange_id = "CFFEX",
                                       .instrument_id = "IF2506"});
    bare.enter_ready_for_test();

    EXPECT_EQ(CancelOutcome::PartiallySent, bare.cancel_order(32));
    EXPECT_TRUE(backend().cancel_requests.empty())
        << "no cancel request may be recorded when the session has no API instance";
}

TEST_F(TdCancelOrderTest, SendFailureIsReportedToCaller) {
    // 发送返回非 0（-1 网络 / -2 未登录 / -3 流控）：请求已尝试但没发出去。
    // 语义：有可撤 leg 但不是全部发出（这里是零笔发出）→ PartiallySent，调用方可据此告警。
    backend().cancel_return_code = -3;
    session_->seed_cancel_context_for_test(
        /*order_id=*/31, CancelContext{.order_ref = "000000000031",
                                       .order_sys_id = "    900031",
                                       .exchange_id = "CFFEX",
                                       .instrument_id = "IF2506"});
    session_->enter_ready_for_test();

    EXPECT_EQ(CancelOutcome::PartiallySent, session_->cancel_order(31));
    EXPECT_EQ(sent().size(), 1u) << "the request was attempted; only the send result failed";
}

// ============================================================================
// ADR 0085 决策 2: AccountSession 的 TraderApiFactory 装配缝
// ============================================================================

TEST_F(TdCancelOrderTest, ConstructorFactoryReturningNullThrowsWithoutFallback) {
    // 非空工厂在构造期返回 nullptr：按创建失败抛 std::runtime_error，**不得回退**到静态
    // CreateFtdcTraderApi。测试目标链的是假 CTP 库（静态 CreateFtdcTraderApi 会返回非空），
    // 若实现错误回退，构造不会抛 → 本用例直接红。
    EXPECT_THROW(AccountSession("acc1", *order_id_meta_, *writer_, writers_.writers(), queue_,
                                timer_queue_, /*account_state_cb=*/nullptr,
                                /*seq_allocator=*/nullptr, /*notify=*/nullptr,
                                []() -> CThostFtdcTraderApi* { return nullptr; }),
                 std::runtime_error);
}

TEST_F(TdCancelOrderTest, OpenUsesFactoryAfterReleaseAndThrowsWithoutFallback) {
    // 第一次工厂调用在构造期创建假 API；disconnect(false) → Release() 删除它并把 api_ 置空；
    // 随后 open() 必须再次调用工厂（而不是走真实/静态 CreateFtdcTraderApi）。第二次调用返回
    // nullptr → 抛创建失败，且不得回退静态工厂。
    test::FakeCtpBackend backend;
    int factory_calls = 0;
    AccountSession session(
        "acc1", *order_id_meta_, *writer_, writers_.writers(), queue_, timer_queue_,
        /*account_state_cb=*/nullptr, /*seq_allocator=*/nullptr, /*notify=*/nullptr,
        [&backend, &factory_calls]() -> CThostFtdcTraderApi* {
            ++factory_calls;
            if (factory_calls == 1) {
                return new test::FakeTraderApi(backend);
            }
            return nullptr;
        });
    EXPECT_EQ(factory_calls, 1) << "constructor must invoke the injected factory once";
    session.disconnect(/*notify_user=*/false);
    EXPECT_TRUE(backend.released) << "disconnect must release the constructor-created fake API";
    EXPECT_FALSE(backend.init_called) << "constructor must not Init the API before open()";
    EXPECT_EQ(factory_calls, 1);

    EXPECT_THROW(session.open("flow", {"tcp://127.0.0.1:1"}, "9999", "pw"), std::runtime_error);
    EXPECT_EQ(factory_calls, 2) << "open must invoke the factory again (no static fallback)";
    EXPECT_FALSE(backend.init_called) << "a nullptr factory result must not fall back to Init";
    EXPECT_TRUE(backend.registered_fronts.empty());

    // 正向对照：工厂再次返回非空假 API 时，open() 会在新 API 上完成注册与 Init。两个独立
    // backend 让「构造期创建/释放」与「open 后注册/初始化」的记录互不混淆。
    test::FakeCtpBackend constructor_backend;
    test::FakeCtpBackend open_backend;
    int open_factory_calls = 0;
    AccountSession reopened(
        "acc1", *order_id_meta_, *writer_, writers_.writers(), queue_, timer_queue_,
        /*account_state_cb=*/nullptr, /*seq_allocator=*/nullptr, /*notify=*/nullptr,
        [&constructor_backend, &open_backend, &open_factory_calls]() -> CThostFtdcTraderApi* {
            ++open_factory_calls;
            if (open_factory_calls == 1) {
                return new test::FakeTraderApi(constructor_backend);
            }
            return new test::FakeTraderApi(open_backend);
        });
    ASSERT_EQ(open_factory_calls, 1);
    reopened.disconnect(/*notify_user=*/false);
    ASSERT_TRUE(constructor_backend.released);
    ASSERT_FALSE(open_backend.released);
    ASSERT_FALSE(open_backend.init_called);

    ASSERT_NO_THROW(reopened.open("flow", {"tcp://127.0.0.1:1"}, "9999", "pw"));
    EXPECT_EQ(open_factory_calls, 2);
    EXPECT_FALSE(open_backend.released);
    EXPECT_TRUE(open_backend.init_called);
    EXPECT_FALSE(open_backend.registered_fronts.empty());
    EXPECT_NE(open_backend.registered_spi, nullptr);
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

    ASSERT_EQ(CancelOutcome::AllSent, session_->cancel_order(101))
        << "an order created before td restart must be cancellable";
    ASSERT_EQ(sent().size(), 1u);
    const auto& f = sent().front().field;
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
    // 该 leg 仍是未终态（可撤而没撤成）→ PartiallySent，而非「无可撤」。
    insert_day_order(/*order_id=*/102, "000000000102", /*order_sys_id=*/"");
    SQLite::Database ro(db_path_, SQLite::OPEN_READONLY);
    ro.exec("PRAGMA busy_timeout=5000");
    session_->set_read_db_provider([&ro]() -> SQLite::Database* { return &ro; });
    ASSERT_TRUE(session_->load_trading_day_baseline_for_test());
    session_->enter_ready_for_test();

    EXPECT_EQ(CancelOutcome::PartiallySent, session_->cancel_order(102))
        << "no OrderSysID and no session triple means the counter cannot locate the order";
    EXPECT_TRUE(sent().empty());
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

    ASSERT_EQ(CancelOutcome::AllSent, session_->cancel_order(41));
    ASSERT_EQ(sent().size(), 1u);
    EXPECT_STREQ(sent().front().field.OrderSysID, "    900041")
        << "a stale DB row must not overwrite the locator learned from the live report";
}

// ============================================================================
// #788: 外部单与本地单走同一条撤单定位登记路径
//
// 撤单能力只由「有没有定位信息」决定，**与来源无关**。外部单的首条委托回报同样登记
// `CancelContext`，登录日装载也按定位字段重建它 —— 因此外部单可撤、进批量撤单范围。
// ============================================================================

TEST_F(TdCancelOrderTest, ExternalLiveReportRegistersCancelContextThenCancelUsesMethodA) {
    // 外部单（映射未命中）的**首条**委托回报也登记撤单定位（#788）：
    // 回报里的 OrderSysID / ExchangeID / InstrumentID 写进该父单 leg 的 CancelContext，
    // 随后单笔撤单即可走与会话无关的方式 A。
    load_day_for_restart();  // 空库基准：本会话没发过单，这条回报必然是外部单
    // 生产由 td 进程启动时按 DB MAX(order_id)+1 播种共享计数器（td_api.cpp）；本夹具没有
    // 那段启动链，空库等价于从 1 开始。
    order_id_meta_->ensure_at_least(/*value=*/1);

    session_->on_rtn_order(make_rtn_order("000000000901", "    900901", 9, 99));
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    const int64_t order_id = scalar_int("SELECT order_id FROM orders");
    ASSERT_GT(order_id, 0) << "the external report must be persisted as a parent row";

    ASSERT_EQ(CancelOutcome::AllSent, session_->cancel_order(order_id))
        << "an external order with a counter locator must be cancellable";
    ASSERT_EQ(sent().size(), 1u);
    const auto& f = sent().front().field;
    // 方式 A：OrderSysID 按回报原样，会话级字段不得混进请求（旧会话值对新会话无意义）。
    EXPECT_STREQ(f.OrderSysID, "    900901");
    EXPECT_STREQ(f.ExchangeID, "CFFEX");
    EXPECT_STREQ(f.InstrumentID, "IF2506");
    EXPECT_STREQ(f.OrderRef, "");
    EXPECT_EQ(f.FrontID, 0);
    EXPECT_EQ(f.SessionID, 0);
}

TEST_F(TdCancelOrderTest, ExternalRestartDayLoadRebuildsLocatorAndCancelStillWorks) {
    // 外部单的当日委托行带定位字段（策略列 `/external`）：重启后登录日装载同样重建映射与
    // 撤单上下文（#788），重启前的挂单仍可撤 —— 与本地单同一路径。
    insert_day_order(/*order_id=*/301, "000000000301", "    900301",
                     /*extra_ext=*/nlohmann::json::object(),
                     /*status=*/dztrader::OrderStatus::NotTraded,
                     /*volume=*/1, /*strategy_id=*/dztrader::platform::STRATEGY_ID_EXTERNAL);
    load_day_for_restart();

    ASSERT_EQ(CancelOutcome::AllSent, session_->cancel_order(301))
        << "a restarted external order with a persisted locator must be cancellable";
    ASSERT_EQ(sent().size(), 1u);
    const auto& f = sent().front().field;
    EXPECT_STREQ(f.OrderSysID, "    900301");
    EXPECT_STREQ(f.ExchangeID, "CFFEX");
    EXPECT_STREQ(f.InstrumentID, "IF2506");
    EXPECT_STREQ(f.OrderRef, "");
    EXPECT_EQ(f.FrontID, 0);
    EXPECT_EQ(f.SessionID, 0);
}

// ============================================================================
// #583: 多 leg 撤单 —— 一次撤单 = 对该父单全部未终态 leg 各发一次请求
// ============================================================================

TEST_F(TdCancelOrderTest, CancelSendsOneRequestPerLegInMethodB) {
    // 未重启、回报未到：3 条 leg 都只有方式 B 的定位字段（order_ref + 本会话三元组）。
    // 撤父单必须对 3 条 leg 各构造一次请求，且每条的 OrderRef 各不相同（AC 字面口径）。
    session_->seed_cancel_context_for_test(
        /*order_id=*/60, CancelContext{.order_ref = "000000000060",
                                       .exchange_id = "CFFEX",
                                       .instrument_id = "IF2506",
                                       .front_id = 5,
                                       .session_id = 1234});
    session_->seed_cancel_context_for_test(
        /*order_id=*/60, CancelContext{.order_ref = "000000000061",
                                       .exchange_id = "CFFEX",
                                       .instrument_id = "IF2506",
                                       .front_id = 5,
                                       .session_id = 1234});
    session_->seed_cancel_context_for_test(
        /*order_id=*/60, CancelContext{.order_ref = "000000000062",
                                       .exchange_id = "CFFEX",
                                       .instrument_id = "IF2506",
                                       .front_id = 5,
                                       .session_id = 1234});
    session_->enter_ready_for_test();

    EXPECT_EQ(CancelOutcome::AllSent, session_->cancel_order(60));
    ASSERT_EQ(sent().size(), 3u) << "one ReqOrderAction per leg, not only the last registered one";
    std::set<std::string> refs;
    for (const test::FakeCancelRequest& sent : sent()) {
        EXPECT_STRNE(sent.field.OrderRef, "") << "method B must carry the leg's OrderRef";
        EXPECT_EQ(sent.field.FrontID, 5);
        EXPECT_EQ(sent.field.SessionID, 1234);
        refs.emplace(sent.field.OrderRef);
    }
    EXPECT_EQ(refs.size(), 3u) << "every leg has its own OrderRef";
    EXPECT_EQ(sent()[0].field.OrderActionRef, 1);
    EXPECT_EQ(sent()[1].field.OrderActionRef, 2);
    EXPECT_EQ(sent()[2].field.OrderActionRef, 3);
    EXPECT_NE(sent()[0].request_id, sent()[1].request_id);
    EXPECT_NE(sent()[1].request_id, sent()[2].request_id);
}

TEST_F(TdCancelOrderTest, RestartCancelSendsOneRequestPerLeg) {
    // **核心 AC**：3 leg 的父单 → 进程重启（登录日装载按 ext.legs 数组重建）→ 撤单 →
    // 三条 ReqOrderAction 各定位一条 leg。这条用例在旧数据模型（ext 只有单值 order_ref）下
    // 不可能通过：重建只建 1 条上下文，另外 2 个 leg 撤不掉。
    //
    // AC 原文是「每次 `OrderRef` 各不相同」。重启后只剩方式 A 可用，而方式 A 的请求按契约
    // **不带 `OrderRef`**（会话级字段不得混进方式 A，见 td-order「撤单定位语义」）——因此
    // 线上报文层的「各不相同」表现为三条 `OrderSysID` 互异；leg 身份的另一半（每条 leg
    // 自己的 `OrderRef` 各占一条、互不覆盖）在定位上下文层断言。两层合起来即 AC 本意；
    // 方式 B 的线上 `OrderRef` 互异用例见 `CancelSendsOneRequestPerLegInMethodB`。
    insert_multi_leg_day_order(/*order_id=*/201, three_active_legs());
    load_day_for_restart();

    const std::vector<std::string> leg_refs = session_->cancel_leg_refs_for_test(201);
    ASSERT_EQ(leg_refs.size(), 3u) << "one CancelContext per leg after restart";
    EXPECT_EQ(leg_refs, (std::vector<std::string>{"000000000201", "000000000202", "000000000203"}));

    EXPECT_EQ(CancelOutcome::AllSent, session_->cancel_order(201));
    ASSERT_EQ(sent().size(), 3u) << "a parent with 3 live legs must produce 3 cancel requests";
    std::set<std::string> sys_ids;
    for (const test::FakeCancelRequest& sent : sent()) {
        EXPECT_STREQ(sent.field.OrderRef, "") << "method A must win (no stale session triple)";
        EXPECT_EQ(sent.field.FrontID, 0);
        EXPECT_EQ(sent.field.SessionID, 0);
        sys_ids.emplace(sent.field.OrderSysID);
    }
    EXPECT_EQ(sys_ids.size(), 3u) << "each request targets a different leg";
    EXPECT_EQ(sys_ids, (std::set<std::string>{"    900201", "    900202", "    900203"}));
}

TEST_F(TdCancelOrderTest, RestartCancelSkipsTerminalLegs) {
    // 已终态 leg 跳过（正常路径，不是错误），也不占柜台撤单流控：
    // leg1 全成、leg2 已撤、leg3 仍在飞 → 只对 leg3 发一次。
    auto legs = three_active_legs();
    legs[0].status = dztrader::OrderStatus::AllTraded;
    legs[0].volume_traded = 2;
    legs[1].status = dztrader::OrderStatus::Cancelled;
    legs[1].volume_canceled = 1;
    insert_multi_leg_day_order(/*order_id=*/202, legs);
    load_day_for_restart();

    EXPECT_EQ(CancelOutcome::AllSent, session_->cancel_order(202));
    ASSERT_EQ(sent().size(), 1u) << "terminal legs must be skipped before sending";
    EXPECT_STREQ(sent().front().field.OrderSysID, "    900203");
}

TEST_F(TdCancelOrderTest, RestartCancelReturnsNothingToCancelWhenAllLegsTerminal) {
    auto legs = three_active_legs();
    for (TestLeg& leg : legs) {
        leg.status = dztrader::OrderStatus::AllTraded;
        leg.volume_traded = leg.volume;
    }
    insert_multi_leg_day_order(/*order_id=*/203, legs);
    load_day_for_restart();

    EXPECT_EQ(CancelOutcome::NothingToCancel, session_->cancel_order(203));
    EXPECT_TRUE(sent().empty()) << "a fully filled parent has nothing to cancel";
}

TEST_F(TdCancelOrderTest, RestartCancelPartiallySentWhenOneLegHasNoLocator) {
    // 第 3 条 leg 回报未到就重启：没有 OrderSysID，front/session 又没持久化 →
    // 该 leg 本地构造失败。其余两条照常撤，返回值必须区分「部分发出」而非 bool false。
    auto legs = three_active_legs();
    legs[2].order_sys_id.clear();
    legs[2].status = dztrader::OrderStatus::Submitting;
    insert_multi_leg_day_order(/*order_id=*/204, legs);
    load_day_for_restart();

    EXPECT_EQ(CancelOutcome::PartiallySent, session_->cancel_order(204));
    ASSERT_EQ(sent().size(), 2u) << "the two locatable legs are still cancelled";
    EXPECT_STREQ(sent()[0].field.OrderSysID, "    900201");
    EXPECT_STREQ(sent()[1].field.OrderSysID, "    900202");
}

// ============================================================================
// 批量撤单（合规文档 5.5.2 条 / #586 / 契约 td-order「批量撤单」）
//
// 与单笔撤单的分工：单笔撤单的 AC 是「一笔委托撤掉它自己的全部未终态 leg」；批量撤单的 AC
// 是**按条件选出一批父单**（账户 + 可选合约），逐个撤，并回报父单粒度的计数
// （`matched == accepted + skipped + failed`）。因此这里钉的是「范围与计数」，
// 逐 leg 的发送细节已由上面的单笔用例覆盖（两者共用同一份 `cancel_parent_legs` 实现）。
//
// 全部用例经 `load_day_for_restart()` 建立活委托基准：批量撤单的范围来自重放过滤器的 leg
// 槽状态，而那是「哪些 leg 已终态」的唯一真相源。落库 + 登录日装载是生产上唯一能造出这个
// 基准的路径（本目标不走 place_order，用登录日装载建立基准）。
// ============================================================================

TEST_F(TdCancelOrderTest, BatchCancelCoversPartiallyTradedAndSkipsTerminalParents) {
    // 票面两条 AC 一次钉住：
    // - 批量撤单**覆盖部分成交**（`PartTraded` 的 leg 有未成交余量，可撤）；
    // - 已终态的 leg / 父单跳过，返回 `{accepted, skipped}`。
    //
    // 构造（合规 §S10 的操作形态：2 笔部分成交 + 2 笔已报未成交）：
    // - 父单 600：leg1 部分成交（可撤，要发请求）、leg2 已撤（终态，跳过）→ accepted
    // - 父单 601：唯一 leg 全成（终态）→ skipped
    insert_multi_leg_day_order(600, {
                                        TestLeg{.order_ref = "000000000601",
                                                .order_sys_id = "    900601",
                                                .status = dztrader::OrderStatus::PartTraded,
                                                .effect = dztrader::PositionEffect::CloseYesterday,
                                                .volume = 3,
                                                .volume_traded = 1},
                                        TestLeg{.order_ref = "000000000602",
                                                .order_sys_id = "    900602",
                                                .status = dztrader::OrderStatus::Cancelled,
                                                .effect = dztrader::PositionEffect::CloseToday,
                                                .volume = 2,
                                                .volume_canceled = 1},
                                    });
    insert_multi_leg_day_order(601, {
                                        TestLeg{.order_ref = "000000000611",
                                                .order_sys_id = "    900611",
                                                .status = dztrader::OrderStatus::AllTraded,
                                                .effect = dztrader::PositionEffect::Open,
                                                .volume = 1,
                                                .volume_traded = 1},
                                    });
    load_day_for_restart();
    sent().clear();

    const auto counts = session_->cancel_orders_batch(/*instrument_id=*/"");

    EXPECT_TRUE(counts.executed) << "a ready session with a live baseline must execute";
    EXPECT_EQ(counts.matched, 2) << "both parents matched the account-wide scope";
    EXPECT_EQ(counts.accepted, 1)
        << "the partially traded parent has cancellable volume → accepted";
    EXPECT_EQ(counts.skipped, 1) << "the fully terminal parent is a normal skip, not a failure";
    EXPECT_EQ(counts.failed, 0);
    EXPECT_EQ(counts.matched, counts.accepted + counts.skipped + counts.failed)
        << "the three counts must be self-consistent (contract td-order)";

    // 只对**未终态** leg 发请求：已终态 leg 不占柜台撤单流控（这也是「跳过」的实现含义）。
    ASSERT_EQ(sent().size(), 1u) << "terminal legs must be skipped before sending";
    EXPECT_STREQ(sent().front().field.OrderSysID, "    900601")
        << "the send must target the partially traded leg, not the cancelled one";
}

TEST_F(TdCancelOrderTest, BatchCancelSendsEveryActiveLegOfMultiLegParent) {
    // AC：多 leg 父单批量撤单时撤掉全部未终态 leg（与 #583 的 leg 粒度定位协同）。
    // 3 leg 中 1 条终态 → 只发 2 条，且两条定位各不同（否则又退回「只撤 1 个 leg」）。
    auto legs = three_active_legs();
    legs[0].status = dztrader::OrderStatus::AllTraded;
    legs[0].volume_traded = 2;
    insert_multi_leg_day_order(/*order_id=*/203, legs);
    load_day_for_restart();
    sent().clear();

    const auto counts = session_->cancel_orders_batch("");

    EXPECT_TRUE(counts.executed);
    EXPECT_EQ(counts.matched, 1) << "one multi-leg parent";
    EXPECT_EQ(counts.accepted, 1) << "the parent is accepted as a whole (parent-level counting)";
    EXPECT_EQ(counts.skipped, 0);
    ASSERT_EQ(sent().size(), 2u) << "every non-terminal leg of the parent must be cancelled";
    std::set<std::string> sys_ids;
    for (const test::FakeCancelRequest& sent : sent()) {
        sys_ids.emplace(sent.field.OrderSysID);
    }
    EXPECT_EQ(sys_ids.size(), 2u) << "each leg has its own locator";
    EXPECT_EQ(counts.leg_failed, 0);
}

TEST_F(TdCancelOrderTest, BatchCancelFiltersByInstrument) {
    // AC：按账户与**按合约**两种范围都可用。批量撤单的范围 = 账户 + 可选合约过滤。
    insert_multi_leg_day_order(210, {TestLeg{.order_ref = "000000000210",
                                             .order_sys_id = "    900210",
                                             .status = dztrader::OrderStatus::NotTraded,
                                             .effect = dztrader::PositionEffect::Open,
                                             .volume = 1}});
    load_day_for_restart();
    sent().clear();

    // 合约不符 → 空范围，且**不发送任何请求**（不是「发了被拒」）。
    const auto none = session_->cancel_orders_batch("rb2601");
    EXPECT_TRUE(none.executed) << "a filter that matches nothing is still an executed request";
    EXPECT_EQ(none.matched, 0) << "executed + matched 0 means 'really nothing to cancel'";
    EXPECT_TRUE(sent().empty());

    // 合约相符 → 命中并撤掉。
    const auto hit = session_->cancel_orders_batch("IF2506");
    EXPECT_TRUE(hit.executed);
    EXPECT_EQ(hit.matched, 1);
    EXPECT_EQ(hit.accepted, 1);
    EXPECT_EQ(sent().size(), 1u);
}

TEST_F(TdCancelOrderTest, BatchCancelCoversExternalOrdersWithLocator) {
    // #788: 批量撤单不再按来源排除外部单 —— 范围与能力只看定位信息（与单笔撤单同一判据）。
    insert_day_order(/*order_id=*/401, "000000000401", "    900401",
                     /*extra_ext=*/nlohmann::json::object(),
                     /*status=*/dztrader::OrderStatus::NotTraded,
                     /*volume=*/1, /*strategy_id=*/dztrader::platform::STRATEGY_ID_EXTERNAL);
    load_day_for_restart();
    sent().clear();

    const auto counts = session_->cancel_orders_batch("");

    EXPECT_TRUE(counts.executed);
    EXPECT_EQ(counts.matched, 1) << "an external parent must be inside the batch scope";
    EXPECT_EQ(counts.accepted, 1) << "its persisted locator makes it cancellable";
    EXPECT_EQ(counts.skipped, 0);
    EXPECT_EQ(counts.failed, 0);
    EXPECT_EQ(counts.leg_failed, 0);
    ASSERT_EQ(sent().size(), 1u) << "the batch must send one method-A request for that leg";
    EXPECT_STREQ(sent().front().field.OrderSysID, "    900401");
}

TEST_F(TdCancelOrderTest, BatchCancelCountsExternalOrderWithoutLocatorAsFailed) {
    // #788: 外部单**没有**定位信息时仍进范围（不按来源排除），但一条都发不出去 ——
    // 必须计 `failed` 而不是 `skipped`：「不是本平台下的单」不等于「已结束，无需撤」，
    // 用户看到的应是需要排查的失败，而不是被静默吞掉。
    insert_day_order(/*order_id=*/402, /*order_ref=*/"", /*order_sys_id=*/"",
                     nlohmann::json::object(), /*status=*/dztrader::OrderStatus::NotTraded,
                     /*volume=*/1,
                     /*strategy_id=*/dztrader::platform::STRATEGY_ID_EXTERNAL);
    load_day_for_restart();
    sent().clear();

    const auto counts = session_->cancel_orders_batch("");

    EXPECT_TRUE(counts.executed);
    EXPECT_EQ(counts.matched, 1) << "the external parent is still a batch-scope candidate";
    EXPECT_EQ(counts.accepted, 0);
    EXPECT_EQ(counts.skipped, 0) << "missing locator is a failure, not 'already finished'";
    EXPECT_EQ(counts.failed, 1);
    EXPECT_EQ(counts.leg_failed, 0);
    EXPECT_TRUE(sent().empty()) << "no half-filled cancel request may be sent";
}

TEST_F(TdCancelOrderTest, BatchCancelSkipsTerminalParentWithoutLocator) {
    // #788 回归：没有定位上下文**不等于**失败。本地拒单行（从未发出、无 order_ref /
    // OrderSysID）在重启后不可重建定位，但重放过滤器里有它的终态聚合行——批量撤单必须归
    // `skipped`（「确实没有可撤的东西」），而不是 `failed`（会让用户去排查一件不存在的事，
    // 也违反契约 td-order「批量撤单」的 `skipped` 判据「本地拒单从未发出」）。
    insert_day_order(/*order_id=*/403, /*order_ref=*/"", /*order_sys_id=*/"",
                     nlohmann::json::object(), /*status=*/dztrader::OrderStatus::Rejected,
                     /*volume=*/1);
    load_day_for_restart();
    sent().clear();

    const auto counts = session_->cancel_orders_batch("");

    EXPECT_TRUE(counts.executed);
    EXPECT_EQ(counts.matched, 1) << "the terminal parent is still a batch-scope candidate";
    EXPECT_EQ(counts.accepted, 0);
    EXPECT_EQ(counts.skipped, 1) << "terminal without locator is 'nothing to cancel'";
    EXPECT_EQ(counts.failed, 0);
    EXPECT_EQ(counts.leg_failed, 0);
    EXPECT_TRUE(sent().empty());
}

TEST_F(TdCancelOrderTest, BatchCancelWhenNotReadyReportsNotExecuted) {
    // **「没执行」与「匹配到 0 笔」必须是两件事**（契约 td-order「批量撤单」校验表）：
    // 未就绪时一条都没尝试，`executed == false` 让调用方回 `error_id != 0`，而不是报
    // 「0 笔成功」——后者会让用户以为确实没有可撤的单（与 rest §2.9.8 的「不用 0 冒充
    // 数据」同源）。
    ASSERT_FALSE(session_->is_ready());
    const auto counts = session_->cancel_orders_batch("");

    EXPECT_FALSE(counts.executed);
    EXPECT_EQ(counts.matched, 0);
    EXPECT_EQ(counts.accepted, 0);
    EXPECT_EQ(counts.skipped, 0);
    EXPECT_EQ(counts.failed, 0);
    EXPECT_TRUE(sent().empty()) << "a non-ready session must not send anything";
}

TEST_F(TdCancelOrderTest, BatchCancelStillWorksWhileTradingPaused) {
    // 暂停只拦报单、不拦撤单（ADR 0070 决策 7）——批量撤单是「撤单」，同样不受影响。
    // 这条 AC 在单笔撤单上已由 place_order 目标覆盖；批量入口是另一条路径，必须单独钉。
    insert_multi_leg_day_order(220, {TestLeg{.order_ref = "000000000220",
                                             .order_sys_id = "    900220",
                                             .status = dztrader::OrderStatus::NotTraded,
                                             .effect = dztrader::PositionEffect::Open,
                                             .volume = 1}});
    load_day_for_restart();
    sent().clear();
    session_->set_trading_paused(true);
    ASSERT_TRUE(session_->trading_paused());

    const auto counts = session_->cancel_orders_batch("");

    EXPECT_TRUE(counts.executed);
    EXPECT_EQ(counts.accepted, 1) << "pause must not block cancellation (including batch)";
    EXPECT_EQ(sent().size(), 1u);
}

TEST_F(TdCancelOrderTest, RestartReplayDoesNotAdoptLegsAsExternalOrders) {
    // **回归用例**：重启后 CTP 重放这 3 条 leg 的回报。旧数据模型下只有主 leg 进了映射，
    // 另外 2 条被当外部单 —— 生成新 order_id（orders 行数虚增）、成交挂错 id、均价永久错。
    // 观察面：重放回报必须按 leg 去重（kSkip，不推帧、不落库、不分配 seq）。
    const auto legs = three_active_legs();
    insert_multi_leg_day_order(/*order_id=*/205, legs);
    load_day_for_restart();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);

    // Reader 从创建时刻起读：必须建在喂重放回报之前。
    reader_.emplace(shm::Reader::create(channel_name_, shm_dir_, channel_name_ + ".cancel_reader"));
    for (const TestLeg& leg : legs) {
        session_->on_rtn_order(
            make_rtn_order(leg.order_ref.c_str(), leg.order_sys_id.c_str(), 1, 1234));
    }
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    // 全 kSkip = 没有任何 ORDER_REPORT 帧；若被当外部单，这里会有 3 条假 order_id 的帧。
    const auto frames = dztrader::test::read_frames(*reader_);
    int order_frames = 0;
    for (const auto& frame : frames) {
        if (shm::FrameView{frame.get()}.type() == dztrader::FRAME_ORDER_REPORT) {
            ++order_frames;
        }
    }
    EXPECT_EQ(order_frames, 0) << "replayed legs must be swallowed, never re-forwarded";
    // 无新行、无外部单假行（orders 表唯一键是 order_id；外部单会生成新 id）。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE strategy_id = '/external'"), 0);
    // 映射仍完好：撤单照常对 3 条 leg 各发一次。
    EXPECT_EQ(CancelOutcome::AllSent, session_->cancel_order(205));
    EXPECT_EQ(sent().size(), 3u);
}

TEST_F(TdCancelOrderTest, RestartReplayOfKnownExternalOrderIsDedupedAndKeepsAttribution) {
    // #788: 重启后登录日装载把**带定位字段的外部单**也重建进映射（本票唯一的行为变化）。
    // 因此它的重放回报走「本地单」分支 —— 可观察结果必须不变：
    // 重放被去重基准吞掉（不推帧 / 不落库 / 不分配 seq），库内归属仍是 `/external`。
    insert_day_order(/*order_id=*/501, "000000000501", "    900501",
                     /*extra_ext=*/{{kOrderExtUpdateTime, kReportEpoch}},
                     /*status=*/dztrader::OrderStatus::NotTraded, /*volume=*/1,
                     /*strategy_id=*/dztrader::platform::STRATEGY_ID_EXTERNAL);
    load_day_for_restart();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);

    // Reader 从创建时刻起读：必须建在喂重放回报之前。
    reader_.emplace(
        shm::Reader::create(channel_name_, shm_dir_, channel_name_ + ".external_reader"));
    session_->on_rtn_order(make_rtn_order("000000000501", "    900501", 1, 1234));
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    int order_frames = 0;
    for (const auto& frame : dztrader::test::read_frames(*reader_)) {
        if (shm::FrameView{frame.get()}.type() == dztrader::FRAME_ORDER_REPORT) {
            ++order_frames;
        }
    }
    EXPECT_EQ(order_frames, 0) << "a replayed DB-known external order must be swallowed";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1)
        << "the rebuild must not generate a second order row for a known external order";
    SQLite::Database db(db_path_, SQLite::OPEN_READONLY);
    db.exec("PRAGMA busy_timeout=5000");
    SQLite::Statement q(db, "SELECT strategy_id FROM orders WHERE order_id = 501");
    ASSERT_TRUE(q.executeStep());
    EXPECT_EQ(q.getColumn(0).getString(), dztrader::platform::STRATEGY_ID_EXTERNAL)
        << "attribution must not be rewritten by a replayed report";
}

TEST_F(TdCancelOrderTest, CrossSessionSameOrderRefReplayKeepsBothOrders) {
    // **#810 的头号用例**：重启后 CTP 把**两个会话**的委托一起重放，两笔同号但不同委托。
    //
    // 真实数据（#803 item26，openctp TTS 两套隔离栈、同一账户 21825）：
    // - 栈 B 在会话 (front=1, session=1234) 下了 order_ref 3/4/5，柜台 OrderSysID
    //   4114/4115/4116，本地 order_id 1/2/3；
    // - 栈 B 重连进入新会话 (front=1, session=5678)，号段复用又下了 order_ref 3/4，
    //   柜台 OrderSysID 4121/4124，本地 order_id 4/5；
    // - 重启后登录日装载把 9 条委托全读回来，CTP 随后重放全部回报。
    //
    // **单键映射下的后果**（本用例的证伪目标）：`order_ref=000000000003` 只留得下最后写入
    // 的那个 order_id，于是两会话里必有一条被认成**别人的** order_id ——
    //   ① 若认成的那条基准字段恰好相等 → 过滤器判 kSkip，真实回报被**吞掉**
    //      （实测「replay buffered orders=9」只落 3 行）；
    //   ② 若不等 → kForward，不推新行而是把**已有行的 order_sys_id 改错**
    //      （撤单会撤到另一笔委托上）。
    // 本用例把两条基准在去重对比集上做成**不相等**（不同价 / 不同成交进度 / 不同柜台状态），
    // 因此错配一定走 ②，表现为「本会话的 OLD order_sys_id 被改成对方的」—— 断言直接读库。
    constexpr int64_t kOrderIdA = 1;          // 会话 {1,1234} 的委托（旧会话）
    constexpr int64_t kOrderIdB = 4;          // 会话 {1,5678} 的委托（重连后）
    const char* const kRef = "000000000003";  // 两会话复用的同一个 OrderRef
    const char* const kSysIdA = "    004114";
    const char* const kSysIdB = "    004121";

    // 落库形状：同一 order_ref、不同会话坐标、不同 order_id / OrderSysID / 价格 / 成交进度。
    // 会话坐标写在 `orders.ext`（单 leg 父单不写 legs 数组，会话维度只能靠这一对恢复）。
    insert_day_order(kOrderIdA, kRef, kSysIdA,
                     /*extra_ext=*/
                     {{kOrderExtUpdateTime, kReportEpoch},
                      {kOrderLegExtFrontId, 1},
                      {kOrderLegExtSessionId, 1234}},
                     /*status=*/dztrader::OrderStatus::NotTraded, /*volume=*/1,
                     /*strategy_id=*/"strat1",
                     /*volume_traded=*/0);
    insert_day_order(kOrderIdB, kRef, kSysIdB,
                     /*extra_ext=*/
                     {{kOrderExtUpdateTime, kReportEpoch},
                      {kOrderLegExtFrontId, 1},
                      {kOrderLegExtSessionId, 5678}},
                     /*status=*/dztrader::OrderStatus::PartTraded, /*volume=*/1,
                     /*strategy_id=*/"strat1",
                     /*volume_traded=*/1);

    load_day_for_restart();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 2);

    // Reader 从创建时刻起读：必须建在喂重放回报之前（否则「0 帧」的断言是空转）。
    reader_.emplace(
        shm::Reader::create(channel_name_, shm_dir_, channel_name_ + ".cross_session_reader"));

    // ① 重放**第二会话**的委托：字段与它自己的落库基准逐项相等 → 必须 kSkip。
    //    单键映射下 ref 3 指向 order_id …，若指向 A 则这里匹配 A 的基准（状态 / 成交进度
    //    不同）→ kForward → 下面「不推帧 / 行数不变 / 不改 order_sys_id」三条断言全红。
    session_->on_rtn_order(make_rtn_order_with_progress(kRef, kSysIdB, 1, 5678, 3900.0, 1,
                                                        THOST_FTDC_OST_PartTradedQueueing));
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    // ② 重放**第一会话**的委托：同样必须命中它自己的 order_id 并 kSkip。
    //    这条是 #810 的关键补充 —— 光有「新单认得对」不够，旧单也必须认得对，否则
    //    「同号只留一条」的单键实现只要碰巧把新单赢下来就能骗过前一步。
    session_->on_rtn_order(make_rtn_order_with_progress(kRef, kSysIdA, 1, 1234, 3900.0, 0,
                                                        THOST_FTDC_OST_NoTradeQueueing));
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    // (a) 两条都在库里、没有一条被认成外部单（外部单会 generate 新 order_id 写第三行）。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 2)
        << "both replayed orders already exist, neither may be duplicated";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE strategy_id = '/external'"), 0)
        << "a replayed known order must never be re-attributed as external";

    // (b) 两条叠加应为零帧：字段与各自基准相等 → 过滤器的 kSkip 分支（吞同不推不落不分配
    //     seq）。若有一帧跑出来，说明某条回报被判成 kForward —— 要么没认对 order_id，
    //     要么它的对比集与基准不等（错配的直接证据）。
    int order_frames = 0;
    for (const auto& frame : dztrader::test::read_frames(*reader_)) {
        if (shm::FrameView{frame.get()}.type() == dztrader::FRAME_ORDER_REPORT) {
            ++order_frames;
        }
    }
    EXPECT_EQ(order_frames, 0)
        << "both replays equal their own persisted baseline: neither may be re-forwarded";

    // (c) **错配的直接观测面**：每条委托的 OrderSysID 必须还是它自己的那个。
    //     单键映射下有一笔会被写成对方的 OrderSysID（撤单按 OrderSysID 定位，错配 = 撤错单），
    //     这一条与帧数无关，是「基准恰好相等、被 kSkip 掩盖」时唯一还看得见的证据。
    {
        SQLite::Database db(db_path_, SQLite::OPEN_READONLY);
        db.exec("PRAGMA busy_timeout=5000");
        // 三个判据都在 `orders.ext`（柜台差异不进列，ADR 0041 决策 3）：OrderSysID 走既有单值键
        // `order_sys_id`，#810 新增的会话坐标走 `front_id` / `session_id`。
        SQLite::Statement q(
            db,
            "SELECT json_extract(ext, '$.order_sys_id'), json_extract(ext, '$.front_id'),"
            " json_extract(ext, '$.session_id') FROM orders WHERE order_id = ?");
        struct Expect {
            int64_t order_id;
            const char* sys_id;
            int64_t front_id;
            int64_t session_id;
        };
        for (const Expect& e :
             {Expect{kOrderIdA, kSysIdA, 1, 1234}, Expect{kOrderIdB, kSysIdB, 1, 5678}}) {
            SCOPED_TRACE(std::format("order_id={}", e.order_id));
            q.bind(1, e.order_id);
            ASSERT_TRUE(q.executeStep());
            EXPECT_EQ(q.getColumn(0).getString(), std::string(e.sys_id))
                << "a cross-session match that picks the wrong order_id rewrites this key";
            // 会话坐标：种子与回报同值，因此这两条是**一致性**检查（不区分「正确保留」与
            // 「根本没重写这一行」）。真正对错配敏感的是上面的 `order_sys_id`（column 0）——
            // 它两行不同，被对端改写立刻可见。会话坐标的**写入**敏感性由
            // `LiveReportPersistsItsSessionCoordinates` 单独钉住。
            EXPECT_EQ(q.getColumn(1).getInt64(), e.front_id);
            EXPECT_EQ(q.getColumn(2).getInt64(), e.session_id);
            q.reset();
            q.clearBindings();
        }
    }

    // (d) 映射仍完好：两笔各按方式 A 发一次撤单，且撤的是各自的 OrderSysID。
    sent().clear();
    ASSERT_EQ(CancelOutcome::AllSent, session_->cancel_order(kOrderIdA));
    ASSERT_EQ(CancelOutcome::AllSent, session_->cancel_order(kOrderIdB));
    ASSERT_EQ(sent().size(), 2u) << "one leg per parent, both dispatched";
    EXPECT_STREQ(sent()[0].field.OrderSysID, kSysIdA);
    EXPECT_STREQ(sent()[1].field.OrderSysID, kSysIdB)
        << "each order must be cancelled through its own counter id, not its peer's";

    // (e) **正向对照**：上面 (b) 的「零帧」把三种情况混成一个可观测值 —— 字段相等的 kSkip
    //     （正确去重）、`outdated` 分支的静默 return（正是本票要消灭的那种「吞」）、以及
    //     reader 根本没读到帧（通道配错 / 时序不对）。补一条**必转发**的重放：字段与基准
    //     不等 → 必须恰好推 1 帧，且帧里的 order_id 就是它自己的父单。这一条同时证明 reader
    //     通道活着（(b) 的 0 不是空转）、过滤器对真实变化确实转发、帧计数与 (b) 同源。
    session_->on_rtn_order(make_rtn_order_with_progress(kRef, kSysIdA, 1, 1234, 3900.0, 1,
                                                        THOST_FTDC_OST_PartTradedQueueing));
    session_->flush_pending_order_reports_for_test();
    flush_persist();
    int forwarded = 0;
    for (const auto& frame : dztrader::test::read_frames(*reader_)) {
        const shm::FrameView view(frame.get());
        if (view.type() != dztrader::FRAME_ORDER_REPORT) {
            continue;
        }
        ++forwarded;
        EXPECT_EQ(view.payload<dztrader::OrderReport>().order_id,
                  static_cast<dztrader::OrderId>(kOrderIdA))
            << "a genuinely-changed replay must be forwarded under its OWN order_id";
    }
    EXPECT_EQ(forwarded, 1)
        << "a real state change is forwarded exactly once - proves the zero-frame count above "
           "is not a dead channel";
}

TEST_F(TdCancelOrderTest, LiveReportPersistsItsSessionCoordinates) {
    // #810 写端敏感性：回调里一条**实时**委托回报的 (FrontID, SessionID) 必须落到
    // `orders.ext`。没有这条，上面 `CrossSessionSameOrderRefReplayKeepsBothOrders` 的会话
    // 坐标断言只能说「库里还是我种的值」，区分不出「回报回填了坐标」与「这一行根本没被写」
    // —— 而这条链路断掉的后果正是本票的原始缺陷：重启后 `OrderRefMap` 从库里重建时没有会话
    // 维度，跨会话同号立刻退回互相覆盖（`to_order_record` 曾漏拷这两行，review 期间补上）。
    session_->enter_ready_for_test();
    session_->on_rtn_order(make_rtn_order("000000000009", "    004199", 3, 4242));
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    SQLite::Database db(db_path_, SQLite::OPEN_READONLY);
    db.exec("PRAGMA busy_timeout=5000");
    SQLite::Statement q(
        db, "SELECT json_extract(ext,'$.front_id'), json_extract(ext,'$.session_id') FROM orders");
    ASSERT_TRUE(q.executeStep()) << "the report must persist an order row";
    EXPECT_EQ(q.getColumn(0).getInt64(), 3) << "the report's FrontID must reach orders.ext";
    EXPECT_EQ(q.getColumn(1).getInt64(), 4242) << "the report's SessionID must reach orders.ext";
}

TEST_F(TdCancelOrderTest, ZeroSessionReportFallsBackInsteadOfInventingAnExternalOrder) {
    // #810 第三级回退：回报把 (FrontID, SessionID) 写成 0（柜台早期回报的实际形态）。
    // 本会话查不到（该行属于**别的**会话），会话未知档也查不到（该行有真实坐标，进不了那一档）
    // —— 若不补唯一性反查，这笔会被判成外部单、白拿一个新 `order_id`（pre-#810 的单键映射
    // 反而能命中，即这是改按会话建键引入的新暴露面）。
    // 落库形状取「上一会话的真实坐标」，回报取 0/0：唯一性反查命中它，不应新增行。
    insert_day_order(/*order_id=*/701, "000000000701", "    004701",
                     /*extra_ext=*/
                     {{kOrderExtUpdateTime, kReportEpoch},
                      {kOrderLegExtFrontId, 1},
                      {kOrderLegExtSessionId, 1234}},
                     /*status=*/dztrader::OrderStatus::NotTraded, /*volume=*/1);
    load_day_for_restart();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);

    session_->on_rtn_order(make_rtn_order("000000000701", "    004701", /*front_id=*/0,
                                          /*session_id=*/0));
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1)
        << "a 0/0 report must resolve through the uniqueness fallback, not mint a new order_id";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE strategy_id = '/external'"), 0)
        << "the order was already known under a real session: it is not external";
}

}  // namespace
}  // namespace dztrader::ctp
