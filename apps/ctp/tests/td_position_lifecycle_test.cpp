/**
 * @file td_position_lifecycle_test.cpp
 * @brief 持仓快照生命周期的**会话级**行为（契约 td-data-sync §3/§7、ADR 0045/ADR 0046）。
 *
 * 为什么需要这个目标（与 `td_persist_writer_test` / `td_data_sync_integration_test` 的分工）：
 * 那两个目标只链 `PersistWriter` / `ReportFilter` / `DayLoad`，**没有** `AccountSession`；
 * 而本票 AC 的核心（查询失败不改表、完整成功查询整组替换、重复成功查询无差异不重建、
 * 日切只碰当日行）的决定点在
 * `AccountSession::on_rsp_qry_investor_position → apply_position_query` 里。在只有 Writer
 * 的目标里只能写一个「镜像生产顺序」的替身，断言会恒真——属
 * `docs/unit-test-standard.md` §1.1/§1.2 判定的失效测试形态。
 *
 * 因此本文件直连生产会话：真 SQLite 临时库 + 真 `PersistWriter` 线程 + 真 `AccountSession`，
 * 把 TdApi 从事件队列拿到的 `OnRspQryInvestorPositionField` **直接**喂给会话的公开 SPI 入口。
 *
 * **边界（诚实声明）**：本目标不调用生产 `open()`；会话经 `TestHarness` 的构造工厂在构造期
 * 注入假 `CThostFtdcTraderApi`（ADR 0085 / #906），出站请求由假 CTP 库记录在
 * `FakeCtpBackend` 的对应请求 vector 中、返回码按用例配置，常规响应由用例经公开 `on_*`
 * 入口注入。因此登录链的发送点（结算确认 / 合约 / 持仓 / 资金 / 结算单查询 / 认证 / 登录）
 * 与失败出口都能在无柜台环境驱动；本目标也驱动成功登录链走到 Ready 与两写入者 flush
 * 屏障（见 `LoginSuccessAndInstrumentQueryNotifyOnceAsInfo` /
 * `ReadyOnlyAfterBothWritersCommitted`），登录链的 flush/Ready 纯逻辑语义另由
 * `td_login_finalize_test`（纯逻辑）与 `td_data_sync_integration_test`（Writer 时序）覆盖。
 * 基准查询的**有限重试预算/失败态/ERROR 通知**：重试定时器只排定不触发，但预算判定、
 * `PositionQueryFailed` 失败态、定时器清理、通知与「失败链不碰表」都走真实代码（#790）。
 *
 * **#488 / #790 登录链后段失败**：结算确认与合约查询的发送走假 CTP 库的真实出站调用点
 * （`FakeCtpBackend::settlement_confirm_return_code` / `instrument_query_return_code` 等，
 * 请求记录在对应 vector 中），因此本目标覆盖两个失败出口的**全部调用点**：结算确认响应被拒
 * （含经 `OnRspError` 拒绝）/ 发送被拒 / 看门狗超时（#790 起超时重发一次、两次才继续登录并置
 * `settlement_unconfirmed`）/ 迟到响应的接受与陈旧响应丢弃（判据 = 会话代际 + 会话交易日，
 * 不再用 request_id），以及合约查询发送被拒 / 流控不误报 / `on_rsp_error` 错误响应 /
 * 加载 is_last 失败。状态摆位用 `advance_login_chain_for_test`（重放生产迁移，失败当场抛），
 * 超时收口两路都验：`expire_settlement_confirm_timeout_for_test`（注入收口）与缩时后真
 * `TimerQueue::tick()`（执行排定的回调本身）。不 sleep。
 *
 * **#458 运行期资金刷新**：生产上由登录收尾链进入 Ready，本目标用
 * `AccountSession::enter_ready_for_test` 注入同一状态迁移（纯状态机调用，不触网/不落库），
 * 确定性时钟由 `TestHarness` 的 `VirtualClock` 注入，运行期资金查询经假 CTP 库
 * `ReqQryTradingAccount` 发出并由后端记录；TimerQueue 的真实 tick 只在「0 延迟即可发送」
 * 用例里使用，其余用例直接调 `pump_query_lane` / `expire_runtime_query_timeout_for_test`
 * 注入确定时序，不 sleep。
 *
 * 确定性来源：每次断言前用 persist flush 屏障等末批提交（`wait_flush`），不用 sleep。
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <nlohmann/json.hpp>

#include <dztrader/core/timer_queue.h>
#include <dztrader/date_time/date.h>
#include <dztrader/platform/td_account_ops.h>  // dztrader::platform::TransferReq (#932 运行期资金刷新用例)
#include <dztrader/shm/common.h>
#include <dztrader/shm/named_semaphore.h>
#include <dztrader/shm/order_id_meta.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>
#include <dztrader/marketstore/market_db.h>  // ensure_market_db（#643 两个写入者的库夹具）
#include <dztrader/tdstore/trade_db.h>
#include <dztrader/structs.h>

#include "fake_ctp/fake_ctp_backend.h"
#include "td/td_account_session.h"
#include "td/td_events.h"
#include "persist_writers_fixture.h"
#include "td/td_persist_writer.h"
#include "instrument_row_fixture.h"
#include "shm_frame_reader.h"
#include "td_test_harness.h"
#include "test_temp_dir.h"
#include "test_util.h"

namespace dztrader::ctp {
namespace {

class TdPositionLifecycleTest : public ::testing::Test {
protected:
    std::filesystem::path dir_;
    std::string db_path_;
    std::string channel_name_;
    std::filesystem::path shm_dir_;

    std::unique_ptr<shm::NamedSemaphore> sem_;
    /// 帧读取器：Reader::create 从**创建时刻**的写位置开始读，必须在首个用例动作之前建好，
    /// 否则「组合持仓行不推帧」的断言会退化成空转（读到 0 帧恒真）。
    std::optional<shm::Reader> reader_;
    std::unique_ptr<shm::MultiWriter> writer_;
    std::unique_ptr<shm::OrderIdMeta> order_id_meta_;
    dztrader::ctp::test::TwoPersistWriters writers_;
    /// 登录日装载读取交易库（与 `td_scenario_fixture.h` 同口径；登录链用例需要非空提供者）。
    std::unique_ptr<SQLite::Database> read_db_;
    dztrader::core::TimerQueue timer_queue_;
    TdMpmcQueuePtr queue_;

    /// notify_ 收到的通知 (基准查询失败弹窗的唯一出口; 校验 level / popup / 文案).
    struct Notification {
        dztrader::NotifyLevel level = dztrader::NotifyLevel::Info;
        std::string message;
        bool popup = false;
    };
    std::vector<Notification> notifications_;

    /// account_state_cb 收到过的三态推送 (连接超时是唯一走这条直调路径的状态转移;
    /// 其余状态转移由 TdApi 主循环 sweep 推, 不经本回调)。
    std::vector<dztrader::AccountState> pushed_account_states_;

    /// 会话 + 假 CTP API / 测试后端装配（#906 / ADR 0085）。
    /// 声明在 notifications_ / pushed_account_states_ 之后：成员逆序析构时 harness_（及其
    /// 会话）先释放，notify lambda 捕获的 `this` 指向的容器仍存活。
    std::unique_ptr<test::TestHarness> harness_;
    AccountSession* session_ = nullptr;  ///< 便捷访问；生命周期由 harness_ 持有

    /// 假 CTP 测试后端：登录链 / 运行期查询的请求记录与返回码配置。
    test::FakeCtpBackend& backend() { return harness_->backend(); }
    const test::FakeCtpBackend& backend() const { return harness_->backend(); }

    /// 构造会话 (notify 转发到 notifications_; 各用例的重连/新会话也走这里).
    std::unique_ptr<test::TestHarness> make_harness(const std::string& account_id = "acc1") {
        return std::make_unique<test::TestHarness>(
            account_id, *order_id_meta_, *writer_, writers_.writers(), queue_, timer_queue_,
            [this](dztrader::AccountState state) { pushed_account_states_.push_back(state); },
            /*seq_allocator=*/nullptr,
            [this](dztrader::NotifyLevel level, const std::string& message, bool popup) {
                notifications_.push_back(Notification{level, message, popup});
            });
    }

    /// 无 account_state_cb 的独立装配（notify 为空或自定义；各会话独占 backend / 虚拟时钟）。
    std::unique_ptr<test::TestHarness> make_bare_harness(const std::string& account_id,
                                                         AccountNotifyFn notify = nullptr) {
        return std::make_unique<test::TestHarness>(
            account_id, *order_id_meta_, *writer_, writers_.writers(), queue_, timer_queue_,
            /*account_state_cb=*/nullptr, /*seq_allocator=*/nullptr, std::move(notify));
    }

    /// 销毁当前会话并重建一个（删户重加 / 盘中换柜台 / 日切重连）；调用方随后按需设交易日。
    void reset_session() {
        harness_.reset();
        harness_ = make_harness();
        session_ = &harness_->session();
    }

    /// 断言本次登录资金查询在基线之上**恰好**新增一笔并返回其在途 request id（假 CTP
    /// 后端记录，基线防止取到上一笔残留）。#898：登录资金响应要求回显真实在途 id
    /// （未发起时 id=0 被丢弃）；不捕获回填的用例要么断言静默失效（行根本不写），
    /// 要么无法证明响应确实被接受。
    int take_login_account_request_id(size_t baseline) {
        auto& requests = backend().trading_account_query_requests;
        EXPECT_EQ(requests.size(), baseline + 1)
            << "premise: a successful position query must initiate the login fund query";
        if (requests.size() != baseline + 1) {
            return -1;
        }
        return requests.back().request_id;
    }

    static constexpr int32_t kDay = 20735;  ///< 20261009（下面 SetUp 用真实日期派生校验）
    /// kDay 的 CTP 回报形态 (委托/成交回报的 TradingDay 字段是 8 位 "YYYYMMDD")。
    /// #423 起回报必须能自证等于会话交易日, 否则会被判死并请求登出 —— 正常回报用例
    /// 必须带对这一天, 否则断言不再是"持仓增量"而是"跨日拒绝"。
    static constexpr const char* kTradingDayText = "20261009";

    void SetUp() override {
        ASSERT_EQ(kDay, day(2026, 10, 9)) << "kDay constant drifted from 2026-10-09";
        ASSERT_EQ(dztrader::Date{kDay}.to_string("%Y%m%d"), std::string(kTradingDayText))
            << "kTradingDayText drifted from kDay";
        dir_ = dztrader::test::unique_temp_dir("dz_td_position_lifecycle_test");
        std::filesystem::create_directories(dir_);
        db_path_ = (dir_ / "trade.db").string();

        channel_name_ = dztrader::shm::test::unique_channel_name("dz_td_pos_lifecycle");
        shm_dir_ = dir_ / "shm";
        std::filesystem::create_directories(shm_dir_);
        const shm::ChannelConfig cfg{.channel_name = channel_name_,
                                     .shm_dir = shm_dir_,
                                     .meta_file_size = 4 * 1024 * 1024,
                                     .page_size = 1 * 1024 * 1024,
                                     .lock_memory = false,
                                     .prefetch_memory = false};
        auto meta = std::make_shared<shm::ChannelMeta>(shm::ChannelMeta::open_or_create(cfg));
        writer_ = std::make_unique<shm::MultiWriter>(shm::MultiWriter::create(meta, "td_pos_test"));
        order_id_meta_ = std::make_unique<shm::OrderIdMeta>(
            shm::OrderIdMeta::open_or_create("dz_order_id_pos_test", shm_dir_));
        sem_ = std::make_unique<shm::NamedSemaphore>(channel_name_ + "_sem");
        queue_ = std::make_shared<TdMpmcQueue>(sem_.get(), 1024);

        writers_.start(dir_);
        read_db_ = std::make_unique<SQLite::Database>(db_path_, SQLite::OPEN_READONLY);
        read_db_->exec("PRAGMA busy_timeout=5000");

        harness_ = make_harness();
        ASSERT_NE(harness_->fake_api(), nullptr)
            << "TestHarness must hold the fake CTP API created by the constructor factory";
        session_ = &harness_->session();
        session_->set_read_db_provider([this]() -> SQLite::Database* { return read_db_.get(); });
        // 交易日固定，避免断言随真实当天漂移（会话用它填 dztrader::PositionInfo.date）。
        session_->set_trading_day(kDay);
        // 帧读取器必须在任何写帧动作之前创建（见成员注释）。
        reader_.emplace(
            shm::Reader::create(channel_name_, shm_dir_, channel_name_ + ".lifecycle_reader"));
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

    double scalar_double(const std::string& sql) {
        SQLite::Database db(db_path_, SQLite::OPEN_READONLY);
        db.exec("PRAGMA busy_timeout=5000");
        SQLite::Statement q(db, sql);
        if (q.executeStep()) {
            return q.getColumn(0).getDouble();
        }
        return 0.0;
    }

    /// 行情库标量查询（#643：合约字典落在 market.db）。
    int64_t scalar_market_int(const std::string& sql) {
        SQLite::Database db(writers_.market_db_path(), SQLite::OPEN_READONLY);
        db.exec("PRAGMA busy_timeout=5000");
        SQLite::Statement q(db, sql);
        if (q.executeStep()) {
            return q.getColumn(0).getInt64();
        }
        return 0;
    }

    std::string scalar_market_text(const std::string& sql) {
        SQLite::Database db(writers_.market_db_path(), SQLite::OPEN_READONLY);
        db.exec("PRAGMA busy_timeout=5000");
        SQLite::Statement q(db, sql);
        if (q.executeStep()) {
            return q.getColumn(0).getString();
        }
        return {};
    }

    void raw_exec(const std::string& sql) {
        SQLite::Database db(db_path_, SQLite::OPEN_READWRITE);
        db.exec("PRAGMA busy_timeout=5000");
        db.exec(sql);
    }

    /// 开启合约落库 + 把会话摆到 LoadingInstruments + 发起合约查询，返回在途 request id
    /// （#624）。九条攒批用例共用同一段摆位，复制粘贴会让「某条忘了开 sync_instruments /
    /// 忘了断言 request id 非零」静默退化成恒真用例（§1.1 的失效形态）。
    int begin_instrument_load_with_sync() {
        session_->set_sync_instruments(true);
        session_->advance_login_chain_for_test(TdState::LoadingInstruments);
        return request_instrument_query_and_take_id();
    }

    /// 断言本次 `request_instrument_query_for_test` 真发出一笔并返回其 request id。
    int request_instrument_query_and_take_id() {
        auto& requests = backend().instrument_query_requests;
        const size_t baseline = requests.size();
        session_->request_instrument_query_for_test();
        EXPECT_EQ(requests.size(), baseline + 1) << "premise: the instrument query must be sent";
        if (requests.size() != baseline + 1) {
            return 0;
        }
        return requests.back().request_id;
    }

    /// 把会话从 `LoadingInstruments` 真实驱动到**结算单查询段**（#739）：合约 → 持仓 → 资金
    /// 三笔查询全走真会话 + 假 CTP 库（不连柜台、不 sleep，虚拟时钟越过 pacer 最小间隔）。
    ///
    /// 为什么抽成这里：登录收尾链在 #739 之后多了一段结算单查询，要验证「失败仍到 Ready」
    /// 必须先把收尾状态机推到 `kQuerySettlement`；三笔查询的摆位若各用例复制粘贴，会有一条
    /// 忘了推进、断言静默退化成恒真（unit-test-standard §1.1）。
    ///
    /// @param settlement_send_ret 结算单查询发送返回码（0 = 发出；-2 = 发送被拒）
    /// @param out_settlement_request_id 结算单查询在途 request id（未发出时 -1）
    void drive_login_chain_to_settlement_query(int settlement_send_ret,
                                               int* out_settlement_request_id) {
        *out_settlement_request_id = -1;
        // 假 CTP 后端的返回码：合约 / 持仓 / 资金查询发送成功，结算单查询按调用方指定。
        backend().instrument_query_return_code = 0;
        backend().position_query_return_code = 0;
        backend().trading_account_query_return_code = 0;
        backend().settlement_info_query_return_code = settlement_send_ret;
        session_->advance_login_chain_for_test(TdState::LoadingInstruments);

        const size_t instrument_baseline = backend().instrument_query_requests.size();
        session_->request_instrument_query_for_test();
        ASSERT_EQ(backend().instrument_query_requests.size(), instrument_baseline + 1)
            << "premise: the instrument query must be sent";
        const int instrument_request_id = backend().instrument_query_requests.back().request_id;
        ASSERT_GT(instrument_request_id, 0) << "premise: the instrument query must be sent";

        // 越过 pacer 最小发送间隔，让 is_last 收口后发起的持仓查询立即发出（不排定时器）。
        advance_clock(1100);
        CThostFtdcRspInfoField ok{};
        OnRspQryInstrumentField instrument_last =
            instrument_row("IF2506", "CFFEX", THOST_FTDC_PC_Futures, instrument_request_id);
        instrument_last.is_last = true;
        instrument_last.rsp_info = ok;
        const size_t position_baseline = backend().position_query_requests.size();
        session_->on_rsp_qry_instrument(instrument_last);
        ASSERT_EQ(backend().position_query_requests.size(), position_baseline + 1)
            << "premise: the position query must be sent";
        const int position_request_id = backend().position_query_requests.back().request_id;
        ASSERT_GT(position_request_id, 0) << "premise: the position query must be sent";

        advance_clock(1100);
        const size_t account_baseline = backend().trading_account_query_requests.size();
        const size_t detail_baseline = backend().position_detail_query_requests.size();
        OnRspQryInvestorPositionField position =
            position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, /*is_last=*/true);
        position.request_id = position_request_id;
        session_->on_rsp_qry_investor_position(position);
        ASSERT_EQ(backend().position_detail_query_requests.size(), detail_baseline + 1)
            << "premise: the position detail query must be sent after the aggregate snapshot";
        // 越过查询闸门最小间隔，让明细收口后发起的资金查询立即发出。
        advance_clock(1100);
        ASSERT_GE(deliver_empty_position_detail_last(), 0)
            << "premise: the position detail query must be in flight";
        ASSERT_EQ(backend().trading_account_query_requests.size(), account_baseline + 1)
            << "premise: the account query must be sent";
        const int account_request_id = backend().trading_account_query_requests.back().request_id;
        ASSERT_GT(account_request_id, 0) << "premise: the account query must be sent";

        advance_clock(1100);
        const size_t settlement_baseline = backend().settlement_info_query_requests.size();
        session_->on_rsp_qry_trading_account(
            trading_account_row(/*is_last=*/true, 100000.0, 85000.0, account_request_id));
        ASSERT_EQ(backend().settlement_info_query_requests.size(), settlement_baseline + 1)
            << "premise: the settlement query must be attempted";
        if (settlement_send_ret == 0) {
            *out_settlement_request_id = backend().settlement_info_query_requests.back().request_id;
            ASSERT_GT(*out_settlement_request_id, 0)
                << "premise: the settlement query must be in flight";
            // 查询发出：收尾链等 SPI 响应/看门狗, 停在结算单查询段 (9/10)。
            EXPECT_EQ(session_->state(), TdState::QueryingSettlement)
                << "the account query completion must enter the settlement query step";
            EXPECT_EQ(session_->state_machine().status().progress_current, 9);
        } else {
            // 发送被拒 = 非致命失败, 收尾链在同一调用栈内同步走完 -> Ready。
            EXPECT_EQ(session_->state(), TdState::Ready);
        }
    }

    /// #739：持仓快照/登录链用例驱动的收尾链会附带一笔结算单查询。这些用例不关心它，
    /// 用「成功但空正文」的响应收口 —— 保持「成功路径不产生任何通知」的既有强断言，
    /// 而不是把断言放宽成「没有 ERROR」。
    ///
    /// 显式让登录资金查询走发送被拒降级（保持旧夹具 api 缺失时的降级出口）从而进入结算单
    /// 查询段，并把结算单查询设为可发送、记录后端记录基线，供 `complete_...` 断言本次确实
    /// 新增一笔（防取到上一笔残留）。
    void allow_settlement_query_send() {
        // 持仓成功后的资金查询走发送被拒降级（保持旧夹具语义），从而进入结算单查询段。
        backend().trading_account_query_return_code = -1;
        backend().settlement_info_query_return_code = 0;
        settlement_query_baseline_ = backend().settlement_info_query_requests.size();
    }

    /// 把在途的结算单查询按成功收口（末尾一片、空正文 → 不落库、不通知）。
    void complete_settlement_query() {
        auto& requests = backend().settlement_info_query_requests;
        ASSERT_EQ(requests.size(), settlement_query_baseline_ + 1)
            << "premise: the settlement query must be in flight";
        const int request_id = requests.back().request_id;
        ASSERT_GT(request_id, 0) << "premise: the settlement query must be in flight";
        session_->on_rsp_qry_settlement_info(
            settlement_statement_row("", request_id, /*is_last=*/true));
    }

    /// 结算单查询请求记录基线（`allow_settlement_query_send()` 写入）。
    size_t settlement_query_baseline_ = 0;

    /// 一条结算单查询响应：`content` 分片，`is_last` 标记最后一片（#739）。
    static OnRspQrySettlementInfoField settlement_statement_row(const char* content,
                                                                int request_id,
                                                                bool is_last,
                                                                int sequence_no = 1) {
        OnRspQrySettlementInfoField f{};
        CThostFtdcSettlementInfoField info{};
        std::strcpy(info.TradingDay, kTradingDayText);
        std::strcpy(info.BrokerID, "9999");
        std::strcpy(info.CurrencyID, "CNY");
        std::strcpy(info.Content, content);
        info.SettlementID = 7;
        info.SequenceNo = sequence_no;
        f.settlement_info = info;
        CThostFtdcRspInfoField ok{};
        ok.ErrorID = 0;
        f.rsp_info = ok;
        f.is_last = is_last;
        f.request_id = request_id;
        f.account_id = "acc1";
        return f;
    }

    /// 等两个 persist 队列都排空且末批已提交（确定性同步点，不用 sleep）。
    ///
    /// #643 起数据分两个库：交易行在 trade.db、合约字典在 market.db，各有独立队列。
    /// 断言前必须两边都排空，否则「合约行已落库」的断言会读到市场写入者还没提交的中间态。
    void flush_persist() {
        const uint64_t trade_token = writers_.trade().enqueue_flush_signal();
        ASSERT_TRUE(writers_.trade().wait_flush(trade_token, std::chrono::seconds(5)));
        const uint64_t market_token = writers_.market().enqueue_flush_signal();
        ASSERT_TRUE(writers_.market().wait_flush(market_token, std::chrono::seconds(5)));
    }

    /// 一条持仓查询响应行（`volume` 为总持仓、`yd` 为**当前**昨仓；`cost` 为持仓成本金额）。
    /// CTP 字段按 ADR 0049 口径填：`TodayPosition` = 当前今仓 = volume - yd，
    /// `YdPosition` = 交易日开始时静态昨仓（默认取 `yd`，即当日未平昨；`yd_static` 显式给
    /// 已平昨的场景）。`posi_direction` 缺省 = CTP 多('2')：本 fixture 全仓按多头语义断言，
    /// 必须显式给（未知方向现在落成 UNKNOWN 且整行被丢弃，不再兜成多头）。
    static OnRspQryInvestorPositionField position_row(const std::string& instrument,
                                                      int32_t volume,
                                                      int32_t yd,
                                                      double cost,
                                                      bool is_last,
                                                      char posi_direction = THOST_FTDC_PD_Long,
                                                      const char* exchange_id = "CFFEX",
                                                      int32_t yd_static = -1,
                                                      double open_cost = -1.0,
                                                      double pre_settlement = -1.0) {
        OnRspQryInvestorPositionField f{};
        CThostFtdcInvestorPositionField p{};
        std::strcpy(p.InstrumentID, instrument.c_str());
        std::strcpy(p.ExchangeID, exchange_id);
        std::strcpy(p.InvestorID, "acc1");
        p.Position = volume;
        p.TodayPosition = volume - yd;
        p.YdPosition = yd_static >= 0 ? yd_static : yd;
        p.PositionCost = cost;
        p.OpenCost = open_cost >= 0.0 ? open_cost : cost;
        p.PreSettlementPrice = pre_settlement >= 0.0 ? pre_settlement : 0.0;
        p.PosiDirection = posi_direction;
        f.investor_position = p;
        f.is_last = is_last;
        // 会话用 `request_id != position_request_id()`（查询通道持仓在途号）丢弃迟到响应。
        // 未登录时该在途号保持初值 0，故测试响应统一用 0——**不设成 0 的
        // 响应会被整条丢弃，断言就退化成恒真**（本文件第一版踩过）。
        f.request_id = 0;
        f.account_id = "acc1";
        // #885: 2026-12-14 实盘样本确认成功持仓分片（含末片）pRspInfo 为 nullptr；
        // 默认夹具按真实形态留空，空 rsp_info 不是错误信号。显式带干净
        // rsp_info(ErrorID=0) 的成功形态由 PositionQueryEmptyPointerFinalChunkWithoutErrorIsSuccess
        // 单独覆盖。
        f.rsp_info.reset();
        return f;
    }

    /// 一条**失败**的持仓查询 is_last（带 ErrorID）。
    static OnRspQryInvestorPositionField failed_position_query() {
        OnRspQryInvestorPositionField f{};
        CThostFtdcRspInfoField info{};
        info.ErrorID = 31;
        std::strcpy(info.ErrorMsg, "query failed");
        f.rsp_info = info;
        f.is_last = true;
        f.request_id = 0;  // 同 position_row：不匹配就被丢弃（恒真陷阱）
        f.account_id = "acc1";
        return f;
    }

    /// 一条**成功**的资金查询响应（`is_last` 收口；金额可指定，默认值 = 常见形态）。
    static OnRspQryTradingAccountField trading_account_row(bool is_last,
                                                           double balance = 100000.0,
                                                           double available = 85000.0,
                                                           int request_id = 0) {
        OnRspQryTradingAccountField f{};
        CThostFtdcTradingAccountField a{};
        std::strcpy(a.AccountID, "acc1");
        a.Balance = balance;
        a.Available = available;
        a.CurrMargin = 15000.0;
        f.trading_account = a;
        f.is_last = is_last;
        f.request_id = request_id;
        f.account_id = "acc1";
        return f;
    }

    /// 一轮「成功」的持仓查询：先逐行，再 is_last 收口（生产响应的真实形态）。
    void feed_position_snapshot(const std::vector<OnRspQryInvestorPositionField>& rows) {
        for (size_t i = 0; i < rows.size(); ++i) {
            session_->on_rsp_qry_investor_position(rows[i]);
        }
        // 空快照 = 只有 is_last（全平后的查询形态）。
        if (rows.empty()) {
            session_->on_rsp_qry_investor_position(position_row("", 0, 0, 0.0, /*is_last=*/true));
        }
        flush_persist();
    }

    /// 经假 CTP 后端的默认登录链（含持仓聚合 + 持仓明细）走到 Ready（虚拟时钟推进）。
    void drive_login_to_ready_with_backend() {
        session_->advance_login_chain_for_test(TdState::Connected);
        session_->request_authenticate_for_test();
        ASSERT_TRUE(harness_->pump_until([this] { return session_->is_ready(); }))
            << "the login chain must reach Ready through the fake CTP pump";
        ASSERT_EQ(session_->state(), TdState::Ready);
    }

    /// 快期对照样本（cu2701 空头）：昨仓 4 手开仓价 92420/92410/92420×2（均价 92417.5），
    /// 昨结算 94920、乘数 5。聚合快照只有 4 手均价 + 逐笔明细行；明细行可按需删改用于
    /// 对账降级用例。
    test::FakePositionDetailSeed cu2701_detail(const char* trade_id,
                                               int32_t volume,
                                               double open_price) {
        test::FakePositionDetailSeed d;
        d.instrument_id = "cu2701";
        d.exchange_id = "SHFE";
        d.direction = THOST_FTDC_D_Sell;
        d.open_date = "20261008";
        d.trade_id = trade_id;
        d.volume = volume;
        d.open_price = open_price;
        return d;
    }

    void seed_cu2701_backend(bool with_details) {
        test::FakeInstrumentSeed inst;
        inst.instrument_id = "cu2701";
        inst.exchange_id = "SHFE";
        inst.volume_multiple = 5;
        backend().instruments = {inst};
        test::FakePositionSeed pos;
        pos.instrument_id = "cu2701";
        pos.exchange_id = "SHFE";
        pos.posi_direction = THOST_FTDC_PD_Short;
        pos.position = 4;
        pos.today_position = 0;
        pos.yd_position = 4;
        pos.position_cost = 4.0 * 5.0 * 94920.0;
        pos.open_cost = 4.0 * 5.0 * 92417.5;
        pos.pre_settlement_price = 94920.0;
        backend().positions = {pos};
        if (with_details) {
            backend().position_details = {cu2701_detail("286251", 1, 92420.0),
                                          cu2701_detail("286508", 1, 92410.0),
                                          cu2701_detail("286588", 2, 92420.0)};
        }
    }

    /// 注入快期 21:15（seq≤590）前的四笔成交：两笔今开 @95540、平今 1 @95560、
    /// 平昨 1 @95500。FIFO 扣最早 92420 后剩 3 手昨仓 + 1 手今仓。
    void apply_cu2701_close_sequence() {
        session_->on_rtn_trade(trade_row("cu2701", "T101", 1, 95540.0, "SHFE", THOST_FTDC_D_Sell));
        session_->on_rtn_trade(trade_row("cu2701", "T102", 1, 95540.0, "SHFE", THOST_FTDC_D_Sell));
        OnRtnTradeField close_today =
            trade_row("cu2701", "T103", 1, 95560.0, "SHFE", THOST_FTDC_D_Buy);
        close_today.trade.OffsetFlag = THOST_FTDC_OF_CloseToday;
        session_->on_rtn_trade(close_today);
        OnRtnTradeField close_yd =
            trade_row("cu2701", "T104", 1, 95500.0, "SHFE", THOST_FTDC_D_Buy);
        close_yd.trade.OffsetFlag = THOST_FTDC_OF_CloseYesterday;
        session_->on_rtn_trade(close_yd);
        flush_persist();
    }

    /// 交付「无明细行」的成功末片（默认明细种子为空 = 聚合回退），返回在途明细请求 id；
    /// 尚未发出明细查询时返回 -1。调用方需已越过 QueryPacer 最小间隔（后续资金查询立即发出）。
    int deliver_empty_position_detail_last() {
        auto& requests = backend().position_detail_query_requests;
        if (requests.empty()) return -1;
        OnRspQryInvestorPositionDetailField detail{};
        CThostFtdcRspInfoField ok{};
        ok.ErrorID = 0;
        detail.rsp_info = ok;
        detail.request_id = requests.back().request_id;
        detail.is_last = true;
        detail.account_id = "acc1";
        session_->on_rsp_qry_investor_position_detail(detail);
        return detail.request_id;
    }

    /// 一条结算单确认响应 (#790)。`confirm_date` = 柜台确认日期（"YYYYMMDD"；nullptr =
    /// 响应不带实体、无交易日可读）；`error_id` != 0 = 柜台拒绝。
    /// 响应接受判据 = 会话代际 + 同一会话交易日（`ConfirmDate` 与会话交易日比对），
    /// 所以要构造「被接受」的成功响应必须带对 `confirm_date`。
    static OnRspSettlementInfoConfirmField settlement_confirm_response(int request_id,
                                                                       int error_id,
                                                                       const char* confirm_date,
                                                                       const char* error_msg = "") {
        OnRspSettlementInfoConfirmField f{};
        if (confirm_date != nullptr) {
            CThostFtdcSettlementInfoConfirmField info{};
            std::strcpy(info.ConfirmDate, confirm_date);
            std::strcpy(info.AccountID, "acc1");
            f.settlement_info_confirm = info;
        }
        CThostFtdcRspInfoField rsp{};
        rsp.ErrorID = error_id;
        std::strcpy(rsp.ErrorMsg, error_msg);
        f.rsp_info = rsp;
        f.request_id = request_id;
        f.account_id = "acc1";
        return f;
    }

    /// 一条合约查询响应行（`product_class` 决定套利/组合判定；缺省 = 普通期货）。
    /// 未登录会话里 `on_rsp_qry_instrument` 的数据行也会写进合约映射表（is_last 才要求
    /// LoadingInstruments 状态），用它给会话注入 product_class。字段集收敛在共享头
    /// `instrument_row_fixture.h`（与 `td_place_order_validation_test` 共用，§5.4）；本文件
    /// 只关心合约码 / 交易所 / product_class / request_id，其余取种子默认值。
    static OnRspQryInstrumentField instrument_row(const std::string& instrument,
                                                  const char* exchange_id,
                                                  char product_class = THOST_FTDC_PC_Futures,
                                                  int request_id = 0,
                                                  int32_t volume_multiple = 300) {
        dztrader::ctp::test::InstrumentRowSeed seed;
        seed.instrument = instrument;
        seed.exchange_id = exchange_id;
        seed.product_class = product_class;
        seed.request_id = request_id;
        seed.volume_multiple = volume_multiple;
        return dztrader::ctp::test::make_instrument_row(seed);
    }

    /// 登记一条合约（会话据 product_class 判定套利/组合合约）。
    void register_instrument(const std::string& instrument,
                             const char* exchange_id,
                             char product_class = THOST_FTDC_PC_Futures,
                             int32_t volume_multiple = 300) {
        session_->on_rsp_qry_instrument(
            instrument_row(instrument, exchange_id, product_class, 0, volume_multiple));
        flush_persist();
    }

    /// 一条成交回报（缺省 = 开仓买; 套利/单腿用例共用）。
    static OnRtnTradeField trade_row(const std::string& instrument,
                                     const char* trade_id,
                                     int32_t volume = 1,
                                     double price = 3900.0,
                                     const char* exchange_id = "CFFEX",
                                     char direction = THOST_FTDC_D_Buy) {
        OnRtnTradeField f{};
        std::strcpy(f.trade.InstrumentID, instrument.c_str());
        std::strcpy(f.trade.ExchangeID, exchange_id);
        std::strcpy(f.trade.TradeID, trade_id);
        std::strcpy(f.trade.TradeTime, "10:00:00");
        // #423: 回报必须自证属于当前会话交易日, 正常路径用例一律带会话交易日。
        std::strcpy(f.trade.TradingDay, kTradingDayText);
        f.trade.Direction = direction;
        f.trade.OffsetFlag = THOST_FTDC_OF_Open;
        f.trade.Volume = volume;
        f.trade.Price = price;
        f.account_id = "acc1";
        return f;
    }

    /// 一条委托回报（缺省 = 买开限价挂单；TradingDay 可覆盖以构造跨日/空/非法场景）。
    static OnRtnOrderField order_row(const std::string& instrument,
                                     const char* order_ref,
                                     const char* trading_day = kTradingDayText,
                                     char status = THOST_FTDC_OST_NoTradeQueueing) {
        OnRtnOrderField f{};
        std::strcpy(f.order.BrokerID, "9999");
        std::strcpy(f.order.InvestorID, "acc1");
        std::strcpy(f.order.InstrumentID, instrument.c_str());
        std::strcpy(f.order.OrderRef, order_ref);
        std::strcpy(f.order.ExchangeID, "CFFEX");
        std::strcpy(f.order.TradingDay, trading_day);
        std::strcpy(f.order.InsertTime, "09:30:45");
        f.order.Direction = THOST_FTDC_D_Buy;
        f.order.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
        f.order.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
        f.order.OrderStatus = status;
        f.order.LimitPrice = 3900.0;
        f.order.VolumeTotalOriginal = 1;
        f.account_id = "acc1";
        return f;
    }

    /// 读出 reader_ 里新增的帧并一次分类：Reader 只前进不回头，分两次读会把后一类的帧漏掉
    /// （帧读取/解码的共享实现见 shm_frame_reader.h）。
    struct FrameInstruments {
        std::vector<std::string> positions;
        std::vector<std::string> trades;
        std::vector<std::string> orders;
        std::vector<std::string> funds;
    };
    FrameInstruments read_frame_instruments() {
        const auto frames = dztrader::test::read_frames(*reader_);
        return FrameInstruments{dztrader::test::position_frame_instruments(frames),
                                dztrader::test::trade_frame_instruments(frames),
                                dztrader::test::order_frame_instruments(frames),
                                dztrader::test::trading_account_frame_accounts(frames)};
    }

    static bool contains(const std::vector<std::string>& values, const std::string& needle) {
        return std::find(values.begin(), values.end(), needle) != values.end();
    }

    // === 运行期资金刷新夹具（ADR 0055 / #458） ===

    /// 预期运行期资金查询真正发出（不改变状态；未 Ready 用例也用它验证「不置脏」）。
    /// 确定性虚拟时钟由 TestHarness 构造期注入；返回码显式置 0（同一 backend 可能已被登录链
    /// 步骤改成 -1）。
    void enable_runtime_fund_query_send() { backend().trading_account_query_return_code = 0; }

    /// 把会话推进到 Ready（生产由登录收尾链进入），并让运行期资金查询可发送。
    void enable_runtime_fund_refresh(bool position_ok = true) {
        enable_runtime_fund_query_send();
        session_->enter_ready_for_test(position_ok);
    }

    /// 运行期资金刷新发出的查询记录（假 CTP 后端的 `trading_account_query_requests`；与登录链
    /// 资金查询共用该 vector，先发登录资金查询的用例须用基线或先清空来隔离）。
    std::vector<test::FakeTradingAccountQueryRequest>& sent_fund_queries() {
        return backend().trading_account_query_requests;
    }

    /// 推进 TestHarness 虚拟时钟（毫秒；不 sleep、不读真实时间）。
    void advance_clock(int64_t ms) { harness_->advance_clock(std::chrono::milliseconds(ms)); }

    static std::string padded(int64_t n, size_t width) {
        std::string text = std::to_string(n);
        if (text.size() < width) text.insert(0, width - text.size(), '0');
        return text;
    }

    void trigger_order_event(int64_t n) {
        const std::string ref = padded(n, 12);
        session_->on_rtn_order(order_row("IF2506", ref.c_str()));
    }

    void trigger_trade_event(int64_t n) {
        const std::string trade_id = padded(n, 8);
        session_->on_rtn_trade(trade_row("IF2506", trade_id.c_str()));
    }

    /// 一笔真实发往假 CTP 后端的出金请求（登记在途）：平台 `request_id` 与 CTP `nRequestID`。
    struct TransferInFlight {
        int32_t platform_request_id = 0;
        int ctp_request_id = 0;
    };

    /// 经生产入口 `AccountSession::request_transfer` 发一笔出金（202002）并登记在途。
    /// #932 新语义：OnRsp 必须命中在途才写失败 RSP 并置脏资金刷新（旧 helper 直接喂
    /// 无在途 OnRsp 会被丢弃）。
    TransferInFlight send_transfer_request(int32_t platform_request_id, double amount) {
        platform::TransferReq req;
        req.account_id = "acc1";
        req.trade_code = "202002";
        req.bank_id = "1";
        req.bank_account = "6222020200112233";
        req.bank_password = "bank-secret";
        req.future_password = "future-secret";
        req.currency_id = "CNY";
        req.trade_amount = amount;
        req.cust_type = 0;
        req.request_id = platform_request_id;
        EXPECT_TRUE(session_->request_transfer(req).empty())
            << "premise: Ready session must accept the transfer request";
        auto& requests = backend().from_future_to_bank_requests;
        if (requests.empty()) {
            return {};
        }
        return TransferInFlight{platform_request_id, requests.back().request_id};
    }

    /// 出金 RSP 失败路径（命中在途 `nRequestID`）：写失败 RSP 并置脏运行期资金刷新。
    void trigger_transfer_rsp() {
        const TransferInFlight in_flight = send_transfer_request(/*platform_request_id=*/1, 1000.0);
        OnRspFromFutureToBankByFutureField f{};
        f.req_transfer = CThostFtdcReqTransferField{};
        std::strcpy(f.req_transfer->TradeCode, "202002");
        f.req_transfer->TradeAmount = 1000.0;
        f.rsp_info = CThostFtdcRspInfoField{};
        f.rsp_info->ErrorID = 1;
        std::strcpy(f.rsp_info->ErrorMsg, "transfer rejected");
        f.request_id = in_flight.ctp_request_id;
        f.is_last = true;
        f.account_id = "acc1";
        session_->on_rsp_future_to_bank(f);
    }

    /// 出金 RTN 成功路径（带平台 request_id 回显）：写 RTN 并置脏运行期资金刷新。
    void trigger_transfer_rtn() {
        const TransferInFlight in_flight = send_transfer_request(/*platform_request_id=*/2, 2000.0);
        OnRtnFromFutureToBankByFutureField f{};
        std::strcpy(f.rsp_transfer.TradeCode, "202002");
        f.rsp_transfer.TradeAmount = 2000.0;
        f.rsp_transfer.RequestID = in_flight.platform_request_id;
        f.rsp_transfer.ErrorID = 0;
        f.rsp_transfer.TransferStatus = THOST_FTDC_TRFS_Normal;
        std::strcpy(f.rsp_transfer.TradeTime, "10:00:00");
        f.account_id = "acc1";
        session_->on_rtn_future_to_bank(f);
    }

    /// 按运行期在途 request id 收口一笔成功资金响应。
    void feed_fund_response(int request_id, double balance = 100000.0) {
        session_->on_rsp_qry_trading_account(
            trading_account_row(/*is_last=*/true, balance, 85000.0, request_id));
    }

    /// 当日持仓行（让资金行的「锚点日不前进」断言有对照；生产上由登录链写入）。
    void seed_today_position_row() {
        raw_exec(
            "INSERT INTO positions (account_id, date, instrument_id, exchange_id, direction, "
            "volume,"
            " frozen_volume, today_volume, yd_volume, price, seq, gateway)"
            " VALUES ('acc1','20261009','IF2506','CFFEX',1,2,0,1,1,3900.0,20,'dztd_test')");
    }
};

