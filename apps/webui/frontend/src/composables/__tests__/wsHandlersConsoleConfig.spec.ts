import { describe, it, expect, vi, beforeEach } from 'vitest'
import { setActivePinia, createPinia } from 'pinia'

// 捕获 wsHandlers 注册的处理函数（不启动真实 WS 连接）：验证 strategy_console_config
// 增量与 snapshot 域 dztraderd.strategy_console_config 走同一 apply（契约 webui-ws §2.1/§2.2）。
const registered = new Map<string, (payload: never, instanceId?: string) => void>()

vi.mock('@/composables/wsClient', () => ({
  registerHandler: (type: string, handler: (payload: never, instanceId?: string) => void) => {
    registered.set(type, handler)
  },
  useWebSocket: () => ({ connectionState: { value: 'connected' } }),
}))

vi.mock('@/api/strategies', () => ({
  strategiesApi: {
    list: vi.fn(),
    create: vi.fn(),
    patch: vi.fn(),
    consoleConfig: vi.fn(),
    updateConsoleConfig: vi.fn(),
  },
}))

await import('@/composables/wsHandlers')
import { strategiesApi } from '@/api/strategies'
import {
  STRATEGY_CONSOLE_CONFIG_CLAMPED_TEXT,
  STRATEGY_CONSOLE_CONFIG_FAILED_TEXT,
  STRATEGY_CONSOLE_CONFIG_PENDING_TEXT,
  STRATEGY_CONSOLE_CONFIG_SUCCESS_TEXT,
  STRATEGY_CONSOLE_CONFIG_TIMEOUT_MS,
  STRATEGY_CONSOLE_CONFIG_TIMEOUT_TEXT,
  useStrategiesStore,
} from '@/stores/strategies'
import type { StrategyConsoleConfig } from '@/types/api'
import {
  onStrategyOutput,
  onStrategyOutputUnsubscribed,
  resetStrategyConsoleLiveForTest,
} from '@/composables/strategyConsoleLive'

function dispatch(type: string, payload: unknown, instanceId?: string): void {
  const handler = registered.get(type)
  if (!handler) throw new Error(`no handler registered for ${type}`)
  handler(payload as never, instanceId)
}

const CONFIG: StrategyConsoleConfig = {
  max_rows_per_strategy: 5000,
  max_age_days: 30,
  max_total_rows: 100000,
  cleanup_interval_sec: 3600,
}

const NEXT: StrategyConsoleConfig = {
  max_rows_per_strategy: 2000,
  max_age_days: 7,
  max_total_rows: 50000,
  cleanup_interval_sec: 300,
}

