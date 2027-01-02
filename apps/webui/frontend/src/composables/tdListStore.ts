/**
 * 交易数据的**有界列表 store 工厂**（契约 rest §2.9、契约 webui-ws §2.5/§5，ADR 0043 决策 7）。
 *
 * 为什么是工厂：委托与成交在协议上是**同一能力的两份配置**——同一份 REST 信封
 * （契约 rest §2.9.2）、同一套合并/重置/降级义务（契约 webui-ws §5 第 7–13 条），差别只有
 * 端点、WS 事件名、业务键与合并纯函数。`createTdListStore` 是这份行为的**唯一实现**
 * （#248 设计 §4.1 / 冻结取舍 5：禁止把委托 store 复制一份改成成交）。
 *
 * 行为边界（与委托列表落地时逐条对齐，勿在其中任一侧单独改语义）：
 * - **REST 是基线唯一来源**：首屏 + 滚动游标分页；`snapshot` / `td_recent` 都不能替代基线
 *   （契约 webui-ws §5 第 7 条）。
 * - **WS 只承载增量**：按业务键去重 + 同键 `seq` 大者胜，按 `sort_key` 字符串降序插入
 *   （不是简单前插），约 10Hz 批量合并（§5 第 8/9 条）。
 * - **有界窗口**：内存上限 `config.capacity` 行，超出丢最旧（ADR 0043 决策 7）；
 *   淘汰后向上滚动从首页重拉基线。
 * - **重置触发**：日切 / `data_changed{scope:"td"}` / 重连（td_recent 到达）/ 同账户 seq 回退
 *   → 清空 + 丢游标从首页重拉（§5 第 8/10 条）。
 * - **按账户清行**：`clearAccount` 立即移除该账户的残留行 / seq 水位 / 在线集合与筛选项
 *   （账户登出、删除、会话失效；ADR 0079 决策 2 补全面）。清行不是基线重置：不宣告空态、
 *   不触发重拉、不作废在途响应（旧快照的写回在写回处过滤）。
 * - **降级**：`available:false` 时进降级态 + 退避重试，绝不用 0 冒充数据（§5 第 13 条）。
- **服务端排序查询参数**（#1371，契约 rest §2.9.2）：`setSortQuery` 把 `sort`/`dir` 并入 fetch
  查询参数并（默认）作为新查询作用域重拉首页；缺省不设时请求形状与既有逐字节一致。
 */
import { computed, ref } from 'vue'
import type { ComputedRef, Ref } from 'vue'
import { tdListAllAccountsSelected, tdListEffectiveAccounts } from './tdListTab'
import type { TdDegradedReason, TdMarketReason, TdRecentPayload } from '@/types/api'
// 注意 `tdListTab` 对本文件只有 `import type`（编译期擦除），本处是它反过来 import 本文件的
// 唯一 value 依赖，因此**不构成运行时循环依赖**（#750）。

/** 交易列表行的共同字段（契约 rest §2.9.3：委托行与成交行共有） */
export interface TdListRow {
  account_id: string
  /** 交易日 YYYYMMDD */
  date: string
  /** 不透明版本号：合并用，不显示、不参与业务（契约 rest §2.9.6） */
  seq: number
  /** 排序键：字符串降序 = 列表顺序（契约 rest §2.9.6） */
  sort_key: string
}

/** 首屏/每页行数（契约 rest §2.9.2 limit 默认 200） */
export const TD_LIST_PAGE_SIZE = 200

/** 有界窗口容量（ADR 0043 决策 7 建议 2000；组件与测试从 store 取，单一常量来源） */
export const TD_LIST_WINDOW_CAPACITY = 2000

/** 距列表底部多少行开始预取下一页（工厂内部参数，无外部消费者 → 不导出） */
const TD_LIST_PREFETCH_THRESHOLD = 30

/** 批量合并间隔：约 10Hz（ADR 0043 决策 7；定时器可注入以便测试） */
export const TD_BATCH_INTERVAL_MS = 100

/** 降级重试基准延迟（指数退避：2s / 4s / 8s …） */
export const TD_RETRY_BASE_DELAY_MS = 2_000

/** 降级重试延迟上限（7×24 下不无限拉长，恢复要快） */
export const TD_RETRY_MAX_DELAY_MS = 30_000

/** 批量合并调度器（可注入：测试用可控回调替代浏览器定时器） */
export interface TdBatchScheduler {
  set(callback: () => void): unknown
  clear(handle: unknown): void
}

const defaultBatchScheduler: TdBatchScheduler = {
  set: callback => setTimeout(callback, TD_BATCH_INTERVAL_MS),
  clear: handle => clearTimeout(handle as ReturnType<typeof setTimeout>),
}

let batchScheduler: TdBatchScheduler = defaultBatchScheduler

/** 测试专用：注入批量调度器（生产路径使用默认 setTimeout） */
export function __setTdBatchSchedulerForTests(scheduler: TdBatchScheduler): void {
  batchScheduler = scheduler
}

/** 测试专用：恢复默认批量调度器 */
export function __resetTdBatchSchedulerForTests(): void {
  batchScheduler = defaultBatchScheduler
}

/**
 * 列表查询参数（委托与成交同形，契约 rest §2.9.2）。
 * 前端不做静默钳制：limit 越界/非整数由服务端回 400。
 */
export interface TdListQuery {
  limit?: number
  cursor?: string
  /**
   * 交易日 YYYYMMDD（#737，契约 rest §2.9.2）：缺省 = 服务端当前交易日（实时口径）。
   * **条件展开**：实时 store 不注入作用域时请求里不得出现该键（既有请求形状断言依赖）。
   */
  date?: string
  accounts?: string[]
}

/**
 * 可选的列表行排序查询参数（#1371；契约 rest §2.9.2「行排序」）：`sort` = 服务端白名单列名
 * （缺省 / 空串 = 默认行序，请求里不出现该键）；`dir` = `asc` / `desc`，仅在给出 `sort` 时生效。
 * 类型单源在本文件：`api/td.ts` 的 `TdSortedListQuery` 是它的别名，`setSortQuery` 的 fetch
 * 透传也用它。
 */
export interface TdListSortQuery {
  sort?: string
  dir?: 'asc' | 'desc'
}

/** 列表 fetch 实际收到的查询参数：基础查询 + 可选行排序（`setSortQuery` 注入，缺省不出现排序键） */
export type TdListSortedQuery = TdListQuery & TdListSortQuery

