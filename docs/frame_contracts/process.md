# 帧契约：进程

本文件覆盖 `dztrader::FRAME_REQUEST_PROCESS_CONTROL`、`dztrader::FRAME_RTN_PROCESS_STATUS`、`dztrader::FRAME_SET_PROCESS_CONFIG`、`dztrader::FRAME_RTN_PROCESS_CONFIG`、`dztrader::FRAME_REQUEST_STRATEGY_REGISTER`、`dztrader::FRAME_RTN_STRATEGY_REGISTER`、`dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG`、`dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG`、`dztrader::FRAME_SHUTDOWN` 九个帧。总则见《帧契约：通用规则》。

- 除优雅退出帧 `SHUTDOWN` 外，其余八个帧使用 `dztrader::ExtFrameHeader` 扩展头（无 `instance_id`）：进程控制/配置帧的目标在 payload `target`；策略注册与策略控制台配置帧无目标/来源字段（payload 直接携带策略条目与 `request_id` 或配置值），RTN 帧来源由接收方固定。
- 优雅退出帧 `SHUTDOWN` 为定向帧（`instance_id` = 目标进程名，策略条目为策略 ID）。
- 策略注册帧（`dztrader::FRAME_REQUEST_STRATEGY_REGISTER` / `dztrader::FRAME_RTN_STRATEGY_REGISTER`）按总则 §3 段内追加规则归入 0–31 段；策略控制台配置帧（`dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG` / `dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG`）按总则 §3 段内追加规则归入 32–63 段。帧值只写在帧类型头文件，本契约只引用帧名。

类型层真相源：`libs/platform/include/dztrader/platform/process.h`（枚举、结构体、序列化、校验、合并函数）。

控制帧（REQUEST_PROCESS_CONTROL / RTN_PROCESS_STATUS）管理运行时操作与状态；配置帧（SET_PROCESS_CONFIG / RTN_PROCESS_CONFIG）管理进程级静态配置（含策略条目字段）；策略注册帧只负责添加策略条目，策略控制台配置帧管理 `strategy_console` 保留配置。Start 操作可携带配置 patch，实现"配置并启动"一步到位。

---

## 数据结构

### ProcessAction

| 值 | 说明 |
|------|------|
| `Start` | 启动进程；对策略条目：请求被受理时置期望运行态 `enabled=true` 并持久化（见「期望运行态（enabled）」） |
| `Stop` | 停止进程；对策略条目：请求被受理时置 `enabled=false` 并持久化、从等待行情源集合中移除并取消挂起重启定时器（见「期望运行态（enabled）」） |
| `Remove` | 移除进程（停止 + 清理配置）；对策略条目：停止运行中进程并删除配置条目，只删配置条目、不删磁盘文件（生效信号为 `process_config` 条目消失） |

### ChildState

| 值 | 说明 |
|------|------|
| `Starting` | 启动中。master 启动进程后默认直接推 `Running`（不推 `Starting`）；仅启动流程存在可感知延迟（如等待子进程就绪、等待行情源就绪）时可推。前端必须能显示该状态（快照/未来推送中可能出现） |
| `Running` | 运行中 |
| `Stopping` | 已发送关闭请求，等待退出。中间态：master 保证最终推送 `Stopped` 或 `Crashed`；等待超时则强制终止（见 §强制终止） |
| `Stopped` | 已正常退出（exit_code == 0）；策略的前端展示态「已退出 / 已停止」另由期望运行态 `enabled` 区分（见「期望运行态（enabled）」与契约 rest §4） |
| `Crashed` | 已异常退出（exit_code != 0 或 spawn 失败）；非终态，可能正处于等待自动重启期间（见 RestartPolicy 与 `restart_pending`） |

### ProcessEvent

操作结果事件，仅在 `RTN_PROCESS_STATUS` 中出现，用于关联某次 `REQUEST_PROCESS_CONTROL`。

| 值 | 说明 |
|------|------|
| `StartSucceeded` | 启动成功；已在 `Running`（幂等，重试安全） |
| `StartFailed` | 启动失败（exe 未找到 / 动态注册失败 / spawn 失败等；未注册但可扫描到同名网关 exe 时动态注册启动，不属于失败） |
| `StopSucceeded` | 停止请求已受理并已派发（重试安全）；幂等场景（本已 `Stopped`）直接成功，无后续退出帧；策略条目 `enabled` 变更与推送见「期望运行态（enabled）」 |
| `StopFailed` | 停止请求派发失败（进程不存在或内部异常），附 `message` |
| `RemoveSucceeded` | 移除流程已启动（配置已删除）；运行中进程附 `state=Stopping`，已停止进程附 `state=Stopped, pid=0`；策略条目只删配置条目、不删磁盘文件 |
| `RemoveFailed` | 移除失败（目标不存在 / 配置删除持久化失败 / 停止派发失败），不幂等 |

> `state` 始终反映进程当前真实状态，与 `event` 无固定绑定。如 `StartFailed`（spawn 失败）时 `state=Crashed`、`pid=0`；`StartSucceeded`（幂等，已在 Running）时 `state=Running`。
>
> 策略条目的 Start/Stop/Remove 对期望运行态 `enabled`、等待行情源集合与挂起重启定时器的影响见本节「期望运行态（enabled）」。

### RestartPolicy

| 字段 | 类型 | 说明 |
|------|------|------|
| `enabled` | bool | 是否启用自动重启（`restart.enabled`，区别于策略条目的期望运行态 `enabled`，见「期望运行态（enabled）」） |
| `max_attempts` | int | 最大连续重启次数，`enabled=false` 时忽略 |
| `backoff_sec` | int | 退避基数（秒） |

**协议级语义**（内部退避公式、计数细节、稳定窗口等调度实现不属契约）：

