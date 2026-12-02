/**
 * 改价的**串行编排运行器**（#557；契约 webui-ws §5 第 19 条、契约 rest §2.9.13 → §2.9.12，ADR 0066）。
 *
 * ## 为什么单独成一个 composable
 *
 * 状态转移的判定在纯函数 `orderReprice`（可逐条单测）；剩下的是**副作用编排**：发撤单、武装超时、
 * 收到已撤后发新单、失败收口。这段逻辑有三处容易写错的地方，因此收在一个地方而不是散在组件里：
 *
 * 1. **超时定时器的生命周期**。它必须在每条收口路径上都被清掉——成功、撤单被拒、换单、关闭对话框、
 *    组件卸载、以及「`await` 期间该行已经转了 `Cancelled`」。散在组件里清理（#556 的 `reportTimer`
 *    就是那种形状）迟早漏一条，而漏掉的表现是一个迟到的「撤单未确认」盖住已经成功的结果。
 *    这里唯一一处 `clearTimer()` 由 {@link reset} 与每个收口分支调用。
 * 2. **迟到响应的归属**。撤单/重报都是 `await` 的网络调用；返回时对话框可能已经换单或关闭。
 *    每次请求前记下目标 `order_id`（{@link targetOrderId}），响应到达时比对，不一致就丢弃——
 *    否则上一笔的「新委托编号」会显示在另一笔委托的对话框上。
 * 3. **只有已撤才能重报**。发新单的唯一入口是「收到 `Cancelled` 终态」这一条路径（
 *    {@link applyReport} → {@link runReport}），组件无法凭自己的判断提前触发。
 *
 * ## 与组件状态的关系
 *
 * 本运行器**不持有**委托行（那是页面的 store 的事）：每次推进都要调用方传当前活行进来。
 * 这既是「余量要按最新行算」的要求（撤单期间可能又有成交回报前进 `volume_traded`），
 * 也让运行器本身不需要订阅任何东西。
 */
import { computed, onBeforeUnmount, ref } from 'vue'
import type { Ref } from 'vue'
import { tdApi } from '@/api/td'
import type { TdOrderRow } from '@/types/api'
import {
  orderCancelErrorText,
  ORDER_CANCEL_REPORT_TIMEOUT_MS,
} from './orderCancel'
import { tdAccountErrorStatusOf } from './tdAccountErrors'
import {
  orderRepriceAvailability,
  orderRepriceRemainingVolume,
  repriceCancelOutcome,
  repriceInProgress as repriceInProgressOf,
  repriceInitialState,
  repriceReduce,
  repriceStageText,
  toRepriceOrderBody,
  validateRepricePrice,
  type RepriceEvent,
  type RepriceStage,
  type RepriceState,
} from './orderReprice'
import {
  ORDER_TICKET_REPORT_TIMEOUT_MS,
  orderTicketPlaceErrorText,
  orderTicketRejectedText,
  parseTicketPrice,
} from './orderTicket'

export interface UseOrderRepriceReturn {
  /** 编排状态（纯函数 reducer 的当前值） */
  state: Ref<RepriceState>
  /** 新价格输入（字符串：输入中间态如 `'36.'` 必须是可表示的，理由同下单板草稿） */
  price: Ref<string>
  /** 新价格校验原因（空串 = 合法） */
  validationError: Ref<string>
  /** 编排进行中（撤单中 / 已撤销待重报 / 重报中） */
  inProgress: Ref<boolean>
  /** 阶段文案（`draft` 为空串） */
  stageText: Ref<string>
  /** 点「撤单并重报」 */
  submit(order: TdOrderRow): Promise<void>
  /** 处置一条新的委托行（来自既有回报推送）；`stage` 只在编排进行中才会推进 */
  applyReport(order: TdOrderRow): void
  /**
   * 处置**新单自己**的回报（按新 `order_id` 关联，契约 webui-ws §5 第 17/19 条）。
   *
   * 与 {@link applyReport} 分开是必要的，不是风格问题：对话框的 `order` prop 指向**原委托**，
   * 新单的行不会从那里到达——必须走 `td_order_report` 的分发（`subscribeOrderTicketReport`）。
   * 只关心「被拒」：那是唯一需要告诉操作者、否则面板会一直说「新单已提交」的情况。
   */
  applyNewOrderReport(row: TdOrderRow): void
  /** 全清（换单 / 关闭对话框） */
  reset(): void
}

