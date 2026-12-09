#include "td_read_db.h"

#include "td_orders_query.h"

#include <spdlog/spdlog.h>
#include <sqlite3.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include <dztrader/marketstore/market_db.h>

namespace dztrader::webui {

namespace {

/// 一个库的只读打开失败分类（交易库 / 行情库各一套，取值可同、语义独立）。
struct ReasonSet {
    const char* not_found;        ///< 库文件不存在
    const char* schema_mismatch;  ///< `PRAGMA user_version` 与期望版本不符
    const char* open_failed;      ///< 打开失败 / 坏库 / 只读不可用
    const char* busy;             ///< `busy_timeout` 内未取得锁
    const char* probe_failed;     ///< 版本探测阶段的其它 sqlite 错误
};

constexpr ReasonSet kTradeReasons{
    .not_found = kTdReasonNotFound,
    .schema_mismatch = kTdReasonSchemaMismatch,
    .open_failed = kTdReasonOpenFailed,
    .busy = kTdReasonBusy,
    /// 交易库的契约 reason 集合有 `query_failed`：版本探测阶段的非打开类错误落到它。
    .probe_failed = kTdReasonQueryFailed,
};

/// 行情库没有 `query_failed`：探测阶段无法归类的错误按「库不可用」报 open_failed。
constexpr ReasonSet kMarketReasons{
    .not_found = kTdMarketReasonNotFound,
    .schema_mismatch = kTdMarketReasonSchemaMismatch,
    .open_failed = kTdMarketReasonOpenFailed,
    .busy = kTdMarketReasonBusy,
    .probe_failed = kTdMarketReasonOpenFailed,
};

/// 按库选原因码集合（交易库 / 行情库两套语义，ADR 0073 决策 7）。
const ReasonSet& reasons_for(bool market_reasons) {
    return market_reasons ? kMarketReasons : kTradeReasons;
}

/// SQLite 主 result code（低 8 位）：扩展码的主码才是分类依据。
int primary_code(int code) { return code > 0 ? (code & 0xFF) : code; }

/// 打开类 / 等锁类错误 → 对应库的 reason 码；其余（如 SQL 语法错、缺表）返回 nullptr，
/// 交调用方决定（交易库 → query_failed；行情库 → 精度兜底）。
///
/// **只读 / 无法打开也归 open_failed**：WAL 库在不可写目录下只读打开会以 SQLITE_READONLY
/// 失败，报成「查询失败」会误导排障（ADR 0073 决策 7 的既有映射修正）。
const char* db_failure_reason(int code, const ReasonSet& reasons) {
    switch (primary_code(code)) {
        case SQLITE_BUSY:
        case SQLITE_LOCKED:
            return reasons.busy;
        case SQLITE_CORRUPT:
        case SQLITE_NOTADB:
        case SQLITE_READONLY:
        case SQLITE_CANTOPEN:
            return reasons.open_failed;
        default:
            return nullptr;
    }
}

}  // namespace

const char* td_market_db_reason(int code) { return db_failure_reason(code, kMarketReasons); }

bool td_is_busy_error(int code) {
    // 单一事实源：等锁类判定复用行情库错误码映射（busy 的语义只在 `db_failure_reason` 定义一次）。
    const char* reason = td_market_db_reason(code);
    return reason != nullptr && std::strcmp(reason, kTdMarketReasonBusy) == 0;
}

TdSchemaProbeOutcome td_probe_schema_version(sqlite3* db, int expected_version, int* error_code) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "PRAGMA user_version", -1, &stmt, nullptr) != SQLITE_OK) {
        *error_code = sqlite3_extended_errcode(db);
        SPDLOG_WARN("read db schema probe failed | error=\"{}\"", sqlite3_errmsg(db));
        sqlite3_finalize(stmt);
        return TdSchemaProbeOutcome::Failed;
    }
    int version = -1;
    const int step = sqlite3_step(stmt);
    if (step == SQLITE_ROW) {
        version = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    if (step != SQLITE_ROW) {
        *error_code = sqlite3_extended_errcode(db);
        SPDLOG_WARN("read db schema probe step failed | error=\"{}\"", sqlite3_errmsg(db));
        // 非 SQLite 文件 / 页损坏：`sqlite3_open` 是惰性的，失败只在首次读页暴露，
        // 契约 rest §2.9.8 把这类归 open_failed（不是 query_failed）。
        return TdSchemaProbeOutcome::Failed;
    }
    if (version != expected_version) {
        SPDLOG_WARN("read db schema mismatch | found={} expected={}", version, expected_version);
        return TdSchemaProbeOutcome::Mismatch;
    }
    return TdSchemaProbeOutcome::Match;
}

