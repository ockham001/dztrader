#include "data_browser_delete.h"

#include "data_browser_registry.h"
#include "td_read_db.h"

#include <spdlog/spdlog.h>
#include <sqlite3.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <dztrader/dbschema/table_schema.h>
#include <dztrader/marketstore/market_db.h>

namespace dztrader::webui {

namespace {

using dbschema::ColumnSchema;
using dbschema::ColumnType;
using dbschema::TableSchema;

/// 行情库写连接 RAII（析构 `sqlite3_close`）。
///
/// 打开语义与只读连接一致（存在性检查 → `sqlite3_open_v2` → busy 档 → user_version 校验），
/// 差别只有访问模式：`SQLITE_OPEN_READWRITE`、**严禁** `SQLITE_OPEN_CREATE`——dzweb 永不
/// 创建或重建行情库（契约 rest §2.11.5；ADR 0073 决策 4 的边界不变）。
/// 错误分类与 schema 探测复用 `td_read_db` 的读/写共用实现
/// （`td_market_db_reason` / `td_probe_schema_version`），本文件不持第二份映射。
class MarketWriteConnection {
public:
    /// 打开写连接并校验 schema 版本。
    ///
    /// 打开失败 / 库不存在 / schema 版本不符 → `connected()==false` 且 `reason()` 有效
    /// （`kTdMarketReason*` 一套）。
    static MarketWriteConnection open(const std::string& db_path, int busy_timeout_ms) {
        std::error_code ec;
        if (db_path.empty() || !std::filesystem::exists(db_path, ec) || ec) {
            return MarketWriteConnection(nullptr, kTdMarketReasonNotFound);
        }
        sqlite3* db = nullptr;
        if (sqlite3_open_v2(db_path.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
            const int code = db != nullptr ? sqlite3_extended_errcode(db) : SQLITE_CANTOPEN;
            if (db != nullptr) {
                sqlite3_close(db);
            }
            const char* reason = td_market_db_reason(code);
            return MarketWriteConnection(nullptr,
                                         reason != nullptr ? reason : kTdMarketReasonOpenFailed);
        }
        sqlite3_busy_timeout(db, busy_timeout_ms);
        int probe_code = 0;
        switch (td_probe_schema_version(db, marketstore::kMarketSchemaVersion, &probe_code)) {
            case TdSchemaProbeOutcome::Match:
                return MarketWriteConnection(db, nullptr);
            case TdSchemaProbeOutcome::Mismatch:
                sqlite3_close(db);
                return MarketWriteConnection(nullptr, kTdMarketReasonSchemaMismatch);
            case TdSchemaProbeOutcome::Failed:
                break;
        }
        sqlite3_close(db);
        const char* reason = td_market_db_reason(probe_code);
        return MarketWriteConnection(nullptr,
                                     reason != nullptr ? reason : kTdMarketReasonOpenFailed);
    }

    ~MarketWriteConnection() {
        if (db_ != nullptr) {
            sqlite3_close(db_);
        }
    }

    // 独占句柄：禁拷贝（返回值构造由 C++17 保证的拷贝消除承担）。
    MarketWriteConnection(const MarketWriteConnection&) = delete;
    MarketWriteConnection& operator=(const MarketWriteConnection&) = delete;

    [[nodiscard]] bool connected() const noexcept { return db_ != nullptr; }
    [[nodiscard]] const char* reason() const noexcept { return reason_; }
    [[nodiscard]] sqlite3* handle() const noexcept { return db_; }

private:
    MarketWriteConnection(sqlite3* db, const char* reason) noexcept
        : db_(db),
          reason_(reason) {}

    sqlite3* db_ = nullptr;
    const char* reason_ = nullptr;  ///< nullptr = 连接可用
};

/// 删除状态 → 契约 rest §2.11.4 的机器可读 code（审计日志用；响应体的 code 在
/// `error_body` / `store_unavailable_body` 定义，两处同值）。
const char* delete_status_code(DataBrowserDeleteStatus status) {
    switch (status) {
        case DataBrowserDeleteStatus::Ok:
            return "ok";
        case DataBrowserDeleteStatus::InvalidTable:
            return "invalid_table";
        case DataBrowserDeleteStatus::InvalidRows:
            return "invalid_rows";
        case DataBrowserDeleteStatus::TooManyRows:
            return "too_many_rows";
        case DataBrowserDeleteStatus::StoreUnavailable:
            return "store_unavailable";
        case DataBrowserDeleteStatus::DeleteFailed:
            return "delete_failed";
    }
    return "delete_failed";
}

/// 契约 rest §2.11.4 的 400 / 500 错误体：只有 error / code 两个键。
nlohmann::json error_body(DataBrowserDeleteStatus status) {
    switch (status) {
        case DataBrowserDeleteStatus::InvalidTable:
            return nlohmann::json{{"error", "invalid table"}, {"code", "invalid_table"}};
        case DataBrowserDeleteStatus::InvalidRows:
            return nlohmann::json{{"error", "invalid rows"}, {"code", "invalid_rows"}};
        case DataBrowserDeleteStatus::TooManyRows:
            return nlohmann::json{{"error", "too many rows, split into batches"},
                                  {"code", "too_many_rows"}};
        case DataBrowserDeleteStatus::DeleteFailed:
            return nlohmann::json{{"error", "delete failed"}, {"code", "delete_failed"}};
        case DataBrowserDeleteStatus::StoreUnavailable:
            break;  // 503 体带 reason，由 store_unavailable_body 提供
        case DataBrowserDeleteStatus::Ok:
            break;
    }
    return nlohmann::json::object();
}

/// 契约 rest §2.11.4 的 503 体：`{error,code,reason}`（**不含** `available`，不是降级体）。
nlohmann::json store_unavailable_body(const char* reason) {
    return nlohmann::json{
        {"error", "market db unavailable"}, {"code", "store_unavailable"}, {"reason", reason}};
}

/// 失败审计日志（契约 rest §2.11.4）：400 / 503 记 WARN，500 记 ERROR 并带 sqlite 错误文本
/// （自由文本 key `error` 必须双引号，§四日志规范）。
void log_failure(std::string_view table,
                 std::int64_t requested,
                 std::string_view operator_name,
                 DataBrowserDeleteStatus status,
                 std::string_view sqlite_error = {}) {
    const char* code = delete_status_code(status);
    if (status == DataBrowserDeleteStatus::DeleteFailed) {
        SPDLOG_ERROR(
            "data browser delete failed | table={} requested={} user={} code={} error=\"{}\"",
            table, requested, operator_name, code, sqlite_error);
        return;
    }
    SPDLOG_WARN("data browser delete failed | table={} requested={} user={} code={}", table,
                requested, operator_name, code);
}

/// 一个业务键的标量绑定值（校验通过后一律 `sqlite3_bind`，不拼进 SQL 文本）。
struct DeleteValue {
    enum class Kind : std::uint8_t { Integer, Real, Text } kind = Kind::Text;
    std::int64_t integer = 0;
    double real = 0.0;
    std::string text;
};

/// 按列声明类型校验 JSON 值并落成绑定值（契约 rest §2.11.4：text → JSON string、
/// integer → JSON integer、real → JSON number；null / 其它类型一律 invalid_rows）。
bool make_delete_value(ColumnType type, const nlohmann::json& value, DeleteValue& binding) {
    switch (type) {
        case ColumnType::Text:
            if (!value.is_string()) {
                return false;
            }
            binding.kind = DeleteValue::Kind::Text;
            binding.text = value.get<std::string>();
            return true;
        case ColumnType::Integer:
            if (!value.is_number_integer()) {
                return false;
            }
            // 超出 int64 的非负整数 token（number_unsigned）直接 get<int64_t> 会抛
            // out_of_range：按 double 绑定（与行查询的过滤值同一处理），这类值不命中任何行。
            if (value.is_number_unsigned() &&
                value.get<std::uint64_t>() >
                    static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                binding.kind = DeleteValue::Kind::Real;
                binding.real = static_cast<double>(value.get<std::uint64_t>());
                return true;
            }
            binding.kind = DeleteValue::Kind::Integer;
            binding.integer = value.get<std::int64_t>();
            return true;
        case ColumnType::Real:
            if (!value.is_number()) {
                return false;
            }
            binding.kind = DeleteValue::Kind::Real;
            binding.real = value.get<double>();
            return true;
    }
    return false;
}

/// 按绑定值的存储类型绑到第 index（1 起）个占位符。
void bind_delete_value(sqlite3_stmt* stmt, int index, const DeleteValue& binding) {
    switch (binding.kind) {
        case DeleteValue::Kind::Integer:
            sqlite3_bind_int64(stmt, index, binding.integer);
            return;
        case DeleteValue::Kind::Real:
            sqlite3_bind_double(stmt, index, binding.real);
            return;
        case DeleteValue::Kind::Text:
            sqlite3_bind_text(stmt, index, binding.text.c_str(),
                              static_cast<int>(binding.text.size()), SQLITE_TRANSIENT);
            return;
    }
}

}  // namespace

DataBrowserDelete::DataBrowserDelete(std::function<std::string()> market_db_path,
                                     int busy_timeout_ms)
    : market_db_path_(std::move(market_db_path)),
      busy_timeout_ms_(busy_timeout_ms) {}

DataBrowserDeleteResult DataBrowserDelete::execute(const std::string& table,
                                                   const std::string& request_body,
                                                   const std::string& operator_name) const {
    // 1) 表校验（契约 rest §2.11.4：不在注册表或 deletable=false → 400 invalid_table）。
    const DataBrowserTable* registered = find_browsable_table(table);
    if (registered == nullptr || !registered->deletable) {
        // 未进白名单的 table 是 URL 路径段（用户可控）：日志里按自由文本加引号，
        // 否则含空格 / 等号的值会破坏 `prose | k=v` 行结构；其余路径的 table 已等于注册表名。
        SPDLOG_WARN(
            "data browser delete failed | table=\"{}\" requested=0 user={} code=invalid_table",
            table, operator_name);
        return {DataBrowserDeleteStatus::InvalidTable,
                error_body(DataBrowserDeleteStatus::InvalidTable)};
    }
    const TableSchema& schema = *registered->schema;
    // 业务键列清单唯一来源：dbschema 声明（禁止第二份列清单）。
    const std::span<const std::string_view> key_columns = dbschema::business_key_columns(schema);
    if (key_columns.empty()) {
        // 声明失守：四张可浏览表都有业务键（契约 §2.11.4 的 WHERE 推导前提）。
        SPDLOG_ERROR("data browser delete table has no business key | table={}", registered->name);
        return {DataBrowserDeleteStatus::DeleteFailed,
                error_body(DataBrowserDeleteStatus::DeleteFailed)};
    }

    // 2) body / rows 校验（契约 rest §2.11.4：400 invalid_rows）。全部在打开库之前——
    //    参数非法与行情库可用性无关，也不该先付 15 s 写锁等待。
    const auto invalid_rows = [&](std::int64_t requested) {
        log_failure(table, requested, operator_name, DataBrowserDeleteStatus::InvalidRows);
        return DataBrowserDeleteResult{DataBrowserDeleteStatus::InvalidRows,
                                       error_body(DataBrowserDeleteStatus::InvalidRows)};
    };
    nlohmann::json parsed;
    try {
        parsed = nlohmann::json::parse(request_body);
    } catch (const nlohmann::json::exception&) {
        return invalid_rows(0);
    }
    if (!parsed.is_object()) {
        return invalid_rows(0);
    }
    const auto rows_it = parsed.find("rows");
    if (rows_it == parsed.end() || !rows_it->is_array()) {
        return invalid_rows(0);
    }
    const auto requested = static_cast<std::int64_t>(rows_it->size());
    if (requested == 0) {
        return invalid_rows(0);
    }
    // 3) 上限校验也在打开库之前（契约 §2.11.4：超过 → 400 too_many_rows）。
    if (requested > kDataBrowserDeleteMaxRows) {
        log_failure(table, requested, operator_name, DataBrowserDeleteStatus::TooManyRows);
        return {DataBrowserDeleteStatus::TooManyRows,
                error_body(DataBrowserDeleteStatus::TooManyRows)};
    }

    // 每一行：必须且只能包含该表的业务键列，值类型按列声明校验。
    std::vector<std::vector<DeleteValue>> rows;
    rows.reserve(static_cast<std::size_t>(requested));
    for (const nlohmann::json& element : *rows_it) {
        if (!element.is_object() || element.size() != key_columns.size()) {
            return invalid_rows(requested);
        }
        std::vector<DeleteValue> row;
        row.reserve(key_columns.size());
        for (const ColumnSchema& column : schema.columns) {
            if (!is_business_key_column(schema, column.name)) {
                continue;
            }
            const auto value_it = element.find(std::string(column.name));
            if (value_it == element.end()) {
                return invalid_rows(requested);
            }
            DeleteValue binding;
            if (!make_delete_value(column.type, *value_it, binding)) {
                return invalid_rows(requested);
            }
            row.push_back(std::move(binding));
        }
        // element.size() == 业务键列数且每个业务键都命中 → 不存在多出的非业务键列。
        if (row.size() != key_columns.size()) {
            return invalid_rows(requested);
        }
        rows.push_back(std::move(row));
    }

    // 4) 审计日志：请求记 WARN（安全敏感操作，契约 §2.11.4）。
    SPDLOG_WARN("data browser delete requested | table={} requested={} user={}", registered->name,
                requested, operator_name);

    // 5) 写连接（15 s 写者档 + user_version 校验；不建库、不降级）。
    MarketWriteConnection conn = MarketWriteConnection::open(market_db_path_(), busy_timeout_ms_);
    if (!conn.connected()) {
        const char* reason = conn.reason();
        log_failure(table, requested, operator_name, DataBrowserDeleteStatus::StoreUnavailable);
        return {DataBrowserDeleteStatus::StoreUnavailable, store_unavailable_body(reason)};
    }
    sqlite3* db = conn.handle();

    // 事务内失败的统一出口：只有 BUSY / LOCKED（等锁）→ 503 busy，其余 → 500
    // delete_failed（结果未知，前端不得声称删除成功）。先把 `sqlite3_errmsg` 拷成 string
    // （ROLLBACK 会覆盖错误信息），再回滚。
    const auto fail_in_transaction = [&](int code) {
        const std::string error = sqlite3_errmsg(db);
        (void)sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        if (td_is_busy_error(code)) {
            log_failure(table, requested, operator_name, DataBrowserDeleteStatus::StoreUnavailable);
            return DataBrowserDeleteResult{DataBrowserDeleteStatus::StoreUnavailable,
                                           store_unavailable_body(kTdMarketReasonBusy)};
        }
        log_failure(table, requested, operator_name, DataBrowserDeleteStatus::DeleteFailed, error);
        return DataBrowserDeleteResult{DataBrowserDeleteStatus::DeleteFailed,
                                       error_body(DataBrowserDeleteStatus::DeleteFailed)};
    };

    // 6) 单事务：BEGIN IMMEDIATE 提前拿写锁（等锁超时 → 503 busy）。
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK) {
        return fail_in_transaction(sqlite3_extended_errcode(db));
    }

