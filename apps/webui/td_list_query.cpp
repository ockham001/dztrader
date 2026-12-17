#include "td_list_query.h"

#include <dztrader/date_time/date.h>

#include <spdlog/spdlog.h>
#include <sqlite3.h>

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstdint>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "td_account_registry.h"
#include "td_history_query.h"

namespace dztrader::webui {

namespace {

/// 契约 rest §2.9.6：18:00 锚点（夜盘归入所属交易日且与日盘排序一致）。
/// 排序坐标在 SQL 与 `sort_key` 两处使用，必须同源——SQL 片段由这两个常量拼出
/// （`td_time_anchor_sql`），禁止在 SQL 文本里再写字面量。
constexpr int32_t kSortAnchorOffsetSec = 21600;
constexpr int32_t kSecondsPerDay = 86400;

/// FNV-1a：游标作用域指纹（跨进程/重启稳定；不依赖 `std::hash` 的实现定义值）。
uint64_t fnv1a(std::string_view text) {
    uint64_t hash = 1469598103934665603ULL;
    for (const char ch : text) {
        hash ^= static_cast<uint64_t>(static_cast<unsigned char>(ch));
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::string hex_encode_impl(std::string_view raw) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(raw.size() * 2);
    for (const char ch : raw) {
        const auto byte = static_cast<unsigned char>(ch);
        out.push_back(kHex[byte >> 4]);
        out.push_back(kHex[byte & 0x0F]);
    }
    return out;
}

std::optional<std::string> hex_decode_impl(std::string_view text) {
    if (text.size() % 2 != 0) {
        return std::nullopt;
    }
    const auto nibble = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') {
            return ch - '0';
        }
        if (ch >= 'a' && ch <= 'f') {
            return ch - 'a' + 10;
        }
        return -1;
    };
    std::string out;
    out.reserve(text.size() / 2);
    for (size_t i = 0; i < text.size(); i += 2) {
        const int high = nibble(text[i]);
        const int low = nibble(text[i + 1]);
        if (high < 0 || low < 0) {
            return std::nullopt;
        }
        out.push_back(static_cast<char>((high << 4) | low));
    }
    return out;
}

std::string trim(std::string_view text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

}  // namespace

std::string td_hex_encode(std::string_view raw) { return hex_encode_impl(raw); }

std::optional<std::string> td_hex_decode(std::string_view text) { return hex_decode_impl(text); }

std::optional<std::string> td_parse_trading_date(std::string_view text) {
    // 契约 rest §2.9.2：date 必须是规范 "YYYYMMDD"——只查 8 位数字不够（20261301 会入库为
    // 一个永不命中的字符串），还要是真实日历日。
    if (text.size() != 8) {
        return std::nullopt;
    }
    for (const char ch : text) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
    }
    const auto parse_component = [](std::string_view digits) -> int32_t {
        int32_t value = 0;
        const auto result = std::from_chars(digits.data(), digits.data() + digits.size(), value);
        return result.ec == std::errc{} ? value : -1;
    };
    const int32_t year = parse_component(text.substr(0, 4));
    const int32_t month = parse_component(text.substr(4, 2));
    const int32_t day = parse_component(text.substr(6, 2));
    if (year < 0 || month < 1 || day < 1) {
        return std::nullopt;
    }
    try {
        // 真实日历日校验（2 月 30 日 / 13 月等由 `std::chrono::year_month_day::ok()` 拒绝）。
        (void)Date::from_year_month_day(year, month, day);
    } catch (const std::invalid_argument&) {
        return std::nullopt;
    }
    return std::string(text);
}

bool td_parse_date_param(std::string_view text, std::optional<std::string>* date) {
    const std::string trimmed = trim(text);
    if (trimmed.empty()) {
        return true;  // 空串等价缺省（契约 rest §2.9.2）
    }
    std::optional<std::string> parsed = td_parse_trading_date(trimmed);
    if (!parsed.has_value()) {
        return false;
    }
    *date = std::move(parsed);
    return true;
}

std::optional<TdListParams> td_parse_list_params(
    const std::function<std::string(std::string_view)>& param) {
    TdListParams params;
    const std::string limit_text = trim(param("limit"));
    if (!limit_text.empty()) {
        int limit = 0;
        const auto result =
            std::from_chars(limit_text.data(), limit_text.data() + limit_text.size(), limit);
        if (result.ec != std::errc{} || result.ptr != limit_text.data() + limit_text.size() ||
            limit < 1 || limit > kTdListMaxLimit) {
            return std::nullopt;
        }
        params.limit = limit;
    }
    params.cursor = trim(param("cursor"));
    params.accounts = td_parse_accounts(param("accounts"));
    if (!td_parse_date_param(param("date"), &params.date)) {
        return std::nullopt;
    }
    return params;
}

