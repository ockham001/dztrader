# dztraderd（主进程）架构设计

本文档描述 dztraderd 主进程的架构设计与核心机制。

## 进程编排

主进程是全部子进程的唯一编排者：拉起、监控、停止、重启均由主进程集中决策。编排依据为**进程注册表**——主进程启动时从配置加载（拉起依据见「启动顺序」）。

### 启动顺序

- 三趟启动：**第一趟全部行情进程**（同时创建各行情通道元数据，并为每个 md 挂 ready watchdog），**第二趟其余非策略子进程**（交易网关、内部进程、dzweb 等，立即启动，不等待 md ready），**第三趟同步有界等待被策略引用的 md ready**，逐源启动绑定策略（spawn 前预注册读者 `stg.<name>` 并注入 `DZTRADER_MD_SOURCE`）。策略条目只在期望运行态 `enabled=true` 时启动；`enabled=false` 的策略跳过启动（不进入 pending），仍推 `Stopped` 或由 `QUERY_FULL_SNAPSHOT` 快照覆盖其状态。
- **策略启动转换与身份注入**：策略 spawn 时以 `work_dir`（缺省入口所在目录）作为子进程工作目录，并注入 `DZTRADER_STRATEGY_ID`（策略 ID）与 `DZTRADER_STRATEGY_HOME`（`work_dir` 或入口目录，带尾分隔符）。`kind=python` 的策略把命令行转换为「解释器 + 入口脚本 + 参数」，解释器按 显式 `python` → `DZTRADER_PYTHON` → `[master].python_executable` → PATH 探测 `python3`/`python` 解析；未探测到时不 spawn，状态为 `Crashed`、`message` 含 `python interpreter not found`（手动 Start 回 `StartFailed` 并保留该 message）。
- 等待超时（`master.md_ready_timeout_sec`，默认 5s）后仍未 ready 的源，其绑定（且 `enabled=true`）的策略**不 spawn**，进入 **pending**（状态 `Starting` + message "waiting for md source <name>"），等待晚到 `NOTIFY_MD_STARTED` 补启动；pending 策略被 Stop 即从 pending 集合移除并推 `Stopped`。
- md 就绪等待期间：master 同步 drain event channel 处理 `NOTIFY_MD_STARTED`（`start_all` 在 `ioc.run()` 之前执行，不能依赖 asio 异步）。
- 非策略子进程（交易网关、dzweb、内部进程）的拉起由配置决定；内部进程条目配置在 `dztraderd.json` 的 `internal` 段（map，形制同 `md`/`td`），与网关共用拉起、监护、崩溃退避重启与有序关闭语义，`dzsysmon` 是首个内部进程。策略进程的存在性由配置决定，**是否拉起由期望运行态 `enabled` 与行情源就绪状态共同决定**（`Start` 受理置 `enabled=true` 并持久化、`Stop` 受理置 `enabled=false` 并持久化；详见《帧契约：process》「期望运行态（enabled）」），策略配置的 `md_source` 必填（校验非空、长度 ≤63、无路径/控制字符），源缺失时策略 pending 而非配置错误。
- **md ready watchdog（契约 4.5）**：每次 spawn md 进程后启动就绪定时器，收到对应 `NOTIFY_MD_STARTED` 时取消；超时按"是否存在运行中绑定策略"区分——存在则判定该次 md 启动失败，terminate 并走 restart policy；不存在则不杀 md、策略保持 pending、记录 ERROR、等待晚到 STARTED。

### 崩溃检测与自动重启

- **检测**：事件驱动——子进程退出回调触发，无轮询。
- **重启**：全部子进程（含策略）统一按各自重启策略（启用开关、最大次数、退避间隔，按进程可配）自动重启；策略条目触发自动重启前还须检查 `enabled=true`，`enabled=false` 时取消/忽略挂起重启定时器；整体关闭期间抑制自动重启。自动重启时策略类子进程注入 `DZTRADER_STRATEGY_RECOVER=1` 标记恢复（不向 args 追加 `--recover`），非策略进程维持既有 `--recover` 追加行为。`Crashed`（`message` 含退出码与重启信息）、正常退出（exit 0）与自动重启都不改变 `enabled`；等待退避重启期间 `RTN_PROCESS_STATUS` 的 `restart_pending=true`（仅此期间为 true，其余缺省/false）。
- **清理时机**：检测到行情进程崩溃立即标记通道 `Stopped`（保留读者列表与元数据句柄，不关闭通道，策略 reader 保持打开）、代发 `NOTIFY_MD_STOPPED`、上报告警，随后再走重启，不做"保留现场等重启"。

