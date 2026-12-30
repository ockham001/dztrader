/**
 * 改价的**纯函数层与串行编排状态机**（#557；契约 webui-ws §5 第 19 条、契约 rest §2.9.13 撤单
 * → §2.9.12 下单，ADR 0066）。
 *
 * ## 为什么改价必须是一个状态机
 *
 * CTP 不支持改价，因此「改价」= **撤单 + 按余量重报**，两步都改变账目且**没有事务**。任何
 * 「先发新单再撤旧单」或「撤单还没确认就报新单」的实现都可能在同一合约上留下两份相反方向的
 * 敞口——这不是慢一拍的问题，是真实资金的双倍风险。票面因此把编排定成**串行**：
 *
 * ```
 * draft ──start──▶ cancelling ──cancel_confirmed──▶ cancelled ──begin_report──▶ reporting
 *                      │                                                          │
 *                      ├──cancel_timeout───────────▶ failed(cancel_timeout)       │
 *                      │      └──cancel_confirmed_late──▶ failed(..._confirmed)   │
 *                      ├──cancel_rejected──────────▶ failed(cancel_rejected)      │
 *                      ├──cancel_lost_remaining────▶ failed(cancel_filled)        │
 *                      └──cancel_lapsed────────────▶ failed(cancel_lapsed)        │
 *                                                                                │
 *                                       reporting ──report_accepted──▶ reported  │
 *                                       reporting ──report_failed────▶ failed(report_failed)
 * ```
 *
 * 三条不可协商的性质，都直接编码在 {@link repriceReduce} 里：
 * 1. **超时绝不自动重报**：`cancel_timeout` 只能去 `failed`，状态机里没有任何边从它回到
 *    `cancelled`/`reporting`（没确认撤掉就报新单，等于可能双倍敞口）。超时之后才到的
 *    `Cancelled` 也只把「不确定」升级成「已确认、已错过重报」，不会回头重报。
 * 2. **进入 `cancelled` 的唯一入口是 `cancel_confirmed`**：该事件由既有 `td_order_report`
 *    推送驱动（不轮询），判据见 {@link repriceCancelOutcome}。
 * 3. **非法转移是 no-op**：迟到的推送、重复点击、换单后的残留事件都不会把状态推到别处。
 *
 * ## 为什么失败分支必须分开
 *
 * 票面原话：「撤单未成功、未重报」与「已撤销、重报失败」**对账后果完全不同**——前者账上还是
 * 原来那一笔（余量仍挂着），后者账上已经没有这一笔了（余量不在任何地方挂着）。合并成一个
 * `failed` 会让操作者按错误的前提去对账，所以失败态额外携带 {@link RepriceFailStage} 与
 * 「还剩多少余量」。
 *
 * ## 为什么余量在这里算而不是取委托量
 *
 * 重报数量必须是**未成交余量**（委托量 − 已成交量）。用原始委托量会把已经成交的部分重复下
 * 出去——那是凭空多出一份方向性敞口。计算见 {@link orderRepriceRemainingVolume}。
 */
import type { TdOrderRow, TdPlaceOrderBody } from '@/types/api'
import { parseTicketPrice } from './orderTicket'

/**
 * 一笔委托的**未成交余量** = 委托量 − 已成交量。
 *
 * 脏数据（`volume_traded > volume`，理论上不该出现，但 WS 增量与基线合并的中间态可能短暂如此）
 * 按 **0** 处理：负手数在新单里没有任何合法语义，而「不知道余量」时最安全的动作是不报单。
 */
export function orderRepriceRemainingVolume(
  row: Pick<TdOrderRow, 'volume' | 'volume_traded'>,
): number {
  const remaining = row.volume - row.volume_traded
  return Number.isFinite(remaining) && remaining > 0 ? Math.trunc(remaining) : 0
}

/**
 * 改价入口判定结果（可判别联合，理由同 `orderCancel.OrderCancelAvailability`：
 * 「可用却没原因」「不可用却没原因」两种非法态在类型层面不可表示）。
 */
