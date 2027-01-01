/**
 * @file trading_sessions.h
 * @brief 交易小节 / 集合竞价三表的建表、内置种子与写入支持（唯一真相源）
 *
 * 依据：ADR 0018 决策 2（交易小节是平台维护元数据、放独立库、用户可直接改库 / SDK 只读）
 * 与决策 3（整数秒 + 定长 POD 的查询形态）、ADR 0071 决策 6（三张表 + 90 品种种子 +
 * 「只补缺失 key、用户改的行优先」）、ADR 0072 决策 2/3（墙钟秒存储、四态加载），
 * 以及 issue #627（初建）、#639（行情库分库设计）、#641（搬迁）、#650（读端收句柄）与
 * #697（建库门面逐表播种门禁、齐全时零写入）。
 *
 * ## 归属
 *
 * 本层是**行情库（market.db）的存储层**（`dzmarketstore`）。三张表的**写入**落点就是
 * `market.db`：建库与播种由 master 启动期调用 `ensure_market_db()`（见 `market_db.h`）。
 * **读端**（策略 SDK）经数据库句柄的行情域连接读同一个库（#650 起，见
 * `libs/strategy_api/src/trading_sessions.cpp`）。
 * 本层不感知库文件路径：写入方传已打开的连接，读取方传已打开的只读连接。
 *
 * ## 表声明（唯一真相源：`trading_session_schema.h`）
 *
 * 三张表的列/主键/默认值声明在 `trading_session_schema.h`（`dbschema::TableSchema`）：
 * 建表 DDL 由声明机械生成（`create_trading_session_schema`），策略 SDK 把同一份声明机械
 * 投影为 `db::ResourceSchema`（`market_schemas()`）。**没有第二份列清单**——本文件只承载
 * 行为（建表/播种）与种子数据。
 *
 * ## 读端不在本层
 *
 * 三级查找（品种级 → 交易所级默认）与四态加载由**策略 SDK** 完成（
 * `libs/strategy_api/src/trading_sessions.cpp`）：读数必须经数据库句柄的行情域连接
 * （ADR 0074 决策 3），而本层只拿得到裸 `sqlite3*`。放在 SDK 侧是为了让「查找规则」与
 * 「句柄模型」同处一层，同时避免同一能力两套实现（AGENTS §三.1）。
 *
 * **为什么独立成库**：三张表的 schema 与种子由建库方写入、由策略 SDK 只读消费，
 * 两端的表名/列名必须只有一份定义（与 `dztdstore` / `dzsysmonstore` 同一条「DB schema
 * 归属独立库」纪律）。放进任一 app 都会迫使另一端跨 app 依赖。
 *
 * ## 时间表示（两条口径，别混）
 *
 * - **DB 存墙钟秒**（距午夜 `0..86399`，端点含）：人能直接读懂、直接按墙钟时刻筛，
 *   符合 ADR 0018「用户可直接改库」；夜盘跨午夜的段按源数据拆成两行（`23:59:59` /
 *   `00:00:00`），因此单行 `begin_sec` 可能大于 `end_sec` 只出现在「一整段跨午夜」的写法，
 *   种子不产生这种行。
 * - **SDK 的 `dztrader::TradingSession` POD 用交易日内秒**（18:00 锚点，
 *   `dztrader::bar::TradingTime::from_clock` 换算）：换算只在 SDK 加载器一处发生，
 *   本库不依赖 SDK 头。
 *
 * ## 三张表
 *
 * - `trading_sessions`：主表，`key`（品种代码 `'rb'` 或交易所代码 `'SSE'`）+ `key_type`
 *   （`'product'` / `'exchange'`）+ `exchange_id`；
 * - `trading_session_segments`：一行一段交易小节，`seq` 为**交易日内顺序**（夜盘在前）；
 * - `auction_windows`：一行一个集合竞价窗口，`kind` 当前只有 `'open'`。
 *
 * ## 种子（编译进代码，建库方首次建库时写入）
 *
 * 90 个期货品种（来源旧系统 `system.db` 的 `commonAttribute`，2026-12-03 版）+
 * `SSE` / `SZSE` / `BSE` 三个交易所默认（股票按交易所级默认，不逐只配置）。源表 90 行只有
 * 6 种「小节 + 竞价」组合，因此种子用 6 个 `SessionPattern` + 90 行
 * `(key, exchange_id, pattern)` 表达，避免 90 份重复的段数组。
 *
 * **函数层契约：`seed_trading_sessions()` 只补缺失的 key**（已存在的 `key` 一律不动，用户
 * 手工改的行优先，ADR 0071 决策 6）。**建库门面只在建库 / 自愈新建表时播种**（#697：四张
 * 表齐全时零写入、用户删掉的行不复活）；同一版本的既有库不会自动补齐新种子 key——新增
 * 品种 / 交易所默认需随 `kMarketSchemaVersion` 一起发布（旧库按既有策略改名重建后全量播种）。
 *
 * **wr（线材）数据修正**：源表 `wr` 的 `callAuction1 = 20:59:00`（声明夜盘竞价）但
 * `sessionStart` 无夜盘小节——线材已无夜盘，是 2021 年数据残留。种子按 `08:59:00` 写入
 * （归入 day-only 模式），否则会生成一个指向不存在夜盘小节的竞价窗口（加载时校验失败）。
 */
