/**
 * @file fetch_command.cpp
 * @brief `dzdp_gm fetch` 编排实现（#819）
 */
#include "fetch_command.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <dztrader/core/path.h>
#include <dztrader/marketstore/import_batch_state.h>
#include <dztrader/marketstore/import_summary_json.h>
#include <dztrader/platform/data_provider_config.h>

#include "fetch_options.h"
#include "gm_client.h"
#include "provider_error.h"
#include "provider_mapping.h"
#include "staging_store.h"

namespace dztrader::dp::gm {
namespace {

using marketstore::ImportBatchFailure;
using marketstore::InstrumentRecord;

/// 一次取数的计数汇总（成功时打成 stdout JSON 的计数段，真机取证也用它）
struct FetchCounts {
    std::int64_t static_rows = 0;
    std::int64_t daily_rows = 0;
    std::int64_t merged_rows = 0;
    std::int64_t staged_rows = 0;
    /// 跳过原因机器码 → 行数（映射不出的行，不写占位值）。键只能是契约 rest §2.12.3 的
    /// 五码之一：`skip()` 只接受枚举、经 `provider_skip_reason_token()` 取码，实现里没有
    /// 兜底 token 可写（旧的 `"unmapped"` 兜底已删除）。
    std::map<std::string, std::int64_t> skipped;

    void skip(ProviderSkipReason reason) { ++skipped[provider_skip_reason_token(reason)]; }
};

/// 本地看门狗：GM SDK 在终端端口不通时于 C 层**无限等待**（dzdp_gm.md §2.1），
/// 超时后直接终止进程——批次停在 `fetching`（异常安全 AC 要求的可重试 / 可丢弃状态），
/// 不尝试从看门狗线程碰数据库（避免与主线程的 SQLite 连接竞争）。
class FetchWatchdog {
public:
    explicit FetchWatchdog(int timeout_seconds)
        : timeout_seconds_(timeout_seconds) {
        if (timeout_seconds_ > 0) {
            thread_ = std::thread([this] { run(); });
        }
    }

    FetchWatchdog(const FetchWatchdog&) = delete;
    FetchWatchdog& operator=(const FetchWatchdog&) = delete;

    ~FetchWatchdog() { stop(); }

