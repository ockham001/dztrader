<script lang="ts">
/**
 * 历史直查列表 tab 的**共用账户筛选状态**（#738；PositionsTab 与 FundsTab 共用）。
 *
 * 为什么放在这里而不是 `composables/`：本票写作用域只含两个新建 tab 组件（不新增 composable
 * 文件）。先例：`TradingDaySelect.vue` 导出 `formatTradingDay` 给委托/成交 tab 共用；后续若要
 * 收敛到 `composables/`，新建文件即可、调用点不变。
 *
 * 职责边界（不要理解成「筛选判定全部复用」）：
 * - 「按钮文案 / 选项排序 / 勾选切换 / 不允许取消最后一个账户」→ 复用
 *   `composables/tdListTab` 的纯函数：它们只消费 {@link TdListTabStore} 接口，历史 tab 没有
 *   store 实例，因此由本适配器提供该接口；
 * - 「未改过筛选 = 全选」与「`effectiveAccounts`（与选项全集求交）」这两条判定 **不在**
 *   `tdListTab`：它们现有的唯一实现在 `composables/tdListStore.ts` 的工厂闭包里
 *   （`optionIds` / `effectiveAccounts` / `allAccountsSelected` 是 getter，未导出），历史 tab
 *   没有列表工厂实例可用，本适配器只能按同一口径重新实现。这是本票唯一被复制的判定。
 *
 * 收敛方向：把这两条提成 `tdListTab` 的纯函数（例如 `tdListEffectiveAccounts` /
 * `tdListAllAccountsSelected`）后删掉这里的实现——需要改 `composables/`，不在本票写作用域。
 */
import type { TdListTabStore } from '@/composables/tdListTab'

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
 * 其中「未改过筛选 = 全选」与 `effectiveAccounts` 与列表工厂同口径（工厂闭包内的 getter 未
 * 导出，见文件头注释）；其余筛选交互（文案/排序/勾选/禁止取消最后一个账户）全部来自
 * `tdListTab` 纯函数。
 */
