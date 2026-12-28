// system_alerts 的 WS 接线（#1127；契约 webui-ws §2.1/§2.2/§2.6）：
// 增量消息 system_alerts（固定挂 dztraderd 的镜像域、无 instance_id）与连接 snapshot 的
// dztraderd.system_alerts 共用同一 store.applyPayload（全量替换、非法忽略保留旧值）；
// snapshot 中其他实例下的同名 domain 不采纳；重连由 snapshot 恢复最近一份。
import { describe, it, expect, beforeEach, vi } from 'vitest'
import { createPinia, setActivePinia } from 'pinia'

// 捕获 wsHandlers 注册的处理函数（不启动真实 WS 连接）
const captured = vi.hoisted(() => new Map<string, (payload: unknown, instanceId?: string) => void>())

vi.mock('@/composables/wsClient', () => ({
  registerHandler: (type: string, handler: (payload: unknown, instanceId?: string) => void) => {
    captured.set(type, handler)
  },
  useWebSocket: () => ({ connectionState: { value: 'connected' } }),
}))

await import('@/composables/wsHandlers')
import { useSystemAlertsStore } from '@/stores/systemAlerts'
import type { SystemAlertsPayload } from '@/types/generated'

function dispatch(type: string, payload: unknown, instanceId?: string): void {
  const handler = captured.get(type)
  if (!handler) throw new Error(`no handler registered for ${type}`)
  handler(payload, instanceId)
}

function makePayload(overrides: Partial<SystemAlertsPayload> = {}): SystemAlertsPayload {
  return {
    evaluated_at: 1_700_000_000_000,
    positions_ready: true,
    checks: {
      md: { level: 'normal', issues: [] },
      td: { level: 'normal', issues: [] },
      stg: { level: 'normal', issues: [] },
    },
    positions: [],
    ...overrides,
  }
}

