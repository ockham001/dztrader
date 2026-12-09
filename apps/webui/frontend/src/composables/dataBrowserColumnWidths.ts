// 数据浏览器列宽（#734）：自适应默认宽度 / 用户拖拽覆盖 / 「表名 + 列名」localStorage 持久化。
//
// 为什么列宽必须是**显式共享值**而不是 CSS 自动布局：表头 / 过滤行 / 数据行是三个独立节点
// （数据行由 RecycleScroller 虚拟渲染），三者要逐列对齐就必须共用同一份宽度。CSS 的
// `table-layout: auto` 只在同一个 <table> 内生效，跨这三个节点无效；本票明确不引入表格库
// （#734 AC8），因此列宽由本模块统一给出、三处模板消费同一个 `columnWidthStyle()`。
//
// 三条口径：
// 1. **默认宽度自适应**：按列声明类型（`text` / `integer` / `real`）给基线宽度，再按表头
//    文本（列名长度）与主键徽标放大，clamp 到 [MIN, MAX]。**不按行内容测量**：虚拟滚动翻页
//    时可见行内容不断变化，按内容伸缩会让列宽在滚动中反复跳动（比省略号截断更难读）；
//    默认值只保证「表头完整 + 常见值可读」，个别长值靠拖拽加宽（单元格已有 title 兜底）。
// 2. **用户覆盖按「表名 + 列名」持久化**到 localStorage 的单个 JSON 键（`localStorage` 在
//    刷新后仍在），因此换表/刷新页面各自的列宽互不串台（#734 AC5）。
// 3. **重置列宽**只清当前表的覆盖、回到默认自适应（#734 AC6）；全局无覆盖时顺带删除
//    存储键，避免 localStorage 里留一个空对象。
//
// 容器无关：本模块不读 DOM、不依赖 store，输入是当前表名 ref，列元数据由调用点在
// `widthOf(column)` / `columnWidthStyle(column)` 里逐列传入；事件处理只改内存状态；
// localStorage 通过参数注入，单元测试无需挂载组件。

import type { CSSProperties, Ref } from 'vue'
import { computed, ref } from 'vue'
import type { DataBrowserColumn } from '@/types/dataBrowser'

/** localStorage 键（带版本号：列宽口径变更时升版本，旧键自然失效，不做迁移） */
export const COLUMN_WIDTHS_STORAGE_KEY = 'dztrader:data-browser:column-widths:v1'

/** 列宽下限：再窄连「主键」徽标和 4 个汉字都放不下 */
export const COLUMN_MIN_WIDTH = 80
/** 列宽上限：防止一次拖拽把某列拉到遮住整屏 */
export const COLUMN_MAX_WIDTH = 420
/** 键盘微调步长（ArrowLeft / ArrowRight），无障碍等价入口 */
export const COLUMN_WIDTH_STEP = 16

/** 文本列基线宽度（合约代码 / 交易所 / 日期等常见值不截断） */
const TEXT_BASE_WIDTH = 150
/** 整数列基线宽度（数量、序号） */
const INTEGER_BASE_WIDTH = 96
/** 浮点列基线宽度（价格、步长、合约乘数） */
const REAL_BASE_WIDTH = 112
/** 表头字号（body-xs ≈ 12px）下 ASCII 字符宽度估算 */
const HEADER_CHAR_WIDTH = 8
/** 单元格左右留白（与 `.data-view__cell` 的布局一致：行内 spacing 由列宽承担） */
const CELL_HORIZONTAL_PADDING = 24
/** 主键徽标「主键」的额外宽度 */
const PK_BADGE_WIDTH = 28

/** 「表名 → 列名 → 宽度」的本地覆盖（只在用户拖拽/键盘微调后出现） */
export type ColumnWidthOverrides = Record<string, Record<string, number>>

/** localStorage 的最小读写接口（测试注入桩；默认用 window.localStorage） */
export type ColumnWidthStorage = Pick<Storage, 'getItem' | 'setItem' | 'removeItem'>

/** 宽度收窄到合法区间并取整（非法值回落到下限） */
export function clampColumnWidth(value: number): number {
  if (!Number.isFinite(value)) return COLUMN_MIN_WIDTH
  return Math.round(Math.min(COLUMN_MAX_WIDTH, Math.max(COLUMN_MIN_WIDTH, value)))
}

/**
 * 默认（自适应）列宽：类型基线宽度与「表头文本 + 主键徽标」取大，再 clamp。
 *
 * 列类型来自列元数据（契约 rest §2.11.2 的 `type`），不按列名猜类型；列名长度参与计算
 * 保证长表头（如 `last_trade_date`）默认不截断。
 */
