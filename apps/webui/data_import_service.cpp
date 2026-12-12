/**
 * @file data_import_service.cpp
 * @brief 第三方导入 REST 领域服务实现（《帧契约：rest》§2.12；#821）
 */
#include "data_import_service.h"

#include "data_import_store.h"
#include "td_read_db.h"

#include <spdlog/spdlog.h>

#include <SQLiteCpp/Database.h>
#include <SQLiteCpp/Exception.h>
#include <SQLiteCpp/Statement.h>
#include <sqlite3.h>

#ifndef _WIN32
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <dztrader/core/exchange.h>
#include <dztrader/marketstore/import_batch_state.h>
#include <dztrader/marketstore/import_cli_exit_codes.h>
#include <dztrader/marketstore/import_summary_json.h>
#include <dztrader/marketstore/instrument_import.h>
#include <dztrader/marketstore/instruments.h>
#include <dztrader/marketstore/market_db.h>
#include <dztrader/marketstore/market_version.h>
#include <dztrader/platform/data_provider_config.h>

namespace dztrader::webui {

namespace {

using marketstore::ImportBatchFailure;
using marketstore::InstrumentImportMode;

// ------------------------------------------------------------------
// 契约 §2.12.2 的取值 token（提供商目录与请求校验共用这一份）
// ------------------------------------------------------------------

/// 范围种类（契约 §2.12.2：必须显式二选一，不得共用一个默认参数）。
constexpr std::string_view kScopeLatest = "latest";
constexpr std::string_view kScopeTradingDay = "trading_day";
/// v1 唯一提供商（与 `libs/platform` 的 `kDataProviderIdGm` / CLI 的 `kProviderIdGm` 同值；
/// 提供商目录是 REST 投影，拒绝在 webui 侧再链 CLI 头文件）。
constexpr std::string_view kProviderGm = "gm";

// ------------------------------------------------------------------
// 小工具：时间 / CSV / JSON / 日期 / 整数
// ------------------------------------------------------------------

/// UTC ISO8601 秒级（`preview.computed_at` 的形状；格式化复用 `marketstore` 的唯一实现）。
[[nodiscard]] std::string utc_now_iso8601() {
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    return marketstore::instrument_format_utc_iso8601(static_cast<std::int64_t>(now_ms));
}

[[nodiscard]] std::string join_csv(const std::vector<std::string>& values) {
    std::string result;
    for (const std::string& value : values) {
        if (!result.empty()) {
            result.push_back(',');
        }
        result.append(value);
    }
    return result;
}

[[nodiscard]] bool contains(const std::vector<std::string>& values, std::string_view needle) {
    return std::find(values.begin(), values.end(), needle) != values.end();
}

[[nodiscard]] bool json_string(const nlohmann::json& object, const char* key, std::string& out) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) {
        return false;
    }
    out = it->get<std::string>();
    return true;
}

/// 非空字符串数组（缺键 / 类型错 / 空数组都返回 false——空数组属「请求体非法」，
/// 契约 §2.12.2 明确归 400 无 code）。
[[nodiscard]] bool json_string_array(const nlohmann::json& object,
                                     const char* key,
                                     std::vector<std::string>& out) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_array() || it->empty()) {
        return false;
    }
    std::vector<std::string> values;
    values.reserve(it->size());
    for (const nlohmann::json& element : *it) {
        if (!element.is_string()) {
            return false;
        }
        values.push_back(element.get<std::string>());
    }
    out = std::move(values);
    return true;
}

