/**
 * @file strategy_console_domain_test.cpp
 * @brief 策略控制台保留配置领域服务（契约 process RTN_STRATEGY_CONSOLE_CONFIG /
 * 契约 webui-ws §2.1、§2.2，issue #1011）。
 *
 * 覆盖：收到 RTN 全量四字段对象后整体覆盖镜像域 `dztraderd.strategy_console_config`、
 * 广播 `strategy_console_config`（无 instance_id、data = 四字段对象）；后到覆盖先到；
 * 非对象 payload 记 WARN 丢弃（不更新镜像、不广播）；镜像未就绪返回 nullopt。
 */

#include "strategy_console_domain_service.h"

#include "mirror_store.h"
#include "process_mirror.h"
#include "ws_broadcaster.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <string>
#include <vector>

namespace dztrader::webui {
namespace {

class FakeBroadcaster : public WsBroadcaster {
public:
    struct Msg {
        std::string type;
        std::string instance_id;
        nlohmann::json data;
    };
    std::vector<Msg> messages;

    void broadcast(const std::string& type,
                   const std::string& instance_id,
                   const nlohmann::json& data) override {
        messages.push_back({.type = type, .instance_id = instance_id, .data = data});
    }
};

nlohmann::json console_config(int rows, int age, int total, int interval) {
    return nlohmann::json{{"max_rows_per_strategy", rows},
                          {"max_age_days", age},
                          {"max_total_rows", total},
                          {"cleanup_interval_sec", interval}};
}

class StrategyConsoleDomainTest : public ::testing::Test {
protected:
    MirrorStore mirror_;
    ProcessMirror process_mirror_{mirror_};
    FakeBroadcaster ws_;
    StrategyConsoleDomainService service_{process_mirror_, ws_};
};

TEST_F(StrategyConsoleDomainTest, UpdatesMirrorDomainAndBroadcastsToAll) {
    const auto payload = console_config(5000, 30, 100000, 3600);
    service_.on_rtn_strategy_console_config(payload);

    // 镜像域挂在固定实例 dztraderd 下，整体覆盖为四字段对象
    const auto& snap = mirror_.snapshot();
    ASSERT_TRUE(snap.contains("dztraderd"));
    ASSERT_TRUE(snap.at("dztraderd").contains("strategy_console_config"));
    EXPECT_EQ(snap.at("dztraderd").at("strategy_console_config"), payload);
    EXPECT_EQ(snap.at("dztraderd").at("strategy_console_config").size(), 4u);
    const auto read_back = process_mirror_.get_console_config();
    ASSERT_TRUE(read_back.has_value());
    EXPECT_EQ(*read_back, payload);

    // 广播所有连接：type=strategy_console_config、instance_id 缺省（空串）、data=四字段
    ASSERT_EQ(ws_.messages.size(), 1u);
    const auto& msg = ws_.messages[0];
    EXPECT_EQ(msg.type, "strategy_console_config");
    EXPECT_EQ(msg.instance_id, "");
    EXPECT_EQ(msg.data, payload);
    EXPECT_EQ(msg.data.size(), 4u);
    EXPECT_FALSE(msg.data.contains("instance_id"));
}

TEST_F(StrategyConsoleDomainTest, LaterPayloadOverwritesEarlierWithoutMerge) {
    const auto first = console_config(5000, 30, 100000, 3600);
    const auto second = console_config(10, 1, 20, 60);
    service_.on_rtn_strategy_console_config(first);
    service_.on_rtn_strategy_console_config(second);

    const auto read_back = process_mirror_.get_console_config();
    ASSERT_TRUE(read_back.has_value());
    EXPECT_EQ(*read_back, second);
    EXPECT_EQ(read_back->size(), 4u);  // 后到覆盖先到（非增量合并）
    EXPECT_EQ(mirror_.snapshot().at("dztraderd").at("strategy_console_config"), second);

    ASSERT_EQ(ws_.messages.size(), 2u);
    EXPECT_EQ(ws_.messages[0].data, first);
    EXPECT_EQ(ws_.messages[1].data, second);
    EXPECT_EQ(ws_.messages[1].instance_id, "");
}

TEST_F(StrategyConsoleDomainTest, NonObjectPayloadIsDroppedWithoutMirrorOrBroadcast) {
    const std::vector<nlohmann::json> bad_payloads = {
        nlohmann::json::array({1, 2, 3}), nlohmann::json("text"), nlohmann::json(42),
        nlohmann::json(nullptr), nlohmann::json(true)};
    for (const auto& payload : bad_payloads) {
        service_.on_rtn_strategy_console_config(payload);
    }
    EXPECT_FALSE(process_mirror_.get_console_config().has_value());
    EXPECT_FALSE(mirror_.snapshot().contains("dztraderd"));
    EXPECT_TRUE(ws_.messages.empty());

    // 已有合法镜像后，非法 payload 不覆盖旧值、不广播
    const auto valid = console_config(5000, 30, 100000, 3600);
    service_.on_rtn_strategy_console_config(valid);
    ASSERT_EQ(ws_.messages.size(), 1u);
    service_.on_rtn_strategy_console_config(nlohmann::json::array());
    const auto read_back = process_mirror_.get_console_config();
    ASSERT_TRUE(read_back.has_value());
    EXPECT_EQ(*read_back, valid);
    EXPECT_EQ(ws_.messages.size(), 1u);
}

TEST_F(StrategyConsoleDomainTest, GetConsoleConfigReturnsNulloptWhenNotReadyOrNotObject) {
    EXPECT_FALSE(process_mirror_.get_console_config().has_value());

    // 镜像中同域存了非对象 → 按未就绪处理
    mirror_.update("dztraderd", "strategy_console_config", nlohmann::json("bad"));
    EXPECT_FALSE(process_mirror_.get_console_config().has_value());
}

}  // namespace
}  // namespace dztrader::webui