- 崩溃退出且 `restart.enabled=true` 时，master **先计算重启决策，再推 `Crashed`**；该 `Crashed` 的 `message` 含退出码与重启信息（退出码与是否将重启/尝试次数）
- 若将自动重启：该条 `Crashed` 携带 `restart_pending=true`（master 权威）；**`Crashed` 非终态**，前端不得假设其永久
- 等待重启期间状态保持 `Crashed`、`restart_pending=true`、无额外推送；等待期间被 `Stop` 的取消语义见「期望运行态（enabled）」
- 重启成功 → 推 `Running`（不经过 `Starting`，`restart_pending=false`，`event` 缺失）
- 重启 spawn 失败或达到 `max_attempts` → 停止重启，状态保持 `Crashed`，`restart_pending=false`
- 不重启场景：正常退出 / remove 流程 / master 关闭中 / 策略条目 `enabled=false`（自动重启触发前检查 `enabled`，`enabled=false` 时取消/忽略挂起定时器，见「期望运行态（enabled）」）
- 自动重启不改变期望运行态 `enabled`；`Crashed` 与正常退出（exit 0）同样不改变 `enabled`
- 前端展示态（等待重启/已崩溃等）由 `enabled` + `state` + `restart_pending` 推导，权威映射见契约 rest §4

**校验**（SET_PROCESS_CONFIG / Start 携带的 config 均适用）：`max_attempts`/`backoff_sec` 为 int 且 ≥ 0；`restart.enabled=true` 且 `max_attempts=0` 时等价于不重启。

### ProcessConfig

进程配置条目（`process_config` 镜像值）。`name` 是 map key / 作用域标识，不是 value 内字段；策略 ID 即策略条目的 `name`，**由入口 `exe` 文件名派生**（规则见 `dztrader::FRAME_REQUEST_STRATEGY_REGISTER`）。字段分公共字段与策略专用字段：

| 字段 | 类型 | 适用 | 全量必填 | 增量语义 |
|------|------|------|------|------|
| `args` | array\<string\> | 全部 | 是 | 出现则整体覆盖 |
| `env` | object | 全部 | 是 | 递归合并；某个 key 的 value 为 `null` 表示删除该 key |
| `restart` | object | 全部 | 是 | 出现则整体覆盖（非递归合并）：`enabled`/`max_attempts`/`backoff_sec` 三个子字段必须全部出现，缺失任一 = 校验失败；`restart.enabled` 是自动重启开关，区别于策略条目的期望运行态 `enabled` |
| `display_name` | string | 仅非策略条目 | 否 | 出现则覆盖，空串=清空显示名；缺失时前端回退到进程名；策略条目出现即校验失败 |
| `category` | string | 仅策略条目 | 是（恒为 `"strategy"`） | 不可修改（出现即校验失败）；策略条目的唯一判据 |
| `exe` | string | 仅策略条目 | 是 | 不可修改（出现即校验失败）；入口绝对路径（原生二进制或 `.py`）；策略 ID 由它的文件名派生 |
| `kind` | string | 仅策略条目 | 是（派生值） | 不可修改（出现即校验失败）；`"native"` / `"python"`，**由入口扩展名派生**（`.py` 大小写不敏感 → `python`，其余 `native`）；不是可填写字段 |
| `work_dir` | string | 仅策略条目 | 是（解析值） | 出现则覆盖；缺省为入口 `exe` 所在目录；策略运行期 home（注入 `DZTRADER_STRATEGY_HOME`，带尾分隔符）与策略文件工作区树根；`config_path`/`readme_path`/`logs_dir` 相对路径的基准；只要求非空字符串，不做路径内容校验（ADR 0102） |
| `md_source` | string | 仅策略条目 | 是 | 出现则覆盖；必须是已注册行情源名 |
| `enabled` | bool | 仅策略条目 | 是（缺省 `false`） | 不可修改（出现即校验失败）；期望运行态，只由 Start/Stop 修改，见「期望运行态（enabled）」 |
| `python` | string | 仅 `.py` 策略条目 | 否 | 出现则覆盖；仅 `kind=python` 可出现；显式解释器路径（须存在且可执行）；缺省解析顺序见下 |
| `config_path` | string | 仅策略条目 | 否 | 出现则覆盖；可选显式路径；缺省即界面不展示；只要求非空字符串，不做路径内容校验（ADR 0102） |
| `readme_path` | string | 仅策略条目 | 否 | 出现则覆盖；可选显式路径；缺省即界面不展示；只要求非空字符串，不做路径内容校验（ADR 0102） |
| `logs_dir` | string | 仅策略条目 | 否 | 出现则覆盖；可选显式目录路径；缺省即界面不展示；目录下仅 `*.log` 可读；只要求非空字符串，不做路径内容校验（ADR 0102） |

- **全量角色（`RTN_PROCESS_CONFIG`）**：
  - 非策略条目：`args`/`env`/`restart` 必须出现，`display_name` 可缺失；**不得出现任何策略专用字段**（`category`/`exe`/`kind`/`work_dir`/`md_source`/`enabled`/`python`/`config_path`/`readme_path`/`logs_dir`）。
  - 策略条目：`category`/`exe`/`kind`/`md_source`/`work_dir`/`enabled`/`args`/`env`/`restart` 必须出现；`python`/`config_path`/`readme_path`/`logs_dir` 可选；**不得出现 `display_name`**（策略只有策略 ID，无显示名；`RTN_PROCESS_STATUS.display_name` 对策略为空串）。
  - 前端以 `category == "strategy"` 作为策略条目的**唯一判据**，不按进程名前缀或字段嗅探。
- **增量角色（`SET_PROCESS_CONFIG` / `REQUEST_PROCESS_CONTROL` 携带的 config）**：RFC 7386 语义，字段缺失=不修改。
  - 非策略条目可改 `args`/`env`/`restart`/`display_name`；出现任何策略专用字段 = 校验失败。
  - 策略条目可改 `args`/`env`/`restart`/`md_source`/`work_dir`/`python`/`config_path`/`readme_path`/`logs_dir`；**不可改**（出现即校验失败）：`category`/`exe`/`kind`（派生）/`enabled`；`name`（策略 ID，作用域标识）不是可改字段；`display_name` 对策略条目拒绝。
  - 策略条目的可选字段 `python`/`config_path`/`readme_path`/`logs_dir` 以空串赋值表示清除该字段（从条目移除，界面不再展示对应入口）；字段缺失仍为不修改。路径字段（`work_dir` / `config_path` / `readme_path` / `logs_dir`）只要求非空字符串，不做路径内容校验（ADR 0102）；`python` 仍要求存在且可执行。
