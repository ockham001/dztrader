#ifndef DZTRADER_CTP_TESTS_TD_API_ASSEMBLY_FIXTURE_H_
#define DZTRADER_CTP_TESTS_TD_API_ASSEMBLY_FIXTURE_H_

// TdApi 装配 / L3 专项共享夹具（#911）。
//
// 与 `TestHarness`（td_test_harness.h）的分工：常规场景用例经构造工厂注入假 API，并把
// 测试后端回调直接喂给 `AccountSession::on_*`；本夹具走**生产装配路径**——真实 `TdApi`
// 公开入口（构造 / `set_configs` / `set_external_shutdown_flag` / `run` / 析构）、真实
// 事件通道帧（`dztrader::FRAME_TD_CONNECT` / `dztrader::FRAME_TD_DISCONNECT` /
// `dztrader::FRAME_TD_ORDER_REQ` / `dztrader::FRAME_SHUTDOWN`）、链路期假 CTP
// 库的静态工厂（`CreateFtdcTraderApi` / `GetApiVersion`）以及真实 `TdSpi → 事件队列 → TdApi`
// 分发链。生产 `open()` / `disconnect()` 因此被间接覆盖，`TdApi` 不新增任何测试专用方法。
//
// 为什么单独成头（unit-test-standard §5.2/§5.4）：`td_api_assembly_test`（装配用例）与
// `td_l3_concurrency_test`（L3 真实回调线程/队列并发与延迟乱序专项）共用同一份临时
// home / SHM 通道 / 真实 `TdApi` 装配、帧断言与真实 SPI 回调交付助手；各写一份会在
// 通道注册、关机顺序或帧解码口径上漂移。
//
// 边界：
// - 仅测试侧；不修改 `TdApi` / `AccountSession` / `TdSpi` 公开接口。
// - `TdApi::run()` 是阻塞入口，测试用独立线程驱动，正常路径经真实 `dztrader::FRAME_SHUTDOWN`
//   帧退出；TearDown 以 `set_external_shutdown_flag` + 唤醒信号量兜底回收线程（仍只走
//   公开入口）。
// - 时间相关等待全部是「有界条件等待 + 事件通道信号量唤醒」，不使用 `sleep_for` 作同步；
//   L3 用例的并发线程只出现在 `td_l3_concurrency_test.cpp`。

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <dztrader/core/core_struct.h>
#include <dztrader/core/path.h>
#include <dztrader/marketstore/market_db.h>
#include <dztrader/platform/frame_codec.h>
#include <dztrader/platform/td_account_ops.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/named_semaphore.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>
#include <dztrader/structs.h>
#include <dztrader/tdstore/trade_db.h>

#include "fake_ctp/fake_ctp_backend.h"
#include "fake_ctp/fake_trader_api.h"
#include "scoped_home.h"
#include "shm_frame_reader.h"
#include "td/td_api.h"
#include "td/td_events.h"
#include "td_config_fixture.h"
#include "test_temp_dir.h"
#include "test_util.h"

namespace dztrader::ctp::test {

/// 把测试后端生成的一条柜台侧回调按 CTP SPI 虚方法交给真实 `TdSpi`（#911）。
///
/// 与 `TestHarness::dispatch`（→ `AccountSession::on_*`）刻意分开：装配/L3 用例必须经过
/// 真实 `TdSpi → 事件队列 → TdApi` 公开边界，因此这里调用的是 `CThostFtdcTraderSpi` 的
/// 虚方法；`FakeCallback` 的 optional 字段为空时传 `nullptr`（与 CTP 真实回调的缺省口径
/// 一致，`TdSpi` 侧同样做空指针防御）。
void deliver_fake_callback_to_spi(CThostFtdcTraderSpi& spi, const FakeCallback& callback);

/// 一条与报单请求同源的实时委托回报（字段回显 `input`，用于真实 `TdSpi::OnRtnOrder`）。
CThostFtdcOrderField make_rtn_order_for_input(const CThostFtdcInputOrderField& input,
                                              char order_status,
                                              int32_t volume_traded,
                                              const char* order_sys_id,
                                              const std::string& trading_day = "20261009",
                                              const char* update_time = "09:30:45");

/// 一条与报单请求同源的实时成交回报（字段回显 `input`，用于真实 `TdSpi::OnRtnTrade`）。
CThostFtdcTradeField make_rtn_trade_for_input(const CThostFtdcInputOrderField& input,
                                              const char* trade_id,
                                              int32_t volume,
                                              double price,
                                              const std::string& trading_day = "20261009",
                                              const char* trade_time = "10:00:00");

/// 一条与本地请求无关的实时委托回报（外部单；OrderRef 未被本地映射命中）。
CThostFtdcOrderField make_external_rtn_order(const char* order_ref,
                                             const char* order_sys_id,
                                             char order_status,
                                             int32_t volume,
                                             int32_t volume_traded,
                                             const std::string& trading_day = "20261009",
                                             const char* update_time = "09:30:45");

/// 一条合法的限价开多单（IF2506 / 3900，account=acc1，strategy=strat1）。
dztrader::OrderReq make_order_req(dztrader::OrderId order_id, int32_t volume = 1);

/// 真实 `TdApi` 装配夹具（#911）：临时 `DZTRADER_HOME` + 临时通道/信号量 + 真 `TdApi`
/// 与 `run()` 线程；所有帧走真实 SHM 事件通道（`platform::write_*`），生产 `open()` /
/// `disconnect()` 由真实 `dztrader::FRAME_TD_CONNECT` / `dztrader::FRAME_TD_DISCONNECT` 帧驱动。
class TdApiAssemblyFixture : public ::testing::Test {
protected:
    static constexpr const char* kAccountId = "acc1";
    static constexpr const char* kBrokerId = "9999";
    static constexpr const char* kGatewayName = "dztd_ctp";
    static constexpr const char* kTradingDayText = "20261009";
    static constexpr const char* kFrontendAddress = "tcp://127.0.0.1:41205";
    static constexpr const char* kApiVersion = "6.7.13-assembly";

    void SetUp() override;
    void TearDown() override;

    [[nodiscard]] TdApi& api() { return *api_; }
    [[nodiscard]] FakeCtpBackend& backend() { return factory_backend(); }
    [[nodiscard]] const FakeCtpBackend& backend() const { return factory_backend(); }
    /// 真实 `TdSpi*`（生产 `open()` 经假 API `RegisterSpi` 登记；断开后为 nullptr）。
    /// 加后端锁读取（#911：`TdApi::run()` 工作线程可能同时写控制面记录）。
    [[nodiscard]] CThostFtdcTraderSpi* spi() {
        auto guard = backend().lock();
        return backend().registered_spi;
    }
    [[nodiscard]] const std::string& trade_db_path() const noexcept { return trade_db_path_; }
    [[nodiscard]] const std::filesystem::path& home() const { return home_->home(); }

