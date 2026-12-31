// NotifyCache 去重折叠单测（契约 notify-ui / ADR 0060 决策 4 / ADR 0064）。
//
// 覆盖口径：
// - 指纹归一化：订单号 / 时间戳 / 价格不影响指纹（这是「同一事件」的判据）
// - 冷却内合并计数、不新增条目
// - 冷却没到就仍合并（同一故障的延续——只有冷却一个时间判据，无窗口边界）
// - 冷却外作为新事件重现（重置计数）
// - 不同 source / level / 文本 不合并
// - max_size 环形淘汰、count 自动补 1
// - 折叠明细 recent（ADR 0098 决策 6）：首次折叠首项为折叠前首条、追加原始 message、
//   稳定升序、上限 20 丢最旧、顶层 message 保持首条、冷却后新 epoch 无 recent、
//   未折叠条目无 recent（payload 自带 recent 被剥离）、跨 account 各自独立
#include "notify_cache.h"

#include <gtest/gtest.h>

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
    // 可选账户维度（契约 notify-ui / ADR 0080 决策 7）：非空才写出，空 = 与加入前同形。
    if (!account_id.empty()) {
        payload["account_id"] = account_id;
    }
    return payload;
}

// === 归一化 ===

TEST(NotifyNormalizeTest, DigitsReplacedWithSinglePlaceholder) {
    EXPECT_EQ(NotifyCache::normalize("order 12345 rejected"), "order # rejected");
}

TEST(NotifyNormalizeTest, ConsecutiveDigitsCollapseToOne) {
    // 同一事件不同订单号 → 同一归一化文本
    EXPECT_EQ(NotifyCache::normalize("order 1 rejected"),
              NotifyCache::normalize("order 99999 rejected"));
}

TEST(NotifyNormalizeTest, TimeAndPriceTokensNormalized) {
    // 时间串 14:05:23 / 价格 1,234.56 / 日期 2026-11-27 都被收敛成一个 #
    EXPECT_EQ(NotifyCache::normalize("at 14:05:23"), "at #");
    EXPECT_EQ(NotifyCache::normalize("price 1,234.56"), "price #");
    EXPECT_EQ(NotifyCache::normalize("date 2026-11-27"), "date #");
}

TEST(NotifyNormalizeTest, NonDigitsPreserved) {
    // 中文与标点原样保留：归一化只动数字，不得过度合并不同事件
    EXPECT_EQ(NotifyCache::normalize("CTP:平今仓位不足"), "CTP:平今仓位不足");
}

// === 指纹 ===

TEST(NotifyFingerprintTest, SameEventDifferentIdSameFingerprint) {
    const auto a = make_payload("dztd_ctp", "warning", "下单被拒：cu2412 错误码 30", 100);
    const auto b = make_payload("dztd_ctp", "warning", "下单被拒：cu2412 错误码 31", 200);
    EXPECT_EQ(NotifyCache::fingerprint(a), NotifyCache::fingerprint(b));
}

TEST(NotifyFingerprintTest, DifferentSourceDiffersFingerprint) {
    const auto a = make_payload("dztd_ctp", "warning", "连接失败", 100);
    const auto b = make_payload("dzmd_ctp", "warning", "连接失败", 100);
    EXPECT_NE(NotifyCache::fingerprint(a), NotifyCache::fingerprint(b));
}

// ADR 0080 决策 7：account_id 参与指纹。文本归一化会把账户号抹成 `#`，所以
// 「账户 960390088 登录成功」与「账户 960390116 登录成功」纯文本层同形，只有这一维能区分。
TEST(NotifyFingerprintTest, DifferentAccountIdDiffersFingerprint) {
    const auto a = make_payload("dztd_ctp", "info", "账户 960390088 登录成功", 100, "960390088");
    const auto b = make_payload("dztd_ctp", "info", "账户 960390116 登录成功", 100, "960390116");
    EXPECT_EQ(NotifyCache::normalize(a.value("message", "")),
              NotifyCache::normalize(b.value("message", "")))
        << "不同账户号的正文归一化后同形——这是本维度存在的理由";
    EXPECT_NE(NotifyCache::fingerprint(a), NotifyCache::fingerprint(b));
}

