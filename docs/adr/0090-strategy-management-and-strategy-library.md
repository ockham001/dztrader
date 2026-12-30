# ADR 0090: 策略管理与策略库

## Status

Accepted（2026-12-20，设计会话 #1003 收敛 + #1004 契约落盘；用户拍板控制台订阅制、读权限收紧为 admin、策略 I/O 保留完整 1MB 原文、帧号方案、接受主进程重启期间 I/O 缺口）

## Context

策略是平台里唯一仍需手工改 `dztraderd.json` 并重启主进程才能管理的对象，WebUI「策略」页长期是占位页；`OUTPUT_UI` 没有消费方、`UI_INPUT` 无历史、`OUTPUT_UI`/`UI_INPUT` 到达主进程事件通道后无人持久化（`handle_frame` 默认落到 `instance_id != name_` 判断而被丢弃）；策略判定散落为前端 `startsWith('stg_')` 前缀与日志筛选；`process_config` 校验/持久化只认 `args/env/restart/display_name`，策略专用字段丢失；策略启动无「期望运行态」，`start_all` 无条件拉起、Stop 不清理等待行情源的 pending、自动重启不检查用户意图；Python 策略以解释器为入口启动时身份 stem 变成 `python3`/`python`，所有 Python 策略撞同一身份；策略控制台若把 `OUTPUT_UI` 继续广播给全部连接，读权限无法收紧；主进程崩溃到重启期间事件通道中的 I/O 天然不可回补。

本仓既有约束：帧契约先行（general §3/§11.3）、主进程是进程编排与事件通道的权威写者（`docs/components/dztraderd.md`）、帧值只写两个帧类型头文件、事件驱动无轮询（AGENTS §三）。

## Decision

1. **策略身份与显式注册。** 策略只有**策略 ID**（无「策略名」/`display_name`）：默认取入口文件名去扩展名、全局唯一、不含路径分隔符、≤63 字节；v1 只做显式注册，不做默认目录发现。新增 `DZ_FRAME_REQUEST_STRATEGY_REGISTER`/`DZ_FRAME_RTN_STRATEGY_REGISTER`（0–31 段内追加）：dzweb 携带完整策略条目 + `request_id`，主进程校验（策略 ID、必填项、`exe` 存在且可执行、`kind` 与扩展名、`md_source` 已注册、显式 `python` 可执行、路径合法、重名）后由**主进程单写者**原子写入 `dztraderd.json`、注册 registry 与 process config store，推 `RTN_PROCESS_CONFIG` 全量与一条 `RTN_PROCESS_STATUS`（`Stopped`、`enabled=false`），再回带 `request_id` 的结果；失败不改配置。移除只停止运行中进程并删除配置条目，不删磁盘文件；`exe`/`kind` 不可热改（改为移除重加）；`enabled` 只由 Start/Stop 修改。

2. **期望运行态 `enabled` 贯穿生命周期。** Start 请求被受理即置 `enabled=true` 并持久化、Stop 被受理即置 `enabled=false` 并持久化，被拒请求不改；`Crashed`、正常退出（exit 0）、自动重启都不改变 `enabled`。主进程启动只拉起 `enabled=true` 的策略；等待行情源就绪与自动重启前都检查 `enabled`；Stop 清等待行情源集合（pending）并取消挂起重启定时器；`RTN_PROCESS_STATUS` 新增权威可选字段 `restart_pending`（退避等待重启期间为 true），`Crashed` 的 `message` 保留退出码与重启信息。前端用 `enabled`+`state`+`restart_pending` 推导展示态（映射表在契约 rest §4 唯一定义）。

3. **统一策略判据进入 `process_config`，移除前缀嗅探。** 策略条目显式携带 `category: "strategy"` 与策略专用字段（`kind`/`md_source`/`exe`/`work_dir`/`python`/`config_path`/`readme_path`/`logs_dir`/`enabled`）；非策略条目不得出现这些字段；策略条目**不写 `display_name`**（`RTN_PROCESS_STATUS.display_name` 对策略为空）；`SET_PROCESS_CONFIG` 可改 `args`/`env`/`restart`/`md_source`/`work_dir`/`python`/`config_path`/`readme_path`/`logs_dir`，不可改 `name`/`exe`/`kind`/`enabled`/`category`。全仓不再用 `startsWith('stg_')` 判策略，前端以 `category` 为唯一判据；`stg.<name>` 仅保留为内部通道身份（`strategy_identity`），`stg_demo` 示例名保留。

