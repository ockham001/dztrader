/**
 * @file market_version.cpp
 * @brief 行情库合约表内容令牌实现（FNV-1a 64；《帧契约：rest》§2.12.3 / §2.12.4）
 *
 * 实现纪律：
 * - **列清单从 `instruments_schema()` 机械生成**：SELECT 列表与 ORDER BY 主键都取自声明，
 *   不手写 15 列（声明加列时令牌自动覆盖新列，不会静默漏摘要）；
 * - **流式**：`sqlite3_prepare_v2()` + `sqlite3_step()` 逐行逐列喂哈希，不把 3 万行读进内存
 *   （契约 rest §2.12.3：预览按当前库重算，3 万行量级为百毫秒级）；
 * - **边界无歧义**：每列先喂 1 字节类型标记（NULL=0x00 / 非 NULL=0x01），文本值再喂
 *   4 字节小端长度前缀 + 值字节。长度前缀是必需的：只用分隔符时，值本身可以伪造出
 *   「下一个列边界」的字节形态，两组不同内容会撞成同一个令牌；
 * - 最后喂 8 字节小端行数：空表与行数变化都显式进入摘要；
 * - 只读、不开事务：预览路径可直接在 `SQLITE_OPEN_READONLY` 连接上调用。
 *
 * 算法版本写在令牌前缀 `mv1-` 里：换编码规则时必须同时换前缀，让旧令牌明确失效，
 * 而不是把「不同算法算出来的两个令牌」当成可比较的东西。
 */
#include <dztrader/marketstore/market_version.h>

#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Exception.h>
#include <sqlite3.h>

#include <dztrader/dbschema/table_schema.h>
#include <dztrader/marketstore/instrument_schema.h>

namespace dztrader::marketstore {

namespace {

/// FNV-1a 64 的初始值与质数（算法公开常量的规范取值；种子固定，令牌才可跨进程比较）。
constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

/// 令牌算法版本前缀：改编码/摘要规则时**必须**换它（旧令牌随之明确失效）。
constexpr std::string_view kTokenPrefix = "mv1-";

/// 列边界类型标记：NULL 与「非 NULL 的空串」必须区分（契约 rest §2.12.3 的令牌语义）。
constexpr std::uint8_t kNullMarker = 0x00;
constexpr std::uint8_t kValueMarker = 0x01;

/// 行分隔标记：每一行先喂它，行边界不依赖列数（列数改也不影响旧面的可判定性）。
constexpr std::uint8_t kRowMarker = 0x02;

/// FNV-1a 64：逐字节异或后乘质数。
void fnv1a_feed_bytes(std::uint64_t& hash, const unsigned char* data, std::size_t size) noexcept {
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= static_cast<std::uint64_t>(data[i]);
        hash *= kFnvPrime;
    }
}

/// 单字节（类型/行标记）进摘要。
void fnv1a_feed_byte(std::uint64_t& hash, std::uint8_t byte) noexcept {
    hash ^= static_cast<std::uint64_t>(byte);
    hash *= kFnvPrime;
}

/// 定长整数按小端序进摘要；长度 / 行数这类结构化字段用固定字节序，避免与平台相关。
void fnv1a_feed_le(std::uint64_t& hash, std::uint64_t value, std::size_t bytes) noexcept {
    for (std::size_t i = 0; i < bytes; ++i) {
        fnv1a_feed_byte(hash, static_cast<std::uint8_t>((value >> (i * 8U)) & 0xFFU));
    }
}

/// 文本值进摘要：4 字节小端长度前缀 + 原始字节（长度前缀让列边界不可伪造）。
void fnv1a_feed_text(std::uint64_t& hash, std::string_view text) noexcept {
    fnv1a_feed_le(hash, static_cast<std::uint64_t>(text.size()), 4);
    fnv1a_feed_bytes(hash, reinterpret_cast<const unsigned char*>(text.data()), text.size());
}

/// SQLite 标识符双引号转义（`"` -> `""`）：列名来自声明，仍按 SQL 规则转义而不是直接拼。
std::string quote_identifier(std::string_view identifier) {
    std::string quoted;
    quoted.reserve(identifier.size() + 2);
    quoted.push_back('"');
    for (const char ch : identifier) {
        if (ch == '"') {
            quoted.push_back('"');
        }
        quoted.push_back(ch);
    }
    quoted.push_back('"');
    return quoted;
}

/// 内容摘要的 SELECT：列清单取自声明（声明序 = 建表列序），行序由主键唯一确定。
std::string build_content_select_sql() {
    const dbschema::TableSchema& schema = instruments_schema();
    std::string sql = "SELECT ";
    for (std::size_t i = 0; i < schema.columns.size(); ++i) {
        if (i != 0) {
            sql += ", ";
        }
        sql += quote_identifier(schema.columns[i].name);
    }
    sql += " FROM ";
    sql += quote_identifier(schema.name);
    sql += " ORDER BY ";
    sql += quote_identifier("instrument_id");
    sql += ";";
    return sql;
}

/// `sqlite3_stmt` 生命周期守卫：prepare 失败抛 `SQLite::Exception`，析构 finalize。
class PreparedStatement {
public:
    PreparedStatement(sqlite3* handle, const std::string& sql) {
        if (sqlite3_prepare_v2(handle, sql.c_str(), -1, &stmt_, nullptr) != SQLITE_OK) {
            throw SQLite::Exception(
                std::format("market version prepare failed | error=\"{}\"", sqlite3_errmsg(handle)),
                sqlite3_extended_errcode(handle));
        }
    }
    ~PreparedStatement() {
        if (stmt_ != nullptr) {
            sqlite3_finalize(stmt_);
        }
    }
    PreparedStatement(const PreparedStatement&) = delete;
    PreparedStatement& operator=(const PreparedStatement&) = delete;

