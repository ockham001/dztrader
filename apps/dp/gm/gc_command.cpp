/**
 * @file gc_command.cpp
 * @brief `dzdp_gm gc` 的实现（#820）
 */
#include "gc_command.h"

#include <chrono>
#include <format>
#include <optional>
#include <utility>

#include <dztrader/core/path.h>
#include <dztrader/marketstore/import_batch_state.h>
#include <dztrader/marketstore/import_summary_json.h>
#include <dztrader/marketstore/instrument_import.h>
#include <dztrader/marketstore/market_write_connection.h>

#include "batch_options.h"
#include "provider_error.h"
#include "provider_identity.h"
#include "staging_store.h"

namespace dztrader::dp::gm {
namespace {

using marketstore::ImportBatchFailure;
using marketstore::InstrumentImportMode;
using marketstore::MarketWriteConnection;

/// 「现在往前 `seconds` 秒」的 UTC ISO8601 秒级文本（批次头时间列同一格式；
/// 时间列是 UTC ISO8601 文本 ⇒ 字典序即时间序）。
///
/// `+1000 ms` 是有意的：时间列只到秒，而候选判定是严格小于（`updated_at < cutoff`）——
/// 不加这一秒时 `--*-stale-seconds 0`（手工收敛崩溃残留的用法）会漏掉「与当前秒相同」的
/// 批次，等于该参数不生效。阈值本身是小时 / 天级，1 秒容差不改变语义。
std::string iso8601_seconds_before_now(std::int64_t seconds) {
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    const std::int64_t cutoff_ms = static_cast<std::int64_t>(now_ms) - seconds * 1000 + 1000;
    return marketstore::instrument_format_utc_iso8601(cutoff_ms);
}

nlohmann::json commit_failure_json(ImportBatchFailure failure, std::string_view message) {
    nlohmann::json json = nlohmann::json::object();
    json["code"] = marketstore::import_batch_failure_token(failure);
    json["message"] = std::string(message);
    return json;
}

nlohmann::json entry(std::int64_t batch_id,
                     std::string_view previous_status,
                     std::string_view new_status) {
    nlohmann::json json = nlohmann::json::object();
    json["batch_id"] = batch_id;
    json["previous_status"] = std::string(previous_status);
    json["new_status"] = std::string(new_status);
    return json;
}

/// `committing` 批次的核对清单（只在存在过期 committing 批次时才打开行情库）。
struct CommittingReconciler {
    CommittingReconciler(const GcRequest& request_in,
                         StagingStore& store_in,
                         nlohmann::json& reconciled_in,
                         nlohmann::json& errors_in)
        : request(request_in),
          store(store_in),
          reconciled(reconciled_in),
          errors(errors_in) {}

    const GcRequest& request;
    StagingStore& store;
    nlohmann::json& reconciled;
    nlohmann::json& errors;
    std::optional<MarketWriteConnection> market;
    bool market_attempted = false;

    [[nodiscard]] bool ensure_market() {
        if (market_attempted) {
            return market.has_value() && market->connected();
        }
        market_attempted = true;
        market =
            MarketWriteConnection::open_existing(request.market_db_path, request.busy_timeout_ms);
        return market.has_value() && market->connected();
    }

    void report_unconfirmed(const ImportBatchRow& batch, std::string_view message) {
        try {
            store.write_failure(
                batch.batch_id,
                commit_failure_json(ImportBatchFailure::CommitUnconfirmed, message));
        } catch (const std::exception& e) {
            errors.push_back(
                {{"batch_id", batch.batch_id},
                 {"error", std::format("write failure failed | error=\"{}\"", e.what())}});
        }
        nlohmann::json item =
            entry(batch.batch_id, batch.status, marketstore::kImportBatchStatusCommitting);
        item["reason"] = std::string(message);
        reconciled.push_back(std::move(item));
    }