// 可选字段的兼容契约：缺失 / 空串与「没有这个维度」完全等价（缓存纯内存、不持久化）。
TEST(NotifyFingerprintTest, MissingOrEmptyAccountIdMatchesLegacyFingerprint) {
    const auto legacy = make_payload("dztd_ctp", "warning", "连接失败 1", 100);
    // 显式写出空串（不是走 helper 的「空则不写字段」分支，否则与 legacy 字节相同、断言恒真）。
    const auto empty_string = [&legacy] {
        nlohmann::json p = legacy;
        p["account_id"] = std::string{};
        return p;
    }();
    const auto non_string = [&legacy] {
        nlohmann::json p = legacy;
        p["account_id"] = 42;  // 类型不符按缺失处理（防御，不抛）
        return p;
    }();
    const std::string fp = NotifyCache::fingerprint(legacy);
    EXPECT_EQ(NotifyCache::fingerprint(empty_string), fp) << "显式空串与字段缺失等价";
    EXPECT_EQ(NotifyCache::fingerprint(non_string), fp) << "类型不符按缺失处理";
}

TEST(NotifyFingerprintTest, DifferentLevelDiffersFingerprint) {
    // ADR 0060 决策 2：同一事件只有一个级别；级别不同即不同事件（不会互相折叠）
    const auto a = make_payload("dztd_ctp", "warning", "连接异常", 100);
    const auto b = make_payload("dztd_ctp", "error", "连接异常", 100);
    EXPECT_NE(NotifyCache::fingerprint(a), NotifyCache::fingerprint(b));
}

TEST(NotifyFingerprintTest, EmptyPayloadReturnsEmptyFingerprint) {
    EXPECT_TRUE(NotifyCache::fingerprint(nlohmann::json::object()).empty());
}

// === 折叠 ===

TEST(NotifyCacheFoldTest, FirstOccurrenceIsNotFolded) {
    NotifyCache cache(100, 300);
    const auto p = make_payload("dztd_ctp", "warning", "平今仓位不足 1", 1000);
    EXPECT_FALSE(cache.try_fold(p, 1000).has_value());
    cache.add(p);
    ASSERT_EQ(cache.get_all().size(), 1U);
    EXPECT_EQ(cache.get_all()[0].value("count", 0), 1);
}

TEST(NotifyCacheFoldTest, WithinCooldownMergesAndIncrementsCount) {
    NotifyCache cache(100, 300);
    const auto p1 = make_payload("dztd_ctp", "warning", "平今仓位不足 1", 1000);
    cache.add(p1);
    // 30 秒后同一事件（订单号不同）→ 命中折叠
    const auto p2 = make_payload("dztd_ctp", "warning", "平今仓位不足 2", 1030);
    const auto folded = cache.try_fold(p2, 1030);
    ASSERT_TRUE(folded.has_value());
    EXPECT_EQ(folded->value("count", 0), 2);
    EXPECT_EQ(folded->value("timestamp", static_cast<int64_t>(0)), 1030);  // 最后发生时间更新
    EXPECT_EQ(cache.get_all().size(), 1U);                                 // 不新增条目
}

TEST(NotifyCacheFoldTest, WithinCooldownDoesNotAddNewEntry) {
    NotifyCache cache(100, 300);
    cache.add(make_payload("dztd_ctp", "warning", "错误 1", 1000));
    const auto folded = cache.try_fold(make_payload("dztd_ctp", "warning", "错误 2", 1030), 1030);
    ASSERT_TRUE(folded.has_value());  // 命中折叠：调用方不应再 add
    EXPECT_EQ(cache.get_all().size(), 1U);
    EXPECT_EQ(cache.get_all()[0].value("count", 0), 2);
}