[[nodiscard]] bool is_digits(std::string_view text) {
    if (text.empty()) {
        return false;
    }
    for (const char character : text) {
        if (character < '0' || character > '9') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] int decimal_value(std::string_view text) {
    int value = 0;
    for (const char character : text) {
        value = value * 10 + static_cast<int>(character - '0');
    }
    return value;
}

/// `YYYY-MM-DD` 且是真实日历日（契约 §2.12.2：date 格式非法 / 形状不符 → 400
/// invalid_import_request；「日期越出账号授权范围」是另一回事，由取数子进程识别并把批次
/// 置 failed 的 scope_exceeded，不在 REST 层拒绝）。
[[nodiscard]] bool valid_trading_day(std::string_view text) {
    if (text.size() != 10 || text[4] != '-' || text[7] != '-') {
        return false;
    }
    const std::string_view year_text = text.substr(0, 4);
    const std::string_view month_text = text.substr(5, 2);
    const std::string_view day_text = text.substr(8, 2);
    if (!is_digits(year_text) || !is_digits(month_text) || !is_digits(day_text)) {
        return false;
    }
    const int year = decimal_value(year_text);
    const int month = decimal_value(month_text);
    const int day = decimal_value(day_text);
    if (year < 1970 || year > 9999 || month < 1 || month > 12) {
        return false;
    }
    static constexpr int kDaysPerMonth[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int max_day = kDaysPerMonth[month - 1];
    const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    if (month == 2 && leap) {
        max_day = 29;
    }
    return day >= 1 && day <= max_day;
}

/// 严格正整数字符串（批次号 / limit）；非法返回 `nullopt`。
[[nodiscard]] std::optional<std::int64_t> parse_positive_integer(std::string_view text) {
    if (text.empty() || text.size() > 18 || !is_digits(text)) {
        return std::nullopt;
    }
    const std::int64_t value = std::stoll(std::string(text));
    if (value <= 0) {
        return std::nullopt;
    }
    return value;
}

[[nodiscard]] std::optional<std::int64_t> parse_batch_id(std::string_view text) {
    return parse_positive_integer(text);
}

/// 解析 CLI 成功时的 stdout（单行 JSON；#819/#820 的输出纪律）。
///
/// 只认对象；整段解析失败时退一步取首行（防御未来多行诊断混进 stdout 的形态）。
[[nodiscard]] std::optional<nlohmann::json> parse_command_output(
    const ImportCommandOutcome& outcome) {
    if (outcome.stdout_data.empty() || outcome.stdout_truncated) {
        return std::nullopt;
    }
    nlohmann::json parsed = nlohmann::json::parse(outcome.stdout_data.begin(),
                                                  outcome.stdout_data.end(), nullptr, false);
    if (parsed.is_discarded()) {
        const std::size_t line_end = outcome.stdout_data.find('\n');
        if (line_end == std::string::npos) {
            return std::nullopt;
        }
        parsed = nlohmann::json::parse(
            outcome.stdout_data.begin(),
            outcome.stdout_data.begin() + static_cast<std::ptrdiff_t>(line_end), nullptr, false);
    }
    if (parsed.is_discarded() || !parsed.is_object()) {
        return std::nullopt;
    }
    return parsed;
}

/// 从子进程 stderr 的 `reason=<token>` 里取契约 §2.12 的 503 原因码（取不到用 fallback）。
///
/// 只在 CLI 已经做完分类、但退出码把若干原因合并成一个码时使用（exit 11 / 16）；原因码
/// 词表本身仍是 `td_read_db.h` 的 `kTdMarketReason*`（拒绝在两侧各写一份）。
[[nodiscard]] const char* reason_from_stderr(std::string_view stderr_data, const char* fallback) {
    static constexpr const char* kReasons[] = {kTdMarketReasonNotFound,
                                               kTdMarketReasonSchemaMismatch,
                                               kTdMarketReasonOpenFailed, kTdMarketReasonBusy};
    const std::size_t position = stderr_data.find("reason=");
    if (position == std::string_view::npos) {
        return fallback;
    }
    std::string_view value = stderr_data.substr(position + std::string_view("reason=").size());
    if (!value.empty() && value.front() == '"') {
        value.remove_prefix(1);
    }
    value = value.substr(0, value.find_first_of(" \n\t\""));
    for (const char* reason : kReasons) {
        if (value == reason) {
            return reason;
        }
    }
    return fallback;
}

/// 子进程可执行文件预检（契约 §2.12.2 的 502 `provider_spawn_failed` 要**同步**给出，
/// 不能把「二进制不存在」藏进 202 之后才暴露的批次失败里）。
[[nodiscard]] bool executable_ready(const std::filesystem::path& executable) {
    std::error_code error_code;
    if (executable.empty() || !std::filesystem::is_regular_file(executable, error_code)) {
        return false;
    }
#ifndef _WIN32
    return ::access(executable.c_str(), X_OK) == 0;
#else
    return true;
#endif
}

// ------------------------------------------------------------------
// 错误体 / 信封（形状即契约 §2.12 各节的错误表）
// ------------------------------------------------------------------

[[nodiscard]] ImportEndpointResult make_result(ImportEndpointStatus status, nlohmann::json body) {
    ImportEndpointResult result;
    result.status = status;
    result.body = std::move(body);
    return result;
}

[[nodiscard]] ImportEndpointResult bad_request_result() {
    return make_result(ImportEndpointStatus::BadRequest, nlohmann::json{{"error", "bad request"}});
}

[[nodiscard]] ImportEndpointResult invalid_import_request_result() {
    return make_result(
        ImportEndpointStatus::InvalidImportRequest,
        nlohmann::json{{"error", "invalid import request"}, {"code", "invalid_import_request"}});
}

[[nodiscard]] ImportEndpointResult batch_not_found_result() {
    return make_result(ImportEndpointStatus::NotFound,
                       nlohmann::json{{"error", "batch not found"}, {"code", "batch_not_found"}});
}

[[nodiscard]] ImportEndpointResult invalid_batch_state_result() {
    return make_result(
        ImportEndpointStatus::InvalidBatchState,
        nlohmann::json{{"error", "invalid batch state"}, {"code", "invalid_batch_state"}});
}

[[nodiscard]] ImportEndpointResult provider_not_configured_result() {
    return make_result(
        ImportEndpointStatus::ProviderNotConfigured,
        nlohmann::json{{"error", "provider not configured"}, {"code", "provider_not_configured"}});
}

[[nodiscard]] ImportEndpointResult provider_spawn_failed_result() {
    return make_result(ImportEndpointStatus::ProviderSpawnFailed,
                       nlohmann::json{{"error", "provider process failed to start"},
                                      {"code", "provider_spawn_failed"}});
}

[[nodiscard]] ImportEndpointResult preview_stale_result() {
    return make_result(ImportEndpointStatus::PreviewStale,
                       nlohmann::json{{"error", "preview is stale, re-preview required"},
                                      {"code", "preview_stale"}});
}

[[nodiscard]] ImportEndpointResult commit_rolled_back_result() {
    return make_result(
        ImportEndpointStatus::CommitRolledBack,
        nlohmann::json{{"error", "commit rolled back"}, {"code", "commit_rolled_back"}});
}

/// 结果未确认。`no_exit_code == true` 用 500（非超时的不可判形态，如子进程无退出码），
/// 否则用 504（超时 / 异常退出 / 退出码不可判）——契约 §2.12.4 同一表格的两行。
[[nodiscard]] ImportEndpointResult commit_unconfirmed_result(bool no_exit_code) {
    return make_result(
        no_exit_code ? ImportEndpointStatus::CommitUnconfirmedNoExit
                     : ImportEndpointStatus::CommitUnconfirmed,
        nlohmann::json{{"error", "commit result unconfirmed"}, {"code", "commit_unconfirmed"}});
}

[[nodiscard]] ImportEndpointResult discard_failed_result() {
    return make_result(
        ImportEndpointStatus::DiscardFailed,
        nlohmann::json{{"error", "discard result unconfirmed"}, {"code", "discard_failed"}});
}

[[nodiscard]] ImportEndpointResult staging_unavailable_result(const char* reason) {
    return make_result(ImportEndpointStatus::StagingUnavailable,
                       nlohmann::json{{"error", "staging unavailable"},
                                      {"code", "staging_unavailable"},
                                      {"reason", reason == nullptr ? "open_failed" : reason}});
}

[[nodiscard]] ImportEndpointResult staging_unavailable_result(ImportStoreStatus status) {
    return staging_unavailable_result(import_store_reason(status));
}

[[nodiscard]] ImportEndpointResult store_unavailable_result(const char* reason) {
    return make_result(
        ImportEndpointStatus::StoreUnavailable,
        nlohmann::json{{"error", "market db unavailable"},
                       {"code", "store_unavailable"},
                       {"reason", reason == nullptr ? kTdMarketReasonOpenFailed : reason}});
}

[[nodiscard]] ImportEndpointResult batch_busy_result(std::string_view status) {
    return make_result(ImportEndpointStatus::BatchBusy,
                       nlohmann::json{{"error", "batch is being processed"},
                                      {"code", "batch_busy"},
                                      {"status", std::string(status)},
                                      {"poll_after_ms", 1000}});
}

[[nodiscard]] ImportEndpointResult internal_error_result() {
    return make_result(ImportEndpointStatus::InternalError,
                       nlohmann::json{{"error", "import failed"}});
}

// ------------------------------------------------------------------
// 批次行 → 响应 JSON
// ------------------------------------------------------------------

[[nodiscard]] nlohmann::json parse_json_or_null(const std::string& text) {
    if (text.empty()) {
        return nullptr;
    }
    nlohmann::json parsed = nlohmann::json::parse(text.begin(), text.end(), nullptr, false);
    if (parsed.is_discarded()) {
        return nullptr;
    }
    return parsed;
}

/// 契约 §2.12.3 的 `batch` 对象（`summary` / `failure` 在无值时为 null）。
[[nodiscard]] nlohmann::json batch_body_json(const ImportBatchRow& batch) {
    nlohmann::json request = parse_json_or_null(batch.request_json);
    if (!request.is_object()) {
        request = nlohmann::json::object();
    }
    return nlohmann::json{
        {"batch_id", batch.batch_id},
        {"provider", batch.provider},
        {"status", batch.status},
        {"mode", batch.mode},
        {"request", std::move(request)},
        {"created_at", batch.created_at},
        {"updated_at", batch.updated_at},
        {"summary", parse_json_or_null(batch.summary_json)},
        {"failure", parse_json_or_null(batch.failure_json)},
    };
}

/// 契约 §2.12.3 的列表项（只含列表需要的六字段，不带 request / preview）。
[[nodiscard]] nlohmann::json list_item_json(const ImportBatchRow& batch) {
    return nlohmann::json{{"batch_id", batch.batch_id},     {"provider", batch.provider},
                          {"status", batch.status},         {"mode", batch.mode},
                          {"created_at", batch.created_at}, {"updated_at", batch.updated_at}};
}

/// committed 批次的成功响应（`get_batch` 详情与提交幂等回放共用同一形状）。
[[nodiscard]] ImportEndpointResult committed_result(const ImportBatchRow& batch) {
    nlohmann::json body = nlohmann::json::object();
    body["batch_id"] = batch.batch_id;
    body["status"] = std::string(marketstore::kImportBatchStatusCommitted);
    body["summary"] = parse_json_or_null(batch.summary_json);
    body["committed_at"] =
        batch.committed_at.empty() ? nlohmann::json(nullptr) : nlohmann::json(batch.committed_at);
    return make_result(ImportEndpointStatus::Ok, std::move(body));
}

// ------------------------------------------------------------------
// 提供商目录（契约 §2.12.1 的投影；v1 只有 gm）
// ------------------------------------------------------------------

/// 国内期货所清单：从 `libs/core` 的交易所注册表派生（唯一真相源；本文件不写第二份 id 列表）。
[[nodiscard]] std::vector<std::string> domestic_futures_exchanges() {
    std::vector<std::string> exchanges;
    for (const dztrader::ExchangeInfo& info : dztrader::exchange_registry()) {
        if (info.is_cn_futures) {
            exchanges.emplace_back(info.id);
        }
    }
    return exchanges;
}

// ------------------------------------------------------------------
// 创建批次请求的解析 / 校验（契约 §2.12.2）
// ------------------------------------------------------------------

struct ImportBatchRequest {
    std::string provider;
    std::vector<std::string> product_classes;
    std::vector<std::string> exchanges;
    std::string scope_kind;
    std::string scope_date;  ///< 仅 `trading_day` 非空
    std::string mode_token;
    nlohmann::json request_json;  ///< `batch.request` 原样回显（契约 §2.12.3）
};

struct BatchRequestParse {
    ImportEndpointStatus status = ImportEndpointStatus::BadRequest;
    std::optional<ImportBatchRequest> request;
};

/// 解析 + 校验创建请求。**形状错误**（非法 JSON / 字段类型错 / 缺字段 / 数组为空）→ 400
/// 无 code；**取值不在允许集**（provider / 品类 / 交易所 / mode / scope）→ 400
/// `invalid_import_request`。两档的分界就是契约 §2.12.2 的两行 400。
[[nodiscard]] BatchRequestParse parse_batch_request(std::string_view body) {
    BatchRequestParse result;
    const nlohmann::json parsed = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        result.status = ImportEndpointStatus::BadRequest;
        return result;
    }
    ImportBatchRequest request;
    if (!json_string(parsed, "provider", request.provider) || request.provider.empty() ||
        !json_string_array(parsed, "product_classes", request.product_classes) ||
        !json_string_array(parsed, "exchanges", request.exchanges) ||
        !json_string(parsed, "mode", request.mode_token)) {
        result.status = ImportEndpointStatus::BadRequest;
        return result;
    }
    const auto scope = parsed.find("scope");
    if (scope == parsed.end() || !scope->is_object() ||
        !json_string(*scope, "kind", request.scope_kind)) {
        result.status = ImportEndpointStatus::BadRequest;
        return result;
    }
    // ---- 取值域（不在允许集 → invalid_import_request）----
    const ImportProvider* provider = find_import_provider(request.provider);
    if (provider == nullptr) {
        result.status = ImportEndpointStatus::InvalidImportRequest;
        return result;
    }
    for (const std::string& product_class : request.product_classes) {
        if (!contains(provider->product_classes, product_class)) {
            result.status = ImportEndpointStatus::InvalidImportRequest;
            return result;
        }
    }
    for (const std::string& exchange : request.exchanges) {
        if (!contains(provider->exchanges, exchange)) {
            result.status = ImportEndpointStatus::InvalidImportRequest;
            return result;
        }
    }
    if (!contains(provider->modes, request.mode_token)) {
        result.status = ImportEndpointStatus::InvalidImportRequest;
        return result;
    }
    nlohmann::json scope_json = nlohmann::json::object();
    if (request.scope_kind == kScopeLatest) {
        // 最新截面**不含** date 键（形状不符 = 非法请求；两个范围不得共用参数）。
        if (scope->contains("date")) {
            result.status = ImportEndpointStatus::InvalidImportRequest;
            return result;
        }
    } else if (request.scope_kind == kScopeTradingDay) {
        std::string date;
        if (!json_string(*scope, "date", date) || !valid_trading_day(date)) {
            result.status = ImportEndpointStatus::InvalidImportRequest;
            return result;
        }
        request.scope_date = date;
        scope_json["date"] = date;
    } else {
        result.status = ImportEndpointStatus::InvalidImportRequest;
        return result;
    }
    scope_json["kind"] = request.scope_kind;
    request.request_json = nlohmann::json{
        {"product_classes", request.product_classes},
        {"exchanges", request.exchanges},
        {"scope", std::move(scope_json)},
    };
    result.status = ImportEndpointStatus::Ok;
    result.request = std::move(request);
    return result;
}

/// 提交请求体：`{"market_version":"…"}`（契约 §2.12.4：缺失 / 非法 = 400 无 code）。
[[nodiscard]] std::optional<std::string> parse_market_version(std::string_view body) {
    const nlohmann::json parsed = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        return std::nullopt;
    }
    const auto it = parsed.find("market_version");
    if (it == parsed.end() || !it->is_string()) {
        return std::nullopt;
    }
    std::string version = it->get<std::string>();
    if (version.empty()) {
        return std::nullopt;
    }
    return version;
}

