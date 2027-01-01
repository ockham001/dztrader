/**
 * 交易数据页列状态对象（#854）：把列的**顺序 / 显隐 / 宽度 / 版本号**收敛成**一个可序列化
 * 对象**，一次读写、一处版本号。
 *
 * ## 为什么是一个对象
 *
 * 此前只有「列宽覆盖」有持久化（旧 `dataBrowserColumnWidths` 的全局键
 * `dztrader:data-browser:column-widths:v1`，已随 #1178 退役），顺序与显隐完全没有基础设施；
 * 如今数据浏览器列宽也复用本模块的本地页条（`tableColumnStateSync` 的
 * `createUserScopedTableColumnStateAdapter` 按用户命名空间持久化，页面标识
 * `data-browser:<表名>`、只改 `widths`）。拆成两个 composable / 两份 localStorage 键会出现三种分裂：
 * ①两处版本号各自迁移；②读一半写一半（刷新后顺序回来了、显隐没回来）；③#859 的跨设备同步
 * 不知道该以谁为准。因此本模块是交易数据页列状态的**唯一真相源**：状态变换是纯函数，
 * 持久化走**注入的适配器**（生产 = localStorage，测试 = 内存假实现，#859 = 本地 + 服务端）。
 *
 * ## 三条硬口径（对应 #854 AC）
 *
 * 1. **列的稳定身份 = 列 `key`**（不是序号、不是显示名）：显示名会改、序号会因增删错位。
 * 2. **未知列 → 忽略**：持久化里出现当前列数组没有的 key（列被删了 / 换了版本）时，
 *    order / visible / widths 三处都不保留它——否则升级后会把状态套到错误的列上。
 * 3. **新增列 → 回落默认顺序与默认可见性**：列数组里有、持久化里没有的 key 追加到生效顺序
 *    末尾并视为可见（默认可见性），既有列的相对顺序与显隐不因新增列漂移。
 *
 * ## 显隐的两层
 *
 * - `visible`（持久化）= **用户偏好**，与视口无关；跨设备同步的也是它（#859）。
 * - `hiddenBelow: 'md'`（列的静态元数据，#848）= **窄屏（<md）默认隐藏**，是渲染层规则，
 *   不写进持久化——否则手机上存一次的「窄屏可见集」会同步到桌面，跨设备语义立刻分裂。
 *   面板照旧按 `narrowHiddenKeys` 给该列一句「窄屏下不显示」的说明。
 *
 * ## 列宽（#1175 引擎化）
 *
 * `widths` 只存**用户覆盖**（key → px，范围 64–1200），默认宽度由共享引擎
 * `columnWidthEngine` 计算：`clamp(ceil(max(表头宽 + extraHeaderWidth, 已加载行该列最宽值,
 * 显式 minWidth) + 内边距), 64–640)`；列类型 `kind` 只作元数据，不参与默认宽 / 最小宽计算；
 * 未传 `loadedRows` / `cellText` 时只按表头 + 显式 `minWidth`（不测行内容）。交易数据页五表与
 * 仪表盘资金 / 委托两表均已传 `loadedRows` / `cellText`（#1176 起五表接入按已加载行测宽）。
 * 拖拽 / 键盘 / 重置 / 自适应宽度由 `useColumnWidths` 统一实现，本模块只持有
 * `widths` 的持久化与生命周期（同一状态对象、同一版本号）。固定宽列（`fixedWidth`）忽略并
 * 丢弃覆盖；「重置列宽」= 清空 widths。
 *
 * ## 固定核心列（#1231）
 *
 * 持仓表的 4 个固定核心列（合约代码 / 持仓差值 / 账户净仓 / 策略净仓）通过 `fixedCoreColumns`
 * 纳入同一状态对象的 `widths`：自适应宽度、拖拽 / 键盘覆盖、单列 / 全部重置都走共享列宽引擎，
 * 宽度覆盖只存浏览器本地（同一 `dztrader:table-column-state:v1:<user_id>` 页条状态对象，不上行）。
 * 它们**不进入** `order` / `visible` / 列设置：不可隐藏 / 调整列顺序（可参与行排序），`orderedColumns` / `visibleColumns` /
 * `visibleKeys` 仍只含可调列 `columns`。`fixedWidth` 是另一套语义（固定窄宽、禁拖拽、丢弃覆盖），
 * 不要用它表达固定核心列；#1232 的委托 / 资金表复用同一机制（配合 `frozenColumns.ts` 偏移 helper）。
 *
 * ## 与 #858 / #859 的接缝
 *
 * - #858：三张表各自 `useTableColumnState({ pageId: 'trading-data:<tab>', columns })`，
 *   面板用同一个 `TdColumnSettingsDialog`，不需要任何新状态字段。
 * - #859：注入自定义 `TableColumnStateAdapter`（`read` / `write` 都是同步接口，保证首帧
 *   有本地兜底、不闪烁）；服务端状态到达后调 `hydrate(raw)` 套同一套规范化。
 * - #1122：`columns` 可以是响应式来源（`MaybeRefOrGetter`）。仪表盘的「操作」列按 admin 条件
 *   动态出现在可用列集合里；列集合变化时按同一套规范化规则收敛内存状态（新增列追加末尾并
 *   默认可见、消失列从 order / visible / widths 丢弃），不把可用列集合变化当成用户改列。
 */
