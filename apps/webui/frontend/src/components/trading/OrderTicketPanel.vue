<script setup lang="ts">
/**
 * 下单板（#554；契约 rest §2.9.12、契约 td-order、契约 webui-ws §5 第 17 条，ADR 0066）。
 *
 * 浮窗的第一个内容物：`FloatingWindow` 提供「能开、能拖、能关、跨页面存活」，本组件只负责
 * 一张**运维态手工限价单**的表单。它是非模态的——没有遮罩、不锁页面滚动、打开不抢焦点，
 * 因此用户可以在填写的同时继续看背后的持仓/委托表（#552 的定义，这里不重复实现）。
 *
 * ## 关键行为（票面硬约束，逐条落点）
 *
 * - **无二次确认弹窗**：提交按钮的文案就是动作摘要（`买入开仓 3 手`），参数核对由表单承担；
 * - **不自动提交**：双击持仓行只预填（见 `closePrefillFromPosition`），提交只走按钮——
 *   字段内按 Enter 被显式拦下（见 `onFormKeydown`），不让「输入法候选确认」变成一笔真单；
 * - **不自动改写开平**：上期所/能源中心 + 今仓 > 0 时只在开平旁说明「平仓等同平昨」；
 * - **不做 tick / 最小变动价位校验**：价格与手数只做「能不能构成一笔合法请求」的校验，
 *   业务合法性交柜台裁决（被拒经回报 `remark` 呈现）；
 * - **提交后表单保留**：便于连续下几笔相似的单；按钮进入等待态直到该 `order_id` 的回报
 *   到达或 5s 超时（超时只提示未确认，**不得**说成失败）；
 * - **持仓截面自己拉**：打开时与点刷新时各拉一次 `/api/td/positions`（外加一次委托列表用于
 *   合约候选），**不订阅推送、不复用页面级 store**——页面级 store 的 init/dispose 是视图
 *   作用域，挂在壳层之外、跨路由常驻的面板接进去会被路由切换清零（票面原话）。
 *
 * ## 账户与策略候选为什么读 store 镜像
 *
 * 这两类事实的**唯一真相源**就是 WS 镜像（契约 rest §4 前端义务：登录态只从 `td_rtn_status`
 * 与 progress 取，不从 REST 推导）。本组件只做**只读**消费（`tdAccounts.rows` /
 * `process.statuses`），不调用任何 store 的 `init()` / `dispose()`——因此不参与、也不会打断
 * 页面级 store 的生命周期；镜像由 WS 帧持续填充，WS 快照到达后即可用（未到达时表单自己
 * 有「账户镜像尚未到达」的兜底文案，不把「还没收到」说成「没有账户」）。
 */
import { computed, onBeforeUnmount, onMounted, ref, watch } from 'vue'
import Icon from '@/components/shared/Icon.vue'
import { tdApi } from '@/api/td'
import { useFieldId } from '@/composables/useFieldId'
import {
  CLOSE_EQUALS_CLOSE_YESTERDAY_HINT,
  MANUAL_STRATEGY_ID,
  ORDER_TICKET_REPORT_TIMEOUT_MS,
  ORDER_TICKET_REPORT_TIMEOUT_TEXT,
  emptyOrderTicketDraft,
  orderTicketAccountAvailability,
  orderTicketActionSummary,
  orderTicketDirectionText,
  orderTicketInstrumentCandidates,
  orderTicketPlaceErrorText,
  orderTicketPositionView,
  orderTicketPriceDecimals,
  orderTicketReportText,
  orderTicketSnapshotLabel,
  orderTicketStrategyCandidates,
  orderTicketSubmittedText,
  orderTicketValidationError,
  shouldWarnCloseEqualsCloseYesterday,
  toPlaceOrderBody,
  type OrderTicketDraft,
} from '@/composables/orderTicket'
import { useOrderTicket, subscribeOrderTicketReport, takeOrderTicketPrefill }
  from '@/composables/useOrderTicket'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { useProcessStore } from '@/stores/process'
import { formatTdPrice, tdPositionEffectText } from '@/composables/tdOrderView'
import { TD_DEGRADED_REASON_TEXT } from '@/composables/tdListStore'
import type { TdOrderRow, TdPositionRow } from '@/types/api'

