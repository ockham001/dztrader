#ifndef DZTRADER_CTP_TD_REPORT_FILTER_H_
#define DZTRADER_CTP_TD_REPORT_FILTER_H_

#include <cstdint>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <dztrader/order_status.h>  // is_terminal_order_status（终态单一真相源）

#include "td/td_persist_records.h"

namespace dztrader::ctp {

namespace detail {

/// 成交键 (trading_day, exchange_id, trade_id) 的哈希器.
/// 注: 本工具链 libstdc++ 未提供 std::hash<std::tuple>, 故自定义.
struct TradeKeyHash {
    size_t operator()(const std::tuple<std::string, std::string, std::string>& key) const noexcept {
        size_t h = std::hash<std::string>{}(std::get<0>(key));
        h ^= std::hash<std::string>{}(std::get<1>(key)) + 0x9e3779b9u + (h << 6) + (h >> 2);
        h ^= std::hash<std::string>{}(std::get<2>(key)) + 0x9e3779b9u + (h << 6) + (h >> 2);
        return h;
    }
};

}  // namespace detail

/// 重放过滤器 + 父单聚合基准（登录/重连时 CTP 私有流重放去重，设计 §4.1；#581 / ADR 0067）。
///
/// ## 为什么基准按 **leg** 而不是按父单（ADR 0067 决策 9）
///
/// AUTO 拆单后，同一父单 `order_id` 对应 N 条柜台报单（leg），每条 leg 的回报带着**自己**的
/// `update_time`。若仍按父单单槽比对、且 `update_time` 回退即 `kSkip`，那么后到 leg 的
/// `UpdateTime` 早于先前 leg 的（同一秒内多发、柜台时钟粒度、重放顺序）会被当成「过期数据」
/// 吞掉——这条 leg 的成交永远丢失，父单聚合停在错的状态。因此：
/// - **去重基准按 leg 键**（`order_ref`，ADR 0067 决策 3 保证每 leg 独立）；
/// - `update_time` 回退的防御只**在同一 leg 内**有意义；跨 leg 比较无意义，不做。
///
/// ## 父单聚合：为什么由本类持有「计划 leg」
///
/// 父单状态是转移函数（`td_parent_order.h`），输入含「全部 leg」。只按**已回报**的 leg 聚合会
/// 得出灾难性结果：3 个 leg 只回了第 1 个（它全成），聚合看到「全部 leg 终态 + Σ成交 == Σ委托」
/// → 父单立刻 ALL_TRADED，而另外两个 leg 还在飞；父单随后被终态吸收，永远显示全部成交。
///
/// 所以本类在**发单时**就登记该父单的**全部计划 leg**（`seed_parent` / `add_planned_leg`），
/// 未回报的计划 leg 按 `SUBMITTING` / 0 成交参与聚合。发单失败则 `drop_planned_leg` 把该 leg
/// 移出计划集——按 ADR 0067 决策 6 的口径，未发出的量不进 Σ leg 委托量（否则「2 个 leg 都发
/// 出去了且全部成交」会被错判成「部分成交后终止」）。
///
/// ## 三个写入口必须在语义上分开（否则 `REJECTED` 会被融合出来）
///
/// - {@link accept_leg_report}：柜台回报，**一个 leg** 一条。走聚合转移函数。
/// - {@link accept_local_reject}：本地拒单，**没有 leg**（一笔都没发出去）。父单行直接写
///   `REJECTED`，**不经过**聚合函数——ADR 0067 决策 6 明文「`REJECTED` 只来自本地拒单路径，
///   不作为 leg 状态融合的输出」。若把它塞进融合，「1 leg 全成 + 1 leg 被拒」会显示成整笔被拒。
/// - {@link update_parent_avg}：成交后的均价刷新（契约 td-data-sync §3），只改聚合行的派生列。
class ReportFilter {
public:
    enum class Verdict {
        kForward,  ///< 应转发 (新数据 / 同秒翻转)
        kSkip,     ///< 应吞 (重复 / 过期防御)
    };

