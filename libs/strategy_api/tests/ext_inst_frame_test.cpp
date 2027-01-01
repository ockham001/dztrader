/**
 * @file ext_inst_frame_test.cpp
 * @brief 共享变长 ext_inst 帧校验（`dztrader/io/ext_inst_frame.h`）的直接单测
 *
 * 覆盖合法帧字段提取、畸形帧（帧长过短 / data_size 越帧 / instance_id 未终止 / 空
 * instance_id）、检查顺序（多缺陷帧按原口径判定）、空 instance_id 的调用点差异
 * （require_non_empty_instance_id），以及 payload 含非法 UTF-8 字节时校验层原样透传
 * （UTF-8 清洗由 platform::sanitize_utf8_replace 单独负责，不在本校验层）。
 */
#include <dztrader/types.h>
#include <dztrader/io/ext_inst_frame.h>
#include <dztrader/structs.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using dztrader::io::check_ext_inst_frame;
using dztrader::io::ExtInstFrameStatus;
using dztrader::io::kExtInstFrameOverhead;

struct RawFrame {
    std::vector<std::byte> bytes;
};

/// 手工构造对齐的 ext_inst 帧字节缓冲区（80B 帧头 + payload）。
RawFrame build_ext_inst_frame(std::string_view instance_id,
                              std::string_view payload,
                              std::optional<uint32_t> frame_size = std::nullopt,
                              std::optional<uint32_t> data_size = std::nullopt,
                              bool terminate_instance_id = true) {
    const std::size_t total = kExtInstFrameOverhead + payload.size();
    RawFrame frame;
    frame.bytes.assign(total, std::byte{0});

    auto* hdr = reinterpret_cast<dztrader::FrameHeader*>(frame.bytes.data());
    hdr->frame_size = frame_size.value_or(static_cast<uint32_t>(total));
    hdr->frame_type = dztrader::FRAME_UI_INPUT;

    auto* ext = reinterpret_cast<dztrader::ExtInstFrameHeader*>(frame.bytes.data() +
                                                                sizeof(dztrader::FrameHeader));
    if (terminate_instance_id) {
        const std::size_t id_len = std::min(instance_id.size(), sizeof(dztrader::InstanceId) - 1);
        if (id_len > 0) {
            std::memcpy(ext->instance_id, instance_id.data(), id_len);
        }
        ext->instance_id[id_len] = '\0';
    } else {
        std::memset(ext->instance_id, 'x', sizeof(dztrader::InstanceId));
    }
    ext->data_size = data_size.value_or(static_cast<uint32_t>(payload.size()));
    if (!payload.empty()) {
        std::memcpy(frame.bytes.data() + kExtInstFrameOverhead, payload.data(), payload.size());
    }
    return frame;
}

TEST(ExtInstFrameTest, ValidFrameExposesInstanceIdAndRawPayload) {
    // payload 含非法 UTF-8 字节与内嵌 NUL：校验层不拒绝也不改写，原样暴露
    const std::string payload =
        std::string("ab") + "\xFF\xFE" + std::string("\0mid", 4) + "\xE4\xB8";
    const auto frame = build_ext_inst_frame("stg_alpha", payload);
    const auto check = check_ext_inst_frame(frame.bytes.data(), true);

    ASSERT_EQ(check.status, ExtInstFrameStatus::Ok);
    ASSERT_NE(check.instance_id, nullptr);
    EXPECT_EQ(std::string_view(check.instance_id, check.instance_id_length), "stg_alpha");
    EXPECT_EQ(check.instance_id_length, 9u);
    EXPECT_EQ(check.data_size, static_cast<uint32_t>(payload.size()));
    ASSERT_NE(check.payload, nullptr);
    EXPECT_EQ(check.payload, frame.bytes.data() + kExtInstFrameOverhead);
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(check.payload), check.data_size),
              std::string_view(payload));
}

TEST(ExtInstFrameTest, AcceptsZeroPayloadFrameAtExactOverhead) {
    // frame_size 恰等于扩展头开销是合法空 payload 帧（0 字节内容）
    const auto frame = build_ext_inst_frame("stg_zero", "");
    const auto check = check_ext_inst_frame(frame.bytes.data(), true);
    ASSERT_EQ(check.status, ExtInstFrameStatus::Ok);
    EXPECT_EQ(check.data_size, 0u);
    EXPECT_EQ(std::string_view(check.instance_id, check.instance_id_length), "stg_zero");
    EXPECT_EQ(check.payload, frame.bytes.data() + kExtInstFrameOverhead);
}

TEST(ExtInstFrameTest, HonoursDataSizeWithinFrameBound) {
    // frame_size 允许 8 字节 payload，但只取 data_size=3 字节；校验不读取尾部 padding
    const auto frame = build_ext_inst_frame("stg_a", "abcdefgh", std::nullopt, 3u);
    const auto check = check_ext_inst_frame(frame.bytes.data(), true);
    ASSERT_EQ(check.status, ExtInstFrameStatus::Ok);
    EXPECT_EQ(check.data_size, 3u);
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(check.payload), check.data_size),
              "abc");
}