import { computed, getCurrentScope, onScopeDispose, ref, toValue, watch } from 'vue'
import type { CSSProperties, ComputedRef, MaybeRefOrGetter, Ref } from 'vue'
import {
  adaptiveColumnWidth,
  clampColumnWidthOverride,
  fixedColumnWidth,
  resolveColumnWidth,
} from './columnWidthEngine'
import type {
  ColumnCellText,
  ColumnTextMeasure,
  ColumnWidthKind,
  ColumnWidthMetadata,
} from './columnWidthEngine'
import { useColumnWidths } from './useColumnWidths'
import { useBreakpoint } from './useBreakpoint'

/** 列状态对象的存储键（**整个仓库一个键**，按页面标识分条；与旧列宽键不同） */
export const TABLE_COLUMN_STATE_STORAGE_KEY = 'dztrader:table-column-state:v1'

/** 状态结构版本号（结构变更时升版本；旧版本按「无状态」处理，不做猜测式迁移） */
export const TABLE_COLUMN_STATE_VERSION = 1

/**
 * 列的最小面：顺序 / 显隐依赖 `key`（及窄屏默认可见性），宽度依赖 `key` / `label` /
 * 显式 `minWidth`；`kind` 仅类型元数据、不参与宽度计算。
 *
 * 泛型参数让调用方保留自己的列对象（`TdListColumn` 的 `className` 等渲染字段），
 * 本模块不复制列定义。
 */
export interface TableColumnLike extends ColumnWidthMetadata {
  key: string
  label: string
  kind: ColumnWidthKind
  /** 窄屏（<768，md 档以下）**默认**隐藏；只影响渲染，导出恒全列 */
  hiddenBelow?: 'md'
}

/**
 * 一个页面的列状态（**可序列化的唯一对象**）。字段顺序即持久化 JSON 的字段顺序，
 * 便于 diff 与人工排查。
 */
export interface TableColumnState {
  /** 结构版本号：整个对象只有一个，加载时不符即回落默认 */
  version: number
  /** 生效顺序（只含可调列，含隐藏列）；恒为 columns key 的一个排列（固定核心列不进 order） */
  order: string[]
  /** 用户偏好可见的列（恒为 order 的子序列）；`hiddenBelow` 的窄屏默认隐藏不写进来 */
  visible: string[]
  /** 用户覆盖的列宽（key → px，含固定核心列 key，只存本地不上行）；空对象 = 全部走默认自适应宽度 */
  widths: Record<string, number>
}

/** localStorage 的最小读写接口（与列宽模块的 storage 注入面同形，测试注入假实现） */
export interface TableColumnStateStorage {
  getItem(key: string): string | null
  setItem(key: string, value: string): void
  removeItem(key: string): void
}

/**
 * 持久化适配器（**#859 的注入点**）：一次读整份状态、一次写整份状态。
 *
 * - `read` 必须是同步的：首帧就要有本地兜底，异步读会造成列闪烁；没有持久化状态时返回
 *   `null`（不是默认对象——默认由规范化决定，只有一处）。
 * - `write` 收到的是**完整状态**（含 widths）：实现方自行决定本地 / 远端分区（#859：
 *   顺序与显隐同步、列宽只存本地）。
 */
export interface TableColumnStateAdapter {
  read(pageId: string): unknown
  write(pageId: string, state: TableColumnState | null): void
  /**
   * 订阅一次远端状态（可选；#859 的本地 + 服务端适配器提供）。
   *
   * 回调参数是**原始持久化值**（与服务端回读组合后的形状），由本模块经 `hydrate`
   * 走同一套规范化；适配器自己不得直接改状态。返回取消函数：取消后不得再回调。
   * 不提供该方法时行为与 #858 完全一致（纯本地）。
   */
  watch?(pageId: string, onRemote: (raw: unknown) => void): () => void
}

/** localStorage 适配器的可选依赖 */
export interface TableColumnStateAdapterOptions {
  /** 缺省 = window.localStorage；null = 不持久化（读恒 null、写 no-op） */
  storage?: TableColumnStateStorage | null
}

/**
 * 默认 storage：浏览器/jsdom 里是 localStorage，不可用（SSR / 隐私模式抛错）时返回 null。
 *
 * 导出供 `tableColumnStateSync` 的同步适配器复用（#859）：默认 storage 的探测只有这一份。
 */
export function defaultTableColumnStateStorage(): TableColumnStateStorage | null {
  try {
    return typeof localStorage === 'undefined' ? null : localStorage
  } catch {
    return null
  }
}

