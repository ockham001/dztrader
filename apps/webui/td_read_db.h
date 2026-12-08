#ifndef DZTRADER_WEBUI_TD_READ_DB_H_
#define DZTRADER_WEBUI_TD_READ_DB_H_

/**
 * @file td_read_db.h
 * @brief dzweb 只读数据库访问层：交易库（trade.db）与行情库（market.db）的**独立**
 *        只读连接 / schema 探测 / 降级原因码 / 两段式取价（ADR 0073 决策 3/5/7）。
 *
 * 契约文本（rest §2.9.2 / §2.9.6 / §2.9.8）已随 #651 与代码对齐：`market_reason` 是列表
 * 可用响应上的可选字段，「小数位来源改为行情库」两条均已写进契约。
 *
 * 两个库各开一条只读连接，**不用 `ATTACH`**（ADR 0073 决策 3）：`ATTACH` 下未限定表名
 * 按 `main` 优先解析，交易库残留旧同名表时 `JOIN` 会静默读到旧值、不报错也不降级；
 * 两条独立连接下两张表在各自连接里都是裸名，物理上不可能互相遮蔽。正确性理由，不是性能
 * 理由（每请求差异在噪声内）。
 *
 * 交易库降级原因码（`kTdReason*`，响应字段 `reason`）与行情库不可用原因码
 * （`kTdMarketReason*`，响应字段 `market_reason`）是**两套**：前者语义是「交易库读端点
 * 降级原因」，后者是「行情库不可用原因」。复用一套会让一个枚举承载两个库的语义，运维
 * 无法判断该修哪个库（ADR 0073 决策 7）。**行情库不可用只降精度、不降列表可用性**。
 *
 * 连接语义：每次查询独立打开（REST 回调在同一 IO 线程串行）、`busy_timeout` 200ms，
 * 析构即 `sqlite3_close`。打开成功后再校验 schema 版本——交易库
 * `kTdOrdersReadSchemaVersion`（唯一声明在 `td_orders_query.h`），行情库
 * `kTdMarketReadSchemaVersion`（本文件）。
 *
 * 本文件另外导出**读 / 写路径共用**的两件基础设施：行情库 SQLite 错误码 → 原因码分类
 * （`td_market_db_reason` / `td_is_busy_error`）与 `PRAGMA user_version` 探测
 * （`td_probe_schema_version`）。数据浏览器删除行的写连接（`data_browser_delete.cpp`）
 * 与只读连接共用同一实现，禁止第二份映射 / 探测（review-checklist §2.4）。
 */

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

