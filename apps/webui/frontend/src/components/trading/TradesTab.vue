<script setup lang="ts">
/**
 * 成交 tab（#248；#737 起为**历史直查**列表）。
 *
 * 展示职责全部在组件局部的历史 store（`createTdListStore` 的实例，见下）与
 * `composables/tdTradeView`（合并/精度/排序都是纯函数或 store 状态）；交互逻辑（筛选/
 * 视口/预取/气泡）与委托 tab 共用 `composables/tdListTab`——两份 tab 只有「哪一份 store、
 * 哪几列」的差别，不为成交另写一套。
 *
 * ## 数据来源（#737，ADR 0079 决策 3/4/6）
 *
 * 成交 tab 全部走 **REST 直查历史交易日**：本组件**不实例化实时 store
 * （`stores/tdTrades`，只从它 import 窗口容量常量）、不注册任何 WS 订阅**。实时
 * `td_trade_report` 只喂仪表盘（wsHandlers 不变）；本实例没有 `eventType`，`applyRowEvent`
 * 是 no-op。
 *
 * 虚拟滚动：`RecycleScroller` 只渲染可视行，有界窗口 2000 行由 store 保证。
 * 精度：一律 `toFixed(price_decimals)`（契约 webui-ws §5 第 12 条，禁止自行推断小数位）。
 * 行 key：成交业务键 `account|date|exchange|trade_id`（`trade_id` 仅交易所内唯一，不能用它单键）。
 */
import { computed, onBeforeUnmount, onMounted, onUnmounted, reactive, ref, watch } from 'vue'
import { RecycleScroller } from 'vue-virtual-scroller'
import type { RecycleScrollerExposed } from 'vue-virtual-scroller'
import 'vue-virtual-scroller/dist/vue-virtual-scroller.css'
import Icon from '@/components/shared/Icon.vue'
import ColumnResizeHandle from '@/components/shared/ColumnResizeHandle.vue'
import SortableColumnHeader from '@/components/shared/SortableColumnHeader.vue'
import TdColumnSettingsDialog from '@/components/trading/TdColumnSettingsDialog.vue'
import TdExportToolbar from '@/components/trading/TdExportToolbar.vue'
import TdAccountCell from '@/components/trading/TdAccountCell.vue'
import TdAccountDetailDialog, { type TdAccountDetailTarget } from '@/components/trading/TdAccountDetailDialog.vue'
import { TD_TRADES_WINDOW_CAPACITY } from '@/stores/tdTrades'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { createTdListStore } from '@/composables/tdListStore'
import type { TdListQuery, TdListResponse, TdListScope } from '@/composables/tdListStore'
import {
  collectPagedRows,
  degradedReasonText,
  exportColumnsFromTable,
  useRowSelection,
  useTableExport,
} from '@/composables/tableExport'
import type { ExportColumn, ExportRunContext } from '@/composables/tableExport'
import type { TdHistoryAccountEntry } from '@/api/td'
import { tdApi } from '@/api/td'
import {
  formatTdPrice,
  formatTdTime,
  tdDirectionColorClass,
  tdDirectionText,
  tdPositionEffectText,
} from '@/composables/tdOrderView'
import { tdTradeBusinessKey, tdTradeIdText } from '@/composables/tdTradeView'
import {
  createTdCellTitle,
  handleListUpdate,
  isTdListAccountSelected,
  isTdListLastSelectedAccount,
  jumpListToTop,
  refreshTdList,
  tdListAccountOptions,
  tdListFilterLabel,
  toggleTdListAccount,
  useTdColumnSettings,
} from '@/composables/tdListTab'
import type { TdListColumn } from '@/composables/tdListTab'
import {
  COLUMN_WIDTH_OVERRIDE_MAX,
  COLUMN_WIDTH_OVERRIDE_MIN,
  TRADING_COLUMN_CELL_FONT,
} from '@/composables/columnWidthEngine'
import { useTableColumnState } from '@/composables/useTableColumnState'
import { createSyncedTableColumnStateAdapter } from '@/composables/tableColumnStateSync'
import { serverRowSortQuery, useTableRowSort, watchRowSortChange } from '@/composables/useTableRowSort'
import type { TableRowSortController } from '@/composables/useTableRowSort'
import { formatTdDate } from '@/composables/tdPositionView'
import type { TdTradeRow } from '@/types/api'

/**
 * 页面下发的查询作用域与展示元信息（#737）：与委托 tab 同形（见 OrdersTab.vue 同名字段）。
 */
const props = defineProps<{
  date: string
  accountOptions: string[]
  accountMeta: TdHistoryAccountEntry[]
}>()

/**
 * 历史列表实例（#737）：**组件局部**（不新建 store 文件、不进 `stores/**`）。
 * `eventType` 缺省 → 不消费任何 WS 事件；`scope` 注入交易日与账户选项全集。
 */
