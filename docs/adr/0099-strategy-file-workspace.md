# ADR 0099: 策略文件工作区——根、权限状态机、大文件、传输隔离与审计/备份

## Status

Accepted（2026-12-30，spec #1302 设计会话；用户逐条拍板）。部分取代 [ADR 0090](0090-strategy-management-and-strategy-library.md) 决策 6 中「策略文件 / 日志 / 简介只读与配置编辑」的访问形态（旧 520px Modal 退役；登记路径访问扩为工作区文件管理，配置校验/门禁/etag/原子写仍只有同一份实现）；机械可编辑条件与既有路径安全规则沿用。ADR 0090 原文不改。

## Context

现有策略页「查看内容」是 520px 只读 `Modal`，只覆盖 `entry_source` / `config` / `readme` 三项登记文件与日志，不能浏览目录、上传、下载、重命名或管理文件；原生入口 exe 被当文本读入 `<pre>` 显示乱码；运行中进程与文件写入没有应用层门禁，只靠 OS 锁不可靠（Linux 可 rename 替换运行中 exe、Windows 行为不一）；大文件整体载入、传输与哈希占用 dzweb 单 IO 线程，影响 WS 委托/成交/行情推送；删除/覆盖不可恢复，缺少审计。

## Decision

1. **形态**：复用非模态 `FloatingWindow`，共享浮窗新增 opt-in **最大化/还原** 能力（仅文件工作区开启，策略控制台不开启最大化）与独立 `storageScope`（`dzstrategyfiles`），按用户在本机记忆桌面位置/尺寸（含最大化）；宿主挂在 App 顶层，跨路由常驻（参照 `StrategyConsoleHost`），桌面可拖拽/缩放、平板贴边、手机底部面板（默认接近全屏）；默认 880×640（桌面高度生效并夹 `min(640, 视口高 − 48)`），最小 480×360，最大视口 − 48；订单与旧 520px Modal 不保留第二套可编辑 UI。原「源码 / 配置 / 简介 / 日志」变为工作区内的固定快捷入口 / 只读视图。
2. **根语义与快捷入口**：文件树根 = 策略 `work_dir`（缺省入口 `exe` 父目录，即运行期策略 home，注入 `DZTRADER_STRATEGY_HOME`）；`exe` / `config_path` / `readme_path` / `logs_dir` 根外时进入「已登记快捷入口」固定分组，点击在当前工作区内打开对应文件 / 日志 / 二进制元数据（页面内打开，不外部跳转）；根内已登记文件在树中可见并固定显示。不开放任意绝对路径输入。
3. **权限与路径安全**：全部操作管理员 only（非管理员不渲染入口，服务端 403 `admin_required`）；沿用 JWT Bearer，无 cookie / CSRF 面。路径只接受根相对路径；服务端做规范化与根 containment，拒绝绝对路径、盘符、UNC、NUL、`..` 与任何符号链接 / 重解析点跟随；禁止把系统数据目录（`configs` / `db` / `shm` / `logs` / `cache` / `flow` 等）作为根内可浏览区域；越界、缺失、文件占用、权限、过大、类型不支持分别返回明确错误码与文案，错误不泄漏未授权路径。
4. **权限状态机（应用层门禁，不依赖 OS 锁）**：
   - **运行 / 受保护态**（只读）：`state ∈ {Starting, Running, Stopping}`，或 `restart_pending=true`，或 `enabled=true && state=Stopped`。可浏览、预览（按类型）、下载、新建空文件 / 空目录、上传**新文件**（目标不存在）；禁止编辑已有文本、覆盖上传、删除、移动、重命名。
   - **可写态**：`!enabled && state=Stopped`，或 `state=Crashed && !restart_pending`。对根内**所有文件**（含入口 exe 与日志）支持文本编辑（文本类）、上传替换（二进制类）、删除、移动、重命名、新建、下载；入口 exe 替换只能走二进制上传替换（非文本编辑），同目录唯一临时文件 + 原子替换并保留 POSIX 可执行位 / 权限；对入口 exe 或日志的删除 / 移动 / 重命名 / 覆盖及任何破坏性操作强确认并提示风险；平台绝不由自己自动删除 / 重命名 / 覆盖运行中入口。
   - 登记 `config_path`（无论在根内还是根外快捷入口）的保存始终复用既有不可编辑条件与错误码（`restart_pending` 优先，其次 `strategy_running`）、格式/语法校验、1 MiB 限制、etag 与原子写；只有一份实现。
