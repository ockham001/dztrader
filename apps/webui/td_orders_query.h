#ifndef DZTRADER_WEBUI_TD_ORDERS_QUERY_H_
#define DZTRADER_WEBUI_TD_ORDERS_QUERY_H_

/**
 * @file td_orders_query.h
 * @brief `GET /api/td/orders` 的只读直查实现（契约 rest §2.9.1–§2.9.3/§2.9.6/§2.9.8）。
 *
 * 分层（与 sysmon_history_service 一致）：
 * - **本文件**负责：每请求独立两个只读连接（交易库分页 + 行情库取价）、委托列表 SQL 与
 *   游标分页；
 * - **`td_list_query.h`** 是列表通用参数/账户范围/游标/时间锚的唯一实现（委托与成交共用）；
 * - **`td_row_json.h`** 是委托行/成交行的内部形态与行 JSON 唯一实现（REST 与 WS 共用）；
 * - **`td_read_db.h`** 是两库只读连接 / schema 探测 / 降级原因码 / 批量取价的唯一实现；
 * - **controller** 只做参数来源适配与响应码选择；
 * - **域服务**复用 `td_order_row_json` 生成 WS `td_order_report` 的同 schema 载荷
 *   （契约 webui-ws §2.5：payload 与 REST 行同形状，唯一真相源是契约 rest §2.9.3）。
 *
 * 两段式（ADR 0073 决策 5）：先在交易库完成分页（**不 JOIN 合约表**），再对当页出现的
 * 合约（≤ 分页上限）在行情库批量取 `price_tick`——两个独立只读连接、不用 `ATTACH`
 * （ADR 0073 决策 3：`ATTACH` 下残留同名表会静默遮蔽）。
 *
 * 降级（§2.9.8）：交易库读失败一律 200 `{"available":false,"reason":<code>}`，不抛异常、
 * 不返回 5xx、不阻塞 IO 线程。**行情库不可用是精度降级、不是功能降级**：列表照常返回
 * `available:true`，只有精度字段走价格兜底并带可选字段 `market_reason`（ADR 0073 决策 7）。
 *
 * 线程约定：每次调用独立打开只读连接（REST 回调在同一 IO 线程串行），无共享状态。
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

/// dzweb 只读端认可的 trade.db schema 版本（SQLite `PRAGMA user_version`，契约 rest §2.9.8）。
/// v3 = `trade.db` 降为四张交易表、`instruments` 迁往行情库（ADR 0073 决策 8，#645）；
/// v4 = 新增 `settlement_statements` 结算单归档表（#739）——读端由
///      `GET /api/td/settlement_statements` 消费（只读该表的新端点，其余表声明不变）；
/// v5 = 新增 `transfer_serials` 转账流水表（#933）——读端由 `GET /api/td/transfers`
///      消费（`TdTransfersQuery`，契约 rest §2.9.20）。
/// v6 = `positions` 新增 `open_price` 开仓均价列（ADR 0092）——读端持仓行 JSON 新增同名字段。
///
/// **必须等于** `dztrader::tdstore::kTdSchemaVersion`：dzweb 的生产链接不引入 dztdstore
/// （只是读库，不需要建库/声明门面），因此这条耦合由测试守卫——
/// `td_orders_query_test.cpp` 等 6 个读端测试里的
/// `static_assert(kTdOrdersReadSchemaVersion == tdstore::kTdSchemaVersion)` 会在 schema
/// 升版而此处忘改时直接编译失败。
inline constexpr int kTdOrdersReadSchemaVersion = 6;

/// 委托列表查询（`GET /api/td/orders`）。
class TdOrdersQuery {
public:
    /// 已校验的请求参数（与成交列表同型，唯一声明在 `td_list_query.h`）。
    using Params = TdListParams;

    /// @param db_paths 两库路径提供者（交易库分页 + 行情库取价；每请求各一条独立只读
    ///        连接）。行情库不可用时精度走兜底 + `market_reason`，**不影响列表可用性**。
    /// @param busy_timeout_ms 两条只读连接的等锁上限（契约 rest §2.9：200ms）
    explicit TdOrdersQuery(TdDbPaths db_paths, int busy_timeout_ms = kTdReadBusyTimeoutMs);

    /// 解析并校验 HTTP query 参数：`nullopt` = 应回 400 `{"error":"bad request"}`
    /// （limit 越界/非整数、cursor/accounts 无法解码、`sort` 不在委托白名单、非法 `dir`）。
    /// 委托白名单见契约 rest §2.9.2（含 `date`；内部 / 派生字段拒收）。
    static std::optional<Params> parse(const std::function<std::string(std::string_view)>& param);

    /// 执行查询并返回响应体。
    /// @param online_accounts 在线（Ready）账户集合，用于 accounts 求交
    /// @param trading_day 当前交易日 "YYYYMMDD"（无在线账户 = nullopt）
    /// @return 正常/降级响应体；`nullopt` = 游标非法或作用域不符（含排序 / 方向变化，应回 400）
    std::optional<nlohmann::json> execute(const Params& params,
                                          const std::vector<std::string>& online_accounts,
                                          const std::optional<std::string>& trading_day) const;

    /// 两库路径提供者（历史辅助端点 `GET /api/td/history/*` 只有交易库需求，复用本对象的
    /// 路径来源而不是给 controller 新增第二套路径注入；契约 rest §2.9.16）。
    [[nodiscard]] const TdDbPaths& db_paths() const noexcept { return db_paths_; }

private:
    TdDbPaths db_paths_;
    int busy_timeout_ms_ = kTdReadBusyTimeoutMs;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_TD_ORDERS_QUERY_H_