### 停止与整体关闭

- 单进程停止：主进程定向发送停止请求，等待退出，超时强制终止。对策略条目，`Stop` 被受理即置 `enabled=false` 并持久化、从等待行情源集合移除、取消挂起重启定时器（帧顺序与状态语义见《帧契约：process》「期望运行态（enabled）」）；运行中的进程进入 `Stopping` 后由退出推 `Stopped`/`Crashed`，等待重启的 `Crashed` 策略被 Stop 时取消定时器并保持 `Crashed`、`restart_pending=false`。
- 整体关闭：**逆序停止**（依赖方先停、被依赖方后停）——策略 → 交易网关 → 行情进程 → 内部进程 → dzweb（UI 例外：最后关闭，可展示关闭进度）；逐批停止、等退出、超时强制终止后进入下一批。内部进程放在行情网关之后、UI 之前：监控进程要活到能记录其他进程的退出过程，但无需活过 UI。
- 策略 I/O 收尾顺序（ADR 0090 决策 9 / 《帧契约：strategy》「停机与重启缺口」）：全部子进程停止后，主进程先做最后一轮事件通道排空并把剩余策略 I/O 入队，再限时 flush 写队列，随后取消策略库清理定时器，再停写线程/关闭策略库，最后才停事件监听线程、取消既有 SHM 定时器并释放 SHM（`ShmManager::release_all` 在已注入策略 I/O 写线程时按此顺序执行；未注入时保持原释放顺序）。
- 全部子进程退出（含强制终止收尾）后，主进程自身才退出。
- 广播式全员关闭帧不采用，整体关闭一律走逆序编排。

### 孤儿进程清理与单实例

- 主进程自身崩溃后残留的子进程（孤儿），由主进程**下次启动时一次性扫描并终止**（依据持久化的子进程 PID 记录）；运行期不做心跳探测。
- 主进程崩溃到重启的空窗期内，子进程对 event 通道的写入照常；残留数据由下次启动的孤儿清理与通道重建流程处置。
- 主进程以**文件锁**保证全系统单实例运行。

### 动态注册

对未注册进程的 Start 请求，主进程找到同名网关可执行文件即动态注册（写配置持久化）并启动；策略进程有独立注册流程，不适用。进程存在性以配置为唯一真相源。

## 并发与调度

**无轮询**：一切事件源均由信号量或回调驱动，绝不采用轮询。

### 线程模型

**asio 主线程**（io_context 单线程）：承载全部逻辑。

**信号量监听线程**：阻塞等待 event 通道信号量，被唤醒后仅向主线程投递「排空通道」任务，随即继续等待；自身不读取、不解析、不处理任何数据。

**策略 I/O 写线程**（`StrategyIoWriter`，策略库建库成功时启动）：独立后台线程消费有界队列、批量写 `strategy.db` 并执行低频清理维护任务；SQLite 不在 io_context 线程执行（见「策略库与策略 I/O」）。

## SHM 通道

主进程统一管理全部通道的元数据与订阅者（读者）列表。

### event 通道：宿主与权威写者

- **meta 单一实例共享**：reader / writer / cleaner 持有同一 meta 实例；进程内读写均在主线程、零同步，跨进程由 meta 内建机制保证。
- **锁模型**：writer 持有 1 个崩溃安全的进程锁（跨进程写互斥）；reader 无锁；无任何线程锁。
- **权威写者职责**：主进程经 event 通道写进程状态、订阅者变更、生命周期通知等系统帧，是系统权威信息的源头。
- **信号量分配**：每进程一个命名信号量，由主进程创建并按进程身份分配；通道写入后按读者列表唤醒目标进程信号量。

### 策略逻辑持仓镜像（契约 strategy）

