#include "td/td_api.h"

#include <chrono>
#include <format>
#include <memory>
#include <string_view>

#include <magic_enum/magic_enum.hpp>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <dztrader/core/core_data_type.h>  // dztrader::NotifyLevel::Error
#include <dztrader/types.h>
#include <dztrader/platform/frame_codec.h>
#include <dztrader/structs.h>

#include "td/td_config_commit.h"

namespace dztrader::ctp {

using namespace dztrader::shm;

namespace {

/// 配置操作的用户可读名。用于把「哪类操作失败」写进通知正文——
/// `apply_config_op` 抛的是 `prose | k=v` 日志形态（`addaccount duplicate | account_id=…`），
/// 不能原样进正文（review-checklist §2.6），但契约 td-config 要求失败原因经 NOTIFY_UI
/// 传达，所以正文至少要说明**在做什么时失败了**，用户才知道去改哪里。
const char* config_op_label(TdConfigOp op) {
    switch (op) {
        case TdConfigOp::AddAccount:
            return "添加账户";
        case TdConfigOp::RemoveAccount:
            return "移除账户";
        case TdConfigOp::SetExt:
            // SetExt 承载的是**全局层交易规则**（`ext.rules`），文案不能只说连接参数——
            // 失败通知会让用户去改连接地址。
            return "修改全局配置";
        case TdConfigOp::SetQryIntervals:
            return "修改查询间隔";
        case TdConfigOp::SetProductRules:
            return "修改品种交易规则";
        case TdConfigOp::SetInstrumentRules:
            return "修改合约交易规则";
        case TdConfigOp::UpdateAccount:
            return "修改账户";
        case TdConfigOp::SetAccountEnabled:
            return "启用或禁用账户";
        case TdConfigOp::SetAccountRiskControl:
            return "修改账户风控开关";
        case TdConfigOp::SetTradingPaused:
            // 文案必须说「暂停交易」而不是「暂停账户」：后者会让用户以为账户离线（行情/回报/
            // 撤单都不动了），而实际只拦报单。这正是 ADR 0070 决策 7 要求讲清的行为差异。
            return "暂停或恢复账户交易";
    }
    return "交易配置变更";
}

/// 两次配置之间「拍平的任一输入」是否变化——三层规则 + 每个账户的风控开关。
///
/// 用**配置前后对比**而不是逐 op 判断参数形态：op 的语义只在 `apply_config_op` 一处实现，
/// 这里再从 `params` 反推「这个 op 会不会影响规则」就是第二份知识——新增一个能改规则的 op
/// 时这里不会报错，只会静默漏拍平（配置改了、下单仍按旧规则跑，最难查的一类故障）。
bool rule_inputs_changed(const TdConfig& before, const TdConfig& after) {
    if (before.ext.rules != after.ext.rules || before.product_rules != after.product_rules ||
        before.instrument_rules != after.instrument_rules) {
        return true;
    }
    // `risk_enabled` 的有效值来自账户级开关：任一账户的开关变化都要重拍该账户的会话。
    // 被删除的账户不必考虑——它的会话已随之销毁。
    for (const auto& account : after.accounts) {
        const AccountConfig* old_account = find_account_in(before, account.account_id);
        if (old_account == nullptr ||
            old_account->risk_control_enabled != account.risk_control_enabled) {
            return true;
        }
    }
    return false;
}

}  // namespace

// ============================================================================
// td_api_config.cpp: 配置热更新编排 (设计 §5.9 日志配置热更新, §3.3 op-based 变更)
// - apply_config_change: TD_REQ_MODIFY_CONFIG op-based 变更 (副本 + 校验 + 持久化 + 回滚)
// - report_config: 上报当前 td 配置 (脱敏, RTN_TD_CONFIG)
// - report_log_config: 上报当前 log 配置
// - report_full_snapshot: 上报完整快照 (RTN_TD_CONFIG + RTN_LOG_CONFIG + per-session RTN_TD_STATUS)
// 注意: tdctp 不处理 SHM SET / 不上报 SHM 配置 (事件通道由 master 管理)
// 与 md_api_config.cpp 模式一致, 差异: TdConfig 脱敏 (to_safe_json) + 多账户 (sessions_ 状态保护)
// ============================================================================

std::shared_ptr<const TradingRulesSnapshot> TdApi::make_rules_snapshot(
    const std::string& account_id) const {
    // 风控开关的「输入」是账户级 risk_control_enabled（ADR 0068 决策 9）；其余字段来自三层。
    // 「输入 → 有效值」的唯一映射在纯函数里（可被单元测试钉住，#584）。
    const bool risk_enabled = effective_risk_enabled(config_, account_id);
    return std::make_shared<const TradingRulesSnapshot>(config_.ext.rules, config_.product_rules,
                                                        config_.instrument_rules, risk_enabled);
}

void TdApi::refit_trading_rules() {
    // 拍平 + 整体替换（ADR 0068 决策 3/6）：每个会话拿到该账户的新快照，会话内部给已装载的
    // 合约整表重挂指针。同一个处理轮次内完成，期间不处理回报 —— 这是本票唯一的主循环占用点。
    std::size_t refitted = 0;
    std::size_t blocks = 0;
    for (auto& [account_id, session] : sessions_) {
        if (session == nullptr) {
            continue;
        }
        auto snapshot = make_rules_snapshot(account_id);
        // 规则块是**按需 intern** 的：解析发生在会话重挂已装载合约时，因此计数必须在
        // set_trading_rules 之后读（之前读恒为 0，日志会声称「拍平出 0 个块」）。
        const TradingRulesSnapshot* resolved_by = snapshot.get();
        session->set_trading_rules(std::move(snapshot));
        blocks += resolved_by->rule_block_count();
        ++refitted;
    }
    if (refitted > 0) {
        SPDLOG_INFO(
            "td trading rules flattened | sessions={} rule_blocks={} products={} instruments={}",
            refitted, blocks, config_.product_rules.size(), config_.instrument_rules.size());
    }
}

void TdApi::sync_account_password(const std::string& account_id, const std::string& new_password) {
    // #931 / 契约 td-account-ops「修改密码」：U 改密成功后同步进程配置（集中校验 →
    // 原子落盘 → 替换内存）。这不是配置变更事件：不 report_config / 不广播 RTN_TD_CONFIG、
    // 不拍平三层规则、不重推账户状态。
    TdConfig candidate = config_;
    AccountConfig* target = nullptr;
    for (auto& account : candidate.accounts) {
        if (account.account_id == account_id) {
            target = &account;
            break;
        }
    }
    if (target == nullptr) {
        SPDLOG_WARN("td account password sync skipped | reason=account_not_found account={}",
                    account_id);
        return;
    }
    target->ext.password = new_password;

    bool persisted = false;
    if (const auto validation_error = validate(candidate); validation_error.has_value()) {
        SPDLOG_ERROR("td account password config validate failed | account={} error=\"{}\"",
                     account_id, *validation_error);
    } else {
        try {
            candidate.save(config_path_);
            config_ = std::move(candidate);
            persisted = true;
            SPDLOG_INFO("td account password config synced | account={} path={}", account_id,
                        config_path_.string());
        } catch (const std::exception& e) {
            SPDLOG_ERROR("td account password config save failed | account={} path={} error=\"{}\"",
                         account_id, config_path_.string(), e.what());
        }
    }
    if (persisted) {
        return;
    }
    // 落盘/校验失败：进程内配置仍保留新密码（本进程登出重登读取新值，避免回到旧密码），
    // 磁盘保持旧值；改密结果仍为成功（会话已更新），另发一条 ERROR 通知让用户手工同步。
    for (auto& account : config_.accounts) {
        if (account.account_id == account_id) {
            account.ext.password = new_password;
            break;
        }
    }
    const AccountConfig* refreshed = find_account_in(config_, account_id);
    const std::string display = account_display_name(
        account_id, refreshed != nullptr ? refreshed->account_name : std::string());
    notify_ui_.error(password_config_save_failed_message(display), /*popup=*/false, account_id);
}

void TdApi::apply_config_change(const TdConfigOpReq& req) {
    SPDLOG_DEBUG("td config change received | op={}", magic_enum::enum_name(req.op));

    // 已删除的 `enable_lock_mode`（ADR 0068 决策 10 / #584）：`SetExt` 请求里带该键按
    // 总则 §8「未知字段忽略」处理——**不报错**（旧前端 / 旧脚本仍会带），但必须留一条 WARN，
    // 否则调用方会以为「改了但没生效」，而这正是本票要消灭的死配置形态。
    if (req.op == TdConfigOp::SetExt) {
        const auto ext_patch = req.params.find("ext");
        if (ext_patch != req.params.end() && ext_patch->is_object() &&
            ext_patch->contains("enable_lock_mode")) {
            SPDLOG_WARN("td config setext ignored removed key | key=enable_lock_mode");
        }
    }

    const TdConfig old_config = config_;

    // 原子提交（td_config_commit.h）：应用 → 校验 → 持久化 → 应用内存 → 生效回调。
    // **拍平排在保存成功之后**（ADR 0068 决策 4）：先拍平后保存失败会留下「行为已变但配置
    // 回滚」的分裂态，而配置界面显示的是旧值 —— 无从诊断。
    const auto outcome = commit_config_change(
        &config_, req,
        [this](const TdConfig& candidate, std::string* error) {
            // 持久化到 config_path_ 的 td section（tmp + rename 原子写）。
            try {
                candidate.save(config_path_);
                SPDLOG_INFO("td config persisted | path={}", config_path_.string());
                return true;
            } catch (const std::exception& e) {
                // e.what() 只进日志（`prose | k=v`），不进通知正文（review-checklist §2.6）。
                if (error != nullptr) {
                    *error = e.what();
                }
                return false;
            }
        },
        [this, &req, &old_config](const TdConfig&) {
            // 4.1 RemoveAccount 不受状态保护（契约 td-config §2.1）：配置已落盘，若目标账户
            //     仍有活跃会话，立即销毁会话并推终态 Offline（ADR 0045 决策 5；交易数据不删）。
            //     放在保存成功之后 —— 保存失败已整体不生效，不能先拆会话再报「操作失败」。
            if (req.op == TdConfigOp::RemoveAccount) {
                const auto account_id = req.params.value("account_id", "");
                if (!account_id.empty() && find_session(account_id) != nullptr) {
                    SPDLOG_INFO(
                        "td account session dissolved by config op | op=RemoveAccount account={}",
                        account_id);
                    disconnect_account_by_id(account_id);
                }
            }
            // 5. 拍平三层规则并整体替换各会话的快照（保存成功之后，见上）。
            //    只在输入真的变了时做：一次拍平要给每个会话的每个已装载合约重挂指针，
            //    与规则无关的 op 白付这段主循环时间没有意义。
            if (rule_inputs_changed(old_config, config_)) {
                refit_trading_rules();
            }
            // 5.1 合规监测阈值热更新（#585）：阈值是账户级（不进三层拍平），保存成功后直接
            //     下发给各活跃会话；风控开关的有效值可能与阈值同时变化，一并重推。
            //     `set_compliance_config` 对重复下发的同一份配置是幂等的（越限标志挡住重复
            //     告警），因此不需要先判「这次 op 到底改没改阈值」。
            //
            // 5.2 暂停交易热更新（#586 / 合规 5.5.1）：只改会话里的一个 bool，不碰连接、不碰
            //     在飞委托。放在同一个循环里（两者都是账户级、都必须在保存成功之后、都与三层
            //     拍平无关），避免对同一份 accounts 走两遍。`set_trading_paused` 同样是幂等的。
            // 5.3 展示名热更新（ADR 0056 决策 3 / ADR 0080 决策 5）：`account_name` 是通用层
            //     字段，活跃会话允许改名（上面 3.5 的状态保护只拦连接参数）——会话的通知正文
            //     要立刻用新名字，否则「账户 A 登录成功」会一直用旧展示名。
            for (const AccountConfig& account : config_.accounts) {
                if (AccountSession* session = find_session(account.account_id);
                    session != nullptr) {
                    session->set_compliance_config(
                        effective_risk_enabled(config_, account.account_id),
                        account.compliance_thresholds);
                    session->set_trading_paused(account.trading_paused);
                    session->set_account_display_name(account.account_name);
                }
            }
        },
        [this, &req]() -> std::optional<ConfigCommitOutcome> {
            // 3.5 状态保护（契约 td-config §2.1）：仅要求 Idle 的 op（触及连接参数的
            // UpdateAccount）在 session 活跃时拒绝。只改通用层字段（如 account_name）不受
            // 保护——展示名不是连接参数，改名不该逼用户先登出（ADR 0056 决策 3）。
            // RemoveAccount 不受状态保护：它的会话销毁在保存成功之后执行（上面那步）。
            if (!requires_idle(req.op, req.params)) {
                return std::nullopt;
            }
            const std::string account_id = req.params.value("account_id", "");
            if (account_id.empty() || find_session(account_id) == nullptr) {
                return std::nullopt;
            }
            SPDLOG_WARN("td config change rejected | op={} account={} reason=session_active",
                        magic_enum::enum_name(req.op), account_id);
            ConfigCommitOutcome rejection;
            rejection.result = ConfigCommitResult::StateRejected;
            rejection.detail = account_id;
            return rejection;
        });

    switch (outcome.result) {
        case ConfigCommitResult::OpRejected:
            SPDLOG_WARN("td config op rejected | reason=\"invalid_argument\" msg=\"{}\"",
                        outcome.detail);
            // 契约 td-config 要求「失败原因通过 NOTIFY_UI 传达」，但正文必须是纯 prose
            // （review-checklist §2.6）：detail 是 `prose | k=v` 日志形态，原样拼进去等于把
            // 日志行端给用户。正文说明**在做什么时失败了**（用户据此知道改哪里）。
            notify_ui_.error(std::format("{}失败，已保留原有配置", config_op_label(req.op)));
            report_config();  // 上报当前旧值, 清前端 pending
            return;
        case ConfigCommitResult::ValidateRejected:
            SPDLOG_WARN("td config change rejected | reason=\"validate_error\" msg=\"{}\"",
                        outcome.detail);
            // 正文点名**校验范围**（用户据此去查哪些字段），具体哪条规则不过留在日志行。
            notify_ui_.error("交易配置有误，请检查账户与连接参数后重试");
            report_config();
            return;
        case ConfigCommitResult::StateRejected:
            // 正文点名账户并提示先登出：detail 是 account_id，不是日志形态。
            notify_ui_.error(std::format("账户 {} 尚未登出，请先登出再修改配置", outcome.detail));
            report_config();
            return;
        case ConfigCommitResult::SaveRejected:
            SPDLOG_ERROR("failed to persist td config, config unchanged | path={} error=\"{}\"",
                         config_path_.string(), outcome.detail);
            notify_ui_.error("交易配置保存失败，已保留原有配置");
            report_config();
            return;
        case ConfigCommitResult::Applied:
            break;
    }

    // 6. 审计日志: 关键字段 old->new (不记录敏感值如 password)
    // 注: enable_auto_login_logout 已随契约 auto-login 迁移（SET/RTN_AUTO_LOGIN 帧）
    if (old_config.qry_min_interval_ms != config_.qry_min_interval_ms) {
        SPDLOG_INFO("qry_min_interval_ms changed | old={} new={}", old_config.qry_min_interval_ms,
                    config_.qry_min_interval_ms);
    }
    if (old_config.accounts.size() != config_.accounts.size()) {
        SPDLOG_INFO("accounts count changed | old={} new={}", old_config.accounts.size(),
                    config_.accounts.size());
    }
    if (rule_inputs_changed(old_config, config_)) {
        // 三层规则变更：记下各层条目数，便于事后对「为什么这单按这个顺序拆」取证。
        SPDLOG_INFO("trading rules changed | op={} global_configured={} products={} instruments={}",
                    magic_enum::enum_name(req.op), !config_.ext.rules.empty(),
                    config_.product_rules.size(), config_.instrument_rules.size());
    }
    // 暂停 / 恢复交易必须留**逐账户的 old->new 审计行**（合规 §S11 把暂停/恢复列为可单独
    // 举证的监测事件）。只记 `op=SetTradingPaused` 的那行无法回答「哪个账户在什么时候被
    // 暂停了」——而事后复盘应急操作时问的正是这个。
    for (const AccountConfig& account : config_.accounts) {
        const AccountConfig* old_account = find_account_in(old_config, account.account_id);
        const bool was_paused = old_account != nullptr && old_account->trading_paused;
        if (was_paused != account.trading_paused) {
            SPDLOG_INFO("td trading paused changed | account={} paused={}", account.account_id,
                        account.trading_paused);
        }
    }
    SPDLOG_INFO("td config updated | op={}", magic_enum::enum_name(req.op));

    // ADR 0055: 查询通道最小间隔热更新——对活跃会话立即生效（无需重登/重启）。
    for (auto& [account_id, session] : sessions_) {
        if (session != nullptr) {
            session->set_query_min_interval(std::chrono::milliseconds(config_.qry_min_interval_ms));
        }
    }

    // 契约 account-status: 配置账户集变化 (含盘中新加未连接账户) -> 全量重推 2018,
    // 无会话账户推 Offline, 让策略立即感知新账户存在且未登录
    // (删配置账户的会话已在生效回调里销毁并推过 Offline/终态, 此处只覆盖仍配置的账户)
    report_account_status_all();

    // 成功路径必须上报 RTN_TD_CONFIG (脱敏), 让 dzweb 镜像更新
    // 契约: REQ (TD_REQ_MODIFY_CONFIG) 必须有对应 RTN (TD_RTN_CONFIG)
    report_config();
}

void TdApi::report_config() {
    // 上报当前 td 配置 (脱敏: 账户 ext.password -> "****"), 推 RTN_TD_CONFIG
    try {
        platform::write_ext_inst_json_obj(event_writer_, dztrader::FRAME_TD_RTN_CONFIG, name_,
                                          config_.to_safe_json());
    } catch (const dztrader::Exception& e) {
        SPDLOG_ERROR("rtn_td_config failed | err_code={} msg=\"{}\"",
                     static_cast<int32_t>(e.code()), e.what());
    } catch (const std::exception& e) {
        SPDLOG_ERROR("rtn_td_config failed | error=\"{}\"", e.what());
    }
}

void TdApi::report_log_config() { log_config_.rtn_log_config(event_writer_); }

void TdApi::report_auto_login() {
    try {
        auto_login_config_.rtn_auto_login();
    } catch (const std::exception& e) {
        SPDLOG_ERROR("rtn_auto_login failed | error=\"{}\"", e.what());
    }
}

void TdApi::report_full_snapshot() {
    // 设计 §5.9: 上报完整快照, 让 dzweb 冷启动时填充镜像
    // 由 run() 启动和 dztrader::FRAME_QUERY_FULL_SNAPSHOT 帧触发
    // 顺序: RTN_TD_CONFIG (脱敏) + RTN_LOG_CONFIG + RTN_AUTO_LOGIN + per-session RTN_TD_STATUS +
    // RTN_PROGRESS 注意: tdctp 不上报 SHM 配置 (事件通道由 master 管理) per-session RTN_TD_STATUS
    // 由 report_state() 转发
    report_config();
    report_log_config();
    report_auto_login();
    report_state();
    // 契约 account-status: 快照含账户三态 (无 session 账户推 Offline), 冷启动镜像一次到位
    report_account_status_all();
    SPDLOG_DEBUG("td full snapshot reported | name={}", name_);
}

}  // namespace dztrader::ctp
