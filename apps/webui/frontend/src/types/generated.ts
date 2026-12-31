// 由 scripts/gen-types.mjs 从 schema/domain-payloads.schema.json 生成 — 请勿手改
// 真源：docs/frame_contracts/*.md 与 libs/platform 头文件；改 schema 后重跑 npm run gen:types

// 进程状态（契约 process）
export type ProcessState = 'Starting' | 'Running' | 'Stopping' | 'Stopped' | 'Crashed'

// 进程操作结果事件（契约 process）
export type ProcessEvent = 'StartSucceeded' | 'StartFailed' | 'StopSucceeded' | 'StopFailed' | 'RemoveSucceeded' | 'RemoveFailed'

// 策略条目判别值（契约 process ProcessConfig）：category == "strategy" 是策略条目的唯一判据；非策略条目不出现该字段
export type StrategyCategory = 'strategy'

// 策略入口类型（契约 process ProcessConfig）：native = 原生二进制，python = .py 脚本
export type StrategyKind = 'native' | 'python'

// 子进程自动重启策略（契约 process ProcessConfig.restart / RestartPolicy）：三子字段缺一不可；restart.enabled 是自动重启开关，区别于策略条目的期望运行态 enabled
export interface ProcessRestartPolicy {
    /** 是否启用自动重启（enabled=false 时 max_attempts 忽略） */
    enabled: boolean
    /** 最大重启次数（>= 0） */
    max_attempts: number
    /** 重启退避间隔（秒，>= 0；实际退避 = backoff_sec × 连续崩溃次数，最小 1s） */
    backoff_sec: number
}

// 策略进程配置条目（契约 process ProcessConfig 全量角色 / 契约 rest §2.14）：category 恒为 "strategy" 且是策略条目的唯一判据；策略字段 work_dir/kind/enabled 为解析值；可选 python/config_path/readme_path/logs_dir；策略条目不写 display_name
export interface StrategyProcessConfig {
    /** 策略条目唯一判据，恒为 "strategy" */
    category: StrategyCategory
    /** 策略入口绝对路径（原生二进制或 .py） */
    exe: string
    /** 入口类型（全量载荷为解析值；缺省按 exe 扩展名推断） */
    kind: StrategyKind
    /** 策略工作目录（全量载荷为解析值；缺省为入口所在目录；config_path/readme_path/logs_dir 相对路径的基准） */
    work_dir: string
    /** 绑定的已注册行情源名 */
    md_source: string
    /** 期望运行态（全量载荷为解析值，缺省 false）；只由 Start/Stop 修改 */
    enabled: boolean
    /** 启动参数 */
    args: string[]
    /** 环境变量；全量角色 value 均为字符串 */
    env: Record<string, string>
    restart: ProcessRestartPolicy
    /** 仅 kind=python 可出现的显式解释器路径；缺省按 DZTRADER_PYTHON → master.python_executable → PATH 探测解析 */
    python?: string
    /** 可选显式配置路径；缺省即未登记（界面不展示对应入口） */
    config_path?: string
    /** 可选显式简介路径；缺省即未登记（界面不展示对应入口） */
    readme_path?: string
    /** 可选显式日志目录；缺省即未登记（界面不展示对应入口） */
    logs_dir?: string
}

// 非策略进程配置条目（契约 process ProcessConfig 全量角色）：args/env/restart 必须出现，display_name 可缺失；不得出现任何策略专用字段（category/exe/kind/work_dir/md_source/enabled/python/config_path/readme_path/logs_dir）
export interface NonStrategyProcessConfig {
    /** 启动参数 */
    args: string[]
    /** 环境变量；全量角色 value 均为字符串 */
    env: Record<string, string>
    restart: ProcessRestartPolicy
    /** 用户可读显示名；缺失时前端回退到进程名；空串=未设置 */
    display_name?: string
}

// process_config 载荷条目（契约 process ProcessConfig 全量角色）：按 category == "strategy" 判别为策略条目或非策略条目
export type ProcessConfig = StrategyProcessConfig | NonStrategyProcessConfig

// WS process_config 载荷（契约 webui-ws §2.1/§2.2 / 契约 process RTN_PROCESS_CONFIG）：key = 进程名（策略条目为策略 ID），value = ProcessConfig 全量角色；全量映射整体覆盖（覆盖天然含删除，条目消失=进程已移除）
export type ProcessConfigPayload = Record<string, ProcessConfig>

export interface ProcessStatusPayload {
    /** 进程名 */
    name: string
    state: ProcessState
    /** 进程 PID，未运行时为 0 */
    pid: number
    /** 用户可读显示名；缺省为空串 */
    display_name?: string
    /** 状态说明/失败原因；缺省为空串 */
    message?: string
    /** 是否处于退避等待自动重启期间（master 权威，契约 process RTN_PROCESS_STATUS / 契约 webui-ws §2.2）；缺省/false = 不在等待重启 */
    restart_pending?: boolean
    /** 操作结果事件；缺失或 null 均为自发状态变化（契约 webui-ws §2.2） */
    event?: ProcessEvent | null
}

export interface ProgressStatus {
    min: number
    /** max <= min（含 max==0）表示不确定进度 */
    max: number
    current: number
    /** 简短文本说明；空串/省略=无文本 */
    desc?: string
}

export interface LogConfigPayload {
    /** 当前生效级别，始终为规范全称（契约 log） */
    level: string
    /** 当前生效 flush 阈值，始终为规范全称 */
    flush_on: string
}

export interface AutoLoginSchedule {
    /** 登录时间 HH:MM（进程本地时间） */
    login_time: string
    /** 登出时间 HH:MM（进程本地时间） */
    logout_time: string
}

export interface AutoLoginPayload {
    /** 是否启用自动登录排程 */
    enabled: boolean
    /** 排程整体覆盖（契约 auto-login） */
    schedules: AutoLoginSchedule[]
}

// 折叠最近明细项（契约 notify-ui / ADR 0098 决策 6）：timestamp 为该次事件 Unix 秒级时间戳，message 为该次事件原始正文
export interface NotifyRecentEntry {
    /** 该次事件 Unix 秒级时间戳 */
    timestamp: number
    /** 该次事件原始正文 */
    message: string
}

export interface NotifyUiPayload {
    /** 通知来源（进程名或策略 ID） */
    source: string
    /** 通知级别 */
    level: string
    /** 通知正文 */
    message: string
    /** Unix 秒级时间戳 */
    timestamp: number
    /** 是否出常驻 toast（呈现面唯一判据；false 只进消息中心，不弹 toast） */
    popup: boolean
    /** 同一事件被去重折叠的次数；1 表示未折叠（dzweb 填，契约 notify-ui） */
    count?: number
    /** 账户 ID（可选，仅账户相关通知携带；参与 dzweb 折叠指纹，缺省表示与账户无关） */
    account_id?: string
    /** 折叠明细（可选）：最多 20 项、按发生时间升序（最旧在前、最新在末）；count > 1 时必须存在；由 dzweb 折叠漏斗填写（契约 notify-ui / ADR 0098 决策 6；#1312） */
    recent?: NotifyRecentEntry[]
}

export interface BrokerFrontend {
    /** 前置地址，非空（契约 md-config） */
    address: string
    /** 可选人类可读标签，可为空 */
    label: string
    /** 是否启用（注册到 CTP） */
    enabled: boolean
}

export interface BrokerEntry {
    /** 经纪商不可变 key */
    name: string
    /** 经纪公司代码 */
    broker_id: string
    /** 账户 ID（柜台真实账户号，登录行情会话用）。纯配置字段：不参与任何唯一性判定（行情不按账户路由，md 的业务键仍是 name），命名与 td 侧统一（ADR 0056） */
    account_id: string
    /** 登录密码（生产/RTN 脱敏为 ****） */
    password: string
    /** 产品信息 */
    product_info: string
    /** 前置地址列表 */
    frontends: BrokerFrontend[]
}

export interface MdConfigPayload {
    /** 经纪商列表（RTN 全量） */
    brokers: BrokerEntry[]
    /** 当前选中经纪商名，空或指向存在的经纪商 */
    current_broker_name: string
    /** 每批订阅数量 */
    subscribe_batch_size?: number
    /** 批间延迟（毫秒） */
    subscribe_batch_delay_ms?: number
    /** 补订检查间隔（毫秒） */
    sub_check_interval_ms?: number
    /** 补订最大重试 */
    sub_max_retry?: number
}

export interface MdRtnConfigPayload {
    /** 行情源进程名 */
    source: string
    /** 脱敏行情配置 */
    config: MdConfigPayload
}

export interface PreloadPoint {
    /** 预加载页数，范围 [0,8] */
    pages: number
    /** 预加载字节数，范围 [0,2^40] */
    bytes: number
}