/**
 * 查询作用域（#737 预先行）：可注入的「交易日 + 账户选项全集」。
 *
 * - `date` 缺省（null/undefined）→ 请求不带 `date`，即实时口径（服务端当前交易日）；
 * - `accounts` 缺省（null/undefined）→ 选项全集回落信封 `online_accounts`（实时口径）；
 * - `accounts` 为数组（**含空数组**）→ 用注入集合作为选项全集，不与在线集合求交
 *   （历史口径：可查询已删除/离线账户）。
 *
 * 实时 store（`stores/tdOrders.ts` / `stores/tdTrades.ts`）不传 scope，行为与 #737 前一致。
 */
export interface TdListScope {
  date?: string | null
  accounts?: string[] | null
}

/** 列表响应信封（委托与成交同形，契约 rest §2.9.2/§2.9.8） */
export type TdListResponse<Row> =
  | {
      available: true
      /** 可选：行情库不可用时出现，只降精度（契约 rest §2.9.8） */
      market_reason?: TdMarketReason
      trading_day: string | null
      online_accounts: string[]
      items: Row[]
      next_cursor: string | null
    }
  | { available: false; reason: TdDegradedReason }

/** WS 事件名（`td_recent` 补发事件与实时事件同名，契约 webui-ws §2.5） */
export type TdListEventType = 'td_order_report' | 'td_trade_report'

/** 有界列表 store 的配置：同一份能力的端点/事件/键差异（#248 设计 §4.1） */
export interface TdListStoreConfig<Row extends TdListRow> {
  /** 拉取一页（注入 tdApi 方法；#1371 起含 `setSortQuery` 注入的 `sort`/`dir`） */
  fetch: (query: TdListSortedQuery) => Promise<TdListResponse<Row>>
  /**
   * WS 事件 type（td_recent 事件与实时事件同名）。
   * **可选**（#737）：缺省 = 本实例不消费任何 WS 事件（历史直查实例），
   * `applyRowEvent` / `applyRecent` 直接 no-op。
   */
  eventType?: TdListEventType
  /** 业务键（契约 rest §2.9.6）：委托 = order_id；成交 = account|date|exchange|trade_id */
  keyOf: (row: Row) => string | number
  /** 有界窗口容量 */
  capacity: number
  /** 查询作用域（#737）：历史实例注入；缺省 = 实时口径（信封 online_accounts + 当前交易日） */
  scope?: Ref<TdListScope>
  /**
   * REST 页合并是否保留源顺序（#1370 游标分页表服务端排序）：为 true 时 `loadFirstPage` /
   * `loadMore` 不按 `sort_key` 重排（existing 行保位，新行按 incoming 顺序追加；仍按 keyOf 去重、
   * seq 大者胜与容量截断取前 capacity 行）。缺省 false = 既有 `sort_key` 降序语义逐字节不变。
   * 仅约束 REST 首页 / 翻页合并；WS `ingest` 合并仍按 `sort_key`（历史排序页不消费 WS）。
   */
  preserveOrder?: () => boolean
}

/** 有界列表 store 的公开面（委托与成交 store 都是它的包装） */
export interface TdListStoreApi<Row extends TdListRow> {
  rows: Ref<Row[]>
  tradingDay: Ref<string | null>
  onlineAccounts: Ref<string[]>
  accountFilter: Ref<Set<string>>
  nextCursor: Ref<string | null>
  loading: Ref<boolean>
  loadingMore: Ref<boolean>
  initialized: Ref<boolean>
  error: Ref<string | null>
  available: Ref<boolean>
  degradedReason: Ref<TdDegradedReason | null>
  degradedText: ComputedRef<string>
  /** 行情库不可用原因（可选字段 `market_reason`；只降精度、不降 available） */
  marketReason: Ref<TdMarketReason | null>
  /** 行情库不可用的轻提示文案（空串 = 无需提示） */
  marketHintText: ComputedRef<string>
  windowTruncated: Ref<boolean>
  atTop: Ref<boolean>
  newCount: Ref<number>
  allAccountsSelected: ComputedRef<boolean>
  effectiveAccounts: ComputedRef<string[]>
  /** 账户筛选的选项全集（#737）：注入集合优先，未注入回落 `onlineAccounts` */
  accountOptions: ComputedRef<string[]>
  /** 当前查询交易日（#737）：null = 实时口径（服务端当前交易日） */
  queryDate: ComputedRef<string | null>
  isEmpty: ComputedRef<boolean>
  /** 设置查询作用域并（默认）丢弃游标从首页重拉（#737：切日期/切账户集） */
  setScope: (next: TdListScope, opts?: { reload?: boolean }) => Promise<void>
  /**
   * 设置服务端行排序查询参数（#1371；契约 rest §2.9.2：排序纳入查询作用域）。写入后由首页 /
   * 翻页 fetch 合并进查询参数（无 `sort` 时不出现任何排序键）；默认重拉：参数实际变化时清旧行、
   * 丢游标从首页重拉（`sort` 切换 = 新作用域）；`reload:false` 只改状态（调用方随后自行 `init()`），
   * 同值不重复重拉。
   */
  setSortQuery: (query: TdListSortQuery, opts?: { reload?: boolean }) => Promise<void>
  init: () => Promise<void>
  resetAndReload: (seed?: Row[]) => Promise<void>
  /**
   * 按账户即时清行（#749 / ADR 0079 决策 2）：账户离开在线集合后立刻移除它的残留行，
   * 不等下一次 `data_changed{scope:"td"}` → reset + 重拉。空串 = no-op（幂等）。
   */
  clearAccount: (accountId: string) => void
  applyRowEvent: (row: Row) => void
  applyRecent: (payload: TdRecentLike | undefined) => void
  handleDataChanged: (scope: string) => Promise<void>
  setAccountFilter: (accounts: string[]) => Promise<void>
  selectAllAccounts: () => Promise<void>
  prefetchIfNeeded: (visibleEndIndex: number) => void
  prefetchNearTop: (firstVisibleIndex: number) => void
  setAtTop: (value: boolean) => void
  clearNewCount: () => void
  dispose: () => void
}

/** `td_recent` 载荷（类型真源 = schema 生成物的 `TdRecentPayload`，此处不另写形状） */
type TdRecentLike = TdRecentPayload

/**
 * store 在**组件/调用方**看到的形态：Pinia setup store 会把 ref 解包成普通值
 * （`rows` 从 `Ref<Row[]>` 变 `Row[]`）。由 {@link TdListStoreApi} 派生而非手写第二份，
 * 保证「工厂返回的字段」与「tab 消费的字段」永远同源。
 */