    void stop() {
        stopped_.store(true, std::memory_order_relaxed);
        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    void run() {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds_);
        while (!stopped_.load(std::memory_order_relaxed)) {
            if (std::chrono::steady_clock::now() >= deadline) {
                std::fprintf(
                    stderr,
                    "error: fetch watchdog timeout | timeout_s=%d advice=\"the provider terminal "
                    "may be unreachable (both 7001 and 7050 must be reachable); the batch stays "
                    "fetching and can be retried or discarded\"\n",
                    timeout_seconds_);
                std::_Exit(kExitTimeout);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }

    int timeout_seconds_ = 0;
    std::atomic<bool> stopped_{false};
    std::thread thread_;
};

/// 把两趟结果按提供商 `symbol` 合并：静态趟为基准，日频趟补 `multiplier` / `margin_ratio` /
/// `exercise_price`（`SymbolContent` 的字段），静态趟没有的行用日频行自带的 `info` 补。
[[nodiscard]] bool merge_provider_rows(const std::vector<ProviderRow>& static_rows,
                                       const std::vector<ProviderRow>& daily_rows,
                                       std::vector<ProviderRow>& merged,
                                       ProviderFailure& failure) {
    std::unordered_map<std::string, std::size_t> index;
    merged.reserve(static_rows.size() + daily_rows.size());
    for (const ProviderRow& row : static_rows) {
        if (row.symbol.empty()) {
            failure = ProviderFailure{ImportBatchFailure::ProviderError, 0,
                                      "provider static row has empty symbol", false};
            return false;
        }
        index.emplace(row.symbol, merged.size());
        merged.push_back(row);
    }
    for (const ProviderRow& row : daily_rows) {
        if (row.symbol.empty()) {
            failure = ProviderFailure{ImportBatchFailure::ProviderError, 0,
                                      "provider daily row has empty symbol", false};
            return false;
        }
        const auto found = index.find(row.symbol);
        if (found == index.end()) {
            index.emplace(row.symbol, merged.size());
            merged.push_back(row);
            continue;
        }
        ProviderRow& target = merged[found->second];
        target.has_daily = true;
        target.multiplier = row.multiplier;
        target.margin_ratio = row.margin_ratio;
        target.exercise_price = row.exercise_price;
        target.trade_date = row.trade_date;
    }
    return true;
}

/// 两趟结果 → 暂存记录（映射 + 跳过统计 + 主键重复守卫）。
[[nodiscard]] bool build_staged_records(const std::vector<ProviderRow>& merged,
                                        const FetchOptions& options,
                                        std::unordered_set<std::string>& seen,
                                        std::vector<InstrumentRecord>& records,
                                        FetchCounts& counts,
                                        ProviderFailure& failure) {
    for (const ProviderRow& row : merged) {
        // 指定交易日范围只暂存该日存活的合约：日频趟就是该日的存活集合，静态趟只用来补字段
        if (options.scope.kind == FetchScopeKind::TradingDay && !row.has_daily) {
            continue;
        }
        // 品类按行判定（#855）：不再把「本次请求的品类」当成整批行的品类。
        MappedRecordResult mapped = map_provider_row(row);
        if (!mapped.record.has_value()) {
            if (!mapped.skip_reason.has_value()) {
                // 映射层契约：无记录 ⇔ 有原因码。两者都空是实现缺陷，明确失败而不是静默丢行。
                failure =
                    ProviderFailure{ImportBatchFailure::InternalError, 0,
                                    "provider row mapping returned no record and no reason", false};
                return false;
            }
            counts.skip(*mapped.skip_reason);
            continue;
        }
        const std::string& instrument_id = mapped.record->instrument_id;
        if (!seen.insert(instrument_id).second) {
            // 提供商数据里的同一 instrument_id 出现两次 = 暂存表主键冲突；静默覆盖会丢一条
            // 合约（seen 里两行可能对应不同到期年），因此整批明确失败而不是悄悄去重。
            failure =
                ProviderFailure{ImportBatchFailure::ProviderError, 0,
                                std::format("duplicate provider instrument id | "
                                            "instrument_id={} exchange={} symbol={}",
                                            instrument_id, mapped.record->exchange_id, row.symbol),
                                false};
            return false;
        }
        records.push_back(std::move(*mapped.record));
    }
    return true;
}

[[nodiscard]] nlohmann::json scope_json(const FetchScope& scope) {
    nlohmann::json json = nlohmann::json::object();
    json["kind"] = std::string(fetch_scope_token(scope));
    if (scope.kind == FetchScopeKind::TradingDay) {
        json["date"] = scope.trading_day;
    }
    return json;
}

[[nodiscard]] nlohmann::json string_array(const std::vector<std::string>& values) {
    nlohmann::json array = nlohmann::json::array();
    for (const std::string& value : values) {
        array.push_back(value);
    }
    return array;
}

[[nodiscard]] nlohmann::json product_class_array(
    const std::vector<FetchProductClass>& product_classes) {
    nlohmann::json array = nlohmann::json::array();
    for (const FetchProductClass product_class : product_classes) {
        array.push_back(std::string(fetch_product_class_token(product_class)));
    }
    return array;
}

/// 失败分类写进批次头（`failure_json`；契约 rest §2.12.3 的 shape），并打 stderr 诊断。
/// @return 最终退出码
int fail_batch(StagingStore& store,
               std::int64_t batch_id,
               const dztrader::platform::DataProviderConfig& config,
               const ProviderFailure& failure) {
    ProviderFailure redacted = failure;
    redacted.message = dztrader::platform::redact_data_provider_token(failure.message, config);
    const nlohmann::json failure_json = provider_failure_json(redacted);
    try {
        store.mark_failed(batch_id, failure_json);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "warn: batch failure record failed | error=\"%s\"\n", error.what());
    }
    std::fprintf(stderr,
                 "error: fetch failed | batch_id=%lld code=\"%s\" provider_status=%d "
                 "detail=\"%s\"\n",
                 static_cast<long long>(batch_id),
                 marketstore::import_batch_failure_token(failure.failure_class), failure.status,
                 redacted.message.c_str());
    return provider_failure_exit_code(failure.failure_class);
}

/// 解析 / 校验批次（崩溃重试 / dzweb 创建后触发取数）或新建批次。
/// @return 退出码（0 = 成功，`batch_id` 有值）
int resolve_batch(StagingStore& store, const FetchOptions& options, std::int64_t& batch_id) {
    const std::string mode_token = marketstore::instrument_import_mode_token(options.mode);
    if (!options.batch_id.has_value()) {
        batch_id = store.create_batch(options.provider, mode_token, fetch_request_json(options));
        std::fprintf(stderr, "info: batch created | batch_id=%lld provider=\"%s\" mode=\"%s\"\n",
                     static_cast<long long>(batch_id), options.provider.c_str(),
                     mode_token.c_str());
        return kExitOk;
    }

    const std::optional<ImportBatchRow> batch = store.load_batch(*options.batch_id);
    if (!batch.has_value()) {
        std::fprintf(stderr, "error: batch not found | batch_id=%lld\n",
                     static_cast<long long>(*options.batch_id));
        return kExitStaging;
    }
    if (batch->provider != options.provider) {
        std::fprintf(stderr,
                     "error: batch provider mismatch | batch_id=%lld batch_provider=\"%s\" "
                     "argument=\"%s\"\n",
                     static_cast<long long>(batch->batch_id), batch->provider.c_str(),
                     options.provider.c_str());
        return kExitUsage;
    }
    if (batch->mode != mode_token) {
        std::fprintf(
            stderr,
            "error: batch mode mismatch | batch_id=%lld batch_mode=\"%s\" "
            "argument=\"%s\" advice=\"pass the mode recorded when the batch was created\"\n",
            static_cast<long long>(batch->batch_id), batch->mode.c_str(), mode_token.c_str());
        return kExitUsage;
    }
    // 状态取值域校验（词表唯一真相源 import_batch_state.h）：库里出现词表外的状态 =
    // 契约与实现的漂移，明确失败而不是按「不可重试」含糊处理。
    if (!marketstore::is_import_batch_status(batch->status)) {
        std::fprintf(stderr,
                     "error: unknown batch status | batch_id=%lld status=\"%s\" advice=\"the "
                     "row was written by a different schema or is corrupt; do not retry\"\n",
                     static_cast<long long>(batch->batch_id), batch->status.c_str());
        return kExitStaging;
    }
    // 崩溃重试：fetching（取数中崩溃）与 failed（已记录分类、修配置后可重试）允许续跑；
    // ready 及之后的状态不再重取（提交 / 取消归 #820）。
    if (batch->status != marketstore::kImportBatchStatusFetching &&
        batch->status != marketstore::kImportBatchStatusFailed) {
        std::fprintf(stderr,
                     "error: batch not retryable | batch_id=%lld status=\"%s\" advice=\"create a "
                     "new batch; commit or discard belongs to the existing batch\"\n",
                     static_cast<long long>(batch->batch_id), batch->status.c_str());
        return kExitStaging;
    }
    try {
        const nlohmann::json stored = nlohmann::json::parse(batch->request_json);
        const nlohmann::json expected = fetch_request_json(options);
        if (stored != expected) {
            std::fprintf(stderr,
                         "warn: batch request differs from cli arguments | batch_id=%lld "
                         "stored=\"%s\" arguments=\"%s\"\n",
                         static_cast<long long>(batch->batch_id), stored.dump().c_str(),
                         expected.dump().c_str());
        }
    } catch (const std::exception&) {
        std::fprintf(stderr, "warn: batch request unparsable | batch_id=%lld\n",
                     static_cast<long long>(batch->batch_id));
    }
    batch_id = batch->batch_id;
    std::fprintf(stderr,
                 "info: batch resumed | batch_id=%lld status=\"%s\" provider=\"%s\" mode=\"%s\"\n",
                 static_cast<long long>(batch_id), batch->status.c_str(), batch->provider.c_str(),
                 batch->mode.c_str());
    return kExitOk;
}

}  // namespace

int run_fetch(const std::vector<std::string_view>& args) {
    const FetchOptionsParseResult parsed = parse_fetch_options(args);
    if (parsed.help) {
        std::fputs(fetch_usage().c_str(), stderr);
        return kExitOk;
    }
    if (!parsed.options.has_value()) {
        std::fprintf(stderr, "error: %s | advice=\"run 'dzdp_gm fetch --help'\"\n",
                     parsed.error.c_str());
        return kExitUsage;
    }
    const FetchOptions options = *parsed.options;

    // ---- 提供商配置（独立配置文件；缺失时自动生成默认值，见 AGENTS §一.6 / 契约 rest §2.12.1）
    const std::filesystem::path config_path =
        dztrader::platform::data_provider_config_path(dztrader::paths::configs());
    dztrader::platform::DataProviderConfig config;
    try {
        config = dztrader::platform::load_or_create_data_provider_config(config_path);
    } catch (const std::exception& error) {
        std::fprintf(stderr,
                     "error: provider config unreadable | path=\"%s\" detail=\"%s\" "
                     "advice=\"fix or delete the file; it is regenerated with defaults when "
                     "missing\"\n",
                     config_path.string().c_str(), error.what());
        return kExitConfig;
    }
    if (const char* problem = dztrader::platform::data_provider_config_problem(config);
        problem != nullptr) {
        std::fprintf(stderr,
                     "error: provider config unusable | code=\"%s\" path=\"%s\" advice=\"fill the "
                     "provider token and terminal endpoint in the data management page, or edit "
                     "the file\"\n",
                     problem, config_path.string().c_str());
        return kExitConfig;
    }

    // ---- 暂存库 + 批次头（批次必须先于取数存在：失败要能把分类写回批次头供追溯）
    std::int64_t batch_id = 0;
    std::optional<StagingStore> store;
    try {
        store.emplace(StagingStore::open(dztrader::paths::platform_db()));
    } catch (const std::exception& error) {
        std::fprintf(stderr, "error: staging unavailable | path=\"%s\" error=\"%s\"\n",
                     dztrader::paths::platform_db().string().c_str(), error.what());
        return kExitStaging;
    }
    {
        const int code = resolve_batch(*store, options, batch_id);
        if (code != kExitOk) {
            return code;
        }
    }

    FetchWatchdog watchdog(options.timeout_seconds);
    const auto started = std::chrono::steady_clock::now();

    // ---- 两趟取数 + 映射（任何提供商失败 / 本地异常都写批次 failure 后退出）
    FetchCounts counts;
    std::vector<InstrumentRecord> records;
    try {
        // 请求方向交易所映射（平台 id → 提供商侧名称；契约 instrument §5）在 try 内完成：
        // 未映射的交易所是编程错误（`parse_fetch_options` 已 fail-closed），要能把批次写成
        // failed 而不是让异常穿过到进程外。
        const std::string exchanges_csv = fetch_exchanges_csv(options.exchanges);
        std::fprintf(stderr,
                     "info: fetch started | batch_id=%lld provider=\"%s\" scope=\"%s\" "
                     "product_classes=\"%s\" exchanges=\"%s\" mode=\"%s\" timeout_s=%d\n",
                     static_cast<long long>(batch_id), options.provider.c_str(),
                     std::string(fetch_scope_token(options.scope)).c_str(),
                     fetch_product_classes_csv(options.product_classes).c_str(),
                     exchanges_csv.c_str(), marketstore::instrument_import_mode_token(options.mode),
                     options.timeout_seconds);
        if (options.scope.kind == FetchScopeKind::TradingDay) {
            std::fprintf(stderr, "info: fetch trade date | date=\"%s\"\n",
                         options.scope.trading_day.c_str());
        } else {
            std::fprintf(stderr,
                         "info: fetch scope latest | note=\"latest snapshot includes delisted "
                         "contracts; the trade date filter is deliberately omitted\"\n");
        }

        GmClient client(config.endpoint, config.token);
        const std::string sdk_version = client.sdk_version();
        client.connect();
        std::unordered_set<std::string> seen;
        for (const FetchProductClass product_class : options.product_classes) {
            const std::int64_t sec_type1 = fetch_product_class_sec_type1(product_class);
            std::vector<ProviderRow> static_rows;
            std::vector<ProviderRow> daily_rows;
            ProviderFailure failure;
            if (!client.fetch_static(sec_type1, exchanges_csv, static_rows, failure)) {
                return fail_batch(*store, batch_id, config, failure);
            }
            if (!client.fetch_daily(sec_type1, exchanges_csv, options.scope, daily_rows, failure)) {
                return fail_batch(*store, batch_id, config, failure);
            }
            counts.static_rows += static_cast<std::int64_t>(static_rows.size());
            counts.daily_rows += static_cast<std::int64_t>(daily_rows.size());
            std::int64_t multiplier_rows = 0;
            std::int64_t margin_ratio_rows = 0;
            std::int64_t trade_date_mismatches = 0;
            for (const ProviderRow& row : daily_rows) {
                if (row.multiplier > 0) {
                    ++multiplier_rows;
                }
                if (row.margin_ratio > 0) {
                    ++margin_ratio_rows;
                }
                if (options.scope.kind == FetchScopeKind::TradingDay && !row.trade_date.empty() &&
                    std::string_view(row.trade_date).substr(0, 10) != options.scope.trading_day) {
                    ++trade_date_mismatches;
                }
            }
            std::fprintf(stderr,
                         "info: provider rows fetched | product_class=\"%s\" sec_type1=%lld "
                         "static_rows=%zu daily_rows=%zu multiplier_rows=%lld "
                         "margin_ratio_rows=%lld\n",
                         std::string(fetch_product_class_token(product_class)).c_str(),
                         static_cast<long long>(sec_type1), static_rows.size(), daily_rows.size(),
                         static_cast<long long>(multiplier_rows),
                         static_cast<long long>(margin_ratio_rows));
            if (trade_date_mismatches > 0) {
                // 指定交易日范围里返回了别的交易日快照 = 提供商口径异常：只告警不失败
                // （数据仍按该日集合暂存，是否 discard 交人工判断）。
                std::fprintf(stderr,
                             "warn: provider trade date mismatch | product_class=\"%s\" "
                             "expected=\"%s\" rows=%lld\n",
                             std::string(fetch_product_class_token(product_class)).c_str(),
                             options.scope.trading_day.c_str(),
                             static_cast<long long>(trade_date_mismatches));
            }

            std::vector<ProviderRow> merged;
            if (!merge_provider_rows(static_rows, daily_rows, merged, failure)) {
                return fail_batch(*store, batch_id, config, failure);
            }
            counts.merged_rows += static_cast<std::int64_t>(merged.size());
            if (!build_staged_records(merged, options, seen, records, counts, failure)) {
                return fail_batch(*store, batch_id, config, failure);
            }
        }
        counts.staged_rows = static_cast<std::int64_t>(records.size());
        store->replace_staging_rows(batch_id, records);
        // 跳过统计与 status=ready 同一条 UPDATE 落库（#857）：批次一可读，统计就在行上。
        store->mark_ready(batch_id, marketstore::instrument_import_skipped_text(counts.skipped));
        const std::int64_t staged = store->count_staging_rows(batch_id);
        if (staged != counts.staged_rows) {
            throw std::runtime_error(
                std::format("staging row count mismatch | batch_id={} expected={} actual={}",
                            batch_id, counts.staged_rows, staged));
        }
        if (staged == 0) {
            std::fprintf(stderr,
                         "warn: provider returned no rows | batch_id=%lld advice=\"check the "
                         "product class / exchange / scope; an empty result is a valid provider "
                         "answer and does not retry\"\n",
                         static_cast<long long>(batch_id));
        }

        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - started)
                                    .count();
        nlohmann::json output = nlohmann::json::object();
        output["batch_id"] = batch_id;
        output["provider"] = options.provider;
        output["status"] = std::string(marketstore::kImportBatchStatusReady);
        output["mode"] = std::string(marketstore::instrument_import_mode_token(options.mode));
        output["scope"] = scope_json(options.scope);
        output["product_classes"] = product_class_array(options.product_classes);
        output["exchanges"] = string_array(options.exchanges);
        output["sdk_version"] = sdk_version;
        output["staged_rows"] = counts.staged_rows;
        output["provider_rows"] = nlohmann::json{{"static", counts.static_rows},
                                                 {"daily", counts.daily_rows},
                                                 {"merged", counts.merged_rows}};
        // 无跳过时**省略该键**（不写 `{}`）：与契约 rest §2.12.3 的 `batch.skipped` 省略规则
        // 同源，消费方（dzweb 成功路径）据此把「没有跳过」与「跳过统计为空对象」区分开。
        const nlohmann::json skipped_json =
            marketstore::instrument_import_skipped_json(counts.skipped);
        if (!skipped_json.empty()) {
            output["skipped"] = skipped_json;
        }
        output["elapsed_ms"] = elapsed_ms;
        std::printf("%s\n", output.dump().c_str());
        std::fflush(stdout);
        watchdog.stop();
        std::fprintf(stderr,
                     "info: fetch completed | batch_id=%lld status=\"%s\" staged_rows=%lld "
                     "static_rows=%lld daily_rows=%lld elapsed_ms=%lld\n",
                     static_cast<long long>(batch_id),
                     std::string(marketstore::kImportBatchStatusReady).c_str(),
                     static_cast<long long>(counts.staged_rows),
                     static_cast<long long>(counts.static_rows),
                     static_cast<long long>(counts.daily_rows), static_cast<long long>(elapsed_ms));
        return kExitOk;
    } catch (const std::exception& error) {
        ProviderFailure failure;
        failure.failure_class = ImportBatchFailure::InternalError;
        failure.message = error.what();
        const int code = fail_batch(*store, batch_id, config, failure);
        watchdog.stop();
        return code;
    }
}

}  // namespace dztrader::dp::gm