#ifndef DZTRADER_MARKETSTORE_TRADING_SESSIONS_H_
#define DZTRADER_MARKETSTORE_TRADING_SESSIONS_H_

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

struct sqlite3;

namespace dztrader::marketstore {

/// @name 表名（建表、写入、查询共用同一份字面量）
/// @{
inline constexpr std::string_view kTradingSessionsTable = "trading_sessions";
inline constexpr std::string_view kTradingSessionSegmentsTable = "trading_session_segments";
inline constexpr std::string_view kAuctionWindowsTable = "auction_windows";
/// @}

/// @name 校验值词表（`key_type` / `kind`）
/// @{
inline constexpr std::string_view kKeyTypeProduct = "product";
inline constexpr std::string_view kKeyTypeExchange = "exchange";
inline constexpr std::string_view kAuctionKindOpen = "open";
inline constexpr std::string_view kAuctionKindClose = "close";
/// @}

/// @brief 单个容量上限（= SDK `dztrader::TradingSessionTable` 的容量；SDK 侧用 static_assert 钉住）
inline constexpr std::int32_t kMaxSessions = 8;
inline constexpr std::int32_t kMaxAuctionWindows = 8;

/// @brief 墙钟秒区间（距午夜秒数，端点含）
struct TimeRange {
    std::int32_t begin_sec = 0;
    std::int32_t end_sec = 0;
};

/**
 * @brief 一种「交易小节 + 集合竞价」组合（种子去重后的形状）
 *
 * 竞价窗口当前只有开盘竞价（`kind = 'open'`），端点由源数据的 `callAuction1/2` 分钟展开
 * （整分钟 `[t, t+59]`；交易所默认股票按 09:15–09:25）。窗口与目标小节的归属由 SDK 加载器
 * 按「窗口结束早于哪一小节开始」推导，本类型不携带 `session_index`。
 */
struct SessionPattern {
    std::array<TimeRange, kMaxSessions> sessions{};
    std::int32_t session_count = 0;
    std::array<TimeRange, kMaxAuctionWindows> auctions{};
    std::int32_t auction_count = 0;
};

/// @brief 品种种子引用的组合编号（与 `session_patterns()` 下标一一对应）
enum class ProductPattern : std::uint8_t {
    NightDay = 0,     ///< 夜盘 21:00–23:00 + 三个日盘段（45 品种）
    DayOnly = 1,      ///< 三个日盘段、无夜盘（22 品种，含修正后的 wr）
    NightTo2359 = 2,  ///< 夜盘 21:00–23:59:59 + 00:00–01:00 + 三个日盘段（10 品种）
    NightTo0230 = 3,  ///< 夜盘 21:00–23:59:59 + 00:00–02:30 + 三个日盘段（5 品种）
    CffexBond = 4,    ///< 09:30–11:30 + 13:00–15:15（4 个国债期货）
    CffexIndex = 5,   ///< 09:30–11:30 + 13:00–15:00（4 个股指期货）
};

/// @brief 品种种子行：key + 所属交易所 + 组合编号
struct ProductSessionSeed {
    std::string_view key;          ///< 品种代码（`trading_sessions.key`，`key_type='product'`）
    std::string_view exchange_id;  ///< 所属交易所（CTP `ExchangeID` 逐字节）
    ProductPattern pattern;        ///< `session_patterns()` 下标
};

/// @brief 交易所级默认种子行：股票按交易所级默认，不逐只配置
struct ExchangeSessionSeed {
    std::string_view key;    ///< 交易所代码（`trading_sessions.key`，`key_type='exchange'`）
    SessionPattern pattern;  ///< 小节与竞价（与品种种子同形）
};

/// @brief 6 种「小节 + 竞价」组合（下标 = `ProductPattern`）
[[nodiscard]] std::span<const SessionPattern> session_patterns() noexcept;

/// @brief 90 个期货品种种子（`classID` 升序 = 源表顺序）
[[nodiscard]] std::span<const ProductSessionSeed> product_seeds() noexcept;

/// @brief `SSE` / `SZSE` / `BSE` 交易所默认种子
[[nodiscard]] std::span<const ExchangeSessionSeed> exchange_seeds() noexcept;

/**
 * @brief 在已打开的库连接上建三张表（幂等：`CREATE TABLE IF NOT EXISTS`）
 *
 * 不建索引：三张表都按主键（`key` / `(key, seq)`）访问，无第二访问路径。
 *
 * 先把连接的写等待超时抬到**至少** 5 s 再执行 DDL：多写入者下并发建表不会因
 * `busy_timeout=0` 立即失败（#642 修复）。是下限不是覆盖——调用方已设的更大值
 * （master 建库 15 s，ADR 0073 决策 2）保持不变。超时是连接级设置，与
 * `seed_trading_sessions()` 各自抬高、互不依赖调用顺序。
 *
 * @param db 已打开的库连接（非只读）
 * @throws std::runtime_error 建表失败（消息含 sqlite 错误原文）
 */
void create_trading_session_schema(sqlite3* db);

/**
 * @brief 逐表播种目标（建库门面「只建缺失的表、只播新建的表」用，#697）
 *
 * 与 `seed_trading_sessions()` 的区别：本集合里的表必须**刚由建库门面建出、必为空**，
 * 因此不做「已存在 key 及其行一律不动」门禁——否则删表自愈后该表会一直空着。已存在的表
 * 必须保持 false：建库门面据此保证「已存在的表零写入」。
 */
struct TradingSessionSeedTargets {
    bool trading_sessions = false;          ///< 主表 `trading_sessions`
    bool trading_session_segments = false;  ///< 段表 `trading_session_segments`
    bool auction_windows = false;           ///< 竞价表 `auction_windows`