    /// 一条计划 leg 的静态事实（发单时登记，回报不改）。
    struct PlannedLeg {
        std::string order_ref;  ///< 该 leg 的 CTP OrderRef（去重键）
        dztrader::PositionEffect position_effect =
            dztrader::PositionEffect::Open;  ///< 该 leg 的真实开平
        int32_t volume = 0;                  ///< 该 leg 的委托量（**不是**父单量）
    };

    /// 构造空基准过滤器.
    explicit ReportFilter(std::string account_id);

    /// 从 DB 全量装载构造基准 (orders/trades 为该账户全部历史行).
    /// 装载即视为已 accept: 重放同一批行全 kSkip.
    /// 例外：`order_ref` 为空的行不重建 leg 槽（`add_leg_slot` 跳过空 ref），其重放按
    /// kForward 处理——空 ref 的父单粒度去重键只在进程内由 `accept_leg_report` 登记。
    ///
    /// 装载行是**父单聚合行**（`orders` 表每父单一行）。多 leg 父单的行带 `ext.legs` 数组，
    /// 装载**逐 leg 重建槽**（#583 / ADR 0067 决策 4）：撤单要按 leg 定位、冻结要按 leg 种入，
    /// 只重建主 leg 会让 N-1 个 leg 的重启后冻结与撤单坐标凭空消失。没有数组的老行
    /// （单 leg 父单 / 老版本写端）回落到单值 `order_ref`，行为不变。
    static ReportFilter load(const std::vector<OrderRecord>& orders,
                             const std::vector<TradeRecord>& trades);

    // === 发单侧登记（#581） ===

    /// 登记一个父单及其原始委托量。必须在发出该父单的**第一条 leg 之前**调用（防回报先到）。
    ///
    /// @param parent 父单骨架行：`base.order_id` / `base.volume`（原始委托量）/ 路由与展示字段
    ///   （account/instrument/direction/strategy/price/position_effect…）由发单层填好；本类只维护
    ///   `status` / `volume_traded` / `avg_price` / `seq` / `update_time` / `insert_time` /
    ///   `volume_canceled`。
    ///   已存在的父单（例如外部单、已回报父单或重启后回填）重复 seed 只更新骨架字段，保留
    ///   全部聚合与回报派生事实（上述聚合列 + `legs` 明细，以及 `order_ref` /
    ///   `external_order_id` / `front_id` / `session_id` / `leg_position_effect` /
    ///   `error_id` / `error_msg` / `base.time` / `base.remark`）。
    void seed_parent(const OrderRecord& parent);

    /// 登记一条计划 leg（在为其分配 `order_ref` 之后、发送**之前**调用）。
    ///
    /// 幂等：同一 `order_ref` 重复登记只更新静态字段，不重复建槽（重连后重发同一 leg 的场景）。
    void add_planned_leg(int64_t order_id, const PlannedLeg& leg);

    /// 把一条计划 leg 移出计划集（发单失败回滚）。该 leg 不再参与 Σ leg 委托量，也不出现在
    /// {@link active_orders} 里（它从未在柜台存在）。
    void drop_planned_leg(int64_t order_id, const std::string& order_ref);

    // === 回报侧 ===

    /// 委托去重（**按 leg 键**）: 对比集 {update_time, volume_traded, volume_canceled, status}.
    ///
    /// - 该 leg 不在基准 → kForward（新 leg：外部单、重启后动态补上的 leg）；
    /// - 字段完全相等 → kSkip；
    /// - 字段不等且 rec.update_time < base.update_time → kSkip（`*outdated_warn = true`）；
    /// - 否则 → kForward（含同秒 status/volume 翻转，必须转发）。
    [[nodiscard]] Verdict check_order(const OrderRecord& rec, bool* outdated_warn = nullptr) const;

