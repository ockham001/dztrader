import { describe, it, expect } from 'vitest'
import {
  CANCELLABLE_ORDER_STATUSES,
  ORDER_CANCEL_REPORT_TIMEOUT_TEXT,
  TERMINAL_ORDER_STATUSES,
  isCancelDialogOpenable,
  orderCancelAvailability,
  orderCancelErrorText,
  orderCancelFilledText,
  type OrderCancelAvailability,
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

/**
 * 取出不可撤原因。类型上是可判别联合，因此断言前必须先收窄——这也让「可撤却说有原因」
 * 这类非法态不可能写成一条通过的测试。
 */
function blockedReason(availability: OrderCancelAvailability): string {
  if (availability.cancellable) throw new Error('expected non-cancellable, got cancellable')
  return availability.reason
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
      // 可撤的分支**没有** reason 字段（联合类型保证）——不存在「可撤却解释了原因」的态
      expect('reason' in availability).toBe(false)
    },
  )

  it('AllTraded 不提供撤单动作，原因说明已全部成交', () => {
    const availability = orderCancelAvailability(row({ status: 'AllTraded', volume_traded: 2 }))
    expect(availability.cancellable).toBe(false)
    expect(blockedReason(availability)).toBe('该委托已全部成交，无可撤数量')
  })

  it('Cancelled 不提供撤单动作，原因说明已撤', () => {
    const availability = orderCancelAvailability(row({ status: 'Cancelled' }))
    expect(availability.cancellable).toBe(false)
    expect(blockedReason(availability)).toBe('该委托已撤单')
  })

  it('Rejected（废单）不提供撤单动作，原因说明已被拒绝', () => {
    const availability = orderCancelAvailability(row({ status: 'Rejected' }))
    expect(availability.cancellable).toBe(false)
    expect(blockedReason(availability)).toBe('该委托已被柜台拒绝（废单），不可撤单')
  })

  it('PartTradedCancelled（部分成交后全部撤销，终态）不提供撤单动作，原因说明无撤单量', () => {
    const availability = orderCancelAvailability(row({
      status: 'PartTradedCancelled',
      volume: 3,
      volume_traded: 1,
    }))
    expect(availability.cancellable).toBe(false)
    expect(blockedReason(availability)).toBe('该委托部分成交后已撤销，无可撤数量')
  })

  it('Unknown 不提供撤单动作，且原因指出状态无法识别（不能撤一个读不懂状态的单）', () => {
    const availability = orderCancelAvailability(row({ status: 'Unknown' }))
    expect(availability.cancellable).toBe(false)
    expect(blockedReason(availability)).toContain('未知')
    expect(blockedReason(availability)).toContain('不可撤单')
  })

  it('八个状态全部有明确判定，不存在「无原因的不可撤」', () => {
    const statuses: TdOrderRow['status'][] = [
      'Submitting', 'NotTraded', 'PartTraded', 'AllTraded', 'Cancelled', 'Rejected',
      'PartTradedCancelled', 'Unknown',
    ]
    for (const status of statuses) {
      const availability = orderCancelAvailability(row({ status }))
      expect(typeof availability.cancellable).toBe('boolean')
      // 可撤 → 没有 reason 字段；不可撤 → 必有一句可展示的原因（票面：不给灰按钮让人猜）
      if (availability.cancellable) expect('reason' in availability).toBe(false)
      else expect(blockedReason(availability).length).toBeGreaterThan(0)
    }
  })
})

describe('终态不给入口 / Unknown 仍打开窗口（#788 / 契约 rest §2.9.3）', () => {
  it('终态只有四个：AllTraded / Cancelled / Rejected / PartTradedCancelled', () => {
    expect([...TERMINAL_ORDER_STATUSES])
      .toEqual(['AllTraded', 'Cancelled', 'Rejected', 'PartTradedCancelled'])
  })

  it.each(['AllTraded', 'Cancelled', 'Rejected', 'PartTradedCancelled'] as const)(
    '%s 是终态：不打开撤单窗口（连入口都不给）',
    (status) => {
      expect(isCancelDialogOpenable(row({ status }))).toBe(false)
    },
  )

  it.each(['Submitting', 'NotTraded', 'PartTraded', 'Unknown'] as const)(
    '%s 不是终态：仍打开撤单窗口（Unknown 要展示不可撤原因）',
    (status) => {
      expect(isCancelDialogOpenable(row({ status }))).toBe(true)
    },
  )

  it('八个状态全部有明确判定：四个终态不打开，其余四个打开', () => {
    const statuses: TdOrderRow['status'][] = [
      'Submitting', 'NotTraded', 'PartTraded', 'AllTraded', 'Cancelled', 'Rejected',
      'PartTradedCancelled', 'Unknown',
    ]
    expect(statuses.filter(status => isCancelDialogOpenable(row({ status }))))
      .toEqual(['Submitting', 'NotTraded', 'PartTraded', 'Unknown'])
  })
})

describe('来源不是撤单判据（#788：外部单与本地单一视同仁）', () => {
  it.each(['/external', '', '/manual', 'stg_demo'])(
    '可撤状态 + strategy_id=%j 同样可撤',
    (strategy_id) => {
      for (const status of ['Submitting', 'NotTraded', 'PartTraded'] as const) {
        const availability = orderCancelAvailability(row({ status, strategy_id }))
        expect(availability.cancellable).toBe(true)
        // 可撤分支没有 reason 字段（联合类型保证）：不再有「外部委托不可撤」这类来源文案
        expect('reason' in availability).toBe(false)
      }
    },
  )

  it('外部单在终态时给出状态原因，不再出现「外部委托」', () => {
    const availability = orderCancelAvailability(row({
      status: 'AllTraded',
      strategy_id: '/external',
      volume_traded: 2,
    }))
    expect(availability.cancellable).toBe(false)
    expect(blockedReason(availability)).toBe('该委托已全部成交，无可撤数量')
  })

  it('Unknown 的外部单原因是「状态未知」而不是「外部委托」，且窗口照开', () => {
    const unknownExternal = row({ status: 'Unknown', strategy_id: '/external' })
    const availability = orderCancelAvailability(unknownExternal)
    expect(availability.cancellable).toBe(false)
    expect(blockedReason(availability)).toContain('未知')
    expect(blockedReason(availability)).not.toContain('外部委托')
    expect(isCancelDialogOpenable(unknownExternal)).toBe(true)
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

  it('password_change_required（403）说明先完成强制改密，不误报成权限问题', () => {
    // 强制改密门禁（契约 rest §1）：被重置口令的账户在改密前所有接口 403，
    // 与 admin 角色无关——不单列就会落进「需要管理员权限」这条错误结论。
    expect(orderCancelErrorText({ status: 403, body: { code: 'password_change_required' } }))
      .toBe('需要先完成强制修改密码')
  })

  it('纯 403/401（不带 code）分别给出权限与登录失效原因', () => {
    expect(orderCancelErrorText({ status: 403, body: { error: 'forbidden' } }))
      .toBe('需要管理员权限才能撤单')
    expect(orderCancelErrorText({ status: 401, body: { error: 'unauthorized' } }))
      .toBe('登录状态已失效，请重新登录')
  })

  it('409 无 code 时给出通用「当前不可撤单」，不猜测具体原因', () => {
    expect(orderCancelErrorText({ status: 409, body: { error: 'conflict' } }))
      .toBe('交易账户当前不可撤单')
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
