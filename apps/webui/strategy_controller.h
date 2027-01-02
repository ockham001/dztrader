#ifndef DZTRADER_WEBUI_STRATEGY_CONTROLLER_H_
#define DZTRADER_WEBUI_STRATEGY_CONTROLLER_H_

#include <drogon/HttpController.h>
#include <dztrader/platform/process.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

#include "controller_base.h"
#include "process_mirror.h"
#include "repository.h"
#include "shm_writer.h"
#include "strategy_config.h"
#include "strategy_domain_service.h"
#include "strategy_file_audit.h"
#include "strategy_files.h"
#include "strategy_io_query.h"

namespace dztrader::webui {

/// 策略管理 REST（契约 rest §2.14，issue #1006）：
/// - `GET /api/strategies`（任意已认证用户）：读 `process_config` / `process_status` 镜像，
///   返回 200 `{"items":[...]}`（按 `name` 升序、仅 `category=="strategy"` 条目、含实时状态；
///   `name` / `kind` 为派生值）；
/// - `POST /api/strategies`（admin）：预校验（不接受 `name`/`kind`，策略 ID 与 kind 由 `exe`
///   派生；重名预检按 ASCII 小写比较）后分配 request_id、写 `REQUEST_STRATEGY_REGISTER`
///   （帧 payload 不含 `name`/`kind`），返回 202 `{"request_id": <int>}`（结果经
///   `RTN_STRATEGY_REGISTER` → WS `strategy_register_result` 发给发起用户）；
/// - `GET /api/strategies/path-browse?path=<绝对路径>`（admin；issue #1379，契约 rest §2.14
///   「路径浏览」/ ADR 0102）：只读路径浏览（任意绝对路径列目录、无黑名单 / 白名单、不写
///   审计、不走帧）；非 admin 403 `admin_required`；`path` 非绝对 / 含 NUL / 指向非目录
///   400 `invalid_path`；不存在 / 不可访问 404 `file_not_found`；仅 OS 权限不足 403
///   `file_forbidden`；其它读目录失败 500 `{"error":"path browse failed"}`（无 code）；
///   缺省 POSIX 从 `/` 起、Windows 返回 `path:null` + `entries:[]` 由 `roots` 选盘；
///   条目含隐藏项、无过滤、按 `name` 升序，符号链接按目标类型归类、悬空链接不列出。
/// - `PATCH /api/strategies/{id}`（admin）：拒绝不可改字段后写 `SET_PROCESS_CONFIG`
///   （target=策略 ID，config=patch），返回 200 `{"ok":true}`（仅表示已写通道）。
/// - `POST /api/strategies/{id}/start|stop` 与 `DELETE /api/strategies/{id}`（admin）：
///   限定策略类别后写 `REQUEST_PROCESS_CONTROL`（Start/Stop/Remove，target=策略 ID），
///   返回 200 `{"ok":true}`（仅表示已写通道）。
/// - `GET /api/strategies/{id}/file?kind=entry_source|config|readme`（admin）：只读登记路径
///   （`..` / 系统配置 / 入口文件边界判定复用 `platform::validate_strategy_path_field`），
///   1 MiB 上限（config 超限 413）、config 带 etag（issue #1008）。
/// - `GET /api/strategies/{id}/logs` 与 `GET /api/strategies/{id}/logs/content?name=<file>`
///   （admin）：列出 / 读取登记 `logs_dir` 下的 `*.log` 普通文件；目标越界 / 系统配置 /
///   入口文件保护同文件读取（issue #1008）；日志默认读尾部 256 KiB（按行对齐）。
/// - 策略文件工作区只读端点（admin；issue #1313，契约 rest §2.14 / ADR 0099）：
///   `GET .../files`（列目录）、`.../files/stat`（元数据）、`.../files/content`（文本
///   全文 / 分段 / 日志尾部）、`.../files/download`（原始字节流式下载 + 单段 Range）；
///   旧快捷入口 `GET .../file/stat?kind=`、`GET .../file/download?kind=` 与
///   `GET .../logs/download?name=` 映射到同一实现；`GET .../file?kind=` 二进制返回
///   400 `not_text_file`、`kind=config` >1 MiB 返回 413 `config_too_large`。
/// - `PUT /api/strategies/{id}/files/content`（admin；issue #1314，契约 rest §2.14 /
///   ADR 0099）：保存已有文本文件。预检顺序 admin 403 → 目标策略 404 → body 400
///   （`invalid_json` / `invalid_body`，`confirm` 仅校验 bool 类型）→ 路径 400
///   `invalid_path` / 403 `file_forbidden` → 目标存在 404 `file_not_found` → 目录 / 非普通
///   文件 400 `not_text_file` → 入口 exe 403 `file_forbidden` → 配置目标复用配置保存核心
///   （状态门禁 `restart_pending` 优先 / `strategy_running` → etag → 校验 → 原子写；写失败
///   500 `config write failed` 无 code）→ 非配置：probe → 二进制 400 `not_text_file` →
///   既有文件 >1 MiB 413 `file_too_large` → 可写门禁 409 `strategy_read_only` →
///   409 `etag_mismatch` → 新内容 >1 MiB 413 `file_too_large` → 400 `invalid_text_content`
///   → 原子写（失败 500 `file_write_failed`）；成功 200 `{"ok":true,"etag":<新 etag>}`。
/// - `PUT /api/strategies/{id}/config`（admin）：按进程镜像权威字段判定可编辑条件
///   （409 `restart_pending` / `strategy_running`）、etag 乐观并发（409 `etag_mismatch`）、
///   大小 / 格式 / 语法校验（413 / 400）后原子写（issue #1009）。
/// - `GET /api/strategies/{id}/console/io?before_id=&limit=`（admin）：按 id 游标分页读取
///   策略库 `strategy_io` 历史（最新在前）；库缺失 / 版本不符 / 损坏 / 等锁 / 查询失败按
///   契约 rest §2.9.8 五码返回 200 降级空态（不重建库、不返回 5xx；issue #1010）。
/// - `GET /api/strategy-console/config`（任意已认证用户）：读镜像
///   `dztraderd.strategy_console_config` 返回全量四字段对象；镜像未就绪回 503（无 code）。
/// - `PUT /api/strategy-console/config`（admin）：校验全量四字段正整数后写
///   `SET_STRATEGY_CONSOLE_CONFIG`（无 instance_id），返回 200 `{"ok":true}`
///   （仅表示已写通道；生效信号 = WS `strategy_console_config`；issue #1011）。
/// - `POST /api/strategies/{id}/console/input`（admin）：admin 403 → 目标 404 →
///   请求体 400（`invalid_json` / `invalid_body`）→ 状态非 `Running` 409
///   `strategy_not_running` → 超过单页上限 1 MiB 400 `input_too_long`（不截断）→
///   写 `UI_INPUT`（instance_id=策略 ID，payload=content 原样字节）→ 调用注入的回显回调 →
///   200 `{"ok":true}`；writer 未就绪 / 写失败回 503 且不回显（issue #1013）。
/// WS 实时输出与订阅属 #1012。
class StrategyCtrl : public drogon::HttpController<StrategyCtrl, false>, public ControllerBase {
public:
    StrategyCtrl(
        std::shared_ptr<Repository> repo,
        std::shared_ptr<ShmWriter> shm_writer,
        std::shared_ptr<ProcessMirror> process_mirror,
        StrategyDomainService& strategy_domain,
        StrategyIoQueryService::DbPathProvider strategy_db_path = {},
        std::function<void(const std::string&, const std::string&)> strategy_input_echo = {},
        StrategyTransferConfig transfer_config = {},
        std::shared_ptr<StrategyTransferPool> transfer_pool = nullptr,
        std::shared_ptr<StrategyWritePathLocks> write_locks = nullptr,
        std::filesystem::path backup_root = {},
        StrategyFileRetentionConfig retention_config = {},
        std::shared_ptr<StrategyFileMaintenance> maintenance = nullptr);

