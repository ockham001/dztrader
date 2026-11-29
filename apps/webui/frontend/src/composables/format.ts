/**
 * 数值格式化唯一实现（#126；契约 sysmon §2.4 的展示口径）
 *
 * 为什么收敛成一份：同一**单位族**的数值此前在监控页 / 历史图表 / 配置页 / 日志页各自格式化
 * （字节数、比率等），于是同一量在不同页面显示不同精度与不同单位档（同一块 22 TiB 的卷，
 * 旧实现按 GiB 定标会渲染成 `22528.0 GiB`），切换单位档或精度时也必然漏掉某一页。
 * 本模块是这些数值的**唯一**实现：本文件之外不得再为字节/比率/延迟/温度/计数/毫秒自行写
 * `toFixed`。
 *
 * 明确的例外（不是遗漏）：
 * - Topbar 徽章的整数百分比是刻意的窄条紧凑显示（见该组件注释），不走 `formatPercent`；
 *   同理顶栏时钟偏差徽章的数值用 {@link formatCompactSignedMilliseconds}（整数毫秒），不带空格。
 *
 * 时长（秒 → 可读时长）于 #142 迁入本模块：sparkline 的「实际覆盖时长」与历史视图的
 * 「实际覆盖最近 X」是同一个换算，两处各写一份必然在改口径时漂移。
 * 「多久以前」口径由 {@link formatAge} 承担（页文件年龄与顶栏时钟偏差徽章的上次探测时间共用），
 * 带「前」后缀的完整展示串由 {@link formatAgeAgo} 提供（仪表盘消息面板用它）；
 * 与覆盖时长不是同一件事（前者向下取整到整档，后者带小数）。
 *
 * 注：顶栏 / 监控页仍有各自拼「前」的两处（`topbarNtp.ts` / `MonitorView.vue`），它们复用的是
 * 同一份取整（`formatAge`），只是后缀没有走 `formatAgeAgo`——后缀是单字常量「前」的重复，不是口径
 * 重复，故未在本票顺手改（#539 M6 只要求消除视图里的**取整**复制）。
 * 新代码请直接用 `formatAgeAgo`。
 *
 * 单位与精度（写在契约外的展示约定，改这里就是改全部页面）：
 * - 字节：IEC 1024 进制 `B` / `KiB` / `MiB` / `GiB` / `TiB`；`B` 档取整、其余档固定 1 位小数。
 *   定标 + 固定小数位的先例是 btop 的 `shorten` 模式：本场景是按列对齐的实时表格，
 *   **宽度稳定优先于单值精度**（Grafana / Netdata 的有效数字自适应会让每秒刷新的列宽跳动）。
 * - 速率 = 字节值 + `/s`。
 * - 百分比 1 位、负载 2 位、延迟 2 位、温度 1 位、IOPS 与计数取整、计数带千分位。
 * - 毫秒（时钟偏差 / 误差界，契约 sysmon §2.9）1 位；偏差带符号（正 = 本地快）。
 *
 * 不可用语义（契约 sysmon §2.5）：`null` / `NaN` / `±Infinity` 一律返回
 * {@link UNAVAILABLE_TEXT}——**不得用 0 冒充**。非法负值在**字节与速率**格式化器里视为
 * 不可用（负容量/负吞吐没有物理意义），**时长类格式化器**（{@link formatAge} /
 * {@link formatDuration} / {@link formatUptime}）同样把负值视为不可用（不存在负时长）；
 * 其余格式化器不臆断取值范围（比率/温度/延迟是否合法属于上层采集与校验语义）。「不可用」（单元格值缺失）与「暂无数据」（整块无数据）是两种
 * 不同事实，后者由视图的空态承担，不经过本模块。
 */

/**
 * 不可用占位：**数值不可用**的场景共用同一文案（契约 sysmon §2.5「不可用一律显示不可用而非 0」）。
 *
 * 它不覆盖其它占位语义：快照尚未到达的等待态（顶栏 `—`）与「总量为 0」这类合法事实
 * （监控页折叠组里的 `—`）是不同事实，仍由各处自行表达。
 */
export const UNAVAILABLE_TEXT = '不可用'

/** IEC 字节单位档（1024 进制）；顺序即进位顺序，索引 = 档位 */
export const BYTE_UNITS = ['B', 'KiB', 'MiB', 'GiB', 'TiB'] as const

