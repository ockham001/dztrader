#include <drogon/drogon.h>
#include <dztrader/core/encoding.h>
#include <dztrader/core/core_data_type.h>
#include <dztrader/core/path.h>
#include <dztrader/core/this_process.h>
#include <dztrader/types.h>
#include <dztrader/log/log.h>
#include <dztrader/platform/log_config.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/order_id_meta.h>
#include <dztrader/shm/writer.h>
#include <spdlog/spdlog.h>
#include <sqlite3.h>
#include "config.h"
#include "system_info.h"
#include "spa_fallback.h"
#include "auth_controller.h"
#include "ws_controller.h"
#include "ws_strategy_output.h"
#include "event_monitor.h"
#include "frame_router.h"
#include "shm_writer.h"
#include "db_init.h"
#include "repository.h"
#include "jwt.h"
#include "session_guard.h"
#include "user_controller.h"
#include "security_controller.h"
#include "market_source_controller.h"
#include "strategy_controller.h"
#include "strategy_console_domain_service.h"
#include "strategy_domain_service.h"
#include "strategy_file_audit.h"
#include "strategy_files.h"
#include "logical_position_service.h"
#include "system_alerts_service.h"
#include "process_controller.h"
#include "process_mirror.h"
#include "process_runner.h"
#include "settings_controller.h"
#include "mirror_store.h"
#include "log_controller.h"
#include "notify_cache.h"
#include "notify_controller.h"
#include "auto_login_domain_service.h"
#include "log_domain_service.h"
#include "control_domain_service.h"
#include "process_domain_service.h"
#include "progress_domain_service.h"
#include "md_config_domain_service.h"
#include "md_status_domain_service.h"
#include "shm_domain_service.h"
#include "subscription_domain_service.h"
#include "notify_domain_service.h"
#include "td_domain_service.h"
#include "td_data_controller.h"
#include "td_account_registry.h"
#include "td_account_mirror_cleanup.h"
#include "td_account_controller.h"
#include "td_gateway_controller.h"
#include "td_config_domain_service.h"
#include "td_status_domain_service.h"
#include "td_orders_query.h"
#include "td_positions_query.h"
#include "td_stats_query.h"
#include "td_trading_accounts_query.h"
#include "td_trades_query.h"
#include "sysmon_domain_service.h"
#include "sysmon_controller.h"
#include "data_browser_controller.h"
#include "data_browser_delete.h"
#include "data_browser_query.h"
#include "data_import_controller.h"
#include "data_import_service.h"
#include "user_preference_controller.h"
#include "user_preference_service.h"

#include <dztrader/sysmonstore/records.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

namespace {

/// `dzdp_gm` 可执行文件位置：安装 / 构建树里它在 **dzweb 同级的 `dzdp_gm/` 子目录**
/// （GM SDK 的伴生库必须一进程一目录，见 `apps/dp/gm/CMakeLists.txt` 的文件头）。
/// 用自身 exe 名推导 `.exe` 后缀，不猜平台、不依赖 PATH。
std::filesystem::path data_provider_executable_path() {
    const std::string& name = dztrader::this_process::exe_name();
    std::string executable = "dzdp_gm";
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".exe") == 0) {
        executable += ".exe";
    }
    return dztrader::this_process::exe_dir() / "dzdp_gm" / executable;
}

}  // namespace

