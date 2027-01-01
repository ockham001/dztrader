#include <dztrader/core/exception.h>
#include <dztrader/core/last_error.h>

#include <cstring>
#include <iterator>
#include <string>
#include <thread>
#include <atomic>

#include <gtest/gtest.h>

using dztrader::Exception;
using dztrader::LastError;

// ── LastError 基本操作 ──

TEST(LastError, InitialStateIsOk) {
    LastError::clear();
    EXPECT_EQ(LastError::code(), dztrader::ErrorCode::Ok);
    EXPECT_STREQ(LastError::msg(), "");
}

TEST(LastError, SetWithNoArgs) {
    LastError::set(dztrader::ErrorCode::Internal, "something failed");
    EXPECT_EQ(LastError::code(), dztrader::ErrorCode::Internal);
    EXPECT_STREQ(LastError::msg(), "something failed");
}

TEST(LastError, SetWithFormatArgs) {
    LastError::set(dztrader::ErrorCode::ShmOpenFailed, "path={} size={}", "/tmp/dz_shm", 4096);
    EXPECT_EQ(LastError::code(), dztrader::ErrorCode::ShmOpenFailed);
    EXPECT_STREQ(LastError::msg(), "path=/tmp/dz_shm size=4096");
}

TEST(LastError, SetOverwritesPrevious) {
    LastError::set(dztrader::ErrorCode::Internal, "first");
    LastError::set(dztrader::ErrorCode::System, "second");
    EXPECT_EQ(LastError::code(), dztrader::ErrorCode::System);
    EXPECT_STREQ(LastError::msg(), "second");
}

TEST(LastError, ClearResetsToOk) {
    LastError::set(dztrader::ErrorCode::Internal, "error");
    LastError::clear();
    EXPECT_EQ(LastError::code(), dztrader::ErrorCode::Ok);
    EXPECT_STREQ(LastError::msg(), "");
}

TEST(LastError, SetEmptyFmt) {
    LastError::set(dztrader::ErrorCode::Ok, "");
    EXPECT_EQ(LastError::code(), dztrader::ErrorCode::Ok);
    EXPECT_STREQ(LastError::msg(), "");
}

// ── LastError 截断 ──

TEST(LastError, TruncatesLongMessage) {
    const std::string long_msg(3000, 'x');
    LastError::set(dztrader::ErrorCode::Internal, long_msg);
    EXPECT_EQ(LastError::code(), dztrader::ErrorCode::Internal);
    EXPECT_EQ(std::strlen(LastError::msg()), 2047u);
    EXPECT_EQ(std::string(LastError::msg(), 100), std::string(100, 'x'));
}

TEST(LastError, TruncatesLongFormattedMessage) {
    const std::string long_val(3000, 'y');
    LastError::set(dztrader::ErrorCode::Internal, "val={}", long_val);
    EXPECT_EQ(LastError::code(), dztrader::ErrorCode::Internal);
    EXPECT_EQ(std::strlen(LastError::msg()), 2047u);
}

// ── LastError str() 映射 ──

TEST(LastError, StrOk) { EXPECT_STREQ(LastError::str(dztrader::ErrorCode::Ok), "ok"); }

TEST(LastError, StrKnownCodes) {
    EXPECT_STREQ(LastError::str(dztrader::ErrorCode::Internal), "internal error");
    EXPECT_STREQ(LastError::str(dztrader::ErrorCode::ShmOpenFailed), "shm open failed");
    EXPECT_STREQ(LastError::str(dztrader::ErrorCode::ShmMapFailed), "shm map failed");
    EXPECT_STREQ(LastError::str(dztrader::ErrorCode::MdSourceNotConfigured),
                 "md source not configured");
}

TEST(LastError, StrUnknownCode) {
    EXPECT_STREQ(LastError::str(static_cast<dztrader::ErrorCode>(-99999)), "unknown error");
}

TEST(LastError, StrNeverReturnsNull) {
    EXPECT_NE(LastError::str(dztrader::ErrorCode::Ok), nullptr);
    EXPECT_NE(LastError::str(static_cast<dztrader::ErrorCode>(-99999)), nullptr);
}

// ── LastError 恰好 2047 字节边界 ──

TEST(LastError, Exact2047ByteMessage) {
    const std::string exact_2047(2047, 'a');
    LastError::set(dztrader::ErrorCode::Internal, exact_2047);
    EXPECT_EQ(std::strlen(LastError::msg()), 2047u);
    EXPECT_EQ(std::string(LastError::msg()), exact_2047);
}

TEST(LastError, Exact2048ByteMessageTruncated) {
    const std::string exact_2048(2048, 'b');
    LastError::set(dztrader::ErrorCode::Internal, exact_2048);
    EXPECT_EQ(std::strlen(LastError::msg()), 2047u);
    EXPECT_EQ(std::string(LastError::msg(), 2047), std::string(2047, 'b'));
}

