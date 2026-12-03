#ifndef DZTRADER_CTP_TD_PERSIST_RECORDS_H_
#define DZTRADER_CTP_TD_PERSIST_RECORDS_H_

#include <cstdint>

#include <dztrader/struct.h>  // DzOrderReport/DzTradeReport

namespace dztrader::ctp {

// ============================================================================
// orders.ext JSON 键（schema v1 柜台扩展列）: 写端 td_persist_rows.cpp 与
// 读端 td_day_load.cpp 共用同一组常量, 禁止两处各写一份字面量
// ============================================================================
inline constexpr char kOrderExtOrderRef[] = "order_ref";
inline constexpr char kOrderExtOrderSysId[] = "order_sys_id";
inline constexpr char kOrderExtVolumeCanceled[] = "volume_canceled";
inline constexpr char kOrderExtUpdateTime[] = "update_time";
inline constexpr char kOrderExtErrorId[] = "error_id";
inline constexpr char kOrderExtErrorMessage[] = "error_msg";
/// 父单拆单后该 leg 的**真实开平**（#580）。`orders.position_effect` 列存的是**父单语义**
/// （AUTO 委托写 AUTO，策略/前端看到的就是它）；而这个 leg 实际发的开平只落在这里，供内部
/// 冻结推导与重启重建使用。
///
/// **只在两者不同时写**（即仅 AUTO 父单）：显式开平标志的父单与 leg 开平相同，多写一个键是
/// 纯冗余。未写 = 两者相同，读端用列值即可（老版本读端遇未知键取零值不崩，符合 ADR 0041 §1）。
inline constexpr char kOrderExtLegPositionEffect[] = "leg_position_effect";

// ============================================================================
// SQL-ready POD 记录: 复用 strategy_api 结构体 + 组合扩展 SQL 特有字段
// 设计: strategy_api 的 DzOrderReport/DzTradeReport 等是 SHM 帧格式, 缺少
// CTP 特有字段 (order_ref/external_order_id/error_msg 等). 用组合方式扩展,
// 避免字段重复定义, 便于 SHM 帧与 SQL 记录互转.
// 合约记录 (InstrumentRecord) 由 libs/tdstore 提供 (后端无关规范记录).
// ============================================================================

/// 委托记录 (对应 orders 表, 去重 key = account_id + order_id).
/// DzOrderReport 是 SHM 帧格式, 缺少 CTP 特有字段.
struct OrderRecord {
    DzOrderReport base;          ///< SHM 帧字段 (order_id/strategy_id/instrument_id/...)
    char trading_day[9];         ///< "YYYYMMDD" 文本 (schema v1 date 列, base.date 是 DzDate)
    char order_ref[13];          ///< CTP OrderRef (12 位 + null)
    char external_order_id[21];  ///< CTP OrderSysID (20 位 + null)
    int8_t is_external;          ///< 是否外部订单 (CTP 返回的, 非本系统发出)
    /// 父单拆单后该 leg 的**真实开平**（#580 / ADR 0069 Consequences）。
    ///
    /// `base.position_effect` 是**父单语义**（AUTO 委托对外就是 AUTO）；本字段是内部事实：
    /// 这个 leg 实际发的是哪个开平。两者只在 AUTO 父单下不同。
    ///
    /// **哨兵取 `AUTO`（= 0）而不是 `UNKNOWN`**：① `OrderRecord rec{}` 零初始化即 0，用 0
    /// 当「未写」天然安全；② leg 的真实开平**永远不可能是 AUTO**（发往柜台的每个 leg 都是已
    /// 解析的显式开平，`to_input_order_field` 明确拒绝 AUTO），所以用 AUTO 作哨兵不会与任何
    /// 真实值冲突。用 `UNKNOWN`（-128）当哨兵会踩零初始化的坑：显式开平的记录被误读成
    /// 「leg 开平 = AUTO」。
    ///
    /// **为什么必须持久化**：重启后 `apply_position_query` 要用活动委托重建冻结，而冻结推导
    /// 只认平仓开平（`PositionHolding::apply_order` 对 AUTO 直接 return）。只恢复父单 AUTO
    /// 会让在飞平仓腿的冻结凭空消失 → 可用量虚高 → 超平。
    int8_t leg_position_effect;  ///< 见上；AUTO（= 0）= 与父单相同（不重复存）
    char reserved[6];            ///< 对齐 int32_t volume_canceled 到 8 字节边界
    int32_t volume_canceled;     ///< 已撤数量
    int64_t insert_time;         ///< epoch seconds (会话交易日 + CTP InsertTime, 不采信 InsertDate)
    int64_t update_time;         ///< epoch seconds (会话交易日 + CTP UpdateTime)
    int32_t error_id;            ///< CTP ErrorID
    char error_msg[128];         ///< CTP ErrorMsg (GBK->UTF8)

    /// 该 leg 的真实开平（未持久化 leg 开平时回落到父单语义，即显式标志场景）。
    [[nodiscard]] DzPositionEffect leg_effect() const noexcept {
        return leg_position_effect == DZ_POSITION_EFFECT_AUTO
                   ? base.position_effect
                   : static_cast<DzPositionEffect>(leg_position_effect);
    }
};

/// 成交记录 (对应 trades 表, 去重 key = account_id + date + exchange_id + trade_id).
/// 字段与 schema v1 列一一对应 (ADR 0041); 无 schema 列的派生字段一律不存这里.
struct TradeRecord {
    DzTradeReport base;   ///< SHM 帧字段
    char trading_day[9];  ///< "YYYYMMDD" 文本 (schema v1 date 列)
};

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_PERSIST_RECORDS_H_
