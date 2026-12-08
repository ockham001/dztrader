#ifndef DZTRADER_WEBUI_DATA_BROWSER_DELETE_H_
#define DZTRADER_WEBUI_DATA_BROWSER_DELETE_H_

/**
 * @file data_browser_delete.h
 * @brief 数据浏览器删除行（契约 rest §2.11.4 / §2.11.5）：dzweb 对行情库的**首次写路径**——
 *        按业务键删除 ≤ 1,000 行、单事务、15 s 写锁档，不建库、不降级、不广播。
 *
 * 分层（与只读行查询同型）：
 * - **本文件**负责每请求一条独立写连接（`SQLITE_OPEN_READWRITE`，**严禁**
 *   `SQLITE_OPEN_CREATE`——dzweb 永不建库，契约 §2.11.5 / ADR 0073 决策 4）、
 *   `user_version` 校验、rows 参数校验、单事务 `BEGIN IMMEDIATE` + 批量 prepared DELETE；
 * - **`data_browser_registry`** 是可浏览表清单与业务键列的唯一来源（本文件只消费：
 *   `find_browsable_table` / `business_key_columns` / `quoted_identifier`）；
 * - **controller** 只做 admin 判定、请求体转交与响应码选择。
 *
 * 错误语义（契约 §2.11.4）：删除失败必须是真错误（4xx/5xx + `code`），**不得**返回
 * `{available:false}` 降级体——「删了」与「以为删了」后果不同，降级语义会让用户误判。
 * 校验顺序即错误优先级：表 → rows 形态 → 1,000 行上限 → 打开库（上限在打开库之前判，
 * 避免白等 15 s 写锁）。
 *
 * SQL 的表名 / 列名只取自注册表与 `dbschema` 声明（白名单），标识符一律双引号；业务键值
 * 一律 `sqlite3_bind`，SQL 文本不拼接任何用户输入。
 *
 * **不广播**：删除成功后不推 `data_changed`（契约 §2.11.4 的已知例外），本模块不引用
 * `WsBroadcaster` / `DataChangeNotifier`。
 *
 * 线程约定：与 §2.9 / §2.11 读路径相同——每次调用独立打开连接（REST 回调在同一 IO 线程
 * 串行），无共享可变状态。
 */

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <string>

namespace dztrader::webui {

/// 契约 rest §2.11.4：单次删除上限 1,000 行（超过 → 400 `too_many_rows`）。
inline constexpr int kDataBrowserDeleteMaxRows = 1000;

/// 删除写连接的等锁上限（15 s）：ADR 0073 决策 2 的「写者档」/ ADR 0078 决策 4。
///
/// 与只读路径的 `kTdReadBusyTimeoutMs`（200 ms）**刻意不同档**：删除是低频 admin 操作，
/// 写入者从 2 个（master 建库/播种、td 写合约）变为 3 个后，15 s 足以容纳锁竞争
/// （ADR 0073 实施依据：20 写者才在该档下开始失败）。**只读路径的 200 ms 档不变。**
inline constexpr int kMarketDbWriteBusyTimeoutMs = 15000;

/// 删除结果状态（契约 rest §2.11.4 错误表；controller 据此选 HTTP 状态码）。
enum class DataBrowserDeleteStatus : std::uint8_t {
    Ok,                ///< 200 `{"deleted": <int>}`（0 不是错误）
    InvalidTable,      ///< 400 `invalid_table`（不在注册表或 deletable=false）
    InvalidRows,       ///< 400 `invalid_rows`（body / rows / 业务键列 / 值类型非法）
    TooManyRows,       ///< 400 `too_many_rows`（单次超过 1,000 行）
    StoreUnavailable,  ///< 503 `store_unavailable` + `reason`（库不可用，不降级不建库）
    DeleteFailed,      ///< 500 `delete_failed`（事务执行 / 提交失败，结果未知）
};

/// 删除结果：`body` 恒为可直接回给客户端的响应体（Ok = `{"deleted":N}`；其余 = 契约错误体）。
struct DataBrowserDeleteResult {
    DataBrowserDeleteStatus status = DataBrowserDeleteStatus::Ok;
    nlohmann::json body;
};

/// 数据浏览器删除行（`POST /api/data-browser/tables/{table}/rows/delete`）。
///
/// 权限不在这里判：admin 判定是 controller 的职责（`ControllerBase::is_admin`），本类只
/// 接收已经通过鉴权的操作人名字用于审计日志（契约 §2.11.4「审计日志」）。
class DataBrowserDelete {
public:
    /// @param market_db_path 行情库路径提供者（每次删除独立写打开；空串 = 不可用）
    /// @param busy_timeout_ms 写连接等锁上限（默认 15 s 写者档；单测注入小值覆盖 busy）
    explicit DataBrowserDelete(std::function<std::string()> market_db_path,
                               int busy_timeout_ms = kMarketDbWriteBusyTimeoutMs);

    /// 执行一次删除（单事务；≤ 1,000 行）。
    ///
    /// @param table 真实表名（必须在注册表内且 `deletable`，否则 InvalidTable）
    /// @param request_body 原始 JSON body（`{"rows":[{"<业务键>":...}, ...]}`）
    /// @param operator_name 操作人（JWT advice 写入的 `user_id`；仅用于审计日志）
    /// @return 状态 + 可直接回给客户端的响应体
    [[nodiscard]] DataBrowserDeleteResult execute(const std::string& table,
                                                  const std::string& request_body,
                                                  const std::string& operator_name) const;

private:
    std::function<std::string()> market_db_path_;
    int busy_timeout_ms_ = kMarketDbWriteBusyTimeoutMs;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_DATA_BROWSER_DELETE_H_