    void reconcile(const ImportBatchRow& batch) {
        if (!ensure_market()) {
            report_unconfirmed(batch, "market db unavailable");
            return;
        }
        std::vector<marketstore::InstrumentRecord> rows;
        std::optional<InstrumentImportMode> mode;
        try {
            rows = marketstore::load_import_staging_rows(store.handle(), batch.batch_id);
            mode = marketstore::instrument_import_mode_from_token(batch.mode);
        } catch (const std::exception& e) {
            report_unconfirmed(batch, std::format("staging error: {}", e.what()));
            return;
        }
        if (!mode.has_value()) {
            report_unconfirmed(batch, "batch mode invalid");
            return;
        }
        const std::int32_t import_date_days = request.import_date_days != 0
                                                  ? request.import_date_days
                                                  : marketstore::instrument_import_today_days();
        const std::string gateway = provider_gateway_for(batch.provider);
        marketstore::InstrumentImportSummary summary;
        try {
            summary = marketstore::plan_instrument_import(market->database(), rows, *mode, gateway,
                                                          import_date_days);
        } catch (const std::exception& e) {
            report_unconfirmed(batch, std::format("reconcile plan failed: {}", e.what()));
            return;
        }
        // 重放不会产生 insert/fill ⇒ 上次提交事务已生效（apply 是单事务，全有或全无）
        if (summary.counts.insert == 0 && summary.counts.fill == 0) {
            try {
                const std::int64_t released_rows = store.finalize_commit(
                    batch.batch_id, marketstore::instrument_import_summary_json(summary));
                nlohmann::json item =
                    entry(batch.batch_id, batch.status, marketstore::kImportBatchStatusCommitted);
                item["released_rows"] = released_rows;
                reconciled.push_back(std::move(item));
            } catch (const std::exception& e) {
                report_unconfirmed(batch, std::format("finalize failed: {}", e.what()));
            }
            return;
        }
        try {
            const bool transitioned = store.mark_ready_clearing_failure(batch.batch_id);
            if (!transitioned) {
                report_unconfirmed(batch, "batch state changed during reconcile");
                return;
            }
            reconciled.push_back(
                entry(batch.batch_id, batch.status, marketstore::kImportBatchStatusReady));
        } catch (const std::exception& e) {
            report_unconfirmed(batch, std::format("state restore failed: {}", e.what()));
        }
    }
};

/// 过期 `fetching` / `ready`：标 abandoned + 删暂存（单事务）。
void abandon_expired(StagingStore& store,
                     const std::vector<ImportBatchRow>& batches,
                     nlohmann::json& recycled,
                     nlohmann::json& errors) {
    for (const ImportBatchRow& batch : batches) {
        try {
            const std::int64_t released_rows = store.abandon_batch(batch.batch_id);
            nlohmann::json item =
                entry(batch.batch_id, batch.status, marketstore::kImportBatchStatusAbandoned);
            item["released_rows"] = released_rows;
            recycled.push_back(std::move(item));
        } catch (const std::exception& e) {
            errors.push_back({{"batch_id", batch.batch_id},
                              {"action", "abandon"},
                              {"error", std::format("abandon failed: {}", e.what())}});
        }
    }
}

}  // namespace

CommandResult run_gc(const GcRequest& request) {
    std::optional<StagingStore> store;
    try {
        store = StagingStore::open_existing(request.platform_db_path);
    } catch (const std::exception& e) {
        return error_result(kExitStaging,
                            std::format("staging unavailable | error=\"{}\"", e.what()));
    }
    if (!store.has_value()) {
        // 纯命令行首次使用：暂存库还不存在 = 没有可回收的批次（不是错误）
        nlohmann::json output = nlohmann::json::object();
        output["scanned"] = 0;
        output["dry_run"] = request.dry_run;
        output["recycled"] = nlohmann::json::array();
        output["reconciled"] = nlohmann::json::array();
        return ok_result(std::move(output));
    }

    std::vector<ImportBatchRow> expired_fetching;
    std::vector<ImportBatchRow> expired_ready;
    std::vector<ImportBatchRow> expired_committing;
    try {
        expired_fetching = store->list_batches_updated_before(
            marketstore::kImportBatchStatusFetching,
            iso8601_seconds_before_now(request.fetching_stale_seconds));
        expired_ready = store->list_batches_updated_before(
            marketstore::kImportBatchStatusReady,
            iso8601_seconds_before_now(request.ready_stale_seconds));
        expired_committing = store->list_batches_updated_before(
            marketstore::kImportBatchStatusCommitting,
            iso8601_seconds_before_now(request.committing_stale_seconds));
    } catch (const std::exception& e) {
        return error_result(kExitStaging, std::format("staging error | error=\"{}\"", e.what()));
    }
    if (request.batch_id.has_value()) {
        const std::int64_t wanted = *request.batch_id;
        const auto keep_wanted = [wanted](std::vector<ImportBatchRow>& rows) {
            std::erase_if(rows,
                          [wanted](const ImportBatchRow& row) { return row.batch_id != wanted; });
        };
        keep_wanted(expired_fetching);
        keep_wanted(expired_ready);
        keep_wanted(expired_committing);
    }
    const std::int64_t scanned = static_cast<std::int64_t>(
        expired_fetching.size() + expired_ready.size() + expired_committing.size());

    nlohmann::json output = nlohmann::json::object();
    output["scanned"] = scanned;
    output["dry_run"] = request.dry_run;
    nlohmann::json recycled = nlohmann::json::array();
    nlohmann::json reconciled = nlohmann::json::array();
    nlohmann::json errors = nlohmann::json::array();

    if (request.dry_run) {
        for (const auto* batch_list : {&expired_fetching, &expired_ready}) {
            for (const ImportBatchRow& batch : *batch_list) {
                nlohmann::json item =
                    entry(batch.batch_id, batch.status, marketstore::kImportBatchStatusAbandoned);
                item["action"] = "abandon";
                recycled.push_back(std::move(item));
            }
        }
        for (const ImportBatchRow& batch : expired_committing) {
            nlohmann::json item =
                entry(batch.batch_id, batch.status, marketstore::kImportBatchStatusCommitting);
            item["action"] = "reconcile";
            reconciled.push_back(std::move(item));
        }
    } else {
        abandon_expired(*store, expired_fetching, recycled, errors);
        abandon_expired(*store, expired_ready, recycled, errors);
        if (!expired_committing.empty()) {
            CommittingReconciler reconciler{request, *store, reconciled, errors};
            for (const ImportBatchRow& batch : expired_committing) {
                reconciler.reconcile(batch);
            }
        }
    }

    output["recycled"] = std::move(recycled);
    output["reconciled"] = std::move(reconciled);
    if (!errors.empty()) {
        output["errors"] = std::move(errors);
        // 部分失败仍返回已处理的条目；退出码 11 = 暂存 / 本地错误（可重跑 gc）
        return CommandResult{kExitStaging, std::move(output), {}};
    }
    return ok_result(std::move(output));
}

void run_startup_gc() {
    try {
        GcRequest request;
        request.platform_db_path = dztrader::paths::platform_db();
        request.market_db_path = dztrader::paths::market_db();
        const CommandResult result = run_gc(request);
        if (result.exit_code != kExitOk) {
            std::fprintf(stderr, "warning: startup gc incomplete | code=%d\n", result.exit_code);
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "warning: startup gc failed | error=\"%s\"\n", e.what());
    }
}

int run_gc_command(const std::vector<std::string_view>& args) {
    const GcOptionsParseResult parsed = parse_gc_options(args);
    if (parsed.help) {
        std::fputs(gc_usage().c_str(), stderr);
        return kExitOk;
    }
    if (!parsed.options.has_value()) {
        std::fprintf(stderr, "error: %s | advice=\"run 'dzdp_gm gc --help'\"\n",
                     parsed.error.c_str());
        return kExitUsage;
    }
    const GcOptions& options = *parsed.options;
    GcRequest request;
    request.platform_db_path = dztrader::paths::platform_db();
    request.market_db_path = dztrader::paths::market_db();
    request.dry_run = options.dry_run;
    request.batch_id = options.batch_id;
    request.fetching_stale_seconds = options.fetching_stale_seconds;
    request.ready_stale_seconds = options.ready_stale_seconds;
    request.committing_stale_seconds = options.committing_stale_seconds;
    try {
        return print_command_result(run_gc(request));
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: gc failed | error=\"%s\"\n", e.what());
        return kExitInternal;
    }
}

}  // namespace dztrader::dp::gm
