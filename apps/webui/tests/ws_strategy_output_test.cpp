/**
 * @file ws_strategy_output_test.cpp
 * @brief 策略输出订阅（契约 webui-ws §2.3/§2.4/§3、契约 strategy dztrader::FRAME_OUTPUT_UI）。
 *
 * 覆盖：
 * - StrategyOutputSubscriptionManager：subscribe 校验/ack/error、单连接单订阅与切换、
 *   unsubscribe ack、按策略定向推送、连续发送失败 3 次自动退订、失败计数复位、
 *   process_config 移除策略/非策略条目后的主动退订；
 * - parse_output_ui_frame：合法帧字段/UTF-8 替换/完整原文，畸形帧（frame_size、data_size、
 *   instance_id）返回 nullopt；
 * - WsController 集成（FakeConnection + JWT）：admin 订阅 ack 与转发、非 admin/非法目标
 *   error、切换与连接关闭停止推送、on_rtn_process_config 触发 strategy_removed。
 * - 控制台输入回显（#1013）：publish_input_echo 定向与失败计数共用、
 *   forward_strategy_input_echo 的 ts / direction="in"，以及 REST 输入 → UI_INPUT 帧 →
 *   订阅管理员连接回显的端到端用例。
 */

#include "ws_controller.h"
#include "ws_strategy_output.h"
#include "fake_ws_connection.h"
#include "ready_shm_fixture.h"
#include "strategy_controller.h"
#include "strategy_domain_service.h"

#include <drogon/HttpRequest.h>
#include <drogon/WebSocketConnection.h>
#include <dztrader/core/core_data_type.h>
#include <dztrader/types.h>
#include <dztrader/platform/process.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/structs.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <trantor/net/InetAddress.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "jwt.h"
#include "md_control_domain_service.h"
#include "mirror_store.h"
#include "process_mirror.h"
#include "repository.h"
#include "td_account_registry.h"
#include "td_control_domain_service.h"

namespace dztrader::webui {
namespace {

/// 解析 JSON 字符串（用于断言发送回调收到的消息）。
nlohmann::json parse_json(const std::string& raw) { return nlohmann::json::parse(raw); }

/// 在已发送消息中查找指定 type 的第一条。
std::optional<nlohmann::json> find_type(const std::vector<std::string>& messages,
                                        const std::string& type) {
    for (const auto& raw : messages) {
        const auto parsed = nlohmann::json::parse(raw, nullptr, /*allow_exceptions=*/false);
        if (parsed.is_discarded() || !parsed.is_object()) {
            continue;
        }
        if (parsed.value("type", "") == type) {
            return parsed;
        }
    }
    return std::nullopt;
}

/// 计数指定 type 的消息条数。
int count_type(const std::vector<std::string>& messages, const std::string& type) {
    int count = 0;
    for (const auto& raw : messages) {
        const auto parsed = nlohmann::json::parse(raw, nullptr, /*allow_exceptions=*/false);
        if (!parsed.is_discarded() && parsed.is_object() && parsed.value("type", "") == type) {
            ++count;
        }
    }
    return count;
}

// ---------------------------------------------------------------------------
// StrategyOutputSubscriptionManager 单测
// ---------------------------------------------------------------------------

class StrategyOutputSubscriptionTest : public ::testing::Test {
protected:
    /// 发送回调接收方：attempts 记录每次尝试（含失败），sent 仅记录成功发送。
    struct Sink {
        std::vector<std::string> attempts;
        std::vector<std::string> sent;
        bool fail = false;

        StrategyOutputSubscriptionManager::SendFn fn() {
            return [this](const std::string& msg) {
                attempts.push_back(msg);
                if (fail) {
                    return false;
                }
                sent.push_back(msg);
                return true;
            };
        }

        void clear() {
            attempts.clear();
            sent.clear();
        }
    };