export type OrderRepriceAvailability =
  | { repriceable: true; remaining_volume: number }
  | { repriceable: false; reason: string }

/**
 * 一笔委托能否改价 + 不能改的原因（票面 AC：已撤 / 全部成交 / 废单 / 未知不提供改价入口）。
 *
 * **来源（`strategy_id`）不参与判定**（#788）：外部委托与平台本地委托一视同仁，能不能改价只由
 * 状态与未成交余量决定；原委托的归属按 {@link toRepriceOrderBody} 沿用到新单
 * （`/external` 以显式空串透传、服务端归一为 `/external`，#1309）。
 *
 * `Submitting` 比 `NotTraded` 少一档的理由：票面把改价限定在「未成交或部分成交」——
 * 提交中的单还没有任何回报状态可依赖，操作者看到的价格/成交量都可能是错的，此时按它算出的
 * 余量重报等于拿一个未确认的数字下真单。它仍可撤单（撤单不需要算余量）。
 */
export function orderRepriceAvailability(
  row: Pick<TdOrderRow, 'status' | 'volume' | 'volume_traded'>,
): OrderRepriceAvailability {
  switch (row.status) {
    case 'NotTraded':
    case 'PartTraded':
      break
    case 'Submitting':
      return { repriceable: false, reason: '委托提交中，尚无回报状态可依赖（只能撤单）' }
    case 'AllTraded':
      return { repriceable: false, reason: '该委托已全部成交，没有可重报的余量' }
    case 'Cancelled':
      return { repriceable: false, reason: '该委托已撤单，没有可重报的余量' }
    case 'Rejected':
      return { repriceable: false, reason: '该委托已被柜台拒绝（废单），无可重报余量' }
    case 'PartTradedCancelled':
      // 终态（部分成交后全部撤销）：没有可重报的余量，且不是「读不懂」的未知态，
      // 因此不能落进 default 的「无法识别」——那会让操作者以为数据异常。
      return { repriceable: false, reason: '该委托部分成交后已撤销，没有可重报的余量' }
    case 'Unknown':
      return {
        repriceable: false,
        reason: '委托状态未知（网关无法识别柜台返回的状态码），无法确定可重报余量',
      }
    default:
      return { repriceable: false, reason: '委托状态无法识别，不可改价' }
  }
  const remaining = orderRepriceRemainingVolume(row)
  if (remaining <= 0) {
    return { repriceable: false, reason: '该委托已无可重报余量（成交与撤单竞态的结果）' }
  }
  return { repriceable: true, remaining_volume: remaining }
}

/**
 * 新价格校验：空串 = 合法。
 *
 * 复用下单板的 `parseTicketPrice`（十进制正数、拒绝 `1e3` / `.5` / `1.` / `-1`）——同一个
 * 端点、同一套字段口径，前端不能因为入口不同就收一套放一套。tick / 涨跌停仍不校验（ADR 0066，
 * 由柜台裁决）。
 */
export function validateRepricePrice(raw: string): string {
  const text = raw.trim()
  if (text === '') return '请填写新价格'
  if (parseTicketPrice(text) === null) return '价格格式不正确：请输入大于 0 的十进制数字'
  return ''
}

/**
 * 失败是否**确定没有写帧**（决定 UI 敢不敢断言「账上原封不动」）。
 *
 * 判据是 HTTP 状态码而不是 `code`：契约 rest §1 的 `code` 只覆盖预检的一部分（路径/请求体
 * 校验与装配/通道失败都不带 `code`），而「dzweb 有没有把帧写进事件通道」是**预检步骤**的
 * 性质——契约 rest §2.9.13 预检 1–5 明确「失败时不写帧」，这组状态码就是那五步会产生的全部。
 *
 * 其余失败（无 `status` 的网络中断、500/502/504 的网关/代理故障、任何未登记状态）都可能
 * 已经把帧写出去：单可能真的撤了、新单可能真的挂着。**说成「原封不动」就是编造事实**，
 * 操作者照此重做就会双敞口。因此撤单与重报两处共用这一份判定。
 */
