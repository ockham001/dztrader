// 交易账户出入金的 WS 接线（#932；契约 webui-ws §2.2 / §5 第 22 条 / 契约 td-account-ops）。
// wsHandlers 是唯一注册点：td_transfer_rsp / td_transfer_rtn → notifyTdTransfer* → 弹窗监听器；
// notify_ui 是纯通知帧，永不清 pending、也不触发出入金结果监听器。
import { describe, it, expect, beforeEach, vi } from 'vitest'
import { createPinia, setActivePinia } from 'pinia'

const captured = vi.hoisted(() => new Map<string, (payload: unknown, instanceId?: string) => void>())

vi.mock('@/composables/wsClient', () => ({
  registerHandler: (type: string, handler: (payload: unknown, instanceId?: string) => void) => {
    captured.set(type, handler)
  },
  useWebSocket: () => ({ connectionState: { value: 'connected' } }),
}))

await import('@/composables/wsHandlers')
import {
  normalizeTdTransferRsp,
  resetTdTransferForTest,
  subscribeTdTransfer,
  takeEarlyTdTransferResult,
  tdTransferBankStorageKey,
  TD_TRANSFER_RTN_TIMEOUT_MS,
} from '@/composables/tdTransfer'
import type { TdTransferRsp } from '@/types/api'

function dispatch(type: string, payload: unknown): void {
  const handler = captured.get(type)
  if (!handler) throw new Error(`no handler registered for ${type}`)
  handler(payload)
}

function rsp(overrides: Partial<TdTransferRsp> = {}): TdTransferRsp {
  return {
    account_id: 'account_001',
    request_id: 42,
    trade_code: '202001',
    error_id: 0,
    error_msg: '',
    trade_amount: 10000,
    transfer_status: '0',
    time: 34200,
    ...overrides,
  }
}