    StrategyOutputSubscriptionManager mgr_;
};

TEST_F(StrategyOutputSubscriptionTest, SubscribeRejectsNonAdminAndKeepsOldSubscription) {
    Sink admin_sink;
    int admin_key = 0;
    ASSERT_TRUE(mgr_.handle_subscribe(&admin_key, "stg_a", 1, true, true, admin_sink.fn()));
    admin_sink.clear();

    // 非 admin 订阅被拒：error 带 seq，不建立新订阅，旧订阅保留
    Sink user_sink;
    int user_key = 0;
    EXPECT_FALSE(mgr_.handle_subscribe(&user_key, "stg_a", 2, false, true, user_sink.fn()));
    ASSERT_EQ(user_sink.attempts.size(), 1u);
    const auto err = parse_json(user_sink.attempts[0]);
    EXPECT_EQ(err["type"], "error");
    EXPECT_EQ(err["seq"], 2);
    EXPECT_EQ(err["payload"]["message"], "admin required");

    Sink user_sink2;
    int user_key2 = 0;
    EXPECT_FALSE(mgr_.handle_subscribe(&user_key2, "stg_b", 3, false, true, user_sink2.fn()));

    // 已有旧订阅的同一连接发非 admin 订阅：仍保留原订阅
    EXPECT_FALSE(mgr_.handle_subscribe(&admin_key, "stg_b", 4, false, true, admin_sink.fn()));
    admin_sink.clear();

    EXPECT_EQ(mgr_.publish_output("stg_a", 1000, "a"), 1);
    ASSERT_EQ(admin_sink.sent.size(), 1u);
    EXPECT_EQ(parse_json(admin_sink.sent[0])["payload"]["strategy_id"], "stg_a");
    EXPECT_EQ(mgr_.publish_output("stg_b", 1000, "b"), 0);
    EXPECT_EQ(user_sink2.attempts.size(), 1u);
}

TEST_F(StrategyOutputSubscriptionTest, SubscribeRejectsMissingIdAndUnknownStrategy) {
    Sink sink;
    int key = 0;
    EXPECT_FALSE(mgr_.handle_subscribe(&key, "", 5, true, true, sink.fn()));
    ASSERT_EQ(sink.attempts.size(), 1u);
    const auto missing = parse_json(sink.attempts[0]);
    EXPECT_EQ(missing["type"], "error");
    EXPECT_EQ(missing["seq"], 5);
    EXPECT_EQ(missing["payload"]["message"], "missing strategy_id parameter");
    EXPECT_FALSE(mgr_.has_subscriptions());

    ASSERT_TRUE(mgr_.handle_subscribe(&key, "stg_a", 6, true, true, sink.fn()));
    sink.clear();

    // 策略不存在：error，不建立新订阅，保留旧订阅
    EXPECT_FALSE(mgr_.handle_subscribe(&key, "stg_missing", 7, true, false, sink.fn()));
    ASSERT_EQ(sink.attempts.size(), 1u);
    const auto not_found = parse_json(sink.attempts[0]);
    EXPECT_EQ(not_found["type"], "error");
    EXPECT_EQ(not_found["seq"], 7);
    EXPECT_EQ(not_found["payload"]["message"], "strategy not found");
    sink.clear();

    EXPECT_EQ(mgr_.publish_output("stg_a", 1000, "kept"), 1);
    ASSERT_EQ(sink.sent.size(), 1u);
    EXPECT_EQ(parse_json(sink.sent[0])["payload"]["strategy_id"], "stg_a");
    EXPECT_EQ(mgr_.publish_output("stg_missing", 1000, "dropped"), 0);
}

TEST_F(StrategyOutputSubscriptionTest, SubscribeAckCarriesPayloadAndSeq) {
    Sink sink;
    int key = 0;
    ASSERT_TRUE(mgr_.handle_subscribe(&key, "stg_a", 11, true, true, sink.fn()));
    EXPECT_TRUE(mgr_.has_subscriptions());
    ASSERT_EQ(sink.attempts.size(), 1u);
    const auto ack = parse_json(sink.attempts[0]);
    EXPECT_EQ(ack["type"], "subscribe_strategy_output_ack");
    EXPECT_EQ(ack["seq"], 11);
    EXPECT_EQ(ack["payload"]["strategy_id"], "stg_a");
}

TEST_F(StrategyOutputSubscriptionTest, UnsubscribeClearsAndAcks) {
    Sink sink;
    int key = 0;
    ASSERT_TRUE(mgr_.handle_subscribe(&key, "stg_a", 0, true, true, sink.fn()));
    sink.clear();

    mgr_.handle_unsubscribe(&key, 42, sink.fn());
    ASSERT_EQ(sink.attempts.size(), 1u);
    const auto ack = parse_json(sink.attempts[0]);
    EXPECT_EQ(ack["type"], "unsubscribe_strategy_output_ack");
    EXPECT_EQ(ack["seq"], 42);
    ASSERT_TRUE(ack.contains("payload"));
    EXPECT_TRUE(ack["payload"].is_object());
    EXPECT_TRUE(ack["payload"].empty());
    EXPECT_FALSE(mgr_.has_subscriptions());

    sink.clear();
    EXPECT_EQ(mgr_.publish_output("stg_a", 1000, "after"), 0);
    EXPECT_TRUE(sink.attempts.empty());
}

TEST_F(StrategyOutputSubscriptionTest, PublishDeliversOnlyToSubscribersOfSameStrategy) {
    Sink a1;
    Sink a2;
    Sink b1;
    Sink none;
    int key_a1 = 0;
    int key_a2 = 0;
    int key_b1 = 0;
    int key_none = 0;
    ASSERT_TRUE(mgr_.handle_subscribe(&key_a1, "stg_a", 1, true, true, a1.fn()));
    ASSERT_TRUE(mgr_.handle_subscribe(&key_a2, "stg_a", 2, true, true, a2.fn()));
    ASSERT_TRUE(mgr_.handle_subscribe(&key_b1, "stg_b", 3, true, true, b1.fn()));
    // 未订阅连接（被拒的非 admin）也零输出
    ASSERT_FALSE(mgr_.handle_subscribe(&key_none, "stg_a", 4, false, true, none.fn()));
    a1.clear();
    a2.clear();
    b1.clear();
    none.clear();

    EXPECT_EQ(mgr_.publish_output("stg_a", 123456789, "line-a"), 2);
    ASSERT_EQ(a1.sent.size(), 1u);
    ASSERT_EQ(a2.sent.size(), 1u);
    EXPECT_TRUE(b1.sent.empty());
    EXPECT_TRUE(none.sent.empty());
    EXPECT_TRUE(none.attempts.empty());

    const auto msg = parse_json(a2.sent[0]);
    EXPECT_EQ(msg["type"], "strategy_output");
    EXPECT_EQ(msg["payload"]["strategy_id"], "stg_a");
    EXPECT_EQ(msg["payload"]["direction"], "out");
    EXPECT_EQ(msg["payload"]["ts"], 123456789);
    EXPECT_EQ(msg["payload"]["content"], "line-a");
    ASSERT_TRUE(msg["payload"].contains("ts"));
    EXPECT_FALSE(msg.contains("seq"));

    b1.clear();
    EXPECT_EQ(mgr_.publish_output("stg_b", 123456790, "line-b"), 1);
    ASSERT_EQ(b1.sent.size(), 1u);
    EXPECT_EQ(parse_json(b1.sent[0])["payload"]["content"], "line-b");
    EXPECT_EQ(a1.sent.size(), 1u);  // 未收到 stg_b 输出
    EXPECT_EQ(mgr_.publish_output("stg_other", 123456791, "nobody"), 0);
}

TEST_F(StrategyOutputSubscriptionTest, PublishInputEchoDeliversOnlyToSubscribersOfSameStrategy) {
    Sink a1;
    Sink a2;
    Sink b1;
    Sink none;
    int key_a1 = 0;
    int key_a2 = 0;
    int key_b1 = 0;
    int key_none = 0;
    ASSERT_TRUE(mgr_.handle_subscribe(&key_a1, "stg_a", 1, true, true, a1.fn()));
    ASSERT_TRUE(mgr_.handle_subscribe(&key_a2, "stg_a", 2, true, true, a2.fn()));
    ASSERT_TRUE(mgr_.handle_subscribe(&key_b1, "stg_b", 3, true, true, b1.fn()));
    // 未订阅连接（被拒的非 admin）也零输出
    ASSERT_FALSE(mgr_.handle_subscribe(&key_none, "stg_a", 4, false, true, none.fn()));
    a1.clear();
    a2.clear();
    b1.clear();
    none.clear();

    EXPECT_EQ(mgr_.publish_input_echo("stg_a", 123456789, "typed line"), 2);
    ASSERT_EQ(a1.sent.size(), 1u);
    ASSERT_EQ(a2.sent.size(), 1u);
    EXPECT_TRUE(b1.sent.empty());
    EXPECT_TRUE(none.sent.empty());
    EXPECT_TRUE(none.attempts.empty());

    const auto msg = parse_json(a1.sent[0]);
    EXPECT_EQ(msg["type"], "strategy_output");
    EXPECT_EQ(msg["payload"]["strategy_id"], "stg_a");
    EXPECT_EQ(msg["payload"]["direction"], "in");
    EXPECT_EQ(msg["payload"]["ts"], 123456789);
    EXPECT_EQ(msg["payload"]["content"], "typed line");
    EXPECT_FALSE(msg.contains("seq"));
    EXPECT_EQ(parse_json(a2.sent[0]), msg);

    // direction 不影响订阅口径：publish_output 仍只发同策略订阅连接，direction="out"
    a1.clear();
    a2.clear();
    b1.clear();
    EXPECT_EQ(mgr_.publish_output("stg_a", 123456790, "line-a"), 2);
    ASSERT_EQ(a1.sent.size(), 1u);
    ASSERT_EQ(a2.sent.size(), 1u);
    EXPECT_EQ(parse_json(a1.sent[0])["payload"]["direction"], "out");
    EXPECT_EQ(parse_json(a1.sent[0])["payload"]["content"], "line-a");
    EXPECT_TRUE(b1.sent.empty());
    EXPECT_EQ(mgr_.publish_input_echo("stg_other", 123456791, "nobody"), 0);
}

TEST_F(StrategyOutputSubscriptionTest, PublishInputEchoSharesFailureCountWithOutput) {
    Sink sink;
    int key = 0;
    ASSERT_TRUE(mgr_.handle_subscribe(&key, "stg_a", 0, true, true, sink.fn()));
    sink.clear();
    sink.fail = true;

    // out 两次失败累计 2 次；in 再失败一次即触发同一退订阈值（失败计数共用）
    EXPECT_EQ(mgr_.publish_output("stg_a", 1000, "out-1"), 0);
    EXPECT_EQ(mgr_.publish_output("stg_a", 1001, "out-2"), 0);
    EXPECT_TRUE(mgr_.has_subscriptions());
    EXPECT_EQ(sink.attempts.size(), 2u);
    EXPECT_EQ(mgr_.publish_input_echo("stg_a", 1002, "in-1"), 0);
    ASSERT_EQ(sink.attempts.size(), 4u);  // 2 次 out + 1 次 in + 1 次退订通知
    EXPECT_EQ(parse_json(sink.attempts[1])["payload"]["direction"], "out");
    EXPECT_EQ(parse_json(sink.attempts[2])["payload"]["direction"], "in");
    const auto notice = parse_json(sink.attempts[3]);
    EXPECT_EQ(notice["type"], "strategy_output_unsubscribed");
    EXPECT_EQ(notice["payload"]["strategy_id"], "stg_a");
    EXPECT_EQ(notice["payload"]["reason"], "send failures");
    EXPECT_FALSE(mgr_.has_subscriptions());

    // 退订后 in / out 都不再尝试发送
    EXPECT_EQ(mgr_.publish_input_echo("stg_a", 1003, "in-2"), 0);
    EXPECT_EQ(mgr_.publish_output("stg_a", 1004, "out-3"), 0);
    EXPECT_EQ(sink.attempts.size(), 4u);
}

TEST_F(StrategyOutputSubscriptionTest, ResubscribeReplacesOldStrategyWithoutUnsubscribeNotice) {
    Sink sink;
    int key = 0;
    ASSERT_TRUE(mgr_.handle_subscribe(&key, "stg_a", 1, true, true, sink.fn()));
    sink.clear();
    ASSERT_TRUE(mgr_.handle_subscribe(&key, "stg_b", 2, true, true, sink.fn()));
    ASSERT_EQ(sink.attempts.size(), 1u);
    EXPECT_EQ(parse_json(sink.attempts[0])["type"], "subscribe_strategy_output_ack");
    EXPECT_EQ(count_type(sink.attempts, "strategy_output_unsubscribed"), 0);
    sink.clear();

    EXPECT_EQ(mgr_.publish_output("stg_a", 1000, "old"), 0);
    EXPECT_TRUE(sink.sent.empty());
    EXPECT_EQ(mgr_.publish_output("stg_b", 1000, "new"), 1);
    ASSERT_EQ(sink.sent.size(), 1u);
    EXPECT_EQ(parse_json(sink.sent[0])["payload"]["content"], "new");
}

TEST_F(StrategyOutputSubscriptionTest, ConsecutiveThreeSendFailuresAutoUnsubscribes) {
    Sink sink;
    int key = 0;
    ASSERT_TRUE(mgr_.handle_subscribe(&key, "stg_a", 0, true, true, sink.fn()));
    sink.clear();
    sink.fail = true;

    EXPECT_EQ(mgr_.publish_output("stg_a", 1000, "one"), 0);
    EXPECT_EQ(mgr_.publish_output("stg_a", 1001, "two"), 0);
    EXPECT_TRUE(mgr_.has_subscriptions());
    EXPECT_EQ(sink.attempts.size(), 2u);
    EXPECT_EQ(count_type(sink.attempts, "strategy_output_unsubscribed"), 0);

    EXPECT_EQ(mgr_.publish_output("stg_a", 1002, "three"), 0);
    ASSERT_EQ(sink.attempts.size(), 4u);  // 3 次输出尝试 + 1 次退订通知尝试
    EXPECT_EQ(parse_json(sink.attempts[2])["type"], "strategy_output");
    const auto notice = parse_json(sink.attempts[3]);
    EXPECT_EQ(notice["type"], "strategy_output_unsubscribed");
    EXPECT_EQ(notice["payload"]["strategy_id"], "stg_a");
    EXPECT_EQ(notice["payload"]["reason"], "send failures");
    EXPECT_FALSE(notice.contains("seq"));
    EXPECT_FALSE(mgr_.has_subscriptions());

    // 退订后不再尝试发送
    EXPECT_EQ(mgr_.publish_output("stg_a", 1003, "four"), 0);
    EXPECT_EQ(sink.attempts.size(), 4u);
}

TEST_F(StrategyOutputSubscriptionTest, SuccessfulSendResetsFailureCount) {
    Sink sink;
    int key = 0;
    ASSERT_TRUE(mgr_.handle_subscribe(&key, "stg_a", 0, true, true, sink.fn()));
    sink.clear();

    // 2 败
    sink.fail = true;
    EXPECT_EQ(mgr_.publish_output("stg_a", 1000, "f1"), 0);
    EXPECT_EQ(mgr_.publish_output("stg_a", 1001, "f2"), 0);
    // 1 成（复位）
    sink.fail = false;
    EXPECT_EQ(mgr_.publish_output("stg_a", 1002, "ok"), 1);
    // 再 2 败：仍在订阅（若未复位，这里第 3 次累计失败会退订）
    sink.clear();
    sink.fail = true;
    EXPECT_EQ(mgr_.publish_output("stg_a", 1003, "f3"), 0);
    EXPECT_EQ(mgr_.publish_output("stg_a", 1004, "f4"), 0);
    EXPECT_TRUE(mgr_.has_subscriptions());
    EXPECT_EQ(sink.attempts.size(), 2u);
    EXPECT_EQ(count_type(sink.attempts, "strategy_output_unsubscribed"), 0);

    // 连续第 3 次失败才退订
    EXPECT_EQ(mgr_.publish_output("stg_a", 1005, "f5"), 0);
    ASSERT_EQ(sink.attempts.size(), 4u);
    EXPECT_EQ(parse_json(sink.attempts[3])["type"], "strategy_output_unsubscribed");
    EXPECT_EQ(parse_json(sink.attempts[3])["payload"]["reason"], "send failures");
    EXPECT_FALSE(mgr_.has_subscriptions());
}

TEST_F(StrategyOutputSubscriptionTest, ResubscribeResetsFailureCount) {
    Sink sink;
    int key = 0;
    ASSERT_TRUE(mgr_.handle_subscribe(&key, "stg_a", 0, true, true, sink.fn()));
    sink.clear();

    // 旧订阅累计 2 次失败
    sink.fail = true;
    EXPECT_EQ(mgr_.publish_output("stg_a", 1000, "f1"), 0);
    EXPECT_EQ(mgr_.publish_output("stg_a", 1001, "f2"), 0);
    EXPECT_TRUE(mgr_.has_subscriptions());

    // 切换策略：重置 fail_count（ack 本身因 sink.fail 发送失败也不影响订阅建立）
    ASSERT_TRUE(mgr_.handle_subscribe(&key, "stg_b", 2, true, true, sink.fn()));
    sink.clear();

    EXPECT_EQ(mgr_.publish_output("stg_b", 1002, "f3"), 0);
    EXPECT_EQ(mgr_.publish_output("stg_b", 1003, "f4"), 0);
    EXPECT_TRUE(mgr_.has_subscriptions());
    EXPECT_EQ(sink.attempts.size(), 2u);

    EXPECT_EQ(mgr_.publish_output("stg_b", 1004, "f5"), 0);
    ASSERT_EQ(sink.attempts.size(), 4u);
    const auto notice = parse_json(sink.attempts[3]);
    EXPECT_EQ(notice["type"], "strategy_output_unsubscribed");
    EXPECT_EQ(notice["payload"]["strategy_id"], "stg_b");
    EXPECT_EQ(notice["payload"]["reason"], "send failures");
    EXPECT_FALSE(mgr_.has_subscriptions());
}

TEST_F(StrategyOutputSubscriptionTest, ProcessConfigUpdateUnsubscribesRemovedAndNonStrategy) {
    Sink keep;
    Sink gone;
    Sink non_strategy;
    Sink non_object;
    int key_keep = 0;
    int key_gone = 0;
    int key_non_strategy = 0;
    int key_non_object = 0;
    ASSERT_TRUE(mgr_.handle_subscribe(&key_keep, "stg_a", 1, true, true, keep.fn()));
    ASSERT_TRUE(mgr_.handle_subscribe(&key_gone, "stg_gone", 2, true, true, gone.fn()));
    ASSERT_TRUE(
        mgr_.handle_subscribe(&key_non_strategy, "stg_md", 3, true, true, non_strategy.fn()));
    ASSERT_TRUE(mgr_.handle_subscribe(&key_non_object, "stg_raw", 4, true, true, non_object.fn()));
    keep.clear();
    gone.clear();
    non_strategy.clear();
    non_object.clear();

    const nlohmann::json full_map = {
        {"stg_a", {{"category", "strategy"}}},
        {"stg_md", {{"category", "md"}}},
        {"stg_raw", "not-an-object"},
    };
    mgr_.on_process_config_updated(full_map);

    // 仍在的策略保持订阅、零通知
    EXPECT_TRUE(keep.sent.empty());
    // 消失 / 非策略 / 非对象条目：推 reason=strategy_removed 并清除订阅
    for (const auto& [sink_ptr, strategy_id] : std::vector<std::pair<Sink*, std::string>>{
             {&gone, "stg_gone"}, {&non_strategy, "stg_md"}, {&non_object, "stg_raw"}}) {
        ASSERT_EQ(sink_ptr->sent.size(), 1u) << strategy_id;
        const auto notice = parse_json(sink_ptr->sent[0]);
        EXPECT_EQ(notice["type"], "strategy_output_unsubscribed") << strategy_id;
        EXPECT_EQ(notice["payload"]["strategy_id"], strategy_id);
        EXPECT_EQ(notice["payload"]["reason"], "strategy_removed") << strategy_id;
        EXPECT_FALSE(notice.contains("seq")) << strategy_id;
    }

    EXPECT_EQ(mgr_.publish_output("stg_a", 1000, "still"), 1);
    ASSERT_EQ(keep.sent.size(), 1u);
    EXPECT_EQ(parse_json(keep.sent[0])["payload"]["content"], "still");
    EXPECT_EQ(mgr_.publish_output("stg_gone", 1000, "x"), 0);
    EXPECT_EQ(mgr_.publish_output("stg_md", 1000, "x"), 0);
    EXPECT_EQ(mgr_.publish_output("stg_raw", 1000, "x"), 0);
}

TEST_F(StrategyOutputSubscriptionTest, ProcessConfigUpdateIgnoresNonObjectPayload) {
    Sink sink;
    int key = 0;
    ASSERT_TRUE(mgr_.handle_subscribe(&key, "stg_a", 0, true, true, sink.fn()));
    sink.clear();

    mgr_.on_process_config_updated(nlohmann::json::array());
    EXPECT_TRUE(sink.sent.empty());
    EXPECT_TRUE(mgr_.has_subscriptions());
    EXPECT_EQ(mgr_.publish_output("stg_a", 1000, "kept"), 1);
}

TEST_F(StrategyOutputSubscriptionTest, DropRemovesOnlyClosedConnection) {
    Sink sink_a;
    Sink sink_b;
    int key_a = 0;
    int key_b = 0;
    ASSERT_TRUE(mgr_.handle_subscribe(&key_a, "stg_a", 1, true, true, sink_a.fn()));
    ASSERT_TRUE(mgr_.handle_subscribe(&key_b, "stg_a", 2, true, true, sink_b.fn()));
    sink_a.clear();
    sink_b.clear();

    mgr_.drop(&key_a);
    EXPECT_EQ(mgr_.publish_output("stg_a", 1000, "only-b"), 1);
    EXPECT_TRUE(sink_a.sent.empty());
    ASSERT_EQ(sink_b.sent.size(), 1u);
    EXPECT_EQ(parse_json(sink_b.sent[0])["payload"]["content"], "only-b");
}

// ---------------------------------------------------------------------------
// parse_output_ui_frame 单测
// ---------------------------------------------------------------------------

struct RawFrame {
    std::unique_ptr<std::byte[]> bytes;
    std::size_t size = 0;
};

/// 手工构造对齐的 dztrader::FRAME_OUTPUT_UI 原始帧字节缓冲区（80B 头 + payload）。
RawFrame build_output_ui_frame(std::string instance_id,
                               std::string payload,
                               std::optional<uint32_t> frame_size = std::nullopt,
                               std::optional<uint32_t> data_size = std::nullopt) {
    const std::size_t min_size =
        sizeof(dztrader::FrameHeader) + sizeof(dztrader::ExtInstFrameHeader);
    const std::size_t total = min_size + payload.size();
    auto bytes = std::make_unique<std::byte[]>(total);
    std::memset(bytes.get(), 0, total);

    auto* hdr = reinterpret_cast<dztrader::FrameHeader*>(bytes.get());
    hdr->frame_size = frame_size.value_or(static_cast<uint32_t>(total));
    hdr->frame_type = dztrader::FRAME_OUTPUT_UI;

    auto* ext = reinterpret_cast<dztrader::ExtInstFrameHeader*>(bytes.get() +
                                                                sizeof(dztrader::FrameHeader));
    const std::size_t id_len = std::min(instance_id.size(), sizeof(dztrader::InstanceId));
    std::memcpy(ext->instance_id, instance_id.data(), id_len);
    ext->data_size = data_size.value_or(static_cast<uint32_t>(payload.size()));
    if (!payload.empty()) {
        std::memcpy(bytes.get() + min_size, payload.data(), payload.size());
    }
    return RawFrame{std::move(bytes), total};
}

TEST(ParseOutputUiFrameTest, ParsesFieldsSanitizesUtf8AndKeepsEmbeddedNul) {
    const std::string payload = std::string("ok ") + "\xFF\xFE" + " good \xE4\xBD\xA0\xE5\xA5\xBD" +
                                std::string("\0mid", 4);
    const auto frame = build_output_ui_frame("stg_alpha", payload);
    const auto parsed = parse_output_ui_frame(shm::FrameView(frame.bytes.get()));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->strategy_id, "stg_alpha");
    // 两个非法字节各替换为 U+FFFD（EF BF BD），合法多字节与内嵌 NUL 原样保留
    EXPECT_EQ(parsed->content, std::string("ok ") + "\xEF\xBF\xBD\xEF\xBF\xBD" +
                                   " good \xE4\xBD\xA0\xE5\xA5\xBD" + std::string("\0mid", 4));
}

TEST(ParseOutputUiFrameTest, HonoursDataSizeNotFrameSize) {
    // frame_size 含 padding，data_size 只取前 3 字节；不读取 padding 内容
    const std::string payload = "abcdef";
    const auto frame = build_output_ui_frame("stg_a", payload, std::nullopt, 3u);
    const auto parsed = parse_output_ui_frame(shm::FrameView(frame.bytes.get()));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->content, "abc");
}

