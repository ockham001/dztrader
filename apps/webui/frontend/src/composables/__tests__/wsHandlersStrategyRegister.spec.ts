import { describe, it, expect, vi, beforeEach } from 'vitest'
import { setActivePinia, createPinia } from 'pinia'

// 捕获 wsHandlers 注册的处理函数（不启动真实 WS 连接）：验证 strategy_register_result 的
// 唯一出口把结果交给 strategies store（契约 webui-ws §2.3）。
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
  },
}))

await import('@/composables/wsHandlers')
import { strategiesApi } from '@/api/strategies'
import { useStrategiesStore } from '@/stores/strategies'

function dispatch(type: string, payload: unknown, instanceId?: string): void {
  const handler = registered.get(type)
  if (!handler) throw new Error(`no handler registered for ${type}`)
  handler(payload as never, instanceId)
}

describe('wsHandlers · strategy_register_result（#1006）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    vi.mocked(strategiesApi.list).mockResolvedValue([])
  })

  it('已注册 handler 并把匹配 request_id 的结果交给 strategies store', async () => {
    expect(registered.has('strategy_register_result')).toBe(true)
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 101 })
    const store = useStrategiesStore()
    await store.registerStrategy({ name: 'stg_demo', exe: '/data/stg_demo', kind: 'native', md_source: 'dzmd_ctp' })
    expect(store.registerPhase).toBe('waiting')

    // 未知 request_id 忽略
    dispatch('strategy_register_result', { request_id: 999, ok: true })
    expect(store.registerPhase).toBe('waiting')

    dispatch('strategy_register_result', { request_id: 101, ok: true })
    expect(store.registerPhase).toBe('success')
    expect(strategiesApi.list).toHaveBeenCalledTimes(1)
  })

  it('ok=false 经 handler 写入失败态与可读原因', async () => {
    vi.mocked(strategiesApi.create).mockResolvedValue({ request_id: 102 })
    const store = useStrategiesStore()
    await store.registerStrategy({ name: 'stg_demo', exe: '/data/stg_demo', kind: 'native', md_source: 'dzmd_ctp' })
    dispatch('strategy_register_result', {
      request_id: 102, ok: false, code: 'md_source_not_registered', error: '',
    })
    expect(store.registerPhase).toBe('failed')
    expect(store.registerError).toBe('行情源未注册')
  })
})
