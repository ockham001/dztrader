#ifndef DZTRADER_CTP_TD_RISK_GATE_H_
#define DZTRADER_CTP_TD_RISK_GATE_H_

/**
 * @file td_risk_gate.h
 * @brief 下单指令检查（合规 `T/ZQX 0004—2025` §5.4.1）与三层配置阈值（#584）。
 *
 * **拦截 / 监测 / 预警三者正交**（ADR 0070 决策 2）：本文件只做**拦截**——在委托发往柜台
 * 之前本地拒掉。监测（报撤单/重复报单计数）与预警（阈值弹窗）不在这里：监测**永远在跑**
 * （不随本开关关闭而停），预警**随本开关**（关掉风控时不出预警）。
 *
 * **开关只有一个**（ADR 0068 决策 9）：`RiskContext::enabled` 是账户级
 * `risk_control_enabled` 经三层拍平后的**有效值**（`ResolvedRules::risk_enabled`），两者是
 * 「输入」与「有效值」的关系，不存在第二个独立开关。关闭时 `check_order_risk` 在第一条
 * `[[likely]]` 分支返回——所有拦截规则一条分支跳过。
 *
 * **检查项 = 合规文档点名的三条**（§5.4.1）：
 * 1. 合约代码存在性——在 `OrderManager::place_order` 里（合约表未命中即拒），**不受本开关
 *    控制**：它是「不能发错单」的正确性防线，不是风控（ADR 0070 决策 9）。
 * 2. 价格是 `price_tick` 整数倍（规则名 `price_tick`；浮点容差判在价格空间，#577）。
 * 3. 单笔手数不超过上限（规则名 `max_order_volume`）：配置层 `max_order_volume` 与合约层
 *    `MaxLimitOrderVolume` / `MaxMarketOrderVolume` 表达同一件事（这笔委托的手数不能超过 X），
 *    **取更严者**合成一条规则——两条并行判定必然漂移，且「哪个来源更严」没有业务意义。
 *
 * **另加两条三层配置阈值**：`max_order_volume`（与上面合成同一条）与 `max_order_value`
 * （单笔金额上限，规则名 `max_order_value`）。它们是 ADR 0068 决策 9「所有阈值默认 0 = 不检查」
 * 所指的配置阈值，#579 建好了配置管道并把消费方登记为 #584：不接线就是「配置项显示已设置、
 * 实际从不生效」——本票要消灭的正是这类死配置。**所有阈值默认 0 = 不检查**（判据见
 * `td_trading_rules.h` 的 `ResolvedRules` 默认值静态断言）。这条是上线安全关键：把未配置
 * 映射成非零 = 上线即对所有账户拒单。
 *
 * **只拦最大手数，不拦最小手数**：四个下单量字段存进合约表供策略查询，但最小手数是交易所
 * 会自己校验的合法委托约束，不是合规文档要求的指令检查项；本地拦它只会制造一类新的误拒。
 *
 * 消费方：`OrderManager::place_order`——它从**已查表的两处**（`InstrumentBrief` +
 * `ResolvedRules`）填 {@link RiskContext}，本层不再查表。
 */

#include <cstdint>
#include <optional>
#include <string>

#include <dztrader/core/core_struct.h>  // dztrader::OrderReq
#include <dztrader/types.h>             // dztrader::PriceType/dztrader::Volume

namespace dztrader::ctp {

/// 风控检查的输入快照：下单热路径一次查表拿到的字段，由调用方填。
///
/// 全部字段都是**值语义**（不持有指针），所以检查期间规则块被换掉也不影响本次判定；
/// 是否启用、阈值多少都已在调用方按当前规则快照解析完毕。
struct RiskContext {
    /// 风控开关的**有效值**（`ResolvedRules::risk_enabled`，ADR 0068 决策 9）。
    /// `false` = 所有拦截规则一条分支跳过。
    bool enabled = false;

    /// 最小变动价位（`InstrumentBrief::price_tick`）；`<= 0` = 柜台未提供，不检查。
    double price_tick = 0.0;
    /// 合约乘数（`InstrumentBrief::volume_multiple`）；`<= 0` = 未知，`max_order_value` 不检查。
    double volume_multiple = 0.0;

    /// 单笔手数上限（`ResolvedRules::max_order_volume`，三层配置）；`0` = 不检查。
    std::int32_t max_order_volume = 0;
    /// 单笔金额上限（`ResolvedRules::max_order_value`，三层配置）；`0` = 不检查。
    double max_order_value = 0.0;

    /// 限价单最大手数（`InstrumentBrief::max_limit_order_volume`，柜台硬上限）；
    /// `<= 0` = 柜台未提供，不检查。FAK/FOK 也是限价单，用本字段。
    std::int32_t max_limit_order_volume = 0;
    /// 市价单最大手数（`InstrumentBrief::max_market_order_volume`）；`<= 0` = 不检查。
    std::int32_t max_market_order_volume = 0;
};

/// 风控拒绝信息（与 SHM 帧的 `platform::RiskReject` 区分：此处用 `std::string` 便于日志）。
/// `reason` 是**用户可读原因**（进 `ORDER_REPORT.remark` 与
/// `dztrader::FRAME_TD_RISK_REJECT.reason`）。
struct RiskRejectInfo {
    std::string rule_name;  ///< 机读规则名（`price_tick` / `max_order_volume` / `max_order_value`）
    std::string reason;     ///< 用户可读原因（中文，与既有本地拒单文案同形）
};

/// 下单指令检查。通过返回 `nullopt`，拒绝返回 {@link RiskRejectInfo}。
///
/// 检查顺序 = 合规文档的条款顺序（tick → 手数 → 金额）；多规则同时违规时只报第一条，
/// 因为拒单只发生一次、调用方只会展示一条原因。判据是「**超过**」而非「达到」：
/// 恰好等于上限合法（交易所上限的语义是 ≤）。
///
/// **检查对象是调用方提交的这笔委托**（`dztrader::OrderReq.volume`），在 AUTO 拆 leg **之前**判定：
/// 因此 AUTO 父单按父单手数检查（比逐 leg 更严；leg 量恒 ≤ 父单量，不存在「逐 leg 合法但
/// 父单超限」被放过的情形）。这与「风控失败是策略、正确性失败是 bug」的分工一致——宁可
/// 对拆单前的意图限流，也不让拆单后的报文绕过配置阈值。
///
/// @note `noexcept`：热路径不抛异常。拒单文案含 `std::to_string`，仅在内存耗尽时终止进程
///   （与既有本地拒单路径同形态）。
[[nodiscard]] std::optional<RiskRejectInfo> check_order_risk(const dztrader::OrderReq& req,
                                                             const RiskContext& ctx) noexcept;

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_RISK_GATE_H_