describe('wsHandlers · td_transfer_rsp / td_transfer_rtn（#932）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    resetTdTransferForTest()
  })

  it('已注册 td_transfer_rsp 与 td_transfer_rtn handler，且 RTN 超时常量为 30 秒', () => {
    expect(captured.has('td_transfer_rsp')).toBe(true)
    expect(captured.has('td_transfer_rtn')).toBe(true)
    expect(TD_TRANSFER_RTN_TIMEOUT_MS).toBe(30_000)
  })

  it('分发到监听器：RSP 与 RTN 各自的 kind 与归一后的契约字段', () => {
    const listener = vi.fn()
    subscribeTdTransfer(listener)

    dispatch('td_transfer_rsp', rsp({ error_id: 3, error_msg: 'CTP:银行密码错误' }))
    dispatch('td_transfer_rtn', rsp({ request_id: 43, error_id: 0, transfer_status: '0' }))

    expect(listener).toHaveBeenCalledTimes(2)
    expect(listener).toHaveBeenNthCalledWith(1, {
      kind: 'rsp',
      rsp: {
        account_id: 'account_001',
        request_id: 42,
        trade_code: '202001',
        error_id: 3,
        error_msg: 'CTP:银行密码错误',
        trade_amount: 10000,
        transfer_status: '0',
        time: 34200,
      },
    })
    expect(listener).toHaveBeenNthCalledWith(2, {
      kind: 'rtn',
      rsp: {
        account_id: 'account_001',
        request_id: 43,
        trade_code: '202001',
        error_id: 0,
        error_msg: '',
        trade_amount: 10000,
        transfer_status: '0',
        time: 34200,
      },
    })
  })

  it('退订后不再收到结果', () => {
    const listener = vi.fn()
    const unsubscribe = subscribeTdTransfer(listener)
    unsubscribe()

    dispatch('td_transfer_rsp', rsp())
    dispatch('td_transfer_rtn', rsp())

    expect(listener).not.toHaveBeenCalled()
  })

  it('非法载荷（null / 缺字段 / 错类型 / 非有限金额 / 空账户）静默丢弃、不打扰监听器', () => {
    const listener = vi.fn()
    subscribeTdTransfer(listener)

    dispatch('td_transfer_rtn', null)
    dispatch('td_transfer_rtn', {})
    dispatch('td_transfer_rtn', { ...rsp(), account_id: '' })
    dispatch('td_transfer_rtn', { ...rsp(), request_id: '42' })
    dispatch('td_transfer_rtn', { ...rsp(), request_id: 1.5 })
    dispatch('td_transfer_rtn', { ...rsp(), trade_code: 202001 })
    dispatch('td_transfer_rtn', { ...rsp(), error_id: 1.5 })
    dispatch('td_transfer_rtn', { ...rsp(), error_msg: null })
    dispatch('td_transfer_rtn', { ...rsp(), trade_amount: Number.NaN })
    dispatch('td_transfer_rtn', { ...rsp(), trade_amount: Number.POSITIVE_INFINITY })
    dispatch('td_transfer_rtn', { ...rsp(), trade_amount: '10000' })
    dispatch('td_transfer_rtn', { ...rsp(), transfer_status: 0 })
    dispatch('td_transfer_rtn', { ...rsp(), time: 1.5 })

    expect(listener).not.toHaveBeenCalled()
    expect(takeEarlyTdTransferResult(42)).toBeNull()
  })

  it('不要求 bank_balance：缺省合法；旧帧携带时忽略且不传给监听器', () => {
    const listener = vi.fn()
    subscribeTdTransfer(listener)

    dispatch('td_transfer_rtn', rsp())
    dispatch('td_transfer_rtn', { ...rsp({ request_id: 51 }), bank_balance: 0 })

    expect(listener).toHaveBeenCalledTimes(2)
    for (const call of listener.mock.calls) {
      const received = (call[0] as { rsp: Record<string, unknown> }).rsp
      expect(received).not.toHaveProperty('bank_balance')
    }
    expect(normalizeTdTransferRsp(rsp())).toEqual(rsp())
  })

  it('结果只保留契约字段：即使帧里混入密码字段也不会传给监听器', () => {
    const listener = vi.fn()
    subscribeTdTransfer(listener)

    dispatch('td_transfer_rsp', {
      ...rsp(),
      bank_password: 'bank-secret',
      future_password: 'fund-secret',
    })

    expect(listener).toHaveBeenCalledTimes(1)
    const received = (listener.mock.calls[0][0] as { rsp: Record<string, unknown> }).rsp
    expect(received).not.toHaveProperty('bank_password')
    expect(received).not.toHaveProperty('future_password')
    expect(JSON.stringify(listener.mock.calls[0][0])).not.toContain('secret')
  })

  it('notify_ui 不触发出入金结果监听器（纯通知帧永不作 pending 清除信号）', () => {
    const listener = vi.fn()
    subscribeTdTransfer(listener)

    dispatch('notify_ui', {
      source: 'dztd_ctp',
      level: 'info',
      message: '账户 主账户 入金 10000 成功',
      timestamp: 1_700_000_000,
      popup: false,
      account_id: 'account_001',
    })

    expect(listener).not.toHaveBeenCalled()
  })
})

