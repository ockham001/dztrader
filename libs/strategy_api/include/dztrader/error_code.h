/**
 * @file error_code.h
 * @brief 错误码枚举 `ErrorCode`
 *
 * 错误码为负数，0 表示成功。按模块分段：
 *   - 通用 (0 ~ -999)
 *   - 共享内存 (-1001 ~ -1999)
 *   - 策略接口 (-2002 ~ -2999)
 *   - 交易 (-3001 ~ -3999)
 *   - 行情 (-4001 ~ -4999)
 *   - 主进程 (-5001 ~ -5999)
 *   - 数据库 (-6001 ~ -6999)
 *
 * 79 个错误码全部公开（ADR 0101 决策 3）。数值与旧错误码宏逐项相同。
 */
#ifndef DZTRADER_ERROR_CODE_H_
#define DZTRADER_ERROR_CODE_H_

#include <cstdint>

namespace dztrader {

/** @brief 错误码（底层 int32_t；负数，0 表示成功） */
enum class ErrorCode : int32_t {
    /* ── 通用 ── */
    /** @brief 成功 */
    Ok = 0,
    /** @brief 系统内部错误 */
    Internal = -1,
    /** @brief 无效参数 */
    InvalidParam = -2,
    /** @brief 空指针 */
    NullPtr = -3,
    /** @brief 缓冲区太小 */
    BufferTooSmall = -4,
    /** @brief 未找到 */
    NotFound = -5,
    /** @brief 已存在 */
    AlreadyExists = -6,
    /** @brief 权限不足 */
    PermissionDenied = -7,
    /** @brief 超时 */
    Timeout = -8,
    /** @brief 系统错误 */
    System = -9,
    /** @brief 功能未实现（接口保留，当前版本不可用） */
    NotImplemented = -10,

    /* ── 共享内存 ── */
    /** @brief 共享内存创建失败 */
    ShmCreateFailed = -1001,
    /** @brief 共享内存打开失败 */
    ShmOpenFailed = -1002,
    /** @brief 共享内存映射失败 */
    ShmMapFailed = -1003,
    /** @brief 共享内存解映射失败 */
    ShmUnmapFailed = -1004,
    /** @brief 共享内存文件未找到 */
    ShmFileNotFound = -1005,
    /** @brief 共享内存文件太小 */
    ShmFileTooSmall = -1006,
    /** @brief 共享内存对齐错误 */
    ShmAlignError = -1007,
    /** @brief 共享内存写入溢出 */
    ShmWriteOverflow = -1008,
    /** @brief 共享内存读取无效 */
    ShmReadInvalid = -1009,
    /** @brief 共享内存通道已关闭 */
    ShmChannelClosed = -1010,
    /** @brief 共享内存通道已满 */
    ShmChannelFull = -1011,
    /** @brief 共享内存锁获取失败 */
    ShmLockFailed = -1012,
    /** @brief 共享内存锁超时 */
    ShmLockTimeout = -1013,
    /** @brief 共享内存锁被废弃（前持有进程崩溃） */
    ShmLockAbandoned = -1014,
    /** @brief 信号量创建失败 */
    ShmSemCreateFailed = -1015,
    /** @brief 信号量等待失败 */
    ShmSemWaitFailed = -1016,
    /** @brief 信号量通知失败 */
    ShmSemPostFailed = -1017,
    /** @brief 帧无效 */
    ShmFrameInvalid = -1018,
    /** @brief 帧大小不匹配 */
    ShmFrameSizeMismatch = -1019,
    /** @brief 帧版本不匹配 */
    ShmVersionMismatch = -1020,
    /** @brief 共享内存初始化失败 */
    ShmInitFailed = -1021,
    /** @brief 共享内存写入失败 */
    ShmWriteFailed = -1022,
    /** @brief 共享内存空间不足 */
    ShmNoSpace = -1023,
    /** @brief 订阅者操作失败 */
    ShmSubscriberFailed = -1024,
    /** @brief 进程列表已满 */
    ShmProcessListFull = -1025,
    /** @brief 信号量打开失败 */
    ShmSemOpenFailed = -1026,
    /** @brief page 文件删除失败 */
    ShmFileRemoveFailed = -1027,
    /** @brief 订单ID访问失败（非 creator 角色） */
    ShmOrderIdAccessFailed = -1028,

