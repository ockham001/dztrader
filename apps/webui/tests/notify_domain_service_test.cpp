// NotifyDomainService 单测（契约 notify-ui / ADR 0060 决策 4/5）。
//
// 覆盖的是**服务层编排**（NotifyCache 自身的折叠算法由 notify_cache_test.cpp 覆盖）：
// - 未命中折叠 → 写入缓存 + 广播**补齐 count** 后的条目（不是原 payload）
// - 命中折叠 → 不新增缓存条目 + 广播**折叠后**的 payload（count 已累加）
// - 转发日志降级为 DEBUG（ADR 0060 决策 5：转发不是独立事件，不得以 WARN 再报一次）
// - 广播条目与缓存条目逐字段一致（含折叠明细 `recent`，ADR 0098 决策 6）：
//   折叠广播带 `recent` 且 `count > 1` 必有；未折叠广播无 `recent`
#include "notify_cache.h"
#include "notify_domain_service.h"

#include <gtest/gtest.h>

#include <spdlog/sinks/base_sink.h>

namespace dztrader::webui {
namespace {

/// 记录日志级别的测试 sink：用于断言「转发日志不得以 WARN/ERROR 出现」。
class LevelCapturingSink : public spdlog::sinks::base_sink<std::mutex> {
public:
    std::vector<spdlog::level::level_enum> levels;

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override { levels.push_back(msg.level); }
    void flush_() override {}
};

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

nlohmann::json make_payload(std::string_view source,
                            std::string_view level,
                            std::string_view message,
                            int64_t ts,
                            std::string_view account_id = {}) {
    nlohmann::json payload = {{"source", source},
                              {"level", level},
                              {"message", message},
                              {"timestamp", ts},
                              {"popup", false}};
    if (!account_id.empty()) {
        payload["account_id"] = account_id;  // 可选账户维度（契约 notify-ui）
    }
    return payload;
}

TEST(NotifyDomainServiceTest, BroadcastsNotifyUiTypeWithEmptyInstanceId) {
    NotifyCache cache(100, 300);
    FakeBroadcaster ws;
    NotifyDomainService svc(cache, ws);

    svc.on_notify_ui(make_payload("dztd_ctp", "warning", "下单被拒 #1", 1000));

    ASSERT_EQ(ws.messages.size(), 1U);
    EXPECT_EQ(ws.messages[0].type, "notify_ui");
    // 契约 notify-ui：source 在 payload 不在帧头，故 instance_id 为空
    EXPECT_TRUE(ws.messages[0].instance_id.empty());
    EXPECT_EQ(ws.messages[0].data.value("message", ""), "下单被拒 #1");
    EXPECT_EQ(ws.messages[0].data.value("count", 0), 1);  // add() 补 count=1
}

TEST(NotifyDomainServiceTest, FirstOccurrenceIsCached) {
    NotifyCache cache(100, 300);
    FakeBroadcaster ws;
    NotifyDomainService svc(cache, ws);

    svc.on_notify_ui(make_payload("dztd_ctp", "warning", "错误 1", 1000));

    ASSERT_EQ(cache.get_all().size(), 1U);
    EXPECT_EQ(cache.get_all()[0].value("count", 0), 1);
}

TEST(NotifyDomainServiceTest, FoldedOccurrenceDoesNotAddCacheEntryButBroadcastsCount) {
    NotifyCache cache(100, 300);
    FakeBroadcaster ws;
    NotifyDomainService svc(cache, ws);

    svc.on_notify_ui(make_payload("dztd_ctp", "warning", "平今仓位不足 1", 1000));
    svc.on_notify_ui(make_payload("dztd_ctp", "warning", "平今仓位不足 2", 1010));

    // 缓存只有一条（折叠），但广播了两次（折叠结果要推给已渲染的 UI 更新计数）
    ASSERT_EQ(cache.get_all().size(), 1U);
    EXPECT_EQ(cache.get_all()[0].value("count", 0), 2);
    ASSERT_EQ(ws.messages.size(), 2U);
    EXPECT_EQ(ws.messages[1].data.value("count", 0), 2);
    // 折叠后广播的仍是首报正文（不因归一化改写用户看到的消息）
    EXPECT_EQ(ws.messages[1].data.value("message", ""), "平今仓位不足 1");
}

TEST(NotifyDomainServiceTest, DifferentLevelsAreNotFolded) {
    NotifyCache cache(100, 300);
    FakeBroadcaster ws;
    NotifyDomainService svc(cache, ws);

    svc.on_notify_ui(make_payload("dztd_ctp", "warning", "连接异常", 1000));
    svc.on_notify_ui(make_payload("dztd_ctp", "error", "连接异常", 1010));

    // 指纹含 level：两个级别是两条不同事件（ADR 0060 决策 2 的直接后果）
    ASSERT_EQ(cache.get_all().size(), 2U);
}

// ADR 0080 决策 7 的服务层回归：两个不同 account_id 的「登录成功」都进缓存、都广播，
// 不因文本归一化同形而被折叠成一条（前端消息中心应是两条独立记录）。
TEST(NotifyDomainServiceTest, DifferentAccountIdsBothCachedAndBroadcast) {
    NotifyCache cache(100, 600);
    FakeBroadcaster ws;
    NotifyDomainService svc(cache, ws);

    svc.on_notify_ui(
        make_payload("dztd_ctp", "info", "账户 960390088 登录成功", 1000, "960390088"));
    svc.on_notify_ui(
        make_payload("dztd_ctp", "info", "账户 960390116 登录成功", 1010, "960390116"));

    ASSERT_EQ(cache.get_all().size(), 2U);
    ASSERT_EQ(ws.messages.size(), 2U);
    EXPECT_EQ(ws.messages[0].data.value("account_id", ""), "960390088");
    EXPECT_EQ(ws.messages[1].data.value("account_id", ""), "960390116");
    EXPECT_EQ(ws.messages[0].data.value("count", 0), 1);
    EXPECT_EQ(ws.messages[1].data.value("count", 0), 1);
}

// 折叠后的广播必须保留 account_id：前端就地更新已有条目时靠它对齐 identity，
// 丢了它会在同文案不同账户之间串条。
TEST(NotifyDomainServiceTest, FoldedBroadcastKeepsAccountId) {
    NotifyCache cache(100, 600);
    FakeBroadcaster ws;
    NotifyDomainService svc(cache, ws);

    svc.on_notify_ui(
        make_payload("dztd_ctp", "info", "账户 960390088 查询到 11 个合约", 1000, "960390088"));
    svc.on_notify_ui(
        make_payload("dztd_ctp", "info", "账户 960390088 查询到 12 个合约", 1010, "960390088"));

    ASSERT_EQ(cache.get_all().size(), 1U);
    ASSERT_EQ(ws.messages.size(), 2U);
    EXPECT_EQ(ws.messages[1].data.value("count", 0), 2);
    EXPECT_EQ(ws.messages[1].data.value("account_id", ""), "960390088");
}

TEST(NotifyDomainServiceTest, ForwardingLogIsNotWarnOrError) {
    // ADR 0060 决策 5：转发轨迹不是独立事件。旧实现把 error 通知打成 WARN，
    // 造成「同一事件在日志里出现 ERROR + WARN 两行」——用户实测报的正是这个。
    // 断言只看「不出现 WARN/ERROR」，**不**反向要求必须有 DEBUG：
    // Release 下 SPDLOG_DEBUG 被编译掉（SPDLOG_ACTIVE_LEVEL），日志行根本不存在，
    // 反向断言会在 Release 假红。这与仓库既有事实一致（见 AGENTS.md 编译期门禁段）。
    auto sink = std::make_shared<LevelCapturingSink>();
    auto logger = std::make_shared<spdlog::logger>("notify_test_sink", sink);
    logger->set_level(spdlog::level::trace);
    auto previous = spdlog::default_logger();
    spdlog::set_default_logger(logger);

    NotifyCache cache(100, 300);
    FakeBroadcaster ws;
    NotifyDomainService svc(cache, ws);
    svc.on_notify_ui(make_payload("dztd_ctp", "error", "交易登录失败", 1000));
    svc.on_notify_ui(make_payload("dztd_ctp", "warning", "下单被拒", 1001));
    svc.on_notify_ui(make_payload("dztd_ctp", "info", "交易连接成功", 1002));

    for (const auto level : sink->levels) {
        EXPECT_LT(level, spdlog::level::warn) << "notify forwarding must not log at WARN/ERROR"
                                                 " (same event must not appear twice in the log)";
    }

    spdlog::set_default_logger(previous);
}

// 折叠广播必须与缓存条目逐字段一致（含 recent），否则 REST 基线与 WS 增量不同形。
TEST(NotifyDomainServiceTest, FoldedBroadcastMatchesCacheEntryWithRecent) {
    NotifyCache cache(100, 300);
    FakeBroadcaster ws;
    NotifyDomainService svc(cache, ws);

    svc.on_notify_ui(make_payload("dztd_ctp", "warning", "下单被拒：cu2412 错误码 30", 1000));
    svc.on_notify_ui(make_payload("dztd_ctp", "warning", "下单被拒：cu2412 错误码 31", 1010));
    svc.on_notify_ui(make_payload("dztd_ctp", "warning", "下单被拒：cu2412 错误码 32", 1020));

    ASSERT_EQ(cache.get_all().size(), 1U);
    ASSERT_EQ(ws.messages.size(), 3U);
    const auto cached = cache.get_all()[0];
    // 最后一次折叠广播与缓存条目完全相同（含 recent / count / timestamp / 顶层 message）。
    EXPECT_EQ(ws.messages[2].data, cached);
    ASSERT_TRUE(ws.messages[2].data.contains("recent"));
    const auto& broadcast_recent = ws.messages[2].data.at("recent");
    ASSERT_TRUE(broadcast_recent.is_array());
    ASSERT_EQ(broadcast_recent.size(), 3U);
    EXPECT_EQ(ws.messages[2].data.value("count", 0), 3);
    EXPECT_EQ(ws.messages[2].data.value("message", ""), "下单被拒：cu2412 错误码 30");
    EXPECT_EQ(ws.messages[2].data.value("timestamp", static_cast<int64_t>(0)), 1020);
    // recent 升序且每项为原始 message。
    for (size_t i = 0; i < broadcast_recent.size(); ++i) {
        EXPECT_EQ(broadcast_recent.at(i).at("timestamp").get<int64_t>(),
                  1000 + 10 * static_cast<int64_t>(i));
        EXPECT_EQ(broadcast_recent.at(i).at("message").get<std::string>(),
                  "下单被拒：cu2412 错误码 " + std::to_string(30 + static_cast<int>(i)));
    }
    // 每条 count > 1 的折叠广播都必带 recent。
    for (size_t i = 1; i < ws.messages.size(); ++i) {
        const auto& data = ws.messages[i].data;
        ASSERT_GT(data.value("count", 1), 1) << data.dump();
        ASSERT_TRUE(data.contains("recent")) << data.dump();
        ASSERT_TRUE(data.at("recent").is_array()) << data.dump();
        EXPECT_EQ(data.at("recent").size(), i + 1);
    }
}

// 未折叠条目广播与缓存一致：无 recent、count=1（发送侧不填，add 补齐）。
TEST(NotifyDomainServiceTest, UnfoldedBroadcastMatchesCacheEntryWithoutRecent) {
    NotifyCache cache(100, 300);
    FakeBroadcaster ws;
    NotifyDomainService svc(cache, ws);

    svc.on_notify_ui(make_payload("dztd_ctp", "warning", "下单被拒：cu2412 错误码 30", 1000));

    ASSERT_EQ(cache.get_all().size(), 1U);
    ASSERT_EQ(ws.messages.size(), 1U);
    EXPECT_EQ(ws.messages[0].data, cache.get_all()[0]);
    EXPECT_FALSE(ws.messages[0].data.contains("recent"));
    EXPECT_EQ(ws.messages[0].data.value("count", 0), 1);
    EXPECT_EQ(ws.messages[0].data.value("message", ""), "下单被拒：cu2412 错误码 30");
}

// 合法状态：count 可大于 recent.length；广播仍与缓存一致（上限 20 丢最旧）。
TEST(NotifyDomainServiceTest, FoldedBroadcastWithCountExceedingRecentLengthMatchesCache) {
    NotifyCache cache(100, 600);
    FakeBroadcaster ws;
    NotifyDomainService svc(cache, ws);

    for (int k = 1; k <= 25; ++k) {
        svc.on_notify_ui(make_payload("dztd_ctp", "error",
                                      "交易库持久化失败 第 " + std::to_string(k) + " 次",
                                      1000 + 30 * static_cast<int64_t>(k - 1)));
    }

    ASSERT_EQ(cache.get_all().size(), 1U);
    ASSERT_EQ(ws.messages.size(), 25U);
    // 首次广播未折叠：无 recent、count=1。
    EXPECT_EQ(ws.messages[0].data.value("count", 0), 1);
    EXPECT_FALSE(ws.messages[0].data.contains("recent"));

    const auto& last = ws.messages.back().data;
    const auto cached = cache.get_all()[0];
    ASSERT_TRUE(last.contains("recent")) << last.dump();
    ASSERT_EQ(last.at("recent").size(), 20U);
    EXPECT_EQ(last.value("count", 0), 25);
    EXPECT_LT(static_cast<int>(last.at("recent").size()), last.value("count", 0));
    EXPECT_EQ(last.value("message", ""), "交易库持久化失败 第 1 次");
    EXPECT_EQ(last.at("recent").front().at("message").get<std::string>(),
              "交易库持久化失败 第 6 次");
    EXPECT_EQ(last.at("recent").back().at("message").get<std::string>(),
              "交易库持久化失败 第 25 次");
    EXPECT_EQ(last, cached);
}

}  // namespace
}  // namespace dztrader::webui
