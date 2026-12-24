#ifndef DZTRADER_CTP_TESTS_FAKE_CTP_FAKE_MD_BACKEND_H_
#define DZTRADER_CTP_TESTS_FAKE_CTP_FAKE_MD_BACKEND_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <ThostFtdcMdApi.h>

namespace dztrader::ctp::test {

class FakeMdApi;

/// 一条被假 MD API 记录的用户登录请求（真正构造出的字段 + 传入的 nRequestID）。
struct FakeMdUserLoginRequest {
    CThostFtdcReqUserLoginField field{};
    int request_id = -1;
    /// 请求时刻的测试虚拟时钟（毫秒；由 `FakeMdBackend::set_clock` 注入；未注入为 0）。
    std::int64_t clock_ms = 0;
};

/// 一条被假 MD API 记录的订阅行情请求（`SubscribeMarketData` 无 nRequestID）。
struct FakeMdSubscribeRequest {
    std::vector<std::string> instruments;
    std::int64_t clock_ms = 0;
};

/// 一条被假 MD API 记录的退订行情请求（`UnSubscribeMarketData` 无 nRequestID）。
struct FakeMdUnSubscribeRequest {
    std::vector<std::string> instruments;
    std::int64_t clock_ms = 0;
};

/// 测试后端支持的 MD 请求种类（真实生产 md 源码只发这三类请求）。
enum class FakeMdRequestKind : std::uint8_t {
    kUserLogin,
    kSubscribeMarketData,
    kUnSubscribeMarketData,
};

/// 单次 MD 请求的柜台侧处理结果（故障注入 / 显式脚本步骤）。
///
/// 语义：
/// - `kHappy`：按后端 payload 配置生成默认 happy path 应答（登录成功 / 每合约一条订阅确认 /
///   每合约一条退订确认），按虚拟时钟到期入队。
/// - `kReject`：柜台拒绝——登录生成带 `ErrorID = error_id` 的 `OnRspUserLogin`；订阅/退订按
///   合约逐个生成带错误码的 `OnRspSubMarketData` / `OnRspUnSubMarketData`。
/// - `kRspError`：通用错误响应 `OnRspError`（一条，按 `request_id` 路由）。
/// - `kTimeout`：不应答（不产生回调；由测试端/生产超时逻辑收口）。
///
/// `delay` 覆盖默认应答延迟（`FakeMdBackend::reply_delay`）；未给时回落到该默认值。
/// `reverse_callbacks` 为真时把本次请求生成的回调序列倒序交付（乱序故障注入）。
struct FakeMdStep {
    enum class Kind : std::uint8_t {
        kHappy,
        kReject,
        kRspError,
        kTimeout,
    };

    Kind kind = Kind::kHappy;
    int error_id = 0;
    std::string error_msg;
    std::optional<std::chrono::milliseconds> delay;
    bool reverse_callbacks = false;

