/**
 * @file strategy_io_pipeline_test.cpp
 * @brief 策略 I/O 端到端链路：ShmManager UI 帧首层消费 -> 纯内存入队 -> 独立写线程落库，
 *        以及 release_all 最终排空 + 限时 flush 顺序。
 */
#include "scoped_home.h"
#include "shm_manager.h"
#include "strategy_io_writer.h"
#include "strategy_io_test_support.h"
#include "unreadable_file_guard.h"

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/path.h>
#include <dztrader/types.h>
#include <dztrader/platform/frame_codec.h>
#include <dztrader/platform/strategy_io.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/writer.h>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace dztrader::master {
namespace {

using platform::StrategyIoAvailability;
using platform::StrategyIoQueryResult;
using test::BlockingGate;
using test::wait_until;
using namespace std::chrono_literals;

int64_t now_epoch_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

ShmGlobalConfig make_default_shm_global() { return {.meta_file_size = 1 * 1024 * 1024}; }

class StrategyIoPipelineTest : public ::testing::Test {
protected:
    void SetUp() override {
        home_ = std::make_unique<dztrader::test::ScopedHome>("dz_strategy_io_pipeline_test");
        cfg_path_ = home_->home() / "dztraderd.json";
        std::ofstream(cfg_path_)
            << R"({"log":{},"master":{},"shm":{"meta_file_size":1048576,"event":{"page_size_mb":2,"preload_points":{},"check_interval_min":5,"check_pages":1,"check_bytes":0}}})";
        db_path_ = dztrader::paths::strategy_db();
        ASSERT_EQ(platform::ensure_strategy_db(db_path_).status,
                  platform::StrategyDbInitReport::Status::Created);
    }

    void TearDown() override {
        if (gate_) {
            gate_->release_now();
        }
        if (mgr_) {
            mgr_->release_all();
        }
        mgr_.reset();
        writer_.reset();
        home_.reset();
    }

    void create_shm_manager() {
        mgr_ = std::make_unique<ShmManager>(make_default_shm_global(), cfg_path_);
        if (writer_) {
            mgr_->set_strategy_io_writer(writer_.get());
        }
    }

    shm::MultiWriter create_writer(const std::string& name) {
        auto meta =
            shm::ChannelMeta::open_only(shm::channel_name("dzevent"), dztrader::paths::shm());
        return shm::MultiWriter::create(std::make_shared<shm::ChannelMeta>(std::move(meta)), name);
    }

    void write_io_frame(shm::MultiWriter& writer,
                        dztrader::FrameType type,
                        std::string_view strategy_id,
                        std::string_view payload) {
        ASSERT_TRUE(platform::write_ext_inst_raw(writer, type, strategy_id,
                                                 reinterpret_cast<const std::byte*>(payload.data()),
                                                 static_cast<uint32_t>(payload.size())));
    }

    void write_short_io_frame(shm::MultiWriter& writer) {
        std::byte* raw = writer.open_frame(dztrader::FRAME_UI_INPUT, 0);
        ASSERT_NE(raw, nullptr);
        writer.close_frame();
        writer.notify_subscribers();
    }

    void write_raw_io_frame(shm::MultiWriter& writer,
                            uint32_t payload_bytes,
                            const char* instance_id,
                            bool terminate,
                            uint32_t declared_data_size) {
        std::byte* raw = writer.open_frame(dztrader::FRAME_UI_INPUT, payload_bytes);
        ASSERT_NE(raw, nullptr);
        auto* ext = reinterpret_cast<dztrader::ExtInstFrameHeader*>(raw);
        if (terminate && instance_id != nullptr) {
            std::memset(ext->instance_id, 0, sizeof(dztrader::InstanceId));
            const std::size_t len =
                std::min(std::strlen(instance_id), sizeof(dztrader::InstanceId) - 1);
            std::memcpy(ext->instance_id, instance_id, len);
        } else {
            std::memset(ext->instance_id, 'x', sizeof(dztrader::InstanceId));
        }
        ext->data_size = declared_data_size;
        writer.close_frame();
        writer.notify_subscribers();
    }

