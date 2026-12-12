/**
 * @file discard_command.cpp
 * @brief `dzdp_gm discard` 的实现（#820；契约 rest §2.12.5）
 */
#include "discard_command.h"

#include <cstdio>
#include <format>
#include <optional>
#include <utility>

#include <dztrader/core/path.h>
#include <dztrader/marketstore/import_batch_state.h>

#include "batch_options.h"
#include "provider_error.h"
#include "provider_identity.h"
#include "staging_store.h"

namespace dztrader::dp::gm {
namespace {

CommandResult state_error(std::string_view status) {
    if (status == marketstore::kImportBatchStatusFetching ||
        status == marketstore::kImportBatchStatusCommitting) {
        return error_result(kExitBatchBusy,
                            std::format("batch is being processed | status=\"{}\"", status));
    }
    return error_result(kExitInvalidBatchState,
                        std::format("invalid batch state | status=\"{}\"", status));
}

}  // namespace

CommandResult run_discard(const DiscardRequest& request) {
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

    const std::string initial_status = batch->status;
    if (initial_status != marketstore::kImportBatchStatusReady &&
        initial_status != marketstore::kImportBatchStatusFailed &&
        initial_status != marketstore::kImportBatchStatusDiscarded &&
        initial_status != marketstore::kImportBatchStatusAbandoned) {
        return state_error(initial_status);
    }
    const bool idempotent = initial_status == marketstore::kImportBatchStatusDiscarded ||
                            initial_status == marketstore::kImportBatchStatusAbandoned;

    std::int64_t discarded_rows = 0;
    try {
        discarded_rows = store->discard_batch(request.batch_id);
    } catch (const std::exception& e) {
        // 单事务已回滚：暂存是否清干净未知（契约 rest §2.12.5 的 discard_failed 语义）
        return error_result(kExitDiscardUnconfirmed,
                            std::format("discard result unconfirmed | batch_id={} error=\"{}\"",
                                        request.batch_id, e.what()));
    }
    std::string final_status = initial_status;
    try {
        const std::optional<ImportBatchRow> final_batch = store->load_batch(request.batch_id);
        if (final_batch.has_value()) {
            final_status = final_batch->status;
        }
    } catch (const std::exception&) {
        // 清理已生效；读回状态失败时按初始状态如实输出
    }
    nlohmann::json output = nlohmann::json::object();
    output["batch_id"] = request.batch_id;
    output["status"] = final_status;
    output["discarded_rows"] = discarded_rows;
    output["idempotent"] = idempotent;
    return ok_result(std::move(output));
}

int run_discard_command(const std::vector<std::string_view>& args) {
    const DiscardOptionsParseResult parsed = parse_discard_options(args);
    if (parsed.help) {
        std::fputs(discard_usage().c_str(), stderr);
        return kExitOk;
    }
    if (!parsed.options.has_value()) {
        std::fprintf(stderr, "error: %s | advice=\"run 'dzdp_gm discard --help'\"\n",
                     parsed.error.c_str());
        return kExitUsage;
    }
    DiscardRequest request;
    request.platform_db_path = dztrader::paths::platform_db();
    request.batch_id = parsed.options->batch_id;
    try {
        return print_command_result(run_discard(request));
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: discard failed | error=\"%s\"\n", e.what());
        return kExitInternal;
    }
}

}  // namespace dztrader::dp::gm
