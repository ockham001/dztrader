<script setup lang="ts">
/**
 * 委托 tab（#246；#737 起为**历史直查**列表）。
 *
 * 展示职责全部在组件局部的历史 store（`createTdListStore` 的实例，见下）与
 * `composables/tdOrderView`（合并/精度/排序都是纯函数或 store 状态）；交互逻辑（筛选/视口/
 * 预取/气泡）与成交 tab 共用 `composables/tdListTab`——两份 tab 只有「哪一份 store、哪几列」
 * 的差别。
 *
 * ## 数据来源（#737，ADR 0079 决策 3/4/6）
 *
 * 委托与成交 tab 全部走 **REST 直查历史交易日**：本组件**不实例化实时 store
 * （`stores/tdOrders`，只从它 import 窗口容量常量）、不注册任何 WS 订阅**。实时
 * `td_order_report` / `td_trade_report` 只喂仪表盘（wsHandlers 不变）；即便全局分发误投，
 * 本实例没有 `eventType`，`applyRowEvent` 也是 no-op。切换交易日 = 新查询作用域（丢游标从
 * 首页重拉，请求代次守卫防旧响应串数据）。
 *
 * 撤单（#556）：行上双击 = 打开撤单对话框（票面「双击语义在同一页面内必须唯一」——本页的
 * **成交** tab 双击不做任何事，因为成交是既成事实）。双击不可键盘化，因此同时提供
 * `tabindex` + Enter 等效与行内可发现的「撤单」按钮。打开状态与目标行解析在
 * `composables/useOrderCancelDialog`——与仪表盘的委托面板**共用同一份语义**。
 *
 * ## 撤单安全门控（#737）
 *
 * 撤单与批量撤单只作用于**当前会话的真实委托**（批量撤单端点只有账户/合约条件，撤的是
 * 会话内当前委托）。历史交易日的行只是库里的历史记录，**绝不可**在这里发起撤单——
 * 因此行级入口与批量撤单区仅在「选中日期 == 当前交易日」时出现。
 */
import { computed, onMounted, onUnmounted, reactive, ref, watch } from 'vue'
import { RecycleScroller } from 'vue-virtual-scroller'
import type { RecycleScrollerExposed } from 'vue-virtual-scroller'
import 'vue-virtual-scroller/dist/vue-virtual-scroller.css'
import Icon from '@/components/shared/Icon.vue'
import CancelOrderDialog from '@/components/trading/CancelOrderDialog.vue'
import { formatTradingDay } from '@/components/trading/TradingDaySelect.vue'
import { TD_ORDERS_WINDOW_CAPACITY } from '@/stores/tdOrders'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { batchCancelSummaryText, useBatchCancel } from '@/composables/useBatchCancel'
import { useOrderCancelDialog } from '@/composables/useOrderCancelDialog'
import {
  createTdListStore,
} from '@/composables/tdListStore'
import type { TdListQuery, TdListResponse, TdListScope } from '@/composables/tdListStore'
import type { TdHistoryAccountEntry } from '@/api/td'
import { tdApi } from '@/api/td'
import {
  formatTdAvgPrice,
  formatTdPrice,
  formatTdTime,
  tdDirectionText,
  tdOrderStatusText,
  tdPositionEffectText,
} from '@/composables/tdOrderView'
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
import type { TdOrderRow } from '@/types/api'

/**
 * 页面下发的查询作用域与展示元信息（#737）：
 * - `date`：选中交易日 YYYYMMDD（历史直查的查询作用域）；
 * - `accountOptions`：该记录库中出现过的账户 id 全集（筛选选项来源，含已删除账户）；
 * - `accountMeta`：账户元信息（展示名 + 已删除标记）；
 * - `today`：当前交易日（null = 无在线账户）；撤单/批量撤单仅在这一天可用。
 */
const props = defineProps<{
  date: string
  accountOptions: string[]
  accountMeta: TdHistoryAccountEntry[]
  today: string | null
}>()

