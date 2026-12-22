#include "strategy_controller.h"

#include "strategy_config.h"
#include "strategy_files.h"

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <dztrader/core/path.h>
#include <dztrader/io/strategy_io_limit.h>
#include <dztrader/platform/strategy_register.h>
#include <magic_enum/magic_enum.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dztrader::webui {
namespace {

/// 预校验 code → 契约 rest §2.14 错误表的人类可读 error 文本。
std::string strategy_error_message(const std::string& code) {
    if (code == "invalid_strategy_id") {
        return "invalid strategy id";
    }
    if (code == "invalid_strategy_entry") {
        return "invalid strategy entry";
    }
    if (code == "entry_not_executable") {
        return "entry not executable";
    }
    if (code == "md_source_not_registered") {
        return "md source not registered";
    }
    if (code == "python_not_executable") {
        return "python not executable";
    }
    return "invalid strategy entry";
}

/// 取目标策略条目的配置（category=="strategy" 唯一判据）；非策略或不存在返回 nullopt。
std::optional<nlohmann::json> strategy_target_config(const ProcessMirror* mirror,
                                                     const std::string& id) {
    if (mirror == nullptr) {
        return std::nullopt;
    }
    const auto config = mirror->get_process_config(id);
    if (!config.has_value() || !platform::is_strategy_process_config(*config)) {
        return std::nullopt;
    }
    return config;
}

/// 目标是否为进程镜像中已注册的策略条目（category=="strategy" 唯一判据）。
bool is_strategy_target(const ProcessMirror* mirror, const std::string& id) {
    return strategy_target_config(mirror, id).has_value();
}

/// 目标进程实时 state（契约 rest §2.14）：status 缺失 / 非对象 / state 缺失或非字符串
/// 一律按 "Stopped"；strategy_item_json / save_config / console_input 三处共用。
std::string strategy_status_state(const ProcessMirror* mirror, const std::string& id) {
    if (mirror != nullptr) {
        if (const auto status = mirror->get_status_json(id);
            status.has_value() && status->is_object()) {
            if (const auto it = status->find("state"); it != status->end() && it->is_string()) {
                return it->get<std::string>();
            }
        }
    }
    return "Stopped";
}

/// 组装 GET /api/strategies 的单个 item：配置字段（不含 display_name）+ 实时状态字段。
nlohmann::json strategy_item_json(const std::string& name,
                                  const nlohmann::json& config,
                                  const ProcessMirror* mirror) {
    nlohmann::json item = nlohmann::json::object();
    item["category"] = "strategy";
    // name 即 process_config 镜像 key（master 只写入由 exe 派生的策略 ID，契约 rest §2.14）。
    item["name"] = name;
    const std::string exe = strategy_json_string(config, "exe");
    item["exe"] = exe;
    // kind 为派生值（契约 rest §2.14）：镜像配置是 master 写入的权威值（携带派生 kind）；
    // 镜像缺失/非字符串/空时由 exe 兜底派生，避免输出空 kind。
    std::string kind = strategy_json_string(config, "kind");
    if (kind.empty()) {
        kind = platform::infer_strategy_kind(exe);
    }
    item["kind"] = kind;
    item["md_source"] = strategy_json_string(config, "md_source");
    item["work_dir"] = strategy_json_string(config, "work_dir");

    const auto args_it = config.find("args");
    item["args"] = args_it != config.end() ? *args_it : nlohmann::json::array();
    const auto env_it = config.find("env");
    item["env"] = env_it != config.end() ? *env_it : nlohmann::json::object();
    const auto restart_it = config.find("restart");
    item["restart"] =
        restart_it != config.end()
            ? *restart_it
            : nlohmann::json{{"enabled", false}, {"max_attempts", 0}, {"backoff_sec", 5}};
    const auto enabled_it = config.find("enabled");
    item["enabled"] =
        (enabled_it != config.end() && enabled_it->is_boolean()) ? enabled_it->get<bool>() : false;
    for (const char* field : {"python", "config_path", "readme_path", "logs_dir"}) {
        const auto it = config.find(field);
        if (it != config.end() && !it->is_null()) {
            item[field] = *it;
        }
    }

    // 实时状态：取 process_status 镜像；无条目时默认 Stopped / pid=0 /
    // restart_pending=false / message=""（契约 rest §2.14）。
    item["state"] = strategy_status_state(mirror, name);
    item["pid"] = 0;
    item["restart_pending"] = false;
    item["message"] = "";
    if (mirror != nullptr) {
        if (const auto status = mirror->get_status_json(name);
            status.has_value() && status->is_object()) {
            if (status->contains("pid") && (*status)["pid"].is_number_integer()) {
                item["pid"] = (*status)["pid"];
            }
            if (status->contains("restart_pending") && (*status)["restart_pending"].is_boolean()) {
                item["restart_pending"] = (*status)["restart_pending"].get<bool>();
            }
            if (status->contains("message") && (*status)["message"].is_string()) {
                item["message"] = (*status)["message"].get<std::string>();
            }
        }
    }
    return item;
}

/// 策略控制台保留配置四字段（契约 rest §2.14 / 契约 process「strategy_console 配置段」）：
/// 全部必填且为正整数；bool / float / string / null / ≤0 / 缺字段均非法。
constexpr const char* kConsoleConfigFields[] = {"max_rows_per_strategy", "max_age_days",
                                                "max_total_rows", "cleanup_interval_sec"};

/// 从 PUT /api/strategy-console/config 请求体提取全量四字段对象。
/// 仅提取四字段（忽略额外键）；任一字段缺失、非整数、≤0 或超 INT_MAX 返回 false
/// （与 master 四字段 int 上限一致，避免明显非法值先 200 再经 WS 异步拒绝）。
bool extract_console_config(const nlohmann::json& body, nlohmann::json& out) {
    out = nlohmann::json::object();
    for (const char* key : kConsoleConfigFields) {
        const auto it = body.find(key);
        if (it == body.end() || !it->is_number_integer()) {
            return false;
        }
        if (it->is_number_unsigned()) {
            const auto value = it->get<uint64_t>();
            if (value == 0 || value > static_cast<uint64_t>(std::numeric_limits<int>::max())) {
                return false;
            }
            out[key] = static_cast<int64_t>(value);
        } else {
            const auto value = it->get<int64_t>();
            if (value <= 0 || value > std::numeric_limits<int>::max()) {
                return false;
            }
            out[key] = value;
        }
    }
    return true;
}

}  // namespace

