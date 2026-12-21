// 策略控制台实时输出订阅交互（#1012，契约 webui-ws §2.3/§3/§4/§5 第 24 条/§6；契约 rest §2.14 / §4）：
// 覆盖订阅生命周期（打开/切换/关闭卸载/重连/非管理员）、wsHandlers → 面板实时渲染、
// 边界去重（历史先到 / 实时先到 / 窗口外 / 重复实时 / 方向不同）、strategy_output_unsubscribed
// 清除订阅态与 reason 中文提示。
import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import type { Ref } from 'vue'
import { createPinia, setActivePinia } from 'pinia'
import { strategiesApi } from '@/api/strategies'
import { formatDateTime } from '@/composables/format'
import {
  resetStrategyConsoleLiveForTest,
  strategyConsoleLiveListenerCountForTest,
} from '@/composables/strategyConsoleLive'
import { useAuthStore } from '@/stores/auth'
import type { WsConnectionState } from '@/composables/wsClient'
import type { StrategyConsoleIoItem, StrategyConsoleIoResponse } from '@/types/api'
import type { StrategyOutputPayload } from '@/types/generated'
import StrategyConsolePanel from '../StrategyConsolePanel.vue'

// 可控 WS 客户端 mock（参考 LogViewerTab.spec）：subscribe/unsubscribe spy + 可写 connectionState ref +
// registerHandler 捕获表（供 dispatch 经真实 wsHandlers → 模块级 hub → 面板）。
const wsMocks = vi.hoisted(() => ({
  subscribeStrategyOutput: vi.fn(),
  unsubscribeStrategyOutput: vi.fn(),
  registered: new Map<string, (payload: never, instanceId?: string) => void>(),
  state: {} as { ref?: Ref<WsConnectionState> },
}))

vi.mock('@/composables/wsClient', async () => {
  const { ref, readonly } = await import('vue')
  wsMocks.state.ref = ref<WsConnectionState>('connected')
  return {
    useWebSocket: () => ({
      connectionState: readonly(wsMocks.state.ref!),
      lastError: readonly(ref(null)),
      connect: vi.fn(),
      disconnect: vi.fn(),
      mdConnect: vi.fn(),
      mdDisconnect: vi.fn(),
      tdConnect: vi.fn(),
      tdDisconnect: vi.fn(),
      subscribeLog: vi.fn(),
      unsubscribeLog: vi.fn(),
      subscribeStrategyOutput: wsMocks.subscribeStrategyOutput,
      unsubscribeStrategyOutput: wsMocks.unsubscribeStrategyOutput,
    }),
    registerHandler: (type: string, handler: (payload: never, instanceId?: string) => void) => {
      wsMocks.registered.set(type, handler)
    },
    unregisterHandler: vi.fn(),
  }
})

vi.mock('@/api/strategies', () => ({
  strategiesApi: {
    consoleIo: vi.fn(),
    consoleInput: vi.fn(),
    list: vi.fn(),
    create: vi.fn(),
    patch: vi.fn(),
    consoleConfig: vi.fn(),
    updateConsoleConfig: vi.fn(),
  },
}))

await import('@/composables/wsHandlers')

function setRole(role: 'admin' | 'user'): void {
  useAuthStore().user = {
    id: 1,
    username: role,
    display_name: role,
    email: `${role}@x.com`,
    role,
    status: 'online',
    created_at: '2026-08-01',
  }
}

function item(overrides: Partial<StrategyConsoleIoItem> = {}): StrategyConsoleIoItem {
  return {
    id: 1,
    strategy_id: 'stg_x',
    direction: 'out',
    ts: 1700000000123,
    content: 'history',
    ...overrides,
  }
}

function available(
  items: StrategyConsoleIoItem[],
  nextCursor: string | null = null,
): StrategyConsoleIoResponse {
  return { available: true, items, next_cursor: nextCursor }
}

function live(overrides: Partial<StrategyOutputPayload> = {}): StrategyOutputPayload {
  return {
    strategy_id: 'stg_x',
    direction: 'out',
    ts: 1700000000000,
    content: 'live-out',
    ...overrides,
  }
}

