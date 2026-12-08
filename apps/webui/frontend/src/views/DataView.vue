<script setup lang="ts">
/**
 * 数据管理页（#698 只读浏览 / #699 表头排序 + 过滤行；契约 rest §2.11 + §4）。
 *
 * - 表清单 / 中文标签 / 列清单 / 主键标记 / 空态说明**全部来自**
 *   `GET /api/data-browser/tables`；前端零硬编码表名与列清单（新增可浏览表 = 后端注册表
 *   加一条，本页不改）。
 * - 标题右侧用既有 `shared/Dropdown` 选表（下拉表达「整页作用域」而非页内视图切换，
 *   因此不用横排 tab）；标题旁小字标**真实表名**，方便与 DB Browser 对照。
 * - 滚动条映射**数据库行号**：`items` 长度恒 = `total`（未加载项渲染骨架），总高 =
 *   total × 行高；松手后 `offset = floor(scrollTop / 行高)`，请求该段并填充对应行——
 *   不是按「已加载数组下标」滚动。
 * - 拖拽滚动条**松手才发**请求（滚动停顿 150 ms）：dzweb 只有单 IO 线程，连续触发会挤占
 *   交易数据列表的请求（契约 rest §4「为保护 dzweb 单 IO 线程」）。请求带序号，以最后一次
 *   查询为准（过期响应丢弃在 store）。
 * - `available:false`（行情库不可用）与 `available:true,total=0`（表为空）是**两个不同
 *   事实**，分别渲染、不得互相冒充；empty_hint 优先于通用空态（契约 rest §2.11/§4）。
 *
 * #699 增补（契约 rest §2.11.3 + §4）：
 * - **表头可点**：三态循环 none→asc→desc→none（第三次回默认业务键升序），▲/▼ 由 store
 *   的排序状态派生；表头高度仍是 32px（不因交互改样式）。
 * - **过滤行**：每列一个运算符下拉 + 值输入框。运算符按列类型裁剪（text 6 种 / 数值 7 种，
 *   token 与契约一致、下拉文案中文）；`is_null` 无输入框，`between` 两个输入框。
 *   过滤行与表头/数据行**共用 `.data-view__cell` flex 布局类**保证列对齐，数据行高仍 36px。
 * - **触发时机**（契约 rest §4）：输入**回车立即**发请求，否则**防抖 300 ms**；连续输入
 *   中间不产生逐字符请求（保护 dzweb 单 IO 线程）。数值框非数字 / between 只填一端时
 *   前端兜底不发请求（权威校验在后端 400）。
 * - 过滤/排序变化后结果集行号已变：offset 归零由 store 负责，视图同时把视口滚回首行
 *   （否则深位置过滤后只会看到骨架）。
 * - 超时（504）文案「排序太慢，请先加过滤」由 store 给出，视图只渲染 `rowsError`。
 *
 * 为什么用 `scroll` + 150ms 防抖，而不用 RecycleScroller 的 `scroll-start`/`scroll-end`：
 * vue-virtual-scroller 3.x 的这两个事件在「可见区到达列表首/尾」时触发（不是指针松手时），
 * 用它发请求会在「拖到中间松手」时一次都不触发，无法满足本票 AC。
 */
import { computed, onBeforeUnmount, onMounted, ref, watch } from 'vue'
import { RecycleScroller } from 'vue-virtual-scroller'
import 'vue-virtual-scroller/dist/vue-virtual-scroller.css'
import Dropdown from '@/components/shared/Dropdown.vue'
import type { DropdownItem } from '@/components/shared/Dropdown.vue'
import Icon from '@/components/shared/Icon.vue'
import { useDataBrowserStore } from '@/stores/dataBrowser'
import type {
  DataBrowserBetweenValue,
  DataBrowserColumn,
  DataBrowserFilter,
  DataBrowserFilterOp,
  DataBrowserFilterValue,
  DataBrowserRow,
} from '@/types/dataBrowser'