export const FRAME_NOT_WRITTEN_STATUSES: readonly number[] = [400, 401, 403, 404, 409, 503]

/** 该失败是否确定没有写帧（见 {@link FRAME_NOT_WRITTEN_STATUSES}） */
export function isFrameNotWrittenStatus(status: number | undefined): boolean {
  return status !== undefined && FRAME_NOT_WRITTEN_STATUSES.includes(status)
}

/**
 * 新单请求体：**其余字段沿用原委托，只有价格是新填的，手数是未成交余量**（票面逐字）。
 *
 * 余量为 0 时抛错而不是报一笔 0 手单：`volume: 0` 没有任何合法的限价单语义（柜台必然拒），
 * 而「静默改成 1 手」会把一次改价变成一次加仓——两者都比抛错糟。调用方必须先过
 * {@link orderRepriceAvailability}，这里的抛错是防线而不是常规路径。
 *
 * 策略标识沿用原委托归属：`/manual` 仍发 `/manual`、旧空串仍发空串；历史 `/external`
 * 行以**显式空串**携带（契约 rest §2.9.12 拒绝手输字面 `/external`，#1309），由服务端按
 * 历史透传归一为 `/external`（#801/#786），归属不变。不省略该字段（缺省会回落 `/manual`）。
 */
export function toRepriceOrderBody(order: TdOrderRow, price: number): TdPlaceOrderBody {
  const volume = orderRepriceRemainingVolume(order)
  if (volume <= 0) throw new Error('no remaining volume to re-report')
  if (!Number.isFinite(price) || price <= 0) throw new Error('invalid reprice price')
  return {
    account_id: order.account_id,
    instrument_id: order.instrument_id,
    // `TdOrderRow['direction']` 含 Net / Unknown，但它们不可能是**本平台发出的**未成交委托
    // （`Net` 只出现在持仓聚合里，`Unknown` 是读不懂的回报）；此处按行原样透传，非法值由
    // 服务端 400 拒绝，前端不猜一个方向（猜错就是下反方向的真单）。
    direction: order.direction as TdPlaceOrderBody['direction'],
    position_effect: order.position_effect as TdPlaceOrderBody['position_effect'],
    price,
    volume,
    // 策略标识沿用原委托归属（票面：#788 AC「外部单改价归属不变」）。`/manual` 保持
    // `/manual`、空串保持空串；历史 `/external` 行以**显式空串**携带——契约 rest §2.9.12
    // 拒绝手输字面 `/external`（#1309），显式空串由服务端按历史透传归一为 `/external`
    // （#801/#786），归属不变；前端不做缺省回落（省略字段会被服务端回落成 `/manual`）。
    strategy_id: order.strategy_id === '/external' ? '' : order.strategy_id,
  }
}

// ===== 串行编排状态机 =====

/**
 * 阶段。`failed` 额外带 {@link RepriceFailStage}（票面要求区分四种失败的**对账后果**）。
 *
 * `cancelled` 是 `cancelling` 与 `reporting` 之间的**瞬时**阶段：状态机允许停在这里（便于
 * 组件在两帧之间渲染「已撤销，正在重报」），但正常实现会紧接着 `begin_report`。
 */
export type RepriceStage =
  | 'draft'
  | 'cancelling'
  | 'cancelled'
  | 'reporting'
  | 'reported'
  | 'reported_unconfirmed'
  | 'reported_rejected'
  | 'failed'

