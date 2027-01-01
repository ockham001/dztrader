/**
 * @file td_place_order_validation_test.cpp
 * @brief 出账前枚举校验与「未知枚举不猜值」的**会话级**行为（issue #367 §三/§五）。
 *
 * 为什么需要这个目标（与 `td_ctp_mapping_test` / `td_position_lifecycle_test` 的分工）：
 * - `td_ctp_mapping_test` 只测纯函数：能证明「不支持的枚举返回失败」，但证明不了
 *   `place_order` **真的**会拒单、以及拒单后**没有**任何一张「已提交」的委托被写进 SHM
 *   或落库。那两句断言必须在真会话上做，否则就是 `docs/unit-test-standard.md` §1.1
 *   判定的失效测试（在替身上断言恒真）。
 * - `td_position_lifecycle_test` 覆盖持仓快照生命周期；本文件覆盖委托准入与未知回报，
 *   两者共用同一套「真 SQLite + 真 `PersistWriter` + 真 `AccountSession`」基建。
 *
 * 边界（诚实声明）：本目标不覆盖登录链（`open()` 需要连柜台）。
 * - 校验类用例停在 `Idle`：校验必然先于就绪检查命中——这恰好是本文件要钉的顺序（永久缺陷优先于
 *   暂态未就绪），「已知枚举穿过校验」的用例据「是否变成未就绪拒单」间接证明。
 * - 发单点用例（#576 起；#907 起迁移到假 CTP 库）经 `TestHarness` 构造工厂在构造期注入假
 *   `CThostFtdcTraderApi`，再用 `enter_ready_with_instrument()` 把会话摆到 Ready，从而在无
 *   柜台环境驱动 `place_order` 的完整准入链（规划 → 逐 leg 发送）。发单 / 撤单 / 查询请求
 *   由测试后端 `FakeCtpBackend` 记录，响应经公开 `on_*` 注入，本目标不调用生产 `open()`。
 *   这是本文件与 `td_ctp_mapping_test`（纯函数）/ `td_cancel_order_test`（撤单字段）的分工边界。
 * - 合约表用例（#578 起）同样直连真会话：`on_rsp_qry_instrument` 的装载分支把
 *   `InstrumentBrief` 写进表，`place_order` 从同一张表读；纯函数层测不到「值来自装载」。
 *
 * SHM 帧用真 `Reader` 读同一条通道：断言的是「写进去了什么」，不是「某函数被调过」。
 */

#include <gtest/gtest.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <nlohmann/json.hpp>

#include <dztrader/core/timer_queue.h>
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
#include "instrument_row_fixture.h"
#include "td/td_account_session.h"
#include "td/td_events.h"
#include "td/td_order_plan.h"
#include "td/td_position.h"
#include "persist_writers_fixture.h"
#include "td/td_persist_writer.h"
#include "td/td_trading_rules.h"
#include "td_test_harness.h"
#include "shm_frame_reader.h"
#include "test_temp_dir.h"
#include "test_util.h"

namespace dztrader::ctp {
namespace {

// ============================================================================
// 本文件共用的风控检查夹具（#584）
// ============================================================================

/// 解出 `dztrader::FRAME_TD_RISK_REJECT` 的 JSON payload（契约 td-risk-reject）。
/// **本文件唯一的解码入口**：fixture 与 `risk_rule_names` 共用——两处各写一遍解析，
/// 帧格式变化时改一处漏一处（review-checklist §2.4 的「同一事实两处定义」）。
nlohmann::json risk_reject_json(const shm::FrameView& view) {
    const auto* begin = reinterpret_cast<const char*>(view.ext_payload());
    return nlohmann::json::parse(begin, begin + view.ext_payload_size());
}

/// 构造一份带风控开关与可选阈值的规则快照（阈值走全局层）。
/// `enabled` = 账户级 `risk_control_enabled` 的拍平结果，测试用它模拟配置开关的两个位置。
std::shared_ptr<const TradingRulesSnapshot> risk_snapshot(bool enabled,
                                                          std::int32_t max_order_volume = 0,
                                                          double max_order_value = 0.0) {
    TradingRulesLayer global;
    global.max_order_volume = max_order_volume;
    global.max_order_value = max_order_value;
    return std::make_shared<const TradingRulesSnapshot>(global, TradingRulesLayerMap{},
                                                        TradingRulesLayerMap{}, enabled);
}

/// 一条「柜台未提供最大手数」（Max*OrderVolume = 0）的合约行——用于证明 0 = 不检查。
OnRspQryInstrumentField instrument_row_without_volume_limits(const std::string& instrument) {
    dztrader::ctp::test::InstrumentRowSeed seed;
    seed.instrument = instrument;
    seed.exchange_id = "CFFEX";
    seed.product_id = "IF";
    seed.price_tick = 0.2;
    seed.max_limit_order_volume = 0;
    seed.max_market_order_volume = 0;
    return dztrader::ctp::test::make_instrument_row(seed);
}

/// 从一批帧里取出全部 RISK_REJECT 的 `rule_name`（按出现顺序）。
/// 多条用例共用——每处各写一遍解析，规则名断言就会各自漂移。
std::vector<std::string> risk_rule_names(const std::vector<std::unique_ptr<std::byte[]>>& frames) {
    std::vector<std::string> names;
    for (const auto& frame : frames) {
        const shm::FrameView view(frame.get());
        if (view.type() != dztrader::FRAME_TD_RISK_REJECT) {
            continue;
        }
        names.push_back(risk_reject_json(view)["rule_name"].get<std::string>());
    }
    return names;
}

class TdPlaceOrderValidationTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::string db_path_;
    std::string market_db_path_;
    std::string channel_name_;
    std::filesystem::path shm_dir_;

    std::unique_ptr<shm::NamedSemaphore> sem_;
    /// 帧读取器：`Reader::create` 从**创建时刻**的写位置开始读，所以必须在
    /// `place_order` 之前建好（否则「没有帧被写入」恒真，断言退化成空转）。
    std::optional<shm::Reader> reader_;
    std::unique_ptr<shm::MultiWriter> writer_;
    std::unique_ptr<shm::OrderIdMeta> order_id_meta_;
    dztrader::ctp::test::TwoPersistWriters writers_;
    dztrader::core::TimerQueue timer_queue_;
    TdMpmcQueuePtr queue_;
    /// 登录日装载（生产 `load_trading_day_baseline`）用的只读库连接，生命周期覆盖整个用例。
    /// 装载后 `report_filter_` 才就位——外部单回报的帧归一必须走生产转发路径，不能只测
    /// 「没有过滤器」的兜底分支。
    std::unique_ptr<SQLite::Database> read_db_;

    /// notify_ui 收到的通知（校验 level 与 popup）。
    struct Notification {
        dztrader::NotifyLevel level = dztrader::NotifyLevel::Info;
        std::string message;
        bool popup = true;
    };
    std::vector<Notification> notifications_;

    /// 会话 + 假 CTP API / 测试后端装配（#906 / ADR 0085）。
    /// 声明在 notifications_ / read_db_ 之后：成员逆序析构时 harness_（及其会话）先释放，
    /// notify lambda 捕获的 `this` 指向的 notifications_ 仍存活。
    std::unique_ptr<test::TestHarness> harness_;
    AccountSession* session_ = nullptr;  ///< 便捷访问；生命周期由 harness_ 持有

    /// 假 CTP 测试后端：报单 / 撤单 / 合约查询 / 持仓查询的请求记录与返回码配置。
    test::FakeCtpBackend& backend() { return harness_->backend(); }
    /// 假 CTP 后端记录到的报单请求（**真正构造出的 CTP 报文**）。#576 起 place_order 的
    /// 发单点经假 CTP 库执行：规划结果是否真的发出去、字段是否正确由它断言。
    std::vector<test::FakeOrderInsertRequest>& sent_orders() {
        return backend().order_insert_requests;
    }

    static constexpr int32_t kDay = 20735;  ///< 20261009
    static constexpr const char* kTradingDayText = "20261009";

    void SetUp() override {
        ASSERT_EQ(kDay, day(2026, 10, 9)) << "kDay constant drifted from 2026-10-09";
        dir_ = dztrader::test::unique_temp_dir("dz_td_place_order_validation_test");
        std::filesystem::create_directories(dir_);
        db_path_ = (dir_ / "trade.db").string();

        channel_name_ = dztrader::shm::test::unique_channel_name("dz_td_order_validation");
        shm_dir_ = dir_ / "shm";
        std::filesystem::create_directories(shm_dir_);
        const shm::ChannelConfig cfg{.channel_name = channel_name_,
                                     .shm_dir = shm_dir_,
                                     .meta_file_size = 4 * 1024 * 1024,
                                     .page_size = 1 * 1024 * 1024,
                                     .lock_memory = false,
                                     .prefetch_memory = false};
        auto meta = std::make_shared<shm::ChannelMeta>(shm::ChannelMeta::open_or_create(cfg));
        writer_ = std::make_unique<shm::MultiWriter>(shm::MultiWriter::create(meta, "td_val_test"));
        order_id_meta_ = std::make_unique<shm::OrderIdMeta>(
            shm::OrderIdMeta::open_or_create("dz_order_id_val_test", shm_dir_));
        sem_ = std::make_unique<shm::NamedSemaphore>(channel_name_ + "_sem");
        queue_ = std::make_shared<TdMpmcQueue>(sem_.get(), 1024);

        writers_.start(dir_);

        harness_ = std::make_unique<test::TestHarness>(
            "acc1", *order_id_meta_, *writer_, writers_.writers(), queue_, timer_queue_,
            /*account_state_cb=*/nullptr, /*seq_allocator=*/nullptr,
            [this](dztrader::NotifyLevel level, const std::string& message, bool popup) {
                notifications_.push_back(Notification{level, message, popup});
            });
        ASSERT_NE(harness_->fake_api(), nullptr)
            << "TestHarness must hold the fake CTP API created by the constructor factory";
        session_ = &harness_->session();
        session_->set_trading_day(kDay);
        // Reader 从创建时刻的写位置起读, 必须在第一条帧产生之前建好.
        reader_.emplace(
            shm::Reader::create(channel_name_, shm_dir_, channel_name_ + ".val_reader"));
    }

    void TearDown() override {
        session_ = nullptr;
        harness_.reset();  // 先触发会话析构（disconnect → api_->Release()），再停 writers
        reader_.reset();
        read_db_.reset();
        writers_.stop();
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

    int64_t scalar_int(const std::string& sql) {
        SQLite::Database db(db_path_, SQLite::OPEN_READONLY);
        db.exec("PRAGMA busy_timeout=5000");
        SQLite::Statement q(db, sql);
        if (q.executeStep()) {
            return q.getColumn(0).getInt64();
        }
        return 0;
    }

    std::string scalar_text(const std::string& sql) {
        SQLite::Database db(db_path_, SQLite::OPEN_READONLY);
        db.exec("PRAGMA busy_timeout=5000");
        SQLite::Statement q(db, sql);
        if (q.executeStep()) {
            return q.getColumn(0).getString();
        }
        return {};
    }

    /// 等 persist 队列排空且末批已提交（确定性同步点，不用 sleep）。
    void flush_persist() {
        const uint64_t token = writers_.trade().enqueue_flush_signal();
        ASSERT_TRUE(writers_.trade().wait_flush(token, std::chrono::seconds(5)));
    }

    /// 驱动生产登录日装载：建立 `report_filter_` 基准（本夹具的空库 = 空基准）。
    /// 外部单帧归一用例必须走生产转发路径（`accept_leg_report` / `accept_trade`），
    /// 只测「没有过滤器」的兜底分支证明不了推帧与落库取同一个值。
    void load_day_baseline() {
        read_db_ = std::make_unique<SQLite::Database>(db_path_, SQLite::OPEN_READONLY);
        read_db_->exec("PRAGMA busy_timeout=5000");
        session_->set_read_db_provider([this]() -> SQLite::Database* { return read_db_.get(); });
        ASSERT_TRUE(session_->load_trading_day_baseline_for_test());
    }

    /// 读出自 reader_ 创建以来的全部帧（Reader 只前进不回头；共享实现见 shm_frame_reader.h）。
    std::vector<std::unique_ptr<std::byte[]>> read_frames() {
        return dztrader::test::read_frames(*reader_);
    }

    /// 一条委托请求（缺省 = 一条完全合法的限价开仓多单）。
    static dztrader::OrderReq make_req(
        dztrader::PriceType price_type = dztrader::PriceType::Limit,
        dztrader::Direction direction = dztrader::Direction::Long,
        dztrader::PositionEffect effect = dztrader::PositionEffect::Open,
        dztrader::OrderId order_id = 42) {
        dztrader::OrderReq r{};
        r.order_id = order_id;
        std::strcpy(r.strategy_id, "strat1");
        std::strcpy(r.account_id, "acc1");
        std::strcpy(r.instrument_id, "IF2506");
        r.price = 3900.0;
        r.volume = 1;
        r.direction = direction;
        r.price_type = price_type;
        r.position_effect = effect;
        return r;
    }

    /// 一条针对指定合约/价格/量的委托（#582 的用例全在 `rb2701` 上按 3500 报价，
    /// 默认的 `make_req` 是 `IF2506`/3900）。平仓方向默认卖（平多头）。
    static dztrader::OrderReq make_order(const char* instrument,
                                         dztrader::Direction direction,
                                         dztrader::PositionEffect effect,
                                         dztrader::OrderId order_id,
                                         dztrader::Volume volume,
                                         double price = 3500.0) {
        dztrader::OrderReq r{};
        r.order_id = order_id;
        std::strcpy(r.strategy_id, "strat1");
        std::strcpy(r.account_id, "acc1");
        std::strcpy(r.instrument_id, instrument);
        r.price = price;
        r.volume = volume;
        r.direction = direction;
        r.price_type = dztrader::PriceType::Limit;
        r.position_effect = effect;
        return r;
    }

    /// 一条合约查询响应行：未登录会话里数据行也会写进合约映射表（is_last 才要求状态），
    /// 用它给 `place_order` 准备可查到的合约。`request_id` 必须匹配会话在途 id（未登录时 = 0）
    /// —— 不匹配的响应会被整条丢弃，`place_order` 就退化成「未知合约」拒单（恒真陷阱）。
    /// #578 起可指定品种代码 / 柜台 `PositionDateType`：四个下单量与 `IsTrading` 填固定值
    /// （2 / 500 / 3 / 600），由合约表用例逐字段断言装载结果。字段集收敛在共享头
    /// `instrument_row_fixture.h`（与 `td_position_lifecycle_test` 共用，§5.4）。
    static OnRspQryInstrumentField instrument_row(
        const std::string& instrument,
        const char* exchange_id,
        double price_tick,
        const char* product_id = "IF",
        char position_date_type = THOST_FTDC_PDT_UseHistory) {
        dztrader::ctp::test::InstrumentRowSeed seed;
        seed.instrument = instrument;
        seed.exchange_id = exchange_id;
        seed.product_id = product_id;
        seed.price_tick = price_tick;
        seed.position_date_type = position_date_type;
        seed.min_limit_order_volume = 2;
        seed.max_limit_order_volume = 500;
        seed.min_market_order_volume = 3;
        seed.max_market_order_volume = 600;
        return dztrader::ctp::test::make_instrument_row(seed);
    }

    /// 把会话摆到 Ready 并登记 `IF2506`（CFFEX，tick 可指定）—— `place_order` 完整准入链的
    /// 前置（就绪 / 合约存在 / 风控从合约表取的字段）。注册合约必须先于 Ready：数据行只要求
    /// `query_generation_current()` 与 `request_id` 匹配，与状态机状态无关。
    /// 风控是否拦截由 `set_trading_rules` 注入的**快照开关**决定，本夹具默认不注入（= 风控关）。
    void enter_ready_with_instrument(double price_tick = 0.2) {
        session_->on_rsp_qry_instrument(instrument_row("IF2506", "CFFEX", price_tick));
        session_->enter_ready_for_test();
    }

    /// 一条柜台委托回报：字段取自**真正发出的报文**，这样回报与本地单的对应关系只由
    /// `OrderRef` 决定（映射登记链的判据）。TradingDay 必须等于会话交易日，否则 #423 按
    /// 跨日回报处理、整条丢弃（断言会退化成恒真）。
    static OnRtnOrderField order_report_for(const CThostFtdcInputOrderField& input,
                                            const char* order_sys_id = "    900540") {
        OnRtnOrderField f{};
        std::strcpy(f.order.BrokerID, "9999");
        std::strcpy(f.order.InvestorID, input.InvestorID);
        std::strcpy(f.order.InstrumentID, input.InstrumentID);
        std::strcpy(f.order.ExchangeID, input.ExchangeID);
        std::strcpy(f.order.OrderRef, input.OrderRef);
        std::strcpy(f.order.OrderSysID, order_sys_id);
        std::strcpy(f.order.TradingDay, kTradingDayText);
        f.order.Direction = input.Direction;
        f.order.CombOffsetFlag[0] = input.CombOffsetFlag[0];
        f.order.OrderPriceType = input.OrderPriceType;
        f.order.LimitPrice = input.LimitPrice;
        f.order.VolumeTotalOriginal = input.VolumeTotalOriginal;
        f.order.OrderStatus = THOST_FTDC_OST_NoTradeQueueing;
        std::strcpy(f.order.InsertTime, "09:30:45");
        std::strcpy(f.order.UpdateTime, "09:30:45");
        f.account_id = "acc1";
        return f;
    }

    /// 一条**不属于本会话任何已发单**的委托回报（`OrderRef` 不在映射表）= 外部单。
    /// 字段齐全且交易日等于会话交易日——#423 会整条丢弃跨日回报，漏填会让断言退化成恒真。
    static OnRtnOrderField external_order_report(const char* order_ref) {
        OnRtnOrderField f{};
        std::strcpy(f.order.BrokerID, "9999");
        std::strcpy(f.order.InvestorID, "acc1");
        std::strcpy(f.order.InstrumentID, "IF2506");
        std::strcpy(f.order.ExchangeID, "CFFEX");
        std::strcpy(f.order.OrderRef, order_ref);
        std::strcpy(f.order.OrderSysID, "    900787");
        std::strcpy(f.order.TradingDay, kTradingDayText);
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

    /// #788 AC2/AC3 的公共链路：按指定归属 `place_order` → 柜台回报（本地单分支）→ 撤单。
    /// 断言三条可观察结果：增量帧归属 / 落库归属 / 撤单按回报里的 OrderSysID 真的发出。
    /// 之所以要「先回报再撤」：方式 A 的 OrderSysID 只有回报才有（place_order 登记的是
    /// 方式 B 的会话字段，本夹具 front/session 恒 0），缺了它撤单会本地失败 ——
    /// 那样断言就退化成恒真。
    void expect_attribution_pinned_and_cancellable(const char* strategy_id,
                                                   dztrader::OrderId order_id) {
        dztrader::OrderReq req = make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                          dztrader::PositionEffect::Open, order_id);
        std::strcpy(req.strategy_id, strategy_id);
        session_->place_order(req);
        ASSERT_EQ(sent_orders().size(), 1u) << "the order must be sent before its report";
        session_->on_rtn_order(order_report_for(sent_orders().front().field));
        session_->flush_pending_order_reports_for_test();
        flush_persist();

        // ① 增量帧（首次推送）的归属逐字保持：保留值不是「外部单归一」的产物，
        //    而是 place_order 传入值经映射回填——不依赖刷新。
        std::vector<dztrader::OrderReport> frames;
        for (const auto& frame : read_frames()) {
            const shm::FrameView view(frame.get());
            if (view.type() == dztrader::FRAME_ORDER_REPORT) {
                frames.push_back(view.payload<dztrader::OrderReport>());
            }
        }
        ASSERT_EQ(frames.size(), 1u);
        EXPECT_STREQ(frames.front().strategy_id, strategy_id);

        // ② 落库取同一个值（重定价 = 撤单 + REST 重下单，归属不能漂移）。
        EXPECT_EQ(scalar_text("SELECT strategy_id FROM orders"), strategy_id);

        // ③ 回报补齐 OrderSysID → 撤单走方式 A 真的到达发送点（AC3；假 CTP 后端记录请求）。
        const std::size_t cancels_before = backend().cancel_requests.size();
        EXPECT_EQ(CancelOutcome::AllSent, session_->cancel_order(order_id));
        ASSERT_EQ(backend().cancel_requests.size(), cancels_before + 1u);
        EXPECT_STREQ(backend().cancel_requests.back().field.OrderSysID, "    900540")
            << "cancel must use the report-provided locator, not the source label";
    }

    /// 一条成交回报（`trade_id` 全局唯一；开仓买）。
    static OnRtnTradeField trade_report(const char* order_ref, const char* trade_id) {
        OnRtnTradeField f{};
        std::strcpy(f.trade.InstrumentID, "IF2506");
        std::strcpy(f.trade.ExchangeID, "CFFEX");
        std::strcpy(f.trade.TradeID, trade_id);
        std::strcpy(f.trade.OrderRef, order_ref);
        std::strcpy(f.trade.TradingDay, kTradingDayText);
        std::strcpy(f.trade.TradeTime, "10:00:00");
        f.trade.Direction = THOST_FTDC_D_Buy;
        f.trade.OffsetFlag = THOST_FTDC_OF_Open;
        f.trade.Volume = 1;
        f.trade.Price = 3900.0;
        f.account_id = "acc1";
        return f;
    }

    /// 一条持仓查询响应行（`volume` 为总持仓、`yd` 为**当前**昨仓；`cost` 为持仓成本金额）。
    /// CTP 字段按 ADR 0049 口径填：TodayPosition = 当前今仓；YdPosition 赋当前昨仓——本目标
    /// 不构造「今日已平昨」场景，此时静态昨仓 == 当前昨仓，两者语义不冲突。
    static OnRspQryInvestorPositionField position_row(const std::string& instrument,
                                                      int32_t volume,
                                                      int32_t yd,
                                                      double cost,
                                                      char posi_direction,
                                                      bool is_last,
                                                      const char* exchange_id = "CFFEX") {
        OnRspQryInvestorPositionField f{};
        CThostFtdcInvestorPositionField p{};
        std::strcpy(p.InstrumentID, instrument.c_str());
        std::strcpy(p.ExchangeID, exchange_id);
        std::strcpy(p.InvestorID, "acc1");
        p.Position = volume;
        p.TodayPosition = volume - yd;
        p.YdPosition = yd;
        p.PositionCost = cost;
        p.PosiDirection = posi_direction;
        f.investor_position = p;
        f.is_last = is_last;
        // #885: 实盘成功持仓查询分片（含末片）的 pRspInfo 可为 nullptr；空 rsp_info 按
        // 无错误处理。本夹具显式给干净 rsp_info(ErrorID=0)，覆盖「响应带干净 rsp_info」
        // 这一形态（默认空 rsp_info 形态由 td_position_lifecycle_test 夹具覆盖）。
        CThostFtdcRspInfoField rsp{};
        rsp.ErrorID = 0;
        f.rsp_info = rsp;
        // 未登录时查询通道的持仓在途号（`QueryChannel::position_request_id()`）为 0；
        // 不设 0 的响应会被整条丢弃，
        // 断言就退化成恒真。
        f.request_id = 0;
        f.account_id = "acc1";
        return f;
    }

    /// 断言下单失败补齐的 `NOTIFY_UI` 通知（ADR 0098 决策 3/4；#1310）：
    /// 恰好一条、级别 WARN、popup 与产生侧声明一致，正文含全部给定片段。
    void expect_single_warn_notification(bool expected_popup,
                                         std::initializer_list<std::string> fragments) {
        ASSERT_EQ(notifications_.size(), 1u)
            << "each order failure path must produce exactly one NOTIFY_UI notification";
        const Notification& n = notifications_.front();
        EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
        EXPECT_EQ(n.popup, expected_popup);
        for (const std::string& fragment : fragments) {
            EXPECT_NE(n.message.find(fragment), std::string::npos)
                << "missing fragment \"" << fragment << "\" in notification: " << n.message;
        }
    }
};

// ============================================================================
// AC(#367 §三): 不支持的枚举 -> 本地拒单，且没有「已提交」的委托出去
// ============================================================================

TEST_F(TdPlaceOrderValidationTest, UnsupportedPriceTypeIsRejectedLocally) {
    // 风控显式打开（而非依赖「没注入快照 = 风控关」）：不支持的枚举必须**先于**风控拒单，
    // 因此本用例任何一次迭代都不许出现 RISK_REJECT 帧（下面的 EXPECT_EQ(view.type(), ...) 钉住）。
    session_->set_trading_rules(risk_snapshot(/*enabled=*/true));
    for (dztrader::PriceType pt :
         {dztrader::PriceType::Stop, dztrader::PriceType::Rfq, dztrader::PriceType::Unknown,
          static_cast<dztrader::PriceType>(99)}) {
        notifications_.clear();
        session_->place_order(make_req(pt));
        flush_persist();

        const auto frames = read_frames();
        ASSERT_FALSE(frames.empty()) << "rejection must surface as a report frame";
        for (const auto& frame : frames) {
            const shm::FrameView view(frame.get());
            // 只允许出现「拒单回报」；出现 TD_RISK_REJECT 说明校验被排到了风控之后，
            // 出现非 REJECTED 的 ORDER_REPORT 说明有单被当成正常委托写了出去。
            EXPECT_EQ(view.type(), dztrader::FRAME_ORDER_REPORT);
            const auto& rpt = view.payload<dztrader::OrderReport>();
            EXPECT_EQ(rpt.status, dztrader::OrderStatus::Rejected);
            EXPECT_EQ(rpt.order_id, 42);
        }
        EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
        EXPECT_EQ(scalar_int("SELECT status FROM orders"),
                  static_cast<int>(dztrader::OrderStatus::Rejected))
            << "an order with an unsupported price type must never be persisted as a live order";
        // 本地拒单的 error_id=-1 落在 ext JSON（ADR 0041 §1：柜台差异不进列）。
        EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.error_id') FROM orders"), -1)
            << "local rejection is distinguishable from counter rejection";
    }
}

TEST_F(TdPlaceOrderValidationTest, UnsupportedPositionEffectIsRejectedLocally) {
    // 显式常量而不是 `100 + pe + 128`: 依赖 UNKNOWN == -128 这个实现细节, 哨兵值一改
    // order_id 就会变负/撞键, 失败现场与真实原因无关 (issue #367 审查 F5).
    //
    // **#580 起 AUTO 不在此列**：它是合法出账值（由规划层解析成实际开平）。若把 AUTO 留在
    // 这里，这条用例会因为「会话未就绪」而照样绿（拒单原因不同），即 §1.1 判定的失效形态。
    // AUTO 通过枚举闸门由 `AutoOrderIsNoLongerRejectedAndSendsOneLeg` 正向覆盖。
    const std::vector<std::pair<dztrader::PositionEffect, dztrader::OrderId>> cases = {
        {dztrader::PositionEffect::Unknown, 100},
        {static_cast<dztrader::PositionEffect>(99), 102},
    };
    for (const auto& [pe, order_id] : cases) {
        session_->place_order(
            make_req(dztrader::PriceType::Limit, dztrader::Direction::Long, pe, order_id));
        flush_persist();
    }

    const auto frames = read_frames();
    ASSERT_FALSE(frames.empty());
    for (const auto& frame : frames) {
        const shm::FrameView view(frame.get());
        EXPECT_EQ(view.type(), dztrader::FRAME_ORDER_REPORT);
        EXPECT_EQ(view.payload<dztrader::OrderReport>().status, dztrader::OrderStatus::Rejected);
    }
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 2);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE status <> " +
                         std::to_string(static_cast<int>(dztrader::OrderStatus::Rejected))),
              0);
}