/** 行高固定 36px：RecycleScroller 用它算可视窗口，滚动条总高 = total × 行高 */
const ROW_HEIGHT = 36
/** 滚动停顿多久算「松手」：期间不发请求（契约 rest §4） */
const SCROLL_IDLE_MS = 150
/** 过滤输入防抖：契约 rest §4「过滤输入回车或防抖 300 ms 后才发请求」 */
const FILTER_DEBOUNCE_MS = 300

/** 运算符下拉选项：`value` = 契约 token（发送值），`label` = 中文文案（显示值） */
interface FilterOperatorOption {
  value: DataBrowserFilterOp
  label: string
}

/** 文本列运算符（契约 rest §2.11.3）：value 为字符串；is_null 无输入框 */
const TEXT_FILTER_OPERATORS: readonly FilterOperatorOption[] = [
  { value: 'contains', label: '包含' },
  { value: 'eq', label: '等于' },
  { value: 'ne', label: '不等于' },
  { value: 'begins', label: '开头是' },
  { value: 'ends', label: '结尾是' },
  { value: 'is_null', label: '为空' },
]

/** 数值列运算符（integer / real）：value 为 number，between 为两端闭区间 */
const NUMERIC_FILTER_OPERATORS: readonly FilterOperatorOption[] = [
  { value: 'eq', label: '=' },
  { value: 'ne', label: '≠' },
  { value: 'gt', label: '>' },
  { value: 'ge', label: '≥' },
  { value: 'lt', label: '<' },
  { value: 'le', label: '≤' },
  { value: 'between', label: '区间' },
]

/** 单列过滤输入态（视图本地草稿，不直接进请求；commit 后由 store 落成 wire 条件） */
interface ColumnFilterInput {
  op: DataBrowserFilterOp
  /** 单值过滤的输入文本（text / 单值数值） */
  value: string
  /** between 下限输入文本 */
  low: string
  /** between 上限输入文本 */
  high: string
}

/** 过滤输入框可绑定的字段名（三种输入框共用一套 handler） */
type FilterField = 'value' | 'low' | 'high'

/** 提交给 store 的过滤动作：设置某列条件 / 移除某列条件（null = 不合法，不发请求） */
type FilterAction =
  | { kind: 'set'; op: DataBrowserFilterOp; value?: DataBrowserFilterValue }
  | { kind: 'remove' }

/** 真实 RecycleScroller 暴露的滚动定位方法（测试 stub 也提供同型 API） */
interface ScrollableScroller {
  scrollToItem?: (index: number, options?: unknown) => void
}

const store = useDataBrowserStore()

/** 下拉选项全部来自注册表：值 = 真实表名，文案 = 中文标签 */
const tableOptions = computed<DropdownItem[]>(() => store.tables.map(table => ({
  value: table.name,
  label: table.label,
})))

/** 空态说明：注册表的 empty_hint 优先，缺省时回落到通用文案（契约 rest §2.11.2 / §4） */
const emptyHintText = computed<string>(() => store.emptyHintText || '当前表没有数据')

/**
 * 有过滤且命中 0 行：与「表为空」是不同事实（契约 rest §2.11.3）。
 * 此时保留表头/过滤行让用户在结果上继续调整，数据区只提示「无匹配行」；
 * 只有**无过滤**的 total=0 才走 #698 的空态分支（empty_hint/通用空态文案）。
 *
 * 与契约 §4 的偏差记录（#699 拍板）：§4 原文只写「`available:true` 且 `total=0` 时展示空态」；
 * 本页把「无匹配行」与「表为空」再分一层——两者都仍是空态（**不冒充**降级），只是文案不同，
 * 目的是避免过滤后过滤行消失、用户只能全部清空才能继续调整。决策记录见 issue #699 收尾评论。
 */
const hasNoMatchingRows = computed<boolean>(
  () => store.filters.length > 0 && store.total === 0,
)

/** 滚动停顿计时器：每次 scroll 重置；卸载/切表时取消，避免卸载后仍发请求 */
let scrollIdleTimer: ReturnType<typeof setTimeout> | null = null

/** 每列一个防抖计时器：连续输入只在停顿 300ms 后提交一次 */
const filterTimers = new Map<string, ReturnType<typeof setTimeout>>()

