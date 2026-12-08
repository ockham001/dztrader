#include "data_browser_query.h"

#include "data_browser_registry.h"

#include <spdlog/spdlog.h>
#include <sqlite3.h>

#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <dztrader/dbschema/table_schema.h>

namespace dztrader::webui {

namespace {

/// 双引号限定标识符：表名 / 列名只来自注册表与 `dbschema` 声明（白名单），无内部引号。
std::string quoted(std::string_view identifier) {
    std::string quoted_identifier;
    quoted_identifier.reserve(identifier.size() + 2);
    quoted_identifier += '"';
    quoted_identifier += identifier;
    quoted_identifier += '"';
    return quoted_identifier;
}

/// 默认排序 = 业务键列按声明序升序（契约 rest §2.11.3；业务键唯一，分页无重复无遗漏）。
std::string business_key_order_by(const dbschema::TableSchema& schema) {
    const std::span<const std::string_view> key_columns = dbschema::business_key_columns(schema);
    std::string order_by;
    for (std::size_t i = 0; i < key_columns.size(); ++i) {
        if (i > 0) {
            order_by += ", ";
        }
        order_by += quoted(key_columns[i]);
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

/// 契约 rest §2.11.3 的错误体（文案只在本文定义一次）。
nlohmann::json error_body(DataBrowserQueryStatus status) {
    switch (status) {
        case DataBrowserQueryStatus::InvalidTable:
            return nlohmann::json{{"error", "invalid table"}, {"code", "invalid_table"}};
        case DataBrowserQueryStatus::BadRequest:
            return nlohmann::json{{"error", "bad request"}};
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

DataBrowserQuery::DataBrowserQuery(std::function<std::string()> market_db_path,
                                   int busy_timeout_ms,
                                   DataBrowserQueryLimits limits)
    : market_db_path_(std::move(market_db_path)),
      busy_timeout_ms_(busy_timeout_ms),
      limits_(limits) {}

std::optional<DataBrowserQueryParams> DataBrowserQuery::parse(
    const std::function<std::string(std::string_view)>& param) {
    // 本票只支持 offset / limit（issue #698）：sort / dir / filters 属 #699，有值即 400。
    // 静默忽略会让调用方误以为排序/过滤已生效（契约 rest §2.11.3 参数错误口径）。
    for (const char* unsupported : {"sort", "dir", "filters"}) {
        if (!param(unsupported).empty()) {
            return std::nullopt;
        }
    }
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

    // 1) total：与 items 同条件（本票无过滤 = 整表 COUNT(*)，契约 rest §2.11.3）。
    sqlite3_stmt* stmt = nullptr;
    const std::string count_sql = "SELECT COUNT(*) FROM " + quoted(schema.name);
    if (sqlite3_prepare_v2(db, count_sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        const int code = sqlite3_extended_errcode(db);
        sqlite3_finalize(stmt);
        return failure_result(status_for_error(code), registered->name, db);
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
    //    offset ≥ total 直接回空 items、不触发护栏；limit 不参与判据。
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
    //    默认排序 = 业务键声明序升序（契约 rest §2.11.3，分页稳定）。
    const std::string order_by = business_key_order_by(schema);
    if (order_by.empty()) {
        // 声明失守：四张可浏览表都有业务键（契约 §2.11.3 默认排序的前提）。
        SPDLOG_ERROR("data browser table has no business key | table={}", registered->name);
        return {DataBrowserQueryStatus::QueryFailed,
                error_body(DataBrowserQueryStatus::QueryFailed)};
    }
    std::string sql = "SELECT ";
    for (std::size_t i = 0; i < schema.columns.size(); ++i) {
        if (i > 0) {
            sql += ", ";
        }
        sql += quoted(schema.columns[i].name);
    }
    sql += " FROM ";
    sql += quoted(schema.name);
    sql += " ORDER BY ";
    sql += order_by;
    sql += " LIMIT ? OFFSET ?";

    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        const int code = sqlite3_extended_errcode(db);
        sqlite3_finalize(stmt);
        return failure_result(status_for_error(code), registered->name, db);
    }
    sqlite3_bind_int(stmt, 1, params.limit);
    sqlite3_bind_int(stmt, 2, params.offset);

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