TEST(NotifyCacheFoldTest, MidCooldownStillMerges) {
    // 冷却未到（+200s / 冷却 300s）：同一故障的延续，仍合并（只有一个时间判据，无窗口边界）
    NotifyCache cache(100, 300);
    cache.add(make_payload("dztd_ctp", "error", "持久化失败 1", 1000));
    const auto folded =
        cache.try_fold(make_payload("dztd_ctp", "error", "持久化失败 2", 1200), 1200);
    ASSERT_TRUE(folded.has_value());
    EXPECT_EQ(folded->value("count", 0), 2);
    EXPECT_EQ(cache.get_all().size(), 1U);
}

TEST(NotifyCacheFoldTest, SustainedFailureCadenceFoldsAndAccumulatesCount) {
    // #530 M1 回归：生产配置 = 持续通知间隔 5 分钟（300s）、去重冷却 10 分钟（600s）。
    // 每 5 分钟一条同文案必须折叠成一条并累加 count；旧默认配置 300/300 时 age>=300
    // 每次都被判成新条目，count 永远为 1、缓存被同一故障刷满（这条测试锁住新关系）。
    // 文案是 prose（#539 M5）：正文里不再有 `| path=…`，fold 只依赖 source+level+归一化文本。
    NotifyCache cache(100, 600);
    const auto payload = [](int64_t ts) {
        return make_payload("dztd_ctp", "error", "交易库持久化失败，数据暂未落盘；正在自动重试",
                            ts);
    };
    cache.add(payload(1000));
    for (int i = 1; i <= 5; ++i) {
        const int64_t ts = 1000 + 300 * i;
        const auto folded = cache.try_fold(payload(ts), ts);
        ASSERT_TRUE(folded.has_value()) << "i=" << i;
        EXPECT_EQ(folded->value("count", 0), i + 1);
    }
    ASSERT_EQ(cache.get_all().size(), 1U);
    EXPECT_EQ(cache.get_all()[0].value("count", 0), 6);
}

TEST(NotifyCacheFoldTest, BeyondCooldownBecomesNewEvent) {
    // 冷却 300s 已过：允许作为新条目重现，计数重置
    NotifyCache cache(100, 300);
    cache.add(make_payload("dztd_ctp", "error", "持久化失败 1", 1000));
    const auto folded =
        cache.try_fold(make_payload("dztd_ctp", "error", "持久化失败 2", 1400), 1400);
    EXPECT_FALSE(folded.has_value());  // 不折叠 → 调用方 add() 新增一条
    cache.add(make_payload("dztd_ctp", "error", "持久化失败 2", 1400));
    EXPECT_EQ(cache.get_all().size(), 2U);
    EXPECT_EQ(cache.get_all()[1].value("count", 0), 1);  // 新条目计数重置
}

TEST(NotifyCacheFoldTest, DifferentEventsDoNotMerge) {
    NotifyCache cache(100, 300);
    cache.add(make_payload("dztd_ctp", "warning", "下单被拒", 1000));
    const auto folded = cache.try_fold(make_payload("dztd_ctp", "warning", "撤单被拒", 1010), 1010);
    EXPECT_FALSE(folded.has_value());
}

TEST(NotifyCacheFoldTest, EmptySourceStillFoldsOnText) {
    // source 缺失但文本相同：仍按消息内容折叠（剥掉空 source 后的指纹一致）
    NotifyCache cache(100, 300);
    cache.add(make_payload("", "error", "未知错误 1", 1000));
    const auto folded = cache.try_fold(make_payload("", "error", "未知错误 2", 1010), 1010);
    ASSERT_TRUE(folded.has_value());
    EXPECT_EQ(folded->value("count", 0), 2);
}

