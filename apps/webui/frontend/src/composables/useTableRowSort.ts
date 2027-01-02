/**
 * 行排序共享实现（#1369；spec #1366；契约 rest §4「行排序」；DESIGN.md `Tables > Row sorting`）。
 *
 * 一套**列头 UI（`components/shared/SortableColumnHeader.vue`）+ 状态**服务所有接入行排序的表
 * （#1369 先接四张全量加载表：仪表盘持仓 / 资金、交易数据页持仓 / 资金；游标分页表 #1370 以
 * `serverSorted` 服务端排序模式复用三态 / 持久化 / aria-sort，游标分页的 sort/dir 查询与游标
 * 重置由各 tab 负责；仪表盘委托 #1371 复用同一份实现）。职责边界：
 *
 * ## 三态与默认序
 *
 * 点列头循环「升序 → 降序 → 取消回默认」；取消后回**各表原有默认行序**（本模块只返回源行
 * 数组本身，不重排）。排序只改数据行顺序——列顺序 / 显隐 / 列宽仍归 `useTableColumnState`，
 * 本模块不碰它，也不把它写进列状态对象。不可排序列（工具列 / 操作列）不在 `sortableKeys`
 * 里：`toggleSort` 忽略、`ariaSortOf` 返回 `undefined`（模板不渲染 `aria-sort`）。
 *
 * ## 服务端排序模式（`serverSorted`，#1370）
 *
 * 游标分页表（交易数据页委托 / 成交 / 转账流水）无法只对已加载窗口做本地排序（会给出错误的
 * 全局排序）：排序由服务端 `sort`/`dir` 承担。`serverSorted: true` 时本模块仍维护三态 / 本机
 * 按用户持久化 / 归一化 / `isSortable` / `directionOf` / `ariaSortOf`，但 `sortedRows` **原样
 * 返回源行数组**（不做本地重排、不拷贝），`valueOf` / `tieBreakOf` 可不传。默认 `false` 时
 * 既有全量加载表行为逐字节不变。
 *
 * ## 比较语义（与 rest §2.9.2 / §4 同源）
 *
 * - 数字：按数值；`null` / 不可判定（`—`、`Unknown` 之类）是**空值**，按「最小」参与排序
 *   （升序最前、降序最后——与 SQLite NULL 序、服务端 §2.9.2 的 `ext.<key>` 空值口径一致）。
 * - 文本：按 UTF-8 字节序（= Unicode 码点序；JS 原生 `<` 是 UTF-16 码元序，非 BMP 字符会与
 *   UTF-8 字节序不一致，故本模块用码点比较，不直接 `<` 字符串）。
 * - 枚举：按定义序（调用方传入的顺序表，如 rest §2.9.3 的 `Long / Short / Net / Unknown`，
 *   `Unknown` 排在表末）。降序是整列反转（`Unknown` 随之到最前，与服务端 `ORDER BY 键 DESC`
 *   同构）。
 * - 时间：交易日 + 交易日内秒（`(墙钟秒 + 21600) % 86400`，18:00 锚点；`time=-1` 按 `-1`）。
 *   有 `date` 列的表先交易日、再交易日内秒；无日期列的表 `day = null`（只按交易日内秒）。
 *   不得按显示字符串 `HH:MM:SS` 或墙钟秒排序。
 *
 * ## 稳定 tie-break 与实时表
 *
 * 主键相等时恒按**业务唯一键升序**（与方向无关，沿用服务端 `ORDER BY <sort> <dir>,
 * <业务唯一键> ASC` 口径——委托 `order_id`、成交 `account_id`+`exchange_id`+`trade_id`、
 * 持仓 `account|instrument|direction`（仪表盘持仓用合并键 `account|instrument`）、资金
 * `account_id`）。业务键是数值时（委托 `order_id`，SQLite 整数列）按**数值**比较，#1371 起
 * `tieBreakOf` 接受 `string | number`；字符串业务键仍按 UTF-8 码点序。因此排序键未变的行不会移动：主键与 tie-break 键都没变，比较结果恒等；
 * WS 更新只改单元格值时底层行数组对象换新也不改变行序（实时表每帧重算 `sortedRows` 即可
 * 「按当前值实时重排」）；排序键变化的行立即按新值归位。
 *
 * ## 持久化（按页面标识 + 按用户，仅本机）
 *
 * 存储键 `dztrader:table-row-sort:v1:<user_id>`（按用户命名空间，与列宽同类的本地存储；
 * 未识别用户回落无后缀键），值为「页面标识 → `{ key, dir }`」映射；**不上行**、不跨设备、
 * 不进服务端用户偏好（rest §2.13）、不做跨设备同步。写前重读、只替换当前页面（与列宽同
 * 口径：交易数据页各 tab 用 `v-show` 同时挂载，避免后保存的实例覆盖别人）。未知列 / 坏方向
 * 在读取时按「无排序」回落（`normalizeRowSort`），不做猜测式迁移。
 */
