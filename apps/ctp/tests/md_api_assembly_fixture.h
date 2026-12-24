#ifndef DZTRADER_CTP_TESTS_MD_API_ASSEMBLY_FIXTURE_H_
#define DZTRADER_CTP_TESTS_MD_API_ASSEMBLY_FIXTURE_H_

// dzmd_ctp 装配场景测试共享夹具（#1129 / ADR 0085 Amend）。
//
// 与 TD 侧 `td_api_assembly_fixture.h` 同型：走**生产装配路径**——真实 `MdApi` 构造 /
// `set_external_shutdown_flag` / `run` / 析构、真实事件通道帧（`REQUEST_MD_CONNECT` /
// `REQUEST_MD_DISCONNECT` / `REQUEST_MD_SUBSCRIBE` / `QUERY_MD_SUBSCRIPTIONS` /
// `QUERY_FULL_SNAPSHOT` / `SHUTDOWN`）、链路期假 MD 库的静态工厂（空工厂路径）或注入
// 工厂，以及真实 `MdSpi → 事件队列 → MdApi` 分发链；不为 `MdApi` 增加测试专用入口
// （仅保留已确认的 `set_connect_timeout_for_test` / `set_login_timeout_for_test` 缩时缝）。
//
// 为什么单独成头（unit-test-standard §5.4）：`md_login_chain_test` /
// `md_subscription_test` / `md_gateway_lifecycle_test` 共用同一份临时 home / SHM 通道 /
// `MdApi` 装配、帧断言与回调泵；各写一份会在通道注册、清理顺序或泵口径上漂移。
//
// 边界：
// - 仅测试侧；本夹具不新增 `MdApi` / `MdSpi` 入口（缩时缝已获确认）。
// - `MdApi::run()` 是阻塞入口，测试用独立线程驱动；TearDown 以 `set_external_shutdown_flag`
//   + 唤醒信号量兜底回收线程。
// - 时间相关等待全部是「有界条件等待 + 信号量唤醒」，不使用 `sleep_for` 作同步。
// - 通道名 / reader 名 / 信号量名按进程唯一后缀派生（ctest -j 并发进程互不冲突），
//   TearDown 清理全部 SHM 目录与内核命名对象。

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/core_struct.h>
#include <dztrader/platform/frame_codec.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/named_semaphore.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>
#include <dztrader/struct.h>

#include "common/ctp_events.h"
#include "fake_ctp/fake_md_api.h"
#include "fake_ctp/fake_md_backend.h"
#include "md/md_api.h"
#include "shm_frame_reader.h"
#include "test_temp_dir.h"
#include "test_util.h"