// ------------------------------------------------------------------
// 行情库只读连接 / 预览 / 库版本令牌（复用 libs/marketstore 的唯一实现）
// ------------------------------------------------------------------

struct MarketDbHandle {
    std::unique_ptr<SQLite::Database> db;  ///< nullptr = 不可用
    const char* reason = nullptr;          ///< 不可用原因码（`kTdMarketReason*`）
    std::string error;
};

/// SQLite 异常 → 行情库不可用原因码（读路径的共用映射在 `td_read_db.cpp`，不另写一份）。
[[nodiscard]] const char* classify_market_exception(const std::exception& error) {
    const auto* sqlite_error = dynamic_cast<const SQLite::Exception*>(&error);
    if (sqlite_error == nullptr) {
        return kTdMarketReasonOpenFailed;
    }
    const char* reason = td_market_db_reason(sqlite_error->getErrorCode());
    return reason != nullptr ? reason : kTdMarketReasonOpenFailed;
}

/// 只读打开行情库并校验 schema 版本（预览与提交前的版本比对共用；不建库、不切 journal）。
[[nodiscard]] MarketDbHandle open_market_db(const std::string& path) {
    MarketDbHandle handle;
    std::error_code error_code;
    if (path.empty() || !std::filesystem::exists(std::filesystem::path(path), error_code)) {
        handle.reason = kTdMarketReasonNotFound;
        handle.error = "market db not found";
        return handle;
    }
    try {
        handle.db = std::make_unique<SQLite::Database>(path, SQLite::OPEN_READONLY);
        SQLite::Statement version_query(*handle.db, "PRAGMA user_version;");
        if (!version_query.executeStep()) {
            handle.db.reset();
            handle.reason = kTdMarketReasonOpenFailed;
            handle.error = "market schema version probe returned no row";
            return handle;
        }
        if (version_query.getColumn(0).getInt() != marketstore::kMarketSchemaVersion) {
            handle.db.reset();
            handle.reason = kTdMarketReasonSchemaMismatch;
            handle.error = "market schema version mismatch";
            return handle;
        }
    } catch (const std::exception& error) {
        handle.db.reset();
        handle.reason = classify_market_exception(error);
        handle.error = error.what();
    }
    return handle;
}

struct PreviewBuild {
    ImportEndpointStatus status = ImportEndpointStatus::Ok;
    nlohmann::json preview;
    const char* reason = nullptr;
    std::string error;
};

