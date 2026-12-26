// 策略控制台实时输出订阅交互（#1012，契约 webui-ws §2.3/§3/§4/§5 第 24 条/§6；契约 rest §2.14 / §4）：
// 覆盖订阅生命周期（打开/切换/关闭卸载/重连/非管理员）、wsHandlers → 面板实时渲染、
// 边界去重（历史先到 / 实时先到 / 窗口外 / 重复实时 / 方向不同）、strategy_output_unsubscribed
// 清除订阅态与 reason 中文提示。
// #1173：正序追加到底部、贴底跟随（24px 阈值）、上翻不抢滚动与回到底部入口、新输出计数。
import { describe, it, expect, vi, beforeEach, afterEach, beforeAll, afterAll } from 'vitest'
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

// ---- 滚动几何测试接缝 S2（#1173）：jsdom 无布局，用 Object.defineProperty 模拟日志滚动区 ----
// 原型 getter 仅对 data-test="strategy-console-log" 生效（按当前日志行数计算 scrollHeight），
// 其余元素沿用 jsdom 原实现，因此首屏强制回底也能被观测。
const CONSOLE_ROW_HEIGHT = 40
const CONSOLE_CLIENT_HEIGHT = 100
const consoleScrollTopStore = new WeakMap<Element, number>()
const rawScrollDescriptors = {
  scrollTop: Object.getOwnPropertyDescriptor(Element.prototype, 'scrollTop'),
  scrollHeight: Object.getOwnPropertyDescriptor(Element.prototype, 'scrollHeight'),
  clientHeight: Object.getOwnPropertyDescriptor(Element.prototype, 'clientHeight'),
}

function isConsoleLogElement(el: Element): boolean {
  return el.getAttribute('data-test') === 'strategy-console-log'
}

function callRawGetter(descriptor: PropertyDescriptor | undefined, el: Element): number {
  const getter = descriptor?.get
  if (typeof getter !== 'function') return 0
  return (getter.call(el) as number | undefined) ?? 0
}

const consoleScrollHeightGetter = function (this: Element): number {
  if (!isConsoleLogElement(this)) return callRawGetter(rawScrollDescriptors.scrollHeight, this)
  return this.querySelectorAll('[data-test="strategy-console-item"]').length * CONSOLE_ROW_HEIGHT
} as unknown as () => number

const consoleClientHeightGetter = function (this: Element): number {
  if (!isConsoleLogElement(this)) return callRawGetter(rawScrollDescriptors.clientHeight, this)
  return CONSOLE_CLIENT_HEIGHT
} as unknown as () => number

const consoleScrollTopGetter = function (this: Element): number {
  if (!isConsoleLogElement(this)) return callRawGetter(rawScrollDescriptors.scrollTop, this)
  return consoleScrollTopStore.get(this) ?? 0
} as unknown as () => number

const consoleScrollTopSetter = function (this: Element, value: number): void {
  if (!isConsoleLogElement(this)) {
    const setter = rawScrollDescriptors.scrollTop?.set
    if (typeof setter === 'function') setter.call(this, value)
    return
  }
  consoleScrollTopStore.set(this, value)
} as unknown as (value: number) => void

beforeAll(() => {
  Object.defineProperty(Element.prototype, 'scrollHeight', {
    configurable: true,
    get: consoleScrollHeightGetter,
  })
  Object.defineProperty(Element.prototype, 'clientHeight', {
    configurable: true,
    get: consoleClientHeightGetter,
  })
  Object.defineProperty(Element.prototype, 'scrollTop', {
    configurable: true,
    get: consoleScrollTopGetter,
    set: consoleScrollTopSetter,
  })
})

afterAll(() => {
  if (rawScrollDescriptors.scrollHeight) {
    Object.defineProperty(Element.prototype, 'scrollHeight', rawScrollDescriptors.scrollHeight)
  }
  if (rawScrollDescriptors.clientHeight) {
    Object.defineProperty(Element.prototype, 'clientHeight', rawScrollDescriptors.clientHeight)
  }
  if (rawScrollDescriptors.scrollTop) {
    Object.defineProperty(Element.prototype, 'scrollTop', rawScrollDescriptors.scrollTop)
  }
})

