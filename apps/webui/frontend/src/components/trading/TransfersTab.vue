<script setup lang="ts">
/**
 * 转账流水 tab（#935；契约 rest §2.9.20 / ADR 0088 决策 2/6）。
 *
 * ## 数据来源（纯 REST 直查）
 *
 * 按页面顶部选中的交易日 + 账户筛选直查 `GET /api/td/transfers`：本组件**不实例化任何实时
 * store、不注册/不消费任何 WS handler、不自动轮询**（与委托/成交/持仓/资金/结算单同一
 * REST-only 策略，ADR 0079 决策 4）。历史实例的行类型没有 `seq` / `sort_key`，顺序由服务端
 * 全序保证、按游标翻页——因此使用组件局部的 `createTdTransfersListStore`（REST-only 游标
 * store，文件头说明为什么不用 `createTdListStore`）。
 *
 * ## 状态互斥
 *
 * 首屏加载中 / 空态（成功且无行）/ 请求失败（`role="alert"` + 自动退避重试 + 手动刷新）/
 * 降级（`available:false` + 统一降级条 + 自动退避重试）各自独立，互不冒充：降级与失败都
 * 不得显示成空态或伪造空表。
 *
 * ## 不重复显示交易日列
 *
 * 交易日由页面顶部选择器表达；本表列**不含** `date` / 日期列（与 TradesTab 的历史口径差异）。
 *
 * ## 列与导出安全
 *
 * 列 = 公共流水字段 + 常见 CTP 明细（`ext` 一律经 `tdTransferSerialExtText` 安全取值，缺失/
 * 空白/非有限数 → `—`，0 不显示成占位）。导出列是**显式白名单**（`EXPORT_CELLS`），不整包
 * 导出 `ext`；界面与导出绝不含任何密码字段。
 */
