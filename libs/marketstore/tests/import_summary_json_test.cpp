/**
 * @file import_summary_json_test.cpp
 * @brief `instrument_import_summary_json()`：契约 rest §2.12.3 汇总 JSON 形状 + 模式 token
 *        反查（#820）
 *
 * 断言口径：
 * - 手工构造 `InstrumentImportSummary`（四计数 + 两列 fill_fields + 两类 reject_reasons +
 *   两条 rejects，其中一条 `field` 为空），逐键断言**字段集合 / 顺序 / 省略规则 / code
 *   词表**；不经过真实导入路径——本函数是纯序列化，输入端就是结构体；
 * - `code` 一律与 `instrument_import_reject_code_token()` 的返回值对比（词表唯一真相源在
 *   `instrument_import.h`，测试不另抄一份字面量表），并抽查契约原文词表；
 * - 模式 token 反查用「正函数 round-trip」，未知 token 必须 `nullopt`（不得猜测 / 回落）。
 *
 * 契约：《帧契约：rest》§2.12.3（preview/summary 形状）与 §2.12.2（mode 机器码）。
 */
#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <dztrader/marketstore/import_summary_json.h>
#include <dztrader/marketstore/instrument_import.h>

namespace dztrader::marketstore {
namespace {

/// 上限外的计数（> INT32_MAX）：用来钉「直接按 int64 赋值、不经 int 截断」。
constexpr std::int64_t kLargeInsertCount = 3000000000LL;

InstrumentImportCounts make_counts() {
    InstrumentImportCounts counts;
    counts.insert = kLargeInsertCount;
    counts.fill = 5;
    counts.unchanged = 7;
    counts.reject = 2;
    return counts;
}

/// 契约 rest §2.12.3 的完整汇总形状：两列可填 + 两类拒绝原因 + 两条拒绝明细（一条无 field）。
InstrumentImportSummary make_full_summary() {
    InstrumentImportSummary summary{};
    summary.counts = make_counts();
    summary.fill_fields = {
        InstrumentImportColumnCount{"instrument_name", 2},
        InstrumentImportColumnCount{"product_id", 1},
    };
    summary.reject_reasons = {
        InstrumentImportRejectGroup{InstrumentImportRejectCode::ProductIdUnresolved, "product_id",
                                    1},
        // field 为空 = 不指明字段：JSON 里必须**省略** `field` 键。
        InstrumentImportRejectGroup{InstrumentImportRejectCode::UnderlyingUnresolved, "", 1},
    };
    summary.rejects = {
        InstrumentImportReject{"MA601", InstrumentImportRejectCode::DateUnresolvable, "list_date"},
        InstrumentImportReject{"rb2701", InstrumentImportRejectCode::FieldTooLong, ""},
    };
    return summary;
}

// ============================================================================
// 1. 完整汇总：字段集合 / 顺序 / 省略规则 / int64 不截断
// ============================================================================

TEST(ImportSummaryJsonTest, SerializesContractShapeWithFixedFieldSet) {
    const InstrumentImportSummary summary = make_full_summary();
    const nlohmann::json json = instrument_import_summary_json(summary);

    ASSERT_TRUE(json.is_object());
    // 顶层键集合固定为 7 个（键序在 nlohmann::json 里按字母序，JSON 对象语义上无序，不钉序）。
    EXPECT_EQ(json.size(), 7U);
    for (const char* key :
         {"insert", "fill", "unchanged", "reject", "fill_fields", "reject_reasons", "rejects"}) {
        EXPECT_TRUE(json.contains(key)) << "missing key=" << key;
    }

    // 四个计数以 int64 直接赋值：3e9 > INT32_MAX 必须原样保留（不被 int 截断）。
    ASSERT_TRUE(json.at("insert").is_number_integer());
    EXPECT_EQ(json.at("insert").get<std::int64_t>(), kLargeInsertCount);
    EXPECT_EQ(json.at("fill").get<std::int64_t>(), 5);
    EXPECT_EQ(json.at("unchanged").get<std::int64_t>(), 7);
    EXPECT_EQ(json.at("reject").get<std::int64_t>(), 2);
}

TEST(ImportSummaryJsonTest, FillFieldsKeepOrderAndShape) {
    const InstrumentImportSummary summary = make_full_summary();
    const nlohmann::json json = instrument_import_summary_json(summary);

    const nlohmann::json& fields = json.at("fill_fields");
    ASSERT_TRUE(fields.is_array());
    ASSERT_EQ(fields.size(), 2U);
    EXPECT_EQ(fields.at(0).size(), 2U);
    EXPECT_EQ(fields.at(0).at("column").get<std::string>(), "instrument_name");
    EXPECT_EQ(fields.at(0).at("rows").get<std::int64_t>(), 2);
    EXPECT_EQ(fields.at(1).at("column").get<std::string>(), "product_id");
    EXPECT_EQ(fields.at(1).at("rows").get<std::int64_t>(), 1);
}

TEST(ImportSummaryJsonTest, RejectReasonsUseTokenVocabularyAndKeepOrder) {
    const InstrumentImportSummary summary = make_full_summary();
    const nlohmann::json json = instrument_import_summary_json(summary);

    const nlohmann::json& reasons = json.at("reject_reasons");
    ASSERT_TRUE(reasons.is_array());
    ASSERT_EQ(reasons.size(), 2U);

    // 顺序 = summary 顺序（不排序、不按 rows 聚合重排）。
    EXPECT_EQ(reasons.at(0).at("code").get<std::string>(),
              instrument_import_reject_code_token(InstrumentImportRejectCode::ProductIdUnresolved));
    EXPECT_EQ(reasons.at(0).at("code").get<std::string>(), "product_id_unresolved");
    EXPECT_EQ(reasons.at(0).at("field").get<std::string>(), "product_id");
    EXPECT_EQ(reasons.at(0).at("rows").get<std::int64_t>(), 1);

    EXPECT_EQ(
        reasons.at(1).at("code").get<std::string>(),
        instrument_import_reject_code_token(InstrumentImportRejectCode::UnderlyingUnresolved));
    EXPECT_EQ(reasons.at(1).at("code").get<std::string>(), "underlying_unresolved");
    // field 空 => 省略键（不是 ""、不是 null）：该对象只剩 code + rows 两个键。
    EXPECT_FALSE(reasons.at(1).contains("field"));
    EXPECT_EQ(reasons.at(1).size(), 2U);
    EXPECT_EQ(reasons.at(1).at("rows").get<std::int64_t>(), 1);
}

TEST(ImportSummaryJsonTest, RejectsUseContractReasonTextAndKeepOrder) {
    const InstrumentImportSummary summary = make_full_summary();
    const nlohmann::json json = instrument_import_summary_json(summary);

    const nlohmann::json& rejects = json.at("rejects");
    ASSERT_TRUE(rejects.is_array());
    ASSERT_EQ(rejects.size(), 2U);

    // 契约 rest §2.12.3 示例：{"instrument_id":"MA601","reason":"invalid field: price_tick"}
    // —— 明细只给可读 reason，机器码在聚合的 reject_reasons 里。
    EXPECT_EQ(rejects.at(0).at("instrument_id").get<std::string>(), "MA601");
    EXPECT_EQ(rejects.at(0).at("reason").get<std::string>(), "date unresolvable: list_date");
    EXPECT_EQ(rejects.at(0).size(), 2U);

    EXPECT_EQ(rejects.at(1).at("instrument_id").get<std::string>(), "rb2701");
    EXPECT_EQ(rejects.at(1).at("reason").get<std::string>(), "field too long");
    EXPECT_EQ(rejects.at(1).size(), 2U);
}

// ============================================================================
// 2. 空汇总：三个数组是空数组（不是 null），计数为零
// ============================================================================

TEST(ImportSummaryJsonTest, EmptySummarySerializesEmptyArraysNotNull) {
    const InstrumentImportSummary summary{};
    const nlohmann::json json = instrument_import_summary_json(summary);

    EXPECT_EQ(json.size(), 7U);
    for (const char* key : {"fill_fields", "reject_reasons", "rejects"}) {
        ASSERT_TRUE(json.at(key).is_array()) << "key=" << key;
        EXPECT_TRUE(json.at(key).empty()) << "key=" << key;
    }
    EXPECT_EQ(json.at("insert").get<std::int64_t>(), 0);
    EXPECT_EQ(json.at("fill").get<std::int64_t>(), 0);
    EXPECT_EQ(json.at("unchanged").get<std::int64_t>(), 0);
    EXPECT_EQ(json.at("reject").get<std::int64_t>(), 0);
}

// ============================================================================
// 3. 模式机器码 -> 枚举（契约 rest §2.12.2；未知 token 不得猜测）
// ============================================================================

TEST(ImportSummaryJsonTest, ModeTokenMapsToEnum) {
    ASSERT_TRUE(instrument_import_mode_from_token("fill_gaps").has_value());
    EXPECT_EQ(instrument_import_mode_from_token("fill_gaps").value(),
              InstrumentImportMode::FillGaps);
    ASSERT_TRUE(instrument_import_mode_from_token("overwrite").has_value());
    EXPECT_EQ(instrument_import_mode_from_token("overwrite").value(),
              InstrumentImportMode::Overwrite);
}

TEST(ImportSummaryJsonTest, UnknownModeTokenReturnsNullopt) {
    // 大小写错 / 空串 / 语义近似的别名都不是契约值：必须 nullopt，不得回落默认模式。
    EXPECT_EQ(instrument_import_mode_from_token("FillGaps"), std::nullopt);
    EXPECT_EQ(instrument_import_mode_from_token("fill-gaps"), std::nullopt);
    EXPECT_EQ(instrument_import_mode_from_token(""), std::nullopt);
    EXPECT_EQ(instrument_import_mode_from_token("overwrite_all"), std::nullopt);
}

TEST(ImportSummaryJsonTest, ModeTokenRoundTripsWithForwardToken) {
    // 反函数必须与正向词表同源（这是 #820 提交侧读回批次 mode 的唯一映射路径）。
    const InstrumentImportMode modes[] = {InstrumentImportMode::FillGaps,
                                          InstrumentImportMode::Overwrite};
    for (const InstrumentImportMode mode : modes) {
        const std::optional<InstrumentImportMode> parsed =
            instrument_import_mode_from_token(instrument_import_mode_token(mode));
        ASSERT_TRUE(parsed.has_value()) << "token=" << instrument_import_mode_token(mode);
        EXPECT_EQ(parsed.value(), mode);
    }
}

// ============================================================================
// 4. 跳过统计（`batch.skipped`；#857）：字段集合 / 省略规则 / 原因码词表
//
// 口径来自契约 rest §2.12.3：`batch.skipped` 是 `{原因码: 行数}`，只列实际发生的原因
// （行数 ≥ 1）；**无跳过 = 省略该键**（不写 `{}` / `null`）；原因码是独立固定词表（与拒绝
// 词表不共用），词表闭合、不得写入兜底 token。本组用例只测纯序列化 / 解析，不碰数据库。
// ============================================================================

TEST(ImportSummaryJsonTest, SkipVocabularyHasExactlyTheFiveContractCodes) {
    // 词表就是契约原文的五个原因码（顺序 = 界面展开的固定顺序，便于稳定呈现）。
    const std::span<const std::string_view> tokens = import_skip_reason_tokens();
    ASSERT_EQ(tokens.size(), 5U);
    EXPECT_EQ(tokens[0], "unsupported_exchange");
    EXPECT_EQ(tokens[1], "virtual_contract");
    EXPECT_EQ(tokens[2], "unsupported_product_class");
    EXPECT_EQ(tokens[3], "missing_instrument_id");
    EXPECT_EQ(tokens[4], "option_type_unresolved");
    // 每个词表项都能被判定为合法原因码；词表外 token（含旧实现的 `unmapped` 兜底）一律不合法。
    for (const std::string_view token : tokens) {
        EXPECT_TRUE(is_import_skip_reason_token(token)) << "token=" << token;
    }
    EXPECT_FALSE(is_import_skip_reason_token("unmapped"));
    EXPECT_FALSE(is_import_skip_reason_token(""));
}

TEST(ImportSummaryJsonTest, SkippedStatsSerializeOnlyKnownReasonsWithPositiveRows) {
    // 输入是 CLI `FetchCounts::skipped` 的同型映射（reason token → 行数）。序列化只保留
    // 词表内、行数 ≥ 1 的项：0 行 / 负行数 / 词表外 token 都不得出现在 `batch.skipped` 里。
    const ImportSkipCounts counts = {
        {"virtual_contract", 659},
        {"unsupported_exchange", 3},
        {"unsupported_product_class", 0},
        {"missing_instrument_id", -2},
        {"unmapped", 17},
    };
    const nlohmann::json json = instrument_import_skipped_json(counts);
    ASSERT_TRUE(json.is_object());
    ASSERT_EQ(json.size(), 2U);
    EXPECT_EQ(json.at("virtual_contract").get<std::int64_t>(), 659);
    EXPECT_EQ(json.at("unsupported_exchange").get<std::int64_t>(), 3);
    EXPECT_FALSE(json.contains("unsupported_product_class"));
    EXPECT_FALSE(json.contains("missing_instrument_id"));
    EXPECT_FALSE(json.contains("unmapped"));
}

TEST(ImportSummaryJsonTest, EmptySkippedStatsSerializeEmptyObjectForKeyOmission) {
    // 「无跳过时省略该键」的唯一判据：空对象。调用方（REST 投影 / CLI stdout）据此决定
    // 不写 `skipped` 键——不得输出 `{}` 或 `null` 冒充「有跳过统计」。
    EXPECT_TRUE(instrument_import_skipped_json({}).is_object());
    EXPECT_TRUE(instrument_import_skipped_json({}).empty());

    // 全是无效项（0 行 / 词表外）同样 = 无跳过，不得产出非空对象。
    const ImportSkipCounts invalid = {{"virtual_contract", 0}, {"unmapped", 5}};
    EXPECT_TRUE(instrument_import_skipped_json(invalid).empty());
}

TEST(ImportSummaryJsonTest, ParseSkippedStatsKeepsClosedVocabularyAndDropsInvalidRows) {
    // 解析入口同时服务 CLI stdout 与库列文本：词表外键 / 非整数 / 非正行数一律丢弃，
    // 不猜测、不映射成兜底码（契约：词表闭合）。
    const nlohmann::json input = {
        {"virtual_contract", 659}, {"unsupported_exchange", "3"},  {"unsupported_product_class", 0},
        {"unmapped", 4},           {"missing_instrument_id", 2.5}, {"option_type_unresolved", 7},
    };
    const ImportSkipCounts parsed = parse_instrument_import_skipped(input);
    EXPECT_EQ(parsed.size(), 2U);
    EXPECT_EQ(parsed.at("virtual_contract"), 659);
    EXPECT_EQ(parsed.at("option_type_unresolved"), 7);
    EXPECT_EQ(parsed.count("unmapped"), 0U);

    // 非对象输入（数组 / 标量 / null）不是跳过统计，按无跳过处理。
    EXPECT_TRUE(parse_instrument_import_skipped(nlohmann::json::array()).empty());
    EXPECT_TRUE(parse_instrument_import_skipped(nlohmann::json(nullptr)).empty());
}

TEST(ImportSummaryJsonTest, SkippedStatsTextRoundTripsAndEmptyTextMeansNoSkips) {
    // 落库列（`skipped_json`）的文本形态：无跳过 = 空串（列写 NULL），有跳过 = JSON 对象文本。
    const ImportSkipCounts counts = {{"virtual_contract", 659}, {"unsupported_exchange", 3}};
    const std::string text = instrument_import_skipped_text(counts);
    ASSERT_FALSE(text.empty());
    const ImportSkipCounts parsed = instrument_import_skipped_from_text(text);
    EXPECT_EQ(parsed, counts);

    EXPECT_EQ(instrument_import_skipped_text({}), "");
    EXPECT_TRUE(instrument_import_skipped_from_text("").empty());
    // 库里只有脏文本（损坏 / 非对象 / 词表外）时按无跳过处理，不把垃圾投影进 REST。
    EXPECT_TRUE(instrument_import_skipped_from_text("not json").empty());
    EXPECT_TRUE(instrument_import_skipped_from_text(R"({"unmapped": 3})").empty());
}

}  // namespace
}  // namespace dztrader::marketstore
