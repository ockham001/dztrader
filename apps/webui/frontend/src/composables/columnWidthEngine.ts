/**
 * 全站共享列宽引擎（#1175 / ADR 0095；契约 rest §4「列定制与列宽」）：**唯一**的列宽测量 /
 * 规范化 / 截断判定实现。
 *
 * ## 口径（三条）
 *
 * 1. **默认（自适应）宽度**：`clamp(ceil(max(表头宽 + extraHeaderWidth, 已加载行该列最宽值, 显式 minWidth)
 *    + 内边距), 64px, 640px)`。
 *    - 只按传入的**已加载行集合**测量、不按可见行（虚拟表滚动时列宽不抖动）；
 *    - 浏览器用 canvas `measureText` 按表格实际字体测量；无 canvas 环境（jsdom / SSR）回落
 *      `estimateTextWidth` 的确定性估算（ASCII 8px、非 ASCII 13px），保证单测与旧行为数值一致；
 *    - 列最小宽 = 显式声明的 `minWidth`（缺省 0）；列类型 `kind` 只作列元数据保留，
 *      不参与默认宽 / 最小宽计算（无行数据时只按表头 + 显式 `minWidth`）。
 * 2. **用户覆盖**：范围 `clamp(64px, 1200px)`（`COLUMN_WIDTH_OVERRIDE_MIN/MAX`），步长 16px；
 *    覆盖优先于自适应，且不随新数据变化（覆盖只由拖拽 / 键盘 / 重置改变）。
 * 3. **固定宽列**：声明有效 `fixedWidth` 的列（工具列 / 操作列）直接返回该宽度（只取整、
 *    不夹 64–640、不参与自适应与拖拽），并且忽略 / 丢弃用户覆盖。固定核心列不在此列——它们
 *    通过 `useTableColumnState` 的 `fixedCoreColumns` 纳入自适应 / 覆盖 / 重置（#1231）。
 *
 * ## 为什么纯函数层只有一份
 *
 * `dataBrowserColumnWidths.ts` 已随 #1178 改为共享引擎本地模式（`useDataBrowserColumnWidths`
 * 组合本模块与 `useColumnWidths`，旧兼容层 / 旧全局键已退役）；`useColumnWidths.ts`（拖拽 /
 * 键盘 / 重置）与 `useTableColumnState.ts`（顺序 / 显隐 / 持久化 / 同步）都消费同一份公式，
 * 不得再写第二套宽度算术。
 */

/** 列类型元数据：保留类型信息，不参与默认宽 / 最小宽计算（#1275） */
export type ColumnWidthKind = 'text' | 'code' | 'integer' | 'real' | 'date' | 'time'

/** 自适应宽度下限（px）：再窄连「主键」徽标和 4 个汉字都放不下 */
export const ADAPTIVE_COLUMN_WIDTH_MIN = 64
/** 自适应宽度上限（px）：超长值封顶 640，单元格省略号截断 + title 显示全文（ADR 0095 决策 1） */
export const ADAPTIVE_COLUMN_WIDTH_MAX = 640
/** 用户拖拽 / 键盘覆盖下限（px） */
export const COLUMN_WIDTH_OVERRIDE_MIN = 64
/** 用户拖拽 / 键盘覆盖上限（px）：防止一次拖拽把某列拉到遮住整屏 */
export const COLUMN_WIDTH_OVERRIDE_MAX = 1200
/** 键盘微调步长（ArrowLeft / ArrowRight），无障碍等价入口 */
export const COLUMN_WIDTH_STEP = 16
/** 单元格左右留白（由列宽承担：`内容宽 + 24`） */
export const COLUMN_CELL_HORIZONTAL_PADDING = 24

/** 共享表头 / 单元格字体字族（各字体常量共用一份，避免新增字体时字族字面量各自漂移） */
const COLUMN_FONT_FAMILY = '"SF Pro Text", "PingFang SC", system-ui, -apple-system, "Segoe UI", Roboto, sans-serif'