TEST_F(TdPlaceOrderValidationTest, UnknownDirectionIsRejectedLocally) {
    // UNKNOWN = 柜台数据坏了: 方向读不懂的单绝不能发往交易所.
    // 显式常量理由同 UnsupportedPositionEffectIsRejectedLocally.
    session_->place_order(make_req(dztrader::PriceType::Limit, dztrader::Direction::Unknown,
                                   dztrader::PositionEffect::Open,
                                   /*order_id=*/201));
    session_->place_order(make_req(dztrader::PriceType::Limit, static_cast<dztrader::Direction>(99),
                                   dztrader::PositionEffect::Open, /*order_id=*/202));
    flush_persist();

    const auto frames = read_frames();
    ASSERT_FALSE(frames.empty());
    for (const auto& frame : frames) {
        const shm::FrameView view(frame.get());
        EXPECT_EQ(view.type(), dztrader::FRAME_ORDER_REPORT);
        EXPECT_EQ(view.payload<dztrader::OrderReport>().status, dztrader::OrderStatus::Rejected);
    }
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 2);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE status <> " +
                         std::to_string(static_cast<int>(dztrader::OrderStatus::Rejected))),
              0);
}

TEST_F(TdPlaceOrderValidationTest, NetDirectionIsRejectedLocally) {
    // NET 不是「数据坏了」, 而是**语义上不是报单方向**: 内部持仓侧标签 (td_position.h 的
    // ActiveOrderUpdate.direction 默认值) 被误当成报单方向传进来时同样必须本地拒单,
    // 但理由与 UNKNOWN 不同, 故与上面的用例分开 (issue #367 审查 F5).
    session_->place_order(make_req(dztrader::PriceType::Limit, dztrader::Direction::Net,
                                   dztrader::PositionEffect::Open,
                                   /*order_id=*/203));
    flush_persist();

    const auto frames = read_frames();
    ASSERT_FALSE(frames.empty());
    for (const auto& frame : frames) {
        const shm::FrameView view(frame.get());
        EXPECT_EQ(view.type(), dztrader::FRAME_ORDER_REPORT);
        EXPECT_EQ(view.payload<dztrader::OrderReport>().status, dztrader::OrderStatus::Rejected);
    }
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE remark LIKE '不支持的方向%'"), 1)
        << "net direction must be rejected by the direction gate, not by readiness";
}

TEST_F(TdPlaceOrderValidationTest, ValidEnumsPassTheEnumerationGate) {
    // 合法的价格类型/开平/方向必须穿过枚举校验，落到下一条防线（此处 = 未就绪拒单）。
    // 若枚举校验把合法值也拒了，这里拿到的就会是「不支持的价格类型」而不是「未就绪」。
    const std::vector<std::pair<dztrader::PriceType, dztrader::PositionEffect>> combos = {
        {dztrader::PriceType::Limit, dztrader::PositionEffect::Open},
        {dztrader::PriceType::Market, dztrader::PositionEffect::Close},
        {dztrader::PriceType::Fak, dztrader::PositionEffect::CloseToday},
        {dztrader::PriceType::Fok, dztrader::PositionEffect::CloseYesterday},
        // #580: AUTO 也是合法出账值，必须同样穿到就绪检查（此前它在这一层就被拒，
        // 这条组合是本票把「AUTO 不再被枚举闸门拦下」钉在下游的唯一纯闸门判据）。
        {dztrader::PriceType::Market, dztrader::PositionEffect::Auto},
    };
    for (size_t i = 0; i < combos.size(); ++i) {
        session_->place_order(make_req(combos[i].first, dztrader::Direction::Short,
                                       combos[i].second,
                                       /*order_id=*/300 + static_cast<dztrader::OrderId>(i)));
    }
    flush_persist();

    SQLite::Database db(db_path_, SQLite::OPEN_READONLY);
    db.exec("PRAGMA busy_timeout=5000");
    SQLite::Statement q(db, "SELECT COUNT(*) FROM orders WHERE remark LIKE '交易未就绪%'");
    ASSERT_TRUE(q.executeStep());
    EXPECT_EQ(q.getColumn(0).getInt64(), static_cast<int64_t>(combos.size()))
        << "known-good enum combinations must reach the readiness check untouched";
}

// ============================================================================
// AC(#367 §一/§二): 未知回报不得写成真实值，且不上报成「委托被拒」
// ============================================================================

TEST_F(TdPlaceOrderValidationTest, UnknownPositionDirectionKeepsLastKnownSnapshot) {
    // 先跑一轮**正常**查询：既建立「上次已知快照」（多头 2
    // 手），又把成功标志立起来，后面「未知方向让本轮失败」才可证伪 （会话未登录时
    // position_query_ok_ 构造即 false，直接断言它为 false 恒真）。
    session_->on_rsp_qry_investor_position(
        position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, THOST_FTDC_PD_Long, /*is_last=*/true));
    flush_persist();
    EXPECT_TRUE(session_->position_query_ok()) << "a fully readable snapshot must count as success";

    // 一轮里同时有已知多头和方向未知的行：整轮快照不可信 -> 不应用。
    session_->on_rsp_qry_investor_position(
        position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, THOST_FTDC_PD_Long, /*is_last=*/false));
    session_->on_rsp_qry_investor_position(position_row("rb2510", 5, 5, 5.0 * 10.0 * 3500.0, 'Z',
                                                        /*is_last=*/false, /*exchange_id=*/"SHFE"));
    session_->on_rsp_qry_investor_position(
        position_row("", 0, 0, 0.0, THOST_FTDC_PD_Long, /*is_last=*/true));
    flush_persist();

    // 关键断言：未知方向既不能当多头写进来，也不能因为「这一行被丢掉」而让整轮查询看起来
    // 像该合约已平仓——那会把已知持仓清零成幽灵空仓（ADR 0045 决策 3）。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions"), 1);
    EXPECT_EQ(scalar_int("SELECT direction FROM positions"),
              static_cast<int>(dztrader::Direction::Long));
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE instrument_id='IF2506'"), 2)
        << "an unparseable row must not turn a known position into a phantom flat one";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE instrument_id='rb2510'"), 0);
    EXPECT_FALSE(session_->position_query_ok())
        << "an unreadable snapshot counts as a failed query (no retry chain: next login rebuilds)";

    // 计数按种类独立累加，且 notify 不弹窗（持续性异常不打断用户操作）。
    EXPECT_EQ(session_->unknown_enum_counts().direction, 1u);
    EXPECT_EQ(session_->unknown_enum_counts().total(), 1u);
    bool saw_notify = false;
    for (const auto& n : notifications_) {
        if (n.level == dztrader::NotifyLevel::Error && !n.popup) {
            saw_notify = true;
        }
    }
    EXPECT_TRUE(saw_notify) << "unknown enum must raise a non-popup error notification";

    // 限频（issue #367 审查 F11）：未知枚举可能每条回报都带，同一间隔内只通知一次、
    // 只通知一次；计数仍然逐条累加（否则运维看不到洪水规模）。
    const size_t notify_count = notifications_.size();
    session_->on_rsp_qry_investor_position(position_row("rb2510", 5, 5, 5.0 * 10.0 * 3500.0, 'Z',
                                                        /*is_last=*/true, /*exchange_id=*/"SHFE"));
    flush_persist();
    EXPECT_EQ(notifications_.size(), notify_count)
        << "a second unknown enum within the throttle window must only bump the counter";
    EXPECT_EQ(session_->unknown_enum_counts().direction, 2u);
}

TEST_F(TdPlaceOrderValidationTest, UnknownOrderStatusKeepsOrderActiveAndFrozen) {
    // CTP 回报里出现未知状态：落成 dztrader::OrderStatus::Unknown 并计数，绝不改成
    // REJECTED/CANCELLED
    // （那会谎称「这笔单没成立」，而它可能正挂在交易所）；且不得被当作终态而释放冻结。
    // 先建好持仓基准（多头 2 手，今 1）：一张平多 1 手的挂单会冻结 long 1 手。
    session_->on_rsp_qry_investor_position(
        position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, THOST_FTDC_PD_Long, /*is_last=*/true));
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 0);

    OnRtnOrderField f{};
    std::strcpy(f.order.BrokerID, "9999");
    std::strcpy(f.order.InvestorID, "acc1");
    std::strcpy(f.order.InstrumentID, "IF2506");
    std::strcpy(f.order.OrderRef, "000000000001");
    std::strcpy(f.order.ExchangeID, "CFFEX");
    // #423: 回报必须自证属于当前会话交易日 (否则判死 + 登出), 正常路径用例要带对这一天。
    std::strcpy(f.order.TradingDay, "20261009");
    f.order.Direction = THOST_FTDC_D_Sell;  // 卖平多
    f.order.CombOffsetFlag[0] = THOST_FTDC_OF_Close;
    f.order.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    f.order.OrderStatus = 'Z';  // 不认识的柜台状态
    f.order.LimitPrice = 3900.0;
    f.order.VolumeTotalOriginal = 1;
    std::strcpy(f.order.InsertTime, "09:30:45");

    session_->on_rtn_order(f);
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    // #581：`orders` 存父单**聚合**行。本单只回了一个 leg（状态 UNKNOWN）→ 聚合转移函数给出
    // 非终态。UNKNOWN 的 leg 不是终态 → 父单也是非终态。单 leg 情形下聚合行**不等于**该 leg
    // 的 UNKNOWN：`aggregate_parent_status(SUBMITTING, {UNKNOWN})` = NOT_TRADED
    // （「有 leg 回话了但一个都没成交」）。这是聚合语义的正确结果——父单状态是 N 个 leg 的
    // 合成，不是某个 leg 的原样搬运。下面的冻结断言才是本用例的真正判据。
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::NotTraded));
    EXPECT_EQ(session_->unknown_enum_counts().order_status, 1u);
    // 未知状态不是终态：该结论是「冻结不释放」的判据，两侧都断言才算钉住。
    // 这句只钉**常量语义**——它读一个纯谓词，不会因为会话行为写错而红（只有人改
    // `is_terminal_order_status` 才会）。真正的可证伪判据是紧随其后的 `frozen_volume == 1`：
    // 谓词若把 UNKNOWN 算成终态，那条断言会回 0。保留本句的理由是补上谓词对 UNKNOWN 的
    // 直接覆盖（`td_position_test.cpp` 的 TerminalStatusTest.Classify 没列 UNKNOWN），
    // 两条一起看才既钉谓词又钉行为。
    EXPECT_FALSE(is_terminal_order_status(dztrader::OrderStatus::Unknown))
        << "unknown status must never be terminal, otherwise the frozen position is released";
    // 活动委托仍在 -> 平多 1 手仍冻结 long（若被当终态处理，这里会回 0 = 凭空释放冻结）。
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"), 1)
        << "an active close order with unreadable status must keep its frozen volume";
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE instrument_id='IF2506'"), 2);
}

// ============================================================================
// 登录失败通知的边界 (#407): 状态机不在 LoggingIn 时不推送
//
// 为什么放在本目标: 本夹具是真 AccountSession + 已注入 notify 回调（会话经 TestHarness
// 构造工厂注入假 CTP 库）；本用例只走 on_rsp_user_login 的拒登分支 —— 它只访问
// cancel_login_timer 与状态机, 不碰 api_.
// ============================================================================

TEST_F(TdPlaceOrderValidationTest, LoginFailureOutsideLoggingInPushesNoNotification) {
    // 会话停在 Idle (未 open, 状态机从未进入 LoggingIn).
    ASSERT_EQ(session_->state(), TdState::Idle);
    notifications_.clear();

    OnTdRspUserLoginField f{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 3;
    std::strcpy(info.ErrorMsg, "CTP:用户不存在");
    f.rsp_info = info;
    f.request_id = 1;
    session_->on_rsp_user_login(f);

    // 状态机拒绝转移 (非 LoggingIn) -> 不推送: 此刻弹窗对不上界面状态.
    // 这条钉住 dztd_ctp.md 的「状态机拒绝转移时不推送」, 也防止将来把 push 提到 guard 之前.
    EXPECT_TRUE(notifications_.empty())
        << "a login failure arriving outside LoggingIn must not raise a notification";
    EXPECT_EQ(session_->state(), TdState::Idle)
        << "state machine must not move on a rejected transition";
}

// ============================================================================
// 发单点端到端 (#576; #907 迁移到假 CTP 库): 规划结果真的经假 CTP 后端发出去了
//
// 这些用例的存在理由：`place_order → ReqOrderInsert` 此前完全无法在无柜台环境执行（`api_`
// 只能由 `open()` 创建）。假 CTP 库（经 `TestHarness` 构造工厂注入）让「规划出几笔、每笔
// 报文对不对」变成可断言事实；纯函数的判据在 `td_order_plan_test`，这里只钉「规划结果发出去」
// 与「拒单原因面」两条。
// ============================================================================

TEST_F(TdPlaceOrderValidationTest, PlaceOrderSendsPlannedLegThroughFakeApi) {
    enter_ready_with_instrument();
    const dztrader::OrderReq req = make_req(dztrader::PriceType::Limit, dztrader::Direction::Short,
                                            dztrader::PositionEffect::CloseToday,
                                            /*order_id=*/501);
    session_->place_order(req);
    flush_persist();

    // 防静默空转（#576 AC）：假 CTP 后端必须真的记录到请求，且次数 == 规划的 leg 数。
    // 只断言「产生了 REJECTED 回报」是恒真断言——请求没发出时同样成立。
    const OrderPlan plan = plan_order(req, /*holding=*/nullptr, OrderPlanRules{});
    ASSERT_EQ(static_cast<int>(plan.plan_error), static_cast<int>(PlanError::None));
    ASSERT_EQ(sent_orders().size(), plan.leg_count)
        << "the planned legs must be exactly the legs actually sent";
    ASSERT_EQ(sent_orders().size(), 1u) << "an explicit offset must plan exactly one leg";

    const test::FakeOrderInsertRequest& sent = sent_orders().front();
    EXPECT_EQ(sent.field.CombOffsetFlag[0], THOST_FTDC_OF_CloseToday);
    EXPECT_EQ(sent.field.Direction, THOST_FTDC_D_Sell);
    EXPECT_EQ(sent.field.VolumeTotalOriginal, req.volume);
    EXPECT_DOUBLE_EQ(sent.field.LimitPrice, req.price);
    EXPECT_STREQ(sent.field.InstrumentID, req.instrument_id);
    EXPECT_STREQ(sent.field.InvestorID, "acc1");
    EXPECT_EQ(sent.request_id, sent.field.RequestID)
        << "the nRequestID argument and the struct RequestID must be the same request";

    // 发出去了就不该再写一条拒单回报（两者同时出现说明收口写了两遍）。
    EXPECT_TRUE(read_frames().empty())
        << "a successfully sent order must not also emit a reject report";
}

TEST_F(TdPlaceOrderValidationTest, EachExplicitOffsetIsSentAsItsOwnLeg) {
    enter_ready_with_instrument();
    const std::vector<std::pair<dztrader::PositionEffect, char>> cases = {
        {dztrader::PositionEffect::Open, THOST_FTDC_OF_Open},
        {dztrader::PositionEffect::Close, THOST_FTDC_OF_Close},
        {dztrader::PositionEffect::CloseToday, THOST_FTDC_OF_CloseToday},
        {dztrader::PositionEffect::CloseYesterday, THOST_FTDC_OF_CloseYesterday},
    };
    for (std::size_t i = 0; i < cases.size(); ++i) {
        session_->place_order(make_req(dztrader::PriceType::Limit, dztrader::Direction::Short,
                                       cases[i].first,
                                       /*order_id=*/510 + static_cast<dztrader::OrderId>(i)));
    }
    flush_persist();

    ASSERT_EQ(sent_orders().size(), cases.size());
    std::set<std::string> order_refs;
    int last_request_id = 0;
    for (std::size_t i = 0; i < cases.size(); ++i) {
        const test::FakeOrderInsertRequest& sent = sent_orders()[i];
        EXPECT_EQ(sent.field.CombOffsetFlag[0], cases[i].second);
        order_refs.insert(sent.field.OrderRef);
        // RequestID 与 OrderRef 都必须逐 leg 递增（ADR 0067 决策 3）。
        EXPECT_EQ(sent.request_id, sent.field.RequestID)
            << "nRequestID and the struct RequestID must be the same request";
        EXPECT_GT(sent.request_id, last_request_id)
            << "every leg must consume a fresh, increasing RequestID";
        last_request_id = sent.request_id;
    }
    // 每个 leg 独立 OrderRef（ADR 0067 决策 3）：CTP 要求会话内唯一递增，串号会被拒错误码 22。
    EXPECT_EQ(order_refs.size(), cases.size())
        << "every leg must carry its own OrderRef, never a shared one";
}

TEST_F(TdPlaceOrderValidationTest, SuccessfulSendRegistersReportAttributionMapping) {
    enter_ready_with_instrument();
    const dztrader::OrderReq req = make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                            dztrader::PositionEffect::Open, /*order_id=*/540);
    session_->place_order(req);
    ASSERT_EQ(sent_orders().size(), 1u);

    // 柜台回报按发出的 OrderRef 回来：映射登记若缺失/写错，回报会被归成外部单。
    session_->on_rtn_order(order_report_for(sent_orders().front().field));
    // #581 起聚合行在轮末 flush 时才取 seq 并落库（同轮合并推帧）。
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT order_id FROM orders"), req.order_id)
        << "the report must be attributed to the local order_id (order_ref -> order_id mapping)";
    EXPECT_EQ(scalar_text("SELECT strategy_id FROM orders"), "strat1")
        << "strategy_id must be back-filled from the mapping, not the external placeholder";

    // 本地单（策略单）的**帧侧**归属回填行为逐字不变（#787 AC4）：增量帧同样是回填后的
    // 策略 ID，归一只对没有归属的外部单生效。
    int order_frames = 0;
    for (const auto& frame : read_frames()) {
        const shm::FrameView view(frame.get());
        if (view.type() != dztrader::FRAME_ORDER_REPORT) {
            continue;
        }
        ++order_frames;
        EXPECT_STREQ(view.payload<dztrader::OrderReport>().strategy_id, "strat1")
            << "a local order's frame attribution must stay the back-filled strategy name";
    }
    EXPECT_GT(order_frames, 0) << "the local order report must have been pushed";
}

