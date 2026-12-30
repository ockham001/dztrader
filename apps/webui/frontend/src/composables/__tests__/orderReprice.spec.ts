import { describe, it, expect } from 'vitest'
import {
  isFrameNotWrittenStatus,
  orderRepriceAvailability,
  orderRepriceRemainingVolume,
  repriceCancelOutcome,
  repriceInitialState,
  repriceReduce,
  repriceStageText,
  toRepriceOrderBody,
  validateRepricePrice,
  type RepriceState,
} from '../orderReprice'
import { makeTdOrderRow } from '@/test-utils/tdOrderRow'

/**
 * 收窄到失败态。类型上是可判别联合，因此断言前必须先收窄——这也让「阶段是 failed 却没有
 * fail_stage」这类非法态不可能写成一条通过的测试（与 `orderCancel.spec.ts` 的
 * `blockedReason` 同一手法）。
 */
function failedOf(state: RepriceState): Extract<RepriceState, { stage: 'failed' }> {
  if (state.stage !== 'failed') throw new Error(`expected failed, got ${state.stage}`)
  return state
}

describe('未成交余量（#557 票面：重报数量取委托量减已成交量）', () => {
  it('部分成交：余量 = 委托量 − 已成交量', () => {
    expect(orderRepriceRemainingVolume(makeTdOrderRow({ volume: 5, volume_traded: 2 }))).toBe(3)
  })

  it('未成交：余量 = 委托量（不是 0，也不是已成交量）', () => {
    expect(orderRepriceRemainingVolume(makeTdOrderRow({ volume: 4, volume_traded: 0 }))).toBe(4)
  })

  it('已全部成交：余量为 0（不允许再报，否则等于把已成交部分重复下出去）', () => {
    expect(orderRepriceRemainingVolume(makeTdOrderRow({ volume: 3, volume_traded: 3 }))).toBe(0)
  })

  it('脏数据（已成交 > 委托量）按 0 处理，不产出负手数', () => {
    expect(orderRepriceRemainingVolume(makeTdOrderRow({ volume: 2, volume_traded: 5 }))).toBe(0)
  })
})

describe('「确定没写帧」的判据（撤单与重报共用一份）', () => {
  it.each([400, 401, 403, 404, 409, 503])('%s 是预检拒绝，确定未写帧', (status) => {
    expect(isFrameNotWrittenStatus(status)).toBe(true)
  })

  it.each([undefined, 500, 502, 504, 418] as const)(
    '%s 无法确定帧是否写出（不得断言账上原封不动）',
    (status) => {
      expect(isFrameNotWrittenStatus(status)).toBe(false)
    },
  )
})

describe('改价入口判定（票面 AC：已撤 / 全部成交 / 废单 / 未知不提供改价入口）', () => {
  it.each(['NotTraded', 'PartTraded'] as const)('%s 提供改价入口，并带上余量', (status) => {
    const availability = orderRepriceAvailability(makeTdOrderRow({ status, volume: 3, volume_traded: 1 }))
    expect(availability).toEqual({ repriceable: true, remaining_volume: 2 })
  })

  it('Submitting 不提供改价（尚无回报状态可依赖，只能撤单）', () => {
    const availability = orderRepriceAvailability(makeTdOrderRow({ status: 'Submitting' }))
    expect(availability.repriceable).toBe(false)
    if (availability.repriceable) throw new Error('unreachable')
    expect(availability.reason).toContain('尚无回报')
  })

  it.each(['AllTraded', 'Cancelled', 'Rejected', 'PartTradedCancelled', 'Unknown'] as const)(
    '%s 不提供改价，并给出原因',
    (status) => {
      const availability = orderRepriceAvailability(makeTdOrderRow({ status }))
      expect(availability.repriceable).toBe(false)
      if (availability.repriceable) throw new Error('unreachable')
      expect(availability.reason.length).toBeGreaterThan(0)
    },
  )

  it.each(['/external', '', '/manual', 'stg_demo'])(
    '来源不是判据（#788）：strategy_id=%j 的挂单同样可改价',
    (strategy_id) => {
      const availability = orderRepriceAvailability(
        makeTdOrderRow({ status: 'PartTraded', strategy_id, volume: 3, volume_traded: 1 }),
      )
      expect(availability).toEqual({ repriceable: true, remaining_volume: 2 })
    },
  )

  it('外部单终态仍按状态原因拒绝（来源不再覆盖状态事实）', () => {
    const availability = orderRepriceAvailability(
      makeTdOrderRow({ status: 'AllTraded', strategy_id: '/external' }),
    )
    expect(availability.repriceable).toBe(false)
    if (availability.repriceable) throw new Error('unreachable')
    expect(availability.reason).toContain('已全部成交')
    expect(availability.reason).not.toContain('外部委托')
  })

  it('余量为 0 的部分成交行不提供改价（成交与撤单的竞态结果，无可重报数量）', () => {
    const availability = orderRepriceAvailability(makeTdOrderRow({ status: 'PartTraded', volume: 2, volume_traded: 2 }))
    expect(availability.repriceable).toBe(false)
  })
})

