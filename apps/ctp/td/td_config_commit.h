#ifndef DZTRADER_CTP_TD_CONFIG_COMMIT_H_
#define DZTRADER_CTP_TD_CONFIG_COMMIT_H_

/**
 * @file td_config_commit.h
 * @brief 配置变更的**原子提交**：应用 → 校验 → 持久化 → 生效 → 拍平（#579）。
 *
 * 为什么单独成层（`TdApi::apply_config_change` 只做编排，判据全在这里）：
 * - **「拍平排在保存成功之后」是本票的硬约束**（ADR 0068 决策 4）：先拍平后保存失败会留下
 *   「行为已变但配置回滚」的分裂态——配置界面显示旧值，下单却按新规则走，且无任何日志
 *   能把两者对上。这条约束必须能被**注入保存失败**的用例证伪，而不是靠读代码确认
 *   （`docs/unit-test-standard.md` §1.1 判定的失效测试形态）。`TdApi` 自身不在任何测试目标
 *   里（它依赖 CTP 库与真柜台），因此把提交逻辑抽成不依赖 CTP 的纯逻辑层。
 * - **写入原子**（ADR 0068 决策 12）：所有字段校验通过才落盘，任一失败整次不生效、旧值
 *   保持不变。原实现是「先赋值再 save、失败回滚」，回滚路径与失败路径各写一遍；本层只在
 *   保存成功后才把候选配置交给调用方应用，回滚不再是一条需要维护的分支。
 *
 * 分层：`TdConfig`（数据）/ `apply_config_op` + `validate`（纯校验）/ 本层（提交时序）/
 * `TdApi`（会话、上报、日志等副作用）。
 */

#include <functional>
#include <optional>
#include <string>

#include "td/td_api_pure.h"
#include "td/td_config.h"

namespace dztrader::ctp {

/// 配置提交结果（**原因面**：调用方按结果分支，不按失败文案猜）。
enum class ConfigCommitResult {
    /// 保存成功、内存已应用、`on_applied` 已执行
    Applied,
    /// `apply_config_op` 拒绝（op 参数非法：重复 AddAccount / 目标不存在 / 缺字段）
    OpRejected,
    /// 集中校验不通过（契约 td-config §7）
    ValidateRejected,
    /// 状态保护拒绝（契约 td-config §2.1：`requires_idle` 的 op 在会话活跃时不可改）。
    /// 由 `before_persist` 注入判定——它依赖会话状态，不属于纯配置层。
    StateRejected,
    /// 持久化失败（磁盘不可写 / 序列化异常）。旧配置保持不变。
    SaveRejected,
};

/// 提交结果 + 诊断细节。
/// - `OpRejected` / `ValidateRejected` / `SaveRejected`：`detail` 是 `prose | k=v` 日志形态，
///   **不进**用户通知正文（review-checklist §2.6）；
/// - `StateRejected`：`detail` 是目标 `account_id`，调用方要把它拼进用户通知（「账户 X 正在
///   连接, 请先登出」）——它是标识符，不是日志行。
struct ConfigCommitOutcome {
    ConfigCommitResult result = ConfigCommitResult::Applied;
    /// 失败原因（成功时为空）。日志用，见上。
    std::string detail;
};

/// 持久化回调：把候选配置写到磁盘。返回 false = 失败，`error` 写入失败原因。
/// 抽成回调是为了让「保存失败」在测试里可注入（不需要真磁盘权限）。
using ConfigPersistFn = std::function<bool(const TdConfig&, std::string* error)>;

/// 持久化前置检查（状态保护，契约 td-config §2.1）：返回 `nullopt` = 通过；
/// 返回结果 = 终止提交（**不落盘、不生效、不拍平**），由调用方翻译成用户通知。
///
/// 必须夹在校验之后、持久化之前：位置写错会让「会话活跃时改连接参数」这件事**先落盘再被
/// 拒绝**——磁盘上是新值、内存是旧值、界面显示旧值，重启后行为突变。
using ConfigPrePersistFn = std::function<std::optional<ConfigCommitOutcome>()>;

/// 生效回调：**只有保存成功之后**才会被调用一次。参数是已生效的配置。
///
/// 生产实现做两件事：拍平三层规则并把新快照交给所有会话（ADR 0068 决策 3）、拆除被
/// `RemoveAccount` 删除的会话（ADR 0045 决策 5）。两件都必须在保存成功之后。
using ConfigAppliedFn = std::function<void(const TdConfig&)>;

/// 原子提交一次配置变更。
///
/// 顺序（顺序本身是契约，改顺序即违反 ADR 0068 决策 4/12）：
/// 1. 复制 `*current` 到候选配置；
/// 2. `apply_config_op(候选)`——失败 → `OpRejected`，`*current` 不变、不调 `on_applied`；
/// 3. `validate(候选)`——失败 → `ValidateRejected`，同上；
/// 3.5. `before_persist()`（状态保护）——拒绝 → `StateRejected`，同上；
/// 4. `persist(候选)`——失败 → `SaveRejected`，同上；
/// 5. `*current = 候选`（内存生效）；
/// 6. `on_applied(*current)`（拍平 / 拆会话）。
///
/// @param current 当前生效配置（`TdApi::config_`）；失败路径**不修改**它
/// @param req 配置 op 请求
/// @param persist 持久化回调（必填；空回调按持久化失败处理）
/// @param on_applied 保存成功后的生效回调（可空）
/// @param before_persist 持久化前置检查（状态保护；可空 = 不检查）
/// @return 结果 + 诊断细节
[[nodiscard]] ConfigCommitOutcome commit_config_change(
    TdConfig* current,
    const TdConfigOpReq& req,
    const ConfigPersistFn& persist,
    const ConfigAppliedFn& on_applied,
    const ConfigPrePersistFn& before_persist = {});

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_CONFIG_COMMIT_H_
