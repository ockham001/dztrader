/**
 * @file structs.h
 * @brief 共享内存结构体、帧格式结构体
 *
 * 所有 shm/帧结构体用普通 `struct alignas(8)` 声明并紧跟 `DZ_ASSERT_SHM_LAYOUT`
 * （布局契约：无隐式 padding、8 字节对齐、大小为 8 的倍数、trivially copyable、
 * standard layout；见 types.h 的宏定义与说明）。
 *
 * 结构体保持纯数据（无成员函数）；字符串 ID 字段保持 `char[N]` 别名（types.h）；
 * 日期/时间字段是 `dztrader::Date` / `dztrader::Time`（各 4 字节、4 对齐，
 * 与旧 `int32_t` 逐位兼容，ADR 0101 决策 9）。
 * 字段顺序、名字与字节偏移是冻结契约（ADR 0003 / ADR 0101）。
 */
#ifndef DZTRADER_STRUCTS_H_
#define DZTRADER_STRUCTS_H_

#include <dztrader/date_time/date.h>
#include <dztrader/date_time/time.h>
#include <dztrader/types.h>

namespace dztrader {

/* ==========================================================
 *  共享内存结构体
 * ========================================================== */

/** @brief Tick 行情 */
DZ_ASSERT_SHM_LAYOUT(Tick, {
    InstrumentId instrument_id;  ///< 合约代码
    Date date;                   ///< 交易日（距纪元天数）
    Time time;                   ///< 时间（距午夜秒数）
    double last_price;           ///< 最新价
    Volume volume;               ///< 成交总量
    Subseconds subseconds;       ///< 微秒部分 (0-999999)
    LargeVolume open_interest;   ///< 持仓量
    double turnover;             ///< 成交总金额
    double pre_close_price;      ///< 昨收盘价
    double open_price;           ///< 开盘价
    double highest_price;        ///< 最高价
    double lowest_price;         ///< 最低价
    double upper_limit_price;    ///< 涨停价
    double lower_limit_price;    ///< 跌停价
    double bid_price[5];         ///< 买价 1-5
    double ask_price[5];         ///< 卖价 1-5
    Volume bid_volume[5];        ///< 买量 1-5
    Volume ask_volume[5];        ///< 卖量 1-5
});

/** @brief 委托回报 */
DZ_ASSERT_SHM_LAYOUT(OrderReport, {
    OrderId order_id;                ///< 委托单ID
    StrategyId strategy_id;          ///< 策略ID
    InstrumentId instrument_id;      ///< 合约代码
    Direction direction;             ///< 买卖方向
    PriceType price_type;            ///< 价格类型
    PositionEffect position_effect;  ///< 持仓影响
    OrderStatus status;              ///< 委托单状态
    char reserved[4];
    double price;            ///< 委托价格
    double avg_price;        ///< 成交均价（Σ价×量/Σ量; 无成交为 0, JSON 序列化为 null）
    Volume volume;           ///< 委托数量
    Volume volume_traded;    ///< 已成交数量
    Date date;               ///< 交易日（距纪元天数）
    Time time;               ///< 时间（距午夜秒数）
    AccountId account_id;    ///< 账户ID
    ExchangeId exchange_id;  ///< 交易所ID
    OrderRemark remark;      ///< 委托单备注
    uint64_t seq;            ///< 账户级状态变更序号（账户内全类型共享、跨日累积单调）
});

/** @brief 成交回报 */
DZ_ASSERT_SHM_LAYOUT(TradeReport, {
    OrderId order_id;                ///< 关联委托单 ID
    StrategyId strategy_id;          ///< 策略ID
    InstrumentId instrument_id;      ///< 合约代码
    double price;                    ///< 成交价
    Volume volume;                   ///< 成交量
    Direction direction;             ///< 买卖方向
    PositionEffect position_effect;  ///< 开平仓
    char reserved[2];
    Date date;               ///< 交易日（距纪元天数）
    Time time;               ///< 时间（距午夜秒数）
    AccountId account_id;    ///< 账户ID
    ExchangeId exchange_id;  ///< 交易所ID
    TradeId trade_id;        ///< 成交ID
    uint64_t seq;            ///< 账户级状态变更序号（账户内全类型共享、跨日累积单调）
});

/** @brief 持仓信息 */
DZ_ASSERT_SHM_LAYOUT(PositionInfo, {
    InstrumentId instrument_id;  ///< 合约代码
    ExchangeId exchange_id;      ///< 交易所ID
    AccountId account_id;        ///< 账户标识
    LargeVolume volume;          ///< 总持仓
    LargeVolume frozen_volume;   ///< 冻结量
    double price;                ///< 持仓均价
    double open_price;           ///< 开仓均价
    LargeVolume yd_volume;       ///< 昨仓
    LargeVolume today_volume;    ///< 今仓
    Date date;                   ///< 交易日（距纪元天数）
    Direction direction;         ///< 持仓方向
    char reserved[3];
    uint64_t seq;  ///< 账户级状态变更序号（账户内全类型共享、跨日累积单调）
});

/** @brief 交易账户资金 */
DZ_ASSERT_SHM_LAYOUT(TradingAccount, {
    AccountId account_id;   ///< 账户标识
    double balance;         ///< 权益
    double available;       ///< 可用资金
    double frozen;          ///< 冻结资金
    double commission;      ///< 手续费
    double margin;          ///< 保证金占用
    double withdraw_quota;  ///< 可取资金
    double deposit;         ///< 入金金额
    double withdraw;        ///< 出金金额
    Date date;              ///< 交易日（距纪元天数）
    char reserved[4];
    uint64_t seq;  ///< 账户级状态变更序号（账户内全类型共享、跨日累积单调）
});

/* ==========================================================
 *  帧格式结构体
 *
 *  命名约定: 扩展头按携带的标识字段命名 (Inst/无),
 *  描述的是帧布局, 与 shm 唤醒机制无关 —— shm 写入任何帧
 *  都唤醒全部等待进程, 接收方按 frame_type / instance_id
 *  自行过滤是否处理。
 * ========================================================== */

/** @brief 帧固定头部，所有帧类型共用 */
DZ_ASSERT_SHM_LAYOUT(FrameHeader, {
    uint32_t frame_size;   ///< 整帧大小（含头部 + payload），8 的倍数
    FrameType frame_type;  ///< 帧类型，决定 payload 数据结构
    char reserved[2];
});

/** @brief 扩展帧头部（含 instance_id），仅变长帧使用，紧跟 FrameHeader */
DZ_ASSERT_SHM_LAYOUT(ExtInstFrameHeader, {
    InstanceId instance_id;  ///< 实例id (target 或 source)
    uint32_t data_size;      ///< payload 实际字节数（不含头部）
    char reserved[4];
});

/** @brief 扩展帧头部（无 instance_id, 8B），仅变长帧使用，紧跟 FrameHeader */
DZ_ASSERT_SHM_LAYOUT(ExtFrameHeader, {
    uint32_t data_size;  ///< payload 实际字节数（不含头部）
    char reserved[4];
});

// 注: ExtFrameHeader 在 2026-07-30 前指 72B 含 instance_id 的头 (现 ExtInstFrameHeader);
// 不设同名兼容别名, 让引用旧布局的代码编译报错, 而非静默拿到错误布局

/** @brief SHM 预加载参数, 平台预加载通知帧的 payload (帧类型见 core_data_type.h) */
DZ_ASSERT_SHM_LAYOUT(ShmPreload, {
    uint64_t bytes;     ///< 预加载字节数
    uint32_t pages;     ///< 预加载页数
    uint32_t reserved;  ///< 保留字段
});

/** @brief 策略调度触发通知 (某次 dz_schedule_* 到期), FRAME_SCHEDULE 的 payload
 *  仅 SDK 本地合成 (不写共享内存), 指针有效期至下一次 dz_next_event/dz_release */
DZ_ASSERT_SHM_LAYOUT(ScheduleEvent, {
    TimerId timer_id;  ///< 触发定时器的稳定 ID (与 dz_schedule_* 返回值一致)
});

/** @brief 账户登录状态推送 payload (FRAME_ACCOUNT_STATUS, basic 广播帧,
 *  身份在 payload account_id + gateway_name, 无扩展头, 契约 account-status) */
DZ_ASSERT_SHM_LAYOUT(AccountStatus, {
    AccountId account_id;     ///< 账户标识
    InstanceId gateway_name;  ///< 报告该状态的网关进程名; 空串 = 平台(master)生成帧 (ADR 0058)
    Date date;                ///< 交易日（距纪元天数; Offline 时为 0）
    AccountState state;       ///< 三态 (AccountState)
    char reserved[3];
});

// 注: UI 协议帧（TRANSFER_* / PASSWORD_UPDATE_* / RISK_REJECT）的 payload 已由二进制
// 结构体迁移为 JSON，类型真相源改为 libs/platform/include/dztrader/platform/
// {td_account_ops.h, risk_reject.h}（ADR 0009），原固定结构定义已删除。

}  // namespace dztrader

#endif /* DZTRADER_STRUCTS_H_ */
