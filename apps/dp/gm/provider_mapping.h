/**
 * @file provider_mapping.h
 * @brief 掘金量化提供商字段 → 合约暂存行的映射（#819；契约 instrument §4 / §4.2 / §5 / §6）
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
 * - **交易所名双向显式映射**（#855；契约 §5）：提供商用自己的命名（掘金 v1：`SHSE` 对应平台
 *   `SSE`，其余同名）。映射归本层（提供商事实），交易所注册表仍逐字节匹配；未登记 /
 *   未映射 fail-closed——请求方向不把平台 id 原样发给提供商，响应方向按
 *   `unsupported_exchange` 跳过。
 * - **品类按行判定**（#855；契约 §6）：整批行不再共用一个「本次请求的品类」；每行按自己的
 *   证券类型码（`sec_type1` 大类 + `sec_type2` 细分）决定 `product_class`。同一大类下语义
 *   不同的细分必须分开（基金大类含 ETF / LOF / REITs；债券大类含可转债与国债逆回购）；
 *   判不出的细分**跳过**（`unsupported_product_class`），不写 `unknown`。
 * - **虚拟合约必须剔除**：提供商 `sec_type1=1040` 里含 659 个「主力/连一/连二…」虚拟合约
 *   （`sec_type=10`），它们不是可交易合约，且不同变体共用同一 `sec_id`（会撞暂存表主键
 *   `(batch_id, instrument_id)`）。排除条件**按类型判**，并保留「原生代码含数字」启发式作为
 *   额外保险（两者取或）。
 * - **期货的 `underlying_symbol` 是品种级**（如 `SHFE.rb2701` 的 `underlying_symbol` 是
 *   `SHFE.RB`），不是合约标的——契约 §5 要求非期权行 `underlying_id` 必须为 NULL，映射时忽略。
 */
#ifndef DZTRADER_DP_GM_PROVIDER_MAPPING_H_
#define DZTRADER_DP_GM_PROVIDER_MAPPING_H_

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <dztrader/marketstore/instruments.h>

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
    std::string exchange;           ///< 提供商交易所，如 `SHFE` / `SHSE`（**提供商侧名称**）
    std::string sec_name;           ///< 合约名（UTF-8）
    std::string listed_date;        ///< `YYYY-MM-DD HH:MM:SS+08:00`（只取前 10 字符）
    std::string delisted_date;      ///< 同上；无限制 = `2038-01-01`
    std::string option_type;        ///< 提供商原始字段（形态未实测：本账号无期权数据）
    std::string call_or_put;        ///< 提供商原始字段（看涨/看跌标记）
    std::string underlying_symbol;  ///< 期权标的（期货行为品种级 `SHFE.RB`，忽略）
    double price_tick = 0;          ///< 最小变动价位

    // ---- 行级证券类型码（SymbolInfo；#855 逐行品类判定的输入）----
    /// 证券品种大类（复合码）：1010 股票 / 1020 基金 / 1030 债券 / 1040 期货 / 1050 期权 /
    /// 1060 指数 / 1070 板块（`docs/components/dzdp_gm.md` §9.1 全量探针）。
    std::int64_t sec_type1 = 0;
    /// 证券品种细类：101001 A 股 / 101002 B 股 / 102001 ETF / 102002 LOF /
    /// 102003 传统封闭式 / 102004 ETF 联接 / 102007 其他场内份额 / 102009 REITs /
    /// 103001 可转债 / 103008 国债逆回购 / 104001 股指期货 / 104003 商品期货 /
    /// 104006 国债期货 / 105001 股票期权 / 105002 指数期权 / 105003 商品期权。
    std::int64_t sec_type2 = 0;
    /// 掘金证券类型-兼容（`SecurityType` 枚举）：1 股票 / 2 基金 / 3 指数 / 4 期货 /
    /// 5 期权 / 7 债券兼容码（逆回购落这里）/ 8 可转债 / **10 虚拟（连续）合约**。
    std::int32_t sec_type = 0;
    /// 板块（细分内的再分类；本层透传、不参与判定——概念板块的 `board` 实测恒 0）。
    std::int64_t board = 0;

    // ---- 日频字段（SymbolContent）----
    bool has_daily = false;     ///< 是否有日频快照（缺失 = 该合约无日频数据）
    double multiplier = 0;      ///< 合约乘数（`SymbolContent.multiplier`，long long）
    double margin_ratio = 0;    ///< 保证金率（`SymbolContent.margin_ratio`）
    double exercise_price = 0;  ///< 行权价（`SymbolContent.exercise_price`；期权行权价来源）
    std::string trade_date;     ///< 快照交易日（`YYYY-MM-DD...`；仅诊断用）
};

