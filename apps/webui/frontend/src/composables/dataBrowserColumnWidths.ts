// 表格列宽公共实现（#734 数据查询页 → #793 交易数据页四个列表 tab）：
// 自适应默认宽度 / 用户拖拽覆盖 / 「页面 + 列名」localStorage 持久化 / 重置。
//
// ## 为什么列宽必须是**显式共享值**而不是 CSS 自动布局
// 表头与数据行是不同节点（数据行由 RecycleScroller 虚拟渲染），跨节点要对齐就必须共用同一份
// 宽度。CSS 的 `table-layout: auto` 只在同一个 <table> 内生效，跨节点无效；本仓明确不引入
// 表格库，因此列宽由本模块统一给出、模板各处消费同一个 `columnWidthStyle()`。
//
// ## 消费方（宽度算法只有一份，不各写一套）
// - 数据查询页（`views/DataView.vue`，#734）：页面标识 = 当前表名，列元数据 = DB 列名 / 列类型
//   （契约 rest §2.11.2 的 `type`）/ 主键徽标；**本模块的 `useTableColumnWidths` 持久化入口
//   只剩这一个消费方**；
// - 交易数据页列表 tab（`components/trading/*Tab.vue`）：五张表（#935 起含转账流水）全部走
//   `useTableColumnState` 的统一列状态对象（顺序 / 显隐 / 宽度同一份持久化），**不再使用
//   `useTableColumnWidths` 持久化**（旧列宽入口 `useTdListColumnWidths` 与交易数据页的键读取已
//   随 #858 退役）；它们经 `useTableColumnState` 间接消费本模块的 `autoColumnWidth` /
//   `clampColumnWidth`，自身只 import `COLUMN_MIN_WIDTH` / `COLUMN_MAX_WIDTH` 两个常量。
// 差异**只在列元数据形状**（`TableColumnWidthSpec`）与持久化归属；拖拽 / 键盘行为逐字相同。
//
// ## 三条口径
// 1. **默认宽度自适应**：按列类型（`text` / `code` / `integer` / `real` / `date` / `time`）给
//    基线宽度，再按表头文本宽度与主键徽标放大，clamp 到 [MIN, MAX]。**不按行内容测量**：虚拟滚动
//    翻页时可见行内容不断变化，按内容伸缩会让列宽在滚动中反复跳动（比省略号截断更难读）；
//    默认值只保证「表头完整 + 常见值可读」，个别长值靠拖拽加宽（调用方可给 title 兜底）。
// 2. **用户覆盖按「页面 + 列名」持久化**到 localStorage 的单个 JSON 键，因此换表 / 换 tab / 刷新
//    页面各自的列宽互不串台（#734 AC5、#793 AC）。
// 3. **重置列宽**只清当前页面的覆盖、回到默认自适应；全局无覆盖时顺带删除存储键，
//    避免 localStorage 里留一个空对象。
//
// 容器无关：本模块不读 DOM、不依赖 store，输入是当前页面标识 ref，列元数据由调用点在
// `widthOf(column)` / `columnWidthStyle(column)` 里逐列传入；事件处理只改内存状态；
// localStorage 通过参数注入，单元测试无需挂载组件。

import type { CSSProperties, Ref } from 'vue'
import { computed, ref } from 'vue'

/**
 * localStorage 键（带版本号：列宽口径变更时升版本，旧键自然失效，不做迁移）。
 *
 * 字面量里的 `data-browser` 是 #734 的历史命名：本模块从数据查询页抽成两页共用后**保留原键名**，
 * 因为改键会静默丢弃用户已经拖好的列宽、零行为收益；语义上它现在是「表格列宽」而不是
 * 「数据浏览器列宽」（结构仍是「页面标识 + 列名」两层，见 {@link ColumnWidthOverrides}）。
 */
export const COLUMN_WIDTHS_STORAGE_KEY = 'dztrader:data-browser:column-widths:v1'

/** 列宽下限：再窄连「主键」徽标和 4 个汉字都放不下 */
export const COLUMN_MIN_WIDTH = 80
/** 列宽上限：防止一次拖拽把某列拉到遮住整屏 */
export const COLUMN_MAX_WIDTH = 420
/** 键盘微调步长（ArrowLeft / ArrowRight），无障碍等价入口 */
export const COLUMN_WIDTH_STEP = 16