- **策略字段细则**：
  - `exe`：入口绝对路径；**策略 ID 与 `kind` 均由它派生**（ID 规则见 `dztrader::FRAME_REQUEST_STRATEGY_REGISTER`；`.py`（大小写不敏感）↔ `python`，其余 ↔ `native`）；入口与派生 ID/kind 不可热改，改入口须移除后重新注册。
  - `work_dir`：缺省为入口 `exe` 所在目录；是策略运行期 home（`DZTRADER_STRATEGY_HOME` 指向该路径，带尾分隔符）与策略文件工作区（ADR 0099；只读部分 #1313 与文本编辑 / 保存 / ETag 冲突 #1314 已落地，文件管理与传输隔离 #1315 已落地，审计 / 备份 / 回收站已随 #1316 落地）的树根。`config_path`/`readme_path`/`logs_dir` 允许位于入口目录或 `work_dir` 之外，相对路径相对 `work_dir` 解析；位于工作区根外时在策略文件工作区里只作为固定快捷入口（不开放任意绝对路径输入；禁止把系统数据目录 `configs`/`db`/`shm`/`logs`/`cache`/`flow` 等作为根内可浏览区域）。三者缺省时界面不展示对应入口（文件/日志读取不提供入口）。`logs_dir` 下仅 `*.log` 文件可作为日志读取。路径字段（`work_dir` / `config_path` / `readme_path` / `logs_dir`）只要求非空字符串、不做路径内容校验（不拒绝 `..`、指向入口文件、`dztraderd.json` / `webui.json` 或系统配置目录；ADR 0102）；注册 / 更新不因路径内容返回 `invalid_strategy_entry`；工作区访问层（ADR 0099 决策 3）的根 containment 与系统路径规则不变。
  - `md_source`：必须是已注册行情源名（登记与修改均校验）。
  - `python`：仅 `.py` 策略（`kind=python`）可出现。解释器解析顺序：显式 `python` → `DZTRADER_PYTHON` → `[master].python_executable` → PATH 探测 `python3`/`python`；显式值必须存在且可执行（否则登记/修改被拒）；未探测到解释器时允许登记，启动失败（`StartFailed`，`message` 含 `python interpreter not found`）。
  - `enabled`：期望运行态，缺省 `false`；只由 Start/Stop 修改，生命周期见「期望运行态（enabled）」。
  - `category`：仅策略条目出现且恒为 `"strategy"`，由 master 在注册时设置；非策略条目不得出现。

### 参数可改性

| 分类 | 参数 | 说明 |
|------|------|------|
| 可修改（非策略条目） | `args` / `env` / `restart` / `display_name` | Start 携带：先应用配置，当次启动生效；其余时刻修改：生效时机见 SET_PROCESS_CONFIG |
| 可修改（策略条目） | `args` / `env` / `restart` / `md_source` / `work_dir` / `python` / `config_path` / `readme_path` / `logs_dir` | 同上 |
| 不可修改（策略条目） | `category` / `exe` / `kind` / `display_name` | 策略条目的身份判据、入口路径与类型；`exe`/`kind` 不可热改，改入口须移除后重新注册；`display_name` 对策略条目拒绝 |
| 不可经配置修改（策略条目） | `enabled` | 期望运行态，只由 Start/Stop 修改（见「期望运行态（enabled）」） |
| 本契约不可修改 | SHM 页大小（`page_size_mb`） | 仅人工编辑配置文件，进程创建后不可变（见《帧契约：SHM 通道配置》） |
| 不可修改 | 进程名 / 策略 ID（`name`） | 作用域标识（map key / `target`），非参数；`name` 不可经配置修改 |

> 非策略进程的可执行文件路径与启动目录由系统派生，不属配置项；策略条目的 `exe`/`work_dir` 是显式配置字段（`exe`/`kind` 不可热改，`work_dir` 可改）。

### 期望运行态（enabled）

策略条目的 `enabled` 是持久化的期望运行态，与 `ChildState` 实际状态、`restart.enabled` 自动重启开关相互独立。本节是 `enabled` 生命周期的唯一定义，其它节只引用。

**变更与推送**：

- `Start` 请求被受理（校验通过且被主进程接受）→ 置 `enabled=true` 并持久化；`Stop` 请求被受理 → 置 `enabled=false` 并持久化
- 请求被拒（目标不存在、持久化失败、配置校验失败等）→ 不改 `enabled`
- `enabled` 变化后推 `RTN_PROCESS_CONFIG`（全量，新值）与对应的 `RTN_PROCESS_STATUS`；帧顺序为先 `RTN_PROCESS_CONFIG` 再 `RTN_PROCESS_STATUS`（与 Start 携带 config 的既有顺序一致）
- `Crashed` 不改 `enabled`；正常退出（exit 0）不改 `enabled`；自动重启不改变 `enabled`

**启动路径检查**：

- master 启动只拉起 `enabled=true` 的策略（`start_all` 只启动 `enabled=true`）
- 等待行情源就绪时只启动 `enabled=true` 的策略
- 自动重启触发前检查 `enabled`；`enabled=false` 时取消/忽略挂起的重启定时器
- 被 `enabled=false` 跳过的策略仍推 `Stopped` 或由 `QUERY_FULL_SNAPSHOT` 快照覆盖其状态，保证前端镜像有状态

**停止路径**：

- `Stop` 置 `enabled=false`、从等待行情源集合（pending）中移除、取消挂起重启定时器；策略进入 `Stopping` 后由进程退出推 `Stopped`/`Crashed`
- 等待行情源尚未 spawn 的策略被 `Stop`：移除 pending、取消挂起重启、推 `Stopped`（`event=StopSucceeded`）
- 等待重启的 `Crashed` 策略被 `Stop`：取消挂起重启定时器、`restart_pending=false`、状态保持 `Crashed`、`enabled=false`（推配置帧 + 状态帧）