/** 有限数值判定：`null` / `undefined` / `NaN` / `±Infinity` 均不可用 */
function isFiniteNumber(value: number | null | undefined): value is number {
  return typeof value === 'number' && Number.isFinite(value)
}

/**
 * 字节容量格式化：1024 进制自动定标到 `B` / `KiB` / `MiB` / `GiB` / `TiB`。
 *
 * `B` 档取整（`1023 B`），`≥KiB` 固定 1 位小数（`1.0 KiB`、`22.0 TiB`）。
 * 负值不是合法字节数，返回不可用而不是显示负容量。
 *
 * @param bytes 字节数；`null` / 非有限值 / 负值返回不可用占位
 */
export function formatBytes(bytes: number | null | undefined): string {
  if (!isFiniteNumber(bytes) || bytes < 0) return UNAVAILABLE_TEXT
  let value = bytes
  let unitIndex = 0
  // 进位判据是「按本档精度四舍五入后的显示值」，不是原始值：1023.6 B 在 B 档会显示成 1024，
  // 那等于跨过了档位边界，应先升档——否则出现 `1024 B` 这种看起来像 bug 的读数。
  // 循环到最后一档为止：TiB 是展示上限，更大的值仍以 TiB 呈现（不再进 PiB）。
  while (unitIndex < BYTE_UNITS.length - 1) {
    const digits = unitIndex === 0 ? 0 : 1
    if (Number(value.toFixed(digits)) < 1024) break
    value /= 1024
    unitIndex += 1
  }
  const unit = BYTE_UNITS[unitIndex]
  // B 档取整：字节是最小单位，小数没有意义（也避免 260.42857142857144 这类浮点原值）。
  if (unitIndex === 0) return `${Math.round(value)} ${unit}`
  return `${value.toFixed(1)} ${unit}`
}

/**
 * 字节速率格式化：字节值 + `/s`（如 `260 B/s`、`1.0 MiB/s`）。
 *
 * 与 {@link formatBytes} 共用同一套定标与精度，因此容量与吞吐量在相邻列上单位档一致。
 * 不可用时返回**整串** `不可用`（不是 `不可用/s`）——后缀只在有数值时才有意义。
 */
export function formatByteRate(bytesPerSec: number | null | undefined): string {
  if (!isFiniteNumber(bytesPerSec) || bytesPerSec < 0) return UNAVAILABLE_TEXT
  return `${formatBytes(bytesPerSec)}/s`
}

/**
 * 百分比格式化（入参为 `[0,1]` 的比率）：固定 1 位小数。
 *
 * 比率非法时返回不可用；恰好 0 是合法真实值（显示 `0.0%`，与「不可用」区分）。
 */
export function formatPercent(ratio: number | null | undefined): string {
  if (!isFiniteNumber(ratio)) return UNAVAILABLE_TEXT
  return `${(ratio * 100).toFixed(1)}%`
}

/**
 * 定标小数格式化（系统负载 / 处理器队列长度 / 磁盘队列深度）：固定 2 位。
 *
 * 同类数字纵向比较需要稳定小数位，因此不做「整数就不带小数」的自适应。
 */
export function formatDecimal(value: number | null | undefined, digits = 2): string {
  if (!isFiniteNumber(value)) return UNAVAILABLE_TEXT
  return value.toFixed(digits)
}

/** 平均每请求延迟：固定 2 位 + `ms`（`1.25 ms`）；无定义（窗口内无完成请求）时为不可用 */
export function formatLatency(milliseconds: number | null | undefined): string {
  if (!isFiniteNumber(milliseconds)) return UNAVAILABLE_TEXT
  return `${milliseconds.toFixed(2)} ms`
}

/**
 * 毫秒量（时钟偏差 / 误差界）：固定 1 位 + `ms`（`12.3 ms`）；不可用时为不可用占位。
 *
 * 与 {@link formatLatency} 的 2 位精度**刻意不同**：延迟是磁盘 I/O 的派生量，抖动在小数第二
 * 位有意义；时钟偏差是 NTP 采样给出的量，1 位毫秒已是判据分辨率（契约 sysmon §2.8 的阈值
 * 都以整毫秒给出），多给一位只会让每秒刷新的数字无谓跳变。
 */
export function formatMilliseconds(milliseconds: number | null | undefined): string {
  if (!isFiniteNumber(milliseconds)) return UNAVAILABLE_TEXT
  return `${milliseconds.toFixed(1)} ms`
}

