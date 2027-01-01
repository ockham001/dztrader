# 帧契约：通用规则

本文件是全部帧契约的总则。各契约只写与本文件不同的部分；本文件未提及的规则按本节执行。

只规定协议，不约束内部实现。

---

## 1. 目录

`docs/frame_contracts/` 是进程间帧协议的唯一语义真相源：

| 主题 | 覆盖范围 |
|------|----------|
| 通用规则（本文件） | 帧布局、传输与数据流（§4 链路形态）、请求-响应总则、快照查询 |
| 日志 | SET/FLUSH/RTN_LOG_CONFIG |
| SHM 通道配置 | 事件/行情通道配置 + 预加载 + 订阅者刷新 + 行情通道读者注册 |
| UI 通知 | NOTIFY_UI |
| 进程 | 进程控制/状态/配置 + 策略注册 + 策略控制台配置 + 优雅退出请求 |
| 自动登录/登出排程 | SET/RTN_AUTO_LOGIN |
| 进度推送 | RTN_PROGRESS |
| 系统监控 | 实时快照 RTN_SYSMON_SNAPSHOT + 运行期配置 SET/RTN_SYSMON_CONFIG + 手动时钟查询 QUERY_SYSMON_CLOCK |
| 行情连接与订阅 | 连接请求、订阅/退订、订阅查询、行情生命周期通知 |
| 行情网关配置 | SET/RTN_MD_CONFIG |
| 行情网关状态 | RTN_MD_STATUS |
| 策略 | 策略用户输入/输出（主进程持久化策略 I/O、控制台订阅）、逻辑持仓、本地调度 |
| WebSocket 协议 | frontend ↔ dzweb 的 WS 信封与差异、前端行为义务 |
| REST API | frontend ↔ dzweb 的 REST 端点 |
| 交易委托请求 | TD_ORDER_REQ / TD_ORDER_CANCEL_REQ |
| TD 数据同步 | ORDER_REPORT / TRADE_REPORT / POSITION_INFO / TRADING_ACCOUNT（账户级 seq、登录日装载、回补、重置、登录完成协议） |
| 交易网关配置 | TD_REQ_MODIFY_CONFIG / TD_RTN_CONFIG |
| 交易网关状态 | TD_RTN_STATUS |

> 历史：本目录于 2026-07 由 `docs/flow_contracts/` 演进而来（后改名 frame_contracts）。2026-08 整理时新增本总则，原 00-05 顺延为 01-06，原 06-misc 拆解归位，原 07-10 编号不变。2026-08-16 契约文件名去除序号前缀，代码与文档引用改「契约 + 短名」格式（短名即文件名去扩展名）。

---

## 2. 帧布局（真相源：`libs/strategy_api/include/dztrader/structs.h`）

帧 = 固定头 + 可选扩展头 + payload。布局以头文件定义为准，本契约不重复字段。

- `dztrader::FrameHeader`：所有帧共用固定头（`frame_size` 整帧大小、8 的倍数；`frame_type` 帧类型）。
- 变长帧在固定头后紧跟一个扩展头，二选一：
  - `dztrader::ExtFrameHeader`：仅 `data_size`，无实例标识（广播/无路由帧）。
  - `dztrader::ExtInstFrameHeader`：`instance_id`（`char[64]`）+ `data_size`，带实例路由（定向/来源标识）。策略帧的 `instance_id` 为策略 ID（§5 身份边界）。
- 定长 struct 帧无扩展头。

**写入 API 真相源**：`libs/platform/include/dztrader/platform/frame_codec.h`（JSON 帧）与 `libs/shm/include/dztrader/shm/writer.h`（底层 `write_frame`/`write_ext_frame`）。

---

## 3. 帧号（真相源：两个头文件，本契约不逐一列举）

- 策略可见帧（优雅退出、行情数据、交易推送、策略输入/调度）+ 基础类型：`libs/strategy_api/include/dztrader/types.h`
- 其余平台帧（SHM 维护、日志配置、SHM 配置、填充/预加载、UI 通知、进程、行情控制、交易控制、策略上行输出）：`libs/core/include/dztrader/core/core_data_type.h`