/** 过滤输入草稿（按列名索引；列清单变化时整体重建，见 watch） */
const filterInputs = ref<Record<string, ColumnFilterInput>>({})

/**
 * 虚拟滚动容器引用：过滤/排序变化后把视口滚回首行。
 * 类型用 `unknown` 再在调用点窄化——真实组件与测试 stub 都只有可选 `scrollToItem`。
 */
const scrollerRef = ref<unknown>(null)

function defaultFilterInput(column: DataBrowserColumn): ColumnFilterInput {
  return {
    // 默认运算符：文本「包含」、数值「等于」（都是最常用的一项）
    op: column.type === 'text' ? 'contains' : 'eq',
    value: '',
    low: '',
    high: '',
  }
}

/** 组件重挂载（路由离开再回来）后 store 仍可能保留过滤条件：把它还原成输入态 */
function inputFromFilter(column: DataBrowserColumn, filter: DataBrowserFilter): ColumnFilterInput {
  const input = defaultFilterInput(column)
  input.op = filter.op
  if (filter.op === 'is_null' || filter.value === undefined) return input
  if (Array.isArray(filter.value)) {
    input.low = String(filter.value[0])
    input.high = String(filter.value[1])
    return input
  }
  input.value = String(filter.value)
  return input
}

/** 取某列过滤草稿（渲染期只读：缺省时返回默认值，不写响应式状态） */
function filterInputFor(column: DataBrowserColumn): ColumnFilterInput {
  return filterInputs.value[column.name] ?? defaultFilterInput(column)
}

/** 取某列过滤草稿并确保落进响应式表（只在事件处理里调用，避免渲染期改状态） */
function ensureFilterInput(column: DataBrowserColumn): ColumnFilterInput {
  const existing = filterInputs.value[column.name]
  if (existing) return existing
  const created = defaultFilterInput(column)
  filterInputs.value[column.name] = created
  return created
}

/**
 * 列清单/表变化：过滤草稿整体重建并取消待提交防抖。
 *
 * 草稿不是唯一真相——store 是单例，`filters` 会跨路由重挂载保留；因此这里按
 * `store.filters` 回填，否则离开 `/data` 再回来会出现「查询仍带过滤、输入框却空白」的错位。
 * 换表时 store 已先清空条件（`selectTable`），所以换表自然回落到默认草稿。
 */
function resetFilterInputs(): void {
  cancelAllFilterTimers()
  const next: Record<string, ColumnFilterInput> = {}
  for (const column of store.columns) {
    const filter = store.filters.find(candidate => candidate.column === column.name)
    next[column.name] = filter ? inputFromFilter(column, filter) : defaultFilterInput(column)
  }
  filterInputs.value = next
}

watch(() => store.columns, resetFilterInputs, { immediate: true })

function cancelScrollIdle(): void {
  if (scrollIdleTimer !== null) {
    clearTimeout(scrollIdleTimer)
    scrollIdleTimer = null
  }
}

function cancelFilterTimer(columnName: string): void {
  const timer = filterTimers.get(columnName)
  if (timer !== undefined) {
    clearTimeout(timer)
    filterTimers.delete(columnName)
  }
}

function cancelAllFilterTimers(): void {
  for (const timer of filterTimers.values()) clearTimeout(timer)
  filterTimers.clear()
}

/** 滚动位置 → 数据库行号：floor(scrollTop / 行高)，clamp 到 [0, max(0, total-1)] */
function offsetAtScrollTop(scrollTop: number): number {
  const total = store.total ?? 0
  if (total <= 0) return 0
  return Math.max(0, Math.min(total - 1, Math.floor(scrollTop / ROW_HEIGHT)))
}

/** 滚动事件（拖拽/滚轮都会来）：只重置 150ms 计时器，**停顿后**才发一次请求 */
function handleScroll(event: Event): void {
  const element = (event.target ?? event.currentTarget) as HTMLElement | null
  if (!element) return
  const offset = offsetAtScrollTop(element.scrollTop)
  cancelScrollIdle()
  scrollIdleTimer = setTimeout(() => {
    scrollIdleTimer = null
    void store.loadRows(offset)
  }, SCROLL_IDLE_MS)
}