/**
 * 持仓截面单次拉取上限（契约 rest §2.9.2 允许 1–1000）。
 * 取上限而不是默认 200：面板用这份快照同时算合约候选与价格小数位，多账户场景下 200 行
 * 容易截断；截断时另有提示（见 `snapshotTruncated`）。
 */
const SNAPSHOT_LIMIT = 1000

const ticket = useOrderTicket()
const tdAccounts = useTdAccountsStore()
const processStore = useProcessStore()
const fieldId = useFieldId()

/** 表单草稿：挂载时消费一次性预填（双击持仓行留下的参数），否则空白 */
const draft = ref<OrderTicketDraft>(takeOrderTicketPrefill() ?? emptyOrderTicketDraft())

/**
 * 「用户已经动过表单」——校验失败原因只在动过之后显示。
 * 空白打开就挂着一条红色「请选择交易账户」是把表单当错误页；而提交按钮的 disabled 状态
 * 有字段旁的口径提示（正整数 / 价格小数位）兜底。
 */
const touched = ref(false)

// ===== 账户（契约 rest §4 前端义务：登录态取 WS 镜像；不 init/dispose 页面级 store）=====

interface TicketAccountOption {
  accountId: string
  displayName: string
  usable: boolean
  reason: string
}

/**
 * 账户选项 = 已登记账户全集（`tdAccounts.rows`）+ 可用性判定。
 * 不可用账户**不进下拉**（#554 AC），但把原因收集起来在下方说明（否则用户只看到一个短列表）。
 */
const accountOptions = computed<TicketAccountOption[]>(() => tdAccounts.rows.map((row) => {
  const availability = orderTicketAccountAvailability(row)
  return {
    accountId: row.account_id,
    displayName: tdAccounts.displayName(row.account_id),
    usable: availability.usable,
    reason: availability.reason,
  }
}))

const readyAccounts = computed(() => accountOptions.value.filter(option => option.usable))
const unavailableAccounts = computed(() => accountOptions.value.filter(option => !option.usable))
const readyAccountIds = computed(() => readyAccounts.value.map(option => option.accountId))

/** 不可用账户的原因说明（已有可用账户时也要显示：用户需要知道「为什么列表里没有它」） */
const unavailableAccountsHint = computed<string>(() => {
  if (unavailableAccounts.value.length === 0) return ''
  const detail = unavailableAccounts.value
    .map(option => `${option.displayName}（${option.reason}）`)
    .join('、')
  return `不可用账户：${detail}`
})

/** 一个账户都没有时别说「全部不可用」，直接说没有账户（与「账户离线」是两回事） */
const noAccountsHint = computed<string>(() => (
  accountOptions.value.length === 0 ? '暂无已登记交易账户（或账户镜像尚未到达）' : ''
))

/**
 * 下拉当前值：只有就绪账户才能作为 `value` 出现在选项里。
 * 预填的账户若已离线/停用，下拉显示占位并让校验提示「请重新选择」——不回填一个选不中的值。
 */
const accountSelectValue = computed<string>(() => (
  readyAccountIds.value.includes(draft.value.account_id) ? draft.value.account_id : ''
))

function onAccountChange(event: Event): void {
  touched.value = true
  const value = (event.target as HTMLSelectElement).value
  if (value !== '') draft.value.account_id = value
}

/**
 * 阻止**输入框内的 Enter 隐式提交**（原生 form 的默认行为）。
 *
 * 为什么必须拦：提交就是真金白银的真实委托，而「无二次确认弹窗」的设计把核对责任交给了
 * 按钮文案。输入框里按 Enter 触发的是同一个 submit——键盘用户以为在换行/选候选（中文输入法
 * 的候选确认也是 Enter），结果直接发单，与 DESIGN.md「Nothing is sent until the button is
 * pressed」矛盾。因此：字段内的 Enter 一律不提交；提交只走按钮（按钮聚焦时 Enter/Space
 * 由浏览器转成 click，不经过这里）。
 */
function onFormKeydown(event: KeyboardEvent): void {
  const target = event.target
  if (!(target instanceof HTMLElement)) return
  if (target.tagName === 'BUTTON') return
  if (event.key !== 'Enter') return
  event.preventDefault()
}

// ===== 合约 / 价格小数位 / 候选（来自本次快照）=====