// ============================================================================
// AC: 查询失败保持上次已知快照（不改表、不清零、不预置 0）
// ============================================================================

TEST_F(TdPositionLifecycleTest, FailedQueryTouchesNothingAndKeepsPreviousSnapshot) {
    // 上一交易日的"上次已知快照"（跨会话保留的形态）与当日既有行。
    raw_exec(
        "INSERT INTO positions (account_id, date, instrument_id, exchange_id, direction, volume,"
        " frozen_volume, today_volume, yd_volume, price, seq, gateway)"
        " VALUES ('acc1','20261008','IF2506','CFFEX',1,5,0,5,0,3900.0,10,'dztd_test')");
    raw_exec(
        "INSERT INTO positions (account_id, date, instrument_id, exchange_id, direction, volume,"
        " frozen_volume, today_volume, yd_volume, price, seq, gateway)"
        " VALUES ('acc1','20261009','IF2506','CFFEX',1,3,0,3,0,3910.0,20,'dztd_test')");

    session_->on_rsp_qry_investor_position(failed_position_query());
    flush_persist();

    // 查询失败不改表：当日行 seq/内容完全不变，历史行不动，也没有新增的行。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions"), 2);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE date='20261009'"), 3);
    EXPECT_EQ(scalar_int("SELECT seq FROM positions WHERE date='20261009'"), 20)
        << "a failed query must not rewrite seq or content";
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE date='20261008'"), 5);
    EXPECT_EQ(scalar_int("SELECT seq FROM positions WHERE date='20261008'"), 10);
}

TEST_F(TdPositionLifecycleTest, FailedQueryOnEmptyDayWritesNoPlaceholderRows) {
    // 当日无行、只有上一交易日快照 → 失败查询不得预置 0 行（ADR 0045 决策 3）。
    raw_exec(
        "INSERT INTO positions (account_id, date, instrument_id, exchange_id, direction, volume,"
        " frozen_volume, today_volume, yd_volume, price, seq, gateway)"
        " VALUES ('acc1','20261008','IF2506','CFFEX',1,5,0,5,0,3900.0,10,'dztd_test')");

    session_->on_rsp_qry_investor_position(failed_position_query());
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 0)
        << "login/query failure must not pre-write volume=0 rows for the current day";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261008'"), 1);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE date='20261008'"), 5);
}

TEST_F(TdPositionLifecycleTest, FailedPositionQuerySuppressesFundRowSoAnchorDayStays) {
    // 契约 ADR 0045 决策 4 / ADR 0046 的跨表不变量：**资金行只在持仓查询成功之后写入**。
    // 若持仓失败仍写资金当日行，锚点日（两快照表 MAX(date)）会被单独推进到当日，
    // 而 positions 当日无行 → 持仓 REST 返回空数组 = 假空仓（ADR 0045 决策 3 的最危险形态）。
    // #898：登录资金响应要求登录资金查询在途号（`QueryChannel::login_account_request_id()`）
    // 非 0，未发起时 id=0 的响应在入口
    // 即被丢弃、走不到 `apply_trading_account_row` 的守卫——原「失败查询 + id=0 资金响应」
    // 形态会退化成恒真断言。这里改走运行期分支：真实发起运行期资金查询拿到在途 id，再用
    // 该 id 回填响应，证明响应确实进入唯一写入点并命中 `position_query_ok_ == false` 守卫。
    raw_exec(
        "INSERT INTO positions (account_id, date, instrument_id, exchange_id, direction, volume,"
        " frozen_volume, today_volume, yd_volume, price, seq, gateway)"
        " VALUES ('acc1','20261008','IF2506','CFFEX',1,5,0,5,0,3900.0,10,'dztd_test')");

    enable_runtime_fund_query_send();
    session_->enter_ready_for_test(/*position_ok=*/false);
    session_->request_fund_refresh();
    session_->pump_query_lane();
    ASSERT_EQ(sent_fund_queries().size(), 1u)
        << "premise: the runtime fund query must be sent to obtain a real request id";
    const int request_id = sent_fund_queries().back().request_id;
    ASSERT_GT(request_id, 0);
    feed_fund_response(request_id);
    flush_persist();

    // 资金当日行**不得写入**——否则锚点日被推到当日。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 0)
        << "fund row must not be written when the position query failed (ADR 0045 decision 4)";
    // 锚点日仍是上一成功日 = 两快照表 MAX(date) 都停在 10-08。
    EXPECT_EQ(scalar_int("SELECT MAX(date) FROM positions"), 20261008);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0);
}

TEST_F(TdPositionLifecycleTest, SuccessfulPositionQueryAllowsFundRowSameDay) {
    // 反面对照：持仓成功后资金行与持仓行同日（锚点推进时持仓行集已一致）。
    backend().trading_account_query_return_code = 0;
    const size_t account_baseline = sent_fund_queries().size();
    feed_position_snapshot({position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, /*is_last=*/true)});
    const int account_request_id = take_login_account_request_id(account_baseline);
    ASSERT_GT(account_request_id, 0)
        << "premise: a successful position query must initiate the login fund query";
    session_->on_rsp_qry_trading_account(
        trading_account_row(/*is_last=*/true, 100000.0, 85000.0, account_request_id));
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1)
        << "after a successful position query the fund row joins the same anchor day";
    EXPECT_EQ(scalar_int("SELECT MAX(date) FROM positions"),
              scalar_int("SELECT MAX(date) FROM trading_accounts"));
}

// ============================================================================
// AC: 完整成功查询 → 整组原子替换（历史行不变、消失的合约被删）
// ============================================================================

TEST_F(TdPositionLifecycleTest, SuccessfulQueryReplacesWholeDayGroupAndKeepsHistory) {
    // 当日旧行：IF2506（仍在新快照里）+ rb2510（新快照里已消失 → 必须被删）。
    raw_exec(
        "INSERT INTO positions (account_id, date, instrument_id, exchange_id, direction, volume,"
        " frozen_volume, today_volume, yd_volume, price, seq, gateway)"
        " VALUES ('acc1','20261009','IF2506','CFFEX',1,9,0,9,0,3800.0,20,'dztd_test')");
    raw_exec(
        "INSERT INTO positions (account_id, date, instrument_id, exchange_id, direction, volume,"
        " frozen_volume, today_volume, yd_volume, price, seq, gateway)"
        " VALUES ('acc1','20261009','rb2510','SHFE',1,4,0,4,0,3500.0,21,'dztd_test')");
    // 历史交易日行不参与重建。
    raw_exec(
        "INSERT INTO positions (account_id, date, instrument_id, exchange_id, direction, volume,"
        " frozen_volume, today_volume, yd_volume, price, seq, gateway)"
        " VALUES ('acc1','20261008','rb2510','SHFE',1,9,0,9,0,3400.0,5,'dztd_test')");

    // 成功快照 = IF2506 多 2（今 1 + 昨 1）。
    backend().trading_account_query_return_code = -1;  // 资金查询发送被拒 → 失败降级（旧夹具语义）
    feed_position_snapshot({position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, /*is_last=*/true)});

    // 当日整组只剩 IF2506；消失的 rb2510 被删除（不产生幽灵持仓）。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT instrument_id FROM positions WHERE date='20261009'"), "IF2506");
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE date='20261009'"), 2);
    EXPECT_EQ(scalar_int("SELECT today_volume FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT yd_volume FROM positions WHERE date='20261009'"), 1);
    // 历史交易日行不可变。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261008'"), 1);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE date='20261008'"), 9);
    EXPECT_EQ(scalar_int("SELECT seq FROM positions WHERE date='20261008'"), 5);
}

// ============================================================================
// AC(#411): 今昨按 TodayPosition 计算（YdPosition 是静态昨仓，不得用于当前昨仓）
// ============================================================================

TEST_F(TdPositionLifecycleTest, QueryAggregationUsesTodayPositionNotStaticYdPosition) {
    // CTP 单行（非 SHFE/INE）：开盘昨仓 6，盘中开 6 手今仓、平昨 2 手 →
    // Position=10 / TodayPosition=6 / YdPosition=6（静态）。当前应为 今 6 / 昨 4。
    backend().trading_account_query_return_code = -1;  // 资金查询发送被拒 → 失败降级（旧夹具语义）
    feed_position_snapshot({position_row("IF2506", 10, 4, 10.0 * 300.0 * 3900.0, /*is_last=*/true,
                                         THOST_FTDC_PD_Long, /*exchange_id=*/"CFFEX",
                                         /*yd_static=*/6)});
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE date='20261009'"), 10);
    EXPECT_EQ(scalar_int("SELECT today_volume FROM positions WHERE date='20261009'"), 6);
    EXPECT_EQ(scalar_int("SELECT yd_volume FROM positions WHERE date='20261009'"), 4)
        << "current yd = Position - TodayPosition, not the static YdPosition (6)";
}

TEST_F(TdPositionLifecycleTest, DceGenericCloseSequenceKeepsTodayBucket) {
    // SimNow 实盘样本（jm2701，2026-12-25）：基准空 15 手全昨仓；随后两笔通用 Close 平仓
    // 都按 DCE 先开先平扣减昨仓，卖开 1 手留在今仓。最终应为 总 14 / 今 1 / 昨 13；
    // 若按今→昨溢出，会写成 总 14 / 今 0 / 昨 14。
    register_instrument("jm2701", "DCE", THOST_FTDC_PC_Futures, 60);
    backend().trading_account_query_return_code = -1;  // 资金查询发送被拒 → 失败降级
    feed_position_snapshot({position_row("jm2701", 15, 15, 15.0 * 60.0 * 1539.0, /*is_last=*/true,
                                         THOST_FTDC_PD_Short, /*exchange_id=*/"DCE")});
    (void)read_frame_instruments();  // 丢弃基准帧，只看成交增量

    auto close_first = trade_row("jm2701", "T001", 1, 1534.0, "DCE", THOST_FTDC_D_Buy);
    close_first.trade.OffsetFlag = THOST_FTDC_OF_Close;
    session_->on_rtn_trade(close_first);
    session_->on_rtn_trade(trade_row("jm2701", "T002", 1, 1536.0, "DCE", THOST_FTDC_D_Sell));
    auto close_second = trade_row("jm2701", "T003", 1, 1537.0, "DCE", THOST_FTDC_D_Buy);
    close_second.trade.OffsetFlag = THOST_FTDC_OF_Close;
    session_->on_rtn_trade(close_second);
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE instrument_id='jm2701' AND"
                         " direction=-1"),
              14);
    EXPECT_EQ(scalar_int("SELECT today_volume FROM positions WHERE instrument_id='jm2701' AND"
                         " direction=-1"),
              1);
    EXPECT_EQ(scalar_int("SELECT yd_volume FROM positions WHERE instrument_id='jm2701' AND"
                         " direction=-1"),
              13);
    // 双均价（ADR 0092）：两次平仓都按先开先平扣成本，最后剩 13 手昨仓 @1539 +
    // 1 手今仓 @1536 → 均价 = 21543 / 14；旧实现平仓不改价会停在 1538.8。
    const auto frames = dztrader::test::read_frames(*reader_);
    const auto pos =
        dztrader::test::last_position_frame(frames, "jm2701", dztrader::Direction::Short);
    ASSERT_TRUE(pos.has_value());
    const double expected = 21543.0 / 14.0;
    EXPECT_DOUBLE_EQ(pos->price, expected);
    EXPECT_DOUBLE_EQ(pos->open_price, expected);
    EXPECT_EQ(scalar_int("SELECT CAST(ROUND(price * 14) AS INTEGER) FROM positions"
                         " WHERE instrument_id='jm2701' AND direction=-1"),
              21543);
    EXPECT_EQ(scalar_int("SELECT CAST(ROUND(open_price * 14) AS INTEGER) FROM positions"
                         " WHERE instrument_id='jm2701' AND direction=-1"),
              21543);
}

TEST_F(TdPositionLifecycleTest, ShfeTwoRowQueryAggregatesTodayRowAndYesterdayRow) {
    // SHFE/INE 同一（合约, 方向）分两行返回：今仓行（Position=TodayPosition=5）+ 昨仓行
    // （Position=剩余昨 3、TodayPosition=0、静态 YdPosition=5，即今日已平昨 2 手）。
    // 聚合后 = 总 8 / 今 5 / 昨 3；旧聚合口径（累加 YdPosition）会得今 3 / 昨 5。
    backend().trading_account_query_return_code = -1;  // 资金查询发送被拒 → 失败降级（旧夹具语义）
    feed_position_snapshot({
        position_row("rb2510", 5, 0, 5.0 * 10.0 * 3500.0, /*is_last=*/false, THOST_FTDC_PD_Long,
                     /*exchange_id=*/"SHFE"),
        position_row("rb2510", 3, 3, 3.0 * 10.0 * 3500.0, /*is_last=*/true, THOST_FTDC_PD_Long,
                     /*exchange_id=*/"SHFE", /*yd_static=*/5),
    });
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE date='20261009'"), 8);
    EXPECT_EQ(scalar_int("SELECT today_volume FROM positions WHERE date='20261009'"), 5);
    EXPECT_EQ(scalar_int("SELECT yd_volume FROM positions WHERE date='20261009'"), 3);
}

TEST_F(TdPositionLifecycleTest, QueryMixedRowSplitsPositionAndOpenCostBySettlementPrice) {
    // 非 SHFE/INE 单行同时含今昨仓（IF2506：今 6 / 昨 4，乘数 300，昨结算 3800）：
    // PositionCost = 今 6×3900×300 + 昨 4×3800×300；OpenCost = 今 6×3900×300 + 昨 4×3700×300。
    // 两套均价 = 持仓均价 3860 / 开仓均价 3820；两桶分别可继续按先开先平维护。
    register_instrument("IF2506", "CFFEX");
    backend().trading_account_query_return_code = -1;  // 资金查询发送被拒 → 失败降级
    feed_position_snapshot({position_row("IF2506", 10, 4, 11580000.0, /*is_last=*/true,
                                         THOST_FTDC_PD_Long, /*exchange_id=*/"CFFEX", -1,
                                         /*open_cost=*/11460000.0,
                                         /*pre_settlement=*/3800.0)});
    EXPECT_EQ(scalar_int("SELECT CAST(ROUND(price) AS INTEGER) FROM positions"
                         " WHERE date='20261009'"),
              3860);
    EXPECT_EQ(scalar_int("SELECT CAST(ROUND(open_price) AS INTEGER) FROM positions"
                         " WHERE date='20261009'"),
              3820);

    const auto frames = dztrader::test::read_frames(*reader_);
    const auto pos =
        dztrader::test::last_position_frame(frames, "IF2506", dztrader::Direction::Long);
    ASSERT_TRUE(pos.has_value());
    EXPECT_DOUBLE_EQ(pos->price, 3860.0);
    EXPECT_DOUBLE_EQ(pos->open_price, 3820.0);
}

TEST_F(TdPositionLifecycleTest, QueryShfeRowsKeepEachBucketsPositionAndOpenPrice) {
    // SHFE 今/昨各一行，各自带 PositionCost 与 OpenCost：今 5 手 @3500/3400，昨 3 手 @3300/3200。
    // 聚合后：持仓均价 = (5×3500+3×3300)/8 = 3425；开仓均价 = (5×3400+3×3200)/8 = 3325。
    register_instrument("rb2510", "SHFE");
    backend().trading_account_query_return_code = -1;  // 资金查询发送被拒 → 失败降级
    feed_position_snapshot({
        position_row("rb2510", 5, 0, 5.0 * 300.0 * 3500.0, /*is_last=*/false, THOST_FTDC_PD_Long,
                     /*exchange_id=*/"SHFE", -1, /*open_cost=*/5.0 * 300.0 * 3400.0),
        position_row("rb2510", 3, 3, 3.0 * 300.0 * 3300.0, /*is_last=*/true, THOST_FTDC_PD_Long,
                     /*exchange_id=*/"SHFE", -1, /*open_cost=*/3.0 * 300.0 * 3200.0),
    });
    EXPECT_EQ(scalar_int("SELECT CAST(ROUND(price) AS INTEGER) FROM positions"
                         " WHERE date='20261009'"),
              3425);
    EXPECT_EQ(scalar_int("SELECT CAST(ROUND(open_price) AS INTEGER) FROM positions"
                         " WHERE date='20261009'"),
              3325);

    const auto frames = dztrader::test::read_frames(*reader_);
    const auto pos =
        dztrader::test::last_position_frame(frames, "rb2510", dztrader::Direction::Long);
    ASSERT_TRUE(pos.has_value());
    EXPECT_DOUBLE_EQ(pos->price, 3425.0);
    EXPECT_DOUBLE_EQ(pos->open_price, 3325.0);
}

TEST_F(TdPositionLifecycleTest, PositionDetailPerLotLotsMatchKuaiqiAfterShfePartialClose) {
    // 快期实盘样本（cu2701 空，2026-12-25 夜盘）：登录聚合快照只有 4 手昨仓均价，
    // 持仓明细提供 92420/92410/92420×2 四笔批次；先开先平扣最早的 1 手 @92420 后，
    // 开仓均价 = 93197.5、持仓均价 = 95075；再今开 1 手 @95700 后 = 93698.0 / 95200。
    // 未接明细时聚合单批按均价 92417.5 扣减，会算出 93198.125 / 93698.5（差 0.625 / 0.5）。
    seed_cu2701_backend(/*with_details=*/true);
    drive_login_to_ready_with_backend();
    ASSERT_EQ(backend().position_detail_query_requests.size(), 1u)
        << "premise: the login chain must query position details";
    EXPECT_DOUBLE_EQ(scalar_double("SELECT open_price FROM positions"
                                   " WHERE instrument_id='cu2701' AND direction=-1"),
                     92417.5);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT price FROM positions"
                                   " WHERE instrument_id='cu2701' AND direction=-1"),
                     94920.0);
    (void)dztrader::test::read_frames(*reader_);  // 丢弃登录基准帧，只看成交增量

    apply_cu2701_close_sequence();
    {
        const auto frames = dztrader::test::read_frames(*reader_);
        const auto pos =
            dztrader::test::last_position_frame(frames, "cu2701", dztrader::Direction::Short);
        ASSERT_TRUE(pos.has_value());
        EXPECT_EQ(pos->volume, 4);
        EXPECT_EQ(pos->today_volume, 1);
        EXPECT_EQ(pos->yd_volume, 3);
        EXPECT_DOUBLE_EQ(pos->open_price, 93197.5);
        EXPECT_DOUBLE_EQ(pos->price, 95075.0);
    }
    EXPECT_DOUBLE_EQ(scalar_double("SELECT open_price FROM positions"
                                   " WHERE instrument_id='cu2701' AND direction=-1"),
                     93197.5);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT price FROM positions"
                                   " WHERE instrument_id='cu2701' AND direction=-1"),
                     95075.0);

    session_->on_rtn_trade(trade_row("cu2701", "T105", 1, 95700.0, "SHFE", THOST_FTDC_D_Sell));
    flush_persist();
    const auto frames = dztrader::test::read_frames(*reader_);
    const auto pos =
        dztrader::test::last_position_frame(frames, "cu2701", dztrader::Direction::Short);
    ASSERT_TRUE(pos.has_value());
    EXPECT_EQ(pos->volume, 5);
    EXPECT_EQ(pos->today_volume, 2);
    EXPECT_EQ(pos->yd_volume, 3);
    EXPECT_DOUBLE_EQ(pos->open_price, 93698.0);
    EXPECT_DOUBLE_EQ(pos->price, 95200.0);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT open_price FROM positions"
                                   " WHERE instrument_id='cu2701' AND direction=-1"),
                     93698.0);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT price FROM positions"
                                   " WHERE instrument_id='cu2701' AND direction=-1"),
                     95200.0);
}

TEST_F(TdPositionLifecycleTest, PositionDetailRejectedFallsBackToAggregateLots) {
    seed_cu2701_backend(/*with_details=*/true);
    backend().push_step(test::FakeRequestKind::kQryInvestorPositionDetail,
                        test::FakeStep::reject(31, "detail rejected"));
    drive_login_to_ready_with_backend();
    ASSERT_EQ(backend().position_detail_query_requests.size(), 1u);
    EXPECT_TRUE(session_->position_query_ok());
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    // 明细拒绝 → 回退聚合单批（4 手 @92417.5），登录照常到 Ready。
    EXPECT_DOUBLE_EQ(scalar_double("SELECT open_price FROM positions"
                                   " WHERE instrument_id='cu2701' AND direction=-1"),
                     92417.5);
    (void)dztrader::test::read_frames(*reader_);

    // 回退路径仍按聚合均价近似扣减（旧已知限制），不伪造逐笔精度。
    apply_cu2701_close_sequence();
    EXPECT_DOUBLE_EQ(scalar_double("SELECT open_price FROM positions"
                                   " WHERE instrument_id='cu2701' AND direction=-1"),
                     93198.125);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT price FROM positions"
                                   " WHERE instrument_id='cu2701' AND direction=-1"),
                     95075.0);
}

TEST_F(TdPositionLifecycleTest, PositionDetailVolumeMismatchFallsBackToAggregateLots) {
    seed_cu2701_backend(/*with_details=*/true);
    // 明细合计 3 手 ≠ 聚合昨仓 4 手：对账失败必须回退聚合批次，不能拿不完整明细建桶。
    backend().position_details[2].volume = 1;
    drive_login_to_ready_with_backend();
    ASSERT_EQ(backend().position_detail_query_requests.size(), 1u);
    EXPECT_TRUE(session_->position_query_ok());
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_EQ(scalar_int("SELECT yd_volume FROM positions"
                         " WHERE instrument_id='cu2701' AND direction=-1"),
              4);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT open_price FROM positions"
                                   " WHERE instrument_id='cu2701' AND direction=-1"),
                     92417.5);
}

TEST_F(TdPositionLifecycleTest, PositionDetailTimeoutFallsBackAndContinuesLogin) {
    seed_cu2701_backend(/*with_details=*/true);
    backend().push_step(test::FakeRequestKind::kQryInvestorPositionDetail,
                        test::FakeStep::timeout());
    session_->set_position_detail_query_timeout_for_test(std::chrono::seconds(0));
    session_->advance_login_chain_for_test(TdState::Connected);
    session_->request_authenticate_for_test();
    ASSERT_TRUE(harness_->pump_until(
        [this] { return backend().position_detail_query_requests.size() == 1; }));
    ASSERT_EQ(session_->state(), TdState::LoadingInstruments);
    EXPECT_TRUE(backend().trading_account_query_requests.empty())
        << "the account query must wait for the detail stage";
    EXPECT_TRUE(backend().pending_callback_count() == 0u) << "timeout step yields no response";
    ASSERT_FALSE(timer_queue_.empty()) << "the detail-query watchdog must be scheduled";

    // 越过 pacer 最小间隔后让排定的看门狗到点（0s 缩时 + 真 TimerQueue::tick）：
    // 回退聚合批次并推动资金查询。
    advance_clock(1100);
    timer_queue_.tick();
    EXPECT_EQ(backend().trading_account_query_requests.size(), 1u);
    flush_persist();
    EXPECT_DOUBLE_EQ(scalar_double("SELECT open_price FROM positions"
                                   " WHERE instrument_id='cu2701' AND direction=-1"),
                     92417.5);

    ASSERT_TRUE(harness_->pump_until([this] { return session_->is_ready(); }));
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_TRUE(session_->position_query_ok());
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
}

TEST_F(TdPositionLifecycleTest, PositionDetailOnRspErrorFallsBackAndContinuesLogin) {
    seed_cu2701_backend(/*with_details=*/true);
    backend().push_step(test::FakeRequestKind::kQryInvestorPositionDetail,
                        test::FakeStep::rsp_error(31, "detail rejected"));
    drive_login_to_ready_with_backend();
    ASSERT_EQ(backend().position_detail_query_requests.size(), 1u);
    EXPECT_TRUE(session_->position_query_ok());
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_DOUBLE_EQ(scalar_double("SELECT open_price FROM positions"
                                   " WHERE instrument_id='cu2701' AND direction=-1"),
                     92417.5);
}

TEST_F(TdPositionLifecycleTest, PositionDetailSendFailureFallsBackAndContinuesLogin) {
    seed_cu2701_backend(/*with_details=*/true);
    backend().position_detail_query_return_code = -1;
    drive_login_to_ready_with_backend();
    ASSERT_EQ(backend().position_detail_query_requests.size(), 1u)
        << "the rejected send is still recorded by the fake API";
    EXPECT_TRUE(session_->position_query_ok());
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_DOUBLE_EQ(scalar_double("SELECT open_price FROM positions"
                                   " WHERE instrument_id='cu2701' AND direction=-1"),
                     92417.5);
}

