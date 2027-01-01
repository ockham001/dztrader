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
 * - AUTO 开平解析（#580 骨架 / #581 完整多 leg 拆单）要往这里落规则。建本层是为了让后续票不必
 *   各自在 `place_order` 里重造一套拆单结构——那会违反「同一能力不允许两套实现并存」。
 *
 * 与 `to_input_order_field`（td_ctp_mapping.h）的分工：本层决定「发几笔、每笔什么开平/方向/
 * 量/价」，映射层只负责把一笔 leg 变成 CTP 字段。两层都是纯函数；发单层（`place_order`）只做
 * 「按 leg 列表逐笔发送 + 登记柜台身份 + 失败收口」。因此测试只需要证明一条：**规划结果
 * 真的被发出去了**（数量与字段），规划正确性全部在纯函数层断言（#576 验收口径）。
 *
 * **#581 起的能力范围 = 完整 AUTO 拆单**：显式开平标志直通为单 leg（ADR 0069 决策 12：AUTO
 * 规则完全不介入显式标志）；AUTO 按顺序表解析出**最多 3 个 leg**（平今 + 平昨 + 开仓），未平完
 * 的量由表尾开仓接住（决策 9，不存在「部分平仓后拒单」分支）。市价单走同一套解析（决策 10）。
 *
 * 决策来源 ADR 0069（2026-12-03 定稿）、ADR 0067（父单聚合）。
 */

#include <array>
#include <cstddef>
#include <cstdint>

#include <dztrader/core/core_struct.h>  // dztrader::OrderReq
#include <dztrader/types.h>  // dztrader::Direction/dztrader::PositionEffect/dztrader::Volume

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
    dztrader::Direction direction = dztrader::Direction::Unknown;  ///< 买卖方向（leg 继承请求方向）
    dztrader::PositionEffect position_effect =
        dztrader::PositionEffect::Unknown;  ///< 该 leg 的真实开平
    dztrader::Volume volume = 0;            ///< 该 leg 手数
    double price = 0.0;                     ///< 该 leg 价格（市价单时柜台忽略此字段）
};

/// 规划失败原因（**原因面**：调用方据此生成 ORDER_REPORT.remark / 日志，不按列号猜文案）。
///
/// AUTO 的 fail-closed 白名单按**类别**区分原因（ADR 0069 决策 11）：组合/套利、期权、TAS、
/// 未识别产品类型各一条。压成一条会让用户无法判断「该去改配置还是该换合约」，而这四类的处置
/// 完全不同（组合合约要走套利指令、期权要走期权账户、TAS 要单独字段组合、未识别要先补合约表）。
enum class PlanError : std::uint8_t {
    None = 0,
    /// 保留值：当前拆分语义下不可达（表尾开仓恒接住剩余量）。保留构件位置供后续票使用。
    NoPosition = 1,
    InvalidRules = 2,
    /// **保留值（当前不可达）**：曾经是「非期货一律拒单」的单一原因，现已被下面四个
    /// `AutoRejected*` 具名原因取代（ADR 0069 决策 11 要求按类别可区分）。
    ///
    /// 保留而不删除的理由：它是公开的原因面枚举，删值会改变后续取值的编号（`PlanError` 的
    /// 数字会进日志的 `reason=` 与测试断言）。**不要**再拿它表达任何可达情形——
    /// 新增产品类型时在 `check_auto_product_class` 里给它一条自己的原因。
    UnsupportedInstrument = 3,
    /// 请求本身不可规划（开平 / 方向不是合法枚举，或手数 <= 0）—— 入口统一拒单，显式开平
    /// 与 AUTO 全部路径都覆盖，且 **绝不兜底成任何默认值**。
    UnsupportedRequest = 4,
    /// 组合/套利合约（`dztrader::ProductClass::Spread`）：不参与持仓统计（ADR 0049 决策
    /// 6），可用量恒为 0， AUTO
    /// 会得出「全部开仓」的错误结论；且套利指令的开平标志是两位格式，与单腿语义不同。
    AutoRejectedSpread = 5,
    /// 期权合约（`dztrader::ProductClass::Option`）：合约乘数与保证金模型不同于期货，`split_today_yd`
    /// 的 判定未在该维度验证。
    AutoRejectedOption = 6,
    /// TAS 合约（CTP `ProductClass == '7'`）：报单字段组合与普通合约不同，未经验证前不自动拆。
    AutoRejectedTas = 7,
    /// 未识别产品类型（`dztrader::ProductClass::Unknown`，含 CTP EFP/MI 等本平台未映射的类型）——
    /// **不猜**：猜错的方向是把平仓变成开仓，凭空放大敞口。
    AutoRejectedUnknownProduct = 8,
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
/// 元素只允许 `dztrader::PositionEffect::Open` / `dztrader::PositionEffect::CloseToday` /
/// `dztrader::PositionEffect::CloseYesterday`。
struct AutoSequence {
    static constexpr std::size_t kMaxElements = 3;