TEST(ExtInstFrameTest, AcceptsInstanceIdOfMaxTerminatedLength) {
    const std::string id(63, 'a');
    const auto frame = build_ext_inst_frame(id, "ok");
    const auto check = check_ext_inst_frame(frame.bytes.data(), true);
    ASSERT_EQ(check.status, ExtInstFrameStatus::Ok);
    EXPECT_EQ(check.instance_id_length, 63u);
    EXPECT_EQ(std::string_view(check.instance_id, check.instance_id_length), id);
}

TEST(ExtInstFrameTest, RejectsFrameShorterThanExtOverhead) {
    // frame_size 比扩展头开销少 1 字节；扩展头字段不得被读取
    {
        const auto frame =
            build_ext_inst_frame("stg", "abc", static_cast<uint32_t>(kExtInstFrameOverhead - 1));
        const auto check = check_ext_inst_frame(frame.bytes.data(), true);
        EXPECT_EQ(check.status, ExtInstFrameStatus::FrameTooShort);
        EXPECT_EQ(check.data_size, 0u);
        EXPECT_EQ(check.instance_id, nullptr);
        EXPECT_EQ(check.instance_id_length, 0u);
        EXPECT_EQ(check.payload, nullptr);
    }
    // 仅帧头（无扩展头空间）
    {
        auto frame = build_ext_inst_frame("stg", "");
        frame.bytes.resize(sizeof(dztrader::FrameHeader));
        reinterpret_cast<dztrader::FrameHeader*>(frame.bytes.data())->frame_size =
            static_cast<uint32_t>(sizeof(dztrader::FrameHeader));
        const auto check = check_ext_inst_frame(frame.bytes.data(), false);
        EXPECT_EQ(check.status, ExtInstFrameStatus::FrameTooShort);
    }
}

TEST(ExtInstFrameTest, RejectsDataSizeBeyondFrameEnd) {
    const auto frame = build_ext_inst_frame("stg_a", "abc", std::nullopt, 4u);
    const auto check = check_ext_inst_frame(frame.bytes.data(), true);
    EXPECT_EQ(check.status, ExtInstFrameStatus::PayloadOutOfFrame);
    EXPECT_EQ(check.data_size, 4u);
    EXPECT_EQ(check.instance_id, nullptr);
    EXPECT_EQ(check.payload, nullptr);
}

TEST(ExtInstFrameTest, RejectsInstanceIdWithoutTerminator) {
    const auto frame =
        build_ext_inst_frame(std::string(64, 'x'), "abc", std::nullopt, std::nullopt, false);
    for (const bool require_non_empty : {true, false}) {
        const auto check = check_ext_inst_frame(frame.bytes.data(), require_non_empty);
        EXPECT_EQ(check.status, ExtInstFrameStatus::InstanceIdNotTerminated);
        EXPECT_EQ(check.instance_id_length, sizeof(dztrader::InstanceId));
        EXPECT_NE(check.instance_id, nullptr);
        EXPECT_EQ(check.payload, nullptr);
    }
}

TEST(ExtInstFrameTest, EmptyInstanceIdHonoursRequireFlag) {
    const auto frame = build_ext_inst_frame("", "abc");

    // 主进程 / dzweb 语义：空 instance_id 判坏帧
    const auto strict = check_ext_inst_frame(frame.bytes.data(), true);
    EXPECT_EQ(strict.status, ExtInstFrameStatus::InstanceIdEmpty);
    EXPECT_EQ(strict.instance_id_length, 0u);
    EXPECT_NE(strict.instance_id, nullptr);
    EXPECT_EQ(strict.payload, nullptr);

    // SDK 分发层 / 引擎语义：空 instance_id 不判坏帧，payload 照常暴露
    const auto lenient = check_ext_inst_frame(frame.bytes.data(), false);
    ASSERT_EQ(lenient.status, ExtInstFrameStatus::Ok);
    EXPECT_EQ(lenient.instance_id_length, 0u);
    ASSERT_NE(lenient.payload, nullptr);
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(lenient.payload), lenient.data_size),
              "abc");
}

TEST(ExtInstFrameTest, PreservesCheckOrderForMultipleDefects) {
    // 同时 data_size 越帧 + instance_id 未终止：按历史口径先判 payload_out_of_frame
    const auto frame = build_ext_inst_frame(std::string(64, 'x'), "abc", std::nullopt, 99u, false);
    const auto check = check_ext_inst_frame(frame.bytes.data(), true);
    EXPECT_EQ(check.status, ExtInstFrameStatus::PayloadOutOfFrame);
    EXPECT_EQ(check.data_size, 99u);
}

}  // namespace
