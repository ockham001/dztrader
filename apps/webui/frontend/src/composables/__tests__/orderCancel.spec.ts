import { describe, it, expect } from 'vitest'
import {
  CANCELLABLE_ORDER_STATUSES,
  ORDER_CANCEL_REPORT_TIMEOUT_TEXT,
  isExternalOrderRow,
  orderCancelAvailability,
  orderCancelErrorText,
  orderCancelFilledText,
} from '../orderCancel'
import type { TdOrderRow } from '@/types/api'

/** 构造委托行（只覆盖断言关心的字段，其余给契约默认值） */
function row(overrides: Partial<TdOrderRow> = {}): TdOrderRow {
  const orderId = overrides.order_id ?? 1
  return {
    account_id: 'acc_a',
    date: '20260808',
    order_id: orderId,
    strategy_id: '/manual',
    instrument_id: 'rb2601',
    exchange_id: 'SHFE',
    direction: 'Long',
    position_effect: 'Open',
    price_type: 'Limit',
    status: 'NotTraded',
    price: 3512.5,
    volume: 2,
    volume_traded: 0,
    remark: '',
    time: 32400,
    avg_price: null,
    price_decimals: 1,
    avg_price_decimals: 3,
    seq: 1,
    sort_key: 'k-000001',
    ...overrides,
  }
}

describe('可撤状态判定（契约 webui-ws §5 第 18 条 / 契约 rest §2.9.13）', () => {
  it('可撤状态只有三种：Submitting / NotTraded / PartTraded', () => {
    expect([...CANCELLABLE_ORDER_STATUSES])
      .toEqual(['Submitting', 'NotTraded', 'PartTraded'])
  })

  it.each(['Submitting', 'NotTraded', 'PartTraded'] as const)(
    '%s 提供撤单动作',
    (status) => {
      const availability = orderCancelAvailability(row({ status }))
      expect(availability.cancellable).toBe(true)
      // 可撤时不给原因：有动作就不要顺带解释，否则「原因」变成噪音
      expect(availability.reason).toBe('')
    },
  )

  it('AllTraded 不提供撤单动作，原因说明已全部成交', () => {
    const availability = orderCancelAvailability(row({ status: 'AllTraded', volume_traded: 2 }))
    expect(availability.cancellable).toBe(false)
    expect(availability.reason).toBe('该委托已全部成交，无可撤数量')
  })

  it('Cancelled 不提供撤单动作，原因说明已撤', () => {
    const availability = orderCancelAvailability(row({ status: 'Cancelled' }))
    expect(availability.cancellable).toBe(false)
    expect(availability.reason).toBe('该委托已撤单')
  })

  it('Rejected（废单）不提供撤单动作，原因说明已被拒绝', () => {
    const availability = orderCancelAvailability(row({ status: 'Rejected' }))
    expect(availability.cancellable).toBe(false)
    expect(availability.reason).toBe('该委托已被柜台拒绝（废单），不可撤单')
  })

  it('Unknown 不提供撤单动作，且原因指出状态无法识别（不能撤一个读不懂状态的单）', () => {
    const availability = orderCancelAvailability(row({ status: 'Unknown' }))
    expect(availability.cancellable).toBe(false)
    expect(availability.reason).toContain('未知')
    expect(availability.reason).toContain('不可撤单')
  })

  it('七个状态全部有明确判定，不存在「无原因的不可撤」', () => {
    const statuses: TdOrderRow['status'][] = [
      'Submitting', 'NotTraded', 'PartTraded', 'AllTraded', 'Cancelled', 'Rejected', 'Unknown',
    ]
    for (const status of statuses) {
      const availability = orderCancelAvailability(row({ status }))
      expect(typeof availability.cancellable).toBe('boolean')
      // 可撤 → 无原因；不可撤 → 必须有一句可展示的原因（票面：不给灰按钮让人猜）
      if (availability.cancellable) expect(availability.reason).toBe('')
      else expect(availability.reason.length).toBeGreaterThan(0)
    }
  })
})

