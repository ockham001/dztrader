import { defineStore } from 'pinia'
import { computed, ref } from 'vue'
import { DATA_BROWSER_PAGE_SIZE, dataBrowserApi } from '@/api/dataBrowser'
import { ApiError } from '@/api/client'
import type {
  DataBrowserColumn,
  DataBrowserDegradedReason,
  DataBrowserFilter,
  DataBrowserFilterOp,
  DataBrowserFilterValue,
  DataBrowserRow,
  DataBrowserRowsAvailable,
  DataBrowserRowsQuery,
  DataBrowserSort,
  DataBrowserTable,
} from '@/types/dataBrowser'

/**
 * 行情库不可用原因 → 用户可读中文（契约 rest §2.11.3 的 `reason` 取值）。
 *
 * 与 `composables/tdListStore` 的 `TD_DEGRADED_REASON_TEXT` 同型：只映射原因，
 * 不在这里拼「共 0 行」之类会冒充数据的文案（契约 rest §4：可用性降级不得显示 0 行）。
 */
export const DATA_BROWSER_REASON_TEXT: Record<DataBrowserDegradedReason, string> = {
  not_found: '行情库尚未建立',
  schema_mismatch: '行情库版本与当前程序不符',
  open_failed: '行情库打开失败',
  busy: '行情库繁忙',
}

/**
 * 行查询降级提示文案（`available:false` 时展示）。
 *
 * **降级 ≠ 空表**：行情库不可读时没有任何行数事实，文案只说「读不到」，
 * 不提行数、不显示表格（契约 rest §2.11.3 / §4）。
 */
export function dataBrowserDegradedText(reason: DataBrowserDegradedReason | null): string {
  const detail = reason ? DATA_BROWSER_REASON_TEXT[reason] : '未知原因'
  return `行情库不可用（${detail}），暂时无法读取数据`
}

/**
 * 虚拟滚动的一格：`row === null` = 该行尚未加载（视图渲染骨架）。
 *
 * `index` 是**数据库行号**（不是已加载数组下标）——滚动条总高 = `total × 行高`，
 * RecycleScroller 按它取项，松手后 `offset = floor(scrollTop / 行高)`。
 */
export interface DataBrowserRowSlot {
  index: number
  row: DataBrowserRow | null
}

/**
 * 排序/过滤请求的 5 s 超时文案（契约 rest §2.11.3 原文「排序太慢，请先加过滤」）。
 *
 * 服务端在 5 s 处中止慢查询并回 504（`code: query_timeout`），dzweb 只有单 IO 线程，
 * 前端不得无限等待；文案直接指向用户可执行的动作——先加过滤缩小结果集。
 */
export const DATA_BROWSER_TIMEOUT_TEXT = '排序太慢，请先加过滤'

/**
 * 数据浏览器 store（#698 只读浏览 / #699 服务端过滤与排序；契约 rest §2.11 + §4）。
 *
 * 三条前端义务的落点（契约 rest §4）：
 * 1. 表清单/中文标签/列清单/主键标记/empty_hint **全部来自** `GET /api/data-browser/tables`；
 * 2. `available:false`（降级）与 `available:true,total=0`（空表）必须可区分——本 store 用
 *    `available` / `total=null` 两个字段分开表达，视图分别渲染；
 * 3. 行查询带**序号**：响应回来时序号不是最新就丢弃，以最后一次查询为准（拖拽快速松手时，
 *    先发的慢响应不得覆盖后发的）。
 *
 * #699 增补（契约 rest §2.11.3 / §4）：
 * - `sort` / `filters` 是**查询条件**，与行窗口一起进请求；过滤/排序变化必须把 offset
 *   归零（结果集行号已经变了），因此唯一入口动作统一先 `resetRows()` 再 `loadRows(0)`；
 * - 排序三态由 `setSort(column)` 统一循环（none→asc→desc→none），视图不自己维护方向；
 * - 5 s 超时（504）文案是「排序太慢，请先加过滤」（契约原文），其余错误保留原文案。
 */