/**
 * 列类型：决定默认基线宽度（**只影响默认值**，被拖拽覆盖后不再参与）。
 *
 * - `text`：自由文本（账户名 / 策略 ID 等可长可短的值）；
 * - `code`：标识类短文本（合约代码、交易所、账户 ID）；
 * - `integer`：整数（数量、编号）；
 * - `real`：价格 / 金额（按后端精度格式化后的定长文本）；
 * - `date`：`YYYY-MM-DD`（10 个 ASCII 字符）；
 * - `time`：`HH:MM:SS`（8 个 ASCII 字符）。
 *
 * 后三种是**展示语义**类型（SQL 列类型里没有），由交易数据页的列定义声明；数据查询页只会
 * 用到前三种（DB 列类型 `text` / `integer` / `real`）。
 */
export type ColumnWidthKind = 'text' | 'code' | 'integer' | 'real' | 'date' | 'time'

/** 各列类型的基线宽度（短表头时的默认宽度） */
const COLUMN_BASE_WIDTHS: Record<ColumnWidthKind, number> = {
  text: 150,
  code: 110,
  real: 112,
  integer: 96,
  date: 104,
  time: 88,
}

/** 表头字号（body-xs ≈ 12px）下 ASCII 字符宽度估算 */
const HEADER_CHAR_WIDTH = 8
/** 表头字号下全角字符（汉字 / 全角标点）宽度估算：12px 字面 + 1px 字距 */
const HEADER_WIDE_CHAR_WIDTH = 13
/** 单元格左右留白（由列宽承担） */
const CELL_HORIZONTAL_PADDING = 24
/** 主键徽标「主键」的额外宽度 */
const PK_BADGE_WIDTH = 28

/**
 * 列宽推导的输入：**与具体页面无关**的列元数据。
 *
 * `id` 是持久化身份（数据查询页 = DB 列名；交易数据页 = 列 key），`label` 是表头文本
 * （参与默认宽度计算，保证长表头默认不截断）。
 */
export interface TableColumnWidthSpec {
  /** 列身份 = 持久化的列名（页面内唯一） */
  id: string
  /** 表头文本（中文标签 / DB 列名） */
  label: string
  /** 列类型（决定基线宽度） */
  kind: ColumnWidthKind
  /** 主键徽标（只有数据查询页有；缺省 false） */
  primaryKey?: boolean
}

/** 「页面 → 列名 → 宽度」的本地覆盖（只在用户拖拽/键盘微调后出现） */
export type ColumnWidthOverrides = Record<string, Record<string, number>>

/** localStorage 的最小读写接口（测试注入桩；默认用 window.localStorage） */
export type ColumnWidthStorage = Pick<Storage, 'getItem' | 'setItem' | 'removeItem'>

/** 宽度收窄到合法区间并取整（非法值回落到下限） */
export function clampColumnWidth(value: number): number {
  if (!Number.isFinite(value)) return COLUMN_MIN_WIDTH
  return Math.round(Math.min(COLUMN_MAX_WIDTH, Math.max(COLUMN_MIN_WIDTH, value)))
}

/** 表头文本宽度估算：ASCII 按 8px、全角字符按 13px 累加（不测量 DOM） */
function headerTextWidth(label: string): number {
  let width = 0
  for (const char of label) {
    width += (char.codePointAt(0) ?? 0) > 0x7f ? HEADER_WIDE_CHAR_WIDTH : HEADER_CHAR_WIDTH
  }
  return width
}

/**
 * 默认（自适应）列宽：类型基线宽度与「表头文本 + 主键徽标」取大，再 clamp。
 *
 * 列类型来自列元数据（不按列名猜类型）；表头长度参与计算保证长表头（如 `last_trade_date`）
 * 默认不截断。全角字按两倍 ASCII 宽估算——中文表头（交易数据页）否则会被系统性低估。
 */
export function autoColumnWidth(column: TableColumnWidthSpec): number {
  const base = COLUMN_BASE_WIDTHS[column.kind]
  const headerWidth = headerTextWidth(column.label) + CELL_HORIZONTAL_PADDING
    + (column.primaryKey ? PK_BADGE_WIDTH : 0)
  return clampColumnWidth(Math.max(base, headerWidth))
}