function dispatch(type: string, payload: unknown): void {
  const handler = wsMocks.registered.get(type)
  if (!handler) throw new Error(`no handler registered for ${type}`)
  handler(payload as never)
}

let wrappers: VueWrapper[] = []

function mountPanel(strategyId = 'stg_x'): VueWrapper {
  const wrapper = mount(StrategyConsolePanel, { props: { strategyId } })
  wrappers.push(wrapper)
  return wrapper
}

function unmountPanel(wrapper: VueWrapper): void {
  wrapper.unmount()
  wrappers = wrappers.filter(w => w !== wrapper)
}

async function settle(): Promise<void> {
  await flushPromises()
  await nextTick()
}

async function reconnect(): Promise<void> {
  wsMocks.state.ref!.value = 'reconnecting'
  await nextTick()
  wsMocks.state.ref!.value = 'connected'
  await nextTick()
  await flushPromises()
}

function rowContents(wrapper: VueWrapper): string[] {
  return wrapper.findAll('[data-test="strategy-console-content"]').map(row => row.text())
}

beforeEach(() => {
  setActivePinia(createPinia())
  vi.clearAllMocks()
  wsMocks.state.ref!.value = 'connected'
  resetStrategyConsoleLiveForTest()
  setRole('admin')
})

afterEach(() => {
  for (const wrapper of wrappers.splice(0)) wrapper.unmount()
  resetStrategyConsoleLiveForTest()
  vi.clearAllMocks()
})

