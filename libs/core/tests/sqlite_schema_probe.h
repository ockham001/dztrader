#ifndef DZTRADER_CORE_TESTS_SQLITE_SCHEMA_PROBE_H_
#define DZTRADER_CORE_TESTS_SQLITE_SCHEMA_PROBE_H_

/**
 * @file sqlite_schema_probe.h
 * @brief 真 SQLite 库 schema 形态的**只读探针**（PRAGMA 读取），store 层 schema 用例共用
 *
 * 为什么共享（`docs/unit-test-standard.md` §5.2/§5.4）：`dztdstore` 与 `dzmarketstore` 的
 * schema 用例都要「把建库门面建出来的**真库**形态读回来，逐列/逐索引对照声明」，逐份复制
 * 即重复基建（#284 的同一教训）。本头只包 PRAGMA 读取：**不含 gtest 断言、不含任何具体库的
 * 表名/列名期望值**——那些由各用例自己写，否则 helper 与被测代码一起错就测不出来。
 *
 * 依赖：SQLiteCpp（include 方须自行链接）。`dztdstore` / `dzmarketstore` 的 PUBLIC 依赖
 * 已传递 SQLiteCpp，两个使用方无需新增链接项；本头**不依赖 dzcore**（与 `test_temp_dir.h`
 * 同一条「叶子库测试复用件零模块依赖」纪律）。
 *
 * 只读纪律：所有函数都以 `SQLite::OPEN_READONLY` 打开（读不到就由调用方 ASSERT 失败），
 * **绝不顺手把缺的库/表建出来**——那会让「声明漂移」用例在自己制造的库上假绿。
 */
#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <algorithm>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dztrader::test {

/// `PRAGMA table_info` 的列信息子集（name / type / notnull / dflt_value）
struct ColumnInfo {
    std::string name;
    std::string type;
    bool not_null = false;
    std::string default_sql;
};

/// 表的列名（PRAGMA table_info 的声明序）
[[nodiscard]] inline std::vector<std::string> table_columns(const std::filesystem::path& path,
                                                            const std::string& table) {
    SQLite::Database db(path.string(), SQLite::OPEN_READONLY);
    SQLite::Statement query(db, "PRAGMA table_info(" + table + ")");
    std::vector<std::string> columns;
    while (query.executeStep()) {
        columns.push_back(query.getColumn(1).getString());
    }
    return columns;
}

/// 表的列信息（类型 / NOT NULL / DEFAULT；声明序）
[[nodiscard]] inline std::vector<ColumnInfo> table_column_info(const std::filesystem::path& path,
                                                               const std::string& table) {
    SQLite::Database db(path.string(), SQLite::OPEN_READONLY);
    SQLite::Statement query(db, "PRAGMA table_info(" + table + ")");
    std::vector<ColumnInfo> columns;
    while (query.executeStep()) {
        ColumnInfo info;
        info.name = query.getColumn(1).getString();
        info.type = query.getColumn(2).getString();
        info.not_null = query.getColumn(3).getInt() != 0;
        info.default_sql = query.getColumn(4).isNull() ? "" : query.getColumn(4).getString();
        columns.push_back(std::move(info));
    }
    return columns;
}

/// 某索引的列序（PRAGMA index_info 的 seqno 序）
[[nodiscard]] inline std::vector<std::string> index_columns(const std::filesystem::path& path,
                                                            std::string_view index_name) {
    SQLite::Database db(path.string(), SQLite::OPEN_READONLY);
    SQLite::Statement query(db, "PRAGMA index_info(" + std::string(index_name) + ")");
    std::vector<std::pair<int, std::string>> keyed;
    while (query.executeStep()) {
        keyed.emplace_back(query.getColumn(0).getInt(), query.getColumn(2).getString());
    }
    std::sort(keyed.begin(), keyed.end());
    std::vector<std::string> columns;
    columns.reserve(keyed.size());
    for (const auto& [seqno, name] : keyed) {
        (void)seqno;
        columns.push_back(name);
    }
    return columns;
}

/// 主键列（PRAGMA table_info 的 pk 列 > 0，按声明序）
[[nodiscard]] inline std::vector<std::string> primary_key_columns(const std::filesystem::path& path,
                                                                  const std::string& table) {
    SQLite::Database db(path.string(), SQLite::OPEN_READONLY);
    SQLite::Statement query(db, "PRAGMA table_info(" + table + ")");
    std::vector<std::pair<int, std::string>> keyed;
    while (query.executeStep()) {
        const int position = query.getColumn(5).getInt();
        if (position > 0) {
            keyed.emplace_back(position, query.getColumn(1).getString());
        }
    }
    std::sort(keyed.begin(), keyed.end());
    std::vector<std::string> columns;
    columns.reserve(keyed.size());
    for (const auto& [position, name] : keyed) {
        (void)position;
        columns.push_back(name);
    }
    return columns;
}

/// 表的全部索引名（不含 PK 自动索引 `sqlite_autoindex_*`）
[[nodiscard]] inline std::set<std::string> index_names(const std::filesystem::path& path,
                                                       const std::string& table) {
    SQLite::Database db(path.string(), SQLite::OPEN_READONLY);
    SQLite::Statement list(db, "PRAGMA index_list(" + table + ")");
    std::set<std::string> names;
    while (list.executeStep()) {
        const std::string name = list.getColumn(1).getString();
        if (name.rfind("sqlite_autoindex", 0) != 0) {
            names.insert(name);
        }
    }
    return names;
}

/// 索引的建索引 SQL 原文（`sqlite_master.sql`；不存在返回空串）
[[nodiscard]] inline std::string index_sql(const std::filesystem::path& path,
                                           std::string_view index_name) {
    SQLite::Database db(path.string(), SQLite::OPEN_READONLY);
    SQLite::Statement query(db, "SELECT sql FROM sqlite_master WHERE type='index' AND name=?");
    query.bind(1, std::string(index_name));
    return query.executeStep() ? query.getColumn(0).getString() : "";
}

/// 表的全部唯一键签名（含 PK 自动索引；字段序敏感，排序后集合比较）
[[nodiscard]] inline std::vector<std::string> unique_key_signatures(
    const std::filesystem::path& path, const std::string& table) {
    SQLite::Database db(path.string(), SQLite::OPEN_READONLY);
    std::vector<std::string> signatures;
    {
        SQLite::Statement list(db, "PRAGMA index_list(" + table + ")");
        std::vector<std::string> unique_indexes;
        while (list.executeStep()) {
            const std::string name = list.getColumn(1).getString();
            if (list.getColumn(2).getInt() == 0 || name.rfind("sqlite_autoindex", 0) == 0) {
                continue;  // 非 unique / PK 自动索引（PK 由 primary_key_columns 单独断言）
            }
            unique_indexes.push_back(name);
        }
        for (const std::string& index : unique_indexes) {
            SQLite::Statement info(db, "PRAGMA index_info(" + index + ")");
            std::vector<std::pair<int, std::string>> keyed;
            while (info.executeStep()) {
                keyed.emplace_back(info.getColumn(0).getInt(), info.getColumn(2).getString());
            }
            std::sort(keyed.begin(), keyed.end());
            std::string signature;
            for (const auto& [seq, name] : keyed) {
                (void)seq;
                if (!signature.empty()) {
                    signature += ", ";
                }
                signature += name;
            }
            signatures.push_back(signature);
        }
    }
    std::sort(signatures.begin(), signatures.end());
    return signatures;
}

}  // namespace dztrader::test

#endif  // DZTRADER_CORE_TESTS_SQLITE_SCHEMA_PROBE_H_
