#include "td/td_persist_coordinator.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

namespace dztrader::ctp {

namespace {

/// epoch 毫秒 (合约记录 updated_at 推进用).
int64_t epoch_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

}  // namespace

PersistCoordinator::PersistCoordinator(Dependencies deps)
    : account_id_(deps.account_id),
      trading_day_(deps.trading_day),
      writers_(deps.writers),
      notify_(deps.notify) {}

void PersistCoordinator::persist_order(const OrderRecord& r) {
    writers_.trade.enqueue(PersistTask{PersistTask::Kind::Order, r});
}

void PersistCoordinator::persist_trade(const TradeRecord& r) {
    writers_.trade.enqueue(PersistTask{PersistTask::Kind::Trade, r});
}

void PersistCoordinator::persist_position(const dztrader::PositionInfo& pos) {
    writers_.trade.enqueue(PersistTask{.kind = PersistTask::Kind::Position,
                                       .data = std::vector<dztrader::PositionInfo>{pos},
                                       .account_id = account_id_,
                                       .trading_day = trading_day_});
}

void PersistCoordinator::persist_position_rebuild(std::vector<dztrader::PositionInfo> positions) {
    writers_.trade.enqueue(PersistTask{.kind = PersistTask::Kind::PositionRebuild,
                                       .data = std::move(positions),
                                       .account_id = account_id_,
                                       .trading_day = trading_day_});
}

void PersistCoordinator::persist_trading_account(const dztrader::TradingAccount& acct) {
    writers_.trade.enqueue(PersistTask{.kind = PersistTask::Kind::TradingAccount,
                                       .data = acct,
                                       .account_id = account_id_,
                                       .trading_day = trading_day_});
}

void PersistCoordinator::persist_settlement_statement(SettlementStatementRecord rec) {
    writers_.trade.enqueue(PersistTask{.kind = PersistTask::Kind::SettlementStatement,
                                       .data = std::move(rec),
                                       .account_id = account_id_});
}

void PersistCoordinator::persist_transfer_serial(const TransferSerialRecord& rec) {
    writers_.trade.enqueue(PersistTask{
        .kind = PersistTask::Kind::TransferSerial, .data = rec, .account_id = account_id_});
}

void PersistCoordinator::buffer_instrument(marketstore::InstrumentRecord rec) {
    rec.updated_at = epoch_ms();
    instrument_persist_buffer_.push_back(std::move(rec));
    // 内存上限（约 20MB / 10 万行）：超限分批 flush，不无限增长。正常路径
    // （国内最多 3 万行）永不触发；触发了说明柜台返回量远超预期，留一条 WARN。
    // 阈值走成员而非常量：测试夹具可缩小它来廉价覆盖多轮 flush
    // （`set_instrument_persist_batch_max_for_test`），生产恒为默认值。
    if (instrument_persist_buffer_.size() >= instrument_persist_batch_max_) {
        SPDLOG_WARN(
            "td instrument persist buffer full, flushing partial batch | account={} rows={}",
            account_id_, instrument_persist_buffer_.size());
        flush_instrument_persist_buffer();
    }
}

void PersistCoordinator::flush_instrument_persist_buffer() {
    if (instrument_persist_buffer_.empty()) {
        return;  // 空缓冲 no-op: 不产生空事务、不刷日志、不碰队列
    }
    // 整批一次性入队（#624 / ADR 0071 决策 5）。**这里必须 move 走缓冲**：`Kind::InstrumentBatch`
    // 的 data 是值语义的 vector，Writer 线程消费的是这一份副本；不搬空缓冲会让下一行数据
    // 追加到已入队的同一批里（而那一批已经离开了本线程）。
    // 计数在 move 之后取（size() 变成 0），因此先存下再入队。
    const size_t rows = instrument_persist_buffer_.size();
    writers_.market.enqueue(PersistTask{.kind = PersistTask::Kind::InstrumentBatch,
                                        .data = std::move(instrument_persist_buffer_)});
    // move 后源 vector 处于有效但未指定状态，必须显式清空才能安全复用（等价于又重新回到
    // 「空」的起点；标准只保证 valid，不保证 empty）。
    instrument_persist_buffer_.clear();
    SPDLOG_INFO("td instruments batch enqueued | account={} rows={}", account_id_, rows);
}

void PersistCoordinator::clear_instrument_persist_buffer() noexcept {
    instrument_persist_buffer_.clear();
}

void PersistCoordinator::set_read_db_provider(std::function<SQLite::Database*()> provider) {
    read_db_provider_ = std::move(provider);
}

std::optional<PersistCoordinator::DayLoadRead> PersistCoordinator::read_day_load() {
    // 契约 td-data-sync §3 / ADR 0045 决策 5: 每次登录成功 (含盘中重连) 后、
    // 处理首条重放回报前, 从交易库装载**当前交易日**的订单最新态与成交去重键.
    // 历史只在库中 (不做增量水位装载, 删除全史预扫).
    if (!read_db_provider_) {
        SPDLOG_ERROR("td login day load failed | account={} error=db_provider_missing",
                     account_id_);
        return std::nullopt;
    }
    SQLite::Database* db = read_db_provider_();
    if (db == nullptr) {
        SPDLOG_ERROR("td login day load failed | account={} error=db_unavailable", account_id_);
        return std::nullopt;
    }
    if (trading_day_ <= 0) {
        // #404 后不可达: 唯一调用点 (on_rsp_user_login) 已由 trading_day_usable 保证 > 0.
        // 保留作防御 (本函数是被独立测试覆盖的装载入口, 不与该守卫耦合).
        SPDLOG_WARN("td login day load degraded, trading day unknown | account={}", account_id_);
    }
    DayLoadRead read;
    read.day_text = format_day_text(trading_day_);
    try {
        read.data = load_trading_day(*db, account_id_, read.day_text);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("td login day load failed | account={} error=\"{}\"", account_id_, e.what());
        return std::nullopt;
    }
    return read;
}

bool PersistCoordinator::wait_persist_flush_both(std::chrono::milliseconds timeout) {
    // 每个等待各自「入队自己的哨兵 + 等它被消费」：FIFO 保证返回时该库此前任务均已提交。
    // 两个等待由 run_flush_barrier_pair 并发调度（一个在调用线程、一个在 async 线程）——
    // 它们只碰各自的 PersistWriter（内部有锁），不共享会话状态，因此并发安全。
    // 串行最坏 2×timeout（ADR 0073 决策 6）。
    const FlushWaitFn wait_trade = [this](std::chrono::milliseconds wait_timeout) {
        const uint64_t token = writers_.trade.enqueue_flush_signal();
        return writers_.trade.wait_flush(token, wait_timeout);
    };
    const FlushWaitFn wait_market = [this](std::chrono::milliseconds wait_timeout) {
        const uint64_t token = writers_.market.enqueue_flush_signal();
        return writers_.market.wait_flush(token, wait_timeout);
    };
    try {
        return run_flush_barrier_pair(wait_trade, wait_market, timeout);
    } catch (const std::exception& e) {
        // 极端情况（线程创建失败等）：退化为串行等待。语义不变（仍是「两个库都排空」），
        // 只是最坏耗时回到 2×timeout——登录收尾不得因调度资源问题漏等行情库。
        SPDLOG_ERROR(
            "persist flush pair dispatch failed, falling back to serial | account={} "
            "error=\"{}\"",
            account_id_, e.what());
        // 两个等待都**必须执行**（不能用 && 短路）：交易库超时也要把行情库的哨兵入队并等
        // 到它自己的结果，否则行情库在本次登录里根本没有屏障。
        const bool trade_ok = wait_trade(timeout);
        const bool market_ok = wait_market(timeout);
        return trade_ok && market_ok;
    }
}

FlushBarrierResult PersistCoordinator::run_login_flush_barrier(std::chrono::milliseconds timeout) {
    return run_flush_barrier(
        [this](std::chrono::milliseconds wait_timeout) {
            return wait_persist_flush_both(wait_timeout);
        },
        timeout, notify_, account_id_);
}

}  // namespace dztrader::ctp