StrategyCtrl::StrategyCtrl(
    std::shared_ptr<Repository> repo,
    std::shared_ptr<ShmWriter> shm_writer,
    std::shared_ptr<ProcessMirror> process_mirror,
    StrategyDomainService& strategy_domain,
    StrategyIoQueryService::DbPathProvider strategy_db_path,
    std::function<void(const std::string&, const std::string&)> strategy_input_echo)
    : ControllerBase(std::move(repo)),
      shm_writer_(std::move(shm_writer)),
      process_mirror_(std::move(process_mirror)),
      strategy_domain_(strategy_domain),
      strategy_io_query_(std::move(strategy_db_path)),
      strategy_input_echo_(std::move(strategy_input_echo)) {}

// ---------------------------------------------------------------------------
// GET /api/strategies（任意已认证用户；契约 rest §2.14）
// ---------------------------------------------------------------------------
void StrategyCtrl::list(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    (void)req;  // 认证由 JWT advice 处理；本端点不要求 admin
    std::vector<std::pair<std::string, nlohmann::json>> entries;
    if (process_mirror_) {
        if (const auto configs = process_mirror_->get_all_process_configs();
            configs.has_value() && configs->is_object()) {
            for (auto it = configs->begin(); it != configs->end(); ++it) {
                const auto& cfg = it.value();
                if (!cfg.is_object()) {
                    continue;
                }
                const auto category = cfg.find("category");
                if (category == cfg.end() || !category->is_string() ||
                    category->get<std::string>() != "strategy") {
                    continue;  // 仅策略条目（category=="strategy"）
                }
                entries.emplace_back(it.key(), cfg);
            }
        }
    }
    std::sort(entries.begin(), entries.end(),
              [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
    nlohmann::json items = nlohmann::json::array();
    for (const auto& [name, config] : entries) {
        items.push_back(strategy_item_json(name, config, process_mirror_.get()));
    }
    callback(json_response(drogon::k200OK, nlohmann::json{{"items", std::move(items)}}));
}

// ---------------------------------------------------------------------------
// POST /api/strategies（admin；契约 rest §2.14）
// ---------------------------------------------------------------------------
void StrategyCtrl::create(const drogon::HttpRequestPtr& req,
                          std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        callback(error_with_code(drogon::k400BadRequest, "invalid json", "invalid_json"));
        return;
    }
    if (!body.is_object()) {
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }

    // 镜像预检（md_source 已注册 = process_config 存在、非策略条目、名称以 dzmd_ 开头）；
    // 业务规则唯一真相源 = platform::validate_strategy_register_entry。
    platform::StrategyEntryContext ctx;
    ctx.configs_dir = dztrader::paths::configs();
    ctx.md_source_registered = [mirror = process_mirror_](const std::string& source) {
        if (!source.starts_with("dzmd_") || !mirror) {
            return false;
        }
        const auto config = mirror->get_process_config(source);
        if (!config.has_value() || !config->is_object()) {
            return false;
        }
        const auto category = config->find("category");
        if (category != config->end() && category->is_string() &&
            category->get<std::string>() == "strategy") {
            return false;
        }
        return true;
    };
    const platform::StrategyEntryValidation validation =
        platform::validate_strategy_register_entry(body, ctx);
    if (!validation.ok()) {
        const std::string code = validation.code.value_or("invalid_strategy_entry");
        SPDLOG_WARN("strategy register rejected | code={} error=\"{}\"", code, validation.error);
        callback(error_with_code(drogon::k400BadRequest, strategy_error_message(code), code));
        return;
    }
    // 重名预检按 ASCII 小写比较（策略 ID 与进程实例共用键空间），对镜像全量条目的 key 查重。
    if (process_mirror_) {
        const std::string lookup = platform::strategy_id_lookup_key(validation.name);
        if (const auto configs = process_mirror_->get_all_process_configs();
            configs.has_value() && configs->is_object()) {
            for (auto it = configs->begin(); it != configs->end(); ++it) {
                if (platform::strategy_id_lookup_key(it.key()) == lookup) {
                    callback(error_with_code(drogon::k409Conflict, "strategy exists",
                                             "strategy_exists"));
                    return;
                }
            }
        }
    }
    if (!shm_writer_ || !shm_writer_->is_ready()) {
        SPDLOG_WARN("strategy register rejected | reason=writer_not_ready name={}",
                    validation.name);
        callback(error_response(drogon::k503ServiceUnavailable, "shm writer not available"));
        return;
    }

    std::string user_id;
    if (req->getAttributes()->find("user_id")) {
        user_id = req->getAttributes()->get<std::string>("user_id");
    }
    const int64_t request_id = strategy_domain_.create_request(user_id);
    if (!shm_writer_->write_strategy_register_req(request_id, body)) {
        strategy_domain_.cancel_request(request_id);  // 写帧失败不残留 pending
        SPDLOG_ERROR("strategy register write failed | request_id={} name={}", request_id,
                     validation.name);
        callback(error_response(drogon::k503ServiceUnavailable, "shm write failed"));
        return;
    }
    SPDLOG_INFO("strategy register requested | request_id={} name={} user={}", request_id,
                validation.name, user_id);
    callback(json_response(drogon::k202Accepted, nlohmann::json{{"request_id", request_id}}));
}

// ---------------------------------------------------------------------------
// PATCH /api/strategies/{id}（admin；契约 rest §2.14）
// ---------------------------------------------------------------------------
void StrategyCtrl::patch(const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                         const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    if (!is_strategy_target(process_mirror_.get(), id)) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        callback(error_with_code(drogon::k400BadRequest, "invalid json", "invalid_json"));
        return;
    }
    if (!body.is_object()) {
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    for (const char* field : {"name", "exe", "kind", "enabled", "category", "display_name"}) {
        if (body.contains(field)) {
            callback(error_with_code(drogon::k400BadRequest, "immutable field", "immutable_field"));
            return;
        }
    }
    if (!shm_writer_ || !shm_writer_->is_ready()) {
        SPDLOG_WARN("strategy patch rejected | reason=writer_not_ready strategy={}", id);
        callback(error_response(drogon::k503ServiceUnavailable, "shm writer not available"));
        return;
    }
    // 其余 patch 格式/业务校验由 master 四件套处理（webui 不预检）；200 仅表示已写通道。
    if (!shm_writer_->write_set_process_config(id, body)) {
        SPDLOG_ERROR("strategy patch write failed | strategy={}", id);
        callback(error_response(drogon::k503ServiceUnavailable, "shm write failed"));
        return;
    }
    SPDLOG_INFO("strategy patch dispatched | strategy={}", id);
    callback(json_response(drogon::k200OK, nlohmann::json{{"ok", true}}));
}

// ---------------------------------------------------------------------------
// POST /api/strategies/{id}/start|stop、DELETE /api/strategies/{id}
// （admin；契约 rest §2.14）
// ---------------------------------------------------------------------------
void StrategyCtrl::start(const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                         const std::string& id) {
    dispatch_process_control(req, std::move(callback), id, platform::ProcessAction::Start);
}

void StrategyCtrl::stop(const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                        const std::string& id) {
    dispatch_process_control(req, std::move(callback), id, platform::ProcessAction::Stop);
}

void StrategyCtrl::remove(const drogon::HttpRequestPtr& req,
                          std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                          const std::string& id) {
    dispatch_process_control(req, std::move(callback), id, platform::ProcessAction::Remove);
}

void StrategyCtrl::dispatch_process_control(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
    const std::string& id,
    platform::ProcessAction action) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    // 限定策略类别：目标不存在或非策略条目（如网关 / 内部进程）一律 404。
    if (!is_strategy_target(process_mirror_.get(), id)) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    if (!shm_writer_ || !shm_writer_->is_ready()) {
        SPDLOG_WARN("strategy control rejected | reason=writer_not_ready strategy={}", id);
        callback(error_response(drogon::k503ServiceUnavailable, "shm writer not available"));
        return;
    }
    if (!shm_writer_->write_process_control(action, id)) {
        SPDLOG_ERROR("strategy control write failed | action={} strategy={}",
                     magic_enum::enum_name(action), id);
        callback(error_response(drogon::k503ServiceUnavailable, "shm write failed"));
        return;
    }
    // 200 仅表示已写事件通道；结果由 RTN_PROCESS_STATUS / RTN_PROCESS_CONFIG 推送。
    SPDLOG_INFO("strategy control dispatched | action={} strategy={}",
                magic_enum::enum_name(action), id);
    callback(json_response(drogon::k200OK, nlohmann::json{{"ok", true}}));
}

