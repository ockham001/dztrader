/**
 * @file provider_mapping.h
 * @brief 掘金量化提供商字段 → 合约暂存行的映射（#819；契约 instrument §4 / §4.2 / §5）
 *
 * ## 输入是「两趟合并后的行」
 *
 * 静态字段一趟（`get_symbol_infos` → `SymbolInfo`）、日频字段一趟（`get_symbols_by_date` →
 * `SymbolContent`，含 `multiplier` / `margin_ratio` / `exercise_price`），两趟按提供商
 * `symbol` 合并后填入 {@link ProviderRow}。本层是**纯函数**：不碰 SDK、不碰数据库。
 *
 * ## 映射纪律
 *
 * - **映射不了的字段不填占位值**：`product_id` / `step_size` / `updated_at` 留在暂存行为 NULL，
 *   由导入应用层（`marketstore::apply_instrument_import`）按契约 §4.2 / §5.2 补齐或拒行；
 *   本层不做 `product_id` 重建、不做郑商所规范化——那两条规则在应用层**只有一份实现**
 *   （ADR 0082 决策 1），取数侧重复实现会让「同一编码规则两处漂移」。
 * - **虚拟合约必须剔除**：提供商 `sec_type1=1040` 里含 659 个「主力/连一/连二…」虚拟合约
 *   （`sec_id` 无月份数字，如 `IC` / `IF00`），它们不是可交易合约，且不同变体共用同一
 *   `sec_id`（会撞暂存表主键 `(batch_id, instrument_id)`）。识别规则见
 *   {@link provider_row_native_id}：`sec_id` 含 ASCII 数字 = 真实合约（#817 实测 659/659
 * 全无数字）。
 * - **期货的 `underlying_symbol` 是品种级**（如 `SHFE.rb2701` 的 `underlying_symbol` 是
 *   `SHFE.RB`），不是合约标的——契约 §5 要求非期权行 `underlying_id` 必须为 NULL，映射时忽略。
 */
#ifndef DZTRADER_DP_GM_PROVIDER_MAPPING_H_
#define DZTRADER_DP_GM_PROVIDER_MAPPING_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <dztrader/marketstore/instruments.h>

#include "fetch_options.h"

namespace dztrader::dp::gm {

/// 提供商一行（两趟按 `symbol` 合并后的平台无关表示）。
///
/// 字段命名与 `gmdef.h` 的 `SymbolInfo` / `SymbolContent` 对应：静态字段来自
/// `get_symbol_infos`，日频字段来自 `get_symbols_by_date`（日频行内嵌的 `info` 同样带静态
/// 字段，合并时以其补齐静态趟缺失的行）。
struct ProviderRow {
    // ---- 静态字段（SymbolInfo）----
    std::string symbol;             ///< 提供商标识，如 `SHFE.rb2701`
    std::string sec_id;             ///< 提供商原生代码，如 `rb2701`
    std::string exchange;           ///< 提供商交易所，如 `SHFE`
    std::string sec_name;           ///< 合约名（UTF-8）
    std::string listed_date;        ///< `YYYY-MM-DD HH:MM:SS+08:00`（只取前 10 字符）
    std::string delisted_date;      ///< 同上；无限制 = `2038-01-01`
    std::string option_type;        ///< 提供商原始字段（形态未实测：本账号无期权数据）
    std::string call_or_put;        ///< 提供商原始字段（看涨/看跌标记）
    std::string underlying_symbol;  ///< 期权标的（期货行为品种级 `SHFE.RB`，忽略）
    double price_tick = 0;          ///< 最小变动价位

