#ifndef DZTRADER_CTP_TD_COMPLIANCE_STATS_H_
#define DZTRADER_CTP_TD_COMPLIANCE_STATS_H_

/**
 * @file td_compliance_stats.h
 * @brief 合规计数与阈值预警（`T/ZQX 0004—2025` §5.2.2 / §5.2.3 / §5.3.1，ADR 0070 决策 2/3/8）。
 *
 * **本类是纯逻辑**：无 I/O、无日志、无线程状态，可在无柜台环境下完整单测。发送方
 * （`OrderManager`）只负责在「报文真的发出去之后」调用 `on_order_sent` / `on_cancel_sent`，
 * 并把返回的告警转成 `NOTIFY_UI` 弹窗（ADR 0070 决策 8：预警走通知通道，不复用风控拒绝帧）。
 *
 * ## 三个口径（ADR 0070 决策 3）
 *
 * - **计数单位 = 柜台报文数（一个 leg 算一笔）**：一笔 AUTO 拆 3 leg 就是报单 3 笔。这与
 *   dzweb 既有 `/api/td/stats` 的 `total_orders`（按父单 `order_id` 水位计）不同，两个口径
 *   并存且不复用（ADR 0070 决策 3 / ADR 0050）。
 * - **监测永远在跑**：`order_count` / `cancel_count` 不受 `risk_enabled` 影响——风控关掉时
 *   仍在自增（ADR 0070 决策 2：监测是必测项，若跟开关走，用户日常关着风控就统计不到）。
 * - **重复报单三项在开关后面**：判定键 = 合约 + 买卖方向 + 委托数量 + 委托价格四元组全等；
 *   窗口 = 日累计、日切清零；只有 `risk_enabled` 时才构造比较键（ADR 0070 Consequences：
 *   唯一有构造热路径成本的一项，放在开关后面）。
 *
 * ## 阈值与穿越判据（ADR 0070 决策 8）
 *
 * 三个阈值：报单笔数（`order_count`）、报撤单笔数（`order_count + cancel_count`）、重复报单
 * 笔数（三类重复合计）。**所有阈值默认 0 = 不检查**（ADR 0070 决策 10）。
 *
 * 触发判据用「上一笔 < 阈值 ≤ 这一笔」的**穿越**，不用 `==`：`==` 在阈值配 0 或计数回退时
 * 会永久不触发。同一次越限只报一次（`crossed_` 标志），继续增长不再报；日切清零后重新计数。
 * 阈值从更高值下调到当前值以下时，按「已达阈值」立即报一次——这与「打开开关瞬间可能立刻
 * 弹一次已达阈值」同源：如实反映当前值，不假装没超。
 *
 * ## 重复报单判定键的价格口径
 *
 * 价格是 `double`，直接用 `==` 或字符串拼接会让 ULP 级误差把同一价位判成两个键（策略侧
 * 累加/求均价的典型产物）。因此价格先按 `price_tick` 归一成**整数 tick 数**——归一函数与
 * #577 的 tick 校验共用 `price_to_tick_units`（`td_price_tolerance.h`）；`price_tick <= 0`
 * （柜台未提供）时退回 1e-6 定点归一。归一后是整数，四元组比较才可靠。
 */

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <nlohmann/json.hpp>

#include <dztrader/types.h>  // dztrader::Direction / dztrader::OrderId / dztrader::Volume

namespace dztrader::ctp {

/// 三个可设置阈值（`AccountConfig::compliance_thresholds`，契约 td-config §2.2）。
///
/// 字段与事件名一致（`order_count` / `order_cancel_count` / `duplicate_count`），便于配置
/// JSON、日志与 UI 三处使用同一组名字。**全部默认 0 = 不检查**（ADR 0070 决策 10），
/// 判据由 `static_assert` 钉住。
struct ComplianceThresholds {
    /// 报单笔数阈值（按 leg 计的日累计）。
    std::int32_t order_count = 0;
    /// 报撤单笔数阈值（报单 + 撤单的日累计，文档二的「报撤单笔数」合并指标）。
    std::int32_t order_cancel_count = 0;
    /// 重复报单笔数阈值（重复开仓 + 重复平仓 + 重复撤单的日累计）。
    std::int32_t duplicate_count = 0;