/**
 * 历史列表实例（#737）：**组件局部**（不新建 store 文件、不进 `stores/**`）。
 *
 * - `eventType` 缺省 → 不消费任何 WS 事件（委托/成交 tab 全部 REST 直查）；
 * - `scope` 注入交易日与账户选项全集 → 历史口径不与在线集合求交（可查已删除账户）；
 * - `reactive()` 包一层让模板按 Pinia 形态自动解包 ref。
 */
const scope = ref<TdListScope>({ date: props.date, accounts: props.accountOptions })
const store = reactive(createTdListStore<TdOrderRow>({
  fetch: (query: TdListQuery) =>
    tdApi.getOrders(query) as Promise<TdListResponse<TdOrderRow>>,
  keyOf: row => row.order_id,
  capacity: TD_ORDERS_WINDOW_CAPACITY,
  scope,
}))

const scroller = ref<RecycleScrollerExposed<TdOrderRow> | null>(null)

/**
 * 撤单对话框（#556）：打开状态 + 目标行，以及**仅 admin** 的入口条件
 * （契约 rest §2.9.13 预检 1 是权威边界，服务端 403；这里只是界面层收敛）。
 *
 * `canCancel` 由 composable 提供而**不在本组件另写一份**：票面要求两个页面的委托行行为
 * 一致，条件本身也是行为的一部分——两份 `computed(() => authStore.isAdmin)` 各写一遍，
 * 某天只改一处就出现「仪表盘能撤、交易数据页不能」的错位。
 *
 * #737 再叠加「选中日期 = 当前交易日」：历史日期的行是库里的历史记录，撤单入口在那里
 * 只会对**今天的会话委托**生效（批量撤单更危险，它只看账户/合约条件）。
 */
const cancelDialog = useOrderCancelDialog()
const canCancel = computed<boolean>(() => (
  cancelDialog.canCancel.value && props.today !== null && props.date === props.today
))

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

/** 筛选面板里的账户选项（历史账户全集排序；#737 注入集合，不再依赖信封 online_accounts） */
const filterAccountOptions = computed<string[]>(() => tdListAccountOptions(store))

/** 按钮文案（空筛选 = 契约缺省语义「全部账户」） */
const filterLabel = computed<string>(() => tdListFilterLabel(store))

/** 账户是否被选中（未改过筛选时视为全选） */
function isAccountSelected(account: string): boolean {
  return isTdListAccountSelected(store, account)
}

/** 唯一生效账户时禁用取消（语义见 tdListTab.isTdListLastSelectedAccount） */
function isLastSelectedAccount(account: string): boolean {
  return isTdListLastSelectedAccount(store, account)
}

/** 切换单个账户（不允许取消最后一个；重置游标重拉由 store 负责） */
function toggleAccount(account: string): void {
  toggleTdListAccount(store, account)
}

/**
 * 全选 / 取消全选。取消全选在 UI 上没有意义（空筛选 = 全部在线账户），
 * 因此按钮只在「有未选中账户」时出现，点击 = 恢复全选（不传 accounts）。
 */
function selectAll(): void {
  void store.selectAllAccounts()
}

/** 状态标签样式（与设计系统状态色一致：成交/撤单/拒绝各有语义） */
function statusTagClass(status: TdOrderRow['status']): string {
  switch (status) {
    case 'AllTraded': return 'ds-tag ds-tag--success'
    case 'PartTraded': return 'ds-tag ds-tag--brand'
    case 'Rejected': return 'ds-tag ds-tag--danger'
    // 终态（部分成交后全部撤销）：视觉与 `Cancelled` 一致——都已无可撤数量，
    // 「部分成交」这一事实由文案（`tdOrderStatusText`）承担，标签不再染成进行中的蓝。
    case 'PartTradedCancelled':
    case 'Cancelled': return 'ds-tag'
    default: return 'ds-tag'
  }
}

/**
 * 方向单元格的类名（列宽类必须一并给上，否则该列不参与 flex 定宽、后面所有列都会错位）。
 * 买=成功色、卖=错误色，净/未知用中性色。
 */
function directionClass(direction: TdOrderRow['direction']): string {
  const base = 'td-order__col td-order__col--direction td-order__direction'
  if (direction === 'Long') return `${base} td-order__direction--long`
  if (direction === 'Short') return `${base} td-order__direction--short`
  return base
}

