#ifndef DZTRADER_CTP_TD_STATE_H_
#define DZTRADER_CTP_TD_STATE_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>
#include <magic_enum/magic_enum.hpp>

#include <dztrader/core/json_enum.h>
#include <dztrader/data_type.h>

#include "td/td_compliance_stats.h"  // ComplianceCounters（状态帧 ext.compliance）

namespace dztrader::ctp {

/// 未知枚举累计计数 (按种类分开): 「我们没跟上柜台」与「柜台给了坏数据」处置不同,
/// 合并成一个总数会让运维无从判断该补映射还是该查数据源 (issue #367 用户故事 8).
/// 语义 = 本会话生命周期内累计条数, 日切/断线不清零 (计数器只增不减, 供持续观察).
/// 放在 td_state.h 而非 AccountSession 里: 状态帧 payload 的拼接口径要与它同处一文件,
/// 才能在不链接 CTP 的目标里单测 (td_api_pure_test)。
struct UnknownEnumCounts {
    uint64_t order_status = 0;     ///< 不认识的柜台委托状态
    uint64_t direction = 0;        ///< 不认识的持仓方向
    uint64_t price_type = 0;       ///< 不认识的委托价格类型
    uint64_t position_effect = 0;  ///< 不认识的开平标志

    [[nodiscard]] uint64_t total() const noexcept {
        return order_status + direction + price_type + position_effect;
    }
};

/// CTP 交易网关状态机状态 (17 状态: 连接/登录链 12 段 + 五个失败态)。
/// 参考 mdctp MdState, 扩展以覆盖认证/结算确认/合约加载/结算单查询。
///
/// 失败态 (ADR 0059 / 契约 td-status §2.2): 登录链上任一段失败后**停在它自己那一段**,
/// `progress.current` 取该段数值、不回退到上一段 —— 失败只回答「在哪一段」, 段内原因由
/// `last_error` 承载。五个可失败段各有一个失败态, 常量为 12 + 5 = 17; 链上再没有
/// 「失败就退回上一段」的路径 (连接超时是唯一例外, 它回 `Idle` 且无失败态)。
///
/// 「结算单查询」段 (#739) 刻意**没有失败态**: 它失败只影响归档这一个附加功能, 不影响
/// 交易, 因此失败时只记 WARN + 一条 `popup=false` 通知并照常推进到 `Ready`
/// (契约 td-status §2.2)。
enum class TdState {
    Idle,            ///< 未启动, 初始状态
    Connecting,      ///< API 已 Init, 等待 OnFrontConnected
    Connected,       ///< 前置已连接, 准备认证
    Authenticating,  ///< ReqAuthenticate 已发, 等待 OnRspAuthenticate
    AuthFailed,      ///< 认证失败, 停在 3/10 (不再回退 Connected); 原因见 last_error
    Authenticated,   ///< 认证通过, 准备登录
    LoggingIn,       ///< ReqUserLogin 已发, 等待 OnRspUserLogin
    LoginFailed,     ///< 登录失败, 停在 5/10 (不再回退 Authenticated/Connected); 原因见 last_error
    LoggedIn,        ///< 登录成功, 准备确认结算单
    Confirming,      ///< ReqSettlementInfoConfirm 已发, 等待响应 (超时后重发一次, #790)
    SettlementConfirmFailed,  ///< 结算单确认失败, 停在 7/10 (不再回退 LoggedIn); 原因见 last_error
    LoadingInstruments,       ///< ReqQryInstrument 进行中 (流控重试)
    InstrumentsLoadFailed,    ///< 合约加载失败, 停在 8/10 (不再回退 LoggedIn); 原因见 last_error
    PositionQueryFailed,      ///< 持仓基准查询失败, 停在 8/10 (登录收尾查询段无独立进度格, #790)
    QueryingSettlement,       ///< ReqQrySettlementInfo 进行中 (登录收尾, 9/10); **无失败态** (#739)
    Ready,                    ///< 登录收尾完成, 可下单
    Disconnected              ///< 网络断开, CTP 自动重连中
};

/// 基于 magic_enum 自动派生 TdState 的 JSON 序列化, 字符串与日志一致。
DZ_JSON_ENUM(TdState)

/// 登录链失败原因码 (契约 td-status §2.5 `last_error.code`)。
/// 一个码 = 同一失败阶段里的一种原因; 超时与柜台拒绝同等对待, 靠本枚举区分 (ADR 0059 决策 5)。
/// 13 个码全部可达: 连接超时例外 1 + 认证段 2 + 登录段 5 + 结算确认段 1 + 合约加载段 2
/// + 持仓基准查询段 2 (#790)。
/// **`settlement_timeout` 已随 #790 删除**: 结算确认超时不再进失败态 (超时重发一次, 两次皆无
/// 则继续登录并置 `settlement_unconfirmed` 标记), 该码永不产生, 按「码表全部可达」口径删除。
enum class TdFailureCode {
    ConnectTimeout,       ///< connect_timeout: 30 秒内未收到 OnFrontConnected (回 Idle, 不进失败态)
    AuthRejected,         ///< auth_rejected: OnRspAuthenticate 的 ErrorID != 0 (柜台拒绝认证)
    AuthTimeout,          ///< auth_timeout: 10 秒内未收到认证响应
    LoginRejected,        ///< login_rejected: OnRspUserLogin 的 ErrorID != 0 (柜台拒绝登录)
    LoginTimeout,         ///< login_timeout: 10 秒内未收到登录响应
    LoginParseError,      ///< login_parse_error: 登录响应缺失 / 交易日无效
    DayLoadFailed,        ///< day_load_failed: 当日订单/成交基准装载失败
    LoginSendFailed,      ///< login_send_failed: ReqUserLogin 返回非 0 (发送被拒, 非柜台裁决)
    SettlementRejected,   ///< settlement_rejected: 结算确认被柜台拒绝 / 发送被拒
    InstrumentsRejected,  ///< instruments_rejected: 合约查询发送被拒 / OnRspError / is_last 带错误
    InstrumentsTimeout,   ///< instruments_timeout: 合约加载 5 分钟超时
    PositionRejected,     ///< position_rejected: 持仓基准查询被拒 / 响应不可用 (带错误 rsp_info /
                          ///< OnRspError / 未知持仓方向 / 发送被拒), error_id 无柜台码时为 -1 或 0
                          ///< (#790 / #885)
    PositionTimeout,      ///< position_timeout: 持仓基准查询 5 分钟看门狗超时 (#790)
};

/// 失败原因码的线上字符串 (契约 td-status §2.5 码表)。
const char* td_failure_code_str(TdFailureCode code);

/// 连接超时的用户可读原因 (契约 td-status §2.5 的 `connect_timeout` 文案)。
///
/// 单一来源: 状态机写 `last_error.message`、会话拼通知正文都用它——两处各写一份字面量
/// 时, 改口径必漏一处 (用户会看到状态帧与弹窗说两件不同的事)。
inline constexpr std::string_view kConnectTimeoutReason = "30 秒内未连接上前置";

/// 最近一次登录链失败 (契约 td-status §2.5, 全量随 RTN_TD_STATUS 推送)。
/// 与状态机状态分工: 失败态回答「在哪一段」, 本结构回答「这一段里为什么」。
struct TdLastError {
    std::string code;       ///< 机器码 (td_failure_code_str); 前端按它映射固定文案, 不直接展示
    std::string message;    ///< 用户可读原因 (中文); 空串 = 无详情, 由前端按 code 兜底
    int error_id = 0;       ///< CTP ErrorID (仅 *_rejected 有意义), 其余为 0
    int64_t timestamp = 0;  ///< 失败发生时间 (Unix 秒)

    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(TdLastError, code, message, error_id, timestamp)
};

/// 交易二元健康度 (给策略/风控进程决策用, 与 TdState 细粒度状态独立)。
/// - Up: 已就绪 (Ready 状态, 可下单)
/// - Down: 任何异常或未就绪 (不可下单)
enum class TdHealth {
    Down,  ///< 不可交易
    Up     ///< 可交易
};

/// CTP 柜台特有状态字段（契约 td-status §2.3）：与通用层分层，新增接口类型只换本结构。
struct CtpStatusExt {
    std::string api_version;  ///< 接口库版本字符串，构造时设置一次
    std::string sys_version;  ///< 登录响应中的系统版本；未登录/进入 Idle 时为空串

    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(CtpStatusExt, api_version, sys_version)
};

/// 网关状态, 对 UI 和共享内存可见（契约 td-status §2.1 TdStatus）。
/// 通用层（account_id/state/date/login_time/progress_*/last_error）+ 柜台特有 `ext` 分层：
/// 新增接口类型只换 `ext`，dzweb 与前端按 interface_type 选择 schema。
struct TdStatus {
    std::string account_id;         ///< 账户标识 (per-account 状态上报用)
    std::string date;               ///< 会话交易日 "YYYYMMDD"；未登录/进入 Idle 时为空串
    std::string login_time;         ///< 登录时间；未登录/进入 Idle 时为空串
    TdState state = TdState::Idle;  ///< 当前状态

