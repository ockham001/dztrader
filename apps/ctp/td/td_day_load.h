#ifndef DZTRADER_CTP_TD_DAY_LOAD_H_
#define DZTRADER_CTP_TD_DAY_LOAD_H_

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <SQLiteCpp/Database.h>

#include <dztrader/core/core_struct.h>  // dztrader::OrderReq

#include "td/td_account_session_pure.h"  // OrderRefMap / CancelContext (撤单定位重建)
#include "td/td_persist_records.h"       // OrderRecord / TradeRecord

namespace dztrader::ctp {

/// 每单成交累计（Σ价×量 / Σ量）——委托成交均价的唯一累计口径（契约 td-data-sync §3）。
/// 无成交 = nullopt / 0；非有限价格与 volume<=0 忽略；纯逻辑、无 IO。
class OrderTradeAvgTracker {
public:
    /// 从登录日装载的当日成交聚合播种（重启后重建基准，契约 §3）。
    void seed(const std::vector<TradeRecord>& trades);

    /// 记入一笔成交。
    void add_trade(int64_t order_id, double price, int32_t volume);

    /// 该委托成交均价；无成交 = nullopt。
    [[nodiscard]] std::optional<double> avg_price(int64_t order_id) const;

    /// 该委托累计成交量；无成交 = 0。
    [[nodiscard]] int64_t volume(int64_t order_id) const;

private:
    struct Acc {
        double price_volume = 0.0;  ///< Σ价×量
        int64_t volume = 0;         ///< Σ量
    };
    std::unordered_map<int64_t, Acc> accs_;
};

/// 用已算出的均价刷新委托记录副本：只改 base.avg_price，其余字段（含 update_time /
/// volume_canceled / status）保持基准值——seq 由调用方分配，防破坏重放去重基准。
OrderRecord order_record_with_avg(const OrderRecord& base, double avg_price);

/// 均价是否可视为未变化（浮点容差）：累计值每次全量重算，同价多笔会有 1 ULP 级漂移，
/// 裸相等会把「未变化」误判成变化并多推一条 ORDER_REPORT（契约 td-data-sync §3）。
/// 容差语义、公式与失效边界见 `td_price_tolerance.h`（唯一实现，#577，与最小变动价位判定共用）。
/// 只用于「要不要刷新」的判定，不得用于舍入或落库值。
[[nodiscard]] bool avg_price_unchanged(double lhs, double rhs);

/// 登录日装载结果（只装当前交易日；历史只在库中，ADR 0045 决策 5）。
struct DayLoadData {
    uint64_t start_seq = 0;           ///< 该账户四表 MAX(seq)（跨日累积，装载 seq 基准）
    std::vector<OrderRecord> orders;  ///< 当日订单最新态（重放匹配基准 + order_ref/sys_id 映射）
    std::vector<TradeRecord> trades;  ///< 当日成交（去重键基准 + 每单成交累计重建）
    /// 当日成交按 order_id 聚合的每单成交均价基准（空账户为空；契约 §3 重建口径）。
    OrderTradeAvgTracker order_avgs;
};

/// 该账户四表 orders/trades/positions/trading_accounts 的 MAX(seq)；空账户 0。
uint64_t query_max_seq(SQLite::Database& db, const std::string& account_id);

/// dztrader::Date（距纪元天数）-> "YYYYMMDD" 文本（登录日装载的 date 列过滤值 / 拒单行 date 列）。
/// 0 或非法值回落 "00000000"。
std::string format_day_text(int32_t day);

/// 装载该账户当前交易日的订单与成交（date = day，TEXT "YYYYMMDD"）。行序 = seq 升序。
/// db 为独立只读连接（busy_timeout 5000）。查询失败抛 SQLite::Exception（调用方按登录失败处理）。
DayLoadData load_trading_day(SQLite::Database& db,
                             const std::string& account_id,
                             const std::string& day);

/// 该委托行是否带**撤单定位信息**（#788 的能力判据）：任一成立即 true。
/// - 父单单值键 `order_ref` 非空；
/// - 父单单值键 `external_order_id`（柜台 OrderSysID）非空；
/// - 任一 leg 的 `order_ref` 或 `external_order_id` 非空。
///
/// 可撤 / 可重放识别取决于柜台给没给定位坐标（OrderRef / OrderSysID）—— 外部单带坐标
/// 同样可撤，本地单缺坐标同样撤不了。
/// @param order 当日委托行（`load_trading_day` 的订单装载结果）
[[nodiscard]] bool has_cancel_location(const OrderRecord& order);

/// 登录日装载: 从当日委托行重建 order_ref 映射与撤单定位上下文 (#553 / #583 / #788).
///
/// 为什么必须重建: `OrderRefMap` 是进程内内存映射, td 进程重启后为空。只重建重放过滤器
/// (去重基准) 而不重建本映射, 会有两个后果:
/// 1. CTP 重放的旧委托被当成外部单、`generate()` 一个新 order_id —— 同一笔柜台委托在库里
///    有两行, 策略按原 order_id 查不到最终状态;
/// 2. 重启前的挂单没有撤单定位上下文, 撤不掉 (cancel_order 只记一条 WARN)。
///
/// 重建判据 = **有没有撤单定位字段** ({@link has_cancel_location}, #788), **与来源无关**:
/// 外部单 (其他交易终端下的单) 只要带定位信息同样重建 —— 它们同样要能被本系统撤单,
/// 且重放回报要复用原 `order_id`; 反过来, 没有定位字段的行 (无论来源) 不参与重建
/// (建一条空上下文会让批量撤单把「撤不了」误分类)。
///
/// 每行重建: order_ref -> order_id、策略标识 (重放回报回填用), 以及 CancelContext。
///
/// **leg 粒度（#583 / ADR 0067 决策 4）**：多 leg 父单的行带 `ext.legs` 数组 ——
/// 每个 leg 各重建一条 `OrderRef` 映射与一条 `CancelContext`（撤单要能对
/// N 个 leg 各发一次请求）；没有数组的老行（单 leg 父单 / 老版本写端）回落到单值键，
/// 行为与 #553 一致。
///
/// **会话维度两套用途要分开（#810）**：
/// - `OrderRef` 映射的键**带**会话坐标（取该行的 `ext.front_id` / `ext.session_id`）——
///   CTP 的 `OrderRef` 唯一性作用域就是这两个字段，不带它就分辨不出「同 OrderRef、
///   不同会话」的两笔委托（重放时会互相覆盖 / 吞单）。历史行没有这两个键 → 0（会话未知档），
///   而查询顺序是「精确会话 → 会话未知」，所以老数据的重放仍命中旧 `order_id`。
/// - `CancelContext.front_id` / `session_id` **仍留 0** —— 撤单的会话三元组是另一种语义
///   （方式 B 定位），旧会话值对新会话无意义；撤单优先走方式 A（OrderSysID + ExchangeID），
///   这正是重启后仍可撤的依据（契约 td-order「撤单定位语义」）。
///
/// 归属说明: 本函数放在登录日装载模块而不是 `OrderRefMap` 的成员——它编码的是**装载策略**
/// (按定位字段筛选、跳过未回报/终态无关字段、把库列翻译成 RunTime 状态), 而 `OrderRefMap` 只应
/// 负责内存映射的机械行为; 放进 pure 头也会把它拖成「必须认识持久化记录」的模块。
/// @param map 目标映射表 (登录日装载须在首条重放回报之前调用, 避免重放先于重建误判)
/// @param orders 当日委托行 (load_trading_day 的结果)
void rebuild_order_mappings(OrderRefMap& map, const std::vector<OrderRecord>& orders);

/// 无会话账户的账户级 seq 分配器（#13）：主循环线程独占，按账户从 DB MAX(seq) 播种。
/// 已分配值只增不减（不因 DB 未提交回退），且每次分配取 max(已分配值, DB MAX(seq))：
/// 同账户会话推进过的已提交 seq 会被吸收，避免会话断线后拒单撞号。
/// 供 OrderManager::load_trading_day_baseline 登录日装载时抬高 seq 计数器起点。
class AccountSeqAllocator {
public:
    /// 只读连接提供器（返回 nullptr = 库不可用 → 播种失败，从 1 开始并记 WARN）。
    void set_db_provider(std::function<SQLite::Database*()> provider);

    /// 分配下一个 seq（基准 = max(该账户已分配值, DB MAX(seq))）。
    uint64_t next(const std::string& account_id);

    /// 该账户已分配到的最大值（未用过 0）。
    uint64_t current(const std::string& account_id) const;

private:
    std::function<SQLite::Database*()> db_provider_;
    std::unordered_map<std::string, uint64_t> allocated_;
};

/// 无会话拒单记录：date = 本地自然日（无会话交易日可用——已知限制，写入组件文档），
/// time = 当前本地秒（0..86399），seq 由调用方分配。
OrderRecord build_no_session_reject(const dztrader::OrderReq& req,
                                    int32_t date,
                                    int32_t time,
                                    std::string_view reason);

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_DAY_LOAD_H_
