#ifndef DZTRADER_CTP_TD_API_PURE_H_
#define DZTRADER_CTP_TD_API_PURE_H_

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <dztrader/types.h>                    // dztrader::AccountState
#include <dztrader/platform/td_account_ops.h>  // dztrader::platform::PasswordUpdateReq（契约唯一类型源）

#include "common/trading_calendar.h"  // AutoLoginSchedView (自动调度决策入参)
#include "td/td_config.h"
#include "td/td_state.h"  // TdState (会话拆除判据)

namespace dztrader::ctp {

// ============================================================================
// 纯函数声明 (实现在 td_api_pure.cpp, 供单元测试直接编译, 不依赖 TdApi 类和 CTP 头)
// 与 md_api.h 声明 apply_config_op / find_current_broker_in 的模式一致。
//
// 声明单源：本头是这些纯函数的**唯一声明处**——`td_api.h`（CTP 协调层）include 本头，
// `td_api_pure.cpp` 与各 `td_*_test.cpp` 直接 include 本头，不再各自本地重声明
// （本地重声明曾导致多处手工同步，漏改即编译失败，见 #465）。
// ============================================================================

/// 纯粹的 op 应用: switch(req.op) 修改 cfg, 无副作用无 I/O。
/// @throws std::invalid_argument 若 op 非法或参数越界 (如重复 AddAccount / UpdateAccount 不存在)
void apply_config_op(TdConfig& cfg, const TdConfigOpReq& req);

/// 在 accounts 中查找 account_id 对应的账户 (纯函数)。
/// account_id 为空或未找到时返回 nullptr。
const AccountConfig* find_current_account_in(const std::vector<AccountConfig>& accounts,
                                             const std::string& account_id);

/// 在 cfg.accounts 中查找 account_id 对应的账户 (纯函数, 便捷重载)。
/// account_id 为空或未找到时返回 nullptr。委托给 find_current_account_in(cfg.accounts, ...)。
const AccountConfig* find_account_in(const TdConfig& cfg, const std::string& account_id);

/// 账户级 `risk_control_enabled` → 风控开关的**有效值**（ADR 0068 决策 9 / #584）。
///
/// **为什么抽成纯函数**：这是「输入 → 有效值」的唯一映射。`TdApi::make_rules_snapshot` 用它
/// 填 `TradingRulesSnapshot` 的 `account_risk_enabled`，拍平结果再落进
/// `ResolvedRules::risk_enabled`（下单热路径的 `RiskContext::enabled`）。三个环节里只有这一
/// 环在 `TdApi` 上、进不了测试目标（`TdApi` 构造需要真事件通道与线程）；不抽出来，
/// 「配置改了但拦截仍按旧值」这类故障只能靠读代码确认。
///
/// 配置里找不到该账户 → `false`（未配置即不开启，与 `AccountConfig::risk_control_enabled`
/// 的默认值一致）。**不存在第二个独立开关**：品种/合约层的规则补丁没有风控开关字段，
/// 因此本函数是该布尔到拦截行为的唯一来源。
bool effective_risk_enabled(const TdConfig& cfg, const std::string& account_id);

/// 账户级暂停交易开关 → 有效值（合规文档 5.5.1 条「限制账号交易权限」，[#586] / ADR 0070 决策 7）。
///
/// `true` 时该账户的**新报单**在 `AccountSession::place_order` 本地被拒（推
/// `ORDER_REPORT(Rejected)`，不写 `RISK_REJECT`）；**撤单不受影响**。
///
/// **为什么也抽成纯函数**：与 {@link effective_risk_enabled} 同理——「输入 → 有效值」的映射
/// 若分散在 `TdApi`（构造需要真通道与线程）里，「改了开关但拒单仍按旧值」只能靠读代码确认。
/// 它比风控那条更需要测试：这条路径唯一的证据是「暂停后单仍然下得去/下不去」。
///
/// @note 缺省方向与风控**相反**：配置里找不到该账户 → `true`（暂停，fail-closed）。
///   暂停是应急止损，状态不明时假定未暂停会把本该拦下的单发出去。
bool effective_trading_paused(const TdConfig& cfg, const std::string& account_id);

/// 会话是否已终止、应被主循环拆除 (#495 / ADR 0059 决策 7)。
///
/// 连接超时是唯一「会话对象还在、状态机已回 `Idle`」的组合：不拆掉它，下一次 `TD_CONNECT`
/// 会被 `connect_account_by_id` 的幂等守卫（`find_session != nullptr` → skip）静默跳过，
/// 而 `Idle` 下前端又禁用登出 —— 账户既登录不了也登不出。判据抽在本层是为了让「不做就死锁」
/// 这条不可逆决策有可失败的单元测试（`td_api.cpp` 不参与任何测试目标）。
///
/// @param state 会话状态机的当前态
/// @return true = 已终止（`Idle`），主循环 sweep 应推终态并 erase
bool session_should_be_reaped(TdState state) noexcept;

/// 2115 查询路由: queried 为空串 = 查全部 (true); 否则命中配置才应答 (不在配置不回, master 兜底)
bool account_query_matches(const std::vector<std::string>& configured, const std::string& queried);

/// 2018 三态去重判定 (契约 account-status 场景 2/3): 非强制时, 同态同交易日且非 Offline 不推;
/// 同态但 `date` 变化 (日切) 必推; Offline 恒推 (删账户/崩溃兜底语义)。
/// `last_date`/`next_date` 是帧内交易日 (已由 account_status_date 归一化: 非 Ready 恒 0)。
/// force (快照/查询应答) 绕过去重。
bool should_push_account_status(dztrader::AccountState last,
                                int32_t last_date,
                                dztrader::AccountState next,
                                int32_t next_date,
                                bool force);

/// "YYYYMMDD" -> 距纪元天数; 空串/非法回落 0 (契约: 非 Ready 或缺失交易日 = 0)。
/// Date::from_string 抛异常在此消化。
int32_t epoch_day_from_yyyymmdd(const std::string& yyyymmdd);

/// 契约 account-status: 帧内 `date` 仅 Ready 时为登录返回交易日, 其余状态恒 0。
/// 非法/缺失交易日回落 0。
int32_t account_status_date(dztrader::AccountState state, const std::string& date);

/// dztrader::FRAME_TD_REFRESH_REQ payload（契约 td-refresh）：调用方追踪字段 request_id 原样记录。
struct TdRefreshReq {
    std::string account_id;  ///< 目标账户（非空）
    int64_t request_id = 0;  ///< 调用方追踪 ID（可选，缺失 = 0；非整数视为非法帧）
};

/// 解析并校验 TD_REFRESH_REQ JSON payload（契约 td-refresh §校验）。
/// 成功返回 true；失败返回 false 并写 `error` 原因（invalid_json / payload_not_object /
/// invalid_account_id / invalid_request_id），调用方整帧忽略并记 WARN。
bool parse_td_refresh_req(std::string_view payload, TdRefreshReq* out, std::string* error);

/// dztrader::FRAME_TD_PASSWORD_UPDATE_REQ payload（契约 td-account-ops「修改密码」/ #931）。
///
/// 字段与 JSON 键集合的**唯一真相源**是平台头 `platform::PasswordUpdateReq`（与批量撤单
/// 直接复用平台类型的口径一致）；本别名仅保留 td 侧既有符号名，不重复定义字段。
/// 密码字段为敏感值，只供 CTP 请求构造、会话内存回写与失败原因脱敏，不得出现在日志 /
/// 通知 / RSP / 错误原因中。解析校验见 `parse_td_password_update_req`。
using TdPasswordUpdateReq = platform::PasswordUpdateReq;

/// 解析并校验 TD_PASSWORD_UPDATE_REQ JSON payload（契约 td-account-ops「校验」）。
///
/// 显式校验全部必填字段，不依赖 `WITH_DEFAULT` 宽松解码；未知字段按总则 §8 忽略。
/// 失败返回 false 并写 `error` 原因码（不含任何密码值）：
/// `invalid_json` / `payload_not_object` / `invalid_account_id` / `invalid_password_type` /
/// `invalid_old_password` / `invalid_new_password` / `invalid_request_id` /
/// `invalid_currency_id`（`out == nullptr` 为 `null_output`）。
/// 成功时把规范化结果写入 `*out`（失败时不修改 `*out`）。
bool parse_td_password_update_req(std::string_view payload,
                                  TdPasswordUpdateReq* out,
                                  std::string* error);

/// dztrader::FRAME_TD_TRANSFER_REQ payload（契约 td-account-ops「出入金请求」/ #932）。
///
/// 字段与 JSON 键集合的唯一真相源是平台头 `platform::TransferReq`；本别名仅保留 td
/// 侧既有符号名。`bank_password` / `future_password` 为敏感值，不得出现在日志 / 通知 /
/// RSP / 错误原因中。解析校验见 `parse_td_transfer_req`。
using TdTransferReq = platform::TransferReq;

/// 解析并校验 TD_TRANSFER_REQ JSON payload（契约 td-account-ops「出入金请求」）。
///
/// 显式校验必填键存在性与 JSON 类型，不依赖 `WITH_DEFAULT` 宽松解码；未知字段按总则 §8
/// 忽略。失败返回 false 并写 `error` 原因码（不含任何密码值）：
/// `invalid_json` / `payload_not_object` / `invalid_account_id` / `invalid_trade_code` /
/// `invalid_bank_id` / `invalid_bank_account` / `invalid_bank_password` /
/// `invalid_future_password` / `invalid_currency_id` / `invalid_trade_amount` /
/// `invalid_cust_type` / `invalid_request_id`（`out == nullptr` 为 `null_output`）。
/// 成功时把规范化结果写入 `*out`（`currency_id` 缺省/空串归一为 `"CNY"`；失败时不修改
/// `*out`）。
bool parse_td_transfer_req(std::string_view payload, TdTransferReq* out, std::string* error);

/// dztrader::FRAME_TD_BANK_BALANCE_REQ payload（契约 td-account-ops「银行余额查询」/ #934）。
///
/// 字段与 JSON 键集合的唯一真相源是平台头 `platform::BankBalanceReq`；本别名仅保留 td
/// 侧既有符号名。`bank_password` / `future_password` 为敏感值，不得出现在日志 / RSP /
/// 错误原因中。解析校验见 `parse_td_bank_balance_req`。
using TdBankBalanceReq = platform::BankBalanceReq;

/// 解析并校验 TD_BANK_BALANCE_REQ JSON payload（契约 td-account-ops「银行余额查询」）。
///
/// 显式校验必填键存在性与 JSON 类型，不依赖 `WITH_DEFAULT` 宽松解码；未知字段按总则 §8
/// 忽略。失败返回 false 并写 `error` 原因码（不含任何密码值）：
/// `invalid_json` / `payload_not_object` / `invalid_request_id` / `invalid_account_id` /
/// `invalid_bank_id` / `invalid_bank_account` / `invalid_bank_password` /
/// `invalid_future_password` / `invalid_currency_id` / `invalid_cust_type`
/// （`out == nullptr` 为 `null_output`）。成功时把规范化结果写入 `*out`（`currency_id`
/// 缺省/空串归一为 `"CNY"`；`cust_type` 缺省为 0；失败时不修改 `*out`）。
bool parse_td_bank_balance_req(std::string_view payload, TdBankBalanceReq* out, std::string* error);

/// 账户上次推送的状态缓存 (三态去重口径: 状态 + 帧内交易日)。
/// 同态但交易日变化 (日切) 必须重推 (契约场景 3), 故缓存不能只存状态。
struct AccountStatusCache {
    dztrader::AccountState state = dztrader::AccountState::Offline;  ///< 上次推送的三态
    int32_t date = 0;  ///< 上次推送的帧内交易日 (account_status_date)
};

// ============================================================================
// #791 登录失败自动恢复与柜台锁号
// （契约《帧契约：交易账户连接控制》「登录失败自动恢复」/《帧契约：自动登录/登出排程》
//   「运行时排程语义」）
// ============================================================================

/// 登录链失败态（契约 td-status §2.2 五态）：`AuthFailed` / `LoginFailed` /
/// `SettlementConfirmFailed` / `InstrumentsLoadFailed` / `PositionQueryFailed`。
///
/// **判据用途**：自动登录排程的「该不该恢复」只看这五个状态。停在失败态的会话对象仍在
/// `sessions_` 里（回收判据只认 `Idle`），把它当成「已登录」正是 #791 修掉的缺陷；
/// 反过来，进行中的状态也绝不能被打断，所以恢复动作只能由本函数命中时触发。
bool td_state_is_login_failure(TdState state) noexcept;

/// 登录链进行中态（连接中 → 收尾查询，含登录成功后尚未就绪的各段）。
///
/// **test-only 接缝**：生产代码只用失败态判据 {@link td_state_is_login_failure} 决定是否
/// 动手（进行中态不在该集合里，天然不被恢复机制触碰）；本函数的存在是为了让
/// 「进行中状态一律不打断」这条不变量在纯函数测试里被显式穷举，而不是只靠「失败态清单
/// 补集」间接表达——补集会被将来新增的状态悄悄扩大。
bool td_state_is_login_in_progress(TdState state) noexcept;

/// 登录是否已成功建立（状态机已越过柜台受理 `ReqUserLogin` 的成功点：`LoggedIn` 及其后的
/// 链段）。判据用途：柜台锁号标记只在登录成功后清除（柜台侧失败计数随登录成功复位）。
/// `Disconnected` 不算——它可能来自 `Ready`，也可能来自连接中，不构成「登录成功过」的证据。
bool td_state_login_established(TdState state) noexcept;

/// 柜台锁号错误码（`third_party/ctp/{linux,windows}/error.xml`，两平台同值同文案）：
/// - 75  `LOGIN_FORBIDDEN`「连续登录失败次数超限，登录被禁止」
/// - 143 `IP_FORBIDDEN`「您登录失败次数过多，IP 被禁止登入CTP」
/// - 4060 `AUTH_IP_FORBIDDEN`「您认证失败次数过多，IP 进入认证禁止列表」
inline constexpr int kCtpLoginForbiddenErrorId = 75;
inline constexpr int kCtpIpForbiddenErrorId = 143;
inline constexpr int kCtpAuthIpForbiddenErrorId = 4060;

/// 是否柜台锁号错误码（75 / 143 / 4060）。命中 = 必须人工改配置或联系柜台解除，自动重试
/// 只会把账户 / IP 打得更死——这是 #791「不做周期性定时重试」的直接理由。
bool td_is_login_lockout_error(int error_id) noexcept;

/// 锁号错误码的用户可读原因（中文，用于 NOTIFY_UI 正文）；非锁号码返回空串。
std::string_view td_login_lockout_reason(int error_id) noexcept;

/// 进程级柜台锁号标记（#791）。
///
/// **为什么是进程级**：会话对象登出即销毁，而柜台锁号不会因本地登出解除——标记放会话里
/// 等于每次重登就忘掉，自动重试继续打柜台。按 #786 拍板，「命中即停止自动重试」的作用域
/// 也是进程级：IP 级锁号（143 / 4060）本就约束同一 IP 上的全部账户，且必须人工改配置，
/// 半自动地跳过某一个账户只会让人误以为系统还在工作。
///
/// 状态只有两条迁移：观察到登录链失败态且 `last_error.error_id` 命中锁号三码 → 置位；
/// 观察到**登录成功迁移**（{@link td_state_login_established} 未建立 → 已建立）→ 清除。
class TdLoginLockout {
public:
    /// 观察一条会话状态快照（主循环 sweep 每轮每账户调用一次）。
    /// @param error_id `last_error.error_id`（无失败记录传 0）
    /// @return 本次是否**新置位**——调用方据此只推一条告知（已置位时不重复打扰）
    bool observe_login_failure(TdState state, int error_id) noexcept;

