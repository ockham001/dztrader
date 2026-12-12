/**
 * @file batch_options.h
 * @brief `dzdp_gm commit / discard / gc` 的命令行参数模型与用法文本（#820）
 *
 * ## 为什么预览在 commit 上是一个显式开关
 *
 * REST 的预览是 `GET /api/data-import/batches/{id}`（#821 在 dzweb 侧用同一个
 * `plan_instrument_import()` 算，契约 rest §2.12.3）；纯命令行闭环（#812 用户故事 33 /
 * #820 AC）需要一个不进 Web 也能看统计的入口，本票把它做成 `commit --preview`：只算
 * 预览 + 库版本令牌、**不写任何库**，然后 `commit --market-version <令牌>` 才真正应用。
 * 两者互斥、缺一即用法错误——不允许「不带令牌直接应用」，那是契约 §2.12.4「不基于过期
 * 预览盲改库」的唯一防线（`--market-version` 就是预览里看到的令牌）。
 *
 * ## 纯函数约束
 *
 * 本文件及其实现不碰数据库、不碰网络：参数解析与 usage 文本都可单测。
 */
#ifndef DZTRADER_DP_GM_BATCH_OPTIONS_H_
#define DZTRADER_DP_GM_BATCH_OPTIONS_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dztrader::dp::gm {

/// `dzdp_gm commit` 参数。
struct CommitOptions {
    /// 写者等锁档位（毫秒）：与既有写路径同档（契约 rest §2.12.4 的 15 s 写档；
    /// `MarketWriteConnection::open_existing` 的 busy_timeout）。
    static constexpr int kDefaultBusyTimeoutMs = 15000;

    std::int64_t batch_id = 0;
    bool preview = false;        ///< true = 只打印预览与库版本令牌，不写库
    std::string market_version;  ///< 非空 = 用户看过的预览令牌（应用前比对）
    int busy_timeout_ms = kDefaultBusyTimeoutMs;
};

/// `dzdp_gm discard` 参数。
struct DiscardOptions {
    std::int64_t batch_id = 0;
};

/// `dzdp_gm gc` 参数。
///
/// 阈值是**实现定义**（契约只写「长时间停留」）：`fetching` / `committing` 默认 1 小时，
/// `ready` 默认 7 天——就绪批次在等用户决定，回收太早会丢预览；取数 / 提交残留进程退出
/// 后几分钟内就可判定失败，1 小时足够宽。启动期 gc 用默认值；手工 `gc` 可用参数覆盖
/// （例如 `--committing-stale-seconds 0` 立刻收敛崩溃残留的提交中批次）。
struct GcOptions {
    static constexpr int kDefaultFetchingStaleSeconds = 3600;
    static constexpr int kDefaultReadyStaleSeconds = 604800;
    static constexpr int kDefaultCommittingStaleSeconds = 3600;

    bool dry_run = false;  ///< true = 只列出候选，不写库
    int fetching_stale_seconds = kDefaultFetchingStaleSeconds;
    int ready_stale_seconds = kDefaultReadyStaleSeconds;
    int committing_stale_seconds = kDefaultCommittingStaleSeconds;

    /// 只处理指定批次（可选；仍受对应阈值约束）。手工收敛崩溃残留的 `committing` 批次用
    /// `gc --batch-id N --committing-stale-seconds 0`，不必扫全量。
    std::optional<std::int64_t> batch_id;
};

/// 参数解析结果（模板：三个子命令共用一套形状）。
template <typename Options>
struct BatchOptionsParseResult {
    std::optional<Options> options;  ///< 有值 = 解析成功
    std::string error;               ///< 非空 = 用法错误（英文小写、无句号、`prose | k=v`）
    bool help = false;               ///< 请求打印用法（`-h` / `--help`）
};

using CommitOptionsParseResult = BatchOptionsParseResult<CommitOptions>;
using DiscardOptionsParseResult = BatchOptionsParseResult<DiscardOptions>;
using GcOptionsParseResult = BatchOptionsParseResult<GcOptions>;

/// 解析 `commit` 之后的参数（`argv[2..]`）。
///
/// - `--batch-id <id>` 必填（正整数）；
/// - `--preview` 与 `--market-version <token>` 互斥；`--market-version` 的令牌取自
///   `--preview` 输出。**应用必须带令牌**（`run_commit()` 在 `ready` 批次上校验）；
///   两者都不给时命令仍可解析——`committed` 批次的幂等回放不要求令牌（契约 rest §2.12.4），
///   是否缺令牌由 `run_commit()` 按批次状态判定；
/// - `--busy-timeout-ms <n>` 可选（默认 15000；`0` = 不等待，上限 600000）。
[[nodiscard]] CommitOptionsParseResult parse_commit_options(
    const std::vector<std::string_view>& args);

/// 解析 `discard` 之后的参数：只接受 `--batch-id <id>`（必填）。
[[nodiscard]] DiscardOptionsParseResult parse_discard_options(
    const std::vector<std::string_view>& args);

/// 解析 `gc` 之后的参数：`--dry-run`、三个阈值（秒，>=0）。
[[nodiscard]] GcOptionsParseResult parse_gc_options(const std::vector<std::string_view>& args);

/// 三个子命令的用法文本（main 的顶层 usage 引用同一份；打 stderr）。
[[nodiscard]] std::string commit_usage();
[[nodiscard]] std::string discard_usage();
[[nodiscard]] std::string gc_usage();

}  // namespace dztrader::dp::gm

#endif  // DZTRADER_DP_GM_BATCH_OPTIONS_H_