const scope = ref<TdListScope>({ date: props.date, accounts: props.accountOptions })
const store = reactive(createTdListStore<TdTradeRow>({
  // 排序（#1370）：闭包在请求时读取当前 rowSort（setup 完成后才首次 fetch）；取消排序时
  // sortQuery() 为空对象，请求形状回默认序（不带 sort/dir）
  fetch: (query: TdListQuery) =>
    tdApi.getTrades({ ...query, ...sortQuery() }) as Promise<TdListResponse<TdTradeRow>>,
  // 服务端排序时保留响应源顺序（store 的 mergeTdRows 缺省按 sort_key 重排，见 #1370）
  preserveOrder: (): boolean => rowSort.sortKey.value !== null,
  keyOf: tdTradeBusinessKey,
  capacity: TD_TRADES_WINDOW_CAPACITY,
  scope,
}))

const scroller = ref<RecycleScrollerExposed<TdTradeRow> | null>(null)

/**
 * 账户展示名解析（ADR 0056 决策 9 / 契约 td-config §8）：模板里按 `account_id` 现查
 * `tdAccounts.displayName`（`account_name` 空则回落 id），**不在行数据里缓存名字副本**——
 * 历史行来自 REST 基线/交易库，改名后不会重推，只有现查才能让它们立刻显示新名字。
 * 过滤参数始终是 `account_id`。
 */
const tdAccounts = useTdAccountsStore()

/** 历史账户元信息索引（已删除账户的标灰/徽标与展示名回落用，见下） */
const accountMetaById = computed<Map<string, TdHistoryAccountEntry>>(
  () => new Map(props.accountMeta.map(entry => [entry.account_id, entry])),
)

/** 账户是否已删除（不在账户注册表 = 已删除；历史行仍可查询） */
function isDeletedAccount(account: string): boolean {
  return accountMetaById.value.get(account)?.deleted === true
}

/**
 * 账户展示名（#737 历史口径）：
 * - 未删除账户优先注册表最新名字（改名即时生效，`displayName` 空名回落 id）；
 * - 已删除账户注册表已无记录，回落历史端点给的 `account_name`（通常为空）→ `account_id`。
 */
function accountLabel(account: string): string {
  if (!isDeletedAccount(account)) return tdAccounts.displayName(account)
  return accountMetaById.value.get(account)?.account_name || account
}

/** 行高固定 36px：RecycleScroller 据此算可视窗口（列多、单行不可换行） */
const ROW_HEIGHT = 36

/** 账户筛选面板开合（面板本身常驻 DOM 会挤压表格宽度，默认收起） */
const filterOpen = ref(false)

/** 筛选面板里的账户选项（历史账户全集排序；#737 注入集合） */
const filterAccountOptions = computed<string[]>(() => tdListAccountOptions(store))

/** 按钮文案（空筛选 = 契约缺省语义「全部账户」） */
const filterLabel = computed<string>(() => tdListFilterLabel(store))

function isAccountSelected(account: string): boolean {
  return isTdListAccountSelected(store, account)
}

function isLastSelectedAccount(account: string): boolean {
  return isTdListLastSelectedAccount(store, account)
}

function toggleAccount(account: string): void {
  clearSelection()
  toggleTdListAccount(store, account)
}

function selectAll(): void {
  clearSelection()
  void store.selectAllAccounts()
}

/**
 * 方向单元格的类名（语义样式类：列宽由 useTableColumnState 的行内 width 给出，与其它列同源）。
 * 多/买 = 涨色（红）、空/卖 = 跌色（绿），与仪表盘共用 tdDirectionColorClass（#792）。
 */
function directionClass(direction: TdTradeRow['direction']): string {
  const base = 'td-trade__col td-trade__col--direction td-trade__direction'
  const tone = tdDirectionColorClass(direction)
  return tone ? `${base} ${tone}` : base
}

function handleUpdate(
  startIndex: number,
  endIndex: number,
  visibleStartIndex: number,
  visibleEndIndex: number,
): void {
  handleListUpdate(store, startIndex, endIndex, visibleStartIndex, visibleEndIndex)
}

function jumpToTop(): void {
  jumpListToTop(store, () => scroller.value?.scrollToItem(0))
}

/** 手动刷新：丢弃游标从首页重拉（与日切/data_changed 同一路径） */
function refresh(): void {
  clearSelection()
  refreshTdList(store)
}

/** 行 key = 成交业务键（`trade_id` 仅交易所内唯一，必须与账户/日期/交易所组合） */
function tradeKey(row: TdTradeRow): string {
  return tdTradeBusinessKey(row)
}

/**
 * 表格列（#793）：**日期首列**（Excel 可直接做按日透视）+ 交易所列 + 成交编号列（展示层去
 * 定长字段空格，业务键仍用原值）；「成交价 / 成交量」改名「价格 / 数量」与委托表同词。
 * 列宽接入共享列宽引擎：按「表头 + 已加载行该列内容」测宽、夹 64–640px，超 640 省略号截断 +
 * `title` 全文；拖拽 / 键盘覆盖 64–1200px 本地按用户持久化，双击手柄 / 「重置列宽」回到自适应；
 * 行首选择列是固定 24px 的工具列，不在 COLUMNS 里、不参与测宽 / 拖拽 / 列设置。
 *
 * #848：账户拆成「账户名称」+「账户 ID」两列——名称列沿用旧 key `account`（已持久化的列宽
 * 不丢）与既有口径（注册表展示名，未起名回落 id）。#1233 起 ID 列不再声明 `hiddenBelow`，
 * 任何宽度都默认渲染；表格内仍可点账户名称查看该行账户 ID（#889，`TdAccountCell`）。
 */
