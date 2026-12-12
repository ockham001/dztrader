/**
 * @file commit_command.cpp
 * @brief `dzdp_gm commit` 的实现（#820；契约 rest §2.12.4）
 */
#include "commit_command.h"

#include <chrono>
#include <format>
#include <optional>
#include <utility>

#include <dztrader/core/path.h>
#include <dztrader/marketstore/import_batch_state.h>
#include <dztrader/marketstore/import_summary_json.h>
#include <dztrader/marketstore/instrument_import.h>
#include <dztrader/marketstore/market_version.h>
#include <dztrader/marketstore/market_write_connection.h>

#include "batch_options.h"
#include "provider_error.h"
#include "provider_identity.h"
#include "staging_store.h"

namespace dztrader::dp::gm {
namespace {

using marketstore::ImportBatchFailure;
using marketstore::InstrumentImportMode;
using marketstore::InstrumentImportSummary;
using marketstore::MarketWriteConnection;

/// 提交事务明确回滚时写进 `failure_json` 的分类（契约 rest §2.12.3 固定词表）
nlohmann::json commit_failure_json(ImportBatchFailure failure, std::string_view message) {
    nlohmann::json json = nlohmann::json::object();
    json["code"] = marketstore::import_batch_failure_token(failure);
    json["message"] = std::string(message);
    return json;
}

/// `committed` 批次的幂等回放：不二次改动、不要求版本令牌（契约 rest §2.12.4）。
CommandResult committed_replay(const ImportBatchRow& batch) {
    nlohmann::json output = nlohmann::json::object();
    output["batch_id"] = batch.batch_id;
    output["status"] = std::string(marketstore::kImportBatchStatusCommitted);
    nlohmann::json summary = nullptr;
    if (!batch.summary_json.empty()) {
        try {
            summary = nlohmann::json::parse(batch.summary_json);
        } catch (const nlohmann::json::exception&) {
            summary = nullptr;  // 批次已提交但 summary 文本损坏：如实回 null，不伪造计数
        }
    }
    output["summary"] = std::move(summary);
    output["committed_at"] =
        batch.committed_at.empty() ? nlohmann::json(nullptr) : nlohmann::json(batch.committed_at);
    output["idempotent"] = true;
    return ok_result(std::move(output));
}

/// 非 `ready` / 非 `committed` 的状态归类（契约 rest §2.12.4 错误表）。
CommandResult state_error(std::string_view status) {
    if (status == marketstore::kImportBatchStatusFetching ||
        status == marketstore::kImportBatchStatusCommitting) {
        return error_result(kExitBatchBusy,
                            std::format("batch is being processed | status=\"{}\"", status));
    }
    return error_result(kExitInvalidBatchState,
                        std::format("invalid batch state | status=\"{}\"", status));
}

/// 竞态下重新读批次状态：状态仍是可提交 / 已提交 / 忙 / 非法时给出对应结果。
CommandResult resolve_after_lost_race(StagingStore& store, std::int64_t batch_id) {
    std::optional<ImportBatchRow> current;
    try {
        current = store.load_batch(batch_id);
    } catch (const std::exception& e) {
        return error_result(kExitStaging, std::format("staging error | error=\"{}\"", e.what()));
    }
    if (!current.has_value()) {
        return error_result(kExitBatchNotFound,
                            std::format("batch not found | batch_id={}", batch_id));
    }
    if (current->status == marketstore::kImportBatchStatusCommitted) {
        return committed_replay(*current);
    }
    return state_error(current->status);
}

}  // namespace

CommandResult run_commit(const CommitRequest& request) {
    const auto started = std::chrono::steady_clock::now();

    // ---- 1. 平台库 + 批次头（不创建库：commit 不能凭空造出空暂存库）----
    std::optional<StagingStore> store;
    try {
        store = StagingStore::open_existing(request.platform_db_path);
    } catch (const std::exception& e) {
        return error_result(kExitStaging,
                            std::format("staging unavailable | error=\"{}\"", e.what()));
    }
    if (!store.has_value()) {
        return error_result(kExitStaging,
                            std::format("staging unavailable | reason=not_found path=\"{}\"",
                                        request.platform_db_path.string()));
    }
    std::optional<ImportBatchRow> batch;
    try {
        batch = store->load_batch(request.batch_id);
    } catch (const std::exception& e) {
        return error_result(kExitStaging, std::format("staging error | error=\"{}\"", e.what()));
    }
    if (!batch.has_value()) {
        return error_result(kExitBatchNotFound,
                            std::format("batch not found | batch_id={}", request.batch_id));
    }
    if (batch->provider != kProviderIdGm) {
        return error_result(
            kExitInvalidBatchState,
            std::format("invalid batch state | batch_id={} reason=provider value=\"{}\"",
                        request.batch_id, batch->provider));
    }
    const std::optional<InstrumentImportMode> mode =
        marketstore::instrument_import_mode_from_token(batch->mode);
    if (!mode.has_value()) {
        return error_result(
            kExitInvalidBatchState,
            std::format("invalid batch state | batch_id={} reason=mode value=\"{}\"",
                        request.batch_id, batch->mode));
    }

    // ---- 2. 状态判定先于版本校验（契约 rest §2.12.4）----
    if (batch->status == marketstore::kImportBatchStatusCommitted) {
        return committed_replay(*batch);
    }
    if (batch->status != marketstore::kImportBatchStatusReady) {
        return state_error(batch->status);
    }
    // 应用必须带预览令牌（`--preview` 只预览）；`committed` 的幂等回放已在上面提前返回，
    // 因此这里缺令牌 = 用法错误（契约 rest §2.12.4：不允许无令牌盲改库）。
    if (!request.preview && request.market_version.empty()) {
        return error_result(
            kExitUsage,
            std::format("commit needs --preview (show stats) or --market-version (apply) | "
                        "batch_id={}",
                        request.batch_id));
    }

    // ---- 3. 行情库写连接（只打开既有库；busy_timeout = 写档）----
    MarketWriteConnection connection =
        MarketWriteConnection::open_existing(request.market_db_path, request.busy_timeout_ms);
    if (!connection.connected()) {
        return error_result(
            kExitStoreUnavailable,
            std::format("market db unavailable | reason={} sqlite_code={} path=\"{}\"",
                        market_db_reason_token(connection.status()), connection.sqlite_code(),
                        request.market_db_path.string()));
    }

    std::vector<marketstore::InstrumentRecord> rows;
    try {
        rows = marketstore::load_import_staging_rows(store->handle(), request.batch_id);
    } catch (const std::exception& e) {
        return error_result(kExitStaging, std::format("staging error | error=\"{}\"", e.what()));
    }
    const std::int32_t import_date_days = request.import_date_days != 0
                                              ? request.import_date_days
                                              : marketstore::instrument_import_today_days();
    const std::string gateway = provider_gateway_for(kProviderIdGm);

    std::string market_version;
    try {
        market_version = marketstore::market_version_token(connection.database());
    } catch (const std::exception& e) {
        return error_result(
            kExitStoreUnavailable,
            std::format("market db unavailable | reason=busy error=\"{}\"", e.what()));
    }

    // ---- 4. 预览模式：只算统计 + 版本令牌，不写任何库 ----
    if (request.preview) {
        InstrumentImportSummary summary;
        try {
            summary = marketstore::plan_instrument_import(connection.database(), rows, *mode,
                                                          gateway, import_date_days);
        } catch (const std::exception& e) {
            return error_result(
                kExitStoreUnavailable,
                std::format("market db unavailable | reason=busy error=\"{}\"", e.what()));
        }
        nlohmann::json preview = marketstore::instrument_import_summary_json(summary);
        preview["market_version"] = std::move(market_version);
        preview["computed_at"] = utc_now_iso8601();
        preview["staged_rows"] = static_cast<std::int64_t>(rows.size());
        nlohmann::json output = nlohmann::json::object();
        output["batch_id"] = request.batch_id;
        output["status"] = std::string(marketstore::kImportBatchStatusReady);
        output["preview"] = std::move(preview);
        return ok_result(std::move(output));
    }

    // ---- 5. 版本比对：预览过期则不写库、要求重新预览 ----
    if (request.market_version != market_version) {
        return error_result(
            kExitPreviewStale,
            std::format("preview is stale, re-preview required | batch_id={}", request.batch_id));
    }

    // ---- 6. ready -> committing（并发下唯一赢家；输了重新归类）----
    bool transitioned = false;
    try {
        transitioned =
            store->transition_status(request.batch_id, marketstore::kImportBatchStatusReady,
                                     marketstore::kImportBatchStatusCommitting);
    } catch (const std::exception& e) {
        return error_result(kExitStaging, std::format("staging error | error=\"{}\"", e.what()));
    }
    if (!transitioned) {
        return resolve_after_lost_race(*store, request.batch_id);
    }

    // ---- 7. 单事务应用：失败 = 明确回滚（合约表一行未改）→ 批次回 ready、暂存保留 ----
    InstrumentImportSummary summary;
    try {
        summary = marketstore::apply_instrument_import(connection.database(), rows, *mode, gateway,
                                                       import_date_days);
    } catch (const std::exception& e) {
        const nlohmann::json failure =
            commit_failure_json(ImportBatchFailure::CommitRolledBack, e.what());
        bool restored = false;
        try {
            restored = store->mark_ready_with_failure(request.batch_id, failure);
        } catch (const std::exception&) {
            restored = false;
        }
        std::string message = std::format("commit rolled back | batch_id={} error=\"{}\"",
                                          request.batch_id, e.what());
        if (!restored) {
            message += " state_restore=\"failed, batch may stay committing until gc\"";
        }
        return error_result(kExitCommitRolledBack, std::move(message));
    }

    // ---- 8. 平台库单事务收尾：删暂存 + committed + summary。失败 = 结果未确认 ----
    const nlohmann::json summary_json = marketstore::instrument_import_summary_json(summary);
    std::int64_t released_rows = 0;
    try {
        released_rows = store->finalize_commit(request.batch_id, summary_json);
    } catch (const std::exception& e) {
        const nlohmann::json failure =
            commit_failure_json(ImportBatchFailure::CommitUnconfirmed, e.what());
        try {
            store->write_failure(request.batch_id, failure);
        } catch (const std::exception&) {
            // 连失败分类都写不进去时只剩 stderr：批次仍停 committing，gc 会再核对
        }
        return error_result(kExitCommitUnconfirmed,
                            std::format("commit result unconfirmed | batch_id={} error=\"{}\"",
                                        request.batch_id, e.what()));
    }

    std::string committed_at;
    try {
        const std::optional<ImportBatchRow> final_batch = store->load_batch(request.batch_id);
        if (final_batch.has_value()) {
            committed_at = final_batch->committed_at;
        }
    } catch (const std::exception&) {
        // 收尾已生效；读回 committed_at 失败不影响成功结论（只在输出里留空）
    }
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count();
    nlohmann::json output = nlohmann::json::object();
    output["batch_id"] = request.batch_id;
    output["status"] = std::string(marketstore::kImportBatchStatusCommitted);
    output["summary"] = summary_json;
    output["committed_at"] =
        committed_at.empty() ? nlohmann::json(nullptr) : nlohmann::json(committed_at);
    output["staged_rows"] = static_cast<std::int64_t>(rows.size());
    output["released_rows"] = released_rows;
    output["elapsed_ms"] = static_cast<std::int64_t>(elapsed_ms);
    return ok_result(std::move(output));
}

int run_commit_command(const std::vector<std::string_view>& args) {
    const CommitOptionsParseResult parsed = parse_commit_options(args);
    if (parsed.help) {
        std::fputs(commit_usage().c_str(), stderr);
        return kExitOk;
    }
    if (!parsed.options.has_value()) {
        std::fprintf(stderr, "error: %s | advice=\"run 'dzdp_gm commit --help'\"\n",
                     parsed.error.c_str());
        return kExitUsage;
    }
    const CommitOptions& options = *parsed.options;
    CommitRequest request;
    request.platform_db_path = dztrader::paths::platform_db();
    request.market_db_path = dztrader::paths::market_db();
    request.batch_id = options.batch_id;
    request.preview = options.preview;
    request.market_version = options.market_version;
    request.busy_timeout_ms = options.busy_timeout_ms;
    try {
        return print_command_result(run_commit(request));
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: commit failed | error=\"%s\"\n", e.what());
        return kExitInternal;
    }
}

}  // namespace dztrader::dp::gm
