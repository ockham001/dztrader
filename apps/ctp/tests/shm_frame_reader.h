#ifndef DZTRADER_CTP_TESTS_SHM_FRAME_READER_H_
#define DZTRADER_CTP_TESTS_SHM_FRAME_READER_H_

// td 会话层测试共用的 SHM 帧读取/解码工具（`td_position_lifecycle_test` /
// `td_place_order_validation_test`）。
//
// 为什么共享：两个测试都要「先建 `shm::Reader` 再从同一通道读帧断言写端行为」，
// 各写一份会漂移（unit-test-standard §5.4）。解码统一走生产读端同款 `shm::FrameView`
// （`type()` / `payload<T>()`），不手写 `reinterpret_cast<dztrader::FrameHeader>` + `memcpy`。
//
// **用法约束**：`Reader::create` 从创建时刻的写位置开始读，测试必须在首个被测写操作
// **之前**建好 Reader，否则「没有帧被写入」的断言会退化成空转（读到 0 帧恒真）。

#include <cstddef>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/reader.h>
#include <dztrader/structs.h>  // dztrader::FRAME_* / dztrader::PositionInfo / dztrader::TradeReport

namespace dztrader::test {

/// 读出自 `reader` 当前读位置以来的全部帧（header + payload 完整拷贝，写入顺序）。
inline std::vector<std::unique_ptr<std::byte[]>> read_frames(shm::Reader& reader) {
    std::vector<std::unique_ptr<std::byte[]>> frames;
    while (const std::byte* raw = reader.next_frame()) {
        const auto frame_size = shm::FrameView{raw}.header().frame_size;
        auto copy = std::make_unique<std::byte[]>(frame_size);
        std::memcpy(copy.get(), raw, frame_size);
        frames.push_back(std::move(copy));
    }
    return frames;
}

/// 帧副本里的持仓合约代码（`dztrader::FRAME_POSITION_INFO`，按出现顺序）。
inline std::vector<std::string> position_frame_instruments(
    const std::vector<std::unique_ptr<std::byte[]>>& frames) {
    std::vector<std::string> out;
    for (const auto& frame : frames) {
        const shm::FrameView view{frame.get()};
        if (view.type() != dztrader::FRAME_POSITION_INFO) continue;
        out.emplace_back(view.payload<dztrader::PositionInfo>().instrument_id);
    }
    return out;
}

/// 该合约该方向**最后一条** `dztrader::FRAME_POSITION_INFO` 快照；`nullopt` = 一帧都没推。
///
/// 为什么需要它（#582）：冻结是纯增量的绝对态推送，同一批帧里同一 (合约, 方向) 可能出现
/// 多次（预冻结 / 回报校正 / 释放）。断言「冻结此刻是多少」必须取最后一条，否则断言会
/// 绑在中间态上。返回 `nullopt` 同时给了「一帧都没推」这个可证伪面——调用方据此区分
/// 「冻结为 0」和「根本没有推送」。
inline std::optional<dztrader::PositionInfo> last_position_frame(
    const std::vector<std::unique_ptr<std::byte[]>>& frames,
    const std::string& instrument,
    dztrader::Direction dir) {
    std::optional<dztrader::PositionInfo> last;
    for (const auto& frame : frames) {
        const shm::FrameView view{frame.get()};
        if (view.type() != dztrader::FRAME_POSITION_INFO) continue;
        const dztrader::PositionInfo& pos = view.payload<dztrader::PositionInfo>();
        if (std::string(pos.instrument_id) == instrument && pos.direction == dir) {
            last = pos;
        }
    }
    return last;
}

/// 帧副本里的资金账户 id（`dztrader::FRAME_TRADING_ACCOUNT`，按出现顺序）。
inline std::vector<std::string> trading_account_frame_accounts(
    const std::vector<std::unique_ptr<std::byte[]>>& frames) {
    std::vector<std::string> out;
    for (const auto& frame : frames) {
        const shm::FrameView view{frame.get()};
        if (view.type() != dztrader::FRAME_TRADING_ACCOUNT) continue;
        out.emplace_back(view.payload<dztrader::TradingAccount>().account_id);
    }
    return out;
}

/// 帧副本里的成交合约代码（`dztrader::FRAME_TRADE_REPORT`，按出现顺序）。
inline std::vector<std::string> trade_frame_instruments(
    const std::vector<std::unique_ptr<std::byte[]>>& frames) {
    std::vector<std::string> out;
    for (const auto& frame : frames) {
        const shm::FrameView view{frame.get()};
        if (view.type() != dztrader::FRAME_TRADE_REPORT) continue;
        out.emplace_back(view.payload<dztrader::TradeReport>().instrument_id);
    }
    return out;
}

/// 帧副本里的委托合约代码（`dztrader::FRAME_ORDER_REPORT`，按出现顺序）。
inline std::vector<std::string> order_frame_instruments(
    const std::vector<std::unique_ptr<std::byte[]>>& frames) {
    std::vector<std::string> out;
    for (const auto& frame : frames) {
        const shm::FrameView view{frame.get()};
        if (view.type() != dztrader::FRAME_ORDER_REPORT) continue;
        out.emplace_back(view.payload<dztrader::OrderReport>().instrument_id);
    }
    return out;
}

}  // namespace dztrader::test

#endif  // DZTRADER_CTP_TESTS_SHM_FRAME_READER_H_