4. **策略库所有权。** 策略库是独立 SQLite 文件 `$DZTRADER_HOME/db/strategy.db`：**主进程唯一写者，dzweb 只读查询**，不与其它库 `ATTACH`；新增路径访问器 `paths::strategy_db()`。首期 schema `PRAGMA user_version = 1`：`strategy_io(id INTEGER PRIMARY KEY AUTOINCREMENT, strategy_id TEXT NOT NULL, direction TEXT NOT NULL CHECK(direction IN ('in','out')), ts INTEGER NOT NULL, content TEXT NOT NULL)` + `idx_strategy_io_sid_id(strategy_id, id)` + `idx_strategy_io_ts(ts)`。主进程启动期先于 SHM 与子进程做 ensure/migrate；损坏或版本不符时连同 `-wal`/`-shm` 改名保留后新建、不阻塞启动（改名重建意味着历史丢失，为既有 1.0.0 前语义）；失败降级不阻塞启动；写端 `busy_timeout=15000`、建库设置 WAL，dzweb 只读连接 `busy_timeout=200ms`、探测到库缺失/版本不符/损坏返回降级空态且不重建；`strategy_io` 不可重建。将来参数备份、二进制备份作为同库新表经 `user_version` 迁移（大二进制落文件、表内仅存引用），写入仍必须经主进程；v1 不实现。**写入路径**：主进程在 io_context 线程解析 `OUTPUT_UI`/`UI_INPUT` 后只做纯内存入队（**SQLite 不跑在 io_context 线程**）；独立后台写线程消费有界队列（容量写死，如 4096 条），溢出丢最旧、累计丢弃计数并限频 WARN，绝不阻塞 io_context；批量短事务写入；`ts` 取主进程收到帧的 UTC 毫秒；`content` 保留完整原文（最大到 SDK 单页上限约 1 MiB，不截断、不设字节上限），非法 UTF-8 字节落库前替换为 U+FFFD；`UI_INPUT`/`OUTPUT_UI` 在 `handle_frame` 第一层分支处理，按扩展头 `data_size` 取 payload（不用 `strlen`）。

5. **保留配置与清理。** `dztraderd.json` 的 `strategy_console` 段：`max_rows_per_strategy`（默认 5000）、`max_age_days`（默认 30）、`max_total_rows`（默认 100000）、`cleanup_interval_sec`（默认 3600，正整数，最小钳制 60 秒）；由主进程读取/校验/持久化，非法值拒绝且旧值保留。新增 `DZ_FRAME_SET_STRATEGY_CONSOLE_CONFIG`/`DZ_FRAME_RTN_STRATEGY_CONSOLE_CONFIG`（32–63 段内追加）：`SET` 成功持久化并回全量生效值、`QUERY_FULL_SNAPSHOT` 响应时主进程推一条 `RTN`（启动完成后也推一条），dzweb 镜像为 `strategy_console_config` 域并推 WS `strategy_console_config`；REST 入口 `GET/PUT /api/strategy-console/config`。后台维护任务按定时器触发，执行顺序：按 `ts` 删超龄行 → 每策略超 `max_rows_per_strategy` 删最旧 → 总量超 `max_total_rows` 删最旧；每批 `LIMIT` 件、短事务、批间让出；`VACUUM` 不在每轮做，仅 freelist 占比高时尽力而为并捕获 BUSY，配合 `wal_checkpoint(TRUNCATE)` 或等价；清理不得触碰未来备份表。