    /// 接受一条**柜台回报**并重算其父单聚合（转发路径调用）。
    /// 未知 leg（未登记过计划）会被动态建成单 leg 槽——外部单与重启后的 leg 走这条路。
    /// 空 `order_ref` 的回报退化为父单粒度：同一父单只建一个空 ref 槽并登记 `p:<order_id>`
    /// 去重键。
    /// @param rec 该 leg 的回报记录；`base.order_id` 是父单 id，`order_ref` 是 leg 身份。
    /// @param seq 调用方分配的帧序号（写进父单聚合行，供推帧与「最后一条重推」使用）。
    /// @return 聚合后的父单行（引用在下次写操作前有效），调用方据此推帧/落库。
    const OrderRecord& accept_leg_report(const OrderRecord& rec, uint64_t seq);

    /// 接受一条**本地拒单**（无 leg）。父单行直接写该记录，状态原样保留（`REJECTED`）。
    /// @param seq 调用方分配的帧序号。
    /// @return 父单行（引用语义同 {@link accept_leg_report}）。
    const OrderRecord& accept_local_reject(const OrderRecord& rec, uint64_t seq);

    /// 设置父单聚合行的均价派生列（不改 `seq`、不动对比集字段）。
    /// `on_rtn_order` 在同一次回报里既推进状态又带走均价，两者共用同一个 seq。
    void set_parent_avg(int64_t order_id, double avg_price) noexcept;

    /// 刷新父单聚合行的均价派生列 + 新 `seq`（契约 td-data-sync §3：每笔成交且均价变化时刷新）。
    /// 只改 `avg_price` / `seq`；`status` / `volume_traded` / `update_time` 等聚合事实不动，
    /// 避免「刷新帧破坏重放去重基准」。
    /// 传真实 seq 时本次刷新可成为 {@link find_latest_order} 的最新帧；若调用方以 `seq=0`
    /// 占位，则受 {@link note_latest_parent} 的单调规则保护，不会把已有更高 seq 的最新帧
    /// 拉回 0（真实 seq 须由 {@link writeback_parent_seq} 回写）。
    /// @return 刷新后的父单行；`order_id` 不在基准时返回 nullptr。
    [[nodiscard]] const OrderRecord* update_parent_avg(int64_t order_id,
                                                       double avg_price,
                                                       uint64_t seq);

    /// 回写父单聚合行的真实 seq，并同步「最近一条父单」帧。
    ///
    /// 生产路径先以 `seq=0` 占位调用 {@link accept_leg_report}（此时真实帧序号尚未分配；
    /// `update_parent_avg` 的即时路径直接传真实 seq、无需回写），真实 seq 由
    /// `OrderManager::flush_pending_order_reports` 取号后通过本方法回写对应父单行并刷新
    /// 最新帧，保证 `find_order(order_id)->base.seq` 与 `find_latest_order()->seq` 都是真实
    /// seq（登录末尾重推不拿 seq=0 的无效帧）。
    /// `order_id` 不在基准时 no-op；更低 seq 受单调规则保护，不会把最新帧拉回。
    void writeback_parent_seq(int64_t order_id, uint64_t seq);

    /// 成交去重: 键 (trading_day, exchange_id, trade_id) 存在性. 命中 → kSkip, 否则 kForward.
    [[nodiscard]] Verdict check_trade(const TradeRecord& rec) const;

    /// 更新成交基准 (转发路径调用).
    void accept_trade(const TradeRecord& rec);

    /// 最近写入且 **seq 最大**的父单聚合帧（同 seq 后写覆盖；登录完成协议「最后一条重推」用，
    /// Task 6）。更低 seq 的写入不会覆盖它（见 {@link note_latest_parent}）。基准为空返回
    /// nullptr.
    [[nodiscard]] const dztrader::OrderReport* find_latest_order() const noexcept;

    /// 最近 accept 的成交. 基准为空返回 nullptr.
    [[nodiscard]] const dztrader::TradeReport* find_latest_trade() const noexcept;