分段约定（分配规则，值域真相源：两个头文件里的帧定义）：

| 值域 | 用途 |
|------|------|
| 0-31 | 填充、SHM 通道维护与预加载、日志、UI 通知、全量快照、进程控制/状态/配置、自动登录排程、进度、优雅关闭、策略注册 |
| 32-63 | 逻辑持仓（含全量回帧）、策略上行输出、策略控制台配置 |
| 64-95 | 行情数据推送、行情网关配置/状态/连接/订阅、行情通道读者注册 |
| 1000-1023 | 行情源生命周期通知、交易推送（委托/成交/持仓/资金/账户登录状态） |
| 1024-1123 | 交易控制（委托请求/连接/配置/状态）、账户查询、风控拒绝、出入金与改密 |
| 2000-2099 | 策略输入输出与本地调度 |

策略管理新增帧（只写帧名、不写值）：策略注册帧 `dztrader::FRAME_REQUEST_STRATEGY_REGISTER` / `dztrader::FRAME_RTN_STRATEGY_REGISTER` 归 0-31 段，策略控制台配置帧 `dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG` / `dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG` 归 32-63 段；协议语义见《帧契约：process》。

逻辑持仓全量回帧（只写帧名、不写值）：`dztrader::FRAME_RTN_LOGICAL_POSITIONS` 归 32-63 段（同段内下一个空闲号），为 JSON ext 帧、无 `instance_id`、仅 master 写出；协议语义见《帧契约：策略》。

**新帧分配规则**（帧名清单与热路径连号由 `frame_types_test` 锁定）：

1. 新帧号取**同段内下一个空闲号**，追加在段尾；禁止插空档、禁止跨段散布同一接收域（接收方 `switch (frame_type)` 依赖段内稠密以生成单张跳转表）。
2. **帧名是唯一引用方式**：帧的值只写在两个头文件里（`libs/strategy_api/include/dztrader/types.h` 策略可见帧、`libs/core/include/dztrader/core/core_data_type.h` 平台帧）；契约、注释、日志、测试一律写 `dztrader::FRAME_*` 名，**禁止写值**。
3. 无写端且无读端的帧**不保留号**：删除该行定义，号留给后续新帧（与"保留不复用"的旧约定相反，见 ADR）。

**帧头类型登记（现状）**：代码中无 `frame_has_instance_id()` 中央映射表；各接收方注册帧监听时自行声明该帧是否含 `instance_id`。声明与写端布局不一致时，解码失败按坏帧处理（WARN 丢帧，不影响其他帧）。新增帧时写端与全部接收方必须一致登记。`dztrader::FRAME_RTN_LOGICAL_POSITIONS` 登记为**无 `instance_id`**（JSON ext 帧，`dztrader::ExtFrameHeader`；master 唯一写出、dzweb 消费）。

---

## 4. 传输与数据流

### 4.1 逻辑角色与介质

| 角色 | 说明 |
|------|------|
| 前端 | WebUI / Qt UI，经 REST（契约 rest）与 WS（契约 webui-ws）与 dzweb 通信 |
| dzweb | WebUI 后端进程。逻辑组件：REST/WS 入口（controller）、领域服务（镜像更新 + WS 广播）、事件监听（事件通道读侧） |
| master | 进程管理进程（`dztraderd`），事件通道配置宿主 |
| 网关进程 | `dzmd_*`（行情）/ `dztd_*`（交易） |
| 策略进程 | `stg.*` |
| 事件通道 | SHM 内存文件映射的**广播介质**（通道名真相源：`core_data_type.h` 常量 `CHANNEL_NAME_EVENT`；多进程写）：无路由器，任何进程写入即唤醒全部等待进程（NamedSemaphore），接收方按 `frame_type` 与 `instance_id` 自行过滤。契约中的"方向"描述逻辑收发方，物理上帧对所有等待进程可见 |
| 行情数据通道 | 每行情源一个，单行情进程写，承载 tick/深度等高频数据帧（本轮契约不覆盖，见 §10 遗留） |

