<script setup lang="ts">
/**
 * 撤单对话框（#556 / 改价 #557；契约 rest §2.9.13、契约 webui-ws §5 第 18 条撤单与第 19 条改价、
 * 契约 td-order，ADR 0066）。
 *
 * 操作者排查挂单时的**主入口**：在仪表盘的委托面板上双击一行（或选中后按 Enter），弹出这一单的
 * 完整信息；可撤的单给出撤单按钮，不可撤的单说明原因。交易数据页委托 tab 自 #737 / ADR 0079
 * 决策 4 起是只读历史视图，没有撤单入口，因此本对话框当前的唯一入口是仪表盘。
 *
 * **窗口该不该打开由调用方判定**（`isCancelDialogOpenable`，#788）：终态行连入口都不渲染，所以
 * 不会走到这里；其余不可撤状态（尤其 `Unknown`）会打开并展示下面那条 blocked 原因。本组件不在
 * 内部再拦一道——收到了行就渲染，原因展示是它唯一的职责。
 *
 * ## 复用既有模态，不新造浮层
 *
 * 用共享 `Modal`：它已把模态的五件事做全了（`aria-modal`、打开时焦点移入、Tab 在框内循环、
 * `body` 滚动锁定、Esc 只关最上层）。撤单是一次会改变账目、且需要用户先看清参数再确认的操作，
 * 正是模态的适用场景（与下单板的**非模态**浮窗相反——那个还要边看行情边填）。
 *
 * ## 等待态只认推送，不轮询
 *
 * 撤单没有独立确认帧：结果由既有委托回报体现（`td_order_report`，状态转 `Cancelled`，
 * 契约 td-data-sync §7）。因此对话框在提交成功后进入等待态，**退出信号只有两个**——
 * - 该 `order_id` 的回报让这一行状态离开可撤集合（父组件经 prop 传下来，store 是唯一数据源）；
 * - 5s 超时。
 *
 * 超时**只提示未确认，绝不判定失败**：柜台拒撤时根本不推回报（只进消息中心，契约
 * td-data-sync §7），那条路径也只能由超时收口（契约 webui-ws §5 第 18 条）。说成「撤单失败」
 * 会让操作者以为单还在挂着然后去下第二笔。
 *
 * ## 改价 = 串行编排（#557）
 *
 * CTP 不支持改价，所以「撤单并重报」是两步改变账目的动作，**没有事务**。编排本身是纯函数状态机
 * （`composables/orderReprice`）加一个运行器（`composables/useOrderReprice`）；本组件只渲染阶段
 * 文案、把点击转给 `submit`、把委托行推送转给 `applyReport`。
 *
 * 关键约束都在状态机里，组件这边不重写一份：**超时绝不自动重报**、**只有 `Cancelled` 才继续
 * 报新单**（`AllTraded` 等表示余量已归零，此时报新单就是凭空造敞口）。
 *
 * ## 本组件不持有委托数据
 *
 * `order` 是 prop 而不是组件内部快照：WS 增量由页面级 store 合并，对话框跟着 prop 重渲染，
 * 因此「撤单成功后状态当场变已撤」不需要组件自己订阅任何东西。
 */
import { computed, onBeforeUnmount, ref, watch } from 'vue'
import Modal from '@/components/shared/Modal.vue'
import { tdApi } from '@/api/td'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import {
  ORDER_CANCEL_REPORT_TIMEOUT_MS,
  ORDER_CANCEL_REPORT_TIMEOUT_TEXT,
  orderCancelAvailability,
  orderCancelErrorText,
  orderCancelFilledText,
} from '@/composables/orderCancel'
import type { OrderCancelAvailability } from '@/composables/orderCancel'
import { orderRepriceAvailability } from '@/composables/orderReprice'
import { useOrderReprice } from '@/composables/useOrderReprice'
import { subscribeOrderTicketReport } from '@/composables/useOrderTicket'
import { useFieldId } from '@/composables/useFieldId'
import {
  formatTdPrice,
  formatTdTime,
  tdDirectionText,
  tdOrderStatusText,
  tdPositionEffectText,
} from '@/composables/tdOrderView'
import type { TdOrderRow } from '@/types/api'

const props = defineProps<{
  /** 要撤的委托；**null = 对话框关闭**。行数据来自页面级 store，随 WS 增量更新 */
  order: TdOrderRow | null
}>()

const emit = defineEmits<{
  close: []
}>()

/**
 * 账户展示名解析（ADR 0056 决策 9）：按 `account_id` 现查配置镜像，`account_name` 空则回落 id。
 * 对话框与委托表用同一个解析器，两处显示同一个名字。
 */