/**
 * 失败阶段——**对账后果各不相同**，因此必须分开：
 * - `cancel_timeout`：撤单请求已发出但没等到终态。**账上状态不确定**（可能已撤、可能还挂着），
 *   因此没有重报，也**不能**重报。
 * - `cancel_timeout_confirmed`：超时之后回报才到，且是 `Cancelled`。此时撤单**已确定成功**，
 *   但已经错过了自动重报的时机（超时不自动重报），余量没按新价挂出去。与 `cancel_timeout`
 *   分开是因为它们的账上事实相反：一个不确定，一个确定已撤销。
 * - `cancel_rejected`：撤单请求被服务端**受理前的预检**拒绝（400/401/403/404/409/503，
 *   契约 rest §2.9.13 预检 1–5）。这些状态下 dzweb 明确未写帧，因此**确定未撤、未重报**，
 *   原委托原封不动。
 * - `cancel_unconfirmed`：请求失败，但**无法确定帧有没有写出去**（网络中断、网关 500/502/504、
 *   或任何未登记的失败）。此时说成「原委托还挂着」是编造事实——帧可能已经到了 td 网关，
 *   单可能已经撤掉；操作者若照此重下就会变成双敞口。
 * - `cancel_filled`：等撤单期间该单被成交吃掉（余量归零）。**已无余量**，没有重报也不需要重报。
 *   父单聚合终态 `PartTradedCancelled` 也落这一族（成交部分已落账、其余已撤，余量确定归零）。
 * - `cancel_lapsed`：等撤单期间该单转 `Rejected` / `Unknown`——柜台给的是一个别的终态，
 *   既不是「撤成功」也不是「成交」。**不能重报**（状态不可信），也不能说成成交。
 * - `report_failed`：撤单已确认、新单请求被拒。**原委托已撤销、新单不存在**——余量已不在任何
 *   委托上，需要操作者自己决定要不要重下一笔。
 */
export type RepriceFailStage =
  | 'cancel_timeout'
  | 'cancel_timeout_confirmed'
  | 'cancel_rejected'
  | 'cancel_unconfirmed'
  | 'cancel_filled'
  | 'cancel_lapsed'
  /**
   * 下单请求**没有返回结果**（HTTP 超时 / 网络中断）。
   *
   * 不是「重报失败」：请求可能已经写入事件通道，柜台可能真有一笔新单在挂着。说成失败并
   * 附上「余量没有挂出」会让操作者再下一笔——那才是双敞口。按契约 webui-ws §5 第 17/19 条，
   * 这种情况只能说「未确认」。
   */
  | 'report_unconfirmed'
  | 'report_failed'

/**
 * 状态。
 *
 * **可判别联合而不是「一个 stage + 一堆可能为空的字段」**（与 `orderCancel.OrderCancelAvailability`
 * 同一理由）：后者的 `{ stage: 'failed', fail_stage: null }`、`{ stage: 'reported', new_order_id: null }`
 * 这些非法态在类型上可表示，只能靠约定去守，而 `repriceStageText` 遇到它们只会静默返回空串。
 * 改成联合后，`stage === 'failed'` 一旦成立，`fail_stage` 与 `remaining_volume` 就在类型上保证可读。
 */
export type RepriceState =
  | { stage: 'draft' }
  | { stage: 'cancelling' }
  | { stage: 'cancelled' }
  | { stage: 'reporting' }
  | { stage: 'reported'; new_order_id: number }
  /**
   * 新单已提交、但随后收到该新 `order_id` 的 `Rejected` 回报（柜台或网关拒单）。
   *
   * 与 `reported` 分开而不是塞进 `failed`：撤单本身是成功的，两条失败轴不同。票面要求展示
   * 新委托编号，此时编号依然要显示——操作者要凭它去消息中心/委托列表追这笔废单。
   */
  | { stage: 'reported_rejected'; new_order_id: number; detail: string }
  /**
   * 新单已提交，但**没等到它的委托回报**（契约 webui-ws §5 第 17 条的超时兜底，建议 5s）。
   *
   * 与 `reported` 分开是因为说的事不同：`reported` 是「已写入事件通道」，本阶段是
   * 「连回报都没来」——请求可能只是晚到，**不得**说成下单失败（与下单板同一条口径）。
   */
  | { stage: 'reported_unconfirmed'; new_order_id: number }
  | {
    stage: 'failed'
    fail_stage: RepriceFailStage
    /** 可读原因（服务端 `code` 映射文案 / 超时说明） */
    fail_detail: string
    /** 失败时账上还剩多少未成交余量（0 = 已无余量） */
    remaining_volume: number
  }

