# 帧契约：策略

本文件覆盖 `dztrader::FRAME_UI_INPUT`、`dztrader::FRAME_OUTPUT_UI`、`dztrader::FRAME_SET_LOGICAL_POSITION`、`dztrader::FRAME_RTN_LOGICAL_POSITIONS`、`dztrader::FRAME_SCHEDULE` 五个帧，以及策略 SDK（`dz_next_event`）对平台帧的拦截/放行总则。其他帧总则见《帧契约：通用规则》；SDK 全量透传的 `dztrader::FRAME_ACCOUNT_STATUS` 帧语义见《帧契约：账户登录状态》。

- `UI_INPUT` / `OUTPUT_UI`：策略与 UI 之间的交互文本/数据帧，使用 `dztrader::ExtInstFrameHeader` 扩展头，`instance_id` = **策略 ID**（裸策略 ID，如 `stg_demo`，见契约 process 的 `ProcessConfig` 策略条目；策略间唯一）。
- `SET_LOGICAL_POSITION`：**basic 帧**（仅 `dztrader::FrameHeader`，无扩展头），策略身份在 payload `strategy_id` 字段，同样为策略 ID。
- `RTN_LOGICAL_POSITIONS`：**JSON ext 帧**（`dztrader::ExtFrameHeader`，无 `instance_id`），仅 master 写出；payload 为全量策略逻辑持仓镜像（策略逻辑持仓快照），见下。
- `SCHEDULE`：策略定时器触发帧（`dz_schedule_*`），**仅 SDK 本地合成、不写共享内存**，经 `dz_next_event` 返回；basic 布局 `dztrader::FrameHeader` + `dztrader::ScheduleEvent{timer_id}`（16 字节），指针有效期至下一次 `dz_next_event`/`dz_release`。

**身份边界**（总则 §5）：策略身份只有**策略 ID**（无「策略名」/`display_name`）：**由策略条目的入口文件名（`exe` 的 basename 去掉末尾 `.exe`/`.py`，大小写不敏感；其它扩展名保留）派生**，规则以契约 process `dztrader::FRAME_REQUEST_STRATEGY_REGISTER` 与平台校验为唯一真相源：1–63 字节；仅 ASCII 字母/数字/`_`/`-`/`.`，`.` 为分段符（每段以字母或数字开头和结尾，禁止 `.` 开头/结尾与连续 `..`）；原样保留大小写（允许驼峰），全局唯一性与保留名校验按 ASCII 小写比较；第一段不得是 Windows 设备名（`con`/`prn`/`aux`/`nul`/`com1`–`com9`/`lpt1`–`lpt9`）；不得等于或命中系统保留进程名/前缀（`dztraderd`/`dzweb`/`dzsysmon`/`dzmd_`/`dztd_`，保留名单一登记表，`stg.` 开头允许）。`kind` 同源按扩展名派生（`.py` 不区分大小写 → python，其余 native）。表单、API、帧与配置都不得填写或覆盖策略 ID / `kind`（`POST /api/strategies`、`REQUEST_STRATEGY_REGISTER.strategy`、`dztraderd.json` 均不接受 `name`/`kind`）。本契约全部帧的身份字段（帧头 `instance_id`、payload `strategy_id`）一律用**策略 ID**——策略帧只属于策略域，不会与其他进程混淆。`stg.<name>` 前缀**仅用于内存中的订阅者/信号量/reader/md 订阅者身份**（与系统组件区分），不是策略判据，不出现于策略帧、展示层与 SDK 接口；策略 ID 本身允许以 `stg.` 开头，此时内部实例 ID 为 `stg.<策略 ID>`（如 `stg.stg.demo-2`）。C++ 策略不设置环境变量时 SDK 仍按可执行文件 stem（剥掉最后一个扩展名；对无扩展名或 `.exe` / `.py` 入口等于派生策略 ID）作为身份；Python 策略（`.py`）由主进程经 `DZTRADER_STRATEGY_ID`（策略 ID）与 `DZTRADER_STRATEGY_HOME`（工作目录/入口目录，带尾分隔符）环境变量注入身份，SDK 优先读环境变量、缺省回落可执行文件名。策略类自动重启改用环境变量 `DZTRADER_STRATEGY_RECOVER=1` 标记恢复，不向策略参数追加 `--recover`（非策略进程保持既有行为）。

