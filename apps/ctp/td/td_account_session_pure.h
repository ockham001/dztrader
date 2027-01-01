#ifndef DZTRADER_CTP_TD_ACCOUNT_SESSION_PURE_H_
#define DZTRADER_CTP_TD_ACCOUNT_SESSION_PURE_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <dztrader/types.h>  // dztrader::OrderId

#include "td/td_state.h"  // TdFailureCode (认证失败码, 通知正文按它区分措辞)

namespace dztrader::ctp {

/// 撤单定位上下文: 撤销**一条 leg** 所需的全部柜台字段 (契约 td-order「撤单定位语义」).
///
/// CTP 要求两条定位方式二选一 (#553):
/// - **方式 A（优先, 与会话无关）**: `OrderSysID` + `ExchangeID` —— 重连 / 进程重启后
///   仍然有效, 这是推荐路径;
/// - **方式 B（兜底）**: `FrontID` + `SessionID` + `OrderRef` —— 下单后柜台回报未到时
///   `OrderSysID` 还没有, 只能用会话三元组定位。
/// `ExchangeID` / `InstrumentID` 是两条路共同必填的字段, 因此也在本结构里。
///
/// **粒度 = leg**（#583 / ADR 0067 决策 3/5）：AUTO 拆单后一个父单对应 N 条柜台报单，
/// 每条 leg 有**自己的** `OrderRef` / `OrderSysID`。`OrderRefMap` 按「父单 → 该父单全部
/// leg 的上下文」存储，撤单时逐 leg 各发一次请求（已终态 leg 跳过）。
///
/// 三个来源 (后写覆盖前写, 只覆盖非空字段):
/// 1. `place_order()` 成功发出一条 leg 后登记: order_ref / exchange_id / instrument_id +
///    当前会话的 front_id/session_id (登录响应给的是本会话值, 方式 B 用);
/// 2. `on_rtn_order()` 收到柜台回报: 按回报的 `OrderRef` 定位到对应 leg, 覆盖其各字段
///    (`order_sys_id` 只有回报才有);
/// 3. 登录日装载从当日委托行的 `orders.ext.legs` 数组重建 (进程重启后): 每个 leg 一条
///    ——已回报过的 leg 恢复方式 A 需要的 order_sys_id / exchange_id / instrument_id;
///    回报未到的 leg 只有 order_ref 或为空 (由 cancel_order 对单条 leg 本地失败并记录).
///    `CancelContext` 自己的 front/session 留 0 —— 那是**撤单方式 B 的三元组**语义（旧会话
///    值不能用于当前会话）；注意它与 `OrderRefMap` 映射键里的会话维度是两件不同的事
///    （#810）：后者的会话坐标**已随委托行持久化**（`orders.ext` 的 front_id / session_id），
///    重建时用来恢复映射键的会话维度。
struct CancelContext {
    std::string order_ref;      ///< CTP OrderRef (按回报原样; 未回报时是下单的 12 位补零值)
    std::string order_sys_id;   ///< CTP OrderSysID (方式 A 定位; 回报到达前为空)
    std::string exchange_id;    ///< CTP ExchangeID (两条定位方式都必填)
    std::string instrument_id;  ///< CTP InstrumentID (撤单请求公共必填)
    int32_t front_id = 0;       ///< CTP FrontID (方式 B; 会话级, 旧会话值不可用于新会话)
    int32_t session_id = 0;     ///< CTP SessionID (方式 B)
};

/// 把本地/柜台给出的 `OrderRef` 归一化为 CTP 的 12 位左补零形态。
///
/// **为什么需要统一实现**（#581）：本地发单用 `std::to_string(order_ref_)` 得到 `"1"`，柜台
/// 回报回传 `OrderRef[13]` 的 `"000000000001"`。凡是拿 `OrderRef` 当键的地方（本文件的
/// `OrderRefMap`、`ReportFilter` 的 leg 去重）都必须把两者折叠成同一个串，否则键永远对不上
/// ——映射查不到会把这笔本地单当外部单、leg 去重会退化成「每条回报都是新的」。
/// 两份实现各写一遍必然漂移（一份补零、一份 `stoll` 重排），因此只保留这一份。
///
/// 非数字 / 空串**原样返回**（外部单的 OrderRef 可能是任意字符串，强制补零会造出假键）。
[[nodiscard]] std::string normalize_order_ref(const std::string& order_ref);

/// order_ref -> dztrader::OrderId 映射表 (设计 §9.3)
///
/// 线程模型: 仅主线程访问, 无锁
/// 生命周期: 进程生命周期内累积, 不清空 (设计 §9.4 RESTART 重传去重)
///
/// order_ref 归一化: 内部统一以 12 位补零格式存储 (与 CTP OrderRef 一致),
/// 调用方传入 "1" 或 "000000000001" 均能匹配, 避免格式不一致导致的查表失败.
///
/// **键必须带会话维度（#810）**：CTP 的 `OrderRef` 唯一性作用域是
/// **(FrontID, SessionID)** —— 同一个 `OrderRef` 在两个会话里是**两笔不同委托**。
/// 只按 `OrderRef` 建键时它们互相覆盖（`unordered_map` 后写赢），后果是重放时新单被
/// `ReportFilter` 当重复重放 `kSkip` **吞掉**（#803 item26 实测 `orders=9` 只落 3 行），
/// 或旧单被认成新 `order_id` 致 `order_sys_id` **错配**（撤单会撤错单）。`MaxOrderRef` 是
/// **按会话**给的（openctp TTS 实测返回 `"1"`），同账户重登 / 两套栈并存都会复用号段，
/// 因此这不是理论风险。
class OrderRefMap {
public:
    /// 会话键：`(front_id, session_id)` 二元组，与 `OrderRef` 一起构成映射键。
    ///
    /// 两维都为 0 是**会话未知**：登录日装载从库里重建的旧单只有这一档可用（会话级字段
    /// 历史行没有），柜台回报里 `FrontID`/`SessionID` 为 0 的早期回报也落这一档。
    struct SessionKey {
        int32_t front_id = 0;
        int32_t session_id = 0;
    };

    /// 「会话未知」档的键值（两维皆 0）。登录日装载从历史行重建、以及没有会话坐标的历史
    /// 登记路径用它；查询时它排在精确档**之后**。命名出来是为了不把 `{0, 0}` 字面量散在
    /// 各处 —— 这个值有语义（未知），不是随手填的默认值。
    /// （用静态成员**函数**而非类内 `static constexpr` 常量：`SessionKey` 带 NSDMI，把它作为
    /// 类内 `constexpr` 成员的初值，GCC 要求该初始化器在类结束前完整可用，会直接编译失败。）
    [[nodiscard]] static SessionKey unknown_session() noexcept { return SessionKey{}; }

    /// 按 `order_ref` 查 dztrader::OrderId, 未找到返回 nullptr（**只查**会话未知档）。
    ///
    /// 生产识别路径一律用带 `SessionKey` 的重载（回报自带会话字段，不带就分辨不出跨会话
    /// 同号）；本重载服务于测试与 `seed_order_ref_for_test` 注入。
    const dztrader::OrderId* find_by_order_ref(const std::string& order_ref) const;

