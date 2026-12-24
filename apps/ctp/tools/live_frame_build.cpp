#include "tools/live_frame_build.h"

#include <dztrader/core/string_util.h>

namespace dztrader::ctp::live {

DzOrderReq build_order_req(const OrderInput& input, DzOrderId order_id) {
    DzOrderReq req{};
    req.order_id = order_id;
    // 平台保留策略标识: 验证动作由人触发, 不属于任何策略 (ADR 0041 决策 3).
    copy_string(req.strategy_id, DZ_STRATEGY_ID_MANUAL, true);
    copy_string(req.account_id, input.account_id.c_str(), true);
    copy_string(req.instrument_id, input.instrument_id.c_str(), true);
    req.remark[0] = '\0';
    req.price = input.price;
    req.volume = static_cast<DzVolume>(input.volume);
    req.direction = input.short_side ? DZ_DIRECTION_SHORT : DZ_DIRECTION_LONG;
    // 固定限价开仓: 与 td 网关对 DZ_PRICE_LIMIT 的映射一致, 且是最常用的
    // 「挂一张不会成交的远价单」形态 (见头文件说明).
    req.price_type = DZ_PRICE_LIMIT;
    req.position_effect = DZ_POSITION_EFFECT_OPEN;
    return req;
}

DzOrderCancelReq build_cancel_req(const std::string& account_id, DzOrderId order_id) {
    DzOrderCancelReq req{};
    req.order_id = order_id;
    copy_string(req.account_id, account_id.c_str(), true);
    return req;
}

DzAccountStatus build_account_ready(const std::string& account_id,
                                    DzDate date,
                                    const std::string& gateway_name) {
    DzAccountStatus status{};
    copy_string(status.account_id, account_id.c_str(), true);
    copy_string(status.gateway_name, gateway_name.c_str(), true);
    status.date = date;
    status.state = DZ_ACCOUNT_READY;
    return status;
}

}  // namespace dztrader::ctp::live
