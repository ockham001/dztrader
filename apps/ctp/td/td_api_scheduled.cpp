#include "td/td_api.h"

#include <chrono>
#include <string>
#include <vector>

#include <magic_enum/magic_enum.hpp>
#include <spdlog/spdlog.h>

#include <dztrader/core/random.h>
#include <dztrader/date_time/date_time.h>

namespace dztrader::ctp {

// ============================================================================
// td_api_scheduled.cpp: 定时任务 (参考 md_api_scheduled.cpp)
// - 事件通道 SHM 预加载 (被动, 由 dztrader::FRAME_PRELOAD_EVENT_SHM 触发)
// - 自动调度 (登录/登出, 对齐分钟 25 秒; 设计 §5.7)
// 与 md_api_scheduled.cpp 的差异: td 无行情数据通道维护,
// 登录/登出动作作用于所有 enabled 账户
// ============================================================================

void TdApi::schedule_event_shm_preload(const dztrader::ShmPreload& params) {
    // 随机延迟 0-5 秒, 避免多进程同时文件 I/O (与 md_api_scheduled.cpp 一致)
    auto delay_ms = core::random_jitter(0, 5000);
    SPDLOG_DEBUG("event shm preload scheduled | delay={}ms pages={} bytes={}", delay_ms.count(),
                 params.pages, params.bytes);
    timer_queue_.schedule_after_replace("event_shm_maint", delay_ms,
                                        [this, params]() { on_event_shm_timer(params); });
}

void TdApi::on_event_shm_timer(const dztrader::ShmPreload& params) {
    try {
        // 事件通道 reader_ 维护
        if (params.pages > 0) {
            reader_.prefetch_pages(params.pages);
        }
        if (params.bytes > 0) {
            reader_.prefetch_for_bytes(params.bytes);
        }
        reader_.release_old_pages();

        // 事件通道 event_writer_ 维护
        if (params.pages > 0) {
            event_writer_.prefetch_pages(params.pages);
        }
        if (params.bytes > 0) {
            event_writer_.prefetch_for_bytes(params.bytes);
        }
        event_writer_.close_old_pages();

        SPDLOG_DEBUG("event shm preload done | pages={} bytes={}", params.pages, params.bytes);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("event shm timer failed | error=\"{}\"", e.what());
    }
}

void TdApi::schedule_auto_sched_timer() {
    // 计算到下个分钟 25 秒的延迟 (错峰: 避开整分钟 0 秒的繁忙时段)
    // 与 md_api_scheduled.cpp schedule_auto_sched_timer 完全一致
    auto now = DateTime::local_now();
    int current_sec = now.second();
    int delay_sec = 0;
    if (current_sec < 25) {
        delay_sec = 25 - current_sec;  // 当前分钟的 25 秒还没到
    } else {
        delay_sec = (60 - current_sec) + 25;  // 到下个分钟的 25 秒
    }

    timer_queue_.schedule_after_replace("auto_sched", std::chrono::seconds(delay_sec),
                                        [this]() { on_sched_timer(); });
}

void TdApi::on_sched_timer() {
    // 读 system_clock 获取当前本地时间 (用户需确保 OS 时区与交易所时区一致)
    // 评估动作 (每次唤醒全量重评估, 不依赖上次状态), 重排定时器
    try {
        // 锁号扫描必须在评估动作之前再跑一次 (#791): 主循环顺序是「事件批处理 → 定时器
        // tick（本函数）→ publish_changed_states」。同一迭代里先到的失败事件还没有被
        // sweep 扫到；这里不刷新的话，登录分钟的评估会按「未命中锁号」走一次恢复 ——
        // 正是柜台明令禁止的那一次重试。
        update_login_lockout_marker();

        auto now = DateTime::local_now();
        auto hh_mm = now.to_string("%H:%M");
        int weekday = static_cast<int>(now.weekday());  // ISO 8601: 1=周一...7=周日

        // 多账户: 「是否已登录」不再等于「是否存在会话对象」(#791)。停在失败态的会话对象
        // 不会被回收（回收判据只认 Idle），把它当「已登录」会让登录时刻永远等不到 ——
        // 2026-12-11 实测账户因此挂了 1 小时 15 分钟直到排程登出。
        //
        // 两个判据分开, 原因见 evaluate_td_sched_decision 的注释:
        // - 登出用「存在任意会话」(既有语义, 失败态会话也必须在登出时刻清理);
        // - 恢复用「存在失败态的启用账户会话」(只对这些账户动手, 进行中/就绪都不碰)。
        const bool has_any_session = !sessions_.empty();
        bool has_failed_session = false;
        for (const auto& [account_id, session] : sessions_) {
            if (!td_state_is_login_failure(session->state())) {
                continue;
            }
            const auto* account = find_account_in(config_, account_id);
            if (account != nullptr && account->enabled) {
                has_failed_session = true;
                break;
            }
        }
        // 排程单一真相源：auto_login_config_（契约 auto-login 迁移完成）
        auto sched = to_sched_view(auto_login_config_.config());
        const TdSchedDecision decision =
            evaluate_td_sched_decision(sched, weekday, hh_mm, has_any_session, has_failed_session);

        switch (decision) {
            case TdSchedDecision::Login: {
                // 锁号后停止自动重试 (#791): 柜台已明确禁止登录/认证, 再试只会更糟,
                // 必须人工改配置或联系柜台解除 —— 自动恢复同样被拦 (见下个分支)。
                if (login_lockout_.locked()) {
                    SPDLOG_WARN("auto sched login skipped | reason=login_lockout time={}", hh_mm);
                    break;
                }
                SPDLOG_INFO("auto sched login | time={} weekday={}", hh_mm, weekday);
                // 对所有 enabled 且未连接的账户调用 connect_account_by_id
                // (已连接的跳过, 幂等)
                for (const auto& acc : config_.accounts) {
                    if (acc.enabled && find_session(acc.account_id) == nullptr) {
                        connect_account_by_id(acc.account_id);
                    }
                }
                break;
            }
            case TdSchedDecision::Recover: {
                if (login_lockout_.locked()) {
                    SPDLOG_WARN("auto sched recover skipped | reason=login_lockout time={}", hh_mm);
                    break;
                }
                SPDLOG_INFO("auto sched login recover | time={} weekday={}", hh_mm, weekday);
                recover_failed_login_sessions(hh_mm);
                break;
            }
            case TdSchedDecision::Logout: {
                SPDLOG_INFO("auto sched logout | time={} weekday={}", hh_mm, weekday);
                // 收集 account_id 列表, 避免迭代器失效 (disconnect_account_by_id 会 erase)
                std::vector<std::string> ids;
                ids.reserve(sessions_.size());
                for (const auto& [id, _] : sessions_) {
                    ids.push_back(id);
                }
                for (const auto& id : ids) {
                    disconnect_account_by_id(id);
                }
                break;
            }
            case TdSchedDecision::None:
                break;
        }
    } catch (const std::exception& e) {
        SPDLOG_ERROR("sched timer failed | error=\"{}\"", e.what());
    }
    // 重排: 重新对齐到下个分钟 25 秒 (避免回调耗时累积导致漂移)
    try {
        schedule_auto_sched_timer();
    } catch (const std::exception& e) {
        SPDLOG_ERROR("schedule_auto_sched_timer failed | error=\"{}\"", e.what());
    }
}

void TdApi::recover_failed_login_sessions(const std::string& hh_mm) {
    // #791: 登录时刻发现失败态 → 自动执行既有恢复两段式「先登出、再登录」
    // (ADR 0051 决策 4 的自动化版)。只动登录链失败态五态 (契约 td-status §2.2);
    // 进行中 (连接中 → 收尾查询) 与就绪会话不在名单里, 绝不打断。
    //
    // 为什么不能只调 connect_account_by_id: 失败态的会话对象仍在 sessions_ 里, 它的幂等
    // 守卫 (find_session != nullptr → skip) 会静默跳过 —— 这正是 2026-12-11 现场账户
    // 「挂到下一个登出时刻」的直接机制。
    struct RecoverTarget {
        std::string account_id;
        TdState state;
    };
    std::vector<RecoverTarget> targets;
    for (const auto& [account_id, session] : sessions_) {
        if (!td_state_is_login_failure(session->state())) {
            continue;
        }
        const auto* account = find_account_in(config_, account_id);
        if (account == nullptr || !account->enabled) {
            SPDLOG_INFO("auto sched recover skipped | account={} reason=account_disabled",
                        account_id);
            continue;
        }
        targets.push_back({account_id, session->state()});
    }
    for (const auto& target : targets) {
        SPDLOG_INFO("auto sched recover | account={} state={} time={}", target.account_id,
                    magic_enum::enum_name(target.state), hh_mm);
        // 先登出 (推终态 + 销毁会话) 再登录: 顺序不能反, 反了会被上面的幂等守卫跳过。
        disconnect_account_by_id(target.account_id);
        connect_account_by_id(target.account_id);
    }
}

void TdApi::try_recover_login() {
    // --recover 崩溃恢复: 启动时若在会话区间内, 对所有 enabled 账户补登
    // 参考 md_api_ctp.cpp try_recover_login, 差异: td 多账户, 遍历 config_.accounts
    if (!recover_) {
        return;
    }

    auto now = DateTime::local_now();
    auto hh_mm = now.to_string("%H:%M");
    int weekday = static_cast<int>(now.weekday());

    // 1. 星期过滤 (周一 06:00 ~ 周六 05:59)
    if (!is_trading_window(weekday, hh_mm)) {
        SPDLOG_INFO("recover skipped | reason=\"non_trading_window\" time={} weekday={}", hh_mm,
                    weekday);
        return;
    }

    // 2. 会话区间判断 (任意 schedule 的 [login_time, logout_time) 内)
    //    排程单一真相源：auto_login_config_
    auto sched = to_sched_view(auto_login_config_.config());
    if (!should_be_logged_in(sched, hh_mm)) {
        SPDLOG_INFO("recover skipped | reason=\"not_in_session\" time={}", hh_mm);
        return;
    }

    // 3. 对所有 enabled 账户补登 (已连接的跳过, 幂等)
    SPDLOG_INFO("recover login | time={} weekday={}", hh_mm, weekday);
    for (const auto& acc : config_.accounts) {
        if (acc.enabled && find_session(acc.account_id) == nullptr) {
            connect_account_by_id(acc.account_id);
        }
    }
}

}  // namespace dztrader::ctp