/**
 * 本地「页面 → 状态」分条存储的最小读写面（#1369 从列状态适配器抽出，行排序适配器复用）。
 * 语义：单个 localStorage 键下按页面标识分条；`read(pageId)` 返回该页原始值（无 / 坏 → null）；
 * `write(pageId, state)` 写前重读、只替换当前页面，写 `null` 删除该页条目，映射清空时删整键。
 */
export interface LocalPageMapAdapter<TPageState> {
  read(pageId: string): unknown
  write(pageId: string, state: TPageState | null): void
}

/** 读取「页面 → 状态」映射；坏 JSON / 非对象按空映射处理（持久化数据不可信） */
function loadPageMap(storage: TableColumnStateStorage, storageKey: string): Record<string, unknown> {
  let raw: string | null
  try {
    raw = storage.getItem(storageKey)
  } catch {
    return {}
  }
  if (raw === null || raw === '') return {}
  let parsed: unknown
  try {
    parsed = JSON.parse(raw)
  } catch {
    return {}
  }
  if (typeof parsed !== 'object' || parsed === null || Array.isArray(parsed)) return {}
  return parsed as Record<string, unknown>
}

/**
 * 通用本地页条适配器（#1369 抽出，唯一实现）：`storageKey` 下按页面标识分条，
 * **写前重读、只替换当前页面**。
 *
 * 写前重读是必须的：交易数据页用 `v-show` 同时挂载各 tab（五张列定制表各有自己的列状态与
 * 各自的行排序），每个实例都持有载入时的快照；若直接把内存快照整份写回，后保存的实例会
 * 覆盖另一个 tab 刚写入的状态——表现为「改了委托表的顺序，持仓表的状态被清空」（列宽模块
 * #793 踩过同型）。列状态（`createTableColumnStateAdapter`）与行排序
 * （`useTableRowSort` 的 `createTableRowSortAdapter`）都只给存储键 + 用户命名空间包装，
 * 读写语义共用这一份实现，不各写一份 `loadMap` / `write`。
 */
export function createLocalPageMapAdapter<TPageState>(
  storageKey: string,
  storage: TableColumnStateStorage | null,
): LocalPageMapAdapter<TPageState> {
  return {
    read(pageId) {
      if (storage === null) return null
      const map = loadPageMap(storage, storageKey)
      return Object.prototype.hasOwnProperty.call(map, pageId) ? map[pageId] : null
    },
    write(pageId, state) {
      if (storage === null) return
      const map = loadPageMap(storage, storageKey)
      if (state === null) delete map[pageId]
      else map[pageId] = state
      try {
        if (Object.keys(map).length === 0) storage.removeItem(storageKey)
        else storage.setItem(storageKey, JSON.stringify(map))
      } catch {
        // 持久化是尽力而为：本次会话的内存状态已更新（隐私模式 / 配额满）
      }
    },
  }
}

/**
 * 生产适配器（列状态）：单个 localStorage 键下按页面标识分条，写前重读、只替换当前页面。
 * 读写语义在 {@link createLocalPageMapAdapter}（与行排序共用同一份实现）。
 */
export function createTableColumnStateAdapter(
  options: TableColumnStateAdapterOptions = {},
): TableColumnStateAdapter {
  const storage = options.storage === undefined ? defaultTableColumnStateStorage() : options.storage
  return createLocalPageMapAdapter<TableColumnState>(TABLE_COLUMN_STATE_STORAGE_KEY, storage)
}

/** 字符串数组字段的防御式读取：非数组 / 混入非字符串 = 整段字段不可信（null），字符串去重 */
function stringList(value: unknown): string[] | null {
  if (!Array.isArray(value)) return null
  const out: string[] = []
  for (const item of value) {
    if (typeof item !== 'string') return null
    if (!out.includes(item)) out.push(item)
  }
  return out
}

/** 宽度的防御式读取：非数字 / 非有限值丢弃，其余 clamp 到合法区间 */
function widthRecord(value: unknown): Record<string, number> {
  if (typeof value !== 'object' || value === null || Array.isArray(value)) return {}
  const out: Record<string, number> = {}
  for (const [key, width] of Object.entries(value as Record<string, unknown>)) {
    if (typeof width !== 'number' || !Number.isFinite(width)) continue
    out[key] = clampColumnWidthOverride(width)
  }
  return out
}

/**
 * 默认列状态：声明顺序 + 默认可见（`defaultVisible !== false`；含 hiddenBelow 列，窄屏规则在
 * 渲染层）+ 无宽度覆盖。`order` 仍含全部列（隐藏列可被用户勾回）；固定核心列（#1231）
 * 不进入 order / visible，故默认状态只覆盖可调列。
 */
export function defaultTableColumnState(columns: readonly TableColumnLike[]): TableColumnState {
  const order = columns.map(column => column.key)
  return {
    version: TABLE_COLUMN_STATE_VERSION,
    order,
    visible: columns.filter(column => column.defaultVisible !== false).map(column => column.key),
    widths: {},
  }
}