    /// 析构前先停止维护对象（后台线程不残留到成员销毁之后）。
    ~StrategyCtrl();

    /// 文件维护对象（main 调用 `->start()`；测试可 `->run_once()`）。
    std::shared_ptr<StrategyFileMaintenance> file_maintenance() const;

    METHOD_LIST_BEGIN
    ADD_METHOD_TO(StrategyCtrl::list, "/api/strategies", drogon::Get);
    ADD_METHOD_TO(StrategyCtrl::browse_path, "/api/strategies/path-browse", drogon::Get);
    ADD_METHOD_TO(StrategyCtrl::create, "/api/strategies", drogon::Post);
    ADD_METHOD_TO(StrategyCtrl::patch, "/api/strategies/{1}", drogon::Patch);
    ADD_METHOD_TO(StrategyCtrl::start, "/api/strategies/{1}/start", drogon::Post);
    ADD_METHOD_TO(StrategyCtrl::stop, "/api/strategies/{1}/stop", drogon::Post);
    ADD_METHOD_TO(StrategyCtrl::remove, "/api/strategies/{1}", drogon::Delete);
    ADD_METHOD_TO(StrategyCtrl::read_file, "/api/strategies/{1}/file", drogon::Get);
    ADD_METHOD_TO(StrategyCtrl::stat_registered_file, "/api/strategies/{1}/file/stat", drogon::Get);
    ADD_METHOD_TO(StrategyCtrl::download_registered_file,
                  "/api/strategies/{1}/file/download",
                  drogon::Get);
    ADD_METHOD_TO(StrategyCtrl::save_config, "/api/strategies/{1}/config", drogon::Put);
    ADD_METHOD_TO(StrategyCtrl::list_logs, "/api/strategies/{1}/logs", drogon::Get);
    ADD_METHOD_TO(StrategyCtrl::read_log_content, "/api/strategies/{1}/logs/content", drogon::Get);
    ADD_METHOD_TO(StrategyCtrl::download_log, "/api/strategies/{1}/logs/download", drogon::Get);
    ADD_METHOD_TO(StrategyCtrl::list_workspace_files, "/api/strategies/{1}/files", drogon::Get);
    ADD_METHOD_TO(StrategyCtrl::stat_workspace_file, "/api/strategies/{1}/files/stat", drogon::Get);
    ADD_METHOD_TO(StrategyCtrl::read_workspace_content,
                  "/api/strategies/{1}/files/content",
                  drogon::Get);
    ADD_METHOD_TO(StrategyCtrl::save_workspace_content,
                  "/api/strategies/{1}/files/content",
                  drogon::Put);
    ADD_METHOD_TO(StrategyCtrl::download_workspace_file,
                  "/api/strategies/{1}/files/download",
                  drogon::Get);
    ADD_METHOD_TO(StrategyCtrl::upload_workspace_file,
                  "/api/strategies/{1}/files/upload",
                  drogon::Post);
    ADD_METHOD_TO(StrategyCtrl::create_workspace_file,
                  "/api/strategies/{1}/files/create",
                  drogon::Post);
    ADD_METHOD_TO(StrategyCtrl::rename_workspace_file,
                  "/api/strategies/{1}/files/rename",
                  drogon::Post);
    ADD_METHOD_TO(StrategyCtrl::delete_workspace_file,
                  "/api/strategies/{1}/files/delete",
                  drogon::Post);
    ADD_METHOD_TO(StrategyCtrl::list_workspace_trash,
                  "/api/strategies/{1}/files/trash",
                  drogon::Get);
    ADD_METHOD_TO(StrategyCtrl::restore_workspace_file,
                  "/api/strategies/{1}/files/restore",
                  drogon::Post);
    ADD_METHOD_TO(StrategyCtrl::list_workspace_audit,
                  "/api/strategies/{1}/files/audit",
                  drogon::Get);
    ADD_METHOD_TO(StrategyCtrl::console_io, "/api/strategies/{1}/console/io", drogon::Get);
    ADD_METHOD_TO(StrategyCtrl::console_input, "/api/strategies/{1}/console/input", drogon::Post);
    ADD_METHOD_TO(StrategyCtrl::get_console_config, "/api/strategy-console/config", drogon::Get);
    ADD_METHOD_TO(StrategyCtrl::put_console_config, "/api/strategy-console/config", drogon::Put);
    METHOD_LIST_END