6. **控制台订阅制与权限收紧。** `OUTPUT_UI` 不再由 dzweb `broadcast_to_all`：只向经 `subscribe_strategy_output` 订阅该策略的控制台连接转发（WS `strategy_output{strategy_id, direction, ts, content}`，`direction="out"`），同一策略的多个订阅连接都收到；输入回显同样只发订阅连接（`direction="in"`，由 dzweb 在接受输入时发出）；未订阅连接零输出；发送失败沿用 log tail 连续失败 3 次退订口径并推 `strategy_output_unsubscribed{strategy_id, reason}`，策略被移除同理；非管理员订阅被拒（WS `error`）不建立订阅。权限：策略内容（入口源码、配置、简介、日志、控制台历史与实时输出）与输入、订阅、写操作**仅 admin**；策略列表与状态对登录用户可见；`GET /api/strategy-console/config` 登录用户可读。文件/日志/简介只接受策略条目登记的路径与 `logs_dir` 下 `*.log`，规范化路径并拒绝 `..` 与符号链接逃逸，拒绝把系统配置文件或策略入口登记为可写配置；配置编辑仅在 `enabled=false && state=Stopped` 或 `state=Crashed && restart_pending=false` 时允许（运行中/等待行情源/停止中/挂起重启返回 409 带 `code`），保存前语法校验（JSON/TOML/INI/YAML/TXT；XML 拒绝）+ 原子写 + `etag` 乐观并发；简介用 markdown-it `html:false` 安全渲染（禁止裸 `v-html`）；策略日志首期只做列表与手动刷新，不做任意目录实时 tail。控制台历史经 REST 游标分页读策略库（`before_id` + `limit`，按 `id`，容忍清理造成的 id 空洞，禁止 OFFSET 深翻页）；输入仅管理员且仅策略 `Running` 时受理（非运行 409、超单页上限 400 不静默截断）。

7. **帧号分配与契约先行。** 新帧按《帧契约：通用规则》§3 段内追加规则取同段下一个空闲号：策略注册帧归 0–31 段，策略控制台配置帧归 32–63 段；不插空档、不重排既有帧号；帧值只写在两个帧类型头文件（`libs/core/include/dztrader/core/core_data_type.h`、`libs/strategy_api/include/dztrader/data_type.h`），契约/注释/日志/测试只写 `DZ_FRAME_*` 帧名；`frame_types_test` 的段内连号断言在对应代码票更新。契约（`strategy`/`process`/`rest`/`webui-ws`、`general` §3、`frame_contracts/README.md`）与 `GLOSSARY.md` 五条术语随 #1004 先行落盘，后续代码票以契约为准。

8. **Python 策略身份注入。** `kind=python` 时主进程把命令行转换为 `python <script> [args...]`，`work_dir` 缺省为入口目录；解释器解析顺序：显式 `python` → `DZTRADER_PYTHON` → `[master].python_executable` → PATH 探测 `python3`/`python`；显式解释器在添加时校验存在且可执行，未探测到时允许添加、启动时报 `python interpreter not found`。主进程为策略子进程注入 `DZTRADER_STRATEGY_ID=<策略 ID>` 与 `DZTRADER_STRATEGY_HOME=<work_dir 或入口目录，带尾分隔符>`；SDK `DzContext()` 优先读环境变量，缺省回落 `this_process::exe_stem()`/`exe_dir()`（既有 C++ 策略行为不变）。策略类自动重启改为注入环境变量 `DZTRADER_STRATEGY_RECOVER=1` 标记恢复，不向策略 args 追加 `--recover`；非策略进程保持既有 `--recover` 行为。Python 绑定尚未实现，界面标注「Python SDK 未就绪」。

9. **主进程崩溃到重启期间的策略 I/O 缺失是已接受限制。** 主进程崩溃到重启期间落在事件通道中的 `OUTPUT_UI`/`UI_INPUT` 不会被读取（reader 从当前写位置起步），重启后不可补回；**不做读取位置持久化/重放**。优雅停机顺序保证正常收尾不丢最后一批：停止子进程 → 最终 `drain_event_channel()` → 剩余 I/O 入队并限时 flush 写队列 → 取消清理定时器 → 停止写线程/关闭策略库 → 释放 SHM；`release_all` 不得先停事件线程再让队列丢弃最后一批帧。清理定时器只驱动低频维护任务，不属数据轮询（数据写入本身由信号量与事件驱动）。

## 为什么不用另一种方案

