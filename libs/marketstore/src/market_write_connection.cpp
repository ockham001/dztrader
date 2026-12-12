/**
 * @file market_write_connection.cpp
 * @brief 行情库（`market.db`）写连接打开语义的唯一实现（#818；语义真相源是头文件注释）
 *
 * 打开顺序与收敛前 dzweb 删除路径内联的私有类、以及存储层 `open_write()` + 读端
 * `td_probe_schema_version` 的组合**逐条一致**：
 * 存在性检查（不存在 = `NotFound`，不创建）→ `sqlite3_open_v2(SQLITE_OPEN_READWRITE)`
 * （**不带** `SQLITE_OPEN_CREATE`）→ 设写者档 `busy_timeout` → `PRAGMA user_version`
 * 校验。**不**切 journal_mode、不建表、不播种、不改名重建（那是建库门面
 * `ensure_market_db()` 的职责，ADR 0073 决策 4）。
 *
 * 连接用 SQLiteCpp 的 `SQLite::Database` 持有（而不是裸 `sqlite3*`）：消费方要把连接直接
 * 交给收 `SQLite::Database&` 的 `bind_instrument` 系接口（#820 的导入提交路径），裸句柄由
 * `handle()` 提供——两种视图指向同一条连接。
 */
#include <dztrader/marketstore/market_write_connection.h>

#include <sqlite3.h>

#include <cassert>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <system_error>
#include <utility>

#include <spdlog/spdlog.h>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Exception.h>

namespace dztrader::marketstore {

namespace {

/// `PRAGMA user_version` 探测（与读路径 `td_probe_schema_version` 的失败分类逐条一致）。
///
/// **为什么本文件仍持一份探测**：本仓另有两处同形读取，职责不同、不能直接合并——
/// `market_db.cpp` 的 `probe_existing()` 是**建库/自愈探针**（同一次只读连接里还要探四张门禁
/// 表、并对 SQLITE_CORRUPT / NOTADB 做改名重建分类、其余抛可重试异常），`apps/webui/td_read_db.cpp`
/// 的 `td_probe_schema_version()` 是**只读降级分类**（要求 `SQLITE_BUSY` 等归 busy 原因码，属
/// webui 的 HTTP 语义）。本函数只服务「打开既有库的写连接」这一条消费方路径：失败只回扩展错误码
/// 与 `Status`，由调用方映射原因码。三处的**判定口径**（`PRAGMA user_version` + 扩展错误码读取
/// 时机）保持一致；把三者合成一份需要把 webui 的降级分类与建库的损坏/重建决策搬进存储层——
/// 那超出了「收敛写连接打开逻辑」的范围（#818 边界）。
///
/// 成败判定相对期望版本在调用方做（本函数只回答「探测到的版本」与「探测本身失败」）：
/// - prepare 失败 / step 未返回行 → 探测失败，`error_code` 为扩展错误码；
/// - 成功 → 返回 true 并写入 `version`。
///
/// `sqlite3_extended_errcode` 的读取时机刻意与读路径实现一致（prepare 失败在读错前、
/// step 失败在 `finalize` 之后），避免两条路径对同一物理错误给出不同错误码。
bool probe_user_version(sqlite3* db, int& version, int& error_code) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "PRAGMA user_version", -1, &stmt, nullptr) != SQLITE_OK) {
        error_code = sqlite3_extended_errcode(db);
        SPDLOG_WARN("market write connection schema probe failed | error=\"{}\"",
                    sqlite3_errmsg(db));
        sqlite3_finalize(stmt);
        return false;
    }
    int probed = -1;
    const int step = sqlite3_step(stmt);
    if (step == SQLITE_ROW) {
        probed = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    if (step != SQLITE_ROW) {
        error_code = sqlite3_extended_errcode(db);
        SPDLOG_WARN("market write connection schema probe step failed | error=\"{}\"",
                    sqlite3_errmsg(db));
        return false;
    }
    version = probed;
    return true;
}

}  // namespace

MarketWriteConnection::MarketWriteConnection(std::unique_ptr<SQLite::Database> db,
                                             Status status,
                                             int sqlite_code)
    : db_(std::move(db)),
      status_(status),
      sqlite_code_(sqlite_code) {}

MarketWriteConnection::~MarketWriteConnection() = default;

MarketWriteConnection::MarketWriteConnection(MarketWriteConnection&& other) noexcept
    : db_(std::move(other.db_)),
      status_(other.status_),
      sqlite_code_(other.sqlite_code_) {
    // 移动后保持「status() 与 connected() 一致」的类不变式：moved-from 对象只剩空连接。
    other.status_ = Status::OpenFailed;
    other.sqlite_code_ = 0;
}

MarketWriteConnection& MarketWriteConnection::operator=(MarketWriteConnection&& other) noexcept {
    if (this != &other) {
        db_ = std::move(other.db_);
        status_ = other.status_;
        sqlite_code_ = other.sqlite_code_;
        other.status_ = Status::OpenFailed;
        other.sqlite_code_ = 0;
    }
    return *this;
}

MarketWriteConnection MarketWriteConnection::open_existing(const std::filesystem::path& db_path,
                                                           int busy_timeout_ms,
                                                           int expected_schema_version) {
    // 1) 存在性检查先于打开：不存在 = NotFound，且**绝不**创建（ADR 0073 决策 4）。
    //    `exists(path, ec)` 在文件系统错误时返回 false 并置 ec，同样归 NotFound
    //    （与收敛前的存在性判定一致：报错也当「没有可用库」）。
    std::error_code ec;
    if (db_path.empty() || !std::filesystem::exists(db_path, ec)) {
        return MarketWriteConnection(nullptr, Status::NotFound, 0);
    }

    // 2) 只读打开既有库（不带 SQLITE_OPEN_CREATE）。打开失败由异常携带扩展错误码。
    std::unique_ptr<SQLite::Database> db;
    try {
        db = std::make_unique<SQLite::Database>(db_path.string(), SQLite::OPEN_READWRITE,
                                                /*aBusyTimeoutMs=*/0);
    } catch (const SQLite::Exception& e) {
        const int code = e.getExtendedErrorCode();
        return MarketWriteConnection(nullptr, Status::OpenFailed, code);
    }

    // 3) 写者档等锁（契约 rest §2.11.5：删除路径 15 s；读路径 200 ms 档不变）。
    //    返回值忽略与收敛前的裸 C API 实现一致（非法档位也只是退回默认等待）。
    sqlite3* handle = db->getHandle();
    (void)sqlite3_busy_timeout(handle, busy_timeout_ms);

    // 4) schema 版本校验（不符 = SchemaMismatch；探测本身失败 = ProbeFailed + 扩展码）。
    int version = -1;
    int probe_code = 0;
    if (!probe_user_version(handle, version, probe_code)) {
        db.reset();  // 失败即关闭连接：connected() 必须与 status() 一致为「未连接」
        return MarketWriteConnection(nullptr, Status::ProbeFailed, probe_code);
    }
    if (version != expected_schema_version) {
        SPDLOG_WARN("market write connection schema mismatch | path={} found={} expected={}",
                    db_path.string(), version, expected_schema_version);
        db.reset();
        return MarketWriteConnection(nullptr, Status::SchemaMismatch, 0);
    }

    return MarketWriteConnection(std::move(db), Status::Connected, 0);
}

sqlite3* MarketWriteConnection::handle() const noexcept {
    return db_ != nullptr ? db_->getHandle() : nullptr;
}

SQLite::Database& MarketWriteConnection::database() {
    assert(db_ != nullptr);  // 头文件契约：前置条件 connected()
    return *db_;
}

}  // namespace dztrader::marketstore
