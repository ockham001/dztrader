/**
 * @file logical_position_test.cpp
 * @brief 平台共享策略逻辑持仓镜像单测（ADR 0091；契约 strategy「策略逻辑持仓镜像与同步」）：
 *        绝对赋值/0 删除/通配清零/按策略清空/非法 strategy_id 忽略/聚合 Σ L_i/快照排序/
 *        replace_all 与全量 JSON 载荷序列化/解析。
 */

#include <dztrader/platform/logical_position.h>

#include <dztrader/platform/strategy_register.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>
#include <tuple>
#include <vector>

#include <nlohmann/json.hpp>

namespace dztrader::platform {
namespace {

using EntryTuple = std::tuple<std::string, std::string, std::string, dztrader::LargeVolume>;
using AggregateTuple = std::tuple<std::string, std::string, dztrader::LargeVolume>;

std::vector<EntryTuple> entry_tuples(const std::vector<LogicalPositionEntry>& entries) {
    std::vector<EntryTuple> result;
    result.reserve(entries.size());
    for (const auto& entry : entries) {
        result.emplace_back(entry.strategy_id, entry.account_id, entry.instrument_id,
                            entry.net_volume);
    }
    return result;
}

std::vector<AggregateTuple> aggregate_tuples(const std::vector<LogicalPositionAggregate>& entries) {
    std::vector<AggregateTuple> result;
    result.reserve(entries.size());
    for (const auto& entry : entries) {
        result.emplace_back(entry.account_id, entry.instrument_id, entry.net_volume);
    }
    return result;
}

nlohmann::json single_position_payload() {
    return nlohmann::json::parse(R"({"positions":[{"strategy_id":"stg_a",)"
                                 R"("account_id":"00001","instrument_id":"rb2601",)"
                                 R"("net_volume":2}]})");
}

void expect_parse_rejected(const nlohmann::json& payload, const std::string& label) {
    SCOPED_TRACE(label);
    std::string error;
    const auto parsed = parse_logical_positions_json(payload, &error);
    EXPECT_FALSE(parsed.has_value());
    ASSERT_FALSE(error.empty());
    EXPECT_TRUE(error.front() >= 'a' && error.front() <= 'z') << "error=" << error;
    EXPECT_NE(error.back(), '.') << "error=" << error;
    // error 指针可省略
    EXPECT_FALSE(parse_logical_positions_json(payload).has_value());
}

// ============================================================================
// apply：绝对赋值 / 0 删除 / 通配清零 / strategy_id 校验
// ============================================================================

TEST(LogicalPositionTest, ApplyAbsoluteAssignmentOverwritesAndKeepsShorts) {
    LogicalPositionStore store;
    EXPECT_TRUE(store.apply("stg_a", "00001", "rb2601", 3));
    EXPECT_TRUE(store.apply("stg_b", "00001", "rb2601", -2));
    EXPECT_TRUE(store.apply("stg_a", "00002", "rb2601", 5));
    EXPECT_TRUE(store.apply("stg_a", "00001", "ag2602", -4));
    EXPECT_TRUE(store.apply("stg_a", "00001", "rb2601", 7));

    const std::vector<EntryTuple> expected = {
        {"stg_a", "00001", "ag2602", -4},
        {"stg_a", "00001", "rb2601", 7},
        {"stg_a", "00002", "rb2601", 5},
        {"stg_b", "00001", "rb2601", -2},
    };
    EXPECT_EQ(store.size(), 4U);
    EXPECT_FALSE(store.empty());
    EXPECT_EQ(entry_tuples(store.snapshot()), expected);
}

TEST(LogicalPositionTest, ApplyZeroDeletesEntryAndIgnoresMissingKey) {
    LogicalPositionStore store;
    ASSERT_TRUE(store.apply("stg_a", "00001", "rb2601", 4));
    ASSERT_TRUE(store.apply("stg_a", "00001", "ag2602", -1));
    ASSERT_TRUE(store.apply("stg_b", "00001", "rb2601", 2));

    EXPECT_TRUE(store.apply("stg_a", "00001", "rb2601", 0));
    const std::vector<EntryTuple> expected = {
        {"stg_a", "00001", "ag2602", -1},
        {"stg_b", "00001", "rb2601", 2},
    };
    EXPECT_EQ(store.size(), 2U);
    EXPECT_EQ(entry_tuples(store.snapshot()), expected);

    // 删除不存在的键返回 true 且无副作用
    EXPECT_TRUE(store.apply("stg_missing", "99999", "zz9999", 0));
    EXPECT_EQ(store.size(), 2U);
    EXPECT_EQ(entry_tuples(store.snapshot()), expected);
}

TEST(LogicalPositionTest, ApplyEmptyAccountClearsStrategyIgnoringInstrumentAndVolume) {
    LogicalPositionStore store;
    ASSERT_TRUE(store.apply("stg_a", "00001", "rb2601", 1));
    ASSERT_TRUE(store.apply("stg_a", "00002", "ag2602", -2));
    ASSERT_TRUE(store.apply("stg_b", "00001", "rb2601", 3));

    EXPECT_TRUE(store.apply("stg_a", "", "rb2601", 9));
    const std::vector<EntryTuple> expected = {{"stg_b", "00001", "rb2601", 3}};
    EXPECT_EQ(store.size(), 1U);
    EXPECT_EQ(entry_tuples(store.snapshot()), expected);

    // 对不存在策略的通配清零返回 true 且不插入 0 条目
    EXPECT_TRUE(store.apply("stg_absent", "", "rb2601", -5));
    EXPECT_EQ(entry_tuples(store.snapshot()), expected);
}

TEST(LogicalPositionTest, ApplyEmptyInstrumentClearsStrategyAccountOnly) {
    LogicalPositionStore store;
    ASSERT_TRUE(store.apply("stg_a", "00001", "rb2601", 1));
    ASSERT_TRUE(store.apply("stg_a", "00001", "ag2602", 2));
    ASSERT_TRUE(store.apply("stg_a", "00002", "rb2601", 3));
    ASSERT_TRUE(store.apply("stg_b", "00001", "rb2601", 4));

    EXPECT_TRUE(store.apply("stg_a", "00001", "", 123));
    const std::vector<EntryTuple> expected = {
        {"stg_a", "00002", "rb2601", 3},
        {"stg_b", "00001", "rb2601", 4},
    };
    EXPECT_EQ(store.size(), 2U);
    EXPECT_EQ(entry_tuples(store.snapshot()), expected);

    // 该策略/账户无条目时无副作用
    EXPECT_TRUE(store.apply("stg_a", "00001", "", -7));
    EXPECT_EQ(entry_tuples(store.snapshot()), expected);
}

TEST(LogicalPositionTest, ApplyBothWildcardsClearsWholeStrategy) {
    LogicalPositionStore store;
    ASSERT_TRUE(store.apply("stg_a", "00001", "rb2601", 1));
    ASSERT_TRUE(store.apply("stg_a", "00002", "ag2602", 2));
    ASSERT_TRUE(store.apply("stg_b", "00001", "rb2601", 3));

    EXPECT_TRUE(store.apply("stg_a", "", "", -42));
    const std::vector<EntryTuple> expected = {{"stg_b", "00001", "rb2601", 3}};
    EXPECT_EQ(store.size(), 1U);
    EXPECT_EQ(entry_tuples(store.snapshot()), expected);
}

TEST(LogicalPositionTest, ApplyIgnoresEmptyAndInvalidStrategyIds) {
    LogicalPositionStore store;
    ASSERT_TRUE(store.apply("stg_keep", "00001", "rb2601", 2));
    const std::vector<EntryTuple> baseline = {{"stg_keep", "00001", "rb2601", 2}};

    const std::vector<std::string> invalid_ids = {
        "",     "bad id", "bad/id",    "..",        ".stg",
        "stg.", "_stg",   "stg_",      "stg..demo", std::string(64, 'a'),
        "con",  "com1",   "dztraderd", "dzmd_ctp",
    };
    for (const auto& id : invalid_ids) {
        ASSERT_TRUE(validate_strategy_id(id).has_value()) << "id=" << id;
        EXPECT_FALSE(store.apply(id, "00001", "rb2601", 9)) << "id=" << id;
        EXPECT_FALSE(store.apply(id, "00001", "", 0)) << "id=" << id;
        EXPECT_FALSE(store.apply(id, "", "", 0)) << "id=" << id;
        EXPECT_EQ(store.size(), 1U) << "id=" << id;
        EXPECT_EQ(entry_tuples(store.snapshot()), baseline) << "id=" << id;
    }

    // 含点与连字符的合法 strategy_id 原样接受
    EXPECT_TRUE(store.apply("stg.demo-2", "00001", "rb2601", 5));
    const std::vector<EntryTuple> expected = {
        {"stg.demo-2", "00001", "rb2601", 5},
        {"stg_keep", "00001", "rb2601", 2},
    };
    EXPECT_EQ(store.size(), 2U);
    EXPECT_EQ(entry_tuples(store.snapshot()), expected);
}

// ============================================================================
// clear_strategy / clear / snapshot / aggregate 与聚合
// ============================================================================

TEST(LogicalPositionTest, ClearStrategyRemovesOnlyExactStrategyEntries) {
    LogicalPositionStore store;
    ASSERT_TRUE(store.apply("stg_a", "00001", "rb2601", 1));
    ASSERT_TRUE(store.apply("stg_a", "00002", "ag2602", 2));
    ASSERT_TRUE(store.apply("stg_a", "00001", "cu2601", -3));
    ASSERT_TRUE(store.apply("stg_a2", "00001", "rb2601", 4));
    ASSERT_TRUE(store.apply("stg_b", "00001", "rb2601", 5));

    EXPECT_EQ(store.clear_strategy("stg_a"), 3U);
    const std::vector<EntryTuple> expected = {
        {"stg_a2", "00001", "rb2601", 4},
        {"stg_b", "00001", "rb2601", 5},
    };
    EXPECT_EQ(entry_tuples(store.snapshot()), expected);

    // 幂等：再次调用删除 0 条
    EXPECT_EQ(store.clear_strategy("stg_a"), 0U);
    EXPECT_EQ(entry_tuples(store.snapshot()), expected);

    // 仅按精确字符串匹配；非法 id 也当普通字符串处理
    EXPECT_EQ(store.clear_strategy("stg_"), 0U);
    EXPECT_EQ(store.clear_strategy("bad id"), 0U);
    EXPECT_EQ(store.clear_strategy(""), 0U);
    EXPECT_EQ(store.size(), 2U);

    EXPECT_EQ(store.clear_strategy("stg_a2"), 1U);
    EXPECT_EQ(store.clear_strategy("stg_b"), 1U);
    EXPECT_TRUE(store.empty());
    EXPECT_EQ(store.clear_strategy("stg_b"), 0U);
}

TEST(LogicalPositionTest, AggregateSumsPerAccountInstrumentAndKeepsZeroSumKeys) {
    LogicalPositionStore store;
    EXPECT_TRUE(store.aggregate().empty());

    ASSERT_TRUE(store.apply("stg_b", "00001", "rb2601", -3));
    ASSERT_TRUE(store.apply("stg_a", "00002", "rb2601", -4));
    ASSERT_TRUE(store.apply("stg_a", "00001", "rb2601", 3));
    ASSERT_TRUE(store.apply("stg_a", "00001", "ag2602", 2));
    ASSERT_TRUE(store.apply("stg_b", "00001", "ag2602", 5));
    ASSERT_TRUE(store.apply("stg_b", "00002", "rb2601", 1));

    const std::vector<AggregateTuple> expected = {
        {"00001", "ag2602", 7},
        {"00001", "rb2601", 0},
        {"00002", "rb2601", -3},
    };
    EXPECT_EQ(aggregate_tuples(store.aggregate()), expected);

    // 删除一个贡献者后剩余贡献保留
    ASSERT_TRUE(store.apply("stg_b", "00001", "rb2601", 0));
    const std::vector<AggregateTuple> after_first_delete = {
        {"00001", "ag2602", 7},
        {"00001", "rb2601", 3},
        {"00002", "rb2601", -3},
    };
    EXPECT_EQ(aggregate_tuples(store.aggregate()), after_first_delete);

    // 删除最后一个贡献者后聚合键消失
    ASSERT_TRUE(store.apply("stg_a", "00001", "rb2601", 0));
    const std::vector<AggregateTuple> after_second_delete = {
        {"00001", "ag2602", 7},
        {"00002", "rb2601", -3},
    };
    EXPECT_EQ(aggregate_tuples(store.aggregate()), after_second_delete);
}

TEST(LogicalPositionTest, SnapshotIsSortedAndIndependentOfInsertionOrder) {
    const std::vector<EntryTuple> expected = {
        {"stg_a", "00001", "ag2602", 1}, {"stg_a", "00001", "rb2601", 2},
        {"stg_a", "00002", "rb2601", 3}, {"stg_m", "00001", "rb2601", 4},
        {"stg_z", "00001", "rb2601", 5},
    };
    LogicalPositionStore forward;
    for (const auto& [strategy, account, instrument, net_volume] : expected) {
        ASSERT_TRUE(forward.apply(strategy, account, instrument, net_volume));
    }
    LogicalPositionStore reverse;
    for (auto it = expected.rbegin(); it != expected.rend(); ++it) {
        ASSERT_TRUE(
            reverse.apply(std::get<0>(*it), std::get<1>(*it), std::get<2>(*it), std::get<3>(*it)));
    }
    LogicalPositionStore scrambled;
    for (const std::size_t index :
         {std::size_t{2}, std::size_t{4}, std::size_t{0}, std::size_t{3}, std::size_t{1}}) {
        const auto& entry = expected[index];
        ASSERT_TRUE(scrambled.apply(std::get<0>(entry), std::get<1>(entry), std::get<2>(entry),
                                    std::get<3>(entry)));
    }

    EXPECT_EQ(entry_tuples(forward.snapshot()), expected);
    EXPECT_EQ(entry_tuples(reverse.snapshot()), expected);
    EXPECT_EQ(entry_tuples(scrambled.snapshot()), expected);
}

// ============================================================================
// replace_all
// ============================================================================

TEST(LogicalPositionTest, ReplaceAllValidEntriesReplacesWholeMirror) {
    LogicalPositionStore store;
    ASSERT_TRUE(store.apply("stg_old", "00001", "rb2601", 9));
    ASSERT_TRUE(store.apply("stg_old", "00002", "ag2602", -1));

    const std::vector<LogicalPositionEntry> replacement = {
        {"stg_b", "00002", "ag2602", -3},
        {"stg_a", "00001", "rb2601", 4},
    };
    ASSERT_TRUE(store.replace_all(replacement));
    const std::vector<EntryTuple> expected = {
        {"stg_a", "00001", "rb2601", 4},
        {"stg_b", "00002", "ag2602", -3},
    };
    EXPECT_EQ(store.size(), 2U);
    EXPECT_EQ(entry_tuples(store.snapshot()), expected);

    // 用空列表替换即清空镜像
    ASSERT_TRUE(store.replace_all({}));
    EXPECT_EQ(store.size(), 0U);
    EXPECT_TRUE(store.empty());
    EXPECT_TRUE(store.snapshot().empty());
    EXPECT_TRUE(store.aggregate().empty());
}

TEST(LogicalPositionTest, ReplaceAllInvalidEntriesLeaveMirrorUnchanged) {
    LogicalPositionStore store;
    ASSERT_TRUE(store.apply("stg_old", "00001", "rb2601", 9));
    ASSERT_TRUE(store.apply("stg_old", "00002", "ag2602", -1));
    const std::vector<EntryTuple> baseline = {
        {"stg_old", "00001", "rb2601", 9},
        {"stg_old", "00002", "ag2602", -1},
    };

    // 首条合法：部分替换不得落地
    struct InvalidCase {
        std::string label;
        std::vector<LogicalPositionEntry> entries;
    };
    const std::vector<InvalidCase> cases = {
        {"zero net_volume", {{"stg_new", "00001", "rb2601", 1}, {"stg_new", "00002", "rb2601", 0}}},
        {"empty account", {{"stg_new", "00001", "rb2601", 1}, {"stg_new", "", "rb2601", 2}}},
        {"empty instrument", {{"stg_new", "00001", "rb2601", 1}, {"stg_new", "00002", "", 2}}},
        {"invalid strategy_id",
         {{"stg_new", "00001", "rb2601", 1}, {"bad id", "00002", "rb2601", 2}}},
        {"empty strategy_id", {{"stg_new", "00001", "rb2601", 1}, {"", "00002", "rb2601", 2}}},
        {"duplicate key", {{"stg_new", "00001", "rb2601", 1}, {"stg_new", "00001", "rb2601", 2}}},
    };
    for (const auto& invalid : cases) {
        SCOPED_TRACE(invalid.label);
        EXPECT_FALSE(store.replace_all(invalid.entries));
        EXPECT_EQ(store.size(), 2U);
        EXPECT_EQ(entry_tuples(store.snapshot()), baseline);
    }
}

// ============================================================================
// 全量 JSON 载荷：序列化 / 解析
// ============================================================================

TEST(LogicalPositionTest, LogicalPositionsToJsonSerializesSortedNonZeroPayload) {
    EXPECT_EQ(logical_positions_to_json({}), nlohmann::json::parse(R"({"positions":[]})"));

    const std::vector<LogicalPositionEntry> entries = {
        {"stg_b", "00002", "rb2601", 2},
        {"stg_a", "00001", "rb2601", 7},
        {"stg_a", "00001", "ag2602", -4},
        {"stg_zero", "00001", "rb2601", 0},
    };
    const nlohmann::json serialized = logical_positions_to_json(entries);
    const auto expected = nlohmann::json::parse(R"({
        "positions": [
            {"strategy_id": "stg_a", "account_id": "00001",
             "instrument_id": "ag2602", "net_volume": -4},
            {"strategy_id": "stg_a", "account_id": "00001",
             "instrument_id": "rb2601", "net_volume": 7},
            {"strategy_id": "stg_b", "account_id": "00002",
             "instrument_id": "rb2601", "net_volume": 2}
        ]
    })");
    EXPECT_EQ(serialized, expected);
    ASSERT_TRUE(serialized.is_object());
    EXPECT_EQ(serialized.size(), 1U);
    const auto& positions = serialized.at("positions");
    ASSERT_TRUE(positions.is_array());
    ASSERT_EQ(positions.size(), 3U);
    for (const auto& position : positions) {
        ASSERT_TRUE(position.is_object());
        EXPECT_EQ(position.size(), 4U);
        EXPECT_TRUE(position.at("strategy_id").is_string());
        EXPECT_TRUE(position.at("account_id").is_string());
        EXPECT_TRUE(position.at("instrument_id").is_string());
        EXPECT_TRUE(position.at("net_volume").is_number_integer());
    }