// **本票唯一直接锁住「张冠李戴」bug 的回归**（AC）：两个不同 account_id 的
// 「登录成功」在冷却内不得折叠——否则消息中心会显示成一条 ×2，把 A 账户的登录挂到 B 上。
TEST(NotifyCacheFoldTest, DifferentAccountIdsLoginSuccessNotFolded) {
    NotifyCache cache(100, 600);
    const auto a = make_payload("dztd_ctp", "info", "账户 960390088 登录成功", 1000, "960390088");
    cache.add(a);
    ASSERT_EQ(cache.get_all().size(), 1U);

    // 不同账户、同一分钟：不折叠 → 调用方 add() 新增独立条目。
    const auto b = make_payload("dztd_ctp", "info", "账户 960390116 登录成功", 1010, "960390116");
    EXPECT_FALSE(cache.try_fold(b, 1010).has_value());
    cache.add(b);
    ASSERT_EQ(cache.get_all().size(), 2U);
    EXPECT_EQ(cache.get_all()[0].value("account_id", ""), "960390088");
    EXPECT_EQ(cache.get_all()[1].value("account_id", ""), "960390116");
    EXPECT_EQ(cache.get_all()[0].value("count", 0), 1);
    EXPECT_EQ(cache.get_all()[1].value("count", 0), 1);

    // 同一账户再次登录成功（文案里的展示名不变、账户号被归一化）→ 仍折叠成 ×2。
    const auto a2 = make_payload("dztd_ctp", "info", "账户 960390088 登录成功", 1020, "960390088");
    const auto folded = cache.try_fold(a2, 1020);
    ASSERT_TRUE(folded.has_value());
    EXPECT_EQ(folded->value("count", 0), 2);
    EXPECT_EQ(cache.get_all().size(), 2U);
}

// === 开关与上限 ===

TEST(NotifyCacheFoldTest, DisabledWhenCooldownNonPositive) {
    NotifyCache cache(100, 0);  // 去重关闭（唯一开关：冷却 <= 0，ADR 0064）
    cache.add(make_payload("dztd_ctp", "warning", "错误 1", 1000));
    EXPECT_FALSE(
        cache.try_fold(make_payload("dztd_ctp", "warning", "错误 2", 1010), 1010).has_value());
}

TEST(NotifyCacheFoldTest, DisabledWhenMaxSizeZero) {
    NotifyCache cache(0, 300);  // 缓存禁用
    EXPECT_FALSE(cache.try_fold(make_payload("a", "error", "x 1", 1), 1).has_value());
    cache.add(make_payload("a", "error", "x 1", 1));
    EXPECT_TRUE(cache.get_all().empty());
}

TEST(NotifyCacheFoldTest, MaxSizeEvictsOldest) {
    NotifyCache cache(2, 300);
    cache.add(make_payload("s", "info", "消息 1", 1000));
    cache.add(make_payload("s", "info", "消息 2", 1001));
    cache.add(make_payload("s", "info", "消息 3", 1002));
    ASSERT_EQ(cache.get_all().size(), 2U);
    EXPECT_EQ(cache.get_all()[0].value("message", ""), "消息 2");
    EXPECT_EQ(cache.get_all()[1].value("message", ""), "消息 3");
}

// #539 M1 / ADR 0064：去重不再有「窗口」参数——历史实现里它从未参与判定（只有 `<=0`
// 开关作用），填 60 还是 600 行为完全相同。本用例锁住「冷却就是唯一时间判据」：
// 冷却内的间隔无论多大都折叠，冷却一到（`age >= cooldown`）就成为新条目。
TEST(NotifyCacheFoldTest, CooldownIsTheOnlyTimeCriterion) {
    NotifyCache cache(100, 300);
    cache.add(make_payload("s", "error", "故障 1", 1000));
    // 冷却内（289s）合并；折叠把 timestamp 推到 1289
    ASSERT_TRUE(cache.try_fold(make_payload("s", "error", "故障 2", 1289), 1289).has_value());
    EXPECT_EQ(cache.get_all()[0].value("count", 0), 2);
    // 距最后发生恰好 cooldown（1289 + 300 = 1589）→ 新条目（边界是 >=，不是 >）
    EXPECT_FALSE(cache.try_fold(make_payload("s", "error", "故障 3", 1589), 1589).has_value())
        << "age == cooldown must start a new entry (ADR 0061 boundary)";
    // 距最后发生 cooldown - 1s → 仍合并（沿用 1289 的时间戳，上面的未命中不更新它）
    EXPECT_TRUE(cache.try_fold(make_payload("s", "error", "故障 4", 1588), 1588).has_value());
}

