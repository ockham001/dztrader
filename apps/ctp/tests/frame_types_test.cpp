// 帧类型测试：本文件只写帧名, 不写帧值。
//
// 帧值的唯一书写位置是 libs/strategy_api/include/dztrader/types.h（策略可见帧）
// 与 libs/core/include/dztrader/core/core_data_type.h（平台帧）;
// 因此改帧号不需要动这里, 这里也不允许出现字面帧值。

#include <gtest/gtest.h>

#include <dztrader/core/core_data_type.h>

#include <cstddef>
#include <set>

// 编译期钉子: 合约推送帧已退役 (ADR 0011), 任何头文件重新定义它都会在此引爆。
#if defined(FRAME_TD_INSTRUMENT)
#error "FRAME_TD_INSTRUMENT 已退役"
#endif

// 编译期钉子: 合约状态与费率帧已退役 (ADR 0013), 任何头文件重新定义它都会在此引爆。
#if defined(FRAME_TD_INSTRUMENT_STATUS) || defined(FRAME_TD_MARGIN_RATE) || \
    defined(FRAME_TD_COMMISSION_RATE)
#error "FRAME_TD_INSTRUMENT_STATUS/FRAME_TD_MARGIN_RATE/FRAME_TD_COMMISSION_RATE 已退役 (ADR 0013)"
#endif
#if defined(FRAME_TD_QUERY_FEE_RATE)
#error "FRAME_TD_QUERY_FEE_RATE 已退役 (ADR 0013)"
#endif

// 编译期钉子: 合约定向刷新帧已退役 (ADR 0014), 任何头文件重新定义它都会在此引爆。
#if defined(FRAME_TD_QUERY_INSTRUMENT)
#error "FRAME_TD_QUERY_INSTRUMENT 已退役 (ADR 0014)"
#endif

namespace {

/// 分段边界（《帧契约：通用规则》§3 值域表），不是单个帧值：
/// 用于锁定“同接收域帧在段内稠密”的约定，防止整簇漂移到其他段。
constexpr dztrader::FrameType kSegmentMdLifecycleTradePushBegin = 1000;
constexpr dztrader::FrameType kSegmentMdLifecycleTradePushEnd = 1023;
constexpr dztrader::FrameType kSegmentStrategyBegin = 2000;
constexpr dztrader::FrameType kSegmentStrategyEnd = 2099;

/// UI 帧段边界（同表 32–63 段），不是单个帧值；UI 段内帧测试共用。
constexpr dztrader::FrameType kSegmentUiBegin = 32;
constexpr dztrader::FrameType kSegmentUiEnd = 63;

/// 策略可见帧清单（策略经 dz_next_event / dz_next_md 识别消费）。
/// 增删策略可见帧属于对外契约变更, 必须显式改这里。
constexpr dztrader::FrameType kStrategyVisibleFrames[] = {
    dztrader::FRAME_SHUTDOWN,       dztrader::FRAME_TICK,          dztrader::FRAME_ORDER_REPORT,
    dztrader::FRAME_TRADE_REPORT,   dztrader::FRAME_POSITION_INFO, dztrader::FRAME_TRADING_ACCOUNT,
    dztrader::FRAME_ACCOUNT_STATUS, dztrader::FRAME_UI_INPUT,      dztrader::FRAME_SCHEDULE,
};

constexpr std::size_t kStrategyVisibleCount =
    sizeof(kStrategyVisibleFrames) / sizeof(kStrategyVisibleFrames[0]);

}  // namespace

// ── 策略可见面: 集合稳定（增删策略可见帧必须显式改测试, 属对外契约变更） ──

TEST(FrameTypes, StrategyVisibleSetIsStable) {
    EXPECT_EQ(kStrategyVisibleCount, 9u);
    const std::set<dztrader::FrameType> unique(kStrategyVisibleFrames,
                                               kStrategyVisibleFrames + kStrategyVisibleCount);
    EXPECT_EQ(unique.size(), kStrategyVisibleCount) << "策略可见帧存在重复值";
}

// ── 策略热路径: 交易推送帧连号（接收方 switch 才能生成单张跳转表） ──