import { computed, ref, toValue, watch } from 'vue'
import type { ComputedRef, MaybeRefOrGetter } from 'vue'
import {
  createLocalPageMapAdapter,
  defaultTableColumnStateStorage,
} from './useTableColumnState'
import type { TableColumnStateStorage } from './useTableColumnState'
import {
  createUserScopedStorage,
  defaultGetUserId,
} from './tableColumnStateSync'

/** 本机行排序存储键（整个仓库一个键，按页面标识分条；键名里的 `v1` 是结构版本） */
export const TABLE_ROW_SORT_STORAGE_KEY = 'dztrader:table-row-sort:v1'

/** 行排序方向 */
export type RowSortDirection = 'asc' | 'desc'

/** 一个页面的行排序状态；`null`（未排序）= 该表默认行序 */
export interface TableRowSortState {
  /** 列 key（与列元数据同源） */
  key: string
  /** 排序方向 */
  dir: RowSortDirection
}

/**
 * 列值 → 可比较的排序键。
 *
 * 由各表的列取值函数返回；同列恒定返回同一 `kind`（防御式比较仅在 kind 不一致时按名字序
 * 兜底，正常不会发生）。`null` 表示空值（按「最小」参与排序）。
 */
export type TableRowSortValue =
  | { kind: 'number'; value: number | null }
  | { kind: 'text'; value: string | null }
  | { kind: 'enum'; rank: number }
  | { kind: 'time'; day: string | null; second: number }

/** 数值排序键：非有限 / 缺失按空值（最小，升序最前、降序最后） */
export function numberSortValue(value: number | null | undefined): TableRowSortValue {
  return {
    kind: 'number',
    value: typeof value === 'number' && Number.isFinite(value) ? value : null,
  }
}

/** 文本排序键：缺失按空值（最小）；文本比较走 UTF-8 字节序（码点序） */
export function textSortValue(value: string | null | undefined): TableRowSortValue {
  return { kind: 'text', value: value ?? null }
}

/**
 * 枚举排序键：按定义序表的下标排序（顺序表最后一项如 `Unknown` 自然排在定义序末位）；
 * 不在定义序表里的意外取值排在整表之后（仍确定性排序，不抖动）。
 */
export function enumSortValue(value: string, order: readonly string[]): TableRowSortValue {
  const index = order.indexOf(value)
  return { kind: 'enum', rank: index >= 0 ? index : order.length }
}

/**
 * 交易日内秒（18:00 锚点）：`(墙钟秒 + 21600) % 86400`。
 * `-1`（缺失 / 非法）与其它负值按 `-1` 参与排序（契约 rest §2.9.2：`time=-1` 按 `-1`）。
 */
export function tradingIntraDaySecond(time: number): number {
  if (!Number.isFinite(time) || time < 0) return -1
  return (time + 21600) % 86400
}

/**
 * 时间排序键：交易日（`YYYYMMDD` 字符串，缺省 `null` → 空值最小）+ 交易日内秒。
 * 有 `date` 列的表传 `day`；无日期列的表（仪表盘委托、转账流水）传 `null`。
 */
export function timeSortValue(
  day: string | null | undefined,
  time: number | null | undefined,
): TableRowSortValue {
  const second = typeof time === 'number' && Number.isFinite(time) && time >= 0
    ? tradingIntraDaySecond(time)
    : -1
  return { kind: 'time', day: day ?? null, second }
}

/**
 * 文本比较：UTF-8 字节序（= Unicode 码点序）。
 * 不用 JS 原生 `<`：它按 UTF-16 码元比较，非 BMP 字符（代理对）会与 UTF-8 字节序不一致。
 */
