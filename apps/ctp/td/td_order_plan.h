#ifndef DZTRADER_CTP_TD_ORDER_PLAN_H_
#define DZTRADER_CTP_TD_ORDER_PLAN_H_

/**
 * @file td_order_plan.h
 * @brief 下单规划纯函数：把「一笔委托 + 持仓 + 规则」解析成「要发往柜台的 leg 列表」(#576)。
 *
 * 为什么下单路径需要这一层（而不是在 `place_order` 里直接拼报文）：
 * - `place_order` 走到 `ReqOrderInsert` 就解引用 `api_`，而 `api_` 只能由 `open()` 连真柜台
 *   创建。拆单序列（序、`CombOffsetFlag`、`VolumeTotalOriginal`）与拒单原因这些判据全部发生在
 *   发单点之前；没有纯函数层就只能靠读代码确认，属 `docs/unit-test-standard.md` §1.1 判定的
 *   失效测试形态。
 * - AUTO 开平解析（#580 单 leg tracer bullet / #581 完整拆单）要往这里落规则。先建本层是为了
 *   让后续票不必各自在 `place_order` 里重造一套拆单结构——那会违反「同一能力不允许两套实现
 *   并存」。**现存旧实现 `td_offset_converter.{h,cpp}` 同样在拆开平（零生产调用，ADR 0069
 *   Consequences 已判删除）**：#581 落 AUTO 时连同其测试一起删除，收敛方向不得变成「两份都留」。
 *
 *   **收敛登记（#580 审查要求，理由：ADR 0069 的判据是「实现提交后零命中」，本票首轮 AUTO
 *   实现提交后 `OffsetConverter` 仍在）**：本票只做单 leg，删除旧实现会同时删掉它 14 个 SHFE
 *   拆分场景测试，而那些场景的迁移判据（按新顺序断言、不许照搬「先平今」）属 #581 的验收范围。
 *   因此收敛动作整体落在 #581，本票登记「两份实现的现状与生效边界」：`OffsetConverter` 零生产
 *   调用（`td_account_session.h` 仍 include 但其类型无使用者），AUTO 解析的唯一生效路径是
 *   本文件的 `plan_order`。**#581 必须先删旧实现再扩多 leg**，不得在其上叠加。
 *
 * 与 `to_input_order_field`（td_ctp_mapping.h）的分工：本层决定「发几笔、每笔什么开平/方向/
 * 量/价」，映射层只负责把一笔 leg 变成 CTP 字段。两层都是纯函数；发单层（`place_order`）只做
 * 「按 leg 列表逐笔发送 + 登记柜台身份 + 失败收口」。因此发送钩子只需要证明一条：**规划结果
 * 真的被发出去了**（数量与字段），规划正确性全部在纯函数层断言（#576 验收口径）。
 *
 * **本票（#580）的能力边界 = tracer bullet**：显式开平标志直通为单 leg（ADR 0069 决策 12：
 * AUTO 规则完全不介入显式标志）；AUTO 只解析**最简单的那个情形**——按顺序表算出的 leg 恰好
 * 1 笔（持仓足够且只需一档平仓，或无可平量时直接落到开仓结尾）。需要多 leg（补开仓 / 今昨
 * 两档）与完整 fail-closed 白名单的由 #581 接入，本票对前者用
 * `PlanError::AutoMultiLegNotImplemented` **fail-closed** 拒单，绝不只发已算出的那一笔
 * （部分发单会让策略以为整笔已委托，未平的量静默消失）。
 *
 * **骨架期的额外防线**（不属于 #581 的 fail-closed 白名单，只是「本票还没实现的东西不要
 * 静默做错」）：非期货产品类型（组合/套利、期权、未识别）一律拒单。理由：组合合约不参与
 * 持仓统计（ADR 0049 决策 6），可用量恒为 0，AUTO 会得出「全部开仓」的错误结论——这正是
 * ADR 0069 决策 11 判定「猜错就是把平仓变成开仓」的那个危险方向。#581 接手时把它扩展成
 * 逐类可区分的白名单（TAS / 期权 / 组合 / 未识别各一条原因）。
 *
 * 决策来源 ADR 0069（2026-12-03 定稿）。
 */

#include <array>
#include <cstddef>
#include <cstdint>

#include <dztrader/core/core_struct.h>  // DzOrderReq
#include <dztrader/data_type.h>         // DzDirection/DzPositionEffect/DzVolume

