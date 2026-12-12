/**
 * @file batch_options.cpp
 * @brief `dzdp_gm commit / discard / gc` 参数解析与用法文本（#820；纯函数）
 */
#include "batch_options.h"

#include <charconv>
#include <format>

namespace dztrader::dp::gm {
namespace {

/// 解析失败的错误文本（全英文、小写开头、无句号、`prose | k=v`）
std::string usage_error(std::string_view prose, std::string_view key, std::string_view value) {
    return std::format("{} | {}=\"{}\"", prose, key, value);
}

bool parse_int64(std::string_view text, std::int64_t& out) {
    if (text.empty()) {
        return false;
    }
    const char* begin = text.data();
    const char* end = text.data() + text.size();
    const auto result = std::from_chars(begin, end, out);
    return result.ec == std::errc{} && result.ptr == end;
}

/// `--batch-id`：正整数（0 / 负数 / 非数字都是用法错误）
bool parse_batch_id(std::string_view text, std::int64_t& out) {
    std::int64_t value = 0;
    if (!parse_int64(text, value) || value <= 0) {
        return false;
    }
    out = value;
    return true;
}

/// gc 阈值秒数：>= 0，上限一年（防止误传毫秒把整批回收掉）
bool parse_stale_seconds(std::string_view text, int& out) {
    std::int64_t value = 0;
    if (!parse_int64(text, value)) {
        return false;
    }
    if (value < 0 || value > 366LL * 24 * 3600) {
        return false;
    }
    out = static_cast<int>(value);
    return true;
}

bool parse_busy_timeout_ms(std::string_view text, int& out) {
    std::int64_t value = 0;
    if (!parse_int64(text, value)) {
        return false;
    }
    // 0 = 立即失败（测试用它验「拿不到写锁」）；上限 10 分钟，避免误传秒数长挂
    if (value < 0 || value > 600000) {
        return false;
    }
    out = static_cast<int>(value);
    return true;
}

}  // namespace

CommitOptionsParseResult parse_commit_options(const std::vector<std::string_view>& args) {
    CommitOptions options;
    bool batch_id_seen = false;
    bool market_version_seen = false;
    bool preview_seen = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "-h" || arg == "--help") {
            CommitOptionsParseResult result;
            result.help = true;
            return result;
        }
        if (arg == "--batch-id" || arg == "--market-version" || arg == "--busy-timeout-ms") {
            if (i + 1 >= args.size()) {
                return CommitOptionsParseResult{
                    std::nullopt, usage_error("missing option value", "option", arg), false};
            }
            const std::string_view value = args[++i];
            if (arg == "--batch-id") {
                if (!parse_batch_id(value, options.batch_id)) {
                    return CommitOptionsParseResult{
                        std::nullopt, usage_error("invalid batch id", "value", value), false};
                }
                batch_id_seen = true;
            } else if (arg == "--market-version") {
                if (value.empty()) {
                    return CommitOptionsParseResult{
                        std::nullopt,
                        usage_error("empty market version", "option", "--market-version"), false};
                }
                options.market_version = std::string(value);
                market_version_seen = true;
            } else {
                if (!parse_busy_timeout_ms(value, options.busy_timeout_ms)) {
                    return CommitOptionsParseResult{
                        std::nullopt, usage_error("invalid busy timeout", "value", value), false};
                }
            }
            continue;
        }
        if (arg == "--preview") {
            options.preview = true;
            preview_seen = true;
            continue;
        }
        return CommitOptionsParseResult{std::nullopt, usage_error("unknown option", "option", arg),
                                        false};
    }
    if (!batch_id_seen) {
        return CommitOptionsParseResult{
            std::nullopt, usage_error("missing required option", "option", "--batch-id"), false};
    }
    if (preview_seen && market_version_seen) {
        return CommitOptionsParseResult{
            std::nullopt,
            usage_error("--preview and --market-version are mutually exclusive", "option",
                        "--preview"),
            false};
    }
    CommitOptionsParseResult result;
    result.options = std::move(options);
    return result;
}

DiscardOptionsParseResult parse_discard_options(const std::vector<std::string_view>& args) {
    DiscardOptions options;
    bool batch_id_seen = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "-h" || arg == "--help") {
            DiscardOptionsParseResult result;
            result.help = true;
            return result;
        }
        if (arg == "--batch-id") {
            if (i + 1 >= args.size()) {
                return DiscardOptionsParseResult{
                    std::nullopt, usage_error("missing option value", "option", arg), false};
            }
            if (!parse_batch_id(args[++i], options.batch_id)) {
                return DiscardOptionsParseResult{
                    std::nullopt, usage_error("invalid batch id", "value", args[i]), false};
            }
            batch_id_seen = true;
            continue;
        }
        return DiscardOptionsParseResult{std::nullopt, usage_error("unknown option", "option", arg),
                                         false};
    }
    if (!batch_id_seen) {
        return DiscardOptionsParseResult{
            std::nullopt, usage_error("missing required option", "option", "--batch-id"), false};
    }
    DiscardOptionsParseResult result;
    result.options = std::move(options);
    return result;
}

