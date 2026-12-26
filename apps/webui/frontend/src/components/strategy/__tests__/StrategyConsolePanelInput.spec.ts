// 策略控制台输入区（#1013，契约 rest §2.14「控制台输入」/ §4；契约 webui-ws §2.3）：
// 覆盖权限与可用性（仅 admin；仅 state=Running && enabled=true 可用；其余状态禁用并显示
// 可见中文原因 + aria-describedby）、原样发送（多行不拆分 / 不 trim / 仅一次调用）、
// 不乐观追加行、等待回显与 WS strategy_output(direction="in") 回显匹配（含回显先于 HTTP 200
// 的竞态）、HTTP 失败保留输入、10s 超时提示（不自动重发）、切换策略 / 卸载清理与竞态防护、
// Ctrl/Cmd+Enter 与普通 Enter、行方向 class 与可访问性。
// #1173：发送输入与自身回显强制回底、他方回显不抢滚动、正序行展示。
import { describe, it, expect, vi, beforeEach, afterEach, beforeAll, afterAll } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { nextTick, type Ref } from 'vue'
import { createPinia, setActivePinia } from 'pinia'
import { ApiError, ApiTimeoutError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import { resetStrategyConsoleLiveForTest } from '@/composables/strategyConsoleLive'
import { useAuthStore } from '@/stores/auth'
import type { WsConnectionState } from '@/composables/wsClient'
import type { StrategyConsoleIoItem, StrategyConsoleIoResponse, StrategyItem } from '@/types/api'
import type { StrategyOutputPayload } from '@/types/generated'
import StrategyConsolePanel from '../StrategyConsolePanel.vue'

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
  },
}))

await import('@/composables/wsHandlers')

type StrategyStateProp = Pick<StrategyItem, 'state' | 'enabled' | 'restart_pending'>

const RUNNING: StrategyStateProp = { state: 'Running', enabled: true, restart_pending: false }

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

function liveInput(content: string, overrides: Partial<StrategyOutputPayload> = {}): StrategyOutputPayload {
  return {
    strategy_id: 'stg_x',
    direction: 'in',
    ts: 1700000000200,
    content,
    ...overrides,
  }
}

function dispatch(type: string, payload: unknown): void {
  const handler = wsMocks.registered.get(type)
  if (!handler) throw new Error(`no handler registered for ${type}`)
  handler(payload as never)
}

function deferred<T>() {
  let resolve!: (value: T) => void
  let reject!: (reason?: unknown) => void
  const promise = new Promise<T>((res, rej) => {
    resolve = res
    reject = rej
  })
  return { promise, resolve, reject }
}

let wrappers: VueWrapper[] = []

function mountPanel(
  strategyId = 'stg_x',
  strategy: StrategyStateProp | null | undefined = RUNNING,
): VueWrapper {
  const props: { strategyId: string; strategy?: StrategyStateProp | null } = { strategyId }
  if (strategy !== undefined) props.strategy = strategy
  const wrapper = mount(StrategyConsolePanel, { props })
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

function inputEl(wrapper: VueWrapper) {
  return wrapper.find('[data-test="strategy-console-input"]')
}

function sendBtn(wrapper: VueWrapper) {
  return wrapper.find('[data-test="strategy-console-input-send"]')
}

async function typeInput(wrapper: VueWrapper, text: string): Promise<void> {
  await inputEl(wrapper).setValue(text)
}

async function submitForm(wrapper: VueWrapper): Promise<void> {
  await wrapper.find('[data-test="strategy-console-input-form"]').trigger('submit')
}

function useFakeTimers(): void {
  // 只伪造 setTimeout/clearTimeout：flushPromises 依赖 setImmediate，保持真实
  vi.useFakeTimers({ toFake: ['setTimeout', 'clearTimeout'] })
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
  vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([]))
  vi.mocked(strategiesApi.consoleInput).mockResolvedValue({ ok: true })
  setRole('admin')
})

