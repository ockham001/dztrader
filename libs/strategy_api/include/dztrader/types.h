/**
 * @file types.h
 * @brief 策略 SDK 基础类型层：导出宏、布局断言宏、标量/标识别名、闭集枚举、帧类型、
 *        交易小节共享类型
 *
 * 公开头只由 C++20 编译器消费（ADR 0101 决策 1）。本头包含：
 *   - 导入导出宏（`DZ_API`）与 shm/帧结构体布局断言宏（`DZ_ASSERT_SHM_LAYOUT`）
 *   - 标量别名（`OrderId` / `Volume` / `LargeVolume` / `Subseconds` / `TimerId`）
 *   - 字符串标识别名（`InstrumentId` / `AccountId` / ...）
 *   - 闭集枚举（`enum class`，底层宽度与线上数值不变）
 *   - 帧类型别名与策略可见帧常量（`FrameType` / `FRAME_*`）
 *   - 交易小节与集合竞价共享类型（`TradingSession` / `AuctionKind` / `AuctionWindow` /
 *     `TradingSessionTable` / `TradingSessionQueryStatus`）
 *
 * 所有公开类型均在命名空间 `dztrader` 内；`Dz*`/`DZ_*` 旧名已删除、不设别名
 * （ADR 0101 决策 3）。
 */
#ifndef DZTRADER_TYPES_H_
#define DZTRADER_TYPES_H_

#include <cstdint>
#include <limits>
#include <type_traits>

/* ==========================================================
 *  导入导出宏
 * ========================================================== */

/**
 * @brief 控制符号的导入导出
 */
#ifdef DZ_API_COMPILE_STATIC
#define DZ_API
#else
#ifdef _WIN32
#ifdef DZ_API_EXPORTS
#define DZ_API __declspec(dllexport)
#else
#define DZ_API __declspec(dllimport)
#endif
#else
#define DZ_API
#endif
#endif

/* ==========================================================
 *  DZ_ASSERT_SHM_LAYOUT — shm/帧结构体声明与布局契约
 *
 *  用法：`DZ_ASSERT_SHM_LAYOUT(Type, { 字段声明... });`
 *
 *  展开为：
 *    1. 普通 `struct alignas(8) Type { ... };`（真实结构体不 packed）；
 *    2. 同字段表的 pack(1) 影子结构 `__dz_internal_packed_Type`（只为布局比较，
 *       不对外暴露、不被使用）；
 *    3. 编译期断言：大小为 8 的倍数、对齐为 8、影子结构对齐为 1、真实结构与
 *       影子结构字节数相等（抓隐式 padding）、trivially copyable、standard layout。
 *
 *  影子结构比较需要字段表，所以字段表必须只在宏参数里写一次——这也是旧 C
 *  结构体声明宏的做法，本宏是其 C++20 替代
 *  （ADR 0101 决策 7）。
 * ========================================================== */

// pack(1) 影子结构改用 pack pragma 而不是 __attribute__((packed))：GCC 的 packed 属性对
// 类类型字段（Date/Time 是带成员函数的非 POD 类）会告警并忽略压缩，`#pragma pack` 才能
// 真正把字段按 1 字节对齐比较（GCC/Clang 用 `_Pragma` 在宏内展开，MSVC 用 `__pragma`）。
#if defined(_MSC_VER)
#define DZTRADER_DETAIL_PACK_BEGIN __pragma(pack(push, 1))
#define DZTRADER_DETAIL_PACK_END \
    ;                            \
    __pragma(pack(pop))
#elif defined(__GNUC__) || defined(__clang__)
#define DZTRADER_DETAIL_PACK_BEGIN _Pragma("pack(push, 1)")
#define DZTRADER_DETAIL_PACK_END \
    ;                            \
    _Pragma("pack(pop)")
#else
#error "Unsupported compiler"
#endif