export function useOrderReprice(): UseOrderRepriceReturn {
  const state = ref<RepriceState>(repriceInitialState())
  const price = ref('')
  const validationError = ref('')
  /**
   * 本次编排针对的委托编号。null = 没有进行中的编排。
   *
   * 不是从 `state` 推出来的：它是「副作用归属」这一独立事实——`await` 返回时要比对它，
   * 而 `state` 在同一时刻可能已是终态。
   */
  const targetOrderId = ref<number | null>(null)

  const inProgress = computed<boolean>(() => repriceInProgressOf(state.value))
  const stageText = computed<string>(() => repriceStageText(state.value))

  /**
   * 撤单阶段的等待超时句柄。
   *
   * 与普通撤单路径的超时**分开**（那一个是 #556 的既有实现）：两条路径互斥，但把两个操作的
   * 生命周期塞进同一个变量迟早互相清掉对方的定时器。
   */
  let cancelTimer: ReturnType<typeof setTimeout> | null = null

  function clearTimer(): void {
    if (cancelTimer !== null) {
      clearTimeout(cancelTimer)
      cancelTimer = null
    }
  }

  function dispatch(event: RepriceEvent): void {
    state.value = repriceReduce(state.value, event)
  }

  function currentStage(): RepriceStage {
    return state.value.stage
  }

  /**
   * 该响应是否仍属于当前这次编排（迟到响应的归属判定，见文件头第 2 点）。
   */
  function stillTargets(orderId: number): boolean {
    return targetOrderId.value === orderId
  }

  /**
   * 撤单已确认 → 按余量发新单（票面：「收到已撤终态后才发新单」）。
   *
   * 余量与其余字段取**调用方传入的当前活行**（不是发起时的快照）：撤单期间可能又有成交回报
   * 让 `volume_traded` 前进，用快照会把已成交部分重复下出去。
   */
  async function runReport(order: TdOrderRow): Promise<void> {
    const targetId = order.order_id
    // 先进入 `reporting`：这样后面任何一种失败都能从 `reporting` 落到 `report_failed`。
    // 反过来说，若在 `cancelled` 阶段就 dispatch `report_failed`，状态机的 `cancelled` 分支
    // 只认 `begin_report`（其余一律 no-op），编排会永久停在「进行中」而两个按钮都被禁用。
    dispatch({ type: 'begin_report' })
    const reportPrice = parseTicketPrice(price.value)
    if (reportPrice === null) {
      // 走不到：价格在 `submit` 里已校验，且编排期间输入框禁用
      dispatch({ type: 'report_failed', detail: '新价格无效', remaining_volume: 0 })
      return
    }
    try {
      const response = await tdApi.placeOrder(toRepriceOrderBody(order, reportPrice))
      if (!stillTargets(targetId)) return
      dispatch({ type: 'report_accepted', new_order_id: response.order_id })
      armReportTimeout(response.order_id)
    } catch (error) {
      if (!stillTargets(targetId)) return
      // 与下单板共用同一套失败文案（同一个端点、同一套预检与错误码）
      dispatch({
        type: 'report_failed',
        detail: orderTicketPlaceErrorText(error),
        // 余量没挂出去：按已撤那一刻的行算（此刻状态是 `Cancelled`，同样过不了
        // `orderRepriceAvailability` 的可改价门，因此直接算余量）
        remaining_volume: orderRepriceRemainingVolume(order),
      })
    }
  }

  /**
   * 点「撤单并重报」：校验价格 → 发撤单 → 等该单转已撤（{@link applyReport} 推进）。
   *
   * 第一步**只做撤单**。「撤单请求已发出」不等于「撤掉了」，因此新单不在这里发。
   */
  async function submit(order: TdOrderRow): Promise<void> {
    if (inProgress.value) return
    if (!orderRepriceAvailability(order).repriceable) return
    const validation = validateRepricePrice(price.value)
    validationError.value = validation
    if (validation !== '') return

    clearTimer()
    state.value = repriceInitialState()
    validationError.value = ''
    targetOrderId.value = order.order_id
    dispatch({ type: 'start' })
    // 超时**在发请求之前**就武装：要等的是「柜台回没回终态」，不是「HTTP 多久返回」。
    // 反过来（`await` 之后才武装）会有一个真实的卡死面：撤单请求如果一直挂着不返回，
    // 阶段就永远停在 `cancelling`，两个动作按钮都被禁用，而超时永远不会触发。
    cancelTimer = setTimeout(() => {
      cancelTimer = null
      if (currentStage() !== 'cancelling') return
      // 超时停在「撤单未确认」：状态机里没有任何边从这里通向重报（票面硬约束）
      dispatch({ type: 'cancel_timeout' })
    }, ORDER_CANCEL_REPORT_TIMEOUT_MS)
    try {
      await tdApi.cancelOrder(order.order_id, { account_id: order.account_id })
      // 等待期间被换单/关闭：这次撤单已不属于任何编排（定时器已由 reset 清掉）
      if (!stillTargets(order.order_id)) return
      // `await` 期间该行可能已经转终态（`applyReport` 推进过阶段，或超时已裁定）：
      // 此时不做任何事——尤其不要重新武装定时器。
    } catch (error) {
      if (!stillTargets(order.order_id)) return
      clearTimer()
      // 撤单请求失败：**只有预检拒绝**才能说成「确定未撤」。
      // 契约 rest §2.9.13 预检 1–5 明确「失败时不写帧」，因此 400/401/403/404/409/503 这组
      // 状态码可以安全断言原委托还在；而网络中断（无 status）、500/502/504（网关/代理故障）
      // 无法证明帧没写出去——此时说「原委托还挂着」会让操作者重下一笔，变成双敞口。
      dispatch(cancelFailureEvent(error))
    }
  }

  /**
   * 撤单请求失败的分类——决定「账上状态能否确定」，这直接决定 UI 敢不敢说「原委托还挂着」。
   *
   * 判据是 HTTP 状态码而不是 `code`：`code` 只覆盖预检的一部分（预检 2 的路径/请求体校验与
   * 预检 3/4 的装配/通道失败都不带 `code`，契约 rest §1），而**能否确定未写帧**是状态码的
   * 性质。这组白名单就是契约 §2.9.13 的预检步骤 1–5 会产生的全部状态码。
   */
  function cancelFailureEvent(error: unknown): RepriceEvent {
    const detail = orderCancelErrorText(error)
    const status = tdAccountErrorStatusOf(error)
    // 契约 rest §2.9.13 预检 1–5：确定未写帧 → 原委托原封不动
    if (status === 400 || status === 401 || status === 403
      || status === 404 || status === 409 || status === 503) {
      return { type: 'cancel_rejected', detail }
    }
    // 其余（无 status 的网络中断 / 5xx 网关故障 / 未登记状态）：帧可能已写出，不编造账上事实
    return { type: 'cancel_unconfirmed', detail }
  }

  /**
   * 处置一条新的委托行（既有 `td_order_report` 推送驱动，**不轮询**）。
   *
   * 两条互不重叠的职责：
   * - 编排进行中（`cancelling`）：把该行现状翻译成状态机事件，转 `Cancelled` 就接着报新单；
   * - 已超时失败之后再来的 `Cancelled`：把「账上状态不确定」升级成确定事实（迟到回报的价值）。
   */
  function applyReport(order: TdOrderRow): void {
    if (!stillTargets(order.order_id)) return

    if (currentStage() === 'cancelling') {
      const outcome = repriceCancelOutcome(order)
      if (outcome === null) return
      clearTimer()
      dispatch(outcome)
      if (currentStage() === 'cancelled') void runReport(order)
      return
    }

    if (state.value.stage === 'failed' && state.value.fail_stage === 'cancel_timeout') {
      if (order.status !== 'Cancelled') return
      // 余量直接算，**不能**走 `orderRepriceAvailability`：那一层的第一道门是「状态是否可改价」，
      // 而已撤的行永远不通过——但这条路径恰恰要报告「已撤之后还剩多少没报出去」。
      dispatch({
        type: 'cancel_confirmed_late',
        remaining_volume: orderRepriceRemainingVolume(order),
      })
    }
  }

  /**
   * 新单的回报超时兜底（契约 webui-ws §5 第 17 条，与下单板同一条口径：建议 5s）。
   *
   * 没有它，`reported` 会是「永久已提交」——回报若因故没来（或该行的推送没有被本对话框看到），
   * 面板会一直说「新单已提交，委托编号 N」而没有任何收口。超时**只提示未确认**，不得说成
   * 下单失败：请求已写入事件通道，柜台结果可能只是晚到。
   */
  function armReportTimeout(orderId: number): void {
    clearTimer()
    cancelTimer = setTimeout(() => {
      cancelTimer = null
      if (state.value.stage !== 'reported') return
      if (state.value.new_order_id !== orderId) return
      dispatch({ type: 'report_unconfirmed' })
    }, ORDER_TICKET_REPORT_TIMEOUT_MS)
  }

  /**
   * 新单自己的回报：只在「已提交」阶段认，且只认那一个 `order_id`。
   *
   * 被拒时把阶段推进到 `reported_rejected`——撤单本身是成功的，因此不能塞进 `failed`；
   * 新委托编号仍要显示，操作者要凭它去委托列表 / 消息中心追这笔废单。
   */
  function applyNewOrderReport(row: TdOrderRow): void {
    const stage = state.value.stage
    if (stage !== 'reported' && stage !== 'reported_unconfirmed') return
    if (row.order_id !== state.value.new_order_id) return
    // 任何回报都收掉超时兜底（否则迟到的「未确认」会盖住已经到达的结果）
    clearTimer()
    const rejected = orderTicketRejectedText(row)
    if (rejected === '') return
    dispatch({ type: 'report_rejected', detail: rejected })
  }

  /**
   * 清掉整条编排（换单 / 关闭对话框）。
   *
   * 价格也清：它是**这一次改价**的输入，换到另一笔委托时沿用它等于替用户填了一个他没有确认过的
   * 价格。`submit` 里重新发起时不走这里——那里只调 `repriceInitialState()`，以便连续两次改价
   * 不必重打价格。
   */
  function reset(): void {
    clearTimer()
    state.value = repriceInitialState()
    validationError.value = ''
    targetOrderId.value = null
    price.value = ''
  }


  onBeforeUnmount(clearTimer)

  return {
    state,
    price,
    validationError,
    inProgress,
    stageText,
    submit,
    applyReport,
    applyNewOrderReport,
    reset,
  }
}