/** 选表：清掉待发的滚动/过滤请求，offset 归零与重拉第一页由 store 负责 */
function handleTableChange(value: string | number): void {
  cancelScrollIdle()
  cancelAllFilterTimers()
  void store.selectTable(String(value))
}

/** 列单元格类：文本左对齐、数值右对齐（类型来自列元数据，不猜列名） */
function isNumericColumn(column: DataBrowserColumn): boolean {
  return column.type !== 'text'
}

// ===== 表头排序（#699：三态 none→asc→desc→none）=====

/** 当前列的排序方向；null = 未按该列排序（默认业务键序） */
function sortDirOf(column: DataBrowserColumn): 'asc' | 'desc' | null {
  const sort = store.sort
  if (sort === null || sort.column !== column.name) return null
  return sort.dir
}

/** 表头排序指示：▲ 升序 / ▼ 降序 / 空串（未排序） */
function sortIndicator(column: DataBrowserColumn): string {
  const dir = sortDirOf(column)
  if (dir === null) return ''
  return dir === 'asc' ? '▲' : '▼'
}

/** 点击表头：排序状态由 store 统一循环，视图只触发 */
function handleSort(column: DataBrowserColumn): void {
  prepareQueryChange()
  void store.setSort(column.name)
}

// ===== 过滤行（#699：按列类型裁剪运算符 + 300ms 防抖/回车立即）=====

/** 某列可用的运算符集合：text 6 种 / integer+real 7 种（契约 rest §2.11.3） */
function operatorOptions(column: DataBrowserColumn): readonly FilterOperatorOption[] {
  return column.type === 'text' ? TEXT_FILTER_OPERATORS : NUMERIC_FILTER_OPERATORS
}

/**
 * 条件变化前的视图侧收尾：
 * 1. 取消待发的滚动请求（否则 150ms 后会用旧 offset 发一次过期查询）；
 * 2. 视口滚回首行——offset 归零的视觉对应，否则深位置过滤后视口停在旧行号只看得到骨架。
 */
function prepareQueryChange(): void {
  cancelScrollIdle()
  resetScrollToTop()
}

function resetScrollToTop(): void {
  const scroller = scrollerRef.value as ScrollableScroller | null
  if (scroller && typeof scroller.scrollToItem === 'function') scroller.scrollToItem(0)
}

/** 数值文本 → number；空串 / 非有限数 → null（由调用点区分「无过滤」与「非法输入」） */
function parseNumeric(raw: string): number | null {
  const text = raw.trim()
  if (text === '') return null
  const value = Number(text)
  return Number.isFinite(value) ? value : null
}

/**
 * 把单列草稿判成一个过滤动作（null = 输入不合法/不完整，前端兜底不发请求）：
 * - text：空串 = 该列无过滤（remove），否则按当前运算符；
 * - 数值单值：空串 = 无过滤，非数字 = 不发请求；
 * - between：两端都空 = 无过滤，只填一端/非数字 = 不发请求，两端都是数字才生效。
 */
function resolveFilterAction(column: DataBrowserColumn, input: ColumnFilterInput): FilterAction | null {
  if (input.op === 'is_null') return { kind: 'set', op: 'is_null' }
  if (column.type === 'text') {
    return input.value === ''
      ? { kind: 'remove' }
      : { kind: 'set', op: input.op, value: input.value }
  }
  if (input.op === 'between') {
    if (input.low.trim() === '' && input.high.trim() === '') return { kind: 'remove' }
    const low = parseNumeric(input.low)
    const high = parseNumeric(input.high)
    if (low === null || high === null) return null
    // 闭区间要求 low ≤ high（契约 rest §2.11.3）：前端兜底不发注定 400 的请求
    if (low > high) return null
    const range: DataBrowserBetweenValue = [low, high]
    return { kind: 'set', op: 'between', value: range }
  }
  if (input.value.trim() === '') return { kind: 'remove' }
  const value = parseNumeric(input.value)
  if (value === null) return null
  return { kind: 'set', op: input.op, value }
}

