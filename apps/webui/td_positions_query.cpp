#include "td_positions_query.h"

#include "td_account_scope.h"
#include "td_list_query.h"
#include "td_read_db.h"
#include "td_row_json.h"

#include <spdlog/spdlog.h>
#include <sqlite3.h>

#include <charconv>
#include <cstddef>
#include <format>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dztrader::webui {

namespace {

/// 持仓列表的游标作用域端点标识（参与 `td_cursor_scope` 指纹，契约 rest §2.9.2）。
/// 与委托/成交端点指纹不同 → 跨端点游标必被拒（作用域不符 → 400）。
constexpr const char* kPositionsEndpoint = "GET /api/td/positions";

/// 持仓游标坐标（契约 rest §2.9.2）：`(account_id, instrument_id, direction)` **升序**元组，
/// 下一页从该元组之后继续。
/// `direction` 的**全序是存储文本序**（`positions.direction` 是 TEXT affinity 列，见
/// `libs/tdstore/src/schema_catalog.cpp`）：`Short("-1") < Unknown("-128") < Net("0") <
/// Long("1")`——`"-128"` 在字典序上排在 `"-1"` **之后**，与枚举数值序
/// （Unknown(-128) < Short(-1) < Net(0) < Long(1)）不同。游标比较与 `ORDER BY` 走同一序
/// （绑定 int 后由列亲和性转文本比较，两边一致），所以分页仍无重复、无遗漏；**读端不得
/// 假定 direction 的排序等于枚举数值序**，也不要改成 `CAST(... AS INTEGER)` 或按整数列
/// 处理——那会让游标与 ORDER BY 分家（翻页重复/遗漏）。
struct PositionsCursor {
    std::string account_id;
    std::string instrument_id;
    int direction = 0;
};

/// 坐标文本 = `"<hex(account)>\x1f<hex(instrument)>\x1f<direction>"`。
/// 业务键两段用 hex 编码保证定界安全；direction 以十进制文本存放（定界直接靠 `\x1f`），
/// 它只是坐标取值，排序由 SQL 侧的列亲和性决定（见 PositionsCursor 的说明）。
std::string encode_positions_coord(const PositionsCursor& cursor) {
    return std::format("{}\x1f{}\x1f{}", td_hex_encode(cursor.account_id),
                       td_hex_encode(cursor.instrument_id), cursor.direction);
}

std::optional<PositionsCursor> decode_positions_coord(std::string_view text) {
    const auto first = text.find('\x1f');
    if (first == std::string_view::npos) {
        return std::nullopt;
    }
    const auto second = text.find('\x1f', first + 1);
    if (second == std::string_view::npos) {
        return std::nullopt;
    }
    const std::optional<std::string> account = td_hex_decode(text.substr(0, first));
    const std::optional<std::string> instrument =
        td_hex_decode(text.substr(first + 1, second - first - 1));
    if (!account.has_value() || !instrument.has_value()) {
        return std::nullopt;
    }
    const std::string_view direction_text = text.substr(second + 1);
    int direction = 0;
    const auto parsed = std::from_chars(direction_text.data(),
                                        direction_text.data() + direction_text.size(), direction);
    if (parsed.ec != std::errc{} || parsed.ptr != direction_text.data() + direction_text.size()) {
        return std::nullopt;
    }
    return PositionsCursor{
        .account_id = *account, .instrument_id = *instrument, .direction = direction};
}

/// 锚点日作用域（契约 rest §2.9.2：持仓的作用域 = 端点 + accounts + 各账户锚点日集合）。
/// 把 (account, date) 配对拼进指纹——只拼 date 集合会让「A 今日 B 昨日」与「A 昨日 B 今日」
/// 撞成同一作用域。
std::string anchor_scope_token(const std::map<std::string, std::string>& anchors,
                               const std::vector<std::string>& accounts) {
    std::string token;
    for (const auto& account : accounts) {
        token += '\x1f';
        token += account;
        token += '\x1e';
        const auto it = anchors.find(account);
        if (it != anchors.end()) {
            token += it->second;
        }
    }
    return token;
}

/// 该合约的价格小数位（契约 rest §2.9.6）；`price_tick` 缺失 / ≤ 0 由
/// `td_price_decimals` 走价格兜底。
int decimals_for_tick(double price_tick, double price) {
    return td_price_decimals(price_tick, price);
}

}  // namespace

TdPositionsQuery::TdPositionsQuery(TdDbPaths db_paths, int busy_timeout_ms)
    : db_paths_(std::move(db_paths)),
      busy_timeout_ms_(busy_timeout_ms) {}

std::optional<TdPositionsQuery::Params> TdPositionsQuery::parse(
    const std::function<std::string(std::string_view)>& param) {
    // 参数校验是三个列表端点共用的同一份实现（`td_list_query.h`）。
    return td_parse_list_params(param);
}

