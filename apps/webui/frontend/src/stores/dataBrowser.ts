import { defineStore } from 'pinia'
import { computed, ref } from 'vue'
import { DATA_BROWSER_PAGE_SIZE, dataBrowserApi } from '@/api/dataBrowser'
import { ApiError } from '@/api/client'
import { registerDataRecoverySource } from '@/composables/dataRecovery'
import {
  DATA_BROWSER_REASON_TEXT,
  dataBrowserDegradedText,
  dataBrowserDeleteErrorText,
  isDataBrowserDeleteOutcomeUnknown,
} from '@/composables/dataBrowserErrors'
import type {
  DataBrowserColumn,
  DataBrowserDegradedReason,
  DataBrowserFilter,
  DataBrowserFilterOp,
  DataBrowserFilterValue,
  DataBrowserRow,
  DataBrowserRowKey,
  DataBrowserRowsAvailable,
  DataBrowserRowsQuery,
  DataBrowserSort,
  DataBrowserTable,
} from '@/types/dataBrowser'

// 降级文案与删除失败码文案的单一真相源在 composables/dataBrowserErrors.ts；
// 这里 re-export 保持既有导出面（#698 起测试从 store 模块导入这两个符号）。
export { DATA_BROWSER_REASON_TEXT, dataBrowserDegradedText }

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
 * 数据浏览器 store（#698 只读浏览 / #699 服务端过滤与排序 / #700 删除行；
 * 契约 rest §2.11 + §4）。
 *
 * 三条前端义务的落点（契约 rest §4）：
 * 1. 表清单/中文标签/列清单/主键标记/empty_hint **全部来自**
 *    `GET /api/data-browser/tables`（前端零表名硬编码，#707）；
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
  /** 是否已发起过首次加载（#1235 重连恢复判定：首次加载失败也算已初始化） */
  const initialized = ref(false)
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
  /**
   * 顺序加载的已加载连续前缀行数（#1075 / 契约 rest §2.11.1 + §4）：从 0 起，
   * 下一页 `offset` = 该值（桌面随机定位不消费它，但 `applyRows(0, …)` 仍会推进前缀，
   * 因此宽→窄切换时已加载前缀可直接展示）。
   */
  const sequentialLoaded = ref(0)
  /** 行查询进行中（窄屏「加载更多」按钮据此禁用 / 显示「加载中…」） */
  const rowsLoading = ref(false)

  // ===== 查询条件（#699 / 契约 rest §2.11.3）=====
  /** 服务端排序；`null` = 后端业务键升序（默认序，不是「未排序」的同义词） */
  const sort = ref<DataBrowserSort | null>(null)
  /** 过滤条件（多列 AND；同一列最多一个条件）；空数组 = 无过滤 */
  const filters = ref<DataBrowserFilter[]>([])

  // ===== 行选择与删除（#700 / 契约 rest §2.11.4 + §4）=====
  /**
   * 已选行（行身份 = 业务键值）。
   *
   * 为什么不存整行：行内容会随刷新变化（过滤/排序/删除后同一行号可能是另一条数据），
   * 选择必须跟着**行身份**走——`key` 只含该表业务键列（`columns[].primary_key`），
   * `label` 是给确认对话框用的展示串（单列 = 值，复合 = 「值1 / 值2」）。
   * 去重按业务键值 JSON（同一次批量里重复勾选同一行不产生重复元素）。
   */
  const selectedRowKeys = ref<Array<{ key: DataBrowserRowKey; label: string }>>([])
  /** 删除请求进行中（防重复提交；视图据此禁用按钮） */
  const deletePending = ref(false)
  /** 删除失败文案（按 code 映射的真错误；成功/新请求开始时清空） */
  const deleteError = ref('')
  /**
   * 删除结果文案（空串 = 不显示；成功/新请求开始时清空）。
   *
   * ADR 0080 决策 4：删除条数是用户要留存/核对的信息（「已删除 N 行」/「没有行被删除」），
   * 因此走**常驻行内文本**（由视图渲染），不用瞬态 toast。`deleted === 0` 单独成文案是
   * 刻意的——它不是错误，也不得说成「已删除」。
   */
  const deleteResultText = ref('')
  /**
   * 删除成功后视图应滚动到的**数据库行号**（`null` = 无待处理定位）。
   *
   * 由 store 算好（删除后 total 可能变小，原 offset 越界要 clamp），视图 watch 后
   * `scroller.scrollToItem` 再置回 `null`——滚动是视图职责，store 不碰 DOM。
   */
  const scrollToRow = ref<number | null>(null)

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
  /**
   * 业务键列（契约 rest §2.11.2 的 `primary_key` 标记）：删除的行标识由它推导，
   * **不是前端按列名猜**（instruments 单列 / 小节三表复合）。
   */
  const primaryKeyColumns = computed<DataBrowserColumn[]>(
    () => columns.value.filter(column => column.primary_key),
  )
  /** 已选行数（工具条与确认对话框共用） */
  const selectedCount = computed<number>(() => selectedRowKeys.value.length)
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
    sequentialLoaded.value = 0
    rowsLoading.value = false
    // 结果集已经变了（切表/过滤/排序/删除后刷新）：已选行身份不再有对应行，必须清空
    // （契约 rest §4；#700 拍板「选择在切表/过滤/排序变化/删除成功后清空」）。
    // deleteError 刻意不清：500/超时后的自动刷新若把错误文案清掉，用户就看不到
    // 「结果未确认」了——它只在新的删除请求开始时清。
    clearSelection()
  }

  /** 把可用响应写进行窗口：`items[i]` 落在数据库行号 `offset + i` 上 */
  function applyRows(offset: number, response: DataBrowserRowsAvailable): void {
    const nextTotal = Math.max(0, Math.floor(response.total))
    total.value = nextTotal

    // #1075：total 变化重建行槽数组时保留已有已加载行（把旧数组里 row !== null 的槽复制到
    // 同 index 再覆写本次 items），避免窄屏并发 total 变化丢失已加载前缀。该保留对桌面
    // 形态同样生效：外部改库导致 total 变化时旧前缀行会暂留到下一次滚动请求覆写 / 刷新，
    // 而不是全部退化为骨架——窄屏前缀不丢失的必要代价（#1075 实现审查已记录该桌面侧影响）。
    const previous = rows.value
    let next: DataBrowserRowSlot[]
    if (previous.length === nextTotal) {
      next = previous.slice()
    } else {
      next = Array.from({ length: nextTotal }, (_, index) => {
        const slot = previous[index]
        return slot !== undefined && slot.row !== null ? { index, row: slot.row } : { index, row: null }
      })
    }

    const start = Math.max(0, Math.floor(offset))
    const clampedStart = nextTotal === 0 ? 0 : Math.max(0, Math.min(start, nextTotal - 1))
    let placed = 0
    for (let i = 0; i < response.items.length; i++) {
      const target = clampedStart + i
      if (target >= nextTotal) break
      next[target] = { index: target, row: response.items[i] }
      placed += 1
    }
    rows.value = next
    loadedStart.value = nextTotal === 0 ? -1 : clampedStart
    loadedEnd.value = nextTotal === 0
      ? -1
      : Math.min(nextTotal, clampedStart + response.items.length)

    // #1075：顺序加载前缀只在与已加载前缀相邻（或更早）的请求上推进；更深的随机定位请求
    // 只把前缀 clamp 到新的 total。空表 / total 归零时前缀清零。
    if (nextTotal === 0) {
      sequentialLoaded.value = 0
    } else if (start <= sequentialLoaded.value) {
      sequentialLoaded.value = Math.min(nextTotal, Math.max(sequentialLoaded.value, start + placed))
    } else {
      sequentialLoaded.value = Math.min(sequentialLoaded.value, nextTotal)
    }
  }

  /** 降级响应：只保留「行情库不可读」这一事实，清掉行与总行数（不得用 0 冒充） */
  function applyDegraded(reason: DataBrowserDegradedReason): void {
    available.value = false
    degradedReason.value = reason
    total.value = null
    rows.value = []
    loadedStart.value = -1
    loadedEnd.value = -1
    sequentialLoaded.value = 0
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
    rowsLoading.value = true
    try {
      const response = await dataBrowserApi.rows(buildRowsQuery(table, start))
      if (seq !== requestSeq) return  // 过期响应：已有更新的查询，丢弃
      rowsLoading.value = false
      if (!response.available) {
        applyDegraded(response.reason)
        return
      }
      available.value = true
      degradedReason.value = null
      applyRows(start, response)
    } catch (error) {
      if (seq !== requestSeq) return
      rowsLoading.value = false
      // 504 = 服务端 5 s 中止（契约 rest §2.11.3）：文案必须指向「先加过滤」；
      // 其余错误（400 参数非法 / 500 / 网络 / 超时）沿用原文案。
      rowsError.value = error instanceof ApiError && error.status === 504
        ? DATA_BROWSER_TIMEOUT_TEXT
        : '行数据加载失败'
    }
  }

  /**
   * 顺序加载下一页（#1075 / 契约 rest §2.11.1 + §4）：`offset` = 已加载行数、`limit` 仍为
   * `DATA_BROWSER_PAGE_SIZE`，响应追加进同一行数组。
   *
   * - 守卫只看 `rowsLoading`：它在 `loadRows` 内、第一次 `await` 之前同步置位（本函数同步
   *   调用 `loadRows`，中间无交错），连续触底 / 连点按钮 / 按钮与触底并发都只发一次请求；
   *   查询变化时 `resetRows()` 复位它并由 `requestSeq` 丢弃在飞响应，不再维护第二个在飞标志；
   * - 已加载完全部行（`sequentialLoaded >= total`）直接返回（不发越界请求）；
   * - 失败由 `loadRows` 写 `rowsError` 并在最新请求 settle 后复位 `rowsLoading`，按钮自动
   *   恢复可重试。
   */
  async function loadNextPage(): Promise<void> {
    if (rowsLoading.value) return
    if (total.value !== null && sequentialLoaded.value >= total.value) return
    await loadRows(sequentialLoaded.value)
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

  /** 整体替换过滤条件（清空 / 恢复等批量变更的共用入口） */
  async function setFilters(next: DataBrowserFilter[]): Promise<void> {
    filters.value = next.map(filter => ({ ...filter }))
    await reloadWithQueryChange()
  }

  /** 一键清空全部过滤：清空条件 + offset 归零重拉（契约 rest §4） */
  async function clearFilters(): Promise<void> {
    await setFilters([])
  }

  // ===== 行选择（#700）=====

  /** 单元格值 → 展示串（NULL 与空串可区分，与本页表格口径一致） */
  function formatKeyValue(value: DataBrowserRow[string] | undefined): string {
    return value === null || value === undefined ? 'NULL' : String(value)
  }

  /**
   * 行身份串：按**业务键列顺序**（列元数据声明序）取值的 JSON。
   * 用于选择去重与 `isRowSelected` 比较——列顺序稳定，因此同一行恒得同一串。
   */
  function rowKeyIdentity(key: DataBrowserRowKey): string {
    return JSON.stringify(primaryKeyColumns.value.map(column => key[column.name] ?? null))
  }

  /** 从一行数据里取出业务键（只含 `primary_key:true` 的列，前端不拼 SQL） */
  function rowKeyOf(row: DataBrowserRow): DataBrowserRowKey {
    const key: DataBrowserRowKey = {}
    for (const column of primaryKeyColumns.value) key[column.name] = row[column.name] ?? null
    return key
  }

  /** 业务键展示串：单列 = 值；复合 = 「值1 / 值2」（列名在确认对话框里另行显示） */
  function rowKeyLabel(key: DataBrowserRowKey): string {
    return Object.values(key).map(formatKeyValue).join(' / ')
  }

  /** 该行是否已被选中（按业务键值比对，不按行号/对象引用） */
  function isRowSelected(row: DataBrowserRow): boolean {
    const identity = rowKeyIdentity(rowKeyOf(row))
    return selectedRowKeys.value.some(item => rowKeyIdentity(item.key) === identity)
  }

  /** 勾选/取消勾选一行（行身份 = 业务键值；重复勾选不会产生重复元素） */
  function toggleRowSelection(row: DataBrowserRow): void {
    if (primaryKeyColumns.value.length === 0) return
    const key = rowKeyOf(row)
    const identity = rowKeyIdentity(key)
    const existing = selectedRowKeys.value.findIndex(item => rowKeyIdentity(item.key) === identity)
    if (existing >= 0) {
      selectedRowKeys.value = selectedRowKeys.value.filter((_, index) => index !== existing)
      return
    }
    selectedRowKeys.value = [...selectedRowKeys.value, { key, label: rowKeyLabel(key) }]
  }

  /** 清空选择（切表/过滤/排序变化与删除成功后由 resetRows 调用） */
  function clearSelection(): void {
    if (selectedRowKeys.value.length > 0) selectedRowKeys.value = []
  }

  /** 清删除错误（视图打开确认对话框时调用；不在多级刷新里清，见 resetRows 注释） */
  function clearDeleteError(): void {
    deleteError.value = ''
    deleteResultText.value = ''
  }

  /**
   * 删除后的刷新 + offset 重算（契约 rest §2.11.4 / §4；#700）。
   *
   * - **保留 sort / filters**：走本专用路径而不是 `selectTable`（同表会归零 offset）
   *   或 `reloadWithQueryChange`（会归零 offset）——删除后要停在用户原来的位置；
   * - 先按删除前锚点行号加载；删除后 `total` 变小导致锚点越界时，再加载最后一页
   *   （`offset = total - 1`），避免只剩骨架；
   * - 最后算出视图应滚到的行号 `scrollToRow`（`total=0` 时 0）。
   */
  async function refreshAfterDelete(anchorIndex: number): Promise<void> {
    const previousTotal = total.value ?? 0
    const anchor = Math.max(0, Math.floor(anchorIndex))
    const target = previousTotal > 0 ? Math.min(anchor, previousTotal - 1) : 0
    resetRows()
    await loadRows(target)
    if (total.value !== null && total.value > 0 && anchor > total.value - 1) {
      await loadRows(Math.max(0, total.value - 1))
    }
    const nextTotal = total.value ?? 0
    scrollToRow.value = nextTotal > 0 ? Math.min(anchor, nextTotal - 1) : 0
  }

  /**
   * 删除已选行（契约 rest §2.11.4 + §4；#700）。
   *
   * 单行是 `rows=1` 的特例：单行与多选走**同一条路径、一次请求**（不逐行发）。
   *
   * - 成功（`deleted` 可以为 0，0 不是错误）：**常驻结果文案**给出真实删除行数 → 清选择 →
   *   刷新当前查询（保留 sort/filters）→ 按 `anchorIndex` 重算 offset；
   * - 失败：按 `code` 映射真错误文案写进 `deleteError`，不清空列表、**不自动重试**；
   *   500 `delete_failed` / 超时 / 网络 = 结果未确认，仅自动刷新列表（GET）让用户
   *   看到实际数据（刷新失败不影响错误文案）。
   *
   * 成功回执走 `deleteResultText`（视图渲染的常驻行内文本）而非 toast：删除条数是用户要
   * 留存/核对的信息，瞬态 toast 会自己消失（ADR 0080 决策 4）。
   *
   * @param anchorIndex 删除前视口首行对应的数据库行号（视图用 scrollTop 换算）
   * @returns 是否删除成功（false = 失败，错误文案见 `deleteError`）
   */
  async function deleteSelectedRows(anchorIndex: number): Promise<boolean> {
    if (deletePending.value) return false
    const table = selectedTableName.value
    const keys = selectedRowKeys.value.map(item => ({ ...item.key }))
    if (!table || keys.length === 0) return false
    deletePending.value = true
    deleteError.value = ''
    deleteResultText.value = ''
    try {
      const response = await dataBrowserApi.rowsDelete(table, keys)
      const deleted = Math.max(0, Math.floor(Number(response?.deleted ?? 0)))
      clearSelection()
      if (deleted > 0) {
        deleteResultText.value = `已删除 ${deleted} 行`
      } else {
        // 0 不是错误：行可能已被并发删除——不得说成「已删除」
        deleteResultText.value = '没有行被删除（可能已被删除）'
      }
      // 删除期间用户可能已切表：刷新只作用于发起删除的那张表
      if (selectedTableName.value === table) await refreshAfterDelete(anchorIndex)
      return true
    } catch (error) {
      deleteError.value = dataBrowserDeleteErrorText(error)
      if (isDataBrowserDeleteOutcomeUnknown(error) && selectedTableName.value === table) {
        // 结果未知：刷新（GET）展示真相；这不是「重试删除」，删除请求永远不自动重发
        await refreshAfterDelete(anchorIndex)
      }
      return false
    } finally {
      deletePending.value = false
    }
  }

  /** 切表（也用于同表刷新）：offset 归零、清空旧行、重拉第一页（契约 rest §4） */
  async function selectTable(name: string): Promise<void> {
    if (!tables.value.some(table => table.name === name)) return
    // 排序/过滤是**列作用域**的：换表后旧列名可能不在新表列元数据内（后端 400 bad request），
    // 因此换表时清空查询条件；同表刷新（init 重入）保留当前条件。
    if (selectedTableName.value !== name) {
      sort.value = null
      filters.value = []
      // 删除结果文案是**表作用域**的：换表后上一张表的「已删除 N 行」不再成立，必须清。
      // 刻意**不**放进 `resetRows()`——删除后的自动刷新也走 resetRows，放进去会把刚写好的
      // 结果文案立刻清掉（`deleteError` 出于同样的理由也不在那里清，见 resetRows 注释）。
      deleteResultText.value = ''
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
    initialized.value = true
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

  // 重连数据面恢复（#1235 / ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条）：
  // 已初始化时重拉表清单与当前表第一页（保留选中表 / 排序 / 过滤，并清旧错误）。
  registerDataRecoverySource({
    id: 'data-browser',
    isInitialized: () => initialized.value,
    refresh: () => init(),
  })

  return {
    // state
    initialized,
    tables, tablesLoading, tablesError, selectedTableName,
    rows, total, available, degradedReason, rowsError,
    loadedStart, loadedEnd,
    sequentialLoaded, rowsLoading,
    sort, filters,
    selectedRowKeys, deletePending, deleteError, deleteResultText, scrollToRow,
    // computed
    selectedTable, columns, primaryKeyColumns, isEmpty, isDegraded, degradedText, emptyHintText,
    selectedCount,
    // actions
    init, selectTable, loadRows, loadNextPage,
    setSort, setFilter, removeFilter, setFilters, clearFilters,
    toggleRowSelection, isRowSelected, clearSelection, clearDeleteError, deleteSelectedRows,
  }
})