afterEach(() => {
  vi.useRealTimers()
  for (const wrapper of wrappers.splice(0)) wrapper.unmount()
  resetStrategyConsoleLiveForTest()
})

describe('StrategyConsolePanel · 输入区权限与可用性（#1013）', () => {
  it('管理员 + Running+enabled=true：输入区可见可用，label 配对，空串不可发送', async () => {
    const w = mountPanel()
    await settle()

    const form = w.find('[data-test="strategy-console-input-form"]')
    expect(form.exists()).toBe(true)
    const label = w.find('[data-test="strategy-console-input-label"]')
    expect(label.text()).toBe('控制台输入')
    const textarea = inputEl(w)
    expect(textarea.element.tagName).toBe('TEXTAREA')
    expect(label.attributes('for')).toBe(textarea.attributes('id'))
    expect(textarea.attributes('id')).toBeTruthy()
    expect(textarea.attributes('disabled')).toBeUndefined()
    expect(textarea.attributes('aria-describedby')).toBeUndefined()
    expect(w.find('[data-test="strategy-console-input-disabled-reason"]').exists()).toBe(false)
    expect(sendBtn(w).text()).toBe('发送')
    // 空串不可发送
    expect(sendBtn(w).attributes('disabled')).toBeDefined()
    await submitForm(w)
    await settle()
    expect(strategiesApi.consoleInput).not.toHaveBeenCalled()

    await typeInput(w, 'hello')
    expect(sendBtn(w).attributes('disabled')).toBeUndefined()
  })

  it('非管理员：不渲染输入区（表单/textarea/发包按钮均不存在），不发 POST', async () => {
    setRole('user')
    const w = mountPanel()
    await settle()

    expect(w.find('[data-test="strategy-console-panel"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-console-input-form"]').exists()).toBe(false)
    expect(inputEl(w).exists()).toBe(false)
    expect(sendBtn(w).exists()).toBe(false)
    expect(strategiesApi.consoleInput).not.toHaveBeenCalled()
  })

  it('未传 strategy prop（既有挂载方式）：历史正常渲染，输入区禁用并显示状态缺失原因', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(
      available([item({ direction: 'out', content: 'hist' })]),
    )
    // 不传 strategy 属性（既有 #1010 / #1012 挂载方式）
    const w = mount(StrategyConsolePanel, { props: { strategyId: 'stg_x' } })
    wrappers.push(w)
    await settle()

    expect(w.find('[data-test="strategy-console-content"]').text()).toBe('hist')
    const reason = w.find('[data-test="strategy-console-input-disabled-reason"]')
    expect(reason.exists()).toBe(true)
    expect(reason.text()).toBe('未获取到策略状态，暂不可发送输入')
    expect(inputEl(w).attributes('disabled')).toBeDefined()
    expect(sendBtn(w).attributes('disabled')).toBeDefined()
  })

  it.each<[string, StrategyStateProp | null, string]>([
    ['策略状态缺失（null）', null, '未获取到策略状态，暂不可发送输入'],
    ['Stopped + enabled=false', { state: 'Stopped', enabled: false, restart_pending: false }, '策略当前已停止，无法发送输入'],
    ['Stopped + enabled=true', { state: 'Stopped', enabled: true, restart_pending: false }, '策略当前已退出，无法发送输入'],
    ['Crashed', { state: 'Crashed', enabled: true, restart_pending: false }, '策略当前已崩溃，无法发送输入'],
    ['Crashed + restart_pending', { state: 'Crashed', enabled: true, restart_pending: true }, '策略当前等待重启（重启中），无法发送输入'],
    ['Starting', { state: 'Starting', enabled: true, restart_pending: false }, '策略当前启动中（等待行情源），无法发送输入'],
    ['Stopping', { state: 'Stopping', enabled: true, restart_pending: false }, '策略当前停止中，无法发送输入'],
    ['Running + enabled=false', { state: 'Running', enabled: false, restart_pending: false }, '策略未启用（enabled=false），暂不可发送输入'],
  ])('%s：textarea 与发送按钮禁用，可见中文原因 role=status 且 aria-describedby 关联', async (_, strategy, expected) => {
    const w = mountPanel('stg_x', strategy)
    await settle()

    const textarea = inputEl(w)
    const reason = w.find('[data-test="strategy-console-input-disabled-reason"]')
    expect(textarea.attributes('disabled')).toBeDefined()
    expect(sendBtn(w).attributes('disabled')).toBeDefined()
    expect(reason.exists()).toBe(true)
    expect(reason.attributes('role')).toBe('status')
    expect(reason.text()).toBe(expected)
    expect(reason.attributes('id')).toBeTruthy()
    expect(textarea.attributes('aria-describedby')).toBe(reason.attributes('id'))
    // 可见原因是中文而非机器码 / 仅颜色
    expect(reason.text()).toMatch(/[\u4e00-\u9fff]/)
    expect(reason.text()).not.toBe(strategy?.state ?? '')
  })

  it('非 Running 时即使草稿非空，表单提交也不发 POST（disabled guard）', async () => {
    const w = mountPanel()
    await settle()
    await typeInput(w, 'draft-text')
    expect(sendBtn(w).attributes('disabled')).toBeUndefined()

    await w.setProps({ strategy: { state: 'Stopped', enabled: false, restart_pending: false } })
    await nextTick()
    expect(inputEl(w).attributes('disabled')).toBeDefined()
    expect(sendBtn(w).attributes('disabled')).toBeDefined()
    await submitForm(w)
    await settle()
    expect(strategiesApi.consoleInput).not.toHaveBeenCalled()
    // 草稿保留，不因禁用被清空
    expect((inputEl(w).element as HTMLTextAreaElement).value).toBe('draft-text')
  })
})

