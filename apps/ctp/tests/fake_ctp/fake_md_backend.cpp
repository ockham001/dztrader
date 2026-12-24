#include "fake_md_backend.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace dztrader::ctp::test {
namespace {

/// 有界拷贝 CTP 固定宽度字符串字段（不依赖 MSVC 的 secure-CRT 弃用告警）。
template <std::size_t N>
void copy_text(char (&dst)[N], const std::string& src) noexcept {
    if constexpr (N > 0) {
        const std::size_t count = src.size() < (N - 1) ? src.size() : (N - 1);
        std::memcpy(dst, src.data(), count);
        dst[count] = '\0';
    }
}

CThostFtdcRspInfoField ok_info() {
    CThostFtdcRspInfoField info{};
    info.ErrorID = 0;
    return info;
}

CThostFtdcRspInfoField error_info(int error_id, const std::string& message) {
    CThostFtdcRspInfoField info{};
    info.ErrorID = error_id;
    copy_text(info.ErrorMsg, message.empty() ? std::string("counter rejected") : message);
    return info;
}

CThostFtdcSpecificInstrumentField specific_instrument_field(const std::string& instrument) {
    CThostFtdcSpecificInstrumentField field{};
    copy_text(field.InstrumentID, instrument);
    return field;
}

}  // namespace

FakeMdStep FakeMdStep::reject(int error_id, std::string error_msg) {
    FakeMdStep step;
    step.kind = Kind::kReject;
    step.error_id = error_id;
    step.error_msg = std::move(error_msg);
    return step;
}

FakeMdStep FakeMdStep::rsp_error(int error_id, std::string error_msg) {
    FakeMdStep step;
    step.kind = Kind::kRspError;
    step.error_id = error_id;
    step.error_msg = std::move(error_msg);
    return step;
}

FakeMdStep FakeMdStep::timeout() {
    FakeMdStep step;
    step.kind = Kind::kTimeout;
    return step;
}

FakeMdStep FakeMdStep::with_delay(std::chrono::milliseconds by) const {
    FakeMdStep step = *this;
    step.delay = by;
    return step;
}

FakeMdStep FakeMdStep::reversed() const {
    FakeMdStep step = *this;
    step.reverse_callbacks = true;
    return step;
}

void FakeMdBackend::push_step(FakeMdRequestKind kind, FakeMdStep step) {
    auto guard = lock();
    per_kind_steps_[kind].push_back(std::move(step));
}

void FakeMdBackend::inject_callback(FakeMdCallback callback, std::chrono::milliseconds delay) {
    auto guard = lock();
    push_callback(std::move(callback), now_ms() + delay.count());
}

void FakeMdBackend::inject_front_connected(std::chrono::milliseconds delay) {
    FakeMdCallback callback;
    callback.kind = FakeMdCallbackKind::kFrontConnected;
    inject_callback(std::move(callback), delay);
}

void FakeMdBackend::inject_front_disconnected(int reason, std::chrono::milliseconds delay) {
    FakeMdCallback callback;
    callback.kind = FakeMdCallbackKind::kFrontDisconnected;
    callback.disconnect_reason = reason;
    inject_callback(std::move(callback), delay);
}

void FakeMdBackend::inject_heartbeat_warning(int time_lapse, std::chrono::milliseconds delay) {
    FakeMdCallback callback;
    callback.kind = FakeMdCallbackKind::kHeartBeatWarning;
    callback.time_lapse = time_lapse;
    inject_callback(std::move(callback), delay);
}

void FakeMdBackend::inject_rsp_user_login(int request_id,
                                          std::optional<CThostFtdcRspUserLoginField> rsp_user_login,
                                          std::optional<CThostFtdcRspInfoField> rsp_info,
                                          bool is_last,
                                          std::chrono::milliseconds delay) {
    FakeMdCallback callback;
    callback.kind = FakeMdCallbackKind::kRspUserLogin;
    callback.request_id = request_id;
    callback.is_last = is_last;
    callback.rsp_user_login = std::move(rsp_user_login);
    callback.rsp_info = std::move(rsp_info);
    inject_callback(std::move(callback), delay);
}