/**
 * 视口滚动：更新「是否在顶部」并触发预取（口径见 tdListTab.handleListUpdate：
 * 顶部判定用首个可见行索引，不能用 endIndex）。
 */
function handleUpdate(
  startIndex: number,
  endIndex: number,
  visibleStartIndex: number,
  visibleEndIndex: number,
): void {
  handleListUpdate(store, startIndex, endIndex, visibleStartIndex, visibleEndIndex)
}

/** 点击气泡：回到顶部并清零计数（新行已在窗口内，滚动即可见） */
function jumpToTop(): void {
  jumpListToTop(store, () => scroller.value?.scrollToItem(0))
}

/** 手动刷新：丢弃游标从首页重拉（与日切/data_changed 同一路径） */
function refresh(): void {
  refreshTdList(store)
}

/** 表格列宽：委托号/策略固定，其余按内容分配（表头与行共用同一组类） */
const COLUMNS: TdListColumn[] = [
  { key: 'time', label: '时间', className: 'td-order__col td-order__col--time' },
  { key: 'account', label: '账户', className: 'td-order__col td-order__col--account' },
  { key: 'instrument', label: '合约', className: 'td-order__col td-order__col--instrument' },
  { key: 'direction', label: '方向', className: 'td-order__col td-order__col--direction' },
  { key: 'effect', label: '开平', className: 'td-order__col td-order__col--effect' },
  { key: 'price', label: '价格', className: 'td-order__col td-order__col--price' },
  { key: 'volume', label: '数量', className: 'td-order__col td-order__col--volume' },
  { key: 'traded', label: '已成交', className: 'td-order__col td-order__col--volume' },
  { key: 'avg', label: '成交均价', className: 'td-order__col td-order__col--price' },
  { key: 'status', label: '状态', className: 'td-order__col td-order__col--status' },
  { key: 'orderId', label: '委托号', className: 'td-order__col td-order__col--order-id' },
  { key: 'strategy', label: '策略', className: 'td-order__col td-order__col--strategy' },
]

/**
 * 表头 = 基础列 + 「操作」列（**仅 admin**，与行内按钮同条件）。
 *
 * 表头与行必须同源：列宽类只写在表头上时行不参与定宽，反过来也错位。因此两侧都从
 * 同一份 `COLUMNS` 派生，`canCancel` 一个开关同时决定表头单元格与行内按钮是否出现。
 */
const columnsWithActions = computed<TdListColumn[]>(() => (
  canCancel.value
    ? [...COLUMNS, {
        key: 'cancel',
        label: '操作',
        className: 'td-order__col td-order__col--action',
      }]
    : COLUMNS
))

/**
 * 行内「撤单」入口的**可发现性**理由（#556）：双击是不可键盘化的操作，只给双击等于把
 * 键盘用户挡在门外。「Enter 等效」需要用户先知道能按，因此两者都要：可聚焦的行（`tabindex`）
 * 给出 Enter 路径，行内按钮给出一个看得见的入口（票面「行内另有可发现的『撤单』入口」）。
 *
 * **不可撤的行也保留按钮**：点了会打开对话框并说明为什么不可撤——这比一个时隐时现的按钮
 * 更好，因为按钮的消失本身就是没有解释的。真正的不可撤原因由对话框给出。
 */
function openCancelDialog(row: TdOrderRow): void {
  if (!canCancel.value) return
  cancelDialog.open(row)
}

// ===== 批量撤单（合规 5.5.2 / #586 / 契约 rest §2.9.15）=====
// 请求/结果状态与「结果不明 ≠ 失败」的判据在 composables/useBatchCancel（与风控页 #587
// 共用同一份实现，不复制）；本组件只负责入口条件、文案与结果区渲染。

const batchCancel = useBatchCancel()
const { running: batchCancelRunning, result: batchCancelResult, error: batchCancelError } =
  batchCancel