function consoleLogElement(wrapper: VueWrapper): HTMLElement {
  return wrapper.find('[data-test="strategy-console-log"]').element as HTMLElement
}

function consoleScrollTop(wrapper: VueWrapper): number {
  return consoleLogElement(wrapper).scrollTop
}

async function userScrollLogTo(wrapper: VueWrapper, scrollTop: number): Promise<void> {
  const log = consoleLogElement(wrapper)
  log.scrollTop = scrollTop
  log.dispatchEvent(new Event('scroll'))
  await nextTick()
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
    // 历史行在前（正序），实时行按到达顺序追加到底部
    expect(rows.map(r => r.attributes('data-direction'))).toEqual(['in', 'out'])
    expect(rows[0].find('[data-test="strategy-console-direction"]').text()).toBe('输入')
    expect(rows[0].find('[data-test="strategy-console-content"]').text()).toBe('history-line')
    expect(rows[0].attributes('data-item-id')).toBe('1')
    expect(rows[0].attributes('data-live')).toBeUndefined()
    expect(rows[1].find('[data-test="strategy-console-direction"]').text()).toBe('输出')
    expect(rows[1].find('[data-test="strategy-console-content"]').text()).toBe('live-line')
    expect(rows[1].find('[data-test="strategy-console-time"]').text()).toBe(formatDateTime(liveTs))
    expect(rows[1].attributes('data-live')).toBe('true')
    expect(rows[1].attributes('data-item-id')).toBeUndefined()

    // 其它策略的实时消息（本连接订阅的是 stg_x）：不渲染
    dispatch('strategy_output', live({ strategy_id: 'stg_other', content: 'other-line' }))
    await nextTick()
    expect(rowContents(w)).toEqual(['history-line', 'live-line'])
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
    expect(rowContents(w)).toEqual(['history-stg_a', 'live-a'])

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
    expect(rowContents(w)).toEqual(['history-stg_b', 'live-b'])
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
    expect(rowContents(w)).toEqual(['history', 'live-after-reconnect'])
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
    // 历史行在前（正序）、未命中的实时行追加在底部
    expect(rows[0].attributes('data-item-id')).toBe('11')
    expect(rows[0].attributes('data-live')).toBeUndefined()
    expect(rows[1].attributes('data-live')).toBe('true')
    expect(rows[1].attributes('data-item-id')).toBeUndefined()
  })

  it('无对应历史行时：相同内容的重复实时行两条都保留（按到达顺序追加到底部）', async () => {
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
    // 历史行在前（去重后保留的 id=5）+ 未命中的实时条目追加在底部
    expect(rows[0].attributes('data-item-id')).toBe('5')
    expect(rows[0].text()).toContain('boundary')
    expect(rows[1].attributes('data-live')).toBe('true')
    expect(rows[1].text()).toContain('fresh-live')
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
    // 历史 id=7（in）在前；保留的实时行按到达顺序：seq2（in）→ seq3（out）
    expect(rows.map(row => row.attributes('data-direction'))).toEqual(['in', 'in', 'out'])
    expect(rows[0].attributes('data-item-id')).toBe('7')
    expect(rows[0].attributes('data-live')).toBeUndefined()
    expect(rows[1].attributes('data-live')).toBe('true')
    expect(rows[2].attributes('data-live')).toBe('true')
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
    expect(rowContents(w)).toEqual(['history-keep', 'still-live'])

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
    expect(rowContents(w)).toEqual(['history-keep', 'still-live'])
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

describe('StrategyConsolePanel · 正序展示与贴底跟随（#1173，契约 rest §4 / webui-ws §5 第 24 条）', () => {
  /** 服务端按 id 倒序返回 count 条历史（最新在前）；展示时反转为 h-1..h-count 正序 */
  function historyPage(count: number): StrategyConsoleIoItem[] {
    const history: StrategyConsoleIoItem[] = []
    for (let id = count; id >= 1; id -= 1) {
      history.push(item({
        id,
        strategy_id: 'stg_x',
        direction: 'out',
        ts: 1_700_000_000_000 + id,
        content: `h-${id}`,
      }))
    }
    return history
  }

  it('打开控制台：历史按正序展示并强制滚到底部；在底部时新实时输出自动滚到底部', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available(historyPage(5)))
    const w = mountPanel('stg_x')
    await settle()
    await nextTick()

    expect(rowContents(w)).toEqual(['h-1', 'h-2', 'h-3', 'h-4', 'h-5'])
    // 首屏强制回底：scrollTop = scrollHeight = 5 × 40
    expect(consoleScrollTop(w)).toBe(5 * CONSOLE_ROW_HEIGHT)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(false)

    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'out', ts: 1_700_000_000_500, content: 'live-new',
    }))
    await nextTick()
    expect(rowContents(w)).toEqual(['h-1', 'h-2', 'h-3', 'h-4', 'h-5', 'live-new'])
    expect(consoleScrollTop(w)).toBe(6 * CONSOLE_ROW_HEIGHT)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(false)
  })

  it('贴底阈值 24px：距底 24px 视为在底部并自动跟随；25px 视为上翻不抢滚动并显示入口与计数', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available(historyPage(5)))
    const w = mountPanel('stg_x')
    await settle()
    await nextTick()

    // 5 行 → scrollHeight 200、clientHeight 100。滚到 scrollTop=76 → 距底 200-76-100=24（仍在底部）
    await userScrollLogTo(w, 76)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(false)

    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'out', ts: 1_700_000_000_600, content: 'at-24',
    }))
    await nextTick()
    expect(rowContents(w).slice(-1)).toEqual(['at-24'])
    expect(consoleScrollTop(w)).toBe(6 * CONSOLE_ROW_HEIGHT)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(false)

    // 6 行 → scrollHeight 240。滚到 scrollTop=115 → 距底 240-115-100=25（上翻）
    await userScrollLogTo(w, 115)
    const back = w.find('[data-test="strategy-console-back-to-bottom"]')
    expect(back.exists()).toBe(true)
    expect(back.text()).toBe('回到底部')

    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'out', ts: 1_700_000_000_700, content: 'at-25',
    }))
    await nextTick()
    // 距底 25px 上翻：不抢滚动，累计新输出提示；行仍按到达顺序追加到底部
    expect(consoleScrollTop(w)).toBe(115)
    expect(rowContents(w).slice(-2)).toEqual(['at-24', 'at-25'])
    const backAfter = w.find('[data-test="strategy-console-back-to-bottom"]')
    expect(backAfter.exists()).toBe(true)
    expect(backAfter.text()).toContain('1 条新输出')
  })

  it('用户上翻：他方实时输出不抢滚动、追加到底部并累计提示；点击回到底部后滚到底、隐藏入口、清零并恢复跟随', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available(historyPage(5)))
    const w = mountPanel('stg_x')
    await settle()
    await nextTick()

    // 上翻到顶部：距底 200-0-100=100 > 24
    await userScrollLogTo(w, 0)
    const back = w.find('[data-test="strategy-console-back-to-bottom"]')
    expect(back.exists()).toBe(true)
    expect(back.text()).toBe('回到底部')

    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'out', ts: 1_700_000_000_800, content: 'other-1',
    }))
    await nextTick()
    expect(consoleScrollTop(w)).toBe(0)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').text()).toContain('1 条新输出')

    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'out', ts: 1_700_000_000_900, content: 'other-2',
    }))
    await nextTick()
    expect(consoleScrollTop(w)).toBe(0)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').text()).toContain('2 条新输出')
    expect(rowContents(w).slice(-2)).toEqual(['other-1', 'other-2'])

    // 点击回到底部：滚到底、隐藏入口、清零提示并恢复跟随
    await w.find('[data-test="strategy-console-back-to-bottom"]').trigger('click')
    await nextTick()
    expect(consoleScrollTop(w)).toBe(7 * CONSOLE_ROW_HEIGHT)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(false)

    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'out', ts: 1_700_000_001_000, content: 'other-3',
    }))
    await nextTick()
    expect(consoleScrollTop(w)).toBe(8 * CONSOLE_ROW_HEIGHT)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(false)

    // 计数已清零：再次上翻显示无计数文案，新输出从 1 重新计数
    await userScrollLogTo(w, 0)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').text()).toBe('回到底部')
    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'out', ts: 1_700_000_001_100, content: 'other-4',
    }))
    await nextTick()
    expect(consoleScrollTop(w)).toBe(0)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').text()).toContain('1 条新输出')
  })

  it('手动滚回底部（scroll 事件距底 ≤24）：隐藏入口、清零提示并恢复跟随', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available(historyPage(4)))
    const w = mountPanel('stg_x')
    await settle()
    await nextTick()

    // 4 行 → scrollHeight 160；上翻到 0（距底 160-0-100=60 > 24）
    await userScrollLogTo(w, 0)
    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'out', ts: 1_700_000_000_810, content: 'pending-1',
    }))
    await nextTick()
    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'out', ts: 1_700_000_000_820, content: 'pending-2',
    }))
    await nextTick()
    expect(consoleScrollTop(w)).toBe(0)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').text()).toContain('2 条新输出')

    // 6 行 → scrollHeight 240；用户手动滚到距底 0（240-140-100=0）
    await userScrollLogTo(w, 140)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(false)

    // 恢复跟随：后续实时输出自动滚到底
    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'out', ts: 1_700_000_000_830, content: 'after-return',
    }))
    await nextTick()
    expect(consoleScrollTop(w)).toBe(7 * CONSOLE_ROW_HEIGHT)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(false)

    // 再次上翻：提示计数已清零
    await userScrollLogTo(w, 0)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').text()).toBe('回到底部')
  })

  it('边界去重掉的实时输出不算新输出：不累计提示、不触发自动滚动；被去重的实时不显示', async () => {
    const T = 1_700_000_000_000
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([
      item({ id: 14, strategy_id: 'stg_x', direction: 'out', ts: T - 3_000, content: 'other-14' }),
      item({ id: 13, strategy_id: 'stg_x', direction: 'out', ts: T - 2_000, content: 'other-13' }),
      item({ id: 12, strategy_id: 'stg_x', direction: 'out', ts: T - 1_000, content: 'other-12' }),
      item({ id: 11, strategy_id: 'stg_x', direction: 'out', ts: T, content: 'same' }),
    ]))
    const w = mountPanel('stg_x')
    await settle()
    await nextTick()
    // 正序：id 11 在最上，id 14 在最下
    expect(rowContents(w)).toEqual(['same', 'other-12', 'other-13', 'other-14'])

    await userScrollLogTo(w, 0)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(true)

    // 与历史 id=11 同方向同内容且在时间窗内 → 被去重：不显示、不计数、不滚动
    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'out', ts: T + 80, content: 'same',
    }))
    await nextTick()
    expect(rowContents(w)).toEqual(['same', 'other-12', 'other-13', 'other-14'])
    expect(consoleScrollTop(w)).toBe(0)
    const back = w.find('[data-test="strategy-console-back-to-bottom"]')
    expect(back.exists()).toBe(true)
    expect(back.text()).toBe('回到底部')
    expect(back.text()).not.toContain('新输出')

    // 未被去重的新实时输出才累计提示
    dispatch('strategy_output', live({
      strategy_id: 'stg_x', direction: 'out', ts: T + 500, content: 'fresh',
    }))
    await nextTick()
    expect(rowContents(w)).toEqual(['same', 'other-12', 'other-13', 'other-14', 'fresh'])
    expect(consoleScrollTop(w)).toBe(0)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').text()).toContain('1 条新输出')
  })
})