**页大小约束与单页截断**：本契约两个变长帧（`UI_INPUT`/`OUTPUT_UI`）的总大小（帧头+扩展头+payload）不得超过通道单页大小；`OUTPUT_UI` 侧由策略 SDK 写侧（`dz_output_ui`）按 `min(1MB, 页大小−帧头开销)` 截断 payload，超出部分丢弃；`UI_INPUT` 侧 UI 投递方须遵循同一单页上限（超上限单条输入由 REST 拒绝，不静默截断，契约 rest §2.14）。读端一律按扩展头 `data_size` 取 payload 长度，不得用 `strlen` 等遇零截断方式。

类型层真相源：`libs/strategy_api/include/dztrader/structs.h`、`libs/core/include/dztrader/core/core_struct.h`（`dztrader::LogicalPosition`）。

---

## dztrader::FRAME_UI_INPUT

**语义**：向指定策略进程投递用户输入（UI → 策略）
**数据流**：形态 3（总则 §4.2）——前端 → dzweb → 目标策略进程（帧头 `instance_id` = 目标策略 ID，如 `stg_demo`）；主进程同时作为事件通道消费方把本帧持久化为策略 I/O（`direction="in"`，见下「策略 I/O 持久化与订阅」）；无 RTN，单向投递（fire-and-forget）
**Payload**：变长 payload（内容与编码由策略自行约定，无固定 schema）；长度 = 扩展头 `data_size`

**时序**：无同步响应、无 RTN；本契约不规定策略的响应义务，前端不设 pending

**约束**：
- 定向帧，仅 `instance_id` 匹配的策略进程处理（策略 SDK 按自身策略 ID 匹配）
- 策略侧接收 API 由 SDK 提供：`void on_ui_input(std::string_view data)`（见 `strategy_base.h`）；SDK 按 `instance_id` == 本策略策略 ID 定向过滤后再回调
- 发送方（dzweb）未知策略是否存活时，策略进程侧可能无人认领被丢弃（总则 §4.1）；dzweb 仅在接受控制台输入（策略 `Running`）时写入本帧，并向订阅该策略的控制台连接回显（WS `strategy_output`，`direction="in"`，契约 webui-ws）
- 主进程持久化不依赖策略进程是否处理本帧：主进程按 `instance_id` 记录策略 ID、按扩展头 `data_size` 取原文；非法 UTF-8 字节在落库前替换为 U+FFFD（保持长度上限内不截断）

**镜像**：不进 dzweb 镜像；主进程持久化为策略 I/O（见下）

---

## dztrader::FRAME_OUTPUT_UI

**语义**：策略向 UI 自主输出数据（策略 → UI，类似 stdout），对应 `dz_output_ui`
**数据流**：形态 6 变体（总则 §4.2）——策略进程 → 事件通道；dzweb 消费并按控制台订阅转发到前端（帧头 `instance_id` = 来源策略 ID）；主进程同时消费并持久化为策略 I/O（`direction="out"`，见下「策略 I/O 持久化与订阅」）；无前端入口；无 RTN
**Payload**：变长 UTF-8 文本或 JSON（策略自行组织格式），无固定 schema；长度 = 扩展头 `data_size`

**约束**：
- `instance_id` = 来源策略 ID（与策略条目 `name` / `process_config` 的 key 一致，零转换关联）
- 与 `NOTIFY_UI`（契约 notify-ui）的区别：`NOTIFY_UI` 是通知消息（有级别/弹窗/时间戳，进通知缓存）；`OUTPUT_UI` 是策略自主上行输出（无级别无弹窗，不进缓存）；是否响应 UI 输入由策略自行决定，本契约不定义配对关系
- 接收方（dzweb）已消费本帧：只向订阅该策略的连接转发（WS `strategy_output`，`direction="out"`），非订阅连接零输出，不再广播给全部连接；订阅语义见下「策略 I/O 持久化与订阅」与契约 webui-ws
- 主进程持久化保留完整原文（最大到 SDK 单页上限约 1 MiB），不再截断、不设字节上限；非法 UTF-8 字节在落库前替换为 U+FFFD；单条输出可能已在 SDK 写侧按单页上限截断，控制台须提示
- 主进程写库不阻塞事件处理（独立后台写线程 + 有界队列，溢出丢最旧并计数、限频告警）；dzweb 只读查询策略库