namespace dztrader::webui {

/// 只读连接等锁上限（契约 rest §2.9：200ms，超时归 busy 而非无限阻塞 IO 线程）。
inline constexpr int kTdReadBusyTimeoutMs = 200;

/// 交易库降级原因码（契约 rest §2.9.8 的 `reason`）。
inline constexpr const char* kTdReasonNotFound = "not_found";
inline constexpr const char* kTdReasonSchemaMismatch = "schema_mismatch";
inline constexpr const char* kTdReasonOpenFailed = "open_failed";
inline constexpr const char* kTdReasonBusy = "busy";
inline constexpr const char* kTdReasonQueryFailed = "query_failed";
/// 统计计数器未就绪（契约 rest §2.9.5，只有 stats 用；与 §2.9.8 的库降级区分）。
inline constexpr const char* kTdReasonNotReady = "not_ready";

/// 行情库不可用原因码（ADR 0073 决策 7；契约 rest §2.9.8 的 `market_reason`）。
///
/// 与 `kTdReason*` 是**两套语义**，不复用：取值只覆盖库级不可用（不存在 / 版本不符 /
/// 打开失败 / 繁忙），**不含 `query_failed`**——行情库查询失败只让精度走价格兜底，
/// 不改变列表可用性。
inline constexpr const char* kTdMarketReasonNotFound = "not_found";
inline constexpr const char* kTdMarketReasonSchemaMismatch = "schema_mismatch";
inline constexpr const char* kTdMarketReasonOpenFailed = "open_failed";
inline constexpr const char* kTdMarketReasonBusy = "busy";

/// 行情库不可用原因的响应字段名：**可选字段**，只在行情库不可用时出现（前端据它显示精度
/// 降级的轻提示，不整页报错）。契约 rest §2.9.2 / §2.9.8。
inline constexpr const char* kTdMarketReasonField = "market_reason";

/// dzweb 只读端认可的行情库 schema 版本（SQLite `PRAGMA user_version`）。
///
/// **必须等于** `dztrader::marketstore::kMarketSchemaVersion`：与交易库只读版本常量同一条
/// 纪律——本常量按只读契约独立声明，一致性由测试守卫
/// （`tests/td_market_db_fixture.h` 的 static_assert）。#698 起 dzweb 生产链接已引入
/// dzmarketstore（数据浏览器注册表读表声明），但版本常量仍留在此处而不改为直接引用：
/// 它表达的是 dzweb 读端契约，声明漂移由上述守卫在编译期拦住。
inline constexpr int kTdMarketReadSchemaVersion = 2;

/// 行情库 SQLite 错误码 → `kTdMarketReason*` 原因码（**读 / 写路径共用的唯一实现**）。
///
/// 分类：`SQLITE_BUSY` / `SQLITE_LOCKED` → busy；`SQLITE_CORRUPT` / `SQLITE_NOTADB` /
/// `SQLITE_READONLY` / `SQLITE_CANTOPEN` → open_failed；其余（SQL 语法错 / 缺表等）返回
/// `nullptr`——不属于「库不可用」分类，由调用方决定兜底（行情库类路径按 open_failed）。
///
/// 只读连接（`TdReadConnection::open_market` 内部）与删除行的写连接
/// （`data_browser_delete.cpp` 的 `MarketWriteConnection`）共用；禁止第二份映射。
const char* td_market_db_reason(int sqlite_error_code);

/// 是否等锁类 SQLite 错误（BUSY / LOCKED；**读 / 写路径共用**）。
///
/// 读路径归 busy 降级（200 ms 档），删除写路径归 503 busy（15 s 写者档）——档位不同，
/// 分类相同。
bool td_is_busy_error(int sqlite_error_code);

/// `PRAGMA user_version` 探测结局（**读 / 写连接共用**）。
enum class TdSchemaProbeOutcome : std::uint8_t {
    Match,     ///< 版本与期望一致
    Mismatch,  ///< 版本不符（schema_mismatch）
    Failed,    ///< 探测本身失败（`*error_code` 有效）
};

/// `PRAGMA user_version` 探测（**读 / 写路径共用的唯一实现**）。
///
/// @param db 已打开（只读或可写）的连接
/// @param expected_version 期望版本（交易库 / 行情库各自的只读版本常量）
/// @param error_code `Failed` 时写入 `sqlite3_extended_errcode(db)`
/// @return 探测结局；`Failed` 时调用方按库的原因码集合兜底
TdSchemaProbeOutcome td_probe_schema_version(sqlite3* db, int expected_version, int* error_code);

/// sqlite 错误码 → 契约 rest §2.9.8 的**交易库** `reason` 码。
///
/// 等锁失败 → busy；库损坏 / 非 SQLite 文件 / 只读打开失败 / 无法打开 → open_failed
/// （`sqlite3_open` 是惰性的，文件头非法、或 WAL 库在不可写目录下只读打开，都只在首次
/// 访问时以读/打开类错误暴露）；其余 → query_failed。只读查询的准备/执行失败共用本映射。
const char* td_sqlite_error_reason(int code);

/// 已打开且通过 schema 版本校验的只读连接（RAII：析构 `sqlite3_close`）。
class TdReadConnection {
public:
    /// 打开**交易库**只读连接（期望版本 = `kTdOrdersReadSchemaVersion`）。
    ///
    /// 打开失败 / 库不存在 / schema 版本不符 → `connected()==false` 且 `reason()` 有效。
    static TdReadConnection open(const std::string& trade_db_path, int busy_timeout_ms);

    /// 打开**行情库**只读连接（期望版本 = `kTdMarketReadSchemaVersion`）。
    ///
    /// 失败原因取 `kTdMarketReason*` 一套（与交易库的原因码语义独立）。
    static TdReadConnection open_market(const std::string& market_db_path, int busy_timeout_ms);

    ~TdReadConnection();

    // 独占句柄：禁拷贝，可移动
    TdReadConnection(const TdReadConnection&) = delete;
    TdReadConnection& operator=(const TdReadConnection&) = delete;
    TdReadConnection(TdReadConnection&& other) noexcept;
    TdReadConnection& operator=(TdReadConnection&& other) noexcept;

    [[nodiscard]] bool connected() const noexcept;
    [[nodiscard]] const char* reason() const noexcept;  ///< nullptr = 可用
    [[nodiscard]] sqlite3* handle() const noexcept;

private:
    TdReadConnection(sqlite3* db, const char* reason) noexcept;

    /// 两个库共用的「打开 + 版本校验」唯一实现（差别只在期望版本与原因码集合）。
    ///
    /// @param market_reasons false = 交易库原因码（`kTdReason*`），true = 行情库原因码
    ///        （`kTdMarketReason*`）；两套语义独立，由调用方按库选择。
    static TdReadConnection open_with(const std::string& db_path,
                                      int busy_timeout_ms,
                                      int expected_version,
                                      bool market_reasons);

    void close() noexcept;

