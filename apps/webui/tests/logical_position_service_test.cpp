/**
 * @file logical_position_service_test.cpp
 * @brief 策略逻辑持仓本地镜像与启动全量同步屏障的单元测试（#1124，契约 strategy
 *        「策略逻辑持仓镜像与同步」/「dztrader::FRAME_SET_LOGICAL_POSITION」/
 *        「dztrader::FRAME_RTN_LOGICAL_POSITIONS」）。
 *
 * 覆盖：basic 帧解码（短帧拒绝、定长字段有界读取）、共享纯逻辑语义与聚合、
 * 启动同步屏障（缓冲 / 全量替换 + 按序重放 / 重复全量忽略 / 非法全量不破坏状态 /
 * 空镜像就绪）、5 秒重试（假调度器）、策略进程退出清理（状态 / 配置移除 / 同步后清理 /
 * 重注册不误清）、以及经 `FrameRouter` 的 basic 与 ext JSON 帧路由。
 */

#include "logical_position_service.h"

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/core_struct.h>
#include <dztrader/platform/logical_position.h>
#include <dztrader/platform/process.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/structs.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "frame_router.h"
#include "process_mirror.h"

namespace dztrader::webui {
namespace {

using EntryKey = std::tuple<std::string, std::string, std::string, dztrader::LargeVolume>;
using AggregateKey = std::tuple<std::string, std::string, dztrader::LargeVolume>;
using SnapshotRow = std::tuple<std::string, std::string, std::string, dztrader::LargeVolume>;

/// 可控假重试调度器：记录每次安排的延迟，由用例决定何时「到点」。
class FakeScheduler {
public:
    LogicalPositionService::RetryScheduler scheduler() {
        return [this](int delay_ms, std::function<void()> on_retry) {
            delays_.push_back(delay_ms);
            pending_.push_back(std::move(on_retry));
        };
    }

    /// 触发第 index 个已安排的回调（按安排顺序；越界忽略）。
    void fire(std::size_t index) {
        if (index >= pending_.size()) {
            return;
        }
        auto cb = std::move(pending_[index]);
        pending_[index] = nullptr;
        if (cb) {
            cb();
        }
    }

    [[nodiscard]] std::size_t scheduled() const noexcept { return delays_.size(); }
    [[nodiscard]] const std::vector<int>& delays() const noexcept { return delays_; }

private:
    std::vector<int> delays_;
    std::vector<std::function<void()>> pending_;
};

/// 服务 + 真实默认 ProcessMirror + 计数查询发送器 + 假调度器。
struct Harness {
    ProcessMirror mirror;
    int queries = 0;
    FakeScheduler scheduler;
    LogicalPositionService service;

