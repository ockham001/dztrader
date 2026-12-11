#include "td_trading_accounts_query.h"

#include "td_account_scope.h"
#include "td_list_query.h"
#include "td_read_db.h"
#include "td_row_json.h"

#include <spdlog/spdlog.h>
#include <sqlite3.h>

#include <cstddef>
#include <format>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dztrader::webui {

namespace {

/// 资金行内部形态（与 `td_row_json.h` 的 `td_trading_account_row_json` 输入同型）：
/// 实时锚点日路径与历史日路径共用同一份列读取，避免两份「列序 → 字段」映射漂移。
TdTradingAccountRecord read_trading_account_row(sqlite3_stmt* stmt) {
    TdTradingAccountRecord row;
    row.account_id = td_column_text(stmt, 0);
    row.date = td_column_text(stmt, 1);
    row.balance = sqlite3_column_double(stmt, 2);
    row.available = sqlite3_column_double(stmt, 3);
    row.frozen = sqlite3_column_double(stmt, 4);
    row.commission = sqlite3_column_double(stmt, 5);
    row.margin = sqlite3_column_double(stmt, 6);
    row.withdraw_quota = sqlite3_column_double(stmt, 7);
    row.deposit = sqlite3_column_double(stmt, 8);
    row.withdraw = sqlite3_column_double(stmt, 9);
    row.seq = static_cast<uint64_t>(sqlite3_column_int64(stmt, 10));
    return row;
}

/// 资金行 SELECT 的列清单（实时 / 历史两条取行 SQL 必须同列同序——列读取只有一份）。
constexpr const char* kTradingAccountColumns =
    "account_id, date, balance, available, frozen, commission, margin,"
    " withdraw_quota, deposit, withdraw, seq";

}  // namespace

TdTradingAccountsQuery::TdTradingAccountsQuery(std::function<std::string()> trade_db_path,
                                               int busy_timeout_ms)
    : trade_db_path_(std::move(trade_db_path)),
      busy_timeout_ms_(busy_timeout_ms) {}

std::optional<TdTradingAccountsQuery::Params> TdTradingAccountsQuery::parse(
    const std::function<std::string(std::string_view)>& param) {
    // 资金端点只认 `accounts` 与可选 `date`（契约 rest §2.9.2：不分页，limit/cursor 被忽略）。
    // 解码口径与委托/成交共用 `td_parse_accounts`，禁止第二份实现。
    Params params;
    params.accounts = td_parse_accounts(param("accounts"));
    if (!td_parse_date_param(param("date"), &params.date)) {
        return std::nullopt;  // 非法 date → 400（契约 §2.9.2）
    }
    return params;
}