TEST_F(TdPositionLifecycleTest, ZeroPositionRowIsNotWrittenAsZeroVolumeRow) {
    // CTP 会返回 Position=0 的「已全平」行（其他字段可能非 0，静态 YdPosition 仍 >0 表示
    // 开盘曾有昨仓）。它不代表当前持仓：不落 0 量行，已平合约由整组原子替换移除
    // （契约 td-data-sync §3「消失的合约由原子替换移除」）。
    raw_exec(
        "INSERT INTO positions (account_id, date, instrument_id, exchange_id, direction, volume,"
        " frozen_volume, today_volume, yd_volume, price, seq, gateway)"
        " VALUES ('acc1','20261009','IF2506','CFFEX',1,4,0,4,0,3900.0,20,'dztd_test')");

    // 旧实现用静态 YdPosition>0 判「有持仓行」，会把这一行聚合出一条 0 量行并重灌落库。
    backend().trading_account_query_return_code = -1;  // 资金查询发送被拒 → 失败降级（旧夹具语义）
    feed_position_snapshot({position_row("IF2506", 0, 0, 0.0, /*is_last=*/true, THOST_FTDC_PD_Long,
                                         /*exchange_id=*/"CFFEX",
                                         /*yd_static=*/5)});

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 0);
}

TEST_F(TdPositionLifecycleTest, EmptySuccessfulQueryClearsCurrentDayRowsOnly) {
    // 当日有仓，历史日也有仓；一次「成功但空」的查询 = 当日全平。
    raw_exec(
        "INSERT INTO positions (account_id, date, instrument_id, exchange_id, direction, volume,"
        " frozen_volume, today_volume, yd_volume, price, seq, gateway)"
        " VALUES ('acc1','20261009','IF2506','CFFEX',1,3,0,3,0,3910.0,20,'dztd_test')");
    raw_exec(
        "INSERT INTO positions (account_id, date, instrument_id, exchange_id, direction, volume,"
        " frozen_volume, today_volume, yd_volume, price, seq, gateway)"
        " VALUES ('acc1','20261008','IF2506','CFFEX',1,7,0,7,0,3900.0,5,'dztd_test')");

    backend().trading_account_query_return_code = -1;  // 资金查询发送被拒 → 失败降级（旧夹具语义）
    feed_position_snapshot({});

    // 当日行被清空（真空仓，不是「从未查询过」）；历史行保留。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261008'"), 1);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE date='20261008'"), 7);
}

// ============================================================================
// AC: 删户重加 / 盘中换柜台——新会话重建是整组替换（不是追加）
// ============================================================================

TEST_F(TdPositionLifecycleTest, NewSessionSameDayRebuildReplacesGroupInsteadOfAppending) {
    // 会话 A（旧柜台 / 删除前的账户实例）：快照 = IF2506 多 2 + rb2510 空 3。
    backend().trading_account_query_return_code = -1;  // 资金查询发送被拒 → 失败降级（旧夹具语义）
    feed_position_snapshot({position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, /*is_last=*/true)});
    // 第二个合约用另一轮查询写入（同一轮多行也行；这里用两轮表达「两行都在库里」）。
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);

    // 删除账户 = 销毁会话（配置层 RemoveAccount 不删库：td_api_pure 的 RemoveAccount
    // 只改配置，全仓无 DELETE FROM positions）。这里销毁 A、重建同 account_id 的会话 B，
    // 等价于删户重加 / 盘中换柜台后的新实例。
    reset_session();
    session_->set_trading_day(kDay);

    // 会话 B 的首个完整成功查询：只剩 rb2510 空 4（上一轮的 IF2506 已平、rb2510 数量变了）。
    backend().trading_account_query_return_code = -1;  // 资金查询发送被拒 → 失败降级（旧夹具语义）
    feed_position_snapshot({position_row("rb2510", 4, 4, 4.0 * 300.0 * 3500.0, /*is_last=*/true)});

    // 新会话的整组重建**替换**当日行：不是追加，不残留上一会话独有的 IF2506，
    // 也不产生重复行（唯一键 (account_id,date,instrument_id,direction)）。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT instrument_id FROM positions WHERE date='20261009'"), "rb2510");
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE date='20261009'"), 4);
}

// ============================================================================
// AC: 日切 / 多日共存只碰当日行
// ============================================================================

TEST_F(TdPositionLifecycleTest, DaySwitchWritesNewDayRowAndKeepsHistoricalSplit) {
    // 上一交易日：今仓 5（当日盘中开仓的形态）。
    raw_exec(
        "INSERT INTO positions (account_id, date, instrument_id, exchange_id, direction, volume,"
        " frozen_volume, today_volume, yd_volume, price, seq, gateway)"
        " VALUES ('acc1','20261008','IF2506','CFFEX',1,5,0,5,0,3900.0,10,'dztd_test')");

    // 新交易日的首个成功查询：全部成为昨仓（today 0 / yd 5）。
    backend().trading_account_query_return_code = -1;  // 资金查询发送被拒 → 失败降级（旧夹具语义）
    feed_position_snapshot({position_row("IF2506", 5, 5, 5.0 * 300.0 * 3900.0, /*is_last=*/true)});

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions"), 2) << "two trading days coexist";
    // 当日行：今 0 / 昨 5。
    EXPECT_EQ(scalar_int("SELECT today_volume FROM positions WHERE date='20261009'"), 0);
    EXPECT_EQ(scalar_int("SELECT yd_volume FROM positions WHERE date='20261009'"), 5);
    // 历史行保持它自己当时的今昨拆分（重建只碰当日）。
    EXPECT_EQ(scalar_int("SELECT today_volume FROM positions WHERE date='20261008'"), 5);
    EXPECT_EQ(scalar_int("SELECT yd_volume FROM positions WHERE date='20261008'"), 0);
}

// ============================================================================
// AC(#250): 资金多日快照 / 同账户同日幂等 / 日切与重连正确
// ============================================================================

TEST_F(TdPositionLifecycleTest, SameDayFundQueryUpsertsInsteadOfAppending) {
    // 登录收尾链：持仓查询成功后才写资金行（ADR 0045 决策 4）。
    backend().trading_account_query_return_code = 0;
    const size_t account_baseline = sent_fund_queries().size();
    feed_position_snapshot({position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, /*is_last=*/true)});
    const int account_request_id = take_login_account_request_id(account_baseline);
    ASSERT_GT(account_request_id, 0)
        << "premise: the login fund query must be sent with a real request id";
    session_->on_rsp_qry_trading_account(
        trading_account_row(/*is_last=*/true, 100000.0, 85000.0, account_request_id));
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    const int64_t first_seq = scalar_int("SELECT seq FROM trading_accounts WHERE date='20261009'");

    // 同一交易日再次成功查询（运行期刷新分支：登录收尾状态机已越过 kQueryAccount，同会话
    // 不会再有 finalizer 驱动的资金查询）：同键 (account_id,date) upsert，不追加行、历史行
    // 不受影响；余额类列与 seq 更新为最新查询结果。
    enable_runtime_fund_query_send();
    session_->enter_ready_for_test(/*position_ok=*/true);
    advance_clock(1100);
    const size_t runtime_baseline = sent_fund_queries().size();
    session_->request_fund_refresh();
    session_->pump_query_lane();
    ASSERT_EQ(sent_fund_queries().size(), runtime_baseline + 1)
        << "premise: the runtime fund query must be sent with a real request id";
    const int runtime_request_id = sent_fund_queries().back().request_id;
    ASSERT_GT(runtime_request_id, 0);
    session_->on_rsp_qry_trading_account(
        trading_account_row(/*is_last=*/true, 120000.0, 95000.0, runtime_request_id));
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1)
        << "same account+date is one row (business key), not an append";
    EXPECT_EQ(scalar_int("SELECT CAST(balance AS INTEGER) FROM trading_accounts"
                         " WHERE date='20261009'"),
              120000);
    EXPECT_EQ(scalar_int("SELECT CAST(available AS INTEGER) FROM trading_accounts"
                         " WHERE date='20261009'"),
              95000);
    EXPECT_GT(scalar_int("SELECT seq FROM trading_accounts WHERE date='20261009'"), first_seq)
        << "each successful query takes a new account-level seq";
}

// AC(#457): 查询响应按 nRequestID 关联本链——迟到 / 串号响应必须丢弃（不写表、不推进收尾）。
TEST_F(TdPositionLifecycleTest, QueryResponsesWithWrongRequestIdAreDropped) {
    // #898：未发起查询时在途 id = 0（初始 / 收口后），必须拒绝任何 id=0 资金响应，不能把
    // 「0 == 0」当成有效登录链响应。
    // 先让持仓基准就绪：否则资金行写入守卫会把一切行吞掉，下面的「id=0 被忽略」断言就成真空。
    session_->enter_ready_for_test(/*position_ok=*/true);
    // 错误 id 的合约行 / 资金行都应被丢弃。
    session_->on_rsp_qry_instrument(
        instrument_row("IF2506", "CFFEX", THOST_FTDC_PC_Futures, /*request_id=*/99));
    session_->on_rsp_qry_trading_account(
        trading_account_row(/*is_last=*/true, 100000.0, 85000.0, /*request_id=*/99));
    // 未发起时的 id=0 响应同样被丢弃（旧实现会接受并写行）。
    session_->on_rsp_qry_trading_account(
        trading_account_row(/*is_last=*/true, 100000.0, 85000.0, /*request_id=*/0));
    flush_persist();
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), 0)
        << "stale instrument response must not be persisted";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0)
        << "wrong-id and uninitiated id=0 trading account responses must not be persisted";

    // 经假 CTP 后端记录捕获在途 request id，回填该 id 的响应才被接受。
    reset_session();
    session_->set_trading_day(kDay);
    backend().trading_account_query_return_code = 0;
    const size_t account_baseline = sent_fund_queries().size();
    feed_position_snapshot({position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, /*is_last=*/true)});
    const int account_request_id = take_login_account_request_id(account_baseline);
    ASSERT_GT(account_request_id, 0)
        << "premise: the login fund query must be sent with a real request id";
    session_->on_rsp_qry_trading_account(
        trading_account_row(/*is_last=*/true, 100000.0, 85000.0, account_request_id));
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 1)
        << "a response echoing the real in-flight request id must be accepted";
}

TEST_F(TdPositionLifecycleTest, DaySwitchFundQueriesCoexistAsTwoDayRows) {
    // 交易日 D1：持仓 + 资金写入 D1 行。
    backend().trading_account_query_return_code = 0;
    const size_t day1_baseline = sent_fund_queries().size();
    feed_position_snapshot({position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, /*is_last=*/true)});
    const int day1_account_request_id = take_login_account_request_id(day1_baseline);
    ASSERT_GT(day1_account_request_id, 0) << "premise: D1 login fund query must be sent";
    session_->on_rsp_qry_trading_account(
        trading_account_row(/*is_last=*/true, 100000.0, 85000.0, day1_account_request_id));
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    const int64_t day1_seq = scalar_int("SELECT seq FROM trading_accounts WHERE date='20261009'");

    // 日切 → 重连/新登录链：新会话（生产上 = 交易日推进后的重新登录）写 D2 行。
    reset_session();
    const int32_t next_day = day(2026, 10, 10);
    session_->set_trading_day(next_day);
    backend().trading_account_query_return_code = 0;
    const size_t day2_baseline = sent_fund_queries().size();
    feed_position_snapshot({position_row("IF2506", 2, 0, 2.0 * 300.0 * 3910.0, /*is_last=*/true)});
    const int day2_account_request_id = take_login_account_request_id(day2_baseline);
    ASSERT_GT(day2_account_request_id, 0) << "premise: D2 login fund query must be sent";
    session_->on_rsp_qry_trading_account(
        trading_account_row(/*is_last=*/true, 130000.0, 70000.0, day2_account_request_id));
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 2) << "two trading days coexist";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261010'"), 1);

    // 历史日行不可变：余额与 seq 都保持 D1 自己的值。
    EXPECT_EQ(scalar_int("SELECT CAST(balance AS INTEGER) FROM trading_accounts"
                         " WHERE date='20261009'"),
              100000);
    EXPECT_EQ(scalar_int("SELECT seq FROM trading_accounts WHERE date='20261009'"), day1_seq);
    // 新日行是新查询结果。
    EXPECT_EQ(scalar_int("SELECT CAST(balance AS INTEGER) FROM trading_accounts"
                         " WHERE date='20261010'"),
              130000);
    // 锚点日一致性：资金行与持仓行同属 D2（快照表同进同退）。
    EXPECT_EQ(scalar_int("SELECT MAX(date) FROM positions"),
              scalar_int("SELECT MAX(date) FROM trading_accounts"));
}

TEST_F(TdPositionLifecycleTest, NewSessionSameDayFundQueryOverwritesRowInPlace) {
    // 同一交易日内的重连/删户重加：新会话的首轮成功查询把同一行覆盖（不追加、不丢行）。
    backend().trading_account_query_return_code = 0;
    const size_t first_baseline = sent_fund_queries().size();
    feed_position_snapshot({position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, /*is_last=*/true)});
    const int first_account_request_id = take_login_account_request_id(first_baseline);
    ASSERT_GT(first_account_request_id, 0) << "premise: the first fund query must be sent";
    session_->on_rsp_qry_trading_account(
        trading_account_row(/*is_last=*/true, 100000.0, 85000.0, first_account_request_id));
    flush_persist();
    ASSERT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 1);

    reset_session();
    session_->set_trading_day(kDay);
    backend().trading_account_query_return_code = 0;
    const size_t second_baseline = sent_fund_queries().size();
    feed_position_snapshot({position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, /*is_last=*/true)});
    const int second_account_request_id = take_login_account_request_id(second_baseline);
    ASSERT_GT(second_account_request_id, 0) << "premise: the second fund query must be sent";
    session_->on_rsp_qry_trading_account(
        trading_account_row(/*is_last=*/true, 99000.0, 84000.0, second_account_request_id));
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 1);
    EXPECT_EQ(
        scalar_int("SELECT CAST(balance AS INTEGER) FROM trading_accounts WHERE date='20261009'"),
        99000);
}

// ============================================================================
// 基准查询失败策略 (#413 / ADR 0049 决策 3):
// 有限重试 → 重试耗尽停住 + ERROR 弹窗通知; 零行不是失败.
// ============================================================================

TEST_F(TdPositionLifecycleTest, BaselineQueryFailureRetriesThenStopsWithErrorNotification) {
    // 上次已知快照: 证明整条失败链(含每次重试调度)不碰表.
    raw_exec(
        "INSERT INTO positions (account_id, date, instrument_id, exchange_id, direction, volume,"
        " frozen_volume, today_volume, yd_volume, price, seq, gateway)"
        " VALUES ('acc1','20261008','IF2506','CFFEX',1,5,0,5,0,3900.0,10,'dztd_test')");

    // #790: 失败终态是 PositionQueryFailed (8/10), 状态机只在 LoadingInstruments 里接受
    // 该转移 —— 不摆位就只会写 finalizer 标记, 失败态与通知都不产生 (断言会静默退化)。
    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    ASSERT_EQ(session_->state(), TdState::LoadingInstruments);

    // 生产上每次重试由 3s 定时器发起; 本用例直接按「尝试序列」喂 is_last 失败响应
    // （不驱动重试定时器）—— 会话侧的重试预算判定/定时器排定/耗尽后的停住与通知
    // 仍走真实代码路径 (定时器只排定不触发, 预算按响应推进).
    const int kTotalAttempts = 1 + kPositionQueryMaxRetries;  // 首次 + 3 次重试
    for (int attempt = 1; attempt <= kTotalAttempts; ++attempt) {
        session_->on_rsp_qry_investor_position(failed_position_query());
        EXPECT_EQ(notifications_.size(), attempt < kTotalAttempts ? 0u : 1u)
            << "notification must be raised exactly once, after the retry budget is exhausted";
        if (attempt < kTotalAttempts) {
            // 预算未耗尽: 排了重试定时器 (待命), 尚未放弃登录.
            ASSERT_FALSE(timer_queue_.empty())
                << "a retry must be scheduled while the budget remains";
            // 待触发的最近定时器必须是 3 秒重试, 而不是 5 分钟单次尝试超时 ——
            // 只看队列非空无法区分两者, 排错定时器也会绿.
            EXPECT_LE(timer_queue_.next_timeout(), std::chrono::seconds(3));
        }
    }
    flush_persist();

    // 耗尽后: 一次 ERROR + popup 通知, 正文 = position_query_failed_message(code, reason, lockout)
    // (#790; 文案的逐字锁定在 td_account_session_pure_test, 这里只钉会话把该文案推给了 UI)。
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_.front().popup);
    EXPECT_EQ(notifications_.front().message,
              position_query_failed_message(TdFailureCode::PositionRejected,
                                            "柜台返回错误，错误码 31：query failed", false));
    // #790: 停在**真正的失败态** (8/10「持仓查询失败」), 不再冒充「加载合约…」的正常中间态。
    EXPECT_EQ(session_->state(), TdState::PositionQueryFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 8);
    EXPECT_EQ(session_->state_machine().status().progress_desc, "持仓查询失败");
    // 段内原因写进 last_error (契约 td-status §2.5): position_rejected + 柜台 error_id。
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value()) << "the failure reason must be readable afterwards";
    EXPECT_EQ(last_error->code, "position_rejected");
    EXPECT_EQ(last_error->error_id, 31);
    // 不再排任何定时器: 不自动恢复, 等用户处理 (ADR 0049 决策 3).
    EXPECT_TRUE(timer_queue_.empty()) << "no timer may remain after the retry budget is exhausted";
    EXPECT_FALSE(session_->is_ready());
    EXPECT_FALSE(session_->position_query_ok());
    // 失败链不碰表: 当日无行, 上一交易日快照原样.
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 0);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE date='20261008'"), 5);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0);

    // 预算耗尽后迟到的响应不得复活本次登录 (on_rsp_qry_investor_position 的失败终态早退):
    // 喂一条「成功」is_last（含一行持仓）与一条失败 is_last，都必须被拦住 ——
    // 不写表、不二次弹窗、不排定时器、position_query_ok 不得回 true.
    session_->on_rsp_qry_investor_position(
        position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, /*is_last=*/true));
    session_->on_rsp_qry_investor_position(failed_position_query());
    flush_persist();
    EXPECT_EQ(notifications_.size(), 1u) << "late responses must not raise a second notification";
    EXPECT_TRUE(timer_queue_.empty()) << "late responses must not schedule retries";
    EXPECT_FALSE(session_->is_ready());
    EXPECT_FALSE(session_->position_query_ok())
        << "a late success must not revive the failed login";
    EXPECT_EQ(session_->state(), TdState::PositionQueryFailed)
        << "a late success must not move the failed state either";
    ASSERT_TRUE(session_->state_machine().status().last_error.has_value());
    EXPECT_EQ(session_->state_machine().status().last_error->code, "position_rejected");
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 0)
        << "a late response after the login is failed must not write the snapshot";
}

TEST_F(TdPositionLifecycleTest, ZeroRowSuccessfulQueryIsNotFailureAndSchedulesNoRetry) {
    // 「查不到」不是失败 (ADR 0049 决策 3): is_last 正常到达但零行 = 成功, 空账户合法.
    // 失败路径才会排重试定时器 + 发弹窗; 零行必须两者都不发生, 且当日空集被整组替换.
    raw_exec(
        "INSERT INTO positions (account_id, date, instrument_id, exchange_id, direction, volume,"
        " frozen_volume, today_volume, yd_volume, price, seq, gateway)"
        " VALUES ('acc1','20261009','IF2506','CFFEX',1,3,0,3,0,3910.0,20,'dztd_test')");

    allow_settlement_query_send();
    feed_position_snapshot({});  // 只有 is_last, 无行, 无 ErrorID
    complete_settlement_query();

    EXPECT_TRUE(session_->position_query_ok())
        << "zero rows with a clean is_last is a successful query, not a failure";
    EXPECT_TRUE(timer_queue_.empty()) << "a successful zero-row query must not schedule retries";
    EXPECT_TRUE(notifications_.empty()) << "success must not raise any notification";
    // 成功查询整组替换为当日空集 (当日旧行被删, 历史不受影响).
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 0);
}

TEST_F(TdPositionLifecycleTest, PositionQueryNullRspInfoOnFinalChunkIsSuccess) {
    // #885: 实盘成功持仓查询分片（含末片）pRspInfo 为 nullptr（2026-12-14 现场样本）。
    // 旧口径把缺 rsp_info 判为失败，导致实盘每次登录都在持仓段进入 PositionQueryFailed。
    // 空 rsp_info 表示「无错误信息」，不是错误：零行 + 末片 + 无错误 = 成功（空账户合法）。
    allow_settlement_query_send();
    OnRspQryInvestorPositionField last = position_row("", 0, 0, 0.0, /*is_last=*/true);
    last.investor_position.reset();
    ASSERT_FALSE(last.rsp_info.has_value());
    session_->on_rsp_qry_investor_position(last);
    complete_settlement_query();
    flush_persist();

    EXPECT_TRUE(session_->position_query_ok())
        << "a null rsp_info on the final chunk is not an error";
    EXPECT_TRUE(timer_queue_.empty()) << "success must not schedule retries";
    EXPECT_TRUE(notifications_.empty()) << "success must not raise any notification";
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 0)
        << "an empty snapshot replaces the day group with the empty set";
}

TEST_F(TdPositionLifecycleTest, PositionQueryLockoutRejectionSaysAutoRetryStopped) {
    // #808 / #791: 锁号三码只该出现在认证/登录响应, 但进程级标记按五个失败态的
    // last_error.error_id 观察。若后段持仓查询带锁号码, 标记已停自动恢复 —— 文案必须说
    // 「已停止自动重试」, 不能承诺「下一个登录时刻自动登出重登」(两处判据同源)。
    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    ASSERT_EQ(session_->state(), TdState::LoadingInstruments);

    OnRspQryInvestorPositionField failed{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 75;
    std::strcpy(info.ErrorMsg, "query failed");
    failed.rsp_info = info;
    failed.is_last = true;
    failed.request_id = 0;  // 同 failed_position_query: 不匹配就被丢弃
    failed.account_id = "acc1";
    for (int attempt = 1; attempt <= 1 + kPositionQueryMaxRetries; ++attempt) {
        session_->on_rsp_qry_investor_position(failed);
    }

    ASSERT_EQ(notifications_.size(), 1u);
    // 会怎样那段是本仓字面量（不经过 CTP 编码转换链），断言平台无关子串（§3.8）。
    EXPECT_NE(notifications_.front().message.find("已停止自动重试，需人工检查配置"),
              std::string::npos)
        << notifications_.front().message;
    EXPECT_EQ(notifications_.front().message.find("本次登录不再重试"), std::string::npos)
        << "a lockout must not promise the scheduled auto-recovery: "
        << notifications_.front().message;
}

TEST_F(TdPositionLifecycleTest, PositionQueryEmptyPointerFinalChunkWithoutErrorIsSuccess) {
    // 末片 investor_position 为空 + 显式干净 rsp_info(ErrorID=0) + is_last = **成功**；
    // 与上一条（实盘空 rsp_info 形态）一起钉住两种成功形态。零行空账户合法
    // (ADR 0049 决策 3)。收尾链会附带一笔结算单查询, 用假 CTP 后端成功响应收口保持「无通知」强断言
    // (与 ZeroRowSuccessfulQueryIsNotFailureAndSchedulesNoRetry 同一手法)。
    allow_settlement_query_send();
    OnRspQryInvestorPositionField last{};
    last.rsp_info = CThostFtdcRspInfoField{};
    last.is_last = true;
    last.request_id = 0;
    last.account_id = "acc1";
    session_->on_rsp_qry_investor_position(last);
    complete_settlement_query();
    flush_persist();

    EXPECT_TRUE(session_->position_query_ok())
        << "a clean is_last with no position row is a successful empty query";
    EXPECT_TRUE(timer_queue_.empty()) << "a successful query must not schedule retries";
    EXPECT_TRUE(notifications_.empty()) << "success must not raise any notification";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 0)
        << "an empty snapshot replaces the day group with the empty set";
}

TEST_F(TdPositionLifecycleTest, PositionQueryNonFinalErrorIsSticky) {
    // #790 判据二: 错误落在**非末片**上时置粘滞标记 —— 后续干净分片不得覆盖, 末片一律
    // 凭标记判失败。否则「先报错、再给两片干净响应」会被当成空仓写进基准。
    OnRspQryInvestorPositionField error_chunk =
        position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, /*is_last=*/false);
    CThostFtdcRspInfoField counter_error{};
    counter_error.ErrorID = 5;
    std::strcpy(counter_error.ErrorMsg, "CTP:查询流控");
    error_chunk.rsp_info = counter_error;
    session_->on_rsp_qry_investor_position(error_chunk);

    // 两片干净分片 (含末片) 不得把粘滞错误洗掉。
    session_->on_rsp_qry_investor_position(
        position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, /*is_last=*/false));
    session_->on_rsp_qry_investor_position(position_row(
        "rb2510", 1, 0, 1.0 * 10.0 * 3500.0, /*is_last=*/true, THOST_FTDC_PD_Long, "SHFE"));
    flush_persist();

    EXPECT_FALSE(session_->position_query_ok());
    EXPECT_FALSE(timer_queue_.empty()) << "a sticky error must schedule the retry";
    EXPECT_LE(timer_queue_.next_timeout(), kPositionQueryRetryInterval);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions"), 0)
        << "an untrustworthy round must not write the snapshot";
    EXPECT_TRUE(notifications_.empty()) << "the retry budget is not exhausted yet";
}

TEST_F(TdPositionLifecycleTest, PositionQueryOnRspErrorBecomesFailure) {
    // #790 / 契约 td-status §2.5: 柜台经 OnRspError 拒绝持仓查询也归 position_rejected
    // (与发送被拒 / is_last 带错误同一码)。路由按在途 request id ——
    // 用整链驱动出真实在途号, 不写死夹具的请求号起点。
    // #792：合约收口 INFO 只在「写入合约字典」开启时推送；本用例把它当作「尚无失败通知」
    // 的基线，因此显式开启（默认关闭的账户没有这条通知）。
    session_->set_sync_instruments(true);
    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    const int instrument_request_id = request_instrument_query_and_take_id();
    ASSERT_GT(instrument_request_id, 0) << "premise: the instrument query must be sent";

    // 越过 pacer 最小发送间隔，让 is_last 收口后发起的持仓查询立即发出（不排定时器）。
    advance_clock(1100);
    OnRspQryInstrumentField instrument_last =
        instrument_row("IF2506", "CFFEX", THOST_FTDC_PC_Futures, instrument_request_id);
    instrument_last.is_last = true;
    instrument_last.rsp_info = CThostFtdcRspInfoField{};
    const size_t position_baseline = backend().position_query_requests.size();
    session_->on_rsp_qry_instrument(instrument_last);
    ASSERT_EQ(backend().position_query_requests.size(), position_baseline + 1)
        << "premise: the position query must be in flight";
    const int position_request_id = backend().position_query_requests.back().request_id;
    ASSERT_GT(position_request_id, 0) << "premise: the position query must be in flight";
    ASSERT_EQ(notifications_.size(), 1u) << "premise: only the instruments-loaded INFO";
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Info);

    OnTdRspErrorField rsp_error{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 31;
    std::strcpy(info.ErrorMsg, "CTP:查询失败");
    rsp_error.rsp_info = info;
    rsp_error.request_id = position_request_id;
    session_->on_rsp_error(rsp_error);

    // 第一次尝试失败: 留在 LoadingInstruments 并按预算排 3s 重试 (不立即弹失败)。
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments)
        << "the first failed attempt must retry, not enter the failed stage";
    EXPECT_FALSE(session_->position_query_ok());
    EXPECT_EQ(notifications_.size(), 1u) << "no failure notification while the budget remains";
    EXPECT_LE(timer_queue_.next_timeout(), kPositionQueryRetryInterval)
        << "the retry timer must replace the 5min attempt watchdog";
}

// ============================================================================
// AC(#414): 套利/组合合约不参与持仓统计 (ADR 0049 决策 6)
// ============================================================================

TEST_F(TdPositionLifecycleTest, SpreadPositionRowIsSkippedWhileLegRowIsKept) {
    // 组合合约（CTP ProductClass='3' -> dztrader::ProductClass::Spread）的持仓行不入库、不推帧；
    // 单腿合约是普通期货合约，照常入库/推帧。这正是「盘后自动组合」在库里表现为
    // 「持仓比柜台少一行」的原因（DEBUG 日志留证）。
    register_instrument("SP m2501&m2505", "DCE", THOST_FTDC_PC_Combination);
    register_instrument("m2501", "DCE", THOST_FTDC_PC_Futures);

    backend().trading_account_query_return_code = -1;  // 资金查询发送被拒 → 失败降级（旧夹具语义）
    feed_position_snapshot({
        position_row("SP m2501&m2505", 2, 0, 0.0, /*is_last=*/false, THOST_FTDC_PD_Long, "DCE"),
        position_row("m2501", 3, 1, 3.0 * 300.0 * 3100.0, /*is_last=*/true, THOST_FTDC_PD_Long,
                     "DCE"),
    });

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE instrument_id='SP m2501&m2505'"), 0);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE instrument_id='m2501'"), 1);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE instrument_id='m2501'"), 3);
    const auto frames = read_frame_instruments();
    EXPECT_FALSE(contains(frames.positions, "SP m2501&m2505"))
        << "spread rows must not be pushed as positions";
    EXPECT_TRUE(contains(frames.positions, "m2501"))
        << "leg rows are ordinary futures and must be pushed";
    // 跳过组合行不影响整轮查询的成功判定（否则账户会登录失败）。
    EXPECT_TRUE(session_->position_query_ok());
}

TEST_F(TdPositionLifecycleTest, SpreadTradeIsRecordedButNotAppliedToPosition) {
    // 组合合约成交照常落库/推帧，但不参与持仓统计；两条腿（普通期货合约）的持仓按各自
    // 成交正常增量维护——这是 AC「套利成交后两腿持仓正确」的回归。
    register_instrument("SP m2501&m2505", "DCE", THOST_FTDC_PC_Combination);
    register_instrument("m2501", "DCE", THOST_FTDC_PC_Futures);
    register_instrument("m2505", "DCE", THOST_FTDC_PC_Futures);
    // 基准：价差两腿 = m2501 多 2 手 + m2505 空 2 手（全今仓）。
    backend().trading_account_query_return_code = -1;  // 资金查询发送被拒 → 失败降级（旧夹具语义）
    feed_position_snapshot({position_row("m2501", 2, 0, 2.0 * 300.0 * 3100.0, /*is_last=*/false,
                                         THOST_FTDC_PD_Long, "DCE"),
                            position_row("m2505", 2, 0, 2.0 * 300.0 * 3050.0, /*is_last=*/true,
                                         THOST_FTDC_PD_Short, "DCE")});
    (void)read_frame_instruments();  // 丢弃基准帧，只看后面的增量

    session_->on_rtn_trade(trade_row("SP m2501&m2505", "T001", 2, 3000.0, /*exchange_id=*/"DCE"));
    session_->on_rtn_trade(trade_row("m2501", "T002", 1, 3100.0, /*exchange_id=*/"DCE"));
    session_->on_rtn_trade(
        trade_row("m2505", "T003", 1, 3050.0, /*exchange_id=*/"DCE", THOST_FTDC_D_Sell));
    flush_persist();

    // 三笔成交都照常落库（套利成交不丢）。
    for (const char* trade_id : {"T001", "T002", "T003"}) {
        EXPECT_EQ(
            scalar_int(std::format("SELECT COUNT(*) FROM trades WHERE trade_id='{}'", trade_id)), 1)
            << trade_id;
    }
    // 组合合约不产生持仓行/持仓帧。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE instrument_id='SP m2501&m2505'"), 0);
    // 两腿各自按成交增量维护（多头买开 2 -> 3；空头卖开 2 -> 3），今昨拆分同为全今仓。
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE instrument_id='m2501' AND"
                         " direction=1"),
              3);
    EXPECT_EQ(scalar_int("SELECT today_volume FROM positions WHERE instrument_id='m2501'"), 3);
    EXPECT_EQ(scalar_int("SELECT volume FROM positions WHERE instrument_id='m2505' AND"
                         " direction=-1"),
              3);
    EXPECT_EQ(scalar_int("SELECT today_volume FROM positions WHERE instrument_id='m2505'"), 3);
    const auto frames = read_frame_instruments();
    EXPECT_FALSE(contains(frames.positions, "SP m2501&m2505"));
    EXPECT_TRUE(contains(frames.positions, "m2501"));
    EXPECT_TRUE(contains(frames.positions, "m2505"));
    // 成交帧照常推送（含组合合约）。
    EXPECT_TRUE(contains(frames.trades, "SP m2501&m2505"));
    EXPECT_TRUE(contains(frames.trades, "m2501"));
    EXPECT_TRUE(contains(frames.trades, "m2505"));
}

// ============================================================================
// AC(#414): 净持仓('1') 跳过该行 + WARN，不触发整轮作废 (ADR 0049 决策 9)
// ============================================================================

TEST_F(TdPositionLifecycleTest, NetDirectionRowIsSkippedWithoutFailingTheQuery) {
    // 喂一行净持仓('1') + 一行正常多头：正常行照常入库、净持仓行不出现，该轮查询**仍判成功**
    // —— 净持仓是合法 CTP 枚举，不能落进「未知方向 → 整轮快照不可信」分支，否则账户会因
    // 一个实际不存在的输入登录不上（ADR 0049 决策 9）。
    allow_settlement_query_send();
    feed_position_snapshot({
        position_row("IF2506", 4, 0, 4.0 * 300.0 * 3900.0, /*is_last=*/false, THOST_FTDC_PD_Net),
        position_row("rb2510", 2, 1, 2.0 * 10.0 * 3500.0, /*is_last=*/true, THOST_FTDC_PD_Long,
                     "SHFE"),
    });
    complete_settlement_query();

    EXPECT_TRUE(session_->position_query_ok())
        << "net direction is a legal enum and must not invalidate the snapshot";
    EXPECT_TRUE(timer_queue_.empty()) << "a legal enum must not schedule a query retry";
    EXPECT_TRUE(notifications_.empty()) << "a legal enum must not raise an ERROR notification";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT instrument_id FROM positions WHERE date='20261009'"), "rb2510");
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE instrument_id='IF2506'"), 0)
        << "net direction must be skipped, not mapped to long";
}

