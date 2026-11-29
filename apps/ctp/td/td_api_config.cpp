#include "td/td_api.h"

#include <chrono>
#include <format>
#include <string_view>

#include <magic_enum/magic_enum.hpp>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <dztrader/core/core_data_type.h>  // DZ_NOTIFY_ERROR
#include <dztrader/data_type.h>
#include <dztrader/platform/frame_codec.h>
#include <dztrader/struct.h>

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
            return "修改柜台连接参数";
        case TdConfigOp::SetQryIntervals:
            return "修改查询间隔";
        case TdConfigOp::UpdateAccount:
            return "修改账户";
        case TdConfigOp::SetAccountEnabled:
            return "启用或禁用账户";
        case TdConfigOp::SetAccountRiskControl:
            return "修改账户风控开关";
        case TdConfigOp::SetAccountCurrency:
            return "修改账户币种";
    }
    return "交易配置变更";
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

void TdApi::apply_config_change(const TdConfigOpReq& req) {
    SPDLOG_DEBUG("td config change received | op={}", magic_enum::enum_name(req.op));

    // 1. 复制 config_ 副本, 应用 op (纯函数, 无副作用)
    //    apply_config_op 抛 std::invalid_argument 表示 op 参数非法 (重复 AddAccount /
    //    UpdateAccount 不存在 / 越界), 由编排层捕获并通知 UI
    TdConfig new_config = config_;
    try {
        apply_config_op(new_config, req);
    } catch (const std::invalid_argument& e) {
        SPDLOG_WARN("td config op rejected | reason=\"invalid_argument\" msg=\"{}\"", e.what());
        // 契约 td-config 要求「失败原因通过 NOTIFY_UI 传达」，但正文必须是纯 prose
        // （review-checklist §2.6）：e.what() 是 `prose | k=v` 日志形态，原样拼进去等于把
        // 日志行端给用户。正文说明**在做什么时失败了**（用户据此知道改哪里），
        // 具体哪个字段非法留在上面那行日志里。
        notify_ui_.error(std::format("{}失败，已保留原有配置", config_op_label(req.op)));
        report_config();  // 上报当前旧值, 清前端 pending
        return;
    }

    // 2. 集中校验 (格式检查: account_id 非空/≤12 字节/字符集/唯一, account_name 长度/
    //    控制字符/展平唯一, broker_id 非空, intervals > 0 等；契约 td-config §7)
    if (auto err = validate(new_config)) {
        SPDLOG_WARN("td config change rejected | reason=\"validate_error\" msg=\"{}\"", *err);
        // 契约 td-config 要求「失败原因通过 NOTIFY_UI 传达」，但正文必须是纯 prose
        // （review-checklist §2.6）：`*err` 是 `prose | k=v` 日志形态（如
        // `account_id charset invalid | account_id="x"`），拼进正文等于把日志行端给用户。
        // 正文点名**校验范围**（用户据此知道去查哪些字段），具体哪条规则不过留在日志行。
        notify_ui_.error("交易配置校验未通过，请检查账户与连接参数后重试");
        report_config();
        return;
    }

    // 3. 状态保护（契约 td-config §2.1）：仅要求 Idle 的 op（触及连接参数的 UpdateAccount）
    //    在 session 活跃时拒绝。只改通用层字段（如 account_name）不受保护——展示名不是连接
    //    参数，改名不该逼用户先登出（ADR 0056 决策 3）。RemoveAccount 不受状态保护，其会话
    //    销毁在持久化成功之后执行（第 4.1 步）。
    if (requires_idle(req.op, req.params)) {
        auto account_id = req.params.value("account_id", "");
        if (!account_id.empty()) {
            auto* session = find_session(account_id);
            if (session != nullptr) {
                SPDLOG_WARN("td config change rejected | op={} account={} reason=session_active",
                            magic_enum::enum_name(req.op), account_id);
                notify_ui_.error(std::format("账户 {} 正在连接, 请先登出再修改配置", account_id));
                report_config();
                return;
            }
        }
    }

    // 4. 持久化到 config_path_ 的 td section (先持久化, 成功后再应用内存, 失败回滚)
    TdConfig old_config = config_;
    config_ = new_config;
    try {
        new_config.save(config_path_);
        SPDLOG_INFO("td config persisted | path={}", config_path_.string());
    } catch (const std::exception& e) {
        SPDLOG_ERROR("failed to persist td config, rolling back | path={} error=\"{}\"",
                     config_path_.string(), e.what());
        config_ = old_config;
        // 同上：e.what() 不进程正文；路径与错误留在上面那行日志里。
        notify_ui_.error("交易配置保存失败，已回滚为原有配置");
        report_config();
        return;
    }

    // 4.1 RemoveAccount 不受状态保护（契约 td-config §2.1）：配置已落盘，若目标账户仍有活跃
    //     会话，立即销毁会话并推终态 Offline（ADR 0045 决策 5；交易数据不删）。放在持久化
    //     成功之后——保存失败已回滚，不能先拆会话再报"操作失败"。
    if (req.op == TdConfigOp::RemoveAccount) {
        const auto account_id = req.params.value("account_id", "");
        if (!account_id.empty() && find_session(account_id) != nullptr) {
            SPDLOG_INFO("td account session dissolved by config op | op=RemoveAccount account={}",
                        account_id);
            disconnect_account_by_id(account_id);
        }
    }

    // 5. 审计日志: 关键字段 old->new (不记录敏感值如 password)
    // 注: enable_auto_login_logout 已随契约 auto-login 迁移（SET/RTN_AUTO_LOGIN 帧）
    if (old_config.ext.enable_lock_mode != new_config.ext.enable_lock_mode) {
        SPDLOG_INFO("lock_mode changed | old={} new={}", old_config.ext.enable_lock_mode,
                    new_config.ext.enable_lock_mode);
    }
    if (old_config.qry_min_interval_ms != new_config.qry_min_interval_ms) {
        SPDLOG_INFO("qry_min_interval_ms changed | old={} new={}", old_config.qry_min_interval_ms,
                    new_config.qry_min_interval_ms);
    }
    if (old_config.accounts.size() != new_config.accounts.size()) {
        SPDLOG_INFO("accounts count changed | old={} new={}", old_config.accounts.size(),
                    new_config.accounts.size());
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
    // (删配置账户的会话已在第 4.1 步销毁并推过 Offline/终态, 此处只覆盖仍配置的账户)
    report_account_status_all();

    // 6. 成功路径必须上报 RTN_TD_CONFIG (脱敏), 让 dzweb 镜像更新
    //    契约: REQ (TD_REQ_MODIFY_CONFIG) 必须有对应 RTN (TD_RTN_CONFIG)
    //    dzweb 消费本帧：更新 `td_config` 镜像 + WS `td_rtn_config`，并按网关整组
    //    reconcile 账户注册表（契约 td-config §4/§5）
    report_config();
}

void TdApi::report_config() {
    // 上报当前 td 配置 (脱敏: 账户 ext.password -> "****"), 推 RTN_TD_CONFIG
    try {
        platform::write_ext_inst_json_obj(event_writer_, DZ_FRAME_TD_RTN_CONFIG, name_,
                                          config_.to_safe_json());
    } catch (const dztrader::Exception& e) {
        SPDLOG_ERROR("rtn_td_config failed | err_code={} msg=\"{}\"", e.code(), e.what());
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
    // 由 run() 启动和 DZ_FRAME_QUERY_FULL_SNAPSHOT 帧触发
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