通用规则：

- 写入方义务：写帧后必须唤醒等待进程；接收方义务：只处理自己注册的帧类型与匹配的 `instance_id`。
- 本目录全部契约覆盖的帧（除行情数据帧）均走事件通道。
- 目标实例不存在/未启动 ⇒ 帧无人认领被丢弃 ⇒ 无 RTN ⇒ 前端 pending 超时兜底（§7 兜底规则的物理成因）。

### 4.2 标准链路形态

各契约"数据流"字段引用下列形态编号并只写差异；未提及的环节按形态定义执行。

**形态 1：标准 SET→RTN 环路**（前端发起的设置/查询类请求）

```
请求侧：前端 →(REST 契约 rest / WS 契约 webui-ws)→ dzweb 入口
        →(写 SET/REQ 帧 + 信号量唤醒)→ 事件通道
        →(全部等待进程唤醒；仅 frame_type 与路由键匹配者处理：instance_id 或 payload 目标字段)→ 目标进程 handler
响应侧：目标进程 handler →(写 RTN 帧 + 唤醒)→ 事件通道
        →(dzweb 事件监听)→ 领域服务 →(镜像 domain 更新)→ WS 广播 → 前端（清 pending）
```

- REST/WS 响应仅表示"已写事件通道"，生效信号 = 对应 WS 领域消息（契约 webui-ws §4）。
- 同一请求存在 REST 与 WS 两个等效入口时行为一致。

**形态 2：dzweb 自身短路**（目标 = dzweb）

```
前端 →(REST/WS)→ dzweb 入口 →(直调本进程处理，不经事件通道)→ 帧语义决定是否回推
```

- SET 类帧回推镜像 + WS（与形态 1 响应侧等价）；纯动作帧（如 FLUSH_LOG）无回推。

**形态 3：单向下行，无 RTN**（前端发起，fire-and-forget）

```
前端 →(REST/WS)→ dzweb 入口 →(写帧 + 唤醒)→ 事件通道 →(instance_id 匹配者)→ 目标进程
```

结果经其他帧（如 `RTN_PROGRESS`）体现或无反馈。`QUERY_FULL_SNAPSHOT`（dzweb 启动自发广播，§7）为本形态的无前端入口变体。

**形态 4：纯上行推送**（进程自发，无前端入口）

```
进程 →(写 RTN 帧 + 唤醒)→ 事件通道 →(dzweb 事件监听)→ 领域服务 →(镜像 domain 更新)→ WS 广播 → 前端
```

查询类响应（如 `RTN_MD_SUBSCRIPTIONS`，契约 md-subscription）为本形态的"不进镜像"变体：dzweb 注入 `source` 后透传广播。

**形态 5：后台进程间帧**（不经 dzweb、不进镜像、无前端参与）

```
进程 A →(写帧 + 唤醒)→ 事件通道 →(按 frame_type + instance_id / payload 归属自取)→ 进程 B
```

**形态 6：NOTIFY_UI 上行**（经 dzweb，不进镜像）

```
进程 →(写帧 + 唤醒)→ 事件通道 →(dzweb 事件监听)→ 通知缓存 + WS 广播 `notify_ui` → 前端
```

### 4.3 契约内引用格式

各契约以 `**数据流**：形态 N（总则 §4.2）` 引用，其后只写差异：逻辑方向与 `instance_id` 归属、前端入口端点（无则注明）、响应帧 → 镜像 domain → WS 消息名映射、短路/特例。

---

## 5. `instance_id` 规范

