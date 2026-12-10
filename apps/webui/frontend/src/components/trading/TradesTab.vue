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
import { computed, onMounted, onUnmounted, reactive, ref, watch } from 'vue'
import { RecycleScroller } from 'vue-virtual-scroller'
import type { RecycleScrollerExposed } from 'vue-virtual-scroller'
import 'vue-virtual-scroller/dist/vue-virtual-scroller.css'
import Icon from '@/components/shared/Icon.vue'
import { formatTradingDay } from '@/components/trading/TradingDaySelect.vue'
import TdExportToolbar from '@/components/trading/TdExportToolbar.vue'
import { TD_TRADES_WINDOW_CAPACITY } from '@/stores/tdTrades'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { TD_DEGRADED_REASON_TEXT, createTdListStore } from '@/composables/tdListStore'
import type { TdListQuery, TdListResponse, TdListScope } from '@/composables/tdListStore'
import { collectPagedRows, exportColumnsFromTable, useTableExport } from '@/composables/tableExport'
import type { ExportColumn, ExportRunContext } from '@/composables/tableExport'
import type { TdHistoryAccountEntry } from '@/api/td'
import { tdApi } from '@/api/td'
import {
  formatTdPrice,
  formatTdTime,
  tdDirectionText,
  tdPositionEffectText,
} from '@/composables/tdOrderView'
import { tdTradeBusinessKey } from '@/composables/tdTradeView'
import {
  handleListUpdate,
  isTdListAccountSelected,
  isTdListLastSelectedAccount,
  jumpListToTop,
  refreshTdList,
  tdListAccountOptions,
  tdListFilterLabel,
  toggleTdListAccount,
} from '@/composables/tdListTab'
import type { TdListColumn } from '@/composables/tdListTab'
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
  fetch: (query: TdListQuery) =>
    tdApi.getTrades(query) as Promise<TdListResponse<TdTradeRow>>,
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
 * 方向单元格的类名（列宽类必须一并给上，否则该列不参与 flex 定宽、后面所有列都会错位）。
 * 买=成功色、卖=错误色，净/未知用中性色。
 */
function directionClass(direction: TdTradeRow['direction']): string {
  const base = 'td-trade__col td-trade__col--direction td-trade__direction'
  if (direction === 'Long') return `${base} td-trade__direction--long`
  if (direction === 'Short') return `${base} td-trade__direction--short`
  return base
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

/** 表格列宽：委托号/策略固定，其余按内容分配（表头与行共用同一组类） */
const COLUMNS: TdListColumn[] = [
  { key: 'time', label: '时间', className: 'td-trade__col td-trade__col--time' },
  { key: 'account', label: '账户', className: 'td-trade__col td-trade__col--account' },
  { key: 'instrument', label: '合约', className: 'td-trade__col td-trade__col--instrument' },
  { key: 'direction', label: '方向', className: 'td-trade__col td-trade__col--direction' },
  { key: 'effect', label: '开平', className: 'td-trade__col td-trade__col--effect' },
  { key: 'price', label: '成交价', className: 'td-trade__col td-trade__col--price' },
  { key: 'volume', label: '成交量', className: 'td-trade__col td-trade__col--volume' },
  { key: 'orderId', label: '委托号', className: 'td-trade__col td-trade__col--order-id' },
  { key: 'strategy', label: '策略', className: 'td-trade__col td-trade__col--strategy' },
]

// ===== 行选择（#740：「复制选中行」的数据来源；只作用于已加载行，不重新拉取）=====

/** 选中行的业务键（成交业务键）；只存 key 不存行对象——刷新/翻页后按当前窗口重新求交 */
const selectedKeys = ref<Set<string>>(new Set())

/** 已加载行是否全部选中（表头复选框的勾选态） */
const allSelected = computed<boolean>(() => (
  store.rows.length > 0 && store.rows.every(row => selectedKeys.value.has(tradeKey(row)))
))

/** 当前选中的行（顺序跟随列表；行已不在窗口内时自然剔除） */
const selectedRows = computed<TdTradeRow[]>(() => (
  store.rows.filter(row => selectedKeys.value.has(tradeKey(row)))
))

/** 切换单行选中 */
function toggleRowSelection(row: TdTradeRow): void {
  const next = new Set(selectedKeys.value)
  const key = tradeKey(row)
  if (next.has(key)) next.delete(key)
  else next.add(key)
  selectedKeys.value = next
}

/** 表头复选框：全选已加载行 / 取消全选 */
function toggleSelectAll(): void {
  selectedKeys.value = allSelected.value
    ? new Set()
    : new Set(store.rows.map(row => tradeKey(row)))
}

/** 清空选择（作用域或筛选变化后旧选择不再可信） */
function clearSelection(): void {
  selectedKeys.value = new Set()
}

// ===== 导出 CSV（#740：通用 composable + 纯函数，五个 tab 共用唯一实现）=====

/**
 * 导出单元格取值：与行模板**同一组展示纯函数**（价格按行内 `price_decimals`，不自行推断
 * 小数位；账户名走 `tdAccounts.displayName`，改名即时生效）。
 */
const EXPORT_CELLS: Record<string, (row: TdTradeRow) => string> = {
  time: row => formatTdTime(row.time),
  account: row => tdAccounts.displayName(row.account_id),
  instrument: row => row.instrument_id,
  direction: row => tdDirectionText(row.direction),
  effect: row => tdPositionEffectText(row.position_effect),
  price: row => formatTdPrice(row.price, row.price_decimals),
  volume: row => String(row.volume),
  orderId: row => String(row.order_id),
  strategy: row => row.strategy_id,
}

/** CSV 列 = 表格可见列（标签直接取 COLUMNS，不写第二份中文表头） */
const EXPORT_COLUMNS: readonly ExportColumn<TdTradeRow>[] =
  exportColumnsFromTable(COLUMNS, EXPORT_CELLS)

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
      throw new Error(TD_DEGRADED_REASON_TEXT[response.reason] ?? '未知原因')
    }
    return response
  }, ctx)
}