const positions = ref<TdPositionRow[]>([])
const orders = ref<TdOrderRow[]>([])
/** 快照拉取完成的时刻（null = 还没成功拉到） */
const snapshotAt = ref<Date | null>(null)
const snapshotLoading = ref(false)
/** 快照不可用原因（空串 = 可用）。降级与失败合并成一句可读的话 + 「可刷新重试」 */
const snapshotError = ref('')
const snapshotTruncated = ref(false)

const snapshotLabel = computed<string>(() => (
  snapshotAt.value === null ? '' : orderTicketSnapshotLabel(snapshotAt.value)
))

const instrumentCandidates = computed<string[]>(() => (
  orderTicketInstrumentCandidates(positions.value, orders.value)
))

const priceDecimalsHint = computed<string>(() => {
  const instrument = draft.value.instrument_id.trim()
  if (instrument === '') return ''
  const decimals = orderTicketPriceDecimals(instrument, positions.value, orders.value)
  if (decimals === null) return '价格小数位未知（该合约当日无持仓与委托记录）'
  return `该合约价格小数位参考：${decimals} 位`
})

/** 策略候选 = 运行中策略进程的裸名（与 `dz_strategy_id` 同源，见 orderTicketStrategyCandidates） */
const strategyCandidates = computed<string[]>(() => (
  orderTicketStrategyCandidates(processStore.statuses)
))

// ===== 持仓截面（选定 账户 + 合约）=====

const positionView = computed(() => orderTicketPositionView(
  positions.value, draft.value.account_id.trim(), draft.value.instrument_id.trim(),
))

/** 开平旁的「平仓等同平昨」说明（只说明，不改写用户选择） */
const closeEqualsCloseYesterdayVisible = computed(() => (
  shouldWarnCloseEqualsCloseYesterday(positionView.value)
))

/** 快照里该 (账户, 合约) 无持仓时的说明；未选齐/加载中/不可用各有各的话 */
const positionEmptyText = computed<string>(() => {
  if (snapshotLoading.value) return '加载持仓截面…'
  if (snapshotError.value !== '') return ''
  if (draft.value.account_id.trim() === '' || draft.value.instrument_id.trim() === '') {
    return '选择账户与合约后显示持仓截面'
  }
  return '该账户此合约在快照内无持仓'
})

/**
 * 拉一次持仓截面（打开时 / 点刷新时）。**不订阅、不复用页面级 store**（票面硬约束）。
 *
 * 委托列表只用于「合约候选」与价格小数位兜底：拉取失败不影响下单，因此不报错。
 * 持仓拉取失败才把截面标为不可用——那是面板上唯一需要明确说「我不知道」的数据。
 */
async function loadSnapshot(): Promise<void> {
  snapshotLoading.value = true
  try {
    const [positionsResult, ordersResult] = await Promise.allSettled([
      tdApi.getPositions({ limit: SNAPSHOT_LIMIT }),
      tdApi.getOrders({ limit: SNAPSHOT_LIMIT }),
    ])
    positions.value = []
    orders.value = []
    snapshotAt.value = null
    snapshotTruncated.value = false
    snapshotError.value = ''
    if (positionsResult.status === 'fulfilled') {
      const response = positionsResult.value
      if (response.available) {
        positions.value = response.items
        snapshotTruncated.value = response.next_cursor !== null
        snapshotAt.value = new Date()
      } else {
        snapshotError.value = `持仓截面暂不可用（${TD_DEGRADED_REASON_TEXT[response.reason]}），可点刷新重试`
      }
    } else {
      snapshotError.value = '持仓截面拉取失败，可点刷新重试'
    }
    if (ordersResult.status === 'fulfilled' && ordersResult.value.available) {
      const response = ordersResult.value
      orders.value = response.items
      if (response.next_cursor !== null) snapshotTruncated.value = true
    }
  } finally {
    snapshotLoading.value = false
  }
}

// ===== 校验 / 提交 =====

const validationError = computed<string>(() => (
  orderTicketValidationError(draft.value, readyAccountIds.value)
))

const actionSummary = computed<string>(() => orderTicketActionSummary(draft.value))

/** HTTP 在途（很短）与「等回报」是两个阶段，但对用户都是「这一单还没完」 */
const submitting = ref(false)
const pendingOrderId = ref<number | null>(null)
const pending = computed<boolean>(() => submitting.value || pendingOrderId.value !== null)

