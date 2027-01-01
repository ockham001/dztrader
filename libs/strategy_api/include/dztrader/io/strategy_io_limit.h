/**
 * @file strategy_io_limit.h
 * @brief 策略 I/O 变长帧（UI_INPUT / OUTPUT_UI）单页 payload 上限的唯一计算式
 *
 * 契约 strategy「页大小约束与单页截断」/ rest §2.14「控制台输入」：策略 I/O 两个变长帧
 * （`UI_INPUT` / `OUTPUT_UI`）的总大小（帧头 + 扩展头 + payload）不得超过通道单页大小；
 * payload 固定硬上限 1 MiB，并按 `min(1 MiB, page_size − 帧头开销)` 随页大小收紧：
 *
 *   - `OUTPUT_UI`：策略 SDK 写侧（`dz_output_ui`）按本上限截断 payload，超出部分丢弃；
 *   - `UI_INPUT`：dzweb 接受控制台输入时按本上限预检（超限 400 `input_too_long`，不静默
 *     截断），见契约 rest §2.14。
 *
 * **唯一真相源**：{@link strategy_io_max_payload} 是唯一公式；`src/output_limit.h` 的
 * `kOutputUiHardCap` / `kOutputUiFrameOverhead` / `output_ui_max_payload` 只是兼容名委托，
 * dzweb 的 `ShmWriter::max_ui_input_payload` / `StrategyCtrl::console_input` 也直接使用
 * 本头，不得各自再定义 1 MiB 常量。
 *
 * 与文件读上限（`apps/webui/strategy_files.h` 的 `kStrategyFileReadLimit`，1 MiB）的分工：
 * 那是 REST 读文件（配置 / 简介 / 日志）的截断阈值，不走 SHM 帧、与通道页大小无关；策略
 * I/O 单页上限受帧头开销与页大小约束，高于它的 `UI_INPUT` 帧会被 shm Writer 拒绝，因此
 * 控制台输入必须在写帧前按本头上限预检。两者同为 1 MiB 是巧合，不要合并。
 *
 * 跨平台：纯标准库 + `dztrader/io/ext_inst_frame.h`（帧头布局与开销单源），无平台分支。
 */
#ifndef DZTRADER_IO_STRATEGY_IO_LIMIT_H_
#define DZTRADER_IO_STRATEGY_IO_LIMIT_H_

#include <algorithm>
#include <cstdint>

#include <dztrader/io/ext_inst_frame.h>

namespace dztrader::io {

/// 策略 I/O 变长帧 payload 硬上限（契约 strategy「页大小约束与单页截断」：1 MiB）
inline constexpr uint64_t kStrategyIoPayloadHardCap = 1024 * 1024;

/// 帧头开销：`dztrader::FrameHeader`(8) + `dztrader::ExtInstFrameHeader`(72) = 80
inline constexpr uint64_t kStrategyIoFrameOverhead = kExtInstFrameOverhead;

/**
 * @brief 给定页大小时策略 I/O 变长帧（`UI_INPUT` / `OUTPUT_UI`）的最大可写 payload 字节数
 *
 * 返回值已向下取整到 8 的倍数，保证 `padded(payload) + 帧头开销 <= page_size`；
 * 页大小不足以容纳空帧头（`page_size <= kStrategyIoFrameOverhead`）时返回 0。
 * 计算式与既有 `OUTPUT_UI` 截断口径完全一致：
 * `min(kStrategyIoPayloadHardCap, (page_size - kStrategyIoFrameOverhead) & ~7)`。
 *
 * @param page_size 事件通道单页字节数（`shm::MultiWriter::page_size()`）
 * @return 该页大小下可写 payload 的最大字节数（0 = 页太小，连空帧都放不下）
 */
inline uint64_t strategy_io_max_payload(uint64_t page_size) noexcept {
    if (page_size <= kStrategyIoFrameOverhead) {
        return 0;
    }
    return std::min(kStrategyIoPayloadHardCap,
                    (page_size - kStrategyIoFrameOverhead) & ~uint64_t{7});
}

}  // namespace dztrader::io

#endif  // DZTRADER_IO_STRATEGY_IO_LIMIT_H_
