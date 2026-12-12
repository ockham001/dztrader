/**
 * @file batch_options_test.cpp
 * @brief `dzdp_gm commit / discard / gc` 参数解析与 usage 文本（#820）
 *
 * 解析器是纯函数（不碰数据库）：这里直接喂 `argv[2..]` 形状的 token 列表，断言
 * 取值 / 互斥 / 边界 / 未知参数 / `-h`，并顺带钉住 usage 文本里必须出现的选项与退出码
 * （usage 与行为漂移会让 #821 的 spawn 参数或用户手工命令失效，而编译与集成测试都不报错）。
 */
#include "batch_options.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace {

using dztrader::dp::gm::commit_usage;
using dztrader::dp::gm::CommitOptions;
using dztrader::dp::gm::CommitOptionsParseResult;
using dztrader::dp::gm::discard_usage;
using dztrader::dp::gm::DiscardOptions;
using dztrader::dp::gm::DiscardOptionsParseResult;
using dztrader::dp::gm::gc_usage;
using dztrader::dp::gm::GcOptions;
using dztrader::dp::gm::GcOptionsParseResult;
using dztrader::dp::gm::parse_commit_options;
using dztrader::dp::gm::parse_discard_options;
using dztrader::dp::gm::parse_gc_options;

std::vector<std::string_view> args(std::initializer_list<std::string_view> values) {
    return std::vector<std::string_view>(values.begin(), values.end());
}

// ----------------------------------------------------------------------------
// commit
// ----------------------------------------------------------------------------

TEST(BatchOptionsTest, CommitParsePreview) {
    const CommitOptionsParseResult parsed =
        parse_commit_options(args({"--batch-id", "42", "--preview"}));
    ASSERT_TRUE(parsed.options.has_value()) << parsed.error;
    EXPECT_EQ(parsed.options->batch_id, 42);
    EXPECT_TRUE(parsed.options->preview);
    EXPECT_TRUE(parsed.options->market_version.empty());
    EXPECT_EQ(parsed.options->busy_timeout_ms, CommitOptions::kDefaultBusyTimeoutMs);
}

TEST(BatchOptionsTest, CommitParseApplyWithExplicitBusyTimeout) {
    const CommitOptionsParseResult parsed = parse_commit_options(args(
        {"--batch-id", "7", "--market-version", "mv1-0123456789abcdef", "--busy-timeout-ms", "0"}));
    ASSERT_TRUE(parsed.options.has_value()) << parsed.error;
    EXPECT_EQ(parsed.options->batch_id, 7);
    EXPECT_FALSE(parsed.options->preview);
    EXPECT_EQ(parsed.options->market_version, "mv1-0123456789abcdef");
    EXPECT_EQ(parsed.options->busy_timeout_ms, 0);  // 0 = 不等待（等锁立即失败）
}

TEST(BatchOptionsTest, CommitParseRejectsPreviewAndTokenTogether) {
    const CommitOptionsParseResult parsed =
        parse_commit_options(args({"--batch-id", "1", "--preview", "--market-version", "mv1-x"}));
    EXPECT_FALSE(parsed.options.has_value());
    EXPECT_FALSE(parsed.error.empty());
}

TEST(BatchOptionsTest, CommitParseAllowsNeitherModeAtParseLevel) {
    // `committed` 批次的幂等回放允许两个都不给（状态判定先于参数检查）；语义由 run_commit
    // 按批次状态决定：ready 批次缺令牌 = exit 2，committed 批次 = 幂等 0。
    const CommitOptionsParseResult parsed = parse_commit_options(args({"--batch-id", "9"}));
    ASSERT_TRUE(parsed.options.has_value()) << parsed.error;
    EXPECT_FALSE(parsed.options->preview);
    EXPECT_TRUE(parsed.options->market_version.empty());
}

TEST(BatchOptionsTest, CommitParseRejectsInvalidBatchId) {
    for (const std::string_view value : {"0", "-3", "abc", ""}) {
        const CommitOptionsParseResult parsed =
            parse_commit_options(args({"--batch-id", value, "--preview"}));
        EXPECT_FALSE(parsed.options.has_value()) << "value=" << value;
        EXPECT_FALSE(parsed.error.empty()) << "value=" << value;
    }
}

TEST(BatchOptionsTest, CommitParseRejectsMissingBatchId) {
    const CommitOptionsParseResult parsed = parse_commit_options(args({"--preview"}));
    EXPECT_FALSE(parsed.options.has_value());
    EXPECT_FALSE(parsed.error.empty());
}

TEST(BatchOptionsTest, CommitParseRejectsMissingValueAndUnknownOption) {
    EXPECT_FALSE(parse_commit_options(args({"--batch-id"})).options.has_value());
    EXPECT_FALSE(parse_commit_options(args({"--preview"})).options.has_value());
    const CommitOptionsParseResult unknown =
        parse_commit_options(args({"--batch-id", "1", "--preview", "--bogus"}));
    EXPECT_FALSE(unknown.options.has_value());
    EXPECT_FALSE(unknown.error.empty());
}