const canSubmit = computed<boolean>(() => validationError.value === '' && !pending.value)

/** 提交/回报/超时的中性提示（成功路径） */
const statusText = ref('')
/** 请求失败与拒单回报（错误路径） */
const errorText = ref('')

let reportTimer: ReturnType<typeof setTimeout> | null = null
let unsubscribeReport: (() => void) | null = null

/**
 * 在 HTTP 响应回来**之前**就到达的回报。
 *
 * POST 是 fire-and-forget，dzweb 写帧后立刻返回，而回报要绕柜台一圈——正常情况下回报更晚。
 * 但这只是**时序上的通常**，不是协议保证：派单响应若因调度延迟晚于回报，严格按「先设
 * pending 再收回报」实现会错过它，然后白等 5s 再显示「回报未到」。这里暂存早到的行，响应
 * 到达时先查一次（按 `order_id` 精确匹配，大小有界：只在一次提交在途期间可能写入）。
 */
const earlyReports = new Map<number, TdOrderRow>()

function clearReportTimer(): void {
  if (reportTimer !== null) {
    clearTimeout(reportTimer)
    reportTimer = null
  }
}

/** 用一条已确认属于本笔的回报退出等待态并给出结果 */
function settleWithReport(row: TdOrderRow): void {
  clearReportTimer()
  pendingOrderId.value = null
  if (row.status === 'Rejected') errorText.value = orderTicketReportText(row)
  else statusText.value = orderTicketReportText(row)
}

/** 收到该 order_id 的回报：退出等待态并给出结果（契约 webui-ws §5 第 17 条） */
function onOrderReport(row: TdOrderRow): void {
  if (pendingOrderId.value !== null) {
    if (row.order_id === pendingOrderId.value) settleWithReport(row)
    return
  }
  // 还在等 HTTP 响应：先记下来，响应到达时按 order_id 认领（见 earlyReports）
  if (submitting.value) earlyReports.set(row.order_id, row)
}

async function submit(): Promise<void> {
  touched.value = true
  if (!canSubmit.value) return
  errorText.value = ''
  statusText.value = ''
  earlyReports.clear()
  submitting.value = true
  try {
    const response = await tdApi.placeOrder(toPlaceOrderBody(draft.value))
    // 表单内容保留（票面：便于连续下几笔相似的单）；只把等待态挂在这笔的 order_id 上
    pendingOrderId.value = response.order_id
    const early = earlyReports.get(response.order_id)
    earlyReports.delete(response.order_id)
    if (early) {
      // 回报先到：直接收口，不展示「等待回报」（真正的结果已经拿到了）
      settleWithReport(early)
      return
    }
    statusText.value = orderTicketSubmittedText(response.order_id)
    clearReportTimer()
    reportTimer = setTimeout(() => {
      reportTimer = null
      if (pendingOrderId.value === null) return
      // 超时只退出等待：请求已写入事件通道，柜台结果可能只是晚到——不得说成失败
      pendingOrderId.value = null
      statusText.value = ORDER_TICKET_REPORT_TIMEOUT_TEXT
    }, ORDER_TICKET_REPORT_TIMEOUT_MS)
  } catch (error) {
    errorText.value = orderTicketPlaceErrorText(error)
  } finally {
    submitting.value = false
  }
}

// ===== 生命周期 =====

/** 已打开时被再次双击打开（换合约原地替换）：接管新预填并重置上一次的表单结果 */
watch(() => ticket.prefill.value, (incoming) => {
  if (incoming === null) return
  draft.value = { ...incoming }
  touched.value = false
  errorText.value = ''
  statusText.value = ''
  pendingOrderId.value = null
  earlyReports.clear()
  clearReportTimer()
})

onMounted(() => {
  unsubscribeReport = subscribeOrderTicketReport(onOrderReport)
  void loadSnapshot()
})

onBeforeUnmount(() => {
  unsubscribeReport?.()
  unsubscribeReport = null
  earlyReports.clear()
  clearReportTimer()
})

/** 方向下拉：值域只有买/卖（`Net`/`Unknown` 不是出账方向，契约 rest §2.9.12） */
const directionOptions: { value: OrderTicketDraft['direction']; label: string }[] = [
  { value: 'Long', label: orderTicketDirectionText('Long') },
  { value: 'Short', label: orderTicketDirectionText('Short') },
]

