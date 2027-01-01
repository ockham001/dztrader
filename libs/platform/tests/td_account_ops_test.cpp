#include "test_temp_dir.h"
#include "test_util.h"

#include <gtest/gtest.h>

#include <dztrader/core/core_data_type.h>
#include <dztrader/platform/frame_codec.h>
#include <dztrader/platform/td_account_ops.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <optional>
#include <string>

using dztrader::platform::BankBalanceReq;
using dztrader::platform::BankBalanceRsp;
using dztrader::platform::PasswordUpdateReq;
using dztrader::platform::PasswordUpdateRsp;
using dztrader::platform::TransferReq;
using dztrader::platform::TransferRsp;
using dztrader::shm::ChannelConfig;
using dztrader::shm::ChannelMeta;
using dztrader::shm::MultiWriter;
using dztrader::shm::Reader;

namespace {

class TdAccountOpsTest : public ::testing::Test {
protected:
    std::string channel_name_;
    std::filesystem::path shm_dir_;
    std::shared_ptr<ChannelMeta> meta_;
    std::optional<MultiWriter> writer_;
    std::optional<Reader> reader_;

    static constexpr uint64_t MB = 1024 * 1024;

    void SetUp() override {
        channel_name_ = "dz_test_td_account_ops_" + dztrader::test::unique_suffix();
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
        EXPECT_TRUE(dztrader::shm::test::cleanup_channel(channel_name_, shm_dir_));
    }
};

// 契约 td-account-ops JSON schema 逐字段锁定: key 集合/类型变化必须同步契约
TEST_F(TdAccountOpsTest, TransferReqGoldenJson) {
    dztrader::platform::TransferReq req;
    req.account_id = "account_001";
    req.trade_code = "202001";
    req.bank_id = "1";
    req.bank_account = "6222020200112233";
    req.bank_password = "bank_pw";
    req.future_password = "future_pw";
    req.currency_id = "CNY";
    req.trade_amount = 10000.5;
    req.cust_type = 0;
    req.request_id = 42;

    EXPECT_EQ(nlohmann::json(req), nlohmann::json::parse(R"({
        "account_id": "account_001",
        "trade_code": "202001",
        "bank_id": "1",
        "bank_account": "6222020200112233",
        "bank_password": "bank_pw",
        "future_password": "future_pw",
        "currency_id": "CNY",
        "trade_amount": 10000.5,
        "cust_type": 0,
        "request_id": 42
    })"));
}

TEST_F(TdAccountOpsTest, TransferRspGoldenJson) {
    dztrader::platform::TransferRsp rsp;
    rsp.account_id = "account_001";
    rsp.request_id = 42;
    rsp.trade_code = "202001";
    rsp.error_id = 0;
    rsp.error_msg = "";
    rsp.trade_amount = 10000.5;
    rsp.transfer_status = "0";
    rsp.time = 34200;

    EXPECT_EQ(nlohmann::json(rsp), nlohmann::json::parse(R"({
        "account_id": "account_001",
        "request_id": 42,
        "trade_code": "202001",
        "error_id": 0,
        "error_msg": "",
        "trade_amount": 10000.5,
        "transfer_status": "0",
        "time": 34200
    })"));
    // ADR 0087 决策 3：转账协议删除 bank_balance；RSP/RTN 不含任何密码字段。
    const auto j = nlohmann::json(rsp);
    EXPECT_FALSE(j.contains("bank_balance"));
    EXPECT_FALSE(j.contains("bank_password"));
    EXPECT_FALSE(j.contains("future_password"));
}

// RSP/RTN 共用 schema 的往返：request_id 保留（含 0 = 无法关联）。
TEST_F(TdAccountOpsTest, TransferRspRoundTrip) {
    dztrader::platform::TransferRsp rsp;
    rsp.account_id = "account_001";
    rsp.request_id = 7;
    rsp.trade_code = "202002";
    rsp.error_id = 3;
    rsp.error_msg = "insufficient balance";
    rsp.trade_amount = 1234.5;
    rsp.transfer_status = "1";
    rsp.time = 34200;

    const auto out = nlohmann::json(rsp).get<dztrader::platform::TransferRsp>();
    EXPECT_EQ(out.account_id, rsp.account_id);
    EXPECT_EQ(out.request_id, rsp.request_id);
    EXPECT_EQ(out.trade_code, rsp.trade_code);
    EXPECT_EQ(out.error_id, rsp.error_id);
    EXPECT_EQ(out.error_msg, rsp.error_msg);
    EXPECT_EQ(out.trade_amount, rsp.trade_amount);
    EXPECT_EQ(out.transfer_status, rsp.transfer_status);
    EXPECT_EQ(out.time, rsp.time);

    const auto unmatched =
        nlohmann::json::parse(R"({"account_id":"a1"})").get<dztrader::platform::TransferRsp>();
    EXPECT_EQ(unmatched.request_id, 0);
}

TEST_F(TdAccountOpsTest, PasswordUpdateReqGoldenJson) {
    dztrader::platform::PasswordUpdateReq req;
    req.account_id = "account_001";
    req.password_type = "U";
    req.old_password = "old_pw";
    req.new_password = "new_pw";
    req.currency_id = "";
    req.request_id = 42;

    EXPECT_EQ(nlohmann::json(req), nlohmann::json::parse(R"({
        "account_id": "account_001",
        "password_type": "U",
        "old_password": "old_pw",
        "new_password": "new_pw",
        "currency_id": "",
        "request_id": 42
    })"));
}

TEST_F(TdAccountOpsTest, PasswordUpdateReqFundTypeCarriesCurrencyAndRequestId) {
    dztrader::platform::PasswordUpdateReq req;
    req.account_id = "account_001";
    req.password_type = "A";
    req.old_password = "old_pw";
    req.new_password = "new_pw";
    req.currency_id = "CNY";
    req.request_id = 7;

    const auto round_trip = nlohmann::json(req).get<dztrader::platform::PasswordUpdateReq>();
    EXPECT_EQ(round_trip.account_id, req.account_id);
    EXPECT_EQ(round_trip.password_type, req.password_type);
    EXPECT_EQ(round_trip.old_password, req.old_password);
    EXPECT_EQ(round_trip.new_password, req.new_password);
    EXPECT_EQ(round_trip.currency_id, req.currency_id);
    EXPECT_EQ(round_trip.request_id, req.request_id);
}

TEST_F(TdAccountOpsTest, PasswordUpdateRspGoldenJson) {
    dztrader::platform::PasswordUpdateRsp rsp;
    rsp.account_id = "account_001";
    rsp.password_type = "A";
    rsp.error_id = 3;
    rsp.error_msg = "invalid password";
    rsp.time = 0;
    rsp.request_id = 42;

    EXPECT_EQ(nlohmann::json(rsp), nlohmann::json::parse(R"({
        "account_id": "account_001",
        "password_type": "A",
        "error_id": 3,
        "error_msg": "invalid password",
        "time": 0,
        "request_id": 42
    })"));
    // 契约安全约束：RSP 不含任何密码键（即使请求携带旧/新密码）。
    const auto j = nlohmann::json(rsp);
    EXPECT_FALSE(j.contains("old_password"));
    EXPECT_FALSE(j.contains("new_password"));
}

// WITH_DEFAULT 宽松解码：缺失 request_id/currency_id 收敛为默认值，handler 必须显式校验。
TEST_F(TdAccountOpsTest, PasswordUpdateDecodeMissingFieldsIsLenient) {
    const auto req = nlohmann::json::parse(R"({"account_id":"a1"})")
                         .get<dztrader::platform::PasswordUpdateReq>();
    EXPECT_EQ(req.account_id, "a1");
    EXPECT_EQ(req.request_id, 0);
    EXPECT_EQ(req.currency_id, "");
    EXPECT_EQ(req.password_type, "");
    const auto rsp = nlohmann::json::parse(R"({"account_id":"a1"})")
                         .get<dztrader::platform::PasswordUpdateRsp>();
    EXPECT_EQ(rsp.request_id, 0);
}

TEST_F(TdAccountOpsTest, BankBalanceReqGoldenJson) {
    dztrader::platform::BankBalanceReq req;
    req.request_id = 42;
    req.account_id = "account_001";
    req.bank_id = "1";
    req.bank_account = "6222020200112233";
    req.bank_password = "bank_pw";
    req.future_password = "future_pw";
    req.currency_id = "CNY";
    req.cust_type = 0;

    EXPECT_EQ(nlohmann::json(req), nlohmann::json::parse(R"({
        "request_id": 42,
        "account_id": "account_001",
        "bank_id": "1",
        "bank_account": "6222020200112233",
        "bank_password": "bank_pw",
        "future_password": "future_pw",
        "currency_id": "CNY",
        "cust_type": 0
    })"));
}

TEST_F(TdAccountOpsTest, BankBalanceRspGoldenJson) {
    dztrader::platform::BankBalanceRsp rsp;
    rsp.request_id = 42;
    rsp.account_id = "account_001";
    rsp.bank_id = "1";
    rsp.bank_account = "6222020200112233";
    rsp.currency_id = "CNY";
    rsp.bank_use_amount = 1234.5;
    rsp.bank_fetch_amount = 1000.0;
    rsp.error_id = 0;
    rsp.error_msg = "";
    rsp.time = 34200;

    EXPECT_EQ(nlohmann::json(rsp), nlohmann::json::parse(R"({
        "request_id": 42,
        "account_id": "account_001",
        "bank_id": "1",
        "bank_account": "6222020200112233",
        "currency_id": "CNY",
        "bank_use_amount": 1234.5,
        "bank_fetch_amount": 1000.0,
        "error_id": 0,
        "error_msg": "",
        "time": 34200
    })"));
    // 契约安全约束：余额查询响应不含任何密码字段（请求携带的两密码不得出现在 RSP schema）。
    const auto j = nlohmann::json(rsp);
    EXPECT_FALSE(j.contains("bank_password"));
    EXPECT_FALSE(j.contains("future_password"));
    EXPECT_FALSE(j.contains("old_password"));
    EXPECT_FALSE(j.contains("new_password"));
}

TEST_F(TdAccountOpsTest, BankBalanceRspFailureUsesNullAmounts) {
    dztrader::platform::BankBalanceRsp rsp;
    rsp.request_id = 0;
    rsp.account_id = "account_001";
    rsp.bank_id = "1";
    rsp.bank_account = "6222020200112233";
    rsp.currency_id = "CNY";
    rsp.error_id = 3;
    rsp.error_msg = "invalid password";
    rsp.time = -1;

    const auto j = nlohmann::json(rsp);
    ASSERT_TRUE(j.contains("bank_use_amount"));
    ASSERT_TRUE(j.contains("bank_fetch_amount"));
    EXPECT_TRUE(j["bank_use_amount"].is_null());
    EXPECT_TRUE(j["bank_fetch_amount"].is_null());

    const auto out = j.get<dztrader::platform::BankBalanceRsp>();
    EXPECT_EQ(out.request_id, 0);
    EXPECT_EQ(out.error_id, 3);
    EXPECT_EQ(out.error_msg, "invalid password");
    EXPECT_EQ(out.time, -1);
    EXPECT_FALSE(out.bank_use_amount.has_value());
    EXPECT_FALSE(out.bank_fetch_amount.has_value());
}

TEST_F(TdAccountOpsTest, BankBalanceRoundTrip) {
    dztrader::platform::BankBalanceReq req;
    req.request_id = 7;
    req.account_id = "account_001";
    req.bank_id = "1";
    req.bank_account = "6222020200112233";
    req.bank_password = "bank_pw";
    req.future_password = "future_pw";
    req.currency_id = "USD";
    req.cust_type = 1;

    const auto req_out = nlohmann::json(req).get<dztrader::platform::BankBalanceReq>();
    EXPECT_EQ(req_out.request_id, req.request_id);
    EXPECT_EQ(req_out.account_id, req.account_id);
    EXPECT_EQ(req_out.bank_id, req.bank_id);
    EXPECT_EQ(req_out.bank_account, req.bank_account);
    EXPECT_EQ(req_out.bank_password, req.bank_password);
    EXPECT_EQ(req_out.future_password, req.future_password);
    EXPECT_EQ(req_out.currency_id, req.currency_id);
    EXPECT_EQ(req_out.cust_type, req.cust_type);

    dztrader::platform::BankBalanceRsp rsp;
    rsp.request_id = 7;
    rsp.account_id = "account_001";
    rsp.bank_id = "1";
    rsp.bank_account = "6222020200112233";
    rsp.currency_id = "USD";
    rsp.bank_use_amount = 5000.25;
    rsp.bank_fetch_amount = 4000.0;
    rsp.error_id = 0;
    rsp.error_msg = "";
    rsp.time = 0;

    const auto rsp_out = nlohmann::json(rsp).get<dztrader::platform::BankBalanceRsp>();
    EXPECT_EQ(rsp_out.request_id, rsp.request_id);
    EXPECT_EQ(rsp_out.account_id, rsp.account_id);
    EXPECT_EQ(rsp_out.bank_id, rsp.bank_id);
    EXPECT_EQ(rsp_out.bank_account, rsp.bank_account);
    EXPECT_EQ(rsp_out.currency_id, rsp.currency_id);
    ASSERT_TRUE(rsp_out.bank_use_amount.has_value());
    ASSERT_TRUE(rsp_out.bank_fetch_amount.has_value());
    EXPECT_DOUBLE_EQ(*rsp_out.bank_use_amount, 5000.25);
    EXPECT_DOUBLE_EQ(*rsp_out.bank_fetch_amount, 4000.0);
    EXPECT_EQ(rsp_out.error_id, 0);
    EXPECT_EQ(rsp_out.error_msg, "");
    EXPECT_EQ(rsp_out.time, 0);
}

// 非法值：null 字段/类型不符按严格解码拒绝；缺失字段则按 WITH_DEFAULT 回退默认值，
// handler 接线时必须显式校验必填字段（契约 td-account-ops「校验」节）。
TEST_F(TdAccountOpsTest, BankBalanceDecodeMissingFieldsIsLenientAndRejectsBadTypes) {
    const auto missing = nlohmann::json::parse("{}").get<dztrader::platform::BankBalanceReq>();
    EXPECT_EQ(missing.request_id, 0);
    EXPECT_EQ(missing.account_id, "");
    EXPECT_EQ(missing.currency_id, "");
    EXPECT_EQ(missing.cust_type, 0);

    const auto null_payload =
        nlohmann::json::parse("null").get<dztrader::platform::BankBalanceReq>();
    EXPECT_EQ(null_payload.account_id, "");
    EXPECT_EQ(null_payload.request_id, 0);

    for (const char* bad : {
             R"({"account_id": null})",
             R"({"bank_id": 1})",
             R"({"bank_account": 6222020200112233})",
             R"({"bank_password": 123})",
             R"({"future_password": 123})",
             R"({"currency_id": 1})",
             R"({"cust_type": "0"})",
             R"({"request_id": "42"})",
         }) {
        EXPECT_THROW(nlohmann::json::parse(bad).get<dztrader::platform::BankBalanceReq>(),
                     nlohmann::json::type_error)
            << bad;
    }

    const auto rsp =
        nlohmann::json::parse(R"({"account_id":"a1"})").get<dztrader::platform::BankBalanceRsp>();
    EXPECT_EQ(rsp.request_id, 0);
    EXPECT_EQ(rsp.error_id, 0);
    EXPECT_FALSE(rsp.bank_use_amount.has_value());
    EXPECT_FALSE(rsp.bank_fetch_amount.has_value());
    for (const char* bad : {
             R"({"bank_use_amount": "1.0"})",
             R"({"bank_fetch_amount": "1.0"})",
             R"({"error_id": "0"})",
             R"({"time": "34200"})",
         }) {
        EXPECT_THROW(nlohmann::json::parse(bad).get<dztrader::platform::BankBalanceRsp>(),
                     nlohmann::json::type_error)
            << bad;
    }
    // 金额字段显式 null 合法（失败结果）：解码为 nullopt。
    const auto explicit_null =
        nlohmann::json::parse(R"({"bank_use_amount": null, "bank_fetch_amount": null})")
            .get<dztrader::platform::BankBalanceRsp>();
    EXPECT_FALSE(explicit_null.bank_use_amount.has_value());
    EXPECT_FALSE(explicit_null.bank_fetch_amount.has_value());
    // 宽松解码：number_float 被 value() 接受（1.5 不抛），非法 request_id（小数/0/负数）
    // 由接线 handler 用 is_number_integer + 范围显式校验（契约 td-account-ops「校验」节）。
    EXPECT_NO_THROW(
        nlohmann::json::parse(R"({"request_id": 1.5})").get<dztrader::platform::BankBalanceReq>());
    EXPECT_NO_THROW(
        nlohmann::json::parse(R"({"request_id": 1.5})").get<dztrader::platform::BankBalanceRsp>());
}

// JSON 反序列化 round-trip (未来 dzweb -> td / td -> dzweb 双向使用)
TEST_F(TdAccountOpsTest, RoundTrip) {
    dztrader::platform::TransferReq in;
    in.account_id = "account_001";
    in.trade_code = "202002";
    in.bank_password = "bank_pw";
    in.future_password = "future_pw";
    in.trade_amount = 1234.5;
    in.cust_type = 1;
    in.request_id = 7;

    const auto out = nlohmann::json(in).get<dztrader::platform::TransferReq>();
    EXPECT_EQ(out.account_id, in.account_id);
    EXPECT_EQ(out.trade_code, in.trade_code);
    EXPECT_EQ(out.bank_password, in.bank_password);
    EXPECT_EQ(out.future_password, in.future_password);
    EXPECT_EQ(out.trade_amount, in.trade_amount);
    EXPECT_EQ(out.cust_type, in.cust_type);
    EXPECT_EQ(out.request_id, in.request_id);
}

// 七个帧号均为无 instance_id 的 JSON ext 帧, payload 可解析且 account_id 保留
TEST_F(TdAccountOpsTest, AllFramesAreJsonExtWithoutInstanceId) {
    dztrader::platform::TransferReq transfer_req;
    transfer_req.account_id = "a1";
    dztrader::platform::TransferRsp transfer_rsp;
    transfer_rsp.account_id = "a2";
    dztrader::platform::PasswordUpdateReq password_req;
    password_req.account_id = "a3";
    dztrader::platform::PasswordUpdateRsp password_rsp;
    password_rsp.account_id = "a4";
    dztrader::platform::BankBalanceReq bank_balance_req;
    bank_balance_req.account_id = "a5";
    dztrader::platform::BankBalanceRsp bank_balance_rsp;
    bank_balance_rsp.account_id = "a6";

    ASSERT_TRUE(dztrader::platform::write_ext_json(*writer_, dztrader::FRAME_TD_TRANSFER_REQ,
                                                   transfer_req));
    ASSERT_TRUE(dztrader::platform::write_ext_json(*writer_, dztrader::FRAME_TD_TRANSFER_RSP,
                                                   transfer_rsp));
    ASSERT_TRUE(dztrader::platform::write_ext_json(*writer_, dztrader::FRAME_TD_TRANSFER_RTN,
                                                   transfer_rsp));
    ASSERT_TRUE(dztrader::platform::write_ext_json(*writer_, dztrader::FRAME_TD_PASSWORD_UPDATE_REQ,
                                                   password_req));
    ASSERT_TRUE(dztrader::platform::write_ext_json(*writer_, dztrader::FRAME_TD_PASSWORD_UPDATE_RSP,
                                                   password_rsp));
    ASSERT_TRUE(dztrader::platform::write_ext_json(*writer_, dztrader::FRAME_TD_BANK_BALANCE_REQ,
                                                   bank_balance_req));
    ASSERT_TRUE(dztrader::platform::write_ext_json(*writer_, dztrader::FRAME_TD_BANK_BALANCE_RSP,
                                                   bank_balance_rsp));

    struct Expect {
        dztrader::FrameType type;
        const char* account_id;
    };
    const Expect expects[] = {
        {dztrader::FRAME_TD_TRANSFER_REQ, "a1"},
        {dztrader::FRAME_TD_TRANSFER_RSP, "a2"},
        {dztrader::FRAME_TD_TRANSFER_RTN, "a2"},
        {dztrader::FRAME_TD_PASSWORD_UPDATE_REQ, "a3"},
        {dztrader::FRAME_TD_PASSWORD_UPDATE_RSP, "a4"},
        {dztrader::FRAME_TD_BANK_BALANCE_REQ, "a5"},
        {dztrader::FRAME_TD_BANK_BALANCE_RSP, "a6"},
    };
    for (const auto& e : expects) {
        auto* frame = reader_->next_frame();
        ASSERT_NE(frame, nullptr);
        const auto view = dztrader::shm::FrameView(frame);
        EXPECT_EQ(view.type(), e.type);
        // 无 instance_id: 帧头为 dztrader::ExtFrameHeader (data_size), payload 走 ext_payload
        const auto payload = nlohmann::json::parse(
            reinterpret_cast<const char*>(view.ext_payload()),
            reinterpret_cast<const char*>(view.ext_payload()) + view.ext_payload_size());
        EXPECT_EQ(payload["account_id"], e.account_id);
    }
}

// 契约 td-account-ops 校验节的现状锁定: WITH_DEFAULT 宏对缺失字段/整体 null payload
// 宽松回退默认值 (不抛错), handler 接线时必须显式校验必填字段
TEST_F(TdAccountOpsTest, WithDefaultDecodeIsLenient) {
    const auto missing_fields = nlohmann::json::parse("{}").get<dztrader::platform::TransferReq>();
    EXPECT_EQ(missing_fields.account_id, "");
    EXPECT_EQ(missing_fields.trade_amount, 0.0);

    const auto null_payload = nlohmann::json::parse("null").get<dztrader::platform::TransferReq>();
    EXPECT_EQ(null_payload.account_id, "");

    EXPECT_THROW(
        nlohmann::json::parse(R"({"account_id": null})").get<dztrader::platform::TransferReq>(),
        nlohmann::json::type_error);
}

}  // namespace