- **共享纯逻辑**：状态机与 JSON 全量载荷（序列化/解析）在 `libs/platform/include/dztrader/platform/logical_position.h`（`platform::LogicalPositionStore`）；当前接入 master，dzweb 后续接入时按 ADR 0091 复用同一模块与语义。
- **消费与镜像**：`ShmManager::handle_frame` 第一层（`instance_id` 网关判定之前）消费策略进程原始 `dztrader::FRAME_SET_LOGICAL_POSITION` basic 帧：校验 `frame_size`（不足 `dztrader::FrameHeader + dztrader::LogicalPosition` 的帧 WARN 丢弃）、有界读取定长字段，经共享纯逻辑更新 `(strategy_id, account_id, instrument_id) → net_volume` 内存镜像；空/非法 `strategy_id`（`validate_strategy_id`）的帧忽略。非空 `(account, instrument)` 绝对赋值（`net_volume == 0` 删除条目）；空 `account_id` 清该策略全部条目；非空 `account_id` + 空 `instrument_id` 清该策略该账户全部条目（通配时 `net_volume` 忽略）。
- **生命周期清空**：策略进程正常退出、崩溃或移除（运行中经 `on_child_exit`、未运行经 `notify_removed_for_inactive` 兜底）时由 `ProcessSupervisor` 清空该策略全部条目。
- **全量回帧**：`report_full_snapshot()`（master 启动初始化完成与每次 `dztrader::FRAME_QUERY_FULL_SNAPSHOT` 响应）写出 `dztrader::FRAME_RTN_LOGICAL_POSITIONS`（JSON ext 帧、无 `instance_id`）：`{"positions":[{"strategy_id","account_id","instrument_id","net_volume"}]}`，仅非零条目、按 `(strategy_id, account_id, instrument_id)` 升序，空镜像为 `{"positions":[]}`。master **不写出/不重播**任何 `dztrader::FRAME_SET_LOGICAL_POSITION` 增量帧，不做周期心跳、不持久化镜像。

### 进程身份（instance_id）

- 每进程一个、全局唯一：非策略进程直接以进程名标识（可执行文件名），不加前缀；策略条目以**策略 ID** 为身份（**由入口 `exe` 文件名派生**：basename 去掉末尾 `.exe`/`.py`（大小写不敏感）；1–63 字节；仅 ASCII 字母/数字/`_`/`-`/`.` 且 `.` 分段、每段以字母或数字开头结尾；保留大小写但按 ASCII 小写查重；排除 Windows 设备名与系统保留进程名/前缀（`dztraderd`/`dzweb`/`dzsysmon`/`dzmd_`/`dztd_`，`stg.` 开头允许）；规则单一真相源见契约 process `dztrader::FRAME_REQUEST_STRATEGY_REGISTER`）：SDK 优先读主进程注入的 `DZTRADER_STRATEGY_ID` / `DZTRADER_STRATEGY_HOME`，缺省回落可执行文件 stem / 可执行文件目录。策略配置 `dztraderd.json` 的 `strategy` 数组条目不存 `name` / `kind`（加载时从 `exe` 派生；出现旧字段即拒绝加载），`process_config` 镜像仍以派生策略 ID 为 key 并携带派生 `kind`。
- 策略帧的帧头 `instance_id`、payload 内嵌 `strategy_id` 与展示层一律使用**裸策略 ID**；`stg.<策略 ID>` 仅作内部实例身份（订阅者 / 信号量 / reader），不是帧头发送者身份（契约 general「身份边界」/ strategy）。

### 订阅者管理

- 事件通道订阅者由**主进程统一维护**：拉起子进程即注册、停止即注销（主进程自身也在启动时注册）。
- 每次变更通过事件通道广播更新帧，通知所有进程刷新本地订阅者缓存。
- 订阅者以进程身份命名，重启复用同名。

### 页文件生命周期与旧页清理

- 页文件前向追加、序号只增不减；旧页由清理机制删除，防止磁盘无限增长。
- **主进程是唯一清理者**：统一清理 event 与全部行情通道——删除下限需全量读者视图，只有统一维护读者列表的主进程具备全局判断能力。
- **删除下限**：仅删除低于所有读者 / 写者最小页序号的页，消费者在用页绝不删除。
- 清理策略（保留页数 + 保留时长）全局统一一份挂主进程，皆为 0 表示不清理；随主进程维护定时器周期执行，无独立线程。

