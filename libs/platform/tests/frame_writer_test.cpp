#include "test_temp_dir.h"
#include "test_util.h"

#include <gtest/gtest.h>

#include <dztrader/types.h>
#include <dztrader/platform/frame_codec.h>
#include <dztrader/platform/notify_ui.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_codec.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/named_semaphore.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <optional>
#include <string>

using dztrader::shm::ChannelConfig;
using dztrader::shm::ChannelMeta;
using dztrader::shm::MultiWriter;
using dztrader::shm::Reader;

namespace {

class PlatformFrameWriterTest : public ::testing::Test {
protected:
    std::string channel_name_;
    std::filesystem::path shm_dir_;
    std::shared_ptr<ChannelMeta> meta_;
    std::optional<MultiWriter> writer_;
    std::optional<Reader> reader_;

    static constexpr uint64_t MB = 1024 * 1024;

    void SetUp() override {
        channel_name_ = "dz_test_platform_fw_" + dztrader::test::unique_suffix();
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
        EXPECT_TRUE(dztrader::shm::test::cleanup_channel(
            channel_name_, shm_dir_,
            {channel_name_ + ".ext_json_reader", channel_name_ + ".ext_inst_json_reader"}));
    }
};

/// 读下一条 NotifyUi 帧的 payload (经 reader_).
nlohmann::json next_notify_payload(Reader& reader) {
    auto* frame = reader.next_frame();
    EXPECT_NE(frame, nullptr);
    if (frame == nullptr) {
        return {};
    }
    auto view = dztrader::shm::FrameView(frame);
    EXPECT_EQ(view.type(), dztrader::FRAME_NOTIFY_UI);
    // 无 instance_id 帧: 用 ext_payload 解析
    return nlohmann::json::parse(
        reinterpret_cast<const char*>(view.ext_payload()),
        reinterpret_cast<const char*>(view.ext_payload()) + view.ext_payload_size());
}

// 测试 NotifyUi：验证无 instance_id 帧 JSON payload 正确 (source 在 payload, 不在帧头)
TEST_F(PlatformFrameWriterTest, WriteNotifyUi) {
    dztrader::platform::NotifyUi notifier("src1", *writer_);
    notifier.error("test msg");

    auto payload = next_notify_payload(*reader_);
    EXPECT_EQ(payload["source"], "src1");
    EXPECT_EQ(payload["level"], "error");
    EXPECT_EQ(payload["message"], "test msg");
    EXPECT_TRUE(payload.contains("timestamp"));
    // 账户维度未提供时不写该可选字段（契约 notify-ui payload 表）
    EXPECT_FALSE(payload.contains("account_id"));
}

// ADR 0080 决策 2：error/warn/info 的 popup 默认值统一 false —— 都只进消息中心，
// 不再「error 默认常驻弹窗」。三个级别一起钉住，防止某个便捷方法漏改。
TEST_F(PlatformFrameWriterTest, NotifyUiPopupDefaultsToFalseForAllLevels) {
    dztrader::platform::NotifyUi notifier("src1", *writer_);
    notifier.error("e");
    notifier.warn("w");
    notifier.info("i");
    notifier.notify(dztrader::NotifyLevel::Info, "n");

    for (const char* expected_message : {"e", "w", "i", "n"}) {
        const auto payload = next_notify_payload(*reader_);
        EXPECT_EQ(payload["message"], expected_message);
        EXPECT_EQ(payload["popup"], false) << "popup must default to false: " << expected_message;
    }
}

// ADR 0080 决策 3：白名单站点显式 popup=true 时必须序列化为 true（常驻 toast 的唯一判据）。
TEST_F(PlatformFrameWriterTest, NotifyUiExplicitPopupTrueSerialized) {
    dztrader::platform::NotifyUi notifier("src1", *writer_);
    notifier.error("login failed", /*popup=*/true);

    const auto payload = next_notify_payload(*reader_);
    EXPECT_EQ(payload["popup"], true);
}

// ADR 0080 决策 7：可选 account_id 只有在提供时才进 payload，且值原样保留
// （dzweb 折叠指纹按它区分账户，纯文本里的账户号会被归一化成 `#`）。
TEST_F(PlatformFrameWriterTest, NotifyUiAccountIdEmittedWhenProvided) {
    dztrader::platform::NotifyUi notifier("dztd_ctp", *writer_);
    notifier.info("账户 主账户 登录成功", /*popup=*/false, "960390088");

    const auto payload = next_notify_payload(*reader_);
    ASSERT_TRUE(payload.contains("account_id"));
    EXPECT_EQ(payload["account_id"], "960390088");
    EXPECT_EQ(payload["popup"], false);
}

// 测试 write_request_shutdown：空 payload 控制帧
TEST_F(PlatformFrameWriterTest, WriteRequestShutdown) {
    dztrader::platform::write_ext_inst_raw(*writer_, dztrader::FRAME_SHUTDOWN, "dzmd_ctp");

    auto* frame = reader_->next_frame();
    ASSERT_NE(frame, nullptr);
    auto view = dztrader::shm::FrameView(frame);
    EXPECT_EQ(view.type(), dztrader::FRAME_SHUTDOWN);
    EXPECT_STREQ(view.ext_inst_id(), "dzmd_ctp");  // 契约 process: 定向帧 instance_id = 目标进程名
}

// 测试 write_td_order_rpt：定长结构体帧
TEST_F(PlatformFrameWriterTest, WriteTdOrderRpt) {
    dztrader::OrderReport rpt{};
    rpt.order_id = 12345;
    dztrader::platform::write_struct(*writer_, dztrader::FRAME_ORDER_REPORT, rpt);

    auto* frame = reader_->next_frame();
    ASSERT_NE(frame, nullptr);
    auto view = dztrader::shm::FrameView(frame);
    EXPECT_EQ(view.type(), dztrader::FRAME_ORDER_REPORT);
    EXPECT_EQ(view.payload<dztrader::OrderReport>().order_id, 12345u);
}

// 测试 write_set_md_config：JSON obj 帧（fixture 用契约示例 op+params）
TEST_F(PlatformFrameWriterTest, WriteSetMdConfig) {
    nlohmann::json req = {{"op", "AddBroker"},
                          {"params",
                           {{"name", "simnow"},
                            {"broker_id", "9999"},
                            {"account_id", "00001"},
                            {"password", "123456"},
                            {"product_info", ""}}}};
    dztrader::platform::write_ext_inst_json_obj(*writer_, dztrader::FRAME_SET_MD_CONFIG, "dzmd_ctp",
                                                req);

    auto* frame = reader_->next_frame();
    ASSERT_NE(frame, nullptr);
    auto view = dztrader::shm::FrameView(frame);
    EXPECT_EQ(view.type(), dztrader::FRAME_SET_MD_CONFIG);
    EXPECT_STREQ(view.ext_inst_id(), "dzmd_ctp");
    const auto* data = reinterpret_cast<const char*>(view.ext_inst_payload());
    auto payload = nlohmann::json::parse(data, data + view.ext_inst_payload_size());
    EXPECT_EQ(payload["op"], "AddBroker");
    EXPECT_EQ(payload["params"]["name"], "simnow");
    EXPECT_FALSE(payload.contains("instrument_id"));
}

// 测试 write_ext_json：写帧后必须 notify 订阅者 (契约 shm: 写入任何帧都唤醒等待进程)
// 回归: 曾缺失 notify, master/dzweb 阻塞在 NamedSemaphore::wait 收不到
// REQUEST_PROCESS_CONTROL/RTN_PROCESS_STATUS, 进程控制请求无人处理
TEST_F(PlatformFrameWriterTest, WriteExtJsonNotifiesSubscriber) {
    const std::string reader_name = channel_name_ + ".ext_json_reader";
    dztrader::shm::NamedSemaphore::remove(reader_name);
    dztrader::shm::NamedSemaphore sem(reader_name);
    ASSERT_TRUE(meta_->add_reader(reader_name, /*pid=*/0));
    ASSERT_TRUE(writer_->refresh_subscribers());

    nlohmann::json req = {{"action", "Start"}, {"target", "dzmd_ctp"}};
    dztrader::platform::write_ext_json(*writer_, dztrader::FRAME_REQUEST_PROCESS_CONTROL, req);

    auto* frame = reader_->next_frame();
    ASSERT_NE(frame, nullptr);
    EXPECT_EQ(dztrader::shm::FrameView(frame).type(), dztrader::FRAME_REQUEST_PROCESS_CONTROL);
    // 修复前 notify 缺失, 此处 wait_for 超时返回 false
    EXPECT_TRUE(sem.wait_for(1000));
}

// 测试 write_ext_inst_json：含 instance_id 帧同样必须 notify
TEST_F(PlatformFrameWriterTest, WriteExtInstJsonNotifiesSubscriber) {
    const std::string reader_name = channel_name_ + ".ext_inst_json_reader";
    dztrader::shm::NamedSemaphore::remove(reader_name);
    dztrader::shm::NamedSemaphore sem(reader_name);
    ASSERT_TRUE(meta_->add_reader(reader_name, /*pid=*/0));
    ASSERT_TRUE(writer_->refresh_subscribers());

    nlohmann::json req = {{"enabled", true}};
    dztrader::platform::write_ext_inst_json(*writer_, dztrader::FRAME_SET_AUTO_LOGIN, "dzmd_ctp",
                                            req);

    auto* frame = reader_->next_frame();
    ASSERT_NE(frame, nullptr);
    EXPECT_EQ(dztrader::shm::FrameView(frame).type(), dztrader::FRAME_SET_AUTO_LOGIN);
    EXPECT_TRUE(sem.wait_for(1000));
}

}  // namespace