/**
 * 两份宽度覆盖是否逐键同值（列宽提交前比较，避免无谓替换状态对象）。
 * 导出供共享本地模式（数据浏览器 `dataBrowserColumnWidths.ts`，#1178）复用同一比较口径。
 */
export function sameWidthRecord(
  left: Readonly<Record<string, number>>,
  right: Readonly<Record<string, number>>,
): boolean {
  const leftKeys = Object.keys(left)
  const rightKeys = Object.keys(right)
  return leftKeys.length === rightKeys.length
    && leftKeys.every(key => right[key] === left[key])
}

/** 两份列状态是否逐字段相同（列集合变化时避免无谓改写状态对象） */
function sameTableColumnState(left: TableColumnState, right: TableColumnState): boolean {
  if (left.version !== right.version) return false
  if (left.order.length !== right.order.length
    || left.order.some((key, index) => key !== right.order[index])) return false
  if (left.visible.length !== right.visible.length
    || left.visible.some((key, index) => key !== right.visible[index])) return false
  return sameWidthRecord(left.widths, right.widths)
}

/**
 * 持久化值 → 当前列数组的**生效状态**（唯一的规范化入口，纯函数）。
 *
 * - 版本号不符 / 非对象 / 缺版本 → 默认状态（不做猜测式迁移：结构没有迁移器时，
 *   猜错会把某列的宽度/显隐套到别的列上，比回到出厂更糟）
 * - 未知列：order / visible / widths 三处都丢弃
 * - 新增列：**追加到 order 末尾**（不是按声明位置插入——声明位置只用于「整份默认状态」；
 *   追加能保住用户已经排好的既有顺序），不在旧 order / visible 里出现过 → 按列元数据
 *   `defaultVisible`（缺省 true）决定可见性
 * - 表示层收敛：visible 恒为 order 的子序列，`widths` 只保留当前列的 key；固定宽列
 *   （`fixedWidth`）的宽度条目直接丢弃（固定列不参与覆盖）
 * - 固定核心列（#1231，第 3 参）：只纳入 `widths`（与可调列同口径，固定宽列仍丢弃覆盖），
 *   `order` / `visible` 仍只认可调列 `columns`——持久化里出现核心列 key 一律按未知列丢弃；
 *   2 参调用（缺省 `fixedCoreColumns = []`）行为不变
 * - `visible` 字段缺失 / 非数组（旧版本或手改坏）→ 显隐不可信，回落**默认可见性**
 *   （`defaultVisible !== false` 的列；不是「全部可见」）：把坏字段解读成「用户隐藏了全部列」
 *   会让表格一列都不渲染，比回到出厂更糟
 */
export function normalizeTableColumnState(
  raw: unknown,
  columns: readonly TableColumnLike[],
  fixedCoreColumns: readonly TableColumnLike[] = [],
): TableColumnState {
  if (typeof raw !== 'object' || raw === null || Array.isArray(raw)) {
    return defaultTableColumnState(columns)
  }
  const record = raw as Record<string, unknown>
  if (record.version !== TABLE_COLUMN_STATE_VERSION) return defaultTableColumnState(columns)

  const columnByKey = new Map(columns.map(column => [column.key, column]))
  const knownKeys = new Set(columnByKey.keys())
  // 宽度集合 = 可调列 ∪ 固定核心列（同 key 时以可调列为准）
  const widthColumnByKey = new Map<string, TableColumnLike>()
  for (const column of fixedCoreColumns) widthColumnByKey.set(column.key, column)
  for (const column of columns) widthColumnByKey.set(column.key, column)
  const defaultVisibleKeys = new Set(
    columns.filter(column => column.defaultVisible !== false).map(column => column.key),
  )
  const storedOrder = stringList(record.order) ?? []
  const order = storedOrder.filter(key => knownKeys.has(key))
  for (const key of knownKeys) {
    if (!order.includes(key)) order.push(key)
  }

  const widths: Record<string, number> = {}
  for (const [key, width] of Object.entries(widthRecord(record.widths))) {
    const column = widthColumnByKey.get(key)
    if (column === undefined) continue
    if (fixedColumnWidth(column) !== null) continue
    widths[key] = width
  }

  const storedVisible = stringList(record.visible)
  // 显隐字段缺失/损坏 → 回落默认可见性（defaultVisible）；空数组是**合法**状态（用户主动隐藏了全部列）
  if (storedVisible === null) {
    return {
      version: TABLE_COLUMN_STATE_VERSION,
      order,
      visible: order.filter(key => defaultVisibleKeys.has(key)),
      widths,
    }
  }
  // 「旧状态里出现过」= 用户对它做过选择（含显式隐藏）；没出现过 = 新增列 → 回落默认可见性
  const knownToUser = new Set([...storedOrder, ...storedVisible])
  const visibleSet = new Set(storedVisible)
  const visible = order.filter(key => (
    knownToUser.has(key) ? visibleSet.has(key) : defaultVisibleKeys.has(key)
  ))

  return { version: TABLE_COLUMN_STATE_VERSION, order, visible, widths }
}