export type TdListStoreView<Row extends TdListRow = TdListRow> = {
  [K in keyof TdListStoreApi<Row>]:
    TdListStoreApi<Row>[K] extends Ref<infer V> ? V : TdListStoreApi<Row>[K]
}

/** 降级重试延迟（指数退避：base × 2^attempt，封顶 max）——三类交易列表共用同一口径 */
export function tdRetryDelay(attempt: number): number {
  return Math.min(TD_RETRY_MAX_DELAY_MS, TD_RETRY_BASE_DELAY_MS * 2 ** attempt)
}

/**
 * 降级重试定时器（**唯一实现**）：委托/成交（本工厂内）与持仓、资金（独立 store）共用。
 *
 * 持仓/资金 store 不复用 `createTdListStore`（它是绝对态、无 `sort_key`，见
 * `stores/tdPositions.ts` / `stores/tdTradingAccounts.ts` 文件头），但「交易库读不了时按指数
 * 退避重试」是同一个行为（契约 webui-ws §5 第 13 条）——各写一份退避，改一处忘另一处就会
 * 出现同一时刻多个面板用不同节奏重试。因此把定时器本身抽出来共用。
 *
 * 生命周期（卸载只停流量、挂载重新武装）：`dispose()` 停用后定时器拒绝 `schedule`，
 * 只有 `reset()` 能重新武装；页面卸载时 `dispose()`、重新挂载时 `init()` → `reset()`。
 * 若遗漏 `reset()`，卸载再挂载后的降级将不再退避重试（只剩 `data_changed` 兜底）。
 */
export interface TdRetryTimer {
  /** 安排下一次重试（`attempt` 为已尝试次数，0 = 首次失败）；重复调用重置计时 */
  schedule(attempt: number, task: () => void): void
  /** 取消待执行的重试（可用/成功时调用） */
  clear(): void
  /** 取消挂起计时并停用：直到 {@link reset} 前拒绝新计时（store 卸载时调用） */
  dispose(): void
  /**
   * 重新武装：清除停用标志并取消一切挂起计时（store 重新挂载的 `init()` 调用）。
   * 先取消挂起计时是为了不留下「上一生命周期遗留的重试 + 本生命周期的新重试」两份定时器。
   */
  reset(): void
}

export function createTdRetryTimer(): TdRetryTimer {
  let handle: ReturnType<typeof setTimeout> | null = null
  let disposed = false

  function clear(): void {
    if (handle !== null) {
      clearTimeout(handle)
      handle = null
    }
  }

  return {
    schedule(attempt: number, task: () => void): void {
      if (disposed) return
      clear()
      handle = setTimeout(() => {
        handle = null
        task()
      }, tdRetryDelay(attempt))
    },
    clear,
    dispose(): void {
      disposed = true
      clear()
    },
    reset(): void {
      disposed = false
      clear()
    },
  }
}

/** 降级原因文案（契约 rest §2.9.8 的 reason 取值 → 用户可读中文） */
export const TD_DEGRADED_REASON_TEXT: Record<TdDegradedReason, string> = {
  not_found: '交易库尚未建立',
  schema_mismatch: '交易库版本与当前程序不符',
  open_failed: '交易库打开失败',
  busy: '交易库繁忙',
  query_failed: '交易数据查询失败',
}

/** 行情库不可用原因文案（契约 rest §2.9.8 的 `market_reason`；只降精度、不降列表可用性） */
export const TD_MARKET_REASON_TEXT: Record<TdMarketReason, string> = {
  not_found: '行情库尚未建立',
  schema_mismatch: '行情库版本与当前程序不符',
  open_failed: '行情库打开失败',
  busy: '行情库繁忙',
}

/**
 * 行情库不可用的**轻提示**文案（契约 rest §2.9.8 / webui-ws §5 第 13 条）。
 *
 * **这不是降级**：`available` 仍为 true、列表照常渲染，只有 `price_decimals` 走了「按价格自身
 * 小数位」的兜底。所以文案只说「精度可能不准」，绝不能说成「数据不可用」——把精度降级描述成
 * 功能降级会让操作者以为看不到委托，而那正是最需要看到列表的时候。也不进退避重试：
 * 重试没有意义（列表本身是好的），刷新列表自然会重新取一次 `price_tick`。
 */
export function tdMarketHintText(reason: TdMarketReason | null): string {
  const detail = reason ? TD_MARKET_REASON_TEXT[reason] : '未知原因'
  return `行情库不可用（${detail}），价格小数位按价格本身推断，可能有偏差`
}

/**
 * 列表可用时的精度轻提示文案（空串 = 无需提示）——**唯一实现**，委托/成交工厂与持仓 store 共用。
 *
 * 三条规则只写这一处：① 交易库降级时不叠加（那时降级条已说明一切）；② 无 reason 不出提示；
 * ③ 有 reason 才出轻提示。各 store 各写一遍，改一处忘另一处就会出现两个面板对同一故障
 * 一个提示、一个不提示。
 *
 * @param available 该 store 的 `available`（交易库是否可读）
 * @param reason    信封的可选字段 `market_reason`
 */
export function tdMarketHintFor(
  available: boolean,
  reason: TdMarketReason | null,
): string {
  if (!available || reason === null) return ''
  return tdMarketHintText(reason)
}

/**
 * 统一降级提示文案（契约 webui-ws §5 第 13 条：降级展示统一提示、按退避重试、不用 0 冒充数据）。
 *
 * 导出给**持仓** store 共用：持仓与委托/成交是不同的 store（绝对态 vs 追加流），但同一个
 * 交易库失败原因必须给出同一句话，否则同一时刻两份面板会描述成两种故障。文案只有一个来源。
 */
export function tdDegradedText(reason: TdDegradedReason | null): string {
  const detail = reason ? TD_DEGRADED_REASON_TEXT[reason] : '未知原因'
  return `交易数据暂不可用（${detail}），正在自动重试`
}