// ============================================================================
// #787: 外部单归属在帧构造时归一
//
// 缺陷形态：归一此前只在落库路径（`bind_order`）做，WS 增量帧的 `strategy_id` 是空串、REST
// 基线（读库）有 `/external` —— 来源列先显示占位、只有刷新才正确。成交侧更彻底：落库路径
// 从未归一，外部单成交在库里永久是空串。本组用例钉两件事：① 增量帧**首次推送**就带保留值
// （不依赖基线已存在）；② 推帧与落库取同一个值。
// ============================================================================

TEST_F(TdPlaceOrderValidationTest, ExternalOrderReportNormalizesStrategyIdAtFrameConstruction) {
    load_day_baseline();  // 建立生产转发路径所需的 `report_filter_`（空基准：本会话没发过单）
    session_->on_rtn_order(external_order_report("000009999999"));
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    // ① 增量帧（首次加载的 WS 推送）的 strategy_id 即为保留值。
    std::vector<dztrader::OrderReport> frames;
    for (const auto& frame : read_frames()) {
        const shm::FrameView view(frame.get());
        if (view.type() == dztrader::FRAME_ORDER_REPORT) {
            frames.push_back(view.payload<dztrader::OrderReport>());
        }
    }
    ASSERT_EQ(frames.size(), 1u) << "one external order report must push exactly one frame";
    EXPECT_STREQ(frames.front().strategy_id, dztrader::platform::STRATEGY_ID_EXTERNAL)
        << "the incremental frame must already carry the reserved attribution (no refresh needed)";

    // ② 落库取同一个值：落库绑定原样保存帧构造写好的归属（两侧同源，落库侧不做二次改写）。
    EXPECT_EQ(scalar_text("SELECT strategy_id FROM orders"),
              dztrader::platform::STRATEGY_ID_EXTERNAL);
}

TEST_F(TdPlaceOrderValidationTest, ExternalTradeReportNormalizesStrategyIdAtFrameConstruction) {
    load_day_baseline();
    // 外部单先到委托回报（登记 order_ref -> order_id），成交再到：此时 order_ref 已能反查到
    // order_id，但映射里没有策略归属（本地单必有）——这是外部单成交的更隐蔽形态。
    session_->on_rtn_order(external_order_report("000009999999"));
    session_->flush_pending_order_reports_for_test();
    session_->on_rtn_trade(trade_report("000009999999", "T900787"));
    flush_persist();

    int trade_frames = 0;
    for (const auto& frame : read_frames()) {
        const shm::FrameView view(frame.get());
        if (view.type() != dztrader::FRAME_TRADE_REPORT) {
            continue;
        }
        ++trade_frames;
        EXPECT_STREQ(view.payload<dztrader::TradeReport>().strategy_id,
                     dztrader::platform::STRATEGY_ID_EXTERNAL)
            << "an external trade frame must carry the reserved attribution on first push";
    }
    EXPECT_EQ(trade_frames, 1);
    // 外部单成交的归属同样在帧构造处写成保留值——帧与库同值，落库绑定原样保存。
    // 历史空串行不迁移、不追改（只影响新写入的行）。
    EXPECT_EQ(scalar_text("SELECT strategy_id FROM trades"),
              dztrader::platform::STRATEGY_ID_EXTERNAL);
}

// ============================================================================
// #788: 外部 / 手工归属单的撤单能力（能力只看定位信息，与来源无关）
//
// 重新定价 = 前端撤单 + REST 重新下单（后端无新接口）：`place_order` 对 `/external` /
// `/manual` 归属**原样**发送并登记撤单定位上下文，回报到达后补 OrderSysID —— 因此这类单
// （含重定价后的新单）可撤。本组钉 AC2/AC3 的三个可观察结果：
// ① 增量帧归属保持传入的保留值；② 落库归属同值；③ 撤单真的发出（方式 A）。
// ============================================================================

TEST_F(TdPlaceOrderValidationTest, ExternalAttributionOrderIsReportedAndCancellable) {
    // AC2：`/external` 归属的（重定价）新单同样可撤，归属不被改写（#787 的归一保持不变）。
    enter_ready_with_instrument();
    expect_attribution_pinned_and_cancellable(dztrader::platform::STRATEGY_ID_EXTERNAL,
                                              /*order_id=*/788);
}

TEST_F(TdPlaceOrderValidationTest, ManualAttributionOrderIsReportedAndCancellable) {
    // AC3：`/manual` 归属（手工单重定价）同样透传且可撤。
    enter_ready_with_instrument();
    expect_attribution_pinned_and_cancellable(dztrader::platform::STRATEGY_ID_MANUAL,
                                              /*order_id=*/789);
}

TEST_F(TdPlaceOrderValidationTest, SendFailureRejectsOrderAndRollsBackMapping) {
    enter_ready_with_instrument();
    session_->set_account_display_name("测试账户");
    // -1 = 网络失败：请求是否已到柜台不确定（不是「确定没发出去」的本地拒绝），所以映射必须
    // 回滚 —— 迟到的柜台回报要按外部单处理，绝不能错认成本地这笔已拒的委托。
    backend().order_insert_return_code = -1;
    const dztrader::OrderReq req = make_req(dztrader::PriceType::Limit, dztrader::Direction::Short,
                                            dztrader::PositionEffect::Open, /*order_id=*/520);
    notifications_.clear();
    session_->place_order(req);
    ASSERT_EQ(sent_orders().size(), 1u) << "the request was attempted; only the send result failed";
    // 模拟柜台仍接受了这笔单并回报（网络失败时可能发生）。
    session_->on_rtn_order(order_report_for(sent_orders().front().field, "    900520"));
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    bool saw_reject = false;
    for (const auto& frame : read_frames()) {
        const shm::FrameView view(frame.get());
        ASSERT_EQ(view.type(), dztrader::FRAME_ORDER_REPORT);
        const auto& rpt = view.payload<dztrader::OrderReport>();
        if (rpt.order_id == req.order_id) {
            ASSERT_EQ(rpt.status, dztrader::OrderStatus::Rejected);
            EXPECT_EQ(std::string(rpt.remark).rfind("CTP 下单失败", 0), 0u);
            saw_reject = true;
        }
    }
    EXPECT_TRUE(saw_reject) << "a failed send must surface as a reject report";

    // 回滚证据（可证伪）：映射未清理时，迟到的回报会被归到 order_id=520 / strategy=strat1。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE strategy_id = '" +
                         std::string(dztrader::platform::STRATEGY_ID_EXTERNAL) + "'"),
              1)
        << "a report for a send-failed order_ref must be treated as an external order";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE order_id = " +
                         std::to_string(req.order_id) + " AND strategy_id = 'strat1'"),
              1)
        << "the only local row for this order_id must be the local reject report";

    // #1310 / ADR 0098：整笔发送失败补齐 NOTIFY_UI（popup=true，中文自然句写接口返回码与
    // 失败 leg 的订单引用；ORDER_REPORT.remark 的既有「CTP 下单失败: ret=...」机读形态
    // 保留在帧/落库侧，不直接进通知正文——notify-ui 文案规范）。
    const std::string failed_ref = std::to_string(std::stoi(sent_orders().front().field.OrderRef));
    expect_single_warn_notification(
        /*expected_popup=*/true, {"下单失败", "测试账户", "acc1", "合约 IF2506", "订单号 520",
                                  "订单引用 " + failed_ref, "委托发送失败", "接口返回 -1"});
    EXPECT_EQ(notifications_.front().message.find("ret="), std::string::npos)
        << "notification prose must not expose key=value shapes: "
        << notifications_.front().message;
    EXPECT_EQ(notifications_.front().message.find("CTP 下单失败"), std::string::npos)
        << "notification prose must not reuse the ORDER_REPORT remark machine text: "
        << notifications_.front().message;
}

TEST_F(TdPlaceOrderValidationTest, MissingApiRejectsInsteadOfDereferencingNull) {
    // 生产 Ready 必带 api_（由 open() 创建）；这里是环境异常：会话既没有 api_ 也没有夹具注入的
    // 假 CTP 库。判据 = 记 ERROR 并拒单，绝不解引用空指针。
    //
    // #907: 本用例构造**不注入假 API** 的裸会话（空工厂、不调 open()，构造后 api_ 为空），
    // 而不是夹具里经工厂注入了假 CTP 库的会话——夹具会话有 api_ 会把这条路径绕过去。
    AccountSession bare(
        "acc1", *order_id_meta_, *writer_, writers_.writers(), queue_, timer_queue_,
        /*account_state_cb=*/nullptr, /*seq_allocator=*/nullptr,
        [this](dztrader::NotifyLevel level, const std::string& message, bool popup) {
            notifications_.push_back(Notification{level, message, popup});
        });
    bare.set_trading_day(kDay);
    bare.on_rsp_qry_instrument(instrument_row("IF2506", "CFFEX", 0.2));
    bare.enter_ready_for_test();
    const dztrader::OrderReq req = make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                            dztrader::PositionEffect::Open, /*order_id=*/530);
    notifications_.clear();
    bare.place_order(req);
    flush_persist();

    // 裸会话不挂假后端，没有请求记录面可断言；判据是不崩溃 + 下方拒单行与回报帧。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::Rejected));
    EXPECT_EQ(scalar_text("SELECT remark FROM orders"), "交易接口未初始化")
        << "the null-api guard must reject with its own reason, not crash or mislabel";

    const auto frames = read_frames();
    ASSERT_EQ(frames.size(), 1u);
    const shm::FrameView view(frames.front().get());
    ASSERT_EQ(view.type(), dztrader::FRAME_ORDER_REPORT);
    const auto& rpt = view.payload<dztrader::OrderReport>();
    EXPECT_EQ(rpt.status, dztrader::OrderStatus::Rejected);
    EXPECT_EQ(std::string(rpt.remark), "交易接口未初始化");

    // #1310 / ADR 0098：`api_` 未初始化（本地状态校验类）也补齐一条 WARN、不弹窗通知。
    expect_single_warn_notification(
        /*expected_popup=*/false,
        {"下单失败", "acc1", "合约 IF2506", "订单号 530", "交易接口未初始化"});
}

TEST_F(TdPlaceOrderValidationTest, IdleRejectionReasonIsNotReadyNotRiskRule) {
    // 负向用例（#576 AC）：会话在 Idle 时下单，拒单必须是「交易未就绪」，**不是**任何风控规则。
    // 这条钉住的混淆：没有请求发到假 CTP 后端 ≠ 被风控拦截——place_order 在发单点前有多条早退
    // 分支（AUTO / 枚举校验 / 未就绪 / 未知合约 / 风控 / 规划失败 / 空规划 / 接口缺失），任何
    // 一条都满足「后端没有记录到报单」这个弱断言，所以拒单断言必须走原因面。
    ASSERT_EQ(session_->state(), TdState::Idle);
    // 风控显式打开且阈值必然违规（手数 2 > 上限 1）：未就绪必须**先于**风控拒单。
    // 顺序若反了，remark 会变成「风控拒绝: ...」并写 RISK_REJECT 帧——下面两条断言即红。
    session_->set_trading_rules(risk_snapshot(/*enabled=*/true, /*max_order_volume=*/1));
    dztrader::OrderReq req = make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                      dztrader::PositionEffect::Open, /*order_id=*/601);
    req.volume = 2;
    session_->place_order(req);
    flush_persist();

    EXPECT_TRUE(sent_orders().empty());
    bool saw_risk_reject_frame = false;
    const auto frames = read_frames();
    ASSERT_FALSE(frames.empty()) << "rejection must surface as a report frame";
    for (const auto& frame : frames) {
        const shm::FrameView view(frame.get());
        if (view.type() == dztrader::FRAME_TD_RISK_REJECT) {
            saw_risk_reject_frame = true;
            continue;
        }
        ASSERT_EQ(view.type(), dztrader::FRAME_ORDER_REPORT);
        const auto& rpt = view.payload<dztrader::OrderReport>();
        EXPECT_EQ(rpt.status, dztrader::OrderStatus::Rejected);
        const std::string remark = rpt.remark;
        EXPECT_EQ(remark.rfind("交易未就绪", 0), 0u) << "actual remark: " << remark;
        EXPECT_EQ(remark.find("风控"), std::string::npos)
            << "a not-ready rejection must never be attributed to a risk rule";
    }
    EXPECT_FALSE(saw_risk_reject_frame)
        << "no risk-reject frame may be written when the session is simply not ready";
}

// ============================================================================
// #584: 风控接线与指令检查（合规 §5.4.1）
//
// 本组用例的判据口径：
// - **开关来自拍平结果**：快照的 `account_risk_enabled`（= 账户级 `risk_control_enabled`，
//   由 `TdApi::make_rules_snapshot` 传入）决定 `ResolvedRules::risk_enabled`，`place_order`
//   从这里取有效值。测试不碰任何"第二个开关"——旧 `RiskGate::set_enabled` 已随接线删除。
// - **拒单看原因面 + 确实没发出去**（ADR 0070 决策 5 的双重证据）：`dztrader::FRAME_TD_RISK_REJECT`
//   的 `rule_name`、`ORDER_REPORT.remark` 前缀「风控拒绝: 」、落库行状态、假 CTP 后端零报单
//   记录，四者一起断言。「后端没有报单记录」单项是弱断言——未就绪/未知合约/枚举非法/规划失败
//   同样满足它。
// ============================================================================

TEST_F(TdPlaceOrderValidationTest, RiskRejectionSurfacesRuleNameAsReasonFace) {
    // 风控拦截类用例的断言口径（#576
    // AC）：一律断言原因面（`dztrader::FRAME_TD_RISK_REJECT.rule_name`
    // + `ORDER_REPORT.remark`），并同时证明委托确实没发出去（ADR 0070 决策 5 的留证物要求）。
    // 打开风控 + tick=0.3：3900.05 不在整数倍网格上，触发 price_tick 规则。
    enter_ready_with_instrument(/*price_tick=*/0.3);
    session_->set_account_display_name("测试账户");
    session_->set_trading_rules(risk_snapshot(/*enabled=*/true));
    dztrader::OrderReq req = make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                      dztrader::PositionEffect::Open, /*order_id=*/610);
    req.price = 3900.05;
    notifications_.clear();
    session_->place_order(req);
    flush_persist();

    EXPECT_TRUE(sent_orders().empty()) << "a risk-rejected order must never reach the counter";
    const auto frames = read_frames();
    // 帧存在性 + 规则名是**独立的**原因面断言：只在「帧存在时」检查 payload 内容，会让
    // `write_risk_reject` 整帧缺失时用例照样绿（remark 与落库由 reject_order 负责，与帧
    // 是两条路径）。price_tick 规则的原因面全仓只有这一处用例覆盖。
    EXPECT_EQ(risk_rule_names(frames), std::vector<std::string>{"price_tick"});
    bool saw_reject_report = false;
    for (const auto& frame : frames) {
        const shm::FrameView view(frame.get());
        if (view.type() == dztrader::FRAME_TD_RISK_REJECT) {
            const nlohmann::json payload = risk_reject_json(view);
            EXPECT_EQ(payload["account_id"], "acc1");
            continue;
        }
        ASSERT_EQ(view.type(), dztrader::FRAME_ORDER_REPORT);
        const auto& rpt = view.payload<dztrader::OrderReport>();
        EXPECT_EQ(rpt.status, dztrader::OrderStatus::Rejected);
        EXPECT_EQ(std::string(rpt.remark).rfind("风控拒绝: ", 0), 0u) << "actual: " << rpt.remark;
        saw_reject_report = true;
    }
    EXPECT_TRUE(saw_reject_report) << "the strategy must also see the order rejected";
    // 落库的拒单行带同一原因（UI 委托列表的证据面）。
    EXPECT_EQ(scalar_int("SELECT status FROM orders WHERE order_id = 610"),
              static_cast<int>(dztrader::OrderStatus::Rejected));
    EXPECT_EQ(scalar_text("SELECT remark FROM orders WHERE order_id = 610").rfind("风控拒绝: ", 0),
              0u);

    // #1310 / ADR 0098：风控拦截补齐 NOTIFY_UI（popup=true）；一条、不重复，既有 RISK_REJECT
    // 帧与拒单行（上面已断言）保持不变。
    expect_single_warn_notification(/*expected_popup=*/true,
                                    {"下单失败", "测试账户", "acc1", "合约 IF2506", "订单号 610",
                                     "风控拒绝", "不是最小变动价位"});
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1)
        << "risk rejection must still persist exactly one local reject row";
}

TEST_F(TdPlaceOrderValidationTest, RiskDisabledSkipsEveryInterceptionRule) {
    // AC「关闭后一条分支跳过全部拦截规则」：同一笔价格不在 tick 网格上的委托，
    // 风控关闭时必须原样发出去，且不得写 RISK_REJECT 帧。
    enter_ready_with_instrument(/*price_tick=*/0.3);
    session_->set_trading_rules(risk_snapshot(/*enabled=*/false));
    dztrader::OrderReq req = make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                      dztrader::PositionEffect::Open, /*order_id=*/611);
    req.price = 3900.05;
    session_->place_order(req);
    flush_persist();

    ASSERT_EQ(sent_orders().size(), 1u)
        << "with the switch off the order must reach the counter unchanged";
    // 报文内容也得是原样：价格没被「纠正」成网格价、量没被削过。
    EXPECT_EQ(sent_orders().front().field.LimitPrice, 3900.05);
    EXPECT_EQ(sent_orders().front().field.VolumeTotalOriginal, 1);
    const auto frames = read_frames();
    EXPECT_TRUE(risk_rule_names(frames).empty())
        << "a disabled risk gate must not write a risk-reject frame";
    for (const auto& frame : frames) {
        const shm::FrameView view(frame.get());
        ASSERT_EQ(view.type(), dztrader::FRAME_ORDER_REPORT);
        EXPECT_NE(view.payload<dztrader::OrderReport>().status, dztrader::OrderStatus::Rejected)
            << "with the switch off the order must not be locally rejected";
    }
}

TEST_F(TdPlaceOrderValidationTest, RiskEnabledBlocksVolumeAboveInstrumentMax) {
    // 合规 §5.4.1 测试点 3：手数超柜台 `MaxLimitOrderVolume`（夹具里 IF2506 = 500）。
    enter_ready_with_instrument();  // tick=0.2, MaxLimitOrderVolume=500
    session_->set_trading_rules(risk_snapshot(/*enabled=*/true));
    dztrader::OrderReq req = make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                      dztrader::PositionEffect::Open, /*order_id=*/612);
    req.volume = 501;
    session_->place_order(req);
    flush_persist();

    EXPECT_TRUE(sent_orders().empty());
    const std::vector<std::string> rules = risk_rule_names(read_frames());
    ASSERT_EQ(rules.size(), 1u) << "over-limit volume must produce exactly one risk reject";
    EXPECT_EQ(rules.front(), "max_order_volume");
}

TEST_F(TdPlaceOrderValidationTest, RiskEnabledBlocksConfiguredThresholds) {
    // 三层配置阈值真的接到了拦截路径（#579 建管道、#584 接线）：
    // 配置手数上限 2 → 3 手被拒；配置金额上限 1e6 → 2 手 × 3900 × 300 = 234 万被拒。
    enter_ready_with_instrument();  // volume_multiple=300
    session_->set_trading_rules(risk_snapshot(/*enabled=*/true, /*max_order_volume=*/2));
    dztrader::OrderReq over_volume = make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                              dztrader::PositionEffect::Open, /*order_id=*/613);
    over_volume.volume = 3;
    session_->place_order(over_volume);
    flush_persist();

    EXPECT_TRUE(sent_orders().empty());
    std::vector<std::string> rules = risk_rule_names(read_frames());
    ASSERT_EQ(rules.size(), 1u);
    EXPECT_EQ(rules.front(), "max_order_volume");

    // 换成金额阈值：手数 2（不超上限）但金额 234 万 > 100 万。
    session_->set_trading_rules(
        risk_snapshot(/*enabled=*/true, /*max_order_volume=*/0, /*max_order_value=*/1'000'000.0));
    dztrader::OrderReq over_value = make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                             dztrader::PositionEffect::Open, /*order_id=*/614);
    over_value.volume = 2;
    session_->place_order(over_value);
    flush_persist();

    EXPECT_EQ(sent_orders().size(), 0u)
        << "the configured value limit must block an order whose notional exceeds it";
    rules = risk_rule_names(read_frames());
    ASSERT_EQ(rules.size(), 1u);
    EXPECT_EQ(rules.front(), "max_order_value");
}

TEST_F(TdPlaceOrderValidationTest, RiskDoesNotInterceptVolumeBelowMinOrderVolume) {
    // AC「不拦最小手数」：夹具的 MinLimitOrderVolume = 2，下 1 手不得被风控拒
    // （最小手数是交易所会自己校验的合法委托约束，不是合规文档要求的指令检查项）。
    enter_ready_with_instrument();
    session_->set_trading_rules(risk_snapshot(/*enabled=*/true));
    session_->place_order(make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                   dztrader::PositionEffect::Open, /*order_id=*/615));
    flush_persist();

    ASSERT_EQ(sent_orders().size(), 1u) << "the minimum lot size must not be intercepted locally";
    EXPECT_EQ(sent_orders().front().field.VolumeTotalOriginal, 1);
    EXPECT_TRUE(risk_rule_names(read_frames()).empty());
}