TEST(FrameTypes, TradePushClusterIsContiguous) {
    EXPECT_EQ(dztrader::FRAME_TRADE_REPORT, dztrader::FRAME_ORDER_REPORT + 1);
    EXPECT_EQ(dztrader::FRAME_POSITION_INFO, dztrader::FRAME_ORDER_REPORT + 2);
    EXPECT_EQ(dztrader::FRAME_TRADING_ACCOUNT, dztrader::FRAME_ORDER_REPORT + 3);
    // 行情/交易生命周期帧与交易推送同段（同一段判定即进跳转表）
    EXPECT_LT(dztrader::FRAME_NOTIFY_MD_STARTED, dztrader::FRAME_ORDER_REPORT);
    // 段区间断言: 仅比较相邻大小无法发现整簇被移到 1100-1123 (交易控制段)
    EXPECT_GE(dztrader::FRAME_NOTIFY_MD_STARTED, kSegmentMdLifecycleTradePushBegin);
    EXPECT_LE(dztrader::FRAME_NOTIFY_MD_STOPPED, kSegmentMdLifecycleTradePushEnd);
    EXPECT_GE(dztrader::FRAME_ORDER_REPORT, kSegmentMdLifecycleTradePushBegin);
    EXPECT_LE(dztrader::FRAME_TRADING_ACCOUNT, kSegmentMdLifecycleTradePushEnd);
    // 策略簇连号
    EXPECT_EQ(dztrader::FRAME_SCHEDULE, dztrader::FRAME_UI_INPUT + 3);
    // 策略帧在 2000-2099 段
    EXPECT_GE(dztrader::FRAME_UI_INPUT, kSegmentStrategyBegin);
    EXPECT_LE(dztrader::FRAME_SCHEDULE, kSegmentStrategyEnd);
}

// ── 系统监控帧: 系统帧段内连续分配（契约 sysmon；总则 §3 段内追加规则） ──

TEST(FrameTypes, SysmonClusterIsContiguousInSystemSegment) {
    // 段边界（不是单个帧值）：系统帧段 0-31，见总则 §3 值域表
    constexpr dztrader::FrameType kSystemSegmentBegin = 0;
    constexpr dztrader::FrameType kSystemSegmentEnd = 31;
    EXPECT_GE(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, kSystemSegmentBegin);
    EXPECT_LE(dztrader::FRAME_QUERY_SYSMON_CLOCK, kSystemSegmentEnd);
    // 总则 §3 分配规则：新帧追加在段尾（当前段尾 = 策略可见帧 SHUTDOWN），禁止插空档。
    EXPECT_EQ(dztrader::FRAME_RTN_SYSMON_SNAPSHOT, dztrader::FRAME_SHUTDOWN + 1);
    EXPECT_EQ(dztrader::FRAME_SET_SYSMON_CONFIG, dztrader::FRAME_RTN_SYSMON_SNAPSHOT + 1);
    EXPECT_EQ(dztrader::FRAME_RTN_SYSMON_CONFIG, dztrader::FRAME_SET_SYSMON_CONFIG + 1);
    // #300：手动时钟查询动作帧追加在段尾（形态 3、无 RTN，契约 sysmon §1.1）
    EXPECT_EQ(dztrader::FRAME_QUERY_SYSMON_CLOCK, dztrader::FRAME_RTN_SYSMON_CONFIG + 1);
}

// ── 策略注册帧: 系统帧段内连续分配（契约 process；总则 §3 段内追加规则） ──

TEST(FrameTypes, StrategyRegisterClusterIsContiguousInSystemSegment) {
    constexpr dztrader::FrameType kSystemSegmentBegin = 0;
    constexpr dztrader::FrameType kSystemSegmentEnd = 31;
    EXPECT_GE(dztrader::FRAME_REQUEST_STRATEGY_REGISTER, kSystemSegmentBegin);
    EXPECT_LE(dztrader::FRAME_RTN_STRATEGY_REGISTER, kSystemSegmentEnd);
    // #1006：段尾追加 29/30（请求 → 响应连号），禁止插空档。
    EXPECT_EQ(dztrader::FRAME_REQUEST_STRATEGY_REGISTER, dztrader::FRAME_QUERY_SYSMON_CLOCK + 1);
    EXPECT_EQ(dztrader::FRAME_RTN_STRATEGY_REGISTER, dztrader::FRAME_REQUEST_STRATEGY_REGISTER + 1);
}

// ── 策略控制台配置帧: UI 帧段内连续分配（契约 process；总则 §3 段内追加规则） ──

TEST(FrameTypes, StrategyConsoleConfigClusterIsContiguousInUiSegment) {
    EXPECT_GE(dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG, kSegmentUiBegin);
    EXPECT_LE(dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG, kSegmentUiEnd);
    // #1011：段尾追加 SET/RTN 策略控制台配置帧（请求 → 响应连号），禁止插空档。
    EXPECT_EQ(dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG, dztrader::FRAME_OUTPUT_UI + 1);
    EXPECT_EQ(dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG,
              dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG + 1);
}

// ── 逻辑持仓全量回帧: UI 帧段尾连续分配（契约 strategy；总则 §3 段内追加规则） ──

TEST(FrameTypes, LogicalPositionsRtnIsContiguousInUiSegment) {
    EXPECT_GE(dztrader::FRAME_RTN_LOGICAL_POSITIONS, kSegmentUiBegin);
    EXPECT_LE(dztrader::FRAME_RTN_LOGICAL_POSITIONS, kSegmentUiEnd);
    // #1123：全量回帧追加在 UI 段尾（紧接策略控制台配置 RTN），禁止插空档。
    EXPECT_EQ(dztrader::FRAME_RTN_LOGICAL_POSITIONS,
              dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG + 1);
}
