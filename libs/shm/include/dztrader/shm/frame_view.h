#ifndef DZTRADER_SHM_FRAME_VIEW_H_
#define DZTRADER_SHM_FRAME_VIEW_H_

#include <cstddef>
#include <cstdint>
#include <dztrader/structs.h>

namespace dztrader::shm {

class FrameView {
    const std::byte* frame_;

public:
    explicit FrameView(const std::byte* frame) noexcept
        : frame_(frame) {}

    const dztrader::FrameHeader& header() const noexcept {
        return *reinterpret_cast<const dztrader::FrameHeader*>(frame_);
    }

    dztrader::FrameType type() const noexcept { return header().frame_type; }

    uint32_t frame_size() const noexcept { return header().frame_size; }

    template <typename T>
    const T& payload() const noexcept {
        static_assert(sizeof(T) % 8 == 0);
        return *reinterpret_cast<const T*>(frame_ + sizeof(dztrader::FrameHeader));
    }

    const dztrader::ExtInstFrameHeader& ext_inst_header() const noexcept {
        return *reinterpret_cast<const dztrader::ExtInstFrameHeader*>(
            frame_ + sizeof(dztrader::FrameHeader));
    }

    const std::byte* ext_inst_payload() const noexcept {
        return frame_ + sizeof(dztrader::FrameHeader) + sizeof(dztrader::ExtInstFrameHeader);
    }

    uint32_t ext_inst_payload_size() const noexcept { return ext_inst_header().data_size; }

    const char* ext_inst_id() const noexcept { return ext_inst_header().instance_id; }

    const dztrader::ExtFrameHeader& ext_header() const noexcept {
        return *reinterpret_cast<const dztrader::ExtFrameHeader*>(frame_ +
                                                                  sizeof(dztrader::FrameHeader));
    }

    const std::byte* ext_payload() const noexcept {
        return frame_ + sizeof(dztrader::FrameHeader) + sizeof(dztrader::ExtFrameHeader);
    }

    uint32_t ext_payload_size() const noexcept { return ext_header().data_size; }
};

}  // namespace dztrader::shm

#endif  // DZTRADER_SHM_FRAME_VIEW_H_
