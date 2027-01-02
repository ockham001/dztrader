import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { nextTick } from 'vue'
import type { Ref } from 'vue'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import LogViewerTab from '../LogViewerTab.vue'
import { useLogsStore } from '@/stores/logs'
import { SELF_LOG_TAIL_DISABLED_TEXT } from '@/composables/logTailNotice'
import type { WsConnectionState } from '@/composables/wsClient'
import { installClipboardStub, restoreClipboard } from '@/test-utils/clipboard'
import { useToastStore } from '@/stores/toast'
import { runDataRecovery } from '@/composables/dataRecovery'
import type { LogLine } from '@/types/api'
// 样式规则文本断言与 DataSubNav / 交易数据四 tab 共用一份实现（#801/#846）
import { createStyleRuleBody } from '@/components/trading/__tests__/styleRuleBody'

// --- Mocks ---

// 可控的 WS 客户端：subscribeLog/unsubscribeLog 为 spy（经 vi.hoisted 创建，用例可直接断言）。
// connectionState 的 vue ref 也在 factory 内动态 import('vue') 构造后挂到 wsMocks.state.ref，
// 供用例读写——vi.mock factory 被提升到文件顶部，不能引用任何模块级 let/const，
// 因此状态必须经 hoisted 对象承接，避免 TDZ。
const wsMocks = vi.hoisted(() => ({
  subscribeLog: vi.fn(),
  unsubscribeLog: vi.fn(),
  state: {} as { ref?: Ref<WsConnectionState> },
}))

// #1236：日志 store 的重连恢复源会经 logsApi 重拉列表 / 内容，统一 mock 并提供安全的默认已决值
const logsApiMocks = vi.hoisted(() => ({
  files: vi.fn(),
  content: vi.fn(),
  stats: vi.fn(),
  aggregate: vi.fn(),
  timeline: vi.fn(),
  setLevel: vi.fn(),
  flush: vi.fn(),
}))

vi.mock('@/api/logs', () => ({ logsApi: logsApiMocks }))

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
      subscribeLog: wsMocks.subscribeLog,
      unsubscribeLog: wsMocks.unsubscribeLog,
    }),
    registerHandler: vi.fn(),
    unregisterHandler: vi.fn(),
  }
})

// 虚拟滚动容器：真实 RecycleScroller 依赖 DOM 尺寸/虚拟化逻辑，测试以空容器 stub 替代
vi.mock('vue-virtual-scroller', () => ({
  RecycleScroller: {
    name: 'RecycleScroller',
    props: ['items'],
    // #1236：tail 重连刷新会在 nextTick 里 scrollToBottom；真实组件 expose 了 scrollToItem
    methods: { scrollToItem() {} },
    // 逐项渲染并透传 slot props（复用真实组件 `<RecycleScroller v-slot="{ item }">` 的契约），
    // 否则行模板拿到 undefined——行渲染相关断言（如复制 #853）无法进行。
    template: '<div><div v-for="item in items" :key="item.n"><slot :item="item" /></div></div>',
  },
}))

// 子组件 stub（只留必要的模板定位结构）
const stubs = {
  // 点击后模拟选择 error 级别，驱动 handleLevelChange
  Dropdown: {
    props: ['modelValue'],
    emits: ['update:modelValue'],
    template: '<button type="button" class="stub-dropdown" @click="$emit(\'update:modelValue\', \'error\')" />',
  },
}

/** 让断连→重连：connectionState 从 connected 走到 reconnecting 再回 connected，
 *  并经统一重连数据面恢复入口触发（#1236：不再由组件各自 watch connectionState） */
async function reconnect(): Promise<void> {
  wsMocks.state.ref!.value = 'reconnecting'
  await nextTick()
  wsMocks.state.ref!.value = 'connected'
  await nextTick()
  await runDataRecovery()
  await flushPromises()
}

// ── #853：useBreakpoint 的 md(768) 行为分支 ──────────────────────────────────
// jsdom 无 matchMedia；用可编程 stub 按当前 mock 宽度应答 min-width 查询，
// 并收集 change 监听器供用例手动派发（模拟跨断点）。文件级 hook 覆盖下方全部 describe。
let mockViewportWidth = 1200
const breakpointListeners = new Set<() => void>()

beforeEach(() => {
  mockViewportWidth = 1200
  breakpointListeners.clear()
  logsApiMocks.files.mockReset().mockResolvedValue([])
  logsApiMocks.content.mockReset().mockResolvedValue({ lines: [], total: 0 })
  logsApiMocks.stats.mockReset().mockResolvedValue({ by_level: {}, total: 0, timespan: '' })
  logsApiMocks.aggregate.mockReset().mockResolvedValue([])
  logsApiMocks.timeline.mockReset().mockResolvedValue([])
  logsApiMocks.setLevel.mockReset().mockResolvedValue({ results: [] })
  logsApiMocks.flush.mockReset().mockResolvedValue({ results: [] })
  vi.stubGlobal('matchMedia', (query: string) => ({
    media: query,
    get matches(): boolean {
      const m = query.match(/\(min-width:\s*([\d.]+)px\)/)
      return m ? mockViewportWidth >= Number.parseFloat(m[1]!) : false
    },
    addEventListener: (_type: string, cb: () => void) => breakpointListeners.add(cb),
    removeEventListener: (_type: string, cb: () => void) => breakpointListeners.delete(cb),
  }))
})