    sqlite3* db_ = nullptr;
    const char* reason_ = nullptr;  ///< nullptr = 连接可用
};

/// dzweb 只读两库的路径提供者聚合（ADR 0073 决策 3：每请求各开一条独立只读连接）。
///
/// **为什么用结构体而不是两个相邻的 `std::function` 形参**：两个参数同型且紧邻，
/// 位置互换（trade ↔ market）在编译期完全静默——正好落在「行情库版本与交易库不同」的
/// 陷阱上。名字化的聚合与 ADR 0073 决策 6 的 `PersistWriters{trade, market}` 同形。
struct TdDbPaths {
    std::function<std::string()> trade;   ///< 交易库绝对路径（空串 = 不可用）
    std::function<std::string()> market;  ///< 行情库绝对路径（空串 = 不可用）
};

/// 两段式第 2 段的取价结果（ADR 0073 决策 5；契约 rest §2.9.6）。
///
/// 行情库可用时 `values` = 「当页出现的合约 → price_tick」，**未命中的合约不在里面**
/// （调用方按 0 兜底，与迁移前 `LEFT JOIN` 未命中完全等价）。行情库不可用时 `values`
/// 为空且 `unavailable_reason` 非空——列表照常返回，只有精度走兜底。
struct TdMarketTicks {
    std::map<std::string, double> values;
    const char* unavailable_reason = nullptr;  ///< nullptr = 行情库可用

    /// 该合约的 price_tick；查不到 / 行情库不可用 = 0.0（`td_price_decimals` 的兜底输入）。
    [[nodiscard]] double price_tick(const std::string& instrument_id) const;
};

/// 批量取当页合约的最小变动价位（ADR 0073 决策 5 的两段式第 2 段）。
///
/// 先只读打开行情库（与交易库连接**独立**，不 `ATTACH`）+ 版本校验，再对
/// `instrument_ids` 去重后发一条 `IN (...)` 查询：参数规模 ≤ 分页上限（契约 rest §2.9.2
/// 上限 1000 行/页），不需要拼接超长 SQL、也不需要分块。
///
/// 不抛异常：打开 / 版本不符 / 等锁失败 → `unavailable_reason`；SQLite **查询**失败
/// （如合约表缺失）按「取不到」处理（`values` 为空、`unavailable_reason` 为空）——
/// 精度兜底即可，不与列表可用性绑定。只有读/打开类的查询期错误（坏页、只读、等锁）
/// 才升级为行情库不可用原因。
///
/// @param instrument_ids 当页出现过的合约（可重复、可含空串；空 = 不打开行情库）
TdMarketTicks td_market_price_ticks(const std::string& market_db_path,
                                    int busy_timeout_ms,
                                    const std::vector<std::string>& instrument_ids);

/// 两段式第 2 段的列表侧入口：取当页合约的 price_tick，并把行情库不可用原因写进响应体的
/// 可选字段 `market_reason`（ADR 0073 决策 7；契约 rest §2.9.2 / §2.9.8）。
///
/// 三个列表端点（委托 / 成交 / 持仓）共用：三者的行内部形态都带 `instrument_id`，而
/// 「取哪些合约」与「不可用时怎么标注」必须三处一致——各写一份会随契约修订漂移
/// （review-checklist §2.4「同一事实两处定义」）。
///
/// @tparam Row 行内部形态（`TdOrderRecord` / `TdTradeRecord` / `TdPositionRecord`），
///         需有 `std::string instrument_id` 成员
/// @param body 响应体；行情库不可用时写入 `market_reason`
/// @param rows 当页行（≤ 分页上限）
template <typename Row>
TdMarketTicks td_attach_page_price_ticks(nlohmann::json& body,
                                         const std::string& market_db_path,
                                         int busy_timeout_ms,
                                         const std::vector<Row>& rows) {
    std::vector<std::string> instruments;
    instruments.reserve(rows.size());
    for (const auto& row : rows) {
        instruments.push_back(row.instrument_id);
    }
    TdMarketTicks ticks = td_market_price_ticks(market_db_path, busy_timeout_ms, instruments);
    if (ticks.unavailable_reason != nullptr) {
        body[kTdMarketReasonField] = ticks.unavailable_reason;
    }
    return ticks;
}

/// 查行情库单个合约的 `price_tick`（WS 转发事件推导精度用；库/合约不可用 = nullopt，
/// 调用方走价格小数位兜底，契约 rest §2.9.6）。打开失败不抛、不降级整条事件。
std::optional<double> td_query_price_tick(const std::string& market_db_path,
                                          int busy_timeout_ms,
                                          const std::string& instrument_id);

/// 降级体 `{"available":false,"reason":<code>}`（契约 rest §2.9.8）。
nlohmann::json td_degraded_body(const char* reason);

/// 结果列 → `std::string`（NULL = 空串）。委托/成交两条查询路径共用，避免两份
/// 「NULL 转空串」的拷贝实现漂移。
std::string td_column_text(sqlite3_stmt* stmt, int column);

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_TD_READ_DB_H_