    // ---- 日频字段（SymbolContent）----
    bool has_daily = false;     ///< 是否有日频快照（缺失 = 该合约无日频数据）
    double multiplier = 0;      ///< 合约乘数（`SymbolContent.multiplier`，long long）
    double margin_ratio = 0;    ///< 保证金率（`SymbolContent.margin_ratio`）
    double exercise_price = 0;  ///< 行权价（`SymbolContent.exercise_price`；期权行权价来源）
    std::string trade_date;     ///< 快照交易日（`YYYY-MM-DD...`；仅诊断用）
};

/// 映射结果：`record` 有值 = 可写暂存行；否则 `skip_reason` 是**跳过的原因短码**
/// （`virtual_contract` / `missing_instrument_id` / `unsupported_exchange` /
/// `option_type_unresolved`；枚举式、无空格，供计数与日志）。
struct MappedRecordResult {
    std::optional<marketstore::InstrumentRecord> record;
    const char* skip_reason = nullptr;
};

/// 解析 `YYYY-MM-DD` 前缀（`2026-12-11` / `2026-12-11 00:00:00+08:00` 都接受）为
/// `DzDate` 天数；格式非法或日期非法返回 `nullopt`。实现委托 marketstore 的
/// `instrument_parse_date_text()`（与合约表写端共用同一份日期解析）。
[[nodiscard]] std::optional<std::int32_t> parse_iso_date_prefix(std::string_view text);

/// 提供商日期文本 → `DzDate` 天数；`0` = NA（空串 / 非法 / 无限制哨兵
/// `1900-01-01`、`2038-01-01`、`9999-12-31`——契约 §4.2 规定这些一律视为空；
/// 哨兵判定走 marketstore 的 `instrument_date_is_na()`，不在此另立一份）。
[[nodiscard]] std::int32_t provider_date_to_days(std::string_view text);

/// 拆提供商 `symbol`（`SHFE.rb2701`）为交易所 + 原生代码；形态不符返回 false。
[[nodiscard]] bool split_provider_symbol(std::string_view symbol,
                                         std::string& exchange,
                                         std::string& native_id);

/// 取一行的（交易所，原生代码）：优先 `sec_id`，缺失时从 `symbol` 拆；任一为空返回 false。
[[nodiscard]] bool provider_row_native_id(const ProviderRow& row,
                                          std::string& exchange,
                                          std::string& native_id);

/// 原生代码是否真实可交易合约：含 ASCII 数字（虚拟/连续合约无月份数字）。
///
/// 取数与测试共用这一份判定：`provider_row_is_real_contract()` 只负责先从行里取原生代码。
[[nodiscard]] bool provider_native_id_is_real_contract(std::string_view native_id) noexcept;

/// 该行是否真实可交易合约（{@link provider_native_id_is_real_contract} 的行级入口）。
[[nodiscard]] bool provider_row_is_real_contract(const ProviderRow& row);

/// 期权看涨/看跌标记 → `DZ_OPTION_CALL` / `DZ_OPTION_PUT`；无法判定返回 `0`（不猜）。
///
/// 先看 `call_or_put`（语义字段），再看 `option_type`（不同提供商填法不同）；接受
/// `c`/`call`/`看涨` 与 `p`/`put`/`看跌`（大小写不敏感）。
[[nodiscard]] std::int32_t map_provider_option_type(std::string_view option_type,
                                                    std::string_view call_or_put);

/// 提供商期权标的标识 → 平台 `underlying_id`（契约 §5 命名空间规则：国内期货所不加后缀，
/// 其余交易所加 `.交易所id`）。空串 / 无法判定返回空串（留给应用层拒行，不填占位值）。
[[nodiscard]] std::string map_provider_underlying_id(std::string_view underlying_symbol,
                                                     std::string_view option_exchange);

/// 一行 → 暂存记录（{@link MappedRecordResult}）。
///
/// @param row 两趟合并后的提供商行
/// @param product_class 本次取数的品类（决定 `product_class` 列与期权字段映射）
[[nodiscard]] MappedRecordResult map_provider_row(const ProviderRow& row,
                                                  FetchProductClass product_class);

}  // namespace dztrader::dp::gm

#endif  // DZTRADER_DP_GM_PROVIDER_MAPPING_H_
