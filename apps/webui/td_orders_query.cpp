#include "td_orders_query.h"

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

/// 委托列表的游标作用域端点标识（参与 `td_cursor_scope` 指纹，契约 rest §2.9.2）。
constexpr const char* kOrdersEndpoint = "GET /api/td/orders";

/// 委托游标坐标：与 sort_key 同源的 (时间锚, order_id)（契约 rest §2.9.2）。
struct OrdersCursor {
    int32_t anchor = 0;
    int64_t order_id = 0;
};

std::string encode_orders_coord(const OrdersCursor& cursor) {
    return std::format("{:05d}|{:020d}", cursor.anchor, cursor.order_id);
}

std::optional<OrdersCursor> decode_orders_coord(std::string_view text) {
    // 定宽：5 digits + '|' + 20 digits
    if (text.size() != 5 + 1 + 20 || text[5] != '|') {
        return std::nullopt;
    }
    int32_t anchor = 0;
    const auto anchor_result = std::from_chars(text.data(), text.data() + 5, anchor);
    if (anchor_result.ec != std::errc{} || anchor_result.ptr != text.data() + 5) {
        return std::nullopt;
    }
    int64_t order_id = 0;
    const auto order_result = std::from_chars(text.data() + 6, text.data() + 6 + 20, order_id);
    if (order_result.ec != std::errc{} || order_result.ptr != text.data() + 6 + 20) {
        return std::nullopt;
    }
    return OrdersCursor{.anchor = anchor, .order_id = order_id};
}

/// 委托行排序白名单 → SQL 排序键表达式（契约 rest §2.9.2）；未命中返回 nullopt。
///
/// 数值列按数值比较；文本列走 SQLite 默认 BINARY（UTF-8 字节序）；枚举按 §2.9.3 定义序
/// （`Unknown` / 异常取值末位）；`time` 走交易日内秒锚点；`avg_price` 在未成交时为空值。
std::optional<std::string> orders_sort_sql(std::string_view sort) {
    if (sort == "date") {
        return "o.date";
    }
    if (sort == "account_id") {
        return "o.account_id";
    }
    if (sort == "order_id") {
        return "o.order_id";
    }
    if (sort == "strategy_id") {
        return "o.strategy_id";
    }
    if (sort == "instrument_id") {
        return "o.instrument_id";
    }
    if (sort == "exchange_id") {
        return "o.exchange_id";
    }
    if (sort == "direction") {
        return td_direction_rank_sql("o.direction");
    }
    if (sort == "position_effect") {
        return td_position_effect_rank_sql("o.position_effect");
    }
    if (sort == "price_type") {
        return td_price_type_rank_sql("o.price_type");
    }
    if (sort == "status") {
        return td_order_status_rank_sql("o.status");
    }
    if (sort == "price") {
        return "o.price";
    }
    if (sort == "volume") {
        return "o.volume";
    }
    if (sort == "volume_traded") {
        return "o.volume_traded";
    }
    if (sort == "remark") {
        return "o.remark";
    }
    if (sort == "time") {
        return td_time_intraday_sql("o");
    }
    if (sort == "avg_price") {
        // 契约 rest §2.9.3：无成交（volume_traded=0）时行 JSON 为 null → 排序键按空值参与。
        return "(CASE WHEN o.volume_traded = 0 THEN NULL ELSE o.avg_price END)";
    }
    return std::nullopt;
}

}  // namespace

TdOrdersQuery::TdOrdersQuery(TdDbPaths db_paths, int busy_timeout_ms)
    : db_paths_(std::move(db_paths)),
      busy_timeout_ms_(busy_timeout_ms) {}

std::optional<TdOrdersQuery::Params> TdOrdersQuery::parse(
    const std::function<std::string(std::string_view)>& param) {
    // 基础参数校验是委托/成交/转账流水共用的同一份实现（`td_list_query.h`）；排序白名单
    // 因端点而异（契约 rest §2.9.2）。
    return td_parse_list_params_with_sort(
        param, [](std::string_view sort) { return orders_sort_sql(sort).has_value(); });
}