TEST(ParseOutputUiFrameTest, KeepsFullContentWithoutTruncation) {
    const std::string payload(300 * 1024, 'x');
    const auto frame = build_output_ui_frame("stg_long", payload);
    const auto parsed = parse_output_ui_frame(shm::FrameView(frame.bytes.get()));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->strategy_id, "stg_long");
    ASSERT_EQ(parsed->content.size(), payload.size());
    EXPECT_EQ(parsed->content, payload);
}

TEST(ParseOutputUiFrameTest, RejectsMalformedFrames) {
    const std::size_t min_size =
        sizeof(dztrader::FrameHeader) + sizeof(dztrader::ExtInstFrameHeader);

    // frame_size 过小（< 头长度）
    {
        const auto frame = build_output_ui_frame("stg_a", "x", static_cast<uint32_t>(min_size - 1));
        EXPECT_FALSE(parse_output_ui_frame(shm::FrameView(frame.bytes.get())).has_value());
    }
    // data_size 越界（> frame_size - 头长度）
    {
        const auto frame = build_output_ui_frame("stg_a", "abc", std::nullopt, 4u);
        EXPECT_FALSE(parse_output_ui_frame(shm::FrameView(frame.bytes.get())).has_value());
    }
    // instance_id 未在 64 字节内 NUL 终止
    {
        const auto frame = build_output_ui_frame(std::string(64, 'x'), "abc");
        EXPECT_FALSE(parse_output_ui_frame(shm::FrameView(frame.bytes.get())).has_value());
    }
    // 空 instance_id
    {
        const auto frame = build_output_ui_frame("", "abc");
        EXPECT_FALSE(parse_output_ui_frame(shm::FrameView(frame.bytes.get())).has_value());
    }
    // 正常帧作为对照（保证上面不是恒 false）
    {
        const auto frame = build_output_ui_frame("stg_a", "abc");
        const auto parsed = parse_output_ui_frame(shm::FrameView(frame.bytes.get()));
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(parsed->content, "abc");
    }
}