const char* td_sqlite_error_reason(int code) {
    const char* reason = db_failure_reason(code, kTradeReasons);
    return reason != nullptr ? reason : kTdReasonQueryFailed;
}

TdReadConnection::TdReadConnection(sqlite3* db, const char* reason) noexcept
    : db_(db),
      reason_(reason) {}

TdReadConnection::~TdReadConnection() { close(); }

TdReadConnection::TdReadConnection(TdReadConnection&& other) noexcept
    : db_(other.db_),
      reason_(other.reason_) {
    other.db_ = nullptr;
    other.reason_ = nullptr;
}

TdReadConnection& TdReadConnection::operator=(TdReadConnection&& other) noexcept {
    if (this != &other) {
        close();
        db_ = other.db_;
        reason_ = other.reason_;
        other.db_ = nullptr;
        other.reason_ = nullptr;
    }
    return *this;
}

void TdReadConnection::close() noexcept {
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

TdReadConnection TdReadConnection::open(const std::string& trade_db_path, int busy_timeout_ms) {
    return open_with(trade_db_path, busy_timeout_ms, kTdOrdersReadSchemaVersion,
                     /*market_reasons=*/false);
}

TdReadConnection TdReadConnection::open_market(const std::string& market_db_path,
                                               int busy_timeout_ms) {
    return open_with(market_db_path, busy_timeout_ms, marketstore::kMarketSchemaVersion,
                     /*market_reasons=*/true);
}

TdReadConnection TdReadConnection::open_with(const std::string& db_path,
                                             int busy_timeout_ms,
                                             int expected_version,
                                             bool market_reasons) {
    const ReasonSet& reasons = reasons_for(market_reasons);
    std::error_code ec;
    if (db_path.empty() || !std::filesystem::exists(db_path, ec) || ec) {
        return TdReadConnection(nullptr, reasons.not_found);
    }
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(db_path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        const int code = db != nullptr ? sqlite3_extended_errcode(db) : SQLITE_CANTOPEN;
        SPDLOG_WARN("read db open failed | path={} error=\"{}\"", db_path,
                    db != nullptr ? sqlite3_errmsg(db) : "unknown");
        if (db != nullptr) {
            sqlite3_close(db);
        }
        const char* reason = db_failure_reason(code, reasons);
        return TdReadConnection(nullptr, reason != nullptr ? reason : reasons.open_failed);
    }
    sqlite3_busy_timeout(db, busy_timeout_ms);
    int probe_code = 0;
    switch (td_probe_schema_version(db, expected_version, &probe_code)) {
        case TdSchemaProbeOutcome::Match:
            return TdReadConnection(db, nullptr);
        case TdSchemaProbeOutcome::Mismatch:
            sqlite3_close(db);
            return TdReadConnection(nullptr, reasons.schema_mismatch);
        case TdSchemaProbeOutcome::Failed:
            break;
    }
    sqlite3_close(db);
    const char* reason = db_failure_reason(probe_code, reasons);
    return TdReadConnection(nullptr, reason != nullptr ? reason : reasons.probe_failed);
}

bool TdReadConnection::connected() const noexcept { return db_ != nullptr; }

const char* TdReadConnection::reason() const noexcept { return reason_; }

sqlite3* TdReadConnection::handle() const noexcept { return db_; }

double TdMarketTicks::price_tick(const std::string& instrument_id) const {
    const auto it = values.find(instrument_id);
    return it == values.end() ? 0.0 : it->second;
}

TdMarketTicks td_market_price_ticks(const std::string& market_db_path,
                                    int busy_timeout_ms,
                                    const std::vector<std::string>& instrument_ids) {
    TdMarketTicks result;
    // 去重：同一合约可在多账户、多行出现。去重后参数规模 ≤ 分页上限（契约 rest §2.9.2
    // 上限 1000 行/页），一条 IN 查询即可，不需要拼接超长 SQL。空串永不命中，不入列表。
    std::vector<std::string> unique_ids;
    unique_ids.reserve(instrument_ids.size());
    for (const auto& instrument_id : instrument_ids) {
        if (!instrument_id.empty()) {
            unique_ids.push_back(instrument_id);
        }
    }
    std::sort(unique_ids.begin(), unique_ids.end());
    unique_ids.erase(std::unique(unique_ids.begin(), unique_ids.end()), unique_ids.end());
    if (unique_ids.empty()) {
        // 当页没有可查的合约（空列表 / 空合约号）：不打开行情库，也不产生降级原因。
        return result;
    }

    TdReadConnection conn = TdReadConnection::open_market(market_db_path, busy_timeout_ms);
    if (!conn.connected()) {
        result.unavailable_reason = conn.reason();
        return result;
    }
    sqlite3* db = conn.handle();

    std::string sql = "SELECT instrument_id, price_tick FROM instruments WHERE instrument_id IN (";
    for (size_t i = 0; i < unique_ids.size(); ++i) {
        sql += i == 0 ? "?" : ",?";
    }
    sql += ")";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        const int code = sqlite3_extended_errcode(db);
        SPDLOG_DEBUG("td market price tick prepare failed | error=\"{}\"", sqlite3_errmsg(db));
        sqlite3_finalize(stmt);
        // 合约表缺失（行情库尚未建出该表）等非打开类错误：按「取不到」兜底，不上报
        // 行情库不可用——行情库本身可读，只是没有这份元数据。
        result.unavailable_reason = db_failure_reason(code, kMarketReasons);
        return result;
    }
    for (size_t i = 0; i < unique_ids.size(); ++i) {
        sqlite3_bind_text(stmt, static_cast<int>(i) + 1, unique_ids[i].c_str(), -1,
                          SQLITE_TRANSIENT);
    }
    int step = SQLITE_OK;
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        const auto* text = sqlite3_column_text(stmt, 0);
        if (text == nullptr || sqlite3_column_type(stmt, 1) == SQLITE_NULL) {
            continue;
        }
        result.values.emplace(reinterpret_cast<const char*>(text), sqlite3_column_double(stmt, 1));
    }
    sqlite3_finalize(stmt);
    if (step != SQLITE_DONE) {
        const int code = sqlite3_extended_errcode(db);
        SPDLOG_WARN("td market price tick step failed | error=\"{}\"", sqlite3_errmsg(db));
        // 坏页在首次读页才暴露：这属于库不可用（open_failed / busy），不是「取不到」。
        result.values.clear();
        result.unavailable_reason = db_failure_reason(code, kMarketReasons);
    }
    return result;
}

std::optional<double> td_query_price_tick(const std::string& market_db_path,
                                          int busy_timeout_ms,
                                          const std::string& instrument_id) {
    const TdMarketTicks ticks =
        td_market_price_ticks(market_db_path, busy_timeout_ms, {instrument_id});
    const auto it = ticks.values.find(instrument_id);
    if (it == ticks.values.end()) {
        return std::nullopt;
    }
    return it->second;
}

nlohmann::json td_degraded_body(const char* reason) {
    return {{"available", false}, {"reason", reason}};
}

std::string td_column_text(sqlite3_stmt* stmt, int column) {
    const auto* text = sqlite3_column_text(stmt, column);
    return text != nullptr ? std::string(reinterpret_cast<const char*>(text)) : std::string{};
}

}  // namespace dztrader::webui
