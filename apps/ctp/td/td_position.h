#ifndef DZTRADER_CTP_TD_POSITION_H_
#define DZTRADER_CTP_TD_POSITION_H_

#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

#include <dztrader/core/exchange.h>  // Exchange / parse_exchange_id 的注册表真相源
#include <dztrader/data_type.h>      // DzDirection/DzPositionEffect/DzOrderStatus
#include <dztrader/order_status.h>   // is_terminal_order_status（终态判定单一真相源）
#include <dztrader/struct.h>         // DzTradeReport

namespace dztrader::ctp {

// ============================================================================
// 交易所标识与解析
// ============================================================================

/// 交易所标识. 枚举本体与注册表行在 `dztrader/core/exchange.h`（ADR 0071 决策 2）：
/// 「国内期货交易所」判定与 `instruments.instrument_id` 是否加后缀共用同一份数据，
/// 本文件不再维护自己的交易所列表。
using Exchange = dztrader::Exchange;

/// 从交易所代码字符串解析枚举. 未识别或 null 返回 `Exchange::Unknown`.
///
/// 实现委托注册表 `dztrader::find_exchange`：**逐字节匹配**，不做大小写归一化与别名映射
/// （CTP 内部用 `InstrumentID + ExchangeID` 组合下单，值不一致会下单出错 —— ADR 0071 决策 2）。
/// 位置与签名保持不变（ADR 0069 Consequences），仅实现改为查注册表。
///
/// **只解析国内期货交易所**：注册表新增的股票所等行是给 `instruments.instrument_id` 后缀
/// 判定用的，CTP 侧语义里它们仍属「未识别」——保持迁移前 `parse_exchange_id` 的返回值映射
/// 逐字等价（issue #623 行为要求 4；`td_position_test.cpp` 断言未改即回归网）。
inline Exchange parse_exchange_id(const char* id) noexcept {
    if (id == nullptr) {
        return Exchange::Unknown;
    }
    const dztrader::ExchangeInfo* info = dztrader::find_exchange(id);
    if (info == nullptr || !info->is_cn_futures) {
        return Exchange::Unknown;
    }
    return info->exchange;
}

/// 该交易所的平仓是否区分今昨 (ADR 0069 决策 6 白名单: SHFE / INE).
///
/// **判据的唯一真相源**，两个消费方共用，避免白名单漂移：
/// - 合约装载期据此预计算 `InstrumentBrief::split_today_yd`（下单路径只读 bool，零次判断）；
/// - 本地持仓扣减据此决定平仓的今昨归属：SHFE/INE 按平今/平昨标志；其余交易所的任意
///   平仓标志都按先开先平（昨仓先于今仓，昨仓耗尽后溢至今仓）。
/// 白名单而非「排除其余」：未识别交易所返回 false（按不支持处理，不猜）。
bool is_today_yd_split_exchange(Exchange exchange) noexcept;

/// 委托单是否终态：**判定实现在 `dztrader/order_status.h`（单一真相源，ADR 0067 决策 7）**，
/// 本文件不再声明转发（见该头文件头注释）。函数在命名空间 `dztrader` 内，本文件
/// `namespace dztrader::ctp` 的无限定调用经外围命名空间可见。

// ============================================================================
// 聚合持仓模型
// ============================================================================

/// 单方向两套均价（价格口径的语义见《帧契约：TD 数据同步》§3 / ADR 0092）.
struct PositionPricePair {
    double position_price = 0.0;  // 持仓均价（逐日盯市成本价）
    double open_price = 0.0;      // 开仓均价（实际未平仓开仓成本价）
};

/// 单方向查询快照：总量、昨仓量与今/昨两桶各自的成本均价.
struct PositionSideSnapshot {
    int64_t volume = 0;
    int64_t yd_volume = 0;
    PositionPricePair today;  // 今仓桶
    PositionPricePair yd;     // 昨仓桶
};

/// 单方向聚合持仓. today/yd 的量价与冻结均按方向独立维护.
struct PositionSide {
    int64_t today = 0;        // 今仓
    int64_t yd = 0;           // 昨仓
    double price = 0.0;       // 持仓均价 (weighted by volume)
    double open_price = 0.0;  // 开仓均价 (weighted by remaining open lots)
    int64_t frozen_td = 0;    // 今仓冻结
    int64_t frozen_yd = 0;    // 昨仓冻结
    uint64_t seq = 0;         // 最近一次该方向持仓变更序号