    // 经解析器往返保持规范化排序载荷
    const auto parsed = parse_logical_positions_json(serialized);
    ASSERT_TRUE(parsed.has_value());
    const std::vector<EntryTuple> expected_entries = {
        {"stg_a", "00001", "ag2602", -4},
        {"stg_a", "00001", "rb2601", 7},
        {"stg_b", "00002", "rb2601", 2},
    };
    EXPECT_EQ(entry_tuples(*parsed), expected_entries);
}

TEST(LogicalPositionParseTest, AcceptsValidPayloadsAndSortsEntries) {
    const auto payload = nlohmann::json::parse(R"({
        "positions": [
            {"strategy_id": "stg_b", "account_id": "00002", "instrument_id": "rb2601",
             "net_volume": -2.0, "unknown_item_field": true},
            {"strategy_id": "stg_a", "account_id": "00001", "instrument_id": "rb2601",
             "net_volume": 2, "unknown": null},
            {"strategy_id": "stg_a", "account_id": "00001", "instrument_id": "ag2602",
             "net_volume": 1.0}
        ],
        "unknown_root_field": {"nested": [1, 2]}
    })");
    std::string error = "stale";
    const auto parsed = parse_logical_positions_json(payload, &error);
    ASSERT_TRUE(parsed.has_value()) << "error=" << error;
    EXPECT_TRUE(error.empty());
    const std::vector<EntryTuple> expected = {
        {"stg_a", "00001", "ag2602", 1},
        {"stg_a", "00001", "rb2601", 2},
        {"stg_b", "00002", "rb2601", -2},
    };
    EXPECT_EQ(entry_tuples(*parsed), expected);
}

