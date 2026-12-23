// 帧类型测试：本文件只写帧名, 不写帧值。
//
// 帧值的唯一书写位置是 libs/strategy_api/include/dztrader/data_type.h（策略可见帧）
// 与 libs/core/include/dztrader/core/core_data_type.h（平台帧）;
// 因此改帧号不需要动这里, 这里也不允许出现字面帧值。

#include <gtest/gtest.h>

#include <dztrader/core/core_data_type.h>

#include <cstddef>
#include <set>

// 编译期钉子: 合约推送帧已退役 (ADR 0011), 任何头文件重新定义它都会在此引爆。
#if defined(DZ_FRAME_TD_INSTRUMENT)
#error "DZ_FRAME_TD_INSTRUMENT 已退役"
#endif

// 编译期钉子: 合约状态与费率帧已退役 (ADR 0013), 任何头文件重新定义它都会在此引爆。
#if defined(DZ_FRAME_TD_INSTRUMENT_STATUS) || defined(DZ_FRAME_TD_MARGIN_RATE) || \
    defined(DZ_FRAME_TD_COMMISSION_RATE)
#error "TD_INSTRUMENT_STATUS/TD_MARGIN_RATE/TD_COMMISSION_RATE 已退役 (ADR 0013)"
#endif
#if defined(DZ_FRAME_TD_QUERY_FEE_RATE)
#error "DZ_FRAME_TD_QUERY_FEE_RATE 已退役 (ADR 0013)"
#endif

// 编译期钉子: 合约定向刷新帧已退役 (ADR 0014), 任何头文件重新定义它都会在此引爆。
#if defined(DZ_FRAME_TD_QUERY_INSTRUMENT)
#error "DZ_FRAME_TD_QUERY_INSTRUMENT 已退役 (ADR 0014)"
#endif

namespace {

/// 分段边界（《帧契约：通用规则》§3 值域表），不是单个帧值：
/// 用于锁定“同接收域帧在段内稠密”的约定，防止整簇漂移到其他段。
constexpr DzFrameType kSegmentMdLifecycleTradePushBegin = 1000;
constexpr DzFrameType kSegmentMdLifecycleTradePushEnd = 1023;
constexpr DzFrameType kSegmentStrategyBegin = 2000;
constexpr DzFrameType kSegmentStrategyEnd = 2099;

/// 策略可见帧清单（策略经 dz_next_event / dz_next_md 识别消费）。
/// 增删策略可见帧属于对外契约变更, 必须显式改这里。
constexpr DzFrameType kStrategyVisibleFrames[] = {
    DZ_FRAME_SHUTDOWN,       DZ_FRAME_TICK,          DZ_FRAME_ORDER_REPORT,
    DZ_FRAME_TRADE_REPORT,   DZ_FRAME_POSITION_INFO, DZ_FRAME_TRADING_ACCOUNT,
    DZ_FRAME_ACCOUNT_STATUS, DZ_FRAME_UI_INPUT,      DZ_FRAME_SCHEDULE,
};

constexpr std::size_t kStrategyVisibleCount =
    sizeof(kStrategyVisibleFrames) / sizeof(kStrategyVisibleFrames[0]);

}  // namespace

// ── 策略可见面: 集合稳定（增删策略可见帧必须显式改测试, 属对外契约变更） ──

TEST(FrameTypes, StrategyVisibleSetIsStable) {
    EXPECT_EQ(kStrategyVisibleCount, 9u);
    const std::set<DzFrameType> unique(kStrategyVisibleFrames,
                                       kStrategyVisibleFrames + kStrategyVisibleCount);
    EXPECT_EQ(unique.size(), kStrategyVisibleCount) << "策略可见帧存在重复值";
}

// ── 策略热路径: 交易推送帧连号（接收方 switch 才能生成单张跳转表） ──

TEST(FrameTypes, TradePushClusterIsContiguous) {
    EXPECT_EQ(DZ_FRAME_TRADE_REPORT, DZ_FRAME_ORDER_REPORT + 1);
    EXPECT_EQ(DZ_FRAME_POSITION_INFO, DZ_FRAME_ORDER_REPORT + 2);
    EXPECT_EQ(DZ_FRAME_TRADING_ACCOUNT, DZ_FRAME_ORDER_REPORT + 3);
    // 行情/交易生命周期帧与交易推送同段（同一段判定即进跳转表）
    EXPECT_LT(DZ_FRAME_NOTIFY_MD_STARTED, DZ_FRAME_ORDER_REPORT);
    // 段区间断言: 仅比较相邻大小无法发现整簇被移到 1100-1123 (交易控制段)
    EXPECT_GE(DZ_FRAME_NOTIFY_MD_STARTED, kSegmentMdLifecycleTradePushBegin);
    EXPECT_LE(DZ_FRAME_NOTIFY_MD_STOPPED, kSegmentMdLifecycleTradePushEnd);
    EXPECT_GE(DZ_FRAME_ORDER_REPORT, kSegmentMdLifecycleTradePushBegin);
    EXPECT_LE(DZ_FRAME_TRADING_ACCOUNT, kSegmentMdLifecycleTradePushEnd);
    // 策略簇连号
    EXPECT_EQ(DZ_FRAME_SCHEDULE, DZ_FRAME_UI_INPUT + 3);
    // 策略帧在 2000-2099 段
    EXPECT_GE(DZ_FRAME_UI_INPUT, kSegmentStrategyBegin);
    EXPECT_LE(DZ_FRAME_SCHEDULE, kSegmentStrategyEnd);
}