const COLUMNS: TdListColumn[] = [
  { key: 'date', label: '日期', className: 'td-trade__col td-trade__col--date', kind: 'date' },
  { key: 'time', label: '时间', className: 'td-trade__col td-trade__col--time', kind: 'time' },
  // 账户名称列是 `TdAccountCell` 按钮（名称 + 12px 信息图标 + 4px gap）：复合列显式 minWidth
  // （显式 minWidth 是唯一列最小宽来源，列类型不参与宽度）。
  { key: 'account', label: '账户名称', className: 'td-trade__col td-trade__col--account', kind: 'code', minWidth: 64 },
  { key: 'accountId', label: '账户 ID', className: 'td-trade__col td-trade__col--account-id', kind: 'code' },
  { key: 'instrument', label: '合约', className: 'td-trade__col td-trade__col--instrument', kind: 'code' },
  { key: 'exchange', label: '交易所', className: 'td-trade__col td-trade__col--exchange', kind: 'code' },
  { key: 'direction', label: '方向', className: 'td-trade__col td-trade__col--direction', kind: 'integer' },
  { key: 'effect', label: '开平', className: 'td-trade__col td-trade__col--effect', kind: 'integer' },
  { key: 'price', label: '价格', className: 'td-trade__col td-trade__col--price', kind: 'real' },
  { key: 'volume', label: '数量', className: 'td-trade__col td-trade__col--volume', kind: 'integer' },
  { key: 'tradeId', label: '成交编号', className: 'td-trade__col td-trade__col--trade-id', kind: 'text' },
  { key: 'orderId', label: '委托号', className: 'td-trade__col td-trade__col--order-id', kind: 'integer' },
  { key: 'strategy', label: '策略ID', className: 'td-trade__col td-trade__col--strategy', kind: 'code' },
]

// ===== 列状态（机制 #854，本表 #858 接入：顺序 / 显隐 / 宽度 / 版本号收敛成一个对象，一次读写、一处版本号）=====

/**
 * 列状态页面标识（页面 + tab）：持久化分条的第一级，五个列定制 tab 与数据查询页互不串台。
 */
const COLUMN_STATE_PAGE_ID = 'trading-data:trades'

/**
 * 行排序（#1370）：13 个数据列全部可排，行首选择列是工具列（不在 COLUMNS 里、无排序入口）。
 * 游标分页表走服务端 `sort`/`dir`：排序状态 / 三态 / 本机按用户持久化 / aria-sort 复用
 * `useTableRowSort`（`serverSorted: true` → `sortedRows` 原样返回 store 行，不做本地重排）；
 * 列 key → 服务端白名单字段的映射见 {@link SORT_FIELDS}；只改行序，不改列顺序 / 显隐 / 列宽。
 */
const rowSort: TableRowSortController<TdTradeRow> = useTableRowSort<TdTradeRow>({
  pageId: COLUMN_STATE_PAGE_ID,
  sortableKeys: COLUMNS.map(column => column.key),
  rows: () => store.rows,
  serverSorted: true,
})

/** 列 key → 服务端 `sort` 白名单字段（#1370 拍板；账户名称 / 账户 ID 都映射 account_id） */
const SORT_FIELDS: Record<string, string> = {
  date: 'date',
  time: 'time',
  account: 'account_id',
  accountId: 'account_id',
  instrument: 'instrument_id',
  exchange: 'exchange_id',
  direction: 'direction',
  effect: 'position_effect',
  price: 'price',
  volume: 'volume',
  tradeId: 'trade_id',
  orderId: 'order_id',
  strategy: 'strategy_id',
}

/** 当前生效排序 → 请求 query 注入（共享 `serverRowSortQuery`：无排序 / 未知列返回空对象） */
const sortQuery = () => serverRowSortQuery(rowSort.sort.value, SORT_FIELDS)

/**
 * 列状态对象：面板的勾选 / 上移下移 / 恢复默认 / 重置列宽全部走它（本 tab 不存第二份列状态）。
 * `hiddenBelow: 'md'` 的通用窄屏渲染规则仍由状态对象按 `useBreakpoint` 的 md 档计算
 * （#1233 起交易数据页五表不再声明它）；隐藏只影响渲染，导出恒为全列。
 */
const columnState = useTableColumnState<TdListColumn, TdTradeRow>({
  pageId: COLUMN_STATE_PAGE_ID,
  columns: COLUMNS,
  // #859：本地优先 + 顺序 / 显隐跨设备（列宽只留本设备；无用户时退化为纯本地）
  adapter: createSyncedTableColumnStateAdapter(),
  // 列宽按**完整已加载行**（不是可见行子集）测量；cellText 复用导出映射（与模板逐字一致），
  // 闭包在运行时求值，避开 EXPORT_CELLS 的声明位置
  loadedRows: () => store.rows,
  cellText: (row, column) => EXPORT_CELLS[column.key]?.(row) ?? '',
  // 单元格字体与 .td-trade（--body-sm-font-size 12px）一致；表头 11px / 500 同引擎默认
  cellFont: TRADING_COLUMN_CELL_FONT,
})