TEST_F(TdPositionLifecycleTest, NetAndSpreadRowsAreBothSkippedInTheSameQuery) {
    // 组合行与净持仓行同时出现：两条跳过路径互不干扰，都不登记未知枚举，整轮查询仍成功。
    register_instrument("SP m2501&m2505", "DCE", THOST_FTDC_PC_Combination);
    allow_settlement_query_send();
    feed_position_snapshot({
        position_row("SP m2501&m2505", 2, 0, 0.0, /*is_last=*/false, THOST_FTDC_PD_Long, "DCE"),
        position_row("IF2506", 4, 0, 4.0 * 300.0 * 3900.0, /*is_last=*/false, THOST_FTDC_PD_Net),
        position_row("rb2510", 2, 1, 2.0 * 10.0 * 3500.0, /*is_last=*/true, THOST_FTDC_PD_Long,
                     "SHFE"),
    });
    complete_settlement_query();

    EXPECT_TRUE(session_->position_query_ok());
    EXPECT_TRUE(timer_queue_.empty()) << "neither skip path may schedule a query retry";
    EXPECT_TRUE(notifications_.empty()) << "neither skip path is an unknown-enum error";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1);
    EXPECT_EQ(scalar_text("SELECT instrument_id FROM positions WHERE date='20261009'"), "rb2510");
}

// ============================================================================
// AC(#423): 会话不得跨交易日 —— 回报 TradingDay 不能自证即判死 + 请求主动登出
// (ADR 0049 决策 5 / 契约 td-data-sync §3 §7)
// ============================================================================

TEST_F(TdPositionLifecycleTest, SameDayTradeIsStillProcessed) {
    // 回归基线: 回报带对会话交易日时行为与 #423 之前完全一致 (不误杀正常回报).
    session_->on_rtn_trade(trade_row("m2501", "T300"));
    flush_persist();

    EXPECT_TRUE(notifications_.empty()) << "normal report must not raise a notification";
    EXPECT_FALSE(session_->take_cross_day_logout_request());
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades"), 1);
    EXPECT_TRUE(contains(read_frame_instruments().trades, "m2501"));
}

TEST_F(TdPositionLifecycleTest, CrossDayTradeIsDiscardedAndRequestsLogout) {
    // 回报交易日与会话交易日不一致 (期货公司没在日切时断连): 记 ERROR + 弹窗通知 + 请求登出;
    // 该条成交不落库不推帧 —— 它的 date 取自会话交易日, 落库即永久污染追加流 (次日登录的
    // 整组替换只覆盖持仓/资金, 修不回委托/成交).
    auto trade = trade_row("m2501", "T301");
    std::strcpy(trade.trade.TradingDay, "20261012");
    session_->on_rtn_trade(trade);
    flush_persist();

    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_[0].popup) << "forced logout is destructive: it must pop up";
    EXPECT_NE(notifications_[0].message.find("不一致"), std::string::npos)
        << notifications_[0].message;
    EXPECT_TRUE(session_->take_cross_day_logout_request());
    EXPECT_FALSE(session_->take_cross_day_logout_request()) << "one-shot per session";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades"), 0);
    EXPECT_TRUE(read_frame_instruments().trades.empty()) << "rejected report must not be pushed";
}

TEST_F(TdPositionLifecycleTest, CrossDayOrderIsDiscardedAndRequestsLogout) {
    // 委托回报走同一条判据 (两个 handler 都要覆盖, 漏一个等于漏检); 与成交用例对称:
    // 不落库 + 不推帧 (帧断言依赖 reader_ 在 SetUp 里先建、早于本用例的写动作).
    auto order = order_row("m2501", "000000000001", /*trading_day=*/"20261012");
    session_->on_rtn_order(order);
    flush_persist();

    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(session_->take_cross_day_logout_request());
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
    EXPECT_TRUE(read_frame_instruments().orders.empty()) << "rejected report must not be pushed";
}

TEST_F(TdPositionLifecycleTest, EmptyOrMalformedReportDayIsAlsoRejected) {
    // 拍板 ③c: 空串 / 解析失败与「不相等」同罪 (都属无法自证) —— 不退回会话交易日继续跑.
    auto empty_day = trade_row("m2501", "T302");
    empty_day.trade.TradingDay[0] = '\0';
    session_->on_rtn_trade(empty_day);
    flush_persist();
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_NE(notifications_[0].message.find("未携带交易日"), std::string::npos)
        << notifications_[0].message;
    EXPECT_TRUE(session_->take_cross_day_logout_request());

    // 换新会话覆盖解析失败分支: 8 位但含非数字 (定长字段里可能有空位/脏数据).
    reset_session();
    session_->set_trading_day(kDay);
    auto malformed = trade_row("m2501", "T303");
    std::strcpy(malformed.trade.TradingDay, "2026100X");
    session_->on_rtn_trade(malformed);
    flush_persist();
    ASSERT_EQ(notifications_.size(), 2u);
    EXPECT_NE(notifications_[1].message.find("无法解析"), std::string::npos)
        << notifications_[1].message;
    EXPECT_TRUE(session_->take_cross_day_logout_request());
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trades"), 0);
}

TEST_F(TdPositionLifecycleTest, RepeatedCrossDayReportsNotifyOnce) {
    // 同一会话只通知/请求一次登出: 后续回报静默丢弃 (逐条弹窗会刷爆前端通知环).
    for (const char* trade_id : {"T304", "T305", "T306"}) {
        auto trade = trade_row("m2501", trade_id);
        std::strcpy(trade.trade.TradingDay, "20261012");
        session_->on_rtn_trade(trade);
    }
    flush_persist();
    EXPECT_EQ(notifications_.size(), 1u);
    EXPECT_TRUE(session_->take_cross_day_logout_request());
}

// ============================================================================
// 运行期资金刷新（ADR 0055 / #458）：四类触发源 + 合并 + 写路径 + 失败退避
// ============================================================================

TEST_F(TdPositionLifecycleTest, RuntimeFundRefreshTriggersOnOrderAndWritesRowFrame) {
    seed_today_position_row();
    // 历史资金行（上一交易日）：运行期刷新只 upsert 当日行，历史行不可变。
    raw_exec(
        "INSERT INTO trading_accounts (account_id, date, balance, available, seq, gateway)"
        " VALUES ('acc1','20261008',999.0,888.0,5,'dztd_test')");
    enable_runtime_fund_refresh();

    trigger_order_event(1);
    session_->pump_query_lane();  // 确定时钟下测试直接驱动（生产由 lane 定时器回调）
    ASSERT_EQ(sent_fund_queries().size(), 1u);

    feed_fund_response(sent_fund_queries().back().request_id, /*balance=*/123456.0);
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT CAST(balance AS INTEGER) FROM trading_accounts"
                         " WHERE date='20261009'"),
              123456);
    EXPECT_GT(scalar_int("SELECT seq FROM trading_accounts WHERE date='20261009'"), 0);
    const auto frames = read_frame_instruments();
    ASSERT_EQ(frames.funds.size(), 1u);
    EXPECT_EQ(frames.funds[0], "acc1");
    // 运行期写当日行不推进锚点日（两快照表 MAX(date) 同日）。
    EXPECT_EQ(scalar_int("SELECT MAX(date) FROM positions"), 20261009);
    EXPECT_EQ(scalar_int("SELECT MAX(date) FROM trading_accounts"), 20261009);
    // 历史日资金行保持原值（不改写、不删除）。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261008'"), 1);
    EXPECT_EQ(scalar_int("SELECT CAST(balance AS INTEGER) FROM trading_accounts"
                         " WHERE date='20261008'"),
              999);
}

TEST_F(TdPositionLifecycleTest, RuntimeFundRefreshCoalescesWindowAndReplenishesAfterSend) {
    seed_today_position_row();
    enable_runtime_fund_refresh();

    // 间隔窗口内多类事件（委托 x2 + 成交）只产生 1 笔查询。
    trigger_order_event(1);
    trigger_trade_event(1);
    trigger_order_event(2);
    session_->pump_query_lane();
    ASSERT_EQ(sent_fund_queries().size(), 1u) << "window events must coalesce";
    const int first_id = sent_fund_queries().back().request_id;

    // 查询在途期间到达的事件：收口后补查一次（不丢）。
    trigger_order_event(3);
    feed_fund_response(first_id);
    session_->pump_query_lane();  // 最小间隔未到 → 不发
    EXPECT_EQ(sent_fund_queries().size(), 1u);

    advance_clock(1100);
    session_->pump_query_lane();
    ASSERT_EQ(sent_fund_queries().size(), 2u) << "event during in-flight must be re-queried";
}

TEST_F(TdPositionLifecycleTest, RuntimeFundRefreshRespectsPositionBaselineGuard) {
    // 持仓基准未就绪（ADR 0045 决策 4）：不写资金行、不推帧，避免锚点日被单独推进。
    seed_today_position_row();
    enable_runtime_fund_refresh(/*position_ok=*/false);

    trigger_trade_event(1);
    session_->pump_query_lane();
    ASSERT_EQ(sent_fund_queries().size(), 1u);
    feed_fund_response(sent_fund_queries().back().request_id);
    flush_persist();

    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0)
        << "fund row must not be written when the position baseline is not ready";
    EXPECT_TRUE(read_frame_instruments().funds.empty());
}

TEST_F(TdPositionLifecycleTest, RuntimeFundRefreshSuppressedBeforeReady) {
    // 登录缓冲 / 重放 / 未就绪阶段：事件不置脏，也不产生查询。
    enable_runtime_fund_query_send();
    trigger_order_event(1);
    trigger_trade_event(1);
    // 事件发生在非 Ready 阶段：不置脏。随后即使进入 Ready，也不能凭空补一笔。
    session_->enter_ready_for_test();
    session_->pump_query_lane();
    EXPECT_TRUE(sent_fund_queries().empty());
}

TEST_F(TdPositionLifecycleTest, RuntimeFundRefreshTriggeredByTransferEvents) {
    seed_today_position_row();
    enable_runtime_fund_refresh();

    trigger_transfer_rsp();
    session_->pump_query_lane();
    ASSERT_EQ(sent_fund_queries().size(), 1u);
    feed_fund_response(sent_fund_queries().back().request_id);
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
    {
        const auto first_frames = read_frame_instruments();
        ASSERT_EQ(first_frames.funds.size(), 1u);
        EXPECT_EQ(first_frames.funds[0], "acc1");
    }
    const int64_t first_seq = scalar_int("SELECT seq FROM trading_accounts WHERE date='20261009'");

    // 出入金实时通知（银行权威）同样触发；等最小间隔后补一笔。
    trigger_transfer_rtn();
    advance_clock(1100);
    session_->pump_query_lane();
    ASSERT_EQ(sent_fund_queries().size(), 2u);
    feed_fund_response(sent_fund_queries().back().request_id, /*balance=*/200000.0);
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1)
        << "same-day refresh upserts the single business-key row";
    EXPECT_EQ(scalar_int("SELECT CAST(balance AS INTEGER) FROM trading_accounts"
                         " WHERE date='20261009'"),
              200000);
    // AC6：每次成功刷新都推新帧并取新 seq（不做「值未变不写」优化）。
    const auto second_frames = read_frame_instruments();
    ASSERT_EQ(second_frames.funds.size(), 1u);
    EXPECT_EQ(second_frames.funds[0], "acc1");
    EXPECT_GT(scalar_int("SELECT seq FROM trading_accounts WHERE date='20261009'"), first_seq);
}

TEST_F(TdPositionLifecycleTest, RuntimeFundRefreshFailureBacksOffAndNotifiesThrottled) {
    seed_today_position_row();
    enable_runtime_fund_refresh();
    backend().trading_account_query_return_code = -3;  // 柜台流控拒绝 → 发送失败路径

    // 每轮失败 4 次 = 1 次退避耗尽（≤3 次重试）；事件重新武装后下一轮再试。
    auto exhaust_one_round = [&](int64_t ref_base) {
        for (int i = 0; i < 4; ++i) {
            trigger_order_event(ref_base + i);
            session_->pump_query_lane();
            advance_clock(10000);  // 跨过退避窗口（虚拟时钟，不 sleep）
        }
    };
    exhaust_one_round(100);
    EXPECT_EQ(sent_fund_queries().size(), 4u);
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_[0].level, dztrader::NotifyLevel::Error);
    EXPECT_FALSE(notifications_[0].popup) << "运行期刷新失败不得弹窗";

    // 5 分钟限频窗口内再次耗尽：不再通知（日志留证）。
    exhaust_one_round(200);
    EXPECT_EQ(notifications_.size(), 1u);

    // 超出窗口后可再次通知。
    advance_clock(301000);
    exhaust_one_round(300);
    EXPECT_EQ(notifications_.size(), 2u);
}

TEST_F(TdPositionLifecycleTest, RuntimeFundRefreshBusinessErrorAndOnRspErrorBackoff) {
    seed_today_position_row();
    enable_runtime_fund_refresh();

    // 业务错误（is_last 带 ErrorID）：不写表不推帧，进入退避（不悬挂）。
    trigger_order_event(1);
    session_->pump_query_lane();
    ASSERT_EQ(sent_fund_queries().size(), 1u);
    const int first_id = sent_fund_queries().back().request_id;
    OnRspQryTradingAccountField failed{};
    failed.rsp_info = CThostFtdcRspInfoField{};
    failed.rsp_info->ErrorID = 31;
    std::strcpy(failed.rsp_info->ErrorMsg, "insufficient");
    failed.request_id = first_id;
    failed.is_last = true;
    failed.account_id = "acc1";
    session_->on_rsp_qry_trading_account(failed);
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0);

    // OnRspError（通用错误响应）按在途 request id 路由到同一失败路径。
    advance_clock(1100);
    session_->pump_query_lane();
    ASSERT_EQ(sent_fund_queries().size(), 2u);
    OnTdRspErrorField rsp_error{};
    rsp_error.rsp_info = CThostFtdcRspInfoField{};
    rsp_error.rsp_info->ErrorID = 3;
    rsp_error.request_id = sent_fund_queries().back().request_id;
    session_->on_rsp_error(rsp_error);

    // 退避后第三笔成功：正常写行，证明失败不会永久停住通道。
    // 第 2 次失败退避翻倍（1100 * 2^(2-1) = 2200ms，ADR 0055 决策 6）。
    advance_clock(2200);
    session_->pump_query_lane();
    ASSERT_EQ(sent_fund_queries().size(), 3u);
    feed_fund_response(sent_fund_queries().back().request_id);
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);
}

TEST_F(TdPositionLifecycleTest, RuntimeFundRefreshLateResponseAfterDisconnectIsDropped) {
    seed_today_position_row();
    enable_runtime_fund_refresh();
    trigger_order_event(1);
    session_->pump_query_lane();
    ASSERT_EQ(sent_fund_queries().size(), 1u);
    const int request_id = sent_fund_queries().back().request_id;

    session_->on_front_disconnected(0);  // 断线：generation 前进，旧响应作废
    feed_fund_response(request_id);
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 0)
        << "late runtime response after leaving Ready must not be written";
}

TEST_F(TdPositionLifecycleTest, ManualRefreshRequestMarksDirtyOnlyWhenReady) {
    seed_today_position_row();
    enable_runtime_fund_query_send();

    // 非 Ready：手动刷新请求被拒绝，不置脏不查询（契约 td-refresh：只对 Ready 账户受理）。
    EXPECT_FALSE(session_->request_fund_refresh());
    session_->pump_query_lane();
    EXPECT_TRUE(sent_fund_queries().empty());

    // Ready：受理并进入同一置脏路径（受查询通道合并/限速）。
    session_->enter_ready_for_test();
    EXPECT_TRUE(session_->request_fund_refresh());
    session_->pump_query_lane();
    ASSERT_EQ(sent_fund_queries().size(), 1u);
    feed_fund_response(sent_fund_queries().back().request_id);
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1);

    // 断线后再次拒绝（会话已不可查询）。
    session_->on_front_disconnected(0);
    EXPECT_FALSE(session_->request_fund_refresh());
}

TEST_F(TdPositionLifecycleTest, RuntimeFundRefreshTimerWiringDrivesPump) {
    seed_today_position_row();
    enable_runtime_fund_refresh();
    trigger_order_event(1);

    // 事件置脏后应排好 lane 定时器（0 延迟 = 立即可发）；真正触发来自 TimerQueue::tick。
    ASSERT_FALSE(timer_queue_.empty());
    timer_queue_.tick();
    EXPECT_EQ(sent_fund_queries().size(), 1u)
        << "lane timer must drive pump_query_lane (not test-only manual call)";
}

TEST_F(TdPositionLifecycleTest, RuntimeFundRefreshTimeoutEntersBackoff) {
    seed_today_position_row();
    enable_runtime_fund_refresh();
    trigger_order_event(1);
    session_->pump_query_lane();
    ASSERT_EQ(sent_fund_queries().size(), 1u);
    const int first_id = sent_fund_queries().back().request_id;

    // 响应丢失 → 10s 超时收口（测试注入同一收口逻辑，不 sleep）：不写表、进入退避。
    session_->expire_runtime_query_timeout_for_test();
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), 0);

    advance_clock(1100);  // 第 1 次失败退避 = min_gap
    session_->pump_query_lane();
    ASSERT_EQ(sent_fund_queries().size(), 2u) << "timeout must not stop the channel";
    EXPECT_NE(sent_fund_queries().back().request_id, first_id);
}

TEST_F(TdPositionLifecycleTest, RuntimeFundRefreshResetsOnDisconnect) {
    seed_today_position_row();
    enable_runtime_fund_refresh();
    trigger_order_event(1);
    session_->pump_query_lane();
    ASSERT_EQ(sent_fund_queries().size(), 1u);

    session_->on_front_disconnected(0);  // 断线：通道复位、状态离开 Ready
    // 断线期间的事件不置脏（不排队补查）。
    trigger_order_event(2);
    session_->pump_query_lane();
    EXPECT_EQ(sent_fund_queries().size(), 1u) << "disconnected session must not schedule queries";

    // 重连后重新 Ready：断线前的在途/待查必须已清空——新事件能立即再发一笔，
    // 而不是被旧的 in-flight 永久挡住（falsifiable：reset 缺失时这里不会发）。
    session_->enter_ready_for_test();
    trigger_order_event(3);
    session_->pump_query_lane();
    EXPECT_EQ(sent_fund_queries().size(), 2u) << "lane must be reset across disconnect";
}

// ============================================================================
// 登录链后段失败的可观测性 + 结算确认看门狗 (#488 / #496)
//
// 为什么放在本目标: 这里是全仓唯一「真 AccountSession + 已注入 notify 回调 + 真 TimerQueue」
// 的夹具。失败出口的承诺是「状态停在失败态 + 写对 last_error + 用户看得见」——三段都必须
// 在真会话上验, 只测纯函数 (文案) 证明不了 notify_ 真被调用, 只测状态机 (td_state_test)
// 证明不了通知被接住 (那正是 #488 修的缺陷: 5 个调用点丢弃返回值) 与会话层传的码
// (那正是 #496 的验收点: instruments_rejected 三种来源归到同一个码).
//
// 确定性来源: 结算发送经假 CTP 库（`FakeCtpBackend::settlement_confirm_return_code` 配置
// 返回码、`settlement_confirm_requests` 记录请求）, 看门狗经 expire_*_for_test 注入同一
// 收口逻辑, 以及 0 延迟定时器 + timer_queue_.tick()。不用 sleep。
// ============================================================================

TEST_F(TdPositionLifecycleTest, SettlementConfirmFirstTimeoutResendsAndKeepsConfirming) {
    // #790: 首次看门狗超时**不判失败** —— 现场实测柜台成功响应可能晚于 60 秒看门狗
    // (75–199 秒), 直接转失败态会让「柜台其实确认成功」永久停在失败。超时后保持
    // Confirming 并重发一次 (假 CTP 后端请求记录再增一笔), 看门狗随之重新武装。
    session_->advance_login_chain_for_test(TdState::LoggedIn);
    session_->request_settlement_confirm_for_test();
    auto& sent_requests = backend().settlement_confirm_requests;
    ASSERT_EQ(sent_requests.size(), 1u) << "the first attempt must really be sent";
    ASSERT_GT(sent_requests.back().request_id, 0)
        << "premise: the backend must record the real in-flight id";
    ASSERT_EQ(session_->state(), TdState::Confirming);
    ASSERT_FALSE(timer_queue_.empty()) << "the first watchdog must be armed right after sending";

    // 柜台不回响应 → 首次看门狗收口 (生产由 TimerQueue 回调; 这里注入同一收口逻辑, 不 sleep)。
    session_->expire_settlement_confirm_timeout_for_test();

    // 重发一次且状态仍停在 Confirming: 迟到成功响应仍可能在这次尝试窗口里到达。
    EXPECT_EQ(sent_requests.size(), 2u) << "the first timeout must resend exactly once";
    EXPECT_NE(sent_requests[1].request_id, sent_requests[0].request_id)
        << "a resend must use a new request id";
    EXPECT_EQ(session_->state(), TdState::Confirming) << "a single timeout must not fail the stage";
    EXPECT_EQ(session_->state_machine().status().progress_current, 7);
    EXPECT_EQ(session_->state_machine().status().progress_desc, "结算单确认...");
    // #790: 标记只在两次尝试都耗尽后才置位。
    EXPECT_FALSE(session_->state_machine().status().settlement_unconfirmed);
    // 看门狗重新武装: 没有它, 重发后的尝试就再无收口回调 (静默卡死)。
    ASSERT_FALSE(timer_queue_.empty()) << "the resend must re-arm the watchdog";
    EXPECT_LE(timer_queue_.next_timeout(), kSettlementConfirmTimeout);
    EXPECT_TRUE(notifications_.empty()) << "a retried timeout must not notify the user";
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value())
        << "a retried timeout is not a failure: nothing may be written to last_error";
}

TEST_F(TdPositionLifecycleTest, SettlementConfirmSecondTimeoutContinuesLoginWithUnconfirmedMarker) {
    // #790: 两次尝试均无响应 → **不伪装成正常就绪**, 也不进失败态: 置
    // settlement_unconfirmed 标记后继续登录链 (Confirming → LoadingInstruments, 8/10)
    // 并自动发起合约查询（假 CTP 后端记录请求与真实在途 id）。
    session_->advance_login_chain_for_test(TdState::LoggedIn);
    session_->request_settlement_confirm_for_test();
    auto& confirm_requests = backend().settlement_confirm_requests;
    ASSERT_EQ(confirm_requests.size(), 1u) << "premise: the first attempt must be sent";
    ASSERT_EQ(session_->state(), TdState::Confirming);

    session_->expire_settlement_confirm_timeout_for_test();
    ASSERT_EQ(confirm_requests.size(), 2u) << "premise: the first timeout had resent once";
    ASSERT_EQ(session_->state(), TdState::Confirming);

    // 第二次超时: 尝试次数已到上限 → 继续登录 (而不是继续重发或停在失败态)。
    const size_t instrument_baseline = backend().instrument_query_requests.size();
    session_->expire_settlement_confirm_timeout_for_test();

    EXPECT_EQ(confirm_requests.size(), 2u)
        << "exactly two attempts; the second timeout must not resend";
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments)
        << "both attempts exhausted: the login chain must continue instead of failing";
    EXPECT_EQ(session_->state_machine().status().progress_current, 8);
    EXPECT_EQ(session_->state_machine().status().progress_desc, "加载合约...");
    EXPECT_TRUE(session_->state_machine().status().settlement_unconfirmed)
        << "the degraded session must be visible on the status frame";
    // 不写 last_error、不推失败通知: 「未确认」是本次会话的降级标记, 不是失败态。
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_TRUE(notifications_.empty())
        << "continuing the login chain is not a failure notification";
    // 自动进入下一段: 合约查询已发出 (假 CTP 后端捕获到真实在途 id)。
    ASSERT_EQ(backend().instrument_query_requests.size(), instrument_baseline + 1)
        << "the chain must continue into instruments loading";
    EXPECT_GT(backend().instrument_query_requests.back().request_id, 0)
        << "the chain must continue into instruments loading";
    EXPECT_FALSE(timer_queue_.empty()) << "the instruments load watchdog must be armed";
}

TEST_F(TdPositionLifecycleTest, LateSettlementConfirmSuccessAfterResendIsAccepted) {
    // #790 判据翻转: 首次超时重发后, **迟到成功响应必须被接受** —— 接受判据是会话代际 +
    // 同一会话交易日, 不是 request_id (重发换了号, 迟到响应必然对不上旧号; 现场实测
    // 75–199 秒迟到成功, 旧判据把它永久丢掉)。
    session_->advance_login_chain_for_test(TdState::LoggedIn);
    session_->request_settlement_confirm_for_test();
    session_->expire_settlement_confirm_timeout_for_test();
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 2u)
        << "premise: the first timeout had resent once";
    ASSERT_EQ(session_->state(), TdState::Confirming);
    ASSERT_TRUE(notifications_.empty());

    // 陌生 request_id: 不是任何一次尝试的在途号 (证明请求号不再是判据)。
    constexpr int kForeignRequestId = 987654;
    const size_t instrument_baseline = backend().instrument_query_requests.size();
    session_->on_rsp_settlement_confirm(
        settlement_confirm_response(kForeignRequestId, /*error_id=*/0, kTradingDayText));

    EXPECT_EQ(session_->state(), TdState::LoadingInstruments)
        << "a late success within the same session must still be accepted";
    EXPECT_EQ(session_->state_machine().status().progress_current, 8);
    EXPECT_FALSE(session_->state_machine().status().settlement_unconfirmed)
        << "an accepted late success must not leave the degraded marker set";
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_TRUE(notifications_.empty()) << "success must not raise a failure notification";
    ASSERT_EQ(backend().instrument_query_requests.size(), instrument_baseline + 1)
        << "the accepted response must continue into instruments loading";
    EXPECT_GT(backend().instrument_query_requests.back().request_id, 0)
        << "the accepted response must continue into instruments loading";
}

TEST_F(TdPositionLifecycleTest, SettlementConfirmResponseOnOtherTradingDayIsAcceptedWithWarning) {
    // #790: 交易日不符（ConfirmDate != 会话交易日）目前只记 WARN 并**照常接受** ——
    // CTP 该字段语义未经实机确认 (AC14 ⏳)，夜盘会话交易日与自然日可能不同，严格丢弃会把
    // 正常夜盘登录误判成「结算单未确认」。真正拒收的是「会话代际不符 / 已不在等待」两种。
    session_->advance_login_chain_for_test(TdState::LoggedIn);
    session_->request_settlement_confirm_for_test();
    ASSERT_EQ(session_->state(), TdState::Confirming);

    const size_t instrument_baseline = backend().instrument_query_requests.size();
    session_->on_rsp_settlement_confirm(
        settlement_confirm_response(987654, /*error_id=*/0, "20261210"));

    EXPECT_EQ(session_->state(), TdState::LoadingInstruments)
        << "a ConfirmDate mismatch must not drop an otherwise acceptable response";
    EXPECT_FALSE(session_->state_machine().status().settlement_unconfirmed);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_TRUE(notifications_.empty());
    ASSERT_EQ(backend().instrument_query_requests.size(), instrument_baseline + 1)
        << "the accepted response must continue the login chain";
    EXPECT_GT(backend().instrument_query_requests.back().request_id, 0)
        << "the accepted response must continue the login chain";
    // 接受即收口: 结算确认看门狗被取消。队列此刻非空是**合约加载看门狗**（继续登录时新武装），
    // 不是结算确认那条 —— 若结算看门狗没取消，它会在 60s 后对已推进的链条再触发一次超时。
    EXPECT_EQ(session_->state_machine().status().progress_current, 8);
}

TEST_F(TdPositionLifecycleTest, SettlementConfirmResponseFromStaleGenerationIsIgnored) {
    // 会话代际是接受判据「同一会话」的纵深防御: 本用例用 advance_login_chain_for_test 摆出
    // 「generation 前进后又回到 Confirming」这一**生产上不可达**的组合（生产进入 Confirming
    // 必经 req_settlement_confirm，它会刷新代际快照），只为把该不变量钉成可判别的断言 ——
    // 将来若有人把快照刷新点挪走/删掉守卫，本用例会红。
    session_->advance_login_chain_for_test(TdState::LoggedIn);
    session_->request_settlement_confirm_for_test();
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
    ASSERT_EQ(session_->state(), TdState::Confirming);

    // 断线: generation_ 前进 (看门狗取消), 状态离开 Confirming。
    session_->on_front_disconnected(0);
    ASSERT_EQ(session_->state(), TdState::Disconnected);

    // 新链重放到 Confirming (不重新发请求: 代际快照仍是旧链的) —— 旧链迟到响应的着陆窗口。
    session_->advance_login_chain_for_test(TdState::Confirming);
    ASSERT_EQ(session_->state(), TdState::Confirming);

    const size_t instrument_baseline = backend().instrument_query_requests.size();
    session_->on_rsp_settlement_confirm(
        settlement_confirm_response(backend().settlement_confirm_requests.front().request_id,
                                    /*error_id=*/0, kTradingDayText));

    EXPECT_EQ(session_->state(), TdState::Confirming)
        << "a response from the previous generation must be dropped even while Confirming";
    EXPECT_TRUE(notifications_.empty());
    EXPECT_EQ(backend().instrument_query_requests.size(), instrument_baseline)
        << "the stale response must not start the instrument query";
}

TEST_F(TdPositionLifecycleTest, SettlementConfirmResponseAfterFailureIsIgnored) {
    // 已停在失败态 (状态非 Confirming) 的迟到响应必须丢弃: 接受会让一次已通知失败的登录
    // 在半路复活, 并发起一条没有收尾归属的合约查询 (即 #488 修掉的形态)。
    backend().settlement_confirm_return_code = -1;
    session_->advance_login_chain_for_test(TdState::LoggedIn);
    session_->request_settlement_confirm_for_test();
    ASSERT_EQ(session_->state(), TdState::SettlementConfirmFailed);
    ASSERT_EQ(notifications_.size(), 1u);

    session_->on_rsp_settlement_confirm(
        settlement_confirm_response(987654, /*error_id=*/0, kTradingDayText));

    EXPECT_EQ(session_->state(), TdState::SettlementConfirmFailed)
        << "a late success must not push the chain into instruments loading";
    EXPECT_EQ(notifications_.size(), 1u) << "a late response must not raise another notification";
    EXPECT_TRUE(timer_queue_.empty()) << "a late response must not schedule the instrument query";
}

TEST_F(TdPositionLifecycleTest, SettlementConfirmSendRejectionStopsAtFailedStageAndNotifies) {
    // 发送被拒 (ret != 0): 必须停在 SettlementConfirmFailed (7/10) + 弹窗。
    // 契约 td-status §2.5 把「发送被拒」与「柜台拒绝」并到同一个码 settlement_rejected
    // ——用户看到的是同一件事 (这次确认被拒了), 不分裂成两个码。
    backend().settlement_confirm_return_code = -1;
    session_->advance_login_chain_for_test(TdState::LoggedIn);
    session_->request_settlement_confirm_for_test();

    EXPECT_EQ(session_->state(), TdState::SettlementConfirmFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 7);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "settlement_rejected");
    EXPECT_EQ(last_error->error_id, 0) << "a send rejection is not a counter verdict";
    ASSERT_EQ(notifications_.size(), 1u) << "a rejected settlement confirm send must be visible";
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_.front().popup);
    EXPECT_NE(notifications_.front().message.find("发送结算单确认请求失败"), std::string::npos)
        << notifications_.front().message;
    EXPECT_TRUE(timer_queue_.empty()) << "a rejected send must not leave a watchdog armed";
}

TEST_F(TdPositionLifecycleTest, SettlementConfirmFailureResponseStopsAtFailedStageAndNotifies) {
    // 柜台明确拒绝 (ErrorID != 0): 停在失败态 (7/10) + 写 last_error + 通知
    // (此前返回值被丢弃, 失败无痕)。#790 起这是**唯一**进本失败态的响应路径
    // (超时不再进失败态, 走「重发/继续登录」)。
    session_->advance_login_chain_for_test(TdState::LoggedIn);
    const size_t confirm_baseline = backend().settlement_confirm_requests.size();
    session_->request_settlement_confirm_for_test();
    ASSERT_EQ(session_->state(), TdState::Confirming);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), confirm_baseline + 1)
        << "premise: the settlement confirm must be sent";
    const int request_id = backend().settlement_confirm_requests.back().request_id;
    ASSERT_GT(request_id, 0) << "premise: the backend must observe the in-flight id";

    // 无 settlement_info_confirm (ConfirmDate 为空): 拒绝响应若无交易日可读,
    // 仍必须被接受并按失败处置 (不能把唯一一条拒绝响应误报成「超时」)。
    session_->on_rsp_settlement_confirm(
        settlement_confirm_response(request_id, /*error_id=*/3, nullptr, "CTP:结算单确认失败"));

    EXPECT_EQ(session_->state(), TdState::SettlementConfirmFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 7);
    EXPECT_EQ(session_->state_machine().status().progress_desc, "结算单确认失败");
    // 柜台拒绝带 CTP error_id (契约 td-status §2.5: 仅 *_rejected 有意义)。
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "settlement_rejected");
    EXPECT_EQ(last_error->error_id, 3);
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_.front().popup);
    // 只比平台无关前缀，理由同 SettlementConfirmErrorResponseKeepsErrorCode（Windows 的
    // GBK→UTF-8 转换会把测试里的 UTF-8 中文字节变成 mojibake；Linux 不会）。
    EXPECT_EQ(notifications_.front().message.find("结算单确认失败（柜台拒绝，错误码 3："), 0u)
        << notifications_.front().message;
    EXPECT_TRUE(timer_queue_.empty()) << "the response must cancel the watchdog";
}