// ===== 纯状态变换（全部返回新对象；无变化时返回入参本身，避免无谓落盘） =====

/** 列在生效顺序里的下标（未知列 = -1） */
function orderIndex(state: TableColumnState, key: string): number {
  return state.order.indexOf(key)
}

/** 上移（delta = -1）/ 下移（delta = 1）一列；越界与未知列原样返回 */
export function moveTableColumn(
  state: TableColumnState,
  key: string,
  delta: -1 | 1,
): TableColumnState {
  const index = orderIndex(state, key)
  const target = index + delta
  if (index < 0 || target < 0 || target >= state.order.length) return state
  const order = [...state.order]
  const [moved] = order.splice(index, 1)
  order.splice(target, 0, moved!)
  // visible 收敛为 order 顺序，避免两份顺序各自漂移
  const visibleSet = new Set(state.visible)
  return { ...state, order, visible: order.filter(item => visibleSet.has(item)) }
}

/** 设置一列的显隐；未知列原样返回 */
export function setTableColumnVisibility(
  state: TableColumnState,
  key: string,
  visible: boolean,
): TableColumnState {
  if (orderIndex(state, key) < 0) return state
  const isVisible = state.visible.includes(key)
  if (isVisible === visible) return state
  return {
    ...state,
    visible: state.order.filter(item => (item === key ? visible : state.visible.includes(item))),
  }
}

/**
 * 写一列的宽度覆盖（clamp 后存储）；未知列不写入。
 *
 * `fixedCoreKeys`（#1231）：固定核心列的 key 列表——它们不在 `state.order` 里，但属于
 * 共享列宽引擎的宽度集合，允许写入 `widths`（缺省 `[]` 时行为不变）。
 */
export function setTableColumnWidth(
  state: TableColumnState,
  key: string,
  width: number,
  fixedCoreKeys: readonly string[] = [],
): TableColumnState {
  if (orderIndex(state, key) < 0 && !fixedCoreKeys.includes(key)) return state
  return { ...state, widths: { ...state.widths, [key]: clampColumnWidthOverride(width) } }
}

/** 清空全部宽度覆盖（「重置列宽」= 回到默认自适应宽度；顺序与显隐不动） */
export function clearTableColumnWidths(state: TableColumnState): TableColumnState {
  if (Object.keys(state.widths).length === 0) return state
  return { ...state, widths: {} }
}

/** 某列当前宽度：固定宽 > 用户覆盖（clamp 64–1200，含固定核心列）> 自适应（无行数据时只按表头 + 显式 minWidth） */
export function tableColumnWidth(state: TableColumnState, column: TableColumnLike): number {
  return resolveColumnWidth(column, state.widths[column.key], adaptiveColumnWidth(column, []))
}

/** 组合式函数的输入 */
export interface UseTableColumnStateOptions<T extends TableColumnLike, TRow = unknown> {
  /** 页面标识（页面 + tab）：持久化分条的第一级键，交易数据页五表与仪表盘三表（#1122 / #1177）互不串台 */
  pageId: string
  /**
   * 当前表的列数组（声明顺序 = 默认顺序）。
   *
   * 静态数组（#854 / #858 五张交易数据表）与响应式来源（#1122 仪表盘「操作」列按 admin 条件
   * 动态出现）都接受：变化时按 `normalizeTableColumnState` 收敛内存状态，不落盘、不上行。
   */
  columns: MaybeRefOrGetter<readonly T[]>
  /**
   * 固定核心列（#1231）：不进入 order / visible / 列设置、不可隐藏或调整列顺序（可参与行排序），但纳入共享列宽引擎
   * （自适应宽度按核心 + 可调全部列测量，拖拽 / 键盘覆盖写同一状态对象的 widths，只存本地不上行）。
   *
   * 缺省 = 无固定核心列。同 key 时以可调列 `columns` 为准。#1232 委托 / 资金表复用同一机制。
   */
  fixedCoreColumns?: MaybeRefOrGetter<readonly T[]>
  /** 持久化适配器（#859 注入点）；缺省 = localStorage */
  adapter?: TableColumnStateAdapter
  /** 是否窄屏（<md）；缺省 = 断点单源 `useBreakpoint().isMobile`（测试注入） */
  isNarrow?: () => boolean
  /**
   * 已加载行集合（#1175）：自适应列宽只按它测量、**不按可见行**（虚拟表滚动不抖动）；
   * 缺省 = 无行，只按表头 + 显式 minWidth。
   */
  loadedRows?: MaybeRefOrGetter<readonly TRow[]>
  /** 行 → 该列展示文本（与模板逐字一致；状态列等可返回数组按行取最宽）；缺省 = 不测量行内容 */
  cellText?: (row: TRow, column: T) => ColumnCellText
  /** 文字测量函数（单测注入独立 oracle）；缺省 = 共享引擎的 canvas / 确定性估算回落 */
  measureText?: ColumnTextMeasure
  /** 表头字体（canvas 测宽用）；缺省 = 共享引擎 `DEFAULT_COLUMN_HEADER_FONT`（11px / 500） */
  headerFont?: string
  /**
   * 单元格字体（canvas 测宽用）；缺省 = 共享引擎 `DEFAULT_COLUMN_CELL_FONT`（15px / 400）。
   * 交易数据页五表传 `TRADING_COLUMN_CELL_FONT`（12px / 400，与 `.td-*` 行 `--body-sm-font-size` 一致）。
   * 列元数据 `cellFont` 优先于此值（#1304：按列实际渲染字重测宽与截断判定同源）。
   */
  cellFont?: string
}