    /// 按 `(会话, order_ref)` 查 dztrader::OrderId；**先精确、后会话未知**。
    ///
    /// 供回报侧使用：回报自带 `FrontID`/`SessionID`，用它们构成精确键才有跨会话分辨力。
    /// 顺序是固定的：精确档永远压过未知档，因此新会话的同号委托不会被重启装载出来的旧条目
    /// 抢走（#810 要消的正是它）；而**旧会话的回放**（盘内重连后 CTP 重放上一会话的委托）在
    /// 历史行（无会话坐标）落未知档时，仍然命中同一个 `order_id`（#553 能力不退化）。
    const dztrader::OrderId* find_by_order_ref(const SessionKey& session,
                                               const std::string& order_ref) const;

    /// 按 `(会话, order_ref)` 登记（精确档）。
    ///
    /// 同一 `OrderRef` 在不同会话下是**两个互不覆盖的条目**（#810）。`session` 为两维皆 0 时
    /// 登记进「会话未知」档（登录日装载的路径：库里的行没有会话坐标）。
    void insert_by_order_ref(const SessionKey& session,
                             const std::string& order_ref,
                             dztrader::OrderId order_id);

    /// 按 `order_ref` 登记进**会话未知**档（等价于传 `unknown_session()`）。
    ///
    /// 唯一的非测试调用方是 `seed_order_ref_for_test`（测试注入口）；生产登记一律带会话。
    void insert_by_order_ref(const std::string& order_ref, dztrader::OrderId order_id);

    /// 按 `(会话, order_ref)` 精确删除；`session` 为两维皆 0 时只删会话未知档。
    ///
    /// 发单失败回滚用它：登记与回滚都发生在同一个 leg 的同一段代码里，会话坐标是已知的。
    /// **不要**退化成「清全部会话」——那会连带删掉对端会话里合法的同名条目（新会话的
    /// `order_ref_` 从 0 起号、`MaxOrderRef` 按会话给，新旧会话撞号是常态），旧委托随后
    /// 在重放时双双 miss 就被判成外部单，正是 #810 要消的错误。
    void erase_by_order_ref(const SessionKey& session, const std::string& order_ref);

    /// 登记 `OrderSysID -> dztrader::OrderId`（柜台分配的委托编号，**跨会话唯一**）。
    ///
    /// 存在的唯一理由：`CThostFtdcTradeField` **没有** `FrontID`/`SessionID` 字段，成交回报
    /// 无法用 `(会话, OrderRef)` 定位。改按会话建键之后，若成交只能靠 `OrderRef` 查，盘内重连
    /// 后「上一会话发出、仍在飞的委托」的成交就查不到自己的 `order_id`（会被当成外部单，
    /// 归属写成 `/external` 且挂到新 id 上）。`OrderSysID` 是交易所侧的唯一编号，与会话无关，
    /// 正是这条路径需要的判据。空串不登记（回报未到时没有编号）。
    void insert_order_sys_id(const std::string& order_sys_id, dztrader::OrderId order_id);

    /// 按 `OrderSysID` 反查 `dztrader::OrderId`；未登记 / 空串返回 nullptr。
    const dztrader::OrderId* find_by_order_sys_id(const std::string& order_sys_id) const;

    /// 跨**全部会话**按 `OrderRef` 反查，仅在该 ref 只对应**唯一一个** `order_id` 时命中。
    ///
    /// 供没有会话字段的回报（成交）使用：`CThostFtdcTradeField` 拿不到 `FrontID`/`SessionID`，
    /// 若只查「会话未知档」就会漏掉本会话精确登记的本地单（成交先于委托回报到达时、
    /// `OrderSysID` 索引也还没建起来），那笔成交会被当成外部单挂到新 `order_id` 上。
    /// 这里退一步用「唯一性」代替会话维度：只有唯一候选时无歧义，**两个会话各有一个不同
    /// `order_id` 时返回 nullptr**（有歧义就不猜，交给 `OrderSysID` 索引与外部单路径）。
    ///
    /// **性能定位（收敛方向已登记，#810）**：本函数是全表扫描（最坏 O(n)，n = 当日委托 ×
    /// 会话数），只出现在两条 miss 路径上——成交回报的 `OrderSysID` 未命中、以及与回报
    /// 会话坐标缺失时的第三级回退。命中路径（`OrderSysID` 索引 / 精确会话键）不进这里，
    /// 因此不在 30μs 核心路径的常驻面（AGENTS §二.7）。若后续实测发现它在高频成交下可观测：
    /// 收敛方向是把「唯一性」做成 O(1) 维护的结构（`ref -> 首个 order_id` + `ref -> 冲突标记`，
    /// 在 `insert_by_order_ref` 时增量维护），而不是继续扫表。
    const dztrader::OrderId* find_by_order_ref_unique(const std::string& order_ref) const;

    /// 按 dztrader::OrderId 查该父单**全部 leg** 的撤单上下文 (登记顺序 = 发单顺序); 未登记返回
    /// nullptr。
    ///
    /// 返回整个 vector 而不是单条：AUTO 拆单后一个父单有 N 条 leg，撤单要对每个未终态
    /// leg 各发一次请求（#583）。空 vector 不会出现 —— 条目只在登记 leg 时创建。
    const std::vector<CancelContext>* find_cancel_contexts(dztrader::OrderId order_id) const;
    /// 按 dztrader::OrderId + `OrderRef` 查**单条 leg** 的撤单上下文; 未找到返回 nullptr。
    ///
    /// `order_ref` 内部归一化为 12 位补零形态后匹配（与 `ref_to_id_` 同口径），调用方传
    /// `"1"` 或 `"000000000001"` 均可。
    const CancelContext* find_cancel_context(dztrader::OrderId order_id,
                                             const std::string& order_ref) const;

    /// C4/#583: 登记**一条 leg** 的撤单上下文 (place_order 每条 leg 发送成功后 /
    /// 登录日装载按 leg 数组重建时 / on_rtn_order 的首条外部单回报时调用, #788).
    ///
    /// 键 = (父单 `order_id`, 归一化 `order_ref`)：同父单可挂 N 条 leg，互不覆盖；
    /// 同一 `order_ref` 重复登记只更新该 leg（重连重发同一 leg 的场景）。
    void insert_cancel_context(dztrader::OrderId order_id, const CancelContext& ctx);
    /// C4/#583: 用柜台回报里的定位字段更新**该 leg** 的 CancelContext (on_rtn_order 调用)。
    ///
    /// 按回报的 `OrderRef` 找到对应 leg；找不到（该 leg 未登记）时 no-op。外部单与本地单同
    /// 路径（#788）：首条回报由 `insert_cancel_context` 登记，后续回报经本函数刷新。
    /// 只覆盖非空串 / 非 0 字段: CTP 早期回报可能缺字段, 空值不得擦掉已登记的有效值.
    void update_cancel_context(dztrader::OrderId order_id, const CancelContext& from_report);

    /// 登记 dztrader::OrderId -> 裸策略 ID (place_order 时记录, 回报回填 strategy_id 用)
    void insert_strategy(dztrader::OrderId order_id, const std::string& strategy_id);
    /// 按 dztrader::OrderId 查策略 ID, 未登记返回 nullptr（外部单首条回报不登记策略；
    /// 登录日装载恢复的行会带 `/external`）。
    const std::string* find_strategy(dztrader::OrderId order_id) const;
    void erase_strategy(dztrader::OrderId order_id);