// ---------------------------------------------------------------------------
// WsController 集成（FakeConnection + JWT）
// ---------------------------------------------------------------------------

using FakeConnection = dztrader::test::FakeWebSocketConnection;

int64_t epoch_ms_now() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

class StrategyOutputControllerTest : public ::testing::Test {
protected:
    std::shared_ptr<Repository> repo_;
    std::unique_ptr<MirrorStore> mirror_;
    std::shared_ptr<ProcessMirror> process_mirror_;
    std::unique_ptr<MdControlDomainService> md_control_;
    std::unique_ptr<TdAccountRegistry> td_registry_;
    std::unique_ptr<TdControlDomainService> td_control_;
    std::shared_ptr<WsController> controller_;
    WebuiConfig cfg_;

    void SetUp() override {
        repo_ = std::make_shared<Repository>(":memory:");
        repo_->create_user("admin", "Admin", "admin@test.com", "Password!1234", "admin");
        repo_->create_user("plain", "Plain", "plain@test.com", "Password!1234", "user");
        mirror_ = std::make_unique<MirrorStore>();
        process_mirror_ = std::make_shared<ProcessMirror>();
        md_control_ = std::make_unique<MdControlDomainService>(*process_mirror_, nullptr);
        td_registry_ = std::make_unique<TdAccountRegistry>(
            std::make_unique<RepositoryTdAccountRegistryStore>(*repo_));
        td_control_ =
            std::make_unique<TdControlDomainService>(*td_registry_, *process_mirror_, nullptr);
        cfg_.jwt_secret = "test_secret_strategy_output_ws";
        cfg_.admin_password_is_default = false;
        // 镜像：两个策略条目 + 一个非策略条目
        process_mirror_->update_process_configs({
            {"stg_a", {{"category", "strategy"}}},
            {"stg_b", {{"category", "strategy"}}},
            {"dzmd_ctp", {{"category", "md"}}},
        });
        controller_ = std::make_shared<WsController>(cfg_, repo_, nullptr, nullptr, *mirror_,
                                                     *md_control_, *td_control_, *process_mirror_);
    }