const {
  exporting, collectedRows, errorText, canExport,
  startExport, cancelExport, copyRows,
} = useTableExport<TdTradeRow>({
  tabLabel: '成交',
  tradingDay: () => props.date,
  columns: () => EXPORT_COLUMNS,
  collect: collectTradesForExport,
})

onMounted(() => {
  // 挂载即按当前作用域拉首屏（页面在 ready 后才挂载本组件，props 已就位）
  void store.init()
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

// 筛选面板在无账户时没有内容可展示，自动收起（避免留一个空浮层）
watch(filterAccountOptions, options => {
  if (options.length === 0) filterOpen.value = false
})
</script>

<template>
  <div class="td-trades">
    <div class="td-trades__toolbar">
      <div class="td-trades__toolbar-left">
        <span class="td-trades__meta">
          <template v-if="date">交易日 {{ formatTradingDay(date) }}</template>
          <template v-else>未选择交易日</template>
          <template v-if="store.rows.length > 0"> · 显示 {{ store.rows.length }} 条</template>
        </span>
        <span v-if="store.loading" class="td-trades__loading">加载中...</span>
      </div>
      <div class="td-trades__toolbar-right">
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

    <div class="td-trades__table">
      <div class="td-trades__header" data-test="td-trades-header">
        <span class="td-trade__col td-trade__col--select">
          <input
            type="checkbox"
            :checked="allSelected"
            :disabled="store.rows.length === 0"
            aria-label="全选已加载的成交行"
            data-test="td-trades-select-all"
            @change="toggleSelectAll"
          >
        </span>
        <span
          v-for="column in COLUMNS"
          :key="column.key"
          :class="column.className"
        >{{ column.label }}</span>
      </div>

      <div class="td-trades__body">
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
        <RecycleScroller
          v-else-if="store.rows.length > 0"
          ref="scroller"
          class="td-trades__scroller"
          :items="store.rows"
          :item-size="ROW_HEIGHT"
          :key-field="tradeKey"
          emit-update
          @update="handleUpdate"
        >
          <template #default="{ item }">
            <div class="td-trade" :data-trade-id="item.trade_id">
              <span class="td-trade__col td-trade__col--select">
                <input
                  type="checkbox"
                  :checked="selectedKeys.has(tradeKey(item))"
                  :aria-label="`选择成交 ${tradeKey(item)}`"
                  data-test="td-trade-select"
                  @change="toggleRowSelection(item)"
                >
              </span>
              <span class="td-trade__col td-trade__col--time">{{ formatTdTime(item.time) }}</span>
              <span class="td-trade__col td-trade__col--account" :title="item.account_id">{{ tdAccounts.displayName(item.account_id) }}</span>
              <span class="td-trade__col td-trade__col--instrument" :title="`${item.instrument_id} · ${item.exchange_id}`">{{ item.instrument_id }}</span>
              <span :class="directionClass(item.direction)">{{ tdDirectionText(item.direction) }}</span>
              <span class="td-trade__col td-trade__col--effect">{{ tdPositionEffectText(item.position_effect) }}</span>
              <span class="td-trade__col td-trade__col--price">{{ formatTdPrice(item.price, item.price_decimals) }}</span>
              <span class="td-trade__col td-trade__col--volume">{{ item.volume }}</span>
              <span class="td-trade__col td-trade__col--order-id">{{ item.order_id }}</span>
              <span class="td-trade__col td-trade__col--strategy" :title="item.strategy_id">{{ item.strategy_id }}</span>
            </div>
          </template>
        </RecycleScroller>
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

.td-trades__meta {
  font-size: var(--body-sm-font-size);
  color: var(--text-secondary);
  font-variant-numeric: tabular-nums;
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

.td-trade__col {
  overflow: hidden;
  text-overflow: ellipsis;
}

/* 行选择列（#740）：只放一个复选框，固定窄宽（与表头同一类，保证列对齐） */
.td-trade__col--select { flex: 0 0 24px; display: flex; align-items: center; }

.td-trade__col--time { flex: 0 0 72px; color: var(--text-secondary); }
.td-trade__col--account { flex: 0 0 110px; }
.td-trade__col--instrument { flex: 0 0 100px; }
.td-trade__col--direction { flex: 0 0 48px; }
.td-trade__col--effect { flex: 0 0 56px; }
.td-trade__col--price { flex: 0 0 96px; text-align: right; }
.td-trade__col--volume { flex: 0 0 64px; text-align: right; }
.td-trade__col--order-id { flex: 0 0 88px; color: var(--text-secondary); }
.td-trade__col--strategy { flex: 1 1 120px; color: var(--text-secondary); min-width: 80px; }

.td-trade__direction--long { color: var(--status-success-default); }
.td-trade__direction--short { color: var(--status-error-default); }

.td-trades__empty {
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  height: 100%;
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

.td-trades__bubble:hover {
  background: var(--bg-overlay-l1);
}
</style>
