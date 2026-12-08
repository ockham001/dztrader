#ifndef DZTRADER_WEBUI_TESTS_TD_MARKET_DB_FIXTURE_H_
#define DZTRADER_WEBUI_TESTS_TD_MARKET_DB_FIXTURE_H_

/**
 * @file td_market_db_fixture.h
 * @brief webui TD 读路径测试的**行情库**夹具（#644 双库读）：建真库 + 写合约行 +
 *        直接执行 SQL（造/改库形态用）。
 *
 * 为什么必须只有一份：`market.db` 的形态（WAL / `user_version` / 四张表）由 master 的建库
 * 门面 `marketstore::ensure_market_db` 决定，合约表的声明与 DDL 由行情存储层单源提供
 * （`marketstore::instruments_schema()`）；三个列表查询的测试各抄一份 DDL 时，schema 漂移
 * 只会让抄得最晚的那份失败（与 `td_order_row_writer.h` 同一条纪律，
 * `docs/unit-test-standard.md` §5.4）。
 *
 * #646 起 `ensure_market_db` 连合约表与 4 个索引一起建出，夹具不再自己补建表。
 *
 * **header-only**：`apps/webui/CMakeLists.txt` 为 `tests/` 下每个测试源文件建一个 target，
 * 没有共享测试库（与 `td_order_row_writer.h` 同一条既有做法）。
 */

#include "td_read_db.h"

#include <dztrader/marketstore/market_db.h>
#include <sqlite3.h>

#include <exception>
#include <string>

namespace dztrader::test {

// 行情库只读版本常量与建库单源声明不一致时本文件编不过，而不是运行时静默降级（与交易库
// 同一条守卫）。#698 起 dzweb 生产链接已引入 dzmarketstore（数据浏览器注册表读表声明），
// 但只读版本常量仍在 `td_read_db.h` 独立声明，本守卫继续按「声明漂移即编译失败」生效。
static_assert(dztrader::webui::kTdMarketReadSchemaVersion ==
                  dztrader::marketstore::kMarketSchemaVersion,
              "dzweb market read schema version drifted from marketstore::kMarketSchemaVersion");

/// 建行情库：master 建库门面（真 schema / WAL / user_version / 四张表）。
/// @return 空串 = 成功；否则为可直接放进断言消息的错误描述
[[nodiscard]] inline std::string create_market_db(const std::string& market_db_path) {
    try {
        (void)dztrader::marketstore::ensure_market_db(market_db_path);
    } catch (const std::exception& e) {
        return std::string("ensure_market_db failed: ") + e.what();
    }
    return {};
}

/// 直接执行一条 SQL（测试侧造/改库形态用；建库门面仍是 `ensure_market_db`，不手抄 DDL）。
///
/// 唯一实现：数据浏览器用例造降级/坏表形态（改 `user_version`、DROP TABLE）与其它 webui
/// 读写路径测试共用，避免每个 TU 各抄一份 sqlite3_exec 包装（#698 审查收敛）。
/// @return 空串 = 成功；否则为可直接放进断言消息的错误描述
[[nodiscard]] inline std::string exec_sql(const std::string& db_path, const std::string& sql) {
    sqlite3* db = nullptr;
    if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) {
        const std::string error = db != nullptr ? sqlite3_errmsg(db) : "open failed";
        if (db != nullptr) {
            sqlite3_close(db);
        }
        return error;
    }
    char* message = nullptr;
    const int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &message);
    std::string error;
    if (rc != SQLITE_OK) {
        error = message != nullptr ? message : "sql failed";
    }
    sqlite3_free(message);
    sqlite3_close(db);
    return error;
}

/// 一条合约行的构造参数（默认值 = 用例常见形态，只改关心的字段）。
struct MarketInstrumentSeed {
    std::string instrument_id;
    std::string exchange_id = "SHFE";
    std::string product_class = "futures";
    double contract_size = 10.0;
    double step_size = 1.0;
    double price_tick = 0.0;  ///< 精度派生唯一关心的列
    std::string gateway = "test";
};

/// 往行情库写一行合约（列清单**只此一处**，与行情存储层 `instruments` 的声明序一致；
/// 基准也复用本函数，禁止再抄一份 INSERT 列表）。
/// @return 空串 = 成功；否则为可直接放进断言消息的错误描述
[[nodiscard]] inline std::string insert_market_instrument(const std::string& market_db_path,
                                                          const MarketInstrumentSeed& seed) {
    constexpr const char* kInsertSql =
        "INSERT INTO instruments (instrument_id, exchange_id, product_class, contract_size,"
        " step_size, price_tick, list_date, last_trade_date, updated_at, gateway)"
        " VALUES (?, ?, ?, ?, ?, ?, '1900-01-01', '9999-12-31',"
        " strftime('%Y-%m-%dT%H:%M:%SZ','now'), ?)";
    sqlite3* db = nullptr;
    if (sqlite3_open(market_db_path.c_str(), &db) != SQLITE_OK) {
        const std::string error = db != nullptr ? sqlite3_errmsg(db) : "open failed";
        if (db != nullptr) {
            sqlite3_close(db);
        }
        return error;
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, kInsertSql, -1, &stmt, nullptr) != SQLITE_OK) {
        const std::string error = sqlite3_errmsg(db);
        sqlite3_close(db);
        return error;
    }
    sqlite3_bind_text(stmt, 1, seed.instrument_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, seed.exchange_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, seed.product_class.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_double(stmt, 4, seed.contract_size);
    sqlite3_bind_double(stmt, 5, seed.step_size);
    sqlite3_bind_double(stmt, 6, seed.price_tick);
    sqlite3_bind_text(stmt, 7, seed.gateway.c_str(), -1, SQLITE_TRANSIENT);
    const int step = sqlite3_step(stmt);
    std::string error;
    if (step != SQLITE_DONE) {
        error = sqlite3_errmsg(db);
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return error;
}

}  // namespace dztrader::test

#endif  // DZTRADER_WEBUI_TESTS_TD_MARKET_DB_FIXTURE_H_
