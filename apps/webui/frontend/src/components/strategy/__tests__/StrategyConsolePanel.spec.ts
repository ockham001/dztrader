// 策略控制台只读历史面板（#1010，契约 rest §2.14「控制台历史」/ §4）：
// 覆盖加载 / 成功列表 / 空态 / 降级态各 reason / 请求失败+重试 / 游标分页（before_id、追加、末页隐藏）/
// 分页失败保留数据可重试 / 切换策略重置与旧请求不覆盖 / 可访问性 / 非管理员不发请求。
// #1173：正序展示（历史倒序→正序）、加载更多置顶与视口锚定、首屏/切换/重试强制回底。
import { describe, it, expect, vi, beforeEach, beforeAll, afterAll } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import { createPinia, setActivePinia } from 'pinia'
import { ApiError } from '@/api/client'
import { strategiesApi } from '@/api/strategies'
import { formatDateTime } from '@/composables/format'
import { useAuthStore } from '@/stores/auth'
import StrategyConsolePanel from '../StrategyConsolePanel.vue'
import type {
  StrategyConsoleIoDegradedReason,
  StrategyConsoleIoItem,
  StrategyConsoleIoResponse,
} from '@/types/api'

vi.mock('@/api/strategies', () => ({
  strategiesApi: {
    consoleIo: vi.fn(),
    consoleInput: vi.fn(),
  },
}))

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
    strategy_id: 'stg_demo',
    direction: 'out',
    ts: 1700000000123,
    content: 'hello',
    ...overrides,
  }
}

function available(
  items: StrategyConsoleIoItem[],
  nextCursor: string | null = null,
): StrategyConsoleIoResponse {
  return { available: true, items, next_cursor: nextCursor }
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

function mountPanel(strategyId = 'stg_demo'): VueWrapper {
  return mount(StrategyConsolePanel, { props: { strategyId } })
}

// ---- 滚动几何测试接缝 S2（#1173）：jsdom 无布局，用 Object.defineProperty 模拟日志滚动区 ----
// 日志元素只在 phase=ready 后才渲染；原型 getter 仅对 data-test="strategy-console-log" 生效，
// 因此首屏强制回底（DOM 更新后 scrollTop = scrollHeight）也能被观测，其余元素沿用 jsdom 原实现。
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
  setRole('admin')
})

