/**
 * 数据浏览器列宽的**共享引擎本地模式**（#734 数据查询页 → #793 交易数据页 → #1175 共享列宽
 * 引擎 → #1178 数据浏览器迁入引擎并退役旧键 / ADR 0095）：
 *
 * ## 口径（#1178）
 * - 默认宽度 = 共享引擎公式 `adaptiveColumnWidth`：clamp(ceil(max(表头宽 + 表头额外宽,
 *   已加载行该列最宽值, 显式 minWidth) + 水平内边距), 64, 640)；列类型 `kind` 只作元数据、
 *   不参与宽度；主键列的表头额外 +28px（「主键」徽标参与表头测量）；
 * - 用户覆盖 = 拖拽 / 键盘微调（±16px，64–1200px），覆盖优先于自适应且不随新数据变化；
 *   双击列边界清单列覆盖、`resetColumnWidths` 清当前表全部覆盖；
 * - 数据单元格 `title` 与测宽同字体判定（`columnTextTruncated` + `horizontalPadding: 0`：本页
 * 单元格是显式 px 宽、无水平内边距的 flex 项，可用内容宽 = 列宽），仅截断时返回全文；
 * - 持久化**并入列状态存储**：覆盖值写 `dztrader:table-column-state:v1:<user_id>` 本地键里
 *   当前表的 `data-browser:<表名>` 页条（标准 `TableColumnState` 的 `widths`，写前重读 /
 *   只替换当前页由 `createTableColumnStateAdapter` 负责）；读时经 `normalizeTableColumnState`
 *   规范化（未知列忽略、新增列回落默认顺序与可见性、非法 / 越界宽度收窄或丢弃）。本页只改
 *   `widths`：不做列显隐 / 排序 UI，列仍按调用方的声明顺序渲染；
 *   缺省适配器 = `createUserScopedTableColumnStateAdapter()`（按用户命名空间、只本地、不碰服务端）；
 * - **已退役的旧全局键** `dztrader:data-browser:column-widths:v1`（#734 遗产、无用户隔离）：
 *   #1178 起生产代码**不读、不写、不迁移**；`COLUMN_WIDTHS_STORAGE_KEY` 仅作为已退役常量保留，
 *   供既有回归 spec 断言旧键不再参与（不删常量的唯一原因）。
 *
 * ## 容器无关
 * 本模块不读 DOM、不依赖 store；表名 / 列 / 已加载行 / 持久化适配器均由调用点注入，
 * 事件处理只改内存状态并委托共享 `useColumnWidths`，单元测试无需挂载组件。
 */