    /// 登记 dztrader::OrderId -> **调用方传入的**开平标志（#580 父单语义，ADR 0069 Consequences）。
    ///
    /// 为什么需要单独一张表：柜台回报（`to_order_record` / `map_input_order_enums`）只能看到
    /// 那个 leg 的真实开平（`Open` / `CloseYesterday` / ...），而策略侧看到的是**父单**——
    /// 父单的 `position_effect` 必须是用户当初传的 `AUTO`，否则「我下了 AUTO，回报里却写着
    /// 平昨」会让策略以为自己下的是显式平仓（ADR 0067 决策 2 的 payload 语义：字段不变，
    /// 只改语义）。leg 的真实开平留在 td 内部（`orders.ext` 的 leg 数组，由 #583/#581 承载）。
    ///
    /// **只在 `position_effect == AUTO` 时登记**：显式标志的父单与 leg 开平本来就相同，
    /// 多存一份只会让「哪份是真相」产生歧义。
    void insert_parent_effect(dztrader::OrderId order_id, dztrader::PositionEffect effect);
    /// 按 dztrader::OrderId 查调用方传入的开平标志；未登记（显式标志 / 外部单）返回 nullptr。
    const dztrader::PositionEffect* find_parent_effect(dztrader::OrderId order_id) const;
    /// 撤掉父单开平登记（发单失败回滚用，与 insert_parent_effect 对称）。
    void erase_parent_effect(dztrader::OrderId order_id);

    /// 已登记条目数（按 `(会话, OrderRef)` 计）。
    ///
    /// 用途是「映射是否已建过」这类存在性判断（登录日装载只在映射为空时重建），不是业务计数
    /// —— 一个 `OrderRef` 在两会话下各一条就是 2。
    size_t size() const noexcept { return ref_to_id_.size(); }
    void clear() noexcept;

private:
    /// 映射键：`(会话, 归一化 OrderRef)`。
    ///
    /// 用结构化键而不是把三元组拼成一个字符串：拼接要给会话号定宽度、还要选分隔符，一旦
    /// 位数跨位或 `OrderRef` 恰好含分隔符，两笔不同委托就会落到同一个键上（键空间互相污染）。
    struct RefKey {
        int32_t front_id = 0;
        int32_t session_id = 0;
        std::string order_ref;  ///< 已归一化（12 位补零 / 非数字原样）

        friend bool operator==(const RefKey& a, const RefKey& b) noexcept {
            return a.front_id == b.front_id && a.session_id == b.session_id &&
                   a.order_ref == b.order_ref;
        }
    };
    /// boost `hash_combine` 的黄金分割常数（分散低位用的标准值）。
    static constexpr uint64_t kHashCombineMagic = 0x9e3779b97f4a7c15ULL;

    struct RefKeyHash {
        size_t operator()(const RefKey& k) const noexcept {
            // 会话两维先打包成一个 64 位数再取哈希：`std::hash<int32_t>` 在多数实现上是
            // 恒等，直接 `h(f) ^ h(s)` 会让 (f, s) 与 (s, f) 哈希相同（对称换位），
            // 造成不必要的桶碰撞。
            const uint64_t session_bits =
                (static_cast<uint64_t>(static_cast<uint32_t>(k.front_id)) << 32U) |
                static_cast<uint32_t>(k.session_id);
            const size_t h = std::hash<uint64_t>{}(session_bits);
            const size_t r = std::hash<std::string>{}(k.order_ref);
            return h ^ (r + kHashCombineMagic + (h << 6U) + (h >> 2U));
        }
    };

    /// `(会话, 归一化 OrderRef)` -> dztrader::OrderId。**同一 `OrderRef` 在不同会话下是不同条目**
    /// （#810）。会话两维都为 0 的条目是「会话未知」档，只在精确档未命中时被查
    /// （`resolve_by_order_ref` 是这条顺序的唯一实现）。
    std::unordered_map<RefKey, dztrader::OrderId, RefKeyHash> ref_to_id_;

    /// `OrderSysID` -> dztrader::OrderId，供没有会话字段的成交回报定位（见
    /// `insert_order_sys_id`）。
    ///
    /// 生命周期与 `ref_to_id_` 一致：进程内累积、只在 `clear()` 时清空。发单失败回滚**不碰**
    /// 它——回滚的 leg 从未被柜台受理，也就没有 `OrderSysID` 可登。
    std::unordered_map<std::string, dztrader::OrderId> sys_id_to_id_;

    /// 解析顺序的唯一实现：精确 → 会话未知 → 未命中。
    const dztrader::OrderId* resolve_by_order_ref(const SessionKey& session,
                                                  const std::string& order_ref) const;

