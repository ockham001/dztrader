/**
 * @file ext_inst_frame.h
 * @brief 变长 ext_inst 帧（UI_INPUT / OUTPUT_UI / SHUTDOWN）边界校验的唯一共享实现
 *
 * 帧布局（真相源 `dztrader/structs.h`）：`dztrader::FrameHeader` + `dztrader::ExtInstFrameHeader` +
 * payload， payload 长度由扩展头 `data_size` 给出。本头只做纯校验与字段提取，不写日志、不分配内存、
 * 不抛异常；各调用方保留自己的诊断文案与返回语义，仅把边界判定收敛到这里：
 *
 *   - 主进程 `ShmManager::handle_strategy_io_frame`（策略 I/O 持久化，空 instance_id 拒绝）
 *   - dzweb `parse_output_ui_frame`（控制台实时输出转发，空 instance_id 拒绝）
 *   - SDK 分发层 `valid_ext_inst_frame`（UI_INPUT / SHUTDOWN，空 instance_id 不拒绝）
 *   - 策略引擎 `dispatch_ui_input`（defense-in-depth，空 instance_id 不拒绝）
 *
 * 判定顺序（多缺陷帧的诊断/丢弃理由与历史实现一致）：
 *   1. `frame_size < kExtInstFrameOverhead` → `FrameTooShort`；
 *   2. `data_size > frame_size - kExtInstFrameOverhead` → `PayloadOutOfFrame`；
 *   3. `instance_id` 在 `sizeof(dztrader::InstanceId)`（64B）内无 NUL → `InstanceIdNotTerminated`；
 *   4. `require_non_empty_instance_id && instance_id_length == 0` → `InstanceIdEmpty`；
 *   5. 否则 `Ok`。
 *
 * UTF-8 清洗不在本头：其唯一实现是平台库的 `dztrader::platform::sanitize_utf8_replace`
 * （master / dzweb 的策略 I/O 路径调用）；本头只校验并暴露 payload 原始字节，SDK 分发层与
 * 引擎侧按契约原样交付。
 *
 * 归属：SDK 公开头（供 SDK 与平台侧共用；语义变更按公开面流程走，ADR 0020 决策 2）。
 * `strategy_engine.h` 这类 header-only 公开模板只能包含公开头，平台库/内部库不在外部策略的
 * include 面上，因此共享实现必须落在公开头。纯标准库 + `dztrader/structs.h`，无平台分支。
 */
#ifndef DZTRADER_IO_EXT_INST_FRAME_H_
#define DZTRADER_IO_EXT_INST_FRAME_H_

#include <cstddef>
#include <cstdint>

#include <dztrader/structs.h>

namespace dztrader::io {

/// ext_inst 帧固定开销：`dztrader::FrameHeader`(8) + `dztrader::ExtInstFrameHeader`(72) = 80
inline constexpr std::size_t kExtInstFrameOverhead =
    sizeof(dztrader::FrameHeader) + sizeof(dztrader::ExtInstFrameHeader);

/// 变长 ext_inst 帧校验结果。`FrameTooShort` 时扩展头未读取（`data_size` / `instance_id` /
/// `payload` 保持默认值）。
enum class ExtInstFrameStatus : uint8_t {
    Ok,
    FrameTooShort,
    PayloadOutOfFrame,
    InstanceIdNotTerminated,
    InstanceIdEmpty,
};

/// 校验与字段提取结果。仅 `status == Ok` 时 `payload` 有效；帧长足够时 `data_size` 总是
/// 填入原值（供调用方按原口径记录 payload_out_of_frame 诊断）。
struct ExtInstFrameCheck {
    ExtInstFrameStatus status = ExtInstFrameStatus::FrameTooShort;
    const char* instance_id = nullptr;  ///< 指向扩展头 `instance_id`；未终止时仍指向头内
    std::size_t instance_id_length =
        0;  ///< NUL 之前的字节数；未终止时 = sizeof(dztrader::InstanceId)
    const std::byte* payload = nullptr;  ///< 仅 `Ok` 时有效
    uint32_t data_size = 0;              ///< 扩展头 `data_size` 原值；FrameTooShort 时为 0
};

/**
 * @brief 校验变长 ext_inst 帧并提取 `instance_id` / payload
 *
 * @param frame 帧首地址（至少可读 `dztrader::FrameHeader`；帧长以帧头 `frame_size` 为准）
 * @param require_non_empty_instance_id 空 `instance_id` 是否判为坏帧（各调用点既有语义不同）
 * @return 校验结果与字段；调用方按 `status` 决定诊断文案与返回/丢弃语义
 */
inline ExtInstFrameCheck check_ext_inst_frame(const std::byte* frame,
                                              bool require_non_empty_instance_id) noexcept {
    ExtInstFrameCheck result;
    const auto& header = *reinterpret_cast<const dztrader::FrameHeader*>(frame);
    if (header.frame_size < kExtInstFrameOverhead) {
        result.status = ExtInstFrameStatus::FrameTooShort;
        return result;
    }
    const auto& ext = *reinterpret_cast<const dztrader::ExtInstFrameHeader*>(
        frame + sizeof(dztrader::FrameHeader));
    result.data_size = ext.data_size;
    const std::size_t max_data_size =
        static_cast<std::size_t>(header.frame_size) - kExtInstFrameOverhead;
    if (static_cast<std::size_t>(ext.data_size) > max_data_size) {
        result.status = ExtInstFrameStatus::PayloadOutOfFrame;
        return result;
    }
    result.instance_id = ext.instance_id;
    std::size_t instance_id_length = 0;
    while (instance_id_length < sizeof(dztrader::InstanceId) &&
           ext.instance_id[instance_id_length] != '\0') {
        ++instance_id_length;
    }
    result.instance_id_length = instance_id_length;
    if (instance_id_length == sizeof(dztrader::InstanceId)) {
        result.status = ExtInstFrameStatus::InstanceIdNotTerminated;
        return result;
    }
    if (require_non_empty_instance_id && instance_id_length == 0) {
        result.status = ExtInstFrameStatus::InstanceIdEmpty;
        return result;
    }
    result.status = ExtInstFrameStatus::Ok;
    result.payload = frame + kExtInstFrameOverhead;
    return result;
}

}  // namespace dztrader::io

#endif  // DZTRADER_IO_EXT_INST_FRAME_H_