/** 提交某列当前草稿（防抖到期 / 回车 / 切换运算符时调用） */
async function commitFilter(column: DataBrowserColumn): Promise<void> {
  const action = resolveFilterAction(column, filterInputFor(column))
  if (action === null) return
  prepareQueryChange()
  if (action.kind === 'remove') {
    await store.removeFilter(column.name)
    return
  }
  await store.setFilter(column.name, action.op, action.value)
}

function scheduleFilterCommit(column: DataBrowserColumn): void {
  cancelFilterTimer(column.name)
  filterTimers.set(column.name, setTimeout(() => {
    filterTimers.delete(column.name)
    void commitFilter(column)
  }, FILTER_DEBOUNCE_MS))
}

/** 运算符切换：立即提交（下拉本身不是逐字符输入，无需防抖） */
function handleOperatorChange(column: DataBrowserColumn, event: Event): void {
  const target = event.target as HTMLSelectElement
  ensureFilterInput(column).op = target.value as DataBrowserFilterOp
  cancelFilterTimer(column.name)
  void commitFilter(column)
}

/** 输入框 typing：更新草稿 + 重置该列 300ms 防抖 */
function handleFilterFieldInput(column: DataBrowserColumn, field: FilterField, event: Event): void {
  ensureFilterInput(column)[field] = (event.target as HTMLInputElement).value
  // 输入期间不走滚动查询：避免 150ms 后拿旧 offset 发一次与本次过滤无关的请求
  cancelScrollIdle()
  scheduleFilterCommit(column)
}

/** 回车：立即提交并清掉防抖（契约 rest §4） */
function handleFilterCommitNow(column: DataBrowserColumn): void {
  cancelFilterTimer(column.name)
  void commitFilter(column)
}

/** 过滤草稿全部回到默认（一键清空过滤时用；不读 store.filters——它此刻还没被清空） */
function clearFilterInputs(): void {
  cancelAllFilterTimers()
  const next: Record<string, ColumnFilterInput> = {}
  for (const column of store.columns) next[column.name] = defaultFilterInput(column)
  filterInputs.value = next
}

/** 一键清空过滤：清空全部条件 + 输入框复位 + offset 归零重拉（契约 rest §4） */
function handleClearFilters(): void {
  clearFilterInputs()
  prepareQueryChange()
  void store.clearFilters()
}

/**
 * 单元格文本：NULL 一律显示 `NULL`（空串与 NULL 可区分）。
 * 契约允许「空 / NULL」二选一，但同一页必须一致——这里是唯一格式化点。
 */
function formatCell(value: DataBrowserRow[string] | undefined): string {
  return value === null || value === undefined ? 'NULL' : String(value)
}

onMounted(() => { void store.init() })
onBeforeUnmount(() => {
  cancelScrollIdle()
  cancelAllFilterTimers()
})
</script>