import { computed, getCurrentScope, onScopeDispose, ref, toValue, watch } from 'vue'
import type { CSSProperties, ComputedRef, MaybeRefOrGetter, Ref } from 'vue'
import {
  columnTextTruncated,
} from './columnWidthEngine'
import type {
  ColumnCellText,
  ColumnTextMeasure,
  ColumnWidthKind,
  ColumnWidthMetadata,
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

/**
 * 已退役的旧全局列宽键（#734 遗产；无用户隔离）。
 *
 * #1178 起生产代码**不读、不写、不迁移**；仅保留常量供既有回归 spec 断言「旧键不再参与」。
 */
export const COLUMN_WIDTHS_STORAGE_KEY = 'dztrader:data-browser:column-widths:v1'

/** 数据浏览器在列状态存储里的页面标识前缀（`data-browser:<表名>`） */
export const DATA_BROWSER_PAGE_ID_PREFIX = 'data-browser:'

/** 数据浏览器页面标识：`data-browser:<表名>`（各表列宽互不串台；旧数据不迁移） */
export function dataBrowserPageId(tableName: string): string {
  return `${DATA_BROWSER_PAGE_ID_PREFIX}${tableName}`
}

/** 主键徽标「主键」的表头额外宽度（px）：数据浏览器专有（表头旁多一个徽标） */
export const DATA_BROWSER_PK_BADGE_WIDTH = 28

/**
 * 数据浏览器列的过滤行控件最小宽（px）：过滤行与表头 / 数据行同列宽，每列含运算符下拉 +
 * 值输入（日期列为起止两个输入，见 `DataView.vue` 的 `.data-view__cell--filter`）。96 与
 * 过滤行 96–168px 的既有设计区间一致；显式 `minWidth` 是唯一列最小宽来源（列类型不参与宽度），
 * 过滤控件不被挤压 / 裁剪。
 */
export const DATA_BROWSER_FILTER_COLUMN_MIN_WIDTH = 96

/**
 * 数据浏览器列元数据：`DataBrowserColumn` 结构上可赋给它
 * （`type` 是 `ColumnWidthKind` 的子集 `text` / `integer` / `real`）。
 */
export interface DataBrowserWidthColumn {
  name: string
  type: ColumnWidthKind
  primary_key: boolean
}

/** 内部列元数据（满足 `TableColumnLike`：key / label / kind 必有，供规范化使用） */
type BrowserColumnMetadata = TableColumnLike

function columnMetadataFor(column: DataBrowserWidthColumn): BrowserColumnMetadata {
  return {
    key: column.name,
    label: column.name,
    kind: column.type,
    minWidth: DATA_BROWSER_FILTER_COLUMN_MIN_WIDTH,
    extraHeaderWidth: column.primary_key ? DATA_BROWSER_PK_BADGE_WIDTH : 0,
  }
}

/**
 * 列元数据 → 共享引擎列宽元数据：key / label 取列名（DB 列名即表头文本）、
 * kind 取列类型（列类型元数据，不参与宽度计算）、过滤行控件显式最小宽 96px、主键徽标参与表头测量（+28px）。
 */
export function dataBrowserColumnWidthMetadata(column: DataBrowserWidthColumn): ColumnWidthMetadata {
  return columnMetadataFor(column)
}

/** `useDataBrowserColumnWidths` 的输入（表名 / 列 / 已加载行 / 持久化适配器均可注入） */
export interface UseDataBrowserColumnWidthsOptions<TColumn extends DataBrowserWidthColumn, TRow> {
  /** 当前表名；空串 = 尚未选表（不读写持久化，只按当前列给默认状态） */
  tableName: MaybeRefOrGetter<string>
  /** 当前表的列数组（声明顺序 = 渲染顺序；响应式来源变化时重载当前页条） */
  columns: MaybeRefOrGetter<readonly TColumn[]>
  /** 已加载行集合（**不按可见行**；缺省 = 无行，只按表头 + 显式 minWidth） */
  loadedRows?: MaybeRefOrGetter<readonly TRow[]>
  /** 行 → 该列展示文本（与模板逐字一致；缺省 = 不测量行内容） */
  cellText?: (row: TRow, column: TColumn) => ColumnCellText
  /** 文字测量函数（单测注入独立 oracle）；缺省 = 共享引擎的 canvas / 确定性估算回落 */
  measureText?: ColumnTextMeasure
  /** 表头字体；缺省 = 共享引擎 `DEFAULT_COLUMN_HEADER_FONT`（11px / 500） */
  headerFont?: string
  /** 单元格字体；缺省 = 共享引擎 `DEFAULT_COLUMN_CELL_FONT`（15px / 400） */
  cellFont?: string
  /** 持久化适配器；缺省 = 按用户命名空间的纯本地适配器（`createUserScopedTableColumnStateAdapter()`） */
  adapter?: TableColumnStateAdapter
}

/** 组合式函数的公开面（字段名与数据浏览器视图的模板消费面对齐） */
export interface DataBrowserColumnWidthsController<TColumn extends DataBrowserWidthColumn> {
  /** 某列当前生效宽度（px）：覆盖 > 自适应（固定宽列不适用于数据浏览器） */
  columnWidthOf: (column: TColumn) => number
  /** 列宽 style：表头 / 过滤行 / 数据行三处共用，避免各拼一次 `...px` */
  columnWidthStyle: (column: TColumn) => CSSProperties
  /**
   * 数据单元格 `title`：按当前生效宽度与 `cellFont` 判定（无水平内边距，可用内容宽 = 列宽），
   * 截断才返回全文（数组按空格连接）
   */
  cellTitle: (text: ColumnCellText, column: TColumn) => string | undefined
  /** 当前表页条是否有宽度覆盖（「重置列宽」按钮的禁用依据） */
  hasOverrides: ComputedRef<boolean>
  /** 是否正在拖拽（视图据此切换光标、禁掉文本选择） */
  isResizing: Ref<boolean>
  /** 表头列边界按下：开始拖拽 */
  startResize: (event: MouseEvent, column: TColumn) => void
  /** 键盘微调：ArrowLeft / ArrowRight ±16px 并立即持久化 */
  nudgeWidth: (event: KeyboardEvent, column: TColumn) => boolean
  /** 单列重置（双击列边界）：清除该列覆盖、回到自适应并立即持久化 */
  resetColumnWidth: (column: TColumn) => void
  /** 全部重置（「重置列宽」）：清空当前表全部覆盖并立即持久化 */
  resetColumnWidths: () => void
  /** 视图卸载前调用：结束半途拖拽、解除全局监听 */
  dispose: () => void
}

/**
 * 数据浏览器列宽组合式函数（#1178）：内部用共享 `useColumnWidths` 承载自适应 / 拖拽 / 键盘 /
 * 重置，列宽覆盖与持久化落在 `useTableColumnState` 的标准页条对象里（`data-browser:<表名>`），
 * 读时经 `normalizeTableColumnState` 规范化、写时只替换当前页条的 `widths`。
 *
 * 响应式切表：`tableName` / `columns` 变化先 `dispose()` 结束半途拖拽，再重载当前页条；
 * `hasOverrides` 随当前页覆盖变化。`tableName === ''` 时既不读也不写持久化。
 */
export function useDataBrowserColumnWidths<
  TColumn extends DataBrowserWidthColumn,
  TRow = unknown,
>(
  options: UseDataBrowserColumnWidthsOptions<TColumn, TRow>,
): DataBrowserColumnWidthsController<TColumn> {
  const adapter = options.adapter ?? createUserScopedTableColumnStateAdapter()
  const tableName = computed<string>(() => toValue(options.tableName))
  const columns = computed<readonly TColumn[]>(() => toValue(options.columns))
  const columnMetadata = computed<readonly BrowserColumnMetadata[]>(
    () => columns.value.map(column => columnMetadataFor(column)),
  )
  const columnByName = computed<ReadonlyMap<string, TColumn>>(
    () => new Map(columns.value.map(column => [column.name, column])),
  )

  /** 当前表页条：空表名 / 空列 → 默认状态（不读持久化）；否则读取并按当前列规范化 */
  function loadCurrentPage(): TableColumnState {
    const name = tableName.value
    const metadata = columnMetadata.value
    if (name === '' || metadata.length === 0) return defaultTableColumnState(metadata)
    return normalizeTableColumnState(adapter.read(dataBrowserPageId(name)), metadata)
  }

  const state = ref<TableColumnState>(loadCurrentPage())

  const rawCellText = options.cellText
  const mappedCellText = rawCellText === undefined
    ? undefined
    : (row: TRow, metadata: BrowserColumnMetadata): ColumnCellText => {
        const column = columnByName.value.get(metadata.key)
        return column === undefined ? '' : rawCellText(row, column)
      }

  const controller = useColumnWidths<BrowserColumnMetadata, TRow>({
    columns: columnMetadata,
    loadedRows: options.loadedRows,
    cellText: mappedCellText,
    measureText: options.measureText,
    headerFont: options.headerFont,
    cellFont: options.cellFont,
    overrides: () => state.value.widths,
    commitWidths: (next, persist) => {
      if (!sameWidthRecord(state.value.widths, next)) {
        state.value = { ...state.value, widths: next }
      }
      if (!persist) return
      const name = tableName.value
      // 尚未选表：只改内存，不写持久化
      if (name === '') return
      adapter.write(dataBrowserPageId(name), { ...state.value, widths: next })
    },
  })

  // 切表 / 列集合变化：先结束半途拖拽（不落盘），再按当前页条重载状态
  watch([tableName, columns], () => {
    controller.dispose()
    state.value = loadCurrentPage()
  })

  function columnWidthOf(column: TColumn): number {
    return controller.columnWidthOf(columnMetadataFor(column))
  }

  function columnWidthStyle(column: TColumn): CSSProperties {
    return { width: `${columnWidthOf(column)}px` }
  }

  function cellTitle(text: ColumnCellText, column: TColumn): string | undefined {
    const truncated = columnTextTruncated(text, columnWidthOf(column), {
      cellFont: options.cellFont,
      measureText: options.measureText,
      // 数据浏览器单元格是显式 px 宽的 flex 项、自身无水平内边距：可用内容宽 = 列宽 - 0
      horizontalPadding: 0,
    })
    if (!truncated) return undefined
    return typeof text === 'string' ? text : text.join(' ')
  }

  function startResize(event: MouseEvent, column: TColumn): void {
    controller.startResize(event, columnMetadataFor(column))
  }

  function nudgeWidth(event: KeyboardEvent, column: TColumn): boolean {
    return controller.nudgeWidth(event, columnMetadataFor(column))
  }

  function resetColumnWidth(column: TColumn): void {
    controller.resetWidth(columnMetadataFor(column))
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
    columnWidthStyle,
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
