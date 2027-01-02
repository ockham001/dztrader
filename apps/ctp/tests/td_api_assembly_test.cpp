// TdApi 真实装配测试（#911；spec #905 用户故事 22–24 / AC「1–2 条经真实 TdSpi → 事件队列 →
// TdApi 公开边界的装配用例」；#931 追加交易账户修改密码场景，见文件后半）。
//
// 装配边界（全部走生产公开入口与真实通道帧，不新增任何 `TdApi` 测试方法）：
// - 事件通道：真实 `shm::ChannelMeta` / `MultiWriter` / `Reader`；入站用真实帧
//   `dztrader::FRAME_TD_CONNECT` / `dztrader::FRAME_TD_DISCONNECT` / `dztrader::FRAME_TD_ORDER_REQ`
//   / `dztrader::FRAME_SHUTDOWN`，出站断言真实写出的 `dztrader::FRAME_TD_RTN_STATUS` /
//   `dztrader::FRAME_ACCOUNT_STATUS` / `dztrader::FRAME_ORDER_REPORT` /
//   `dztrader::FRAME_TRADE_REPORT` 帧。
// - 会话与回调：`TdApi` 走生产无工厂路径 → `AccountSession::open()` 调静态
//   `CThostFtdcTraderApi::CreateFtdcTraderApi`（链假期假 CTP 库）→ 真实 `TdSpi` 注册并
//   把回调事件 push 进共享 MPMC 队列 → `TdApi::run()` 的 `process_event` / `dispatch`
//   路由到 `AccountSession`。测试端经 `factory_backend()` 的请求记录与 `registered_spi`
//   验证生产 `open()` / `disconnect()`（`RegisterSpi` / `RegisterFront` / `Init` / `Release`）。
// - 本文件 2 条用例：① 连接 → 认证 → 登录 → 结算确认 → 查询链 → Ready → 断开（生产
//   `open()`/`disconnect()` 间接覆盖）；② 真实 `TD_ORDER_REQ` 帧经 `place_order` 出站到
//   假 CTP 库，真实 `TdSpi` 的 `OnRtnOrder`/`OnRtnTrade` 经队列与 `TdApi` 分发写出
//   `ORDER_REPORT`/`TRADE_REPORT` 帧并落库。
// - 线程与等待：`TdApi::run()` 是生产阻塞入口，用独立线程驱动；等待全部为有界条件等待 +
//   事件通道信号量唤醒（不使用 `sleep_for` 作同步）。

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/spdlog.h>

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/core_struct.h>
#include <dztrader/types.h>
#include <dztrader/date_time/date.h>
#include <dztrader/platform/td_account_ops.h>
#include <dztrader/structs.h>

#include "td_api_assembly_fixture.h"

namespace dztrader::ctp {
namespace {

using test::TdApiAssemblyFixture;

/// 捕获默认 logger 输出（断言改密日志不含密码值；#931）。
class MemoryLogSink : public spdlog::sinks::base_sink<std::mutex> {
public:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        spdlog::memory_buf_t formatted;
        formatter_->format(msg, formatted);
        text_.append(formatted.data(), formatted.size());
    }
    void flush_() override {}
    [[nodiscard]] std::string text() {
        std::lock_guard<std::mutex> lock(mutex_);
        return text_;
    }

private:
    std::string text_;
};

class ScopedDefaultLoggerSink {
public:
    explicit ScopedDefaultLoggerSink(bool enable_debug = false)
        : sink_(std::make_shared<MemoryLogSink>()) {
        if (auto logger = spdlog::default_logger()) {
            previous_level_ = logger->level();
            if (enable_debug) {
                logger->set_level(spdlog::level::debug);
                level_changed_ = true;
            }
            logger->sinks().push_back(sink_);
        }
    }
    ~ScopedDefaultLoggerSink() {
        if (auto logger = spdlog::default_logger()) {
            auto& sinks = logger->sinks();
            sinks.erase(std::remove(sinks.begin(), sinks.end(), sink_), sinks.end());
            if (level_changed_) {
                logger->set_level(previous_level_);
            }
        }
    }
    ScopedDefaultLoggerSink(const ScopedDefaultLoggerSink&) = delete;
    ScopedDefaultLoggerSink& operator=(const ScopedDefaultLoggerSink&) = delete;
    [[nodiscard]] std::string text() const { return sink_->text(); }

private:
    std::shared_ptr<MemoryLogSink> sink_;
    spdlog::level::level_enum previous_level_ = spdlog::level::info;
    bool level_changed_ = false;
};

class TdApiAssemblyTest : public TdApiAssemblyFixture {
protected:
    platform::PasswordUpdateReq make_password_req(const std::string& password_type,
                                                  const std::string& old_password,
                                                  const std::string& new_password,
                                                  int32_t request_id,
                                                  const std::string& currency_id = {}) const {
        platform::PasswordUpdateReq req;
        req.account_id = kAccountId;
        req.password_type = password_type;
        req.old_password = old_password;
        req.new_password = new_password;
        req.currency_id = currency_id;
        req.request_id = request_id;
        return req;
    }

    platform::TransferReq make_transfer_req(
        const std::string& trade_code,
        double amount,
        int32_t request_id,
        const std::string& bank_id = "1",
        const std::string& bank_account = "6222020200112233") const {
        platform::TransferReq req;
        req.account_id = kAccountId;
        req.trade_code = trade_code;
        req.bank_id = bank_id;
        req.bank_account = bank_account;
        req.bank_password = "bank-secret-932";
        req.future_password = "future-secret-932";
        req.currency_id = "CNY";
        req.trade_amount = amount;
        req.cust_type = 0;
        req.request_id = request_id;
        return req;
    }