5. **文件类型 / 大文件**：按扩展名 + shebang / 首行 + 前 8KB 的 NUL 与严格 UTF-8 检查嗅探文本/二进制；未知扩展名文本回退 plaintext。二进制不进入文本编辑器，只提供元数据 + 下载（修复入口 exe 乱码）。文本文件 `≤1 MiB` 可编辑（可写态）；`>1 MiB` 只读预览前 1 MiB 并显示截断提示 + 下载完整文件，绝不把截断内容作为可编辑内容写回；日志只读预览尾部约 256 KiB（按行对齐）+ 手动刷新 / 下载，完整文件可下载；API 支持 offset / 分段读取与 Range，大文件不整体载入内存。
6. **编辑与保存**：CodeMirror 6（现有依赖），按需懒加载语言包：Python、C/C++、JSON、YAML、TOML、INI、Markdown、Shell、plaintext；Markdown 用现有安全渲染。多标签、dirty 圆点、关闭/切换确认、显式保存（拦截 Ctrl/Cmd+S）、无自动保存；保存带 ETag，冲突返回 `etag_mismatch` 并提供比较 / 重载 / 放弃；保存 / 上传 / 删除 / 移动 / 重命名以原子写或服务端事务保证失败不损坏旧文件。
7. **API 收敛**：扩展现有策略文件读取 / 配置保存 / 日志 / 原子写 / etag 实现，不新增第二套长期并存文件模块或第二套读取器。工作区 API 以「策略 + 根相对路径」寻址（列目录、读元数据、分段内容、保存文本、原始字节上传、流式下载、新建、移动/重命名、删除、回收站/历史/恢复、审计查询）；旧 `?kind=` 只作为登记字段快捷入口在同一实现上映射；配置保存复用同一校验 / 门禁 / etag / 原子写。
8. **上传 / 下载与传输隔离**：上传走原始字节 / 流式接收（不经 JSON/base64），下载流式并支持 Range；磁盘读写 / 哈希 / 内容嗅探放到 worker 线程池，不在 dzweb 单 Drogon IO 线程同步处理大文件；限制并发传输数（默认 2）与超时；单文件上传 v1 上限 4 MiB（后续可流式扩容）；目标存在返回冲突 `file_exists`，不静默覆盖；不提高全局 JSON body 上限；上线前后验证 WS 委托/成交/行情推送延迟不受文件传输阻塞。核心交易执行仍走 SHM，文件传输不进入交易路径。
9. **审计**：在 `platform.db` 新增追加式审计表（`strategy_file_audit`）并在结构化日志同时记录；字段覆盖时间、操作人、策略、根相对路径、动作、大小、sha256、结果与失败原因；覆盖写、上传、下载、新建、删除、移动、重命名、恢复等操作都记录（失败也记录），不记录纯浏览/预览读取；默认保留 90 天可配置；工作区提供「操作记录」查看；不把文件内容存审计表。
10. **备份 / 恢复**：文件系统回收站 + 保存 / 覆盖前版本快照；内容落在 `$DZTRADER_HOME/strategy_file_backups/<策略 ID>/` 独立备份区（按策略归档）；`platform.db` 新增备份元数据表（`strategy_file_backups`：原路径、备份路径、大小、sha256、操作人、动作/原因、保留期、恢复状态），只存元数据 / 引用；默认保留最近 **5 版 / 30 天**可配置；工作区提供「回收站 / 历史」查看与恢复；v1 不引入 Git；大内容不塞 SQLite；备份 / 恢复操作也写审计。
11. **配置**：`webui.json` 新增 `strategy_files` 段：`max_versions_per_file`（默认 5，0 表示不留版本）、`version_retention_days`（默认 30）、`audit_retention_days`（默认 90）、`max_concurrent_transfers`（默认 2）、`transfer_timeout_sec`（默认 120）；非法值拒绝加载/回退默认并按既有配置校验报错；不暴露到 `/api/settings/webui` 写入面（进程级启动读取）。

**为什么不用另一种方案**：