TEST_F(TdPlaceOrderValidationTest, UnconfiguredThresholdsProduceNoRejection) {
    // AC「所有阈值默认 0 = 不检查；未配置时不产生任何拒单」。
    // 风控开着、三层阈值未配置、柜台也不提供最大手数（= 0）→ 巨量委托照常发出。
    session_->on_rsp_qry_instrument(instrument_row_without_volume_limits("IF2506"));
    session_->enter_ready_for_test();
    session_->set_trading_rules(risk_snapshot(/*enabled=*/true));
    dztrader::OrderReq req = make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                      dztrader::PositionEffect::Open, /*order_id=*/616);
    req.volume = 999'999;
    session_->place_order(req);
    flush_persist();

    ASSERT_EQ(sent_orders().size(), 1u)
        << "unconfigured (0) thresholds must not reject anything; mapping defaults to non-zero is "
           "the rollout bug this AC exists to prevent";
    EXPECT_TRUE(risk_rule_names(read_frames()).empty());
}

TEST_F(TdPlaceOrderValidationTest, RiskSwitchTakesEffectOnNextOrderAfterSnapshotReplace) {
    // 开关是拍平结果的一部分：同一会话换一份快照，下一笔下单立即按新有效值判定。
    // （配置变更 → `refit_trading_rules` → `set_trading_rules` 是生产同款路径。）
    enter_ready_with_instrument();
    session_->set_trading_rules(risk_snapshot(/*enabled=*/false));
    dztrader::OrderReq first = make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                        dztrader::PositionEffect::Open, /*order_id=*/617);
    first.volume = 3;
    session_->place_order(first);
    flush_persist();
    ASSERT_EQ(sent_orders().size(), 1u) << "switch off: the first order must go out";
    (void)read_frames();  // 丢弃第一笔的帧，下面只看第二笔产生的帧

    session_->set_trading_rules(risk_snapshot(/*enabled=*/true, /*max_order_volume=*/2));
    dztrader::OrderReq second = make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                         dztrader::PositionEffect::Open, /*order_id=*/618);
    second.volume = 3;
    session_->place_order(second);
    flush_persist();

    EXPECT_EQ(sent_orders().size(), 1u) << "switch on: the over-limit order must be blocked";
    const std::vector<std::string> rules = risk_rule_names(read_frames());
    ASSERT_EQ(rules.size(), 1u);
    EXPECT_EQ(rules.front(), "max_order_volume")
        << "the replacement snapshot's effective switch must apply to the next order";
}

TEST_F(TdPlaceOrderValidationTest, RiskOffKeepsUnknownInstrumentDefense) {
    // AC「风控关闭时正确性防线仍生效」之一：未知合约拒单**不受风控开关控制**（ADR 0070
    // 决策 9 的判据：它们失败是 bug，风控失败是策略）。开关打开时同样先命中这条。
    enter_ready_with_instrument();
    for (bool risk_enabled : {false, true}) {
        session_->set_trading_rules(risk_snapshot(risk_enabled));
        dztrader::OrderReq req = make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                          dztrader::PositionEffect::Open, /*order_id=*/619);
        std::strcpy(req.instrument_id, "AG9999");  // 未装载的合约
        session_->place_order(req);
        flush_persist();

        const auto frames = read_frames();
        EXPECT_TRUE(risk_rule_names(frames).empty())
            << "an unknown instrument is a correctness defense, never a risk rule (risk_enabled="
            << risk_enabled << ")";
        bool saw_unknown = false;
        for (const auto& frame : frames) {
            const shm::FrameView view(frame.get());
            ASSERT_EQ(view.type(), dztrader::FRAME_ORDER_REPORT);
            const auto& rpt = view.payload<dztrader::OrderReport>();
            EXPECT_EQ(rpt.status, dztrader::OrderStatus::Rejected);
            EXPECT_EQ(std::string(rpt.remark).rfind("未知合约: ", 0), 0u)
                << "actual: " << rpt.remark;
            saw_unknown = true;
        }
        EXPECT_TRUE(saw_unknown) << "risk_enabled=" << risk_enabled;
    }
    EXPECT_TRUE(sent_orders().empty());
}

TEST_F(TdPlaceOrderValidationTest, RiskOffKeepsInvalidAutoRulesDefense) {
    // AC「风控关闭时正确性防线仍生效」之二：非法的 AUTO 顺序表由规划层 fail-closed，
    // 与风控开关无关（配置写入期已拒绝这种表；这里注入绕过校验的快照，钉的是运行期防御）。
    // 其余两条（未就绪 / 枚举非法）由 `IdleRejectionReasonIsNotReadyNotRiskRule` 与
    // `UnsupportedPriceTypeIsRejectedLocally` 覆盖——它们都在风控关闭的会话上执行。
    enter_ready_with_instrument();
    TradingRulesLayer global;
    // 「开仓不在末尾」= 非法表（ADR 0069 决策 2 的四条规则之一）。
    global.auto_sequence = std::vector<dztrader::PositionEffect>{
        dztrader::PositionEffect::Open, dztrader::PositionEffect::CloseToday};
    session_->set_trading_rules(std::make_shared<const TradingRulesSnapshot>(
        global, TradingRulesLayerMap{}, TradingRulesLayerMap{}, /*account_risk_enabled=*/false));

    session_->place_order(make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                   dztrader::PositionEffect::Auto, /*order_id=*/620));
    flush_persist();

    EXPECT_TRUE(sent_orders().empty());
    const auto frames = read_frames();
    EXPECT_TRUE(risk_rule_names(frames).empty())
        << "an invalid AUTO table must fail closed, not be a risk reject";
    bool saw_plan_reject = false;
    for (const auto& frame : frames) {
        const shm::FrameView view(frame.get());
        ASSERT_EQ(view.type(), dztrader::FRAME_ORDER_REPORT);
        const auto& rpt = view.payload<dztrader::OrderReport>();
        EXPECT_EQ(rpt.status, dztrader::OrderStatus::Rejected);
        EXPECT_NE(std::string(rpt.remark).find("AUTO 顺序表非法"), std::string::npos)
            << "actual: " << rpt.remark;
        saw_plan_reject = true;
    }
    EXPECT_TRUE(saw_plan_reject);
}

// ============================================================================
// 暂停交易（合规文档 5.5.1 条 / #586 / ADR 0070 决策 7）
//
// AC 的两条关键行为在这里钉住（纯函数层只钉「输入 → 有效值」，见 td_api_pure_test）：
// 1. 暂停后**新报单**被本地拒（错误可读 + 委托确实没发出去，ADR 0070 决策 5 的双重证据）；
// 2. 暂停**不拦撤单** —— 这是刻意的行为差异，也是本票唯一会被误读成缺陷的地方。
//
// 为什么必须在会话级测：`place_order` 的暂停分支在 `is_ready()` 之后、风控之前，纯函数层
// 看不到「假 CTP 后端记录到几次报单」——「暂停时一单都没发出去」只有测试后端能证明。
// ============================================================================

TEST_F(TdPlaceOrderValidationTest, TradingPausedRejectsNewOrderLocally) {
    enter_ready_with_instrument();
    session_->set_trading_paused(true);

    session_->place_order(make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                   dztrader::PositionEffect::Open,
                                   /*order_id=*/601));
    flush_persist();

    // 双重证据之一：委托确实没发出去（假 CTP 后端零报单记录）。只断言有 REJECTED 回报是
    // 恒真的（任何本地早退分支都会产生），因此这一条是核心判据。
    EXPECT_TRUE(sent_orders().empty())
        << "a paused account must not send any order insert to the counter";

    // 双重证据之二：拒单回报可见且原因可读（ADR 0070 决策 5「错误提示及下单失败截图」）。
    const auto frames = read_frames();
    ASSERT_EQ(frames.size(), 1u) << "exactly one reject report, no other frame";
    const shm::FrameView view(frames.front().get());
    ASSERT_EQ(view.type(), dztrader::FRAME_ORDER_REPORT);
    const auto& rpt = view.payload<dztrader::OrderReport>();
    EXPECT_EQ(rpt.status, dztrader::OrderStatus::Rejected);
    EXPECT_EQ(rpt.order_id, 601);
    EXPECT_NE(std::string(rpt.remark).find("暂停"), std::string::npos)
        << "the reject reason must say the account is paused, got: " << rpt.remark;
    // 暂停不是风控拦截：不得写 RISK_REJECT（那是拦截规则的举证面，ADR 0070 决策 8）。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::Rejected));
}

TEST_F(TdPlaceOrderValidationTest, TradingPausedDoesNotBlockCancel) {
    // **本票唯一最容易被误读成缺陷的行为**（ADR 0070 决策 7）：暂停只拦报单、不拦撤单。
    // 理由：暂停的目的是应急处置，而应急时往往更需要撤单来降低敞口——一起拦掉会在最需要
    // 降风险的时刻堵死唯一手段。
    //
    // 判据：暂停后先下一单（被拒），再对一笔**已发出**的委托撤单，撤单必须仍然发出去。
    // 为了让「已发出的委托」存在，先在未暂停时下一单，再暂停，再撤。
    enter_ready_with_instrument();
    session_->place_order(make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                   dztrader::PositionEffect::Open,
                                   /*order_id=*/602));
    flush_persist();
    ASSERT_EQ(sent_orders().size(), 1u) << "the first order must go out before pausing";

    session_->set_trading_paused(true);
    ASSERT_TRUE(session_->trading_paused());

    // 暂停状态下的新报单：被拒（与上一个用例同判据，这里只是建立前提）。
    session_->place_order(make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                   dztrader::PositionEffect::Open,
                                   /*order_id=*/603));
    flush_persist();
    EXPECT_EQ(sent_orders().size(), 1u) << "the paused order must not be sent";

    // 撤单：必须发出。`cancel_order` 刻意不看 `trading_paused_`（实现处的注释说明了理由）。
    //
    // 两处准备缺一不可（缺任一处这条用例会退化成「撤单本来就失败」的假绿）：
    // 1. **撤单定位上下文**：`place_order` 只登记 `order_ref` / `exchange_id` /
    //    `instrument_id` + 本会话的 front/session。本夹具不跑登录响应，front/session 恒 0，
    //    且没有柜台回报带来 `order_sys_id` → 方式 A 与方式 B 都不可用，撤单会以
    //    「no_usable_locator」本地失败。用生产同款注入口补一条方式 B 的完整定位
    //    （`td_cancel_order_test` 也是这么造的）。
    // 2. **假 CTP 后端记录**：夹具经 TestHarness 构造工厂注入假 CTP 库，撤单经生产
    //    `api_->ReqOrderAction` 到达假后端并被记录（不再是「执行环境缺失」）。
    session_->seed_cancel_context_for_test(
        /*order_id=*/602, CancelContext{.order_ref = "000000000001",
                                        .exchange_id = "CFFEX",
                                        .instrument_id = "IF2506",
                                        .front_id = 11,
                                        .session_id = 22});
    const std::size_t cancels_before = backend().cancel_requests.size();
    const CancelOutcome outcome = session_->cancel_order(602);
    EXPECT_EQ(outcome, CancelOutcome::AllSent)
        << "cancel must still go out while trading is paused";
    EXPECT_EQ(backend().cancel_requests.size(), cancels_before + 1u)
        << "the cancel request must actually reach the send point";
}

TEST_F(TdPlaceOrderValidationTest, TradingResumeAllowsOrderAgain) {
    // 暂停是可逆的（「盘中可改」的另一半）：恢复后下一笔立即生效，不需要重登。
    enter_ready_with_instrument();
    session_->set_trading_paused(true);
    session_->place_order(make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                   dztrader::PositionEffect::Open,
                                   /*order_id=*/604));
    flush_persist();
    EXPECT_TRUE(sent_orders().empty());

    session_->set_trading_paused(false);
    session_->place_order(make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                   dztrader::PositionEffect::Open,
                                   /*order_id=*/605));
    flush_persist();
    ASSERT_EQ(sent_orders().size(), 1u) << "orders must go out again after resuming";
}

TEST_F(TdPlaceOrderValidationTest, SessionStartsUnpausedAndOnlyRejectsAfterPausing) {
    // 会话成员的默认值是 false（未暂停），与 `AccountConfig::trading_paused` 的默认一致。
    //
    // 这条用例钉住的是「默认不误伤」：若默认改成 true，任何漏下发配置的路径都会让账户登进来
    // 就拒单——显眼但会掩盖真正的接线缺陷（每个夹具也得先清一次才能下单，那会让「这个用例
    // 是否关心暂停」变得不可读）。**fail-closed 的保护在配置层**：`effective_trading_paused`
    // 对「配置里找不到该账户」返回暂停，见 td_api_pure_test。
    ASSERT_FALSE(session_->trading_paused());
    enter_ready_with_instrument();
    session_->place_order(make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                   dztrader::PositionEffect::Open,
                                   /*order_id=*/606));
    flush_persist();
    ASSERT_EQ(sent_orders().size(), 1u) << "an unpaused session must send normally";

    // 显式暂停后才拒（与 TradingPausedRejectsNewOrderLocally 同判据，此处只需确认状态切换生效）。
    session_->set_trading_paused(true);
    session_->place_order(make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                   dztrader::PositionEffect::Open,
                                   /*order_id=*/607));
    flush_persist();
    EXPECT_EQ(sent_orders().size(), 1u) << "the paused order must not be sent";
}

// ============================================================================
// #580/#581: AUTO 从配置到回报的完整路径（单 leg 与多 leg 都在这里）
//
// 与纯函数层的分工：`td_order_plan_test` 钉「按顺序表该拆出什么」（含默认顺序、塌缩、边界）；
// 这里钉**穿过真实会话**的四件事：AUTO 不再被拒、报文开平标志来自顺序表、策略只看到一条
// `ORDER_REPORT` 且 `position_effect` 保留 AUTO、父单量口径（`volume` 原值 / `volume_traded`
// 是 Σ leg 成交）。
// ============================================================================

namespace {

/// 构造一份带 AUTO 顺序表（以及可选风控阈值）的规则快照。
/// 顺序表走全局层；产品类型/今昨能力由合约表（`instrument_row`）提供。
std::shared_ptr<const TradingRulesSnapshot> snapshot_with_auto_sequence(
    std::initializer_list<dztrader::PositionEffect> effects,
    std::int32_t global_max_volume = 0,
    bool risk_enabled = false) {
    TradingRulesLayer global;
    global.max_order_volume = global_max_volume;
    global.auto_sequence = std::vector<dztrader::PositionEffect>(effects);
    return std::make_shared<const TradingRulesSnapshot>(global, TradingRulesLayerMap{},
                                                        TradingRulesLayerMap{},
                                                        /*account_risk_enabled=*/risk_enabled);
}

}  // namespace

TEST_F(TdPlaceOrderValidationTest, AutoOrderIsNoLongerRejectedAndSendsOneLeg) {
    // AC1：策略发 AUTO 不再收到「AUTO 开平未实现」。判据不能只看「没有 Rejected 帧」——
    // 必须同时断言假 CTP 后端真的记录到报单（否则「什么也没发生」也会通过）。
    enter_ready_with_instrument();  // CFFEX + IF2506：非今昨拆分合约
    session_->set_trading_rules(snapshot_with_auto_sequence(
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
         dztrader::PositionEffect::Open}));

    const dztrader::OrderReq req = make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                            dztrader::PositionEffect::Auto, /*order_id=*/701);
    session_->place_order(req);
    flush_persist();

    ASSERT_EQ(sent_orders().size(), 1u) << "an AUTO order must reach the counter";
    // 非今昨拆分合约 + **无持仓** → 塌缩后平仓档没有可平量，量全落到表尾开仓，因此报文开平
    // 唯一确定是 `Open`。断言唯一值而不是 `Open || Close` 析取：后者对「塌缩路径把
    // CloseToday/CloseYesterday 漏了出来」这类回归无判别力（review #580 finding 7）。
    EXPECT_EQ(sent_orders().front().field.CombOffsetFlag[0], THOST_FTDC_OF_Open)
        << "flat position + non-split instrument must resolve to a single Open leg";
    // 不得同时写一条拒单回报。
    for (const auto& frame : read_frames()) {
        const shm::FrameView view(frame.get());
        if (view.type() == dztrader::FRAME_ORDER_REPORT) {
            EXPECT_NE(view.payload<dztrader::OrderReport>().status, dztrader::OrderStatus::Rejected)
                << "an AUTO order must not be rejected locally any more";
        }
    }
}

TEST_F(TdPlaceOrderValidationTest, AutoClosesPositionOnNonSplitInstrumentAsPlainClose) {
    // AC3 之一：非 SHFE 塌缩 → leg 开平是 `Close`（ADR 0069 决策 7）。
    // 持仓 5 手（今 2 昨 3），卖 5 手 AUTO → 只需一笔平仓。
    enter_ready_with_instrument();  // IF2506 / CFFEX
    session_->set_trading_rules(snapshot_with_auto_sequence(
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
         dztrader::PositionEffect::Open}));
    // 建持仓基准（多头 5：今 2 昨 3）。
    session_->on_rsp_qry_investor_position(
        position_row("IF2506", 5, 3, 5.0 * 300.0 * 3900.0, THOST_FTDC_PD_Long, /*is_last=*/true));
    flush_persist();

    dztrader::OrderReq req = make_req(dztrader::PriceType::Limit, dztrader::Direction::Short,
                                      dztrader::PositionEffect::Auto, /*order_id=*/702);
    req.volume = 5;
    session_->place_order(req);
    flush_persist();

    ASSERT_EQ(sent_orders().size(), 1u) << "sufficient position on a split-less instrument = 1 leg";
    EXPECT_EQ(sent_orders().front().field.CombOffsetFlag[0], THOST_FTDC_OF_Close)
        << "collapsed sequence must emit a plain Close";
    EXPECT_EQ(sent_orders().front().field.VolumeTotalOriginal, 5);
}

TEST_F(TdPlaceOrderValidationTest, AutoClosesYesterdayFirstOnShfeWithDefaultSequence) {
    // AC3 之二：SHFE 上默认顺序 `[平昨, 平今, 开仓]` → 昨仓足够时 leg 是 `CloseYesterday`。
    // 这条同时钉住「默认值与交易所『先开先平』方向一致」（ADR 0069 决策 4）——把默认条
    // 改成先平今的实现会让它红。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->set_trading_rules(snapshot_with_auto_sequence(
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
         dztrader::PositionEffect::Open}));
    session_->on_rsp_qry_investor_position(position_row("rb2701", 5, 5, 5.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();

    dztrader::OrderReq req{};
    std::strcpy(req.strategy_id, "strat1");
    std::strcpy(req.account_id, "acc1");
    std::strcpy(req.instrument_id, "rb2701");
    req.order_id = 704;
    req.price = 3500.0;
    req.volume = 3;
    req.direction = dztrader::Direction::Short;
    req.price_type = dztrader::PriceType::Limit;
    req.position_effect = dztrader::PositionEffect::Auto;
    session_->place_order(req);
    flush_persist();

    ASSERT_EQ(sent_orders().size(), 1u);
    EXPECT_EQ(sent_orders().front().field.CombOffsetFlag[0], THOST_FTDC_OF_CloseYesterday)
        << "the factory default sequence must consume yesterday first";
    EXPECT_EQ(sent_orders().front().field.VolumeTotalOriginal, 3);
}

TEST_F(TdPlaceOrderValidationTest, AutoDefaultsToFactorySequenceWhenNothingConfigured) {
    // AC2：三层都没配顺序表时，出厂默认 `[平昨, 平今, 开仓]` 必须生效。
    // 判据：不调用 set_trading_rules（= 会话无规则快照 → 规划层 fail-closed 拒单）会红，
    // 用一份**只填风控阈值、顺序表为空**的快照则会走拍平默认值。这里走后者：拍平层
    // （#579 的 `resolve`）在没有配置时填入厂默认，规划层读到的是那份。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    {
        // 全局层空 → 拍平给出厂默认。
        TradingRulesLayer global;
        session_->set_trading_rules(std::make_shared<const TradingRulesSnapshot>(
            global, TradingRulesLayerMap{}, TradingRulesLayerMap{},
            /*account_risk_enabled=*/false));
    }
    session_->on_rsp_qry_investor_position(position_row("rb2701", 5, 5, 5.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();

    dztrader::OrderReq req{};
    std::strcpy(req.strategy_id, "strat1");
    std::strcpy(req.account_id, "acc1");
    std::strcpy(req.instrument_id, "rb2701");
    req.order_id = 705;
    req.price = 3500.0;
    req.volume = 2;
    req.direction = dztrader::Direction::Short;
    req.price_type = dztrader::PriceType::Limit;
    req.position_effect = dztrader::PositionEffect::Auto;
    session_->place_order(req);
    flush_persist();

    ASSERT_EQ(sent_orders().size(), 1u) << "the factory default sequence must make AUTO work";
    EXPECT_EQ(sent_orders().front().field.CombOffsetFlag[0], THOST_FTDC_OF_CloseYesterday)
        << "the factory default is [CloseYesterday, CloseToday, Open]";
}

TEST_F(TdPlaceOrderValidationTest, AutoOrderReportKeepsParentOrderIdAndAutoEffect) {
    // AC4/AC5：策略侧只看到**一条** ORDER_REPORT，`order_id` 是父单 id，
    // 且 `position_effect` 对外保留用户传入的 AUTO（不回填成实际 leg 的开平，ADR 0069
    // Consequences）。判据用 SHM 帧 + 落库两路（契约字段，不是内部成员）。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->set_trading_rules(snapshot_with_auto_sequence(
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
         dztrader::PositionEffect::Open}));
    session_->on_rsp_qry_investor_position(position_row("rb2701", 5, 5, 5.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();

    dztrader::OrderReq req{};
    std::strcpy(req.strategy_id, "strat1");
    std::strcpy(req.account_id, "acc1");
    std::strcpy(req.instrument_id, "rb2701");
    req.order_id = 706;
    req.price = 3500.0;
    req.volume = 3;
    req.direction = dztrader::Direction::Short;
    req.price_type = dztrader::PriceType::Limit;
    req.position_effect = dztrader::PositionEffect::Auto;
    session_->place_order(req);
    // 柜台回报按 leg 的 OrderRef 回来（真实回报链，不是伪造）：状态推到部分成交。
    ASSERT_EQ(sent_orders().size(), 1u);
    OnRtnOrderField rpt = order_report_for(sent_orders().front().field, "    900706");
    rpt.order.OrderStatus = THOST_FTDC_OST_PartTradedQueueing;
    rpt.order.VolumeTraded = 1;
    session_->on_rtn_order(rpt);
    // #581：ORDER_REPORT 走轮末合并队列（ADR 0067 决策 8），生产由 `TdApi::run` 每批事件后
    // flush；本夹具不跑 run 循环，必须显式走到同一个收口点，否则读到的是「零帧」。
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    // ① SHM 帧：只有一条 ORDER_REPORT，order_id = 父单，position_effect = AUTO。
    int report_count = 0;
    for (const auto& frame : read_frames()) {
        const shm::FrameView view(frame.get());
        if (view.type() != dztrader::FRAME_ORDER_REPORT) {
            continue;  // 持仓基准查询会同时写 POSITION_INFO 帧，与本 AC 无关
        }
        const auto& payload = view.payload<dztrader::OrderReport>();
        ++report_count;
        EXPECT_EQ(payload.order_id, req.order_id) << "the strategy must see the parent order id";
        EXPECT_EQ(payload.position_effect, dztrader::PositionEffect::Auto)
            << "the parent keeps the caller's AUTO; the leg effect is td-internal (ADR 0069)";
        EXPECT_EQ(payload.volume, 3) << "parent volume is the original order volume";
        // AC6 的另一半：`volume_traded` 是 Σ leg 成交。单 leg 下它等于该 leg 的成交量，
        // 断言它就把「父单量口径」钉完整——只断言 volume 会让「volume_traded 被写成父单量」
        // 或「恒 0」这两类回归漏网（review #580 finding 8）。
        EXPECT_EQ(payload.volume_traded, 1) << "parent volume_traded is the sum of leg fills";
    }
    EXPECT_EQ(report_count, 1)
        << "a single-leg AUTO order must surface as exactly one ORDER_REPORT";

    // ② 落库：一条父单行，position_effect 保留 AUTO。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT order_id FROM orders"), req.order_id);
    EXPECT_EQ(scalar_int("SELECT position_effect FROM orders"),
              static_cast<int>(dztrader::PositionEffect::Auto))
        << "the persisted parent row must keep AUTO, not the resolved leg effect";
    EXPECT_EQ(scalar_int("SELECT volume FROM orders"), 3);
}

TEST_F(TdPlaceOrderValidationTest, AutoRejectsWhenRulesNeverInjected) {
    // 反向用例：#580 换掉硬拒之后，「规则快照没注入」不能被当成「用某个默认顺序」静默跑。
    // 会话未调用 set_trading_rules → `InstrumentBrief::resolved_rules == nullptr` → 规划层
    // 按空顺序表 fail-closed（`InvalidRules`），报文一笔都不发。
    enter_ready_with_instrument();
    session_->place_order(make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                   dztrader::PositionEffect::Auto, /*order_id=*/707));
    flush_persist();

    EXPECT_TRUE(sent_orders().empty()) << "without flattened rules AUTO must fail closed";
    const auto frames = read_frames();
    ASSERT_FALSE(frames.empty());
    const shm::FrameView view(frames.front().get());
    ASSERT_EQ(view.type(), dztrader::FRAME_ORDER_REPORT);
    EXPECT_EQ(view.payload<dztrader::OrderReport>().status, dztrader::OrderStatus::Rejected);
    EXPECT_NE(std::string(view.payload<dztrader::OrderReport>().remark).find("AUTO 顺序表非法"),
              std::string::npos);
}