/** 仪表盘表头字体（11px / 500；与 dashboard.css 表头渲染一致） */
export const DEFAULT_COLUMN_HEADER_FONT = `500 11px ${COLUMN_FONT_FAMILY}`
/** 仪表盘单元格字体（15px / 400；与 dashboard.css 单元格渲染一致） */
export const DEFAULT_COLUMN_CELL_FONT = `400 15px ${COLUMN_FONT_FAMILY}`
/**
 * 仪表盘核心首列单元格字体（15px / 500；与 `dashboard.css` `.dashboard-panel__cell-strong`
 * 的 `--font-weight-medium` 一致）。核心首列（持仓合约代码 / 委托合约 / 资金账户）实际按 500
 * 字重渲染；自适应测宽与截断判定必须用这组字体，否则按 400 测宽会偏窄、文本实际已省略却
 * 判成未截断而漏挂 `title`（#1304）。按列声明见 {@link ColumnWidthMetadata.cellFont}。
 */
export const DASHBOARD_CORE_COLUMN_CELL_FONT = `500 15px ${COLUMN_FONT_FAMILY}`
/**
 * 交易数据页五表单元格字体（12px / 400；与 `.td-*` 行 `--body-sm-font-size` 一致，表头 11px / 500
 * 同 `DEFAULT_COLUMN_HEADER_FONT`）。五表接入按行测宽时传 `cellFont`（#1176），避免用仪表盘
 * 15px 字体把列宽与截断判定高估。
 */
export const TRADING_COLUMN_CELL_FONT = `400 12px ${COLUMN_FONT_FAMILY}`
/**
 * 原生 `.ds-table` 表头字体（13px / 500；与 `components.css` `.ds-table th` 的
 * `--body-md-font-size` / `--font-weight-medium` 一致）。原生表接入按行测宽时传
 * `headerFont`（#1179），单元格沿用 `DEFAULT_COLUMN_CELL_FONT`（15px / 400）。
 */
export const NATIVE_TABLE_HEADER_FONT = `500 13px ${COLUMN_FONT_FAMILY}`
/**
 * 原生 `.ds-table` 单元格水平内边距合计（px）：`components.css` `.ds-table th, .ds-table td`
 * 的 `padding: var(--spacer-16) var(--spacer-8)`，而 `--spacer-8 = 10px`（design-tokens.css）
 * → 左右各 10px = 20px。原生表接入时把它传给 `horizontalPadding`，列宽公式与
 * `TableTextCell` 的 `max-width` 同源。
 */
export const NATIVE_TABLE_CELL_HORIZONTAL_PADDING = 20

/** 文本测量的确定性估算回落：ASCII / 半角 8px、非 ASCII（汉字 / 全角）13px 累加 */
const ESTIMATE_ASCII_WIDTH = 8
const ESTIMATE_WIDE_CHAR_WIDTH = 13

/** canvas 测宽缓存的键数上限：超过后清空（长表 + 长值下缓存不能无限增长） */
const COLUMN_TEXT_MEASURE_CACHE_LIMIT = 4096

/**
 * 列宽推导的输入（与具体页面无关的列元数据）：
 * - `key` 是持久化身份（页面内唯一）；`label` 是表头文本（参与默认宽度测量）；
 * - `kind` 是列类型元数据（不参与列宽算术）；`minWidth` 是唯一列最小宽来源；
 *   `fixedWidth` 固定宽（工具列 / 固定列）；
 * - `extraHeaderWidth` 给表头追加额外宽度（如数据浏览器的主键徽标）；
 * - `defaultVisible` 缺省 true，决定默认状态与规范化里新列 / 缺失列的可见性。
 */