- **不用「策略名」/`display_name` 或可执行文件名 stem 作为身份**：Python 解释器启动时 stem 是 `python3`/`python`，所有 Python 策略撞同一身份、`strategy_home` 指向解释器目录；显式策略 ID + 主进程注入环境变量同时兼容既有 C++ 策略（不设环境变量即回落可执行文件名）。
- **不让 dzweb 写策略库或由主进程广播 `OUTPUT_UI`**：dzweb 写 SQLite 会引入跨进程写竞争与第二写者；主进程已是事件通道消费方与进程编排者，单写者简化归属与停机排空。`OUTPUT_UI` 广播给所有连接则任何登录用户都能读所有策略输出，与最小权限冲突。
- **不用主进程日志或历史库存策略 I/O**：策略 I/O 是控制台交互记录而非日志，需要结构化 `strategy_id`/`direction`/`ts`/`content`、游标分页与保留清理；独立策略库隔离损坏/清理/未来扩展，避免与交易、平台、历史库 `ATTACH` 耦合。
- **不用定时轮询事件通道或每轮 `VACUUM`**：违背主进程事件驱动原则；轮询读通道还会与信号量驱动重复；`VACUUM` 每轮执行会阻塞只读连接。
- **不把帧值写进契约、日志或测试**：两个帧类型头文件是唯一真相源（general §3 已裁决）；写死值会在段内追加时形成第二份定义。
- **不截断 `strategy_io.content` 或设字节上限**：诊断完整性优先（用户拍板保留完整约 1MB 原文）；超长由输入 REST 在受理前以 400 拒绝。
- **不为重启缺口实现事件通道读位持久化/重放**：事件通道是单文件前向追加、多读者共享内存，读位持久化会改变读语义且与孤儿清理/通道重建流程纠缠；正常收尾已由最终排空 + 限时 flush 保证，崩溃窗口作为已接受限制记录。
- **Python 恢复不向 args 追加 `--recover`**：会污染脚本命令行，可能被脚本参数解析拒绝；环境变量不侵入用户参数。

## Consequences

- 正面：策略成为可显式注册、启停、观察、编辑与回看的对象；`enabled` 使「应运行」与「实际状态」可区分；统一 `category` 判据消除前缀嗅探；策略库单写者与只读 dzweb 使归属清晰；订阅制把策略内容权限收紧为 admin；契约先行使 #1005–#1015 各实现票有唯一真相源。
- 负面：新增两个独立后台组件（策略库写线程、清理定时器）与主进程停机排空/flush 时序，停机路径更复杂；策略条目字段扩展使 `dztraderd.json` 旧配置 v1 不兼容（需按新 schema 登记）；崩溃窗口 I/O 缺口不可回补；`strategy.db` 损坏/版本不符改名重建会丢历史。
- 后续：契约与术语由 #1004 提交；`StrategyIoStore`/写线程/清理、策略注册与策略控制台配置帧落头文件、REST/WS、权限、Python 启动与身份注入、smoke 闭环由 #1005–#1015 落地；实现票同步 `docs/components/dztraderd.md`（策略库表与清理、Python 环境变量契约）等组件文档。

## Amend（#1015，2026-12-22）：策略 ID 由条目 `name` 显式给出

> Decision 1 的「默认取入口文件名去扩展名」保留原文不改（Accepted ADR 不可变，见 `docs/agents/domain.md`「本仓 ADR 规则」）。本段澄清实际口径。

策略 ID 由注册请求与策略条目的 `name` 显式给出（`name` 必填；缺失按 `invalid_strategy_entry` 拒绝，`process.md` §REQUEST_STRATEGY_REGISTER 与 `rest.md` §2.14 同口径）。Decision 1 的「默认取入口文件名去扩展名（`xxx`/`xxx.exe`/`xxx.py` → `xxx`）」是添加时的命名约定，v1 主进程与前端不自动派生；`strategy.md` §身份边界与 `GLOSSARY.md`「策略」已同步该表述。

## Amend（#1063，2026-12-22）：WebUI 添加表单按入口文件名预填策略 ID

> 上一段 Amend（#1015）的「前端不自动派生」表述由本段更新；既存段保持原文不改（Accepted ADR 不可变，见 `docs/agents/domain.md`「本仓 ADR 规则」）。

`name` 仍显式必填、主进程不自动派生且校验不变。WebUI 策略页添加表单在操作员填写 `exe` 且未手工修改策略 ID 时，按入口文件名去扩展名（`.exe`/`.py` 同样处理）预填候选策略 ID；用户手工修改后不再覆盖。`strategy.md` §身份边界、`GLOSSARY.md`「策略」与 `dztraderd.md` 已同步该表述。

## Amend（2026-12-22，设计定稿）：策略 ID 由入口文件名派生，收紧命名并去手工填写

> 本段更新 #1015 / #1063 两段 Amend 的口径（既存段保持原文不改，Accepted ADR 不可变）。此前「`name` 显式必填、主进程不自动派生、表单预填可改」全部由本段取代。

