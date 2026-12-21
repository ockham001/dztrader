/**
 * @file strategy_io_pipeline_test.cpp
 * @brief 策略 I/O 端到端链路：ShmManager UI 帧首层消费 -> 纯内存入队 -> 独立写线程落库，
 *        以及 release_all 最终排空 + 限时 flush 顺序。
 */
#include "scoped_home.h"
#include "shm_manager.h"
#include "strategy_io_writer.h"

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/path.h>
#include <dztrader/data_type.h>
#include <dztrader/platform/frame_codec.h>
#include <dztrader/platform/strategy_io.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/writer.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace dztrader::master {
namespace {

using platform::StrategyIoAvailability;
using platform::StrategyIoQueryResult;
using namespace std::chrono_literals;

template <typename Pred>
bool wait_until(Pred pred, std::chrono::milliseconds timeout = 5000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(2ms);
    }
    return pred();
}

int64_t now_epoch_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

ShmGlobalConfig make_default_shm_global() { return {.meta_file_size = 1 * 1024 * 1024}; }

struct BlockingGate {
    std::mutex mutex;
    std::condition_variable cv;
    bool entered = false;
    bool released = false;
    std::thread::id thread_id;

    void wait() {
        std::unique_lock<std::mutex> lock(mutex);
        entered = true;
        thread_id = std::this_thread::get_id();
        cv.notify_all();
        cv.wait(lock, [this]() { return released; });
    }

    void release_now() {
        std::lock_guard<std::mutex> lock(mutex);
        released = true;
        cv.notify_all();
    }

    bool wait_entered(std::chrono::milliseconds timeout = 5000ms) {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, timeout, [this]() { return entered; });
    }

    std::thread::id entered_thread() {
        std::lock_guard<std::mutex> lock(mutex);
        return thread_id;
    }
};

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
                        DzFrameType type,
                        std::string_view strategy_id,
                        std::string_view payload) {
        ASSERT_TRUE(platform::write_ext_inst_raw(writer, type, strategy_id,
                                                 reinterpret_cast<const std::byte*>(payload.data()),
                                                 static_cast<uint32_t>(payload.size())));
    }

    void write_short_io_frame(shm::MultiWriter& writer) {
        std::byte* raw = writer.open_frame(DZ_FRAME_UI_INPUT, 0);
        ASSERT_NE(raw, nullptr);
        writer.close_frame();
        writer.notify_subscribers();
    }

    void write_raw_io_frame(shm::MultiWriter& writer,
                            uint32_t payload_bytes,
                            const char* instance_id,
                            bool terminate,
                            uint32_t declared_data_size) {
        std::byte* raw = writer.open_frame(DZ_FRAME_UI_INPUT, payload_bytes);
        ASSERT_NE(raw, nullptr);
        auto* ext = reinterpret_cast<DzExtInstFrameHeader*>(raw);
        if (terminate && instance_id != nullptr) {
            std::memset(ext->instance_id, 0, sizeof(DzInstanceId));
            const std::size_t len = std::min(std::strlen(instance_id), sizeof(DzInstanceId) - 1);
            std::memcpy(ext->instance_id, instance_id, len);
        } else {
            std::memset(ext->instance_id, 'x', sizeof(DzInstanceId));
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

TEST_F(StrategyIoPipelineTest, OutputAndInputFramesPersistDirectionStrategyIdAndTimestamp) {
    writer_ = std::make_unique<StrategyIoWriter>(db_path_);
    create_shm_manager();
    auto producer = create_writer("ui_producer");

    const int64_t before_ms = now_epoch_ms();
    write_io_frame(producer, DZ_FRAME_OUTPUT_UI, "stg_alpha", "alpha output");
    write_io_frame(producer, DZ_FRAME_UI_INPUT, "stg_beta", "beta input");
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

    write_io_frame(producer, DZ_FRAME_OUTPUT_UI, "stg_utf8", payload);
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
    write_io_frame(producer, DZ_FRAME_OUTPUT_UI, "stg_large", payload);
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
    write_raw_io_frame(producer, static_cast<uint32_t>(sizeof(DzExtInstFrameHeader)), "stg_alpha",
                       true, 512);  // data_size 越出帧尾
    write_raw_io_frame(producer, static_cast<uint32_t>(sizeof(DzExtInstFrameHeader)), nullptr,
                       false,
                       0);  // instance_id 无 NUL 终止
    write_raw_io_frame(producer, static_cast<uint32_t>(sizeof(DzExtInstFrameHeader)), "", true,
                       0);  // 空 instance_id
    mgr_->drain_event_channel();
    EXPECT_EQ(writer_->written_count(), 0u);

    // 畸形帧被丢弃后，合法帧仍正常落库
    write_io_frame(producer, DZ_FRAME_OUTPUT_UI, "stg_alpha", "valid");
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

    write_io_frame(producer, DZ_FRAME_OUTPUT_UI, "stg_block", "payload");
    const auto start = std::chrono::steady_clock::now();
    EXPECT_NO_THROW(mgr_->drain_event_channel());
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_LT(elapsed, 500ms);  // io_context 线程只入队，写线程阻塞不影响 handle_frame

    ASSERT_TRUE(gate_->wait_entered());
    EXPECT_NE(gate_->entered_thread(), std::this_thread::get_id());
    EXPECT_EQ(writer_->written_count(), 0u);
    EXPECT_EQ(writer_->write_error_count(), 0u);

    gate_->release_now();
    ASSERT_TRUE(wait_until([this]() { return writer_->written_count() == 1; }));
}

TEST_F(StrategyIoPipelineTest, ReleaseAllDrainsFinalEventsFlushesWriterAndKeepsLastBatch) {
    writer_ = std::make_unique<StrategyIoWriter>(db_path_);
    create_shm_manager();
    auto producer = create_writer("release_all_producer");

    // 写帧后不手动 drain：release_all 必须先最终排空再限时 flush，最后一批不丢
    write_io_frame(producer, DZ_FRAME_OUTPUT_UI, "stg_last", "out-1");
    write_io_frame(producer, DZ_FRAME_UI_INPUT, "stg_last", "in-2");
    write_io_frame(producer, DZ_FRAME_OUTPUT_UI, "stg_last", "out-3");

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

    write_io_frame(producer, DZ_FRAME_OUTPUT_UI, "stg_alpha", "ignored-out");
    write_io_frame(producer, DZ_FRAME_UI_INPUT, "stg_alpha", "ignored-in");
    EXPECT_NO_THROW(mgr_->drain_event_channel());
    EXPECT_NO_THROW(mgr_->release_all());
    mgr_.reset();

    const StrategyIoQueryResult result = query("stg_alpha");
    ASSERT_EQ(result.availability, StrategyIoAvailability::Ok);
    EXPECT_TRUE(result.items.empty());
}

}  // namespace
}  // namespace dztrader::master