/**
 * 带符号毫秒量（时钟偏差）：正值加 `+`（`+12.3 ms` / `-12.3 ms` / `0.0 ms`）。
 *
 * 符号是**语义的一部分**，不是排版偏好：正 = 本地墙钟快于参考源，负 = 本地慢，方向决定该往
 * 哪边修（契约 sysmon §2.9）。恰好 0 无方向可表，按既有 `formatSignedVolume` 的先例不加符号。
 */
export function formatSignedMilliseconds(milliseconds: number | null | undefined): string {
  if (!isFiniteNumber(milliseconds)) return UNAVAILABLE_TEXT
  const text = formatMilliseconds(milliseconds)
  return milliseconds > 0 ? `+${text}` : text
}

/**
 * **紧凑**带符号毫秒量（顶栏时钟偏差徽章的数值，ADR 0054）：取整 + 无空格单位
 * （`+12ms` / `-3ms` / `0ms`）。
 *
 * 与 {@link formatSignedMilliseconds} 的取舍**刻意不同**：顶栏是 32px 常驻窄条，`+12.3 ms`
 * 比 CPU 徽章宽一倍多，而偏差判据是 100ms / 1000ms 档（整数分辨率足够）；1 位小数的精确值
 * 仍在徽章的悬停 title 里（那里用 `formatSignedMilliseconds`，不丢精度）。这与「顶栏整数百分比」
 * 是同一类取舍（见本文件头「明确的例外」与组件文档）。取整用 `Math.round`，四舍五入到最近整毫秒。
 */
export function formatCompactSignedMilliseconds(milliseconds: number | null | undefined): string {
  if (!isFiniteNumber(milliseconds)) return UNAVAILABLE_TEXT
  const rounded = Math.round(milliseconds)
  // 恰好 -0.4 取整后是 0，「负数但显示 0」是误导，符号只跟取整后的值走
  const text = `${Math.abs(rounded)}ms`
  if (rounded > 0) return `+${text}`
  if (rounded < 0) return `-${text}`
  return text
}

/**
 * 「多久以前」口径（秒 → 整档时长）：`30 秒` / `8 分钟` / `2 小时` / `1 天`。
 *
 * 向下取整的整档口径，**不给小数**：它回答的是「大致多久之前」，不是精确时长；四舍五入会
 * 把 14 分 59 秒说成「15 分钟」（与 {@link formatDuration} 的分钟向下取整同一理由）。
 * 由监控页（页文件年龄）与顶栏时钟偏差徽章（上次探测时间）共用，仪表盘消息面板经
 * {@link formatAgeAgo} 间接复用同一份取整，**不得**在视图里各写一份。
 */
export function formatAge(seconds: number | null | undefined): string {
  if (!isFiniteNumber(seconds) || seconds < 0) return UNAVAILABLE_TEXT
  const total = Math.floor(seconds)
  if (total < 60) return `${total} 秒`
  if (total < 3_600) return `${Math.floor(total / 60)} 分钟`
  if (total < 86_400) return `${Math.floor(total / 3_600)} 小时`
  return `${Math.floor(total / 86_400)} 天`
}

/**
 * 「多久以前」的完整展示串：`{@link formatAge} 的取值 + 「前」后缀`（`30 秒前` / `8 分钟前`）。
 *
 * 为什么单独一层而不是各视图自己拼：后缀与取整口径是同一件事的两位面——视图里各写一份
 * `… + '前'` 时，总有一处会顺手改成「分钟前」这类另一套词（#539 M6 前的
 * `DashboardView.relativeTime` 就是四档各写一遍）。取整/单位档仍只有 `formatAge` 一份，
 * 本函数只负责后缀与不可用的透传。
 */
export function formatAgeAgo(seconds: number | null | undefined): string {
  const age = formatAge(seconds)
  if (age === UNAVAILABLE_TEXT) return age
  return `${age}前`
}


/** 温度：固定 1 位 + `°C`（`45.5 °C`）；调用方只在该指标可用时传入有效值 */
export function formatTemperature(celsius: number | null | undefined): string {
  if (!isFiniteNumber(celsius)) return UNAVAILABLE_TEXT
  return `${celsius.toFixed(1)} °C`
}