TEST_F(TdPositionLifecycleTest, SettlementConfirmRejectionWithCleanConfirmDateStillFails) {
    // 响应自带**正确的** ConfirmDate 也不改变「柜台拒绝」的裁决: 交易日只用于判定
    // 「这条响应属于本会话」, 不用于判定成功与否 (成功与否只看 rsp_info.ErrorID)。
    session_->advance_login_chain_for_test(TdState::LoggedIn);
    const size_t confirm_baseline = backend().settlement_confirm_requests.size();
    session_->request_settlement_confirm_for_test();
    ASSERT_EQ(session_->state(), TdState::Confirming);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), confirm_baseline + 1)
        << "premise: the settlement confirm must be sent";
    const int request_id = backend().settlement_confirm_requests.back().request_id;
    ASSERT_GT(request_id, 0) << "premise: the backend must observe the in-flight id";

    session_->on_rsp_settlement_confirm(settlement_confirm_response(
        request_id, /*error_id=*/7, kTradingDayText, "CTP:未到结算确认时间"));

    EXPECT_EQ(session_->state(), TdState::SettlementConfirmFailed)
        << "a matching trading day must not turn a counter rejection into success";
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "settlement_rejected");
    EXPECT_EQ(last_error->error_id, 7);
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_NE(notifications_.front().message.find("错误码 7"), std::string::npos)
        << notifications_.front().message;
    EXPECT_TRUE(timer_queue_.empty()) << "the response must cancel the watchdog";
}

TEST_F(TdPositionLifecycleTest, SettlementConfirmErrorResponseKeepsErrorCode) {
    // #790 AC: 柜台经 OnRspError 拒绝结算确认 —— 此前该请求号不在路由表里, 错误被整条丢弃,
    // 只能等看门狗报「超时」, 柜台真实错误码与原因全丢。现在按在途号归位: 停失败态、
    // 码 settlement_rejected、保留 error_id, 且不再补一条「超时」误报。
    session_->advance_login_chain_for_test(TdState::LoggedIn);
    const size_t confirm_baseline = backend().settlement_confirm_requests.size();
    session_->request_settlement_confirm_for_test();
    ASSERT_EQ(session_->state(), TdState::Confirming);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), confirm_baseline + 1)
        << "premise: the settlement confirm must be sent";
    const int request_id = backend().settlement_confirm_requests.back().request_id;
    ASSERT_GT(request_id, 0) << "premise: the backend must observe the in-flight id";

    OnTdRspErrorField rsp_error{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 7;
    std::strcpy(info.ErrorMsg, "CTP:未到结算确认时间");
    rsp_error.rsp_info = info;
    rsp_error.request_id = request_id;
    session_->on_rsp_error(rsp_error);

    EXPECT_EQ(session_->state(), TdState::SettlementConfirmFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 7);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "settlement_rejected")
        << "a counter rejection is not a timeout: the code must say rejected";
    EXPECT_EQ(last_error->error_id, 7) << "the counter error id must be preserved";
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_.front().popup);
    EXPECT_NE(notifications_.front().message.find("错误码 7"), std::string::npos)
        << notifications_.front().message;
    // 只断言平台无关的**前缀**，不逐字比较柜台 ErrorMsg 尾巴：Windows 侧 `to_utf8_from_gbk`
    // 会把测试里写的 UTF-8 中文字节按 GBK 解码（Linux 侧是恒等转换），逐字断言会在 Windows
    // 因 mojibake 误红 —— 与既有 instruments 失败用例同一口径（同样只比前缀）。
    EXPECT_EQ(notifications_.front().message.find("结算单确认失败（柜台返回错误，错误码 7："), 0u)
        << notifications_.front().message;
    // 会怎样那段由本仓字面量拼装、不经过转换链, 所以可以断言子串 (#808)。
    EXPECT_NE(notifications_.front().message.find("本次登录不再重试"), std::string::npos);
    // 定时器已取消: 不会再补一条看门狗「超时」误报。
    EXPECT_TRUE(timer_queue_.empty()) << "the error response must cancel the watchdog";
}

TEST_F(TdPositionLifecycleTest, SettlementLockoutRejectionSaysAutoRetryStopped) {
    // #808 / #791: 锁号码落在结算确认失败态时, 进程级标记已停自动恢复 —— 文案必须说
    // 「已停止自动重试」, 不能承诺「下一个登录时刻自动登出重登」(标记按五个失败态观察)。
    session_->advance_login_chain_for_test(TdState::LoggedIn);
    const size_t confirm_baseline = backend().settlement_confirm_requests.size();
    session_->request_settlement_confirm_for_test();
    ASSERT_EQ(session_->state(), TdState::Confirming);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), confirm_baseline + 1)
        << "premise: the settlement confirm must be sent";
    const int request_id = backend().settlement_confirm_requests.back().request_id;
    ASSERT_GT(request_id, 0);

    OnTdRspErrorField rsp_error{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 75;
    std::strcpy(info.ErrorMsg, "CTP:login forbidden");
    rsp_error.rsp_info = info;
    rsp_error.request_id = request_id;
    session_->on_rsp_error(rsp_error);

    EXPECT_EQ(session_->state(), TdState::SettlementConfirmFailed);
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_NE(notifications_.front().message.find("已停止自动重试，需人工检查配置"),
              std::string::npos)
        << notifications_.front().message;
    EXPECT_EQ(notifications_.front().message.find("本次登录不再重试"), std::string::npos)
        << "a lockout must not promise the scheduled auto-recovery: "
        << notifications_.front().message;
}

TEST_F(TdPositionLifecycleTest, SettlementConfirmErrorResponseAfterReconnectKeepsErrorCode) {
    // #790 审查补洞: 断线自动重连后 generation_ 已自增, 而查询代际仍是上一代查询快照 ——
    // on_rsp_error 的「旧代际错误一律丢弃」守卫会把新链这条结算确认错误整条吞掉 (错误码
    // 丢失, 只剩看门狗两次超时后的降级标记)。发送结算确认时同步查询代际
    // （`snapshot_query_generation()`）, 让守卫对本次
    // 尝试生效, 错误码在重连链上同样保留。
    // 断线让 generation_ 自增 (查询代际保持旧值), 再重放到 LoggedIn 重新发确认。
    session_->advance_login_chain_for_test(TdState::Connected);
    ASSERT_EQ(session_->state(), TdState::Connected) << "premise: not Idle, so disconnect is real";
    session_->on_front_disconnected(0);
    ASSERT_EQ(session_->state(), TdState::Disconnected);
    session_->advance_login_chain_for_test(TdState::LoggedIn);
    const size_t confirm_baseline = backend().settlement_confirm_requests.size();
    session_->request_settlement_confirm_for_test();
    ASSERT_EQ(session_->state(), TdState::Confirming);
    ASSERT_EQ(backend().settlement_confirm_requests.size(), confirm_baseline + 1)
        << "premise: the settlement confirm must be sent";
    const int request_id = backend().settlement_confirm_requests.back().request_id;
    ASSERT_GT(request_id, 0) << "premise: the backend must observe the in-flight id";

    OnTdRspErrorField rsp_error{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 7;
    std::strcpy(info.ErrorMsg, "CTP:未到结算确认时间");
    rsp_error.rsp_info = info;
    rsp_error.request_id = request_id;
    session_->on_rsp_error(rsp_error);

    EXPECT_EQ(session_->state(), TdState::SettlementConfirmFailed)
        << "a counter rejection on a reconnected chain must not be swallowed by the old-"
           "generation guard";
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "settlement_rejected");
    EXPECT_EQ(last_error->error_id, 7) << "the counter error id must survive the reconnect";
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_NE(notifications_.front().message.find("错误码 7"), std::string::npos)
        << notifications_.front().message;
    EXPECT_TRUE(timer_queue_.empty()) << "the error response must cancel the watchdog";
}

TEST_F(TdPositionLifecycleTest, InstrumentsLoadFailureStopsAtFailedStageAndNotifies) {
    // 合约查询 is_last 带错误 (#496): 停在 InstrumentsLoadFailed (8/10「合约加载失败」),
    // 不再回退 LoggedIn (6) 这个正常中间态, 且写 last_error + 推通知 (#488)。
    // 这是 instruments_rejected 的第三种来源 (前两种见发送被拒 / OnRspError 两条用例)。
    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    ASSERT_EQ(session_->state(), TdState::LoadingInstruments);

    OnRspQryInstrumentField failed{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 7;
    std::strcpy(info.ErrorMsg, "CTP:未到合约加载时段");
    failed.rsp_info = info;
    failed.is_last = true;
    failed.request_id = 0;  // 夹具未发起查询, 在途 id = 0
    session_->on_rsp_qry_instrument(failed);

    EXPECT_EQ(session_->state(), TdState::InstrumentsLoadFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 8);
    EXPECT_EQ(session_->state_machine().status().progress_desc, "合约加载失败");
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "instruments_rejected");
    EXPECT_EQ(last_error->error_id, 7);
    ASSERT_EQ(notifications_.size(), 1u) << "an instruments load failure must reach the user";
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_.front().popup);
    EXPECT_NE(notifications_.front().message.find("合约加载失败（柜台拒绝，错误码 7："),
              std::string::npos)
        << notifications_.front().message;
    // 会怎样那段是本仓字面量（不经过 CTP 编码转换链），断言平台无关子串 (#808)。
    EXPECT_NE(notifications_.front().message.find("本次登录不再重试"), std::string::npos);
}

TEST_F(TdPositionLifecycleTest, InstrumentsLockoutRejectionSaysAutoRetryStopped) {
    // #808 / #791: 锁号码落在合约加载失败态时, 进程级标记已停自动恢复 —— 文案必须说
    // 「已停止自动重试」(标记按五个失败态观察, 见 TdLoginLockout)。
    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    ASSERT_EQ(session_->state(), TdState::LoadingInstruments);

    OnRspQryInstrumentField failed{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 75;
    std::strcpy(info.ErrorMsg, "CTP:login forbidden");
    failed.rsp_info = info;
    failed.is_last = true;
    failed.request_id = 0;
    session_->on_rsp_qry_instrument(failed);

    EXPECT_EQ(session_->state(), TdState::InstrumentsLoadFailed);
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_NE(notifications_.front().message.find("已停止自动重试，需人工检查配置"),
              std::string::npos)
        << notifications_.front().message;
    EXPECT_EQ(notifications_.front().message.find("本次登录不再重试"), std::string::npos)
        << "a lockout must not promise the scheduled auto-recovery: "
        << notifications_.front().message;
}

TEST_F(TdPositionLifecycleTest, InstrumentsLoadFailureOutsideLoadingInstrumentsIsSilent) {
    // 状态机拒绝转移 (此刻不在 LoadingInstruments) 时不推送: 弹窗会对不上界面状态
    // (与 #407 / notify_login_failed 同一取舍, 也防止将来把 push 提到 guard 之前).
    ASSERT_EQ(session_->state(), TdState::Idle);
    OnRspQryInstrumentField failed{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 7;
    std::strcpy(info.ErrorMsg, "CTP:未到合约加载时段");
    failed.rsp_info = info;
    failed.is_last = true;
    failed.request_id = 0;
    session_->on_rsp_qry_instrument(failed);

    EXPECT_TRUE(notifications_.empty());
    EXPECT_EQ(session_->state(), TdState::Idle) << "state machine must not move on a rejected step";
}

TEST_F(TdPositionLifecycleTest, LoginChainFailureWithoutNotifyCallbackDoesNotCrash) {
    // notify_ 为空 (无 UI / 部分测试) 时: 状态照常转移、不崩、不新增日志噪音。
    auto bare_harness = make_bare_harness("acc_bare", /*notify=*/nullptr);
    AccountSession& bare_session = bare_harness->session();
    bare_session.set_trading_day(kDay);
    // #790: 两次超时后继续登录会发合约查询；假 CTP 库默认返回码 0，结算确认与合约查询都会
    // 真实发出并被后端记录（不连柜台、不崩）。
    bare_session.advance_login_chain_for_test(TdState::LoggedIn);
    bare_session.request_settlement_confirm_for_test();
    ASSERT_EQ(bare_session.state(), TdState::Confirming);
    ASSERT_EQ(bare_harness->backend().settlement_confirm_requests.size(), 1u);

    // 首次超时只是重发, 第二次才继续登录链 —— 两段都不允许因 notify_ 为空而出事。
    EXPECT_NO_THROW(bare_session.expire_settlement_confirm_timeout_for_test());
    EXPECT_EQ(bare_session.state(), TdState::Confirming);
    EXPECT_EQ(bare_harness->backend().settlement_confirm_requests.size(), 2u);
    const size_t instrument_baseline = bare_harness->backend().instrument_query_requests.size();
    EXPECT_NO_THROW(bare_session.expire_settlement_confirm_timeout_for_test());
    EXPECT_EQ(bare_session.state(), TdState::LoadingInstruments)
        << "state must still continue the login chain";
    EXPECT_TRUE(bare_session.state_machine().status().settlement_unconfirmed);
    ASSERT_EQ(bare_harness->backend().instrument_query_requests.size(), instrument_baseline + 1)
        << "the chain must continue into instruments loading";
    EXPECT_GT(bare_harness->backend().instrument_query_requests.back().request_id, 0)
        << "the chain must continue into instruments loading";
    EXPECT_TRUE(notifications_.empty()) << "no callback means no notification, not a crash";
}

TEST_F(TdPositionLifecycleTest, WatchdogFiresTwiceThroughRealTimerQueue) {
    // 前几条用例走 expire_*_for_test (注入收口)。这一条钉**真回调**：把看门狗时长缩到 0,
    // 让 TimerQueue::tick() 真正执行排定的 lambda。两次 tick = 两次超时: 第一次重发并
    // 重新武装, 第二次才继续登录链 —— 若把排定的 lambda 换成空壳, 第一次 tick 就露馅
    // (断言必须能失败, docs/unit-test-standard.md §1.1)。
    session_->set_settlement_confirm_timeout_for_test(std::chrono::seconds(0));
    session_->advance_login_chain_for_test(TdState::LoggedIn);
    session_->request_settlement_confirm_for_test();
    ASSERT_EQ(session_->state(), TdState::Confirming);
    auto& confirm_requests = backend().settlement_confirm_requests;
    ASSERT_EQ(confirm_requests.size(), 1u) << "premise: the first attempt must be sent";
    const size_t instrument_baseline = backend().instrument_query_requests.size();

    timer_queue_.tick();  // 第一次到点: 排定的回调重发 + 重新武装 0 秒看门狗
    EXPECT_EQ(confirm_requests.size(), 2u) << "the queued callback itself must resend";
    EXPECT_EQ(session_->state(), TdState::Confirming)
        << "one timeout must not leave the confirming stage";
    EXPECT_TRUE(notifications_.empty()) << "the queued callback itself must not notify";

    timer_queue_.tick();  // 第二次到点: 排定的回调继续登录链
    EXPECT_EQ(session_->state(), TdState::LoadingInstruments)
        << "the second queued timeout must move to the next stage";
    EXPECT_EQ(session_->state_machine().status().progress_current, 8);
    EXPECT_TRUE(session_->state_machine().status().settlement_unconfirmed);
    ASSERT_EQ(backend().instrument_query_requests.size(), instrument_baseline + 1)
        << "the chain must continue into instruments loading";
    EXPECT_GT(backend().instrument_query_requests.back().request_id, 0)
        << "the chain must continue into instruments loading";
    EXPECT_TRUE(notifications_.empty()) << "an unconfirmed session must not notify as failure";
}

TEST_F(TdPositionLifecycleTest, WatchdogNotFiredEarlyAndCancelledByDisconnect) {
    // 60s 未到不得触发 (证明排的是真延迟而不是 0, 也证明不会误伤正常慢响应)。
    session_->advance_login_chain_for_test(TdState::LoggedIn);
    session_->request_settlement_confirm_for_test();
    ASSERT_FALSE(timer_queue_.empty());

    timer_queue_.tick();
    EXPECT_EQ(session_->state(), TdState::Confirming);
    EXPECT_TRUE(notifications_.empty()) << "the watchdog must not fire early";

    // 断线会取消看门狗: 否则 60s 后回调会对着已出链的会话弹一条对不上状态的告警。
    session_->on_front_disconnected(0);
    EXPECT_TRUE(timer_queue_.empty()) << "disconnect must cancel the armed watchdog";
}

TEST_F(TdPositionLifecycleTest, InstrumentQuerySendRejectionStopsAtFailedStageAndNotifies) {
    // req_qry_instrument 的 ret != 0 分支 (#488 / #496): 停在 InstrumentsLoadFailed (8/10)
    // + 写 last_error + 通知。这是 instruments_rejected 的第一种来源 = 查询发送被拒。
    backend().instrument_query_return_code = -2;
    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    session_->request_instrument_query_for_test();

    EXPECT_EQ(session_->state(), TdState::InstrumentsLoadFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 8);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    // 发送被拒不是柜台裁决: 与 OnRspError / is_last 三条来源同归 instruments_rejected。
    EXPECT_EQ(last_error->code, "instruments_rejected");
    EXPECT_EQ(last_error->error_id, 0) << "a send rejection is not a counter verdict";
    ASSERT_EQ(notifications_.size(), 1u) << "a rejected instrument query must be visible";
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_.front().popup);
    EXPECT_NE(notifications_.front().message.find("发送合约查询请求失败（返回码 -2）"),
              std::string::npos)
        << notifications_.front().message;
    // ret = -3 (流控) 不算失败: 排 1.5s 重试, 不通知. 见下一例.
}

TEST_F(TdPositionLifecycleTest, InstrumentQueryFlowControlRetriesWithoutNotification) {
    // -3 是流控不是失败: 必须只排重试、不弹窗、状态留在 LoadingInstruments.
    // 否则一次正常的流控退避会变成用户可见的假失败.
    backend().instrument_query_return_code = -3;
    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    session_->request_instrument_query_for_test();

    EXPECT_EQ(session_->state(), TdState::LoadingInstruments)
        << "flow control must not roll back the login chain";
    EXPECT_TRUE(notifications_.empty()) << "flow control is not a user-visible failure";
    EXPECT_FALSE(timer_queue_.empty()) << "a retry must be scheduled";
    EXPECT_LE(timer_queue_.next_timeout(), std::chrono::milliseconds(1500));
}

TEST_F(TdPositionLifecycleTest, InstrumentQueryFlowControlStillArmsTheLoadWatchdog) {
    // #508: 流控重试路径必须同时保证 5 分钟看门狗在场。此前只有 ret==0 之后才武装，
    // 持续流控（或柜台长期拒绝发送）会让账户永久停在 8/10——既不失败也不就绪，
    // 用户看到的是「加载合约…」且没有任何出口。
    // 判据用**行为**而不是「队列非空」：队列里本来就有那条 1.5s 重试，只看非空会误绿。
    backend().instrument_query_return_code = -3;
    session_->set_instruments_load_timeout_for_test(std::chrono::seconds(0));
    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    session_->request_instrument_query_for_test();
    ASSERT_EQ(session_->state(), TdState::LoadingInstruments);
    ASSERT_TRUE(notifications_.empty()) << "arming the watchdog must not notify by itself";

    timer_queue_.tick();  // 0 秒看门狗到点执行（1.5s 重试尚未到期）

    EXPECT_EQ(session_->state(), TdState::InstrumentsLoadFailed)
        << "sustained flow control must end in the failed stage instead of hanging at 8/10";
    EXPECT_EQ(session_->state_machine().status().progress_current, 8);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "instruments_timeout");
    ASSERT_EQ(notifications_.size(), 1u) << "the watchdog timeout must reach the user";
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_.front().popup);
}

TEST_F(TdPositionLifecycleTest, TradingAccountQueryFlowControlStillArmsTheQueryWatchdog) {
    // #508: 资金查询的 -3 流控重试路径同样必须保证看门狗在场（此前只排 1.5s 重试、
    // 不武装看门狗 → 持续流控永久停在 8/10）。与合约查询同型，但这条路径由持仓成功
    // 之后在链上发起，经假 CTP 后端返回码驱动。
    // 判据用行为：0 秒看门狗到点后资金查询降级、收尾链走完转 Ready；若看门狗没武装，
    // 1.5s 重试尚未到期、tick 无事可做，会话会停在 LoadingInstruments。
    backend().trading_account_query_return_code = -3;
    // 资金查询降级后收尾链会发结算单查询；本用例只验资金看门狗，让结算查询发送失败
    // （非致命：WARN 后照常推进 Ready），与迁移前的降级出口一致。
    backend().settlement_info_query_return_code = -1;
    session_->set_trading_account_query_timeout_for_test(std::chrono::seconds(0));
    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    feed_position_snapshot({position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, /*is_last=*/true)});
    ASSERT_EQ(session_->state(), TdState::LoadingInstruments)
        << "flow control must not move the login chain";
    ASSERT_FALSE(timer_queue_.empty()) << "the flow-control retry must be scheduled";

    timer_queue_.tick();  // 0 秒看门狗到点（1.5s 重试尚未到期）

    EXPECT_TRUE(session_->is_ready())
        << "the account-query watchdog must end the degraded wait instead of hanging at 8/10";
}

TEST_F(TdPositionLifecycleTest, InstrumentQueryErrorResponseStopsAtFailedStageAndNotifies) {
    // on_rsp_error 的 Instrument 分支 (#488 / #496): 停在失败态 (8/10) + 写 last_error + 弹窗。
    // 这是 instruments_rejected 的第二种来源 = OnRspError 错误响应。
    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    const int instrument_request_id = request_instrument_query_and_take_id();
    ASSERT_EQ(session_->state(), TdState::LoadingInstruments);
    ASSERT_GT(instrument_request_id, 0) << "the backend must observe the real in-flight id";

    OnTdRspErrorField rsp_error{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 7;
    std::strcpy(info.ErrorMsg, "CTP:查询失败");
    rsp_error.rsp_info = info;
    // request_id 必须等于在途合约查询 id, 否则会被当作陈旧错误丢弃 (那是另一条分支)。
    // 从假 CTP 后端记录捕获实际 id, 不写死 (夹具的 request_id_ 起点变了就会静默走错分支)。
    rsp_error.request_id = instrument_request_id;
    session_->on_rsp_error(rsp_error);

    EXPECT_EQ(session_->state(), TdState::InstrumentsLoadFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 8);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    // 与发送被拒 / is_last 带错误三条来源同归 instruments_rejected (契约 td-status §2.5)。
    EXPECT_EQ(last_error->code, "instruments_rejected");
    EXPECT_EQ(last_error->error_id, 7);
    ASSERT_EQ(notifications_.size(), 1u) << "an instrument error response must be visible";
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_.front().popup);
    EXPECT_NE(notifications_.front().message.find("柜台返回错误，错误码 7："), std::string::npos)
        << notifications_.front().message;
}

TEST_F(TdPositionLifecycleTest, InstrumentsLoadTimeoutFiresThroughTimerQueueAndNotifies) {
    // 合约加载 5 分钟超时出口 (#488 的第 7 个调用点): 此前只排了定时器并回退日志, 通知被丢弃。
    // 缩时到 0 后用真 TimerQueue::tick() 执行排定的回调本身 —— 只验「排上了定时器」的
    // 用例在 lambda 被换成空壳时照样绿 (docs/unit-test-standard.md §1.1)。
    session_->set_instruments_load_timeout_for_test(std::chrono::seconds(0));
    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    session_->request_instrument_query_for_test();
    // 发送被接受 -> 查询在途, 等待 is_last; 超时定时器已武装。
    ASSERT_EQ(session_->state(), TdState::LoadingInstruments);
    ASSERT_FALSE(timer_queue_.empty());

    timer_queue_.tick();  // 到点: 排定的超时回调此刻执行

    EXPECT_EQ(session_->state(), TdState::InstrumentsLoadFailed)
        << "the queued timeout callback itself must move to the failed stage";
    EXPECT_EQ(session_->state_machine().status().progress_current, 8);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "instruments_timeout");
    ASSERT_EQ(notifications_.size(), 1u) << "the instruments load timeout must reach the user";
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_.front().popup);
    // 正文里的秒数随实际配置 (测试缩成 0 秒), 证明文案拿的是同一个时长源.
    EXPECT_NE(notifications_.front().message.find("查询 0 秒未收到最后一批响应"), std::string::npos)
        << notifications_.front().message;
    EXPECT_TRUE(timer_queue_.empty());
}

TEST_F(TdPositionLifecycleTest, SettlementConfirmForeignRequestIdIsAccepted) {
    // #790 判据翻转: 响应接受**不再看 request_id** —— 超时重发会换号、失败出口会清零,
    // 继续用请求号匹配会让迟到成功响应必然被丢 (66 小时现场故障形态)。判据是
    // 会话代际 + 同一会话交易日。本条在**仍处于 Confirming** 时喂一个陌生 request_id:
    // 旧实现 (状态 + request_id 双校验) 会丢弃, 新实现必须接受并推进登录链。
    session_->advance_login_chain_for_test(TdState::LoggedIn);
    session_->request_settlement_confirm_for_test();
    ASSERT_EQ(session_->state(), TdState::Confirming);

    // 999 不是本链的在途 id; 交易日与会话交易日一致 → 必须被接受。
    const size_t instrument_baseline = backend().instrument_query_requests.size();
    session_->on_rsp_settlement_confirm(
        settlement_confirm_response(999, /*error_id=*/0, kTradingDayText));

    EXPECT_EQ(session_->state(), TdState::LoadingInstruments)
        << "a foreign request id with matching generation/trading day must be accepted";
    EXPECT_FALSE(session_->state_machine().status().settlement_unconfirmed);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    EXPECT_TRUE(notifications_.empty()) << "success must not notify";
    ASSERT_EQ(backend().instrument_query_requests.size(), instrument_baseline + 1)
        << "the accepted response must continue into instruments loading";
    EXPECT_GT(backend().instrument_query_requests.back().request_id, 0)
        << "the accepted response must continue into instruments loading";
}

TEST_F(TdPositionLifecycleTest, NotifyThrowIsCaughtAndStateStillTransfers) {
    // AC7 后半: notify_ 抛异常必须被 catch (不逃逸到 TdApi 主循环), 且状态照常转移.
    // 用独立的会抛 notify 的 TestHarness（各自 backend / 虚拟时钟）—— 本 fixture 的
    // notifications_ 不可抛.
    // #790: 超时路径不再通知 (两次超时 = 继续登录), 因此用**发送被拒**出口触发通知,
    // 该出口仍经 notify_settlement_confirm_failed → 弹窗 → notify_ 抛异常。
    auto throwing_harness =
        make_bare_harness("acc_throw", [](dztrader::NotifyLevel, const std::string&, bool) {
            throw std::runtime_error("notify boom");
        });
    AccountSession& throwing = throwing_harness->session();
    throwing.set_trading_day(kDay);
    throwing_harness->backend().settlement_confirm_return_code = -1;
    throwing.advance_login_chain_for_test(TdState::LoggedIn);

    EXPECT_NO_THROW(throwing.request_settlement_confirm_for_test())
        << "a throwing notify callback must not escape into the main loop";
    EXPECT_EQ(throwing.state(), TdState::SettlementConfirmFailed)
        << "the state must still transfer even when the notification path throws";
    EXPECT_FALSE(throwing.state_machine().status().settlement_unconfirmed)
        << "a rejected send is a failure, not the unconfirmed degradation";
}

// ============================================================================
// 认证失败：停在 3/10 + last_error + 通知 (#489 并入 #494)
//
// 为什么必须在这个目标：AC 的核心是「两处调用点都不再丢弃状态机通知」。只测状态机
// (td_state_test) 证明不了 notify_ 被接住; 只测纯函数 (文案) 证明不了真的推了。
// 这里具备三件事：真 `AccountSession` + 已注入 notify 回调 + 真 `TimerQueue`，因此
// 「状态转移 → last_error 写入 → notify_ 被调用」与「排定的超时回调真的会跑」都能断言。
//
// 确定性来源: 认证发送经假 CTP 库（`FakeCtpBackend::authenticate_return_code` 配置返回码、
// `authenticate_requests` 记录请求）, 超时收口两路都验 (`expire_auth_timeout_for_test`
// 注入收口, 与缩时到 0 后真 `timer_queue_.tick()` 执行排定的 lambda)。不用 sleep。
// ============================================================================

TEST_F(TdPositionLifecycleTest, AuthRejectedStopsAtAuthFailedAndNotifies) {
    // 柜台拒绝认证 (ErrorID != 0): 此前丢弃状态机通知, 账户静默停在 2/10「已连接」。
    session_->advance_login_chain_for_test(TdState::Connected);
    ASSERT_EQ(session_->state(), TdState::Connected);
    session_->request_authenticate_for_test();
    ASSERT_EQ(session_->state(), TdState::Authenticating);
    // 10s 超时定时器必须已武装 (证明确实走了生产 req_authenticate 的排定)
    ASSERT_FALSE(timer_queue_.empty());

    OnRspAuthenticateField failed{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 3;
    // **ASCII 正文**: CTP 的 ErrorMsg 在 Windows 与 Linux 上都是 GBK（Linux 实测见 #512），
    // 本进程统一用 to_utf8_from_gbk 转 UTF-8 —— 写非 ASCII 字面量会让期望值依赖平台字节,
    // 不利于断言可读性 (编码转换本身由 libs/core 的 encoding_test 覆盖, 不是本用例的断言对象)。
    // 这里要钉的是「柜台拒绝 → 停 AuthFailed + 写 last_error + 推通知」这条链。
    std::strcpy(info.ErrorMsg, "CTP:auth rejected");
    failed.rsp_info = info;
    session_->on_rsp_authenticate(failed);

    // 停在失败阶段 (3/10), 不回退到 Connected (2)
    EXPECT_EQ(session_->state(), TdState::AuthFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 3);
    EXPECT_EQ(session_->state_machine().status().progress_desc, "认证失败");
    // last_error 写入 (契约 td-status §2.5): auth_rejected + CTP error_id + 柜台原文
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "auth_rejected");
    EXPECT_EQ(last_error->error_id, 3);
    // message = CTP ErrorMsg 原文（与 md 的 LoginRejected 同口径）；错误码走 error_id 字段
    // （前端作为「上次失败」的 tooltip），不在正文里重复。
    EXPECT_EQ(last_error->message, "CTP:auth rejected");
    // 通知不再被丢弃 (AC: 各推出一条 ERROR 级通知)
    ASSERT_EQ(notifications_.size(), 1u)
        << "an auth rejection must reach the user (the whole point of #489)";
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_.front().popup);
    // 文案逐字锁定在 td_account_session_pure_test; 这里钉会话确实推了这一条.
    EXPECT_NE(notifications_.front().message.find("认证失败（CTP:auth rejected）"),
              std::string::npos)
        << notifications_.front().message;
    // 响应到达必须取消 10s 定时器, 不留残留
    EXPECT_TRUE(timer_queue_.empty()) << "the response must cancel the auth timeout timer";
}

TEST_F(TdPositionLifecycleTest, AuthLockoutRejectionSaysAutoRetryStopped) {
    // #808 / #791: 锁号三码之一的 4060（认证失败次数过多，IP 进入认证禁止列表）命中时,
    // 进程级标记会拦下后续自动登录与自动恢复 —— 通知正文必须改说「已停止自动重试,
    // 需人工检查配置」, 不能承诺「下一个登录时刻自动登出重登」。
    session_->advance_login_chain_for_test(TdState::Connected);
    session_->request_authenticate_for_test();
    ASSERT_EQ(session_->state(), TdState::Authenticating);

    OnRspAuthenticateField failed{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 4060;
    std::strcpy(info.ErrorMsg, "CTP:auth ip forbidden");
    failed.rsp_info = info;
    session_->on_rsp_authenticate(failed);

    EXPECT_EQ(session_->state(), TdState::AuthFailed);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->error_id, 4060) << "the lockout code must reach last_error";
    ASSERT_EQ(notifications_.size(), 1u) << "a lockout rejection must reach the user";
    // 会怎样那段是本仓字面量（不经过 CTP 编码转换链），断言平台无关子串（docs/unit-test-standard
    // §3.8）。
    EXPECT_NE(notifications_.front().message.find("已停止自动重试，需人工检查配置"),
              std::string::npos)
        << notifications_.front().message;
    EXPECT_EQ(notifications_.front().message.find("下一个登录时刻"), std::string::npos)
        << "a lockout must not promise the scheduled auto-recovery: "
        << notifications_.front().message;
}

