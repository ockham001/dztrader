#ifndef DZTRADER_CTP_MD_EVENTS_H_
#define DZTRADER_CTP_MD_EVENTS_H_

// 行情源 SPI 事件族 (0–13): MdEventType / MdEvent / md *Field 结构 /
// MdEvent::delete_data 释放 / MdSpscQueue 队列别名由本文件自洽持有.
// OnRtnDepthMarketData 不入队, 由 SPI 线程直接写 SHM (低延迟路径).

#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>

#include <boost/lockfree/spsc_queue.hpp>
#include <magic_enum/magic_enum.hpp>
#include <spdlog/spdlog.h>

#include <ThostFtdcUserApiStruct.h>

#include "common/event_queue.h"

namespace dztrader::ctp {

/// 行情源 SPI 回调事件类型 (编号 0–13)。
/// OnRtnDepthMarketData 不入队, 由 SPI 线程直接写 SHM (低延迟路径)。
enum class MdEventType : int16_t {
    Unknown = 0,
    OnFrontConnected = 1,               ///< 前置连接成功
    OnFrontDisconnected = 2,            ///< 前置连接断开
    OnHeartbeatWarning = 3,             ///< 心跳超时警告
    OnRspUserLogin = 4,                 ///< 登录响应
    OnRspUserLogout = 5,                ///< 登出响应
    OnRspQueryMulticastInstrument = 6,  ///< 组播合约查询响应 (预留)
    OnRspError = 7,                     ///< 错误响应
    OnRspSubMarketData = 8,             ///< 订阅行情响应
    OnRspUnsubMarketData = 9,           ///< 退订行情响应
    OnRspSubForQuoteSp = 10,            ///< 订阅询价响应 (预留)
    OnRspUnsubForQuoteSp = 11,          ///< 退订询价响应 (预留)
    OnRtnDepthMarketData = 12,          ///< 行情推送 (不入队, 直写 SHM)
    OnRtnForQuoteResp = 13,             ///< 询价响应 (预留)
};

/// SPI 线程到主线程的事件载体。
/// data 指向对应 MdEventType 的 *Field 结构体, 由 push 端 new, pop 端 delete。
struct MdEvent {
    void* data = nullptr;
    MdEventType type = MdEventType::Unknown;

    /// 按 MdEventType 释放 data (析构清理用, 不调 handler)。
    /// Unknown 类型无法确定构造类型, 不释放 (由调用方记日志)。
    void delete_data() noexcept;
};

/// OnFrontConnected 回调数据
struct OnFrontConnectedField {
    std::chrono::system_clock::time_point rsp_time;
};

/// OnFrontDisconnected 回调数据
struct OnFrontDisconnectedField {
    int reason;
};

/// OnHeartbeatWarning 回调数据
struct OnHeartBeatWarningField {
    int time_lapse;
};

/// OnRspUserLogin 回调数据
struct OnRspUserLoginField {
    std::optional<CThostFtdcRspUserLoginField> rsp_user_login;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    /// 当前交易日距纪元天数。登录成功且 TradingDay 解析成功时为有效值。
    /// 解析失败时保持 days_since_epoch_ 当前值 (首次登录为哨兵 INT32_MIN,
    /// 重连后为上次有效值)。下游应结合 trading_day_parse_error 字段判断是否可信。
    int32_t days_since_epoch = std::numeric_limits<int32_t>::min();
    /// 交易日解析错误信息 (仅 trading_day 格式非法时填, 否则为 nullopt)
    std::optional<std::string> trading_day_parse_error;
    /// 收到响应的时间戳
    std::chrono::system_clock::time_point rsp_time;
};

/// OnRspUserLogout 回调数据
struct OnRspUserLogoutField {
    std::optional<CThostFtdcUserLogoutField> user_logout;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
    /// 交易日距离纪元的天数。复用 spi 线程 login 时写入的 days_since_epoch_ 缓存值
    /// (logout 本身不重新解析 trading_day, 因此该值与 login 时刻一致)
    int32_t days_since_epoch = std::numeric_limits<int32_t>::min();
};

/// OnRspError 回调数据
struct OnRspErrorField {
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
};

/// OnRspSubMarketData / OnRspUnsubMarketData 回调数据
struct OnRspSubMarketDataField {
    std::optional<CThostFtdcSpecificInstrumentField> specific_instrument;
    std::optional<CThostFtdcRspInfoField> rsp_info;
    int request_id = -1;
    bool is_last = true;
};

using OnRspUnSubMarketDataField = OnRspSubMarketDataField;

// --- MdEvent::delete_data 实现 (需所有 *Field 定义可见) ---

inline void MdEvent::delete_data() noexcept {
    switch (type) {
        case MdEventType::OnFrontConnected:
            delete static_cast<OnFrontConnectedField*>(data);  // NOLINT
            break;
        case MdEventType::OnFrontDisconnected:
            delete static_cast<OnFrontDisconnectedField*>(data);  // NOLINT
            break;
        case MdEventType::OnHeartbeatWarning:
            delete static_cast<OnHeartBeatWarningField*>(data);  // NOLINT
            break;
        case MdEventType::OnRspUserLogin:
            delete static_cast<OnRspUserLoginField*>(data);  // NOLINT
            break;
        case MdEventType::OnRspUserLogout:
            delete static_cast<OnRspUserLogoutField*>(data);  // NOLINT
            break;
        case MdEventType::OnRspError:
            delete static_cast<OnRspErrorField*>(data);  // NOLINT
            break;
        case MdEventType::OnRspSubMarketData:
            delete static_cast<OnRspSubMarketDataField*>(data);  // NOLINT
            break;
        case MdEventType::OnRspUnsubMarketData:
            delete static_cast<OnRspUnSubMarketDataField*>(data);  // NOLINT
            break;
        default:
            // 未入队类型 (OnRtnDepthMarketData 走 SHM 直写) 或 Unknown
            // 不应出现在事件队列中, 出现则记日志 (data 不释放, 调用方处理)
            if (data != nullptr) {
                SPDLOG_ERROR("event delete_data unhandled type | type={} data={}",
                             magic_enum::enum_name(type), data);
            }
            break;
    }
    data = nullptr;
}

/// SPSC 事件队列: 单生产者 (SPI 线程) + 单消费者 (主线程).
using MdSpscQueue = EventQueue<MdEvent, boost::lockfree::spsc_queue<MdEvent>>;

using MdSpscQueuePtr = std::shared_ptr<MdSpscQueue>;

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_MD_EVENTS_H_
