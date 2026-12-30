/**
 * 共享列宽 composable（#1175 / ADR 0095）：拖拽 / 键盘微调 / 单列与全部重置 / 自适应宽度
 * 计算，**受控模式**（宽度状态与持久化由调用方持有，本模块不直接碰 storage）。
 *
 * ## 为什么受控
 *
 * 列宽覆盖与列顺序 / 显隐在 `useTableColumnState` 里是**同一个可序列化对象**（`widths` 同版本
 * 号、本地按用户隔离、`widths` 不跨设备同步）；数据浏览器等只接列宽的表（#1178 起）则需要另一
 * 套页面标识与存储。把「覆盖值从哪来 / 提交到哪去」抽成 `overrides` / `commitWidths` 两个注入
 * 函数，拖拽 / 键盘 / 重置 / 自适应公式就只有这一份实现——`useTableColumnState` 是第一个
 * 消费方，其余表格接入只声明列元数据与持久化归属。
 *
 * ## 行为口径（与既有 `useTableColumnState` 拖拽 / 键盘实现逐字一致）
 *
 * - 非左键、固定宽列不开始拖拽；mousedown `preventDefault` + `stopPropagation`；
 * - mousemove 只改内存（`persist=false`）：宽度 = `startWidth + (clientX - startX)` 再
 *   `clampColumnWidthOverride`（64–1200）；mouseup 结束会话、移除 window 监听，若该列存在
 *   覆盖则 `commitWidths({ ...overrides() }, true)`（纯点击且原本无覆盖不落盘）；
 * - ArrowLeft / ArrowRight ±16px `preventDefault` 并立即持久化；其它键返回 false；
 * - `resetWidth`（双击手柄用）/ `resetWidths`（「重置列宽」）立即持久化，无变化时 no-op；
 * - `dispose` 清会话与 window 监听；自适应宽度在 `loadedRows` / `columns` / 响应式 store
 *   变化时经 computed 重算一次，覆盖优先于自适应、不随新数据变化。
 */
import { computed, ref, toValue } from 'vue'
import type { ComputedRef, MaybeRefOrGetter, Ref } from 'vue'
import {
  COLUMN_WIDTH_STEP,
  adaptiveColumnWidth,
  clampColumnWidthOverride,
  computeAdaptiveColumnWidths,
  fixedColumnWidth,
  resolveColumnWidth,
} from './columnWidthEngine'
import type {
  ColumnCellText,
  ColumnTextMeasure,
  ColumnWidthMetadata,
} from './columnWidthEngine'

/** 组合式函数的输入（受控：覆盖值读取与提交由调用方持有） */
export interface UseColumnWidthsOptions<T extends ColumnWidthMetadata, TRow = unknown> {
  /** 当前表的列数组（声明顺序；响应式来源变化时自适应宽度重算） */
  columns: MaybeRefOrGetter<readonly T[]>
  /** 已加载行集合（**不按可见行**；虚拟表避免滚动时列宽抖动）；缺省 = 无行（只按表头 + 显式 minWidth） */
  loadedRows?: MaybeRefOrGetter<readonly TRow[]>
  /** 行 → 该列展示文本（与模板逐字一致）；缺省 = 不测量行内容 */
  cellText?: (row: TRow, column: T) => ColumnCellText
  /** 文字测量函数（单测注入独立 oracle）；缺省 = 共享引擎的 canvas / 确定性估算回落 */
  measureText?: ColumnTextMeasure
  /** 表头字体（canvas 测宽用）；缺省 = 共享引擎 `DEFAULT_COLUMN_HEADER_FONT`（11px / 500） */
  headerFont?: string
  /** 单元格字体（canvas 测宽用）；缺省 = 共享引擎 `DEFAULT_COLUMN_CELL_FONT`（15px / 400）；列元数据 `cellFont` 优先于此值（#1304） */
  cellFont?: string
  /** 单元格水平内边距合计（px）；缺省 = 共享引擎 `COLUMN_CELL_HORIZONTAL_PADDING`（24） */
  horizontalPadding?: number
  /** 读取当前覆盖（key → px）；调用方的响应式状态 */
  overrides: () => Readonly<Record<string, number>>
  /** 提交覆盖（persist=false 仅内存 / true 需落盘）；无变化时调用方应保持 no-op 语义 */
  commitWidths: (next: Record<string, number>, persist: boolean) => void
}

/** 组合式函数的公开面 */
export interface ColumnWidthsController<T extends ColumnWidthMetadata> {
  /** 各列自适应宽度（按列 key）；随 columns / loadedRows 变化重算 */
  adaptiveWidths: ComputedRef<ReadonlyMap<string, number>>
  /** 某列自适应宽度（不受覆盖影响；`aria-valuemin` 之外的表头测量 / 调试用） */
  adaptiveWidthOf: (column: T) => number
  /** 某列当前生效宽度：固定宽 > 覆盖 > 自适应 */
  columnWidthOf: (column: T) => number
  /** 是否正在拖拽（视图据此切换光标、禁掉文本选择） */
  isResizing: Ref<boolean>
  /** 当前是否有任何宽度覆盖（「重置列宽」按钮的禁用依据） */
  hasOverrides: ComputedRef<boolean>
  /** 表头列边界按下：开始拖拽 */
  startResize: (event: MouseEvent, column: T) => void
  /** 键盘微调：ArrowLeft / ArrowRight ±16px 并立即持久化 */
  nudgeWidth: (event: KeyboardEvent, column: T) => boolean
  /** 单列重置（双击列边界）：清除该列覆盖、回到自适应并立即持久化 */
  resetWidth: (column: T) => void
  /** 全部重置（「重置列宽」）：清空全部覆盖并立即持久化 */
  resetWidths: () => void
  /** 视图卸载前调用：结束半途拖拽、解除全局监听 */
  dispose: () => void
}