// ── LastError str() 全码覆盖 ──

namespace {

struct CodeMapping {
    dztrader::ErrorCode code;
    const char* text;
};

/// error_code.h 中全部 79 个 ErrorCode 的映射。新增/删除错误码时必须同步本表
/// （static_assert 会在数量变化时先失败）。
constexpr CodeMapping kAllCodeMappings[] = {
    {dztrader::ErrorCode::Ok, "ok"},
    {dztrader::ErrorCode::Internal, "internal error"},
    {dztrader::ErrorCode::InvalidParam, "invalid param"},
    {dztrader::ErrorCode::NullPtr, "null pointer"},
    {dztrader::ErrorCode::BufferTooSmall, "buffer too small"},
    {dztrader::ErrorCode::NotFound, "not found"},
    {dztrader::ErrorCode::AlreadyExists, "already exists"},
    {dztrader::ErrorCode::PermissionDenied, "permission denied"},
    {dztrader::ErrorCode::Timeout, "timeout"},
    {dztrader::ErrorCode::System, "system error"},
    {dztrader::ErrorCode::NotImplemented, "not implemented"},
    {dztrader::ErrorCode::ShmCreateFailed, "shm create failed"},
    {dztrader::ErrorCode::ShmOpenFailed, "shm open failed"},
    {dztrader::ErrorCode::ShmMapFailed, "shm map failed"},
    {dztrader::ErrorCode::ShmUnmapFailed, "shm unmap failed"},
    {dztrader::ErrorCode::ShmFileNotFound, "shm file not found"},
    {dztrader::ErrorCode::ShmFileTooSmall, "shm file too small"},
    {dztrader::ErrorCode::ShmAlignError, "shm align error"},
    {dztrader::ErrorCode::ShmWriteOverflow, "shm write overflow"},
    {dztrader::ErrorCode::ShmReadInvalid, "shm read invalid"},
    {dztrader::ErrorCode::ShmChannelClosed, "shm channel closed"},
    {dztrader::ErrorCode::ShmChannelFull, "shm channel full"},
    {dztrader::ErrorCode::ShmLockFailed, "shm lock failed"},
    {dztrader::ErrorCode::ShmLockTimeout, "shm lock timeout"},
    {dztrader::ErrorCode::ShmLockAbandoned, "shm lock abandoned"},
    {dztrader::ErrorCode::ShmSemCreateFailed, "sem create failed"},
    {dztrader::ErrorCode::ShmSemWaitFailed, "sem wait failed"},
    {dztrader::ErrorCode::ShmSemPostFailed, "sem post failed"},
    {dztrader::ErrorCode::ShmFrameInvalid, "frame invalid"},
    {dztrader::ErrorCode::ShmFrameSizeMismatch, "frame size mismatch"},
    {dztrader::ErrorCode::ShmVersionMismatch, "shm version mismatch"},
    {dztrader::ErrorCode::ShmInitFailed, "shm init failed"},
    {dztrader::ErrorCode::ShmWriteFailed, "shm write failed"},
    {dztrader::ErrorCode::ShmNoSpace, "shm no space"},
    {dztrader::ErrorCode::ShmSubscriberFailed, "shm subscriber failed"},
    {dztrader::ErrorCode::ShmProcessListFull, "shm process list full"},
    {dztrader::ErrorCode::ShmSemOpenFailed, "sem open failed"},
    {dztrader::ErrorCode::ShmFileRemoveFailed, "shm file remove failed"},
    {dztrader::ErrorCode::ShmOrderIdAccessFailed, "order id access failed"},
    {dztrader::ErrorCode::StrategyAlreadyInitialized, "strategy already initialized"},
    {dztrader::ErrorCode::StrategyInitFailed, "strategy init failed"},
    {dztrader::ErrorCode::StrategyReleaseFailed, "strategy release failed"},
    {dztrader::ErrorCode::StrategyNotifyFailed, "strategy notify failed"},
    {dztrader::ErrorCode::StrategyHomeNotFound, "strategy home not found"},
    {dztrader::ErrorCode::TimerNotFound, "timer not found"},
    {dztrader::ErrorCode::TradeInsertFailed, "trade insert failed"},
    {dztrader::ErrorCode::TradeCancelFailed, "trade cancel failed"},
    {dztrader::ErrorCode::TradeQueryFailed, "trade query failed"},
    {dztrader::ErrorCode::TradeOrderRejected, "order rejected"},
    {dztrader::ErrorCode::TradeOrderNotFound, "order not found"},
    {dztrader::ErrorCode::TradeAccountNotFound, "account not found"},
    {dztrader::ErrorCode::TradeAccountDisabled, "account disabled"},
    {dztrader::ErrorCode::TradeInsufficientMargin, "insufficient margin"},
    {dztrader::ErrorCode::TradeInsufficientVolume, "insufficient volume"},
    {dztrader::ErrorCode::TradePriceInvalid, "price invalid"},
    {dztrader::ErrorCode::TradeVolumeInvalid, "volume invalid"},
    {dztrader::ErrorCode::TradePositionInvalid, "position invalid"},
    {dztrader::ErrorCode::TradeGatewayNotConnected, "gateway not connected"},
    {dztrader::ErrorCode::TradeGatewayError, "gateway error"},
    {dztrader::ErrorCode::TradeRiskLimit, "risk limit"},
    {dztrader::ErrorCode::MdSubscribeFailed, "subscribe failed"},
    {dztrader::ErrorCode::MdUnsubscribeFailed, "unsubscribe failed"},
    {dztrader::ErrorCode::MdQueryFailed, "md query failed"},
    {dztrader::ErrorCode::MdInstrumentNotFound, "instrument not found"},
    {dztrader::ErrorCode::MdGatewayNotConnected, "md gateway not connected"},
    {dztrader::ErrorCode::MdGatewayError, "md gateway error"},
    {dztrader::ErrorCode::MdNoData, "no data"},
    {dztrader::ErrorCode::MdSourceNotConfigured, "md source not configured"},
    {dztrader::ErrorCode::MasterLockFailed, "master lock failed"},
    {dztrader::ErrorCode::MasterAlreadyRunning, "master already running"},
    {dztrader::ErrorCode::MasterDbFailed, "master db failed"},
    {dztrader::ErrorCode::DbOpenFailed, "db open failed"},
    {dztrader::ErrorCode::DbClosed, "db closed"},
    {dztrader::ErrorCode::DbQueryFailed, "db query failed"},
    {dztrader::ErrorCode::DbWriteFailed, "db write failed"},
    {dztrader::ErrorCode::DbMigrateFailed, "db migrate failed"},
    {dztrader::ErrorCode::DbUnsupportedBackend, "db unsupported backend"},
    {dztrader::ErrorCode::DbUnsupportedCapability, "db unsupported capability"},
    {dztrader::ErrorCode::DbTransactionFailed, "db transaction failed"},
};

static_assert(std::size(kAllCodeMappings) == 79,
              "error_code.h ErrorCode count changed: sync kAllCodeMappings");

}  // namespace