void FakeMdBackend::inject_rsp_user_logout(int request_id,
                                           std::optional<CThostFtdcUserLogoutField> user_logout,
                                           std::optional<CThostFtdcRspInfoField> rsp_info,
                                           bool is_last,
                                           std::chrono::milliseconds delay) {
    FakeMdCallback callback;
    callback.kind = FakeMdCallbackKind::kRspUserLogout;
    callback.request_id = request_id;
    callback.is_last = is_last;
    callback.user_logout = std::move(user_logout);
    callback.rsp_info = std::move(rsp_info);
    inject_callback(std::move(callback), delay);
}

void FakeMdBackend::inject_rsp_error(std::optional<CThostFtdcRspInfoField> rsp_info,
                                     int request_id,
                                     bool is_last,
                                     std::chrono::milliseconds delay) {
    FakeMdCallback callback;
    callback.kind = FakeMdCallbackKind::kRspError;
    callback.request_id = request_id;
    callback.is_last = is_last;
    callback.rsp_info = std::move(rsp_info);
    inject_callback(std::move(callback), delay);
}

void FakeMdBackend::inject_rsp_sub_market_data(
    int request_id,
    std::optional<CThostFtdcSpecificInstrumentField> specific_instrument,
    std::optional<CThostFtdcRspInfoField> rsp_info,
    bool is_last,
    std::chrono::milliseconds delay) {
    FakeMdCallback callback;
    callback.kind = FakeMdCallbackKind::kRspSubMarketData;
    callback.request_id = request_id;
    callback.is_last = is_last;
    callback.specific_instrument = std::move(specific_instrument);
    callback.rsp_info = std::move(rsp_info);
    inject_callback(std::move(callback), delay);
}

void FakeMdBackend::inject_rsp_unsub_market_data(
    int request_id,
    std::optional<CThostFtdcSpecificInstrumentField> specific_instrument,
    std::optional<CThostFtdcRspInfoField> rsp_info,
    bool is_last,
    std::chrono::milliseconds delay) {
    FakeMdCallback callback;
    callback.kind = FakeMdCallbackKind::kRspUnSubMarketData;
    callback.request_id = request_id;
    callback.is_last = is_last;
    callback.specific_instrument = std::move(specific_instrument);
    callback.rsp_info = std::move(rsp_info);
    inject_callback(std::move(callback), delay);
}

void FakeMdBackend::inject_rtn_depth_market_data(CThostFtdcDepthMarketDataField depth_market_data,
                                                 std::chrono::milliseconds delay) {
    FakeMdCallback callback;
    callback.kind = FakeMdCallbackKind::kRtnDepthMarketData;
    callback.depth_market_data = depth_market_data;
    inject_callback(std::move(callback), delay);
}

void FakeMdBackend::set_clock(std::function<std::int64_t()> clock_ms) {
    auto guard = lock();
    clock_ = std::move(clock_ms);
}

std::int64_t FakeMdBackend::now_ms() const {
    auto guard = lock();
    return clock_ ? clock_() : 0;
}

std::optional<std::int64_t> FakeMdBackend::next_callback_due_ms() const {
    auto guard = lock();
    if (pending_callbacks_.empty()) {
        return std::nullopt;
    }
    return pending_callbacks_.begin()->first;
}

std::optional<FakeMdCallback> FakeMdBackend::take_next_callback(std::int64_t now_ms) {
    auto guard = lock();
    if (pending_callbacks_.empty() || pending_callbacks_.begin()->first > now_ms) {
        return std::nullopt;
    }
    auto it = pending_callbacks_.begin();
    FakeMdCallback callback = std::move(it->second);
    pending_callbacks_.erase(it);
    return callback;
}

