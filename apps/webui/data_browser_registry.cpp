#include "data_browser_registry.h"

#include <algorithm>
#include <array>
#include <string>
#include <utility>

#include <dztrader/marketstore/instruments.h>
#include <dztrader/marketstore/instrument_schema.h>
#include <dztrader/marketstore/trading_sessions.h>
#include <dztrader/marketstore/trading_session_schema.h>

namespace dztrader::webui {

namespace {

using dbschema::ColumnSchema;
using dbschema::ColumnType;
using dbschema::TableSchema;

/// NA 哨兵的取值来源（哨兵值只经 marketstore 按列具名函数取得，不写日期字面量）。
enum class NaSentinelSource : std::uint8_t {
    None,
    ListDate,
    LastTradeDate,
};

/// 日期列声明的**唯一一份**（契约 rest §2.11.2 / §2.11.3）：表 + 列 → 格式 + 哨兵来源。
/// 表清单 JSON 的 `format` 键与行查询的日期语义都从这里读取，不得在别处再枚举一次。
struct DateColumnDeclaration {
    std::string_view table;
    std::string_view column;
    DataBrowserDateFormat format = DataBrowserDateFormat::Date;
    NaSentinelSource sentinel = NaSentinelSource::None;
};

constexpr std::array<DateColumnDeclaration, 5> kDateColumns = {{
    {marketstore::kInstrumentsTable, "list_date", DataBrowserDateFormat::Date,
     NaSentinelSource::ListDate},
    {marketstore::kInstrumentsTable, "last_trade_date", DataBrowserDateFormat::Date,
     NaSentinelSource::LastTradeDate},
    {marketstore::kInstrumentsTable, "updated_at", DataBrowserDateFormat::Datetime,
     NaSentinelSource::None},
    {marketstore::kTradingSessionsTable, "created_at", DataBrowserDateFormat::Datetime,
     NaSentinelSource::None},
    {marketstore::kTradingSessionsTable, "updated_at", DataBrowserDateFormat::Datetime,
     NaSentinelSource::None},
}};

/// 按列的哨兵来源取哨兵文本（`days = 0` = NA，由 marketstore 的按列具名函数决定哨兵值）。
std::optional<std::string> na_sentinel_text(NaSentinelSource source) {
    switch (source) {
        case NaSentinelSource::ListDate:
            return marketstore::instrument_format_list_date_text(0);
        case NaSentinelSource::LastTradeDate:
            return marketstore::instrument_format_last_trade_date_text(0);
        case NaSentinelSource::None:
            break;
    }
    return std::nullopt;
}

/// 契约 rest §2.11.2 的 `format` 值（`date` / `datetime`）。
std::string_view date_format_token(DataBrowserDateFormat format) {
    switch (format) {
        case DataBrowserDateFormat::Date:
            return "date";
        case DataBrowserDateFormat::Datetime:
            return "datetime";
    }
    return {};
}

/// 四张可浏览表的注册项（顺序 = 契约 rest §2.11.2 的注册序）。
///
/// `schema` 指向 `marketstore` 的静态声明：`instruments_schema()` 返回内部 constexpr 对象、
/// `trading_session_schemas()` 返回内部静态数组的 span，元素地址在进程生命周期内有效。
std::span<const DataBrowserTable> make_browsable_tables() {
    static const std::array<DataBrowserTable, 4> kTables = [] {
        const std::span<const TableSchema> sessions = marketstore::trading_session_schemas();
        return std::array<DataBrowserTable, 4>{
            DataBrowserTable{
                .name = marketstore::kInstrumentsTable,
                .label = "合约信息",
                .deletable = true,
                // 契约 rest §2.11.2 原文：空表是「sync_instruments 未开启」而非页面故障。
                // 删除语义的不对称（instruments 尽力而为 / 三张小节表持久）见 §2.11.5；
                // 自 #734 起只是契约事实，不再有 UI 提示载体（本结构无对应字段）。
                .empty_hint = "合约字典为空——td 的 sync_instruments 未开启，登录后才会同步",
                .schema = &marketstore::instruments_schema(),
            },
            DataBrowserTable{
                .name = sessions[0].name,
                .label = "交易小节",
                .deletable = true,
                .empty_hint = {},
                .schema = &sessions[0],
            },
            DataBrowserTable{
                .name = sessions[1].name,
                .label = "小节时段",
                .deletable = true,
                .empty_hint = {},
                .schema = &sessions[1],
            },
            DataBrowserTable{
                .name = sessions[2].name,
                .label = "集合竞价",
                .deletable = true,
                .empty_hint = {},
                .schema = &sessions[2],
            },
        };
    }();
    return kTables;
}

}  // namespace

std::span<const DataBrowserTable> browsable_tables() { return make_browsable_tables(); }

const DataBrowserTable* find_browsable_table(std::string_view name) {
    for (const DataBrowserTable& table : browsable_tables()) {
        if (table.name == name) {
            return &table;
        }
    }
    return nullptr;
}

std::optional<DataBrowserColumnFormat> data_browser_column_format(std::string_view table,
                                                                  std::string_view column) {
    for (const DateColumnDeclaration& declaration : kDateColumns) {
        if (declaration.table == table && declaration.column == column) {
            DataBrowserColumnFormat result;
            result.format = declaration.format;
            result.na_sentinel = na_sentinel_text(declaration.sentinel);
            return result;
        }
    }
    return std::nullopt;
}

std::string quoted_identifier(std::string_view identifier) {
    std::string quoted;
    quoted.reserve(identifier.size() + 2);
    quoted += '"';
    quoted += identifier;
    quoted += '"';
    return quoted;
}

std::string_view data_browser_column_type(ColumnType type) {
    switch (type) {
        case ColumnType::Integer:
            return "integer";
        case ColumnType::Real:
            return "real";
        case ColumnType::Text:
            return "text";
    }
    return "text";
}

bool is_business_key_column(const TableSchema& schema, std::string_view column) {
    const std::span<const std::string_view> key_columns = dbschema::business_key_columns(schema);
    return std::find(key_columns.begin(), key_columns.end(), column) != key_columns.end();
}

nlohmann::json data_browser_tables_body() {
    nlohmann::json tables = nlohmann::json::array();
    for (const DataBrowserTable& table : browsable_tables()) {
        const TableSchema& schema = *table.schema;
        nlohmann::json columns = nlohmann::json::array();
        for (const ColumnSchema& column : schema.columns) {
            // 列元数据全部来自 dbschema 声明（含 platform_internal 列）：不反射、不抄清单。
            nlohmann::json column_json{
                {"name", std::string(column.name)},
                {"type", std::string(data_browser_column_type(column.type))},
                {"primary_key", is_business_key_column(schema, column.name)},
                {"not_null", column.not_null},
            };
            // 契约 rest §2.11.2：仅日期列声明下发 `format`；普通列不带该键。
            const std::optional<DataBrowserColumnFormat> format =
                data_browser_column_format(table.name, column.name);
            if (format.has_value()) {
                column_json["format"] = std::string(date_format_token(format->format));
            }
            columns.push_back(std::move(column_json));
        }
        nlohmann::json entry = {
            {"name", std::string(table.name)},
            {"label", std::string(table.label)},
            {"deletable", table.deletable},
            {"columns", std::move(columns)},
        };
        // empty_hint 是可选字段：缺省 = 前端显示通用空态（契约 rest §2.11.2）。
        if (!table.empty_hint.empty()) {
            entry["empty_hint"] = std::string(table.empty_hint);
        }
        tables.push_back(std::move(entry));
    }
    return nlohmann::json{{"tables", std::move(tables)}};
}

}  // namespace dztrader::webui