    Harness()
        : service(mirror, [this]() { ++queries; }, scheduler.scheduler()) {}
};

std::vector<EntryKey> keys_of(const std::vector<platform::LogicalPositionEntry>& entries) {
    std::vector<EntryKey> result;
    result.reserve(entries.size());
    for (const auto& entry : entries) {
        result.emplace_back(entry.strategy_id, entry.account_id, entry.instrument_id,
                            entry.net_volume);
    }
    return result;
}

std::vector<AggregateKey> keys_of(const std::vector<platform::LogicalPositionAggregate>& entries) {
    std::vector<AggregateKey> result;
    result.reserve(entries.size());
    for (const auto& entry : entries) {
        result.emplace_back(entry.account_id, entry.instrument_id, entry.net_volume);
    }
    return result;
}

template <std::size_t N>
void write_field(char (&field)[N], std::string_view text) {
    std::memset(field, 0, N);
    const std::size_t len = std::min(text.size(), N - 1);
    std::memcpy(field, text.data(), len);
}

dztrader::LogicalPosition make_pos(std::string_view strategy_id,
                                   std::string_view account_id,
                                   std::string_view instrument_id,
                                   dztrader::LargeVolume net_volume) {
    dztrader::LogicalPosition pos{};
    write_field(pos.account_id, account_id);
    write_field(pos.instrument_id, instrument_id);
    write_field(pos.strategy_id, strategy_id);
    pos.net_volume = net_volume;
    return pos;
}

std::vector<std::byte> make_basic_frame(
    const dztrader::LogicalPosition& pos,
    std::uint32_t frame_size = static_cast<std::uint32_t>(sizeof(dztrader::FrameHeader) +
                                                          sizeof(dztrader::LogicalPosition))) {
    std::vector<std::byte> bytes(sizeof(dztrader::FrameHeader) + sizeof(dztrader::LogicalPosition),
                                 std::byte{0});
    dztrader::FrameHeader header{};
    header.frame_size = frame_size;
    header.frame_type = dztrader::FRAME_SET_LOGICAL_POSITION;
    std::memcpy(bytes.data(), &header, sizeof(header));
    std::memcpy(bytes.data() + sizeof(dztrader::FrameHeader), &pos, sizeof(pos));
    return bytes;
}

std::vector<std::byte> make_ext_raw_frame(dztrader::FrameType type, std::string_view payload) {
    const auto unpadded = static_cast<std::uint32_t>(payload.size());
    const std::uint32_t padded = (unpadded + 7u) & ~7u;
    const std::size_t total =
        sizeof(dztrader::FrameHeader) + sizeof(dztrader::ExtFrameHeader) + padded;
    std::vector<std::byte> bytes(total, std::byte{0});
    dztrader::FrameHeader header{};
    header.frame_size = static_cast<std::uint32_t>(total);
    header.frame_type = type;
    std::memcpy(bytes.data(), &header, sizeof(header));
    dztrader::ExtFrameHeader ext{};
    ext.data_size = unpadded;
    std::memcpy(bytes.data() + sizeof(dztrader::FrameHeader), &ext, sizeof(ext));
    if (!payload.empty()) {
        std::memcpy(bytes.data() + sizeof(dztrader::FrameHeader) + sizeof(dztrader::ExtFrameHeader),
                    payload.data(), payload.size());
    }
    return bytes;
}

std::vector<std::byte> make_ext_json_frame(dztrader::FrameType type,
                                           const nlohmann::json& payload) {
    return make_ext_raw_frame(type, payload.dump());
}

nlohmann::json snapshot_payload(std::initializer_list<SnapshotRow> rows) {
    nlohmann::json positions = nlohmann::json::array();
    for (const auto& [strategy_id, account_id, instrument_id, net_volume] : rows) {
        positions.push_back(nlohmann::json{{"strategy_id", strategy_id},
                                           {"account_id", account_id},
                                           {"instrument_id", instrument_id},
                                           {"net_volume", net_volume}});
    }
    return nlohmann::json{{"positions", std::move(positions)}};
}

nlohmann::json strategy_configs(std::initializer_list<std::string> strategy_ids,
                                std::initializer_list<std::string> other_names = {}) {
    nlohmann::json configs = nlohmann::json::object();
    for (const auto& id : strategy_ids) {
        configs[id] = nlohmann::json{{"category", "strategy"}};
    }
    for (const auto& name : other_names) {
        configs[name] = nlohmann::json{{"category", "md"}};
    }
    return configs;
}

nlohmann::json status_payload(const std::string& name, platform::ChildState state) {
    return nlohmann::json{{"name", name}, {"state", state}, {"pid", 0}};
}

platform::ProcessStatus make_status(std::string name, platform::ChildState state) {
    platform::ProcessStatus status;
    status.name = std::move(name);
    status.state = state;
    return status;
}

void set_position(LogicalPositionService& service,
                  std::string strategy_id,
                  std::string account_id,
                  std::string instrument_id,
                  dztrader::LargeVolume net_volume) {
    service.on_set_logical_position(platform::LogicalPositionEntry{
        std::move(strategy_id), std::move(account_id), std::move(instrument_id), net_volume});
}

// ===== 解码 =====

TEST(LogicalPositionServiceTest, DecodesBasicFrameFields) {
    const auto bytes = make_basic_frame(make_pos("stg_alpha", "acc_1", "rb2601", -3));
    const auto entry = parse_logical_position_frame(shm::FrameView(bytes.data()));
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry->strategy_id, "stg_alpha");
    EXPECT_EQ(entry->account_id, "acc_1");
    EXPECT_EQ(entry->instrument_id, "rb2601");
    EXPECT_EQ(entry->net_volume, -3);
}

TEST(LogicalPositionServiceTest, RejectsShortBasicFrame) {
    const auto pos = make_pos("stg_alpha", "acc_1", "rb2601", 1);
    const auto short_payload =
        make_basic_frame(pos, static_cast<std::uint32_t>(sizeof(dztrader::FrameHeader) +
                                                         sizeof(dztrader::LogicalPosition) - 8));
    EXPECT_FALSE(parse_logical_position_frame(shm::FrameView(short_payload.data())).has_value());
    const auto header_only = make_basic_frame(pos, sizeof(dztrader::FrameHeader));
    EXPECT_FALSE(parse_logical_position_frame(shm::FrameView(header_only.data())).has_value());
}

TEST(LogicalPositionServiceTest, ReadsFixedFieldsBoundedWithoutNul) {
    dztrader::LogicalPosition pos{};
    std::memset(pos.account_id, 'A', sizeof(pos.account_id));
    std::memset(pos.instrument_id, 'B', sizeof(pos.instrument_id));
    write_field(pos.strategy_id, "stg_b");
    pos.net_volume = 7;
    const auto bytes = make_basic_frame(pos);
    const auto entry = parse_logical_position_frame(shm::FrameView(bytes.data()));
    ASSERT_TRUE(entry.has_value());
    // 满容量无 NUL 时按容量截断，不越界读到相邻字段
    EXPECT_EQ(entry->account_id, std::string(sizeof(pos.account_id), 'A'));
    EXPECT_EQ(entry->instrument_id, std::string(sizeof(pos.instrument_id), 'B'));
    EXPECT_EQ(entry->strategy_id, "stg_b");
    EXPECT_EQ(entry->net_volume, 7);
}

// ===== 实时语义（同步完成后） =====

TEST(LogicalPositionServiceTest, AppliesIncrementalUpdatesAfterSync) {
    Harness h;
    h.service.on_rtn_logical_positions(snapshot_payload({}));
    ASSERT_TRUE(h.service.ready());
    ASSERT_EQ(h.service.size(), 0u);

    set_position(h.service, "stg_a", "acc_1", "rb2601", 2);
    EXPECT_EQ(keys_of(h.service.snapshot()),
              (std::vector<EntryKey>{{"stg_a", "acc_1", "rb2601", 2}}));

    // 覆盖赋值
    set_position(h.service, "stg_a", "acc_1", "rb2601", 5);
    EXPECT_EQ(keys_of(h.service.snapshot()),
              (std::vector<EntryKey>{{"stg_a", "acc_1", "rb2601", 5}}));

    set_position(h.service, "stg_a", "acc_1", "ag2601", 4);
    set_position(h.service, "stg_a", "acc_2", "rb2601", -1);
    // net_volume == 0 删除条目
    set_position(h.service, "stg_a", "acc_1", "rb2601", 0);
    EXPECT_EQ(
        keys_of(h.service.snapshot()),
        (std::vector<EntryKey>{{"stg_a", "acc_1", "ag2601", 4}, {"stg_a", "acc_2", "rb2601", -1}}));

    set_position(h.service, "stg_b", "acc_1", "ag2601", 7);
    // 空 account_id 清除该策略全部条目（instrument_id / net_volume 忽略）
    set_position(h.service, "stg_a", "", "ignored", 99);
    EXPECT_EQ(keys_of(h.service.snapshot()),
              (std::vector<EntryKey>{{"stg_b", "acc_1", "ag2601", 7}}));

    set_position(h.service, "stg_b", "acc_1", "rb2601", 3);
    set_position(h.service, "stg_b", "acc_2", "ag2601", -2);
    // 非空 account + 空 instrument 清除该策略该账户全部条目
    set_position(h.service, "stg_b", "acc_1", "", 123);
    EXPECT_EQ(keys_of(h.service.snapshot()),
              (std::vector<EntryKey>{{"stg_b", "acc_2", "ag2601", -2}}));
}

TEST(LogicalPositionServiceTest, AggregatesZeroSumKeysWithHandWrittenExpectations) {
    Harness h;
    h.service.on_rtn_logical_positions(snapshot_payload({}));
    ASSERT_TRUE(h.service.ready());

    set_position(h.service, "stg_a", "acc_1", "rb2601", 3);
    set_position(h.service, "stg_b", "acc_1", "rb2601", -3);  // 多空相消为 0 的键仍保留
    set_position(h.service, "stg_a", "acc_2", "ag2601", 2);
    set_position(h.service, "stg_b", "acc_2", "ag2601", 5);
    set_position(h.service, "stg_a", "acc_1", "ag2601", 1);

    const std::vector<EntryKey> expected_snapshot{
        {"stg_a", "acc_1", "ag2601", 1}, {"stg_a", "acc_1", "rb2601", 3},
        {"stg_a", "acc_2", "ag2601", 2}, {"stg_b", "acc_1", "rb2601", -3},
        {"stg_b", "acc_2", "ag2601", 5},
    };
    const std::vector<AggregateKey> expected_aggregate{
        {"acc_1", "ag2601", 1},
        {"acc_1", "rb2601", 0},
        {"acc_2", "ag2601", 7},
    };
    EXPECT_EQ(keys_of(h.service.snapshot()), expected_snapshot);
    EXPECT_EQ(keys_of(h.service.aggregate()), expected_aggregate);
}

TEST(LogicalPositionServiceTest, IgnoresEmptyOrInvalidStrategyId) {
    Harness h;
    h.service.on_rtn_logical_positions(snapshot_payload({}));
    ASSERT_TRUE(h.service.ready());
    set_position(h.service, "stg_a", "acc_1", "rb2601", 2);

    platform::LogicalPositionStore shared;
    for (const char* bad : {"", "bad id!", "_bad", "stg..a"}) {
        h.service.on_set_logical_position(
            platform::LogicalPositionEntry{bad, "acc_1", "rb2601", 9});
        EXPECT_FALSE(shared.apply(bad, "acc_1", "rb2601", 9));
        EXPECT_EQ(keys_of(h.service.snapshot()),
                  (std::vector<EntryKey>{{"stg_a", "acc_1", "rb2601", 2}}));
    }
    EXPECT_TRUE(h.service.ready());
}

// ===== 启动同步屏障 =====

TEST(LogicalPositionServiceTest, BuffersUntilSnapshotThenReplaysInOrder) {
    Harness h;
    EXPECT_FALSE(h.service.ready());
    EXPECT_TRUE(h.service.snapshot().empty());
    EXPECT_TRUE(h.service.aggregate().empty());

    set_position(h.service, "stg_a", "acc_1", "rb2601", 3);  // 覆盖快照
    set_position(h.service, "stg_b", "acc_2", "ag2601", 0);  // 删除快照条目
    set_position(h.service, "stg_a", "acc_1", "ag2601", 7);
    set_position(h.service, "stg_a", "acc_1", "", 0);        // 通配清掉该账户
    set_position(h.service, "stg_a", "acc_1", "rb2601", 9);  // 通配后重新写入
    EXPECT_FALSE(h.service.ready());
    EXPECT_EQ(h.service.size(), 0u);
    EXPECT_TRUE(h.service.snapshot().empty());

    h.service.on_rtn_logical_positions(snapshot_payload({
        SnapshotRow{"stg_a", "acc_1", "rb2601", 1},
        SnapshotRow{"stg_b", "acc_2", "ag2601", 2},
        SnapshotRow{"stg_c", "acc_3", "cu2601", -4},
    }));
    ASSERT_TRUE(h.service.ready());
    // 快照整体替换 + 缓冲按到达序重放：stg_b 被删除、stg_a acc_1 先清后写、stg_c 保留
    EXPECT_EQ(
        keys_of(h.service.snapshot()),
        (std::vector<EntryKey>{{"stg_a", "acc_1", "rb2601", 9}, {"stg_c", "acc_3", "cu2601", -4}}));
}

TEST(LogicalPositionServiceTest, IgnoresRepeatedSnapshotAfterSync) {
    Harness h;
    h.service.on_rtn_logical_positions(snapshot_payload({
        SnapshotRow{"stg_a", "acc_1", "rb2601", 5},
    }));
    ASSERT_TRUE(h.service.ready());

    h.service.on_rtn_logical_positions(snapshot_payload({
        SnapshotRow{"stg_z", "acc_9", "au2601", -8},
    }));
    EXPECT_TRUE(h.service.ready());
    EXPECT_EQ(keys_of(h.service.snapshot()),
              (std::vector<EntryKey>{{"stg_a", "acc_1", "rb2601", 5}}));

    // 同步完成后非法全量帧同样被忽略，不回滚状态
    h.service.on_rtn_logical_positions(nlohmann::json::object());
    EXPECT_TRUE(h.service.ready());
    EXPECT_EQ(keys_of(h.service.snapshot()),
              (std::vector<EntryKey>{{"stg_a", "acc_1", "rb2601", 5}}));
}

TEST(LogicalPositionServiceTest, RejectsInvalidSnapshotKeepsBufferAndNotReady) {
    Harness h;
    set_position(h.service, "stg_a", "acc_1", "rb2601", 5);

    const std::vector<nlohmann::json> invalid_payloads = {
        nlohmann::json::array(),
        nlohmann::json::object(),
        nlohmann::json{{"positions", "not-an-array"}},
        snapshot_payload({SnapshotRow{"stg_a", "acc_1", "rb2601", 0}}),
        nlohmann::json{{"positions", nlohmann::json::array({
                                         nlohmann::json{{"strategy_id", "stg_a"},
                                                        {"account_id", "acc_1"},
                                                        {"instrument_id", "rb2601"},
                                                        {"net_volume", 1}},
                                         nlohmann::json{{"strategy_id", "stg_a"},
                                                        {"account_id", "acc_1"},
                                                        {"instrument_id", "rb2601"},
                                                        {"net_volume", 2}},
                                     })}},
        snapshot_payload({SnapshotRow{"bad id!", "acc_1", "rb2601", 1}}),
        snapshot_payload({SnapshotRow{"stg_a", "", "rb2601", 1}}),
    };
    for (const auto& payload : invalid_payloads) {
        h.service.on_rtn_logical_positions(payload);
        EXPECT_FALSE(h.service.ready());
        EXPECT_EQ(h.service.size(), 0u);
    }

    // 非法全量帧不丢缓冲：随后合法全量帧仍能完成同步并重放
    h.service.on_rtn_logical_positions(snapshot_payload({
        SnapshotRow{"stg_b", "acc_2", "ag2601", -2},
    }));
    ASSERT_TRUE(h.service.ready());
    EXPECT_EQ(
        keys_of(h.service.snapshot()),
        (std::vector<EntryKey>{{"stg_a", "acc_1", "rb2601", 5}, {"stg_b", "acc_2", "ag2601", -2}}));
}

TEST(LogicalPositionServiceTest, EmptySnapshotIsValidReadyState) {
    Harness h;
    h.service.on_rtn_logical_positions(snapshot_payload({}));
    EXPECT_TRUE(h.service.ready());
    EXPECT_EQ(h.service.size(), 0u);
    EXPECT_TRUE(h.service.snapshot().empty());
    EXPECT_TRUE(h.service.aggregate().empty());

    // 就绪空镜像之后增量直接生效
    set_position(h.service, "stg_a", "acc_1", "rb2601", 1);
    EXPECT_EQ(keys_of(h.service.snapshot()),
              (std::vector<EntryKey>{{"stg_a", "acc_1", "rb2601", 1}}));
}

// ===== 5 秒重试 =====

TEST(LogicalPositionServiceTest, RetriesQueryEveryFiveSecondsUntilSnapshot) {
    EXPECT_EQ(kLogicalPositionSyncRetryMs, 5000);
    Harness h;
    h.service.begin_sync();
    ASSERT_EQ(h.scheduler.scheduled(), 1u);
    EXPECT_EQ(h.scheduler.delays()[0], 5000);
    EXPECT_EQ(h.queries, 0);
    EXPECT_FALSE(h.service.ready());

    h.scheduler.fire(0);
    EXPECT_EQ(h.queries, 1);
    EXPECT_FALSE(h.service.ready());
    ASSERT_EQ(h.scheduler.scheduled(), 2u);
    EXPECT_EQ(h.scheduler.delays()[1], 5000);

    h.scheduler.fire(1);
    EXPECT_EQ(h.queries, 2);
    ASSERT_EQ(h.scheduler.scheduled(), 3u);
    EXPECT_EQ(h.scheduler.delays()[2], 5000);

    h.service.on_rtn_logical_positions(snapshot_payload({}));
    ASSERT_TRUE(h.service.ready());
    const std::size_t scheduled_before = h.scheduler.scheduled();
    // 已挂起的重试回调在同步完成后不再发查询也不再重排
    h.scheduler.fire(2);
    EXPECT_EQ(h.queries, 2);
    EXPECT_EQ(h.scheduler.scheduled(), scheduled_before);
}

TEST(LogicalPositionServiceTest, BeginSyncIsIdempotent) {
    Harness h;
    h.service.begin_sync();
    h.service.begin_sync();
    h.service.begin_sync();
    EXPECT_EQ(h.scheduler.scheduled(), 1u);
    EXPECT_EQ(h.queries, 0);

    h.service.on_rtn_logical_positions(snapshot_payload({}));
    ASSERT_TRUE(h.service.ready());
    const std::size_t scheduled_before = h.scheduler.scheduled();
    h.service.begin_sync();
    EXPECT_EQ(h.scheduler.scheduled(), scheduled_before);
    h.scheduler.fire(0);
    EXPECT_EQ(h.queries, 0);
}

TEST(LogicalPositionServiceTest, WithoutRetrySchedulerBeginSyncIsNoop) {
    ProcessMirror mirror;
    int queries = 0;
    LogicalPositionService service(mirror, [&queries]() { ++queries; });
    EXPECT_NO_THROW(service.begin_sync());
    EXPECT_EQ(queries, 0);
    EXPECT_FALSE(service.ready());
    service.on_rtn_logical_positions(snapshot_payload({}));
    EXPECT_TRUE(service.ready());
}

// ===== 进程退出清理 =====

TEST(LogicalPositionServiceTest, ClearsStrategyEntriesOnNonRunningStatus) {
    Harness h;
    h.service.on_rtn_logical_positions(snapshot_payload({}));
    set_position(h.service, "stg_a", "acc_1", "rb2601", 2);
    set_position(h.service, "stg_a", "acc_1", "ag2601", 3);
    set_position(h.service, "stg_b", "acc_1", "rb2601", 4);

    // Running 保留
    h.service.on_process_status(status_payload("stg_a", platform::ChildState::Running));
    EXPECT_EQ(h.service.size(), 3u);

    for (const auto state : {platform::ChildState::Stopped, platform::ChildState::Crashed,
                             platform::ChildState::Starting, platform::ChildState::Stopping}) {
        set_position(h.service, "stg_a", "acc_1", "rb2601", 2);
        set_position(h.service, "stg_a", "acc_2", "ag2601", 3);
        h.service.on_process_status(status_payload("stg_a", state));
        EXPECT_EQ(keys_of(h.service.snapshot()),
                  (std::vector<EntryKey>{{"stg_b", "acc_1", "rb2601", 4}}));
    }
}

TEST(LogicalPositionServiceTest, IgnoresMalformedProcessStatus) {
    Harness h;
    h.service.on_rtn_logical_positions(snapshot_payload({}));
    set_position(h.service, "stg_a", "acc_1", "rb2601", 2);

    const std::vector<nlohmann::json> malformed = {
        nlohmann::json::object(),
        nlohmann::json{{"name", "stg_a"}},
        nlohmann::json{{"name", "stg_a"}, {"state", "BogusState"}, {"pid", 0}},
        nlohmann::json{{"name", "stg_a"}, {"state", "Stopped"}},
    };
    for (const auto& payload : malformed) {
        EXPECT_NO_THROW(h.service.on_process_status(payload));
        EXPECT_EQ(keys_of(h.service.snapshot()),
                  (std::vector<EntryKey>{{"stg_a", "acc_1", "rb2601", 2}}));
    }
}

TEST(LogicalPositionServiceTest, ClearsOnProcessConfigRemoval) {
    Harness h;
    h.service.on_rtn_logical_positions(snapshot_payload({}));
    set_position(h.service, "stg_a", "acc_1", "rb2601", 2);
    set_position(h.service, "stg_b", "acc_1", "rb2601", 3);

    // 首份配置仅记录策略集
    h.service.on_process_config(strategy_configs({"stg_a", "stg_b"}, {"dzmd_ctp"}));
    EXPECT_EQ(h.service.size(), 2u);

    // 策略条目消失 → 清除该策略；其它策略保留
    h.service.on_process_config(strategy_configs({"stg_b"}, {"dzmd_ctp"}));
    EXPECT_EQ(keys_of(h.service.snapshot()),
              (std::vector<EntryKey>{{"stg_b", "acc_1", "rb2601", 3}}));

    // 非策略条目消失不误清；非法配置载荷忽略
    h.service.on_process_config(strategy_configs({"stg_b"}));
    EXPECT_EQ(keys_of(h.service.snapshot()),
              (std::vector<EntryKey>{{"stg_b", "acc_1", "rb2601", 3}}));
    h.service.on_process_config(nlohmann::json::array());
    EXPECT_EQ(keys_of(h.service.snapshot()),
              (std::vector<EntryKey>{{"stg_b", "acc_1", "rb2601", 3}}));

    // 策略重新出现后再消失仍按实时清理
    set_position(h.service, "stg_a", "acc_1", "rb2601", 2);
    h.service.on_process_config(strategy_configs({"stg_a", "stg_b"}));
    EXPECT_EQ(h.service.size(), 2u);
    h.service.on_process_config(strategy_configs({"stg_b"}));
    EXPECT_EQ(keys_of(h.service.snapshot()),
              (std::vector<EntryKey>{{"stg_b", "acc_1", "rb2601", 3}}));
}

TEST(LogicalPositionServiceTest, ClearsUnregisteredStrategyOnSyncedConfig) {
    Harness h;
    // 真实帧序：RTN_LOGICAL_POSITIONS 先于 RTN_PROCESS_CONFIG 到达，同步完成时还没有配置帧；
    // 随后首次全量配置里已缺 stg_ghost → 视为已移除并清除。
    h.service.on_rtn_logical_positions(snapshot_payload({
        SnapshotRow{"stg_ghost", "acc_1", "rb2601", 4},
        SnapshotRow{"stg_live", "acc_1", "rb2601", 2},
    }));
    ASSERT_TRUE(h.service.ready());
    h.service.on_process_config(strategy_configs({"stg_live"}));
    EXPECT_EQ(keys_of(h.service.snapshot()),
              (std::vector<EntryKey>{{"stg_live", "acc_1", "rb2601", 2}}));
}

TEST(LogicalPositionServiceTest, SyncCompletionClearsNonRunningRemovedAndKeepsUnknown) {
    Harness h;
    h.mirror.update_status("stg_stopped",
                           make_status("stg_stopped", platform::ChildState::Stopped));
    h.mirror.update_status("stg_running",
                           make_status("stg_running", platform::ChildState::Running));

    // 同步期间策略被移除：先含后不含 → 记入待清理集合
    h.service.on_process_config(strategy_configs({"stg_removed", "stg_kept"}));
    h.service.on_process_config(strategy_configs({"stg_kept"}));

    set_position(h.service, "stg_stopped", "acc_1", "rb2601", 2);
    set_position(h.service, "stg_running", "acc_1", "rb2601", 5);
    set_position(h.service, "stg_unknown", "acc_1", "rb2601", 2);
    set_position(h.service, "stg_kept", "acc_1", "rb2601", 3);
    // 同步期间非 Running 状态到达：镜像为空无副作用，状态镜像已由 ProcessDomainService 更新
    h.service.on_process_status(status_payload("stg_stopped", platform::ChildState::Stopped));
    EXPECT_FALSE(h.service.ready());
    EXPECT_EQ(h.service.size(), 0u);

    h.service.on_rtn_logical_positions(snapshot_payload({
        SnapshotRow{"stg_stopped", "acc_1", "rb2601", 1},
        SnapshotRow{"stg_unknown", "acc_1", "rb2601", 2},
        SnapshotRow{"stg_kept", "acc_1", "rb2601", 3},
        SnapshotRow{"stg_removed", "acc_1", "rb2601", 4},
    }));
    ASSERT_TRUE(h.service.ready());
    // stg_stopped（非 Running）与 stg_removed（配置移除）被清；stg_running 保留；
    // stg_unknown 在状态镜像里查不到 → 不误清
    EXPECT_EQ(keys_of(h.service.snapshot()),
              (std::vector<EntryKey>{{"stg_kept", "acc_1", "rb2601", 3},
                                     {"stg_running", "acc_1", "rb2601", 5},
                                     {"stg_unknown", "acc_1", "rb2601", 2}}));
}

TEST(LogicalPositionServiceTest, ReRegisteredStrategySurvivesPendingRemoval) {
    Harness h;
    h.service.on_process_config(strategy_configs({"stg_a"}));
    h.service.on_process_config(strategy_configs({}));         // 同步期间消失 → 待清理
    h.service.on_process_config(strategy_configs({"stg_a"}));  // 重新出现 → 移出待清理集合
    set_position(h.service, "stg_a", "acc_1", "rb2601", 6);

    h.service.on_rtn_logical_positions(snapshot_payload({}));
    ASSERT_TRUE(h.service.ready());
    EXPECT_EQ(keys_of(h.service.snapshot()),
              (std::vector<EntryKey>{{"stg_a", "acc_1", "rb2601", 6}}));
}

// ===== 帧路由 =====

TEST(LogicalPositionServiceTest, RoutesBasicFrameAndSnapshotThroughFrameRouter) {
    ProcessMirror mirror;
    int queries = 0;
    FakeScheduler scheduler;
    auto service = std::make_shared<LogicalPositionService>(
        mirror, [&queries]() { ++queries; }, scheduler.scheduler());
    FrameRouter router([](std::function<void()> f) { f(); });
    register_logical_position_routes(router, service);

    const auto set_frame = make_basic_frame(make_pos("stg_a", "acc_1", "rb2601", 2));
    router.dispatch(shm::FrameView(set_frame.data()));
    EXPECT_FALSE(service->ready());
    EXPECT_EQ(service->size(), 0u);

    const auto snapshot_frame =
        make_ext_json_frame(dztrader::FRAME_RTN_LOGICAL_POSITIONS,
                            snapshot_payload({SnapshotRow{"stg_b", "acc_2", "ag2601", -4}}));
    router.dispatch(shm::FrameView(snapshot_frame.data()));
    ASSERT_TRUE(service->ready());
    EXPECT_EQ(
        keys_of(service->snapshot()),
        (std::vector<EntryKey>{{"stg_a", "acc_1", "rb2601", 2}, {"stg_b", "acc_2", "ag2601", -4}}));

    const auto live_frame = make_basic_frame(make_pos("stg_b", "acc_2", "ag2601", 0));
    router.dispatch(shm::FrameView(live_frame.data()));
    EXPECT_EQ(keys_of(service->snapshot()),
              (std::vector<EntryKey>{{"stg_a", "acc_1", "rb2601", 2}}));
}

TEST(LogicalPositionServiceTest, DropsShortInvalidAndMalformedFramesThroughRouter) {
    ProcessMirror mirror;
    int queries = 0;
    FakeScheduler scheduler;
    auto service = std::make_shared<LogicalPositionService>(
        mirror, [&queries]() { ++queries; }, scheduler.scheduler());
    FrameRouter router([](std::function<void()> f) { f(); });
    register_logical_position_routes(router, service);

    const auto short_frame =
        make_basic_frame(make_pos("stg_a", "acc_1", "rb2601", 2),
                         static_cast<std::uint32_t>(sizeof(dztrader::FrameHeader) +
                                                    sizeof(dztrader::LogicalPosition) - 8));
    EXPECT_NO_THROW(router.dispatch(shm::FrameView(short_frame.data())));

    const auto bad_strategy_frame = make_basic_frame(make_pos("bad id!", "acc_1", "rb2601", 2));
    EXPECT_NO_THROW(router.dispatch(shm::FrameView(bad_strategy_frame.data())));

    const auto malformed_json_frame =
        make_ext_raw_frame(dztrader::FRAME_RTN_LOGICAL_POSITIONS, R"({"positions": [)");
    EXPECT_NO_THROW(router.dispatch(shm::FrameView(malformed_json_frame.data())));
    EXPECT_FALSE(service->ready());
    EXPECT_EQ(service->size(), 0u);

    const auto valid_snapshot =
        make_ext_json_frame(dztrader::FRAME_RTN_LOGICAL_POSITIONS, snapshot_payload({}));
    router.dispatch(shm::FrameView(valid_snapshot.data()));
    ASSERT_TRUE(service->ready());
    EXPECT_EQ(service->size(), 0u);

    const auto live_frame = make_basic_frame(make_pos("stg_a", "acc_1", "rb2601", 3));
    router.dispatch(shm::FrameView(live_frame.data()));
    EXPECT_EQ(keys_of(service->snapshot()),
              (std::vector<EntryKey>{{"stg_a", "acc_1", "rb2601", 3}}));
}

TEST(LogicalPositionServiceTest, PostsDecodedSetFrameToRouterPoster) {
    ProcessMirror mirror;
    int queries = 0;
    FakeScheduler scheduler;
    auto service = std::make_shared<LogicalPositionService>(
        mirror, [&queries]() { ++queries; }, scheduler.scheduler());
    service->on_rtn_logical_positions(snapshot_payload({}));
    ASSERT_TRUE(service->ready());

    std::vector<std::function<void()>> posted;
    FrameRouter router([&posted](std::function<void()> f) { posted.push_back(std::move(f)); });
    register_logical_position_routes(router, service);

    const auto short_frame =
        make_basic_frame(make_pos("stg_a", "acc_1", "rb2601", 2),
                         static_cast<std::uint32_t>(sizeof(dztrader::FrameHeader) +
                                                    sizeof(dztrader::LogicalPosition) - 8));
    router.dispatch(shm::FrameView(short_frame.data()));
    EXPECT_TRUE(posted.empty());

    const auto set_frame = make_basic_frame(make_pos("stg_a", "acc_1", "rb2601", 2));
    router.dispatch(shm::FrameView(set_frame.data()));
    ASSERT_EQ(posted.size(), 1u);
    EXPECT_EQ(service->size(), 0u);
    posted[0]();
    EXPECT_EQ(keys_of(service->snapshot()),
              (std::vector<EntryKey>{{"stg_a", "acc_1", "rb2601", 2}}));
}

}  // namespace
}  // namespace dztrader::webui
