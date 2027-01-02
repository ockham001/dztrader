<script setup lang="ts">
/**
 * 下单板（#554；契约 rest §2.9.12、契约 td-order、契约 webui-ws §5 第 17 条，ADR 0066）。
 *
 * 浮窗的第一个内容物：`FloatingWindow` 提供「能开、能拖、能关、跨页面存活」，本组件只负责
 * 一张**运维态手工限价单**的表单。它是非模态的——没有遮罩、不锁页面滚动、打开不抢焦点。
 *
 * ## 用户 8080 验收后的信息密度收敛（2026-12-01）
 *
 * 第一版把票面上的「解释性文字」与只读区块都摆了出来（不可用账户原因、平昨提示、价格小数位
 * 参考、持仓截面、回报状态行）。用户验收时指出这些属于交易员常识、应当去掉，并按行情终端
 * 的常规形态重排：
 * - 账户下拉**同时列出未就绪账户**（禁用项 + 原因），不再有单独的说明段落；
 * - 方向改成**红（买）/ 绿（卖）单选按钮**，提交按钮跟随方向同色；
 * - 右列加**行情梯**（涨停 / 卖一 / 最新 / 买一 / 跌停，与「合约…价格」五行对齐）：本系统
 *   未接入行情，值恒为占位「—」，位置留给后续行情接入，不编造数据；
 * - 去掉平昨提示、价格小数位参考、持仓截面整块与常驻状态行；提交回执（委托编号）走常驻
 *   行内文本，等待超时走瞬态 toast，回报只更新等待态、不派生 toast（ADR 0080 / ADR 0098）；
 * - 布局改为交易终端式「左标签 + 右控件 + 右侧行情梯」；浮窗宽度 400（高度仍由内容决定，
 *   `ORDER_TICKET_WINDOW_SIZE` 只提供夹屏标称高度）。
 * 决策记录见 issue #554 的验收反馈评论。
 *
 * ## 关键行为（票面硬约束）
 *
 * - **无二次确认弹窗**：提交按钮的文案就是动作摘要（`买入开仓 3 手`），参数核对由表单承担；
 * - **不自动提交**：双击持仓行只预填（见 `closePrefillFromPosition`），提交只走按钮——
 *   字段内按 Enter 被显式拦下（见 `onFormKeydown`），不让「输入法候选确认」变成一笔真单；
 * - **不做 tick / 最小变动价位校验**：价格与手数只做「能不能构成一笔合法请求」的校验，
 *   业务合法性交柜台裁决（拒单以回报 `Rejected` 状态为数据事实，用户可见提示来自 `NOTIFY_UI`）；
 * - **提交后表单保留**：便于连续下几笔相似的单；按钮进入等待态直到该 `order_id` 的回报
 *   到达或 5s 超时（超时只提示未确认，**不得**说成失败）；
 * - **合约候选自己拉**：打开时拉一次持仓 + 委托列表推导候选与交易所，**不订阅推送、
 *   不复用页面级 store**——页面级 store 的 init/dispose 是视图作用域，挂在壳层之外、
 *   跨路由常驻的面板接进去会被路由切换清零（票面原话）。
 *
 * ## 账户/策略候选为什么读 store 镜像
 *
 * 这两类事实的**唯一真相源**就是 WS 镜像（契约 rest §4 前端义务：登录态只从 `td_rtn_status`
 * 与 progress 取，不从 REST 推导）。本组件只做**只读**消费（`tdAccounts.rows` /
 * `process.statuses` / `process.configs`），不调用任何 store 的 `init()` / `dispose()`——
 * 因此不参与、也不会打断页面级 store 的生命周期；镜像由 WS 帧持续填充，WS 快照到达后即可用
 * （未到达时下拉只有「请选择账户」占位，不把「还没收到」说成「没有账户」）。
 */
