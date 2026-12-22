#include "data_browser_query.h"

#include "data_browser_registry.h"

#include <spdlog/spdlog.h>
#include <sqlite3.h>

#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <dztrader/dbschema/table_schema.h>
#include <dztrader/marketstore/instruments.h>

namespace dztrader::webui {

namespace {

/// 默认排序 = 业务键列按声明序升序（契约 rest §2.11.3；业务键唯一，分页无重复无遗漏）。
std::string business_key_order_by(const dbschema::TableSchema& schema) {
    const std::span<const std::string_view> key_columns = dbschema::business_key_columns(schema);
    std::string order_by;
    for (std::size_t i = 0; i < key_columns.size(); ++i) {
        if (i > 0) {
            order_by += ", ";
        }
        order_by += quoted_identifier(key_columns[i]);
        order_by += " ASC";
    }
    return order_by;
}

/// 单查询超时上下文（每请求独立、栈上；作为 `sqlite3_progress_handler` 的 user data）。
struct QueryDeadline {
    std::chrono::steady_clock::time_point at;
};

/// 进度回调：非 0 = 中止当前语句（`sqlite3_step` 返回 SQLITE_INTERRUPT）。
int on_query_progress(void* context) {
    const auto* deadline = static_cast<const QueryDeadline*>(context);
    return std::chrono::steady_clock::now() >= deadline->at ? 1 : 0;
}

/// 只在执行期安装 progress handler；析构卸掉，避免连接关闭时仍持有已销毁的 deadline。
class QueryProgressGuard {
public:
    QueryProgressGuard(sqlite3* db, int ops, QueryDeadline* deadline)
        : db_(db) {
        sqlite3_progress_handler(db_, ops, on_query_progress, deadline);
    }
    ~QueryProgressGuard() { sqlite3_progress_handler(db_, 0, nullptr, nullptr); }
    QueryProgressGuard(const QueryProgressGuard&) = delete;
    QueryProgressGuard& operator=(const QueryProgressGuard&) = delete;

private:
    sqlite3* db_;
};

/// SQLite 错误码 → 行查询错误状态：进度回调中止 = 超时（504），其余 = 查询失败（500）。
DataBrowserQueryStatus status_for_error(int extended_code) {
    return (extended_code & 0xFF) == SQLITE_INTERRUPT ? DataBrowserQueryStatus::QueryTimeout
                                                      : DataBrowserQueryStatus::QueryFailed;
}

/// 契约 rest §2.11.3 的错误体（文案只在本文定义一次；参数非法的正文由
/// `data_browser_bad_request_body()` 提供，controller 的 parse 失败路径复用同一份）。
nlohmann::json error_body(DataBrowserQueryStatus status) {
    switch (status) {
        case DataBrowserQueryStatus::InvalidTable:
            return nlohmann::json{{"error", "invalid table"}, {"code", "invalid_table"}};
        case DataBrowserQueryStatus::BadRequest:
            return data_browser_bad_request_body();
        case DataBrowserQueryStatus::DeepOffsetForbidden:
            return nlohmann::json{{"error", "deep offset rejected, add filters first"},
                                  {"code", "deep_offset_forbidden"}};
        case DataBrowserQueryStatus::QueryFailed:
            return nlohmann::json{{"error", "query failed"}};
        case DataBrowserQueryStatus::QueryTimeout:
            return nlohmann::json{{"error", "query timeout, add filters first"},
                                  {"code", "query_timeout"}};
        case DataBrowserQueryStatus::Ok:
            break;
    }
    return nlohmann::json::object();
}

/// 查询期错误的统一出口：日志 + 状态 + 错误体（count / 分页两处共用）。
DataBrowserQueryResult failure_result(DataBrowserQueryStatus status,
                                      std::string_view table,
                                      sqlite3* db) {
    if (status == DataBrowserQueryStatus::QueryTimeout) {
        SPDLOG_WARN("data browser query timeout | table={}", table);
    } else {
        SPDLOG_WARN("data browser query failed | table={} error=\"{}\"", table, sqlite3_errmsg(db));
    }
    return {status, error_body(status)};
}

/// 参数语义非法（依赖 schema 的列名 / 运算符 / value 校验失败）：400 `{"error":"bad request"}`。
DataBrowserQueryResult bad_request_result(std::string_view table) {
    SPDLOG_WARN("data browser bad request | table={}", table);
    return {DataBrowserQueryStatus::BadRequest, error_body(DataBrowserQueryStatus::BadRequest)};
}

/// 非负 / 范围整数解析（拒绝空串、符号以外的杂字符、溢出、小数）。
std::optional<int> parse_integer(std::string_view text) {
    if (text.empty()) {
        return std::nullopt;
    }
    int value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

/// 过滤运算符 token → 枚举（契约 rest §2.11.3 的全集；与列类型的裁剪在 execute）。
std::optional<DataBrowserFilterOp> parse_filter_op(std::string_view token) {
    if (token == "contains") {
        return DataBrowserFilterOp::Contains;
    }
    if (token == "eq") {
        return DataBrowserFilterOp::Eq;
    }
    if (token == "ne") {
        return DataBrowserFilterOp::Ne;
    }
    if (token == "begins") {
        return DataBrowserFilterOp::Begins;
    }
    if (token == "ends") {
        return DataBrowserFilterOp::Ends;
    }
    if (token == "is_null") {
        return DataBrowserFilterOp::IsNull;
    }
    if (token == "gt") {
        return DataBrowserFilterOp::Gt;
    }
    if (token == "ge") {
        return DataBrowserFilterOp::Ge;
    }
    if (token == "lt") {
        return DataBrowserFilterOp::Lt;
    }
    if (token == "le") {
        return DataBrowserFilterOp::Le;
    }
    if (token == "between") {
        return DataBrowserFilterOp::Between;
    }
    return std::nullopt;
}

/// LIKE 模式里的字面量转义（契约 rest §2.11.3：用户输入的 `%` / `_` 按字面量匹配，
/// 不做通配解释）。转义字符 = `\`（SQL 侧 `ESCAPE '\'`）；`\` 必须先转义，避免二次解释。
std::string escape_like(std::string_view value) {
    std::string escaped;
    escaped.reserve(value.size());
    for (const char character : value) {
        if (character == '\\' || character == '%' || character == '_') {
            escaped += '\\';
        }
        escaped += character;
    }
    return escaped;
}

/// WHERE 子句的一个绑定值：过滤值一律 `sqlite3_bind`，不拼进 SQL 文本。
struct SqlBinding {
    enum class Kind : std::uint8_t { Integer, Real, Text } kind = Kind::Text;
    std::int64_t integer = 0;
    double real = 0.0;
    std::string text;

    static SqlBinding from_number(const nlohmann::json& value) {
        SqlBinding binding;
        // nlohmann 把超出 int64 的非负整数 token 存成 number_unsigned：直接 get<int64_t>()
        // 会抛 out_of_range（未捕获 → 500）。这类值按 double 绑定（SQLite 侧仍按数值比较），
        // 契约只要求「JSON number」，不因取值大小把合法请求变成 500。
        if (value.is_number_unsigned()) {
            const auto magnitude = value.get<std::uint64_t>();
            if (magnitude <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                binding.kind = Kind::Integer;
                binding.integer = static_cast<std::int64_t>(magnitude);
            } else {
                binding.kind = Kind::Real;
                binding.real = static_cast<double>(magnitude);
            }
            return binding;
        }
        if (value.is_number_integer()) {
            binding.kind = Kind::Integer;
            binding.integer = value.get<std::int64_t>();
        } else {
            binding.kind = Kind::Real;
            binding.real = value.get<double>();
        }
        return binding;
    }

    static SqlBinding from_text(std::string value) {
        SqlBinding binding;
        binding.kind = Kind::Text;
        binding.text = std::move(value);
        return binding;
    }
};

/// 按绑定值的存储类型绑到第 index（1 起）个占位符。
void bind_value(sqlite3_stmt* stmt, int index, const SqlBinding& binding) {
    switch (binding.kind) {
        case SqlBinding::Kind::Integer:
            sqlite3_bind_int64(stmt, index, binding.integer);
            return;
        case SqlBinding::Kind::Real:
            sqlite3_bind_double(stmt, index, binding.real);
            return;
        case SqlBinding::Kind::Text:
            sqlite3_bind_text(stmt, index, binding.text.c_str(),
                              static_cast<int>(binding.text.size()), SQLITE_TRANSIENT);
            return;
    }
}

/// between 的 low ≤ high 校验（JSON number 可能是 integer / unsigned / real）。
///
/// 只在两端都是 int64 可表示的整数时走精确整数比较；出现 number_unsigned（超出 int64 的
/// 非负整数 token）时退回 double——`get<int64_t>()` 对它抛 out_of_range，且闭区间判定
/// 在这个量级上用 double 足够（只用于「非法区间 → 400」的护栏）。
bool json_number_less_equal(const nlohmann::json& low, const nlohmann::json& high) {
    if (low.is_number_integer() && high.is_number_integer() && !low.is_number_unsigned() &&
        !high.is_number_unsigned()) {
        return low.get<std::int64_t>() <= high.get<std::int64_t>();
    }
    return low.get<double>() <= high.get<double>();
}

/// 按列名查 schema 声明（列名白名单来源）；不在声明内返回 nullptr。
const dbschema::ColumnSchema* find_column(const dbschema::TableSchema& schema,
                                          std::string_view name) {
    for (const dbschema::ColumnSchema& column : schema.columns) {
        if (column.name == name) {
            return &column;
        }
    }
    return nullptr;
}

/// 运算符与列类型是否匹配（契约 rest §2.11.3 的裁剪表：普通文本 6 个、数值 7 个，eq/ne 共用）。
/// 日期列（注册表声明 `format` 的列）不走本函数，由 `build_date_filter_condition` 单独裁剪。
bool filter_op_matches_column(DataBrowserFilterOp op, dbschema::ColumnType type) {
    const bool text_column = type == dbschema::ColumnType::Text;
    switch (op) {
        case DataBrowserFilterOp::Eq:
        case DataBrowserFilterOp::Ne:
            return true;
        case DataBrowserFilterOp::Contains:
        case DataBrowserFilterOp::Begins:
        case DataBrowserFilterOp::Ends:
        case DataBrowserFilterOp::IsNull:
            return text_column;
        case DataBrowserFilterOp::Gt:
        case DataBrowserFilterOp::Ge:
        case DataBrowserFilterOp::Lt:
        case DataBrowserFilterOp::Le:
        case DataBrowserFilterOp::Between:
            return !text_column;
    }
    return false;
}

/// 构造一条过滤条件的 SQL 片段与绑定值（契约 rest §2.11.3 的白名单映射）。
/// @return false = 该条件不合法（运算符 / 列类型 / value 类型不符）→ 400
bool build_filter_condition(const dbschema::ColumnSchema& column,
                            const DataBrowserFilter& filter,
                            std::string& condition,
                            std::vector<SqlBinding>& bindings) {
    if (!filter_op_matches_column(filter.op, column.type)) {
        return false;
    }
    const std::string identifier = quoted_identifier(column.name);
    if (filter.op == DataBrowserFilterOp::IsNull) {
        // 契约：is_null 的 value 必须缺省或 JSON null。
        if (!filter.value.is_null()) {
            return false;
        }
        condition += identifier + " IS NULL";
        return true;
    }
    if (column.type == dbschema::ColumnType::Text) {
        // 文本 op 的 value 必须是 JSON string；匹配统一按 SQLite LIKE 语义（ASCII 大小写不敏感）。
        if (!filter.value.is_string()) {
            return false;
        }
        std::string pattern = escape_like(filter.value.get<std::string>());
        switch (filter.op) {
            case DataBrowserFilterOp::Contains:
                pattern = "%" + pattern + "%";
                break;
            case DataBrowserFilterOp::Begins:
                pattern += "%";
                break;
            case DataBrowserFilterOp::Ends:
                pattern = "%" + pattern;
                break;
            case DataBrowserFilterOp::Eq:
            case DataBrowserFilterOp::Ne:
                break;
            default:
                return false;  // filter_op_matches_column 已裁剪，防御性兜底
        }
        condition += identifier;
        condition += filter.op == DataBrowserFilterOp::Ne ? " NOT LIKE ? ESCAPE '\\'"
                                                          : " LIKE ? ESCAPE '\\'";
        bindings.push_back(SqlBinding::from_text(std::move(pattern)));
        return true;
    }
    if (filter.op == DataBrowserFilterOp::Between) {
        // 契约：between = [low, high] 两元素 number 数组，闭区间且 low ≤ high。
        if (!filter.value.is_array() || filter.value.size() != 2) {
            return false;
        }
        const nlohmann::json& low = filter.value[0];
        const nlohmann::json& high = filter.value[1];
        if (!low.is_number() || !high.is_number() || !json_number_less_equal(low, high)) {
            return false;
        }
        condition += identifier + " BETWEEN ? AND ?";
        bindings.push_back(SqlBinding::from_number(low));
        bindings.push_back(SqlBinding::from_number(high));
        return true;
    }
    // 数值 op 的 value 必须是 JSON number。
    if (!filter.value.is_number()) {
        return false;
    }
    switch (filter.op) {
        case DataBrowserFilterOp::Eq:
            condition += identifier + " = ?";
            break;
        case DataBrowserFilterOp::Ne:
            condition += identifier + " <> ?";
            break;
        case DataBrowserFilterOp::Gt:
            condition += identifier + " > ?";
            break;
        case DataBrowserFilterOp::Ge:
            condition += identifier + " >= ?";
            break;
        case DataBrowserFilterOp::Lt:
            condition += identifier + " < ?";
            break;
        case DataBrowserFilterOp::Le:
            condition += identifier + " <= ?";
            break;
        default:
            return false;  // filter_op_matches_column 已裁剪，防御性兜底
    }
    bindings.push_back(SqlBinding::from_number(filter.value));
    return true;
}

/// 日期列单值校验：必须是 JSON string 且是合法日历日 `YYYY-MM-DD`（`2026-02-30` 等拒绝）。
bool parse_date_value(const nlohmann::json& value, std::string& text) {
    if (!value.is_string()) {
        return false;
    }
    text = value.get<std::string>();
    return marketstore::instrument_parse_date_text(text).has_value();
}

/// 构造日期列条件（契约 rest §2.11.3）：日期列只接受 ge / le / between；value 为合法日历日
/// `YYYY-MM-DD`，between 为 `[low, high]` 两元素字符串数组且 low ≤ high；`date` 按文本字典序
/// 比较、`datetime` 按 UTC 日界展开（ge / low → `T00:00:00Z`，le / high → `T23:59:59Z`）；
/// 带任一边界时排除**该列**的 NA 哨兵（无哨兵的列不追加）。
/// @return false = 条件不合法（运算符 / value 形态 / 日历日 / low > high）→ 400
bool build_date_filter_condition(const dbschema::ColumnSchema& column,
                                 const DataBrowserColumnFormat& format,
                                 const DataBrowserFilter& filter,
                                 std::string& condition,
                                 std::vector<SqlBinding>& bindings) {
    const bool is_datetime = format.format == DataBrowserDateFormat::Datetime;
    const auto day_start_text = [is_datetime](const std::string& date_text) {
        return is_datetime ? date_text + "T00:00:00Z" : date_text;
    };
    const auto day_end_text = [is_datetime](const std::string& date_text) {
        return is_datetime ? date_text + "T23:59:59Z" : date_text;
    };
    const std::string identifier = quoted_identifier(column.name);
    switch (filter.op) {
        case DataBrowserFilterOp::Ge: {
            std::string value;
            if (!parse_date_value(filter.value, value)) {
                return false;
            }
            condition += identifier + " >= ?";
            bindings.push_back(SqlBinding::from_text(day_start_text(value)));
            break;
        }
        case DataBrowserFilterOp::Le: {
            std::string value;
            if (!parse_date_value(filter.value, value)) {
                return false;
            }
            condition += identifier + " <= ?";
            bindings.push_back(SqlBinding::from_text(day_end_text(value)));
            break;
        }
        case DataBrowserFilterOp::Between: {
            if (!filter.value.is_array() || filter.value.size() != 2) {
                return false;
            }
            std::string low;
            std::string high;
            if (!parse_date_value(filter.value[0], low) ||
                !parse_date_value(filter.value[1], high)) {
                return false;
            }
            // 合法 `YYYY-MM-DD` 是定宽文本：字典序即时间序，可直接判 low ≤ high。
            if (low > high) {
                return false;
            }
            condition += identifier + " BETWEEN ? AND ?";
            bindings.push_back(SqlBinding::from_text(day_start_text(low)));
            bindings.push_back(SqlBinding::from_text(day_end_text(high)));
            break;
        }
        default:
            // 契约 rest §2.11.3：日期列只接受 ge / le / between；其余运算符
            // （is_null / eq / ne / contains / begins / ends / gt / lt）均 400。
            return false;
    }
    if (format.na_sentinel.has_value()) {
        // 契约 rest §2.11.3 NA 哨兵：**被筛日期列**带任一边界时排除该列哨兵；无日期条件不触发。
        condition += " AND ";
        condition += identifier;
        condition += " <> ?";
        bindings.push_back(SqlBinding::from_text(*format.na_sentinel));
    }
    return true;
}

/// filters 的**语法层**解析（契约 rest §2.11.3）：JSON 数组、元素对象、`column` / `op`
/// 为非空字符串、同一列不重复、`op` 属于已知全集。依赖 schema 的 value 类型校验留给
/// execute（`DataBrowserQueryStatus::BadRequest`）。
std::optional<std::vector<DataBrowserFilter>> parse_filters(std::string_view text) {
    nlohmann::json parsed;
    try {
        parsed = nlohmann::json::parse(std::string(text));
    } catch (const nlohmann::json::exception&) {
        return std::nullopt;
    }
    if (!parsed.is_array()) {
        return std::nullopt;
    }
    std::vector<DataBrowserFilter> filters;
    filters.reserve(parsed.size());
    for (const nlohmann::json& element : parsed) {
        if (!element.is_object()) {
            return std::nullopt;
        }
        const auto column_it = element.find("column");
        if (column_it == element.end() || !column_it->is_string() ||
            column_it->get<std::string>().empty()) {
            return std::nullopt;
        }
        const auto op_it = element.find("op");
        if (op_it == element.end() || !op_it->is_string()) {
            return std::nullopt;
        }
        const std::optional<DataBrowserFilterOp> op = parse_filter_op(op_it->get<std::string>());
        if (!op.has_value()) {
            return std::nullopt;
        }
        std::string column = column_it->get<std::string>();
        // 同一列最多一个条件（契约 rest §2.11.3：重复 → 400）。
        for (const DataBrowserFilter& existing : filters) {
            if (existing.column == column) {
                return std::nullopt;
            }
        }
        DataBrowserFilter filter;
        filter.column = std::move(column);
        filter.op = *op;
        const auto value_it = element.find("value");
        if (value_it != element.end()) {
            filter.value = *value_it;
        }
        filters.push_back(std::move(filter));
    }
    return filters;
}

/// 契约 rest §2.11.3 的列值映射：NULL → null；其余按**列声明类型**
/// （text → string、integer → JSON integer、real → JSON number）。
nlohmann::json column_value(sqlite3_stmt* stmt, int index, dbschema::ColumnType type) {
    if (sqlite3_column_type(stmt, index) == SQLITE_NULL) {
        return nullptr;
    }
    switch (type) {
        case dbschema::ColumnType::Integer:
            return sqlite3_column_int64(stmt, index);
        case dbschema::ColumnType::Real:
            return sqlite3_column_double(stmt, index);
        case dbschema::ColumnType::Text:
            return td_column_text(stmt, index);
    }
    return nullptr;
}

}  // namespace

nlohmann::json data_browser_bad_request_body() { return nlohmann::json{{"error", "bad request"}}; }

DataBrowserQuery::DataBrowserQuery(std::function<std::string()> market_db_path,
                                   int busy_timeout_ms,
                                   DataBrowserQueryLimits limits)
    : market_db_path_(std::move(market_db_path)),
      busy_timeout_ms_(busy_timeout_ms),
      limits_(limits) {}

std::optional<DataBrowserQueryParams> DataBrowserQuery::parse(
    const std::function<std::string(std::string_view)>& param) {
    DataBrowserQueryParams params;
    const std::string offset_text = param("offset");
    if (!offset_text.empty()) {
        const std::optional<int> offset = parse_integer(offset_text);
        if (!offset.has_value() || *offset < 0) {
            return std::nullopt;
        }
        params.offset = *offset;
    }
    const std::string limit_text = param("limit");
    if (!limit_text.empty()) {
        const std::optional<int> limit = parse_integer(limit_text);
        if (!limit.has_value() || *limit < 1 || *limit > kDataBrowserMaxLimit) {
            return std::nullopt;
        }
        params.limit = *limit;
    }
    // sort / dir（契约 rest §2.11.3）：空值 = 缺省（sort 缺省 = 业务键升序，dir 缺省 asc）；
    // dir 只在给出 sort 时生效，但非法值一律 400。
    params.sort = param("sort");
    const std::string dir_text = param("dir");
    if (!dir_text.empty()) {
        if (dir_text == "asc") {
            params.sort_descending = false;
        } else if (dir_text == "desc") {
            params.sort_descending = true;
        } else {
            return std::nullopt;
        }
    }
    // filters（契约 rest §2.11.3）：空串 / `[]` 都 = 无过滤；语法错误 → 400。
    const std::string filters_text = param("filters");
    if (!filters_text.empty()) {
        std::optional<std::vector<DataBrowserFilter>> filters = parse_filters(filters_text);
        if (!filters.has_value()) {
            return std::nullopt;
        }
        params.filters = std::move(*filters);
    }
    return params;
}

DataBrowserQueryResult DataBrowserQuery::execute(const std::string& table,
                                                 const DataBrowserQueryParams& params) const {
    const DataBrowserTable* registered = find_browsable_table(table);
    if (registered == nullptr) {
        SPDLOG_WARN("data browser unknown table | table={}", table);
        return {DataBrowserQueryStatus::InvalidTable,
                error_body(DataBrowserQueryStatus::InvalidTable)};
    }
    const dbschema::TableSchema& schema = *registered->schema;

    // 依赖 schema 的参数语义校验（契约 rest §2.11.3 的 400 谱）：表校验之后、打开库之前——
    // 参数非法与行情库可用性无关，不返回降级体。WHERE 与 ORDER BY 在此一并构造。
    std::string where_sql;
    std::vector<SqlBinding> bindings;
    for (const DataBrowserFilter& filter : params.filters) {
        const dbschema::ColumnSchema* column = find_column(schema, filter.column);
        if (column == nullptr) {
            return bad_request_result(registered->name);
        }
        std::string condition;
        // 先按列 `format` 分流（日期语义优先于底层 `ColumnType` = text）；普通列走既有类型裁剪。
        const std::optional<DataBrowserColumnFormat> column_format =
            data_browser_column_format(registered->name, filter.column);
        const bool built =
            column_format.has_value()
                ? build_date_filter_condition(*column, *column_format, filter, condition, bindings)
                : build_filter_condition(*column, filter, condition, bindings);
        if (!built) {
            return bad_request_result(registered->name);
        }
        if (!where_sql.empty()) {
            where_sql += " AND ";
        }
        where_sql += condition;
    }
    // ORDER BY <sort 列|业务键> <dir>, <业务键...> ASC（契约 rest §2.11.3：末尾恒追加业务键
    // 升序作为 tie-break；dir 仅在给出 sort 时生效）。
    std::string order_by;
    if (!params.sort.empty()) {
        const dbschema::ColumnSchema* sort_column = find_column(schema, params.sort);
        if (sort_column == nullptr) {
            return bad_request_result(registered->name);
        }
        order_by += quoted_identifier(sort_column->name);
        order_by += params.sort_descending ? " DESC" : " ASC";
        order_by += ", ";
    }
    order_by += business_key_order_by(schema);
    if (order_by.empty()) {
        // 声明失守：四张可浏览表都有业务键（契约 §2.11.3 默认排序的前提）。
        SPDLOG_ERROR("data browser table has no business key | table={}", registered->name);
        return {DataBrowserQueryStatus::QueryFailed,
                error_body(DataBrowserQueryStatus::QueryFailed)};
    }

    // 每请求独立只读连接（200 ms busy 档 + user_version 校验 + 行情库原因码复用，
    // 契约 rest §2.11.3；与 §2.9 读路径同一实现，不复制原因码表）。
    TdReadConnection conn = TdReadConnection::open_market(market_db_path_(), busy_timeout_ms_);
    if (!conn.connected()) {
        // 降级：200，只有 available / reason 两个键（契约 rest §2.11.3）。
        return {DataBrowserQueryStatus::Ok, td_degraded_body(conn.reason())};
    }
    sqlite3* db = conn.handle();

    QueryDeadline deadline{.at = std::chrono::steady_clock::now() +
                                 std::chrono::milliseconds(limits_.query_timeout_ms)};
    const QueryProgressGuard progress_guard(db, limits_.progress_handler_ops, &deadline);

    // 1) total：与 items **共用同一 WHERE**（契约 rest §2.11.3：total 与 items 同源）。
    sqlite3_stmt* stmt = nullptr;
    std::string count_sql = "SELECT COUNT(*) FROM " + quoted_identifier(schema.name);
    if (!where_sql.empty()) {
        count_sql += " WHERE ";
        count_sql += where_sql;
    }
    if (sqlite3_prepare_v2(db, count_sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        const int code = sqlite3_extended_errcode(db);
        sqlite3_finalize(stmt);
        return failure_result(status_for_error(code), registered->name, db);
    }
    for (std::size_t i = 0; i < bindings.size(); ++i) {
        bind_value(stmt, static_cast<int>(i) + 1, bindings[i]);
    }
    const int count_step = sqlite3_step(stmt);
    if (count_step != SQLITE_ROW) {
        const int code = sqlite3_extended_errcode(db);
        sqlite3_finalize(stmt);
        return failure_result(status_for_error(code), registered->name, db);
    }
    const std::int64_t total = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);

    // 2) 深翻页护栏（契约 rest §2.11.1）：total > 100,000 且 100,000 ≤ offset < total。
    //    offset ≥ total 直接回空 items、不触发护栏；limit 不参与判据。total 是**过滤后**行数。
    if (total > limits_.deep_offset_row_count && params.offset >= limits_.deep_offset_min_offset &&
        static_cast<std::int64_t>(params.offset) < total) {
        SPDLOG_WARN("data browser deep offset rejected | table={} total={} offset={}",
                    registered->name, total, params.offset);
        return {DataBrowserQueryStatus::DeepOffsetForbidden,
                error_body(DataBrowserQueryStatus::DeepOffsetForbidden)};
    }
    if (static_cast<std::int64_t>(params.offset) >= total) {
        return {DataBrowserQueryStatus::Ok,
                nlohmann::json{
                    {"available", true}, {"total", total}, {"items", nlohmann::json::array()}}};
    }

    // 3) 当页行：表名 / 列名取自注册表与 dbschema 声明（白名单），标识符双引号；
    //    WHERE 与 total 同源，ORDER BY 由 sort/dir + 业务键 tie-break 组成。
    std::string sql = "SELECT ";
    for (std::size_t i = 0; i < schema.columns.size(); ++i) {
        if (i > 0) {
            sql += ", ";
        }
        sql += quoted_identifier(schema.columns[i].name);
    }
    sql += " FROM ";
    sql += quoted_identifier(schema.name);
    if (!where_sql.empty()) {
        sql += " WHERE ";
        sql += where_sql;
    }
    sql += " ORDER BY ";
    sql += order_by;
    sql += " LIMIT ? OFFSET ?";

    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        const int code = sqlite3_extended_errcode(db);
        sqlite3_finalize(stmt);
        return failure_result(status_for_error(code), registered->name, db);
    }
    for (std::size_t i = 0; i < bindings.size(); ++i) {
        bind_value(stmt, static_cast<int>(i) + 1, bindings[i]);
    }
    const int first_page_bind = static_cast<int>(bindings.size()) + 1;
    sqlite3_bind_int(stmt, first_page_bind, params.limit);
    sqlite3_bind_int(stmt, first_page_bind + 1, params.offset);

    nlohmann::json items = nlohmann::json::array();
    int step = SQLITE_OK;
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        nlohmann::json row = nlohmann::json::object();
        for (std::size_t i = 0; i < schema.columns.size(); ++i) {
            const dbschema::ColumnSchema& column = schema.columns[i];
            row[std::string(column.name)] = column_value(stmt, static_cast<int>(i), column.type);
        }
        items.push_back(std::move(row));
    }
    if (step != SQLITE_DONE) {
        const int code = sqlite3_extended_errcode(db);
        sqlite3_finalize(stmt);
        return failure_result(status_for_error(code), registered->name, db);
    }
    sqlite3_finalize(stmt);
    return {DataBrowserQueryStatus::Ok,
            nlohmann::json{{"available", true}, {"total", total}, {"items", std::move(items)}}};
}

}  // namespace dztrader::webui
