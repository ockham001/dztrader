/**
 * @file instruments_internal.h
 * @brief `instruments` 表表示层编码的**内部共享件**（跨翻译单元；不对外安装）
 *
 * `instruments.cpp`（写端校验 / 行绑定）与 `instrument_import.cpp`（导入应用逻辑）必须用同一
 * 份日期哨兵 / 日期文本 / 枚举文本的编码与解析规则——两处各写一份就会写出形状不同的行
 * （ADR 0082 决策 1 的同一条理由）。这些符号不属于对外契约面（`instruments.h` 已有
 * `InstrumentRecord` / `reject reason` / `bind_instrument` 的公开面），因此放 `src/` 内部头，
 * 命名空间按 AGENTS §四用 `instruments_internal`。
 *
 * 语义单源：《帧契约：合约信息》§4.1 的 A/B/C 三类字段与 §4.2 的哨兵视为空规则。
 */
#ifndef DZTRADER_MARKETSTORE_INSTRUMENTS_INTERNAL_H_
#define DZTRADER_MARKETSTORE_INSTRUMENTS_INTERNAL_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <dztrader/types.h>           // dztrader::OptionType::Call / dztrader::OptionType::Put
#include <dztrader/date_time/date.h>  // Date（dztrader::Date 天数 <-> 日期）

namespace dztrader::marketstore::instruments_internal {

/// B 类哨兵文本（契约 instrument §4.1 / §4.2）：`dztrader::Date` 的 NA（<=0）绝不落 1970-01-01。
inline constexpr std::string_view kListDateNaText = "1900-01-01";
inline constexpr std::string_view kLastTradeDateNaText = "9999-12-31";

/// 提供商侧的「未退市」哨兵（契约 instrument §4.2）：与 B 类哨兵一样按「空」处理、可被补。
inline constexpr std::string_view kNotDelistedNaText = "2038-01-01";

/// 上述哨兵对应的 `dztrader::Date` 天数（判空用；日期列在库里是 TEXT，比较前先归一到天数）。
inline constexpr std::int32_t kListDateNaDays = dztrader::Date{1900, 1, 1}.days_since_epoch();
inline constexpr std::int32_t kLastTradeDateNaDays =
    dztrader::Date{9999, 12, 31}.days_since_epoch();
inline constexpr std::int32_t kNotDelistedNaDays = dztrader::Date{2038, 1, 1}.days_since_epoch();

/// `dztrader::Date` 天数 -> `YYYY-MM-DD` 文本，**不处理哨兵**：`days <= 0` 只按普通日期外推。
/// 需要哨兵的调用方走下面 `date_text_or_sentinel`，外部调用方走公开面的按列具名入口。
[[nodiscard]] std::string format_date_dash(std::int32_t days);

/// B 类日期列编码：`days <= 0` 落给定哨兵文本，否则落 `YYYY-MM-DD`
[[nodiscard]] std::string date_text_or_sentinel(std::int32_t days, std::string_view sentinel);

/// epoch ms -> UTC ISO8601（`YYYY-MM-DDTHH:MM:SSZ`；契约 §4 的 `updated_at` 表示）
[[nodiscard]] std::string format_utc_iso8601(std::int64_t epoch_ms);

/// `YYYY-MM-DD` 文本 -> `dztrader::Date` 天数；形状不符返回 `std::nullopt`（调用方按「空」处理）
[[nodiscard]] std::optional<std::int32_t> parse_date_days(std::string_view text) noexcept;

/// `YYYY-MM-DDTHH:MM:SSZ`（契约 §4 的 `updated_at` 表示）-> epoch ms；
/// 形状不符返回 `std::nullopt`（读端只把它当观测列，不因此失败）
[[nodiscard]] std::optional<std::int64_t> parse_utc_iso8601_epoch_ms(
    std::string_view text) noexcept;

/// 日期列「空」判定（契约 instrument §4.2「哨兵视为空」）：`days <= 0` 或哨兵天数。
///
/// 三类哨兵对两个日期列都成立：`1900-01-01`（无限制上市日）、`9999-12-31`（无限制最后
/// 交易日）与提供商侧 `2038-01-01`（未退市）——按「空」处理才可被补缺模式填充。
[[nodiscard]] bool is_empty_date_days(std::int32_t days) noexcept;

/// C 类期权类型文本 -> `dztrader::OptionType`（`call` / `put`；其它文本或空 -> 0 = 非期权/未知）
[[nodiscard]] std::int32_t option_type_from_text(std::string_view text) noexcept;

/// `dztrader::OptionType` -> C 类文本（`call` / `put`；非期权由调用方落 NULL，不调用本函数）
[[nodiscard]] std::string_view option_type_text(std::int32_t option_type) noexcept;

}  // namespace dztrader::marketstore::instruments_internal

#endif  // DZTRADER_MARKETSTORE_INSTRUMENTS_INTERNAL_H_