// === 折叠明细 recent（ADR 0098 决策 6） ===

TEST(NotifyCacheRecentTest, FirstFoldSeedsRecentWithFirstAndCurrentEvent) {
    NotifyCache cache(100, 300);
    cache.add(make_payload("dztd_ctp", "warning", "下单被拒：cu2412 错误码 30", 1000));
    const auto p2 = make_payload("dztd_ctp", "warning", "下单被拒：cu2412 错误码 31", 1030);
    const auto folded = cache.try_fold(p2, 1030);
    ASSERT_TRUE(folded.has_value());

    // 首次折叠：首项 = 折叠前条目（首条事件），第二项 = 本次事件，升序。
    ASSERT_TRUE(folded->contains("recent"));
    ASSERT_TRUE(folded->at("recent").is_array());
    ASSERT_EQ(folded->at("recent").size(), 2U);
    const auto& recent = folded->at("recent");
    EXPECT_EQ(recent.at(0).at("timestamp").get<int64_t>(), 1000);
    EXPECT_EQ(recent.at(0).at("message").get<std::string>(), "下单被拒：cu2412 错误码 30");
    EXPECT_EQ(recent.at(1).at("timestamp").get<int64_t>(), 1030);
    EXPECT_EQ(recent.at(1).at("message").get<std::string>(), "下单被拒：cu2412 错误码 31");

    // 顶层 message 保持首条正文；顶层 timestamp 更新为最近事件时间；count 累加。
    EXPECT_EQ(folded->value("message", ""), "下单被拒：cu2412 错误码 30");
    EXPECT_EQ(folded->value("timestamp", static_cast<int64_t>(0)), 1030);
    EXPECT_EQ(folded->value("count", 0), 2);

    // 缓存条目与折叠返回值同形（含 recent）。
    ASSERT_EQ(cache.get_all().size(), 1U);
    EXPECT_EQ(cache.get_all()[0], *folded);
}

TEST(NotifyCacheRecentTest, RepeatedFoldsAppendOriginalMessagesInAscendingOrder) {
    NotifyCache cache(100, 600);
    cache.add(make_payload("dztd_ctp", "warning", "下单被拒：cu2412 错误码 30", 1000));
    for (int i = 0; i < 3; ++i) {
        const int64_t ts = 1000 + 60 * (i + 1);
        const auto folded =
            cache.try_fold(make_payload("dztd_ctp", "warning",
                                        "下单被拒：cu2412 错误码 " + std::to_string(31 + i), ts),
                           ts);
        ASSERT_TRUE(folded.has_value()) << "i=" << i;
    }
    ASSERT_EQ(cache.get_all().size(), 1U);
    const auto entry = cache.get_all()[0];
    ASSERT_TRUE(entry.contains("recent"));
    const auto& recent = entry.at("recent");
    ASSERT_EQ(recent.size(), 4U);
    EXPECT_EQ(entry.value("count", 0), 4);
    // 顶层 message 始终是首条正文（不被最近事件或归一化文本覆盖）。
    EXPECT_EQ(entry.value("message", ""), "下单被拒：cu2412 错误码 30");
    EXPECT_EQ(entry.value("timestamp", static_cast<int64_t>(0)), 1180);
    // 每条明细保留该次原始 message（不归一化），时间严格升序。
    for (size_t i = 0; i < recent.size(); ++i) {
        EXPECT_EQ(recent.at(i).at("timestamp").get<int64_t>(), 1000 + 60 * static_cast<int64_t>(i));
        EXPECT_EQ(recent.at(i).at("message").get<std::string>(),
                  "下单被拒：cu2412 错误码 " + std::to_string(30 + static_cast<int>(i)));
    }
}