### 行情通道：读者（接入）规则

行情通道的读者（接入）规则，区别于订阅合约规则。术语约定：本节"订阅"仅指订阅合约；打开 / 关闭行情通道称为"接入 / 断开接入"（成为 / 退出读者）。

#### 谁可接入

任何进程均可接入行情通道，不限策略。

#### 接入与断开

- **接入**：进程必须先向主进程发送接入该通道的请求，收到响应之后才能接入；否则接入的通道不保证安全，且不会有信号量唤醒（主进程未将该进程加入读者列表）。初始接入由进程自行发起请求，不依赖 `NOTIFY_MD_STARTED`；该广播仅用于重接入。
- **接入失败**：运行期间（主进程启动流程完成之后）若请求的通道对应的行情进程未配置（主进程不会拉起）、未运行，或通道未就绪（行情进程尚未发出 `NOTIFY_MD_STARTED`），响应携带失败信息，接入进程不得接入该通道。接入请求在途时行情进程停止的，同样按接入失败处理。失败后的后续处理（重试、放弃）由接入进程自行负责，本规则不作约定。已 tombstone（被 Remove）的通道同样按"未配置"拒绝接入。
- **主动断开**：行情进程运行期间，接入进程可向主进程发送断开请求，由主进程将其从读者列表移除。
- **强制清理**：接入进程退出或崩溃时，由主进程代为清理其读者记录，防止僵尸读者。本条清理接入进程自身的读者记录，与下述行情进程停止时保留整表的处理相互独立、互不覆盖。

#### 启动顺序

主进程启动时优先启动行情进程，通道由主进程创建，确保通道先于接入者存在（编排细节见「进程编排」）。策略进程不再自行发起接入（1013），而由主进程在 spawn 前统一预注册读者（`stg.<name>`）。

#### 行情进程生命周期

- **`NOTIFY_MD_STARTED`（行情进程发送）**：行情进程在通道就绪、可接受合约订阅时即发送，不以完成登录为前提——未登录状态下其他进程同样可订阅合约，仅暂不转发至柜台。策略进程收到后由 SDK 按期望集合全量补订阅（期望集合由 SDK 维护；不重开 reader、不重新接入）。普通策略的读者生命周期与进程同长，md 停止/删除时不关闭。
- **`NOTIFY_MD_STOPPED`（主进程发送）**：此前接入过该通道的进程收到后，此前订阅的合约无效；继续订阅虽无效但不导致崩溃（容错设计），建议不订阅。策略 SDK 拦截并忽略该帧（reader 保持打开，重启后由 SDK 自动恢复订阅）。
- **停止后果**：行情进程停止时（正常停止或崩溃），通道标记 `Stopped`，**保留读者列表与元数据句柄**（策略 reader 与进程同生命周期，PageCleaner 仍需遍历该通道以保护存活 reader）；通道本身不销毁。
- **移除后果**：移除行情源（Remove，配置已删）时，主进程将通道标记 **tombstone**——**不删文件、不清空读者列表、不释放元数据句柄**，仅供 PageCleaner 继续清理旧页与同源重加复用；此后接入请求按"通道未配置"失败。与停止后果的"保留待重启复用"不同，tombstone 的配置已删，同源重新添加时走 page_size 复用/重置逻辑。物理清理（`destroy_md_channel`，删除通道目录）仅保留给未来主动维护入口，Remove 流程不再调用。
- **通道关闭条件**：行情进程未运行且无进程接入（读者列表为空）时，主进程必须标记该通道 `Stopped` 并复位就绪标志；不触碰数据文件、读取位置、page_size 与读者列表（保留待重启复用），停止期间旧页清理按现有规则继续（tombstone 通道也在 PageCleaner 遍历范围内）。
- **崩溃重启过程的边界**：自主进程检测到行情进程崩溃（发出 `NOTIFY_MD_STOPPED`）开始，至以下任一时刻结束——重启成功（新行情进程发出 `NOTIFY_MD_STARTED`），或主进程放弃重启（重启策略禁用、超过最大重试次数、重启拉起失败、收到移除请求）。放弃重启后，该行情进程视为"未运行"。