const tdAccounts = useTdAccountsStore()

/**
 * 可撤判定（契约 webui-ws §5 第 18 条）：判定本身在纯函数 `orderCancelAvailability` 里。
 *
 * 关闭态（`order === null`）的占位**不可达**：模板里读 `availability` 的两处都在
 * `<div v-if="order">` / `<template v-if="order" #footer>` 之内，而 `Modal` 本身还有一层
 * `v-if="open"`。它存在只是因为 `computed` 必须有个返回值——**不要**把它当成「可撤但无原因」
 * 的合法形态（可撤分支在类型上根本没有 `reason` 字段）。
 */
const availability = computed<OrderCancelAvailability>(() => (
  props.order === null
    ? { cancellable: false, reason: '' }
    : orderCancelAvailability(props.order)
))

/** 对话框标题：带上合约，读屏用户不必先听正文才知道是哪一单 */
const title = computed<string>(() => (
  props.order === null ? '撤单' : `撤单：${props.order.instrument_id || '未知合约'}`
))

/**
 * 改价可用性（#557 票面 AC）：判定在纯函数 `orderRepriceAvailability` 里。
 *
 * 与 `availability` 一样，关闭态的占位不可达（模板两处都在 `v-if="order"` 之内）。
 */
const repriceAvailability = computed(() => (
  props.order === null
    ? { repriceable: false as const, reason: '' }
    : orderRepriceAvailability(props.order)
))

// ===== 改价串行编排（#557）=====

/**
 * 编排状态与副作用全在 `useOrderReprice`：状态转移由纯函数 reducer 决定（`orderReprice`），
 * 定时器清理与迟到响应的归属判定收在那一个模块里。本组件只做三件薄事——
 * 渲染阶段文案、把点击转给 `submit`、把委托行的推送转给 `applyReport`。
 */
const reprice = useOrderReprice()

/**
 * 新单自己的回报订阅。
 *
 * 必须走 `td_order_report` 的分发而不是 `props.order`：对话框的 `order` 指向**原委托**，
 * 新单的行不会从那里到达。订阅只在挂载期间有效（面板关闭即摘除），与下单板同一手法。
 */
const unsubscribeRepriceReport = subscribeOrderTicketReport(row => reprice.applyNewOrderReport(row))

/**
 * 字段 id 生成器（#233 约定）：「新价格」是本组件唯一的表单字段，`label for` ↔ `input id`
 * 走统一生成器而不是手写静态 id——同一页面若同时挂载多个对话框实例（两个页面各一个），
 * 静态 id 会撞，`<label for>` 只关联文档里第一个匹配项。
 */
const fieldId = useFieldId()

/** 新价格输入（绑定到 composable 的 ref） */
const repricePrice = reprice.price

/** 新价格校验原因 */
const repriceValidation = reprice.validationError

/** 编排进行中：两个动作按钮都禁用（票面 AC） */
const repriceInProgress = reprice.inProgress

/** 阶段文案（`draft` 为空串：未开始时不该有常驻版面） */
const repriceStageMsg = reprice.stageText

/**
 * 点「撤单并重报」：本组件只做「拦截明显不该发的情形」，编排全交给 `useOrderReprice`。
 *
 * `pending` 也算进来：普通撤单在途时，同一笔单不该再走改价路径（两条路径各自等各自的回报，
 * 后到的那个必然拿到与假设不符的状态）。
 */
async function submitReprice(): Promise<void> {
  const order = props.order
  if (order === null || pending.value || repriceInProgress.value) return
  await reprice.submit(order)
}

// ===== 提交与等待态 =====

/** HTTP 在途（很短）与「等回报」是两个阶段，但对用户都是「这一笔撤单还没完」 */
const submitting = ref(false)
/** 已发出撤单、正在等该 order_id 的回报（单值：对话框同一时刻只处理一笔） */
const waitingOrderId = ref<number | null>(null)
const pending = computed<boolean>(() => submitting.value || waitingOrderId.value !== null)

/** 请求失败的可读原因（HTTP 层；回报里的失败不存在——拒撤不推回报） */
const errorText = ref('')

/** 超时提示：只表示未确认（不判定失败，见文件头） */
const timeoutText = ref('')

let reportTimer: ReturnType<typeof setTimeout> | null = null

function clearReportTimer(): void {
  if (reportTimer !== null) {
    clearTimeout(reportTimer)
    reportTimer = null
  }
}