    [[nodiscard]] static FakeMdStep happy() { return FakeMdStep{}; }
    [[nodiscard]] static FakeMdStep reject(int error_id, std::string error_msg = {});
    [[nodiscard]] static FakeMdStep rsp_error(int error_id, std::string error_msg = {});
    [[nodiscard]] static FakeMdStep timeout();
    /// 覆盖应答/事件延迟（相对请求到达的虚拟毫秒）。
    [[nodiscard]] FakeMdStep with_delay(std::chrono::milliseconds by) const;
    /// 本次请求生成的回调倒序交付（乱序）。
    [[nodiscard]] FakeMdStep reversed() const;
};

/// 柜台侧回调种类（默认 happy path 与显式注入共用的待泵交付单元）。
enum class FakeMdCallbackKind : std::uint8_t {
    kFrontConnected,
    kFrontDisconnected,
    kHeartBeatWarning,
    kRspUserLogin,
    kRspUserLogout,
    kRspError,
    kRspSubMarketData,
    kRspUnSubMarketData,
    kRtnDepthMarketData,
};

/// 一条待测试端泵交付的柜台侧回调（与一次 CTP MdSpi 回调一一对应）。
struct FakeMdCallback {
    FakeMdCallbackKind kind = FakeMdCallbackKind::kFrontConnected;
    int request_id = -1;
    bool is_last = true;
    int disconnect_reason = 0;
    int time_lapse = 0;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    std::optional<CThostFtdcRspUserLoginField> rsp_user_login;
    std::optional<CThostFtdcUserLogoutField> user_logout;
    std::optional<CThostFtdcSpecificInstrumentField> specific_instrument;
    std::optional<CThostFtdcDepthMarketDataField> depth_market_data;
};

/// 测试后端：假 MD API 的柜台侧行为与记录（参照 `FakeCtpBackend` 的 MD 独立实现）。
///
/// 能力：
/// 1. **默认 happy path 自动应答**：请求发送成功（返回码 0）后按 payload 配置生成登录成功 /
///    每合约订阅确认 / 每合约退订确认回调，进入待泵队列；每条回调带虚拟时钟到期时刻。
/// 2. **故障注入与显式回调**：`push_step` 按请求种类排队覆盖（拒绝 / OnRspError / 超时 /
///    延迟 / 乱序）；`*_return_codes` FIFO 队列覆盖同步返回码；`inject_*` 直接向泵队列注入
///    连接/断线/心跳、登录/错误/订阅/退订/行情等任意柜台侧回调。
///
/// 后端本身不启线程；响应不会自动送达 SPI：测试端经 `MdApiAssemblyFixture` 的泵在虚拟时钟
/// 到期时调用已注册的 `CThostFtdcMdSpi` 虚方法（不 sleep、不依赖真实时间）。
class FakeMdBackend {
public:
    // === 请求记录（按调用顺序）===
    std::vector<FakeMdUserLoginRequest> user_login_requests;
    std::vector<FakeMdSubscribeRequest> subscribe_requests;
    std::vector<FakeMdUnSubscribeRequest> unsubscribe_requests;

    // === 同步返回码配置（FIFO 队列优先于标量回落）===
    int login_return_code = 0;
    std::deque<int> login_return_codes;
    int subscribe_return_code = 0;
    std::deque<int> subscribe_return_codes;
    int unsubscribe_return_code = 0;
    std::deque<int> unsubscribe_return_codes;

    // === 控制面记录 ===
    bool init_called = false;                    ///< Init() 是否被调用
    bool released = false;                       ///< Release() 是否被调用
    CThostFtdcMdSpi* registered_spi = nullptr;   ///< RegisterSpi 记录
    std::vector<std::string> registered_fronts;  ///< RegisterFront 记录（按调用顺序）

    // === 默认 happy path 应答 payload 配置（用例可按需覆盖）===
    /// 默认应答延迟（虚拟毫秒）：MD 无查询流控，默认同刻交付。
    static constexpr std::chrono::milliseconds kDefaultReplyDelay{0};
    std::chrono::milliseconds reply_delay{kDefaultReplyDelay};
    std::string login_trading_day{"20261009"};  ///< 登录响应 TradingDay（"YYYYMMDD"）
    std::string login_sys_version{"v6.7.13"};   ///< 登录响应 SysVersion
    int login_front_id = 1;                     ///< 登录响应 FrontID
    int login_session_id = 1;                   ///< 登录响应 SessionID
    std::string login_max_order_ref{"0"};       ///< 登录响应 MaxOrderRef