const {
  orderedColumns, visibleColumns, visibleKeys, narrowHiddenKeys,
  columnWidthOf, columnStyleOf, cellStyle,
  isColumnResizing, hasWidthOverrides,
  startColumnResize, nudgeColumnWidth, resetColumnWidth, resetColumnWidths, disposeColumnWidths,
  moveColumnUp, moveColumnDown, toggleColumnVisible,
} = columnState

// 对话框开合 +「恢复默认」的 toast 撤销：五张表共用同一份胶水（#858），本 tab 不另写一份
const { columnSettingsOpen, restoreColumnDefaults } = useTdColumnSettings(columnState)

// #889：账户名称单元格的「详情」入口目标（状态按 tab 隔离，弹窗挂在虚拟滚动行外）
const accountDetail = ref<TdAccountDetailTarget | null>(null)

// ===== 行选择（#740：唯一实现在 tableExport.useRowSelection，本 tab 只给行源与业务键）=====

const {
  selectedKeys, selectedRows, allSelected, someSelected,
  toggleRowSelection, toggleSelectAll, clearSelection,
} = useRowSelection<TdTradeRow>(() => store.rows, row => tradeKey(row))

// ===== 导出 CSV（#740：通用 composable + 纯函数，六个 tab 共用唯一实现）=====

/**
 * 导出单元格取值：与行模板**同一组展示纯函数**（价格按行内 `price_decimals`，不自行推断
 * 小数位；账户名走 `tdAccounts.displayName`，改名即时生效；账户 ID 列取行内原值供复制）。
 */
const EXPORT_CELLS: Record<string, (row: TdTradeRow) => string> = {
  date: row => formatTdDate(row.date),
  time: row => formatTdTime(row.time),
  account: row => tdAccounts.displayName(row.account_id),
  accountId: row => row.account_id,
  instrument: row => row.instrument_id,
  exchange: row => row.exchange_id,
  direction: row => tdDirectionText(row.direction),
  effect: row => tdPositionEffectText(row.position_effect),
  price: row => formatTdPrice(row.price, row.price_decimals),
  volume: row => String(row.volume),
  tradeId: row => tdTradeIdText(row.trade_id),
  orderId: row => String(row.order_id),
  strategy: row => row.strategy_id,
}

/**
 * 数据单元格 `title`：五表共用 `tdListTab.createTdCellTitle`（展示文本复用 `EXPORT_CELLS`、按
 * 当前列宽与交易表 12px 单元格字体判定截断）；仅截断时给全文，未截断不给 title（不压掉行级
 * title）。账户名称列是 `TdAccountCell`（自带含全名的 title），不调用本函数。
 */
const tradeCellTitle = createTdCellTitle(COLUMNS, EXPORT_CELLS, columnWidthOf)

/** 合约列 `title`：截断时仍附交易所（保留既有悬停信息 `合约 · 交易所`），未截断不给 title */
function instrumentTitle(row: TdTradeRow): string | undefined {
  return tradeCellTitle(row, 'instrument') === undefined
    ? undefined
    : `${row.instrument_id} · ${row.exchange_id}`
}

/**
 * CSV 列 = **当前生效顺序的全部列**（含被隐藏的列；标签直接取列数组，不写第二份中文表头）。
 *
 * 导出**恒为全列**：显隐只影响渲染（否则同一份数据在不同设置/设备上导出的列不同，比看不到
 * 更糟）；顺序跟随用户在列设置里调出来的生效顺序。
 */
const EXPORT_COLUMNS = computed<readonly ExportColumn<TdTradeRow>[]>(() => (
  exportColumnsFromTable(orderedColumns.value, EXPORT_CELLS)
))

// 挂载期硬校验（#740 守卫不变）：列数组里只要有一列忘了决定怎么导出，挂载即抛错让测试红，
// 而不是等到用户点「导出 CSV」才失败。computed 是惰性的，因此这里显式求值一次。
void EXPORT_COLUMNS.value

/**
 * 导出数据源：**当前筛选条件（交易日 + 账户筛选）下的全部行**——按游标翻完全部分页
 * （`limit=1000`，契约允许的最大值），不是只导屏幕上已加载的窗口。
 */
function collectTradesForExport(ctx: ExportRunContext): Promise<readonly TdTradeRow[]> {
  return collectPagedRows(async (query) => {
    const response = await tdApi.getTrades({
      ...query,
      date: props.date,
      accounts: store.allAccountsSelected ? undefined : store.effectiveAccounts,
    })
    if (response.available === false) {
      // 降级不得当成空结果导出：抛可读原因，由 composable 统一提示「导出失败：…」
      throw new Error(degradedReasonText(response.reason))
    }
    return response
  }, ctx)
}

const {
  exporting, collectedRows, errorText, resultText, canExport,
  startExport, cancelExport, copyRows,
} = useTableExport<TdTradeRow>({
  tabLabel: '成交',
  tradingDay: () => props.date,
  columns: () => EXPORT_COLUMNS.value,
  collect: collectTradesForExport,
})

