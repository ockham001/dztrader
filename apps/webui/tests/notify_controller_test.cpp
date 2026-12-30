// NotifyCtrl GET /api/notifications 单测（契约 rest §2.6 / 契约 notify-ui / ADR 0098 决策 6）。
//
// 真 handler 直调 + 捕获响应（与 data_browser_controller_test / auth_controller_test 同型）：
// - 返回 `{notifications: [...]}`、条目字段齐全（含可选 `account_id` / `recent`）
// - 顺序保持缓存顺序（旧→新）；折叠条目 `recent` 升序且与缓存条目逐字段一致
// - 边界路径：`notify_cache_ == nullptr` 兜底 200 空数组；`max_size=0`（禁用写入）→ 空列表
// - 响应状态恒 200 且内容类型为 JSON
#include "notify_cache.h"
#include "notify_controller.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <memory>
#include <string>

namespace dztrader::webui {
namespace {

nlohmann::json make_payload(const std::string& source,
                            const std::string& level,
                            const std::string& message,
                            int64_t ts,
                            const std::string& account_id = {}) {
    nlohmann::json payload = {{"source", source},
                              {"level", level},
                              {"message", message},
                              {"timestamp", ts},
                              {"popup", false}};
    if (!account_id.empty()) {
        payload["account_id"] = account_id;
    }
    return payload;
}

class NotifyControllerTest : public ::testing::Test {
protected:
    std::shared_ptr<NotifyCache> cache_ = std::make_shared<NotifyCache>(100, 600);
    std::shared_ptr<NotifyCtrl> ctrl_ = std::make_shared<NotifyCtrl>(nullptr, cache_);

    /// 直接调 handler（不依赖全局 drogon app 路由），捕获 callback 写回的响应。
    static drogon::HttpResponsePtr invoke(const std::shared_ptr<NotifyCtrl>& ctrl) {
        auto req = drogon::HttpRequest::newHttpRequest();
        req->setMethod(drogon::Get);
        req->setPath("/api/notifications");
        drogon::HttpResponsePtr captured;
        ctrl->get_recent(req, [&captured](const drogon::HttpResponsePtr& r) { captured = r; });
        return captured;
    }

    static nlohmann::json parse_body(const drogon::HttpResponsePtr& resp) {
        return nlohmann::json::parse(resp->getBody());
    }