/// 预览：暂存行 + 当前合约表 → 四类计数 + 拒绝分类 + 库版本令牌（契约 §2.12.3）。
///
/// 判定与令牌都用 `libs/marketstore` 的实现（#818 / #820 已收敛）：与 CLI
/// `dzdp_gm commit --preview` 同一份 plan 与同一种令牌，计数 / 令牌不可能漂移。
[[nodiscard]] PreviewBuild build_preview(const DataImportStore& store,
                                         const ImportBatchRow& batch,
                                         const std::string& market_db_path) {
    PreviewBuild result;
    const ImportStagingRowsOutcome staged = store.load_staging_rows(batch.batch_id);
    if (staged.status != ImportStoreStatus::Ok) {
        result.status = ImportEndpointStatus::StagingUnavailable;
        result.reason = import_store_reason(staged.status);
        result.error = staged.error;
        return result;
    }
    const std::optional<InstrumentImportMode> mode =
        marketstore::instrument_import_mode_from_token(batch.mode);
    if (!mode.has_value()) {
        result.status = ImportEndpointStatus::InternalError;
        result.error = "batch mode token unknown | mode=" + batch.mode;
        return result;
    }
    MarketDbHandle market = open_market_db(market_db_path);
    if (market.db == nullptr) {
        result.status = ImportEndpointStatus::StoreUnavailable;
        result.reason = market.reason;
        result.error = market.error;
        return result;
    }
    try {
        const std::string gateway = "dzdp_" + batch.provider;
        const marketstore::InstrumentImportSummary summary = marketstore::plan_instrument_import(
            *market.db, staged.rows, *mode, gateway, marketstore::instrument_import_today_days());
        result.preview = marketstore::instrument_import_summary_json(summary);
        result.preview["market_version"] = marketstore::market_version_token(*market.db);
        result.preview["computed_at"] = utc_now_iso8601();
        result.status = ImportEndpointStatus::Ok;
    } catch (const std::exception& error) {
        result.status = ImportEndpointStatus::StoreUnavailable;
        result.reason = classify_market_exception(error);
        result.error = error.what();
    }
    return result;
}

struct MarketVersionBuild {
    ImportEndpointStatus status = ImportEndpointStatus::Ok;
    const char* reason = nullptr;
    std::string version;
    std::string error;
};

/// 当前库版本令牌（提交前重算，与请求里的预览令牌比对；契约 §2.12.4）。
[[nodiscard]] MarketVersionBuild current_market_version(const std::string& market_db_path) {
    MarketVersionBuild result;
    MarketDbHandle market = open_market_db(market_db_path);
    if (market.db == nullptr) {
        result.status = ImportEndpointStatus::StoreUnavailable;
        result.reason = market.reason;
        result.error = market.error;
        return result;
    }
    try {
        result.version = marketstore::market_version_token(*market.db);
    } catch (const std::exception& error) {
        result.status = ImportEndpointStatus::StoreUnavailable;
        result.reason = classify_market_exception(error);
        result.error = error.what();
    }
    return result;
}

// ------------------------------------------------------------------
// 子进程行为映射（退出码 → 契约语义；`import_cli_exit_codes.h` 是码表的唯一真相源）
// ------------------------------------------------------------------

/// 取数失败退出码 → 契约 §2.12.3 的 fetch 侧失败分类。
[[nodiscard]] ImportBatchFailure fetch_failure_for_exit(int exit_code) {
    switch (exit_code) {
        case marketstore::kImportExitInvalidCredentials:
        case marketstore::kImportExitConfig:
            // 契约把「令牌无效 / 未配置」都归 invalid_credentials（去配置页修正）。
            return ImportBatchFailure::InvalidCredentials;
        case marketstore::kImportExitNoDataPermission:
            return ImportBatchFailure::NoDataPermission;
        case marketstore::kImportExitScopeExceeded:
            return ImportBatchFailure::ScopeExceeded;
        case marketstore::kImportExitProviderTransient:
            return ImportBatchFailure::RateLimited;
        case marketstore::kImportExitProviderError:
            return ImportBatchFailure::ProviderError;
        case marketstore::kImportExitTimeout:
            // 本地看门狗超时的典型成因是终端地址连不通（CLI usage 的 advice 同此口径）。
            return ImportBatchFailure::ProviderUnreachable;
        default:
            return ImportBatchFailure::InternalError;
    }
}

/// 合成批次 `failure_json`（与 CLI 的 `provider_failure_json()` 同形状；#820 交接 §三）。
[[nodiscard]] nlohmann::json fetch_failure_json(ImportBatchFailure failure,
                                                std::string_view message) {
    const bool retryable = failure == ImportBatchFailure::RateLimited ||
                           failure == ImportBatchFailure::ProviderUnreachable ||
                           failure == ImportBatchFailure::ScopeExceeded;
    return nlohmann::json{{"code", marketstore::import_batch_failure_token(failure)},
                          {"message", std::string(message)},
                          {"retryable", retryable}};
}

/// 批次是否处于「提交结果未确认」状态（`committing` + `failure.code=commit_unconfirmed`）。
[[nodiscard]] bool needs_reconcile(const ImportBatchRow& batch) {
    if (batch.status != marketstore::kImportBatchStatusCommitting) {
        return false;
    }
    const nlohmann::json failure = parse_json_or_null(batch.failure_json);
    if (!failure.is_object()) {
        return false;
    }
    const auto code = failure.find("code");
    return code != failure.end() && code->is_string() &&
           *code == marketstore::import_batch_failure_token(ImportBatchFailure::CommitUnconfirmed);
}

/// 回读当前批次状态（busy 响应的 `status` 字段要写真实值；读不到用 fallback）。
[[nodiscard]] std::string current_status_or(const DataImportStore& store,
                                            std::int64_t batch_id,
                                            const std::string& fallback) {
    const ImportLoadBatchOutcome loaded = store.load_batch(batch_id);
    if (loaded.status == ImportStoreStatus::Ok && loaded.batch.has_value() &&
        !loaded.batch->status.empty()) {
        return loaded.batch->status;
    }
    return fallback;
}

/// 提交成功输出的计数（审计日志 / 通知文案用；库里 summary 与 CLI stdout 的 summary 同形状）。
[[nodiscard]] std::int64_t summary_count(const nlohmann::json& summary, const char* key) {
    if (!summary.is_object()) {
        return -1;
    }
    const auto it = summary.find(key);
    if (it == summary.end() || !it->is_number_integer()) {
        return -1;
    }
    return it->get<std::int64_t>();
}

/// 拒绝原因分类 → 通知正文片段（契约 §2.12.4「各计数 + 拒绝原因分类」）。
[[nodiscard]] std::string reject_reasons_summary(const nlohmann::json& summary) {
    if (!summary.is_object()) {
        return {};
    }
    const auto reasons = summary.find("reject_reasons");
    if (reasons == summary.end() || !reasons->is_array()) {
        return {};
    }
    std::string text;
    for (const nlohmann::json& group : *reasons) {
        if (!group.is_object()) {
            continue;
        }
        if (!text.empty()) {
            text.append("、");
        }
        text.append(group.value("code", std::string("unknown")));
        const std::string field = group.value("field", std::string());
        if (!field.empty()) {
            text.push_back('(');
            text.append(field);
            text.push_back(')');
        }
        if (group.contains("rows") && group["rows"].is_number_integer()) {
            text.append(" ")
                .append(std::to_string(group["rows"].get<std::int64_t>()))
                .append(" 行");
        }
    }
    return text;
}