/** 拖拽会话：只记录起点 X 与起点宽度（mousemove 做差值，不累乘——累乘会因取整漂移） */
interface ResizeSession {
  key: string
  startX: number
  startWidth: number
}

export function useColumnWidths<T extends ColumnWidthMetadata, TRow = unknown>(
  options: UseColumnWidthsOptions<T, TRow>,
): ColumnWidthsController<T> {
  const columns = computed<readonly T[]>(() => toValue(options.columns))
  const loadedRows = computed<readonly TRow[]>(() => {
    const source = options.loadedRows
    return source === undefined ? [] : toValue(source)
  })
  const cellText = options.cellText
  const measureText = options.measureText
  const headerFont = options.headerFont
  const cellFont = options.cellFont
  const horizontalPadding = options.horizontalPadding
  const isResizing = ref(false)

  let session: ResizeSession | null = null

  /** 各列自适应宽度：只按已加载行集合测量（无 cellText / 无行时只按表头 + 显式 minWidth；列类型不参与） */
  const adaptiveWidths = computed<ReadonlyMap<string, number>>(() => {
    if (cellText === undefined) {
      return computeAdaptiveColumnWidths(
        columns.value, [] as readonly TRow[], () => '',
        { measureText, headerFont, cellFont, horizontalPadding },
      )
    }
    return computeAdaptiveColumnWidths(
      columns.value, loadedRows.value, cellText,
      { measureText, headerFont, cellFont, horizontalPadding },
    )
  })

  function adaptiveWidthOf(column: T): number {
    const fromMap = adaptiveWidths.value.get(column.key)
    if (fromMap !== undefined) return fromMap
    // 不在当前列集合里的列（如已移除的列对象）：按自身元数据、无行兜底自适应
    return adaptiveColumnWidth(column, [], { measureText, headerFont, cellFont, horizontalPadding })
  }

  function columnWidthOf(column: T): number {
    return resolveColumnWidth(column, options.overrides()[column.key], adaptiveWidthOf(column))
  }

  const hasOverrides = computed<boolean>(() => Object.keys(options.overrides()).length > 0)

  function handleMouseMove(event: MouseEvent): void {
    if (session === null) return
    event.preventDefault()
    const width = clampColumnWidthOverride(session.startWidth + (event.clientX - session.startX))
    // 拖动中只改内存（松手才落盘，避免每像素一次写）
    options.commitWidths({ ...options.overrides(), [session.key]: width }, false)
  }

  function handleMouseUp(): void {
    if (session === null) return
    const key = session.key
    session = null
    isResizing.value = false
    removeWindowListeners()
    const current = options.overrides()
    // 纯点击（没有移动）且该列原本无覆盖时不落盘：避免留下一条等于默认值的记录
    if (Object.prototype.hasOwnProperty.call(current, key)) {
      options.commitWidths({ ...current }, true)
    }
  }

  function addWindowListeners(): void {
    window.addEventListener('mousemove', handleMouseMove)
    window.addEventListener('mouseup', handleMouseUp)
  }

  function removeWindowListeners(): void {
    window.removeEventListener('mousemove', handleMouseMove)
    window.removeEventListener('mouseup', handleMouseUp)
  }

  /** 表头列边界按下：开始拖拽（preventDefault 防止拖选文本，stopPropagation 防止触发表头排序） */
  function startResize(event: MouseEvent, column: T): void {
    if (event.button !== 0) return
    if (fixedColumnWidth(column) !== null) return
    event.preventDefault()
    event.stopPropagation()
    session = {
      key: column.key,
      startX: event.clientX,
      startWidth: columnWidthOf(column),
    }
    isResizing.value = true
    addWindowListeners()
  }

  /**
   * 键盘微调：ArrowLeft 收窄 / ArrowRight 加宽（拖拽的无障碍等价入口），立即持久化。
   * 只处理这两个键；其它键、固定宽列返回 false 表示未消费（调用点决定是否继续处理）。
   */
  function nudgeWidth(event: KeyboardEvent, column: T): boolean {
    const delta = event.key === 'ArrowLeft'
      ? -COLUMN_WIDTH_STEP
      : event.key === 'ArrowRight' ? COLUMN_WIDTH_STEP : 0
    if (delta === 0) return false
    if (fixedColumnWidth(column) !== null) return false
    event.preventDefault()
    const width = clampColumnWidthOverride(columnWidthOf(column) + delta)
    options.commitWidths({ ...options.overrides(), [column.key]: width }, true)
    return true
  }

  /** 单列重置：清除该列覆盖、回到自适应并立即持久化；该列无覆盖时 no-op */
  function resetWidth(column: T): void {
    const current = options.overrides()
    if (!Object.prototype.hasOwnProperty.call(current, column.key)) return
    const next = { ...current }
    delete next[column.key]
    options.commitWidths(next, true)
  }

  /** 全部重置：清空全部覆盖并立即持久化；本来就无覆盖时 no-op */
  function resetWidths(): void {
    const current = options.overrides()
    if (Object.keys(current).length === 0) return
    options.commitWidths({}, true)
  }

  /** 视图卸载前调用：结束半途拖拽、解除全局监听 */
  function dispose(): void {
    session = null
    isResizing.value = false
    removeWindowListeners()
  }

  return {
    adaptiveWidths,
    adaptiveWidthOf,
    columnWidthOf,
    isResizing,
    hasOverrides,
    startResize,
    nudgeWidth,
    resetWidth,
    resetWidths,
    dispose,
  }
}