namespace dztrader::ctp::test {

/// 把假 MD 测试后端生成的一条柜台侧回调按 CTP SPI 虚方法交给真实 `MdSpi`。
/// optional 字段为空时传 `nullptr`（与 CTP 真实回调的缺省口径一致）。
inline void deliver_fake_md_callback_to_spi(CThostFtdcMdSpi& spi, const FakeMdCallback& callback) {
    CThostFtdcRspInfoField rsp_info{};
    CThostFtdcRspInfoField* rsp_info_ptr = nullptr;
    if (callback.rsp_info.has_value()) {
        rsp_info = *callback.rsp_info;
        rsp_info_ptr = &rsp_info;
    }
    switch (callback.kind) {
        case FakeMdCallbackKind::kFrontConnected:
            spi.OnFrontConnected();
            return;
        case FakeMdCallbackKind::kFrontDisconnected:
            spi.OnFrontDisconnected(callback.disconnect_reason);
            return;
        case FakeMdCallbackKind::kHeartBeatWarning:
            spi.OnHeartBeatWarning(callback.time_lapse);
            return;
        case FakeMdCallbackKind::kRspUserLogin: {
            CThostFtdcRspUserLoginField field{};
            CThostFtdcRspUserLoginField* ptr = nullptr;
            if (callback.rsp_user_login.has_value()) {
                field = *callback.rsp_user_login;
                ptr = &field;
            }
            spi.OnRspUserLogin(ptr, rsp_info_ptr, callback.request_id, callback.is_last);
            return;
        }
        case FakeMdCallbackKind::kRspUserLogout: {
            CThostFtdcUserLogoutField field{};
            CThostFtdcUserLogoutField* ptr = nullptr;
            if (callback.user_logout.has_value()) {
                field = *callback.user_logout;
                ptr = &field;
            }
            spi.OnRspUserLogout(ptr, rsp_info_ptr, callback.request_id, callback.is_last);
            return;
        }
        case FakeMdCallbackKind::kRspError:
            spi.OnRspError(rsp_info_ptr, callback.request_id, callback.is_last);
            return;
        case FakeMdCallbackKind::kRspSubMarketData: {
            CThostFtdcSpecificInstrumentField field{};
            CThostFtdcSpecificInstrumentField* ptr = nullptr;
            if (callback.specific_instrument.has_value()) {
                field = *callback.specific_instrument;
                ptr = &field;
            }
            spi.OnRspSubMarketData(ptr, rsp_info_ptr, callback.request_id, callback.is_last);
            return;
        }
        case FakeMdCallbackKind::kRspUnSubMarketData: {
            CThostFtdcSpecificInstrumentField field{};
            CThostFtdcSpecificInstrumentField* ptr = nullptr;
            if (callback.specific_instrument.has_value()) {
                field = *callback.specific_instrument;
                ptr = &field;
            }
            spi.OnRspUnSubMarketData(ptr, rsp_info_ptr, callback.request_id, callback.is_last);
            return;
        }
        case FakeMdCallbackKind::kRtnDepthMarketData: {
            CThostFtdcDepthMarketDataField field{};
            CThostFtdcDepthMarketDataField* ptr = nullptr;
            if (callback.depth_market_data.has_value()) {
                field = *callback.depth_market_data;
                ptr = &field;
            }
            spi.OnRtnDepthMarketData(ptr);
            return;
        }
    }
}

/// dzmd_ctp 装配场景共享夹具（#1129）。
class MdApiAssemblyFixture : public ::testing::Test {
protected:
    static constexpr const char* kGatewayNamePrefix = "dzmd_ctp";
    static constexpr const char* kBrokerName = "simnow";
    static constexpr const char* kBrokerId = "9999";
    static constexpr const char* kAccountId = "acc1";
    static constexpr const char* kPassword = "secret";
    static constexpr const char* kFrontendAddress = "127.0.0.1:41213";

    /// 测试 `dzmd_ctp.json` 的 `md` section 可变量（默认值 = 常态形态）。
    struct MdConfigSeed {
        std::string broker_name = kBrokerName;
        std::string broker_id = kBrokerId;
        std::string account_id = kAccountId;
        std::string password = kPassword;
        std::string frontend_address = kFrontendAddress;
        bool frontend_enabled = true;
        int subscribe_batch_size = 2;
        int subscribe_batch_delay_ms = 0;
        int sub_check_interval_ms = 500;
        int sub_max_retry = 1;
    };

    /// 有界拷贝 CTP 固定宽度字段（测试侧构造回调载荷用）。
    template <std::size_t N>
    static void set_ctp_text(char (&dst)[N], const std::string& value) {
        const std::size_t count = std::min(value.size(), N - 1);
        std::memcpy(dst, value.data(), count);
        dst[count] = '\0';
    }

    /// 构造 CTP 错误响应字段（空消息写入固定兜底文本，避免字段为空）。
    static CThostFtdcRspInfoField make_rsp_info(int error_id, const std::string& message = {}) {
        CThostFtdcRspInfoField info{};
        info.ErrorID = error_id;
        if (!message.empty()) {
            set_ctp_text(info.ErrorMsg, message);
        }
        return info;
    }

    MdConfigSeed seed_;

    std::filesystem::path dir_;
    std::filesystem::path shm_dir_;
    std::filesystem::path flow_dir_;
    std::filesystem::path configs_dir_;
    std::filesystem::path cfg_path_;

    std::string gateway_name_;
    std::string event_channel_name_;
    std::string reader_name_;
    std::string observer_name_;
    std::string md_reader_name_;