/// 提交成功的 `notify_ui` payload（契约 notify-ui 的字段集；source = dzweb、popup=false）。
[[nodiscard]] nlohmann::json commit_notification(std::int64_t batch_id,
                                                 const nlohmann::json& summary) {
    const auto count_or_zero = [&summary](const char* key) {
        const std::int64_t value = summary_count(summary, key);
        return value < 0 ? std::int64_t{0} : value;
    };
    std::string message = "第三方导入已提交：批次 " + std::to_string(batch_id) + "，新增 " +
                          std::to_string(count_or_zero("insert")) + " / 可补 " +
                          std::to_string(count_or_zero("fill")) + " / 无变化 " +
                          std::to_string(count_or_zero("unchanged")) + " / 拒绝 " +
                          std::to_string(count_or_zero("reject"));
    const std::string reasons = reject_reasons_summary(summary);
    if (!reasons.empty()) {
        message.append("，拒绝原因：").append(reasons);
    }
    const auto now_sec = std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
    return nlohmann::json{{"source", "dzweb"},
                          {"level", "info"},
                          {"message", message},
                          {"timestamp", static_cast<std::int64_t>(now_sec)},
                          {"popup", false}};
}

// ------------------------------------------------------------------
// 子进程 argv（选项名以 `dzdp_gm` 的 usage 为准）
// ------------------------------------------------------------------

[[nodiscard]] std::vector<std::string> fetch_argv(const std::filesystem::path& executable,
                                                  const ImportBatchRequest& request,
                                                  std::int64_t batch_id) {
    std::vector<std::string> argv;
    argv.reserve(20);
    argv.push_back(executable.string());
    argv.push_back("fetch");
    argv.push_back("--product-class");
    argv.push_back(join_csv(request.product_classes));
    argv.push_back("--exchange");
    argv.push_back(join_csv(request.exchanges));
    argv.push_back("--scope");
    argv.push_back(request.scope_kind);
    if (request.scope_kind == kScopeTradingDay) {
        argv.push_back("--trade-date");
        argv.push_back(request.scope_date);
    }
    argv.push_back("--mode");
    argv.push_back(request.mode_token);
    argv.push_back("--batch-id");
    argv.push_back(std::to_string(batch_id));
    argv.push_back("--provider");
    argv.push_back(request.provider);
    return argv;
}

}  // namespace

const std::vector<ImportProvider>& import_provider_catalog() {
    static const std::vector<ImportProvider> catalog = [] {
        ImportProvider gm;
        gm.id = std::string(kProviderGm);
        gm.name = "掘金量化";
        gm.product_classes = {"futures", "option"};
        gm.exchanges = domestic_futures_exchanges();
        gm.scopes = {std::string(kScopeLatest), std::string(kScopeTradingDay)};
        gm.modes = {marketstore::instrument_import_mode_token(InstrumentImportMode::FillGaps),
                    marketstore::instrument_import_mode_token(InstrumentImportMode::Overwrite)};
        return std::vector<ImportProvider>{std::move(gm)};
    }();
    return catalog;
}

const ImportProvider* find_import_provider(std::string_view id) {
    for (const ImportProvider& provider : import_provider_catalog()) {
        if (provider.id == id) {
            return &provider;
        }
    }
    return nullptr;
}

DataImportService::DataImportService(DataImportServiceOptions options,
                                     ImportCommandSubmitter submitter)
    : options_(std::move(options)),
      submitter_(std::move(submitter)),
      store_(std::make_shared<DataImportStore>(options_.platform_db_path,
                                               options_.store_busy_timeout_ms)) {}

void DataImportService::create_batch(std::string request_body,
                                     std::string operator_name,
                                     Done done) {
    const BatchRequestParse parsed = parse_batch_request(request_body);
    if (!parsed.request.has_value()) {
        const bool invalid_values = parsed.status == ImportEndpointStatus::InvalidImportRequest;
        SPDLOG_WARN("data import create rejected | user={} code={}", operator_name,
                    invalid_values ? "invalid_import_request" : "bad_request");
        done(invalid_values ? invalid_import_request_result() : bad_request_result());
        return;
    }
    const ImportBatchRequest& request = *parsed.request;
    // ---- 提供商配置可用性（契约 §2.12.2：缺失 / 不可用 → 409 provider_not_configured）----
    dztrader::platform::DataProviderConfig config;
    try {
        config = dztrader::platform::load_or_create_data_provider_config(
            dztrader::platform::data_provider_config_path(options_.configs_dir));
    } catch (const std::exception& error) {
        SPDLOG_WARN(
            "data import provider config unreadable | user={} provider={} "
            "code=provider_not_configured error=\"{}\"",
            operator_name, request.provider, error.what());
        done(provider_not_configured_result());
        return;
    }
    if (dztrader::platform::data_provider_config_problem(config) != nullptr) {
        SPDLOG_WARN(
            "data import provider not configured | user={} provider={} "
            "code=provider_not_configured",
            operator_name, request.provider);
        done(provider_not_configured_result());
        return;
    }
    // ---- 批次头先落库（子进程启动失败时也要有可追溯的批次行；契约 §2.12.2）----
    const ImportCreateBatchOutcome created =
        store_->create_batch(request.provider, request.mode_token, request.request_json);
    if (created.status != ImportStoreStatus::Ok) {
        SPDLOG_WARN(
            "data import create failed | user={} provider={} mode={} "
            "code=staging_unavailable reason={} error=\"{}\"",
            operator_name, request.provider, request.mode_token,
            import_store_reason(created.status), created.error);
        done(staging_unavailable_result(created.status));
        return;
    }
    if (!executable_ready(options_.provider_executable)) {
        (void)store_->mark_failed(created.batch_id,
                                  fetch_failure_json(ImportBatchFailure::InternalError,
                                                     "provider process failed to start"));
        SPDLOG_ERROR(
            "data import provider spawn failed | batch_id={} user={} "
            "code=provider_spawn_failed executable=\"{}\"",
            created.batch_id, operator_name, options_.provider_executable.string());
        done(provider_spawn_failed_result());
        return;
    }
    ImportCommandSpec spec;
    spec.argv = fetch_argv(options_.provider_executable, request, created.batch_id);
    spec.timeout = kImportFetchRunnerTimeout;
    const std::uint64_t job = submitter_(
        std::move(spec), [this, batch_id = created.batch_id](ImportCommandOutcome outcome) {
            on_fetch_finished(batch_id, outcome);
        });
    if (job == 0) {
        (void)store_->mark_failed(
            created.batch_id,
            fetch_failure_json(ImportBatchFailure::InternalError, "command runner is stopped"));
        SPDLOG_ERROR(
            "data import provider spawn failed | batch_id={} user={} "
            "code=provider_spawn_failed reason=runner_stopped",
            created.batch_id, operator_name);
        done(provider_spawn_failed_result());
        return;
    }
    SPDLOG_INFO(
        "data import batch created | batch_id={} provider={} mode={} user={} "
        "product_classes={} exchanges={} scope={}",
        created.batch_id, request.provider, request.mode_token, operator_name,
        join_csv(request.product_classes), join_csv(request.exchanges), request.scope_kind);
    nlohmann::json body = nlohmann::json::object();
    body["batch_id"] = created.batch_id;
    body["status"] = std::string(marketstore::kImportBatchStatusFetching);
    body["created_at"] = created.created_at;
    body["poll_after_ms"] = 1000;
    done(make_result(ImportEndpointStatus::Accepted, std::move(body)));
}