afterEach(() => {
  vi.unstubAllGlobals()
  restoreClipboard()
})

/** 把视口切到 <768（行为分支 = 窄屏筛选面板）并等 Vue 重算 */
async function setNarrowViewport(): Promise<void> {
  mockViewportWidth = 390
  for (const cb of breakpointListeners) cb()
  await nextTick()
}

describe('LogViewerTab WS 重连恢复与防抖清理', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    wsMocks.state.ref!.value = 'connected'
    wsMocks.subscribeLog.mockClear()
    wsMocks.unsubscribeLog.mockClear()
  })

  afterEach(() => {
    vi.useRealTimers()
  })

  it('断线→重连且 tailEnabled 时按当前文件重建日志订阅（I1）', async () => {
    const store = useLogsStore()
    store.selectedFile = '/logs/trade.log'
    store.tailEnabled = true

    const w = mount(LogViewerTab, { global: { stubs } })
    // 挂载时 onMounted 已按 tailEnabled 订阅一次，先清空以聚焦"重连重建"的处理
    wsMocks.subscribeLog.mockClear()

    await reconnect()

    expect(wsMocks.subscribeLog).toHaveBeenCalledTimes(1)
    expect(wsMocks.subscribeLog).toHaveBeenCalledWith('/logs/trade.log')

    w.unmount()
  })

  it('tailEnabled=false 时重连不重建订阅', async () => {
    const store = useLogsStore()
    store.selectedFile = '/logs/trade.log'
    store.tailEnabled = false

    const w = mount(LogViewerTab, { global: { stubs } })

    await reconnect()

    expect(wsMocks.subscribeLog).not.toHaveBeenCalled()

    w.unmount()
  })

  it('tail 开关：开启订阅当前文件，关闭退订', async () => {
    const store = useLogsStore()
    store.selectedFile = '/logs/trade.log'
    store.tailEnabled = false

    const w = mount(LogViewerTab, { global: { stubs } })
    const tail = w.find('.log-viewer__toolbar-row--actions input[type="checkbox"]')

    await tail.setValue(true)
    expect(store.tailEnabled).toBe(true)
    expect(wsMocks.subscribeLog).toHaveBeenCalledWith('/logs/trade.log')

    await tail.setValue(false)
    expect(store.tailEnabled).toBe(false)
    expect(wsMocks.unsubscribeLog).toHaveBeenCalledTimes(1)

    w.unmount()
    // 关闭后卸载不应再退订
    expect(wsMocks.unsubscribeLog).toHaveBeenCalledTimes(1)
  })

  it('切换日志级别时关闭 tail 并退订，然后按新级别加载内容', async () => {
    const store = useLogsStore()
    store.selectedFile = '/logs/trade.log'
    store.tailEnabled = true
    const loadSpy = vi.spyOn(store, 'loadContent').mockResolvedValue()

    const w = mount(LogViewerTab, { global: { stubs } })
    wsMocks.subscribeLog.mockClear()
    wsMocks.unsubscribeLog.mockClear()

    await w.find('.stub-dropdown').trigger('click')
    await flushPromises()

    expect(store.levelFilter).toBe('error')
    expect(wsMocks.unsubscribeLog).toHaveBeenCalledTimes(1)
    expect(store.tailEnabled).toBe(false)
    expect(loadSpy).toHaveBeenCalledTimes(1)

    w.unmount()
  })

  it('卸载时 tailEnabled=true 退订日志', () => {
    const store = useLogsStore()
    store.selectedFile = '/logs/trade.log'
    store.tailEnabled = true

    const w = mount(LogViewerTab, { global: { stubs } })
    wsMocks.unsubscribeLog.mockClear()
    w.unmount()

    expect(wsMocks.unsubscribeLog).toHaveBeenCalledTimes(1)
  })

  it('关键字输入 300ms 防抖后才加载内容（fake timers）', async () => {
    const store = useLogsStore()
    store.tailEnabled = false
    const loadContentSpy = vi.spyOn(store, 'loadContent').mockResolvedValue()
    vi.useFakeTimers()

    const w = mount(LogViewerTab, { global: { stubs } })
    await w.find('input[placeholder="关键字搜索..."]').setValue('biz')

    await vi.advanceTimersByTimeAsync(299)
    expect(loadContentSpy).not.toHaveBeenCalled()

    await vi.advanceTimersByTimeAsync(1)
    expect(store.keyword).toBe('biz')
    expect(loadContentSpy).toHaveBeenCalledTimes(1)

    w.unmount()
  })

  it('卸载时清理未触发的关键字防抖定时器，避免卸载后改共享 store 状态（M14）', async () => {
    const store = useLogsStore()
    store.tailEnabled = false
    const loadContentSpy = vi.spyOn(store, 'loadContent').mockResolvedValue()
    vi.useFakeTimers()

    const w = mount(LogViewerTab, { global: { stubs } })

    // 触发 handleKeywordInput（300ms 防抖），随即卸载——若未清理，定时器到期仍会调 loadContent
    await w.find('input[placeholder="关键字搜索..."]').setValue('biz')
    w.unmount()

    await vi.advanceTimersByTimeAsync(350)
    expect(loadContentSpy).not.toHaveBeenCalled()
    expect(store.keyword).toBe('')
  })
})