    /* ── 策略接口 ── */
    /** @brief 策略已初始化 */
    StrategyAlreadyInitialized = -2002,
    /** @brief 策略初始化失败 */
    StrategyInitFailed = -2003,
    /** @brief 策略释放失败 */
    StrategyReleaseFailed = -2004,
    /** @brief 策略自通知失败 */
    StrategyNotifyFailed = -2005,
    /** @brief 策略目录未找到 */
    StrategyHomeNotFound = -2006,
    /** @brief 定时器未找到（无效/已触发/内部定时器 ID） */
    TimerNotFound = -2007,

    /* ── 交易 ── */
    /** @brief 下单失败 */
    TradeInsertFailed = -3001,
    /** @brief 撤单失败 */
    TradeCancelFailed = -3002,
    /** @brief 查询失败 */
    TradeQueryFailed = -3003,
    /** @brief 委托被拒 */
    TradeOrderRejected = -3004,
    /** @brief 委托单未找到 */
    TradeOrderNotFound = -3005,
    /** @brief 交易账户未找到 */
    TradeAccountNotFound = -3006,
    /** @brief 交易账户已禁用 */
    TradeAccountDisabled = -3007,
    /** @brief 保证金不足 */
    TradeInsufficientMargin = -3008,
    /** @brief 数量不足 */
    TradeInsufficientVolume = -3009,
    /** @brief 价格无效 */
    TradePriceInvalid = -3010,
    /** @brief 数量无效 */
    TradeVolumeInvalid = -3011,
    /** @brief 持仓无效 */
    TradePositionInvalid = -3012,
    /** @brief 交易网关未连接 */
    TradeGatewayNotConnected = -3013,
    /** @brief 交易网关错误 */
    TradeGatewayError = -3014,
    /** @brief 风控限制 */
    TradeRiskLimit = -3015,

    /* ── 行情 ── */
    /** @brief 订阅失败 */
    MdSubscribeFailed = -4001,
    /** @brief 退订失败 */
    MdUnsubscribeFailed = -4002,
    /** @brief 查询失败 */
    MdQueryFailed = -4003,
    /** @brief 合约未找到 */
    MdInstrumentNotFound = -4004,
    /** @brief 行情网关未连接 */
    MdGatewayNotConnected = -4005,
    /** @brief 行情网关错误 */
    MdGatewayError = -4006,
    /** @brief 无数据 */
    MdNoData = -4007,
    /** @brief 未配置行情源（DZTRADER_MD_SOURCE 缺失或为空） */
    MdSourceNotConfigured = -4008,

    /* ── Master ── */
    /** @brief Master 实例锁失败 */
    MasterLockFailed = -5001,
    /** @brief Master 实例已在运行 */
    MasterAlreadyRunning = -5002,
    /** @brief Master 数据库操作失败 */
    MasterDbFailed = -5003,

    /* ── 数据库 ── */
    /** @brief 打开/连接数据库失败 */
    DbOpenFailed = -6001,
    /** @brief 会话/连接已关闭 */
    DbClosed = -6002,
    /** @brief 查询执行失败 (find/aggregate) */
    DbQueryFailed = -6003,
    /** @brief 写入执行失败 (upsert/remove) */
    DbWriteFailed = -6004,
    /** @brief schema 迁移失败 */
    DbMigrateFailed = -6005,
    /** @brief backend 名未注册 */
    DbUnsupportedBackend = -6006,
    /** @brief 能力不满足 (如无快照) */
    DbUnsupportedCapability = -6007,
    /** @brief 事务状态非法/提交失败 */
    DbTransactionFailed = -6008,
};

}  // namespace dztrader

#endif /* DZTRADER_ERROR_CODE_H_ */