    /// JSON 形态与配置字段同名（契约 td-config §2.2）；WITH_DEFAULT 让旧配置文件缺该键时
    /// 解出全 0（= 不检查）。宏必须写在类体内（它声明私有 friend）。
    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(ComplianceThresholds,
                                                order_count,
                                                order_cancel_count,
                                                duplicate_count)

    [[nodiscard]] bool operator==(const ComplianceThresholds&) const = default;
};

/// 全部阈值默认 0 = 不检查：把「未配置」映射成非零阈值等于上线即对全部账户告警。
static_assert(ComplianceThresholds{}.order_count == 0);
static_assert(ComplianceThresholds{}.order_cancel_count == 0);
static_assert(ComplianceThresholds{}.duplicate_count == 0);

/// 五个计数器（§5.2.2 报撤单两项必测、§5.2.3 重复报单三项选测）。
struct ComplianceCounters {
    /// 报单笔数（按报文/leg 计，不受风控开关影响）。
    std::int32_t order_count = 0;
    /// 撤单笔数（按报文/leg 计，不受风控开关影响）。
    std::int32_t cancel_count = 0;
    /// 重复开仓单笔数（开关后；判定键四元组全等）。
    std::int32_t duplicate_open_count = 0;
    /// 重复平仓单笔数（开关后）。
    std::int32_t duplicate_close_count = 0;
    /// 重复撤单笔数（开关后）。
    std::int32_t duplicate_cancel_count = 0;

    /// 文档二的合并指标「报撤单笔数」= 报单 + 撤单（阈值 `order_cancel_count` 的当前值）。
    [[nodiscard]] std::int32_t order_cancel_count() const noexcept {
        return order_count + cancel_count;
    }
    /// 重复报单合计（阈值 `duplicate_count` 的当前值）。
    [[nodiscard]] std::int32_t duplicate_count() const noexcept {
        return duplicate_open_count + duplicate_close_count + duplicate_cancel_count;
    }

    [[nodiscard]] bool operator==(const ComplianceCounters&) const = default;
};

/// 三个阈值指标（`ComplianceAlert::metric`；也是通知文案与日志的分类键）。
enum class ComplianceMetric : std::uint8_t {
    OrderCount = 0,        ///< 报单笔数
    OrderCancelCount = 1,  ///< 报撤单笔数（合并指标）
    DuplicateCount = 2,    ///< 重复报单笔数
};

/// 机读指标名（日志 `metric=` 与配置键同字面量；不要另起一套）。
[[nodiscard]] const char* compliance_metric_name(ComplianceMetric metric) noexcept;

/// 一次阈值越限（调用方据此发 `NOTIFY_UI` 弹窗；本类不碰通知通道）。
struct ComplianceAlert {
    ComplianceMetric metric = ComplianceMetric::OrderCount;
    std::int32_t current = 0;    ///< 越限时的计数值
    std::int32_t threshold = 0;  ///< 触发它的阈值
};

/// 重复报单判定键里除金额外的前三项：合约 + 买卖方向 + 委托数量。
/// 价格单独归一为整数 tick 数，四元组合在一起比较（`ComplianceOrderKey`）。
struct ComplianceOrderKey {
    std::string instrument_id;
    dztrader::Direction direction = dztrader::Direction::Unknown;
    dztrader::Volume volume = 0;
    /// `price / price_tick` 四舍五入后的整数 tick 数（`price_tick <= 0` 时为 1e-6 定点）。
    std::int64_t price_ticks = 0;

