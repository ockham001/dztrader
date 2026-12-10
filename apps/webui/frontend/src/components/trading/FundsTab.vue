<script setup lang="ts">
/**
 * 资金 tab（#738；历史直查）。
 *
 * 按选中交易日直查 `GET /api/td/trading_accounts?date=...`（契约 rest §2.9.1/§2.9.2/§2.9.4），
 * **每账户一行**；历史口径下服务端只返回该日有资金行的账户（不生成 `has_data:false` 占位行），
 * 行 `date` = 请求日。资金格式化一律复用 `composables/tdFundView`（`formatTdMoney` /
 * `formatDepositWithdraw`）：`null` 与 `has_data:false` 显示占位而不是 0，绝不用 0 冒充
 * 「无数据」（契约 webui-ws §5 第 13 条）。
 *
 * ## 为什么不用 `createTdListStore`
 *
 * 与 `stores/tdTradingAccounts.ts` 文件头同一条理由：资金端点**不分页**（`next_cursor` 恒
 * null，`limit`/`cursor` 被忽略），资金行**没有 `sort_key`**，且是绝对态（丢一行 = 向用户
 * 宣告一个并不存在的账户）。因此这里是组件局部的历史查询状态：单请求基线 + 请求代次守卫 +
 * 降级退避；筛选交互复用 `composables/tdListTab`。
 *
 * ## 「刷新资金」按钮（契约 rest §2.9.11，ADR 0079 决策 4）
 *
 * 历史视图不接 WS，所以刷新是 **fire-and-forget**：写端点只表示帧已入事件通道，不聚合
 * pending、不自动重拉（不得再调读端点、不得起定时器/轮询）——回执只告诉用户「已请求」，
 * 由用户自行等待数秒后手动点「刷新」。按钮**仅当选中日 = 今天**时可用：看历史日期时展示的
 * 是已入库快照，刷新它没有意义（会把今天的数据写进今天，历史行不会变）。
 */
import { computed, onMounted, onUnmounted, ref, watch } from 'vue'
import Icon from '@/components/shared/Icon.vue'
import { formatTradingDay } from '@/components/trading/TradingDaySelect.vue'
import TdExportToolbar from '@/components/trading/TdExportToolbar.vue'
import { createTdHistoryListFilter } from './PositionsTab.vue'
import { tdApi } from '@/api/td'
import type { TdHistoryAccountEntry } from '@/api/td'
import {
  TD_DEGRADED_REASON_TEXT,
  createTdRetryTimer,
  tdDegradedText,
} from '@/composables/tdListStore'
import { collectPagedRows, exportColumnsFromTable, useTableExport } from '@/composables/tableExport'
import type { ExportColumn, ExportRunContext } from '@/composables/tableExport'
import { TD_UNAVAILABLE_TEXT } from '@/composables/tdOrderView'
import { formatDepositWithdraw, formatTdMoney } from '@/composables/tdFundView'
import { formatTdDate } from '@/composables/tdPositionView'
import {
  isTdListAccountSelected,
  isTdListLastSelectedAccount,
  refreshTdList,
  tdListAccountOptions,
  tdListFilterLabel,
  toggleTdListAccount,
} from '@/composables/tdListTab'
import type { TdListColumn } from '@/composables/tdListTab'
import type { TdDegradedReason, TdTradingAccountRow } from '@/types/api'

/** 页面下发的查询作用域与展示元信息（与委托/成交 tab 同形，#737；#738 追加「今天」） */
const props = defineProps<{
  date: string
  accountOptions: string[]
  accountMeta: TdHistoryAccountEntry[]
  /** 当前交易日（历史端点 `trading_day`）；null = 无在线账户 */
  today: string | null
}>()

// ===== 数据状态 =====

/** 资金行（一行 = 一个账户；服务端 `account_id` 升序） */
const rows = ref<TdTradingAccountRow[]>([])
/** 加载中 */
const loading = ref(false)
/** HTTP/网络错误文案（非 null = 请求失败态；与降级区分） */
const error = ref<string | null>(null)
/** 交易库是否可读（false = 降级：200 + available:false，不是 HTTP 错误） */
const available = ref(true)
/** 降级原因（文案由 `tdDegradedText` 统一给出） */
const degradedReason = ref<TdDegradedReason | null>(null)