std::optional<nlohmann::json> TdPositionsQuery::execute(
    const Params& params,
    const std::vector<std::string>& scope_accounts,
    const std::vector<std::string>& online_accounts,
    const std::optional<std::string>& trading_day) const {
    // 历史模式（请求带 `date`，契约 rest §2.9.1/§2.9.2）：按**请求日**直查交易库，
    // **不套用锚点日、不与任何账户集合求交**（可查离线 / 已删除账户）；缺省路径保持原行为。
    const bool history = params.date.has_value();

    // 信封：历史模式 `trading_day` = 请求的 date；`online_accounts` 恒为实时在线集合
    // （契约 §2.9.2 字段语义不变——#792 起实时范围可以比它宽，信封事实不跟着变宽）。
    // 持仓行自己的 date 在历史模式 = 请求日（§2.9.4），不是锚点日。
    nlohmann::json body = td_list_envelope(history ? params.date : trading_day, online_accounts);

    // 账户范围：实时 = 请求过滤 ∩ 仪表盘账户范围（#792：注册表 ∪ 配置镜像 ∩ 存活网关进程，
    // 含未登录 / 网关未运行账户）；历史 = 请求过滤本身（空 = 该日全部账户，含已删除；
    // 非空 = 只按这些账户过滤）。
    std::vector<std::string> effective_accounts;
    if (history) {
        effective_accounts = params.accounts;
    } else {
        effective_accounts = td_scope_accounts(params.accounts, scope_accounts);
    }

    // 锚点日（ADR 0046）只服务实时路径；历史模式不取锚点日（否则查旧日会被「最近一次
    // 成功查询日」覆盖）。历史模式即使无在线账户也必须开库查。
    std::map<std::string, std::string> anchors;
    std::optional<TdReadConnection> conn;
    if (history) {
        conn.emplace(TdReadConnection::open(db_paths_.trade(), busy_timeout_ms_));
        if (!conn->connected()) {
            return td_degraded_body(conn->reason());
        }
    } else if (!effective_accounts.empty()) {
        // 只读连接 + schema 版本校验（契约 rest §2.9.8）：抽取在 td_read_db，与统计重算共用。
        conn.emplace(TdReadConnection::open(db_paths_.trade(), busy_timeout_ms_));
        if (!conn->connected()) {
            return td_degraded_body(conn->reason());
        }
        bool anchors_ok = true;
        anchors = td_account_anchor_days(conn->handle(), effective_accounts, &anchors_ok);
        if (!anchors_ok) {
            return td_degraded_body(kTdReasonQueryFailed);
        }
    }

    // 游标作用域（契约 rest §2.9.2）：实时 = 端点 + accounts + 各账户锚点日集合；
    // 历史 = 端点 + accounts + `td_history_scope_token(date)`。校验在「空列表」早退之前，
    // 且空 / 非空两条路径共用同一份实现——作用域不符/非法游标一律 400，不静默返回空页。
    const std::string scope_token = history ? td_history_scope_token(*params.date)
                                            : anchor_scope_token(anchors, effective_accounts);
    const uint64_t scope = td_cursor_scope(kPositionsEndpoint, params.accounts, scope_token);
    std::optional<PositionsCursor> cursor;
    if (!params.cursor.empty()) {
        const std::optional<std::string> coord = td_decode_cursor(params.cursor, scope);
        if (!coord.has_value()) {
            return std::nullopt;
        }
        cursor = decode_positions_coord(*coord);
        if (!cursor.has_value()) {
            return std::nullopt;
        }
    }

    // 无范围内账户：空列表语义（不是错误），但仍探测交易库可用性——「库不可读」与
    // 「没有数据」是不同事实（契约 rest §2.9.8）。仅实时路径有该早退。
    if (!history && effective_accounts.empty()) {
        return td_list_with_availability(std::move(body), db_paths_.trade(), busy_timeout_ms_);
    }

    // 无锚点日：空列表语义（不是错误）——仅实时路径（历史模式不取锚点日）。
    if (!history && anchors.empty()) {
        body["items"] = nlohmann::json::array();
        return body;
    }

    sqlite3* db = conn->handle();

    // 锚点对条件（实时路径；历史模式用请求日直接过滤 `date`）。
    TdAnchorPairs anchor_pairs;
    if (!history) {
        anchor_pairs = td_anchor_pairs(effective_accounts, anchors, "p.");
        if (anchor_pairs.empty()) {
            body["items"] = nlohmann::json::array();
            return body;
        }
    }

    // 主查询：实时按账户逐个锚点日取行，历史按请求日取行。
    // 交易库内完成分页，**不 JOIN 合约表**（ADR 0073 决策 5 的两段式第 1 段）；
    // `volume > 0` 在 SQL 过滤（契约 §2.9.1 空语义）。
    // 锚点日条件与绑定由 `td_anchor_pairs` 生成（与资金端点共用，避免同形实现两处维护）。
    std::string sql =
        "SELECT p.account_id, p.date, p.instrument_id, p.exchange_id, p.direction,"
        " p.volume, p.frozen_volume, p.today_volume, p.yd_volume, p.price, p.open_price, p.seq"
        " FROM positions p"
        " WHERE p.volume > 0";
    if (history) {
        sql += " AND p.date = ?";
        if (!effective_accounts.empty()) {
            sql += " AND p.account_id IN (";
            for (size_t i = 0; i < effective_accounts.size(); ++i) {
                sql += i == 0 ? "?" : ",?";
            }
            sql += ")";
        }
    } else {
        sql += " AND p.account_id IN (";
        for (size_t i = 0; i < effective_accounts.size(); ++i) {
            sql += i == 0 ? "?" : ",?";
        }
        sql += ") AND (";
        sql += anchor_pairs.sql;
        sql += ")";
    }
    if (cursor.has_value()) {
        // 游标坐标 = (account_id, instrument_id, direction) 升序元组，下一页取「更大」的行
        // （严格大于）。禁用 OFFSET（契约 rest §2.9.2）。
        sql += std::format(
            " AND (p.account_id > ? OR (p.account_id = ? AND (p.instrument_id > ? OR"
            " (p.instrument_id = ? AND p.direction > ?))))");
    }
    sql += " ORDER BY p.account_id ASC, p.instrument_id ASC, p.direction ASC LIMIT ?";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        const int code = sqlite3_extended_errcode(db);
        SPDLOG_WARN("td positions query prepare failed | error=\"{}\"", sqlite3_errmsg(db));
        sqlite3_finalize(stmt);
        return td_degraded_body(td_sqlite_error_reason(code));
    }

    // 绑定顺序 = SQL 出现顺序：历史模式 = 请求日、账户集合；实时模式 = 账户集合、
    // 各账户锚点日对；之后共用游标坐标、limit+1。
    int bind_index = 1;
    if (history) {
        sqlite3_bind_text(stmt, bind_index++, params.date->c_str(), -1, SQLITE_TRANSIENT);
    }
    for (const auto& account : effective_accounts) {
        sqlite3_bind_text(stmt, bind_index++, account.c_str(), -1, SQLITE_TRANSIENT);
    }
    if (!history) {
        bind_index = td_bind_anchor_pairs(stmt, anchor_pairs, bind_index);
    }
    if (cursor.has_value()) {
        sqlite3_bind_text(stmt, bind_index++, cursor->account_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, bind_index++, cursor->account_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, bind_index++, cursor->instrument_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, bind_index++, cursor->instrument_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, bind_index++, cursor->direction);
    }
    // 多取一行判断是否还有下一页。
    sqlite3_bind_int(stmt, bind_index, params.limit + 1);

    std::vector<TdPositionRecord> rows;
    rows.reserve(static_cast<size_t>(params.limit));
    bool has_more = false;
    PositionsCursor last{};
    int step = SQLITE_OK;
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (rows.size() == static_cast<size_t>(params.limit)) {
            has_more = true;
            break;
        }
        TdPositionRecord row;
        row.account_id = td_column_text(stmt, 0);
        row.date = td_column_text(stmt, 1);
        row.instrument_id = td_column_text(stmt, 2);
        row.exchange_id = td_column_text(stmt, 3);
        row.direction = sqlite3_column_int(stmt, 4);
        row.volume = sqlite3_column_int(stmt, 5);
        row.frozen_volume = sqlite3_column_int(stmt, 6);
        row.today_volume = sqlite3_column_int(stmt, 7);
        row.yd_volume = sqlite3_column_int(stmt, 8);
        row.price = sqlite3_column_double(stmt, 9);
        row.open_price = sqlite3_column_double(stmt, 10);
        row.seq = static_cast<uint64_t>(sqlite3_column_int64(stmt, 11));

        rows.push_back(std::move(row));
        last.account_id = rows.back().account_id;
        last.instrument_id = rows.back().instrument_id;
        last.direction = rows.back().direction;
    }
    sqlite3_finalize(stmt);
    if (step != SQLITE_ROW && step != SQLITE_DONE) {
        const int code = sqlite3_extended_errcode(db);
        SPDLOG_WARN("td positions query step failed | error=\"{}\"", sqlite3_errmsg(db));
        return td_degraded_body(td_sqlite_error_reason(code));
    }

    // 两段式第 2 段（ADR 0073 决策 5）：行情库不可用只降精度，列表照常返回。
    const TdMarketTicks ticks =
        td_attach_page_price_ticks(body, db_paths_.market(), busy_timeout_ms_, rows);
    nlohmann::json items = nlohmann::json::array();
    for (const auto& row : rows) {
        const double price_hint = row.price != 0.0 ? row.price : row.open_price;
        items.push_back(td_position_row_json(
            row, decimals_for_tick(ticks.price_tick(row.instrument_id), price_hint)));
    }

    body["items"] = std::move(items);
    if (has_more) {
        body["next_cursor"] = td_encode_cursor(scope, encode_positions_coord(last));
    }
    return body;
}

}  // namespace dztrader::webui