    [[nodiscard]] bool operator==(const ComplianceOrderKey&) const = default;
};

/// 价格按 tick 归一为整数（`double` 相等比较会让 ULP 误差把同一价位判成两个键）。
/// 归一函数与 #577 的 tick 校验共用 `price_to_tick_units`（`td_price_tolerance.h`）；
/// 非有限值 / 越界值归一为 0 —— 重复检测宁可合并也不崩，且这种价格本身会被风控 tick
/// 校验（开启时）拦掉。
[[nodiscard]] std::int64_t normalize_price_ticks(double price, double price_tick) noexcept;

/// 构造一条判定键（价格按 {@link normalize_price_ticks} 归一）。
[[nodiscard]] ComplianceOrderKey make_compliance_key(std::string_view instrument_id,
                                                     dztrader::Direction direction,
                                                     dztrader::Volume volume,
                                                     double price,
                                                     double price_tick);

/// 一条**已发出**报单的输入（`OrderManager::place_order` 在每个 leg 发送成功后调用）。
///
/// 字段口径 = **该 leg 的报文**（不是父单）：`is_open` 由该 leg 解析后的开平决定
/// （AUTO 的父单开平保留 AUTO，不能用来分类重复开仓/平仓）。`price_tick` 取自合约表，
/// 用于把价格归一成整数 tick 数。
struct ComplianceOrderEvent {
    /// 父单编号（`dztrader::OrderReq.order_id`）：**同一父单自己的 leg 之间不算重复**。
    /// 一笔 AUTO 拆出的「平昨 3 手 + 平今 3 手」两笔报文四元组可能完全相同，但它们是一次
    /// 用户指令拆出来的，判成「重复平仓」是假计数。因此重复判定按「不同父单之间」做
    /// （四元组全等 + 父单编号不同）。显式开平标志的单 leg 父单与本规则同义。
    dztrader::OrderId order_id = 0;
    std::string_view instrument_id;
    dztrader::Direction direction = dztrader::Direction::Unknown;
    dztrader::Volume volume = 0;
    double price = 0.0;
    double price_tick = 0.0;
    /// true = 开仓 leg（计入重复开仓单）；false = 平仓类 leg（含平今/平昨，
    /// 计入重复平仓单）。
    bool is_open = false;
};

/// 合规计数器与阈值状态机（**per-account**，由 `OrderManager` 持有）。
///
/// 生命周期与线程：只在 td 主线程使用（帧处理 / SPI 事件同一事件循环），无锁；日切时由
/// `OrderManager::on_trading_day_update`（由组合根 `AccountSession::set_trading_day` 触发）调
/// {@link reset}——**注意「日切」在本仓的真实语义是「重登时 `set_trading_day`」**（没有零点
/// 定时器）。
/// 计数是**会话级**内存状态：进程盘中重启、以及同交易日登出再登录（会话销毁重建）都会
/// 从 0 起，与「日切清零」合起来构成已知限制（合规统计不跨进程/跨会话连续；`td-data-sync`
/// 的登录日装载只重建订单/成交基准，不含本计数器）。
class ComplianceStats {
public:
    /// 配置快照更新（风控开关的有效值 + 三个阈值）。
    ///
    /// 除了保存配置，还做一次「已达阈值」判定：开关从关→开、或阈值下调到当前值以下时，
    /// 若当前计数已达阈值且本次越限尚未报过，立即产出一条告警（ADR 0070 Consequences：
    /// 「打开瞬间可能立刻弹一次已达阈值，这是如实反映」）。
    ///
    /// @return 本次配置变化需要发出的告警（可能为空）
    [[nodiscard]] std::vector<ComplianceAlert> set_config(bool risk_enabled,
                                                          const ComplianceThresholds& thresholds);

    /// 一条报单报文已发出成功（`ReqOrderInsert` 返回 0）：报单笔数 +1，开关打开时做
    /// 重复开仓/平仓判定，然后判一次阈值穿越。
    ///
    /// **必须在发送成功之后调用**：本地拒单 / 发送失败没有报文出去，不是「报单笔数」。
    [[nodiscard]] std::vector<ComplianceAlert> on_order_sent(const ComplianceOrderEvent& event);