**与前端展示态的关系**：前端展示态由 `enabled` + `state` + `restart_pending` 推导；权威映射见契约 rest §4（本契约不复制映射表）。

### strategy_console 配置段

`dztraderd.json` 的 `strategy_console` 段（策略库保留配置）控制策略 I/O 的保留与清理；只影响策略库 `strategy.db` 的清理，不影响策略 I/O 的写入与实时转发。全量四字段如下：

| 字段 | 类型 | 默认值 | 说明 |
|------|------|------|------|
| `max_rows_per_strategy` | int | 5000 | 每个策略最多保留的策略 I/O 行数 |
| `max_age_days` | int | 30 | 策略 I/O 最长保留天数 |
| `max_total_rows` | int | 100000 | 全部策略合计最多保留的策略 I/O 行数 |
| `cleanup_interval_sec` | int | 3600 | 后台清理维护任务的触发间隔（秒）；校验必须 >0，低于最小间隔 60 时钳为 60 |

- 四字段均为正整数且全量出现；校验、持久化与帧交互见 `dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG` / `dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG`；配置缺失时以默认值自愈。
- **维护任务不是数据轮询**：清理由主进程低频后台维护任务按定时器触发，只投递到写线程执行（不在 io_context 线程执行 SQLite）：按 `ts` 删超龄行 → 每策略超 `max_rows_per_strategy` 删最旧 → 总量超 `max_total_rows` 删最旧（最旧优先）；每批 `LIMIT` 件、短事务、批间让出；`VACUUM` 不每轮执行，仅 freelist 占比高时尽力尝试。
- 停机顺序：最终排空与写队列 flush 后，先取消维护定时器，再停写线程/关闭策略库；策略库归属与策略 I/O 语义见《帧契约：策略》。

---

## dztrader::FRAME_REQUEST_PROCESS_CONTROL

**语义**：请求 master 对目标进程执行启动/停止/移除；策略条目的启停与移除复用本帧（`target` = 策略 ID），新注册帧只负责添加策略
**数据流**：形态 1（总则 §4.2）——dzweb → master（帧头无 `instance_id`，目标在 payload `target`）；前端入口 `POST /api/market-sources/{id}/start|stop`、`DELETE /api/market-sources/{id}`（行情源/网关进程）与 `POST /api/strategies/{id}/start|stop`、`DELETE /api/strategies/{id}`（策略，契约 rest §2.14）；响应帧 `RTN_PROCESS_STATUS`（带 `event`）→ 镜像 `process_status` 域 → WS 消息 `process_status`。Start 携带 `config` 成功时先推 `RTN_PROCESS_CONFIG` 再推 `RTN_PROCESS_STATUS`（帧顺序见约束）；策略条目的 Start/Stop 被受理导致 `enabled` 变化时同样先推 `RTN_PROCESS_CONFIG` 再推状态帧（见「期望运行态（enabled）」）
**Payload**：JSON

| 字段 | 类型 | 必填 | 说明 |
|------|------|------|------|
| `action` | ProcessAction | 是 | 控制动作 |
| `target` | string | 是 | 目标进程名（策略条目为策略 ID），如 `"dzmd_ctp"` / `"stg_demo"` |
| `config` | ProcessConfig（增量角色） | 否 | 配置 patch，仅 `action=Start` 时有效；master 先应用配置再启动。为 `null` 时校验失败；策略条目增量字段规则见 ProcessConfig（不可改字段出现即校验失败） |

```json
{"action": "Start", "target": "dzmd_ctp", "config": {"display_name": "CTP行情源"}}
{"action": "Start", "target": "dzmd_ctp"}
{"action": "Stop", "target": "dzmd_ctp"}
{"action": "Remove", "target": "dzmd_ctp"}
{"action": "Start", "target": "stg_demo"}
{"action": "Stop", "target": "stg_demo"}
{"action": "Remove", "target": "stg_demo"}
```

**时序**：前端提交触发 → 必回一条带 `event` 的 `RTN_PROCESS_STATUS`（总则 §7 兜底适用）

**约束**：

- `target` 必须为已注册进程（策略条目为已注册策略 ID）：Stop / Remove 对未注册 `target` 分别回 `StopFailed` / `RemoveFailed`，附 `message` 与 NOTIFY_UI 错误通知（四件套，总则 §8；默认只进消息中心）
- **策略条目的启停与移除**：`target` 为策略 ID；Start/Stop 被受理时按「期望运行态（enabled）」置 `enabled=true/false` 并持久化，请求被拒不改变 `enabled`；Remove 停止运行中进程并删除配置条目（只删配置条目、不删磁盘文件，见 ProcessAction），生效信号仍是 `process_config` 条目消失
- **Start 的动态注册**（"添加行情源"场景）：`target` 未注册时，master 实时扫描 App Root 下的同名网关可执行文件（`dzmd_*`/`dztd_*`）；找到则先动态注册（写配置条目、持久化、推 `RTN_PROCESS_CONFIG` 全量新值），再走正常启动流程；exe 不存在或非网关进程（策略只能经 `REQUEST_STRATEGY_REGISTER` 注册，本帧不动态注册策略）则回 `StartFailed`。扫描/存储机制是实现细节，协议语义仅为：未注册 `target` 的 Start 可能成功，且成功时先推 `RTN_PROCESS_CONFIG` 再推 `RTN_PROCESS_STATUS`
- `config` 仅 `action=Start` 时有效，其余动作忽略
- `config` 携带时，master 先应用配置（等价于 SET_PROCESS_CONFIG），再启动进程；配置应用失败按 SET_PROCESS_CONFIG 失败处理，不启动进程
- **帧顺序固定**：`config` 应用成功 → 先推 `RTN_PROCESS_CONFIG`（全量新值），再推 `RTN_PROCESS_STATUS`（`StartSucceeded`）；策略条目 Start/Stop 被受理导致 `enabled` 变化时同样先推 `RTN_PROCESS_CONFIG` 再推状态帧（见「期望运行态（enabled）」）
- 配置应用成功但 spawn 失败：配置**保留**（不回滚），推 `RTN_PROCESS_CONFIG`（新值）+ `RTN_PROCESS_STATUS{StartFailed}` + NOTIFY_UI 错误通知（默认只进消息中心）
- 配置应用失败：推 `RTN_PROCESS_CONFIG`（回滚旧值）+ `RTN_PROCESS_STATUS{StartFailed}` + NOTIFY_UI 错误通知（默认只进消息中心），不启动进程
- **幂等**：目标状态已达视为成功（Start 已 Running → `StartSucceeded`；Stop 已 Stopped → `StopSucceeded`），前端超时重发安全；Remove 目标不存在 → `RemoveFailed`（不幂等，用于区分"已移除"与"名字错误"）；策略条目 `enabled` 变化仍按「期望运行态（enabled）」推送
- master 关闭期间不保证处理/响应请求，前端以 pending 超时兜底