    void TearDown() override {
        controller_.reset();
        td_control_.reset();
        td_registry_.reset();
        md_control_.reset();
        process_mirror_.reset();
        mirror_.reset();
    }

    drogon::HttpRequestPtr authenticated_request(const std::string& username) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setParameter(
            "token", jwt_sign(username, cfg_.token_ttl_sec, cfg_.jwt_secret, /*token_version=*/0));
        return req;
    }

    std::shared_ptr<FakeConnection> connect(const std::string& username) {
        auto conn = std::make_shared<FakeConnection>();
        controller_->handleNewConnection(authenticated_request(username), conn);
        EXPECT_TRUE(find_type(conn->sent, "snapshot").has_value()) << "connection handshake failed";
        conn->sent.clear();
        return conn;
    }

    void send_msg(const drogon::WebSocketConnectionPtr& conn, const nlohmann::json& msg) {
        controller_->handleNewMessage(conn, msg.dump(), drogon::WebSocketMessageType::Text);
    }

    static nlohmann::json subscribe_msg(const std::string& strategy_id, uint64_t seq) {
        return {{"type", "subscribe_strategy_output"},
                {"seq", seq},
                {"payload", {{"strategy_id", strategy_id}}}};
    }

    static std::optional<nlohmann::json> find_sent(const FakeConnection& conn,
                                                   const std::string& type) {
        return find_type(conn.sent, type);
    }
};