#define DZ_ASSERT_SHM_LAYOUT(Type, ...)                                                     \
    struct alignas(8) Type __VA_ARGS__;                                                     \
    static_assert(sizeof(Type) % 8 == 0, "Size of " #Type " must be multiple of 8");        \
    static_assert(alignof(Type) == 8, "Alignment of " #Type " must be 8");                  \
    static_assert(std::is_trivially_copyable_v<Type>, #Type " must be trivially copyable"); \
    static_assert(std::is_standard_layout_v<Type>, #Type " must be standard layout");       \
    DZTRADER_DETAIL_PACK_BEGIN                                                              \
    struct __dz_internal_packed_##Type __VA_ARGS__ DZTRADER_DETAIL_PACK_END static_assert(  \
        alignof(__dz_internal_packed_##Type) == 1,                                          \
        "Alignment of __dz_internal_packed_" #Type " must be 1");                           \
    static_assert(sizeof(Type) == sizeof(__dz_internal_packed_##Type), #Type                \
                  " has padding "                                                           \
                  "bytes");

namespace dztrader {

/* ==========================================================
 *  标量类型
 * ========================================================== */

/** @brief 订单 ID，平台生成。>= 0 有效，< 0 表示失败 */
using OrderId = int64_t;

/** @brief 成交量、盘口量、下单数量（规范定义；旧 C 别名已删除） */
using Volume = int32_t;

/** @brief 持仓量（规范定义；旧 C 别名已删除） */
using LargeVolume = int64_t;

/** @brief 微秒部分 (0-999999) */
using Subseconds = int32_t;

/** @brief 定时器 ID（SDK 分配，用户凭 ID 取消；`TIMER_INVALID` 表示无效/失败） */
using TimerId = uint64_t;

/** @brief 无效定时器 ID */
inline constexpr TimerId TIMER_INVALID = std::numeric_limits<TimerId>::max();

/* ==========================================================
 *  标识类型（字符串字段保持 char[N]，不换容器/包装类）
 * ========================================================== */

/** @brief 合约代码 */
using InstrumentId = char[88];

/** @brief 账户标识 */
using AccountId = char[32];

/** @brief 策略 ID（策略可执行文件名裸名；非策略单用 `platform/strategy_identity.h` 的
 *  `platform::STRATEGY_ID_*` 保留值） */
using StrategyId = char[64];

/** @brief 交易所 ID */
using ExchangeId = char[16];

/** @brief 成交 ID */
using TradeId = char[32];

/** @brief 订单备注 */
using OrderRemark = char[64];

/** @brief 实例 ID（target 或 source 网关进程名） */
using InstanceId = char[64];

/* ==========================================================
 *  不透明句柄（定义在 SDK 内部；公开面只前向声明）
 * ========================================================== */

/** @brief 策略运行环境句柄（不透明指针） */
struct Context;

/** @brief 数据库句柄（不透明指针） */
struct Database;

/** @brief 结果集句柄（不透明指针） */
struct ResultSet;

/* ==========================================================
 *  方向
 * ========================================================== */

/** @brief 买卖方向 */
enum class Direction : int8_t {
    /** @brief 空，卖 */
    Short = -1,
    /** @brief 净 */
    Net = 0,
    /** @brief 多，买 */
    Long = 1,
    /** @brief 未知（收到了不认识的方向，取值必须原样显示为未知，不得映射到任何真实方向）。
     *         取 INT8_MIN：CTP 侧同族取值是 char 字面量（可打印 ASCII，即 ≥ 48），负数不可能
     *         与之碰撞；同时远离现有取值区间，柜台后续新增真实取值不会占用。 */
    Unknown = -128,
};

/* ==========================================================
 *  开平仓
 * ========================================================== */

/** @brief 开平仓类型 */
enum class PositionEffect : int8_t {
    /** @brief 自动拆分：td 按「三层配置」的 AUTO 开平顺序表解析出实际开平（平今 / 平昨 / 开仓），
     *         调用方只表达方向与手数，不需要知道今昨持仓明细（ADR 0069）。
     *
     *         **解析规则**：顺序表出厂默认 `[平昨, 平今, 开仓]`，支持全局 → 品种 → 合约三层覆盖；
     *         表必须非空且以开仓结尾，开仓接住未平完的量（不存在「部分平仓后拒单」）。不收今昨
     *         区分的合约（非 SHFE/INE）在运行时塌缩成「平仓 + 开仓」；组合/套利、期权与未识别
     *         产品类型本地拒单（fail-closed，猜错会把平仓变成开仓）。
     *
     *         **父单语义**：一笔 AUTO 委托拆出的柜台报单（leg）完全在 td 内部，调用方在
     *         `OrderReport` 里仍只看到一条父单记录，且本字段保留传入的 AUTO（不回填成实际 leg
     *         的开平，ADR 0067 决策 2 / ADR 0069 Consequences）。
     *
     *         零初始化即 AUTO。 */
    Auto = 0,
    /** @brief 开仓 */
    Open = 1,
    /** @brief 平仓 */
    Close = 2,
    /** @brief 平今 */
    CloseToday = 3,
    /** @brief 平昨（旧拼写已修正） */
    CloseYesterday = 4,
    /** @brief 未知（收到了不认识的开平标志，取值必须原样显示为未知，不得映射成任何真实开平）。
     *         取 INT8_MIN 的理由同 `Direction::Unknown`。 */
    Unknown = -128,
};

/* ==========================================================
 *  委托单状态
 * ========================================================== */

/** @brief 委托单状态 */
enum class OrderStatus : int8_t {
    /** @brief 提交中 */
    Submitting = 1,
    /** @brief 未成交 */
    NotTraded = 2,
    /** @brief 部分成交 */
    PartTraded = 3,
    /** @brief 全部成交 */
    AllTraded = 4,
    /** @brief 已撤销 */
    Cancelled = 5,
    /** @brief 拒单 */
    Rejected = 6,
    /** @brief 部分成交后撤销（**终态**）：父单的全部柜台 leg 都已结束，但 Σ成交 < Σ leg 委托量。
     *
     *         **只由 td 的父单聚合转移函数产出**（ADR 0067 决策 6），不由柜台状态映射产生 ——
     *         柜台回报描述的是**单个 leg**，父单状态是 td 内部的聚合结果。零成交的全撤**不是**本
     *         值：那种情形落 `Cancelled`（「部分成交后撤销」用于从未成交过的单是失真的）。
     *
     *         终态语义：不再有未成交余量、不冻结持仓（见 `dztrader::is_terminal_order_status`）；
     *         **不属于**未成交口径（契约 rest §2.9.5 的 unfilled 仍是 Submitting/NotTraded/
     *         PartTraded 三个）。加在枚举末尾、不复用既有数值（ADR 0067 决策 6）。 */
    PartTradedCancelled = 7,
    /** @brief 未知（收到了不认识的柜台状态，取值必须原样显示为未知，不得映射成任何真实状态）。
     *         取 INT8_MIN 的理由同 `Direction::Unknown`；也刻意不复用 `Submitting`——
     *         猜测成「提交中」会让委托永久停在非终态，冻结持仓不释放。 */
    Unknown = -128,
};

/* ==========================================================
 *  委托单价格类型
 * ========================================================== */

/** @brief 委托单价格类型 */
enum class PriceType : int8_t {
    /** @brief 限价 */
    Limit = 0,
    /** @brief 市价 */
    Market = 1,
    /** @brief STOP */
    Stop = 2,
    /** @brief FAK（立即成交剩余撤销） */
    Fak = 3,
    /** @brief FOK（全部成交否则撤销） */
    Fok = 4,
    /** @brief 询价 */
    Rfq = 5,
    /** @brief 未知（收到了不认识的委托价格类型，取值必须原样显示为未知，不得映射成任何真实类型）。
     *         取 INT8_MIN 的理由同 `Direction::Unknown`。 */
    Unknown = -128,
};

/* ==========================================================
 *  期权类型
 * ========================================================== */

/** @brief 期权类型 */
enum class OptionType : int8_t {
    /** @brief 看跌 */
    Put = -1,
    /** @brief 看涨 */
    Call = 1,
};

/* ==========================================================
 *  合约产品类型
 * ========================================================== */

/** @brief 合约产品类型 (统一 td 库 instruments.product_class; 见 ADR 0011) */
enum class ProductClass : int8_t {
    Unknown = 0,    ///< 未知
    Futures = 1,    ///< 期货
    Option = 2,     ///< 场内期权
    Perpetual = 3,  ///< 永续合约
    Spread = 4,     ///< 交易所组合/价差
    Equity = 5,     ///< 股票
    Etf = 6,        ///< ETF
    Fund = 7,       ///< 其他上市基金 (LOF/REITs)
    Bond = 8,       ///< 基础债券
    Cb = 9,         ///< 可转债 (T+0, 交易规则独立故单列)
    Warrant = 10,   ///< 权证/涡轮
    Index = 11,     ///< 指数 (非交易参考行, 仅作衍生品标的)
    Forex = 12,     ///< 外汇对
    Spot = 13,      ///< 现货 (SGE 贵金属等)
    Cfd = 14,       ///< 差价合约
    /** @brief TAS 合约（CTP `ProductClass == '7'`，Trade at Settlement）。
     *
     *         **为什么单列**（#581 / ADR 0069 决策 11）：TAS 的报单字段组合与普通期货不同（价格
     *         必须填在结算价基准附近、部分交易所另有专用字段），在未经验证前**不能**自动拆单；
     *         AUTO 对它的拒单原因必须与「未识别产品类型」可区分——前者是「这个品种我们认识但不
     *         支持自动拆」，后者是「读不懂这是什么合约」，处置方向不同。此前 TAS 与 EFP/MI 一并
     *         映射成 UNKNOWN，无法给出可区分的拒单原因。
     *
     *         不在数值上插入：加在末尾、不复用既有取值（同 `OrderStatus::PartTradedCancelled`）。
     */
    Tas = 15,
};

/* ==========================================================
 *  复权方式
 * ========================================================== */

/** @brief 复权方式 */
enum class AdjustType : int8_t {
    /** @brief 前复权 */
    Forward = -1,
    /** @brief 不复权 */
    None = 0,
    /** @brief 后复权 */
    Backward = 1,
};

/* ==========================================================
 *  查询结果列类型
 * ========================================================== */

/** @brief 查询结果列的数据类型 */
enum class ColumnType : int8_t {
    /** @brief 无效值 */
    Null = 0,
    /** @brief bool */
    Bool = 1,
    /** @brief int64_t */
    Int64 = 2,
    /** @brief double（IEEE 754 双精度） */
    Float64 = 3,
    /** @brief const char*（内部持有） */
    String = 4,
};

/* ==========================================================
 *  UI 通知级别
 * ========================================================== */

/** @brief UI 通知消息级别 */
enum class NotifyLevel : int8_t {
    /** @brief 信息通知 */
    Info = 2,
    /** @brief 警告通知 */
    Warn = 3,
    /** @brief 错误通知 */
    Error = 4,
};

/* ==========================================================
 *  账户登录状态
 * ========================================================== */

/** @brief 账户登录状态（三态，td 内部细状态聚合映射，契约 account-status） */
enum class AccountState : int8_t {
    /** @brief 未登录（未启动/断开/登出/账户已移除） */
    Offline = 0,
    /** @brief 登录进行中（连接/认证/登录/结算确认/合约加载全过程） */
    LoggingIn = 1,
    /** @brief 就绪：登录+结算确认+合约加载完成，可下单可查询 */
    Ready = 2,
};

/* ==========================================================
 *  帧类型
 *
 *  【唯一书写位置】帧的值只写在两个头文件里: 本头（策略可见帧）与
 *  core_data_type.h（平台内部帧）; 契约、注释、日志、测试等其余任何位置
 *  一律引用帧名 FRAME_*, 不得写值 —— 改帧号只需改这两处。
 *
 *  帧号分段（新增帧取本段下一个空闲号、追加在段尾; 禁止插空档、
 *  禁止跨段散布同一接收域）:
 *
 *    | 值域      | 归属                                             |
 *    |-----------|--------------------------------------------------|
 *    | 0-31      | 系统/通道/日志/进程/自动登录/进度/关闭           |
 *    | 32-63     | 逻辑持仓/策略上行输出/策略控制台配置             |
 *    | 64-95     | 行情数据与行情控制                               |
 *    | 1000-1023 | 行情源生命周期 + 交易推送                        |
 *    | 1024-1123 | 交易控制/状态/账户查询/出入金改密                |
 *    | 2000-2099 | 策略输入输出与本地调度                           |
 *
 *  段内稠密的意义: 同一接收域的帧号聚在连续区间, 接收方 switch (frame_type)
 *  用少量值簇即可生成跳转表, 逐帧成本不随段内帧数增长。
 *
 *  `FrameType` 保留 `int16_t` 别名（不做 `enum class`：帧号要在两个头文件分表登记、
 *  平台内部帧不能泄进公开枚举，且 `switch` 要能覆盖内部帧，ADR 0101 决策 4）。
 * ========================================================== */

/** @brief 共享内存帧类型 */
using FrameType = int16_t;

/* ── 策略可见帧（策略经 dz_next_event / dz_next_md 识别消费） ── */

/** @brief 优雅关闭请求 (master→指定子进程, 定向, instance_id=目标进程名) */
inline constexpr FrameType FRAME_SHUTDOWN = 24;

/** @brief Tick 行情推送 (dz_next_md 消费) */
inline constexpr FrameType FRAME_TICK = 64;

/** @brief 委托回报推送 (payload=OrderReport, 契约 td-data-sync) */
inline constexpr FrameType FRAME_ORDER_REPORT = 1002;

/** @brief 成交回报推送 (payload=TradeReport, 契约 td-data-sync) */
inline constexpr FrameType FRAME_TRADE_REPORT = 1003;

/** @brief 持仓变化推送 (payload=PositionInfo, 契约 td-data-sync) */
inline constexpr FrameType FRAME_POSITION_INFO = 1004;

/** @brief 账户资金推送 (payload=TradingAccount, 契约 td-data-sync) */
inline constexpr FrameType FRAME_TRADING_ACCOUNT = 1005;

/** @brief 账户登录状态推送 (basic 广播帧, payload=AccountStatus) */
inline constexpr FrameType FRAME_ACCOUNT_STATUS = 1012;

/** @brief 来自 UI 的输入投递给策略 (UI→策略, on_ui_input 回调) */
inline constexpr FrameType FRAME_UI_INPUT = 2000;

/** @brief 策略调度触发 (dz_schedule_*; 仅 SDK 本地合成, 不写入共享内存) */
inline constexpr FrameType FRAME_SCHEDULE = 2003;

/* ==========================================================
 *  交易小节与集合竞价窗口（行情库；ADR 0018 决策 2/3 + ADR 0071 决策 6 + ADR 0073）
 *
 *  顶层共享类型（原 bar 命名空间副本与 C 层 C 副本合并，ADR 0101 决策 6）。
 * ========================================================== */

/**
 * @brief 交易小节（交易日内秒 = 18:00 锚点，端点含）
 */
struct TradingSession {
    int32_t begin_sec;  ///< 小节开始（交易日内秒）
    int32_t end_sec;    ///< 小节结束（交易日内秒，端点含）
};

/**
 * @brief 集合竞价窗口类型
 */
enum class AuctionKind : int32_t {
    /** @brief 开盘竞价：窗口内 tick 归后一小节首桶、`ctx.is_auction()` 为 true */
    Open = 0,
    /** @brief 收盘竞价：按小节内普通 tick 处理 */
    Close = 1,
};

/**
 * @brief 集合竞价窗口（交易日内秒，端点含；`session_index` = 归属小节的 `sessions` 下标）
 */
struct AuctionWindow {
    AuctionKind kind;       ///< 竞价窗口类型
    int32_t session_index;  ///< 归属交易小节在 TradingSessionTable::sessions 中的下标
    int32_t begin_sec;      ///< 窗口开始（交易日内秒）
    int32_t end_sec;        ///< 窗口结束（交易日内秒，端点含）
};

/**
 * @brief 交易小节与集合竞价窗口表（定长 POD，200 字节）
 *
 * 字段语义 = ADR 0031 决策 9；`dz_db_query_trading_sessions` 的 `out` 与 tick→bar
 * 组件共用同一类型（ADR 0101 决策 6）。
 */
struct TradingSessionTable {
    static constexpr int32_t MAX_SESSIONS = 8;  ///< 交易小节容量
    static constexpr int32_t MAX_AUCTIONS = 8;  ///< 竞价窗口容量

    int32_t session_count = 0;                   ///< 有效交易小节数（1..MAX_SESSIONS）
    int32_t auction_count = 0;                   ///< 有效竞价窗口数（0..MAX_AUCTIONS）
    TradingSession sessions[MAX_SESSIONS] = {};  ///< 交易小节（按时间升序、互不重叠）
    AuctionWindow auctions[MAX_AUCTIONS] = {};   ///< 竞价窗口（按时间升序、互不重叠）

    /**
     * @brief 校验表内容是否合法
     *
     * 要求：session_count ∈ [1, MAX_SESSIONS]；session 按时间升序、互不重叠、
     * 0 ≤ begin < end ≤ 86399；auction_count ∈ [0, MAX_AUCTIONS]；auction 按时间
     * 升序、互不重叠、session_index 有效、窗口端点合法、kind 是 Open/Close；
     * Open 窗口完全位于目标 session 之前（end < session.begin_sec）；Close 窗口
     * 位于目标 session 内。
     *
     * @return true = 表合法；false = 表非法，调用方应 fail-fast
     */
    [[nodiscard]] constexpr bool valid() const noexcept {
        constexpr int32_t MAX_TSEC = 86399;  // 17:59:59，交易日终点前 1 秒
        if (session_count < 1 || session_count > MAX_SESSIONS) {
            return false;
        }
        if (auction_count < 0 || auction_count > MAX_AUCTIONS) {
            return false;
        }
        for (int32_t i = 0; i < session_count; ++i) {
            const TradingSession& session = sessions[i];
            if (session.begin_sec < 0 || session.begin_sec >= session.end_sec ||
                session.end_sec > MAX_TSEC) {
                return false;
            }
            if (i > 0 && session.begin_sec <= sessions[i - 1].end_sec) {
                return false;
            }
        }
        for (int32_t i = 0; i < auction_count; ++i) {
            const AuctionWindow& auction = auctions[i];
            if (auction.begin_sec < 0 || auction.begin_sec > auction.end_sec ||
                auction.end_sec > MAX_TSEC) {
                return false;
            }
            if (auction.session_index < 0 || auction.session_index >= session_count) {
                return false;
            }
            if (i > 0 && auction.begin_sec <= auctions[i - 1].end_sec) {
                return false;
            }
            const TradingSession& session = sessions[auction.session_index];
            if (auction.kind == AuctionKind::Open) {
                if (auction.end_sec >= session.begin_sec) {
                    return false;
                }
            } else if (auction.kind == AuctionKind::Close) {
                if (auction.begin_sec < session.begin_sec || auction.end_sec > session.end_sec) {
                    return false;
                }
            } else {
                // 枚举域校验：加载器把非法整数强转成 AuctionKind 时在此拒绝
                return false;
            }
        }
        return true;
    }
};

static_assert(sizeof(TradingSessionTable) == 200, "TradingSessionTable must be 200 bytes");
static_assert(alignof(TradingSessionTable) == 4, "TradingSessionTable must be 4-byte aligned");
static_assert(std::is_trivially_copyable_v<TradingSessionTable>,
              "TradingSessionTable must be trivially copyable");
static_assert(std::is_standard_layout_v<TradingSessionTable>,
              "TradingSessionTable must be standard layout");

/** @brief 交易小节查询结局 */
enum class TradingSessionQueryStatus : int32_t {
    /** @brief 命中（品种级命中，或品种级未命中时交易所级默认命中） */
    Loaded = 0,
    /** @brief 数据源可用，但品种级与交易所级两级 key 都查不到（调用方按内置退化表降级） */
    Missing = 1,
    /** @brief 数据源可用，但行内容无法构成合法小节表（调用方按内置退化表降级） */
    Invalid = 2,
    /** @brief 数据源不可用（行情库不存在 / 旧库无三张表 / 打开失败）= 部署级降级 */
    SourceUnavailable = 3,
};

}  // namespace dztrader

#endif /* DZTRADER_TYPES_H_ */