    // 步骤进度 (UI 可渲染为进度条)
    std::string progress_desc;  ///< 进度描述 (中文)
    int progress_min = 0;       ///< 进度最小值
    int progress_max = 10;      ///< 进度最大值 (td: max=10, md 是 4)
    int progress_current = 0;   ///< 当前进度

    /// 最近一次登录链失败 (契约 td-status §2.5)；null = 无未清空的失败。
    /// 清空时机: 下一次登录尝试被受理 (on_connect) 与转 Ready; 进入 Idle (登出) **不清空**
    /// —— 保留最近一次失败供用户回看 (ADR 0059 决策 6)。
    std::optional<TdLastError> last_error;

    /// 本会话「结算单未确认」标记 (#790, 契约 td-status §2.1/§2.4)。
    ///
    /// 结算确认两次尝试均无响应时置 true 并继续登录: 账户可以走到就绪, 但柜台是否确认过
    /// 当日结算单未知, 下单可能被拒 —— 必须让运维看见「本次会话降级运行」。
    /// 与 `last_error` **分开**: 后者是「上次失败」语义且在转 Ready 时清空, 复用会让本标记
    /// 被 Ready 清掉, 前端登录 pending 的清除判据也会被污染 (契约 td-status §2.5 前端义务 1)。
    /// 清空时机见契约 §2.4（下一次登录尝试被受理 / 结算确认成功 / 进入 Idle）。
    bool settlement_unconfirmed = false;