---

## dztrader::FRAME_RTN_PROCESS_STATUS

**语义**：master 推送进程状态（单条完整状态）
**数据流**：形态 4（总则 §4.2）——master → dzweb（帧头无 `instance_id`，进程名在 payload `name`）；无前端入口；镜像 `process_status` 域 → WS 消息 `process_status`（未注册进程不进镜像但仍广播）
**Payload**：JSON

| 字段 | 类型 | 必填 | 说明 |
|------|------|------|------|
| `name` | string | 是 | 进程名（策略条目为策略 ID） |
| `state` | ChildState | 是 | 当前状态 |
| `pid` | int | 是 | 进程 PID，未运行时为 0 |
| `display_name` | string | 否 | 用户可读显示名，master 按当前配置填充；缺省为空串；策略条目恒为空串（策略只有策略 ID，不写 `display_name`） |
| `message` | string | 否 | 状态说明 / 失败原因 / 退出信息；缺省为空串；`Crashed` 时保留退出码与重启信息（退出码与是否将重启/尝试次数） |
| `restart_pending` | bool | 否 | 是否处于退避等待自动重启期间（master 权威）；仅等待重启期间为 `true`，其余缺省/false；`Crashed` 且 `restart_pending=false`/缺省表示不会自动重启 |
| `event` | ProcessEvent | 否 | 操作结果事件；缺失 = 自发状态变化 |

```json
{"name": "dzmd_ctp", "state": "Running", "pid": 12345, "display_name": "CTP行情", "event": "StartSucceeded"}
{"name": "dzmd_ctp", "state": "Crashed", "pid": 0, "message": "spawn failed: no such file", "event": "StartFailed"}
{"name": "dzmd_ctp", "state": "Stopping", "pid": 12345, "event": "StopSucceeded"}
{"name": "dzmd_ctp", "state": "Stopped", "pid": 0, "message": "exit_code=0"}
{"name": "dzmd_ctp", "state": "Running", "pid": 12345, "display_name": "CTP行情"}
{"name": "stg_demo", "state": "Running", "pid": 23456, "display_name": "", "event": "StartSucceeded"}
{"name": "stg_demo", "state": "Crashed", "pid": 0, "display_name": "", "message": "exit_code=1, will restart (attempt 1/3)", "restart_pending": true}
{"name": "stg_demo", "state": "Stopped", "pid": 0, "display_name": "", "message": "exit_code=0"}
```

**触发场景**：

1. `REQUEST_PROCESS_CONTROL` 的响应（带 `event`）
2. 进程状态变化（`event` 缺失）
3. `QUERY_FULL_SNAPSHOT` 响应：master 对每个注册进程各推一条（`event` 缺失），无顺序要求；未注册进程无推送（同响应另推 `RTN_PROCESS_CONFIG`、一条 `RTN_STRATEGY_CONSOLE_CONFIG` 与 `dztrader::FRAME_RTN_LOGICAL_POSITIONS`，后者见《帧契约：策略》）
4. `REQUEST_STRATEGY_REGISTER` 成功：为新策略条目推一条 `Stopped`、`pid=0`、`event` 缺失的状态（新条目 `enabled=false` 由配置帧携带，见 `REQUEST_STRATEGY_REGISTER`）

**约束**：

- 单条完整状态：接收方收到后直接覆盖该进程的状态，无需增量合并
- `event` 缺失表示自发状态变化（崩溃退出、自动重启、全量快照等），前端仅更新状态，不清 pending
- `display_name` 唯一真相源为配置：前端以 `RTN_PROCESS_CONFIG` 为准维护显示名；本帧的 `display_name` 仅用于展示，不回写配置镜像；策略条目无显示名，本帧 `display_name` 为空串
- 期望运行态 `enabled` 不在本帧载荷中，前端以 `RTN_PROCESS_CONFIG` 的策略条目为准；展示态由 `enabled` + `state` + `restart_pending` 推导，权威映射见契约 rest §4
- `restart_pending` 仅在退避等待自动重启期间为 `true`（master 权威）；崩溃退出先计算重启决策再推 `Crashed`，`message` 保留退出码与重启信息；重启成功推 `Running` 时 `restart_pending=false`（见 RestartPolicy）
- Stop/Remove 的 Succeeded 表示请求已受理；对策略条目，Stop 被受理即置 `enabled=false` 并持久化（推送顺序与帧见「期望运行态（enabled）」）；进程实际退出后另推一条 `event` 缺失的 RTN（`state=Stopped`/`Crashed`）；已处于 `Stopped` 的幂等场景无后续退出帧（策略 `enabled` 变化仍按「期望运行态（enabled）」推送）
- Remove 流程：master 先删除配置并推 `RTN_PROCESS_CONFIG`（该进程条目消失），随后进程退出时推 `RTN_PROCESS_STATUS`（`event` 缺失；已停止进程则无此帧）。**条目消失是移除完成的唯一权威信号**（配置条目 = 进程存在性的唯一真相源）；策略移除只删配置条目、不删磁盘文件
- **强制终止**（`Stopping` 等待超时）：master 强制 kill 后按退出码判定状态推送（强制 kill 的 exit_code != 0 → `Crashed`，`message` 说明原因）；超时时刻已发警告通知，退出时不再重复崩溃弹窗

