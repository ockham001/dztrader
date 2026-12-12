/**
 * @file market_write_connection.h
 * @brief 行情库（`market.db`）写连接的**唯一打开实现**（#818；ADR 0073 决策 4 / ADR 0082 决策 1）
 *
 * 背景：此前「打开行情库写连接」的**消费方**语义有两份实现——`dzweb` 删除路径内联的
 * `MarketWriteConnection` 与存储层建库门面里的私有 `open_write()`；第三方导入（#820）会是
 * 第三份。本类把「**只打开既有库、严禁建库 / 改名重建**」这一条消费方语义收敛成一份共享能力
 * （建库门面的 `open_write()` 保留自己的路径：它的职责是建库 / 自愈 / 改名重建，错误契约是抛
 * 可重试异常，与本类的状态返回不同，属不同能力、不违反单源）：
 *
 * - 打开前先判文件存在（不存在 = `Status::NotFound`，**绝不创建**）；
 * - `sqlite3_open_v2` 只用 `SQLITE_OPEN_READWRITE`（**不带** `SQLITE_OPEN_CREATE`）；
 * - 设置写者档 `busy_timeout`（传入毫秒；契约 rest §2.11.5 的 15 s 写档由调用方给）；
 * - 校验 `PRAGMA user_version` 与期望的行情库 schema 版本一致（不符 = `SchemaMismatch`）；
 * - **不**切换 `journal_mode`（WAL 是建库方的库级持久属性，ADR 0073 决策 2）；
 * - 不建表、不播种、不改名重建（那些是 master 建库门面 `ensure_market_db()` 的职责，
 *   ADR 0073 决策 4：只有 master 能建库 / 改名重建）。
 *
 * 消费方：`dzweb` 数据浏览器删除路径（行为与收敛前逐条一致）与未来的 数据提供商工具 导入提交
 * （#820，经 `database()` 把连接交给 `apply_instrument_import()`）。
 */
#ifndef DZTRADER_MARKETSTORE_MARKET_WRITE_CONNECTION_H_
#define DZTRADER_MARKETSTORE_MARKET_WRITE_CONNECTION_H_

#include <sqlite3.h>

#include <cstdint>
#include <filesystem>
#include <memory>

#include <dztrader/marketstore/market_db.h>  // kMarketSchemaVersion

namespace SQLite {
class Database;
}  // namespace SQLite

namespace dztrader::marketstore {

/// 行情库写连接 RAII（析构关闭；独占句柄、禁拷贝）。
class MarketWriteConnection {
public:
    /// 打开失败的分类（`Connected` 之外的取值都有明确对外语义，调用方据此映射原因码）
    enum class Status : std::uint8_t {
        Connected,       ///< 打开成功且 schema 版本一致
        NotFound,        ///< 路径为空或库文件不存在（**不建库**）
        OpenFailed,      ///< `sqlite3_open_v2` 失败；`sqlite_code()` 为底层错误码
        SchemaMismatch,  ///< `PRAGMA user_version` 与期望版本不符
        ProbeFailed,     ///< 版本探测本身失败（等锁 / 坏库 / 非 SQLite 文件）；`sqlite_code()` 有效
    };

    /// 打开既有行情库的写连接（**严禁建库**；语义见文件头）。
    ///
    /// @param db_path 库文件路径；空路径 = `NotFound`（不打开任何文件）
    /// @param busy_timeout_ms 写连接等锁档位（毫秒；dzweb 删除 / 数据提供商工具 提交均为 15000）
    /// @param expected_schema_version 期望的 `PRAGMA user_version`
    static MarketWriteConnection open_existing(const std::filesystem::path& db_path,
                                               int busy_timeout_ms,
                                               int expected_schema_version = kMarketSchemaVersion);

    ~MarketWriteConnection();
    MarketWriteConnection(MarketWriteConnection&& other) noexcept;
    MarketWriteConnection& operator=(MarketWriteConnection&& other) noexcept;
    MarketWriteConnection(const MarketWriteConnection&) = delete;
    MarketWriteConnection& operator=(const MarketWriteConnection&) = delete;

    [[nodiscard]] bool connected() const noexcept { return db_ != nullptr; }
    [[nodiscard]] Status status() const noexcept { return status_; }

    /// `OpenFailed` / `ProbeFailed` 时的 sqlite 扩展错误码；其余状态返回 0。
    [[nodiscard]] int sqlite_code() const noexcept { return sqlite_code_; }

    /// 裸句柄（`nullptr` = 未连接）；只读 / 事务 / 语句准备直接用 sqlite3 C API 的路径用它。
    [[nodiscard]] sqlite3* handle() const noexcept;

    /// SQLiteCpp 连接（供 `bind_instrument` / `apply_instrument_import` 等收
    /// `SQLite::Database&` 的接口使用）。**前置条件：`connected()`**。
    [[nodiscard]] SQLite::Database& database();

private:
    MarketWriteConnection(std::unique_ptr<SQLite::Database> db, Status status, int sqlite_code);

    std::unique_ptr<SQLite::Database> db_;
    Status status_ = Status::OpenFailed;
    int sqlite_code_ = 0;
};

}  // namespace dztrader::marketstore

#endif  // DZTRADER_MARKETSTORE_MARKET_WRITE_CONNECTION_H_
