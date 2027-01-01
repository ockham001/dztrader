/**
 * @file instruments.cpp
 * @brief `instruments` 表声明 + 写端契约校验 + 行绑定实现（归属行情存储层；#646）
 *
 * 三部分的来源与纪律：
 * - 表声明从 `dztdstore`（交易库 schema）整体迁入——行情表不再属于交易域（ADR 0073 决策 1）；
 * - 契约校验与行绑定从 `apps/ctp/td/td_persist_rows.cpp` 迁入——将来多数据提供商写同一份
 *   字典时，拒绝原因与编码规则必须只有一份（ADR 0073 决策 1）；
 * - 校验的判定顺序与拒绝原因短码逐条保持迁移前一致（#646 AC），迁移不改运行时行为。
 */
#include <dztrader/marketstore/instruments.h>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <format>
#include <string>
#include <string_view>

#include <spdlog/spdlog.h>

#include <SQLiteCpp/Statement.h>

#include <dztrader/core/exchange.h>                  // is_cn_futures（instrument_id 命名空间守卫）
#include <dztrader/types.h>                          // dztrader::OptionType
#include <dztrader/dbschema/table_schema.h>          // TableSchema/ColumnSchema 声明
#include <dztrader/date_time/date.h>                 // Date（dztrader::Date -> YYYY-MM-DD）
#include <dztrader/marketstore/instrument_schema.h>  // instruments_schema() 声明

#include "instruments_internal.h"  // 日期哨兵/编码的唯一实现（与导入应用逻辑共用）