TEST(LogicalPositionParseTest, AcceptsEmptyPositions) {
    std::string error = "stale";
    const auto parsed =
        parse_logical_positions_json(nlohmann::json::parse(R"({"positions":[]})"), &error);
    ASSERT_TRUE(parsed.has_value()) << "error=" << error;
    EXPECT_TRUE(error.empty());
    EXPECT_TRUE(parsed->empty());

    const auto constructed =
        parse_logical_positions_json(nlohmann::json{{"positions", nlohmann::json::array()}});
    ASSERT_TRUE(constructed.has_value());
    EXPECT_TRUE(constructed->empty());
}

TEST(LogicalPositionParseTest, AcceptsInt64Bounds) {
    auto max_payload = single_position_payload();
    max_payload["positions"][0]["net_volume"] = std::numeric_limits<int64_t>::max();
    auto min_payload = single_position_payload();
    min_payload["positions"][0]["strategy_id"] = "stg_b";
    min_payload["positions"][0]["net_volume"] = std::numeric_limits<int64_t>::min();

    std::string error;
    const auto parsed_max = parse_logical_positions_json(max_payload, &error);
    ASSERT_TRUE(parsed_max.has_value()) << "error=" << error;
    const std::vector<EntryTuple> expected_max = {
        {"stg_a", "00001", "rb2601", std::numeric_limits<int64_t>::max()},
    };
    EXPECT_EQ(entry_tuples(*parsed_max), expected_max);

    const auto parsed_min = parse_logical_positions_json(min_payload, &error);
    ASSERT_TRUE(parsed_min.has_value()) << "error=" << error;
    const std::vector<EntryTuple> expected_min = {
        {"stg_b", "00001", "rb2601", std::numeric_limits<int64_t>::min()},
    };
    EXPECT_EQ(entry_tuples(*parsed_min), expected_min);
}