    /// 指定交易日的活动委托（**按 leg 逐条**，非终态）。
    ///
    /// 返回 leg 行而不是父单聚合行：冻结推导与撤单定位都要按 leg 建立（ADR 0067 决策 3/4）。
    /// 父单聚合行的 `order_ref` 只是主 leg 的，拿它重建会丢掉 N-1 个 leg 的冻结与撤单坐标。
    /// 计划但**尚未回报**的 leg 也包含在内（状态 `SUBMITTING`）：一带一行, 它们同样占着柜台
    /// 报单流控与持仓冻结。已 `drop_planned_leg` 的不出现。
    ///
    /// 登录日装载后（`load`）同样返回该父单的**全部** leg：数组恢复的槽与实时回报建出的槽
    /// 形状一致，消费方（`apply_position_query` 的冻结重建）不需要区分来源。
    [[nodiscard]] std::vector<OrderRecord> active_orders(int32_t trading_day) const;

    /// 当日**落入批量撤单范围**的父单 `order_id` 列表（升序，天然去重）。
    ///
    /// 批量撤单（#586 / 合规文档 5.5.2 条）的**唯一范围来源**：范围按条件而非勾选。
    /// 两条件过滤后**不按终态筛**——终态的父单必须留在范围里，否则「已跳过 m 笔」永远是 0，
    /// 而留证物要求的正是「已受理 n 笔 / 已跳过 m 笔」这对数字（用户需要知道有多少笔
    /// 已经结束、无需再撤）。终态判定由调用方逐父单做（`cancel_parent_legs` 返回
    /// `candidates == 0` 即「全部 leg 已终态」）。
    ///
    /// 过滤条件：
    /// - 交易日相符（跨日残留行不属于本日批量撤单的范围）；
    /// - `instrument_id` 非空时按合约过滤。
    ///
    /// **不按来源过滤**（#788）：撤单能力只看有没有撤单定位信息，而那是
    /// 会话层（`OrderRefMap` / `CancelContext`）的事实、不是本层的判定；外部单同样进范围，
    /// 由调用方按定位上下文分类（有定位 → accepted / failed；没有定位且无法证明已全部终态
    /// → failed，绝不像「已结束」那样静默跳过；已确认终态的仍归 `skipped`）。
    ///
    /// @param trading_day 交易日（`dztrader::Date` 距纪元天数）
    /// @param instrument_id 合约过滤；空串 = 不过滤（该账户全部合约）
    [[nodiscard]] std::vector<int64_t> parents_in_batch_cancel_scope(
        int32_t trading_day, const std::string& instrument_id) const;

    /// 该父单当前**未终态 leg** 的归一化 `order_ref` 列表（登记顺序 = 发单顺序）。
    ///
    /// 撤单（#583 / ADR 0067 决策 5）的唯一候选来源：撤父单 = 对这里每个 leg 各发一次
    /// `ReqOrderAction`。已终态 leg 不出现 —— 撤它是白占柜台流控并招来柜台拒绝，不是错误。
    /// 计划但尚未回报的 leg 出现在列表里（状态 `SUBMITTING`，同样可撤：方式 B 定位）。
    ///
    /// @return `nullopt` = 基准里没有该父单（外部单 / 尚未登记 / 过滤器被重置）。调用方据此
    ///   区分「无可撤」（父单存在且全部终态 → 空 vector）与「无状态信息」（回退到定位上下文
    ///   全集，保守尝试而不是拒绝撤单）。
    [[nodiscard]] std::optional<std::vector<std::string>> active_leg_refs(int64_t order_id) const;

    /// 该父单在基准里**有 leg 槽**的归一化 `order_ref` 列表（含已终态 leg）。
    ///
    /// 撤单侧的防御判据（#583 审查收敛）：{@link active_leg_refs} 只给未终态 leg，调用方还要
    /// 能区分「这条 leg 终态所以跳过」（正常）与「基准根本没有这条 leg」（状态未知，不能静默
    /// 漏撤）。`known_leg_refs` 给出后者。
    [[nodiscard]] std::vector<std::string> known_leg_refs(int64_t order_id) const;

