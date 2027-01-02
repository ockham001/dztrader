<script setup lang="ts">
/**
 * 交易数据页（#246/#247/#248；#737 起为**历史直查入口**）。
 *
 * ## 页面口径（#737，ADR 0079 决策 3/4/6；#738 追加持仓/资金 tab；#739 追加结算单 tab；
 * #935 追加转账流水 tab）
 *
 * 先并行拉「有数据的交易日」与「交易库中出现过的账户」，默认选中最近一个有数据的交易日；
 * 各 tab 按选中交易日 + 账户集走 REST 直查（tab 内是组件局部历史查询状态，不接 WS）。
 * 实时成交/委托只推给仪表盘，不再喂本页。
 *
 * 三个页面级状态各有独立语义，不能互相冒充：
 * - **降级**（历史端点 `available:false`）：交易库/账户注册表不可读，给提示 + 重试；
 * - **错误**（HTTP/网络失败）：给错误文案 + 重试；
 * - **空态**（`days` 为空但库可读）：「交易库暂无历史数据」，**不挂 tab**。
 *
 * ## 统计条
 *
 * StatsBar 只在「选中日期 = 当前交易日」时渲染：统计端点没有 `date` 参数、口径固定为
 * 「当前交易日 + 全部在线账户」，历史日显示今日统计会误导（#737 设计 §3.3）。
 *
 * 同一个「当前交易日」事实也下发给各 tab（`today`）：资金 tab 的「刷新资金」只在
 * 「选中日期 = 今天」时可用（#738，契约 rest §2.9.11）。
 *
 * ## tab 结构
 *
 * `TAB_DEFS` 数组是唯一出口：新增 tab 只往数组加一项，不用改按钮/面板两处结构
 * （#738 的持仓/资金 tab、#739 的结算单 tab 即按此追加）。`v-show` 保留（切换 tab 不销毁
 * 面板，保留滚动位置与
 * store 窗口）。
 */
import { computed, onBeforeUnmount, onMounted, ref } from 'vue'
import type { Component } from 'vue'
import Icon from '@/components/shared/Icon.vue'
import Tabs from '@/components/shared/Tabs.vue'
import FundsTab from '@/components/trading/FundsTab.vue'
import OrdersTab from '@/components/trading/OrdersTab.vue'
import PositionsTab from '@/components/trading/PositionsTab.vue'
import SettlementTab from '@/components/trading/SettlementTab.vue'
import StatsBar from '@/components/trading/StatsBar.vue'
import TradesTab from '@/components/trading/TradesTab.vue'
import TransfersTab from '@/components/trading/TransfersTab.vue'
import TradingDaySelect from '@/components/trading/TradingDaySelect.vue'
import { tdApi } from '@/api/td'
import type { TdHistoryAccountEntry } from '@/api/td'
import { TD_DEGRADED_REASON_TEXT } from '@/composables/tdListStore'
import { registerDataRecoverySource } from '@/composables/dataRecovery'
import { useTdAccountsStore } from '@/stores/tdAccounts'

/** 历史端点降级原因文案（五码 + 账户注册表未装配；`no_gateway_snapshot` 只在 accounts 出现） */
const HISTORY_DEGRADED_TEXT: Record<string, string> = {
  ...TD_DEGRADED_REASON_TEXT,
  no_gateway_snapshot: '账户注册表尚未就绪',
}

/** 降级文案（未知 code 也给出可读兜底，不把机器码直接丢给用户） */
function historyDegradedText(reason: string): string {
  const detail = HISTORY_DEGRADED_TEXT[reason] ?? '未知原因'
  return `交易历史暂不可用（${detail}）`
}

/**
 * 账户注册表（展示名来源之一，ADR 0056 决策 9）：委托/成交的账户列与筛选面板里
 * **未删除**账户的名字按 `account_id` 现查 `account_name`（改名即时生效）。
 * 已删除账户不在注册表里，展示名回落历史端点的 `account_name`/`account_id`（见各 tab）。
 */
const tdAccounts = useTdAccountsStore()

// ===== 历史数据 bootstrap（#737）=====