    std::shared_ptr<shm::ChannelMeta> event_meta_;
    std::shared_ptr<shm::ChannelMeta> md_meta_;
    std::unique_ptr<shm::NamedSemaphore> event_sem_;
    std::unique_ptr<shm::NamedSemaphore> observer_sem_;
    SpscQueuePtr queue_;
    std::unique_ptr<shm::MultiWriter> event_writer_;
    std::optional<shm::Reader> observer_reader_;
    std::optional<shm::Reader> md_reader_;

    FakeMdBackend backend_;
    FakeMdBackend* active_backend_ = &backend_;
    std::unique_ptr<MdApi> api_;
    std::thread run_thread_;
    std::atomic<bool> shutdown_flag_{false};
    std::atomic<bool> run_exception_{false};
    std::atomic<int> factory_calls_{0};
    std::atomic<std::int64_t> clock_ms_{0};

    std::vector<std::unique_ptr<std::byte[]>> frames_;

    FakeMdBackend& backend() { return *active_backend_; }
    const FakeMdBackend& backend() const { return *active_backend_; }
    MdApi& api() { return *api_; }
    const std::string& gateway_name() const { return gateway_name_; }

    /// 写入临时 `dzmd_ctp.json`（`md` + `log` + `auto_login` sections；关闭 `auto_login`
    /// 防真实墙钟命中内置排程；`shm` 缺省走 `MdShmConfig` 默认，不发维护定时器干扰用例）。
    void write_config() {
        std::filesystem::create_directories(configs_dir_);
        const nlohmann::json cfg = {
            {"md",
             {
                 {"brokers", nlohmann::json::array({{
                                 {"name", seed_.broker_name},
                                 {"broker_id", seed_.broker_id},
                                 {"account_id", seed_.account_id},
                                 {"password", seed_.password},
                                 {"product_info", ""},
                                 {"frontends", nlohmann::json::array({{
                                                   {"address", seed_.frontend_address},
                                                   {"label", "fake"},
                                                   {"enabled", seed_.frontend_enabled},
                                               }})},
                             }})},
                 {"current_broker_name", seed_.broker_name},
                 {"subscribe_batch_size", seed_.subscribe_batch_size},
                 {"subscribe_batch_delay_ms", seed_.subscribe_batch_delay_ms},
                 {"sub_check_interval_ms", seed_.sub_check_interval_ms},
                 {"sub_max_retry", seed_.sub_max_retry},
             }},
            {"log", {{"level", "debug"}, {"flush_on", "info"}}},
            {"auto_login", {{"enabled", false}, {"schedules", nlohmann::json::array()}}},
        };
        std::ofstream ofs(cfg_path_, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(ofs.good());
        ofs << cfg.dump(2);
    }

    void SetUp() override {
        factory_backend().reset();
        reset_factory_api_version();
        factory_calls_.store(0);
        clock_ms_.store(0);
        shutdown_flag_.store(false);
        run_exception_.store(false);

        dir_ = dztrader::test::unique_temp_dir("dz_md_api_assembly_test");
        shm_dir_ = dir_ / "shm";
        flow_dir_ = dir_ / "flow";
        configs_dir_ = dir_ / "configs";
        cfg_path_ = configs_dir_ / "dzmd_ctp.json";
        std::filesystem::create_directories(shm_dir_);
        std::filesystem::create_directories(flow_dir_);
        std::filesystem::create_directories(configs_dir_);

        gateway_name_ = dztrader::shm::test::unique_channel_name(kGatewayNamePrefix);
        event_channel_name_ = dztrader::shm::test::unique_channel_name("dz_md_event");
        reader_name_ = dztrader::shm::test::unique_channel_name("dz_md_reader");
        observer_name_ = dztrader::shm::test::unique_channel_name("dz_md_observer");
        md_reader_name_ = dztrader::shm::test::unique_channel_name("dz_md_tick_reader");

        const shm::ChannelConfig event_cfg{.channel_name = event_channel_name_,
                                           .shm_dir = shm_dir_,
                                           .meta_file_size = 4 * 1024 * 1024,
                                           .page_size = 1 * 1024 * 1024,
                                           .lock_memory = false,
                                           .prefetch_memory = false};
        event_meta_ =
            std::make_shared<shm::ChannelMeta>(shm::ChannelMeta::open_or_create(event_cfg));
        ASSERT_TRUE(event_meta_->add_reader(reader_name_, 0));
        ASSERT_TRUE(event_meta_->add_reader(observer_name_, 0));

        event_sem_ = std::make_unique<shm::NamedSemaphore>(reader_name_);
        observer_sem_ = std::make_unique<shm::NamedSemaphore>(observer_name_);
        queue_ = std::make_shared<SpscQueue>(event_sem_.get(), 4096);
        event_writer_ = std::make_unique<shm::MultiWriter>(shm::MultiWriter::create(
            event_meta_, "md_asm_writer_" + dztrader::test::unique_suffix()));
        // Reader 从创建时刻的写位置起读：必须在任何写帧（包括 MdApi 启动快照）之前建好。
        observer_reader_.emplace(shm::Reader::create(event_meta_, observer_name_));

        const shm::ChannelConfig md_cfg{.channel_name = gateway_name_,
                                        .shm_dir = shm_dir_,
                                        .meta_file_size = 4 * 1024 * 1024,
                                        .page_size = 1 * 1024 * 1024,
                                        .lock_memory = false,
                                        .prefetch_memory = false};
        md_meta_ = std::make_shared<shm::ChannelMeta>(shm::ChannelMeta::open_or_create(md_cfg));
        md_reader_.emplace(shm::Reader::create(md_meta_, md_reader_name_));

        backend_.set_clock([this] { return clock_ms_.load(std::memory_order_relaxed); });
    }

    void TearDown() override {
        stop_run_thread();
        api_.reset();
        observer_reader_.reset();
        md_reader_.reset();
        event_writer_.reset();
        queue_.reset();
        observer_sem_.reset();
        event_sem_.reset();
        event_meta_.reset();
        md_meta_.reset();
        if (!event_channel_name_.empty()) {
            dztrader::shm::test::cleanup_channel(event_channel_name_, shm_dir_,
                                                 {reader_name_, observer_name_});
        }
        if (!gateway_name_.empty()) {
            dztrader::shm::test::cleanup_channel(gateway_name_, shm_dir_);
        }
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
        reset_factory_api_version();
        factory_backend().reset();
    }

    // === 启动 / 工厂缝 ===

    /// 注入工厂（每个测试独立 `FakeMdBackend`）构造并启动真实 `MdApi::run()` 线程。
    void start_gateway() {
        MdApi::MdApiFactory factory = [this]() -> CThostFtdcMdApi* {
            factory_calls_.fetch_add(1, std::memory_order_relaxed);
            return new FakeMdApi(backend_);
        };
        start_gateway_impl(std::move(factory), &backend_);
    }

    /// 空工厂路径：`MdApi::connect()` 走静态 `CThostFtdcMdApi::CreateFtdcMdApi`（链到假 CTP 库，
    /// 绑定进程级 `factory_backend()`）。
    void start_gateway_without_factory() {
        factory_backend().reset();
        start_gateway_impl(MdApi::MdApiFactory{}, &factory_backend());
    }

    /// 自定义工厂（用于返回 `nullptr` 的失败路径用例）；`assertions_backend` 为断言的记录源。
    void start_gateway_with_factory(MdApi::MdApiFactory factory,
                                    FakeMdBackend* assertions_backend = nullptr) {
        start_gateway_impl(std::move(factory),
                           assertions_backend != nullptr ? assertions_backend : &backend_);
    }

    void start_gateway_impl(MdApi::MdApiFactory factory, FakeMdBackend* assertions_backend) {
        active_backend_ = assertions_backend;
        write_config();
        api_ = std::make_unique<MdApi>(gateway_name_, shm_dir_, event_meta_, queue_, flow_dir_,
                                       reader_name_, cfg_path_, std::move(factory));
        api_->set_external_shutdown_flag(&shutdown_flag_);
        run_thread_ = std::thread([this] {
            try {
                api_->run();
            } catch (...) {
                run_exception_.store(true, std::memory_order_relaxed);
            }
        });
    }

    void stop_run_thread() {
        if (!run_thread_.joinable()) {
            return;
        }
        shutdown_flag_.store(true, std::memory_order_relaxed);
        if (event_sem_ != nullptr) {
            event_sem_->notify();
        }
        run_thread_.join();
    }

    void shutdown_via_frame_and_join() {
        ASSERT_NE(api_, nullptr);
        ASSERT_TRUE(write_shutdown());
        if (run_thread_.joinable()) {
            run_thread_.join();
        }
        EXPECT_FALSE(run_exception_.load(std::memory_order_relaxed))
            << "MdApi::run() threw an exception; see test log";
    }

    int factory_calls() const { return factory_calls_.load(std::memory_order_relaxed); }

    // === 事件通道写帧（真实帧，经 platform::write_*）===

    void refresh_event_subscribers() {
        if (event_writer_ != nullptr) {
            (void)event_writer_->refresh_subscribers();
        }
    }

    bool write_request_md_connect() {
        refresh_event_subscribers();
        return platform::write_ext_inst_raw(*event_writer_, DZ_FRAME_REQUEST_MD_CONNECT,
                                            gateway_name_);
    }

    bool write_request_md_disconnect() {
        refresh_event_subscribers();
        return platform::write_ext_inst_raw(*event_writer_, DZ_FRAME_REQUEST_MD_DISCONNECT,
                                            gateway_name_);
    }

    bool write_subscribe_req(const SubscribeReq& req) {
        refresh_event_subscribers();
        return platform::write_ext_inst_json_obj(*event_writer_, DZ_FRAME_REQUEST_MD_SUBSCRIBE,
                                                 gateway_name_, nlohmann::json(req));
    }

    bool write_query_md_subscriptions(const nlohmann::json& query) {
        refresh_event_subscribers();
        return platform::write_ext_inst_json_obj(*event_writer_, DZ_FRAME_QUERY_MD_SUBSCRIPTIONS,
                                                 gateway_name_, query);
    }

    bool write_query_full_snapshot() {
        refresh_event_subscribers();
        return platform::write_ext_raw(*event_writer_, DZ_FRAME_QUERY_FULL_SNAPSHOT);
    }

    bool write_shutdown() {
        refresh_event_subscribers();
        return platform::write_ext_inst_raw(*event_writer_, DZ_FRAME_SHUTDOWN, gateway_name_);
    }

    // === 后端快照 / 控制访问（加锁，跨线程安全）===

    std::vector<FakeMdUserLoginRequest> login_requests() {
        auto guard = backend().lock();
        return backend().user_login_requests;
    }

    std::vector<FakeMdSubscribeRequest> subscribe_requests() {
        auto guard = backend().lock();
        return backend().subscribe_requests;
    }

    std::vector<FakeMdUnSubscribeRequest> unsubscribe_requests() {
        auto guard = backend().lock();
        return backend().unsubscribe_requests;
    }

    bool init_called() {
        auto guard = backend().lock();
        return backend().init_called;
    }

    bool released() {
        auto guard = backend().lock();
        return backend().released;
    }

    CThostFtdcMdSpi* registered_spi() {
        auto guard = backend().lock();
        return backend().registered_spi;
    }

    std::vector<std::string> registered_fronts() {
        auto guard = backend().lock();
        return backend().registered_fronts;
    }

    std::size_t pending_callback_count() const { return backend().pending_callback_count(); }

    bool static_factory_backend_init_called() {
        auto guard = factory_backend().lock();
        return factory_backend().init_called;
    }

    // === 虚拟时钟 / 回调泵 ===

    std::int64_t now_ms() const { return clock_ms_.load(std::memory_order_relaxed); }
    void advance_clock_ms(std::int64_t delta) {
        clock_ms_.fetch_add(delta, std::memory_order_relaxed);
    }

    std::size_t deliver_pending_callbacks(int max_callbacks = 4096) {
        CThostFtdcMdSpi* spi = registered_spi();
        if (spi == nullptr) {
            return 0;
        }
        std::size_t delivered = 0;
        while (delivered < static_cast<std::size_t>(max_callbacks)) {
            auto callback = backend().take_next_callback(now_ms());
            if (!callback.has_value()) {
                break;
            }
            deliver_fake_md_callback_to_spi(*spi, *callback);
            ++delivered;
        }
        return delivered;
    }

    /// 把虚拟时钟推进到最早到期回调的时刻并交付一条回调给已注册 `CThostFtdcMdSpi`。
    bool pump_one() {
        const auto due = backend().next_callback_due_ms();
        if (!due.has_value()) {
            return false;
        }
        if (*due > now_ms()) {
            clock_ms_.store(*due, std::memory_order_relaxed);
        }
        CThostFtdcMdSpi* spi = registered_spi();
        if (spi == nullptr) {
            return false;
        }
        auto callback = backend().take_next_callback(now_ms());
        if (!callback.has_value()) {
            return false;
        }
        deliver_fake_md_callback_to_spi(*spi, *callback);
        return true;
    }

    std::size_t pump_all(int max_steps = 4096) {
        std::size_t delivered = 0;
        while (delivered < static_cast<std::size_t>(max_steps) && pump_one()) {
            ++delivered;
        }
        return delivered;
    }

    template <typename Predicate>
    bool pump_until(Predicate&& predicate, int max_steps = 4096) {
        for (int step = 0; step < max_steps; ++step) {
            if (predicate()) {
                return true;
            }
            if (!pump_one()) {
                return predicate();
            }
        }
        return predicate();
    }

    /// 有界条件等待：每轮先 `drain_frames()` 再判谓词；未成立时在观察者信号量上有界等待
    /// 到新帧（最多 `min(剩余预算, 5ms)`，无 `sleep_for`）。返回最终谓词结果。
    template <typename Predicate>
    bool wait_until(Predicate&& predicate,
                    std::chrono::milliseconds timeout = std::chrono::seconds(20)) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;) {
            drain_frames();
            if (predicate()) {
                return true;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return false;
            }
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            const auto slice =
                static_cast<uint32_t>(remaining < 5 ? (remaining > 0 ? remaining : 1) : 5);
            observer_sem_->wait_for(slice);
        }
    }