onMounted(() => {
  // 挂载即按当前作用域拉首屏（页面在 ready 后才挂载本组件，props 已就位）
  void store.init()
})

onBeforeUnmount(() => {
  // 拉宽到一半离开页面：解除 window 监听（与 DataView 同一处理）
  disposeColumnWidths()
})

onUnmounted(() => {
  // 离开页面即停定时器：批量刷新与降级重试都不应在无视图时空转
  store.dispose()
})

/**
 * 交易日 / 历史账户集变化 = 新查询作用域（#737）：丢游标从首页重拉。
 * 请求代次守卫在 store 内（旧响应不会覆盖新作用域）。
 */
watch(
  () => [props.date, props.accountOptions] as const,
  ([date, accounts]) => {
    clearSelection()
    void store.setScope({ date, accounts }, { reload: true })
  },
)

/**
 * 排序切换（升序 / 降序 / 取消）= 新的服务端查询作用域（#1370）：清已选行、虚拟列表回顶、
 * 丢游标清旧行从首页重查（新请求不带 cursor、带新 sort/dir；取消时请求不带 sort/dir）。
 * 共享 `watchRowSortChange`（非 immediate）：首次进入带持久化排序的首页请求由 onMounted 的
 * store.init() 自动携带当前排序。
 */
watchRowSortChange(rowSort, () => {
  clearSelection()
  scroller.value?.scrollToItem(0)
  void store.resetAndReload()
})

// 筛选面板在无账户时没有内容可展示，自动收起（避免留一个空浮层）
watch(filterAccountOptions, options => {
  if (options.length === 0) filterOpen.value = false
})
</script>

