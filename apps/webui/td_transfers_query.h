#ifndef DZTRADER_WEBUI_TD_TRANSFERS_QUERY_H_
#define DZTRADER_WEBUI_TD_TRANSFERS_QUERY_H_

/**
 * @file td_transfers_query.h
 * @brief `GET /api/td/transfers` 的只读直查实现（契约 rest §2.9.20）。
 *
 * 与 `TdTradesQuery` 同构：参数/游标/时间锚来自 `td_list_query.h`，转账流水行 JSON
 * 来自 `td_row_json.h`，只读连接/降级原因码来自 `td_read_db.h`——本文件只写
 * 「转账流水列表的 SQL 与游标坐标」这一份差异，不复制上述任何共性实现。
 *
 * **只读交易库**：不打开行情库、不 JOIN、不出现 `market_reason`（契约 rest §2.9.20）。
 *
 * 默认排序（未给 `sort`，契约 rest §2.9.20）：18:00 时间锚降序，同一锚点依次按
 * `account_id`、`serial_key` 的 UTF-8 字节序降序；给出 `sort` / `dir` 时按契约 rest §2.9.2
 * 的行排序（`ORDER BY <排序键> <dir>, account_id ASC, serial_key ASC`）。游标续页条件与排序
 * 同源，禁止 OFFSET。`serial_key` 是平台内部派生业务键，不对外返回。
 *
 * 账户范围：`accounts` 缺省 = **全部账户**（含离线 / 已删除账户），任何模式都**不与**
 * 在线集合 / 仪表盘账户范围求交（契约 rest §2.9.20）。
 *
 * 降级（§2.9.8）：交易库读失败一律 200 `{"available":false,"reason":<code>}`，不抛、
 * 不 5xx。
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

/// 转账流水列表查询（`GET /api/td/transfers`）。
class TdTransfersQuery {
public:
    /// 已校验的请求参数（与委托/成交列表同型，唯一声明在 `td_list_query.h`）。
    using Params = TdListParams;

    /// @param db_paths 两库路径提供者（本端点只用交易库路径；行情库不读但保留同型聚合，
    ///        便于 `main.cpp` 复用同一 `td_db_paths`）
    /// @param busy_timeout_ms 只读连接的等锁上限（契约 rest §2.9：200ms）
    explicit TdTransfersQuery(TdDbPaths db_paths, int busy_timeout_ms = kTdReadBusyTimeoutMs);

    /// 解析并校验 HTTP query 参数：`nullopt` = 应回 400 `{"error":"bad request"}`
    /// （`sort` 不在转账流水白名单或非法 `dir` 同样拒收；白名单见契约 rest §2.9.2/§2.9.20）。
    static std::optional<Params> parse(const std::function<std::string(std::string_view)>& param);

    /// 执行查询并返回响应体（信封与委托/成交列表同形，契约 rest §2.9.2/§2.9.20）。
    /// @param online_accounts 实时在线（Ready）账户集合（只填信封 `online_accounts`，
    ///        **不参与**行范围求交）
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

#endif  // DZTRADER_WEBUI_TD_TRANSFERS_QUERY_H_
