/**
 * 原生表格列宽的**共享引擎本地模式**（#1179 / ADR 0095）：其余原生 `<table>`（策略页策略表、
 * 交易账户卡片账户表、出入金当日流水表、行情源前置表、风控各表等）接入同一套列宽行为。
 *
 * ## 口径
 * - 只接列宽（本地模式）：**无列设置对话框、无显隐 / 排序**；列始终按调用方声明的 `columns`
 *   顺序渲染。八张数据密集表仍走 `useTableColumnState`（顺序 / 显隐 / 同步）。
 * - 默认宽度 = 共享引擎 `adaptiveColumnWidth`：clamp(ceil(max(表头宽 + extraHeaderWidth,
 *   已加载行该列最宽值, 显式 minWidth) + 水平内边距), 64, 640)；列类型 `kind` 只作元数据、
 *   不参与宽度；固定宽列（工具列 / 固定列）直接返回 `fixedWidth`，不参与自适应、拖拽与覆盖。
 * - 用户覆盖 = 拖拽 / 键盘微调（±16px，64–1200px），覆盖优先于自适应且不随新数据变化；双击
 *   列边界（`resetColumnWidth`）清该列覆盖、`resetColumnWidths` 清当前表全部覆盖。
 * - 数据单元格 `title` 与测宽同源：`columnTextTruncated` 按列级 / 全局 `cellFont` 与
 *   `horizontalPadding` 判定（原生 `.ds-table` 20px；缺省 24；#1304 列级 `cellFont` 优先），
 *   仅截断时返回全文。
 * - 持久化并入 `useTableColumnState` 的标准页条对象：`dztrader:table-column-state:v1:<user_id>`
 *   本地键里当前 `pageId` 的页条（写前重读 / 只替换当前页由 `createTableColumnStateAdapter`
 *   负责；读时经 `normalizeTableColumnState` 规范化——未知列忽略、固定宽列覆盖丢弃、越界宽度
 *   夹到 64–1200）。缺省适配器 = `createUserScopedTableColumnStateAdapter()`（按用户命名空间、
 *   只本地、不碰服务端偏好）。
 *
 * ## 容器无关
 * 本模块不读 DOM、不依赖 store；`pageId` / 列 / 已加载行 / 字体 / 内边距 / 持久化适配器均由调用点
 * 注入，事件处理只改内存状态并委托共享 `useColumnWidths`，单元测试无需挂载组件。
 */
import { computed, getCurrentScope, onScopeDispose, ref, toValue, watch } from 'vue'
import type { CSSProperties, ComputedRef, MaybeRefOrGetter, Ref } from 'vue'
import { columnTextTruncated, fixedColumnWidth } from './columnWidthEngine'
import type {
  ColumnCellText,
  ColumnTextMeasure,
  ColumnWidthKind,
} from './columnWidthEngine'
import { useColumnWidths } from './useColumnWidths'
import {
  defaultTableColumnState,
  normalizeTableColumnState,
  sameWidthRecord,
} from './useTableColumnState'
import type {
  TableColumnLike,
  TableColumnState,
  TableColumnStateAdapter,
} from './useTableColumnState'
import { createUserScopedTableColumnStateAdapter } from './tableColumnStateSync'

/** 原生表格列元数据：`key` / `label` / `kind` 必有（`kind` 仅类型元数据、不参与测宽），其余可选 */
export interface NativeTableColumn extends TableColumnLike {
  key: string
  label: string
  kind: ColumnWidthKind
}

