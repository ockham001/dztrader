/**
 * 交易数据列表的**通用导出/复制**（#740）：五个 tab 共用这一份实现，不各写一套转义。
 *
 * ## 分工
 *
 * - **纯函数**（可直接单测，先例 `composables/sysmonHistoryCsv.ts`）：
 *   {@link escapeCsvField} / {@link csvText} / {@link escapeTsvField} / {@link tsvText} /
 *   {@link exportFilename}；
 * - **游标翻页收集**（列表端点共用）：{@link collectPagedRows}——页大小固定为契约 rest §2.9.2
 *   允许的最大 `limit=1000`，一次导出拿到**当前筛选条件下的全部行**，不是只导已加载页；
 * - **composable**（{@link useTableExport}）：进度提示（已拉 N 行）+ 取消 + 失败可见提示 +
 *   下载 + 剪贴板复制。tab 只提供「导出列」和「怎么收集行」，其余行为只有一份。
 *
 * ## 口径
 *
 * - CSV 走既有先例的全部细节：RFC 4180 转义（含逗号 / 双引号 / 换行时双引号包裹、内部双引号
 *   翻倍）、**CRLF 行尾**、**Excel BOM**（`\uFEFF` 前缀，Excel 打开中文不乱码）；
 * - 空值（`null` / `undefined`）导出为**空字段**，不写 0——与全仓「不可用 ≠ 0」口径一致；
 * - 列 = 当前 tab 的可见列，表头用页面上的中文标签（tab 的 `COLUMNS` 是唯一来源）；
 * - 数值一律由 tab 用既有展示格式化纯函数转成文本（价格/金额按后端精度字段，**不自行四舍五入**）；
 * - TSV 供「复制选中行」直接粘进 Excel：单元格内的制表/换行会破坏表格结构，替换为空格；
 * - **不引入** xlsx / exceljs / file-saver 等依赖：Blob + 临时 `<a download>` 就够。
 */
import { computed, ref } from 'vue'
import type { ComputedRef, Ref } from 'vue'
import { escapeCsvField } from './sysmonHistoryCsv'
import { TD_DEGRADED_REASON_TEXT } from './tdListStore'
import { copyTextToClipboard } from './clipboard'
import { useToastStore } from '@/stores/toast'

// CSV 字段转义复用 #327 先例 `sysmonHistoryCsv.escapeCsvField`（AC 指定的同型纯函数）：
// 本票**不复制第二份**，全仓 CSV 转义只有这一份实现。再导出便于表内测试与调用方直接引用。
export { escapeCsvField }

/** 导出分页页大小：契约 rest §2.9.2 允许的最大 `limit`（1–1000） */
export const EXPORT_PAGE_SIZE = 1000

/** Excel 需要的 UTF-8 BOM 前缀（CSV 文本的一部分，纯函数即可断言） */
export const CSV_BOM = '\uFEFF'

/** 防止服务端异常游标导致无限翻页的页数上限（1000 页 × 1000 行 = 100 万行） */
const EXPORT_MAX_PAGES = 1000

/** 导出列：`label` = 页面表头中文标签；`value` = 单元格文本（null / undefined = 空字段） */
export interface ExportColumn<Row> {
  label: string
  value: (row: Row) => string | null | undefined
}

/** 翻页请求（列表端点 query 的最小面；`date` / `accounts` 等筛选由调用方补齐） */
export interface ExportPageQuery {
  limit: number
  /** 上一页的 `next_cursor`；首页不出现该键 */
  cursor?: string
}

/**
 * 一页响应（契约 rest §2.9.2 列表信封的最小面）。
 *
 * **只有可用页**：降级（`available:false`）不是「空页」，各 tab 的收集器在拿到响应后立刻
 * 抛可读原因（{@link degradedReasonText}），不进入翻页循环——这样「降级」只有一处处理，
 * 不会出现「通用层把降级当空结果」与「tab 层另抛一次」两份语义。
 */
export interface ExportPage<Row> {
  items: Row[]
  next_cursor: string | null
}