/**
 * 批量撤单入口可用性。
 *
 * 契约要求范围**按条件**（账户 + 可选合约），而本页的两个条件来源是：
 * - 账户：当前账户筛选。未筛选（= 全部账户）时**不提供**批量撤单——那会一次撤掉所有
 *   账户的委托，误触代价过大，也不是留证物要求的形态（截图要按账户/按合约）。
 * - 合约：本页没有合约筛选控件，因此批量撤单在合约维度退化为「该账户全部合约」。
 *   按合约撤由风控页（#587）承载，那里有明确的合约输入。
 *
 * 因此这里的可用条件 = 恰好选中一个账户。取 `effectiveAccounts` 而不是 `accountFilter`：
 * 切换交易日后旧筛选可能与新账户集无交集（退化为全选），此时绝不能凭残留的
 * `accountFilter` 认为「筛成了单账户」而发出批量撤单（#737 历史口径）。
 */
const batchCancelAccount = computed<string | null>(() => {
  if (store.allAccountsSelected) return null
  const selected = store.effectiveAccounts
  return selected.length === 1 ? selected[0] : null
})

const batchCancelAvailable = computed<boolean>(() => (
  canCancel.value && !batchCancelRunning.value && batchCancelAccount.value !== null
))

const batchCancelTitle = computed<string>(() => {
  if (!canCancel.value) return '历史交易日不提供批量撤单（只作用于当前会话的委托）'
  if (batchCancelRunning.value) return '批量撤单进行中'
  if (batchCancelAccount.value === null) {
    return '先筛成单个账户（全选状态下不提供批量撤单：会一次撤掉所有账户的委托）'
  }
  return `批量撤单：撤掉账户 ${tdAccounts.displayName(batchCancelAccount.value)} 的全部可撤委托`
})

async function openBatchCancel(): Promise<void> {
  const account = batchCancelAccount.value
  if (account === null) return
  // 撤单请求已发出：列表状态不做即时本地改写——台账口径由 td 与 `td_order_report` 决定，
  // 前端不得据 `accepted` 把行标成已撤（契约 §2.9.15）。
  await batchCancel.run({ accountId: account })
}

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
    void store.setScope({ date, accounts }, { reload: true })
  },
)

// 筛选面板在无账户时没有内容可展示，自动收起（避免留一个空浮层）
watch(filterAccountOptions, options => {
  if (options.length === 0) filterOpen.value = false
})
</script>

