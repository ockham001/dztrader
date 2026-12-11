#ifndef DZTRADER_CTP_TD_PERSIST_RECORDS_H_
#define DZTRADER_CTP_TD_PERSIST_RECORDS_H_

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <dztrader/struct.h>  // DzOrderReport/DzTradeReport

namespace dztrader::ctp {

// ============================================================================
// orders.ext JSON 键（交易库柜台扩展列）: 写端 td_persist_rows.cpp 与
// 读端 td_day_load.cpp 共用同一组常量, 禁止两处各写一份字面量
// ============================================================================
inline constexpr char kOrderExtOrderRef[] = "order_ref";
inline constexpr char kOrderExtOrderSysId[] = "order_sys_id";
inline constexpr char kOrderExtVolumeCanceled[] = "volume_canceled";
inline constexpr char kOrderExtUpdateTime[] = "update_time";
inline constexpr char kOrderExtErrorId[] = "error_id";
inline constexpr char kOrderExtErrorMessage[] = "error_msg";
/// 父单拆单后**全部 leg 的明细数组**（#583 / ADR 0067 决策 4）。
///
/// 为什么需要（缺失即静默错账）：`orders` 表每父单一行，单值 `order_ref` / `order_sys_id`
/// 只能表示主 leg。AUTO 拆成 N 个 leg 后，其余 N-1 个 leg 的柜台身份无处恢复 ——
/// 进程重启后「点一次撤单」只撤得掉主 leg；CTP 重放这些 leg 时因 `OrderRef` 映射缺失被当成
/// **外部单**新造 `order_id`（orders 行数虚增、成交挂到假 id、均价永久错）。
///
/// **键集的来源**：ADR 0067 决策 4 规定「数组键存在 + 不新增表 + 单值键向后兼容」，并给出
/// 最小键集 `{order_ref, order_sys_id, effect, volume, volume_traded}`；本实现另加
/// `status` / `volume_canceled` / `time` / `insert_time` / `update_time` —— 它们是重启后
/// 「跳过已终态 leg」「冻结重建」「重放逐 leg 去重」的必需事实（决策 9 的对比集也含
/// `volume_canceled`）。ADR 一经 Accepted 不修改，完整键集登记在
/// `docs/components/dztd_ctp.md`「leg 明细持久化与重启恢复」。
///
/// 与单值键的关系（向后兼容）：单值键继续表示主 leg，老版本读端逐键 `find` + 类型检查，
/// 不认识本键就取零值，不崩（ADR 0041 §1）。新写端在**有多条 leg 时**写本数组；单 leg
/// 父单依靠单值键即可完整恢复（数组与单值键并存时读端以数组为准）。
inline constexpr char kOrderExtLegs[] = "legs";
/// leg 数组元素键：柜台 `OrderRef`（leg 身份；12 位补零形态）。
inline constexpr char kOrderLegExtOrderRef[] = "order_ref";
/// leg 数组元素键：柜台 `OrderSysID`（方式 A 撤单定位；未回报的 leg 为空）。
inline constexpr char kOrderLegExtOrderSysId[] = "order_sys_id";
/// leg 数组元素键：该 leg 的**真实开平**（INT，`DzPositionEffect`；永不写 AUTO）。
inline constexpr char kOrderLegExtPositionEffect[] = "effect";
/// leg 数组元素键：该 leg 的**柜台状态**（INT，`DzOrderStatus`）。
///
/// 为什么必须持久化：① 撤单要跳过已终态 leg（否则白占柜台撤单流控，还会收到柜台拒绝）；
/// ② 重启后的冻结重建只种入**非终态** leg（终态 leg 不该继续占冻结）。
inline constexpr char kOrderLegExtStatus[] = "status";
/// leg 数组元素键：该 leg 的委托量（负值按 0 读）。
inline constexpr char kOrderLegExtVolume[] = "volume";
/// leg 数组元素键：该 leg 的成交量（负值按 0 读）。
inline constexpr char kOrderLegExtVolumeTraded[] = "volume_traded";
/// leg 数组元素键：该 leg 的已撤量。
inline constexpr char kOrderLegExtVolumeCanceled[] = "volume_canceled";
/// leg 数组元素键：该 leg 的柜台报单时间（**当日秒数** 0..86399，对应 `base.time`）。
inline constexpr char kOrderLegExtTime[] = "time";
/// leg 数组元素键：该 leg 的建单时刻（epoch seconds）。
inline constexpr char kOrderLegExtInsertTime[] = "insert_time";
/// leg 数组元素键：该 leg 的最后状态变化时刻（epoch seconds）。
///
/// 为什么必须持久化：重启后的重放去重按 leg 比 `{update_time, volume_traded,
/// volume_canceled, status}`（ADR 0067 决策 9）——缺它，每条重放回报都会被判成
/// 「新数据」再推一帧、再落一次库（重复推帧）。
inline constexpr char kOrderLegExtUpdateTime[] = "update_time";
/// 父单拆单后该 leg 的**真实开平**（#580）。`orders.position_effect` 列存的是**父单语义**
/// （AUTO 委托写 AUTO，策略/前端看到的就是它）；而这个 leg 实际发的开平只落在这里，供内部
/// 冻结推导与重启重建使用。
///
/// **只在两者不同时写**（即仅 AUTO 父单）：显式开平标志的父单与 leg 开平相同，多写一个键是
/// 纯冗余。未写 = 两者相同，读端用列值即可（老版本读端遇未知键取零值不崩，符合 ADR 0041 §1）。
inline constexpr char kOrderExtLegPositionEffect[] = "leg_position_effect";

// ============================================================================
// 父单拆单后一条 leg 的持久化明细（#583 / ADR 0067 决策 4）。
//
// 只存两件事：① 柜台身份（重启后撤单与重放识别靠它）；② 参与父单聚合/冻结重建的
// leg 事实（状态、量、时间）。方向 / 合约 / 账户这些父单级字段由父单行携带，不重复存。
//
// 定长 char 数组沿用 `OrderRecord` 的惯例（与 CTP 定长字段对齐、值拷贝进持久化队列）。
// 字段逐个序列化进 JSON、**不按内存布局落盘**，因此不需要 `reserved` 对齐填充。
// ============================================================================
struct OrderLegRecord {
    char order_ref[13];          ///< CTP OrderRef（12 位 + null；leg 身份）
    char external_order_id[21];  ///< CTP OrderSysID（20 位 + null；未回报时为空）
    int8_t position_effect = DZ_POSITION_EFFECT_AUTO;  ///< 该 leg 的真实开平（永不为 AUTO）
    int8_t status = DZ_ORDER_SUBMITTING;               ///< 该 leg 的柜台状态
    int32_t volume = 0;                                ///< 该 leg 的委托量
    int32_t volume_traded = 0;                         ///< 该 leg 的成交量
    int32_t volume_canceled = 0;                       ///< 该 leg 的已撤量
    int64_t time = 0;                                  ///< 柜台报单时间（当日秒数 0..86399）
    int64_t insert_time = 0;                           ///< 建单时刻（epoch seconds）
    int64_t update_time = 0;                           ///< 最后状态变化时刻（epoch seconds）
};

// ============================================================================
// SQL-ready 值拷贝记录: 复用 strategy_api 结构体 + 组合扩展 SQL 特有字段
// 设计: strategy_api 的 DzOrderReport/DzTradeReport 等是 SHM 帧格式, 缺少
// CTP 特有字段 (order_ref/external_order_id/error_msg 等). 用组合方式扩展,
// 避免字段重复定义, 便于 SHM 帧与 SQL 记录互转.
// 合约记录 (InstrumentRecord) 由 libs/marketstore 提供 (行情库规范记录; #646 前在 tdstore).
// ============================================================================

/// 委托记录 (对应 orders 表, 去重 key = account_id + order_id).
/// DzOrderReport 是 SHM 帧格式, 缺少 CTP 特有字段.
struct OrderRecord {
    DzOrderReport base;          ///< SHM 帧字段 (order_id/strategy_id/instrument_id/...)
    char trading_day[9];         ///< "YYYYMMDD" 文本 (交易库 date 列, base.date 是 DzDate)
    char order_ref[13];          ///< CTP OrderRef (12 位 + null；父单**主 leg**)
    char external_order_id[21];  ///< CTP OrderSysID (20 位 + null；父单**主 leg**)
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