void DataImportService::list_batches(std::string limit, Done done) {
    int parsed_limit = kImportBatchListDefaultLimit;
    if (!limit.empty()) {
        const std::optional<std::int64_t> value = parse_positive_integer(limit);
        if (!value.has_value()) {
            done(bad_request_result());
            return;
        }
        parsed_limit =
            *value > kImportBatchListMaxLimit ? kImportBatchListMaxLimit : static_cast<int>(*value);
    }
    const ImportListBatchesOutcome listed = store_->list_batches(parsed_limit);
    if (listed.status != ImportStoreStatus::Ok) {
        SPDLOG_WARN("data import list failed | code=staging_unavailable reason={} error=\"{}\"",
                    import_store_reason(listed.status), listed.error);
        done(staging_unavailable_result(listed.status));
        return;
    }
    nlohmann::json batches = nlohmann::json::array();
    for (const ImportBatchRow& batch : listed.batches) {
        batches.push_back(list_item_json(batch));
    }
    done(make_result(ImportEndpointStatus::Ok, nlohmann::json{{"batches", std::move(batches)}}));
}

void DataImportService::get_batch(std::string batch_id, Done done) {
    const std::optional<std::int64_t> id = parse_batch_id(batch_id);
    if (!id.has_value()) {
        done(batch_not_found_result());
        return;
    }
    respond_batch_detail(*id, std::move(done), true);
}

void DataImportService::respond_batch_detail(std::int64_t batch_id,
                                             Done done,
                                             bool allow_reconcile) {
    const ImportLoadBatchOutcome loaded = store_->load_batch(batch_id);
    if (loaded.status != ImportStoreStatus::Ok) {
        done(staging_unavailable_result(loaded.status));
        return;
    }
    if (!loaded.batch.has_value()) {
        done(batch_not_found_result());
        return;
    }
    const ImportBatchRow batch = *loaded.batch;
    if (!allow_reconcile || !needs_reconcile(batch)) {
        respond_detail_row(batch, std::move(done));
        return;
    }
    // 「结果未确认」的批次：下一次读详情时核对（契约 §2.12.4）。核对逻辑只此一份——
    // 复用 `dzdp_gm gc`（#820）的「重算 plan → 判定已提交 / 未提交 / 仍不可判定」，
    // 不把收敛规则在 dzweb 里复制一遍（重复实现必然与 gc 漂移）。
    // `--committing-stale-seconds 0` 让这条正在 `committing` 的批次立刻成为候选；
    // 同一秒内写过的批次会被 cutoff 排除（不会打断进行中的提交），下一秒的读取再核对。
    auto done_holder = std::make_shared<Done>(std::move(done));
    ImportCommandSpec spec;
    spec.argv = {
        options_.provider_executable.string(), "gc", "--batch-id", std::to_string(batch_id),
        "--committing-stale-seconds",          "0"};
    spec.timeout = kImportReconcileRunnerTimeout;
    const std::uint64_t job =
        submitter_(std::move(spec), [this, batch_id, done_holder](ImportCommandOutcome outcome) {
            if (outcome.kind == ImportCommandOutcome::Kind::Canceled) {
                // 停机收尾路径：连接已随进程退出，不回 HTTP（跨线程回调不安全）。
                return;
            }
            if (outcome.kind == ImportCommandOutcome::Kind::Completed &&
                outcome.exit_code == marketstore::kImportExitOk) {
                SPDLOG_INFO("data import reconcile done | batch_id={}", batch_id);
            } else {
                SPDLOG_WARN(
                    "data import reconcile incomplete | batch_id={} exit_code={}", batch_id,
                    outcome.kind == ImportCommandOutcome::Kind::Completed ? outcome.exit_code : -1);
            }
            const ImportLoadBatchOutcome reloaded = store_->load_batch(batch_id);
            if (reloaded.status != ImportStoreStatus::Ok) {
                (*done_holder)(staging_unavailable_result(reloaded.status));
                return;
            }
            if (!reloaded.batch.has_value()) {
                (*done_holder)(batch_not_found_result());
                return;
            }
            respond_detail_row(*reloaded.batch, std::move(*done_holder));
        });
    if (job != 0) {
        return;
    }
    // runner 已停止（关停窗口）：按当前行返回，不阻塞。
    respond_detail_row(batch, std::move(*done_holder));
}

void DataImportService::respond_detail_row(const ImportBatchRow& batch, Done done) {
    nlohmann::json body = nlohmann::json::object();
    body["batch"] = batch_body_json(batch);
    if (batch.status == marketstore::kImportBatchStatusReady) {
        const PreviewBuild preview = build_preview(
            *store_, batch, options_.market_db_path ? options_.market_db_path() : std::string());
        if (preview.status == ImportEndpointStatus::StagingUnavailable) {
            SPDLOG_WARN(
                "data import preview unavailable | batch_id={} code=staging_unavailable "
                "reason={}",
                batch.batch_id, preview.reason == nullptr ? "open_failed" : preview.reason);
            done(staging_unavailable_result(preview.reason));
            return;
        }
        if (preview.status == ImportEndpointStatus::StoreUnavailable) {
            SPDLOG_WARN(
                "data import preview unavailable | batch_id={} code=store_unavailable "
                "reason={}",
                batch.batch_id,
                preview.reason == nullptr ? kTdMarketReasonOpenFailed : preview.reason);
            done(store_unavailable_result(preview.reason));
            return;
        }
        if (preview.status != ImportEndpointStatus::Ok) {
            SPDLOG_ERROR("data import preview failed | batch_id={} error=\"{}\"", batch.batch_id,
                         preview.error);
            done(internal_error_result());
            return;
        }
        body["preview"] = preview.preview;
    }
    done(make_result(ImportEndpointStatus::Ok, std::move(body)));
}

void DataImportService::on_fetch_finished(std::int64_t batch_id,
                                          const ImportCommandOutcome& outcome) {
    if (outcome.kind == ImportCommandOutcome::Kind::Canceled) {
        SPDLOG_WARN("data import fetch canceled | batch_id={}", batch_id);
        return;
    }
    if (outcome.kind == ImportCommandOutcome::Kind::Completed &&
        outcome.exit_code == marketstore::kImportExitOk) {
        // 成功路径由子进程自己写 ready（#819），这里只留审计线索。
        SPDLOG_INFO("data import fetch finished | batch_id={} status=ready", batch_id);
        return;
    }
    ImportBatchFailure failure_class = ImportBatchFailure::InternalError;
    std::string detail;
    if (outcome.kind == ImportCommandOutcome::Kind::Completed) {
        failure_class = fetch_failure_for_exit(outcome.exit_code);
        detail = "fetch exited with code " + std::to_string(outcome.exit_code) +
                 " before recording a failure";
    } else if (outcome.kind == ImportCommandOutcome::Kind::TimedOut) {
        detail = "fetch command timed out in the runner";
    } else {
        detail = "fetch command failed to start";
    }
    const ImportMarkFailedOutcome marked =
        store_->mark_failed(batch_id, fetch_failure_json(failure_class, detail));
    if (marked.status != ImportStoreStatus::Ok) {
        SPDLOG_ERROR(
            "data import fetch failure record failed | batch_id={} reason={} "
            "error=\"{}\"",
            batch_id, import_store_reason(marked.status), marked.error);
        return;
    }
    SPDLOG_WARN("data import fetch failed | batch_id={} code={} changed={}", batch_id,
                marketstore::import_batch_failure_token(failure_class), marked.changed);
}