<template>
  <div class="data-view">
    <div class="page-header data-view__header">
      <div class="data-view__heading">
        <h1 class="data-view__title">数据管理</h1>
        <!-- 真实表名小字：与 DB Browser 对照用，值来自注册表 name 字段 -->
        <span
          v-if="store.selectedTableName"
          class="data-view__table-name"
          data-test="data-table-name"
        >{{ store.selectedTableName }}</span>
        <!-- 总行数只在「行情库可读」时出现：降级时没有任何行数事实，不得显示 0 行 -->
        <span
          v-if="!store.isDegraded && store.total !== null"
          class="data-view__total"
          data-test="data-total"
        >共 {{ store.total }} 行</span>
        <!-- 一键清空过滤（#699）：无过滤时禁用；过滤多到没有结果时也能从这里退出 -->
        <button
          class="ds-btn ds-btn--secondary ds-btn--sm"
          type="button"
          data-test="data-clear-filters"
          :disabled="store.filters.length === 0"
          title="清空所有过滤条件并从第一页重新加载"
          @click="handleClearFilters"
        >清空过滤</button>
      </div>
      <Dropdown
        id="data-view-table-select"
        :items="tableOptions"
        :model-value="store.selectedTableName"
        placeholder="选择数据表"
        :disabled="store.tablesLoading || tableOptions.length === 0"
        data-test="data-table-select"
        @update:model-value="handleTableChange"
      />
    </div>

    <div
      v-if="store.tablesError"
      class="data-view__alert"
      role="alert"
      data-test="data-tables-error"
    >{{ store.tablesError }}</div>

    <div
      v-else-if="store.tablesLoading && store.tables.length === 0"
      class="data-view__status"
      data-test="data-loading"
    >加载中...</div>

    <!-- 降级（行情库不可用）：独立于空表；不渲染表格、不显示行数 -->
    <div
      v-else-if="store.isDegraded"
      class="data-view__degraded"
      role="status"
      data-test="data-degraded"
    >
      <Icon name="Tips" :size="14" />
      <span>{{ store.degradedText }}</span>
    </div>

    <!-- 空表（行情库可读且 total=0）：优先展示注册表的 empty_hint。
         只在**无过滤**时进入；有过滤的 0 行是「无匹配行」，不能冒充「表为空」 -->
    <div
      v-else-if="store.isEmpty && store.filters.length === 0"
      class="data-view__empty ds-empty"
      data-test="data-empty"
    >
      <div class="ds-empty__icon"><Icon name="Bar-list" :size="20" /></div>
      <p class="ds-empty__title">{{ store.selectedTable?.label ?? '当前表' }}为空</p>
      <p class="ds-empty__desc" data-test="data-empty-hint">{{ emptyHintText }}</p>
    </div>

    <div v-else class="data-view__table">
      <div
        v-if="store.rowsError"
        class="data-view__alert"
        role="alert"
        data-test="data-rows-error"
      >{{ store.rowsError }}</div>

      <!-- 列由 API 列元数据顺序渲染：不过滤、不重排（契约 rest §2.11.2） -->
      <div class="data-view__columns" data-test="data-columns">
        <span
          v-for="column in store.columns"
          :key="column.name"
          class="data-view__cell data-view__cell--head"
          :class="{ 'data-view__cell--num': isNumericColumn(column) }"
          role="button"
          tabindex="0"
          :data-test="`data-sort-${column.name}`"
          title="点击排序：升序 → 降序 → 默认"
          @click="handleSort(column)"
          @keydown.enter.prevent="handleSort(column)"
          @keydown.space.prevent="handleSort(column)"
        >{{ column.name }}
          <span
            class="data-view__sort"
            data-test="data-sort-indicator"
            aria-hidden="true"
          >{{ sortIndicator(column) }}</span><span
            v-if="column.primary_key"
            class="data-view__pk"
            data-test="data-column-pk"
            title="主键"
            aria-label="主键"
          >主键</span></span>
      </div>

      <!-- 过滤行（#699）：每列一个运算符下拉 + 值输入框；与表头/数据行共用
           `.data-view__cell` 保证列对齐（不另写一套列宽），行高不动 36px / 表头 32px -->
      <div class="data-view__filters" data-test="data-filter-row">
        <div
          v-for="column in store.columns"
          :key="column.name"
          class="data-view__cell data-view__cell--filter"
          :class="{ 'data-view__cell--num': isNumericColumn(column) }"
        >
          <select
            class="data-view__filter-select"
            :data-test="`data-filter-op-${column.name}`"
            :value="filterInputFor(column).op"
            :aria-label="`${column.name} 过滤运算符`"
            @change="handleOperatorChange(column, $event)"
          >
            <option
              v-for="operator in operatorOptions(column)"
              :key="operator.value"
              :value="operator.value"
            >{{ operator.label }}</option>
          </select>

          <!-- between：两个输入框；is_null 不渲染输入框（契约 rest §2.11.3） -->
          <span v-if="filterInputFor(column).op === 'between'" class="data-view__filter-range">
            <input
              class="data-view__filter-input"
              type="text"
              inputmode="decimal"
              placeholder="下限"
              :data-test="`data-filter-low-${column.name}`"
              :aria-label="`${column.name} 过滤下限`"
              :value="filterInputFor(column).low"
              @input="handleFilterFieldInput(column, 'low', $event)"
              @keydown.enter.prevent="handleFilterCommitNow(column)"
            >
            <input
              class="data-view__filter-input"
              type="text"
              inputmode="decimal"
              placeholder="上限"
              :data-test="`data-filter-high-${column.name}`"
              :aria-label="`${column.name} 过滤上限`"
              :value="filterInputFor(column).high"
              @input="handleFilterFieldInput(column, 'high', $event)"
              @keydown.enter.prevent="handleFilterCommitNow(column)"
            >
          </span>
          <input
            v-else-if="filterInputFor(column).op !== 'is_null'"
            class="data-view__filter-input"
            type="text"
            :inputmode="isNumericColumn(column) ? 'decimal' : undefined"
            placeholder="过滤"
            :data-test="`data-filter-input-${column.name}`"
            :aria-label="`${column.name} 过滤值`"
            :value="filterInputFor(column).value"
            @input="handleFilterFieldInput(column, 'value', $event)"
            @keydown.enter.prevent="handleFilterCommitNow(column)"
          >
        </div>
      </div>

      <div class="data-view__body">
        <!-- 有过滤且 0 行：不是「表为空」——保留表头/过滤行，提示调整条件而不是整页空态 -->
        <div
          v-if="hasNoMatchingRows"
          class="data-view__status"
          data-test="data-no-matches"
        >无匹配行，调整过滤条件或点『清空过滤』</div>
        <!-- items 长度 = total：总高映射数据库行号；未加载项由默认插槽渲染骨架 -->
        <RecycleScroller
          v-else
          ref="scrollerRef"
          class="data-view__scroller"
          :items="store.rows"
          :item-size="ROW_HEIGHT"
          key-field="index"
          @scroll="handleScroll"
        >
          <template #default="{ item }">
            <div class="data-view__row" data-test="data-row" :data-row-index="item.index">
              <span
                v-for="column in store.columns"
                :key="column.name"
                class="data-view__cell"
                :class="{ 'data-view__cell--num': isNumericColumn(column) }"
                :title="item.row !== null ? formatCell(item.row[column.name]) : undefined"
              >
                <template v-if="item.row !== null">{{ formatCell(item.row[column.name]) }}</template>
                <span v-else class="data-view__skeleton" data-test="data-skeleton" aria-hidden="true"></span>
              </span>
            </div>
          </template>
        </RecycleScroller>
      </div>
    </div>
  </div>