export function repriceInitialState(): RepriceState {
  return { stage: 'draft' }
}

/** 编排是否正在进行（三个中间阶段）——组件据此禁用两个动作按钮 */
export function repriceInProgress(state: RepriceState): boolean {
  return state.stage === 'cancelling'
    || state.stage === 'cancelled'
    || state.stage === 'reporting'
}

/** 状态机事件。只在特定阶段有意义，其余阶段到达即 no-op（见 {@link repriceReduce}）。 */
export type RepriceEvent =
  | { type: 'start' }
  | { type: 'cancel_confirmed' }
  | { type: 'cancel_timeout' }
  | { type: 'cancel_confirmed_late'; remaining_volume: number }
  | { type: 'cancel_rejected'; detail: string }
  | { type: 'cancel_unconfirmed'; detail: string }
  | { type: 'cancel_lost_remaining'; detail: string }
  | { type: 'cancel_lapsed'; detail: string }
  | { type: 'begin_report' }
  | { type: 'report_accepted'; new_order_id: number }
  | { type: 'report_rejected'; detail: string }
  | { type: 'report_unconfirmed' }
  | { type: 'report_timeout'; remaining_volume: number }
  | { type: 'report_accepted_late'; new_order_id: number }
  | { type: 'report_failed'; detail: string; remaining_volume: number }

function failedState(
  failStage: RepriceFailStage,
  detail: string,
  remainingVolume = 0,
): RepriceState {
  return {
    stage: 'failed',
    fail_stage: failStage,
    fail_detail: detail,
    remaining_volume: remainingVolume,
  }
}

/**
 * 状态机（纯函数 reducer）。
 *
 * **非法转移一律返回原状态**（no-op）而不是抛错或落到某个兜底态：事件的来源是异步推送与用户
 * 点击，重复/迟到/换单后残留都是正常运行会发生的输入，把它们变成异常只会让一次真实失败被
 * 一个「状态机不该收到这个」的报错盖掉。
 *
 * **换单 / 关闭不走事件**：那是「丢掉整个状态」，调用方直接用 {@link repriceInitialState}
 * 重建即可——为此再造一个 `reset` 事件只会让状态机多一条空转的边。
 */
export function repriceReduce(state: RepriceState, event: RepriceEvent): RepriceState {
  switch (state.stage) {
    case 'draft':
      // 只有用户动作能启动编排；迟到的推送/超时不会把空闲对话框推到别的阶段
      return event.type === 'start' ? { stage: 'cancelling' } : state
    case 'cancelling':
      switch (event.type) {
        case 'cancel_confirmed':
          return { stage: 'cancelled' }
        case 'cancel_timeout':
          return failedState('cancel_timeout', '撤单请求已发出但未收到柜台终态回报')
        case 'cancel_rejected':
          return failedState('cancel_rejected', event.detail)
        case 'cancel_unconfirmed':
          return failedState('cancel_unconfirmed', event.detail)
        case 'cancel_lost_remaining':
          return failedState('cancel_filled', event.detail)
        case 'cancel_lapsed':
          return failedState('cancel_lapsed', event.detail)
        default:
          return state
      }
    case 'cancelled':
      return event.type === 'begin_report' ? { stage: 'reporting' } : state
    case 'reporting':
      switch (event.type) {
        case 'report_accepted':
          return { stage: 'reported', new_order_id: event.new_order_id }
        case 'report_failed':
          return failedState('report_failed', event.detail, event.remaining_volume)
        case 'report_timeout':
          return failedState('report_unconfirmed', '下单请求未返回结果', event.remaining_volume)
        default:
          return state
      }
    case 'reported':
      switch (event.type) {
        case 'report_rejected':
          return { stage: 'reported_rejected', new_order_id: state.new_order_id, detail: event.detail }
        case 'report_unconfirmed':
          return { stage: 'reported_unconfirmed', new_order_id: state.new_order_id }
        default:
          return state
      }
    case 'failed':
      // 超时之后迟到的下单成功响应：请求其实被受理了，新单**真的存在**。把编号补上并回到
      // `reported_unconfirmed`（回执已知、回报仍未到），比让操作者以为「没有新单」安全得多——
      // 后者会让他再下一笔，变成两笔新单。
      if (event.type === 'report_accepted_late') {
        return { stage: 'reported_unconfirmed', new_order_id: event.new_order_id }
      }
      if (state.fail_stage === 'cancel_timeout' && event.type === 'cancel_confirmed_late') {
        return failedState(
          'cancel_timeout_confirmed',
          '撤单在超时之后才确认，已错过自动重报',
          event.remaining_volume,
        )
      }
      return state
    case 'reported_unconfirmed':
      // 超时之后迟到的回报仍能改判：被拒就该如实说被拒，其余（接受/成交）维持未确认即可。
      return event.type === 'report_rejected'
        ? { stage: 'reported_rejected', new_order_id: state.new_order_id, detail: event.detail }
        : state
    case 'reported_rejected':
      return state
    default:
      return state
  }
}