nlohmann::json TdTradingAccountsQuery::execute(
    const Params& params,
    const std::vector<std::string>& scope_accounts,
    const std::vector<std::string>& online_accounts,
    const std::optional<std::string>& trading_day) const {
    // 历史模式（请求带 `date`，契约 rest §2.9.1/§2.9.2）：按请求日直查交易库，
    // **不套用锚点日、不与任何账户集合求交**（可查离线 / 已删除账户）；缺省路径保持原行为。
    const bool history = params.date.has_value();

    // 信封：与持仓列表同形（契约 rest §2.9.2）。历史模式 trading_day = 请求的 date；
    // `online_accounts` 恒为实时在线集合（字段语义不变——#792 起实时范围可以比它宽）。
    // `next_cursor` 恒 null——资金端点不分页（契约 §2.9.2），构造后不再改写。
    nlohmann::json body = td_list_envelope(history ? params.date : trading_day, online_accounts);

    if (history) {
        // 历史模式：只返回该日**有资金行**的账户（不生成 has_data:false 占位行——占位语义
        // 只属于实时口径），行序 = account_id 升序；accounts 非空时仅按这些账户过滤。
        TdReadConnection conn = TdReadConnection::open(trade_db_path_(), busy_timeout_ms_);
        if (!conn.connected()) {
            return td_degraded_body(conn.reason());
        }
        std::string sql =
            std::format("SELECT {} FROM trading_accounts WHERE date = ?", kTradingAccountColumns);
        if (!params.accounts.empty()) {
            sql += " AND account_id IN (";
            for (size_t i = 0; i < params.accounts.size(); ++i) {
                sql += i == 0 ? "?" : ",?";
            }
            sql += ")";
        }
        sql += " ORDER BY account_id ASC";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(conn.handle(), sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            const int code = sqlite3_extended_errcode(conn.handle());
            SPDLOG_WARN("td trading accounts history query prepare failed | error=\"{}\"",
                        sqlite3_errmsg(conn.handle()));
            sqlite3_finalize(stmt);
            return td_degraded_body(td_sqlite_error_reason(code));
        }
        int bind_index = 1;
        sqlite3_bind_text(stmt, bind_index++, params.date->c_str(), -1, SQLITE_TRANSIENT);
        for (const auto& account : params.accounts) {
            sqlite3_bind_text(stmt, bind_index++, account.c_str(), -1, SQLITE_TRANSIENT);
        }
        nlohmann::json items = nlohmann::json::array();
        int step = SQLITE_OK;
        while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
            items.push_back(td_trading_account_row_json(read_trading_account_row(stmt)));
        }
        sqlite3_finalize(stmt);
        if (step != SQLITE_DONE) {
            const int code = sqlite3_extended_errcode(conn.handle());
            SPDLOG_WARN("td trading accounts history query step failed | error=\"{}\"",
                        sqlite3_errmsg(conn.handle()));
            return td_degraded_body(td_sqlite_error_reason(code));
        }
        body["items"] = std::move(items);
        return body;
    }

    // 账户范围 = 请求过滤 ∩ 仪表盘账户范围（#792：注册表 ∪ 配置镜像 ∩ 存活网关进程，
    // 含未登录 / 网关未运行的账户；范围外账户忽略）——与持仓/委托/成交共用
    // `td_scope_accounts`。
    const std::vector<std::string> effective_accounts =
        td_scope_accounts(params.accounts, scope_accounts);

    // 无范围内账户：空列表语义（不是错误），但仍探测交易库可用性——「库不可读」与
    // 「没有数据」是不同事实（契约 rest §2.9.8）。
    if (effective_accounts.empty()) {
        return td_list_with_availability(std::move(body), trade_db_path_(), busy_timeout_ms_);
    }

    TdReadConnection conn = TdReadConnection::open(trade_db_path_(), busy_timeout_ms_);
    if (!conn.connected()) {
        return td_degraded_body(conn.reason());
    }
    sqlite3* db = conn.handle();

    // 锚点日（ADR 0046：positions / trading_accounts 两张快照表 MAX(date)）。
    bool anchors_ok = true;
    const std::map<std::string, std::string> anchors =
        td_account_anchor_days(db, effective_accounts, &anchors_ok);
    if (!anchors_ok) {
        return td_degraded_body(kTdReasonQueryFailed);
    }

    // 在锚点日取资金行：只查「(account, date) 对」（条件与绑定由 `td_anchor_pairs` 生成，
    // 持仓端点共用同一份）——主键 (account_id, date) 保证每账户至多一行，无需过滤/去重。
    // 无锚点日的账户不可能有锚点日行（不必进 SQL）。
    std::map<std::string, TdTradingAccountRecord> found;
    const TdAnchorPairs anchor_pairs = td_anchor_pairs(effective_accounts, anchors);
    if (!anchor_pairs.empty()) {
        std::string sql =
            std::format("SELECT {} FROM trading_accounts WHERE ", kTradingAccountColumns);
        sql += anchor_pairs.sql;
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            const int code = sqlite3_extended_errcode(db);
            SPDLOG_WARN("td trading accounts query prepare failed | error=\"{}\"",
                        sqlite3_errmsg(db));
            sqlite3_finalize(stmt);
            return td_degraded_body(td_sqlite_error_reason(code));
        }
        td_bind_anchor_pairs(stmt, anchor_pairs, 1);
        int step = SQLITE_OK;
        while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
            TdTradingAccountRecord row = read_trading_account_row(stmt);
            found.emplace(row.account_id, std::move(row));
        }
        sqlite3_finalize(stmt);
        if (step != SQLITE_DONE) {
            const int code = sqlite3_extended_errcode(db);
            SPDLOG_WARN("td trading accounts query step failed | error=\"{}\"", sqlite3_errmsg(db));
            return td_degraded_body(td_sqlite_error_reason(code));
        }
    }

    // 范围内每个账户一行（契约 rest §2.9.4：无记录账户仍返回，has_data:false），
    // 行序 = account_id 升序（§2.9.2 资金端点顺序；`effective_accounts` 本身已升序）。
    nlohmann::json items = nlohmann::json::array();
    for (const auto& account : effective_accounts) {
        const auto it = found.find(account);
        if (it != found.end()) {
            items.push_back(td_trading_account_row_json(it->second));
        } else {
            items.push_back(td_trading_account_empty_row_json(account));
        }
    }
    body["items"] = std::move(items);
    return body;
}

}  // namespace dztrader::webui
