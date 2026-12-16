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

}  // namespace

TdTransfersQuery::TdTransfersQuery(TdDbPaths db_paths, int busy_timeout_ms)
    : db_paths_(std::move(db_paths)),
      busy_timeout_ms_(busy_timeout_ms) {}

std::optional<TdTransfersQuery::Params> TdTransfersQuery::parse(
    const std::function<std::string(std::string_view)>& param) {
    // 参数校验与委托/成交共用同一份实现（`td_list_query.h`）。
    return td_parse_list_params(param);
}

std::optional<nlohmann::json> TdTransfersQuery::execute(
    const Params& params,
    const std::vector<std::string>& online_accounts,
    const std::optional<std::string>& trading_day) const {
    // 历史模式（请求带 `date`，契约 rest §2.9.20）：按该交易日直查交易库。
    const bool history = params.date.has_value();
    // 信封：历史模式 `trading_day` = 请求的 date；缺省 = 当前交易日（无在线账户为 null）；
    // `online_accounts` 始终是实时在线集合。
    nlohmann::json body = td_list_envelope(history ? params.date : trading_day, online_accounts);

    // 游标作用域（契约 rest §2.9.2/§2.9.20）：端点 + accounts + 端点日期口径。历史模式
    // token 带 `h\x1f` 前缀，实时模式是当前交易日文本 → 跨模式 / 跨日期游标一律 400。
    // 校验在「空列表」早退之前——作用域不符 / 非法游标不静默返回空页。
    const bool has_scope = history || trading_day.has_value();
    uint64_t scope = 0;
    if (history) {
        scope = td_cursor_scope(kTransfersEndpoint, params.accounts,
                                td_history_scope_token(*params.date));
    } else if (trading_day.has_value()) {
        scope = td_cursor_scope(kTransfersEndpoint, params.accounts, *trading_day);
    }
    std::optional<TransfersCursor> cursor;
    if (!params.cursor.empty()) {
        if (!has_scope) {
            return std::nullopt;  // 无当前交易日 = 无有效游标作用域
        }
        const std::optional<std::string> coord = td_decode_cursor(params.cursor, scope);
        if (!coord.has_value()) {
            return std::nullopt;
        }
        cursor = decode_transfers_coord(*coord);
        if (!cursor.has_value()) {
            return std::nullopt;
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
    std::string sql =
        "SELECT t.account_id, t.date, t.time, t.direction, t.amount, t.status, t.ext,"
        " t.serial_key"
        " FROM transfer_serials t"
        " WHERE t.date = ?";
    if (!scope_accounts.empty()) {
        sql += " AND t.account_id IN (";
        for (size_t i = 0; i < scope_accounts.size(); ++i) {
            sql += i == 0 ? "?" : ",?";
        }
        sql += ")";
    }
    const std::string anchor_sql = td_time_anchor_sql("t");
    if (cursor.has_value()) {
        // 游标坐标 = 与排序同源的 (时间锚, account_id, serial_key) 降序元组，
        // 下一页取「更旧」的行（严格小于）。禁用 OFFSET（契约 rest §2.9.20）。
        sql += std::format(
            " AND ({} < ? OR ({} = ? AND (t.account_id < ? OR (t.account_id = ? AND"
            " t.serial_key < ?))))",
            anchor_sql, anchor_sql);
    }
    sql +=
        std::format(" ORDER BY {} DESC, t.account_id DESC, t.serial_key DESC LIMIT ?", anchor_sql);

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
    if (cursor.has_value()) {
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

        rows.push_back(std::move(row));
        last.anchor = td_time_anchor(rows.back().time);
        last.account_id = rows.back().account_id;
        last.serial_key = serial_key;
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
        body["next_cursor"] = td_encode_cursor(scope, encode_transfers_coord(last));
    }
    return body;
}

}  // namespace dztrader::webui