describe('StrategyConsolePanel · 发送与回显（#1013）', () => {
  it('多行内容原样发送一次（不 trim、不按换行拆分）；发送前不乐观追加行；成功后等待回显并禁用；输入回显后恰好一行且清等待', async () => {
    const w = mountPanel()
    await settle()
    const raw = '  line1\nline2  '
    const request = deferred<{ ok: true }>()
    vi.mocked(strategiesApi.consoleInput).mockReturnValueOnce(request.promise)

    await typeInput(w, raw)
    await submitForm(w)

    expect(strategiesApi.consoleInput).toHaveBeenCalledTimes(1)
    expect(strategiesApi.consoleInput).toHaveBeenCalledWith('stg_x', raw)
    // 不乐观追加行；HTTP 在途期间控件禁用，尚未显示等待回显
    expect(w.findAll('[data-test="strategy-console-item"]')).toHaveLength(0)
    expect(w.find('[data-test="strategy-console-input-waiting"]').exists()).toBe(false)
    expect(inputEl(w).attributes('disabled')).toBeDefined()
    expect(sendBtn(w).attributes('disabled')).toBeDefined()

    request.resolve({ ok: true })
    await settle()

    expect(strategiesApi.consoleInput).toHaveBeenCalledTimes(1)
    expect((inputEl(w).element as HTMLTextAreaElement).value).toBe('')
    const waiting = w.find('[data-test="strategy-console-input-waiting"]')
    expect(waiting.exists()).toBe(true)
    expect(waiting.attributes('role')).toBe('status')
    expect(waiting.text()).toContain('已发送，等待回显')
    expect(inputEl(w).attributes('disabled')).toBeDefined()
    expect(sendBtn(w).attributes('disabled')).toBeDefined()
    // 尚未收到回显：仍无新行
    expect(w.findAll('[data-test="strategy-console-item"]')).toHaveLength(0)

    dispatch('strategy_output', liveInput(raw, { ts: 1700000000300 }))
    await nextTick()

    const rows = w.findAll('[data-test="strategy-console-item"]')
    expect(rows).toHaveLength(1)
    expect(rows[0].attributes('data-direction')).toBe('in')
    expect(rows[0].attributes('data-live')).toBe('true')
    expect(rows[0].find('[data-test="strategy-console-direction"]').text()).toBe('输入')
    // textContent 校验首尾空白 / 换行原样保留（.text() 会 trim）
    expect(rows[0].find('[data-test="strategy-console-content"]').element.textContent).toBe(raw)
    expect(w.find('[data-test="strategy-console-input-waiting"]').exists()).toBe(false)
    expect(inputEl(w).attributes('disabled')).toBeUndefined()
    expect(sendBtn(w).attributes('disabled')).toBeDefined()
    // 回显行仍来自 WS，未因匹配额外追加
    expect(w.findAll('[data-test="strategy-console-item"]')).toHaveLength(1)
  })

  it('回显先于 HTTP 200 到达：不进入等待态、不遗留定时器；HTTP 200 后清空输入且行仅一条', async () => {
    useFakeTimers()
    const w = mountPanel()
    await settle()
    const request = deferred<{ ok: true }>()
    vi.mocked(strategiesApi.consoleInput).mockReturnValueOnce(request.promise)

    await typeInput(w, 'early-echo')
    await submitForm(w)
    dispatch('strategy_output', liveInput('early-echo'))
    await nextTick()
    // 回显先到：仍照常显示一行，但 HTTP 尚未返回（控件仍禁用）
    expect(w.findAll('[data-test="strategy-console-item"]')).toHaveLength(1)
    expect(inputEl(w).attributes('disabled')).toBeDefined()

    request.resolve({ ok: true })
    await settle()

    expect((inputEl(w).element as HTMLTextAreaElement).value).toBe('')
    expect(w.find('[data-test="strategy-console-input-waiting"]').exists()).toBe(false)
    expect(inputEl(w).attributes('disabled')).toBeUndefined()
    vi.advanceTimersByTime(10_000)
    await nextTick()
    expect(w.find('[data-test="strategy-console-input-echo-timeout"]').exists()).toBe(false)
    expect(w.findAll('[data-test="strategy-console-item"]')).toHaveLength(1)
    expect(strategiesApi.consoleInput).toHaveBeenCalledTimes(1)
  })

  it.each<[string, unknown, string]>([
    ['409 strategy_not_running', new ApiError(409, { error: 'strategy not running', code: 'strategy_not_running' }), '策略未在运行，无法发送输入'],
    ['400 input_too_long', new ApiError(400, { error: 'input too long', code: 'input_too_long' }), '输入内容超过单页上限（1 MiB），未发送'],
    ['超时 ApiTimeoutError', new ApiTimeoutError(10_000), '发送超时，输入是否送达未确认，请查看回显或历史确认'],
  ])('HTTP 失败（%s）：展示 role=alert 可读错误、保留输入、不自动重发', async (_, error, expected) => {
    vi.mocked(strategiesApi.consoleInput).mockRejectedValueOnce(error)
    const w = mountPanel()
    await settle()
    await typeInput(w, 'retry-me')
    await submitForm(w)
    await settle()

    const err = w.find('[data-test="strategy-console-input-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toBe(expected)
    expect(err.text()).not.toContain('strategy_not_running')
    expect(err.text()).not.toContain('input_too_long')
    // 保留输入、控件恢复可用、无等待态
    expect((inputEl(w).element as HTMLTextAreaElement).value).toBe('retry-me')
    expect(inputEl(w).attributes('disabled')).toBeUndefined()
    expect(w.find('[data-test="strategy-console-input-waiting"]').exists()).toBe(false)
    expect(strategiesApi.consoleInput).toHaveBeenCalledTimes(1)
  })

  it('10s 未收到回显：10s 内保持等待，到达后显示可见超时提示且不自动重发；迟到回显仍渲染却不再等待', async () => {
    useFakeTimers()
    const w = mountPanel()
    await settle()
    await typeInput(w, 'no-echo')
    await submitForm(w)
    await settle()
    expect(w.find('[data-test="strategy-console-input-waiting"]').exists()).toBe(true)

    vi.advanceTimersByTime(9_999)
    await nextTick()
    expect(w.find('[data-test="strategy-console-input-waiting"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-console-input-echo-timeout"]').exists()).toBe(false)

    vi.advanceTimersByTime(1)
    await nextTick()
    expect(w.find('[data-test="strategy-console-input-waiting"]').exists()).toBe(false)
    const timeout = w.find('[data-test="strategy-console-input-echo-timeout"]')
    expect(timeout.exists()).toBe(true)
    expect(timeout.attributes('role')).toBe('status')
    expect(timeout.text()).toBe('已发送，但未在 10 秒内收到回显，请稍后查看历史或重连后再试')
    expect(strategiesApi.consoleInput).toHaveBeenCalledTimes(1)
    expect(inputEl(w).attributes('disabled')).toBeUndefined()
    // 再等一个周期也不自动重发
    vi.advanceTimersByTime(10_000)
    await nextTick()
    expect(strategiesApi.consoleInput).toHaveBeenCalledTimes(1)

    // 迟到回显照常渲染，但不改变超时提示、不重复
    dispatch('strategy_output', liveInput('no-echo'))
    await nextTick()
    expect(w.findAll('[data-test="strategy-console-item"]')).toHaveLength(1)
    expect(strategiesApi.consoleInput).toHaveBeenCalledTimes(1)
  })

  it('切换策略：清空输入/等待与定时器，旧请求晚到响应被丢弃（不清空新草稿）', async () => {
    useFakeTimers()
    const w = mountPanel('stg_a')
    await settle()
    const oldRequest = deferred<{ ok: true }>()
    vi.mocked(strategiesApi.consoleInput).mockReturnValueOnce(oldRequest.promise)
    await typeInput(w, 'old-draft')
    await submitForm(w)

    await w.setProps({ strategyId: 'stg_b', strategy: RUNNING })
    await settle()
    expect((inputEl(w).element as HTMLTextAreaElement).value).toBe('')
    expect(w.find('[data-test="strategy-console-input-waiting"]').exists()).toBe(false)

    // 切换后在新策略输入草稿；旧策略晚到的 HTTP 200 不得清空它
    await typeInput(w, 'new-draft')
    oldRequest.resolve({ ok: true })
    await settle()
    expect((inputEl(w).element as HTMLTextAreaElement).value).toBe('new-draft')
    expect(w.find('[data-test="strategy-console-input-waiting"]').exists()).toBe(false)
    vi.advanceTimersByTime(10_000)
    await nextTick()
    expect(w.find('[data-test="strategy-console-input-echo-timeout"]').exists()).toBe(false)

    // 旧策略的等待定时器已清除：在新策略上发送并等待，切换后不再触发超时
    await submitForm(w)
    await settle()
    expect(w.find('[data-test="strategy-console-input-waiting"]').exists()).toBe(true)
    await w.setProps({ strategyId: 'stg_c', strategy: RUNNING })
    await settle()
    expect(w.find('[data-test="strategy-console-input-waiting"]').exists()).toBe(false)
    vi.advanceTimersByTime(10_000)
    await nextTick()
    expect(w.find('[data-test="strategy-console-input-echo-timeout"]').exists()).toBe(false)
  })

  it('卸载：清理回显定时器与输入状态', async () => {
    useFakeTimers()
    const w = mountPanel()
    await settle()
    await typeInput(w, 'bye')
    await submitForm(w)
    await settle()
    expect(w.find('[data-test="strategy-console-input-waiting"]').exists()).toBe(true)
    expect(vi.getTimerCount()).toBe(1)

    unmountPanel(w)
    await nextTick()
    expect(vi.getTimerCount()).toBe(0)
    vi.advanceTimersByTime(10_000)
    await nextTick()
  })

  it('策略状态变为非 Running：输入禁用并显示原因；已有等待继续等到超时提示，不崩', async () => {
    useFakeTimers()
    const w = mountPanel()
    await settle()
    await typeInput(w, 'running-then-stop')
    await submitForm(w)
    await settle()
    expect(w.find('[data-test="strategy-console-input-waiting"]').exists()).toBe(true)

    await w.setProps({
      strategy: { state: 'Stopped', enabled: false, restart_pending: false },
    })
    await nextTick()
    const reason = w.find('[data-test="strategy-console-input-disabled-reason"]')
    expect(reason.exists()).toBe(true)
    expect(reason.text()).toBe('策略当前已停止，无法发送输入')
    expect(inputEl(w).attributes('disabled')).toBeDefined()
    expect(w.find('[data-test="strategy-console-input-waiting"]').exists()).toBe(true)

    vi.advanceTimersByTime(10_000)
    await nextTick()
    expect(w.find('[data-test="strategy-console-input-echo-timeout"]').exists()).toBe(true)
    expect(inputEl(w).attributes('disabled')).toBeDefined()
  })

  it('发送输入与自身回显强制回底并恢复跟随（此前已上翻）；他方 direction=in 消息不匹配待回显时不抢滚动', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(
      available([
        item({ id: 5, strategy_id: 'stg_x', content: 'h-5' }),
        item({ id: 4, strategy_id: 'stg_x', content: 'h-4' }),
        item({ id: 3, strategy_id: 'stg_x', content: 'h-3' }),
        item({ id: 2, strategy_id: 'stg_x', content: 'h-2' }),
        item({ id: 1, strategy_id: 'stg_x', content: 'h-1' }),
      ]),
    )
    const w = mountPanel()
    await settle()
    await nextTick()
    // 首屏正序 + 强制回底
    expect(rowContents(w)).toEqual(['h-1', 'h-2', 'h-3', 'h-4', 'h-5'])
    expect(consoleScrollTop(w)).toBe(5 * CONSOLE_ROW_HEIGHT)

    // 用户上翻：出现「回到底部」入口
    await userScrollLogTo(w, 0)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(true)

    const request = deferred<{ ok: true }>()
    vi.mocked(strategiesApi.consoleInput).mockReturnValueOnce(request.promise)
    await typeInput(w, 'mine')
    await submitForm(w)
    await nextTick()
    // 发送输入即强制回底、恢复跟随并隐藏入口
    expect(consoleScrollTop(w)).toBe(5 * CONSOLE_ROW_HEIGHT)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(false)

    // 等待回显期间再次上翻
    await userScrollLogTo(w, 0)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(true)

    // 他方 direction=in（内容不匹配待回显）：不强制回底，按新输出计数并追加到底部
    dispatch('strategy_output', liveInput('other', { ts: 1700000000300 }))
    await nextTick()
    expect(consoleScrollTop(w)).toBe(0)
    expect(rowContents(w)).toEqual(['h-1', 'h-2', 'h-3', 'h-4', 'h-5', 'other'])
    const back = w.find('[data-test="strategy-console-back-to-bottom"]')
    expect(back.exists()).toBe(true)
    expect(back.text()).toContain('1 条新输出')

    // 自身回显（匹配待回显内容）到达：即使已上翻也强制回底并恢复跟随、清提示
    dispatch('strategy_output', liveInput('mine', { ts: 1700000000400 }))
    await nextTick()
    expect(consoleScrollTop(w)).toBe(7 * CONSOLE_ROW_HEIGHT)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(false)
    expect(rowContents(w)).toEqual(['h-1', 'h-2', 'h-3', 'h-4', 'h-5', 'other', 'mine'])

    // 回显已先于 HTTP 200 到达：HTTP 200 后清空输入、不进入等待态
    request.resolve({ ok: true })
    await settle()
    expect(w.find('[data-test="strategy-console-input-waiting"]').exists()).toBe(false)
    expect((inputEl(w).element as HTMLTextAreaElement).value).toBe('')
  })
})