std::size_t FakeMdBackend::pending_callback_count() const {
    auto guard = lock();
    return pending_callbacks_.size();
}

int FakeMdBackend::consume_return_code(FakeMdRequestKind kind) {
    auto guard = lock();
    std::deque<int>* queue = nullptr;
    int* scalar = nullptr;
    switch (kind) {
        case FakeMdRequestKind::kUserLogin:
            queue = &login_return_codes;
            scalar = &login_return_code;
            break;
        case FakeMdRequestKind::kSubscribeMarketData:
            queue = &subscribe_return_codes;
            scalar = &subscribe_return_code;
            break;
        case FakeMdRequestKind::kUnSubscribeMarketData:
            queue = &unsubscribe_return_codes;
            scalar = &unsubscribe_return_code;
            break;
    }
    if (queue != nullptr && !queue->empty()) {
        const int code = queue->front();
        queue->pop_front();
        return code;
    }
    return scalar != nullptr ? *scalar : 0;
}

FakeMdStep FakeMdBackend::take_step(FakeMdRequestKind kind) {
    auto guard = lock();
    auto it = per_kind_steps_.find(kind);
    if (it != per_kind_steps_.end() && !it->second.empty()) {
        FakeMdStep step = std::move(it->second.front());
        it->second.pop_front();
        return step;
    }
    return FakeMdStep::happy();
}

void FakeMdBackend::on_request(FakeMdRequestKind kind,
                               int request_id,
                               const std::vector<std::string>& instruments) {
    auto guard = lock();
    const FakeMdStep step = take_step(kind);
    schedule_step(kind, request_id, step, instruments);
}

void FakeMdBackend::schedule_step(FakeMdRequestKind kind,
                                  int request_id,
                                  const FakeMdStep& step,
                                  const std::vector<std::string>& instruments) {
    auto guard = lock();
    const std::int64_t due = now_ms() + step.delay.value_or(reply_delay).count();
    std::vector<FakeMdCallback> callbacks;
    switch (step.kind) {
        case FakeMdStep::Kind::kHappy:
            callbacks = happy_callbacks(kind, request_id, instruments);
            break;
        case FakeMdStep::Kind::kReject:
            callbacks = reject_callbacks(kind, request_id, step, instruments);
            break;
        case FakeMdStep::Kind::kRspError: {
            FakeMdCallback callback;
            callback.kind = FakeMdCallbackKind::kRspError;
            callback.request_id = request_id;
            callback.is_last = true;
            callback.rsp_info = error_info(step.error_id, step.error_msg);
            callbacks.push_back(std::move(callback));
            break;
        }
        case FakeMdStep::Kind::kTimeout:
            return;
    }
    if (step.reverse_callbacks) {
        std::reverse(callbacks.begin(), callbacks.end());
    }
    for (auto& callback : callbacks) {
        push_callback(std::move(callback), due);
    }
}