export interface ShmConfigView {
    /** 页大小（MB），启动后不可变 */
    page_size_mb: number
    /** 预加载点，key=HH:MM */
    preload_points: Record<string, PreloadPoint>
    /** 周期检查间隔（分钟），0=不检查 */
    check_interval_min: number
    /** 周期检查预加载页数 */
    check_pages: number
    /** 周期检查预加载字节数 */
    check_bytes: number
}

export interface LogLine {
    /** 行号 */
    n: number
    /** 时间戳 */
    ts: string
    /** 日志级别 */
    level: string
    /** logger 名 */
    logger: string
    /** 函数名 */
    func: string
    /** 源文件名 */
    file: string
    /** 源文件行号 */
    line: number
    /** 进程 ID */
    pid: string
    /** 线程 ID */
    tid: string
    /** 日志消息 */
    msg: string
    /** 原始行 */
    raw: string
    /** 是否已结构化解析 */
    parsed: boolean
}

export interface MdRtnStatusPayload {
    /** 行情源进程名 */
    source: string
    /** 网关状态（结构随接口类型） */
    status: Record<string, unknown>
}

export interface SysmonSamplingMeta {
    /** 当前计量间隔（毫秒） */
    measure_interval_ms: number
    /** 最近一次计量成功的 Unix 毫秒时间；0=尚无样本 */
    last_sample_unix_ms: number
    /** 累计错过的计量 tick 数（缺口标记） */
    missed_ticks: number
}

export interface SysmonPlatformInfo {
    /** 平台家族：windows / linux */
    family: string
    /** 真实 OS 版本 */
    version: string
    /** Linux 内核 release；Windows 为 NT 版本号 */
    kernel: string
    /** 架构标识 */
    arch: string
    /** Windows build 号（区分 Win10/Win11）；Linux 为 0 */
    build: number
}

export interface SysmonSystemInfo {
    /** 主机名 */
    hostname: string
    /** CPU 型号；取不到时为空串 */
    cpu_model: string
    /** 逻辑核数 */
    logical_cores: number
    /** 启动时间（Unix 秒） */
    boot_time_unix_sec: number
    /** 运行时长（秒） */
    uptime_sec: number
}

export interface SysmonCpuTotal {
    /** 总使用率 [0,1]；null=首次采样/计数器不可用（不得用 0 冒充） */
    usage_ratio: number | null
}

export interface SysmonCpuCore {
    /** 核 index */
    index: number
    /** 单核使用率 [0,1]；null=不可用 */
    usage_ratio: number | null
    /** 是否处于持续饱和状态 */
    saturated: boolean
}

export interface SysmonCoreFrequency {
    /** OS CPU 编号（不保证连续，与 cpu.cores[].index 同源） */
    index: number
    /** 当前频率（MHz，> 0） */
    mhz: number
}

export interface SysmonLoadAverage {
    one: number | null
    five: number | null
    fifteen: number | null
    /** 口径：load_average（Linux）/ processor_queue（Windows 代理量） */
    semantic: string
}

export interface SysmonCpuInfo {
    total: SysmonCpuTotal
    /** 每核使用率（不可用时为空数组） */
    cores: SysmonCpuCore[]
    /** 每核当前频率；null=本平台不提供/不可用（不可用时区块整块不渲染） */
    core_frequencies: SysmonCoreFrequency[] | null
    /** 持续饱和的核 index 集合 */
    saturated_cores: number[]
    /** 系统负载；null=不提供/不可用（Windows 为处理器队列长度代理量，语义不同） */
    load_average: SysmonLoadAverage | null
    context_switches_per_sec: number | null
    interrupts_per_sec: number | null
}

export interface SysmonMemoryInfo {
    total_bytes: number
    available_bytes: number
    /** 唯一口径：total_bytes - available_bytes */
    used_bytes: number
    used_ratio: number | null
    /** 可回收文件页缓存（Linux Cached+SReclaimable / Windows SystemCache）；null = 本平台不提供/本帧未读到 */
    cached_bytes?: number | null
    /** 内核文件系统元数据缓存（Linux Buffers）；仅 Linux；Windows 恒 null */
    buffers_bytes?: number | null
}

export interface SysmonSwapInfo {
    /** 0 = 本机无交换分区 */
    total_bytes: number
    used_bytes: number
    used_ratio: number | null
}

export interface SysmonVolumeInfo {
    /** 规范化挂载点（Linux 挂载目录；Windows 盘符根） */
    mount: string
    /** 容量是否可读；false 时三个容量字段必须为 null（不得用 0 冒充） */
    available: boolean
    /** available=false 时为 null */
    total_bytes: number | null
    /** available=false 时为 null */
    used_bytes: number | null
    /** available=false 或 total=0 时为 null */
    used_ratio: number | null
    /** 不可用原因；available=true 时省略 */
    reason?: string
}

export interface SysmonDiskIoInfo {
    /** 物理盘标识（Linux 为 sda/nvme0n1 等内核设备名；Windows 为 PhysicalDrive0 等物理盘号） */
    device: string
    /** 读吞吐（字节/秒）；首次采样/计数器重置/本帧未读到时为 null（不得用 0 冒充） */
    read_bytes_per_sec: number | null
    /** 写吞吐（字节/秒）；首次采样/计数器重置/本帧未读到时为 null（不得用 0 冒充） */
    write_bytes_per_sec: number | null
    /** 读 IOPS（每秒读请求数）；首次采样/计数器重置/本帧未读到时为 null（不得用 0 冒充） */
    read_iops: number | null
    /** 写 IOPS（每秒写请求数）；首次采样/计数器重置/本帧未读到时为 null（不得用 0 冒充） */
    write_iops: number | null
    /** 平均每请求延迟（毫秒）；首次采样/计数器重置/本帧未读到时为 null（不得用 0 冒充） */
    latency_ms: number | null
    /** 采样时刻在途请求数（瞬时 gauge，不是累计计数器）；计数器不可用时为 null（不得用 0 冒充） */
    queue_depth: number | null
    /** 设备利用率（[0,1] 比率）；计数器不可用时为 null（不得用 0 冒充） */
    utilization: number | null
}

// 每网卡累计收发与速率（契约 sysmon §2.4 network[]）。八个 *_total 为累计计数器、必填非负整数（累计量没有不可用语义）；六个 *_per_sec 为速率，首次采样/本帧新出现/计数器重置时为 null（不得用 0 冒充）。hide_virtual=true 时发送方已过滤 is_virtual 条目。
export interface SysmonNetworkInfo {
    /** 网卡名（Linux 内核接口名；Windows 适配器别名 Alias）；单帧内唯一 */
    interface: string
    /** 累计接收字节数 */
    rx_bytes_total: number
    /** 累计发送字节数 */
    tx_bytes_total: number
    /** 累计接收包数（含单播与组播/广播） */
    rx_packets_total: number
    /** 累计发送包数（含单播与组播/广播） */
    tx_packets_total: number
    /** 累计接收错误数 */
    rx_errors_total: number
    /** 累计发送错误数 */
    tx_errors_total: number
    /** 累计接收丢弃数 */
    rx_drops_total: number
    /** 累计发送丢弃数 */
    tx_drops_total: number
    /** 接收吞吐（字节/秒）；首次采样/本帧新出现/计数器重置时为 null（不得用 0 冒充） */
    rx_bytes_per_sec: number | null
    /** 发送吞吐（字节/秒）；首次采样/本帧新出现/计数器重置时为 null（不得用 0 冒充） */
    tx_bytes_per_sec: number | null
    /** 接收错误速率（个/秒）；不可用时为 null（不得用 0 冒充） */
    rx_errors_per_sec: number | null
    /** 发送错误速率（个/秒）；不可用时为 null（不得用 0 冒充） */
    tx_errors_per_sec: number | null
    /** 接收丢弃速率（个/秒）；不可用时为 null（不得用 0 冒充） */
    rx_drops_per_sec: number | null
    /** 发送丢弃速率（个/秒）；不可用时为 null（不得用 0 冒充） */
    tx_drops_per_sec: number | null
    /** 是否虚拟网卡（不由硬件设备支撑）；hide_virtual=true 时发送方不输出 true 的条目 */
    is_virtual: boolean
}

export interface SysmonShmDirInfo {
    path: string
    total_bytes: number
    page_files: number
    oldest_file_age_sec: number | null
}

export interface SysmonTemperatureInfo {
    /** 传感器稳定标识（Linux hwmon：<name>#<hwmonN>:<label>，无 label 时用 tempN）；也是历史库维度键，值不因新增 chip/label 而改变 */
    sensor: string
    /** 芯片名（hwmon name，如 coretemp / amdgpu / acpitz）；additive 字段，旧版本发送方缺失时消费方从 sensor 回退解析 */
    chip?: string
    /** 通道标签（tempN_label）；additive 字段。缺失合法（旧版本发送方）；空串表示该通道没有标签（合法事实，不是不可用） */
    label?: string
    /** 摄氏温度（瞬时 gauge，不是累计计数器） */
    celsius: number
}