describe('wsHandlers · strategy_console_config（#1011，契约 webui-ws §2.1/§2.2）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
  })

  it('已注册 handler：增量消息全量覆盖镜像，后到覆盖先到', () => {
    expect(registered.has('strategy_console_config')).toBe(true)
    const store = useStrategiesStore()
    expect(store.consoleConfig).toBeNull()

    dispatch('strategy_console_config', CONFIG)
    expect(store.consoleConfig).toEqual(CONFIG)

    dispatch('strategy_console_config', NEXT)
    expect(store.consoleConfig).toEqual(NEXT)

    // 后到覆盖先到：即使字段缺失/非法也不回退到旧值之外的猜测
    const partial = { ...NEXT, max_age_days: 14 }
    dispatch('strategy_console_config', partial)
    expect(store.consoleConfig).toEqual(partial)
  })

  it('非对象 / 缺字段 / 非正整数载荷防御性忽略（不写镜像、不清 pending）', () => {
    expect(registered.has('strategy_console_config')).toBe(true)
    const store = useStrategiesStore()
    store.applyConsoleConfig(CONFIG)

    const invalidPayloads: unknown[] = [
      null,
      undefined,
      'oops',
      42,
      [],
      { ...CONFIG, max_rows_per_strategy: undefined },
      { ...CONFIG, max_age_days: 0 },
      { ...CONFIG, max_total_rows: -1 },
      { ...CONFIG, cleanup_interval_sec: 1.5 },
      { ...CONFIG, cleanup_interval_sec: '60' },
      { max_rows_per_strategy: 5000 },
    ]
    for (const payload of invalidPayloads) {
      expect(store.applyConsoleConfig(payload)).toBe(false)
      expect(store.consoleConfig).toEqual(CONFIG)
    }
  })

  it('snapshot：dztraderd.strategy_console_config 分发到同一 apply（恢复镜像与保存 pending）', () => {
    const store = useStrategiesStore()
    dispatch('snapshot', {
      dztraderd: { strategy_console_config: CONFIG },
      dzmd_ctp: { strategy_console_config: NEXT },
    })
    // 固定挂 dztraderd；其它实例下的同名 domain 不采纳
    expect(store.consoleConfig).toEqual(CONFIG)
  })

  it('snapshot 非法 domain 值被忽略；dztraderd 无该域时镜像保持原值', () => {
    const store = useStrategiesStore()
    store.applyConsoleConfig(CONFIG)
    dispatch('snapshot', {
      dztraderd: { strategy_console_config: { ...CONFIG, max_total_rows: 0 } },
    })
    expect(store.consoleConfig).toEqual(CONFIG)
    dispatch('snapshot', { dztraderd: { process_config: {} } })
    expect(store.consoleConfig).toEqual(CONFIG)
  })

  it('保存 PUT 200 只进 pending；WS strategy_console_config 匹配提交值时清除 pending 并展示成功', async () => {
    vi.mocked(strategiesApi.updateConsoleConfig).mockResolvedValue({ ok: true })
    const store = useStrategiesStore()
    store.applyConsoleConfig(CONFIG)

    const res = await store.saveConsoleConfig(NEXT)
    expect(res.ok).toBe(true)
    expect(strategiesApi.updateConsoleConfig).toHaveBeenCalledWith(NEXT)
    expect(store.consoleConfigPending).toBe(true)
    expect(store.consoleConfigFeedback).toEqual({
      phase: 'pending', message: STRATEGY_CONSOLE_CONFIG_PENDING_TEXT,
    })

    // 到达前镜像仍是旧值（不做乐观更新）
    expect(store.consoleConfig).toEqual(CONFIG)

    dispatch('strategy_console_config', NEXT)
    expect(store.consoleConfigPending).toBe(false)
    expect(store.consoleConfig).toEqual(NEXT)
    expect(store.consoleConfigFeedback).toEqual({
      phase: 'success', message: STRATEGY_CONSOLE_CONFIG_SUCCESS_TEXT,
    })
  })

  it('主进程拒绝/回推旧值：WS 到达清除 pending，镜像保留旧值并展示失败信息', async () => {
    vi.mocked(strategiesApi.updateConsoleConfig).mockResolvedValue({ ok: true })
    const store = useStrategiesStore()
    store.applyConsoleConfig(CONFIG)
    await store.saveConsoleConfig(NEXT)
    expect(store.consoleConfigPending).toBe(true)

    // 主进程校验失败回推全量旧值
    dispatch('strategy_console_config', CONFIG)
    expect(store.consoleConfigPending).toBe(false)
    expect(store.consoleConfig).toEqual(CONFIG)
    expect(store.consoleConfigFeedback?.phase).toBe('failed')
    expect(store.consoleConfigFeedback?.message).toBe(STRATEGY_CONSOLE_CONFIG_FAILED_TEXT)
    expect(store.consoleConfigFeedback?.message).toContain('保留原配置')
  })

  it('cleanup_interval_sec 低于 60：主进程钳为 60 后回推视为保存成功并说明钳制', async () => {
    vi.mocked(strategiesApi.updateConsoleConfig).mockResolvedValue({ ok: true })
    const store = useStrategiesStore()
    store.applyConsoleConfig(CONFIG)
    const requested: StrategyConsoleConfig = { ...NEXT, cleanup_interval_sec: 5 }
    await store.saveConsoleConfig(requested)
    // 请求按输入发
    expect(strategiesApi.updateConsoleConfig).toHaveBeenCalledWith(requested)

    dispatch('strategy_console_config', { ...NEXT, cleanup_interval_sec: 60 })
    expect(store.consoleConfigPending).toBe(false)
    expect(store.consoleConfig?.cleanup_interval_sec).toBe(60)
    expect(store.consoleConfigFeedback).toEqual({
      phase: 'success', message: STRATEGY_CONSOLE_CONFIG_CLAMPED_TEXT,
    })
  })

  it('snapshot 在保存 pending 期间到达可作为生效信号结算（重连快照权威）', async () => {
    vi.mocked(strategiesApi.updateConsoleConfig).mockResolvedValue({ ok: true })
    const store = useStrategiesStore()
    store.applyConsoleConfig(CONFIG)
    await store.saveConsoleConfig(NEXT)
    expect(store.consoleConfigPending).toBe(true)

    dispatch('snapshot', { dztraderd: { strategy_console_config: NEXT } })
    expect(store.consoleConfigPending).toBe(false)
    expect(store.consoleConfig).toEqual(NEXT)
    expect(store.consoleConfigFeedback?.phase).toBe('success')
  })

  it('保存后 WS 迟迟不到：超时兜底清 pending 并给可读超时提示（保留旧值）', async () => {
    vi.mocked(strategiesApi.updateConsoleConfig).mockResolvedValue({ ok: true })
    const store = useStrategiesStore()
    store.applyConsoleConfig(CONFIG)
    vi.useFakeTimers()
    try {
      await store.saveConsoleConfig(NEXT)
      expect(store.consoleConfigPending).toBe(true)
      vi.advanceTimersByTime(STRATEGY_CONSOLE_CONFIG_TIMEOUT_MS + 1)
      expect(store.consoleConfigPending).toBe(false)
      expect(store.consoleConfig).toEqual(CONFIG)
      expect(store.consoleConfigFeedback).toEqual({
        phase: 'failed', message: STRATEGY_CONSOLE_CONFIG_TIMEOUT_TEXT,
      })
    } finally {
      vi.useRealTimers()
    }
  })

  it('GET 基线在途期间 WS 镜像到达：过期的 GET 响应不覆盖更新的 WS 镜像', async () => {
    let resolveGet!: (v: StrategyConsoleConfig) => void
    vi.mocked(strategiesApi.consoleConfig).mockImplementation(
      () => new Promise<StrategyConsoleConfig>(resolve => { resolveGet = resolve }),
    )
    const store = useStrategiesStore()
    const loading = store.loadConsoleConfig()
    dispatch('strategy_console_config', NEXT)
    expect(store.consoleConfig).toEqual(NEXT)

    resolveGet({ ...CONFIG })
    await loading
    expect(store.consoleConfig).toEqual(NEXT)
    expect(store.consoleConfigLoadError).toBeNull()
  })

  it('WS 帧先于 PUT HTTP 响应到达：响应返回后即时按当前镜像对账（不悬挂到超时）', async () => {
    let resolvePut!: (v: { ok: true }) => void
    vi.mocked(strategiesApi.updateConsoleConfig).mockImplementation(
      () => new Promise<{ ok: true }>(resolve => { resolvePut = resolve }),
    )
    const store = useStrategiesStore()
    store.applyConsoleConfig(CONFIG)

    const saving = store.saveConsoleConfig(NEXT)
    // HTTP 响应尚未返回，WS 已推送生效值
    dispatch('strategy_console_config', NEXT)
    expect(store.consoleConfig).toEqual(NEXT)

    resolvePut({ ok: true })
    await saving
    expect(store.consoleConfigPending).toBe(false)
    expect(store.consoleConfigFeedback).toEqual({
      phase: 'success', message: STRATEGY_CONSOLE_CONFIG_SUCCESS_TEXT,
    })
  })
})

