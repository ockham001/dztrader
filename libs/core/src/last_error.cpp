/**
 * @file last_error.cpp
 * @brief 线程局部错误存储实现
 */

#include <dztrader/core/last_error.h>

namespace dztrader {

thread_local dztrader::ErrorCode LastError::code_{dztrader::ErrorCode::Ok};
thread_local std::array<char, 2048> LastError::msg_ = {};

const char* LastError::str(dztrader::ErrorCode code) noexcept {
    switch (code) {
        /* ── 通用 ── */
        case dztrader::ErrorCode::Ok:
            return "ok";
        case dztrader::ErrorCode::Internal:
            return "internal error";
        case dztrader::ErrorCode::InvalidParam:
            return "invalid param";
        case dztrader::ErrorCode::NullPtr:
            return "null pointer";
        case dztrader::ErrorCode::BufferTooSmall:
            return "buffer too small";
        case dztrader::ErrorCode::NotFound:
            return "not found";
        case dztrader::ErrorCode::AlreadyExists:
            return "already exists";
        case dztrader::ErrorCode::PermissionDenied:
            return "permission denied";
        case dztrader::ErrorCode::Timeout:
            return "timeout";
        case dztrader::ErrorCode::System:
            return "system error";
        case dztrader::ErrorCode::NotImplemented:
            return "not implemented";
        /* ── 共享内存 ── */
        case dztrader::ErrorCode::ShmCreateFailed:
            return "shm create failed";
        case dztrader::ErrorCode::ShmOpenFailed:
            return "shm open failed";
        case dztrader::ErrorCode::ShmMapFailed:
            return "shm map failed";
        case dztrader::ErrorCode::ShmUnmapFailed:
            return "shm unmap failed";
        case dztrader::ErrorCode::ShmFileNotFound:
            return "shm file not found";
        case dztrader::ErrorCode::ShmFileTooSmall:
            return "shm file too small";
        case dztrader::ErrorCode::ShmAlignError:
            return "shm align error";
        case dztrader::ErrorCode::ShmWriteOverflow:
            return "shm write overflow";
        case dztrader::ErrorCode::ShmReadInvalid:
            return "shm read invalid";
        case dztrader::ErrorCode::ShmChannelClosed:
            return "shm channel closed";
        case dztrader::ErrorCode::ShmChannelFull:
            return "shm channel full";
        case dztrader::ErrorCode::ShmLockFailed:
            return "shm lock failed";
        case dztrader::ErrorCode::ShmLockTimeout:
            return "shm lock timeout";
        case dztrader::ErrorCode::ShmLockAbandoned:
            return "shm lock abandoned";
        case dztrader::ErrorCode::ShmSemCreateFailed:
            return "sem create failed";
        case dztrader::ErrorCode::ShmSemWaitFailed:
            return "sem wait failed";
        case dztrader::ErrorCode::ShmSemPostFailed:
            return "sem post failed";
        case dztrader::ErrorCode::ShmFrameInvalid:
            return "frame invalid";
        case dztrader::ErrorCode::ShmFrameSizeMismatch:
            return "frame size mismatch";
        case dztrader::ErrorCode::ShmVersionMismatch:
            return "shm version mismatch";
        case dztrader::ErrorCode::ShmInitFailed:
            return "shm init failed";
        case dztrader::ErrorCode::ShmWriteFailed:
            return "shm write failed";
        case dztrader::ErrorCode::ShmNoSpace:
            return "shm no space";
        case dztrader::ErrorCode::ShmSubscriberFailed:
            return "shm subscriber failed";
        case dztrader::ErrorCode::ShmProcessListFull:
            return "shm process list full";
        case dztrader::ErrorCode::ShmSemOpenFailed:
            return "sem open failed";
        case dztrader::ErrorCode::ShmFileRemoveFailed:
            return "shm file remove failed";
        case dztrader::ErrorCode::ShmOrderIdAccessFailed:
            return "order id access failed";
        /* ── 策略接口 ── */
        case dztrader::ErrorCode::StrategyAlreadyInitialized:
            return "strategy already initialized";
        case dztrader::ErrorCode::StrategyInitFailed:
            return "strategy init failed";
        case dztrader::ErrorCode::StrategyReleaseFailed:
            return "strategy release failed";
        case dztrader::ErrorCode::StrategyNotifyFailed:
            return "strategy notify failed";
        case dztrader::ErrorCode::StrategyHomeNotFound:
            return "strategy home not found";
        case dztrader::ErrorCode::TimerNotFound:
            return "timer not found";
        /* ── 交易 ── */
        case dztrader::ErrorCode::TradeInsertFailed:
            return "trade insert failed";
        case dztrader::ErrorCode::TradeCancelFailed:
            return "trade cancel failed";
        case dztrader::ErrorCode::TradeQueryFailed:
            return "trade query failed";
        case dztrader::ErrorCode::TradeOrderRejected:
            return "order rejected";
        case dztrader::ErrorCode::TradeOrderNotFound:
            return "order not found";
        case dztrader::ErrorCode::TradeAccountNotFound:
            return "account not found";
        case dztrader::ErrorCode::TradeAccountDisabled:
            return "account disabled";
        case dztrader::ErrorCode::TradeInsufficientMargin:
            return "insufficient margin";
        case dztrader::ErrorCode::TradeInsufficientVolume:
            return "insufficient volume";
        case dztrader::ErrorCode::TradePriceInvalid:
            return "price invalid";
        case dztrader::ErrorCode::TradeVolumeInvalid:
            return "volume invalid";
        case dztrader::ErrorCode::TradePositionInvalid:
            return "position invalid";
        case dztrader::ErrorCode::TradeGatewayNotConnected:
            return "gateway not connected";
        case dztrader::ErrorCode::TradeGatewayError:
            return "gateway error";
        case dztrader::ErrorCode::TradeRiskLimit:
            return "risk limit";
        /* ── 行情 ── */
        case dztrader::ErrorCode::MdSubscribeFailed:
            return "subscribe failed";
        case dztrader::ErrorCode::MdUnsubscribeFailed:
            return "unsubscribe failed";
        case dztrader::ErrorCode::MdQueryFailed:
            return "md query failed";
        case dztrader::ErrorCode::MdInstrumentNotFound:
            return "instrument not found";
        case dztrader::ErrorCode::MdGatewayNotConnected:
            return "md gateway not connected";
        case dztrader::ErrorCode::MdGatewayError:
            return "md gateway error";
        case dztrader::ErrorCode::MdNoData:
            return "no data";
        case dztrader::ErrorCode::MdSourceNotConfigured:
            return "md source not configured";
        /* ── Master ── */
        case dztrader::ErrorCode::MasterLockFailed:
            return "master lock failed";
        case dztrader::ErrorCode::MasterAlreadyRunning:
            return "master already running";
        case dztrader::ErrorCode::MasterDbFailed:
            return "master db failed";
        /* ── 数据库 ── */
        case dztrader::ErrorCode::DbOpenFailed:
            return "db open failed";
        case dztrader::ErrorCode::DbClosed:
            return "db closed";
        case dztrader::ErrorCode::DbQueryFailed:
            return "db query failed";
        case dztrader::ErrorCode::DbWriteFailed:
            return "db write failed";
        case dztrader::ErrorCode::DbMigrateFailed:
            return "db migrate failed";
        case dztrader::ErrorCode::DbUnsupportedBackend:
            return "db unsupported backend";
        case dztrader::ErrorCode::DbUnsupportedCapability:
            return "db unsupported capability";
        case dztrader::ErrorCode::DbTransactionFailed:
            return "db transaction failed";
        default:
            return "unknown error";
    }
}

}  // namespace dztrader