    // 7) 一条 prepared DELETE，逐行 reset / clear_bindings / step；WHERE 由业务键推导，
    //    标识符只来自声明并双引号，值一律绑定（SQL 文本不拼接任何用户输入）。
    std::string sql = "DELETE FROM " + quoted_identifier(schema.name) + " WHERE ";
    bool first_key = true;
    for (const ColumnSchema& column : schema.columns) {
        if (!is_business_key_column(schema, column.name)) {
            continue;
        }
        if (!first_key) {
            sql += " AND ";
        }
        first_key = false;
        sql += quoted_identifier(column.name) + " = ?";
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        const int code = sqlite3_extended_errcode(db);
        sqlite3_finalize(stmt);
        return fail_in_transaction(code);
    }
    std::int64_t deleted = 0;
    for (const std::vector<DeleteValue>& row : rows) {
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
        for (std::size_t i = 0; i < row.size(); ++i) {
            bind_delete_value(stmt, static_cast<int>(i) + 1, row[i]);
        }
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            const int code = sqlite3_extended_errcode(db);
            sqlite3_finalize(stmt);
            return fail_in_transaction(code);
        }
        // 重复业务键天然只算一次：changes 是该语句实际删除的行数。
        deleted += sqlite3_changes(db);
    }
    sqlite3_finalize(stmt);

    // 8) 提交（失败 = 结果未知 → 500，前端不得声称删除成功）。
    if (sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) {
        return fail_in_transaction(sqlite3_extended_errcode(db));
    }

    SPDLOG_INFO("data browser delete done | table={} requested={} deleted={} user={}",
                registered->name, requested, deleted, operator_name);
    return {DataBrowserDeleteStatus::Ok, nlohmann::json{{"deleted", deleted}}};
}

}  // namespace dztrader::webui