/** 组合式函数的公开面（tab 解构后模板直接消费） */
export interface TableColumnStateController<T extends TableColumnLike> {
  /** 生效状态（持久化的唯一对象）；改状态请走下面的动作 */
  state: Ref<TableColumnState>
  /** 生效顺序的全部可调列（含隐藏列），元素是调用方的列对象；固定核心列（#1231）不进 order / 列设置 */
  orderedColumns: ComputedRef<readonly T[]>
  /** 当前视口下**实际渲染**的列（用户可见 ∩ 非窄屏隐藏） */
  visibleColumns: ComputedRef<readonly T[]>
  /** 用户偏好可见的列 key（面板复选框的勾选依据，与视口无关） */
  visibleKeys: ComputedRef<readonly string[]>
  /** 声明了 `hiddenBelow` 的列 key（面板据此提示「窄屏下不显示」） */
  narrowHiddenKeys: ComputedRef<readonly string[]>
  /** 该列当前是否渲染（可调列按可见性，固定核心列恒 true，未知列 false） */
  isColumnVisible: (key: string) => boolean
  /** 该列自适应宽度（px，不受用户覆盖影响；含固定核心列）：表头测量 / 调试用 */
  adaptiveWidthOf: (column: T) => number
  /** 该列当前宽度（px，含固定核心列）：表头 `aria-valuenow` 与行内宽度同源 */
  columnWidthOf: (column: T) => number
  /** 表头单元格 style（可调列：宽度 + flex order；固定核心列：仅宽度） */
  columnStyleOf: (column: T) => CSSProperties
  /** 数据行单元格 style；可调列隐藏返回 `display: none`，固定核心列恒 `{ width }`，列 key 未知是编程错误 */
  cellStyle: (key: string) => CSSProperties
  /** 是否正在拖拽列宽（视图据此切换光标、禁掉文本选择） */
  isColumnResizing: Ref<boolean>
  /** 当前是否有任何宽度覆盖（含固定核心列；「重置列宽」按钮的禁用依据） */
  hasWidthOverrides: ComputedRef<boolean>
  startColumnResize: (event: MouseEvent, column: T) => void
  nudgeColumnWidth: (event: KeyboardEvent, column: T) => boolean
  /** 单列重置（双击列边界）：清除该列覆盖、回到自适应宽度，立即持久化 */
  resetColumnWidth: (column: T) => void
  /** 清空宽度覆盖（回到默认自适应宽度），立即持久化 */
  resetColumnWidths: () => void
  /** 视图卸载前调用：结束半途拖拽、解除全局监听 */
  disposeColumnWidths: () => void
  canMoveColumnUp: (key: string) => boolean
  canMoveColumnDown: (key: string) => boolean
  moveColumnUp: (key: string) => void
  moveColumnDown: (key: string) => void
  setColumnVisible: (key: string, visible: boolean) => void
  toggleColumnVisible: (key: string) => void
  /** 恢复默认（顺序 / 默认可见性（含 defaultVisible）/ 清空宽度）并返回**恢复前**的状态（toast 撤销用） */
  restoreDefaults: () => TableColumnState
  /** 应用一份完整状态（撤销 / 外部注入）；会过一次规范化 */
  applyState: (state: TableColumnState) => void
  /** 注入原始持久化值（#859 服务端状态到达后调用）；同样过规范化 */
  hydrate: (raw: unknown) => void
}