/**
 * 频率的「数值 + 单位」两段（#435 8080 验收：对齐主机面板的「大号数字 + 小号单位」样式）。
 *
 * 单位口径与主机面板一致：≥1000 MHz 用 `GHz` 两位小数（`3.80 GHz`），否则整数 `MHz`（`962 MHz`）。
 * 主数值把两段分开排版（单位 12px secondary），tooltip / 其它调用方用 `formatFrequency` 拼回整串。
 */
export interface FrequencyParts {
  value: string
  unit: 'MHz' | 'GHz' | ''
}

/** 频率拆段：调用方把 value 用大字号、unit 用小字号单位排版；不可用时 unit 为空串 */
export function formatFrequencyParts(mhz: number | null | undefined): FrequencyParts {
  if (!isFiniteNumber(mhz)) return { value: UNAVAILABLE_TEXT, unit: '' }
  if (mhz >= 1000) return { value: (mhz / 1000).toFixed(2), unit: 'GHz' }
  return { value: String(Math.round(mhz)), unit: 'MHz' }
}

/** 频率整串（数值 + 单位）：`3.80 GHz` / `962 MHz`；tooltip / 历史视图等只需一句话的地方用 */
export function formatFrequency(mhz: number | null | undefined): string {
  const parts = formatFrequencyParts(mhz)
  return parts.unit === '' ? parts.value : `${parts.value} ${parts.unit}`
}


/**
 * 每秒事件数（通用档）：取整或指定小数位 + `/s`。
 *
 * 后缀 `/s` 只在有数值时拼接——不可用时返回整串 `不可用`，否则会得到 `不可用/s`。
 * 调用方按指标语义选小数位（上下文切换/中断取整、错误/丢弃速率 1 位）。
 */
export function formatPerSec(value: number | null | undefined, digits = 0): string {
  if (!isFiniteNumber(value)) return UNAVAILABLE_TEXT
  return `${value.toFixed(digits)}/s`
}


/** 计数（包 / 错误 / 丢弃 / 页文件等累计量）：取整 + 千分位（`12,000,000`） */
export function formatCount(value: number | null | undefined): string {
  if (!isFiniteNumber(value)) return UNAVAILABLE_TEXT
  return Math.round(value).toLocaleString('en-US')
}

/**
 * 时长格式化（秒 → 可读时长）：天 / 小时保留 1 位小数、分钟**向下取整**、不足 1 分钟按秒。
 *
 * 同一换算用于历史视图的「实际覆盖最近 X」与内联趋势的时间窗口径（#142 迁入本模块）。
 * 分钟向下取整是口径要求，不是精度取舍：四舍五入会把 14 分 59 秒（899 秒）说成
 * 「15 分钟」，恰好违反「不足 15 分钟不得标注最近 15 分钟」；宁少不多。
 * 非有限值 / 负值返回不可用占位（负时长没有意义，不用负号冒充）。
 */
export function formatDuration(seconds: number | null | undefined): string {
  if (!isFiniteNumber(seconds) || seconds < 0) return UNAVAILABLE_TEXT
  if (seconds >= 86_400) return `${(seconds / 86_400).toFixed(1)} 天`
  if (seconds >= 3_600) return `${(seconds / 3_600).toFixed(1)} 小时`
  if (seconds >= 60) return `${Math.floor(seconds / 60)} 分钟`
  return `${seconds} 秒`
}

/**
 * 整数或 2 位小数的自适应格式化（历史图表数值轴的通用档）。
 *
 * 历史图表一条轴上会同时出现计数（页文件数 12）与小数负载（0.42），因此这里按值本身取形态：
 * 整数原样、非整数固定 2 位。**与 {@link formatDecimal} 的区别是刻意的**——列式实时面板要
 * 稳定位宽，而图表 tooltip 要如实体现实测值。
 */
export function formatNumberAuto(value: number | null | undefined): string {
  if (!isFiniteNumber(value)) return UNAVAILABLE_TEXT
  return Number.isInteger(value) ? String(value) : value.toFixed(2)
}

/**
 * 平台描述 → 发行版名：剥掉末尾的 `(kernel …)` / `(build …)` 括号段（#430）。
 *
 * 为什么需要派生：契约 §2.5 的 `platform_description` 在 Linux 上形如
 * `Ubuntu 24.04.1 LTS (kernel 6.8.0-45-generic)`、Windows 上形如 `Windows 10 Pro (build 19045)`，
 * 而主机条把「内核」单列（`platform.kernel`），若系统字段直接用原值，同一事实会在一行里出现两次
 * （#373 的重复根因）。派生只发生在展示层：不改契约、不改发送方，原始值仍原样显示在
 * 历史 / 配置视图的副标题里（实时视图已无副标题，见 #430）。
 *
 * 规则：只剥**末尾**的 `(kernel …)` / `(build …)`（两段之间可以有空格），剥完为空则返回空串，
 * 由调用方决定占位（视图侧统一显示 `—`）。其它括号段（如发行版名自带的代号）不动。
 */
