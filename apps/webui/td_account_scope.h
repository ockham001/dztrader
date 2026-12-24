#ifndef DZTRADER_WEBUI_TD_ACCOUNT_SCOPE_H_
#define DZTRADER_WEBUI_TD_ACCOUNT_SCOPE_H_

/**
 * @file td_account_scope.h
 * @brief 「账户锚点日」「按锚点日取行」与「仪表盘账户范围」的唯一实现
 *        （契约 rest §2.9.1，ADR 0046 / ADR 0079 Amend #792）。
 *
 * 持仓（`TdPositionsQuery`）、资金（`TdTradingAccountsQuery`）两个端点与后台评估
 * （`SystemAlertsService`，#1126）共用本文件：
 * - **锚点日** = 该账户 `positions` 与 `trading_accounts` 两张快照表的 `MAX(date)`（ADR 0046）。
 *   委托/成交（追加流）**不参与**——它们先于快照查询落库，算进来会让「查询失败」被显示成
 *   「空仓」，正是 ADR 0045 决策 3 判定为最危险的形态。
 * - **锚点日取行的 `(account_id, date)` 条件与绑定**（`td_anchor_pairs` /
 *   `td_bind_anchor_pairs`）也在这里：两个端点的取行 SQL 逐行同形，只有表名/列前缀不同，
 *   两份实现会让锚点语义变更时改一处漏一处。
 * - **仪表盘账户范围**（`td_dashboard_account_scope`）：账户注册表 ∪ 各网关配置镜像，
 *   再与已注册的交易网关进程求交（求交由 `main` 的 `prune_gateways_not_in` 投影完成），
 *   **不看启用状态、不看会话状态、不看进程是否运行**（离线 / 已登出 / 网关进程未运行的
 *   账户照样在范围内，ADR 0079 Amend #792）。注册表非空且 `available()` 时取
 *   `account_ids()`，否则回退在线（Ready）集合（注册表不可用时不得拿空投影宣告「没有
 *   账户」）。`TdCtrl::dashboard_account_scope` 与 `SystemAlertsService` 共用本函数，
 *   避免同一事实两处定义；本文件不扫库内出现过的 `account_id`。
 *
 * 账户范围口径属于**端点口径**而不是锚点日：委托/成交/统计 = 在线（Ready）集合；
 * 持仓/资金自 #792 起 = 仪表盘账户范围；#1126 的持仓匹配同用仪表盘账户范围。调用方
 * 仍可传入更窄的请求过滤集合（与范围求交），本文件不替调用方做过滤。
 */

#include <map>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

namespace dztrader::webui {

class TdAccountRegistry;

/// 仪表盘账户范围（唯一实现）：`registry` 非空且 `available()` 时返回
/// `registry->account_ids()`（按 `account_id` 升序、无重复），否则返回 `online_accounts`。
///
/// @param registry 账户注册表（可空 = 未装配 → 回退在线集合）
/// @param online_accounts 在线（Ready）账户集合（调用方提供；空 provider 传空集合）
[[nodiscard]] std::vector<std::string> td_dashboard_account_scope(
    const TdAccountRegistry* registry, const std::vector<std::string>& online_accounts);

/// 批量锚点日查询（持仓/资金列表用）：一次 GROUP BY 取全部账户，避免 N 次查询。
///
/// @param db 已打开且通过 schema 校验的只读连接
/// @param account_ids 待查账户集合
/// @param ok 输出：查询是否成功
/// @return account_id -> "YYYYMMDD"；无快照行的账户**不出现在结果里**
std::map<std::string, std::string> td_account_anchor_days(
    sqlite3* db, const std::vector<std::string>& account_ids, bool* ok);

/// 一次「按各账户锚点日取行」查询所需的 `(account_id, date)` 对（持仓 / 资金共用）。
///
/// 两个端点的取行条件逐行同形（只有表名/列前缀不同）：各账户在自己的锚点日上取行。
/// 条件文本与绑定顺序收敛到本结构，避免锚点语义变化时改两处（§2.4 同形实现）。
struct TdAnchorPairs {
    struct Pair {
        std::string account_id;
        std::string date;
    };
    std::vector<Pair> pairs;
    /// 形如 `"(<prefix>account_id = ? AND <prefix>date = ?) OR ..."`；无锚点对时为空串
    /// （调用方应早退或返回空列表）。
    std::string sql;

    [[nodiscard]] bool empty() const noexcept { return pairs.empty(); }
};

/// 由账户集合与锚点日映射构造条件（顺序 = `accounts` 顺序，跳过无锚点日的账户）。
///
/// @param column_prefix SQL 列前缀（有表别名时传 `"p."`，无别名传空串）
TdAnchorPairs td_anchor_pairs(const std::vector<std::string>& accounts,
                              const std::map<std::string, std::string>& anchors,
                              std::string_view column_prefix = {});

/// 把锚点对依次绑定到 `stmt` 的连续参数位（`account_id, date, account_id, date, …`）。
/// @return 下一个未使用的参数下标（调用方继续绑定游标 / limit）
int td_bind_anchor_pairs(sqlite3_stmt* stmt, const TdAnchorPairs& pairs, int first_index);

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_TD_ACCOUNT_SCOPE_H_
