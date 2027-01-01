#include "td_transfers_query.h"

#include "td_list_query.h"
#include "td_read_db.h"
#include "td_row_json.h"

#include <spdlog/spdlog.h>
#include <sqlite3.h>

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dztrader::webui {

namespace {

/// 转账流水列表的游标作用域端点标识（参与 `td_cursor_scope` 指纹，契约 rest §2.9.2）。
/// 与委托/成交端点的指纹不同 → 其它端点的游标拿到这里必被拒（作用域不符 → 400）。
constexpr const char* kTransfersEndpoint = "GET /api/td/transfers";

/// 转账流水游标坐标（契约 rest §2.9.20）：与排序同源的
/// (时间锚, account_id, serial_key) 降序元组。
struct TransfersCursor {
    int32_t anchor = 0;
    std::string account_id;
    std::string serial_key;
};

/// 坐标文本 = `"%05d|<hex(account)>\x1f<hex(serial_key)>"`。
/// 业务键两段用 hex 编码保证定界安全（不经 UTF-8 引号/控制字符污染外层串）。
std::string encode_transfers_coord(const TransfersCursor& cursor) {
    return std::format("{:05d}|{}\x1f{}", cursor.anchor, td_hex_encode(cursor.account_id),
                       td_hex_encode(cursor.serial_key));
}

std::optional<TransfersCursor> decode_transfers_coord(std::string_view text) {
    if (text.size() < 5 + 1 || text[5] != '|') {
        return std::nullopt;
    }
    int32_t anchor = 0;
    const auto anchor_result = std::from_chars(text.data(), text.data() + 5, anchor);
    if (anchor_result.ec != std::errc{} || anchor_result.ptr != text.data() + 5) {
        return std::nullopt;
    }
    const std::string_view rest = text.substr(6);
    const auto separator = rest.find('\x1f');
    if (separator == std::string_view::npos) {
        return std::nullopt;
    }
    const std::optional<std::string> account = td_hex_decode(rest.substr(0, separator));
    const std::optional<std::string> serial_key = td_hex_decode(rest.substr(separator + 1));
    if (!account.has_value() || !serial_key.has_value()) {
        return std::nullopt;
    }
    return TransfersCursor{.anchor = anchor, .account_id = *account, .serial_key = *serial_key};
}

/// ext 键的静态白名单项：key 用于请求匹配，path 是静态 JSON path（只从该表拼 SQL，
/// 用户输入永不进入 SQL 文本）。
struct TransferExtKeySpec {
    const char* key;
    const char* path;
};

/// 契约 rest §2.9.20：数字键按数值排序（7 个）。
constexpr TransferExtKeySpec kNumericExtKeys[] = {
    {"plate_serial", "$.plate_serial"},   {"session_id", "$.session_id"},
    {"future_serial", "$.future_serial"}, {"trade_amount", "$.trade_amount"},
    {"cust_fee", "$.cust_fee"},           {"broker_fee", "$.broker_fee"},
    {"error_id", "$.error_id"},
};

/// 契约 rest §2.9.20：其余 20 个 ext 键按文本排序。
constexpr TransferExtKeySpec kTextExtKeys[] = {
    {"trade_date", "$.trade_date"},
    {"trading_day", "$.trading_day"},
    {"trade_time", "$.trade_time"},
    {"trade_code", "$.trade_code"},
    {"bank_id", "$.bank_id"},
    {"bank_branch_id", "$.bank_branch_id"},
    {"bank_acc_type", "$.bank_acc_type"},
    {"bank_account", "$.bank_account"},
    {"bank_serial", "$.bank_serial"},
    {"broker_id", "$.broker_id"},
    {"broker_branch_id", "$.broker_branch_id"},
    {"future_acc_type", "$.future_acc_type"},
    {"investor_id", "$.investor_id"},
    {"id_card_type", "$.id_card_type"},
    {"identified_card_no", "$.identified_card_no"},
    {"currency_id", "$.currency_id"},
    {"availability_flag", "$.availability_flag"},
    {"operator_code", "$.operator_code"},
    {"bank_new_account", "$.bank_new_account"},
    {"error_msg", "$.error_msg"},
};

const TransferExtKeySpec* find_ext_key_spec(std::string_view key,
                                            const TransferExtKeySpec* specs,
                                            std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
        if (key == specs[i].key) {
            return &specs[i];
        }
    }
    return nullptr;
}

/// ext 数字键排序 SQL（契约 rest §2.9.20）：非法 JSON / 非对象 / 缺键 / 空串 / null → 空值；
/// JSON 数值按数值；非空文本转数值。
std::string ext_numeric_sort_sql(const TransferExtKeySpec& spec) {
    const char* path = spec.path;
    return std::format(
        "(CASE WHEN json_valid(t.ext) THEN"
        " CASE WHEN json_type(t.ext, '$') = 'object' THEN"
        " CASE WHEN json_type(t.ext, '{}') IN ('integer', 'real') THEN json_extract(t.ext, '{}')"
        " WHEN json_type(t.ext, '{}') = 'text' THEN"
        " CASE WHEN json_extract(t.ext, '{}') = '' THEN NULL"
        " ELSE CAST(json_extract(t.ext, '{}') AS REAL) END"
        " ELSE NULL END"
        " ELSE NULL END"
        " ELSE NULL END)",
        path, path, path, path, path);
}

/// ext 文本键排序 SQL（契约 rest §2.9.20）：非法 JSON / 非对象 / 缺键 / 空串 / null → 空值；
/// JSON 文本按文本（UTF-8 字节序）；数值按文本。
std::string ext_text_sort_sql(const TransferExtKeySpec& spec) {
    const char* path = spec.path;
    return std::format(
        "(CASE WHEN json_valid(t.ext) THEN"
        " CASE WHEN json_type(t.ext, '$') = 'object' THEN"
        " CASE WHEN json_type(t.ext, '{}') = 'text' THEN"
        " CASE WHEN json_extract(t.ext, '{}') = '' THEN NULL ELSE json_extract(t.ext, '{}') END"
        " WHEN json_type(t.ext, '{}') IN ('integer', 'real') THEN"
        " CAST(json_extract(t.ext, '{}') AS TEXT)"
        " ELSE NULL END"
        " ELSE NULL END"
        " ELSE NULL END)",
        path, path, path, path, path);
}

/// 转账流水排序白名单 → SQL 排序键表达式（契约 rest §2.9.2/§2.9.20）；未命中返回 nullopt。
std::optional<std::string> transfers_sort_sql(std::string_view sort) {
    if (sort == "account_id") {
        return "t.account_id";
    }
    if (sort == "time") {
        return td_time_intraday_sql("t");
    }
    if (sort == "direction") {
        // 契约 rest §2.9.20 定义序：in -> out -> unknown（其它 / 异常归末位）。
        return "(CASE CAST(t.direction AS TEXT) WHEN 'in' THEN 1 WHEN 'out' THEN 2 ELSE 3 END)";
    }
    if (sort == "amount") {
        return "t.amount";
    }
    if (sort == "status") {
        // 契约 rest §2.9.20 定义序：valid -> reversed -> unconfirmed -> unknown。
        return "(CASE CAST(t.status AS TEXT) WHEN 'valid' THEN 1 WHEN 'reversed' THEN 2"
               " WHEN 'unconfirmed' THEN 3 ELSE 4 END)";
    }
    constexpr std::string_view kExtPrefix = "ext.";
    if (sort.substr(0, kExtPrefix.size()) == kExtPrefix) {
        const std::string_view key = sort.substr(kExtPrefix.size());
        if (const TransferExtKeySpec* numeric =
                find_ext_key_spec(key, kNumericExtKeys, std::size(kNumericExtKeys));
            numeric != nullptr) {
            return ext_numeric_sort_sql(*numeric);
        }
        if (const TransferExtKeySpec* text =
                find_ext_key_spec(key, kTextExtKeys, std::size(kTextExtKeys));
            text != nullptr) {
            return ext_text_sort_sql(*text);
        }
    }
    return std::nullopt;
}

}  // namespace