**镜像**：不进 dzweb 镜像；主进程持久化为策略 I/O（非缓存，见下）

---

## dztrader::FRAME_SET_LOGICAL_POSITION

**语义**：策略上报自身逻辑持仓（策略认为应持有的仓位），用于 UI 监控策略持仓与账户实际持仓的偏差，对应 `dz_set_logical_position`
**数据流**：形态 4（总则 §4.2）——策略进程 → 事件通道（basic 帧，策略身份在 payload `strategy_id`）；**master 与 dzweb 都直接消费原始帧**（事件通道广播对全部等待进程可见）：master 维护策略逻辑持仓镜像（唯一权威，供全量回帧），dzweb 把原始帧应用到本地逻辑持仓镜像（供后台持仓匹配评估）；无前端入口；无 RTN；master 不重播本帧增量
**Payload**：struct `dztrader::LogicalPosition`（真相源：`libs/core/include/dztrader/core/core_struct.h`，非 JSON；字段表不重复）

**约束**：
- basic 帧：仅 `dztrader::FrameHeader` + struct payload，无扩展头；来源策略由 payload `strategy_id` 携带（总则 §5：帧头无 `instance_id` 的帧不得依赖帧头路由）
- `strategy_id` = 策略 ID，与 `dztrader::OrderReq.strategy_id`/`dztrader::OrderReport.strategy_id`（TD 透传策略 ID）一致，供 dzweb 关联订单 ↔ 逻辑持仓
- `account_id` 为空串表示该策略全部账户的逻辑持仓设为 0（`instrument_id` 忽略，`net_volume` 忽略固定为 0）；`account_id` 非空且 `instrument_id` 为空串表示该账户该策略全部品种清零；语义与 SDK 侧 `dz_set_logical_position` 文档一致（该 C 入参传 NULL 等价于空串；本帧 payload 为定长数组字段，不存在 NULL）
- 接收方（master 与 dzweb）不依赖帧来源路由：帧头无 `instance_id`，策略身份由 payload `strategy_id` 携带；空/非法 `strategy_id` 的帧忽略
- 消费方共用同一套逻辑持仓纯逻辑语义（绝对赋值/删除/通配清零/按策略清空，见下「策略逻辑持仓镜像与同步」）；master 不写出、不重播任何本帧增量帧
- **策略开发义务**：策略启动后必须自行向平台全量上报每个合约的逻辑持仓（无持仓合约以 0 或通配清零）；平台不做周期心跳、不持久化策略逻辑持仓镜像、不改当前策略 SDK；master 重启会连带重启策略与 dzweb，重启后以策略新上报为准

**镜像**：
- master：按 `(strategy_id, account_id, instrument_id) → net_volume` 维护内存镜像（策略进程停止/崩溃/移除时清除该策略全部条目）
- dzweb：按 `strategy_id` 维护本地逻辑持仓镜像（直收原始帧；启动同步屏障期间先缓冲，见下）；不直接进入 `MirrorStore` / WS 镜像，对外经 `system_alerts` 评估结果（契约 webui-ws §2.6）

---

## dztrader::FRAME_RTN_LOGICAL_POSITIONS

**语义**：master 推送**全量**策略逻辑持仓镜像（策略逻辑持仓快照），供 dzweb 在启动同步屏障中建立基线
**段归属**：按总则 §3 段内追加规则归入 32–63 UI 段（同段内下一个空闲号；帧值只写在帧类型头文件）
**数据流**：形态 4 变体（总则 §4.2）——master → 事件通道 → dzweb 事件监听；**进入 dzweb 本地逻辑持仓镜像（不是 MirrorStore 镜像域、无 WS 消息）**；无前端入口；无 RTN；仅 master 写出
**帧头**：JSON ext 帧（`dztrader::ExtFrameHeader`，无 `instance_id`）；消费方不得依赖帧头来源路由（总则 §5）
**Payload**：JSON

| 字段 | 类型 | 必填 | 说明 |
|------|------|------|------|
| `positions` | array\<object\> | 是 | 全量逻辑持仓条目；只含 `net_volume != 0` 的当前非零条目；镜像为空时为 `[]` |

`positions[]` 条目：

| 字段 | 类型 | 必填 | 说明 |
|------|------|------|------|
| `strategy_id` | string | 是 | 策略 ID |
| `account_id` | string | 是 | 账户 ID（非空） |
| `instrument_id` | string | 是 | 合约代码（非空） |
| `net_volume` | int | 是 | 净手数（多正空负；非零） |