    void list(const drogon::HttpRequestPtr& req,
              std::function<void(const drogon::HttpResponsePtr&)>&& callback);
    void browse_path(const drogon::HttpRequestPtr& req,
                     std::function<void(const drogon::HttpResponsePtr&)>&& callback);
    void create(const drogon::HttpRequestPtr& req,
                std::function<void(const drogon::HttpResponsePtr&)>&& callback);
    void patch(const drogon::HttpRequestPtr& req,
               std::function<void(const drogon::HttpResponsePtr&)>&& callback,
               const std::string& id);
    void start(const drogon::HttpRequestPtr& req,
               std::function<void(const drogon::HttpResponsePtr&)>&& callback,
               const std::string& id);
    void stop(const drogon::HttpRequestPtr& req,
              std::function<void(const drogon::HttpResponsePtr&)>&& callback,
              const std::string& id);
    void remove(const drogon::HttpRequestPtr& req,
                std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                const std::string& id);
    void read_file(const drogon::HttpRequestPtr& req,
                   std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                   const std::string& id);
    void stat_registered_file(const drogon::HttpRequestPtr& req,
                              std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                              const std::string& id);
    void download_registered_file(const drogon::HttpRequestPtr& req,
                                  std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                                  const std::string& id);
    void save_config(const drogon::HttpRequestPtr& req,
                     std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                     const std::string& id);
    void list_logs(const drogon::HttpRequestPtr& req,
                   std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                   const std::string& id);
    void read_log_content(const drogon::HttpRequestPtr& req,
                          std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                          const std::string& id);
    void download_log(const drogon::HttpRequestPtr& req,
                      std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                      const std::string& id);
    void list_workspace_files(const drogon::HttpRequestPtr& req,
                              std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                              const std::string& id);
    void stat_workspace_file(const drogon::HttpRequestPtr& req,
                             std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                             const std::string& id);
    void read_workspace_content(const drogon::HttpRequestPtr& req,
                                std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                                const std::string& id);
    void save_workspace_content(const drogon::HttpRequestPtr& req,
                                std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                                const std::string& id);
    void download_workspace_file(const drogon::HttpRequestPtr& req,
                                 std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                                 const std::string& id);
    void upload_workspace_file(const drogon::HttpRequestPtr& req,
                               std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                               const std::string& id);
    void create_workspace_file(const drogon::HttpRequestPtr& req,
                               std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                               const std::string& id);
    void rename_workspace_file(const drogon::HttpRequestPtr& req,
                               std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                               const std::string& id);
    void delete_workspace_file(const drogon::HttpRequestPtr& req,
                               std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                               const std::string& id);
    void list_workspace_trash(const drogon::HttpRequestPtr& req,
                              std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                              const std::string& id);
    void restore_workspace_file(const drogon::HttpRequestPtr& req,
                                std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                                const std::string& id);
    void list_workspace_audit(const drogon::HttpRequestPtr& req,
                              std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                              const std::string& id);
    void console_io(const drogon::HttpRequestPtr& req,
                    std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                    const std::string& id);
    void console_input(const drogon::HttpRequestPtr& req,
                       std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                       const std::string& id);
    void get_console_config(const drogon::HttpRequestPtr& req,
                            std::function<void(const drogon::HttpResponsePtr&)>&& callback);
    void put_console_config(const drogon::HttpRequestPtr& req,
                            std::function<void(const drogon::HttpResponsePtr&)>&& callback);

private:
    /// 启动 / 停止 / 移除共用流程（契约 rest §2.14）：先 admin 403，再策略类别 404，
    /// 再写通道 503，成功写 `REQUEST_PROCESS_CONTROL` 并返回 200 `{"ok":true}`。
    void dispatch_process_control(const drogon::HttpRequestPtr& req,
                                  std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                                  const std::string& id,
                                  platform::ProcessAction action);