<template>
  <div class="td-orders">
    <div class="td-orders__toolbar">
      <div class="td-orders__toolbar-left">
        <span class="td-orders__meta">
          <template v-if="date">交易日 {{ formatTradingDay(date) }}</template>
          <template v-else>未选择交易日</template>
          <template v-if="store.rows.length > 0"> · 显示 {{ store.rows.length }} 条</template>
        </span>
        <span v-if="store.loading" class="td-orders__loading">加载中...</span>
      </div>
      <div class="td-orders__toolbar-right">
        <div class="td-orders__filter">
          <button
            class="ds-btn ds-btn--secondary ds-btn--sm"
            type="button"
            :aria-expanded="filterOpen"
            aria-controls="td-order-account-filter"
            @click="filterOpen = !filterOpen"
          >{{ filterLabel }}</button>
          <div v-if="filterOpen" id="td-order-account-filter" class="td-orders__filter-panel">
            <div class="td-orders__filter-head">
              <span class="td-orders__filter-title">账户筛选</span>
              <button
                v-if="!store.allAccountsSelected"
                class="ds-btn ds-btn--tertiary ds-btn--sm"
                type="button"
                @click="selectAll"
              >全选</button>
            </div>
            <p v-if="filterAccountOptions.length === 0" class="td-orders__filter-empty">暂无历史账户</p>
            <div v-else data-test="td-account-filter" class="td-orders__filter-list">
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
                  class="td-orders__filter-label"
                  :class="{ 'td-orders__filter-label--deleted': isDeletedAccount(account) }"
                >{{ accountLabel(account) }}<span
                  v-if="isDeletedAccount(account)"
                  class="ds-tag td-orders__deleted-badge"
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
        <!-- 批量撤单（合规 5.5.2 / #586 / 契约 rest §2.9.15）：仅 admin，与行内撤单同条件。
             范围**按条件**（账户），不是勾选集合——契约明确不提供 order_id 数组形态。
             本页没有合约筛选控件，因此合约维度退化为「该账户全部合约」；按合约撤由风控页
             （#587）承载，那里有明确的合约输入。 -->
        <button
          v-if="canCancel"
          class="ds-btn ds-btn--danger-subtle ds-btn--sm"
          type="button"
          :disabled="!batchCancelAvailable"
          :title="batchCancelTitle"
          data-test="td-batch-cancel"
          @click="openBatchCancel"
        >批量撤单</button>
      </div>
    </div>

    <!-- 降级提示条（契约 webui-ws §5 第 13 条：统一提示 + 自动退避重试，不用 0 冒充数据） -->
    <div
      v-if="!store.available"
      class="td-orders__degraded"
      role="status"
      data-test="td-degraded-banner"
    >
      <Icon name="Tips" :size="14" />
      <span>{{ store.degradedText }}</span>
    </div>

    <!-- 行情库不可用的**轻提示**（契约 rest §2.9.8）：只降精度、不降列表可用性——
         不用降级样式、不进退避重试（重试没有意义，列表本身是好的）。 -->
    <div
      v-if="store.marketHintText"
      class="td-orders__market-hint"
      role="status"
      data-test="td-market-hint"
    >
      <Icon name="Tips" :size="14" />
      <span>{{ store.marketHintText }}</span>
    </div>

    <div v-if="store.error" class="td-orders__error" role="alert">{{ store.error }}</div>

    <!-- 批量撤单结果（合规 5.5.2 留证物要求「已受理 n 笔 / 已跳过 m 笔」）：
         这不是 toast，是**常驻**的结果区——验收方要能截图，而 toast 会自己消失。
         `skipped` 必须标注为「已结束，无需撤」而不是失败：跳过是正常竞态（委托已成交/已撤）。
         #737：历史交易日整块不渲染（撤单入口只在「选中日期 = 今天」出现）。 -->
    <div
      v-if="canCancel && batchCancelResult"
      class="td-orders__degraded"
      role="status"
      data-test="td-batch-cancel-result"
    >
      <span>批量撤单：{{ batchCancelSummaryText(batchCancelResult) }}</span>
      <button
        class="ds-btn ds-btn--tertiary ds-btn--sm"
        type="button"
        data-test="td-batch-cancel-dismiss"
        @click="batchCancel.reset()"
      >关闭</button>
    </div>
    <div
      v-if="canCancel && batchCancelError"
      class="td-orders__error"
      role="alert"
      data-test="td-batch-cancel-error"
    >{{ batchCancelError }}</div>

    <div class="td-orders__table">
      <div class="td-orders__header">
        <span
          v-for="column in columnsWithActions"
          :key="column.key"
          :class="column.className"
        >{{ column.label }}</span>
      </div>

      <div class="td-orders__body">
        <div v-if="store.loading && store.rows.length === 0" class="td-orders__empty">
          <p class="ds-empty__desc">加载中...</p>
        </div>
        <div v-else-if="store.isEmpty" class="td-orders__empty" data-test="td-orders-empty">
          <div class="ds-empty__icon"><Icon name="Bar-list" :size="20" /></div>
          <p class="ds-empty__title">
            {{ store.accountOptions.length === 0 ? '暂无历史账户' : '该交易日暂无委托' }}
          </p>
          <p class="ds-empty__desc">
            {{ store.accountOptions.length === 0
              ? '交易库中没有该交易日的账户记录'
              : '该交易日还没有委托记录' }}
          </p>
        </div>
        <RecycleScroller
          v-else-if="store.rows.length > 0"
          ref="scroller"
          class="td-orders__scroller"
          :items="store.rows"
          :item-size="ROW_HEIGHT"
          key-field="order_id"
          emit-update
          @update="handleUpdate"
        >
          <template #default="{ item }">
            <!-- 双击 = 撤单对话框（#556）。行不是控件，双击是便捷路径；键盘等效 = tabindex + Enter，
                 另由行内「撤单」按钮提供可发现入口。 -->
            <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- 行不是控件：双击是便捷路径，键盘等效路径由 tabindex=0 + Enter 与行内「撤单」按钮共同提供（#549 user story 18） -->
            <div
              class="td-order"
              :data-order-id="item.order_id"
              :tabindex="canCancel ? 0 : undefined"
              :title="canCancel ? '双击或按 Enter 撤单' : undefined"
              @dblclick="openCancelDialog(item)"
              @keydown.enter.self="openCancelDialog(item)"
            >
              <span class="td-order__col td-order__col--time">{{ formatTdTime(item.time) }}</span>
              <span class="td-order__col td-order__col--account" :title="item.account_id">{{ tdAccounts.displayName(item.account_id) }}</span>
              <span class="td-order__col td-order__col--instrument" :title="`${item.instrument_id} · ${item.exchange_id}`">{{ item.instrument_id }}</span>
              <span :class="directionClass(item.direction)">{{ tdDirectionText(item.direction) }}</span>
              <span class="td-order__col td-order__col--effect">{{ tdPositionEffectText(item.position_effect) }}</span>
              <span class="td-order__col td-order__col--price">{{ formatTdPrice(item.price, item.price_decimals) }}</span>
              <span class="td-order__col td-order__col--volume">{{ item.volume }}</span>
              <span class="td-order__col td-order__col--volume">{{ item.volume_traded }}</span>
              <span class="td-order__col td-order__col--price">{{ formatTdAvgPrice(item.avg_price, item.avg_price_decimals) }}</span>
              <span class="td-order__col td-order__col--status">
                <span :class="statusTagClass(item.status)">{{ tdOrderStatusText(item.status) }}</span>
              </span>
              <span class="td-order__col td-order__col--order-id">{{ item.order_id }}</span>
              <span class="td-order__col td-order__col--strategy" :title="item.strategy_id">{{ item.strategy_id }}</span>
              <button
                v-if="canCancel"
                type="button"
                class="ds-btn ds-btn--ghost ds-btn--sm td-order__cancel"
                data-test="order-cancel-entry"
                :aria-label="`撤单 ${item.instrument_id || '未知合约'}（委托号 ${item.order_id}）`"
                title="打开撤单对话框"
                @click.stop="openCancelDialog(item)"
              >撤单</button>
            </div>
          </template>
        </RecycleScroller>
      </div>
    </div>

    <!-- 「N 条新数据」气泡（ADR 0043 决策 7）：不在顶部时新行只计数，点击回顶部 -->
    <button
      v-if="store.newCount > 0"
      class="td-orders__bubble"
      type="button"
      data-test="td-new-rows-bubble"
      @click="jumpToTop"
    >{{ store.newCount }} 条新数据</button>

    <!-- 撤单对话框（#556）：目标行按 order_id 从 store 现查，因此撤单结果经 WS 推送到达时
         这里的展示会自动跟着变（无需组件自己订阅）。 -->
    <CancelOrderDialog
      :order="cancelDialog.selectedOrder.value"
      @close="cancelDialog.close()"
    />
  </div>