TEST_F(TdPositionLifecycleTest, AuthTimeoutStopsAtAuthFailedAndNotifies) {
    // 10 s 内没收到认证响应: 与柜台拒绝同等对待 (ADR 0059 决策 5) —— 同一失败态、
    // 同一 last_error 写入、同一条通知出口, 只靠 code 区分。
    session_->advance_login_chain_for_test(TdState::Connected);
    session_->request_authenticate_for_test();
    ASSERT_EQ(session_->state(), TdState::Authenticating);
    ASSERT_FALSE(timer_queue_.empty()) << "the 10s auth timeout must be armed";

    session_->expire_auth_timeout_for_test();

    EXPECT_EQ(session_->state(), TdState::AuthFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 3);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "auth_timeout");
    EXPECT_EQ(last_error->error_id, 0) << "a timeout has no CTP error id";
    EXPECT_EQ(last_error->message, "10 秒内未收到柜台的认证响应");
    ASSERT_EQ(notifications_.size(), 1u) << "an auth timeout must reach the user";
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_.front().popup);
    EXPECT_NE(notifications_.front().message.find("认证超时（10 秒内未收到柜台的认证响应）"),
              std::string::npos)
        << notifications_.front().message;
}

TEST_F(TdPositionLifecycleTest, AuthTimeoutThroughRealTimerQueueFiresTheQueuedCallback) {
    // 上一条走 expire_*_for_test (注入收口)。这一条钉**真回调**: 排进 TimerQueue 的
    // lambda 本身是否是空壳, 只有真 tick 才验证得了 (docs/unit-test-standard.md §1.1)。
    // 做法与 WatchdogFiresTwiceThroughRealTimerQueue 一致: 把超时缩到 0 再 tick。
    session_->set_auth_timeout_for_test(std::chrono::seconds(0));
    session_->advance_login_chain_for_test(TdState::Connected);
    session_->request_authenticate_for_test();
    ASSERT_EQ(session_->state(), TdState::Authenticating);

    timer_queue_.tick();  // 到点: 排定的回调此刻执行

    EXPECT_EQ(session_->state(), TdState::AuthFailed)
        << "the queued callback itself must move the state to the failure stage";
    ASSERT_EQ(notifications_.size(), 1u) << "the queued callback itself must notify";
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_.front().popup);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "auth_timeout");
}

TEST_F(TdPositionLifecycleTest, LateAuthenticateSuccessAfterTimeoutIsIgnored) {
    // 10 s 超时已把状态转到 AuthFailed 之后, 真的认证成功响应才到。
    // 若不守状态, 会走成功分支: on_authenticate_success 被状态机拒绝 (状态仍 AuthFailed),
    // 但 req_login 照发 —— 一个没有归属的登录请求, 柜台回成功也会被 on_login_success 丢弃,
    // 账户卡在 AuthFailed 且无痕。与 #488 的迟到结算确认响应同一处置 (丢弃 + WARN)。
    // 走真定时器路径（缩时到 0 + tick）：这样超时回调被 TimerQueue 真正执行、定时器出队，
    // 后面「没有新排的登录定时器」才有意义。expire_*_for_test 是直接注入，定时器仍挂在队列里。
    session_->set_auth_timeout_for_test(std::chrono::seconds(0));
    session_->advance_login_chain_for_test(TdState::Connected);
    session_->request_authenticate_for_test();
    ASSERT_EQ(session_->state(), TdState::Authenticating);
    timer_queue_.tick();
    ASSERT_EQ(session_->state(), TdState::AuthFailed);
    ASSERT_EQ(notifications_.size(), 1u);
    ASSERT_TRUE(timer_queue_.empty()) << "premise: the auth timeout timer fired and dequeued";
    const auto failed_at = session_->state_machine().status().last_error;

    // 迟到的成功响应
    OnRspAuthenticateField late{};
    CThostFtdcRspInfoField ok_info{};
    ok_info.ErrorID = 0;
    late.rsp_info = ok_info;
    session_->on_rsp_authenticate(late);

    // 状态不变、不追加通知、不发起登录 (登录请求会排 10s 登录定时器 —— 定时器必须仍为空)
    EXPECT_EQ(session_->state(), TdState::AuthFailed)
        << "a late success must not resurrect the login chain";
    EXPECT_EQ(notifications_.size(), 1u) << "a late response must not raise another notification";
    ASSERT_TRUE(session_->state_machine().status().last_error.has_value());
    EXPECT_EQ(session_->state_machine().status().last_error->code, failed_at->code)
        << "the recorded failure must be left untouched";
    EXPECT_TRUE(timer_queue_.empty()) << "no login request may be sent for a stale response";
}

TEST_F(TdPositionLifecycleTest, AuthTimeoutNotFiredEarly) {
    // 上一条把超时缩到 0 才触发。这一条反过来钉**排的是真延迟**: 未到点 tick 不得触发,
    // 否则一次正常的慢响应会被误判成认证超时。
    session_->advance_login_chain_for_test(TdState::Connected);
    session_->request_authenticate_for_test();
    ASSERT_EQ(session_->state(), TdState::Authenticating);

    timer_queue_.tick();
    EXPECT_EQ(session_->state(), TdState::Authenticating) << "must not fire early";
    EXPECT_TRUE(notifications_.empty());
}

TEST_F(TdPositionLifecycleTest, AuthFailureOutsideAuthenticatingIsSilent) {
    // 状态机拒绝转移 (此刻不在 Authenticating) 时不推送、不写 last_error: 弹窗会对不上
    // 界面状态 (与 #407 / #488 同一取舍, 也防止将来把 push 提到 guard 之前)。
    ASSERT_EQ(session_->state(), TdState::Idle);
    OnRspAuthenticateField failed{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 3;
    std::strcpy(info.ErrorMsg, "CTP:auth rejected");
    failed.rsp_info = info;
    session_->on_rsp_authenticate(failed);

    EXPECT_EQ(session_->state(), TdState::Idle) << "state machine must not move on a rejected step";
    EXPECT_TRUE(notifications_.empty()) << "no notification when there is nothing to report";
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
}

TEST_F(TdPositionLifecycleTest, AuthFailureWithoutNotifyCallbackDoesNotCrash) {
    // notify_ 为空 (无 UI / 部分测试) 时: 状态照常转失败态、不崩、不新增日志噪音。
    auto bare_harness = make_bare_harness("acc_bare_auth", /*notify=*/nullptr);
    AccountSession& bare_session = bare_harness->session();
    bare_session.set_trading_day(kDay);
    bare_session.advance_login_chain_for_test(TdState::Connected);
    bare_session.request_authenticate_for_test();
    ASSERT_EQ(bare_session.state(), TdState::Authenticating);
    ASSERT_EQ(bare_harness->backend().authenticate_requests.size(), 1u)
        << "premise: the authenticate request must be sent through the fake API";

    EXPECT_NO_THROW(bare_session.expire_auth_timeout_for_test());
    EXPECT_EQ(bare_session.state(), TdState::AuthFailed) << "state must still move";
    EXPECT_TRUE(notifications_.empty()) << "no callback means no notification, not a crash";
}

TEST_F(TdPositionLifecycleTest, AuthRejectionWithoutRspInfoRecordsErrorIdMinusOne) {
    // rsp_info 缺失按失败处置 (与 on_rsp_user_login / settlement 一致), error_id 记 -1
    // 而不是伪造 0 —— 0 在契约里表示「无 CTP 错误码」(超时), 两者必须可区分。
    session_->advance_login_chain_for_test(TdState::Connected);
    session_->request_authenticate_for_test();

    OnRspAuthenticateField missing{};
    missing.rsp_info = std::nullopt;
    session_->on_rsp_authenticate(missing);

    EXPECT_EQ(session_->state(), TdState::AuthFailed);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "auth_rejected");
    EXPECT_EQ(last_error->error_id, -1);
    EXPECT_EQ(last_error->message, "柜台未返回错误信息");
    ASSERT_EQ(notifications_.size(), 1u);
}

// ============================================================================
// 登录失败：停在 5/10 + last_error + 通知 (#495)
//
// 与上一组的区别只在**停在哪一段**: 认证失败停 3/10, 登录失败停 5/10 —— 同一套
// 失败态机制 (ADR 0059 决策 1)、同一条通知出口、同一个 last_error 结构。
//
// 确定性来源: 登录发送经假 CTP 库（`FakeCtpBackend::login_return_code` 配置返回码、
// `user_login_requests` 记录请求）, 超时收口两路都验 (`expire_login_timeout_for_test`
// 注入收口, 与缩时到 0 后真 `timer_queue_.tick()`)。交易日/基准装载两条失败用真会话 +
// 真 SQLite 临时库驱动 (夹具已具备)。不用 sleep。
// ============================================================================

TEST_F(TdPositionLifecycleTest, LoginRejectedStopsAtLoginFailedAndNotifies) {
    // 柜台拒绝登录 (密码错误): 此前回退到 Authenticated (4/10「已授权」), 看起来像认证
    // 成功在等下一步。现在停 5/10「登录失败」。
    session_->advance_login_chain_for_test(TdState::Authenticated);
    session_->request_login_for_test();
    ASSERT_EQ(session_->state(), TdState::LoggingIn);
    ASSERT_FALSE(timer_queue_.empty()) << "the 10s login timeout must be armed";

    OnTdRspUserLoginField failed{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 3;
    // **ASCII 正文**: CTP 的 ErrorMsg 是 GBK 字段, 本进程按平台解码 —— 写非 ASCII 字面量
    // 会让 Windows 上解码结果与字面量不符 (编码转换由 libs/core 的 encoding_test 覆盖)。
    // 这里钉的是「柜台拒绝 → 停 LoginFailed + 写 last_error + 推通知」这条链。
    std::strcpy(info.ErrorMsg, "CTP:wrong password");
    failed.rsp_info = info;
    session_->on_rsp_user_login(failed);

    EXPECT_EQ(session_->state(), TdState::LoginFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 5);
    EXPECT_EQ(session_->state_machine().status().progress_desc, "登录失败");
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "login_rejected");
    EXPECT_EQ(last_error->error_id, 3);
    EXPECT_EQ(last_error->message, "CTP:wrong password");
    ASSERT_EQ(notifications_.size(), 1u) << "a login rejection must reach the user";
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_.front().popup);
    EXPECT_NE(notifications_.front().message.find("（CTP:wrong password）"), std::string::npos)
        << notifications_.front().message;
    // 非锁号失败走通用口径: 本次登录不再重试, 下一个登录时刻排程自动恢复 (#791 / #808)。
    EXPECT_NE(notifications_.front().message.find("本次登录不再重试，下一个登录时刻将自动登出重登"),
              std::string::npos)
        << notifications_.front().message;
    // 响应到达必须取消 10s 定时器, 不留残留
    EXPECT_TRUE(timer_queue_.empty()) << "the response must cancel the login timeout timer";
}

TEST_F(TdPositionLifecycleTest, LoginLockoutRejectionSaysAutoRetryStopped) {
    // #808 / #791: 75（连续登录失败次数超限，登录被禁止）/ 143（IP 被禁止登入）命中时,
    // 自动登录与自动恢复都被进程级标记拦下 —— 文案必须与通用失败态区分。
    session_->advance_login_chain_for_test(TdState::Authenticated);
    session_->request_login_for_test();
    ASSERT_EQ(session_->state(), TdState::LoggingIn);

    OnTdRspUserLoginField failed{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 75;
    std::strcpy(info.ErrorMsg, "CTP:login forbidden");
    failed.rsp_info = info;
    session_->on_rsp_user_login(failed);

    EXPECT_EQ(session_->state(), TdState::LoginFailed);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->error_id, 75) << "the lockout code must reach last_error";
    ASSERT_EQ(notifications_.size(), 1u) << "a lockout rejection must reach the user";
    EXPECT_NE(notifications_.front().message.find("已停止自动重试，需人工检查配置"),
              std::string::npos)
        << notifications_.front().message;
    EXPECT_EQ(notifications_.front().message.find("本次登录不再重试"), std::string::npos)
        << "a lockout must not promise the scheduled auto-recovery: "
        << notifications_.front().message;
}

TEST_F(TdPositionLifecycleTest, LoginRejectionWithoutRspInfoRecordsErrorIdMinusOne) {
    // rsp_info 缺失按失败处置 (与认证 / settlement 一致), error_id 记 -1 而不是伪造 0 ——
    // 0 在契约里表示「无 CTP 错误码」(超时), 两者必须可区分。
    session_->advance_login_chain_for_test(TdState::Authenticated);
    session_->request_login_for_test();

    OnTdRspUserLoginField missing{};
    missing.rsp_info = std::nullopt;
    session_->on_rsp_user_login(missing);

    EXPECT_EQ(session_->state(), TdState::LoginFailed);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "login_rejected");
    EXPECT_EQ(last_error->error_id, -1);
    EXPECT_EQ(last_error->message, "柜台未返回错误信息");
    ASSERT_EQ(notifications_.size(), 1u);
}

TEST_F(TdPositionLifecycleTest, LoginSendRejectedStopsAtLoginFailedAndNotifies) {
    // #495 审查补齐: 发送被拒是登录段的第五种失败 —— 此前只记日志后 return, 状态停在
    // Authenticated(4)、定时器未武装, 账户静默卡在链上, 前端清 pending 的唯一主信号
    // (last_error 新身份) 永不产生, 只能等 45s 兜底。
    backend().login_return_code = -3;
    session_->advance_login_chain_for_test(TdState::Authenticated);
    ASSERT_EQ(session_->state(), TdState::Authenticated);

    session_->request_login_for_test();

    EXPECT_EQ(session_->state(), TdState::LoginFailed)
        << "a rejected send must not leave the session on the normal mid-state";
    EXPECT_EQ(session_->state_machine().status().progress_current, 5);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value()) << "the reason must reach the frontend via last_error";
    EXPECT_EQ(last_error->code, "login_send_failed");
    EXPECT_EQ(last_error->error_id, 0) << "a send ret code is not a CTP error id";
    EXPECT_NE(last_error->message.find("返回码 -3"), std::string::npos) << last_error->message;
    ASSERT_EQ(notifications_.size(), 1u) << "a rejected send must reach the user";
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(timer_queue_.empty())
        << "no login watchdog may be armed for a send that never went out";
}

TEST_F(TdPositionLifecycleTest, LoginTimeoutStopsAtLoginFailedAndNotifies) {
    // 10 s 内没收到登录响应: 与柜台拒绝同等对待 (ADR 0059 决策 5)。
    session_->advance_login_chain_for_test(TdState::Authenticated);
    session_->request_login_for_test();
    ASSERT_EQ(session_->state(), TdState::LoggingIn);
    ASSERT_FALSE(timer_queue_.empty()) << "the 10s login timeout must be armed";

    session_->expire_login_timeout_for_test();

    EXPECT_EQ(session_->state(), TdState::LoginFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 5);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "login_timeout");
    EXPECT_EQ(last_error->error_id, 0) << "a timeout has no CTP error id";
    EXPECT_EQ(last_error->message, "10 秒内未收到柜台的登录响应");
    ASSERT_EQ(notifications_.size(), 1u) << "a login timeout must reach the user";
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Error);
    EXPECT_NE(notifications_.front().message.find("交易登录超时（10 秒内未收到柜台的登录响应）"),
              std::string::npos)
        << notifications_.front().message;
}

TEST_F(TdPositionLifecycleTest, LoginTimeoutThroughRealTimerQueueFiresTheQueuedCallback) {
    // 上一条走 expire_login_timeout_for_test (注入收口)。这一条钉**真回调**: 排进 TimerQueue
    // 的 lambda 本身是否是空壳, 只有真 tick 才验证得了 (docs/unit-test-standard.md §1.1)。
    session_->set_login_timeout_for_test(std::chrono::seconds(0));
    session_->advance_login_chain_for_test(TdState::Authenticated);
    session_->request_login_for_test();
    ASSERT_EQ(session_->state(), TdState::LoggingIn);

    timer_queue_.tick();  // 到点: 排定的回调此刻执行

    EXPECT_EQ(session_->state(), TdState::LoginFailed)
        << "the queued callback itself must move the state to the failure stage";
    ASSERT_EQ(notifications_.size(), 1u) << "the queued callback itself must notify";
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Error);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "login_timeout");
}

TEST_F(TdPositionLifecycleTest, LoginTimeoutNotFiredEarly) {
    // 上一条把超时缩到 0 才触发。这一条反过来钉**排的是真延迟**: 未到点 tick 不得触发,
    // 否则一次正常的慢响应会被误判成登录超时。
    session_->advance_login_chain_for_test(TdState::Authenticated);
    session_->request_login_for_test();
    ASSERT_EQ(session_->state(), TdState::LoggingIn);

    timer_queue_.tick();
    EXPECT_EQ(session_->state(), TdState::LoggingIn) << "must not fire early";
    EXPECT_TRUE(notifications_.empty());
}

TEST_F(TdPositionLifecycleTest, InvalidTradingDayStopsAtLoginFailedWithParseError) {
    // 交易日无效 = 响应解析失败 (对齐 md 的 LoginParseError), 不是柜台拒绝 —— code 必须
    // 能区分这两种原因 (契约 td-status §2.5)。
    session_->advance_login_chain_for_test(TdState::Authenticated);
    session_->request_login_for_test();

    OnTdRspUserLoginField f{};
    CThostFtdcRspUserLoginField ok{};
    std::strcpy(ok.TradingDay, "00000000");
    f.rsp_user_login = ok;
    CThostFtdcRspInfoField ok_info{};
    ok_info.ErrorID = 0;
    f.rsp_info = ok_info;
    f.days_since_epoch = std::numeric_limits<int32_t>::min();  // parse_ctp_date 失败哨兵
    session_->on_rsp_user_login(f);

    EXPECT_EQ(session_->state(), TdState::LoginFailed);
    EXPECT_EQ(session_->state_machine().status().progress_current, 5);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "login_parse_error");
    EXPECT_EQ(last_error->error_id, 0);
    EXPECT_NE(last_error->message.find("交易日无效"), std::string::npos) << last_error->message;
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_NE(notifications_.front().message.find("交易日无效"), std::string::npos);
}

TEST_F(TdPositionLifecycleTest, DayLoadFailureStopsAtLoginFailedWithDayLoadCode) {
    // 当日订单/成交基准装载失败: 与「交易日无效」不同的原因 (不同 code), 但同一失败态。
    // 注入一个恒返回 nullptr 的只读连接提供器制造装载失败 (生产由 DB 不可用触发)。
    session_->set_read_db_provider([]() -> SQLite::Database* { return nullptr; });
    session_->advance_login_chain_for_test(TdState::Authenticated);
    session_->request_login_for_test();

    OnTdRspUserLoginField f{};
    CThostFtdcRspUserLoginField ok{};
    std::strcpy(ok.TradingDay, kTradingDayText);
    f.rsp_user_login = ok;
    CThostFtdcRspInfoField ok_info{};
    ok_info.ErrorID = 0;
    f.rsp_info = ok_info;
    f.days_since_epoch = kDay;
    session_->on_rsp_user_login(f);

    EXPECT_EQ(session_->state(), TdState::LoginFailed);
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "day_load_failed");
    EXPECT_EQ(last_error->message, "当日订单/成交基准装载失败");
    ASSERT_EQ(notifications_.size(), 1u);
}

TEST_F(TdPositionLifecycleTest, LoginFailedDoesNotRollBackToAuthenticated) {
    // 核心回归 (ADR 0059 决策 1): 失败后**不回到** Authenticated (4/10「已授权」)——
    // 那正是本票要消灭的说谎: 界面显示「已授权」, 用户以为认证成功在等下一步。
    session_->advance_login_chain_for_test(TdState::Authenticated);
    session_->request_login_for_test();
    session_->expire_login_timeout_for_test();

    EXPECT_EQ(session_->state(), TdState::LoginFailed);
    EXPECT_NE(session_->state(), TdState::Authenticated);
    EXPECT_EQ(session_->state_machine().status().progress_current, 5)
        << "progress must stay at the failed stage, not fall back to 4";
    EXPECT_EQ(account_state_of(session_->state()), dztrader::AccountState::LoggingIn)
        << "a failure stage belongs to 'logging in' for the strategy-facing triple state";
}

// ============================================================================
// 连接超时：回 Idle、不进失败态、只写 last_error + 通知 (#495 / ADR 0059 决策 7)
//
// 这是本票唯一的例外路径，也是唯一的「写了 last_error 却没有失败态」的组合。
// 决策后果必须在会话级钉住：状态字段与「从未发起过登录」完全相同（Idle）——
// 唯一能看出区别的是 last_error。丢掉它，用户就只能看到「未启动」而无原因。
// 对照：链内失败停在失败态（上面 LoginFailed 各组），这里必须**没有**失败态。
// ============================================================================

TEST_F(TdPositionLifecycleTest, LateLoginSuccessAfterTimeoutIsIgnored) {
    // 10 s 登录超时已把状态转到 LoginFailed 之后，真的登录响应才到。
    // 若不守状态，会走成功分支：on_login_success 被状态机拒绝（不在 LoggingIn），
    // 但 set_trading_day / load_trading_day_baseline 照跑，然后 req_settlement_confirm ——
    // 一个没有归属的结算确认请求。这与 #488 / #494 的迟到响应形态完全相同。
    session_->set_login_timeout_for_test(std::chrono::seconds(0));
    session_->advance_login_chain_for_test(TdState::Authenticated);
    session_->request_login_for_test();
    ASSERT_EQ(session_->state(), TdState::LoggingIn);
    timer_queue_.tick();
    ASSERT_EQ(session_->state(), TdState::LoginFailed);
    ASSERT_TRUE(timer_queue_.empty()) << "premise: the login timeout timer fired and dequeued";
    const auto failed_at = session_->state_machine().status().last_error;

    // 注入可用的只读连接提供器：让迟到响应在**没有守卫**时能真的走完全链
    // （set_trading_day → 基准装载 → req_settlement_confirm 武装 60s 看门狗）。
    // 不注入的话装载必失败、链在到达结算确认前就断了 —— 那样本用例即使没有守卫也会绿，
    // 属 docs/unit-test-standard.md §1.1 的失效测试形态。
    // 局部只读连接（不在 SetUp 里给全部用例开句柄 —— 成本与写连接并存都不必要）。
    SQLite::Database db(db_path_, SQLite::OPEN_READONLY);
    db.exec("PRAGMA busy_timeout=5000");
    session_->set_read_db_provider([&db]() -> SQLite::Database* { return &db; });

    // 迟到的成功响应（带一个**不同的**交易日：若走成功分支，set_trading_day 会把它写进
    // 会话交易日，后续重放去重与均价累计就锚在错误的日子上）。
    OnTdRspUserLoginField late{};
    CThostFtdcRspUserLoginField ok{};
    std::strcpy(ok.TradingDay, "20261012");
    std::strcpy(ok.LoginTime, "09:00:00");
    late.rsp_user_login = ok;
    CThostFtdcRspInfoField ok_info{};
    ok_info.ErrorID = 0;
    late.rsp_info = ok_info;
    late.days_since_epoch = day(2026, 10, 12);
    ASSERT_NE(late.days_since_epoch, kDay) << "premise: the late response carries another day";

    const auto current_day_before = session_->state_machine().status().date;
    session_->on_rsp_user_login(late);

    // 状态不变、不追加通知、不发起后续链（req_settlement_confirm 会排 60s 看门狗 —— 必须仍为空）
    EXPECT_EQ(session_->state(), TdState::LoginFailed)
        << "a late success must not resurrect the login chain";
    EXPECT_EQ(notifications_.size(), 1u) << "a late response must not raise another notification";
    ASSERT_TRUE(session_->state_machine().status().last_error.has_value());
    EXPECT_EQ(session_->state_machine().status().last_error->code, failed_at->code)
        << "the recorded failure must be left untouched";
    EXPECT_EQ(session_->state_machine().status().date, current_day_before)
        << "a stale response must not overwrite the session trading day";
    // **可失败的断言**：无守卫时 set_trading_day(外来日) + 基准装载会真的执行，
    // 会话交易日被改成 2026-10-12；有守卫时入口即丢弃、仍停在 kDay。
    // 只断言「状态机没变」是无效的 —— on_login_success 本来就会被状态机拒绝，
    // 那种断言无论有没有守卫都绿（docs/unit-test-standard.md §1.1）。
    EXPECT_EQ(session_->trading_day_for_test(), kDay)
        << "a stale response must not re-anchor the session trading day";
    EXPECT_EQ(session_->state_machine().status().login_time, "")
        << "a stale response must not record a login time on a failed session";
}

TEST_F(TdPositionLifecycleTest, ConnectTimeoutStaysIdleAndWritesConnectTimeoutCode) {
    session_->advance_login_chain_for_test(TdState::Connecting);
    ASSERT_EQ(session_->state(), TdState::Connecting);

    session_->expire_connect_timeout_for_test();

    // 例外本身: 不进失败态, 回 Idle (Offline 三态, 唯一允许直接发起登录的端点)
    EXPECT_EQ(session_->state(), TdState::Idle);
    EXPECT_EQ(session_->state_machine().status().progress_current, 0);
    EXPECT_EQ(account_state_of(session_->state()), dztrader::AccountState::Offline)
        << "a failure stage here would report 'logging in' for a front that never connected";
    // 三态推送必须真的发出: 连接超时是唯一不经 TdApi dispatch 的直调点, 少了这一次
    // 策略侧/master 的 ACCOUNT_STATUS 就停在 LoggingIn (契约 account-status)。
    ASSERT_EQ(pushed_account_states_.size(), 1u)
        << "the connect timeout must push the triple state itself";
    EXPECT_EQ(pushed_account_states_.front(), dztrader::AccountState::Offline);
    // 原因只能从 last_error 读
    const auto& last_error = session_->state_machine().status().last_error;
    ASSERT_TRUE(last_error.has_value());
    EXPECT_EQ(last_error->code, "connect_timeout");
    EXPECT_EQ(last_error->error_id, 0);
    EXPECT_EQ(last_error->message, "30 秒内未连接上前置");
    // 通知照推, 且正文说「可直接重新登录」而不是链内失败那句「本次登录不再重试,
    // 下一个登录时刻自动恢复」—— 连接超时回未登录, 用户可以直接重发, 不必等排程。
    ASSERT_EQ(notifications_.size(), 1u) << "a connect timeout must reach the user";
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Error);
    EXPECT_TRUE(notifications_.front().popup);
    EXPECT_NE(notifications_.front().message.find("交易连接超时（30 秒内未连接上前置）"),
              std::string::npos)
        << notifications_.front().message;
    EXPECT_EQ(notifications_.front().message.find("本次登录不再重试"), std::string::npos)
        << "the account is back at the offline endpoint: re-login directly, no schedule wait";
}

TEST_F(TdPositionLifecycleTest, ConnectTimeoutIgnoredOutsideConnecting) {
    // 30 s 定时器可能与别的路径竞争: 前置已连上后再到点的超时不得把链拽回 Idle,
    // 也不得写 last_error / 弹窗 (与认证/登录超时的迟到收口同一取舍)。
    session_->advance_login_chain_for_test(TdState::Connected);
    ASSERT_EQ(session_->state(), TdState::Connected);

    session_->expire_connect_timeout_for_test();

    EXPECT_EQ(session_->state(), TdState::Connected)
        << "a late timeout must not roll the chain back";
    EXPECT_TRUE(notifications_.empty());
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
}

TEST_F(TdPositionLifecycleTest, LastErrorSurvivesDisconnectForReview) {
    // 清空时机 (契约 td-status §2.5): 只有「下一次登录尝试被受理」与「转 Ready」会清。
    // 断线不是这两者 —— 必须保留最近一次失败供用户回看.
    // (状态机侧的两个清空点由 td_state_test 的 LastErrorClearedOn* 直接钉住;
    //  本用例补的是会话路径上「失败 → 断线」这一步不清。)
    session_->advance_login_chain_for_test(TdState::Connected);
    session_->request_authenticate_for_test();
    session_->expire_auth_timeout_for_test();
    ASSERT_TRUE(session_->state_machine().status().last_error.has_value());

    session_->on_front_disconnected(0);
    EXPECT_TRUE(session_->state_machine().status().last_error.has_value())
        << "disconnect must keep the last failure for review";
}

// ============================================================================
// ADR 0080 决策 5/6：登录成功与合约查询条数进消息中心（INFO, 不打扰）
//
// 这两条是「业务事件进消息中心」的首个非错误类实例，也是本票唯一「接上被丢弃的状态机
// 返回值」的改动 —— 判据必须落在真会话的完整登录链上，而不是纯函数替身：
// - 「登录成功」只发一条，且收尾转 Ready 时**不再**单独发「交易就绪」（合并口径）；
// - 文案用展示名（account_name trim 后优先，空回落 account_id）；
// - 「查询到 N 个合约」的 N 取自内存合约表；文案不承诺「已写入」（sync_instruments
//   默认 false 时只查不落库）。
// - #792：合约查询收口通知只在「写入合约字典」（`sync_instruments`）开启时推送 ——
//   下面第一条用例显式开启；默认关闭账户不产生该通知由紧随其后的反向用例钉住。
// ============================================================================

TEST_F(TdPositionLifecycleTest, LoginSuccessAndInstrumentQueryNotifyOnceAsInfo) {
    // #792：合约查询收口通知只在「写入合约字典」开启时推送，本用例要验证它 → 显式开启。
    session_->set_sync_instruments(true);

    // 展示名带首尾空白：正文必须用 trim 后的名字（ADR 0056 决策 3/4）。
    session_->set_account_display_name("  主力账户\t");

    // 登录日装载要读交易库（ADR 0045 决策 5）：不注入会在登录成功前判 day_load_failed。
    SQLite::Database db(db_path_, SQLite::OPEN_READONLY);
    db.exec("PRAGMA busy_timeout=5000");
    session_->set_read_db_provider([&db]() -> SQLite::Database* { return &db; });

    // 假 CTP 后端返回码：整条登录链（结算确认 / 合约 / 持仓 / 资金 / 结算单查询）都发送成功。
    backend().settlement_confirm_return_code = 0;
    backend().instrument_query_return_code = 0;
    backend().position_query_return_code = 0;
    backend().trading_account_query_return_code = 0;
    backend().settlement_info_query_return_code = 0;

    session_->advance_login_chain_for_test(TdState::Authenticated);
    session_->request_login_for_test();
    ASSERT_EQ(session_->state(), TdState::LoggingIn);

    OnTdRspUserLoginField login{};
    CThostFtdcRspUserLoginField login_ok{};
    std::strcpy(login_ok.TradingDay, kTradingDayText);
    std::strcpy(login_ok.LoginTime, "09:00:00");
    login.rsp_user_login = login_ok;
    CThostFtdcRspInfoField ok_info{};
    ok_info.ErrorID = 0;
    login.rsp_info = ok_info;
    login.days_since_epoch = kDay;
    session_->on_rsp_user_login(login);

    // 登录成功 = 第一条消息，且此刻只有这一条。
    ASSERT_EQ(session_->state(), TdState::Confirming);
    ASSERT_EQ(notifications_.size(), 1u) << "login success must be exactly one message";
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Info);
    EXPECT_EQ(notifications_.front().message, "账户 主力账户 登录成功")
        << "display name must be account_name (trimmed) when set";
    EXPECT_FALSE(notifications_.front().popup)
        << "login success is a business event: message center only (ADR 0080 decision 5)";
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u)
        << "premise: the settlement confirm must be sent";
    const int settlement_request_id = backend().settlement_confirm_requests.back().request_id;
    ASSERT_GT(settlement_request_id, 0) << "premise: the settlement confirm must be sent";

    OnRspSettlementInfoConfirmField settlement{};
    settlement.rsp_info = ok_info;
    settlement.request_id = settlement_request_id;
    session_->on_rsp_settlement_confirm(settlement);
    ASSERT_EQ(session_->state(), TdState::LoadingInstruments);
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u)
        << "premise: the instrument query must be sent";
    const int instrument_request_id = backend().instrument_query_requests.back().request_id;
    ASSERT_GT(instrument_request_id, 0) << "premise: the instrument query must be sent";

    // is_last 收口行**必须携带合约数据**（`is_last && !instrument` 是失败形态之一）。
    // 前推假时钟越过查询闸门最小间隔，让 is_last 后发起的持仓查询立即发出（不排定时器）。
    advance_clock(1100);
    OnRspQryInstrumentField instrument_last =
        instrument_row("IF2506", "CFFEX", THOST_FTDC_PC_Futures, instrument_request_id);
    instrument_last.is_last = true;
    instrument_last.rsp_info = ok_info;
    session_->on_rsp_qry_instrument(instrument_last);
    ASSERT_EQ(backend().position_query_requests.size(), 1u)
        << "premise: the position query must be sent after is_last";
    const int position_request_id = backend().position_query_requests.back().request_id;
    ASSERT_GT(position_request_id, 0) << "premise: the position query must be sent after is_last";

    // 合约查询收口 INFO：N = 内存合约表条数（本用例 1 条）；不承诺「已写入」。
    ASSERT_EQ(notifications_.size(), 2u);
    EXPECT_EQ(notifications_[1].level, dztrader::NotifyLevel::Info);
    EXPECT_EQ(notifications_[1].message, "账户 主力账户 查询到 1 个合约");
    EXPECT_EQ(notifications_[1].message.find("已写入"), std::string::npos)
        << notifications_[1].message;
    EXPECT_FALSE(notifications_[1].popup);

    // 持仓 → 资金查询收尾：整条链在假 CTP 库上真实走到 Ready。
    advance_clock(1100);
    OnRspQryInvestorPositionField position =
        position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, /*is_last=*/true);
    position.request_id = position_request_id;
    session_->on_rsp_qry_investor_position(position);
    ASSERT_EQ(backend().position_detail_query_requests.size(), 1u)
        << "premise: the position detail query must be sent after the aggregate snapshot";
    advance_clock(1100);
    ASSERT_GE(deliver_empty_position_detail_last(), 0) << "detail query must be sent";
    ASSERT_EQ(backend().trading_account_query_requests.size(), 1u)
        << "premise: the account query must be sent";
    const int account_request_id = backend().trading_account_query_requests.back().request_id;
    ASSERT_GT(account_request_id, 0) << "premise: the account query must be sent";

    // #739：资金响应收口后进入**结算单查询段**（9/10）。前推假时钟越过查询闸门最小间隔，
    // 让该查询在收口同一轮内立即发出（否则会被 pacer 延后，需要再 tick 定时器）。
    advance_clock(1100);
    session_->on_rsp_qry_trading_account(
        trading_account_row(/*is_last=*/true, 100000.0, 85000.0, account_request_id));
    ASSERT_EQ(session_->state(), TdState::QueryingSettlement)
        << "the account query completion must enter the settlement query step";
    EXPECT_EQ(session_->state_machine().status().progress_current, 9);
    EXPECT_EQ(session_->state_machine().status().progress_desc, "查询结算单...");
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u)
        << "premise: the settlement query must be sent";
    const int settlement_info_request_id =
        backend().settlement_info_query_requests.back().request_id;
    ASSERT_GT(settlement_info_request_id, 0) << "premise: the settlement query must be sent";

    // 分片 1（非末片）→ 分片 2（末片）：原文必须是两片按 SequenceNo 排序后的拼接。
    session_->on_rsp_qry_settlement_info(
        settlement_statement_row("line one\n", settlement_info_request_id, /*is_last=*/false, 1));
    session_->on_rsp_qry_settlement_info(
        settlement_statement_row("line two\n", settlement_info_request_id, /*is_last=*/true, 2));

    // 收尾链走完：Ready 已翻转，但**没有**第二条「交易就绪」——登录成功与就绪合并为一条。
    ASSERT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(session_->state_machine().status().progress_current, 10);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value())
        << "a successful settlement query must clear/keep last_error null";
    EXPECT_EQ(notifications_.size(), 2u)
        << "the ready transition must not emit a second, near-duplicate INFO";
    for (const auto& note : notifications_) {
        EXPECT_EQ(note.level, dztrader::NotifyLevel::Info);
        EXPECT_FALSE(note.popup);
        EXPECT_EQ(note.message.find("交易就绪"), std::string::npos) << note.message;
    }

    // 落库：原文按分片拼接、date 取柜台返回的 TradingDay、seq 取最后一片的 SequenceNo。
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements"), 1);
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements"
                          " WHERE account_id='acc1' AND date='20261009'"),
              "line one\nline two\n");
    EXPECT_EQ(scalar_int("SELECT seq FROM settlement_statements"
                         " WHERE account_id='acc1' AND date='20261009'"),
              2);
    const std::string ext = scalar_text(
        "SELECT ext FROM settlement_statements WHERE account_id='acc1' AND date='20261009'");
    const nlohmann::json ext_json = nlohmann::json::parse(ext);
    EXPECT_EQ(ext_json.at("settlement_id").get<int>(), 7);
    EXPECT_EQ(ext_json.at("fragments").get<int>(), 2);
}

