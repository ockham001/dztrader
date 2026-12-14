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

/// 范围种类（契约 §2.12.2：必须显式二选一，不得共用一个默认参数）。取值定义在存储层
/// （`marketstore::kImportScope*`，CLI 的 `--scope` 解析与批次 request JSON 共用同一份）。
constexpr std::string_view kScopeLatest = marketstore::kImportScopeLatest;
constexpr std::string_view kScopeTradingDay = marketstore::kImportScopeTradingDay;
/// v1 唯一提供商：取 `libs/platform` 配置模块的常量（CLI 侧 `kProviderIdGm` 同值；dzweb
/// 不链 `apps/dp/gm` 的私有头，但同一事实仍只有一个取值源）。
constexpr std::string_view kProviderGm = dztrader::platform::kDataProviderIdGm;

// ------------------------------------------------------------------
// 小工具：时间 / CSV / JSON / 日期 / 整数
// ------------------------------------------------------------------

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
    static constexpr const char* kReasons[] = {
        marketstore::kImportStoreReasonNotFound, marketstore::kImportStoreReasonSchemaMismatch,
        marketstore::kImportStoreReasonOpenFailed, marketstore::kImportStoreReasonBusy};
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

/// 非属主（契约 §2.12「批次属主与可见性」）：批次存在但 `created_by` 不是当前用户（含
/// NULL 的 CLI / 遗留批次）。响应体形状由契约固定，前端只认 code。
[[nodiscard]] ImportEndpointResult batch_not_owned_result() {
    return make_result(ImportEndpointStatus::NotOwned,
                       nlohmann::json{{"error", "batch not owned"}, {"code", "batch_not_owned"}});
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

[[nodiscard]] ImportEndpointResult invalid_provider_result() {
    return make_result(ImportEndpointStatus::InvalidProvider,
                       nlohmann::json{{"error", "invalid provider"}, {"code", "invalid_provider"}});
}

[[nodiscard]] ImportEndpointResult provider_config_failed_result() {
    // 契约 §2.12.1：配置读 / 写失败是**确定失败**（写失败时旧配置保持不变）。响应形状
    // 与契约错误表一致，原因只进服务端日志（不得夹带 token；配置模块的异常消息只含
    // 路径与稳定原因码）。
    return make_result(
        ImportEndpointStatus::ProviderConfigFailed,
        nlohmann::json{{"error", "provider config failed"}, {"code", "provider_config_failed"}});
}

// ------------------------------------------------------------------
// 提供商配置（契约 §2.12.1；GET/PUT /api/data-import/providers）
// ------------------------------------------------------------------

/// PUT body 的字段长度上限（契约 §2.12.1「类型或长度非法」→ 400 bad request 的兜底）：
/// token 取 4096（真实 GM token 是 40 位 hex），endpoint 取 512（host:port 的宽松上界）。
constexpr std::size_t kProviderTokenMaxLength = 4096;
constexpr std::size_t kProviderEndpointMaxLength = 512;

/// PUT body → 合并后的配置。契约：字段级 merge、缺失字段保留旧值；`token` 缺失 / 空串 /
/// `"****"` = 保留旧值（与交易接口密码占位符同口径）；`endpoint` 缺失 = 保留旧值。
///
/// @return `nullopt` = body 不是 JSON object / 字段类型非法 / 超长（→ 400 bad request，
///         无 code）；值本身的合法性（endpoint 形态 / token 非空）由配置模块的
///         `data_provider_config_save_problem` 判定。
[[nodiscard]] std::optional<dztrader::platform::DataProviderConfig> merge_provider_config_patch(
    const dztrader::platform::DataProviderConfig& current, std::string_view request_body) {
    const nlohmann::json document = nlohmann::json::parse(request_body, nullptr, false);
    if (document.is_discarded() || !document.is_object()) {
        return std::nullopt;
    }
    dztrader::platform::DataProviderConfig merged = current;
    if (const auto it = document.find("token"); it != document.end()) {
        if (!it->is_string()) {
            return std::nullopt;
        }
        const std::string token = it->get<std::string>();
        if (token.size() > kProviderTokenMaxLength) {
            return std::nullopt;
        }
        // 空串 / 脱敏占位符 = 保留旧值（用户真实 token 恰为占位符时无法经本端点设置，
        // 契约明文接受这一取舍）
        if (!token.empty() && token != dztrader::platform::kDataProviderTokenMask) {
            merged.token = token;
        }
    }
    if (const auto it = document.find("endpoint"); it != document.end()) {
        if (!it->is_string()) {
            return std::nullopt;
        }
        const std::string endpoint = it->get<std::string>();
        if (endpoint.size() > kProviderEndpointMaxLength) {
            return std::nullopt;
        }
        merged.endpoint = endpoint;
    }
    return merged;
}

/// 配置状态 → 契约 §2.12.1 的 `status` 字符串（**唯一映射处**：GET 逐条目投影与 PUT
/// 回读共用这一份，controller / 前端不另写字面量）。
[[nodiscard]] const char* provider_status_text(ImportProviderStatus status) noexcept {
    switch (status) {
        case ImportProviderStatus::Configured:
            return "configured";
        case ImportProviderStatus::Unconfigured:
            return "unconfigured";
        case ImportProviderStatus::Corrupt:
            return "corrupt";
    }
    // 不可达（-Wswitch + -Werror 会让新增枚举值在编译期暴露）：兜底按「无可用配置」降级，
    // 绝不把未知状态升级成 configured。
    return "unconfigured";
}

/// 该目录项的配置状态（契约 §2.12.1）。
///
/// **按提供商隔离**：`config.provider` 与目录 id 不同 = 这份配置不属于该提供商（返回
/// `Unconfigured`，配置不投影——一家提供商的配置不得显示到另一家的行上）。provider 匹配
/// 时再按契约判完整性：token 与 endpoint 均非空才是 `Configured`。
[[nodiscard]] ImportProviderStatus provider_status_of(
    const ImportProvider& provider, const dztrader::platform::DataProviderConfig& config) {
    if (config.provider != provider.id) {
        return ImportProviderStatus::Unconfigured;
    }
    return !config.token.empty() && !config.endpoint.empty() ? ImportProviderStatus::Configured
                                                             : ImportProviderStatus::Unconfigured;
}

/// 目录项 + 该条目的状态 → 契约 §2.12.1 的 `providers[]` 投影。
///
/// `status` 是服务端事实（隔离与完整性判定已在 {@link provider_status_of} 完成）：`config`
/// 只在 configured 时投影、`config_error` 只在 corrupt 时投影，其余档恒为 null。
///
/// @param config       仅 `status == Configured` 时使用（该条目自己的配置；否则 nullptr）
/// @param config_error 仅 `status == Corrupt` 时使用（配置模块异常消息：路径 + 解析 / 字段
///                     类型错误说明，不含 token 明文）
[[nodiscard]] nlohmann::json provider_view_json(
    const ImportProvider& provider,
    ImportProviderStatus status,
    const dztrader::platform::DataProviderConfig* config,
    const std::string& config_error) {
    nlohmann::json view{
        {"id", provider.id},
        {"name", provider.name},
        {"status", provider_status_text(status)},
        {"config", status == ImportProviderStatus::Configured && config != nullptr
                       ? dztrader::platform::data_provider_config_safe_json(*config)
                       : nlohmann::json(nullptr)},
        {"config_error", status == ImportProviderStatus::Corrupt ? nlohmann::json(config_error)
                                                                 : nlohmann::json(nullptr)},
        // dzweb 不链接提供商 SDK（SDK 随 dzdp_<id> 子进程分发），拿不到运行期版本；契约
        // 允许 null（「SDK 缺失」），排查时以子进程 stdout 单行 JSON 的 sdk_version 为准。
        {"sdk_version", nullptr},
        {"product_classes", provider.product_classes},
        {"exchanges", provider.exchanges},
        {"scopes", provider.scopes},
        {"modes", provider.modes},
    };
    nlohmann::json disabled_product_classes = nlohmann::json::array();
    for (const DisabledProductClass& disabled : provider.disabled_product_classes) {
        disabled_product_classes.push_back(
            nlohmann::json{{"id", disabled.id}, {"reason", disabled.reason}});
    }
    view["disabled_product_classes"] = std::move(disabled_product_classes);
    return view;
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

/// 批次属主判定（契约 §2.12：**字节相等**，不做大小写折叠或别名归一）。
///
/// 无属主批次（`created_by` 为 NULL / 空，即 CLI 或 #838 之前的遗留行）对**任何**用户都
/// 不是「自己的批次」——NULL 不等于「所有人可用」。空 `operator_name` 同样判非属主
/// （防御性分支：controller 的 `authenticated_user()` 恒回退 `unknown`，正常 REST 路径不可达）。
[[nodiscard]] bool batch_is_owned_by(const ImportBatchRow& batch, std::string_view operator_name) {
    if (batch.created_by.empty() || operator_name.empty()) {
        return false;
    }
    return std::string_view(batch.created_by) == operator_name;
}

/// 契约 §2.12.3 的 `batch` 对象（`summary` / `failure` 在无值时为 null）。
///
/// `skipped` 是**映射期**跳过统计（#857），与 preview/summary 的拒绝计数分开：无跳过时
/// **省略该键**（不写 `{}`、不写 `null`），这是契约对「0 行批次」的区分依据——键出现 =
/// 跳过导致，键不出现 = 提供商在该请求范围内确实没有数据。
[[nodiscard]] nlohmann::json batch_body_json(const ImportBatchRow& batch) {
    nlohmann::json request = parse_json_or_null(batch.request_json);
    if (!request.is_object()) {
        request = nlohmann::json::object();
    }
    nlohmann::json body = nlohmann::json{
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
    const marketstore::ImportSkipCounts skipped =
        marketstore::instrument_import_skipped_from_text(batch.skipped_json);
    if (!skipped.empty()) {
        body["skipped"] = marketstore::instrument_import_skipped_json(skipped);
    }
    return body;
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

/// 可导入交易所清单：从 `libs/core` 的交易所注册表派生（唯一真相源；本文件不写第二份
/// id 列表）。契约 rest §2.12.1：v1 = 平台注册表 9 家（国内六所 + `SSE` / `SZSE` / `BSE`）——
/// 注册表当前恰好就是这 9 家，因此「全部注册表行」即目录事实；新增交易所时目录自动跟上，
/// 请求方向到提供商侧名称的转换由 `dzdp_gm` 的提供商映射层负责。
[[nodiscard]] std::vector<std::string> import_exchanges() {
    std::vector<std::string> exchanges;
    for (const dztrader::ExchangeInfo& info : dztrader::exchange_registry()) {
        exchanges.emplace_back(info.id);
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
    if (!json_string(parsed, "provider", request.provider) ||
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
    // ---- 取值域（不在允许集 → invalid_import_request；空串 provider 也落这里，
    //      与 kind / mode 的空串口径一致）----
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
    // 纯命令行模式下同一形状由 `apps/dp/gm/fetch_options.cpp` 的 `fetch_request_json()` 构造
    // （两侧写同一个 `batch.request` 回显列；`dzdp_gm fetch --batch-id` 只比对不强制，
    // 形状以《帧契约：rest》§2.12.2 为准，此处不另立第三份「形状定义」）。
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
///
/// 为什么没有直接复用 `TdReadConnection::open_market()`：预览判定 / 库版本令牌的存储层 API
/// （`plan_instrument_import()` / `market_version_token()`）收 `SQLite::Database&`，而该连接
/// 类只暴露 `sqlite3*`；把 API 改成裸句柄会波及 #818 / #820 的整串调用点。因此这里只保留
/// 「用 SQLiteCpp 打开」这一小步，**打开 / 版本探测 / 错误分类仍复用只读路径的唯一实现**：
/// `td_probe_schema_version()` + `td_market_db_reason()`（`apps/webui/td_read_db.{h,cpp}`），
/// 等锁档取只读路径的 200 ms（ADR 0073 决策 2）而不是 SQLite 默认的 0。
[[nodiscard]] MarketDbHandle open_market_db(const std::string& path) {
    MarketDbHandle handle;
    std::error_code error_code;
    if (path.empty() || !std::filesystem::exists(std::filesystem::path(path), error_code)) {
        handle.reason = kTdMarketReasonNotFound;
        handle.error = "market db not found";
        return handle;
    }
    try {
        handle.db =
            std::make_unique<SQLite::Database>(path, SQLite::OPEN_READONLY, kTdReadBusyTimeoutMs);
        int probe_error_code = 0;
        const TdSchemaProbeOutcome probe = td_probe_schema_version(
            handle.db->getHandle(), marketstore::kMarketSchemaVersion, &probe_error_code);
        if (probe == TdSchemaProbeOutcome::Mismatch) {
            handle.db.reset();
            handle.reason = kTdMarketReasonSchemaMismatch;
            handle.error = "market schema version mismatch";
            return handle;
        }
        if (probe == TdSchemaProbeOutcome::Failed) {
            const char* reason = td_market_db_reason(probe_error_code);
            handle.db.reset();
            handle.reason = reason != nullptr ? reason : kTdMarketReasonOpenFailed;
            handle.error = "market schema version probe failed";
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
        result.error = "batch mode token unknown";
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
        // gateway 推导的唯一实现在存储层（CLI 的 provider_gateway_for() 是同一份的别名）。
        const std::string gateway = marketstore::import_provider_gateway(batch.provider);
        const marketstore::InstrumentImportSummary summary = marketstore::plan_instrument_import(
            *market.db, staged.rows, *mode, gateway, marketstore::instrument_import_today_days());
        result.preview = marketstore::instrument_import_summary_json(summary);
        result.preview["market_version"] = marketstore::market_version_token(*market.db);
        result.preview["computed_at"] = marketstore::import_utc_now_iso8601();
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

/// 合成批次 `failure_json`（CLI 的 `provider_failure_json()` 形状的子集：code / message /
/// retryable；没有 `provider_status`，因为这里的分支都是**本地**不可判/异常结论，不走上游码）。
///
/// `retryable` 与 CLI 的 `classify_provider_status()` 口径一致：只有 `rate_limited` 是
/// 「同一请求稍后可重试」；`provider_unreachable` 在 CLI 侧也是 false（要让运维先修连通性，
/// 不是自动重试的语义）。
[[nodiscard]] nlohmann::json fetch_failure_json(ImportBatchFailure failure,
                                                std::string_view message) {
    const bool retryable = failure == ImportBatchFailure::RateLimited;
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

/// 端点结论是否属于「请求被拒 / 确定失败」的客户端侧 4xx 类（审计日志级别用）。
[[nodiscard]] bool is_client_side_failure(ImportEndpointStatus status) noexcept {
    switch (status) {
        case ImportEndpointStatus::BadRequest:
        case ImportEndpointStatus::InvalidImportRequest:
        case ImportEndpointStatus::InvalidBatchState:
        case ImportEndpointStatus::InvalidProvider:
        case ImportEndpointStatus::NotFound:
        case ImportEndpointStatus::NotOwned:
        case ImportEndpointStatus::ProviderNotConfigured:
        case ImportEndpointStatus::BatchBusy:
        case ImportEndpointStatus::PreviewStale:
        case ImportEndpointStatus::ProviderSpawnFailed:
            return true;
        case ImportEndpointStatus::Ok:
        case ImportEndpointStatus::Accepted:
        case ImportEndpointStatus::StagingUnavailable:
        case ImportEndpointStatus::StoreUnavailable:
        case ImportEndpointStatus::CommitRolledBack:
        case ImportEndpointStatus::CommitUnconfirmed:
        case ImportEndpointStatus::CommitUnconfirmedNoExit:
        case ImportEndpointStatus::DiscardFailed:
        case ImportEndpointStatus::ProviderConfigFailed:
        case ImportEndpointStatus::InternalError:
            return false;
    }
    return false;
}

/// 写端点（创建 / 提交 / 取消）的失败审计日志（契约 §2.12.5 末段：批次号、提供商、模式、
/// 操作人、机器码）。
///
/// 成功分支各自记一条 INFO（带计数）；失败统一在这里记一条：4xx 类记 WARN、其余记 ERROR。
/// 400「请求体非法」没有契约机器码，日志侧用 `bad_request` 归类词（**不是**契约 code）。
/// 这里只记结论码 / 原因码，不把上游诊断文本塞进引号值——避免 `error="… | k=v"` 的嵌套
/// 形态（review-checklist §2.6）。
void log_write_failure(std::string_view operation,
                       const ImportEndpointResult& result,
                       std::int64_t batch_id,
                       std::string_view provider,
                       std::string_view mode,
                       std::string_view user) {
    const std::string code = result.body.is_object()
                                 ? result.body.value("code", std::string("bad_request"))
                                 : std::string("bad_request");
    const std::string reason =
        result.body.is_object() ? result.body.value("reason", std::string()) : std::string();
    const bool rejected = is_client_side_failure(result.status);
    if (reason.empty()) {
        if (rejected) {
            SPDLOG_WARN(
                "data import {} rejected | batch_id={} provider={} mode={} user={} "
                "code={}",
                operation, batch_id, provider, mode, user, code);
        } else {
            SPDLOG_ERROR(
                "data import {} failed | batch_id={} provider={} mode={} user={} "
                "code={}",
                operation, batch_id, provider, mode, user, code);
        }
        return;
    }
    if (rejected) {
        SPDLOG_WARN(
            "data import {} rejected | batch_id={} provider={} mode={} user={} code={} "
            "reason={}",
            operation, batch_id, provider, mode, user, code, reason);
    } else {
        SPDLOG_ERROR(
            "data import {} failed | batch_id={} provider={} mode={} user={} code={} "
            "reason={}",
            operation, batch_id, provider, mode, user, code, reason);
    }
}

}  // namespace

const std::vector<ImportProvider>& import_provider_catalog() {
    static const std::vector<ImportProvider> catalog = [] {
        ImportProvider gm;
        gm.id = std::string(kProviderGm);
        gm.name = "掘金量化";
        gm.product_classes = {std::string(marketstore::kImportProductClassFutures),
                              std::string(marketstore::kImportProductClassOption),
                              std::string(marketstore::kImportProductClassEquity),
                              std::string(marketstore::kImportProductClassFund),
                              std::string(marketstore::kImportProductClassBond)};
        // 禁用品类及原因（契约 rest §2.12.1）：`reason` 是英文短句、只陈述真实原因——
        // 指数本期不纳入导入范围；概念板块在平台品类字典里没有对应值。
        // 旧文案「没有合约语义字段」已被 #843 真机探针推翻（证券行同时有 price_tick 与
        // multiplier），不得复活。
        gm.disabled_product_classes = {
            DisabledProductClass{"index", "not imported in this release"},
            DisabledProductClass{"concept", "no matching product class value"},
        };
        gm.exchanges = import_exchanges();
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
    } catch (const std::exception&) {
        SPDLOG_WARN(
            "data import provider config unreadable | user={} provider={} "
            "code=provider_not_configured",
            operator_name, request.provider);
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
    const ImportCreateBatchOutcome created = store_->create_batch(
        request.provider, request.mode_token, request.request_json, operator_name);
    if (created.status != ImportStoreStatus::Ok) {
        SPDLOG_WARN(
            "data import create rejected | user={} provider={} mode={} "
            "code=staging_unavailable reason={}",
            operator_name, request.provider, request.mode_token,
            import_store_reason(created.status));
        done(staging_unavailable_result(created.status));
        return;
    }
    if (!executable_ready(options_.provider_executable)) {
        const ImportMarkFailedOutcome marked = store_->mark_failed(
            created.batch_id, fetch_failure_json(ImportBatchFailure::InternalError,
                                                 "provider process failed to start"));
        if (marked.status != ImportStoreStatus::Ok) {
            SPDLOG_ERROR("data import fetch failure record failed | batch_id={} reason={}",
                         created.batch_id, import_store_reason(marked.status));
        }
        SPDLOG_ERROR(
            "data import provider spawn failed | batch_id={} provider={} mode={} user={} "
            "code=provider_spawn_failed executable=\"{}\"",
            created.batch_id, request.provider, request.mode_token, operator_name,
            options_.provider_executable.string());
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
        const ImportMarkFailedOutcome marked = store_->mark_failed(
            created.batch_id,
            fetch_failure_json(ImportBatchFailure::InternalError, "command runner is stopped"));
        if (marked.status != ImportStoreStatus::Ok) {
            SPDLOG_ERROR("data import fetch failure record failed | batch_id={} reason={}",
                         created.batch_id, import_store_reason(marked.status));
        }
        SPDLOG_ERROR(
            "data import provider spawn failed | batch_id={} provider={} mode={} user={} "
            "code=provider_spawn_failed reason=runner_stopped",
            created.batch_id, request.provider, request.mode_token, operator_name);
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

void DataImportService::list_batches(std::string limit, std::string operator_name, Done done) {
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
    // 属主过滤在存储层 SQL 内完成，`limit` 因此在过滤之后生效（契约 §2.12.3）。
    const ImportListBatchesOutcome listed = store_->list_batches(parsed_limit, operator_name);
    if (listed.status != ImportStoreStatus::Ok) {
        SPDLOG_WARN("data import list failed | code=staging_unavailable reason={}",
                    import_store_reason(listed.status));
        done(staging_unavailable_result(listed.status));
        return;
    }
    nlohmann::json batches = nlohmann::json::array();
    for (const ImportBatchRow& batch : listed.batches) {
        batches.push_back(list_item_json(batch));
    }
    done(make_result(ImportEndpointStatus::Ok, nlohmann::json{{"batches", std::move(batches)}}));
}

void DataImportService::get_batch(std::string batch_id, std::string operator_name, Done done) {
    const std::optional<std::int64_t> id = parse_batch_id(batch_id);
    if (!id.has_value()) {
        done(batch_not_found_result());
        return;
    }
    respond_batch_detail(*id, std::move(operator_name), std::move(done), true);
}

void DataImportService::respond_batch_detail(std::int64_t batch_id,
                                             std::string operator_name,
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
    // 属主判定先于「结果未确认」核对与预览重算（契约 §2.12.3：非属主拿不到批次状态 / 预览，
    // 也永远不会触发子进程）。
    if (!batch_is_owned_by(batch, operator_name)) {
        SPDLOG_WARN("data import detail rejected | batch_id={} user={} code=batch_not_owned",
                    batch_id, operator_name);
        done(batch_not_owned_result());
        return;
    }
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
            SPDLOG_ERROR("data import preview failed | batch_id={} mode={}", batch.batch_id,
                         batch.mode);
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
        // 成功路径由子进程自己写 ready（#819）；dzweb 在这里补做契约要求的一件事：
        // **解析导入工具 stdout 的跳过统计并落库**（#857）。解析失败不让批次变失败——
        // 取数本身已成功，只丢这次的回看统计并留审计线索。
        const std::optional<nlohmann::json> output = parse_command_output(outcome);
        if (!output.has_value()) {
            SPDLOG_WARN(
                "data import fetch output unparsable | batch_id={} "
                "detail=\"skipped stats not recorded\"",
                batch_id);
            return;
        }
        const nlohmann::json skipped_node =
            output->contains("skipped") ? output->at("skipped") : nlohmann::json::object();
        const marketstore::ImportSkipCounts skipped =
            marketstore::parse_instrument_import_skipped(skipped_node);
        const ImportRecordSkippedOutcome recorded =
            store_->record_skipped(batch_id, marketstore::instrument_import_skipped_text(skipped));
        if (recorded.status != ImportStoreStatus::Ok) {
            SPDLOG_WARN("data import skipped stats record failed | batch_id={} reason={}", batch_id,
                        import_store_reason(recorded.status));
        } else if (!recorded.changed) {
            SPDLOG_WARN("data import skipped stats batch missing | batch_id={}", batch_id);
        }
        SPDLOG_INFO("data import fetch finished | batch_id={} status=ready skip_reasons={}",
                    batch_id, skipped.size());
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
        SPDLOG_ERROR("data import fetch failure record failed | batch_id={} reason={}", batch_id,
                     import_store_reason(marked.status));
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
        SPDLOG_WARN("data import commit rejected | user={} code=batch_not_found", operator_name);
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
        SPDLOG_WARN(
            "data import commit rejected | batch_id={} user={} code=staging_unavailable "
            "reason={}",
            *id, operator_name, import_store_reason(loaded.status));
        done(staging_unavailable_result(loaded.status));
        return;
    }
    if (!loaded.batch.has_value()) {
        SPDLOG_WARN("data import commit rejected | batch_id={} user={} code=batch_not_found", *id,
                    operator_name);
        done(batch_not_found_result());
        return;
    }
    const ImportBatchRow batch = *loaded.batch;
    // 失败审计日志的唯一出口：finish_* 只负责结论映射，这里统一记一条（含批次号 / 提供商 /
    // 模式 / 操作人 / 机器码）。成功分支在 finish_* 内各自记一条带计数的 INFO。
    auto done_holder = std::make_shared<Done>(std::move(done));
    const auto respond = [batch_id_value = *id, provider = batch.provider, mode = batch.mode,
                          operator_name, done_holder](ImportEndpointResult result) {
        if (result.status != ImportEndpointStatus::Ok) {
            log_write_failure("commit", result, batch_id_value, provider, mode, operator_name);
        }
        (*done_holder)(std::move(result));
    };
    // ---- 属主判定先于状态机与版本校验（契约 §2.12.4：非属主一律 403，不进入状态机、
    // 不重算库版本、不 spawn 子进程）----
    if (!batch_is_owned_by(batch, operator_name)) {
        respond(batch_not_owned_result());
        return;
    }
    // ---- 状态判定先于版本校验（契约 §2.12.4：committed 幂等、不要求令牌）----
    if (batch.status == marketstore::kImportBatchStatusCommitted) {
        SPDLOG_INFO("data import commit replay | batch_id={} provider={} mode={} user={}", *id,
                    batch.provider, batch.mode, operator_name);
        respond(committed_result(batch));
        return;
    }
    if (batch.status == marketstore::kImportBatchStatusFetching ||
        batch.status == marketstore::kImportBatchStatusCommitting) {
        respond(batch_busy_result(batch.status));
        return;
    }
    if (batch.status != marketstore::kImportBatchStatusReady) {
        respond(invalid_batch_state_result());
        return;
    }
    // ---- 版本重算：与预览令牌比对（过期 → 确定失败、未写库）----
    const MarketVersionBuild version =
        current_market_version(options_.market_db_path ? options_.market_db_path() : std::string());
    if (version.status != ImportEndpointStatus::Ok) {
        respond(store_unavailable_result(version.reason));
        return;
    }
    if (version.version != *market_version) {
        respond(preview_stale_result());
        return;
    }
    ImportCommandSpec spec;
    spec.argv = {options_.provider_executable.string(),
                 "commit",
                 "--batch-id",
                 std::to_string(*id),
                 "--market-version",
                 *market_version};
    spec.timeout = kImportControlRunnerTimeout;
    const std::uint64_t job =
        submitter_(std::move(spec), [this, id = *id, provider = batch.provider, mode = batch.mode,
                                     operator_name, respond](ImportCommandOutcome outcome) {
            finish_commit(id, provider, mode, operator_name, outcome, respond);
        });
    if (job == 0) {
        // runner 已停止（关停窗口）：子进程没跑起来 = 没有退出码的不可判形态（契约 §2.12.4
        // 的 500 行），保守按「结果未确认」回。
        ImportCommandOutcome stopped;
        stopped.kind = ImportCommandOutcome::Kind::StartFailed;
        finish_commit(*id, batch.provider, batch.mode, operator_name, stopped, respond);
    }
}

void DataImportService::finish_commit(std::int64_t batch_id,
                                      std::string provider,
                                      std::string mode,
                                      const std::string& operator_name,
                                      const ImportCommandOutcome& outcome,
                                      Done done) {
    if (outcome.kind == ImportCommandOutcome::Kind::Canceled) {
        SPDLOG_WARN("data import commit canceled | batch_id={} provider={} mode={} user={}",
                    batch_id, provider, mode, operator_name);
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
    // 「结果未确认」必须留下可核对痕迹（契约 §2.12.3：结果未确认时 batch.failure 也有值；
    // §2.12.4：下一次读详情或 gc 时核对）——CLI 在超时 / 被杀路径上来不及写分类，dzweb 补记
    // `failure.code=commit_unconfirmed`，才会触发读详情的 gc 核对。
    const auto record_unconfirmed = [this, batch_id](std::string_view detail) {
        const ImportMarkFailedOutcome marked = store_->mark_unconfirmed(
            batch_id, fetch_failure_json(ImportBatchFailure::CommitUnconfirmed, detail));
        if (marked.status != ImportStoreStatus::Ok) {
            SPDLOG_ERROR("data import commit unconfirmed record failed | batch_id={} reason={}",
                         batch_id, import_store_reason(marked.status));
        } else if (!marked.changed) {
            SPDLOG_WARN(
                "data import commit unconfirmed record skipped | batch_id={} "
                "state=\"not_committing\"",
                batch_id);
        }
    };
    if (outcome.kind == ImportCommandOutcome::Kind::TimedOut) {
        // 超时 = 提交已发起但没拿到结论：不得说成功、不得自动重试（契约 §2.12.4）。
        record_unconfirmed("commit command timed out in the runner");
        done(commit_unconfirmed_result(false));
        return;
    }
    if (outcome.kind == ImportCommandOutcome::Kind::StartFailed) {
        record_unconfirmed("commit command failed to start");
        done(commit_unconfirmed_result(true));
        return;
    }
    if (outcome.exit_code == marketstore::kImportExitOk) {
        const std::optional<nlohmann::json> output = parse_command_output(outcome);
        if (output.has_value() && output->contains("summary") && output->contains("status") &&
            (*output)["status"] == "committed") {
            const nlohmann::json& summary = (*output)["summary"];
            SPDLOG_INFO(
                "data import commit ok | batch_id={} provider={} mode={} user={} "
                "insert={} fill={} unchanged={} reject={}",
                batch_id, provider, mode, operator_name, summary_count(summary, "insert"),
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
            SPDLOG_INFO(
                "data import commit ok | batch_id={} provider={} mode={} user={} "
                "recovered=committed",
                batch_id, provider, mode, operator_name);
            done(*replayed);
            return;
        }
        record_unconfirmed("commit output unparsable and batch not committed");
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
            done(commit_rolled_back_result());
            return;
        case marketstore::kImportExitCommitUnconfirmed:
            // CLI 自己已写 failure.code=commit_unconfirmed（无需补记）。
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
        SPDLOG_INFO(
            "data import commit ok | batch_id={} provider={} mode={} user={} "
            "recovered=committed",
            batch_id, provider, mode, operator_name);
        done(*replayed);
        return;
    }
    record_unconfirmed("commit exited with undecidable code " + std::to_string(outcome.exit_code));
    done(commit_unconfirmed_result(false));
}

void DataImportService::cancel(std::string batch_id, std::string operator_name, Done done) {
    const std::optional<std::int64_t> id = parse_batch_id(batch_id);
    if (!id.has_value()) {
        SPDLOG_WARN("data import cancel rejected | user={} code=batch_not_found", operator_name);
        done(batch_not_found_result());
        return;
    }
    const ImportLoadBatchOutcome loaded = store_->load_batch(*id);
    if (loaded.status != ImportStoreStatus::Ok) {
        SPDLOG_WARN(
            "data import cancel rejected | batch_id={} user={} code=staging_unavailable "
            "reason={}",
            *id, operator_name, import_store_reason(loaded.status));
        done(staging_unavailable_result(loaded.status));
        return;
    }
    if (!loaded.batch.has_value()) {
        SPDLOG_WARN("data import cancel rejected | batch_id={} user={} code=batch_not_found", *id,
                    operator_name);
        done(batch_not_found_result());
        return;
    }
    const ImportBatchRow batch = *loaded.batch;
    auto done_holder = std::make_shared<Done>(std::move(done));
    const auto respond = [this, batch_id_value = *id, provider = batch.provider, mode = batch.mode,
                          operator_name, done_holder](ImportEndpointResult result) {
        if (result.status != ImportEndpointStatus::Ok) {
            log_write_failure("cancel", result, batch_id_value, provider, mode, operator_name);
        }
        (*done_holder)(std::move(result));
    };
    // ---- 属主判定先于状态机（契约 §2.12.5：非属主一律 403，不进入状态机、不删任何行、
    // 不 spawn 子进程）----
    if (!batch_is_owned_by(batch, operator_name)) {
        respond(batch_not_owned_result());
        return;
    }
    if (batch.status == marketstore::kImportBatchStatusCommitted) {
        respond(invalid_batch_state_result());
        return;
    }
    if (batch.status == marketstore::kImportBatchStatusFetching ||
        batch.status == marketstore::kImportBatchStatusCommitting) {
        respond(batch_busy_result(batch.status));
        return;
    }
    // ready / failed / discarded / abandoned：交给 CLI 统一清理（discarded / abandoned 幂等，
    // 仍会清掉可能残留的暂存行；契约 §2.12.5）。
    ImportCommandSpec spec;
    spec.argv = {options_.provider_executable.string(), "discard", "--batch-id",
                 std::to_string(*id)};
    spec.timeout = kImportControlRunnerTimeout;
    const std::uint64_t job =
        submitter_(std::move(spec), [this, id = *id, provider = batch.provider, mode = batch.mode,
                                     operator_name, respond](ImportCommandOutcome outcome) {
            finish_cancel(id, provider, mode, operator_name, outcome, respond);
        });
    if (job == 0) {
        ImportCommandOutcome stopped;
        stopped.kind = ImportCommandOutcome::Kind::StartFailed;
        finish_cancel(*id, batch.provider, batch.mode, operator_name, stopped, respond);
    }
}

void DataImportService::finish_cancel(std::int64_t batch_id,
                                      std::string provider,
                                      std::string mode,
                                      const std::string& operator_name,
                                      const ImportCommandOutcome& outcome,
                                      Done done) {
    if (outcome.kind == ImportCommandOutcome::Kind::Canceled) {
        SPDLOG_WARN("data import cancel canceled | batch_id={} provider={} mode={} user={}",
                    batch_id, provider, mode, operator_name);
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
            SPDLOG_INFO(
                "data import cancel ok | batch_id={} provider={} mode={} user={} "
                "discarded_rows={}",
                batch_id, provider, mode, operator_name, discarded_rows);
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
            SPDLOG_INFO(
                "data import cancel ok | batch_id={} provider={} mode={} user={} "
                "recovered=discarded",
                batch_id, provider, mode, operator_name);
            done(*replayed);
            return;
        }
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
            if (std::optional<ImportEndpointResult> replayed = replay_if_discarded();
                replayed.has_value()) {
                done(*replayed);
                return;
            }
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
            done(discard_failed_result());
            return;
        default:
            break;
    }
    done(discard_failed_result());
}

// ------------------------------------------------------------------
// 提供商配置（契约 §2.12.1）：读投影 / 写 merge + 校验 + 原子落盘
// ------------------------------------------------------------------

std::filesystem::path DataImportService::provider_config_path() const {
    // 路径规则（文件名）只在配置模块定义，本服务不另拼
    return dztrader::platform::data_provider_config_path(options_.configs_dir);
}

void DataImportService::list_providers(Done done) {
    // 缺失自愈：文件不存在时模块先生成默认值再返回（AGENTS §一.6）；#819 的 dzdp_gm
    // fetch 走同一入口，两边对默认值的口径因此不可能漂移。
    std::optional<dztrader::platform::DataProviderConfig> config;
    std::optional<std::string> read_error;
    try {
        config = dztrader::platform::load_or_create_data_provider_config(provider_config_path());
    } catch (const std::exception& error) {
        // 非法即失败（不静默回落默认值）：凭据是运维资产，静默清空比明确报错更危险。
        // 但端点本身不失败——损坏只体现在每个条目的 status/config_error 上（契约
        // §2.12.1：「配置损坏」与「未配置」是两个状态，前者不回落默认值），整页仍可用
        // 于查看其它提供商与定位原因。模块保证异常消息只含路径与稳定原因码、不含 token。
        SPDLOG_ERROR("data provider config unreadable | detail=\"{}\"", error.what());
        read_error = error.what();
    }
    // 每个目录项按自己的提供商投影：config 只投影给 config.provider == id 的那一行（契约
    // §2.12.1「按提供商隔离」）。值级非法（如 endpoint 形态不对）原样投影，由 PUT 的保存
    // 校验拦截——若这里也判失败，页面就没有表单可用于修正手改坏的配置。
    // 空目录（未来）自然投影成 {"providers":[]}，不是错误。
    nlohmann::json providers = nlohmann::json::array();
    for (const ImportProvider& provider : import_provider_catalog()) {
        if (read_error.has_value()) {
            providers.push_back(
                provider_view_json(provider, ImportProviderStatus::Corrupt, nullptr, *read_error));
            continue;
        }
        const ImportProviderStatus status = provider_status_of(provider, *config);
        providers.push_back(provider_view_json(
            provider, status, status == ImportProviderStatus::Configured ? &*config : nullptr,
            std::string{}));
    }
    done(
        make_result(ImportEndpointStatus::Ok, nlohmann::json{{"providers", std::move(providers)}}));
}

void DataImportService::update_provider(std::string provider_id,
                                        std::string request_body,
                                        std::string operator_name,
                                        Done done) {
    const ImportProvider* provider = find_import_provider(provider_id);
    if (provider == nullptr) {
        SPDLOG_WARN("data provider config rejected | user={} provider={} code=invalid_provider",
                    operator_name, provider_id);
        done(invalid_provider_result());
        return;
    }
    dztrader::platform::DataProviderConfig current;
    try {
        if (std::filesystem::exists(provider_config_path())) {
            current =
                dztrader::platform::load_or_create_data_provider_config(provider_config_path());
        } else {
            // 文件缺失时用内存默认值做 merge 基准，**不**在这里落盘：被拒绝的 PUT
            // （400 / 403）不应把运维资产从「无文件」变成「默认文件」。文件由成功的
            // 保存或 GET（缺失自愈）创建。
            current = dztrader::platform::default_data_provider_config();
        }
    } catch (const std::exception& read_error) {
        SPDLOG_ERROR("data provider config unreadable | provider={} detail=\"{}\"", provider_id,
                     read_error.what());
        done(provider_config_failed_result());
        return;
    }
    std::optional<dztrader::platform::DataProviderConfig> merged =
        merge_provider_config_patch(current, request_body);
    if (!merged.has_value()) {
        SPDLOG_WARN("data provider config rejected | user={} provider={} reason=bad_request",
                    operator_name, provider_id);
        done(bad_request_result());
        return;
    }
    // provider 由路径决定（配置文件里该字段必须与文件名对应）：PUT 顺带把旧文件里写错的
    // provider 归一到目录 id，不因一个冗余字段拒绝一次合法保存。
    merged->provider = provider->id;
    if (const char* problem = dztrader::platform::data_provider_config_save_problem(*merged);
        problem != nullptr) {
        SPDLOG_WARN(
            "data provider config rejected | user={} provider={} reason={} code=bad_request",
            operator_name, provider_id, problem);
        done(bad_request_result());
        return;
    }
    try {
        dztrader::platform::save_data_provider_config(provider_config_path(), *merged);
    } catch (const std::exception& save_error) {
        // 原子写：失败时旧配置保持不变（契约 §2.12.1「确定失败」）
        SPDLOG_ERROR("data provider config save failed | provider={} detail=\"{}\"", provider_id,
                     save_error.what());
        done(provider_config_failed_result());
        return;
    }
    // 审计日志只记提供商标识与操作人：token 与 endpoint 都不进日志（endpoint 不是凭据，
    // 但也没有排查价值，保持最小面）
    SPDLOG_INFO("data provider config updated | user={} provider={}", operator_name, provider_id);
    // 保存校验保证 token 非空、endpoint 合法，故成功保存后状态恒为 configured（契约
    // §2.12.1；服务端回读事实，前端不自行推导）。
    done(make_result(
        ImportEndpointStatus::Ok,
        nlohmann::json{{"ok", true},
                       {"config", dztrader::platform::data_provider_config_safe_json(*merged)},
                       {"status", provider_status_text(ImportProviderStatus::Configured)}}));
}

}  // namespace dztrader::webui