import { computed, onBeforeUnmount, onMounted, onUnmounted, reactive, ref, watch } from 'vue'
import { RecycleScroller } from 'vue-virtual-scroller'
import type { RecycleScrollerExposed } from 'vue-virtual-scroller'
import 'vue-virtual-scroller/dist/vue-virtual-scroller.css'
import Icon from '@/components/shared/Icon.vue'
import TdColumnSettingsDialog from '@/components/trading/TdColumnSettingsDialog.vue'
import TdExportToolbar from '@/components/trading/TdExportToolbar.vue'
import TdAccountCell from '@/components/trading/TdAccountCell.vue'
import TdAccountDetailDialog, { type TdAccountDetailTarget } from '@/components/trading/TdAccountDetailDialog.vue'
import ColumnResizeHandle from '@/components/shared/ColumnResizeHandle.vue'
import SortableColumnHeader from '@/components/shared/SortableColumnHeader.vue'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { createTdTransfersListStore } from '@/composables/tdTransfersListStore'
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
import { formatTdMoney } from '@/composables/tdFundView'
import { formatTdTime } from '@/composables/tdOrderView'
import {
  tdTransferDirectionText,
  tdTransferSerialExtText,
  tdTransferSerialRowKey,
  tdTransferStatusText,
} from '@/composables/tdTransferSerialView'
import {
  createTdCellTitle,
  handleListUpdate,
  isTdListAccountSelected,
  isTdListLastSelectedAccount,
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
import type { TdTransferSerialRow } from '@/types/api'

/** 页面下发的查询作用域与展示元信息（与委托/成交/持仓/资金/结算单 tab 同形） */
const props = defineProps<{
  date: string
  accountOptions: string[]
  accountMeta: TdHistoryAccountEntry[]
  /** 页面下发的「当前交易日」（历史直查列表不使用；声明为可选避免落到根元素属性） */
  today?: string | null
}>()

/**
 * 历史列表实例：**组件局部**（REST-only 游标 store，不注册 Pinia 单例、不消费 WS）。
 * `scope` 注入交易日与账户选项全集；作用域变化由下方 watch 调 `setScope` 重拉首页。
 */
const scope = ref<TdListScope>({ date: props.date, accounts: props.accountOptions })
const store = reactive(createTdTransfersListStore({
  // 排序（#1370）：闭包在请求时读取当前 rowSort（setup 完成后才首次 fetch）；取消排序时
  // sortQuery() 为空对象，请求形状回默认序（不带 sort/dir）
  fetch: (query: TdListQuery) =>
    tdApi.getTransfers({ ...query, ...sortQuery() }) as Promise<TdListResponse<TdTransferSerialRow>>,
  scope,
}))

/** 虚拟滚动实例：排序切换时回到顶部（#1370） */
const scroller = ref<RecycleScrollerExposed<TdTransferSerialRow> | null>(null)

/**
 * 账户展示名解析（ADR 0056 决策 9 / 契约 td-config §8）：模板里按 `account_id` 现查
 * `tdAccounts.displayName`（`account_name` 空则回落 id），**不在行数据里缓存名字副本**。
 * 过滤参数始终是 `account_id`。
 */
const tdAccounts = useTdAccountsStore()

/** 历史账户元信息索引（已删除账户的标灰/徽标与筛选面板展示名回落用） */
const accountMetaById = computed<Map<string, TdHistoryAccountEntry>>(
  () => new Map(props.accountMeta.map(entry => [entry.account_id, entry])),
)

/** 账户是否已删除（不在账户注册表 = 已删除；历史行仍可查询） */
function isDeletedAccount(account: string): boolean {
  return accountMetaById.value.get(account)?.deleted === true
}

/**
 * 筛选面板里的账户展示名（与 TradesTab 同一历史口径）：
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

function handleUpdate(
  startIndex: number,
  endIndex: number,
  visibleStartIndex: number,
  visibleEndIndex: number,
): void {
  handleListUpdate(store, startIndex, endIndex, visibleStartIndex, visibleEndIndex)
}

/** 手动刷新：丢弃游标从首页重拉（与切交易日/切账户筛选同一路径） */
function refresh(): void {
  clearSelection()
  refreshTdList(store)
}

/** 行 key = 转账流水展示 key（与弹窗当日流水共用 `tdTransferSerialRowKey`） */
function transferKey(row: TdTransferSerialRow): string {
  return tdTransferSerialRowKey(row)
}

/**
 * 表格列（#935）：**不含交易日列**（交易日由页面顶部选择器表达）。公共字段 + 常见 CTP 明细；
 * `ext` 各列一律经 `tdTransferSerialExtText` 安全取值。账户拆成「账户名称」+「账户 ID」两列，
 * #1233 起 ID 列不再声明 `hiddenBelow`，任何宽度都默认渲染（与其余四表同一口径）。
 */
const COLUMNS: TdListColumn[] = [
  { key: 'time', label: '时间', className: 'td-transfer__col td-transfer__col--time', kind: 'time' },
  // 账户名称列是 `TdAccountCell` 按钮（名称 + 12px 信息图标 + 4px gap）：复合列显式 minWidth
  // （显式 minWidth 是唯一列最小宽来源，列类型不参与宽度）。
  { key: 'account', label: '账户名称', className: 'td-transfer__col td-transfer__col--account', kind: 'code', minWidth: 64 },
  { key: 'accountId', label: '账户 ID', className: 'td-transfer__col td-transfer__col--account-id', kind: 'code' },
  { key: 'direction', label: '方向', className: 'td-transfer__col td-transfer__col--direction', kind: 'integer' },
  { key: 'amount', label: '金额', className: 'td-transfer__col td-transfer__col--amount', kind: 'real' },
  { key: 'status', label: '状态', className: 'td-transfer__col td-transfer__col--status', kind: 'integer' },
  { key: 'bankAccount', label: '银行账号', className: 'td-transfer__col td-transfer__col--bank-account', kind: 'code' },
  { key: 'plateSerial', label: '平台流水号', className: 'td-transfer__col td-transfer__col--plate-serial', kind: 'integer' },
  { key: 'bankSerial', label: '银行流水号', className: 'td-transfer__col td-transfer__col--bank-serial', kind: 'text' },
  { key: 'futureSerial', label: '期货流水号', className: 'td-transfer__col td-transfer__col--future-serial', kind: 'integer' },
  { key: 'errorMsg', label: '错误信息', className: 'td-transfer__col td-transfer__col--error-msg', kind: 'text' },
  { key: 'tradeCode', label: '交易码', className: 'td-transfer__col td-transfer__col--trade-code', kind: 'code' },
  { key: 'currency', label: '币种', className: 'td-transfer__col td-transfer__col--currency', kind: 'code' },
]

/**
 * 单元格展示文本（界面 / 导出 / 列宽测宽 / 截断 `title` 共用**同一份**映射）：与行模板同一组
 * 展示纯函数；`ext` 只取白名单里的常见明细键（不整包导出 `ext`，界面与导出绝不含任何密码字段）。
 */
const EXPORT_CELLS: Record<string, (row: TdTransferSerialRow) => string> = {
  time: row => formatTdTime(row.time),
  account: row => tdAccounts.displayName(row.account_id),
  accountId: row => row.account_id,
  direction: row => tdTransferDirectionText(row.direction),
  amount: row => formatTdMoney(row.amount),
  status: row => tdTransferStatusText(row.status),
  bankAccount: row => tdTransferSerialExtText(row, 'bank_account'),
  plateSerial: row => tdTransferSerialExtText(row, 'plate_serial'),
  bankSerial: row => tdTransferSerialExtText(row, 'bank_serial'),
  futureSerial: row => tdTransferSerialExtText(row, 'future_serial'),
  errorMsg: row => tdTransferSerialExtText(row, 'error_msg'),
  tradeCode: row => tdTransferSerialExtText(row, 'trade_code'),
  currency: row => tdTransferSerialExtText(row, 'currency_id'),
}

// ===== 列状态（顺序 / 显隐 / 宽度 / 版本号收敛成一个对象，一次读写、一处版本号）=====

/**
 * 列宽（共享列宽引擎）：
 * - 默认宽按「表头 + 已加载行该列最宽值」实测（`loadedRows` = 完整已加载行，不按可见行重算，
 *   数据 / 列变化才重算），夹 64–640px；
 * - 超 640px 的单元格省略号截断并挂 `title` 全文；
 * - 用户拖拽 / 键盘覆盖 64–1200px，只在本设备按用户持久化，覆盖不随新数据变化；
 * - 双击列边界 / 「重置列宽」回到自适应；
 * - 行首选择列固定 24px，不参与测宽 / 拖拽 / 列设置。
 */

/** 列状态页面标识（页面 + tab）：持久化分条的第一级，六个 tab 与数据查询页互不串台 */
const COLUMN_STATE_PAGE_ID = 'trading-data:transfers'

/**
 * 行排序（#1370）：13 个数据列全部可排，行首选择列是工具列（不在 COLUMNS 里、无排序入口）。
 * 游标分页表走服务端 `sort`/`dir`：排序状态 / 三态 / 本机按用户持久化 / aria-sort 复用
 * `useTableRowSort`（`serverSorted: true` → `sortedRows` 原样返回 store 行，不做本地重排）；
 * 列 key → 服务端白名单字段的映射见 {@link SORT_FIELDS}；只改行序，不改列顺序 / 显隐 / 列宽。
 */
const rowSort: TableRowSortController<TdTransferSerialRow> = useTableRowSort<TdTransferSerialRow>({
  pageId: COLUMN_STATE_PAGE_ID,
  sortableKeys: COLUMNS.map(column => column.key),
  rows: () => store.rows,
  serverSorted: true,
})

/** 列 key → 服务端 `sort` 白名单字段（#1370 拍板；账户名称 / 账户 ID 都映射 account_id，ext 明细映射 ext.<key>） */
const SORT_FIELDS: Record<string, string> = {
  time: 'time',
  account: 'account_id',
  accountId: 'account_id',
  direction: 'direction',
  amount: 'amount',
  status: 'status',
  bankAccount: 'ext.bank_account',
  plateSerial: 'ext.plate_serial',
  bankSerial: 'ext.bank_serial',
  futureSerial: 'ext.future_serial',
  errorMsg: 'ext.error_msg',
  tradeCode: 'ext.trade_code',
  currency: 'ext.currency_id',
}

/** 当前生效排序 → 请求 query 注入（共享 `serverRowSortQuery`：无排序 / 未知列返回空对象） */
const sortQuery = () => serverRowSortQuery(rowSort.sort.value, SORT_FIELDS)

const columnState = useTableColumnState<TdListColumn, TdTransferSerialRow>({
  pageId: COLUMN_STATE_PAGE_ID,
  columns: COLUMNS,
  // 本地优先 + 顺序 / 显隐跨设备（列宽只留本设备；无用户时退化为纯本地）
  adapter: createSyncedTableColumnStateAdapter(),
  // 已加载行全集（不是可见子集）：虚拟滚动不按可见行重算列宽
  loadedRows: () => store.rows,
  // 与行模板 / 导出同一份展示文本映射（EXPORT_CELLS），运行时按行求值
  cellText: (row, column) => EXPORT_CELLS[column.key]?.(row) ?? '',
  // 单元格字体与 .td-transfer（--body-sm-font-size 12px）一致；表头 11px / 500 同引擎默认
  cellFont: TRADING_COLUMN_CELL_FONT,
})

const {
  orderedColumns, visibleColumns, visibleKeys, narrowHiddenKeys,
  columnWidthOf, columnStyleOf, cellStyle,
  isColumnResizing, hasWidthOverrides,
  startColumnResize, nudgeColumnWidth, resetColumnWidth, resetColumnWidths, disposeColumnWidths,
  moveColumnUp, moveColumnDown, toggleColumnVisible,
} = columnState

/**
 * 数据单元格 `title`：五表共用 `tdListTab.createTdCellTitle`（展示文本复用 `EXPORT_CELLS`、按
 * 当前列宽与交易表 12px 单元格字体判定截断）；仅截断时给全文，未截断不给 title（不压掉行级
 * title）。账户名称列由 `TdAccountCell` 自带含全名的 title，不调用本函数。
 */
const transferCellTitle = createTdCellTitle(COLUMNS, EXPORT_CELLS, columnWidthOf)

// 对话框开合 +「恢复默认」的 toast 撤销：与其余四张表共用同一份胶水
const { columnSettingsOpen, restoreColumnDefaults } = useTdColumnSettings(columnState)

// 账户名称单元格的「详情」入口目标（状态按 tab 隔离，弹窗挂在虚拟滚动行外）
const accountDetail = ref<TdAccountDetailTarget | null>(null)

// ===== 行选择（唯一实现在 tableExport.useRowSelection，本 tab 只给行源与业务键）=====

const {
  selectedKeys, selectedRows, allSelected, someSelected,
  toggleRowSelection, toggleSelectAll, clearSelection,
} = useRowSelection<TdTransferSerialRow>(() => store.rows, row => transferKey(row))

// ===== 导出 CSV（通用 composable + 纯函数）=====

/**
 * CSV 列 = **当前生效顺序的全部列**（含被隐藏的列；标签直接取列数组，不写第二份中文表头）。
 * 导出**恒为全列**：显隐只影响渲染，顺序跟随列设置里的生效顺序。
 */
const EXPORT_COLUMNS = computed<readonly ExportColumn<TdTransferSerialRow>[]>(() => (
  exportColumnsFromTable(orderedColumns.value, EXPORT_CELLS)
))

// 挂载期硬校验：列数组里只要有一列忘了决定怎么导出，挂载即抛错让测试红。
void EXPORT_COLUMNS.value

/**
 * 导出数据源：**当前筛选条件（交易日 + 账户筛选）下的全部行**——按游标翻完全部分页
 * （`limit=1000`，契约允许的最大值），不是只导屏幕上已加载的窗口。
 */
function collectTransfersForExport(ctx: ExportRunContext): Promise<readonly TdTransferSerialRow[]> {
  return collectPagedRows(async (query) => {
    const response = await tdApi.getTransfers({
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
} = useTableExport<TdTransferSerialRow>({
  tabLabel: '转账流水',
  tradingDay: () => props.date,
  columns: () => EXPORT_COLUMNS.value,
  collect: collectTransfersForExport,
})

onMounted(() => {
  // 挂载即按当前作用域拉首屏（页面在 ready 后才挂载本组件，props 已就位）
  void store.init()
})

onBeforeUnmount(() => {
  // 拉宽到一半离开页面：解除 window 监听
  disposeColumnWidths()
})

onUnmounted(() => {
  // 离开页面即停定时器：降级/失败重试不应在无视图时空转
  store.dispose()
})

/**
 * 交易日 / 历史账户集变化 = 新查询作用域：丢游标、清旧行、从首页重拉。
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
  <div class="td-transfers" :class="{ 'td-transfers--resizing': isColumnResizing }">
    <div class="td-transfers__toolbar">
      <div class="td-transfers__toolbar-left">
        <span v-if="store.loading" class="td-transfers__loading" role="status">加载中...</span>
      </div>
      <div class="td-transfers__toolbar-right">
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
        <div class="td-transfers__filter">
          <button
            class="ds-btn ds-btn--secondary ds-btn--sm"
            type="button"
            data-test="td-transfers-filter-toggle"
            :aria-expanded="filterOpen"
            aria-controls="td-transfers-account-filter"
            @click="filterOpen = !filterOpen"
          >{{ filterLabel }}</button>
          <div v-if="filterOpen" id="td-transfers-account-filter" class="td-transfers__filter-panel">
            <div class="td-transfers__filter-head">
              <span class="td-transfers__filter-title">账户筛选</span>
              <button
                v-if="!store.allAccountsSelected"
                class="ds-btn ds-btn--tertiary ds-btn--sm"
                type="button"
                @click="selectAll"
              >全选</button>
            </div>
            <p v-if="filterAccountOptions.length === 0" class="td-transfers__filter-empty">暂无历史账户</p>
            <div v-else data-test="td-transfers-account-filter" class="td-transfers__filter-list">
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
                  class="td-transfers__filter-label"
                  :class="{ 'td-transfers__filter-label--deleted': isDeletedAccount(account) }"
                >{{ accountLabel(account) }}<span
                  v-if="isDeletedAccount(account)"
                  class="ds-tag td-transfers__deleted-badge"
                  data-test="td-account-deleted-badge"
                >已删除</span></span>
              </label>
            </div>
          </div>
        </div>
        <button
          class="ds-btn ds-btn--secondary ds-btn--sm"
          type="button"
          data-test="td-transfers-refresh"
          :disabled="store.loading"
          @click="refresh"
        >刷新</button>
      </div>
    </div>

    <!-- 降级提示条（契约 webui-ws §5 第 13 条：统一提示 + 自动退避重试，不用 0 冒充数据） -->
    <div
      v-if="!store.available"
      class="td-transfers__degraded"
      role="status"
      data-test="td-degraded-banner"
    >
      <Icon name="Tips" :size="14" />
      <span>{{ store.degradedText }}</span>
    </div>

    <!-- 请求失败（HTTP/网络）：与降级区分；自动退避重试 + 工具栏「刷新」手动重试 -->
    <div
      v-if="store.error"
      class="td-transfers__error"
      role="alert"
      data-test="td-transfers-error"
    >{{ store.error }}</div>

    <!-- 横向滚动：表头与数据行同属一个滚动上下文（列宽显式 px，总宽超出视口即可横滚） -->
    <div class="td-transfers__table">
      <div
        class="td-transfers__scroll"
        data-test="td-transfers-grid-scroll"
        :class="{ 'td-transfers__scroll--compact': (store.loading && store.rows.length === 0) || store.isEmpty }"
      >
        <div class="td-transfers__grid" role="table">
          <div class="td-transfers__header" data-test="td-transfers-header" role="row">
            <!-- 行首选择列：固定 24px 工具列，不在 COLUMNS 里、不参与测宽 / 拖拽 / 列设置；
                 工具列不可排（无排序入口、无 aria-sort） -->
            <span class="td-transfer__col td-transfer__col--select" role="columnheader">
              <label class="ds-check ds-check--dense td-transfer__select">
                <input
                  type="checkbox"
                  :checked="allSelected"
                  :indeterminate.prop="someSelected"
                  :disabled="store.rows.length === 0"
                  aria-label="全选已加载的转账流水行"
                  data-test="td-transfers-select-all"
                  @change="toggleSelectAll"
                >
                <span class="ds-check__box"></span>
              </label>
            </span>
            <span
              v-for="column in visibleColumns"
              :key="column.key"
              class="td-transfer__col td-transfer__col--head"
              :class="column.className"
              :style="columnStyleOf(column)"
              :title="column.label"
              role="columnheader"
              :aria-sort="rowSort.ariaSortOf(column.key)"
            ><SortableColumnHeader
              :label="column.label"
              :direction="rowSort.directionOf(column.key)"
              :test-id="`td-transfers-sort-${column.key}`"
              @sort="rowSort.toggleSort(column.key)"
            /><ColumnResizeHandle
                :label="column.label"
                :width="columnWidthOf(column)"
                :min="COLUMN_WIDTH_OVERRIDE_MIN"
                :max="COLUMN_WIDTH_OVERRIDE_MAX"
                :test-id="`td-transfers-resize-${column.key}`"
                @start="startColumnResize($event, column)"
                @nudge="nudgeColumnWidth($event, column)"
                @reset="resetColumnWidth(column)"
              /></span>
          </div>

          <div v-if="store.rows.length > 0" class="td-transfers__body" role="rowgroup">
            <RecycleScroller
              ref="scroller"
              class="td-transfers__scroller"
              :items="store.rows"
              :item-size="ROW_HEIGHT"
              :key-field="transferKey"
              emit-update
              @update="handleUpdate"
            >
              <template #default="{ item }">
                <div class="td-transfer" :data-transfer-key="transferKey(item)" role="row">
                  <span class="td-transfer__col td-transfer__col--select" role="cell">
                    <label class="ds-check ds-check--dense td-transfer__select">
                      <input
                        type="checkbox"
                        :checked="selectedKeys.has(transferKey(item))"
                        :aria-label="`选择转账流水 ${transferKey(item)}`"
                        data-test="td-transfer-select"
                        @change="toggleRowSelection(item)"
                      >
                      <span class="ds-check__box"></span>
                    </label>
                  </span>
                  <span class="td-transfer__col td-transfer__col--time" role="cell" :style="cellStyle('time')" :title="transferCellTitle(item, 'time')">{{ formatTdTime(item.time) }}</span>
                  <!-- 账户名称列：TdAccountCell 根是原生 button，cell 语义用 display: contents 容器包一层 -->
                  <span class="td-transfer__cell-role" role="cell">
                    <TdAccountCell
                      class="td-transfer__col td-transfer__col--account"
                      :style="cellStyle('account')"
                      :name="tdAccounts.displayName(item.account_id)"
                      :account-id="item.account_id"
                      @open="accountDetail = $event"
                    />
                  </span>
                  <span class="td-transfer__col td-transfer__col--account-id" role="cell" :style="cellStyle('accountId')" :title="transferCellTitle(item, 'accountId')">{{ item.account_id }}</span>
                  <span class="td-transfer__col td-transfer__col--direction" role="cell" :style="cellStyle('direction')" :title="transferCellTitle(item, 'direction')">{{ tdTransferDirectionText(item.direction) }}</span>
                  <span class="td-transfer__col td-transfer__col--amount" role="cell" :style="cellStyle('amount')" :title="transferCellTitle(item, 'amount')">{{ formatTdMoney(item.amount) }}</span>
                  <span class="td-transfer__col td-transfer__col--status" role="cell" :style="cellStyle('status')" :title="transferCellTitle(item, 'status')">{{ tdTransferStatusText(item.status) }}</span>
                  <span class="td-transfer__col td-transfer__col--bank-account" role="cell" :style="cellStyle('bankAccount')" :title="transferCellTitle(item, 'bankAccount')">{{ tdTransferSerialExtText(item, 'bank_account') }}</span>
                  <span class="td-transfer__col td-transfer__col--plate-serial" role="cell" :style="cellStyle('plateSerial')" :title="transferCellTitle(item, 'plateSerial')">{{ tdTransferSerialExtText(item, 'plate_serial') }}</span>
                  <span class="td-transfer__col td-transfer__col--bank-serial" role="cell" :style="cellStyle('bankSerial')" :title="transferCellTitle(item, 'bankSerial')">{{ tdTransferSerialExtText(item, 'bank_serial') }}</span>
                  <span class="td-transfer__col td-transfer__col--future-serial" role="cell" :style="cellStyle('futureSerial')" :title="transferCellTitle(item, 'futureSerial')">{{ tdTransferSerialExtText(item, 'future_serial') }}</span>
                  <span class="td-transfer__col td-transfer__col--error-msg" role="cell" :style="cellStyle('errorMsg')" :title="transferCellTitle(item, 'errorMsg')">{{ tdTransferSerialExtText(item, 'error_msg') }}</span>
                  <span class="td-transfer__col td-transfer__col--trade-code" role="cell" :style="cellStyle('tradeCode')" :title="transferCellTitle(item, 'tradeCode')">{{ tdTransferSerialExtText(item, 'trade_code') }}</span>
                  <span class="td-transfer__col td-transfer__col--currency" role="cell" :style="cellStyle('currency')" :title="transferCellTitle(item, 'currency')">{{ tdTransferSerialExtText(item, 'currency_id') }}</span>
                </div>
              </template>
            </RecycleScroller>
          </div>
        </div>
      </div>

      <!-- 空态 / 加载态在横滚容器之外：文案按视口居中，不被超宽列带出视野 -->
      <div v-if="store.loading && store.rows.length === 0" class="td-transfers__empty">
        <!-- 进度由工具条的单一 role="status" 播报，这里不重复声明 status，避免读屏双播 -->
        <p class="ds-empty__desc">加载中...</p>
      </div>
      <div
        v-else-if="store.isEmpty"
        class="td-transfers__empty"
        role="status"
        data-test="td-transfers-empty"
      >
        <div class="ds-empty__icon"><Icon name="Bar-list" :size="20" /></div>
        <p class="ds-empty__title">
          {{ store.accountOptions.length === 0 ? '暂无历史账户' : '该交易日暂无转账流水' }}
        </p>
        <p class="ds-empty__desc">
          {{ store.accountOptions.length === 0
            ? '交易库中没有该交易日的账户记录'
            : '该交易日还没有转账流水记录' }}
        </p>
      </div>
    </div>

    <!-- 列设置：面板行 = 复选框 + 列名 + 上移/下移；状态全部在 columnState，本组件只转发事件 -->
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

    <!-- 账户详情：账户名称单元格的表格内查看路径（#1233 起窄屏也直接渲染 ID 列） -->
    <TdAccountDetailDialog :target="accountDetail" @close="accountDetail = null" />
  </div>
</template>

<style scoped>
.td-transfers {
  position: relative;
  display: flex;
  flex-direction: column;
  min-height: 0;
  height: 100%;
  gap: var(--spacer-8);
}

.td-transfers__toolbar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  flex-wrap: wrap;
}

.td-transfers__toolbar-left,
.td-transfers__toolbar-right {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
}

.td-transfers__loading {
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}

.td-transfers__filter {
  position: relative;
}

.td-transfers__filter-panel {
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

.td-transfers__filter-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  margin-bottom: var(--spacer-4);
}

.td-transfers__filter-title {
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}

.td-transfers__filter-list {
  display: flex;
  flex-direction: column;
}

.td-transfers__filter-label {
  font-size: var(--body-sm-font-size);
  color: var(--text-default);
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

/* 已删除账户：标灰但仍可勾选查询（历史数据必须可回看）。 */
.td-transfers__filter-label--deleted {
  color: var(--text-tertiary);
}

.td-transfers__deleted-badge {
  margin-left: var(--spacer-4);
  padding: 0 var(--spacer-4);
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}

.td-transfers__filter-empty {
  margin: 0;
  padding: var(--spacer-8) 0;
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

.td-transfers__degraded {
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

.td-transfers__error {
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--status-error-default);
  border-radius: var(--radius-8);
  background: var(--status-error-surface-l1);
  color: var(--status-error-default);
  font-size: var(--body-sm-font-size);
}

.td-transfers__table {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
  overflow: hidden;
}

/* 横向滚动容器：x 轴滚动归本容器，y 轴仍归内部 RecycleScroller（不出现第二条滚动条）。 */
.td-transfers__scroll {
  flex: 1;
  min-height: 0;
  overflow-x: auto;
  overflow-y: hidden;
}

/* 空态 / 加载态时只占表头高度，状态文案在容器外按视口居中 */
.td-transfers__scroll--compact {
  flex: 0 0 auto;
}

.td-transfers__grid {
  display: flex;
  flex-direction: column;
  width: max-content;
  min-width: 100%;
  height: 100%;
}

/* 拖拽进行中：禁掉文本选择（手柄可能被甩出表头），光标保持 col-resize */
.td-transfers--resizing {
  cursor: col-resize;
  user-select: none;
}

.td-transfers__header,
.td-transfer {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: 0 var(--spacer-12);
  white-space: nowrap;
}

.td-transfers__header {
  height: 32px;
  flex-shrink: 0;
  border-bottom: 1px solid var(--border-neutral-l1);
  background: var(--bg-base-secondary);
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
  font-weight: var(--font-weight-medium);
}

.td-transfers__body {
  flex: 1;
  min-height: 0;
  overflow: hidden;
}

.td-transfers__scroller {
  height: 100%;
}

.td-transfer {
  height: 36px;
  font-size: var(--body-sm-font-size);
  color: var(--text-default);
  font-variant-numeric: tabular-nums;
}

.td-transfer:hover {
  background: var(--bg-overlay-l1);
}

/* 单元格：宽度与 flex order 由列状态对象的行内 style 给出（表头 / 数据行同源），不参与 flex 分配 */
.td-transfer__col {
  flex: 0 0 auto;
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
}

/* 行选择列：固定工具列 24px（不在 COLUMNS 里、不参与测宽 / 拖拽 / 列设置；表头与数据行同一类保证对齐） */
.td-transfer__col--select { flex: 0 0 24px; display: flex; align-items: center; }
.td-transfer__select { min-height: 0; }

/* 表头单元格：共享列宽手柄（ColumnResizeHandle）的定位锚点 */
.td-transfer__col--head {
  position: relative;
  padding-right: var(--spacer-6);
}

/* 账户名称单元格的 role=cell 容器（#1370）：TdAccountCell 根是原生 button，cell 语义需要
   独立容器；display: contents 让容器不生成盒子，行仍是同一套 flex 布局与宽度来源。 */
.td-transfer__cell-role { display: contents; }

.td-transfer__col--time { color: var(--text-secondary); }
.td-transfer__col--amount { text-align: right; }
.td-transfer__col--plate-serial { text-align: right; }
.td-transfer__col--future-serial { text-align: right; }
.td-transfer__col--status { color: var(--text-secondary); }
.td-transfer__col--error-msg { color: var(--text-secondary); }
.td-transfer__col--trade-code { color: var(--text-secondary); }
.td-transfer__col--currency { color: var(--text-secondary); }

.td-transfers__empty {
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

</style>
