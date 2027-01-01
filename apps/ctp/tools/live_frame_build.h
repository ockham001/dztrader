#ifndef DZTRADER_CTP_TOOLS_LIVE_FRAME_BUILD_H_
#define DZTRADER_CTP_TOOLS_LIVE_FRAME_BUILD_H_

// 实机验证用的契约帧构造（#561）。
//
// 为什么做成纯函数: 帧内容必须与策略 SDK 的 `dz_place_order` / `dz_cancel_order`
// **完全同形**（同帧类型、同 payload 字段、同策略标识语义），否则实机验证证明的不是
// 生产路径。构造逻辑一旦和 CLI 的 argparse / SHM 写入混在一起就只能靠实机试，
// 而实机一次往返是分钟级；抽成纯函数后字段可直接单测（`td_live_frame_build_test`）。
//
// 与生产发送端的差异**只有一处**: 策略标识。验证工具用保留值
// `dztrader::platform::STRATEGY_ID_MANUAL` （平台手工单，ADR
// 0041），因为验证动作由人触发、不属于任何策略；生产路径由策略上下文 填自己的裸名。

#include <cstdint>
#include <string>

#include <dztrader/core/core_struct.h>
#include <dztrader/platform/strategy_identity.h>
#include <dztrader/types.h>
#include <dztrader/structs.h>

namespace dztrader::ctp::live {

/// 下单请求的输入（CLI 参数 → 结构体字段的唯一映射点）。
struct OrderInput {
    std::string account_id;
    std::string instrument_id;
    double price = 0.0;
    int32_t volume = 0;
    bool short_side = false;  ///< false = 买开多, true = 卖开空
};

/// 构造 `dztrader::FRAME_TD_ORDER_REQ` 的 payload。
///
/// 固定为「限价 + 开仓 + GFD/AV」——与 td 网关对 `dztrader::PriceType::Limit` 的映射一致
/// （tn_ctp_mapping 的 ORDERTYPE_VT2CTP）。验证时最常用的就是「挂一张不会成交的
/// 远价限价单」，所以不暴露 price_type / position_effect 参数：多一个可调旋钮，
/// 就多一次「验证的到底是哪条路径」的歧义。
/// @param input  账户/合约/价格/手数/方向
/// @param order_id 由全平台共享计数器分配的订单号（生产同源，不得本地自造）
dztrader::OrderReq build_order_req(const OrderInput& input, dztrader::OrderId order_id);

/// 构造 `dztrader::FRAME_TD_ORDER_CANCEL_REQ` 的 payload（路由 account_id + 定位 order_id）。
dztrader::OrderCancelReq build_cancel_req(const std::string& account_id,
                                          dztrader::OrderId order_id);

/// 构造 `dztrader::FRAME_ACCOUNT_STATUS` 的 payload（验证工具注入账户 Ready 用）。
///
/// 字段与 td 网关登录链的权威回报同形：身份 = account_id + gateway_name，date 为
/// 交易日（距纪元天数），state 固定 `dztrader::AccountState::Ready`。真实栈的 Ready 由 td 网关
/// 登录链推送；这里只供隔离验证栈构造同形帧。
/// @param account_id   账户标识（截断拷贝）
/// @param date         交易日（距纪元天数）
/// @param gateway_name 网关进程名（如 `dztd_ctp`；截断拷贝）
dztrader::AccountStatus build_account_ready(const std::string& account_id,
                                            dztrader::Date date,
                                            const std::string& gateway_name);

}  // namespace dztrader::ctp::live

#endif  // DZTRADER_CTP_TOOLS_LIVE_FRAME_BUILD_H_
