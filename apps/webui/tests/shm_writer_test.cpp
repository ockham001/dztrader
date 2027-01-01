#include "test_util.h"

#include <gtest/gtest.h>

#include <dztrader/core/this_process.h>
#include <dztrader/core/core_struct.h>
#include <dztrader/types.h>
#include <dztrader/core/core_data_type.h>
#include <dztrader/core/string_util.h>
#include <dztrader/platform/process.h>
#include <dztrader/platform/td_account_ops.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_codec.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/named_semaphore.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <memory>
#include <optional>
#include <random>
#include <string>

#include "shm_writer.h"

using dztrader::shm::ChannelConfig;
using dztrader::shm::ChannelMeta;
using dztrader::shm::MultiWriter;
using dztrader::shm::Reader;

namespace dztrader::webui {
namespace {

constexpr uint64_t kMB = 1024 * 1024;

/// 进程唯一通道名（PID + 随机后缀）：ctest -j 下同二进制各用例是独立进程，
/// 固定名会互相 remove_all shm 目录 → 用例互踩（§3.5）。
std::string unique_channel_name(const std::string& base) {
    std::random_device rd;
    return base + "_" + std::to_string(static_cast<uint32_t>(dztrader::this_process::pid())) + "_" +
           std::to_string(rd());
}

class WebuiShmWriterTest : public ::testing::Test {
protected:
    std::string channel_name_;
    std::string reader_name_;
    std::filesystem::path shm_dir_;
    std::shared_ptr<ChannelMeta> meta_;
    std::optional<Reader> reader_;
    std::shared_ptr<ShmWriter> shm_writer_;

    void SetUp() override {
        channel_name_ = unique_channel_name("dz_test_webui_fw");
        reader_name_ = channel_name_ + "_reader";
        shm_dir_ = std::filesystem::temp_directory_path() / channel_name_;
        std::filesystem::remove_all(shm_dir_);
        ChannelConfig cfg{
            .channel_name = channel_name_,
            .shm_dir = shm_dir_,
            .meta_file_size = 4 * kMB,
            .page_size = 1 * kMB,
            .lock_memory = false,
            .prefetch_memory = false,
        };
        meta_ = std::make_shared<ChannelMeta>(ChannelMeta::open_or_create(cfg));
        // 先注册 reader 再建 writer：MultiWriter::create 在构造时同步订阅列表，
        // 写帧后 notify_subscribers 才能唤醒该 reader（通用规则 §4.1）
        ASSERT_TRUE(meta_->add_reader(reader_name_, 0));
        reader_ = Reader::create(meta_, reader_name_);
        // ShmWriter 注入共享 writer (唯一写入者), reader 观察其写出的帧
        shm_writer_ = std::make_shared<ShmWriter>(
            std::make_shared<MultiWriter>(MultiWriter::create(meta_, channel_name_ + "_writer")));
    }

    void TearDown() override {
        // 先释放映射再删目录：成员在 TearDown 之后才析构，Windows 上
        // 已映射文件 remove_all 会失败（§3.5；domain_service_test 同型）
        shm_writer_.reset();
        reader_.reset();
        meta_.reset();
        EXPECT_TRUE(dztrader::shm::test::cleanup_channel(channel_name_, shm_dir_, {reader_name_}));
    }

    /// 取下一帧并断言类型；FrameView 在 reader_ 存活期间有效
    std::optional<shm::FrameView> next_frame_view(dztrader::FrameType expected_type) {
        auto* frame = reader_->next_frame();
        if (frame == nullptr) {
            ADD_FAILURE() << "no frame written";
            return std::nullopt;
        }
        const shm::FrameView view(frame);
        EXPECT_EQ(view.type(), expected_type);
        return view;
    }

    static nlohmann::json parse_payload(const shm::FrameView& view) {
        const auto size = view.ext_payload_size();
        if (size == 0) {
            return nlohmann::json::object();
        }
        return nlohmann::json::parse(reinterpret_cast<const char*>(view.ext_payload()),
                                     reinterpret_cast<const char*>(view.ext_payload()) + size);
    }