/**
 * 撤单阶段的可观察结果——把「一行委托现在的样子」翻译成状态机事件。
 *
 * `null` = 还没结果（仍在等）。
 *
 * **只有 `Cancelled` 能让编排继续重报。** 其余状态都意味着这一笔不能再报新单，但**原因不同**，
 * 因此给出不同事件：
 * - `AllTraded` → 撤单在途时被成交吃掉（真实存在的竞态，契约 webui-ws §5 第 18 条）。余量归零，
 *   把它当成「撤成功」去重报会把已成交的部分重复下出去。
 * - `Rejected` / `Unknown` → 柜台给的是**别的**终态：既没成交也没有履行撤单。**不能**当成交说
 *   （那是对账事实的谎），也不能重报（状态不可信）——按 `cancel_lapsed` 如实呈现。
 * - `PartTradedCancelled` → 父单部分成交后全部撤销（终态，契约 rest §2.9.3）。账上事实是
 *   确定的：成交部分已落账、其余已撤，余量归零。按 `cancel_lost_remaining` 呈现（与
 *   `AllTraded` 同一族对账后果），**不**混进 `cancel_lapsed`（那个说「撤单未生效/状态不可信」）。
 *
 * `Cancelled` 但余量为 0（成交与撤单在同一条回报里收口）同样没有可重报的量，返回
 * `cancel_lost_remaining`：此时报新单会抛错，让「已无余量」成为可渲染的事实而不是运行期异常。
 */
export function repriceCancelOutcome(
  row: Pick<TdOrderRow, 'status' | 'volume' | 'volume_traded'>,
): RepriceEvent | null {
  switch (row.status) {
    case 'Cancelled':
      return orderRepriceRemainingVolume(row) > 0
        ? { type: 'cancel_confirmed' }
        : {
          type: 'cancel_lost_remaining',
          detail: '撤单已生效，但该委托已无未成交余量（成交与撤单在同一回报里收口）',
        }
    case 'AllTraded':
      return {
        type: 'cancel_lost_remaining',
        detail: '等待撤单期间该委托被全部成交，已无未成交余量',
      }
    case 'Rejected':
      return { type: 'cancel_lapsed', detail: '该委托被柜台拒绝（废单），撤单未生效' }
    case 'PartTradedCancelled':
      // 父单终态（部分成交后全部撤销）：余量已归零，**没有可重报的量**，也不能当成
      // 「撤成功」去重报（那会把已成交部分重复下出去）。用 `cancel_lost_remaining` 而不是
      // `cancel_lapsed`：后者说的是「撤单未生效、状态不可信」，而这里账上事实是确定的
      // ——部分成交已落账、其余已撤。
      return {
        type: 'cancel_lost_remaining',
        detail: '等待撤单期间该委托部分成交后全部撤销，已无未成交余量',
      }
    case 'Unknown':
      return { type: 'cancel_lapsed', detail: '该委托状态无法识别，撤单结果不可确认' }
    default:
      return null
  }
}