/** 库中有数据的交易日（降序，服务端顺序即选择器顺序） */
const historyDays = ref<string[]>([])
/** 交易库中出现过的账户（含已删除；筛选项 + 展示名元信息来源） */
const historyAccounts = ref<TdHistoryAccountEntry[]>([])
/** 选中交易日 YYYYMMDD；null = 尚未选中（加载中/降级/无数据） */
const selectedDate = ref<string | null>(null)
/** 当前交易日（历史端点的 `trading_day`；null = 无在线账户）：统计条门控用 */
const currentTradingDay = ref<string | null>(null)
/** bootstrap 进行中 */
const loadingHistory = ref(true)
/** 降级文案（非 null = 页面级降级态，不挂 tab） */
const degradedText = ref<string | null>(null)
/** HTTP/网络错误文案（非 null = 页面级错误态，不挂 tab） */
const historyError = ref<string | null>(null)
/** 是否已发起过历史 bootstrap（#1235 重连恢复判定：首次加载失败也算） */
const historyInitialized = ref(false)

/** 页面就绪：可挂载交易日选择器与列表 tab */
const ready = computed<boolean>(() => (
  !loadingHistory.value
  && degradedText.value === null
  && historyError.value === null
  && historyDays.value.length > 0
  && selectedDate.value !== null
))

/**
 * 统计条是否渲染：只在「选中日期 = 当前交易日」时（统计端点无 date 参数，#737 设计 §3.3）。
 * `currentTradingDay` 为 null（无在线账户）时同样不渲染——没有「今日统计」可言。
 */
const statsVisible = computed<boolean>(() => (
  currentTradingDay.value !== null && selectedDate.value === currentTradingDay.value
))

/** 历史 bootstrap 取数结果（#1235：loadHistory 与重连静默刷新共用同一份取数与判定） */
type HistoryBootstrapResult =
  | { status: 'ok'; tradingDay: string | null; days: string[]; accounts: TdHistoryAccountEntry[] }
  | { status: 'degraded'; text: string; tradingDay?: string | null; days?: string[] }
  | { status: 'error'; text: string }

/**
 * 取历史 bootstrap 两个端点（`Promise.all`——日期选择器与账户筛选项是同一屏的两块事实，
 * 分两轮到达会闪）。`available:false` 是**降级**（200 信封，不是 HTTP 错误），与 HTTP/网络
 * 失败分开返回；成功时不在这里写页面状态（由调用方决定何时应用）。
 */
async function fetchHistoryBootstrap(): Promise<HistoryBootstrapResult> {
  try {
    const [daysResponse, accountsResponse] = await Promise.all([
      tdApi.getHistoryDays(),
      tdApi.getHistoryAccounts(),
    ])
    if (daysResponse.available === false) {
      return { status: 'degraded', text: historyDegradedText(daysResponse.reason) }
    }
    if (accountsResponse.available === false) {
      // 注册表不可用时 `deleted` 不可信（契约 rest §2.9.16）：整体降级，不伪造账户列表。
      // 与既有 loadHistory 行为一致：交易日端点已取到先写入，再整体呈现降级态。
      return {
        status: 'degraded',
        text: historyDegradedText(accountsResponse.reason),
        tradingDay: daysResponse.trading_day,
        days: daysResponse.days,
      }
    }
    return {
      status: 'ok',
      tradingDay: daysResponse.trading_day,
      days: daysResponse.days,
      accounts: accountsResponse.accounts,
    }
  } catch (e) {
    return { status: 'error', text: e instanceof Error ? e.message : String(e) }
  }
}

/** 应用成功的 bootstrap 结果（默认选最近一个交易日；旧选择仍有效时保留，不打断用户选择） */
function applyHistoryBootstrap(
  result: Extract<HistoryBootstrapResult, { status: 'ok' }>,
): void {
  currentTradingDay.value = result.tradingDay
  historyDays.value = result.days
  historyAccounts.value = result.accounts
  const previous = selectedDate.value
  selectedDate.value = previous !== null && result.days.includes(previous)
    ? previous
    : (result.days[0] ?? null)
}

/** 应用失败/降级结果（与既有 loadHistory 行为一致：降级只写页面级降级态，不清已取到的交易日） */
function applyHistoryFailure(
  result: Exclude<HistoryBootstrapResult, { status: 'ok' }>,
): void {
  if (result.status === 'degraded') {
    // 账户注册表不可用时交易日已取到（daysResponse 可用）：保持既有行为先写入再降级
    if (result.days !== undefined && result.tradingDay !== undefined) {
      currentTradingDay.value = result.tradingDay
      historyDays.value = result.days
    }
    degradedText.value = result.text
    return
  }
  historyError.value = result.text
}

/**
 * 拉历史 bootstrap（挂载 + 重试按钮共用）：
 * 置整页加载态（模板据此卸载/重挂 tab）；`available:false` 单独呈现降级 + 重试。
 */