    /// 总持仓 = today + yd
    int64_t volume() const noexcept { return today + yd; }
    /// 总冻结 = frozen_td + frozen_yd
    int64_t frozen() const noexcept { return frozen_td + frozen_yd; }
};

/// 一次操作引起的方向变更标记. 用于上层按需刷帧.
struct SideChange {
    bool long_changed = false;
    bool short_changed = false;

    bool any() const noexcept { return long_changed || short_changed; }
};

/// 活动委托单 (未终态且非 OPEN) 的持仓冻结视图.
/// instrument_id 必需: 防止跨合约冻结污染.
struct ActiveOrderUpdate {
    std::string instrument_id;  // 必需: 防止跨合约冻结污染
    std::string order_ref;
    DzDirection direction = DZ_DIRECTION_NET;  // 卖→平多, 买→平空
    DzPositionEffect effect = DZ_POSITION_EFFECT_OPEN;
    DzOrderStatus status = DZ_ORDER_SUBMITTING;
    int64_t volume = 0;
    int64_t volume_traded = 0;
};

/// 一笔开仓（或快照聚合出来的一个桶）的成本批次.
struct PositionOpenLot {
    int64_t volume = 0;
    double open_price = 0.0;
    double position_price = 0.0;
};
/// 单方向今/昨两桶的开仓成本批次队列（队头 = 最早开仓）.
struct PositionSideLots {
    std::deque<PositionOpenLot> yd;
    std::deque<PositionOpenLot> today;
};

/// 单合约聚合持仓. 由查询快照 (绝对态) 与成交/委托回报 (增量) 共同驱动.
///
/// 数据来源:
/// - apply_query_side: 登录基准查询 (含重连), 按方向覆盖绝对量
/// - apply_trade: OnRtnTrade, OPEN 加权增今仓 / 平仓递减今昨
/// - apply_order / rebuild_active_orders: 委托回报, 重算挂单冻结 (含夹取)
/// - on_day_switch: 日切, 今仓转昨仓并清空冻结与活动委托
///
/// 纯逻辑模型: 不依赖 SDK DB 层/CTP, 帧推送由 AccountSession 负责.
class PositionHolding {
public:
    PositionHolding(std::string instrument_id, std::string exchange_id);

    /// 查询快照按方向覆盖持仓 (volume/yd 为绝对量, yd 夹取到 [0, volume]).
    /// 查询缩量后立即夹取冻结, 避免推送 frozen > volume.
    ///
    /// 兼容重载：把同一价格同时作为今/昨两桶的持仓均价与开仓均价（既有测试与
    /// 「快照金额不可区分两口径」的退化输入用）；真实查询走 PositionSideSnapshot。
    SideChange apply_query_side(DzDirection dir, int64_t volume, int64_t yd, double price);

    /// 查询快照（今/昨两桶的两套均价分别给值）按方向覆盖持仓.
    SideChange apply_query_side(DzDirection dir, const PositionSideSnapshot& snapshot);

    /// 逐笔批次快照（登录持仓明细对账成功后）按方向覆盖持仓：今/昨两桶直接采用给定批次
    /// （队头 = 最早开仓），总量由批次求和派生。调用方保证批次已与聚合快照对账一致。
    SideChange apply_query_side_lots(DzDirection dir, const PositionSideLots& lots_snapshot);

    /// 成交回报驱动持仓增量. OPEN 按成交价追加今仓成本批次并更新两套均价;
    /// 平仓递减对应方向今昨：SHFE/INE 按平今/平昨标志；其余交易所的任意平仓标志都按
    /// 先开先平（昨仓先于今仓，昨仓耗尽后溢至今仓），并从桶内批次队头扣减成本.
    SideChange apply_trade(const DzTradeReport& trade);

    /// 单笔活动委托单更新 (发单/成交推进/撤单). 终态或 OPEN 则移除冻结.
    SideChange apply_order(const ActiveOrderUpdate& order);