TEST_F(TdPlaceOrderValidationTest, AutoSendsEveryLegOfAMultiLegPlan) {
    // #581（替代 #580 的「多 leg 一律拒单」边界）：需要补开仓的情形必须**整笔发出去**，
    // 且每个 leg 的 `CombOffsetFlag` / 量都按顺序表解析结果逐笔不同。
    // 判据在报文层（假 CTP 后端记录的 `CThostFtdcInputOrderField`），不是读规划结果。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    // 会话级 FrontID/SessionID（方式 B 撤单定位）：生产由登录响应写入，本夹具没有柜台。
    // 不注入的话「刚提交、回报未到就撤单」只能走不到方式 B，多 leg 撤单的会话内路径不可测。
    session_->set_session_ids_for_test(/*front_id=*/5, /*session_id=*/1234);
    session_->set_trading_rules(snapshot_with_auto_sequence(
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
         dztrader::PositionEffect::Open}));
    // 昨仓 2、今仓 0，卖 5 → 平昨 2 + 开 3（2 leg）。
    session_->on_rsp_qry_investor_position(position_row("rb2701", 2, 2, 2.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();

    dztrader::OrderReq req{};
    std::strcpy(req.strategy_id, "strat1");
    std::strcpy(req.account_id, "acc1");
    std::strcpy(req.instrument_id, "rb2701");
    req.order_id = 708;
    req.price = 3500.0;
    req.volume = 5;
    req.direction = dztrader::Direction::Short;
    req.price_type = dztrader::PriceType::Limit;
    req.position_effect = dztrader::PositionEffect::Auto;
    session_->place_order(req);
    flush_persist();

    // ① 两笔真的发到了柜台，且每笔的 order_ref 独立递增（ADR 0067 决策 3：CTP 要求唯一）。
    ASSERT_EQ(sent_orders().size(), 2u)
        << "a plan with two legs must send both, never only the first";
    EXPECT_NE(std::string(sent_orders()[0].field.OrderRef),
              std::string(sent_orders()[1].field.OrderRef))
        << "each leg needs its own OrderRef";
    EXPECT_NE(sent_orders()[0].request_id, sent_orders()[1].request_id)
        << "each leg needs its own RequestID";

    // ② 开平与量按顺序表：平昨 2 + 开 3（表尾开仓接住剩余量）。
    EXPECT_EQ(sent_orders()[0].field.CombOffsetFlag[0], THOST_FTDC_OF_CloseYesterday);
    EXPECT_EQ(sent_orders()[0].field.VolumeTotalOriginal, 2);
    EXPECT_EQ(sent_orders()[1].field.CombOffsetFlag[0], THOST_FTDC_OF_Open);
    EXPECT_EQ(sent_orders()[1].field.VolumeTotalOriginal, 3);

    // ②-b **刚提交、回报未到就撤单**（#583）：父单的 2 条 leg 各发一次撤单请求。
    // 这一层钉的是 `place_order()` 真的按 leg 登记了定位上下文 —— 旧单槽实现下第 2 条 leg
    // 会覆盖第 1 条，这里只会发出 1 条请求。（纯层「N 条互不覆盖」见
    // td_account_session_pure_test。）
    const std::size_t cancels_before = backend().cancel_requests.size();
    EXPECT_EQ(CancelOutcome::AllSent, session_->cancel_order(req.order_id));
    ASSERT_EQ(backend().cancel_requests.size(), cancels_before + 2u)
        << "cancelling the parent must reach every leg registered by place_order";
    EXPECT_NE(std::string(backend().cancel_requests[cancels_before].field.OrderRef),
              std::string(backend().cancel_requests[cancels_before + 1].field.OrderRef))
        << "each cancel request locates its own leg (distinct OrderRef, method B)";

    // ③ 两条 leg 回报到达后，策略侧仍然只看到**一条**父单行（不是两行）。
    // 「已发出、未回报」的委托**不**入 `orders`：落库由回报驱动（#582 的本地预冻结只写
    // 内存里的活动委托表，不落库），因此这里必须先把两条 leg 的回报喂进来。
    for (std::size_t i = 0; i < sent_orders().size(); ++i) {
        session_->on_rtn_order(order_report_for(sent_orders()[i].field));
    }
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1)
        << "two counter legs must still collapse into one parent row";
    EXPECT_EQ(scalar_int("SELECT volume FROM orders"), 5)
        << "the parent row keeps the original order volume, not a single leg's";
    // 只推一帧（ADR 0067 决策 8：同一父单的多条 leg 变化在一个处理轮次内合并）。
    // 帧数断言在 `AutoOrderReportKeepsParentOrderIdAndAutoEffect` 之外单列，因为本用例的
    // 重点是「两条 leg 合并成一条父单行」；这里同一轮喂两条 leg，正好是合并的正例。
    int order_frames = 0;
    for (const auto& frame : read_frames()) {
        if (shm::FrameView(frame.get()).type() == dztrader::FRAME_ORDER_REPORT) {
            ++order_frames;
        }
    }
    EXPECT_EQ(order_frames, 1)
        << "both legs of one parent changing within a single processing round must push one frame";

    // ④ 全部 leg 的柜台身份落 `orders.ext.legs`（#583 / ADR 0067 决策 4）：
    // 重启后登录日装载靠它逐 leg 重建撤单定位与重放识别，缺一条就撤不到、还会被当外部单。
    EXPECT_EQ(scalar_int("SELECT json_array_length(json_extract(ext, '$.legs')) FROM orders"), 2)
        << "a two-leg parent must persist both leg identities";
    EXPECT_EQ(scalar_int("SELECT COUNT(DISTINCT json_extract(value, '$.order_ref'))"
                         " FROM orders, json_each(orders.ext, '$.legs')"),
              2)
        << "each leg needs its own OrderRef in the array";
}

TEST_F(TdPlaceOrderValidationTest, AggregateRowCarriesMainLegCoordinatesAndOrderTime) {
    // **回归用例**（双轴审查独立命中的 BLOCKING）：父单聚合行必须带走主 leg 的柜台坐标与
    // 报单时间，否则三条链路静默退化：
    // - `orders.ext.order_ref` 为空 → 重启后 `rebuild_order_mappings` 恢复不了映射 → CTP 重放
    //   这些单会被当成**外部单**生成新 `order_id`（#553 修过的缺陷回退），且撤单无定位字段；
    // - `base.time` 恒 0 → 委托列表的 `sort_key` 锚点全相同（退化成按 `order_id` 排），
    //   REST/WS 里显示 00:00:00（契约 rest §2.9.3 规定 `time` 是报单时间）。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->set_trading_rules(snapshot_with_auto_sequence(
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
         dztrader::PositionEffect::Open}));
    session_->on_rsp_qry_investor_position(position_row("rb2701", 5, 5, 5.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();

    dztrader::OrderReq req{};
    std::strcpy(req.strategy_id, "strat1");
    std::strcpy(req.account_id, "acc1");
    std::strcpy(req.instrument_id, "rb2701");
    req.order_id = 714;
    req.price = 3500.0;
    req.volume = 3;
    req.direction = dztrader::Direction::Short;
    req.price_type = dztrader::PriceType::Limit;
    req.position_effect = dztrader::PositionEffect::Auto;
    session_->place_order(req);
    ASSERT_EQ(sent_orders().size(), 1u);

    OnRtnOrderField rpt = order_report_for(sent_orders().front().field, "    900714");
    session_->on_rtn_order(rpt);
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    // ① 主 leg 的 OrderRef 落到 `orders.ext.order_ref`（重启后重建映射与撤单定位的唯一来源）。
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.order_ref') FROM orders"),
              std::string(sent_orders().front().field.OrderRef));
    // ② OrderSysID 同（撤单方式 A 与会话无关，是重启后仍可撤的依据）。
    EXPECT_EQ(scalar_text("SELECT json_extract(ext, '$.order_sys_id') FROM orders"), "    900714");
    // ②-b 单 leg 父单不写 `legs` 数组（#583）：单值键已完整表达该 leg，数组是纯冗余；
    // 读端（登录日装载）对无数组的行有单值键回落路径。
    EXPECT_EQ(scalar_text("SELECT COALESCE(json_type(ext, '$.legs'), 'null') FROM orders"), "null");
    // ③ 报单时间来自柜台回报的 InsertTime（09:30:45 = 34245 秒），不是 0。
    EXPECT_EQ(scalar_int("SELECT time FROM orders"), 34245);
    // ④ 行上的 seq 与帧的 seq 相同（契约 td-data-sync §2：同一事件帧与 DB 行同 seq）。
    //    这里用「帧 seq == DB seq」直接钉住，而不是各自独立断言非零。
    int64_t frame_seq = 0;
    for (const auto& frame : read_frames()) {
        if (shm::FrameView(frame.get()).type() == dztrader::FRAME_ORDER_REPORT) {
            frame_seq = static_cast<int64_t>(
                shm::FrameView(frame.get()).payload<dztrader::OrderReport>().seq);
        }
    }
    ASSERT_NE(frame_seq, 0) << "the parent report must have been pushed";
    EXPECT_EQ(scalar_int("SELECT seq FROM orders"), frame_seq)
        << "the shm frame seq and the persisted row seq must be the same value";
}

TEST_F(TdPlaceOrderValidationTest, CounterRejectedLegKeepsErrorIdOnAggregateRow) {
    // **回归用例**（双轴审查命中的 SHOULD FIX）：柜台拒单改走父单聚合后，`error_id` /
    // `error_msg` 必须仍落到 `orders.ext`（契约 rest §2.9.12：这是前端区分本地拒单与柜台
    // 拒单、以及事后归因的**唯一**持久化载体）。改前直接 persist leg 行时是有值的。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->set_trading_rules(snapshot_with_auto_sequence({dztrader::PositionEffect::Open}));
    session_->on_rsp_qry_investor_position(position_row("rb2701", 0, 0, 0.0, THOST_FTDC_PD_Long,
                                                        /*is_last=*/true, /*exchange_id=*/"SHFE"));
    flush_persist();

    dztrader::OrderReq req{};
    std::strcpy(req.strategy_id, "strat1");
    std::strcpy(req.account_id, "acc1");
    std::strcpy(req.instrument_id, "rb2701");
    req.order_id = 715;
    req.price = 3500.0;
    req.volume = 1;
    req.direction = dztrader::Direction::Long;
    req.price_type = dztrader::PriceType::Limit;
    req.position_effect = dztrader::PositionEffect::Auto;
    session_->place_order(req);
    ASSERT_EQ(sent_orders().size(), 1u);

    // 柜台同步拒单（OnRspOrderInsert 路径）。
    OnRspOrderInsertField f{};
    f.input_order = sent_orders().front().field;
    CThostFtdcRspInfoField info{};
    info.ErrorID = 30;
    std::strcpy(info.ErrorMsg, "close today position insufficient");
    f.rsp_info = info;
    f.account_id = "acc1";
    session_->on_rsp_order_insert(f);
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::Rejected));
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.error_id') FROM orders"), 30)
        << "the counter's error id must survive the parent aggregation";
    EXPECT_NE(
        scalar_text("SELECT json_extract(ext, '$.error_msg') FROM orders").find("insufficient"),
        std::string::npos)
        << "the counter's error message must survive the parent aggregation";
    EXPECT_NE(scalar_text("SELECT remark FROM orders").find("insufficient"), std::string::npos)
        << "the reject reason must be visible in remark too";
}

TEST_F(TdPlaceOrderValidationTest, MarketAutoOrderSendsEveryLegAsMarket) {
    // 票面 AC5 的**报文层**判据：市价 AUTO 单拆出的每一笔 leg 都必须真的是市价单。
    // 规划层不携带 `price_type`（由发单层透传原请求），因此「每笔都是市价」只能在
    // 假 CTP 后端记录的 `CThostFtdcInputOrderField.OrderPriceType` 上断言——
    // 规划测试自己在注释里也把这条判据指到这里。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->set_trading_rules(snapshot_with_auto_sequence(
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
         dztrader::PositionEffect::Open}));
    // 今 2 昨 3、卖 10 → 3 个 leg。
    session_->on_rsp_qry_investor_position(position_row("rb2701", 5, 3, 5.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();

    dztrader::OrderReq req{};
    std::strcpy(req.strategy_id, "strat1");
    std::strcpy(req.account_id, "acc1");
    std::strcpy(req.instrument_id, "rb2701");
    req.order_id = 713;
    req.price = 0.0;  // 市价单不带价
    req.volume = 10;
    req.direction = dztrader::Direction::Short;
    req.price_type = dztrader::PriceType::Market;
    req.position_effect = dztrader::PositionEffect::Auto;
    session_->place_order(req);
    flush_persist();

    ASSERT_EQ(sent_orders().size(), 3u) << "a market AUTO order is split by the same rules";
    // 每一笔都是市价（`AnyPrice` 是 `to_input_order_field` 对 `dztrader::PriceType::Market`
    // 的映射结果）。
    for (std::size_t i = 0; i < sent_orders().size(); ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(sent_orders()[i].field.OrderPriceType, THOST_FTDC_OPT_AnyPrice)
            << "every leg of a market AUTO order must itself be a market order";
    }
    // 开平仍按顺序表拆（市价不改变拆单规则，ADR 0069 决策 10）：前两笔平、末笔开。
    EXPECT_EQ(sent_orders()[0].field.CombOffsetFlag[0], THOST_FTDC_OF_CloseYesterday);
    EXPECT_EQ(sent_orders()[1].field.CombOffsetFlag[0], THOST_FTDC_OF_CloseToday);
    EXPECT_EQ(sent_orders()[2].field.CombOffsetFlag[0], THOST_FTDC_OF_Open)
        << "the trailing leg is the open remainder";
}

TEST_F(TdPlaceOrderValidationTest, MiddleLegSendFailureDropsEveryUnsentPlannedLeg) {
    // **off-by-one 的判据**：3 leg 里第 2 条失败 → 第 1 条已发出、第 3 条不再发送。
    // 第 3 条的计划槽必须被移除（否则父单聚合永远等一个不会到达的 leg，冻结永不释放）。
    // 这里让第 1 leg 全成、第 2/3 都没发出去 → 父单应按 **Σ leg 委托量 = 3（只有第 1 leg）**
    // 判 `ALL_TRADED`；若第 3 条的计划槽没被移除，Σ = 8 而 Σ成交 = 3 → 错判成
    // `PART_TRADED_CANCELLED`。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->set_account_display_name("测试账户");
    session_->set_trading_rules(snapshot_with_auto_sequence(
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
         dztrader::PositionEffect::Open}));
    // 今 2 昨 3、卖 10 → 平昨 3 + 平今 2 + 开 5（3 leg）。
    session_->on_rsp_qry_investor_position(position_row("rb2701", 5, 3, 5.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();

    // 第 1 条成功、第 2 条失败（第 3 条根本不会被尝试）。假 CTP 后端按 FIFO 取返回码。
    backend().order_insert_return_codes = {0, -1};

    dztrader::OrderReq req{};
    std::strcpy(req.strategy_id, "strat1");
    std::strcpy(req.account_id, "acc1");
    std::strcpy(req.instrument_id, "rb2701");
    req.order_id = 712;
    req.price = 3500.0;
    req.volume = 10;
    req.direction = dztrader::Direction::Short;
    req.price_type = dztrader::PriceType::Limit;
    req.position_effect = dztrader::PositionEffect::Auto;
    notifications_.clear();
    session_->place_order(req);
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    EXPECT_EQ(sent_orders().size(), 2u) << "the third leg must not be attempted after a failure";
    for (const auto& frame : read_frames()) {
        const shm::FrameView view(frame.get());
        if (view.type() != dztrader::FRAME_ORDER_REPORT) {
            continue;
        }
        EXPECT_NE(view.payload<dztrader::OrderReport>().status, dztrader::OrderStatus::Rejected)
            << "a partially sent parent must not be reported as rejected wholesale";
    }

    // 唯一发出去的 leg 全成 → 父单全部成交（Σ leg 委托量只剩它）。
    OnRtnOrderField rpt = order_report_for(sent_orders().front().field);
    rpt.order.OrderStatus = THOST_FTDC_OST_AllTraded;
    rpt.order.VolumeTraded = 3;
    session_->on_rtn_order(rpt);
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::AllTraded))
        << "unsent legs must be dropped from the planned set, or the parent never reaches "
           "all-traded";
    EXPECT_EQ(scalar_int("SELECT volume FROM orders"), 10)
        << "parent volume stays the original order volume";
    EXPECT_EQ(scalar_int("SELECT volume_traded FROM orders"), 3) << "Σ leg fills";

    // #1310 / ADR 0098：部分 leg 发送失败补齐 NOTIFY_UI（popup=true），正文带失败 leg 的
    // 订单引用与「已发出 / 计划」计数；仍不推整笔拒单帧（上面的既有断言继续钉住）。
    const std::string failed_ref = std::to_string(std::stoi(sent_orders()[1].field.OrderRef));
    expect_single_warn_notification(
        /*expected_popup=*/true,
        {"下单失败", "测试账户", "acc1", "合约 rb2701", "订单号 712", "订单引用 " + failed_ref,
         "部分委托发送失败", "已发出 1 笔 / 计划 3 笔", "接口返回 -1"});
}