import { computed, onBeforeUnmount, onMounted, ref, watch } from 'vue'
import Dropdown, { type DropdownItem } from '@/components/shared/Dropdown.vue'
import { tdApi } from '@/api/td'
import { useFieldId } from '@/composables/useFieldId'
import {
  MANUAL_STRATEGY_ID,
  ORDER_TICKET_REPORT_TIMEOUT_MS,
  ORDER_TICKET_REPORT_TIMEOUT_TEXT,
  emptyOrderTicketDraft,
  orderTicketAccountAvailability,
  orderTicketActionSummary,
  orderTicketDirectionText,
  orderTicketExchangeFor,
  orderTicketInstrumentCandidates,
  orderTicketPlaceErrorText,
  orderTicketStrategyCandidates,
  orderTicketStrategyNotice,
  orderTicketValidationError,
  toPlaceOrderBody,
  type OrderTicketDraft,
  type TicketDirection,
  type TicketPositionEffect,
} from '@/composables/orderTicket'
import { registeredStrategyIds } from '@/composables/strategyIdRule'
import {
  useOrderTicket,
  subscribeOrderTicketReport,
  takeOrderTicketPrefill,
} from '@/composables/useOrderTicket'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { useProcessStore } from '@/stores/process'
import { useToastStore } from '@/stores/toast'
import { tdPositionEffectText } from '@/composables/tdOrderView'
import type { TdOrderRow, TdPositionRow } from '@/types/api'

/**
 * 候选/交易所推断的单次拉取上限（契约 rest §2.9.2 允许 1–1000）。
 * 取上限而不是默认 200：多账户场景下 200 行容易截断，而候选少一个就等于用户手打得更多。
 */
const CANDIDATES_LIMIT = 1000

/**
 * 策略标识的副作用提示（ADR 0066 已知限制 / 票面 AC）。用户验收要求去掉常驻小字，因此
 * 不做可见文案，改为 `title`（鼠标悬浮）+ `aria-describedby` 指向的视觉隐藏文案（键盘/
 * 读屏）：信息仍可发现，但不占版面。
 */
const STRATEGY_SIDE_EFFECT_HINT = '以某个策略 ID 下单，会让该策略进程收到这笔它没下的委托回报'

/** 行情梯的说明（用户明确「有些数据我们没接入，暂时用占位表示」） */
const QUOTES_PLACEHOLDER_HINT = '本系统未接入行情数据，以下为占位'

const ticket = useOrderTicket()
const tdAccounts = useTdAccountsStore()
const processStore = useProcessStore()
const toast = useToastStore()
const fieldId = useFieldId()

/** 表单草稿：挂载时消费一次性预填（双击持仓行留下的参数），否则空白 */
const draft = ref<OrderTicketDraft>(takeOrderTicketPrefill() ?? emptyOrderTicketDraft())

/**
 * 「用户已经动过表单」——校验失败原因只在动过之后显示。
 * 空白打开就挂着一条红色「请选择交易账户」是把表单当错误页。
 */
const touched = ref(false)

// ===== 账户下拉（就绪可选；未就绪也列出并标原因，禁用不可选）=====

/**
 * 账户选项：就绪账户可选、未就绪账户作为**禁用项**展示并带上原因（用户验收要求：
 * 「把没登陆的账户一并放进去，标注为不可选未登录」）。
 */
const accountItems = computed<DropdownItem[]>(() => tdAccounts.rows.map((row) => {
  const availability = orderTicketAccountAvailability(row)
  const name = tdAccounts.displayName(row.account_id)
  return {
    value: row.account_id,
    label: availability.usable ? name : `${name}（${availability.reason}）`,
    disabled: !availability.usable,
  }
}))

const readyAccountIds = computed<string[]>(() => tdAccounts.rows
  .filter(row => orderTicketAccountAvailability(row).usable)
  .map(row => row.account_id))

function onAccountSelect(value: string | number): void {
  touched.value = true
  if (typeof value === 'string') draft.value.account_id = value
}

// ===== 候选（合约 / 交易所 / 运行中策略）=====

const positions = ref<TdPositionRow[]>([])
const orders = ref<TdOrderRow[]>([])

/** 合约候选（持仓 ∪ 委托） */
const instrumentCandidates = computed<string[]>(() => (
  orderTicketInstrumentCandidates(positions.value, orders.value)
))

/** 合约所属交易所（候选行推断；手输未知合约显示占位「—」，不猜） */
const exchange = computed<string | null>(() => (
  orderTicketExchangeFor(draft.value.instrument_id, positions.value, orders.value)
))