namespace dztrader::ctp {

/// 本地持仓快照（td_position.h）。头文件只用指针，前向声明避免把持仓模型拖进规划层。
class PositionHolding;

// ============================================================================
// 规划结果
// ============================================================================

/// 一笔计划中的柜台报单（父单拆出的一个 leg）。
///
/// 只带拆单决策需要的字段。柜台身份（`OrderRef` / `RequestID`）、冻结与落库由发单层按 leg
/// 逐笔分配 —— ADR 0067 决策 3：每个 leg 独立持有全部柜台身份，不共用。
struct PlannedLeg {
    DzDirection direction = DZ_DIRECTION_UNKNOWN;  ///< 买卖方向（leg 继承请求方向）
    DzPositionEffect position_effect = DZ_POSITION_EFFECT_UNKNOWN;  ///< 该 leg 的真实开平
    DzVolume volume = 0;                                            ///< 该 leg 手数
    double price = 0.0;  ///< 该 leg 价格（市价单时柜台忽略此字段）
};

/// 规划失败原因（**原因面**：调用方据此生成 ORDER_REPORT.remark / 日志，不按列号猜文案）。
///
/// 本票（#580）产出五个：`UnsupportedRequest` / `InvalidRules` / `UnsupportedInstrument` /
/// `AutoMultiLegNotImplemented`，以及 `None`。`NoPosition` 是**唯一**为后续票定型预留的值
/// （AUTO 有平仓元素却找不到可平量——其可达性取决于 #581 的最终拆分语义，本票的
/// `[开仓]` 结尾 + 补开仓语义下通常到不了）。
///
/// `UnsupportedInstrument` 的覆盖范围按本票实现：**非期货**产品类型（组合/套利、期权、
/// 未识别）一律拒单。ADR 0069 决策 11 的完整白名单还含 TAS 与按类区分的原因面，那是 #581
/// 的扩展（现在把四类压成一条原因，因为本票不需要用户按类处置）。
enum class PlanError : std::uint8_t {
    None = 0,
    NoPosition = 1,
    InvalidRules = 2,
    UnsupportedInstrument = 3,
    /// 请求本身的枚举不可规划（开平 / 方向不是合法枚举）—— **绝不兜底成任何默认值**。
    UnsupportedRequest = 4,
    /// #580 tracer bullet：该 AUTO 委托需要拆出**多**个 leg（补开仓或今昨两档），本版本
    /// 只实现了单 leg。由 #581 删除本值。**绝不能替代成「只发第一笔」**——部分发单会让
    /// 策略以为整笔已委托，未平的量静默消失（净敞口与策略意图不符）。
    AutoMultiLegNotImplemented = 5,
};

/// 机读原因码（日志 k=v 用；英文小写下划线、无句号）。
[[nodiscard]] const char* plan_error_code(PlanError error) noexcept;

/// 用户可读原因（`ORDER_REPORT.remark` 用；中文，与既有本地拒单文案同形）。
/// `PlanError::None` 返回空串（该值不会写进 remark）。
[[nodiscard]] const char* plan_error_remark(PlanError error) noexcept;

/// 规划结果：leg 列表 + 失败原因。
///
/// 契约：`plan_error == None` ⇔ `leg_count >= 1`。两者不一致说明规划层与发单层漂移，发单层
/// 必须拒单（不能静默空转），见 `place_order` 的守卫。
struct OrderPlan {
    /// 一笔委托最多拆 3 个 leg（ADR 0069 决策 2：平今 + 平昨 + 开仓），定长避免热路径分配。
    static constexpr std::size_t kMaxLegs = 3;

    std::array<PlannedLeg, kMaxLegs> legs{};
    std::size_t leg_count = 0;
    PlanError plan_error = PlanError::None;
};

// ============================================================================
// 规则
// ============================================================================

/// AUTO 开平顺序表（ADR 0069 决策 1–4）。定长：最大表 = 平今 + 平昨 + 开仓，热路径不分配。
/// 元素只允许 `DZ_POSITION_EFFECT_OPEN` / `DZ_POSITION_EFFECT_CLOSE_TODAY` /
/// `DZ_POSITION_EFFECT_CLOSE_YESTDAY`。
struct AutoSequence {
    static constexpr std::size_t kMaxElements = 3;