- **不继续用 `Modal`**：工作区需要与仪表盘/策略页并看、跨路由常驻、最大化与位置记忆；模态遮罩阻断盯盘，与共享非模态浮窗能力重复。
- **不只做路径白名单的只读查看器**：用户明确需要运行中安全创建、可写态完整文件管理（含 exe/日志）、回收站与版本恢复、审计。
- **不依赖 OS 文件锁作为运行门禁**：Linux 运行中 exe 可被同目录临时文件 rename 替换、Windows 锁行为不一致且常被策略自己打开；门禁必须由应用层按状态判定。
- **不引入 Monaco / LSP / Git（v1）**：CodeMirror 6 已是现有依赖且足以高亮；Monaco 体积大、LSP 需要语言服务器；Git 对大二进制 / 日志 / 数据不适用且增加部署复杂度——v1 用审计表 + 文件系统回收站/快照，Git 仅留作后续纯文本可选版本历史评估。
- **不把大文件内容塞 SQLite / 不把备份建成第二个内容库**：SQLite 存大二进制会放大写锁与库体积；DB 只存元数据与引用，内容留在独立文件系统区域。
- **不在 dzweb IO 线程直接读写 / 哈希**：单 IO 线程负责 WS 推送与路由，任何大文件同步处理都会拖慢交易与行情推送；worker 线程池隔离并限制并发。
- **不新写一套文件 API 并保留旧端点实现**：两套路径规则、etag 与原子写会漂移；旧 `?kind=` 作为快捷入口映射到同一实现。

## Consequences

- 正面：策略文件从只读 Modal 升级为可跨路由的完整工作区；运行中与可写态边界清晰，不依赖 OS 偶然行为；大文件 / 日志 / 二进制有明确展示规则；文件写操作可审计、可恢复；传输不阻塞实时推送。
- 负面：新增 worker 线程池、审计/备份表与保留清理任务；`platform.db` 增两张表；`FloatingWindow` 增加最大化能力与文件工作区宿主；`webui.json` 增配置段；旧 `StrategyContentViewer` Modal 及其前端测试重写。
- 文档：契约 `rest` §2.14（文件工作区端点 / 错误表）与 §4（工作区 UI 义务）、`process`（`work_dir` 根/字段语义）、`webui-ws`（`notify_ui` 不解数列入本条）；`DESIGN.md`（非模态浮窗可调/最大化、文件工作区、订单反馈）、`docs/components/dzweb.md`（文件工作区后端/前端/审计备份）、`GLOSSARY.md`（策略文件工作区）；`docs/frame_contracts/rest.md` 中 `strategy_file_audit` / `strategy_file_backups` 等计划符号待实现后清除 pending-symbol 标注。
- 实现票：#1313（只读浏览 / 预览 / 下载）、#1314（文本编辑 / 保存 / 冲突）、#1315（文件管理与传输隔离）、#1316（审计、回收站与版本恢复）。
- 测试接缝：扩 `strategy_controller_test.cpp` / `strategy_config_test.cpp` / `repository_test.cpp`；新增前端 `StrategyFileHost.spec.ts`；重写 `StrategyContentViewer.spec.ts` / `FloatingWindow.spec.ts` / `floatingWindow.spec.ts` / `StrategyView.spec.ts` / `api/strategies.spec.ts`；真实浏览器 / 真栈 / Windows 验收项标 `⏳`。

## Amend (#1315)

**文件管理与传输隔离实现落点（#1316 保持未实现）**：