    /// 观察一条会话状态迁移，登录成功时清除标记。
    ///
    /// 判据是**迁移**而不是当前态：锁号命中时进程里可能本来就有别的就绪账户，若按当前态
    /// 判定，标记会在置位后的下一轮 sweep 被那个既有就绪账户立刻清掉，等于没置位。
    /// @param previous 上一次观察到的状态（无历史时传与 current 相同的值，不构成迁移）
    /// @param current 当前状态
    /// @return 本次是否清除
    bool observe_login_established(TdState previous, TdState current) noexcept;

    [[nodiscard]] bool locked() const noexcept { return locked_; }

private:
    bool locked_ = false;
};

/// 自动调度决策（td 多账户版，契约《帧契约：自动登录/登出排程》「运行时排程语义」）。
///
/// 正常语义与 `evaluate_sched_action` 逐字一致（`enabled=false` 零动作 / 交易日窗口 /
/// 登出优先 / 跨午夜区间）；`Recover` 是 #791 新增的第四种结果：**登录时刻**已有会话、
/// 且其中有会话停在登录链失败态 → 只对这些会话执行「先登出、再登录」。
///
/// 为什么不是把 `is_logged_in` 改成「会话就绪」直接喂 `evaluate_sched_action`：那个布尔
/// 同时门控登出（`is_logged_in` 为真才在 `logout_time` 拆会话），改口径会让「有会话但
/// 没就绪」的进程在登出时刻不再清理。本函数把两个方向拆开，登出判据保持「存在会话」。
enum class TdSchedDecision {
    None,     ///< 无动作
    Login,    ///< 登录时刻且无会话：为 enabled 且无会话的账户发起登录（既有行为）
    Logout,   ///< 登出时刻且存在会话：断开全部会话（既有行为，登出优先）
    Recover,  ///< 登录时刻且存在失败态会话：仅对失败态会话执行「先登出、再登录」（#791）
};

/// 评估当前分钟的自动调度决策。
/// @param has_any_session 当前是否存在任意会话（登出判据，保持既有语义）
/// @param has_failed_session 是否存在停在登录链失败态的**启用**账户会话（恢复判据）
TdSchedDecision evaluate_td_sched_decision(const AutoLoginSchedView& sched,
                                           int weekday,
                                           std::string_view hh_mm,
                                           bool has_any_session,
                                           bool has_failed_session);

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_API_PURE_H_