</template>

<style scoped>
.data-view {
  flex: 1;
  display: flex;
  flex-direction: column;
  min-height: 0;
  max-width: 1600px;
  width: 100%;
  margin: 0 auto;
  padding: var(--spacer-32) var(--spacer-24);
}

.page-header {
  margin-bottom: var(--spacer-24);
}

/* 页头：左「标题 + 真实表名 + 总行数 + 清空过滤」，右「选表下拉」 */
.data-view__header {
  display: flex;
  align-items: center;
  justify-content: space-between;
  flex-wrap: wrap;
  gap: var(--spacer-8);
}

.data-view__heading {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: var(--spacer-8);
}

.data-view__title {
  margin: 0;
  font-size: var(--heading-xl-font-size);
  line-height: var(--heading-xl-line-height);
  font-weight: var(--heading-xl-font-weight);
  color: var(--text-default);
}

/* 真实表名小字（等宽便于与 DB Browser 表名逐字对照） */
.data-view__table-name {
  font-family: var(--code-terminal-font-family);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  color: var(--text-tertiary);
}

.data-view__total {
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  color: var(--text-secondary);
  font-variant-numeric: tabular-nums;
}

/* 选表下拉定宽：表标签长度差异不推挤页头 */
.data-view__header :deep(.ds-dropdown) {
  width: 200px;
  flex-shrink: 0;
}

.data-view__status {
  padding: var(--spacer-48);
  text-align: center;
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
}