    /// 一条或多条撤单报文已发出成功：撤单笔数 += `legs_sent`；开关打开时按该**父单**的
    /// 判定键做一次重复撤单判定（同一次撤单拆 N 个 leg 只算一次重复，不因 leg 数放大），
    /// 然后判一次阈值穿越。
    ///
    /// @param order_id 被撤的父单编号（判定键由 `remember_cancel_key` 在下单时登记；
    ///   外部单没有登记 → 无法判重，只计数）
    /// @param legs_sent 本次实际发出的撤单报文数（0 = 不计数、不判重）
    [[nodiscard]] std::vector<ComplianceAlert> on_cancel_sent(dztrader::OrderId order_id,
                                                              std::int32_t legs_sent);

    /// 登记一个父单的重复撤单判定键（下单首次发送成功后由 `OrderManager` 调用一次）。
    ///
    /// 键 = 用户提交的**父单**四元组（合约 + 方向 + 委托数量 + 委托价格）：撤单请求本身
    /// 只带 `order_id`，四元组只能来自原委托。重复撤单 = 对四元组相同的委托再次撤单。
    void remember_cancel_key(dztrader::OrderId order_id, ComplianceOrderKey key);

    /// 日切清零（计数、重复集合、穿越标志、撤单判定键全部清空）。
    void reset();

    [[nodiscard]] const ComplianceCounters& counters() const noexcept { return counters_; }
    [[nodiscard]] const ComplianceThresholds& thresholds() const noexcept { return thresholds_; }
    [[nodiscard]] bool risk_enabled() const noexcept { return risk_enabled_; }

private:
    /// 三个指标当前值（顺序 = `ComplianceMetric`）。
    [[nodiscard]] std::int32_t metric_current(ComplianceMetric metric) const noexcept;
    [[nodiscard]] std::int32_t metric_threshold(ComplianceMetric metric) const noexcept;
    [[nodiscard]] std::int32_t& crossed_flag(ComplianceMetric metric) noexcept;

    /// 判一次三个指标的阈值穿越（事件路径：只有「上一笔 < 阈值 ≤ 这一笔」才报）。
    [[nodiscard]] std::vector<ComplianceAlert> check_crossings();

    ComplianceCounters counters_;
    ComplianceThresholds thresholds_;
    bool risk_enabled_ = false;

    /// 每个指标上一次观察到的值（穿越判据的「上一笔」）。
    std::int32_t last_value_[3] = {0, 0, 0};
    /// 本次越限是否已报过（同一次越限只弹一次）。
    std::int32_t crossed_[3] = {0, 0, 0};

    /// 判定键的哈希（组合各字段；`std::hash<std::string>` 与整数哈希混合）。
    /// 相等用 `ComplianceOrderKey::operator==`（四元组逐字段相等；价格已是整数 tick 数，
    /// 无浮点容差问题），不另写一份逐字段比较。
    struct KeyHash {
        [[nodiscard]] std::size_t operator()(const ComplianceOrderKey& key) const noexcept;
    };

    // 重复报单判定：四元组 -> 首次见到它的父单编号。同一父单的多个 leg 命中同一个值
    // （不重复计数），不同父单命中同一四元组才算重复（见 ComplianceOrderEvent::order_id）。
    // 只在开关打开时插入；日切清空。
    std::unordered_map<ComplianceOrderKey, dztrader::OrderId, KeyHash> open_orders_;
    std::unordered_map<ComplianceOrderKey, dztrader::OrderId, KeyHash> close_orders_;
    /// 重复撤单判定键（一个父单的父单级四元组；判定按「对相同四元组的委托再次撤单」，
    /// 不按 leg 放大）。日切清空。
    std::unordered_set<ComplianceOrderKey, KeyHash> cancel_keys_;
    /// 父单编号 -> 重复撤单判定键（下单时登记；只保留当日，日切清空）。
    std::unordered_map<dztrader::OrderId, ComplianceOrderKey> cancel_key_by_order_;
};

/// 计数器序列化（契约 td-status §2.3 的 `ext.compliance`）。
[[nodiscard]] nlohmann::json compliance_counters_json(const ComplianceCounters& counters);

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_COMPLIANCE_STATS_H_