/**
 * 重置到「可再次发起」的干净状态。
 *
 * 换单（父组件把 `order` 换成另一笔）时必须做：否则上一笔的等待态/超时文案会挂在新单上，
 * 让用户以为那笔新单也已经撤了。
 */
function resetTransientState(): void {
  clearReportTimer()
  submitting.value = false
  waitingOrderId.value = null
  errorText.value = ''
  timeoutText.value = ''
}

/** 换单 / 关闭 → 清掉上一笔的瞬时状态（等待态只属于它自己那一笔） */
watch(() => props.order?.order_id ?? null, (next, prev) => {
  if (next === prev) return
  resetTransientState()
  // 改价的编排同样只属于它自己那一笔：否则上一笔的「撤单中」会挂在新单上，新单随后转
  // `Cancelled` 时会被当成「撤单已确认」去报一笔没经过用户确认的新单。
  reprice.reset()
})

/**
 * 同 order_id 的回报让该行**离开可撤集合** → 这一笔已无未成交余量，退出等待态
 * （契约 webui-ws §5 第 18 条）。
 *
 * 判据用 `orderCancelAvailability` 而不是直接比较 `status === 'Cancelled'`：撤单在途时被成交
 * 吃掉是真实存在的竞态，此时该单会转 `AllTraded`；也可能转 `Rejected` / `Unknown` / 父单聚合
 * 终态 `PartTradedCancelled`。这些情形都意味着我方已无事可做，继续等到超时只会给出误导性的
 * 「撤单未确认」。反过来，仍在可撤集合里的状态（含 `PartTraded` 这种中间态）意味着撤单还没生效
 * ——不该提前退出。
 *
 * 这也是「等待态与可撤判定共用同一份纯函数」的理由：两条口径一旦各写一份，就会出现
 * 「按钮已经不可见了但还在等」的错位。`Cancelled` 与上述几种状态之外，没有任何状态能让这一行
 * 走出可撤集合，因此这个判据与「不存在可撤集合」等价。
 */
watch(() => props.order?.status ?? null, () => {
  const order = props.order
  if (order === null) return

  // 改价编排：把这一行的现状交给运行器（仍是同一份推送，不轮询）。
  // 转 `Cancelled` 后按余量重报也发生在它内部——组件不判断「哪一步可以继续」。
  reprice.applyReport(order)

  if (waitingOrderId.value === null) return
  if (order.order_id !== waitingOrderId.value) return
  if (orderCancelAvailability(order).cancellable) return
  clearReportTimer()
  waitingOrderId.value = null
})

async function submit(): Promise<void> {
  const order = props.order
  if (order === null || !availability.value.cancellable || pending.value) return
  resetTransientState()
  submitting.value = true
  try {
    // 路由账户取**这一行自己的** account_id（契约 rest §2.9.13 请求体只有它）。
    // 不用任何全局「当前账户」概念：对话框撤的是哪一单，就发哪一单的账户。
    await tdApi.cancelOrder(order.order_id, { account_id: order.account_id })
    // 请求已写入事件通道 —— 进入等待态，等该 order_id 的回报（不轮询）
    waitingOrderId.value = order.order_id
    clearReportTimer()
    reportTimer = setTimeout(() => {
      reportTimer = null
      if (waitingOrderId.value === null) return
      // 超时只退出等待并提示未确认：柜台拒撤可能压根不推回报，此时「没有结果」才是标准结局
      waitingOrderId.value = null
      timeoutText.value = ORDER_CANCEL_REPORT_TIMEOUT_TEXT
    }, ORDER_CANCEL_REPORT_TIMEOUT_MS)
  } catch (error) {
    // 请求失败（HTTP 非 200）立即退出等待并按 code 分类给原因——这一类是确定的失败
    errorText.value = orderCancelErrorText(error)
  } finally {
    submitting.value = false
  }
}

/** 关闭：清掉瞬时状态，避免下次打开同一笔时看到上一次的超时提示 */
function close(): void {
  resetTransientState()
  reprice.reset()
  emit('close')
}

onBeforeUnmount(() => {
  clearReportTimer()
  unsubscribeRepriceReport()
})
</script>

