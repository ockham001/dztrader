#include "td/td_account_session_pure.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iterator>
#include <limits>
#include <string_view>

#include <dztrader/date_time/date.h>
#include <dztrader/platform/account_identity.h>

namespace dztrader::ctp {

namespace {

/// 通用失败态登录链失败之后的「会怎样 + 下一步」(#808; 五段共用).
///
/// #496 起四个可失败段都停在各自失败态 (ADR 0059 决策 1; #790 加第五个「持仓基准查询」),
/// 界面本身已显示异常, 所以这些文案不再需要交代「停在哪个正常中间态」——(#488 时结算/合约会回滚到
/// `LoggedIn` 这个正常中间态, 必须额外解释「看起来像正常」, 现在不成立了)。
///
/// #791 起恢复是**自动**的: 排程在下一个登录时刻对失败态会话执行「先登出、再登录」两段式,
/// 因此通用失败态只承诺「本次登录不再重试、下一个登录时刻自动恢复」, 不再要求用户手动登出重登
/// (#808)。各段完全一致, 单源化避免改一处漏一处。
constexpr std::string_view kAccountAutoRecoverConsequence =
    "本次登录不再重试，下一个登录时刻将自动登出重登";

/// 柜台锁号三码命中之后的「会怎样 + 下一步」(#808 / #791).
///
/// 锁号命中后进程级标记会拦下后续全部自动登录与自动恢复 (#791), 直到人工改配置 / 联系期货公司
/// 解除限制并登录成功。这是**唯一**仍然「不会自动重试」的失败情形, 因此与通用失败态分成两条
/// 文案: 说成「下一个登录时刻自动恢复」会让操作员一直等一个永远不会发生的重登。
constexpr std::string_view kAccountLockoutConsequence = "已停止自动重试，需人工检查配置";

/// 登录链失败通知正文的统一拼装 (五条文案的唯一形状).
///
/// 五个失败出口的正文只有「前缀」不同, 其余完全一致 —— 各自写一遍
/// `if (reason.empty()) ... else ...` 会让「空原因不产出残缺括号」这条规则
/// 有多个可能漏改的副本。抽在这里之后, 下面各函数只剩各自的前缀取值。
/// @param is_timeout true = 用超时前缀 (ADR 0059 决策 5: 超时与柜台拒绝同等对待,
///   只有「谁没响应」不同, 处置完全一致, 因此不分裂成两套文案模板)
/// @param lockout true = 柜台锁号三码命中 (#808): 用「已停止自动重试」而不是通用失败态的
///   「下一个登录时刻自动恢复」——锁号后自动登录/恢复都被进程级标记拦下 (#791)
std::string failure_message(bool is_timeout,
                            const char* failure_prefix,
                            const char* timeout_prefix,
                            const std::string& reason,
                            bool lockout) {
    const char* prefix = is_timeout ? timeout_prefix : failure_prefix;
    const std::string_view consequence =
        lockout ? kAccountLockoutConsequence : kAccountAutoRecoverConsequence;
    if (reason.empty()) {
        // 空原因不产出「（）」这种残缺文案.
        return std::format("{}，{}", prefix, consequence);
    }
    return std::format("{}（{}），{}", prefix, reason, consequence);
}

/// 解析 CTP 回报自带的 8 位 "YYYYMMDD" (委托/成交回报的 TradingDay 字段).
/// 先做长度与字符校验再交给 Date: 回报字段是定长字符数组, 空位填充 / 分隔符 / 缓冲区
/// 没清零都会落到这里, 不能靠 Date 的异常兜底 (它只为「月日越界」抛).
///
/// **不复用 `parse_ctp_date`** (td_ctp_mapping.cpp): 那个头携带 CTP 结构体头
/// (`ThostFtdcUserApiStruct.h`), 纯逻辑模块与纯函数测试目标都不链它; 且它用 `strlen` 读
/// 定长 `char[9]`, 字段没带 NUL 时会越界 —— 这里按 8 位上限读、再校验第 9 字节是终止符。
/// 两处判据必须同步 (长度 / 纯数字 / 日历合法性), 改一处就要看另一处。
/// @return true = 解析成功 (写入 *out); false = 长度 / 字符 / 日历非法
bool parse_report_trading_day(const char* yyyymmdd, int32_t* out) noexcept {
    if (yyyymmdd == nullptr || out == nullptr) {
        return false;
    }
    constexpr size_t kDateLen = 8;
    for (size_t i = 0; i < kDateLen; ++i) {
        if (yyyymmdd[i] < '0' || yyyymmdd[i] > '9') {
            return false;
        }
    }
    if (yyyymmdd[kDateLen] != '\0') {
        return false;
    }
    try {
        *out = dztrader::Date::from_string(yyyymmdd, "%Y%m%d").days_since_epoch();
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

}  // namespace

std::string normalize_order_ref(const std::string& order_ref) {
    // 空字符串或非数字字符原样返回 (外部订单可能传入非数字 OrderRef)
    if (order_ref.empty()) {
        return order_ref;
    }
    for (char c : order_ref) {
        if (c < '0' || c > '9') {
            return order_ref;
        }
    }
    // 解析为 long long 后用 %012lld 归一化 (与 td_ctp_mapping.cpp 的 %012lld 一致).
    // 超过 12 位的数字串 `stoll` 仍成功、%012lld 会原样输出更多位 —— 与「左补零到 12」语义
    // 一致（不截断），因此不需要单独分支。
    try {
        long long val = std::stoll(order_ref);
        char buf[24];
        std::snprintf(buf, sizeof(buf), "%012lld", val);
        return std::string(buf);
    } catch (...) {
        // 溢出 stoll 范围, 原样返回
        return order_ref;
    }
}

const dztrader::OrderId* OrderRefMap::resolve_by_order_ref(const SessionKey& session,
                                                           const std::string& order_ref) const {
    const std::string key_ref = normalize_order_ref(order_ref);
    // ① 精确会话键优先。跨会话复用同一 OrderRef 时，本会话的条目必须压过任何别的会话 ——
    //    这是 #810 的核心：后写不再覆盖先写，两个会话各查各的。
    auto it = ref_to_id_.find(RefKey{session.front_id, session.session_id, key_ref});
    if (it != ref_to_id_.end()) {
        return &it->second;
    }
    // ② 回退到「会话未知」档：登录日装载从库里重建的旧单没有会话坐标（历史行 / 单值键路径），
    //    重启后 CTP 重放这些委托只能靠它命中旧 order_id（#553 能力，不得退化）。
    //    **顺序不能反过来**——未知档先命中会让新会话的同号委托被旧单抢走，正是本票要消的错。
    it = ref_to_id_.find(RefKey{0, 0, key_ref});
    if (it != ref_to_id_.end()) {
        return &it->second;
    }
    return nullptr;
}

const dztrader::OrderId* OrderRefMap::find_by_order_ref(const SessionKey& session,
                                                        const std::string& order_ref) const {
    return resolve_by_order_ref(session, order_ref);
}

const dztrader::OrderId* OrderRefMap::find_by_order_ref(const std::string& order_ref) const {
    // 没有会话坐标的调用方（历史路径 / 测试）：只能查会话未知档，精确档无从谈起。
    return resolve_by_order_ref(unknown_session(), order_ref);
}

void OrderRefMap::insert_by_order_ref(const SessionKey& session,
                                      const std::string& order_ref,
                                      dztrader::OrderId order_id) {
    ref_to_id_[RefKey{session.front_id, session.session_id, normalize_order_ref(order_ref)}] =
        order_id;
}

void OrderRefMap::insert_by_order_ref(const std::string& order_ref, dztrader::OrderId order_id) {
    // 会话未知档：登录日装载从库里重建、以及没有会话坐标的历史登记路径。
    insert_by_order_ref(unknown_session(), order_ref, order_id);
}

void OrderRefMap::erase_by_order_ref(const SessionKey& session, const std::string& order_ref) {
    ref_to_id_.erase(RefKey{session.front_id, session.session_id, normalize_order_ref(order_ref)});
}

void OrderRefMap::insert_order_sys_id(const std::string& order_sys_id, dztrader::OrderId order_id) {
    // 空串不登记：柜台还没给编号时「空」不是身份，登记进去会让所有未回报的 leg 抢同一个键。
    if (order_sys_id.empty()) {
        return;
    }
    sys_id_to_id_[order_sys_id] = order_id;
}

const dztrader::OrderId* OrderRefMap::find_by_order_sys_id(const std::string& order_sys_id) const {
    if (order_sys_id.empty()) {
        return nullptr;
    }
    const auto it = sys_id_to_id_.find(order_sys_id);
    return (it != sys_id_to_id_.end()) ? &it->second : nullptr;
}

const dztrader::OrderId* OrderRefMap::find_by_order_ref_unique(const std::string& order_ref) const {
    const std::string key_ref = normalize_order_ref(order_ref);
    const dztrader::OrderId* found = nullptr;
    for (const auto& [key, id] : ref_to_id_) {
        if (key.order_ref != key_ref) {
            continue;
        }
        if (found != nullptr && *found != id) {
            // 两会话各有一个不同的 order_id：没有会话维度就分不开，**不猜**。
            return nullptr;
        }
        found = &id;
    }
    return found;
}

const std::vector<CancelContext>* OrderRefMap::find_cancel_contexts(
    dztrader::OrderId order_id) const {
    auto it = id_to_ctx_.find(order_id);
    return (it != id_to_ctx_.end()) ? &it->second : nullptr;
}

const CancelContext* OrderRefMap::find_cancel_context(dztrader::OrderId order_id,
                                                      const std::string& order_ref) const {
    auto it = id_to_ctx_.find(order_id);
    if (it == id_to_ctx_.end()) {
        return nullptr;
    }
    // 归一化后比较：本地发单登记的是 12 位补零形态，调用方可能传短形态（与 ref_to_id_ 同口径）。
    const std::string key = normalize_order_ref(order_ref);
    for (const CancelContext& ctx : it->second) {
        if (normalize_order_ref(ctx.order_ref) == key) {
            return &ctx;
        }
    }
    return nullptr;
}

void OrderRefMap::insert_cancel_context(dztrader::OrderId order_id, const CancelContext& ctx) {
    std::vector<CancelContext>& legs = id_to_ctx_[order_id];
    const std::string key = normalize_order_ref(ctx.order_ref);
    // leg 身份 = (父单, order_ref)：同父单 N 条 leg 各占一条；同 ref 重复登记只更新该 leg
    // （重连后重发同一 leg），不重复累积。
    for (CancelContext& existing : legs) {
        if (normalize_order_ref(existing.order_ref) == key) {
            existing = ctx;
            return;
        }
    }
    legs.push_back(ctx);
}

void OrderRefMap::update_cancel_context(dztrader::OrderId order_id,
                                        const CancelContext& from_report) {
    auto it = id_to_ctx_.find(order_id);
    if (it == id_to_ctx_.end()) {
        return;  // 未找到, 忽略 (该 leg 未登记；外部单首条回报由 insert_cancel_context 登记)
    }
    // 按回报的 OrderRef 定位 leg：多 leg 父单下，别的 leg 的上下文不得被这条回报改写。
    const std::string key = normalize_order_ref(from_report.order_ref);
    for (CancelContext& ctx : it->second) {
        if (normalize_order_ref(ctx.order_ref) != key) {
            continue;
        }
        // 仅在非空 / 非 0 时覆盖, 避免把已登记的有效值擦掉 (CTP 早期回报 front_id/session_id
        // 可能为 0, OrderSysID 也可能尚未分配).
        if (!from_report.order_ref.empty()) {
            ctx.order_ref = from_report.order_ref;
        }
        if (!from_report.order_sys_id.empty()) {
            ctx.order_sys_id = from_report.order_sys_id;
        }
        if (!from_report.exchange_id.empty()) {
            ctx.exchange_id = from_report.exchange_id;
        }
        if (!from_report.instrument_id.empty()) {
            ctx.instrument_id = from_report.instrument_id;
        }
        if (from_report.front_id != 0) {
            ctx.front_id = from_report.front_id;
        }
        if (from_report.session_id != 0) {
            ctx.session_id = from_report.session_id;
        }
        return;
    }
}

void OrderRefMap::insert_strategy(dztrader::OrderId order_id, const std::string& strategy_id) {
    id_to_strategy_[order_id] = strategy_id;
}

const std::string* OrderRefMap::find_strategy(dztrader::OrderId order_id) const {
    auto it = id_to_strategy_.find(order_id);
    return (it != id_to_strategy_.end()) ? &it->second : nullptr;
}

void OrderRefMap::erase_strategy(dztrader::OrderId order_id) { id_to_strategy_.erase(order_id); }

void OrderRefMap::insert_parent_effect(dztrader::OrderId order_id,
                                       dztrader::PositionEffect effect) {
    // 只在 AUTO 时登记：显式标志的父单与 leg 开平本来就相同，存一份只会造出「哪份是真相」
    // 的歧义（见头文件注释）。
    if (effect != dztrader::PositionEffect::Auto) {
        id_to_parent_effect_.erase(order_id);
        return;
    }
    id_to_parent_effect_[order_id] = effect;
}

const dztrader::PositionEffect* OrderRefMap::find_parent_effect(dztrader::OrderId order_id) const {
    auto it = id_to_parent_effect_.find(order_id);
    return (it != id_to_parent_effect_.end()) ? &it->second : nullptr;
}

void OrderRefMap::erase_parent_effect(dztrader::OrderId order_id) {
    id_to_parent_effect_.erase(order_id);
}

void OrderRefMap::clear() noexcept {
    ref_to_id_.clear();
    sys_id_to_id_.clear();
    id_to_ctx_.clear();
    id_to_strategy_.clear();
    id_to_parent_effect_.clear();
}

QueryErrorTarget route_query_error(int request_id,
                                   int instrument_request_id,
                                   int position_request_id,
                                   int account_request_id,
                                   int runtime_account_request_id,
                                   int settlement_request_id,
                                   int settlement_confirm_request_id,
                                   int runtime_transfer_serial_request_id) noexcept {
    if (request_id <= 0) {
        return QueryErrorTarget::None;
    }
    if (request_id == position_request_id) {
        return QueryErrorTarget::Position;
    }
    if (request_id == instrument_request_id) {
        return QueryErrorTarget::Instrument;
    }
    if (request_id == account_request_id || request_id == runtime_account_request_id) {
        return QueryErrorTarget::TradingAccount;
    }
    // #933: 运行期转账流水查询与资金刷新共用通道、各自独立在途 id。
    if (request_id == runtime_transfer_serial_request_id) {
        return QueryErrorTarget::TransferSerial;
    }
    if (request_id == settlement_request_id) {
        return QueryErrorTarget::Settlement;
    }
    // #790: 结算确认不是查询, 但柜台可能经 OnRspError 拒绝它 —— 不归位会被误报成超时。
    if (request_id == settlement_confirm_request_id) {
        return QueryErrorTarget::SettlementConfirm;
    }
    return QueryErrorTarget::None;
}

SettlementConfirmResponseVerdict judge_settlement_confirm_response(
    bool same_generation,
    TdState state,
    std::string_view response_trading_day,
    std::string_view session_trading_day) noexcept {
    if (!same_generation) {
        return SettlementConfirmResponseVerdict::StaleGeneration;
    }
    if (state != TdState::Confirming) {
        return SettlementConfirmResponseVerdict::NotWaiting;
    }
    // 交易日只在双方都非空时比较: 柜台拒绝响应可能没有 settlement_info_confirm
    // (无交易日可读), 不能因此丢掉唯一一条拒绝响应。
    if (!response_trading_day.empty() && !session_trading_day.empty() &&
        response_trading_day != session_trading_day) {
        return SettlementConfirmResponseVerdict::OtherTradingDay;
    }
    return SettlementConfirmResponseVerdict::Accept;
}

const char* settlement_confirm_response_reason(SettlementConfirmResponseVerdict verdict) noexcept {
    switch (verdict) {
        case SettlementConfirmResponseVerdict::Accept:
            return "accept";
        case SettlementConfirmResponseVerdict::StaleGeneration:
            return "stale_generation";
        case SettlementConfirmResponseVerdict::NotWaiting:
            return "not_waiting";
        case SettlementConfirmResponseVerdict::OtherTradingDay:
            return "other_trading_day";
    }
    return "unknown";
}

int64_t sync_order_ref(int64_t current_ref, int64_t ctp_max) noexcept {
    // 设计 §9.4: new = max(current+1, ctp_max+1)
    int64_t from_current = current_ref + 1;
    int64_t from_ctp = ctp_max + 1;
    return (from_current >= from_ctp) ? from_current : from_ctp;
}

int64_t parse_max_order_ref(const char* max_order_ref) noexcept {
    if (max_order_ref == nullptr || max_order_ref[0] == '\0') {
        return 0;
    }
    for (size_t i = 0; max_order_ref[i] != '\0'; ++i) {
        if (max_order_ref[i] < '0' || max_order_ref[i] > '9') {
            return 0;
        }
    }
    try {
        return std::stoll(max_order_ref);
    } catch (...) {
        return 0;
    }
}

bool alert_report_due(int64_t now_s, int64_t last_report_s, int64_t interval_s) noexcept {
    // 从未上报过 (含初始 0 与负值) -> 立即上报; 否则看是否已过最小间隔.
    if (last_report_s <= 0) {
        return true;
    }
    return now_s - last_report_s >= interval_s;
}

bool replay_external_only_alarm(bool in_replay,
                                int64_t record_epoch_s,
                                int64_t last_live_epoch_s) noexcept {
    // 实时流记录不是本告警的取证对象; 柜台时间未知 / 尚未观测到实时回报时无法判定.
    if (!in_replay || record_epoch_s <= 0 || last_live_epoch_s <= 0) {
        return false;
    }
    // 记录成立于最后一条实时回报之前/同时 → 那一刻本会话在收实时流, 按投资者级假设
    // 它本应已实时到达并落库 (于是重放会命中基准被吞); 仍以「新记录」出现在重放里 = 告警.
    return record_epoch_s <= last_live_epoch_s;
}

bool trading_day_usable(int32_t days_since_epoch) noexcept {
    // INT32_MIN 是 OnTdRspUserLoginField::days_since_epoch 的「解析失败」哨兵
    // (td_events.h), 由 TdSpi::OnRspUserLogin 在 parse_ctp_date 返回
    // dztrader::Date::INVALID.days_since_epoch() 时保留. 0 是
    // dztrader::Date::INVALID.days_since_epoch() 且业务上不存在 1970 年的真实交易日,
    // 同样视为不可用.
    return days_since_epoch != std::numeric_limits<int32_t>::min() && days_since_epoch > 0;
}

ReportTradingDayVerdict judge_report_trading_day(int32_t session_day,
                                                 const char* report_day) noexcept {
    // 会话交易日不可用时先判死: 它是本会话全部业务数据的时间锚, 未建立就收到回报本身即异常,
    // 报文是否可解析不改变结论 (更不能把 0 当「1970 年」去比较).
    if (!trading_day_usable(session_day)) {
        return ReportTradingDayVerdict::SessionUnknown;
    }
    if (report_day == nullptr || report_day[0] == '\0') {
        return ReportTradingDayVerdict::Empty;
    }
    int32_t parsed = 0;
    if (!parse_report_trading_day(report_day, &parsed)) {
        return ReportTradingDayVerdict::Unparsable;
    }
    return parsed == session_day ? ReportTradingDayVerdict::Match
                                 : ReportTradingDayVerdict::Mismatch;
}

const char* report_trading_day_reason(ReportTradingDayVerdict verdict) noexcept {
    switch (verdict) {
        case ReportTradingDayVerdict::Match:
            return "match";
        case ReportTradingDayVerdict::SessionUnknown:
            return "session_unknown";
        case ReportTradingDayVerdict::Empty:
            return "empty";
        case ReportTradingDayVerdict::Unparsable:
            return "unparsable";
        case ReportTradingDayVerdict::Mismatch:
            return "mismatch";
    }
    return "unknown";
}

std::string cross_day_logout_message(ReportTradingDayVerdict verdict,
                                     int32_t session_day,
                                     const char* report_day) {
    const std::string raw = report_day != nullptr ? report_day : "";
    // 会话交易日可读化: <=0 是 dztrader::Date::INVALID.days_since_epoch() / 哨兵 (SessionUnknown
    // 分支), 不引用具体日期, 免得把 0 渲染成 1970-01-01 这种假证据.
    const std::string session_text = trading_day_usable(session_day)
                                         ? dztrader::Date{session_day}.to_string("%Y%m%d")
                                         : std::string("未知");
    const std::string suffix = "，已主动登出，账户将保持离线到下次自动登录";
    switch (verdict) {
        case ReportTradingDayVerdict::Mismatch:
            return std::format("回报交易日与会话交易日不一致（会话 {} / 回报 {}）{}", session_text,
                               raw, suffix);
        case ReportTradingDayVerdict::Empty:
            return std::format("回报未携带交易日，无法确认属于当前会话交易日{}", suffix);
        case ReportTradingDayVerdict::Unparsable:
            return std::format("回报交易日无法解析（原始值 \"{}\"）{}", raw, suffix);
        case ReportTradingDayVerdict::SessionUnknown:
            return std::format("会话交易日未建立时收到回报{}", suffix);
        case ReportTradingDayVerdict::Match:
            break;  // 调用方只对非 Match 调用; 防御性返回通用文案
    }
    return std::format("回报交易日校验未通过{}", suffix);
}

std::string connect_timeout_message(const std::string& reason) {
    // ADR 0059 决策 7: 连接超时回未登录 (唯一可直接发起登录的端点), 所以下一步是「重新登录」,
    // 不是链内失败那句「本次登录不再重试 + 下一个登录时刻自动恢复」—— 用户此刻本来就在未登录
    // 状态, 可以直接重发, 不必等排程。
    if (reason.empty()) {
        return "交易连接超时，账户保持在未登录，可直接重新登录";
    }
    return std::format("交易连接超时（{}），账户保持在未登录，可直接重新登录", reason);
}

std::string auth_failed_message(TdFailureCode code, const std::string& reason, bool lockout) {
    // 恢复路径与 login_failed_message 相同: #791 起下一个登录时刻由排程自动「先登出、再登录」,
    // 只有锁号三码命中才会被进程级标记拦下 (lockout=true, #808).
    // 与 login_failed_message 不同的是**不解释「界面看起来正常」**: 认证失败停在 AuthFailed
    // (3/10「认证失败」), 界面本身已显示失败态, 多说一句反而让用户以为要自己判断。
    // 超时与柜台拒绝同等对待 (ADR 0059 决策 5), 只有前缀措辞区分——原因是「谁没响应」不同,
    // 处置完全一致, 所以不分裂成两条文案模板。
    return failure_message(code == TdFailureCode::AuthTimeout, "认证失败", "认证超时", reason,
                           lockout);
}

std::string login_failed_message(TdFailureCode code, const std::string& reason, bool lockout) {
    // 恢复路径 = 下一个登录时刻由排程自动「先登出、再登录」(#791); 锁号三码命中时排程被进程级
    // 标记拦下, 文案改说「已停止自动重试」(lockout=true, #808).
    // 文案陈述「发生了什么 + 会怎样 + 下一步」; 不再让用户去界面上做不到的事.
    // 前缀措辞与 auth_failed_message 同构: 超时与柜台拒绝同等对待 (ADR 0059 决策 5),
    // 只有「谁没响应」不同, 处置完全一致, 因此不分裂成两条文案模板.
    return failure_message(code == TdFailureCode::LoginTimeout, "交易登录失败", "交易登录超时",
                           reason, lockout);
}

std::string settlement_confirm_failed_message(const std::string& reason, bool lockout) {
    // 口径同 login_failed_message: 「发生了什么 + 会怎样 + 下一步」.
    // #496 起状态机停在 SettlementConfirmFailed (7/10「结算单确认失败」), 界面本身已显示
    // 失败阶段, 所以不再需要解释「看起来像正常」(那是 #488 回滚到 LoggedIn 时的说法);
    // 后果是本次登录不再重试, 下一个登录时刻由排程自动「先登出、再登录」(#791 / #808)。
    // 后段失败本不该带柜台锁号, 但进程级标记按五个失败态的 last_error.error_id 观察 (#791),
    // 所以这里同样接受 lockout: 标记停了自动恢复, 文案就必须说「已停止自动重试」(#808)。
    // #790: 超时路径已不再进本失败态 (见 td-status §2.2), 只剩柜台拒绝/发送被拒,
    // 因此不再需要「超时前缀」的第二套措辞 (传空串 = 无超时分支可走)。
    return failure_message(false, "结算单确认失败", "", reason, lockout);
}

std::string instruments_load_failed_message(TdFailureCode code,
                                            const std::string& reason,
                                            bool lockout) {
    // 同上 (#496): 停在 InstrumentsLoadFailed (8/10「合约加载失败」), 界面已显示失败阶段。
    // lockout 语义同 settlement_confirm_failed_message (#808)。
    return failure_message(code == TdFailureCode::InstrumentsTimeout, "合约加载失败",
                           "合约加载超时", reason, lockout);
}

bool position_query_retry_allowed(int retries_done) noexcept {
    return retries_done >= 0 && retries_done < kPositionQueryMaxRetries;
}

std::string position_query_failed_message(TdFailureCode code,
                                          const std::string& reason,
                                          bool lockout) {
    // 与 login_failed_message 同一口径: 只陈述事实 + 后果 + 下一步, 不承诺 UI 上不存在的
    // 操作 (#409)。#790 起停在 PositionQueryFailed (8/10「持仓查询失败」), 卡片另有
    // last_error 持久展示, 本通知只负责第一时间弹出。
    // lockout 语义同 settlement_confirm_failed_message (#808)。
    // 超时与前缀区分 (ADR 0059 决策 5): 只改前缀措辞, 处置完全一致。
    return failure_message(code == TdFailureCode::PositionTimeout, "持仓查询失败", "持仓查询超时",
                           reason, lockout);
}

std::string concat_settlement_fragments(const std::vector<std::string>& fragments) {
    // 逐片字节拼接: 分片可能切在 GBK 多字节字符中间, 任何 per-fragment 的编解码/trim 都会
    // 破坏原文 (#739)。空串片本身不引入字符, 直接跳过即可。
    std::string text;
    for (const std::string& fragment : fragments) {
        text += fragment;
    }
    return text;
}

void SettlementStatementAccumulator::add(int sequence_no, std::string_view fragment) {
    if (fragment.empty()) {
        return;  // 柜台偶尔先发一片空 Content; 空片不算一个分片 (ext.fragments 口径)
    }
    fragments_.push_back(Fragment{sequence_no, std::string(fragment)});
}

std::string SettlementStatementAccumulator::text() const {
    // 按 `SequenceNo` **稳定**排序后再拼接: 柜台通常按序号递增回调, 但协议不承诺到达
    // 顺序, 不排序会得到乱序文本 (ctp-6713-api 技能 patterns.md §8)。stable_sort 保证
    // 序号相同 / 缺失 (0) 的分片保持到达顺序 —— 那些场景与「按到达顺序拼接」等价。
    std::vector<Fragment> ordered = fragments_;
    std::stable_sort(ordered.begin(), ordered.end(), [](const Fragment& lhs, const Fragment& rhs) {
        return lhs.sequence_no < rhs.sequence_no;
    });
    std::vector<std::string> contents;
    contents.reserve(ordered.size());
    for (Fragment& fragment : ordered) {
        contents.push_back(std::move(fragment.content));
    }
    return concat_settlement_fragments(contents);
}

std::string account_display_name(const std::string& account_id, const std::string& account_name) {
    // ADR 0056 决策 3/4: 配置层存原值、不做写入时规范化, 因此 trim 在读取时做;
    // trim 后为空 = 未设置, 回落 account_id (与 effective_account_name_key 的回落口径一致)。
    const std::string_view trimmed = dztrader::platform::trim_account_name(account_name);
    if (trimmed.empty()) {
        return account_id;
    }
    return std::string(trimmed);
}

std::string account_login_success_message(const std::string& display_name) {
    // ADR 0080 决策 5: 登录成功与「交易就绪」合并为一条 (就绪不再单独发)。
    return std::format("账户 {} 登录成功", display_name);
}

std::string account_logout_message(const std::string& display_name) {
    return std::format("账户 {} 已登出", display_name);
}

std::string instruments_queried_message(const std::string& display_name, std::size_t count) {
    // ADR 0080 决策 6: 只报查询条数, **不承诺**「已写入」——sync_instruments 默认 false 时
    // 只查不落库 (ADR 0071 决策 5), 写「已写入」是假话。
    return std::format("账户 {} 查询到 {} 个合约", display_name, count);
}

std::string result_failure_reason(const std::string& error_msg, int error_id) {
    if (!error_msg.empty()) {
        return error_msg;
    }
    return std::format("错误码 {}", error_id);
}

namespace {

/// 改密类型的中文标签（通知正文用）。`"U"`=交易登录密码，其余按资金密码（解析层只放行 U/A）。
const char* password_type_label(std::string_view password_type) {
    return password_type == "U" ? "交易登录密码" : "资金密码";
}

}  // namespace

std::string password_update_failed_message(const std::string& display_name,
                                           std::string_view password_type,
                                           const std::string& reason) {
    return std::format("交易账户 {} {}修改失败：{}", display_name,
                       password_type_label(password_type), reason);
}

std::string user_password_update_success_message(const std::string& display_name) {
    return std::format(
        "交易账户 {} 交易登录密码修改成功，当前会话保持在线，下次登录或重连将使用新密码",
        display_name);
}

std::string trading_password_update_success_message(const std::string& display_name) {
    return std::format("交易账户 {} 资金密码修改成功，登录会话不受影响", display_name);
}

std::string password_config_save_failed_message(const std::string& display_name) {
    return std::format("交易账户 {} 登录密码已修改但本地配置未保存，请手工更新配置再重启",
                       display_name);
}

const char* transfer_direction_label(std::string_view trade_code) noexcept {
    if (trade_code == "202001") {
        return "入金";
    }
    if (trade_code == "202002") {
        return "出金";
    }
    return "转账";
}

std::string transfer_failed_message(const std::string& display_name,
                                    std::string_view trade_code,
                                    double amount,
                                    const std::string& reason) {
    return std::format("交易账户 {} {} {:.2f} 元失败：{}", display_name,
                       transfer_direction_label(trade_code), amount, reason);
}

std::string transfer_success_message(const std::string& display_name,
                                     std::string_view trade_code,
                                     double amount) {
    return std::format("交易账户 {} {} {:.2f} 元成功", display_name,
                       transfer_direction_label(trade_code), amount);
}

std::string transfer_reversed_message(const std::string& display_name,
                                      std::string_view trade_code,
                                      double amount) {
    return std::format("交易账户 {} {} {:.2f} 元已被冲正", display_name,
                       transfer_direction_label(trade_code), amount);
}

std::string bank_transfer_initiated_message(const std::string& display_name,
                                            std::string_view trade_code,
                                            double amount) {
    return std::format("交易账户 {} 银行发起{} {:.2f} 元成功", display_name,
                       transfer_direction_label(trade_code), amount);
}

std::string bank_transfer_initiated_failed_message(const std::string& display_name,
                                                   std::string_view trade_code,
                                                   double amount,
                                                   const std::string& reason) {
    return std::format("交易账户 {} 银行发起{} {:.2f} 元失败：{}", display_name,
                       transfer_direction_label(trade_code), amount, reason);
}

std::string bank_transfer_initiated_reversed_message(const std::string& display_name,
                                                     std::string_view trade_code,
                                                     double amount) {
    return std::format("交易账户 {} 银行发起{} {:.2f} 元已被冲正", display_name,
                       transfer_direction_label(trade_code), amount);
}

std::string transfer_repeal_failed_message(const std::string& display_name,
                                           std::string_view trade_code,
                                           double amount,
                                           const std::string& reason) {
    return std::format("交易账户 {} {} {:.2f} 元冲正失败：{}", display_name,
                       transfer_direction_label(trade_code), amount, reason);
}

std::string transfer_manual_repeal_failed_message(const std::string& display_name,
                                                  std::string_view trade_code,
                                                  std::optional<double> amount,
                                                  const std::string& reason) {
    if (amount.has_value()) {
        return std::format("交易账户 {} {} {:.2f} 元手工冲正失败：{}", display_name,
                           transfer_direction_label(trade_code), *amount, reason);
    }
    return std::format("交易账户 {} {} 手工冲正失败：{}", display_name,
                       transfer_direction_label(trade_code), reason);
}

namespace {

/// 失败原因脱敏的唯一实现（改密 / 出入金共用）：把 `msg` 中出现的两个 secret 原文子串
/// 替换为 `******`。单次自左向右扫描：匹配到任一 secret（同位置取较长者）即输出掩码并
/// 跳过原文 secret 长度；掩码不再参与后续匹配，因此 secret 等于/包含 "*" 或 "******" 时
/// 也不会死循环。空 secret 不参与替换。
std::string redact_two_secrets(std::string_view msg,
                               std::string_view first_secret,
                               std::string_view second_secret) {
    constexpr std::string_view kMask = "******";
    std::string out;
    out.reserve(msg.size());
    std::size_t pos = 0;
    while (pos < msg.size()) {
        std::size_t matched_len = 0;
        for (const std::string_view secret : {first_secret, second_secret}) {
            if (secret.empty() || secret.size() <= matched_len ||
                pos + secret.size() > msg.size()) {
                continue;
            }
            if (msg.compare(pos, secret.size(), secret) == 0) {
                matched_len = secret.size();
            }
        }
        if (matched_len > 0) {
            out.append(kMask);
            pos += matched_len;
        } else {
            out.push_back(msg[pos]);
            ++pos;
        }
    }
    return out;
}

}  // namespace

std::string redact_password_update_secrets(std::string_view msg,
                                           std::string_view old_password,
                                           std::string_view new_password) {
    return redact_two_secrets(msg, old_password, new_password);
}

std::string redact_transfer_secrets(std::string_view msg,
                                    std::string_view bank_password,
                                    std::string_view future_password) {
    return redact_two_secrets(msg, bank_password, future_password);
}

std::string order_rejected_message(std::string_view display_name,
                                   std::string_view instrument_id,
                                   std::string_view order_ref,
                                   int error_id,
                                   std::string_view error_msg) {
    std::string message = std::format("下单被拒：账户 {}", display_name);
    if (!instrument_id.empty()) {
        std::format_to(std::back_inserter(message), " 合约 {}", instrument_id);
    }
    if (!order_ref.empty()) {
        std::format_to(std::back_inserter(message), " 订单引用 {}", order_ref);
    }
    std::format_to(std::back_inserter(message), " 错误码 {}：{}", error_id, error_msg);
    return message;
}

std::string order_failed_message(std::string_view display_name,
                                 std::string_view account_id,
                                 std::string_view instrument_id,
                                 dztrader::OrderId order_id,
                                 std::string_view order_ref,
                                 std::string_view reason) {
    std::string message = std::format("下单失败：账户 {}", display_name);
    if (!account_id.empty() && account_id != display_name) {
        std::format_to(std::back_inserter(message), "（{}）", account_id);
    }
    if (!instrument_id.empty()) {
        std::format_to(std::back_inserter(message), " 合约 {}", instrument_id);
    }
    if (order_id != 0) {
        std::format_to(std::back_inserter(message), " 订单号 {}", order_id);
    }
    if (!order_ref.empty()) {
        std::format_to(std::back_inserter(message), " 订单引用 {}", order_ref);
    }
    std::format_to(std::back_inserter(message), "：{}", reason);
    return message;
}

}  // namespace dztrader::ctp