<template>
  <div class="td-trades" :class="{ 'td-trades--resizing': isColumnResizing }">
    <div class="td-trades__toolbar">
      <!-- #793：交易日 / 行数文字行已移除（交易日由页面顶部选择器兼作显示） -->
      <div class="td-trades__toolbar-left">
        <span v-if="store.loading" class="td-trades__loading">加载中...</span>
      </div>
      <div class="td-trades__toolbar-right">
        <TdExportToolbar
          :exporting="exporting"
          :exported-rows="collectedRows"
          :error-text="errorText"
          :result-text="resultText"
          :selected-count="selectedRows.length"
          :export-disabled="!canExport"
          :show-column-settings="true"
          @export="startExport"
          @cancel="cancelExport"
          @copy-selected="copyRows(selectedRows)"
          @open-column-settings="columnSettingsOpen = true"
        />
        <div class="td-trades__filter">
          <button
            class="ds-btn ds-btn--secondary ds-btn--sm"
            type="button"
            :aria-expanded="filterOpen"
            aria-controls="td-trade-account-filter"
            @click="filterOpen = !filterOpen"
          >{{ filterLabel }}</button>
          <div v-if="filterOpen" id="td-trade-account-filter" class="td-trades__filter-panel">
            <div class="td-trades__filter-head">
              <span class="td-trades__filter-title">账户筛选</span>
              <button
                v-if="!store.allAccountsSelected"
                class="ds-btn ds-btn--tertiary ds-btn--sm"
                type="button"
                @click="selectAll"
              >全选</button>
            </div>
            <p v-if="filterAccountOptions.length === 0" class="td-trades__filter-empty">暂无历史账户</p>
            <div v-else data-test="td-trade-account-filter" class="td-trades__filter-list">
              <label v-for="account in filterAccountOptions" :key="account" class="ds-check">
                <input
                  type="checkbox"
                  :checked="isAccountSelected(account)"
                  :disabled="isLastSelectedAccount(account)"
                  :aria-label="isDeletedAccount(account)
                    ? `筛选账户 ${accountLabel(account)}（已删除）`
                    : `筛选账户 ${accountLabel(account)}`"
                  :title="isLastSelectedAccount(account)
                    ? `至少保留一个账户；要显示全部请用「全选」（账户 ID ${account}）`
                    : account"
                  @change="toggleAccount(account)"
                >
                <span class="ds-check__box"></span>
                <span
                  class="td-trades__filter-label"
                  :class="{ 'td-trades__filter-label--deleted': isDeletedAccount(account) }"
                >{{ accountLabel(account) }}<span
                  v-if="isDeletedAccount(account)"
                  class="ds-tag td-trades__deleted-badge"
                  data-test="td-account-deleted-badge"
                >已删除</span></span>
              </label>
            </div>
          </div>
        </div>
        <button
          class="ds-btn ds-btn--secondary ds-btn--sm"
          type="button"
          :disabled="store.loading"
          @click="refresh"
        >刷新</button>
      </div>
    </div>

    <!-- 降级提示条（契约 webui-ws §5 第 13 条：统一提示 + 自动退避重试，不用 0 冒充数据） -->
    <div
      v-if="!store.available"
      class="td-trades__degraded"
      role="status"
      data-test="td-degraded-banner"
    >
      <Icon name="Tips" :size="14" />
      <span>{{ store.degradedText }}</span>
    </div>

    <!-- 行情库不可用的**轻提示**（契约 rest §2.9.8）：只降精度、不降列表可用性 -->
    <div
      v-if="store.marketHintText"
      class="td-trades__market-hint"
      role="status"
      data-test="td-market-hint"
    >
      <Icon name="Tips" :size="14" />
      <span>{{ store.marketHintText }}</span>
    </div>

    <div v-if="store.error" class="td-trades__error" role="alert">{{ store.error }}</div>

    <!-- #793 横向滚动：表头与数据行同属一个滚动上下文（列宽显式 px，总宽超出视口即可横滚）；
         机制 #854、本表 #858 接入后，列宽与列顺序都来自 columnState 的 cellStyle / columnStyleOf，
         表头与数据行同源；列宽按表头 + 已加载行内容测宽、夹 64–640，超 640 省略 + title 全文，
         覆盖 64–1200 本地按用户持久化，双击手柄 / 重置回自适应；行首选择列固定 24px 不参与 -->
    <div class="td-trades__table">
      <div
        class="td-trades__scroll"
        data-test="td-trades-grid-scroll"
        :class="{ 'td-trades__scroll--compact': (store.loading && store.rows.length === 0) || store.isEmpty }"
      >
        <div class="td-trades__grid" role="table">
          <div class="td-trades__header" data-test="td-trades-header" role="row">
            <!-- 行首选择列：固定 24px 的工具列，不在 COLUMNS 里，不参与测宽 / 拖拽 / 列设置；
                 工具列不可排（无排序入口、无 aria-sort） -->
            <span class="td-trade__col td-trade__col--select" role="columnheader">
              <label class="ds-check ds-check--dense td-trade__select">
                <input
                  type="checkbox"
                  :checked="allSelected"
                  :indeterminate.prop="someSelected"
                  :disabled="store.rows.length === 0"
                  aria-label="全选已加载的成交行"
                  data-test="td-trades-select-all"
                  @change="toggleSelectAll"
                >
                <span class="ds-check__box"></span>
              </label>
            </span>
            <!-- 表头只渲染**当前生效可见**的列（机制 #854 / 本表 #858 接入：显隐由列状态对象裁决，不再用 @media
                 类）；列顺序来自 state.order，行内 flex order 与数据行同一份 cellStyle 派生。
                 排序（#1370）：排序按钮与列宽手柄是同级（手柄绝对定位在右边界）；aria-sort
                 由列头承载 -->
            <span
              v-for="column in visibleColumns"
              :key="column.key"
              class="td-trade__col td-trade__col--head"
              :class="column.className"
              :style="columnStyleOf(column)"
              :title="column.label"
              role="columnheader"
              :aria-sort="rowSort.ariaSortOf(column.key)"
            ><SortableColumnHeader
              :label="column.label"
              :direction="rowSort.directionOf(column.key)"
              :test-id="`td-trades-sort-${column.key}`"
              @sort="rowSort.toggleSort(column.key)"
            /><ColumnResizeHandle
              :label="column.label"
              :width="columnWidthOf(column)"
              :min="COLUMN_WIDTH_OVERRIDE_MIN"
              :max="COLUMN_WIDTH_OVERRIDE_MAX"
              :test-id="`td-trades-resize-${column.key}`"
              @start="startColumnResize($event, column)"
              @nudge="nudgeColumnWidth($event, column)"
              @reset="resetColumnWidth(column)"
            /></span>
          </div>

          <div v-if="store.rows.length > 0" class="td-trades__body" role="rowgroup">
            <RecycleScroller
              ref="scroller"
              class="td-trades__scroller"
              :items="store.rows"
              :item-size="ROW_HEIGHT"
              :key-field="tradeKey"
              emit-update
              @update="handleUpdate"
            >
              <template #default="{ item }">
                <div class="td-trade" :data-trade-id="item.trade_id" role="row">
                  <span class="td-trade__col td-trade__col--select" role="cell">
                    <label class="ds-check ds-check--dense td-trade__select">
                      <input
                        type="checkbox"
                        :checked="selectedKeys.has(tradeKey(item))"
                        :aria-label="`选择成交 ${tradeKey(item)}`"
                        data-test="td-trade-select"
                        @change="toggleRowSelection(item)"
                      >
                      <span class="ds-check__box"></span>
                    </label>
                  </span>
                  <span class="td-trade__col td-trade__col--date" role="cell" :style="cellStyle('date')" :title="tradeCellTitle(item, 'date')">{{ formatTdDate(item.date) }}</span>
                  <span class="td-trade__col td-trade__col--time" role="cell" :style="cellStyle('time')" :title="tradeCellTitle(item, 'time')">{{ formatTdTime(item.time) }}</span>
                  <!-- 账户名称列：TdAccountCell 根是原生 button，cell 语义用 display: contents 容器包一层 -->
                  <span class="td-trade__cell-role" role="cell">
                    <TdAccountCell
                      class="td-trade__col td-trade__col--account"
                      :style="cellStyle('account')"
                      :name="tdAccounts.displayName(item.account_id)"
                      :account-id="item.account_id"
                      @open="accountDetail = $event"
                    />
                  </span>
                  <span class="td-trade__col td-trade__col--account-id" role="cell" :style="cellStyle('accountId')" :title="tradeCellTitle(item, 'accountId')">{{ item.account_id }}</span>
                  <span class="td-trade__col td-trade__col--instrument" role="cell" :style="cellStyle('instrument')" :title="instrumentTitle(item)">{{ item.instrument_id }}</span>
                  <span class="td-trade__col td-trade__col--exchange" role="cell" :style="cellStyle('exchange')" :title="tradeCellTitle(item, 'exchange')">{{ item.exchange_id }}</span>
                  <span :class="directionClass(item.direction)" role="cell" :style="cellStyle('direction')" :title="tradeCellTitle(item, 'direction')">{{ tdDirectionText(item.direction) }}</span>
                  <span class="td-trade__col td-trade__col--effect" role="cell" :style="cellStyle('effect')" :title="tradeCellTitle(item, 'effect')">{{ tdPositionEffectText(item.position_effect) }}</span>
                  <span class="td-trade__col td-trade__col--price" role="cell" :style="cellStyle('price')" :title="tradeCellTitle(item, 'price')">{{ formatTdPrice(item.price, item.price_decimals) }}</span>
                  <span class="td-trade__col td-trade__col--volume" role="cell" :style="cellStyle('volume')" :title="tradeCellTitle(item, 'volume')">{{ item.volume }}</span>
                  <span class="td-trade__col td-trade__col--trade-id" role="cell" :style="cellStyle('tradeId')" :title="tradeCellTitle(item, 'tradeId')">{{ tdTradeIdText(item.trade_id) }}</span>
                  <span class="td-trade__col td-trade__col--order-id" role="cell" :style="cellStyle('orderId')" :title="tradeCellTitle(item, 'orderId')">{{ item.order_id }}</span>
                  <span class="td-trade__col td-trade__col--strategy" role="cell" :style="cellStyle('strategy')" :title="tradeCellTitle(item, 'strategy')">{{ item.strategy_id }}</span>
                </div>
              </template>
            </RecycleScroller>
          </div>
        </div>
      </div>

      <!-- 空态 / 加载态在横滚容器之外：文案按视口居中，不被超宽列带出视野（同 DataView） -->
      <div v-if="store.loading && store.rows.length === 0" class="td-trades__empty">
        <p class="ds-empty__desc">加载中...</p>
      </div>
      <div v-else-if="store.isEmpty" class="td-trades__empty" data-test="td-trades-empty">
        <div class="ds-empty__icon"><Icon name="Bar-list" :size="20" /></div>
        <p class="ds-empty__title">
          {{ store.accountOptions.length === 0 ? '暂无历史账户' : '该交易日暂无成交' }}
        </p>
        <p class="ds-empty__desc">
          {{ store.accountOptions.length === 0
            ? '交易库中没有该交易日的账户记录'
            : '该交易日还没有成交记录' }}
        </p>
      </div>
    </div>

    <!-- 「N 条新数据」气泡（ADR 0043 决策 7）：不在顶部时新行只计数，点击回顶部 -->
    <button
      v-if="store.newCount > 0"
      class="td-trades__bubble"
      type="button"
      data-test="td-new-rows-bubble"
      @click="jumpToTop"
    >{{ store.newCount }} 条新数据</button>

    <!-- 列设置（机制 #854、本表 #858 接入）：面板行 = 复选框 + 列名 + 上移/下移；状态全部在 columnState，
         本组件只转发事件（呈现与状态分离，其余三张表 #858 复用同一个面板组件） -->
    <TdColumnSettingsDialog
      :open="columnSettingsOpen"
      :columns="orderedColumns"
      :visible-keys="visibleKeys"
      :narrow-hidden-keys="narrowHiddenKeys"
      :has-width-overrides="hasWidthOverrides"
      @close="columnSettingsOpen = false"
      @toggle-visible="toggleColumnVisible"
      @move-up="moveColumnUp"
      @move-down="moveColumnDown"
      @reset-widths="resetColumnWidths"
      @restore-defaults="restoreColumnDefaults"
    />

    <!-- 账户详情（#889）：账户名称单元格的表格内查看路径（#1233 起窄屏也直接渲染 ID 列） -->
    <TdAccountDetailDialog :target="accountDetail" @close="accountDetail = null" />
  </div>