- 逻辑实例分两级：**进程级** = 进程名（如 `dzmd_ctp`、`dztd_ctp`）；**账户级** = 账户 ID（交易多账户场景）。
- 进程名由命名规则约束（`dzmd_*`/`dztd_*` 等）；系统保留进程名/前缀（`dztraderd`、`dzweb`、`dzsysmon` 与 `dzmd_`/`dztd_`）在平台层单一登记表维护，供策略 ID / 账户 ID 校验、exe 扫描器与 CTP 网关实例名校验共用；`stg.<name>` 是策略内部实例身份，不是进程名前缀（策略 ID 本身允许 `stg.` 开头）。
- **CTP 网关进程实例名**由可执行文件名（去掉启动扩展名 `exe_stem`）在运行时派生，不提供 `--name` 覆盖；行情网关前缀必须为 `dzmd_`、交易网关前缀必须为 `dztd_`；当前 CTP 网关的接口类型为 `ctp`（见《帧契约：md-config》《帧契约：td-config》「接口类型识别」），要求前缀后第一段为 `ctp`（`dzmd_ctp` / `dztd_ctp` 之后以 `_` 续写或到此结束；第一段不是 `ctp` 的名字如 dztd_v769_ctp 被拒绝）；若带 `_` 后缀则后缀非空且仅允许 `[A-Za-z0-9_-]`（无后缀的 `dzmd_ctp` / `dztd_ctp` 本身合法）；总长 ≤ 63 字节（`instance_id` 为 64 字节含结尾 NUL）；拒绝 `.`、空白与路径分隔符（带点版本名如 dztd_ctp_v7.6.9 被拒绝而不是截断）。非法实例名在启动时 fail-fast：以启动失败退出并输出明确原因。合法例：dzmd_ctp、dzmd_ctp_02、dztd_ctp、dztd_ctp_v769、dztd_ctp_tts。其它接口类型（如未来 `xtp`）的网关实例名按其 `interface_type` 派生，不在 CTP 网关启动校验范围。
- **运行期资源随实例名派生**：配置文件路径 `configs/<name>.json`、flow 目录 `flow/<name>`（td 为 `flow/<name>/<account_id>` 或账户 `ext.flow_dir`）、日志名、event reader 名、命名信号量名与 md 通道名均随实例名变化；改名即新实例，不自动继承旧配置或旧 flow（操作清单见两份网关组件文档）。
- **账户 ID = 柜台真实投资者代码**（[ADR 0056](../adr/0056-td-account-identity-investor-code-and-display-name.md)），**全局唯一**（跨全部接口类型，如 CTP / XTP 不冲突），作为账户级实例的唯一标识，**不携带进程名**；账户归属进程由业务配置 / 路由推断，不由 `instance_id` 承载。
- **账户级帧的 `instance_id` 就是账户 ID 本身**（如 `"00001"`），**不使用 `网关名:账户ID` 复合键**：网关名是运行期可变的进程实例名，不能作账户身份（ADR 0045）；账户级 `instance_id` 不随网关改名 / 换实例漂移。帧类型决定 `instance_id` 的级别——**一个帧类型要么是进程级、要么是账户级，不存在需要推断的情况**（消费方按帧类型静态确定，不做运行时猜测）。分级清单见各帧契约（`td-status`、`progress`、`td-config`、`td-connection`、`td-account-ops`、`td-data-sync`、`td-order`）。
- **共享键空间约束**：账户级与进程级 `instance_id` 共用同一份镜像顶层键空间与同一份订阅者命名空间，因此账户 ID 不得等于任何已注册进程名（`dztraderd` / `dzweb` / `dzsysmon` / `dzmd_*` / `dztd_*` / `stg.*`）；该约束由平台入口校验（契约 td-config §7）。
- 策略进程的内部实例 ID = `stg.<name>`（无 pid 后缀，重启复用同名；master 与策略 SDK 必须构造同名）；它只用于内部通道身份（订阅者/信号量/reader），不是策略身份——策略身份为**策略 ID**（由入口文件名派生，裸策略 ID，见《帧契约：策略》「身份边界」）。策略 ID 本身允许以 `stg.` 开头，此时内部实例 ID 仍按 `stg.<策略 ID>` 构造（如 `stg.stg.demo-2`），不视为冲突。
- 订阅者（读者）身份 = 进程 instance_id（策略 `stg.<name>`，其余进程为进程名），与该进程的事件通道信号量名一致（见契约 shm）。
- **身份边界**：`stg.<name>` 前缀**仅用于内存中的订阅者/信号量/reader/md 订阅者身份**（区分策略与系统组件，同一事件通道命名空间防冲突）。策略帧的帧头 `instance_id`、payload 内嵌 `strategy_id` 字段、展示层与 SDK 接口一律用**策略 ID**（由入口文件名派生、全局唯一且按 ASCII 小写查重、≤63 字节，如 `stg_demo`；策略只有策略 ID，无「策略名」；`stg.<name>` 仅作内部实例 ID，不出现于策略帧、展示层与 SDK 接口；本目录《帧契约：策略》《帧契约：UI 通知》按此执行）。
- 同一逻辑实例在全部契约中必须使用同一 `instance_id`（日志、SHM 配置、进度、镜像 key 对齐）。
- 帧头无 `instance_id` 的帧不得依赖"帧来源"路由；来源/目标必须显式在 payload 中携带（如 `target`/`name`/`source` 字段）。