describe('实时开关禁用态解释（#207 C2）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    wsMocks.state.ref!.value = 'connected'
    wsMocks.subscribeLog.mockClear()
    wsMocks.unsubscribeLog.mockClear()
  })

  it('选中 WebUI 自身日志：开关禁用并显示原因（不再是"禁用但无说明"）', async () => {
    const { useSystemStore } = await import('@/stores/system')
    const system = useSystemStore()
    system.processName = 'dzweb'
    const store = useLogsStore()
    store.selectedFile = 'logs/dzweb/dzweb.log'
    store.selectedLogger = 'dzweb'

    const w = mount(LogViewerTab, { global: { stubs } })

    const tail = w.find('[data-test="log-tail-switch"]')
    expect((tail.find('input[type="checkbox"]').element as HTMLInputElement).disabled).toBe(true)
    const hint = w.find('[data-test="log-tail-hint"]')
    expect(hint.exists()).toBe(true)
    // 文案与后端退订 toast 共用同一常量（composables/logTailNotice）
    expect(hint.text()).toBe(SELF_LOG_TAIL_DISABLED_TEXT)
    // 可见文案与 hover 说明同源，用户不必猜（title 透传到 SyncSwitch 根 label）
    expect(tail.attributes('title')).toContain('反馈循环')

    w.unmount()
  })

  it('选中其他进程日志：开关可用、不显示禁用原因', async () => {
    const { useSystemStore } = await import('@/stores/system')
    useSystemStore().processName = 'dzweb'
    const store = useLogsStore()
    store.selectedFile = 'logs/dztraderd/dztraderd.log'
    store.selectedLogger = 'dztraderd'

    const w = mount(LogViewerTab, { global: { stubs } })

    const tail = w.find('[data-test="log-tail-switch"]')
    expect((tail.find('input[type="checkbox"]').element as HTMLInputElement).disabled).toBe(false)
    expect(w.find('[data-test="log-tail-hint"]').exists()).toBe(false)

    w.unmount()
  })

  // #233 验收第 2 条：图形开关的 label 内只有 span（track/thumb），无任何可读文字；
  // 视觉名称「实时」写在 label 外的 span 里，读屏拿不到。nesting 能让两条 lint 规则通过，
  // 但 lint 不查「label 内有没有文字」——故这里断言运行期真的有可读名称。
  it('实时开关有可访问名称（读屏可报出，而非只有图形和旁边的未关联文字）', () => {
    const store = useLogsStore()
    store.selectedFile = 'logs/dztraderd/dztraderd.log'
    store.selectedLogger = 'dztraderd'

    const w = mount(LogViewerTab, { global: { stubs } })
    const tail = w.find('[data-test="log-tail-switch"] input[type="checkbox"]')
    expect(tail.attributes('aria-label')).toBe('实时')
    w.unmount()
  })

  it('未选中文件：开关禁用但没有"自身日志"原因（原因是未选文件，不误导）', async () => {
    const { useSystemStore } = await import('@/stores/system')
    useSystemStore().processName = 'dzweb'
    const store = useLogsStore()
    store.selectedFile = ''
    store.selectedLogger = ''

    const w = mount(LogViewerTab, { global: { stubs } })

    expect((w.find('[data-test="log-tail-switch"] input[type="checkbox"]').element as HTMLInputElement).disabled).toBe(true)
    expect(w.find('[data-test="log-tail-hint"]').exists()).toBe(false)

    w.unmount()
  })

  // #1377：开关是纯图形控件，当前状态必须有可见文字（非乐观等待下镜像才是唯一真相）
  it('状态文字镜像 store.tailEnabled（已关闭 ↔ 已开启）', async () => {
    const store = useLogsStore()
    store.selectedFile = 'logs/dztraderd/dztraderd.log'
    store.selectedLogger = 'dztraderd'

    const w = mount(LogViewerTab, { global: { stubs } })
    expect(w.find('[data-test="log-tail-state"]').text()).toBe('已关闭')

    // 点击开关：真实 toggleTail 同步更新 store 镜像，状态文字跟着翻转
    const input = w.find('[data-test="log-tail-switch"] input[type="checkbox"]')
    await input.setValue(true)
    expect(store.tailEnabled).toBe(true)
    expect(w.find('[data-test="log-tail-state"]').text()).toBe('已开启')
    expect((input.element as HTMLInputElement).checked).toBe(true)

    // 再点一次关闭：镜像回到 false，文字与勾选同步回退
    await input.setValue(false)
    expect(store.tailEnabled).toBe(false)
    expect(w.find('[data-test="log-tail-state"]').text()).toBe('已关闭')
    expect((input.element as HTMLInputElement).checked).toBe(false)

    w.unmount()
  })

  it('非乐观契约：父组件未更新镜像时 DOM checked 回滚、状态文字保持原值', async () => {
    const store = useLogsStore()
    store.selectedFile = 'logs/dztraderd/dztraderd.log'
    store.selectedLogger = 'dztraderd'
    const spy = vi.spyOn(store, 'setTailEnabled').mockImplementation(() => {})

    const w = mount(LogViewerTab, { global: { stubs } })
    const input = w.find('[data-test="log-tail-switch"] input[type="checkbox"]')
    await input.setValue(true)

    // 只发出请求值；镜像（store.tailEnabled）未变 → DOM 立即回镜像值、状态文字仍为已关闭
    expect(spy).toHaveBeenCalledWith(true)
    expect(store.tailEnabled).toBe(false)
    expect((input.element as HTMLInputElement).checked).toBe(false)
    expect(w.find('[data-test="log-tail-state"]').text()).toBe('已关闭')

    w.unmount()
  })
})