    /// **本地预冻结**（#582）：发单时、回报到达前把该 leg 写进活动委托表。
    ///
    /// 语义与 `apply_order` 的「非终态」分支**完全一致**（同一 `is_close_effect` 白名单、
    /// 同一 `order_ref` 键、同一 `recompute_frozen()`）：状态恒为 `SUBMITTING`、成交恒 0。
    /// 因此回报到达时 `apply_order` 用真实成交量/状态**覆盖同一条记录**，冻结自动校正 ——
    /// 部分成交后余量准确释放、终态后整条移除，都不需要额外代码。
    ///
    /// 与 `apply_order` 分成两个入口而不是复用它：预冻结没有**任何柜台回报**可依
    /// （`status`/`volume_traded` 都是本地事实）；复用 `apply_order` 会让调用方被迫伪造一份
    /// 看起来像回报的 `ActiveOrderUpdate`，日后一个「顺手把状态传对」的改动能静默把预冻结
    /// 变成「按回报建冻结」。
    ///
    /// 开仓单不冻结（返回空变更）：多笔开仓必须能并发提交，互不占用可用量。
    SideChange apply_pre_freeze(const ActiveOrderUpdate& order);

    /// **撤销预冻结**（#582）：发单失败 / 柜台拒单时按 `order_ref` 删掉该条记录。
    ///
    /// 只删「该 leg 自己的记录」，不碰同父单其它 leg 的冻结 —— 多 leg 拆单里前序 leg 已
    /// 真实发出，它们的冻结必须留着。未登记的 `order_ref` 是无操作（幂等）。
    SideChange release_freeze(const std::string& order_ref);

    /// 用快照整体重建活动委托集合 (登录基准查询（含重连）后调用, 幂等).
    SideChange rebuild_active_orders(const std::vector<ActiveOrderUpdate>& orders);

    /// 日切: 今仓转昨仓, 清空冻结与活动委托. 两套均价保留（成本批次整体迁移）.
    SideChange on_day_switch();

    /// 清空全部持仓与冻结 (断线重连后主动查询重建).
    void clear() noexcept;

    /// 设置方向持仓的最近变更序号.
    void set_seq(DzDirection dir, uint64_t seq) noexcept;

    // --- 查询接口 ---
    const std::string& instrument_id() const noexcept { return instrument_id_; }
    const std::string& exchange_id() const noexcept { return exchange_id_; }
    Exchange exchange() const noexcept { return exchange_; }
    const PositionSide& side(DzDirection dir) const noexcept;

    int64_t long_available_today() const noexcept;
    int64_t short_available_today() const noexcept;
    int64_t long_available_yesterday() const noexcept;
    int64_t short_available_yesterday() const noexcept;

    // 冻结/今昨原始量的只读访问器（规划层与测试用；「可用量」由上面四个
    // `*_available_*` 给，它们才是「持仓 − 冻结」的唯一实现）
    int64_t long_today() const noexcept;
    int64_t long_yesterday() const noexcept;
    int64_t short_today() const noexcept;
    int64_t short_yesterday() const noexcept;
    int64_t long_frozen() const noexcept;
    int64_t short_frozen() const noexcept;
    int64_t long_frozen_today() const noexcept;
    int64_t long_frozen_yesterday() const noexcept;
    int64_t short_frozen_today() const noexcept;
    int64_t short_frozen_yesterday() const noexcept;

private:
    struct ActiveOrder {
        DzDirection direction = DZ_DIRECTION_NET;
        DzPositionEffect effect = DZ_POSITION_EFFECT_OPEN;
        int64_t volume = 0;
        int64_t traded = 0;
    };

    PositionSide& mutable_side(DzDirection dir) noexcept;
    PositionSideLots& mutable_lots(DzDirection dir) noexcept;
    void recompute_frozen() noexcept;

    std::string instrument_id_;
    std::string exchange_id_;
    Exchange exchange_ = Exchange::Unknown;
    PositionSide long_;
    PositionSide short_;
    PositionSideLots long_lots_;
    PositionSideLots short_lots_;
    std::unordered_map<std::string, ActiveOrder> active_orders_;  // key = order_ref
};

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_POSITION_H_