    static void expect_json_200(const drogon::HttpResponsePtr& resp,
                                nlohmann::json* notifications_out = nullptr) {
        ASSERT_NE(resp.get(), nullptr);
        EXPECT_EQ(resp->getStatusCode(), drogon::k200OK);
        EXPECT_EQ(resp->getContentType(), drogon::CT_APPLICATION_JSON);
        const auto body = parse_body(resp);
        ASSERT_TRUE(body.is_object()) << body.dump();
        ASSERT_TRUE(body.contains("notifications")) << body.dump();
        const auto& notifications = body.at("notifications");
        ASSERT_TRUE(notifications.is_array()) << body.dump();
        if (notifications_out != nullptr) {
            *notifications_out = notifications;
        }
    }
};

TEST_F(NotifyControllerTest, EmptyCacheReturns200WithEmptyNotificationsArray) {
    const auto resp = invoke(ctrl_);
    nlohmann::json notifications;
    expect_json_200(resp, &notifications);
    EXPECT_TRUE(notifications.empty());
}

TEST_F(NotifyControllerTest, NullCacheFallsBackTo200EmptyArray) {
    // 空缓存兜底：`notify_cache_ == nullptr` 仍 200 `{"notifications":[]}`（不 500）。
    auto ctrl = std::make_shared<NotifyCtrl>(nullptr, nullptr);
    const auto resp = invoke(ctrl);
    nlohmann::json notifications;
    expect_json_200(resp, &notifications);
    EXPECT_TRUE(notifications.empty());
}

TEST_F(NotifyControllerTest, DisabledCacheReturns200EmptyArray) {
    // max_size=0（禁用写入）：add 不落缓存，REST 返回空列表；handler 仍 200 JSON。
    auto cache = std::make_shared<NotifyCache>(0, 600);
    cache->add(make_payload("dztd_ctp", "warning", "禁写时的通知", 1000));
    ASSERT_TRUE(cache->get_all().empty());
    auto ctrl = std::make_shared<NotifyCtrl>(nullptr, cache);
    const auto resp = invoke(ctrl);
    nlohmann::json notifications;
    expect_json_200(resp, &notifications);
    EXPECT_TRUE(notifications.empty());
}

TEST_F(NotifyControllerTest, ReturnsCachedEntriesInOrderWithFieldsAndRecent) {
    // 缓存顺序（旧→新）：A 未折叠、B 折叠 ×3、C 未折叠。
    cache_->add(make_payload("dztd_ctp", "info", "账户 960390088 登录成功", 1000));
    cache_->add(
        make_payload("dztd_ctp", "warning", "下单被拒：cu2412 错误码 30", 2000, "960390088"));
    ASSERT_TRUE(cache_
                    ->try_fold(make_payload("dztd_ctp", "warning", "下单被拒：cu2412 错误码 31",
                                            2010, "960390088"),
                               2010)
                    .has_value());
    ASSERT_TRUE(cache_
                    ->try_fold(make_payload("dztd_ctp", "warning", "下单被拒：cu2412 错误码 32",
                                            2020, "960390088"),
                               2020)
                    .has_value());
    cache_->add(make_payload("dzmd_ctp", "error", "行情连接失败", 3000));

    const auto cached = cache_->get_all();
    ASSERT_EQ(cached.size(), 3U);

    const auto resp = invoke(ctrl_);
    nlohmann::json notifications;
    expect_json_200(resp, &notifications);
    ASSERT_EQ(notifications.size(), 3U);
    // 顺序与缓存一致（旧→新），逐字段与缓存条目相同（含 recent）。
    for (size_t i = 0; i < cached.size(); ++i) {
        EXPECT_EQ(notifications.at(i), cached.at(i)) << "index=" << i;
    }
    EXPECT_EQ(notifications.at(0).value("message", ""), "账户 960390088 登录成功");
    EXPECT_EQ(notifications.at(1).value("message", ""), "下单被拒：cu2412 错误码 30");
    EXPECT_EQ(notifications.at(2).value("message", ""), "行情连接失败");

    // 字段齐全（含可选 account_id / recent）与类型。
    const auto& folded = notifications.at(1);
    for (const char* key :
         {"source", "level", "message", "timestamp", "popup", "count", "account_id", "recent"}) {
        EXPECT_TRUE(folded.contains(key)) << "missing key=" << key;
    }
    EXPECT_TRUE(folded.at("source").is_string());
    EXPECT_TRUE(folded.at("level").is_string());
    EXPECT_TRUE(folded.at("message").is_string());
    EXPECT_TRUE(folded.at("timestamp").is_number_integer());
    EXPECT_TRUE(folded.at("popup").is_boolean());
    EXPECT_TRUE(folded.at("count").is_number_integer());
    EXPECT_TRUE(folded.at("account_id").is_string());
    EXPECT_TRUE(folded.at("recent").is_array());
    EXPECT_EQ(folded.value("count", 0), 3);
    EXPECT_EQ(folded.value("timestamp", static_cast<int64_t>(0)), 2020);
    EXPECT_EQ(folded.value("account_id", ""), "960390088");

    // 未折叠条目无 recent、count=1；无账户的通知不带 account_id。
    EXPECT_FALSE(notifications.at(0).contains("recent"));
    EXPECT_FALSE(notifications.at(0).contains("account_id"));
    EXPECT_EQ(notifications.at(0).value("count", 0), 1);
    EXPECT_FALSE(notifications.at(2).contains("recent"));
    EXPECT_EQ(notifications.at(2).value("count", 0), 1);

    // 折叠条目 recent 升序（最旧在前、最新在末）且与缓存一致。
    const auto& recent = folded.at("recent");
    ASSERT_EQ(recent.size(), 3U);
    for (size_t i = 0; i < recent.size(); ++i) {
        EXPECT_EQ(recent.at(i).at("timestamp").get<int64_t>(), 2000 + 10 * static_cast<int64_t>(i));
        EXPECT_EQ(recent.at(i).at("message").get<std::string>(),
                  "下单被拒：cu2412 错误码 " + std::to_string(30 + static_cast<int>(i)));
    }
    EXPECT_EQ(recent, cached.at(1).at("recent"));
}

TEST_F(NotifyControllerTest, FoldedEntryWithCountExceedingRecentLengthIsReturnedFolded) {
    // 合法状态 count > recent.length：REST 原样返回折叠结果（recent 上限 20、count 25）。
    for (int k = 1; k <= 25; ++k) {
        const int64_t ts = 1000 + 30 * static_cast<int64_t>(k - 1);
        const auto payload = make_payload("dztd_ctp", "error",
                                          "交易库持久化失败 第 " + std::to_string(k) + " 次", ts);
        if (k == 1) {
            cache_->add(payload);
        } else {
            ASSERT_TRUE(cache_->try_fold(payload, ts).has_value()) << "k=" << k;
        }
    }
    const auto resp = invoke(ctrl_);
    nlohmann::json notifications;
    expect_json_200(resp, &notifications);
    ASSERT_EQ(notifications.size(), 1U);
    const auto& entry = notifications.at(0);
    EXPECT_EQ(entry.value("count", 0), 25);
    EXPECT_EQ(entry.value("message", ""), "交易库持久化失败 第 1 次");
    EXPECT_EQ(entry.value("timestamp", static_cast<int64_t>(0)), 1720);
    ASSERT_TRUE(entry.contains("recent"));
    const auto& recent = entry.at("recent");
    ASSERT_EQ(recent.size(), NotifyCache::kRecentMax);
    EXPECT_LT(static_cast<int>(recent.size()), entry.value("count", 0));
    EXPECT_EQ(recent.front().at("message").get<std::string>(), "交易库持久化失败 第 6 次");
    EXPECT_EQ(recent.back().at("message").get<std::string>(), "交易库持久化失败 第 25 次");
    EXPECT_EQ(entry, cache_->get_all()[0]);
}

}  // namespace
}  // namespace dztrader::webui