<template>
  <Modal :open="order !== null" :title="title" @close="close">
    <div v-if="order" class="cancel-order">
      <!-- 这一单的完整信息：判不判撤的依据（票面逐项列出） -->
      <dl class="cancel-order__facts">
        <div class="cancel-order__fact">
          <dt class="cancel-order__key">合约</dt>
          <dd class="cancel-order__value" data-test="cancel-order-instrument">
            {{ order.instrument_id || '—' }}
            <span class="cancel-order__muted">{{ order.exchange_id || '—' }}</span>
          </dd>
        </div>
        <div class="cancel-order__fact">
          <dt class="cancel-order__key">账户</dt>
          <dd class="cancel-order__value" data-test="cancel-order-account" :title="order.account_id">
            {{ tdAccounts.displayName(order.account_id) }}
          </dd>
        </div>
        <div class="cancel-order__fact">
          <dt class="cancel-order__key">方向 / 开平</dt>
          <dd class="cancel-order__value" data-test="cancel-order-direction">
            {{ tdDirectionText(order.direction) }} · {{ tdPositionEffectText(order.position_effect) }}
          </dd>
        </div>
        <div class="cancel-order__fact">
          <dt class="cancel-order__key">委托价</dt>
          <dd class="cancel-order__value cancel-order__value--num" data-test="cancel-order-price">
            {{ formatTdPrice(order.price, order.price_decimals) }}
          </dd>
        </div>
        <div class="cancel-order__fact">
          <dt class="cancel-order__key">已成交 / 总量</dt>
          <dd class="cancel-order__value cancel-order__value--num" data-test="cancel-order-filled">
            {{ orderCancelFilledText(order) }}
          </dd>
        </div>
        <div class="cancel-order__fact">
          <dt class="cancel-order__key">状态</dt>
          <dd class="cancel-order__value" data-test="cancel-order-status">{{ tdOrderStatusText(order.status) }}</dd>
        </div>
        <div class="cancel-order__fact">
          <dt class="cancel-order__key">策略ID</dt>
          <dd class="cancel-order__value" data-test="cancel-order-strategy" :title="order.strategy_id">
            {{ order.strategy_id || '—' }}
          </dd>
        </div>
        <div class="cancel-order__fact">
          <dt class="cancel-order__key">委托编号</dt>
          <dd class="cancel-order__value cancel-order__value--num" data-test="cancel-order-id">{{ order.order_id }}</dd>
        </div>
        <div class="cancel-order__fact">
          <dt class="cancel-order__key">报单时间</dt>
          <dd class="cancel-order__value cancel-order__value--num" data-test="cancel-order-time">{{ formatTdTime(order.time) }}</dd>
        </div>
      </dl>

      <!-- 不可撤：说明原因，不给灰按钮（票面明确） -->
      <p v-if="!availability.cancellable" class="cancel-order__blocked" data-test="cancel-order-blocked">
        {{ availability.reason }}
      </p>

      <!-- 改价（#557）：撤单 + 按余量重报。只在未成交/部分成交时出现；
           不出现时说明原因，同样不给灰按钮。

           只在**这条委托本来可撤**时才渲染「不可改价」说明：对已撤/全成交/废单/未知，
           上面那条 `cancel-order-blocked` 已经给出了根本原因（改价的第一步就是撤单，撤不了则
           这一步也谈不上），再摆一条近乎同义的说明只是重复。真正需要单独解释的是 `Submitting`
           这类「能撤、但还不能改」的中间态。 -->
      <div v-if="repriceAvailability.repriceable" class="cancel-order__reprice" data-test="reprice">
        <div class="cancel-order__reprice-head">
          <label class="cancel-order__key" :for="fieldId('reprice-price')">新价格</label>
          <span class="cancel-order__remaining" data-test="reprice-remaining">
            按未成交余量 {{ repriceAvailability.remaining_volume }} 手重报
          </span>
        </div>
        <div class="ds-input">
          <input
            :id="fieldId('reprice-price')"
            v-model="repricePrice"
            type="text"
            inputmode="decimal"
            data-test="reprice-price"
            placeholder="手输新限价"
            autocomplete="off"
            :disabled="repriceInProgress"
          >
        </div>
        <p
          v-if="repriceValidation"
          class="cancel-order__error"
          role="alert"
          data-test="reprice-validation"
        >{{ repriceValidation }}</p>
        <p class="cancel-order__hint" data-test="reprice-hint">
          柜台不支持改价：先撤掉原委托，确认已撤后再按余量报新单。两步之间可能又有成交，因此不保证改价原子。
        </p>
      </div>
      <p
        v-else-if="availability.cancellable"
        class="cancel-order__blocked"
        data-test="reprice-blocked"
      >不可改价：{{ repriceAvailability.reason }}</p>

      <!-- 编排阶段进度（票面：分阶段可读反馈；失败要说清是哪一步） -->
      <p
        v-if="repriceStageMsg"
        class="cancel-order__stage"
        :class="{ 'cancel-order__stage--failed': reprice.state.value.stage === 'failed' }"
        role="status"
        data-test="reprice-stage"
      >{{ repriceStageMsg }}</p>

      <!-- 等待态：撤单已发出，等该 order_id 的回报 -->
      <p v-if="pending" class="cancel-order__waiting" role="status" data-test="cancel-order-waiting">
        撤单请求已发出，等待柜台回报…
      </p>

      <!-- 超时：只表示未确认，不是失败 -->
      <p v-if="timeoutText" class="cancel-order__timeout" role="status" data-test="cancel-order-timeout">
        {{ timeoutText }}
      </p>

      <!-- 请求失败：确定的失败，带可读原因 -->
      <p v-if="errorText" class="cancel-order__error" role="alert" data-test="cancel-order-error">
        {{ errorText }}
      </p>
    </div>

    <template v-if="order" #footer>
      <button
        type="button"
        class="ds-btn ds-btn--secondary"
        data-test="cancel-order-close"
        @click="close"
      >关闭</button>
      <!-- 改价：编排进行中禁用（票面 AC：按钮在编排进行中禁止再次触发）。
           `pending` 也要算进来——普通撤单在途时同一笔单不该再走改价路径。 -->
      <button
        v-if="repriceAvailability.repriceable"
        type="button"
        class="ds-btn ds-btn--danger"
        data-test="reprice-submit"
        :disabled="repriceInProgress || pending"
        @click="submitReprice"
      >{{ repriceInProgress ? '改价中…' : '撤单并重报' }}</button>
      <!-- 只有可撤时才出现这个按钮；等待态禁用，防止同一笔单被撤两次 -->
      <button
        v-if="availability.cancellable"
        type="button"
        class="ds-btn ds-btn--danger"
        data-test="cancel-order-submit"
        :disabled="pending || repriceInProgress"
        @click="submit"
      >{{ pending ? '撤单中…' : '撤单' }}</button>
    </template>
  </Modal>