    static nlohmann::json parse_inst_payload(const shm::FrameView& view) {
        const auto size = view.ext_inst_payload_size();
        if (size == 0) {
            return nlohmann::json::object();
        }
        return nlohmann::json::parse(reinterpret_cast<const char*>(view.ext_inst_payload()),
                                     reinterpret_cast<const char*>(view.ext_inst_payload()) + size);
    }
};

TEST_F(WebuiShmWriterTest, WriteSetEventShmConfig) {
    nlohmann::json patch = {
        {"check_interval_min", 10},
        {"preload_points", {{"08:45", {{"pages", 1}, {"bytes", 0}}}}},
    };
    shm_writer_->write_set_event_shm_config(patch);

    auto view = next_frame_view(dztrader::FRAME_SET_EVENT_SHM_CONFIG);
    ASSERT_TRUE(view.has_value());
    EXPECT_EQ(parse_payload(*view), patch);
    // 无 instance_id 帧: 使用 8B dztrader::ExtFrameHeader (而非 72B dztrader::ExtInstFrameHeader)。
    // 注: 不能对 DzExtFrame 调用 ext_inst_id() 判空——它会按 72B 头解读 data_size+payload,
    //     恒非空; 正确判定是按帧大小区分两种扩展头布局
    EXPECT_EQ(view->frame_size(), sizeof(dztrader::FrameHeader) + sizeof(dztrader::ExtFrameHeader) +
                                      ((view->ext_payload_size() + 7) & ~7u));
}

TEST_F(WebuiShmWriterTest, WriteMdConnect) {
    ASSERT_TRUE(shm_writer_->write_md_connect("dzmd_ctp"));
    auto view = next_frame_view(dztrader::FRAME_REQUEST_MD_CONNECT);
    ASSERT_TRUE(view.has_value());
    EXPECT_STREQ(view->ext_inst_id(), "dzmd_ctp");
    EXPECT_EQ(view->ext_inst_payload_size(), 0u);
}

TEST_F(WebuiShmWriterTest, WriteMdDisconnect) {
    ASSERT_TRUE(shm_writer_->write_md_disconnect("dzmd_ctp"));
    auto view = next_frame_view(dztrader::FRAME_REQUEST_MD_DISCONNECT);
    ASSERT_TRUE(view.has_value());
    EXPECT_STREQ(view->ext_inst_id(), "dzmd_ctp");
    EXPECT_EQ(view->ext_inst_payload_size(), 0u);
}

TEST_F(WebuiShmWriterTest, WriteUiInputWritesExtInstFrameWithRawPayload) {
    // content 含换行、内嵌 NUL 与 UTF-8：payload 必须是 raw bytes，按 data_size 原样截取，
    // 不得按 C 字符串 / 换行拆分或 JSON 编码。
    std::string content = "first line\nsecond line";
    content.push_back('\0');
    content += "\xE4\xBD\xA0\xE5\xA5\xBD";  // UTF-8 "你好"
    ASSERT_TRUE(shm_writer_->write_ui_input("stg_demo", content));

    auto view = next_frame_view(dztrader::FRAME_UI_INPUT);
    ASSERT_TRUE(view.has_value());
    EXPECT_STREQ(view->ext_inst_id(), "stg_demo");
    EXPECT_EQ(view->ext_inst_header().data_size, static_cast<uint32_t>(content.size()));
    EXPECT_EQ(view->ext_inst_payload_size(), content.size());
    const auto* payload = reinterpret_cast<const char*>(view->ext_inst_payload());
    EXPECT_EQ(std::string(payload, view->ext_inst_payload_size()), content);
    // ext_inst 帧布局：帧头 + 72B ext_inst 头 + 8 字节对齐 payload
    EXPECT_EQ(static_cast<std::size_t>(view->frame_size()),
              sizeof(dztrader::FrameHeader) + sizeof(dztrader::ExtInstFrameHeader) +
                  ((content.size() + 7) & ~std::size_t{7}));
}

TEST_F(WebuiShmWriterTest, WriteUiInputNullWriterReturnsFalse) {
    ShmWriter writer{std::shared_ptr<shm::MultiWriter>()};
    EXPECT_FALSE(writer.is_ready());
    EXPECT_FALSE(writer.write_ui_input("stg_demo", "hello"));
    EXPECT_EQ(reader_->next_frame(), nullptr);
}

TEST_F(WebuiShmWriterTest, WriteUiInputEmptyStrategyIdReturnsFalseAndWritesNothing) {
    EXPECT_FALSE(shm_writer_->write_ui_input("", "hello"));
    EXPECT_EQ(reader_->next_frame(), nullptr);
}

TEST_F(WebuiShmWriterTest, WriteProcessControl) {
    ASSERT_TRUE(shm_writer_->write_process_control(platform::ProcessAction::Start, "dzmd_ctp",
                                                   nlohmann::json{{"display_name", "CTP"}}));
    auto view = next_frame_view(dztrader::FRAME_REQUEST_PROCESS_CONTROL);
    ASSERT_TRUE(view.has_value());
    const auto req = parse_payload(*view).get<platform::ProcessControlReq>();
    EXPECT_EQ(req.action, platform::ProcessAction::Start);
    EXPECT_EQ(req.target, "dzmd_ctp");
    ASSERT_TRUE(req.config.has_value());
    EXPECT_EQ(req.config->at("display_name"), "CTP");
}

TEST_F(WebuiShmWriterTest, WriteSetProcessConfig) {
    shm_writer_->write_set_process_config("dzmd_ctp", nlohmann::json{{"log_level", "debug"}});
    auto view = next_frame_view(dztrader::FRAME_SET_PROCESS_CONFIG);
    ASSERT_TRUE(view.has_value());
    const auto req = parse_payload(*view).get<platform::SetProcessConfigReq>();
    EXPECT_EQ(req.target, "dzmd_ctp");
    EXPECT_EQ(req.config.at("log_level"), "debug");
}

TEST_F(WebuiShmWriterTest, WriteQueryAll) {
    shm_writer_->write_query_all();
    auto view = next_frame_view(dztrader::FRAME_QUERY_FULL_SNAPSHOT);
    ASSERT_TRUE(view.has_value());
    EXPECT_EQ(view->ext_payload_size(), 0u);
    EXPECT_EQ(view->frame_size(), sizeof(dztrader::FrameHeader) + sizeof(dztrader::ExtFrameHeader));
}

TEST_F(WebuiShmWriterTest, WriteMdSetConfig) {
    const nlohmann::json payload = {{"op", "set"},
                                    {"params", {{"brokers", nlohmann::json::array({"ctp"})}}}};
    shm_writer_->write_md_set_config("dzmd_ctp", payload);
    auto view = next_frame_view(dztrader::FRAME_SET_MD_CONFIG);
    ASSERT_TRUE(view.has_value());
    EXPECT_STREQ(view->ext_inst_id(), "dzmd_ctp");
    EXPECT_EQ(parse_inst_payload(*view), payload);
}

TEST_F(WebuiShmWriterTest, WriteSetAutoLogin) {
    const nlohmann::json payload = {
        {"enabled", true},
        {"schedules", nlohmann::json::array({{{"time", "08:45"}, {"action", "login"}}})}};
    shm_writer_->write_set_auto_login("dzmd_ctp", payload);
    auto view = next_frame_view(dztrader::FRAME_SET_AUTO_LOGIN);
    ASSERT_TRUE(view.has_value());
    EXPECT_STREQ(view->ext_inst_id(), "dzmd_ctp");
    EXPECT_EQ(parse_inst_payload(*view), payload);
}

TEST_F(WebuiShmWriterTest, WriteSetMdShmConfig) {
    const nlohmann::json payload = {{"page_size_mb", 2},
                                    {"preload_points", {{"08:45", {{"pages", 1}, {"bytes", 0}}}}}};
    shm_writer_->write_set_md_shm_config("dzmd_ctp", payload);
    auto view = next_frame_view(dztrader::FRAME_SET_MD_SHM_CONFIG);
    ASSERT_TRUE(view.has_value());
    EXPECT_STREQ(view->ext_inst_id(), "dzmd_ctp");
    EXPECT_EQ(parse_inst_payload(*view), payload);
}

TEST_F(WebuiShmWriterTest, WriteSetSysmonConfig) {
    // 契约 sysmon §3：SET_SYSMON_CONFIG 定向到固定实例 dzsysmon，payload 为 merge patch 透传
    const nlohmann::json payload = {{"network", {{"hide_virtual", false}}}};
    shm_writer_->write_set_sysmon_config(payload);
    auto view = next_frame_view(dztrader::FRAME_SET_SYSMON_CONFIG);
    ASSERT_TRUE(view.has_value());
    EXPECT_STREQ(view->ext_inst_id(), "dzsysmon");
    EXPECT_EQ(parse_inst_payload(*view), payload);
}

TEST_F(WebuiShmWriterTest, WriteSetSysmonConfigNullWriterWritesNothing) {
    ShmWriter writer{std::shared_ptr<shm::MultiWriter>()};
    writer.write_set_sysmon_config(nlohmann::json{{"network", {{"hide_virtual", true}}}});
    EXPECT_EQ(reader_->next_frame(), nullptr);
}

TEST_F(WebuiShmWriterTest, WriteQuerySysmonClock) {
    // 契约 sysmon §1.1：形态 3 单向下行动作帧——定向到固定实例 dzsysmon、空 payload、无 RTN
    shm_writer_->write_query_sysmon_clock();
    auto view = next_frame_view(dztrader::FRAME_QUERY_SYSMON_CLOCK);
    ASSERT_TRUE(view.has_value());
    EXPECT_STREQ(view->ext_inst_id(), "dzsysmon");
    EXPECT_EQ(view->ext_inst_payload_size(), 0U);
}

TEST_F(WebuiShmWriterTest, WriteQuerySysmonClockNullWriterWritesNothing) {
    ShmWriter writer{std::shared_ptr<shm::MultiWriter>()};
    writer.write_query_sysmon_clock();
    EXPECT_EQ(reader_->next_frame(), nullptr);
}

TEST_F(WebuiShmWriterTest, WriteTdModifyConfig) {
    // 契约 td-config §3：{op, params} 定向到目标交易网关，instance_id = 网关进程名。
    const nlohmann::json payload = {{"op", "AddAccount"},
                                    {"params", {{"account_id", "acc_a"}, {"enabled", true}}}};
    EXPECT_TRUE(shm_writer_->write_td_modify_config("dztd_ctp", payload));
    auto view = next_frame_view(dztrader::FRAME_TD_REQ_MODIFY_CONFIG);
    ASSERT_TRUE(view.has_value());
    EXPECT_STREQ(view->ext_inst_id(), "dztd_ctp");
    EXPECT_EQ(parse_inst_payload(*view), payload);
}

TEST_F(WebuiShmWriterTest, WriteTdModifyConfigEmptyGatewayReturnsFalseAndWritesNothing) {
    // 空网关名无处定向：返回 false（写端点据此映射 503），且不写帧。
    EXPECT_FALSE(shm_writer_->write_td_modify_config("", nlohmann::json{{"op", "AddAccount"}}));
    EXPECT_EQ(reader_->next_frame(), nullptr);
}

TEST_F(WebuiShmWriterTest, WriteTdModifyConfigNullWriterReturnsFalse) {
    ShmWriter writer{std::shared_ptr<shm::MultiWriter>()};
    EXPECT_FALSE(writer.write_td_modify_config("dztd_ctp", nlohmann::json{{"op", "AddAccount"}}));
}

TEST_F(WebuiShmWriterTest, WriteTdConnectWritesAccountPayload) {
    // 契约 td-connection：定向到网关进程（instance_id = 网关名），账户身份在 payload。
    EXPECT_TRUE(shm_writer_->write_td_connect("dztd_ctp", "acc_a"));
    auto view = next_frame_view(dztrader::FRAME_TD_CONNECT);
    ASSERT_TRUE(view.has_value());
    EXPECT_STREQ(view->ext_inst_id(), "dztd_ctp");
    EXPECT_EQ(parse_inst_payload(*view), (nlohmann::json{{"account_id", "acc_a"}}));
}

TEST_F(WebuiShmWriterTest, WriteTdDisconnectWritesAccountPayload) {
    EXPECT_TRUE(shm_writer_->write_td_disconnect("dztd_ctp", "acc_a"));
    auto view = next_frame_view(dztrader::FRAME_TD_DISCONNECT);
    ASSERT_TRUE(view.has_value());
    EXPECT_STREQ(view->ext_inst_id(), "dztd_ctp");
    EXPECT_EQ(parse_inst_payload(*view), (nlohmann::json{{"account_id", "acc_a"}}));
}

TEST_F(WebuiShmWriterTest, WriteTdRefreshReqWritesJsonExtFrame) {
    // 契约 td-refresh：JSON ext 帧、无 instance_id，payload {account_id, request_id}。
    ASSERT_TRUE(shm_writer_->write_td_refresh_req("acc_a", 0));
    auto view = next_frame_view(dztrader::FRAME_TD_REFRESH_REQ);
    ASSERT_TRUE(view.has_value());
    EXPECT_EQ(parse_payload(*view), (nlohmann::json{{"account_id", "acc_a"}, {"request_id", 0}}));
    // 无 instance_id 帧：8B dztrader::ExtFrameHeader（与定向帧的 72B 头区分）。
    EXPECT_EQ(view->frame_size(), sizeof(dztrader::FrameHeader) + sizeof(dztrader::ExtFrameHeader) +
                                      ((view->ext_payload_size() + 7) & ~7u));
}

TEST_F(WebuiShmWriterTest, WriteTdRefreshReqInvalidArgsReturnFalseAndWriteNothing) {
    EXPECT_FALSE(shm_writer_->write_td_refresh_req("", 0));
    EXPECT_EQ(reader_->next_frame(), nullptr);
    ShmWriter writer{std::shared_ptr<shm::MultiWriter>()};
    EXPECT_FALSE(writer.write_td_refresh_req("acc_a", 0));
}

TEST_F(WebuiShmWriterTest, WriteTdSessionEmptyArgsReturnFalseAndWriteNothing) {
    EXPECT_FALSE(shm_writer_->write_td_connect("", "acc_a"));
    EXPECT_FALSE(shm_writer_->write_td_connect("dztd_ctp", ""));
    EXPECT_FALSE(shm_writer_->write_td_disconnect("", "acc_a"));
    EXPECT_FALSE(shm_writer_->write_td_disconnect("dztd_ctp", ""));
    EXPECT_EQ(reader_->next_frame(), nullptr);
}

TEST_F(WebuiShmWriterTest, WriteTdSessionNullWriterReturnsFalse) {
    ShmWriter writer{std::shared_ptr<shm::MultiWriter>()};
    EXPECT_FALSE(writer.write_td_connect("dztd_ctp", "acc_a"));
    EXPECT_FALSE(writer.write_td_disconnect("dztd_ctp", "acc_a"));
}

TEST_F(WebuiShmWriterTest, WriteTdOrderReqWritesBasicFramePayload) {
    // 契约 td-order / rest §2.9.12：basic 帧（无 instance_id），payload = dztrader::OrderReq。
    dztrader::OrderReq req{};
    req.order_id = 4242;
    dztrader::copy_string(req.strategy_id, dztrader::platform::STRATEGY_ID_MANUAL, true);
    dztrader::copy_string(req.account_id, "acc_a", true);
    dztrader::copy_string(req.instrument_id, "rb2601", true);
    req.price = 3512.5;
    req.volume = 2;
    req.direction = dztrader::Direction::Short;
    req.price_type = dztrader::PriceType::Limit;
    req.position_effect = dztrader::PositionEffect::Close;

    ASSERT_TRUE(shm_writer_->write_td_order_req(req));

    auto view = next_frame_view(dztrader::FRAME_TD_ORDER_REQ);
    ASSERT_TRUE(view.has_value());
    // basic 帧：帧长恰为头 + 结构体（无 dztrader::ExtInstFrameHeader），payload 逐字段一致
    EXPECT_EQ(view->frame_size(), sizeof(dztrader::FrameHeader) + sizeof(dztrader::OrderReq));
    const auto& payload = view->payload<dztrader::OrderReq>();
    EXPECT_EQ(payload.order_id, 4242);
    EXPECT_STREQ(payload.strategy_id, dztrader::platform::STRATEGY_ID_MANUAL);
    EXPECT_STREQ(payload.account_id, "acc_a");
    EXPECT_STREQ(payload.instrument_id, "rb2601");
    EXPECT_DOUBLE_EQ(payload.price, 3512.5);
    EXPECT_EQ(payload.volume, 2);
    EXPECT_EQ(payload.direction, dztrader::Direction::Short);
    EXPECT_EQ(payload.price_type, dztrader::PriceType::Limit);
    EXPECT_EQ(payload.position_effect, dztrader::PositionEffect::Close);
}

TEST_F(WebuiShmWriterTest, WriteTdOrderReqNullWriterReturnsFalseAndWritesNothing) {
    ShmWriter writer{std::shared_ptr<shm::MultiWriter>()};
    dztrader::OrderReq req{};
    req.order_id = 1;
    EXPECT_FALSE(writer.write_td_order_req(req));
    EXPECT_EQ(reader_->next_frame(), nullptr);
}

TEST_F(WebuiShmWriterTest, WriteTdOrderCancelReqWritesBasicFramePayload) {
    // 契约 td-order / rest §2.9.13：basic 帧（无 instance_id），payload = dztrader::OrderCancelReq
    // （既有 order_id + 路由 account_id，不分配新编号）。
    dztrader::OrderCancelReq req{};
    req.order_id = 4242;
    dztrader::copy_string(req.account_id, "acc_a", true);

    ASSERT_TRUE(shm_writer_->write_td_order_cancel_req(req));

    auto view = next_frame_view(dztrader::FRAME_TD_ORDER_CANCEL_REQ);
    ASSERT_TRUE(view.has_value());
    // basic 帧：帧长恰为头 + 结构体（无 dztrader::ExtInstFrameHeader），payload 逐字段一致
    EXPECT_EQ(view->frame_size(), sizeof(dztrader::FrameHeader) + sizeof(dztrader::OrderCancelReq));
    const auto& payload = view->payload<dztrader::OrderCancelReq>();
    EXPECT_EQ(payload.order_id, 4242);
    EXPECT_STREQ(payload.account_id, "acc_a");
}

TEST_F(WebuiShmWriterTest, WriteTdOrderCancelReqNullWriterReturnsFalseAndWritesNothing) {
    ShmWriter writer{std::shared_ptr<shm::MultiWriter>()};
    dztrader::OrderCancelReq req{};
    req.order_id = 1;
    EXPECT_FALSE(writer.write_td_order_cancel_req(req));
    EXPECT_EQ(reader_->next_frame(), nullptr);
}

TEST_F(WebuiShmWriterTest, WriteTdPasswordUpdateReqWritesJsonExtFrame) {
    // 契约 td-account-ops / rest §2.9.18：JSON ext 帧、无 instance_id，payload =
    // PasswordUpdateReq（含 SHM 内明文传输的旧/新密码与 request_id）。
    platform::PasswordUpdateReq req;
    req.account_id = "00001";
    req.password_type = "A";
    req.old_password = "old-secret-value";
    req.new_password = "new-secret-value";
    req.currency_id = "CNY";
    req.request_id = 42;

    ASSERT_TRUE(shm_writer_->write_td_password_update_req(req));

    auto view = next_frame_view(dztrader::FRAME_TD_PASSWORD_UPDATE_REQ);
    ASSERT_TRUE(view.has_value());
    // 无 instance_id 帧：8B dztrader::ExtFrameHeader（与定向帧的 72B 头区分）。
    EXPECT_EQ(view->frame_size(), sizeof(dztrader::FrameHeader) + sizeof(dztrader::ExtFrameHeader) +
                                      ((view->ext_payload_size() + 7) & ~7u));
    const nlohmann::json payload = parse_payload(*view);
    // SHM 内密码明文是契约允许的；断言帧内容但**不把密码值写进失败消息/日志**——
    // 用整体 JSON 相等（失败只报 true/false，不展开字段值）与非敏感字段逐项断言。
    const nlohmann::json expected = {
        {"account_id", "00001"},
        {"password_type", "A"},
        {"old_password", "old-secret-value"},
        {"new_password", "new-secret-value"},
        {"currency_id", "CNY"},
        {"request_id", 42},
    };
    EXPECT_TRUE(payload == expected);
    EXPECT_EQ(payload.value("account_id", ""), "00001");
    EXPECT_EQ(payload.value("password_type", ""), "A");
    EXPECT_EQ(payload.value("currency_id", ""), "CNY");
    EXPECT_EQ(payload.value("request_id", 0), 42);
    EXPECT_EQ(payload.size(), 6U);
}

TEST_F(WebuiShmWriterTest, WriteTdPasswordUpdateReqNullWriterReturnsFalse) {
    // 未就绪 writer（底层 MultiWriter 为空）：返回 false，且不写任何帧。
    ShmWriter writer{std::shared_ptr<shm::MultiWriter>()};
    platform::PasswordUpdateReq req;
    req.account_id = "00001";
    req.password_type = "U";
    req.old_password = "old-secret-value";
    req.new_password = "new-secret-value";
    req.request_id = 1;
    EXPECT_FALSE(writer.is_ready());
    EXPECT_FALSE(writer.write_td_password_update_req(req));
    EXPECT_EQ(reader_->next_frame(), nullptr);
}

TEST_F(WebuiShmWriterTest, WriteTdTransferReqWritesJsonExtFrame) {
    // 契约 td-account-ops / rest §2.9.19：JSON ext 帧、无 instance_id，payload =
    // TransferReq（含 SHM 内明文传输的 bank_password / future_password 与 request_id）。
    platform::TransferReq req;
    req.account_id = "00001";
    req.trade_code = "202001";
    req.bank_id = "001";
    req.bank_account = "6222020200112233";
    req.bank_password = "bank-secret-value";
    req.future_password = "future-secret-value";
    req.currency_id = "CNY";
    req.trade_amount = 1000.25;
    req.cust_type = 1;
    req.request_id = 42;

    ASSERT_TRUE(shm_writer_->write_td_transfer_req(req));

    auto view = next_frame_view(dztrader::FRAME_TD_TRANSFER_REQ);
    ASSERT_TRUE(view.has_value());
    // 无 instance_id 帧：8B dztrader::ExtFrameHeader（与定向帧的 72B 头区分）。
    EXPECT_EQ(view->frame_size(), sizeof(dztrader::FrameHeader) + sizeof(dztrader::ExtFrameHeader) +
                                      ((view->ext_payload_size() + 7) & ~7u));
    const nlohmann::json payload = parse_payload(*view);
    // SHM 内密码明文是契约允许的；断言帧内容但**不把密码值写进失败消息/日志**——
    // 用整体 JSON 相等（失败只报 true/false，不展开字段值）与非敏感字段逐项断言。
    const nlohmann::json expected = {
        {"account_id", "00001"},
        {"trade_code", "202001"},
        {"bank_id", "001"},
        {"bank_account", "6222020200112233"},
        {"bank_password", "bank-secret-value"},
        {"future_password", "future-secret-value"},
        {"currency_id", "CNY"},
        {"trade_amount", 1000.25},
        {"cust_type", 1},
        {"request_id", 42},
    };
    EXPECT_TRUE(payload == expected);
    EXPECT_EQ(payload.value("account_id", ""), "00001");
    EXPECT_EQ(payload.value("trade_code", ""), "202001");
    EXPECT_EQ(payload.value("bank_id", ""), "001");
    EXPECT_EQ(payload.value("bank_account", ""), "6222020200112233");
    EXPECT_EQ(payload.value("currency_id", ""), "CNY");
    EXPECT_DOUBLE_EQ(payload.value("trade_amount", 0.0), 1000.25);
    EXPECT_EQ(payload.value("cust_type", -1), 1);
    EXPECT_EQ(payload.value("request_id", 0), 42);
    EXPECT_EQ(payload.size(), 10U);
    EXPECT_FALSE(payload.contains("bank_balance"));
}

TEST_F(WebuiShmWriterTest, WriteTdTransferReqNullWriterReturnsFalse) {
    // 未就绪 writer（底层 MultiWriter 为空）：返回 false，且不写任何帧。
    ShmWriter writer{std::shared_ptr<shm::MultiWriter>()};
    platform::TransferReq req;
    req.account_id = "00001";
    req.trade_code = "202001";
    req.bank_id = "001";
    req.bank_account = "6222020200112233";
    req.bank_password = "bank-secret-value";
    req.future_password = "future-secret-value";
    req.currency_id = "CNY";
    req.trade_amount = 1.0;
    req.cust_type = 0;
    req.request_id = 1;
    EXPECT_FALSE(writer.is_ready());
    EXPECT_FALSE(writer.write_td_transfer_req(req));
    EXPECT_EQ(reader_->next_frame(), nullptr);
}

TEST_F(WebuiShmWriterTest, WriteTdBankBalanceReqWritesJsonExtFrame) {
    // 契约 td-account-ops / rest §2.9.21：JSON ext 帧、无 instance_id，payload =
    // BankBalanceReq（八字段；两密码只在 SHM 内明文传输，无金额/方向/币种之外的多余字段）。
    platform::BankBalanceReq req;
    req.request_id = 42;
    req.account_id = "00001";
    req.bank_id = "001";
    req.bank_account = "6222020200112233";
    req.bank_password = "bank-secret-value";
    req.future_password = "future-secret-value";
    req.currency_id = "CNY";
    req.cust_type = 1;

    ASSERT_TRUE(shm_writer_->write_td_bank_balance_req(req));

    auto view = next_frame_view(dztrader::FRAME_TD_BANK_BALANCE_REQ);
    ASSERT_TRUE(view.has_value());
    // 无 instance_id 帧：8B dztrader::ExtFrameHeader（与定向帧的 72B 头区分）。
    EXPECT_EQ(view->frame_size(), sizeof(dztrader::FrameHeader) + sizeof(dztrader::ExtFrameHeader) +
                                      ((view->ext_payload_size() + 7) & ~7u));
    const nlohmann::json payload = parse_payload(*view);
    // SHM 内密码明文是契约允许的；断言帧内容但**不把密码值写进失败消息/日志**——
    // 用整体 JSON 相等（失败只报 true/false，不展开字段值）与非敏感字段逐项断言。
    const nlohmann::json expected = {
        {"request_id", 42},
        {"account_id", "00001"},
        {"bank_id", "001"},
        {"bank_account", "6222020200112233"},
        {"bank_password", "bank-secret-value"},
        {"future_password", "future-secret-value"},
        {"currency_id", "CNY"},
        {"cust_type", 1},
    };
    EXPECT_TRUE(payload == expected);
    EXPECT_EQ(payload.value("request_id", 0), 42);
    EXPECT_EQ(payload.value("account_id", ""), "00001");
    EXPECT_EQ(payload.value("bank_id", ""), "001");
    EXPECT_EQ(payload.value("bank_account", ""), "6222020200112233");
    EXPECT_EQ(payload.value("currency_id", ""), "CNY");
    EXPECT_EQ(payload.value("cust_type", -1), 1);
    EXPECT_EQ(payload.size(), 8U);
    // 银行余额请求不携带金额/方向/交易代码字段。
    EXPECT_FALSE(payload.contains("trade_amount"));
    EXPECT_FALSE(payload.contains("trade_code"));
    EXPECT_FALSE(payload.contains("direction"));
    EXPECT_FALSE(payload.contains("bank_balance"));
}

TEST_F(WebuiShmWriterTest, WriteTdBankBalanceReqNullWriterReturnsFalse) {
    // 未就绪 writer（底层 MultiWriter 为空）：返回 false，且不写任何帧。
    ShmWriter writer{std::shared_ptr<shm::MultiWriter>()};
    platform::BankBalanceReq req;
    req.request_id = 1;
    req.account_id = "00001";
    req.bank_id = "001";
    req.bank_account = "6222020200112233";
    req.bank_password = "bank-secret-value";
    req.future_password = "future-secret-value";
    req.currency_id = "CNY";
    req.cust_type = 0;
    EXPECT_FALSE(writer.is_ready());
    EXPECT_FALSE(writer.write_td_bank_balance_req(req));
    EXPECT_EQ(reader_->next_frame(), nullptr);
}

TEST_F(WebuiShmWriterTest, WriteNotifiesRegisteredReaders) {
    // 通用规则 §4.1：写帧后必须唤醒等待进程；无 notify 时 wait_for 会超时
    dztrader::shm::NamedSemaphore sem(reader_name_);
    while (sem.wait_for(0)) {
    }  // 清空既有计数，确保唤醒来自本次写帧
    shm_writer_->write_set_event_shm_config(nlohmann::json{{"check_interval_min", 15}});
    EXPECT_TRUE(sem.wait_for(500));
}

TEST_F(WebuiShmWriterTest, NullWriterIsNotReadyAndWritesNothing) {
    // null writer: guard 直接返回；用可观察断言替代纯 no-throw 冒烟
    ShmWriter writer{std::shared_ptr<shm::MultiWriter>()};
    EXPECT_FALSE(writer.is_ready());
    writer.write_set_event_shm_config(nlohmann::json{{"check_interval_min", 5}});
    EXPECT_EQ(reader_->next_frame(), nullptr);  // 无任何帧写入
}

}  // namespace
}  // namespace dztrader::webui