namespace dztrader::marketstore {

namespace {

using dbschema::ColumnSchema;
using dbschema::ColumnType;
using dbschema::IndexSchema;
using dbschema::TableSchema;

// ============================================================================
// instruments：合约元数据（schema v2 / ADR 0071：15 列，全部物理列、零 ext）。
// 列序 = 建表列序 = 端口侧 `db::Row` 的位置序（SDK 层机械投影本声明）。
// `gateway` 是平台内部列，必须声明在表尾（`strategy_visible_columns()` 以「可见列是声明序的
// 前缀」实现）——承诺给策略的列因此恰好是前 14 列。
// ============================================================================
constexpr ColumnSchema kInstrumentsColumns[] = {
    {"instrument_id", ColumnType::Text, true, true, ""},
    {"exchange_id", ColumnType::Text, true, false, ""},
    {"instrument_name", ColumnType::Text, false, false, ""},
    {"product_class", ColumnType::Text, true, false, ""},
    {"product_id", ColumnType::Text, false, false, ""},
    {"contract_size", ColumnType::Real, true, false, ""},
    {"step_size", ColumnType::Real, true, false, ""},
    {"price_tick", ColumnType::Real, true, false, ""},
    {"list_date", ColumnType::Text, true, false, ""},
    {"last_trade_date", ColumnType::Text, true, false, ""},
    {"option_type", ColumnType::Text, false, false, ""},
    {"option_strike", ColumnType::Real, false, false, ""},
    {"underlying_id", ColumnType::Text, false, false, ""},
    // UTC ISO8601（ADR 0071 / 契约 instrument §4）：手工插入不写该列时由 DB 生成。
    {"updated_at", ColumnType::Text, true, false, "(strftime('%Y-%m-%dT%H:%M:%SZ','now'))"},
    {"gateway", ColumnType::Text, true, false, "", true},
};

constexpr std::string_view kInstrumentsListDate[] = {"list_date"};
constexpr std::string_view kInstrumentsProductId[] = {"product_id"};
constexpr std::string_view kInstrumentsUnderlyingId[] = {"underlying_id"};
constexpr std::string_view kInstrumentsProductClass[] = {"product_class"};

// 4 个查询维度（契约 instrument §7；ADR 0071 Consequences）：可交易范围、按品种、期权链、
// 按大类。`exchange_id` 不建索引
// （6 个取值选择性太低）。主键自带 `instrument_id` 唯一索引。
constexpr IndexSchema kInstrumentsIndexes[] = {
    {"idx_instruments_list_date", std::span<const std::string_view>(kInstrumentsListDate), false},
    {"idx_instruments_product_id", std::span<const std::string_view>(kInstrumentsProductId), false},
    {"idx_instruments_underlying_id", std::span<const std::string_view>(kInstrumentsUnderlyingId),
     false},
    {"idx_instruments_product_class", std::span<const std::string_view>(kInstrumentsProductClass),
     false},
};

constexpr TableSchema kInstruments = {
    .name = kInstrumentsTable,
    .columns = std::span<const ColumnSchema>(kInstrumentsColumns),
    .indexes = std::span<const IndexSchema>(kInstrumentsIndexes),
    .expression_indexes = {},
};

// ============================================================================
// 写端契约校验与表示层编码
// ============================================================================

/// `dztrader::InstrumentId` 容量 88 字节，可用 87（含 NUL 之外）；超长写端拒行而不截断
/// （截断会改掉订单归属的合约，ADR 0071 Consequences）。
constexpr std::size_t kMaxInstrumentIdBytes = 87;

}  // namespace

// ============================================================================
// 表示层编码 / 解析（`instruments_internal.h`）：写端绑定与导入应用逻辑共用同一份实现
// ============================================================================

namespace instruments_internal {

std::string format_date_dash(std::int32_t days) {
    dztrader::Date d{days};
    return std::format("{:04d}-{:02d}-{:02d}", d.year(), d.month(), d.day());
}

std::string date_text_or_sentinel(std::int32_t days, std::string_view sentinel) {
    if (days <= 0) {
        return std::string(sentinel);
    }
    return format_date_dash(days);
}

std::string format_utc_iso8601(std::int64_t epoch_ms) {
    const std::time_t seconds = static_cast<std::time_t>(epoch_ms / 1000);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &seconds);
#else
    gmtime_r(&seconds, &tm);
#endif
    return std::format("{:04d}-{:02d}-{:02d}T{:02d}:{:02d}:{:02d}Z", tm.tm_year + 1900,
                       tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

std::optional<std::int32_t> parse_date_days(std::string_view text) noexcept {
    if (text.size() != 10 || text[4] != '-' || text[7] != '-') {
        return std::nullopt;
    }
    const auto digits = [](std::string_view value) {
        std::int32_t out = 0;
        for (const char ch : value) {
            if (ch < '0' || ch > '9') {
                return false;
            }
            out = out * 10 + (ch - '0');
        }
        return true;
    };
    std::int32_t year = 0;
    std::int32_t month = 0;
    std::int32_t day = 0;
    if (!digits(text.substr(0, 4)) || !digits(text.substr(5, 2)) || !digits(text.substr(8, 2))) {
        return std::nullopt;
    }
    year = (text[0] - '0') * 1000 + (text[1] - '0') * 100 + (text[2] - '0') * 10 + (text[3] - '0');
    month = (text[5] - '0') * 10 + (text[6] - '0');
    day = (text[8] - '0') * 10 + (text[9] - '0');
    if (month < 1 || month > 12 || day < 1 || day > 31) {
        return std::nullopt;
    }
    // 月内日历校验：`2026-02-30` 这类越界日期按非法处理（否则会被 chrono 归一成 3 月 2 日，
    // 写端/取数侧拿到一个「合法但错日」的天数）。
    const std::chrono::year_month_day ymd{std::chrono::year{year},
                                          std::chrono::month{static_cast<unsigned>(month)},
                                          std::chrono::day{static_cast<unsigned>(day)}};
    if (!ymd.ok()) {
        return std::nullopt;
    }
    return dztrader::Date{ymd}.days_since_epoch();
}

std::optional<std::int64_t> parse_utc_iso8601_epoch_ms(std::string_view text) noexcept {
    // 契约 §4 的定长形态：YYYY-MM-DDTHH:MM:SSZ（20 字节）
    if (text.size() != 20 || text[10] != 'T' || text[19] != 'Z') {
        return std::nullopt;
    }
    const std::optional<std::int32_t> days = parse_date_days(text.substr(0, 10));
    if (!days.has_value()) {
        return std::nullopt;
    }
    const auto two_digits = [](std::string_view value) -> std::optional<std::int32_t> {
        if (value.size() != 2 || value[0] < '0' || value[0] > '9' || value[1] < '0' ||
            value[1] > '9') {
            return std::nullopt;
        }
        return (value[0] - '0') * 10 + (value[1] - '0');
    };
    if (text[13] != ':' || text[16] != ':') {
        return std::nullopt;
    }
    const std::optional<std::int32_t> hour = two_digits(text.substr(11, 2));
    const std::optional<std::int32_t> minute = two_digits(text.substr(14, 2));
    const std::optional<std::int32_t> second = two_digits(text.substr(17, 2));
    if (!hour.has_value() || !minute.has_value() || !second.has_value()) {
        return std::nullopt;
    }
    const std::int64_t seconds =
        static_cast<std::int64_t>(*days) * 86400 + *hour * 3600 + *minute * 60 + *second;
    return seconds * 1000;
}

bool is_empty_date_days(std::int32_t days) noexcept {
    return days <= 0 || days == kListDateNaDays || days == kLastTradeDateNaDays ||
           days == kNotDelistedNaDays;
}

std::int32_t option_type_from_text(std::string_view text) noexcept {
    if (text == "call") {
        return static_cast<std::int32_t>(dztrader::OptionType::Call);
    }
    if (text == "put") {
        return static_cast<std::int32_t>(dztrader::OptionType::Put);
    }
    return 0;
}

std::string_view option_type_text(std::int32_t option_type) noexcept {
    if (option_type == static_cast<std::int32_t>(dztrader::OptionType::Call)) {
        return "call";
    }
    if (option_type == static_cast<std::int32_t>(dztrader::OptionType::Put)) {
        return "put";
    }
    return {};
}

}  // namespace instruments_internal

const dbschema::TableSchema& instruments_schema() { return kInstruments; }

std::string_view instrument_option_type_token(std::int32_t option_type) noexcept {
    return instruments_internal::option_type_text(option_type);
}

std::optional<std::int32_t> instrument_parse_date_text(std::string_view text) noexcept {
    return instruments_internal::parse_date_days(text);
}

std::string instrument_format_date_text(std::int32_t days) {
    return instruments_internal::format_date_dash(days);
}

std::string instrument_format_list_date_text(std::int32_t days) {
    return instruments_internal::date_text_or_sentinel(days, instruments_internal::kListDateNaText);
}

std::string instrument_format_last_trade_date_text(std::int32_t days) {
    return instruments_internal::date_text_or_sentinel(days,
                                                       instruments_internal::kLastTradeDateNaText);
}

bool instrument_date_is_na(std::int32_t days) noexcept {
    return instruments_internal::is_empty_date_days(days);
}

std::string instrument_format_utc_iso8601(std::int64_t epoch_ms) {
    return instruments_internal::format_utc_iso8601(epoch_ms);
}

const char* instrument_rejection_reason(const InstrumentRecord& r,
                                        std::string_view gateway) noexcept {
    if (r.instrument_id.empty()) {
        return "empty_instrument_id";
    }
    if (r.instrument_id.size() > kMaxInstrumentIdBytes) {
        return "instrument_id_too_long";
    }
    if (r.exchange_id.empty()) {
        return "empty_exchange_id";
    }
    if (r.product_class.empty()) {
        return "empty_product_class";
    }
    if (!is_known_product_class(r.product_class)) {
        return "product_class_outside_dictionary";
    }
    if (!(r.contract_size > 0) || !std::isfinite(r.contract_size)) {
        return "invalid_contract_size";
    }
    if (!(r.step_size > 0) || !std::isfinite(r.step_size)) {
        return "invalid_step_size";
    }
    if (!(r.price_tick > 0) || !std::isfinite(r.price_tick)) {
        return "invalid_price_tick";
    }
    if (r.option_type != 0 &&
        r.option_type != static_cast<std::int32_t>(dztrader::OptionType::Call) &&
        r.option_type != static_cast<std::int32_t>(dztrader::OptionType::Put)) {
        return "invalid_option_type";
    }
    if (r.updated_at <= 0) {
        return "invalid_updated_at";
    }
    if (gateway.empty()) {
        return "empty_gateway";
    }
    // 身份守卫（ADR 0071 决策 2）：命名空间判定与 ID 构造必须同源，不一致 = 撞车风险。
    return instrument_namespace_mismatch_reason(r);
}

const char* instrument_namespace_mismatch_reason(const InstrumentRecord& r) noexcept {
    const bool has_suffix = r.instrument_id.find('.') != std::string::npos;
    const bool cn_futures = dztrader::is_cn_futures(r.exchange_id);
    if (cn_futures && has_suffix) {
        return "namespace_mismatch_cn_futures_has_suffix";
    }
    if (!cn_futures && !has_suffix) {
        return "namespace_mismatch_non_cn_futures_no_suffix";
    }
    return nullptr;
}

bool bind_instrument(SQLite::Statement& stmt, const InstrumentRecord& r, std::string_view gateway) {
    if (const char* reason = instrument_rejection_reason(r, gateway)) {
        // 每行一条 ERROR：拒绝是数据质量事件，静默跳过会让「合约表少了行」无从追查。
        // 身份守卫漏注册交易所时（前缀/后缀一致性被破坏）这里也是唯一的可观察出口。
        SPDLOG_ERROR("instrument row rejected | instrument={} exchange={} reason={}",
                     r.instrument_id, r.exchange_id, reason);
        return false;
    }

    const bool is_option = r.option_type != 0;
    stmt.bind(":instrument_id", r.instrument_id);
    stmt.bind(":exchange_id", r.exchange_id);
    if (r.instrument_name.empty()) {
        stmt.bind(":instrument_name");  // C 类：空串 = 不适用 -> NULL（禁止空串）
    } else {
        stmt.bind(":instrument_name", r.instrument_name);
    }
    stmt.bind(":product_class", r.product_class);
    if (r.product_id.empty()) {
        stmt.bind(":product_id");  // C 类：NULL
    } else {
        stmt.bind(":product_id", r.product_id);
    }
    stmt.bind(":contract_size", r.contract_size);
    stmt.bind(":step_size", r.step_size);
    stmt.bind(":price_tick", r.price_tick);
    stmt.bind(":list_date", instruments_internal::date_text_or_sentinel(
                                r.list_date, instruments_internal::kListDateNaText));
    stmt.bind(":last_trade_date",
              instruments_internal::date_text_or_sentinel(
                  r.last_trade_date, instruments_internal::kLastTradeDateNaText));
    if (!is_option) {
        // 非期权行的三个期权列恒 NULL（柜台给值也丢弃，契约 §4.1/§9）。
        stmt.bind(":option_type");
        stmt.bind(":option_strike");
        stmt.bind(":underlying_id");
    } else {
        stmt.bind(":option_type",
                  std::string(instruments_internal::option_type_text(r.option_type)));
        if (r.option_strike > 0) {
            stmt.bind(":option_strike", r.option_strike);
        } else {
            stmt.bind(":option_strike");  // C 类：无值 -> NULL
        }
        if (r.underlying_id.empty()) {
            stmt.bind(":underlying_id");  // C 类：NULL
        } else {
            stmt.bind(":underlying_id", r.underlying_id);
        }
    }
    stmt.bind(":updated_at", instruments_internal::format_utc_iso8601(r.updated_at));
    stmt.bind(":gateway", std::string(gateway));
    return true;
}

}  // namespace dztrader::marketstore
