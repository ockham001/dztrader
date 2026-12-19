#ifndef DZTRADER_CTP_TD_PERSIST_COORDINATOR_H_
#define DZTRADER_CTP_TD_PERSIST_COORDINATOR_H_

// PersistCoordinator: 账户会话的持久化编排职责（#975 / ADR 0089 决策 1/2/3）。
//
// 职责:
// - 两个 PersistWriter 的写入路由（交易库六张账户表 / 行情库合约字典；写种类与库归属一一对应）
// - 登录收尾 flush 屏障（两个写入者并行等待，总超时放行 Ready，超时降级通知沿用既有出口）
// - 合约装载批量缓冲与分批 flush（#624 / ADR 0071 决策 5）
// - 登录日装载的读取与只读连接提供（契约 td-data-sync §3 / ADR 0045 决策 5）
//
// 外部注入的写入者对象仍由外部拥有（多账户共享），本组件只持有其引用（PersistWriters）；
// 不持有 AccountSession 回指、无虚接口、无事件总线、无新增每事件 std::function。
// 登录日装载的业务基准（重放过滤、订单映射、成交均价、seq 播种）仍由组合根 / 领域组件应用，
// 不在本组件内编码领域语义。

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <SQLiteCpp/Database.h>

#include <dztrader/marketstore/instruments.h>  // marketstore::InstrumentRecord（合约持久化缓冲）
#include <dztrader/struct.h>                   // DzPositionInfo / DzTradingAccount

#include "td/td_day_load.h"        // DayLoadData / load_trading_day / format_day_text
#include "td/td_login_finalize.h"  // FlushBarrierResult / run_flush_barrier
#include "td/td_notify_types.h"    // TdNotifyFn（进程内唯一通知类型）
#include "td/td_persist_records.h"  // OrderRecord / TradeRecord / SettlementStatementRecord / TransferSerialRecord
#include "td/td_persist_writer.h"  // PersistWriters / PersistTask

namespace dztrader::ctp {

/// 账户会话的持久化编排组件（普通具体类；无虚接口、无 AccountSession 回指、无事件总线）。
class PersistCoordinator {
public:
    /// 组合根注入的跨域依赖（ADR 0089 决策 3：引用/指针；写入者对象外部拥有、生命周期不变）。
    struct Dependencies {
        const std::string& account_id;  ///< 日志维度（写入路由 / 装载读取的日志用）
        const int32_t& trading_day;     ///< 会话交易日（登录日装载过滤值 / 快照行 trading_day）
        PersistWriters writers;         ///< 两个外部写入者（交易 / 行情）；所有权不变
        const TdNotifyFn& notify;       ///< 既有通知缝（flush 屏障超时；空 = 仅日志）
    };

    /// 登录日装载的读取结果：只读连接读到的库事实 + 当日文本（组合根成功日志沿用同一日文本）。
    struct DayLoadRead {
        DayLoadData data;
        std::string day_text;
    };

    explicit PersistCoordinator(Dependencies deps);

    // === 写入路由（两个写入者；每笔数据只进归属它的库） ===
    /// 持久化 OrderRecord (enqueue 到 PersistWriter, 含 CTP 扩展字段) → 交易写入者。
    void persist_order(const OrderRecord& r);

    /// 持久化 TradeRecord → 交易写入者。
    void persist_trade(const TradeRecord& r);

    /// 持久化持仓单行（盘中有变化时的绝对态 upsert）→ 交易写入者。
    void persist_position(const DzPositionInfo& pos);

    /// 持仓整组重灌（单事务清该账户当日持仓行 + upsert 本组；ADR 0045）→ 交易写入者。
    void persist_position_rebuild(std::vector<DzPositionInfo> positions);

    /// 持久化资金行（单行绝对态 upsert）→ 交易写入者。
    void persist_trading_account(const DzTradingAccount& acct);

    /// 结算单归档（同账户同日覆盖原文；PK account_id + date）→ 交易写入者。
    void persist_settlement_statement(SettlementStatementRecord rec);

    /// 转账流水逐行 upsert（UNIQUE account_id + date + serial_key）→ 交易写入者。
    void persist_transfer_serial(const TransferSerialRecord& rec);

    // === 合约装载批量缓冲（#624 / ADR 0071 决策 5） ===
    /// 待写缓冲的**内存上限**（#624 / ADR 0071 决策 5）：10 万行，约 20MB。
    ///
    /// 达到上限时 `on_rsp_qry_instrument` 当场把已攒的行作为一个事务入队并清空缓冲，再继续
    /// 攒下一批——**不是**无限增长。正常路径（国内最多约 3 万行）永不触发；设置它的理由是
    /// 「异常大的响应不能把内存吃光」，触发时说明柜台返回量远超预期，值得一条 WARN。
    ///
    /// 成员 `instrument_persist_batch_max_` 的 NSDMI 直接引用它，避免「常量 10 万 / 成员初值
    /// 8 万」这类两处定义漂移。用例不直接喂满这个量级（10 万次完整回调太慢），而是经
    /// `set_instrument_persist_batch_max_for_test` 缩小上限来覆盖多轮 flush。
    static constexpr size_t kInstrumentPersistBatchMax = 100000;