```json
{"positions": [{"strategy_id": "stg_demo", "account_id": "00001", "instrument_id": "rb2601", "net_volume": 2}]}
{"positions": []}
```

**触发场景**：

1. master 启动初始化完成（`report_full_snapshot()`）
2. `QUERY_FULL_SNAPSHOT` 响应（总则 §7）；同响应另推 `dztrader::FRAME_RTN_PROCESS_STATUS`、`dztrader::FRAME_RTN_PROCESS_CONFIG` 与 `dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG`（契约 process）
3. **不**随 `SET_LOGICAL_POSITION` 增量逐条写出（master 不重播）

**约束**：

- 全量替代：dzweb 收到后以载荷整体替换本地逻辑持仓镜像，不做增量合并
- 条目按 `(strategy_id, account_id, instrument_id)` 升序稳定输出；不得包含 `net_volume == 0` 条目
- `SET_LOGICAL_POSITION` 的帧号、struct 布局与通配清零语义保持不变；本帧是 master 镜像的只读全量回帧，不新增策略写端协议
- 消费方对缺失/非法 `positions` 载荷丢弃并记日志，不破坏已有镜像（防御性）
- 不做周期心跳、不做镜像持久化

**镜像**：master 策略逻辑持仓镜像的全量导出；dzweb 收到后整体替换本地逻辑持仓镜像（见下节）

---

## 策略逻辑持仓镜像与同步

**状态机（master 与 dzweb 共用语义，实现为同一平台纯逻辑模块）**：

- 消费原始 `SET_LOGICAL_POSITION` 后按 `(strategy_id, account_id, instrument_id)` 更新：非空 `(account, instrument)` 绝对赋值（`net_volume == 0` 删除条目）；空 `account_id` 清除该策略全部条目；非空 `account_id` + 空 `instrument_id` 清除该策略该账户全部条目；通配时 `net_volume` 忽略
- 空/非法 `strategy_id` 的帧忽略；策略进程停止/崩溃/移除时清除该策略全部条目（master 由进程生命周期直接清除；dzweb 依 `process_status` 镜像判定非 Running 或条目消失）
- 按 `(account_id, instrument_id)` 聚合 `Σ L_i` 供持仓匹配评估使用（契约 webui-ws §2.6）

**dzweb 启动全量同步屏障**：

1. dzweb 启动后先进入同步态，并在事件监听就绪后继续发送既有 `QUERY_FULL_SNAPSHOT`
2. 从启动到收到 `dztrader::FRAME_RTN_LOGICAL_POSITIONS` 期间，收到的 `SET_LOGICAL_POSITION` 按到达顺序缓存（不直接应用）
3. 收到全量帧后：用载荷整体替换本地镜像 → 按到达顺序重放缓存帧 → 退出同步态转为实时应用；之后到达的增量直接应用
4. 同步完成后再次到达的全量帧幂等忽略（不重复替换/回滚）；若等待全量帧超时，按 5 秒重试 `QUERY_FULL_SNAPSHOT` 并保持缓冲
5. 未完成同步前逻辑持仓镜像标记**未就绪**：STG 持仓检查为 `unknown`，不得据此宣称匹配或空持仓
6. 同步完成后立即清除当前非 Running / 已移除策略的条目，之后按 `process_status` 镜像变化持续清理

**策略开发义务**：策略启动后必须自行向平台上报每个合约的逻辑持仓（全量；无持仓合约以 0 或通配清零）。平台不做周期心跳、不持久化策略逻辑持仓镜像、不改当前策略 SDK；master 重启会连带重启策略与 dzweb，重启后以策略新上报为准。

---

## dztrader::FRAME_SCHEDULE

**语义**：策略定时器触发通知，对应 `dz_schedule_after/every/at/daily`（`libs/strategy_api/include/dztrader/api.h`）
**数据流**：**不走共享内存**——定时器是策略进程内的 SDK 机制，触发帧由 SDK 本地合成（模拟 shm 帧布局），经 `dz_next_event` 返回；不广播、无 RTN、不进镜像
**Payload**：struct `dztrader::ScheduleEvent{timer_id}`（真相源：`libs/strategy_api/include/dztrader/structs.h`）

**语义要点**：

