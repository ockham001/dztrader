#ifndef DZTRADER_WEBUI_TD_TRADES_QUERY_H_
#define DZTRADER_WEBUI_TD_TRADES_QUERY_H_

/**
 * @file td_trades_query.h
 * @brief `GET /api/td/trades` 的只读直查实现
 *        （契约 rest §2.9.1–§2.9.3/§2.9.6/§2.9.8）。
 *
 * 与 `TdOrdersQuery` 同构：参数/账户范围/游标/时间锚来自 `td_list_query.h`，成交行 JSON
 * 来自 `td_row_json.h`，两库只读连接/降级原因码/批量取价来自 `td_read_db.h`——本文件只写
 * 「成交列表的 SQL 与游标坐标」这一份差异，不复制上述任何共性实现。
 *
 * 默认排序（未给 `sort`，契约 rest §2.9.6）：18:00 时间锚降序，同一秒依次按 `account_id`、
 * `exchange_id`、`trade_id` 的 UTF-8 字节序降序；给出 `sort` / `dir` 时按契约 rest §2.9.2
 * 的行排序（`ORDER BY <排序键> <dir>, 业务唯一键 ASC`）。游标续页条件与排序同源，禁止 OFFSET。
 *
 * 两段式（ADR 0073 决策 5）：交易库内分页（不 JOIN 合约表）→ 行情库批量取当页合约的
 * `price_tick`。两个独立只读连接、不用 `ATTACH`（决策 3）。
 *
 * 降级（§2.9.8）：交易库读失败一律 200 `{"available":false,"reason":<code>}`，不抛、
 * 不 5xx。行情库不可用只降精度（可选字段 `market_reason`），列表照常 `available:true`。
 */

#include <cstdint>
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "td_list_query.h"
#include "td_read_db.h"
#include "td_row_json.h"

namespace dztrader::webui {

/// 成交列表查询（`GET /api/td/trades`）。
class TdTradesQuery {
public:
    /// 已校验的请求参数（与委托列表同型，唯一声明在 `td_list_query.h`）。
    using Params = TdListParams;

    /// @param db_paths 两库路径提供者（交易库分页 + 行情库取价；每请求各一条独立只读
    ///        连接）。行情库不可用时精度走兜底 + `market_reason`，**不影响列表可用性**。
    /// @param busy_timeout_ms 两条只读连接的等锁上限（契约 rest §2.9：200ms）
    explicit TdTradesQuery(TdDbPaths db_paths, int busy_timeout_ms = kTdReadBusyTimeoutMs);

    /// 解析并校验 HTTP query 参数：`nullopt` = 应回 400 `{"error":"bad request"}`
    /// （limit / accounts / date 之外，`sort` 不在成交白名单或非法 `dir` 同样拒收；
    /// 白名单见契约 rest §2.9.2，含 `date`）。
    static std::optional<Params> parse(const std::function<std::string(std::string_view)>& param);

    /// 执行查询并返回响应体（信封与委托列表同形，契约 rest §2.9.2）。
    /// @param online_accounts 在线（Ready）账户集合，用于 accounts 求交
    /// @param trading_day 当前交易日 "YYYYMMDD"（无在线账户 = nullopt）
    /// @return 正常/降级响应体；`nullopt` = 游标非法或作用域不符（含排序 / 方向变化，应回 400）
    std::optional<nlohmann::json> execute(const Params& params,
                                          const std::vector<std::string>& online_accounts,
                                          const std::optional<std::string>& trading_day) const;

private:
    TdDbPaths db_paths_;
    int busy_timeout_ms_ = kTdReadBusyTimeoutMs;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_TD_TRADES_QUERY_H_