std::vector<std::string> td_parse_accounts(std::string_view text) {
    // accounts：逗号分隔，去首尾空白、空项跳过、重复忽略（契约 rest §2.9.2）。
    std::vector<std::string> accounts;
    size_t begin = 0;
    while (begin <= text.size()) {
        const size_t comma = text.find(',', begin);
        const size_t end = comma == std::string_view::npos ? text.size() : comma;
        std::string account = trim(text.substr(begin, end - begin));
        if (!account.empty()) {
            accounts.push_back(std::move(account));
        }
        if (comma == std::string_view::npos) {
            break;
        }
        begin = comma + 1;
    }
    // 归一化：排序 + 去重，使 "a,b" 与 "b,a" 属于同一游标作用域（资金端点不分页，
    // 归一化让它与列表端点的账户过滤语义保持一致）。
    std::sort(accounts.begin(), accounts.end());
    accounts.erase(std::unique(accounts.begin(), accounts.end()), accounts.end());
    return accounts;
}

std::vector<std::string> td_scope_accounts(const std::vector<std::string>& requested,
                                           const std::vector<std::string>& online_accounts) {
    // 账户范围 = 请求过滤 ∩ 在线集合（缺省 = 全部在线；未知账户忽略）。
    std::vector<std::string> scope;
    if (requested.empty()) {
        scope = online_accounts;
        std::sort(scope.begin(), scope.end());
        scope.erase(std::unique(scope.begin(), scope.end()), scope.end());
        return scope;
    }
    for (const auto& account : requested) {
        if (std::find(online_accounts.begin(), online_accounts.end(), account) !=
            online_accounts.end()) {
            scope.push_back(account);
        }
    }
    return scope;
}

std::string td_encode_cursor(uint64_t scope, std::string_view coord) {
    return hex_encode_impl(std::format("1|{:016x}|{}", scope, coord));
}

std::optional<std::string> td_decode_cursor(std::string_view text, uint64_t scope) {
    const auto raw = hex_decode_impl(text);
    if (!raw.has_value()) {
        return std::nullopt;
    }
    // 定宽前缀 "1|" + 16 hex + "|"，其余为端点自定义坐标文本。
    constexpr size_t kPrefixSize = 2 + 16 + 1;
    if (raw->size() < kPrefixSize || (*raw)[0] != '1' || (*raw)[1] != '|' || (*raw)[18] != '|') {
        return std::nullopt;
    }
    uint64_t decoded_scope = 0;
    const auto result =
        std::from_chars(raw->data() + 2, raw->data() + 2 + 16, decoded_scope, /*base=*/16);
    if (result.ec != std::errc{} || result.ptr != raw->data() + 2 + 16) {
        return std::nullopt;
    }
    // 契约 rest §2.9.2：游标与查询作用域绑定，作用域变化必须从首页开始。
    if (decoded_scope != scope) {
        return std::nullopt;
    }
    return raw->substr(kPrefixSize);
}

uint64_t td_cursor_scope(std::string_view endpoint,
                         const std::vector<std::string>& accounts,
                         std::string_view trading_day) {
    std::string text(endpoint);
    for (const auto& account : accounts) {
        text += '\x1f';
        text += account;
    }
    text += '\x1e';
    text += trading_day;
    return fnv1a(text);
}

int32_t td_time_anchor(int32_t time) {
    // 时间锚：(time + 18:00) mod 24h；对负数取模做安全归一（脏数据不得让排序崩）。
    int32_t normalized = time % kSecondsPerDay;
    if (normalized < 0) {
        normalized += kSecondsPerDay;
    }
    return (normalized + kSortAnchorOffsetSec) % kSecondsPerDay;
}

std::string td_time_anchor_sql(std::string_view alias) {
    return std::format("(({}.time + {}) % {})", alias, kSortAnchorOffsetSec, kSecondsPerDay);
}

nlohmann::json td_list_envelope(const std::optional<std::string>& trading_day,
                                const std::vector<std::string>& online_accounts) {
    return {{"available", true},
            {"trading_day",
             trading_day.has_value() ? nlohmann::json(*trading_day) : nlohmann::json(nullptr)},
            {"online_accounts", online_accounts},
            {"items", nlohmann::json::array()},
            {"next_cursor", nullptr}};
}

nlohmann::json td_list_with_availability(nlohmann::json body,
                                         const std::string& trade_db_path,
                                         int busy_timeout_ms) {
    const TdReadConnection conn = TdReadConnection::open(trade_db_path, busy_timeout_ms);
    return conn.connected() ? std::move(body) : td_degraded_body(conn.reason());
}

std::string td_history_scope_token(std::string_view date) {
    std::string token("h\x1f");
    token += date;
    return token;
}