describe('StrategyConsolePanel · 键盘与可访问性（#1013）', () => {
  it('普通 Enter 不提交且不 preventDefault；Ctrl+Enter / Cmd+Enter 提交并 preventDefault', async () => {
    const w = mountPanel()
    await settle()
    await typeInput(w, 'line1\nline2')
    const textarea = inputEl(w).element as HTMLTextAreaElement

    const plainEnter = new KeyboardEvent('keydown', {
      key: 'Enter', bubbles: true, cancelable: true,
    })
    textarea.dispatchEvent(plainEnter)
    await settle()
    expect(plainEnter.defaultPrevented).toBe(false)
    expect(strategiesApi.consoleInput).not.toHaveBeenCalled()

    const ctrlEnter = new KeyboardEvent('keydown', {
      key: 'Enter', ctrlKey: true, bubbles: true, cancelable: true,
    })
    textarea.dispatchEvent(ctrlEnter)
    await settle()
    expect(ctrlEnter.defaultPrevented).toBe(true)
    expect(strategiesApi.consoleInput).toHaveBeenCalledTimes(1)
    expect(strategiesApi.consoleInput).toHaveBeenCalledWith('stg_x', 'line1\nline2')
    // 成功后进入等待回显：回显到达后恢复可用
    dispatch('strategy_output', liveInput('line1\nline2'))
    await nextTick()
    await typeInput(w, 'second')

    const metaEnter = new KeyboardEvent('keydown', {
      key: 'Enter', metaKey: true, bubbles: true, cancelable: true,
    })
    textarea.dispatchEvent(metaEnter)
    await settle()
    expect(metaEnter.defaultPrevented).toBe(true)
    expect(strategiesApi.consoleInput).toHaveBeenCalledTimes(2)
    expect(strategiesApi.consoleInput).toHaveBeenLastCalledWith('stg_x', 'second')
  })

  it('行呈现与可访问性：方向文本标签 / > 提示符（aria-hidden）/ 方向 class / role=log / aria-live / aria-label / tabindex；Tab 顺序 log → textarea → 发送按钮', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(
      available([
        item({ id: 2, direction: 'out', content: 'out-line' }),
        item({ id: 1, direction: 'in', content: 'in-line' }),
      ]),
    )
    const w = mountPanel()
    await settle()

    const log = w.find('[data-test="strategy-console-log"]')
    expect(log.attributes('role')).toBe('log')
    expect(log.attributes('aria-live')).toBe('polite')
    expect(log.attributes('aria-label')).toBe('策略控制台 · stg_x')
    expect(log.attributes('tabindex')).toBe('0')

    const rows = w.findAll('[data-test="strategy-console-item"]')
    // 服务端倒序 [id2(out), id1(in)] → 正序展示 [id1(in), id2(out)]
    expect(rows.map(r => r.attributes('data-direction'))).toEqual(['in', 'out'])
    expect(rows[0].classes()).toContain('strategy-console__item--in')
    expect(rows[1].classes()).toContain('strategy-console__item--out')
    expect(rows.map(r => r.find('[data-test="strategy-console-direction"]').text()))
      .toEqual(['输入', '输出'])
    const prompts = w.findAll('.strategy-console__prompt')
    expect(prompts).toHaveLength(2)
    for (const prompt of prompts) {
      expect(prompt.text()).toBe('>')
      expect(prompt.attributes('aria-hidden')).toBe('true')
    }

    const textarea = inputEl(w).element
    const button = sendBtn(w).element
    expect(textarea.getAttribute('disabled')).toBeNull()
    expect(button.hasAttribute('disabled')).toBe(true) // 空输入禁用，但仍在 Tab 顺序内
    expect(log.element.compareDocumentPosition(textarea) & Node.DOCUMENT_POSITION_FOLLOWING)
      .toBeTruthy()
    expect(textarea.compareDocumentPosition(button) & Node.DOCUMENT_POSITION_FOLLOWING)
      .toBeTruthy()
  })
})