    /// 追加一条待写合约行（写入 `updated_at` 时刻）并检查内存上限。
    ///
    /// 只有组合根判定 `sync_instruments_ == true` 时才调用本函数（默认 false 时不攒行，避免
    /// 多账户共享行情写入者时同一行被写 N 遍）。达到上限就记 WARN 并把当前批一次性入队；
    /// 阈值走成员而非常量：测试夹具可缩小它来廉价覆盖多轮 flush（生产恒为默认值）。
    void buffer_instrument(marketstore::InstrumentRecord rec);

    /// 把待写合约缓冲**一次性**入队并清空（#624 / ADR 0071 决策 5）。
    ///
    /// 三个调用点共用（缓冲满 / `is_last` 收口 / 失败路径收口）：手写多遍必然漂移，而漏掉
    /// 失败路径那处会让「柜台中途报错时已攒的有效数据行」静默丢失。
    ///
    /// 缓冲为空时 no-op（不产生空事务、不刷日志）。`sync_instruments_ == false` 时缓冲本就
    /// 恒空，因此两个开关不会打架——判据只用「缓冲是否为空」，不再重复判开关（两处判据
    /// 迟早分叉）。
    void flush_instrument_persist_buffer();

    /// 清空待写合约缓冲（#624 / ADR 0071 决策 5）。
    ///
    /// `generation_` 变化（断连重连）时调用：上一轮的合约行属于**旧会话**，重连后会重新
    /// 全量查询，把陈旧数据落库只会污染 `updated_at` 并可能与新数据交错。
    void clear_instrument_persist_buffer() noexcept;

    /// 待写缓冲上限（生产恒为 {@link kInstrumentPersistBatchMax}；测试夹具可缩小）。
    void set_instrument_persist_batch_max(size_t max) noexcept {
        instrument_persist_batch_max_ = max;
    }

    /// 当前待写合约缓冲的行数（测试夹具可观察攒批时机）。
    [[nodiscard]] size_t instrument_persist_buffer_size() const noexcept {
        return instrument_persist_buffer_.size();
    }

    // === 登录日装载的读取与只读连接提供（契约 td-data-sync §3 / ADR 0045 决策 5） ===
    /// 注入独立只读连接提供器 (TdApi 注入, 供登录日装载用; 可空).
    /// 返回 nullptr 表示库不可用, 登录日装载失败按登录失败路径处理 (ADR 0045).
    void set_read_db_provider(std::function<SQLite::Database*()> provider);

    /// 读取当前交易日的订单最新态与成交去重键（只读连接 + `load_trading_day`）。
    ///
    /// 契约 td-data-sync §3 / ADR 0045 决策 5: 每次登录成功 (含盘中重连) 后、
    /// 处理首条重放回报前调用；历史只在库中 (不做增量水位装载, 删除全史预扫).
    /// 只读连接缺失 / 返回 nullptr / 查询抛异常时记原有日志并返回 nullopt（调用方按登录失败
    /// 路径处理）。返回结果只含库事实，seq 播种 / 重放过滤 / 订单映射 / 成交均价等业务基准
    /// 由组合根应用（不把领域语义塞进持久化组件）。
    [[nodiscard]] std::optional<DayLoadRead> read_day_load();

    // === 登录 flush 屏障（#643 / ADR 0073 决策 6 / ADR 0042 §5） ===
    /// 登录 flush 屏障的「两个写入者」等待（#643 / ADR 0073 决策 6）：先各自入队哨兵，
    /// 再并行等待两者排空（总超时 timeout，不因串行翻倍）。返回 true = 两个库的此前任务
    /// 都已提交。
    [[nodiscard]] bool wait_persist_flush_both(std::chrono::milliseconds timeout);

    /// 登录收尾 flush 屏障（#643 / ADR 0073 决策 6 / ADR 0042 §5）：等待两个写入者排空，
    /// 总超时 timeout；超时由 `run_flush_barrier` 记 ERROR 日志 + 发降级通知并返回 TimedOut，
    /// 调用方照常推进 Ready（持久化降级不得阻塞交易）。
    [[nodiscard]] FlushBarrierResult run_login_flush_barrier(std::chrono::milliseconds timeout);

private:
    const std::string& account_id_;
    const int32_t& trading_day_;
    PersistWriters writers_;
    const TdNotifyFn& notify_;

    /// 本轮合约装载的待写缓冲（#624 / ADR 0071 决策 5）。
    ///
    /// 只有 `sync_instruments_ == true` 时才往里攒。数据行到达时只做内存 map 填充 + 攒这条
    /// 缓冲，`is_last` 时**一次性**入队整批（`Kind::InstrumentBatch`）——替代此前逐行
    /// `enqueue`。这是「107s → 0.4s」的全部来源：逐行入队时消费者比生产者快，批次永远只有
    /// 约 10 行，`synchronous=FULL` 下每批一次 fsync（29811 行 ≈ 2981 次 fsync ≈ 107s）；
    /// 攒成一批后同一份数据只提交一次事务、一次 fsync。
    ///
    /// **上限**见 {@link kInstrumentPersistBatchMax}：超限就分批 flush，正常路径（国内最多
    /// 3 万行）永不触发。
    std::vector<marketstore::InstrumentRecord> instrument_persist_buffer_;
    /// 待写缓冲上限（生产恒为 {@link kInstrumentPersistBatchMax}；测试夹具可缩小）。
    size_t instrument_persist_batch_max_ = kInstrumentPersistBatchMax;
    /// 独立只读连接提供器 (TdApi 注入; 登录日装载用, 可空则装载失败).
    std::function<SQLite::Database*()> read_db_provider_;
};

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_TD_PERSIST_COORDINATOR_H_