/** 收集过程中的上下文：回报进度（已拉 N 行）与查询取消 */
export interface ExportRunContext {
  /** 已收集行数（进度提示用） */
  reportRows: (collected: number) => void
  /** 用户是否已请求取消（长循环应尽快抛出 {@link ExportCancelledError}） */
  isCancelled: () => boolean
}

/** 用户取消导出：不是失败，不生成半份文件、不写错误态（提示「已取消」） */
export class ExportCancelledError extends Error {
  constructor() {
    super('export cancelled')
    this.name = 'ExportCancelledError'
  }
}

/** 取消检查点：在长循环的每段之间调用（已取消即中止，绝不出半份文件） */
export function throwIfExportCancelled(ctx: ExportRunContext): void {
  if (ctx.isCancelled()) throw new ExportCancelledError()
}

/**
 * 按游标翻完**全部分页**（委托 / 成交 / 持仓等列表端点通用）。
 *
 * 每页：`limit=1000`（契约允许的最大值）→ 累积行 → 回报进度 → 取消检查。
 * 降级（`available:false`）由调用方的 `fetchPage` 在返回前抛可读原因（见 {@link ExportPage}），
 * 不把降级当成空结果导出（那会把「库读不了」说成「没有数据」）。
 */
export async function collectPagedRows<Row>(
  fetchPage: (query: ExportPageQuery) => Promise<ExportPage<Row>>,
  ctx: ExportRunContext,
): Promise<Row[]> {
  const collected: Row[] = []
  let cursor: string | undefined
  for (let page = 1; page <= EXPORT_MAX_PAGES; page += 1) {
    const response = await fetchPage(cursor === undefined
      ? { limit: EXPORT_PAGE_SIZE }
      : { limit: EXPORT_PAGE_SIZE, cursor })
    collected.push(...response.items)
    ctx.reportRows(collected.length)
    throwIfExportCancelled(ctx)
    if (response.next_cursor === null) return collected
    cursor = response.next_cursor
  }
  throw new Error('导出页数超过上限')
}

/** 表格列的最小面（与 tab 的 `TdListColumn` 结构兼容；本模块不反向依赖具体 tab） */
export interface ExportTableColumn {
  key: string
  label: string
}

/**
 * 从 tab 的**表格列定义**派生导出列：`label` 直接取页面表头（不写第二份中文标签），
 * 单元格取值按列 key 绑定（与行模板同一组展示格式化纯函数）。
 *
 * 某个可见列没有绑定取值函数属于**编程错误**（新增了一列却忘了决定它怎么导出）：
 * 当场抛错让测试红，而不是静默导出一列空字段——空 CSV 字段看起来像「数据为空」，
 * 会把「忘了接线」伪装成业务事实。
 */
export function exportColumnsFromTable<Row>(
  columns: readonly ExportTableColumn[],
  cells: Record<string, (row: Row) => string>,
): readonly ExportColumn<Row>[] {
  return columns.map((column) => {
    const cell = cells[column.key]
    if (!cell) throw new Error(`missing export cell for column: ${column.key}`)
    return { label: column.label, value: cell }
  })
}

/** 单元格文本：null / undefined 导出为空字段（空字符串原样） */
function cellText<Row>(column: ExportColumn<Row>, row: Row): string {
  const value = column.value(row)
  return value === null || value === undefined ? '' : value
}

/**
 * 把一组行转成 CSV 文本：**Excel BOM 前缀 + 表头 + CRLF 行尾**（每行以 CRLF 结束）。
 * 空行序列返回「BOM + 表头 + CRLF」——调用方决定空结果是否算失败。
 */
export function csvText<Row>(
  columns: readonly ExportColumn<Row>[],
  rows: readonly Row[],
): string {
  const lines = [columns.map(column => escapeCsvField(column.label)).join(',')]
  for (const row of rows) {
    lines.push(columns.map(column => escapeCsvField(cellText(column, row))).join(','))
  }
  return `${CSV_BOM}${lines.join('\r\n')}\r\n`
}