- `timer_id` = `dz_schedule_*` 返回的稳定 ID，周期/每日定时器每次触发的 `timer_id` 不变，`dz_schedule_cancel` 用同一 ID
- 帧指针仅在下一次 `dz_next_event`/`dz_release` 前有效；本地缓冲 32 槽，缓冲满时触发**推迟投递、不丢帧**（等待用户下一次领取腾槽补投）；定时器重排异常（如内存分配失败）属极端异常路径：该次触发丢失，且该定时器可能停止触发（SDK 输出诊断）
- 定时器推进点唯一在 `dz_next_event`（通道无用户帧时 tick）；`dz_wait` 纯等待（无定时器无限阻塞 / 有定时器等待至最近到期，已到期立即返回免系统调用）；`dz_next_md` 不驱动定时器。契约要求策略调用 `dz_next_event` 消费事件流——定时器是事件流的一部分，不调用则不触发。调用约定：先取完已就绪事件帧再 `dz_wait`（`dz_wait` 只看堆定时器，不看已合成未领取的定时器帧）
- 一次性（after/at）触发后自动取消；周期（every）按到期点+interval 重排不漂移，停滞期间错过的整周期不补触发；每日（daily）每次触发后按 wall clock 重算次日（自动适应时区/夏令时）
- 时间点参数为距午夜毫秒数（本地时区），如 14:55:00 → 53,700,000

**约束**：

- SDK 内部任务（SHM 预加载随机延迟）与用户定时器共用队列，但内部 ID 对用户不可见，`dz_schedule_cancel`/`dz_schedule_cancel_all` 结构上无法误删
- `dz_schedule_cancel_all` 仅清用户定时器（含已合成未领取帧与推迟投递队列），恒返回 true；`dz_schedule_cancel` 取消无效 ID 返回 false + `dztrader::ErrorCode::TimerNotFound`；`dz_schedule_*` 参数非法返回 `dztrader::TIMER_INVALID` + `dztrader::ErrorCode::InvalidParam`

---

## 策略 SDK 事件拦截总则（dz_next_event）

**处理优先级**：回补帧 > 延迟触发帧 > 用户帧 > 定时器帧 > 内部帧。断档回补帧（SDK 从交易库补取后经 replay 缓冲前置派发）先于任何实时帧返回，交付序 = 回补行 → 触发帧 → 暂存帧（见《帧契约：TD 数据同步》"回补交付序"）；其余用户帧（TD 回报/用户输入/SHUTDOWN）直接返回、零计时器开销；通道无用户帧时（通道空或 32 上限让位）触发到期定时器并返回定时器帧；内部帧在扫描用户帧时顺带消费（轻量处理，预加载重活由随机延迟定时器承担）。

**白名单（返回给策略用户）**：

- `ORDER_REPORT`(dztrader::FRAME_ORDER_REPORT)/`TRADE_REPORT`(dztrader::FRAME_TRADE_REPORT)：按 payload `strategy_id` 定向——仅 `strategy_id` == 本策略策略 ID 的帧放行；其他策略的回报、**保留策略标识**（`/external` 外部单、`/manual` 手工单、`/sync` 同步单，非任何策略所下）与空 `strategy_id` 一律拦截丢弃（td 网关按下单 `dztrader::OrderReq.strategy_id` 回填，见契约 td-order）。保留策略标识不参与策略过滤、不投递给任何策略，也不作为策略身份出现在 SDK/UI 的策略维度
- `POSITION_INFO`/`TRADING_ACCOUNT`：不按策略过滤，全量透传；引擎分发给策略 `on_position_info`/`on_trading_account` 回调（TD 网关查询链路已落地：登录完成协议在 Ready 前发起持仓/资金查询，响应经 SDK ingest seq 过滤后推送，见下"SDK ingest 过滤职责"）；盘中成交/活动平仓挂单变化触发的增量 `POSITION_INFO` 同样经 ingest seq 过滤推送（绝对态）
- `ACCOUNT_STATUS`(dztrader::FRAME_ACCOUNT_STATUS)：同上不按策略过滤，全量透传（payload 无 `strategy_id`，账户级广播帧）；SDK 引擎分发 `on_account_status` 回调（帧语义见《帧契约：账户登录状态》）
- `UI_INPUT`（定向本策略）：SDK 按 `instance_id` == 策略 ID 过滤
- `SHUTDOWN`（dztrader::FRAME_SHUTDOWN，`instance_id` == 策略 ID）：SDK 完成内部清理（取消内部预加载定时器、清定时器帧缓冲与推迟投递队列）后放行，策略用户可据此优雅退出（`REQUEST_SHUTDOWN_ALL` 已移除：全项目无写入/消费端）
- 本地合成的 `SCHEDULE`（dztrader::FRAME_SCHEDULE）