describe('StrategyConsolePanel · 实时订阅生命周期（#1012，契约 webui-ws §3/§5 第 24 条）', () => {
  it('管理员打开：订阅当前策略并加载历史；strategy_output 经 wsHandlers 追加实时行（方向/内容/时间）且过滤他策略', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([
      item({ id: 1, strategy_id: 'stg_x', direction: 'in', ts: 1700000000100, content: 'history-line' }),
    ]))
    const w = mountPanel('stg_x')
    await settle()

    expect(wsMocks.subscribeStrategyOutput).toHaveBeenCalledTimes(1)
    expect(wsMocks.subscribeStrategyOutput).toHaveBeenCalledWith('stg_x')
    expect(strategiesApi.consoleIo).toHaveBeenCalledWith('stg_x')
    // 订阅先于/同时于加载历史
    expect(wsMocks.subscribeStrategyOutput.mock.invocationCallOrder[0]!)
      .toBeLessThan(vi.mocked(strategiesApi.consoleIo).mock.invocationCallOrder[0]!)
    expect(w.find('[data-test="strategy-console-log"]').attributes('aria-live')).toBe('polite')
    expect(w.find('[data-test="strategy-console-log"]').attributes('aria-label')).toBe('策略控制台 · stg_x')

    const liveTs = 1700000000200
    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'out', ts: liveTs, content: 'live-line',
    }))
    await nextTick()

    const rows = w.findAll('[data-test="strategy-console-item"]')
    expect(rows.map(r => r.attributes('data-direction'))).toEqual(['out', 'in'])
    expect(rows[0].find('[data-test="strategy-console-direction"]').text()).toBe('输出')
    expect(rows[0].find('[data-test="strategy-console-content"]').text()).toBe('live-line')
    expect(rows[0].find('[data-test="strategy-console-time"]').text()).toBe(formatDateTime(liveTs))
    expect(rows[0].attributes('data-live')).toBe('true')
    expect(rows[0].attributes('data-item-id')).toBeUndefined()
    expect(rows[1].find('[data-test="strategy-console-content"]').text()).toBe('history-line')
    expect(rows[1].attributes('data-item-id')).toBe('1')
    expect(rows[1].attributes('data-live')).toBeUndefined()

    // 其它策略的实时消息（本连接订阅的是 stg_x）：不渲染
    dispatch('strategy_output', live({ strategy_id: 'stg_other', content: 'other-line' }))
    await nextTick()
    expect(rowContents(w)).toEqual(['live-line', 'history-line'])
  })

  it('非管理员：不订阅、不发历史请求、不渲染实时输出', async () => {
    setRole('user')
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([item()]))
    const w = mountPanel('stg_x')
    await settle()

    dispatch('strategy_output', live())
    await nextTick()

    expect(wsMocks.subscribeStrategyOutput).not.toHaveBeenCalled()
    expect(strategiesApi.consoleIo).not.toHaveBeenCalled()
    expect(w.find('[data-test="strategy-console-panel"]').exists()).toBe(false)
    expect(w.findAll('[data-test="strategy-console-item"]')).toHaveLength(0)
  })

  it('切换策略：先退订旧目标再订阅新目标、清旧历史与实时、加载新历史，旧策略实时消息不再渲染', async () => {
    vi.mocked(strategiesApi.consoleIo).mockImplementation(async (id) => available([
      item({
        id: id === 'stg_a' ? 1 : 2,
        strategy_id: id,
        content: `history-${id}`,
      }),
    ]))
    const w = mountPanel('stg_a')
    await settle()
    dispatch('strategy_output', live({ strategy_id: 'stg_a', ts: 1700000001000, content: 'live-a' }))
    await nextTick()
    expect(rowContents(w)).toEqual(['live-a', 'history-stg_a'])

    await w.setProps({ strategyId: 'stg_b' })
    await settle()

    expect(wsMocks.subscribeStrategyOutput.mock.calls.map(c => c[0])).toEqual(['stg_a', 'stg_b'])
    expect(wsMocks.unsubscribeStrategyOutput).toHaveBeenCalledTimes(1)
    const unsubOrder = wsMocks.unsubscribeStrategyOutput.mock.invocationCallOrder[0]!
    const resubOrder = wsMocks.subscribeStrategyOutput.mock.invocationCallOrder[1]!
    expect(unsubOrder).toBeLessThan(resubOrder)
    expect(strategiesApi.consoleIo).toHaveBeenLastCalledWith('stg_b')
    expect(rowContents(w)).toEqual(['history-stg_b'])

    // 旧策略实时消息不渲染；新策略实时消息渲染
    dispatch('strategy_output', live({ strategy_id: 'stg_a', ts: 1700000002000, content: 'late-a' }))
    await nextTick()
    expect(rowContents(w)).toEqual(['history-stg_b'])

    dispatch('strategy_output', live({ strategy_id: 'stg_b', ts: 1700000003000, content: 'live-b' }))
    await nextTick()
    expect(rowContents(w)).toEqual(['live-b', 'history-stg_b'])
  })

  it('关闭/卸载：组件卸载时退订并移除 hub 监听', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([]))
    const w = mountPanel('stg_x')
    await settle()
    expect(wsMocks.unsubscribeStrategyOutput).not.toHaveBeenCalled()
    expect(strategyConsoleLiveListenerCountForTest()).toEqual({ output: 1, unsubscribed: 1 })

    unmountPanel(w)
    await nextTick()

    expect(wsMocks.unsubscribeStrategyOutput).toHaveBeenCalledTimes(1)
    // 卸载后 hub 监听已取消（可观测计数归零）：后续消息分发不抛错、不新增订阅
    expect(strategyConsoleLiveListenerCountForTest()).toEqual({ output: 0, unsubscribed: 0 })
    expect(() => dispatch('strategy_output', live())).not.toThrow()
    expect(wsMocks.subscribeStrategyOutput).toHaveBeenCalledTimes(1)
  })

  it('重连（connected→reconnecting→connected）：重新订阅当前策略、重拉历史、恢复订阅态并清退订提示；首连不重复', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([
      item({ id: 1, strategy_id: 'stg_x', content: 'history' }),
    ]))
    const w = mountPanel('stg_x')
    await settle()
    // 首连（挂载时 state 已 connected）只订阅一次
    expect(wsMocks.subscribeStrategyOutput).toHaveBeenCalledTimes(1)

    dispatch('strategy_output_unsubscribed', { strategy_id: 'stg_x', reason: 'send failures' })
    await nextTick()
    expect(w.find('[data-test="strategy-console-live-unsubscribed"]').exists()).toBe(true)

    wsMocks.subscribeStrategyOutput.mockClear()
    vi.mocked(strategiesApi.consoleIo).mockClear()
    await reconnect()

    expect(wsMocks.subscribeStrategyOutput).toHaveBeenCalledTimes(1)
    expect(wsMocks.subscribeStrategyOutput).toHaveBeenCalledWith('stg_x')
    expect(strategiesApi.consoleIo).toHaveBeenCalledTimes(1)
    expect(strategiesApi.consoleIo).toHaveBeenCalledWith('stg_x')
    expect(w.find('[data-test="strategy-console-live-unsubscribed"]').exists()).toBe(false)

    dispatch('strategy_output', live({
      strategy_id: 'stg_x', ts: 1700000020000, content: 'live-after-reconnect',
    }))
    await nextTick()
    expect(rowContents(w)).toEqual(['live-after-reconnect', 'history'])
  })
})