    /// 推进「回调泵 + 帧等待」直到谓词成立：每轮先判谓词，再交付当前可交付回调并收帧，
    /// 仍未成立时在观察者信号量上有界等待（不 sleep）。
    template <typename Predicate>
    bool drive_until(Predicate&& predicate,
                     std::chrono::milliseconds timeout = std::chrono::seconds(20)) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;) {
            if (predicate()) {
                return true;
            }
            drain_frames();
            if (predicate()) {
                return true;
            }
            while (!predicate() && pump_one()) {
                drain_frames();
            }
            if (predicate()) {
                return true;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return false;
            }
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            const auto slice =
                static_cast<uint32_t>(remaining < 5 ? (remaining > 0 ? remaining : 1) : 5);
            observer_sem_->wait_for(slice);
        }
    }

    /// 启动连接（真实 `REQUEST_MD_CONNECT` 帧）并等待假 API 完成 RegisterSpi / Init。
    bool connect_and_wait_api_ready(std::chrono::milliseconds timeout = std::chrono::seconds(20)) {
        if (!write_request_md_connect()) {
            return false;
        }
        return wait_until([this] { return init_called() && registered_spi() != nullptr; }, timeout);
    }

    /// 注入 `OnFrontConnected` 并驱动到 `ReqUserLogin` 已记录（登录响应待泵而未交付）。
    bool inject_front_connected_and_wait_login_request(
        std::chrono::milliseconds timeout = std::chrono::seconds(20)) {
        backend().inject_front_connected();
        return drive_until([this] { return login_requests().size() == 1; }, timeout);
    }

    /// 便捷流程：`REQUEST_MD_CONNECT` → 注入 `OnFrontConnected` → 泵登录成功响应 → 等待
    /// `RTN_PROGRESS.current == max`（LoggedIn）。失败时返回 false。
    bool connect_and_login_success(std::chrono::milliseconds timeout = std::chrono::seconds(20)) {
        if (!connect_and_wait_api_ready(timeout)) {
            return false;
        }
        if (!inject_front_connected_and_wait_login_request(timeout)) {
            return false;
        }
        pump_all();
        return wait_until([this] { return is_logged_in(); }, timeout);
    }

    // === 帧收集 / 断言（均先 drain）===

    void drain_frames() {
        if (!observer_reader_.has_value()) {
            return;
        }
        auto fresh = dztrader::test::read_frames(*observer_reader_);
        for (auto& frame : fresh) {
            frames_.push_back(std::move(frame));
        }
    }

    std::size_t count_frames(DzFrameType type) {
        drain_frames();
        std::size_t count = 0;
        for (const auto& frame : frames_) {
            if (shm::FrameView{frame.get()}.type() == type) {
                ++count;
            }
        }
        return count;
    }

    bool has_ext_inst_frame(DzFrameType type, const std::string& instance_id) {
        drain_frames();
        for (const auto& frame : frames_) {
            const shm::FrameView view{frame.get()};
            if (view.type() == type && instance_id == view.ext_inst_id()) {
                return true;
            }
        }
        return false;
    }

    std::vector<nlohmann::json> ext_inst_json_frames(DzFrameType type) {
        drain_frames();
        std::vector<nlohmann::json> out;
        for (const auto& frame : frames_) {
            const shm::FrameView view{frame.get()};
            if (view.type() != type || gateway_name_ != view.ext_inst_id()) {
                continue;
            }
            const auto* data = view.ext_inst_payload();
            const auto size = view.ext_inst_payload_size();
            try {
                out.push_back(nlohmann::json::parse(reinterpret_cast<const char*>(data),
                                                    reinterpret_cast<const char*>(data) + size));
            } catch (...) {
                // 非 JSON ext-inst 帧不匹配本 helper 的用途；跳过不掩盖其它帧。
            }
        }
        return out;
    }

    std::vector<nlohmann::json> notify_ui_frames() {
        drain_frames();
        std::vector<nlohmann::json> out;
        for (const auto& frame : frames_) {
            const shm::FrameView view{frame.get()};
            if (view.type() != DZ_FRAME_NOTIFY_UI) {
                continue;
            }
            const auto* data = view.ext_payload();
            const auto size = view.ext_payload_size();
            try {
                out.push_back(nlohmann::json::parse(reinterpret_cast<const char*>(data),
                                                    reinterpret_cast<const char*>(data) + size));
            } catch (...) {
                // 同上：跳过无法解析的帧。
            }
        }
        return out;
    }

    /// 已收到的 `NOTIFY_UI` 帧中是否存在 level / message 子串 / popup 全部匹配的通知。
    bool has_notification(const std::string& level, const std::string& substring, bool popup) {
        for (const auto& n : notify_ui_frames()) {
            if (n.value("level", std::string{}) == level &&
                n.value("message", std::string{}).find(substring) != std::string::npos &&
                n.value("popup", false) == popup) {
                return true;
            }
        }
        return false;
    }

    /// 最新一条指定 ext-inst JSON 帧；无则 null。
    nlohmann::json latest_ext_inst_json(DzFrameType type) {
        auto list = ext_inst_json_frames(type);
        if (list.empty()) {
            return nlohmann::json();
        }
        return std::move(list.back());
    }

    nlohmann::json latest_md_status() { return latest_ext_inst_json(DZ_FRAME_RTN_MD_STATUS); }
    nlohmann::json latest_progress() { return latest_ext_inst_json(DZ_FRAME_RTN_PROGRESS); }

    bool is_logged_in() {
        const auto progress = latest_progress();
        return progress.is_object() && progress.value("max", 0) > 0 &&
               progress.value("current", -1) == progress.value("max", -2);
    }

    bool is_idle() {
        const auto progress = latest_progress();
        return progress.is_object() && progress.value("current", -1) == 0;
    }

    /// 读取 md 通道新写入的 `DZ_FRAME_TICK`（不依赖事件通道）。
    std::vector<DzTick> read_tick_frames() {
        std::vector<DzTick> ticks;
        if (!md_reader_.has_value()) {
            return ticks;
        }
        auto raw = dztrader::test::read_frames(*md_reader_);
        for (const auto& frame : raw) {
            const shm::FrameView view{frame.get()};
            if (view.type() == DZ_FRAME_TICK) {
                ticks.push_back(view.payload<DzTick>());
            }
        }
        return ticks;
    }
};

}  // namespace dztrader::ctp::test

#endif  // DZTRADER_CTP_TESTS_MD_API_ASSEMBLY_FIXTURE_H_
