#ifndef DZTRADER_WEBUI_TESTS_TD_TRANSFER_SERIAL_ROW_WRITER_H_
#define DZTRADER_WEBUI_TESTS_TD_TRANSFER_SERIAL_ROW_WRITER_H_

/**
 * @file td_transfer_serial_row_writer.h
 * @brief 测试用「往真 schema 的 trade.db 写一行转账流水」的**唯一实现**。
 *
 * 为什么必须只有一份（`docs/unit-test-standard.md` §5.4）：`transfer_serials` 的 9 列
 * 清单是建库声明的投影（真相源 `libs/tdstore/src/schema_catalog.cpp`）。每个测试文件
 * 各抄一份时，schema 加列/改名只会让抄得最晚的那份失败，其余静默继续写旧形状——而
 * 测试仍绿。与 `td_order_row_writer.h` / `td_trade_row_writer.h` /
 * `td_position_row_writer.h` 同型：建库统一走 `tdstore::ensure_trade_db`，写行收敛到
 * 本文件。
 *
 * **header-only**：`apps/webui/CMakeLists.txt` 为 `tests/` 下每个测试源文件建一个
 * target，没有共享测试库；与 `libs/` 各模块的共享夹具一样用 inline 头。
 */
#include <sqlite3.h>

#include <string>

namespace dztrader::test {

/// 一条转账流水行的构造参数（默认值 = 契约 rest §2.9.20 的常见形态，用例只改关心的
/// 字段）。`direction`/`status` 为已规范化文本；`ext` 为原始 JSON 文本（默认 `'{}'`）。
struct TdTransferSerialRowSeed {
    std::string account_id = "ACC1";
    std::string date = "20261009";  ///< 交易日 TEXT "YYYYMMDD"
    int time = 32400;               ///< 墙钟秒 0..86399；-1 = 缺失/非法
    std::string direction = "in";   ///< "in" / "out" / "unknown"
    double amount = 10000.0;        ///< double 全精度
    std::string status = "valid";   ///< "valid" / "reversed" / "unconfirmed" / "unknown"
    std::string serial_key = "202001|100|B0001|200";  ///< platform_internal 派生业务键
    std::string gateway = "dztd_ctp";
    std::string ext = "{}";
};

/// 往 `trade_db_path` 写一行转账流水（9 列显式 INSERT，与 `schema_catalog.cpp` 的
/// `transfer_serials` 声明序一致）。
/// @return 空串 = 成功；否则为可直接放进断言消息的错误描述。
[[nodiscard]] inline std::string insert_td_transfer_serial_row(
    const std::string& trade_db_path, const TdTransferSerialRowSeed& seed) {
    // 列清单只在下面这一处（与 `schema_catalog.cpp` 的 transfer_serials 声明序一致）。
    constexpr const char* kInsertTransferSerialSql =
        "INSERT INTO transfer_serials (account_id, date, time, direction, amount, status,"
        " serial_key, gateway, ext)"
        " VALUES (?,?,?,?,?,?,?,?,?)";

    sqlite3* db = nullptr;
    if (sqlite3_open(trade_db_path.c_str(), &db) != SQLITE_OK) {
        const std::string error = db != nullptr ? sqlite3_errmsg(db) : "open failed";
        if (db != nullptr) {
            sqlite3_close(db);
        }
        return "open trade db failed: " + error;
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, kInsertTransferSerialSql, -1, &stmt, nullptr) != SQLITE_OK) {
        const std::string error = sqlite3_errmsg(db);
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return "prepare insert transfer_serials failed: " + error;
    }
    sqlite3_bind_text(stmt, 1, seed.account_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, seed.date.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 3, seed.time);
    sqlite3_bind_text(stmt, 4, seed.direction.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_double(stmt, 5, seed.amount);
    sqlite3_bind_text(stmt, 6, seed.status.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 7, seed.serial_key.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 8, seed.gateway.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 9, seed.ext.c_str(), -1, SQLITE_TRANSIENT);

    std::string error;
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        error = std::string("insert transfer_serials failed: ") + sqlite3_errmsg(db);
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return error;
}

}  // namespace dztrader::test

#endif  // DZTRADER_WEBUI_TESTS_TD_TRANSFER_SERIAL_ROW_WRITER_H_