    static CThostFtdcReqTransferField make_req_transfer_field(
        const std::string& trade_code,
        double amount,
        int32_t echoed_request_id,
        const std::string& bank_id = "1",
        const std::string& bank_account = "6222020200112233",
        const std::string& currency_id = "CNY",
        char cust_type = THOST_FTDC_CT_Person) {
        CThostFtdcReqTransferField f{};
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.TradeCode, trade_code);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.BankID, bank_id);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.BankAccount, bank_account);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.CurrencyID, currency_id);
        f.CustType = cust_type;
        f.TradeAmount = amount;
        f.RequestID = echoed_request_id;
        return f;
    }

    static CThostFtdcRspTransferField make_rtn_transfer_field(
        const std::string& trade_code,
        double amount,
        int32_t echoed_request_id,
        int error_id = 0,
        char transfer_status = THOST_FTDC_TRFS_Normal,
        const std::string& error_msg = {},
        const char* trade_time = "10:11:12",
        const std::string& bank_id = "1",
        const std::string& bank_account = "6222020200112233",
        const std::string& currency_id = "CNY",
        char cust_type = THOST_FTDC_CT_Person) {
        CThostFtdcRspTransferField f{};
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.TradeCode, trade_code);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.BankID, bank_id);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.BankAccount, bank_account);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.CurrencyID, currency_id);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.TradeTime, trade_time);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.ErrorMsg, error_msg);
        f.CustType = cust_type;
        f.TradeAmount = amount;
        f.RequestID = echoed_request_id;
        f.ErrorID = error_id;
        f.TransferStatus = transfer_status;
        return f;
    }

    static CThostFtdcRspInfoField make_rsp_info(int error_id, const std::string& message) {
        CThostFtdcRspInfoField info{};
        info.ErrorID = error_id;
        test::td_api_assembly_fixture_internal::copy_fixed_text(info.ErrorMsg, message);
        return info;
    }

    /// #936 银行发起转账回调字段（流水号/日期/时间由 plate_serial 派生，保证事件键稳定可区分）。
    static CThostFtdcRspTransferField make_bank_event_transfer_field(
        const std::string& trade_code,
        double amount,
        int plate_serial,
        int error_id = 0,
        const std::string& error_msg = {},
        char transfer_status = THOST_FTDC_TRFS_Normal,
        const char* trade_time = "10:10:00",
        const std::string& bank_password = {},
        const std::string& future_password = {}) {
        CThostFtdcRspTransferField f{};
        const std::string serial = std::to_string(plate_serial);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.TradeCode, trade_code);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.TradeDate, "20261009");
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.TradeTime, trade_time);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.BankSerial, "BS" + serial);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.ErrorMsg, error_msg);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.BankPassWord, bank_password);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.Password, future_password);
        f.PlateSerial = plate_serial;
        f.FutureSerial = plate_serial + 100;
        f.TradeAmount = amount;
        f.ErrorID = error_id;
        f.TransferStatus = transfer_status;
        return f;
    }

    /// #936 冲正结果回调字段（被冲正/冲正流水号由 plate_repeal_serial 派生）。
    static CThostFtdcRspRepealField make_bank_event_repeal_field(
        const std::string& trade_code,
        double amount,
        int plate_repeal_serial,
        int error_id = 0,
        const std::string& error_msg = {},
        char transfer_status = THOST_FTDC_TRFS_Normal,
        const char* trade_time = "10:20:00",
        const std::string& bank_password = {},
        const std::string& future_password = {}) {
        CThostFtdcRspRepealField f{};
        const std::string serial = std::to_string(plate_repeal_serial);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.TradeCode, trade_code);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.TradeDate, "20261009");
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.TradeTime, trade_time);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.BankRepealSerial, "BR" + serial);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.BankSerial, "BS" + serial);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.ErrorMsg, error_msg);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.BankPassWord, bank_password);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.Password, future_password);
        f.PlateRepealSerial = plate_repeal_serial;
        f.FutureRepealSerial = plate_repeal_serial + 100;
        f.PlateSerial = plate_repeal_serial + 200;
        f.FutureSerial = plate_repeal_serial + 300;
        f.RepealTimeInterval = 10;
        f.RepealedTimes = 1;
        f.TradeAmount = amount;
        f.ErrorID = error_id;
        f.TransferStatus = transfer_status;
        return f;
    }

    /// #936 手工冲正错误回报回显请求字段（可带密码以验证脱敏）。
    static CThostFtdcReqRepealField make_bank_event_req_repeal_field(
        const std::string& trade_code,
        double amount,
        int plate_repeal_serial,
        const std::string& bank_password = {},
        const std::string& future_password = {}) {
        CThostFtdcReqRepealField f{};
        const std::string serial = std::to_string(plate_repeal_serial);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.TradeCode, trade_code);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.TradeDate, "20261009");
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.TradeTime, "10:30:00");
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.BankRepealSerial, "BR" + serial);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.BankSerial, "BS" + serial);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.BankPassWord, bank_password);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.Password, future_password);
        f.PlateRepealSerial = plate_repeal_serial;
        f.FutureRepealSerial = plate_repeal_serial + 100;
        f.PlateSerial = plate_repeal_serial + 200;
        f.FutureSerial = plate_repeal_serial + 300;
        f.RepealTimeInterval = 10;
        f.RepealedTimes = 1;
        f.TradeAmount = amount;
        f.TransferStatus = THOST_FTDC_TRFS_Normal;
        return f;
    }

    /// 等待并返回第 index 笔转账请求的 CTP nRequestID（0 = 超时/不存在）。
    int wait_transfer_ctp_id(bool deposit, std::size_t index = 0) {
        int ctp_id = 0;
        const bool ok = wait_until([this, deposit, index, &ctp_id] {
            auto guard = backend().lock();
            const auto& vec = deposit ? backend().from_bank_to_future_requests
                                      : backend().from_future_to_bank_requests;
            if (vec.size() <= index) {
                return false;
            }
            ctp_id = vec[index].request_id;
            return true;
        });
        return ok ? ctp_id : 0;
    }

    platform::BankBalanceReq make_bank_balance_req(
        int32_t request_id,
        const std::string& bank_id = "1",
        const std::string& bank_account = "6222020300112233",
        const std::string& currency_id = "CNY",
        int32_t cust_type = 0) const {
        platform::BankBalanceReq req;
        req.request_id = request_id;
        req.account_id = kAccountId;
        req.bank_id = bank_id;
        req.bank_account = bank_account;
        req.bank_password = "bank-secret-934";
        req.future_password = "future-secret-934";
        req.currency_id = currency_id;
        req.cust_type = cust_type;
        return req;
    }

    static CThostFtdcReqQueryAccountField make_req_query_account_field(
        int32_t echoed_request_id,
        const std::string& bank_id = "1",
        const std::string& bank_account = "6222020300112233",
        const std::string& currency_id = "CNY",
        char cust_type = THOST_FTDC_CT_Person,
        const std::string& bank_password = {},
        const std::string& future_password = {}) {
        CThostFtdcReqQueryAccountField f{};
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.TradeCode, "204002");
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.BankID, bank_id);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.BankAccount, bank_account);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.CurrencyID, currency_id);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.BankPassWord, bank_password);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.Password, future_password);
        f.CustType = cust_type;
        f.RequestID = echoed_request_id;
        return f;
    }

    static CThostFtdcNotifyQueryAccountField make_rtn_query_account_field(
        int32_t echoed_request_id,
        double bank_use_amount,
        double bank_fetch_amount,
        int error_id = 0,
        const std::string& error_msg = {},
        const char* trade_time = "10:11:12",
        const std::string& bank_id = "1",
        const std::string& bank_account = "6222020300112233",
        const std::string& currency_id = "CNY",
        char cust_type = THOST_FTDC_CT_Person,
        const std::string& bank_password = {},
        const std::string& future_password = {}) {
        CThostFtdcNotifyQueryAccountField f{};
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.BankID, bank_id);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.BankAccount, bank_account);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.CurrencyID, currency_id);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.BankPassWord, bank_password);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.Password, future_password);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.TradeTime, trade_time);
        test::td_api_assembly_fixture_internal::copy_fixed_text(f.ErrorMsg, error_msg);
        f.CustType = cust_type;
        f.BankUseAmount = bank_use_amount;
        f.BankFetchAmount = bank_fetch_amount;
        f.RequestID = echoed_request_id;
        f.ErrorID = error_id;
        return f;
    }

    int wait_bank_balance_ctp_id(std::size_t index = 0) {
        int ctp_id = 0;
        const bool ok = wait_until([this, index, &ctp_id] {
            auto guard = backend().lock();
            if (backend().query_bank_balance_requests.size() <= index) {
                return false;
            }
            ctp_id = backend().query_bank_balance_requests[index].request_id;
            return true;
        });
        return ok ? ctp_id : 0;
    }

    /// Ready 翻转帧束结算判据（#1427）：事件 dispatch 写 NOTIFY_TD_CONNECTED / ACCOUNT_STATUS，
    /// 随后主循环 sweep 的 update_status 按序写 FRAME_TD_RTN_STATUS(Ready) → FRAME_RTN_PROGRESS。
    /// 只等 state=Ready 时尾帧 RTN_PROGRESS 可能尚未落帧，frames_ 基线会漏 1 帧（修复前 CI 实得
    /// 34 / 期望 33、:3259）；按通道顺序确认 Ready 状态帧之后已出现配套进度帧（可观察判据，
    /// 无固定 sleep / 不放大等待窗口）。
    [[nodiscard]] bool ready_transition_frames_settled() const {
        bool ready_status_seen = false;
        for (const auto& frame : frames_) {
            const shm::FrameView view{frame.get()};
            if (view.type() == dztrader::FRAME_TD_RTN_STATUS &&
                std::string_view(view.ext_inst_id()) == kAccountId) {
                ready_status_seen = false;
                const auto* data = view.ext_inst_payload();
                const auto size = view.ext_inst_payload_size();
                try {
                    const auto status =
                        nlohmann::json::parse(reinterpret_cast<const char*>(data),
                                              reinterpret_cast<const char*>(data) + size);
                    ready_status_seen = status.value("state", std::string()) == "Ready";
                } catch (...) {
                    // 非 JSON 状态帧不参与判定（不掩盖后续帧扫描）。
                }
            } else if (ready_status_seen && view.type() == dztrader::FRAME_RTN_PROGRESS &&
                       std::string_view(view.ext_inst_id()) == kAccountId) {
                return true;
            }
        }
        return false;
    }

    /// 等待 Ready 首查（转账流水）完成并交付其回调，并等 Ready 翻转帧束（TD_RTN_STATUS →
    /// RTN_PROGRESS）全部落帧，避免后续计数断言被首查 / 尾帧干扰（#1427）。
    void settle_ready_first_queries() {
        ASSERT_TRUE(wait_until([this] {
            auto guard = backend().lock();
            return backend().transfer_serial_query_requests.size() >= 1u;
        }));
        ASSERT_TRUE(pump_until([this] { return backend().pending_callback_count() == 0; }));
        ASSERT_TRUE(wait_until([this] { return ready_transition_frames_settled(); }))
            << "ready transition status/progress frame pair must settle before frame baseline";
    }

    /// 有界泵：交替交付测试后端回调与检查谓词（直到谓词成立或超时）。
    template <typename Predicate>
    bool pump_until(Predicate&& predicate,
                    std::chrono::milliseconds timeout = std::chrono::seconds(20)) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;) {
            drain_frames();
            if (predicate()) {
                return true;
            }
            const std::size_t delivered = deliver_pending_callbacks();
            drain_frames();
            if (predicate()) {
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

    [[nodiscard]] std::vector<nlohmann::json> notify_ui_with_message(std::string_view substring) {
        std::vector<nlohmann::json> matched;
        for (const auto& notify : notify_ui_frames()) {
            if (notify.value("message", std::string()).find(substring) != std::string::npos) {
                matched.push_back(notify);
            }
        }
        return matched;
    }

    /// 运行期查询失败通知（#1383）：准备期把运行期查询返回码置 -1 后，银行事件置脏的
    /// 资金刷新 / 转账流水查询重试耗尽会各发一条 ERROR 通知帧（《帧契约：TD 数据同步》）。
    /// 它们不是银行回调自身输出，通知语义断言与 frames_ 计数前必须先等其稳定并剔除。
    static constexpr std::string_view kRuntimeFundFailureNotifyPrefix = "资金刷新失败";
    static constexpr std::string_view kRuntimeTransferSerialFailureNotifyPrefix =
        "转账流水查询失败";

    /// 该通知 message 命中的运行期失败通知种类（资金刷新失败 / 转账流水查询失败）。
    [[nodiscard]] static std::pair<bool, bool> runtime_query_failure_notify_kinds(
        const nlohmann::json& notify) {
        const std::string message = notify.value("message", std::string());
        return {message.rfind(kRuntimeFundFailureNotifyPrefix, 0) == 0,
                message.rfind(kRuntimeTransferSerialFailureNotifyPrefix, 0) == 0};
    }

    [[nodiscard]] static bool is_runtime_query_failure_notify(const nlohmann::json& notify) {
        const auto [fund, transfer_serial] = runtime_query_failure_notify_kinds(notify);
        return fund || transfer_serial;
    }

    /// 银行回调业务通知（剔除准备期运行期查询失败通知）：银行事件语义断言只看这些帧。
    [[nodiscard]] std::vector<nlohmann::json> business_notify_ui_frames() {
        std::vector<nlohmann::json> out;
        for (const auto& notify : notify_ui_frames()) {
            if (!is_runtime_query_failure_notify(notify)) {
                out.push_back(notify);
            }
        }
        return out;
    }

    /// 已落帧的运行期查询失败通知条数（资金刷新 / 转账流水各一条，5 分钟限频）。
    [[nodiscard]] std::size_t runtime_query_failure_notify_count() {
        std::size_t count = 0;
        for (const auto& notify : notify_ui_frames()) {
            if (is_runtime_query_failure_notify(notify)) {
                ++count;
            }
        }
        return count;
    }

    /// 可观察判据（docs/agents/flaky-tests.md 规则 4）：置 -1 后银行事件置脏的两条运行期
    /// 查询都重试耗尽并落帧即视为稳定；帧计数断言前等待它，不靠固定 sleep / 放大窗口。
    void settle_runtime_query_failure_notifies() {
        ASSERT_TRUE(wait_until([this] {
            bool fund = false;
            bool transfer_serial = false;
            for (const auto& notify : notify_ui_frames()) {
                const auto [matched_fund, matched_transfer_serial] =
                    runtime_query_failure_notify_kinds(notify);
                fund = fund || matched_fund;
                transfer_serial = transfer_serial || matched_transfer_serial;
            }
            return fund && transfer_serial;
        })) << "runtime query failure notifies must settle before frame count assertions";
    }

    /// 模拟前置断线 → 自动重连并走真实 TdSpi 回调把登录链重新推进到 Ready。
    bool reconnect_after_front_disconnect() {
        backend().inject_front_disconnected(0);
        CThostFtdcTraderSpi* spi_ptr = spi();
        if (spi_ptr == nullptr) {
            ADD_FAILURE() << "reconnect requires a registered real TdSpi";
            return false;
        }
        // 流式取回并交付全部待泵回调（Ready 首查的转账流水空响应 #933 可能同时待泵）：
        // 断线回调必须恰好交付 1 条、并确认队列全部排空，不静默丢弃任何回调。
        std::size_t disconnect_callbacks = 0;
        while (auto callback =
                   backend().take_next_callback(std::numeric_limits<std::int64_t>::max())) {
            if (callback->kind == test::FakeCallbackKind::kFrontDisconnected) {
                ++disconnect_callbacks;
            }
            deliver_fake_callback_to_spi(*spi_ptr, *callback);
        }
        EXPECT_EQ(disconnect_callbacks, 1u)
            << "the injected front-disconnected callback must be delivered exactly once";
        EXPECT_EQ(backend().pending_callback_count(), 0u)
            << "all pending callbacks must be drained before awaiting Disconnected";
        if (!wait_until([this] { return latest_td_state() == "Disconnected"; })) {
            return false;
        }
        backend().inject_front_connected();
        return pump_callbacks_until_ready();
    }
};

TEST_F(TdApiAssemblyTest, ConnectLoginDisconnectCoverProductionOpenAndDisconnectThroughTdSpi) {
    // 生产 `open()` 间接覆盖：TD_CONNECT 帧 → TdApi::connect_account_by_id → AccountSession
    // 构造 → `open()` 经静态工厂创建假 API、GetApiVersion、RegisterSpi/RegisterFront/Init，
    // 随后登录链全部经真实 TdSpi 回调事件 + TdApi 主循环推进。
    ASSERT_TRUE(connect_and_login_to_ready())
        << "real TdSpi -> queue -> TdApi login chain must reach Ready (last state="
        << latest_td_state() << ")";

    // 请求记录/控制面字段由 TdApi 工作线程经假 CTP 库写入：读取时持后端锁（#911）。
    {
        auto guard = backend().lock();
        ASSERT_TRUE(backend().init_called) << "production open() must call Init()";
        ASSERT_NE(backend().registered_spi, nullptr)
            << "production open() must register the real TdSpi";
        ASSERT_EQ(backend().registered_fronts.size(), 1u);
        EXPECT_EQ(backend().registered_fronts.front(), std::string(kFrontendAddress));
        EXPECT_FALSE(backend().released);

        // 登录链的出站请求真的经过生产 `api_->Req*` 调用点（字段与请求号由假 CTP 库记录）。
        ASSERT_EQ(backend().authenticate_requests.size(), 1u);
        const auto& auth = backend().authenticate_requests.front();
        EXPECT_GT(auth.request_id, 0);
        EXPECT_EQ(std::string(auth.field.BrokerID), kBrokerId);
        EXPECT_EQ(std::string(auth.field.UserID), kAccountId);
        EXPECT_EQ(std::string(auth.field.AppID), "appid");
        EXPECT_EQ(std::string(auth.field.AuthCode), "authcode");

        ASSERT_EQ(backend().user_login_requests.size(), 1u);
        const auto& login = backend().user_login_requests.front();
        EXPECT_GT(login.request_id, auth.request_id);
        EXPECT_EQ(std::string(login.field.BrokerID), kBrokerId);
        EXPECT_EQ(std::string(login.field.UserID), kAccountId);
        EXPECT_EQ(std::string(login.field.Password), "secret");

        ASSERT_EQ(backend().settlement_confirm_requests.size(), 1u);
        EXPECT_EQ(std::string(backend().settlement_confirm_requests.front().field.BrokerID),
                  kBrokerId);
        EXPECT_EQ(std::string(backend().settlement_confirm_requests.front().field.InvestorID),
                  kAccountId);
        ASSERT_EQ(backend().instrument_query_requests.size(), 1u);
        ASSERT_EQ(backend().position_query_requests.size(), 1u);
        ASSERT_EQ(backend().trading_account_query_requests.size(), 1u);
        ASSERT_EQ(backend().settlement_info_query_requests.size(), 1u);
        EXPECT_GT(backend().instrument_query_requests.front().request_id, login.request_id);
        EXPECT_GT(backend().settlement_info_query_requests.front().request_id, login.request_id);
    }

    // 状态机/三态/健康度帧走真实 TdApi 写帧路径：Ready + 登录交易日 + GetApiVersion 值
    // （TdSpi::OnRspUserLogin 解析 TradingDay 的路径也由 status.date 间接验证）。
    const auto status = latest_td_status();
    ASSERT_TRUE(status.has_value());
    EXPECT_EQ(status->value("account_id", std::string()), kAccountId);
    EXPECT_EQ(status->value("state", std::string()), "Ready");
    EXPECT_EQ(status->value("date", std::string()), kTradingDayText);
    EXPECT_EQ(status->at("ext").value("api_version", std::string()), kApiVersion)
        << "production open() must read GetApiVersion() from the fake CTP library";
    EXPECT_TRUE(has_ext_inst_frame(dztrader::FRAME_NOTIFY_TD_CONNECTED, kAccountId));

    const int32_t expected_day =
        dztrader::Date::from_year_month_day(2026, 10, 9).days_since_epoch();
    bool saw_logging_in_account_status = false;
    bool saw_ready_account_status = false;
    for (const auto& frame : account_status_frames()) {
        if (std::string(frame.account_id) != kAccountId ||
            std::string(frame.gateway_name) != kGatewayName) {
            continue;
        }
        if (frame.state == dztrader::AccountState::LoggingIn) {
            saw_logging_in_account_status = true;
        }
        if (frame.state == dztrader::AccountState::Ready) {
            saw_ready_account_status = true;
            EXPECT_EQ(frame.date, dztrader::Date{expected_day});
        }
    }
    EXPECT_TRUE(saw_logging_in_account_status) << "connect must push LoggingIn account status";
    EXPECT_TRUE(saw_ready_account_status);

    // 生产 `disconnect()` 间接覆盖：TD_DISCONNECT 帧 → disconnect_account_by_id →
    // AccountSession::disconnect()（RegisterSpi(nullptr) + Release）→ 推 Offline 终态。
    ASSERT_TRUE(write_disconnect_frame());
    ASSERT_TRUE(wait_until([this] {
        auto guard = backend().lock();
        return backend().released && backend().registered_spi == nullptr;
    })) << "disconnect must call RegisterSpi(nullptr) + Release";
    {
        auto guard = backend().lock();
        EXPECT_TRUE(backend().released);
        EXPECT_EQ(backend().registered_spi, nullptr);
    }
    // 断连终态由 update_status 依次写出 RTN_TD_STATUS(Idle) 与 ACCOUNT_STATUS(Offline)；
    // 只等 Idle 可能在 ACCOUNT_STATUS 落帧之前返回（#1388）。按 docs/agents/flaky-tests.md
    // 规则 4 有界等待可观察判据（Idle + 该账户最后一条 ACCOUNT_STATUS 为 Offline）成立，
    // 断言保留、不放大固定等待。
    auto last_account_status_offline = [this] {
        bool offline = false;
        for (const auto& frame : account_status_frames()) {
            if (std::string(frame.account_id) == kAccountId) {
                offline = (frame.state == dztrader::AccountState::Offline);
            }
        }
        return offline;
    };
    ASSERT_TRUE(wait_until([this, &last_account_status_offline] {
        return latest_td_state() == "Idle" && last_account_status_offline();
    })) << "disconnect must push Idle + ACCOUNT_STATUS Offline (last state="
        << latest_td_state() << ")";

    const bool disconnected_offline = last_account_status_offline();
    EXPECT_TRUE(disconnected_offline) << "last ACCOUNT_STATUS for the account must be Offline";
    EXPECT_EQ(latest_td_state(), "Idle");

    // 真实 dztrader::FRAME_SHUTDOWN 帧结束生产主循环。
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, OrderFrameAndRealTdSpiReportsThroughTdApiWriteShmAndPersist) {
    ASSERT_TRUE(connect_and_login_to_ready())
        << "login chain must reach Ready before order flow (last state=" << latest_td_state()
        << ")";

    // 真实 TD_ORDER_REQ 事件通道帧 → TdApi::on_order_req → place_order → ReqOrderInsert。
    ASSERT_TRUE(write_order_req(test::make_order_req(9001, 1)));
    ASSERT_TRUE(wait_until([this] {
        auto guard = backend().lock();
        return backend().order_insert_requests.size() == 1;
    })) << "TD_ORDER_REQ frame must reach the real ReqOrderInsert call site";
    CThostFtdcInputOrderField input{};
    int request_id = 0;
    {
        auto guard = backend().lock();
        input = backend().order_insert_requests.front().field;
        request_id = backend().order_insert_requests.front().request_id;
    }
    EXPECT_GT(request_id, 0);
    EXPECT_EQ(std::string(input.BrokerID), kBrokerId);
    EXPECT_EQ(std::string(input.InvestorID), kAccountId);
    EXPECT_EQ(std::string(input.InstrumentID), "IF2506");
    EXPECT_EQ(std::string(input.ExchangeID), "CFFEX");
    EXPECT_EQ(input.VolumeTotalOriginal, 1);
    EXPECT_DOUBLE_EQ(input.LimitPrice, 3900.0);
    EXPECT_EQ(input.Direction, THOST_FTDC_D_Buy);
    EXPECT_EQ(input.CombOffsetFlag[0], THOST_FTDC_OF_Open);
    EXPECT_EQ(input.OrderPriceType, THOST_FTDC_OPT_LimitPrice);
    EXPECT_GT(std::string(input.OrderRef).size(), 0u);

    // 真实 TdSpi::OnRtnOrder → 事件队列 → TdApi::dispatch → on_rtn_order → 批量 flush 写出
    // ORDER_REPORT 帧（不经过 TestHarness）。
    CThostFtdcOrderField order =
        test::make_rtn_order_for_input(input, THOST_FTDC_OST_NoTradeQueueing, 0, "    900001");
    ASSERT_NE(spi(), nullptr);
    spi()->OnRtnOrder(&order);
    ASSERT_TRUE(wait_until([this] {
        for (const auto& report : order_report_frames()) {
            if (report.order_id == 9001) {
                return true;
            }
        }
        return false;
    })) << "real TdSpi::OnRtnOrder must produce an ORDER_REPORT frame through TdApi";
    {
        const auto orders = order_report_frames();
        bool matched = false;
        for (const auto& report : orders) {
            if (report.order_id != 9001) {
                continue;
            }
            matched = true;
            EXPECT_EQ(std::string(report.account_id), kAccountId);
            EXPECT_EQ(std::string(report.instrument_id), "IF2506");
            EXPECT_EQ(std::string(report.strategy_id), "strat1");
            EXPECT_EQ(report.status, dztrader::OrderStatus::NotTraded);
            EXPECT_EQ(report.volume, 1);
            EXPECT_DOUBLE_EQ(report.price, 3900.0);
        }
        EXPECT_TRUE(matched);
    }

    // 真实 TdSpi::OnRtnTrade 同理写出 TRADE_REPORT 并触发订单均价刷新帧。
    CThostFtdcTradeField trade = test::make_rtn_trade_for_input(input, "T9001", 1, 3900.0);
    spi()->OnRtnTrade(&trade);
    ASSERT_TRUE(wait_until([this] {
        bool saw_trade = false;
        bool saw_avg_refresh = false;
        for (const auto& report : trade_report_frames()) {
            if (std::string(report.trade_id) == "T9001") {
                saw_trade = true;
                EXPECT_EQ(report.order_id, 9001);
                EXPECT_EQ(std::string(report.account_id), kAccountId);
                EXPECT_EQ(std::string(report.instrument_id), "IF2506");
                EXPECT_EQ(std::string(report.strategy_id), "strat1");
                EXPECT_EQ(report.volume, 1);
                EXPECT_DOUBLE_EQ(report.price, 3900.0);
            }
        }
        for (const auto& report : order_report_frames()) {
            if (report.order_id == 9001 && report.avg_price == 3900.0) {
                saw_avg_refresh = true;
            }
        }
        return saw_trade && saw_avg_refresh;
    })) << "real TdSpi::OnRtnTrade must emit TRADE_REPORT and refresh ORDER_REPORT avg_price";

    // 公开可观察面（SQLite）：两路持久化经 TdApi 自有 PersistWriter 线程落库。
    ASSERT_TRUE(wait_until([this] {
        return scalar_int("SELECT COUNT(*) FROM trades WHERE trade_id='T9001'") == 1 &&
               scalar_int("SELECT COUNT(*) FROM orders WHERE order_id=9001") == 1;
    })) << "trade and order rows must be persisted by TdApi's persist writers";
    EXPECT_EQ(scalar_int("SELECT order_id FROM trades WHERE trade_id='T9001'"), 9001);
    EXPECT_EQ(scalar_text("SELECT strategy_id FROM trades WHERE trade_id='T9001'"), "strat1");
    EXPECT_EQ(scalar_text("SELECT account_id FROM trades WHERE trade_id='T9001'"), kAccountId);
    EXPECT_EQ(scalar_int("SELECT status FROM orders WHERE order_id=9001"),
              static_cast<int>(dztrader::OrderStatus::NotTraded));
    EXPECT_DOUBLE_EQ(scalar_double("SELECT avg_price FROM orders WHERE order_id=9001"), 3900.0);
    EXPECT_EQ(latest_td_state(), "Ready") << "order callbacks must not disturb Ready state";

    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, OrderRejectNotifyCarriesAccountIdPopupAndRawErrorThroughTdApi) {
    // 装配面接线核对（ADR 0093）：TdApi 构造 AccountSession 的 notify lambda 负责把账户
    // 维度写进 NOTIFY_UI payload；真实 TdSpi → 事件队列 → TdApi → AccountSession 路径上
    // 下单拒单通知必须带 account_id、popup=true、WARNING 与账户展示名回落/原始错误码。
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    const auto notify_before = notify_ui_frames().size();

    // input_order 缺失但 rsp_info 非零：仍通知（不造合约/订单引用占位）。
    CThostFtdcRspInfoField rsp = make_rsp_info(50, "close today position insufficient");
    ASSERT_NE(spi(), nullptr);
    spi()->OnErrRtnOrderInsert(nullptr, &rsp);
    ASSERT_TRUE(wait_until([this, notify_before] {
        return notify_ui_frames().size() == notify_before + 1;
    })) << "real OnErrRtnOrderInsert must produce a NOTIFY_UI frame";

    const auto notifies = notify_ui_frames();
    ASSERT_EQ(notifies.size(), notify_before + 1);
    const auto& n = notifies.back();
    EXPECT_EQ(n.value("level", std::string()), "warning");
    EXPECT_TRUE(n.value("popup", false));
    EXPECT_EQ(n.value("account_id", std::string()), kAccountId);
    EXPECT_EQ(n.value("message", std::string()),
              "下单被拒：账户 acc1 错误码 50：close today position insufficient");
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, NonReadyOrderRejectSuppressesNotifyUntilReadyThroughTdApi) {
    // #1226 账户阶段门：真实 TdSpi → 事件队列 → TdApi 路径下，登录链未 Ready（Confirming）
    // 收到 OnErrRtnOrderInsert 不产生 NOTIFY_UI 帧（只留既有 ERROR 日志与 DEBUG 抑制留痕）；
    // 进入 Ready 后再注入同一拒单，产生一条带 account_id、popup=true 与原始错误文本的通知帧。
    ScopedDefaultLoggerSink log_sink(/*enable_debug=*/true);
    ASSERT_TRUE(write_connect_frame());
    ASSERT_TRUE(wait_until([this] { return spi() != nullptr && latest_td_state() == "Connecting"; },
                           std::chrono::seconds(20)));
    ASSERT_NE(spi(), nullptr);
    spi()->OnFrontConnected();
    // 逐条交付认证 / 登录响应，停在 Confirming（结算确认响应尚未交付）。
    // 每条响应只在状态帧已到达「等待该响应」的状态后交付，再显式等待下一目标状态：
    // 状态帧由 TdApi 工作线程在事件批处理后统一发布，旧写法只等「状态有变化 / 尚未
    // Confirming」会被中间态帧满足，进而在帧仍滞后时把下一条回调（尤其结算确认响应）
    // 提前交给 TdSpi，使注入拒单时状态已越到 LoadingInstruments（#1286 / 同族 #1236）。
    // 夹具配置 auth_code 非空（见 SetUp），登录链会依次到达 Authenticating / LoggingIn /
    // Confirming。
    ASSERT_TRUE(wait_until([this] { return latest_td_state() == "Authenticating"; }))
        << "login chain must wait for authenticate response in Authenticating, state="
        << latest_td_state();
    ASSERT_TRUE(wait_until([this] { return backend().pending_callback_count() > 0; }))
        << "authenticate response callback must be pending, state=" << latest_td_state();
    ASSERT_TRUE(deliver_next_callback()) << "authenticate response callback must be deliverable";
    ASSERT_TRUE(wait_until([this] { return latest_td_state() == "LoggingIn"; }))
        << "login chain must wait for login response in LoggingIn, state=" << latest_td_state();
    ASSERT_TRUE(wait_until([this] { return backend().pending_callback_count() > 0; }))
        << "login response callback must be pending, state=" << latest_td_state();
    ASSERT_TRUE(deliver_next_callback()) << "login response callback must be deliverable";
    ASSERT_TRUE(wait_until([this] { return latest_td_state() == "Confirming"; }))
        << "login chain must stop at Confirming before delivering settlement confirm response, "
           "state="
        << latest_td_state();
    ASSERT_EQ(latest_td_state(), "Confirming")
        << "login chain must stop at Confirming before delivering settlement confirm response";

    drain_frames();
    const std::size_t notify_before = notify_ui_frames().size();
    CThostFtdcRspInfoField rsp = make_rsp_info(50, "close today position insufficient");

    // 登录链尚未 Ready（Confirming）：异步下单错误回报不得产生 NOTIFY_UI 帧。
    ASSERT_TRUE(spi() != nullptr);
    spi()->OnErrRtnOrderInsert(nullptr, &rsp);
    ASSERT_TRUE(wait_until([this, &log_sink] {
        return log_sink.text().find(
                   "td order rejected notify suppressed | account=acc1 state=Confirming "
                   "popup=true") != std::string::npos;
    })) << log_sink.text();
    drain_frames();
    EXPECT_EQ(notify_ui_frames().size(), notify_before)
        << "non-Ready reject must not produce NOTIFY_UI through TdApi";
    EXPECT_EQ(latest_td_state(), "Confirming");
    const std::string non_ready_logs = log_sink.text();
    EXPECT_NE(non_ready_logs.find("td err rtn order insert | account=acc1 error_id=50 "
                                  "error_msg=\"close today position insufficient\""),
              std::string::npos)
        << "existing TdSpi ERROR log must stay";
    EXPECT_NE(non_ready_logs.find("td err rtn order insert, no input_order | account=acc1 "
                                  "error_id=50 error=\"close today position insufficient\""),
              std::string::npos)
        << "existing OrderManager ERROR log must stay";
    EXPECT_NE(non_ready_logs.find(
                  "td order rejected notify suppressed | account=acc1 state=Confirming popup=true"),
              std::string::npos)
        << "suppression must leave a DEBUG trace with account, state and popup";

    // 交付结算确认响应并收完登录链，进入 Ready 后再注入同一拒单 → 产生一条通知帧。
    ASSERT_TRUE(wait_until([this] { return backend().pending_callback_count() > 0; }))
        << "settlement confirm response must be pending";
    ASSERT_TRUE(deliver_next_callback()) << "settlement confirm response must be deliverable";
    ASSERT_TRUE(pump_callbacks_until_ready()) << latest_td_state();
    drain_frames();
    const std::size_t notify_ready_before = notify_ui_frames().size();
    ASSERT_TRUE(spi() != nullptr);
    spi()->OnErrRtnOrderInsert(nullptr, &rsp);
    ASSERT_TRUE(wait_until([this, notify_ready_before] {
        return notify_ui_frames().size() == notify_ready_before + 1;
    })) << "real OnErrRtnOrderInsert must produce a NOTIFY_UI frame once Ready";
    const auto notifies = notify_ui_frames();
    ASSERT_EQ(notifies.size(), notify_ready_before + 1);
    const auto& n = notifies.back();
    EXPECT_EQ(n.value("level", std::string()), "warning");
    EXPECT_TRUE(n.value("popup", false));
    EXPECT_EQ(n.value("account_id", std::string()), kAccountId);
    EXPECT_EQ(n.value("message", std::string()),
              "下单被拒：账户 acc1 错误码 50：close today position insufficient");
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, NoSessionOrderReqEmitsWarnNotifyWithAccountIdAndKeepsRejectRow) {
    // #1310 / ADR 0098：账户已配置但无运行中会话时收到 TD_ORDER_REQ——既有 ORDER_REPORT
    // 拒绝帧与落库（「账户未连接」）保持不动，同时补齐一条 NOTIFY_UI：WARNING、popup=false
    // （本地状态类只进消息中心）、payload 显式带 account_id，正文含账户/合约/订单号/原因；
    // 通知恰好 1 条，不伪造额外委托行（orders 该 order_id 仅 1 行）。
    const std::size_t notify_before = notify_ui_frames().size();
    const std::size_t report_before = order_report_frames().size();

    ASSERT_TRUE(write_order_req(test::make_order_req(9001, 1)));
    ASSERT_TRUE(wait_until([this, report_before] {
        return order_report_frames().size() == report_before + 1;
    })) << "no-session TD_ORDER_REQ must keep emitting the existing ORDER_REPORT reject frame";
    ASSERT_TRUE(
        wait_until([this, notify_before] { return notify_ui_frames().size() == notify_before + 1; },
                   std::chrono::seconds(10)))
        << "no-session TD_ORDER_REQ must additionally emit one NOTIFY_UI frame (#1310)";

    const auto notifies = notify_ui_frames();
    ASSERT_EQ(notifies.size(), notify_before + 1)
        << "each no-session order reject must produce exactly one notification";
    const auto& n = notifies.back();
    EXPECT_EQ(n.value("level", std::string()), "warning");
    EXPECT_FALSE(n.value("popup", true));
    EXPECT_EQ(n.value("account_id", std::string()), kAccountId);
    const std::string message = n.value("message", std::string());
    EXPECT_NE(message.find("下单失败"), std::string::npos) << message;
    EXPECT_NE(message.find("账户 acc1"), std::string::npos) << message;
    EXPECT_NE(message.find("IF2506"), std::string::npos) << message;
    EXPECT_NE(message.find("9001"), std::string::npos) << message;
    EXPECT_NE(message.find("账户未连接"), std::string::npos) << message;
    EXPECT_EQ(message.find("（acc1）"), std::string::npos)
        << "display name falls back to account id, so it must not be repeated: " << message;

    const auto reports = order_report_frames();
    ASSERT_EQ(reports.size(), report_before + 1)
        << "the no-session reject must not fabricate extra order reports";
    const auto& report = reports.back();
    EXPECT_EQ(report.order_id, 9001);
    EXPECT_EQ(report.status, dztrader::OrderStatus::Rejected);
    EXPECT_EQ(std::string(report.remark), "账户未连接");

    // 既有语义：无会话拒单仍落 orders 一行（status=REJECTED、remark=账户未连接）。
    ASSERT_TRUE(wait_until([this] {
        return scalar_int("SELECT COUNT(*) FROM orders WHERE order_id=9001") == 1;
    })) << "the existing no-session reject row must still be persisted";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM orders WHERE order_id=9001"), 1)
        << "a reject must not fabricate an extra order row";
    EXPECT_EQ(scalar_int("SELECT status FROM orders WHERE order_id=9001"),
              static_cast<int>(dztrader::OrderStatus::Rejected));
    EXPECT_EQ(scalar_text("SELECT remark FROM orders WHERE order_id=9001"), "账户未连接");
    EXPECT_EQ(notify_ui_frames().size(), notify_before + 1)
        << "persistence must not emit a second notification";

    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, UnmatchedRspErrorLogsStateAndDoesNotNotify) {
    // #1310 / ADR 0098 决策 5：OnRspError 未匹配请求只补可检索 WARN（账户/状态/请求号/
    // 错误码/原文），本轮不发 NOTIFY_UI（实盘确认存在可捕获原因后再评估）。
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    ScopedDefaultLoggerSink log_sink;
    drain_frames();
    const std::size_t notify_before = notify_ui_frames().size();

    CThostFtdcRspInfoField rsp = make_rsp_info(77, "unmatched request detail");
    ASSERT_NE(spi(), nullptr);
    spi()->OnRspError(&rsp, /*request_id=*/424242, /*bIsLast=*/true);
    ASSERT_TRUE(wait_until([this, &log_sink] {
        return log_sink.text().find(
                   "td rsp error unmatched | account=acc1 state=Ready request_id=424242 "
                   "error_id=77") != std::string::npos;
    })) << log_sink.text();
    const std::string logs = log_sink.text();
    EXPECT_NE(logs.find("error=\"unmatched request detail\""), std::string::npos) << logs;
    drain_frames();
    EXPECT_EQ(notify_ui_frames().size(), notify_before)
        << "unmatched OnRspError must not produce NOTIFY_UI";
    EXPECT_EQ(latest_td_state(), "Ready") << "unmatched error response must not disturb Ready";
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, StaleGenerationRspErrorLogsWarnWithoutNotify) {
    // #1310：断线让 generation 前进而查询代际仍是旧快照，迟到 OnRspError 仍被代际守卫丢弃
    // （不路由、不落库），但补一条可检索 WARN（账户/状态/请求号/错误码/原文），不发通知。
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    ScopedDefaultLoggerSink log_sink;
    ASSERT_NE(spi(), nullptr);
    spi()->OnFrontDisconnected(/*reason=*/0);
    ASSERT_TRUE(wait_until([this] { return latest_td_state() == "Disconnected"; }))
        << latest_td_state();
    drain_frames();
    const std::size_t notify_before = notify_ui_frames().size();

    CThostFtdcRspInfoField rsp = make_rsp_info(77, "stale generation detail");
    spi()->OnRspError(&rsp, /*request_id=*/424243, /*bIsLast=*/true);
    ASSERT_TRUE(wait_until([this, &log_sink] {
        return log_sink.text().find(
                   "td rsp error stale generation | account=acc1 "
                   "state=Disconnected request_id=424243 error_id=77") != std::string::npos;
    })) << log_sink.text();
    const std::string logs = log_sink.text();
    EXPECT_NE(logs.find("error=\"stale generation detail\""), std::string::npos) << logs;
    EXPECT_EQ(logs.find("td rsp error unmatched"), std::string::npos)
        << "a stale-generation error must be dropped by the guard, not routed as unmatched";
    drain_frames();
    EXPECT_EQ(notify_ui_frames().size(), notify_before)
        << "stale-generation OnRspError must not produce NOTIFY_UI";
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, RtnOrderStatusMsgLogsWarnWithoutNotify) {
    // #1310 / ADR 0098 决策 5：OnRtnOrder 的 StatusMsg 只补可检索 WARN（账户/订单号/订单
    // 引用/状态名/原文），本轮不为其发 NOTIFY_UI；既有 ORDER_REPORT 仍照常写出。
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    ScopedDefaultLoggerSink log_sink;
    drain_frames();
    const std::size_t notify_before = notify_ui_frames().size();
    const std::size_t report_before = order_report_frames().size();

    CThostFtdcOrderField order = test::make_external_rtn_order(
        "000000000077", "    900077", THOST_FTDC_OST_NoTradeQueueing, 1, 0);
    std::strcpy(order.StatusMsg, "exchange status detail");
    ASSERT_NE(spi(), nullptr);
    spi()->OnRtnOrder(&order);
    ASSERT_TRUE(wait_until([this, report_before] {
        return order_report_frames().size() == report_before + 1;
    })) << "OnRtnOrder must still produce the ORDER_REPORT frame";
    const auto reports = order_report_frames();
    ASSERT_FALSE(reports.empty());
    const int64_t new_order_id = reports.back().order_id;
    ASSERT_TRUE(wait_until([this, &log_sink, new_order_id] {
        return log_sink.text().find("td rtn order status msg | account=acc1 order_id=" +
                                    std::to_string(new_order_id)) != std::string::npos;
    })) << log_sink.text();
    const std::string logs = log_sink.text();
    EXPECT_NE(logs.find(" order_id=" + std::to_string(new_order_id) +
                        " order_ref=000000000077 status=NotTraded "
                        "detail=\"exchange status detail\""),
              std::string::npos)
        << logs;
    drain_frames();
    EXPECT_EQ(notify_ui_frames().size(), notify_before)
        << "StatusMsg diagnostic log must not emit NOTIFY_UI";
    shutdown_via_frame_and_join();
}

// ============================================================================
// #931 交易账户修改密码（契约 td-account-ops）装配用例
// ============================================================================

TEST_F(TdApiAssemblyTest, UserPasswordUpdateSuccessSyncsSessionAndDiskConfig) {
    ScopedDefaultLoggerSink log_sink;
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    drain_frames();
    const std::size_t rtn_config_before = count_frames(dztrader::FRAME_TD_RTN_CONFIG);
    auto count_offline = [this] {
        std::size_t offline = 0;
        for (const auto& status : account_status_frames()) {
            if (std::string(status.account_id) == kAccountId &&
                status.state == dztrader::AccountState::Offline) {
                ++offline;
            }
        }
        return offline;
    };
    const std::size_t offline_before = count_offline();

    // 写真实 TD_PASSWORD_UPDATE_REQ 帧（U=交易登录密码）。
    ASSERT_TRUE(write_password_update_req(make_password_req("U", "secret", "NewPassU931", 701)));
    ASSERT_TRUE(pump_until([this] {
        const auto rsps = password_update_rsp_frames();
        if (rsps.size() != 1) {
            return false;
        }
        for (const auto& notify : notify_ui_frames()) {
            if (notify.value("message", std::string()).find("交易登录密码修改成功") !=
                std::string::npos) {
                return true;
            }
        }
        return false;
    })) << "U password update must produce RSP + success NOTIFY_UI";

    // 1) CTP 请求字段（经生产 `ReqUserPasswordUpdate` 调用点，由假 CTP 库记录）。
    int32_t ctp_request_id = 0;
    {
        auto guard = backend().lock();
        ASSERT_EQ(backend().user_password_update_requests.size(), 1u);
        const auto& recorded = backend().user_password_update_requests.front();
        ctp_request_id = recorded.request_id;
        EXPECT_GT(ctp_request_id, 0);
        EXPECT_EQ(std::string(recorded.field.BrokerID), kBrokerId);
        EXPECT_EQ(std::string(recorded.field.UserID), kAccountId);
        EXPECT_EQ(std::string(recorded.field.OldPassword), "secret");
        EXPECT_EQ(std::string(recorded.field.NewPassword), "NewPassU931");
        EXPECT_TRUE(backend().trading_account_password_update_requests.empty());
    }

    // 2) RSP：request_id 按 CTP nRequestID 回填平台 id、password_type="U"、成功；无密码键。
    const auto rsps = password_update_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(rsps[0].value("password_type", std::string()), "U");
    EXPECT_EQ(rsps[0].value("error_id", -1), 0);
    EXPECT_EQ(rsps[0].value("error_msg", std::string("non-empty")), "");
    EXPECT_EQ(rsps[0].value("time", -1), 0);
    EXPECT_EQ(rsps[0].value("request_id", 0), 701);
    EXPECT_FALSE(rsps[0].contains("password"));
    EXPECT_FALSE(rsps[0].contains("old_password"));
    EXPECT_FALSE(rsps[0].contains("new_password"));
    EXPECT_EQ(rsps[0].dump().find("secret"), std::string::npos);
    EXPECT_EQ(rsps[0].dump().find("NewPassU931"), std::string::npos);

    // 3) NOTIFY_UI：INFO、account_id、popup=false、展示名文案。
    const auto success_notifies = notify_ui_with_message("交易登录密码修改成功");
    ASSERT_EQ(success_notifies.size(), 1u);
    EXPECT_EQ(success_notifies[0].value("level", std::string()), "info");
    EXPECT_EQ(success_notifies[0].value("popup", true), false);
    EXPECT_EQ(success_notifies[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(success_notifies[0].value("message", std::string()),
              "交易账户 acc1 交易登录密码修改成功，当前会话保持在线，下次登录或重连将使用新密码");
    for (const auto& notify : notify_ui_frames()) {
        EXPECT_EQ(notify.dump().find("secret"), std::string::npos);
        EXPECT_EQ(notify.dump().find("NewPassU931"), std::string::npos);
    }

    // 4) 配置同步：磁盘 ext.password 已更新；不广播 RTN_TD_CONFIG；会话保持 Ready（无 Offline）。
    EXPECT_EQ(configured_password(), "NewPassU931");
    EXPECT_EQ(count_frames(dztrader::FRAME_TD_RTN_CONFIG), rtn_config_before);
    EXPECT_EQ(latest_td_state(), "Ready");
    EXPECT_EQ(count_offline(), offline_before);

    // 5) 会话内存密码已换新：模拟前置断线自动重连，ReqUserLogin 使用新密码。
    ASSERT_TRUE(reconnect_after_front_disconnect()) << latest_td_state();
    {
        auto guard = backend().lock();
        ASSERT_GE(backend().user_login_requests.size(), 2u);
        EXPECT_EQ(std::string(backend().user_login_requests.back().field.Password), "NewPassU931");
        EXPECT_EQ(backend().user_password_update_requests.size(), 1u)
            << "reconnect must not resend the password update request";
    }

    // 6) 同进程内登出再登录（新会话从进程内配置取密码）同样使用新密码。
    ASSERT_TRUE(write_disconnect_frame());
    ASSERT_TRUE(wait_until([this] {
        auto guard = backend().lock();
        return backend().released && backend().registered_spi == nullptr;
    }));
    ASSERT_TRUE(wait_until([this] { return latest_td_state() == "Idle"; }));
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    {
        auto guard = backend().lock();
        ASSERT_GE(backend().user_login_requests.size(), 3u);
        EXPECT_EQ(std::string(backend().user_login_requests.back().field.Password), "NewPassU931");
    }

    // 7) 日志不得出现旧/新密码值（也不含请求 payload 原文）。
    const std::string logs = log_sink.text();
    EXPECT_EQ(logs.find("NewPassU931"), std::string::npos) << "new password must never be logged";
    EXPECT_EQ(logs.find("secret"), std::string::npos) << "old password must never be logged";

    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, UserPasswordUpdateRejectedKeepsSessionAndConfig) {
    ScopedDefaultLoggerSink log_sink;
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    const std::string raw_before = config_file_raw();
    drain_frames();
    const std::size_t rtn_config_before = count_frames(dztrader::FRAME_TD_RTN_CONFIG);

    backend().push_step(test::FakeRequestKind::kUserPasswordUpdate,
                        test::FakeStep::reject(24, "bad old password"));
    ASSERT_TRUE(
        write_password_update_req(make_password_req("U", "secret", "RejectedNewU931", 702)));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 1 &&
               !notify_ui_with_message("交易登录密码修改失败").empty();
    }));

    const auto rsps = password_update_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("password_type", std::string()), "U");
    EXPECT_EQ(rsps[0].value("error_id", -1), 24);
    EXPECT_EQ(rsps[0].value("error_msg", std::string()), "bad old password");
    EXPECT_EQ(rsps[0].value("time", -1), 0);
    EXPECT_EQ(rsps[0].value("request_id", 0), 702);

    const auto failures = notify_ui_with_message("交易登录密码修改失败");
    ASSERT_EQ(failures.size(), 1u);
    EXPECT_EQ(failures[0].value("level", std::string()), "error");
    EXPECT_EQ(failures[0].value("popup", true), false);
    EXPECT_EQ(failures[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(failures[0].value("message", std::string()),
              "交易账户 acc1 交易登录密码修改失败：bad old password");

    // 配置不变（文件原样、不广播 RTN_TD_CONFIG）。
    EXPECT_EQ(configured_password(), "secret");
    EXPECT_EQ(config_file_raw(), raw_before);
    EXPECT_EQ(count_frames(dztrader::FRAME_TD_RTN_CONFIG), rtn_config_before);

    // 会话内存密码保持旧值：模拟断线重连仍用旧密码。
    ASSERT_TRUE(reconnect_after_front_disconnect()) << latest_td_state();
    {
        auto guard = backend().lock();
        ASSERT_GE(backend().user_login_requests.size(), 2u);
        EXPECT_EQ(std::string(backend().user_login_requests.back().field.Password), "secret");
    }

    const std::string logs = log_sink.text();
    EXPECT_EQ(logs.find("RejectedNewU931"), std::string::npos);
    EXPECT_EQ(logs.find("secret"), std::string::npos);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, PasswordUpdateRspErrorEchoRedactsSecrets) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    const std::string old_password = "OldEchoPw931";
    const std::string new_password = "NewEchoPw931";
    const std::string expected_report = "bad password ****** / ****** / ******";

    backend().push_step(test::FakeRequestKind::kUserPasswordUpdate,
                        test::FakeStep::reject(24, "bad password " + old_password + " / " +
                                                       new_password + " / " + new_password));
    ASSERT_TRUE(write_password_update_req(make_password_req("U", old_password, new_password, 750)));
    ASSERT_TRUE(pump_until([this, &expected_report] {
        const auto rsps = password_update_rsp_frames();
        if (rsps.size() != 1) {
            return false;
        }
        for (const auto& notify : notify_ui_frames()) {
            if (notify.value("message", std::string()).find(expected_report) != std::string::npos) {
                return true;
            }
        }
        return false;
    })) << "expected redacted failure RSP and NOTIFY_UI";

    const auto rsps = password_update_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("password_type", std::string()), "U");
    EXPECT_EQ(rsps[0].value("error_id", -1), 24);
    EXPECT_EQ(rsps[0].value("error_msg", std::string()), expected_report);
    EXPECT_EQ(rsps[0].value("request_id", 0), 750);
    EXPECT_EQ(rsps[0].dump().find(old_password), std::string::npos);
    EXPECT_EQ(rsps[0].dump().find(new_password), std::string::npos);

    const auto failures = notify_ui_with_message("交易登录密码修改失败");
    ASSERT_EQ(failures.size(), 1u);
    EXPECT_EQ(failures[0].value("message", std::string()),
              "交易账户 acc1 交易登录密码修改失败：" + expected_report);
    EXPECT_EQ(failures[0].value("level", std::string()), "error");
    EXPECT_EQ(failures[0].value("popup", true), false);
    EXPECT_EQ(failures[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(failures[0].dump().find(old_password), std::string::npos);
    EXPECT_EQ(failures[0].dump().find(new_password), std::string::npos);
    EXPECT_EQ(configured_password(), "secret");
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, UserPasswordUpdateSaveFailureKeepsSessionAndNewPassword) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    const std::string raw_before = config_file_raw();
    drain_frames();
    const std::size_t rtn_config_before = count_frames(dztrader::FRAME_TD_RTN_CONFIG);
    ASSERT_TRUE(disable_config_write()) << "failed to construct unwritable config path";

    ASSERT_TRUE(
        write_password_update_req(make_password_req("U", "secret", "NewPassUnsaved931", 703)));
    ASSERT_TRUE(pump_until([this] {
        if (password_update_rsp_frames().size() != 1) {
            return false;
        }
        return !notify_ui_with_message("交易登录密码修改成功").empty() &&
               !notify_ui_with_message("登录密码已修改但本地配置未保存").empty();
    })) << "save failure must still emit success RSP + success/save-error notifications";

    // 改密结果仍为成功（error_id=0），落盘失败不改为失败。
    const auto rsps = password_update_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("password_type", std::string()), "U");
    EXPECT_EQ(rsps[0].value("error_id", -1), 0);
    EXPECT_EQ(rsps[0].value("error_msg", std::string("non-empty")), "");
    EXPECT_EQ(rsps[0].value("request_id", 0), 703);

    const auto save_errors = notify_ui_with_message("登录密码已修改但本地配置未保存");
    ASSERT_EQ(save_errors.size(), 1u);
    EXPECT_EQ(save_errors[0].value("level", std::string()), "error");
    EXPECT_EQ(save_errors[0].value("popup", true), false);
    EXPECT_EQ(save_errors[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(save_errors[0].value("message", std::string()),
              "交易账户 acc1 登录密码已修改但本地配置未保存，请手工更新配置再重启");
    EXPECT_EQ(notify_ui_with_message("交易登录密码修改成功").size(), 1u);

    // 会话内存密码已更新（断线重连用新密码），即使落盘失败。
    ASSERT_TRUE(reconnect_after_front_disconnect()) << latest_td_state();
    {
        auto guard = backend().lock();
        ASSERT_GE(backend().user_login_requests.size(), 2u);
        EXPECT_EQ(std::string(backend().user_login_requests.back().field.Password),
                  "NewPassUnsaved931");
    }

    // 恢复配置目录后可读：磁盘配置保持旧值；且没有 RTN_TD_CONFIG 广播。
    restore_config_write();
    EXPECT_EQ(configured_password(), "secret");
    EXPECT_EQ(config_file_raw(), raw_before);
    EXPECT_EQ(count_frames(dztrader::FRAME_TD_RTN_CONFIG), rtn_config_before);

    // 进程内配置保留新密码：同进程登出重登的新会话读进程内配置 → 新密码。
    ASSERT_TRUE(write_disconnect_frame());
    ASSERT_TRUE(wait_until([this] {
        auto guard = backend().lock();
        return backend().released && backend().registered_spi == nullptr;
    }));
    ASSERT_TRUE(wait_until([this] { return latest_td_state() == "Idle"; }));
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    {
        auto guard = backend().lock();
        ASSERT_GE(backend().user_login_requests.size(), 3u);
        EXPECT_EQ(std::string(backend().user_login_requests.back().field.Password),
                  "NewPassUnsaved931");
    }

    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TradingPasswordUpdateSucceedsWithoutTouchingConfigOrSession) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    const std::string raw_before = config_file_raw();
    drain_frames();
    const std::size_t rtn_config_before = count_frames(dztrader::FRAME_TD_RTN_CONFIG);

    ASSERT_TRUE(write_password_update_req(
        make_password_req("A", "old-trade-931", "new-trade-931", 704, "CNY")));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 1 &&
               !notify_ui_with_message("资金密码修改成功").empty();
    }));

    {
        auto guard = backend().lock();
        ASSERT_EQ(backend().user_password_update_requests.size(), 0u);
        ASSERT_EQ(backend().trading_account_password_update_requests.size(), 1u);
        const auto& recorded = backend().trading_account_password_update_requests.front();
        EXPECT_GT(recorded.request_id, 0);
        EXPECT_EQ(std::string(recorded.field.BrokerID), kBrokerId);
        EXPECT_EQ(std::string(recorded.field.AccountID), kAccountId);
        EXPECT_EQ(std::string(recorded.field.OldPassword), "old-trade-931");
        EXPECT_EQ(std::string(recorded.field.NewPassword), "new-trade-931");
        EXPECT_EQ(std::string(recorded.field.CurrencyID), "CNY");
    }
    const auto rsps = password_update_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("password_type", std::string()), "A");
    EXPECT_EQ(rsps[0].value("error_id", -1), 0);
    EXPECT_EQ(rsps[0].value("error_msg", std::string("non-empty")), "");
    EXPECT_EQ(rsps[0].value("time", -1), 0);
    EXPECT_EQ(rsps[0].value("request_id", 0), 704);

    const auto notifies = notify_ui_with_message("资金密码修改成功");
    ASSERT_EQ(notifies.size(), 1u);
    EXPECT_EQ(notifies[0].value("level", std::string()), "info");
    EXPECT_EQ(notifies[0].value("popup", true), false);
    EXPECT_EQ(notifies[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(notifies[0].value("message", std::string()),
              "交易账户 acc1 资金密码修改成功，登录会话不受影响");

    // A 改密不改配置、不写文件、不广播 RTN_TD_CONFIG。
    EXPECT_EQ(configured_password(), "secret");
    EXPECT_EQ(config_file_raw(), raw_before);
    EXPECT_EQ(count_frames(dztrader::FRAME_TD_RTN_CONFIG), rtn_config_before);

    // 会话登录密码不变：断线重连仍用旧密码。
    ASSERT_TRUE(reconnect_after_front_disconnect()) << latest_td_state();
    {
        auto guard = backend().lock();
        ASSERT_GE(backend().user_login_requests.size(), 2u);
        EXPECT_EQ(std::string(backend().user_login_requests.back().field.Password), "secret");
    }
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, PasswordUpdatesBackfillOwnRequestIdsWhenOverlapping) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();

    // 重叠在途：U 先发但响应人为延迟到 A 之后，验证 RSP 按 CTP nRequestID 映射而非到达顺序。
    backend().push_step(test::FakeRequestKind::kUserPasswordUpdate,
                        test::FakeStep::happy().with_delay(std::chrono::milliseconds(2000)));
    ASSERT_TRUE(write_password_update_req(make_password_req("U", "secret", "NewPassU931b", 710)));
    ASSERT_TRUE(wait_until([this] {
        auto guard = backend().lock();
        return backend().user_password_update_requests.size() == 1;
    }));
    ASSERT_TRUE(write_password_update_req(make_password_req("A", "a-old", "a-new", 711, "CNY")));
    ASSERT_TRUE(wait_until([this] {
        auto guard = backend().lock();
        return backend().trading_account_password_update_requests.size() == 1;
    })) << "both U and A requests must be sent before any response is delivered";
    // 注意：谓词只等可观察帧/通知（成功的 NOTIFY_UI 在 td 同步配置落盘之后才发出），
    // 不在 pump 循环里读配置文件——Windows 上读句柄没有 FILE_SHARE_DELETE，会与
    // TdConfig::save 的原子替换竞态成 sharing violation，让保存失败（#931 CI ctp-master 红）。
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() >= 2 &&
               !notify_ui_with_message("交易登录密码修改成功").empty();
    }));

    auto rsps = password_update_rsp_frames();
    ASSERT_EQ(rsps.size(), 2u);
    // A 先到（U 延迟 2000ms，A 默认 1100ms）。
    EXPECT_EQ(rsps[0].value("password_type", std::string()), "A");
    EXPECT_EQ(rsps[0].value("request_id", 0), 711);
    EXPECT_EQ(rsps[0].value("error_id", -1), 0);
    EXPECT_EQ(rsps[1].value("password_type", std::string()), "U");
    EXPECT_EQ(rsps[1].value("request_id", 0), 710);
    EXPECT_EQ(rsps[1].value("error_id", -1), 0);
    EXPECT_EQ(configured_password(), "NewPassU931b");

    // 顺序两笔：U(712) 然后 A(713)，各自回填。
    ASSERT_TRUE(
        write_password_update_req(make_password_req("U", "NewPassU931b", "NewPassU931c", 712)));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() >= 3 &&
               notify_ui_with_message("交易登录密码修改成功").size() >= 2;
    }));
    // 第二条成功通知在同步完成之后发出，此时读盘不存在与保存并发（见上一条注释）。
    EXPECT_EQ(configured_password(), "NewPassU931c");
    ASSERT_TRUE(write_password_update_req(make_password_req("A", "a-old", "a-new-2", 713, "USD")));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() >= 4 &&
               notify_ui_with_message("资金密码修改成功").size() >= 2;
    }));
    rsps = password_update_rsp_frames();
    ASSERT_EQ(rsps.size(), 4u);
    EXPECT_EQ(rsps[2].value("password_type", std::string()), "U");
    EXPECT_EQ(rsps[2].value("request_id", 0), 712);
    EXPECT_EQ(rsps[2].value("error_id", -1), 0);
    EXPECT_EQ(rsps[3].value("password_type", std::string()), "A");
    EXPECT_EQ(rsps[3].value("request_id", 0), 713);
    EXPECT_EQ(rsps[3].value("error_id", -1), 0);
    EXPECT_EQ(configured_password(), "NewPassU931c");
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, PasswordUpdateLocalFailuresAndInvalidRequests) {
    // 未连接（账户已配置但无会话）：失败 RSP error_id=1 + 可读原因 + NOTIFY_UI，CTP 无请求。
    ASSERT_TRUE(
        write_password_update_req(make_password_req("U", "secret", "LocalFailNewU931", 720)));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 1 &&
               notify_ui_with_message("账户未就绪").size() == 1;
    }));
    {
        const auto rsps = password_update_rsp_frames();
        ASSERT_EQ(rsps.size(), 1u);
        EXPECT_EQ(rsps[0].value("account_id", std::string()), kAccountId);
        EXPECT_EQ(rsps[0].value("password_type", std::string()), "U");
        EXPECT_EQ(rsps[0].value("error_id", -1), 1);
        EXPECT_EQ(rsps[0].value("error_msg", std::string()), "账户未就绪");
        EXPECT_EQ(rsps[0].value("time", -1), 0);
        EXPECT_EQ(rsps[0].value("request_id", 0), 720);
    }
    {
        const auto failures = notify_ui_with_message("账户未就绪");
        ASSERT_EQ(failures.size(), 1u);
        EXPECT_EQ(failures[0].value("level", std::string()), "error");
        EXPECT_EQ(failures[0].value("popup", true), false);
        EXPECT_EQ(failures[0].value("account_id", std::string()), kAccountId);
        EXPECT_EQ(failures[0].value("message", std::string()),
                  "交易账户 acc1 交易登录密码修改失败：账户未就绪");
    }

    // 未配置账户 + 非法 payload（A 缺 currency_id）：都只记日志丢弃（无帧、无通知、无 CTP 请求）。
    auto unknown = make_password_req("U", "secret", "UnknownNew", 721);
    unknown.account_id = "ghost_acc";
    ASSERT_TRUE(write_password_update_req(unknown));
    const std::string invalid_payload =
        R"({"account_id":"acc1","password_type":"A","old_password":"o","new_password":"n","request_id":721})";
    ASSERT_TRUE(writer_->refresh_subscribers());
    ASSERT_TRUE(writer_->write_ext_frame(dztrader::FRAME_TD_PASSWORD_UPDATE_REQ,
                                         reinterpret_cast<const std::byte*>(invalid_payload.data()),
                                         static_cast<uint32_t>(invalid_payload.size())));
    writer_->notify_subscribers();

    // 哨兵：合法的 A 请求（同样无会话）。看到它的 RSP 说明前面两条帧都已处理完。
    ASSERT_TRUE(write_password_update_req(make_password_req("A", "old", "new", 722, "CNY")));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 2 &&
               notify_ui_with_message("账户未就绪").size() == 2;
    }));
    const auto rsps = password_update_rsp_frames();
    ASSERT_EQ(rsps.size(), 2u) << "unknown account / invalid payload must not produce RSP";
    EXPECT_EQ(rsps[1].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(rsps[1].value("password_type", std::string()), "A");
    EXPECT_EQ(rsps[1].value("error_id", -1), 1);
    EXPECT_EQ(rsps[1].value("error_msg", std::string()), "账户未就绪");
    EXPECT_EQ(rsps[1].value("request_id", 0), 722);
    EXPECT_EQ(notify_ui_with_message("账户未就绪").size(), 2u);
    EXPECT_TRUE(notify_ui_with_message("ghost_acc").empty());
    {
        auto guard = backend().lock();
        EXPECT_TRUE(backend().user_password_update_requests.empty());
        EXPECT_TRUE(backend().trading_account_password_update_requests.empty());
    }

    // 已配置账户但会话存在且未 Ready：仍不得调用 CTP。
    ASSERT_TRUE(write_connect_frame());
    ASSERT_TRUE(pump_until([this] { return spi() != nullptr && latest_td_state() == "Connecting"; },
                           std::chrono::seconds(10)));
    ASSERT_TRUE(
        write_password_update_req(make_password_req("U", "secret", "NotReadyNewU931", 723)));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 3 &&
               notify_ui_with_message("账户未就绪").size() == 3;
    }));
    const auto rsps_after = password_update_rsp_frames();
    ASSERT_EQ(rsps_after.size(), 3u);
    EXPECT_EQ(rsps_after[2].value("error_id", -1), 1);
    EXPECT_EQ(rsps_after[2].value("error_msg", std::string()), "账户未就绪");
    EXPECT_EQ(rsps_after[2].value("request_id", 0), 723);
    {
        auto guard = backend().lock();
        EXPECT_TRUE(backend().user_password_update_requests.empty());
        EXPECT_TRUE(backend().trading_account_password_update_requests.empty());
    }
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, PasswordUpdateSyncSendFailureAndRspErrorPropagateFailure) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    const std::string raw_before = config_file_raw();
    drain_frames();
    const std::size_t rtn_config_before = count_frames(dztrader::FRAME_TD_RTN_CONFIG);

    // 1) CTP 同步返回 -1：失败 RSP + 通知，不登记在途（迟到 OnRsp 未命中丢弃）。
    backend().user_password_update_return_codes = {-1};
    ASSERT_TRUE(
        write_password_update_req(make_password_req("U", "secret", "SyncFailNewU931", 730)));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 1 &&
               !notify_ui_with_message("发送改密请求失败（返回码 -1）").empty();
    }));
    int32_t failed_ctp_request_id = 0;
    {
        auto guard = backend().lock();
        ASSERT_EQ(backend().user_password_update_requests.size(), 1u);
        failed_ctp_request_id = backend().user_password_update_requests.back().request_id;
    }
    {
        const auto rsps = password_update_rsp_frames();
        ASSERT_EQ(rsps.size(), 1u);
        EXPECT_EQ(rsps[0].value("password_type", std::string()), "U");
        EXPECT_EQ(rsps[0].value("error_id", -1), 1);
        EXPECT_EQ(rsps[0].value("error_msg", std::string()), "发送改密请求失败（返回码 -1）");
        EXPECT_EQ(rsps[0].value("request_id", 0), 730);
        const auto failures = notify_ui_with_message("发送改密请求失败（返回码 -1）");
        ASSERT_EQ(failures.size(), 1u);
        EXPECT_EQ(failures[0].value("level", std::string()), "error");
        EXPECT_EQ(failures[0].value("popup", true), false);
        EXPECT_EQ(failures[0].value("account_id", std::string()), kAccountId);
    }
    // 注入该失败请求的迟到成功 OnRsp：未命中在途表，不产生额外 RSP/通知/配置改动。
    {
        test::FakeCallback late;
        late.kind = test::FakeCallbackKind::kRspUserPasswordUpdate;
        late.request_id = failed_ctp_request_id;
        late.is_last = true;
        late.rsp_info = CThostFtdcRspInfoField{};
        late.user_password_update = CThostFtdcUserPasswordUpdateField{};
        backend().inject_callback(late);
    }
    backend().push_step(test::FakeRequestKind::kUserPasswordUpdate,
                        test::FakeStep::reject(24, "rejected sentinel"));
    ASSERT_TRUE(
        write_password_update_req(make_password_req("U", "secret", "SentinelNewU931", 731)));
    ASSERT_TRUE(pump_until([this] { return password_update_rsp_frames().size() == 2; }));
    {
        const auto rsps = password_update_rsp_frames();
        ASSERT_EQ(rsps.size(), 2u) << "late OnRsp for failed send must be ignored";
        EXPECT_EQ(rsps[1].value("error_id", -1), 24);
        EXPECT_EQ(rsps[1].value("error_msg", std::string()), "rejected sentinel");
        EXPECT_EQ(rsps[1].value("request_id", 0), 731);
    }
    EXPECT_EQ(configured_password(), "secret");
    EXPECT_EQ(config_file_raw(), raw_before);
    EXPECT_EQ(count_frames(dztrader::FRAME_TD_RTN_CONFIG), rtn_config_before);

    // 2) OnRspError 命中在途改密（A）：失败 RSP（保留柜台错误码/原因）+ 失败通知。
    backend().push_step(test::FakeRequestKind::kTradingAccountPasswordUpdate,
                        test::FakeStep::rsp_error(30, "flow control"));
    ASSERT_TRUE(write_password_update_req(make_password_req("A", "a-old", "a-new", 732, "CNY")));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 3 &&
               !notify_ui_with_message("资金密码修改失败：flow control").empty();
    }));
    {
        const auto rsps = password_update_rsp_frames();
        ASSERT_EQ(rsps.size(), 3u);
        EXPECT_EQ(rsps[2].value("password_type", std::string()), "A");
        EXPECT_EQ(rsps[2].value("error_id", -1), 30);
        EXPECT_EQ(rsps[2].value("error_msg", std::string()), "flow control");
        EXPECT_EQ(rsps[2].value("request_id", 0), 732);
        const auto failures = notify_ui_with_message("资金密码修改失败：flow control");
        ASSERT_EQ(failures.size(), 1u);
        EXPECT_EQ(failures[0].value("level", std::string()), "error");
        EXPECT_EQ(failures[0].value("popup", true), false);
        EXPECT_EQ(failures[0].value("account_id", std::string()), kAccountId);
    }

    // 3) OnRspError 无 rsp_info：非 0 兜底 error_id=1，通知含「错误码 1」。
    backend().push_step(test::FakeRequestKind::kTradingAccountPasswordUpdate,
                        test::FakeStep::timeout());
    std::size_t trading_request_count_before = 0;
    {
        auto guard = backend().lock();
        trading_request_count_before = backend().trading_account_password_update_requests.size();
    }
    ASSERT_TRUE(write_password_update_req(
        make_password_req("A", "a-old", "a-new-no-rsp-info", 733, "CNY")));
    ASSERT_TRUE(wait_until([this, trading_request_count_before] {
        auto guard = backend().lock();
        return backend().trading_account_password_update_requests.size() ==
               trading_request_count_before + 1;
    }));
    int32_t third_ctp_id = 0;
    {
        auto guard = backend().lock();
        third_ctp_id = backend().trading_account_password_update_requests.back().request_id;
    }
    {
        test::FakeCallback no_info;
        no_info.kind = test::FakeCallbackKind::kRspError;
        no_info.request_id = third_ctp_id;
        no_info.is_last = true;
        backend().inject_callback(no_info);
    }
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 4 &&
               !notify_ui_with_message("资金密码修改失败：错误码 1").empty();
    }));
    {
        const auto rsps = password_update_rsp_frames();
        ASSERT_EQ(rsps.size(), 4u);
        EXPECT_EQ(rsps[3].value("password_type", std::string()), "A");
        EXPECT_EQ(rsps[3].value("error_id", -1), 1);
        EXPECT_EQ(rsps[3].value("error_msg", std::string()), "");
        EXPECT_EQ(rsps[3].value("request_id", 0), 733);
        EXPECT_EQ(notify_ui_with_message("资金密码修改失败：错误码 1").size(), 1u);
    }

    // 4) 柜台拒绝但 ErrorMsg 为空（正常 OnRsp 通道）：通知含「错误码 45」兜底。
    backend().push_step(test::FakeRequestKind::kUserPasswordUpdate, test::FakeStep::timeout());
    std::size_t user_request_count_before = 0;
    {
        auto guard = backend().lock();
        user_request_count_before = backend().user_password_update_requests.size();
    }
    ASSERT_TRUE(
        write_password_update_req(make_password_req("U", "secret", "EmptyMsgNewU931", 734)));
    ASSERT_TRUE(wait_until([this, user_request_count_before] {
        auto guard = backend().lock();
        return backend().user_password_update_requests.size() == user_request_count_before + 1;
    }));
    int32_t fourth_ctp_id = 0;
    {
        auto guard = backend().lock();
        fourth_ctp_id = backend().user_password_update_requests.back().request_id;
    }
    {
        test::FakeCallback empty_msg;
        empty_msg.kind = test::FakeCallbackKind::kRspUserPasswordUpdate;
        empty_msg.request_id = fourth_ctp_id;
        empty_msg.is_last = true;
        CThostFtdcRspInfoField info{};
        info.ErrorID = 45;
        info.ErrorMsg[0] = '\0';
        empty_msg.rsp_info = info;
        empty_msg.user_password_update = CThostFtdcUserPasswordUpdateField{};
        backend().inject_callback(empty_msg);
    }
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 5 &&
               !notify_ui_with_message("交易登录密码修改失败：错误码 45").empty();
    }));
    {
        const auto rsps = password_update_rsp_frames();
        ASSERT_EQ(rsps.size(), 5u);
        EXPECT_EQ(rsps[4].value("password_type", std::string()), "U");
        EXPECT_EQ(rsps[4].value("error_id", -1), 45);
        EXPECT_EQ(rsps[4].value("error_msg", std::string()), "");
        EXPECT_EQ(rsps[4].value("request_id", 0), 734);
        EXPECT_EQ(notify_ui_with_message("交易登录密码修改失败：错误码 45").size(), 1u);
    }
    EXPECT_EQ(configured_password(), "secret");
    EXPECT_EQ(config_file_raw(), raw_before);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, PasswordUpdateUnmatchedResponsesAreIgnored) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    const std::string raw_before = config_file_raw();
    drain_frames();
    const std::size_t rtn_config_before = count_frames(dztrader::FRAME_TD_RTN_CONFIG);

    // 直接注入未知 nRequestID 的 U/A OnRsp：未命中在途表，应只记 WARN。
    {
        test::FakeCallback unknown_user;
        unknown_user.kind = test::FakeCallbackKind::kRspUserPasswordUpdate;
        unknown_user.request_id = 987654;
        unknown_user.is_last = true;
        unknown_user.rsp_info = CThostFtdcRspInfoField{};
        unknown_user.user_password_update = CThostFtdcUserPasswordUpdateField{};
        backend().inject_callback(unknown_user);

        test::FakeCallback unknown_trade;
        unknown_trade.kind = test::FakeCallbackKind::kRspTradingAccountPasswordUpdate;
        unknown_trade.request_id = 987655;
        unknown_trade.is_last = true;
        unknown_trade.rsp_info = CThostFtdcRspInfoField{};
        unknown_trade.trading_account_password_update =
            CThostFtdcTradingAccountPasswordUpdateField{};
        backend().inject_callback(unknown_trade);
    }
    // 哨兵：合法 U 请求被拒并产生唯一一条 RSP + 失败通知（保证前面的未知回调已处理）。
    backend().push_step(test::FakeRequestKind::kUserPasswordUpdate,
                        test::FakeStep::reject(50, "sentinel reject"));
    ASSERT_TRUE(
        write_password_update_req(make_password_req("U", "secret", "SentinelRejectNew", 740)));
    ASSERT_TRUE(pump_until([this] {
        return password_update_rsp_frames().size() == 1 &&
               !notify_ui_with_message("sentinel reject").empty();
    }));
    const auto rsps = password_update_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u) << "unmatched OnRsp must not write RSP";
    EXPECT_EQ(rsps[0].value("request_id", 0), 740);
    EXPECT_EQ(rsps[0].value("error_id", -1), 50);
    const auto failures = notify_ui_with_message("修改失败");
    ASSERT_EQ(failures.size(), 1u) << "unmatched OnRsp must not emit NOTIFY_UI";
    EXPECT_EQ(failures[0].value("message", std::string()),
              "交易账户 acc1 交易登录密码修改失败：sentinel reject");
    EXPECT_EQ(configured_password(), "secret");
    EXPECT_EQ(config_file_raw(), raw_before);
    EXPECT_EQ(count_frames(dztrader::FRAME_TD_RTN_CONFIG), rtn_config_before);
    shutdown_via_frame_and_join();
}

