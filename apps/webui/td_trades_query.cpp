#include "td_trades_query.h"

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

/// 成交列表的游标作用域端点标识（参与 `td_cursor_scope` 指纹，契约 rest §2.9.2）。
/// 与委托端点的指纹不同 → 委托游标拿到成交端点必被拒（作用域不符 → 400）。
constexpr const char* kTradesEndpoint = "GET /api/td/trades";

/// 成交游标坐标（契约 rest §2.9.2/§2.9.6）：与 sort_key 同源的
/// (时间锚, account_id, exchange_id, trade_id) 降序元组。
struct TradesCursor {
    int32_t anchor = 0;
    std::string account_id;
    std::string exchange_id;
    std::string trade_id;
};

/// 坐标文本 = `"%05d|<hex(account)>\x1f<hex(exchange)>\x1f<hex(trade_id)>"`。
/// 业务键三段用 hex 编码保证定界安全（不经 UTF-8 引号/控制字符污染外层串）。
std::string encode_trades_coord(const TradesCursor& cursor) {
    return std::format("{:05d}|{}\x1f{}\x1f{}", cursor.anchor, td_hex_encode(cursor.account_id),
                       td_hex_encode(cursor.exchange_id), td_hex_encode(cursor.trade_id));
}

std::optional<TradesCursor> decode_trades_coord(std::string_view text) {
    if (text.size() < 5 + 1 || text[5] != '|') {
        return std::nullopt;
    }
    int32_t anchor = 0;
    const auto anchor_result = std::from_chars(text.data(), text.data() + 5, anchor);
    if (anchor_result.ec != std::errc{} || anchor_result.ptr != text.data() + 5) {
        return std::nullopt;
    }
    const std::string_view rest = text.substr(6);
    const auto first = rest.find('\x1f');
    if (first == std::string_view::npos) {
        return std::nullopt;
    }
    const auto second = rest.find('\x1f', first + 1);
    if (second == std::string_view::npos) {
        return std::nullopt;
    }
    const std::optional<std::string> account = td_hex_decode(rest.substr(0, first));
    const std::optional<std::string> exchange =
        td_hex_decode(rest.substr(first + 1, second - first - 1));
    const std::optional<std::string> trade = td_hex_decode(rest.substr(second + 1));
    if (!account.has_value() || !exchange.has_value() || !trade.has_value()) {
        return std::nullopt;
    }
    return TradesCursor{
        .anchor = anchor, .account_id = *account, .exchange_id = *exchange, .trade_id = *trade};
}

/// 成交行排序白名单 → SQL 排序键表达式（契约 rest §2.9.2）；未命中返回 nullopt。
std::optional<std::string> trades_sort_sql(std::string_view sort) {
    if (sort == "date") {
        return "t.date";
    }
    if (sort == "account_id") {
        return "t.account_id";
    }
    if (sort == "trade_id") {
        return "t.trade_id";
    }
    if (sort == "order_id") {
        return "t.order_id";
    }
    if (sort == "strategy_id") {
        return "t.strategy_id";
    }
    if (sort == "instrument_id") {
        return "t.instrument_id";
    }
    if (sort == "exchange_id") {
        return "t.exchange_id";
    }
    if (sort == "direction") {
        return td_direction_rank_sql("t.direction");
    }
    if (sort == "position_effect") {
        return td_position_effect_rank_sql("t.position_effect");
    }
    if (sort == "price") {
        return "t.price";
    }
    if (sort == "volume") {
        return "t.volume";
    }
    if (sort == "time") {
        return td_time_intraday_sql("t");
    }
    return std::nullopt;
}

}  // namespace

TdTradesQuery::TdTradesQuery(TdDbPaths db_paths, int busy_timeout_ms)
    : db_paths_(std::move(db_paths)),
      busy_timeout_ms_(busy_timeout_ms) {}