/** 策略候选 = 运行中策略条目（process_config `category == "strategy"`）的 name（策略 ID） */
const strategyCandidates = computed<string[]>(() => (
  orderTicketStrategyCandidates(processStore.statuses, processStore.configs)
))

/** 全部已注册策略 ID（含未运行；只用于大小写规范化，不进入运行中候选） */
const allRegisteredStrategyIds = computed<string[]>(() => (
  registeredStrategyIds(processStore.configs)
))

/**
 * 策略 ID 即时提示（契约 rest §4 / webui-ws §5 第 27 条）：合法但未匹配已注册策略时
 * 显示「未匹配到已注册策略，将按原样归属」；`/manual`、空值、已命中（含大小写变体）
 * 与非法值不显示（非法值由既有校验行提示）。不等 `touched`，输入即反馈。
 */
const strategyNotice = computed<string>(() => (
  orderTicketStrategyNotice(draft.value, allRegisteredStrategyIds.value)
))

/**
 * 拉一次持仓 + 委托列表，仅用于合约候选与交易所推断。
 *
 * **不订阅、不复用页面级 store**（票面硬约束）；拉取失败也不打扰用户——候选缺失只意味着
 * 需要手输合约，不影响下单本身。
 */
async function loadCandidates(): Promise<void> {
  const [positionsResult, ordersResult] = await Promise.allSettled([
    tdApi.getPositions({ limit: CANDIDATES_LIMIT }),
    tdApi.getOrders({ limit: CANDIDATES_LIMIT }),
  ])
  positions.value = positionsResult.status === 'fulfilled' && positionsResult.value.available
    ? positionsResult.value.items
    : []
  orders.value = ordersResult.status === 'fulfilled' && ordersResult.value.available
    ? ordersResult.value.items
    : []
}

// ===== 方向 / 开平 =====

/** 方向单选：红=买、绿=卖（用户验收要求，颜色见表单样式） */
const directionOptions: { value: TicketDirection; label: string }[] = [
  { value: 'Long', label: orderTicketDirectionText('Long') },
  { value: 'Short', label: orderTicketDirectionText('Short') },
]

/** 开平下拉：显式四选、默认开仓、**不提供自动开平**——手工下单端点只出显式开平（ADR 0066）。
 *  AUTO 本身已在 td 网关侧支持（#580 / ADR 0069），这里不开放属本端点的范围，不是能力缺失。 */
const positionEffectItems: DropdownItem[] = [
  { value: 'Open', label: tdPositionEffectText('Open') },
  { value: 'Close', label: tdPositionEffectText('Close') },
  { value: 'CloseToday', label: tdPositionEffectText('CloseToday') },
  { value: 'CloseYesterday', label: tdPositionEffectText('CloseYesterday') },
]

const POSITION_EFFECTS: readonly TicketPositionEffect[] = [
  'Open', 'Close', 'CloseToday', 'CloseYesterday',
]