---

## 6. Payload 编码规则

两种编码，判定标准固定：

| 编码 | 判定 | 真相源 |
|------|------|--------|
| JSON | 前后端通信帧（UI 可读、需校验/合并语义） | **schema 在本目录对应契约**；代码校验函数引用契约 |
| struct | 后台进程间通信、高频、策略 API 消费 | 对应头文件（`structs.h`/`core_struct.h`/`platform/*.h`）；契约只写帧名+引用，不重复字段 |

规则：
- struct 帧的字段定义只在头文件中出现一次；契约禁止抄写字段表。
- JSON 帧的 schema 只在契约中出现一次；代码不得另立一套字段语义。
- JSON 数值在目标类型范围内即可（不区分 int32/uint32/int64/uint64）。
- JSON 字段名与 platform 头文件类型保持一一对应（`platform/*.h` 是 JSON 帧的类型层真相源，见各契约引用）。

---

## 7. 请求-响应总则

- **SET/REQ 类帧必回对应 RTN**（前端 pending 以 RTN 为准）；RTN 一律全量（当前生效值）。
- 例外（无 RTN 的请求/通知帧）在各自契约声明；无 RTN 帧必须说明接收方如何获知结果（如进程退出状态、进度推送）。
- **极端情况兜底**：目标实例不存在/内部异常时 RTN 可能缺失；所有"必回 RTN"的 SET/REQ 均隐含"前端以 pending 超时兜底"，不逐契约重复。
- **快照查询** `dztrader::FRAME_QUERY_FULL_SNAPSHOT`：dzweb 启动时广播（无 `instance_id`，空 payload），各进程按自身契约上报对应 RTN（触发场景"QUERY_FULL_SNAPSHOT 响应"），无统一响应帧。
  - **快照不承诺完整性**：`snapshot`（WS）始终是"建连时刻 dzweb 已知镜像"；尚未上报/尚未启动的进程域由后续 RTN 增量补齐（前端幂等覆盖）。进程启动初始化完成后主动上报（各契约触发场景 2）是完整性收敛的机制。
  - 前端页面刷新不重新广播本帧，直接查询 dzweb 镜像。
- **并发语义**：同一实例的 SET 由接收方串行应用；前一 SET 未回 RTN 前收到后一 SET，允许排队或拒绝，具体见各契约（未声明则允许排队，RTN 顺序 = 应用顺序）。

---

## 8. 校验失败与错误处理总则

校验失败/持久化失败/状态保护拒绝的**四件套**（各契约简称"四件套"）：

1. 回滚旧值（内存镜像不变）
2. 日志（必须）
3. `NOTIFY_UI` 错误级别通知（必须）——按《帧契约：UI 通知》进入消息中心；是否出常驻 toast 只由产生侧显式声明的 toast 白名单决定（ADR 0080；校验失败 / 持久化失败 / 状态保护拒绝这类配置类失败**不**出 toast；CTP 下单拒单一律 `popup=true`、不按错误码区分，部分取代见 ADR 0093）
4. 回 RTN（旧值/回滚后值）

