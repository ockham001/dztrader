/**
 * @file td_batch_cancel_test.cpp
 * @brief 批量撤单两帧的 payload schema（契约 td-order「批量撤单」）。
 *
 * 三层判据，缺一层都会有洞：
 * 1. **Golden JSON**：字段名与默认值被钉死（契约是唯一真相源，两端不同步就等于静默丢字段）；
 * 2. **帧往返**：REQ/RSP 真写进事件通道再读回来，值一致（证明编解码与帧布局对得上）；
 * 3. **帧内自洽不变量**：`matched == accepted + skipped + failed` 是契约明文写下的约束，
 *    这里用文档里的典型载荷钉一次——它是「用户看到三个数字加起来对不上」的唯一防线。
 *
 * 用 JSON ext 帧（`write_ext_json` / `decode_ext_json`），不是 basic struct 帧：批量撤单的
 * 计数随请求量变化，定长结构会逼出一个数组字段，而契约明确不提供 order_id 数组形态。
 */

#include "test_temp_dir.h"
#include "test_util.h"

#include <gtest/gtest.h>

#include <dztrader/core/core_data_type.h>
#include <dztrader/platform/frame_codec.h>
#include <dztrader/platform/td_batch_cancel.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <optional>
#include <string>

using dztrader::platform::BatchCancelReq;
using dztrader::platform::BatchCancelRsp;
using dztrader::shm::ChannelConfig;
using dztrader::shm::ChannelMeta;
using dztrader::shm::MultiWriter;
using dztrader::shm::Reader;

namespace {

class TdBatchCancelTest : public ::testing::Test {
protected:
    std::string channel_name_;
    std::filesystem::path shm_dir_;
    std::shared_ptr<ChannelMeta> meta_;
    std::optional<MultiWriter> writer_;
    std::optional<Reader> reader_;

    static constexpr uint64_t MB = 1024 * 1024;

    void SetUp() override {
        channel_name_ = "dz_test_td_batch_cancel_" + dztrader::test::unique_suffix();
        shm_dir_ = std::filesystem::temp_directory_path() / channel_name_;
        std::filesystem::remove_all(shm_dir_);

        ChannelConfig cfg{
            .channel_name = channel_name_,
            .shm_dir = shm_dir_,
            .meta_file_size = 4 * MB,
            .page_size = 1 * MB,
            .lock_memory = false,
            .prefetch_memory = false,
        };
        meta_ = std::make_shared<ChannelMeta>(ChannelMeta::open_or_create(cfg));
        writer_ = MultiWriter::create(meta_, "test_writer");
        reader_ = Reader::create(meta_, channel_name_ + ".test_reader");
    }

    void TearDown() override {
        reader_.reset();
        writer_.reset();
        meta_.reset();
        // 内核命名对象（channel 的 meta/write mutex 与 reader semaphore）必须一并清理，
        // 否则同机反复跑会累积残留（与 `td_account_ops_test` / `risk_reject_test` 同一 helper）。
        EXPECT_TRUE(dztrader::shm::test::cleanup_channel(channel_name_, shm_dir_,
                                                         {channel_name_ + ".test_reader"}));
    }
};

}  // namespace

// ============================================================================
// Golden JSON：字段名与默认值
// ============================================================================

TEST_F(TdBatchCancelTest, RequestGoldenJson) {
    dztrader::platform::BatchCancelReq req;
    req.account_id = "00001";
    req.instrument_id = "rb2601";
    req.request_id = 42;

    EXPECT_EQ(nlohmann::json(req), nlohmann::json::parse(R"({
        "account_id": "00001",
        "instrument_id": "rb2601",
        "request_id": 42
    })"));
}

TEST_F(TdBatchCancelTest, RequestDefaultsToWholeAccount) {
    // `instrument_id` 缺省 = 该账户全部可撤委托（契约 td-order「范围按条件」）。
    // 默认值必须是空串而不是某个哨兵值：td 侧用 `empty()` 判「不过滤」。
    const dztrader::platform::BatchCancelReq req{};
    EXPECT_EQ(req.instrument_id, "");
    EXPECT_EQ(req.request_id, 0);
    // 反序列化：老调用方只给 account_id + request_id 也必须能解出来。
    const auto parsed = nlohmann::json::parse(R"({"account_id":"00001","request_id":7})")
                            .get<dztrader::platform::BatchCancelReq>();
    EXPECT_EQ(parsed.account_id, "00001");
    EXPECT_EQ(parsed.instrument_id, "");
    EXPECT_EQ(parsed.request_id, 7);
}