export function compareSortText(left: string, right: string): number {
  let li = 0
  let ri = 0
  while (li < left.length && ri < right.length) {
    const l = left.codePointAt(li)!
    const r = right.codePointAt(ri)!
    if (l !== r) return l < r ? -1 : 1
    li += l > 0xffff ? 2 : 1
    ri += r > 0xffff ? 2 : 1
  }
  if (li < left.length) return 1
  if (ri < right.length) return -1
  return 0
}

/** 空值最小：两个空值相等；空值 < 非空值 */
function compareNullable<T>(
  left: T | null,
  right: T | null,
  compare: (a: T, b: T) => number,
): number {
  if (left === null && right === null) return 0
  if (left === null) return -1
  if (right === null) return 1
  return compare(left, right)
}

/** 两个同列排序键的升序比较（不考虑方向 / tie-break） */
export function compareSortValues(left: TableRowSortValue, right: TableRowSortValue): number {
  if (left.kind !== right.kind) {
    // 同一列恒定返回同一 kind；防御式兜底（正常不会发生）
    return left.kind < right.kind ? -1 : 1
  }
  switch (left.kind) {
    case 'number': {
      const rightValue = right as { kind: 'number'; value: number | null }
      return compareNullable(left.value, rightValue.value, (a, b) => (
        a < b ? -1 : a > b ? 1 : 0
      ))
    }
    case 'text': {
      const rightValue = right as { kind: 'text'; value: string | null }
      return compareNullable(left.value, rightValue.value, compareSortText)
    }
    case 'time': {
      const rightValue = right as { kind: 'time'; day: string | null; second: number }
      const dayDiff = compareNullable(left.day, rightValue.day, compareSortText)
      if (dayDiff !== 0) return dayDiff
      return left.second < rightValue.second ? -1 : left.second > rightValue.second ? 1 : 0
    }
    case 'enum': {
      const rightValue = right as { kind: 'enum'; rank: number }
      return left.rank < rightValue.rank ? -1 : left.rank > rightValue.rank ? 1 : 0
    }
  }
}

/**
 * 三态循环：升序 → 降序 → 取消回默认；点另一列从升序开始；空 key 原样返回。
 * 纯函数（不读写持久化）。
 */
export function cycleRowSort(
  current: TableRowSortState | null,
  key: string,
): TableRowSortState | null {
  if (key === '') return current
  if (current === null || current.key !== key) return { key, dir: 'asc' }
  if (current.dir === 'asc') return { key, dir: 'desc' }
  return null
}

/** 两份行排序状态是否等价（相同 key 与方向；两个 null 相等） */
export function sameRowSort(
  left: TableRowSortState | null,
  right: TableRowSortState | null,
): boolean {
  if (left === null || right === null) return left === right
  return left.key === right.key && left.dir === right.dir
}

/**
 * 持久化值 → 生效状态（唯一规范化入口，纯函数）：
 * 坏形状 / 非法方向 / 空 key / **不在当前可排序列集合里**的 key 一律回落 `null`（无排序）。
 */
export function normalizeRowSort(
  raw: unknown,
  sortableKeys: readonly string[],
): TableRowSortState | null {
  if (typeof raw !== 'object' || raw === null || Array.isArray(raw)) return null
  const record = raw as Record<string, unknown>
  if (typeof record.key !== 'string' || record.key === '') return null
  if (record.dir !== 'asc' && record.dir !== 'desc') return null
  if (!sortableKeys.includes(record.key)) return null
  return { key: record.key, dir: record.dir }
}

/**
 * 业务唯一键（tie-break）取值：字符串（`account|instrument`、`account_id` 等）按 UTF-8 码点序，
 * 数值（委托 `order_id`，契约 rest §2.9.2 的整数业务键）按数值序——不得把 `10` 当文本排到 `2`
 * 前面（SQLite `ORDER BY order_id ASC` 是整数序，#1371）。
 */
export type TableRowSortTieBreak = string | number

/** 业务唯一键升序比较（同类型数值按数值、字符串按码点；类型不一致的防御式兜底按文本） */
export function compareSortTieBreak(
  left: TableRowSortTieBreak,
  right: TableRowSortTieBreak,
): number {
  if (typeof left === 'number' && typeof right === 'number') {
    return left < right ? -1 : left > right ? 1 : 0
  }
  return compareSortText(String(left), String(right))
}

