/**
 * @file command_result.h
 * @brief `commit / discard / gc` 的统一结果形状与输出（#820）
 *
 * 命令层（{@link run_commit()} 等，可单测）返回 {@link CommandResult}：成功 / 失败分类
 * 走退出码（取值源 `libs/marketstore/include/dztrader/marketstore/import_cli_exit_codes.h`，
 * `provider_error.h` 的 `kExit*` 是别名），成功输出是**单行 JSON**（stdout），诊断一律
 * stderr——与 `fetch` 的输出纪律一致（#819 交接：`#821` 解析 stdout）。
 */
#ifndef DZTRADER_DP_GM_COMMAND_RESULT_H_
#define DZTRADER_DP_GM_COMMAND_RESULT_H_

#include <cstdio>
#include <format>
#include <string>
#include <string_view>
#include <utility>

#include <SQLiteCpp/Exception.h>
#include <nlohmann/json.hpp>

#include <dztrader/marketstore/import_batch_state.h>
#include <dztrader/marketstore/market_write_connection.h>

#include "provider_error.h"

namespace dztrader::dp::gm {

/// 一次子命令执行的结果。
struct CommandResult {
    int exit_code = 0;
    nlohmann::json output;  ///< 非 null -> 成功输出（stdout 单行 JSON）
    std::string error;      ///< 非空 -> stderr 诊断（`prose | k=v`，不含 "error: " 前缀）
};

/// 成功结果（`output` 为对象，stdout 单行 JSON）。
[[nodiscard]] inline CommandResult ok_result(nlohmann::json output) {
    CommandResult result;
    result.output = std::move(output);
    return result;
}

/// 失败结果（exit code + stderr 诊断）。
[[nodiscard]] inline CommandResult error_result(int exit_code, std::string error) {
    CommandResult result;
    result.exit_code = exit_code;
    result.error = std::move(error);
    return result;
}

/// 打印并返回退出码：有 output 打 stdout（单行 JSON），有 error 打 stderr。
[[nodiscard]] inline int print_command_result(const CommandResult& result) {
    if (!result.output.is_null()) {
        std::printf("%s\n", result.output.dump().c_str());
        std::fflush(stdout);
    }
    if (!result.error.empty()) {
        std::fprintf(stderr, "error: %s\n", result.error.c_str());
    }
    return result.exit_code;
}

/// 行情库打开失败的分类 → 契约 rest §2.11.4 的 reason 词表
/// （`not_found` / `schema_mismatch` / `open_failed` / `probe_failed`）。
[[nodiscard]] inline std::string_view market_db_reason_token(
    marketstore::MarketWriteConnection::Status status) noexcept {
    switch (status) {
        case marketstore::MarketWriteConnection::Status::Connected:
            return "connected";
        case marketstore::MarketWriteConnection::Status::NotFound:
            return "not_found";
        case marketstore::MarketWriteConnection::Status::OpenFailed:
            return "open_failed";
        case marketstore::MarketWriteConnection::Status::SchemaMismatch:
            return "schema_mismatch";
        case marketstore::MarketWriteConnection::Status::ProbeFailed:
            // 版本探测失败通常是等锁 / 坏库 / 非 SQLite 文件；契约 rest §2.11.4 的 reason
            // 词表只有 not_found / schema_mismatch / open_failed / busy，没有独立探测码
            return "busy";
    }
    return "open_failed";
}

/// commit 侧失败分类 → `failure_json`（契约 rest §2.12.3 固定词表；commit / gc 共用）。
[[nodiscard]] inline nlohmann::json commit_failure_json(marketstore::ImportBatchFailure failure,
                                                        std::string_view message) {
    nlohmann::json json = nlohmann::json::object();
    json["code"] = marketstore::import_batch_failure_token(failure);
    json["message"] = std::string(message);
    return json;
}

/// 非 `ready` / 非 `committed` 批次的错误归类（commit / discard 共用；契约 rest §2.12.4）：
/// `fetching` / `committing` = 正在处理中（409 batch_busy），其余 = 非法状态（400）。
[[nodiscard]] inline CommandResult batch_state_error(std::string_view status) {
    if (status == marketstore::kImportBatchStatusFetching ||
        status == marketstore::kImportBatchStatusCommitting) {
        return error_result(kExitBatchBusy,
                            std::format("batch is being processed | status=\"{}\"", status));
    }
    return error_result(kExitInvalidBatchState,
                        std::format("invalid batch state | status=\"{}\"", status));
}

/// SQLite 等锁 / 锁冲突异常判据（`SQLITE_BUSY` / `SQLITE_LOCKED`）。
///
/// 契约 rest §2.12.4 把「写库等锁超时」整体归 503 `store_unavailable`（reason=busy，
/// 确定失败：未写任何行）——所以 `apply_instrument_import()` 内部 `BEGIN IMMEDIATE` 的
/// 等锁超时也必须映射到 exit 16，而不是 commit_rolled_back。
[[nodiscard]] inline bool is_busy_lock_error(const std::exception& error) noexcept {
    const auto* sqlite_error = dynamic_cast<const SQLite::Exception*>(&error);
    if (sqlite_error == nullptr) {
        return false;
    }
    const int code = sqlite_error->getErrorCode() & 0xFF;
    return code == SQLITE_BUSY || code == SQLITE_LOCKED;
}

}  // namespace dztrader::dp::gm

#endif  // DZTRADER_DP_GM_COMMAND_RESULT_H_