- **单一来源与去填写**：策略 ID 与 kind 统一由策略条目的入口文件名（`exe` 的 basename）派生。取 basename 去掉末尾 `.exe` 或 `.py`（大小写不敏感；其它扩展名保留）得策略 ID；kind 按同一扩展名判定（`.py` → python，其余 native）。`dztraderd.json` 的 `strategy` 数组条目不再存 `name` / `kind`（master 加载时派生；旧配置出现这两个字段即拒绝加载），`POST /api/strategies` 与 `REQUEST_STRATEGY_REGISTER.strategy` 不再接受 `name` / `kind`（出现即 `invalid_strategy_entry`），WebUI 添加/编辑表单不再提供策略 ID 与类型输入（编辑弹窗只读展示派生值）；`process_config` 镜像仍以派生策略 ID 为 key，并携带派生 `kind` 供列表显示。不留旧接口兼容层。
- **命名规则（Windows/Linux/macOS 保守交集 + 项目约束）**：1–63 字节（`DzStrategyId` / 帧头 `instance_id` `char[64]` 硬上限）；仅 ASCII 字母、数字、`_`、`-`、`.`；`.` 为分段符，每段以字母或数字开头和结尾、中间可含 `[A-Za-z0-9_-]`；禁止 `.` 开头/结尾与连续 `..`；原样保留大小写（允许驼峰），唯一性与保留名校验按 ASCII 小写比较（`Foo` 与 `foo` 不能共存）；第一段不得是 Windows 设备名（`con`/`prn`/`aux`/`nul`/`com1`–`com9`/`lpt1`–`lpt9`）。`stg.` 开头允许（内部实例 ID 仍按 `stg.<策略 ID>` 构造）。
- **系统保留名集中管理**：平台层维护一张保留名/前缀表，当前条目为 `dztraderd`、`dzweb`、`dzsysmon` 与 `dzmd_`、`dztd_` 前缀；策略 ID 不得等于或命中（大小写不敏感）。表只维护一份，被策略 ID 校验、exe 扫描器前缀与账户 ID 的进程名保留判断共用；将来新增内部进程或网关前缀只改这张表，并由遍历全表的测试保证策略 ID 校验自动生效。本次只收紧策略 ID，网关进程名规则不动。
- **其余表单与校验拍板**：行情源改为已注册 `dzmd_*` 下拉（未运行可选并警告；编辑保留未注册旧值并警告；登记/修改仍拒未注册源，仅配置层允许暂时不存在的源并等待）；Python 解释器仅 `.py` 策略显示；重启策略改为自动重启复选框 + 最大次数（开启时 ≥1，默认 3）+ 退避基数秒（默认 5；第 N 次等待 N × 基数，最少 1 秒），始终显式提交三字段；`args`/`env` 保持 JSON 文本域。
- **为什么不用另外的方案**：不让用户填写策略 ID——入口文件名才是二进制/脚本的真实身份来源，手工 ID 会与自身身份冲突；不在配置/请求中保留 `name`/`kind`——会重新制造两处可冲突的真相源；不禁止大写而仅靠文件系统——`orders.strategy_id`、事件 `instance_id`、策略库与配置 key 都是大小写敏感的，必须由平台做大小写不敏感查重；不把系统保留名散落在各校验器——新增系统进程/前缀时必漏一处。契约与术语同步见 `strategy.md` §身份边界、`process.md` §ProcessConfig / `DZ_FRAME_REQUEST_STRATEGY_REGISTER`、`rest.md` §2.14 / §4、`GLOSSARY.md`「策略」「策略条目」与 `docs/components/dztraderd.md` / `dzweb.md`。

## Amend (#1303)

**决策 6 中「策略内容读取 / 文件访问」的形态由 [ADR 0099](0099-strategy-file-workspace.md) 扩展**：原 520px「查看内容」Modal 退役，改为非模态「策略文件工作区」——树根为策略 `work_dir`、根外登记路径（`exe`/`config_path`/`readme_path`/`logs_dir`）作为固定快捷入口；管理员 only；运行 / 受保护态只读 + 安全创建（新建空文件/目录、上传新文件不覆盖），可写态为根内完整文件管理器（含入口 exe 与日志，强确认）。决策 6 的**配置编辑**口径不变并仍是唯一实现：登记 `config_path` 保存继续复用同一可编辑判定（`enabled=false && state=Stopped` 或 `Crashed && !restart_pending`）、格式/语法校验、1 MiB 限制、`etag` 乐观并发与原子写，工作区不另写第二套。决策 1–5、7–9 不变；工作区的路径安全、传输隔离、审计与备份见 ADR 0099。