describe('StrategyConsolePanel · 状态与列表（#1010）', () => {
  it('加载中展示可见文案；响应到达后切换为列表（首屏省略 limit，沿用服务端默认 200）', async () => {
    const pending = deferred<StrategyConsoleIoResponse>()
    vi.mocked(strategiesApi.consoleIo).mockReturnValueOnce(pending.promise)
    const w = mountPanel()

    expect(strategiesApi.consoleIo).toHaveBeenCalledWith('stg_demo')
    const loading = w.find('[data-test="strategy-console-loading"]')
    expect(loading.exists()).toBe(true)
    expect(loading.attributes('role')).toBe('status')
    expect(loading.text()).toBe('正在加载控制台历史…')
    expect(w.find('[data-test="strategy-console-load-more"]').exists()).toBe(false)

    pending.resolve(available([item()]))
    await flushPromises()

    expect(w.find('[data-test="strategy-console-loading"]').exists()).toBe(false)
    expect(w.findAll('[data-test="strategy-console-item"]')).toHaveLength(1)
    w.unmount()
  })

  it('成功列表：输入/输出文本标签、时间格式化、完整原文 <pre>、截断提示与 role=log 可访问性', async () => {
    const rawContent = 'line1\n  line2\n\t<b>raw</b> & "quoted"'
    vi.mocked(strategiesApi.consoleIo).mockResolvedValueOnce(available([
      item({ id: 2, direction: 'out', ts: 1700000000123, content: rawContent }),
      item({ id: 1, direction: 'in', ts: 1700000000456, content: 'buy rb2701' }),
    ]))
    const w = mountPanel()
    await flushPromises()
    await nextTick()

    const rows = w.findAll('[data-test="strategy-console-item"]')
    expect(rows).toHaveLength(2)
    // 服务端按 id 倒序返回 [id2, id1] → 前端反转为时间正序（最旧在上、最新在下）
    expect(rows.map(r => r.attributes('data-item-id'))).toEqual(['1', '2'])
    expect(rows.map(r => r.attributes('data-direction'))).toEqual(['in', 'out'])
    expect(rows.map(r => r.find('[data-test="strategy-console-direction"]').text()))
      .toEqual(['输入', '输出'])

    const timeText = rows[0].find('[data-test="strategy-console-time"]').text()
    expect(timeText).toBe(formatDateTime(1700000000456))
    expect(timeText).toMatch(/\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}/)
    expect(rows[1].find('[data-test="strategy-console-time"]').text())
      .toBe(formatDateTime(1700000000123))

    expect(rows[0].find('[data-test="strategy-console-content"]').text()).toBe('buy rb2701')
    const pre = rows[1].find('[data-test="strategy-console-content"]')
    expect(pre.element.tagName).toBe('PRE')
    expect(pre.text()).toBe(rawContent)
    // 完整原文按文本渲染：不把内容当 HTML 解析
    expect(rows[1].find('b').exists()).toBe(false)

    const note = w.find('[data-test="strategy-console-truncated-note"]')
    expect(note.exists()).toBe(true)
    expect(note.text()).toBe('单条输出可能已在策略 SDK 写侧按单页上限截断')

    const log = w.find('[data-test="strategy-console-log"]')
    expect(log.exists()).toBe(true)
    expect(log.attributes('role')).toBe('log')
    expect(log.attributes('aria-live')).toBe('polite')
    expect(log.attributes('aria-label')).toBe('策略控制台 · stg_demo')
    expect(log.attributes('tabindex')).toBe('0')
    // next_cursor=null 时不显示加载更多
    expect(w.find('[data-test="strategy-console-load-more"]').exists()).toBe(false)
    // 打开/加载最新一页后强制滚到底部并恢复跟随（无「回到底部」入口）
    expect(consoleScrollTop(w)).toBe(2 * CONSOLE_ROW_HEIGHT)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(false)
    w.unmount()
  })

  it('空态：available true 且 items 为空展示明确空态文案，不显示加载更多与数据行', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValueOnce(available([]))
    const w = mountPanel()
    await flushPromises()

    expect(w.find('[data-test="strategy-console-empty"]').text()).toBe('暂无控制台历史记录')
    expect(w.findAll('[data-test="strategy-console-item"]')).toHaveLength(0)
    expect(w.find('[data-test="strategy-console-log"]').exists()).toBe(true)
    expect(w.find('[data-test="strategy-console-load-more"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-console-degraded"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(false)
    w.unmount()
  })

  it.each<[StrategyConsoleIoDegradedReason, string]>([
    ['not_found', '策略库不存在或尚未建立'],
    ['schema_mismatch', '策略库版本不匹配'],
    ['open_failed', '策略库打开失败'],
    ['busy', '策略库繁忙，请稍后重试'],
    ['query_failed', '策略历史查询失败'],
  ])('降级态：available=false reason=%s 映射为中文「%s」，不以空态冒充无历史', async (reason, expected) => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValueOnce({ available: false, reason })
    const w = mountPanel()
    await flushPromises()

    const degraded = w.find('[data-test="strategy-console-degraded"]')
    expect(degraded.exists()).toBe(true)
    expect(degraded.text()).toContain(expected)
    expect(degraded.text()).not.toContain(reason)
    expect(w.find('[data-test="strategy-console-empty"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-console-log"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-console-load-more"]').exists()).toBe(false)
    w.unmount()
  })

  it('请求失败：展示可见错误（role=alert）+ 重试按钮；重试成功后恢复列表', async () => {
    vi.mocked(strategiesApi.consoleIo)
      .mockRejectedValueOnce(new ApiError(404, { error: 'strategy not found', code: 'strategy_not_found' }))
      .mockResolvedValueOnce(available([item()]))
    const w = mountPanel()
    await flushPromises()

    const error = w.find('[data-test="strategy-console-error"]')
    expect(error.exists()).toBe(true)
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toContain('策略不存在或已被移除')
    const retry = w.find('[data-test="strategy-console-retry-btn"]')
    expect(retry.exists()).toBe(true)
    expect(retry.text()).toBe('重试')

    await retry.trigger('click')
    await flushPromises()
    await nextTick()

    expect(strategiesApi.consoleIo).toHaveBeenCalledTimes(2)
    expect(strategiesApi.consoleIo).toHaveBeenLastCalledWith('stg_demo')
    expect(w.find('[data-test="strategy-console-error"]').exists()).toBe(false)
    expect(w.findAll('[data-test="strategy-console-item"]')).toHaveLength(1)
    // 首屏重试成功进入 ready 后同样强制回底并恢复跟随
    expect(consoleScrollTop(w)).toBe(CONSOLE_ROW_HEIGHT)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(false)
    w.unmount()
  })

  it('非管理员防御性保护：不发起历史请求、不展示历史区域', async () => {
    setRole('user')
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([item()]))
    const w = mountPanel()
    await flushPromises()

    expect(strategiesApi.consoleIo).not.toHaveBeenCalled()
    expect(w.find('[data-test="strategy-console-panel"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-console-log"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-console-loading"]').exists()).toBe(false)
    expect(w.findAll('[data-test="strategy-console-item"]')).toHaveLength(0)
    w.unmount()
  })
})