/** 默认 storage：浏览器/jsdom 里是 localStorage，不可用（SSR / 隐私模式抛错）时返回 null */
function defaultStorage(): ColumnWidthStorage | null {
  try {
    return typeof localStorage === 'undefined' ? null : localStorage
  } catch {
    return null
  }
}

/**
 * 读取本地覆盖：坏 JSON / 非法结构 / 非数字宽度全部丢弃（持久化数据不可信，宁缺勿错）。
 * 读失败（storage 抛错）按「没有任何覆盖」处理。
 */
export function loadColumnWidthOverrides(
  storage: ColumnWidthStorage | null = defaultStorage(),
): ColumnWidthOverrides {
  if (storage === null) return {}
  let raw: string | null
  try {
    raw = storage.getItem(COLUMN_WIDTHS_STORAGE_KEY)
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
  const overrides: ColumnWidthOverrides = {}
  for (const [page, widths] of Object.entries(parsed as Record<string, unknown>)) {
    if (typeof widths !== 'object' || widths === null || Array.isArray(widths)) continue
    const entry: Record<string, number> = {}
    for (const [column, width] of Object.entries(widths as Record<string, unknown>)) {
      if (typeof width !== 'number' || !Number.isFinite(width)) continue
      entry[column] = clampColumnWidth(width)
    }
    if (Object.keys(entry).length > 0) overrides[page] = entry
  }
  return overrides
}

/** 写入本地覆盖；全空时删除存储键。写失败（配额满 / 隐私模式）只影响持久化，不影响本次会话 */
export function saveColumnWidthOverrides(
  overrides: ColumnWidthOverrides,
  storage: ColumnWidthStorage | null = defaultStorage(),
): void {
  if (storage === null) return
  try {
    if (Object.keys(overrides).length === 0) {
      storage.removeItem(COLUMN_WIDTHS_STORAGE_KEY)
      return
    }
    storage.setItem(COLUMN_WIDTHS_STORAGE_KEY, JSON.stringify(overrides))
  } catch {
    // 持久化是尽力而为：本次会话的拖拽结果仍然生效（内存状态已更新）
  }
}

/** 组合式函数的输入：当前页面标识（数据查询页 = 表名；交易数据页 = `trading-data:<tab>`） */
export interface TableColumnWidthsOptions {
  /** 页面标识：持久化的第一级键（页面之间互不串台） */
  pageId: Ref<string>
  /** 可选注入（单测用）；缺省 = window.localStorage */
  storage?: ColumnWidthStorage | null
}

/** 拖拽会话：起点 X 与起点宽度（mousemove 只做差值，不累乘） */
interface ResizeSession {
  page: string
  column: string
  startX: number
  startWidth: number
}

/**
 * 列宽组合式函数：`widthOf` / `columnWidthStyle` 供模板消费，`startResize` / `nudgeWidth` /
 * `resetColumnWidths` 是三个改宽入口，`hasOverrides` 驱动「重置列宽」按钮的禁用态。
 *
 * 拖拽监听挂在 window 上（鼠标移出表头后仍跟手），鼠标抬起即解除；`dispose()` 由视图在
 * 组件卸载前调用，避免拉宽到一半离开页面留下全局监听。
 */
export function useTableColumnWidths(options: TableColumnWidthsOptions) {
  const storage = options.storage === undefined ? defaultStorage() : options.storage
  const overrides = ref<ColumnWidthOverrides>(loadColumnWidthOverrides(storage))
  /** 是否正在拖拽（视图据此切换光标、禁掉文本选择） */
  const isResizing = ref(false)

  let session: ResizeSession | null = null

  /** 某列当前宽度：本地覆盖优先，否则默认自适应 */
  function widthOf(column: TableColumnWidthSpec): number {
    const saved = overrides.value[options.pageId.value]?.[column.id]
    return saved === undefined ? autoColumnWidth(column) : clampColumnWidth(saved)
  }

  /** 列宽 style：模板各处（表头 / 数据行）共用，避免各拼一次 `...px` */
  function columnWidthStyle(column: TableColumnWidthSpec): CSSProperties {
    return { width: `${widthOf(column)}px` }
  }

  /** 当前页面是否有本地覆盖（「重置列宽」按钮的禁用依据） */
  const hasOverrides = computed<boolean>(() => {
    const page = options.pageId.value
    return Object.keys(overrides.value[page] ?? {}).length > 0
  })

  /**
   * 落盘：**写前重读 storage，只替换当前页面标识的条目**。
   *
   * 同一个键下按页面标识分条，单个实例也可能为多个页面写（`DataView` 切换表名时 `pageId`
   * 是个 ref，前后是不同的页面标识）：如果直接把内存快照整份写回，后一次写入会用它载入时的
   * 旧快照覆盖别的页面刚写的列宽——表现为「拖了两个表的列宽，刷新后只剩最后一个」。因此这里以
   * storage 的最新内容为基底做单页合并。（#793 时同型问题的消费方是交易数据页各 tab 同时
   * 挂载；那些消费方自 #858 起改走 `useTableColumnState`，机制本身仍是必需的。）
   */
  function persist(): void {
    const page = options.pageId.value
    const stored = loadColumnWidthOverrides(storage)
    const current = overrides.value[page]
    if (current === undefined || Object.keys(current).length === 0) delete stored[page]
    else stored[page] = current
    overrides.value = stored
    saveColumnWidthOverrides(overrides.value, storage)
  }

  /** 写一列的覆盖（只在内存里；持久化由 persist 在事件结束时做） */
  function applyWidth(page: string, column: string, width: number): void {
    overrides.value = {
      ...overrides.value,
      [page]: { ...(overrides.value[page] ?? {}), [column]: clampColumnWidth(width) },
    }
  }

  function handleMouseMove(event: MouseEvent): void {
    if (session === null) return
    event.preventDefault()
    applyWidth(session.page, session.column, session.startWidth + (event.clientX - session.startX))
  }

  function handleMouseUp(): void {
    if (session === null) return
    const { page, column } = session
    session = null
    isResizing.value = false
    removeWindowListeners()
    // 纯点击（没有移动）且该列原本无覆盖时不落存储：避免留下一条等于默认值的记录
    if (overrides.value[page]?.[column] !== undefined) persist()
  }

  function addWindowListeners(): void {
    window.addEventListener('mousemove', handleMouseMove)
    window.addEventListener('mouseup', handleMouseUp)
  }

  function removeWindowListeners(): void {
    window.removeEventListener('mousemove', handleMouseMove)
    window.removeEventListener('mouseup', handleMouseUp)
  }

  /** 表头列边界按下：开始拖拽（`preventDefault` 防止拖选文本，`stopPropagation` 防止触发表头排序） */
  function startResize(event: MouseEvent, column: TableColumnWidthSpec): void {
    if (event.button !== 0) return
    event.preventDefault()
    event.stopPropagation()
    session = {
      page: options.pageId.value,
      column: column.id,
      startX: event.clientX,
      startWidth: widthOf(column),
    }
    isResizing.value = true
    addWindowListeners()
  }

  /**
   * 键盘微调：ArrowLeft 收窄 / ArrowRight 加宽（拖拽的无障碍等价入口）。
   * 只处理这两个键，其余键返回 false 表示未消费（由调用点决定是否继续处理）。
   */
  function nudgeWidth(event: KeyboardEvent, column: TableColumnWidthSpec): boolean {
    const delta = event.key === 'ArrowLeft'
      ? -COLUMN_WIDTH_STEP
      : event.key === 'ArrowRight' ? COLUMN_WIDTH_STEP : 0
    if (delta === 0) return false
    event.preventDefault()
    applyWidth(options.pageId.value, column.id, widthOf(column) + delta)
    persist()
    return true
  }

  /** 重置当前页面的列宽覆盖：回到默认自适应并立即持久化（#734 AC6） */
  function resetColumnWidths(): void {
    const page = options.pageId.value
    if (overrides.value[page] === undefined) return
    const next = { ...overrides.value }
    delete next[page]
    overrides.value = next
    persist()
  }

  /** 视图卸载前调用：结束半途的拖拽、解除全局监听 */
  function dispose(): void {
    session = null
    isResizing.value = false
    removeWindowListeners()
  }

  return {
    widthOf,
    columnWidthStyle,
    hasOverrides,
    isResizing,
    startResize,
    nudgeWidth,
    resetColumnWidths,
    dispose,
  }
}