/** 开平下拉：显式四选、默认开仓、**不提供自动开平**（td 侧当前硬拒 AUTO） */
const positionEffectOptions: { value: OrderTicketDraft['position_effect']; label: string }[] = [
  { value: 'Open', label: tdPositionEffectText('Open') },
  { value: 'Close', label: tdPositionEffectText('Close') },
  { value: 'CloseToday', label: tdPositionEffectText('CloseToday') },
  { value: 'CloseYesterday', label: tdPositionEffectText('CloseYesterday') },
]

/** 快照里某方向明细的一行（多/空），无该方向时整行显示占位 */
function sideVolume(value: number | null | undefined): string {
  return value === null || value === undefined ? '—' : String(value)
}
</script>

<template>
  <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- form 不是控件：这里用**事件委托**拦下字段内的 Enter 隐式提交（真实委托只能走按钮），交互目标本身是 input/select -->
  <form
    class="order-ticket"
    data-test="order-ticket"
    novalidate
    @submit.prevent="submit"
    @keydown="onFormKeydown"
    @input="touched = true"
  >
    <!-- 账户：只列就绪账户（#554 AC）；不可用账户在下方给原因 -->
    <div class="order-ticket__field">
      <label class="order-ticket__label" :for="fieldId('account')">账户</label>
      <div class="ds-select-wrap">
        <select
          :id="fieldId('account')"
          class="ds-select"
          data-test="order-ticket-account"
          :value="accountSelectValue"
          :disabled="readyAccounts.length === 0"
          @change="onAccountChange"
        >
          <option value="" disabled>
            {{ readyAccounts.length === 0 ? '无就绪账户' : '请选择账户' }}
          </option>
          <option
            v-for="account in readyAccounts"
            :key="account.accountId"
            :value="account.accountId"
          >{{ account.displayName }}</option>
        </select>
        <Icon class="ds-select__icon" name="Expand-triangle" :size="16" />
      </div>
      <p v-if="noAccountsHint" class="order-ticket__hint" data-test="order-ticket-no-accounts">
        {{ noAccountsHint }}
      </p>
      <p
        v-else-if="unavailableAccountsHint"
        class="order-ticket__hint"
        data-test="order-ticket-accounts-hint"
      >{{ unavailableAccountsHint }}</p>
    </div>

    <!-- 合约：可手输（要能对没有持仓的合约建仓），候选来自持仓与委托 -->
    <div class="order-ticket__field">
      <label class="order-ticket__label" :for="fieldId('instrument')">合约</label>
      <div class="ds-input">
        <input
          :id="fieldId('instrument')"
          v-model="draft.instrument_id"
          type="text"
          data-test="order-ticket-instrument"
          placeholder="例如 rb2701"
          autocomplete="off"
          :list="fieldId('instrument-candidates')"
        >
        <datalist :id="fieldId('instrument-candidates')">
          <option v-for="candidate in instrumentCandidates" :key="candidate" :value="candidate" />
        </datalist>
      </div>
    </div>

    <div class="order-ticket__row">
      <!-- 方向 -->
      <div class="order-ticket__field">
        <label class="order-ticket__label" :for="fieldId('direction')">方向</label>
        <div class="ds-select-wrap">
          <select
            :id="fieldId('direction')"
            v-model="draft.direction"
            class="ds-select"
            data-test="order-ticket-direction"
          >
            <option v-for="option in directionOptions" :key="option.value" :value="option.value">
              {{ option.label }}
            </option>
          </select>
          <Icon class="ds-select__icon" name="Expand-triangle" :size="16" />
        </div>
      </div>

      <!-- 开平：显式四选、默认开仓、绝不发自动开平 -->
      <div class="order-ticket__field">
        <label class="order-ticket__label" :for="fieldId('position-effect')">开平</label>
        <div class="ds-select-wrap">
          <select
            :id="fieldId('position-effect')"
            v-model="draft.position_effect"
            class="ds-select"
            data-test="order-ticket-position-effect"
          >
            <option
              v-for="option in positionEffectOptions"
              :key="option.value"
              :value="option.value"
            >{{ option.label }}</option>
          </select>
          <Icon class="ds-select__icon" name="Expand-triangle" :size="16" />
        </div>
      </div>
    </div>

    <!-- 平昨提示：只说明，不自动改写用户选择（#554 硬约束） -->
    <p
      v-if="closeEqualsCloseYesterdayVisible"
      class="order-ticket__hint order-ticket__hint--warn"
      data-test="order-ticket-close-hint"
    >{{ CLOSE_EQUALS_CLOSE_YESTERDAY_HINT }}</p>

    <div class="order-ticket__row">
      <!-- 价格：纯手输（系统不提供行情），旁给小数位参考 -->
      <div class="order-ticket__field">
        <label class="order-ticket__label" :for="fieldId('price')">价格</label>
        <div class="ds-input">
          <input
            :id="fieldId('price')"
            v-model="draft.price"
            type="text"
            inputmode="decimal"
            data-test="order-ticket-price"
            placeholder="手输限价"
            autocomplete="off"
          >
        </div>
        <!-- 价格小数位参考紧挨价格输入框（#554 AC「价格旁」）：来源只有持仓/委托行的
             price_decimals（系统不提供行情），没有记录时如实说未知、不猜交易所精度。 -->
        <p v-if="priceDecimalsHint" class="order-ticket__hint" data-test="order-ticket-decimals">
          {{ priceDecimalsHint }}
        </p>
      </div>

      <!-- 手数：只接受正整数 -->
      <div class="order-ticket__field">
        <label class="order-ticket__label" :for="fieldId('volume')">手数</label>
        <div class="ds-input">
          <input
            :id="fieldId('volume')"
            v-model="draft.volume"
            type="text"
            inputmode="numeric"
            data-test="order-ticket-volume"
            placeholder="正整数"
            autocomplete="off"
          >
        </div>
      </div>
    </div>

    <!-- 策略标识：默认平台保留值 /manual，可改写任意文本（含不存在的策略名） -->
    <div class="order-ticket__field">
      <label class="order-ticket__label" :for="fieldId('strategy')">策略标识</label>
      <div class="ds-input">
        <input
          :id="fieldId('strategy')"
          v-model="draft.strategy_id"
          type="text"
          data-test="order-ticket-strategy"
          :placeholder="MANUAL_STRATEGY_ID"
          autocomplete="off"
          :list="fieldId('strategy-candidates')"
        >
        <datalist :id="fieldId('strategy-candidates')">
          <option v-for="candidate in strategyCandidates" :key="candidate" :value="candidate" />
        </datalist>
      </div>
      <!-- 必须提示的副作用（#554 AC / ADR 0066 已知限制） -->
      <p class="order-ticket__hint" data-test="order-ticket-strategy-hint">
        以某个策略名下单，会让该策略进程收到这笔它没下的委托回报
      </p>
    </div>

    <!-- 持仓截面：打开时/点刷新时拉一次，标注截至时刻；不订阅推送 -->
    <section class="order-ticket__section" data-test="order-ticket-snapshot">
      <div class="order-ticket__section-head">
        <span class="order-ticket__section-title">持仓截面</span>
        <span
          v-if="snapshotLabel"
          class="order-ticket__meta"
          data-test="order-ticket-snapshot-at"
        >{{ snapshotLabel }}</span>
        <button
          type="button"
          class="ds-btn ds-btn--ghost ds-btn--sm order-ticket__refresh"
          data-test="order-ticket-refresh"
          :disabled="snapshotLoading"
          aria-label="刷新持仓截面"
          title="刷新持仓截面"
          @click="loadSnapshot"
        >
          <Icon name="Refresh" :size="14" />
        </button>
      </div>
      <p v-if="snapshotError" class="order-ticket__hint order-ticket__hint--warn" data-test="order-ticket-snapshot-error">
        {{ snapshotError }}
      </p>
      <template v-else>
        <p v-if="snapshotTruncated" class="order-ticket__hint" data-test="order-ticket-snapshot-truncated">
          快照行数超过单次拉取上限，截面与候选可能不完整
        </p>
        <table
          v-if="positionView"
          class="ds-table order-ticket__positions"
          data-test="order-ticket-position-table"
        >
          <thead>
            <tr>
              <th>方向</th>
              <th>总</th>
              <th>今</th>
              <th>昨</th>
              <th>冻结</th>
              <th>均价</th>
            </tr>
          </thead>
          <tbody>
            <tr data-test="order-ticket-position-long">
              <td>多</td>
              <td class="num">{{ sideVolume(positionView.long?.volume) }}</td>
              <td class="num">{{ sideVolume(positionView.long?.today_volume) }}</td>
              <td class="num">{{ sideVolume(positionView.long?.yd_volume) }}</td>
              <td class="num">{{ sideVolume(positionView.long?.frozen_volume) }}</td>
              <td class="num">
                {{ positionView.long ? formatTdPrice(positionView.long.price, positionView.long.price_decimals) : '—' }}
              </td>
            </tr>
            <tr data-test="order-ticket-position-short">
              <td>空</td>
              <td class="num">{{ sideVolume(positionView.short?.volume) }}</td>
              <td class="num">{{ sideVolume(positionView.short?.today_volume) }}</td>
              <td class="num">{{ sideVolume(positionView.short?.yd_volume) }}</td>
              <td class="num">{{ sideVolume(positionView.short?.frozen_volume) }}</td>
              <td class="num">
                {{ positionView.short ? formatTdPrice(positionView.short.price, positionView.short.price_decimals) : '—' }}
              </td>
            </tr>
          </tbody>
        </table>
        <p v-else-if="positionEmptyText" class="order-ticket__hint" data-test="order-ticket-position-empty">
          {{ positionEmptyText }}
        </p>
      </template>
    </section>

    <!-- 提交结果：错误优先（role=alert），否则中性提示（role=status） -->
    <p v-if="errorText" class="order-ticket__error" role="alert" data-test="order-ticket-error">
      {{ errorText }}
    </p>
    <p v-else-if="statusText" class="order-ticket__status" role="status" data-test="order-ticket-status">
      {{ statusText }}
    </p>
    <p
      v-else-if="touched && validationError"
      class="order-ticket__hint order-ticket__hint--warn"
      data-test="order-ticket-validation"
    >{{ validationError }}</p>

    <!-- 无二次确认：按钮文案本身就是这一单的动作摘要 -->
    <button
      type="submit"
      class="ds-btn ds-btn--primary ds-btn--lg order-ticket__submit"
      data-test="order-ticket-submit"
      :disabled="!canSubmit"
    >
      {{ pending ? '提交中…' : actionSummary }}
    </button>
  </form>