/// 交易所别名一行：平台交易所 id ↔ 提供商侧名称（契约 instrument §5：双向、归提供商映射层，
/// **不在交易所注册表里**）。
struct ProviderExchangeAlias {
    std::string_view platform_id;    ///< 平台注册表值（`SSE`）
    std::string_view provider_name;  ///< 提供商侧名称（掘金 `SHSE`）
};

namespace provider_mapping_internal {

/// 交易所别名表（v1 掘金：`SHSE ↔ SSE`，其余同名）。
///
/// 表的**键集合**就是导入路径支持的平台交易所集合（9 家）；与 `libs/core` 注册表的一致性
/// 由 `provider_mapping_test.cpp` **双向**钉住（注册表 ⊆ 表、表 ⊆ 注册表）。重复行会让查表
/// 静默只命中第一行，故有编译期唯一性守卫。
inline constexpr ProviderExchangeAlias kProviderExchangeAliases[] = {
    {"SHFE", "SHFE"}, {"INE", "INE"},  {"CFFEX", "CFFEX"}, {"DCE", "DCE"}, {"CZCE", "CZCE"},
    {"GFEX", "GFEX"}, {"SSE", "SHSE"}, {"SZSE", "SZSE"},   {"BSE", "BSE"},
};

constexpr bool alias_rows_are_unique() noexcept {
    for (std::size_t i = 0; i < std::size(kProviderExchangeAliases); ++i) {
        for (std::size_t j = i + 1; j < std::size(kProviderExchangeAliases); ++j) {
            if (kProviderExchangeAliases[i].platform_id ==
                    kProviderExchangeAliases[j].platform_id ||
                kProviderExchangeAliases[i].provider_name ==
                    kProviderExchangeAliases[j].provider_name) {
                return false;
            }
        }
    }
    return true;
}

static_assert(alias_rows_are_unique(), "provider exchange alias rows must be unique");

}  // namespace provider_mapping_internal

/// 只读视图：导入路径支持的平台交易所 ↔ 提供商侧名称（契约 §5 的唯一别名表；顺序 = 声明序）。
[[nodiscard]] std::span<const ProviderExchangeAlias> provider_exchange_aliases() noexcept;

/// 平台交易所 id → 提供商侧名称（请求方向）；未登记返回**空串**（fail-closed，不归一化、不猜）。
[[nodiscard]] std::string_view map_platform_exchange_to_provider(
    std::string_view platform_id) noexcept;

/// 提供商侧名称 → 平台交易所 id（响应方向）；未登记返回**空串**（fail-closed）。
[[nodiscard]] std::string_view map_provider_exchange_to_platform(
    std::string_view provider_name) noexcept;

/// 行级品类判定的规则行：**两级同时使用**（大类 + 细分）。
struct ProviderProductClassRule {
    std::int64_t sec_type1 = 0;      ///< 证券品种大类
    std::int64_t sec_type2 = 0;      ///< 细类；`0` = 该大类所有细分（细分不改变字典值时）
    std::string_view product_class;  ///< 平台品类字典值（契约 §6 的 18 值之一）
};

/// 行级品类判定（契约 instrument §6）：返回 `kInstrumentProductClasses` 里的 token；
/// 判不出（大类不在导入范围 / 细分未登记 / 无类型码）返回 `nullopt`——调用方跳过
/// `unsupported_product_class`，不写 `unknown`，也不猜。
[[nodiscard]] std::optional<std::string_view> map_provider_product_class(
    const ProviderRow& row) noexcept;

/// 跳过原因码（契约 rest §2.12.3 的**五码闭合词表**）。用枚举而不是裸字符串，保证实现不会
/// 写入词表外的兜底 token（旧实现的 `"unmapped"` 兜底已删除）。
enum class ProviderSkipReason : std::uint8_t {
    UnsupportedExchange,      ///< `unsupported_exchange`：提供商交易所名未映射 / 未登记
    VirtualContract,          ///< `virtual_contract`：虚拟 / 连续合约（不可交易）
    UnsupportedProductClass,  ///< `unsupported_product_class`：该行类型码无对应字典值 / 本期不覆盖
    MissingInstrumentId,      ///< `missing_instrument_id`：行内取不到原生代码
    OptionTypeUnresolved,     ///< `option_type_unresolved`：期权看涨 / 看跌判定不出
};