describe('wsHandlers · system_alerts（#1127，契约 webui-ws §2.6）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
  })

  it('已注册 system_alerts handler', () => {
    expect(captured.has('system_alerts')).toBe(true)
  })

  it('system_alerts 消息写入 store：全量替换、后到覆盖先到', () => {
    const store = useSystemAlertsStore()
    expect(store.payload).toBeNull()

    const first = makePayload({
      evaluated_at: 1_700_000_000_000,
      positions_ready: false,
      positions_reason: 'not_evaluated',
      checks: {
        md: { level: 'normal', issues: [] },
        td: {
          level: 'warn',
          issues: [{ key: 'td_not_ready', level: 'warn', text: '交易账户登录未就绪' }],
        },
        stg: {
          level: 'unknown',
          issues: [{ key: 'stg_not_ready', level: 'unknown', text: '持仓匹配未评估' }],
        },
      },
      positions: [{
        account_id: 'acct_001',
        instrument_id: 'rb2601',
        actual_net: null,
        strategy_net: 1,
        position_diff: null,
        status: 'unknown',
      }],
    })
    const second = makePayload({
      evaluated_at: 1_700_000_005_000,
      positions_ready: true,
      checks: {
        md: { level: 'normal', issues: [] },
        td: { level: 'normal', issues: [] },
        stg: { level: 'normal', issues: [] },
      },
      positions: [{
        account_id: 'acct_001',
        instrument_id: 'rb2601',
        actual_net: 1,
        strategy_net: 1,
        position_diff: 0,
        status: 'matched',
      }],
    })

    dispatch('system_alerts', first)
    expect(store.payload).toEqual(first)

    dispatch('system_alerts', second)
    expect(store.payload).toEqual(second)
    expect(store.payload?.evaluated_at).toBe(1_700_000_005_000)
    expect(store.payload?.checks.td.issues).toEqual([])
    expect(store.payload?.checks.td.level).toBe('normal')
    expect(store.payload?.checks.stg.level).toBe('normal')
    expect(store.payload?.positions).toEqual([{
      account_id: 'acct_001',
      instrument_id: 'rb2601',
      actual_net: 1,
      strategy_net: 1,
      position_diff: 0,
      status: 'matched',
    }])
    expect(store.payload).not.toHaveProperty('positions_reason')
  })

  it('system_alerts 非法载荷被忽略并保留旧值', () => {
    const store = useSystemAlertsStore()
    const valid = makePayload({
      checks: {
        md: {
          level: 'warn',
          issues: [{ key: 'md_not_ready', level: 'warn', text: '行情源登录未就绪' }],
        },
        td: { level: 'normal', issues: [] },
        stg: { level: 'normal', issues: [] },
      },
    })
    dispatch('system_alerts', valid)
    expect(store.payload).toEqual(valid)
    const kept = store.payload

    const invalidPayloads: unknown[] = [
      null,
      undefined,
      'oops',
      42,
      [],
      { ...valid, positions_ready: 'true' },
      { ...valid, evaluated_at: 'bad' },
      { ...valid, positions_reason: 1 },
      { ...valid, positions: 'bad' },
      { ...valid, checks: { md: valid.checks.md, td: valid.checks.td } },
      { ...valid, checks: { ...valid.checks, stg: { level: 'danger', issues: [] } } },
      { ...valid, checks: { ...valid.checks, md: { level: 'warn', issues: [{ key: 'k', text: '缺 level' }] } } },
    ]
    for (const invalid of invalidPayloads) {
      dispatch('system_alerts', invalid)
      expect(store.payload).toBe(kept)
      expect(store.payload).toEqual(valid)
    }
  })

  it('snapshot：dztraderd.system_alerts 恢复 store（模拟重连覆盖旧增量镜像）', () => {
    const store = useSystemAlertsStore()
    const beforeDisconnect = makePayload({
      evaluated_at: 1_700_000_000_000,
      checks: {
        md: { level: 'normal', issues: [] },
        td: { level: 'warn', issues: [{ key: 'td_not_ready', level: 'warn', text: '交易账户登录未就绪' }] },
        stg: { level: 'normal', issues: [] },
      },
    })
    dispatch('system_alerts', beforeDisconnect)
    expect(store.payload).toEqual(beforeDisconnect)

    const restored = makePayload({
      evaluated_at: 1_700_000_010_000,
      checks: {
        md: { level: 'normal', issues: [] },
        td: { level: 'unknown', issues: [{ key: 'td_unknown', level: 'unknown', text: '缺少状态信息' }] },
        stg: { level: 'normal', issues: [] },
      },
    })
    dispatch('snapshot', { dztraderd: { system_alerts: restored } })
    expect(store.payload).toEqual(restored)
    expect(store.payload?.checks.td.level).toBe('unknown')
    expect(store.payload?.checks.td.issues).toEqual([
      { key: 'td_unknown', level: 'unknown', text: '缺少状态信息' },
    ])
    expect(store.payload).not.toHaveProperty('positions_reason')
  })

  it('snapshot 中其他实例的 system_alerts 被忽略（固定实例 dztraderd）', () => {
    const store = useSystemAlertsStore()
    const payload = makePayload()
    dispatch('snapshot', {
      dzsysmon: { system_alerts: payload },
      dzmd_ctp: { system_alerts: payload },
    })
    expect(store.payload).toBeNull()

    const valid = makePayload({ evaluated_at: 1_700_000_000_001 })
    dispatch('system_alerts', valid)
    const kept = store.payload
    dispatch('snapshot', { dzsysmon: { system_alerts: payload } })
    expect(store.payload).toBe(kept)
    expect(store.payload).toEqual(valid)
  })

  it('snapshot 中非法 system_alerts 载荷被忽略并保留旧值', () => {
    const store = useSystemAlertsStore()
    const valid = makePayload()
    dispatch('system_alerts', valid)
    const kept = store.payload

    const invalidPayloads: unknown[] = [
      null,
      'oops',
      [],
      { ...valid, positions_ready: 'true' },
      { ...valid, evaluated_at: Number.NaN },
      { ...valid, positions: 'bad' },
      { ...valid, checks: null },
      { ...valid, checks: { md: valid.checks.md, stg: valid.checks.stg } },
    ]
    for (const invalid of invalidPayloads) {
      dispatch('snapshot', { dztraderd: { system_alerts: invalid } })
      expect(store.payload).toBe(kept)
      expect(store.payload).toEqual(valid)
    }
  })

  it('snapshot 与增量消息同形状共用同一 apply（两条路径都直接调 store.applyPayload）', () => {
    const store = useSystemAlertsStore()
    const applySpy = vi.spyOn(store, 'applyPayload')
    const viaSnapshot = makePayload({
      evaluated_at: 1_700_000_020_000,
      positions_ready: false,
      positions_reason: 'logical_position_not_ready',
      checks: {
        md: { level: 'normal', issues: [] },
        td: { level: 'normal', issues: [] },
        stg: {
          level: 'unknown',
          issues: [{ key: 'stg_not_ready', level: 'unknown', text: '逻辑持仓未完成启动同步' }],
        },
      },
    })
    const viaIncremental = makePayload({
      evaluated_at: 1_700_000_025_000,
      positions_ready: true,
    })

    dispatch('snapshot', { dztraderd: { system_alerts: viaSnapshot } })
    expect(applySpy).toHaveBeenCalledTimes(1)
    expect(applySpy).toHaveBeenCalledWith(viaSnapshot)
    expect(store.payload).toEqual(viaSnapshot)

    dispatch('system_alerts', viaIncremental)
    expect(applySpy).toHaveBeenCalledTimes(2)
    expect(applySpy).toHaveBeenCalledWith(viaIncremental)
    expect(store.payload).toEqual(viaIncremental)

    // snapshot 可恢复最近一份（与增量写入同一 apply：整份替换、不合并）
    dispatch('snapshot', { dztraderd: { system_alerts: viaSnapshot } })
    expect(applySpy).toHaveBeenCalledTimes(3)
    expect(applySpy).toHaveBeenLastCalledWith(viaSnapshot)
    expect(store.payload).toEqual(viaSnapshot)
    expect(store.payload?.positions_reason).toBe('logical_position_not_ready')
  })
})
