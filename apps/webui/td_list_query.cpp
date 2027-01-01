#include "td_list_query.h"

#include <dztrader/date_time/date.h>

#include <spdlog/spdlog.h>
#include <sqlite3.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include <dztrader/types.h>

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

std::optional<TdListParams> td_parse_list_params_with_sort(
    const std::function<std::string(std::string_view)>& param,
    const std::function<bool(std::string_view)>& sort_key_valid) {
    std::optional<TdListParams> params = td_parse_list_params(param);
    if (!params.has_value()) {
        return std::nullopt;
    }
    // 契约 rest §2.9.2：dir 空串 = 缺省 asc；非空必须是 asc/desc（即使未给 sort 也 400）。
    const std::string dir_text = trim(param("dir"));
    bool sort_desc = false;
    if (!dir_text.empty()) {
        if (dir_text == "asc") {
            sort_desc = false;
        } else if (dir_text == "desc") {
            sort_desc = true;
        } else {
            return std::nullopt;
        }
    }
    // sort 空串 = 缺省（等价未给）；非空必须在端点白名单内。
    const std::string sort_text = trim(param("sort"));
    if (!sort_text.empty()) {
        if (!sort_key_valid || !sort_key_valid(sort_text)) {
            return std::nullopt;
        }
        params->sort = sort_text;
        params->sort_desc = sort_desc;
    } else {
        // 合法 dir 但 sort 缺省：被忽略（不影响默认序与游标作用域）。
        params->sort.clear();
        params->sort_desc = false;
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

uint64_t td_cursor_scope_sorted(std::string_view endpoint,
                                const std::vector<std::string>& accounts,
                                std::string_view trading_day,
                                std::string_view sort,
                                bool sort_desc) {
    // 契约 rest §2.9.2：sort 缺省时作用域指纹必须与 3 参 td_cursor_scope 逐字节一致
    // （既有默认游标 / 测试不变）；给出 sort 时把规范化后的 (sort, dir) 追加进指纹输入。
    if (sort.empty()) {
        return td_cursor_scope(endpoint, accounts, trading_day);
    }
    std::string text(endpoint);
    for (const auto& account : accounts) {
        text += '\x1f';
        text += account;
    }
    text += '\x1e';
    text += trading_day;
    text += '\x1e';
    text += sort;
    text += '\x1f';
    text += sort_desc ? "desc" : "asc";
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

std::string td_time_intraday_sql(std::string_view alias) {
    // 契约 rest §2.9.2：显式时间排序键 = 交易日内秒锚点；`time=-1`（缺失 / 非法）按 -1 参与。
    return std::format("(CASE WHEN {}.time < 0 THEN -1 ELSE (({}.time + {}) % {}) END)", alias,
                       alias, kSortAnchorOffsetSec, kSecondsPerDay);
}

std::string td_direction_rank_sql(std::string_view column_sql) {
    // 契约 rest §2.9.3 定义序：Long -> Short -> Net -> Unknown（其它 / 异常取值归末位）。
    return std::format(
        "(CASE CAST({} AS TEXT) WHEN '{}' THEN 1 WHEN '{}' THEN 2 WHEN '{}' THEN 3 ELSE 4 END)",
        column_sql, static_cast<int>(dztrader::Direction::Long),
        static_cast<int>(dztrader::Direction::Short), static_cast<int>(dztrader::Direction::Net));
}

std::string td_position_effect_rank_sql(std::string_view column_sql) {
    // 契约 rest §2.9.3 定义序：Auto -> Open -> Close -> CloseToday -> CloseYesterday -> Unknown。
    return std::format(
        "(CASE CAST({} AS TEXT) WHEN '{}' THEN 1 WHEN '{}' THEN 2 WHEN '{}' THEN 3"
        " WHEN '{}' THEN 4 WHEN '{}' THEN 5 ELSE 6 END)",
        column_sql, static_cast<int>(dztrader::PositionEffect::Auto),
        static_cast<int>(dztrader::PositionEffect::Open),
        static_cast<int>(dztrader::PositionEffect::Close),
        static_cast<int>(dztrader::PositionEffect::CloseToday),
        static_cast<int>(dztrader::PositionEffect::CloseYesterday));
}

std::string td_price_type_rank_sql(std::string_view column_sql) {
    // 契约 rest §2.9.3 定义序：Limit -> Market -> Stop -> Fak -> Fok -> Rfq -> Unknown。
    return std::format(
        "(CASE CAST({} AS TEXT) WHEN '{}' THEN 1 WHEN '{}' THEN 2 WHEN '{}' THEN 3"
        " WHEN '{}' THEN 4 WHEN '{}' THEN 5 WHEN '{}' THEN 6 ELSE 7 END)",
        column_sql, static_cast<int>(dztrader::PriceType::Limit),
        static_cast<int>(dztrader::PriceType::Market), static_cast<int>(dztrader::PriceType::Stop),
        static_cast<int>(dztrader::PriceType::Fak), static_cast<int>(dztrader::PriceType::Fok),
        static_cast<int>(dztrader::PriceType::Rfq));
}

std::string td_order_status_rank_sql(std::string_view column_sql) {
    // 契约 rest §2.9.3 定义序：Submitting -> ... -> PartTradedCancelled -> Unknown。
    return std::format(
        "(CASE CAST({} AS TEXT) WHEN '{}' THEN 1 WHEN '{}' THEN 2 WHEN '{}' THEN 3"
        " WHEN '{}' THEN 4 WHEN '{}' THEN 5 WHEN '{}' THEN 6 WHEN '{}' THEN 7 ELSE 8 END)",
        column_sql, static_cast<int>(dztrader::OrderStatus::Submitting),
        static_cast<int>(dztrader::OrderStatus::NotTraded),
        static_cast<int>(dztrader::OrderStatus::PartTraded),
        static_cast<int>(dztrader::OrderStatus::AllTraded),
        static_cast<int>(dztrader::OrderStatus::Cancelled),
        static_cast<int>(dztrader::OrderStatus::Rejected),
        static_cast<int>(dztrader::OrderStatus::PartTradedCancelled));
}

TdSortValue TdSortValue::null_value() { return TdSortValue{}; }

TdSortValue TdSortValue::integer_value(int64_t value) {
    TdSortValue out;
    out.kind = Kind::Integer;
    out.integer = value;
    return out;
}

TdSortValue TdSortValue::real_value(double value) {
    TdSortValue out;
    out.kind = Kind::Real;
    out.real = value;
    return out;
}

TdSortValue TdSortValue::text_value(std::string value) {
    TdSortValue out;
    out.kind = Kind::Text;
    out.text = std::move(value);
    return out;
}

std::string td_sort_value_encode(const TdSortValue& value) {
    switch (value.kind) {
        case TdSortValue::Kind::Null:
            return "n";
        case TdSortValue::Kind::Integer:
            return std::format("i{}", value.integer);
        case TdSortValue::Kind::Real:
            // double 位型 hex：精确往返，不受十进制格式化精度影响。
            return std::format("r{:016x}", std::bit_cast<uint64_t>(value.real));
        case TdSortValue::Kind::Text:
            // hex 字符序 = 字节序；编码后不含 `|`，定界安全。
            return "t" + td_hex_encode(value.text);
    }
    return "n";
}

std::optional<TdSortValue> td_sort_value_decode(std::string_view field) {
    if (field == "n") {
        return TdSortValue::null_value();
    }
    if (field.empty()) {
        return std::nullopt;
    }
    const char tag = field[0];
    const std::string_view payload = field.substr(1);
    if (tag == 'i') {
        if (payload.empty()) {
            return std::nullopt;
        }
        int64_t value = 0;
        const auto result = std::from_chars(payload.data(), payload.data() + payload.size(), value);
        if (result.ec != std::errc{} || result.ptr != payload.data() + payload.size()) {
            return std::nullopt;
        }
        // 规范十进制（不接受前导零 / "+" / "-0"）。
        if (std::to_string(value) != payload) {
            return std::nullopt;
        }
        return TdSortValue::integer_value(value);
    }
    if (tag == 'r') {
        if (payload.size() != 16) {
            return std::nullopt;
        }
        for (const char ch : payload) {
            if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) {
                return std::nullopt;
            }
        }
        uint64_t bits = 0;
        const auto result = std::from_chars(payload.data(), payload.data() + 16, bits, 16);
        if (result.ec != std::errc{} || result.ptr != payload.data() + 16) {
            return std::nullopt;
        }
        const double value = std::bit_cast<double>(bits);
        if (std::isnan(value)) {
            return std::nullopt;
        }
        return TdSortValue::real_value(value);
    }
    if (tag == 't') {
        const std::optional<std::string> decoded = td_hex_decode(payload);
        if (!decoded.has_value()) {
            return std::nullopt;
        }
        return TdSortValue::text_value(*decoded);
    }
    return std::nullopt;
}

std::string td_encode_sort_coord(const TdSortValue& key, const std::vector<TdSortValue>& ties) {
    std::string out = "s1|";
    out += td_sort_value_encode(key);
    for (const auto& tie : ties) {
        out += '|';
        out += td_sort_value_encode(tie);
    }
    return out;
}

std::optional<TdSortCoord> td_decode_sort_coord(std::string_view text, std::size_t tie_count) {
    constexpr std::string_view kPrefix = "s1|";
    if (text.substr(0, kPrefix.size()) != kPrefix) {
        return std::nullopt;
    }
    const std::string_view rest = text.substr(kPrefix.size());
    // 字段编码只含标记 / 十进制数字 / hex，绝不含 `|`，可按 `|` 定界切分。
    std::vector<std::string_view> fields;
    std::size_t begin = 0;
    while (true) {
        const std::size_t separator = rest.find('|', begin);
        const std::size_t end = separator == std::string_view::npos ? rest.size() : separator;
        fields.push_back(rest.substr(begin, end - begin));
        if (separator == std::string_view::npos) {
            break;
        }
        begin = separator + 1;
    }
    if (fields.size() != tie_count + 1) {
        return std::nullopt;
    }
    std::optional<TdSortValue> key = td_sort_value_decode(fields[0]);
    if (!key.has_value()) {
        return std::nullopt;
    }
    TdSortCoord coord;
    coord.key = *key;
    coord.ties.reserve(tie_count);
    for (std::size_t i = 1; i < fields.size(); ++i) {
        std::optional<TdSortValue> tie = td_sort_value_decode(fields[i]);
        if (!tie.has_value()) {
            return std::nullopt;
        }
        coord.ties.push_back(std::move(*tie));
    }
    return coord;
}

TdSortValue td_read_sort_value(sqlite3_stmt* stmt, int column_index) {
    switch (sqlite3_column_type(stmt, column_index)) {
        case SQLITE_INTEGER:
            return TdSortValue::integer_value(sqlite3_column_int64(stmt, column_index));
        case SQLITE_FLOAT:
            return TdSortValue::real_value(sqlite3_column_double(stmt, column_index));
        case SQLITE_TEXT:
            return TdSortValue::text_value(td_column_text(stmt, column_index));
        case SQLITE_NULL:
        default:
            return TdSortValue::null_value();
    }
}

TdSqlBindValue td_sql_bind_text(std::string value) {
    TdSqlBindValue out;
    out.kind = TdSqlBindValue::Kind::Text;
    out.text = std::move(value);
    return out;
}

TdSqlBindValue td_sql_bind_integer(int64_t value) {
    TdSqlBindValue out;
    out.kind = TdSqlBindValue::Kind::Integer;
    out.integer = value;
    return out;
}

void td_bind_sql_value(sqlite3_stmt* stmt, int index, const TdSqlBindValue& value) {
    switch (value.kind) {
        case TdSqlBindValue::Kind::Integer:
            sqlite3_bind_int64(stmt, index, value.integer);
            break;
        case TdSqlBindValue::Kind::Real:
            sqlite3_bind_double(stmt, index, value.real);
            break;
        case TdSqlBindValue::Kind::Text:
            sqlite3_bind_text(stmt, index, value.text.c_str(), -1, SQLITE_TRANSIENT);
            break;
        case TdSqlBindValue::Kind::Null:
            sqlite3_bind_null(stmt, index);
            break;
    }
}

std::string td_sort_continuation_sql(std::string_view key_sql,
                                     bool sort_desc,
                                     const TdSortValue& key_value,
                                     std::string_view tie_gt_sql,
                                     const std::vector<TdSqlBindValue>& tie_binds,
                                     std::vector<TdSqlBindValue>* binds) {
    const auto append_key_binds = [binds, &key_value]() {
        if (binds == nullptr) {
            return;
        }
        switch (key_value.kind) {
            case TdSortValue::Kind::Integer:
                binds->push_back(td_sql_bind_integer(key_value.integer));
                break;
            case TdSortValue::Kind::Real: {
                TdSqlBindValue value;
                value.kind = TdSqlBindValue::Kind::Real;
                value.real = key_value.real;
                binds->push_back(std::move(value));
                break;
            }
            case TdSortValue::Kind::Text:
                binds->push_back(td_sql_bind_text(key_value.text));
                break;
            case TdSortValue::Kind::Null:
                break;
        }
    };
    const std::string key = "(" + std::string(key_sql) + ")";
    const std::string tie_gt(tie_gt_sql);
    std::string condition;
    const bool has_key = key_value.kind != TdSortValue::Kind::Null;
    if (!sort_desc) {
        if (has_key) {
            // asc 非空坐标：空值行在最前，已越过 → 显式 key IS NOT NULL 排除 NULL 三值逻辑。
            condition = "(" + key + " IS NOT NULL AND " + key + " > ?) OR (" + key + " = ? AND (" +
                        tie_gt + "))";
            append_key_binds();
            append_key_binds();
        } else {
            condition = "(" + key + " IS NOT NULL) OR (" + key + " IS NULL AND (" + tie_gt + "))";
        }
    } else {
        if (has_key) {
            // desc 非空坐标：空值行在末尾（尚未越过），必须并入 key IS NULL 分支。
            condition = "(" + key + " IS NULL) OR (" + key + " < ?) OR (" + key + " = ? AND (" +
                        tie_gt + "))";
            append_key_binds();
            append_key_binds();
        } else {
            condition = "(" + key + " IS NULL AND (" + tie_gt + "))";
        }
    }
    if (binds != nullptr) {
        binds->insert(binds->end(), tie_binds.begin(), tie_binds.end());
    }
    return "(" + condition + ")";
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