namespace {

/// 历史辅助端点的单条 UNION 查询（days / accounts 两处共用打开连接 + prepare/step/收尾，
/// 只有 SQL 与行取值不同）：库不可读 → 降级体；查询失败 → degraded query_failed。
/// @param sql 单条 SELECT，返回单个 TEXT 列（按 SQL 的 ORDER BY 顺序）
/// @param rows 输出：按结果顺序的列值
std::optional<nlohmann::json> query_history_text_column(const std::string& trade_db_path,
                                                        int busy_timeout_ms,
                                                        const char* sql,
                                                        std::vector<std::string>* rows) {
    const TdReadConnection conn = TdReadConnection::open(trade_db_path, busy_timeout_ms);
    if (!conn.connected()) {
        return td_degraded_body(conn.reason());
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(conn.handle(), sql, -1, &stmt, nullptr) != SQLITE_OK) {
        const int code = sqlite3_extended_errcode(conn.handle());
        SPDLOG_WARN("td history query prepare failed | error=\"{}\"",
                    sqlite3_errmsg(conn.handle()));
        sqlite3_finalize(stmt);
        return td_degraded_body(td_sqlite_error_reason(code));
    }
    int step = SQLITE_OK;
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        rows->push_back(td_column_text(stmt, 0));
    }
    sqlite3_finalize(stmt);
    if (step != SQLITE_DONE) {
        const int code = sqlite3_extended_errcode(conn.handle());
        SPDLOG_WARN("td history query step failed | error=\"{}\"", sqlite3_errmsg(conn.handle()));
        return td_degraded_body(td_sqlite_error_reason(code));
    }
    return std::nullopt;  // 查询成功（rows 已填充）
}

/// 历史 days 端点的 SQL（契约 rest §2.9.16）：五表（orders / trades / positions /
/// trading_accounts / transfer_serials，#935 纳入转账流水）date 并集去重、降序。
/// `UNION` 隐含去重；`YYYYMMDD` 文本的字典序 = 时间序，故 ORDER BY 用文本比较即可。
constexpr const char* kHistoryDaysSql =
    "SELECT date FROM orders"
    " UNION SELECT date FROM trades"
    " UNION SELECT date FROM positions"
    " UNION SELECT date FROM trading_accounts"
    " UNION SELECT date FROM transfer_serials"
    " ORDER BY date DESC";

/// 历史 accounts 端点的 SQL（契约 rest §2.9.16）：五表 account_id 并集去重、升序
/// （含只出现在 transfer_serials 的账户，已删除账户照常返回由注册表标注）。
constexpr const char* kHistoryAccountsSql =
    "SELECT account_id FROM orders"
    " UNION SELECT account_id FROM trades"
    " UNION SELECT account_id FROM positions"
    " UNION SELECT account_id FROM trading_accounts"
    " UNION SELECT account_id FROM transfer_serials"
    " ORDER BY account_id ASC";

/// 注册表不可用时历史 accounts 端点的降级原因码（契约 rest §2.9.9/§2.9.16：
/// 「不在注册表」≠「已删除」，此时 deleted 不可信，不得伪造）。
constexpr const char* kTdReasonNoGatewaySnapshot = "no_gateway_snapshot";

}  // namespace

nlohmann::json td_history_days_body(const std::function<std::string()>& trade_db_path,
                                    const std::optional<std::string>& trading_day,
                                    int busy_timeout_ms) {
    std::vector<std::string> days;
    const auto degraded = query_history_text_column(trade_db_path ? trade_db_path() : std::string(),
                                                    busy_timeout_ms, kHistoryDaysSql, &days);
    if (degraded.has_value()) {
        return *degraded;
    }
    nlohmann::json body = {{"available", true},
                           {"trading_day", trading_day.has_value() ? nlohmann::json(*trading_day)
                                                                   : nlohmann::json(nullptr)},
                           {"days", nlohmann::json::array()}};
    body["days"] = std::move(days);
    return body;
}

nlohmann::json td_history_accounts_body(const std::function<std::string()>& trade_db_path,
                                        const TdAccountRegistry* registry,
                                        int busy_timeout_ms) {
    std::vector<std::string> account_ids;
    const auto degraded =
        query_history_text_column(trade_db_path ? trade_db_path() : std::string(), busy_timeout_ms,
                                  kHistoryAccountsSql, &account_ids);
    if (degraded.has_value()) {
        return *degraded;
    }
    // 库可读但注册表未装配 / 未就绪：`deleted` 不可信（启动窗口内「不在注册表」≠ 已删除），
    // 按 §2.9.9 同一原因码降级而不是伪造 deleted:false。
    if (registry == nullptr || !registry->available()) {
        return td_degraded_body(kTdReasonNoGatewaySnapshot);
    }
    nlohmann::json accounts = nlohmann::json::array();
    for (const std::string& account_id : account_ids) {
        const std::optional<TdAccountRegistryEntry> entry = registry->find(account_id);
        accounts.push_back(
            {{"account_id", account_id},
             // 空串 = 未设置（服务端不规范化，前端回落 account_id；契约 rest §2.9.9）。
             {"account_name", entry.has_value() ? entry->account_name : std::string()},
             {"deleted", !entry.has_value()}});
    }
    return {{"available", true}, {"accounts", std::move(accounts)}};
}

}  // namespace dztrader::webui