    [[nodiscard]] StrategyIoQueryResult query(const std::string& strategy_id) const {
        return platform::query_strategy_io(db_path_, strategy_id, std::nullopt, 100);
    }

    std::unique_ptr<dztrader::test::ScopedHome> home_;
    std::filesystem::path cfg_path_;
    std::filesystem::path db_path_;
    std::unique_ptr<StrategyIoWriter> writer_;
    std::unique_ptr<ShmManager> mgr_;
    std::shared_ptr<BlockingGate> gate_;
};

shm::Reader create_reader(const std::string& name) {
    return shm::Reader::create(shm::channel_name("dzevent"), dztrader::paths::shm(), name);
}

std::vector<nlohmann::json> collect_no_instance_json_frames(shm::Reader& reader,
                                                            dztrader::FrameType type) {
    std::vector<nlohmann::json> frames;
    while (const auto* frame = reader.next_frame()) {
        shm::FrameView view(frame);
        if (view.type() != type) {
            continue;
        }
        const auto* data = reinterpret_cast<const char*>(view.ext_payload());
        frames.push_back(nlohmann::json::parse(data, data + view.ext_payload_size()));
    }
    return frames;
}

struct CapturedConsoleFrame {
    dztrader::FrameType type;
    nlohmann::json payload;
};

std::vector<CapturedConsoleFrame> collect_console_frames(shm::Reader& reader) {
    std::vector<CapturedConsoleFrame> frames;
    while (const auto* frame = reader.next_frame()) {
        shm::FrameView view(frame);
        const dztrader::FrameType type = view.type();
        if (type != dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG &&
            type != dztrader::FRAME_NOTIFY_UI) {
            continue;
        }
        const auto* data = reinterpret_cast<const char*>(view.ext_payload());
        frames.push_back({type, nlohmann::json::parse(data, data + view.ext_payload_size())});
    }
    return frames;
}

void write_set_console_config(shm::MultiWriter& writer, const nlohmann::json& payload) {
    ASSERT_TRUE(
        platform::write_ext_json(writer, dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG, payload));
}

void write_raw_set_console_config(shm::MultiWriter& writer, std::string_view raw) {
    ASSERT_TRUE(platform::write_ext_raw(writer, dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG,
                                        reinterpret_cast<const std::byte*>(raw.data()),
                                        static_cast<uint32_t>(raw.size())));
}

const nlohmann::json kDefaultConsoleJson = {{"max_rows_per_strategy", 5000},
                                            {"max_age_days", 30},
                                            {"max_total_rows", 100000},
                                            {"cleanup_interval_sec", 3600}};

TEST_F(StrategyIoPipelineTest, OutputAndInputFramesPersistDirectionStrategyIdAndTimestamp) {
    writer_ = std::make_unique<StrategyIoWriter>(db_path_);
    create_shm_manager();
    auto producer = create_writer("ui_producer");

    const int64_t before_ms = now_epoch_ms();
    write_io_frame(producer, dztrader::FRAME_OUTPUT_UI, "stg_alpha", "alpha output");
    write_io_frame(producer, dztrader::FRAME_UI_INPUT, "stg_beta", "beta input");
    mgr_->drain_event_channel();
    const int64_t after_ms = now_epoch_ms();
    ASSERT_TRUE(wait_until([this]() { return writer_->written_count() >= 2; }));

    const StrategyIoQueryResult alpha = query("stg_alpha");
    ASSERT_EQ(alpha.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(alpha.items.size(), 1u);
    EXPECT_EQ(alpha.items[0].strategy_id, "stg_alpha");
    EXPECT_EQ(alpha.items[0].direction, "out");
    EXPECT_GE(alpha.items[0].ts, before_ms);
    EXPECT_LE(alpha.items[0].ts, after_ms);
    EXPECT_EQ(alpha.items[0].content, "alpha output");

    const StrategyIoQueryResult beta = query("stg_beta");
    ASSERT_EQ(beta.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(beta.items.size(), 1u);
    EXPECT_EQ(beta.items[0].strategy_id, "stg_beta");
    EXPECT_EQ(beta.items[0].direction, "in");
    EXPECT_GE(beta.items[0].ts, before_ms);
    EXPECT_LE(beta.items[0].ts, after_ms);
    EXPECT_EQ(beta.items[0].content, "beta input");
}

TEST_F(StrategyIoPipelineTest, FramePayloadUsesDataSizeSanitizesUtf8AndKeepsEmbeddedNul) {
    writer_ = std::make_unique<StrategyIoWriter>(db_path_);
    create_shm_manager();
    auto producer = create_writer("utf8_producer");

    std::string payload = "ab";
    payload.push_back('\0');
    payload += "cd";
    payload += "\xFF";
    payload += "\xE4\xB8";  // 截断的 3 字节序列：一个 U+FFFD
    payload += "中文😀";
    payload += "TAIL";  // 内嵌 NUL 之后的尾巴必须按 data_size 保留

    write_io_frame(producer, dztrader::FRAME_OUTPUT_UI, "stg_utf8", payload);
    mgr_->drain_event_channel();
    ASSERT_TRUE(wait_until([this]() { return writer_->written_count() >= 1; }));

    const StrategyIoQueryResult result = query("stg_utf8");
    ASSERT_EQ(result.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(result.items.size(), 1u);
    std::string expected = "ab";
    expected.push_back('\0');
    expected += "cd";
    expected += "\xEF\xBF\xBD";
    expected += "\xEF\xBF\xBD";
    expected += "中文😀";
    expected += "TAIL";
    EXPECT_EQ(result.items[0].content.size(), expected.size());
    EXPECT_EQ(result.items[0].content, expected);
    EXPECT_EQ(result.items[0].content.find('\0'), 2u);
}

TEST_F(StrategyIoPipelineTest, LargePayloadIsNotTruncated) {
    writer_ = std::make_unique<StrategyIoWriter>(db_path_);
    create_shm_manager();
    auto producer = create_writer("large_producer");

    std::string payload(1024 * 1024, 'a');
    payload.replace(0, 5, "HEAD!");
    payload.replace(payload.size() - 5, 5, "!TAIL");
    write_io_frame(producer, dztrader::FRAME_OUTPUT_UI, "stg_large", payload);
    mgr_->drain_event_channel();
    ASSERT_TRUE(wait_until([this]() { return writer_->written_count() >= 1; }));

    const StrategyIoQueryResult result = query("stg_large");
    ASSERT_EQ(result.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(result.items.size(), 1u);
    EXPECT_EQ(result.items[0].content.size(), payload.size());
    EXPECT_EQ(result.items[0].content, payload);
}

TEST_F(StrategyIoPipelineTest, MalformedFramesAreDroppedAndValidFrameStillWorks) {
    writer_ = std::make_unique<StrategyIoWriter>(db_path_);
    create_shm_manager();
    auto producer = create_writer("malformed_producer");

    write_short_io_frame(producer);  // 仅帧头，不足扩展头
    write_raw_io_frame(producer, static_cast<uint32_t>(sizeof(dztrader::ExtInstFrameHeader)),
                       "stg_alpha", true, 512);  // data_size 越出帧尾
    write_raw_io_frame(producer, static_cast<uint32_t>(sizeof(dztrader::ExtInstFrameHeader)),
                       nullptr, false,
                       0);  // instance_id 无 NUL 终止
    write_raw_io_frame(producer, static_cast<uint32_t>(sizeof(dztrader::ExtInstFrameHeader)), "",
                       true,
                       0);  // 空 instance_id
    mgr_->drain_event_channel();
    EXPECT_EQ(writer_->written_count(), 0u);

    // 畸形帧被丢弃后，合法帧仍正常落库
    write_io_frame(producer, dztrader::FRAME_OUTPUT_UI, "stg_alpha", "valid");
    mgr_->drain_event_channel();
    ASSERT_TRUE(wait_until([this]() { return writer_->written_count() == 1; }));
    const StrategyIoQueryResult result = query("stg_alpha");
    ASSERT_EQ(result.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(result.items.size(), 1u);
    EXPECT_EQ(result.items[0].content, "valid");
}

TEST_F(StrategyIoPipelineTest, HandleFrameDoesNotBlockWhenWriterSinkIsBlocked) {
    gate_ = std::make_shared<BlockingGate>();
    writer_ = std::make_unique<StrategyIoWriter>(
        db_path_, 8, 5s, 4, [gate = gate_](const std::vector<platform::StrategyIoRecord>&) {
            gate->wait();
            return true;
        });
    create_shm_manager();
    auto producer = create_writer("blocking_producer");

    // 先让写线程卡在 sink 闸门上，再验证 handle_frame 的入队不被它阻塞
    writer_->enqueue(platform::StrategyIoRecord{
        .strategy_id = "stg_gate", .direction = "out", .ts = 1, .content = "gate"});
    ASSERT_TRUE(gate_->wait_entered());
    write_io_frame(producer, dztrader::FRAME_OUTPUT_UI, "stg_block", "payload");
    std::atomic<bool> drained{false};
    std::thread drainer([this, &drained]() {
        mgr_->drain_event_channel();
        drained.store(true, std::memory_order_release);
    });
    const bool drained_while_sink_blocked =
        wait_until([&drained]() { return drained.load(std::memory_order_acquire); });
    // 先释放闸门再 join，避免阻塞实现下测试线程永久挂死
    gate_->release_now();
    drainer.join();
    EXPECT_TRUE(drained_while_sink_blocked);
    EXPECT_NE(gate_->entered_thread(), std::this_thread::get_id());
    EXPECT_EQ(writer_->write_error_count(), 0u);

    ASSERT_TRUE(wait_until([this]() { return writer_->written_count() == 2; }));
}

TEST_F(StrategyIoPipelineTest, ReleaseAllDrainsFinalEventsFlushesWriterAndKeepsLastBatch) {
    writer_ = std::make_unique<StrategyIoWriter>(db_path_);
    create_shm_manager();
    auto producer = create_writer("release_all_producer");

    // 写帧后不手动 drain：release_all 必须先最终排空再限时 flush，最后一批不丢
    write_io_frame(producer, dztrader::FRAME_OUTPUT_UI, "stg_last", "out-1");
    write_io_frame(producer, dztrader::FRAME_UI_INPUT, "stg_last", "in-2");
    write_io_frame(producer, dztrader::FRAME_OUTPUT_UI, "stg_last", "out-3");

    mgr_->release_all();
    mgr_.reset();

    const StrategyIoQueryResult result = query("stg_last");
    ASSERT_EQ(result.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(result.items.size(), 3u);
    EXPECT_EQ(result.items[0].content, "out-3");
    EXPECT_EQ(result.items[0].direction, "out");
    EXPECT_EQ(result.items[1].content, "in-2");
    EXPECT_EQ(result.items[1].direction, "in");
    EXPECT_EQ(result.items[2].content, "out-1");
    EXPECT_EQ(result.items[2].direction, "out");
}

TEST_F(StrategyIoPipelineTest, ShmManagerWithoutWriterIgnoresStrategyIoFrames) {
    create_shm_manager();  // 未注入 writer = 策略库降级启动
    auto producer = create_writer("no_writer_producer");

    write_io_frame(producer, dztrader::FRAME_OUTPUT_UI, "stg_alpha", "ignored-out");
    write_io_frame(producer, dztrader::FRAME_UI_INPUT, "stg_alpha", "ignored-in");
    EXPECT_NO_THROW(mgr_->drain_event_channel());
    EXPECT_NO_THROW(mgr_->release_all());
    mgr_.reset();

    const StrategyIoQueryResult result = query("stg_alpha");
    ASSERT_EQ(result.availability, StrategyIoAvailability::Ok);
    EXPECT_TRUE(result.items.empty());
}

TEST_F(StrategyIoPipelineTest, SetStrategyConsoleConfigAppliesPersistsAndNextCleanupUsesNewValue) {
    writer_ = std::make_unique<StrategyIoWriter>(db_path_);
    create_shm_manager();
    auto producer = create_writer("console_set_producer");

    // 先落 5 条近期记录（保留配置随后 SET 为每策略 2 条）
    const int64_t now = now_epoch_ms();
    for (int index = 0; index < 5; ++index) {
        writer_->enqueue(platform::StrategyIoRecord{.strategy_id = "stg_alpha",
                                                    .direction = "out",
                                                    .ts = now,
                                                    .content = "row" + std::to_string(index + 1)});
    }
    ASSERT_TRUE(wait_until([this]() { return writer_->written_count() == 5; }));

    shm::Reader reader = create_reader("console_set_rtn_reader");
    const nlohmann::json updated = {{"max_rows_per_strategy", 2},
                                    {"max_age_days", 30},
                                    {"max_total_rows", 100000},
                                    {"cleanup_interval_sec", 120}};
    write_set_console_config(producer, updated);
    mgr_->drain_event_channel();

    const auto rtns =
        collect_no_instance_json_frames(reader, dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG);
    ASSERT_EQ(rtns.size(), 1u);
    EXPECT_EQ(rtns[0], updated);

    // 持久化到 dztraderd.json 的 strategy_console 段且保留其它 section
    {
        std::ifstream ifs(cfg_path_);
        nlohmann::json data;
        ifs >> data;
        ASSERT_TRUE(data.contains("strategy_console"));
        EXPECT_EQ(data["strategy_console"], updated);
        EXPECT_TRUE(data.contains("log"));
        EXPECT_TRUE(data.contains("shm"));
    }

    // SET 后下一轮清理采用新值（每策略最多 2 条 → 5 条删最旧 3 条）
    ASSERT_TRUE(mgr_->run_strategy_cleanup_once());
    ASSERT_TRUE(wait_until([this]() { return writer_->cleanup_run_count() == 1; }));
    const platform::StrategyIoCleanupStats stats = writer_->last_cleanup_stats();
    EXPECT_EQ(stats.error, "");
    EXPECT_EQ(stats.deleted_per_strategy, 3);

    const StrategyIoQueryResult remaining = query("stg_alpha");
    ASSERT_EQ(remaining.availability, StrategyIoAvailability::Ok);
    ASSERT_EQ(remaining.items.size(), 2u);
    EXPECT_EQ(remaining.items[0].content, "row5");
    EXPECT_EQ(remaining.items[1].content, "row4");
}

TEST_F(StrategyIoPipelineTest, SetStrategyConsoleConfigClampsCleanupIntervalBelowMinimum) {
    create_shm_manager();
    auto producer = create_writer("console_clamp_producer");
    shm::Reader reader = create_reader("console_clamp_reader");
    const nlohmann::json requested = {{"max_rows_per_strategy", 10},
                                      {"max_age_days", 7},
                                      {"max_total_rows", 1000},
                                      {"cleanup_interval_sec", 5}};
    const nlohmann::json effective = {{"max_rows_per_strategy", 10},
                                      {"max_age_days", 7},
                                      {"max_total_rows", 1000},
                                      {"cleanup_interval_sec", 60}};

    write_set_console_config(producer, requested);
    mgr_->drain_event_channel();

    const auto rtns =
        collect_no_instance_json_frames(reader, dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG);
    ASSERT_EQ(rtns.size(), 1u);
    EXPECT_EQ(rtns[0], effective);  // RTN 回全量生效值（含钳制后的 60）
    {
        std::ifstream ifs(cfg_path_);
        nlohmann::json data;
        ifs >> data;
        ASSERT_TRUE(data.contains("strategy_console"));
        EXPECT_EQ(data["strategy_console"], effective);  // 持久化钳制后的值
    }

    shm::Reader snapshot_reader = create_reader("console_clamp_snapshot_reader");
    mgr_->report_full_snapshot();
    const auto snapshot_rtns = collect_no_instance_json_frames(
        snapshot_reader, dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG);
    ASSERT_EQ(snapshot_rtns.size(), 1u);
    EXPECT_EQ(snapshot_rtns[0], effective);
}

TEST_F(StrategyIoPipelineTest, SetStrategyConsoleConfigRejectsInvalidPayloadsKeepingOldValue) {
    create_shm_manager();  // 缺 writer 也不影响配置帧处理
    auto producer = create_writer("console_invalid_producer");

    const nlohmann::json valid = kDefaultConsoleJson;
    std::vector<std::pair<std::string, nlohmann::json>> invalid;
    invalid.emplace_back("missing_field", nlohmann::json{{"max_rows_per_strategy", 10},
                                                         {"max_age_days", 7},
                                                         {"max_total_rows", 1000}});
    invalid.emplace_back("non_integer", nlohmann::json{{"max_rows_per_strategy", "10"},
                                                       {"max_age_days", 7},
                                                       {"max_total_rows", 1000},
                                                       {"cleanup_interval_sec", 60}});
    invalid.emplace_back("float_value", nlohmann::json{{"max_rows_per_strategy", 10.5},
                                                       {"max_age_days", 7},
                                                       {"max_total_rows", 1000},
                                                       {"cleanup_interval_sec", 60}});
    invalid.emplace_back("zero_value", nlohmann::json{{"max_rows_per_strategy", 0},
                                                      {"max_age_days", 7},
                                                      {"max_total_rows", 1000},
                                                      {"cleanup_interval_sec", 60}});
    invalid.emplace_back("negative_value", nlohmann::json{{"max_rows_per_strategy", 10},
                                                          {"max_age_days", -1},
                                                          {"max_total_rows", 1000},
                                                          {"cleanup_interval_sec", 60}});
    invalid.emplace_back("non_object", nlohmann::json::array({"x"}));

    for (const auto& [label, payload] : invalid) {
        shm::Reader reader = create_reader("invalid_console_" + label);
        write_set_console_config(producer, payload);
        mgr_->drain_event_channel();
        const auto frames = collect_console_frames(reader);
        int rtn_count = 0;
        int notify_count = 0;
        for (const auto& captured : frames) {
            if (captured.type == dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG) {
                EXPECT_EQ(captured.payload, valid) << label;
                ++rtn_count;
            } else if (captured.type == dztrader::FRAME_NOTIFY_UI) {
                EXPECT_EQ(captured.payload["level"], "error") << label;
                ++notify_count;
            }
        }
        EXPECT_EQ(rtn_count, 1) << label;
        EXPECT_EQ(notify_count, 1) << label;
    }

    // 非法 JSON 文本也拒绝并回旧值
    {
        shm::Reader reader = create_reader("invalid_console_json");
        write_raw_set_console_config(producer, "{not json");
        mgr_->drain_event_channel();
        const auto frames = collect_console_frames(reader);
        int rtn_count = 0;
        int notify_count = 0;
        for (const auto& captured : frames) {
            if (captured.type == dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG) {
                EXPECT_EQ(captured.payload, valid);
                ++rtn_count;
            } else if (captured.type == dztrader::FRAME_NOTIFY_UI) {
                EXPECT_EQ(captured.payload["level"], "error");
                ++notify_count;
            }
        }
        EXPECT_EQ(rtn_count, 1);
        EXPECT_EQ(notify_count, 1);
    }

    // 配置文件仍是缺段自愈写回的四字段默认值
    {
        std::ifstream ifs(cfg_path_);
        nlohmann::json data;
        ifs >> data;
        EXPECT_EQ(data["strategy_console"], valid);
    }
}

TEST_F(StrategyIoPipelineTest, SetStrategyConsoleConfigPersistFailureKeepsOldValue) {
    create_shm_manager();
    auto producer = create_writer("console_persist_fail_producer");

    const nlohmann::json updated = {{"max_rows_per_strategy", 2},
                                    {"max_age_days", 3},
                                    {"max_total_rows", 100},
                                    {"cleanup_interval_sec", 120}};
    shm::Reader reader = create_reader("persist_fail_reader");
    std::string before;
    {
        std::ifstream ifs(cfg_path_, std::ios::binary);
        before.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    }
    bool keeps_original = false;
    {
        dztrader::test::UnreadableFileGuard guard(cfg_path_);
        ASSERT_TRUE(guard.active());
        keeps_original = guard.keeps_original_file();
        write_set_console_config(producer, updated);
        mgr_->drain_event_channel();
        const auto frames = collect_console_frames(reader);
        int rtn_count = 0;
        int notify_count = 0;
        for (const auto& captured : frames) {
            if (captured.type == dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG) {
                EXPECT_EQ(captured.payload, kDefaultConsoleJson);
                ++rtn_count;
            } else if (captured.type == dztrader::FRAME_NOTIFY_UI) {
                EXPECT_EQ(captured.payload["level"], "error");
                ++notify_count;
            }
        }
        EXPECT_EQ(rtn_count, 1);
        EXPECT_EQ(notify_count, 1);
    }
    if (keeps_original) {
        std::ifstream ifs(cfg_path_, std::ios::binary);
        const std::string after{std::istreambuf_iterator<char>(ifs),
                                std::istreambuf_iterator<char>()};
        EXPECT_EQ(after, before);
    }
    // 内存生效值仍是旧值：快照推送回默认值（而非被拒绝的 updated）
    shm::Reader snapshot_reader = create_reader("persist_fail_snapshot_reader");
    mgr_->report_full_snapshot();
    const auto snapshot_rtns = collect_no_instance_json_frames(
        snapshot_reader, dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG);
    ASSERT_EQ(snapshot_rtns.size(), 1u);
    EXPECT_EQ(snapshot_rtns[0], kDefaultConsoleJson);
}

TEST_F(StrategyIoPipelineTest, FullSnapshotPushesStrategyConsoleConfigOncePerCall) {
    create_shm_manager();
    auto producer = create_writer("snapshot_console_producer");

    // 启动初始化完成路径（main 调 report_full_snapshot）恰好一条
    {
        shm::Reader reader = create_reader("snapshot_startup_reader");
        mgr_->report_full_snapshot();
        const auto rtns =
            collect_no_instance_json_frames(reader, dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG);
        ASSERT_EQ(rtns.size(), 1u);
        EXPECT_EQ(rtns[0], kDefaultConsoleJson);
    }

    // QUERY_FULL_SNAPSHOT 帧路径恰好一条
    {
        shm::Reader reader = create_reader("snapshot_query_reader");
        ASSERT_TRUE(platform::write_ext_raw(producer, dztrader::FRAME_QUERY_FULL_SNAPSHOT));
        mgr_->drain_event_channel();
        const auto rtns =
            collect_no_instance_json_frames(reader, dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG);
        ASSERT_EQ(rtns.size(), 1u);
        EXPECT_EQ(rtns[0], kDefaultConsoleJson);
    }
}

TEST_F(StrategyIoPipelineTest, ReleaseAllCancelsCleanupTimerAndStopsWriter) {
    writer_ = std::make_unique<StrategyIoWriter>(db_path_);
    create_shm_manager();
    boost::asio::io_context ioc;
    mgr_->start_strategy_cleanup(ioc);
    EXPECT_TRUE(mgr_->strategy_cleanup_timer_active());
    // 进入排空前投递一条清理请求，释放流程必须先 flush、取消定时器、再停写线程；
    // 停机后写线程已停止（writer 的 flush_and_stop 幂等返回 true），不再执行新清理。
    EXPECT_TRUE(mgr_->run_strategy_cleanup_once());
    mgr_->release_all();
    EXPECT_FALSE(mgr_->strategy_cleanup_timer_active());  // 停机先 cancel 清理定时器
    EXPECT_TRUE(writer_->flush_and_stop(5000ms));
    EXPECT_TRUE(writer_->stopped());  // 停写线程/关闭策略库已完成
    const std::uint64_t runs_before = writer_->cleanup_run_count();
    writer_->request_cleanup(platform::StrategyConsoleConfig{.max_age_days = 1});
    EXPECT_EQ(writer_->cleanup_run_count(), runs_before);  // 停机后维护命令不再执行
    EXPECT_NO_THROW(ioc.poll());
    mgr_.reset();
}

}  // namespace
}  // namespace dztrader::master
