#include "td_domain_service.h"

#include "td_read_db.h"
#include "td_row_json.h"

#include <dztrader/date_time/date.h>
#include <dztrader/structs.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstddef>
#include <format>
#include <limits>
#include <utility>

namespace dztrader::webui {

namespace {

/// 交易行 WS 事件名（契约 webui-ws §2.5 四类交易事件；本服务转发委托、成交、持仓与资金）。
constexpr const char* kOrderReportEvent = "td_order_report";
constexpr const char* kTradeReportEvent = "td_trade_report";
constexpr const char* kPositionInfoEvent = "td_position_info";
constexpr const char* kTradingAccountEvent = "td_trading_account";
constexpr const char* kTransferRspEvent = "td_transfer_rsp";
constexpr const char* kTransferRtnEvent = "td_transfer_rtn";
constexpr const char* kPasswordUpdateRspEvent = "td_password_update_rsp";
constexpr const char* kBankBalanceRspEvent = "td_bank_balance_rsp";

/// `dztrader::Date`（距纪元天数）→ "YYYYMMDD"；非法回落空串。
std::string date_text(int32_t date) {
    try {
        const dztrader::Date day{date};
        if (day.year() < 1970 || day.year() > 9999) {
            return {};
        }
        return std::format("{:04d}{:02d}{:02d}", day.year(), day.month(), day.day());
    } catch (...) {
        return {};
    }
}

/// ORDER_REPORT 帧 → 契约 rest §2.9.3 委托行内部形态（字段拷贝，无需持 FrameView）。
TdOrderRecord to_record(const dztrader::OrderReport& report) {
    TdOrderRecord row;
    row.account_id = std::string(report.account_id);
    row.date = date_text(report.date.days_since_epoch());
    row.order_id = report.order_id;
    row.strategy_id = std::string(report.strategy_id);
    row.instrument_id = std::string(report.instrument_id);
    row.exchange_id = std::string(report.exchange_id);
    row.direction = static_cast<int>(report.direction);
    row.position_effect = static_cast<int>(report.position_effect);
    row.price_type = static_cast<int>(report.price_type);
    row.status = static_cast<int>(report.status);
    row.price = report.price;
    row.volume = static_cast<int>(report.volume);
    row.volume_traded = static_cast<int>(report.volume_traded);
    row.remark = std::string(report.remark);
    row.time = static_cast<int>(report.time.seconds_since_midnight());
    row.avg_price = report.avg_price;
    row.seq = report.seq;
    return row;
}

/// TRADE_REPORT 帧 → 契约 rest §2.9.3 成交行内部形态（字段拷贝，无需持 FrameView）。
TdTradeRecord to_trade_record(const dztrader::TradeReport& report) {
    TdTradeRecord row;
    row.account_id = std::string(report.account_id);
    row.date = date_text(report.date.days_since_epoch());
    row.trade_id = std::string(report.trade_id);
    row.order_id = report.order_id;
    row.strategy_id = std::string(report.strategy_id);
    row.instrument_id = std::string(report.instrument_id);
    row.exchange_id = std::string(report.exchange_id);
    row.direction = static_cast<int>(report.direction);
    row.position_effect = static_cast<int>(report.position_effect);
    row.price = report.price;
    row.volume = static_cast<int>(report.volume);
    row.time = static_cast<int>(report.time.seconds_since_midnight());
    row.seq = report.seq;
    return row;
}

/// TRADING_ACCOUNT 帧 → 契约 rest §2.9.4 资金行内部形态（字段拷贝，无需持 FrameView）。
TdTradingAccountRecord to_trading_account_record(const dztrader::TradingAccount& account) {
    TdTradingAccountRecord row;
    row.account_id = std::string(account.account_id);
    row.date = date_text(account.date.days_since_epoch());
    row.balance = account.balance;
    row.available = account.available;
    row.frozen = account.frozen;
    row.commission = account.commission;
    row.margin = account.margin;
    row.withdraw_quota = account.withdraw_quota;
    row.deposit = account.deposit;
    row.withdraw = account.withdraw;
    row.seq = account.seq;
    return row;
}

/// POSITION_INFO 帧 → 契约 rest §2.9.4 持仓行内部形态（字段拷贝，无需持 FrameView）。
TdPositionRecord to_position_record(const dztrader::PositionInfo& info) {
    TdPositionRecord row;
    row.account_id = std::string(info.account_id);
    row.date = date_text(info.date.days_since_epoch());
    row.instrument_id = std::string(info.instrument_id);
    row.exchange_id = std::string(info.exchange_id);
    row.direction = static_cast<int>(info.direction);
    row.volume = static_cast<int>(info.volume);
    row.frozen_volume = static_cast<int>(info.frozen_volume);
    row.today_volume = static_cast<int>(info.today_volume);
    row.yd_volume = static_cast<int>(info.yd_volume);
    row.price = info.price;
    row.open_price = info.open_price;
    row.seq = info.seq;
    return row;
}

}  // namespace

TdDomainService::TdDomainService(FrameRouter& router,
                                 WsBroadcaster& ws,
                                 DataChangeNotifier& notifier)
    : router_(router),
      ws_(ws),
      notifier_(notifier) {
    register_handlers(router_);
}

void TdDomainService::register_handlers(FrameRouter& router) {
    // 交易帧与登录状态帧均为 struct payload（basic 广播帧），必须 register_raw：
    // handler 在监听线程同步执行、FrameView 有效期内解析，值拷贝后经 poster 投递 IO 线程。
    router.register_raw(dztrader::FRAME_ORDER_REPORT, [this](const shm::FrameView& view) {
        const dztrader::OrderReport report = view.payload<dztrader::OrderReport>();
        post([this, report]() { on_order_report(report); });
    });
    router.register_raw(dztrader::FRAME_TRADE_REPORT, [this](const shm::FrameView& view) {
        const dztrader::TradeReport report = view.payload<dztrader::TradeReport>();
        post([this, report]() { on_trade_report(report); });
    });
    router.register_raw(dztrader::FRAME_POSITION_INFO, [this](const shm::FrameView& view) {
        const dztrader::PositionInfo info = view.payload<dztrader::PositionInfo>();
        post([this, info]() { on_position_info(info); });
    });
    router.register_raw(dztrader::FRAME_TRADING_ACCOUNT, [this](const shm::FrameView& view) {
        const dztrader::TradingAccount account = view.payload<dztrader::TradingAccount>();
        post([this, account]() { on_trading_account(account); });
    });
    router.register_raw(dztrader::FRAME_ACCOUNT_STATUS, [this](const shm::FrameView& view) {
        const dztrader::AccountStatus status = view.payload<dztrader::AccountStatus>();
        post([this, status]() { on_account_status(status); });
    });
    // 批量撤单 RSP 是 **JSON ext 帧**（不是 struct payload），因此用 register_json 而不是
    // register_raw：decode 在监听线程、handler 投递到 IO 线程。RSP 必须在 IO 线程兑现
    // 在途回调（与 REST 回调同线程，见 batch_cancel_service.h 的线程语义）。
    router.register_json<dztrader::platform::BatchCancelRsp>(
        dztrader::FRAME_TD_BATCH_CANCEL_RSP, /*has_instance_id=*/false,
        [this](const std::string&, const dztrader::platform::BatchCancelRsp& rsp) {
            on_batch_cancel_rsp(rsp);
        });
    // 改密 RSP 同样是 JSON ext 帧（无 instance_id）：register_json 在监听线程 decode、
    // handler 投递到 IO 线程后转发 WS（帧转发而非镜像域，见 on_password_update_rsp）。
    router.register_json<dztrader::platform::PasswordUpdateRsp>(
        dztrader::FRAME_TD_PASSWORD_UPDATE_RSP, /*has_instance_id=*/false,
        [this](const std::string&, const dztrader::platform::PasswordUpdateRsp& rsp) {
            on_password_update_rsp(rsp);
        });
    // 转账 RSP/RTN 同为 JSON ext 帧（无 instance_id）：register_json 在监听线程 decode、
    // handler 投递到 IO 线程后转发 WS（帧转发而非镜像域，见 on_transfer_rsp / on_transfer_rtn）。
    router.register_json<dztrader::platform::TransferRsp>(
        dztrader::FRAME_TD_TRANSFER_RSP, /*has_instance_id=*/false,
        [this](const std::string&, const dztrader::platform::TransferRsp& rsp) {
            on_transfer_rsp(rsp);
        });
    router.register_json<dztrader::platform::TransferRsp>(
        dztrader::FRAME_TD_TRANSFER_RTN, /*has_instance_id=*/false,
        [this](const std::string&, const dztrader::platform::TransferRsp& rsp) {
            on_transfer_rtn(rsp);
        });
    // 银行余额查询 RSP 同为 JSON ext 帧（无 instance_id）：register_json 在监听线程 decode、
    // 投递到 IO 线程后在 on_bank_balance_rsp 里清理在途并转发 WS（帧转发而非镜像域）。
    router.register_json<dztrader::platform::BankBalanceRsp>(
        dztrader::FRAME_TD_BANK_BALANCE_RSP, /*has_instance_id=*/false,
        [this](const std::string&, const dztrader::platform::BankBalanceRsp& rsp) {
            post([this, rsp]() { on_bank_balance_rsp(rsp); });
        });
}

void TdDomainService::on_batch_cancel_rsp(const dztrader::platform::BatchCancelRsp& rsp) {
    batch_cancel_.complete(rsp);
}

void TdDomainService::on_password_update_rsp(const dztrader::platform::PasswordUpdateRsp& rsp) {
    // 契约 td-account-ops「dztrader::FRAME_TD_PASSWORD_UPDATE_RSP」/ rest §2.9.18：形态 4 帧转发，
    // 不是镜像域——不写 recent_、不进 snapshot、不碰在线集合/统计/镜像、不广播 data_changed；
    // 不做在线账户过滤（结果属于发起改密的 REST 调用，由前端按 request_id 关联）。
    // payload = RSP 原对象；PasswordUpdateRsp 本身不含任何密码字段。
    ws_.broadcast(kPasswordUpdateRspEvent, "", nlohmann::json(rsp));
}

void TdDomainService::on_transfer_rsp(const dztrader::platform::TransferRsp& rsp) {
    // 契约 td-account-ops「dztrader::FRAME_TD_TRANSFER_RSP」/ rest §2.9.19：形态 4 帧转发，
    // 不是镜像域——不写 recent_、不进 snapshot、不碰在线集合/统计/镜像、不广播 data_changed；
    // 不做在线账户过滤（结果按 request_id 归属发起转账的 REST 调用）。
    // RSP 仅在 error_id != 0 时由 td 写出（成功不写 RSP）；request_id=0 原样转发（前端忽略、
    // 不改 pending）。payload = RSP 原对象，不含任何密码字段。
    ws_.broadcast(kTransferRspEvent, "", nlohmann::json(rsp));
}

void TdDomainService::on_transfer_rtn(const dztrader::platform::TransferRsp& rsp) {
    // 契约 td-account-ops「dztrader::FRAME_TD_TRANSFER_RTN」/ rest §2.9.19：帧转发而非镜像域，
    // 同 on_transfer_rsp。RTN 是银行权威最终结果；request_id=0 原样转发（前端忽略、不改 pending）。
    ws_.broadcast(kTransferRtnEvent, "", nlohmann::json(rsp));
}

void TdDomainService::on_bank_balance_rsp(const dztrader::platform::BankBalanceRsp& rsp) {
    // 契约 td-account-ops「dztrader::FRAME_TD_BANK_BALANCE_RSP」/ rest §2.9.21：先清该账户在途
    // 占用（仅当 request_id 与在途值匹配；同账户单在途），再原样转发 WS。帧转发而非镜像域——
    // 不写 recent_、不进 snapshot、不碰在线集合/统计、不广播 data_changed、不做在线账户过滤；
    // payload = RSP 原对象（不含任何密码字段）。request_id=0（td 无法唯一关联）原样转发但
    // **不清任何在途占用**（否则会提前放开 busy，而 td 侧在途仍保留到 10 秒超时）。
    const auto it = bank_balance_pending_.find(rsp.account_id);
    if (it != bank_balance_pending_.end() && rsp.request_id == it->second.request_id) {
        bank_balance_pending_.erase(it);
    }
    SPDLOG_DEBUG("td bank balance rsp forwarded | account={} request_id={} error_id={}",
                 rsp.account_id, rsp.request_id, rsp.error_id);
    ws_.broadcast(kBankBalanceRspEvent, "", nlohmann::json(rsp));
}

void TdDomainService::set_bank_balance_timeout_scheduler(BankBalanceTimeoutScheduler scheduler) {
    bank_balance_timeout_scheduler_ = std::move(scheduler);
}

bool TdDomainService::begin_bank_balance_query(const std::string& account_id, int32_t request_id) {
    if (request_id <= 0) {
        return false;
    }
    if (bank_balance_pending_.find(account_id) != bank_balance_pending_.end()) {
        return false;
    }
    const uint64_t generation = next_bank_balance_generation_++;
    bank_balance_pending_.emplace(
        account_id, BankBalancePending{.request_id = request_id, .generation = generation});
    if (bank_balance_timeout_scheduler_) {
        // 超时只清除**同一代数**的在途项：RSP 已清或已换新请求时旧定时器不得误清。
        bank_balance_timeout_scheduler_(
            kBankBalanceTimeoutMs, [this, account_id, request_id, generation]() {
                const auto it = bank_balance_pending_.find(account_id);
                if (it == bank_balance_pending_.end() || it->second.generation != generation ||
                    it->second.request_id != request_id) {
                    return;
                }
                bank_balance_pending_.erase(it);
                SPDLOG_WARN(
                    "td bank balance query timeout | account={} "
                    "request_id={} timeout_ms={}",
                    account_id, request_id, kBankBalanceTimeoutMs);
            });
    }
    return true;
}

void TdDomainService::abandon_bank_balance_query(const std::string& account_id) {
    bank_balance_pending_.erase(account_id);
}

std::optional<int32_t> TdDomainService::bank_balance_pending_request_id(
    const std::string& account_id) const {
    const auto it = bank_balance_pending_.find(account_id);
    if (it == bank_balance_pending_.end()) {
        return std::nullopt;
    }
    return it->second.request_id;
}

int32_t TdDomainService::allocate_request_id() {
    // 1..INT32_MAX 单调递增、回绕到 1：绝不返回 0（契约 td-account-ops 要求正整数；
    // 0 保留给「未知/迟到响应，不清前端 pending」）。用 int64_t 计数并在上界显式回 1，
    // 不在 int32_t 上自增以免有符号溢出 UB。
    constexpr int64_t kMaxRequestId = std::numeric_limits<int32_t>::max();
    const int32_t request_id = static_cast<int32_t>(next_request_id_);
    next_request_id_ = next_request_id_ >= kMaxRequestId ? 1 : next_request_id_ + 1;
    return request_id;
}

void TdDomainService::post(std::function<void()> task) { router_.poster()(std::move(task)); }

void TdDomainService::set_market_db_path_provider(std::function<std::string()> provider) {
    market_db_path_ = std::move(provider);
    tick_cache_.clear();
}

void TdDomainService::set_stats_query(std::shared_ptr<TdStatsQuery> query) {
    stats_query_ = std::move(query);
    // 注入后立即重算一次（契约 rest §2.9.5「启动」触发点）。不放在 ctor：ctor 时查询
    // 尚未注入，只会得到 not_ready。
    reconcile_stats();
}

void TdDomainService::reconcile_stats() {
    if (!stats_query_) {
        // 未装配统计查询（API-only / 测试）：统计恒 not_ready，不影响委托列表。
        stats_ready_ = false;
        return;
    }
    const auto snapshot = stats_query_->recompute(online_accounts(), current_trading_day());
    if (!snapshot.has_value()) {
        // 契约 rest §2.9.5：计数器就绪后即使交易库暂时不可读也不降级——保持既有计数器
        // 与 ready 状态，等下一次触发点重算。
        return;
    }
    stats_.reset(*snapshot);
    stats_ready_ = true;
}

nlohmann::json TdDomainService::stats_body() const {
    return td_stats_body(stats_ready_, current_trading_day(), online_accounts(), stats_.values());
}

void TdDomainService::on_account_status(const dztrader::AccountStatus& status) {
    const std::string account(status.account_id);
    if (account.empty()) {
        return;
    }
    switch (status.state) {
        case dztrader::AccountState::Ready: {
            const bool was_online = online_date_.find(account) != online_date_.end();
            const std::optional<std::string> previous_day = current_trading_day();
            online_date_[account] = status.date.days_since_epoch();
            // 登录完成 = td 已装载合约（instruments）；此前的「查不到 tick」负缓存可能
            // 只是在库/合约尚未就绪时拍的快照，必须失效，否则该合约精度长期停在兜底口径。
            tick_cache_.clear();
            // Ready/Offline 翻转、日切、在线集合变化 → 前端清空并重拉基线
            // （契约 webui-ws §2.3 / td-data-sync §8）。
            const std::optional<std::string> current_day = current_trading_day();
            if (!was_online || previous_day != current_day) {
                notifier_.broadcast_data_changed(kTdDataChangedScope);
                SPDLOG_INFO("td online set changed | account={} online={} day={}", account,
                            online_date_.size(), current_day.value_or(""));
            }
            // 契约 rest §2.9.5 重算触发点：账户 Ready——**无条件**，不跟 data_changed 的
            // 「有变化才广播」条件合并。Ready 是**重同步点**而非优化机会：td 崩溃重启时
            // 来不及推 Offline，重登后 `was_online` 仍为 true、日切也未发生，若按「有变化才
            // 重算」就会漏掉这次重同步，让计数器停留在重启前的旧值直到下一次触发点重算
            // （测试锁定：RepeatedReadyResyncsBecauseTdRestartSkipsOffline）。
            reconcile_stats();
            break;
        }
        case dztrader::AccountState::Offline:
        case dztrader::AccountState::LoggingIn:
            // 契约 account-status：Ready = 在线；Offline/LoggingIn 下线。
            // 补发环只在 Offline 清（契约 td-data-sync §8：「Offline 清环」）——
            // LoggingIn 是登录过程中的过渡态，重连成功后环内容仍可用于补发。
            if (online_date_.erase(account) > 0) {
                if (status.state == dztrader::AccountState::Offline) {
                    recent_.erase(account);
                }
                notifier_.broadcast_data_changed(kTdDataChangedScope);
                SPDLOG_INFO(
                    "td account left online set | account={} state={} online={}", account,
                    status.state == dztrader::AccountState::Offline ? "offline" : "logging_in",
                    online_date_.size());
                // 契约 rest §2.9.5 重算触发点：在线集合变化（含 Offline / LoggingIn 下线）。
                // 无条件不是必需的：账户确实离开了在线集合才有口径变化，重复下线帧无害
                // 但也无需重算（口径未变）。
                reconcile_stats();
            }
            break;
        default:
            break;
    }
}

void TdDomainService::on_order_report(const dztrader::OrderReport& report) {
    const std::string account(report.account_id);
    // 契约 td-data-sync §8：只有在线（Ready）账户的帧转发为 WS 交易事件。
    // 不在线 = 该帧不属于当前列表口径（可能来自尚未 Ready 的重放），丢弃即可——
    // 登录完成后 Ready 会触发前端重拉 REST 基线。
    if (account.empty() || online_date_.find(account) == online_date_.end()) {
        return;
    }
    // 契约 rest §2.9.5 增量来源 + td-data-sync §2 第 4 条：跳过判断只准用**重算查得的 DB
    // seq 水位**（`seq <= watermark` 的帧已由重算纳入；登录「重推最后一条」用原 seq，靠这条
    // 避免重复计数）。注意 apply 不推进 seq 水位——它只由 reconcile_stats() 的全量重算写入。
    // 首见判据在 apply 内部：每账户 `order_id` 单调水位（真新委托才计 total，终态委托的
    // 成交均价刷新帧不会多计，ADR 0050）。
    if (report.seq > stats_.watermark(account)) {
        stats_.apply(account, static_cast<int>(report.status), report.order_id,
                     static_cast<int>(report.volume), static_cast<int>(report.volume_traded));
    }
    const TdOrderRecord record = to_record(report);
    const int decimals = price_decimals_for(record.instrument_id, record.price);
    nlohmann::json row = td_order_row_json(record, decimals);
    // 契约 webui-ws §2.5：payload 即行对象，instance_id 为空（account_id 在 payload 内）。
    ws_.broadcast(kOrderReportEvent, "", row);
    push_recent(account, kOrderReportEvent, std::move(row));
}

void TdDomainService::on_trade_report(const dztrader::TradeReport& report) {
    const std::string account(report.account_id);
    // 契约 td-data-sync §8：只有在线（Ready）账户的帧转发为 WS 交易事件。
    // 不在线 = 该帧不属于当前列表口径（可能来自尚未 Ready 的重放），丢弃即可——
    // 登录完成后 Ready 会触发前端重拉 REST 基线。
    if (account.empty() || online_date_.find(account) == online_date_.end()) {
        return;
    }
    // 成交不计入统计计数器（契约 rest §2.9.5：4 值全部来自**委托**行），因此这里
    // 不碰 stats_；统计只由 ORDER_REPORT 增量与全量重算推进。
    const TdTradeRecord record = to_trade_record(report);
    const int decimals = price_decimals_for(record.instrument_id, record.price);
    nlohmann::json row = td_trade_row_json(record, decimals);
    // 契约 webui-ws §2.5：payload 即行对象，instance_id 为空（account_id 在 payload 内）。
    ws_.broadcast(kTradeReportEvent, "", row);
    // 契约 td-data-sync §8：同一账户环同时容纳委托与成交事件，容量共享。
    push_recent(account, kTradeReportEvent, std::move(row));
}

void TdDomainService::on_position_info(const dztrader::PositionInfo& info) {
    const std::string account(info.account_id);
    // 契约 td-data-sync §8：只有在线（Ready）账户的帧转发为 WS 交易事件。
    // 持仓帧在登录查询阶段产生（Ready 之前）——那些帧不进补发环，前端靠 Ready 后的
    // REST 基线拿到同一批数据；盘中增量帧（Ready 之后）正常转发。
    if (account.empty() || online_date_.find(account) == online_date_.end()) {
        return;
    }
    // 持仓不参与统计计数器（契约 rest §2.9.5：4 值全部来自委托行），因此这里不碰 stats_。
    const TdPositionRecord record = to_position_record(info);
    const int decimals = price_decimals_for(record.instrument_id, td_position_price_hint(record));
    nlohmann::json row = td_position_row_json(record, decimals);
    // 契约 webui-ws §2.5：payload 即行对象，instance_id 为空（account_id 在 payload 内）。
    ws_.broadcast(kPositionInfoEvent, "", row);
    // 契约 td-data-sync §8：同一账户环同时容纳委托/成交/持仓事件，容量共享。
    push_recent(account, kPositionInfoEvent, std::move(row));
}

void TdDomainService::on_trading_account(const dztrader::TradingAccount& account) {
    const std::string account_id(account.account_id);
    // 契约 td-data-sync §8：只有在线（Ready）账户的帧转发为 WS 交易事件。
    // 登录收尾链的资金帧在 Ready 之前产生——那些帧不进补发环，前端靠 Ready 后的
    // REST 基线拿到同一批数据（与持仓同型；资金同样是绝对态）。
    if (account_id.empty() || online_date_.find(account_id) == online_date_.end()) {
        return;
    }
    // 资金不参与统计计数器（契约 rest §2.9.5：4 值全部来自委托行）。
    const TdTradingAccountRecord record = to_trading_account_record(account);
    nlohmann::json row = td_trading_account_row_json(record);
    // 契约 webui-ws §2.5：payload 即行对象，instance_id 为空（account_id 在 payload 内）。
    ws_.broadcast(kTradingAccountEvent, "", row);
    // 契约 td-data-sync §8：同一账户环同时容纳委托/成交/持仓/资金事件，容量共享。
    push_recent(account_id, kTradingAccountEvent, std::move(row));
}

int TdDomainService::price_decimals_for(const std::string& instrument_id, double price) {
    if (instrument_id.empty()) {
        return td_price_decimals(0.0, price);
    }
    auto it = tick_cache_.find(instrument_id);
    if (it == tick_cache_.end()) {
        // 契约 rest §2.9.6：查不到合约 / 库不可用 → 走价格小数位兜底（缓存负结果，
        // 避免每帧都打库）。
        std::optional<double> tick;
        if (market_db_path_) {
            const std::string path = market_db_path_();
            if (!path.empty()) {
                tick = td_query_price_tick(path, /*busy_timeout_ms=*/200, instrument_id);
            }
        }
        it = tick_cache_.emplace(instrument_id, tick).first;
    }
    return td_price_decimals(it->second.value_or(0.0), price);
}

void TdDomainService::push_recent(const std::string& account_id,
                                  const char* type,
                                  nlohmann::json row) {
    auto& ring = recent_[account_id];
    if (ring.size() >= kTdRecentCapacityPerAccount) {
        ring.pop_front();
    }
    ring.push_back({{"type", type}, {"data", std::move(row)}});
}

nlohmann::json TdDomainService::recent_events() const {
    nlohmann::json events = nlohmann::json::array();
    for (const auto& [account_id, ring] : recent_) {
        // 契约 webui-ws §2.5：内容 = **各在线账户**补发环，按入环先后从旧到新；
        // 不同账户之间顺序不承诺。LoggingIn 期间环保留（重连 Ready 后可继续补发），
        // 但该账户不在线集合 → 不进入本次载荷。
        if (online_date_.find(account_id) == online_date_.end()) {
            continue;
        }
        for (const auto& event : ring) {
            events.push_back(event);
        }
    }
    return {{"events", std::move(events)}};
}

std::vector<std::string> TdDomainService::online_accounts() const {
    std::vector<std::string> accounts;
    accounts.reserve(online_date_.size());
    for (const auto& [account_id, date] : online_date_) {
        (void)date;
        accounts.push_back(account_id);  // std::map 已按 account_id 升序
    }
    return accounts;
}

std::optional<int32_t> TdDomainService::current_trading_day_epoch() const {
    std::optional<int32_t> latest;
    for (const auto& [account_id, date] : online_date_) {
        (void)account_id;
        if (!latest.has_value() || date > *latest) {
            latest = date;
        }
    }
    return latest;
}

std::optional<std::string> TdDomainService::current_trading_day() const {
    const std::optional<int32_t> latest = current_trading_day_epoch();
    if (!latest.has_value()) {
        return std::nullopt;
    }
    std::string text = date_text(*latest);
    if (text.empty()) {
        return std::nullopt;
    }
    return text;
}

}  // namespace dztrader::webui