export function useTableColumnState<T extends TableColumnLike, TRow = unknown>(
  options: UseTableColumnStateOptions<T, TRow>,
): TableColumnStateController<T> {
  const adapter = options.adapter ?? createTableColumnStateAdapter()
  const breakpoint = options.isNarrow === undefined ? useBreakpoint() : null
  const isNarrow = options.isNarrow ?? (() => breakpoint!.isMobile.value)
  /** 当前可用列（静态数组时是同一个常量数组；响应式来源时随依赖变更） */
  const columns = computed<readonly T[]>(() => toValue(options.columns))
  /** 固定核心列（#1231）：不进 order / visible，只纳入共享列宽引擎与 widths */
  const fixedCoreColumns = computed<readonly T[]>(() => (
    options.fixedCoreColumns === undefined ? [] : toValue(options.fixedCoreColumns)
  ))
  /** 共享列宽引擎的列集合：核心列在前、可调列在后（key 去重，同 key 以可调列为准） */
  const widthColumns = computed<readonly T[]>(() => {
    const adjustableKeys = new Set(columns.value.map(column => column.key))
    return [
      ...fixedCoreColumns.value.filter(column => !adjustableKeys.has(column.key)),
      ...columns.value,
    ]
  })
  const columnByKey = computed<ReadonlyMap<string, T>>(
    () => new Map(columns.value.map(column => [column.key, column])),
  )
  /** 全部列（核心 + 可调）的索引：宽度 / style / isColumnVisible 用；同 key 以可调列为准 */
  const widthColumnByKey = computed<ReadonlyMap<string, T>>(() => {
    const map = new Map<string, T>()
    for (const column of fixedCoreColumns.value) map.set(column.key, column)
    for (const column of columns.value) map.set(column.key, column)
    return map
  })

  const state = ref<TableColumnState>(
    normalizeTableColumnState(adapter.read(options.pageId), columns.value, fixedCoreColumns.value),
  )

  /**
   * 共享列宽 composable（#1175）：自适应宽度按 `loadedRows` / `cellText` 测量，覆盖值就是
   * `state.widths`（同一状态对象、同一版本号），拖拽 / 键盘 / 重置 / 自适应只有这一份实现。
   *
   * 列宽提交不走 {@link commit}：只替换 `widths`、**不标记 `userChangedColumns`**（列宽不参与
   * 跨设备同步，远端注入顺序 / 显隐时保留本地宽度）；`persist === true` 时写一次适配器。
   */
  const widthController = useColumnWidths<T, TRow>({
    columns: () => widthColumns.value,
    loadedRows: options.loadedRows,
    cellText: options.cellText,
    measureText: options.measureText,
    headerFont: options.headerFont,
    cellFont: options.cellFont,
    overrides: () => state.value.widths,
    commitWidths: (next, persist) => {
      if (!sameWidthRecord(state.value.widths, next)) {
        state.value = { ...state.value, widths: next }
      }
      if (persist) adapter.write(options.pageId, state.value)
    },
  })
  /**
   * #859：用户是否已在本机改过顺序 / 显隐。
   *
   * 远端状态是异步到达的：到达前用户可能已经从面板里改了顺序。契约 rest §4 要求这种
   * 「用户刚做的操作」不被远端覆盖（否则点一下上移，几百毫秒后被刷新回旧顺序，像是没生效）。
   * 只改列宽不算——列宽不参与同步，远端注入时保留本地 widths。
   */
  let userChangedColumns = false
  /** `hydrate` 正在提交：远端注入触发的 commit 不得把状态标成「用户已改」 */
  let applyingRemote = false

  /** 提交一份新状态：内存生效 + **一次**持久化（无变化时纯函数返回同一对象，不落盘） */
  function commit(next: TableColumnState): void {
    if (next === state.value) return
    if (!applyingRemote && (next.order !== state.value.order || next.visible !== state.value.visible)) {
      userChangedColumns = true
    }
    state.value = next
    adapter.write(options.pageId, next)
  }

  const orderedColumns = computed<readonly T[]>(() => {
    const byKey = columnByKey.value
    return state.value.order.flatMap(key => {
      const column = byKey.get(key)
      return column === undefined ? [] : [column]
    })
  })

  const visibleKeys = computed<readonly string[]>(() => state.value.visible)

  const visibleSet = computed<ReadonlySet<string>>(() => new Set(state.value.visible))

  const narrowHiddenKeys = computed<readonly string[]>(() => (
    columns.value.filter(column => column.hiddenBelow === 'md').map(column => column.key)
  ))

  const visibleColumns = computed<readonly T[]>(() => (
    orderedColumns.value.filter(column => (
      visibleSet.value.has(column.key)
      && !(isNarrow() && column.hiddenBelow === 'md')
    ))
  ))

  /** 可见列 → flex order（+1 给行选择列让位：它没有 order，默认 0 恒在最左） */
  const visibleOrder = computed<ReadonlyMap<string, number>>(() => (
    new Map(visibleColumns.value.map((column, index) => [column.key, index + 1]))
  ))

  function isColumnVisible(key: string): boolean {
    if (columnByKey.value.has(key)) return visibleOrder.value.has(key)
    // 固定核心列恒渲染（不进 order / visible）；未知列 false
    return widthColumnByKey.value.has(key)
  }

  function adaptiveWidthOf(column: T): number {
    return widthController.adaptiveWidthOf(column)
  }

  function columnWidthOf(column: T): number {
    return widthController.columnWidthOf(column)
  }

  function cellStyle(key: string): CSSProperties {
    const column = widthColumnByKey.value.get(key)
    if (column === undefined) throw new Error(`unknown column: ${key}`)
    if (!columnByKey.value.has(key)) {
      // 固定核心列（#1231）：恒渲染、不参与 flex order / 显隐，只有宽度
      return { width: `${columnWidthOf(column)}px` }
    }
    const order = visibleOrder.value.get(key)
    if (order === undefined) return { display: 'none' }
    return { width: `${columnWidthOf(column)}px`, order }
  }

  function columnStyleOf(column: T): CSSProperties {
    return cellStyle(column.key)
  }

  function canMoveColumnUp(key: string): boolean {
    return orderIndex(state.value, key) > 0
  }

  function canMoveColumnDown(key: string): boolean {
    const index = orderIndex(state.value, key)
    return index >= 0 && index < state.value.order.length - 1
  }

  function moveColumnUp(key: string): void {
    commit(moveTableColumn(state.value, key, -1))
  }

  function moveColumnDown(key: string): void {
    commit(moveTableColumn(state.value, key, 1))
  }

  function setColumnVisible(key: string, visible: boolean): void {
    commit(setTableColumnVisibility(state.value, key, visible))
  }

  function toggleColumnVisible(key: string): void {
    setColumnVisible(key, !state.value.visible.includes(key))
  }

  /** 表头列边界按下：开始拖拽（preventDefault 防止拖选文本，stopPropagation 防止触发表头排序） */
  function startColumnResize(event: MouseEvent, column: T): void {
    widthController.startResize(event, column)
  }

  /** 键盘微调：ArrowLeft 收窄 / ArrowRight 加宽（拖拽的无障碍等价入口），立即持久化 */
  function nudgeColumnWidth(event: KeyboardEvent, column: T): boolean {
    return widthController.nudgeWidth(event, column)
  }

  /** 单列重置（双击列边界）：清除该列覆盖、回到自适应宽度，立即持久化 */
  function resetColumnWidth(column: T): void {
    widthController.resetWidth(column)
  }

  function resetColumnWidths(): void {
    widthController.resetWidths()
  }

  function disposeColumnWidths(): void {
    widthController.dispose()
  }

  function restoreDefaults(): TableColumnState {
    const previous = state.value
    commit(defaultTableColumnState(columns.value))
    return previous
  }

  function applyState(next: TableColumnState): void {
    commit(normalizeTableColumnState(next, columns.value, fixedCoreColumns.value))
  }

  function hydrate(raw: unknown): void {
    applyingRemote = true
    try {
      commit(normalizeTableColumnState(raw, columns.value, fixedCoreColumns.value))
    } finally {
      applyingRemote = false
    }
  }

  // #1122：可用列集合是响应式来源时（如 admin 条件让「操作」列出现 / 消失），按同一套规范化
  // 收敛内存状态：新增列追加到末尾并默认可见、消失列从 order / visible / widths 丢弃。
  // 这是渲染层可用性变化，不是用户改列：不标记 userChangedColumns、不写存储、不上行
  // （否则换角色就会把「操作」列的可见性当成用户偏好推到服务端）。
  // #1231：固定核心列集合也走同一套收敛（核心列 width 只在仍是核心列时保留，不混入 order/visible）。
  watch([columns, fixedCoreColumns], ([nextColumns, nextFixedCoreColumns]) => {
    const reconciled = normalizeTableColumnState(state.value, nextColumns, nextFixedCoreColumns)
    if (sameTableColumnState(reconciled, state.value)) return
    state.value = reconciled
  })

  // #859：订阅远端状态（适配器不提供 watch 时完全无行为，与 #858 一致）。
  // 用户已改过顺序 / 显隐时忽略远端；hydrate 是唯一注入出口。
  if (adapter.watch !== undefined) {
    const cancel = adapter.watch(options.pageId, raw => {
      if (userChangedColumns) return
      hydrate(raw)
    })
    // 无激活 effect scope（非组件调用）时不注册清理，也不触发 Vue 的 onScopeDispose 告警
    if (getCurrentScope() !== undefined) {
      onScopeDispose(() => {
        cancel()
      })
    }
  }

  return {
    state,
    orderedColumns,
    visibleColumns,
    visibleKeys,
    narrowHiddenKeys,
    isColumnVisible,
    adaptiveWidthOf,
    columnWidthOf,
    columnStyleOf,
    cellStyle,
    isColumnResizing: widthController.isResizing,
    hasWidthOverrides: widthController.hasOverrides,
    startColumnResize,
    nudgeColumnWidth,
    resetColumnWidth,
    resetColumnWidths,
    disposeColumnWidths,
    canMoveColumnUp,
    canMoveColumnDown,
    moveColumnUp,
    moveColumnDown,
    setColumnVisible,
    toggleColumnVisible,
    restoreDefaults,
    applyState,
    hydrate,
  }
}