**镜像**：
- dzweb 以 `payload.name` 定位实例，更新镜像 `process_status` 域，WS 推送
- 未被 `process_config` 注册的进程：镜像不写入，但 WS 广播仍无条件发出（前端可感知未知进程状态）

---

## dztrader::FRAME_SET_PROCESS_CONFIG

**语义**：请求 master 修改目标进程的配置（RFC 7386 增量更新）；`target` 可为策略 ID
**数据流**：形态 1（总则 §4.2）——dzweb → master（帧头无 `instance_id`，目标在 payload `target`）；前端入口：`PATCH /api/strategies/{id}`（策略条目元数据，admin；契约 rest §2.14），以及 Start 携带 `config` 的路径间接覆盖；响应帧 `RTN_PROCESS_CONFIG` → 镜像 `process_config` 域 → WS 消息 `process_config`
**Payload**：JSON

| 字段 | 类型 | 必填 | 说明 |
|------|------|------|------|
| `target` | string | 是 | 目标进程名（策略条目为策略 ID） |
| `config` | ProcessConfig（增量角色） | 是 | 配置 patch，必须为 object（`null` 校验失败）；`target` 为策略 ID 时按策略条目增量字段校验（见 ProcessConfig） |

```json
{"target": "dzmd_ctp", "config": {"restart": {"enabled": true, "max_attempts": 3, "backoff_sec": 10}, "display_name": "CTP行情源"}}
{"target": "dzmd_ctp", "config": {"env": {"OLD_VAR": null}}}
{"target": "dzmd_ctp", "config": {}}
{"target": "stg_demo", "config": {"md_source": "dzmd_ctp", "args": ["--fast"]}}
```

**时序**：前端提交触发 → 必回 `RTN_PROCESS_CONFIG`（总则 §7 兜底适用）

**约束**：

- 合并语义见 ProcessConfig 增量角色；`null` 规则见总则 §8（仅 `env` 内部 key 的 value 为 null 合法 = 删除）
- `target` 不存在时校验失败
- 对策略条目：仅可改 ProcessConfig 列出的可改字段；`category`/`exe`/`kind`/`enabled`/`display_name` 出现即校验失败；`name`（作用域标识）不是可改字段；非策略条目出现策略专用字段同样校验失败。`enabled` 只由 Start/Stop 修改（见「期望运行态（enabled）」）
- 校验失败/持久化失败四件套：总则 §8（回滚旧值 + 日志 + NOTIFY_UI 错误通知 + 回 `RTN_PROCESS_CONFIG` 旧值）
- 空对象 `config: {}` 视为无操作，仍回 RTN（当前值）
- **持久化**：配置修改（含策略条目字段）由 master 持久化到 `dztraderd.json`；持久化失败按四件套回滚旧值
- **生效时机**：配置修改对运行中进程不生效（不重启进程），进程下次启动（含自动重启）时按新配置启动；`restart` 策略变更对后续崩溃处理立即生效；策略条目可改字段遵循同一生效时机，`enabled` 不经本帧修改

---

## dztrader::FRAME_RTN_PROCESS_CONFIG

**语义**：master 推送所有进程配置（全进程集合，含策略条目）
**数据流**：形态 4（总则 §4.2）——master → dzweb（帧头无 `instance_id`）；无前端入口；镜像 `process_config` 域（挂固定 `dztraderd`，key = 进程名）→ WS 消息 `process_config`
**Payload**：JSON，**始终全量**；object，key = 进程名（策略条目为策略 ID），value = ProcessConfig（全量角色）

```json
{
  "dzmd_ctp": {
    "args": [],
    "env": {},
    "restart": {"enabled": true, "max_attempts": 5, "backoff_sec": 5},
    "display_name": "CTP行情源"
  },
  "stg_demo": {
    "category": "strategy",
    "exe": "/data/strategies/stg_demo",
    "kind": "native",
    "work_dir": "/data/strategies",
    "md_source": "dzmd_ctp",
    "enabled": true,
    "args": [],
    "env": {},
    "restart": {"enabled": true, "max_attempts": 5, "backoff_sec": 5},
    "config_path": "/data/strategies/stg_demo/config.json",
    "readme_path": "/data/strategies/stg_demo/README.md",
    "logs_dir": "/data/strategies/stg_demo/logs"
  }
}
```

**触发场景**：

1. `SET_PROCESS_CONFIG` 应用后（成功=新值，失败=回滚旧值）
2. `REQUEST_PROCESS_CONTROL`（action=Start）携带的 `config` 应用成功后，或 Start 动态注册新进程条目成功后
3. `REQUEST_PROCESS_CONTROL` 对策略条目 Start/Stop 被受理导致 `enabled` 变化后（见「期望运行态（enabled）」）
4. `REQUEST_STRATEGY_REGISTER` 成功（注册新策略条目，全量新值）
5. `REQUEST_PROCESS_CONTROL`（action=Remove）删除配置条目后（该条目消失）
6. master 启动初始化完成后上报（`report_full_snapshot`；同轮另推 `dztrader::FRAME_RTN_LOGICAL_POSITIONS`，见《帧契约：策略》）
7. `QUERY_FULL_SNAPSHOT` 响应（总则 §7；同响应另推 `RTN_PROCESS_STATUS`、`RTN_STRATEGY_CONSOLE_CONFIG` 与 `dztrader::FRAME_RTN_LOGICAL_POSITIONS`，后者见《帧契约：策略》）

**约束**：

