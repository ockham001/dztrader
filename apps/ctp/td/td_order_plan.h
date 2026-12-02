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
 * 与 `to_input_order_field`（td_ctp_mapping.h）的分工：本层决定「发几笔、每笔什么开平/方向/
 * 量/价」，映射层只负责把一笔 leg 变成 CTP 字段。两层都是纯函数；发单层（`place_order`）只做
 * 「按 leg 列表逐笔发送 + 登记柜台身份 + 失败收口」。因此发送钩子只需要证明一条：**规划结果
 * 真的被发出去了**（数量与字段），规划正确性全部在纯函数层断言（#576 验收口径）。
 *
 * 本票只建骨架：显式开平标志（`Open` / `Close` / `CloseToday` / `CloseYesterday`）直通为单
 * leg（ADR 0069 决策 12：AUTO 规则完全不介入显式标志）；AUTO 解析尚未接入，先由
 * `PlanError::AutoNotImplemented` **fail-closed** 拒单，绝不静默空转。
 *
 * **可达性（骨架期）**：`place_order` 入口仍先硬拒 `AUTO`（#580 才换掉那个分支），因此
 * `plan_order` 的 AUTO 分支当前只由纯函数用例驱动；`place_order` 侧的规划失败/空规划路径是
 * 防御性收口（正常路径到不了），不是第二套 AUTO 判定逻辑。
 *
 * 决策来源 ADR 0069 当前是 `Proposed`（#575 定稿），本实现按它落地。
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
/// 本票在纯函数层产出 `UnsupportedRequest` / `InvalidRules` / `AutoNotImplemented` 三个
/// （骨架期 `place_order` 入口已先拒 AUTO，后两个只在纯函数用例里可达）。其余值是为返回类型
/// 定型预留的原因面，由 #581 的 AUTO 解析产出（现在定型是为了让票 6/7 不必改 `plan_order`
/// 的签名与返回类型，避免调用方各自重造一套错误面）：
/// - `NoPosition`：AUTO 有平仓元素但找不到可平量（可达性取决于 #581 的最终拆分语义）
/// - `UnsupportedInstrument`：组合/套利合约、期权、TAS、未识别产品类型 →
///   AUTO 本地拒单（fail-closed 白名单，ADR 0069 决策 11）
enum class PlanError : std::uint8_t {
    None = 0,
    NoPosition = 1,
    InvalidRules = 2,
    UnsupportedInstrument = 3,
    /// 请求本身的枚举不可规划（开平 / 方向不是合法枚举）—— **绝不兜底成任何默认值**。
    UnsupportedRequest = 4,
    /// #576 骨架：AUTO 解析尚未接入（#580 接入单 leg 后删除本值）。
    AutoNotImplemented = 5,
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

// ============================================================================
// 规划
// ============================================================================

/// 把一笔委托规划成柜台 leg 列表（纯函数：无副作用，不写帧、不落库、不改持仓）。
///
/// @param req     调用方委托。`order_id` / `strategy_id` / `account_id` / `price_type` 等路由
///   字段原样保留给发单层，本层只消费方向 / 开平 / 手数 / 价格。
/// @param holding 该合约的本地持仓快照。**nullptr = 尚无该合约持仓记录**（按 0 处理）。
///   显式开平标志直通时**不参与决策**（ADR 0069 决策 12）；AUTO 解析从 #581 起用它读可用今昨量。
/// @param rules   该合约的下单规则（见 `OrderPlanRules`）。
/// @return 失败时 `plan_error != None` 且 `leg_count == 0`；成功时 `plan_error == None` 且
///   `leg_count >= 1`。
[[nodiscard]] OrderPlan plan_order(const DzOrderReq& req,
                                   const PositionHolding* holding,
                                   const OrderPlanRules& rules) noexcept;

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_ORDER_PLAN_H_