TEST_F(TdPlaceOrderValidationTest, ThreeLegPlanSharesOneParentOrderId) {
    // **票面 AC3 后半句**：「3 个 leg，父单唯一 id」。三个 leg 在柜台上是三条独立委托
    // （各自 OrderRef / RequestID），但映射到同一个 `order_id`，策略侧只看得到一条。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->set_trading_rules(snapshot_with_auto_sequence(
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
         dztrader::PositionEffect::Open}));
    // 今 2 昨 3、卖 10 → 平昨 3 + 平今 2 + 开 5。
    session_->on_rsp_qry_investor_position(position_row("rb2701", 5, 3, 5.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();

    dztrader::OrderReq req{};
    std::strcpy(req.strategy_id, "strat1");
    std::strcpy(req.account_id, "acc1");
    std::strcpy(req.instrument_id, "rb2701");
    req.order_id = 711;
    req.price = 3500.0;
    req.volume = 10;
    req.direction = dztrader::Direction::Short;
    req.price_type = dztrader::PriceType::Limit;
    req.position_effect = dztrader::PositionEffect::Auto;
    session_->place_order(req);
    flush_persist();

    ASSERT_EQ(sent_orders().size(), 3u) << "three legs must all be sent";
    // 报文层：开平与量按 `[平昨, 平今, 开仓]`，OrderRef 各不相同。
    const std::array<std::pair<char, int>, 3> expected = {{
        {THOST_FTDC_OF_CloseYesterday, 3},
        {THOST_FTDC_OF_CloseToday, 2},
        {THOST_FTDC_OF_Open, 5},
    }};
    std::set<std::string> refs;
    for (std::size_t i = 0; i < 3; ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(sent_orders()[i].field.CombOffsetFlag[0], expected[i].first);
        EXPECT_EQ(sent_orders()[i].field.VolumeTotalOriginal, expected[i].second);
        refs.insert(sent_orders()[i].field.OrderRef);
    }
    EXPECT_EQ(refs.size(), 3u) << "each leg needs its own OrderRef";

    // 策略可见面：三条 leg 的回报全部聚合到**同一个**父单 id。
    for (std::size_t i = 0; i < sent_orders().size(); ++i) {
        OnRtnOrderField rpt = order_report_for(sent_orders()[i].field);
        rpt.order.OrderStatus = THOST_FTDC_OST_AllTraded;
        rpt.order.VolumeTraded = expected[i].second;
        session_->on_rtn_order(rpt);
    }
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1)
        << "three counter legs must collapse into exactly one parent row";
    EXPECT_EQ(scalar_int("SELECT order_id FROM orders"), req.order_id);
    EXPECT_EQ(scalar_int("SELECT volume FROM orders"), 10) << "parent volume is the original order";
    EXPECT_EQ(scalar_int("SELECT volume_traded FROM orders"), 10) << "Σ leg fills";
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::AllTraded));

    // 只推一帧（ADR 0067 决策 8）：三条 leg 在同一处理轮次内全部聚合完成。
    int order_frames = 0;
    for (const auto& frame : read_frames()) {
        if (shm::FrameView(frame.get()).type() == dztrader::FRAME_ORDER_REPORT) {
            ++order_frames;
        }
    }
    EXPECT_EQ(order_frames, 1)
        << "three legs of one parent in one processing round must push exactly one frame";
}

TEST_F(TdPlaceOrderValidationTest, PartialLegSendFailureDoesNotRejectTheWholeParent) {
    // **多 leg 的失败面**（#581）：第 2 条 leg 发送失败时，第 1 条已经真实发到柜台。
    // 整笔写 `REJECTED` 会造出用户不可见的分裂态——柜台那边有 leg 挂着/成交，而
    // `orders` 与策略侧看到「已拒绝」；且父单落终态后，这些 leg 的回报会被终态吸收
    // （ADR 0067 决策 6），成交彻底丢失。因此只有「一条都没发出去」才整笔拒单。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->set_account_display_name("测试账户");
    session_->set_trading_rules(snapshot_with_auto_sequence(
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
         dztrader::PositionEffect::Open}));
    // 昨仓 2、今仓 0，卖 5 → 平昨 2 + 开 3（2 leg）。
    session_->on_rsp_qry_investor_position(position_row("rb2701", 2, 2, 2.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();

    // 第 1 条成功、第 2 条失败（假 CTP 后端按 FIFO 取返回码）。
    backend().order_insert_return_codes = {0, -1};

    dztrader::OrderReq req{};
    std::strcpy(req.strategy_id, "strat1");
    std::strcpy(req.account_id, "acc1");
    std::strcpy(req.instrument_id, "rb2701");
    req.order_id = 710;
    req.price = 3500.0;
    req.volume = 5;
    req.direction = dztrader::Direction::Short;
    req.price_type = dztrader::PriceType::Limit;
    req.position_effect = dztrader::PositionEffect::Auto;
    notifications_.clear();
    session_->place_order(req);
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    // ① 两笔都尝试过（第 2 笔失败是发送结果，不是没试）。
    ASSERT_EQ(sent_orders().size(), 2u);
    // ② **不得**出现整笔 REJECTED 的回报：委托在柜台上已经部分成立。
    for (const auto& frame : read_frames()) {
        const shm::FrameView view(frame.get());
        if (view.type() != dztrader::FRAME_ORDER_REPORT) {
            continue;
        }
        EXPECT_NE(view.payload<dztrader::OrderReport>().status, dztrader::OrderStatus::Rejected)
            << "a partially sent parent must not be reported as rejected wholesale";
    }
    // ③ 第 1 条 leg 的映射仍在（它的回报还要被正确归到本父单）。
    //    `on_rtn_order` 能认出它 → 落库的 strategy_id 是 strat1 而不是 /external。
    OnRtnOrderField rpt = order_report_for(sent_orders().front().field, "    900710");
    rpt.order.OrderStatus = THOST_FTDC_OST_AllTraded;
    rpt.order.VolumeTraded = 2;
    session_->on_rtn_order(rpt);
    session_->flush_pending_order_reports_for_test();
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE strategy_id='strat1'"), 1)
        << "the successfully sent leg must stay attributed to this strategy";
    // ④ 满成判据用 Σ leg 委托量（失败那条已移出计划集）：仅剩的 leg 全成 → 父单全部成交。
    EXPECT_EQ(scalar_int("SELECT status FROM orders"),
              static_cast<int>(dztrader::OrderStatus::AllTraded))
        << "a dropped (send-failed) leg must not count towards the sum of leg volume";

    // #1310 / ADR 0098：2 leg 的部分发送失败同样补齐一条 NOTIFY_UI（popup=true）。
    const std::string failed_ref = std::to_string(std::stoi(sent_orders()[1].field.OrderRef));
    expect_single_warn_notification(
        /*expected_popup=*/true,
        {"下单失败", "测试账户", "acc1", "合约 rb2701", "订单号 710", "订单引用 " + failed_ref,
         "部分委托发送失败", "已发出 1 笔 / 计划 2 笔", "接口返回 -1"});
}

TEST_F(TdPlaceOrderValidationTest, AutoLegStillFreezesPositionDespiteParentAutoEffect) {
    // **回归用例**（review #580 standards BLOCKING finding 1）：父单开平语义的覆写只能作用于
    // 策略可见面（推帧 / 落库），**绝不能**污染内部冻结推导。
    //
    // 缺陷形态：`on_rtn_order` 若把 `rpt.base.position_effect` 覆写成 AUTO 之后又用同一个
    // `rpt` 构造 `ActiveOrderUpdate`，`PositionHolding::apply_order` 会因
    // `!is_close_effect(AUTO)` 直接 return（读不懂的开平不进活动委托表）——在飞的平仓腿冻结
    // 恒为 0，可用量虚高，第二笔 AUTO 会按全量可用算出「够平」，被柜台拒或超平。
    //
    // 判据：SHFE 昨仓 5、AUTO 卖 3 → 回报未成交但已挂单 → `frozen_volume` 必须是 3。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->set_trading_rules(snapshot_with_auto_sequence(
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
         dztrader::PositionEffect::Open}));
    session_->on_rsp_qry_investor_position(position_row("rb2701", 5, 5, 5.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='rb2701'"), 0);

    dztrader::OrderReq req{};
    std::strcpy(req.strategy_id, "strat1");
    std::strcpy(req.account_id, "acc1");
    std::strcpy(req.instrument_id, "rb2701");
    req.order_id = 709;
    req.price = 3500.0;
    req.volume = 3;
    req.direction = dztrader::Direction::Short;
    req.price_type = dztrader::PriceType::Limit;
    req.position_effect = dztrader::PositionEffect::Auto;
    session_->place_order(req);
    // 柜台回报：已挂单、尚未成交。leg 的真实开平是 CloseYesterday（默认顺序表首元素）。
    ASSERT_EQ(sent_orders().size(), 1u);
    ASSERT_EQ(sent_orders().front().field.CombOffsetFlag[0], THOST_FTDC_OF_CloseYesterday);
    session_->on_rtn_order(order_report_for(sent_orders().front().field, "    900709"));
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='rb2701'"), 3)
        << "a live AUTO close leg must still freeze its position; overriding the report effect "
           "must not leak into the internal order book";

    // 重连/重启分支的**可持久化前提**：`apply_position_query` 重建冻结时读的是
    // `ReportFilter::active_orders()` 里的记录（重连）或 `load_trading_day` 载入的记录
    // （重启），两者都来自 `orders` 行。那两份数据只有一个入口能带上 leg 的真实开平：
    // `orders.ext` 的 `leg_position_effect`。若只存父单 AUTO，`apply_order` 在重建时同样
    // 丢弃条目 → 冻结凭空消失（本票修过一次：review finding S-B1 的重连面）。
    // 这里断言「打开重建所需的那份数据确实存在」，而不是重跑一次同会话查询——后者被
    // `position_rebuild_consumed_` 门挡住，不会真的重建（写了也是恒真断言）。
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.leg_position_effect') FROM orders"),
              static_cast<int>(dztrader::PositionEffect::CloseYesterday))
        << "the leg's real offset (CloseYesterday) must persist in orders.ext";
    EXPECT_EQ(scalar_int("SELECT position_effect FROM orders"),
              static_cast<int>(dztrader::PositionEffect::Auto))
        << "the column keeps the parent semantics (AUTO) for the strategy/frontend";

    // 第 2528 行（重建冻结）本身的会话级用例不放在这里：`apply_position_query` 由
    // `on_rsp_qry_investor_position` 的 is_last 分支驱动，而该响应要先过
    // 查询代际（`query_generation_current()`）与
    // `request_id == position_request_id()` 两道门。
    // 本用例不在此重走登录链摆出这条链（`enter_ready_for_test` 只改状态机，不打开查询链）。
    // 强行构造会得到一条恒真断言（响应被丢弃、冻结恰好仍是 3）——
    // 正是 `docs/unit-test-standard.md` §1.1 的失效形态。
    // 该行由 `td_day_load_test.RebuildRestoresLegOffsetForFreezeReconstruction` 从**数据面**
    // 覆盖（重建读的记录里带 leg 真实开平，且该用例在 `leg_effect()` 退化时变红）。
}

// ============================================================================
// #578: 合约表扩字段——装载期预计算与容量预留
// ============================================================================

TEST_F(TdPlaceOrderValidationTest, InstrumentBriefIsPrecomputedAtLoad) {
    // 「split_today_yd 的值来自装载而非现场推导」的判据：两条响应行的柜台 `PositionDateType`
    // 都取**与交易所白名单相反**的值。若有人把判据写成现场读 PositionDateType（ADR 0069
    // 决策 6 明令禁止），下面两条断言会同时翻。
    session_->on_rsp_qry_instrument(
        instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb", THOST_FTDC_PDT_NoUseHistory));
    session_->on_rsp_qry_instrument(
        instrument_row("IF2506", "CFFEX", 0.2, /*product_id=*/"IF", THOST_FTDC_PDT_UseHistory));
    flush_persist();

    const InstrumentBrief* shfe = session_->instrument_brief_for_test("rb2701");
    ASSERT_NE(shfe, nullptr) << "the load path must populate the instrument table";
    EXPECT_EQ(shfe->exchange_id, "SHFE");
    EXPECT_EQ(shfe->product_code, "rb");
    EXPECT_DOUBLE_EQ(shfe->price_tick, 1.0);
    EXPECT_DOUBLE_EQ(shfe->volume_multiple, 300);
    EXPECT_EQ(shfe->min_limit_order_volume, 2);
    EXPECT_EQ(shfe->max_limit_order_volume, 500);
    EXPECT_EQ(shfe->min_market_order_volume, 3);
    EXPECT_EQ(shfe->max_market_order_volume, 600);
    EXPECT_TRUE(shfe->is_trading);
    EXPECT_TRUE(shfe->split_today_yd)
        << "SHFE must split today/yd regardless of the counter's PositionDateType";

    const InstrumentBrief* cffex = session_->instrument_brief_for_test("IF2506");
    ASSERT_NE(cffex, nullptr);
    EXPECT_EQ(cffex->product_code, "IF");
    EXPECT_FALSE(cffex->split_today_yd)
        << "CFFEX must not split today/yd regardless of the counter's PositionDateType";
    EXPECT_EQ(session_->unknown_exchange_rows_for_test(), 0)
        << "known exchanges must not be counted as unrecognized";
}

TEST_F(TdPlaceOrderValidationTest, UnrecognizedExchangeIsSplitDisabledAndCounted) {
    // 白名单以外的交易所（CTP 新增 / 柜台自定义）按「不支持今昨拆分」fail-closed，并计入
    // is_last 的 ERROR 收口。ERROR 行本身没有日志断言设施，计数器是这条路径的可断言的出口。
    session_->on_rsp_qry_instrument(instrument_row("xx2701", "NEWEX", 0.5, "xx"));
    session_->on_rsp_qry_instrument(instrument_row("xx2702", "NEWEX", 0.5, "xx"));
    flush_persist();

    const InstrumentBrief* brief = session_->instrument_brief_for_test("xx2701");
    ASSERT_NE(brief, nullptr);
    EXPECT_FALSE(brief->split_today_yd)
        << "an unrecognized exchange must fail closed (no today/yd split guess)";
    EXPECT_EQ(session_->unknown_exchange_rows_for_test(), 2)
        << "the per-load unrecognized-exchange count is the observable face of the ERROR log";
}

TEST_F(TdPlaceOrderValidationTest, UnrecognizedExchangeCountIsFlushedAtLoadEnd) {
    // is_last 收口会记一条 ERROR 并清零计数。ERROR 行本身无日志断言设施（apps/ctp 没有
    // log-capture 设施），计数归零是它的可观察面：漏清零会让下一次登录把本轮数字并进下一轮
    // ERROR 日志。用「is_last 带错误」收口：走失败出口（不发起持仓查询），但 ERROR 汇总与
    // 清零在状态判断之前执行。
    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    session_->request_instrument_query_for_test();
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u)
        << "the instrument query must actually be sent";
    const int query_request_id = backend().instrument_query_requests.back().request_id;
    ASSERT_GT(query_request_id, 0) << "the instrument query must be recorded with a request id";

    auto row = instrument_row("xx2701", "NEWEX", 0.5, "xx");
    row.request_id = query_request_id;  // 不匹配的响应会被整条丢弃（恒真陷阱）
    session_->on_rsp_qry_instrument(row);
    ASSERT_EQ(session_->unknown_exchange_rows_for_test(), 1);

    OnRspQryInstrumentField last{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 31;
    std::strcpy(info.ErrorMsg, "query failed");
    last.rsp_info = info;
    last.is_last = true;
    last.request_id = query_request_id;
    last.account_id = "acc1";
    session_->on_rsp_qry_instrument(last);
    flush_persist();

    EXPECT_EQ(session_->unknown_exchange_rows_for_test(), 0)
        << "the per-load unrecognized-exchange count must be flushed when the load ends";
}

TEST_F(TdPlaceOrderValidationTest, InstrumentAndHoldingMapsArePreReserved) {
    // #578: 两条装载期 map 在装载前按实测合约数（17465）同量级预留。未预留时默认构造的
    // `unordered_map` 只有 1 个桶，17465 条载入会反复 rehash；桶数是这条纯性能优化唯一
    // 可证伪的判据（没有业务可观察出口）。
    //
    // **白盒例外**：`bucket_count()` 是容器内部状态，正常不属可断言面（unit-test-standard
    // §1.2）。这里断言它不是「测实现细节」而是 AC5 的直接判据——`reserve()` 没有行为出口，
    // 换个容器或预设策略这段就没意义了，属为性能契约保留的显式白盒例外。
    constexpr std::size_t kMeasuredInstruments = 17465;  // .dztrader_dev/db/trade.db 实测

    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    session_->request_instrument_query_for_test();
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u)
        << "the instrument query must actually be sent (otherwise the reservation is vacuous)";

    const auto [instrument_buckets, holding_buckets] =
        session_->instrument_table_bucket_counts_for_test();
    EXPECT_GE(instrument_buckets, kMeasuredInstruments)
        << "the instrument table must be reserved to the measured instrument count";
    EXPECT_GE(holding_buckets, kMeasuredInstruments)
        << "the holding table must be reserved to the measured instrument count";
}

// ============================================================================
// 三层交易规则：装载期挂指针 + 配置变更后整表重挂（#579 / ADR 0068 决策 3/5/6）
//
// 为什么必须在**真会话**上测（而不只在 `td_trading_rules_test` 的纯逻辑里）：
// 「规则真的落到了下单热路径读到的那张表上」不是纯函数的性质——纯逻辑用例能证明合并
// 结果对，证明不了 `InstrumentBrief::resolved_rules` 真被挂上、配置变更后真被换掉、
// 旧块真没被改。本票的消费方（#580/#581/#584）读的正是这个指针。
// ============================================================================

namespace {

/// 构造一份规则快照：全局层带手数上限，可选地给某个品种单独覆盖。
std::shared_ptr<const TradingRulesSnapshot> make_snapshot(std::int32_t global_max_volume,
                                                          const std::string& product,
                                                          std::int32_t product_max_volume) {
    TradingRulesLayer global;
    global.max_order_volume = global_max_volume;
    TradingRulesLayerMap products;
    if (!product.empty()) {
        products[product].max_order_volume = product_max_volume;
    }
    return std::make_shared<const TradingRulesSnapshot>(global, products, TradingRulesLayerMap{},
                                                        /*account_risk_enabled=*/false);
}

}  // namespace

TEST_F(TdPlaceOrderValidationTest, FlattenedRulesAreAttachedWhenInstrumentsLoad) {
    // 装载期解析一次：品种层覆盖的合约与继承全局层的合约必须拿到不同的规则块。
    session_->set_trading_rules(make_snapshot(/*global_max_volume=*/10, "IF", 3));

    session_->on_rsp_qry_instrument(instrument_row("IF2506", "CFFEX", 0.2, "IF"));
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, "rb"));

    const InstrumentBrief* if_brief = session_->instrument_brief_for_test("IF2506");
    const InstrumentBrief* rb_brief = session_->instrument_brief_for_test("rb2701");
    ASSERT_NE(if_brief, nullptr);
    ASSERT_NE(rb_brief, nullptr);
    ASSERT_NE(if_brief->resolved_rules, nullptr)
        << "the session must attach the flattened rules when the instrument loads";
    ASSERT_NE(rb_brief->resolved_rules, nullptr);

    EXPECT_EQ(if_brief->resolved_rules->max_order_volume, 3) << "品种层覆盖必须生效";
    EXPECT_EQ(rb_brief->resolved_rules->max_order_volume, 10) << "其余品种继承全局层";
    EXPECT_NE(if_brief->resolved_rules, rb_brief->resolved_rules)
        << "不同规则必须挂在不同的（不可变）块上";
    // 未配置顺序表 → 出厂默认（ADR 0069 决策 4），且已随指针带到热路径。
    EXPECT_EQ(if_brief->resolved_rules->order_plan_rules.auto_sequence.size, 3u);
    EXPECT_EQ(if_brief->resolved_rules->order_plan_rules.auto_sequence.elements[0],
              dztrader::PositionEffect::CloseYesterday);
}

TEST_F(TdPlaceOrderValidationTest, SessionWithoutRulesLeavesPointerNull) {
    // 会话未注入快照时指针必须是 nullptr（消费方据此 fail-closed），而不是指向一份
    // 「看起来正常」的默认规则 —— 静默默认会把「配置没装好」变成「按默认顺序交易」。
    session_->on_rsp_qry_instrument(instrument_row("IF2506", "CFFEX", 0.2, "IF"));
    const InstrumentBrief* brief = session_->instrument_brief_for_test("IF2506");
    ASSERT_NE(brief, nullptr);
    EXPECT_EQ(brief->resolved_rules, nullptr);
}

TEST_F(TdPlaceOrderValidationTest, ConfigChangeRebindsLoadedInstrumentsWithoutMutatingOldBlocks) {
    // 「拍平结果整体替换」：配置变更后已装载的合约全部换到新块，旧块内容保持不变
    // （因此正在处理的那笔下单读到的是完整的一份旧规则或新规则，不会是半合并状态）。
    session_->set_trading_rules(make_snapshot(/*global_max_volume=*/10, "", 0));
    session_->on_rsp_qry_instrument(instrument_row("IF2506", "CFFEX", 0.2, "IF"));
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, "rb"));

    const ResolvedRules* old_if = session_->instrument_brief_for_test("IF2506")->resolved_rules;
    const ResolvedRules* old_rb = session_->instrument_brief_for_test("rb2701")->resolved_rules;
    ASSERT_NE(old_if, nullptr);
    ASSERT_EQ(old_if, old_rb) << "同内容规则在拍平结果里共用一块";
    EXPECT_EQ(old_if->max_order_volume, 10);

    // 盘中改配置（保存成功后 TdApi 会做这一步）：整体替换快照。
    session_->set_trading_rules(make_snapshot(/*global_max_volume=*/99, "", 0));

    const ResolvedRules* new_if = session_->instrument_brief_for_test("IF2506")->resolved_rules;
    const ResolvedRules* new_rb = session_->instrument_brief_for_test("rb2701")->resolved_rules;
    ASSERT_NE(new_if, nullptr);
    EXPECT_EQ(new_if->max_order_volume, 99) << "下一笔下单必须立即读到新规则";
    EXPECT_EQ(new_if, new_rb);
    EXPECT_NE(new_if, old_if) << "替换是换指针，不是原地改块";

    // 旧块仍完整（这里直接读旧指针 = 模拟「上一笔下单还在用旧快照」的可见行为）。
    EXPECT_EQ(old_if->max_order_volume, 10) << "an in-flight order's rule block must not change";
}

TEST_F(TdPlaceOrderValidationTest, ConfigChangeDoesNotTouchInFlightOrderMappings) {
    // ADR 0068 决策 13：盘中改配置只管下一笔下单，在飞委托的回报与撤单不受影响。
    // 判据：规则快照替换后，已发出委托的撤单定位信息仍在（否则「改个配置把在飞单变成
    // 撤不掉」会成为最难查的运维故障）。
    // 在飞委托 = 已发出、尚待回报的委托。它的撤单定位信息（`CancelContext`）由 place_order
    // 登记，与规则快照是两套独立状态；这里用生产同款注入口造一条完整定位（`td_cancel_order_test`
    // 也用这个入口，避免为了造定位去伪造一整条柜台回报链）。
    // 先进入 Ready 并装载合约（撤单要求 Ready；规则断言要读合约表里的热路径指针）。
    enter_ready_with_instrument();
    session_->seed_cancel_context_for_test(
        /*order_id=*/301, CancelContext{.order_ref = "000000000001",
                                        .exchange_id = "CFFEX",
                                        .instrument_id = "IF2506",
                                        .front_id = 11,
                                        .session_id = 22});
    session_->set_trading_rules(make_snapshot(/*global_max_volume=*/10, "", 0));

    // 盘中改配置：整体替换规则快照。
    session_->set_trading_rules(make_snapshot(/*global_max_volume=*/99, "IF", 5));

    // 「下一笔下单立即读到新规则」的判据：热路径指针已指向新块（AC7 的配置侧）。
    // 若 set_trading_rules 变成 no-op，这条先红，下面的撤单断言就不会替它背书。
    const InstrumentBrief* brief = session_->instrument_brief_for_test("IF2506");
    ASSERT_NE(brief, nullptr);
    ASSERT_NE(brief->resolved_rules, nullptr);
    // 品种层 `IF` 覆盖成 5（合约 `IF2506` 没有自己的层）→ 5 是这次替换后该合约的有效值。
    EXPECT_EQ(brief->resolved_rules->max_order_volume, 5);

    const std::size_t cancels_before = backend().cancel_requests.size();
    EXPECT_EQ(CancelOutcome::AllSent, session_->cancel_order(301))
        << "replacing the rules snapshot must not drop in-flight order locators";
    EXPECT_EQ(backend().cancel_requests.size(), cancels_before + 1u);
}