    CtpStatusExt ext;  ///< 柜台特有字段 (interface_type = ctp)

    NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(TdStatus,
                                                account_id,
                                                date,
                                                login_time,
                                                state,
                                                progress_desc,
                                                progress_min,
                                                progress_max,
                                                progress_current,
                                                last_error,
                                                settlement_unconfirmed,
                                                ext)
};

/// RTN_TD_STATUS 的 payload: 状态机快照 + `ext` 里的未知枚举计数与合规计数
/// (契约 td-status §2.3)。计数挂在 `ext` 下按种类分开 (issue #367 用户故事 8), 不覆盖
/// 状态机自身字段。
/// 实现在 td_state.cpp: 与 TdStatus 同处一个不依赖 CTP 头的目标, 便于单测。
///
/// 合规计数（#585）随状态帧带出 = 运维/前端读取「实时统计」的通道：`AccountSession`
/// 的计数变化会进重推键（`td_status_publish_key`），因此每笔报/撤单都会刷新一帧。
///
/// **不要用它直接写帧**：状态机不持有 `account_id`，直出的 payload 该字段恒为空串，
/// 会被前端按「非法帧」整帧丢弃（#508）。写帧点必须用 {@link td_status_payload_for}。
/// 本函数保留 public 供 payload 纯逻辑单测（ext / last_error 序列化契约）。
///
/// @param compliance 合规计数器（缺省 = 全 0；日切后 / 未配置时即全 0）
nlohmann::json td_status_payload(const TdStatus& status,
                                 const UnknownEnumCounts& counts,
                                 const ComplianceCounters& compliance = {});

/// 填好 `account_id` 的 RTN_TD_STATUS payload（契约 td-status §3）。
///
/// `account_id` 必须与帧头 `instance_id` 逐字相等，且**不允许为空**——消费方按「空 = 非法帧」
/// 整帧丢弃，这是挡住「把 A 账户状态挂到 B 账户上」的唯一位点（#508：此前恒为空，导致
/// 交易日 / 登录时间 / 上次失败在 UI 上从不显示）。
///
/// 为什么 account_id 作为参数单独传入、而不是要求 `TdStatus` 自带：状态机刻意不持有该字段
/// （一个 per-account 实例不该知道自己的全局标识，`TdStateMachine` 由 `AccountSession` 持有），
/// 只有写帧点知道。实现取副本赋值，**不修改**调用方传入的 `TdStatus`。
nlohmann::json td_status_payload_for(const TdStatus& status,
                                     const std::string& account_id,
                                     const UnknownEnumCounts& counts,
                                     const ComplianceCounters& compliance = {});

/// 状态转移返回的通知信息。
/// 与 mdctp MdNotification 模式一致, 调用方应通过 notify_ui 发送给前端。
///
/// **登录链失败（popup=true）是 ADR 0080 的 toast 白名单**；成功/就绪/断开等 INFO 的通知
/// 传 popup=false（只进消息中心）。`message` 只是通用的兜底文案：登录成功 / 登出两条 INFO
/// 的正文由 `AccountSession` 用账户展示名重写（「账户 {展示名} 登录成功」等）；「交易就绪」
/// 与登录成功合并为一条、不再单独发送（返回值被刻意丢弃）；失败链则用 `*_failed_message()`
/// 拼具体场景（见 `push_notification`）。
struct TdNotification {
    DzNotifyLevel level = DZ_NOTIFY_INFO;  ///< INFO/WARN/ERROR
    bool popup = false;                    ///< 是否出常驻 toast（ADR 0080：唯一的呈现面判据）
    std::string message;                   ///< 中文消息
};

/// TdState → 策略可见三态聚合映射 (spec §2.1)。
/// Ready 与 TdHealth::Up 同一判定点; 内部状态演进不得破坏此映射的稳定性。
/// 失败态属「会话未就绪」: 与它停住的那一段同类, 归 LoggingIn (契约 account-status)。
DzAccountState account_state_of(TdState state) noexcept;

/// CTP 交易网关的状态机。
/// 不依赖 CTP SDK 或共享内存, 可完全独立测试。
/// per-account 实例 (AccountSession 持有), 不持有 account_id (由 AccountSession 管理)。
class TdStateMachine {
public:
    TdStateMachine();