void DataImportService::commit(std::string batch_id,
                               std::string request_body,
                               std::string operator_name,
                               Done done) {
    const std::optional<std::int64_t> id = parse_batch_id(batch_id);
    if (!id.has_value()) {
        done(batch_not_found_result());
        return;
    }
    const std::optional<std::string> market_version = parse_market_version(request_body);
    if (!market_version.has_value()) {
        SPDLOG_WARN("data import commit rejected | batch_id={} user={} code=bad_request", *id,
                    operator_name);
        done(bad_request_result());
        return;
    }
    const ImportLoadBatchOutcome loaded = store_->load_batch(*id);
    if (loaded.status != ImportStoreStatus::Ok) {
        done(staging_unavailable_result(loaded.status));
        return;
    }
    if (!loaded.batch.has_value()) {
        done(batch_not_found_result());
        return;
    }
    const ImportBatchRow batch = *loaded.batch;
    // ---- 状态判定先于版本校验（契约 §2.12.4：committed 幂等、不要求令牌）----
    if (batch.status == marketstore::kImportBatchStatusCommitted) {
        SPDLOG_INFO("data import commit replay | batch_id={} user={}", *id, operator_name);
        done(committed_result(batch));
        return;
    }
    if (batch.status == marketstore::kImportBatchStatusFetching ||
        batch.status == marketstore::kImportBatchStatusCommitting) {
        SPDLOG_WARN("data import commit busy | batch_id={} user={} status={} code=batch_busy", *id,
                    operator_name, batch.status);
        done(batch_busy_result(batch.status));
        return;
    }
    if (batch.status != marketstore::kImportBatchStatusReady) {
        SPDLOG_WARN(
            "data import commit invalid state | batch_id={} user={} status={} "
            "code=invalid_batch_state",
            *id, operator_name, batch.status);
        done(invalid_batch_state_result());
        return;
    }
    // ---- 版本重算：与预览令牌比对（过期 → 确定失败、未写库）----
    const MarketVersionBuild version =
        current_market_version(options_.market_db_path ? options_.market_db_path() : std::string());
    if (version.status != ImportEndpointStatus::Ok) {
        SPDLOG_WARN(
            "data import commit store unavailable | batch_id={} user={} reason={} "
            "error=\"{}\"",
            *id, operator_name,
            version.reason == nullptr ? kTdMarketReasonOpenFailed : version.reason, version.error);
        done(store_unavailable_result(version.reason));
        return;
    }
    if (version.version != *market_version) {
        SPDLOG_WARN("data import commit stale preview | batch_id={} user={} code=preview_stale",
                    *id, operator_name);
        done(preview_stale_result());
        return;
    }
    auto done_holder = std::make_shared<Done>(std::move(done));
    ImportCommandSpec spec;
    spec.argv = {options_.provider_executable.string(),
                 "commit",
                 "--batch-id",
                 std::to_string(*id),
                 "--market-version",
                 *market_version};
    spec.timeout = kImportControlRunnerTimeout;
    const std::uint64_t job = submitter_(
        std::move(spec),
        [this, id = *id, operator_name, done_holder](ImportCommandOutcome outcome) {
            finish_commit(id, operator_name, outcome, [done_holder](ImportEndpointResult result) {
                (*done_holder)(std::move(result));
            });
        });
    if (job == 0) {
        ImportCommandOutcome stopped;
        stopped.kind = ImportCommandOutcome::Kind::StartFailed;
        finish_commit(*id, operator_name, stopped, [done_holder](ImportEndpointResult result) {
            (*done_holder)(std::move(result));
        });
    }
}

void DataImportService::finish_commit(std::int64_t batch_id,
                                      const std::string& operator_name,
                                      const ImportCommandOutcome& outcome,
                                      Done done) {
    if (outcome.kind == ImportCommandOutcome::Kind::Canceled) {
        SPDLOG_WARN("data import commit canceled | batch_id={} user={}", batch_id, operator_name);
        return;
    }
    // 退出码不可判时先回读：若批次已经 committed（子进程写完但输出丢失），按成功回放。
    const auto replay_if_committed = [this, batch_id]() -> std::optional<ImportEndpointResult> {
        const ImportLoadBatchOutcome reloaded = store_->load_batch(batch_id);
        if (reloaded.status == ImportStoreStatus::Ok && reloaded.batch.has_value() &&
            reloaded.batch->status == marketstore::kImportBatchStatusCommitted) {
            return committed_result(*reloaded.batch);
        }
        return std::nullopt;
    };
    if (outcome.kind == ImportCommandOutcome::Kind::TimedOut) {
        // 超时 = 提交已发起但没拿到结论：不得说成功、不得自动重试（契约 §2.12.4）。
        SPDLOG_ERROR(
            "data import commit unconfirmed | batch_id={} user={} reason=timeout "
            "code=commit_unconfirmed",
            batch_id, operator_name);
        done(commit_unconfirmed_result(false));
        return;
    }
    if (outcome.kind == ImportCommandOutcome::Kind::StartFailed) {
        SPDLOG_ERROR(
            "data import commit unconfirmed | batch_id={} user={} reason=no_exit_code "
            "code=commit_unconfirmed",
            batch_id, operator_name);
        done(commit_unconfirmed_result(true));
        return;
    }
    if (outcome.exit_code == marketstore::kImportExitOk) {
        const std::optional<nlohmann::json> output = parse_command_output(outcome);
        if (output.has_value() && output->contains("summary") && output->contains("status") &&
            (*output)["status"] == "committed") {
            const nlohmann::json& summary = (*output)["summary"];
            SPDLOG_INFO(
                "data import commit ok | batch_id={} user={} insert={} fill={} "
                "unchanged={} reject={}",
                batch_id, operator_name, summary_count(summary, "insert"),
                summary_count(summary, "fill"), summary_count(summary, "unchanged"),
                summary_count(summary, "reject"));
            if (options_.notifier) {
                try {
                    options_.notifier(commit_notification(batch_id, summary));
                } catch (const std::exception& error) {
                    SPDLOG_WARN(
                        "data import commit notification failed | batch_id={} "
                        "error=\"{}\"",
                        batch_id, error.what());
                }
            }
            nlohmann::json body = nlohmann::json::object();
            body["batch_id"] = batch_id;
            body["status"] = std::string(marketstore::kImportBatchStatusCommitted);
            body["summary"] = summary;
            body["committed_at"] = output->contains("committed_at") ? (*output)["committed_at"]
                                                                    : nlohmann::json(nullptr);
            done(make_result(ImportEndpointStatus::Ok, std::move(body)));
            return;
        }
        // 退出码 0 但输出不可解析：回读批次定结论（committed → 成功；否则未确认）。
        if (std::optional<ImportEndpointResult> replayed = replay_if_committed();
            replayed.has_value()) {
            done(*replayed);
            return;
        }
        SPDLOG_ERROR(
            "data import commit unconfirmed | batch_id={} user={} "
            "reason=unparsable_output code=commit_unconfirmed",
            batch_id, operator_name);
        done(commit_unconfirmed_result(false));
        return;
    }
    switch (outcome.exit_code) {
        case marketstore::kImportExitBatchNotFound:
            done(batch_not_found_result());
            return;
        case marketstore::kImportExitInvalidBatchState:
            done(invalid_batch_state_result());
            return;
        case marketstore::kImportExitBatchBusy: {
            const std::string status = current_status_or(
                *store_, batch_id, std::string(marketstore::kImportBatchStatusCommitting));
            done(batch_busy_result(status));
            return;
        }
        case marketstore::kImportExitPreviewStale:
            done(preview_stale_result());
            return;
        case marketstore::kImportExitStoreUnavailable:
            done(store_unavailable_result(
                reason_from_stderr(outcome.stderr_data, kTdMarketReasonOpenFailed)));
            return;
        case marketstore::kImportExitCommitRolledBack:
            SPDLOG_WARN(
                "data import commit rolled back | batch_id={} user={} "
                "code=commit_rolled_back",
                batch_id, operator_name);
            done(commit_rolled_back_result());
            return;
        case marketstore::kImportExitCommitUnconfirmed:
            SPDLOG_ERROR(
                "data import commit unconfirmed | batch_id={} user={} "
                "code=commit_unconfirmed",
                batch_id, operator_name);
            done(commit_unconfirmed_result(false));
            return;
        case marketstore::kImportExitStaging:
            done(staging_unavailable_result(
                reason_from_stderr(outcome.stderr_data, kTdMarketReasonOpenFailed)));
            return;
        default:
            break;
    }
    // 其余退出码（未分类内部错误 / 用法 / 配置类）：提交是否生效不可判 → 结果未确认。
    if (std::optional<ImportEndpointResult> replayed = replay_if_committed();
        replayed.has_value()) {
        done(*replayed);
        return;
    }
    SPDLOG_ERROR(
        "data import commit unconfirmed | batch_id={} user={} exit_code={} "
        "code=commit_unconfirmed",
        batch_id, operator_name, outcome.exit_code);
    done(commit_unconfirmed_result(false));
}