    /// 父单拆单后的**全部 leg 明细**（#583 / ADR 0067 决策 4），由聚合行派生。
    ///
    /// 有 leg 槽的父单这里就有明细（单 leg 父单是 1 条，多 leg 是 N 条）：写端据此把
    /// `orders.ext.legs` 落盘，但**只在多条时写** —— 单 leg 父单的单值 `order_ref` /
    /// `external_order_id` 已完整表达该 leg，数组是冗余。读端（登录日装载）见到数组就按每
    /// leg 重建撤单定位与冻结记录；没有数组则回落到单值键（老版本写端的行，向后兼容）。
    ///
    /// 携带它的是**父单聚合行**（`ReportFilter::ParentEntry::row`）：聚合行是落库/推帧的
    /// 唯一形态，leg 明细因此跟着聚合行一起写入，不需要第二条持久化通路。
    std::vector<OrderLegRecord> legs;

    /// 该 leg 的真实开平（未持久化 leg 开平时回落到父单语义，即显式标志场景）。
    [[nodiscard]] DzPositionEffect leg_effect() const noexcept {
        return leg_position_effect == DZ_POSITION_EFFECT_AUTO
                   ? base.position_effect
                   : static_cast<DzPositionEffect>(leg_position_effect);
    }
};

/// 成交记录 (对应 trades 表, 去重 key = account_id + date + exchange_id + trade_id).
/// 字段与交易库列一一对应 (ADR 0041); 无对应列的派生字段一律不存这里.
struct TradeRecord {
    DzTradeReport base;   ///< SHM 帧字段
    char trading_day[9];  ///< "YYYYMMDD" 文本 (交易库 date 列)
    /// 是否外部单（非本系统发出，映射里查不到策略归属）。**归属归一的输入**（#787）：
    /// 为 1 且 `base.strategy_id` 为空时，帧与落库都写保留值 `/external`（不再是空串）。
    /// 无对应 DB 列——只决定 `strategy_id` 列的值（ADR 0041 决策 3 的保留标识表达方式）；
    /// 由 AccountSession 在回报到达时判定（本地单在 place_order / 登录日装载必登记策略名）。
    /// 读端（登录日装载的 `load_day_trades`）不重建该标志：它只服务写端归一，读端直接用列值。
    int8_t is_external = 0;
};

// ============================================================================
// 归属字段归一（#787）：外部单的空归属写成保留策略标识 `/external`。
//
// **唯一实现**：帧构造（`AccountSession::on_rtn_order` / `on_rtn_trade`）与落库
// （`bind_order` / `bind_trade`）都调用它。帧侧先把值写对，落库侧再调用一次因此**幂等**；
// 两条路径不可能对「空串何时算外部单」各写一套规则而漂移（ADR 0041 决策 3：外部单/手工单/
// 同步单都用保留标识表达，没有 is_external 列）。
// ============================================================================

/// @param strategy_id 记录当前的策略标识（可以为空串）
/// @param is_external 该记录是否外部单（非本系统发出 / 映射里没有策略归属）
/// @return 应写进帧 / 落库的策略标识：外部单且为空 → `DZ_STRATEGY_ID_EXTERNAL`；否则原样返回
[[nodiscard]] inline std::string normalize_external_strategy_id(std::string_view strategy_id,
                                                                bool is_external) {
    if (is_external && strategy_id.empty()) {
        return std::string(DZ_STRATEGY_ID_EXTERNAL);
    }
    return std::string(strategy_id);
}

// ============================================================================
// #739 结算单归档（对应 settlement_statements 表, PK = account_id + date）：
// 柜台返回的全部分片按 SequenceNo 稳定排序拼接后的一次性 GBK→UTF8 原文（会话侧完成），
// 同账户同日重登覆盖为最新一份（upsert, 不追加行）。
//
// 与事件流的区别：结算单不推帧、不参与共享 seq 计数器，`seq` 只记最后一片的柜台
// SequenceNo（接口文档 §1 决策 3），因此读端不能用它做数据同步水位。
// ============================================================================
struct SettlementStatementRecord {
    char date[9];            ///< "YYYYMMDD" (柜台返回的结算单交易日)
    std::string content;     ///< 拼接后的结算单原文 (UTF-8)
    int64_t seq = 0;         ///< 最后一片的柜台 SequenceNo
    std::string ext = "{}";  ///< 柜台扩展 JSON (settlement_id/broker_id/currency_id/fragments)
};

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_PERSIST_RECORDS_H_