/**
 * 单个字段的 TSV 转义：制表/换行会把一格拆成多格或多行（粘贴进 Excel 后表格结构坏掉），
 * 统一替换为空格。TSV 没有 RFC 4180 那样的引号包裹约定（Excel 粘贴时引号是字面量），
 * 因此只能清洗分隔符，不能靠引号。
 */
export function escapeTsvField(value: string): string {
  return value.replace(/[\t\r\n]+/g, ' ')
}

/**
 * 把一组行转成 TSV 文本（「复制选中行」用）：**带表头**（与 CSV 同一组中文列标签，
 * 粘贴后立刻知道列含义）+ CRLF 行尾。空行序列返回空串（调用方据此禁用按钮，不发空剪贴板）。
 */
export function tsvText<Row>(
  columns: readonly ExportColumn<Row>[],
  rows: readonly Row[],
): string {
  if (rows.length === 0) return ''
  const lines = [columns.map(column => escapeTsvField(column.label)).join('\t')]
  for (const row of rows) {
    lines.push(columns.map(column => escapeTsvField(cellText(column, row))).join('\t'))
  }
  return lines.join('\r\n')
}

/** 文件名里的时间戳：本地时间 `YYYYMMDD-HHmmss`（可排序、不含 Windows 非法字符） */
function filenameTimestamp(now: Date): string {
  const pad = (value: number): string => String(value).padStart(2, '0')
  return `${now.getFullYear()}${pad(now.getMonth() + 1)}${pad(now.getDate())}`
    + `-${pad(now.getHours())}${pad(now.getMinutes())}${pad(now.getSeconds())}`
}

/**
 * 导出文件名 `{tab名}-{交易日}-{时间戳}.csv`（AC 指定格式）。
 *
 * - tab 名用页面上的中文 tab 标签（如「委托」）；Windows 非法字符折叠为 `-`；
 * - 交易日原样用 `YYYYMMDD`；非 8 位数字（理论上不会出现）回落 `unknown-day`，
 *   避免把非法字符带进文件名；
 * - 时间戳是**导出时刻**的本地时间（`YYYYMMDD-HHmmss`），多次导出不会互相覆盖。
 */
