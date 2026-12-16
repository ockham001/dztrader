// 交易账户改密的 WS 接线（#931；契约 webui-ws §2.2 / §5 第 21 条 / 契约 td-account-ops）。
// wsHandlers 是唯一注册点：td_password_update_rsp → notifyTdPasswordUpdate → 弹窗监听器；
// notify_ui 是纯通知帧，永不清 pending、也不触发改密结果监听器。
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
  resetTdPasswordUpdateForTest,
  subscribeTdPasswordUpdate,
  takeEarlyTdPasswordResult,
  TD_PASSWORD_UPDATE_TIMEOUT_MS,
} from '@/composables/tdPasswordUpdate'
import type { TdPasswordUpdateRsp } from '@/types/api'

function dispatch(type: string, payload: unknown): void {
  const handler = captured.get(type)
  if (!handler) throw new Error(`no handler registered for ${type}`)
  handler(payload)
}

function rsp(overrides: Partial<TdPasswordUpdateRsp> = {}): TdPasswordUpdateRsp {
  return {
    account_id: 'account_001',
    password_type: 'U',
    error_id: 0,
    error_msg: '',
    time: 0,
    request_id: 42,
    ...overrides,
  }
}

describe('wsHandlers · td_password_update_rsp（#931）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    resetTdPasswordUpdateForTest()
  })

  it('已注册 td_password_update_rsp handler，且超时常量为 10 秒', () => {
    expect(captured.has('td_password_update_rsp')).toBe(true)
    expect(TD_PASSWORD_UPDATE_TIMEOUT_MS).toBe(10_000)
  })

  it('分发到监听器：收到与契约同形的改密结果', () => {
    const listener = vi.fn()
    subscribeTdPasswordUpdate(listener)

    dispatch('td_password_update_rsp', rsp({ error_id: 3, error_msg: 'CTP:原密码错误' }))

    expect(listener).toHaveBeenCalledTimes(1)
    expect(listener).toHaveBeenCalledWith({
      account_id: 'account_001',
      password_type: 'U',
      error_id: 3,
      error_msg: 'CTP:原密码错误',
      time: 0,
      request_id: 42,
    })
  })

  it('退订后不再收到结果', () => {
    const listener = vi.fn()
    const unsubscribe = subscribeTdPasswordUpdate(listener)
    unsubscribe()

    dispatch('td_password_update_rsp', rsp())

    expect(listener).not.toHaveBeenCalled()
  })

  it('非法载荷（null / 缺字段 / 错类型 / 未知密码类型）静默丢弃、不打扰监听器', () => {
    const listener = vi.fn()
    subscribeTdPasswordUpdate(listener)

    dispatch('td_password_update_rsp', null)
    dispatch('td_password_update_rsp', {})
    dispatch('td_password_update_rsp', rsp({ password_type: 'X' as unknown as 'U' }))
    dispatch('td_password_update_rsp', { ...rsp(), request_id: '42' })
    dispatch('td_password_update_rsp', { ...rsp(), error_id: 1.5 })

    expect(listener).not.toHaveBeenCalled()
  })

  it('结果只保留契约字段：即使帧里混入密码字段也不会传给监听器', () => {
    const listener = vi.fn()
    subscribeTdPasswordUpdate(listener)

    dispatch('td_password_update_rsp', {
      ...rsp(),
      old_password: 'old-secret',
      new_password: 'new-secret',
    })

    expect(listener).toHaveBeenCalledTimes(1)
    const received = listener.mock.calls[0][0] as Record<string, unknown>
    expect(received).not.toHaveProperty('old_password')
    expect(received).not.toHaveProperty('new_password')
    expect(JSON.stringify(received)).not.toContain('secret')
  })

  it('notify_ui 不触发改密结果监听器（纯通知帧永不作 pending 清除信号）', () => {
    const listener = vi.fn()
    subscribeTdPasswordUpdate(listener)

    dispatch('notify_ui', {
      source: 'dztd_ctp',
      level: 'info',
      message: '账户 主账户 修改资金密码成功',
      timestamp: 1_700_000_000,
      popup: false,
      account_id: 'account_001',
    })

    expect(listener).not.toHaveBeenCalled()
  })
})

describe('tdPasswordUpdate · 早到暂存（WS 先于 HTTP 响应）', () => {
  beforeEach(() => {
    vi.resetAllMocks()
    resetTdPasswordUpdateForTest()
  })

  it('request_id 为正整数的合法结果可被认领一次；再次认领返回 null', () => {
    const listener = vi.fn()
    subscribeTdPasswordUpdate(listener)

    dispatch('td_password_update_rsp', rsp({ request_id: 77 }))

    expect(listener).toHaveBeenCalledTimes(1)
    expect(takeEarlyTdPasswordResult(77)).toEqual(rsp({ request_id: 77 }))
    expect(takeEarlyTdPasswordResult(77)).toBeNull()
  })

  it('request_id=0 或非正数不入早到暂存（无法关联的响应不改在途请求）', () => {
    dispatch('td_password_update_rsp', rsp({ request_id: 0 }))
    dispatch('td_password_update_rsp', rsp({ request_id: -1 }))

    expect(takeEarlyTdPasswordResult(0)).toBeNull()
    expect(takeEarlyTdPasswordResult(-1)).toBeNull()
    expect(takeEarlyTdPasswordResult(Number.NaN)).toBeNull()
  })

  it('resetTdPasswordUpdateForTest 清空监听器与早到暂存（防跨用例泄漏）', () => {
    const listener = vi.fn()
    subscribeTdPasswordUpdate(listener)
    dispatch('td_password_update_rsp', rsp({ request_id: 88 }))

    resetTdPasswordUpdateForTest()

    expect(takeEarlyTdPasswordResult(88)).toBeNull()
    dispatch('td_password_update_rsp', rsp({ request_id: 89 }))
    expect(listener).toHaveBeenCalledTimes(1)
  })
})