    // --- 状态查询 ---
    TdState state() const { return status_.state; }
    const TdStatus& status() const { return status_; }

    /// 设置 CTP API 版本字符串 (构造时调用一次)。
    void set_api_version(const std::string& version) { status_.ext.api_version = version; }

    // --- 状态转移 ---
    // 每个方法返回可选通知, 调用方应发送给 UI

    /// connect() 请求时调用。仅在 Idle 状态有效；同时清空 last_error
    /// (登录尝试被受理, 契约 td-status §2.5 清空时机)。
    std::optional<TdNotification> on_connect();

    /// disconnect() 请求时调用。任意状态均有效。
    std::optional<TdNotification> on_disconnect();

    /// CTP OnFrontConnected 触发时调用。
    std::optional<TdNotification> on_front_connected();

    /// CTP OnFrontDisconnected 触发时调用。
    std::optional<TdNotification> on_front_disconnected(int reason);

    /// 连接超时触发时调用 (定时器回调)。仅在 Connecting 状态有效, 回退到 Idle。
    /// 与 on_front_disconnected 语义不同: 超时意味着从未连上, 不是断线。
    ///
    /// **例外路径 (ADR 0059 决策 7)**: 连接超时发生在登录链第一段之前, 没有失败阶段可停,
    /// 因此**不进失败态**——仍回 `Idle`(= Offline 三态, 唯一允许直接发起登录的端点)。
    /// 失败原因照写 `last_error` (`code` = connect_timeout), 用户从那里读原因。
    /// 给它失败态会把「从未连上」报成「登录中」, 改变 `ACCOUNT_STATUS` 对策略侧的语义。
    std::optional<TdNotification> on_connect_timeout();