// ============================================================================
// #932 出入金：请求构造 / OnRsp / OnRtn / OnErrRtn / 关联 / 幂等 / 本地失败
// ============================================================================

TEST_F(TdApiAssemblyTest, TransferDepositSendsFromBankToFutureWithAllFields) {
    ASSERT_TRUE(connect_and_login_to_ready());
    const auto notify_before = notify_ui_frames().size();
    ScopedDefaultLoggerSink log_sink;
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 10000.0, 901)));
    test::FakeTransferRequest rec;
    ASSERT_TRUE(wait_until([this] {
        auto guard = backend().lock();
        return backend().from_bank_to_future_requests.size() == 1;
    }));
    {
        auto guard = backend().lock();
        EXPECT_TRUE(backend().from_future_to_bank_requests.empty());
        rec = backend().from_bank_to_future_requests.front();
    }
    EXPECT_GT(rec.request_id, 0);
    const auto& f = rec.field;
    EXPECT_STREQ(f.TradeCode, "202001");
    EXPECT_STREQ(f.BankID, "1");
    EXPECT_STREQ(f.BankBranchID, "0000");
    EXPECT_STREQ(f.BrokerID, "9999");
    EXPECT_STREQ(f.BrokerBranchID, "0000");
    EXPECT_STREQ(f.TradeDate, kTradingDayText);
    EXPECT_STREQ(f.TradingDay, kTradingDayText);
    EXPECT_EQ(std::strlen(f.TradeTime), 8u);
    EXPECT_EQ(f.TradeTime[2], ':');
    EXPECT_EQ(f.TradeTime[5], ':');
    EXPECT_EQ(f.LastFragment, THOST_FTDC_LF_Yes);
    EXPECT_EQ(f.SessionID, 1);
    EXPECT_STREQ(f.BankAccount, "6222020200112233");
    EXPECT_STREQ(f.BankPassWord, "bank-secret-932");
    EXPECT_STREQ(f.AccountID, "acc1");
    EXPECT_STREQ(f.Password, "future-secret-932");
    EXPECT_STREQ(f.UserID, "acc1");
    EXPECT_EQ(f.CustType, THOST_FTDC_CT_Person);
    EXPECT_STREQ(f.CurrencyID, "CNY");
    EXPECT_DOUBLE_EQ(f.TradeAmount, 10000.0);
    EXPECT_EQ(f.VerifyCertNoFlag, THOST_FTDC_YNI_No);
    EXPECT_EQ(f.RequestID, 901) << "platform request_id must be echoed into CTP RequestID";
    EXPECT_EQ(f.BankPwdFlag, THOST_FTDC_BPWDF_NoCheck);
    EXPECT_EQ(f.SecuPwdFlag, THOST_FTDC_BPWDF_NoCheck);
    // 成功发出（等待异步回调）：无 RSP/RTN、无结果通知。
    EXPECT_TRUE(transfer_rsp_frames().empty());
    EXPECT_TRUE(transfer_rtn_frames().empty());
    EXPECT_EQ(notify_ui_frames().size(), notify_before);
    // 日志不打印密码。
    const std::string logs = log_sink.text();
    EXPECT_NE(logs.find("td transfer sent"), std::string::npos);
    EXPECT_EQ(logs.find("bank-secret-932"), std::string::npos);
    EXPECT_EQ(logs.find("future-secret-932"), std::string::npos);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferWithdrawSendsFromFutureToBank) {
    ASSERT_TRUE(connect_and_login_to_ready());
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202002", 500.25, 902)));
    test::FakeTransferRequest rec;
    ASSERT_TRUE(wait_until([this] {
        auto guard = backend().lock();
        return backend().from_future_to_bank_requests.size() == 1;
    }));
    {
        auto guard = backend().lock();
        EXPECT_TRUE(backend().from_bank_to_future_requests.empty());
        rec = backend().from_future_to_bank_requests.front();
    }
    EXPECT_GT(rec.request_id, 0);
    EXPECT_STREQ(rec.field.TradeCode, "202002");
    EXPECT_STREQ(rec.field.AccountID, "acc1");
    EXPECT_STREQ(rec.field.BankID, "1");
    EXPECT_STREQ(rec.field.BankAccount, "6222020200112233");
    EXPECT_STREQ(rec.field.BankPassWord, "bank-secret-932");
    EXPECT_STREQ(rec.field.Password, "future-secret-932");
    EXPECT_DOUBLE_EQ(rec.field.TradeAmount, 500.25);
    EXPECT_EQ(rec.field.RequestID, 902);
    EXPECT_EQ(rec.field.CustType, THOST_FTDC_CT_Person);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferRspErrorWritesRspAndNotify) {
    ASSERT_TRUE(connect_and_login_to_ready());
    const auto notify_before = notify_ui_frames().size();
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 10000.0, 903)));
    const int ctp_id = wait_transfer_ctp_id(/*deposit=*/true);
    ASSERT_GT(ctp_id, 0);
    backend().inject_rsp_from_bank_to_future(
        ctp_id, make_req_transfer_field("202001", 10000.0, 903, "1", "6222020200112233", "CNY"),
        make_rsp_info(50, "bank reject 932"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rsp_frames().size() == 1 && notify_ui_frames().size() == notify_before + 1;
    }));
    const auto rsps = transfer_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(rsps[0].value("request_id", 0), 903);
    EXPECT_EQ(rsps[0].value("trade_code", std::string()), "202001");
    EXPECT_EQ(rsps[0].value("error_id", 0), 50);
    EXPECT_EQ(rsps[0].value("error_msg", std::string()), "bank reject 932");
    EXPECT_EQ(rsps[0].value("trade_amount", 0.0), 10000.0);
    EXPECT_EQ(rsps[0].value("transfer_status", std::string("x")), "");
    EXPECT_EQ(rsps[0].value("time", -1), -1);
    const auto notifies = notify_ui_frames();
    const auto& n = notifies.back();
    EXPECT_EQ(n.value("level", std::string()), "error");
    EXPECT_EQ(n.value("popup", true), false);
    EXPECT_EQ(n.value("account_id", std::string()), kAccountId);
    EXPECT_EQ(n.value("message", std::string()),
              "交易账户 acc1 入金 10000.00 元失败：bank reject 932");
    const std::string serialized = nlohmann::json(notifies).dump();
    EXPECT_EQ(serialized.find("bank-secret-932"), std::string::npos);
    EXPECT_EQ(serialized.find("future-secret-932"), std::string::npos);
    EXPECT_EQ(nlohmann::json(rsps).dump().find("secret"), std::string::npos);

    // 重复 OnRsp（在途已清）不得再写帧/通知；用哨兵请求证明前面已处理完。
    backend().inject_rsp_from_bank_to_future(ctp_id,
                                             make_req_transfer_field("202001", 10000.0, 903),
                                             make_rsp_info(50, "bank reject 932"));
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 200.0, 904)));
    const int ctp_id2 = wait_transfer_ctp_id(true, 1);
    ASSERT_GT(ctp_id2, 0);
    backend().inject_rsp_from_bank_to_future(ctp_id2, make_req_transfer_field("202001", 200.0, 904),
                                             make_rsp_info(51, "sentinel reject"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rsp_frames().size() == 2 && notify_ui_frames().size() == notify_before + 2;
    }));
    const auto rsps_after = transfer_rsp_frames();
    ASSERT_EQ(rsps_after.size(), 2u);
    EXPECT_EQ(rsps_after[1].value("request_id", 0), 904);
    EXPECT_EQ(rsps_after[1].value("error_id", 0), 51);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferRspSuccessKeepsPendingAndRtnSuccessIsFinal) {
    ASSERT_TRUE(connect_and_login_to_ready());
    const auto notify_before = notify_ui_frames().size();
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 12000.0, 905)));
    const int ctp_id = wait_transfer_ctp_id(true);
    ASSERT_GT(ctp_id, 0);
    backend().inject_rsp_from_bank_to_future(
        ctp_id, make_req_transfer_field("202001", 12000.0, 905), make_rsp_info(0, "accepted"));
    // 先交付 OnRsp（ErrorID=0）：不得写 RSP / 通知。
    ASSERT_TRUE(pump_until([this] { return true; }));
    EXPECT_TRUE(transfer_rsp_frames().empty());
    EXPECT_EQ(notify_ui_frames().size(), notify_before);
    EXPECT_TRUE(transfer_rtn_frames().empty());

    backend().inject_rtn_from_bank_to_future(
        make_rtn_transfer_field("202001", 12000.0, 905, 0, THOST_FTDC_TRFS_Normal, {}, "10:11:12"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 1 && notify_ui_frames().size() == notify_before + 1;
    }));
    const auto rtns = transfer_rtn_frames();
    ASSERT_EQ(rtns.size(), 1u);
    EXPECT_EQ(rtns[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(rtns[0].value("request_id", 0), 905);
    EXPECT_EQ(rtns[0].value("trade_code", std::string()), "202001");
    EXPECT_EQ(rtns[0].value("error_id", 0), 0);
    EXPECT_EQ(rtns[0].value("error_msg", std::string("x")), "");
    EXPECT_EQ(rtns[0].value("trade_amount", 0.0), 12000.0);
    EXPECT_EQ(rtns[0].value("transfer_status", std::string()), "0");
    EXPECT_EQ(rtns[0].value("time", -1), 10 * 3600 + 11 * 60 + 12);
    EXPECT_TRUE(transfer_rsp_frames().empty());
    const auto n = notify_ui_frames().back();
    EXPECT_EQ(n.value("level", std::string()), "info");
    EXPECT_EQ(n.value("popup", true), false);
    EXPECT_EQ(n.value("account_id", std::string()), kAccountId);
    EXPECT_EQ(n.value("message", std::string()), "交易账户 acc1 入金 12000.00 元成功");
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferRtnFailureAndReversedOutcomes) {
    ASSERT_TRUE(connect_and_login_to_ready());
    std::size_t notify_before = notify_ui_frames().size();
    // 出金失败（error_id != 0）：RTN + WARNING? 契约要求失败为 ERROR 通知。
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202002", 700.0, 906)));
    int ctp_id = wait_transfer_ctp_id(/*deposit=*/false);
    ASSERT_GT(ctp_id, 0);
    backend().inject_rtn_from_future_to_bank(make_rtn_transfer_field(
        "202002", 700.0, 906, 55, THOST_FTDC_TRFS_Normal, "insufficient bank balance", "10:12:00"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 1 && notify_ui_frames().size() == notify_before + 1;
    }));
    auto rtns = transfer_rtn_frames();
    ASSERT_EQ(rtns.size(), 1u);
    EXPECT_EQ(rtns[0].value("request_id", 0), 906);
    EXPECT_EQ(rtns[0].value("trade_code", std::string()), "202002");
    EXPECT_EQ(rtns[0].value("error_id", 0), 55);
    EXPECT_EQ(rtns[0].value("error_msg", std::string()), "insufficient bank balance");
    EXPECT_EQ(rtns[0].value("transfer_status", std::string()), "0");
    const auto fail_notify = notify_ui_frames().back();
    EXPECT_EQ(fail_notify.value("level", std::string()), "error");
    EXPECT_EQ(fail_notify.value("popup", true), false);
    EXPECT_EQ(fail_notify.value("message", std::string()),
              "交易账户 acc1 出金 700.00 元失败：insufficient bank balance");

    // 入金被冲正（error_id=0, transfer_status="1"）：RTN + 警告通知。
    notify_before = notify_ui_frames().size();
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 800.0, 907)));
    ctp_id = wait_transfer_ctp_id(true, 0);
    ASSERT_GT(ctp_id, 0);
    backend().inject_rtn_from_bank_to_future(
        make_rtn_transfer_field("202001", 800.0, 907, 0, THOST_FTDC_TRFS_Repealed, {}, "10:13:00"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 2 && notify_ui_frames().size() == notify_before + 1;
    }));
    rtns = transfer_rtn_frames();
    ASSERT_EQ(rtns.size(), 2u);
    EXPECT_EQ(rtns[1].value("request_id", 0), 907);
    EXPECT_EQ(rtns[1].value("error_id", 0), 0);
    EXPECT_EQ(rtns[1].value("transfer_status", std::string()), "1");
    const auto rev_notify = notify_ui_frames().back();
    EXPECT_EQ(rev_notify.value("level", std::string()), "warning");
    EXPECT_EQ(rev_notify.value("popup", true), false);
    EXPECT_EQ(rev_notify.value("message", std::string()), "交易账户 acc1 入金 800.00 元已被冲正");
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferErrRtnBothDirectionsWriteFailureRspAndNotify) {
    ASSERT_TRUE(connect_and_login_to_ready());
    const auto notify_before = notify_ui_frames().size();

    // 入金 ErrRtn：带 RequestID 回显，关联 request_id=910。
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 10000.0, 910)));
    int ctp_id = wait_transfer_ctp_id(true);
    ASSERT_GT(ctp_id, 0);
    backend().inject_err_rtn_bank_to_future(make_req_transfer_field("202001", 10000.0, 910),
                                            make_rsp_info(60, "err rtn deposit"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rsp_frames().size() == 1 && notify_ui_frames().size() == notify_before + 1;
    }));
    auto rsps = transfer_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(rsps[0].value("request_id", 0), 910);
    EXPECT_EQ(rsps[0].value("trade_code", std::string()), "202001");
    EXPECT_EQ(rsps[0].value("error_id", 0), 60);
    EXPECT_EQ(rsps[0].value("error_msg", std::string()), "err rtn deposit");
    EXPECT_EQ(rsps[0].value("trade_amount", 0.0), 10000.0);
    EXPECT_EQ(rsps[0].value("transfer_status", std::string("x")), "");
    EXPECT_EQ(rsps[0].value("time", -1), -1);
    EXPECT_EQ(notify_ui_frames().back().value("level", std::string()), "error");
    EXPECT_EQ(notify_ui_frames().back().value("message", std::string()),
              "交易账户 acc1 入金 10000.00 元失败：err rtn deposit");

    // 出金 ErrRtn：error_msg 为空时通知兜底「错误码 N」。
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202002", 500.0, 911)));
    ctp_id = wait_transfer_ctp_id(false);
    ASSERT_GT(ctp_id, 0);
    backend().inject_err_rtn_future_to_bank(make_req_transfer_field("202002", 500.0, 911),
                                            make_rsp_info(61, ""));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rsp_frames().size() == 2 && notify_ui_frames().size() == notify_before + 2;
    }));
    rsps = transfer_rsp_frames();
    ASSERT_EQ(rsps.size(), 2u);
    EXPECT_EQ(rsps[1].value("request_id", 0), 911);
    EXPECT_EQ(rsps[1].value("trade_code", std::string()), "202002");
    EXPECT_EQ(rsps[1].value("error_id", 0), 61);
    EXPECT_EQ(rsps[1].value("error_msg", std::string("x")), "");
    EXPECT_EQ(rsps[1].value("trade_amount", 0.0), 500.0);
    EXPECT_EQ(notify_ui_frames().back().value("message", std::string()),
              "交易账户 acc1 出金 500.00 元失败：错误码 61");

    // 入金 ErrRtn 且 rsp_info 为空：error_id 兜底 1、error_msg 空串。
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 300.0, 912)));
    ctp_id = wait_transfer_ctp_id(true, 1);
    ASSERT_GT(ctp_id, 0);
    backend().inject_err_rtn_bank_to_future(make_req_transfer_field("202001", 300.0, 912),
                                            std::nullopt);
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rsp_frames().size() == 3 && notify_ui_frames().size() == notify_before + 3;
    }));
    rsps = transfer_rsp_frames();
    ASSERT_EQ(rsps.size(), 3u);
    EXPECT_EQ(rsps[2].value("request_id", 0), 912);
    EXPECT_EQ(rsps[2].value("error_id", 0), 1);
    EXPECT_EQ(rsps[2].value("error_msg", std::string("x")), "");
    EXPECT_EQ(notify_ui_frames().back().value("message", std::string()),
              "交易账户 acc1 入金 300.00 元失败：错误码 1");
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferRtnEchoPriorityAndBusinessKeyFallback) {
    ASSERT_TRUE(connect_and_login_to_ready());
    const auto notify_before = notify_ui_frames().size();
    // 1) 回显 RequestID 优先：即使业务金额与在途项不一致也按回显回填。
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 111.0, 920)));
    ASSERT_GT(wait_transfer_ctp_id(true), 0);
    backend().inject_rtn_from_bank_to_future(
        make_rtn_transfer_field("202001", 999.0, 920, 0, THOST_FTDC_TRFS_Normal, {}, "10:20:00"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 1 && notify_ui_frames().size() == notify_before + 1;
    }));
    auto rtns = transfer_rtn_frames();
    EXPECT_EQ(rtns[0].value("request_id", 0), 920);
    EXPECT_EQ(rtns[0].value("trade_amount", 0.0), 999.0);

    // 2) 回显为 0 时业务键唯一匹配回退：request_id=921。
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 222.0, 921)));
    ASSERT_GT(wait_transfer_ctp_id(true, 1), 0);
    backend().inject_rtn_from_bank_to_future(
        make_rtn_transfer_field("202001", 222.0, 0, 0, THOST_FTDC_TRFS_Normal, {}, "10:20:01", "1",
                                "6222020200112233", "CNY", THOST_FTDC_CT_Person));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 2 && notify_ui_frames().size() == notify_before + 2;
    }));
    rtns = transfer_rtn_frames();
    EXPECT_EQ(rtns[1].value("request_id", 0), 921);
    EXPECT_EQ(rtns[1].value("trade_amount", 0.0), 222.0);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferConcurrentRtnBusinessKeyDoesNotCrossTalk) {
    ASSERT_TRUE(connect_and_login_to_ready());
    const auto notify_before = notify_ui_frames().size();
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 333.0, 922)));
    ASSERT_GT(wait_transfer_ctp_id(true, 0), 0);
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202002", 444.0, 923)));
    ASSERT_GT(wait_transfer_ctp_id(false, 0), 0);
    // 两笔都回显 0，仅靠业务键（方向+金额）关联。
    backend().inject_rtn_from_bank_to_future(
        make_rtn_transfer_field("202001", 333.0, 0, 0, THOST_FTDC_TRFS_Normal, {}, "10:21:00"));
    backend().inject_rtn_from_future_to_bank(
        make_rtn_transfer_field("202002", 444.0, 0, 0, THOST_FTDC_TRFS_Normal, {}, "10:21:01"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 2 && notify_ui_frames().size() == notify_before + 2;
    }));
    const auto rtns = transfer_rtn_frames();
    ASSERT_EQ(rtns.size(), 2u);
    for (const auto& rtn : rtns) {
        const double amount = rtn.value("trade_amount", 0.0);
        if (amount == 333.0) {
            EXPECT_EQ(rtn.value("request_id", 0), 922);
            EXPECT_EQ(rtn.value("trade_code", std::string()), "202001");
        } else {
            EXPECT_EQ(amount, 444.0);
            EXPECT_EQ(rtn.value("request_id", 0), 923);
            EXPECT_EQ(rtn.value("trade_code", std::string()), "202002");
        }
    }
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferAmbiguousOrUnmatchedRtnUsesZeroAndKeepsPending) {
    ASSERT_TRUE(connect_and_login_to_ready());
    const auto notify_before = notify_ui_frames().size();
    // 两笔同方向同金额 → 业务键歧义 → request_id=0 但仍写帧+通知，且不清理在途。
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 555.0, 924)));
    ASSERT_GT(wait_transfer_ctp_id(true, 0), 0);
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 555.0, 925)));
    ASSERT_GT(wait_transfer_ctp_id(true, 1), 0);
    backend().inject_rtn_from_bank_to_future(
        make_rtn_transfer_field("202001", 555.0, 0, 0, THOST_FTDC_TRFS_Normal, {}, "10:22:00"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 1 && notify_ui_frames().size() == notify_before + 1;
    }));
    auto rtns = transfer_rtn_frames();
    ASSERT_EQ(rtns.size(), 1u);
    EXPECT_EQ(rtns[0].value("request_id", -1), 0) << "ambiguous match must not guess";
    EXPECT_EQ(rtns[0].value("trade_amount", 0.0), 555.0);
    // 在途未被清理：随后回显 924 / 925 仍可各自关联并清理。
    backend().inject_rtn_from_bank_to_future(
        make_rtn_transfer_field("202001", 555.0, 924, 0, THOST_FTDC_TRFS_Normal, {}, "10:22:01"));
    backend().inject_rtn_from_bank_to_future(
        make_rtn_transfer_field("202001", 555.0, 925, 0, THOST_FTDC_TRFS_Normal, {}, "10:22:02"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 3 && notify_ui_frames().size() == notify_before + 3;
    }));
    rtns = transfer_rtn_frames();
    EXPECT_EQ(rtns[1].value("request_id", 0), 924);
    EXPECT_EQ(rtns[2].value("request_id", 0), 925);

    // 无匹配：request_id=0 仍写帧+通知；在途 926 保留（随后回显 926 成功关联）。
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 666.0, 926)));
    ASSERT_GT(wait_transfer_ctp_id(true, 2), 0);
    backend().inject_rtn_from_bank_to_future(
        make_rtn_transfer_field("202001", 777.0, 0, 0, THOST_FTDC_TRFS_Normal, {}, "10:22:03"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 4 && notify_ui_frames().size() == notify_before + 4;
    }));
    rtns = transfer_rtn_frames();
    EXPECT_EQ(rtns[3].value("request_id", -1), 0);
    EXPECT_EQ(rtns[3].value("trade_amount", 0.0), 777.0);
    backend().inject_rtn_from_bank_to_future(
        make_rtn_transfer_field("202001", 666.0, 926, 0, THOST_FTDC_TRFS_Normal, {}, "10:22:04"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 5 && notify_ui_frames().size() == notify_before + 5;
    }));
    rtns = transfer_rtn_frames();
    EXPECT_EQ(rtns[4].value("request_id", 0), 926);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferLateAndDuplicateRtn) {
    ASSERT_TRUE(connect_and_login_to_ready());
    std::size_t notify_before = notify_ui_frames().size();
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 100.0, 930)));
    ASSERT_GT(wait_transfer_ctp_id(true), 0);
    const auto rtn =
        make_rtn_transfer_field("202001", 100.0, 930, 0, THOST_FTDC_TRFS_Normal, {}, "10:23:00");
    backend().inject_rtn_from_bank_to_future(rtn);
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 1 && notify_ui_frames().size() == notify_before + 1;
    }));
    // 重复 RTN（同回显同字段）：去重丢弃。
    backend().inject_rtn_from_bank_to_future(rtn);
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 200.0, 931)));
    ASSERT_GT(wait_transfer_ctp_id(true, 1), 0);
    backend().inject_rtn_from_bank_to_future(
        make_rtn_transfer_field("202001", 200.0, 931, 0, THOST_FTDC_TRFS_Normal, {}, "10:23:01"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 2 && notify_ui_frames().size() == notify_before + 2;
    }));
    auto rtns = transfer_rtn_frames();
    ASSERT_EQ(rtns.size(), 2u) << "duplicate RTN must not write a frame";
    EXPECT_EQ(rtns[0].value("request_id", 0), 930);
    EXPECT_EQ(rtns[1].value("request_id", 0), 931);
    EXPECT_EQ(notify_ui_frames().size(), notify_before + 2);

    // 迟到 RTN（在途已清）按回显回填 request_id=930，仍写帧+通知。
    backend().inject_rtn_from_bank_to_future(
        make_rtn_transfer_field("202001", 100.0, 930, 0, THOST_FTDC_TRFS_Normal, {}, "10:23:02"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 3 && notify_ui_frames().size() == notify_before + 3;
    }));
    rtns = transfer_rtn_frames();
    ASSERT_EQ(rtns.size(), 3u);
    EXPECT_EQ(rtns[2].value("request_id", 0), 930);
    EXPECT_EQ(rtns[2].value("time", -1), 10 * 3600 + 23 * 60 + 2);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferLocalFailuresAndInvalidRequests) {
    // 无会话（未连接）：合法请求 → 本地失败 RSP（error_id=1、可读中文原因、request_id 保留）+
    // 通知。
    const auto notify_before = notify_ui_frames().size();
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 10000.0, 940)));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rsp_frames().size() == 1 && notify_ui_frames().size() == notify_before + 1;
    }));
    auto rsps = transfer_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(rsps[0].value("request_id", 0), 940);
    EXPECT_EQ(rsps[0].value("trade_code", std::string()), "202001");
    EXPECT_EQ(rsps[0].value("error_id", 0), 1);
    EXPECT_EQ(rsps[0].value("error_msg", std::string()), "账户未就绪");
    EXPECT_EQ(rsps[0].value("trade_amount", 0.0), 10000.0);
    EXPECT_EQ(rsps[0].value("transfer_status", std::string("x")), "");
    EXPECT_EQ(rsps[0].value("time", -1), -1);
    const auto local_notify = notify_ui_frames().back();
    EXPECT_EQ(local_notify.value("level", std::string()), "error");
    EXPECT_EQ(local_notify.value("popup", true), false);
    EXPECT_EQ(local_notify.value("account_id", std::string()), kAccountId);
    EXPECT_EQ(local_notify.value("message", std::string()),
              "交易账户 acc1 入金 10000.00 元失败：账户未就绪");
    {
        auto guard = backend().lock();
        EXPECT_TRUE(backend().from_bank_to_future_requests.empty());
        EXPECT_TRUE(backend().from_future_to_bank_requests.empty());
    }

    // 未配置账户 + 非法帧（缺 request_id / 204002 / 字段超长 / 非 JSON）：不写帧、不通知。
    auto unknown = make_transfer_req("202001", 100.0, 941);
    unknown.account_id = "ghost_acc";
    ASSERT_TRUE(write_transfer_req(unknown));
    const std::string missing_request_id =
        R"({"account_id":"acc1","trade_code":"202001","bank_id":"1","bank_account":"6222020200112233","bank_password":"b","future_password":"f","trade_amount":100})";
    const std::string old_trade_code =
        R"({"account_id":"acc1","trade_code":"204002","bank_id":"1","bank_account":"6222020200112233","bank_password":"b","future_password":"f","trade_amount":100,"request_id":942})";
    const std::string long_bank_id =
        R"({"account_id":"acc1","trade_code":"202001","bank_id":"1234","bank_account":"6222020200112233","bank_password":"b","future_password":"f","trade_amount":100,"request_id":943})";
    for (const std::string& payload : {missing_request_id, old_trade_code, long_bank_id}) {
        ASSERT_TRUE(writer_->refresh_subscribers());
        ASSERT_TRUE(writer_->write_ext_frame(dztrader::FRAME_TD_TRANSFER_REQ,
                                             reinterpret_cast<const std::byte*>(payload.data()),
                                             static_cast<uint32_t>(payload.size())));
        writer_->notify_subscribers();
    }
    // 哨兵：合法请求（同样无会话）写第二条 RSP；看到它说明前面的非法帧都已处理完。
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202002", 300.0, 944)));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rsp_frames().size() == 2 && notify_ui_frames().size() == notify_before + 2;
    }));
    rsps = transfer_rsp_frames();
    ASSERT_EQ(rsps.size(), 2u) << "unknown account / invalid frames must not produce RSP";
    EXPECT_EQ(rsps[1].value("request_id", 0), 944);
    EXPECT_EQ(rsps[1].value("trade_code", std::string()), "202002");
    EXPECT_EQ(rsps[1].value("error_id", 0), 1);
    EXPECT_EQ(rsps[1].value("error_msg", std::string()), "账户未就绪");
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferNotReadySessionIsLocalFailure) {
    // 有会话但尚未 Ready（连接中）：本地失败 RSP + 通知，不调用 CTP。
    ASSERT_TRUE(write_connect_frame());
    ASSERT_TRUE(wait_until([this] { return latest_td_state() == "Connecting"; }));
    ASSERT_NE(spi(), nullptr);
    const auto notify_before = notify_ui_frames().size();
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 100.0, 945)));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rsp_frames().size() == 1 && notify_ui_frames().size() == notify_before + 1;
    }));
    const auto rsps = transfer_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("request_id", 0), 945);
    EXPECT_EQ(rsps[0].value("error_id", 0), 1);
    EXPECT_EQ(rsps[0].value("error_msg", std::string()), "账户未就绪");
    {
        auto guard = backend().lock();
        EXPECT_TRUE(backend().from_bank_to_future_requests.empty());
        EXPECT_TRUE(backend().from_future_to_bank_requests.empty());
    }
    EXPECT_EQ(notify_ui_frames().back().value("message", std::string()),
              "交易账户 acc1 入金 100.00 元失败：账户未就绪");
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferNullPointerCallbacksDoNotCrash) {
    ASSERT_TRUE(connect_and_login_to_ready());
    const auto notify_before = notify_ui_frames().size();
    auto* spi_ptr = spi();
    ASSERT_NE(spi_ptr, nullptr);
    // OnRsp* 带 null pReqTransfer / pRspInfo；OnRtn* 带 null（SPI 层直接跳过）。
    spi_ptr->OnRspFromBankToFutureByFuture(nullptr, nullptr, 99991, true);
    spi_ptr->OnRspFromFutureToBankByFuture(nullptr, nullptr, 99992, true);
    spi_ptr->OnRtnFromBankToFutureByFuture(nullptr);
    spi_ptr->OnRtnFromFutureToBankByFuture(nullptr);
    spi_ptr->OnErrRtnBankToFutureByFuture(nullptr, nullptr);
    spi_ptr->OnErrRtnFutureToBankByFuture(nullptr, nullptr);
    CThostFtdcRspInfoField info = make_rsp_info(77, "null req");
    spi_ptr->OnRspFromBankToFutureByFuture(nullptr, &info, 99993, true);
    spi_ptr->OnRspFromFutureToBankByFuture(nullptr, &info, 99994, true);
    // OnErrRtn 带 null req_transfer + 非空 rsp_info：无法关联 → request_id=0，仍写失败 RSP + 通知。
    // 两个 null-null OnErrRtn 同样无关联 → 各写一条 error_id=1 / 空 error_msg 的失败 RSP。
    spi_ptr->OnErrRtnBankToFutureByFuture(nullptr, &info);
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rsp_frames().size() == 3 && notify_ui_frames().size() == notify_before + 3;
    }));
    auto rsps = transfer_rsp_frames();
    ASSERT_EQ(rsps.size(), 3u);
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(rsps[i].value("request_id", -1), 0);
        EXPECT_EQ(rsps[i].value("error_id", 0), 1);
        EXPECT_EQ(rsps[i].value("error_msg", std::string("x")), "");
    }
    EXPECT_EQ(rsps[2].value("request_id", -1), 0);
    EXPECT_EQ(rsps[2].value("trade_code", std::string()), "202001");
    EXPECT_EQ(rsps[2].value("error_id", 0), 77);
    EXPECT_EQ(rsps[2].value("error_msg", std::string()), "null req");
    EXPECT_TRUE(transfer_rtn_frames().empty()) << "null OnRtn must be skipped at SPI";
    // 哨兵：线程仍存活且合法转账可完成。
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 100.0, 950)));
    const int ctp_id = wait_transfer_ctp_id(true);
    ASSERT_GT(ctp_id, 0);
    backend().inject_rtn_from_bank_to_future(
        make_rtn_transfer_field("202001", 100.0, 950, 0, THOST_FTDC_TRFS_Normal, {}, "10:24:00"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 1 && notify_ui_frames().size() == notify_before + 4;
    }));
    EXPECT_EQ(transfer_rtn_frames()[0].value("request_id", 0), 950);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferRspErrorMatchesPendingAndIgnoresUnmatched) {
    ASSERT_TRUE(connect_and_login_to_ready());
    const auto notify_before = notify_ui_frames().size();
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 250.0, 960)));
    const int ctp_id = wait_transfer_ctp_id(true);
    ASSERT_GT(ctp_id, 0);
    // 未命中在途的 OnRspError → 忽略（不写帧、不通知）。
    test::FakeCallback unmatched;
    unmatched.kind = test::FakeCallbackKind::kRspError;
    unmatched.request_id = ctp_id + 100;
    unmatched.is_last = true;
    unmatched.rsp_info = make_rsp_info(70, "unmatched");
    backend().inject_callback(unmatched);
    // 命中在途的 OnRspError → 失败 RSP + 通知。
    test::FakeCallback matched;
    matched.kind = test::FakeCallbackKind::kRspError;
    matched.request_id = ctp_id;
    matched.is_last = true;
    matched.rsp_info = make_rsp_info(71, "rsp error transfer");
    backend().inject_callback(matched);
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rsp_frames().size() == 1 && notify_ui_frames().size() == notify_before + 1;
    }));
    const auto rsps = transfer_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("request_id", 0), 960);
    EXPECT_EQ(rsps[0].value("trade_code", std::string()), "202001");
    EXPECT_EQ(rsps[0].value("error_id", 0), 71);
    EXPECT_EQ(rsps[0].value("error_msg", std::string()), "rsp error transfer");
    EXPECT_EQ(rsps[0].value("trade_amount", 0.0), 250.0);
    EXPECT_EQ(notify_ui_frames().back().value("level", std::string()), "error");
    EXPECT_EQ(notify_ui_frames().back().value("message", std::string()),
              "交易账户 acc1 入金 250.00 元失败：rsp error transfer");
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferRspDirectionMismatchIgnoredAndClearsPending) {
    ASSERT_TRUE(connect_and_login_to_ready());
    const auto notify_before = notify_ui_frames().size();
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 100.0, 970)));
    const int ctp_id = wait_transfer_ctp_id(true);
    ASSERT_GT(ctp_id, 0);
    // 入金请求收到「出金」OnRsp：方向不符 → 丢弃并清在途（不写帧/不通知）。
    backend().inject_rsp_from_future_to_bank(ctp_id, make_req_transfer_field("202001", 100.0, 970),
                                             make_rsp_info(0, "accepted"));
    // 哨兵：第二笔合法请求被拒，看到唯一一条 RSP/通知说明方向不符那条被丢弃了。
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 200.0, 971)));
    const int ctp_id2 = wait_transfer_ctp_id(true, 1);
    ASSERT_GT(ctp_id2, 0);
    backend().inject_rsp_from_bank_to_future(ctp_id2, make_req_transfer_field("202001", 200.0, 971),
                                             make_rsp_info(52, "sentinel reject"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rsp_frames().size() == 1 && notify_ui_frames().size() == notify_before + 1;
    }));
    const auto rsps = transfer_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u) << "direction mismatch OnRsp must be ignored";
    EXPECT_EQ(rsps[0].value("request_id", 0), 971);
    EXPECT_EQ(rsps[0].value("error_id", 0), 52);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferPendingClearedOnDisconnect) {
    ASSERT_TRUE(connect_and_login_to_ready());
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 100.0, 980)));
    const int ctp_id = wait_transfer_ctp_id(true);
    ASSERT_GT(ctp_id, 0);
    // 前置断线重连（同一会话对象，代际 +1）：在途表清空。迟到的 OnRsp（旧 ctp_request_id）
    // 按未命中丢弃，不写 RSP/通知；迟到的 RTN 按回显仍可回填 request_id 且写帧。
    ASSERT_TRUE(reconnect_after_front_disconnect());
    const auto notify_after_reconnect = notify_ui_frames().size();
    backend().inject_rsp_from_bank_to_future(ctp_id, make_req_transfer_field("202001", 100.0, 980),
                                             make_rsp_info(99, "stale rsp"));
    backend().inject_rtn_from_bank_to_future(
        make_rtn_transfer_field("202001", 100.0, 980, 0, THOST_FTDC_TRFS_Normal, {}, "10:25:00"));
    ASSERT_TRUE(pump_until([this, notify_after_reconnect] {
        return transfer_rtn_frames().size() == 1 &&
               notify_ui_frames().size() == notify_after_reconnect + 1;
    }));
    const auto rtns = transfer_rtn_frames();
    ASSERT_EQ(rtns.size(), 1u);
    EXPECT_EQ(rtns[0].value("request_id", 0), 980);
    EXPECT_TRUE(transfer_rsp_frames().empty()) << "stale OnRsp after disconnect must be ignored";
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferSyncSendFailureWritesLocalFailureRsp) {
    ASSERT_TRUE(connect_and_login_to_ready());
    const auto notify_before = notify_ui_frames().size();
    {
        auto guard = backend().lock();
        backend().from_bank_to_future_return_code = -1;
    }
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 400.0, 955)));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rsp_frames().size() == 1 && notify_ui_frames().size() == notify_before + 1;
    }));
    const auto rsps = transfer_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("request_id", 0), 955);
    EXPECT_EQ(rsps[0].value("trade_code", std::string()), "202001");
    EXPECT_EQ(rsps[0].value("error_id", 0), 1);
    EXPECT_EQ(rsps[0].value("error_msg", std::string()), "发送出入金请求失败（返回码 -1）");
    EXPECT_EQ(rsps[0].value("trade_amount", 0.0), 400.0);
    const auto notify = notify_ui_frames().back();
    EXPECT_EQ(notify.value("level", std::string()), "error");
    EXPECT_EQ(notify.value("popup", true), false);
    EXPECT_EQ(notify.value("message", std::string()),
              "交易账户 acc1 入金 400.00 元失败：发送出入金请求失败（返回码 -1）");
    // 同步失败不登记在途：同业务键的迟到 RTN（回显 0）无法关联 → request_id=0。
    {
        auto guard = backend().lock();
        backend().from_bank_to_future_return_code = 0;
    }
    backend().inject_rtn_from_bank_to_future(
        make_rtn_transfer_field("202001", 400.0, 0, 0, THOST_FTDC_TRFS_Normal, {}, "10:26:00"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 1 && notify_ui_frames().size() == notify_before + 2;
    }));
    EXPECT_EQ(transfer_rtn_frames()[0].value("request_id", -1), 0);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferErrRtnEchoZeroDedupKeyUsesResolvedRequestId) {
    ASSERT_TRUE(connect_and_login_to_ready());
    const auto notify_before = notify_ui_frames().size();
    // 请求 A（平台 11）：ErrRtn 回显 0，业务键唯一命中 A → request_id=11。
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 321.0, 11)));
    ASSERT_GT(wait_transfer_ctp_id(true, 0), 0);
    backend().inject_err_rtn_bank_to_future(make_req_transfer_field("202001", 321.0, 0),
                                            make_rsp_info(50, "same err"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rsp_frames().size() == 1 && notify_ui_frames().size() == notify_before + 1;
    }));
    auto rsps = transfer_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("request_id", 0), 11);

    // 请求 B（平台 12，同 trade_code/金额/银行字段）：ErrRtn 回显 0 唯一命中 B → request_id=12。
    // 旧实现去重键用原始回显 0 → 与 A 撞键被误判重复丢弃；新实现用解析出的 12 不撞键。
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 321.0, 12)));
    ASSERT_GT(wait_transfer_ctp_id(true, 1), 0);
    backend().inject_err_rtn_bank_to_future(make_req_transfer_field("202001", 321.0, 0),
                                            make_rsp_info(50, "same err"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rsp_frames().size() == 2 && notify_ui_frames().size() == notify_before + 2;
    }));
    rsps = transfer_rsp_frames();
    ASSERT_EQ(rsps.size(), 2u);
    EXPECT_EQ(rsps[1].value("request_id", 0), 12);
    EXPECT_EQ(rsps[1].value("error_id", 0), 50);
    EXPECT_EQ(rsps[1].value("error_msg", std::string()), "same err");

    // B 的在途项已被清掉：随后同业务键的 RTN（回显 0）无法关联 → request_id=0。
    backend().inject_rtn_from_bank_to_future(
        make_rtn_transfer_field("202001", 321.0, 0, 0, THOST_FTDC_TRFS_Normal, {}, "10:40:00"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 1 && notify_ui_frames().size() == notify_before + 3;
    }));
    EXPECT_EQ(transfer_rtn_frames()[0].value("request_id", -1), 0);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferRtnEchoZeroDedupKeyUsesResolvedRequestId) {
    ASSERT_TRUE(connect_and_login_to_ready());
    const auto notify_before = notify_ui_frames().size();
    const auto rtn =
        make_rtn_transfer_field("202001", 654.0, 0, 0, THOST_FTDC_TRFS_Normal, {}, "10:41:00");
    // 请求 A（平台 13）：RTN 回显 0 唯一命中 A → request_id=13。
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 654.0, 13)));
    ASSERT_GT(wait_transfer_ctp_id(true, 0), 0);
    backend().inject_rtn_from_bank_to_future(rtn);
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 1 && notify_ui_frames().size() == notify_before + 1;
    }));
    auto rtns = transfer_rtn_frames();
    ASSERT_EQ(rtns.size(), 1u);
    EXPECT_EQ(rtns[0].value("request_id", 0), 13);

    // 请求 B（平台 14，同 trade_code/金额/银行字段）：同内容 RTN 回显 0 唯一命中 B →
    // request_id=14 且必须写帧+通知。旧实现用原始回显 0 去重会误判重复丢弃（且不清在途）。
    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 654.0, 14)));
    ASSERT_GT(wait_transfer_ctp_id(true, 1), 0);
    backend().inject_rtn_from_bank_to_future(rtn);
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 2 && notify_ui_frames().size() == notify_before + 2;
    }));
    rtns = transfer_rtn_frames();
    ASSERT_EQ(rtns.size(), 2u);
    EXPECT_EQ(rtns[1].value("request_id", 0), 14);
    EXPECT_EQ(rtns[1].value("trade_amount", 0.0), 654.0);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, TransferErrorMsgRedactsPasswordsAcrossCallbacks) {
    ASSERT_TRUE(connect_and_login_to_ready());
    ScopedDefaultLoggerSink log_sink;
    const std::string bank_pw = "bank-secret-pw";
    const std::string future_pw = "future-secret-pw";
    const std::string raw_msg = "bank=" + bank_pw + " future=" + future_pw + " rejected";
    const std::string masked = "bank=****** future=****** rejected";
    auto make_req = [this, &bank_pw, &future_pw](const std::string& trade_code, double amount,
                                                 int32_t request_id) {
        auto req = make_transfer_req(trade_code, amount, request_id);
        req.bank_password = bank_pw;
        req.future_password = future_pw;
        return req;
    };
    const auto notify_before = notify_ui_frames().size();

    // 1) OnRsp 失败：用命中在途项的密码脱敏。
    ASSERT_TRUE(write_transfer_req(make_req("202001", 111.0, 1101)));
    int ctp_id = wait_transfer_ctp_id(true, 0);
    ASSERT_GT(ctp_id, 0);
    backend().inject_rsp_from_bank_to_future(ctp_id, make_req_transfer_field("202001", 111.0, 1101),
                                             make_rsp_info(50, raw_msg));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rsp_frames().size() == 1 && notify_ui_frames().size() == notify_before + 1;
    }));
    auto rsps = transfer_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("request_id", 0), 1101);
    EXPECT_EQ(rsps[0].value("error_msg", std::string()), masked);
    EXPECT_EQ(notify_ui_frames().back().value("message", std::string()),
              "交易账户 acc1 入金 111.00 元失败：" + masked);

    // 2) OnRtn 失败：RTN 密码字段为空 → 回退命中在途项的密码脱敏。
    ASSERT_TRUE(write_transfer_req(make_req("202001", 222.0, 1102)));
    ctp_id = wait_transfer_ctp_id(true, 1);
    ASSERT_GT(ctp_id, 0);
    backend().inject_rtn_from_bank_to_future(make_rtn_transfer_field(
        "202001", 222.0, 1102, 55, THOST_FTDC_TRFS_Normal, raw_msg, "10:50:00"));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rtn_frames().size() == 1 && notify_ui_frames().size() == notify_before + 2;
    }));
    auto rtns = transfer_rtn_frames();
    ASSERT_EQ(rtns.size(), 1u);
    EXPECT_EQ(rtns[0].value("request_id", 0), 1102);
    EXPECT_EQ(rtns[0].value("error_msg", std::string()), masked);

    // 3) OnErrRtn：回显请求自带两密码 → 脱敏。
    ASSERT_TRUE(write_transfer_req(make_req("202002", 333.0, 1103)));
    ctp_id = wait_transfer_ctp_id(false, 0);
    ASSERT_GT(ctp_id, 0);
    auto echo = make_req_transfer_field("202002", 333.0, 1103);
    test::td_api_assembly_fixture_internal::copy_fixed_text(echo.BankPassWord, bank_pw);
    test::td_api_assembly_fixture_internal::copy_fixed_text(echo.Password, future_pw);
    backend().inject_err_rtn_future_to_bank(echo, make_rsp_info(60, raw_msg));
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rsp_frames().size() == 2 && notify_ui_frames().size() == notify_before + 3;
    }));
    rsps = transfer_rsp_frames();
    ASSERT_EQ(rsps.size(), 2u);
    EXPECT_EQ(rsps[1].value("request_id", 0), 1103);
    EXPECT_EQ(rsps[1].value("error_msg", std::string()), masked);

    // 4) OnRspError：命中在途项 → 用 pending 密码脱敏。
    ASSERT_TRUE(write_transfer_req(make_req("202001", 444.0, 1104)));
    ctp_id = wait_transfer_ctp_id(true, 2);
    ASSERT_GT(ctp_id, 0);
    test::FakeCallback cb;
    cb.kind = test::FakeCallbackKind::kRspError;
    cb.request_id = ctp_id;
    cb.is_last = true;
    cb.rsp_info = make_rsp_info(71, raw_msg);
    backend().inject_callback(cb);
    ASSERT_TRUE(pump_until([this, notify_before] {
        return transfer_rsp_frames().size() == 3 && notify_ui_frames().size() == notify_before + 4;
    }));
    rsps = transfer_rsp_frames();
    ASSERT_EQ(rsps.size(), 3u);
    EXPECT_EQ(rsps[2].value("request_id", 0), 1104);
    EXPECT_EQ(rsps[2].value("error_msg", std::string()), masked);

    // RSP/RTN 帧、通知正文与日志均不含两密码，且含 ******。
    const std::string notify_dump = nlohmann::json(notify_ui_frames()).dump();
    EXPECT_EQ(notify_dump.find(bank_pw), std::string::npos);
    EXPECT_EQ(notify_dump.find(future_pw), std::string::npos);
    EXPECT_NE(notify_dump.find("******"), std::string::npos);
    const std::string frame_dump = nlohmann::json(rsps).dump() + nlohmann::json(rtns).dump();
    EXPECT_EQ(frame_dump.find(bank_pw), std::string::npos);
    EXPECT_EQ(frame_dump.find(future_pw), std::string::npos);
    EXPECT_NE(frame_dump.find("******"), std::string::npos);
    const std::string logs = log_sink.text();
    EXPECT_EQ(logs.find(bank_pw), std::string::npos);
    EXPECT_EQ(logs.find(future_pw), std::string::npos);
    EXPECT_NE(logs.find("******"), std::string::npos);
    shutdown_via_frame_and_join();
}