export function formatPlatformName(description: string | null | undefined): string {
  if (typeof description !== 'string') return ''
  const trimmed = description.trim()
  if (trimmed === '') return ''
  return trimmed.replace(/\s*\((?:kernel|build)\s[^)]*\)\s*$/i, '').trim()
}

/**
 * 运行时长（秒 → 参考图口径的「已运行」文案，#430）：`1 天 23 小时` / `22 小时 1 分` / `3 分钟`。
 *
 * 与 {@link formatDuration} 刻意不同：那个是「覆盖时长」（天/小时保留 1 位小数，用于
 * 「最近 15 分钟」这类口径），这里是**人类读的机器运行时长**——不保留小数；≥1 分钟不显示秒
 * （秒级跳动对「这台机器跑了多久」没有信息量），不足 1 分钟才按秒（`59 秒`，否则会显示「0 分钟」）。
 * 向下取整。
 */
export function formatUptime(seconds: number | null | undefined): string {
  if (!isFiniteNumber(seconds) || seconds < 0) return UNAVAILABLE_TEXT
  const total = Math.floor(seconds)
  if (total >= 86_400) return `${Math.floor(total / 86_400)} 天 ${Math.floor((total % 86_400) / 3_600)} 小时`
  if (total >= 3_600) return `${Math.floor(total / 3_600)} 小时 ${Math.floor((total % 3_600) / 60)} 分`
  if (total >= 60) return `${Math.floor(total / 60)} 分钟`
  return `${total} 秒`
}

/**
 * 完整日期时间（Unix 毫秒 → `YYYY-MM-DD HH:MM:SS`）。
 *
 * 与 {@link formatClockTime} 的分工：那个是主机条状态槽的紧凑时刻（跨日才带 `MM-DD`），
 * 这个是历史 / 配置视图副标题的完整时间（日期必须始终可见——副标题回答「这份数据是哪天更新的」）。
 * 非法时间戳返回不可用占位。
 */
export function formatDateTime(unixMs: number | null | undefined): string {
  if (!isFiniteNumber(unixMs)) return UNAVAILABLE_TEXT
  const date = new Date(unixMs)
  if (Number.isNaN(date.getTime())) return UNAVAILABLE_TEXT
  const pad = (n: number): string => String(n).padStart(2, '0')
  return `${date.getFullYear()}-${pad(date.getMonth() + 1)}-${pad(date.getDate())} `
    + `${pad(date.getHours())}:${pad(date.getMinutes())}:${pad(date.getSeconds())}`
}

/**
 * 墙钟时刻（Unix 毫秒 → `HH:MM:SS`；与参考时刻不是同一天时带 `MM-DD`，#430）。
 *
 * 主机条的状态槽是「更新于 …」：日常盯盘只关心今天几点几分几秒，日期是噪声；而页面跨夜常开时
 * 只给时分秒会让人误读成今天——所以只在跨日时补 `MM-DD`。参考时刻由调用方给（组件里是每秒
 * 推进的 `nowMs`），本函数不读系统时钟，便于单测固定时间点。
 */
export function formatClockTime(unixMs: number | null | undefined, referenceNowMs: number): string {
  if (!isFiniteNumber(unixMs) || !isFiniteNumber(referenceNowMs)) return UNAVAILABLE_TEXT
  const date = new Date(unixMs)
  if (Number.isNaN(date.getTime())) return UNAVAILABLE_TEXT
  const now = new Date(referenceNowMs)
  const pad = (n: number): string => String(n).padStart(2, '0')
  const clock = `${pad(date.getHours())}:${pad(date.getMinutes())}:${pad(date.getSeconds())}`
  const sameDay = date.getFullYear() === now.getFullYear()
    && date.getMonth() === now.getMonth()
    && date.getDate() === now.getDate()
  return sameDay ? clock : `${pad(date.getMonth() + 1)}-${pad(date.getDate())} ${clock}`
}