    /// 构造原始字节下载响应（契约 rest §2.14 工作区 download）：单段 `Range`（200 / 206）、
    /// 非法 / 多段 / 越界 416 `range_not_satisfiable`；响应头 `Content-Disposition:
    /// attachment; filename*=UTF-8''...`、`Content-Type: application/octet-stream`、
    /// `X-Content-Type-Options: nosniff`、`Accept-Ranges: bytes`。
    static drogon::HttpResponsePtr make_strategy_download_response(
        const drogon::HttpRequestPtr& req,
        const std::filesystem::path& normalized_path,
        std::uint64_t file_size,
        const std::string& filename);

    /// 将共享配置保存核心 `save_registered_config_content` 的结果映射为 HTTP 响应
    /// （`PUT .../config` 与工作区配置目标共用同一映射，issue #1314）：
    /// 409 `restart_pending`（优先）/ `strategy_running` / `etag_mismatch`；
    /// 413 `config_too_large`；404 `file_not_found`；400 `unsupported_config_format` /
    /// `invalid_config_syntax`（附 1 起始 `line` / `column` 与可读 `error`）；
    /// 500 `{"error":"config write failed"}`（无 code，含失败日志）；
    /// 200 `{"ok":true,"etag":<新 etag>}`（含成功日志）。
    static drogon::HttpResponsePtr make_config_save_response(
        const StrategyConfigSaveResult& saved,
        const std::string& strategy_id,
        const std::filesystem::path& normalized_path,
        std::size_t content_size);