其余总则：
- **`null` 语义**：默认任何位置出现 `null` 均为校验失败；仅当契约显式允许时例外（如 `env` 内部 key 的 value 为 null 表示删除、查询响应 `error` 字段成功路径为 null）。
- **未知字段**：JSON patch/payload 中的未知字段一律忽略（前向兼容）；此规则适用于全部 JSON 帧，不逐契约重复。
- **空对象 patch `{}`**：无操作，校验通过，仍回 RTN（当前值）。
- 失败原因的传达方式（`message` 字段 / `error` 字段 / 仅 NOTIFY_UI）由各契约声明，且每帧必须二选一：要么在 RTN 中携带错误，要么声明"无 RTN 兜底 + NOTIFY_UI"。

---

## 9. 镜像总则（dzweb）

- dzweb 为每个实例维护镜像（key = `instance_id`，无 `instance_id` 帧挂固定 `dztraderd`）；收到 RTN 更新对应 domain 并 WS 推送。
  - 例外：发送方为**唯一固定内部进程**的无 `instance_id` 帧，由对应契约声明固定挂载实例（如契约 sysmon 的快照帧固定挂 `dzsysmon`）。
- dzweb **自算镜像域**（不由事件通道 RTN 写入，如评估结果域 `system_alerts` 挂固定 `dztraderd`）同样进镜像与 `snapshot`，字段与更新语义由对应契约（《帧契约：webui-ws》§2.6）定义；它不是 `QUERY_FULL_SNAPSHOT` 响应，也不是事件通道帧。
- **键空间是共用的一维空间**：进程级（进程名）与账户级（账户 ID）条目在同一层，因此账户 ID 不得等于任何已注册进程名（§5）。
- **账户级镜像的清理不由投递方路径承担**：账户级条目的 key 不含进程名，进程停止 / 崩溃 / 被移除时**不能**按进程名清（那是进程级清理路径）。dzweb 按**账户注册表**反查该网关的账户集，逐个清 `td_status` / `progress` 并广播；注册表降级时放弃清理（宁残留不猜）。账户从配置帧消失时同样清掉。
- RTN 全量覆盖：前端直接整体覆盖本地镜像，覆盖天然含删除。
- 镜像 domain 名与 WS 消息的映射见契约 webui-ws；镜像不进"高频数据"。
- 仅查询响应（如订阅详情）不进镜像，dzweb 透传广播。

---

## 10. 本轮范围与遗留

- 本目录当前覆盖事件通道的低频控制/配置/通知帧。
- **已覆盖**：策略帧（`dztrader::FRAME_UI_INPUT`/`dztrader::FRAME_OUTPUT_UI`/`dztrader::FRAME_SET_LOGICAL_POSITION`/`dztrader::FRAME_RTN_LOGICAL_POSITIONS`，见《帧契约：策略》；主进程持久化策略 I/O 与控制台订阅制，master 策略逻辑持仓镜像与全量回帧）；策略注册与策略控制台配置帧（`dztrader::FRAME_REQUEST_STRATEGY_REGISTER`/`dztrader::FRAME_RTN_STRATEGY_REGISTER`/`dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG`/`dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG`，见《帧契约：进程》）；TD 数据同步（TD 推送 `dztrader::FRAME_ORDER_REPORT`/`dztrader::FRAME_TRADE_REPORT`/`dztrader::FRAME_POSITION_INFO`/`dztrader::FRAME_TRADING_ACCOUNT` 的账户级 seq/登录日装载/回补/重置/登录完成协议，见《帧契约：TD 数据同步》）；交易网关配置与状态（`dztrader::FRAME_TD_REQ_MODIFY_CONFIG`/`dztrader::FRAME_TD_RTN_CONFIG`/`dztrader::FRAME_TD_RTN_STATUS`，见《帧契约：交易网关配置》《帧契约：交易网关状态》）；交易账户连接控制（`dztrader::FRAME_TD_CONNECT`/`dztrader::FRAME_TD_DISCONNECT`，见《帧契约：交易账户连接控制》）。完整清单见 [README](README.md) 目录地图。
- **未覆盖**（后续独立契约，本目录暂不收录）：生命周期通知 `dztrader::FRAME_NOTIFY_TD_STARTED`/`dztrader::FRAME_NOTIFY_TD_STOPPED`（进程级）与 `dztrader::FRAME_NOTIFY_TD_CONNECTED`/`dztrader::FRAME_NOTIFY_TD_DISCONNECTED`（**账户级**，`instance_id` = 账户 ID，空 payload——写端见 `apps/ctp/td/td_api.cpp`，当前无消费者）；行情/交易数据帧（`TICK`，struct payload）。
- `DZ_FRAME_SYS_SCHED`：该帧与其 payload（`DzSysSched`）已于 2026-08 随"系统调度域废弃"**从公开头移除**（此前无任何进程消费，md 已于 2026-07 移除处理），定义行一并删除、不再占号。策略侧定时需求由 `dz_schedule_*` 定时器接口承担（见《帧契约：策略》）。