TEST(LogicalPositionParseTest, RejectsInvalidPayloadsWithLowercaseError) {
    expect_parse_rejected(nlohmann::json::array(), "root array");
    expect_parse_rejected(nlohmann::json("text"), "root string");
    expect_parse_rejected(nlohmann::json(42), "root number");
    expect_parse_rejected(nlohmann::json::object(), "missing positions");
    expect_parse_rejected(nlohmann::json{{"positions", nlohmann::json::object()}},
                          "positions object");
    expect_parse_rejected(nlohmann::json{{"positions", nullptr}}, "positions null");
    expect_parse_rejected(nlohmann::json{{"positions", nlohmann::json::array({1})}},
                          "entry not object");

    const auto base = [] { return single_position_payload(); };
    for (const char* field : {"strategy_id", "account_id", "instrument_id", "net_volume"}) {
        auto payload = base();
        payload["positions"][0].erase(field);
        expect_parse_rejected(payload, std::string("missing ") + field);
    }
    for (const char* field : {"strategy_id", "account_id", "instrument_id"}) {
        auto payload = base();
        payload["positions"][0][field] = 1;
        expect_parse_rejected(payload, std::string("non-string ") + field);
        payload["positions"][0][field] = nullptr;
        expect_parse_rejected(payload, std::string("null ") + field);
    }

    const std::vector<nlohmann::json> bad_volumes = {
        "2",
        true,
        nullptr,
        nlohmann::json::array({2}),
        nlohmann::json{{"value", 2}},
        2.5,
        -0.5,
        0,
        0.0,
        static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1,
        9223372036854775808.0,
        1e19,
        -1e19,
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
    };
    for (std::size_t index = 0; index < bad_volumes.size(); ++index) {
        auto payload = base();
        payload["positions"][0]["net_volume"] = bad_volumes[index];
        expect_parse_rejected(payload, "bad net_volume case " + std::to_string(index));
    }

    {
        auto payload = base();
        payload["positions"][0]["account_id"] = "";
        expect_parse_rejected(payload, "empty account_id");
    }
    {
        auto payload = base();
        payload["positions"][0]["instrument_id"] = "";
        expect_parse_rejected(payload, "empty instrument_id");
    }
    for (const char* id : {"", "bad id", "..", "dztraderd", "dzmd_ctp", "stg_"}) {
        auto payload = base();
        payload["positions"][0]["strategy_id"] = id;
        expect_parse_rejected(payload, std::string("invalid strategy_id ") + id);
    }
    {
        auto payload = base();
        payload["positions"][0]["strategy_id"] = std::string(64, 'a');
        expect_parse_rejected(payload, "strategy_id too long");
    }
    {
        const auto payload = nlohmann::json::parse(R"({"positions":[
            {"strategy_id":"stg_a","account_id":"00001","instrument_id":"rb2601",
             "net_volume":1},
            {"strategy_id":"stg_a","account_id":"00001","instrument_id":"rb2601",
             "net_volume":-1}
        ]})");
        expect_parse_rejected(payload, "duplicate key");
    }
}