describe('新单请求体（票面：其余字段沿用原委托，只有价格是新填的）', () => {
  it('沿用账户 / 合约 / 方向 / 开平 / 策略标识，价格取新值、手数取余量', () => {
    const body = toRepriceOrderBody(
      makeTdOrderRow({
        account_id: 'acc_b',
        instrument_id: 'ag2606',
        direction: 'Short',
        position_effect: 'CloseToday',
        strategy_id: 'stg_demo',
        price: 3512.5,
        volume: 6,
        volume_traded: 2,
      }),
      3600.5,
    )
    expect(body).toEqual({
      account_id: 'acc_b',
      instrument_id: 'ag2606',
      direction: 'Short',
      position_effect: 'CloseToday',
      price: 3600.5,
      volume: 4,
      strategy_id: 'stg_demo',
    })
  })

  it.each([
    ['/external', ''],
    ['/manual', '/manual'],
    ['stg_demo', 'stg_demo'],
    ['', ''],
  ] as const)(
    '重报请求体沿用原委托归属（#788 AC；#1309）：strategy_id=%j → 线上 %j',
    (strategy_id, expected) => {
      const body = toRepriceOrderBody(makeTdOrderRow({ strategy_id }), 3600.5)
      expect(body.strategy_id).toBe(expected)
    },
  )

  it('外部单改价以显式空串携带（服务端归一为 /external），本地单仍发 /manual（归属不因改价而变）', () => {
    const external = toRepriceOrderBody(
      makeTdOrderRow({ strategy_id: '/external', volume: 5, volume_traded: 2 }),
      3600.5,
    )
    expect(external.strategy_id).toBe('')
    expect(external.volume).toBe(3)

    const manual = toRepriceOrderBody(
      makeTdOrderRow({ strategy_id: '/manual', volume: 5, volume_traded: 2 }),
      3600.5,
    )
    expect(manual.strategy_id).toBe('/manual')
  })

  it('余量为 0 时抛错而不是报一笔 0 手单（0 手没有任何合法语义）', () => {
    expect(() => toRepriceOrderBody(makeTdOrderRow({ volume: 2, volume_traded: 2 }), 3600))
      .toThrow()
  })
})

describe('新价格校验（复用下单板同一套手输价格口径）', () => {
  it.each(['3512.5', ' 3600 ', '1'])('%s 合法', (raw) => {
    expect(validateRepricePrice(raw)).toBe('')
  })

  it.each(['', '   ', 'abc', '1e3', '0', '-1', '1.'])('%s 不合法并给出原因', (raw) => {
    expect(validateRepricePrice(raw).length).toBeGreaterThan(0)
  })
})