export function createTdHistoryListFilter(options: TdHistoryListFilterOptions): TdListTabStore {
  /** 筛选后实际参与查询的账户（与选项全集求交；空数组 = 全选 → 不传 accounts） */
  function effectiveAccounts(): string[] {
    const all = options.accountOptions()
    if (all.length === 0) return []
    const chosen = options.filterTouched()
      ? [...options.accountFilter()].filter(account => all.includes(account))
      : all
    return chosen.sort()
  }

  return {
    // 历史直查没有「当前交易日」概念（信封 trading_day = 请求日），共用纯函数不使用该字段
    get tradingDay() { return null },
    get accountOptions() { return options.accountOptions() },
    get accountFilter() { return options.accountFilter() },
    get loading() { return options.loading() },
    get allAccountsSelected() {
      const total = options.accountOptions().length
      if (total === 0) return true
      const effective = effectiveAccounts().length
      return effective === 0 || effective === total
    },
    get effectiveAccounts() { return effectiveAccounts() },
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
import { computed, onMounted, onUnmounted, ref, watch } from 'vue'
import { RecycleScroller } from 'vue-virtual-scroller'
import 'vue-virtual-scroller/dist/vue-virtual-scroller.css'
import Icon from '@/components/shared/Icon.vue'
import { formatTradingDay } from '@/components/trading/TradingDaySelect.vue'
import TdExportToolbar from '@/components/trading/TdExportToolbar.vue'
import { tdApi } from '@/api/td'
import type { TdHistoryAccountEntry } from '@/api/td'
import { TD_POSITIONS_MAX_PAGES } from '@/stores/tdPositions'
import {
  TD_DEGRADED_REASON_TEXT,
  TD_LIST_PAGE_SIZE,
  createTdRetryTimer,
  tdDegradedText,
  tdMarketHintFor,
} from '@/composables/tdListStore'
import type { TdListQuery } from '@/composables/tdListStore'
import { collectPagedRows, exportColumnsFromTable, useTableExport } from '@/composables/tableExport'
import type { ExportColumn, ExportRunContext } from '@/composables/tableExport'
import { formatTdPrice } from '@/composables/tdOrderView'
import {
  formatTdDate,
  mergePositionRows,
  tdPositionBusinessKey,
  tdPositionDirectionText,
} from '@/composables/tdPositionView'
import {
  isTdListAccountSelected,
  isTdListLastSelectedAccount,
  refreshTdList,
  tdListAccountOptions,
  tdListFilterLabel,
  toggleTdListAccount,
} from '@/composables/tdListTab'
import type { TdListColumn } from '@/composables/tdListTab'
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

// ===== 共用筛选纯函数的适配（tdListTab 唯一实现）=====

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

/** 方向单元格类名（多=成功色、空=错误色、净/未知中性） */
function directionClass(direction: TdPositionRow['direction']): string {
  const base = 'td-position__col td-position__col--direction td-position__direction'
  if (direction === 'Long') return `${base} td-position__direction--long`
  if (direction === 'Short') return `${base} td-position__direction--short`
  return base
}

/** 虚拟滚动行 key：持仓业务键 `account|instrument|direction`（契约 rest §2.9.6） */
function positionKey(row: TdPositionRow): string {
  return tdPositionBusinessKey(row)
}

/** 表格列（表头与行共用同一组类；列宽类必须一并给上，否则该列不参与 flex 定宽） */
const COLUMNS: TdListColumn[] = [
  { key: 'account', label: '账户', className: 'td-position__col td-position__col--account' },
  { key: 'instrument', label: '合约', className: 'td-position__col td-position__col--instrument' },
  { key: 'exchange', label: '交易所', className: 'td-position__col td-position__col--exchange' },
  { key: 'direction', label: '方向', className: 'td-position__col td-position__col--direction' },
  { key: 'volume', label: '总持仓', className: 'td-position__col td-position__col--volume' },
  { key: 'today', label: '今仓', className: 'td-position__col td-position__col--volume' },
  { key: 'yesterday', label: '昨仓', className: 'td-position__col td-position__col--volume' },
  { key: 'frozen', label: '冻结', className: 'td-position__col td-position__col--volume' },
  { key: 'price', label: '均价', className: 'td-position__col td-position__col--price' },
]

// ===== 行选择（#740：「复制选中行」的数据来源；只作用于已加载行，不重新拉取）=====

/** 选中行的业务键（持仓业务键）；只存 key 不存行对象——刷新/重载后按当前列表重新求交 */
const selectedKeys = ref<Set<string>>(new Set())

/** 已加载行是否全部选中（表头复选框的勾选态） */
const allSelected = computed<boolean>(() => (
  rows.value.length > 0 && rows.value.every(row => selectedKeys.value.has(positionKey(row)))
))

/** 当前选中的行（顺序跟随列表；行已不在列表内时自然剔除） */
const selectedRows = computed<TdPositionRow[]>(() => (
  rows.value.filter(row => selectedKeys.value.has(positionKey(row)))
))

/** 切换单行选中 */
function toggleRowSelection(row: TdPositionRow): void {
  const next = new Set(selectedKeys.value)
  const key = positionKey(row)
  if (next.has(key)) next.delete(key)
  else next.add(key)
  selectedKeys.value = next
}

/** 表头复选框：全选已加载行 / 取消全选 */
function toggleSelectAll(): void {
  selectedKeys.value = allSelected.value
    ? new Set()
    : new Set(rows.value.map(row => positionKey(row)))
}

/** 清空选择（作用域或筛选变化后旧选择不再可信） */
function clearSelection(): void {
  selectedKeys.value = new Set()
}

// ===== 导出 CSV（#740：通用 composable + 纯函数，五个 tab 共用唯一实现）=====

/**
 * 导出单元格取值：与行模板**同一组展示纯函数**（价格按行内 `price_decimals`，不自行推断
 * 小数位；账户名走历史口径 `accountLabel`，含已删除账户回落）。
 */
const EXPORT_CELLS: Record<string, (row: TdPositionRow) => string> = {
  account: row => accountLabel(row.account_id),
  instrument: row => row.instrument_id,
  exchange: row => row.exchange_id,
  direction: row => tdPositionDirectionText(row.direction),
  volume: row => String(row.volume),
  today: row => String(row.today_volume),
  yesterday: row => String(row.yd_volume),
  frozen: row => String(row.frozen_volume),
  price: row => formatTdPrice(row.price, row.price_decimals),
}

/** CSV 列 = 表格可见列（标签直接取 COLUMNS，不写第二份中文表头） */
const EXPORT_COLUMNS: readonly ExportColumn<TdPositionRow>[] =
  exportColumnsFromTable(COLUMNS, EXPORT_CELLS)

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
      throw new Error(TD_DEGRADED_REASON_TEXT[response.reason] ?? '未知原因')
    }
    return response
  }, ctx)
}

const {
  exporting, collectedRows, errorText, canExport,
  startExport, cancelExport, copyRows,
} = useTableExport<TdPositionRow>({
  tabLabel: '持仓',
  tradingDay: () => props.date,
  columns: () => EXPORT_COLUMNS,
  collect: collectPositionsForExport,
})