std::vector<FakeMdCallback> FakeMdBackend::happy_callbacks(
    FakeMdRequestKind kind, int request_id, const std::vector<std::string>& instruments) const {
    std::vector<FakeMdCallback> callbacks;
    switch (kind) {
        case FakeMdRequestKind::kUserLogin: {
            FakeMdCallback callback;
            callback.kind = FakeMdCallbackKind::kRspUserLogin;
            callback.request_id = request_id;
            callback.is_last = true;
            callback.rsp_info = ok_info();
            CThostFtdcRspUserLoginField login{};
            if (!user_login_requests.empty()) {
                copy_text(login.BrokerID, user_login_requests.back().field.BrokerID);
                copy_text(login.UserID, user_login_requests.back().field.UserID);
            }
            copy_text(login.TradingDay, login_trading_day);
            copy_text(login.SysVersion, login_sys_version);
            login.FrontID = login_front_id;
            login.SessionID = login_session_id;
            copy_text(login.MaxOrderRef, login_max_order_ref);
            callback.rsp_user_login = login;
            callbacks.push_back(std::move(callback));
            break;
        }
        case FakeMdRequestKind::kSubscribeMarketData:
            for (const auto& instrument : instruments) {
                FakeMdCallback callback;
                callback.kind = FakeMdCallbackKind::kRspSubMarketData;
                callback.request_id = request_id;
                callback.is_last = true;
                callback.rsp_info = ok_info();
                callback.specific_instrument = specific_instrument_field(instrument);
                callbacks.push_back(std::move(callback));
            }
            break;
        case FakeMdRequestKind::kUnSubscribeMarketData:
            for (const auto& instrument : instruments) {
                FakeMdCallback callback;
                callback.kind = FakeMdCallbackKind::kRspUnSubMarketData;
                callback.request_id = request_id;
                callback.is_last = true;
                callback.rsp_info = ok_info();
                callback.specific_instrument = specific_instrument_field(instrument);
                callbacks.push_back(std::move(callback));
            }
            break;
    }
    return callbacks;
}

std::vector<FakeMdCallback> FakeMdBackend::reject_callbacks(
    FakeMdRequestKind kind,
    int request_id,
    const FakeMdStep& step,
    const std::vector<std::string>& instruments) const {
    std::vector<FakeMdCallback> callbacks;
    auto reject_info = error_info(step.error_id, step.error_msg);
    switch (kind) {
        case FakeMdRequestKind::kUserLogin: {
            FakeMdCallback callback;
            callback.kind = FakeMdCallbackKind::kRspUserLogin;
            callback.request_id = request_id;
            callback.is_last = true;
            callback.rsp_info = reject_info;
            callbacks.push_back(std::move(callback));
            break;
        }
        case FakeMdRequestKind::kSubscribeMarketData:
            for (const auto& instrument : instruments) {
                FakeMdCallback callback;
                callback.kind = FakeMdCallbackKind::kRspSubMarketData;
                callback.request_id = request_id;
                callback.is_last = true;
                callback.rsp_info = reject_info;
                callback.specific_instrument = specific_instrument_field(instrument);
                callbacks.push_back(std::move(callback));
            }
            break;
        case FakeMdRequestKind::kUnSubscribeMarketData:
            for (const auto& instrument : instruments) {
                FakeMdCallback callback;
                callback.kind = FakeMdCallbackKind::kRspUnSubMarketData;
                callback.request_id = request_id;
                callback.is_last = true;
                callback.rsp_info = reject_info;
                callback.specific_instrument = specific_instrument_field(instrument);
                callbacks.push_back(std::move(callback));
            }
            break;
    }
    return callbacks;
}

void FakeMdBackend::push_callback(FakeMdCallback callback, std::int64_t due_ms) {
    auto guard = lock();
    pending_callbacks_.emplace(due_ms, std::move(callback));
}

void FakeMdBackend::reset_payload_defaults() {
    auto guard = lock();
    const FakeMdBackend defaults;
    reply_delay = defaults.reply_delay;
    login_trading_day = defaults.login_trading_day;
    login_sys_version = defaults.login_sys_version;
    login_front_id = defaults.login_front_id;
    login_session_id = defaults.login_session_id;
    login_max_order_ref = defaults.login_max_order_ref;
}

void FakeMdBackend::reset() {
    auto guard = lock();
    user_login_requests.clear();
    subscribe_requests.clear();
    unsubscribe_requests.clear();

    login_return_code = 0;
    login_return_codes.clear();
    subscribe_return_code = 0;
    subscribe_return_codes.clear();
    unsubscribe_return_code = 0;
    unsubscribe_return_codes.clear();

    init_called = false;
    released = false;
    registered_spi = nullptr;
    registered_fronts.clear();

    pending_callbacks_.clear();
    per_kind_steps_.clear();
    reset_payload_defaults();
}

}  // namespace dztrader::ctp::test