    /// 基准中该 `order_id` 的**父单聚合行**；不存在 = nullptr.
    /// `volume` = 原始委托量、`volume_traded` = Σ leg 成交、`status` = 聚合状态（ADR 0067 决策
    /// 2）。
    [[nodiscard]] const OrderRecord* find_order(int64_t order_id) const noexcept;

    /// 该父单是否已在基准中（聚合行存在）。
    ///
    /// 当前消费方是测试；`cancel_order` 判「父单是否还有未结束 leg」走更精确的
    /// {@link active_leg_refs}（空列表与「父单不存在」必须可区分）。保留为公开面而非删掉：
    /// 它是诊断「聚合行是否建立」的最小判据，测试依赖它。
    [[nodiscard]] bool has_parent(int64_t order_id) const noexcept;

    /// 对比命中 (kSkip) 时的钩子: 调用方在此按基准行补齐运行期映射.
    /// 当前为占位 (无对外状态变更): 重启后本地单的映射由**登录日装载**从当日委托行重建
    /// (`rebuild_order_mappings`, #553), 重放回报在识别块就命中本地单, 不再依赖本钩子回填.
    void replay_hit_order(const OrderRecord& rec);

    const std::string& account_id() const noexcept { return account_id_; }

private:
    /// 一个 leg 槽：计划事实 + 该 leg 最新回报。
    struct LegSlot {
        std::string order_ref;
        dztrader::PositionEffect position_effect = dztrader::PositionEffect::Open;
        int32_t planned_volume = 0;
        /// 该 leg 最新回报行；`has_report == false` 时表示计划中但尚未回报。
        OrderRecord report{};
        bool has_report = false;
    };

    /// 一个父单：聚合行 + 全部计划 leg。
    struct ParentEntry {
        OrderRecord row{};  ///< 聚合行（推帧/落库/`find_order` 的来源）
        std::vector<LegSlot> legs;
    };

    /// 是否字段集完全相等 (对比集 {update_time, volume_traded, volume_canceled, status}).
    static bool same_order_fields(const OrderRecord& a, const OrderRecord& b) noexcept;

    /// leg 去重键 = 父单 `order_id` + 归一化 `order_ref`。
    ///
    /// **必须带父单 id**：CTP 只要求 `OrderRef` 在一个**会话内**唯一，而 `order_id` 是全局
    /// 唯一、跨会话稳定的父单标识（ADR 0067 决策 1）。只用 `order_ref` 作全局键会让「历史行
    /// + 新会话」的同号 ref 互相覆盖（外部单尤其容易撞），一次 `kSkip` 就吞掉一条真实回报。
    ///
    /// `order_ref` 为空时退化为父单键（加前缀区分两个键空间，避免 ref 恰好等于某个
    /// `order_id` 的十进制串时互相污染）；`accept_leg_report` 建空 ref 槽时也登记该键，
    /// 使空 ref 回报能命中同一槽参与去重比较。
    static std::string leg_key(int64_t order_id, const std::string& order_ref);

    /// `OrderRef` 归一化为 CTP 的 12 位左补零格式（纯数字时）。
    ///
    /// 为什么需要：本地发单用 `std::to_string(order_ref_)` 得到 "1"，柜台回报回传
    /// `OrderRef[13]` 的 "000000000001"。计划 leg 登记与回报去重若各用一种格式，键永远对不上
    /// ——每条回报都走「未登记 leg」兜底，计划集形同虚设（父单聚合会按已回报 leg 提前判终态）。
    /// **不补零 = 不猜**：非数字 / 空 / 超长原样返回（外部单的 OrderRef 是任意字符串）。
    static std::string normalize_order_ref(const std::string& order_ref);

    ParentEntry& upsert_parent(int64_t order_id);

    /// 找该 `order_ref` 的 leg 槽；未登记返回 nullptr。
    static LegSlot* find_leg_slot(ParentEntry& parent, const std::string& order_ref);
    static const LegSlot* find_leg_slot(const ParentEntry& parent, const std::string& order_ref);