describe('串行编排状态机（#557 票面状态图逐条）', () => {
  it('初始为 draft', () => {
    expect(repriceInitialState()).toEqual({ stage: 'draft' })
  })

  it('成功分支：draft → cancelling → cancelled → reporting → reported（带新委托编号）', () => {
    let state = repriceReduce(repriceInitialState(), { type: 'start' })
    expect(state.stage).toBe('cancelling')

    state = repriceReduce(state, { type: 'cancel_confirmed' })
    expect(state.stage).toBe('cancelled')

    state = repriceReduce(state, { type: 'begin_report' })
    expect(state.stage).toBe('reporting')

    state = repriceReduce(state, { type: 'report_accepted', new_order_id: 99 })
    // reported 分支在类型上必有 new_order_id（票面 AC：展示新委托编号）
    expect(state).toEqual({ stage: 'reported', new_order_id: 99 })
  })

  it('撤单超时：cancelling → failed(cancel_timeout)，且**不**产生新单编号', () => {
    const cancelling = repriceReduce(repriceInitialState(), { type: 'start' })
    const state = failedOf(repriceReduce(cancelling, { type: 'cancel_timeout' }))
    expect(state.fail_stage).toBe('cancel_timeout')
  })

  it('撤单被拒：cancelling → failed(cancel_rejected)，带上服务端原因', () => {
    const cancelling = repriceReduce(repriceInitialState(), { type: 'start' })
    const state = repriceReduce(cancelling, {
      type: 'cancel_rejected',
      detail: '交易账户未就绪（未登录或离线）',
    })
    const failed = failedOf(state)
    expect(failed.fail_stage).toBe('cancel_rejected')
    expect(failed.fail_detail).toContain('未就绪')
  })

  it('重报失败：reporting → failed(report_failed)', () => {
    let state = repriceReduce(repriceInitialState(), { type: 'start' })
    state = repriceReduce(state, { type: 'cancel_confirmed' })
    state = repriceReduce(state, { type: 'begin_report' })
    state = repriceReduce(state, {
      type: 'report_failed',
      detail: '交易通道不可用（服务未能写入事件通道）',
      remaining_volume: 3,
    })
    const failed = failedOf(state)
    expect(failed.fail_stage).toBe('report_failed')
    expect(failed.fail_detail).toContain('通道')
    // 失败时要知道还剩多少没报出去（票面 AC：说明余量还在账上）
    expect(failed.remaining_volume).toBe(3)
  })

  it('撤单在途被成交吃掉：cancelling → failed(cancel_filled)，**绝不**重报', () => {
    const cancelling = repriceReduce(repriceInitialState(), { type: 'start' })
    const state = failedOf(repriceReduce(cancelling, {
      type: 'cancel_lost_remaining',
      detail: '等待撤单期间该委托被全部成交，已无未成交余量',
    }))
    expect(state.fail_stage).toBe('cancel_filled')
  })

  it('非法转移是 no-op：reported 之后再 start / cancel_confirmed 不改变状态', () => {
    let state = repriceReduce(repriceInitialState(), { type: 'start' })
    state = repriceReduce(state, { type: 'cancel_confirmed' })
    state = repriceReduce(state, { type: 'begin_report' })
    state = repriceReduce(state, { type: 'report_accepted', new_order_id: 7 })

    const afterStart = repriceReduce(state, { type: 'start' })
    expect(afterStart).toEqual(state)
    expect(repriceReduce(afterStart, { type: 'cancel_confirmed', })).toEqual(state)
  })

  it('未开始就收到终态/超时事件时不进入编排（防止迟到的推送把空闲对话框说成失败）', () => {
    const idle = repriceInitialState()
    expect(repriceReduce(idle, { type: 'cancel_confirmed' }).stage).toBe('draft')
    expect(repriceReduce(idle, { type: 'cancel_timeout' }).stage).toBe('draft')
    expect(repriceReduce(idle, { type: 'report_failed', detail: 'x', remaining_volume: 1 }).stage)
      .toBe('draft')
  })

  it('收口后重建初始状态即回到 draft（换单 / 关闭对话框不走事件）', () => {
    let state = repriceReduce(repriceInitialState(), { type: 'start' })
    failedOf(repriceReduce(state, { type: 'cancel_rejected', detail: '需要管理员权限才能撤单' }))
    state = repriceInitialState()
    expect(state).toEqual({ stage: 'draft' })
  })
})