export function autoColumnWidth(column: DataBrowserColumn): number {
  const base = column.type === 'text'
    ? TEXT_BASE_WIDTH
    : column.type === 'integer' ? INTEGER_BASE_WIDTH : REAL_BASE_WIDTH
  const headerWidth = column.name.length * HEADER_CHAR_WIDTH + CELL_HORIZONTAL_PADDING
    + (column.primary_key ? PK_BADGE_WIDTH : 0)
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
  for (const [table, widths] of Object.entries(parsed as Record<string, unknown>)) {
    if (typeof widths !== 'object' || widths === null || Array.isArray(widths)) continue
    const entry: Record<string, number> = {}
    for (const [column, width] of Object.entries(widths as Record<string, unknown>)) {
      if (typeof width !== 'number' || !Number.isFinite(width)) continue
      entry[column] = clampColumnWidth(width)
    }
    if (Object.keys(entry).length > 0) overrides[table] = entry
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

/** 组合式函数的输入：当前表名（来自 store）+ 可选的 localStorage 注入 */
export interface DataBrowserColumnWidthsOptions {
  tableName: Ref<string>
  /** 可选注入（单测用）；缺省 = window.localStorage */
  storage?: ColumnWidthStorage | null
}

/** 拖拽会话：起点 X 与起点宽度（mousemove 只做差值，不累乘） */
interface ResizeSession {
  table: string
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
export function useDataBrowserColumnWidths(options: DataBrowserColumnWidthsOptions) {
  const storage = options.storage === undefined ? defaultStorage() : options.storage
  const overrides = ref<ColumnWidthOverrides>(loadColumnWidthOverrides(storage))
  /** 是否正在拖拽（视图据此切换光标、禁掉文本选择） */
  const isResizing = ref(false)

  let session: ResizeSession | null = null

  /** 某列当前宽度：本地覆盖优先，否则默认自适应 */
  function widthOf(column: DataBrowserColumn): number {
    const saved = overrides.value[options.tableName.value]?.[column.name]
    return saved === undefined ? autoColumnWidth(column) : clampColumnWidth(saved)
  }

  /** 列宽 style：模板三处（表头 / 过滤行 / 数据行）共用，避免各拼一次 `...px` */
  function columnWidthStyle(column: DataBrowserColumn): CSSProperties {
    return { width: `${widthOf(column)}px` }
  }

  /** 当前表是否有本地覆盖（「重置列宽」按钮的禁用依据） */
  const hasOverrides = computed<boolean>(() => {
    const table = options.tableName.value
    return Object.keys(overrides.value[table] ?? {}).length > 0
  })

  function persist(): void {
    saveColumnWidthOverrides(overrides.value, storage)
  }

  /** 写一列的覆盖（只在内存里；持久化由 persist 在事件结束时做） */
  function applyWidth(table: string, column: string, width: number): void {
    overrides.value = {
      ...overrides.value,
      [table]: { ...(overrides.value[table] ?? {}), [column]: clampColumnWidth(width) },
    }
  }

  function handleMouseMove(event: MouseEvent): void {
    if (session === null) return
    event.preventDefault()
    applyWidth(session.table, session.column, session.startWidth + (event.clientX - session.startX))
  }

  function handleMouseUp(): void {
    if (session === null) return
    const { table, column } = session
    session = null
    isResizing.value = false
    removeWindowListeners()
    // 纯点击（没有移动）且该列原本无覆盖时不落存储：避免留下一条等于默认值的记录
    if (overrides.value[table]?.[column] !== undefined) persist()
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
  function startResize(event: MouseEvent, column: DataBrowserColumn): void {
    if (event.button !== 0) return
    event.preventDefault()
    event.stopPropagation()
    session = {
      table: options.tableName.value,
      column: column.name,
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
  function nudgeWidth(event: KeyboardEvent, column: DataBrowserColumn): boolean {
    const delta = event.key === 'ArrowLeft'
      ? -COLUMN_WIDTH_STEP
      : event.key === 'ArrowRight' ? COLUMN_WIDTH_STEP : 0
    if (delta === 0) return false
    event.preventDefault()
    applyWidth(options.tableName.value, column.name, widthOf(column) + delta)
    persist()
    return true
  }

  /** 重置当前表的列宽覆盖：回到默认自适应并立即持久化（#734 AC6） */
  function resetColumnWidths(): void {
    const table = options.tableName.value
    if (overrides.value[table] === undefined) return
    const next = { ...overrides.value }
    delete next[table]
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