- **传输隔离**：`StrategyTransferPool` worker 线程池默认 `max(4, max_concurrent_transfers + 2)` 线程 + 独立计时线程；上传 / 下载共享 `max_concurrent_transfers`（默认 2）在途槽位（transfer 槽入队即占、排队中也算并发；排队中超时任务不执行 work 且不再 complete；complete / on_timeout 恰一次），超限 429 `too_many_transfers`；所有文件 / 日志 / 配置读写 handler 的磁盘工作（读写 / 哈希 / 嗅探 / 传输）进 worker（transfer 与 background 任务均受 `transfer_timeout_sec` 约束；控制台 3 端点保持同步不迁池），不在 Drogon IO 线程；超时 504 `{"error":"transfer timeout"}`（**不新增 `code`**，WARN 日志）；单文件上传 v1 上限 4 MiB（`kStrategyUploadLimit`；handler 内校验 >4 MiB → 413 `file_too_large` 且不占槽；真实 HTTP 由 Drogon 全局 4 MiB body 上限兜底，不提高全局 JSON body 上限）。
- **写目标占用（`file_busy`）**：应用层写目标占用表 `StrategyWritePathLocks`（不依赖 OS 锁）：写操作提交 worker 前按规范化目标路径占位（move 占 from+to；delete / create / upload / save / config 占目标），同一路径有在途写（含排队）→ 409 `file_busy`；complete / timeout 两种回调释放恰一次；与运行态门禁（按进程镜像状态）正交。
- **确认门禁排序**：非配置保存「路径 / 存在 / 类型 / 入口 exe 403 → 既有 >1 MiB 413 `file_too_large` → 状态门 409 `strategy_read_only` → `confirmation_required`（`.log` / `logs_dir` 子树 / 登记 readme）→ etag → 新大小 413 → NUL 400 → 原子写」；配置目标保存（`save_registered_config_content`，新增 `require_confirm` / `confirmed` 与 `StrategyConfigSaveStatus::ConfirmRequired`）「既有 >1 MiB 413 `config_too_large` / 缺失 404 → 状态门 `restart_pending` 优先、其次 `strategy_running` → `confirmation_required` → etag → 语法 / 格式 / 大小校验 → 原子写」；`PUT /files/content` 对日志 / 登记文件（含根内 config / readme）需 `confirm:true`，`PUT /config` 保持无 confirm；上传替换受保护登记集合需 `confirm:true`，新目标两态皆可且无需 confirm；配置目标上传复用配置门禁、格式 / 语法校验、1 MiB 限制与原子写（`save_registered_config_bytes`，无 etag 输入、成功返回 etag）。受保护登记集合 = 登记 exe / config / readme / logs_dir 本身、`logs_dir` 子树、任意 `.log` 文件；删除 / 移动时含作为这些登记路径祖先的目录。
- **上传原子写与入口 exe**：上传走原始字节（`kStrategyUploadLimit` 4 MiB，不经 JSON / base64）；`write_strategy_upload_atomic` 同目录唯一 `.dzweb-upload-*` 临时文件（`O_CREAT` / `O_EXCL`）+ 写满 + rename 原子替换；替换已有目标保留既有 POSIX 权限位（含可执行位）；失败清理临时文件且旧文件保持原样；`StrategyFileUploadWriteResult` 的 `exists_conflict` 竞态 → 409 `file_exists`；入口 exe 替换只能走二进制上传（文本保存仍 403 `file_forbidden`）；成功文本文件返回与 GET 同源 etag（二进制空），上传成功日志含 `size` + `sha256`（worker 内计算）；`StrategyWorkspacePathResult` 增补 `exists` / `is_directory` / `is_regular`。
- **配置段**：`webui.json` 新增 `strategy_files` 段（`StrategyFilesConfig` / `WebuiConfig::strategy_files`）本票只落地 `max_concurrent_transfers`（默认 2，合法 1..64）与 `transfer_timeout_sec`（默认 120，合法 1..3600）；非法字段（非整数 / bool / 超范围）逐字段独立回退默认并打 ERROR 日志，`strategy_files` 非对象时整段回退默认并打 ERROR（不拒绝启动、不抛异常）；`generate_default_config` 生成恰 2 字段；其余 3 字段（max_versions_per_file / version_retention_days / audit_retention_days）与 strategy_file_audit / strategy_file_backups 两表随 #1316 落地；不暴露到 `/api/settings/webui`。
- **删除语义（#1315 边界）**：`POST /files/delete` 本票成功返回 200 `{"ok":true}`（**严格单字段，无 backup_id**）、永久删除文件（remove）/ 目录（递归 remove_all）（仅 writable；根 403 `file_forbidden`；受保护登记集合需 `confirm:true`）；backup_id / 回收站 / 审计随 #1316 落地（决策 9–10 不变）。
- **路径校验**：`validate_strategy_relative_path` 增补拒绝每段 `< > : " | ? *`、每段以 `.` / 空格结尾、Windows 保留设备名（CON / PRN / AUX / NUL / COM1..9 / LPT1..9，大小写不敏感、可带扩展名），统一 400 `invalid_path`；`resolve_strategy_workspace_write_path` 允许目标不存在（父目录须存在且为目录，否则 404 `file_not_found`；目标为符号链接（含悬空）或父成分含符号链接 → 403 `file_forbidden`）；root 空路径返回 Ok+exists+dir，由各端点按语义处理（create 400 `invalid_path`、delete / move from 403 `file_forbidden`、to=root 409 `file_exists`）。
- **契约清理**：`docs/frame_contracts/rest.md` 删除本票 5 条 `pending-symbol`（`confirmation_required` / `file_busy` / `too_many_transfers` / `max_concurrent_transfers` / `transfer_timeout_sec`）；其余 #1316 的 `pending-symbol`（`strategy_file_audit` / `strategy_file_backups` / `max_versions_per_file` / `version_retention_days` / `audit_retention_days` / `backup_id` / `original_path` / `restored_at`）继续保留。本 Amend 不改变决策 1–11 的语义。
