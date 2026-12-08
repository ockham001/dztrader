#ifndef DZTRADER_WEBUI_DATA_BROWSER_QUERY_H_
#define DZTRADER_WEBUI_DATA_BROWSER_QUERY_H_

/**
 * @file data_browser_query.h
 * @brief 数据浏览器行查询（契约 rest §2.11.1 / §2.11.3）：行情库四张可浏览表的
 *        OFFSET / COUNT 只读直查、降级、深翻页护栏与单查询超时。
 *
 * 分层（与 §2.9 交易数据读路径同型）：
 * - **本文件**负责每请求一条独立只读连接（`TdReadConnection::open_market`：200 ms busy 档、
 *   `user_version` 校验、`not_found / schema_mismatch / open_failed / busy` 原因码复用，
 *   不复制原因码表）、count + 分页 SQL、深翻页护栏、5 s 中止；
 * - **`data_browser_registry`** 是可浏览表清单与列元数据声明的唯一来源（本文件只消费）；
 * - **controller** 只做参数来源适配与响应码选择；
 * - **`td_read_db`** 是行情库只读连接 / schema 探测 / 降级原因码 / `td_degraded_body`
 *   的唯一实现（§2.9 与 §2.11 共用，不允许第三份）。
 *
 * 本票**只支持 offset / limit**（issue #698 范围）：`sort` / `dir` / `filters` 是契约
 * §2.11.3 的**最终参数面**，由 #699 实现；在 #699 落地前出现即回 400
 * `{"error":"bad request"}`（不静默忽略——否则调用方会误以为排序/过滤已生效）。
 * 默认排序 = `business_key_columns()` 声明序升序（分页稳定、无重复无遗漏）。
 *
 * SQL 的表名 / 列名只取自注册表与 `dbschema` 声明（白名单），标识符一律双引号；表名不来自
 * 请求字符串的直接拼接。
 *
 * 线程约定：与 §2.9 读路径相同——每次调用独立打开只读连接（REST 回调在同一 IO 线程
 * 串行），无共享可变状态。
 */

#include <cstdint>
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

#include "td_read_db.h"

namespace dztrader::webui {

/// 契约 rest §2.11.3：默认 200 行/页、上限 1000 行/页。
inline constexpr int kDataBrowserDefaultLimit = 200;
inline constexpr int kDataBrowserMaxLimit = 1000;

/// 已校验的行查询参数（本票只有 offset / limit；sort / dir / filters 留给 #699）。
struct DataBrowserQueryParams {
    int offset = 0;  ///< 结果集起始行号（≥ 0；超过 total 返回空 items，不是错误）
    int limit = kDataBrowserDefaultLimit;
};

/// 行查询结果状态（契约 rest §2.11.3 错误表；controller 据此选 HTTP 状态码）。
/// 参数非法的 `{"error":"bad request"}`（无 code）由 controller 在 parse 失败时直接回，
/// 不进入本枚举——避免同一正文两处定义。
enum class DataBrowserQueryStatus : std::uint8_t {
    Ok,                   ///< 200：`available:true` 正常体或 `available:false` 降级体
    InvalidTable,         ///< 400 `{"error":"invalid table","code":"invalid_table"}`
    DeepOffsetForbidden,  ///< 400 `deep_offset_forbidden`（§2.11.1 深翻页护栏）
    QueryFailed,          ///< 500 `{"error":"query failed"}`（查询执行失败，不是降级）
    QueryTimeout,  ///< 504 `{"error":"query timeout, add filters first","code":"query_timeout"}`
};

/// 行查询结果：`body` 恒为可直接回给客户端的响应体
/// （Ok = 200 正常/降级体；其余 = 契约错误体）。
struct DataBrowserQueryResult {
    DataBrowserQueryStatus status = DataBrowserQueryStatus::Ok;
    nlohmann::json body;
};

/// 深翻页护栏与单查询超时的可注入阈值（契约 rest §2.11.1 / §2.11.3）。
///
/// 生产一律用默认值；单测把阈值压小 / 压到 0 才能覆盖护栏与 504（今天量级永不触发）。
struct DataBrowserQueryLimits {
    /// 护栏触发条件之一：`total` 必须**超过**该行数（默认 100,000）。
    std::int64_t deep_offset_row_count = 100000;
    /// 护栏触发条件之二：`offset` 必须 ≥ 该值且 < total（默认 100,000）。
    int deep_offset_min_offset = 100000;
    /// 单查询超时（契约 §2.11.3：5 s；由 `sqlite3_progress_handler` 中止）。
    int query_timeout_ms = 5000;
    /// progress handler 的虚拟机指令步长；单测设为 1 让 0 ms 超时确定触发。
    int progress_handler_ops = 1000;
};

/// 数据浏览器行查询（`GET /api/data-browser/tables/{table}/rows`）。
class DataBrowserQuery {
public:
    /// @param market_db_path 行情库路径提供者（每次查询独立只读打开）
    /// @param busy_timeout_ms 只读连接等锁上限（契约 rest §2.9：200 ms，与 TD 读路径同档）
    /// @param limits 护栏 / 超时阈值（默认即生产值；单测注入小值）
    explicit DataBrowserQuery(std::function<std::string()> market_db_path,
                              int busy_timeout_ms = kTdReadBusyTimeoutMs,
                              DataBrowserQueryLimits limits = {});

    /// 解析并校验 query 参数：`nullopt` = 应回 400 `{"error":"bad request"}`。
    ///
    /// `offset` 缺省 0（非负整数）；`limit` 缺省 200（1..1000 的整数）；`sort` / `dir` /
    /// `filters` 本票未支持，**有值即回 400**（issue #698 范围，留给 #699）。
    /// 注：drogon 的 `getParameter` 对「缺省」与「空串」返回同一个空串，故空值视同未提供。
    /// @param param 按 key 取原始 query 值（缺省返回空串）
    [[nodiscard]] static std::optional<DataBrowserQueryParams> parse(
        const std::function<std::string(std::string_view)>& param);

    /// 执行行查询（count + 分页两次查询，同一只读连接）。
    /// @param table 真实表名（必须在注册表内，否则 InvalidTable）
    [[nodiscard]] DataBrowserQueryResult execute(const std::string& table,
                                                 const DataBrowserQueryParams& params) const;

private:
    std::function<std::string()> market_db_path_;
    int busy_timeout_ms_ = kTdReadBusyTimeoutMs;
    DataBrowserQueryLimits limits_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_DATA_BROWSER_QUERY_H_