// ===== 账户筛选 =====

const accountFilter = ref<Set<string>>(new Set())
const filterTouched = ref(false)
const filterOpen = ref(false)

/** 历史账户元信息索引（展示名回落 + 已删除标记） */
const accountMetaById = computed<Map<string, TdHistoryAccountEntry>>(
  () => new Map(props.accountMeta.map(entry => [entry.account_id, entry])),
)

/** 账户是否已删除（不在账户注册表 = 已删除；历史行仍可查询） */
function isDeletedAccount(account: string): boolean {
  return accountMetaById.value.get(account)?.deleted === true
}

/** 账户展示名：`account_name`（空则由 `account_id` 回落） */
function accountLabel(account: string): string {
  return accountMetaById.value.get(account)?.account_name || account
}

/** 请求用的账户过滤：全选时 undefined（契约 rest §2.9.2 缺省 = 该日全部账户） */
function accountsParam(): string[] | undefined {
  return filterStore.allAccountsSelected ? undefined : filterStore.effectiveAccounts
}

// ===== 加载（单请求基线，端点不分页）=====

/** 请求代次：切日期/切筛选并发时，旧响应不得覆盖新作用域 */
let requestSeq = 0
/** 卸载后不再写状态/不再重试 */
let disposed = false
/** 降级/失败重试定时器（与委托/成交共用唯一实现，退避口径一致） */
const retryTimer = createTdRetryTimer()
let retryAttempt = 0

function scheduleRetry(): void {
  if (disposed) return
  retryTimer.schedule(retryAttempt, () => {
    void loadRows(true)
  })
  retryAttempt += 1
}

/** 拉基线（历史口径带 `date`；降级/失败不伪造空态） */
async function loadRows(reset: boolean): Promise<void> {
  if (disposed) return
  const seq = ++requestSeq
  if (reset) rows.value = []
  loading.value = true
  try {
    const response = await tdApi.getTradingAccounts({
      date: props.date,
      accounts: accountsParam(),
    })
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
    retryAttempt = 0
    retryTimer.clear()
    rows.value = response.items
  } catch (e) {
    if (disposed || seq !== requestSeq) return
    error.value = e instanceof Error ? e.message : String(e)
    scheduleRetry()
  } finally {
    if (!disposed && seq === requestSeq) loading.value = false
  }
}