/**
 * 阶段的用户可读文案（票面 AC：分阶段进度反馈；失败要分清各不相同的对账后果）。
 *
 * 三条硬约束：
 * - 撤单超时**不得**说成「撤单失败」（契约 webui-ws §5 第 18 条）——只能说未确认；
 * - 每一种失败都要说清**账上还剩什么**：`cancel_rejected` 是原委托仍按原价挂着、
 *   `cancel_filled` 是已被成交吃掉、`cancel_lapsed` 是转成了别的终态、`cancel_timeout` 是不确定、
 *   `report_failed` 是原单已撤销而余量已不在任何委托上。合并成一句「改价失败」会让操作者按
 *   错误的前提去对账——这正是票面要求把两种失败分开的原话；
 * - 任何阶段都不出现「已成功撤单后仍会自动重试」这类暗示——本功能不做追价循环。
 */
export function repriceStageText(state: RepriceState): string {
  switch (state.stage) {
    case 'draft':
      return ''
    case 'cancelling':
      return '正在撤单：已发出撤单请求，等待该委托转为已撤…'
    case 'cancelled':
      // 与 `reporting` 分开说：`cancelled` 是「已确认撤掉、还没发出新单」那一瞬间，
      // 这一步对操作者有意义（他能看出撤单真的生效了，而不是一次跳跃）。
      return '已撤销，正在提交新单…'
    case 'reporting':
      return '已撤销，正在按余量重报…'
    case 'reported':
      return `新单已提交，委托编号 ${state.new_order_id}`
    case 'reported_rejected':
      return `新单（委托编号 ${state.new_order_id}）被拒：${state.detail}。`
        + '原委托已撤销，余量没有挂出，需要时请重下一笔'
    case 'reported_unconfirmed':
      return `新单已提交（委托编号 ${state.new_order_id}），但委托回报未到，`
        + '请稍后在委托列表确认'
    case 'failed':
      switch (state.fail_stage) {
        case 'cancel_timeout':
          return '撤单未确认，未重报：等待超时未收到该委托的终态回报，账上状态不确定，'
            + '请稍后在委托列表确认后再决定是否重下'
        case 'cancel_timeout_confirmed':
          return '撤单已确认，但已错过自动重报：超时之后才收到已撤回报，'
            + `余量 ${state.remaining_volume} 手没有按新价挂出，请按需重下一笔`
        case 'cancel_rejected':
          return `撤单未成功，未重报：${state.fail_detail}（原委托仍按原价挂着）`
        case 'cancel_unconfirmed':
          // **不得出现「失败」**（契约 webui-ws §5 第 19 条 / #572）：原先这句是
          // 「撤单请求失败，未重报：…账上状态不确定」，前半句与后半句自相矛盾，
          // 且「失败」正是要禁的词——操作者读到它会去重下/重撤。
          // 现在只说两件事：没有重报，以及**账上状态不确定**（这是唯一确定的事实）。
          return `未重报：${state.fail_detail}。`
            + '账上状态不确定（撤单可能已被受理），请到委托列表确认后再决定'
        case 'cancel_filled':
          // 原因由事件带进来：这一分支同时承接「被成交吃掉」与「已撤但余量为 0」，
          // 两者账上事实不同（前者成交了、后者没有），不能共用一句含混的文案
          return `未报新单：${state.fail_detail}`
        case 'cancel_lapsed':
          return `未重报：${state.fail_detail}，请到委托列表确认这一笔的最终状态`
        case 'report_unconfirmed':
          return '下单请求未返回结果，已停止：新单可能已写入事件通道（也可能没有），'
            + '账上状态不确定，请到委托列表确认后再决定——不要直接重下，'
            + '否则可能同时存在两笔新单'
        case 'report_failed':
          return `已撤销、重报失败：${state.fail_detail}。原委托已不在账上，`
            + `余量 ${state.remaining_volume} 手没有挂出，需要时请重下一笔`
        default:
          return ''
      }
    default:
      return ''
  }
}