</template>

<style scoped>
.td-orders {
  position: relative;
  display: flex;
  flex-direction: column;
  min-height: 0;
  height: 100%;
  gap: var(--spacer-8);
}

.td-orders__toolbar {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  flex-wrap: wrap;
}

.td-orders__toolbar-left,
.td-orders__toolbar-right {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
}

.td-orders__meta {
  font-size: var(--body-sm-font-size);
  color: var(--text-secondary);
  font-variant-numeric: tabular-nums;
}

.td-orders__loading {
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}

.td-orders__filter {
  position: relative;
}

.td-orders__filter-panel {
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

.td-orders__filter-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-8);
  margin-bottom: var(--spacer-4);
}

.td-orders__filter-title {
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}

.td-orders__filter-list {
  display: flex;
  flex-direction: column;
}

.td-orders__filter-label {
  font-size: var(--body-sm-font-size);
  color: var(--text-default);
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

/* 已删除账户（#737）：标灰但仍可勾选查询（历史数据必须可回看）。 */
.td-orders__filter-label--deleted {
  color: var(--text-tertiary);
}

.td-orders__deleted-badge {
  margin-left: var(--spacer-4);
  padding: 0 var(--spacer-4);
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
}

.td-orders__filter-empty {
  margin: 0;
  padding: var(--spacer-8) 0;
  font-size: var(--body-sm-font-size);
  color: var(--text-tertiary);
}

.td-orders__degraded {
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

/* 行情库不可用的轻提示：中性色（不是告警）——列表本身完好，只是精度兜底。
   用 warning 色会把「精度可能不准」读成「交易数据出问题」，与降级条抢同一视觉语义。 */
.td-orders__market-hint {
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

.td-orders__error {
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--status-error-default);
  border-radius: var(--radius-8);
  background: var(--status-error-surface-l1);
  color: var(--status-error-default);
  font-size: var(--body-sm-font-size);
}

.td-orders__table {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
  overflow: hidden;
}

.td-orders__header,
.td-order {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  padding: 0 var(--spacer-12);
  white-space: nowrap;
}

.td-orders__header {
  height: 32px;
  flex-shrink: 0;
  border-bottom: 1px solid var(--border-neutral-l1);
  background: var(--bg-base-secondary);
  font-size: var(--body-xs-font-size);
  color: var(--text-tertiary);
  font-weight: var(--font-weight-medium);
}

.td-orders__body {
  flex: 1;
  min-height: 0;
  overflow: hidden;
}

.td-orders__scroller {
  height: 100%;
}

.td-order {
  height: 36px;
  font-size: var(--body-sm-font-size);
  color: var(--text-default);
  font-variant-numeric: tabular-nums;
}

.td-order:hover {
  background: var(--bg-overlay-l1);
}

.td-order__col {
  overflow: hidden;
  text-overflow: ellipsis;
}

.td-order__col--time { flex: 0 0 72px; color: var(--text-secondary); }
.td-order__col--account { flex: 0 0 110px; }
.td-order__col--instrument { flex: 0 0 100px; }
.td-order__col--direction { flex: 0 0 48px; }
.td-order__col--effect { flex: 0 0 56px; }
.td-order__col--price { flex: 0 0 96px; text-align: right; }
.td-order__col--volume { flex: 0 0 64px; text-align: right; }
.td-order__col--status { flex: 0 0 96px; }
.td-order__col--order-id { flex: 0 0 88px; color: var(--text-secondary); }
.td-order__col--strategy { flex: 1 1 120px; color: var(--text-secondary); min-width: 80px; }

.td-order__direction--long { color: var(--status-success-default); }
.td-order__direction--short { color: var(--status-error-default); }

.td-orders__empty {
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  height: 100%;
  gap: var(--spacer-4);
  text-align: center;
  color: var(--text-tertiary);
}

.td-orders__bubble {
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

.td-orders__bubble:hover {
  background: var(--bg-overlay-l1);
}

/* 「操作」列：#556 的行内撤单入口。与其它列一样参与 flex 定宽（表头与行共用同一类），
   宽度够放下 ds-btn--sm 的「撤单」两个字。 */
.td-order__col--action {
  flex: 0 0 64px;
  display: flex;
  justify-content: flex-end;
}

/* 行内小按钮不撑高整行（行高由 RecycleScroller 的固定 item-size 决定）。
   只压高度：字号沿用 `.ds-btn--sm` 带来的 `--body-sm-font-size`（12px），不在这里另设一档。 */
.td-order__cancel {
  height: 24px;
  padding: 0 var(--spacer-8);
}

/* 行可聚焦（键盘 Enter 撤单）：聚焦环的**颜色与宽度**不在这里重复声明——全站
   `:focus-visible` 规则（layout.css，#332）负责，重复声明会让它某天改色时漏掉这里。
   只声明 offset：本行在虚拟滚动容器（`overflow: hidden`）内，外环会被裁成开口框，
   因此内缩；这与 `.app-shell__main` 的处理同型（「焦点环内缩」的既有先例）。 */
.td-order:focus-visible {
  outline-offset: -2px;
}
</style>