</template>

<style scoped>
.cancel-order {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-12);
}

/* 键值两列：键固定宽度，值占余量（价格/手数等宽数字） */
.cancel-order__facts {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: var(--spacer-8) var(--spacer-16);
  margin: 0;
}

.cancel-order__fact {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-2);
  min-width: 0;
}

.cancel-order__key {
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

.cancel-order__value {
  margin: 0;
  color: var(--text-default);
  font-size: var(--body-base-font-size);
  line-height: var(--body-base-line-height);
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.cancel-order__value--num {
  font-family: var(--font-family-metric);
  font-variant-numeric: tabular-nums;
}

.cancel-order__muted {
  color: var(--text-tertiary);
  font-size: var(--body-sm-font-size);
}

/* 不可撤原因：中性偏警示的说明，不是错误红旗（这不是操作失败，是这一单不该撤） */
.cancel-order__blocked {
  margin: 0;
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
  background: var(--bg-overlay-l1);
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.cancel-order__waiting {
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

/* 超时是「未确认」而不是失败：用警示色而不是错误色，避免与 errorText 混淆 */
.cancel-order__timeout {
  margin: 0;
  color: var(--status-warning-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.cancel-order__error {
  margin: 0;
  color: var(--status-error-default);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

/* 改价区块：与信息区同宽的一列（输入框占满，余量说明在标题行右端） */
.cancel-order__reprice {
  display: flex;
  flex-direction: column;
  gap: var(--spacer-6);
  padding: var(--spacer-8) var(--spacer-12);
  border: 1px solid var(--border-neutral-l1);
  border-radius: var(--radius-8);
}

.cancel-order__reprice-head {
  display: flex;
  align-items: baseline;
  justify-content: space-between;
  gap: var(--spacer-8);
}

/* 余量说明用次级色：它是这一单的事实，不是操作提示 */
.cancel-order__remaining {
  color: var(--text-secondary);
  font-family: var(--font-family-metric);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
  font-variant-numeric: tabular-nums;
}

.cancel-order__hint {
  margin: 0;
  color: var(--text-tertiary);
  font-size: var(--body-xs-font-size);
  line-height: var(--body-xs-line-height);
}

/* 阶段进度：进行中用次级色（等待不是问题），失败态才转告警色 */
.cancel-order__stage {
  margin: 0;
  color: var(--text-secondary);
  font-size: var(--body-sm-font-size);
  line-height: var(--body-sm-line-height);
}

.cancel-order__stage--failed {
  color: var(--status-warning-default);
}
</style>
