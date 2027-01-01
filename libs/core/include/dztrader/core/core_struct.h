#ifndef DZTRADER_CORE_CORE_STRUCT_H
#define DZTRADER_CORE_CORE_STRUCT_H

#include <string>
#include <nlohmann/json.hpp>

#include <dztrader/structs.h>
#include <dztrader/types.h>

namespace dztrader {

DZ_ASSERT_SHM_LAYOUT(LogicalPosition, {
    AccountId account_id;
    InstrumentId instrument_id;
    StrategyId strategy_id;
    LargeVolume net_volume;  ///< 净手数（聚合量，正=多，负=空，0=无持仓）
});

DZ_ASSERT_SHM_LAYOUT(OrderReq, {
    OrderId order_id;
    StrategyId strategy_id;
    AccountId account_id;
    InstrumentId instrument_id;
    OrderRemark remark;
    double price;
    Volume volume;
    Direction direction;
    PriceType price_type;
    PositionEffect position_effect;
    char reserved[1];
});

DZ_ASSERT_SHM_LAYOUT(OrderCancelReq, {
    OrderId order_id;
    AccountId account_id;  ///< 账户标识（basic 帧下撤单路由依据，契约 td-order）
});

/// 账户状态查询请求 (FRAME_TD_QUERY_ACCOUNT_STATUS, basic 广播帧, 契约 account-status)
DZ_ASSERT_SHM_LAYOUT(AccountStatusReq, {
    AccountId account_id;  ///< 目标账户; 空串 = 所有账户
});

enum class SubscribeAction : int {
    Subscribe = 0,
    Unsubscribe = 1,
    UnsubscribeAll = 2,
};

NLOHMANN_JSON_SERIALIZE_ENUM(SubscribeAction,
                             {
                                 {SubscribeAction::Subscribe, 0},
                                 {SubscribeAction::Unsubscribe, 1},
                                 {SubscribeAction::UnsubscribeAll, 2},
                             })

struct SubscribeReq {
    std::string instance_id;
    SubscribeAction action = SubscribeAction::Subscribe;
    bool replace = false;
    std::vector<std::string> instruments;
    NLOHMANN_DEFINE_TYPE_INTRUSIVE(SubscribeReq, instance_id, action, replace, instruments)
};

}  // namespace dztrader

#endif  // DZTRADER_CORE_CORE_STRUCT_H