describe('StrategyConsolePanel · 游标分页（#1010，契约 rest §2.14）', () => {
  it('加载更多：按钮位于日志滚动区顶部，before_id 传 next_cursor，加载中禁用/文案，更早一页插到顶部（正序最旧→最新），连续多页，末页隐藏按钮', async () => {
    const page2 = deferred<StrategyConsoleIoResponse>()
    vi.mocked(strategiesApi.consoleIo)
      .mockResolvedValueOnce(available([item({ id: 5 }), item({ id: 4 })], '4'))
      .mockReturnValueOnce(page2.promise)
      .mockResolvedValueOnce(available([item({ id: 1 })], null))
    const w = mountPanel()
    await flushPromises()
    await nextTick()

    const firstButton = w.find('[data-test="strategy-console-load-more"]')
    expect(firstButton.exists()).toBe(true)
    expect(firstButton.text()).toBe('加载更多')
    // DOM 上位于日志滚动区顶部、所有日志行之前
    const log = w.find('[data-test="strategy-console-log"]')
    expect(log.element.contains(firstButton.element)).toBe(true)
    const firstRow = w.find('[data-test="strategy-console-item"]').element
    expect(
      firstButton.element.compareDocumentPosition(firstRow) & Node.DOCUMENT_POSITION_FOLLOWING,
    ).toBeTruthy()
    // 服务端返回 [id5, id4] → 正序展示 [4, 5]；首屏已强制回底
    expect(w.findAll('[data-test="strategy-console-item"]').map(r => r.attributes('data-item-id')))
      .toEqual(['4', '5'])
    expect(consoleScrollTop(w)).toBe(2 * CONSOLE_ROW_HEIGHT)

    await firstButton.trigger('click')
    expect(strategiesApi.consoleIo).toHaveBeenNthCalledWith(2, 'stg_demo', { beforeId: '4' })
    const loadingButton = w.find('[data-test="strategy-console-load-more"]')
    expect(loadingButton.attributes('disabled')).toBeDefined()
    expect(loadingButton.text()).toBe('加载中…')

    page2.resolve(available([item({ id: 3 }), item({ id: 2 })], '2'))
    await flushPromises()
    await nextTick()
    // 更早一页插到日志顶部：整体仍最旧→最新 [2, 3, 4, 5]
    expect(w.findAll('[data-test="strategy-console-item"]').map(r => r.attributes('data-item-id')))
      .toEqual(['2', '3', '4', '5'])
    // 在底部加载更早一页：锚定后 scrollTop = 旧 scrollTop + ΔscrollHeight = 新 scrollHeight
    expect(consoleScrollTop(w)).toBe(4 * CONSOLE_ROW_HEIGHT)

    await w.find('[data-test="strategy-console-load-more"]').trigger('click')
    await flushPromises()
    await nextTick()
    expect(strategiesApi.consoleIo).toHaveBeenNthCalledWith(3, 'stg_demo', { beforeId: '2' })
    expect(w.findAll('[data-test="strategy-console-item"]').map(r => r.attributes('data-item-id')))
      .toEqual(['1', '2', '3', '4', '5'])
    expect(w.find('[data-test="strategy-console-load-more"]').exists()).toBe(false)
    w.unmount()
  })

  it('加载更多失败：保留已有数据并显示可重试错误；重试成功后追加下一页', async () => {
    vi.mocked(strategiesApi.consoleIo)
      .mockResolvedValueOnce(available([item({ id: 2 })], '2'))
      .mockRejectedValueOnce(new ApiError(500, { error: '' }))
      .mockResolvedValueOnce(available([item({ id: 1 })], null))
    const w = mountPanel()
    await flushPromises()

    await w.find('[data-test="strategy-console-load-more"]').trigger('click')
    await flushPromises()
    await nextTick()
    expect(w.findAll('[data-test="strategy-console-item"]')).toHaveLength(1)
    // 分页错误与重试按钮移到日志滚动区顶部、与加载更多按钮相邻且位于所有日志行之前
    const log = w.find('[data-test="strategy-console-log"]')
    const err = w.find('[data-test="strategy-console-load-more-error"]')
    expect(err.exists()).toBe(true)
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toContain('请求失败（HTTP 500）')
    const loadMore = w.find('[data-test="strategy-console-load-more"]')
    const retry = w.find('[data-test="strategy-console-load-more-retry"]')
    expect(log.element.contains(err.element)).toBe(true)
    expect(log.element.contains(retry.element)).toBe(true)
    expect(log.element.contains(loadMore.element)).toBe(true)
    // 不绑定具体父子容器：错误/重试与加载更多按钮都在 log 内且 DOM 顺序位于首条日志行之前
    const firstRow = w.find('[data-test="strategy-console-item"]').element
    for (const node of [err.element, retry.element, loadMore.element]) {
      expect(
        node.compareDocumentPosition(firstRow) & Node.DOCUMENT_POSITION_FOLLOWING,
      ).toBeTruthy()
    }
    expect(w.find('[data-test="strategy-console-retry-btn"]').exists()).toBe(false)

    await retry.trigger('click')
    await flushPromises()
    await nextTick()
    expect(strategiesApi.consoleIo).toHaveBeenCalledTimes(3)
    expect(strategiesApi.consoleIo).toHaveBeenLastCalledWith('stg_demo', { beforeId: '2' })
    expect(w.findAll('[data-test="strategy-console-item"]').map(r => r.attributes('data-item-id')))
      .toEqual(['1', '2'])
    expect(w.find('[data-test="strategy-console-load-more-error"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-console-load-more"]').exists()).toBe(false)
    w.unmount()
  })

  it('加载更多返回降级：保留已有数据并展示中文降级原因，可重试', async () => {
    vi.mocked(strategiesApi.consoleIo)
      .mockResolvedValueOnce(available([item({ id: 2 })], '2'))
      .mockResolvedValueOnce({ available: false, reason: 'busy' })
    const w = mountPanel()
    await flushPromises()

    await w.find('[data-test="strategy-console-load-more"]').trigger('click')
    await flushPromises()

    expect(w.findAll('[data-test="strategy-console-item"]')).toHaveLength(1)
    const err = w.find('[data-test="strategy-console-load-more-error"]')
    expect(err.exists()).toBe(true)
    expect(err.text()).toContain('策略库繁忙，请稍后重试')
    expect(w.find('[data-test="strategy-console-degraded"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-console-load-more"]').exists()).toBe(true)
    w.unmount()
  })

  it('加载更早一页保持视口锚点：上翻阅读时插入顶部后 scrollTop = 旧 scrollTop + ΔscrollHeight，且不被强制拉到底部', async () => {
    vi.mocked(strategiesApi.consoleIo)
      .mockResolvedValueOnce(available([
        item({ id: 8, content: 'line-8' }),
        item({ id: 7, content: 'line-7' }),
        item({ id: 6, content: 'line-6' }),
        item({ id: 5, content: 'line-5' }),
        item({ id: 4, content: 'line-4' }),
      ], '4'))
      .mockResolvedValueOnce(available([
        item({ id: 3, content: 'line-3' }),
        item({ id: 2, content: 'line-2' }),
      ], '2'))
    const w = mountPanel()
    await flushPromises()
    await nextTick()

    // 首屏强制回底：5 行 × 40 = 200
    expect(consoleScrollTop(w)).toBe(5 * CONSOLE_ROW_HEIGHT)
    // 用户上翻到 scrollTop=50（距底 200 - 50 - 100 = 50 > 24）：出现「回到底部」入口
    await userScrollLogTo(w, 50)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(true)

    await w.find('[data-test="strategy-console-load-more"]').trigger('click')
    await flushPromises()
    await nextTick()

    // 更早一页插入顶部：7 行正序 [2..8]
    expect(w.findAll('[data-test="strategy-console-item"]').map(r => r.attributes('data-item-id')))
      .toEqual(['2', '3', '4', '5', '6', '7', '8'])
    // 锚定公式：旧 scrollTop 50 + (新 scrollHeight 280 - 旧 scrollHeight 200) = 130
    expect(consoleScrollTop(w)).toBe(50 + (7 * CONSOLE_ROW_HEIGHT - 5 * CONSOLE_ROW_HEIGHT))
    expect(consoleScrollTop(w)).toBe(130)
    // 新距离 = 280 - 130 - 100 = 50 > 24：仍未在底部，不被强制拉到底，入口保留
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(true)

    // 手动滚回底部（距底 ≤24）：入口隐藏并恢复跟随
    await userScrollLogTo(w, 7 * CONSOLE_ROW_HEIGHT)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(false)
    w.unmount()
  })
})

