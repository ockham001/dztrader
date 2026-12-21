/**
 * @file strategy_domain_service_test.cpp
 * @brief 策略注册结果领域服务（契约 process RTN_STRATEGY_REGISTER / 契约 rest §2.14 /
 *        契约 webui-ws §2.3）：request_id 分配、发起用户映射、ok=true 不带 code/error、
 *        失败保留 code/error、未知 request_id / 已 cancel 请求结果丢弃、多请求独立。
 */

#include "strategy_domain_service.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace dztrader::webui {
namespace {

struct Delivery {
    std::string user_id;
    nlohmann::json payload;
};

class StrategyDomainServiceTest : public ::testing::Test {
protected:
    std::vector<Delivery> sent_;
    std::unique_ptr<StrategyDomainService> domain_;

    void SetUp() override {
        domain_ = std::make_unique<StrategyDomainService>(
            [this](const std::string& user_id, const nlohmann::json& payload) {
                sent_.push_back(Delivery{user_id, payload});
            });
    }

    void TearDown() override { domain_.reset(); }
};

TEST_F(StrategyDomainServiceTest, AllocatesPositiveIncrementingIds) {
    EXPECT_EQ(domain_->create_request("alice"), 1);
    EXPECT_EQ(domain_->create_request("bob"), 2);
    EXPECT_EQ(domain_->create_request("alice"), 3);
}

TEST_F(StrategyDomainServiceTest, SuccessDeliveredOnlyToInitiatorWithoutCodeOrError) {
    const int64_t id = domain_->create_request("alice");
    domain_->on_rtn_strategy_register(nlohmann::json{{"request_id", id}, {"ok", true}});

    ASSERT_EQ(sent_.size(), 1u);
    EXPECT_EQ(sent_[0].user_id, "alice");
    EXPECT_EQ(sent_[0].payload, (nlohmann::json{{"request_id", id}, {"ok", true}}));
    EXPECT_FALSE(sent_[0].payload.contains("code"));
    EXPECT_FALSE(sent_[0].payload.contains("error"));
    EXPECT_FALSE(sent_[0].payload.contains("data"));
}

TEST_F(StrategyDomainServiceTest, FailurePreservesCodeAndError) {
    const int64_t id = domain_->create_request("alice");
    domain_->on_rtn_strategy_register(
        nlohmann::json{{"request_id", id},
                       {"ok", false},
                       {"code", "strategy_exists"},
                       {"error", "strategy already exists: stg_demo"}});

    ASSERT_EQ(sent_.size(), 1u);
    EXPECT_EQ(sent_[0].user_id, "alice");
    EXPECT_EQ(sent_[0].payload.value("request_id", int64_t{0}), id);
    EXPECT_FALSE(sent_[0].payload.at("ok").get<bool>());
    EXPECT_EQ(sent_[0].payload.value("code", ""), "strategy_exists");
    EXPECT_EQ(sent_[0].payload.value("error", ""), "strategy already exists: stg_demo");
}

TEST_F(StrategyDomainServiceTest, FailureWithoutCodeOrErrorOmitsThem) {
    const int64_t id = domain_->create_request("alice");
    domain_->on_rtn_strategy_register(nlohmann::json{{"request_id", id}, {"ok", false}});

    ASSERT_EQ(sent_.size(), 1u);
    EXPECT_EQ(sent_[0].payload, (nlohmann::json{{"request_id", id}, {"ok", false}}));
    EXPECT_FALSE(sent_[0].payload.contains("code"));
    EXPECT_FALSE(sent_[0].payload.contains("error"));
}

TEST_F(StrategyDomainServiceTest, MapsMultipleRequestsIndependently) {
    const int64_t alice_id = domain_->create_request("alice");
    const int64_t bob_id = domain_->create_request("bob");

    domain_->on_rtn_strategy_register(nlohmann::json{{"request_id", bob_id},
                                                     {"ok", false},
                                                     {"code", "invalid_strategy_id"},
                                                     {"error", "invalid strategy id"}});
    ASSERT_EQ(sent_.size(), 1u);
    EXPECT_EQ(sent_[0].user_id, "bob");
    EXPECT_EQ(sent_[0].payload.value("request_id", int64_t{0}), bob_id);

    domain_->on_rtn_strategy_register(nlohmann::json{{"request_id", alice_id}, {"ok", true}});
    ASSERT_EQ(sent_.size(), 2u);
    EXPECT_EQ(sent_[1].user_id, "alice");
    EXPECT_EQ(sent_[1].payload.value("request_id", int64_t{0}), alice_id);
    EXPECT_TRUE(sent_[1].payload.at("ok").get<bool>());

    // 结果只投递一次：同一 request_id 重放不再发送
    domain_->on_rtn_strategy_register(nlohmann::json{{"request_id", alice_id}, {"ok", true}});
    EXPECT_EQ(sent_.size(), 2u);
}

TEST_F(StrategyDomainServiceTest, UnknownRequestIdIsDropped) {
    const int64_t id = domain_->create_request("alice");
    domain_->on_rtn_strategy_register(nlohmann::json{{"request_id", id + 99}, {"ok", true}});
    EXPECT_TRUE(sent_.empty());

    // 合法请求不受影响，仍可正常投递
    domain_->on_rtn_strategy_register(nlohmann::json{{"request_id", id}, {"ok", true}});
    ASSERT_EQ(sent_.size(), 1u);
    EXPECT_EQ(sent_[0].user_id, "alice");
}

TEST_F(StrategyDomainServiceTest, CancelledRequestResultIsDropped) {
    const int64_t id = domain_->create_request("alice");
    domain_->cancel_request(id);
    domain_->on_rtn_strategy_register(nlohmann::json{{"request_id", id}, {"ok", true}});
    EXPECT_TRUE(sent_.empty());

    // cancel 不存在 id 无副作用；其他 pending 仍可投递
    domain_->cancel_request(123456);
    const int64_t next_id = domain_->create_request("bob");
    domain_->on_rtn_strategy_register(nlohmann::json{{"request_id", next_id}, {"ok", true}});
    ASSERT_EQ(sent_.size(), 1u);
    EXPECT_EQ(sent_[0].user_id, "bob");
}

TEST_F(StrategyDomainServiceTest, MalformedPayloadIsDropped) {
    const int64_t id = domain_->create_request("alice");
    domain_->on_rtn_strategy_register(nlohmann::json::array());
    domain_->on_rtn_strategy_register(nlohmann::json{{"ok", true}});
    domain_->on_rtn_strategy_register(nlohmann::json{{"request_id", id}});
    domain_->on_rtn_strategy_register(nlohmann::json{{"request_id", "not-int"}, {"ok", true}});
    EXPECT_TRUE(sent_.empty());
}

}  // namespace
}  // namespace dztrader::webui
