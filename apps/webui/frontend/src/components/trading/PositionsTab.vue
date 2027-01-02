<script lang="ts">
/**
 * 历史直查列表 tab 的**共用账户筛选状态**（#738；PositionsTab 与 FundsTab 共用）。
 *
 * 为什么放在这里而不是 `composables/`：本票写作用域只含两个新建 tab 组件（不新增 composable
 * 文件）。先例：`TradingDaySelect.vue` 导出 `formatTradingDay`（#848 起只剩该选择器自身消费，
 * 各 tab 区块内的交易日行均已移除）；后续若要收敛到 `composables/`，新建文件即可、调用点不变。
 *
 * 职责边界（不要理解成「筛选判定全部复用」）：
 * - 「按钮文案 / 选项排序 / 勾选切换 / 不允许取消最后一个账户」→ 复用
 *   `composables/tdListTab` 的纯函数：它们只消费 {@link TdListTabStore} 接口，历史 tab 没有
 *   store 实例，因此由本适配器提供该接口；
 * - 「未改过筛选 = 全选」与「`effectiveAccounts`（与选项全集求交）」两条判定已收敛到
 *   `composables/tdListTab` 的 `tdListEffectiveAccounts` / `tdListAllAccountsSelected`
 *   （#750）——列表工厂与历史 tab 适配器调的是同一份实现，本适配器不再重写。
 */
import type { TdListTabStore } from '@/composables/tdListTab'
import {
  tdListAllAccountsSelected,
  tdListEffectiveAccounts,
} from '@/composables/tdListTab'

/** 适配历史 tab 筛选状态所需的最小输入（数据加载由各组件自己负责，不在此处耦合） */
export interface TdHistoryListFilterOptions {
  /** 账户选项全集（页面下发的历史账户集，含已删除账户） */
  accountOptions: () => string[]
  /** 当前是否有请求在途（与 store 同名字段，供共用纯函数/按钮状态判断） */
  loading: () => boolean
  /** 已勾选账户集合 */
  accountFilter: () => Set<string>
  /** 是否由用户改过筛选（未改过 = 全选，选项全集即全集） */
  filterTouched: () => boolean
  /** 写筛选并重拉 */
  setAccountFilter: (accounts: string[]) => Promise<void>
  /** 恢复全选并重拉 */
  selectAllAccounts: () => Promise<void>
  /** 重拉当前作用域 */
  resetAndReload: () => Promise<void>
}

/**
 * 把历史 tab 的筛选状态适配成 {@link TdListTabStore}（`tdListTab` 纯函数的入参形状）。
 *
 * 历史 tab 没有 WS 增量、没有有界窗口、没有游标预取，因此视口位置/气泡计数辅助是 no-op。
 * 其中「未改过筛选 = 全选」与 `effectiveAccounts` 与列表工厂共用 `tdListTab` 的同一份判定
 * （`tdListEffectiveAccounts` / `tdListAllAccountsSelected`，#750）；其余筛选交互（文案/排序/
 * 勾选/禁止取消最后一个账户）同样全部来自 `tdListTab` 纯函数。
 */
export function createTdHistoryListFilter(options: TdHistoryListFilterOptions): TdListTabStore {
  return {
    // 历史直查没有「当前交易日」概念（信封 trading_day = 请求日），共用纯函数不使用该字段
    get tradingDay() { return null },
    get accountOptions() { return options.accountOptions() },
    get accountFilter() { return options.accountFilter() },
    get loading() { return options.loading() },
    get allAccountsSelected() {
      // 选项全集只求一次；生效账户与「是否全选」用 `tdListTab` 的同一份判定（#750）
      const optionIds = options.accountOptions()
      const effective = tdListEffectiveAccounts(
        optionIds, options.accountFilter(), options.filterTouched())
      return tdListAllAccountsSelected(optionIds, effective)
    },
    get effectiveAccounts() {
      return tdListEffectiveAccounts(
        options.accountOptions(), options.accountFilter(), options.filterTouched())
    },
    setAccountFilter: accounts => options.setAccountFilter(accounts),
    selectAllAccounts: () => options.selectAllAccounts(),
    prefetchIfNeeded: () => {},
    prefetchNearTop: () => {},
    setAtTop: () => {},
    clearNewCount: () => {},
    resetAndReload: () => options.resetAndReload(),
  }
}
</script>

<script setup lang="ts">
/**
 * 持仓 tab（#738；#737 起交易数据页为**历史直查**）。
 *
 * 按选中交易日直查 `GET /api/td/positions?date=...`，展示维度 =
 * `(account_id, instrument_id, direction)`：**一行一条、不按合约分组/轧差**（多空锁仓是
 * 真实现象，轧差成一条会丢掉方向明细与今昨拆分；分组/净仓是仪表盘实时面板的口径）。
 *
 * 为什么**不**用 `createTdListStore`（与 `stores/tdPositions.ts` 文件头同一条理由，不是
 * 风格取舍）：列表工厂的合并按 `sort_key` 字符串降序插入，而持仓行**没有 `sort_key`**
 * （契约 rest §2.9.4），顺序是服务端 `(account_id, instrument_id, direction)` 升序；工厂
 * 还是有界窗口，持仓是**绝对态**，丢一行就是向用户宣告一份并不存在的空仓（契约 webui-ws
 * §5 第 13 条）。因此这里是组件局部的历史查询状态：完整基线（跟随游标翻完全部分页）+
 * 请求代次守卫 + 降级退避，纯展示/合并逻辑复用 `composables/tdPositionView`；筛选交互
 * 复用 `composables/tdListTab`（与委托/成交同一份实现）。
 *
 * 历史视图**不接 WS**（ADR 0079 决策 4）：无 `eventType`、不注册任何订阅，切换交易日即新
 * 查询作用域。
 */