/**
 * 纯排序：主键按方向、同值恒按业务唯一键升序（稳定 tie-break）；不修改输入。
 * 主键 / tie-break 未变的行保持原相对位置（实时表「排序键未变不移动」）。
 */
export function sortTableRows<TRow>(
  rows: readonly TRow[],
  sort: TableRowSortState,
  valueOf: (row: TRow, key: string) => TableRowSortValue,
  tieBreakOf: (row: TRow) => TableRowSortTieBreak,
): TRow[] {
  const sign = sort.dir === 'desc' ? -1 : 1
  return [...rows].sort((left, right) => {
    const primary = compareSortValues(valueOf(left, sort.key), valueOf(right, sort.key)) * sign
    if (primary !== 0) return primary
    return compareSortTieBreak(tieBreakOf(left), tieBreakOf(right))
  })
}

/** 行排序持久化适配器（同步读 / 写；测试注入内存假实现） */
export interface TableRowSortAdapter {
  /** 读当前页面的原始持久化值；没有 / 坏数据返回 `null` */
  read(pageId: string): unknown
  /** 写当前页面的状态；`null` = 清除该页面条目 */
  write(pageId: string, state: TableRowSortState | null): void
}

/** 生产适配器的可选依赖（全部可注入，便于单测） */
export interface TableRowSortAdapterOptions {
  /** 本地存储；缺省 = window.localStorage，`null` = 不持久化（读恒 null、写 no-op） */
  storage?: TableColumnStateStorage | null
  /** 当前用户 id 来源；缺省 = auth store 的 `user.id`（未识别用户回落无后缀键） */
  getUserId?: () => number | string | null | undefined
}

/**
 * 生产适配器：按用户命名空间的本地键下按页面标识分条，**写前重读、只替换当前页面**
 * （读写语义复用 `useTableColumnState` 的 `createLocalPageMapAdapter`，与列宽适配器共用
 * 同一份实现；交易数据页各 tab `v-show` 同时挂载时互不覆盖）。
 * 不触碰服务端偏好——行排序明确只存本机、不上行（契约 rest §4「行排序」）。
 */
export function createTableRowSortAdapter(
  options: TableRowSortAdapterOptions = {},
): TableRowSortAdapter {
  const storage = options.storage === undefined
    ? defaultTableColumnStateStorage()
    : options.storage
  const getUserId = options.getUserId ?? defaultGetUserId()
  const scopedStorage = createUserScopedStorage(storage, getUserId)
  return createLocalPageMapAdapter<TableRowSortState>(TABLE_ROW_SORT_STORAGE_KEY, scopedStorage)
}

/** `useTableRowSort` 的公共输入（不含本地排序键函数） */
export interface UseTableRowSortBaseOptions<TRow> {
  /** 页面标识（页面 + tab），与该表的列状态 pageId 同值；持久化按它分条 */
  pageId: string
  /**
   * 可排序列 key 集合（所有可见数据列，含固定核心列；排除工具列 / 操作列）。
   * 接受响应式来源：变化时按 `normalizeRowSort` 收敛内存状态（不落盘、不上行）。
   */
  sortableKeys: MaybeRefOrGetter<readonly string[]>
  /** 源行数组（本地排序表 = 默认顺序的当前行；`serverSorted` 模式 = 服务端已排好序的当前行；排序关闭时原样返回它，不做拷贝） */
  rows: MaybeRefOrGetter<readonly TRow[]>
  /** 持久化适配器；缺省 = 按用户命名空间的本地适配器 */
  adapter?: TableRowSortAdapter
}

/**
 * `useTableRowSort` 的输入（#1370 起为判别联合，两种模式二选一）：
 *
 * - **本地排序**（#1369 全量加载表）：必须提供 `valueOf` / `tieBreakOf`，按当前值本地重排
 *   （`serverSorted` 缺省 false；显式给 true 也可，但此时不调用它们）；
 * - **服务端排序**（#1370 游标分页表）：`serverSorted: true`，**不需要**（也不声明）`valueOf` /
 *   `tieBreakOf`——服务端已按 `sort`/`dir` 排好序，`sortedRows` 原样返回源行数组。
 *
 * （不把 `valueOf` 声明为可选字段：TS 会把对象字面量的 `Object.prototype.valueOf` 拿来比对
 * 可选方法导致误报；用联合分支让服务端模式彻底不出现该键。）
 */