    /// 读出自上次以来事件通道上的全部帧并追加到 `frames_`（供断言重复扫描）。
    void drain_frames();

    /// 写入真实事件通道帧（均经 `platform::write_*`，写后唤醒订阅者）。
    bool write_connect_frame(const std::string& account_id = kAccountId);
    bool write_disconnect_frame(const std::string& account_id = kAccountId);
    bool write_shutdown_frame();
    bool write_order_req(const dztrader::OrderReq& req);
    /// 写真实 `dztrader::FRAME_TD_PASSWORD_UPDATE_REQ` JSON ext 帧（无 instance_id，契约
    /// td-account-ops）。
    bool write_password_update_req(const platform::PasswordUpdateReq& req);
    /// 写真实 `dztrader::FRAME_TD_TRANSFER_REQ` JSON ext 帧（无 instance_id，契约
    /// td-account-ops）。
    bool write_transfer_req(const platform::TransferReq& req);
    /// 写真实 `dztrader::FRAME_TD_BANK_BALANCE_REQ` JSON ext 帧（无 instance_id，契约
    /// td-account-ops）。
    bool write_bank_balance_req(const platform::BankBalanceReq& req);

    /// 把测试后端当前待交付回调全部按 CTP SPI 虚方法交给真实 `TdSpi`（按虚拟到期顺序）。
    /// 需在 `spi() != nullptr` 后调用；返回交付条数。
    std::size_t deliver_pending_callbacks();
    /// 只交付一条待处理回调给真实 `TdSpi`（不按虚拟到期时刻过滤）；无回调或 `spi()` 为空
    /// 时返回 false。供需要停在登录链中间态（如 Confirming）的用例逐步推进。
    bool deliver_next_callback();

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

    /// 写真实 `TD_CONNECT` 帧并经真实 `TdSpi` 回调把默认 happy 登录链推进到 Ready。
    /// 成功时 `latest_td_state() == "Ready"`；失败（超时/状态异常）返回 false。
    bool connect_and_login_to_ready(std::chrono::milliseconds timeout = std::chrono::seconds(20));
    /// 交付待泵回调直至 `latest_td_state() == "Ready"`（断线重连后重走登录链的等待循环；
    /// 与 `connect_and_login_to_ready` 共用同一条有界条件等待口径）。
    bool pump_callbacks_until_ready(std::chrono::milliseconds timeout = std::chrono::seconds(20));

    /// 解析 `frames_` 中指定类型的无 instance_id JSON ext 帧（`ext_payload()`）。
    [[nodiscard]] std::vector<nlohmann::json> ext_json_frames(dztrader::FrameType type);
    /// 全部 `dztrader::FRAME_TD_PASSWORD_UPDATE_RSP` 帧（按通道顺序解析）。
    [[nodiscard]] std::vector<nlohmann::json> password_update_rsp_frames() {
        return ext_json_frames(dztrader::FRAME_TD_PASSWORD_UPDATE_RSP);
    }
    /// 全部 `dztrader::FRAME_TD_TRANSFER_RSP` 帧（按通道顺序解析）。
    [[nodiscard]] std::vector<nlohmann::json> transfer_rsp_frames() {
        return ext_json_frames(dztrader::FRAME_TD_TRANSFER_RSP);
    }
    /// 全部 `dztrader::FRAME_TD_TRANSFER_RTN` 帧（按通道顺序解析）。
    [[nodiscard]] std::vector<nlohmann::json> transfer_rtn_frames() {
        return ext_json_frames(dztrader::FRAME_TD_TRANSFER_RTN);
    }
    /// 全部 `dztrader::FRAME_TD_BANK_BALANCE_RSP` 帧（按通道顺序解析）。
    [[nodiscard]] std::vector<nlohmann::json> bank_balance_rsp_frames() {
        return ext_json_frames(dztrader::FRAME_TD_BANK_BALANCE_RSP);
    }
    /// 全部 `dztrader::FRAME_NOTIFY_UI` 帧（按通道顺序解析）。
    [[nodiscard]] std::vector<nlohmann::json> notify_ui_frames() {
        return ext_json_frames(dztrader::FRAME_NOTIFY_UI);
    }
    /// 读磁盘 `dztd_ctp.json` 中指定账户的 `td.accounts[].ext.password`（文件缺失/非法 → 空串）。
    [[nodiscard]] std::string configured_password(const std::string& account_id = kAccountId);
    /// 读磁盘 `dztd_ctp.json` 原始文本（断言「A 改密不改文件内容」用）。
    [[nodiscard]] std::string config_file_raw();
    /// 测试内可靠构造「配置落盘失败」（#931）：把 configs 目录改名并在原路径放普通文件，
    /// 使 `cfg_path_` 无法写入；`restore_config_write()` / TearDown 恢复。
    bool disable_config_write();
    /// 恢复 `disable_config_write()` 改动的目录（幂等）。
    void restore_config_write();

    /// 最新一条 `RTN_TD_STATUS`（按事件通道顺序）解析后的 JSON；无则 nullopt。
    std::optional<nlohmann::json> latest_td_status(const std::string& account_id = kAccountId);
    /// 最新一条 `RTN_TD_STATUS` 的 `state` 字符串；无则空串。
    std::string latest_td_state(const std::string& account_id = kAccountId);

    // === 帧断言助手（均先 drain_frames）===
    [[nodiscard]] std::vector<dztrader::AccountStatus> account_status_frames();
    [[nodiscard]] std::vector<dztrader::OrderReport> order_report_frames();
    [[nodiscard]] std::vector<dztrader::TradeReport> trade_report_frames();
    [[nodiscard]] std::size_t count_frames(dztrader::FrameType type);
    [[nodiscard]] bool has_ext_inst_frame(dztrader::FrameType type, const std::string& instance_id);

    // === SQLite 只读断言（trade.db）===
    int64_t scalar_int(const std::string& sql);
    std::string scalar_text(const std::string& sql);
    double scalar_double(const std::string& sql);

    /// 发真实 `dztrader::FRAME_SHUTDOWN` 帧并等待 `run()` 线程退出（正常收尾路径）。
    void shutdown_via_frame_and_join();
    /// 确保 `run()` 线程已退出（兜底：置 external shutdown flag + 唤醒信号量）。
    void stop_run_thread();