TEST_F(StrategyOutputControllerTest, AdminSubscribeAckAndForwardOnlyToSubscribedConnections) {
    auto admin_a = connect("admin");
    auto admin_b = connect("admin");
    auto admin_c = connect("admin");
    auto plain = connect("plain");
    admin_a->sent.clear();
    admin_b->sent.clear();
    admin_c->sent.clear();
    plain->sent.clear();

    send_msg(admin_a, subscribe_msg("stg_a", 11));
    const auto ack = find_sent(*admin_a, "subscribe_strategy_output_ack");
    ASSERT_TRUE(ack.has_value());
    EXPECT_EQ((*ack)["seq"].get<uint64_t>(), 11U);
    EXPECT_EQ((*ack)["payload"]["strategy_id"].get<std::string>(), "stg_a");
    EXPECT_FALSE(find_sent(*admin_a, "error").has_value());

    // 同一策略的第二个管理员连接（都应收到）+ 订阅另一策略的连接（验证按策略定向）
    send_msg(admin_b, subscribe_msg("stg_a", 12));
    ASSERT_TRUE(find_sent(*admin_b, "subscribe_strategy_output_ack").has_value());
    send_msg(admin_c, subscribe_msg("stg_b", 13));
    ASSERT_TRUE(find_sent(*admin_c, "subscribe_strategy_output_ack").has_value());
    admin_a->sent.clear();
    admin_b->sent.clear();
    admin_c->sent.clear();
    plain->sent.clear();

    const int64_t before = epoch_ms_now();
    controller_->forward_strategy_output("stg_a", "hello console");
    const int64_t after = epoch_ms_now();

    const auto out = find_sent(*admin_a, "strategy_output");
    ASSERT_TRUE(out.has_value());
    EXPECT_EQ((*out)["payload"]["strategy_id"].get<std::string>(), "stg_a");
    EXPECT_EQ((*out)["payload"]["direction"].get<std::string>(), "out");
    EXPECT_EQ((*out)["payload"]["content"].get<std::string>(), "hello console");
    const int64_t ts = (*out)["payload"]["ts"].get<int64_t>();
    EXPECT_GE(ts, before);
    EXPECT_LE(ts, after);
    EXPECT_EQ(count_type(admin_a->sent, "strategy_output"), 1);
    const auto out_b = find_sent(*admin_b, "strategy_output");
    ASSERT_TRUE(out_b.has_value());
    EXPECT_EQ((*out_b)["payload"]["content"].get<std::string>(), "hello console");
    EXPECT_EQ(count_type(admin_b->sent, "strategy_output"), 1);

    // 非订阅连接（订阅其他策略 / 未订阅）零输出
    EXPECT_FALSE(find_sent(*admin_c, "strategy_output").has_value());
    EXPECT_FALSE(find_sent(*plain, "strategy_output").has_value());
}

TEST_F(StrategyOutputControllerTest, NonAdminSubscribeRejectedAndNotSubscribed) {
    auto plain = connect("plain");
    plain->sent.clear();

    send_msg(plain, subscribe_msg("stg_a", 21));
    const auto err = find_sent(*plain, "error");
    ASSERT_TRUE(err.has_value());
    EXPECT_EQ((*err)["seq"].get<uint64_t>(), 21U);
    EXPECT_EQ((*err)["payload"]["message"].get<std::string>(), "admin required");
    EXPECT_FALSE(find_sent(*plain, "subscribe_strategy_output_ack").has_value());

    plain->sent.clear();
    controller_->forward_strategy_output("stg_a", "secret");
    EXPECT_FALSE(find_sent(*plain, "strategy_output").has_value());
}

TEST_F(StrategyOutputControllerTest, SubscribeRejectsUnknownOrNonStrategyTargets) {
    auto admin = connect("admin");
    uint64_t seq = 30;
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"stg_missing", "strategy not found"},
        {"dzmd_ctp", "strategy not found"},
        {"", "missing strategy_id parameter"},
    };
    for (const auto& [strategy_id, message] : cases) {
        admin->sent.clear();
        send_msg(admin, subscribe_msg(strategy_id, ++seq));
        const auto err = find_sent(*admin, "error");
        ASSERT_TRUE(err.has_value()) << strategy_id;
        EXPECT_EQ((*err)["seq"].get<uint64_t>(), seq);
        EXPECT_EQ((*err)["payload"]["message"].get<std::string>(), message) << strategy_id;
        EXPECT_FALSE(find_sent(*admin, "subscribe_strategy_output_ack").has_value()) << strategy_id;
    }
    admin->sent.clear();
    controller_->forward_strategy_output("stg_a", "x");
    controller_->forward_strategy_output("dzmd_ctp", "x");
    EXPECT_FALSE(find_sent(*admin, "strategy_output").has_value());
}