    [[nodiscard]] bool any() const noexcept {
        return trading_sessions || trading_session_segments || auction_windows;
    }
};

/**
 * @brief 建出本次缺失的小节表并播种（**单事务**：建表 + 播种原子；#697）
 *
 * 建库门面的逐表自愈路径用它：`targets` 由「只读探测到的缺失表」构造，已存在的表必须
 * 保持 false（建库门面据此保证已存在的表零写入）。目标表必须确实缺失——DDL 由
 * `trading_session_schemas()` 的声明机械生成，播种按 93 个 key 写入全部种子行（不做
 * 「已存在 key 不动」门禁，否则删表自愈后该表会一直空着）。
 *
 * 建表与播种放在同一事务：任一步失败即回滚、表回到缺失态，下次启动仍按「缺哪张建哪张」
 * 自愈——不会留下「表已建出但没播种、四表齐全后永久零写入」的半成品。
 *
 * @param db 已打开的库连接（非只读）
 * @param targets 目标表集合；全 false 时直接返回（不开事务）
 * @throws std::runtime_error 建表 / 写库失败（已回滚；消息含 sqlite 错误原文）
 */
void create_and_seed_trading_sessions(sqlite3* db, const TradingSessionSeedTargets& targets);

/**
 * @brief 写入缺失的种子 key（已存在的 key 及其行一律不动）
 *
 * 单个事务：要么全部补齐、要么全部回滚。已存在 `key` 时不写任何 `seq` 行（即使该 key 的
 * 段行缺失——那是用户删过的数据，按「用户手工优先」不复活）。缺失 key 写成
 * 「trading_sessions 一行 + 小节 seq 行 + 竞价 seq 行」。
 *
 * **建库门面不再对版本一致的既有库调用本函数**（#697：齐全时零写入、删行不复活）；
 * 现有调用方是首次建库与直接使用本层的测试。
 *
 * @param db 已打开的库连接（须先调用 `create_trading_session_schema`）
 * @throws std::runtime_error 写库失败（已回滚；消息含 sqlite 错误原文）
 */
void seed_trading_sessions(sqlite3* db);

}  // namespace dztrader::marketstore

#endif  // DZTRADER_MARKETSTORE_TRADING_SESSIONS_H_