// ============================================================================
// #933 转账流水查询（真实 TdApi/TdSpi 装配链路：Ready 首查 + 回调交付 + 落库）
// ============================================================================

TEST_F(TdApiAssemblyTest, TransferSerialQueryOnReadyThroughRealTdSpiPersistsRows) {
    // 种子行在登录前设定：Ready 翻转后生产主循环经 TimerQueue 驱动 ReqQryTransferSerial。
    test::FakeTransferSerialSeed first;
    first.plate_serial = 11;
    first.trade_code = "202001";
    first.bank_serial = "BS11";
    first.future_serial = 101;
    first.trade_amount = 1000.0;
    first.trade_time = "09:30:00";
    first.availability_flag = '1';
    test::FakeTransferSerialSeed second;
    second.plate_serial = 12;
    second.trade_code = "202002";
    second.bank_serial = "BS12";
    second.future_serial = 102;
    second.trade_amount = 2000.5;
    second.trade_time = "09:31:00";
    second.availability_flag = '2';
    backend().transfer_serials = {first, second};

    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();

    // Ready 首查（1 笔）：经生产 TdApi 主循环 / TimerQueue 发出，字段来自 open() 的 broker_id。
    ASSERT_TRUE(wait_until([this] {
        auto guard = backend().lock();
        return backend().transfer_serial_query_requests.size() == 1u;
    })) << "Ready flip must trigger exactly one transfer serial query";
    {
        auto guard = backend().lock();
        ASSERT_EQ(backend().transfer_serial_query_requests.size(), 1u);
        const auto& req = backend().transfer_serial_query_requests[0];
        EXPECT_EQ(std::string(req.field.BrokerID), kBrokerId);
        EXPECT_EQ(std::string(req.field.AccountID), kAccountId);
        EXPECT_EQ(std::string(req.field.BankID), "");
        EXPECT_EQ(std::string(req.field.CurrencyID), "");
    }

    // 真实 TdSpi::OnRspQryTransferSerial → 事件队列 → TdApi dispatch → 会话逐行入队落库。
    ASSERT_TRUE(pump_until([this] {
        return scalar_int("SELECT COUNT(*) FROM transfer_serials WHERE account_id='acc1'") == 2;
    })) << "seeded transfer serial rows must be persisted after SPI callback delivery";
    EXPECT_EQ(scalar_text("SELECT direction FROM transfer_serials"
                          " WHERE serial_key='202001|11|BS11|101'"),
              "in");
    EXPECT_EQ(scalar_text("SELECT status FROM transfer_serials"
                          " WHERE serial_key='202001|11|BS11|101'"),
              "valid");
    EXPECT_EQ(scalar_text("SELECT direction FROM transfer_serials"
                          " WHERE serial_key='202002|12|BS12|102'"),
              "out");
    EXPECT_EQ(scalar_text("SELECT status FROM transfer_serials"
                          " WHERE serial_key='202002|12|BS12|102'"),
              "reversed");
    EXPECT_EQ(scalar_int("SELECT time FROM transfer_serials"
                         " WHERE serial_key='202001|11|BS11|101'"),
              9 * 3600 + 30 * 60);
    EXPECT_DOUBLE_EQ(scalar_double("SELECT amount FROM transfer_serials"
                                   " WHERE serial_key='202002|12|BS12|102'"),
                     2000.5);
    EXPECT_EQ(scalar_text("SELECT gateway FROM transfer_serials LIMIT 1"), kGatewayName);
    const nlohmann::json ext = nlohmann::json::parse(
        scalar_text("SELECT ext FROM transfer_serials WHERE serial_key='202001|11|BS11|101'"));
    EXPECT_EQ(ext.at("plate_serial").get<int>(), 11);
    EXPECT_EQ(ext.at("bank_serial").get<std::string>(), "BS11");
    EXPECT_EQ(ext.at("availability_flag").get<std::string>(), "1");
    EXPECT_EQ(latest_td_state(), "Ready");

    // 不轮询：空等一段时间后仍只有这一笔转账流水查询。
    const bool extra_query = wait_until(
        [this] {
            auto guard = backend().lock();
            return backend().transfer_serial_query_requests.size() > 1u;
        },
        std::chrono::milliseconds(200));
    EXPECT_FALSE(extra_query);
    {
        auto guard = backend().lock();
        EXPECT_EQ(backend().transfer_serial_query_requests.size(), 1u);
    }
    shutdown_via_frame_and_join();
}