    std::array<DzPositionEffect, kMaxElements> elements{};
    std::uint8_t size = 0;  ///< 有效元素个数；0 = 未配置
};

/// 校验 AUTO 顺序表（ADR 0069 决策 3）：非空、以开仓结尾、`开仓` 之前只允许平今 / 平昨且
/// 不允许重复、`开仓` 不得出现在非末尾（`[开仓, 平今]` 非法）。
///
/// **`[开仓]`（空前缀）按本节规则合法**：决策 3 逐字列出「`开仓` 之前只能是 `{}` / `{平今}` /
/// `{平昨}` / `{平今,平昨}` / `{平昨,平今}` 五种」。决策 2 的「四种合法配置，穷举完毕」只枚举
/// 了含平仓元素的四张表，与决策 3 的措辞不一致 —— 本实现按**可执行的校验规则**（决策 3）落地；
/// 该歧义留给 #575（ADR 定稿）与 #581（配置校验接入）定调，不在本票静默增删合法配置。
///
/// 这是**配置写入期**校验的纯函数实现：票 5/#581 落配置 op 时必须复用本函数，不得另写一套
/// 判定（同一规则两处定义 → 配置放行而运行时拒单的裂开形态）。规划层也用它做防御性
/// fail-closed：非法表在运行时只会拆出错单。
[[nodiscard]] bool is_valid_auto_sequence(const AutoSequence& sequence) noexcept;

/// 下单规划规则（`ResolvedRules` 的下单子集；三层配置拍平后按合约提供一份，#579）。
///
/// **收敛方向（登记，勿另立第二份）**：#579 的 `ResolvedRules` 必须**内嵌**本结构，而不是把
/// AUTO 顺序表等字段再定义一遍——否则同一规则会有两份定义，违反「同一能力不允许两套实现并
/// 存超过一个提交周期」。
struct OrderPlanRules {
    /// AUTO 开平顺序表。空 = 未配置 → AUTO 委托按 `PlanError::InvalidRules` 拒单（fail-closed）。
    /// **出厂默认 `[平昨, 平今, 开仓]` 由配置层负责**（#579），本结构不内置默认值：规划层看到
    /// 空表只能拒，不能替配置层猜一个默认顺序（那会把配置缺陷静默变成交易行为）。
    AutoSequence auto_sequence{};
};

/// 规划所需的**合约静态能力**（来自 `InstrumentBrief`，按合约装载期预计算，#578）。
///
/// 单独成结构而不是直接传 `InstrumentBrief`：规划层是纯函数，不该把整个合约表节点（含两个
/// `std::string` 与规则块指针）拖进签名，测试也就不必构造一个只有 2 个字段用得到的 112B 结构。
struct OrderPlanContext {
    /// 该合约的平仓是否区分今昨（ADR 0069 决策 6/7）。**false 时顺序表塌缩成 `[Close, 开仓]`**
    /// ——非 SHFE/INE 合约收不到 `CloseToday`/`CloseYesterday`，发过去会被 CTP 静默转成普通
    /// 平仓（报文返回 0、回报成功、语义已变），白占报单流控并丢失意图。
    ///
    /// 默认 **false**：调用方忘了填时按「不支持今昨拆分」处理（fail-closed，不猜成支持的）。
    bool split_today_yd = false;

    /// 产品类型（`DzProductClass`）。AUTO 只对期货合约生效；组合/套利、期权、未识别一律拒单
    /// （ADR 0069 决策 11 的 fail-closed 白名单）。默认 `DZ_PRODUCT_UNKNOWN` 与之同向：
    /// 调用方没填 = 不猜成期货，宁可拒单也不把平仓猜成开仓。
    std::int8_t product_class = DZ_PRODUCT_UNKNOWN;
};

// ============================================================================
// 规划
// ============================================================================

/// 把一笔委托规划成柜台 leg 列表（纯函数：无副作用，不写帧、不落库、不改持仓）。
///
/// @param req     调用方委托。`order_id` / `strategy_id` / `account_id` / `price_type` 等路由
///   字段原样保留给发单层，本层只消费方向 / 开平 / 手数 / 价格。
/// @param holding 该合约的本地持仓快照。**nullptr = 尚无该合约持仓记录**（按 0 处理）。
///   显式开平标志直通时**不参与决策**（ADR 0069 决策 12）；AUTO 解析用它读可用今昨量。
/// @param rules   该合约的下单规则（见 `OrderPlanRules`）。
/// @param ctx     该合约的静态能力（见 `OrderPlanContext`）。**显式开平标志不读它**——
///   显式标志是柜台权威语义，本地不改写（ADR 0069 决策 12）。
/// @return 失败时 `plan_error != None` 且 `leg_count == 0`；成功时 `plan_error == None` 且
///   `leg_count >= 1`。
[[nodiscard]] OrderPlan plan_order(const DzOrderReq& req,
                                   const PositionHolding* holding,
                                   const OrderPlanRules& rules,
                                   const OrderPlanContext& ctx = {}) noexcept;

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_ORDER_PLAN_H_
