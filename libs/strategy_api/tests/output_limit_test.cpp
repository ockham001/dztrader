#include <dztrader/structs.h>
#include <dztrader/io/strategy_io_limit.h>

#include "output_limit.h"

#include <gtest/gtest.h>

namespace dztrader {

TEST(OutputLimitTest, OneMbPageYieldsExactCap) {
    EXPECT_EQ(output_ui_max_payload(1024 * 1024), 1048496u);  // (1MB-80)&~7
}

TEST(OutputLimitTest, MinimalFittablePageYieldsEmptyPayloadCap) {
    EXPECT_EQ(output_ui_max_payload(88), 8u);  // 80+8 恰好一帧空 payload
}

TEST(OutputLimitTest, SubMinimalPagesYieldZero) {
    EXPECT_EQ(output_ui_max_payload(87), 0u);
    EXPECT_EQ(output_ui_max_payload(80), 0u);
    EXPECT_EQ(output_ui_max_payload(79), 0u);
    EXPECT_EQ(output_ui_max_payload(0), 0u);
}

TEST(OutputLimitTest, HugePageClampedToHardCap) {
    EXPECT_EQ(output_ui_max_payload(1ull << 40), kOutputUiHardCap);
}

TEST(OutputLimitTest, CapAlwaysFitsPage) {
    for (uint64_t ps : {88ull, 96ull, 4096ull, 1ull << 20, (1ull << 20) + 80, 64ull << 20}) {
        const uint64_t cap = output_ui_max_payload(ps);
        const uint64_t padded = (cap + 7) & ~uint64_t{7};
        EXPECT_LE(padded + kOutputUiFrameOverhead, ps) << "page=" << ps;
    }
}

TEST(OutputLimitTest, SharedStrategyIoLimitIsSingleSource) {
    // 兼容名委托公开头单源常量；公式对同一组页大小结果逐项一致（不重复实现）
    EXPECT_EQ(kOutputUiHardCap, io::kStrategyIoPayloadHardCap);
    EXPECT_EQ(kOutputUiFrameOverhead, io::kStrategyIoFrameOverhead);
    EXPECT_EQ(io::kStrategyIoFrameOverhead,
              sizeof(dztrader::FrameHeader) + sizeof(dztrader::ExtInstFrameHeader));
    for (uint64_t ps : {0ull, 79ull, 80ull, 87ull, 88ull, 96ull, 4096ull, 1ull << 20,
                        (1ull << 20) + 80, 2ull << 20, 1ull << 40}) {
        EXPECT_EQ(output_ui_max_payload(ps), io::strategy_io_max_payload(ps)) << "page=" << ps;
    }
}

TEST(OutputLimitTest, StrategyIoMaxPayloadCoversUiInputPages) {
    // UI_INPUT 与 OUTPUT_UI 共用同一单页上限：1MB 页 = (1MB-80)&~7；2MB 页钳到 1 MiB 硬上限
    EXPECT_EQ(io::strategy_io_max_payload(1024 * 1024), 1048496u);
    EXPECT_EQ(io::strategy_io_max_payload(2ull * 1024 * 1024), io::kStrategyIoPayloadHardCap);
    EXPECT_EQ(io::strategy_io_max_payload(88), 8u);
    EXPECT_EQ(io::strategy_io_max_payload(87), 0u);
    EXPECT_EQ(io::strategy_io_max_payload(0), 0u);
}

}  // namespace dztrader