    /// C4/#583: dztrader::OrderId -> 该父单**全部 leg** 的 CancelContext (按登记顺序).
    /// 父单一槽装不下 N 条 leg: 单槽版本下 AUTO 拆 3 leg 只留得下最后一笔的定位,
    /// 撤单只能撤 1 个 leg（#583 修的就是它）。
    std::unordered_map<dztrader::OrderId, std::vector<CancelContext>> id_to_ctx_;
    /// dztrader::OrderId -> 裸策略 ID (回报回填 strategy_id; 未登记时无条目)
    std::unordered_map<dztrader::OrderId, std::string> id_to_strategy_;
    /// dztrader::OrderId -> 调用方传入的开平标志（仅 AUTO 时登记，见 insert_parent_effect）
    std::unordered_map<dztrader::OrderId, dztrader::PositionEffect> id_to_parent_effect_;
};

/// OnRspError 路由结果 (ADR 0055 / #457): 通用错误按在途查询的 nRequestID 归位。
enum class QueryErrorTarget : uint8_t {
    None = 0,
    Instrument,
    Position,
    TradingAccount,
    TransferSerial,     ///< 运行期转账流水查询 (#933): 失败非致命, 走通道退避/耗尽语义
    Settlement,         ///< 结算单查询 (#739): 失败非致命, 处理完照常推进登录收尾
    SettlementConfirm,  ///< 结算单确认 (#790): 柜台经错误响应拒绝时保留错误码, 走结算失败出口
};

/// 按 request_id 匹配在途查询的 request id 表。生产环境 request id 从 1 递增,
/// 0 视为无效 (测试 / 未登录会话默认值), 不参与匹配; 未匹配返回 None。
/// @param runtime_account_request_id 运行期资金刷新的在途 id (与登录链共用
///        `TradingAccount` 目标, 调用方再按 id 区分登录 / 运行期)
/// @param settlement_request_id 登录收尾结算单查询的在途 id (#739)
/// @param settlement_confirm_request_id 登录链结算单确认的在途 id (#790; 该请求不是查询,
///        但柜台也可能经 `OnRspError` 拒绝它 —— 不归位就会被误报成超时)
/// @param runtime_transfer_serial_request_id 运行期转账流水查询的在途 id (#933)
QueryErrorTarget route_query_error(int request_id,
                                   int instrument_request_id,
                                   int position_request_id,
                                   int account_request_id,
                                   int runtime_account_request_id = 0,
                                   int settlement_request_id = 0,
                                   int settlement_confirm_request_id = 0,
                                   int runtime_transfer_serial_request_id = 0) noexcept;

/// 结算单确认响应的接受判据 (#790, 契约 td-status §2.2/§2.5)。
///
/// 结算单确认是「每交易日一次」的**幂等**操作: 判据不能用请求号 —— 超时重发会换号, 失败出口
/// 会把在途号清零, 迟到响应必然对不上 (实测柜台成功响应晚于 60 秒看门狗 75–199 秒才到)。
/// 正确判据 = **会话代际 + 同一会话交易日**, 且状态仍在等待它 (`Confirming`)。
enum class SettlementConfirmResponseVerdict : uint8_t {
    Accept = 0,       ///< 接受: 按响应内容收口 (成功推进登录链 / 柜台拒绝停在失败态)
    StaleGeneration,  ///< 会话代际不符: 断线重连后旧会话的迟到响应, 丢弃
    NotWaiting,       ///< 已不在确认段: 已收口 / 已转失败态 / 已带标记继续登录, 丢弃
    OtherTradingDay,  ///< 响应自带交易日 ≠ 会话交易日 (可能是跨日残留的旧响应)。调用方
                      ///< **当前按 WARN + 接受处理**: CTP `ConfirmDate` 语义未经实机确认
                      ///< (夜盘会话交易日与自然日可能不同), 严格丢弃会把正常夜盘登录误判成
                      ///< 「未确认」; 判据保留以便实机留证后收紧 (#790 AC14 ⏳)
};

/// 判定结算确认响应是否接受 (纯函数, 便于逐条断言)。
///
/// 判定顺序: 会话代际 → 是否仍在等待 → 会话交易日。交易日只在**双方都非空**时比较:
/// 柜台拒绝响应可能不带 `settlement_info_confirm` (无交易日可读), 此时不能因此把唯一一条
/// 拒绝响应丢掉 —— 那会把「柜台明确拒绝」误报成超时, 正是本票要消灭的形态。
/// 会话交易日不符返回 `OtherTradingDay`; 调用方目前只记 WARN 并接受 (字段语义待实机确认,
/// 见该枚举值注释), 因此真正拒收的只有前两种判定。
/// @param same_generation 响应到达时的 `generation_` 是否等于发送时快照
/// @param state 当前状态机状态 (只有 `Confirming` 才在等待结算确认响应)
/// @param response_trading_day 响应自带的确认日期 (`CThostFtdcSettlementInfoConfirmField::
///   ConfirmDate`, 8 位 "YYYYMMDD"; 空串 = 响应无实体, 无法自证)。
///   该结构**没有** TradingDay 字段(6.7.13 头文件核实), ConfirmDate 是唯一能自证交易日的字段。
/// @param session_trading_day 会话交易日 (登录响应确定, `TdStatus::date`; 空串 = 会话交易日未建立)
SettlementConfirmResponseVerdict judge_settlement_confirm_response(
    bool same_generation,
    TdState state,
    std::string_view response_trading_day,
    std::string_view session_trading_day) noexcept;

/// 上述判定值的稳定字符串 (小写下划线; 与枚举名解耦, 便于日志检索)。
const char* settlement_confirm_response_reason(SettlementConfirmResponseVerdict verdict) noexcept;

/// order_ref 同步公式 (设计 §9.4): new = max(current+1, ctp_max+1)
/// 解决重连后 CTP 端 MaxOrderRef 大于本地计数器的问题.
int64_t sync_order_ref(int64_t current_ref, int64_t ctp_max) noexcept;

/// 解析 CTP MaxOrderRef 字符串为 int64. 非数字/空返回 0.
int64_t parse_max_order_ref(const char* max_order_ref) noexcept;

/// 持续异常告警的**通知**限频判定 (未知枚举 / 外部单「只在登录重放出现」共用).
/// 这类异常可能每条回报都带: 逐条通知会刷爆前端通知环, 间隔内只计数与记日志.
/// @param now_s 当前单调时钟秒
/// @param last_report_s 上次上报时刻 (<=0 = 尚未上报过)
/// @param interval_s 最小间隔秒
/// @return true = 本次应当通知
bool alert_report_due(int64_t now_s, int64_t last_report_s, int64_t interval_s) noexcept;

/// 外部单「只在登录重放中出现」告警判据 (ADR 0049：私有流投资者级假设的运行期可观测性).
///
/// 该假设（同账号其他终端的单也实时推给本会话）无一手明文. 若柜台实际按**会话**推送,
/// 外部单只会在登录重放里出现, 持仓偏差持续到下次登录; 本判据把「假设失效」变成可观测事件.
///
/// 判据 = 记录来自登录重放, 且其柜台时间不晚于本会话最后一条**实时**回报的柜台时间:
/// 后者证明那一刻本会话已在接收实时流, 按投资者级假设该记录本应实时到达并落库
/// (落库后在重放过滤器里命中基准被吞, 走不到本判定) —— 走到这里即假设可能失效,
/// 或实时流出现缺口 (两者都值得告警).
/// 保守性 (有意): 柜台时间晚于最后实时回报的记录无法判定——它可能是断线窗口内别的终端
/// 下的单, 只能靠重放补发; 进程重启后基准为 0, 同样不告警. 因此本告警只会**漏报**, 不误报.
/// @param in_replay 该记录是否来自登录重放 (实时流记录恒 false)
/// @param record_epoch_s 记录柜台时间 (交易日 × 86400 + HH:MM:SS 秒; <=0 = 未知)
/// @param last_live_epoch_s 本会话最后一条实时回报的柜台时间 (<=0 = 尚未观测)
bool replay_external_only_alarm(bool in_replay,
                                int64_t record_epoch_s,
                                int64_t last_live_epoch_s) noexcept;

/// 登录响应的会话交易日是否可用 (纯判定便于断言).
///
/// 会话交易日是本会话全部业务数据的时间锚 (GLOSSARY「会话交易日」): 订单/成交/持仓/资金
/// 的 date、ACCOUNT_STATUS 帧的 date、回报交易日校验都取它。它缺失时若继续登录, 数据会盖上
/// 无效日期、日切感知 (status 帧 date 变化) 失真 —— 与 md 的 LoginParseError 同口径:
/// 判为登录失败, 不进 LoggedIn。
/// @param days_since_epoch OnTdRspUserLoginField::days_since_epoch (SPI 线程解析结果)
/// @return true = 有效交易日 (正数 dztrader::Date); false = 解析失败或哨兵,
/// 调用方应按登录失败处置。
///   注意排除的不只是 INT32_MIN 哨兵: 0 (dztrader::Date::INVALID.days_since_epoch(), 与 "19700101"
///   的解析结果重合) 与全部负数同样判不可用, 因此实现是 `> 0` 而非仅比哨兵。
bool trading_day_usable(int32_t days_since_epoch) noexcept;

/// 登录失败通知正文 (纯构造便于断言, #407 / #495 / #808).
///
/// 为什么需要场景说明而不是直接转发状态机的通用文案: 登录失败停在 `LoginFailed`
/// (5/10「登录失败」, ADR 0059 决策 1) —— 界面本身已显示异常, 但只说「交易登录失败」
/// 等于让用户拿不到任何可用信息; 本进程不在同一登录链内重发登录 (#406)。所以通知必须自己
/// 说清「发生了什么」。
///
/// 正文给出「发生了什么 + 会怎样 + 下一步」(#808): 通用失败态的会怎样 = 「本次登录不再重试,
/// 下一个登录时刻将自动登出重登」——#791 起恢复由自动登录排程在下一个登录时刻执行, 不再要求
/// 用户手动登出重登; 只有柜台锁号三码命中时排程被进程级标记拦下, 改说「已停止自动重试,
/// 需人工检查配置」(lockout=true)。
/// @param code 段内原因码 (决定前缀措辞: LoginTimeout → 「交易登录超时」, 其余
///   「交易登录失败」)。措辞与 auth_failed_message 同构: 同一失败态, 只区分「谁没响应」。
/// @param reason 失败场景的中文说明 (如「交易日无效（原始值 "00000000"）」)。
///   柜台拒绝时传 CTP `ErrorMsg` 原文, 错误码走 `last_error.error_id`.
/// @param lockout true = 本次失败命中柜台锁号三码 (调用方用 `td_is_login_lockout_error(error_id)`
///   判定); false = 通用失败态。它只切换「会怎样」的措辞, 不改变前缀与原因。
/// @return 形如「交易登录失败（交易日无效（原始值 "00000000"）），本次登录不再重试，
///   下一个登录时刻将自动登出重登」; 锁号命中时「会怎样」换成「已停止自动重试，需人工检查配置」
std::string login_failed_message(TdFailureCode code, const std::string& reason, bool lockout);

/// 连接超时通知正文 (纯构造便于断言, #495).
///
/// 连接超时是唯一**不进失败态**的失败 (ADR 0059 决策 7): 账户回到未登录 (`Idle`),
/// 因此「会怎样 + 下一步」与链内失败不同 —— 它没有停在失败阶段, 用户可以直接再发起登录,
/// 不必等下一个登录时刻的自动恢复。正文不得套用链内失败的「本次登录不再重试,
/// 下一个登录时刻将自动登出重登」, 那是失败态的后果。
/// @param reason 失败场景的中文说明 (当前固定为「30 秒内未连接上前置」)
/// @return 形如「交易连接超时（30 秒内未连接上前置），账户保持在未登录，可直接重新登录」;
///   reason 为空时不产出残缺括号
std::string connect_timeout_message(const std::string& reason);

/// 认证失败通知正文 (纯构造便于断言, #489 并入 #494).
///
/// 与 login_failed_message 同一口径「发生了什么 + 会怎样 + 下一步」, 但**后果不同**:
/// 认证失败停在 3/10「认证失败」(ADR 0059 决策 1), 那是失败态而非正常中间态 —— 界面本身
/// 已经显示异常, 所以正文只需说清「柜台给了什么 + 恢复方式」, 不必再解释「看起来像正常」。
/// 恢复方式与登录失败同口径 (#808): 通用失败态在下一个登录时刻自动登出重登; 锁号三码命中
/// 则已停止自动重试。
///
/// @param code 段内原因码 (决定前缀措辞: AuthTimeout → 「认证超时」, 否则「认证失败」)
/// @param reason 失败场景的中文说明 (柜台拒绝时是 CTP `ErrorMsg` 原文, 如「CTP:用户认证失败」;
///   超时是「10 秒内未收到柜台的认证响应」)
/// @param lockout true = 命中柜台锁号三码 (认证失败侧是 4060「认证失败次数过多 IP 进禁止列表」);
///   语义与 login_failed_message 的同名参数一致
/// @return 形如「认证失败（CTP:用户认证失败），本次登录不再重试，下一个登录时刻将自动登出重登」;
///   reason 为空时不产出残缺括号
std::string auth_failed_message(TdFailureCode code, const std::string& reason, bool lockout);

// ============================================================================
// 登录链后段失败的通知正文 (结算确认 / 合约加载, #488)
// ============================================================================
// 与 login_failed_message 同一问题形态, 但两票的落点不同:
// - #488 先解决「失败无痕」(通知出口统一, 五个调用点不再丢弃状态机返回值);
// - #496 再解决「位置说谎」——状态机停在各自失败态 (7/10「结算单确认失败」/
//   8/10「合约加载失败」, ADR 0059 决策 1), 不再回退到 `LoggedIn` 这个正常中间态。
//
// 因此正文不再需要解释「界面看起来像正常」(界面上现在显示的就是失败态), 只需
// 「发生了什么 + 会怎样 + 下一步」; 后果同链内失败 = 本次登录不再重试, 下一个登录时刻由
// 排程自动「先登出、再登录」(#791 / #808)。

/// 结算单确认的响应看门狗时长 (#488; #790 起为**单次尝试**的看门狗).
///
/// 柜台不回 `OnRspSettlementInfoConfirm` 时状态机会停在 `Confirming` (7/10); 本进程不自动
/// 重试登录链, 但有本看门狗收口 (超时后重发一次, 见 kSettlementConfirmMaxAttempts)。
/// 取值依据: 实测同一丢包前置上该响应耗时 13.5 s / 4.3 s (2026-11-26 诊断), 取 60 s 留 4.4 倍
/// 余量; 但 2026-12-11 现场实测有 75–199 秒的迟到成功响应 —— 单看门狗必然误判, 因此超时后
/// 重发一次 (重发同样接受同一会话代际 + 同一会话交易日的成功响应, #790)。
inline constexpr std::chrono::seconds kSettlementConfirmTimeout{60};

/// 结算单确认的最大尝试次数 (#790): 首次 + 超时后重发一次。两次尝试均无响应才继续登录,
/// 并在状态帧上置「结算单未确认」标记 (不再把超时当失败态)。
inline constexpr int kSettlementConfirmMaxAttempts = 2;

/// 结算单确认失败的通知正文 (纯构造便于断言, #488 / #496 / #790).
///
/// #790 起本出口只剩**柜台明确拒绝 / 发送被拒**一条路径 (均归 `settlement_rejected`):
/// 看门狗超时不再进失败态 (先重发一次, 两次皆无响应则继续登录并置 `settlement_unconfirmed`
/// 标记), 因此不再有 `settlement_timeout` 文案分支。
/// @param reason 失败场景的中文说明 (如「柜台拒绝，错误码 3：CTP:结算单确认失败」/
///   「发送结算单确认请求失败（返回码 -1）」)
/// @param lockout true = `last_error.error_id` 命中柜台锁号三码 (#808)。后段失败本不该带锁号,
///   但进程级标记按**五个失败态**的 `last_error.error_id` 观察 (#791 `TdLoginLockout`),
///   所以三个后段出口也收该参数: 两处判据同源, 才不会出现「标记已停自动恢复、文案却承诺
///   下一个登录时刻自动恢复」的不一致
/// @return 形如「结算单确认失败（<原因>），本次登录不再重试，下一个登录时刻将自动登出重登」;
///   锁号命中时「会怎样」换成「已停止自动重试，需人工检查配置」; reason 为空时不产出残缺括号
std::string settlement_confirm_failed_message(const std::string& reason, bool lockout);

/// 合约加载失败的通知正文 (纯构造便于断言, #488 / #496).
/// @param code 段内原因码 (instruments_rejected / instruments_timeout; 决定前缀措辞)
/// @param reason 失败场景的中文说明 (如「柜台拒绝，错误码 3：CTP:未到合约加载时段」/
///   「查询 300 秒未收到最后一批响应」)
/// @param lockout 语义同 settlement_confirm_failed_message (#808)
/// @return 形如「合约加载失败（<原因>），本次登录不再重试，下一个登录时刻将自动登出重登」;
///   锁号命中时「会怎样」换成「已停止自动重试，需人工检查配置」; reason 为空时不产出残缺括号
std::string instruments_load_failed_message(TdFailureCode code,
                                            const std::string& reason,
                                            bool lockout);

// ============================================================================
// 基准持仓查询的有限重试策略 (ADR 0049 决策 3)
// ============================================================================
// 持仓基准是登录成功的前置 (没有基准就没有账): 单次查询失败先按本策略重试,
// 预算用尽即判本次登录失败 —— 停在当前进度、不转 Ready; 本次登录不再重试, 下一个登录时刻
// 由排程自动「先登出、再登录」(#791)。
// 只在登录 / 重连链上生效, 与已删除的周期查询/补查链无关.

/// 基准持仓查询最多重试次数 (首次尝试之外; 总尝试次数 = 1 + 本值).
inline constexpr int kPositionQueryMaxRetries = 3;

/// 基准持仓查询重试间隔 (ADR 0049 决策 3: 3 秒; 沿用旧版 DzTrader3 的节奏, 见 #413).
inline constexpr std::chrono::milliseconds kPositionQueryRetryInterval{3000};

/// 基准持仓查询的响应看门狗时长 (#790; 登录阶段 5 分钟, 与资金查询看门狗同量级).
///
/// 查询只在登录收尾链发起 (不存在 Ready 阶段的持仓查询), 5 分钟兜底柜台不回的情况。
/// 超时按单次尝试失败处理, 计入重试预算; 预算用尽才转 `PositionQueryFailed`。
inline constexpr std::chrono::minutes kPositionQueryTimeout{5};

/// 持仓明细查询看门狗时长（ADR 0092 Amend）：明细是**非致命**的逐笔批次增强，
/// 失败只是回退聚合批次，不阻塞登录；取 10s 与结算单/资金刷新同一量级。
inline constexpr std::chrono::seconds kPositionDetailQueryTimeout{10};

// ============================================================================
// 登录收尾：结算单查询预算 (#739)
// ============================================================================

/// 结算单查询看门狗时长 (#739)。结算单正文量级为几 KB, 柜台正常秒级返回; 取 10s 与
/// 运行期资金刷新同一量级。超时按**非致命失败**处理并照常推进登录收尾到 Ready.
inline constexpr std::chrono::seconds kSettlementQueryTimeout{10};

/// 结算单查询 `-3`（流控）重试次数上限 (#739)。
///
/// 与合约查询同形态（1.5s 后重发）但预算更小: 结算单归档不阻塞交易, 丢一份只是少一条
/// 归档, 重试太多只会拖慢登录收尾（该段还有 10s 看门狗封顶）。
inline constexpr int kSettlementQueryMaxFlowControlRetries = 2;

/// 基准持仓查询本次失败后是否还应再重试一次.
/// @param retries_done 已重试次数 (0 = 首次尝试刚失败, 尚未重试过)
/// @return true = 还可用剩余重试预算; false = 预算已用尽, 调用方应判登录失败
bool position_query_retry_allowed(int retries_done) noexcept;

/// 基准持仓查询重试耗尽的通知正文 (纯构造便于断言).
///
/// 口径同 login_failed_message: 「发生了什么 + 会怎样 + 下一步」; 后果 = 本次登录不再重试,
/// 下一个登录时刻由排程自动「先登出、再登录」(#791 / #808), 不再要求用户手动处理。
/// #790 起该失败不再是「停在加载合约那一格」的静默降级 —— 状态机停在 `PositionQueryFailed`
/// 并写 `last_error`, 卡片由后者显示原因, 本通知只负责第一时间弹出。
/// @param code 失败原因码 (决定前缀措辞: PositionTimeout → 「持仓查询超时」, 否则
///   「持仓查询失败」)
/// @param reason 失败场景的中文说明 (柜台原文 / 超时时长 / 「柜台未返回错误信息」等;
///   为空时不产出残缺括号)
/// @param lockout 语义同 settlement_confirm_failed_message (#808)
/// @return 形如「持仓查询失败（柜台返回错误，错误码 3：…），本次登录不再重试，
///   下一个登录时刻将自动登出重登」; 锁号命中时「会怎样」换成「已停止自动重试，需人工检查配置」
std::string position_query_failed_message(TdFailureCode code,
                                          const std::string& reason,
                                          bool lockout);

// ============================================================================
// 结算单原文拼接 (#739, 契约 td-data-sync §4 / td-status §2.2)
// ============================================================================
// CTP 的 `OnRspQrySettlementInfo` 把结算单正文按 `Content` **分片**返回, 最后一片
// `bIsLast = true`。每个分片是正文的一段(按字节切, 可能切在 GBK 多字节字符中间),
// 因此逐片不做任何 trim / 转码, 只在收齐后按 `SequenceNo` **稳定排序**再逐字节拼接:
// 柜台正常按序号递增回调, 但协议不承诺到达顺序, 不排序会得到乱序文本
// (ctp-6713-api 技能 patterns.md §8)。序号相同 / 缺失 0 的分片保持到达顺序。
// 等全部拼完才做一次 GBK→UTF-8 转换 —— 逐片转码会在分片边界把多字节字符切成替换符。
// 抽出纯逻辑的理由同本文件其余纯函数: 会话级用例要驱动完整登录链才能验一次拼接, 而
// 「多片顺序 / 空片 / 零分片」本身是纯逻辑, 两处各写一遍必然漂移。

/// 柜台结算单正文分片 → 完整原文（纯字节拼接，不做转码）。
/// @param fragments 已按最终顺序排列的分片（原始字节，通常是 GBK）；空串项不引入任何字符
/// @return 拼接后的完整原文; 无任何非空分片时返回空串
[[nodiscard]] std::string concat_settlement_fragments(const std::vector<std::string>& fragments);

/// 结算单分片累积器: SPI 回调逐片喂入, `bIsLast` 时取完整原文 (#739)。
///
/// 与会话成员分离的纯对象: 不依赖 CTP / 时间 / IO, 单测可直接验证「多片 / 单片 / 空内容」。
/// `text()` 按柜台 `SequenceNo` 稳定排序（同序号保持到达顺序），见上方说明。
class SettlementStatementAccumulator {
public:
    /// 追加一片正文 (空片忽略, 不计入分片数)。
    /// @param sequence_no 柜台 `CThostFtdcSettlementInfoField::SequenceNo`（分片序号；0 = 未知）
    /// @param fragment 原始字节分片（GBK，不做转码）
    void add(int sequence_no, std::string_view fragment);
    /// 已收到的非空分片数 (落 `settlement_statements.ext.fragments` 供诊断)。
    [[nodiscard]] std::size_t fragment_count() const noexcept { return fragments_.size(); }
    /// 按 `SequenceNo` 稳定排序后拼接完整原文 (不修改累积器; 重复调用返回同一结果)。
    [[nodiscard]] std::string text() const;
    /// 是否一个非空分片都没收到 (零分片 = 柜台没给正文, 不落库)。
    [[nodiscard]] bool empty() const noexcept { return fragments_.empty(); }
    /// 清空 (下一次查询 / 重连前调用)。
    void clear() noexcept { fragments_.clear(); }

private:
    struct Fragment {
        int sequence_no = 0;  ///< 柜台分片序号 (0 = 未知)
        std::string content;  ///< 原始字节分片
    };