TEST_F(TdPositionLifecycleTest, InstrumentQueryNotificationRequiresSyncInstruments) {
    // #792：「查询到 N 个合约」只在「写入合约字典」（`sync_instruments`）开启时推送。反向
    // 用例走同一条真登录链（登录成功 → 结算确认 → 合约 is_last 收口），断言通知数仍是 1
    // （只有登录成功），且没有任何「查询到」文案。默认 false 是生产默认值。
    ASSERT_FALSE(session_->sync_instruments()) << "premise: default must be false";

    // 登录日装载要读交易库（ADR 0045 决策 5）：不注入会在登录成功前判 day_load_failed。
    SQLite::Database db(db_path_, SQLite::OPEN_READONLY);
    db.exec("PRAGMA busy_timeout=5000");
    session_->set_read_db_provider([&db]() -> SQLite::Database* { return &db; });

    session_->advance_login_chain_for_test(TdState::Authenticated);
    session_->request_login_for_test();
    ASSERT_EQ(session_->state(), TdState::LoggingIn);

    OnTdRspUserLoginField login{};
    CThostFtdcRspUserLoginField login_ok{};
    std::strcpy(login_ok.TradingDay, kTradingDayText);
    std::strcpy(login_ok.LoginTime, "09:00:00");
    login.rsp_user_login = login_ok;
    CThostFtdcRspInfoField ok_info{};
    login.rsp_info = ok_info;
    login.days_since_epoch = kDay;
    session_->on_rsp_user_login(login);
    ASSERT_EQ(session_->state(), TdState::Confirming);
    ASSERT_EQ(notifications_.size(), 1u) << "premise: only the login success INFO";
    ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u)
        << "premise: the settlement confirm must be sent";
    const int settlement_request_id = backend().settlement_confirm_requests.back().request_id;
    ASSERT_GT(settlement_request_id, 0) << "premise: the settlement confirm must be sent";

    OnRspSettlementInfoConfirmField settlement{};
    settlement.rsp_info = ok_info;
    settlement.request_id = settlement_request_id;
    session_->on_rsp_settlement_confirm(settlement);
    ASSERT_EQ(session_->state(), TdState::LoadingInstruments);
    ASSERT_EQ(backend().instrument_query_requests.size(), 1u)
        << "premise: the instrument query must be sent";
    const int instrument_request_id = backend().instrument_query_requests.back().request_id;
    ASSERT_GT(instrument_request_id, 0) << "premise: the instrument query must be sent";

    // 越过查询闸门最小间隔，让 is_last 收口后发起的持仓查询立即发出（不排定时器）。
    advance_clock(1100);
    OnRspQryInstrumentField instrument_last =
        instrument_row("IF2506", "CFFEX", THOST_FTDC_PC_Futures, instrument_request_id);
    instrument_last.is_last = true;
    instrument_last.rsp_info = ok_info;
    session_->on_rsp_qry_instrument(instrument_last);

    // 门控生效：通知数仍 = 1（登录成功），没有任何「查询到」文案。
    ASSERT_EQ(notifications_.size(), 1u)
        << "a non-syncing account must not emit the instruments-queried notification";
    for (const auto& note : notifications_) {
        EXPECT_EQ(note.message.find("查询到"), std::string::npos) << note.message;
        EXPECT_FALSE(note.popup);
    }
}

// ============================================================================
// #739：结算单查询失败**不影响登录** —— 只 WARN + popup=false 一条通知，照常到 Ready
// （契约 td-status §2.2：该段没有失败态；issue #739 AC 明写「登录照常推进到就绪」）
// ============================================================================

TEST_F(TdPositionLifecycleTest, SettlementQuerySendRejectionStillReachesReadyWithWarn) {
    int settlement_info_request_id = -1;
    // 发送被拒（ret = -2：非流控、非柜台裁决）：走非致命失败出口。
    drive_login_chain_to_settlement_query(/*settlement_send_ret=*/-2, &settlement_info_request_id);

    // 失败出口在同一次调用里推进完重放/flush：账户照常 Ready，且**没有**失败态/last_error。
    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_EQ(session_->state_machine().status().progress_current, 10);
    EXPECT_EQ(session_->state_machine().status().progress_desc, "就绪");
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value())
        << "the settlement query is not a login-chain failure stage: nothing may be written there";
    // #933：Ready 翻转会置脏转账流水首查并排定 lane 唤醒；登录链看门狗仍必须全部撤掉，
    // 故 pending_count()==1（只余该 lane 唤醒）且下次超时 <= pacer 最小间隔 1100ms。
    EXPECT_FALSE(timer_queue_.empty())
        << "Ready flip must arm the transfer serial first-query wake";
    EXPECT_EQ(timer_queue_.pending_count(), 1u)
        << "only the transfer serial lane wake may remain after Ready";
    EXPECT_LE(timer_queue_.next_timeout(), std::chrono::milliseconds(1100))
        << "the failed settlement send must not leave a watchdog armed";

    // 通知 = 本次结算单 WARN（popup=false：归档是附加功能，不打扰盯盘）。#792 起合约查询
    // 收口 INFO 只在 `sync_instruments` 开启时推送，本链未开（默认 false）→ 只有这一条；
    // 除此之外不得有任何 ERROR。
    ASSERT_EQ(notifications_.size(), 1u);
    const auto& note = notifications_.back();
    EXPECT_EQ(note.level, dztrader::NotifyLevel::Warn);
    EXPECT_FALSE(note.popup);
    EXPECT_EQ(note.message, "结算单查询失败，不影响登录");
    // 查询失败不落库。
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements"), 0);
}

// #739：拼接后**一次性** GBK→UTF-8 的会话级证据。纯函数单测只能证明字节拼接；若实现改回
// 逐片转码，GBK 多字节字符被分片边界切开时会产生替换符 —— 只有落库内容能抓到。
TEST_F(TdPositionLifecycleTest, SettlementStatementArchivesGbkFragmentsAcrossBoundaryAsUtf8) {
    int settlement_info_request_id = -1;
    drive_login_chain_to_settlement_query(/*settlement_send_ret=*/0, &settlement_info_request_id);
    ASSERT_GT(settlement_info_request_id, 0) << "premise: the settlement query must be in flight";

    // GBK「中」= D6 D0，柜台把它切在两片边界（D6 一片、D0 一片）。
    session_->on_rsp_qry_settlement_info(
        settlement_statement_row("\xD6", settlement_info_request_id, /*is_last=*/false, 1));
    session_->on_rsp_qry_settlement_info(
        settlement_statement_row("\xD0", settlement_info_request_id, /*is_last=*/true, 2));
    ASSERT_EQ(session_->state(), TdState::Ready);

    flush_persist();
    EXPECT_EQ(scalar_text("SELECT content FROM settlement_statements WHERE account_id='acc1'"),
              "中")
        << "fragments must be joined first and converted as one GBK stream";
}

TEST_F(TdPositionLifecycleTest, SettlementQueryTimeoutStillReachesReadyWithWarn) {
    int settlement_info_request_id = -1;
    // 查询发出但柜台永不应答：看门狗到点（0 秒 + 真 TimerQueue::tick 执行排定的回调本身，
    // 不是只验「定时器排上了」——unit-test-standard §1.1）。
    session_->set_settlement_query_timeout_for_test(std::chrono::seconds(0));
    drive_login_chain_to_settlement_query(/*settlement_send_ret=*/0, &settlement_info_request_id);
    ASSERT_GT(settlement_info_request_id, 0) << "premise: the settlement query must be in flight";
    ASSERT_EQ(session_->state(), TdState::QueryingSettlement);

    timer_queue_.tick();  // 看门狗到点

    EXPECT_EQ(session_->state(), TdState::Ready);
    EXPECT_FALSE(session_->state_machine().status().last_error.has_value());
    // #792：合约收口 INFO 需要 `sync_instruments=true`，本链未开 → 只有结算单 WARN。
    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_.back().level, dztrader::NotifyLevel::Warn);
    EXPECT_FALSE(notifications_.back().popup);
    EXPECT_EQ(notifications_.back().message, "结算单查询失败，不影响登录");
    // #933：Ready 翻转排定转账流水首查 wake；结算单看门狗自身必须已撤掉
    // （pending_count()==1 只余该唤醒，且 <= 1100ms）。
    EXPECT_FALSE(timer_queue_.empty())
        << "Ready flip must arm the transfer serial first-query wake";
    EXPECT_EQ(timer_queue_.pending_count(), 1u)
        << "only the transfer serial lane wake may remain after Ready";
    EXPECT_LE(timer_queue_.next_timeout(), std::chrono::milliseconds(1100))
        << "the watchdog callback must clear its own timer id";
    flush_persist();
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM settlement_statements"), 0);
}

// ============================================================================
// AC(#1171 / ADR 0093): 柜台/交易所下单拒单一律通知 + 常驻 toast（4 路接线）
//
// #522 把 CTP 拒单接入 dztrader::FRAME_NOTIFY_UI；ADR 0093 起下单拒单一律 WARNING +
// popup=true（消息中心 + 常驻 toast），不按错误码/文本区分；撤单被拒维持 popup=false
// 只进消息中心。下单被拒正文以「下单被拒：」开头，纯 prose，含账户展示名、可得的合约与
// 订单引用、CTP ErrorID 与 ErrorMsg 原文；撤单被拒正文保持「撤单被拒：{OrderRef} 错误码…」。
//
// 四路:
//   1. on_rsp_order_insert        下单被拒（柜台同步拒绝）
//   2. on_err_rtn_order_insert    下单被拒（交易所错误回报）
//   3. on_rsp_order_action        撤单被拒（柜台同步拒绝）
//   4. on_err_rtn_order_action    撤单被拒（错误回报）
//
// 驱动方式:
// - #1226 账户阶段门：只有账户 Ready 后收到的拒单才产生通知；本节每条用例先
//   `enter_ready_for_test()`，验证的是 Ready 后的通知行为（非 Ready 抑制由
//   TdOrderReportTest / TdApiAssemblyTest 覆盖）。
// - 下单被拒两路先按当前会话 OrderRef 查本地单，查不到再按跨会话唯一匹配回落；
//   定位失败只发通知、不写委托回报、不释放预冻结（本夹具用 seed 注入映射）。
// - 撤单被拒两路不查表，只看 rsp_info->ErrorID != 0。
// ============================================================================

/// 一条 CTP 输入委托（`.OrderRef` 与 seed 的 order_ref 一致才走委托行/预冻结路径；
/// 未匹配的 OrderRef 仍会通知，只是不写委托回报）。
static CThostFtdcInputOrderField rejected_input_order(const std::string& instrument,
                                                      const char* order_ref) {
    CThostFtdcInputOrderField o{};
    std::strcpy(o.InstrumentID, instrument.c_str());
    std::strcpy(o.ExchangeID, "CFFEX");
    std::strcpy(o.OrderRef, order_ref);
    o.Direction = THOST_FTDC_D_Buy;
    o.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
    o.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    o.LimitPrice = 3900.0;
    o.VolumeTotalOriginal = 1;
    return o;
}

/// 一条带 ErrorID 的 rsp_info（CTP 错误串是 GBK，夹具直接用 ASCII 便于断言）。
static CThostFtdcRspInfoField rsp_error(int error_id, const char* message) {
    CThostFtdcRspInfoField info{};
    info.ErrorID = error_id;
    std::strcpy(info.ErrorMsg, message);
    return info;
}

TEST_F(TdPositionLifecycleTest, RejectedOrderInsertNotifiesWithDisplayNameAndPopup) {
    // 路径 1: OnRspOrderInsert（柜台同步拒绝，如「平今仓位不足」）。
    constexpr const char* kOrderRef = "000000000042";
    session_->enter_ready_for_test();
    // 展示名带首尾空白：正文必须用 trim 后的名字（ADR 0056 决策 3/4）。
    session_->set_account_display_name("  主力账户\t");
    session_->seed_order_ref_for_test(kOrderRef, /*order_id=*/42);

    OnRspOrderInsertField f{};
    f.input_order = rejected_input_order("cu2412", kOrderRef);
    f.rsp_info = rsp_error(30, "close today position insufficient");
    f.account_id = "acc1";
    session_->on_rsp_order_insert(f);
    // #581 起父单聚合行在轮末 flush 时才落库（同轮合并推帧）。
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    ASSERT_EQ(notifications_.size(), 1u) << "a rejected order must reach the message center";
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn) << "a single rejection is not a system failure";
    EXPECT_TRUE(n.popup) << "CTP order rejections must always pop up (ADR 0093 decision 1)";
    // 正文带账户展示名、合约、订单引用与 CTP 原始码/原文（纯 prose，无日志 k=v）。
    EXPECT_EQ(n.message,
              "下单被拒：账户 主力账户 合约 cu2412 订单引用 000000000042 错误码 30："
              "close today position insufficient");
    EXPECT_EQ(n.message.find(" | "), std::string::npos)
        << "notification body must be prose, not a log line: " << n.message;

    // 拒单仍要落成 REJECTED 委托（通知是**附加**通道，不是替代写路径）。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE status=" +
                         std::to_string(static_cast<int>(dztrader::OrderStatus::Rejected))),
              1);
}

TEST_F(TdPositionLifecycleTest, RejectedErrRtnOrderInsertNotifiesWithFallbackNameAndPopup) {
    // 路径 2: OnErrRtnOrderInsert（交易所拒单，设计 §11.1）。
    constexpr const char* kOrderRef = "000000000043";
    session_->enter_ready_for_test();
    session_->seed_order_ref_for_test(kOrderRef, /*order_id=*/43);

    OnErrRtnOrderInsertField f{};
    f.input_order = rejected_input_order("ag2602", kOrderRef);
    f.rsp_info = rsp_error(16, "exchange rejected");
    f.account_id = "acc1";
    session_->on_err_rtn_order_insert(f);
    // #581 起父单聚合行在轮末 flush 时才落库（同轮合并推帧）。
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    ASSERT_EQ(notifications_.size(), 1u);
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
    EXPECT_TRUE(n.popup);
    // 未设置展示名 → 回落账户 ID。
    EXPECT_EQ(n.message,
              "下单被拒：账户 acc1 合约 ag2602 订单引用 000000000043 错误码 16：exchange "
              "rejected");
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
}

TEST_F(TdPositionLifecycleTest, RejectedOrderActionNotifiesWithoutPopup) {
    // 路径 3: OnRspOrderAction（撤单同步拒绝）。撤单被拒不改订单状态，但必须让用户看到。
    session_->enter_ready_for_test();
    OnRspOrderActionField f{};
    CThostFtdcInputOrderActionField action{};
    std::strcpy(action.OrderRef, "000000000044");
    f.input_order_action = action;
    f.rsp_info = rsp_error(25, "cancel rejected");
    f.account_id = "acc1";
    session_->on_rsp_order_action(f);
    flush_persist();

    ASSERT_EQ(notifications_.size(), 1u);
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
    EXPECT_FALSE(n.popup);
    EXPECT_NE(n.message.find("撤单被拒"), std::string::npos) << n.message;
    EXPECT_NE(n.message.find("25"), std::string::npos) << n.message;
    // 撤单被拒不写委托回报（订单状态由 CTP 的 OnRtnOrder 推 CANCELLED）。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
}

TEST_F(TdPositionLifecycleTest, RejectedErrRtnOrderActionNotifiesWithoutPopup) {
    // 路径 4: OnErrRtnOrderAction（撤单错误回报）。
    session_->enter_ready_for_test();
    OnErrRtnOrderActionField f{};
    CThostFtdcOrderActionField action{};
    std::strcpy(action.OrderRef, "000000000045");
    f.order_action = action;
    f.rsp_info = rsp_error(26, "cancel err rtn");
    f.account_id = "acc1";
    session_->on_err_rtn_order_action(f);
    flush_persist();

    ASSERT_EQ(notifications_.size(), 1u);
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
    EXPECT_FALSE(n.popup);
    EXPECT_NE(n.message.find("撤单被拒"), std::string::npos) << n.message;
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
}

TEST_F(TdPositionLifecycleTest, UnknownOrderRefRejectionStillNotifiesWithoutOrderRow) {
    // ADR 0093 决策 3：查不到本地单的拒单也必须通知（不再只剩日志），但不写委托回报行。
    session_->enter_ready_for_test();
    OnRspOrderInsertField f{};
    f.input_order = rejected_input_order("cu2412", "000000009999");
    f.rsp_info = rsp_error(30, "unknown order ref");
    f.account_id = "acc1";
    session_->on_rsp_order_insert(f);
    flush_persist();

    ASSERT_EQ(notifications_.size(), 1u) << "an unmapped OrderRef must still notify";
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
    EXPECT_TRUE(n.popup);
    EXPECT_EQ(n.message,
              "下单被拒：账户 acc1 合约 cu2412 订单引用 000000009999 错误码 30："
              "unknown order ref");
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
}

TEST_F(TdPositionLifecycleTest, OrdinaryOrderRejectAlsoPopsUp) {
    // ADR 0093 决策 1：不再按错误码分类，普通错误码（16）同样常驻 toast。
    constexpr const char* kOrderRef = "000000000048";
    session_->enter_ready_for_test();
    session_->seed_order_ref_for_test(kOrderRef, /*order_id=*/48);

    OnRspOrderInsertField f{};
    f.input_order = rejected_input_order("cu2412", kOrderRef);
    f.rsp_info = rsp_error(16, "exchange rejected");
    f.account_id = "acc1";
    session_->on_rsp_order_insert(f);
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    ASSERT_EQ(notifications_.size(), 1u);
    EXPECT_EQ(notifications_.front().level, dztrader::NotifyLevel::Warn);
    EXPECT_TRUE(notifications_.front().popup)
        << "ordinary rejections must pop up too (no error-code classification, ADR 0093)";
    EXPECT_EQ(notifications_.front().message,
              "下单被拒：账户 acc1 合约 cu2412 订单引用 000000000048 错误码 16："
              "exchange rejected");
}

TEST_F(TdPositionLifecycleTest, OrderInsertRejectWithoutInputOrderStillNotifies) {
    // ADR 0093 决策 3：rsp_info 非零但 input_order 缺失 → 仍通知，不填合约/订单引用占位。
    session_->enter_ready_for_test();
    OnRspOrderInsertField f{};
    f.rsp_info = rsp_error(50, "missing input order");
    f.account_id = "acc1";
    session_->on_rsp_order_insert(f);
    flush_persist();

    ASSERT_EQ(notifications_.size(), 1u);
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
    EXPECT_TRUE(n.popup);
    EXPECT_EQ(n.message, "下单被拒：账户 acc1 错误码 50：missing input order");
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
}

TEST_F(TdPositionLifecycleTest, ErrRtnOrderInsertRejectWithoutInputOrderStillNotifies) {
    session_->enter_ready_for_test();
    OnErrRtnOrderInsertField f{};
    f.rsp_info = rsp_error(51, "missing input order");
    f.account_id = "acc1";
    session_->on_err_rtn_order_insert(f);
    flush_persist();

    ASSERT_EQ(notifications_.size(), 1u);
    const auto& n = notifications_.front();
    EXPECT_EQ(n.level, dztrader::NotifyLevel::Warn);
    EXPECT_TRUE(n.popup);
    EXPECT_EQ(n.message, "下单被拒：账户 acc1 错误码 51：missing input order");
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 0);
}

TEST_F(TdPositionLifecycleTest, OrderInsertWithoutRspInfoOrZeroErrorDoesNotNotify) {
    // rsp_info 缺失或 ErrorID == 0：不产生通知（通知不变量只在 rsp_info 存在且非零时成立）；
    // 缺 rsp_info 的既有失败口径（按 -1 写 REJECTED 委托）不变。先进入 Ready，确保静默
    // 来自 ErrorID 判据而不是账户阶段门。
    constexpr const char* kOrderRef = "000000000049";
    session_->enter_ready_for_test();
    session_->seed_order_ref_for_test(kOrderRef, /*order_id=*/49);

    OnRspOrderInsertField zero{};
    zero.input_order = rejected_input_order("cu2412", kOrderRef);
    zero.rsp_info = rsp_error(0, "ok");
    zero.account_id = "acc1";
    session_->on_rsp_order_insert(zero);

    OnRspOrderInsertField missing{};
    missing.input_order = rejected_input_order("cu2412", kOrderRef);
    missing.account_id = "acc1";
    session_->on_rsp_order_insert(missing);
    session_->flush_pending_order_reports_for_test();
    flush_persist();

    EXPECT_TRUE(notifications_.empty()) << "ErrorID=0 or missing rsp_info must not notify";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders"), 1);
    EXPECT_EQ(scalar_int("SELECT json_extract(ext, '$.error_id') FROM orders"), -1);
}

// ============================================================================
// #583: 重启后的冻结重建按 **leg** 而不是主 leg（ADR 0067 决策 4）
//
// 落库形态 = 父单聚合行，`orders.ext.legs` 数组带每条 leg 的开平与量。旧实现登录日装载
// 每父单只建 1 条活动委托 → 多 leg 在飞时冻结只算主 leg → 可用量虚高 → 超平。
// ============================================================================

TEST_F(TdPositionLifecycleTest, RestartDayLoadRebuildsFreezeForEveryLeg) {
    // 重启前落库：2 leg 的 AUTO 父单（两条平仓 leg：3 + 2），两条都未终态。
    {
        nlohmann::json legs = nlohmann::json::array();
        for (const auto& [ref, sys_id, effect, volume] :
             std::vector<std::tuple<const char*, const char*, dztrader::PositionEffect, int32_t>>{
                 {"000000000401", "    900401", dztrader::PositionEffect::Close, 3},
                 {"000000000402", "    900402", dztrader::PositionEffect::Close, 2}}) {
            nlohmann::json leg = nlohmann::json::object();
            leg[kOrderLegExtOrderRef] = ref;
            leg[kOrderLegExtOrderSysId] = sys_id;
            leg[kOrderLegExtPositionEffect] = static_cast<int>(effect);
            leg[kOrderLegExtStatus] = static_cast<int>(dztrader::OrderStatus::NotTraded);
            leg[kOrderLegExtVolume] = volume;
            leg[kOrderLegExtVolumeTraded] = 0;
            legs.push_back(std::move(leg));
        }
        nlohmann::json ext = nlohmann::json::object();
        ext[kOrderExtOrderRef] = "000000000401";
        ext[kOrderExtOrderSysId] = "    900401";
        ext[kOrderExtLegs] = std::move(legs);
        SQLite::Database db(db_path_, SQLite::OPEN_READWRITE);
        db.exec("PRAGMA busy_timeout=5000");
        SQLite::Statement s(
            db,
            "INSERT OR REPLACE INTO orders (account_id, date, order_id, strategy_id,"
            " instrument_id, exchange_id, direction, status, volume, volume_traded, seq,"
            " gateway, ext, position_effect) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
        s.bind(1, "acc1");
        s.bind(2, kTradingDayText);
        s.bind(3, static_cast<int64_t>(401));
        s.bind(4, "strat1");
        s.bind(5, "IF2506");
        s.bind(6, "CFFEX");
        s.bind(7, static_cast<int>(dztrader::Direction::Short));  // 平多
        s.bind(8, static_cast<int>(dztrader::OrderStatus::NotTraded));
        s.bind(9, 5);  // 父单原始委托量
        s.bind(10, 0);
        s.bind(11, static_cast<int64_t>(1));
        s.bind(12, "dztd_test");
        s.bind(13, ext.dump());
        s.bind(14, 0);  // 父单语义 AUTO
        s.exec();
    }
    SQLite::Database ro(db_path_, SQLite::OPEN_READONLY);
    ro.exec("PRAGMA busy_timeout=5000");
    session_->set_read_db_provider([&ro]() -> SQLite::Database* { return &ro; });
    ASSERT_TRUE(session_->load_trading_day_baseline_for_test())
        << "premise: restart day load rebuilds the replay filter from the order rows";

    // 基准持仓 10 手多 → apply_position_query 用活动委托重建冻结。
    session_->on_rsp_qry_investor_position(
        position_row("IF2506", 10, 0, 10.0 * 300.0 * 3900.0, /*is_last=*/true));
    flush_persist();

    // 冻结 = Σ 两条在飞平仓 leg 的未成交量 = 3 + 2。旧实现只种主 leg → 3（少 2 手）。
    EXPECT_EQ(scalar_int("SELECT frozen_volume FROM positions WHERE instrument_id='IF2506'"
                         " AND direction = 1"),
              5)
        << "restart freeze must count every leg, not only the primary leg";
}

// ============================================================================
// #624 / ADR 0071 决策 5: 合约加载改 is_last 批量入队（107s → 3s 内）
//
// 本段钉住攒批的**入队形态**而不是「写库结果」：数据最终都会落库，区别只在「一次事务
// 还是 N 次」。旧实现（逐行 enqueue）在数据量、内容、最终行数上与攒批完全一致——只有
// fsync 次数不同。因此断言必须落在「何时入队、入队几次」上，这正是本票的全部收益。
// ============================================================================

/// 一条 is_last 收口行（数据行由 `instrument_row` 构造，收口行在这里补齐）。
static OnRspQryInstrumentField instrument_last_row(int request_id) {
    OnRspQryInstrumentField f{};
    CThostFtdcRspInfoField ok{};
    ok.ErrorID = 0;
    f.rsp_info = ok;
    f.is_last = true;
    f.request_id = request_id;
    f.account_id = "acc1";
    return f;
}

TEST_F(TdPositionLifecycleTest, SyncInstrumentsBuffersRowsAndEnqueuesOnceOnLast) {
    // AC1: `is_last=false` 的 N 行数据行**不入队**（只攒缓冲），`is_last=true` 时一次性入队
    // 整批。
    //
    // **判据为什么能证伪逐行实现**（这是本票最重要的用例，写成「最终行数正确」会恒真）：
    // 逐行 enqueue 的实现下，Writer 线程持续 drain，数据行到达时库里的行数就会增长，
    // 而缓冲恒为 0 —— 下面两条断言（缓冲 == N 行、库里 == 0 行）都会失败。攒批实现下
    // 两者恰好相反。**恰好一次入队**由「数据行阶段必然 0 行 → is_last 后一次性 N 行」
    // 这对状态转移钉住：中间若还有第二次入队，数据行阶段就会出现非 0 行。
    //
    // 为什么必须开 `sync_instruments`：默认 false 时照常查、照常填内存表、只是不落库
    // （AC5），那种形态下缓冲恒空 —— 两条路径必须分别有用例。
    const int request_id = begin_instrument_load_with_sync();
    ASSERT_GT(request_id, 0) << "the backend must observe the real in-flight id";

    constexpr int kRows = 500;
    for (int i = 0; i < kRows; ++i) {
        session_->on_rsp_qry_instrument(
            instrument_row(std::format("IF{:04d}", i), "CFFEX", THOST_FTDC_PC_Futures, request_id));
    }
    EXPECT_EQ(session_->instrument_persist_buffer_size_for_test(), static_cast<size_t>(kRows))
        << "data rows must accumulate in the buffer, not be enqueued one by one";
    // 数据行阶段一行都还没落库（攒批的核心：入队发生在 is_last）。
    flush_persist();
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), 0)
        << "nothing may be persisted before is_last";

    session_->on_rsp_qry_instrument(instrument_last_row(request_id));

    // AC1 的后半句（也是本票的关键）：`td instruments loaded` 日志出现时数据**已入队**。
    // 顺序上 flush 排在 INFO 之前；这里以「is_last 返回后库已可读到全部行」断言同一件事
    // （`flush_persist` 只是确定性地等末批提交，重排在 is_last 之后的排队不算违规）。
    flush_persist();
    EXPECT_EQ(session_->instrument_persist_buffer_size_for_test(), 0u)
        << "is_last must drain the buffer";
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), kRows)
        << "the whole batch must be committed after is_last";
}

TEST_F(TdPositionLifecycleTest, SyncInstrumentsFlushesWhenBufferHitsLimit) {
    // AC2: 缓冲上限。超限时分批 flush（每批一个事务），而不是无限增长。
    //
    // **上限缩到 8 行**（`set_instrument_persist_batch_max_for_test`）：默认 10 万行时喂满
    // 一轮要走 10 万次完整回调（`std::format` + 规则解析 + map 插入），单用例数秒，而这里
    // 要证明的只是「到上限就 flush」这个判据本身。缩小后可以廉价地覆盖**多轮** flush——
    // 那才是「不是只对第一次触发生效」的证据（`docs/unit-test-standard.md` §4.1）。
    session_->set_sync_instruments(true);
    session_->set_instrument_persist_batch_max_for_test(8);
    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    const int request_id = request_instrument_query_and_take_id();
    ASSERT_GT(request_id, 0) << "the backend must observe the real in-flight id";

    const size_t limit = 8;
    // 两轮满批 + 一段残余（5 行）：证明（a）多轮各自成批，（b）总数不丢不重。
    const size_t total = limit * 2 + 5;
    for (size_t i = 0; i < total; ++i) {
        session_->on_rsp_qry_instrument(
            instrument_row(std::format("IF{:06d}", i), "CFFEX", THOST_FTDC_PC_Futures, request_id));
        // 每轮越过上限后缓冲必须立刻回落（证明是「分批 flush」而不是无限增长）。
        const size_t buffered = session_->instrument_persist_buffer_size_for_test();
        ASSERT_LT(buffered, limit) << "row " << i << " pushed the buffer past its cap";
    }
    // 两轮满批已经各自入队并提交过；残余 5 行还在缓冲里等 is_last。
    flush_persist();
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"),
              static_cast<int64_t>(limit * 2))
        << "each full round must be committed as its own batch before is_last";
    EXPECT_EQ(session_->instrument_persist_buffer_size_for_test(), static_cast<size_t>(5))
        << "the tail below the cap must stay buffered until is_last";

    session_->on_rsp_qry_instrument(instrument_last_row(request_id));
    flush_persist();
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), static_cast<int64_t>(total))
        << "batched flushes must not lose or duplicate rows";
}