// 单台 NTP 服务器的探测明细（契约 sysmon §2.9 servers[]）。ok=true 时四项测量非 null 且 error=null；ok=false 时四项测量必须为 null、error 取 timeout / kod_rate / kod_deny / bad_echo / unreachable（失败样本不产出任何测量值）。
export interface SysmonClockServerInfo {
    /** 服务器标识（配置 clock.servers 中的一项；帧内唯一） */
    host: string
    /** 该台是否返回可用样本 */
    ok: boolean
    /** 该台有符号偏差（毫秒，正=本地快）；ok=false 时为 null */
    offset_ms: number | null
    /** 该台误差上界（毫秒）；ok=false 时为 null */
    bound_ms: number | null
    /** 该台往返时延（毫秒，>= 0）；ok=false 时为 null */
    rtt_ms: number | null
    /** 参考源 stratum（[1,15]）；ok=false 时为 null */
    stratum: number | null
    /** ok=false 时的失败原因；ok=true 时为 null */
    error: string | null
}

// 检测到的时间同步服务（契约 sysmon §2.9 daemons[]）：名称 + 是否运行。空数组=未检测到运行中的服务，不是能力不可用。
export interface SysmonClockDaemonInfo {
    /** 服务名（帧内唯一） */
    name: string
    /** 是否正在运行 */
    running: boolean
}

// 时钟偏差域（契约 sysmon §2.9）：只保留最近一轮探测的聚合值 + 每台明细 + 同步服务检测。offset_ms/bound_ms/source_stratum 同生共死（有偏差就必有界）；source 为空串当且仅当三者全 null。null 整个域仅表示该域被配置关闭。
export interface SysmonClockInfo {
    /** 聚合有符号偏差（毫秒，正=本地快）；null=尚未探测或本轮无可用参考源（不得用 0 冒充） */
    offset_ms: number | null
    /** 聚合误差上界（毫秒）= ½·RTT + 服务端离散度（root dispersion）；与 offset_ms 同生共死 */
    bound_ms: number | null
    /** 聚合值采用的服务器标识（与 servers[].host 同值）；未探测成功时为空串 */
    source: string
    /** 参考源 stratum（[1,15]）；未探测成功时为 null */
    source_stratum: number | null
    /** 最近一轮探测的完成时刻（Unix 毫秒）；0=尚未探测（前端据此显示「尚未探测」而不是「不可用」） */
    last_probe_unix_ms: number
    /** 最近一轮每台服务器明细（空数组=尚未探测） */
    servers: SysmonClockServerInfo[]
    /** 检测到的同步服务（空数组=未检测到运行中的服务，不是能力不可用） */
    daemons: SysmonClockDaemonInfo[]
    /** 检测到 >=2 种不同同步服务同时运行 */
    daemon_conflict: boolean
    /** 内核/服务层「是否已同步」的辅助判据；null=读不到（不猜成 false） */
    kernel_synced: boolean | null
}

export interface SysmonAvailabilityEntry {
    available: boolean
    /** 不可用原因；available=true 时省略 */
    reason?: string
}

export interface SysmonAvailability {
    /** 人类可读平台描述（Windows 含 build 号） */
    platform_description: string
    /** 按指标可用性映射 */
    metrics: Record<string, SysmonAvailabilityEntry>
    /** 跨平台语义提示 */
    semantic_hints: Record<string, string>
}

export interface SysmonSnapshotPayload {
    /** 发送方进程名（固定 dzsysmon；无 instance_id 帧来源显式携带，general §5） */
    source: string
    /** 快照生成时刻（Unix 毫秒） */
    timestamp: number
    sampling: SysmonSamplingMeta
    platform: SysmonPlatformInfo
    system: SysmonSystemInfo
    cpu: SysmonCpuInfo
    /** 温度传感器读数；null=本平台不提供/无传感器/不可用（不可用时区块整块不渲染） */
    temperature: SysmonTemperatureInfo[] | null
    memory: SysmonMemoryInfo | null
    swap: SysmonSwapInfo | null
    volumes: SysmonVolumeInfo[] | null
    disk_io: SysmonDiskIoInfo[] | null
    network: SysmonNetworkInfo[] | null
    shm_dir: SysmonShmDirInfo | null
    /** 时钟偏差与同步服务检测（契约 sysmon §2.9）；null=该域被配置关闭（尚未探测是域内空态，不是 null） */
    clock: SysmonClockInfo | null
    availability: SysmonAvailability
}

export interface SysmonSamplingConfigPayload {
    /** 计量间隔 [100,60000] */
    measure_interval_ms: number
    /** 记录间隔 [1,86400] */
    record_interval_sec: number
    /** 记录相位偏移 [0,86400] */
    phase_offset_sec: number
    /** 启用的指标大类 */
    groups: Record<string, boolean>
}

export interface SysmonDiskConfigPayload {
    /** 设备范围（空=全部物理盘） */
    devices: string[]
}

export interface SysmonNetworkConfigPayload {
    /** 是否隐藏虚拟网卡 */
    hide_virtual: boolean
}

export interface SysmonHistoryConfigPayload {
    enabled: boolean
    raw_retention_hours: number
    max_retention_days: number
    /** 总量上限；0=不限制 */
    max_bytes: number
}

export interface SysmonRealtimeConfigPayload {
    /** 推送间隔 [1,3600] */
    push_interval_sec: number
}

export interface SysmonThresholdsConfigPayload {
    cpu_sustain_used_pct: number
    cpu_sustain_samples: number
    memory_used_pct: number
    swap_used_pct: number
    volume_free_pct: number
    log_repeat_sec: number
}

// 时钟偏差监控域配置（契约 sysmon §3.1 `clock` 段；#296）。域开关 = enabled 与 sampling.groups.clock 同时为 true（关闭取或）；三个时间阈值住本段，不在 thresholds 段。
export interface SysmonClockConfigPayload {
    /** 时钟监控域总开关（与 sampling.groups.clock 关闭取或） */
    enabled: boolean
    /** 探测服务器列表（非空数组，元素非空） */
    servers: string[]
    /** 每天定时探测时刻 HH:MM（空数组 = 关闭定时探测） */
    probe_times: string[]
    /** 单台服务器探测超时 [100,10000] */
    probe_timeout_ms: number
    /** 手动查询最小间隔 [0,3600]；0=不限流 */
    manual_min_interval_sec: number
    /** 偏差 warning 档阈值 [1,60000]，且 < offset_error_ms */
    offset_warn_ms: number
    /** 偏差 error 档阈值 (>offset_warn_ms, 600000] */
    offset_error_ms: number
    /** 误差界质量判据 [1,60000]；独立于偏差判定 */
    bound_alarm_ms: number
}

export interface SysmonConfigPayload {
    sampling: SysmonSamplingConfigPayload
    disk: SysmonDiskConfigPayload
    network: SysmonNetworkConfigPayload
    history: SysmonHistoryConfigPayload
    realtime: SysmonRealtimeConfigPayload
    thresholds: SysmonThresholdsConfigPayload
    clock: SysmonClockConfigPayload
}

// 交易方向（契约 rest §2.9.3，值 = 帧枚举的 PascalCase 名）
export type TdDirection = 'Long' | 'Short' | 'Net' | 'Unknown'

// 开平仓（契约 rest §2.9.3）
export type TdPositionEffect = 'Auto' | 'Open' | 'Close' | 'CloseToday' | 'CloseYesterday' | 'Unknown'

// 价格类型（契约 rest §2.9.3）
export type TdPriceType = 'Limit' | 'Market' | 'Stop' | 'Fak' | 'Fok' | 'Rfq' | 'Unknown'

// 委托状态（契约 rest §2.9.3）
export type TdOrderStatus = 'Submitting' | 'NotTraded' | 'PartTraded' | 'AllTraded' | 'Cancelled' | 'Rejected' | 'PartTradedCancelled' | 'Unknown'

// 交易库读端点降级原因（契约 rest §2.9.8）
export type TdDegradedReason = 'not_found' | 'schema_mismatch' | 'open_failed' | 'busy' | 'query_failed'

// 行情库不可用原因（契约 rest §2.9.8 的 market_reason；只降精度、不降列表可用性）。与 TdDegradedReason 是两套语义，不复用
export type TdMarketReason = 'not_found' | 'schema_mismatch' | 'open_failed' | 'busy'