import { computed, onBeforeUnmount, onMounted, onUnmounted, ref, watch } from 'vue'
import { RecycleScroller } from 'vue-virtual-scroller'
import 'vue-virtual-scroller/dist/vue-virtual-scroller.css'
import Icon from '@/components/shared/Icon.vue'
import ColumnResizeHandle from '@/components/shared/ColumnResizeHandle.vue'
import SortableColumnHeader from '@/components/shared/SortableColumnHeader.vue'
import TdColumnSettingsDialog from '@/components/trading/TdColumnSettingsDialog.vue'
import TdExportToolbar from '@/components/trading/TdExportToolbar.vue'
import TdAccountCell from '@/components/trading/TdAccountCell.vue'
import TdAccountDetailDialog, { type TdAccountDetailTarget } from '@/components/trading/TdAccountDetailDialog.vue'
import { tdApi } from '@/api/td'
import type { TdHistoryAccountEntry } from '@/api/td'
import { TD_POSITIONS_MAX_PAGES } from '@/stores/tdPositions'
import {
  TD_LIST_PAGE_SIZE,
  createTdRetryTimer,
  tdDegradedText,
  tdMarketHintFor,
} from '@/composables/tdListStore'
import type { TdListQuery } from '@/composables/tdListStore'
import {
  collectPagedRows,
  degradedReasonText,
  exportColumnsFromTable,
  useRowSelection,
  useTableExport,
} from '@/composables/tableExport'
import type { ExportColumn, ExportRunContext } from '@/composables/tableExport'
import { TD_DIRECTION_SORT_ORDER, formatTdPrice, tdDirectionColorClass } from '@/composables/tdOrderView'
import {
  formatTdDate,
  mergePositionRows,
  tdPositionBusinessKey,
  tdPositionDirectionText,
} from '@/composables/tdPositionView'
import {
  createTdCellTitle,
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
import {
  enumSortValue,
  numberSortValue,
  textSortValue,
  useTableRowSort,
} from '@/composables/useTableRowSort'
import { createSyncedTableColumnStateAdapter } from '@/composables/tableColumnStateSync'
import type { TdDegradedReason, TdMarketReason, TdPositionRow } from '@/types/api'

/** 页面下发的查询作用域与展示元信息（与委托/成交 tab 同形，#737） */
const props = defineProps<{
  date: string
  accountOptions: string[]
  accountMeta: TdHistoryAccountEntry[]
}>()

// ===== 数据状态 =====

/** 持仓行（一行 = (account, instrument, direction)；服务端顺序） */
const rows = ref<TdPositionRow[]>([])
/** 加载中（首屏与切作用域共用） */
const loading = ref(false)
/** HTTP/网络错误文案（非 null = 请求失败态；与降级区分） */
const error = ref<string | null>(null)
/** 交易库是否可读（false = 降级：200 + available:false，不是 HTTP 错误） */
const available = ref(true)
/** 降级原因（文案由 `tdDegradedText` 统一给出，同一故障同一句话） */
const degradedReason = ref<TdDegradedReason | null>(null)
/** 行情库不可用原因（可选 `market_reason`）：只降精度、不降列表可用性 */
const marketReason = ref<TdMarketReason | null>(null)
/** true = 行数超过单次基线页数上限，列表**不完整**（不得静默截断） */
const truncated = ref(false)

// ===== 账户筛选 =====

/** 已勾选账户（未改过筛选时视为全选） */
const accountFilter = ref<Set<string>>(new Set())
/** 是否由用户改过筛选 */
const filterTouched = ref(false)
/** 筛选面板开合 */
const filterOpen = ref(false)

/** 历史账户元信息索引（展示名回落 + 已删除标记） */
const accountMetaById = computed<Map<string, TdHistoryAccountEntry>>(
  () => new Map(props.accountMeta.map(entry => [entry.account_id, entry])),
)

/** 账户是否已删除（不在账户注册表 = 已删除；历史行仍可查询） */
function isDeletedAccount(account: string): boolean {
  return accountMetaById.value.get(account)?.deleted === true
}

/** 账户展示名：`account_name`（空则由 account_id 回落）——历史口径不改写行内 id */
function accountLabel(account: string): string {
  return accountMetaById.value.get(account)?.account_name || account
}

/** 请求用的账户过滤：全选时 undefined（契约 rest §2.9.2 缺省 = 该日全部账户） */
function accountsParam(): string[] | undefined {
  return filterStore.allAccountsSelected ? undefined : filterStore.effectiveAccounts
}

// ===== 加载（一次性完整基线）=====

/** 请求代次：切日期/切筛选并发时，旧响应不得覆盖新作用域 */
let requestSeq = 0
/** 卸载后不再写状态/不再重试 */
let disposed = false
/** 降级/失败重试定时器（与委托/成交共用唯一实现，退避口径一致） */
const retryTimer = createTdRetryTimer()
let retryAttempt = 0

/** 清空列表（新作用域从零开始，避免旧日期的行残留） */
function clearRows(): void {
  rows.value = []
  truncated.value = false
}

function scheduleRetry(): void {
  if (disposed) return
  retryTimer.schedule(retryAttempt, () => {
    void loadRows(true)
  })
  retryAttempt += 1
}

/**
 * 拉完整基线（跟随 `next_cursor` 直到 null 或达到页数上限）。
 *
 * 持仓是绝对态，面板需要完整集合；缺页会让用户以为没有那部分持仓（契约 webui-ws §5 第 13
 * 条禁止用假空态冒充），因此主动翻完全部分页而不是等滚动预取。页数上限防病态数据把一次
 * 刷新拖成无限请求（触发时 `truncated` 为 true，界面明说列表不完整）。
 */
async function loadRows(reset: boolean): Promise<void> {
  if (disposed) return
  const seq = ++requestSeq
  if (reset) clearRows()
  loading.value = true
  try {
    const baseQuery: TdListQuery = {
      limit: TD_LIST_PAGE_SIZE,
      // 历史直查作用域：交易日必带（缺省 = 实时口径，不是本 tab 的语义）
      date: props.date,
      accounts: accountsParam(),
    }
    const collected: TdPositionRow[] = []
    let cursor: string | null = null
    let page = 0
    for (;;) {
      const query: TdListQuery = cursor === null ? baseQuery : { ...baseQuery, cursor }
      const response = await tdApi.getPositions(query)
      // 在途时卸载 / 作用域已变：丢弃响应（旧日期的行不得覆盖新日期）
      if (disposed || seq !== requestSeq) return
      if (response.available === false) {
        available.value = false
        degradedReason.value = response.reason
        scheduleRetry()
        return
      }
      available.value = true
      degradedReason.value = null
      error.value = null
      marketReason.value = response.market_reason ?? null
      collected.push(...response.items)
      cursor = response.next_cursor
      page += 1
      if (cursor === null) break
      if (page >= TD_POSITIONS_MAX_PAGES) {
        truncated.value = true
        break
      }
    }
    retryAttempt = 0
    retryTimer.clear()
    // 整表替换（历史直查是一次性快照）：合并纯函数负责业务键去重 + 服务端顺序排序
    rows.value = mergePositionRows([], collected)
  } catch (e) {
    if (disposed || seq !== requestSeq) return
    error.value = e instanceof Error ? e.message : String(e)
    scheduleRetry()
  } finally {
    if (!disposed && seq === requestSeq) loading.value = false
  }
}

/** 重拉当前作用域（切日期 / 切筛选 / 手动刷新共用的同一入口；选择随重载作废） */
function reload(): Promise<void> {
  clearSelection()
  return loadRows(true)
}

// ===== 共用筛选纯函数的适配（筛选交互与判定均为 tdListTab 纯函数）=====

const filterStore = createTdHistoryListFilter({
  accountOptions: () => props.accountOptions,
  loading: () => loading.value,
  accountFilter: () => accountFilter.value,
  filterTouched: () => filterTouched.value,
  setAccountFilter: async accounts => {
    filterTouched.value = true
    accountFilter.value = new Set(accounts)
    await reload()
  },
  selectAllAccounts: async () => {
    filterTouched.value = false
    accountFilter.value = new Set(props.accountOptions)
    await reload()
  },
  resetAndReload: reload,
})

/** 筛选面板里的账户选项（历史账户全集排序） */
const filterAccountOptions = computed<string[]>(() => tdListAccountOptions(filterStore))

/** 筛选按钮文案（空筛选 = 契约缺省语义「全部账户」） */
const filterLabel = computed<string>(() => tdListFilterLabel(filterStore))

function isAccountSelected(account: string): boolean {
  return isTdListAccountSelected(filterStore, account)
}

function isLastSelectedAccount(account: string): boolean {
  return isTdListLastSelectedAccount(filterStore, account)
}

function toggleAccount(account: string): void {
  toggleTdListAccount(filterStore, account)
}

function selectAll(): void {
  void filterStore.selectAllAccounts()
}

/** 手动刷新：丢弃本地行、从首页重拉（与切日期/切筛选同一路径） */
function refresh(): void {
  refreshTdList(filterStore)
}

// ===== 展示 =====

/** 降级提示文案（与委托/成交共用唯一文案来源） */
const degradedText = computed<string>(() => tdDegradedText(degradedReason.value))
/** 行情库不可用的轻提示（只降精度；交易库降级时不叠加） */
const marketHintText = computed<string>(() => tdMarketHintFor(available.value, marketReason.value))
/** 空态语义：**成功**读到基线且没有持仓行（降级/失败都不是空态） */
const isEmpty = computed<boolean>(
  () => available.value && error.value === null && rows.value.length === 0)

/**
 * 方向单元格类名（语义样式类：列宽由 useTableColumnState 的行内 width 给出）。
 * 多/买 = 涨色（红）、空/卖 = 跌色（绿），与仪表盘共用 tdDirectionColorClass（#792）。
 */
function directionClass(direction: TdPositionRow['direction']): string {
  const base = 'td-position__col td-position__col--direction td-position__direction'
  const tone = tdDirectionColorClass(direction)
  return tone ? `${base} ${tone}` : base
}

/** 虚拟滚动行 key：持仓业务键 `account|instrument|direction`（契约 rest §2.9.6） */
function positionKey(row: TdPositionRow): string {
  return tdPositionBusinessKey(row)
}

/**
 * 表格列（#793）：**新增日期首列**（Excel 可直接做按日透视；此前日期只在账户列 title 里）。
 * 列宽由共享列宽引擎按「表头 + 已加载行内容」测宽、夹 64–640px、超 640 省略 + title；
 * 用户拖拽 / 键盘覆盖 64–1200px（本地按用户持久化），双击手柄或「重置列宽」回到自适应；
 * 行选择列是固定 24px 工具列（不在 COLUMNS 里、不参与测宽 / 拖拽 / 列设置）。不写死在 CSS。
 *
 * #848：账户拆成「账户名称」+「账户 ID」两列——名称列沿用旧 key `account`（已持久化的列宽
 * 不丢）与既有历史口径（`account_name`，未起名回落 id）。#1233 起 ID 列不再声明 `hiddenBelow`，
 * 任何宽度都默认渲染；表格内仍可点账户名称查看该行账户 ID（#889，`TdAccountCell`）。
 */
const COLUMNS: TdListColumn[] = [
  { key: 'date', label: '日期', className: 'td-position__col td-position__col--date', kind: 'date' },
  // 账户名称列是 `TdAccountCell` 按钮（名称 + 12px 信息图标 + 4px gap）：复合列显式 minWidth
  // （显式 minWidth 是唯一列最小宽来源，列类型不参与宽度）。
  { key: 'account', label: '账户名称', className: 'td-position__col td-position__col--account', kind: 'code', minWidth: 64 },
  { key: 'accountId', label: '账户 ID', className: 'td-position__col td-position__col--account-id', kind: 'code' },
  { key: 'instrument', label: '合约', className: 'td-position__col td-position__col--instrument', kind: 'code' },
  { key: 'exchange', label: '交易所', className: 'td-position__col td-position__col--exchange', kind: 'code' },
  { key: 'direction', label: '方向', className: 'td-position__col td-position__col--direction', kind: 'integer' },
  { key: 'volume', label: '总持仓', className: 'td-position__col td-position__col--volume', kind: 'integer' },
  { key: 'today', label: '今仓', className: 'td-position__col td-position__col--volume', kind: 'integer' },
  { key: 'yesterday', label: '昨仓', className: 'td-position__col td-position__col--volume', kind: 'integer' },
  { key: 'frozen', label: '冻结', className: 'td-position__col td-position__col--volume', kind: 'integer' },
  { key: 'openPrice', label: '开仓均价', className: 'td-position__col td-position__col--price', kind: 'real' },
  { key: 'price', label: '持仓均价', className: 'td-position__col td-position__col--price', kind: 'real' },
]

/**
 * 单元格展示文本（模板 / 导出 / 列宽测宽 / 截断 title 的唯一文案映射）：与行模板**同一组
 * 展示纯函数**（开仓均价 / 持仓均价都按行内 `price_decimals`，不自行推断小数位；账户名走
 * 历史口径 `accountLabel`，含已删除账户回落；账户 ID 列取行内原值供复制）。
 */
const EXPORT_CELLS: Record<string, (row: TdPositionRow) => string> = {
  date: row => formatTdDate(row.date),
  account: row => accountLabel(row.account_id),
  accountId: row => row.account_id,
  instrument: row => row.instrument_id,
  exchange: row => row.exchange_id,
  direction: row => tdPositionDirectionText(row.direction),
  volume: row => String(row.volume),
  today: row => String(row.today_volume),
  yesterday: row => String(row.yd_volume),
  frozen: row => String(row.frozen_volume),
  openPrice: row => formatTdPrice(row.open_price, row.price_decimals),
  price: row => formatTdPrice(row.price, row.price_decimals),
}

// ===== 列状态（机制 #854，本表 #858 接入：顺序 / 显隐 / 宽度 / 版本号收敛成一个对象，一次读写、一处版本号）=====

/**
 * 列状态页面标识（页面 + tab）：持久化分条的第一级，五个列定制 tab 与数据查询页互不串台。
 * #858 起五张表都走 `useTableColumnState`，旧列宽实现与它的迁移代码已退役（AGENTS §三.1）。
 */
const COLUMN_STATE_PAGE_ID = 'trading-data:positions'

// 方向枚举排序定义序（#1369；契约 rest §2.9.3）：共享常量 TD_DIRECTION_SORT_ORDER 在
// @/composables/tdOrderView 单源定义（#1371 起仪表盘委托与交易数据页持仓共用）。与默认行序
// （`comparePositionRows` 的服务端文本序 Short < Unknown < Net < Long）不同：排序入口按定义序
// 比较，降序是整列反转。

/**
 * 行排序（#1369；共享实现 `useTableRowSort`）：12 个数据列全部可排（含固定核心列口径），
 * 行首选择列是工具列（不在 COLUMNS 里，无排序入口）；按页面标识本机按用户持久化（与列状态
 * 同 pageId）；只改行序，不改列顺序 / 显隐 / 列宽。
 */
const rowSort = useTableRowSort<TdPositionRow>({
  pageId: COLUMN_STATE_PAGE_ID,
  sortableKeys: COLUMNS.map(column => column.key),
  rows: () => rows.value,
  tieBreakOf: row => tdPositionBusinessKey(row),
  valueOf(row, key) {
    switch (key) {
      case 'date': return textSortValue(row.date)
      case 'account': return textSortValue(accountLabel(row.account_id))
      case 'accountId': return textSortValue(row.account_id)
      case 'instrument': return textSortValue(row.instrument_id)
      case 'exchange': return textSortValue(row.exchange_id)
      case 'direction': return enumSortValue(row.direction, TD_DIRECTION_SORT_ORDER)
      case 'volume': return numberSortValue(row.volume)
      case 'today': return numberSortValue(row.today_volume)
      case 'yesterday': return numberSortValue(row.yd_volume)
      case 'frozen': return numberSortValue(row.frozen_volume)
      case 'openPrice': return numberSortValue(row.open_price)
      case 'price': return numberSortValue(row.price)
      default: return textSortValue(null)
    }
  },
})

/**
 * 当前显示行序：未排序时原样返回源行数组 `rows`（默认行序 / 渲染行为不变）；已排序时为按当前值
 * 排序的新数组。`useTableRowSort().sortedRows` 是只读数组，虚拟滚动 `items` 期望可变数组，这里
 * 收起类型（未排序分支保持原数组引用）。
 */
const sortedRows = computed<TdPositionRow[]>(() => (
  rowSort.sort.value === null ? rows.value : [...rowSort.sortedRows.value]
))

/**
 * 列状态对象：面板的勾选 / 上移下移 / 恢复默认 / 重置列宽全部走它（本 tab 不存第二份列状态）。
 * `hiddenBelow: 'md'` 的通用窄屏渲染规则仍由状态对象按 `useBreakpoint` 的 md 档计算
 * （#1233 起交易数据页五表不再声明它）；隐藏只影响渲染，导出恒为全列。
 * 宽度：按表头 + **已加载行**该列最宽内容测宽、夹 64–640、超 640 省略 + title；用户覆盖
 * 64–1200 本地按用户持久化（列宽不参与跨设备同步）；双击手柄 / 「重置列宽」回到自适应。
 */
const columnState = useTableColumnState<TdListColumn, TdPositionRow>({
  pageId: COLUMN_STATE_PAGE_ID,
  columns: COLUMNS,
  // #859：本地优先 + 顺序 / 显隐跨设备（列宽只留本设备；无用户时退化为纯本地）
  adapter: createSyncedTableColumnStateAdapter(),
  // 已加载的**完整**行集合（不是可见子集）：虚拟滚动不重算列宽、不抖动
  loadedRows: () => rows.value,
  // 展示文本与模板 / 导出共用同一份 EXPORT_CELLS（不引入第二份文案映射）
  cellText: (row, column) => EXPORT_CELLS[column.key]?.(row) ?? '',
  // 单元格字体与 .td-position（--body-sm-font-size 12px）一致；表头 11px / 500 同引擎默认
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
} = useRowSelection<TdPositionRow>(() => rows.value, row => positionKey(row))

// ===== 列宽截断 title（按当前列宽判定是否省略；表头 / 数据行同源）=====

/**
 * 数据单元格 `title`：五表共用 `tdListTab.createTdCellTitle`（展示文本复用 `EXPORT_CELLS`、按
 * 当前列宽与交易表 12px 单元格字体判定截断）；仅截断时给全文，未截断不给 title（不压掉行级
 * title）。账户名称列由 `TdAccountCell` 自带「查看账户 <名> 的账户 ID」title（含全名），不调用
 * 本函数。
 */
const positionCellTitle = createTdCellTitle(COLUMNS, EXPORT_CELLS, columnWidthOf)

/** 合约列 `title`：截断时仍附交易所（保留既有悬停信息 `合约 · 交易所`），未截断不给 title */
function instrumentTitle(row: TdPositionRow): string | undefined {
  return positionCellTitle(row, 'instrument') === undefined
    ? undefined
    : `${row.instrument_id} · ${row.exchange_id}`
}

// ===== 导出 CSV（#740：通用 composable + 纯函数，六个 tab 共用唯一实现）=====

/**
 * CSV 列 = **当前生效顺序的全部列**（含被隐藏的列；标签直接取列数组，不写第二份中文表头）。
 *
 * 导出**恒为全列**：显隐只影响渲染（否则同一份数据在不同设置/设备上导出的列不同，比看不到
 * 更糟）；顺序跟随用户在列设置里调出来的生效顺序。
 */
const EXPORT_COLUMNS = computed<readonly ExportColumn<TdPositionRow>[]>(() => (
  exportColumnsFromTable(orderedColumns.value, EXPORT_CELLS)
))

// 挂载期硬校验（#740 守卫不变）：列数组里只要有一列忘了决定怎么导出，挂载即抛错让测试红，
// 而不是等到用户点「导出 CSV」才失败。computed 是惰性的，因此这里显式求值一次。
void EXPORT_COLUMNS.value

/**
 * 导出数据源：**当前筛选条件（交易日 + 账户筛选）下的全部行**——按游标翻完全部分页
 * （`limit=1000`，契约允许的最大值），不是只导屏幕上已加载的窗口。
 */
function collectPositionsForExport(ctx: ExportRunContext): Promise<readonly TdPositionRow[]> {
  return collectPagedRows(async (query) => {
    const response = await tdApi.getPositions({
      ...query,
      date: props.date,
      accounts: accountsParam(),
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
} = useTableExport<TdPositionRow>({
  tabLabel: '持仓',
  tradingDay: () => props.date,
  columns: () => EXPORT_COLUMNS.value,
  collect: collectPositionsForExport,
})

onMounted(() => {
  // 页面在 ready 后才挂载本组件，props 已就位；重新武装降级重试定时器（卸载只停流量）
  retryTimer.reset()
  void loadRows(true)
})

onBeforeUnmount(() => {
  // 拉宽到一半离开页面：解除 window 监听（与 DataView 同一处理）
  disposeColumnWidths()
})

onUnmounted(() => {
  disposed = true
  retryTimer.dispose()
})

/**
 * 交易日 / 历史账户集变化 = 新查询作用域：丢弃本地行、按新作用域从首页重拉。
 * 请求代次守卫在 `loadRows` 内（旧响应不会覆盖新作用域）。
 */
watch(
  () => [props.date, props.accountOptions] as const,
  () => {
    void reload()
  },
)

// 筛选面板在无账户时没有内容可展示，自动收起（避免留一个空浮层）
watch(filterAccountOptions, options => {
  if (options.length === 0) filterOpen.value = false
})
</script>

<template>
  <div class="td-positions" :class="{ 'td-positions--resizing': isColumnResizing }">
    <div class="td-positions__toolbar">
      <!-- #793：交易日 / 行数文字行已移除（交易日由页面顶部选择器兼作显示） -->
      <div class="td-positions__toolbar-left">
        <span v-if="loading" class="td-positions__loading">加载中...</span>
      </div>
      <div class="td-positions__toolbar-right">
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
        <div class="td-positions__filter">
          <button
            class="ds-btn ds-btn--secondary ds-btn--sm"
            type="button"
            :aria-expanded="filterOpen"
            aria-controls="td-position-account-filter"
            @click="filterOpen = !filterOpen"
          >{{ filterLabel }}</button>
          <div v-if="filterOpen" id="td-position-account-filter" class="td-positions__filter-panel">
            <div class="td-positions__filter-head">
              <span class="td-positions__filter-title">账户筛选</span>
              <button
                v-if="!filterStore.allAccountsSelected"
                class="ds-btn ds-btn--tertiary ds-btn--sm"
                type="button"
                @click="selectAll"
              >全选</button>
            </div>
            <p v-if="filterAccountOptions.length === 0" class="td-positions__filter-empty">暂无历史账户</p>
            <div v-else data-test="td-position-account-filter" class="td-positions__filter-list">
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
                  class="td-positions__filter-label"
                  :class="{ 'td-positions__filter-label--deleted': isDeletedAccount(account) }"
                >{{ accountLabel(account) }}<span
                  v-if="isDeletedAccount(account)"
                  class="ds-tag td-positions__deleted-badge"
                  data-test="td-account-deleted-badge"
                >已删除</span></span>
              </label>
            </div>
          </div>
        </div>
        <button
          class="ds-btn ds-btn--secondary ds-btn--sm"
          type="button"
          :disabled="loading"
          @click="refresh"
        >刷新</button>
      </div>
    </div>

    <!-- 降级提示条（契约 webui-ws §5 第 13 条：统一提示 + 自动退避重试，不用 0 冒充数据） -->
    <div
      v-if="!available"
      class="td-positions__degraded"
      role="status"
      data-test="td-degraded-banner"
    >
      <Icon name="Tips" :size="14" />
      <span>{{ degradedText }}</span>
    </div>

    <!-- 行情库不可用的轻提示（契约 rest §2.9.8）：只降精度、不降列表可用性 -->
    <div
      v-if="marketHintText"
      class="td-positions__market-hint"
      role="status"
      data-test="td-market-hint"
    >
      <Icon name="Tips" :size="14" />
      <span>{{ marketHintText }}</span>
    </div>

    <!-- 基线被页数上限截断：明说列表不完整，不静默假装完整 -->
    <div
      v-if="truncated"
      class="td-positions__market-hint"
      role="status"
      data-test="td-positions-truncated"
    >
      <Icon name="Tips" :size="14" />
      <span>持仓行数超过单次查询上限（{{ TD_POSITIONS_MAX_PAGES }} 页），仅显示前 {{ rows.length }} 行</span>
    </div>

    <div v-if="error" class="td-positions__error" role="alert">{{ error }}</div>

    <!-- #793 横向滚动：表头与数据行同属一个滚动上下文（列宽显式 px，总宽超出视口即可横滚）；
         列宽由共享列宽引擎按表头 + 已加载行内容测宽、夹 64–640、超 640 省略 + title；
         拖拽 / 键盘覆盖 64–1200（本地持久化）、双击手柄回到自适应；表头 / 数据行同源 -->
    <div class="td-positions__table">
      <div
        class="td-positions__scroll"
        data-test="td-positions-grid-scroll"
        :class="{ 'td-positions__scroll--compact': (loading && rows.length === 0) || isEmpty }"
      >
        <div class="td-positions__grid" role="table">
          <div class="td-positions__header" role="row">
            <!-- 行首选择列：固定 24px 工具列（不在 COLUMNS 里、不参与测宽 / 拖拽 / 列设置）；工具列不可排（无排序入口、无 aria-sort） -->
            <span class="td-position__col td-position__col--select" role="columnheader">
              <label class="ds-check ds-check--dense td-position__select">
                <input
                  type="checkbox"
                  :checked="allSelected"
                  :indeterminate.prop="someSelected"
                  :disabled="rows.length === 0"
                  aria-label="全选已加载的持仓行"
                  data-test="td-positions-select-all"
                  @change="toggleSelectAll"
                >
                <span class="ds-check__box"></span>
              </label>
            </span>
            <!-- 表头单元格：排序按钮与共享列宽手柄是同级（手柄绝对定位在右边界；拖拽 / 键盘 / 双击重置由 ColumnResizeHandle 承担，点击排序由 SortableColumnHeader 承担）；aria-sort 由列头承载 -->
            <span
              v-for="column in visibleColumns"
              :key="column.key"
              class="td-position__col td-position__col--head"
              :class="column.className"
              :style="columnStyleOf(column)"
              :title="column.label"
              role="columnheader"
              :aria-sort="rowSort.ariaSortOf(column.key)"
            ><SortableColumnHeader
              :label="column.label"
              :direction="rowSort.directionOf(column.key)"
              :test-id="`td-positions-sort-${column.key}`"
              @sort="rowSort.toggleSort(column.key)"
            /><ColumnResizeHandle
              :label="column.label"
              :width="columnWidthOf(column)"
              :min="COLUMN_WIDTH_OVERRIDE_MIN"
              :max="COLUMN_WIDTH_OVERRIDE_MAX"
              :test-id="`td-positions-resize-${column.key}`"
              @start="startColumnResize($event, column)"
              @nudge="nudgeColumnWidth($event, column)"
              @reset="resetColumnWidth(column)"
            /></span>
          </div>

          <div v-if="rows.length > 0" class="td-positions__body" role="rowgroup">
            <RecycleScroller
              class="td-positions__scroller"
              :items="sortedRows"
              :item-size="36"
              :key-field="positionKey"
            >
              <template #default="{ item }">
                <!-- 历史视图行是只读的（ADR 0079 决策 4：不接 WS，无行内操作） -->
                <div class="td-position" :data-position-key="positionKey(item)" role="row">
                  <span class="td-position__col td-position__col--select" role="cell">
                    <label class="ds-check ds-check--dense td-position__select">
                      <input
                        type="checkbox"
                        :checked="selectedKeys.has(positionKey(item))"
                        :aria-label="`选择持仓 ${positionKey(item)}`"
                        data-test="td-position-select"
                        @change="toggleRowSelection(item)"
                      >
                      <span class="ds-check__box"></span>
                    </label>
                  </span>
                  <span class="td-position__col td-position__col--date" role="cell" :style="cellStyle('date')" :title="positionCellTitle(item, 'date')">{{ formatTdDate(item.date) }}</span>
                  <!-- 账户名称单元格根是原生 button（TdAccountCell）：用 display:contents 的 role=cell
                       容器包一层——不改变 flex 行布局，同时保留按钮自身的可聚焦 / 可点击语义。 -->
                  <span class="td-position__cell-role" role="cell">
                    <TdAccountCell
                      class="td-position__col td-position__col--account"
                      :style="cellStyle('account')"
                      :name="accountLabel(item.account_id)"
                      :account-id="item.account_id"
                      @open="accountDetail = $event"
                    />
                  </span>
                  <span
                    class="td-position__col td-position__col--account-id"
                    role="cell"
                    :style="cellStyle('accountId')"
                    :title="positionCellTitle(item, 'accountId')"
                  >{{ item.account_id }}</span>
                  <span
                    class="td-position__col td-position__col--instrument"
                    role="cell"
                    :style="cellStyle('instrument')"
                    :title="instrumentTitle(item)"
                  >{{ item.instrument_id }}</span>
                  <span class="td-position__col td-position__col--exchange" role="cell" :style="cellStyle('exchange')" :title="positionCellTitle(item, 'exchange')">{{ item.exchange_id }}</span>
                  <span role="cell" :class="directionClass(item.direction)" :style="cellStyle('direction')" :title="positionCellTitle(item, 'direction')">{{ tdPositionDirectionText(item.direction) }}</span>
                  <span class="td-position__col td-position__col--volume" role="cell" :style="cellStyle('volume')" :title="positionCellTitle(item, 'volume')">{{ item.volume }}</span>
                  <!-- 今仓/昨仓直接展示行内字段：不得用 总持仓 − 昨仓 之类的推导（口径来自柜台） -->
                  <span class="td-position__col td-position__col--volume" role="cell" :style="cellStyle('today')" :title="positionCellTitle(item, 'today')">{{ item.today_volume }}</span>
                  <span class="td-position__col td-position__col--volume" role="cell" :style="cellStyle('yesterday')" :title="positionCellTitle(item, 'yesterday')">{{ item.yd_volume }}</span>
                  <span class="td-position__col td-position__col--volume" role="cell" :style="cellStyle('frozen')" :title="positionCellTitle(item, 'frozen')">{{ item.frozen_volume }}</span>
                  <span class="td-position__col td-position__col--price" role="cell" :style="cellStyle('openPrice')" :title="positionCellTitle(item, 'openPrice')">{{ formatTdPrice(item.open_price, item.price_decimals) }}</span>
                  <span class="td-position__col td-position__col--price" role="cell" :style="cellStyle('price')" :title="positionCellTitle(item, 'price')">{{ formatTdPrice(item.price, item.price_decimals) }}</span>
                </div>
              </template>
            </RecycleScroller>
          </div>
        </div>
      </div>

      <!-- 空态 / 加载态在横滚容器之外：文案按视口居中，不被超宽列带出视野（同 DataView） -->
      <div v-if="loading && rows.length === 0" class="td-positions__empty">
        <p class="ds-empty__desc">加载中...</p>
      </div>
      <div v-else-if="isEmpty" class="td-positions__empty" data-test="td-positions-empty">
        <div class="ds-empty__icon"><Icon name="Bar-list" :size="20" /></div>
        <p class="ds-empty__title">
          {{ accountOptions.length === 0 ? '暂无历史账户' : '该交易日暂无持仓' }}
        </p>
        <p class="ds-empty__desc">
          {{ accountOptions.length === 0
            ? '交易库中没有该交易日的账户记录'
            : '该交易日还没有持仓快照' }}
        </p>
      </div>
    </div>

    <!-- 列设置（#858）：面板行 = 复选框 + 列名 + 上移/下移；状态全部在 columnState，
         本组件只转发事件（呈现与状态分离，五张表复用同一个面板组件） -->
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
.td-positions {
  position: relative;
  display: flex;
  flex-direction: column;
  min-height: 0;
  height: 100%;
  gap: var(--spacer-8);
}

.td-positions__toolbar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  flex-wrap: wrap;
}

.td-positions__toolbar-left,
.td-positions__toolbar-right {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
}

.td-positions__loading {
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}

.td-positions__filter {
  position: relative;
}

.td-positions__filter-panel {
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

.td-positions__filter-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  margin-bottom: var(--spacer-4);
}

.td-positions__filter-title {
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}

.td-positions__filter-list {
  display: flex;
  flex-direction: column;
}

.td-positions__filter-label {
  font-size: var(--body-sm-font-size);
  color: var(--text-default);
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

/* 已删除账户：标灰但仍可勾选查询（历史数据必须可回看） */
.td-positions__filter-label--deleted {
  color: var(--text-tertiary);
}

.td-positions__deleted-badge {
  margin-left: var(--spacer-4);
  padding: 0 var(--spacer-4);
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}

.td-positions__filter-empty {
  margin: 0;
  padding: var(--spacer-8) 0;
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

.td-positions__degraded {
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

/* 行情库轻提示 / 截断提示：中性色（不是告警）——列表本身可用，只是精度或完整性有保留 */
.td-positions__market-hint {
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

.td-positions__error {
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--status-error-default);
  border-radius: var(--radius-8);
  background: var(--status-error-surface-l1);
  color: var(--status-error-default);
  font-size: var(--body-sm-font-size);
}

.td-positions__table {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
  overflow: hidden;
}

/* #793 横向滚动容器：x 轴滚动归本容器，y 轴仍归内部 RecycleScroller（不再出现第二条滚动条）。
   内容宽度由 .td-positions__grid 的 max-content 决定（列宽是显式 px）；窄内容用
   min-width: 100% 撑满容器，不出现无意义的横滚条。 */
.td-positions__scroll {
  flex: 1;
  min-height: 0;
  overflow-x: auto;
  overflow-y: hidden;
}

/* 空态 / 加载态时只占表头高度，状态文案在容器外按视口居中 */
.td-positions__scroll--compact {
  flex: 0 0 auto;
}

.td-positions__grid {
  display: flex;
  flex-direction: column;
  width: max-content;
  min-width: 100%;
  height: 100%;
}

/* 拖拽进行中：禁掉文本选择（手柄可能被甩出表头），光标保持 col-resize */
.td-positions--resizing {
  cursor: col-resize;
  user-select: none;
}

.td-positions__header,
.td-position {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: 0 var(--spacer-12);
  white-space: nowrap;
}

.td-positions__header {
  height: 32px;
  flex-shrink: 0;
  border-bottom: 1px solid var(--border-neutral-l1);
  background: var(--bg-base-secondary);
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
  font-weight: var(--font-weight-medium);
}

.td-positions__body {
  flex: 1;
  min-height: 0;
  overflow: hidden;
}

.td-positions__scroller {
  height: 100%;
}

.td-position {
  height: 36px;
  font-size: var(--body-sm-font-size);
  color: var(--text-default);
  font-variant-numeric: tabular-nums;
}

.td-position:hover {
  background: var(--bg-overlay-l1);
}

/* 单元格：宽度由共享列宽引擎按内容测宽、以行内 width 给出（表头 / 数据行同源，
   夹 64–640、超 640 省略 + title），不参与 flex 分配 */
.td-position__col {
  flex: 0 0 auto;
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
}

/* 行选择列（#740）：固定 24px 工具列——不在 COLUMNS 里、不参与测宽 / 拖拽 / 列设置，
   只放一个复选框（表头与数据行同一类，保证列对齐） */
.td-position__col--select { flex: 0 0 24px; display: flex; align-items: center; }
.td-position__select { min-height: 0; }

/* 账户名称单元格的 role=cell 容器（#1369）：TdAccountCell 根是原生 button，cell 语义需要
   独立容器；display: contents 让容器不生成盒子，行仍是同一套 flex 布局与宽度来源。 */
.td-position__cell-role { display: contents; }

/* 表头单元格：列宽拖拽手柄的定位锚点 */
.td-position__col--head {
  position: relative;
  padding-right: var(--spacer-6);
}

.td-position__col--exchange { color: var(--text-secondary); }
.td-position__col--volume { text-align: right; }
.td-position__col--price { text-align: right; }

.td-positions__empty {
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