async function loadHistory(): Promise<void> {
  historyInitialized.value = true
  loadingHistory.value = true
  degradedText.value = null
  historyError.value = null
  try {
    const result = await fetchHistoryBootstrap()
    if (result.status === 'ok') applyHistoryBootstrap(result)
    else applyHistoryFailure(result)
  } finally {
    loadingHistory.value = false
  }
}

/**
 * 重连静默刷新（#1235）：**不置 `loadingHistory`**（模板 `v-if="loadingHistory"` 会卸载全部
 * tab，重挂会重发各 tab 请求并丢本地状态）。成功时清旧错误并按与 loadHistory 相同的规则
 * 应用；页面此前已就绪而本次失败/降级时保留既有数据与 tabs（不回落整页错误/降级态，也不
 * 在请求在途期间先清错，避免降级态因旧数据尚在而短暂满足 ready 挂载 tab）；此前未就绪
 * （错误/降级/空态）则清旧错误后按既有页面级错误/降级态展示。
 */
async function refreshHistory(): Promise<void> {
  const wasReady = ready.value
  const result = await fetchHistoryBootstrap()
  if (result.status === 'ok') {
    degradedText.value = null
    historyError.value = null
    applyHistoryBootstrap(result)
    return
  }
  if (wasReady) return
  degradedText.value = null
  historyError.value = null
  applyHistoryFailure(result)
}

/** 日期选择器变更：只改页面状态，两个 tab 各自 watch props 后按新作用域重拉 */
function handleDateChange(value: string): void {
  selectedDate.value = value
}

/** 账户 id 全集（筛选项来源；传给两个 tab 的 props） */
const accountOptions = computed<string[]>(() => (
  historyAccounts.value.map(entry => entry.account_id)
))

/** 列表 tab 的共同 props（#737 查询作用域 + 展示元信息；#738 追加「今天」判定来源） */
const tabProps = computed<Record<string, unknown>>(() => ({
  date: selectedDate.value ?? '',
  accountOptions: accountOptions.value,
  accountMeta: historyAccounts.value,
  // 「今天」= 当前交易日（历史端点的 trading_day，与列表信封同口径；null = 无在线账户）。
  // 资金 tab 的「刷新资金」按钮只在「选中日期 = 今天」时可用（#738，契约 rest §2.9.11）。
  today: currentTradingDay.value,
}))

/** tab 定义（#738 接缝：新增 tab 只需往这个数组加一项） */
interface TradingDataTabDef {
  key: string
  label: string
  dataTest: string
  component: Component
  props: Record<string, unknown>
}

const TAB_DEFS = computed<TradingDataTabDef[]>(() => [
  {
    key: 'orders',
    label: '委托',
    dataTest: 'td-tab-orders',
    component: OrdersTab,
    props: tabProps.value,
  },
  {
    key: 'trades',
    label: '成交',
    dataTest: 'td-tab-trades',
    component: TradesTab,
    props: tabProps.value,
  },
  {
    key: 'positions',
    label: '持仓',
    dataTest: 'td-tab-positions',
    component: PositionsTab,
    props: tabProps.value,
  },
  {
    key: 'funds',
    label: '资金',
    dataTest: 'td-tab-funds',
    component: FundsTab,
    props: tabProps.value,
  },
  // #739：结算单（第 5 个 tab，追加在最后；每账户一份纯文本，tab 内自带单账户下拉）
  {
    key: 'settlements',
    label: '结算单',
    dataTest: 'td-tab-settlements',
    component: SettlementTab,
    props: tabProps.value,
  },
  // #935：转账流水（第 6 个 tab，追加在最后；纯 REST 直查 + 游标分页，不注册 WS）
  {
    key: 'transfers',
    label: '转账流水',
    dataTest: 'td-tab-transfers',
    component: TransfersTab,
    props: tabProps.value,
  },
])

/** 当前 tab（委托默认，design §4.1） */
const tab = ref<string>('orders')

/** 页签选项（#1378）：由 TAB_DEFS 派生，供共享 Tabs 使用；面板循环仍读 TAB_DEFS */
const TAB_OPTIONS = computed<ReadonlyArray<{ value: string; label: string; dataTest: string }>>(() => (
  TAB_DEFS.value.map(item => ({ value: item.key, label: item.label, dataTest: item.dataTest }))
))

/** 重连数据面恢复注销函数（#1235：离开页面后不再触发历史刷新） */
let disposeHistoryRecovery: (() => void) | null = null