    [[nodiscard]] sqlite3_stmt* get() const noexcept { return stmt_; }

private:
    sqlite3_stmt* stmt_ = nullptr;
};

/// 一行内容进摘要：行标记 + 逐列（类型标记 + 有值的长度前缀文本）。
void feed_row(std::uint64_t& hash, sqlite3_stmt* stmt) {
    fnv1a_feed_byte(hash, kRowMarker);
    const int column_count = sqlite3_column_count(stmt);
    for (int column = 0; column < column_count; ++column) {
        if (sqlite3_column_type(stmt, column) == SQLITE_NULL) {
            fnv1a_feed_byte(hash, kNullMarker);
            continue;
        }
        fnv1a_feed_byte(hash, kValueMarker);
        // REAL / INTEGER / TEXT 一律取 SQLite 的文本表示喂哈希（契约 rest §2.12.3 的令牌
        // 语义）：SQLite 的文本转换是确定性的，且不依赖调用方绑定时的宿主类型。
        const auto* raw_text = sqlite3_column_text(stmt, column);
        const int raw_bytes = sqlite3_column_bytes(stmt, column);
        if (raw_text == nullptr || raw_bytes < 0) {
            throw SQLite::Exception("market version read column failed | error=\"column text\"",
                                    SQLITE_ERROR);
        }
        fnv1a_feed_text(hash, std::string_view(reinterpret_cast<const char*>(raw_text),
                                               static_cast<std::size_t>(raw_bytes)));
    }
}

}  // namespace

std::string market_version_token(SQLite::Database& market_db) {
    sqlite3* handle = market_db.getHandle();
    PreparedStatement statement(handle, build_content_select_sql());

    std::uint64_t hash = kFnvOffsetBasis;
    std::uint64_t row_count = 0;
    for (;;) {
        const int rc = sqlite3_step(statement.get());
        if (rc == SQLITE_DONE) {
            break;
        }
        if (rc != SQLITE_ROW) {
            throw SQLite::Exception(
                std::format("market version scan failed | error=\"{}\"", sqlite3_errmsg(handle)),
                sqlite3_extended_errcode(handle));
        }
        feed_row(hash, statement.get());
        ++row_count;
    }
    // 行数也进摘要：空表（0 行）与任何非空内容显式区分，行数变化也一定改令牌。
    fnv1a_feed_le(hash, row_count, 8);

    return std::format("{}{:016x}", kTokenPrefix, hash);
}

}  // namespace dztrader::marketstore