// ============================================================================
// #934 银行余额查询：请求构造 / OnRsp / OnRtn / OnErrRtn / 关联 / 幂等 / 本地失败
// ============================================================================

TEST_F(TdApiAssemblyTest, BankBalanceRspAcceptsThenRtnSuccessWritesSingleRsp) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    settle_ready_first_queries();
    const auto notify_before = notify_ui_frames().size();
    std::size_t account_queries_before = 0;
    std::size_t serial_queries_before = 0;
    {
        auto guard = backend().lock();
        account_queries_before = backend().trading_account_query_requests.size();
        serial_queries_before = backend().transfer_serial_query_requests.size();
    }
    const auto accounts_before = scalar_int("SELECT COUNT(*) FROM trading_accounts");
    const auto serials_before = scalar_int("SELECT COUNT(*) FROM transfer_serials");
    ScopedDefaultLoggerSink log_sink;

    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9341)));
    test::FakeQueryBankBalanceRequest rec;
    ASSERT_TRUE(wait_until([this] {
        auto guard = backend().lock();
        return backend().query_bank_balance_requests.size() == 1u;
    }));
    {
        auto guard = backend().lock();
        rec = backend().query_bank_balance_requests.front();
    }
    EXPECT_GT(rec.request_id, 0);
    const auto& f = rec.field;
    EXPECT_STREQ(f.TradeCode, "204002");
    EXPECT_STREQ(f.BankID, "1");
    EXPECT_STREQ(f.BankBranchID, "0000");
    EXPECT_STREQ(f.BrokerID, kBrokerId);
    EXPECT_STREQ(f.BrokerBranchID, "0000");
    EXPECT_STREQ(f.TradeDate, kTradingDayText);
    EXPECT_STREQ(f.TradingDay, kTradingDayText);
    EXPECT_EQ(std::strlen(f.TradeTime), 8u);
    EXPECT_EQ(f.TradeTime[2], ':');
    EXPECT_EQ(f.TradeTime[5], ':');
    EXPECT_EQ(f.LastFragment, THOST_FTDC_LF_Yes);
    EXPECT_EQ(f.SessionID, 1);
    EXPECT_STREQ(f.BankAccount, "6222020300112233");
    EXPECT_STREQ(f.BankPassWord, "bank-secret-934");
    EXPECT_STREQ(f.AccountID, "acc1");
    EXPECT_STREQ(f.Password, "future-secret-934");
    EXPECT_STREQ(f.UserID, "acc1");
    EXPECT_EQ(f.CustType, THOST_FTDC_CT_Person);
    EXPECT_STREQ(f.CurrencyID, "CNY");
    EXPECT_EQ(f.VerifyCertNoFlag, THOST_FTDC_YNI_No);
    EXPECT_EQ(f.RequestID, 9341);
    EXPECT_EQ(f.BankPwdFlag, THOST_FTDC_BPWDF_NoCheck);
    EXPECT_EQ(f.SecuPwdFlag, THOST_FTDC_BPWDF_NoCheck);

    // 默认 happy path 先交付 OnRsp（ErrorID=0）：不得写帧，保留在途等 OnRtn。
    ASSERT_TRUE(pump_until([this] { return backend().pending_callback_count() == 0; }));
    ASSERT_TRUE(wait_until([&log_sink] {
        return log_sink.text().find("td bank balance rsp accepted") != std::string::npos;
    }));
    EXPECT_TRUE(bank_balance_rsp_frames().empty())
        << "OnRsp ErrorID==0 must not write the RSP frame";
    EXPECT_EQ(notify_ui_frames().size(), notify_before);

    // OnRtn 银行权威结果：银行字段优先命中在途登记值（回调里故意给不同值）。
    backend().inject_rtn_query_bank_balance_by_future(make_rtn_query_account_field(
        9341, 12345.67, 12000.0, 0, {}, "10:11:12", "9", "other-bank-account", "USD"));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 1u; }));
    const auto rsps = bank_balance_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("request_id", 0), 9341);
    EXPECT_EQ(rsps[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(rsps[0].value("bank_id", std::string()), "1");
    EXPECT_EQ(rsps[0].value("bank_account", std::string()), "6222020300112233");
    EXPECT_EQ(rsps[0].value("currency_id", std::string()), "CNY");
    EXPECT_DOUBLE_EQ(rsps[0].value("bank_use_amount", 0.0), 12345.67);
    EXPECT_DOUBLE_EQ(rsps[0].value("bank_fetch_amount", 0.0), 12000.0);
    EXPECT_EQ(rsps[0].value("error_id", 0), 0);
    EXPECT_EQ(rsps[0].value("error_msg", std::string("x")), "");
    EXPECT_EQ(rsps[0].value("time", -1), 10 * 3600 + 11 * 60 + 12);
    const std::string serialized = nlohmann::json(rsps).dump();
    EXPECT_EQ(serialized.find("bank-secret-934"), std::string::npos);
    EXPECT_EQ(serialized.find("future-secret-934"), std::string::npos);
    EXPECT_EQ(serialized.find("password"), std::string::npos);

    // 不写库 / 不刷新资金 / 不进 QueryLane / 不发 NOTIFY_UI。
    EXPECT_EQ(notify_ui_frames().size(), notify_before);
    {
        auto guard = backend().lock();
        EXPECT_EQ(backend().trading_account_query_requests.size(), account_queries_before);
        EXPECT_EQ(backend().transfer_serial_query_requests.size(), serial_queries_before);
    }
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM trading_accounts"), accounts_before);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), serials_before);
    const std::string logs = log_sink.text();
    EXPECT_NE(logs.find("td bank balance sent"), std::string::npos);
    EXPECT_NE(logs.find("td bank balance rtn"), std::string::npos);
    EXPECT_EQ(logs.find("bank-secret-934"), std::string::npos);
    EXPECT_EQ(logs.find("future-secret-934"), std::string::npos);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, BankBalanceRspErrorWritesFailureRspAndDuplicateIgnored) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    settle_ready_first_queries();
    const auto notify_before = notify_ui_frames().size();
    backend().push_step(test::FakeRequestKind::kQueryBankBalance,
                        test::FakeStep::reject(55, "bank balance rejected"));
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9342)));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 1u; }));
    const auto rsps = bank_balance_rsp_frames();
    ASSERT_EQ(rsps.size(), 1u);
    EXPECT_EQ(rsps[0].value("request_id", 0), 9342);
    EXPECT_EQ(rsps[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(rsps[0].value("bank_id", std::string()), "1");
    EXPECT_EQ(rsps[0].value("bank_account", std::string()), "6222020300112233");
    EXPECT_EQ(rsps[0].value("currency_id", std::string()), "CNY");
    EXPECT_TRUE(rsps[0].at("bank_use_amount").is_null());
    EXPECT_TRUE(rsps[0].at("bank_fetch_amount").is_null());
    EXPECT_EQ(rsps[0].value("error_id", 0), 55);
    EXPECT_EQ(rsps[0].value("error_msg", std::string()), "bank balance rejected");
    EXPECT_EQ(rsps[0].value("time", 0), -1);
    EXPECT_EQ(notify_ui_frames().size(), notify_before);

    // 重复 OnRsp（在途已清）不得写第二帧；用哨兵请求验证前一条已被处理完。
    const int ctp_id = wait_bank_balance_ctp_id(0);
    ASSERT_GT(ctp_id, 0);
    backend().inject_rsp_query_bank_account_money_by_future(
        ctp_id, make_req_query_account_field(9342), make_rsp_info(55, "bank balance rejected"));
    backend().push_step(test::FakeRequestKind::kQueryBankBalance,
                        test::FakeStep::reject(56, "sentinel reject"));
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9343)));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 2u; }));
    const auto after = bank_balance_rsp_frames();
    ASSERT_EQ(after.size(), 2u);
    EXPECT_EQ(after[1].value("request_id", 0), 9343);
    EXPECT_EQ(after[1].value("error_id", 0), 56);
    EXPECT_EQ(notify_ui_frames().size(), notify_before);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, BankBalanceErrRtnAssociatesByEchoKeyAndZeroFallback) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    settle_ready_first_queries();
    const auto notify_before = notify_ui_frames().size();

    // ① 回显 RequestID 直接关联在途。
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9344)));
    ASSERT_GT(wait_bank_balance_ctp_id(0), 0);
    ASSERT_TRUE(pump_until([this] { return backend().pending_callback_count() == 0; }));
    backend().inject_err_rtn_query_bank_balance_by_future(make_req_query_account_field(9344),
                                                          make_rsp_info(61, "echo err"));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 1u; }));
    {
        const auto rsps = bank_balance_rsp_frames();
        ASSERT_EQ(rsps.size(), 1u);
        EXPECT_EQ(rsps[0].value("request_id", 0), 9344);
        EXPECT_EQ(rsps[0].value("error_id", 0), 61);
        EXPECT_EQ(rsps[0].value("error_msg", std::string()), "echo err");
        EXPECT_TRUE(rsps[0].at("bank_use_amount").is_null());
        EXPECT_TRUE(rsps[0].at("bank_fetch_amount").is_null());
        EXPECT_EQ(rsps[0].value("time", 0), -1);
    }

    // ② 回显 RequestID=0：业务键唯一匹配取平台号并清理在途。
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9345)));
    ASSERT_GT(wait_bank_balance_ctp_id(1), 0);
    ASSERT_TRUE(pump_until([this] { return backend().pending_callback_count() == 0; }));
    backend().inject_err_rtn_query_bank_balance_by_future(make_req_query_account_field(0),
                                                          make_rsp_info(62, "key err"));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 2u; }));
    {
        const auto rsps = bank_balance_rsp_frames();
        ASSERT_EQ(rsps.size(), 2u);
        EXPECT_EQ(rsps[1].value("request_id", 0), 9345);
        EXPECT_EQ(rsps[1].value("error_id", 0), 62);
        EXPECT_EQ(rsps[1].value("error_msg", std::string()), "key err");
    }

    // ③ 无法关联：写 request_id=0 的失败帧，且不误清在途。
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9346)));
    ASSERT_GT(wait_bank_balance_ctp_id(2), 0);
    ASSERT_TRUE(pump_until([this] { return backend().pending_callback_count() == 0; }));
    backend().inject_err_rtn_query_bank_balance_by_future(
        make_req_query_account_field(0, "7", "other-account"), make_rsp_info(63, "orphan err"));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 3u; }));
    {
        const auto rsps = bank_balance_rsp_frames();
        ASSERT_EQ(rsps.size(), 3u);
        EXPECT_EQ(rsps[2].value("request_id", 0), 0);
        EXPECT_EQ(rsps[2].value("bank_id", std::string()), "7");
        EXPECT_EQ(rsps[2].value("bank_account", std::string()), "other-account");
        EXPECT_EQ(rsps[2].value("error_id", 0), 63);
        EXPECT_EQ(rsps[2].value("error_msg", std::string()), "orphan err");
        EXPECT_TRUE(rsps[2].at("bank_use_amount").is_null());
        EXPECT_EQ(rsps[2].value("time", 0), -1);
    }
    // 在途仍在：新请求被本地拒绝且不调 CTP。
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9347)));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 4u; }));
    {
        const auto rsps = bank_balance_rsp_frames();
        ASSERT_EQ(rsps.size(), 4u);
        EXPECT_EQ(rsps[3].value("request_id", 0), 9347);
        EXPECT_EQ(rsps[3].value("error_id", 0), 1);
        EXPECT_EQ(rsps[3].value("error_msg", std::string()), "银行余额查询进行中");
        auto guard = backend().lock();
        EXPECT_EQ(backend().query_bank_balance_requests.size(), 3u);
    }
    // 原在途仍可被 OnRtn 收口（回显平台号 9346）。
    backend().inject_rtn_query_bank_balance_by_future(
        make_rtn_query_account_field(9346, 500.0, 400.0, 0, {}, "10:30:00"));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 5u; }));
    {
        const auto rsps = bank_balance_rsp_frames();
        ASSERT_EQ(rsps.size(), 5u);
        EXPECT_EQ(rsps[4].value("request_id", 0), 9346);
        EXPECT_EQ(rsps[4].value("error_id", 0), 0);
        EXPECT_DOUBLE_EQ(rsps[4].value("bank_use_amount", 0.0), 500.0);
        EXPECT_DOUBLE_EQ(rsps[4].value("bank_fetch_amount", 0.0), 400.0);
        EXPECT_EQ(rsps[4].value("time", -1), 10 * 3600 + 30 * 60);
    }
    EXPECT_EQ(notify_ui_frames().size(), notify_before);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, BankBalanceLocalFailuresWriteErrorOneWithoutNotify) {
    // 未连接（账户已配置但无会话）：失败 RSP error_id=1、time=-1、两金额 null、不发通知。
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9350)));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 1u; }));
    const auto notify_before = notify_ui_frames().size();
    {
        const auto rsps = bank_balance_rsp_frames();
        ASSERT_EQ(rsps.size(), 1u);
        EXPECT_EQ(rsps[0].value("request_id", 0), 9350);
        EXPECT_EQ(rsps[0].value("account_id", std::string()), kAccountId);
        EXPECT_EQ(rsps[0].value("bank_id", std::string()), "1");
        EXPECT_EQ(rsps[0].value("bank_account", std::string()), "6222020300112233");
        EXPECT_EQ(rsps[0].value("currency_id", std::string()), "CNY");
        EXPECT_TRUE(rsps[0].at("bank_use_amount").is_null());
        EXPECT_TRUE(rsps[0].at("bank_fetch_amount").is_null());
        EXPECT_EQ(rsps[0].value("error_id", 0), 1);
        EXPECT_EQ(rsps[0].value("error_msg", std::string()), "账户未就绪");
        EXPECT_EQ(rsps[0].value("time", 0), -1);
    }
    // 未配置账户 + 非法 payload：只记日志丢弃（无帧、无 CTP 请求）。
    auto unknown = make_bank_balance_req(9351);
    unknown.account_id = "ghost_acc";
    ASSERT_TRUE(write_bank_balance_req(unknown));
    const std::string invalid_payload =
        R"({"request_id":9352,"account_id":"acc1","bank_id":"1","bank_account":"6222020300112233","bank_password":"b","future_password":"f","cust_type":9})";
    ASSERT_TRUE(writer_->refresh_subscribers());
    ASSERT_TRUE(writer_->write_ext_frame(dztrader::FRAME_TD_BANK_BALANCE_REQ,
                                         reinterpret_cast<const std::byte*>(invalid_payload.data()),
                                         static_cast<uint32_t>(invalid_payload.size())));
    writer_->notify_subscribers();
    // 哨兵（仍无会话）：只有它写第二帧。
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9353)));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 2u; }));
    EXPECT_EQ(bank_balance_rsp_frames()[1].value("request_id", 0), 9353);
    EXPECT_EQ(notify_ui_frames().size(), notify_before);
    {
        auto guard = backend().lock();
        EXPECT_TRUE(backend().query_bank_balance_requests.empty());
    }

    // 已配置账户但会话存在且未 Ready：仍不得调用 CTP。
    ASSERT_TRUE(write_connect_frame());
    ASSERT_TRUE(pump_until([this] { return spi() != nullptr && latest_td_state() == "Connecting"; },
                           std::chrono::seconds(10)));
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9354)));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 3u; }));
    const auto rsps = bank_balance_rsp_frames();
    ASSERT_EQ(rsps.size(), 3u);
    EXPECT_EQ(rsps[2].value("request_id", 0), 9354);
    EXPECT_EQ(rsps[2].value("error_id", 0), 1);
    EXPECT_EQ(rsps[2].value("error_msg", std::string()), "账户未就绪");
    EXPECT_EQ(rsps[2].value("time", 0), -1);
    EXPECT_EQ(notify_ui_frames().size(), notify_before);
    {
        auto guard = backend().lock();
        EXPECT_TRUE(backend().query_bank_balance_requests.empty());
    }
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, BankBalanceSyncSendFailureWritesErrorOneAndAllowsRetry) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    settle_ready_first_queries();
    const auto notify_before = notify_ui_frames().size();
    {
        auto guard = backend().lock();
        backend().query_bank_balance_return_code = -1;
    }
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9355)));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 1u; }));
    {
        const auto rsps = bank_balance_rsp_frames();
        ASSERT_EQ(rsps.size(), 1u);
        EXPECT_EQ(rsps[0].value("request_id", 0), 9355);
        EXPECT_EQ(rsps[0].value("bank_id", std::string()), "1");
        EXPECT_EQ(rsps[0].value("bank_account", std::string()), "6222020300112233");
        EXPECT_TRUE(rsps[0].at("bank_use_amount").is_null());
        EXPECT_TRUE(rsps[0].at("bank_fetch_amount").is_null());
        EXPECT_EQ(rsps[0].value("error_id", 0), 1);
        EXPECT_EQ(rsps[0].value("error_msg", std::string()),
                  "发送银行余额查询请求失败（返回码 -1）");
        EXPECT_EQ(rsps[0].value("time", 0), -1);
        auto guard = backend().lock();
        EXPECT_EQ(backend().query_bank_balance_requests.size(), 1u);
    }
    EXPECT_EQ(notify_ui_frames().size(), notify_before);

    // 恢复返回码后可重新查询并成功。
    {
        auto guard = backend().lock();
        backend().query_bank_balance_return_code = 0;
    }
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9356)));
    ASSERT_GT(wait_bank_balance_ctp_id(1), 0);
    ASSERT_TRUE(pump_until([this] { return backend().pending_callback_count() == 0; }));
    backend().inject_rtn_query_bank_balance_by_future(
        make_rtn_query_account_field(9356, 777.0, 666.0, 0, {}, "10:40:00"));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 2u; }));
    {
        const auto rsps = bank_balance_rsp_frames();
        ASSERT_EQ(rsps.size(), 2u);
        EXPECT_EQ(rsps[1].value("request_id", 0), 9356);
        EXPECT_EQ(rsps[1].value("error_id", 0), 0);
        EXPECT_DOUBLE_EQ(rsps[1].value("bank_use_amount", 0.0), 777.0);
        EXPECT_DOUBLE_EQ(rsps[1].value("bank_fetch_amount", 0.0), 666.0);
        EXPECT_EQ(rsps[1].value("time", -1), 10 * 3600 + 40 * 60);
    }
    EXPECT_EQ(notify_ui_frames().size(), notify_before);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, BankBalanceSingleInFlightRejectsSecondWithoutCallingCtp) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    settle_ready_first_queries();
    const auto notify_before = notify_ui_frames().size();
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9360)));
    ASSERT_GT(wait_bank_balance_ctp_id(0), 0);
    // 在途时再发：失败 RSP 且不调 CTP。
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9361)));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 1u; }));
    {
        const auto rsps = bank_balance_rsp_frames();
        ASSERT_EQ(rsps.size(), 1u);
        EXPECT_EQ(rsps[0].value("request_id", 0), 9361);
        EXPECT_EQ(rsps[0].value("error_id", 0), 1);
        EXPECT_EQ(rsps[0].value("error_msg", std::string()), "银行余额查询进行中");
        EXPECT_TRUE(rsps[0].at("bank_use_amount").is_null());
        EXPECT_EQ(rsps[0].value("time", 0), -1);
        auto guard = backend().lock();
        EXPECT_EQ(backend().query_bank_balance_requests.size(), 1u);
    }
    // 收到结果后清理在途，可再次查询。
    ASSERT_TRUE(pump_until([this] { return backend().pending_callback_count() == 0; }));
    backend().inject_rtn_query_bank_balance_by_future(
        make_rtn_query_account_field(9360, 100.0, 90.0, 0, {}, "10:50:00"));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 2u; }));
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9362)));
    ASSERT_GT(wait_bank_balance_ctp_id(1), 0);
    {
        auto guard = backend().lock();
        EXPECT_EQ(backend().query_bank_balance_requests.size(), 2u);
        EXPECT_EQ(backend().query_bank_balance_requests[1].field.RequestID, 9362);
    }
    EXPECT_EQ(notify_ui_frames().size(), notify_before);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, BankBalanceDuplicateCallbacksWriteOnlyOnce) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    settle_ready_first_queries();
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9370)));
    const int ctp_id = wait_bank_balance_ctp_id(0);
    ASSERT_GT(ctp_id, 0);
    ASSERT_TRUE(pump_until([this] { return backend().pending_callback_count() == 0; }));
    const auto rtn = make_rtn_query_account_field(9370, 222.0, 111.0, 0, {}, "11:00:00");
    backend().inject_rtn_query_bank_balance_by_future(rtn);
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 1u; }));

    // 重复 OnRtn / 重复 OnRsp（在途已清）/ 相同内容 OnErrRtn：都不得写第二帧。
    backend().inject_rtn_query_bank_balance_by_future(rtn);
    backend().inject_rsp_query_bank_account_money_by_future(
        ctp_id, make_req_query_account_field(9370), make_rsp_info(0, "accepted"));
    backend().inject_err_rtn_query_bank_balance_by_future(make_req_query_account_field(9370),
                                                          make_rsp_info(70, "late err"));
    // 哨兵：第三请求失败，看到它说明前面的重复回调均未写帧。
    backend().push_step(test::FakeRequestKind::kQueryBankBalance,
                        test::FakeStep::reject(71, "sentinel after duplicates"));
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9371)));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 2u; }));
    const auto rsps = bank_balance_rsp_frames();
    ASSERT_EQ(rsps.size(), 2u);
    EXPECT_EQ(rsps[0].value("request_id", 0), 9370);
    EXPECT_EQ(rsps[1].value("request_id", 0), 9371);
    EXPECT_EQ(rsps[1].value("error_id", 0), 71);
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, BankBalanceErrorsRedactPasswords) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    settle_ready_first_queries();
    const auto notify_before = notify_ui_frames().size();
    ScopedDefaultLoggerSink log_sink;

    // OnRsp 错误：ErrorMsg 回显两密码 → 替换为 ******。
    backend().push_step(test::FakeRequestKind::kQueryBankBalance,
                        test::FakeStep::reject(88, "bad bank-secret-934 / future-secret-934"));
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9380)));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 1u; }));
    {
        const auto rsps = bank_balance_rsp_frames();
        ASSERT_EQ(rsps.size(), 1u);
        EXPECT_EQ(rsps[0].value("error_id", 0), 88);
        EXPECT_EQ(rsps[0].value("error_msg", std::string()), "bad ****** / ******");
        const std::string serialized = nlohmann::json(rsps).dump();
        EXPECT_EQ(serialized.find("bank-secret-934"), std::string::npos);
        EXPECT_EQ(serialized.find("future-secret-934"), std::string::npos);
    }

    // OnRtn 失败：ErrorMsg 回显两密码 → 同样脱敏，时间取 TradeTime。
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9381)));
    ASSERT_GT(wait_bank_balance_ctp_id(1), 0);
    ASSERT_TRUE(pump_until([this] { return backend().pending_callback_count() == 0; }));
    backend().inject_rtn_query_bank_balance_by_future(make_rtn_query_account_field(
        9381, 0.0, 0.0, 89, "rtn bank-secret-934 future-secret-934", "10:05:06"));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 2u; }));
    {
        const auto rsps = bank_balance_rsp_frames();
        ASSERT_EQ(rsps.size(), 2u);
        EXPECT_EQ(rsps[1].value("request_id", 0), 9381);
        EXPECT_EQ(rsps[1].value("error_id", 0), 89);
        EXPECT_EQ(rsps[1].value("error_msg", std::string()), "rtn ****** ******");
        EXPECT_TRUE(rsps[1].at("bank_use_amount").is_null());
        EXPECT_TRUE(rsps[1].at("bank_fetch_amount").is_null());
        EXPECT_EQ(rsps[1].value("time", -1), 10 * 3600 + 5 * 60 + 6);
    }

    // OnErrRtn 失败：请求回显与 rsp_info 里的密码都脱敏。
    ASSERT_TRUE(write_bank_balance_req(make_bank_balance_req(9382)));
    ASSERT_GT(wait_bank_balance_ctp_id(2), 0);
    ASSERT_TRUE(pump_until([this] { return backend().pending_callback_count() == 0; }));
    backend().inject_err_rtn_query_bank_balance_by_future(
        make_req_query_account_field(9382, "1", "6222020300112233", "CNY", THOST_FTDC_CT_Person,
                                     "bank-secret-934", "future-secret-934"),
        make_rsp_info(90, "err bank-secret-934 future-secret-934"));
    ASSERT_TRUE(pump_until([this] { return bank_balance_rsp_frames().size() == 3u; }));
    {
        const auto rsps = bank_balance_rsp_frames();
        ASSERT_EQ(rsps.size(), 3u);
        EXPECT_EQ(rsps[2].value("request_id", 0), 9382);
        EXPECT_EQ(rsps[2].value("error_id", 0), 90);
        EXPECT_EQ(rsps[2].value("error_msg", std::string()), "err ****** ******");
        EXPECT_TRUE(rsps[2].at("bank_use_amount").is_null());
        EXPECT_EQ(rsps[2].value("time", 0), -1);
    }
    const std::string logs = log_sink.text();
    EXPECT_EQ(logs.find("bank-secret-934"), std::string::npos);
    EXPECT_EQ(logs.find("future-secret-934"), std::string::npos);
    EXPECT_EQ(notify_ui_frames().size(), notify_before);
    shutdown_via_frame_and_join();
}