// 委托行（契约 rest §2.9.3；WS td_order_report 与 REST items 同一 schema）
export interface TdOrderRow {
    /** 账户 ID */
    account_id: string
    /** 交易日 YYYYMMDD（= 信封 trading_day） */
    date: string
    /** 平台委托单 ID（全局唯一，业务键） */
    order_id: number
    /** 策略 ID；非策略单为保留值 /external、/manual、/sync */
    strategy_id: string
    /** 合约代码 */
    instrument_id: string
    /** 交易所 ID */
    exchange_id: string
    direction: TdDirection
    position_effect: TdPositionEffect
    price_type: TdPriceType
    status: TdOrderStatus
    /** 委托价（double 全精度；市价单为 0） */
    price: number
    /** 委托数量 */
    volume: number
    /** 已成交数量 */
    volume_traded: number
    /** 委托备注；无则空串 */
    remark: string
    /** 报单时间：距午夜秒数 0–86399（真实时钟，前端格式化为 HH:MM:SS，不做时区转换） */
    time: number
    /** 成交均价（Σ价×量/Σ量）；无成交（volume_traded=0）时为 null */
    avg_price: number | null
    /** 委托价显示小数位（契约 rest §2.9.6） */
    price_decimals: number
    /** 成交均价显示小数位（契约 rest §2.9.6） */
    avg_price_decimals: number
    /** 不透明版本号：合并用，不显示、不参与业务（契约 rest §2.9.6） */
    seq: number
    /** 排序键：字符串降序 = 列表顺序（契约 rest §2.9.6） */
    sort_key: string
}

// 成交行（契约 rest §2.9.3；WS td_trade_report 与 REST items 同一 schema；业务键 = account_id|date|exchange_id|trade_id）
export interface TdTradeRow {
    /** 账户 ID */
    account_id: string
    /** 交易日 YYYYMMDD */
    date: string
    /** 交易所成交 ID（仅交易所内唯一） */
    trade_id: string
    /** 关联委托单 ID */
    order_id: number
    /** 策略 ID；保留值语义同委托行 */
    strategy_id: string
    /** 合约代码 */
    instrument_id: string
    /** 交易所 ID（与 trade_id 组合唯一） */
    exchange_id: string
    direction: TdDirection
    position_effect: TdPositionEffect
    /** 成交价（double 全精度） */
    price: number
    /** 成交量 */
    volume: number
    /** 成交时间：距午夜秒数 0–86399 */
    time: number
    /** 成交价显示小数位（契约 rest §2.9.6） */
    price_decimals: number
    /** 不透明版本号（契约 rest §2.9.6） */
    seq: number
    /** 排序键：字符串降序 = 列表顺序（契约 rest §2.9.6） */
    sort_key: string
}

// GET /api/td/orders 可用响应信封（契约 rest §2.9.2）
export interface TdOrderListResponse {
    /** true = 交易库可读 */
    available: boolean
    /** 可选；只在行情库不可用时出现，price_decimals 走兜底（契约 rest §2.9.8） */
    market_reason?: TdMarketReason
    /** 当前交易日 YYYYMMDD；无在线账户时 null */
    trading_day: string | null
    /** 在线（Ready）账户集合；顺序不承诺 */
    online_accounts: string[]
    /** 委托行；空数组 = 无数据（不是错误） */
    items: TdOrderRow[]
    /** 下一页游标；null = 没有更多 */
    next_cursor: string | null
}

// GET /api/td/orders 降级响应（200 + available=false，契约 rest §2.9.8）
export interface TdOrderDegradedResponse {
    /** false = 降级（响应只有 available 与 reason） */
    available: boolean
    reason: TdDegradedReason
}

// GET /api/td/trades 可用响应信封（契约 rest §2.9.2，与委托列表同形）
export interface TdTradeListResponse {
    /** true = 交易库可读 */
    available: boolean
    /** 可选；只在行情库不可用时出现，price_decimals 走兜底（契约 rest §2.9.8） */
    market_reason?: TdMarketReason
    /** 当前交易日 YYYYMMDD；无在线账户时 null */
    trading_day: string | null
    /** 在线（Ready）账户集合；顺序不承诺 */
    online_accounts: string[]
    /** 成交行；空数组 = 无数据（不是错误） */
    items: TdTradeRow[]
    /** 下一页游标；null = 没有更多 */
    next_cursor: string | null
}

// GET /api/td/trades 降级响应（200 + available=false，契约 rest §2.9.8）
export interface TdTradeDegradedResponse {
    /** false = 降级（响应只有 available 与 reason） */
    available: boolean
    reason: TdDegradedReason
}

// 转账流水行（#933，契约 rest §2.9.20；GET /api/td/transfers 的 items 元素；业务键 = account_id|date|serial_key，serial_key 不对外返回）
export interface TdTransferSerialRow {
    /** 账户 ID */
    account_id: string
    /** 交易日 YYYYMMDD */
    date: string
    /** 转账时间：距午夜秒数 0–86399；缺失/非法为 -1（前端显示 —） */
    time: number
    /** 方向：in=入金，out=出金，其余为 unknown（未知值前端显示「未知」） */
    direction: string
    /** 转账金额（double 全精度） */
    amount: number
    /** 状态：valid=有效，reversed=已冲正，unconfirmed=未确认，其余为 unknown（未知值前端显示「未知」） */
    status: string
    /** CTP TransferSerialField 原始扩展字段（27 键，含 bank_account/plate_serial/bank_serial/future_serial/error_msg 等；服务端已剔除任何密码键；非法 JSON/非对象时为空对象） */
    ext: Record<string, unknown>
}

// GET /api/td/transfers 可用响应信封（#933，契约 rest §2.9.20；与委托/成交同形，不读行情库故无 market_reason）
export interface TdTransferListResponse {
    /** true = 交易库可读 */
    available: boolean
    /** 当前交易日 YYYYMMDD；无在线账户时 null */
    trading_day: string | null
    /** 在线（Ready）账户集合；顺序不承诺 */
    online_accounts: string[]
    /** 转账流水行；空数组 = 无数据（不是错误） */
    items: TdTransferSerialRow[]
    /** 下一页游标；null = 没有更多 */
    next_cursor: string | null
}

// GET /api/td/transfers 降级响应（200 + available=false，契约 rest §2.9.20/§2.9.8；只有 available 与 reason）
export interface TdTransferDegradedResponse {
    /** false = 降级（响应只有 available 与 reason） */
    available: boolean
    reason: TdDegradedReason
}

// 持仓行（契约 rest §2.9.4；WS td_position_info 与 REST items 同一 schema；业务键 = account_id|instrument_id|direction；**没有 sort_key**，列表顺序 = 服务端 (account_id, instrument_id, direction) 升序）
export interface TdPositionRow {
    /** 账户 ID */
    account_id: string
    /** 该账户锚点日 YYYYMMDD（不是全局当前交易日；可能早于信封 trading_day） */
    date: string
    /** 合约代码 */
    instrument_id: string
    /** 交易所 ID */
    exchange_id: string
    direction: TdDirection
    /** 总持仓（含今仓与昨仓） */
    volume: number
    /** 冻结量 */
    frozen_volume: number
    /** 今仓 */
    today_volume: number
    /** 昨仓 */
    yd_volume: number
    /** 持仓均价（逐日盯市成本价；double 全精度） */
    price: number
    /** 开仓均价（实际未平仓开仓成本；double 全精度）；OpenCost 不可用或合约乘数缺失时为 0（未知，不伪造） */
    open_price: number
    /** 持仓均价与开仓均价共用的显示小数位（契约 rest §2.9.6） */
    price_decimals: number
    /** 不透明版本号：合并用，不显示、不参与业务（契约 rest §2.9.6） */
    seq: number
}

// GET /api/td/positions 可用响应信封（契约 rest §2.9.2，与委托/成交同形；items 覆盖**仪表盘账户范围**——账户注册表 ∪ 各网关配置镜像 ∩ 已注册交易网关进程，含未登录 / 网关进程未运行的账户；#792 / ADR 0079 Amend。委托/成交仍只覆盖在线（Ready）账户）
export interface TdPositionListResponse {
    /** true = 交易库可读 */
    available: boolean
    /** 可选；只在行情库不可用时出现，price_decimals 走兜底（契约 rest §2.9.8） */
    market_reason?: TdMarketReason
    /** 当前交易日 YYYYMMDD；无在线账户时 null（持仓行自身的 date 是各账户锚点日，两者不同） */
    trading_day: string | null
    /** 在线（Ready）账户集合；顺序不承诺（#792 起 items 的账户范围是仪表盘账户范围，不是该集合，见契约 rest §2.9.1 / webui-ws §5 第 11 条） */
    online_accounts: string[]
    /** 持仓行（volume=0 的行不返回，契约 rest §2.9.1 空语义）；空数组 = 无数据（不是错误） */
    items: TdPositionRow[]
    /** 下一页游标；null = 没有更多 */
    next_cursor: string | null
}