/// 跳过原因码 → 契约 rest §2.12.3 的机器码（`batch.skipped` 的键）。
[[nodiscard]] const char* provider_skip_reason_token(ProviderSkipReason reason) noexcept;

/// 映射结果：`record` 有值 = 可写暂存行；否则 `skip_reason` 是**跳过原因码**（枚举式、
/// 闭合词表；`record` 与 `skip_reason` 恰有一个有值）。
struct MappedRecordResult {
    std::optional<marketstore::InstrumentRecord> record;
    std::optional<ProviderSkipReason> skip_reason;
};

/// 解析 `YYYY-MM-DD` 前缀（`2026-12-11` / `2026-12-11 00:00:00+08:00` 都接受）为
/// `dztrader::Date` 天数；格式非法或日期非法返回 `nullopt`。实现委托 marketstore 的
/// `instrument_parse_date_text()`（与合约表写端共用同一份日期解析）。
[[nodiscard]] std::optional<std::int32_t> parse_iso_date_prefix(std::string_view text);

/// 提供商日期文本 → `dztrader::Date` 天数；`0` = NA（空串 / 非法 / 无限制哨兵
/// `1900-01-01`、`2038-01-01`、`9999-12-31`——契约 §4.2 规定这些一律视为空；
/// 哨兵判定走 marketstore 的 `instrument_date_is_na()`，不在此另立一份）。
[[nodiscard]] std::int32_t provider_date_to_days(std::string_view text);

/// 拆提供商 `symbol`（`SHFE.rb2701`）为交易所 + 原生代码；形态不符返回 false。
[[nodiscard]] bool split_provider_symbol(std::string_view symbol,
                                         std::string& exchange,
                                         std::string& native_id);

/// 取一行的（提供商侧交易所，原生代码）：优先 `sec_id`，缺失时从 `symbol` 拆；任一为空返回 false。
[[nodiscard]] bool provider_row_native_id(const ProviderRow& row,
                                          std::string& exchange,
                                          std::string& native_id);

/// 原生代码是否真实可交易合约：含 ASCII 数字（虚拟/连续合约无月份数字）。
///
/// 这是**额外保险**（#817 实测 659/659 虚拟合约无数字）；主判据是类型码
/// （{@link provider_row_is_virtual_contract} 两者取或）。
[[nodiscard]] bool provider_native_id_is_real_contract(std::string_view native_id) noexcept;

/// 该行是否虚拟 / 连续合约：类型码 `sec_type == 10` **或** 原生代码不含 ASCII 数字
/// （两者取或；含从 `symbol` 拆原生代码的回退）。
[[nodiscard]] bool provider_row_is_virtual_contract(const ProviderRow& row);

/// 期权看涨/看跌标记 → `dztrader::OptionType::Call` / `dztrader::OptionType::Put`；无法判定返回
/// `0`（不猜）。
///
/// 先看 `call_or_put`（语义字段），再看 `option_type`（不同提供商填法不同）；接受
/// `c`/`call`/`看涨` 与 `p`/`put`/`看跌`（大小写不敏感）。
[[nodiscard]] std::int32_t map_provider_option_type(std::string_view option_type,
                                                    std::string_view call_or_put);

/// 提供商期权标的标识 → 平台 `underlying_id`（契约 §5 命名空间规则：国内期货所不加后缀，
/// 其余交易所加 `.交易所id`）。`underlying_symbol` 里的交易所是**提供商侧名称**，先经显式
/// 映射换成平台 id；空串 / 无法判定返回空串（留给应用层拒行，不填占位值）。
[[nodiscard]] std::string map_provider_underlying_id(std::string_view underlying_symbol,
                                                     std::string_view option_exchange);

/// 一行 → 暂存记录（{@link MappedRecordResult}）。
///
/// `product_class` **按行判定**（类型码），不再取「本次请求的品类」；期权行额外解析
/// `option_type` / `option_strike` / `underlying_id`。
[[nodiscard]] MappedRecordResult map_provider_row(const ProviderRow& row);

}  // namespace dztrader::dp::gm

#endif  // DZTRADER_DP_GM_PROVIDER_MAPPING_H_