std::optional<nlohmann::json> TdOrdersQuery::execute(
    const Params& params,
    const std::vector<std::string>& online_accounts,
    const std::optional<std::string>& trading_day) const {
    // 历史模式（请求带 `date`，契约 rest §2.9.1/§2.9.2、两新端点见 §2.9.16）：按该交易日
    // 直查交易库，**不与在线集合求交**（可查离线 / 已删除账户）；缺省路径保持原行为。
    const bool history = params.date.has_value();
    // 有效排序（契约 rest §2.9.2）：sort 缺省 = 既有默认序（SQL / 绑定 / 游标坐标完全不变）；
    // 给出时按白名单列排序，tie-break 恒为 order_id 升序。
    const bool sorted = !params.sort.empty();
    std::string sort_expr;
    if (sorted) {
        std::optional<std::string> expr = orders_sort_sql(params.sort);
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

    // 信封（契约 rest §2.9.2）：历史模式 `trading_day` = 请求的 date；`online_accounts` 仍是
    // **实时**在线集合（字段语义不变，历史页不依赖它）。
    nlohmann::json body = td_list_envelope(history ? params.date : trading_day, online_accounts);

    // 游标作用域（契约 rest §2.9.2）：端点 + accounts + 端点的日期口径。任一项变化都必须从
    // 首页重拉。历史模式的日期 token 带 `h\x1f` 前缀（`td_history_scope_token`），与实时
    // 模式互不通过 → 跨模式 / 跨日期游标一律 400。校验在「空列表」早退之前——作用域不符 /
    // 非法游标不静默返回空页。
    // 注意 `online_accounts` 不参与作用域（它是口径输入，不是查询参数）：在线集合变化由
    // `data_changed{scope:"td"}` 通知前端丢弃游标（契约 webui-ws §2.3/§5）。
    // 作用域指纹含有效排序 (sort, dir)：sort 缺省时与既有 3 参 `td_cursor_scope` 逐字节一致
    // （默认游标不变）；给出 sort 时跨排序 / 跨方向带旧 cursor 必被拒（→ 400）。
    const std::optional<uint64_t> scope =
        history ? std::optional<uint64_t>(td_cursor_scope_sorted(
                      kOrdersEndpoint, params.accounts, td_history_scope_token(*params.date),
                      params.sort, params.sort_desc))
                : (trading_day.has_value() ? std::optional<uint64_t>(td_cursor_scope_sorted(
                                                 kOrdersEndpoint, params.accounts, *trading_day,
                                                 params.sort, params.sort_desc))
                                           : std::nullopt);
    std::optional<OrdersCursor> cursor;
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
            sort_cursor = td_decode_sort_coord(*coord, /*tie_count=*/1);
            if (!sort_cursor.has_value() ||
                sort_cursor->ties[0].kind != TdSortValue::Kind::Integer) {
                return std::nullopt;
            }
        } else {
            cursor = decode_orders_coord(*coord);
            if (!cursor.has_value()) {
                return std::nullopt;
            }
        }
    }

    // 无在线账户 / 无当前交易日：空列表语义（不是错误）。但仍需探测交易库可用性——
    // 「库不可读」与「今天没数据」是不同事实，混起来前端会显示 0 冒充正常数据
    // （契约 rest §2.9.8 + webui-ws §5 第 13 条）。历史模式无此早退：即使无在线账户也要查库。
    if (!history && (!scope.has_value() || scope_accounts.empty())) {
        return td_list_with_availability(std::move(body), db_paths_.trade(), busy_timeout_ms_);
    }

    // 只读连接 + schema 版本校验（契约 rest §2.9.8）：抽取在 td_read_db，
    // 与统计重算共用同一份实现（reason 码是对外协议，禁止两份）。
    TdReadConnection conn = TdReadConnection::open(db_paths_.trade(), busy_timeout_ms_);
    if (!conn.connected()) {
        return td_degraded_body(conn.reason());
    }
    sqlite3* db = conn.handle();

    // 主查询：交易库内完成分页，**不 JOIN 合约表**（ADR 0073 决策 5 的两段式第 1 段；
    // 合约表已不在交易库）。price_tick 由第 2 段从行情库批量取。
    // 排序给定时才追加排序列（既有 17 列下标不变；默认路径 SQL 完全不变）。
    constexpr int kSortValueColumn = 17;
    std::string sql =
        "SELECT o.account_id, o.date, o.order_id, o.strategy_id, o.instrument_id,"
        " o.exchange_id, o.direction, o.position_effect, o.price_type, o.status,"
        " o.price, o.volume, o.volume_traded, o.remark, o.time, o.avg_price, o.seq";
    if (sorted) {
        sql += ", " + sort_expr;
    }
    sql += " FROM orders o";
    sql += " WHERE o.date = ?1";
    if (!scope_accounts.empty()) {
        // 实时模式恒非空（上面已早退）；历史模式空 = 该日全部账户（含已删除）。
        sql += " AND o.account_id IN (";
        for (size_t i = 0; i < scope_accounts.size(); ++i) {
            sql += i == 0 ? "?" : ",?";
        }
        sql += ")";
    }
    const std::string anchor_sql = td_time_anchor_sql("o");
    std::vector<TdSqlBindValue> sorted_cursor_binds;
    if (sorted) {
        // 排序键 + 业务唯一键(order_id) 升序 tie-break；续页条件与 ORDER BY 同源
        // （契约 rest §2.9.2，禁止 OFFSET）。
        if (sort_cursor.has_value()) {
            const std::vector<TdSqlBindValue> tie_binds = {
                td_sql_bind_integer(sort_cursor->ties[0].integer)};
            sql += " AND " + td_sort_continuation_sql(sort_expr, params.sort_desc, sort_cursor->key,
                                                      "o.order_id > ?", tie_binds,
                                                      &sorted_cursor_binds);
        }
        sql += " ORDER BY " + sort_expr + (params.sort_desc ? " DESC" : " ASC") +
               ", o.order_id ASC LIMIT ?";
    } else {
        if (cursor.has_value()) {
            // 游标坐标 = 与 sort_key 同源的 (时间锚, order_id) 降序，下一页取「更旧」的行。
            // 禁用 OFFSET（契约 rest §2.9.2），坐标条件走 idx_orders_sort。
            sql +=
                std::format(" AND ({} < ? OR ({} = ? AND o.order_id < ?))", anchor_sql, anchor_sql);
        }
        sql += std::format(" ORDER BY {} DESC, o.order_id DESC LIMIT ?", anchor_sql);
    }

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        const int code = sqlite3_extended_errcode(db);
        SPDLOG_WARN("td orders query prepare failed | error=\"{}\"", sqlite3_errmsg(db));
        sqlite3_finalize(stmt);
        return td_degraded_body(td_sqlite_error_reason(code));
    }

    int bind_index = 1;
    // 绑定顺序 = SQL 出现顺序：交易日（历史模式 = 请求 date）、账户集合（历史模式可空）、
    // 游标坐标、limit+1。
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
        sqlite3_bind_int64(stmt, bind_index++, cursor->order_id);
    }
    // 多取一行判断是否还有下一页。
    sqlite3_bind_int(stmt, bind_index, params.limit + 1);

    std::vector<TdOrderRecord> rows;
    rows.reserve(static_cast<size_t>(params.limit));
    bool has_more = false;
    OrdersCursor last{};
    TdSortCoord last_sort_coord{};
    int step = SQLITE_OK;
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (rows.size() == static_cast<size_t>(params.limit)) {
            has_more = true;
            break;
        }
        TdOrderRecord row;
        row.account_id = td_column_text(stmt, 0);
        row.date = td_column_text(stmt, 1);
        row.order_id = sqlite3_column_int64(stmt, 2);
        row.strategy_id = td_column_text(stmt, 3);
        row.instrument_id = td_column_text(stmt, 4);
        row.exchange_id = td_column_text(stmt, 5);
        row.direction = sqlite3_column_int(stmt, 6);
        row.position_effect = sqlite3_column_int(stmt, 7);
        row.price_type = sqlite3_column_int(stmt, 8);
        row.status = sqlite3_column_int(stmt, 9);
        row.price = sqlite3_column_double(stmt, 10);
        row.volume = sqlite3_column_int(stmt, 11);
        row.volume_traded = sqlite3_column_int(stmt, 12);
        row.remark = td_column_text(stmt, 13);
        row.time = sqlite3_column_int(stmt, 14);
        row.avg_price = sqlite3_column_double(stmt, 15);
        row.seq = static_cast<uint64_t>(sqlite3_column_int64(stmt, 16));

        const TdSortValue sort_value =
            sorted ? td_read_sort_value(stmt, kSortValueColumn) : TdSortValue::null_value();
        rows.push_back(std::move(row));
        if (sorted) {
            last_sort_coord =
                TdSortCoord{sort_value, {TdSortValue::integer_value(rows.back().order_id)}};
        } else {
            last.order_id = rows.back().order_id;
            last.anchor = td_time_anchor(rows.back().time);
        }
    }
    sqlite3_finalize(stmt);
    if (step != SQLITE_ROW && step != SQLITE_DONE) {
        const int code = sqlite3_extended_errcode(db);
        SPDLOG_WARN("td orders query step failed | error=\"{}\"", sqlite3_errmsg(db));
        return td_degraded_body(td_sqlite_error_reason(code));
    }

    // 两段式第 2 段（ADR 0073 决策 5）：对当页出现的合约批量取最小变动价位。行情库
    // 不可用只降精度——列表照常返回 `available:true`，带可选字段 `market_reason`。
    const TdMarketTicks ticks =
        td_attach_page_price_ticks(body, db_paths_.market(), busy_timeout_ms_, rows);
    nlohmann::json items = nlohmann::json::array();
    for (const auto& row : rows) {
        items.push_back(td_order_row_json(
            row, td_price_decimals(ticks.price_tick(row.instrument_id), row.price)));
    }

    body["items"] = std::move(items);
    if (has_more) {
        if (sorted) {
            body["next_cursor"] = td_encode_cursor(
                *scope, td_encode_sort_coord(last_sort_coord.key, last_sort_coord.ties));
        } else {
            body["next_cursor"] = td_encode_cursor(*scope, encode_orders_coord(last));
        }
    }
    return body;
}

}  // namespace dztrader::webui