// GET /api/td/positions 降级响应（200 + available=false，契约 rest §2.9.8）
export interface TdPositionDegradedResponse {
    /** false = 降级（响应只有 available 与 reason） */
    available: boolean
    reason: TdDegradedReason
}

// 资金行（契约 rest §2.9.4；WS td_trading_account 与 REST items 同一 schema，WS 行 has_data 恒 true；业务键 = account_id；date = 该账户锚点日）
export interface TdTradingAccountRow {
    /** 账户 ID（业务键，契约 rest §2.9.6） */
    account_id: string
    /** 该账户锚点日 YYYYMMDD（不是全局当前交易日；无资金记录时 null） */
    date: string | null
    /** false = 该账户无资金记录（离线且从未查询成功等）；此时 date/seq 与全部资金字段为 null，前端显示占位而不是 0 */
    has_data: boolean
    /** 权益 */
    balance: number | null
    /** 可用资金 */
    available: number | null
    /** 冻结资金 */
    frozen: number | null
    /** 手续费 */
    commission: number | null
    /** 保证金占用 */
    margin: number | null
    /** 可取资金 */
    withdraw_quota: number | null
    /** 入金金额 */
    deposit: number | null
    /** 出金金额 */
    withdraw: number | null
    /** 不透明版本号：合并用，不显示、不参与业务（契约 rest §2.9.6）；无记录时 null */
    seq: number | null
}

// GET /api/td/trading_accounts 可用响应信封（契约 rest §2.9.2，与持仓同形；**不分页**——next_cursor 恒 null、limit/cursor 被忽略；items 覆盖**仪表盘账户范围**，含未登录 / 网关进程未运行的账户，无记录账户返回 has_data:false 占位行；#792 / ADR 0079 Amend）
export interface TdTradingAccountListResponse {
    /** true = 交易库可读 */
    available: boolean
    /** 当前交易日 YYYYMMDD；无在线账户时 null（资金行自身的 date 是各账户锚点日，两者不同） */
    trading_day: string | null
    /** 在线（Ready）账户集合；顺序不承诺。#792 起资金行集合是仪表盘账户范围（不是该集合；在线/离线的展示判据走状态镜像，见契约 rest §2.9.1 / webui-ws §5 第 11 条） */
    online_accounts: string[]
    /** 资金行：仪表盘账户范围每个账户一行（含未登录 / 网关进程未运行的账户与无资金记录账户），按 account_id 升序；空数组 = 范围内无账户（不是错误）。#792 / ADR 0079 Amend */
    items: TdTradingAccountRow[]
    /** 不分页，恒为 null（契约 rest §2.9.2） */
    next_cursor: string | null
}

// GET /api/td/trading_accounts 降级响应（200 + available=false，契约 rest §2.9.8）
export interface TdTradingAccountDegradedResponse {
    /** false = 降级（响应只有 available 与 reason） */
    available: boolean
    reason: TdDegradedReason
}

// 建连补发载荷（契约 webui-ws §2.5 td_recent）；无事件时仍发送空数组
export interface TdRecentPayload {
    /** 各在线账户补发环内容，按入环先后从旧到新；不同账户之间顺序不承诺 */
    events: TdRecentEvent[]
}

// 补发事件（type ∈ td_order_report | td_trade_report | td_position_info | td_trading_account）
export interface TdRecentEvent {
    /** 四类交易事件名之一（前端按 type 分发到对应合并逻辑） */
    type: string
    /** 行对象，schema 由 type 对应的契约 rest §2.9.3/§2.9.4 定义 */
    data: unknown
}

// 统计计数器降级原因（契约 rest §2.9.5；与列表的库失败降级 §2.9.8 分开）
export type TdStatsDegradedReason = 'not_ready'

// 统计计数器 4 值（契约 rest §2.9.5；口径 = 当前交易日 + 全部在线账户）
export interface TdStatsValues {
    /** 当前交易日全部委托笔数（含撤单、废单） */
    total_orders: number
    /** 上述委托的 volume 之和 */
    total_volume: number
    /** status ∈ {Submitting, NotTraded, PartTraded} 的委托笔数 */
    unfilled_orders: number
    /** 上述委托的 (volume − volume_traded) 之和 */
    unfilled_volume: number
}

// GET /api/td/stats 可用响应（契约 rest §2.9.5；不是列表，无 items/next_cursor）
export interface TdStatsAvailable {
    /** true = 统计计数器已就绪 */
    available: boolean
    /** 当前交易日 YYYYMMDD；无在线账户时 null */
    trading_day: string | null
    /** 在线（Ready）账户集合；顺序不承诺 */
    online_accounts: string[]
    stats: TdStatsValues
}

// GET /api/td/stats 降级响应（200 + available=false，契约 rest §2.9.5：计数器未就绪）
export interface TdStatsDegraded {
    /** false = 计数器未就绪（响应只有 available 与 reason） */
    available: boolean
    reason: TdStatsDegradedReason
}

// 合规计数器 5 值（契约 rest §2.9.14；口径 = 当前交易日 + 在线账户，按柜台报文数计，一个 leg 算一笔）
export interface TdRiskStatsCounters {
    /** 报单笔数（按柜台报文数计；与 /api/td/stats 的父单口径 total_orders 并存且必然不同） */
    order_count: number
    /** 撤单笔数（按实际发出的撤单报文计） */
    cancel_count: number
    /** 重复开仓单笔数（四元组全等判定；同一父单拆出的 leg 之间不算重复） */
    duplicate_open_count: number
    /** 重复平仓单笔数（平今/平昨归入平仓类） */
    duplicate_close_count: number
    /** 重复撤单笔数（同一父单一次撤单拆 N leg 只计一次） */
    duplicate_cancel_count: number
}

// GET /api/td/risk/stats 的 accounts[] 条目（契约 rest §2.9.14）：只含当日已有状态帧的在线账户——从未收到状态帧或老网关无 ext.compliance 的账户不出现（不用 0 冒充数据）
export interface TdRiskStatsAccount {
    /** 交易账户 ID（柜台真实投资者代码） */
    account_id: string
    /** 报单笔数（按柜台报文数计） */
    order_count: number
    /** 撤单笔数（按实际发出的撤单报文计） */
    cancel_count: number
    /** 重复开仓单笔数 */
    duplicate_open_count: number
    /** 重复平仓单笔数 */
    duplicate_close_count: number
    /** 重复撤单笔数 */
    duplicate_cancel_count: number
}

// GET /api/td/risk/stats 可用响应（契约 rest §2.9.14；不是列表，无 items/next_cursor）
export interface TdRiskStatsAvailable {
    /** true = 合规计数器已就绪 */
    available: boolean
    /** 当前交易日 YYYYMMDD；无在线账户时 null */
    trading_day: string | null
    /** 在线（Ready）账户集合（account_id 升序；accounts 顺序与之一致） */
    online_accounts: string[]
    /** 当日已有合规计数上报的在线账户；为空 = 无数据（不是 0） */
    accounts: TdRiskStatsAccount[]
    /** accounts 上五个计数的求和（全在线账户口径） */
    totals: TdRiskStatsCounters
}

// GET /api/td/risk/stats 降级响应（200 + available=false，契约 rest §2.9.14：计数器未就绪；reason 与 §2.9.5 同义）
export interface TdRiskStatsDegraded {
    /** false = 合规计数器未就绪（响应只有 available 与 reason） */
    available: boolean
    reason: TdStatsDegradedReason
}

// CTP 前置地址（契约 td-config §2.3 Frontend）：连接时至少一个 enabled 且地址非空，否则拒连
export interface TdCtpFrontend {
    /** 前置地址，非空，如 tcp://180.168.146.187:10131 */
    address: string
    /** 可选人类可读标签，可为空 */
    label?: string
    /** 是否启用，默认 true；多个启用前置同时注册，由接口库自动故障切换 */
    enabled?: boolean
}

// AUTO 开平顺序表的元素（ADR 0069 决策 1）：只允许开仓 / 平今 / 平昨三种
export type TdAutoSequenceElement = 'Open' | 'CloseToday' | 'CloseYesterday'

// 三层交易规则的一层（契约 td-config §2.3.1 / ADR 0068）：字段缺失 = 未配置（继承上层）；回报中未配置字段不出现
export interface TdTradingRulesLayer {
    /** AUTO 开平顺序表（整表替换）；未配置 = 继承上层，三层都未配置取出厂默认「平昨、平今、开仓」 */
    auto_sequence?: TdAutoSequenceElement[]
    /** 单笔手数上限，0 = 不检查；未配置 = 继承上层 */
    max_order_volume?: number
    /** 单笔金额上限（volume × price × volume_multiple），0 = 不检查；可超 int32（IF 100 手 × 4000 点 × 300 = 1.2 亿） */
    max_order_value?: number
}