    /// leg 槽是否已终态（未回报的计划 leg 视为**未**终态：柜台侧可能已被受理）。
    /// `active_orders` 与 `active_leg_refs` 共用这一份判据，避免两处各写一次终态口径。
    [[nodiscard]] static bool leg_slot_terminal(const LegSlot& slot) noexcept;

    /// 给父单追加一条 leg 槽（`load` 的三条路径共用：数组逐 leg / 主 leg 补槽 / 单值回落）。
    /// 归一化 `order_ref`、登记 leg 去重键、按 `has_report` 建槽。
    void add_leg_slot(ParentEntry& parent,
                      const std::string& order_ref,
                      dztrader::PositionEffect position_effect,
                      int32_t planned_volume,
                      const OrderRecord& report,
                      bool has_report);

    /// 整行覆盖 `parent.row` 前取出 leg 明细，覆盖后用 {@link reattach_legs} 恢复。
    ///
    /// 明细由 leg 槽派生（下一次 `refresh_parent_aggregate` 会重建），但覆盖与那次刷新之间若
    /// 发生一次落库（均价刷新等），`orders.ext.legs` 会被写空 → 重启后 N-1 个 leg 的撤单坐标
    /// 与重放识别一起丢失。两处整行覆盖（`seed_parent` / `accept_local_reject`）共用本对函数。
    [[nodiscard]] static std::vector<OrderLegRecord> detach_legs(const ParentEntry& parent);
    static void reattach_legs(ParentEntry& parent, std::vector<OrderLegRecord> legs);

    /// 用全部 leg 槽重算聚合行（调用 `aggregate_parent_status`）。不分配 seq。
    void refresh_parent_aggregate(ParentEntry& parent);

    /// 记录「最近一条父单」供 find_latest_order 返回。
    ///
    /// 语义 = **seq 最大**的那条（不是柜台时间最新；同 seq 后写覆盖）：消费方是登录完成后的
    /// 「最后一条重推」，它要在委托帧与成交帧之间挑 seq 较大的一条推出去以对齐消费端的
    /// `last_applied`（契约 td-data-sync §2 的 seq 前缀不变量）。均价刷新帧带新 seq 但柜台
    /// 时间不变，按 update_time 取会漏掉它。写入 seq 更低的帧会被单调规则忽略。
    void note_latest_parent(const OrderRecord& row);

    /// 用计划/回报事实拼出一条 leg 行（未回报的计划 leg 用父单骨架 + `SUBMITTING`）。
    static OrderRecord synthesize_leg_row(const ParentEntry& parent, const LegSlot& slot);

    /// 用登录日装载的 `orders.ext.legs` 元素拼出一条 leg 行（#583）：骨架取父单聚合行，
    /// leg 级字段（柜台身份 / 状态 / 量 / 时间）取数组元素。
    static OrderRecord leg_row_from_ext(const OrderRecord& parent, const OrderLegRecord& leg);

    std::string account_id_;
    /// 父单 `order_id` -> 聚合行 + 全部计划 leg。
    std::unordered_map<int64_t, ParentEntry> parents_;
    /// leg 键 -> 父单 `order_id`（去重时定位 leg 槽）。
    std::unordered_map<std::string, int64_t> leg_to_parent_;
    /// 成交键集: (trading_day, exchange_id, trade_id).
    std::unordered_set<std::tuple<std::string, std::string, std::string>, detail::TradeKeyHash>
        trade_keys_;
    /// 最近写入的父单聚合帧（**seq 最大**，同 seq 后写覆盖）/ 最后写入的成交帧
    /// (SHM 帧格式, 供 find_latest_* 返回).
    dztrader::OrderReport latest_order_{};
    dztrader::TradeReport latest_trade_{};
    bool has_order_ = false;
    bool has_trade_ = false;
};

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_REPORT_FILTER_H_