onMounted(() => {
  // 重连数据面恢复（#1235 / ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条）：重拉历史 bootstrap。
  disposeHistoryRecovery = registerDataRecoverySource({
    id: 'trading-data-history',
    isInitialized: () => historyInitialized.value,
    refresh: () => refreshHistory(),
  })
  void loadHistory()
  void tdAccounts.init()
})
onBeforeUnmount(() => {
  disposeHistoryRecovery?.()
  disposeHistoryRecovery = null
  tdAccounts.dispose()
})
</script>

<template>
  <div class="trading-data-view">
    <div class="page-header">
      <div class="page-header__row">
        <h1 class="trading-data-view__title">交易数据</h1>
        <div v-if="ready" class="trading-data-view__day">
          <label class="trading-data-view__day-label" for="td-trading-day-select">交易日</label>
          <TradingDaySelect
            :days="historyDays"
            :model-value="selectedDate"
            @update:model-value="handleDateChange"
          />
        </div>
      </div>
    </div>

    <div
      v-if="loadingHistory"
      class="trading-data-view__status"
      data-test="td-history-loading"
    >加载中...</div>

    <!-- 降级（库/注册表不可读）：200 + available:false，给原因 + 重试；不挂 tab -->
    <div
      v-else-if="degradedText !== null"
      class="trading-data-view__degraded"
      role="status"
      data-test="td-history-degraded"
    >
      <Icon name="Tips" :size="14" />
      <span>{{ degradedText }}</span>
      <button
        class="ds-btn ds-btn--secondary ds-btn--sm"
        type="button"
        data-test="td-history-retry"
        @click="loadHistory"
      >重试</button>
    </div>

    <!-- HTTP/网络错误：与降级区分（错误是请求没拿到结论，降级是库不可读） -->
    <div
      v-else-if="historyError !== null"
      class="trading-data-view__error"
      role="alert"
      data-test="td-history-error"
    >
      <span>{{ historyError }}</span>
      <button
        class="ds-btn ds-btn--secondary ds-btn--sm"
        type="button"
        data-test="td-history-retry"
        @click="loadHistory"
      >重试</button>
    </div>

    <!-- 库可读但没有任何历史交易日：页面空态，不挂 tab（没有可查询的作用域） -->
    <div
      v-else-if="historyDays.length === 0"
      class="trading-data-view__empty ds-empty"
      data-test="td-history-empty"
    >
      <div class="ds-empty__icon"><Icon name="Bar-list" :size="20" /></div>
      <p class="ds-empty__title">交易库暂无历史数据</p>
      <p class="ds-empty__desc">登录交易账户并产生委托或成交后，这里会出现可查询的交易日</p>
    </div>

    <template v-else>
      <!-- 统计是「当前交易日 + 全部在线账户」口径（无 date 参数）：只在今日显示 -->
      <StatsBar v-if="statsVisible" class="trading-data-view__stats" />

      <Tabs
        v-model="tab"
        :items="TAB_OPTIONS"
        label="交易数据分区"
        class="trading-data-view__tabs"
      />

      <div class="trading-data-view__body">
        <div
          v-for="item in TAB_DEFS"
          :key="item.key"
          v-show="tab === item.key"
          class="trading-data-view__panel"
        >
          <component :is="item.component" v-bind="item.props" />
        </div>
      </div>
    </template>
  </div>
</template>

<style scoped>
.trading-data-view {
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

.page-header__row {
  display: flex;
  align-items: center;
  gap: var(--spacer-16);
  flex-wrap: wrap;
}

.trading-data-view__title {
  margin: 0;
  font-size: var(--heading-xl-font-size);
  line-height: var(--heading-xl-line-height);
  font-weight: var(--heading-xl-font-weight);
  color: var(--text-default);
}

/* 交易日选择器：标题右侧（与标题同一行，窄屏换行） */
.trading-data-view__day {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
}

.trading-data-view__day-label {
  font-size: var(--body-sm-font-size);
  color: var(--text-secondary);
}

.trading-data-view__status,
.trading-data-view__empty {
  color: var(--text-tertiary);
}

.trading-data-view__status {
  font-size: var(--body-sm-font-size);
}

/* 降级条与错误条：中性/告警两套语义，不互相冒充 */
.trading-data-view__degraded {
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

.trading-data-view__error {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--status-error-default);
  border-radius: var(--radius-8);
  background: var(--status-error-surface-l1);
  color: var(--status-error-default);
  font-size: var(--body-sm-font-size);
}

/* 统计条与 tab 栏之间的间距（tab 栏自带 marginBottom 到面板） */
.trading-data-view__stats {
  margin-bottom: var(--spacer-16);
}

.trading-data-view__tabs {
  margin-bottom: var(--spacer-16);
}

.trading-data-view__body {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
}

.trading-data-view__panel {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
}
</style>