TEST_F(StrategyOutputControllerTest, SwitchSubscriptionStopsOldStrategyOutput) {
    auto admin = connect("admin");
    admin->sent.clear();
    send_msg(admin, subscribe_msg("stg_a", 41));
    ASSERT_TRUE(find_sent(*admin, "subscribe_strategy_output_ack").has_value());
    admin->sent.clear();

    send_msg(admin, subscribe_msg("stg_b", 42));
    const auto ack = find_sent(*admin, "subscribe_strategy_output_ack");
    ASSERT_TRUE(ack.has_value());
    EXPECT_EQ((*ack)["seq"].get<uint64_t>(), 42U);
    EXPECT_EQ((*ack)["payload"]["strategy_id"].get<std::string>(), "stg_b");
    // 切换目标不推退订通知
    EXPECT_FALSE(find_sent(*admin, "strategy_output_unsubscribed").has_value());
    admin->sent.clear();

    controller_->forward_strategy_output("stg_a", "old");
    EXPECT_FALSE(find_sent(*admin, "strategy_output").has_value());

    controller_->forward_strategy_output("stg_b", "new");
    const auto out = find_sent(*admin, "strategy_output");
    ASSERT_TRUE(out.has_value());
    EXPECT_EQ((*out)["payload"]["strategy_id"].get<std::string>(), "stg_b");
    EXPECT_EQ((*out)["payload"]["content"].get<std::string>(), "new");
    EXPECT_EQ(count_type(admin->sent, "strategy_output"), 1);
}

TEST_F(StrategyOutputControllerTest, UnsubscribeAckAndStopsDelivery) {
    auto admin = connect("admin");
    admin->sent.clear();
    send_msg(admin, subscribe_msg("stg_a", 51));
    ASSERT_TRUE(find_sent(*admin, "subscribe_strategy_output_ack").has_value());
    admin->sent.clear();

    send_msg(admin, {{"type", "unsubscribe_strategy_output"},
                     {"seq", 52},
                     {"payload", nlohmann::json::object()}});
    const auto ack = find_sent(*admin, "unsubscribe_strategy_output_ack");
    ASSERT_TRUE(ack.has_value());
    EXPECT_EQ((*ack)["seq"].get<uint64_t>(), 52U);
    ASSERT_TRUE((*ack)["payload"].is_object());
    EXPECT_TRUE((*ack)["payload"].empty());
    admin->sent.clear();

    controller_->forward_strategy_output("stg_a", "after unsubscribe");
    EXPECT_FALSE(find_sent(*admin, "strategy_output").has_value());
}

TEST_F(StrategyOutputControllerTest, ConnectionClosedDropsSubscription) {
    auto admin = connect("admin");
    admin->sent.clear();
    send_msg(admin, subscribe_msg("stg_a", 61));
    ASSERT_TRUE(find_sent(*admin, "subscribe_strategy_output_ack").has_value());
    admin->sent.clear();

    controller_->handleConnectionClosed(admin);
    admin->sent.clear();
    controller_->forward_strategy_output("stg_a", "after close");
    EXPECT_FALSE(find_sent(*admin, "strategy_output").has_value());
}

TEST_F(StrategyOutputControllerTest, ProcessConfigRemovalPushesStrategyRemoved) {
    auto a = connect("admin");
    auto b = connect("admin");
    a->sent.clear();
    b->sent.clear();
    send_msg(a, subscribe_msg("stg_a", 71));
    send_msg(b, subscribe_msg("stg_b", 72));
    ASSERT_TRUE(find_sent(*a, "subscribe_strategy_output_ack").has_value());
    ASSERT_TRUE(find_sent(*b, "subscribe_strategy_output_ack").has_value());
    a->sent.clear();
    b->sent.clear();

    // 全量进程配置中 stg_a 消失、stg_b 仍在
    controller_->on_rtn_process_config({{"stg_b", {{"category", "strategy"}}}});

    const auto notice = find_sent(*a, "strategy_output_unsubscribed");
    ASSERT_TRUE(notice.has_value());
    EXPECT_EQ((*notice)["payload"]["strategy_id"].get<std::string>(), "stg_a");
    EXPECT_EQ((*notice)["payload"]["reason"].get<std::string>(), "strategy_removed");
    EXPECT_FALSE(notice->contains("seq"));
    EXPECT_FALSE(find_sent(*b, "strategy_output_unsubscribed").has_value());

    a->sent.clear();
    b->sent.clear();
    controller_->forward_strategy_output("stg_a", "gone");
    EXPECT_FALSE(find_sent(*a, "strategy_output").has_value());

    controller_->forward_strategy_output("stg_b", "still subscribed");
    const auto out = find_sent(*b, "strategy_output");
    ASSERT_TRUE(out.has_value());
    EXPECT_EQ((*out)["payload"]["content"].get<std::string>(), "still subscribed");
}

TEST_F(StrategyOutputControllerTest, ForwardInputEchoTsWithinRangeAndOnlyToSubscribedConnections) {
    auto admin_a = connect("admin");
    auto admin_b = connect("admin");
    auto plain = connect("plain");
    admin_a->sent.clear();
    admin_b->sent.clear();
    plain->sent.clear();

    send_msg(admin_a, subscribe_msg("stg_a", 81));
    ASSERT_TRUE(find_sent(*admin_a, "subscribe_strategy_output_ack").has_value());
    admin_a->sent.clear();
    admin_b->sent.clear();

    const int64_t before = epoch_ms_now();
    controller_->forward_strategy_input_echo("stg_a", "echo line");
    const int64_t after = epoch_ms_now();

    const auto in = find_sent(*admin_a, "strategy_output");
    ASSERT_TRUE(in.has_value());
    EXPECT_EQ((*in)["payload"]["strategy_id"].get<std::string>(), "stg_a");
    EXPECT_EQ((*in)["payload"]["direction"].get<std::string>(), "in");
    EXPECT_EQ((*in)["payload"]["content"].get<std::string>(), "echo line");
    const int64_t ts = (*in)["payload"]["ts"].get<int64_t>();
    EXPECT_GE(ts, before);
    EXPECT_LE(ts, after);
    EXPECT_EQ(count_type(admin_a->sent, "strategy_output"), 1);
    EXPECT_FALSE(find_sent(*admin_b, "strategy_output").has_value());
    EXPECT_FALSE(find_sent(*plain, "strategy_output").has_value());
}