- 全量镜像：接收方直接整体覆盖本地配置镜像（覆盖天然含删除）
- **条目消失 = 进程已移除**：前端同步删除该进程的状态卡片；对已删除进程后续到达的 `RTN_PROCESS_STATUS` 忽略（不重建镜像）；策略移除只删配置条目、不删磁盘文件
- 策略条目字段遵循 ProcessConfig 全量角色：策略条目不写 `display_name`，非策略条目不出现策略专用字段；前端以 `category == "strategy"` 判定策略条目

**镜像**：
- dzweb 全量覆盖固定实例 `dztraderd` 的 `process_config` 域（key = 进程名 / 策略 ID），WS 推送

---

## dztrader::FRAME_REQUEST_STRATEGY_REGISTER

**语义**：请求 master 注册（添加）一个策略条目
**数据流**：形态 1（总则 §4.2）——dzweb → master（帧头无 `instance_id`，无目标字段）；前端入口 `POST /api/strategies`（admin；契约 rest §2.14）返回 202 + `request_id`；响应帧 `RTN_STRATEGY_REGISTER` → 定向 WS 消息 `strategy_register_result`（契约 webui-ws）
**段归属**：按总则 §3 段内追加规则归入 0–31 段。
**Payload**：JSON

| 字段 | 类型 | 必填 | 说明 |
|------|------|------|------|
| `request_id` | int | 是 | 正整数；由 dzweb 生成用于关联请求与结果；响应帧原样回带 |
| `strategy` | object | 是 | 完整策略条目（字段见 ProcessConfig）：必填 `exe`、`md_source`；`work_dir`/`args`/`env`/`restart` 按缺省或既有默认补齐；可选 `python`/`config_path`/`readme_path`/`logs_dir`；**不得含 `name`、`kind`**（策略 ID 与 kind 由 master 从 `exe` 派生）及 `category`/`enabled`/`display_name`（`category` 与 `enabled=false` 由 master 在注册成功时写入） |

```json
{"request_id": 42, "strategy": {"exe": "/data/strategies/stg_demo", "work_dir": "/data/strategies", "args": [], "env": {}, "restart": {"enabled": true, "max_attempts": 3, "backoff_sec": 5}, "md_source": "dzmd_ctp", "config_path": "/data/strategies/stg_demo/config.json", "readme_path": "/data/strategies/stg_demo/README.md", "logs_dir": "/data/strategies/stg_demo/logs"}}
```

**时序**：前端提交触发 → 必回 `RTN_STRATEGY_REGISTER`（总则 §7 兜底适用）

**约束**：

- 只负责添加策略条目；启停与移除复用 `REQUEST_PROCESS_CONTROL`（`target` = 策略 ID）。注册成功不启动进程：新条目 `enabled=false`、状态 `Stopped`、`pid=0`
- **策略 ID（`name`）派生规则**：取 `exe` basename 去掉末尾 `.exe`/`.py`（大小写不敏感；其它扩展名保留）；1–63 字节；仅 ASCII 字母/数字/`_`/`-`/`.`；`.` 为分段符，每段以字母或数字开头和结尾、中间可含 `[A-Za-z0-9_-]`；禁止 `.` 开头/结尾与连续 `..`；原样保留大小写，全局唯一性与保留名校验按 ASCII 小写比较；第一段不得是 Windows 设备名（`con`/`prn`/`aux`/`nul`/`com1`–`com9`/`lpt1`–`lpt9`）；不得等于或命中系统保留进程名/前缀（`dztraderd`/`dzweb`/`dzsysmon`/`dzmd_`/`dztd_`，保留名单一平台登记表；`stg.` 开头允许）。派生 ID 非法 → `invalid_strategy_id`；已存在忽略 ASCII 大小写同名策略 → `strategy_exists`（失败不改配置）。`kind` 由同一扩展名派生（`.py` 大小写不敏感 → python，其余 native）；`strategy` 中出现 `name` 或 `kind` 字段 → `invalid_strategy_entry`；`dztraderd.json` 加载时 `strategy` 条目出现 `name` / `kind` 即拒绝加载（不留兼容层）
- **条目校验**（失败不改配置，回失败结果）：
  - 必填项（`exe`/`md_source`）缺失、类型/取值非法、含 `name`/`kind`/`category`/`enabled`/`display_name` → `invalid_strategy_entry`；`kind` 由扩展名派生（`.py` 大小写不敏感 → `python`，其余 `native`），`work_dir` 缺省为入口所在目录，`args`/`env`/`restart` 按既有默认补齐
  - `exe` 不存在或不可执行 → `entry_not_executable`
  - `md_source` 未注册为行情源 → `md_source_not_registered`
  - 显式 `python` 仅 `.py` 策略允许给出；不存在或不可执行 → `python_not_executable`；未探测到解释器时允许登记（启动失败报 `python interpreter not found`，见 ProcessConfig）
  - `work_dir` / `config_path` / `readme_path` / `logs_dir` 出现时须为非空字符串；路径内容不做校验（允许 `..`、入口文件、`dztraderd.json`/`webui.json`、系统配置目录等；ADR 0102）；`work_dir` 仍仅要求非空，路径内容不触发 `invalid_strategy_entry`
- **成功**：单写者原子写入 `dztraderd.json`（`strategy` 数组条目，`category="strategy"`、`enabled=false`，**不写 `name`/`kind`**；加载时从 `exe` 派生）、注册 registry 与 process config store、推 `RTN_PROCESS_CONFIG` 全量，再推一条 `RTN_PROCESS_STATUS`（`Stopped`、`pid=0`、无 `event`），然后回 `RTN_STRATEGY_REGISTER` 成功结果；帧顺序固定为配置帧 → 状态帧 → 结果帧
- **失败**：不写配置、不注册 registry/process config store、不推配置/状态帧，只回失败结果；持久化失败 → `config_persist_failed`（同样不改配置）

---

## dztrader::FRAME_RTN_STRATEGY_REGISTER

**语义**：master 回传策略注册结果
**数据流**：形态 4（总则 §4.2）——master → dzweb（帧头无 `instance_id`）；无前端入口；dzweb 按 `request_id` 关联 `POST /api/strategies` 的请求并转 WS 消息 `strategy_register_result`（发给发起注册的用户的已连接 WS 连接，同用户多连接都收到；契约 webui-ws）
**段归属**：按总则 §3 段内追加规则归入 0–31 段。
**Payload**：JSON

