#ifndef DZTRADER_MARKETSTORE_TESTS_SQLITE_PROBE_H_
#define DZTRADER_MARKETSTORE_TESTS_SQLITE_PROBE_H_

/**
 * @file sqlite_probe.h
 * @brief marketstore 测试的 sqlite3 连接守卫与标量查询（`dzmarketstore` 自己的全部用例共用）
 *
 * 为什么是共享头而不是各用例内联一份（`docs/unit-test-standard.md` §5.2/§5.4）：这些工具被
 * 两个以上测试 `.cpp` 使用（`trading_sessions_test` / `market_db_test`），逐份复制即
 * 「重复基建」。本头**不依赖 gtest**，只包 sqlite3 C API，因此任何测试目标都能直接用。
 *
 * 只放「读库形态」的工具，不放任何被测语义（表名/列名/种子期望值由各用例自己写）——
 * 否则 helper 与被测代码一起错就测不出来（`trading_sessions_test` 原有的警戒）。
 */

#include <sqlite3.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace dztrader::marketstore::test {

/// sqlite3 连接守卫（打开失败保持空态，由调用方 ASSERT；析构 close）
///
/// 默认旗标与 `sqlite3_open()` 等价（读写 + 建库），这样「建表/播种」用例传路径即可；
/// 只读断言显式传 `SQLITE_OPEN_READONLY`，不会误改被测库。
class SqliteDb {
public:
    explicit SqliteDb(const std::filesystem::path& path,
                      int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE) {
        if (sqlite3_open_v2(path.string().c_str(), &db_, flags, nullptr) != SQLITE_OK) {
            sqlite3_close(db_);
            db_ = nullptr;
        }
    }
    ~SqliteDb() {
        if (db_ != nullptr) {
            sqlite3_close(db_);
        }
    }
    SqliteDb(const SqliteDb&) = delete;
    SqliteDb& operator=(const SqliteDb&) = delete;

    [[nodiscard]] sqlite3* get() const noexcept { return db_; }
    [[nodiscard]] bool ok() const noexcept { return db_ != nullptr; }

private:
    sqlite3* db_ = nullptr;
};

/// 一个标量查询结果（int / text 两用；空结果 `has_value=false`）
struct Scalar {
    bool has_value = false;
    std::int64_t integer = 0;
    std::string text;
};

/// 执行一条返回单列的查询（prepare 失败返回空 `Scalar`）
[[nodiscard]] inline Scalar query_scalar(sqlite3* db, const std::string& sql) {
    Scalar out;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        return out;
    }
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        out.has_value = true;
        out.integer = sqlite3_column_int64(stmt, 0);
        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        out.text = text != nullptr ? std::string(text) : std::string{};
    }
    sqlite3_finalize(stmt);
    return out;
}

/// `query_scalar` 的整数形态（空结果 -1，便于与「0 行」区分）
[[nodiscard]] inline std::int64_t query_count(sqlite3* db, const std::string& sql) {
    const Scalar value = query_scalar(db, sql);
    return value.has_value ? value.integer : -1;
}

/// 表是否存在
[[nodiscard]] inline bool table_exists(sqlite3* db, std::string_view name) {
    return query_count(db, std::string("SELECT COUNT(*) FROM sqlite_master WHERE type='table' "
                                       "AND name='") +
                               std::string(name) + "'") == 1;
}

/// 执行一条无结果 SQL，返回 sqlite 结果码
inline int exec_sql(sqlite3* db, const std::string& sql) {
    return sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr);
}

}  // namespace dztrader::marketstore::test

#endif  // DZTRADER_MARKETSTORE_TESTS_SQLITE_PROBE_H_