describe('外部单不可撤（契约 webui-ws §5 第 18 条 / 契约 td-order）', () => {
  it('isExternalOrderRow 认 /external 与空串两种形态', () => {
    expect(isExternalOrderRow(row({ strategy_id: '/external' }))).toBe(true)
    expect(isExternalOrderRow(row({ strategy_id: '' }))).toBe(true)
    expect(isExternalOrderRow(row({ strategy_id: '/manual' }))).toBe(false)
    expect(isExternalOrderRow(row({ strategy_id: 'stg_demo' }))).toBe(false)
  })

  it('外部单即使是挂单状态也不可撤（td 侧无撤单定位上下文，撤了只会静默）', () => {
    const availability = orderCancelAvailability(row({
      status: 'NotTraded',
      strategy_id: '/external',
    }))
    expect(availability.cancellable).toBe(false)
    expect(availability.reason).toContain('外部委托')
    expect(availability.reason).toContain('不可撤单')
  })

  it('空串 strategy_id（外部单回报字段缺失）同样不可撤', () => {
    const availability = orderCancelAvailability(row({ status: 'PartTraded', strategy_id: '' }))
    expect(availability.cancellable).toBe(false)
    expect(availability.reason).toContain('外部委托')
  })

  it('状态本身已终结时给出状态原因（更精确），外部单判定不覆盖它', () => {
    const availability = orderCancelAvailability(row({
      status: 'AllTraded',
      strategy_id: '/external',
      volume_traded: 2,
    }))
    expect(availability.cancellable).toBe(false)
    expect(availability.reason).toBe('该委托已全部成交，无可撤数量')
  })
})

describe('成交量显示（对话框「已成交/总量」）', () => {
  it('输出 已成交/总量', () => {
    expect(orderCancelFilledText(row({ volume: 5, volume_traded: 2 }))).toBe('2 / 5')
  })

  it('未成交时显示 0 / 总量（不是占位——0 手成交是已知事实）', () => {
    expect(orderCancelFilledText(row({ volume: 3, volume_traded: 0 }))).toBe('0 / 3')
  })
})

describe('撤单失败的可读原因（契约 rest §2.9.13 预检 / §1 code 清单）', () => {
  it('admin_required（403）说明需要管理员权限', () => {
    expect(orderCancelErrorText({ status: 403, body: { code: 'admin_required' } }))
      .toBe('需要管理员权限才能撤单')
  })

  it('account_not_found（404）说明账户不存在', () => {
    expect(orderCancelErrorText({ status: 404, body: { code: 'account_not_found' } }))
      .toBe('交易账户不存在（可能已被删除）')
  })

  it('gateway_not_running（409）说明网关未运行', () => {
    expect(orderCancelErrorText({ status: 409, body: { code: 'gateway_not_running' } }))
      .toBe('交易网关未运行')
  })

  it('account_offline（409）说明账户未就绪', () => {
    expect(orderCancelErrorText({ status: 409, body: { code: 'account_offline' } }))
      .toBe('交易账户未就绪（未登录或离线）')
  })

  it('无状态码（没连上服务）给出网络类原因', () => {
    expect(orderCancelErrorText(new Error('network down'))).toBe('撤单失败：无法连接服务')
  })

  it('503（通道不可用）与 400（参数不可解释）分别给出各自原因', () => {
    expect(orderCancelErrorText({ status: 503, body: { error: 'shm write failed' } }))
      .toBe('交易通道不可用（服务未能写入事件通道）')
    expect(orderCancelErrorText({ status: 400, body: { error: 'bad request' } }))
      .toBe('撤单请求参数不合法（已阻止）')
  })

  it('未登记的状态码回落到带状态码的通用文案，不回显英文 error', () => {
    expect(orderCancelErrorText({ status: 418, body: { error: 'teapot' } }))
      .toBe('撤单失败（HTTP 418）')
  })
})

describe('等待回报的超时文案（契约 webui-ws §5 第 1/18 条）', () => {
  it('超时文案只表示未确认，不得说成失败', () => {
    expect(ORDER_CANCEL_REPORT_TIMEOUT_TEXT).toBe('撤单未确认，稍后在委托列表确认')
    expect(ORDER_CANCEL_REPORT_TIMEOUT_TEXT).not.toContain('失败')
  })
})