describe('tdTransfer · 早到暂存与归一（WS 先于 HTTP 响应）', () => {
  beforeEach(() => {
    vi.resetAllMocks()
    resetTdTransferForTest()
  })

  it('同一 request_id 的 RSP 与 RTN 分槽暂存并可一次认领', () => {
    dispatch('td_transfer_rsp', rsp({ request_id: 77, error_id: 2, error_msg: 'rejected' }))
    dispatch('td_transfer_rtn', rsp({ request_id: 77, error_id: 0, transfer_status: '0' }))

    const early = takeEarlyTdTransferResult(77)
    expect(early).not.toBeNull()
    expect(early?.rsp).toEqual(rsp({ request_id: 77, error_id: 2, error_msg: 'rejected' }))
    expect(early?.rtn).toEqual(rsp({ request_id: 77, error_id: 0, transfer_status: '0' }))
    expect(takeEarlyTdTransferResult(77)).toBeNull()
  })

  it('仅 RTN / 仅 RSP 的早到条目各自只含对应槽位', () => {
    dispatch('td_transfer_rtn', rsp({ request_id: 81 }))
    dispatch('td_transfer_rsp', rsp({ request_id: 82, error_id: 1, error_msg: '' }))

    const rtnOnly = takeEarlyTdTransferResult(81)
    expect(rtnOnly).toEqual({ rtn: rsp({ request_id: 81 }) })
    expect(rtnOnly).not.toHaveProperty('rsp')
    const rspOnly = takeEarlyTdTransferResult(82)
    expect(rspOnly).toEqual({ rsp: rsp({ request_id: 82, error_id: 1, error_msg: '' }) })
    expect(rspOnly).not.toHaveProperty('rtn')
  })

  it('request_id=0 或非正数不入早到暂存（无法关联的响应不改在途请求），但仍分发给监听器', () => {
    const listener = vi.fn()
    subscribeTdTransfer(listener)

    dispatch('td_transfer_rsp', rsp({ request_id: 0 }))
    dispatch('td_transfer_rtn', rsp({ request_id: -1 }))

    expect(listener).toHaveBeenCalledTimes(2)
    expect(takeEarlyTdTransferResult(0)).toBeNull()
    expect(takeEarlyTdTransferResult(-1)).toBeNull()
    expect(takeEarlyTdTransferResult(Number.NaN)).toBeNull()
  })

  it('早到暂存有界（16 条）：超出时淘汰最早的 request_id', () => {
    for (let id = 1; id <= 17; id += 1) {
      dispatch('td_transfer_rtn', rsp({ request_id: id }))
    }
    expect(takeEarlyTdTransferResult(1)).toBeNull()
    expect(takeEarlyTdTransferResult(2)).toEqual({ rtn: rsp({ request_id: 2 }) })
    expect(takeEarlyTdTransferResult(17)).toEqual({ rtn: rsp({ request_id: 17 }) })
  })

  it('resetTdTransferForTest 清空监听器与早到暂存（防跨用例泄漏）', () => {
    const listener = vi.fn()
    subscribeTdTransfer(listener)
    dispatch('td_transfer_rtn', rsp({ request_id: 88 }))

    resetTdTransferForTest()

    expect(takeEarlyTdTransferResult(88)).toBeNull()
    dispatch('td_transfer_rtn', rsp({ request_id: 89 }))
    expect(listener).toHaveBeenCalledTimes(1)
  })

  it('reset 后两个 hub 的稳定 bridge 重新挂回：重新订阅仍可收到 rsp/rtn 分发与早到认领', () => {
    resetTdTransferForTest()
    const listener = vi.fn()
    subscribeTdTransfer(listener)

    dispatch('td_transfer_rsp', rsp({ request_id: 91, error_id: 2, error_msg: 'x' }))
    dispatch('td_transfer_rtn', rsp({ request_id: 92, error_id: 0, transfer_status: '0' }))

    expect(listener).toHaveBeenCalledTimes(2)
    expect(listener).toHaveBeenNthCalledWith(1, {
      kind: 'rsp',
      rsp: rsp({ request_id: 91, error_id: 2, error_msg: 'x' }),
    })
    expect(listener).toHaveBeenNthCalledWith(2, {
      kind: 'rtn',
      rsp: rsp({ request_id: 92, error_id: 0, transfer_status: '0' }),
    })
    expect(takeEarlyTdTransferResult(91)).toEqual({
      rsp: rsp({ request_id: 91, error_id: 2, error_msg: 'x' }),
    })
    expect(takeEarlyTdTransferResult(92)).toEqual({
      rtn: rsp({ request_id: 92, error_id: 0, transfer_status: '0' }),
    })
  })

  it('非敏感记忆键按用户命名空间：已识别用户带后缀，身份未知回退无后缀', () => {
    expect(tdTransferBankStorageKey(7)).toBe('dztrader:td-transfer-bank:v1:7')
    expect(tdTransferBankStorageKey(0)).toBe('dztrader:td-transfer-bank:v1:0')
    expect(tdTransferBankStorageKey('u1')).toBe('dztrader:td-transfer-bank:v1:u1')
    expect(tdTransferBankStorageKey(null)).toBe('dztrader:td-transfer-bank:v1')
    expect(tdTransferBankStorageKey('')).toBe('dztrader:td-transfer-bank:v1')
  })
})