    /// ReqAuthenticate 发送时调用。Connected -> Authenticating。
    std::optional<TdNotification> on_req_authenticate();

    /// 认证成功时调用。
    std::optional<TdNotification> on_authenticate_success();

    /// 认证失败时调用 (柜台拒绝 ErrorID != 0 / 10 秒超时)。
    /// 停在 `AuthFailed` (3/10「认证失败」), **不再回退到 `Connected`** (ADR 0059 决策 1)。
    /// 段内原因写入 `last_error` (契约 td-status §2.5):
    /// @param code 失败原因码 (auth_rejected / auth_timeout)
    /// @param message 用户可读原因 (中文; CTP ErrorMsg 原文或空串 = 无详情)
    /// @param error_id CTP ErrorID (仅 auth_rejected 有意义, 超时传 0)
    std::optional<TdNotification> on_authenticate_failed(TdFailureCode code,
                                                         const std::string& message,
                                                         int error_id = 0);

    /// ReqUserLogin 发送时调用。Connected/Authenticated -> LoggingIn。
    std::optional<TdNotification> on_req_login();

    /// 登录成功时调用, 同步 order_ref_ (由 AccountSession 处理, 状态机只更新状态)。
    std::optional<TdNotification> on_login_success(const std::string& sys_version,
                                                   const std::string& date,
                                                   const std::string& login_time);

    /// 登录失败时调用 (柜台拒绝 ErrorID != 0 / 10 秒超时 / 响应解析失败 / 基准装载失败)。
    /// 停在 `LoginFailed` (5/10「登录失败」), **不再回退到 `Authenticated`(4) / `Connected`(2)**
    /// (ADR 0059 决策 1)。失败位置与「是否经过认证」无关——链走到哪一段就停在哪一段。
    /// 段内原因写入 `last_error` (契约 td-status §2.5):
    /// @param code 失败原因码 (login_rejected / login_timeout / login_parse_error /
    /// day_load_failed / login_send_failed)
    /// @param message 用户可读原因 (中文; CTP ErrorMsg 原文或空串 = 无详情)
    /// @param error_id CTP ErrorID (仅 login_rejected 有意义, 其余传 0)
    std::optional<TdNotification> on_login_failed(TdFailureCode code,
                                                  const std::string& message,
                                                  int error_id = 0);

    /// ReqSettlementInfoConfirm 发送时调用。LoggedIn -> Confirming。
    std::optional<TdNotification> on_req_settlement_confirm();

    /// 结算单确认成功时调用。
    std::optional<TdNotification> on_settlement_confirmed();