// CTP 账户级 ext（契约 td-config §2.3）。回报中 password 恒为 "****"；请求中缺失/空串/"****" 表示保留旧值（字段级 merge）。CTP 的 UserID 与 InvestorID 都取通用层 account_id（ADR 0056），没有独立字段
export interface TdCtpAccountExt {
    /** 经纪公司代码 */
    broker_id: string
    /** 登录密码；回报脱敏为 ****，请求中缺失/空串/**** 表示保留旧值 */
    password: string
    /** 产品信息，可空 */
    product_info?: string
    /** 前置地址列表，默认空数组；提供则整体替换 */
    frontends?: TdCtpFrontend[]
    /** CTP 认证码，可空 */
    auth_code?: string
    /** CTP AppID，可空 */
    app_id?: string
    /** 流文件目录；空 = 由网关自动构造 */
    flow_dir?: string
}

// CTP 进程级 ext（契约 td-config §2.3，SetExt 补丁目标；缺失字段保留旧值）
export interface TdCtpProcessExt {
    /** 全局层交易规则（契约 td-config §2.3.1）；未配置时不出现 */
    rules?: TdTradingRulesLayer
}

// 合规监测阈值（契约 td-config §2.2：#585 / ADR 0070 决策 8/10）：三个日累计计数阈值，各自默认 0 = 不检查，达到或超过经 NOTIFY_UI 弹窗预警（不拒单）
export interface TdComplianceThresholds {
    /** 报单笔数阈值（按柜台报文数计，一个 leg 算一笔），0 = 不检查 */
    order_count?: number
    /** 报撤单笔数阈值（报单 + 撤单的合并指标），0 = 不检查 */
    order_cancel_count?: number
    /** 重复报单笔数阈值（重复开仓 + 重复平仓 + 重复撤单合计），0 = 不检查 */
    duplicate_count?: number
}

// 交易账户配置（契约 td-config §2.2 通用层 + §2.3 接口类型 ext）：通用层字段缺失时按该节默认值，ext 由目标网关按接口类型校验
export interface TdAccountConfig {
    /** 账户 ID（柜台真实投资者代码），不可变 key，全局唯一（跨接口类型，ADR 0045/ADR 0056） */
    account_id: string
    /** 展示名，选填；留空 = 显示时回落 account_id（不做写入时规范化，ADR 0056）。纯展示字段，不参与路由、不进交易库 */
    account_name?: string
    /** 是否启用，默认 true；禁用后连接请求被拒 */
    enabled?: boolean
    /** 暂停交易开关（合规 5.5.1 / ADR 0070 决策 7），默认 false。true 时该账户新报单在本地被拒；只拦报单、不拦撤单（暂停的目的是应急处置，应急时更需要撤单降敞口）。与 enabled 的区别：enabled=false 拦的是连接（不接受新会话），本字段拦的是报单（会话保持在线，撤单/回报/查询全部正常）。盘中可改，立即对下一笔生效 */
    trading_paused?: boolean
    /** 账户级风控开关，默认 false */
    risk_control_enabled?: boolean
    /** 合约字典持久化开关（ADR 0071 决策 5），默认 false。true = 该账户登录时查询到的合约写入 trade.db 的 instruments 表；false = 照常查询、照常填内存合约表（下单要用），只是不落库。默认 false 的理由：instruments 是全量覆盖的字典表，PersistWriter 多账户共享，多账户同时登录时同一合约会被写 N 遍、updated_at 被反复刷新。通常只配一个账户为 true。改后下一次登录生效 */
    sync_instruments?: boolean
    /** 合规监测阈值（契约 td-config §2.2）；三个字段各自默认 0 = 不检查 */
    compliance_thresholds?: TdComplianceThresholds
    /** 该接口类型的连接参数（本期只有 ctp；未知字段忽略，契约 td-config §8） */
    ext?: TdCtpAccountExt
}

// 交易网关配置全量回报（契约 td-config §2.4；WS td_rtn_config 的 data，脱敏）
export interface TdConfigPayload {
    /** 查询通道最小发送间隔（毫秒），> 0，默认 1100（ADR 0055；登录链与运行期资金刷新共用） */
    qry_min_interval_ms: number
    /** 账户配置列表（RTN 全量；每个账户 ext.password 恒为 ****） */
    accounts: TdAccountConfig[]
    /** 进程级柜台特有配置（含全局层交易规则） */
    ext: TdCtpProcessExt
    /** 品种层交易规则（契约 td-config §2.3.1），key = CTP ProductID（如 IF）；只出现已配置的品种 */
    product_rules?: Record<string, TdTradingRulesLayer>
    /** 合约层交易规则（契约 td-config §2.3.1），key = CTP InstrumentID（如 IF2606）；只出现已配置的合约 */
    instrument_rules?: Record<string, TdTradingRulesLayer>
}

// GET /api/td/accounts 的 accounts[] 条目（契约 rest §2.9.9 账户注册表条目）：gateway 是当前已知归属，enabled 来自最近一次配置帧的通用层，account_name 空串 = 未设置
export interface TdConfigAccountList {
    /** 账户 ID（全局唯一） */
    account_id: string
    /** 展示名；空串 = 未设置（展示回落 account_id，不在服务端规范化） */
    account_name: string
    /** 拥有该账户的交易网关进程名（dztd_*） */
    gateway: string
    /** 该账户当前是否启用；重启窗口内注册表恢复的条目回 true（已知降级） */
    enabled: boolean
}

// 账户注册表降级原因（契约 rest §2.9.9：dzweb 启动后尚未收到任何 TD_RTN_CONFIG 且平台库恢复加载也未提供条目）
export type TdAccountsDegradedReason = 'no_gateway_snapshot'

// GET /api/td/accounts 可用响应（契约 rest §2.9.9；accounts 按 account_id 升序，空数组 = 无已知账户）
export interface TdAccountsListResponse {
    /** true = 注册表可用 */
    available: boolean
    /** 账户注册表条目（跨网关全集），按 account_id 升序 */
    accounts: TdConfigAccountList[]
}

// GET /api/td/accounts 降级响应（200 + available=false，契约 rest §2.9.9；只有 available 与 reason）
export interface TdAccountsDegradedResponse {
    /** false = 注册表尚不可用（不得把 accounts 当作空） */
    available: boolean
    reason: TdAccountsDegradedReason
}

// 交易网关账户级细状态（契约 td-status §2.2，17 态；值 = 发送方状态机的枚举名）
export type TdState = 'Idle' | 'Connecting' | 'Connected' | 'Authenticating' | 'AuthFailed' | 'Authenticated' | 'LoggingIn' | 'LoginFailed' | 'LoggedIn' | 'Confirming' | 'SettlementConfirmFailed' | 'LoadingInstruments' | 'InstrumentsLoadFailed' | 'PositionQueryFailed' | 'QueryingSettlement' | 'Ready' | 'Disconnected'

// 最近一次登录链失败（契约 td-status §2.5）
export interface TdLastError {
    /** 机器码（契约 td-status §2.5 码表）；前端按它映射固定文案，不得直接展示给用户 */
    code: string
    /** 用户可读原因（中文）；空串 = 无详情，由前端按 code 兜底 */
    message: string
    /** CTP ErrorID（仅 *_rejected 有意义，无 rsp_info 时为 -1），其余为 0 */
    error_id: number
    /** 失败发生时间，Unix 秒级时间戳；非法/缺失时前端不展示时间 */
    timestamp: number
}

// CTP 细状态 ext（契约 td-status §2.3）
export interface TdCtpStatusExt {
    /** 接口库版本字符串，构造时设置一次 */
    api_version?: string
    /** 登录响应中的系统版本；未登录/进入 Idle 时为空串 */
    sys_version?: string
    /** 本会话累计收到的不认识的柜台委托状态次数（契约 td-status §2.3） */
    unknown_order_status?: number
    /** 本会话累计收到的不认识的持仓方向次数（契约 td-status §2.3） */
    unknown_direction?: number
    /** 本会话累计收到的不认识的委托价格类型次数（契约 td-status §2.3） */
    unknown_price_type?: number
    /** 本会话累计收到的不认识的开平标志次数（契约 td-status §2.3） */
    unknown_position_effect?: number
    /** 合规计数器（契约 td-status §2.3；#585）：计数变化会重推状态帧 */
    compliance?: TdComplianceCounters
}