    // === 故障注入 / 显式回调注入接口 ===
    /// 为 `kind` 请求排队一步柜台行为（FIFO；耗尽后回落默认 happy path）。
    void push_step(FakeMdRequestKind kind, FakeMdStep step);
    /// 显式注入一条任意柜台侧回调（按虚拟时钟到期交付）。
    void inject_callback(FakeMdCallback callback,
                         std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// 注入前连接回调（默认 0 延迟，虚拟时钟同刻由泵交付）。
    void inject_front_connected(std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// 注入前断线回调。
    void inject_front_disconnected(int reason = 0,
                                   std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// 注入心跳超时警告回调。
    void inject_heartbeat_warning(int time_lapse = 0,
                                  std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// 注入登录响应（`rsp_user_login` / `rsp_info` 为空按 nullptr 交付）。
    void inject_rsp_user_login(int request_id,
                               std::optional<CThostFtdcRspUserLoginField> rsp_user_login,
                               std::optional<CThostFtdcRspInfoField> rsp_info = std::nullopt,
                               bool is_last = true,
                               std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// 注入登出响应。
    void inject_rsp_user_logout(int request_id,
                                std::optional<CThostFtdcUserLogoutField> user_logout,
                                std::optional<CThostFtdcRspInfoField> rsp_info = std::nullopt,
                                bool is_last = true,
                                std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// 注入错误响应 OnRspError（`rsp_info` 为空按 nullptr 交付）。
    void inject_rsp_error(std::optional<CThostFtdcRspInfoField> rsp_info,
                          int request_id,
                          bool is_last = true,
                          std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// 注入订阅确认 OnRspSubMarketData（`specific_instrument` / `rsp_info` 为空按 nullptr 交付）。
    void inject_rsp_sub_market_data(
        int request_id,
        std::optional<CThostFtdcSpecificInstrumentField> specific_instrument,
        std::optional<CThostFtdcRspInfoField> rsp_info = std::nullopt,
        bool is_last = true,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// 注入退订确认 OnRspUnSubMarketData。
    void inject_rsp_unsub_market_data(
        int request_id,
        std::optional<CThostFtdcSpecificInstrumentField> specific_instrument,
        std::optional<CThostFtdcRspInfoField> rsp_info = std::nullopt,
        bool is_last = true,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));
    /// 注入行情推送 OnRtnDepthMarketData。
    void inject_rtn_depth_market_data(
        CThostFtdcDepthMarketDataField depth_market_data,
        std::chrono::milliseconds delay = std::chrono::milliseconds(0));

    // === 虚拟时钟与泵接口（由夹具驱动）===
    /// 注入测试虚拟时钟（返回毫秒）；未注入时恒为 0。
    void set_clock(std::function<std::int64_t()> clock_ms);
    [[nodiscard]] std::int64_t now_ms() const;
    /// 最早待交付回调的到期时刻（无待交付回调 → nullopt）。
    [[nodiscard]] std::optional<std::int64_t> next_callback_due_ms() const;
    /// 取出最早一条已到期（`due_ms <= now_ms`）的回调；无到期回调 → nullopt。
    /// 同刻到期按入队顺序交付。
    [[nodiscard]] std::optional<FakeMdCallback> take_next_callback(std::int64_t now_ms);
    [[nodiscard]] std::size_t pending_callback_count() const;

    /// 清空全部记录、返回码配置、payload 配置、步骤队列与待交付回调，回到默认（保留注入的时钟）。
    void reset();

    /// 后端状态锁：夹具/测试读取记录或批量操作时先取本锁；`FakeMdApi` 内部用同一把锁。
    [[nodiscard]] std::unique_lock<std::recursive_mutex> lock() const {
        return std::unique_lock<std::recursive_mutex>(mutex_);
    }

private:
    friend class FakeMdApi;

    [[nodiscard]] int consume_return_code(FakeMdRequestKind kind);
    /// FakeMdApi 在请求发送成功（返回码 0 且请求已记录）后调用：消费步骤并生成待泵回调。
    void on_request(FakeMdRequestKind kind,
                    int request_id,
                    const std::vector<std::string>& instruments);
    [[nodiscard]] FakeMdStep take_step(FakeMdRequestKind kind);
    void schedule_step(FakeMdRequestKind kind,
                       int request_id,
                       const FakeMdStep& step,
                       const std::vector<std::string>& instruments);
    [[nodiscard]] std::vector<FakeMdCallback> happy_callbacks(
        FakeMdRequestKind kind, int request_id, const std::vector<std::string>& instruments) const;
    [[nodiscard]] std::vector<FakeMdCallback> reject_callbacks(
        FakeMdRequestKind kind,
        int request_id,
        const FakeMdStep& step,
        const std::vector<std::string>& instruments) const;
    void push_callback(FakeMdCallback callback, std::int64_t due_ms);
    void reset_payload_defaults();

    std::function<std::int64_t()> clock_;
    /// 待召回的柜台侧回调：key = 虚拟到期时刻（毫秒），同 key 按入队顺序稳定交付。
    std::multimap<std::int64_t, FakeMdCallback> pending_callbacks_;
    std::map<FakeMdRequestKind, std::deque<FakeMdStep>> per_kind_steps_;
    mutable std::recursive_mutex mutex_;
};

}  // namespace dztrader::ctp::test

#endif  // DZTRADER_CTP_TESTS_FAKE_CTP_FAKE_MD_BACKEND_H_