onMounted(() => {
  // 页面在 ready 后才挂载本组件，props 已就位；重新武装降级重试定时器（卸载只停流量）
  retryTimer.reset()
  void loadRows(true)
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
  <div class="td-positions">
    <div class="td-positions__toolbar">
      <div class="td-positions__toolbar-left">
        <span class="td-positions__meta">
          <template v-if="date">交易日 {{ formatTradingDay(date) }}</template>
          <template v-else>未选择交易日</template>
          <template v-if="rows.length > 0"> · 显示 {{ rows.length }} 条</template>
        </span>
        <span v-if="loading" class="td-positions__loading">加载中...</span>
      </div>
      <div class="td-positions__toolbar-right">
        <TdExportToolbar
          :exporting="exporting"
          :exported-rows="collectedRows"
          :error-text="errorText"
          :selected-count="selectedRows.length"
          :export-disabled="!canExport"
          @export="startExport"
          @cancel="cancelExport"
          @copy-selected="copyRows(selectedRows)"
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

    <div class="td-positions__table">
      <div class="td-positions__header">
        <span class="td-position__col td-position__col--select">
          <input
            type="checkbox"
            :checked="allSelected"
            :disabled="rows.length === 0"
            aria-label="全选已加载的持仓行"
            data-test="td-positions-select-all"
            @change="toggleSelectAll"
          >
        </span>
        <span
          v-for="column in COLUMNS"
          :key="column.key"
          :class="column.className"
        >{{ column.label }}</span>
      </div>

      <div class="td-positions__body">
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
        <RecycleScroller
          v-else-if="rows.length > 0"
          class="td-positions__scroller"
          :items="rows"
          :item-size="36"
          :key-field="positionKey"
        >
          <template #default="{ item }">
            <!-- 历史视图行是只读的（ADR 0079 决策 4：不接 WS，无行内操作） -->
            <div class="td-position" :data-position-key="positionKey(item)">
              <span class="td-position__col td-position__col--select">
                <input
                  type="checkbox"
                  :checked="selectedKeys.has(positionKey(item))"
                  :aria-label="`选择持仓 ${positionKey(item)}`"
                  data-test="td-position-select"
                  @change="toggleRowSelection(item)"
                >
              </span>
              <span
                class="td-position__col td-position__col--account"
                :title="`${item.account_id} · 数据日期 ${formatTdDate(item.date)}`"
              >{{ accountLabel(item.account_id) }}</span>
              <span
                class="td-position__col td-position__col--instrument"
                :title="`${item.instrument_id} · ${item.exchange_id}`"
              >{{ item.instrument_id }}</span>
              <span class="td-position__col td-position__col--exchange">{{ item.exchange_id }}</span>
              <span :class="directionClass(item.direction)">{{ tdPositionDirectionText(item.direction) }}</span>
              <span class="td-position__col td-position__col--volume">{{ item.volume }}</span>
              <!-- 今仓/昨仓直接展示行内字段：不得用 总持仓 − 昨仓 之类的推导（口径来自柜台） -->
              <span class="td-position__col td-position__col--volume">{{ item.today_volume }}</span>
              <span class="td-position__col td-position__col--volume">{{ item.yd_volume }}</span>
              <span class="td-position__col td-position__col--volume">{{ item.frozen_volume }}</span>
              <span class="td-position__col td-position__col--price">{{ formatTdPrice(item.price, item.price_decimals) }}</span>
            </div>
          </template>
        </RecycleScroller>
      </div>
    </div>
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

.td-positions__meta {
  font-size: var(--body-sm-font-size);
  color: var(--text-secondary);
  font-variant-numeric: tabular-nums;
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

.td-position__col {
  overflow: hidden;
  text-overflow: ellipsis;
}

/* 行选择列（#740）：只放一个复选框，固定窄宽（与表头同一类，保证列对齐） */
.td-position__col--select { flex: 0 0 24px; display: flex; align-items: center; }

.td-position__col--account { flex: 0 0 120px; }
.td-position__col--instrument { flex: 0 0 100px; }
.td-position__col--exchange { flex: 0 0 72px; color: var(--text-secondary); }
.td-position__col--direction { flex: 0 0 48px; }
.td-position__col--volume { flex: 0 0 72px; text-align: right; }
.td-position__col--price { flex: 0 0 96px; text-align: right; }

.td-position__direction--long { color: var(--status-success-default); }
.td-position__direction--short { color: var(--status-error-default); }

.td-positions__empty {
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  height: 100%;
  gap: var(--spacer-4);
  text-align: center;
  color: var(--text-tertiary);
}
</style>