// #853：窄屏把四个筛选条件（logger / 日期 / 级别 / 关键字）收进一个带计数的
// 「筛选」按钮，收起后以 chips 展示；补「复制当前结果」为制表符分隔文本。
describe('窄屏筛选收起与复制结果（#853）', () => {
  const logViewerSource = readFileSync(
    join(dirname(fileURLToPath(import.meta.url)), '..', 'LogViewerTab.vue'),
    'utf8',
  )

  // 弹层内两个下拉 + 日期：模拟「选中第一个可选项 / 一个日期」（组件自身行为另有独立 spec）
  const filterStubs = {
    Dropdown: {
      props: ['modelValue', 'items', 'id', 'placeholder'],
      emits: ['update:modelValue'],
      template: '<button type="button" class="stub-dropdown" @click="$emit(\'update:modelValue\', items[1].value)" />',
    },
    DatePicker: {
      props: ['modelValue'],
      emits: ['update:modelValue'],
      template: '<button type="button" class="stub-datepicker" @click="$emit(\'update:modelValue\', \'2026-12-01\')" />',
    },
  }

  const mkLine = (over: Partial<LogLine> = {}): LogLine => ({
    n: 1,
    ts: '2026-12-13T10:00:00.000000000+08:00',
    level: 'error',
    logger: 'dzweb',
    func: 'f',
    file: 'a.cpp',
    line: 10,
    pid: '1',
    tid: '2',
    msg: 'boom',
    raw: 'raw',
    parsed: true,
    ...over,
  })

  beforeEach(() => {
    setActivePinia(createPinia())
    wsMocks.state.ref!.value = 'connected'
    wsMocks.subscribeLog.mockClear()
    wsMocks.unsubscribeLog.mockClear()
  })

  afterEach(() => {
    vi.useRealTimers()
  })

  it('桌面（≥768）形态不变：级别下拉与关键字输入直接展示，无「筛选」按钮', () => {
    const w = mount(LogViewerTab, { global: { stubs } })

    expect(w.find('[data-test="log-filter-toggle"]').exists()).toBe(false)
    // chips 只在窄屏出现：桌面渲染出 chips 说明两处断点判断漂移了
    expect(w.find('[data-test="log-filter-chips"]').exists()).toBe(false)
    expect(w.findAll('.stub-dropdown')).toHaveLength(1)
    expect(w.find('input[placeholder="关键字搜索..."]').exists()).toBe(true)

    w.unmount()
  })

  it('窄屏（<768）四个条件收成一个带计数的「筛选」按钮', async () => {
    const store = useLogsStore()
    store.fileLoggerFilter = 'dzweb'
    store.keyword = 'timeout'
    await setNarrowViewport()

    const w = mount(LogViewerTab, { global: { stubs } })
    const toggle = w.find('[data-test="log-filter-toggle"]')

    expect(toggle.exists()).toBe(true)
    expect(toggle.attributes('aria-expanded')).toBe('false')
    // 收起态面板不在 DOM 里，aria-controls 不得悬空指向不存在的 id
    expect(toggle.attributes('aria-controls')).toBeUndefined()
    // 默认级别 info 也是生效条件：logger + 级别 + 关键字 = 3
    expect(w.find('[data-test="log-filter-count"]').text()).toBe('3')
    // 收起态不渲染展开的控件（不占可视区）
    expect(w.find('input[placeholder="关键字搜索..."]').exists()).toBe(false)
    expect(w.findAll('.stub-dropdown')).toHaveLength(0)

    w.unmount()
  })

  it('收起后 chips 一行展示生效条件，每个 chip 可单独移除', async () => {
    const store = useLogsStore()
    store.fileLoggerFilter = 'dzweb'
    store.fileDateFilter = '2026-12-13'
    store.keyword = 'timeout'
    const applyFiles = vi.spyOn(store, 'applyFileLoggerFilter').mockResolvedValue()
    const applyDate = vi.spyOn(store, 'applyFileDateFilter').mockResolvedValue()
    const loadSpy = vi.spyOn(store, 'loadContent').mockResolvedValue()
    await setNarrowViewport()

    const w = mount(LogViewerTab, { global: { stubs } })
    const chips = w.findAll('[data-test="log-filter-chip"]')
    expect(chips.map(c => c.attributes('data-filter'))).toEqual(['logger', 'date', 'level', 'keyword'])
    expect(chips[0]!.text()).toContain('Logger：dzweb')
    // 「一行」是布局事实：不换行 + 横向滚动（jsdom 无布局，取 SFC 规则体断言）
    const chipsRule = createStyleRuleBody(logViewerSource, 'LogViewerTab.vue')('.log-filter__chips')
    expect(chipsRule).toContain('flex-wrap: nowrap')
    expect(chipsRule).toContain('overflow-x: auto')

    for (const key of ['logger', 'date', 'level', 'keyword']) {
      await w.find(`[data-filter="${key}"]`).find('[data-test="log-filter-chip-remove"]').trigger('click')
      await flushPromises()
    }

    expect(applyFiles).toHaveBeenCalledWith('')
    expect(applyDate).toHaveBeenCalledWith('')
    expect(store.levelFilter).toBe('')
    expect(store.keyword).toBe('')
    expect(loadSpy).toHaveBeenCalledTimes(2)

    w.unmount()
  })

  it('点开弹层可修改全部四个筛选条件', async () => {
    const store = useLogsStore()
    store.files = [{ name: 'a.log', logger: 'dzweb', size: 1, mtime: '', path: '/logs/a.log' }]
    const applyFiles = vi.spyOn(store, 'applyFileLoggerFilter').mockResolvedValue()
    const applyDate = vi.spyOn(store, 'applyFileDateFilter').mockResolvedValue()
    const loadSpy = vi.spyOn(store, 'loadContent').mockResolvedValue()
    await setNarrowViewport()

    const w = mount(LogViewerTab, { global: { stubs: filterStubs } })
    await w.find('[data-test="log-filter-toggle"]').trigger('click')
    expect(w.find('[data-test="log-filter-toggle"]').attributes('aria-expanded')).toBe('true')
    expect(w.find('[data-test="log-filter-toggle"]').attributes('aria-controls')).toBe('log-filter-panel')

    const panel = w.find('[data-test="log-filter-panel"]')
    expect(panel.exists()).toBe(true)
    expect(panel.findAll('.stub-dropdown')).toHaveLength(2)
    expect(panel.find('.stub-datepicker').exists()).toBe(true)
    expect(panel.find('input[id="log-filter-keyword"]').exists()).toBe(true)

    await panel.findAll('.stub-dropdown')[0]!.trigger('click')
    expect(applyFiles).toHaveBeenCalledWith('dzweb')

    await panel.find('.stub-datepicker').trigger('click')
    expect(applyDate).toHaveBeenCalledWith('2026-12-01')

    await panel.findAll('.stub-dropdown')[1]!.trigger('click')
    expect(store.levelFilter).toBe('trace')
    expect(loadSpy).toHaveBeenCalledTimes(1)

    vi.useFakeTimers()
    await panel.find('input[id="log-filter-keyword"]').setValue('biz')
    await vi.advanceTimersByTimeAsync(300)
    expect(store.keyword).toBe('biz')
    expect(loadSpy).toHaveBeenCalledTimes(2)

    w.unmount()
  })

  it('弹层可再次点按钮或按 Esc 收起', async () => {
    await setNarrowViewport()
    const w = mount(LogViewerTab, { global: { stubs: filterStubs } })
    const toggle = (): ReturnType<typeof w.find> => w.find('[data-test="log-filter-toggle"]')

    await toggle().trigger('click')
    expect(w.find('[data-test="log-filter-panel"]').exists()).toBe(true)
    await toggle().trigger('click')
    expect(w.find('[data-test="log-filter-panel"]').exists()).toBe(false)

    await toggle().trigger('click')
    // 面板打开时 Esc 收起（实现挂 document 监听：非模态 disclosure 不劫持焦点，
    // 焦点可能停在面板内的下拉 / 输入框里；VTU 默认不挂载到 document，故直接派发到 document）
    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }))
    await nextTick()
    expect(w.find('[data-test="log-filter-panel"]').exists()).toBe(false)
    expect(toggle().attributes('aria-expanded')).toBe('false')

    w.unmount()
  })

  it('内容为空时区分「筛选过窄」与「该文件无内容」，并可一键清除筛选', async () => {
    const store = useLogsStore()
    store.selectedFile = '/logs/a.log'
    const loadSpy = vi.spyOn(store, 'loadContent').mockResolvedValue()

    // 1. 文件有 42 行、默认级别筛选下 0 行 → 是筛选过窄（并给出该文件总行数）
    store.stats = { by_level: {}, total: 42, timespan: '' }
    store.statsFile = '/logs/a.log'
    let w = mount(LogViewerTab, { global: { stubs } })
    let empty = w.find('[data-test="log-viewer-empty"]')
    expect(empty.text()).toContain('没有匹配当前筛选条件的日志行')
    expect(empty.text()).toContain('该文件共 42 行')
    w.unmount()

    // 2. 文件本身为空（未筛选统计 0）→ 不把空态归咎于筛选，也不给「清除筛选」入口
    store.stats = { by_level: {}, total: 0, timespan: '' }
    w = mount(LogViewerTab, { global: { stubs } })
    empty = w.find('[data-test="log-viewer-empty"]')
    expect(empty.text()).toContain('该文件暂无日志内容')
    expect(empty.findAll('button').find(b => b.text().trim() === '清除筛选条件')).toBeUndefined()
    w.unmount()

    // 3. 统计未加载且筛选生效 → 仍给筛选口径 + 一键清除
    store.stats = null
    store.statsFile = ''
    w = mount(LogViewerTab, { global: { stubs } })
    empty = w.find('[data-test="log-viewer-empty"]')
    expect(empty.text()).toContain('没有匹配当前筛选条件的日志行')
    const clearBtn = empty.findAll('button').find(b => b.text().trim() === '清除筛选条件')
    expect(clearBtn).toBeTruthy()
    await clearBtn!.trigger('click')
    await flushPromises()
    expect(store.levelFilter).toBe('')
    expect(store.keyword).toBe('')
    expect(loadSpy).toHaveBeenCalled()
    w.unmount()

    // 4. 没有内容筛选 → 就是文件没内容
    store.stats = null
    w = mount(LogViewerTab, { global: { stubs } })
    expect(w.find('[data-test="log-viewer-empty"]').text()).toContain('该文件暂无日志内容')
    w.unmount()
  })

  it('文件有字节但统计为 0（纯未解析格式日志）时仍归因于筛选', () => {
    // stats 只数可解析行；未解析格式（策略日志）在级别筛选下被丢弃，文件并非空
    const store = useLogsStore()
    store.selectedFile = '/logs/strategy.log'
    store.files = [
      { name: 'strategy.log', logger: 'stg_ma', size: 2048, mtime: '', path: '/logs/strategy.log' },
    ]
    store.stats = { by_level: {}, total: 0, timespan: '' }
    store.statsFile = '/logs/strategy.log'

    const w = mount(LogViewerTab, { global: { stubs } })
    const empty = w.find('[data-test="log-viewer-empty"]')
    expect(empty.text()).toContain('没有匹配当前筛选条件的日志行')
    expect(empty.findAll('button').find(b => b.text().trim() === '清除筛选条件')).toBeTruthy()
    w.unmount()
  })

  it('统计属于别的文件时不拿它下结论（切文件竞态）', () => {
    const store = useLogsStore()
    store.selectedFile = '/logs/b.log'
    store.stats = { by_level: {}, total: 99, timespan: '' }
    store.statsFile = '/logs/a.log'

    const w = mount(LogViewerTab, { global: { stubs } })
    const empty = w.find('[data-test="log-viewer-empty"]')
    expect(empty.text()).toContain('没有匹配当前筛选条件的日志行')
    expect(empty.text()).not.toContain('该文件共 99 行')
    w.unmount()
  })

  it('复制当前筛选结果为制表符分隔文本（复用 tsvText + clipboard）', async () => {
    const writeText = vi.fn().mockResolvedValue(undefined)
    installClipboardStub({ writeText })
    const store = useLogsStore()
    const toast = useToastStore()
    store.selectedFile = '/logs/a.log'
    store.lines = [
      mkLine({ n: 1, level: 'error', logger: 'dzweb', msg: 'boom\ttab' }),
      mkLine({ n: 2, ts: '', level: '', logger: '', msg: '', raw: 'garbage line', parsed: false }),
    ]

    const w = mount(LogViewerTab, { global: { stubs } })
    await w.find('[data-test="log-copy-result"]').trigger('click')
    await flushPromises()

    // 表头 + CRLF 行尾 + 单元格内的制表符清洗为空格（tsvText 既有口径）
    expect(writeText).toHaveBeenCalledWith(
      '序号\t时间\t级别\tLogger\t消息\r\n'
      + '1\t2026-12-13T10:00:00.000000000+08:00\terror\tdzweb\tboom tab\r\n'
      + '2\t\t\t\tgarbage line',
    )
    // 成功不弹 toast（契约 rest §4 / ADR 0080 决策 4：纯操作回执）
    expect(toast.items).toHaveLength(0)

    w.unmount()
  })

  it('无日志行时复制按钮禁用；剪贴板不可用时失败必须可见（toast）', async () => {
    const store = useLogsStore()
    let w = mount(LogViewerTab, { global: { stubs } })
    expect(w.find('[data-test="log-copy-result"]').attributes('disabled')).toBeDefined()
    w.unmount()

    installClipboardStub(undefined)
    const toast = useToastStore()
    const errSpy = vi.spyOn(toast, 'error')
    store.lines = [mkLine()]
    w = mount(LogViewerTab, { global: { stubs } })
    await w.find('[data-test="log-copy-result"]').trigger('click')
    await flushPromises()
    expect(errSpy).toHaveBeenCalledWith('复制失败：浏览器不允许访问剪贴板')
    w.unmount()
  })
})