/**
 * 有界列表合并（委托与成交的**唯一实现**，契约 webui-ws §5 第 8/9 条 + ADR 0043 决策 7）。
 *
 * 1. 业务键（`keyOf`）去重：同键只在 `seq` **更大**时覆盖（重复/乱序无害）；
 * 2. 缺省（`preserveOrder=false`）：按 `sort_key` 字符串降序重排——一次排序而非逐行 splice
 *    （10Hz 批量合并下更省）；`preserveOrder=true`（#1370 游标分页表服务端排序）：**保留源顺序**
 *    ——existing 行保持原位（同键 seq 大者胜覆盖仍保位）、新行按 incoming 顺序追加；
 * 3. 结果按 `capacity` 截断：缺省丢弃 `sort_key` 最小的行（= 最旧，列表尾部）；`preserveOrder=true`
 *    保留前 `capacity` 行（= 服务端返回的头部，不按 sort_key 淘汰）。
 *
 * 业务键的组成是委托与成交**唯一**的合并差异（委托 = order_id，成交 =
 * account|date|exchange|trade_id），因此它只出现在 `keyOf` 里，合并算法本身只有这一份。
 *
 * `sort_key` 相同时按业务键降序兜底（契约禁止解析 sort_key 结构，这里只比较值）；
 * 兜底按 `keyOf` 的返回类型分派：number 走数值降序（委托的 `order_id`）、string 走字典降序
 * （成交的复合键），与两份配置此前的行为逐一等价。
 *
 * 纯函数：不修改 `existing` / `incoming`。
 */
export function mergeTdRows<Row extends TdListRow>(
  existing: readonly Row[],
  incoming: readonly Row[],
  capacity: number,
  keyOf: (row: Row) => string | number,
  preserveOrder = false,
): Row[] {
  if (incoming.length === 0) return existing.slice()
  const byKey = new Map<string | number, Row>()
  for (const row of existing) byKey.set(keyOf(row), row)
  for (const row of incoming) {
    const key = keyOf(row)
    const current = byKey.get(key)
    // 同键 seq 大者胜；相等视为重复消息（保留先到的，两者等价）
    if (!current || row.seq > current.seq) byKey.set(key, row)
  }
  const merged = Array.from(byKey.values())
  if (!preserveOrder) {
    merged.sort((a, b) => {
      // 字符串降序（首项最大）
      if (a.sort_key !== b.sort_key) return a.sort_key > b.sort_key ? -1 : 1
      // 同 sort_key：按业务键降序兜底，保证顺序稳定可测
      const keyA = keyOf(a)
      const keyB = keyOf(b)
      if (typeof keyA === 'number' && typeof keyB === 'number') return keyB - keyA
      return String(keyA) > String(keyB) ? -1 : String(keyA) < String(keyB) ? 1 : 0
    })
  }
  return merged.length > capacity ? merged.slice(0, capacity) : merged
}

/**
 * 创建一份有界列表 store 的行为实现（Pinia setup store 的函数体）。
 *
 * 返回的是**普通对象**（refs + 函数）：由 `stores/tdOrders.ts` / `stores/tdTrades.ts`
 * 直接交给 `defineStore` 的 setup 回调，从而复用同一实现、各自持有独立单例。
 */
