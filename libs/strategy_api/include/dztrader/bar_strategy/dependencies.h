/**
 * @file dependencies.h
 * @brief BarStrategy 框架的内部依赖缝与回放原语（issue #161；**内部面，不进公开承诺面**）
 *
 * 框架在运行期要碰三件**外部数据**：历史 K 线（归档域）、交易小节/竞价窗口表（行情库
 * `market.db`）、合约元数据（行情库的 `instruments` 表）。三者都属于「平台侧数据源」，其中
 * 历史 K 线在 v1 尚未落地（归档域 #4；
 * [ADR 0018](../adr/0018-strategy-side-kline-and-trading-sessions.md) 决策 1）。把它们的
 * 获取方式写死在框架里，会让回放/竞价/元数据失败路径只能靠真实归档库或真实行情库验证，
 * 等于没有测试。因此这里定义**内部接缝**：
 *
 *   - 生产入口 `run_bar_strategy()` 不暴露本头，默认实现见 {@link query_archive_history} /
 *     {@link load_trading_session_table} / {@link load_archive_metadata}（分别调
 *     `dz_db_query_bar` / `dz_db_query_trading_sessions` / `dz_db_query_instruments`）；
 *   - 测试经 `bar_strategy_internal::run_bar_strategy_with(FrameworkDependencies)` 注入
 *     fake 实现（Seam B），不需要任何真实库。
 *
 * **为什么不是公开 API**：这些类型描述的是「数据从哪来」，属框架内部实现细节。归档域落地
 * 后 schema 会变（#4 的分页/LIMIT、`is_final` 列），公开出去就是承诺不能改。契约不变式：
 * 本头只被框架自身与测试包含，B 侧只经 `InstrumentContext` 的公开面接触框架。
 *
 * 本头只依赖标准库与 SDK 公开头，不依赖 spdlog/内部库（ADR 0020/0021）。
 */
#ifndef DZTRADER_BAR_STRATEGY_DEPENDENCIES_H_
#define DZTRADER_BAR_STRATEGY_DEPENDENCIES_H_

#include <dztrader/api.h>
#include <dztrader/bar/types.h>
#include <dztrader/bar_strategy/position.h>
#include <dztrader/date_time/date_time.h>
#include <dztrader/error_code.h>
#include <dztrader/structs.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dztrader {

/**
 * @brief 每日回卷的默认墙钟时刻（18:00，距午夜毫秒；组件文档 §4.4）
 *
 * 18:00 位于日盘收盘之后、夜盘开盘之前，是天然静默窗。生产入口恒用本值；测试经
 * `bar_strategy_internal::run_bar_strategy_with` 注入一个近未来的时刻以便确定性触发
 * （内部接缝，不进公开承诺面）。
 */
inline constexpr std::int32_t DEFAULT_ROLLBACK_CLOCK_MS = 18 * 60 * 60 * 1000;

/**
 * @brief 内置退化交易小节表（数据源不可用 / 两级 key 都查不到时的降级形态；组件文档 §5.5）
 *
 * 行情库的交易小节/竞价窗口数据源由 `dz_db_query_trading_sessions` 提供（ADR 0018
 * 决策 2/3、ADR 0071 决策 6、ADR 0073、issue #627/#650）；只有**数据源不可用**（库缺失/
 * 旧库无表）或
 * **查无此 key** 时才退回本表：单小节 `[0, 86399]`（覆盖全部交易日内秒）、无竞价窗口。
 * **这不是数据源、也不是配置项**（ADR 0032 决策 8 不引入占位配置），是降级口径的唯一构造点。
 *
 * 退化口径下三条已知限制（启动诊断会声明；真实小节表下消失）：竞价 tick 按普通 tick 处理
 * （`ctx.is_auction()` 恒 false）、小节末端整点 tick 会开新 bar、无交易时段过滤。
 *
 * @return 合法的退化表（`TradingSessionTable::valid()` 为 true）
 */
[[nodiscard]] inline TradingSessionTable degraded_trading_session_table() noexcept {
    TradingSessionTable table{};
    table.session_count = 1;
    table.sessions[0] = TradingSession{.begin_sec = 0, .end_sec = bar::MAX_TRADING_SEC};
    table.auction_count = 0;
    return table;
}

/**
 * @brief 判定一张小节表是否为内置退化表（组件文档 §5.5）
 *
 * 退化表 = 恰好一个小节 `[0, 86399]` 且无竞价窗口。启动诊断据此声明口径，而不是靠调用方
 * 额外传一个布尔标志——标志与实际表可能不一致，那样打印出的诊断就是假的。
 *
 * @param table 待判定的表
 * @return true = 内置退化口径
 */
[[nodiscard]] inline bool is_degraded_session_table(const TradingSessionTable& table) noexcept {
    return table.session_count == 1 && table.auction_count == 0 &&
           table.sessions[0].begin_sec == 0 && table.sessions[0].end_sec == bar::MAX_TRADING_SEC;
}

