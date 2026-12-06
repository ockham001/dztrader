#include "td_instrument_query.h"

#include <algorithm>
#include <ctime>
#include <format>
#include <optional>
#include <string_view>
#include <variant>
#include <vector>

#include <dztrader/core/exception.h>
#include <dztrader/data_type.h>       // DZ_OPTION_*
#include <dztrader/date_time/date.h>  // Date (DzDate -> YYYY-MM-DD)
#include <dztrader/error.h>
#include <dztrader/marketstore/instruments.h>

#include "td_schema.h"

namespace dztrader::strategy_api_internal {

namespace {

/// B 类哨兵（契约 instrument §4.1）：`DzDate` 的 NA（0）绝不落 1970-01-01。
constexpr std::string_view kListDateNa = "1900-01-01";
constexpr std::string_view kLastTradeDateNa = "9999-12-31";

/// DzDate（距纪元天数）-> "YYYY-MM-DD" 文本。
std::string format_date_text(int32_t days) {
    dztrader::Date d{days};
    return std::format("{:04d}-{:02d}-{:02d}", d.year(), d.month(), d.day());
}

/// B 类：`DzDate` NA（<=0）落哨兵，其余格式化。
std::string date_text_or_sentinel(int32_t days, std::string_view sentinel) {
    if (days <= 0) {
        return std::string(sentinel);
    }
    return format_date_text(days);
}

/// epoch ms -> UTC ISO8601（`YYYY-MM-DDTHH:MM:SSZ`；契约 §4 的 `updated_at` 表示）。
std::string format_utc_iso8601(int64_t epoch_ms) {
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

/// C 类：`DzOptionType`（1 / -1）-> `call` / `put`；非期权 -> NULL。
dztrader::db::Value option_type_value(int32_t option_type) {
    switch (option_type) {
        case DZ_OPTION_CALL:
            return std::string("call");
        case DZ_OPTION_PUT:
            return std::string("put");
        default:
            return null_value();
    }
}

/// 仅期权行有意义的 REAL 列：非期权或无值 -> NULL。
dztrader::db::Value option_real_value(int32_t option_type, double value) {
    if (option_type == 0 || value <= 0) {
        return null_value();
    }
    return value;
}

/// 仅期权行有意义的 TEXT 列：非期权或空串 -> NULL（禁止空串，契约 §4.1）。
dztrader::db::Value option_text_value(int32_t option_type, std::string_view value) {
    if (option_type == 0 || value.empty()) {
        return null_value();
    }
    return std::string(value);
}

const dztrader::db::FieldSchema* find_instrument_field(std::string_view name) {
    for (const dztrader::db::FieldSchema& field : dztrader::db::td_instruments_schema().fields) {
        if (field.name == name) {
            return &field;
        }
    }
    return nullptr;
}

}  // namespace

dztrader::db::Value null_value() { return std::monostate{}; }

dztrader::db::Value to_value(std::string_view text) { return std::string(text); }

dztrader::db::Value to_value(int32_t value) { return static_cast<int64_t>(value); }

dztrader::db::Value to_value(int64_t value) { return value; }

dztrader::db::Value to_value(double value) { return value; }

dztrader::db::Value to_value(char value) { return int64_t{static_cast<unsigned char>(value)}; }

db::Row make_instrument_row(const marketstore::InstrumentRecord& r, std::string_view gateway) {
    return db::Row{std::vector<db::Value>{
        to_value(std::string_view(r.instrument_id)),
        to_value(std::string_view(r.exchange_id)),
        r.instrument_name.empty() ? null_value() : to_value(std::string_view(r.instrument_name)),
        to_value(std::string_view(r.product_class)),
        r.product_id.empty() ? null_value() : to_value(std::string_view(r.product_id)),
        to_value(r.contract_size),
        to_value(r.step_size),
        to_value(r.price_tick),
        to_value(date_text_or_sentinel(r.list_date, kListDateNa)),
        to_value(date_text_or_sentinel(r.last_trade_date, kLastTradeDateNa)),
        option_type_value(r.option_type),
        option_real_value(r.option_type, r.option_strike),
        option_text_value(r.option_type, r.underlying_id),
        to_value(format_utc_iso8601(r.updated_at)),
        to_value(gateway),
    }};
}

void upsert_instruments(dztrader::db::Session& session,
                        std::span<const marketstore::InstrumentRecord> records,
                        std::string_view gateway) {
    std::vector<db::Row> rows;
    rows.reserve(records.size());
    for (const marketstore::InstrumentRecord& record : records) {
        rows.push_back(make_instrument_row(record, gateway));
    }
    session.upsert("instruments", rows);
}

const std::vector<std::string>& instrument_promised_fields() {
    // 承诺列 = `instruments` 声明里排除 `platform_internal` 之后的可见列。该规则的单源实现
    // 在 `dbschema::strategy_visible_columns`（经 `td_schema.h` 投影）：本函数**不另立手写
    // 清单**，schema 增删列时 C API 词表自动跟随（ADR 0044 决策 2/4）。
    static const std::vector<std::string> kFields =
        dztrader::db::strategy_visible_column_names("instruments");
    return kFields;
}

dztrader::db::ResultSet query_instruments(dztrader::db::Session& session,
                                          std::string_view instrument_id,
                                          std::span<const std::string> fields) {
    const dztrader::db::ResourceSchema& schema = dztrader::db::td_instruments_schema();

    std::vector<const dztrader::db::FieldSchema*> selected;
    if (fields.empty()) {
        selected.reserve(schema.fields.size());
        for (const dztrader::db::FieldSchema& field : schema.fields) {
            selected.push_back(&field);
        }
    } else {
        selected.reserve(fields.size());
        for (const std::string& name : fields) {
            const dztrader::db::FieldSchema* field = find_instrument_field(name);
            if (field == nullptr) {
                throw Exception(DZ_EC_INVALID_PARAM, "unknown field: {}", name);
            }
            const bool duplicated =
                std::any_of(selected.begin(), selected.end(),
                            [&name](const auto* existing) { return existing->name == name; });
            if (duplicated) {
                throw Exception(DZ_EC_INVALID_PARAM, "duplicate field: {}", name);
            }
            selected.push_back(field);
        }
    }

    dztrader::db::Filter filter;
    if (!instrument_id.empty()) {
        filter.add(dztrader::db::filters::eq("instrument_id", instrument_id));
    }
    const dztrader::db::ResultSet all = session.find(
        "instruments", filter,
        dztrader::db::FindOptions{.sort = {{"instrument_id", dztrader::db::SortOrder::Ascending}}});

    std::vector<dztrader::db::Column> columns;
    std::vector<size_t> indexes;
    columns.reserve(selected.size());
    indexes.reserve(selected.size());
    for (const dztrader::db::FieldSchema* field : selected) {
        const std::optional<size_t> index = all.column_index(field->name);
        if (!index.has_value()) {
            throw Exception(DZ_EC_INTERNAL, "instrument column missing | field={}", field->name);
        }
        columns.push_back(dztrader::db::Column{std::string(field->name), field->type});
        indexes.push_back(*index);
    }

    std::vector<db::Row> rows;
    rows.reserve(all.size());
    for (const db::Row& row : all.rows()) {
        std::vector<db::Value> values;
        values.reserve(indexes.size());
        for (size_t index : indexes) {
            values.push_back(row.values()[index]);
        }
        rows.emplace_back(std::move(values));
    }
    return dztrader::db::ResultSet(std::move(columns), std::move(rows));
}

}  // namespace dztrader::strategy_api_internal