TEST(NotifyCacheRecentTest, SameSecondEventsPreserveOccurrenceOrder) {
    NotifyCache cache(100, 300);
    cache.add(make_payload("dztd_ctp", "warning", "订单被拒 #1", 1000));
    ASSERT_TRUE(
        cache.try_fold(make_payload("dztd_ctp", "warning", "订单被拒 #2", 1000), 1000).has_value());
    ASSERT_TRUE(
        cache.try_fold(make_payload("dztd_ctp", "warning", "订单被拒 #3", 1000), 1000).has_value());
    ASSERT_EQ(cache.get_all().size(), 1U);
    const auto entry = cache.get_all()[0];
    ASSERT_TRUE(entry.contains("recent"));
    const auto& recent = entry.at("recent");
    ASSERT_EQ(recent.size(), 3U);
    // 同秒事件保持发生先后：旧在前、新在末（稳定升序）。
    EXPECT_EQ(recent.at(0).at("message").get<std::string>(), "订单被拒 #1");
    EXPECT_EQ(recent.at(1).at("message").get<std::string>(), "订单被拒 #2");
    EXPECT_EQ(recent.at(2).at("message").get<std::string>(), "订单被拒 #3");
    for (const auto& item : recent) {
        EXPECT_EQ(item.at("timestamp").get<int64_t>(), 1000);
    }
}

TEST(NotifyCacheRecentTest, OutOfOrderEventInsertsByTimestampWithoutLossOrDuplicate) {
    // 乱序到达（事件时间早于已折叠的最新事件）：按 timestamp 插入升序位置，
    // 不丢当前事件、不重复追加；顶层 timestamp 仍为最近事件时间（不回退）。
    NotifyCache cache(100, 300);
    cache.add(make_payload("dztd_ctp", "warning", "事件 1", 1000));
    ASSERT_TRUE(
        cache.try_fold(make_payload("dztd_ctp", "warning", "事件 2", 1010), 1010).has_value());
    const auto folded = cache.try_fold(make_payload("dztd_ctp", "warning", "事件 3", 1005), 1005);
    ASSERT_TRUE(folded.has_value());
    EXPECT_EQ(folded->value("count", 0), 3);
    EXPECT_EQ(folded->value("message", ""), "事件 1");
    EXPECT_EQ(folded->value("timestamp", static_cast<int64_t>(0)), 1010);
    ASSERT_TRUE(folded->contains("recent"));
    const auto& recent = folded->at("recent");
    ASSERT_EQ(recent.size(), 3U);
    EXPECT_EQ(recent.at(0).at("message").get<std::string>(), "事件 1");
    EXPECT_EQ(recent.at(1).at("message").get<std::string>(), "事件 3");
    EXPECT_EQ(recent.at(2).at("message").get<std::string>(), "事件 2");
    EXPECT_EQ(recent.at(0).at("timestamp").get<int64_t>(), 1000);
    EXPECT_EQ(recent.at(1).at("timestamp").get<int64_t>(), 1005);
    EXPECT_EQ(recent.at(2).at("timestamp").get<int64_t>(), 1010);
    EXPECT_EQ(cache.get_all()[0], *folded);
}