| 字段 | 类型 | 必填 | 说明 |
|------|------|------|------|
| `request_id` | int | 是 | 原样回带 `REQUEST_STRATEGY_REGISTER` 的 `request_id` |
| `ok` | bool | 是 | 是否注册成功 |
| `code` | string | 否 | 失败时的 snake_case 机器码；`ok=true` 时缺失 |
| `error` | string | 否 | 失败时的人类可读消息；`ok=true` 时缺失 |

```json
{"request_id": 42, "ok": true}
{"request_id": 43, "ok": false, "code": "strategy_exists", "error": "strategy already exists: stg_demo"}
```

**触发场景**：`REQUEST_STRATEGY_REGISTER` 的响应（成功或失败均回一条）

**约束**：

- `ok=true`：`code`/`error` 缺失；新策略条目的 `RTN_PROCESS_CONFIG` 与 `RTN_PROCESS_STATUS` 已先推送（帧顺序见 `REQUEST_STRATEGY_REGISTER`）
- `ok=false`：`code` 取以下之一：`invalid_strategy_id`、`strategy_exists`、`invalid_strategy_entry`、`entry_not_executable`、`md_source_not_registered`、`python_not_executable`、`config_persist_failed`；`error` 为人类可读说明；失败不改配置（不写盘、不注册、不推配置/状态帧）
- 结果按 `request_id` 与请求关联；dzweb 转 WS `strategy_register_result`（WS 载荷字段见契约 webui-ws）

---

## dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG

**语义**：请求 master 设置 `strategy_console` 配置段（策略 I/O 保留配置）
**数据流**：形态 1（总则 §4.2）——dzweb → master（帧头无 `instance_id`，无目标字段）；前端入口 `PUT /api/strategy-console/config`（admin；契约 rest §2.14）；响应帧 `RTN_STRATEGY_CONSOLE_CONFIG` → 镜像 `strategy_console_config` 域 → WS 消息 `strategy_console_config`（契约 webui-ws）
**段归属**：按总则 §3 段内追加规则归入 32–63 段。
**Payload**：JSON，全量四字段对象（四字段全部必填、均为正整数；字段、默认值与校验见「strategy_console 配置段」）

```json
{"max_rows_per_strategy": 5000, "max_age_days": 30, "max_total_rows": 100000, "cleanup_interval_sec": 3600}
```

**时序**：前端提交触发 → 必回 `RTN_STRATEGY_CONSOLE_CONFIG`（总则 §7 兜底适用）

**约束**：

- 四字段全部必填且为正整数（缺失、非整数或 ≤0 均校验失败）；`cleanup_interval_sec` 低于最小间隔 60 时钳为 60 后生效并持久化
- 校验通过：持久化到 `dztraderd.json` 的 `strategy_console` 段 → 回全量新值 `RTN_STRATEGY_CONSOLE_CONFIG`；新值由下一轮维护任务生效（清理语义见「strategy_console 配置段」）
- 校验失败或持久化失败：不写配置、旧值保留；按总则 §8 四件套处理——日志 + `NOTIFY_UI` 错误通知，并回全量旧值 `RTN_STRATEGY_CONSOLE_CONFIG`（失败原因经 NOTIFY_UI 传达，RTN 不携带错误字段）

---

## dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG

**语义**：master 推送当前生效的 `strategy_console` 配置（全量四字段）
**数据流**：形态 4（总则 §4.2）——master → dzweb（帧头无 `instance_id`）；无前端入口；镜像 `strategy_console_config` 域（挂固定 `dztraderd`）→ WS 消息 `strategy_console_config`（契约 webui-ws）
**段归属**：按总则 §3 段内追加规则归入 32–63 段。
**Payload**：JSON，当前生效的全量四字段对象（字段见「strategy_console 配置段」）

```json
{"max_rows_per_strategy": 5000, "max_age_days": 30, "max_total_rows": 100000, "cleanup_interval_sec": 3600}
```

**触发场景**：

1. `SET_STRATEGY_CONSOLE_CONFIG` 应用成功（回新值）或失败（回全量旧值）
2. master 启动初始化完成后上报
3. `QUERY_FULL_SNAPSHOT` 响应（总则 §7；同响应另推 `RTN_PROCESS_CONFIG`、`RTN_PROCESS_STATUS` 与 `dztrader::FRAME_RTN_LOGICAL_POSITIONS`，后者见《帧契约：策略》）

**约束**：

- 全量推送：接收方直接整体覆盖本地 `strategy_console_config` 镜像（后到覆盖先到），无需增量合并
- 失败路径不回错误字段，以全量旧值 + `NOTIFY_UI` 表达（见 `SET_STRATEGY_CONSOLE_CONFIG`）
- 此配置只影响策略库 `strategy.db` 的策略 I/O 清理，不影响策略 I/O 写入与实时推送；清理与维护语义见「strategy_console 配置段」

---

## dztrader::FRAME_SHUTDOWN

**语义**：请求进程优雅退出
**数据流**：形态 5（总则 §4.2）——master → 定向（帧头 `instance_id` = 目标进程名，策略条目为策略 ID）；无前端入口（master 自身发起，UI 的 Stop/Remove 经形态 1 间接触发）；无 RTN，结果经 `RTN_PROCESS_STATUS` 体现
**Payload**：空

**触发场景**：
- master 停止/移除某个子进程（UI 发起 Stop / Remove）
- master 整体关闭：按逆序逐批定向发送（编排顺序与批次语义见《组件架构 dztraderd》「停止与整体关闭」），不采用广播式全员关闭帧

**约束**：
- 仅 `instance_id` 匹配的进程处理
- 无 RTN、无确认；master 以进程退出状态为准（见 RTN_PROCESS_STATUS）
- 接收方必须在收到后发起退出流程；master 在 `Stopping` 等待超时后强制终止（见 RTN_PROCESS_STATUS 约束）
