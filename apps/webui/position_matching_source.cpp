#include "position_matching_source.h"

#include "td_account_scope.h"
#include "td_read_db.h"

#include <spdlog/spdlog.h>
#include <sqlite3.h>

#include <map>
#include <string>
#include <string_view>
#include <utility>

namespace dztrader::webui {
namespace {

PositionSourceResult failure(std::string code, std::string text) {
    PositionSourceResult result;
    result.ok = false;
    result.reason_code = std::move(code);
    result.reason_text = std::move(text);
    return result;
}

/// `TdReadConnection` 的失败原因码 → 中文可读原因（「交易库不可读」的具体原因）。
std::string open_failure_text(const char* reason) {
    if (reason == nullptr) {
        return "交易库打开失败";
    }
    const std::string_view code(reason);
    if (code == kTdReasonNotFound) {
        return "交易库不存在";
    }
    if (code == kTdReasonSchemaMismatch) {
        return "交易库 schema 版本不符";
    }
    if (code == kTdReasonOpenFailed) {
        return "交易库打开失败";
    }
    if (code == kTdReasonBusy) {
        return "交易库繁忙";
    }
    if (code == kTdReasonQueryFailed) {
        return "交易库查询失败";
    }
    return "交易库打开失败";
}

}  // namespace

PositionSourceResult read_position_snapshot(const std::string& trade_db_path,
                                            const std::vector<std::string>& scope_accounts) {
    if (trade_db_path.empty()) {
        return failure(kPositionSourceReasonPathNotConfigured, "交易库路径未配置");
    }
    TdReadConnection conn = TdReadConnection::open(trade_db_path, kTdReadBusyTimeoutMs);
    if (!conn.connected()) {
        const char* reason = conn.reason();
        const char* code = reason != nullptr ? reason : kTdReasonOpenFailed;
        return failure(code, open_failure_text(reason));
    }

    PositionSourceResult result;
    if (scope_accounts.empty()) {
        result.ok = true;
        return result;
    }

    bool anchors_ok = true;
    const std::map<std::string, std::string> anchors =
        td_account_anchor_days(conn.handle(), scope_accounts, &anchors_ok);
    if (!anchors_ok) {
        return failure(kTdReasonQueryFailed, "交易库查询失败");
    }
    for (const auto& entry : anchors) {
        result.snapshot_accounts.insert(entry.first);
    }

    const TdAnchorPairs anchor_pairs = td_anchor_pairs(scope_accounts, anchors, "p.");
    if (anchor_pairs.empty()) {
        result.ok = true;
        return result;
    }

    const std::string sql = std::string(
                                "SELECT p.account_id, p.instrument_id, p.direction, p.volume"
                                " FROM positions p WHERE p.volume > 0 AND (") +
                            anchor_pairs.sql +
                            ") ORDER BY p.account_id ASC, p.instrument_id ASC, p.direction ASC";

    sqlite3* db = conn.handle();
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        SPDLOG_WARN("position matching source prepare failed | error=\"{}\"", sqlite3_errmsg(db));
        sqlite3_finalize(stmt);
        return failure(kTdReasonQueryFailed, "交易库查询失败");
    }
    (void)td_bind_anchor_pairs(stmt, anchor_pairs, 1);

    int step = SQLITE_OK;
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        ActualPositionRow row;
        row.account_id = td_column_text(stmt, 0);
        row.instrument_id = td_column_text(stmt, 1);
        row.direction = td_column_text(stmt, 2);
        row.volume = sqlite3_column_int64(stmt, 3);
        result.rows.push_back(std::move(row));
    }
    const bool step_ok = step == SQLITE_DONE;
    if (!step_ok) {
        SPDLOG_WARN("position matching source step failed | error=\"{}\"", sqlite3_errmsg(db));
    }
    sqlite3_finalize(stmt);
    if (!step_ok) {
        return failure(kTdReasonQueryFailed, "交易库查询失败");
    }

    result.ok = true;
    return result;
}

}  // namespace dztrader::webui