/** 重拉当前作用域（切日期 / 切筛选 / 手动刷新共用的同一入口） */
function reload(): Promise<void> {
  // 作用域/筛选变了，旧选择不再可信（#740：复制选中行只作用于当前已加载行）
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

const filterAccountOptions = computed<string[]>(() => tdListAccountOptions(filterStore))
const filterLabel = computed<string>(() => tdListFilterLabel(filterStore))

function isAccountSelected(account: string): boolean {
  return isTdListAccountSelected(filterStore, account)
}

function isLastSelectedAccount(account: string): boolean {
  return isTdListLastSelectedAccount(filterStore, account)
}

function toggleAccount(account: string): void {
  clearSelection()
  toggleTdListAccount(filterStore, account)
}

function selectAll(): void {
  clearSelection()
  void filterStore.selectAllAccounts()
}

/** 手动刷新列表：从首页重拉（与切日期/切筛选同一路径） */
function refresh(): void {
  clearSelection()
  refreshTdList(filterStore)
}

// ===== 「刷新资金」：fire-and-forget（契约 rest §2.9.11）=====

/** 是否可刷新：只有「选中日 = 今天」才有意义（历史日期展示的是已入库快照） */
const refreshAvailable = computed<boolean>(
  () => props.today !== null && props.date === props.today)

/** 可用态说明：不自动重拉，用户自行等待后手动刷新 */
const REFRESH_TITLE = '请求所有在线账户各查询一次资金，不自动刷新列表，请稍等几秒后重新查询'
/** 历史日期禁用说明 */
const REFRESH_HISTORY_TITLE = '仅可刷新当前交易日；历史日期展示的是已入库快照'

/** 按钮 title：可用态说明「请求一次」与「不自动重拉」；历史日期说明为什么禁用 */
const refreshTitle = computed<string>(
  () => (refreshAvailable.value ? REFRESH_TITLE : REFRESH_HISTORY_TITLE))

/** 请求中（只为防重复点击，**不是** pending 聚合语义） */
const refreshing = ref(false)
/** 成功回执文案（契约 §2.9.11 的计数口径：已请求 / 已跳过 / 部分失败） */
const receipt = ref<string | null>(null)
/** 刷新请求失败文案（仅 HTTP/网络错误；不自动重试） */
const refreshError = ref<string | null>(null)

/**
 * 请求全部在线账户刷新资金：**fire-and-forget**。
 *
 * 响应只表示帧已写入事件通道，**不聚合 pending、不自动重拉**（不得再调 `getTradingAccounts`、
 * 不得起定时器/轮询）——生效信号是各账户的 WS `td_trading_account` 新 `seq`，而本页不接 WS。
 */
async function handleRefreshAll(): Promise<void> {
  if (!refreshAvailable.value || refreshing.value) return
  // 请求只表示帧已入通道、不会自动重拉：列表还是上一份快照，选择先清空（#740）
  clearSelection()
  refreshing.value = true
  receipt.value = null
  refreshError.value = null
  try {
    const response = await tdApi.refreshAllTradingAccounts()
    const failed = response.failed ?? 0
    receipt.value = `已请求 ${response.requested} 个在线账户刷新资金，${response.skipped} 个离线已跳过`
      + (failed > 0 ? `，其中 ${failed} 个账户写帧失败` : '')
  } catch (e) {
    refreshError.value = `刷新资金请求失败：${e instanceof Error ? e.message : String(e)}`
  } finally {
    refreshing.value = false
  }
}

// ===== 展示（资金格式化纯函数唯一实现在 tdFundView）=====

/** 降级提示文案（与委托/成交/持仓共用唯一文案来源） */
const degradedText = computed<string>(() => tdDegradedText(degradedReason.value))
/** 空态语义：**成功**读到基线且没有资金行（降级/失败都不是空态） */
const isEmpty = computed<boolean>(
  () => available.value && error.value === null && rows.value.length === 0)

/**
 * 金额单元格：`has_data:false` 是「无资金记录」，整行金额都显示占位——
 * 即便服务端异常给了数值也不展示（不能把无记录行的残留字段当资金事实）。
 */
function fundMoney(row: TdTradingAccountRow, value: number | null): string {
  return row.has_data ? formatTdMoney(value) : TD_UNAVAILABLE_TEXT
}

/** 出入金单元格（同上：无记录行整格占位） */
function fundFlow(row: TdTradingAccountRow): string {
  return row.has_data ? formatDepositWithdraw(row.deposit, row.withdraw) : TD_UNAVAILABLE_TEXT
}

/** 数据日期单元格：无记录行的 `date` 为 null → 占位（不猜测日期） */
function fundDate(row: TdTradingAccountRow): string {
  return row.has_data && row.date !== null ? formatTdDate(row.date) : TD_UNAVAILABLE_TEXT
}

/** 表格列（表头与行共用同一组类；列宽类必须一并给上，否则该列不参与 flex 定宽） */
const COLUMNS: TdListColumn[] = [
  { key: 'account', label: '账户', className: 'td-fund__col td-fund__col--account' },
  { key: 'balance', label: '权益', className: 'td-fund__col td-fund__col--money' },
  { key: 'available', label: '可用', className: 'td-fund__col td-fund__col--money' },
  { key: 'frozen', label: '冻结', className: 'td-fund__col td-fund__col--money' },
  { key: 'margin', label: '保证金', className: 'td-fund__col td-fund__col--money' },
  { key: 'commission', label: '手续费', className: 'td-fund__col td-fund__col--money' },
  { key: 'withdraw', label: '可取', className: 'td-fund__col td-fund__col--money' },
  { key: 'flow', label: '出入金', className: 'td-fund__col td-fund__col--flow' },
  { key: 'date', label: '数据日期', className: 'td-fund__col td-fund__col--date' },
]

// ===== 行选择（#740：「复制选中行」的数据来源；只作用于已加载行，不重新拉取）=====

/** 选中行的业务键（`account_id`）；只存 key 不存行对象——重拉后按当前行重新求交 */
const selectedKeys = ref<Set<string>>(new Set())

/** 已加载行是否全部选中（表头复选框的勾选态） */
const allSelected = computed<boolean>(() => (
  rows.value.length > 0 && rows.value.every(row => selectedKeys.value.has(row.account_id))
))

/** 当前选中的行（顺序跟随列表；行已不在列表里时自然剔除） */
const selectedRows = computed<TdTradingAccountRow[]>(() => (
  rows.value.filter(row => selectedKeys.value.has(row.account_id))
))

/** 切换单行选中 */
function toggleRowSelection(row: TdTradingAccountRow): void {
  const next = new Set(selectedKeys.value)
  if (next.has(row.account_id)) next.delete(row.account_id)
  else next.add(row.account_id)
  selectedKeys.value = next
}

/** 表头复选框：全选已加载行 / 取消全选 */
function toggleSelectAll(): void {
  selectedKeys.value = allSelected.value
    ? new Set()
    : new Set(rows.value.map(row => row.account_id))
}

/** 清空选择（作用域或筛选变化后旧选择不再可信） */
function clearSelection(): void {
  selectedKeys.value = new Set()
}

// ===== 导出 CSV（#740：通用 composable + 纯函数，五个 tab 共用唯一实现）=====

/**
 * 导出单元格取值：与行模板**同一组展示纯函数**（`has_data:false` 整行占位、无记录行日期占位；
 * 不在导出路径另写一套格式化）。
 */
const EXPORT_CELLS: Record<string, (row: TdTradingAccountRow) => string> = {
  account: row => accountLabel(row.account_id),
  balance: row => fundMoney(row, row.balance),
  available: row => fundMoney(row, row.available),
  frozen: row => fundMoney(row, row.frozen),
  margin: row => fundMoney(row, row.margin),
  commission: row => fundMoney(row, row.commission),
  withdraw: row => fundMoney(row, row.withdraw_quota),
  flow: row => fundFlow(row),
  date: row => fundDate(row),
}

/** CSV 列 = 表格可见列（标签直接取 COLUMNS，不写第二份中文表头） */
const EXPORT_COLUMNS: readonly ExportColumn<TdTradingAccountRow>[] =
  exportColumnsFromTable(COLUMNS, EXPORT_CELLS)

/**
 * 导出数据源：当前筛选条件（交易日 + 账户筛选）下的**全部资金行**。
 *
 * 资金端点**不分页**（`next_cursor` 恒 null，契约 rest §2.9.2），`collectPagedRows` 一页即全量；
 * 这里复用同一收集器只为与其它 tab 共用降级/取消/进度口径，不自写轨迹循环。
 */
function collectFundsForExport(ctx: ExportRunContext): Promise<readonly TdTradingAccountRow[]> {
  return collectPagedRows(async () => {
    const response = await tdApi.getTradingAccounts({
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
} = useTableExport<TdTradingAccountRow>({
  tabLabel: '资金',
  tradingDay: () => props.date,
  columns: () => EXPORT_COLUMNS,
  collect: collectFundsForExport,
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
 * 交易日 / 历史账户集变化 = 新查询作用域：丢弃本地行、按新作用域重拉。
 * 作用域变了，上一条刷新回执也不再代表当前视图，一并清掉。
 */
watch(
  () => [props.date, props.accountOptions] as const,
  () => {
    receipt.value = null
    refreshError.value = null
    void reload()
  },
)

// 筛选面板在无账户时没有内容可展示，自动收起（避免留一个空浮层）
watch(filterAccountOptions, options => {
  if (options.length === 0) filterOpen.value = false
})
</script>

<template>
  <div class="td-funds">
    <div class="td-funds__toolbar">
      <div class="td-funds__toolbar-left">
        <span class="td-funds__meta">
          <template v-if="date">交易日 {{ formatTradingDay(date) }}</template>
          <template v-else>未选择交易日</template>
          <template v-if="rows.length > 0"> · 显示 {{ rows.length }} 条</template>
        </span>
        <span v-if="loading" class="td-funds__loading">加载中...</span>
      </div>
      <div class="td-funds__toolbar-right">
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
        <div class="td-funds__filter">
          <button
            class="ds-btn ds-btn--secondary ds-btn--sm"
            type="button"
            :aria-expanded="filterOpen"
            aria-controls="td-fund-account-filter"
            @click="filterOpen = !filterOpen"
          >{{ filterLabel }}</button>
          <div v-if="filterOpen" id="td-fund-account-filter" class="td-funds__filter-panel">
            <div class="td-funds__filter-head">
              <span class="td-funds__filter-title">账户筛选</span>
              <button
                v-if="!filterStore.allAccountsSelected"
                class="ds-btn ds-btn--tertiary ds-btn--sm"
                type="button"
                @click="selectAll"
              >全选</button>
            </div>
            <p v-if="filterAccountOptions.length === 0" class="td-funds__filter-empty">暂无历史账户</p>
            <div v-else data-test="td-fund-account-filter" class="td-funds__filter-list">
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
                  class="td-funds__filter-label"
                  :class="{ 'td-funds__filter-label--deleted': isDeletedAccount(account) }"
                >{{ accountLabel(account) }}<span
                  v-if="isDeletedAccount(account)"
                  class="ds-tag td-funds__deleted-badge"
                  data-test="td-account-deleted-badge"
                >已删除</span></span>
              </label>
            </div>
          </div>
        </div>
        <button
          class="ds-btn ds-btn--secondary ds-btn--sm"
          type="button"
          data-test="td-funds-refresh"
          :disabled="loading"
          @click="refresh"
        >刷新</button>
        <!-- 刷新全部在线账户：fire-and-forget，不自动重拉（契约 rest §2.9.11） -->
        <button
          class="ds-btn ds-btn--secondary ds-btn--sm"
          type="button"
          data-test="td-refresh-all"
          :disabled="!refreshAvailable || refreshing"
          :title="refreshTitle"
          @click="handleRefreshAll"
        >刷新资金</button>
      </div>
    </div>

    <!-- 降级提示条（契约 webui-ws §5 第 13 条：统一提示 + 自动退避重试，不用 0 冒充数据） -->
    <div
      v-if="!available"
      class="td-funds__degraded"
      role="status"
      data-test="td-degraded-banner"
    >
      <Icon name="Tips" :size="14" />
      <span>{{ degradedText }}</span>
    </div>

    <div v-if="error" class="td-funds__error" role="alert">{{ error }}</div>

    <!-- 刷新回执 / 失败提示：只表示「帧已写入事件通道」，不承诺数据已更新 -->
    <div
      v-if="receipt !== null"
      class="td-funds__receipt"
      role="status"
      data-test="td-refresh-receipt"
    >{{ receipt }}</div>
    <div
      v-if="refreshError !== null"
      class="td-funds__error"
      role="alert"
      data-test="td-refresh-error"
    >{{ refreshError }}</div>

    <div class="td-funds__table">
      <div class="td-funds__header">
        <span class="td-fund__col td-fund__col--select">
          <input
            type="checkbox"
            :checked="allSelected"
            :disabled="rows.length === 0"
            aria-label="全选已加载的资金行"
            data-test="td-funds-select-all"
            @change="toggleSelectAll"
          >
        </span>
        <span
          v-for="column in COLUMNS"
          :key="column.key"
          :class="column.className"
        >{{ column.label }}</span>
      </div>

      <div class="td-funds__body">
        <div v-if="loading && rows.length === 0" class="td-funds__empty">
          <p class="ds-empty__desc">加载中...</p>
        </div>
        <div v-else-if="isEmpty" class="td-funds__empty" data-test="td-funds-empty">
          <div class="ds-empty__icon"><Icon name="Bar-list" :size="20" /></div>
          <p class="ds-empty__title">
            {{ accountOptions.length === 0 ? '暂无历史账户' : '该交易日暂无资金数据' }}
          </p>
          <p class="ds-empty__desc">
            {{ accountOptions.length === 0
              ? '交易库中没有该交易日的账户记录'
              : '该交易日还没有资金快照' }}
          </p>
        </div>
        <div v-else-if="rows.length > 0" class="td-funds__list">
          <div
            v-for="row in rows"
            :key="row.account_id"
            class="td-fund"
            :data-account-id="row.account_id"
            :title="row.has_data ? undefined : '该账户无资金记录'"
          >
            <span class="td-fund__col td-fund__col--select">
              <input
                type="checkbox"
                :checked="selectedKeys.has(row.account_id)"
                :aria-label="`选择资金行 ${accountLabel(row.account_id)}`"
                data-test="td-fund-select"
                @change="toggleRowSelection(row)"
              >
            </span>
            <span class="td-fund__col td-fund__col--account" :title="row.account_id">{{ accountLabel(row.account_id) }}</span>
            <span class="td-fund__col td-fund__col--money">{{ fundMoney(row, row.balance) }}</span>
            <span class="td-fund__col td-fund__col--money">{{ fundMoney(row, row.available) }}</span>
            <span class="td-fund__col td-fund__col--money">{{ fundMoney(row, row.frozen) }}</span>
            <span class="td-fund__col td-fund__col--money">{{ fundMoney(row, row.margin) }}</span>
            <span class="td-fund__col td-fund__col--money">{{ fundMoney(row, row.commission) }}</span>
            <span class="td-fund__col td-fund__col--money">{{ fundMoney(row, row.withdraw_quota) }}</span>
            <span class="td-fund__col td-fund__col--flow">{{ fundFlow(row) }}</span>
            <span class="td-fund__col td-fund__col--date">{{ fundDate(row) }}</span>
          </div>
        </div>
      </div>
    </div>
  </div>
</template>

<style scoped>
.td-funds {
  position: relative;
  display: flex;
  flex-direction: column;
  min-height: 0;
  height: 100%;
  gap: var(--spacer-8);
}

.td-funds__toolbar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  flex-wrap: wrap;
}

.td-funds__toolbar-left,
.td-funds__toolbar-right {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
}

.td-funds__meta {
  font-size: var(--body-sm-font-size);
  color: var(--text-secondary);
  font-variant-numeric: tabular-nums;
}

.td-funds__loading {
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}

.td-funds__filter {
  position: relative;
}

.td-funds__filter-panel {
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

.td-funds__filter-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  margin-bottom: var(--spacer-4);
}

.td-funds__filter-title {
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}

.td-funds__filter-list {
  display: flex;
  flex-direction: column;
}

.td-funds__filter-label {
  font-size: var(--body-sm-font-size);
  color: var(--text-default);
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

/* 已删除账户：标灰但仍可勾选查询（历史数据必须可回看） */
.td-funds__filter-label--deleted {
  color: var(--text-tertiary);
}

.td-funds__deleted-badge {
  margin-left: var(--spacer-4);
  padding: 0 var(--spacer-4);
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}

.td-funds__filter-empty {
  margin: 0;
  padding: var(--spacer-8) 0;
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

.td-funds__degraded {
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

/* 刷新回执：中性色（成功回执不是告警，也不代表数据已更新） */
.td-funds__receipt {
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
  background: var(--bg-base-secondary);
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
}

.td-funds__error {
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--status-error-default);
  border-radius: var(--radius-8);
  background: var(--status-error-surface-l1);
  color: var(--status-error-default);
  font-size: var(--body-sm-font-size);
}

.td-funds__table {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
  overflow: hidden;
}

.td-funds__header,
.td-fund {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: 0 var(--spacer-12);
  white-space: nowrap;
}

.td-funds__header {
  height: 32px;
  flex-shrink: 0;
  border-bottom: 1px solid var(--border-neutral-l1);
  background: var(--bg-base-secondary);
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
  font-weight: var(--font-weight-medium);
}

.td-funds__body {
  flex: 1;
  min-height: 0;
  overflow-y: auto;
}

.td-fund {
  height: 36px;
  font-size: var(--body-sm-font-size);
  color: var(--text-default);
  font-variant-numeric: tabular-nums;
}

.td-fund:hover {
  background: var(--bg-overlay-l1);
}

.td-fund__col {
  overflow: hidden;
  text-overflow: ellipsis;
}

/* 行选择列（#740）：只放一个复选框，固定窄宽（与表头同一类，保证列对齐） */
.td-fund__col--select { flex: 0 0 24px; display: flex; align-items: center; }

.td-fund__col--account { flex: 0 0 120px; }
.td-fund__col--money { flex: 0 0 110px; text-align: right; }
.td-fund__col--flow { flex: 0 0 140px; text-align: right; }
.td-fund__col--date { flex: 0 0 96px; color: var(--text-secondary); }

.td-funds__empty {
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