// ============================================================================
// #582: 本地预冻结——发单即冻结、回报校正、失败回滚、重连恢复
//
// 判据口径（为什么断言 `POSITION_INFO` 帧而不读 `PositionHolding`）：
// 冻结量是**契约字段**（`dztrader::PositionInfo.frozen_volume`），策略与前端只通过帧感知它。
// 读持仓对象只能证明内部变量变了，证明不了「这条行为可被观察」——而票面 AC2 要求的正是
// 「冻结生效后推 POSITION_INFO，`frozen_volume` 可经帧读出」。所以下面的用例全部经帧断言，
// 只有「重连后重建」这一类帧上无法区分（重建前后都是同一个枚举值）时才回落到 DB 行的
// `frozen_volume` 列，且该列同样由帧同 seq 写入。
// ============================================================================

TEST_F(TdPlaceOrderValidationTest, CloseOrderFreezesPositionBeforeAnyReportArrives) {
    // AC1 + AC2（同一用例，因为 AC2 的判据是 AC1 的唯一可观察面）：
    // `ReqOrderInsert` 返回 0 之后、柜台回报到达之前，冻结量必须已经增加，且经
    // `POSITION_INFO.frozen_volume` 可读。
    //
    // 反证形态：实现若把预冻结放到 `on_rtn_order` 才做（本票改造前的行为），下面读帧
    // 得到的是「没有任何 POSITION_INFO 帧」——一条断言都不会因为别的缺陷而假绿。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->on_rsp_qry_investor_position(position_row("rb2701", 5, 5, 5.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();
    (void)read_frames();  // 丢掉基准查询产生的帧，下面只看发单之后的

    // 卖平多 2 手（SHFE → 平昨）
    session_->place_order(make_order("rb2701", dztrader::Direction::Short,
                                     dztrader::PositionEffect::CloseYesterday,
                                     /*order_id=*/801,
                                     /*volume=*/2));

    ASSERT_EQ(sent_orders().size(), 1u) << "the leg must have been sent";
    // **一笔回报都没喂**。若冻结依赖回报，这里读不到任何持仓帧。
    const auto frames = read_frames();
    const auto frozen =
        dztrader::test::last_position_frame(frames, "rb2701", dztrader::Direction::Long);
    ASSERT_TRUE(frozen.has_value())
        << "the freeze must be pushed as POSITION_INFO without waiting for the counter report";
    EXPECT_EQ(frozen->frozen_volume, 2) << "frozen_volume must already include the in-flight leg";
    EXPECT_EQ(frozen->volume, 5) << "freezing must not change the position itself";
    EXPECT_EQ(frozen->yd_volume, 5);
    EXPECT_EQ(frozen->today_volume, 0);

    // DB 同 seq 落库（契约 td-data-sync §3：任一业务字段变化即取 seq 推帧 + 单行 upsert）。
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='rb2701'"), 2)
        << "the pushed freeze must also be persisted (same seq as the frame)";
}

TEST_F(TdPlaceOrderValidationTest, SecondCloseOrderSeesTheFirstOrdersFreeze) {
    // AC3（本票的核心竞态）：持仓 15、两笔各 10 手的**串行**平仓。
    // 第一笔发单成功即冻结 10 → 第二笔读到的可用量只剩 5，于是 AUTO 只平 5、余量由表尾
    // 开仓接住（ADR 0069 决策 9：不存在「部分平仓后拒单」）。判据在**报文量**上：
    // 若预冻结缺失，第二笔会算出「够平 10」并发出平 10 的报文 → 柜台必拒（这正是要消除的
    // 行为）。所以断言「第二笔的平仓 leg 量 == 5」即可证伪。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->set_trading_rules(snapshot_with_auto_sequence(
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
         dztrader::PositionEffect::Open}));
    session_->on_rsp_qry_investor_position(position_row("rb2701", 15, 15, 15.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long,
                                                        /*is_last=*/true, /*exchange_id=*/"SHFE"));
    flush_persist();

    const dztrader::OrderReq first =
        make_order("rb2701", dztrader::Direction::Short, dztrader::PositionEffect::CloseYesterday,
                   /*order_id=*/811,
                   /*volume=*/10);
    session_->place_order(first);
    ASSERT_EQ(sent_orders().size(), 1u) << "the first close must be sent";
    EXPECT_EQ(sent_orders().front().field.VolumeTotalOriginal, 10);

    // 第二笔：**没有回报进来**，只有第一笔的本地预冻结。
    dztrader::OrderReq second = first;
    second.order_id = 812;
    second.volume = 10;
    second.position_effect = dztrader::PositionEffect::Auto;
    session_->place_order(second);

    // 第一笔平昨 10 + 第二笔：可用量只剩 5 → 平昨 5 + 开 5（两 leg）。
    ASSERT_EQ(sent_orders().size(), 3u)
        << "the second order must be planned against the reduced availability";
    EXPECT_EQ(sent_orders()[1].field.CombOffsetFlag[0], THOST_FTDC_OF_CloseYesterday);
    EXPECT_EQ(sent_orders()[1].field.VolumeTotalOriginal, 5)
        << "the second close must only take what the first one left available";
    EXPECT_EQ(sent_orders()[2].field.CombOffsetFlag[0], THOST_FTDC_OF_Open);
    EXPECT_EQ(sent_orders()[2].field.VolumeTotalOriginal, 5)
        << "the remainder is caught by the trailing open leg (no 'partial close' rejection)";
}

TEST_F(TdPlaceOrderValidationTest, ReportCorrectsPreFreezeAndReleasesTheRemainder) {
    // AC4：回报到达后用真实成交量校正冻结（部分成交后余量准确释放）。
    // 场景：平昨 5 手 → 预冻结 5 → 回报「部分成交 2、已撤」= 终态 → 冻结必须归零。
    // 若回报没能覆盖同一条记录（两处用了不同的 `order_ref` 形态），冻结会残留 5 或翻倍成 10。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->on_rsp_qry_investor_position(position_row("rb2701", 10, 10, 10.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long,
                                                        /*is_last=*/true, /*exchange_id=*/"SHFE"));
    flush_persist();
    (void)read_frames();

    session_->place_order(make_order("rb2701", dztrader::Direction::Short,
                                     dztrader::PositionEffect::CloseYesterday,
                                     /*order_id=*/821,
                                     /*volume=*/5));
    ASSERT_EQ(sent_orders().size(), 1u);
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='rb2701'"), 5)
        << "precondition: the leg must be pre-frozen at its full volume";

    // ① 回报：部分成交 2 手、仍在队列 (非终态) → 冻结应为 5 - 2 = 3。
    OnRtnOrderField partial = order_report_for(sent_orders().front().field, "    900821");
    partial.order.OrderStatus = THOST_FTDC_OST_PartTradedQueueing;
    partial.order.VolumeTraded = 2;
    session_->on_rtn_order(partial);
    session_->flush_pending_order_reports_for_test();
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='rb2701'"), 3)
        << "the report's real traded volume must correct the pre-freeze, not add to it";

    // ② 回报：剩余 3 手被撤（终态）→ 冻结归零。
    //    **用 '5'（Canceled）而不是 '2'（PartTradedNotQueueing）**：`'2'` 目前映射成非终态的
    //    `PART_TRADED`（td_ctp_mapping.cpp 的已知待验证假设，ADR 0069 Consequences），
    //    用它当终态会让本用例的期望依赖一个尚未证实的语义。撤单的终态面用 `'5'` 表达，
    //    与「部分成交后撤单」的柜台真实序列一致（CTP 文档的 FAK 序列终点也是 `'5'`）。
    OnRtnOrderField cancelled = order_report_for(sent_orders().front().field, "    900821");
    cancelled.order.OrderStatus = THOST_FTDC_OST_Canceled;
    cancelled.order.VolumeTraded = 2;
    session_->on_rtn_order(cancelled);
    session_->flush_pending_order_reports_for_test();
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='rb2701'"), 0)
        << "a terminal report must release the whole remaining freeze";
}

TEST_F(TdPlaceOrderValidationTest, SendFailureReleasesPreFreezeImmediately) {
    // AC5：`ReqOrderInsert` 返回非 0 时冻结立即释放，不留残余。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->on_rsp_qry_investor_position(position_row("rb2701", 5, 5, 5.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();
    (void)read_frames();

    backend().order_insert_return_code = -1;  // 网络失败
    session_->place_order(make_order("rb2701", dztrader::Direction::Short,
                                     dztrader::PositionEffect::CloseYesterday,
                                     /*order_id=*/831,
                                     /*volume=*/3));
    ASSERT_EQ(sent_orders().size(), 1u) << "the send was attempted (and failed)";
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='rb2701'"), 0)
        << "a failed send must not leave any freeze behind";

    // 端到端证伪：**必须用 AUTO**，让冻结量真的参与可用量计算。
    // 显式开平标志直通为单 leg 且量恒等于请求量（ADR 0069 决策 12：规划层不做持仓量校验），
    // 因此拿一笔显式 `CloseYesterday` 5 手去断言 `VolumeTotalOriginal == 5` 是恒真的
    // —— 残余冻结 3 也照样是 5，这个断言区分不了「释放了」与「没释放」。
    backend().order_insert_return_code = 0;
    sent_orders().clear();
    session_->set_trading_rules(snapshot_with_auto_sequence(
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
         dztrader::PositionEffect::Open}));
    session_->place_order(make_order("rb2701", dztrader::Direction::Short,
                                     dztrader::PositionEffect::Auto,
                                     /*order_id=*/832, /*volume=*/5));
    ASSERT_EQ(sent_orders().size(), 1u)
        << "with no residue all 5 lots are closable in a single leg (residue 3 would leave 2 "
           "closable and produce a close leg + an open leg)";
    EXPECT_EQ(sent_orders().front().field.CombOffsetFlag[0], THOST_FTDC_OF_CloseYesterday);
    EXPECT_EQ(sent_orders().front().field.VolumeTotalOriginal, 5)
        << "the released freeze must be fully available to the next order";
}

TEST_F(TdPlaceOrderValidationTest, CounterRejectionReleasesPreFreeze) {
    // AC5 的第二条路径（票 582 的「拒单路径完全不碰 holdings_」缺陷）：柜台/交易所拒单
    // **不走 `OrderStatus` 状态机**（ADR 0067 决策 6），因此 `apply_order` 永远见不到它。
    // 不在拒单处理里显式释放，这笔冻结就永久残留。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->on_rsp_qry_investor_position(position_row("rb2701", 5, 5, 5.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();

    session_->place_order(make_order("rb2701", dztrader::Direction::Short,
                                     dztrader::PositionEffect::CloseYesterday,
                                     /*order_id=*/841,
                                     /*volume=*/4));
    ASSERT_EQ(sent_orders().size(), 1u);
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='rb2701'"), 4);

    // 柜台同步拒单。
    OnRspOrderInsertField f{};
    f.input_order = sent_orders().front().field;
    CThostFtdcRspInfoField info{};
    info.ErrorID = 30;
    std::strcpy(info.ErrorMsg, "close position insufficient");
    f.rsp_info = info;
    f.account_id = "acc1";
    session_->on_rsp_order_insert(f);
    session_->flush_pending_order_reports_for_test();
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='rb2701'"), 0)
        << "a counter rejection must release the pre-freeze (it never enters OrderStatus)";

    // 交易所拒单重复到达同一条（双路径）→ 幂等，不重复释放、不报错。
    OnErrRtnOrderInsertField err{};
    err.input_order = sent_orders().front().field;
    err.rsp_info = info;
    err.account_id = "acc1";
    session_->on_err_rtn_order_insert(err);
    session_->flush_pending_order_reports_for_test();
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='rb2701'"), 0);
}

TEST_F(TdPlaceOrderValidationTest, OpenOrdersDoNotFreezeAnyPosition) {
    // AC6：开仓单不冻结任何持仓（多笔开仓可并发提交）。
    // 判据：三笔开仓全发出后，`frozen_volume` 仍是 0，且第四笔平仓能用满全部可用量。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->on_rsp_qry_investor_position(position_row("rb2701", 5, 5, 5.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();

    for (int i = 0; i < 3; ++i) {
        session_->place_order(make_order("rb2701", dztrader::Direction::Long,
                                         dztrader::PositionEffect::Open,
                                         /*order_id=*/851 + i, /*volume=*/1));
    }
    flush_persist();
    ASSERT_EQ(sent_orders().size(), 3u) << "all three opens must go out concurrently";
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='rb2701'"), 0)
        << "open legs freeze nothing — otherwise concurrent opens would block each other";

    // 平仓仍能用满 5 手可用量。**用 AUTO** 才有判别力：显式标志的量恒等于请求量
    // （ADR 0069 决策 12），拿它断言 `VolumeTotalOriginal == 5` 在「开仓误冻了 3」的
    // 实现下同样成立。AUTO 会按真实可用量拆 leg，误冻时这里变成「平昨 2 + 开 3」两 leg。
    session_->set_trading_rules(snapshot_with_auto_sequence(
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
         dztrader::PositionEffect::Open}));
    session_->place_order(make_order("rb2701", dztrader::Direction::Short,
                                     dztrader::PositionEffect::Auto,
                                     /*order_id=*/860, /*volume=*/5));
    ASSERT_EQ(sent_orders().size(), 4u)
        << "if the three open legs had frozen anything, this close would need two legs";
    EXPECT_EQ(sent_orders().back().field.CombOffsetFlag[0], THOST_FTDC_OF_CloseYesterday);
    EXPECT_EQ(sent_orders().back().field.VolumeTotalOriginal, 5)
        << "opens must leave the whole position available to a later close";
}