TEST(NotifyCacheRecentTest, RecentCapKeepsLatestTwentyAndDropsOldest) {
    const auto payload_for = [](int k) {
        return make_payload("dztd_ctp", "error", "交易库持久化失败 第 " + std::to_string(k) + " 次",
                            1000 + 30 * static_cast<int64_t>(k - 1));
    };
    NotifyCache cache(100, 600);
    cache.add(payload_for(1));
    for (int k = 2; k <= 25; ++k) {
        const int64_t ts = 1000 + 30 * static_cast<int64_t>(k - 1);
        const auto folded = cache.try_fold(payload_for(k), ts);
        ASSERT_TRUE(folded.has_value()) << "k=" << k;
        EXPECT_EQ(folded->value("count", 0), k);
    }
    ASSERT_EQ(cache.get_all().size(), 1U);
    const auto entry = cache.get_all()[0];
    EXPECT_EQ(entry.value("count", 0), 25);
    EXPECT_EQ(entry.value("message", ""), "交易库持久化失败 第 1 次");
    EXPECT_EQ(entry.value("timestamp", static_cast<int64_t>(0)), 1720);

    ASSERT_TRUE(entry.contains("recent"));
    const auto& recent = entry.at("recent");
    ASSERT_EQ(recent.size(), NotifyCache::kRecentMax);
    ASSERT_EQ(recent.size(), 20U);
    // 25 次事件只保留最近 20 条：front = 第 6 次，back = 第 25 次（最新）。
    EXPECT_EQ(recent.front().at("timestamp").get<int64_t>(), 1150);
    EXPECT_EQ(recent.front().at("message").get<std::string>(), "交易库持久化失败 第 6 次");
    EXPECT_EQ(recent.back().at("timestamp").get<int64_t>(), 1720);
    EXPECT_EQ(recent.back().at("message").get<std::string>(), "交易库持久化失败 第 25 次");
    // 合法状态：count > recent.length（更早事件已按上限丢弃）。
    EXPECT_LT(static_cast<int>(recent.size()), entry.value("count", 0));
    for (size_t i = 1; i < recent.size(); ++i) {
        EXPECT_LE(recent.at(i - 1).at("timestamp").get<int64_t>(),
                  recent.at(i).at("timestamp").get<int64_t>());
    }
}

TEST(NotifyCacheRecentTest, UnfoldedAddNeverCarriesRecent) {
    NotifyCache cache(100, 300);
    // (a) 未折叠条目：add 返回与缓存条目都没有 recent，count 自动补 1。
    const auto stored = cache.add(make_payload("dztd_ctp", "warning", "首次失败", 1000));
    EXPECT_FALSE(stored.contains("recent"));
    EXPECT_EQ(stored.value("count", 0), 1);
    ASSERT_EQ(cache.get_all().size(), 1U);
    EXPECT_FALSE(cache.get_all()[0].contains("recent"));

    // (b) payload 自带 recent / count>1（发送侧误填）：add 剥离 recent 并把未折叠 count 归 1，
    // 保证「count > 1 必有 recent」不变量；缓存与返回值都不得携带伪造明细。
    nlohmann::json forged = make_payload("dzmd_ctp", "warning", "行情连接失败", 1100);
    forged["count"] = 5;
    forged["recent"] = nlohmann::json::array();
    forged["recent"].push_back(nlohmann::json{{"timestamp", 900}, {"message", "伪造明细"}});
    const auto stripped = cache.add(forged);
    EXPECT_FALSE(stripped.contains("recent"));
    EXPECT_EQ(stripped.value("count", 0), 1);
    ASSERT_EQ(cache.get_all().size(), 2U);
    EXPECT_FALSE(cache.get_all()[1].contains("recent"));
    EXPECT_EQ(cache.get_all()[1].value("count", 0), 1);
    EXPECT_EQ(cache.get_all()[1].value("message", ""), "行情连接失败");
}