**拦截（SDK 内部消费，不返回策略用户）**：

- `PRELOAD_EVENT_SHM`（basic 广播帧，全策略生效） / `PRELOAD_MD_SHM`（`instance_id` 匹配本策略行情源）：随机 0–5s 延迟后执行预加载（契约 shm）
- `UPDATE_SHM_EVENT_SUBSCRIBER`：SDK 内部 `refresh_subscribers()`
- `NOTIFY_MD_STARTED`（本策略行情源）：SDK 自动补订阅期望集合
- `NOTIFY_MD_STOPPED`：非策略可见，SDK 直接丢弃（reader 保持打开，重启后自动补订阅，契约 md-subscription）
- 非本策略 / 保留策略标识 / 空 `strategy_id` 的 `ORDER_REPORT`/`TRADE_REPORT`；非本策略 `instance_id` 的 `UI_INPUT`/`SHUTDOWN`
- UI 域 TD 帧（`TD_RISK_REJECT`/`TD_TRANSFER_*`/`TD_PASSWORD_UPDATE_*`/`TD_BANK_BALANCE_*`/`TD_REFRESH_REQ`）：非策略可见，SDK 直接丢弃（契约 td-risk-reject / td-account-ops / td-refresh；风控拒单信息由拒单终态 `ORDER_REPORT` 提供）
- 其余平台帧（日志/SHM 配置、进程控制、md 控制、TD 控制帧、`OUTPUT_UI`/`SET_LOGICAL_POSITION` 他策略回声等）：丢弃（`TD_QUERY_ACCOUNT_STATUS` 是 SDK 写端帧——由 `dz_query_account_status` 发出，非读端白名单成员）

**SDK ingest 过滤职责**（TD 数据同步，账户级 seq 水位）：

SDK 在 `dz_next_event` 派发 TD 推送帧（`dztrader::FRAME_ORDER_REPORT` / `dztrader::FRAME_TRADE_REPORT` / `dztrader::FRAME_POSITION_INFO` / `dztrader::FRAME_TRADING_ACCOUNT`）时先经账户级 ingest 过滤，再返回策略用户：

- **seq 过滤（先于 strategy_id 过滤）**：对每个账户维护水位 W（启动时查交易库四表 `MAX(seq)` 聚合得，**单只读事务**保证原子性；真相源 `structs.h` 四 payload 末尾 `seq` 字段，语义见 ADR 0007）。`seq ≤ W` 的帧（快照已含）拦截、不返回策略用户；`seq > W` 放行并推进该账户水位。**过滤次序固定：seq 过滤先于 strategy_id 过滤**——seq 是"该账户本条是否已同步"的全局判定，strategy_id 是"本策略是否定向该条"的定向判定，两者正交。**水位与回补只有 SDK ingest 一个消费方**：dzweb 不维护水位、不做回补，记录由 REST 直查交易库、帧仅转发（见《帧契约：TD 数据同步》§8）
- **断档回补**：启动竞态窗口（在途帧写在 reader 开启前、落库在快照查询后）使首帧 `seq > W+1` 时，SDK 查交易库补回缺失区间，按 seq 序归并后派发
- **成交去重**：按 `(account_id, date, exchange_id, trade_id)` 二次防线去重（td 过滤器为第一道；`trade_id` 仅交易所内唯一，`exchange_id` 入键防多交易所同号丢成交），交易日切换清理
- **seq 倒退重置**：发现 `seq` 低于该账户已应用水位（数据被重置，非新的一天）时，清空该账户 ingest 状态、重查交易库设新水位后继续

**对策略透明**：W 快照、断档回补、成交去重、seq 倒退重置全部在 SDK ingest 层完成，策略回调语义在正常路径不受影响——`on_trade_report` 语义 = **每笔成交恰好一次**。**例外**：断档回补重试耗尽或回补缓冲溢出时按《帧契约：TD 数据同步》§5（消费端衔接）的"崩溃丢失"语义放行触发帧，缺失区间不再补齐。