    // 成员声明顺序同时是析构顺序契约：`home_` 最先声明 → 最后销毁（`api_` / 通道对象
    // 都必须先于临时 home 释放）。
    std::unique_ptr<dztrader::test::ScopedHome> home_;
    std::string channel_name_;
    std::string reader_name_;
    std::string observer_name_;
    std::filesystem::path shm_dir_;
    std::filesystem::path flow_dir_;
    std::filesystem::path cfg_path_;
    std::shared_ptr<shm::ChannelMeta> meta_;
    std::unique_ptr<shm::NamedSemaphore> event_sem_;
    std::unique_ptr<shm::NamedSemaphore> observer_sem_;
    TdMpmcQueuePtr queue_;
    std::unique_ptr<shm::MultiWriter> writer_;
    std::optional<shm::Reader> observer_reader_;
    TdConfig config_;
    std::string trade_db_path_;
    std::string market_db_path_;
    std::unique_ptr<TdApi> api_;
    std::thread run_thread_;
    std::atomic<bool> shutdown_flag_{false};
    std::atomic<bool> run_exception_{false};
    std::vector<std::unique_ptr<std::byte[]>> frames_;
    bool config_write_disabled_ = false;
    std::filesystem::path configs_backup_path_;
};

// ============================================================================
// 回调交付 / 字段构造助手（inline，共享头 ODR 安全）
// ============================================================================

namespace td_api_assembly_fixture_internal {

template <std::size_t N>
inline void copy_fixed_text(char (&dst)[N], const std::string& src) noexcept {
    if constexpr (N > 0) {
        const std::size_t count = src.size() < (N - 1) ? src.size() : (N - 1);
        std::memcpy(dst, src.data(), count);
        dst[count] = '\0';
    }
}

template <std::size_t N>
inline void copy_fixed_text(char (&dst)[N], const char* src) noexcept {
    copy_fixed_text(dst, src != nullptr ? std::string(src) : std::string());
}

}  // namespace td_api_assembly_fixture_internal

inline void deliver_fake_callback_to_spi(CThostFtdcTraderSpi& spi, const FakeCallback& callback) {
    CThostFtdcRspInfoField rsp_info{};
    CThostFtdcRspInfoField* rsp_info_ptr = nullptr;
    if (callback.rsp_info.has_value()) {
        rsp_info = *callback.rsp_info;
        rsp_info_ptr = &rsp_info;
    }
    switch (callback.kind) {
        case FakeCallbackKind::kFrontConnected:
            spi.OnFrontConnected();
            return;
        case FakeCallbackKind::kFrontDisconnected:
            spi.OnFrontDisconnected(callback.disconnect_reason);
            return;
        case FakeCallbackKind::kRspAuthenticate: {
            CThostFtdcRspAuthenticateField field{};
            CThostFtdcRspAuthenticateField* ptr = nullptr;
            if (callback.rsp_authenticate.has_value()) {
                field = *callback.rsp_authenticate;
                ptr = &field;
            }
            spi.OnRspAuthenticate(ptr, rsp_info_ptr, callback.request_id, callback.is_last);
            return;
        }
        case FakeCallbackKind::kRspUserLogin: {
            CThostFtdcRspUserLoginField field{};
            CThostFtdcRspUserLoginField* ptr = nullptr;
            if (callback.rsp_user_login.has_value()) {
                field = *callback.rsp_user_login;
                ptr = &field;
            }
            spi.OnRspUserLogin(ptr, rsp_info_ptr, callback.request_id, callback.is_last);
            return;
        }
        case FakeCallbackKind::kRspSettlementInfoConfirm: {
            CThostFtdcSettlementInfoConfirmField field{};
            CThostFtdcSettlementInfoConfirmField* ptr = nullptr;
            if (callback.settlement_confirm.has_value()) {
                field = *callback.settlement_confirm;
                ptr = &field;
            }
            spi.OnRspSettlementInfoConfirm(ptr, rsp_info_ptr, callback.request_id,
                                           callback.is_last);
            return;
        }
        case FakeCallbackKind::kRspQryInstrument: {
            CThostFtdcInstrumentField field{};
            CThostFtdcInstrumentField* ptr = nullptr;
            if (callback.instrument.has_value()) {
                field = *callback.instrument;
                ptr = &field;
            }
            spi.OnRspQryInstrument(ptr, rsp_info_ptr, callback.request_id, callback.is_last);
            return;
        }
        case FakeCallbackKind::kRspQryInvestorPosition: {
            CThostFtdcInvestorPositionField field{};
            CThostFtdcInvestorPositionField* ptr = nullptr;
            if (callback.investor_position.has_value()) {
                field = *callback.investor_position;
                ptr = &field;
            }
            spi.OnRspQryInvestorPosition(ptr, rsp_info_ptr, callback.request_id, callback.is_last);
            return;
        }
        case FakeCallbackKind::kRspQryInvestorPositionDetail: {
            CThostFtdcInvestorPositionDetailField field{};
            CThostFtdcInvestorPositionDetailField* ptr = nullptr;
            if (callback.investor_position_detail.has_value()) {
                field = *callback.investor_position_detail;
                ptr = &field;
            }
            spi.OnRspQryInvestorPositionDetail(ptr, rsp_info_ptr, callback.request_id,
                                               callback.is_last);
            return;
        }
        case FakeCallbackKind::kRspQryTradingAccount: {
            CThostFtdcTradingAccountField field{};
            CThostFtdcTradingAccountField* ptr = nullptr;
            if (callback.trading_account.has_value()) {
                field = *callback.trading_account;
                ptr = &field;
            }
            spi.OnRspQryTradingAccount(ptr, rsp_info_ptr, callback.request_id, callback.is_last);
            return;
        }
        case FakeCallbackKind::kRspQryTransferSerial: {
            CThostFtdcTransferSerialField field{};
            CThostFtdcTransferSerialField* ptr = nullptr;
            if (callback.transfer_serial.has_value()) {
                field = *callback.transfer_serial;
                ptr = &field;
            }
            spi.OnRspQryTransferSerial(ptr, rsp_info_ptr, callback.request_id, callback.is_last);
            return;
        }
        case FakeCallbackKind::kRspQrySettlementInfo: {
            CThostFtdcSettlementInfoField field{};
            CThostFtdcSettlementInfoField* ptr = nullptr;
            if (callback.settlement_info.has_value()) {
                field = *callback.settlement_info;
                ptr = &field;
            }
            spi.OnRspQrySettlementInfo(ptr, rsp_info_ptr, callback.request_id, callback.is_last);
            return;
        }
        case FakeCallbackKind::kRspError:
            spi.OnRspError(rsp_info_ptr, callback.request_id, callback.is_last);
            return;
        case FakeCallbackKind::kRspOrderInsert: {
            CThostFtdcInputOrderField field{};
            CThostFtdcInputOrderField* ptr = nullptr;
            if (callback.input_order.has_value()) {
                field = *callback.input_order;
                ptr = &field;
            }
            spi.OnRspOrderInsert(ptr, rsp_info_ptr, callback.request_id, callback.is_last);
            return;
        }
        case FakeCallbackKind::kRspOrderAction: {
            CThostFtdcInputOrderActionField field{};
            CThostFtdcInputOrderActionField* ptr = nullptr;
            if (callback.input_order_action.has_value()) {
                field = *callback.input_order_action;
                ptr = &field;
            }
            spi.OnRspOrderAction(ptr, rsp_info_ptr, callback.request_id, callback.is_last);
            return;
        }
        case FakeCallbackKind::kErrRtnOrderInsert: {
            CThostFtdcInputOrderField field{};
            CThostFtdcInputOrderField* ptr = nullptr;
            if (callback.input_order.has_value()) {
                field = *callback.input_order;
                ptr = &field;
            }
            spi.OnErrRtnOrderInsert(ptr, rsp_info_ptr);
            return;
        }
        case FakeCallbackKind::kErrRtnOrderAction: {
            CThostFtdcOrderActionField field{};
            CThostFtdcOrderActionField* ptr = nullptr;
            if (callback.order_action.has_value()) {
                field = *callback.order_action;
                ptr = &field;
            }
            spi.OnErrRtnOrderAction(ptr, rsp_info_ptr);
            return;
        }
        case FakeCallbackKind::kRtnOrder: {
            CThostFtdcOrderField field{};
            CThostFtdcOrderField* ptr = nullptr;
            if (callback.rtn_order.has_value()) {
                field = *callback.rtn_order;
                ptr = &field;
            }
            spi.OnRtnOrder(ptr);
            return;
        }
        case FakeCallbackKind::kRtnTrade: {
            CThostFtdcTradeField field{};
            CThostFtdcTradeField* ptr = nullptr;
            if (callback.rtn_trade.has_value()) {
                field = *callback.rtn_trade;
                ptr = &field;
            }
            spi.OnRtnTrade(ptr);
            return;
        }
        case FakeCallbackKind::kRspUserPasswordUpdate: {
            CThostFtdcUserPasswordUpdateField field{};
            CThostFtdcUserPasswordUpdateField* ptr = nullptr;
            if (callback.user_password_update.has_value()) {
                field = *callback.user_password_update;
                ptr = &field;
            }
            spi.OnRspUserPasswordUpdate(ptr, rsp_info_ptr, callback.request_id, callback.is_last);
            return;
        }
        case FakeCallbackKind::kRspTradingAccountPasswordUpdate: {
            CThostFtdcTradingAccountPasswordUpdateField field{};
            CThostFtdcTradingAccountPasswordUpdateField* ptr = nullptr;
            if (callback.trading_account_password_update.has_value()) {
                field = *callback.trading_account_password_update;
                ptr = &field;
            }
            spi.OnRspTradingAccountPasswordUpdate(ptr, rsp_info_ptr, callback.request_id,
                                                  callback.is_last);
            return;
        }
        case FakeCallbackKind::kRspFromBankToFuture: {
            CThostFtdcReqTransferField field{};
            CThostFtdcReqTransferField* ptr = nullptr;
            if (callback.req_transfer.has_value()) {
                field = *callback.req_transfer;
                ptr = &field;
            }
            spi.OnRspFromBankToFutureByFuture(ptr, rsp_info_ptr, callback.request_id,
                                              callback.is_last);
            return;
        }
        case FakeCallbackKind::kRspFromFutureToBank: {
            CThostFtdcReqTransferField field{};
            CThostFtdcReqTransferField* ptr = nullptr;
            if (callback.req_transfer.has_value()) {
                field = *callback.req_transfer;
                ptr = &field;
            }
            spi.OnRspFromFutureToBankByFuture(ptr, rsp_info_ptr, callback.request_id,
                                              callback.is_last);
            return;
        }
        case FakeCallbackKind::kRtnFromBankToFuture: {
            CThostFtdcRspTransferField field{};
            CThostFtdcRspTransferField* ptr = nullptr;
            if (callback.rsp_transfer.has_value()) {
                field = *callback.rsp_transfer;
                ptr = &field;
            }
            spi.OnRtnFromBankToFutureByFuture(ptr);
            return;
        }
        case FakeCallbackKind::kRtnFromFutureToBank: {
            CThostFtdcRspTransferField field{};
            CThostFtdcRspTransferField* ptr = nullptr;
            if (callback.rsp_transfer.has_value()) {
                field = *callback.rsp_transfer;
                ptr = &field;
            }
            spi.OnRtnFromFutureToBankByFuture(ptr);
            return;
        }
        case FakeCallbackKind::kErrRtnBankToFuture: {
            CThostFtdcReqTransferField field{};
            CThostFtdcReqTransferField* ptr = nullptr;
            if (callback.req_transfer.has_value()) {
                field = *callback.req_transfer;
                ptr = &field;
            }
            spi.OnErrRtnBankToFutureByFuture(ptr, rsp_info_ptr);
            return;
        }
        case FakeCallbackKind::kErrRtnFutureToBank: {
            CThostFtdcReqTransferField field{};
            CThostFtdcReqTransferField* ptr = nullptr;
            if (callback.req_transfer.has_value()) {
                field = *callback.req_transfer;
                ptr = &field;
            }
            spi.OnErrRtnFutureToBankByFuture(ptr, rsp_info_ptr);
            return;
        }
        case FakeCallbackKind::kRspQueryBankAccountMoneyByFuture: {
            CThostFtdcReqQueryAccountField field{};
            CThostFtdcReqQueryAccountField* ptr = nullptr;
            if (callback.req_query_account.has_value()) {
                field = *callback.req_query_account;
                ptr = &field;
            }
            spi.OnRspQueryBankAccountMoneyByFuture(ptr, rsp_info_ptr, callback.request_id,
                                                   callback.is_last);
            return;
        }
        case FakeCallbackKind::kRtnQueryBankBalanceByFuture: {
            CThostFtdcNotifyQueryAccountField field{};
            CThostFtdcNotifyQueryAccountField* ptr = nullptr;
            if (callback.notify_query_account.has_value()) {
                field = *callback.notify_query_account;
                ptr = &field;
            }
            spi.OnRtnQueryBankBalanceByFuture(ptr);
            return;
        }
        case FakeCallbackKind::kErrRtnQueryBankBalanceByFuture: {
            CThostFtdcReqQueryAccountField field{};
            CThostFtdcReqQueryAccountField* ptr = nullptr;
            if (callback.req_query_account.has_value()) {
                field = *callback.req_query_account;
                ptr = &field;
            }
            spi.OnErrRtnQueryBankBalanceByFuture(ptr, rsp_info_ptr);
            return;
        }
        // #936 银行发起 / 冲正 10 回调（optional 缺失按 nullptr 传）
        case FakeCallbackKind::kRtnFromBankToFutureByBank: {
            CThostFtdcRspTransferField field{};
            CThostFtdcRspTransferField* ptr = nullptr;
            if (callback.rsp_transfer.has_value()) {
                field = *callback.rsp_transfer;
                ptr = &field;
            }
            spi.OnRtnFromBankToFutureByBank(ptr);
            return;
        }
        case FakeCallbackKind::kRtnFromFutureToBankByBank: {
            CThostFtdcRspTransferField field{};
            CThostFtdcRspTransferField* ptr = nullptr;
            if (callback.rsp_transfer.has_value()) {
                field = *callback.rsp_transfer;
                ptr = &field;
            }
            spi.OnRtnFromFutureToBankByBank(ptr);
            return;
        }
        case FakeCallbackKind::kRtnRepealFromBankToFutureByBank: {
            CThostFtdcRspRepealField field{};
            CThostFtdcRspRepealField* ptr = nullptr;
            if (callback.rsp_repeal.has_value()) {
                field = *callback.rsp_repeal;
                ptr = &field;
            }
            spi.OnRtnRepealFromBankToFutureByBank(ptr);
            return;
        }
        case FakeCallbackKind::kRtnRepealFromFutureToBankByBank: {
            CThostFtdcRspRepealField field{};
            CThostFtdcRspRepealField* ptr = nullptr;
            if (callback.rsp_repeal.has_value()) {
                field = *callback.rsp_repeal;
                ptr = &field;
            }
            spi.OnRtnRepealFromFutureToBankByBank(ptr);
            return;
        }
        case FakeCallbackKind::kRtnRepealFromBankToFutureByFuture: {
            CThostFtdcRspRepealField field{};
            CThostFtdcRspRepealField* ptr = nullptr;
            if (callback.rsp_repeal.has_value()) {
                field = *callback.rsp_repeal;
                ptr = &field;
            }
            spi.OnRtnRepealFromBankToFutureByFuture(ptr);
            return;
        }
        case FakeCallbackKind::kRtnRepealFromFutureToBankByFuture: {
            CThostFtdcRspRepealField field{};
            CThostFtdcRspRepealField* ptr = nullptr;
            if (callback.rsp_repeal.has_value()) {
                field = *callback.rsp_repeal;
                ptr = &field;
            }
            spi.OnRtnRepealFromFutureToBankByFuture(ptr);
            return;
        }
        case FakeCallbackKind::kRtnRepealFromBankToFutureByFutureManual: {
            CThostFtdcRspRepealField field{};
            CThostFtdcRspRepealField* ptr = nullptr;
            if (callback.rsp_repeal.has_value()) {
                field = *callback.rsp_repeal;
                ptr = &field;
            }
            spi.OnRtnRepealFromBankToFutureByFutureManual(ptr);
            return;
        }
        case FakeCallbackKind::kRtnRepealFromFutureToBankByFutureManual: {
            CThostFtdcRspRepealField field{};
            CThostFtdcRspRepealField* ptr = nullptr;
            if (callback.rsp_repeal.has_value()) {
                field = *callback.rsp_repeal;
                ptr = &field;
            }
            spi.OnRtnRepealFromFutureToBankByFutureManual(ptr);
            return;
        }
        case FakeCallbackKind::kErrRtnRepealBankToFutureByFutureManual: {
            CThostFtdcReqRepealField field{};
            CThostFtdcReqRepealField* ptr = nullptr;
            if (callback.req_repeal.has_value()) {
                field = *callback.req_repeal;
                ptr = &field;
            }
            spi.OnErrRtnRepealBankToFutureByFutureManual(ptr, rsp_info_ptr);
            return;
        }
        case FakeCallbackKind::kErrRtnRepealFutureToBankByFutureManual: {
            CThostFtdcReqRepealField field{};
            CThostFtdcReqRepealField* ptr = nullptr;
            if (callback.req_repeal.has_value()) {
                field = *callback.req_repeal;
                ptr = &field;
            }
            spi.OnErrRtnRepealFutureToBankByFutureManual(ptr, rsp_info_ptr);
            return;
        }
    }
}

inline CThostFtdcOrderField make_rtn_order_for_input(const CThostFtdcInputOrderField& input,
                                                     char order_status,
                                                     int32_t volume_traded,
                                                     const char* order_sys_id,
                                                     const std::string& trading_day,
                                                     const char* update_time) {
    CThostFtdcOrderField order{};
    td_api_assembly_fixture_internal::copy_fixed_text(
        order.BrokerID, input.BrokerID[0] != '\0' ? input.BrokerID : "9999");
    td_api_assembly_fixture_internal::copy_fixed_text(
        order.InvestorID, input.InvestorID[0] != '\0' ? input.InvestorID : "acc1");
    td_api_assembly_fixture_internal::copy_fixed_text(order.InstrumentID, input.InstrumentID);
    td_api_assembly_fixture_internal::copy_fixed_text(order.ExchangeID, input.ExchangeID);
    td_api_assembly_fixture_internal::copy_fixed_text(order.OrderRef, input.OrderRef);
    td_api_assembly_fixture_internal::copy_fixed_text(order.OrderSysID, order_sys_id);
    td_api_assembly_fixture_internal::copy_fixed_text(order.TradingDay, trading_day);
    order.FrontID = 1;
    order.SessionID = 1;
    order.Direction = input.Direction;
    order.CombOffsetFlag[0] = input.CombOffsetFlag[0];
    order.OrderPriceType = input.OrderPriceType;
    order.LimitPrice = input.LimitPrice;
    order.VolumeTotalOriginal = input.VolumeTotalOriginal;
    order.VolumeTraded = volume_traded;
    order.OrderStatus = order_status;
    td_api_assembly_fixture_internal::copy_fixed_text(order.InsertTime, "09:30:45");
    td_api_assembly_fixture_internal::copy_fixed_text(order.UpdateTime, update_time);
    return order;
}

inline CThostFtdcTradeField make_rtn_trade_for_input(const CThostFtdcInputOrderField& input,
                                                     const char* trade_id,
                                                     int32_t volume,
                                                     double price,
                                                     const std::string& trading_day,
                                                     const char* trade_time) {
    CThostFtdcTradeField trade{};
    td_api_assembly_fixture_internal::copy_fixed_text(
        trade.BrokerID, input.BrokerID[0] != '\0' ? input.BrokerID : "9999");
    td_api_assembly_fixture_internal::copy_fixed_text(
        trade.InvestorID, input.InvestorID[0] != '\0' ? input.InvestorID : "acc1");
    td_api_assembly_fixture_internal::copy_fixed_text(trade.InstrumentID, input.InstrumentID);
    td_api_assembly_fixture_internal::copy_fixed_text(trade.ExchangeID, input.ExchangeID);
    td_api_assembly_fixture_internal::copy_fixed_text(trade.OrderRef, input.OrderRef);
    td_api_assembly_fixture_internal::copy_fixed_text(trade.OrderSysID, "");
    td_api_assembly_fixture_internal::copy_fixed_text(trade.TradeID, trade_id);
    td_api_assembly_fixture_internal::copy_fixed_text(trade.TradingDay, trading_day);
    td_api_assembly_fixture_internal::copy_fixed_text(trade.TradeTime, trade_time);
    trade.Direction = input.Direction;
    trade.OffsetFlag = input.CombOffsetFlag[0];
    trade.Volume = volume;
    trade.Price = price;
    trade.SettlementID = 11;
    trade.BrokerOrderSeq = 7;
    trade.SequenceNo = 3;
    return trade;
}

inline CThostFtdcOrderField make_external_rtn_order(const char* order_ref,
                                                    const char* order_sys_id,
                                                    char order_status,
                                                    int32_t volume,
                                                    int32_t volume_traded,
                                                    const std::string& trading_day,
                                                    const char* update_time) {
    CThostFtdcOrderField order{};
    td_api_assembly_fixture_internal::copy_fixed_text(order.BrokerID, "9999");
    td_api_assembly_fixture_internal::copy_fixed_text(order.InvestorID, "acc1");
    td_api_assembly_fixture_internal::copy_fixed_text(order.InstrumentID, "IF2506");
    td_api_assembly_fixture_internal::copy_fixed_text(order.ExchangeID, "CFFEX");
    td_api_assembly_fixture_internal::copy_fixed_text(order.OrderRef, order_ref);
    td_api_assembly_fixture_internal::copy_fixed_text(order.OrderSysID, order_sys_id);
    td_api_assembly_fixture_internal::copy_fixed_text(order.TradingDay, trading_day);
    order.FrontID = 1;
    order.SessionID = 1;
    order.Direction = THOST_FTDC_D_Buy;
    order.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
    order.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    order.LimitPrice = 3900.0;
    order.VolumeTotalOriginal = volume;
    order.VolumeTraded = volume_traded;
    order.OrderStatus = order_status;
    td_api_assembly_fixture_internal::copy_fixed_text(order.InsertTime, "09:30:45");
    td_api_assembly_fixture_internal::copy_fixed_text(order.UpdateTime, update_time);
    return order;
}

inline dztrader::OrderReq make_order_req(dztrader::OrderId order_id, int32_t volume) {
    dztrader::OrderReq req{};
    req.order_id = order_id;
    td_api_assembly_fixture_internal::copy_fixed_text(req.strategy_id, "strat1");
    td_api_assembly_fixture_internal::copy_fixed_text(req.account_id, "acc1");
    td_api_assembly_fixture_internal::copy_fixed_text(req.instrument_id, "IF2506");
    req.price = 3900.0;
    req.volume = volume;
    req.direction = dztrader::Direction::Long;
    req.price_type = dztrader::PriceType::Limit;
    req.position_effect = dztrader::PositionEffect::Open;
    return req;
}

// ============================================================================
// TdApiAssemblyFixture
// ============================================================================

inline void TdApiAssemblyFixture::SetUp() {
    factory_backend().reset();
    reset_factory_api_version();
    set_factory_api_version(kApiVersion);

    home_ = std::make_unique<dztrader::test::ScopedHome>("dz_td_api_assembly_test");
    trade_db_path_ = dztrader::paths::trade_db().string();
    market_db_path_ = dztrader::paths::market_db().string();
    (void)dztrader::tdstore::ensure_trade_db(trade_db_path_);
    (void)dztrader::marketstore::ensure_market_db(market_db_path_);
    ASSERT_TRUE(std::filesystem::exists(trade_db_path_));
    ASSERT_TRUE(std::filesystem::exists(market_db_path_));

    // 登录链配置：qry_min_interval_ms=1 让登录收尾查询链在真 TimerQueue 上快速推进（生产
    // 校验要求 >0）；auth_code/app_id 非空走完整认证分支；前置地址用于断言生产 open() 的
    // RegisterFront 调用。
    dztrader::test::TdConfigSeed seed;
    seed.qry_min_interval_ms = 1;
    seed.account_id = kAccountId;
    seed.broker_id = kBrokerId;
    seed.password = "secret";
    seed.auth_code = "authcode";
    seed.app_id = "appid";
    seed.frontend_address = kFrontendAddress;
    seed.frontend_label = "fake";
    seed.frontend_enabled = true;
    cfg_path_ = dztrader::paths::configs() / (std::string(kGatewayName) + ".json");
    {
        std::ofstream ofs(cfg_path_, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(ofs.good());
        nlohmann::json cfg = dztrader::test::make_td_config_json(seed);
        // 测试不依赖真实墙钟：显式关闭自动登录/登出排程（默认 enabled=true 且带内置排程，
        // 在真实时间命中 08:45/15:45/20:45/02:33 的 :25 秒会触发 connect/disconnect）。
        cfg["auto_login"] = {{"enabled", false}, {"schedules", nlohmann::json::array()}};
        ofs << cfg.dump(2);
    }
    config_ = TdConfig::load(cfg_path_, "td");
    const auto validate_error = validate(config_);
    ASSERT_FALSE(validate_error.has_value()) << *validate_error;

    channel_name_ = dztrader::shm::test::unique_channel_name("dz_td_api_asm");
    shm_dir_ = dztrader::paths::shm();
    const shm::ChannelConfig channel_cfg{.channel_name = channel_name_,
                                         .shm_dir = shm_dir_,
                                         .meta_file_size = 4 * 1024 * 1024,
                                         .page_size = 1 * 1024 * 1024,
                                         .lock_memory = false,
                                         .prefetch_memory = false};
    meta_ = std::make_shared<shm::ChannelMeta>(shm::ChannelMeta::open_or_create(channel_cfg));
    reader_name_ = "dz_td_asm_" + dztrader::test::unique_suffix();
    observer_name_ = reader_name_ + "_obs";
    ASSERT_TRUE(meta_->add_reader(reader_name_, 0));
    ASSERT_TRUE(meta_->add_reader(observer_name_, 0));
    event_sem_ = std::make_unique<shm::NamedSemaphore>(reader_name_);
    observer_sem_ = std::make_unique<shm::NamedSemaphore>(observer_name_);
    queue_ = std::make_shared<TdMpmcQueue>(event_sem_.get(), 4096);
    writer_ = std::make_unique<shm::MultiWriter>(
        shm::MultiWriter::create(meta_, "asm_test_writer_" + dztrader::test::unique_suffix()));
    // Reader 从创建时刻的写位置起读：必须在任何写帧（包括 TdApi 启动快照）之前建好。
    observer_reader_.emplace(shm::Reader::create(meta_, observer_name_));

    flow_dir_ = dztrader::paths::home() / "flow" / std::string(kGatewayName);
    std::filesystem::create_directories(flow_dir_);
    api_ = std::make_unique<TdApi>(kGatewayName, shm_dir_, meta_, queue_, flow_dir_, reader_name_,
                                   cfg_path_);
    api_->set_configs(config_);
    api_->set_external_shutdown_flag(&shutdown_flag_);
    run_thread_ = std::thread([this] {
        try {
            api_->run();
        } catch (...) {
            run_exception_.store(true, std::memory_order_relaxed);
        }
    });
}

inline void TdApiAssemblyFixture::TearDown() {
    stop_run_thread();
    api_.reset();
    restore_config_write();
    reset_factory_api_version();
    factory_backend().reset();
    observer_reader_.reset();
    writer_.reset();
    queue_.reset();
    observer_sem_.reset();
    event_sem_.reset();
    meta_.reset();
    if (!channel_name_.empty()) {
        dztrader::shm::test::cleanup_channel(channel_name_, shm_dir_,
                                             {reader_name_, observer_name_});
    }
    home_.reset();
}

inline void TdApiAssemblyFixture::drain_frames() {
    if (!observer_reader_.has_value()) {
        return;
    }
    auto fresh = dztrader::test::read_frames(*observer_reader_);
    for (auto& frame : fresh) {
        frames_.push_back(std::move(frame));
    }
}

inline bool TdApiAssemblyFixture::write_connect_frame(const std::string& account_id) {
    if (writer_ == nullptr) {
        return false;
    }
    (void)writer_->refresh_subscribers();
    return platform::write_ext_inst_json_obj(*writer_, dztrader::FRAME_TD_CONNECT, kGatewayName,
                                             nlohmann::json{{"account_id", account_id}});
}

inline bool TdApiAssemblyFixture::write_disconnect_frame(const std::string& account_id) {
    if (writer_ == nullptr) {
        return false;
    }
    (void)writer_->refresh_subscribers();
    return platform::write_ext_inst_json_obj(*writer_, dztrader::FRAME_TD_DISCONNECT, kGatewayName,
                                             nlohmann::json{{"account_id", account_id}});
}

inline bool TdApiAssemblyFixture::write_shutdown_frame() {
    if (writer_ == nullptr) {
        return false;
    }
    (void)writer_->refresh_subscribers();
    return platform::write_ext_inst_raw(*writer_, dztrader::FRAME_SHUTDOWN, kGatewayName);
}

inline bool TdApiAssemblyFixture::write_order_req(const dztrader::OrderReq& req) {
    if (writer_ == nullptr) {
        return false;
    }
    (void)writer_->refresh_subscribers();
    return platform::write_struct(*writer_, dztrader::FRAME_TD_ORDER_REQ, req);
}

inline bool TdApiAssemblyFixture::write_password_update_req(
    const platform::PasswordUpdateReq& req) {
    if (writer_ == nullptr) {
        return false;
    }
    (void)writer_->refresh_subscribers();
    return platform::write_ext_json(*writer_, dztrader::FRAME_TD_PASSWORD_UPDATE_REQ, req);
}

inline bool TdApiAssemblyFixture::write_transfer_req(const platform::TransferReq& req) {
    if (writer_ == nullptr) {
        return false;
    }
    (void)writer_->refresh_subscribers();
    return platform::write_ext_json(*writer_, dztrader::FRAME_TD_TRANSFER_REQ, req);
}

inline bool TdApiAssemblyFixture::write_bank_balance_req(const platform::BankBalanceReq& req) {
    if (writer_ == nullptr) {
        return false;
    }
    (void)writer_->refresh_subscribers();
    return platform::write_ext_json(*writer_, dztrader::FRAME_TD_BANK_BALANCE_REQ, req);
}

inline std::size_t TdApiAssemblyFixture::deliver_pending_callbacks() {
    std::size_t delivered = 0;
    while (deliver_next_callback()) {
        ++delivered;
    }
    return delivered;
}

inline bool TdApiAssemblyFixture::deliver_next_callback() {
    CThostFtdcTraderSpi* spi_ptr = spi();
    if (spi_ptr == nullptr) {
        return false;
    }
    auto callback = backend().take_next_callback(std::numeric_limits<std::int64_t>::max());
    if (!callback.has_value()) {
        return false;
    }
    deliver_fake_callback_to_spi(*spi_ptr, *callback);
    return true;
}

inline std::optional<nlohmann::json> TdApiAssemblyFixture::latest_td_status(
    const std::string& account_id) {
    drain_frames();
    std::optional<nlohmann::json> latest;
    for (const auto& frame : frames_) {
        const shm::FrameView view{frame.get()};
        if (view.type() != dztrader::FRAME_TD_RTN_STATUS) {
            continue;
        }
        if (account_id != view.ext_inst_id()) {
            continue;
        }
        const auto* data = view.ext_inst_payload();
        const auto size = view.ext_inst_payload_size();
        try {
            latest = nlohmann::json::parse(reinterpret_cast<const char*>(data),
                                           reinterpret_cast<const char*>(data) + size);
        } catch (...) {
            // 非 JSON 帧不掩盖既有状态；继续扫描后续帧。
        }
    }
    return latest;
}

inline std::string TdApiAssemblyFixture::latest_td_state(const std::string& account_id) {
    const auto status = latest_td_status(account_id);
    return status.has_value() ? status->value("state", std::string()) : std::string();
}

inline bool TdApiAssemblyFixture::connect_and_login_to_ready(std::chrono::milliseconds timeout) {
    if (!write_connect_frame()) {
        return false;
    }
    if (!wait_until([this] { return spi() != nullptr && latest_td_state() == "Connecting"; },
                    timeout)) {
        return false;
    }
    CThostFtdcTraderSpi* spi_ptr = spi();
    if (spi_ptr == nullptr) {
        return false;
    }
    spi_ptr->OnFrontConnected();
    return pump_callbacks_until_ready(timeout);
}

inline bool TdApiAssemblyFixture::pump_callbacks_until_ready(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        drain_frames();
        if (latest_td_state() == "Ready") {
            return true;
        }
        const std::size_t delivered = deliver_pending_callbacks();
        drain_frames();
        if (latest_td_state() == "Ready") {
            return true;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return false;
        }
        if (delivered == 0) {
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            const auto slice =
                static_cast<uint32_t>(remaining < 5 ? (remaining > 0 ? remaining : 1) : 5);
            observer_sem_->wait_for(slice);
        }
    }
}

inline std::vector<nlohmann::json> TdApiAssemblyFixture::ext_json_frames(dztrader::FrameType type) {
    drain_frames();
    std::vector<nlohmann::json> out;
    for (const auto& frame : frames_) {
        const shm::FrameView view{frame.get()};
        if (view.type() != type) {
            continue;
        }
        const auto* data = view.ext_payload();
        const auto size = view.ext_payload_size();
        try {
            out.push_back(nlohmann::json::parse(reinterpret_cast<const char*>(data),
                                                reinterpret_cast<const char*>(data) + size));
        } catch (...) {
            // 非 JSON ext 帧不匹配本 helper 的用途；跳过不掩盖其它帧。
        }
    }
    return out;
}

inline std::string TdApiAssemblyFixture::configured_password(const std::string& account_id) {
    std::ifstream ifs(cfg_path_);
    if (!ifs) {
        return {};
    }
    try {
        nlohmann::json full;
        ifs >> full;
        const auto td = full.find("td");
        if (td == full.end() || !td->is_object()) {
            return {};
        }
        const auto accounts = td->find("accounts");
        if (accounts == td->end() || !accounts->is_array()) {
            return {};
        }
        for (const auto& acct : *accounts) {
            if (acct.value("account_id", std::string()) != account_id) {
                continue;
            }
            const auto ext = acct.find("ext");
            if (ext == acct.end() || !ext->is_object()) {
                return {};
            }
            return ext->value("password", std::string());
        }
    } catch (...) {
        return {};
    }
    return {};
}

inline std::string TdApiAssemblyFixture::config_file_raw() {
    std::ifstream ifs(cfg_path_, std::ios::binary);
    if (!ifs) {
        return {};
    }
    return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

inline bool TdApiAssemblyFixture::disable_config_write() {
    if (config_write_disabled_) {
        return true;
    }
    const std::filesystem::path configs_dir = cfg_path_.parent_path();
    const std::filesystem::path backup =
        configs_dir.parent_path() / (configs_dir.filename().string() + ".disabled_bak");
    std::error_code ec;
    std::filesystem::rename(configs_dir, backup, ec);
    if (ec) {
        return false;
    }
    {
        std::ofstream ofs(configs_dir, std::ios::binary | std::ios::trunc);
        if (!ofs.good()) {
            std::filesystem::rename(backup, configs_dir, ec);
            return false;
        }
        ofs << "config dir disabled for #931 save-failure test\n";
    }
    configs_backup_path_ = backup;
    config_write_disabled_ = true;
    return true;
}

inline void TdApiAssemblyFixture::restore_config_write() {
    if (!config_write_disabled_) {
        return;
    }
    const std::filesystem::path configs_dir = cfg_path_.parent_path();
    std::error_code ec;
    std::filesystem::remove(configs_dir, ec);
    std::filesystem::rename(configs_backup_path_, configs_dir, ec);
    config_write_disabled_ = false;
    configs_backup_path_.clear();
}

inline std::vector<dztrader::AccountStatus> TdApiAssemblyFixture::account_status_frames() {
    drain_frames();
    std::vector<dztrader::AccountStatus> out;
    for (const auto& frame : frames_) {
        const shm::FrameView view{frame.get()};
        if (view.type() == dztrader::FRAME_ACCOUNT_STATUS) {
            out.push_back(view.payload<dztrader::AccountStatus>());
        }
    }
    return out;
}

inline std::vector<dztrader::OrderReport> TdApiAssemblyFixture::order_report_frames() {
    drain_frames();
    std::vector<dztrader::OrderReport> out;
    for (const auto& frame : frames_) {
        const shm::FrameView view{frame.get()};
        if (view.type() == dztrader::FRAME_ORDER_REPORT) {
            out.push_back(view.payload<dztrader::OrderReport>());
        }
    }
    return out;
}

inline std::vector<dztrader::TradeReport> TdApiAssemblyFixture::trade_report_frames() {
    drain_frames();
    std::vector<dztrader::TradeReport> out;
    for (const auto& frame : frames_) {
        const shm::FrameView view{frame.get()};
        if (view.type() == dztrader::FRAME_TRADE_REPORT) {
            out.push_back(view.payload<dztrader::TradeReport>());
        }
    }
    return out;
}

inline std::size_t TdApiAssemblyFixture::count_frames(dztrader::FrameType type) {
    drain_frames();
    std::size_t count = 0;
    for (const auto& frame : frames_) {
        if (shm::FrameView{frame.get()}.type() == type) {
            ++count;
        }
    }
    return count;
}

inline bool TdApiAssemblyFixture::has_ext_inst_frame(dztrader::FrameType type,
                                                     const std::string& instance_id) {
    drain_frames();
    for (const auto& frame : frames_) {
        const shm::FrameView view{frame.get()};
        if (view.type() == type && instance_id == view.ext_inst_id()) {
            return true;
        }
    }
    return false;
}

inline int64_t TdApiAssemblyFixture::scalar_int(const std::string& sql) {
    SQLite::Database db(trade_db_path_, SQLite::OPEN_READONLY);
    db.exec("PRAGMA busy_timeout=5000");
    SQLite::Statement query(db, sql);
    if (query.executeStep()) {
        return query.getColumn(0).getInt64();
    }
    return 0;
}

inline std::string TdApiAssemblyFixture::scalar_text(const std::string& sql) {
    SQLite::Database db(trade_db_path_, SQLite::OPEN_READONLY);
    db.exec("PRAGMA busy_timeout=5000");
    SQLite::Statement query(db, sql);
    if (query.executeStep()) {
        return query.getColumn(0).getString();
    }
    return {};
}

inline double TdApiAssemblyFixture::scalar_double(const std::string& sql) {
    SQLite::Database db(trade_db_path_, SQLite::OPEN_READONLY);
    db.exec("PRAGMA busy_timeout=5000");
    SQLite::Statement query(db, sql);
    if (query.executeStep()) {
        return query.getColumn(0).getDouble();
    }
    return 0.0;
}

inline void TdApiAssemblyFixture::stop_run_thread() {
    if (!run_thread_.joinable()) {
        return;
    }
    shutdown_flag_.store(true, std::memory_order_relaxed);
    if (event_sem_ != nullptr) {
        event_sem_->notify();
    }
    run_thread_.join();
}

inline void TdApiAssemblyFixture::shutdown_via_frame_and_join() {
    ASSERT_NE(api_, nullptr);
    ASSERT_TRUE(write_shutdown_frame());
    if (run_thread_.joinable()) {
        run_thread_.join();
    }
    EXPECT_FALSE(run_exception_.load(std::memory_order_relaxed))
        << "TdApi::run() threw an exception; see test log";
}

}  // namespace dztrader::ctp::test

#endif  // DZTRADER_CTP_TESTS_TD_API_ASSEMBLY_FIXTURE_H_