/** `useNativeTableColumnWidths` 的输入（全部可注入，便于单测） */
export interface UseNativeTableColumnWidthsOptions<TColumn extends NativeTableColumn, TRow = unknown> {
  /** 页面标识（持久化分条；各表互不串台）。空串 = 不读写持久化（只按当前列给默认状态） */
  pageId: string
  /** 当前表的列数组（声明顺序 = 渲染顺序）；列集合变化时先结束拖拽再重载当前页条 */
  columns: MaybeRefOrGetter<readonly TColumn[]>
  /** 已加载行集合（**不按可见行**；缺省 = 无行，只按表头 + 显式 minWidth） */
  loadedRows?: MaybeRefOrGetter<readonly TRow[]>
  /** 行 → 该列展示文本（与模板逐字一致；数组按行取最宽）；缺省 = 不测量行内容 */
  cellText?: (row: TRow, column: TColumn) => ColumnCellText
  /** 文字测量函数（单测注入独立 oracle）；缺省 = 共享引擎的 canvas / 确定性估算回落 */
  measureText?: ColumnTextMeasure
  /** 表头字体；缺省 = 共享引擎 `DEFAULT_COLUMN_HEADER_FONT`；原生 `.ds-table` 传 `NATIVE_TABLE_HEADER_FONT` */
  headerFont?: string
  /**
   * 单元格字体；缺省 = 共享引擎 `DEFAULT_COLUMN_CELL_FONT`（15px / 400，与 `.ds-table td` 一致）。
   * 列元数据 `cellFont` 优先于此值（#1304：按列实际渲染字重测宽与截断判定同源）。
   */
  cellFont?: string
  /**
   * 单元格水平内边距合计（px，列宽公式与 `cellTitle` 截断判定共用）；缺省 24（共享引擎缺省）。
   * 原生 `.ds-table`（左右各 10px，`--spacer-8` = 10px）传 `NATIVE_TABLE_CELL_HORIZONTAL_PADDING`（20）。
   */
  horizontalPadding?: number
  /** 持久化适配器；缺省 = 按用户命名空间的纯本地适配器（`createUserScopedTableColumnStateAdapter()`） */
  adapter?: TableColumnStateAdapter
}

/** 组合式函数的公开面 */
export interface NativeTableColumnWidthsController<TColumn extends NativeTableColumn> {
  /** 某列当前生效宽度（px）：固定宽 > 覆盖 > 自适应 */
  columnWidthOf: (column: TColumn) => number
  /** 某列自适应宽度（px，不受覆盖影响） */
  adaptiveWidthOf: (column: TColumn) => number
  /** 列宽 style：表头 / 数据单元格共用（`{ width: '<px>px' }`） */
  columnWidthStyle: (column: TColumn) => CSSProperties
  /** 该列是否可调宽（固定宽列 = false：不渲染拖拽手柄、不消费方向键） */
  isColumnResizable: (column: TColumn) => boolean
  /**
   * 单元格 `title`：按当前生效宽度与列级 / 全局 `cellFont`、`horizontalPadding` 判定，
   * 仅截断时返回全文（数组按空格连接；未截断返回 `undefined`）
   */
  cellTitle: (text: ColumnCellText, column: TColumn) => string | undefined
  /** 当前页条是否有宽度覆盖（「重置列宽」的禁用依据） */
  hasOverrides: ComputedRef<boolean>
  /** 是否正在拖拽（视图据此切换光标、禁掉文本选择） */
  isResizing: Ref<boolean>
  /** 表头列边界按下：开始拖拽 */
  startResize: (event: MouseEvent, column: TColumn) => void
  /** 键盘微调：ArrowLeft / ArrowRight ±16px 并立即持久化 */
  nudgeWidth: (event: KeyboardEvent, column: TColumn) => boolean
  /** 单列重置（双击列边界）：清除该列覆盖、回到自适应并立即持久化 */
  resetColumnWidth: (column: TColumn) => void
  /** 全部重置：清空当前表全部覆盖并立即持久化 */
  resetColumnWidths: () => void
  /** 视图卸载前调用：结束半途拖拽、解除全局监听 */
  dispose: () => void
}