describe('撤单结果 → 状态机事件（把委托行现状翻译成编排输入）', () => {
  it('转 Cancelled 且有剩余量 → 撤单已确认（可以重报）', () => {
    expect(repriceCancelOutcome(makeTdOrderRow({ status: 'Cancelled', volume: 3, volume_traded: 1 })))
      .toEqual({ type: 'cancel_confirmed' })
  })

  it('转 Cancelled 但余量为 0 → 不重报（没有可报的量）', () => {
    const outcome = repriceCancelOutcome(
      makeTdOrderRow({ status: 'Cancelled', volume: 3, volume_traded: 3 }),
    )
    expect(outcome?.type).toBe('cancel_lost_remaining')
  })

  it('转 AllTraded → 已无余量（被成交吃掉），不重报', () => {
    const outcome = repriceCancelOutcome(makeTdOrderRow({ status: 'AllTraded' }))
    expect(outcome?.type).toBe('cancel_lost_remaining')
  })

  it('「被成交吃掉」与「已撤但余量为 0」原因不同——两者账上事实不同，不得共用一句文案', () => {
    const filled = repriceCancelOutcome(makeTdOrderRow({ status: 'AllTraded' }))
    const cancelled = repriceCancelOutcome(
      makeTdOrderRow({ status: 'Cancelled', volume: 3, volume_traded: 3 }),
    )
    if (filled?.type !== 'cancel_lost_remaining' || cancelled?.type !== 'cancel_lost_remaining') {
      throw new Error('expected both cancel_lost_remaining')
    }
    expect(filled.detail).toContain('被全部成交')
    expect(cancelled.detail).not.toContain('被全部成交')
  })

  it.each(['Rejected', 'Unknown'] as const)(
    '转 %s → 转成别的终态，不重报但**不得**说成成交',
    (status) => {
      const outcome = repriceCancelOutcome(makeTdOrderRow({ status }))
      // 不能是 cancel_lost_remaining：那会被渲染成「已被全部成交」，而对账事实并非如此
      expect(outcome?.type).toBe('cancel_lapsed')
    },
  )

  it('转 PartTradedCancelled（部分成交后撤销）→ 已无余量，不重报也不说成成交', () => {
    // #581：终态、余量归零。走 cancel_lost_remaining（账上事实确定），不是 cancel_lapsed
    //（后者说「撤单未生效 / 状态不可信」）。
    const outcome = repriceCancelOutcome(
      makeTdOrderRow({ status: 'PartTradedCancelled', volume: 3, volume_traded: 1 }),
    )
    expect(outcome?.type).toBe('cancel_lost_remaining')
    if (outcome?.type !== 'cancel_lost_remaining') throw new Error('expected cancel_lost_remaining')
    expect(outcome.detail).toContain('部分成交')
    expect(outcome.detail).not.toContain('被全部成交')
  })

  it.each(['Submitting', 'NotTraded', 'PartTraded'] as const)(
    '%s 还在可撤集合里 → 尚无结果（继续等，返回 null）',
    (status) => {
      expect(repriceCancelOutcome(makeTdOrderRow({ status }))).toBeNull()
    },
  )
})