export function createTdListStore<Row extends TdListRow>(
  config: TdListStoreConfig<Row>,
): TdListStoreApi<Row> {
  const { fetch, eventType, keyOf, capacity, scope } = config
  /** REST 排序页的源顺序开关（#1370）；缺省恒 false = 既有 sort_key 降序合并 */
  const preserveSourceOrder = config.preserveOrder ?? ((): boolean => false)
  /** 服务端行排序查询参数（#1371；契约 rest §2.9.2）：缺省空对象 = 请求不带 sort / dir */
  const sortQuery = ref<TdListSortQuery>({})

  // === 列表数据 ===
  /** 有界窗口内的行（缺省按 sort_key 字符串降序：索引 0 最新；`preserveOrder` 开启时保持服务端返回的源顺序，索引 0 为首行） */
  const rows = ref<Row[]>([]) as Ref<Row[]>
  /** 列表作用域的当前交易日；null = 无在线账户（契约 rest §2.9.1） */
  const tradingDay = ref<string | null>(null)
  /**
   * 在线（Ready）账户集合（信封 `online_accounts` 镜像，契约 webui-ws §5 第 11 条）。
   * #737：未注入作用域时它兼任账户筛选选项全集；注入 `scope.accounts` 后只作信封镜像保留。
   */
  const onlineAccounts = ref<string[]>([])
  /** 用户选中的账户（默认全选；空 Set = 未筛选但无在线账户） */
  const accountFilter = ref<Set<string>>(new Set())

  // === 分页/加载 ===
  const nextCursor = ref<string | null>(null)
  const loading = ref(false)
  const loadingMore = ref(false)
  const initialized = ref(false)
  const error = ref<string | null>(null)
  const windowTruncated = ref(false)

  // === 降级 ===
  const available = ref(true)
  const degradedReason = ref<TdDegradedReason | null>(null)
  /** 行情库不可用原因（可选字段 `market_reason`）：只降精度、不降 `available`，见 marketHintText */
  const marketReason = ref<TdMarketReason | null>(null)

  // === 新数据气泡 ===
  const atTop = ref(true)
  const newCount = ref(0)

  // === 内部状态（非响应式）===
  /** 每个账户已见过的最大 seq（同账户 seq 回退 = 数据重置） */
  let maxSeqByAccount = new Map<string, number>()
  /** 是否由用户改过筛选（未改过时账户变化自动全选） */
  let filterTouched = false
  /** 待批量合并的 WS 增量 */
  let pendingRows: Row[] = []
  let pendingKeys = new Set<string | number>()
  let batchHandle: unknown = null
  /** 降级重试定时器（与持仓/资金 store 共用 `createTdRetryTimer`，退避口径唯一；dispose 后由 init 重新武装） */
  const retryTimer = createTdRetryTimer()
  let retryAttempt = 0
  let disposed = false
  /**
   * 请求代次（#737）：每次清空/重置递增。`loadFirstPage` / `loadMore` 在 `await` 后比对代次，
   * 代次已变（快速切日期/切账户触发的新一轮重置）就丢弃旧响应——否则旧日期的响应会覆盖
   * 新日期的列表，或把旧游标写回（后到者覆盖 ≠ 最新作用域胜）。
   */
  let scopeEpoch = 0
  /**
   * 清除序号（#749）：`clearAccount` 每次递增。请求发出时留一份快照（`clearSeqAtRequest`），
   * 写回时与「该账户最后一次被清除的序号」比较——`快照 < 清除序号` 即「这个响应是清除之前
   * 发出的陈旧快照」，必须丢掉该账户的行，否则在途首页/翻页响应会把刚清掉的账户又挂回列表。
   *
   * 为什么只抑制「清除前发出的响应」而不做整段式抑制：清除之后到达的 WS 增量是**新**事实
   * （重登后柜台开始回报），整段抑制会连带吃掉这些新行；而水位已随行清除，重登后的小 seq
   * 新业务键也不会再被误判成数据重置——两者合起来既堵住复活、又不误伤重登。
   */
  const clearedAtSeq = new Map<string, number>()
  /** 清除序号：单调递增；与请求发出时的快照比较，判定响应是「清除前发出」还是「清除后发出」 */
  let clearSeq = 0

  // === 派生状态 ===
  /**
   * 账户筛选的**选项全集**（#737）：注入的 `scope.accounts`（数组，含空数组）优先；
   * 未注入则回落信封 `online_accounts`（实时口径，与 #737 前完全一致）。
   */
  const optionIds = computed<string[]>(() => {
    const injected = scope?.value.accounts
    if (Array.isArray(injected)) return injected
    return onlineAccounts.value
  })

  /** 历史实例的查询交易日；null = 实时口径（服务端当前交易日） */
  const queryDate = computed<string | null>(() => scope?.value.date ?? null)

  /** 账户筛选选项（供 `tdListTab` 的按钮文案/选项列表读取；实时口径等价于 onlineAccounts） */
  const accountOptions = computed<string[]>(() => optionIds.value)

  /**
   * 筛选后实际参与查询的账户（与选项全集求交；空数组 = 全选 → 不传 accounts）。
   *
   * #750 收敛：判定本身在 `tdListTab` 的 {@link tdListEffectiveAccounts}（历史 tab 适配器
   * 共用同一份），这里只保留响应式包装。
   */
  const effectiveAccounts = computed<string[]>(
    () => tdListEffectiveAccounts(optionIds.value, accountFilter.value, filterTouched))

  /**
   * 是否全选（决定请求是否省略 accounts 参数）。
   * 空筛选等价于全选：契约 rest §2.9.2 缺省 = 全部在线账户，两者不能出现「UI 说筛了、
   * 请求却没带」的分裂状态。
   *
   * #750 收敛：判定本身在 `tdListTab` 的 {@link tdListAllAccountsSelected}。
   */
  const allAccountsSelected = computed<boolean>(
    () => tdListAllAccountsSelected(optionIds.value, effectiveAccounts.value))

  /**
   * 是否「无数据」空态：**成功**读到基线且列表为空。
   * 降级与请求失败都不是「无数据」——它们是不同的结论，不能让用户误以为当天没有记录
   * （契约 webui-ws §5 第 13 条：不用假数据/假空态冒充）。
   */
  const isEmpty = computed<boolean>(
    () => available.value && error.value === null && rows.value.length === 0)

  /** 降级提示文案（可用时为空串；统一降级提示条的唯一文案来源） */
  const degradedText = computed<string>(() => {
    if (available.value) return ''
    return tdDegradedText(degradedReason.value)
  })

  /**
   * 行情库不可用的**轻提示**文案（列表可用时才有内容；交易库降级时复用降级条、不叠加）。
   * 契约 rest §2.9.8：行情库不可用只让 `price_decimals` 走兜底，列表照常渲染。
   */
  const marketHintText = computed<string>(() => tdMarketHintFor(available.value, marketReason.value))

  /** 请求用的 accounts 参数：全选时 undefined（契约 rest §2.9.2 缺省 = 全部在线账户） */
  function accountsParam(): string[] | undefined {
    if (allAccountsSelected.value) return undefined
    return effectiveAccounts.value
  }

  /** 新一天的交易日是否比当前更新（日切判定：date 为 "YYYYMMDD" 字符串，可直接比较） */
  function isNewTradingDay(date: string): boolean {
    return tradingDay.value !== null && date > tradingDay.value
  }

  /** 上一交易日的迟到行（日切后旧日数据不得混入，契约 webui-ws §5 第 10 条） */
  function isStaleTradingDay(date: string): boolean {
    return tradingDay.value !== null && date < tradingDay.value
  }

  function rebuildMaxSeq(): void {
    const map = new Map<string, number>()
    for (const row of rows.value) {
      const current = map.get(row.account_id)
      if (current === undefined || row.seq > current) map.set(row.account_id, row.seq)
    }
    maxSeqByAccount = map
  }

  /** 清空列表与游标（重置触发共用；不发起请求） */
  function clearList(): void {
    // 代次递增：在途响应（旧作用域）从此作废（#737）
    scopeEpoch += 1
    // 重置 = 从头重拉权威基线：清除记录随之作废（在途旧响应已被上面的代次守卫整体丢弃，
    // 不需要再靠清除记录兜底）。`clearSeq` 保持单调：它只与请求发出时的快照比较，
    // 回绕会让「重置前发出、重置后返回」的响应被误判成有效。
    clearedAtSeq.clear()
    rows.value = []
    nextCursor.value = null
    windowTruncated.value = false
    newCount.value = 0
    pendingRows = []
    pendingKeys = new Set()
    maxSeqByAccount = new Map()
    if (batchHandle !== null) {
      batchScheduler.clear(batchHandle)
      batchHandle = null
    }
  }

  function clearRetry(): void {
    retryTimer.clear()
  }

  /**
   * 该账户的这次写回是否仍然有效（#749）：`seqAtRequest` 是请求发出时的 `clearSeq` 快照，
   * 早于该账户最后一次清除即「清除之前发出的陈旧快照」，必须丢弃。
   *
   * 行过滤（{@link dropClearedRows}）与在线集合过滤（{@link settleOnlineAccounts}）共用
   * 这一个谓词——两处各写一份比较会在改判据时漂移。
   */
  function isWriteBackValid(accountId: string, seqAtRequest: number): boolean {
    const clearedAt = clearedAtSeq.get(accountId)
    return clearedAt === undefined || seqAtRequest >= clearedAt
  }

  /** 丢弃写回路径上属于「已清除账户」的**陈旧**行（#749；REST 响应 / td_recent 种子共用） */
  function dropClearedRows(incoming: Row[], seqAtRequest: number): Row[] {
    if (clearedAtSeq.size === 0) return incoming
    return incoming.filter(row => isWriteBackValid(row.account_id, seqAtRequest))
  }

  /**
   * 清理写回路径上的在线账户集合（#749）：清除之前发出的陈旧快照里仍列着已被清除的账户，
   * 不得把它塞回 `onlineAccounts`（否则筛选全集/空态判定又把它算成在线）。
   */
  function settleOnlineAccounts(accountIds: string[], seqAtRequest: number): string[] {
    if (clearedAtSeq.size === 0) return accountIds
    return accountIds.filter(accountId => isWriteBackValid(accountId, seqAtRequest))
  }

  /**
   * 按账户即时清行（#749 / ADR 0079 决策 2 补全面）：账户**离开在线集合**后立刻移除它的残留行，
   * 不等下一次 `data_changed{scope:"td"}` → reset + 重拉。
   *
   * 语义与持仓 / 资金 store 的既有 `clearAccount` 对齐，但列表 store 多一层「写回」义务：
   * - 只清该账户的行，其它账户与 `tradingDay` 不动；空串直接 no-op（幂等）；
   * - 清该账户的 seq 水位——否则重登后 seq 从小值重启，新业务键比旧水位小，会被 `ingest`
   *   误判成「数据重置」而整表重拉（水位重登后由基线重建）；
   * - `onlineAccounts` / `accountFilter` 同步收窄，保持筛选状态机自洽；
   * - **不**动 `initialized` / `tradingDay` / `error` / `available` / `degradedReason`：
   *   清行是账户集合变化，不是基线重置，不得借此宣告「无数据」（沿用 #736 的既有约定）；
   * - **不**递增 `scopeEpoch`、不取消在途请求（清行不是作用域切换）：清除**之前**发出的
   *   首页 / 翻页响应在写回处按 `clearedAtSeq` 快照过滤，该账户的陈旧行不会复活；清除
   *   **之后**到达的 WS 增量是新事实，照常写回（与持仓 / 资金 `clearAccount` 的语义一致）。
   *
   * 刻意**不** gate 在 `initialized` 上：未初始化时 store 里也可能已有 WS 增量行（单例
   * store 在页面卸载期间仍收帧），清理路径必须总是安全且幂等。
   */
  function clearAccount(accountId: string): void {
    if (accountId === '') return
    clearSeq += 1
    clearedAtSeq.set(accountId, clearSeq)
    rows.value = rows.value.filter(row => row.account_id !== accountId)
    // 水位必须一起清（否则重登的小 seq 新业务键会被判成数据重置）
    maxSeqByAccount.delete(accountId)
    // 已入队但尚未批量刷新的增量同样不得写回（它们早于本次清除）
    if (pendingRows.length > 0) {
      pendingRows = pendingRows.filter(row => row.account_id !== accountId)
      pendingKeys = new Set(pendingRows.map(row => keyOf(row)))
    }
    if (onlineAccounts.value.includes(accountId)) {
      onlineAccounts.value = onlineAccounts.value.filter(account => account !== accountId)
    }
    if (accountFilter.value.has(accountId)) {
      const next = new Set(accountFilter.value)
      next.delete(accountId)
      accountFilter.value = next
    }
  }

  function scheduleRetry(): void {
    if (disposed) return
    retryTimer.schedule(retryAttempt, () => {
      void loadFirstPage(false)
    })
    retryAttempt += 1
  }

  /**
   * 拉首页（`reset=true` 时先清空：日切 / data_changed / 重连 / 筛选变化的统一入口）。
   *
   * 响应判别：`available:false` 是**降级**（契约 rest §2.9.8），不是错误页——进降级态并退避重试；
   * HTTP 失败只记 error、保留已有行（不把列表清成假空态）。
   */
  async function loadFirstPage(reset: boolean, seed: Row[] = []): Promise<void> {
    if (disposed) return
    if (reset) clearList()
    const epoch = scopeEpoch
    // 清除序号快照（#749）：清除之前发出的响应不得让被清账户的行复活
    const clearSeqAtRequest = clearSeq
    // 作用域交易日（#737）：null/undefined 时**不出现 date 键**（实时请求形状不得变化）
    const date = scope?.value.date ?? null
    loading.value = true
    try {
      const response = await fetch({
        limit: TD_LIST_PAGE_SIZE,
        ...(date ? { date } : {}),
        accounts: accountsParam(),
        ...sortQuery.value,
      })
      // 请求在途时页面被卸载（dispose）或作用域已被新一轮重置（切日期）：丢弃响应，
      // 不让旧作用域的响应覆盖新作用域的状态（#737 请求代次守卫）
      if (disposed || epoch !== scopeEpoch) return
      if (response.available === false) {
        available.value = false
        degradedReason.value = response.reason
        scheduleRetry()
        return
      }
      available.value = true
      degradedReason.value = null
      retryAttempt = 0
      clearRetry()
      error.value = null
      // 可选字段：行情库不可用只降精度（契约 rest §2.9.8），缺席 = 行情库可用
      marketReason.value = response.market_reason ?? null
      tradingDay.value = response.trading_day
      // 在线集合不得被「清除之前发出的陈旧快照」塞回已清除账户（#749）
      onlineAccounts.value = settleOnlineAccounts(response.online_accounts, clearSeqAtRequest)
      if (!filterTouched) accountFilter.value = new Set(optionIds.value)
      nextCursor.value = response.next_cursor
      windowTruncated.value = false
      // REST 基线与已有行合并：同键 seq 大者胜（异步持久化窗口内 WS 行可能更新）。
      // seed = 建连补发事件（td_recent）：与基线走同一合并规则，同键 seq 大者胜——
      // 补发的旧行若基线已有更新版本，会被基线的 seq 覆盖，不会写回旧状态。
      // #749：清除之前发出的响应里该账户的行不写回（不递增 scopeEpoch，靠快照比对兜底）。
      const incoming = dropClearedRows(
        seed.length > 0 ? [...response.items, ...seed] : response.items, clearSeqAtRequest)
      rows.value = mergeTdRows(rows.value, incoming, capacity, keyOf, preserveSourceOrder())
      rebuildMaxSeq()
    } catch (e) {
      if (disposed || epoch !== scopeEpoch) return
      error.value = e instanceof Error ? e.message : String(e)
      // 交易库不可读之外的失败同样按退避重试（dzweb 重启/网络抖动）
      scheduleRetry()
    } finally {
      // 旧代次的 finally 不得把新作用域的 loading 关掉（否则 UI 提前显示「加载完」）
      if (!disposed && epoch === scopeEpoch) {
        loading.value = false
        initialized.value = true
      }
    }
  }

  /** 拉下一页（游标分页，禁 OFFSET；契约 rest §2.9.2） */
  async function loadMore(): Promise<void> {
    if (disposed || loading.value || loadingMore.value || !nextCursor.value) return
    const epoch = scopeEpoch
    // 清除序号快照（#749）：与 loadFirstPage 同一判据（清除前发出的响应不得复活被清账户）
    const clearSeqAtRequest = clearSeq
    const date = scope?.value.date ?? null
    loadingMore.value = true
    try {
      const response = await fetch({
        limit: TD_LIST_PAGE_SIZE,
        cursor: nextCursor.value,
        ...(date ? { date } : {}),
        accounts: accountsParam(),
        ...sortQuery.value,
      })
      // 作用域已重置（切日期/切账户）或已卸载：旧游标的响应不得写回（#737）
      if (disposed || epoch !== scopeEpoch) return
      if (response.available === false) {
        available.value = false
        degradedReason.value = response.reason
        scheduleRetry()
        return
      }
      available.value = true
      degradedReason.value = null
      error.value = null
      marketReason.value = response.market_reason ?? null
      tradingDay.value = response.trading_day
      onlineAccounts.value = settleOnlineAccounts(response.online_accounts, clearSeqAtRequest)
      if (!filterTouched) accountFilter.value = new Set(optionIds.value)
      nextCursor.value = response.next_cursor
      rows.value = mergeTdRows(
        rows.value, dropClearedRows(response.items, clearSeqAtRequest), capacity, keyOf,
        preserveSourceOrder())
      rebuildMaxSeq()
    } catch (e) {
      if (disposed || epoch !== scopeEpoch) return
      error.value = e instanceof Error ? e.message : String(e)
    } finally {
      // **无条件**复位：`clearList()`（切日期/切筛选/handleDataChanged）会递增 epoch，
      // 旧游标响应因此被上面的守卫丢弃；但若这里也按 epoch 守卫跳过复位，`loadingMore`
      // 会永久停在 true——之后 `loadMore` / `prefetchIfNeeded` 全部提前返回，分页永久失效。
      // 同一时刻只可能有一个 `loadMore` 在途（入口处 `loadingMore` 守卫），因此无条件复位
      // 不会踩到新一轮翻页的 `loadingMore`。
      loadingMore.value = false
    }
  }

  /**
   * 页面挂载：拉首屏基线 + 初始化筛选。
   *
   * 每次挂载都重拉基线：离开页面期间 WS 增量仍在到达（store 是单例），且可能跨过日切，
   * 旧窗口不可信——重置重拉比"复用上一轮窗口"安全。首次挂载与再次挂载走同一路径。
   *
   * 同时**重新武装退避定时器并把退避档位复位到首档**：`dispose()` 会停用定时器，若不在挂载时
   * `reset()`，卸载再挂载后一旦基线降级就不会再退避重试；而沿用卸载前的 attempt 会让首轮失败
   * 直接跳到更大的退避间隔。两者都违背契约 webui-ws §5 第 13 条的恢复预期。
   */
  async function init(): Promise<void> {
    // dispose 只停流量、不终结 store 生命周期；这里解除停用、重新武装定时器并从首档退避
    disposed = false
    retryTimer.reset()
    retryAttempt = 0
    await resetAndReload()
  }

  /**
   * 重置并重拉：清空 + 丢游标（日切 / data_changed / 重连 / seq 回退）。
   * @param seed 重拉前先并入的补发事件（`td_recent`）：作为基线种子参与同一合并规则，
   *   基线到达后同键 seq 大者胜，不会把旧行写回。
   */
  async function resetAndReload(seed: Row[] = []): Promise<void> {
    await loadFirstPage(true, seed)
  }

  /**
   * 把一批增量合并进窗口（批量刷新的唯一写入点）。
   *
   * 重置判定（契约 webui-ws §5 第 8 条）：
   * - **日切**：新交易日的行 → 本地窗口混了两个交易日的风险，清空重拉；
   * - **seq 回退**：仅对**新业务键**判定。同一业务键的迟到/重复事件属于「重复/乱序无害」，
   *   由合并规则（seq 大者胜）吸收——否则一次重传就会误判成数据重置。
   *
   * 命中重置就整批丢弃并重拉基线：重置意味着本地窗口已不可信。
   */
  function ingest(incoming: Row[], countNew: boolean): boolean {
    if (incoming.length === 0) return false
    // 已知业务键 = 窗口内 + 本轮已并入但尚未刷新的（flushPending 会先清空 pendingRows，
    // 因此这里两个来源即完整）
    const knownKeys = new Set(rows.value.map(row => keyOf(row)))
    for (const key of pendingKeys) knownKeys.add(key)
    let resetNeeded = false
    const accepted: Row[] = []
    for (const row of incoming) {
      if (isNewTradingDay(row.date)) {
        resetNeeded = true
        break
      }
      if (isStaleTradingDay(row.date)) continue
      const seen = maxSeqByAccount.get(row.account_id)
      if (!knownKeys.has(keyOf(row)) && seen !== undefined && row.seq < seen) {
        // 同账户 seq 回退（新业务键却比水位旧）= 数据重置（进程重启/库重置），本地窗口不可信
        resetNeeded = true
        break
      }
      accepted.push(row)
    }
    if (resetNeeded) {
      pendingRows = []
      pendingKeys = new Set()
      void resetAndReload()
      return true
    }
    if (accepted.length === 0) return false

    const existingKeys = new Set(rows.value.map(row => keyOf(row)))
    let added = 0
    for (const row of accepted) {
      const key = keyOf(row)
      if (!existingKeys.has(key) && !pendingKeys.has(key)) {
        pendingKeys.add(key)
        added += 1
      }
      const seen = maxSeqByAccount.get(row.account_id)
      if (seen === undefined || row.seq > seen) maxSeqByAccount.set(row.account_id, row.seq)
    }

    // WS 合并保持默认 `sort_key` 降序语义（#1370 的 preserveOrder 只作用于 REST 首页 / 翻页合并）
    const merged = mergeTdRows(rows.value, accepted, capacity, keyOf)
    // 容量判据：原有行 + 新增业务键 > 合并后行数 = 有行被淘汰（老数据滑出窗口，向上滚动需重拉）
    if (rows.value.length + added > merged.length) windowTruncated.value = true
    rows.value = merged
    if (countNew && !atTop.value && added > 0) newCount.value += added
    return false
  }

  function flushPending(): void {
    if (batchHandle !== null) {
      batchScheduler.clear(batchHandle)
      batchHandle = null
    }
    const batch = pendingRows
    pendingRows = []
    pendingKeys = new Set()
    if (!disposed) ingest(batch, true)
  }

  /** 事件行是否可消费（协议载荷可能被中间层污染；坏行丢弃而不是让 store 抛错） */
  function isValidEventRow(row: Row | undefined): row is Row {
    if (!row || typeof row !== 'object') return false
    const key = keyOf(row)
    return typeof key === 'number' || (typeof key === 'string' && key !== '')
  }

  /**
   * 收到一条 WS 增量事件（契约 webui-ws §2.5）：只入队，约 10Hz 批量合并后才写列表，
   * 避免逐条事件触发重渲染。
   */
  function applyRowEvent(row: Row): void {
    // 历史直查实例不接 WS（eventType 缺省，#737）：即使全局分发误投也绝不改列表
    if (eventType === undefined) return
    if (disposed || !isValidEventRow(row)) return
    pendingRows.push(row)
    if (batchHandle === null) {
      batchHandle = batchScheduler.set(() => {
        batchHandle = null
        flushPending()
      })
    }
  }

  /**
   * 收到建连补发 `td_recent`（契约 webui-ws §2.5）。
   *
   * 契约要求补发事件**与随后到达的实时事件使用同一合并规则**（重复/乱序无害，同键 seq
   * 大者胜），因此这里先把本 store 认领的事件按常规批量合并入队——不判 seq 回退、不判日切：
   * 补发环从旧到新，其 seq 本就可能低于断连前水位，判回退会把一次正常重连误判成数据重置。
   * 同时按 §5 第 7 条与 §6 重拉 REST 基线（补发有界，不能替代基线；基线到达后同键 seq
   * 大者胜，补发的旧行不会被写回）。
   *
   * 页面未打开时不做任何请求（store 是单例，无视图时不该产生流量）。
   */
  function applyRecent(payload: TdRecentLike | undefined): void {
    // 历史直查实例不消费 `td_recent`（eventType 缺省，#737）
    if (eventType === undefined) return
    if (disposed || !initialized.value) return
    if (!Array.isArray(payload?.events)) return
    // 先合并补发事件（同一合并规则），再重拉基线——基线到达后按同键 seq 大者胜，补发的
    // 旧行不会被写回。clearList 会清空待合并队列，故补发行作为基线种子交给 loadFirstPage。
    const seeded: Row[] = []
    for (const event of payload.events) {
      if (event?.type !== eventType) continue
      const row = event.data as Row | undefined
      if (isValidEventRow(row)) seeded.push(row)
    }
    void resetAndReload(seeded)
  }

  /** `data_changed` 分发（契约 webui-ws §2.3）：scope=td 才清空重拉 */
  async function handleDataChanged(scope: string): Promise<void> {
    if (scope !== 'td') return
    if (!initialized.value) return
    await resetAndReload()
  }

  /** 账户筛选变化：重置游标从首页重拉（契约 webui-ws §5 第 11 条） */
  async function setAccountFilter(accounts: string[]): Promise<void> {
    filterTouched = true
    accountFilter.value = new Set(accounts)
    await resetAndReload()
  }

  /** 恢复默认全选（筛选面板「全选」） */
  async function selectAllAccounts(): Promise<void> {
    filterTouched = false
    accountFilter.value = new Set(optionIds.value)
    await resetAndReload()
  }

  /**
   * 设置服务端行排序查询参数（#1371；契约 rest §2.9.2）：`sort` 缺省时规范化为空对象（只给
   * `dir` 被忽略——与服务端「合法 dir 无 sort 被忽略」同口径，请求里也不出现该键）；默认作为
   * 新查询作用域重拉（`resetAndReload` 清旧行 + 丢游标），参数未变则 no-op。
   */
  async function setSortQuery(
    query: TdListSortQuery,
    opts: { reload?: boolean } = {},
  ): Promise<void> {
    const next: TdListSortQuery = query.sort
      ? (query.dir ? { sort: query.sort, dir: query.dir } : { sort: query.sort })
      : {}
    const changed = next.sort !== sortQuery.value.sort || next.dir !== sortQuery.value.dir
    if (changed) sortQuery.value = next
    if (opts.reload === false || !changed) return
    await resetAndReload()
  }

  /**
   * 设置查询作用域（#737）：写 scope 后默认「丢弃游标从首页重拉」。
   *
   * - `reload:false` 只改作用域、不发请求（调用方随后自行 `init()` 的场景）；
   * - 未传 scope 的实时 store 调用它是 no-op（不改变实时行为）。
   */
  async function setScope(next: TdListScope, opts: { reload?: boolean } = {}): Promise<void> {
    if (!scope) return
    scope.value = { ...next }
    if (opts.reload === false) return
    await resetAndReload()
  }

  /**
   * 滚动接近底部时预取下一页（虚拟滚动可视区变化调用）。
   * `visibleEndIndex` 是当前最后一个可见行的索引（0 基）；与列表尾部距离小于阈值时拉取。
   */
  function prefetchIfNeeded(visibleEndIndex: number): void {
    if (!nextCursor.value || loading.value || loadingMore.value) return
    if (visibleEndIndex < rows.value.length - TD_LIST_PREFETCH_THRESHOLD) return
    void loadMore()
  }

  /** 窗口淘汰后向上滚动：从首页重拉基线（ADR 0043 决策 7） */
  function prefetchNearTop(firstVisibleIndex: number): void {
    if (!windowTruncated.value) return
    if (firstVisibleIndex > TD_LIST_PREFETCH_THRESHOLD) return
    void resetAndReload()
  }

  /** 视口是否在顶部（决定新行是进气泡计数还是直接展示） */
  function setAtTop(value: boolean): void {
    atTop.value = value
    if (value) newCount.value = 0
  }

  function clearNewCount(): void {
    newCount.value = 0
  }

  /** 页面卸载：清定时器，避免离开页面后继续请求（卸载只停流量；重新挂载由 `init()` 重新武装定时器） */
  function dispose(): void {
    disposed = true
    clearRetry()
    retryTimer.dispose()
    if (batchHandle !== null) {
      batchScheduler.clear(batchHandle)
      batchHandle = null
    }
    pendingRows = []
    pendingKeys = new Set()
  }

  return {
    rows,
    tradingDay,
    onlineAccounts,
    accountFilter,
    nextCursor,
    loading,
    loadingMore,
    initialized,
    error,
    available,
    degradedReason,
    degradedText,
    marketReason,
    marketHintText,
    windowTruncated,
    atTop,
    newCount,
    allAccountsSelected,
    effectiveAccounts,
    accountOptions,
    queryDate,
    isEmpty,
    setScope,
    setSortQuery,
    init,
    resetAndReload,
    clearAccount,
    applyRowEvent,
    applyRecent,
    handleDataChanged,
    setAccountFilter,
    selectAllAccounts,
    prefetchIfNeeded,
    prefetchNearTop,
    setAtTop,
    clearNewCount,
    dispose,
  }
}