// #1236 / ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条：已打开日志 tail 的重连补齐
describe('LogViewerTab 重连 tail 补齐与恢复源注册（#1236）', () => {
  const logFile = {
    name: 'trade.log',
    logger: 'dztraderd',
    size: 4096,
    mtime: '2026-12-28 10:00:00',
    path: '/logs/trade.log',
  }
  const mkLine = (n: number, over: Partial<LogLine> = {}): LogLine => ({
    n,
    ts: '2026-12-28T10:00:00.000000000+08:00',
    level: 'info',
    logger: 'dztraderd',
    func: 'main',
    file: 'main.cpp',
    line: n,
    pid: '1',
    tid: '2',
    msg: `line ${n}`,
    raw: `line ${n}`,
    parsed: true,
    ...over,
  })

  beforeEach(() => {
    setActivePinia(createPinia())
    wsMocks.state.ref!.value = 'connected'
    wsMocks.subscribeLog.mockClear()
    wsMocks.unsubscribeLog.mockClear()
  })

  it('已打开 tail + 已加载当前文件：重连重订阅当前文件并静默重载内容，断线期间写入行可见', async () => {
    const store = useLogsStore()
    logsApiMocks.files.mockResolvedValue([logFile])
    logsApiMocks.content.mockResolvedValue({ lines: [mkLine(1, { msg: 'before disconnect' })], total: 1 })
    await store.loadFiles(true)
    await store.selectFile('/logs/trade.log', 'dztraderd')
    store.setTailEnabled(true)
    expect(store.initialized).toBe(true)

    const w = mount(LogViewerTab, { global: { stubs } })
    // 首连 onMounted 订阅一次
    expect(wsMocks.subscribeLog).toHaveBeenCalledTimes(1)
    expect(wsMocks.subscribeLog).toHaveBeenLastCalledWith('/logs/trade.log')
    wsMocks.subscribeLog.mockClear()
    logsApiMocks.files.mockClear()
    logsApiMocks.content.mockClear()

    const linesAfter = [
      mkLine(1, { msg: 'before disconnect' }),
      mkLine(2, { msg: 'written while offline' }),
    ]
    logsApiMocks.files.mockResolvedValue([logFile])
    logsApiMocks.content.mockResolvedValue({ lines: linesAfter, total: 2 })

    await reconnect()

    expect(wsMocks.subscribeLog).toHaveBeenCalledTimes(1)
    expect(wsMocks.subscribeLog).toHaveBeenCalledWith('/logs/trade.log')
    expect(logsApiMocks.files).toHaveBeenCalledTimes(1)
    expect(logsApiMocks.files).toHaveBeenCalledWith({
      logger: undefined, date: undefined, limit: 30, offset: 0,
    })
    expect(logsApiMocks.content).toHaveBeenCalledTimes(1)
    expect(logsApiMocks.content).toHaveBeenCalledWith({
      file: '/logs/trade.log', limit: 500, from_end: true,
      level: 'info', keyword: undefined,
    })
    // 先重订阅、随后内容重载（logs 恢复源刷新列表后才静默重读内容），不重复发内容请求
    expect(wsMocks.subscribeLog.mock.invocationCallOrder[0])
      .toBeLessThan(logsApiMocks.content.mock.invocationCallOrder[0]!)
    expect(store.lines).toEqual(linesAfter)
    expect(store.totalLines).toBe(2)
    expect(w.text()).toContain('written while offline')
    w.unmount()
  })

  it('tail 未开（页面已初始化 + 当前文件已加载）：重连不重订阅，列表与内容仍刷新', async () => {
    const store = useLogsStore()
    logsApiMocks.files.mockResolvedValue([logFile])
    logsApiMocks.content.mockResolvedValue({ lines: [mkLine(1)], total: 1 })
    await store.loadFiles(true)
    await store.selectFile('/logs/trade.log', 'dztraderd')
    store.setTailEnabled(false)

    const w = mount(LogViewerTab, { global: { stubs } })
    wsMocks.subscribeLog.mockClear()
    logsApiMocks.files.mockClear()
    logsApiMocks.content.mockClear()

    logsApiMocks.content.mockResolvedValue({
      lines: [mkLine(1), mkLine(2, { msg: 'offline line' })],
      total: 2,
    })
    await reconnect()

    expect(wsMocks.subscribeLog).not.toHaveBeenCalled()
    expect(logsApiMocks.files).toHaveBeenCalledTimes(1)
    expect(logsApiMocks.content).toHaveBeenCalledTimes(1)
    expect(store.lines).toHaveLength(2)
    expect(w.text()).toContain('offline line')
    w.unmount()
  })

  it('未打开日志页（store 未初始化、无 tail）：重连不请求日志接口也不订阅', async () => {
    const store = useLogsStore()
    expect(store.initialized).toBe(false)
    expect(store.tailEnabled).toBe(false)

    await runDataRecovery()
    await flushPromises()

    expect(logsApiMocks.files).not.toHaveBeenCalled()
    expect(logsApiMocks.content).not.toHaveBeenCalled()
    expect(wsMocks.subscribeLog).not.toHaveBeenCalled()
  })

  it('卸载后注销组件恢复源：runDataRecovery 不再订阅或经该组件发起请求', async () => {
    const store = useLogsStore()
    store.selectedFile = '/logs/trade.log'
    store.tailEnabled = true

    const w = mount(LogViewerTab, { global: { stubs } })
    expect(wsMocks.subscribeLog).toHaveBeenCalledTimes(1)
    w.unmount()
    wsMocks.subscribeLog.mockClear()
    logsApiMocks.files.mockClear()
    logsApiMocks.content.mockClear()

    await runDataRecovery()
    await flushPromises()

    expect(wsMocks.subscribeLog).not.toHaveBeenCalled()
    expect(logsApiMocks.files).not.toHaveBeenCalled()
    expect(logsApiMocks.content).not.toHaveBeenCalled()
  })

  it('挂载时 tailEnabled 已开：onMounted 按当前文件订阅一次', async () => {
    const store = useLogsStore()
    store.selectedFile = '/logs/trade.log'
    store.tailEnabled = true

    const w = mount(LogViewerTab, { global: { stubs } })
    expect(wsMocks.subscribeLog).toHaveBeenCalledTimes(1)
    expect(wsMocks.subscribeLog).toHaveBeenCalledWith('/logs/trade.log')
    w.unmount()
  })

  it('挂载后首次 onopen（统一入口触发）：tail 恢复源只重订阅一次，不重复叠加', async () => {
    const store = useLogsStore()
    store.selectedFile = '/logs/trade.log'
    store.tailEnabled = true
    const w = mount(LogViewerTab, { global: { stubs } })
    wsMocks.subscribeLog.mockClear()
    logsApiMocks.files.mockClear()
    logsApiMocks.content.mockClear()

    await runDataRecovery()

    expect(wsMocks.subscribeLog).toHaveBeenCalledTimes(1)
    expect(wsMocks.subscribeLog).toHaveBeenCalledWith('/logs/trade.log')
    w.unmount()
  })
})