// ============================================================================
// #936 银行发起/冲正 10 回调（经真实 TdSpi -> 队列 -> TdApi；只作外部资金变化事件源）
// ============================================================================

TEST_F(TdApiAssemblyTest, BankInitiatedCallbacksNotifyWithInfoAndNoBusinessFrames) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    settle_ready_first_queries();
    // 回调置脏后的运行期查询本地失败 → 不产生响应回调/落库帧，只观察回调自身输出。
    backend().trading_account_query_return_code = -1;
    backend().transfer_serial_query_return_code = -1;
    const auto notify_before = notify_ui_frames().size();
    drain_frames();
    const auto frames_before = frames_.size();
    const auto serials_before = scalar_int("SELECT COUNT(*) FROM transfer_serials");
    ScopedDefaultLoggerSink log_sink;

    // 银行发起入金（202001）成功 → INFO。
    backend().inject_rtn_from_bank_to_future_by_bank(
        make_bank_event_transfer_field("202001", 1000.0, 801));
    ASSERT_TRUE(deliver_pending_callbacks() >= 1u);
    ASSERT_TRUE(wait_until([this, notify_before] {
        return business_notify_ui_frames().size() == notify_before + 1u;
    }));

    // 银行发起出金（202002）成功 → INFO。
    backend().inject_rtn_from_future_to_bank_by_bank(make_bank_event_transfer_field(
        "202002", 250.5, 802, 0, {}, THOST_FTDC_TRFS_Normal, "10:10:01"));
    ASSERT_TRUE(deliver_pending_callbacks() >= 1u);
    ASSERT_TRUE(wait_until([this, notify_before] {
        return business_notify_ui_frames().size() == notify_before + 2u;
    }));

    // 银行发起入金失败（ErrorID != 0）→ ERROR；ErrorMsg 回显两密码需脱敏。
    backend().inject_rtn_from_bank_to_future_by_bank(make_bank_event_transfer_field(
        "202001", 700.0, 803, 45, "bankpass futurepass rejected", THOST_FTDC_TRFS_Normal,
        "10:10:02", "bankpass", "futurepass"));
    ASSERT_TRUE(deliver_pending_callbacks() >= 1u);
    ASSERT_TRUE(wait_until([this, notify_before] {
        return business_notify_ui_frames().size() == notify_before + 3u;
    }));

    // 银行发起出金已被冲正（ErrorID == 0 且 TransferStatus == '1'）→ WARNING。
    backend().inject_rtn_from_future_to_bank_by_bank(make_bank_event_transfer_field(
        "202002", 800.0, 804, 0, {}, THOST_FTDC_TRFS_Repealed, "10:10:03"));
    ASSERT_TRUE(deliver_pending_callbacks() >= 1u);
    ASSERT_TRUE(wait_until([this, notify_before] {
        return business_notify_ui_frames().size() == notify_before + 4u;
    }));

    settle_runtime_query_failure_notifies();
    const auto failure_frames = runtime_query_failure_notify_count();
    ASSERT_EQ(failure_frames, 2u) << "one settled runtime query failure notify per dirty kind";
    const auto notifies = business_notify_ui_frames();
    ASSERT_EQ(notifies.size(), notify_before + 4u);
    const auto check_notify = [&notifies, notify_before](std::size_t index,
                                                         const std::string& level,
                                                         const std::string& message) {
        const auto& n = notifies[notify_before + index];
        EXPECT_EQ(n.value("account_id", std::string()), kAccountId) << "index=" << index;
        EXPECT_EQ(n.value("level", std::string()), level) << "index=" << index;
        EXPECT_EQ(n.value("popup", true), false) << "index=" << index;
        EXPECT_EQ(n.value("message", std::string()), message) << "index=" << index;
    };
    check_notify(0, "info", "交易账户 acc1 银行发起入金 1000.00 元成功");
    check_notify(1, "info", "交易账户 acc1 银行发起出金 250.50 元成功");
    check_notify(2, "error", "交易账户 acc1 银行发起入金 700.00 元失败：****** ****** rejected");
    check_notify(3, "warning", "交易账户 acc1 银行发起出金 800.00 元已被冲正");

    const std::string notify_dump = nlohmann::json(notifies).dump();
    EXPECT_EQ(notify_dump.find("bankpass"), std::string::npos);
    EXPECT_EQ(notify_dump.find("futurepass"), std::string::npos);
    EXPECT_NE(notify_dump.find("******"), std::string::npos);
    ASSERT_TRUE(wait_until([&log_sink] {
        return log_sink.text().find("****** ****** rejected") != std::string::npos;
    }));
    const std::string logs = log_sink.text();
    EXPECT_EQ(logs.find("bankpass"), std::string::npos);
    EXPECT_EQ(logs.find("futurepass"), std::string::npos);
    EXPECT_NE(logs.find("****** ****** rejected"), std::string::npos);

    drain_frames();
    EXPECT_EQ(frames_.size(), frames_before + 4u + failure_frames)
        << "bank initiated callbacks must only emit one NOTIFY_UI frame each";
    EXPECT_EQ(count_frames(dztrader::FRAME_TD_TRANSFER_RSP), 0u);
    EXPECT_EQ(count_frames(dztrader::FRAME_TD_TRANSFER_RTN), 0u);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), serials_before)
        << "bank initiated callbacks must not write the transfer ledger";
    EXPECT_EQ(latest_td_state(), "Ready");
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, BankRepealResultCallbacksNotifyWithWarnOrErrorAndNoFrames) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    settle_ready_first_queries();
    backend().trading_account_query_return_code = -1;
    backend().transfer_serial_query_return_code = -1;
    const auto notify_before = notify_ui_frames().size();
    drain_frames();
    const auto frames_before = frames_.size();
    const auto serials_before = scalar_int("SELECT COUNT(*) FROM transfer_serials");
    ScopedDefaultLoggerSink log_sink;

    // 6 个冲正结果回调：每类一排（成功 ErrorID==0 → WARNING「已被冲正」；
    // 失败 ErrorID!=0 → ERROR「冲正失败：原因」）。
    backend().inject_rtn_repeal_from_bank_to_future_by_bank(make_bank_event_repeal_field(
        "202001", 1000.0, 201, 0, {}, THOST_FTDC_TRFS_Normal, "10:20:00"));
    // 失败分支 ErrorMsg 回显两密码需脱敏。
    backend().inject_rtn_repeal_from_future_to_bank_by_bank(
        make_bank_event_repeal_field("202002", 200.0, 202, 41, "bankpass futurepass rejected",
                                     THOST_FTDC_TRFS_Normal, "10:20:01", "bankpass", "futurepass"));
    backend().inject_rtn_repeal_from_bank_to_future_by_future(make_bank_event_repeal_field(
        "202001", 300.0, 203, 0, {}, THOST_FTDC_TRFS_Normal, "10:20:02"));
    backend().inject_rtn_repeal_from_future_to_bank_by_future(
        make_bank_event_repeal_field("202002", 400.0, 204, 42, "rejected"));
    backend().inject_rtn_repeal_from_bank_to_future_by_future_manual(make_bank_event_repeal_field(
        "202001", 500.0, 205, 0, {}, THOST_FTDC_TRFS_Normal, "10:20:04"));
    backend().inject_rtn_repeal_from_future_to_bank_by_future_manual(
        make_bank_event_repeal_field("202002", 600.0, 206, 43, "rejected"));
    ASSERT_EQ(deliver_pending_callbacks(), 6u);
    ASSERT_TRUE(wait_until([this, notify_before] {
        return business_notify_ui_frames().size() == notify_before + 6u;
    }));

    settle_runtime_query_failure_notifies();
    const auto failure_frames = runtime_query_failure_notify_count();
    ASSERT_EQ(failure_frames, 2u) << "one settled runtime query failure notify per dirty kind";
    const auto notifies = business_notify_ui_frames();
    ASSERT_EQ(notifies.size(), notify_before + 6u);
    const std::vector<std::pair<std::string, std::string>> expected = {
        {"warning", "交易账户 acc1 入金 1000.00 元已被冲正"},
        {"error", "交易账户 acc1 出金 200.00 元冲正失败：****** ****** rejected"},
        {"warning", "交易账户 acc1 入金 300.00 元已被冲正"},
        {"error", "交易账户 acc1 出金 400.00 元冲正失败：rejected"},
        {"warning", "交易账户 acc1 入金 500.00 元已被冲正"},
        {"error", "交易账户 acc1 出金 600.00 元冲正失败：rejected"},
    };
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const auto& n = notifies[notify_before + i];
        EXPECT_EQ(n.value("account_id", std::string()), kAccountId) << "index=" << i;
        EXPECT_EQ(n.value("level", std::string()), expected[i].first) << "index=" << i;
        EXPECT_EQ(n.value("popup", true), false) << "index=" << i;
        EXPECT_EQ(n.value("message", std::string()), expected[i].second) << "index=" << i;
    }

    const std::string notify_dump = nlohmann::json(notifies).dump();
    EXPECT_EQ(notify_dump.find("bankpass"), std::string::npos);
    EXPECT_EQ(notify_dump.find("futurepass"), std::string::npos);
    EXPECT_NE(notify_dump.find("******"), std::string::npos);
    ASSERT_TRUE(wait_until([&log_sink] {
        return log_sink.text().find("****** ****** rejected") != std::string::npos;
    }));
    const std::string logs = log_sink.text();
    EXPECT_EQ(logs.find("bankpass"), std::string::npos);
    EXPECT_EQ(logs.find("futurepass"), std::string::npos);
    EXPECT_NE(logs.find("****** ****** rejected"), std::string::npos);

    drain_frames();
    EXPECT_EQ(frames_.size(), frames_before + 6u + failure_frames)
        << "repeal result callbacks must only emit one NOTIFY_UI frame each";
    EXPECT_EQ(count_frames(dztrader::FRAME_TD_TRANSFER_RSP), 0u);
    EXPECT_EQ(count_frames(dztrader::FRAME_TD_TRANSFER_RTN), 0u);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), serials_before)
        << "repeal result callbacks must not write or update the transfer ledger";
    EXPECT_EQ(latest_td_state(), "Ready");
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, BankManualRepealErrorCallbacksNotifyRedactedWithFallback) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    settle_ready_first_queries();
    backend().trading_account_query_return_code = -1;
    backend().transfer_serial_query_return_code = -1;
    const auto notify_before = notify_ui_frames().size();
    drain_frames();
    const auto frames_before = frames_.size();
    const auto serials_before = scalar_int("SELECT COUNT(*) FROM transfer_serials");
    ScopedDefaultLoggerSink log_sink;

    // 1) 带 req_repeal + rsp_info(ErrorID!=0)：金额入正文，ErrorMsg 回显的两密码脱敏。
    backend().inject_err_rtn_repeal_bank_to_future_by_future_manual(
        make_bank_event_req_repeal_field("202001", 500.0, 301, "bankpass", "futurepass"),
        make_rsp_info(31, "bankpass futurepass rejected"));
    // 2) req_repeal 空 + rsp_info(ErrorID==0)：error_id 兜底 1，正文省略金额。
    backend().inject_err_rtn_repeal_future_to_bank_by_future_manual(std::nullopt,
                                                                    make_rsp_info(0, ""));
    // 3) req_repeal 空 + rsp_info 缺失：error_id 兜底 1，正文省略金额。
    backend().inject_err_rtn_repeal_bank_to_future_by_future_manual(std::nullopt, std::nullopt);
    ASSERT_EQ(deliver_pending_callbacks(), 3u);
    ASSERT_TRUE(wait_until([this, notify_before] {
        return business_notify_ui_frames().size() == notify_before + 3u;
    }));

    settle_runtime_query_failure_notifies();
    const auto failure_frames = runtime_query_failure_notify_count();
    ASSERT_EQ(failure_frames, 2u) << "one settled runtime query failure notify per dirty kind";
    const auto notifies = business_notify_ui_frames();
    ASSERT_EQ(notifies.size(), notify_before + 3u);
    const std::vector<std::pair<std::string, std::string>> expected = {
        {"error", "交易账户 acc1 入金 500.00 元手工冲正失败：****** ****** rejected"},
        {"error", "交易账户 acc1 出金 手工冲正失败：错误码 1"},
        {"error", "交易账户 acc1 入金 手工冲正失败：错误码 1"},
    };
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const auto& n = notifies[notify_before + i];
        EXPECT_EQ(n.value("account_id", std::string()), kAccountId) << "index=" << i;
        EXPECT_EQ(n.value("level", std::string()), expected[i].first) << "index=" << i;
        EXPECT_EQ(n.value("popup", true), false) << "index=" << i;
        EXPECT_EQ(n.value("message", std::string()), expected[i].second) << "index=" << i;
    }
    const std::string notify_dump = nlohmann::json(notifies).dump();
    EXPECT_EQ(notify_dump.find("bankpass"), std::string::npos);
    EXPECT_EQ(notify_dump.find("futurepass"), std::string::npos);
    EXPECT_NE(notify_dump.find("******"), std::string::npos);
    ASSERT_TRUE(wait_until([&log_sink] {
        return log_sink.text().find("****** ****** rejected") != std::string::npos;
    }));
    const std::string logs = log_sink.text();
    EXPECT_EQ(logs.find("bankpass"), std::string::npos);
    EXPECT_EQ(logs.find("futurepass"), std::string::npos);
    EXPECT_NE(logs.find("****** ****** rejected"), std::string::npos);

    drain_frames();
    EXPECT_EQ(frames_.size(), frames_before + 3u + failure_frames)
        << "manual repeal error callbacks must only emit one NOTIFY_UI frame each";
    EXPECT_EQ(count_frames(dztrader::FRAME_TD_TRANSFER_RSP), 0u);
    EXPECT_EQ(count_frames(dztrader::FRAME_TD_TRANSFER_RTN), 0u);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), serials_before);
    EXPECT_EQ(latest_td_state(), "Ready");
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, BankCallbackNullPointersDoNotCrash) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    settle_ready_first_queries();
    backend().trading_account_query_return_code = -1;
    backend().transfer_serial_query_return_code = -1;
    const auto notify_before = notify_ui_frames().size();
    drain_frames();
    const auto frames_before = frames_.size();
    const auto serials_before = scalar_int("SELECT COUNT(*) FROM transfer_serials");
    auto* spi_ptr = spi();
    ASSERT_NE(spi_ptr, nullptr);

    // 8 个 OnRtn* 空指针：SPI 判空直接丢弃（不产生帧/通知）。
    spi_ptr->OnRtnFromBankToFutureByBank(nullptr);
    spi_ptr->OnRtnFromFutureToBankByBank(nullptr);
    spi_ptr->OnRtnRepealFromBankToFutureByBank(nullptr);
    spi_ptr->OnRtnRepealFromFutureToBankByBank(nullptr);
    spi_ptr->OnRtnRepealFromBankToFutureByFuture(nullptr);
    spi_ptr->OnRtnRepealFromFutureToBankByFuture(nullptr);
    spi_ptr->OnRtnRepealFromBankToFutureByFutureManual(nullptr);
    spi_ptr->OnRtnRepealFromFutureToBankByFutureManual(nullptr);
    // 2 个手工冲正错误：空指针仍各产生一条 ERROR 通知。
    CThostFtdcRspInfoField info = make_rsp_info(77, "null req manual");
    spi_ptr->OnErrRtnRepealBankToFutureByFutureManual(nullptr, nullptr);
    spi_ptr->OnErrRtnRepealFutureToBankByFutureManual(nullptr, &info);
    ASSERT_TRUE(wait_until([this, notify_before] {
        return business_notify_ui_frames().size() == notify_before + 2u;
    }));
    settle_runtime_query_failure_notifies();
    const auto failure_frames = runtime_query_failure_notify_count();
    ASSERT_EQ(failure_frames, 2u) << "one settled runtime query failure notify per dirty kind";
    auto notifies = business_notify_ui_frames();
    ASSERT_EQ(notifies.size(), notify_before + 2u);
    EXPECT_EQ(notifies[notify_before].value("level", std::string()), "error");
    EXPECT_EQ(notifies[notify_before].value("popup", true), false);
    EXPECT_EQ(notifies[notify_before].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(notifies[notify_before].value("message", std::string()),
              "交易账户 acc1 入金 手工冲正失败：错误码 1");
    EXPECT_EQ(notifies[notify_before + 1u].value("level", std::string()), "error");
    EXPECT_EQ(notifies[notify_before + 1u].value("popup", true), false);
    EXPECT_EQ(notifies[notify_before + 1u].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(notifies[notify_before + 1u].value("message", std::string()),
              "交易账户 acc1 出金 手工冲正失败：null req manual");
    drain_frames();
    EXPECT_EQ(frames_.size(), frames_before + 2u + failure_frames)
        << "null OnRtn* must not emit any frame (only the 2 manual-repeal notifies + settled "
           "runtime query failure notifies)";
    EXPECT_EQ(count_frames(dztrader::FRAME_TD_TRANSFER_RTN), 0u);
    EXPECT_EQ(count_frames(dztrader::FRAME_TD_TRANSFER_RSP), 0u);

    // 随后合法事件仍正常投递。
    backend().inject_rtn_from_bank_to_future_by_bank(
        make_bank_event_transfer_field("202001", 321.0, 701));
    ASSERT_TRUE(deliver_pending_callbacks() >= 1u);
    ASSERT_TRUE(wait_until([this, notify_before] {
        return business_notify_ui_frames().size() == notify_before + 3u;
    }));
    notifies = business_notify_ui_frames();
    ASSERT_EQ(notifies.size(), notify_before + 3u);
    EXPECT_EQ(notifies.back().value("level", std::string()), "info");
    EXPECT_EQ(notifies.back().value("popup", true), false);
    EXPECT_EQ(notifies.back().value("account_id", std::string()), kAccountId);
    EXPECT_EQ(notifies.back().value("message", std::string()),
              "交易账户 acc1 银行发起入金 321.00 元成功");
    drain_frames();
    EXPECT_EQ(frames_.size(), frames_before + 3u + failure_frames);
    EXPECT_EQ(runtime_query_failure_notify_count(), failure_frames)
        << "re-armed runtime queries must stay rate-limited after the first failure notify";
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), serials_before);
    EXPECT_EQ(latest_td_state(), "Ready");
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, BankCallbacksDoNotClearPendingTransfer) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    settle_ready_first_queries();
    backend().trading_account_query_return_code = -1;
    backend().transfer_serial_query_return_code = -1;
    const auto notify_before = notify_ui_frames().size();
    const auto serials_before = scalar_int("SELECT COUNT(*) FROM transfer_serials");

    ASSERT_TRUE(write_transfer_req(make_transfer_req("202001", 10000.0, 900)));
    const int ctp_id = wait_transfer_ctp_id(/*deposit=*/true);
    ASSERT_GT(ctp_id, 0);
    backend().inject_rtn_from_bank_to_future_by_bank(
        make_bank_event_transfer_field("202001", 10000.0, 901));
    backend().inject_rtn_repeal_from_bank_to_future_by_bank(
        make_bank_event_repeal_field("202001", 10000.0, 902));
    ASSERT_EQ(deliver_pending_callbacks(), 2u);
    ASSERT_TRUE(wait_until([this, notify_before] {
        return business_notify_ui_frames().size() == notify_before + 2u;
    }));
    settle_runtime_query_failure_notifies();
    const auto failure_frames = runtime_query_failure_notify_count();
    ASSERT_EQ(failure_frames, 2u) << "one settled runtime query failure notify per dirty kind";
    const auto event_notifies = business_notify_ui_frames();
    ASSERT_EQ(event_notifies.size(), notify_before + 2u);
    EXPECT_EQ(event_notifies[notify_before].value("level", std::string()), "info");
    EXPECT_EQ(event_notifies[notify_before + 1u].value("level", std::string()), "warning");
    for (std::size_t i = notify_before; i < event_notifies.size(); ++i) {
        EXPECT_EQ(event_notifies[i].value("account_id", std::string()), kAccountId);
        EXPECT_EQ(event_notifies[i].value("popup", true), false);
    }
    EXPECT_TRUE(transfer_rsp_frames().empty());
    EXPECT_TRUE(transfer_rtn_frames().empty());
    EXPECT_EQ(latest_td_state(), "Ready");

    // 本地 RTN 仍能命中在途请求并回填 platform request_id（银行事件未清/未动 pending）。
    // 判别机理：回显 RequestID 故意传 0，强制走业务键唯一匹配；若银行事件误清
    // transfer_pending_，则业务键无匹配 → request_id 回落 0，下方断言 900 会红。
    backend().inject_rtn_from_bank_to_future(
        make_rtn_transfer_field("202001", 10000.0, 0, 0, THOST_FTDC_TRFS_Normal, {}, "10:11:12"));
    ASSERT_TRUE(deliver_pending_callbacks() >= 1u);
    ASSERT_TRUE(wait_until([this, notify_before] {
        return transfer_rtn_frames().size() == 1u &&
               business_notify_ui_frames().size() == notify_before + 3u;
    }));
    const auto rtns = transfer_rtn_frames();
    ASSERT_EQ(rtns.size(), 1u);
    EXPECT_EQ(rtns[0].value("account_id", std::string()), kAccountId);
    EXPECT_EQ(rtns[0].value("request_id", 0), 900);
    EXPECT_EQ(rtns[0].value("trade_code", std::string()), "202001");
    EXPECT_DOUBLE_EQ(rtns[0].value("trade_amount", 0.0), 10000.0);
    EXPECT_EQ(business_notify_ui_frames().back().value("message", std::string()),
              "交易账户 acc1 入金 10000.00 元成功");
    EXPECT_EQ(runtime_query_failure_notify_count(), failure_frames)
        << "re-armed runtime queries must stay rate-limited after the first failure notify";
    EXPECT_TRUE(transfer_rsp_frames().empty());
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), serials_before);
    EXPECT_EQ(latest_td_state(), "Ready");
    shutdown_via_frame_and_join();
}