export type UseTableRowSortOptions<TRow> =
  | (UseTableRowSortBaseOptions<TRow> & {
    /** 行 + 列 key → 排序键（本地排序用） */
    valueOf: (row: TRow, key: string) => TableRowSortValue
    /** 行 → 业务唯一键（同值 tie-break，恒升序；数值键按数值、字符串键按码点；各表按 rest §4 口径传入） */
    tieBreakOf: (row: TRow) => TableRowSortTieBreak
    /**
     * 服务端排序模式（#1370 游标分页表）：缺省 false = 本地排序（#1369 四张全量加载表）；
     * 为 true 时 `sortedRows` 原样返回源行数组（服务端已按 `sort`/`dir` 排好序），三态 / 持久化 /
     * `normalizeRowSort` / `isSortable` / `directionOf` / `ariaSortOf` 照旧。
     */
    serverSorted?: boolean
  })
  | (UseTableRowSortBaseOptions<TRow> & {
  /**
   * 服务端排序模式（#1370 游标分页表）：缺省 false = 本地排序（#1369 四张全量加载表）；
   * 为 true 时 `sortedRows` 原样返回源行数组（服务端已按 `sort`/`dir` 排好序），三态 / 持久化 /
   * `normalizeRowSort` / `isSortable` / `directionOf` / `ariaSortOf` 照旧；不需要 `valueOf` / `tieBreakOf`。
   */
  serverSorted: true
})

/** `useTableRowSort` 的公开面 */
export interface TableRowSortController<TRow> {
  /** 当前排序状态（`null` = 默认行序） */
  sort: ComputedRef<TableRowSortState | null>
  /** 当前排序列 key（未排序 `null`） */
  sortKey: ComputedRef<string | null>
  /** 当前排序方向（未排序 `null`） */
  sortDir: ComputedRef<RowSortDirection | null>
  /**
   * 当前显示行序：未排序时**原样返回源行数组**（默认行序 / 分页行为不变）；
   * 已排序时返回按当前值排序的新数组（WS 更新 / 数据变化即实时重排）；`serverSorted: true`
   * 时恒原样返回源行数组（服务端已排好序，不做本地重排）。
   */
  sortedRows: ComputedRef<readonly TRow[]>
  /** 三态循环切换一列；不可排序列 / 空 key 为 no-op */
  toggleSort: (key: string) => void
  /** 取消排序（回默认行序）并清除持久化条目 */
  clearSort: () => void
  /** 该列是否可排（列头是否出现排序入口的依据） */
  isSortable: (key: string) => boolean
  /** 该列当前排序方向；未按该列排序 `null` */
  directionOf: (key: string) => RowSortDirection | null
  /**
   * 列头 `aria-sort` 值：可排序列恒给 `ascending` / `descending` / `none`（未按该列排序），
   * 不可排序列返回 `undefined`（模板不渲染 `aria-sort`，也不出现排序入口）。
   */
  ariaSortOf: (key: string) => 'ascending' | 'descending' | 'none' | undefined
}

/**
 * 共享列头排序按钮为方向指示器预留的表头宽度（px）：与 `components.css` 的
 * `.ds-sort-header` 右内边距 `var(--spacer-10)`（= 12px）同值——仪表盘表头经列元数据
 * `extraHeaderWidth` 把这段宽度计入默认列宽，保证「声明列宽 == 渲染列宽」（按钮 min-content
 * = 表头文本 + 12 + 仪表盘 th 水平内边距 24 = 引擎默认宽；#1369 真实浏览器布局探针）。
 * 交易数据页表头列宽公式自带的 24px 内边距已覆盖这 12px，无需加 `extraHeaderWidth`。
 */
export const SORT_HEADER_EXTRA_WIDTH = 12