export interface ColumnWidthMetadata {
  key: string
  label: string
  kind?: ColumnWidthKind
  minWidth?: number
  fixedWidth?: number
  extraHeaderWidth?: number
  defaultVisible?: boolean
  /**
   * 该列单元格的实际测量字体（可选；按列覆盖 `options.cellFont` 与引擎默认）。自适应测宽与截断
   * 判定共同读取（`columnCellFont`）；只有字体与其它列不同的列才声明（如仪表盘核心首列 500
   * 字重，`DASHBOARD_CORE_COLUMN_CELL_FONT`，#1304）。
   */
  cellFont?: string
}

/** 单元格展示文本：单行字符串，或按行取最宽的数组（如状态列的第二行警告文案） */
export type ColumnCellText = string | readonly string[]

/** 文字测量函数（可注入：单测用独立 oracle；生产用 canvas 或确定性估算回落） */
export type ColumnTextMeasure = (text: string, font: string) => number

/** 测量可调项（字体缺省取仪表盘表头 / 单元格字体） */
export interface ColumnWidthMeasureOptions {
  measureText?: ColumnTextMeasure
  headerFont?: string
  /** 单元格字体（canvas 测宽用）；缺省 = 共享引擎 `DEFAULT_COLUMN_CELL_FONT`（15px / 400）。列元数据 `cellFont` 优先于此值（#1304） */
  cellFont?: string
  /**
   * 单元格水平内边距合计（px，计入默认列宽与可用内容宽）。缺省
   * `COLUMN_CELL_HORIZONTAL_PADDING`（24）；原生 `.ds-table`（10px×2 = 20，`#1179`）传
   * `NATIVE_TABLE_CELL_HORIZONTAL_PADDING`。
   */
  horizontalPadding?: number
}

/**
 * 截断判定可调项（#1178）：在测量字体之外可选 `horizontalPadding`，缺省仍为共享引擎
 * `COLUMN_CELL_HORIZONTAL_PADDING`（24px）。`table-layout: auto` 的 `<td>` 单元格
 * （`TableTextCell` 的 `max-width = 列宽 − 24`）走缺省；数据浏览器这类单元格显式 px 宽、
 * 自身无水平内边距的 flex 行传 `0`，使 `title` 判定与实际省略一致。
 *
 * `column`（#1304）：传入列元数据时其 `cellFont` 优先于 `options.cellFont`，与
 * `adaptiveColumnWidth` 的字体解析共用 `columnCellFont`（同一列测宽与截断同源）。
 */
export interface ColumnTextTruncationOptions extends ColumnWidthMeasureOptions {
  /** 列元数据：其 `cellFont` 优先于 `options.cellFont`（与 `adaptiveColumnWidth` 同源） */
  column?: ColumnWidthMetadata
}

/**
 * 列的单元格测量字体：列元数据 `cellFont` > 调用方 `options.cellFont` > 引擎默认
 * `DEFAULT_COLUMN_CELL_FONT`。自适应测宽与截断判定共用这一入口（#1304）。
 */
function columnCellFont(
  column: Pick<ColumnWidthMetadata, 'cellFont'> | undefined,
  options: ColumnWidthMeasureOptions,
): string {
  return column?.cellFont ?? options.cellFont ?? DEFAULT_COLUMN_CELL_FONT
}

/**
 * 确定性文本宽度估算：ASCII / 半角按 8px、非 ASCII 全角按 13px 逐码点累加。
 *
 * 无 canvas 环境（jsdom / SSR）的回落，也是旧 `headerTextWidth` 的同一组数值，保证既有
 * 行为与单测 oracle 可复现。
 */
export function estimateTextWidth(text: string): number {
  let width = 0
  for (const char of text) {
    width += (char.codePointAt(0) ?? 0) > 0x7f ? ESTIMATE_WIDE_CHAR_WIDTH : ESTIMATE_ASCII_WIDTH
  }
  return width
}

/** jsdom 的 canvas 不可用（`getContext` 未实现）：按 UA 识别，直接走确定性估算 */
function isJsdomEnvironment(): boolean {
  return typeof navigator !== 'undefined' && /jsdom/i.test(navigator.userAgent)
}

