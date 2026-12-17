// 银行余额查询的 WS 接线（#934；契约 webui-ws §2.2 / §5 / 契约 td-account-ops BankBalanceRsp）。
// wsHandlers 是唯一注册点：td_bank_balance_rsp → notifyTdBankBalanceRsp → 弹窗监听器；
// 未知/非法形状丢弃，request_id=0 不进入早到暂存，notify_ui 不触发余额结果监听器。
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
  TD_BANK_BALANCE_TIMEOUT_MS,
  formatTdBankBalanceTime,
  normalizeTdBankBalanceRsp,
  notifyTdBankBalanceRsp,
  resetTdBankBalanceForTest,
  subscribeTdBankBalance,
  takeEarlyTdBankBalanceResult,
} from '@/composables/tdBankBalance'
import type { TdBankBalanceRsp } from '@/types/api'

function dispatch(type: string, payload: unknown): void {
  const handler = captured.get(type)
  if (!handler) throw new Error(`no handler registered for ${type}`)
  handler(payload)
}

function rsp(overrides: Partial<TdBankBalanceRsp> = {}): TdBankBalanceRsp {
  return {
    request_id: 51,
    account_id: 'account_001',
    bank_id: '1',
    bank_account: '6222020200112233',
    currency_id: 'CNY',
    bank_use_amount: 12345.67,
    bank_fetch_amount: 10000,
    error_id: 0,
    error_msg: '',
    time: 34200,
    ...overrides,
  }
}

describe('wsHandlers · td_bank_balance_rsp（#934）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    resetTdBankBalanceForTest()
  })

  it('已注册 td_bank_balance_rsp handler，且超时常量为 10 秒', () => {
    expect(captured.has('td_bank_balance_rsp')).toBe(true)
    expect(TD_BANK_BALANCE_TIMEOUT_MS).toBe(10_000)
  })

  it('分发到监听器：归一后的契约 10 字段，不含任何密码字段', () => {
    const listener = vi.fn()
    subscribeTdBankBalance(listener)

    dispatch('td_bank_balance_rsp', rsp())

    expect(listener).toHaveBeenCalledTimes(1)
    expect(listener).toHaveBeenCalledWith(rsp())
  })

  it('退订后不再收到结果', () => {
    const listener = vi.fn()
    const unsubscribe = subscribeTdBankBalance(listener)
    unsubscribe()

    dispatch('td_bank_balance_rsp', rsp())

    expect(listener).not.toHaveBeenCalled()
  })

  it('非法载荷（null / 缺字段 / 错类型 / 非有限金额 / 空账户 / 非整数）静默丢弃、不打扰监听器', () => {
    const listener = vi.fn()
    subscribeTdBankBalance(listener)

    dispatch('td_bank_balance_rsp', null)
    dispatch('td_bank_balance_rsp', {})
    dispatch('td_bank_balance_rsp', { ...rsp(), request_id: '51' })
    dispatch('td_bank_balance_rsp', { ...rsp(), request_id: 1.5 })
    dispatch('td_bank_balance_rsp', { ...rsp(), account_id: '' })
    dispatch('td_bank_balance_rsp', { ...rsp(), account_id: 1 })
    dispatch('td_bank_balance_rsp', { ...rsp(), bank_id: null })
    dispatch('td_bank_balance_rsp', { ...rsp(), bank_account: 123 })
    dispatch('td_bank_balance_rsp', { ...rsp(), currency_id: null })
    dispatch('td_bank_balance_rsp', { ...rsp(), bank_use_amount: '12345' })
    dispatch('td_bank_balance_rsp', { ...rsp(), bank_use_amount: Number.NaN })
    dispatch('td_bank_balance_rsp', { ...rsp(), bank_fetch_amount: Number.POSITIVE_INFINITY })
    dispatch('td_bank_balance_rsp', { ...rsp(), error_id: 1.5 })
    dispatch('td_bank_balance_rsp', { ...rsp(), error_msg: null })
    dispatch('td_bank_balance_rsp', { ...rsp(), time: 1.5 })
    dispatch('td_bank_balance_rsp', { ...rsp(), bank_id: undefined })

    expect(listener).not.toHaveBeenCalled()
    expect(takeEarlyTdBankBalanceResult(51)).toBeNull()
  })

  it('金额为 null 合法（失败帧两金额 null）；不要求也不读取任何密码字段', () => {
    const listener = vi.fn()
    subscribeTdBankBalance(listener)

    dispatch('td_bank_balance_rsp', rsp({
      request_id: 52,
      bank_use_amount: null,
      bank_fetch_amount: null,
      error_id: 3,
      error_msg: 'CTP:资金密码错误',
      time: -1,
    }))

    expect(listener).toHaveBeenCalledTimes(1)
    expect(listener).toHaveBeenCalledWith(rsp({
      request_id: 52,
      bank_use_amount: null,
      bank_fetch_amount: null,
      error_id: 3,
      error_msg: 'CTP:资金密码错误',
      time: -1,
    }))
  })

  it('结果只保留契约字段：即使帧里混入密码字段也不会传给监听器', () => {
    const listener = vi.fn()
    subscribeTdBankBalance(listener)

    dispatch('td_bank_balance_rsp', {
      ...rsp(),
      bank_password: 'bank-secret',
      future_password: 'fund-secret',
    })

    expect(listener).toHaveBeenCalledTimes(1)
    const received = listener.mock.calls[0][0] as Record<string, unknown>
    expect(received).not.toHaveProperty('bank_password')
    expect(received).not.toHaveProperty('future_password')
    expect(JSON.stringify(listener.mock.calls[0][0])).not.toContain('secret')
  })

  it('notify_ui 不触发银行余额结果监听器（纯通知帧永不作 pending 清除信号）', () => {
    const listener = vi.fn()
    subscribeTdBankBalance(listener)

    dispatch('notify_ui', {
      source: 'dztd_ctp',
      level: 'info',
      message: '账户 主账户 查询银行余额',
      timestamp: 1_700_000_000,
      popup: false,
      account_id: 'account_001',
    })

    expect(listener).not.toHaveBeenCalled()
  })
})