TEST(LastError, StrMatchesEveryDefinedCode) {
    for (const auto& mapping : kAllCodeMappings) {
        SCOPED_TRACE(::testing::Message()
                     << "code=" << static_cast<int>(mapping.code) << " expected=" << mapping.text);
        EXPECT_STREQ(LastError::str(mapping.code), mapping.text);
    }
}

// ── LastError 格式化降级 ──

TEST(LastError, FormatFallbackOnBadFormat) {
    LastError::set(dztrader::ErrorCode::Internal, "bad={", 42);
    EXPECT_EQ(LastError::code(), dztrader::ErrorCode::Internal);
    EXPECT_STREQ(LastError::msg(), "bad={");
}

// ── LastError 线程独立性 ──

TEST(LastError, ThreadLocalIsolation) {
    LastError::set(dztrader::ErrorCode::Internal, "main_thread");
    EXPECT_EQ(LastError::code(), dztrader::ErrorCode::Internal);

    std::thread t([] {
        // 子线程初始状态应为 OK
        EXPECT_EQ(LastError::code(), dztrader::ErrorCode::Ok);
        LastError::set(dztrader::ErrorCode::System, "child_thread");
        EXPECT_EQ(LastError::code(), dztrader::ErrorCode::System);
    });
    t.join();

    // 主线程不受影响
    EXPECT_EQ(LastError::code(), dztrader::ErrorCode::Internal);
    EXPECT_STREQ(LastError::msg(), "main_thread");
}

// ── Exception 基本操作 ──

TEST(Exception, ConstructAndReadCode) {
    Exception ex(dztrader::ErrorCode::ShmMapFailed, "path=/tmp/dz size=4096");
    EXPECT_EQ(ex.code(), dztrader::ErrorCode::ShmMapFailed);
    EXPECT_STREQ(ex.what(), "path=/tmp/dz size=4096");
}

TEST(Exception, WhatContainsMessage) {
    const char* msg = "name=ch_a";
    Exception ex(dztrader::ErrorCode::ShmOpenFailed, msg);
    EXPECT_STREQ(ex.what(), msg);
}

TEST(Exception, IsRuntimeError) {
    Exception ex(dztrader::ErrorCode::Internal, "test");
    EXPECT_THROW(throw ex, std::runtime_error);
}