describe('阶段文案（票面 AC：各阶段有可读进度，失败要分清两种对账后果）', () => {
  function stateOf(events: Parameters<typeof repriceReduce>[1][]): RepriceState {
    return events.reduce(repriceReduce, repriceInitialState())
  }

  it('撤单中 / 已撤销 / 重报中 / 已提交（带新编号）各有不同文案', () => {
    const cancelling = repriceStageText(stateOf([{ type: 'start' }]))
    const cancelled = repriceStageText(stateOf([{ type: 'start' }, { type: 'cancel_confirmed' }]))
    const reporting = repriceStageText(stateOf([
      { type: 'start' }, { type: 'cancel_confirmed' }, { type: 'begin_report' },
    ]))
    const reported = repriceStageText(stateOf([
      { type: 'start' }, { type: 'cancel_confirmed' }, { type: 'begin_report' },
      { type: 'report_accepted', new_order_id: 88 },
    ]))
    expect(cancelling).toContain('撤单')
    expect(cancelled).toContain('已撤销')
    expect(reporting).toContain('重报')
    expect(reported).toContain('88')
    // 四个阶段各说各话：任何两个相同都意味着某个阶段名存实亡
    expect(new Set([cancelling, cancelled, reporting, reported]).size).toBe(4)
  })

  it('撤单超时：说「撤单未确认、未重报」，且不得说成撤单失败', () => {
    const text = repriceStageText(stateOf([{ type: 'start' }, { type: 'cancel_timeout' }]))
    expect(text).toContain('未确认')
    expect(text).toContain('未重报')
    expect(text).not.toContain('撤单失败')
  })

  it('撤单被拒：说「撤单未成功、未重报」', () => {
    const text = repriceStageText(stateOf([
      { type: 'start' }, { type: 'cancel_rejected', detail: '交易账户未就绪（未登录或离线）' },
    ]))
    expect(text).toContain('撤单未成功')
    expect(text).toContain('未重报')
    expect(text).toContain('未就绪')
  })

  it('重报失败：说「已撤销、重报失败」，并指出余量未按新价挂出', () => {
    const text = repriceStageText(stateOf([
      { type: 'start' }, { type: 'cancel_confirmed' }, { type: 'begin_report' },
      {
        type: 'report_failed',
        detail: '交易通道不可用（服务未能写入事件通道）',
        remaining_volume: 3,
      },
    ]))
    expect(text).toContain('已撤销')
    expect(text).toContain('重报失败')
    expect(text).toContain('通道')
  })

  it('撤单在途被成交吃掉：如实说成「被全部成交」，且未报新单', () => {
    const text = repriceStageText(stateOf([
      { type: 'start' },
      {
        type: 'cancel_lost_remaining',
        detail: '等待撤单期间该委托被全部成交，已无未成交余量',
      },
    ]))
    expect(text).toContain('被全部成交')
    expect(text).toContain('未报新单')
  })

  it('已撤但余量为 0：不得说成「被成交」（那一行并没有成交）', () => {
    const text = repriceStageText(stateOf([
      { type: 'start' },
      {
        type: 'cancel_lost_remaining',
        detail: '撤单已生效，但该委托已无未成交余量（成交与撤单在同一回报里收口）',
      },
    ]))
    expect(text).toContain('撤单已生效')
    expect(text).not.toContain('被全部成交')
  })

  it('draft 无文案（未开始编排时不占版面）', () => {
    expect(repriceStageText(repriceInitialState())).toBe('')
  })

  it('重报失败要说清余量还剩多少没挂出去（票面 AC：说明余量仍在账上）', () => {
    const text = repriceStageText(stateOf([
      { type: 'start' }, { type: 'cancel_confirmed' }, { type: 'begin_report' },
      { type: 'report_failed', detail: '交易通道不可用', remaining_volume: 4 },
    ]))
    expect(text).toContain('4')
    expect(text).toContain('没有挂出')
  })

  it('撤单请求失败但结果不明：说「账上状态不确定」，不得断言原委托还挂着', () => {
    const text = repriceStageText(stateOf([
      { type: 'start' }, { type: 'cancel_unconfirmed', detail: '无法连接服务' },
    ]))
    expect(text).toContain('账上状态不确定')
    expect(text).not.toContain('仍按原价挂着')
    expect(text).toContain('未重报')
  })

  it('转成别的终态（Rejected/Unknown）：不得说成「已被成交」', () => {
    const text = repriceStageText(stateOf([
      { type: 'start' }, { type: 'cancel_lapsed', detail: '该委托被柜台拒绝（废单），撤单未生效' },
    ]))
    expect(text).toContain('废单')
    expect(text).toContain('未重报')
    // 对账事实的谎：这单没有成交，只是转成了别的终态
    expect(text).not.toContain('成交')
  })
})

describe('新单被拒（撤单成功、新单废单：两条不同的失败轴）', () => {
  it('reported → reported_rejected，仍保留新委托编号', () => {
    let state = repriceReduce(repriceInitialState(), { type: 'start' })
    state = repriceReduce(state, { type: 'cancel_confirmed' })
    state = repriceReduce(state, { type: 'begin_report' })
    state = repriceReduce(state, { type: 'report_accepted', new_order_id: 88 })
    state = repriceReduce(state, { type: 'report_rejected' })

    expect(state).toStrictEqual({
      stage: 'reported_rejected',
      new_order_id: 88,
    })
    // 撤单本身是成功的：不得说成「已撤销、重报失败」那一类（余量确实报出去过）
    const text = repriceStageText(state)
    expect(text).toContain('88')
    expect(text).toContain('新单')
    expect(text).toContain('被拒')
    // 失败原因只来自 NOTIFY_UI（消息中心）：不从 ORDER_REPORT 的 remark 现拼提示（ADR 0098 / #1311）
    expect(text).not.toContain('平今仓位不足')
    expect(text).not.toContain('undefined')
  })

  it('reported → reported_unconfirmed（回报未到），文案只说未确认不说失败', () => {
    let state = repriceReduce(repriceInitialState(), { type: 'start' })
    state = repriceReduce(state, { type: 'cancel_confirmed' })
    state = repriceReduce(state, { type: 'begin_report' })
    state = repriceReduce(state, { type: 'report_accepted', new_order_id: 88 })
    state = repriceReduce(state, { type: 'report_unconfirmed' })

    expect(state).toEqual({ stage: 'reported_unconfirmed', new_order_id: 88 })
    const text = repriceStageText(state)
    expect(text).toContain('88')
    expect(text).toContain('回报未到')
    // 契约 webui-ws §5 第 17 条：超时不得判定为失败
    expect(text).not.toContain('失败')
  })

  it('reported_unconfirmed 之后迟到的拒单仍能改判', () => {
    let state = repriceReduce(repriceInitialState(), { type: 'start' })
    state = repriceReduce(state, { type: 'cancel_confirmed' })
    state = repriceReduce(state, { type: 'begin_report' })
    state = repriceReduce(state, { type: 'report_accepted', new_order_id: 88 })
    state = repriceReduce(state, { type: 'report_unconfirmed' })
    state = repriceReduce(state, { type: 'report_rejected' })
    expect(state).toStrictEqual({
      stage: 'reported_rejected',
      new_order_id: 88,
    })
  })

  it('非 reported 阶段的 report_rejected 是 no-op', () => {
    const reporting = repriceReduce(
      repriceReduce(repriceReduce(repriceInitialState(), { type: 'start' }), { type: 'cancel_confirmed' }),
      { type: 'begin_report' },
    )
    expect(repriceReduce(reporting, { type: 'report_rejected' })).toEqual(reporting)
  })
})