describe('StrategyConsolePanel · 边界去重与历史合并（#1012，契约 webui-ws §5 第 24 条）', () => {
  it('历史先到：时间窗内同方向同内容的实时行只显示一条（保留历史行）', async () => {
    const T = 1700000000000
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([
      item({ id: 11, strategy_id: 'stg_x', direction: 'out', ts: T, content: 'same' }),
    ]))
    const w = mountPanel('stg_x')
    await settle()

    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'out', ts: T + 80, content: 'same',
    }))
    await nextTick()

    const rows = w.findAll('[data-test="strategy-console-item"]')
    expect(rows).toHaveLength(1)
    expect(rows[0].attributes('data-item-id')).toBe('11')
    expect(rows[0].attributes('data-live')).toBeUndefined()
  })

  it('时间窗外不误吞：同内容但 ts 相差 60s 的实时行与历史行共存', async () => {
    const T = 1700000000000
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([
      item({ id: 11, strategy_id: 'stg_x', direction: 'out', ts: T, content: 'same' }),
    ]))
    const w = mountPanel('stg_x')
    await settle()

    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'out', ts: T + 60_000, content: 'same',
    }))
    await nextTick()

    const rows = w.findAll('[data-test="strategy-console-item"]')
    expect(rows).toHaveLength(2)
    expect(rows[0].attributes('data-live')).toBe('true')
    expect(rows[0].attributes('data-item-id')).toBeUndefined()
    expect(rows[1].attributes('data-item-id')).toBe('11')
  })

  it('无对应历史行时：相同内容的重复实时行两条都保留（按接收逆序最新在前）', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([]))
    const w = mountPanel('stg_x')
    await settle()

    const msg = live({ strategy_id: 'stg_x', direction: 'out', ts: 1700000000000, content: 'dup' })
    dispatch('strategy_output', msg)
    dispatch('strategy_output', { ...msg, ts: 1700000000010 })
    await nextTick()

    const rows = w.findAll('[data-test="strategy-console-item"]')
    expect(rows).toHaveLength(2)
    expect(rows.every(row => row.attributes('data-live') === 'true')).toBe(true)
    expect(rowContents(w)).toEqual(['dup', 'dup'])
  })

  it('实时先到：历史首屏到达前收到实时条目仍保留，历史到达后 computed 自动去重', async () => {
    const T = 1700000000000
    let resolveHistory!: (value: StrategyConsoleIoResponse) => void
    const pending = new Promise<StrategyConsoleIoResponse>((resolve) => {
      resolveHistory = resolve
    })
    vi.mocked(strategiesApi.consoleIo).mockReturnValueOnce(pending)
    const w = mountPanel('stg_x')
    await nextTick()

    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'out', ts: T + 30, content: 'boundary',
    }))
    // 非重复的实时条目：用于证明实时条目确实保留到历史首屏到达（不只验证去重）
    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'out', ts: T + 40, content: 'fresh-live',
    }))
    await nextTick()
    expect(w.find('[data-test="strategy-console-loading"]').exists()).toBe(true)

    resolveHistory(available([
      item({ id: 5, strategy_id: 'stg_x', direction: 'out', ts: T, content: 'boundary' }),
    ]))
    await settle()

    const rows = w.findAll('[data-test="strategy-console-item"]')
    expect(rows).toHaveLength(2)
    // 实时条目保留（最新在前）+ 历史行去重后保留
    expect(rows[0].attributes('data-live')).toBe('true')
    expect(rows[0].text()).toContain('fresh-live')
    expect(rows[1].attributes('data-item-id')).toBe('5')
    expect(rows[1].text()).toContain('boundary')
  })

  it('历史一行只消一条实时；方向不同的同内容实时行不被误吞', async () => {
    const T = 1700000000000
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([
      item({ id: 7, strategy_id: 'stg_x', direction: 'in', ts: T, content: 'echo' }),
    ]))
    const w = mountPanel('stg_x')
    await settle()

    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'in', ts: T + 5, content: 'echo',
    }))
    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'in', ts: T + 6, content: 'echo',
    }))
    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'out', ts: T, content: 'echo',
    }))
    await nextTick()

    const rows = w.findAll('[data-test="strategy-console-item"]')
    expect(rows).toHaveLength(3)
    expect(rows.map(row => row.attributes('data-direction'))).toEqual(['out', 'in', 'in'])
    expect(rows[2].attributes('data-item-id')).toBe('7')
  })
})