TEST_F(StrategyOutputControllerTest, ConsoleInputEchoEndToEndToSubscribedAdminsOnly) {
    // 策略镜像状态 Running（ProcessMirror::update_status 写入 process_status 镜像）
    platform::ProcessStatus running;
    running.name = "stg_a";
    running.state = platform::ChildState::Running;
    process_mirror_->update_status("stg_a", running);

    test::ReadyShmFixture shm("dz_test_webui_console_input_e2e");
    auto writer = std::make_shared<ShmWriter>(shm.writer);
    StrategyDomainService strategy_domain([](const std::string&, const nlohmann::json&) {});
    StrategyCtrl strategy_ctrl(repo_, writer, process_mirror_, strategy_domain,
                               StrategyIoQueryService::DbPathProvider{},
                               [this](const std::string& strategy_id, const std::string& content) {
                                   controller_->forward_strategy_input_echo(strategy_id, content);
                               });

    auto admin_a = connect("admin");
    auto admin_b = connect("admin");
    auto admin_unsubscribed = connect("admin");
    auto plain = connect("plain");
    send_msg(admin_a, subscribe_msg("stg_a", 101));
    send_msg(admin_b, subscribe_msg("stg_a", 102));
    ASSERT_TRUE(find_sent(*admin_a, "subscribe_strategy_output_ack").has_value());
    ASSERT_TRUE(find_sent(*admin_b, "subscribe_strategy_output_ack").has_value());
    // 非 admin 无法建立订阅（error，不建订阅）
    send_msg(plain, subscribe_msg("stg_a", 103));
    ASSERT_TRUE(find_sent(*plain, "error").has_value());
    admin_a->sent.clear();
    admin_b->sent.clear();
    admin_unsubscribed->sent.clear();
    plain->sent.clear();

    const std::string content = "first line\nsecond line \xE4\xBD\xA0\xE5\xA5\xBD";
    auto post_input = [&strategy_ctrl](const std::string& id, const std::string& text) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->getAttributes()->insert("user_id", std::string("admin"));
        req->setBody(nlohmann::json{{"content", text}}.dump());
        drogon::HttpResponsePtr resp;
        strategy_ctrl.console_input(
            req, [&resp](const drogon::HttpResponsePtr& r) { resp = r; }, id);
        return resp;
    };

    const int64_t before = epoch_ms_now();
    auto resp = post_input("stg_a", content);
    const int64_t after = epoch_ms_now();
    ASSERT_NE(resp.get(), nullptr);
    ASSERT_EQ(resp->getStatusCode(), drogon::k200OK);
    EXPECT_EQ(nlohmann::json::parse(resp->getBody()), (nlohmann::json{{"ok", true}}));

    // UI_INPUT 帧确实写入：instance_id=策略 ID，payload=content 原样字节（含换行 / UTF-8）
    bool frame_found = false;
    std::string frame_strategy_id;
    std::string frame_content;
    while (const auto* raw = shm.reader->next_frame()) {
        const shm::FrameView view(raw);
        if (view.type() != dztrader::FRAME_UI_INPUT) {
            continue;
        }
        frame_found = true;
        frame_strategy_id = view.ext_inst_id();
        const auto* payload = reinterpret_cast<const char*>(view.ext_inst_payload());
        frame_content.assign(payload, view.ext_inst_payload_size());
    }
    ASSERT_TRUE(frame_found);
    EXPECT_EQ(frame_strategy_id, "stg_a");
    EXPECT_EQ(frame_content, content);

    // 两个已订阅 admin 连接（含发送者本身）各收到恰好一条 direction="in" 回显
    for (auto* conn : {admin_a.get(), admin_b.get()}) {
        ASSERT_EQ(count_type(conn->sent, "strategy_output"), 1);
        const auto echo = find_sent(*conn, "strategy_output");
        ASSERT_TRUE(echo.has_value());
        EXPECT_EQ((*echo)["payload"]["strategy_id"].get<std::string>(), "stg_a");
        EXPECT_EQ((*echo)["payload"]["direction"].get<std::string>(), "in");
        EXPECT_EQ((*echo)["payload"]["content"].get<std::string>(), content);
        const int64_t ts = (*echo)["payload"]["ts"].get<int64_t>();
        EXPECT_GE(ts, before);
        EXPECT_LE(ts, after);
    }
    // 未订阅 admin 与非 admin 连接零输出
    EXPECT_TRUE(admin_unsubscribed->sent.empty());
    EXPECT_TRUE(plain->sent.empty());

    // 非 Running → 409 strategy_not_running：不写帧、不回显
    platform::ProcessStatus stopped = running;
    stopped.state = platform::ChildState::Stopped;
    process_mirror_->update_status("stg_a", stopped);
    for (auto* conn : {admin_a.get(), admin_b.get(), admin_unsubscribed.get(), plain.get()}) {
        conn->sent.clear();
    }
    auto not_running = post_input("stg_a", "blocked");
    ASSERT_NE(not_running.get(), nullptr);
    ASSERT_EQ(not_running->getStatusCode(), drogon::k409Conflict);
    const auto not_running_body = nlohmann::json::parse(not_running->getBody());
    EXPECT_EQ(not_running_body.value("error", std::string()), "strategy not running");
    EXPECT_EQ(not_running_body.value("code", std::string()), "strategy_not_running");
    EXPECT_FALSE(shm.has_any_frame());
    EXPECT_TRUE(admin_a->sent.empty());
    EXPECT_TRUE(admin_b->sent.empty());
    EXPECT_TRUE(admin_unsubscribed->sent.empty());
    EXPECT_TRUE(plain->sent.empty());

    // 超长（1 MiB + 1）→ 400 input_too_long：不写帧、不回显、不截断
    process_mirror_->update_status("stg_a", running);
    const std::string too_long(1024 * 1024 + 1, 'x');
    auto too_long_resp = post_input("stg_a", too_long);
    ASSERT_NE(too_long_resp.get(), nullptr);
    ASSERT_EQ(too_long_resp->getStatusCode(), drogon::k400BadRequest);
    const auto too_long_body = nlohmann::json::parse(too_long_resp->getBody());
    EXPECT_EQ(too_long_body.value("error", std::string()), "input too long");
    EXPECT_EQ(too_long_body.value("code", std::string()), "input_too_long");
    EXPECT_FALSE(shm.has_any_frame());
    EXPECT_TRUE(admin_a->sent.empty());
    EXPECT_TRUE(admin_b->sent.empty());
    EXPECT_TRUE(admin_unsubscribed->sent.empty());
    EXPECT_TRUE(plain->sent.empty());
}

}  // namespace
}  // namespace dztrader::webui
