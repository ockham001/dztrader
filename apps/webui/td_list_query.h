#ifndef DZTRADER_WEBUI_TD_LIST_QUERY_H_
#define DZTRADER_WEBUI_TD_LIST_QUERY_H_

/**
 * @file td_list_query.h
 * @brief 交易数据列表端点的通用请求参数 / 账户范围 / 游标 / 排序时间锚
 *        （契约 rest §2.9.2/§2.9.6）的**唯一实现**。
 *
 * 共用范围：委托列表（`TdOrdersQuery`）、成交列表（`TdTradesQuery`）、持仓列表
 * （`TdPositionsQuery`）、资金列表（`TdTradingAccountsQuery`）与转账流水列表
 * （`TdTransfersQuery`）共用本文件：参数校验、游标编解码、18:00 时间锚、响应信封与
 * 「空列表仍探测库可用性」如果各写一份，会随契约修订漂移，让前端在不同列表上看到
 * 不一致的分页/排序语义（禁 OFFSET、游标绑定作用域）。
 *
 * 账户范围口径因端点而异：**在线集合求交**（`td_scope_accounts`）只属于委托/成交实时
 * 路径；持仓/资金的实时范围是仪表盘账户范围（`dashboard_account_scope`，由 controller
 * 决定）；转账流水与**指定 `date` 的历史直查**不与在线集合求交，`accounts` 空 = 全部账户
 * （含离线 / 已删除账户，契约 rest §2.9.20）。
 *
 * 游标形态（不透明串）：`hex("1|<16 hex 作用域指纹>|<端点自定义坐标文本>")`。
 * 坐标文本由端点自己定义（委托 = 时间锚 + order_id；成交 = 时间锚 + 业务键；
 * 转账流水 = 时间锚 + account_id + serial_key），本文件只负责外层编码、作用域校验与
 * 坐标文本透传。
 *
 * 响应信封与「空列表仍探测库可用性」是上述各列表端点共用的同一份（契约 rest
 * §2.9.2/§2.9.8）。
 */

#include <cstdint>
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "td_read_db.h"