GcOptionsParseResult parse_gc_options(const std::vector<std::string_view>& args) {
    GcOptions options;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "-h" || arg == "--help") {
            GcOptionsParseResult result;
            result.help = true;
            return result;
        }
        if (arg == "--dry-run") {
            options.dry_run = true;
            continue;
        }
        if (arg == "--batch-id") {
            if (i + 1 >= args.size()) {
                return GcOptionsParseResult{
                    std::nullopt, usage_error("missing option value", "option", arg), false};
            }
            std::int64_t batch_id = 0;
            if (!parse_batch_id(args[++i], batch_id)) {
                return GcOptionsParseResult{
                    std::nullopt, usage_error("invalid batch id", "value", args[i]), false};
            }
            options.batch_id = batch_id;
            continue;
        }
        if (arg == "--fetching-stale-seconds" || arg == "--ready-stale-seconds" ||
            arg == "--committing-stale-seconds") {
            if (i + 1 >= args.size()) {
                return GcOptionsParseResult{
                    std::nullopt, usage_error("missing option value", "option", arg), false};
            }
            const std::string_view value = args[++i];
            int seconds = 0;
            if (!parse_stale_seconds(value, seconds)) {
                return GcOptionsParseResult{
                    std::nullopt, usage_error("invalid stale seconds", "value", value), false};
            }
            if (arg == "--fetching-stale-seconds") {
                options.fetching_stale_seconds = seconds;
            } else if (arg == "--ready-stale-seconds") {
                options.ready_stale_seconds = seconds;
            } else {
                options.committing_stale_seconds = seconds;
            }
            continue;
        }
        return GcOptionsParseResult{std::nullopt, usage_error("unknown option", "option", arg),
                                    false};
    }
    GcOptionsParseResult result;
    result.options = std::move(options);
    return result;
}

std::string commit_usage() {
    return "usage: dzdp_gm commit [options]\n"
           "\n"
           "  --batch-id <id>            required; batch to apply\n"
           "  --preview                  compute the preview and the market version token only;\n"
           "                             writes nothing, batch stays ready\n"
           "  --market-version <token>   apply the staged rows; token must be the one printed by\n"
           "                             --preview (stale token => re-run --preview)\n"
           "  --busy-timeout-ms <n>      write lock timeout in ms (default 15000)\n"
           "\n"
           "  --preview and --market-version are mutually exclusive. A ready batch requires\n"
           "  one of them; a committed batch replays idempotently without either.\n"
           "\n"
           "stdout: one line of JSON (preview or committed summary); diagnostics go to stderr.\n"
           "\n"
           "exit: 0 ok (committed; repeated commit is idempotent), 2 usage,\n"
           "      11 staging/internal error, 12 batch not found, 13 invalid batch state,\n"
           "      14 batch busy (fetching/committing), 15 preview stale (re-preview required),\n"
           "      16 market db unavailable or write lock timeout,\n"
           "      17 commit rolled back, 18 commit result unconfirmed, 1 unclassified\n";
}

std::string discard_usage() {
    return "usage: dzdp_gm discard [options]\n"
           "\n"
           "  --batch-id <id>   required; batch to discard (staged rows are deleted, the\n"
           "                    instruments table is never touched)\n"
           "\n"
           "stdout: one line of JSON; diagnostics go to stderr.\n"
           "\n"
           "exit: 0 ok (repeated discard is idempotent), 2 usage, 11 staging/internal error,\n"
           "      12 batch not found, 13 invalid batch state (committed),\n"
           "      14 batch busy (fetching/committing), 19 discard result unconfirmed,\n"
           "      1 unclassified\n";
}

std::string gc_usage() {
    return "usage: dzdp_gm gc [options]\n"
           "\n"
           "  --dry-run                         list candidates without writing\n"
           "  --batch-id <id>                   restrict to one batch (still threshold-bound;\n"
           "                                    use --committing-stale-seconds 0 to reconcile a\n"
           "                                    crashed commit of that batch right away)\n"
           "  --fetching-stale-seconds <n>      stale fetching threshold (default 3600)\n"
           "  --ready-stale-seconds <n>         stale ready threshold (default 604800)\n"
           "  --committing-stale-seconds <n>    stale committing threshold (default 3600);\n"
           "                                    committing batches are reconciled before sweeping\n"
           "\n"
           "  Every subcommand runs one best-effort gc at startup with the default thresholds.\n"
           "\n"
           "stdout: one line of JSON; diagnostics go to stderr.\n"
           "\n"
           "exit: 0 ok, 2 usage, 11 staging/internal error, 1 unclassified\n";
}

}  // namespace dztrader::dp::gm