describe('StrategyConsolePanel · 切换策略与竞态防护（#1010）', () => {
  it('切换策略：重置旧列表与状态并请求新策略第一页', async () => {
    const newPage = deferred<StrategyConsoleIoResponse>()
    vi.mocked(strategiesApi.consoleIo)
      .mockResolvedValueOnce(available([item({ id: 1, strategy_id: 'stg_a', content: 'from-a' })]))
      .mockReturnValueOnce(newPage.promise)
    const w = mountPanel('stg_a')
    await flushPromises()
    expect(w.find('[data-test="strategy-console-content"]').text()).toBe('from-a')

    await w.setProps({ strategyId: 'stg_b' })
    expect(strategiesApi.consoleIo).toHaveBeenNthCalledWith(2, 'stg_b')
    // 切换后立即重置：旧列表消失、进入加载态
    expect(w.findAll('[data-test="strategy-console-item"]')).toHaveLength(0)
    expect(w.find('[data-test="strategy-console-loading"]').exists()).toBe(true)

    newPage.resolve(available([item({ id: 2, strategy_id: 'stg_b', content: 'from-b' })]))
    await flushPromises()
    expect(w.find('[data-test="strategy-console-content"]').text()).toBe('from-b')
    w.unmount()
  })

  it('竞态防护：切换策略后旧策略的晚到响应不得覆盖新策略状态', async () => {
    const oldResponse = deferred<StrategyConsoleIoResponse>()
    const newResponse = deferred<StrategyConsoleIoResponse>()
    vi.mocked(strategiesApi.consoleIo)
      .mockReturnValueOnce(oldResponse.promise)
      .mockReturnValueOnce(newResponse.promise)
    const w = mountPanel('stg_old')
    await w.setProps({ strategyId: 'stg_new' })

    newResponse.resolve(available([
      item({ id: 10, strategy_id: 'stg_new', content: 'new-data' }),
    ]))
    await flushPromises()
    expect(w.find('[data-test="strategy-console-content"]').text()).toBe('new-data')

    oldResponse.resolve(available([
      item({ id: 1, strategy_id: 'stg_old', content: 'old-data' }),
      item({ id: 2, strategy_id: 'stg_old', content: 'old-data-2' }),
    ]))
    await flushPromises()
    expect(w.findAll('[data-test="strategy-console-item"]')).toHaveLength(1)
    expect(w.find('[data-test="strategy-console-content"]').text()).toBe('new-data')
    w.unmount()
  })

  it('竞态防护：旧策略晚到失败响应不得把新策略列表打成错误态', async () => {
    const oldResponse = deferred<StrategyConsoleIoResponse>()
    vi.mocked(strategiesApi.consoleIo)
      .mockReturnValueOnce(oldResponse.promise)
      .mockResolvedValueOnce(available([
        item({ id: 11, strategy_id: 'stg_new', content: 'new-data' }),
      ]))
    const w = mountPanel('stg_old')
    await w.setProps({ strategyId: 'stg_new' })
    await flushPromises()

    oldResponse.reject(new ApiError(500, { error: 'old failed' }))
    await flushPromises()
    expect(w.find('[data-test="strategy-console-error"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-console-content"]').text()).toBe('new-data')
    w.unmount()
  })

  it('切换策略：新策略首屏加载后强制回底、恢复跟随并清回到底部入口（不继承旧策略上翻状态）', async () => {
    vi.mocked(strategiesApi.consoleIo)
      .mockResolvedValueOnce(available([
        item({ id: 5, strategy_id: 'stg_a', content: 'a-5' }),
        item({ id: 4, strategy_id: 'stg_a', content: 'a-4' }),
        item({ id: 3, strategy_id: 'stg_a', content: 'a-3' }),
        item({ id: 2, strategy_id: 'stg_a', content: 'a-2' }),
        item({ id: 1, strategy_id: 'stg_a', content: 'a-1' }),
      ]))
      .mockResolvedValueOnce(available([
        item({ id: 12, strategy_id: 'stg_b', content: 'b-2' }),
        item({ id: 11, strategy_id: 'stg_b', content: 'b-1' }),
      ]))
    const w = mountPanel('stg_a')
    await flushPromises()
    await nextTick()
    expect(consoleScrollTop(w)).toBe(5 * CONSOLE_ROW_HEIGHT)
    await userScrollLogTo(w, 0)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(true)

    await w.setProps({ strategyId: 'stg_b' })
    await flushPromises()
    await nextTick()

    expect(w.findAll('[data-test="strategy-console-item"]').map(r => r.attributes('data-item-id')))
      .toEqual(['11', '12'])
    expect(consoleScrollTop(w)).toBe(2 * CONSOLE_ROW_HEIGHT)
    expect(w.find('[data-test="strategy-console-back-to-bottom"]').exists()).toBe(false)
    w.unmount()
  })
})