</template>

<style scoped>
.td-trades {
  position: relative;
  display: flex;
  flex-direction: column;
  min-height: 0;
  height: 100%;
  gap: var(--spacer-8);
}

.td-trades__toolbar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  flex-wrap: wrap;
}

.td-trades__toolbar-left,
.td-trades__toolbar-right {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
}

.td-trades__loading {
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}

.td-trades__filter {
  position: relative;
}

.td-trades__filter-panel {
  position: absolute;
  top: calc(100% + var(--spacer-4));
  right: 0;
  z-index: 20;
  min-width: 200px;
  max-height: 280px;
  overflow-y: auto;
  padding: var(--spacer-8);
  background: var(--bg-base-default);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
  box-shadow: var(--shadow-lg);
}

.td-trades__filter-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  margin-bottom: var(--spacer-4);
}

.td-trades__filter-title {
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}

.td-trades__filter-list {
  display: flex;
  flex-direction: column;
}

.td-trades__filter-label {
  font-size: var(--body-sm-font-size);
  color: var(--text-default);
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

/* 已删除账户（#737）：标灰但仍可勾选查询（历史数据必须可回看）。 */
.td-trades__filter-label--deleted {
  color: var(--text-tertiary);
}

.td-trades__deleted-badge {
  margin-left: var(--spacer-4);
  padding: 0 var(--spacer-4);
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}

.td-trades__filter-empty {
  margin: 0;
  padding: var(--spacer-8) 0;
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

.td-trades__degraded {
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

/* 行情库不可用的轻提示：中性色（不是告警），理由同 OrdersTab。 */
.td-trades__market-hint {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
  background: var(--bg-base-secondary);
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
}

.td-trades__error {
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--status-error-default);
  border-radius: var(--radius-8);
  background: var(--status-error-surface-l1);
  color: var(--status-error-default);
  font-size: var(--body-sm-font-size);
}

.td-trades__table {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
  overflow: hidden;
}

/* #793 横向滚动容器：x 轴滚动归本容器，y 轴仍归内部 RecycleScroller（不再出现第二条滚动条）。
   内容宽度由 .td-trades__grid 的 max-content 决定（列宽是显式 px）；窄内容用 min-width: 100%
   撑满容器，不出现无意义的横滚条。 */
.td-trades__scroll {
  flex: 1;
  min-height: 0;
  overflow-x: auto;
  overflow-y: hidden;
}

/* 空态 / 加载态时只占表头高度，状态文案在容器外按视口居中 */
.td-trades__scroll--compact {
  flex: 0 0 auto;
}

.td-trades__grid {
  display: flex;
  flex-direction: column;
  width: max-content;
  min-width: 100%;
  height: 100%;
}

/* 拖拽进行中：禁掉文本选择（手柄可能被甩出表头），光标保持 col-resize */
.td-trades--resizing {
  cursor: col-resize;
  user-select: none;
}

.td-trades__header,
.td-trade {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: 0 var(--spacer-12);
  white-space: nowrap;
}

.td-trades__header {
  height: 32px;
  flex-shrink: 0;
  border-bottom: 1px solid var(--border-neutral-l1);
  background: var(--bg-base-secondary);
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
  font-weight: var(--font-weight-medium);
}

.td-trades__body {
  flex: 1;
  min-height: 0;
  overflow: hidden;
}

.td-trades__scroller {
  height: 100%;
}

.td-trade {
  height: 36px;
  font-size: var(--body-sm-font-size);
  color: var(--text-default);
  font-variant-numeric: tabular-nums;
}

.td-trade:hover {
  background: var(--bg-overlay-l1);
}

/* 数据单元格（行首选择列除外）：宽度与 flex order 由列状态对象的行内 style 给出
   （表头 / 数据行同源），不参与 flex 分配 */
.td-trade__col {
  flex: 0 0 auto;
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
}

/* 行首选择列：固定 24px 的工具列——不在 COLUMNS 里，不参与列宽测宽 / 拖拽 / 列设置
   （表头与数据行同一类，保证列对齐） */
.td-trade__col--select { flex: 0 0 24px; display: flex; align-items: center; }
.td-trade__select { min-height: 0; }

/* 表头单元格：共享列宽手柄（ColumnResizeHandle）的定位锚点 */
.td-trade__col--head {
  position: relative;
  padding-right: var(--spacer-6);
}

/* 账户名称单元格的 role=cell 容器（#1370）：TdAccountCell 根是原生 button，cell 语义需要
   独立容器；display: contents 让容器不生成盒子，行仍是同一套 flex 布局与宽度来源。 */
.td-trade__cell-role { display: contents; }

.td-trade__col--time { color: var(--text-secondary); }
.td-trade__col--price { text-align: right; }
.td-trade__col--volume { text-align: right; }
.td-trade__col--order-id { color: var(--text-secondary); }
.td-trade__col--trade-id { color: var(--text-secondary); }
.td-trade__col--strategy { color: var(--text-secondary); }

.td-trades__empty {
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  flex: 1;
  min-height: 0;
  gap: var(--spacer-4);
  text-align: center;
  color: var(--text-tertiary);
}

.td-trades__bubble {
  position: absolute;
  left: 50%;
  bottom: var(--spacer-16);
  transform: translateX(-50%);
  z-index: 10;
  padding: var(--spacer-6) var(--spacer-16);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-full);
  background: var(--bg-base-default);
  color: var(--text-brand);
  font-size: var(--body-sm-font-size);
  cursor: pointer;
  box-shadow: var(--shadow-sm);
}

/* #1375：hover 仅细指针设备生效，防触摸粘滞 */
@media (hover: hover) {
  .td-trades__bubble:hover {
    background: var(--bg-overlay-l1);
  }
}

/* #1375：触屏 44px 命中区（桌面几何不变） */
@media (pointer: coarse) {
  .td-trades__bubble {
    min-height: var(--spacer-40);
  }
}
</style>