// ============================================================================
// size / empty / clear 基本行为
// ============================================================================

TEST(LogicalPositionTest, SizeEmptyAndClearBasics) {
    LogicalPositionStore store;
    EXPECT_EQ(store.size(), 0U);
    EXPECT_TRUE(store.empty());
    EXPECT_TRUE(store.snapshot().empty());
    EXPECT_TRUE(store.aggregate().empty());

    store.clear();
    EXPECT_TRUE(store.empty());

    ASSERT_TRUE(store.apply("stg_a", "00001", "rb2601", 1));
    EXPECT_EQ(store.size(), 1U);
    EXPECT_FALSE(store.empty());
    ASSERT_TRUE(store.apply("stg_a", "00002", "ag2602", -2));
    EXPECT_EQ(store.size(), 2U);
    // 覆盖已有键不改变 size
    ASSERT_TRUE(store.apply("stg_a", "00001", "rb2601", 5));
    EXPECT_EQ(store.size(), 2U);
    EXPECT_FALSE(store.empty());

    store.clear();
    EXPECT_EQ(store.size(), 0U);
    EXPECT_TRUE(store.empty());
    EXPECT_TRUE(store.snapshot().empty());
    EXPECT_TRUE(store.aggregate().empty());
}

}  // namespace
}  // namespace dztrader::platform