// ── 系统监控帧: 系统帧段内连续分配（契约 sysmon；总则 §3 段内追加规则） ──

TEST(FrameTypes, SysmonClusterIsContiguousInSystemSegment) {
    // 段边界（不是单个帧值）：系统帧段 0-31，见总则 §3 值域表
    constexpr DzFrameType kSystemSegmentBegin = 0;
    constexpr DzFrameType kSystemSegmentEnd = 31;
    EXPECT_GE(DZ_FRAME_RTN_SYSMON_SNAPSHOT, kSystemSegmentBegin);
    EXPECT_LE(DZ_FRAME_QUERY_SYSMON_CLOCK, kSystemSegmentEnd);
    // 总则 §3 分配规则：新帧追加在段尾（当前段尾 = 策略可见帧 SHUTDOWN），禁止插空档。
    EXPECT_EQ(DZ_FRAME_RTN_SYSMON_SNAPSHOT, DZ_FRAME_SHUTDOWN + 1);
    EXPECT_EQ(DZ_FRAME_SET_SYSMON_CONFIG, DZ_FRAME_RTN_SYSMON_SNAPSHOT + 1);
    EXPECT_EQ(DZ_FRAME_RTN_SYSMON_CONFIG, DZ_FRAME_SET_SYSMON_CONFIG + 1);
    // #300：手动时钟查询动作帧追加在段尾（形态 3、无 RTN，契约 sysmon §1.1）
    EXPECT_EQ(DZ_FRAME_QUERY_SYSMON_CLOCK, DZ_FRAME_RTN_SYSMON_CONFIG + 1);
}

// ── 策略注册帧: 系统帧段内连续分配（契约 process；总则 §3 段内追加规则） ──

TEST(FrameTypes, StrategyRegisterClusterIsContiguousInSystemSegment) {
    constexpr DzFrameType kSystemSegmentBegin = 0;
    constexpr DzFrameType kSystemSegmentEnd = 31;
    EXPECT_GE(DZ_FRAME_REQUEST_STRATEGY_REGISTER, kSystemSegmentBegin);
    EXPECT_LE(DZ_FRAME_RTN_STRATEGY_REGISTER, kSystemSegmentEnd);
    // #1006：段尾追加 29/30（请求 → 响应连号），禁止插空档。
    EXPECT_EQ(DZ_FRAME_REQUEST_STRATEGY_REGISTER, DZ_FRAME_QUERY_SYSMON_CLOCK + 1);
    EXPECT_EQ(DZ_FRAME_RTN_STRATEGY_REGISTER, DZ_FRAME_REQUEST_STRATEGY_REGISTER + 1);
}

// ── 策略控制台配置帧: UI 帧段内连续分配（契约 process；总则 §3 段内追加规则） ──

TEST(FrameTypes, StrategyConsoleConfigClusterIsContiguousInUiSegment) {
    constexpr DzFrameType kUiSegmentBegin = 32;
    constexpr DzFrameType kUiSegmentEnd = 63;
    EXPECT_GE(DZ_FRAME_SET_STRATEGY_CONSOLE_CONFIG, kUiSegmentBegin);
    EXPECT_LE(DZ_FRAME_RTN_STRATEGY_CONSOLE_CONFIG, kUiSegmentEnd);
    // #1011：段尾追加 SET/RTN 策略控制台配置帧（请求 → 响应连号），禁止插空档。
    EXPECT_EQ(DZ_FRAME_SET_STRATEGY_CONSOLE_CONFIG, DZ_FRAME_OUTPUT_UI + 1);
    EXPECT_EQ(DZ_FRAME_RTN_STRATEGY_CONSOLE_CONFIG, DZ_FRAME_SET_STRATEGY_CONSOLE_CONFIG + 1);
}

// ── 逻辑持仓全量回帧: UI 帧段尾连续分配（契约 strategy；总则 §3 段内追加规则） ──

TEST(FrameTypes, LogicalPositionsRtnIsContiguousInUiSegment) {
    constexpr DzFrameType kUiSegmentBegin = 32;
    constexpr DzFrameType kUiSegmentEnd = 63;
    EXPECT_GE(DZ_FRAME_RTN_LOGICAL_POSITIONS, kUiSegmentBegin);
    EXPECT_LE(DZ_FRAME_RTN_LOGICAL_POSITIONS, kUiSegmentEnd);
    // #1123：全量回帧追加在 UI 段尾（紧接策略控制台配置 RTN），禁止插空档。
    EXPECT_EQ(DZ_FRAME_RTN_LOGICAL_POSITIONS, DZ_FRAME_RTN_STRATEGY_CONSOLE_CONFIG + 1);
}