TEST_F(TdPlaceOrderValidationTest, CloseTodayAndCloseYesterdayFreezeIndependentBuckets) {
    // AC7：平仓冻结分今仓/昨仓独立维护，`CloseToday` 与 `CloseYesterday` 的可用量互不侵占。
    //
    // 判据只能落在**报文量**上：`POSITION_INFO.frozen_volume` 是今昨之和，单桶错记时它不变，
    // 所以用「第二笔平昨还能不能拿到完整的昨仓量」作为今昨独立性的唯一可证伪面。若平今的
    // 冻结被记进昨仓桶，第二笔平昨拿到的可用量会偏小，AUTO 的平昨 leg 量随之变小、
    // 表尾开仓量随之变大 —— 下面三个报文量期望会同时翻。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->set_trading_rules(snapshot_with_auto_sequence(
        {dztrader::PositionEffect::CloseToday, dztrader::PositionEffect::CloseYesterday,
         dztrader::PositionEffect::Open}));
    // 今 3、昨 3（总持仓 6）。
    session_->on_rsp_qry_investor_position(position_row("rb2701", 6, 3, 6.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();

    dztrader::OrderReq today_close =
        make_req(dztrader::PriceType::Limit, dztrader::Direction::Short,
                 dztrader::PositionEffect::CloseToday, /*order_id=*/870);
    std::strcpy(today_close.instrument_id, "rb2701");
    today_close.volume = 2;
    session_->place_order(today_close);
    flush_persist();
    ASSERT_EQ(sent_orders().size(), 1u);
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='rb2701'"), 2)
        << "the freeze must be visible in total (today + yesterday)";

    // 第二笔 AUTO 卖 4：今仓可用 1（3-2）、昨仓可用 3（3-0）。
    // 顺序表 = 平今 → 平昨 → 开仓，所以期望「平今 1 + 平昨 3」两 leg，无开仓 leg。
    // 若平今的冻结侵占昨仓桶，平昨 leg 会变小并多出一条开仓 leg。
    sent_orders().clear();
    session_->place_order(make_order("rb2701", dztrader::Direction::Short,
                                     dztrader::PositionEffect::Auto,
                                     /*order_id=*/871, /*volume=*/4));
    ASSERT_EQ(sent_orders().size(), 2u)
        << "today's freeze must leave yesterday's bucket untouched (two legs, no open leg)";
    EXPECT_EQ(sent_orders()[0].field.CombOffsetFlag[0], THOST_FTDC_OF_CloseToday);
    EXPECT_EQ(sent_orders()[0].field.VolumeTotalOriginal, 1)
        << "only the unfrozen part of today's position is available";
    EXPECT_EQ(sent_orders()[1].field.CombOffsetFlag[0], THOST_FTDC_OF_CloseYesterday);
    EXPECT_EQ(sent_orders()[1].field.VolumeTotalOriginal, 3)
        << "yesterday's bucket must still be fully available (today's freeze left it untouched)";
}

TEST_F(TdPlaceOrderValidationTest, PreFreezeIsNotAppliedOnSpreadInstruments) {
    // 组合/套利合约的持仓行本身不入账（ADR 0049 决策 6），冻结推导只对单腿合约有意义。
    // 预冻结必须与 `on_rtn_order` 的冻结推导**同门**（同一条 `is_spread_instrument` 判定），
    // 否则「回报路径不冻、发单路径冻了」会让同一笔 leg 在两个时刻给出不同可用量。
    //
    // 判据为什么是**帧**而不是 `positions` 行数（第一版用的就是行数，恒真）：
    // 组合合约的持仓行在 `on_rsp_qry_investor_position` 那一步就被跳过了，所以持仓表里
    // 永远没有这个合约；`apply_pre_freeze` 作用在一条 `volume=0` 的对象上，夹取后
    // `frozen` 恒为 0 → `SideChange` 无变化 → 不推帧。也就是说「有没有那层守卫」在行数
    // 上**看不出差别**。真正会变的只有「是否推了一条该合约的 POSITION_INFO」——守卫缺失时
    // `ensure_holding` 会建一条空持仓，冻结虽被夹成 0 但 `apply_pre_freeze` 的入表仍可能
    // 让 `recompute_frozen` 之外的可观察面变化。更直接的证伪面：同一账户放一个**普通**
    // 合约做对照，确认发单真的会推帧（排除「帧读取器坏了所以两处都读不到」）。
    dztrader::ctp::test::InstrumentRowSeed spread_seed;
    spread_seed.instrument = "SP a123&b456";
    spread_seed.exchange_id = "SHFE";
    spread_seed.product_id = "SP";
    spread_seed.price_tick = 1.0;
    spread_seed.product_class = THOST_FTDC_PC_Combination;  // -> dztrader::ProductClass::Spread
    session_->on_rsp_qry_instrument(dztrader::ctp::test::make_instrument_row(spread_seed));
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();

    // 对照组：普通合约建一条真实持仓。
    session_->on_rsp_qry_investor_position(position_row("rb2701", 5, 5, 5.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();
    (void)read_frames();

    // 组合合约发一笔平仓单：**不得**产生该合约的 POSITION_INFO。
    session_->place_order(make_order("SP a123&b456", dztrader::Direction::Short,
                                     dztrader::PositionEffect::CloseYesterday, /*order_id=*/880,
                                     /*volume=*/2));
    // 对照合约发一笔：**必须**产生 POSITION_INFO（证明帧读取器与写入路径都正常）。
    session_->place_order(make_order("rb2701", dztrader::Direction::Short,
                                     dztrader::PositionEffect::CloseYesterday,
                                     /*order_id=*/881,
                                     /*volume=*/2));
    const auto frames = read_frames();

    int spread_frames = 0;
    int control_frames = 0;
    for (const auto& frame : frames) {
        const shm::FrameView view{frame.get()};
        if (view.type() != dztrader::FRAME_POSITION_INFO) {
            continue;
        }
        const std::string instrument = view.payload<dztrader::PositionInfo>().instrument_id;
        if (instrument == "SP a123&b456") {
            ++spread_frames;
        } else if (instrument == "rb2701") {
            ++control_frames;
        }
    }
    EXPECT_EQ(spread_frames, 0)
        << "a spread leg must not push POSITION_INFO (spread positions never enter the account)";
    EXPECT_GT(control_frames, 0)
        << "control: a normal instrument's pre-freeze must push, else the assertion above is "
           "vacuous";
}

TEST_F(TdPlaceOrderValidationTest, FreezeSurvivesReconnectViaReportFilter) {
    // AC8（票面点名「容易漏」的链路）：`place_order`（未回报）→ `on_front_disconnected`
    // → 重连 `apply_position_query` → 冻结未消失。
    //
    // 这条用例钉住的是**重连重建面**：`apply_position_query` 用
    // `report_filter_->active_orders(trading_day_)` 重建冻结，数据源是「全部未终态 leg」。
    // 它自己不会因为本票而红（#581 的发单前 `add_planned_leg` 已经无条件登记了计划 leg，
    // 包括尚未回报的 Submitting leg），所以**本用例不是「预冻结没走 report_filter_ 就会红」
    // 的守卫**——那个前提在本票里由 #581 保证成立。
    //
    // 它真正钉的是另外两件事，两者都是重连后才会暴露的缺陷形态：
    // 1. `rebuild_active_orders` 重建时用的是 `o.leg_effect()`（leg 真实开平）而不是父单语义
    //    ——否则在飞平仓腿在重连后失效、冻结凭空消失；
    // 2. `on_front_disconnected` 清空 `holdings_` 之后，重连链的两道查询门
    //    （查询代际 / `request_id`）真的走通，`apply_position_query` 真的执行了
    //    ——而不是被门挡掉后留下一条恒真断言。
    //
    // 驱动方式：假 CTP 后端记录查询请求（拿到 request_id），再用同 id 喂响应；否则响应会被
    // 整条丢弃（本文件 1500 行处的注释记的就是这个陷阱）。
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->on_rsp_qry_investor_position(position_row("rb2701", 5, 5, 5.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();

    session_->place_order(make_order("rb2701", dztrader::Direction::Short,
                                     dztrader::PositionEffect::CloseYesterday,
                                     /*order_id=*/891,
                                     /*volume=*/3));  // 发单成功、**回报未到**
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='rb2701'"), 3)
        << "precondition: the leg must be pre-frozen";

    // 断线：holdings_ / 合约表被清空，查询链复位、generation_ 前进。
    session_->on_front_disconnected(0);
    ASSERT_EQ(session_->state(), TdState::Disconnected);

    // 重连：重走登录链到 LoadingInstruments，然后**按生产时序**驱动两条查询——
    // 合约查询（发 `is_last` 才发起持仓查询）→ 持仓查询（拿本次 request_id）→ 响应。
    //
    // 为什么必须真的走 `req_qry_instrument`：`on_rsp_qry_instrument` 的入口有
    // 查询代际（`query_generation_current()`）与 `f.request_id == instrument_request_id()`
    // 两道门，而查询代际只在**发起查询时**快照（断线会让 generation_ 前进）。直接喂一条
    // is_last 响应会被整条丢弃，持仓查询永远不会发起 → 下面的断言在「重建没发生」上
    // 退化成恒真（第一版就踩了这个陷阱，`sent_position_query_request_id` 恒为 -1）。
    // ADR 0055 的查询闸门要求「同一时刻至多 1 笔在途 + 任意两笔间隔 >= 最小间隔」。
    // 合约查询刚发过一笔 → 持仓查询会被 `defer_query_if_pacer_busy` 排到 1100ms 之后；
    // 而那条延迟走的是**真** `TimerQueue`（`Clock::now()`），注入的假时钟推不动它，
    // 无柜台夹具就等不到。所以在喂合约 is_last **之前**把假时钟推过最小间隔 —— 这样
    // 持仓查询的 `can_issue(fake_now)` 直接为真，立即发出，全程不用定时器、不 sleep。
    QueryPacer::TimePoint fake_now = QueryPacer::Clock::now();
    session_->set_query_clock([&fake_now]() { return fake_now; });
    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    session_->request_instrument_query_for_test();
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u)
        << "the instrument query must be sent";
    const int sent_instrument_query_request_id =
        backend().instrument_query_requests.back().request_id;
    ASSERT_GT(sent_instrument_query_request_id, 0) << "the instrument query must be sent";
    fake_now += std::chrono::milliseconds(1100);  // 越过最小发送间隔
    OnRspQryInstrumentField instrument_response =
        instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb");
    instrument_response.is_last = true;
    instrument_response.request_id = sent_instrument_query_request_id;
    session_->on_rsp_qry_instrument(instrument_response);
    ASSERT_EQ(backend().position_query_requests.size(), 1u)
        << "the position query must really be sent, otherwise its response is dropped and the "
           "assertion below is vacuous";
    const int sent_position_query_request_id = backend().position_query_requests.back().request_id;
    ASSERT_GT(sent_position_query_request_id, 0)
        << "the position query must be recorded with a request id";

    // 查询响应：柜台持仓 5（未变），带查询发起时分配的 request_id。
    OnRspQryInvestorPositionField row =
        position_row("rb2701", 5, 5, 5.0 * 10.0 * 3500.0, THOST_FTDC_PD_Long, /*is_last=*/true,
                     /*exchange_id=*/"SHFE");
    row.request_id = sent_position_query_request_id;
    session_->on_rsp_qry_investor_position(row);
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='rb2701'"), 3)
        << "the in-flight leg's freeze must survive the reconnect (it lives in report_filter_, "
           "not only in holdings_)";
}

// ============================================================================
// 合规计数与阈值预警（#585 / ADR 0070 决策 2/3/8）
//
// 纯逻辑判据见 `td_compliance_stats_test`（计数口径 / 穿越判据 / 日切）。本段只钉**接线**：
// 计数真的发生在「报文发出成功之后」、按 leg 计、不受开关影响、重复项在开关后面、
// 预警真的走 NOTIFY_UI 弹窗且不拒单、日切真的清零。
// ============================================================================

TEST_F(TdPlaceOrderValidationTest, ComplianceOrderCountIsPerLegAndRunsWithRiskDisabled) {
    // 监测（§5.2.2 必测项）**不随风控开关**：关着风控下单，报单笔数照样按报文（leg）增长。
    // 一笔 2 leg 的 AUTO 单必须 +2（不是 +1，也不是「按父单计」）。
    session_->set_compliance_config(/*risk_enabled=*/false, ComplianceThresholds{});
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->set_trading_rules(snapshot_with_auto_sequence(
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
         dztrader::PositionEffect::Open}));
    // 昨仓 2、今仓 0，卖 5 → 平昨 2 + 开 3（2 leg）。
    session_->on_rsp_qry_investor_position(position_row("rb2701", 2, 2, 2.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();

    dztrader::OrderReq req{};
    std::strcpy(req.strategy_id, "strat1");
    std::strcpy(req.account_id, "acc1");
    std::strcpy(req.instrument_id, "rb2701");
    req.order_id = 811;
    req.price = 3500.0;
    req.volume = 5;
    req.direction = dztrader::Direction::Short;
    req.price_type = dztrader::PriceType::Limit;
    req.position_effect = dztrader::PositionEffect::Auto;
    session_->place_order(req);

    ASSERT_EQ(sent_orders().size(), 2u) << "premise: the AUTO plan must be two legs";
    EXPECT_EQ(session_->compliance_counters().order_count, 2)
        << "one leg = one counter message, regardless of the risk switch";
    EXPECT_EQ(session_->compliance_counters().cancel_count, 0);
    // 重复项在开关后面：关风控时即使四元组全等也不计数。
    EXPECT_EQ(session_->compliance_counters().duplicate_open_count, 0);
    EXPECT_EQ(session_->compliance_counters().duplicate_close_count, 0);
}

TEST_F(TdPlaceOrderValidationTest, ComplianceDoesNotCountLegsThatFailedToSend) {
    // 计数发生在「报文真的发出去之后」：ReqOrderInsert 返回非 0 = 没有报文，不计数。
    // 否则「报单笔数」会把本地失败也算进去，与柜台实际收到的笔数不一致。
    enter_ready_with_instrument();
    backend().order_insert_return_code = -3;  // CTP 本地拒绝（流控/通道异常）
    session_->place_order(make_order("IF2506", dztrader::Direction::Long,
                                     dztrader::PositionEffect::Open, /*order_id=*/941, 1));
    EXPECT_EQ(session_->compliance_counters().order_count, 0)
        << "a leg that never reached the counter is not an order message";
    backend().order_insert_return_code = 0;
}

TEST_F(TdPlaceOrderValidationTest, ComplianceDuplicateOrderCountsOnlyWhenRiskEnabled) {
    session_->set_trading_rules(risk_snapshot(/*enabled=*/true));
    // 阈值同时验「重复报单笔数」这一指标的通知路径（不只 order_count 阈值）。
    session_->set_compliance_config(/*risk_enabled=*/true,
                                    ComplianceThresholds{.duplicate_count = 1});
    enter_ready_with_instrument();
    notifications_.clear();

    // 四元组全等的两笔开仓单（不同父单）→ 第二笔算重复开仓 1。
    session_->place_order(make_order("IF2506", dztrader::Direction::Long,
                                     dztrader::PositionEffect::Open, /*order_id=*/901, 1));
    session_->place_order(make_order("IF2506", dztrader::Direction::Long,
                                     dztrader::PositionEffect::Open, /*order_id=*/902, 1));
    EXPECT_EQ(session_->compliance_counters().order_count, 2);
    EXPECT_EQ(session_->compliance_counters().duplicate_open_count, 1);
    ASSERT_FALSE(notifications_.empty()) << "duplicate-count threshold must warn via NOTIFY_UI";
    EXPECT_TRUE(notifications_.back().popup);
    EXPECT_NE(notifications_.back().message.find("重复报单笔数"), std::string::npos);

    // 关掉开关后继续下单：报单笔数仍增长（监测不随），重复计数不再增长（开关后），
    // 也不再产生阈值预警（预警随开关，ADR 0070 决策 2）。
    const std::size_t notifications_before_disable = notifications_.size();
    session_->set_compliance_config(/*risk_enabled=*/false, ComplianceThresholds{});
    session_->place_order(make_order("IF2506", dztrader::Direction::Long,
                                     dztrader::PositionEffect::Open, /*order_id=*/903, 1));
    EXPECT_EQ(session_->compliance_counters().order_count, 3);
    EXPECT_EQ(session_->compliance_counters().duplicate_open_count, 1)
        << "duplicate detection must stay behind the switch";
    EXPECT_EQ(notifications_.size(), notifications_before_disable)
        << "threshold warnings follow the switch too";
}

TEST_F(TdPlaceOrderValidationTest, ComplianceThresholdWarnsViaNotifyUiAndDoesNotReject) {
    // §5.3.1：达到阈值弹窗预警；预警**不拒单**（ADR 0070 决策 8：预警与拦截正交）。
    session_->set_trading_rules(risk_snapshot(/*enabled=*/true));
    session_->set_compliance_config(/*risk_enabled=*/true, ComplianceThresholds{.order_count = 2});
    enter_ready_with_instrument();
    notifications_.clear();

    session_->place_order(make_order("IF2506", dztrader::Direction::Long,
                                     dztrader::PositionEffect::Open, /*order_id=*/911, 1));
    EXPECT_TRUE(notifications_.empty()) << "1 < 2, no crossing yet";

    session_->place_order(make_order("IF2506", dztrader::Direction::Long,
                                     dztrader::PositionEffect::Open, /*order_id=*/912, 1));
    ASSERT_EQ(sent_orders().size(), 2u) << "warning must not reject the crossing order";
    ASSERT_FALSE(notifications_.empty()) << "crossing the threshold must produce a UI notification";
    const auto& alert = notifications_.back();
    EXPECT_EQ(alert.level, dztrader::NotifyLevel::Warn);
    EXPECT_TRUE(alert.popup) << "验收要求可截图的「对接警示」→ 必须弹窗";
    EXPECT_NE(alert.message.find("报单笔数"), std::string::npos);

    // 同一次越限只弹一次（继续增长不再刷屏）。
    const std::size_t after_crossing = notifications_.size();
    session_->place_order(make_order("IF2506", dztrader::Direction::Long,
                                     dztrader::PositionEffect::Open, /*order_id=*/913, 1));
    EXPECT_EQ(notifications_.size(), after_crossing);

    // 预警**不写** dztrader::FRAME_TD_RISK_REJECT（它承载「拦截」语义，混用会让下游误读成单被拒）。
    for (const auto& frame : read_frames()) {
        const shm::FrameView view(frame.get());
        EXPECT_NE(view.type(), dztrader::FRAME_TD_RISK_REJECT)
            << "threshold warnings must use the notify channel, not the risk-reject frame";
    }
}

TEST_F(TdPlaceOrderValidationTest, ComplianceCountersResetOnTradingDayRolloverOnly) {
    enter_ready_with_instrument();
    session_->place_order(make_order("IF2506", dztrader::Direction::Long,
                                     dztrader::PositionEffect::Open, /*order_id=*/921, 1));
    session_->place_order(make_order("IF2506", dztrader::Direction::Long,
                                     dztrader::PositionEffect::Open, /*order_id=*/922, 1));
    ASSERT_EQ(session_->compliance_counters().order_count, 2);

    // 同一会话内再次收到同一交易日（例如 SPI 重连后重走登录链）不得清零：当天真实笔数就是
    // 真实笔数。真正的登出→重登会销毁并重建会话，计数从 0 起（契约 td-status §2.3 已知限制）。
    session_->set_trading_day(kDay);
    EXPECT_EQ(session_->compliance_counters().order_count, 2);

    // 跨交易日 → 日切清零（唯一重置点）。
    session_->set_trading_day(kDay - 1);
    EXPECT_EQ(session_->compliance_counters(), ComplianceCounters{});
}

TEST_F(TdPlaceOrderValidationTest, ComplianceCancelCountIsPerLegAndDuplicateCancelNeedsRiskOn) {
    session_->set_trading_rules(risk_snapshot(/*enabled=*/true));
    session_->set_compliance_config(/*risk_enabled=*/true, ComplianceThresholds{});
    session_->on_rsp_qry_instrument(instrument_row("rb2701", "SHFE", 1.0, /*product_id=*/"rb"));
    session_->enter_ready_for_test();
    session_->set_session_ids_for_test(/*front_id=*/5, /*session_id=*/1234);
    session_->set_trading_rules(snapshot_with_auto_sequence(
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
         dztrader::PositionEffect::Open},
        /*global_max_volume=*/0, /*risk_enabled=*/true));
    session_->on_rsp_qry_investor_position(position_row("rb2701", 2, 2, 2.0 * 10.0 * 3500.0,
                                                        THOST_FTDC_PD_Long, /*is_last=*/true,
                                                        /*exchange_id=*/"SHFE"));
    flush_persist();

    auto send_auto_sell = [this](dztrader::OrderId order_id) {
        dztrader::OrderReq req{};
        std::strcpy(req.strategy_id, "strat1");
        std::strcpy(req.account_id, "acc1");
        std::strcpy(req.instrument_id, "rb2701");
        req.order_id = order_id;
        req.price = 3500.0;
        req.volume = 5;
        req.direction = dztrader::Direction::Short;
        req.price_type = dztrader::PriceType::Limit;
        req.position_effect = dztrader::PositionEffect::Auto;
        session_->place_order(req);
    };
    send_auto_sell(/*order_id=*/931);
    // 第二笔用显式开仓（1 个 leg）而不是 AUTO：第一笔的预冻结占掉了可平昨仓，再拆 AUTO 会
    // 只发出 1 个 leg、把「按 leg 计」的断言变成与冻结时序耦合。四元组（合约/方向/数量/
    // 价格）与第一笔父单相同 → 撤单判定键相同（重复撤单的判据）。
    session_->place_order(make_order("rb2701", dztrader::Direction::Short,
                                     dztrader::PositionEffect::Open,
                                     /*order_id=*/932, /*volume=*/5, /*price=*/3500.0));

    // 撤第一笔：2 个 leg → 撤单笔数 +2；重复撤单按父单判一次（首次，不重复）。
    EXPECT_EQ(CancelOutcome::AllSent, session_->cancel_order(/*order_id=*/931));
    EXPECT_EQ(session_->compliance_counters().cancel_count, 2);
    EXPECT_EQ(session_->compliance_counters().duplicate_cancel_count, 0);

    // 撤第二笔（四元组相同的父单）→ 重复撤单 +1，撤单笔数 +1。
    EXPECT_EQ(CancelOutcome::AllSent, session_->cancel_order(/*order_id=*/932));
    EXPECT_EQ(session_->compliance_counters().cancel_count, 3);
    EXPECT_EQ(session_->compliance_counters().duplicate_cancel_count, 1);

    // 监测不随开关（ADR 0070 决策 2）：关掉风控后再下一笔并撤掉，撤单笔数照样增长，
    // 重复撤单不再增长（它在开关后面）。
    session_->set_trading_rules(snapshot_with_auto_sequence(
        {dztrader::PositionEffect::CloseYesterday, dztrader::PositionEffect::CloseToday,
         dztrader::PositionEffect::Open},
        /*global_max_volume=*/0, /*risk_enabled=*/false));
    session_->set_compliance_config(/*risk_enabled=*/false, ComplianceThresholds{});
    session_->place_order(make_order("rb2701", dztrader::Direction::Short,
                                     dztrader::PositionEffect::Open,
                                     /*order_id=*/933, /*volume=*/5, /*price=*/3500.0));
    EXPECT_EQ(CancelOutcome::AllSent, session_->cancel_order(/*order_id=*/933));
    EXPECT_EQ(session_->compliance_counters().cancel_count, 4);
    EXPECT_EQ(session_->compliance_counters().duplicate_cancel_count, 1);
}

// ============================================================================
// #1310 / ADR 0098：下单失败补齐 `NOTIFY_UI`（本地拒单 / 风控 / 发送失败）
//
// 判据口径：每条失败路径恰好一条 `NOTIFY_UI`（经既有 notify 夹具捕获），级别固定 WARN；
// popup 按产生侧显式声明——本地输入/状态校验类 false（只进消息中心），风控拦截与发送失败
// true（常驻 toast）。正文必须带账户展示名/账户 ID、合约、订单号与原因关键词。既有
// ORDER_REPORT(REJECTED) 与落库语义由上面各用例继续钉住，这些用例只补通知断言。
// ============================================================================

TEST_F(TdPlaceOrderValidationTest, UnsupportedPriceTypeEmitsWarnNotificationWithoutPopup) {
    session_->set_account_display_name("测试账户");
    for (dztrader::PriceType pt :
         {dztrader::PriceType::Stop, dztrader::PriceType::Rfq, dztrader::PriceType::Unknown,
          static_cast<dztrader::PriceType>(99)}) {
        notifications_.clear();
        session_->place_order(make_req(pt));
        expect_single_warn_notification(
            /*expected_popup=*/false,
            {"下单失败", "测试账户", "acc1", "合约 IF2506", "订单号 42", "不支持的价格类型"});
    }
}

TEST_F(TdPlaceOrderValidationTest, UnsupportedPositionEffectEmitsWarnNotificationWithoutPopup) {
    session_->set_account_display_name("测试账户");
    notifications_.clear();
    session_->place_order(make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                   dztrader::PositionEffect::Unknown, /*order_id=*/100));
    expect_single_warn_notification(
        /*expected_popup=*/false,
        {"下单失败", "测试账户", "acc1", "合约 IF2506", "订单号 100", "不支持的开平标志"});
}

TEST_F(TdPlaceOrderValidationTest, UnsupportedDirectionEmitsWarnNotificationWithoutPopup) {
    session_->set_account_display_name("测试账户");
    notifications_.clear();
    session_->place_order(make_req(dztrader::PriceType::Limit, dztrader::Direction::Unknown,
                                   dztrader::PositionEffect::Open,
                                   /*order_id=*/201));
    expect_single_warn_notification(
        /*expected_popup=*/false,
        {"下单失败", "测试账户", "acc1", "合约 IF2506", "订单号 201", "不支持的方向"});
}

TEST_F(TdPlaceOrderValidationTest, NotReadyRejectionEmitsWarnNotificationWithoutPopup) {
    ASSERT_EQ(session_->state(), TdState::Idle);
    session_->set_account_display_name("测试账户");
    notifications_.clear();
    session_->place_order(make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                   dztrader::PositionEffect::Open,
                                   /*order_id=*/631));
    expect_single_warn_notification(
        /*expected_popup=*/false,
        {"下单失败", "测试账户", "acc1", "合约 IF2506", "订单号 631", "交易未就绪"});
    EXPECT_EQ(notifications_.front().message.find("Idle"), std::string::npos)
        << "notification prose must not expose the English state enum: "
        << notifications_.front().message;
    EXPECT_EQ(notifications_.front().message.find("交易未就绪:"), std::string::npos)
        << "notification prose must not reuse the ORDER_REPORT remark machine text: "
        << notifications_.front().message;
}

TEST_F(TdPlaceOrderValidationTest, TradingPausedRejectionEmitsWarnNotificationWithoutPopup) {
    enter_ready_with_instrument();
    session_->set_account_display_name("测试账户");
    session_->set_trading_paused(true);
    notifications_.clear();
    session_->place_order(make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                   dztrader::PositionEffect::Open,
                                   /*order_id=*/632));
    expect_single_warn_notification(
        /*expected_popup=*/false,
        {"下单失败", "测试账户", "acc1", "合约 IF2506", "订单号 632", "账户已暂停交易"});
}

TEST_F(TdPlaceOrderValidationTest, UnknownInstrumentRejectionEmitsWarnNotificationWithoutPopup) {
    enter_ready_with_instrument();
    session_->set_account_display_name("测试账户");
    notifications_.clear();
    dztrader::OrderReq req = make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                      dztrader::PositionEffect::Open, /*order_id=*/633);
    std::strcpy(req.instrument_id, "AG9999");
    session_->place_order(req);
    expect_single_warn_notification(
        /*expected_popup=*/false,
        {"下单失败", "测试账户", "acc1", "合约 AG9999", "订单号 633", "未知合约"});
}

TEST_F(TdPlaceOrderValidationTest, InvalidAutoRulesPlanFailureEmitsWarnNotificationWithoutPopup) {
    enter_ready_with_instrument();
    session_->set_account_display_name("测试账户");
    TradingRulesLayer global;
    global.auto_sequence = std::vector<dztrader::PositionEffect>{
        dztrader::PositionEffect::Open, dztrader::PositionEffect::CloseToday};
    session_->set_trading_rules(std::make_shared<const TradingRulesSnapshot>(
        global, TradingRulesLayerMap{}, TradingRulesLayerMap{}, /*account_risk_enabled=*/false));
    notifications_.clear();
    session_->place_order(make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                   dztrader::PositionEffect::Auto, /*order_id=*/634));
    expect_single_warn_notification(/*expected_popup=*/false,
                                    {"下单失败", "测试账户", "acc1", "合约 IF2506", "订单号 634",
                                     "下单规划失败", "AUTO 顺序表非法"});
}

TEST_F(TdPlaceOrderValidationTest, OptionAutoPlanFailureEmitsWarnNotificationWithoutPopup) {
    dztrader::ctp::test::InstrumentRowSeed seed;
    seed.instrument = "IO2609";
    seed.exchange_id = "CFFEX";
    seed.product_id = "IO";
    seed.product_class = THOST_FTDC_PC_Options;
    seed.price_tick = 0.2;
    session_->on_rsp_qry_instrument(dztrader::ctp::test::make_instrument_row(seed));
    session_->enter_ready_for_test();
    session_->set_account_display_name("测试账户");
    notifications_.clear();
    dztrader::OrderReq req = make_req(dztrader::PriceType::Limit, dztrader::Direction::Long,
                                      dztrader::PositionEffect::Auto, /*order_id=*/635);
    std::strcpy(req.instrument_id, "IO2609");
    session_->place_order(req);
    expect_single_warn_notification(/*expected_popup=*/false,
                                    {"下单失败", "测试账户", "acc1", "合约 IO2609", "订单号 635",
                                     "下单规划失败", "期权合约不支持 AUTO"});
}

}  // namespace
}  // namespace dztrader::ctp