TEST(NotifyCacheRecentTest, NewEpochAfterCooldownStartsWithoutRecentAndKeepsOldEntry) {
    NotifyCache cache(100, 300);
    cache.add(make_payload("dztd_ctp", "error", "持久化失败 1", 1000));
    const auto folded =
        cache.try_fold(make_payload("dztd_ctp", "error", "持久化失败 2", 1010), 1010);
    ASSERT_TRUE(folded.has_value());
    ASSERT_TRUE(folded->contains("recent"));

    // 冷却已过（1010 + 300 <= 1400）：新 epoch，不折叠。
    EXPECT_FALSE(
        cache.try_fold(make_payload("dztd_ctp", "error", "持久化失败 3", 1400), 1400).has_value());
    const auto fresh = cache.add(make_payload("dztd_ctp", "error", "持久化失败 3", 1400));
    EXPECT_FALSE(fresh.contains("recent"));
    EXPECT_EQ(fresh.value("count", 0), 1);

    ASSERT_EQ(cache.get_all().size(), 2U);
    // 旧条目保留原 count 与 recent。
    const auto old = cache.get_all()[0];
    EXPECT_EQ(old.value("count", 0), 2);
    ASSERT_TRUE(old.contains("recent"));
    ASSERT_EQ(old.at("recent").size(), 2U);
    EXPECT_EQ(old.at("recent").at(0).at("message").get<std::string>(), "持久化失败 1");
    EXPECT_EQ(old.at("recent").at(1).at("message").get<std::string>(), "持久化失败 2");
    // 新 epoch 条目 count=1 且无 recent。
    const auto new_entry = cache.get_all()[1];
    EXPECT_EQ(new_entry.value("count", 0), 1);
    EXPECT_FALSE(new_entry.contains("recent"));
    EXPECT_EQ(new_entry.value("message", ""), "持久化失败 3");
}

TEST(NotifyCacheRecentTest, DifferentAccountsKeepIndependentRecent) {
    NotifyCache cache(100, 600);
    cache.add(
        make_payload("dztd_ctp", "info", "账户 960390088 查询到 11 个合约", 1000, "960390088"));
    cache.add(
        make_payload("dztd_ctp", "info", "账户 960390116 查询到 21 个合约", 1000, "960390116"));
    const auto folded_a = cache.try_fold(
        make_payload("dztd_ctp", "info", "账户 960390088 查询到 12 个合约", 1010, "960390088"),
        1010);
    const auto folded_b = cache.try_fold(
        make_payload("dztd_ctp", "info", "账户 960390116 查询到 22 个合约", 1020, "960390116"),
        1020);
    ASSERT_TRUE(folded_a.has_value());
    ASSERT_TRUE(folded_b.has_value());
    ASSERT_EQ(cache.get_all().size(), 2U);

    const auto& entries = cache.get_all();
    ASSERT_EQ(entries.size(), 2U);
    for (const auto& entry : entries) {
        const std::string account_id = entry.value("account_id", "");
        ASSERT_FALSE(account_id.empty());
        EXPECT_EQ(entry.value("count", 0), 2);
        ASSERT_TRUE(entry.contains("recent"));
        const auto& recent = entry.at("recent");
        ASSERT_EQ(recent.size(), 2U);
        // 各自 recent 只含本账户事件，不串入其它账户。
        for (const auto& item : recent) {
            const std::string message = item.at("message").get<std::string>();
            EXPECT_NE(message.find(account_id), std::string::npos)
                << "account=" << account_id << " message=" << message;
        }
    }
    // 精确断言两条条目的 recent 归属与顺序。
    EXPECT_EQ(entries[0].at("recent").at(0).at("message").get<std::string>(),
              "账户 960390088 查询到 11 个合约");
    EXPECT_EQ(entries[0].at("recent").at(1).at("message").get<std::string>(),
              "账户 960390088 查询到 12 个合约");
    EXPECT_EQ(entries[1].at("recent").at(0).at("message").get<std::string>(),
              "账户 960390116 查询到 21 个合约");
    EXPECT_EQ(entries[1].at("recent").at(1).at("message").get<std::string>(),
              "账户 960390116 查询到 22 个合约");
}

}  // namespace
}  // namespace dztrader::webui