TEST_F(TdPositionLifecycleTest, SyncInstrumentsFlushesAccumulatedRowsOnErrorInflight) {
    // AC3: 柜台在查询**中途**返回错误（`pInstrument=null` + `ErrorID!=0`）时，已攒的有效
    // 数据行仍然写入 —— 数据本身有效，只是查询没查完。
    const int request_id = begin_instrument_load_with_sync();
    ASSERT_GT(request_id, 0) << "the backend must observe the real in-flight id";

    constexpr int kRows = 30;
    for (int i = 0; i < kRows; ++i) {
        session_->on_rsp_qry_instrument(
            instrument_row(std::format("ER{:04d}", i), "CFFEX", THOST_FTDC_PC_Futures, request_id));
    }
    ASSERT_EQ(session_->instrument_persist_buffer_size_for_test(), static_cast<size_t>(kRows));

    // 中途错误行（is_last=false）：无数据、带 ErrorID。
    OnRspQryInstrumentField error{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 31;
    std::strcpy(info.ErrorMsg, "CTP:query interrupted");
    error.rsp_info = info;
    error.is_last = false;
    error.request_id = request_id;
    error.account_id = "acc1";
    session_->on_rsp_qry_instrument(error);

    EXPECT_EQ(session_->instrument_persist_buffer_size_for_test(), 0u)
        << "an in-flight counter error must flush the rows already accumulated";
    flush_persist();
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), kRows)
        << "valid rows gathered before the error must still reach the db";
}

TEST_F(TdPositionLifecycleTest, SyncInstrumentsFlushesAccumulatedRowsOnLastWithError) {
    // AC3 的另一半：`is_last` 本身带错误（柜台拒绝）。此时加载判失败、账户停在
    // InstrumentsLoadFailed，但**已攒的有效数据行仍要写入**（数据有效，只是查询未完成）。
    const int request_id = begin_instrument_load_with_sync();
    ASSERT_GT(request_id, 0) << "the backend must observe the real in-flight id";

    constexpr int kRows = 20;
    for (int i = 0; i < kRows; ++i) {
        session_->on_rsp_qry_instrument(
            instrument_row(std::format("LE{:04d}", i), "CFFEX", THOST_FTDC_PC_Futures, request_id));
    }

    OnRspQryInstrumentField failed{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 7;
    std::strcpy(info.ErrorMsg, "CTP:not in loading window");
    failed.rsp_info = info;
    failed.is_last = true;
    failed.request_id = request_id;
    failed.account_id = "acc1";
    session_->on_rsp_qry_instrument(failed);

    EXPECT_EQ(session_->state(), TdState::InstrumentsLoadFailed) << "premise: the load failed";
    flush_persist();
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), kRows)
        << "rows gathered before the rejected is_last must still be persisted";
}

TEST_F(TdPositionLifecycleTest, OnRspErrorFlushesAccumulatedInstrumentRows) {
    // AC3 的第三/四条失败通道（#624）：`OnRspError`（查询流控/权限错误，**不带 is_last**）
    // 与查询发送被拒同样会让本轮装载就此终止。已攒的数据行本身有效，必须落库。
    //
    // 这条覆盖的是「缓冲非空时经 `notify_instruments_load_failed` 统一出口 flush」——
    // `SyncInstrumentsFlushesAccumulatedRowsOnLastWithError` 只覆盖 is_last 带错误那一支，
    // 发送被拒 / OnRspError 两支此前没有任何用例（flush 写在统一出口本就是为了不漏这三支，
    // 但没有用例就证伪不了「哪天有人把它挪走」）。
    session_->set_sync_instruments(true);
    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    const int request_id = request_instrument_query_and_take_id();
    ASSERT_GT(request_id, 0);

    constexpr int kRows = 12;
    for (int i = 0; i < kRows; ++i) {
        session_->on_rsp_qry_instrument(
            instrument_row(std::format("ER{:04d}", i), "CFFEX", THOST_FTDC_PC_Futures, request_id));
    }
    ASSERT_EQ(session_->instrument_persist_buffer_size_for_test(), static_cast<size_t>(kRows));

    // OnRspError 路由到 Instrument 分支 → 失败出口 → 统一 flush。
    OnTdRspErrorField rsp_error{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 7;
    std::strcpy(info.ErrorMsg, "CTP:query failed");
    rsp_error.rsp_info = info;
    rsp_error.request_id = request_id;
    session_->on_rsp_error(rsp_error);

    EXPECT_EQ(session_->state(), TdState::InstrumentsLoadFailed) << "premise: the load failed";
    EXPECT_EQ(session_->instrument_persist_buffer_size_for_test(), 0u)
        << "the unified failure sink must flush the buffer";
    flush_persist();
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), kRows)
        << "rows gathered before an OnRspError must still be persisted";
}

TEST_F(TdPositionLifecycleTest, GenerationChangeClearsPendingInstrumentBuffer) {
    // AC4: `generation_` 变化（断连重连）时清空待写缓冲 —— 陈旧数据不得落库。
    // 旧会话攒到一半就断线，缓冲里的行属于上一轮装载；重连后会重新全量查询，
    // 让陈旧行落库只会污染 `updated_at`。
    const int request_id = begin_instrument_load_with_sync();
    ASSERT_GT(request_id, 0) << "the backend must observe the real in-flight id";

    constexpr int kRows = 15;
    for (int i = 0; i < kRows; ++i) {
        session_->on_rsp_qry_instrument(instrument_row(std::format("STALE{:04d}", i), "CFFEX",
                                                       THOST_FTDC_PC_Futures, request_id));
    }
    ASSERT_EQ(session_->instrument_persist_buffer_size_for_test(), static_cast<size_t>(kRows));

    // 断连 → generation_ 自增 → 缓冲被清空。
    session_->on_front_disconnected(0);

    EXPECT_EQ(session_->instrument_persist_buffer_size_for_test(), 0u)
        << "a generation change must drop the stale pending rows";
    flush_persist();
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), 0)
        << "stale instrument rows from the previous session must never reach the db";
}

TEST_F(TdPositionLifecycleTest, InstrumentBatchIsCommittedByFlushBarrier) {
    // AC2 的机制层断言：登录收尾的 flush 屏障（`drive_finalizer` 的 kFlush 阶段）会把
    // 已入队的合约批次**提交完**再转 Ready，因此「Ready ⇒ 合约已落库」成立。
    //
    // 为什么不用「整条登录链跑到 Ready」来断言：那条链的持仓/资金查询要经 ADR 0055 的查询
    // 闸门（在途 1 笔 + 最小发送间隔，走 TimerQueue），夹具里只能靠推进虚拟时钟逼出来，
    // 会把一个与本票无关的时序机制钉成期望（`docs/unit-test-standard.md` §1.5 不依赖墙钟）。
    // 屏障契约本身由 `td_login_finalize_test` 覆盖；本条只钉「合约批次在屏障之后可见」。
    session_->set_sync_instruments(true);
    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    const int request_id = request_instrument_query_and_take_id();
    ASSERT_GT(request_id, 0);

    constexpr int kRows = 50;
    for (int i = 0; i < kRows; ++i) {
        session_->on_rsp_qry_instrument(
            instrument_row(std::format("RD{:04d}", i), "CFFEX", THOST_FTDC_PC_Futures, request_id));
    }
    session_->on_rsp_qry_instrument(instrument_last_row(request_id));
    // 入队已发生（会话缓冲被搬空）——这是「不是稍后写」的前半句。
    EXPECT_EQ(session_->instrument_persist_buffer_size_for_test(), 0u)
        << "premise: is_last must have enqueued the whole batch";

    // 后半句：#643 起登录收尾的屏障等**两个写入者**（交易 / 行情）。这里用与生产同形的
    // 双写入者排空原语（`flush_persist`）——合约批次在行情写入者的队列里，只 flush 交易
    // 写入者必然看不到它。
    // 注意**不能**反过来断言「屏障前查库必然看不到全部行」——Writer 是独立线程，它可能
    // 已经提交完了；那种断言在快机器上会假红。本条只钉「屏障之后必然完整」这个保证。
    flush_persist();
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), kRows)
        << "after the barrier the batch must be committed (not merely queued)";
}

TEST_F(TdPositionLifecycleTest, ReadyOnlyAfterBothWritersCommitted) {
    // AC(#643)：登录收尾「已提交」屏障拆库后必须等**两个写入者**都排空——Ready 翻转那一刻，
    // 交易行（持仓/资金）与合约字典都已提交。只等一个写入者时，合约批次可能还在行情写入者
    // 的队列里，用户「登录成功立刻查合约」就会看到空表。
    //
    // 驱动方式：真 TimerQueue 的延迟不推虚拟时钟（ADR 0055 查询闸门），所以把 TestHarness
    // 虚拟时钟逐笔推过最小发送间隔 + 假 CTP 后端返回码 0，让整条登录链真实走到 Ready
    // （装载合约 → 持仓查询 → 资金查询 → replay → flush → Ready）。
    session_->set_sync_instruments(true);
    backend().instrument_query_return_code = 0;
    backend().position_query_return_code = 0;
    backend().trading_account_query_return_code = 0;
    // #739：资金查询收口后登录收尾还要发一笔结算单查询。本用例只关心 flush 屏障，让它
    // 发送失败（非致命：WARN 后照常推进）——整段仍在同一调用栈内同步完成。
    backend().settlement_info_query_return_code = -2;

    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    const int instrument_request_id = request_instrument_query_and_take_id();
    ASSERT_GT(instrument_request_id, 0) << "premise: the instrument query must really be sent";

    // 用另一个连接的写事务占住 market.db 写锁，把行情写入者的提交压在屏障窗口内：
    // **正确的屏障**会阻塞到锁释放（合约批次提交完成）后才翻 Ready；若屏障只等交易库，
    // Ready 会立刻翻转，而此刻写锁仍被占着、合约批次必然未提交 → 下面对 market.db 的
    // 断言直接变红。这条用例因此能证伪「只等一个写入者」的实现，而不是依赖「行情写入者
    // 恰好已经很快提交完了」这种时序巧合。
    // 独立线程里的等待是本用例刻意构造的「慢提交窗口」，不承担断言同步职责——断言由
    // 屏障返回本身同步（屏障返回 ⇒ 行情写入者已提交 ⇒ 锁已释放）。
    SQLite::Database market_blocker(writers_.market_db_path(), SQLite::OPEN_READWRITE);
    market_blocker.exec("PRAGMA busy_timeout=5000");
    market_blocker.exec("BEGIN IMMEDIATE");
    std::jthread unlock_market([&market_blocker] {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        try {
            market_blocker.exec("COMMIT");
        } catch (...) {
            // 释放失败会让屏障超时、下面的断言变红（不在测试线程里 terminate）。
        }
    });

    constexpr int kInstrumentRows = 7;
    for (int i = 0; i < kInstrumentRows - 1; ++i) {
        session_->on_rsp_qry_instrument(instrument_row(
            std::format("BW{:04d}", i), "CFFEX", THOST_FTDC_PC_Futures, instrument_request_id));
    }
    // 越过查询闸门的最小发送间隔，让 is_last 收口后发起的持仓查询立即发出（不排定时器）。
    // 收口行**必须携带合约数据**：`is_last && !instrument` 是「柜台拒绝」的失败形态之一，
    // 成功链要求最后一行既有数据又是 is_last。
    advance_clock(1100);
    OnRspQryInstrumentField instrument_last =
        instrument_row("BWLAST", "CFFEX", THOST_FTDC_PC_Futures, instrument_request_id);
    instrument_last.is_last = true;
    CThostFtdcRspInfoField instrument_ok{};
    instrument_ok.ErrorID = 0;
    instrument_last.rsp_info = instrument_ok;
    const size_t position_baseline = backend().position_query_requests.size();
    session_->on_rsp_qry_instrument(instrument_last);
    ASSERT_EQ(backend().position_query_requests.size(), position_baseline + 1)
        << "premise: the position query must really be sent after is_last";
    const int position_request_id = backend().position_query_requests.back().request_id;
    ASSERT_GT(position_request_id, 0)
        << "premise: the position query must really be sent after is_last";

    // 持仓查询成功：写持仓行 + 发起资金查询（再越过一次闸门间隔）。
    advance_clock(1100);
    OnRspQryInvestorPositionField position =
        position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, /*is_last=*/true);
    position.request_id = position_request_id;
    const size_t account_baseline = backend().trading_account_query_requests.size();
    session_->on_rsp_qry_investor_position(position);
    ASSERT_EQ(backend().position_detail_query_requests.size(), 1u)
        << "premise: the position detail query must be sent after the aggregate snapshot";
    advance_clock(1100);
    ASSERT_GE(deliver_empty_position_detail_last(), 0) << "detail query must be sent";
    ASSERT_EQ(backend().trading_account_query_requests.size(), account_baseline + 1)
        << "premise: the account query must really be sent after the position is done";
    const int account_request_id = backend().trading_account_query_requests.back().request_id;
    ASSERT_GT(account_request_id, 0)
        << "premise: the account query must really be sent after the position is done";

    // 资金查询成功 → on_account_done → 结算单查询（本用例发送被拒，非致命）→ replay →
    // kFlush（两写入者）→ Ready。整段在同一调用栈内同步完成：本行返回时屏障已放行、Ready
    // 已翻转。进入结算单查询前再越过一次闸门间隔（该查询与其它查询共用 pacer）。
    advance_clock(1100);
    OnRspQryTradingAccountField account =
        trading_account_row(/*is_last=*/true, 100000.0, 85000.0, account_request_id);
    session_->on_rsp_qry_trading_account(account);

    ASSERT_EQ(session_->state(), TdState::Ready) << "premise: the login chain must reach Ready";
    // 关键断言：**不调 flush、不 sleep**，Ready 之后立刻查两个库必须看到完整已提交数据。
    // 行情库写锁直到本调用栈返回后 150ms 才释放——只等交易库的屏障会在锁仍被持有、
    // 合约批次尚未提交时翻 Ready，本断言于是直接变红。
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), kInstrumentRows)
        << "Ready must imply the instrument batch is already committed (market writer drained)";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM positions WHERE date='20261009'"), 1)
        << "Ready must imply the position snapshot is committed (trade writer drained)";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts WHERE date='20261009'"), 1)
        << "Ready must imply the fund row is committed (trade writer drained)";
    // AC 的否定面：合约字典**不再写进 trade.db**（#645 起交易库根本没有合约表）——从
    // sqlite_master 断言表不存在，避免对缺失表直接 COUNT 抛错。
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                         "name='instruments'"),
              0)
        << "the instrument batch must never be written into trade.db (only market.db)";
}

/// 契约常量：登录 flush 屏障的总超时是 5 s（#643 / ADR 0073 决策 6：两个写入者**并行**
/// 等待，总预算不因拆库翻倍；并行性本身由 `td_login_finalize_test` 的 pair 用例证伪）。
TEST(TdLoginFlushBarrierContract, TotalTimeoutIsFiveSecondsForBothWriters) {
    EXPECT_EQ(AccountSession::kLoginFlushTotalTimeout, std::chrono::milliseconds(5000));
}

TEST_F(TdPositionLifecycleTest, StaleIsLastOutsideLoadingDoesNotEnqueueBufferedRows) {
    // #624：迟到的 `is_last`（会话已离开 LoadingInstruments）**不得**把缓冲入队。
    // 缓冲里此刻若有行，它们是上一轮装载的残缺快照——落库只会污染 `updated_at`。
    //
    // 这条守的是「flush 排在状态守卫之后」这个顺序：把 flush 提到守卫之前（本票实现过程中
    // 一度如此），迟到的 is_last 就会把陈旧行写进库，而其余用例全绿——因为没有一条用例
    // 制造「非 LoadingInstruments + 非空缓冲」这个组合。
    session_->set_sync_instruments(true);
    // 未登录会话：request_id 为 0，数据行照样进缓冲（只有 is_last 要求 LoadingInstruments）。
    ASSERT_EQ(session_->state(), TdState::Idle) << "premise: not loading instruments";
    session_->on_rsp_qry_instrument(
        instrument_row("IF2506", "CFFEX", THOST_FTDC_PC_Futures, /*request_id=*/0));
    session_->on_rsp_qry_instrument(
        instrument_row("IF2507", "CFFEX", THOST_FTDC_PC_Futures, /*request_id=*/0));
    ASSERT_EQ(session_->instrument_persist_buffer_size_for_test(), 2u);

    // 迟到 is_last：状态不是 LoadingInstruments → 整条响应被忽略。
    session_->on_rsp_qry_instrument(instrument_last_row(/*request_id=*/0));

    EXPECT_EQ(session_->instrument_persist_buffer_size_for_test(), 0u)
        << "a stale is_last must drop the buffered rows, not enqueue them";
    flush_persist();
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), 0)
        << "rows buffered by a session that never reached LoadingInstruments must not be persisted";
}

TEST_F(TdPositionLifecycleTest, SyncInstrumentsFalsePersistsNothingButStillFillsMemoryMap) {
    // AC5: `sync_instruments=false` 的账户**不写库**，但照常查合约、照常填内存 map（下单
    // 要用）。默认值就是 false，因此这里不调 `set_sync_instruments` —— 断言默认行为。
    ASSERT_FALSE(session_->sync_instruments()) << "premise: the default must be false";
    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    const int request_id = request_instrument_query_and_take_id();
    ASSERT_GT(request_id, 0) << "the backend must observe the real in-flight id";

    session_->on_rsp_qry_instrument(
        instrument_row("IF2506", "CFFEX", THOST_FTDC_PC_Futures, request_id));
    EXPECT_EQ(session_->instrument_persist_buffer_size_for_test(), 0u)
        << "a non-syncing account must not even accumulate rows";
    session_->on_rsp_qry_instrument(instrument_last_row(request_id));

    // 内存合约表照常填充（下单热路径读它）。
    ASSERT_NE(session_->instrument_brief_for_test("IF2506"), nullptr)
        << "a non-syncing account must still load instruments into memory (orders need them)";
    flush_persist();
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), 0)
        << "a non-syncing account must not persist instruments";
}

TEST_F(TdPositionLifecycleTest, SyncInstrumentsTruePersistsAndFillsMemoryMap) {
    // AC5 的另一半：`=true` 的账户写库，且同样填内存 map。两个开关只影响「落不落库」，
    // 不影响查询与内存装载 —— 这条对照用例就是那句话的证据。
    const int request_id = begin_instrument_load_with_sync();
    ASSERT_GT(request_id, 0) << "the backend must observe the real in-flight id";

    session_->on_rsp_qry_instrument(
        instrument_row("IF2506", "CFFEX", THOST_FTDC_PC_Futures, request_id));
    session_->on_rsp_qry_instrument(instrument_last_row(request_id));

    ASSERT_NE(session_->instrument_brief_for_test("IF2506"), nullptr)
        << "a syncing account must also load instruments into memory";
    flush_persist();
    EXPECT_EQ(scalar_market_int("SELECT COUNT(*) FROM instruments"), 1)
        << "a syncing account must persist the loaded instruments";
    EXPECT_EQ(scalar_market_text("SELECT instrument_id FROM instruments"), "IF2506");
}

// ============================================================================
// #898: 查询延后定时器按账户隔离 / 重连日初基准 seq 不回退 / 登录完成协议顺序
// ============================================================================

TEST_F(TdPositionLifecycleTest, DeferredQueryTimersAreIsolatedPerAccount) {
    // TimerQueue 进程级共享且 tag 唯一：延后查询 tag 必须带账户维度。旧 tag
    // "td_qry_defer_<query_name>" 下，第二账户排同名延后定时器会替换第一账户的，
    // 第一账户的持仓查询永远不再发出（卡在 LoadingInstruments）。
    // 两个会话各自独立 TestHarness（各自 FakeCtpBackend / 虚拟时钟），共享 writer_ / queue_ /
    // timer_queue_；请求记录落在各自后端，不共享后端状态。
    const auto configure = [](test::TestHarness& h, int& instrument_id) {
        AccountSession& s = h.session();
        test::FakeCtpBackend& backend = h.backend();
        s.set_query_min_interval(std::chrono::milliseconds(50));
        s.advance_login_chain_for_test(TdState::LoadingInstruments);
        const size_t instrument_baseline = backend.instrument_query_requests.size();
        s.request_instrument_query_for_test();
        ASSERT_EQ(backend.instrument_query_requests.size(), instrument_baseline + 1)
            << "premise: the instrument query must be sent";
        instrument_id = backend.instrument_query_requests.back().request_id;
    };

    int instrument_id1 = -1;
    configure(*harness_, instrument_id1);
    ASSERT_GT(instrument_id1, 0) << "premise: account acc1 must send its instrument query";

    auto second = make_bare_harness("acc2");
    second->session().set_trading_day(kDay);
    int instrument_id2 = -1;
    configure(*second, instrument_id2);
    ASSERT_GT(instrument_id2, 0) << "premise: account acc2 must send its instrument query";

    const auto finish_instruments = [](AccountSession& s, int request_id) {
        OnRspQryInstrumentField last =
            instrument_row("IF2506", "CFFEX", THOST_FTDC_PC_Futures, request_id);
        last.is_last = true;
        CThostFtdcRspInfoField ok{};
        ok.ErrorID = 0;
        last.rsp_info = ok;
        s.on_rsp_qry_instrument(last);
    };
    finish_instruments(*session_, instrument_id1);
    finish_instruments(second->session(), instrument_id2);
    EXPECT_EQ(backend().position_query_requests.size(), 0u)
        << "premise: acc1 position query must be deferred by the pacer gap";
    EXPECT_EQ(second->backend().position_query_requests.size(), 0u)
        << "premise: acc2 position query must be deferred by the pacer gap";
    ASSERT_FALSE(timer_queue_.empty()) << "premise: both deferred timers must be scheduled";

    advance_clock(100);
    second->advance_clock(std::chrono::milliseconds(100));
    // TimerQueue 用 steady_clock 真实墙钟：有界轮询 tick() 直到两个延后回调执行
    // （旧实现只保留 acc2 的定时器，acc1 永不触发，断言在超时后变红）；不以 sleep 同步。
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((backend().position_query_requests.empty() ||
            second->backend().position_query_requests.empty()) &&
           std::chrono::steady_clock::now() < deadline) {
        timer_queue_.tick();
        std::this_thread::yield();
    }

    EXPECT_EQ(backend().position_query_requests.size(), 1u)
        << "the first account's deferred position query must not be replaced by acc2";
    EXPECT_EQ(second->backend().position_query_requests.size(), 1u)
        << "the second account's deferred position query must also fire";
}

TEST_F(TdPositionLifecycleTest, ReloadBaselineDoesNotRegressSeqCounter) {
    // CTP 自动重连复用同一 AccountSession；异步 Writer 落后时重载日初基准不得把 seq 拉回。
    session_->enter_ready_for_test(/*position_ok=*/true);

    // 独立写连接占住 trade.db 写锁：第一条成交的持久化任务被压在 Writer 队列里，
    // 读连接在 WAL 下仍读到提交前的库（MAX(seq)=0），重载后旧实现会把 seq_counter_ 归零。
    SQLite::Database blocker(db_path_, SQLite::OPEN_READWRITE);
    blocker.exec("PRAGMA busy_timeout=5000");
    blocker.exec("BEGIN IMMEDIATE");
    session_->on_rtn_trade(trade_row("IF2506", "T001"));

    SQLite::Database ro(db_path_, SQLite::OPEN_READONLY);
    ro.exec("PRAGMA busy_timeout=5000");
    session_->set_read_db_provider([&ro]() -> SQLite::Database* { return &ro; });
    const bool reloaded = session_->load_trading_day_baseline_for_test();
    blocker.exec("COMMIT");  // 先释放写锁，后面的 ASSERT 早退也不会留锁
    ASSERT_TRUE(reloaded) << "premise: baseline reload must succeed";

    session_->on_rtn_trade(trade_row("IF2506", "T002"));
    flush_persist();

    const int64_t seq1 = scalar_int("SELECT seq FROM trades WHERE trade_id='T001'");
    const int64_t seq2 = scalar_int("SELECT seq FROM trades WHERE trade_id='T002'");
    ASSERT_GT(seq1, 0) << "premise: the first trade must have a real seq";
    EXPECT_GT(seq2, seq1)
        << "reloading the baseline must keep the in-memory seq counter and not reuse seq";
}

TEST_F(TdPositionLifecycleTest, LoginReplayFlushesOrderBeforeReadyAndRepushUsesRealSeq) {
    // #898 第 3/4 项登录完成协议：LoadingInstruments 期间缓冲的委托在 kReplay 转发后
    // 必须在 flush 屏障 / Ready / 重推之前完成取号、写帧、落库，且 ReportFilter 的最新帧
    // 保留真实 seq（重推不是 seq=0 或没有帧）。
    backend().trading_account_query_return_code = 0;
    backend().settlement_info_query_return_code = 0;

    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    const int instrument_request_id = request_instrument_query_and_take_id();
    ASSERT_GT(instrument_request_id, 0) << "premise: the instrument query must be sent";

    // LoadingInstruments 阶段收到一条合法委托回报：被缓冲，不分配 seq、不推帧。
    session_->on_rtn_order(order_row("IF2506", "000000000001"));
    EXPECT_TRUE(dztrader::test::read_frames(*reader_).empty())
        << "a buffered order report must not push frames before replay";

    CThostFtdcRspInfoField ok_info{};
    ok_info.ErrorID = 0;
    advance_clock(1100);
    OnRspQryInstrumentField instrument_last =
        instrument_row("IF2506", "CFFEX", THOST_FTDC_PC_Futures, instrument_request_id);
    instrument_last.is_last = true;
    instrument_last.rsp_info = ok_info;
    const size_t position_baseline = backend().position_query_requests.size();
    session_->on_rsp_qry_instrument(instrument_last);
    ASSERT_EQ(backend().position_query_requests.size(), position_baseline + 1)
        << "premise: the position query must be sent";
    const int position_request_id = backend().position_query_requests.back().request_id;
    ASSERT_GT(position_request_id, 0) << "premise: the position query must be sent";

    advance_clock(1100);
    OnRspQryInvestorPositionField position =
        position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, /*is_last=*/true);
    position.request_id = position_request_id;
    const size_t account_baseline = backend().trading_account_query_requests.size();
    session_->on_rsp_qry_investor_position(position);
    ASSERT_EQ(backend().position_detail_query_requests.size(), 1u)
        << "premise: the position detail query must be sent";
    advance_clock(1100);
    ASSERT_GE(deliver_empty_position_detail_last(), 0) << "detail query must be sent";
    ASSERT_EQ(backend().trading_account_query_requests.size(), account_baseline + 1)
        << "premise: the account query must be sent";
    const int account_request_id = backend().trading_account_query_requests.back().request_id;
    ASSERT_GT(account_request_id, 0) << "premise: the account query must be sent";

    advance_clock(1100);
    session_->on_rsp_qry_trading_account(
        trading_account_row(/*is_last=*/true, 100000.0, 85000.0, account_request_id));
    ASSERT_EQ(session_->state(), TdState::QueryingSettlement);
    ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
    const int settlement_info_request_id =
        backend().settlement_info_query_requests.back().request_id;
    ASSERT_GT(settlement_info_request_id, 0) << "premise: the settlement query must be in flight";

    session_->on_rsp_qry_settlement_info(
        settlement_statement_row("", settlement_info_request_id, /*is_last=*/true));
    ASSERT_EQ(session_->state(), TdState::Ready)
        << "premise: a successful settlement query must complete login";

    // (a) 返回 Ready 时 ORDER_REPORT 帧已经写出且 seq > 0（不额外调 flush_pending_..._for_test）。
    const auto login_frames = dztrader::test::read_frames(*reader_);
    std::optional<dztrader::OrderReport> order_frame;
    for (const auto& frame : login_frames) {
        const shm::FrameView view{frame.get()};
        if (view.type() == dztrader::FRAME_ORDER_REPORT) {
            order_frame = view.payload<dztrader::OrderReport>();
        }
    }
    ASSERT_TRUE(order_frame.has_value())
        << "kReplay must flush the replayed pending order before Ready";
    EXPECT_GT(order_frame->seq, 0u) << "the order frame must carry a real seq";

    // (b) flush 屏障已提交 DB orders 行，且 seq 与帧 seq 一致。
    const int64_t order_id = order_frame->order_id;
    const int64_t db_seq =
        scalar_int(std::format("SELECT seq FROM orders WHERE order_id={}", order_id));
    EXPECT_EQ(db_seq, static_cast<int64_t>(order_frame->seq))
        << "the persisted order row and the pushed frame must share the same seq";

    // (c) 登录末尾重推拿到的委托帧 seq == DB seq 且 > 0（旧实现为 0 / 无 DB 行）。
    session_->repush_last_records();
    const auto repush_frames = dztrader::test::read_frames(*reader_);
    std::optional<dztrader::OrderReport> repushed_order;
    for (const auto& frame : repush_frames) {
        const shm::FrameView view{frame.get()};
        if (view.type() == dztrader::FRAME_ORDER_REPORT) {
            repushed_order = view.payload<dztrader::OrderReport>();
        }
    }
    ASSERT_TRUE(repushed_order.has_value())
        << "repush_last_records must push the latest parent order after Ready";
    EXPECT_EQ(repushed_order->seq, order_frame->seq);
    EXPECT_EQ(static_cast<int64_t>(repushed_order->seq), db_seq);
    EXPECT_GT(repushed_order->seq, 0u);
}

TEST_F(TdPositionLifecycleTest, CrossDayNotifyThrowIsCaughtAndLogoutStillRequested) {
    // 跨日登出通知改走安全通知出口：notify_ 抛异常只记日志，不穿透两个回报 handler，
    // 且登出请求仍被置位（两 handler 各自触发一次，中间取走标志）。
    int notify_attempts = 0;
    auto throwing_harness = make_bare_harness(
        "acc_throw", [&notify_attempts](dztrader::NotifyLevel, const std::string&, bool) {
            ++notify_attempts;
            throw std::runtime_error("notify boom");
        });
    AccountSession& throwing = throwing_harness->session();
    throwing.set_trading_day(kDay);

    auto bad_order = order_row("IF2506", "000000000001", /*trading_day=*/"20261012");
    EXPECT_NO_THROW(throwing.on_rtn_order(bad_order))
        << "a throwing notify callback must not escape on_rtn_order";
    EXPECT_TRUE(throwing.take_cross_day_logout_request())
        << "the cross-day logout request must still be set by on_rtn_order";

    auto bad_trade = trade_row("IF2506", "T901");
    std::strcpy(bad_trade.trade.TradingDay, "20261012");
    EXPECT_NO_THROW(throwing.on_rtn_trade(bad_trade))
        << "a throwing notify callback must not escape on_rtn_trade";
    EXPECT_TRUE(throwing.take_cross_day_logout_request())
        << "the cross-day logout request must still be set by on_rtn_trade";
    EXPECT_EQ(notify_attempts, 2) << "both handlers must attempt the cross-day notification";
}

TEST_F(TdPositionLifecycleTest, OnRspErrorHandlerCatchesSettlementSendException) {
    // on_rsp_error 整个 handler 的异常边界：匹配在途资金查询错误会走 finalize_login ->
    // 结算单查询发送；假 CTP 库 `ReqQrySettlementInfo` 抛异常不得穿透到主循环。
    backend().instrument_query_return_code = 0;
    backend().position_query_return_code = 0;
    backend().trading_account_query_return_code = 0;

    session_->advance_login_chain_for_test(TdState::LoadingInstruments);
    const int instrument_request_id = request_instrument_query_and_take_id();
    ASSERT_GT(instrument_request_id, 0) << "premise: the instrument query must be sent";

    CThostFtdcRspInfoField ok_info{};
    ok_info.ErrorID = 0;
    advance_clock(1100);
    OnRspQryInstrumentField instrument_last =
        instrument_row("IF2506", "CFFEX", THOST_FTDC_PC_Futures, instrument_request_id);
    instrument_last.is_last = true;
    instrument_last.rsp_info = ok_info;
    const size_t position_baseline = backend().position_query_requests.size();
    session_->on_rsp_qry_instrument(instrument_last);
    ASSERT_EQ(backend().position_query_requests.size(), position_baseline + 1)
        << "premise: the position query must be sent";
    const int position_request_id = backend().position_query_requests.back().request_id;
    ASSERT_GT(position_request_id, 0) << "premise: the position query must be sent";

    advance_clock(1100);
    OnRspQryInvestorPositionField position =
        position_row("IF2506", 2, 1, 2.0 * 300.0 * 3900.0, /*is_last=*/true);
    position.request_id = position_request_id;
    const size_t account_baseline = backend().trading_account_query_requests.size();
    session_->on_rsp_qry_investor_position(position);
    ASSERT_EQ(backend().position_detail_query_requests.size(), 1u)
        << "premise: the position detail query must be sent";
    advance_clock(1100);
    ASSERT_GE(deliver_empty_position_detail_last(), 0) << "detail query must be sent";
    ASSERT_EQ(backend().trading_account_query_requests.size(), account_baseline + 1)
        << "premise: the account query must be sent";
    const int account_request_id = backend().trading_account_query_requests.back().request_id;
    ASSERT_GT(account_request_id, 0) << "premise: the account query must be sent";

    advance_clock(1100);
    // 结算单查询发送经假 CTP 库抛异常（请求在抛前已被记录）。
    backend().settlement_info_query_throw = true;
    const size_t settlement_baseline = backend().settlement_info_query_requests.size();
    OnTdRspErrorField error{};
    CThostFtdcRspInfoField info{};
    info.ErrorID = 31;
    std::strcpy(info.ErrorMsg, "CTP:query failed");
    error.rsp_info = info;
    error.request_id = account_request_id;
    EXPECT_NO_THROW(session_->on_rsp_error(error))
        << "an exception inside on_rsp_error must not escape the handler";
    EXPECT_EQ(backend().settlement_info_query_requests.size(), settlement_baseline + 1)
        << "premise: routing the account query error must finalize login and send the "
           "settlement query before throwing";
}

}  // namespace
}  // namespace dztrader::ctp