    /// 统一 pool 任务封装（契约 rest §2.14 / ADR 0099 传输隔离）：
    /// `transfer=true` 走 `submit_transfer`（受 `max_concurrent_transfers` 限制），否则
    /// `submit_background`；超并发 → 429 `too_many_transfers`；超时 → 504
    /// `{"error":"transfer timeout"}`（无 code）+ WARN；成功 → callback(work())；
    /// complete / on_timeout 恰好回调一次。
    void run_pool_task(bool transfer,
                       std::function<drogon::HttpResponsePtr()> work,
                       std::function<void(const drogon::HttpResponsePtr&)> callback,
                       std::function<void(const std::string&)> audit_failure = {});

    /// 带写占用清理的 pool 任务封装：cleanup（释放写占用）在成功 / 超时 / 失败回调里
    /// 恰好执行一次，避免超时或并发路径泄漏写占用。
    void run_pool_task_locked(bool transfer,
                              std::function<void()> cleanup,
                              std::function<drogon::HttpResponsePtr()> work,
                              std::function<void(const drogon::HttpResponsePtr&)> callback,
                              std::function<void(const std::string&)> audit_failure = {});

    std::shared_ptr<ShmWriter> shm_writer_;
    std::shared_ptr<ProcessMirror> process_mirror_;
    StrategyDomainService& strategy_domain_;
    StrategyIoQueryService strategy_io_query_;
    /// 控制台输入写帧成功后的回显回调（strategy_id, content）；生产装配为
    /// ws_ctrl->forward_strategy_input_echo，默认空（测试可不注入）。
    std::function<void(const std::string&, const std::string&)> strategy_input_echo_;
    /// 策略文件读写 worker 线程池（默认按 transfer_config 自建）。
    std::shared_ptr<StrategyTransferPool> transfer_pool_;
    /// 应用层写目标占用表（默认自建；同一规范化路径并发写 → 409 file_busy）。
    std::shared_ptr<StrategyWritePathLocks> write_locks_;
    /// 策略文件备份区根（默认 `home()/strategy_file_backups`，issue #1316）。
    std::filesystem::path backup_root_;
    /// 审计 / 版本 / 回收站保留配置（默认 5 版 / 30 天 / 90 天，issue #1316）。
    StrategyFileRetentionConfig retention_config_;
    /// 文件维护对象（默认自建；main 调用 `->start()`，析构前 `->stop()`）。
    std::shared_ptr<StrategyFileMaintenance> maintenance_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_STRATEGY_CONTROLLER_H_