describe('wsHandlers · strategy_output / strategy_output_unsubscribed（#1012，契约 webui-ws §2.3）', () => {
  it('注册两个实时控制消息 handler；ack 不注册 handler（仅表示受理，契约 §2.4）', () => {
    expect(registered.has('strategy_output')).toBe(true)
    expect(registered.has('strategy_output_unsubscribed')).toBe(true)
    expect(registered.has('subscribe_strategy_output_ack')).toBe(false)
    expect(registered.has('unsubscribe_strategy_output_ack')).toBe(false)
  })

  it('分发经模块级 hub 转发归一后的载荷；非法载荷丢弃', () => {
    const onOutput = vi.fn()
    const onUnsubscribed = vi.fn()
    const offOutput = onStrategyOutput(onOutput)
    const offUnsubscribed = onStrategyOutputUnsubscribed(onUnsubscribed)
    try {
      dispatch('strategy_output', {
        strategy_id: 'stg_x', direction: 'out', ts: 1700000000123, content: 'hello',
      })
      dispatch('strategy_output', { strategy_id: 'stg_x', direction: 'bad', ts: 1, content: 'x' })
      dispatch('strategy_output_unsubscribed', { strategy_id: 'stg_x', reason: 'send failures' })
      dispatch('strategy_output_unsubscribed', { strategy_id: 'stg_x', reason: 'brand_new_reason' })
      dispatch('strategy_output_unsubscribed', { strategy_id: '', reason: 'send failures' })

      expect(onOutput).toHaveBeenCalledTimes(1)
      expect(onOutput).toHaveBeenCalledWith({
        strategy_id: 'stg_x', direction: 'out', ts: 1700000000123, content: 'hello',
      })
      expect(onUnsubscribed).toHaveBeenCalledTimes(2)
      expect(onUnsubscribed).toHaveBeenNthCalledWith(1, {
        strategy_id: 'stg_x', reason: 'send failures',
      })
      expect(onUnsubscribed).toHaveBeenNthCalledWith(2, {
        strategy_id: 'stg_x', reason: 'brand_new_reason',
      })
    } finally {
      offOutput()
      offUnsubscribed()
      resetStrategyConsoleLiveForTest()
    }
  })
})