    std::array<dztrader::PositionEffect, kMaxElements> elements{};
    std::uint8_t size = 0;  ///< 有效元素个数；0 = 未配置
};

/// 校验 AUTO 顺序表（ADR 0069 决策 3）：非空、以开仓结尾、`开仓` 之前只允许平今 / 平昨且
/// 不允许重复、`开仓` 不得出现在非末尾（`[开仓, 平今]` 非法）。
///
/// **`[开仓]`（空前缀）按本节规则合法**：决策 3 逐字列出「`开仓` 之前只能是 `{}` / `{平今}` /
/// `{平昨}` / `{平今,平昨}` / `{平昨,平今}` 五种」。决策 2 的「四种合法配置，穷举完毕」只枚举
/// 了含平仓元素的四张表，与决策 3 的措辞不一致 —— #581 已让配置写入期复用本函数，按**可执行
/// 的校验规则**（决策 3）落地：`[开仓]` 合法（它表达「从不平仓、直接开仓」，是一个有意义的
/// 配置，拒绝它会让全局层无法给「只想开仓」的品种写一条表）。票面 AC 的「五条非法配置」正是
/// 决策 3 的四条规则展开：空表 / 不以开仓结尾 ×2 / 重复 / 开仓不在末尾。
///
/// 这是**配置写入期**校验的纯函数实现：配置 op（`td_trading_rules.cpp`）复用本函数，不另写
/// 一套判定（同一规则两处定义 → 配置放行而运行时拒单的裂开形态）。规划层也用它做防御性
/// fail-closed：非法表在运行时只会拆出错单。
/// **实现内联在本头**（而非 `.cpp`）：配置写入期的 `validate_trading_rules_layer`
/// （`td_trading_rules.cpp`）要用它，而那个文件被每个 td 测试目标编译。若本函数在
/// `td_order_plan.cpp` 里，所有只验配置的测试目标都得连带链入规划层与 `td_position.cpp`
/// （规划层读 `PositionHolding` 的四个可用量函数）——为一个 20 行的纯判定引入两个 TU 的
/// 链接依赖。放在头里既保住「单一真相源」，又让配置侧零额外链接。
[[nodiscard]] inline bool is_valid_auto_sequence(const AutoSequence& sequence) noexcept {
    // 非空、不超长
    if (sequence.size == 0 || sequence.size > AutoSequence::kMaxElements) {
        return false;
    }
    // 必须以开仓结尾（ADR 0069 决策 3 的用户口径：「必须非空且以 Open 结尾」）
    if (sequence.elements[sequence.size - 1] != dztrader::PositionEffect::Open) {
        return false;
    }
    // 开仓之前只允许平今 / 平昨，且不允许重复；`开仓` 出现在非末尾在这里必然被判非法
    // （非末尾元素不是平仓元素）。
    for (std::size_t i = 0; i + 1 < sequence.size; ++i) {
        const dztrader::PositionEffect effect = sequence.elements[i];
        if (effect != dztrader::PositionEffect::CloseToday &&
            effect != dztrader::PositionEffect::CloseYesterday) {
            return false;
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (sequence.elements[j] == effect) {
                return false;
            }
        }
    }
    return true;
}

/// 下单规划规则（`ResolvedRules` 的下单子集；三层配置拍平后按合约提供一份，#579）。
///
/// **收敛方向（登记，勿另立第二份）**：#579 的 `ResolvedRules` **内嵌**本结构，而不是把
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
/// `std::string` 与规则块指针）拖进签名，测试也就不必构造一个只有 2 个字段用得到的结构。
struct OrderPlanContext {
    /// 该合约的平仓是否区分今昨（ADR 0069 决策 6/7）。**false 时顺序表塌缩成 `[Close, 开仓]`**
    /// ——非 SHFE/INE 合约收不到 `CloseToday`/`CloseYesterday`，发过去会被 CTP 静默转成普通
    /// 平仓（报文返回 0、回报成功、语义已变），白占报单流控并丢失意图。
    ///
    /// 默认 **false**：调用方忘了填时按「不支持今昨拆分」处理（fail-closed，不猜成支持的）。
    bool split_today_yd = false;

    /// 产品类型（`dztrader::ProductClass`）。AUTO
    /// 只对**期货**生效；组合/套利、期权、TAS、未识别一律 拒单（ADR 0069 决策 11 的 fail-closed
    /// 白名单），且各自一条原因（见 `PlanError`）。 默认 `dztrader::ProductClass::Unknown`
    /// 与之同向：调用方没填 = 不猜成期货，宁可拒单也不把平仓猜成 开仓。
    std::int8_t product_class = static_cast<std::int8_t>(dztrader::ProductClass::Unknown);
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
///
/// 入口先校验方向与手数（`volume <= 0` → `UnsupportedRequest`），覆盖显式开平与 AUTO
/// 全部路径；两者不合法时 `leg_count == 0`、不写入任何 leg。
///
/// @return 失败时 `plan_error != None` 且 `leg_count == 0`；成功时 `plan_error == None` 且
///   `leg_count >= 1`（AUTO 最多 3 个）。
[[nodiscard]] OrderPlan plan_order(const dztrader::OrderReq& req,
                                   const PositionHolding* holding,
                                   const OrderPlanRules& rules,
                                   const OrderPlanContext& ctx = {}) noexcept;

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_ORDER_PLAN_H_