#### page_size 可改性

page_size 可改的充要条件：无运行中绑定策略（读者列表中的策略 reader 均已释放或策略已退出），且行情进程未运行（非正常运行中、非崩溃重启过程中）。凡不满足者均不可改：行情进程正常运行中，或有运行中绑定策略（其 reader 仍映射旧 page_size 页文件）。

page_size 仅人工经配置文件修改（SET 帧完全跳过该字段，无程序化修改入口）。master 在 `MdChannelState` 保存每个通道最近一次 page_size；md 启动时若配置 page_size 与 `last_page_size` 不一致且无运行中绑定策略，则释放旧 meta 后重新 `open_or_create`，由通道内建机制重置：自动清空全部页文件、写位置归零、按新值重建。tombstone 复用场景的 page_size 比较必须使用 `last_page_size`，不能只重读 `<source>.json`（Remove 后文件缺失，默认值会误判为变更并触发意外重置）。

## 策略库与策略 I/O（strategy.db，ADR 0090 决策 4/9）

- **归属与路径**：`$DZTRADER_HOME/db/strategy.db`（`paths::strategy_db()`），主进程唯一写者、dzweb 只读查询，不与其它库 `ATTACH`；共享 schema / UTF-8 清洗 / 只读查询接口在 `libs/platform/include/dztrader/platform/strategy_io.h`（`kStrategySchemaVersion = 1`、`ensure_strategy_db`、`sanitize_utf8_replace`、`query_strategy_io`）。
- **启动期建库/版本校验与损坏重建**：master 在行情库初始化之后、ShmManager 与子进程启动之前调用 `initialize_strategy_db()`（失败不抛异常、记 ERROR 并降级启动）。`ensure_strategy_db` 首次建库设置 WAL 与写端 `busy_timeout=15000`，建立 `strategy_io(id INTEGER PRIMARY KEY AUTOINCREMENT, strategy_id TEXT NOT NULL, direction TEXT NOT NULL CHECK(direction IN ('in','out')), ts INTEGER NOT NULL, content TEXT NOT NULL)`、`idx_strategy_io_sid_id(strategy_id, id)`、`idx_strategy_io_ts(ts)` 与 `PRAGMA user_version=1`；schema 无迁移链（只增不改）；版本一致且表存在时幂等启动零写入；版本不符、明确损坏或 version=1 但缺表时连同 `-wal` / `-shm` 改名保留（`<path>.old-<timestamp>[-N]`）后新建（历史丢失为 ADR 0090 已接受语义），目录/锁/打开失败等可重试错误不改名、不建库。建库失败时不创建写线程，收到策略 I/O 帧安全忽略。
- **事件通道消费**：`ShmManager::handle_frame` 第一层在 `instance_id == name_` 网关判定之前处理 `dztrader::FRAME_OUTPUT_UI` / `dztrader::FRAME_UI_INPUT`：按扩展头 `data_size` 取 payload（不使用 `strlen`），校验 `frame_size` / `data_size` 与 `instance_id`（64 字节内 NUL 终止且非空），畸形帧 WARN 丢弃；`direction` 分别为 `out` / `in`，`strategy_id` = `instance_id`，`ts` = 主进程收到帧的 UTC epoch 毫秒，`content` 保留完整原文（不截断，最大到 SDK 单页上限约 1 MiB），非法 UTF-8 字节经 `sanitize_utf8_replace` 替换为 U+FFFD 后入队。io_context 线程只做纯内存入队，**不执行 SQLite**。
- **背景写线程与有界队列**：`StrategyIoWriter` 独立后台线程消费写死容量 4096 的有界队列（`enqueue` 满则丢最旧、累计 `dropped_count`、首次立即并每 5s 至多一条限频 WARN），批次最多 128 条短事务（`BEGIN IMMEDIATE` + prepared INSERT + `COMMIT`，失败 rollback 并限频 ERROR）；写线程自己打开 SQLite 写连接（`busy_timeout=15000`），构造与 `enqueue` 不触碰 SQLite。`request_cleanup(config)` 投递单槽最新配置的清理命令；`flush(timeout)` 停收并等待队列排空/无在途批/无在途清理（同时通知在途清理中止），`stop()` 停线程/关库，`flush_and_stop(timeout)` 保留为组合入口（超时返回 false 并中止剩余队列）。
- **保留配置与配置帧**：`dztraderd.json` 的 `strategy_console` 段（`max_rows_per_strategy` 默认 5000 / `max_age_days` 默认 30 / `max_total_rows` 默认 100000 / `cleanup_interval_sec` 默认 3600，校验 >0、低于 60 钳为 60 后生效并持久化）由 `ShmManager` 构造期经 `apps/master/config.{h,cpp}` 的 `load_strategy_console_config` 加载：段缺失 → 记 INFO、默认值生效并原子写回四字段自愈（保留其它 section）；段存在但非法（缺字段/非整数/≤0）或 `cleanup_interval_sec` 需钳制/字段被归一 → 记 WARN（钳制时）、生效值写回自愈；整文件不可读/解析失败/根非 object → 记 WARN、使用默认值但**不写回**（避免覆盖损坏文件），自愈写回失败也只告警不阻塞启动。不引入 `flush_interval_ms`，SET/持久化只写规范四字段（额外字段被剥离）。`dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG`（无 `instance_id`，第一层处理）校验通过并持久化后更新内存生效值、按新 `cleanup_interval_sec` 重排清理定时器，回全量新值 `dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG`（含钳制后的值）；非法或持久化失败 → 旧值保留 + 日志 + `NOTIFY_UI` 错误 + 回全量旧值。启动初始化完成与 `QUERY_FULL_SNAPSHOT`（`report_full_snapshot`）各推一条 `RTN_STRATEGY_CONSOLE_CONFIG`。
- **清理维护任务**：io_context 上的低频 `strategy_cleanup_timer_` 按当前 `cleanup_interval_sec` 触发（新配置立即用于下一次触发；不是数据轮询、不在 io_context 线程执行 SQLite），只向写线程投递清理命令，由写线程在其 SQLite 连接上执行 `platform::cleanup_strategy_io`：按 `ts` 删超龄行 → 每策略超 `max_rows_per_strategy` 按 `id` 升序删最旧（`idx_strategy_io_sid_id`）→ 总量超 `max_total_rows` 按 `ts,id` 升序删最旧（`idx_strategy_io_ts`）；每批最多 256 行、每批一个短事务（`BEGIN IMMEDIATE`…`COMMIT/ROLLBACK`）、批间让出并检查中止；只删 `strategy_io` 表，不触碰其它/未来备份表。清理后先在维护阶段把 `busy_timeout` 临时降为 200ms（结束后恢复）；`freelist_count > 0` 且占比 ≥25% 时尽力 `VACUUM`（捕获 BUSY/LOCKED 不抛异常），随后执行 `PRAGMA wal_checkpoint(TRUNCATE)`（best-effort）；统计写入 `StrategyIoCleanupStats` 并记 INFO/ERROR。
- **降级与只读侧**：策略库不可用不阻塞主进程启动；dzweb 经 `query_strategy_io` 只读打开（`busy_timeout=200ms`）并在缺失/版本不符/损坏/等锁/查询失败时返回五码降级（不建库、不改名重建），见 [dzweb](dzweb.md)「策略控制台历史只读」。
- **dzweb 侧控制台**：控制台输入与回显、WS 实时输出订阅均由 dzweb 实现（见 [dzweb](dzweb.md)「策略控制台输入与回显（#1013）」「策略控制台实时输出订阅（#1012）」）。

## 设计原则

- **主进程集中编排**：拉起、监控、停止、重启全部由主进程统一决策；子进程不互相编排，进程存在性以配置为唯一真相源。
- **事件驱动、无轮询**：子进程退出由异步回调感知，通道唤醒由信号量驱动，运行期不做心跳探测。
- **状态变化即持久化**：运行中策略清单等关键状态在变化时落盘，主进程任意方式重启（含崩溃）后均可准确恢复。
- **清理先于恢复**：检测到异常立即清理现场（读者列表清空、关闭通道、代发通知），恢复（重启、重新接入）基于干净状态重建，不携带旧状态衔接。
- **异常自愈并记录告警**：子进程崩溃由重启策略自动恢复，非本进程原因的异常同时记录日志、上报告警，供排查而非静默或阻塞。
