#ifndef DZTRADER_WEBUI_TD_POSITIONS_QUERY_H_
#define DZTRADER_WEBUI_TD_POSITIONS_QUERY_H_

/**
 * @file td_positions_query.h
 * @brief `GET /api/td/positions` 的只读直查实现
 *        （契约 rest §2.9.1/§2.9.2/§2.9.4/§2.9.6/§2.9.8）。
 *
 * 与 `TdOrdersQuery` / `TdTradesQuery` 的差异面有三条，其余全部复用既有唯一实现：
 * - **账户范围由调用方传入**（#792 / ADR 0079 Amend：持仓/资金的**实时**范围 = 仪表盘账户
 *   范围，与交易账户页同源——账户注册表 ∪ 各网关配置镜像，再与存活的交易网关进程求交，
 *   不看启用状态 / 会话状态 / 进程是否运行；委托/成交/统计仍是「在线（Ready）」口径），
 *   差异在**时间锚**：持仓按各范围内账户的**锚点日**取最新行，而不是当前交易日
 *   （`td_account_scope.h`，ADR 0046）。
 * - **没有时间序与 sort_key**：`positions` 表无 `time` 列，契约 rest §2.9.2 规定游标坐标 =
 *   `(account_id, instrument_id, direction)` **升序**元组，`direction` 的全序是**存储文本序**
 *   `Short("-1") < Unknown("-128") < Net("0") < Long("1")`（`positions.direction` 是 TEXT
 *   affinity 列），不是枚举数值序 `Unknown(-128) < Short(-1) < Net(0) < Long(1)`。
 *   列表顺序即服务端返回顺序。
 * - **`volume = 0` 的行不返回**（契约 rest §2.9.1 空语义）：库里可能残留绝对态清零帧，
 *   那不是持仓事实。过滤在 SQL 层做，否则分页计数会虚高。
 *
 * 降级（§2.9.8）：读交易库失败一律 200 `{"available":false,"reason":<code>}`，不抛、不 5xx。
 * 两段式（ADR 0073 决策 5）：交易库内分页（不 JOIN 合约表）→ 行情库批量取当页合约的
 * `price_tick`；行情库不可用只降精度（可选字段 `market_reason`），列表照常
 * `available:true`。两个独立只读连接、不用 `ATTACH`（决策 3）。
 */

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

/// 持仓列表查询（`GET /api/td/positions`）。
class TdPositionsQuery {
public:
    /// 已校验的请求参数：与委托/成交同型（`limit` / `cursor` / `accounts`），唯一声明在
    /// `td_list_query.h`——参数校验语义是共用的，不因端点不同而不同。
    using Params = TdListParams;

    /// @param db_paths 两库路径提供者（交易库分页 + 行情库取价；每请求各一条独立只读
    ///        连接）。行情库不可用时精度走兜底 + `market_reason`，**不影响列表可用性**。
    /// @param busy_timeout_ms 两条只读连接的等锁上限（契约 rest §2.9：200ms）
    explicit TdPositionsQuery(TdDbPaths db_paths, int busy_timeout_ms = kTdReadBusyTimeoutMs);

    /// 解析并校验 HTTP query 参数：`nullopt` = 应回 400 `{"error":"bad request"}`。
    static std::optional<Params> parse(const std::function<std::string(std::string_view)>& param);

    /// 执行查询并返回响应体（信封与委托/成交同形，契约 rest §2.9.2）。
    ///
    /// @param scope_accounts **实时（缺省 `date`）路径的账户范围来源**（#792：仪表盘账户
    ///        范围——账户注册表 ∪ 各网关配置镜像 ∩ 存活的交易网关进程，含未登录 / 网关
    ///        未运行的账户），与 `accounts` 过滤求交（缺省 = 全部范围内账户；范围外账户
    ///        忽略）。历史路径（`params.date` 有值）**不使用**它：范围 = `params.accounts`
    ///        本身，不与任何集合求交。
    /// @param online_accounts 信封 `online_accounts` 字段值（契约 §2.9.2：在线（Ready）
    ///        账户集合，字段语义不变）。#792 起它可以比 `scope_accounts` 窄，因此两个集合
    ///        必须分开传入，不能拿范围冒充信封事实。
    /// @param trading_day 当前交易日（持仓端点不用它过滤，仅用于**保持信封形状一致**；
    ///        持仓行的 `date` 是各账户锚点日，不是列表作用域的当前交易日）
    /// @return 正常/降级响应体；`nullopt` = 游标非法或作用域不符（应回 400）
    std::optional<nlohmann::json> execute(const Params& params,
                                          const std::vector<std::string>& scope_accounts,
                                          const std::vector<std::string>& online_accounts,
                                          const std::optional<std::string>& trading_day) const;

private:
    TdDbPaths db_paths_;
    int busy_timeout_ms_ = kTdReadBusyTimeoutMs;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_TD_POSITIONS_QUERY_H_