---

## 11. 契约编写与变更规则

### 11.1 每份契约的固定模板

1. **覆盖帧**：帧名清单（帧号不写，见 §3）
2. **语义/数据流/路由**：引用 §4.2 链路形态编号 + 差异（逻辑方向、`instance_id` 语义、前端入口端点、响应→镜像→WS 映射；后台帧注明广播或定向）
3. **Payload**：JSON schema（字段表 + 示例）或 struct 引用
4. **校验**：仅写与总则不同的规则
5. **时序与触发**：响应帧、触发场景（含"QUERY_FULL_SNAPSHOT 响应"时只写差异）
6. **镜像**：dzweb 镜像 domain 与 key 规则
7. **前端义务**（如适用）：仅跨进程可观察行为（pending 清除由哪个消息触发、超时兜底、错误展示来源），不写视觉细节

### 11.2 锚点

- 规则用 `§` 编号锚定；**禁止以行号引用契约**（行号随编辑漂移）。
- 跨契约引用格式：《帧契约：\<主题\>》§N。

### 11.3 变更 checklist

修改契约必须同步检查：

1. `libs/platform/include/dztrader/platform/*.h` 类型/校验函数（JSON 帧）
2. 帧号/帧头登记（`types.h`/`core_data_type.h`/接收方注册处）
3. dzweb 领域服务（镜像 domain + WS 广播）
4. 前端 store/组件
5. 相关单测与 frame_types 测试
6. 契约 webui-ws 与 rest 的 WS/REST 映射表

另：改动进程状态机 / 失败语义 / 生命周期 / 线程模型时，同步 `docs/components/<进程>.md` —— 契约只写跨进程可观察语义，进程内行为由组件文档承载（#203 的 review 曾发现 `dzmd_ctp.md` 登录会话模型未随 `LoginFailed` 更新）。

契约定稿后，实现与契约的冲突（含既有实现偏离）以契约为准；修实现需走对应模块流程（`apps/ctp/md` 另有锁定规则）。

### 11.4 计划符号（契约先行）

契约先行要求先写契约、后落实现（§11.3）：契约里先出现的函数/字段名，代码里暂时不存在，符号检查（#191）会把反引号包裹的这类名字判成缺失。契约文件因此可以用**计划符号标记**显式声明待实现的名字；一条标记只声明一个符号，语法：

```markdown
<!-- pending-symbol: planned_widget (#246) -->
```

- **作用域**：仅在 `docs/frame_contracts/` 下的文件生效，且只豁免**本文件**里该符号的缺失错误；同一符号出现在另一份契约中时需各自标注。其它活跃文档出现标记一律报错（机制不扩散到 components、agents 等）。
- **清除义务**：符号实现落地后必须删除标记；符号一旦能在代码中找到，检查器即报 stale 标注错误——留着标记会让「符号被删」重新逃过检查。
- **检查器行为**：接受标记并汇总打印待实现清单（文件:行 名称 (#issue)）；格式非法（缺名称、缺 issue 号、一条多符号）报错并说明期望格式；围栏代码块内不解析；`--selftest` 覆盖上述正反例。