void DataImportService::cancel(std::string batch_id, std::string operator_name, Done done) {
    const std::optional<std::int64_t> id = parse_batch_id(batch_id);
    if (!id.has_value()) {
        done(batch_not_found_result());
        return;
    }
    const ImportLoadBatchOutcome loaded = store_->load_batch(*id);
    if (loaded.status != ImportStoreStatus::Ok) {
        done(staging_unavailable_result(loaded.status));
        return;
    }
    if (!loaded.batch.has_value()) {
        done(batch_not_found_result());
        return;
    }
    const ImportBatchRow batch = *loaded.batch;
    if (batch.status == marketstore::kImportBatchStatusCommitted) {
        SPDLOG_WARN(
            "data import cancel invalid state | batch_id={} user={} status={} "
            "code=invalid_batch_state",
            *id, operator_name, batch.status);
        done(invalid_batch_state_result());
        return;
    }
    if (batch.status == marketstore::kImportBatchStatusFetching ||
        batch.status == marketstore::kImportBatchStatusCommitting) {
        SPDLOG_WARN("data import cancel busy | batch_id={} user={} status={} code=batch_busy", *id,
                    operator_name, batch.status);
        done(batch_busy_result(batch.status));
        return;
    }
    // ready / failed / discarded / abandoned：交给 CLI 统一清理（discarded / abandoned 幂等，
    // 仍会清掉可能残留的暂存行；契约 §2.12.5）。
    auto done_holder = std::make_shared<Done>(std::move(done));
    ImportCommandSpec spec;
    spec.argv = {options_.provider_executable.string(), "discard", "--batch-id",
                 std::to_string(*id)};
    spec.timeout = kImportControlRunnerTimeout;
    const std::uint64_t job = submitter_(
        std::move(spec),
        [this, id = *id, operator_name, done_holder](ImportCommandOutcome outcome) {
            finish_cancel(id, operator_name, outcome, [done_holder](ImportEndpointResult result) {
                (*done_holder)(std::move(result));
            });
        });
    if (job == 0) {
        ImportCommandOutcome stopped;
        stopped.kind = ImportCommandOutcome::Kind::StartFailed;
        finish_cancel(*id, operator_name, stopped, [done_holder](ImportEndpointResult result) {
            (*done_holder)(std::move(result));
        });
    }
}

void DataImportService::finish_cancel(std::int64_t batch_id,
                                      const std::string& operator_name,
                                      const ImportCommandOutcome& outcome,
                                      Done done) {
    if (outcome.kind == ImportCommandOutcome::Kind::Canceled) {
        SPDLOG_WARN("data import cancel canceled | batch_id={} user={}", batch_id, operator_name);
        return;
    }
    const auto replay_if_discarded = [this, batch_id]() -> std::optional<ImportEndpointResult> {
        const ImportLoadBatchOutcome reloaded = store_->load_batch(batch_id);
        if (reloaded.status == ImportStoreStatus::Ok && reloaded.batch.has_value() &&
            (reloaded.batch->status == marketstore::kImportBatchStatusDiscarded ||
             reloaded.batch->status == marketstore::kImportBatchStatusAbandoned)) {
            nlohmann::json body = nlohmann::json::object();
            body["batch_id"] = batch_id;
            body["status"] = reloaded.batch->status;
            body["discarded_rows"] = 0;
            return make_result(ImportEndpointStatus::Ok, std::move(body));
        }
        return std::nullopt;
    };
    if (outcome.kind != ImportCommandOutcome::Kind::Completed) {
        // 子进程超时 / 无退出码：暂存是否清干净未知 → 结果未确认（契约 §2.12.5）。
        SPDLOG_ERROR("data import discard unconfirmed | batch_id={} user={} code=discard_failed",
                     batch_id, operator_name);
        done(discard_failed_result());
        return;
    }
    if (outcome.exit_code == marketstore::kImportExitOk) {
        const std::optional<nlohmann::json> output = parse_command_output(outcome);
        if (output.has_value() && output->contains("discarded_rows")) {
            const std::int64_t discarded_rows =
                (*output)["discarded_rows"].is_number_integer()
                    ? (*output)["discarded_rows"].get<std::int64_t>()
                    : 0;
            SPDLOG_INFO("data import cancel ok | batch_id={} user={} discarded_rows={}", batch_id,
                        operator_name, discarded_rows);
            nlohmann::json body = nlohmann::json::object();
            body["batch_id"] = batch_id;
            body["status"] =
                output->contains("status") && (*output)["status"].is_string()
                    ? (*output)["status"]
                    : nlohmann::json(std::string(marketstore::kImportBatchStatusDiscarded));
            body["discarded_rows"] = discarded_rows;
            done(make_result(ImportEndpointStatus::Ok, std::move(body)));
            return;
        }
        if (std::optional<ImportEndpointResult> replayed = replay_if_discarded();
            replayed.has_value()) {
            done(*replayed);
            return;
        }
        SPDLOG_ERROR(
            "data import discard unconfirmed | batch_id={} user={} "
            "reason=unparsable_output code=discard_failed",
            batch_id, operator_name);
        done(discard_failed_result());
        return;
    }
    switch (outcome.exit_code) {
        case marketstore::kImportExitBatchNotFound:
            done(batch_not_found_result());
            return;
        case marketstore::kImportExitInvalidBatchState:
            done(invalid_batch_state_result());
            return;
        case marketstore::kImportExitBatchBusy: {
            const std::string status = current_status_or(
                *store_, batch_id, std::string(marketstore::kImportBatchStatusCommitting));
            done(batch_busy_result(status));
            return;
        }
        case marketstore::kImportExitStoreUnavailable:
            done(store_unavailable_result(
                reason_from_stderr(outcome.stderr_data, kTdMarketReasonOpenFailed)));
            return;
        case marketstore::kImportExitStaging:
            done(staging_unavailable_result(
                reason_from_stderr(outcome.stderr_data, kTdMarketReasonOpenFailed)));
            return;
        case marketstore::kImportExitDiscardUnconfirmed:
            SPDLOG_ERROR(
                "data import discard unconfirmed | batch_id={} user={} "
                "code=discard_failed",
                batch_id, operator_name);
            done(discard_failed_result());
            return;
        default:
            break;
    }
    SPDLOG_ERROR(
        "data import discard unconfirmed | batch_id={} user={} exit_code={} "
        "code=discard_failed",
        batch_id, operator_name, outcome.exit_code);
    done(discard_failed_result());
}

}  // namespace dztrader::webui