function onPositionEffectSelect(value: string | number): void {
  touched.value = true
  if (POSITION_EFFECTS.includes(value as TicketPositionEffect)) {
    draft.value.position_effect = value as TicketPositionEffect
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

/** 提交按钮跟随买卖方向用红/绿（用户验收要求） */
const submitClass = computed<string>(() => (
  draft.value.direction === 'Long'
    ? 'order-ticket__submit order-ticket__submit--buy'
    : 'order-ticket__submit order-ticket__submit--sell'
))

/** 最近一次提交的 order_id（超时后迟到的回报仍能认领，只用于结束等待态、不派生 toast） */
const lastOrderId = ref<number | null>(null)

/**
 * 提交结果行（空串 = 不显示）：「已提交，委托编号 N」。
 *
 * ADR 0080 决策 4：委托编号是用户必须留存/核对的信息（对账、报柜台），瞬态 toast 会自己
 * 消失，因此用**常驻行内文本**。等待回报超时仍走本地 toast；回报本身（含拒单）只更新等待
 * 态、不派生 toast——失败提示统一来自 `NOTIFY_UI`（ADR 0098 / #1311），委托列表是权威。
 * 下一次提交/换合约重置时清空（见 `watch(ticket.prefill)` 与提交失败分支）。
 */
const submitResultText = ref('')

let reportTimer: ReturnType<typeof setTimeout> | null = null
let unsubscribeReport: (() => void) | null = null

/**
 * 在 HTTP 响应回来**之前**就到达的回报。
 *
 * POST 是 fire-and-forget，dzweb 写帧后立刻返回，而回报要绕柜台一圈——正常情况下回报更晚。
 * 但这只是**时序上的通常**，不是协议保证：派单响应若因调度延迟晚于回报，严格按「先设
 * pending 再收回报」实现会错过它，然后白等 5s。这里暂存早到的行，响应到达时按 order_id 认领。
 */
const earlyReports = new Map<number, TdOrderRow>()

function clearReportTimer(): void {
  if (reportTimer !== null) {
    clearTimeout(reportTimer)
    reportTimer = null
  }
}

/**
 * 用一条已确认属于本笔的回报退出等待态（契约 webui-ws §5 第 17 条）。
 *
 * `ORDER_REPORT` 是数据面，只负责关闭等待态；不读取 `remark`、不生成 toast（ADR 0098 / #1311）。
 */
function settleWithReport(): void {
  clearReportTimer()
  pendingOrderId.value = null
}

/** 收到该 order_id 的回报：退出等待态（契约 webui-ws §5 第 17 条） */
function onOrderReport(row: TdOrderRow): void {
  if (pendingOrderId.value !== null) {
    if (row.order_id === pendingOrderId.value) settleWithReport()
    return
  }
  // 还在等 HTTP 响应：先记下来，响应到达时按 order_id 认领（见 earlyReports）
  if (submitting.value) {
    earlyReports.set(row.order_id, row)
    return
  }
  // 超时之后迟到的回报：仍认领（只可能来自最近一次提交），只收尾等待态、不派生 toast
  if (lastOrderId.value !== null && row.order_id === lastOrderId.value) settleWithReport()
}

async function submit(): Promise<void> {
  touched.value = true
  if (!canSubmit.value) return
  earlyReports.clear()
  submitting.value = true
  try {
    const response = await tdApi.placeOrder(toPlaceOrderBody(draft.value, allRegisteredStrategyIds.value))
    // 表单内容保留（票面：便于连续下几笔相似的单）；等待态挂在这笔的 order_id 上
    lastOrderId.value = response.order_id
    pendingOrderId.value = response.order_id
    const early = earlyReports.get(response.order_id)
    earlyReports.delete(response.order_id)
    if (early) {
      // 回报先到：直接收口，不再等 5s
      settleWithReport()
      return
    }
    // 即时反馈走**常驻行内结果行**（ADR 0080 决策 4）：委托编号是用户必须留存/核对的信息
    // （要拿去对账、报给柜台），瞬态 toast 会自己消失——
    // 面板 2026-12-01 验收时去掉的是「常驻状态行承载回报结果」，不是「不显示委托编号」；
    // 等待回报超时仍走本地 toast；回报结果只更新等待态、不派生 toast（ADR 0098 / #1311）。
    submitResultText.value = `已提交，委托编号 ${response.order_id}`
    clearReportTimer()
    reportTimer = setTimeout(() => {
      reportTimer = null
      if (pendingOrderId.value === null) return
      // 超时只退出等待：请求已写入事件通道，柜台结果可能只是晚到——不得说成失败
      pendingOrderId.value = null
      toast.warning(ORDER_TICKET_REPORT_TIMEOUT_TEXT)
    }, ORDER_TICKET_REPORT_TIMEOUT_MS)
  } catch (error) {
    submitResultText.value = ''
    toast.error(orderTicketPlaceErrorText(error))
  } finally {
    submitting.value = false
  }
}

// ===== 生命周期 =====

/** 已打开时被再次双击打开（换合约原地替换）：接管新预填并重置上一次的等待态 */
watch(() => ticket.prefill.value, (incoming) => {
  if (incoming === null) return
  draft.value = { ...incoming }
  touched.value = false
  pendingOrderId.value = null
  lastOrderId.value = null
  submitResultText.value = ''
  earlyReports.clear()
  clearReportTimer()
})

onMounted(() => {
  unsubscribeReport = subscribeOrderTicketReport(onOrderReport)
  void loadCandidates()
})

onBeforeUnmount(() => {
  unsubscribeReport?.()
  unsubscribeReport = null
  earlyReports.clear()
  clearReportTimer()
})

/**
 * 阻止**输入框内的 Enter 隐式提交**（原生 form 的默认行为）。
 *
 * 为什么必须拦：提交就是真金白银的真实委托，而「无二次确认弹窗」的设计把核对责任交给了
 * 按钮文案。输入框里按 Enter 触发的是同一个 submit——键盘用户以为在换行/选候选（中文输入法
 * 的候选确认也是 Enter），结果直接发单。因此：字段内的 Enter 一律不提交；提交只走按钮
 * （按钮聚焦时 Enter/Space 由浏览器转成 click，不经过这里）。
 */
function onFormKeydown(event: KeyboardEvent): void {
  const target = event.target
  if (!(target instanceof HTMLElement)) return
  if (target.tagName === 'BUTTON') return
  if (event.key !== 'Enter') return
  event.preventDefault()
}
</script>

<template>
  <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- form 不是控件：这里用**事件委托**拦下字段内的 Enter 隐式提交（真实委托只能走按钮），交互目标本身是 input/radio -->
  <form
    class="order-ticket"
    data-test="order-ticket"
    novalidate
    @submit.prevent="submit"
    @keydown="onFormKeydown"
    @input="touched = true"
  >
    <!-- 逐行「左标签 + 右控件」，右列从「合约」行起挂行情梯（用户参考的交易终端布局）。
         行情数据本系统尚未接入：五格恒为占位「—」，位置留给后续接入，不编造数据。 -->
    <div class="order-ticket__grid">
      <label class="order-ticket__label" :for="fieldId('account')">账户</label>
      <div class="order-ticket__control">
        <Dropdown
          :id="fieldId('account')"
          data-test="order-ticket-account"
          :items="accountItems"
          :model-value="draft.account_id"
          placeholder="请选择账户"
          @update:model-value="onAccountSelect"
        />
      </div>

      <label class="order-ticket__label" :for="fieldId('strategy')">策略ID</label>
      <div class="order-ticket__control">
        <div class="ds-input" :title="STRATEGY_SIDE_EFFECT_HINT">
          <input
            :id="fieldId('strategy')"
            v-model="draft.strategy_id"
            type="text"
            data-test="order-ticket-strategy"
            :placeholder="MANUAL_STRATEGY_ID"
            autocomplete="off"
            :list="fieldId('strategy-candidates')"
            :aria-describedby="fieldId('strategy-hint')"
          >
          <datalist :id="fieldId('strategy-candidates')">
            <option v-for="candidate in strategyCandidates" :key="candidate" :value="candidate" />
          </datalist>
        </div>
        <span :id="fieldId('strategy-hint')" class="order-ticket__sr-only">{{ STRATEGY_SIDE_EFFECT_HINT }}</span>
      </div>

      <label class="order-ticket__label" :for="fieldId('instrument')">合约</label>
      <div class="order-ticket__control">
        <div class="ds-input order-ticket__instrument">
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
        <!-- 交易所从持仓/委托行推断；未知合约显示占位「—」，不猜。代码最长 5 字符（CFFEX），
             chip 按内容取宽（min-width 保证「—」时也有稳定占位宽度），溢出裁剪兜底。 -->
        <span class="ds-input order-ticket__exchange" data-test="order-ticket-exchange">
          <span class="order-ticket__sr-only">交易所：</span>
          <span class="order-ticket__exchange-value" data-test="order-ticket-exchange-value">{{ exchange ?? '—' }}</span>
        </span>
      </div>

      <span :id="fieldId('direction-label')" class="order-ticket__label">买卖</span>
      <div class="order-ticket__control">
        <div
          class="order-ticket__directions"
          role="radiogroup"
          :aria-labelledby="fieldId('direction-label')"
        >
          <label
            v-for="option in directionOptions"
            :key="option.value"
            class="ds-radio order-ticket__direction"
            :class="`order-ticket__direction--${option.value === 'Long' ? 'buy' : 'sell'}`"
          >
            <input
              v-model="draft.direction"
              type="radio"
              name="order-ticket-direction"
              :value="option.value"
              :data-test="`order-ticket-direction-${option.value === 'Long' ? 'buy' : 'sell'}`"
            >
            <span class="ds-radio__dot"></span>
            <span class="order-ticket__direction-label">{{ option.label }}</span>
          </label>
        </div>
      </div>

      <label class="order-ticket__label" :for="fieldId('position-effect')">开平</label>
      <div class="order-ticket__control">
        <Dropdown
          :id="fieldId('position-effect')"
          data-test="order-ticket-position-effect"
          :items="positionEffectItems"
          :model-value="draft.position_effect"
          @update:model-value="onPositionEffectSelect"
        />
      </div>

      <label class="order-ticket__label" :for="fieldId('volume')">数量</label>
      <div class="order-ticket__control">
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

      <label class="order-ticket__label" :for="fieldId('price')">价格</label>
      <div class="order-ticket__control">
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
      </div>

      <!-- 行情梯：与「合约」到「价格」五行对齐（占位，不编造数据） -->
      <div
        class="order-ticket__quotes"
        data-test="order-ticket-quotes"
        :title="QUOTES_PLACEHOLDER_HINT"
        :aria-describedby="fieldId('quotes-hint')"
      >
        <div class="order-ticket__quote">
          <span class="order-ticket__quote-label">涨停</span>
          <span
            class="order-ticket__quote-value order-ticket__quote-value--rise"
            data-test="order-ticket-quote-limit-up"
          >—</span>
        </div>
        <div class="order-ticket__quote">
          <span class="order-ticket__quote-label">卖一</span>
          <span
            class="order-ticket__quote-value order-ticket__quote-value--fall"
            data-test="order-ticket-quote-ask"
          >—</span>
        </div>
        <div class="order-ticket__quote">
          <span class="order-ticket__quote-label">最新</span>
          <span class="order-ticket__quote-value" data-test="order-ticket-quote-last">—</span>
        </div>
        <div class="order-ticket__quote">
          <span class="order-ticket__quote-label">买一</span>
          <span
            class="order-ticket__quote-value order-ticket__quote-value--rise"
            data-test="order-ticket-quote-bid"
          >—</span>
        </div>
        <div class="order-ticket__quote">
          <span class="order-ticket__quote-label">跌停</span>
          <span
            class="order-ticket__quote-value order-ticket__quote-value--fall"
            data-test="order-ticket-quote-limit-down"
          >—</span>
        </div>
      </div>
      <span :id="fieldId('quotes-hint')" class="order-ticket__sr-only">{{ QUOTES_PLACEHOLDER_HINT }}</span>
    </div>

    <p
      v-if="touched && validationError"
      class="order-ticket__validation"
      data-test="order-ticket-validation"
    >{{ validationError }}</p>

    <!-- 策略 ID 未匹配提示（契约 rest §4）：合法但未注册属允许原样归属，不阻止提交，只可见提示 -->
    <p
      v-if="strategyNotice"
      class="order-ticket__strategy-notice"
      role="status"
      data-test="order-ticket-strategy-notice"
    >{{ strategyNotice }}</p>

    <!-- 提交结果行（ADR 0080 决策 4）：委托编号是用户必须留存/核对的信息，
         走常驻行内文本而不是瞬态 toast。等待回报超时仍走本地 toast；回报不派生 toast（ADR 0098）。 -->
    <p
      v-if="submitResultText"
      class="order-ticket__result"
      role="status"
      data-test="order-ticket-result"
    >{{ submitResultText }}</p>

    <!-- 无二次确认：按钮文案本身就是这一单的动作摘要，颜色跟随买卖方向 -->
    <button
      type="submit"
      class="ds-btn ds-btn--lg"
      :class="submitClass"
      data-test="order-ticket-submit"
      :disabled="!canSubmit"
    >{{ pending ? '提交中…' : actionSummary }}</button>
  </form>
</template>

<style scoped>
/* 交易终端式逐行布局（#554 用户第二轮验收：参考截图的「左标签 + 右控件 + 右侧行情梯」）。
   三列：标签列宽自适应、控件列吃掉剩余宽度、行情列按内容收窄；行间距 spacer-6（6px），
   控件行高沿用 ds-input / Dropdown 的 32px。所有值走 token。 */
/* #1119 下单板禁选（DESIGN.md「Order ticket → Text selection is off, editing is on」）：
   仅在面板根禁用文本选择（含 -webkit- 前缀）并抑制非编辑区的长按调用菜单；规则以
   `.order-ticket` 为根，不外溢到其它浮窗/模态。input/textarea/select/[contenteditable]
   在下方恢复 user-select: text 与默认长按菜单，字段保持可选可编辑。 */
.order-ticket {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-8);
  user-select: none;
  -webkit-user-select: none;
  -webkit-touch-callout: none;
}

.order-ticket input,
.order-ticket textarea,
.order-ticket select,
.order-ticket [contenteditable] {
  user-select: text;
  -webkit-user-select: text;
  -webkit-touch-callout: default;
}

.order-ticket__grid {
  display: grid;
  grid-template-columns: max-content minmax(0, 1fr) max-content;
  column-gap: var(--spacer-8);
  row-gap: var(--spacer-6);
  align-items: center;
}

.order-ticket__label {
  /* 显式列位：标签列 + 控件列成对占一行；行情梯（第三列）自己按行跨（见 __quotes）。
     不写显式列时会退化成「按 3 列顺排」，控件会漂到行情列去。 */
  grid-column: 1;
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
  white-space: nowrap;
}

.order-ticket__control {
  grid-column: 2;
  display: flex;
  align-items: center;
  gap: var(--spacer-6);
  min-width: 0;
}

/* 合约输入框吃掉控件列，交易所 chip 宽度按内容（最长 5 字符 CFFEX），不挤压输入框 */
.order-ticket__instrument {
  flex: 1;
  min-width: 0;
}

.order-ticket .order-ticket__exchange {
  flex: 0 0 auto;
  /* ds-input 的 width:100% 要复位，否则「按内容取宽」失效；省略号挂到内部文本 span
     （flex 容器上的 text-overflow 不生效）。 */
  width: auto;
  justify-content: center;
  min-width: var(--spacer-40);
  max-width: var(--spacer-64);
  padding: 0 var(--spacer-4);
  color: var(--text-secondary);
  font-family: var(--font-family-metric);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  font-variant-numeric: tabular-nums;
  white-space: nowrap;
}

.order-ticket__exchange-value {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

/* 行情梯：网格第三列，从「合约」行跨到「价格」行。
   已知近似：五行按 1fr 等分，而表单「买卖」行因单选框略高（桌面 36px vs 其余 32px），
   逐行中心误差 ≤2px（光标/粗指针下更大）——桌面视觉可接受，故不引入 subgrid/逐行摆位
   的复杂度（回归风险高于 2px 收益）。 */
.order-ticket__quotes {
  grid-column: 3;
  grid-row: 3 / span 5;
  /* 父网格 align-items:center 会把跨行元素缩到内容高，行情梯就和五行对不齐了——
     显式拉伸到跨行区域，内部 5 个 1fr 行才与「合约…价格」五行逐一对应。 */
  align-self: stretch;
  display: grid;
  grid-template-rows: repeat(5, 1fr);
  row-gap: var(--spacer-6);
  min-width: 0;
}

.order-ticket__quote {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: var(--spacer-6);
  white-space: nowrap;
}

.order-ticket__quote-label {
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.order-ticket__quote-value {
  color: var(--text-default);
  font-family: var(--font-family-metric);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  font-variant-numeric: tabular-nums;
}

.order-ticket__quote-value--rise {
  color: var(--color-rise);
}

.order-ticket__quote-value--fall {
  color: var(--color-fall);
}

/* ===== 买卖（红买 / 绿卖）===== */
.order-ticket__directions {
  display: flex;
  align-items: center;
  gap: var(--spacer-16);
  min-height: var(--spacer-32);
}

/* 紧凑行内单选：只在精确指针（鼠标/触控板）下压缩行高；触摸端必须保留
   components.css 的 44px 触摸目标——scoped 选择器特异性高于那里的媒体查询规则，
   所以密度覆盖本身也要包进 pointer: fine，否则粗指针会被静默压到 36px。 */
@media (pointer: fine) {
  .order-ticket .ds-radio.order-ticket__direction {
    min-height: var(--spacer-32);
  }
}

.order-ticket .ds-radio.order-ticket__direction {
  font-size: var(--body-base-font-size);
  font-weight: var(--font-weight-strong);
}

/* 买卖两侧标签**常驻**红绿（市场惯例：红色=买、绿色=卖），不只在选中时染色 */
.order-ticket__direction--buy .order-ticket__direction-label {
  color: var(--color-rise);
}

.order-ticket__direction--sell .order-ticket__direction-label {
  color: var(--color-fall);
}

.order-ticket__direction--buy input:checked + .ds-radio__dot {
  border-color: var(--color-rise);
}

.order-ticket__direction--buy input:checked + .ds-radio__dot::after {
  background: var(--color-rise);
}

.order-ticket__direction--sell input:checked + .ds-radio__dot {
  border-color: var(--color-fall);
}

.order-ticket__direction--sell input:checked + .ds-radio__dot::after {
  background: var(--color-fall);
}

/* ===== 校验原因（只在动过表单后出现；不是解释性文案，是提交被拦住的原因）===== */
.order-ticket__validation {
  margin: 0;
  color: var(--status-warning-default);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

/* ===== 策略 ID 未匹配提示（合法但未注册，允许按原样归属；不阻止提交）===== */
.order-ticket__strategy-notice {
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

/* ===== 提交结果行（ADR 0080 决策 4）：委托编号常驻可截图，不是瞬态 toast ===== */
.order-ticket__result {
  margin: 0;
  color: var(--status-success-default);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  font-variant-numeric: tabular-nums;
}

/* ===== 提交按钮：跟随买卖方向用红/绿 ===== */
.order-ticket__submit {
  width: 100%;
  height: var(--spacer-40);
  /* #1372：文字随主题翻色（--text-onaccent：浅 #FFFFFF / 深 #151517），红/绿实心底
     两主题均过 4.5:1（浅 rise 5.04 / fall 4.96，深 rise 5.89 / fall 6.72；
     20px + 600 的 WCAG 大字号口径 3:1 也满足）。 */
  font-size: var(--body-lg-font-size);
  line-height: var(--body-lg-line-height);
  font-weight: var(--font-weight-strong);
  border: var(--border-width-default) solid transparent;
}

.order-ticket__submit--buy {
  background: var(--color-rise);
  border-color: var(--color-rise);
  color: var(--text-onaccent);
}

/* #1375：hover 仅细指针设备生效，防触摸粘滞 */
@media (hover: hover) {
  .order-ticket__submit--buy:hover:not([disabled]) {
    background: color-mix(in srgb, var(--color-rise) 88%, var(--text-default));
    border-color: color-mix(in srgb, var(--color-rise) 88%, var(--text-default));
  }
}

.order-ticket__submit--sell {
  background: var(--color-fall);
  border-color: var(--color-fall);
  color: var(--text-onaccent);
}

/* #1375：hover 仅细指针设备生效，防触摸粘滞 */
@media (hover: hover) {
  .order-ticket__submit--sell:hover:not([disabled]) {
    background: color-mix(in srgb, var(--color-fall) 88%, var(--text-default));
    border-color: color-mix(in srgb, var(--color-fall) 88%, var(--text-default));
  }
}

.order-ticket__submit[disabled] {
  background: var(--bg-invert-disabled);
  border-color: transparent;
  color: var(--text-oninvert-disabled);
  cursor: not-allowed;
}

/* 视觉隐藏但可被读屏/键盘感知（行情梯与策略副作用的说明文案）：不占版面，不丢信息 */
.order-ticket__sr-only {
  position: absolute;
  width: 1px;
  height: 1px;
  padding: 0;
  overflow: hidden;
  clip-path: inset(50%);
  white-space: nowrap;
  border: 0;
}
</style>