TEST(BatchOptionsTest, CommitParseBusyTimeoutBounds) {
    EXPECT_FALSE(
        parse_commit_options(args({"--batch-id", "1", "--preview", "--busy-timeout-ms", "-1"}))
            .options.has_value());
    EXPECT_FALSE(
        parse_commit_options(args({"--batch-id", "1", "--preview", "--busy-timeout-ms", "600001"}))
            .options.has_value());
    EXPECT_TRUE(
        parse_commit_options(args({"--batch-id", "1", "--preview", "--busy-timeout-ms", "600000"}))
            .options.has_value());
}

TEST(BatchOptionsTest, CommitParseHelp) {
    const CommitOptionsParseResult parsed = parse_commit_options(args({"-h"}));
    EXPECT_TRUE(parsed.help);
    EXPECT_FALSE(parsed.options.has_value());
    EXPECT_TRUE(parse_commit_options(args({"--help"})).help);
}

// ----------------------------------------------------------------------------
// discard
// ----------------------------------------------------------------------------

TEST(BatchOptionsTest, DiscardParseOk) {
    const DiscardOptionsParseResult parsed = parse_discard_options(args({"--batch-id", "11"}));
    ASSERT_TRUE(parsed.options.has_value()) << parsed.error;
    EXPECT_EQ(parsed.options->batch_id, 11);
}

TEST(BatchOptionsTest, DiscardParseRejectsBadInput) {
    EXPECT_FALSE(parse_discard_options(args({})).options.has_value());
    EXPECT_FALSE(parse_discard_options(args({"--batch-id", "0"})).options.has_value());
    EXPECT_FALSE(parse_discard_options(args({"--batch-id", "1", "--preview"})).options.has_value());
    EXPECT_TRUE(parse_discard_options(args({"--help"})).help);
}

// ----------------------------------------------------------------------------
// gc
// ----------------------------------------------------------------------------

TEST(BatchOptionsTest, GcParseAllOptions) {
    const GcOptionsParseResult parsed = parse_gc_options(
        args({"--dry-run", "--batch-id", "5", "--fetching-stale-seconds", "60",
              "--ready-stale-seconds", "0", "--committing-stale-seconds", "86400"}));
    ASSERT_TRUE(parsed.options.has_value()) << parsed.error;
    EXPECT_TRUE(parsed.options->dry_run);
    ASSERT_TRUE(parsed.options->batch_id.has_value());
    EXPECT_EQ(*parsed.options->batch_id, 5);
    EXPECT_EQ(parsed.options->fetching_stale_seconds, 60);
    EXPECT_EQ(parsed.options->ready_stale_seconds, 0);  // 0 = 立即（手工收敛崩溃残留）
    EXPECT_EQ(parsed.options->committing_stale_seconds, 86400);
}

TEST(BatchOptionsTest, GcParseDefaultsAndHelp) {
    const GcOptionsParseResult parsed = parse_gc_options(args({}));
    ASSERT_TRUE(parsed.options.has_value()) << parsed.error;
    EXPECT_FALSE(parsed.options->dry_run);
    EXPECT_FALSE(parsed.options->batch_id.has_value());
    EXPECT_EQ(parsed.options->fetching_stale_seconds, GcOptions::kDefaultFetchingStaleSeconds);
    EXPECT_EQ(parsed.options->ready_stale_seconds, GcOptions::kDefaultReadyStaleSeconds);
    EXPECT_EQ(parsed.options->committing_stale_seconds, GcOptions::kDefaultCommittingStaleSeconds);
    EXPECT_TRUE(parse_gc_options(args({"--help"})).help);
}

TEST(BatchOptionsTest, GcParseRejectsInvalidValues) {
    EXPECT_FALSE(parse_gc_options(args({"--fetching-stale-seconds", "-1"})).options.has_value());
    EXPECT_FALSE(parse_gc_options(args({"--ready-stale-seconds", "31622401"})).options.has_value());
    EXPECT_FALSE(parse_gc_options(args({"--batch-id", "0"})).options.has_value());
    EXPECT_FALSE(parse_gc_options(args({"--bogus"})).options.has_value());
    EXPECT_FALSE(parse_gc_options(args({"--dry-run", "--batch-id"})).options.has_value());
}

// ----------------------------------------------------------------------------
// usage 文本：必须覆盖子进程调用方依赖的选项与退出码（与 provider_error.h 同源）
// ----------------------------------------------------------------------------

TEST(BatchOptionsTest, UsageTextsCoverDocumentedOptionsAndExitCodes) {
    const std::string commit = commit_usage();
    for (const std::string_view expected :
         {"--batch-id", "--preview", "--market-version", "--busy-timeout-ms", "exit: 0 ok",
          "15 preview stale", "16 market db unavailable", "17 commit rolled back",
          "18 commit result unconfirmed"}) {
        EXPECT_NE(commit.find(expected), std::string::npos) << "commit usage missing " << expected;
    }
    const std::string discard = discard_usage();
    for (const std::string_view expected :
         {"--batch-id", "13 invalid batch state", "19 discard result unconfirmed"}) {
        EXPECT_NE(discard.find(expected), std::string::npos)
            << "discard usage missing " << expected;
    }
    const std::string gc = gc_usage();
    for (const std::string_view expected :
         {"--dry-run", "--batch-id", "--fetching-stale-seconds", "--ready-stale-seconds",
          "--committing-stale-seconds"}) {
        EXPECT_NE(gc.find(expected), std::string::npos) << "gc usage missing " << expected;
    }
}

}  // namespace
