#include "td/td_config_commit.h"

#include <format>
#include <stdexcept>
#include <utility>

#include <nlohmann/json.hpp>

namespace dztrader::ctp {

ConfigCommitOutcome commit_config_change(TdConfig* current,
                                         const TdConfigOpReq& req,
                                         const ConfigPersistFn& persist,
                                         const ConfigAppliedFn& on_applied,
                                         const ConfigPrePersistFn& before_persist) {
    ConfigCommitOutcome outcome;
    if (current == nullptr) {
        // 编程错误而非运行期故障：调用方必须给出配置对象。返回 OpRejected 而不是抛异常，
        // 让编排层保持「配置变更永不抛出」的既有契约（异常会让主循环退出）。
        outcome.result = ConfigCommitResult::OpRejected;
        outcome.detail = "config commit target is null";
        return outcome;
    }

    // 1. 候选配置：不碰 *current，失败的每一条分支都不需要回滚。
    TdConfig candidate = *current;

    // 2. op 应用（纯函数）。抛 std::invalid_argument = op 参数非法。
    //
    // **同时接住 `nlohmann::json` 的异常**（#586）：`params.value("key", default)` 在键存在
    // 但类型不符时抛 `json::type_error`（如 `trading_paused: "yes"`），它不是
    // `std::invalid_argument`。只接前者的话，一个类型写错的字段会以未捕获异常穿过
    // `TdApi::apply_config_change`（那里没有 try），把原生类型错误炸成主循环退出——
    // 而契约 td-config §7 要求的是「按内容非法拒绝」，不是「进程死掉」。
    try {
        apply_config_op(candidate, req);
    } catch (const std::invalid_argument& e) {
        outcome.result = ConfigCommitResult::OpRejected;
        outcome.detail = e.what();
        return outcome;
    } catch (const nlohmann::json::exception& e) {
        outcome.result = ConfigCommitResult::OpRejected;
        outcome.detail = e.what();
        return outcome;
    }

    // 3. 集中校验（格式检查：account_id / account_name / 三层规则 / 间隔等）。
    if (auto err = validate(candidate)) {
        outcome.result = ConfigCommitResult::ValidateRejected;
        outcome.detail = std::move(*err);
        return outcome;
    }

    // 3.5 状态保护（契约 td-config §2.1）：`requires_idle` 的 op 在会话活跃时拒绝。
    //     位置在持久化之前——否则「先落盘再拒绝」会留下磁盘新值 / 内存旧值 / 界面旧值的三方
    //     分裂，重启后行为突变。判定依赖会话状态，因此由调用方注入。
    if (before_persist) {
        if (auto rejection = before_persist()) {
            return *rejection;
        }
    }

    // 4. 持久化。**必须**在内存生效与拍平之前——见 ADR 0068 决策 4/12。
    if (!persist) {
        outcome.result = ConfigCommitResult::SaveRejected;
        outcome.detail = "persist callback is null";
        return outcome;
    }
    std::string save_error;
    if (!persist(candidate, &save_error)) {
        outcome.result = ConfigCommitResult::SaveRejected;
        outcome.detail = std::move(save_error);
        return outcome;
    }

    // 5. 保存成功后才在内存生效。此后再无失败分支。
    *current = std::move(candidate);

    // 6. 生效回调（拍平 / 拆会话）。放在最后：回调一旦看到配置，磁盘上已经是新值。
    if (on_applied) {
        on_applied(*current);
    }

    outcome.result = ConfigCommitResult::Applied;
    return outcome;
}

}  // namespace dztrader::ctp