</template>

<style scoped>
/* 非模态浮窗的内边距已由宿主的 __body 提供（--spacer-12），这里只管字段排布。 */
.order-ticket {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-12);
}

.order-ticket__row {
  display: grid;
  grid-template-columns: 1fr 1fr;
  gap: var(--spacer-12);
}

.order-ticket__field {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  min-width: 0;
}

.order-ticket__label {
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  font-weight: var(--font-weight-medium);
}

.order-ticket__hint {
  margin: 0;
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

/* 「平昨」提示与校验原因：同一中性提示形态，只换语义色——不用告警底色，
   它不是错误，是用户需要知道的一条已知限制。 */
.order-ticket__hint--warn {
  color: var(--status-warning-default);
}

.order-ticket__section {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-4);
  padding-top: var(--spacer-8);
  border-top: var(--border-width-default) solid var(--border-neutral-l1);
}

.order-ticket__section-head {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
}

.order-ticket__section-title {
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  font-weight: var(--font-weight-medium);
}

.order-ticket__meta {
  flex: 1;
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.order-ticket__refresh {
  flex-shrink: 0;
}

/* 浮窗里的迷你持仓表：复用全局 `.ds-table` 排版与 `.num` 的右对齐等宽数字，
   只把单元格内边距压到浮窗尺度。刻意**不**用 `.cell-num` / `.ds-table--dense`：
   那两个类定义在 `dashboard.css` 的 `.dashboard-panel` 作用域下，而浮窗 Teleport 到
   body、没有该祖先 —— 用了不会报错，只会静默不生效（审查实测）。 */
.order-ticket .order-ticket__positions th,
.order-ticket .order-ticket__positions td {
  padding: var(--spacer-4) var(--spacer-8);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.order-ticket .order-ticket__positions th {
  font-size: var(--body-xs-font-size);
}

.order-ticket__error {
  margin: 0;
  color: var(--status-error-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.order-ticket__status {
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.order-ticket__submit {
  width: 100%;
}
</style>