.data-view__alert {
  margin-bottom: var(--spacer-8);
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--status-error-default);
  border-radius: var(--radius-8);
  background: var(--status-error-surface-l1);
  color: var(--status-error-default);
  font-size: var(--body-sm-font-size);
}

/* 降级提示（行情库不可用）：与空表是**不同事实**，视觉与 data-test 都分开 */
.data-view__degraded {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--status-warning-default);
  border-radius: var(--radius-8);
  background: var(--status-warning-surface-l1);
  color: var(--status-warning-default);
  font-size: var(--body-sm-font-size);
}

/* 空表：纵向居中显示注册表下发的 empty_hint */
.data-view__empty {
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  flex: 1;
  min-height: 0;
  gap: var(--spacer-4);
  text-align: center;
}

.data-view__table {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
  overflow: hidden;
}

/* 表头/过滤行/数据行共用同一组布局规则与单元格类：列宽对齐只靠这一份定义 */
.data-view__columns,
.data-view__filters,
.data-view__row {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: 0 var(--spacer-12);
  white-space: nowrap;
}

.data-view__columns {
  height: 32px;
  flex-shrink: 0;
  border-bottom: 1px solid var(--border-neutral-l1);
  background: var(--bg-base-secondary);
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
  font-weight: var(--font-weight-medium);
}

/* 表头可点排序（#699）：高度仍由 .data-view__columns 的 32px 决定，不在此改 */
.data-view__cell--head {
  cursor: pointer;
  user-select: none;
}

.data-view__cell--head:hover,
.data-view__cell--head:focus-visible {
  color: var(--text-secondary);
}

.data-view__sort {
  margin-left: var(--spacer-4);
  color: var(--text-secondary);
}

/* 过滤行：与表头/数据行共用 flex 布局与 .data-view__cell 列宽，列对齐只靠这一份。
   单元格内「运算符 + 值」纵向排列：instruments 有 15 列（每列约 94px），横排会把值
   输入框挤到不可用；纵向排列后每列仍有整列宽度的输入框，between 的两端落在同一行。 */
.data-view__filters {
  flex-shrink: 0;
  align-items: stretch;
  padding-top: var(--spacer-4);
  padding-bottom: var(--spacer-4);
  border-bottom: 1px solid var(--border-neutral-l1);
  background: var(--bg-base-secondary);
}

.data-view__cell--filter {
  display: flex;
  flex-direction: column;
  align-items: stretch;
  gap: var(--spacer-4);
}

.data-view__filter-range {
  display: flex;
  gap: var(--spacer-4);
}

.data-view__filter-select {
  width: 100%;
  height: 24px;
  min-width: 0;
  padding: 0 var(--spacer-4);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-4);
  background: var(--bg-overlay-l1);
  color: var(--text-default);
  font-family: var(--body-base-font-family);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.data-view__filter-input {
  flex: 1 1 0;
  width: 100%;
  height: 24px;
  min-width: 0;
  padding: 0 var(--spacer-8);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-4);
  background: var(--bg-overlay-l1);
  color: var(--text-default);
  font-family: var(--body-base-font-family);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.data-view__body {
  flex: 1;
  min-height: 0;
  overflow: hidden;
}

.data-view__scroller {
  height: 100%;
}

.data-view__row {
  height: 36px;
  font-size: var(--body-sm-font-size);
  color: var(--text-default);
  font-variant-numeric: tabular-nums;
}

.data-view__row:hover {
  background: var(--bg-overlay-l1);
}

.data-view__cell {
  flex: 1 1 120px;
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
}

.data-view__cell--num {
  text-align: right;
}

/* 主键标记：文案来自列元数据 primary_key（契约 rest §2.11.2），不是前端按列名猜 */
.data-view__pk {
  margin-left: var(--spacer-4);
  padding: 0 var(--spacer-4);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-4);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  color: var(--text-tertiary);
}

/* 未加载行的骨架：行高固定，骨架必须比行矮才不撑出滚动抖动 */
.data-view__skeleton {
  display: block;
  width: 60%;
  height: var(--spacer-10);
  border-radius: var(--radius-4);
  background: var(--bg-overlay-l2);
}
</style>