std::optional<TdTradesQuery::Params> TdTradesQuery::parse(
    const std::function<std::string(std::string_view)>& param) {
    // 基础参数校验共用同一份实现（`td_list_query.h`）；排序白名单因端点而异
    // （契约 rest §2.9.2）。
    return td_parse_list_params_with_sort(
        param, [](std::string_view sort) { return trades_sort_sql(sort).has_value(); });
}

std::optional<nlohmann::json> TdTradesQuery::execute(
    const Params& params,
    const std::vector<std::string>& online_accounts,
    const std::optional<std::string>& trading_day) const {
    // 历史模式（请求带 `date`，契约 rest §2.9.1/§2.9.2、两新端点见 §2.9.16）：按该交易日
    // 直查交易库，**不与在线集合求交**（可查离线 / 已删除账户）；缺省路径保持原行为。
    const bool history = params.date.has_value();
    // 有效排序（契约 rest §2.9.2）：sort 缺省 = 既有默认序（SQL / 绑定 / 游标坐标完全不变）；
    // 给出时按白名单列排序，tie-break 恒为 (account_id, exchange_id, trade_id) 升序。
    const bool sorted = !params.sort.empty();
    std::string sort_expr;
    if (sorted) {
        std::optional<std::string> expr = trades_sort_sql(params.sort);
        if (!expr.has_value()) {
            return std::nullopt;  // parse 已校验白名单；防御直接构造的 Params
        }
        sort_expr = std::move(*expr);
    }
    // 账户范围 = 实时：请求过滤 ∩ 在线集合；历史：请求过滤本身（空 = 不限账户，
    // 非空 = 只按这些账户过滤——未知账户自然无行，不报错，契约 rest §2.9.1/§2.9.2）。
    std::vector<std::string> scope_accounts;
    if (history) {
        scope_accounts = params.accounts;
    } else {
        scope_accounts = td_scope_accounts(params.accounts, online_accounts);
    }

    // 信封：历史模式 `trading_day` = 请求的 date；`online_accounts` 仍是实时在线集合。
    nlohmann::json body = td_list_envelope(history ? params.date : trading_day, online_accounts);

    // 游标作用域（契约 rest §2.9.2）：端点 + accounts + 端点日期口径。历史模式 token 带
    // `h\x1f` 前缀，实时模式仍是当前交易日文本 → 跨模式 / 跨日期游标一律 400。校验在
    // 「空列表」早退之前——作用域不符 / 非法游标不静默返回空页。
    // 作用域指纹含有效排序 (sort, dir)：sort 缺省时与既有指纹逐字节一致（默认游标不变）。
    const std::optional<uint64_t> scope =
        history ? std::optional<uint64_t>(td_cursor_scope_sorted(
                      kTradesEndpoint, params.accounts, td_history_scope_token(*params.date),
                      params.sort, params.sort_desc))
                : (trading_day.has_value() ? std::optional<uint64_t>(td_cursor_scope_sorted(
                                                 kTradesEndpoint, params.accounts, *trading_day,
                                                 params.sort, params.sort_desc))
                                           : std::nullopt);
    std::optional<TradesCursor> cursor;
    std::optional<TdSortCoord> sort_cursor;
    if (!params.cursor.empty()) {
        if (!scope.has_value()) {
            return std::nullopt;  // 无当前交易日 = 无有效游标作用域
        }
        const std::optional<std::string> coord = td_decode_cursor(params.cursor, *scope);
        if (!coord.has_value()) {
            return std::nullopt;
        }
        if (sorted) {
            sort_cursor = td_decode_sort_coord(*coord, /*tie_count=*/3);
            if (!sort_cursor.has_value() || sort_cursor->ties[0].kind != TdSortValue::Kind::Text ||
                sort_cursor->ties[1].kind != TdSortValue::Kind::Text ||
                sort_cursor->ties[2].kind != TdSortValue::Kind::Text) {
                return std::nullopt;
            }
        } else {
            cursor = decode_trades_coord(*coord);
            if (!cursor.has_value()) {
                return std::nullopt;
            }
        }
    }

    // 无在线账户 / 无当前交易日：空列表语义（不是错误）。但仍需探测交易库可用性——
    // 「库不可读」与「今天没数据」是不同事实（契约 rest §2.9.8）。历史模式无此早退：
    // 即使无在线账户也要查库。
    if (!history && (!scope.has_value() || scope_accounts.empty())) {
        return td_list_with_availability(std::move(body), db_paths_.trade(), busy_timeout_ms_);
    }

    // 只读连接 + schema 版本校验（契约 rest §2.9.8），与委托列表/统计重算同一实现。
    TdReadConnection conn = TdReadConnection::open(db_paths_.trade(), busy_timeout_ms_);
    if (!conn.connected()) {
        return td_degraded_body(conn.reason());
    }
    sqlite3* db = conn.handle();

    // 主查询：交易库内完成分页，**不 JOIN 合约表**（ADR 0073 决策 5 的两段式第 1 段）。
    // 成交行**没有** avg_price/avg_price_decimals（契约 rest §2.9.3 成交行字段表）。
    // 排序给定时才追加排序列（既有 13 列下标不变；默认路径 SQL 完全不变）。
    constexpr int kSortValueColumn = 13;
    std::string sql =
        "SELECT t.account_id, t.date, t.trade_id, t.order_id, t.strategy_id,"
        " t.instrument_id, t.exchange_id, t.direction, t.position_effect, t.price,"
        " t.volume, t.time, t.seq";
    if (sorted) {
        sql += ", " + sort_expr;
    }
    sql += " FROM trades t";
    sql += " WHERE t.date = ?";
    if (!scope_accounts.empty()) {
        // 实时模式恒非空（上面已早退）；历史模式空 = 该日全部账户（含已删除）。
        sql += " AND t.account_id IN (";
        for (size_t i = 0; i < scope_accounts.size(); ++i) {
            sql += i == 0 ? "?" : ",?";
        }
        sql += ")";
    }
    const std::string anchor_sql = td_time_anchor_sql("t");
    std::vector<TdSqlBindValue> sorted_cursor_binds;
    if (sorted) {
        // 排序键 + 业务唯一键 (account_id, exchange_id, trade_id) 升序 tie-break；续页条件与
        // ORDER BY 同源（契约 rest §2.9.2，禁止 OFFSET）。
        if (sort_cursor.has_value()) {
            const std::vector<TdSqlBindValue> tie_binds = {
                td_sql_bind_text(sort_cursor->ties[0].text),
                td_sql_bind_text(sort_cursor->ties[0].text),
                td_sql_bind_text(sort_cursor->ties[1].text),
                td_sql_bind_text(sort_cursor->ties[1].text),
                td_sql_bind_text(sort_cursor->ties[2].text)};
            sql += " AND " + td_sort_continuation_sql(
                                 sort_expr, params.sort_desc, sort_cursor->key,
                                 "(t.account_id > ? OR (t.account_id = ? AND (t.exchange_id > ? OR"
                                 " (t.exchange_id = ? AND t.trade_id > ?))))",
                                 tie_binds, &sorted_cursor_binds);
        }
        sql += " ORDER BY " + sort_expr + (params.sort_desc ? " DESC" : " ASC") +
               ", t.account_id ASC, t.exchange_id ASC, t.trade_id ASC LIMIT ?";
    } else {
        if (cursor.has_value()) {
            // 游标坐标 = 与 sort_key 同源的 (时间锚, account_id, exchange_id, trade_id)
            // 降序元组，下一页取「更旧」的行（严格小于）。禁用 OFFSET（契约 rest §2.9.2）。
            sql += std::format(
                " AND ({} < ? OR ({} = ? AND (t.account_id < ? OR (t.account_id = ? AND"
                " (t.exchange_id < ? OR (t.exchange_id = ? AND t.trade_id < ?))))))",
                anchor_sql, anchor_sql);
        }
        sql += std::format(
            " ORDER BY {} DESC, t.account_id DESC, t.exchange_id DESC, t.trade_id DESC"
            " LIMIT ?",
            anchor_sql);
    }

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        const int code = sqlite3_extended_errcode(db);
        SPDLOG_WARN("td trades query prepare failed | error=\"{}\"", sqlite3_errmsg(db));
        sqlite3_finalize(stmt);
        return td_degraded_body(td_sqlite_error_reason(code));
    }

    // 绑定顺序 = SQL 出现顺序：交易日（历史模式 = 请求 date）、账户集合（历史模式可空）、
    // 游标坐标（时间锚 ×2 + 三业务键）。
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
        sqlite3_bind_text(stmt, bind_index++, cursor->exchange_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, bind_index++, cursor->exchange_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, bind_index++, cursor->trade_id.c_str(), -1, SQLITE_TRANSIENT);
    }
    // 多取一行判断是否还有下一页。
    sqlite3_bind_int(stmt, bind_index, params.limit + 1);

    std::vector<TdTradeRecord> rows;
    rows.reserve(static_cast<size_t>(params.limit));
    bool has_more = false;
    TradesCursor last{};
    TdSortCoord last_sort_coord{};
    int step = SQLITE_OK;
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (rows.size() == static_cast<size_t>(params.limit)) {
            has_more = true;
            break;
        }
        TdTradeRecord row;
        row.account_id = td_column_text(stmt, 0);
        row.date = td_column_text(stmt, 1);
        row.trade_id = td_column_text(stmt, 2);
        row.order_id = sqlite3_column_int64(stmt, 3);
        row.strategy_id = td_column_text(stmt, 4);
        row.instrument_id = td_column_text(stmt, 5);
        row.exchange_id = td_column_text(stmt, 6);
        row.direction = sqlite3_column_int(stmt, 7);
        row.position_effect = sqlite3_column_int(stmt, 8);
        row.price = sqlite3_column_double(stmt, 9);
        row.volume = sqlite3_column_int(stmt, 10);
        row.time = sqlite3_column_int(stmt, 11);
        row.seq = static_cast<uint64_t>(sqlite3_column_int64(stmt, 12));

        const TdSortValue sort_value =
            sorted ? td_read_sort_value(stmt, kSortValueColumn) : TdSortValue::null_value();
        rows.push_back(std::move(row));
        if (sorted) {
            last_sort_coord = TdSortCoord{sort_value,
                                          {TdSortValue::text_value(rows.back().account_id),
                                           TdSortValue::text_value(rows.back().exchange_id),
                                           TdSortValue::text_value(rows.back().trade_id)}};
        } else {
            last.anchor = td_time_anchor(rows.back().time);
            last.account_id = rows.back().account_id;
            last.exchange_id = rows.back().exchange_id;
            last.trade_id = rows.back().trade_id;
        }
    }
    sqlite3_finalize(stmt);
    if (step != SQLITE_ROW && step != SQLITE_DONE) {
        const int code = sqlite3_extended_errcode(db);
        SPDLOG_WARN("td trades query step failed | error=\"{}\"", sqlite3_errmsg(db));
        return td_degraded_body(td_sqlite_error_reason(code));
    }

    // 两段式第 2 段（ADR 0073 决策 5）：行情库不可用只降精度，列表照常返回。
    const TdMarketTicks ticks =
        td_attach_page_price_ticks(body, db_paths_.market(), busy_timeout_ms_, rows);
    nlohmann::json items = nlohmann::json::array();
    for (const auto& row : rows) {
        items.push_back(td_trade_row_json(
            row, td_price_decimals(ticks.price_tick(row.instrument_id), row.price)));
    }

    body["items"] = std::move(items);
    if (has_more) {
        if (sorted) {
            body["next_cursor"] = td_encode_cursor(
                *scope, td_encode_sort_coord(last_sort_coord.key, last_sort_coord.ties));
        } else {
            body["next_cursor"] = td_encode_cursor(*scope, encode_trades_coord(last));
        }
    }
    return body;
}

}  // namespace dztrader::webui