TdTransfersQuery::TdTransfersQuery(TdDbPaths db_paths, int busy_timeout_ms)
    : db_paths_(std::move(db_paths)),
      busy_timeout_ms_(busy_timeout_ms) {}

std::optional<TdTransfersQuery::Params> TdTransfersQuery::parse(
    const std::function<std::string(std::string_view)>& param) {
    // 基础参数校验共用同一份实现（`td_list_query.h`）；排序白名单因端点而异
    // （契约 rest §2.9.2/§2.9.20）。
    return td_parse_list_params_with_sort(
        param, [](std::string_view sort) { return transfers_sort_sql(sort).has_value(); });
}

std::optional<nlohmann::json> TdTransfersQuery::execute(
    const Params& params,
    const std::vector<std::string>& online_accounts,
    const std::optional<std::string>& trading_day) const {
    // 历史模式（请求带 `date`，契约 rest §2.9.20）：按该交易日直查交易库。
    const bool history = params.date.has_value();
    // 有效排序（契约 rest §2.9.2/§2.9.20）：sort 缺省 = 既有默认序（SQL / 绑定 / 游标坐标
    // 完全不变）；给出时按白名单列排序，tie-break 恒为 (account_id, serial_key) 升序。
    const bool sorted = !params.sort.empty();
    std::string sort_expr;
    if (sorted) {
        std::optional<std::string> expr = transfers_sort_sql(params.sort);
        if (!expr.has_value()) {
            return std::nullopt;  // parse 已校验白名单；防御直接构造的 Params
        }
        sort_expr = std::move(*expr);
    }
    // 信封：历史模式 `trading_day` = 请求的 date；缺省 = 当前交易日（无在线账户为 null）；
    // `online_accounts` 始终是实时在线集合。
    nlohmann::json body = td_list_envelope(history ? params.date : trading_day, online_accounts);

    // 游标作用域（契约 rest §2.9.2/§2.9.20）：端点 + accounts + 端点日期口径。历史模式
    // token 带 `h\x1f` 前缀，实时模式是当前交易日文本 → 跨模式 / 跨日期游标一律 400。
    // 校验在「空列表」早退之前——作用域不符 / 非法游标不静默返回空页。
    const bool has_scope = history || trading_day.has_value();
    uint64_t scope = 0;
    if (history) {
        scope = td_cursor_scope_sorted(kTransfersEndpoint, params.accounts,
                                       td_history_scope_token(*params.date), params.sort,
                                       params.sort_desc);
    } else if (trading_day.has_value()) {
        scope = td_cursor_scope_sorted(kTransfersEndpoint, params.accounts, *trading_day,
                                       params.sort, params.sort_desc);
    }
    std::optional<TransfersCursor> cursor;
    std::optional<TdSortCoord> sort_cursor;
    if (!params.cursor.empty()) {
        if (!has_scope) {
            return std::nullopt;  // 无当前交易日 = 无有效游标作用域
        }
        const std::optional<std::string> coord = td_decode_cursor(params.cursor, scope);
        if (!coord.has_value()) {
            return std::nullopt;
        }
        if (sorted) {
            sort_cursor = td_decode_sort_coord(*coord, /*tie_count=*/2);
            if (!sort_cursor.has_value() || sort_cursor->ties[0].kind != TdSortValue::Kind::Text ||
                sort_cursor->ties[1].kind != TdSortValue::Kind::Text) {
                return std::nullopt;
            }
        } else {
            cursor = decode_transfers_coord(*coord);
            if (!cursor.has_value()) {
                return std::nullopt;
            }
        }
    }

    // 无在线账户 / 无当前交易日（且非历史模式）：空列表语义（不是错误）。但仍需探测
    // 交易库可用性——「库不可读」与「今天没数据」是不同事实（契约 rest §2.9.8）。
    if (!history && !trading_day.has_value()) {
        return td_list_with_availability(std::move(body), db_paths_.trade(), busy_timeout_ms_);
    }

    // 账户范围：任何模式都不与在线集合求交；空 = 全部账户（含离线 / 已删除）。
    const std::vector<std::string>& scope_accounts = params.accounts;

    // 只读连接 + schema 版本校验（契约 rest §2.9.8），与其它读端点同一实现。
    TdReadConnection conn = TdReadConnection::open(db_paths_.trade(), busy_timeout_ms_);
    if (!conn.connected()) {
        return td_degraded_body(conn.reason());
    }
    sqlite3* db = conn.handle();

    // 主查询：交易库内完成分页，不 JOIN（契约 rest §2.9.20 不读行情库）。
    // 排序给定时才追加排序列（既有 8 列下标不变；默认路径 SQL 完全不变）。
    constexpr int kSortValueColumn = 8;
    std::string sql =
        "SELECT t.account_id, t.date, t.time, t.direction, t.amount, t.status, t.ext,"
        " t.serial_key";
    if (sorted) {
        sql += ", " + sort_expr;
    }
    sql += " FROM transfer_serials t";
    sql += " WHERE t.date = ?";
    if (!scope_accounts.empty()) {
        sql += " AND t.account_id IN (";
        for (size_t i = 0; i < scope_accounts.size(); ++i) {
            sql += i == 0 ? "?" : ",?";
        }
        sql += ")";
    }
    const std::string anchor_sql = td_time_anchor_sql("t");
    std::vector<TdSqlBindValue> sorted_cursor_binds;
    if (sorted) {
        // 排序键 + 业务唯一键 (account_id, serial_key) 升序 tie-break；续页条件与 ORDER BY
        // 同源（契约 rest §2.9.2/§2.9.20，禁止 OFFSET）。
        if (sort_cursor.has_value()) {
            const std::vector<TdSqlBindValue> tie_binds = {
                td_sql_bind_text(sort_cursor->ties[0].text),
                td_sql_bind_text(sort_cursor->ties[0].text),
                td_sql_bind_text(sort_cursor->ties[1].text)};
            sql += " AND " + td_sort_continuation_sql(
                                 sort_expr, params.sort_desc, sort_cursor->key,
                                 "(t.account_id > ? OR (t.account_id = ? AND t.serial_key > ?))",
                                 tie_binds, &sorted_cursor_binds);
        }
        sql += " ORDER BY " + sort_expr + (params.sort_desc ? " DESC" : " ASC") +
               ", t.account_id ASC, t.serial_key ASC LIMIT ?";
    } else {
        if (cursor.has_value()) {
            // 游标坐标 = 与排序同源的 (时间锚, account_id, serial_key) 降序元组，
            // 下一页取「更旧」的行（严格小于）。禁用 OFFSET（契约 rest §2.9.20）。
            sql += std::format(
                " AND ({} < ? OR ({} = ? AND (t.account_id < ? OR (t.account_id = ? AND"
                " t.serial_key < ?))))",
                anchor_sql, anchor_sql);
        }
        sql += std::format(" ORDER BY {} DESC, t.account_id DESC, t.serial_key DESC LIMIT ?",
                           anchor_sql);
    }

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        const int code = sqlite3_extended_errcode(db);
        SPDLOG_WARN("td transfers query prepare failed | error=\"{}\"", sqlite3_errmsg(db));
        sqlite3_finalize(stmt);
        return td_degraded_body(td_sqlite_error_reason(code));
    }

    // 绑定顺序 = SQL 出现顺序：交易日（历史模式 = 请求 date）、账户集合、游标坐标
    // （时间锚 ×2 + account_id ×2 + serial_key）。
    int bind_index = 1;
    const std::string& day_text = history ? *params.date : *trading_day;
    sqlite3_bind_text(stmt, bind_index++, day_text.c_str(), -1, SQLITE_TRANSIENT);
    for (const auto& account : scope_accounts) {
        sqlite3_bind_text(stmt, bind_index++, account.c_str(), -1, SQLITE_TRANSIENT);
    }
    if (sorted) {
        for (const TdSqlBindValue& bind : sorted_cursor_binds) {
            td_bind_sql_value(stmt, bind_index++, bind);
        }
    } else if (cursor.has_value()) {
        sqlite3_bind_int(stmt, bind_index++, cursor->anchor);
        sqlite3_bind_int(stmt, bind_index++, cursor->anchor);
        sqlite3_bind_text(stmt, bind_index++, cursor->account_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, bind_index++, cursor->account_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, bind_index++, cursor->serial_key.c_str(), -1, SQLITE_TRANSIENT);
    }
    // 多取一行判断是否还有下一页。
    sqlite3_bind_int(stmt, bind_index, params.limit + 1);

    std::vector<TdTransferSerialRecord> rows;
    rows.reserve(static_cast<size_t>(params.limit));
    bool has_more = false;
    TransfersCursor last{};
    TdSortCoord last_sort_coord{};
    int step = SQLITE_OK;
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (rows.size() == static_cast<size_t>(params.limit)) {
            has_more = true;
            break;
        }
        TdTransferSerialRecord row;
        row.account_id = td_column_text(stmt, 0);
        row.date = td_column_text(stmt, 1);
        row.time = sqlite3_column_int(stmt, 2);
        row.direction = td_column_text(stmt, 3);
        row.amount = sqlite3_column_double(stmt, 4);
        row.status = td_column_text(stmt, 5);
        row.ext = td_column_text(stmt, 6);
        const std::string serial_key = td_column_text(stmt, 7);

        const TdSortValue sort_value =
            sorted ? td_read_sort_value(stmt, kSortValueColumn) : TdSortValue::null_value();
        rows.push_back(std::move(row));
        if (sorted) {
            last_sort_coord = TdSortCoord{sort_value,
                                          {TdSortValue::text_value(rows.back().account_id),
                                           TdSortValue::text_value(serial_key)}};
        } else {
            last.anchor = td_time_anchor(rows.back().time);
            last.account_id = rows.back().account_id;
            last.serial_key = serial_key;
        }
    }
    sqlite3_finalize(stmt);
    if (step != SQLITE_ROW && step != SQLITE_DONE) {
        const int code = sqlite3_extended_errcode(db);
        SPDLOG_WARN("td transfers query step failed | error=\"{}\"", sqlite3_errmsg(db));
        return td_degraded_body(td_sqlite_error_reason(code));
    }

    nlohmann::json items = nlohmann::json::array();
    for (const auto& row : rows) {
        items.push_back(td_transfer_serial_row_json(row));
    }

    body["items"] = std::move(items);
    if (has_more) {
        if (sorted) {
            body["next_cursor"] = td_encode_cursor(
                scope, td_encode_sort_coord(last_sort_coord.key, last_sort_coord.ties));
        } else {
            body["next_cursor"] = td_encode_cursor(scope, encode_transfers_coord(last));
        }
    }
    return body;
}

}  // namespace dztrader::webui