/** 组合式函数：共享行排序状态 + 纯排序 + 本机持久化 */
export function useTableRowSort<TRow>(
  options: UseTableRowSortOptions<TRow>,
): TableRowSortController<TRow> {
  const adapter = options.adapter ?? createTableRowSortAdapter()
  const sortableKeys = computed<readonly string[]>(() => toValue(options.sortableKeys))
  const sortableSet = computed<ReadonlySet<string>>(() => new Set(sortableKeys.value))
  const state = ref<TableRowSortState | null>(
    normalizeRowSort(adapter.read(options.pageId), sortableKeys.value),
  )

  /** 提交一份新状态：内存生效 + 落盘（null = 清除条目）；无变化不落盘 */
  function commit(next: TableRowSortState | null): void {
    if (sameRowSort(next, state.value)) return
    state.value = next
    adapter.write(options.pageId, next)
  }

  function toggleSort(key: string): void {
    if (!sortableSet.value.has(key)) return
    commit(cycleRowSort(state.value, key))
  }

  function clearSort(): void {
    commit(null)
  }

  const sortKey = computed<string | null>(() => state.value?.key ?? null)
  const sortDir = computed<RowSortDirection | null>(() => state.value?.dir ?? null)

  function isSortable(key: string): boolean {
    return sortableSet.value.has(key)
  }

  function directionOf(key: string): RowSortDirection | null {
    const current = state.value
    if (current === null || current.key !== key) return null
    return current.dir
  }

  function ariaSortOf(key: string): 'ascending' | 'descending' | 'none' | undefined {
    if (!sortableSet.value.has(key)) return undefined
    const dir = directionOf(key)
    if (dir === null) return 'none'
    return dir === 'asc' ? 'ascending' : 'descending'
  }

  const sortedRows = computed<readonly TRow[]>(() => {
    const current = state.value
    const source = toValue(options.rows)
    if (current === null) return source
    // 服务端排序模式（#1370）：sortedRows 原样返回源行数组（服务端已按 sort/dir 返回）
    if (options.serverSorted === true) return source
    // 服务端分支不声明 valueOf / tieBreakOf（联合类型判别）；缺省二者时防御式原样返回
    if (!('valueOf' in options) || !('tieBreakOf' in options)) return source
    return sortTableRows(source, current, options.valueOf, options.tieBreakOf)
  })

  // 可排序列集合变化（如列集合响应式变化）时收敛内存状态：当前排序列不再可排 → 回默认；
  // 这是渲染层可用性变化，不是用户改排序：不写存储（下次读取同样按未知列归一成 null）。
  watch(sortableKeys, keys => {
    const next = normalizeRowSort(state.value, keys)
    if (!sameRowSort(next, state.value)) state.value = next
  })

  return {
    sort: computed(() => state.value),
    sortKey,
    sortDir,
    sortedRows,
    toggleSort,
    clearSort,
    isSortable,
    directionOf,
    ariaSortOf,
  }
}

/**
 * 服务端排序 query 注入（#1370 游标分页表）：三个 tab 共用同一份映射语义——无排序 /
 * 未知列（含对象原型键）返回空对象（请求不得出现 `sort` / `dir` 键）；有排序返回
 * `{ sort: 白名单字段, dir }`。`fields` 是列 key → 服务端白名单字段的静态映射
 * （各 tab 声明，语义与 rest §2.9.2 同源）。
 */
export function serverRowSortQuery(
  sort: TableRowSortState | null,
  fields: Readonly<Record<string, string>>,
): { sort?: string; dir?: RowSortDirection } {
  if (sort === null) return {}
  if (!Object.prototype.hasOwnProperty.call(fields, sort.key)) return {}
  const field = fields[sort.key]
  if (field === undefined || field === '') return {}
  return { sort: field, dir: sort.dir }
}

/**
 * 监听行排序三态变化（#1370 游标分页表）：排序切换 / 取消时回调一次（非 immediate——
 * 首次进入带持久化排序的首页请求由调用方自己按当前排序发起）。各 tab 共用这一份监听
 * 口径——排序变化 = 新查询作用域：清选择、虚拟列表回顶、丢游标从首页重查由 `onChange`
 * 执行。
 */
export function watchRowSortChange(
  controller: {
    readonly sortKey: { readonly value: string | null }
    readonly sortDir: { readonly value: RowSortDirection | null }
  },
  onChange: () => void,
): void {
  watch(
    () => [controller.sortKey.value, controller.sortDir.value] as const,
    () => {
      onChange()
    },
  )
}