void StrategyCtrl::read_file(const drogon::HttpRequestPtr& req,
                             std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                             const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const auto kind = parse_strategy_file_kind(req->getParameter("kind"));
    if (!kind.has_value()) {
        callback(error_with_code(drogon::k400BadRequest, "invalid file kind", "invalid_file_kind"));
        return;
    }
    const auto resolved = resolve_strategy_file_path(*config, *kind, dztrader::paths::configs());
    if (resolved.status == StrategyPathStatus::NotRegistered) {
        callback(
            error_with_code(drogon::k404NotFound, "file not registered", "file_not_registered"));
        return;
    }
    if (resolved.status == StrategyPathStatus::Forbidden) {
        callback(error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden"));
        return;
    }
    const auto read = read_strategy_file(resolved.path, *kind);
    if (read.status == StrategyFileReadStatus::TooLarge) {
        callback(error_with_code(drogon::k413RequestEntityTooLarge, "config too large",
                                 "config_too_large"));
        return;
    }
    if (read.status != StrategyFileReadStatus::Ok) {
        callback(error_with_code(drogon::k404NotFound, "file not found", "file_not_found"));
        return;
    }
    nlohmann::json body = {{"content", read.content}, {"truncated", read.truncated}};
    if (*kind == StrategyFileKind::Config) {
        body["etag"] = read.etag;
    }
    callback(json_response(drogon::k200OK, body));
}

void StrategyCtrl::list_logs(const drogon::HttpRequestPtr& req,
                             std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                             const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const auto logs_dir = resolve_strategy_logs_dir_path(*config, dztrader::paths::configs());
    if (logs_dir.status == StrategyPathStatus::NotRegistered) {
        callback(
            error_with_code(drogon::k404NotFound, "file not registered", "file_not_registered"));
        return;
    }
    if (logs_dir.status == StrategyPathStatus::Forbidden) {
        callback(error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden"));
        return;
    }
    nlohmann::json items = nlohmann::json::array();
    for (const auto& entry : list_strategy_logs(logs_dir.path)) {
        items.push_back(
            nlohmann::json{{"name", entry.name}, {"size", entry.size}, {"mtime", entry.mtime}});
    }
    callback(json_response(drogon::k200OK, nlohmann::json{{"items", std::move(items)}}));
}

// ---------------------------------------------------------------------------
// PUT /api/strategies/{id}/config（admin；契约 rest §2.14）
// ---------------------------------------------------------------------------
void StrategyCtrl::save_config(const drogon::HttpRequestPtr& req,
                               std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                               const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }

    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        callback(error_with_code(drogon::k400BadRequest, "invalid json", "invalid_json"));
        return;
    }
    if (!body.is_object()) {
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const auto content_it = body.find("content");
    const auto etag_it = body.find("etag");
    if (content_it == body.end() || !content_it->is_string() || etag_it == body.end() ||
        !etag_it->is_string()) {
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const std::string content = content_it->get<std::string>();
    const std::string etag = etag_it->get<std::string>();

    const auto resolved =
        resolve_strategy_file_path(*config, StrategyFileKind::Config, dztrader::paths::configs());
    if (resolved.status == StrategyPathStatus::NotRegistered) {
        callback(
            error_with_code(drogon::k404NotFound, "file not registered", "file_not_registered"));
        return;
    }
    if (resolved.status == StrategyPathStatus::Forbidden) {
        callback(error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden"));
        return;
    }

    const auto existing = read_strategy_file(resolved.path, StrategyFileKind::Config);
    if (existing.status == StrategyFileReadStatus::TooLarge) {
        callback(error_with_code(drogon::k413RequestEntityTooLarge, "config too large",
                                 "config_too_large"));
        return;
    }
    if (existing.status != StrategyFileReadStatus::Ok) {
        callback(error_with_code(drogon::k404NotFound, "file not found", "file_not_found"));
        return;
    }

    // 可编辑条件仅按后端权威字段：config 的 enabled + 进程镜像 status 的 state /
    // restart_pending（缺条目 / 非 string / 非 boolean 时按默认 Stopped / false）。
    bool enabled = false;
    if (const auto it = config->find("enabled"); it != config->end() && it->is_boolean()) {
        enabled = it->get<bool>();
    }
    const std::string state = strategy_status_state(process_mirror_.get(), id);
    bool restart_pending = false;
    if (process_mirror_) {
        if (const auto status = process_mirror_->get_status_json(id);
            status.has_value() && status->is_object()) {
            if (const auto it = status->find("restart_pending");
                it != status->end() && it->is_boolean()) {
                restart_pending = it->get<bool>();
            }
        }
    }
    if (const auto block = strategy_config_edit_block_code(enabled, state, restart_pending)) {
        if (*block == "restart_pending") {
            callback(error_with_code(drogon::k409Conflict, "restart pending", "restart_pending"));
        } else {
            callback(error_with_code(drogon::k409Conflict, "strategy running", "strategy_running"));
        }
        return;
    }

    if (etag != existing.etag) {
        callback(error_with_code(drogon::k409Conflict, "etag mismatch", "etag_mismatch"));
        return;
    }

    const auto validation = validate_strategy_config_content(resolved.path, content);
    if (validation.status == StrategyConfigValidateStatus::TooLarge) {
        callback(error_with_code(drogon::k413RequestEntityTooLarge, "config too large",
                                 "config_too_large"));
        return;
    }
    if (validation.status == StrategyConfigValidateStatus::UnsupportedFormat) {
        callback(error_with_code(drogon::k400BadRequest, "unsupported config format",
                                 "unsupported_config_format"));
        return;
    }
    if (validation.status == StrategyConfigValidateStatus::InvalidSyntax) {
        nlohmann::json error = nlohmann::json::object();
        error["error"] =
            validation.error.empty() ? std::string("invalid config syntax") : validation.error;
        error["code"] = "invalid_config_syntax";
        if (validation.line.has_value()) {
            error["line"] = *validation.line;
        }
        if (validation.column.has_value()) {
            error["column"] = *validation.column;
        }
        callback(json_response(drogon::k400BadRequest, error));
        return;
    }

    const auto written = write_strategy_config_atomic(resolved.path, content);
    if (!written.ok) {
        SPDLOG_ERROR("strategy config write failed | strategy={} path=\"{}\"", id,
                     resolved.path.string());
        callback(error_response(drogon::k500InternalServerError, "config write failed"));
        return;
    }
    SPDLOG_INFO("strategy config saved | strategy={} size={} etag={}", id, content.size(),
                written.etag);
    callback(json_response(drogon::k200OK, nlohmann::json{{"ok", true}, {"etag", written.etag}}));
}

void StrategyCtrl::read_log_content(const drogon::HttpRequestPtr& req,
                                    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                                    const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    const auto config = strategy_target_config(process_mirror_.get(), id);
    if (!config.has_value()) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const auto logs_dir = resolve_strategy_logs_dir_path(*config, dztrader::paths::configs());
    // 顺序：logs_dir 未登记 404 → name 非法 400 → logs_dir 自身非法 403（契约 rest §2.14）。
    if (logs_dir.status == StrategyPathStatus::NotRegistered) {
        callback(
            error_with_code(drogon::k404NotFound, "file not registered", "file_not_registered"));
        return;
    }
    const std::string name = req->getParameter("name");
    if (!is_valid_strategy_log_name(name)) {
        callback(error_with_code(drogon::k400BadRequest, "invalid log name", "invalid_log_name"));
        return;
    }
    if (logs_dir.status == StrategyPathStatus::Forbidden) {
        callback(error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden"));
        return;
    }
    const auto target_raw = logs_dir.path / std::filesystem::path(name);
    const auto target_norm = platform::normalize_strategy_path(target_raw);
    const auto dir_norm = platform::normalize_strategy_path(logs_dir.path);
    const auto configs = dztrader::paths::configs();
    bool forbidden = target_norm == dir_norm || !platform::path_within(target_norm, dir_norm) ||
                     platform::is_system_config_path(target_norm, configs);
    if (!forbidden) {
        const std::string exe = strategy_json_string(*config, "exe");
        forbidden = !exe.empty() &&
                    target_norm == platform::normalize_strategy_path(std::filesystem::path(exe));
    }
    if (forbidden) {
        callback(error_with_code(drogon::k403Forbidden, "file forbidden", "file_forbidden"));
        return;
    }
    const auto read = read_strategy_file(target_norm, StrategyFileKind::Readme);
    if (read.status != StrategyFileReadStatus::Ok) {
        callback(error_with_code(drogon::k404NotFound, "log not found", "log_not_found"));
        return;
    }
    callback(json_response(
        drogon::k200OK, nlohmann::json{{"content", read.content}, {"truncated", read.truncated}}));
}

// ---------------------------------------------------------------------------
// GET /api/strategies/{id}/console/io（admin；契约 rest §2.14）
// ---------------------------------------------------------------------------
void StrategyCtrl::console_io(const drogon::HttpRequestPtr& req,
                              std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                              const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    if (!is_strategy_target(process_mirror_.get(), id)) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    const auto parsed =
        parse_strategy_io_query(req->getParameter("before_id"), req->getParameter("limit"));
    if (!parsed.query.has_value()) {
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const auto outcome = strategy_io_query_.query(id, *parsed.query);
    if (outcome.availability != platform::StrategyIoAvailability::Ok) {
        SPDLOG_DEBUG("strategy console io degraded | strategy={} reason={}", id,
                     platform::strategy_io_reason_text(outcome.availability));
    }
    callback(json_response(drogon::k200OK, outcome.body));
}

// ---------------------------------------------------------------------------
// POST /api/strategies/{id}/console/input（admin；契约 rest §2.14「控制台输入」）
// ---------------------------------------------------------------------------
void StrategyCtrl::console_input(const drogon::HttpRequestPtr& req,
                                 std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                                 const std::string& id) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    if (!is_strategy_target(process_mirror_.get(), id)) {
        callback(error_with_code(drogon::k404NotFound, "strategy not found", "strategy_not_found"));
        return;
    }
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        callback(error_with_code(drogon::k400BadRequest, "invalid json", "invalid_json"));
        return;
    }
    if (!body.is_object()) {
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const auto content_it = body.find("content");
    if (content_it == body.end() || !content_it->is_string()) {
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    const std::string content = content_it->get<std::string>();

    // 仅 state=Running 受理；status 缺失 / 非对象 / state 缺失或非字符串按 "Stopped"。
    if (strategy_status_state(process_mirror_.get(), id) != "Running") {
        callback(
            error_with_code(drogon::k409Conflict, "strategy not running", "strategy_not_running"));
        return;
    }
    // 单页上限（契约 strategy「页大小约束与单页截断」/ rest §2.14「控制台输入」）：
    // 就绪 writer 按事件通道页大小计算；shm_writer_ 为空时回退硬上限。超限 400 不截断。
    const std::size_t max_input_payload =
        shm_writer_ ? shm_writer_->max_ui_input_payload()
                    : static_cast<std::size_t>(io::kStrategyIoPayloadHardCap);
    if (content.size() > max_input_payload) {
        callback(error_with_code(drogon::k400BadRequest, "input too long", "input_too_long"));
        return;
    }
    if (!shm_writer_ || !shm_writer_->is_ready()) {
        SPDLOG_WARN("strategy console input rejected | reason=writer_not_ready strategy={}", id);
        callback(error_response(drogon::k503ServiceUnavailable, "shm writer not available"));
        return;
    }
    // 写失败不回显（契约 rest §2.14「控制台输入」：写通道失败 → 503 且不回显）。
    if (!shm_writer_->write_ui_input(id, content)) {
        SPDLOG_ERROR("strategy console input write failed | strategy={} bytes={}", id,
                     content.size());
        callback(error_response(drogon::k503ServiceUnavailable, "shm write failed"));
        return;
    }
    if (strategy_input_echo_) {
        strategy_input_echo_(id, content);
    }
    SPDLOG_INFO("strategy console input accepted | strategy={} bytes={}", id, content.size());
    callback(json_response(drogon::k200OK, nlohmann::json{{"ok", true}}));
}

// ---------------------------------------------------------------------------
// GET /api/strategy-console/config（任意已认证用户；契约 rest §2.14）
// ---------------------------------------------------------------------------
void StrategyCtrl::get_console_config(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    (void)req;  // 认证由 JWT advice 处理；本端点不要求 admin
    std::optional<nlohmann::json> config;
    if (process_mirror_) {
        config = process_mirror_->get_console_config();
    }
    if (!config.has_value()) {
        // 镜像未就绪（§2.8 先例：503，无 code）
        callback(error_response(drogon::k503ServiceUnavailable,
                                "strategy console config not available"));
        return;
    }
    callback(json_response(drogon::k200OK, *config));
}

// ---------------------------------------------------------------------------
// PUT /api/strategy-console/config（admin；契约 rest §2.14）
// ---------------------------------------------------------------------------
void StrategyCtrl::put_console_config(
    const drogon::HttpRequestPtr& req,
    std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    if (!is_admin(req)) {
        callback(error_with_code(drogon::k403Forbidden, "admin required", "admin_required"));
        return;
    }
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(req->getBody());
    } catch (const std::exception&) {
        callback(error_with_code(drogon::k400BadRequest, "invalid json", "invalid_json"));
        return;
    }
    if (!body.is_object()) {
        callback(error_with_code(drogon::k400BadRequest, "bad request", "invalid_body"));
        return;
    }
    nlohmann::json payload;
    if (!extract_console_config(body, payload)) {
        callback(error_with_code(drogon::k400BadRequest, "invalid console config",
                                 "invalid_console_config"));
        return;
    }
    if (!shm_writer_ || !shm_writer_->is_ready()) {
        SPDLOG_WARN("strategy console config rejected | reason=writer_not_ready");
        callback(error_response(drogon::k503ServiceUnavailable, "shm writer not available"));
        return;
    }
    if (!shm_writer_->write_set_strategy_console_config(payload)) {
        SPDLOG_ERROR("strategy console config write failed");
        callback(error_response(drogon::k503ServiceUnavailable, "shm write failed"));
        return;
    }
    SPDLOG_INFO(
        "strategy console config written | max_rows_per_strategy={} max_age_days={} "
        "max_total_rows={} cleanup_interval_sec={}",
        payload["max_rows_per_strategy"].get<int64_t>(), payload["max_age_days"].get<int64_t>(),
        payload["max_total_rows"].get<int64_t>(), payload["cleanup_interval_sec"].get<int64_t>());
    callback(json_response(drogon::k200OK, nlohmann::json{{"ok", true}}));
}

}  // namespace dztrader::webui