TEST_F(TdApiAssemblyTest, BankEventDedupSuppressesDuplicateAndDistinctFieldsNotifyAgain) {
    ASSERT_TRUE(connect_and_login_to_ready()) << latest_td_state();
    settle_ready_first_queries();
    backend().trading_account_query_return_code = -1;
    backend().transfer_serial_query_return_code = -1;
    const auto notify_before = notify_ui_frames().size();
    drain_frames();
    const auto frames_before = frames_.size();
    const auto serials_before = scalar_int("SELECT COUNT(*) FROM transfer_serials");
    ScopedDefaultLoggerSink log_sink;

    const auto first = make_bank_event_transfer_field("202001", 123.45, 951, 0, {},
                                                      THOST_FTDC_TRFS_Normal, "10:15:00");
    const auto second = make_bank_event_transfer_field("202001", 456.78, 952, 0, {},
                                                       THOST_FTDC_TRFS_Normal, "10:15:01");
    backend().inject_rtn_from_bank_to_future_by_bank(first);
    backend().inject_rtn_from_bank_to_future_by_bank(first);   // 同业务键重复
    backend().inject_rtn_from_bank_to_future_by_bank(second);  // 不同流水号/金额/时间
    ASSERT_EQ(deliver_pending_callbacks(), 3u);
    ASSERT_TRUE(wait_until([this, notify_before, &log_sink] {
        return business_notify_ui_frames().size() == notify_before + 2u &&
               log_sink.text().find("td bank transfer rtn duplicated") != std::string::npos;
    }));
    settle_runtime_query_failure_notifies();
    const auto failure_frames = runtime_query_failure_notify_count();
    ASSERT_EQ(failure_frames, 2u) << "one settled runtime query failure notify per dirty kind";
    const auto notifies = business_notify_ui_frames();
    ASSERT_EQ(notifies.size(), notify_before + 2u)
        << "duplicate business key must be dropped before dirty/notify";
    for (std::size_t i = notify_before; i < notifies.size(); ++i) {
        EXPECT_EQ(notifies[i].value("account_id", std::string()), kAccountId);
        EXPECT_EQ(notifies[i].value("level", std::string()), "info");
        EXPECT_EQ(notifies[i].value("popup", true), false);
    }
    EXPECT_EQ(notifies[notify_before].value("message", std::string()),
              "交易账户 acc1 银行发起入金 123.45 元成功");
    EXPECT_EQ(notifies[notify_before + 1u].value("message", std::string()),
              "交易账户 acc1 银行发起入金 456.78 元成功");
    drain_frames();
    EXPECT_EQ(frames_.size(), frames_before + 2u + failure_frames);
    EXPECT_EQ(scalar_int("SELECT COUNT(*) FROM transfer_serials"), serials_before);
    EXPECT_EQ(latest_td_state(), "Ready");
    shutdown_via_frame_and_join();
}

}  // namespace
}  // namespace dztrader::ctp
