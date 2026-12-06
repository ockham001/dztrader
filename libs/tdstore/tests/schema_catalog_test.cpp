#include <gtest/gtest.h>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Statement.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <dztrader/tdstore/schema_catalog.h>
#include <dztrader/tdstore/trade_db.h>

#include "test_temp_dir.h"

namespace dztrader::tdstore {
namespace {

std::vector<std::string> table_columns(const std::filesystem::path& path,
                                       const std::string& table) {
    SQLite::Database db(path.string(), SQLite::OPEN_READONLY);
    SQLite::Statement query(db, "PRAGMA table_info(" + table + ")");
    std::vector<std::string> columns;
    while (query.executeStep()) {
        columns.push_back(query.getColumn(1).getString());
    }
    return columns;
}

/// PRAGMA table_info 的列信息子集（type / notnull / dflt_value）
struct ColumnInfo {
    std::string name;
    std::string type;
    bool not_null = false;
    std::string default_sql;
};

std::vector<ColumnInfo> table_column_info(const std::filesystem::path& path,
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
std::vector<std::string> index_columns(const std::filesystem::path& path,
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
std::vector<std::string> primary_key_columns(const std::filesystem::path& path,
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
        columns.push_back(name);
    }
    return columns;
}

/// 全部唯一键签名（含 PK 自动索引；字段序敏感，排序后集合比较）
std::vector<std::string> unique_key_signatures(const std::filesystem::path& path,
                                               const std::string& table) {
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

std::set<std::string> index_names(const std::filesystem::path& path, const std::string& table) {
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

std::string index_sql(const std::filesystem::path& path, std::string_view index_name) {
    SQLite::Database db(path.string(), SQLite::OPEN_READONLY);
    SQLite::Statement query(db, "SELECT sql FROM sqlite_master WHERE type='index' AND name=?");
    query.bind(1, std::string(index_name));
    return query.executeStep() ? query.getColumn(0).getString() : "";
}

std::vector<std::string> declared_columns(const TableSchema& schema) {
    std::vector<std::string> columns;
    columns.reserve(schema.columns.size());
    for (const ColumnSchema& column : schema.columns) {
        columns.emplace_back(column.name);
    }
    return columns;
}

std::vector<std::string> business_key_names(const TableSchema& table) {
    std::vector<std::string> names;
    for (const std::string_view column : business_key_columns(table)) {
        names.emplace_back(column);
    }
    return names;
}

std::string join_columns(const std::vector<std::string>& columns) {
    std::string joined;
    for (const std::string& column : columns) {
        if (!joined.empty()) {
            joined += ", ";
        }
        joined += column;
    }
    return joined;
}

bool is_key_column(std::span<const std::string_view> key_columns, std::string_view column) {
    return std::find(key_columns.begin(), key_columns.end(), column) != key_columns.end();
}

/// 按列类型绑定一行确定性测试值：键列取固定值（两次写入同键），非键列随 generation 变化。
void bind_upsert_row(SQLite::Statement& stmt, const TableSchema& table, int64_t generation) {
    const std::span<const std::string_view> key_columns = business_key_columns(table);
    for (const ColumnSchema& column : table.columns) {
        const std::string name = ":" + std::string(column.name);
        const bool key = is_key_column(key_columns, column.name);
        switch (column.type) {
            case ColumnType::Integer:
                stmt.bind(name, key ? static_cast<int64_t>(7) : generation);
                break;
            case ColumnType::Real:
                stmt.bind(name, key ? 7.5 : static_cast<double>(generation) + 0.25);
                break;
            case ColumnType::Text:
                stmt.bind(name, key ? std::string("key_") + std::string(column.name)
                                    : std::string(column.name) + "_g" + std::to_string(generation));
                break;
        }
    }
}

void execute_upsert(SQLite::Database& db, const TableSchema& table, int64_t generation) {
    SQLite::Statement stmt(db, build_upsert_sql(table));
    bind_upsert_row(stmt, table, generation);
    stmt.exec();
}

const ColumnSchema* first_non_key_column(const TableSchema& table) {
    const std::span<const std::string_view> key_columns = business_key_columns(table);
    for (const ColumnSchema& column : table.columns) {
        if (!is_key_column(key_columns, column.name)) {
            return &column;
        }
    }
    return nullptr;
}

/// 同键写两次（非键列值不同）：第二次必须覆盖而非新增。
void expect_upsert_overwrites(SQLite::Database& db, const TableSchema& table) {
    execute_upsert(db, table, 1);
    execute_upsert(db, table, 2);

    SQLite::Statement count(db, "SELECT COUNT(*) FROM \"" + std::string(table.name) + "\"");
    ASSERT_TRUE(count.executeStep()) << "table=" << table.name;
    EXPECT_EQ(count.getColumn(0).getInt(), 1)
        << "upsert created a duplicate row: table=" << table.name;

    const ColumnSchema* updated = first_non_key_column(table);
    ASSERT_NE(updated, nullptr) << "table=" << table.name;
    SQLite::Statement select(db, "SELECT \"" + std::string(updated->name) + "\" FROM \"" +
                                     std::string(table.name) + "\"");
    ASSERT_TRUE(select.executeStep()) << "table=" << table.name;
    switch (updated->type) {
        case ColumnType::Integer:
            EXPECT_EQ(select.getColumn(0).getInt64(), 2) << "table=" << table.name;
            break;
        case ColumnType::Real:
            EXPECT_DOUBLE_EQ(select.getColumn(0).getDouble(), 2.25) << "table=" << table.name;
            break;
        case ColumnType::Text:
            EXPECT_EQ(select.getColumn(0).getString(), std::string(updated->name) + "_g2")
                << "table=" << table.name;
            break;
    }
}

// ============================================================================
// upsert SQL 结构契约（ADR 0071 决策 7）：SQL 是 schema 声明的机械投影，断言**结构**
// 而不是字面量——schema 增删列时本文件不用重抄 SQL。四件事全部从 `TableSchema` 机械
// 派生，不写死任何列名：
//   1. INSERT 列清单 == 声明列序（`platform_internal` 列同样进 upsert：该标记只影响
//      策略可见投影，不影响写入）
//   2. VALUES 里的 `:列名` 占位符与声明列一一对应（数量与顺序）
//   3. `ON CONFLICT` 目标 == `business_key_columns()`（冲突键只有声明一份）
//   4. `DO UPDATE SET` 覆盖全部非键列、右值 == `excluded."列名"`（漏列 = 冲突时静默不更新）
// 第 3/4 条的期望与生成器同源（都读 `business_key_columns` / 声明列），所以本断言只证明
// 「生成器忠实投影声明」，不能单独证明业务键本身正确：键的独立锚点在同文件的
// `BusinessKeyColumnsMatchDeclaredKeys`（字面钉死）与 `BusinessKeyColumnsMatchDatabaseConstraints`
// （对照真库唯一索引/PK）；列序同样由 `DeclaredColumnsMatchCreatedTables`（对照建库结果）兜底。
// 断言失败必须指名「哪张表、哪一列、什么问题」，不许把两条长 SQL 甩给人肉眼 diff。
// 生成契约：声明列全部进 INSERT、非键列全部进 SET 且右值是 `excluded."列名"`。若将来某列改由
// DB 生成值（「受管列」），生成器与本段断言必须在同一票里一起改（不能只改生成器）。
// ============================================================================

/// 生成器输出的结构回读；`error` 非空 = 格式漂移（回读格式即生成器格式契约）。
struct ParsedUpsertSql {
    std::string table;
    std::vector<std::string> insert_columns;
    std::vector<std::string> value_params;  ///< 含前导冒号
    bool has_conflict_target = false;
    std::vector<std::string> conflict_columns;
    bool do_nothing = false;
    std::vector<std::pair<std::string, std::string>> assignments;  ///< 列名 -> SET 右值原文
    std::string error;
};

/// 回读生成器输出的单遍扫描器：格式不符时记录一条含偏移与剩余文本的错误，不再继续。
class UpsertSqlScanner {
public:
    explicit UpsertSqlScanner(std::string_view sql) noexcept
        : sql_(sql) {}

    [[nodiscard]] bool at_end() const noexcept { return pos_ >= sql_.size(); }
    [[nodiscard]] const std::string& error() const noexcept { return error_; }

    bool expect(std::string_view literal) {
        if (sql_.substr(pos_, literal.size()) != literal) {
            return fail("expected `" + std::string(literal) + "`");
        }
        pos_ += literal.size();
        return true;
    }

    bool consume(std::string_view literal) {
        if (sql_.substr(pos_, literal.size()) != literal) {
            return false;
        }
        pos_ += literal.size();
        return true;
    }

    bool fail(std::string message) {
        if (error_.empty()) {
            error_ = "at offset " + std::to_string(pos_) + ": " + std::move(message) +
                     " (remaining sql: `" + std::string(sql_.substr(pos_, kRemainingSnippet)) +
                     "`)";
        }
        return false;
    }

    bool read_quoted(std::string& out) {
        if (pos_ >= sql_.size() || sql_[pos_] != '"') {
            return fail("expected double-quoted identifier");
        }
        const size_t close = sql_.find('"', pos_ + 1);
        if (close == std::string_view::npos) {
            return fail("unterminated double-quoted identifier");
        }
        out.assign(sql_.substr(pos_ + 1, close - pos_ - 1));
        pos_ = close + 1;
        return true;
    }

    bool read_quoted_list(std::vector<std::string>& out) {
        do {
            std::string item;
            if (!read_quoted(item)) {
                return false;
            }
            out.push_back(std::move(item));
        } while (consume(", "));
        return true;
    }

    bool read_param_list(std::vector<std::string>& out) {
        do {
            if (pos_ >= sql_.size() || sql_[pos_] != ':') {
                return fail("expected `:`-prefixed parameter name");
            }
            size_t end = pos_ + 1;
            while (end < sql_.size() &&
                   (std::isalnum(static_cast<unsigned char>(sql_[end])) != 0 || sql_[end] == '_')) {
                ++end;
            }
            if (end == pos_ + 1) {
                return fail("expected parameter name after `:`");
            }
            out.emplace_back(sql_.substr(pos_, end - pos_));
            pos_ = end;
        } while (consume(", "));
        return true;
    }

    bool read_assignments(std::vector<std::pair<std::string, std::string>>& out) {
        while (true) {
            std::string column;
            if (!read_quoted(column)) {
                return false;
            }
            if (!expect("=")) {
                return false;
            }
            // 右值到下一个 `, ` 或串尾：生成器右值（excluded."列名"）不含该分隔串
            const size_t separator = sql_.find(", ", pos_);
            const size_t end = separator == std::string_view::npos ? sql_.size() : separator;
            out.emplace_back(std::move(column), std::string(sql_.substr(pos_, end - pos_)));
            pos_ = end;
            if (separator == std::string_view::npos) {
                return true;
            }
            pos_ += 2;
        }
    }

private:
    static constexpr size_t kRemainingSnippet = 80;

    std::string_view sql_;
    size_t pos_ = 0;
    std::string error_;
};

ParsedUpsertSql parse_upsert_sql(std::string_view sql) {
    ParsedUpsertSql parsed;
    UpsertSqlScanner scanner(sql);
    bool ok = scanner.expect("INSERT INTO ");
    if (ok) {
        ok = scanner.read_quoted(parsed.table);
    }
    if (ok) {
        ok = scanner.expect(" (");
    }
    if (ok) {
        ok = scanner.read_quoted_list(parsed.insert_columns);
    }
    if (ok) {
        ok = scanner.expect(") VALUES (");
    }
    if (ok) {
        ok = scanner.read_param_list(parsed.value_params);
    }
    if (ok) {
        ok = scanner.expect(")");
    }
    if (ok && !scanner.at_end()) {
        parsed.has_conflict_target = true;
        ok = scanner.expect(" ON CONFLICT (");
        if (ok) {
            ok = scanner.read_quoted_list(parsed.conflict_columns);
        }
        if (ok) {
            ok = scanner.expect(") DO ");
        }
        if (ok) {
            if (scanner.consume("NOTHING")) {
                parsed.do_nothing = true;
            } else if (scanner.consume("UPDATE SET ")) {
                ok = scanner.read_assignments(parsed.assignments);
            } else {
                ok = scanner.fail("expected `NOTHING` or `UPDATE SET `");
            }
        }
    }
    if (ok && !scanner.at_end()) {
        ok = scanner.fail("unexpected trailing text");
    }
    if (!ok) {
        parsed.error = scanner.error();
    }
    return parsed;
}

std::string with_table(std::string_view table, std::string detail) {
    std::string message(table);
    message += ": ";
    message += std::move(detail);
    return message;
}

/// 有序列序列比对：报「缺列 / 多列 / 数量 / 顺序」，每条都带表名与列名。
void report_sequence_mismatch(std::vector<std::string>& problems,
                              std::string_view table,
                              std::string_view what,
                              const std::vector<std::string>& expected,
                              const std::vector<std::string>& actual) {
    if (expected == actual) {
        return;
    }
    if (expected.size() != actual.size()) {
        problems.push_back(with_table(
            table, std::string(what) + " has " + std::to_string(actual.size()) +
                       " entries but declaration has " + std::to_string(expected.size())));
    }
    for (const std::string& column : expected) {
        if (std::find(actual.begin(), actual.end(), column) == actual.end()) {
            problems.push_back(
                with_table(table, std::string(what) + " is missing column `" + column + "`"));
        }
    }
    for (const std::string& column : actual) {
        if (std::find(expected.begin(), expected.end(), column) == expected.end()) {
            problems.push_back(with_table(
                table, std::string(what) + " contains unexpected column `" + column + "`"));
        }
    }
    std::vector<std::string> sorted_expected = expected;
    std::vector<std::string> sorted_actual = actual;
    std::sort(sorted_expected.begin(), sorted_expected.end());
    std::sort(sorted_actual.begin(), sorted_actual.end());
    if (sorted_expected != sorted_actual) {
        return;  // 列集合不同：缺失/多余已单独报，不再报顺序
    }
    for (size_t i = 0; i < expected.size(); ++i) {
        if (expected[i] == actual[i]) {
            continue;
        }
        problems.push_back(with_table(table, std::string(what) + " order differs at position " +
                                                 std::to_string(i + 1) + ": sql has `" + actual[i] +
                                                 "` but declaration has `" + expected[i] + "`"));
        break;
    }
}

/// 生成 SQL 的全部结构问题（空 = 符合声明）。四件事各一组检查。
std::vector<std::string> upsert_sql_problems(const TableSchema& table, std::string_view sql) {
    const ParsedUpsertSql parsed = parse_upsert_sql(sql);
    if (!parsed.error.empty()) {
        return {with_table(table.name, "generated upsert sql is malformed " + parsed.error)};
    }

    std::vector<std::string> problems;
    if (parsed.table != table.name) {
        problems.push_back(
            with_table(table.name, "generated upsert sql targets table `" + parsed.table + "`"));
    }

    const std::vector<std::string> declared = declared_columns(table);

    // 1. INSERT 列清单 == 声明列序
    report_sequence_mismatch(problems, table.name, "INSERT column list", declared,
                             parsed.insert_columns);

    // 2. VALUES 的 :param 与声明列一一对应（命名参数是绑定与列序的同一份真相）
    std::vector<std::string> expected_params;
    expected_params.reserve(declared.size());
    for (const std::string& column : declared) {
        expected_params.push_back(":" + column);
    }
    report_sequence_mismatch(problems, table.name, "VALUES parameter list", expected_params,
                             parsed.value_params);

    // 3. ON CONFLICT 目标 == business_key_columns()
    const std::span<const std::string_view> key_span = business_key_columns(table);
    const std::vector<std::string> key_columns = business_key_names(table);
    if (key_columns.empty()) {
        if (parsed.has_conflict_target) {
            problems.push_back(with_table(
                table.name,
                "table declares no business key but generated upsert sql has an `ON CONFLICT`"));
        }
    } else if (!parsed.has_conflict_target) {
        problems.push_back(with_table(
            table.name,
            "missing `ON CONFLICT` target for business key (" + join_columns(key_columns) + ")"));
    } else {
        report_sequence_mismatch(problems, table.name, "ON CONFLICT target", key_columns,
                                 parsed.conflict_columns);
    }

    // 4. DO UPDATE SET 覆盖全部非键列，右值 == excluded."列名"
    if (key_columns.empty()) {
        if (parsed.do_nothing || !parsed.assignments.empty()) {
            problems.push_back(with_table(
                table.name,
                "table declares no business key but generated upsert sql has a conflict action"));
        }
        return problems;
    }
    if (key_columns.size() == table.columns.size()) {
        if (!parsed.do_nothing) {
            problems.push_back(with_table(table.name,
                                          "all declared columns are business keys but "
                                          "generated upsert sql does not use "
                                          "`DO NOTHING`"));
        }
        return problems;
    }
    if (parsed.do_nothing) {
        problems.push_back(with_table(table.name,
                                      "generated upsert sql uses `DO NOTHING` but the "
                                      "table has updatable non-key columns"));
    }
    std::vector<std::string> assigned;
    assigned.reserve(parsed.assignments.size());
    for (const auto& [column, rhs] : parsed.assignments) {
        assigned.push_back(column);
    }
    for (const ColumnSchema& column : table.columns) {
        if (is_key_column(key_span, column.name)) {
            continue;
        }
        const std::string name(column.name);
        if (std::find(assigned.begin(), assigned.end(), name) == assigned.end()) {
            problems.push_back(
                with_table(table.name, "DO UPDATE SET is missing non-key column `" + name + "`"));
        } else if (std::count(assigned.begin(), assigned.end(), name) > 1) {
            problems.push_back(with_table(
                table.name, "DO UPDATE SET assigns column `" + name + "` more than once"));
        }
    }
    for (const auto& [column, rhs] : parsed.assignments) {
        if (is_key_column(key_span, column)) {
            problems.push_back(with_table(
                table.name, "DO UPDATE SET assigns business-key column `" + column + "`"));
            continue;
        }
        const std::string expected_rhs = "excluded.\"" + column + "\"";
        if (rhs != expected_rhs) {
            problems.push_back(with_table(table.name, "DO UPDATE SET for column `" + column +
                                                          "` has expression `" + rhs +
                                                          "` but expected `" + expected_rhs + "`"));
        }
    }
    return problems;
}

std::string render_problems(const std::vector<std::string>& problems) {
    std::string rendered;
    for (const std::string& problem : problems) {
        rendered += "\n  - ";
        rendered += problem;
    }
    return rendered;
}

/// 断言失败信息里出现指定**整句**（表名 + 列名 + 问题同在一行）——只断子串容易恒真。
void expect_problem_line(const std::vector<std::string>& problems, const std::string& expected) {
    const std::string rendered = render_problems(problems);
    EXPECT_NE(rendered.find(expected), std::string::npos)
        << "missing failure line: `" << expected << "`\nactual problem list:" << rendered;
}

class SchemaCatalogTest : public ::testing::Test {
protected:
    void SetUp() override {
        path_ = dztrader::test::unique_temp_path("dz_trade_db_schema", "db");
        const TradeDbInitReport report = ensure_trade_db(path_);
        ASSERT_EQ(report.status, TradeDbInitReport::Status::Created);
        // #645 起 `instruments` 不属于 `trade.db`（声明仍在 tdstore，物理落点是 market.db）：
        // 该表的 DDL/结构用例在独立临时库上用 `build_table_ddl(instruments_schema())` 建出，
        // 与交易库解耦；声明迁入行情存储层（#646）后这些用例随声明一起搬走。
        instruments_path_ = dztrader::test::unique_temp_path("dz_instruments_schema", "db");
        SQLite::Database instruments(instruments_path_.string(),
                                     SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        instruments.exec(build_table_ddl(instruments_schema()));
    }
    void TearDown() override {
        std::filesystem::remove(path_);
        std::filesystem::remove(instruments_path_);
    }

    std::filesystem::path path_;
    std::filesystem::path instruments_path_;
};

TEST_F(SchemaCatalogTest, DeclaredColumnsMatchCreatedTables) {
    const TableSchema* cases[] = {&orders_schema(), &trades_schema(), &positions_schema(),
                                  &trading_accounts_schema()};
    for (const TableSchema* schema : cases) {
        EXPECT_EQ(declared_columns(*schema), table_columns(path_, std::string(schema->name)))
            << "schema drift: table=" << schema->name;
    }
    EXPECT_EQ(declared_columns(instruments_schema()),
              table_columns(instruments_path_, "instruments"))
        << "schema drift: table=instruments";
}

TEST_F(SchemaCatalogTest, SchemaVersionAndTables) {
    SQLite::Database db(path_.string(), SQLite::OPEN_READONLY);
    EXPECT_EQ(db.execAndGet("PRAGMA user_version").getInt(), kTdSchemaVersion);
    SQLite::Statement query(db,
                            "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name IN "
                            "('orders','trades','positions','trading_accounts')");
    ASSERT_TRUE(query.executeStep());
    EXPECT_EQ(query.getColumn(0).getInt(), 4);
    // AC（#645）：trade.db 中不存在 `instruments` 表（版本升位触发重建后也如此）
    EXPECT_EQ(db.execAndGet("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND "
                            "name='instruments'")
                  .getInt(),
              0);
}

TEST_F(SchemaCatalogTest, OrdersColumnsAndKeys) {
    const std::vector<std::string> expected = {
        "account_id",  "date",      "order_id",        "strategy_id", "instrument_id",
        "exchange_id", "direction", "position_effect", "price_type",  "status",
        "price",       "volume",    "volume_traded",   "remark",      "time",
        "avg_price",   "seq",       "gateway",         "ext"};
    EXPECT_EQ(table_columns(path_, "orders"), expected);
    EXPECT_TRUE(primary_key_columns(path_, "orders").empty());
    const std::vector<std::string> signed_keys = unique_key_signatures(path_, "orders");
    ASSERT_EQ(signed_keys.size(), 1u);
    EXPECT_EQ(signed_keys[0], "account_id, date, order_id");
}

TEST_F(SchemaCatalogTest, TradesColumnsAndKeys) {
    const std::vector<std::string> expected = {
        "account_id",    "date",        "trade_id",  "order_id",        "strategy_id",
        "instrument_id", "exchange_id", "direction", "position_effect", "price",
        "volume",        "time",        "seq",       "gateway",         "ext"};
    EXPECT_EQ(table_columns(path_, "trades"), expected);
    const std::vector<std::string> signed_keys = unique_key_signatures(path_, "trades");
    ASSERT_EQ(signed_keys.size(), 1u);
    EXPECT_EQ(signed_keys[0], "account_id, date, exchange_id, trade_id");
}

TEST_F(SchemaCatalogTest, PositionsColumnsAndKeys) {
    const std::vector<std::string> expected = {
        "account_id", "date",   "instrument_id", "exchange_id",
        "direction",  "volume", "frozen_volume", "today_volume",
        "yd_volume",  "price",  "seq",           "gateway",
        "ext"};
    EXPECT_EQ(table_columns(path_, "positions"), expected);
    const std::vector<std::string> signed_keys = unique_key_signatures(path_, "positions");
    ASSERT_EQ(signed_keys.size(), 1u);
    EXPECT_EQ(signed_keys[0], "account_id, date, instrument_id, direction");
}

TEST_F(SchemaCatalogTest, TradingAccountsColumnsAndKeys) {
    const std::vector<std::string> expected = {
        "account_id",     "date",    "balance",  "available", "frozen",  "commission", "margin",
        "withdraw_quota", "deposit", "withdraw", "seq",       "gateway", "ext"};
    EXPECT_EQ(table_columns(path_, "trading_accounts"), expected);
    EXPECT_EQ(primary_key_columns(path_, "trading_accounts"),
              (std::vector<std::string>{"account_id", "date"}));
    EXPECT_TRUE(unique_key_signatures(path_, "trading_accounts").empty());
}

TEST_F(SchemaCatalogTest, InstrumentsColumnsTypesAndNullability) {
    // 契约 instrument §4（schema v2 / ADR 0071）：15 列、逐列类型与 NOT NULL。
    const std::vector<std::string> expected = {
        "instrument_id", "exchange_id",   "instrument_name", "product_class", "product_id",
        "contract_size", "step_size",     "price_tick",      "list_date",     "last_trade_date",
        "option_type",   "option_strike", "underlying_id",   "updated_at",    "gateway"};
    EXPECT_EQ(table_columns(instruments_path_, "instruments"), expected);

    struct ExpectedColumn {
        std::string_view name;
        std::string_view type;
        bool not_null;
    };
    const ExpectedColumn kExpected[] = {
        {"instrument_id", "TEXT", true},    {"exchange_id", "TEXT", true},
        {"instrument_name", "TEXT", false}, {"product_class", "TEXT", true},
        {"product_id", "TEXT", false},      {"contract_size", "REAL", true},
        {"step_size", "REAL", true},        {"price_tick", "REAL", true},
        {"list_date", "TEXT", true},        {"last_trade_date", "TEXT", true},
        {"option_type", "TEXT", false},     {"option_strike", "REAL", false},
        {"underlying_id", "TEXT", false},   {"updated_at", "TEXT", true},
        {"gateway", "TEXT", true},
    };
    const std::vector<ColumnInfo> columns = table_column_info(instruments_path_, "instruments");
    ASSERT_EQ(columns.size(), std::size(kExpected));
    for (std::size_t i = 0; i < std::size(kExpected); ++i) {
        SCOPED_TRACE(kExpected[i].name);
        EXPECT_EQ(columns[i].name, kExpected[i].name);
        EXPECT_EQ(columns[i].type, kExpected[i].type);
        EXPECT_EQ(columns[i].not_null, kExpected[i].not_null);
    }

    // instrument_id 是单列主键（SQLite 的 TEXT PK 默认允许 NULL，DDL 必须显式 NOT NULL）
    EXPECT_EQ(primary_key_columns(instruments_path_, "instruments"),
              (std::vector<std::string>{"instrument_id"}));

    // updated_at 的 DEFAULT 是 UTC ISO8601（手工插入不写该列时的兜底，契约 §4）。
    const auto updated_at =
        std::find_if(columns.begin(), columns.end(),
                     [](const ColumnInfo& column) { return column.name == "updated_at"; });
    ASSERT_NE(updated_at, columns.end());
    EXPECT_NE(updated_at->default_sql.find("strftime"), std::string::npos)
        << "default: " << updated_at->default_sql;
    EXPECT_NE(updated_at->default_sql.find("%Y-%m-%dT%H:%M:%SZ"), std::string::npos)
        << "default: " << updated_at->default_sql;
}

TEST_F(SchemaCatalogTest, InstrumentsRemovedLegacyColumnsAbsent) {
    // 契约 instrument §8：v2 删除 14 列；6 个改名列的旧名同样不得残留。
    const std::vector<std::string> columns = table_columns(instruments_path_, "instruments");
    const char* dropped[] = {
        "symbol",
        "settle_cycle",
        "settlement_method",
        "is_inverse",
        "currency",
        "base_asset",
        "min_limit_order_volume",
        "max_limit_order_volume",
        "option_exercise_style",
        "option_series",
        "update_day",
        "min_market_order_volume",
        "max_market_order_volume",
        "underlying_multiple",
        // 改名前的旧列名
        "name",
        "product_code",
        "volume_multiple",
        "volume_step",
        "listed_date",
        "delisted_date",
    };
    for (const char* column : dropped) {
        EXPECT_EQ(std::find(columns.begin(), columns.end(), column), columns.end())
            << "legacy column still present: instruments." << column;
    }
}

TEST_F(SchemaCatalogTest, InstrumentsIndexesDeclaredPerSpec) {
    // 契约 instrument §7：4 个查询维度各一个索引；exchange_id 选择性太低不建索引。
    EXPECT_EQ(
        index_names(instruments_path_, "instruments"),
        (std::set<std::string>{"idx_instruments_list_date", "idx_instruments_product_id",
                               "idx_instruments_underlying_id", "idx_instruments_product_class"}));
    EXPECT_EQ(index_columns(instruments_path_, "idx_instruments_list_date"),
              (std::vector<std::string>{"list_date"}));
    EXPECT_EQ(index_columns(instruments_path_, "idx_instruments_product_id"),
              (std::vector<std::string>{"product_id"}));
    EXPECT_EQ(index_columns(instruments_path_, "idx_instruments_underlying_id"),
              (std::vector<std::string>{"underlying_id"}));
    EXPECT_EQ(index_columns(instruments_path_, "idx_instruments_product_class"),
              (std::vector<std::string>{"product_class"}));

    // 逐索引断言：没有任何索引以 exchange_id 开头/包含它（AC：exchange_id 无索引）
    for (const char* index : {"idx_instruments_list_date", "idx_instruments_product_id",
                              "idx_instruments_underlying_id", "idx_instruments_product_class"}) {
        const std::vector<std::string> keyed = index_columns(instruments_path_, index);
        EXPECT_EQ(std::find(keyed.begin(), keyed.end(), "exchange_id"), keyed.end())
            << "exchange_id must not be indexed: " << index;
    }
}

TEST_F(SchemaCatalogTest, TradableWindowQueryUsesListDateIndex) {
    // 契约 instrument §7 的「某天可交易」查询形态：`list_date <= :d AND last_trade_date >= :d`。
    // AC（#626）：EXPLAIN QUERY PLAN 必须显示 SEARCH（走索引），不是全表 SCAN。
    SQLite::Database db(instruments_path_.string(), SQLite::OPEN_READONLY);
    SQLite::Statement plan(db,
                           "EXPLAIN QUERY PLAN SELECT instrument_id FROM instruments "
                           "WHERE list_date <= '2026-12-05' AND last_trade_date >= '2026-12-05'");
    std::string details;
    while (plan.executeStep()) {
        details += plan.getColumn(3).getString();
        details += '\n';
    }
    EXPECT_NE(details.find("SEARCH"), std::string::npos) << details;
    EXPECT_NE(details.find("idx_instruments_list_date"), std::string::npos) << details;
}

// 平台内部列（`gateway`/`ext`）必须声明在表尾：`strategy_visible_columns()` 以
// "可见列是声明序的一段前缀"实现（span 直接指向声明本身，不复制），夹在中间的内部列
// 会抛异常。这条不变量把"策略可见列"与声明序绑死（ADR 0044 决策 2/4）。
TEST_F(SchemaCatalogTest, PlatformInternalColumnsAreDeclaredLast) {
    for (const TableSchema& table : tables()) {
        bool seen_internal = false;
        size_t expected_visible = 0;
        for (const ColumnSchema& column : table.columns) {
            if (column.platform_internal) {
                seen_internal = true;
            } else {
                ++expected_visible;
                EXPECT_FALSE(seen_internal) << table.name << ": platform-internal column "
                                            << "precedes visible column `" << column.name << "`";
            }
        }
        // 可见列 = 声明序的一段前缀（因此内部列必须全在表尾）
        const std::span<const ColumnSchema> visible = strategy_visible_columns(table);
        EXPECT_EQ(visible.size(), expected_visible) << table.name;
        for (const ColumnSchema& column : visible) {
            EXPECT_FALSE(column.platform_internal) << table.name << ": " << column.name;
        }
    }
    // 四张交易表各 2 个内部列；instruments 只有表尾的 gateway 是内部列 -> 承诺 14 列
    EXPECT_EQ(strategy_visible_columns(orders_schema()).size(), 17u);
    EXPECT_EQ(strategy_visible_columns(trades_schema()).size(), 13u);
    EXPECT_EQ(strategy_visible_columns(positions_schema()).size(), 11u);
    EXPECT_EQ(strategy_visible_columns(trading_accounts_schema()).size(), 11u);
    EXPECT_EQ(strategy_visible_columns(instruments_schema()).size(), 14u);
}

TEST_F(SchemaCatalogTest, IndexesDeclaredPerSpec) {
    EXPECT_EQ(index_names(path_, "orders"),
              (std::set<std::string>{"uq_orders_key", "idx_orders_order_id", "idx_orders_acct_seq",
                                     "idx_orders_account_date", "idx_orders_sort"}));
    EXPECT_EQ(
        index_names(path_, "trades"),
        (std::set<std::string>{"uq_trades_key", "idx_trades_acct_seq", "idx_trades_account_date",
                               "idx_trades_date_instr", "idx_trades_sort"}));
    EXPECT_EQ(index_names(path_, "positions"),
              (std::set<std::string>{"uq_positions_key", "idx_positions_acct_seq",
                                     "idx_positions_account_date", "idx_positions_date_instr"}));
    EXPECT_EQ(index_names(path_, "trading_accounts"),
              (std::set<std::string>{"idx_taccount_acct_seq", "idx_taccount_account_date"}));
}

TEST_F(SchemaCatalogTest, SortIndexesUse18AnchorExpression) {
    const std::string orders_sort = index_sql(path_, "idx_orders_sort");
    EXPECT_NE(orders_sort.find("(time + 21600) % 86400"), std::string::npos) << orders_sort;
    EXPECT_NE(orders_sort.find("DESC"), std::string::npos) << orders_sort;
    EXPECT_NE(orders_sort.find("order_id"), std::string::npos) << orders_sort;
    const std::string trades_sort = index_sql(path_, "idx_trades_sort");
    EXPECT_NE(trades_sort.find("(time + 21600) % 86400"), std::string::npos) << trades_sort;
    EXPECT_NE(trades_sort.find("trade_id"), std::string::npos) << trades_sort;
}

TEST_F(SchemaCatalogTest, RemovedLegacyColumnsAbsent) {
    const auto orders = table_columns(path_, "orders");
    for (const char* dropped :
         {"trading_day", "id", "order_ref", "external_order_id", "is_external", "volume_canceled",
          "insert_time", "update_time", "error_id", "error_msg"}) {
        EXPECT_EQ(std::find(orders.begin(), orders.end(), dropped), orders.end())
            << "legacy column still present: orders." << dropped;
    }
    const auto trades = table_columns(path_, "trades");
    for (const char* dropped : {"trading_day", "id", "trade_date", "commission"}) {
        EXPECT_EQ(std::find(trades.begin(), trades.end(), dropped), trades.end())
            << "legacy column still present: trades." << dropped;
    }
    for (const char* required : {"date", "avg_price", "gateway", "ext"}) {
        EXPECT_NE(std::find(orders.begin(), orders.end(), required), orders.end())
            << "required column missing: orders." << required;
    }
}

TEST_F(SchemaCatalogTest, BuildSchemaDdlIsIdempotent) {
    SQLite::Database db(path_.string(), SQLite::OPEN_READWRITE);
    EXPECT_NO_THROW(db.exec(build_schema_ddl()));
    EXPECT_EQ(db.execAndGet("PRAGMA user_version").getInt(), kTdSchemaVersion);
}

TEST_F(SchemaCatalogTest, BusinessKeyColumnsMatchDeclaredKeys) {
    EXPECT_EQ(business_key_names(orders_schema()),
              (std::vector<std::string>{"account_id", "date", "order_id"}));
    EXPECT_EQ(business_key_names(trades_schema()),
              (std::vector<std::string>{"account_id", "date", "exchange_id", "trade_id"}));
    EXPECT_EQ(business_key_names(positions_schema()),
              (std::vector<std::string>{"account_id", "date", "instrument_id", "direction"}));
    EXPECT_EQ(business_key_names(trading_accounts_schema()),
              (std::vector<std::string>{"account_id", "date"}));
    EXPECT_EQ(business_key_names(instruments_schema()),
              (std::vector<std::string>{"instrument_id"}));
}

TEST_F(SchemaCatalogTest, BusinessKeyColumnsMatchDatabaseConstraints) {
    // 业务键必须与真库强制的唯一键/PK 同序（生成 SQL 的冲突目标与约束是同一份声明）
    const std::vector<std::string> orders_keys = unique_key_signatures(path_, "orders");
    ASSERT_EQ(orders_keys.size(), 1u);
    EXPECT_EQ(join_columns(business_key_names(orders_schema())), orders_keys[0]);

    const std::vector<std::string> trades_keys = unique_key_signatures(path_, "trades");
    ASSERT_EQ(trades_keys.size(), 1u);
    EXPECT_EQ(join_columns(business_key_names(trades_schema())), trades_keys[0]);

    const std::vector<std::string> positions_keys = unique_key_signatures(path_, "positions");
    ASSERT_EQ(positions_keys.size(), 1u);
    EXPECT_EQ(join_columns(business_key_names(positions_schema())), positions_keys[0]);

    EXPECT_EQ(join_columns(business_key_names(trading_accounts_schema())),
              join_columns(primary_key_columns(path_, "trading_accounts")));
    EXPECT_EQ(join_columns(business_key_names(instruments_schema())),
              join_columns(primary_key_columns(instruments_path_, "instruments")));
}

// 每张表一条结构断言，覆盖四件事（INSERT 列序 / :param 对应 / 冲突目标 / SET 覆盖）。
// 期望值全部从 TableSchema 派生——schema 增删列时本用例不需要改动（ADR 0071 决策 7）。
TEST_F(SchemaCatalogTest, UpsertSqlMatchesDeclaredStructure) {
    std::vector<const TableSchema*> cases;
    for (const TableSchema& table : tables()) {
        cases.push_back(&table);
    }
    // #645 起 `instruments` 不在 trade.db 的 table set 里，但声明仍在本库（#646 迁走）
    cases.push_back(&instruments_schema());
    for (const TableSchema* table : cases) {
        const std::vector<std::string> problems =
            upsert_sql_problems(*table, build_upsert_sql(*table));
        EXPECT_TRUE(problems.empty())
            << "table=" << table->name
            << " violates the upsert sql structure contract:" << render_problems(problems);
    }
}

TEST_F(SchemaCatalogTest, UpsertOverwritesSameKeyOnRealDatabase) {
    {
        SQLite::Database db(path_.string(), SQLite::OPEN_READWRITE);
        for (const TableSchema& table : tables()) {
            expect_upsert_overwrites(db, table);
        }
    }
    // `instruments` 的表在独立临时库里建出（#645：trade.db 不含该表）
    {
        SQLite::Database db(instruments_path_.string(), SQLite::OPEN_READWRITE);
        expect_upsert_overwrites(db, instruments_schema());
    }
}

TEST(SchemaCatalogStandaloneTest, BuildUpsertSqlWithoutBusinessKeyIsPlainInsert) {
    constexpr ColumnSchema kColumns[] = {
        {"a", ColumnType::Text, false, false, ""},
        {"b", ColumnType::Integer, false, false, ""},
    };
    const TableSchema no_key_table = {
        .name = "plain_insert",
        .columns = std::span<const ColumnSchema>(kColumns),
        .indexes = {},
        .expression_indexes = {},
    };
    EXPECT_TRUE(business_key_columns(no_key_table).empty());
    EXPECT_EQ(build_upsert_sql(no_key_table),
              "INSERT INTO \"plain_insert\" (\"a\", \"b\") VALUES (:a, :b)");
    // 同一结构断言对无键退化形态也必须通过（覆盖 checker 的无 ON CONFLICT 分支）
    EXPECT_TRUE(upsert_sql_problems(no_key_table, build_upsert_sql(no_key_table)).empty());
}

TEST(SchemaCatalogStandaloneTest, BuildUpsertSqlWithAllColumnsAsKeyUsesDoNothing) {
    constexpr ColumnSchema kColumns[] = {
        {"k1", ColumnType::Text, false, true, ""},
        {"k2", ColumnType::Integer, false, true, ""},
    };
    const TableSchema all_key_table = {
        .name = "all_key",
        .columns = std::span<const ColumnSchema>(kColumns),
        .indexes = {},
        .expression_indexes = {},
    };
    EXPECT_EQ(build_upsert_sql(all_key_table),
              "INSERT INTO \"all_key\" (\"k1\", \"k2\") VALUES (:k1, :k2) "
              "ON CONFLICT (\"k1\", \"k2\") DO NOTHING");
    // 同一结构断言对全键退化形态（DO NOTHING）也必须通过
    EXPECT_TRUE(upsert_sql_problems(all_key_table, build_upsert_sql(all_key_table)).empty());
}

// 以下是结构断言自身的负向守卫：用「声明与生成 SQL 不一致」的合成 TableSchema 模拟漂移，
// 证明断言对漏列 / 错键敏感，且失败信息点名表与列（否则结构断言退化成永远绿）。
TEST(SchemaCatalogStandaloneTest, UpsertShapeCheckDetectsMissingNonKeyColumn) {
    const TableSchema& declared = instruments_schema();
    std::vector<ColumnSchema> drifted_columns(declared.columns.begin(), declared.columns.end());
    const std::span<const std::string_view> key_columns = business_key_columns(declared);
    const auto victim = std::find_if(
        drifted_columns.begin(), drifted_columns.end(),
        [&](const ColumnSchema& column) { return !is_key_column(key_columns, column.name); });
    ASSERT_NE(victim, drifted_columns.end());
    const std::string dropped(victim->name);
    drifted_columns.erase(victim);
    const TableSchema drifted = {
        .name = declared.name,
        .columns = std::span<const ColumnSchema>(drifted_columns.data(), drifted_columns.size()),
        .indexes = declared.indexes,
        .expression_indexes = declared.expression_indexes,
    };

    const std::vector<std::string> problems =
        upsert_sql_problems(declared, build_upsert_sql(drifted));
    expect_problem_line(problems,
                        "instruments: INSERT column list is missing column `" + dropped + "`");
    expect_problem_line(problems,
                        "instruments: VALUES parameter list is missing column `:" + dropped + "`");
    expect_problem_line(problems,
                        "instruments: DO UPDATE SET is missing non-key column `" + dropped + "`");
}

TEST(SchemaCatalogStandaloneTest, UpsertShapeCheckDetectsWrongBusinessKey) {
    const TableSchema& declared = orders_schema();
    std::vector<IndexSchema> drifted_indexes(declared.indexes.begin(), declared.indexes.end());
    const auto unique_index = std::find_if(drifted_indexes.begin(), drifted_indexes.end(),
                                           [](const IndexSchema& index) { return index.unique; });
    ASSERT_NE(unique_index, drifted_indexes.end());
    std::vector<std::string_view> drifted_key(unique_index->columns.begin(),
                                              unique_index->columns.end());
    ASSERT_FALSE(drifted_key.empty());
    const std::string replaced(drifted_key.back());
    // 把业务键的最后一列换成另一个声明列：冲突目标随之改变，与原声明不再一致
    const auto replacement = std::find_if(
        declared.columns.begin(), declared.columns.end(), [&](const ColumnSchema& column) {
            return !is_key_column(unique_index->columns, column.name);
        });
    ASSERT_NE(replacement, declared.columns.end());
    const std::string wrong_key(replacement->name);
    drifted_key.back() = replacement->name;
    unique_index->columns =
        std::span<const std::string_view>(drifted_key.data(), drifted_key.size());
    const TableSchema drifted = {
        .name = declared.name,
        .columns = declared.columns,
        .indexes = std::span<const IndexSchema>(drifted_indexes.data(), drifted_indexes.size()),
        .expression_indexes = declared.expression_indexes,
    };

    const std::vector<std::string> problems =
        upsert_sql_problems(declared, build_upsert_sql(drifted));
    expect_problem_line(problems,
                        "orders: ON CONFLICT target is missing column `" + replaced + "`");
    expect_problem_line(
        problems, "orders: ON CONFLICT target contains unexpected column `" + wrong_key + "`");
    expect_problem_line(problems,
                        "orders: DO UPDATE SET is missing non-key column `" + wrong_key + "`");
    expect_problem_line(problems,
                        "orders: DO UPDATE SET assigns business-key column `" + replaced + "`");
}

TEST(SchemaCatalogStandaloneTest, UpsertShapeCheckDetectsInsertColumnOrderDrift) {
    const TableSchema& declared = orders_schema();
    // 只交换 INSERT 列清单的前两列（模拟生成器不按声明列序），VALUES 占位符保持原序
    const std::string first = "\"" + std::string(declared.columns[0].name) + "\"";
    const std::string second = "\"" + std::string(declared.columns[1].name) + "\"";
    const std::string prefix =
        "INSERT INTO \"" + std::string(declared.name) + "\" (" + first + ", " + second;
    std::string drifted_sql = build_upsert_sql(declared);
    const size_t at = drifted_sql.find(prefix);
    ASSERT_NE(at, std::string::npos);
    drifted_sql.replace(
        at, prefix.size(),
        "INSERT INTO \"" + std::string(declared.name) + "\" (" + second + ", " + first);

    const std::vector<std::string> problems = upsert_sql_problems(declared, drifted_sql);
    expect_problem_line(problems,
                        "orders: INSERT column list order differs at position 1: sql "
                        "has `" +
                            std::string(declared.columns[1].name) + "` but declaration has `" +
                            std::string(declared.columns[0].name) + "`");
}

}  // namespace
}  // namespace dztrader::tdstore
