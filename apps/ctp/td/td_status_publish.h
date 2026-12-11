#ifndef DZTRADER_CTP_TD_TD_STATUS_PUBLISH_H_
#define DZTRADER_CTP_TD_TD_STATUS_PUBLISH_H_

#include <format>
#include <string>
#include <unordered_map>
#include <vector>

#include "td/td_compliance_stats.h"
#include "td/td_state.h"

namespace dztrader::ctp {

/// 状态重推判据的键（契约 td-status §3 触发场景 1）：
/// 状态机翻转、date / login_time 填充或清空、进度变化都需要重推
/// RTN_TD_STATUS + RTN_PROGRESS；ext 里的未知枚举计数等不参与判定
/// （它们不是状态字段，随下一次推送带出即可，避免每笔未知回报都触发状态帧）。
///
/// **合规计数（#585）是例外：它进键**。报撤单/重复计数是「实时统计」（合规 §5.2.3 要求
/// 实时而非日终批量），只有进键才能让每笔报/撤单都刷新状态帧、被 dzweb/前端看到。
struct TdStatusPublishKey {
    TdState state = TdState::Idle;
    int progress_current = 0;
    std::string date;
    std::string login_time;
    /// 最近一次失败的**身份**（契约 td-status §2.5；空串 = 无未清空失败）。
    /// 必须进键：同一失败态下「原因变了」（先柜台拒绝、重试后超时）时 state 与进度都不变，
    /// 只靠其余字段判定会让新原因永远到不了前端。
    /// 取值见 td_last_error_identity（code + timestamp，避秒级精度漏判）。
    std::string last_error_identity;
    /// 本会话「结算单未确认」标记（#790，契约 td-status §2.1/§2.4）。
    /// 必须进键：它可以在 state / 进度 / last_error **全都不变**的情况下被置位或清空
    /// （两次尝试皆无响应后继续登录、或迟到成功响应把它撤下），不进键就永远到不了前端。
    bool settlement_unconfirmed = false;
    /// 合规计数器（#585）：变化即重推状态帧（ext.compliance）。
    ComplianceCounters compliance;

    bool operator==(const TdStatusPublishKey&) const = default;
};

/// 最近一次失败的**身份**（契约 td-status §2.5；空串 = 无未清空失败）。
///
/// 为什么是 `code@timestamp` 而不是只比 timestamp：时间戳只有秒级精度，同一秒内连发两次
/// 失败（重试很快被拒）会让新原因既不重推、前端也不清 pending —— 正是本判据存在的场景。
/// 带上 `code` 后，「原因种类变了」在同一秒内也能被区分。
/// `message` / `error_id` 不进身份：它们随全量帧带出；同一 code + 同一秒视为同一次失败
/// 已经足够（更细会让每次重推都换键、制造灌帧）。
inline std::string td_last_error_identity(const TdStatus& status) {
    if (!status.last_error.has_value()) {
        return {};
    }
    return std::format("{}@{}", status.last_error->code, status.last_error->timestamp);
}

/// 从 TdStatus 提取重推键（纯函数）。
///
/// @param compliance 该会话当前的合规计数器；进键意味着计数变化也会触发重推
///   （缺省 = 全 0，供只关心状态字段的调用方 / 单测使用）
inline TdStatusPublishKey td_status_publish_key(const TdStatus& status,
                                                const ComplianceCounters& compliance = {}) {
    return {.state = status.state,
            .progress_current = status.progress_current,
            .date = status.date,
            .login_time = status.login_time,
            .last_error_identity = td_last_error_identity(status),
            .settlement_unconfirmed = status.settlement_unconfirmed,
            .compliance = compliance};
}

/// 两次推送键的差异是否**只在合规计数器**（用于只重推状态帧、不重复推 `RTN_PROGRESS`）。
///
/// 为什么需要：合规计数每笔报/撤单都变，若走完整 `update_status` 会额外推一帧进度帧——
/// 进度没变，推它是纯浪费（且 dzweb 每个帧都要 JSON 构造）。状态帧必须推（计数器在
/// ext 里），进度帧只在状态字段真的变化时推。
[[nodiscard]] inline bool td_status_only_compliance_changed(const TdStatusPublishKey& before,
                                                            const TdStatusPublishKey& after) {
    if (before.compliance == after.compliance) {
        return false;
    }
    // 除 compliance 外的字段用**整键相等**比较（把两边的 compliance 清零）——不要逐字段
    // 重列一遍：将来给键加字段时，逐字段写法会静默漏掉新字段、把「状态也变了」误判成
    // 「只有合规变化」，进而少推一帧进度。两拷贝各含几个短 string，仅在 sweep 变化账户上
    // 发生，代价可忽略。
    TdStatusPublishKey before_without_compliance = before;
    TdStatusPublishKey after_without_compliance = after;
    before_without_compliance.compliance = ComplianceCounters{};
    after_without_compliance.compliance = ComplianceCounters{};
    return before_without_compliance == after_without_compliance;
}

/// 主循环 sweep 的输入：一个会话的 account_id + 当前重推键。
struct TdSessionStatusSnapshot {
    std::string account_id;
    TdStatusPublishKey key;
};

/// 计算本轮需要重推 RTN_TD_STATUS/RTN_PROGRESS 的账户（纯函数，无 I/O）：
/// 账户首次出现（新会话）或键变化（状态/进度/date/login_time 变化）→ 需要推；
/// 键未变化 → 不重复推（契约要求「状态变化时推送」，不是定时灌帧）。
///
/// 为什么用它而不是在每次状态机调用处手动推送：td 的状态转移点分散在 SPI 回调、
/// 定时器（登录/连接超时）与跨日登出路径，逐个补推送点必漏；主循环每轮比较一次
/// 键，任何来源的变化都会在下一轮被捕获（#409 落地时发现的既有缺口：
/// update_status 此前只由快照/配置变更调用，登录状态转移不推帧）。
inline std::vector<std::string> publish_changed_accounts(
    const std::vector<TdSessionStatusSnapshot>& sessions,
    const std::unordered_map<std::string, TdStatusPublishKey>& published) {
    std::vector<std::string> changed;
    changed.reserve(sessions.size());
    for (const auto& session : sessions) {
        const auto it = published.find(session.account_id);
        if (it == published.end() || !(it->second == session.key)) {
            changed.push_back(session.account_id);
        }
    }
    return changed;
}

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_TD_STATUS_PUBLISH_H_