/**
 * 创建默认文字测量函数：浏览器用 canvas `measureText`（一次创建 2d context，按 `font + text`
 * 缓存，缓存满 4096 条后清空）；无 document / getContext 返回 null / jsdom UA 时回落
 * {@link estimateTextWidth}。不依赖第三方 `canvas` 包。
 */
export function createDefaultColumnTextMeasure(): ColumnTextMeasure {
  let context: CanvasRenderingContext2D | null | undefined
  const cache = new Map<string, number>()

  function resolveContext(): CanvasRenderingContext2D | null {
    if (context !== undefined) return context
    context = null
    if (typeof document === 'undefined') return null
    try {
      context = document.createElement('canvas').getContext('2d')
    } catch {
      context = null
    }
    return context
  }

  return (text, font) => {
    if (isJsdomEnvironment()) return estimateTextWidth(text)
    const ctx = resolveContext()
    if (ctx === null) return estimateTextWidth(text)
    const key = `${font}\0${text}`
    const cached = cache.get(key)
    if (cached !== undefined) return cached
    ctx.font = font
    const width = ctx.measureText(text).width
    if (cache.size >= COLUMN_TEXT_MEASURE_CACHE_LIMIT) cache.clear()
    cache.set(key, width)
    return width
  }
}

/** 模块单例：缺省测量函数（生产用 canvas 或估算回落；单测通过 options 注入独立 oracle） */
export const defaultColumnTextMeasure: ColumnTextMeasure = createDefaultColumnTextMeasure()

/** 自适应宽度规范化：非有限值回落下限、四舍五入、夹在 64–640 */
export function clampAdaptiveColumnWidth(value: number): number {
  if (!Number.isFinite(value)) return ADAPTIVE_COLUMN_WIDTH_MIN
  return Math.round(Math.min(ADAPTIVE_COLUMN_WIDTH_MAX, Math.max(ADAPTIVE_COLUMN_WIDTH_MIN, value)))
}

/** 用户覆盖宽度规范化：非有限值回落下限、四舍五入、夹在 64–1200 */
export function clampColumnWidthOverride(value: number): number {
  if (!Number.isFinite(value)) return COLUMN_WIDTH_OVERRIDE_MIN
  return Math.round(Math.min(COLUMN_WIDTH_OVERRIDE_MAX, Math.max(COLUMN_WIDTH_OVERRIDE_MIN, value)))
}

/** 合法固定宽（有限且 > 0，取整后返回）；未声明 / 非法返回 null */
export function fixedColumnWidth(column: ColumnWidthMetadata): number | null {
  const fixed = column.fixedWidth
  if (fixed === undefined || !Number.isFinite(fixed) || fixed <= 0) return null
  return Math.round(fixed)
}

/** 列的最小宽 = 显式声明的 `minWidth`（缺省 0）；列类型 `kind` 不参与 */
export function columnMinWidth(column: ColumnWidthMetadata): number {
  return column.minWidth ?? 0
}

/** 单元格文本按行取最宽（数组 = 多行，取最宽那一行；字符串即单行） */
function cellTextWidth(
  text: ColumnCellText,
  font: string,
  measure: ColumnTextMeasure,
): number {
  if (typeof text === 'string') return measure(text, font)
  let widest = 0
  for (const line of text) {
    widest = Math.max(widest, measure(line, font))
  }
  return widest
}

/** 单元格文本是否为空（空字符串 / 全空行数组 / 空数组） */
function isEmptyCellText(text: ColumnCellText): boolean {
  if (typeof text === 'string') return text.length === 0
  return text.every(line => line.length === 0)
}