describe('重报阶段没等到结果（不得说成重报失败）', () => {
  it('report_timeout → failed(report_unconfirmed)，带真实余量，文案不说失败', () => {
    let state = repriceReduce(repriceInitialState(), { type: 'start' })
    state = repriceReduce(state, { type: 'cancel_confirmed' })
    state = repriceReduce(state, { type: 'begin_report' })
    state = repriceReduce(state, { type: 'report_timeout', remaining_volume: 3 })

    const failed = failedOf(state)
    expect(failed.fail_stage).toBe('report_unconfirmed')
    // 余量必须说真话：硬编码 0 会让操作者以为什么都不在账上
    expect(failed.remaining_volume).toBe(3)
    const text = repriceStageText(state)
    expect(text).toContain('不确定')
    expect(text).not.toContain('重报失败')
    expect(text).not.toContain('余量 0 手')
  })

  it('超时之后迟到的成功响应：补上编号并回到「回报未到」', () => {
    let state = repriceReduce(repriceInitialState(), { type: 'start' })
    state = repriceReduce(state, { type: 'cancel_confirmed' })
    state = repriceReduce(state, { type: 'begin_report' })
    state = repriceReduce(state, { type: 'report_timeout', remaining_volume: 3 })
    state = repriceReduce(state, { type: 'report_accepted_late', new_order_id: 88 })

    expect(state).toEqual({ stage: 'reported_unconfirmed', new_order_id: 88 })
    expect(repriceStageText(state)).toContain('88')
  })
})

describe('超时之后迟到的已撤回报（唯一允许离开 failed 的转移）', () => {
  it('超时 → 迟到的 Cancelled：升级为「已确认、已错过自动重报」，并带上余量', () => {
    const timedOut = repriceReduce(repriceReduce(repriceInitialState(), { type: 'start' }), {
      type: 'cancel_timeout',
    })
    const state = failedOf(repriceReduce(timedOut, {
      type: 'cancel_confirmed_late',
      remaining_volume: 2,
    }))
    expect(state.fail_stage).toBe('cancel_timeout_confirmed')
    expect(state.remaining_volume).toBe(2)
    expect(repriceStageText(state)).toContain('已错过自动重报')
  })

  it('迟到的 Cancelled **不会**触发重报（超时不自动重报）', () => {
    const timedOut = repriceReduce(repriceReduce(repriceInitialState(), { type: 'start' }), {
      type: 'cancel_timeout',
    })
    const state = repriceReduce(timedOut, { type: 'cancel_confirmed_late', remaining_volume: 2 })
    expect(state.stage).toBe('failed')
    // 任何「回到可重报阶段」的状态都不允许出现
    expect(['cancelled', 'reporting', 'reported']).not.toContain(state.stage)
  })

  it('非超时的失败不会被迟到的回报改写', () => {
    const rejected = repriceReduce(repriceReduce(repriceInitialState(), { type: 'start' }), {
      type: 'cancel_rejected',
      detail: '需要管理员权限才能撤单',
    })
    expect(repriceReduce(rejected, { type: 'cancel_confirmed_late', remaining_volume: 2 }))
      .toEqual(rejected)
  })
})