export const useDataBrowserStore = defineStore('dataBrowser', () => {
  // ===== 表注册表 =====
  const tables = ref<DataBrowserTable[]>([])
  const tablesLoading = ref(false)
  const tablesError = ref('')
  const selectedTableName = ref('')

  // ===== 行窗口 =====
  /**
   * 行格子数组，长度恒 = `total`（未加载项 `row:null`）。滚动条按 `total × 行高` 映射
   * 数据库行号，因此**不能**只保留已加载数组（那会让滚动条变成加载历史的下标）。
   */
  const rows = ref<DataBrowserRowSlot[]>([])
  /** 当前表总行数；`null` = 首屏尚未加载（与「0 行」是两个不同事实） */
  const total = ref<number | null>(null)
  /** true = 行情库可读；false = 降级（响应只有 available 与 reason） */
  const available = ref(true)
  const degradedReason = ref<DataBrowserDegradedReason | null>(null)
  const rowsError = ref('')
  /** 已加载窗口 `[loadedStart, loadedEnd)`：命中的位置不重复请求（保护 dzweb 单 IO 线程） */
  const loadedStart = ref(-1)
  const loadedEnd = ref(-1)

  // ===== 查询条件（#699 / 契约 rest §2.11.3）=====
  /** 服务端排序；`null` = 后端业务键升序（默认序，不是「未排序」的同义词） */
  const sort = ref<DataBrowserSort | null>(null)
  /** 过滤条件（多列 AND；同一列最多一个条件）；空数组 = 无过滤 */
  const filters = ref<DataBrowserFilter[]>([])

  /**
   * 查询序号（单调递增，非响应式）：每次发起行查询 +1；响应回来时与当前值比对，
   * 不是最新就丢弃。切表时 `resetRows` 也会 +1，使旧表的在飞响应失效。
   */
  let requestSeq = 0

  // ===== 派生状态 =====
  const selectedTable = computed<DataBrowserTable | null>(
    () => tables.value.find(table => table.name === selectedTableName.value) ?? null,
  )
  const columns = computed<DataBrowserColumn[]>(() => selectedTable.value?.columns ?? [])
  /** 空表：行情库可读且确实 0 行（降级时 total 为 null，不会落进这里） */
  const isEmpty = computed<boolean>(() => available.value && total.value === 0)
  /** 降级：行情库不可读（与空表是**不同事实**，视图据此分别渲染） */
  const isDegraded = computed<boolean>(() => !available.value)
  const degradedText = computed<string>(
    () => (available.value ? '' : dataBrowserDegradedText(degradedReason.value)),
  )
  /** 注册表声明的空态说明（可能为空串，视图回落到通用空态文案） */
  const emptyHintText = computed<string>(() => selectedTable.value?.empty_hint?.trim() ?? '')

  /** 切表/重载前清空旧行：offset 归零、旧响应全部失效（契约 rest §4 / §2.11.3） */
  function resetRows(): void {
    requestSeq++
    rows.value = []
    total.value = null
    available.value = true
    degradedReason.value = null
    rowsError.value = ''
    loadedStart.value = -1
    loadedEnd.value = -1
  }

  /** 把可用响应写进行窗口：`items[i]` 落在数据库行号 `offset + i` 上 */
  function applyRows(offset: number, response: DataBrowserRowsAvailable): void {
    const nextTotal = Math.max(0, Math.floor(response.total))
    total.value = nextTotal

    const next = rows.value.length === nextTotal
      ? rows.value.slice()
      : Array.from({ length: nextTotal }, (_, index) => ({ index, row: null }))

    const clampedStart = nextTotal === 0
      ? 0
      : Math.max(0, Math.min(Math.floor(offset), nextTotal - 1))
    for (let i = 0; i < response.items.length; i++) {
      const target = clampedStart + i
      if (target >= nextTotal) break
      next[target] = { index: target, row: response.items[i] }
    }
    rows.value = next
    loadedStart.value = nextTotal === 0 ? -1 : clampedStart
    loadedEnd.value = nextTotal === 0
      ? -1
      : Math.min(nextTotal, clampedStart + response.items.length)
  }

  /** 降级响应：只保留「行情库不可读」这一事实，清掉行与总行数（不得用 0 冒充） */
  function applyDegraded(reason: DataBrowserDegradedReason): void {
    available.value = false
    degradedReason.value = reason
    total.value = null
    rows.value = []
    loadedStart.value = -1
    loadedEnd.value = -1
  }

  /**
   * 组装行查询参数（wire 形态，契约 rest §2.11.3）：`offset`/`limit` 恒带；
   * **有排序条件才带** `sort`+`dir`；**有过滤条件才带** `filters`（空数组不发，
   * 后端缺省即无过滤）。条件缺省时不带键——请求形态与 #698 完全一致，便于抓包对照。
   */
  function buildRowsQuery(table: string, offset: number): DataBrowserRowsQuery {
    const query: DataBrowserRowsQuery = {
      table,
      offset,
      limit: DATA_BROWSER_PAGE_SIZE,
    }
    if (sort.value !== null) {
      query.sort = sort.value.column
      query.dir = sort.value.dir
    }
    if (filters.value.length > 0) {
      // 浅拷贝：请求发出后 store 状态即使被替换，也不影响在飞请求的快照
      query.filters = filters.value.map(filter => ({ ...filter }))
    }
    return query
  }

  /**
   * 加载一段行窗口（`offset` = 数据库行号，clamp 后进请求）。
   *
   * - 该页**完整落在已加载窗口内**才跳过：只看「首行已在窗口内」会留下窗口末尾的缺口
   *   （停在第 190 行时 200+ 行恒为骨架且永不补拉），违反「松手后渲染该段行」；因此
   *   窗口尾部不足一页即重拉，每次松手最多一次请求（拖拽期间的零请求由视图防抖保证）。
   * - 响应带序号，过期即丢弃（以最后一次查询为准）；切表由 `resetRows` 递增序号兜底。
   */
  async function loadRows(offset: number): Promise<void> {
    const table = selectedTableName.value
    if (!table) return
    const start = Math.max(0, Math.floor(offset))
    const pageEnd = total.value === null
      ? start + DATA_BROWSER_PAGE_SIZE
      : Math.min(start + DATA_BROWSER_PAGE_SIZE, total.value)
    if (total.value !== null && start >= loadedStart.value && pageEnd <= loadedEnd.value) return

    const seq = ++requestSeq
    rowsError.value = ''
    try {
      const response = await dataBrowserApi.rows(buildRowsQuery(table, start))
      if (seq !== requestSeq) return  // 过期响应：已有更新的查询，丢弃
      if (!response.available) {
        applyDegraded(response.reason)
        return
      }
      available.value = true
      degradedReason.value = null
      applyRows(start, response)
    } catch (error) {
      if (seq !== requestSeq) return
      // 504 = 服务端 5 s 中止（契约 rest §2.11.3）：文案必须指向「先加过滤」；
      // 其余错误（400 参数非法 / 500 / 网络 / 超时）沿用原文案。
      rowsError.value = error instanceof ApiError && error.status === 504
        ? DATA_BROWSER_TIMEOUT_TEXT
        : '行数据加载失败'
    }
  }

  /**
   * 排序/过滤条件变化的唯一落点（契约 rest §2.11.3 / §4）：
   * 先 `resetRows()`（递增请求序号 → 丢弃在飞响应、清空窗口、total 置 null）再重拉第一页。
   * 过滤/排序变化后结果集行号已变，**offset 必须归零**；两次请求共用同一序号机制。
   */
  async function reloadWithQueryChange(): Promise<void> {
    resetRows()
    await loadRows(0)
  }

  /** 表头点击：三态循环 none→asc→desc→none（第三次回默认业务键升序） */
  async function setSort(column: string): Promise<void> {
    if (!column) return
    const current = sort.value
    if (current === null || current.column !== column) {
      sort.value = { column, dir: 'asc' }
    } else if (current.dir === 'asc') {
      sort.value = { column, dir: 'desc' }
    } else {
      sort.value = null
    }
    await reloadWithQueryChange()
  }

  /**
   * 设置/替换某列过滤条件（同一列最多一个条件，契约 rest §2.11.3）。
   * 值的类型校验（文本/数值/between 两端）由视图层兜底、后端权威校验。
   */
  async function setFilter(
    column: string,
    op: DataBrowserFilterOp,
    value?: DataBrowserFilterValue,
  ): Promise<void> {
    if (!column) return
    const next: DataBrowserFilter = value === undefined ? { column, op } : { column, op, value }
    const index = filters.value.findIndex(filter => filter.column === column)
    filters.value = index >= 0
      ? filters.value.map((filter, i) => (i === index ? next : filter))
      : [...filters.value, next]
    await reloadWithQueryChange()
  }

  /** 移除某列过滤条件（输入框清空 = 「该列无过滤」）；该列本无过滤时不动。 */
  async function removeFilter(column: string): Promise<void> {
    if (!filters.value.some(filter => filter.column === column)) return
    filters.value = filters.value.filter(filter => filter.column !== column)
    await reloadWithQueryChange()
  }

  /** 整体替换过滤条件（视图清空/恢复共用同一入口） */
  async function setFilters(next: DataBrowserFilter[]): Promise<void> {
    filters.value = next.map(filter => ({ ...filter }))
    await reloadWithQueryChange()
  }

  /** 一键清空全部过滤：清空条件 + offset 归零重拉（契约 rest §4） */
  async function clearFilters(): Promise<void> {
    filters.value = []
    await reloadWithQueryChange()
  }

  /** 切表（也用于同表刷新）：offset 归零、清空旧行、重拉第一页（契约 rest §4） */
  async function selectTable(name: string): Promise<void> {
    if (!tables.value.some(table => table.name === name)) return
    // 排序/过滤是**列作用域**的：换表后旧列名可能不在新表列元数据内（后端 400 bad request），
    // 因此换表时清空查询条件；同表刷新（init 重入）保留当前条件。
    if (selectedTableName.value !== name) {
      sort.value = null
      filters.value = []
    }
    selectedTableName.value = name
    resetRows()
    await loadRows(0)
  }

  /**
   * 首屏：拉表注册表 → 选中第一个可浏览表（注册表声明序）→ 拉第一页。
   * 再次调用时保留当前选择（表仍存在时），重拉表清单与当前表第一页。
   */
  async function init(): Promise<void> {
    tablesLoading.value = true
    tablesError.value = ''
    try {
      const response = await dataBrowserApi.tables()
      tables.value = response.tables
      const keepCurrent = response.tables.some(table => table.name === selectedTableName.value)
      const target = keepCurrent ? selectedTableName.value : response.tables[0]?.name
      if (target) {
        await selectTable(target)
      } else {
        selectedTableName.value = ''
        resetRows()
      }
    } catch {
      tablesError.value = '数据表清单加载失败'
    } finally {
      tablesLoading.value = false
    }
  }

  return {
    // state
    tables, tablesLoading, tablesError, selectedTableName,
    rows, total, available, degradedReason, rowsError,
    loadedStart, loadedEnd,
    sort, filters,
    // computed
    selectedTable, columns, isEmpty, isDegraded, degradedText, emptyHintText,
    // actions
    init, selectTable, loadRows,
    setSort, setFilter, removeFilter, setFilters, clearFilters,
  }
})