namespace bar_strategy_internal {

// ============================================================
// 历史预热回放的纯原语（组件文档 §5.3）
// ============================================================

/// @brief 每根归档 bar 拆成的合成 tick 数（4 个：开盘 / 极值 / 极值 / 收盘）
inline constexpr std::int32_t REPLAY_TICKS_PER_BAR = 4;

/// @brief 合成 tick 的单 tick 成本估算（builder 计算路径；组件文档 §5.3 的 0.1–0.4µs/回调）
inline constexpr double REPLAY_SECONDS_PER_BUILDER_TICK = 0.1e-6;

/// @brief 合成 tick 引发的单次 B 回调成本估算（组件文档 §5.3）
inline constexpr double REPLAY_SECONDS_PER_STRATEGY_CALLBACK = 0.3e-6;

/// @brief 每根回放 bar 的 B 回调次数（close + open + 4×update；成本估算用）
inline constexpr std::int32_t REPLAY_CALLBACKS_PER_BAR = 6;

/// @brief 回放成本估算的 WARN 阈值（秒）：超过即提示「启动会被回放阻塞这么久」（§5.3）
inline constexpr std::int32_t REPLAY_SLOW_WARN_SECONDS = 60;

/// @brief 回放成本估算的**升级** WARN 阈值（秒）：只打一条，不重复刷两级告警（§5.3）
inline constexpr std::int32_t REPLAY_HARD_WARN_SECONDS = 300;

/**
 * @brief 把一根归档 bar 拆成 4 个合成 tick（回放的唯一 tick 合成实现）
 *
 * 口径（组件文档 §5.3）：
 *   - **价格顺序**：涨 / 平（`close >= open`）`O→L→H→C`，跌（`close < open`）`O→H→L→C`。
 *     首笔播种 `open`，随后依次命中 `low`/`high`，末笔落在 `close`——因此 builder 产出的
 *     `open/high/low/close` 与归档 bar 逐字段一致；
 *   - **时刻**：限定在归档记录的最后一笔真实 tick 之前（`last_tick_sec` 为末点，前三个在
 *     `[begin, last_tick_sec]` 内均匀分布），既不跨桶也不撞小节末端（后者会被 builder 归到
 *     前一根）。这样第 4 个 tick 的 `last_tick_sec` 恰好等于归档值，且 forming bar 的回放
 *     不会把时刻推到未到达的桶末——否则同桶的缓冲 tick 会被 builder 当乱序丢掉，续接失效。
 *     **Open 竞价 bar**（ADR 0032）的 `last_tick_sec` 落在目标小节之前（竞价 tick 归后一
 *     小节首桶，`last_tick_sec < begin_sec`）：此时 4 个 tick 都取 `last_tick_sec`——它的
 *     tsec 经小节表仍映射到本 bar 桶（与 live 同一条 `resolve_tick_bucket` 口径），重建的
 *     bar 因此仍与归档一致；
 *   - **量/额/持仓**：按 `k/4` 线性累计，用归档的**当日累计**字段反推：第 k 个 tick 的
 *     `cum = bar.cum - bar.value + bar.value*k/4`。这样第 4 个 tick 的累计恰好等于归档值，
 *     builder 差分出的 bar 量额与归档一致；跨交易日时归档的当日累计从 0 起算，因此也能
 *     正确还原（builder 换日时把基准重置为 0）；
 *   - **持仓量**：4 个 tick 都取归档 bar 的 `open_interest`（归档只有最后一笔的值）。
 *
 * @param bar 归档 bar（`period_sec >= 5`、`begin_sec` 是周期整数倍、`cum >= bar 内量额`、
 *            `last_tick_sec` 经会话表映射到本桶；由归档域数据契约保证（#4），纯函数不校验）
 * @return 4 个合成 tick（价格/时刻/累计量额/OI 均已填好；`instrument_id` 留空——builder
 *         不读该字段，调用方已按实例绑定合约）
 */
[[nodiscard]] inline std::array<dztrader::Tick, REPLAY_TICKS_PER_BAR> make_replay_ticks(
    const bar::Bar& bar) noexcept {
    std::array<dztrader::Tick, REPLAY_TICKS_PER_BAR> ticks{};

    // 价格顺序：上涨与平盘都先探低点再探高点；下跌先探高点。首笔必须在 H/L 之前播开，
    // 否则 open 会被后续极值覆盖（builder 的 begin_bar 用首笔价格播种 O=H=L=C）。
    std::array<double, REPLAY_TICKS_PER_BAR> prices{};
    if (bar.close < bar.open) {
        prices = {bar.open, bar.high, bar.low, bar.close};
    } else {
        prices = {bar.open, bar.low, bar.high, bar.close};
    }

    // 合成 tick 的时刻以归档的 `last_tick_sec` 为末点：forming bar 的缓冲续接 tick 必须
    // 晚于它才不会被 builder 当乱序丢掉（回放若铺到桶末，续接必然被丢）；已收 bar 的
    // last_tick_sec 通常就在桶末附近，因此与「铺满整桶」等价。
    //
    // `last_tick_sec < begin_sec` 是 **Open 竞价 bar** 的合法形态（竞价 tick 归后一小节首桶，
    // ADR 0032）：此时 4 个 tick 都取归档的 last_tick_sec——它经会话表映射到本 bar 桶，
    // builder 产出的 last_tick_sec 因此与归档一致；若按正 span 铺到 begin 之后，重建的
    // last_tick_sec 会与归档不符，且 bucket 可能落到别的桶。
    const std::int32_t tail = bar.last_tick_sec - bar.begin_sec;
    const std::int32_t span = std::clamp(tail, 0, bar.period_sec - 1);
    const std::array<std::int32_t, REPLAY_TICKS_PER_BAR> offsets{
        tail < 0 ? tail : span / 4,
        tail < 0 ? tail : span / 2,
        tail < 0 ? tail : span * 3 / 4,
        tail < 0 ? tail : span,
    };

    const std::int64_t base_volume = bar.cum_volume - bar.volume;
    const double base_turnover = bar.cum_turnover - bar.turnover;
    for (std::int32_t i = 0; i < REPLAY_TICKS_PER_BAR; ++i) {
        const std::int32_t step = i + 1;
        dztrader::Tick& tick = ticks[static_cast<std::size_t>(i)];
        tick.date = bar.date;
        tick.time =
            bar::TradingTime::to_clock(bar.begin_sec + offsets[static_cast<std::size_t>(i)]);
        tick.last_price = prices[static_cast<std::size_t>(i)];
        // 第 4 个 tick 的累计必须精确等于归档值：`volume * 4 / 4` 是整数运算，无舍入。
        tick.volume = static_cast<dztrader::Volume>(base_volume + bar.volume * step / 4);
        tick.turnover = base_turnover + bar.turnover * static_cast<double>(step) / 4.0;
        tick.open_interest = bar.open_interest;
    }
    return ticks;
}

/**
 * @brief 回放启动成本估算（组件文档 §5.3：> 60s 与 > 300s 两级 WARN 的判据）
 *
 * 估算口径与文档一致：`builder_ticks × 0.1µs + strategy_callbacks × 0.3µs`。真值随策略
 * 复杂度变化（B 的代码不在框架估算范围内），这里的用途是「启动前让运维知道大概量级」，
 * 因此宁可偏保守（把每根回放 bar 的 `REPLAY_CALLBACKS_PER_BAR` 次回调都算上）也不做精确建模。
 *
 * @param builder_ticks        合成 tick 总数（= 历史根数 × 4）
 * @param strategy_callbacks   B 回调总数（= 回放根数 ×
 * `REPLAY_CALLBACKS_PER_BAR`；静默填窗根数不回调 B）
 * @return 预计秒数（双精度；异常大的输入会饱和在 double 范围内，不需要额外守卫）
 */
[[nodiscard]] inline double estimate_replay_seconds(std::int64_t builder_ticks,
                                                    std::int64_t strategy_callbacks) noexcept {
    return static_cast<double>(builder_ticks) * REPLAY_SECONDS_PER_BUILDER_TICK +
           static_cast<double>(strategy_callbacks) * REPLAY_SECONDS_PER_STRATEGY_CALLBACK;
}

// ============================================================
// 接缝 1：历史 bar 来源（默认 dz_db_query_bar 解码；归档域未实现时返回 Unavailable）
// ============================================================

/**
 * @brief 一次历史 bar 查询（A 每品种查一次；`warmup` 二选一已由配置层解析）
 *
 * `warmup_bars` 与 `warmup_from` 恰有一个有值（`EffectiveConfig` 的保证）。查询深度按预热
 * 配置裁剪：根数模式取最近 N 根，起始日期模式取该日期之后的全部。
 */
struct HistoryQuery {
    std::string_view instrument_id;             ///< 合约代码（平台唯一键）
    std::int32_t period_sec = 60;               ///< bar 周期（来自配置）
    std::int32_t max_lookback = 0;              ///< 可读深度（仅用于诊断/回推起始日期）
    std::optional<std::int32_t> warmup_bars;    ///< 预热根数（与 warmup_from 二选一）
    std::optional<dztrader::Date> warmup_from;  ///< 预热起始交易日（含；距纪元天数）
};

/// @brief 历史加载结局：三者必须区分（见 {@link HistoryQueryResult}）
enum class HistoryStatus : std::uint8_t {
    Loaded,       ///< 拿到历史 bar（可能为空列表 = 该区间无成交）
    Unavailable,  ///< 数据源不可用/未实现 → 冷启动降级（WARN，不阻断启动）
    Failed,       ///< 数据源可用但查询失败 → 同样降级（WARN），带错误消息
};

/// @brief 历史加载结果（`bars` 升序：最早一根在前；最后一根是续接比较基准 B）
///
/// `message` 约定同 `MetadataResult::message`：纯 prose，不内嵌 `| k=v`。
struct HistoryQueryResult {
    HistoryStatus status = HistoryStatus::Unavailable;
    std::vector<bar::Bar> bars;  ///< 归档 bar（升序；`Loaded` 时有效）
    std::string message;         ///< 诊断消息（`Unavailable` / `Failed` 时非空）
};

/// @brief 历史 bar 来源（内部接缝；空 = 使用 {@link query_archive_history}）
using HistoryBarLoader = std::function<HistoryQueryResult(const HistoryQuery&)>;

/**
 * @brief 默认历史 bar 来源：`dz_db_query_bar` + 列名解码（归档域 #4 落地前恒 Unavailable）
 *
 * 归档域（tick/bar 历史存储与查询）尚未落地：`dz_db_query_bar` 恒返回 NULL 且
 * `dz_errcode()` 为 `dztrader::ErrorCode::NotImplemented`（[ADR
 * 0018](../adr/0018-strategy-side-kline-and-trading-sessions.md) 决策 1 之后保留的声明、[ADR
 * 0019](../adr/0019-strategy-sdk-db-backend-scope.md) 的未实现语义）。 因此**v1 的默认实现必然走到
 * Unavailable**：历史是增强项，按「无历史」降级冷启动，不是错误。
 *
 * 查询成功时的解码口径（**暂定契约，随归档域 spec #4 定稿**）：结果集列名 = `bar::Bar` 的
 * 字段名（`date` / `begin_sec` / `last_tick_sec` / `period_sec` / `open` / `high` /
 * `low` / `close` / `volume` / `turnover` / `open_interest` / `cum_volume` / `cum_turnover` /
 * `is_final`；字段语义由 [ADR 0031](../adr/0031-tick-bar-synthesis-component.md) 决策 9 冻结，
 * 交易日字段名统一 `date` 见 [ADR 0041](../adr/0041-sqlite-only-trade-store-schema-v1.md) 决策
 * 4）。 `last_tick_sec` 缺失时按桶内最后一秒补；`is_final` 缺失时按「最后一根视为 forming」处理
 * 并在 `message` 里声明（组件文档 §5.3）。必需列缺失 = Failed（schema 与解码不匹配，属于
 * 归档域落地时必须同步修的接缝）。
 *
 * @param db    已打开的库句柄（nullptr = 库不可用 → Unavailable）
 * @param query 查询参数
 * @return 加载结果（`bars` 已按 `warmup_bars` 裁剪为最近 N 根）
 */
[[nodiscard]] inline HistoryQueryResult query_archive_history(dztrader::Database* db,
                                                              const HistoryQuery& query);

// ============================================================
// 接缝 2：合约元数据来源（默认 dz_db_query_instruments 解码）
// ============================================================

/// @brief 合约元数据加载结局（四者必须区分，见 {@link MetadataResult}）
enum class MetadataStatus : std::uint8_t {
    Loaded,             ///< 必需字段齐全 → 实例按元数据执行
    Missing,            ///< 数据源可用但查不到该合约 → 该实例创建失败
    Invalid,            ///< 行存在但必需字段缺失/非法 → 该实例创建失败
    SourceUnavailable,  ///< 数据源不可用 → 降级（InstrumentSpec 全 0 + 已知限制诊断）
};

/// @brief 合约元数据结果（`spec` 仅在 `Loaded` 时有意义）
///
/// `message` 是**纯 prose**（小写英文、不内嵌 `| k=v`）：它会被日志站点作为 `detail="…"` /
/// `error="…"` 的值包裹，消息自身再拼 `k=v` 会形成二次嵌套、让日志解析歧义；结构化字段由
/// 日志站点自己输出。
struct MetadataResult {
    MetadataStatus status = MetadataStatus::SourceUnavailable;
    InstrumentSpec spec;
    std::string message;  ///< 诊断消息（非 `Loaded` 时非空）
};

/// @brief 合约元数据来源（内部接缝；空 = 使用 {@link load_archive_metadata}）
using InstrumentMetadataLoader = std::function<MetadataResult(std::string_view)>;

/**
 * @brief 默认合约元数据来源：`dz_db_query_instruments` 解码 contract_size/price_tick/exchange_id
 *
 * 必需字段（issue #153 的依赖缝清单 + 组件文档 §3/§8）：`contract_size > 0`、
 * `price_tick > 0`、`exchange_id` 非空（instruments 表 schema v2 列名，ADR 0071；
 * SDK 的 `InstrumentSpec::volume_multiple` 即合约乘数，只是对外字段名沿用既有公开头）。
 * 缺任一 → `Invalid`，A 据此把该实例判为创建失败（进程与其它品种继续）——静默用 0 乘数会
 * 让浮动盈亏恒为 0、止损永不触发；静默跳过 tick 对齐会让挂单价与交易所口径不一致。
 * `exchange_id` 目前只随 `InstrumentSpec` 携带（诊断/展示用，AUTO 下单不读），但它是 spec
 * 要求的**必需**元数据：缺失说明平台库快照不完整，按实例失败处理比静默放行诚实。
 *
 * 库不可达（缺少行情库的部署常态）→ `SourceUnavailable`：这是**部署级**降级，A 打印
 * 已知限制诊断后按零元数据继续（先纸上跑通策略）。与 `Missing` 区分开，避免「没装行情库」
 * 被误判成「合约配错了」。
 *
 * @param db            已打开的库句柄（nullptr = 库不可用 → SourceUnavailable）
 * @param instrument_id 合约代码
 * @return 元数据结果
 */
[[nodiscard]] inline MetadataResult load_archive_metadata(dztrader::Database* db,
                                                          std::string_view instrument_id);

// ============================================================
// 接缝 3：交易小节/竞价窗口来源（默认 dz_db_query_trading_sessions 解码）
// ============================================================

/// @brief 交易小节表加载结局（四者必须区分，见 {@link SessionTableResult}）
enum class SessionTableStatus : std::uint8_t {
    Loaded,             ///< 命中（品种级或交易所级默认）
    Missing,            ///< 数据源可用，但品种级与交易所级两级 key 都查不到 → 退化表
    Invalid,            ///< 数据源可用，但行内容无法构成合法小节表 → 退化表
    SourceUnavailable,  ///< 数据源不可用（行情库缺失/旧库无表/句柄打不开）→ 部署级降级
};

/// @brief `SessionTableStatus` 的日志/诊断短名（小写 snake；用于 `status=` 取值）
[[nodiscard]] constexpr std::string_view session_table_status_name(
    SessionTableStatus status) noexcept {
    switch (status) {
        case SessionTableStatus::Loaded:
            return "loaded";
        case SessionTableStatus::Missing:
            return "missing";
        case SessionTableStatus::Invalid:
            return "invalid";
        case SessionTableStatus::SourceUnavailable:
            return "source_unavailable";
    }
    return "unknown";
}

/// @brief 交易小节表加载结果（`table` 在非 `Loaded` 时是内置退化表）
///
/// `message` 约定同 `MetadataResult::message`：**纯 prose**（小写英文、不内嵌 `| k=v`），
/// 它会被日志站点作为 `detail="…"` 的值包裹。
struct SessionTableResult {
    SessionTableStatus status = SessionTableStatus::SourceUnavailable;
    TradingSessionTable table = degraded_trading_session_table();
    std::string message;  ///< 诊断消息（非 `Loaded` 时非空）
};

/// @brief 交易小节表来源（内部接缝；空 = 使用 {@link load_trading_session_table}）
///
/// 收 `dztrader::Database*` 与另外两个默认实现同形（ADR 0074 决策 3）：默认实现要经句柄的行情域
/// 连接读行情库（#650 起两个「行情元数据只读」查询都收句柄），注入的 fake 可以忽略它。
/// `db == nullptr` = 调用方没有可用句柄，默认实现按 `SourceUnavailable` 降级。
using TradingSessionLoader = std::function<SessionTableResult(
    dztrader::Database* db, std::string_view product_id, std::string_view exchange_id)>;

/**
 * @brief 默认交易小节表来源：`dz_db_query_trading_sessions`（行情库，ADR 0018 决策 2/3）
 *
 * 查找键来自合约元数据：`product_id`（品种级，主）、`exchange_id`（交易所级默认，兜底）。
 * 三种非 `Loaded` 结局都必须**降级而不是失败**——交易小节是 K 线口径的增强项，缺数据源时
 * 框架仍能按退化表跑（启动诊断声明三条已知限制）：
 *
 *   - `SourceUnavailable`：行情库不存在 / 旧库没有三张表（或句柄打不开它）。这是**部署级**
 *     降级（master 还没建过新库），不是策略配置错；
 *   - `Missing`：数据源可用但没有该品种（也没有其交易所默认）的行——新品种上市后需要补
 *     种子或手工加行（ADR 0018「用户可直接改库」）；
 *   - `Invalid`：行存在但内容非法（秒数越界、段重叠、竞价窗口没有目标小节……）。按退化表
 *     继续并在诊断里点名该品种，比启动失败或静默按坏表切 K 线都诚实。
 *
 * @param db          数据库句柄（`nullptr` = 句柄不可用 → `SourceUnavailable`）
 * @param product_id  品种代码（空 = 跳过品种级查找）
 * @param exchange_id 交易所代码（空 = 跳过交易所级查找）
 * @return 加载结果（`Loaded` 时 `table` 合法；否则 `table` = 内置退化表）
 */
[[nodiscard]] inline SessionTableResult load_trading_session_table(dztrader::Database* db,
                                                                   std::string_view product_id,
                                                                   std::string_view exchange_id);

/**
 * @brief 构造「固定小节表」的注入 loader（测试/显式表注入用；内部面）
 *
 * 表按值捕获（约 200 字节）；两种结局只可能是 `Loaded`（表合法时）与 `Invalid`（表非法时，
 * 调用方据此降级并在诊断里看到非法）。传退化表即「强制退化口径」——与
 * {@link make_dependencies} 把退化表解释为「不注入」是两回事：本函数是显式注入点。
 *
 * @param table 要注入的小节表（调用方保证生命周期：按值拷贝，无悬垂）
 * @return 恒返回固定表的 loader
 */
[[nodiscard]] inline TradingSessionLoader make_fixed_session_loader(TradingSessionTable table) {
    const bool valid = table.valid();
    return [table, valid](dztrader::Database*, std::string_view, std::string_view) {
        SessionTableResult result;
        if (!valid) {
            result.status = SessionTableStatus::Invalid;
            result.message = "injected trading session table is not valid";
            return result;
        }
        result.status = SessionTableStatus::Loaded;
        result.table = table;
        return result;
    };
}

// ============================================================
// 三个内部依赖缝的聚合（A 的构造参数；生产入口用默认实现）
// ============================================================

/**
 * @brief BarStrategy 框架的内部依赖（测试注入点；不进公开承诺面）
 *
 *   - `session`：交易小节/竞价窗口来源，空 = 默认行情库实现（见上）；测试可注入
 *     fake 或固定表（{@link make_fixed_session_loader}）；
 *   - `history` / `metadata`：空 = 默认归档实现（见上）；测试注入 fake 后不需要真实归档库
 *     或行情库就能验证回放、冷启动降级、元数据失败路径（Seam B）；
 *   - `rollback_clock_ms`：18:00 回卷定时器的墙钟时刻（测试换成近未来时刻以确定性触发）。
 */
struct FrameworkDependencies {
    TradingSessionLoader session;       ///< 空 = {@link load_trading_session_table}
    HistoryBarLoader history;           ///< 空 = {@link query_archive_history}
    InstrumentMetadataLoader metadata;  ///< 空 = {@link load_archive_metadata}
    std::int32_t rollback_clock_ms = DEFAULT_ROLLBACK_CLOCK_MS;
};

/**
 * @brief 组装「只替换小节表/回卷时刻」的依赖聚合（其余走默认实现）
 *
 * 唯一的装配点：`BarStrategyManager` 的简化构造与 `run_bar_strategy_with(table, clock)` 都
 * 走它，避免同一份装配在头文件里出现两次。
 *
 * **退化表 = 「不注入」**：`degraded_trading_session_table()` 是「走默认数据源、数据源不可用
 * 时的降级形态」，不是一张可注入的固定表——把它当注入表会让生产入口（默认传退化表）永远
 * 读不到行情库。测试想强制退化口径时注入显式 loader（`make_fixed_session_loader` 传
 * 退化表即可）；想用真实/自定义表时传非退化表。
 *
 * @param session_table     交易小节与竞价窗口表（退化表 = 默认数据源）
 * @param rollback_clock_ms 每日回卷时刻（距午夜毫秒）
 * @return 依赖聚合（`history` / `metadata` 为空 → 默认归档实现）
 */
[[nodiscard]] inline FrameworkDependencies make_dependencies(
    const TradingSessionTable& session_table, std::int32_t rollback_clock_ms) {
    FrameworkDependencies dependencies;
    if (!is_degraded_session_table(session_table)) {
        dependencies.session = make_fixed_session_loader(session_table);
    }
    dependencies.rollback_clock_ms = rollback_clock_ms;
    return dependencies;
}

// ============================================================
// 默认实现的内部辅助
// ============================================================

namespace dependencies_internal {

/// @brief 默认历史查询在 `bars` 模式下回推起始日期时多给的天数（吸收周末/节假日）
inline constexpr std::int32_t HISTORY_QUERY_BACKOFF_MARGIN_DAYS = 5;

/// @brief 结果集关闭守卫（`dztrader::ResultSet` 是 C 句柄，异常路径也必须关）
class ResultSetGuard {
public:
    explicit ResultSetGuard(dztrader::ResultSet* results) noexcept
        : results_(results) {}
    ~ResultSetGuard() {
        if (results_ != nullptr) {
            dz_resultset_close(results_);
        }
    }
    ResultSetGuard(const ResultSetGuard&) = delete;
    ResultSetGuard& operator=(const ResultSetGuard&) = delete;
    ResultSetGuard(ResultSetGuard&&) = delete;
    ResultSetGuard& operator=(ResultSetGuard&&) = delete;

private:
    dztrader::ResultSet* results_ = nullptr;
};

/// @brief 按列名查列索引（不存在返回 nullopt；不依赖结果集的列序）
[[nodiscard]] inline std::optional<std::uint32_t> find_column(dztrader::ResultSet* results,
                                                              std::string_view name) {
    const std::uint32_t count = dz_resultset_column_count(results);
    for (std::uint32_t index = 0; index < count; ++index) {
        const char* column = dz_resultset_column_name(results, index);
        if (column != nullptr && std::string_view(column) == name) {
            return index;
        }
    }
    return std::nullopt;
}

/// @brief 读一列为 double（INT64 列自动宽化；类型不符时返回 0，由调用方按字段校验拒掉）
[[nodiscard]] inline double column_double(dztrader::ResultSet* results, std::uint32_t index) {
    if (dz_resultset_column_type(results, index) ==
        static_cast<std::int8_t>(dztrader::ColumnType::Int64)) {
        return static_cast<double>(dz_resultset_get_int64(results, index));
    }
    return dz_resultset_get_float64(results, index);
}

/// @brief 读一列为 int64（FLOAT64 列自动收窄，用于归档 bar 的整数字段）
[[nodiscard]] inline std::int64_t column_int64(dztrader::ResultSet* results, std::uint32_t index) {
    if (dz_resultset_column_type(results, index) ==
        static_cast<std::int8_t>(dztrader::ColumnType::Float64)) {
        return static_cast<std::int64_t>(dz_resultset_get_float64(results, index));
    }
    return dz_resultset_get_int64(results, index);
}

/// @brief 读一列为 string（NULL/缺列返回空串）
[[nodiscard]] inline std::string column_string(dztrader::ResultSet* results, std::uint32_t index) {
    const char* value = dz_resultset_get_string(results, index);
    return value == nullptr ? std::string{} : std::string{value};
}

/// @brief 解码一行归档 bar 所需的列索引（首次遍历前解析一次）
struct BarColumns {
    std::uint32_t date = 0;
    std::uint32_t begin_sec = 0;
    std::uint32_t open = 0;
    std::uint32_t high = 0;
    std::uint32_t low = 0;
    std::uint32_t close = 0;
    std::uint32_t volume = 0;
    std::uint32_t turnover = 0;
    std::uint32_t open_interest = 0;
    std::uint32_t cum_volume = 0;
    std::uint32_t cum_turnover = 0;
    std::optional<std::uint32_t> last_tick_sec;  ///< 缺失时按桶内最后一秒补
    std::optional<std::uint32_t> period_sec;     ///< 缺失时用查询周期
    std::optional<std::uint32_t> is_final;       ///< 缺失时按「最后一根 forming」补
};

/// @brief 解析必需列；缺任一返回 nullopt（调用方转 Failed + schema 诊断）
[[nodiscard]] inline std::optional<BarColumns> resolve_bar_columns(dztrader::ResultSet* results) {
    BarColumns columns;
    struct Required {
        std::string_view name;
        std::uint32_t* slot;
    };
    const Required required[] = {
        {"date", &columns.date},
        {"begin_sec", &columns.begin_sec},
        {"open", &columns.open},
        {"high", &columns.high},
        {"low", &columns.low},
        {"close", &columns.close},
        {"volume", &columns.volume},
        {"turnover", &columns.turnover},
        {"open_interest", &columns.open_interest},
        {"cum_volume", &columns.cum_volume},
        {"cum_turnover", &columns.cum_turnover},
    };
    for (const Required& column : required) {
        const auto index = find_column(results, column.name);
        if (!index.has_value()) {
            return std::nullopt;
        }
        *column.slot = *index;
    }
    columns.last_tick_sec = find_column(results, "last_tick_sec");
    columns.period_sec = find_column(results, "period_sec");
    columns.is_final = find_column(results, "is_final");
    return columns;
}

}  // namespace dependencies_internal

/**
 * @brief 默认合约元数据来源实现（见 {@link load_archive_metadata} 的契约说明）
 */
[[nodiscard]] inline MetadataResult load_archive_metadata(dztrader::Database* db,
                                                          std::string_view instrument_id) {
    MetadataResult result;
    if (db == nullptr) {
        result.status = MetadataStatus::SourceUnavailable;
        result.message = "database handle unavailable";
        return result;
    }
    const std::string id(instrument_id);
    dztrader::ResultSet* results = dz_db_query_instruments(
        db, id.c_str(), "instrument_id,exchange_id,contract_size,price_tick,product_id");
    if (results == nullptr) {
        result.status = MetadataStatus::SourceUnavailable;
        result.message = dz_errmsg();
        return result;
    }
    const dependencies_internal::ResultSetGuard guard(results);
    if (dz_resultset_status(results) != 0) {
        result.status = MetadataStatus::SourceUnavailable;
        result.message = dz_errmsg();
        return result;
    }
    if (!dz_resultset_next(results)) {
        result.status = MetadataStatus::Missing;
        result.message = "no metadata row for instrument " + id;
        return result;
    }
    const auto exchange_column = dependencies_internal::find_column(results, "exchange_id");
    const auto multiple_column = dependencies_internal::find_column(results, "contract_size");
    const auto tick_column = dependencies_internal::find_column(results, "price_tick");
    // product_id 是交易小节品种级查找键（可空：股票等无品种的行留 NULL/空串）
    const auto product_column = dependencies_internal::find_column(results, "product_id");
    if (!exchange_column.has_value() || !multiple_column.has_value() || !tick_column.has_value() ||
        !product_column.has_value()) {
        result.status = MetadataStatus::Invalid;
        result.message = "required instrument metadata columns are missing";
        return result;
    }
    result.spec.exchange_id = dependencies_internal::column_string(results, *exchange_column);
    result.spec.product_id = dependencies_internal::column_string(results, *product_column);
    result.spec.volume_multiple = dependencies_internal::column_double(results, *multiple_column);
    result.spec.price_tick = dependencies_internal::column_double(results, *tick_column);

    if (result.spec.exchange_id.empty()) {
        result.status = MetadataStatus::Invalid;
        result.message = "instrument metadata invalid: exchange_id is empty";
        return result;
    }
    if (!(result.spec.volume_multiple > 0.0) || !std::isfinite(result.spec.volume_multiple)) {
        result.status = MetadataStatus::Invalid;
        result.message = "instrument metadata invalid: contract_size is not positive";
        return result;
    }
    if (!(result.spec.price_tick > 0.0) || !std::isfinite(result.spec.price_tick)) {
        result.status = MetadataStatus::Invalid;
        result.message = "instrument metadata invalid: price_tick is not positive";
        return result;
    }
    result.status = MetadataStatus::Loaded;
    return result;
}

/**
 * @brief 默认历史 bar 来源实现（见 {@link query_archive_history} 的契约说明）
 */
[[nodiscard]] inline HistoryQueryResult query_archive_history(dztrader::Database* db,
                                                              const HistoryQuery& query) {
    HistoryQueryResult result;
    if (db == nullptr) {
        result.status = HistoryStatus::Unavailable;
        result.message = "archive database unavailable";
        return result;
    }
    // 起始日期：`warmup_from` 直接用；`bars` 模式按每日 bar 数下限回推（多给几天余量吸收
    // 周末/节假日，查询后再裁剪到最近 N 根）；两者都没有时按 0 = 不限定（理论不可达）。
    dztrader::Date start_date = dztrader::Date::INVALID;
    if (query.warmup_from.has_value()) {
        start_date = *query.warmup_from;
    } else if (query.warmup_bars.value_or(0) > 0) {
        const std::int64_t seconds =
            static_cast<std::int64_t>(*query.warmup_bars) * query.period_sec;
        const std::int64_t days =
            (seconds + 86399) / 86400 + dependencies_internal::HISTORY_QUERY_BACKOFF_MARGIN_DAYS;
        const Date today = DateTime::local_now().date();
        start_date = dztrader::Date{today.days_since_epoch() - static_cast<std::int32_t>(days)};
    }
    const std::string id(query.instrument_id);
    dztrader::ResultSet* results = dz_db_query_bar(
        db, id.c_str(), query.period_sec, static_cast<std::int8_t>(dztrader::AdjustType::None),
        start_date.days_since_epoch(), 0);
    if (results == nullptr) {
        const std::int32_t code = dz_errcode();
        if (code == static_cast<std::int32_t>(dztrader::ErrorCode::NotImplemented)) {
            // 归档域未实现是 v1 的**正常状态**：按「无历史」降级，调用方打 WARN 后冷启动。
            // 消息原样沿用 SDK 的 `dz_errmsg()`（错误措辞归 SDK 契约），不再往里拼 k=v——
            // 外层诊断已有 `status=source_unavailable`，内嵌第二个 status 只会让日志解析歧义。
            result.status = HistoryStatus::Unavailable;
            result.message = dz_errmsg();
        } else {
            result.status = HistoryStatus::Failed;
            result.message = dz_errmsg();
        }
        return result;
    }
    const dependencies_internal::ResultSetGuard guard(results);
    if (dz_resultset_status(results) != 0) {
        result.status = HistoryStatus::Failed;
        result.message = dz_errmsg();
        return result;
    }
    const auto columns = dependencies_internal::resolve_bar_columns(results);
    if (!columns.has_value()) {
        // schema 与解码不匹配：归档域落地时必须与契约同步修这里（不是「无历史」）
        result.status = HistoryStatus::Failed;
        result.message = "archive bar schema mismatch: required columns are missing";
        return result;
    }
    if (!columns->is_final.has_value()) {
        result.message = "archive bar is_final column absent; last bar assumed forming";
    }
    while (dz_resultset_next(results)) {
        bar::Bar bar{};
        bar.date = dztrader::Date{
            static_cast<std::int32_t>(dependencies_internal::column_int64(results, columns->date))};
        bar.begin_sec = static_cast<std::int32_t>(
            dependencies_internal::column_int64(results, columns->begin_sec));
        bar.period_sec = columns->period_sec.has_value()
                             ? static_cast<std::int32_t>(dependencies_internal::column_int64(
                                   results, *columns->period_sec))
                             : query.period_sec;
        bar.last_tick_sec = columns->last_tick_sec.has_value()
                                ? static_cast<std::int32_t>(dependencies_internal::column_int64(
                                      results, *columns->last_tick_sec))
                                : bar.begin_sec + bar.period_sec - 1;
        bar.open = dependencies_internal::column_double(results, columns->open);
        bar.high = dependencies_internal::column_double(results, columns->high);
        bar.low = dependencies_internal::column_double(results, columns->low);
        bar.close = dependencies_internal::column_double(results, columns->close);
        bar.volume = dependencies_internal::column_int64(results, columns->volume);
        bar.turnover = dependencies_internal::column_double(results, columns->turnover);
        bar.open_interest = dependencies_internal::column_int64(results, columns->open_interest);
        bar.cum_volume = dependencies_internal::column_int64(results, columns->cum_volume);
        bar.cum_turnover = dependencies_internal::column_double(results, columns->cum_turnover);
        bar.is_final = columns->is_final.has_value()
                           ? dependencies_internal::column_int64(results, *columns->is_final) != 0
                           : true;
        result.bars.push_back(bar);
    }
    if (!columns->is_final.has_value() && !result.bars.empty()) {
        // 缺失 is_final 的约定：最后一根视为 forming（组件文档 §5.3），其余按已收
        result.bars.back().is_final = false;
    }
    result.status = HistoryStatus::Loaded;
    // 裁剪为最近 N 根（查询层未按 LIMIT 时在这里兜底；幂等）
    if (query.warmup_bars.has_value() &&
        result.bars.size() > static_cast<std::size_t>(*query.warmup_bars)) {
        const auto excess = static_cast<std::ptrdiff_t>(
            result.bars.size() - static_cast<std::size_t>(*query.warmup_bars));
        result.bars.erase(result.bars.begin(), result.bars.begin() + excess);
    }
    return result;
}

// ============================================================
// 接缝 3 的默认实现（行情库；ADR 0018 决策 2/3）
// ============================================================

/**
 * @brief 把 C API 的定长表搬成框架 POD（字段语义相同，只做容器层拷贝）
 *
 * C API 已经完成墙钟秒→交易日内秒的换算与结构校验（`TradingSessionTable::valid()`），
 * 这里不再二次解释，只拷 `count` 与有效项，避免两份换算逻辑。
 */
[[nodiscard]] inline TradingSessionTable session_table_from_c(
    const dztrader::TradingSessionTable& raw) noexcept {
    TradingSessionTable table;
    table.session_count = raw.session_count;
    for (std::int32_t i = 0; i < raw.session_count; ++i) {
        table.sessions[i] = TradingSession{
            .begin_sec = raw.sessions[i].begin_sec,
            .end_sec = raw.sessions[i].end_sec,
        };
    }
    table.auction_count = raw.auction_count;
    for (std::int32_t i = 0; i < raw.auction_count; ++i) {
        table.auctions[i] = AuctionWindow{
            .kind = raw.auctions[i].kind == dztrader::AuctionKind::Open ? AuctionKind::Open
                                                                        : AuctionKind::Close,
            .session_index = raw.auctions[i].session_index,
            .begin_sec = raw.auctions[i].begin_sec,
            .end_sec = raw.auctions[i].end_sec,
        };
    }
    return table;
}

/**
 * @brief 默认交易小节表来源（见 {@link load_trading_session_table} 的契约说明）
 *
 * 只经 SDK 公开 C API 取数：framework 是 header-only，策略可执行文件只链接 SDK 动态库，
 * 因此这里必须经句柄参数走 C API（#650 起该查询与合约查询同形，收 `dztrader::Database*`）。
 */
[[nodiscard]] inline SessionTableResult load_trading_session_table(dztrader::Database* db,
                                                                   std::string_view product_id,
                                                                   std::string_view exchange_id) {
    SessionTableResult result;
    const std::string product(product_id);
    const std::string exchange(exchange_id);
    if (db == nullptr) {
        // 调用方没有可用句柄：数据源不可用（与库不存在同口径，均为部署级降级）。
        result.status = SessionTableStatus::SourceUnavailable;
        result.message = "database handle unavailable";
        return result;
    }
    dztrader::TradingSessionTable raw{};
    const std::int32_t status =
        dz_db_query_trading_sessions(db, product_id.empty() ? nullptr : product.c_str(),
                                     exchange_id.empty() ? nullptr : exchange.c_str(), &raw);
    switch (static_cast<dztrader::TradingSessionQueryStatus>(status)) {
        case dztrader::TradingSessionQueryStatus::Loaded:
            result.status = SessionTableStatus::Loaded;
            result.table = session_table_from_c(raw);
            return result;
        case dztrader::TradingSessionQueryStatus::Missing:
            result.status = SessionTableStatus::Missing;
            result.message =
                "no trading session table for product " + product + " or exchange " + exchange;
            return result;
        case dztrader::TradingSessionQueryStatus::Invalid:
            result.status = SessionTableStatus::Invalid;
            result.message =
                "trading session table invalid for product " + product + " or exchange " + exchange;
            return result;
        default:
            result.status = SessionTableStatus::SourceUnavailable;
            result.message = "market database unavailable";
            return result;
    }
}

}  // namespace bar_strategy_internal

}  // namespace dztrader

#endif  // DZTRADER_BAR_STRATEGY_DEPENDENCIES_H_