/**
 * 自适应列宽：固定宽列直接返回固定宽（只取整、不夹 64–640）；否则按
 * `clamp(ceil(max(表头宽 + extraHeaderWidth, 已加载行最宽值, 显式 minWidth) + 内边距), 64, 640)`。
 *
 * 内容宽 + 内边距**向上取整**（不是四舍五入）：默认列宽的实际可用内容宽 = `width − padding`
 * 必须 ≤ 测得的文本宽，否则小数测宽（如 canvas 的 137.27px）在 round 后会小于文本宽，
 * 让列在默认宽度下根本没截断却被 `columnTextTruncated` 判成截断、挂上多余 `title`（#1180）。
 */
export function adaptiveColumnWidth(
  column: ColumnWidthMetadata,
  cellValues: readonly ColumnCellText[] = [],
  options: ColumnWidthMeasureOptions = {},
): number {
  const fixed = fixedColumnWidth(column)
  if (fixed !== null) return fixed

  const measure = options.measureText ?? defaultColumnTextMeasure
  const headerFont = options.headerFont ?? DEFAULT_COLUMN_HEADER_FONT
  const cellFont = columnCellFont(column, options)
  const horizontalPadding = options.horizontalPadding ?? COLUMN_CELL_HORIZONTAL_PADDING

  const headerWidth = measure(column.label, headerFont) + (column.extraHeaderWidth ?? 0)
  let widest = 0
  for (const cell of cellValues) {
    widest = Math.max(widest, cellTextWidth(cell, cellFont, measure))
  }
  const contentWidth = Math.max(headerWidth, widest, columnMinWidth(column))
  return clampAdaptiveColumnWidth(Math.ceil(contentWidth + horizontalPadding))
}

/**
 * 批量计算各列自适应宽度：**只按传入的已加载行集合**（虚拟表不按可见行，避免滚动抖动）。
 * 每列逐列取「该列所有行的最宽值」后套用自适应公式；固定宽列输出固定宽。
 */
export function computeAdaptiveColumnWidths<TColumn extends ColumnWidthMetadata, TRow>(
  columns: readonly TColumn[],
  rows: readonly TRow[],
  cellText: (row: TRow, column: TColumn) => ColumnCellText,
  options: ColumnWidthMeasureOptions = {},
): ReadonlyMap<string, number> {
  const widths = new Map<string, number>()
  for (const column of columns) {
    const values = rows.map(row => cellText(row, column))
    widths.set(column.key, adaptiveColumnWidth(column, values, options))
  }
  return widths
}

/**
 * 一列当前生效宽度：固定宽 > 用户覆盖（clamp 64–1200）> 自适应宽度。
 * 固定宽列忽略用户覆盖（覆盖值不参与渲染）。
 */
export function resolveColumnWidth(
  column: ColumnWidthMetadata,
  override: number | undefined,
  adaptive: number,
): number {
  const fixed = fixedColumnWidth(column)
  if (fixed !== null) return fixed
  if (override !== undefined) return clampColumnWidthOverride(override)
  return adaptive
}

/**
 * 单元格文本是否会被截断：按单元格字体测量（数组按行取最宽），可用内容宽 =
 * `width - horizontalPadding`（缺省 24px；数据浏览器等无内边距的 flex 单元格传 0）；
 * 测宽 > 可用内容宽 → true；空文本恒 false（没有可截断的文字）。
 * 单元格字体经 `columnCellFont` 解析（`options.column.cellFont` > `options.cellFont` > 默认），
 * 与自适应宽度同源（#1304）。
 *
 * 与省略号容器（`.ds-table__cell-text` / `.data-view__cell`）的 `text-overflow: ellipsis`
 * 同一判据：截断时调用方才给 `title` 显示全文。
 */
export function columnTextTruncated(
  text: ColumnCellText,
  width: number,
  options: ColumnTextTruncationOptions = {},
): boolean {
  if (isEmptyCellText(text)) return false
  const measure = options.measureText ?? defaultColumnTextMeasure
  const cellFont = columnCellFont(options.column, options)
  const horizontalPadding = options.horizontalPadding ?? COLUMN_CELL_HORIZONTAL_PADDING
  return cellTextWidth(text, cellFont, measure) > width - horizontalPadding
}
