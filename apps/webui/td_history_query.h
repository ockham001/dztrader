#ifndef DZTRADER_WEBUI_TD_HISTORY_QUERY_H_
#define DZTRADER_WEBUI_TD_HISTORY_QUERY_H_

/**
 * @file td_history_query.h
 * @brief 交易数据历史直查两个辅助端点的读实现（契约 rest §2.9.16）：
 *        `GET /api/td/history/days` 与 `GET /api/td/history/accounts`。
 *
 * **实现位置说明**：本文件只有声明，定义追加在 `td_list_query.cpp`——`apps/webui/CMakeLists.txt`
 * 用显式源文件列表（不是 GLOB）收录生产 `.cpp`，而 CMakeLists 不在 #737 的写作用域内，
 * 新建 `.cpp` 会编不进来。两个端点复用 `td_list_query` / `td_read_db` 已有的只读连接、
 * 降级原因码、`td_column_text`，不引入第二份只读 DB 访问实现。
 *
 * 两个端点都**只读交易库、不读行情库、不接受任何参数**；降级一律 200
 * `{"available":false,"reason":<code>}`（契约 rest §2.9.8 的五码），库可读但无数据 =
 * `available:true` + 空数组（「库读不了」与「没有数据」必须可区分）。
 *
 * `days` 返回五张交易表（`orders` / `trades` / `positions` / `trading_accounts` /
 * `transfer_serials`，#935 纳入转账流水）的 `date` 并集去重、降序；`accounts` 返回五表
 * `account_id` 并集去重、升序，并用账户注册表标注 `deleted` / `account_name`（注册表
 * 未就绪 → `no_gateway_snapshot` 降级，不伪造 `deleted:false`）。
 */

#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

#include "td_read_db.h"

namespace dztrader::webui {

class TdAccountRegistry;

/// `GET /api/td/history/days` 响应体（契约 rest §2.9.16）：
/// 可用 = `{"available":true,"trading_day":<当前交易日|null>,"days":[降序]}`；
/// 降级 = `{"available":false,"reason":<code>}`。
///
/// @param trade_db_path 交易库路径提供者（空串 = 库不可用 → `not_found` 降级）；
///        生产由 `TdOrdersQuery::db_paths().trade` 提供（`TdDbPaths` 聚合，不新开路径来源）
/// @param trading_day 当前交易日 "YYYYMMDD"（§2.9.1；无在线账户 = nullopt → 响应 null）
/// @param busy_timeout_ms 只读连接等锁上限（契约 rest §2.9：200ms）
nlohmann::json td_history_days_body(const std::function<std::string()>& trade_db_path,
                                    const std::optional<std::string>& trading_day,
                                    int busy_timeout_ms = kTdReadBusyTimeoutMs);

/// `GET /api/td/history/accounts` 响应体（契约 rest §2.9.16）：
/// 可用 = `{"available":true,"accounts":[{"account_id","account_name","deleted"}]}`（升序）；
/// 降级 = `{"available":false,"reason":<code>}`——交易库不可读回 §2.9.8 五码，
/// 注册表未装配 / `available()==false` 回 `no_gateway_snapshot`。
///
/// @param trade_db_path 交易库路径提供者（同上）
/// @param registry 账户注册表（nullptr = 未装配 → `no_gateway_snapshot`）；
///        `deleted` = 注册表 `find()` 无该账户，`account_name` 空串 = 未设置（前端回落
///        `account_id`，与 §2.9.9 同一口径，服务端不规范化）
/// @param busy_timeout_ms 只读连接等锁上限
nlohmann::json td_history_accounts_body(const std::function<std::string()>& trade_db_path,
                                        const TdAccountRegistry* registry,
                                        int busy_timeout_ms = kTdReadBusyTimeoutMs);

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_TD_HISTORY_QUERY_H_