// #1373：critical 级别色从裸 #b000ff 收编为 --log-critical（GitHub 日志色板），
// 行内标签的 color 必须由 LEVEL_COLORS/levelColor 注入 token 引用，不再写死值。
describe('LogViewerTab · 级别标签消费 --log-* 色板（#1373）', () => {
  const mkLine = (over: Partial<LogLine> = {}): LogLine => ({
    n: 1,
    ts: '2026-12-13T10:00:00.000000000+08:00',
    level: 'critical',
    logger: 'dzweb',
    func: 'f',
    file: 'a.cpp',
    line: 10,
    pid: '1',
    tid: '2',
    msg: 'fatal',
    raw: 'raw',
    parsed: true,
    ...over,
  })

  beforeEach(() => {
    setActivePinia(createPinia())
    wsMocks.state.ref!.value = 'connected'
    wsMocks.subscribeLog.mockClear()
    wsMocks.unsubscribeLog.mockClear()
  })

  it('critical 行 .log-level-tag 的内联 color 是 var(--log-critical)；info 行仍是 --status-success-default', async () => {
    const store = useLogsStore()
    store.selectedFile = '/logs/a.log'
    store.lines = [
      mkLine({ n: 1, level: 'critical', msg: 'fatal' }),
      mkLine({ n: 2, level: 'info', msg: 'ok' }),
    ]

    const w = mount(LogViewerTab, { global: { stubs } })
    await nextTick()

    const tags = w.findAll('.log-level-tag')
    expect(tags).toHaveLength(2)
    expect(tags[0].attributes('style'), 'critical 标签色未走 --log-critical').toContain(
      'color: var(--log-critical)',
    )
    expect(tags[0].attributes('style'), '仍硬编码 #b000ff').not.toMatch(/#b000ff/i)
    expect(tags[1].attributes('style'), 'info 标签色回归为 --status-success-default').toContain(
      'color: var(--status-success-default)',
    )
    w.unmount()
  })
})