describe('StrategyConsolePanel · strategy_output_unsubscribed（#1012，契约 webui-ws §2.3/§5 第 24 条）', () => {
  it('清除订阅态（后续实时不再渲染）、显示含策略 ID 的中文提示、不销毁历史；他策略退订不影响当前', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([
      item({ id: 3, strategy_id: 'stg_x', content: 'history-keep' }),
    ]))
    const w = mountPanel('stg_x')
    await settle()

    // 其它策略的退订通知不影响当前策略订阅态
    dispatch('strategy_output_unsubscribed', { strategy_id: 'stg_other', reason: 'send failures' })
    await nextTick()
    expect(w.find('[data-test="strategy-console-live-unsubscribed"]').exists()).toBe(false)

    dispatch('strategy_output', live({
      strategy_id: 'stg_x', ts: 1700000000000, content: 'still-live',
    }))
    await nextTick()
    expect(rowContents(w)).toEqual(['still-live', 'history-keep'])

    dispatch('strategy_output_unsubscribed', { strategy_id: 'stg_x', reason: 'send failures' })
    await nextTick()

    const notice = w.find('[data-test="strategy-console-live-unsubscribed"]')
    expect(notice.exists()).toBe(true)
    expect(notice.attributes('role')).toBe('status')
    expect(notice.text()).toContain('stg_x')
    expect(notice.text()).toContain('实时输出推送连续发送失败，已停止订阅')
    expect(notice.text()).not.toContain('send failures')
    // 历史列表保留
    expect(w.findAll('[data-test="strategy-console-item"]')).toHaveLength(2)
    expect(rowContents(w)).toContain('history-keep')

    // 订阅态已清除：同策略后续实时消息不再渲染
    dispatch('strategy_output', live({
      strategy_id: 'stg_x', ts: 1700000010000, content: 'after-unsub',
    }))
    await nextTick()
    expect(rowContents(w)).toEqual(['still-live', 'history-keep'])
  })

  it.each<[string, string]>([
    ['send failures', '实时输出推送连续发送失败，已停止订阅'],
    ['strategy_removed', '策略已被移除，实时输出已停止'],
    ['brand_new_reason', '实时输出已停止'],
  ])('reason=%s → 提示含策略 ID 与中文文案「%s」，不展示机器码', async (reason, expected) => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([]))
    const w = mountPanel('stg_x')
    await settle()

    dispatch('strategy_output_unsubscribed', { strategy_id: 'stg_x', reason })
    await nextTick()

    const notice = w.find('[data-test="strategy-console-live-unsubscribed"]')
    expect(notice.exists()).toBe(true)
    expect(notice.text()).toBe(`策略 stg_x 实时输出已停止：${expected}`)
    if (reason === 'brand_new_reason') {
      expect(notice.text()).not.toContain('brand_new_reason')
    }
  })
})