    /// 结算单确认失败时调用 (柜台明确拒绝 ErrorID != 0 / 发送被拒)。
    /// 停在 `SettlementConfirmFailed` (7/10「结算单确认失败」), **不再回退到 `LoggedIn`(6)**
    /// (ADR 0059 决策 1)。回退后的 `LoggedIn` 是正常中间态, 界面看不出异常 —— 这正是本票
    /// 要消灭的「已登录却下不了单」形态。
    /// **超时不走本出口 (#790)**: 看门狗超时先重发一次, 两次皆无响应才由
    /// {@link on_settlement_unconfirmed} 继续登录并置标记 —— 不再误报为失败。
    /// 段内原因写入 `last_error` (契约 td-status §2.5):
    /// @param code 失败原因码 (settlement_rejected)
    /// @param message 用户可读原因 (中文; CTP ErrorMsg 原文或空串 = 无详情)
    /// @param error_id CTP ErrorID (柜台拒绝响应有意义; 发送被拒传 0)
    std::optional<TdNotification> on_settlement_confirm_failed(TdFailureCode code,
                                                               const std::string& message,
                                                               int error_id = 0);

    /// 结算单确认两次尝试均无响应时调用 (#790)。Confirming -> LoadingInstruments,
    /// 并置 `settlement_unconfirmed = true` 后继续登录链 (契约 td-status §2.2/§2.4)。
    ///
    /// **不是失败态**: 账户照常走到就绪, 只是「本次会话结算单未确认」——所以不写
    /// `last_error` (那是「上次失败」语义, 混淆会让前端登录 pending 判据出错)、也不弹窗;
    /// 可见性由状态帧的显式标记承担。
    std::optional<TdNotification> on_settlement_unconfirmed();

    /// ReqQrySettlementInfo 发送时调用 (#739)。LoadingInstruments -> QueryingSettlement。
    /// 进度 9/10「查询结算单...」; **没有失败态** —— 查询失败/超时由调用方 WARN +
    /// `popup=false` 通知后调用 {@link on_settlement_query_done} 继续收尾。
    std::optional<TdNotification> on_req_settlement_query();

    /// 结算单查询收口时调用 (#739, 成功 / 失败 / 超时**都**调用)。
    /// QueryingSettlement -> Ready; 转 Ready 时清空 last_error (契约 td-status §2.5)。
    std::optional<TdNotification> on_settlement_query_done();

    /// 合约加载失败时调用 (查询发送被拒 / `OnRspError` 错误响应 / `is_last` 带错误 / 5 分钟超时)。
    /// 停在 `InstrumentsLoadFailed` (8/10「合约加载失败」), **不再回退到 `LoggedIn`(6)**
    /// (ADR 0059 决策 1)。段内原因写入 `last_error` (契约 td-status §2.5):
    /// @param code 失败原因码 (instruments_rejected / instruments_timeout)
    /// @param message 用户可读原因 (中文; 柜台 ErrorMsg 原文或空串 = 无详情)
    /// @param error_id CTP ErrorID (仅 instruments_rejected 的柜台响应有意义, 其余传 0)
    std::optional<TdNotification> on_instruments_load_failed(TdFailureCode code,
                                                             const std::string& message,
                                                             int error_id = 0);

    /// 持仓基准查询失败 (重试预算用尽) 时调用 (#790)。
    /// 停在 `PositionQueryFailed` (8/10「持仓查询失败」——该段在登录收尾链里没有独立进度格),
    /// 不转 Ready、不自动恢复 (ADR 0049 决策 3)。段内原因写入 `last_error`
    /// (契约 td-status §2.5):
    /// @param code 失败原因码 (position_rejected / position_timeout)
    /// @param message 用户可读原因 (中文; 空串 = 无详情)
    /// @param error_id CTP ErrorID (仅柜台错误响应有意义; OnRspError 无 rsp_info 时为 -1, 其余传 0)
    std::optional<TdNotification> on_position_query_failed(TdFailureCode code,
                                                           const std::string& message,
                                                           int error_id = 0);

private:
    void set_state(TdState new_state);

    /// 记录最近一次失败 (契约 td-status §2.5, 时间戳取当前 Unix 秒)。
    void set_last_error(TdFailureCode code, const std::string& message, int error_id);

    TdStatus status_;
};

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_STATE_H_