    std::vector<Fragment> fragments_;
};

// ============================================================================
// 账户维度通知（ADR 0080 决策 3/5/6、ADR 0056 决策 3/4）
// ============================================================================
// 登录成功 / 登出成功 / 合约查询条数三类 INFO 首次接进消息中心。文案与判据抽成纯函数，
// 理由同上面的失败文案：会话级用例要驱动完整登录链才能断言一条字符串，而「文案里到底写了
// 什么账户名、多少个合约、是否该 toast」本身是纯逻辑——两处各写一遍必然漂移。

/// 账户**展示名**（ADR 0056 决策 3/4）：`account_name` trim 后非空 → 用它；空 → 回落
/// `account_id`。
///
/// 配置层存原值、不做写入时规范化（ADR 0056 决策 3），因此 trim 在**读取时**做；空名
/// （未设置 / 只有空白）回落 `account_id`，与配置唯一性比较键 `effective_account_name_key`
/// 的回落口径一致。
///
/// @param account_id 账户 ID（非空；调用方已校验）
/// @param account_name 配置里的 `account_name` 原值（未 trim；可空）
/// @return 可用于通知正文的展示名（非空：`account_id` 非空时保证有值）
[[nodiscard]] std::string account_display_name(const std::string& account_id,
                                               const std::string& account_name);

/// 登录成功的 UI 通知正文（ADR 0080 决策 5）。
///
/// **与「交易就绪」合并为一条**：登录链收尾（持仓/资金查询 → flush → Ready）完成时不再
/// 单独发「交易就绪」——每次登录两条高度重复的记录只是刷屏（ADR 0080 决策 5）。
///
/// @param display_name 展示名（`account_display_name` 的返回值）
/// @return 固定文案「账户 {展示名} 登录成功」
[[nodiscard]] std::string account_login_success_message(const std::string& display_name);

/// 用户主动登出的 UI 通知正文（ADR 0080 决策 5）。
///
/// 只在**用户登出**路径发送；进程关闭 / 析构清理不发（那不是用户操作，见
/// `AccountSession::disconnect` 的 `notify_user` 参数）。
///
/// @param display_name 展示名（`account_display_name` 的返回值）
/// @return 固定文案「账户 {展示名} 已登出」
[[nodiscard]] std::string account_logout_message(const std::string& display_name);

/// 合约查询收口的 UI 通知正文（ADR 0080 决策 6；推送门控见 Amend (#792)）。
///
/// **不承诺「已写入」**：`sync_instruments` 默认 false 时只查不落库（ADR 0071 决策 5），
/// 说「已写入」是假话；文案只报查询到的条数。
///
/// **推送门控**（#792）：仅在该账户勾选「写入合约字典」（`sync_instruments == true`）时才会
/// 被推送——默认关闭的账户不产生这条无信息量通知；文案本身不因门控变化。
///
/// @param display_name 展示名（`account_display_name` 的返回值）
/// @param count 本轮装载到的合约条数（`instrument_exchange_map_.size()`；0 也照报）
/// @return 固定文案「账户 {展示名} 查询到 {N} 个合约」
[[nodiscard]] std::string instruments_queried_message(const std::string& display_name,
                                                      std::size_t count);

/// 失败原因文案（改密 / 出入金共用）：`error_msg` 非空用原文，否则「错误码 {error_id}」。
/// 唯一实现——两条业务线的失败兜底规则必须一致，不得各自复制一份。
[[nodiscard]] std::string result_failure_reason(const std::string& error_msg, int error_id);

// ============================================================================
// 修改密码结果通知（契约 td-account-ops「修改密码」/ #931）
// ============================================================================
// 每次改密结果（成功 / 失败）都发一条 `NOTIFY_UI`（消息中心，`popup=false`），正文的
// 构造放纯函数：会话与 `TdApi` 两条路径（会话内 OnRsp 收口 / 本地无会话或未就绪/发送
// 失败）必须逐字一致。

/// 改密失败通知正文：`交易账户 {展示名} {交易登录密码|资金密码}修改失败：{reason}`。
/// @param password_type "U"=交易登录密码；"A"=资金密码（其它值按资金密码标签兜底不参与）
[[nodiscard]] std::string password_update_failed_message(const std::string& display_name,
                                                         std::string_view password_type,
                                                         const std::string& reason);

/// 交易登录密码（U）修改成功通知正文。
[[nodiscard]] std::string user_password_update_success_message(const std::string& display_name);

/// 资金密码（A）修改成功通知正文。
[[nodiscard]] std::string trading_password_update_success_message(const std::string& display_name);

/// 登录密码（U）已修改但本地配置未保存的 ERROR 通知正文。
[[nodiscard]] std::string password_config_save_failed_message(const std::string& display_name);

// ============================================================================
// 出入金结果通知（契约 td-account-ops「出入金」/ #932）
// ============================================================================
// 每次最终结果恰好一条 `NOTIFY_UI`（消息中心，`popup=false`），正文构造放纯函数：会话内
// 各回调收口与 `TdApi` 本地失败路径必须逐字一致；失败原因兜底共用 `result_failure_reason`。

/// 出入金方向中文标签：`"202001"`→入金、`"202002"`→出金，其它→转账。
[[nodiscard]] const char* transfer_direction_label(std::string_view trade_code) noexcept;

/// 出入金失败通知正文：`交易账户 {展示名} {入金|出金|转账} {amount:.2f} 元失败：{reason}`。
[[nodiscard]] std::string transfer_failed_message(const std::string& display_name,
                                                  std::string_view trade_code,
                                                  double amount,
                                                  const std::string& reason);

/// 出入金成功通知正文：`交易账户 {展示名} {入金|出金|转账} {amount:.2f} 元成功`。
[[nodiscard]] std::string transfer_success_message(const std::string& display_name,
                                                   std::string_view trade_code,
                                                   double amount);

/// 出入金被冲正通知正文：`交易账户 {展示名} {入金|出金|转账} {amount:.2f} 元已被冲正`。
[[nodiscard]] std::string transfer_reversed_message(const std::string& display_name,
                                                    std::string_view trade_code,
                                                    double amount);

// ============================================================================
// 银行发起 / 冲正事件通知（契约 td-account-ops「银行发起与冲正回调（#936 / ADR 0088 决策 4）」）
// ============================================================================
// 这 10 个回调只作外部资金变化事件源，每个事件恰好一条 `NOTIFY_UI`（消息中心，
// `popup=false`）。方向由回调名决定（调用方传 `transfer_direction_label` 认可的
// 业务码），不以回报字段 `TradeCode` 决定展示方向；失败原因兜底共用
// `result_failure_reason`。

/// 银行发起成功通知正文：`交易账户 {展示名} 银行发起{方向} {amount:.2f} 元成功`。
/// @param trade_code "202001"=入金 → "银行发起入金"；"202002"=出金 → "银行发起出金"
[[nodiscard]] std::string bank_transfer_initiated_message(const std::string& display_name,
                                                          std::string_view trade_code,
                                                          double amount);

/// 银行发起失败通知正文：`交易账户 {展示名} 银行发起{方向} {amount:.2f} 元失败：{reason}`。
[[nodiscard]] std::string bank_transfer_initiated_failed_message(const std::string& display_name,
                                                                 std::string_view trade_code,
                                                                 double amount,
                                                                 const std::string& reason);

/// 银行发起已被冲正通知正文：
/// `交易账户 {展示名} 银行发起{方向} {amount:.2f} 元已被冲正`。
[[nodiscard]] std::string bank_transfer_initiated_reversed_message(const std::string& display_name,
                                                                   std::string_view trade_code,
                                                                   double amount);

/// 冲正结果失败通知正文：`交易账户 {展示名} {入金|出金|转账} {amount:.2f} 元冲正失败：{reason}`。
[[nodiscard]] std::string transfer_repeal_failed_message(const std::string& display_name,
                                                         std::string_view trade_code,
                                                         double amount,
                                                         const std::string& reason);

/// 手工冲正错误通知正文：
/// - 有金额：`交易账户 {展示名} {方向} {amount:.2f} 元手工冲正失败：{reason}`
/// - 无金额：`交易账户 {展示名} {方向} 手工冲正失败：{reason}`
/// @param amount nullopt = 错误回报未携带 `ReqRepeal`（无金额可展示）
[[nodiscard]] std::string transfer_manual_repeal_failed_message(const std::string& display_name,
                                                                std::string_view trade_code,
                                                                std::optional<double> amount,
                                                                const std::string& reason);

/// 改密失败原因脱敏（契约 td-account-ops 安全约束 / #931）：把 `msg` 中出现的本次请求
/// `old_password` / `new_password` 原文子串替换为 `"******"`，仅用于改密失败 RSP 的
/// `error_msg` 与失败通知正文（防止柜台 `ErrorMsg` 回显密码）。
///
/// 边界：空 secret 不参与替换；同一位置同时命中两 secret 时优先更长的那个；替换结果不再
/// 递归扫描（secret 为 `"******"` 或含 `*` 时不会死循环）；无命中原样返回。
[[nodiscard]] std::string redact_password_update_secrets(std::string_view msg,
                                                         std::string_view old_password,
                                                         std::string_view new_password);

/// 出入金失败原因脱敏（契约 td-account-ops 安全约束 / #932）：把 `msg` 中出现的本次请求
/// `bank_password` / `future_password` 原文子串替换为 `"******"`，用于写入 RSP/RTN 的
/// `error_msg`、失败通知正文与日志（防止柜台 `ErrorMsg` 回显密码）。
///
/// 与 `redact_password_update_secrets` 共用同一算法（空 secret 不参与、同位置取更长者、
/// 掩码不参与后续匹配）。[#932 R1]
[[nodiscard]] std::string redact_transfer_secrets(std::string_view msg,
                                                  std::string_view bank_password,
                                                  std::string_view future_password);

/// 柜台/交易所下单拒单的通知正文（ADR 0093 决策 2 / 契约 notify-ui 表 B）。
///
/// 纯 prose（不得含 ` | ` 日志形态），以 `下单被拒：` 开头，依次带账户展示名、可得的
/// 合约与订单引用（空串表示该字段不可得——如 `input_order` 缺失——不填占位）与 CTP 原始
/// `错误码 {ErrorID}：{ErrorMsg}`；不做错误码分类或中文转译。
///
/// @param display_name 账户展示名（调用方经 `account_display_name` 计算；空回落账户 ID）
/// @param instrument_id 合约（空串 = 不可得）
/// @param order_ref 订单引用（空串 = 不可得）
/// @param error_id CTP ErrorID（调用方只在 `rsp_info` 存在且 `ErrorID != 0` 时调用）
/// @param error_msg 已从 GBK 解码的 UTF-8 错误原因原文（可为空）
[[nodiscard]] std::string order_rejected_message(std::string_view display_name,
                                                 std::string_view instrument_id,
                                                 std::string_view order_ref,
                                                 int error_id,
                                                 std::string_view error_msg);

/// 下单失败（本地拒单 / 发送失败 / 风控拦截 / 无会话）的通知正文（ADR 0098 决策 3/4；
/// #1310）。
///
/// 纯 prose（不得含 ` | ` 日志形态），固定顺序：`下单失败：账户 {展示名}` → 仅当
/// `account_id` 非空且与展示名不同时追加 `（{account_id}）` → ` 合约 {合约}`（非空时）→
/// ` 订单号 {订单号}`（非 0 时）→ ` 订单引用 {引用}`（非空时）→ `：{原因}`（全角冒号）。
/// 展示名与账户 ID 相同（未配置展示名时回落）不重复括注。
///
/// @param display_name 账户展示名（调用方经 `account_display_name` 计算）
/// @param account_id 账户 ID（空或与展示名相同时不括注）
/// @param instrument_id 合约（空串省略）
/// @param order_id 订单号（0 省略）
/// @param order_ref 订单引用（空串省略）
/// @param reason 失败原因 / 错误码原文（调用方拼装，已含中文前缀）
[[nodiscard]] std::string order_failed_message(std::string_view display_name,
                                               std::string_view account_id,
                                               std::string_view instrument_id,
                                               dztrader::OrderId order_id,
                                               std::string_view order_ref,
                                               std::string_view reason);

// ============================================================================
// 回报交易日校验 (ADR 0049 决策 5 / 契约 td-data-sync §3 §7)
// ============================================================================
// 「会话不得跨交易日」是持仓/统计正确性的前提 (期权行权/履约/到期、盘后自动组合零回调,
// 只能由次日登录的基准查询吸收; 会话内迁移 today→yd 会让这些缺口永久化). 运行期保证方式 =
// 回报自带的 `TradingDay` 必须能自证属于当前会话交易日; 判死即主动登出, 由下一次登录
// 重建会话与基准 (#423).

/// 回报自带 `TradingDay` 与会话交易日的一致性判定.
enum class ReportTradingDayVerdict : uint8_t {
    Match = 0,       ///< 解析成功且等于会话交易日: 正常处理
    SessionUnknown,  ///< 会话交易日尚未建立 (未登录 / 登录失败): 无法自证
    Empty,           ///< 回报未携带交易日: 无法自证
    Unparsable,      ///< 回报交易日无法解析: 无法自证
    Mismatch,        ///< 回报交易日与会话交易日不同 (真跨日): 不能自证
};

/// 判定回报交易日是否可接受: 只有 Match 可接受, 其余一律按「不能自证」处理 (记 ERROR +
/// 主动登出). 判定顺序 = 会话交易日未建立 → 空串 → 解析失败 → 不相等, 与日志 `reason` 一致.
///
/// 「无法解析」也判死而不是退回会话交易日: 日期字段变成垃圾说明数据模型已变, 此时继续用
/// 会话交易日给记录盖日期, 比多登出一次更危险 (issue #423 拍板: 空串/非法/不相等一律登出).
/// @param session_day 当前会话交易日 (dztrader::Date 距纪元天数; 哨兵 / <=0 视为未建立)
/// @param report_day CTP 回报自带的 TradingDay (8 位 "YYYYMMDD"; 允许空 / nullptr)
ReportTradingDayVerdict judge_report_trading_day(int32_t session_day,
                                                 const char* report_day) noexcept;

/// 判定值的稳定字符串 (小写下划线; 与枚举名解耦, 便于日志检索).
/// Match→"match", SessionUnknown→"session_unknown", Empty→"empty",
/// Unparsable→"unparsable", Mismatch→"mismatch".
const char* report_trading_day_reason(ReportTradingDayVerdict verdict) noexcept;

/// 跨交易日主动登出的 UI 通知正文 (纯构造便于断言, #423).
///
/// 口径同 login_failed_message / position_query_failed_message: 只陈述事实 + 后续行为;
/// 登出是 WebUI 已有入口 (#409), 登出后由自动调度在下一个 `login_time` 重新登录
/// (契约 td-data-sync §7 的代价口径).
/// @param verdict judge_report_trading_day 的判定值 (只接受非 Match)
/// @param session_day 会话交易日 (dztrader::Date 距纪元天数; <=0 时文案不引用具体日期)
/// @param report_day 回报自带原始 TradingDay (可空)
std::string cross_day_logout_message(ReportTradingDayVerdict verdict,
                                     int32_t session_day,
                                     const char* report_day);

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_ACCOUNT_SESSION_PURE_H_