export function exportFilename(tabLabel: string, tradingDay: string, now: Date): string {
  const tab = tabLabel.replace(/[\\/:*?"<>|\r\n]+/g, '-').replace(/^-+|-+$/g, '') || 'export'
  const day = /^\d{8}$/.test(tradingDay) ? tradingDay : 'unknown-day'
  return `${tab}-${day}-${filenameTimestamp(now)}.csv`
}

/**
 * 触发浏览器下载（Blob + 临时 `<a download>`，纯前端，不新增 REST 端点）。
 *
 * 临时 `<a>` 需挂到 DOM 再点击（Firefox/Safari 对游离节点可能不触发下载）；
 * revoke 延后一拍——部分浏览器在 click 返回后才真正开始读取 blob。
 *
 * **收敛登记（#740）**：sysmon 历史导出（`SysmonHistoryTab.vue` 的内联同一动作，来自 #327）
 * 与本函数是同一浏览器下载动作的两处代码。本票写作用域不含 sysmon 文件，未在此票合并；
 * 收敛方向 = sysmon 导出改为调用本函数（届时全仓下载动作只剩这一份）。下一步见 #740 的
 * 关闭评论「已知限制」。
 */
export function downloadTextFile(filename: string, text: string): void {
  const blob = new Blob([text], { type: 'text/csv;charset=utf-8' })
  const url = URL.createObjectURL(blob)
  const link = document.createElement('a')
  link.href = url
  link.download = filename
  document.body.appendChild(link)
  link.click()
  link.remove()
  setTimeout(() => URL.revokeObjectURL(url), 0)
}

/**
 * 降级原因（契约 rest §2.9.8 五码）→ 可读文案：五个 tab 的导出收集器共用这一份映射。
 *
 * 未识别的码回落「未知原因」，不把机器码直接丢给用户。注意与 `tdListStore.tdDegradedText`
 * 的区别：后者的文案带「正在自动重试」，而导出失败后不会自动重试，不能直接复用。
 */
export function degradedReasonText(reason: string | null | undefined): string {
  if (!reason) return '未知原因'
  return TD_DEGRADED_REASON_TEXT[reason as keyof typeof TD_DEGRADED_REASON_TEXT] ?? '未知原因'
}

/** 表格行选择（#740：四个列表 tab 的唯一实现；行源与业务键由调用方给） */
export interface RowSelection<Row> {
  /** 选中行的业务键集合（只存 key，不存行对象） */
  selectedKeys: Ref<Set<string>>
  /** 当前选中的行（顺序跟随列表；行已不在列表里时自然剔除） */
  selectedRows: ComputedRef<Row[]>
  /** 已加载行是否全部选中（表头复选框的勾选态） */
  allSelected: ComputedRef<boolean>
  /** 是否有部分选中（表头复选框的 indeterminate 态） */
  someSelected: ComputedRef<boolean>
  /** 切换单行选中 */
  toggleRowSelection: (row: Row) => void
  /** 表头复选框：全选已加载行 / 取消全选 */
  toggleSelectAll: () => void
  /** 清空选择（作用域或筛选变化后旧选择不再可信） */
  clearSelection: () => void
}

/**
 * 行选择状态机（#740）：`selectedKeys` / `allSelected` / `someSelected` / 三个动作
 * 在四个列表 tab 之间**逐字相同**，差别只有「行从哪来」与「业务键怎么算」（#248 的同一理由）。
 */
export function useRowSelection<Row>(
  rows: () => readonly Row[],
  keyOf: (row: Row) => string,
): RowSelection<Row> {
  const selectedKeys = ref<Set<string>>(new Set())
  const selectedRows = computed<Row[]>(() => (
    rows().filter(row => selectedKeys.value.has(keyOf(row)))
  ))
  const allSelected = computed<boolean>(() => (
    rows().length > 0 && rows().every(row => selectedKeys.value.has(keyOf(row)))
  ))
  const someSelected = computed<boolean>(() => (
    selectedRows.value.length > 0 && !allSelected.value
  ))
  function toggleRowSelection(row: Row): void {
    const next = new Set(selectedKeys.value)
    const key = keyOf(row)
    if (next.has(key)) next.delete(key)
    else next.add(key)
    selectedKeys.value = next
  }
  function toggleSelectAll(): void {
    selectedKeys.value = allSelected.value ? new Set() : new Set(rows().map(keyOf))
  }
  function clearSelection(): void {
    selectedKeys.value = new Set()
  }
  return {
    selectedKeys, selectedRows, allSelected, someSelected,
    toggleRowSelection, toggleSelectAll, clearSelection,
  }
}

/** 提示端口（默认 = 全仓 toast store；测试注入替身，避免断言真实定时器） */
export interface ExportToastPort {
  success: (message: string) => void
  info: (message: string) => void
  error: (message: string) => void
}

/** composable 的可注入依赖（全部可选；默认走生产实现） */
export interface TableExportDeps {
  /** 文件落盘（默认 {@link downloadTextFile}） */
  download?: (filename: string, text: string) => void
  /** 写剪贴板（默认 `clipboard.ts` 的 `copyTextToClipboard`） */
  copy?: (text: string) => Promise<boolean>
  /** 提示（默认 toast store） */
  toast?: ExportToastPort
  /** 当前时间（文件名时间戳；测试注入固定时刻） */
  now?: () => Date
}

/** 一个 tab 的导出配置：只有「导出什么」是各 tab 的差异面 */
export interface TableExportOptions<Row> {
  /** 文件名前缀 = tab 页面中文名（如「委托」） */
  tabLabel: string
  /** 当前交易日 `YYYYMMDD`（文件名用）；null / 空串 = 没有可导出的作用域（按钮禁用） */
  tradingDay: () => string | null
  /** 导出列 = 当前 tab 的可见列（label 用页面表头中文） */
  columns: () => readonly ExportColumn<Row>[]
  /** 收集当前筛选条件下的**全部行**（列表端点直接用 {@link collectPagedRows} 翻页） */
  collect: (ctx: ExportRunContext) => Promise<readonly Row[]>
}

/** composable 的公开面（tab 解构后模板可直接用；ref 在模板里自动解包） */
export interface TableExportController<Row> {
  /** 导出进行中（进度提示 + 取消按钮的显示条件） */
  exporting: Ref<boolean>
  /** 已拉行数（进度提示「已拉 N 行」） */
  collectedRows: Ref<number>
  /** 错误文案（非 null = 可见的失败提示；清空只在下一次导出开始时） */
  errorText: Ref<string | null>
  /** 是否可以导出（有交易日且当前没有导出在途） */
  canExport: ComputedRef<boolean>
  /** 导出 CSV：翻全量 → 生成文件 → 下载；取消/失败都有可见提示 */
  startExport: () => Promise<void>
  /** 请求取消（当前页返回后中止；不生成文件） */
  cancelExport: () => void
  /** 复制选中行（TSV）；失败必须可见，文案不得说成成功 */
  copyRows: (rows: readonly Row[]) => Promise<void>
}

/**
 * 通用导出/复制 composable（#740）：五个 tab 各建一个实例，行为只有这一份实现。
 *
 * 状态机：idle → exporting（可 cancel）→ idle（成功 → 下载；失败 → errorText + error toast；
 * 取消 → info toast，不下载、不写错误态）。
 */
export function useTableExport<Row>(
  options: TableExportOptions<Row>,
  deps: TableExportDeps = {},
): TableExportController<Row> {
  const toast: ExportToastPort = deps.toast ?? useToastStore()
  const download = deps.download ?? downloadTextFile
  const copy = deps.copy ?? copyTextToClipboard
  const now = deps.now ?? (() => new Date())

  const exporting = ref(false)
  const collectedRows = ref(0)
  const errorText = ref<string | null>(null)
  let cancelRequested = false

  const canExport = computed<boolean>(() => {
    const day = options.tradingDay()
    return day !== null && day !== '' && !exporting.value
  })

  function cancelNotice(): void {
    toast.info(`已取消导出（已拉 ${collectedRows.value} 行，未生成文件）`)
  }

  async function startExport(): Promise<void> {
    if (exporting.value) return
    const tradingDay = options.tradingDay()
    if (tradingDay === null || tradingDay === '') {
      errorText.value = '导出失败：未选择交易日'
      toast.error(errorText.value)
      return
    }
    exporting.value = true
    collectedRows.value = 0
    errorText.value = null
    cancelRequested = false
    try {
      const rows = await options.collect({
        reportRows: total => { collectedRows.value = total },
        isCancelled: () => cancelRequested,
      })
      if (cancelRequested) {
        cancelNotice()
        return
      }
      download(exportFilename(options.tabLabel, tradingDay, now()), csvText(options.columns(), rows))
      toast.success(`已导出 ${rows.length} 行`)
    } catch (error) {
      if (error instanceof ExportCancelledError) {
        cancelNotice()
        return
      }
      // 失败必须可见且不得说成成功：文案统一加「导出失败：」前缀
      errorText.value = `导出失败：${error instanceof Error ? error.message : String(error)}`
      toast.error(errorText.value)
    } finally {
      exporting.value = false
      cancelRequested = false
    }
  }

  function cancelExport(): void {
    if (!exporting.value) return
    cancelRequested = true
  }

  async function copyRows(rows: readonly Row[]): Promise<void> {
    if (rows.length === 0) return
    if (await copy(tsvText(options.columns(), rows))) {
      toast.success(`已复制 ${rows.length} 行`)
    } else {
      toast.error('复制失败：浏览器不允许访问剪贴板')
    }
  }

  return { exporting, collectedRows, errorText, canExport, startExport, cancelExport, copyRows }
}