namespace dztrader::webui {

/// 契约 rest §2.9.2：默认 200 行/页、上限 1000 行/页。
inline constexpr int kTdListDefaultLimit = 200;
inline constexpr int kTdListMaxLimit = 1000;

/// 已校验的列表请求参数（契约 rest §2.9.2）。
struct TdListParams {
    int limit = kTdListDefaultLimit;
    std::string cursor;  ///< 空 = 首页
    /// 已去空白/去空项/去重排序；空 = 端点缺省语义（契约 rest §2.9.2/§2.9.20）：
    /// 委托/成交实时 = 在线（Ready）集合；持仓/资金 = 仪表盘账户范围；
    /// 转账流水与指定 `date` 的历史直查 = 全部账户（含离线 / 已删除）。
    std::vector<std::string> accounts;
    /// 可选历史交易日 "YYYYMMDD"（契约 rest §2.9.2）；`nullopt` = 缺省（当前交易日 /
    /// 各账户锚点日），给定时进入历史直查模式（不与在线集合求交、可查已删除账户）。
    std::optional<std::string> date;
};

/// 严格校验交易日文本（契约 rest §2.9.1/§2.9.2）：必须是 8 位数字且是真实日历日
/// （`20261009` 合法；`2026-11-03` / `2026113` / `20261301` / 空串均返回 nullopt）。
/// 首尾空白由调用方处理；本函数只做规范形态校验。
std::optional<std::string> td_parse_trading_date(std::string_view text);

/// 解析可选 `date` 参数（契约 rest §2.9.2：空串等价缺省）。
///
/// @param text 原始 query 值（内部 trim）
/// @param date 输出：合法时写入规范化后的 "YYYYMMDD"；未给出时保持原值（应为 nullopt）
/// @return false = 非空但非法（调用方回 400）；true = 未给出或合法
bool td_parse_date_param(std::string_view text, std::optional<std::string>* date);

/// 解析并校验 query：`limit` 越界/非整数、`accounts` 无法解码、`date` 非合法交易日 → nullopt
/// （应回 400）。
/// @param param 按 key 取原始 query 值（缺省返回空串）
std::optional<TdListParams> td_parse_list_params(
    const std::function<std::string(std::string_view)>& param);

/// `accounts` 逗号参数解码（契约 rest §2.9.2）：每项去首尾空白、空项跳过、排序去重。
///
/// 唯一实现：委托/成交/持仓/转账流水列表（`td_parse_list_params`）与**不分页**的资金
/// 端点共用同一份解码口径——各处各写一份会在「空串等价缺省 / 重复忽略 / 归一化顺序」
/// 上漂移。解码本身只做归一化、不做账户范围求交（转账流水与历史直查直接把它当过滤
/// 集合用）；委托/成交实时路径的未知账户由 `td_scope_accounts` 求交时忽略。
std::vector<std::string> td_parse_accounts(std::string_view text);

/// 账户范围 = 请求过滤 ∩ 在线集合（排序去重；请求为空 = 全部在线；未知账户忽略）。
///
/// 适用端点：委托/成交的实时路径（入参 `online_accounts` = 在线 Ready 集合）与持仓/资金
/// 的实时路径（入参为仪表盘账户范围，由 controller 传入）。**转账流水与指定 `date` 的
/// 历史直查不调用本函数**——它们不与任何集合求交，`accounts` 空 = 全部账户（契约 rest
/// §2.9.20）。
std::vector<std::string> td_scope_accounts(const std::vector<std::string>& requested,
                                           const std::vector<std::string>& online_accounts);

/// 游标 = 不透明串：hex("1|<16 hex 作用域指纹>|<端点自定义坐标文本>")。
std::string td_encode_cursor(uint64_t scope, std::string_view coord);

/// 解码并校验作用域；返回坐标文本。非法 / 作用域不符 = nullopt（调用方回 400）。
std::optional<std::string> td_decode_cursor(std::string_view text, uint64_t scope);

/// 作用域指纹 = 端点 + 已归一化 accounts + 交易日（FNV-1a，跨进程稳定）。
///
/// `trading_day` 是端点的**日期口径 token**：实时模式 = 当前交易日 / 各账户锚点日集合；
/// 历史模式（请求带 `date`）= `td_history_scope_token(date)`。两种模式的 token 形态不同，
/// 因此跨模式 / 跨日期的游标天然无法通过作用域校验（→ 400）。
uint64_t td_cursor_scope(std::string_view endpoint,
                         const std::vector<std::string>& accounts,
                         std::string_view trading_day);

/// 历史模式（请求带 `date`）的游标作用域 token：`"h\x1f" + date`。
///
/// 加前缀的唯一理由是让 `date == 当前交易日` 时历史游标与实时游标仍属于不同作用域——
/// 二者 SQL 坐标同源，不加前缀不会重复/遗漏，但作用域语义会被混在一起（契约 rest
/// §2.9.2：作用域变化必须从首页重拉；跨模式游标必须被拒）。
std::string td_history_scope_token(std::string_view date);

/// byte → 2 位小写 hex（游标外层编码与成交排序键/坐标共用；hex 字符序 = 字节序）。
std::string td_hex_encode(std::string_view raw);

/// `td_hex_encode` 的逆；非法 hex（奇数长度 / 非 hex 字符）= nullopt。
std::optional<std::string> td_hex_decode(std::string_view text);

/// 排序时间锚 `((time + 18:00) % 24h)`（契约 rest §2.9.6）；负数安全归一。
int32_t td_time_anchor(int32_t time);

/// 同源的 SQL 表达式：`((<alias>.time + 21600) % 86400)`。禁止在 SQL 文本里再写字面量。
std::string td_time_anchor_sql(std::string_view alias);

/// 列表响应信封（契约 rest §2.9.2）：`available/trading_day/online_accounts/items/next_cursor`。
/// 委托/成交/持仓/资金/转账流水共用同一形状，唯一真相源是契约 §2.9.2。
nlohmann::json td_list_envelope(const std::optional<std::string>& trading_day,
                                const std::vector<std::string>& online_accounts);

/// 空列表响应的可用性判定（契约 rest §2.9.8）：库确实可读（能开、schema 版本匹配）→
/// 返回 `body`（available:true + 空 items）；否则整体降级（只有 available/reason）。
///
/// 「今天没数据」与「库读不了」必须可区分，否则前端会把降级显示成 0
/// （契约 webui-ws §5 第 13 条）——因此无在线账户/无交易日时也要走这一步。
nlohmann::json td_list_with_availability(nlohmann::json body,
                                         const std::string& trade_db_path,
                                         int busy_timeout_ms);

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_TD_LIST_QUERY_H_