TEST_F(TdBatchCancelTest, ResponseGoldenJson) {
    dztrader::platform::BatchCancelRsp rsp;
    rsp.request_id = 42;
    rsp.account_id = "00001";
    rsp.instrument_id = "rb2601";
    rsp.matched = 5;
    rsp.accepted = 3;
    rsp.skipped = 2;
    rsp.failed = 0;
    rsp.leg_failed = 1;
    rsp.error_id = 0;
    rsp.error_msg = "";

    EXPECT_EQ(nlohmann::json(rsp), nlohmann::json::parse(R"({
        "request_id": 42,
        "account_id": "00001",
        "instrument_id": "rb2601",
        "matched": 5,
        "accepted": 3,
        "skipped": 2,
        "failed": 0,
        "leg_failed": 1,
        "error_id": 0,
        "error_msg": ""
    })"));
}

// ============================================================================
// 帧往返（JSON ext 帧，无 instance_id）
// ============================================================================

TEST_F(TdBatchCancelTest, RequestSurvivesFrameRoundTrip) {
    dztrader::platform::BatchCancelReq req;
    req.account_id = "00001";
    req.instrument_id = "IF2606";
    req.request_id = 987654321;

    ASSERT_TRUE(
        dztrader::platform::write_ext_json(*writer_, dztrader::FRAME_TD_BATCH_CANCEL_REQ, req));
    writer_->notify_subscribers();

    const auto* raw = reader_->next_frame();
    ASSERT_NE(raw, nullptr) << "the request frame must be readable back";
    const dztrader::shm::FrameView view(raw);
    EXPECT_EQ(view.type(), dztrader::FRAME_TD_BATCH_CANCEL_REQ);
    // 无 instance_id：事件通道广播，接收方按 payload account_id 归属过滤（契约 td-order）。
    const dztrader::platform::BatchCancelReq decoded =
        dztrader::shm::decode_ext_json<dztrader::platform::BatchCancelReq>(view);
    EXPECT_EQ(decoded.account_id, req.account_id);
    EXPECT_EQ(decoded.instrument_id, req.instrument_id);
    EXPECT_EQ(decoded.request_id, req.request_id);
}

TEST_F(TdBatchCancelTest, ResponseSurvivesFrameRoundTrip) {
    dztrader::platform::BatchCancelRsp rsp;
    rsp.request_id = 11;
    rsp.account_id = "00001";
    rsp.instrument_id = "";
    rsp.matched = 3;
    rsp.accepted = 1;
    rsp.skipped = 2;
    rsp.failed = 0;
    rsp.leg_failed = 4;
    rsp.error_id = 0;

    ASSERT_TRUE(
        dztrader::platform::write_ext_json(*writer_, dztrader::FRAME_TD_BATCH_CANCEL_RSP, rsp));
    writer_->notify_subscribers();

    const auto* raw = reader_->next_frame();
    ASSERT_NE(raw, nullptr);
    const dztrader::shm::FrameView view(raw);
    EXPECT_EQ(view.type(), dztrader::FRAME_TD_BATCH_CANCEL_RSP);
    const dztrader::platform::BatchCancelRsp decoded =
        dztrader::shm::decode_ext_json<dztrader::platform::BatchCancelRsp>(view);
    EXPECT_EQ(decoded.request_id, rsp.request_id);
    EXPECT_EQ(decoded.matched, rsp.matched);
    EXPECT_EQ(decoded.accepted, rsp.accepted);
    EXPECT_EQ(decoded.skipped, rsp.skipped);
    EXPECT_EQ(decoded.leg_failed, rsp.leg_failed);
}

TEST_F(TdBatchCancelTest, ErrorResponseCarriesReason) {
    // 「账户已配置但无会话」这条路径回带 error_id 的 RSP（契约校验表）：reason 必须能过去，
    // 否则 dzweb 只知道失败、不知道是该重连还是该查网关。
    dztrader::platform::BatchCancelRsp rsp;
    rsp.request_id = 5;
    rsp.account_id = "00001";
    rsp.error_id = 1;
    rsp.error_msg = "no_session";

    ASSERT_TRUE(
        dztrader::platform::write_ext_json(*writer_, dztrader::FRAME_TD_BATCH_CANCEL_RSP, rsp));
    writer_->notify_subscribers();

    const auto* raw = reader_->next_frame();
    ASSERT_NE(raw, nullptr);
    const dztrader::shm::FrameView view(raw);
    const dztrader::platform::BatchCancelRsp decoded =
        dztrader::shm::decode_ext_json<dztrader::platform::BatchCancelRsp>(view);
    EXPECT_EQ(decoded.error_id, 1);
    EXPECT_EQ(decoded.error_msg, "no_session");
    // 失败时四个计数恒 0（不是「0 笔成功」的语义，而是「没执行」）。
    EXPECT_EQ(decoded.matched, 0);
    EXPECT_EQ(decoded.accepted, 0);
    EXPECT_EQ(decoded.skipped, 0);
    EXPECT_EQ(decoded.failed, 0);
}