// 合规计数器（契约 td-status §2.3）：按柜台报文数（一个 leg 算一笔）计，与 rest §2.9.5 的父单口径 total_orders 并存且不同；日切清零。会话级内存状态：进程重启或同日重登（会话重建）从 0 起（已知限制）
export interface TdComplianceCounters {
    /** 报单笔数（按柜台报文数计，§5.2.2）；不受风控开关影响 */
    order_count?: number
    /** 撤单笔数（按实际发出的撤单报文计，§5.2.2）；不受风控开关影响 */
    cancel_count?: number
    /** 重复开仓单笔数（§5.2.3；四元组全等判定；开关关闭期间不新增，仅自启动即关闭时恒为 0） */
    duplicate_open_count?: number
    /** 重复平仓单笔数（§5.2.3；平今/平昨归入平仓类；同一父单自己的 leg 之间不算重复） */
    duplicate_close_count?: number
    /** 重复撤单笔数（§5.2.3；同一父单一次撤单拆 N leg 只计一次） */
    duplicate_cancel_count?: number
}

// 交易网关账户级细状态全量结构（契约 td-status §2.1；WS td_rtn_status 的 data，始终全量、后到覆盖先到）
export interface TdStatusPayload {
    /** 账户 ID（柜台真实投资者代码，与帧头 instance_id 同值；payload 冗余携带供消费方定位与自校验，契约 td-status §3） */
    account_id: string
    state: TdState
    /** 会话交易日 YYYYMMDD（交易日，不是自然日）；未登录/进入 Idle 时为空串 */
    date: string
    /** 登录时间 YYYY-MM-DD HH:MM:SS（服务器本地时间）；未登录/进入 Idle 时为空串 */
    login_time: string
    /** 进度描述（展示文本）；无描述时为空串 */
    progress_desc: string
    /** 进度最小值（交易网关为 0） */
    progress_min: number
    /** 进度最大值（交易网关为 10） */
    progress_max: number
    /** 当前进度值 */
    progress_current: number
    /** 最近一次登录链失败；null = 无未清空的失败（契约 td-status §2.5） */
    last_error: TdLastError | null
    /** 本会话「结算单未确认」降级标记（契约 td-status §2.1/§2.4）：true = 两次结算单确认尝试均无响应、继续登录链降级运行，下单可能被柜台拒绝；false = 正常。新登录尝试被受理/结算确认成功/进入 Idle 时清空，不跨会话保留 */
    settlement_unconfirmed: boolean
    /** 柜台特有字段 */
    ext: TdCtpStatusExt
}

// 交易账户密码类型：U=交易登录密码，A=资金密码（契约 td-account-ops PasswordUpdateReq/Rsp）
export type TdPasswordType = 'U' | 'A'

// 交易账户改密响应（契约 td-account-ops PasswordUpdateRsp / 契约 webui-ws §2.2：WS td_password_update_rsp 的 data；单次定音、不含任何密码字段）
export interface TdPasswordUpdateRsp {
    /** 目标交易账户 ID（柜台真实投资者代码） */
    account_id: string
    /** 原样回传：U=交易登录密码，A=资金密码 */
    password_type: TdPasswordType
    /** 0=成功；非 0 为 CTP 错误码（td 本地失败固定为 1） */
    error_id: number
    /** 错误描述（UTF-8；成功为空串；失败时优先展示，空串时前端用带错误码的中文兜底） */
    error_msg: string
    /** CTP 无时间字段，恒 0 */
    time: number
    /** 原样回填请求的 request_id（正整数）；无法关联时为 0（不清前端 pending） */
    request_id: number
}

// 交易账户出入金响应（契约 td-account-ops TransferRsp / 契约 webui-ws §2.2：WS td_transfer_rsp / td_transfer_rtn 的 data；RSP 仅失败通道、仅 error_id != 0 到达，RTN 为银行最终结果；无 bank_balance、不含任何密码字段）
export interface TdTransferRsp {
    /** 目标交易账户 ID（柜台真实投资者代码） */
    account_id: string
    /** 原样回填请求的平台追踪 ID（正整数）；无法唯一关联时为 0（不误清前端 pending） */
    request_id: number
    /** 原样回传请求的交易代码（202001=入金，202002=出金） */
    trade_code: string
    /** 0=成功；非 0 为 CTP 错误码（td 本地失败固定为 1）；失败时优先展示非空 error_msg，空时前端用带错误码的中文兜底 */
    error_id: number
    /** 错误描述（UTF-8；成功为空串） */
    error_msg: string
    /** 转账金额 */
    trade_amount: number
    /** CTP TransferStatus 原始单字符（1=被冲正）；空串=CTP 未返回（'\0'） */
    transfer_status: string
    /** 距午夜秒数；RTN 取 CTP TradeTime（-1=缺失/非法，0=午夜）；RSP/本地失败无 CTP 时间字段，恒 -1 */
    time: number
}

// 交易账户银行余额查询响应（契约 td-account-ops BankBalanceRsp / 契约 webui-ws §2.2：WS td_bank_balance_rsp 的 data；单次定音、成功与失败都由本帧表达、不含任何密码字段）
export interface TdBankBalanceRsp {
    /** 原样回填请求的 request_id（正整数）；无法唯一关联时为 0（不误改前端当前状态） */
    request_id: number
    /** 目标交易账户 ID（柜台真实投资者代码） */
    account_id: string
    /** 银行代码（在途项登记值优先，其次 CTP 回调字段） */
    bank_id: string
    /** 银行账号（在途项登记值优先，其次 CTP 回调字段） */
    bank_account: string
    /** 币种（在途项登记值优先，其次 CTP 回调字段，缺省 CNY） */
    currency_id: string
    /** 银行可用金额（成功时来自 OnRtnQueryBankBalanceByFuture 的 BankUseAmount；失败/缺失为 null） */
    bank_use_amount: number | null
    /** 银行可取金额（成功时来自 OnRtnQueryBankBalanceByFuture 的 BankFetchAmount；失败/缺失为 null） */
    bank_fetch_amount: number | null
    /** 0=成功；非 0 为 CTP 错误码（td 本地失败固定为 1）；失败时优先展示非空 error_msg，空时前端用带错误码的中文兜底 */
    error_id: number
    /** 错误描述（UTF-8；成功为空串；td 侧已对本次密码原文脱敏） */
    error_msg: string
    /** 距午夜秒数（成功取 CTP TradeTime；-1=缺失/非法/失败，0=午夜） */
    time: number
}

// GET /api/td/history/days 可用响应（契约 rest §2.9.16；降级形状见 TdHistoryDaysDegraded；不是列表，无 items/next_cursor）
export interface TdHistoryDaysAvailable {
    /** true = 交易库可读 */
    available: boolean
    /** 当前交易日 YYYYMMDD（与列表信封同口径：在线 Ready 账户会话交易日的最大值）；无在线账户时 null。历史查询本身不依赖它，供前端判断「今天」 */
    trading_day: string | null
    /** 交易库五表（orders/trades/positions/trading_accounts/transfer_serials）出现过的交易日并集，去重、降序；空数组 = 库可读但无任何数据（≠ 降级） */
    days: string[]
}

// GET /api/td/history/days 降级响应（200 + available=false，契约 rest §2.9.16/§2.9.8；只有 available 与 reason）。本端点不受账户注册表状态影响，降级原因只有交易库五码
export interface TdHistoryDaysDegraded {
    /** false = 降级（响应只有 available 与 reason） */
    available: boolean
    reason: TdDegradedReason
}

// 历史账户条目（契约 rest §2.9.16）：交易库中出现过的 account_id，交易数据页账户筛选项
export interface TdHistoryAccountEntry {
    /** 账户 ID（柜台真实投资者代码） */
    account_id: string
    /** 展示名 = 账户注册表条目的 account_name；空串 = 未设置或该账户已删除，前端回落 account_id（服务端不规范化） */
    account_name: string
    /** true = 该 account_id 不在账户注册表（注册表是当前投影、无删除历史，ADR 0079 决策 3）；账户注册表降级时该值不可信，故整体降级、不伪造 */
    deleted: boolean
}

// GET /api/td/history/accounts 可用响应（契约 rest §2.9.16；降级形状见 TdHistoryAccountsDegraded）
export interface TdHistoryAccountsAvailable {
    /** true = 交易库与账户注册表都可用 */
    available: boolean
    /** 交易库五表（含 transfer_serials）出现的 account_id 并集，去重、按 account_id 升序；空数组 = 无数据（≠ 降级） */
    accounts: TdHistoryAccountEntry[]
}

// GET /api/td/history/accounts 降级响应（200 + available=false，契约 rest §2.9.16/§2.9.8/§2.9.9；只有 available 与 reason）。降级原因是交易库五码与账户注册表 no_gateway_snapshot 的并集（days 端点没有后者）
export interface TdHistoryAccountsDegraded {
    /** false = 降级（响应只有 available 与 reason） */
    available: boolean
    /** 交易库不可读 → §2.9.8 五码；账户注册表尚未装配 → no_gateway_snapshot（此时「不在注册表」不等于「已删除」，前端必须展示降级而不是把列表当空） */
    reason: TdDegradedReason | TdAccountsDegradedReason
}