describe('tdBankBalance · 早到暂存与归一（WS 先于 HTTP 响应）', () => {
  beforeEach(() => {
    vi.resetAllMocks()
    resetTdBankBalanceForTest()
  })

  it('早到结果按 request_id 暂存并可一次认领', () => {
    dispatch('td_bank_balance_rsp', rsp({ request_id: 77 }))

    expect(takeEarlyTdBankBalanceResult(77)).toEqual(rsp({ request_id: 77 }))
    expect(takeEarlyTdBankBalanceResult(77)).toBeNull()
  })

  it('request_id=0 或非正数不入早到暂存，但仍分发给监听器', () => {
    const listener = vi.fn()
    subscribeTdBankBalance(listener)

    dispatch('td_bank_balance_rsp', rsp({ request_id: 0 }))
    dispatch('td_bank_balance_rsp', rsp({ request_id: -1 }))

    expect(listener).toHaveBeenCalledTimes(2)
    expect(takeEarlyTdBankBalanceResult(0)).toBeNull()
    expect(takeEarlyTdBankBalanceResult(-1)).toBeNull()
    expect(takeEarlyTdBankBalanceResult(Number.NaN)).toBeNull()
  })

  it('早到暂存有界（16 条）：超出时淘汰最早的 request_id', () => {
    for (let id = 1; id <= 17; id += 1) {
      dispatch('td_bank_balance_rsp', rsp({ request_id: id }))
    }
    expect(takeEarlyTdBankBalanceResult(1)).toBeNull()
    expect(takeEarlyTdBankBalanceResult(2)).toEqual(rsp({ request_id: 2 }))
    expect(takeEarlyTdBankBalanceResult(17)).toEqual(rsp({ request_id: 17 }))
  })

  it('resetTdBankBalanceForTest 清空监听器与早到暂存，并重新挂回 bridge', () => {
    const listener = vi.fn()
    subscribeTdBankBalance(listener)
    dispatch('td_bank_balance_rsp', rsp({ request_id: 88 }))

    resetTdBankBalanceForTest()
    listener.mockClear()

    expect(takeEarlyTdBankBalanceResult(88)).toBeNull()
    const nextListener = vi.fn()
    subscribeTdBankBalance(nextListener)
    dispatch('td_bank_balance_rsp', rsp({ request_id: 89 }))
    expect(listener).not.toHaveBeenCalled()
    expect(nextListener).toHaveBeenCalledTimes(1)
    expect(takeEarlyTdBankBalanceResult(89)).toEqual(rsp({ request_id: 89 }))
  })

  it('notifyTdBankBalanceRsp / normalizeTdBankBalanceRsp 与 dispatch 同源', () => {
    const listener = vi.fn()
    subscribeTdBankBalance(listener)
    notifyTdBankBalanceRsp(rsp({ request_id: 90 }))
    expect(listener).toHaveBeenCalledTimes(1)
    expect(normalizeTdBankBalanceRsp(rsp())).toEqual(rsp())
    expect(normalizeTdBankBalanceRsp({ ...rsp(), bank_use_amount: undefined })).toBeNull()
  })

  it('查询时间格式：秒数 → HH:MM:SS，负值/非有限显示占位 —，0 为 00:00:00', () => {
    expect(formatTdBankBalanceTime(34200)).toBe('09:30:00')
    expect(formatTdBankBalanceTime(0)).toBe('00:00:00')
    expect(formatTdBankBalanceTime(86399)).toBe('23:59:59')
    expect(formatTdBankBalanceTime(-1)).toBe('—')
    expect(formatTdBankBalanceTime(Number.NaN)).toBe('—')
  })
})