**回调语义承诺**：`ORDER_REPORT`/`TRADE_REPORT`/`POSITION_INFO`/`TRADING_ACCOUNT` 回调（`on_order_report`/`on_trade_report`/`on_position_info`/`on_trading_account`）在 ingest 过滤、且正常路径（库可用、回补覆盖成功）下保证：

- **无陈旧帧**：`seq ≤ W` 的帧已在 SDK 拦截，不会送达回调
- **无断档**：启动竞态窗口的缺失区间由回补补齐
- **成交不重复**：`on_trade_report` 每笔成交恰好一次

**防饿死上限**：每次 `dz_next_event` 调用最多连续消费 32 条内部帧，超过则本次让位（优先返回已到期定时器帧，否则 NULL，下次调用继续处理）；用户帧随时立即返回。**例外**：断档触发帧在回补行之后返回（首查覆盖路径）；重试期间到达的 TD 帧按"宁缺勿乱"暂存，回补覆盖/耗尽后按 seq 序派发（见《帧契约：TD 数据同步》§5，不丢但会延迟）。

---

## 策略 I/O 持久化与订阅

**策略 I/O** 是策略控制台中用户输入与策略输出的持久化记录（不是日志）：`UI_INPUT` 每条输入与 `OUTPUT_UI` 每条输出各为一条记录，字段 = 策略 ID、方向（`in`/`out`）、UTC 毫秒时间戳（主进程收到帧的时刻）、完整原文（最大到 SDK 单页上限约 1 MiB，不截断、不设字节上限；非法 UTF-8 字节落库前替换为 U+FFFD）。

**归属与路径**：主进程是策略库 `strategy.db`（`$DZTRADER_HOME/db/strategy.db`）的唯一写者，dzweb 只读查询；master 启动期先于 SHM 与子进程建库/版本校验（schema 无迁移链），损坏或版本不符时连同 `-wal`/`-shm` 改名保留后新建、不阻塞启动；dzweb 探测到库缺失/版本不符/损坏时返回降级空态、不重建（契约 rest §2.14）；不与其它库 `ATTACH`。首期表 `strategy_io`（决策与 schema 见 ADR 0090）。

**写入路径**：主进程在 io_context 线程解析 `UI_INPUT`/`OUTPUT_UI` 后只做纯内存入队（不执行 SQLite）；独立后台写线程消费有界队列（容量写死），溢出丢最旧、累计丢弃计数并限频 WARN，绝不阻塞 io_context；批量短事务写入。

**保留与清理**：保留上限在 `dztraderd.json` 的 `strategy_console` 段（字段、默认值与校验约束见契约 process「strategy_console 配置段」），由主进程校验并持久化（帧 `SET`/`RTN_STRATEGY_CONSOLE_CONFIG` 见契约 process）；后台维护任务按定时器触发（低频维护，不是数据轮询），顺序为按 `ts` 删超龄行 → 每策略超 `max_rows_per_strategy` 删最旧 → 总量超 `max_total_rows` 删最旧，每批短事务、批间让出；`VACUUM` 仅按 freelist 占比条件尝试，配合 `wal_checkpoint(TRUNCATE)` 或等价。

**停机与重启缺口**：主进程优雅停机先做最后一轮事件排空并把剩余 I/O 入队、限时 flush 写队列，再取消清理定时器、停止写线程/关闭策略库；主进程崩溃到重启期间落在事件通道中的策略 I/O 不会被读取（reader 从当前写位置起步），重启后不可补回——已接受限制，写入 ADR 0090，不做读取位置持久化/重放。

**控制台订阅制**：`OUTPUT_UI` 不再由 dzweb 广播给全部连接；实时输出只推给经 `subscribe_strategy_output` 订阅该策略的控制台连接（同一策略的多个订阅连接都收到），输入回显只发订阅连接，非订阅连接零输出（WS 消息与订阅语义见契约 webui-ws §2.3/§3/§5）。历史经 REST 游标分页读策略库（契约 rest §2.14）；控制台输入仅管理员、仅策略 `Running` 时受理；策略停止/崩溃时输入禁用并说明原因。策略 I/O 不是日志：主进程转发的策略标准输出/错误仍留在主进程日志作为兜底。

---

## 变更流程

本契约随策略帧实现演进；修改必须执行 general §11.3 变更 checklist。