// POST /api/td/trading_accounts/refresh_all 响应（契约 rest §2.9.11；fire-and-forget，只表示已写入事件通道，不返回新鲜资金数据）
export interface TdRefreshAllResponse {
    /** true = 刷新帧已写入事件通道（不代表查询已完成） */
    ok: boolean
    /** 成功写入 TD_REFRESH_REQ 帧的在线（Ready）账户数；在线集合为空时为 0 */
    requested: number
    /** 已配置（账户注册表，契约 rest §2.9.9）但当前不在线的账户数；注册表不可用时为 0（不猜测）。跳过是正常路径，不是失败 */
    skipped: number
    /** 仅在部分写帧失败时出现：在线账户中写帧失败的个数（其余帧照常写入，仍回 200 = 部分生效）；故不列 required */
    failed?: number
}

// 策略注册结果（契约 webui-ws §2.3 / 契约 rest §2.14）：按 request_id 关联 POST /api/strategies；ok=true 时 code/error 缺失；失败时 code 为 snake_case 机器码，error 为人类可读说明
export interface StrategyRegisterResult {
    /** POST /api/strategies 返回的请求 ID */
    request_id: number
    /** 是否注册成功 */
    ok: boolean
    /** 失败时 snake_case 机器码；成功时缺失 */
    code?: string
    /** 失败时人类可读消息；成功时缺失 */
    error?: string
}

// 策略控制台保留配置（契约 process「strategy_console 配置段」/ 契约 webui-ws §2.1/§2.2 / 契约 rest §2.14）：WS strategy_console_config 镜像载荷、snapshot 域 dztraderd.strategy_console_config、GET/PUT /api/strategy-console/config 响应/请求体全量四字段对象；四字段均为正整数
export interface StrategyConsoleConfig {
    /** 每策略保留的最大 I/O 历史条数（正整数；默认 5000），超出删最旧 */
    max_rows_per_strategy: number
    /** I/O 历史最大保留天数（正整数；默认 30），超龄按 ts 删除 */
    max_age_days: number
    /** 全部策略保留的最大 I/O 历史总数（正整数；默认 100000），超出按最旧优先删除 */
    max_total_rows: number
    /** 后台清理周期秒数（正整数；默认 3600；主进程校验 >0 且低于 60 钳为 60 后生效） */
    cleanup_interval_sec: number
}

// 策略输出方向（契约 webui-ws §2.3 strategy_output：in = dzweb 接受控制台输入的回显，out = OUTPUT_UI 转发）
export type StrategyOutputDirection = 'in' | 'out'

// 策略控制台实时输出（契约 webui-ws §2.3 strategy_output / 契约 rest §2.14）：按连接定向发送、只发订阅该策略的连接，不是镜像域、不进 snapshot / td_recent、不广播
export interface StrategyOutputPayload {
    /** 订阅的策略 ID（与订阅目标一致） */
    strategy_id: string
    direction: StrategyOutputDirection
    /** UTC epoch 毫秒：out 取 dzweb 收到并转发 OUTPUT_UI 的时刻，in 取 dzweb 接受输入的时刻；与策略库落库 ts（主进程收帧时刻）可能毫秒级不同、不要求相等 */
    ts: number
    /** 完整原文（可能已在 SDK 写侧按单页上限截断，最大约 1 MiB；非法 UTF-8 字节已替换为 U+FFFD） */
    content: string
}

// 服务端主动退订策略输出的原因（契约 webui-ws §2.3 strategy_output_unsubscribed：send failures = 连续发送失败，沿用 log tail 连续失败 3 次口径；strategy_removed = 策略被移除等）
export type StrategyOutputUnsubscribedReason = 'send failures' | 'strategy_removed'

// 服务端主动退订策略输出通知（契约 webui-ws §2.3 strategy_output_unsubscribed）：发送后清除该连接对应的策略输出订阅
export interface StrategyOutputUnsubscribedPayload {
    /** 被退订的策略 ID */
    strategy_id: string
    reason: StrategyOutputUnsubscribedReason
}

// subscribe_strategy_output 控制消息 ACK（契约 webui-ws §2.4）：仅表示 dzweb 已受理（已替换本连接旧订阅并写入事件通道），不代表已有数据
export interface SubscribeStrategyOutputAck {
    /** 原样回填的订阅策略 ID */
    strategy_id: string
}

// unsubscribe_strategy_output 控制消息 ACK（契约 webui-ws §2.4）：空载荷，仅表示已清除本连接的策略输出订阅
export type UnsubscribeStrategyOutputAck = Record<string, never>

// 后台服务检查级别（契约 webui-ws §2.6 system_alerts）：normal 正常、warn 有告警项、unknown 数据不可用/未评估（不得冒充正常）
export type SystemAlertsCheckLevel = 'normal' | 'warn' | 'unknown'

// 后台检查问题项级别（契约 webui-ws §2.6 system_alerts）：只能 warn/unknown，不带 normal
export type SystemAlertsIssueLevel = 'warn' | 'unknown'

// 持仓匹配状态（契约 webui-ws §2.6）：position_diff == 0 即 matched；不可核对/无快照为 unknown
export type SystemAlertsPositionStatus = 'matched' | 'mismatched' | 'unknown'

// 后台检查问题项（契约 webui-ws §2.6 system_alerts）：逐条中文说明当前异常
export interface SystemAlertsIssue {
    /** 稳定 snake_case 机器标识，同一检查项跨评估稳定（用于去重与状态跃迁判定） */
    key: string
    level: SystemAlertsIssueLevel
    /** 可读中文展示文本，含账户/合约/预期/实际等必要字段 */
    text: string
}

// 单个服务的后台检查（契约 webui-ws §2.6 system_alerts）：level 为 issues 的聚合——任一 warn → warn；否则任一 unknown → unknown；否则 normal；issues 空数组与 level=normal 一致
export interface SystemAlertsCheck {
    level: SystemAlertsCheckLevel
    /** 当前异常项列表；正常时为空数组 */
    issues: SystemAlertsIssue[]
}

// 三项后台检查（契约 webui-ws §2.6 system_alerts）：md=行情登录窗口检查、td=交易登录窗口/账户就绪检查、stg=策略持仓匹配检查；三项始终全量出现，不省略
export interface SystemAlertsChecks {
    md: SystemAlertsCheck
    td: SystemAlertsCheck
    stg: SystemAlertsCheck
}

// 持仓匹配结果行（契约 webui-ws §2.6 system_alerts）：按 (account_id, instrument_id) 升序稳定输出；actual_net 为账户实际净仓（volume 含冻结、不扣 frozen_volume），不可判定/无快照时为 null；strategy_net 为 Σ L_i；position_diff = strategy_net − actual_net（正=需买、负=需卖、0 即匹配），status=unknown 或 actual_net=null 时为 null；unknown_direction=true 表示 Unknown 方向/无法拆分多空而保守判不匹配，缺省 false
export interface SystemAlertsPosition {
    /** 账户 ID */
    account_id: string
    /** 合约代码 */
    instrument_id: string
    /** 账户实际净仓（Σ Long.volume − Σ Short.volume；Net 行按行 volume 兼容计入；不可判定/无快照时为 null） */
    actual_net: number | null
    /** 策略净仓（Σ L_i，同一 (account_id, instrument_id) 上所有策略上报的净手数之和） */
    strategy_net: number
    /** 持仓差值（策略净仓 − 账户净仓；正=需买、负=需卖、0 即匹配；status=unknown 或 actual_net=null 时为 null） */
    position_diff: number | null
    status: SystemAlertsPositionStatus
    /** Unknown 方向/无法拆分多空而保守判不匹配时为 true；缺省 false */
    unknown_direction?: boolean
}

// system_alerts 载荷（契约 webui-ws §2.6）：dzweb 后台计算镜像域 system_alerts 固定挂载 dztraderd，WS 全量消息 system_alerts 与连接 snapshot 的 dztraderd.system_alerts 共用同一载荷；每次评估产生完整替换载荷（内容变化时更新镜像并广播，快照可恢复最近一份）；完整替换语义；无新增 REST 端点；前端只消费、不重算
export interface SystemAlertsPayload {
    /** 产生本载荷的评估时刻（Unix 毫秒） */
    evaluated_at: number
    /** 未评估、逻辑持仓未就绪或交易库不可读时为 false；true 表示已评估且交易库可读 */
    positions_ready: boolean
    /** positions_ready=false 时的降级原因码（snake_case）；ready=true 时省略 */
    positions_reason?: string
    checks: SystemAlertsChecks
    /** 持仓匹配结果行，按 (account_id, instrument_id) 升序；positions_ready=false 时可为空数组，但不得被解读为全部匹配 */
    positions: SystemAlertsPosition[]
}