int main(int argc, char* argv[]) {
    // spdlog 初始化（配置加载之前）
    spdlog::set_level(spdlog::level::info);
    spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] [%t] %v");

    // 配置加载优先级:argv[1] > paths::configs()/"webui.json"
    std::filesystem::path config_path = dztrader::paths::configs() / "webui.json";
    if (argc > 1) {
        config_path = argv[1];
    }

    // 配置不存在则自动生成(日志尚未初始化,用 stderr)
    if (!std::filesystem::exists(config_path)) {
        fprintf(stderr, "配置文件不存在,自动生成默认配置: %s\n", config_path.string().c_str());
        try {
            dztrader::webui::generate_default_config(config_path);
        } catch (const std::exception& e) {
            fprintf(stderr, "生成配置失败: %s\n", e.what());
            return 1;
        }
    }

    dztrader::webui::WebuiConfig cfg;
    try {
        cfg = dztrader::webui::load_webui_config(config_path);
    } catch (const std::exception& e) {
        fprintf(stderr, "config load failed: %s\n", e.what());
        return 1;
    }

    // 根据 TOML 配置调整日志级别 (统一用 LogConfig::parse_level, 契约 log)
    // 非法级别容错为 info
    auto webui_level =
        dztrader::platform::LogConfig::parse_level(cfg.log_level).value_or(spdlog::level::info);

    // 初始化项目标准日志（与 dztraderd/dzmd_ctp 一致）
    // logger 名 = 可执行文件名（不含扩展名），避免硬编码
    // 日志写入 logs/ 根目录，通过 logger 名与其他进程日志区分；
    // 前端+后端双重 guard 阻止 tail 订阅自我日志，避免反馈循环：
    //   后端 ws_controller/log_controller 通过 exe_stem() 比对
    //   前端通过 /api/system/info 拉取 process_name 比对
    const auto& exe_stem = dztrader::this_process::exe_stem();
    try {
        dztrader::log::LoggerSetup log_cfg;
        log_cfg.logger_name = exe_stem;
        log_cfg.log_dir = dztrader::paths::logs();
        log_cfg.level = webui_level;
        log_cfg.flush_level = spdlog::level::info;
        dztrader::log::set_default_logger(log_cfg);
    } catch (const std::exception& e) {
        fprintf(stderr, "log init failed: %s (falling back to stderr)\n", e.what());
        spdlog::set_level(webui_level);
    }

    // dzweb 自身日志配置统一走 LogConfig（与 master/md/td 同源 /log section）
    // 启动即 load()：校验/规范化/持久化/应用 spdlog；镜像与直调均以它为准
    auto self_log = std::make_shared<dztrader::platform::LogConfig>(
        dztrader::this_process::exe_stem(), config_path);
    self_log->load();

    // 契约 process 失败路径 A: App Root 未找到时 dzweb 启动失败
    // dzweb 不扫描自身, 但需要 App Root 作为扫描锚点发现 dzmd_*/dztd_* (供 available 列表)
    // app_root() 从当前 exe_dir 向上查找 dztraderd[.exe], 未找到抛 std::runtime_error
    try {
        const auto& root = dztrader::this_process::app_root();
        SPDLOG_INFO("app root | path={}", dztrader::to_utf8_from_system(root.string()));
    } catch (const std::exception& e) {
        SPDLOG_ERROR("failed to find app root | error=\"{}\"", e.what());
        return 1;
    }

    // 数据库初始化 + 种子管理员账户
    sqlite3* db = nullptr;
    try {
        const std::filesystem::path db_path = dztrader::paths::platform_db();
        dztrader::webui::init_database(db_path, db);
        dztrader::webui::seed_admin_user(db, cfg.admin_username, cfg.admin_password);
    } catch (const std::exception& e) {
        fprintf(stderr, "database init failed: %s\n", e.what());
        if (db) {
            sqlite3_close(db);
        }
        return 1;
    }
    sqlite3_close(db);  // Repository will open its own connection

    // 默认密码告警：配置未显式指定 password 时使用系统默认弱口令，提醒立即修改。
    // 日志不回显口令值（#202：明文口令不得进日志）。
    if (cfg.admin_password_is_default) {
        SPDLOG_WARN(
            "default admin password in use | action=change_now advice=\"edit admin.password in "
            "configs/webui.json or login to change\"");
    }

    auto repo = std::make_shared<dztrader::webui::Repository>(dztrader::paths::platform_db());
    // #202：仍是系统默认口令的 admin 首次登录强制改密（不因配置改了用户名以外的路径漂移，
    // 只比对实际 hash，已改过的账户不动）
    if (cfg.admin_password_is_default) {
        try {
            auto admin = repo->get_user_by_username(cfg.admin_username);
            if (admin.has_value() &&
                repo->force_password_change_if_default(admin->id, cfg.admin_password)) {
                SPDLOG_INFO("admin must change default password on next login | user={}",
                            cfg.admin_username);
            }
        } catch (const std::exception& e) {
            // 吞因：置位失败不阻断启动（登录后仍有默认密码告警兜底）。
            // WARN 而非 DEBUG：SPDLOG_DEBUG 在 Release 编译掉后 catch 参数 e 不再被引用，
            // MSVC /WX 下报 C4101（unreferenced local variable）；且这条失败值得运维看见
            SPDLOG_WARN("force password change flag failed, ignored | error=\"{}\"", e.what());
        }
    }
    auto shm_dir = dztrader::paths::shm();
    // 共享 MirrorStore 先行构造，ProcessMirror 注入共享镜像（与领域服务共用同一份数据）
    auto mirror_store = std::make_shared<dztrader::webui::MirrorStore>();
    auto process_mirror = std::make_shared<dztrader::webui::ProcessMirror>(*mirror_store);

    // shm 初始化（master 已创建 channel，webui 只 open_only）
    // 共享内存不存在时降级为 API-only 模式（dztraderd 未启动）
    // 事件 Reader 由 EventMonitor 内部创建，此处仅创建事件 Writer
    std::shared_ptr<dztrader::shm::MultiWriter> event_writer;
    try {
        auto event_meta = std::make_shared<dztrader::shm::ChannelMeta>(
            dztrader::shm::ChannelMeta::open_only(dztrader::shm::channel_name("dzevent"), shm_dir));
        event_writer = std::make_shared<dztrader::shm::MultiWriter>(
            dztrader::shm::MultiWriter::create(event_meta, "dzweb"));
        SPDLOG_INFO("shm initialized | channels={}", dztrader::shm::channel_name("dzevent"));
    } catch (const std::exception& e) {
        SPDLOG_WARN("shm init failed | error=\"{}\" mode=api-only advice=start_dztraderd",
                    e.what());
    }
    // ShmWriter 注入同一 MultiWriter 实例：ControlDomainService 处理
    // UPDATE_SHM_EVENT_SUBSCRIBER 刷新的是同一份订阅者缓存，动态重启的子进程
    // 才能在注册后被写帧 notify 到（否则 SET_AUTO_LOGIN 等请求会悬挂至对端超时兜底）
    auto shm_writer = std::make_shared<dztrader::webui::ShmWriter>(event_writer);

    // 交易账户注册表（契约 td-config §5 / rest §2.9.9）：平台侧 account_id → gateway 投影，
    // 内存优先 + platform.db 尽力持久化。启动加载失败 → 从空开始、随各网关配置帧重建
    // （已知降级：最多少覆盖一个网关）。
    // event_writer 注入用于跨网关重复账户的 NOTIFY_UI 弹窗（ADR 0056：CRITICAL + 弹窗，
    // 不阻断、不自动登出）；API-only 模式下为空 → 只记 CRITICAL。
    auto td_account_registry = std::make_shared<dztrader::webui::TdAccountRegistry>(
        std::make_unique<dztrader::webui::RepositoryTdAccountRegistryStore>(*repo),
        event_writer.get());
    td_account_registry->load();

    // 账户级镜像清理（ADR 0056 决策 8 / 契约 general §9）：账户级 key 是账户 ID、不含进程名，
    // 网关停止/崩溃/移除与账户从配置帧消失时按注册表反查清除 td_status / progress。
    auto td_account_mirror_cleanup = std::make_shared<dztrader::webui::TdAccountMirrorCleanup>(
        *mirror_store, *td_account_registry);

    // NOTE: 启动查询 (write_query_all) 移到事件监听启动之后
    // 原因: event_thread 是 SHM 信号量的消费者, 必须先启动监听再发查询
    //       否则 master/子进程的响应可能在 event_thread 启动前到达, 信号量计数被消耗但无人处理

    // 单 IO 线程 + 独立主循环：drogon setThreadNum(1) 创建 1 个 DrogonIoLoop 线程承接所有
    // REST/WS 连接回调；app().getLoop() 是独立主循环（不参与连接分发，勿用于连接相关定时器）。
    // tail 定时器等须注册到 IO 循环（getIOLoop(0)）以与 WS 回调同线程串行，避免 sessions_
    // 数据竞争。 本重构 LogCtrl 直调 self_log_ + 写 mirror_ 依赖此串行化（HTTP 与 WS 回调同在 IO
    // 线程）
    drogon::app().setThreadNum(1);
    // 策略配置在线编辑（#1009，契约 rest §2.14）：单次配置内容上限 1 MiB，但保存请求体是
    // JSON 字符串（转义最坏可到 2 倍）。drogon 默认 client_max_body_size = 1 MiB 会在进入
    // handler 前就回 413，使合法的 1 MiB 配置保存被拒，且超限时拿不到 413 `config_too_large`
    // 的 JSON 错误体。放到 4 MiB：覆盖 1 MiB 内容 + JSON 转义开销，超限内容由 handler
    // 返回带 code 的 413。
    drogon::app().setClientMaxBodySize(4 * 1024 * 1024);
    // 暴露面告警（#201）：管理面无 TLS、JWT 存 localStorage，监听非回环地址即在对端明文可达。
    // 仅告警，不改变监听行为/退出码/健康检查；默认值 0.0.0.0 由维护者决定，保持不动。
    if (!dztrader::webui::is_loopback_listen(cfg.server_listen)) {
        SPDLOG_WARN(
            "webui management plane exposed to network | listen={} port={} tls=disabled "
            "advice=\"use 127.0.0.1 for local-only access, or a strong password, network "
            "isolation, or a TLS reverse proxy\"",
            cfg.server_listen, cfg.server_port);
    }
    drogon::app().addListener(cfg.server_listen, cfg.server_port);

    // /health 健康检查（Task 1 引入，Task 8 冒烟测试依赖）
    drogon::app().registerHandler(
        "/health",
        [](const drogon::HttpRequestPtr&,
           std::function<void(const drogon::HttpResponsePtr&)>&& callback) {  // NOLINT
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setBody("ok");
            resp->setContentTypeString("text/plain");
            callback(resp);
        },
        {drogon::Get});

    // /api/system/info 系统信息（免认证）：返回当前后端进程名与工程版本号。
    // process_name 供前端比对 logger 名以禁用 WebUI 自身日志的实时 tail（避免反馈循环），
    // 支持重命名 dzweb.exe 部署；version 供「关于」页显示（单一真相源 version.h）。
    drogon::app().registerHandler(
        "/api/system/info",
        [](const drogon::HttpRequestPtr&,
           std::function<void(const drogon::HttpResponsePtr&)>&& callback) {  // NOLINT
            const nlohmann::json body = dztrader::webui::system_info_body();
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
            // 用 replace error handler 容忍无效 UTF-8（项目约定）
            resp->setBody(body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
            callback(resp);
        },
        {drogon::Get});

    // 注册 WebSocket 控制器
    // P2 任务①：WsController 实现 DataChangeNotifier 薄接口，先于业务 controller 构造，
    // 作为数据变更通知/踢人能力注入各 controller（取代原全局函数指针）
    // P2 任务③：出方向行情控制领域服务（md_connect/disconnect/query_md_subscriptions）
    // 在 ws_ctrl 之前构造，注入 WsController 用于 C2S 下沉
    auto md_control_domain = std::make_shared<dztrader::webui::MdControlDomainService>(
        *process_mirror, event_writer.get());
    // 出方向交易账户会话控制领域服务（契约 td-connection）：td_connect/td_disconnect，
    // 账户级寻址经账户注册表解析网关；与 REST 端点共用 td_session_guard 的守卫口径。
    auto td_control_domain = std::make_shared<dztrader::webui::TdControlDomainService>(
        *td_account_registry, *process_mirror, shm_writer.get());
    auto ws_ctrl = std::make_shared<dztrader::webui::WsController>(
        cfg, repo, event_writer, self_log, *mirror_store, *md_control_domain, *td_control_domain,
        *process_mirror);
    drogon::app().registerController(ws_ctrl);

    // 策略注册结果领域服务（契约 process RTN_STRATEGY_REGISTER / rest §2.14 / webui-ws §2.3）：
    // request_id → 发起 POST /api/strategies 的用户映射；结果经 ws_ctrl->send_to_user 定向
    // 发送 strategy_register_result（同用户多连接都收到、不广播）。必须在 ws_ctrl 之后构造。
    auto strategy_domain = std::make_shared<dztrader::webui::StrategyDomainService>(
        [ws_ctrl](const std::string& user_id, const nlohmann::json& payload) {
            ws_ctrl->send_to_user(user_id, "strategy_register_result", payload);
        });
    // 控制台输入回显（契约 rest §2.14「控制台输入」/ webui-ws §2.3）：写 UI_INPUT 帧成功后
    // 经 ws_ctrl 向订阅该策略的连接定向发送 strategy_output{direction:"in"}。
    // 策略文件工作区 / 传输配置（#1315）：并发上限与超时由 webui.json 的 strategy_files 段构造，
    // 作为第 7 个实参注入（其余保持现状）。
    dztrader::webui::StrategyTransferConfig transfer_cfg;
    transfer_cfg.max_concurrent_transfers = cfg.strategy_files.max_concurrent_transfers;
    transfer_cfg.transfer_timeout = std::chrono::seconds(cfg.strategy_files.transfer_timeout_sec);
    // 策略文件审计 / 备份保留配置（#1316）：由 webui.json 的 strategy_files 段构造；
    // backup_root 传空走默认 `$DZTRADER_HOME/strategy_file_backups`。
    dztrader::webui::StrategyFileRetentionConfig retention_cfg;
    retention_cfg.max_versions_per_file = cfg.strategy_files.max_versions_per_file;
    retention_cfg.version_retention_days = cfg.strategy_files.version_retention_days;
    retention_cfg.audit_retention_days = cfg.strategy_files.audit_retention_days;
    auto strategy_ctrl = std::make_shared<dztrader::webui::StrategyCtrl>(
        repo, shm_writer, process_mirror, *strategy_domain,
        dztrader::webui::StrategyIoQueryService::DbPathProvider{},
        [ws_ctrl](const std::string& strategy_id, const std::string& content) {
            ws_ctrl->forward_strategy_input_echo(strategy_id, content);
        },
        transfer_cfg, std::shared_ptr<dztrader::webui::StrategyTransferPool>{},
        std::shared_ptr<dztrader::webui::StrategyWritePathLocks>{}, std::filesystem::path{},
        retention_cfg);
    strategy_ctrl->file_maintenance()->start();
    drogon::app().registerController(strategy_ctrl);

    // 注册 /api/login 控制器
    // 共享 WebuiConfig 持有者: SettingsCtrl 热生效 token_ttl_sec 时 LoginCtrl 同步可见
    auto webui_cfg_holder = std::make_shared<dztrader::webui::WebuiConfig>(cfg);
    auto login_ctrl =
        std::make_shared<dztrader::webui::LoginCtrl>(webui_cfg_holder, repo, *ws_ctrl);
    drogon::app().registerController(login_ctrl);

    // 注册其他业务控制器（Task 3、Task 4），注入 DataChangeNotifier（数据变更通知/踢人）
    drogon::app().registerController(
        std::make_shared<dztrader::webui::UserCtrl>(repo, cfg, *ws_ctrl));
    drogon::app().registerController(
        std::make_shared<dztrader::webui::SecurityCtrl>(repo, *ws_ctrl));
    // 按用户偏好（契约 rest §2.13；ADR 0084）：列顺序 / 显隐跨设备同步的服务端存储。
    // 用户键 = JWT 主体（当前实现 = 用户名），路径里没有用户标识；service 同步读写
    // platform.db 的 user_preferences，dzweb 单 IO 线程按到达顺序串行落库。
    auto user_preference_service = std::make_shared<dztrader::webui::UserPreferenceService>(repo);
    drogon::app().registerController(
        std::make_shared<dztrader::webui::UserPreferenceCtrl>(repo, user_preference_service));
    drogon::app().registerController(std::make_shared<dztrader::webui::MarketSourceCtrl>(
        repo, shm_writer, process_mirror, *ws_ctrl));
    drogon::app().registerController(
        std::make_shared<dztrader::webui::ProcessCtrl>(repo, process_mirror));
    // 系统监控 REST（契约 rest §2.8，《帧契约：系统监控》§6.1）：快照查询（读共享镜像）+
    // 历史查询 （只读打开历史库 $DZTRADER_HOME/db/sysmon.db，不走帧）+ 运行期配置 patch
    // （admin，直发 SET_SYSMON_CONFIG，生效信号是 WS sysmon_config）
    drogon::app().registerController(std::make_shared<dztrader::webui::SysmonCtrl>(
        repo, mirror_store, shm_writer,
        dztrader::paths::db() / std::string(dztrader::sysmonstore::kHistoryFileName)));

    // 系统设置控制器: 只读展示 dztraderd.json (master 路径固定) + 事件通道(SET_EVENT_SHM_CONFIG)
    // + webui.json (共享 webui_cfg_holder 与 LoginCtrl, token_ttl_sec 热生效)
    auto settings_ctrl = std::make_shared<dztrader::webui::SettingsCtrl>(
        repo, shm_writer, dztrader::paths::configs() / "dztraderd.json", config_path,
        webui_cfg_holder);
    drogon::app().registerController(settings_ctrl);

    // UI 通知缓存：NotifyDomainService 从 NOTIFY_UI 帧写入（含去重折叠，契约 notify-ui/ADR 0060），
    // NotifyCtrl 的 GET /api/notifications 读取
    auto notify_cache = std::make_shared<dztrader::webui::NotifyCache>(
        cfg.notify_cache_size, cfg.notify_dedup_cooldown_sec);
    drogon::app().registerController(
        std::make_shared<dztrader::webui::NotifyCtrl>(repo, notify_cache));

    // JWT 全局认证（pre-handling advice）
    // 对所有 /api/* 路由生效，跳过 `is_jwt_advice_skip_path` 列出的公开路径
    // （/api/login、/api/auth/refresh、/api/auth/logout、/api/system/info 与非 /api/ 路径）
    // 除验签 + exp 外还做 DB 侧会话判定（契约 rest §1「会话吊销」/「强制改密」）：
    // token 的 ver claim 必须等于 users.token_version，且未处于强制改密状态。
    const std::string jwt_secret = cfg.jwt_secret;
    auto jwt_repo = repo;
    drogon::app().registerPreHandlingAdvice(
        [jwt_secret, jwt_repo](const drogon::HttpRequestPtr& req, drogon::AdviceCallback&& cb,
                               const drogon::AdviceChainCallback& ccb) {
            const std::string& path = req->getPath();
            if (dztrader::webui::is_jwt_advice_skip_path(path)) {
                ccb();
                return;
            }
            const auto reply = [&cb](drogon::HttpStatusCode code, const char* body) {
                auto resp = drogon::HttpResponse::newHttpResponse();
                resp->setStatusCode(code);
                resp->setContentTypeString("application/json");
                resp->setBody(body);
                cb(resp);
            };
            std::string token;
            auto auth = req->getHeader("Authorization");
            if (auth.size() >= 7 && auth.starts_with("Bearer ")) {
                token = auth.substr(7);
            }
            if (token.empty()) {
                reply(drogon::k401Unauthorized, R"({"error":"unauthorized"})");
                return;
            }
            std::string user_id;
            int64_t token_version = 0;
            if (!dztrader::webui::jwt_verify(token, jwt_secret, user_id, &token_version)) {
                reply(drogon::k401Unauthorized, R"({"error":"invalid_token"})");
                return;
            }
            switch (dztrader::webui::check_session(*jwt_repo, user_id, token_version)) {
                case dztrader::webui::SessionState::InvalidToken:
                    reply(drogon::k401Unauthorized, R"({"error":"invalid_token"})");
                    return;
                case dztrader::webui::SessionState::PasswordChangeRequired:
                    if (!dztrader::webui::is_path_allowed_before_password_change(path)) {
                        reply(drogon::k403Forbidden, R"({"error":"password change required",)"
                                                     R"("code":"password_change_required"})");
                        return;
                    }
                    break;
                case dztrader::webui::SessionState::Valid:
                    break;
            }
            req->getAttributes()->insert("user_id", user_id);
            ccb();
        });

    // ===== 领域服务装配（镜像 + 广播，行为等价搬迁自 WsController::handle_*） =====
    // LogDomainService 归并 log_control（P4 Task 6）：持有 self_log + event_writer，
    // handle_log_control 直调 LogConfig / 写 SHM / NOTIFY_UI / publish 回推
    auto log_domain = std::make_shared<dztrader::webui::LogDomainService>(
        *mirror_store, *ws_ctrl, *self_log, event_writer.get());

    // 日志查看与配置操作: set_level/flush 经 LogDomainService::handle_log_control 分发,
    // 进程级别由 WS 镜像(log_config)推送, 不依赖独立缓存类
    drogon::app().registerController(std::make_shared<dztrader::webui::LogCtrl>(repo, log_domain));
    auto control_domain =
        std::make_shared<dztrader::webui::ControlDomainService>(exe_stem, event_writer.get());
    auto process_domain =
        std::make_shared<dztrader::webui::ProcessDomainService>(*process_mirror, *ws_ctrl);
    // 策略控制台保留配置领域服务（契约 process / webui-ws §2.1/§2.2）：
    // RTN_STRATEGY_CONSOLE_CONFIG → 镜像 dztraderd.strategy_console_config + WS 广播
    auto strategy_console_domain =
        std::make_shared<dztrader::webui::StrategyConsoleDomainService>(*process_mirror, *ws_ctrl);
    auto md_config_domain =
        std::make_shared<dztrader::webui::MdConfigDomainService>(*repo, *process_mirror, *ws_ctrl);
    auto md_status_domain =
        std::make_shared<dztrader::webui::MdStatusDomainService>(*process_mirror, *ws_ctrl);
    auto subscription_domain =
        std::make_shared<dztrader::webui::SubscriptionDomainService>(*ws_ctrl);
    auto notify_domain =
        std::make_shared<dztrader::webui::NotifyDomainService>(*notify_cache, *ws_ctrl);
    auto shm_domain = std::make_shared<dztrader::webui::ShmDomainService>(*mirror_store, *ws_ctrl);
    auto auto_login_domain =
        std::make_shared<dztrader::webui::AutoLoginDomainService>(*mirror_store, *ws_ctrl);
    auto progress_domain =
        std::make_shared<dztrader::webui::ProgressDomainService>(*mirror_store, *ws_ctrl);
    // 系统监控领域服务（契约 sysmon）：快照与配置帧的镜像 + WS 广播
    auto sysmon_domain =
        std::make_shared<dztrader::webui::SysmonDomainService>(*mirror_store, *ws_ctrl);
    // 交易网关配置/细状态领域服务（契约 td-config §4/§8、td-status §3）：镜像 domain
    // `td_config`（key=网关进程名）/ `td_status`（key=账户 ID）+ WS 广播；
    // 配置帧到达后按网关整组 reconcile 账户注册表（契约 td-config §5），账户集合变化时
    // 广播 data_changed{td}（契约 webui-ws §2.3）；账户从配置帧消失时清其账户级镜像
    // （ADR 0056 决策 8）。
    auto td_config_domain = std::make_shared<dztrader::webui::TdConfigDomainService>(
        *mirror_store, *td_account_registry, *ws_ctrl, *ws_ctrl, *td_account_mirror_cleanup);
    auto td_status_domain =
        std::make_shared<dztrader::webui::TdStatusDomainService>(*mirror_store, *ws_ctrl);

    // self log_config 镜像初值（原 WsController 构造内逻辑，契约 log：dzweb 自身纳入镜像）
    mirror_store->update(exe_stem, "log_config", self_log->current());

    // ===== 帧路由注册（必须全部在事件监听启动之前完成） =====
    // register_json：decode 在监听线程、handler 投递到 IO 线程 getIOLoop(0)（值拷贝，
    // 安全，与 REST/WS 连接回调同线程串行）
    // register_raw：在监听线程同步执行（ControlDomainService 内部投递到 IO 循环）
    dztrader::webui::FrameRouter router;

    // TD 数据域服务（契约 td-data-sync §8 / ADR 0043）：**不保留记录镜像、不维护水位**，
    // 只保留在线账户集合（ACCOUNT_STATUS）+ 日切感知 + WS 建连补发环。记录基线一律由 REST
    // 直查交易库（td_orders_query / td_trades_query），WS 只转发 ORDER_REPORT / TRADE_REPORT 增量。
    // 两个库各自一条只读连接，不用 ATTACH（ADR 0073 决策 3）：
    // - 交易库 $DZTRADER_HOME/db/trade.db：委托/成交/持仓/资金（所有 td 网关共写, spec §3.3）；
    // - 行情库 $DZTRADER_HOME/db/market.db：合约字典（price_tick）与小节，master 建库、
    //   td 写合约（ADR 0073）。列表的价格精度只在行情库取，行情库不可用只降精度。
    const auto trade_db_path_cb = []() -> std::string {
        return dztrader::paths::trade_db().string();
    };
    const auto market_db_path_cb = []() -> std::string {
        return dztrader::paths::market_db().string();
    };
    // ws_ctrl 同时实现 WsBroadcaster 与 DataChangeNotifier，两个引用都传它。
    auto td_domain = std::make_shared<dztrader::webui::TdDomainService>(router, *ws_ctrl, *ws_ctrl);
    // 批量撤单的 RSP 等待超时（契约 rest §2.9.15 / batch_cancel_service.h）与银行余额查询在途
    // 超时（契约 rest §2.9.21 / TdDomainService）共用同一个调度器：必须投到 IO 循环，因为
    // 「登记在途 → 超时清除」与 RSP handler、REST 回调同线程（无锁前提）。用
    // `getIOLoop(0)` 而不是主循环：监听线程投递 RSP 也走同一个 loop（FrameRouter::poster）。
    const auto io_timeout_scheduler = [](int delay_ms, std::function<void()> on_timeout) {
        auto* io_loop = drogon::app().getIOLoop(0);
        if (io_loop == nullptr) {
            // 启动窗口兜底（与 FrameRouter 的 poster 同款）：此时无连接、无在途请求。
            drogon::app().getLoop()->runAfter(static_cast<double>(delay_ms) / 1000.0,
                                              std::move(on_timeout));
            return;
        }
        io_loop->runAfter(static_cast<double>(delay_ms) / 1000.0, std::move(on_timeout));
    };
    td_domain->batch_cancel_service().set_timeout_scheduler(io_timeout_scheduler);
    td_domain->set_bank_balance_timeout_scheduler(io_timeout_scheduler);
    // 策略逻辑持仓本地镜像 + 启动全量同步屏障（#1124，契约 strategy）：生产重试复用
    // 既有 QUERY_FULL_SNAPSHOT；启动首查仍由下方启动序列 write_query_all() 发出，
    // 监听线程就绪后发送（本服务只在等待全量帧超时后按 5 秒重试）。
    // 重试调度：begin_sync() 在 drogon::app().run() 之前首次安排定时器，getIOLoop(0)
    // 尚未创建时 io_timeout_scheduler 会兜底到主循环；到点后统一经 router.poster()
    // 投递回 IO 线程再执行，保证服务的同步态/镜像只在 IO 线程访问（与帧 handler 同线程）。
    const auto logical_position_retry_scheduler = [io_timeout_scheduler, poster = router.poster()](
                                                      int delay_ms,
                                                      std::function<void()> on_retry) {
        io_timeout_scheduler(delay_ms, [poster, on_retry = std::move(on_retry)]() mutable {
            poster(std::move(on_retry));
        });
    };
    auto logical_position_service = std::make_shared<dztrader::webui::LogicalPositionService>(
        *process_mirror,
        [shm_writer]() {
            if (shm_writer) {
                shm_writer->write_query_all();
            }
        },
        logical_position_retry_scheduler);
    // 后台评估服务（#1125，契约 webui-ws §2.6 / ADR 0091）：维护 `dztraderd.system_alerts`
    // 镜像域并广播同名 WS 全量消息（instance_id 为空）；5s 滑动去抖 + 30s 周期兜底 +
    // 启动首评；登录窗口检查与检查级别跃迁通知（source=dzweb，popup=false，经既有
    // NotifyDomainService 管线，与第三方导入通知同款直调）。生产定时器复用
    // io_timeout_scheduler 并包 router.poster() 投回 IO 线程（与逻辑持仓重试链同款），
    // 保证服务状态只在 IO 线程访问；在线账户集合取 TdDomainService 的 Ready 集合。
    const auto system_alerts_timer = [io_timeout_scheduler, poster = router.poster()](
                                         int delay_ms, std::function<void()> on_fire) {
        io_timeout_scheduler(delay_ms, [poster, on_fire = std::move(on_fire)]() mutable {
            poster(std::move(on_fire));
        });
    };
    dztrader::webui::SystemAlertsOptions system_alerts_options;
    system_alerts_options.clock = []() -> std::int64_t {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    };
    system_alerts_options.timer = system_alerts_timer;
    system_alerts_options.notify = [notify_domain](const nlohmann::json& payload) {
        notify_domain->on_notify_ui(payload);
    };
    system_alerts_options.online_accounts = [td_domain]() { return td_domain->online_accounts(); };
    system_alerts_options.trade_db_path = trade_db_path_cb;
    auto system_alerts_service = std::make_shared<dztrader::webui::SystemAlertsService>(
        *mirror_store, *process_mirror, *td_account_registry, *logical_position_service, *ws_ctrl,
        std::move(system_alerts_options));
    // 精度派生要查行情库的 instruments.price_tick（契约 rest §2.9.6；库不可用时走价格
    // 小数位兜底）。WS 转发事件不在每请求路径上，单独走一次行情库只读查询（带负缓存）。
    td_domain->set_market_db_path_provider(market_db_path_cb);
    // 建连补发：handleNewConnection 在 snapshot 之后定向发送 td_recent（契约 webui-ws §2.5）
    ws_ctrl->set_td_recent_provider([domain = td_domain]() { return domain->recent_events(); });
    // 交易数据 REST（契约 rest §2.9）：每请求独立两条只读连接（交易库分页 + 行情库取价）、
    // busy_timeout 200ms、游标分页。委托与成交共用同一套列表参数/游标（td_list_query）与
    // 行形状/派生字段（td_row_json），两处只是"查哪张表、怎么排序"不同。
    const dztrader::webui::TdDbPaths td_db_paths{.trade = trade_db_path_cb,
                                                 .market = market_db_path_cb};
    auto td_query = std::make_shared<dztrader::webui::TdOrdersQuery>(td_db_paths);
    auto td_trades_query = std::make_shared<dztrader::webui::TdTradesQuery>(td_db_paths);
    // 转账流水（#933 / 契约 rest §2.9.20）：只读交易库，不读行情库；`accounts` 缺省 =
    // 全部账户（含离线/已删除），游标坐标与委托/成交同源（时间锚 + 业务键降序）。
    auto td_transfers_query = std::make_shared<dztrader::webui::TdTransfersQuery>(td_db_paths);
    // 持仓：账户范围与委托/成交同为在线（Ready）账户（ADR 0079 决策 2 / 契约 rest §2.9.1），
    // 时间锚换成各账户锚点日（ADR 0046）；锚点日由查询自己从库里取。
    auto td_positions_query = std::make_shared<dztrader::webui::TdPositionsQuery>(td_db_paths);
    // 资金：与持仓同一类口径（在线账户 + 各账户锚点日），但**不分页**
    // （契约 rest §2.9.2：next_cursor 恒 null、limit/cursor 被忽略）；无记录账户仍返回
    // has_data:false 占位行（§2.9.4）。
    auto td_trading_accounts_query =
        std::make_shared<dztrader::webui::TdTradingAccountsQuery>(trade_db_path_cb);
    // 统计计数器（契约 rest §2.9.5 / ADR 0043 决策 4 / ADR 0050）：dzweb 内存 4 值，启动 /
    // Ready / 在线集合变化 / 日切从 trade.db 全量重算；ORDER_REPORT 走增量（首见判据 =
    // 每账户 `order_id` 单调水位）。**无周期对账**——计算正确性不靠定时器纠正。
    // 注入后立即触发一次重算（此时无在线账户 → 全 0 且 ready，stats 不返回 not_ready）。
    auto td_stats_query = std::make_shared<dztrader::webui::TdStatsQuery>(trade_db_path_cb);
    td_domain->set_stats_query(td_stats_query);
    // 手工下单的委托编号（契约 rest §2.9.12 预检 4）：跨进程共享计数器，master 启动时已按
    // 交易库 MAX(order_id)+1 播种（ADR 0041 §6）。dzweb 只 open_or_create + generate，
    // **不自建计数器**。打开失败 → 空 shared_ptr，下单端点回 503（不降级本地分配）。
    std::shared_ptr<dztrader::shm::OrderIdMeta> order_id_meta;
    try {
        order_id_meta = std::make_shared<dztrader::shm::OrderIdMeta>(
            dztrader::shm::OrderIdMeta::open_or_create(dztrader::CHANNEL_NAME_ORDER_ID, shm_dir));
        SPDLOG_INFO("order id counter opened | channel={} current={}",
                    dztrader::CHANNEL_NAME_ORDER_ID, order_id_meta->current());
    } catch (const std::exception& e) {
        SPDLOG_ERROR("order id counter open failed, manual orders disabled | error=\"{}\"",
                     e.what());
    }
    // 账户注册表供写端点解析网关/账户与账户在线守卫，并且是仪表盘持仓/资金账户范围的
    // 投影来源（#792 / ADR 0079 Amend：注册表 ∪ 配置镜像 ∩ 已注册交易网关进程，main 在
    // RTN_PROCESS_CONFIG 时 prune 到已注册网关；委托/成交/统计仍用在线集合）
    drogon::app().registerController(std::make_shared<dztrader::webui::TdCtrl>(
        repo, td_domain, td_query, td_trades_query, td_positions_query, td_trading_accounts_query,
        td_account_registry, process_mirror, shm_writer, order_id_meta,
        // 合规统计端点（§2.9.14）读 td_status 镜像里的 ext.compliance（#585）。
        td_status_domain,
        // 转账流水只读端点（§2.9.20，#933）。
        td_transfers_query));
    // 账户注册表读端点 + 账户配置写端点（契约 rest §2.9.7/§2.9.9）
    drogon::app().registerController(std::make_shared<dztrader::webui::TdAccountCtrl>(
        repo, td_account_registry, process_mirror, shm_writer));
    // 交易接口进程生命周期端点（契约 rest §2.10 / ADR 0053）：available 扫描 + 启停/移除，
    // 移除前置 guard 查账户注册表「该网关有无账户」。
    drogon::app().registerController(std::make_shared<dztrader::webui::TdGatewayCtrl>(
        repo, td_account_registry, process_mirror, shm_writer));
    // 数据浏览器（契约 rest §2.11）：只读直查 + admin 删除行，行情库路径用同一个提供者。
    // - 读：表清单来自编译期注册表（dzmarketstore 的 dbschema 声明，无 PRAGMA 反射）；行查询
    //   每请求独立只读连接、200 ms busy 档，库不可用回 200 降级（§2.11.3）。支持 offset/limit
    //   分页、sort/dir 服务端排序与 filters 多列过滤（#699；COUNT 与分页共用同一 WHERE，
    //   5 s 中止回 504）。
    // - 删除（#700；契约 §2.11.4 / §2.11.5）：dzweb 对行情库的首次写路径——仅 admin、单事务、
    //   15 s 写者档（写者从 2 个变 3 个，ADR 0078），失败回 503/500 真错误、不降级、不建库，
    //   成功后不广播 data_changed。
    auto data_browser_query =
        std::make_shared<dztrader::webui::DataBrowserQuery>(market_db_path_cb);
    auto data_browser_delete =
        std::make_shared<dztrader::webui::DataBrowserDelete>(market_db_path_cb);
    drogon::app().registerController(std::make_shared<dztrader::webui::DataBrowserCtrl>(
        repo, data_browser_query, data_browser_delete));

    // EventMonitor 由 main 持有并直调 start/stop（WsController 不再涉及）。
    // 生命周期：main 栈上 router 先声明、event_monitor 后声明（析构相反），
    // 监听线程在 drogon run 返回后经 event_monitor->stop() join，无线程在 router 析构后访问
    auto event_monitor =
        std::make_unique<dztrader::webui::EventMonitor>(shm_dir, router, event_writer);
    // 外部命令执行器（#816）：专用线程跑子进程、绝不在 IO 线程阻塞；结果经 poster 投递回
    // IO 循环 getIOLoop(0)。当前没有业务端点提交命令（导入端点由 #821 接入），这里先建立
    // 生命周期：run() 返回后 stop() 终止在跑命令并 join 专用线程（不留给进程退出）。
    // 启动窗口 getIOLoop(0) 为 nullptr 的兜底与 FrameRouter/EventPreloader 同款。
    auto process_runner =
        std::make_unique<dztrader::webui::ProcessRunner>([](std::function<void()> task) {
            auto* io_loop = drogon::app().getIOLoop(0);
            if (io_loop != nullptr) {
                io_loop->queueInLoop(std::move(task));
            } else {
                drogon::app().getLoop()->queueInLoop(std::move(task));
            }
        });
    // 第三方导入（契约 rest §2.12；#821）：dzweb 写 platform.db 的批次头 / 状态，取数 / 提交 /
    // 取消由 `dzdp_gm` 子进程执行（ADR 0082 决策 3），预览与库版本令牌在进程内用
    // libs/marketstore 的同一份 plan / token 实现（不解析 CLI 输出，两侧不会漂移）。
    // - 命令走 #816 的 ProcessRunner：专用线程跑子进程、结果投递回 IO 线程；
    // - 取数 runner 超时 10 分钟 > CLI 自己的 300 s 本地看门狗（先由 CLI 给出批次失败分类）；
    // - 服务对象的生命周期比 process_runner 长（main 在 run() 返回后先 stop runner），
    //   完成回调里捕获的 `this` 因此安全（见 data_import_service.h 文件头）。
    dztrader::webui::DataImportServiceOptions data_import_options;
    data_import_options.platform_db_path = []() { return dztrader::paths::platform_db().string(); };
    data_import_options.market_db_path = market_db_path_cb;
    data_import_options.configs_dir = dztrader::paths::configs();
    data_import_options.provider_executable = data_provider_executable_path();
    // 提交成功的汇总通知走**既有** notify_ui 通道（NotifyDomainService：环形缓存 + WS 广播），
    // 不新增帧、不建新表（契约 rest §2.12.4）。
    data_import_options.notifier = [notify_domain](const nlohmann::json& payload) {
        notify_domain->on_notify_ui(payload);
    };
    auto data_import_service = std::make_shared<dztrader::webui::DataImportService>(
        std::move(data_import_options),
        [runner = process_runner.get()](dztrader::webui::ImportCommandSpec spec,
                                        dztrader::webui::ImportCommandCompletion completion) {
            dztrader::webui::ProcessRunner::Request request;
            request.argv = std::move(spec.argv);
            request.timeout = spec.timeout;
            return runner->submit(
                std::move(request), [completion = std::move(completion)](
                                        dztrader::webui::ProcessRunner::Result result) mutable {
                    dztrader::webui::ImportCommandOutcome outcome;
                    switch (result.status) {
                        case dztrader::webui::ProcessRunner::Result::Status::Completed:
                            outcome.kind = dztrader::webui::ImportCommandOutcome::Kind::Completed;
                            outcome.exit_code = result.exit_code;
                            break;
                        case dztrader::webui::ProcessRunner::Result::Status::TimedOut:
                            outcome.kind = dztrader::webui::ImportCommandOutcome::Kind::TimedOut;
                            break;
                        case dztrader::webui::ProcessRunner::Result::Status::Canceled:
                            outcome.kind = dztrader::webui::ImportCommandOutcome::Kind::Canceled;
                            break;
                        case dztrader::webui::ProcessRunner::Result::Status::StartFailed:
                        case dztrader::webui::ProcessRunner::Result::Status::WaitFailed:
                            outcome.kind = dztrader::webui::ImportCommandOutcome::Kind::StartFailed;
                            break;
                    }
                    outcome.stdout_data = std::move(result.stdout_data);
                    outcome.stderr_data = std::move(result.stderr_data);
                    outcome.stdout_truncated = result.stdout_truncated;
                    completion(std::move(outcome));
                });
        });
    drogon::app().registerController(
        std::make_shared<dztrader::webui::DataImportCtrl>(repo, data_import_service));

    router.register_json<nlohmann::json>(
        dztrader::FRAME_RTN_LOG_CONFIG, true,
        [log_domain](const std::string& s, const nlohmann::json& p) {
            log_domain->on_rtn_log_config(s, p);
        });
    router.register_raw(dztrader::FRAME_SHUTDOWN,
                        [control_domain](const dztrader::shm::FrameView& v) {
                            control_domain->on_shutdown(std::string(v.ext_inst_id()));
                        });
    router.register_raw(dztrader::FRAME_UPDATE_SHM_EVENT_SUBSCRIBER,
                        [control_domain](const dztrader::shm::FrameView&) {
                            control_domain->on_update_subscribers();
                        });
    // 事件通道预加载广播: 监听线程解析 payload 后随机延迟执行
    // (reader 半边就地 / writer 半边投递 IO 线程, 见 event_preloader.h)
    router.register_raw(dztrader::FRAME_PRELOAD_EVENT_SHM,
                        [monitor = event_monitor.get()](const dztrader::shm::FrameView& v) {
                            monitor->schedule_event_shm_preload(v.payload<dztrader::ShmPreload>());
                        });
    router.register_json<nlohmann::json>(
        dztrader::FRAME_RTN_PROCESS_STATUS, false,
        [process_domain, td_account_mirror_cleanup, ws_ctrl, logical_position_service](
            const std::string&, const nlohmann::json& p) {
            process_domain->on_rtn_process_status(p);
            // 策略逻辑持仓：非 Running 状态清除该策略全部条目（#1124，契约 strategy）
            logical_position_service->on_process_status(p);
            // 账户级镜像清理（ADR 0056 决策 8 / 契约 general §9）：`td_status` 与账户级
            // `progress` 的 key 是账户 ID、不含进程名，ProcessMirror 的按进程名清理路径
            // 覆盖不到；交易网关停止/崩溃时按注册表反查清除。确有条目被清时广播
            // data_changed{td}（webui-ws §2.3 账户基线失效）——镜像条目消失本身对已连接
            // 前端不可见（没有"删除镜像条目"的 WS 消息形状）。
            if (td_account_mirror_cleanup->on_process_status(p) > 0) {
                ws_ctrl->broadcast_data_changed("td");
            }
        });
    router.register_json<nlohmann::json>(
        dztrader::FRAME_RTN_PROCESS_CONFIG, false,
        [process_domain, td_account_registry, td_account_mirror_cleanup, ws_ctrl,
         logical_position_service](const std::string&, const nlohmann::json& p) {
            process_domain->on_rtn_process_config(p);
            // 策略逻辑持仓：配置条目消失的同步/实时清理（自行维护上一份策略集）
            logical_position_service->on_process_config(p);
            // 策略被移除/条目非策略：向订阅该策略的连接推 strategy_output_unsubscribed
            // {reason:"strategy_removed"} 并清除订阅（契约 webui-ws §2.3/§3）
            ws_ctrl->on_rtn_process_config(p);
            // 网关被移除时清掉该网关的账户注册表条目（内存 + platform.db，契约 td-config §5）。
            // 全量进程配置帧的条目消失 = 进程已移除（契约 process），只对 `dztd_*` 生效——
            // 注册表只装交易网关的账户，别的进程名不该影响它。
            if (p.is_object()) {
                std::vector<std::string> live_gateways;
                for (auto it = p.begin(); it != p.end(); ++it) {
                    if (it.key().starts_with("dztd_")) {
                        live_gateways.push_back(it.key());
                    }
                }
                // 账户级镜像清理必须在 prune **之前**：prune 会把归属信息从注册表抹掉，
                // 抹掉后就再也反查不出「这些账户属于已移除的网关」。
                const size_t cleared =
                    td_account_mirror_cleanup->erase_departed_gateways(live_gateways);
                // 注册表里只剩 dztd_* 条目：非 dztd 进程从不写入，因此「不在 live 集合」
                // 等价于「该网关已移除」。
                const bool registry_pruned =
                    td_account_registry->prune_gateways_not_in(live_gateways);
                if (registry_pruned || cleared > 0) {
                    // 账户集合变化 → 交易数据基线失效（契约 webui-ws §2.3）。
                    ws_ctrl->broadcast_data_changed("td");
                }
            }
        });
    router.register_json<nlohmann::json>(
        dztrader::FRAME_RTN_MD_CONFIG, true,
        [md_config_domain](const std::string& s, const nlohmann::json& p) {
            md_config_domain->on_rtn_md_config(s, p);
        });
    router.register_json<nlohmann::json>(
        dztrader::FRAME_RTN_MD_STATUS, true,
        [md_status_domain](const std::string& s, const nlohmann::json& p) {
            md_status_domain->on_rtn_md_status(s, p);
        });
    router.register_json<nlohmann::json>(
        dztrader::FRAME_RTN_MD_SUBSCRIPTIONS, true,
        [subscription_domain](const std::string& s, const nlohmann::json& p) {
            subscription_domain->on_rtn_md_subscriptions(s, p);
        });
    router.register_json<nlohmann::json>(
        dztrader::FRAME_NOTIFY_UI, false,
        [notify_domain](const std::string&, const nlohmann::json& p) {
            notify_domain->on_notify_ui(p);
        });
    // P2 补缺 4 帧：Shm/AutoLogin/Progress 领域服务（Task 1 定义，has_instance_id 与写端帧头一致）
    router.register_json<nlohmann::json>(dztrader::FRAME_RTN_EVENT_SHM_CONFIG, false,
                                         [shm_domain](const std::string&, const nlohmann::json& p) {
                                             shm_domain->on_rtn_event_shm_config(p);
                                         });
    router.register_json<nlohmann::json>(
        dztrader::FRAME_RTN_MD_SHM_CONFIG, true,
        [shm_domain](const std::string& s, const nlohmann::json& p) {
            shm_domain->on_rtn_md_shm_config(s, p);
        });
    router.register_json<nlohmann::json>(
        dztrader::FRAME_RTN_AUTO_LOGIN, true,
        [auto_login_domain](const std::string& s, const nlohmann::json& p) {
            auto_login_domain->on_rtn_auto_login(s, p);
        });
    router.register_json<nlohmann::json>(
        dztrader::FRAME_RTN_PROGRESS, true,
        [progress_domain](const std::string& s, const nlohmann::json& p) {
            progress_domain->on_rtn_progress(s, p);
        });
    // 系统监控：快照帧无 instance_id（发送方固定 dzsysmon），配置帧定向
    router.register_json<nlohmann::json>(
        dztrader::FRAME_RTN_SYSMON_SNAPSHOT, false,
        [sysmon_domain](const std::string&, const nlohmann::json& p) {
            sysmon_domain->on_rtn_sysmon_snapshot(p);
        });
    router.register_json<nlohmann::json>(
        dztrader::FRAME_RTN_SYSMON_CONFIG, true,
        [sysmon_domain](const std::string& s, const nlohmann::json& p) {
            sysmon_domain->on_rtn_sysmon_config(s, p);
        });
    // 交易网关配置 / 账户级细状态（契约 td-config §4、td-status §3）：镜像 + WS 广播
    router.register_json<nlohmann::json>(
        dztrader::FRAME_TD_RTN_CONFIG, true,
        [td_config_domain](const std::string& s, const nlohmann::json& p) {
            td_config_domain->on_rtn_td_config(s, p);
        });
    router.register_json<nlohmann::json>(
        dztrader::FRAME_TD_RTN_STATUS, true,
        [td_status_domain](const std::string& s, const nlohmann::json& p) {
            td_status_domain->on_rtn_td_status(s, p);
        });
    // 策略注册结果（契约 process RTN_STRATEGY_REGISTER / rest §2.14 / webui-ws §2.3）：
    // 无 instance_id JSON ext 帧；按 request_id 定向发给发起注册的用户（不广播）。
    router.register_json<nlohmann::json>(
        dztrader::FRAME_RTN_STRATEGY_REGISTER, false,
        [strategy_domain](const std::string&, const nlohmann::json& p) {
            strategy_domain->on_rtn_strategy_register(p);
        });
    // 策略控制台保留配置（契约 process / webui-ws §2.1/§2.2）：无 instance_id JSON ext 帧，
    // 全量四字段对象整体覆盖镜像域 dztraderd.strategy_console_config 并广播所有连接。
    router.register_json<nlohmann::json>(
        dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG, false,
        [strategy_console_domain](const std::string&, const nlohmann::json& p) {
            strategy_console_domain->on_rtn_strategy_console_config(p);
        });
    // 策略输出帧（契约 strategy dztrader::FRAME_OUTPUT_UI / webui-ws §2.3/§3）：register_raw
    // handler 在监听线程同步执行（FrameView 仅此有效）——校验并拷贝 strategy_id/content 后经
    // router.poster() 投递到 IO 线程（getIOLoop(0)，与 WS/REST 同线程串行），再定向转发给
    // 订阅该策略的连接；严禁捕获 FrameView 引用（投递后 SHM 写入位置移动、指针失效）。
    const auto output_ui_poster = router.poster();
    router.register_raw(dztrader::FRAME_OUTPUT_UI,
                        [poster = output_ui_poster, ws_ctrl](const dztrader::shm::FrameView& v) {
                            auto frame = dztrader::webui::parse_output_ui_frame(v);
                            if (!frame.has_value()) {
                                return;
                            }
                            poster([ws_ctrl, frame = std::move(*frame)]() {
                                ws_ctrl->forward_strategy_output(frame.strategy_id, frame.content);
                            });
                        });
    // 策略逻辑持仓（#1124，契约 strategy）：SET_LOGICAL_POSITION basic 帧直收 +
    // RTN_LOGICAL_POSITIONS 全量同步屏障（无 instance_id）。
    dztrader::webui::register_logical_position_routes(router, logical_position_service);
    // 后台评估触发源（#1125，契约 webui-ws §2.6）：FrameRouter 只读观察者（不覆盖既有
    // 单 handler 帧路由）；命中触发帧后经 poster 投 IO 线程重置 5s 滑动去抖。
    dztrader::webui::register_system_alerts_triggers(router, system_alerts_service);

    // 启动事件通道监听线程（替代原 50ms 轮询的 event channel 部分）
    // EventMonitor 由 main 持有并直调（Task 8 去掉 WsController 委托链），构造见帧路由注册处
    // 监听线程阻塞在 NamedSemaphore::wait，被 master 的 notify_subscribers 唤醒后
    // 逐帧交给 FrameRouter 分发到领域服务（register_json 投递 IO 线程 / register_raw 监听线程执行）
    // 信号量名 = <exe_stem()>（无 pid 后缀，与 master 注册名一致）
    event_monitor->start();

    // 启动序列: 通过 SHM 事件通道全量查询, 构建 ProcessMirror 初始镜像
    // - write_query_all(): master 回复 RTN_LOG_CONFIG + RTN_EVENT_SHM_CONFIG + N×PROCESS_STATUS,
    //   子进程回复各自的 RTN_*_CONFIG
    // 回复经 FrameRouter 分发到领域服务，异步更新共享 MirrorStore / ProcessMirror
    // 必须在事件监听启动之后调用: 监听线程是 SHM 信号量的消费者,
    // 否则 master/子进程的响应可能在监听线程启动前到达, 信号量计数被消耗但无人处理
    // SHM init 失败时 shm_writer->is_ready() 返回 false, 跳过启动查询 (API-only 模式)
    if (shm_writer && shm_writer->is_ready()) {
        SPDLOG_INFO("building process mirror | phase=startup");
        // fire-and-forget: SHM 写入失败仅由 ShmWriter 内部记录 WARN, 不影响启动流程
        shm_writer->write_query_all();
        // 启动全量同步屏障（#1124，契约 strategy）：进入同步态并安排 5 秒重试查询；
        // 首查已由上方 write_query_all() 发出（本服务只在等待全量帧超时后按 5 秒重试）。
        logical_position_service->begin_sync();
    } else {
        SPDLOG_WARN("shm writer not ready, skip initial query");
        // API-only 模式（无事件通道）：逻辑持仓保持未就绪，不安排无查询可发的重试链。
    }
    // 后台评估调度（#1125）：启动后尽快完成首轮评估（0ms 定时器）+ 30s 周期兜底；
    // 首评经主循环/IO 循环异步执行，不阻塞启动，也不依赖事件通道是否可用（无数据时
    // 检查按 unknown 输出，不伪装正常）。
    system_alerts_service->start();

    // 静态文件服务 + SPA fallback
    namespace fs = std::filesystem;
    // 前端在 exe 同级 web/（CMake POST_BUILD 复制 dist 内容平铺到此）
    const fs::path frontend_dist = dztrader::this_process::exe_dir() / "web";
    if (fs::exists(frontend_dist / "index.html")) {
        drogon::app().setDocumentRoot(frontend_dist.string());
        drogon::app().setFileTypes({"html", "js", "css", "png", "jpg", "jpeg", "gif", "svg", "ico",
                                    "woff", "woff2", "ttf", "eot", "json", "map"});
        SPDLOG_INFO("frontend serving | path={}", frontend_dist.string());
    } else {
        SPDLOG_INFO("frontend dist not found | mode=api-only");
    }

    // SPA fallback：仅在控制器路由与静态文件路由都未命中时由 drogon 调用，
    // 任意段数的前端路由回退 index.html（#1106：drogon 的 /{path} 参数模式只匹配单段）。
    // 已有静态文件仍由静态文件路由直接服务，API / 带扩展名资源 / 非 GET 由 fallback 返回 404。
    // 控制器路由始终先于静态文件路由匹配，因此这里放在前端静态配置之后即可。
    drogon::app().setDefaultHandler(dztrader::webui::make_spa_fallback_handler(frontend_dist));

    SPDLOG_INFO("webui starting | listen={}:{} shm_dir={}", cfg.server_listen, cfg.server_port,
                shm_dir.string());
    drogon::app().run();

    // drogon 退出后停止事件通道监听线程
    // dzweb 停止时不调用 unregister（master 的 on_child_exit 负责订阅者列表维护）
    event_monitor->stop();
    // 关闭时终止仍在跑的外部命令并 join 专用线程（#816 AC：在跑命令干净收尾）。
    // 收尾路径的完成回调在 stop() 返回前同步交付，不依赖已停止的 IO 循环。
    process_runner->stop();
    // 策略文件维护线程（#1316）：与 event_monitor / process_runner 一样在 run 返回后显式停止。
    strategy_ctrl->file_maintenance()->stop();
    return 0;
}
