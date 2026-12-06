/**
 * @file trading_sessions.h
 * @brief 交易小节 / 集合竞价三表的 schema、内置种子与只读查询（唯一真相源）
 *
 * 依据：ADR 0018 决策 2（交易小节是平台维护元数据、放独立库、用户可直接改库 / SDK 只读）
 * 与决策 3（整数秒 + 定长 POD 的查询形态）、ADR 0071 决策 6（三张表 + 90 品种种子 +
 * 「只补缺失 key、用户改的行优先」）、ADR 0072 决策 2/3（墙钟秒存储、四态加载），
 * 以及 issue #627（初建）、#639（行情库分库设计）与 #641（本票搬迁）。
 *
 * ## 归属
 *
 * 本层是**行情库（market.db）的存储层**（`dzmarketstore`）。#642 起三张表的**写入**落点
 * 就是 `market.db`：建库与播种由 master 启动期调用 `ensure_market_db()`（见
 * `market_db.h`）。**读端（策略 SDK）的库路径切换在 #650**——在那之前 SDK 仍打开
 * `platform.db`，因此读到的是空/缺表状态并按既有语义降级（`SourceUnavailable`）。
 * 本层不感知库文件路径：写入方传已打开的连接，读取方传已打开的只读连接。
 *
 * **为什么独立成库**：三张表的 schema 与种子由建库方写入、由策略 SDK 只读消费，
 * 两端的表名/列名/查找规则必须只有一份定义（与 `dztdstore` / `dzsysmonstore` 同一条
 * 「DB schema 归属独立库」纪律）。放进任一 app 都会迫使另一端跨 app 依赖。
 *
 * ## 时间表示（两条口径，别混）
 *
 * - **DB 存墙钟秒**（距午夜 `0..86399`，端点含）：人能直接读懂、直接按墙钟时刻筛，
 *   符合 ADR 0018「用户可直接改库」；夜盘跨午夜的段按源数据拆成两行（`23:59:59` /
 *   `00:00:00`），因此单行 `begin_sec` 可能大于 `end_sec` 只出现在「一整段跨午夜」的写法，
 *   种子不产生这种行。
 * - **SDK 的 `bar::TradingSession` POD 用交易日内秒**（18:00 锚点，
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
 * **版本更新只补缺失的 key**：`seed_trading_sessions()` 对已存在的 `key` 一律不动
 * （用户手工改的行优先，ADR 0071 决策 6）。新增品种/新交易所默认时只改本库的种子表，
 * 已有部署下次启动自动补齐缺失 key。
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
#include <string>
#include <string_view>
#include <vector>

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

/// @brief 单个容量上限（= SDK `bar::TradingSessionTable` 的容量；SDK 侧用 static_assert 钉住）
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
 * @brief 写入缺失的种子 key（已存在的 key 及其行一律不动）
 *
 * 单个事务：要么全部补齐、要么全部回滚。已存在 `key` 时不写任何 `seq` 行（即使该 key 的
 * 段行缺失——那是用户删过的数据，按「用户手工优先」不复活）。缺失 key 写成
 * 「trading_sessions 一行 + 小节 seq 行 + 竞价 seq 行」。
 *
 * @param db 已打开的库连接（须先调用 `create_trading_session_schema`）
 * @throws std::runtime_error 写库失败（已回滚；消息含 sqlite 错误原文）
 */
void seed_trading_sessions(sqlite3* db);

/// @brief 查询结局
enum class SessionLookupStatus : std::uint8_t {
    Loaded,             ///< 命中（品种级或交易所级）
    Missing,            ///< 数据源可用，但两级查无此 key
    SourceUnavailable,  ///< 库不可用（库文件不存在 / 无三张表 / 句柄为空）= 部署级降级
};

/// @brief 一行交易小节（墙钟秒；DB 原始表示，SDK 加载器负责换算成交易日内秒）
struct SessionSegmentRow {
    std::int32_t begin_sec = 0;
    std::int32_t end_sec = 0;
};

/// @brief 一行集合竞价窗口（墙钟秒；`kind` = `'open'` / `'close'` 原文）
struct AuctionWindowRow {
    std::string kind;
    std::int32_t begin_sec = 0;
    std::int32_t end_sec = 0;
};

/// @brief 三级查找结果（`sessions` / `auctions` 升序 = `seq` 序）
struct SessionLookupResult {
    SessionLookupStatus status = SessionLookupStatus::SourceUnavailable;
    std::vector<SessionSegmentRow> sessions;
    std::vector<AuctionWindowRow> auctions;
    /// true = 品种级未命中、走交易所级默认命中（诊断口径）
    bool exchange_default = false;
    std::string message;  ///< 诊断消息（纯 prose，不内嵌 `| k=v`）
};

/**
 * @brief 查一个品种（或交易所默认）的交易小节与竞价窗口
 *
 * 三级查找（ADR 0071 决策 6）：先按 `product_id` 查 `key_type='product'`；未命中再按
 * `exchange_id` 查 `key_type='exchange'`；都未命中返回 `Missing`（调用方按内置退化表降级）。
 * 返回的是 **DB 原始墙钟秒**，换算与结构校验由 SDK 加载器负责。
 *
 * 本函数不抛异常：SQL 失败/表缺失一律转 `SourceUnavailable` + `message`（策略启动不能因
 * 数据源不可用而崩，只能降级并声明）。
 *
 * @param db          已打开的库连接；nullptr = 数据源不可用
 * @param product_id  品种代码（空 = 跳过品种级查找）
 * @param exchange_id 交易所代码（空 = 跳过交易所级查找）
 * @return 查找结果（`Loaded` 时 `sessions` 非空；`Missing` / `SourceUnavailable` 时为空）
 */
[[nodiscard]] SessionLookupResult lookup_trading_sessions(sqlite3* db,
                                                          std::string_view product_id,
                                                          std::string_view exchange_id);

}  // namespace dztrader::marketstore

#endif  // DZTRADER_MARKETSTORE_TRADING_SESSIONS_H_