/**
 * 原生表格列宽组合式函数（#1179）：内部用共享 `useColumnWidths` 承载自适应 / 拖拽 / 键盘 /
 * 重置，覆盖值与持久化落在 `useTableColumnState` 的标准页条对象里（当前 `pageId`），读时经
 * `normalizeTableColumnState` 规范化、写时只替换当前页条的 `widths`。
 *
 * 列集合变化：先 `dispose()` 结束半途拖拽，再按当前页条重新规范化（已移除列的覆盖丢弃）。
 */
export function useNativeTableColumnWidths<
  TColumn extends NativeTableColumn,
  TRow = unknown,
>(
  options: UseNativeTableColumnWidthsOptions<TColumn, TRow>,
): NativeTableColumnWidthsController<TColumn> {
  const adapter = options.adapter ?? createUserScopedTableColumnStateAdapter()
  const columns = computed<readonly TColumn[]>(() => toValue(options.columns))

  /** 当前页条：空 pageId / 空列 → 默认状态（不读持久化）；否则读取并按当前列规范化 */
  function loadCurrentPage(): TableColumnState {
    const current = columns.value
    if (options.pageId === '' || current.length === 0) return defaultTableColumnState(current)
    return normalizeTableColumnState(adapter.read(options.pageId), current)
  }

  const state = ref<TableColumnState>(loadCurrentPage())

  const controller = useColumnWidths<TColumn, TRow>({
    columns,
    loadedRows: options.loadedRows,
    cellText: options.cellText,
    measureText: options.measureText,
    headerFont: options.headerFont,
    cellFont: options.cellFont,
    horizontalPadding: options.horizontalPadding,
    overrides: () => state.value.widths,
    commitWidths: (next, persist) => {
      if (!sameWidthRecord(state.value.widths, next)) {
        state.value = { ...state.value, widths: next }
      }
      if (!persist || options.pageId === '') return
      adapter.write(options.pageId, { ...state.value, widths: next })
    },
  })

  // 列集合变化：先结束半途拖拽（不落盘），再按当前页条重载状态
  watch(columns, () => {
    controller.dispose()
    state.value = loadCurrentPage()
  })

  function columnWidthOf(column: TColumn): number {
    return controller.columnWidthOf(column)
  }

  function adaptiveWidthOf(column: TColumn): number {
    return controller.adaptiveWidthOf(column)
  }

  function columnWidthStyle(column: TColumn): CSSProperties {
    return { width: `${columnWidthOf(column)}px` }
  }

  function isColumnResizable(column: TColumn): boolean {
    return fixedColumnWidth(column) === null
  }

  function cellTitle(text: ColumnCellText, column: TColumn): string | undefined {
    const truncated = columnTextTruncated(text, columnWidthOf(column), {
      column,
      cellFont: options.cellFont,
      measureText: options.measureText,
      horizontalPadding: options.horizontalPadding,
    })
    if (!truncated) return undefined
    return typeof text === 'string' ? text : text.join(' ')
  }

  function startResize(event: MouseEvent, column: TColumn): void {
    controller.startResize(event, column)
  }

  function nudgeWidth(event: KeyboardEvent, column: TColumn): boolean {
    return controller.nudgeWidth(event, column)
  }

  function resetColumnWidth(column: TColumn): void {
    controller.resetWidth(column)
  }

  function resetColumnWidths(): void {
    controller.resetWidths()
  }

  function dispose(): void {
    controller.dispose()
  }

  // 有激活 effect scope（组件内调用）时随作用域释放全局鼠标监听；无 scope（纯组合式单测）不注册
  if (getCurrentScope() !== undefined) {
    onScopeDispose(() => {
      controller.dispose()
    })
  }

  return {
    columnWidthOf,
    adaptiveWidthOf,
    columnWidthStyle,
    isColumnResizable,
    cellTitle,
    hasOverrides: controller.hasOverrides,
    isResizing: controller.isResizing,
    startResize,
    nudgeWidth,
    resetColumnWidth,
    resetColumnWidths,
    dispose,
  }
}
