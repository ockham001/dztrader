// 策略控制台独立宿主（#1010，契约 rest §2.14 / §4）：
// 管理员打开 -> 渲染 FloatingWindow（dialog 可访问名含策略 ID）+ 面板；切换策略标题/内容切换；
// 关闭清空；独立于下单板（不改 useFloatingWindow / useOrderTicket 单例状态）；
// 非管理员不展示不请求；位置记忆使用独立 scope。
// #1173：宿主渲染的日志行按时间正序；日志出现后可模拟上翻与回到底部交互。
import { describe, it, expect, beforeEach, afterEach, beforeAll, afterAll, vi } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import type { Ref } from 'vue'
import { createPinia, setActivePinia } from 'pinia'
import StrategyConsoleHost from '../StrategyConsoleHost.vue'
import {
  STRATEGY_CONSOLE_STORAGE_SCOPE,
  openStrategyConsole,
  resetStrategyConsoleForTest,
  useStrategyConsole,
} from '@/composables/useStrategyConsole'
import { parseStoredSize, sizeKeyFor } from '@/composables/floatingWindow'
import { resetOrderTicketForTest, useOrderTicket } from '@/composables/useOrderTicket'
import { resetFloatingWindowForTest, useFloatingWindow } from '@/composables/useFloatingWindow'
import { resetOverlayStackForTest } from '@/composables/overlayStack'
import { strategiesApi } from '@/api/strategies'
import { useAuthStore } from '@/stores/auth'
import { useProcessStore } from '@/stores/process'
import {
  CONSOLE_ROW_HEIGHT,
  installConsoleScrollGeometry,
  restoreConsoleScrollGeometry,
} from '@/test-utils/consoleScroll'
import { strategyConfig } from '@/test-utils/processConfig'
import type { StrategyConsoleIoItem, StrategyConsoleIoResponse } from '@/types/api'
import type { WsConnectionState } from '@/composables/wsClient'

// 可控 WS 客户端：spy subscribe/unsubscribe + 可控 connectionState（参考 LogViewerTab.spec）
const wsMocks = vi.hoisted(() => ({
  subscribeStrategyOutput: vi.fn(),
  unsubscribeStrategyOutput: vi.fn(),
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
    registerHandler: vi.fn(),
    unregisterHandler: vi.fn(),
  }
})

vi.mock('@/api/strategies', () => ({
  strategiesApi: {
    consoleIo: vi.fn(),
    consoleInput: vi.fn(),
    list: vi.fn(),
  },
}))

const stubs = {
  Icon: { props: ['name', 'size'], template: '<span class="icon" :data-icon="name" />' },
}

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
    strategy_id: 'stg_alpha',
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

let wrappers: VueWrapper[] = []

beforeEach(() => {
  setActivePinia(createPinia())
  vi.clearAllMocks()
  wsMocks.state.ref!.value = 'connected'
  localStorage.clear()
  vi.stubGlobal('matchMedia', (query: string) => ({
    media: query,
    matches: true,
    addEventListener: vi.fn(),
    removeEventListener: vi.fn(),
  }))
  Object.defineProperty(window, 'innerWidth', { value: 1280, configurable: true, writable: true })
  Object.defineProperty(window, 'innerHeight', { value: 800, configurable: true, writable: true })
  vi.stubGlobal('requestAnimationFrame', (cb: FrameRequestCallback) => {
    cb(0)
    return 1
  })
  vi.stubGlobal('cancelAnimationFrame', () => {})
  resetStrategyConsoleForTest()
  resetFloatingWindowForTest()
  resetOrderTicketForTest()
  resetOverlayStackForTest()
  setRole('admin')
})

afterEach(() => {
  for (const wrapper of wrappers) wrapper.unmount()
  wrappers = []
  vi.unstubAllGlobals()
  resetStrategyConsoleForTest()
  resetFloatingWindowForTest()
  resetOrderTicketForTest()
  resetOverlayStackForTest()
  localStorage.clear()
  document.body.innerHTML = ''
})

function mountHost(): VueWrapper {
  const wrapper = mount(StrategyConsoleHost, {
    global: { stubs },
    attachTo: document.body,
  })
  wrappers.push(wrapper)
  return wrapper
}

function localStorageKeys(): string[] {
  const keys: string[] = []
  for (let i = 0; i < localStorage.length; i += 1) {
    const key = localStorage.key(i)
    if (key) keys.push(key)
  }
  return keys
}

beforeAll(() => installConsoleScrollGeometry())
afterAll(() => restoreConsoleScrollGeometry())

describe('StrategyConsoleHost · 装配与单实例切换（#1010）', () => {
  it('管理员已打开：渲染 FloatingWindow（dialog 可访问名含策略 ID）+ 面板并加载该策略历史', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([
      item({ id: 7, strategy_id: 'stg_alpha', direction: 'in', content: 'buy' }),
    ]))
    openStrategyConsole('stg_alpha')
    mountHost()
    await nextTick()
    await flushPromises()

    const dialog = document.querySelector<HTMLElement>('[data-test="floating-window"]')
    expect(dialog).not.toBeNull()
    expect(dialog!.getAttribute('role')).toBe('dialog')
    expect(dialog!.getAttribute('aria-label')).toBe('策略控制台 · stg_alpha')
    expect(dialog!.querySelector('.ds-floating-window__title')!.textContent).toContain('stg_alpha')
    expect(document.querySelector('[data-test="strategy-console-panel"]')).not.toBeNull()
    expect(strategiesApi.consoleIo).toHaveBeenCalledWith('stg_alpha')
    expect(wsMocks.subscribeStrategyOutput).toHaveBeenCalledWith('stg_alpha')
    expect(document.querySelector('[data-test="strategy-console-content"]')!.textContent).toBe('buy')
  })

  it('关闭浮窗清空控制台目标并卸载面板', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([item()]))
    openStrategyConsole('stg_alpha')
    mountHost()
    await nextTick()
    await flushPromises()
    expect(document.querySelector('[data-test="floating-window"]')).not.toBeNull()

    document.querySelector<HTMLElement>('[data-test="floating-window-close"]')!.click()
    await nextTick()
    await flushPromises()

    expect(useStrategyConsole().targetStrategyId.value).toBeNull()
    expect(useStrategyConsole().isOpen.value).toBe(false)
    expect(document.querySelector('[data-test="floating-window"]')).toBeNull()
    expect(document.querySelector('[data-test="strategy-console-panel"]')).toBeNull()
    // 关闭浮窗=控制台卸载 → 退订策略输出
    expect(wsMocks.unsubscribeStrategyOutput).toHaveBeenCalledTimes(1)
  })

  it('切换另一策略：标题与历史内容切换，并请求对应策略历史', async () => {
    vi.mocked(strategiesApi.consoleIo).mockImplementation(async (id) => available([
      item({
        id: id === 'stg_alpha' ? 1 : 2,
        strategy_id: id,
        content: `history-${id}`,
      }),
    ]))
    openStrategyConsole('stg_alpha')
    mountHost()
    await nextTick()
    await flushPromises()
    expect(document.querySelector('[data-test="floating-window"]')!.getAttribute('aria-label'))
      .toBe('策略控制台 · stg_alpha')
    expect(document.querySelector('[data-test="strategy-console-content"]')!.textContent)
      .toBe('history-stg_alpha')

    openStrategyConsole('stg_beta')
    await nextTick()
    await flushPromises()

    expect(document.querySelector('[data-test="floating-window"]')!.getAttribute('aria-label'))
      .toBe('策略控制台 · stg_beta')
    expect(document.querySelector('[data-test="strategy-console-content"]')!.textContent)
      .toBe('history-stg_beta')
    expect(strategiesApi.consoleIo).toHaveBeenCalledWith('stg_alpha')
    expect(strategiesApi.consoleIo).toHaveBeenCalledWith('stg_beta')
    expect(strategiesApi.consoleIo).toHaveBeenCalledTimes(2)
    // 切换策略：先退订旧目标再订阅新目标
    expect(wsMocks.subscribeStrategyOutput.mock.calls.map(c => c[0])).toEqual(['stg_alpha', 'stg_beta'])
    expect(wsMocks.unsubscribeStrategyOutput).toHaveBeenCalledTimes(1)
    expect(wsMocks.unsubscribeStrategyOutput.mock.invocationCallOrder[0]!)
      .toBeLessThan(wsMocks.subscribeStrategyOutput.mock.invocationCallOrder[1]!)
  })
})

describe('StrategyConsoleHost · 独立于下单板（#1010）', () => {
  it('打开控制台不影响 useFloatingWindow / useOrderTicket 状态；打开/关闭下单板不影响控制台目标', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([
      item({ strategy_id: 'stg_alpha', content: 'console-data' }),
    ]))
    const floating = useFloatingWindow()
    const ticket = useOrderTicket()
    openStrategyConsole('stg_alpha')
    mountHost()
    await nextTick()
    await flushPromises()

    expect(floating.isOpen.value).toBe(false)
    expect(ticket.isOpen.value).toBe(false)
    expect(useStrategyConsole().targetStrategyId.value).toBe('stg_alpha')

    // 打开下单板浮窗：不改控制台目标与宿主渲染
    ticket.openBlank()
    await nextTick()
    expect(floating.isOpen.value).toBe(true)
    expect(ticket.isOpen.value).toBe(true)
    expect(useStrategyConsole().targetStrategyId.value).toBe('stg_alpha')
    expect(document.querySelector('[data-test="floating-window"]')!.getAttribute('aria-label'))
      .toBe('策略控制台 · stg_alpha')
    expect(document.querySelector('[data-test="strategy-console-content"]')!.textContent)
      .toBe('console-data')

    // 关闭控制台：不影响下单板打开状态
    document.querySelector<HTMLElement>('[data-test="floating-window-close"]')!.click()
    await nextTick()
    await flushPromises()
    expect(useStrategyConsole().targetStrategyId.value).toBeNull()
    expect(floating.isOpen.value).toBe(true)
    expect(ticket.isOpen.value).toBe(true)

    // 重新打开控制台不影响下单板；关闭下单板不影响控制台目标
    openStrategyConsole('stg_alpha')
    await nextTick()
    await flushPromises()
    expect(useStrategyConsole().targetStrategyId.value).toBe('stg_alpha')
    expect(floating.isOpen.value).toBe(true)
    floating.close()
    await nextTick()
    expect(useStrategyConsole().targetStrategyId.value).toBe('stg_alpha')
    expect(document.querySelector('[data-test="floating-window"]')).not.toBeNull()
    expect(strategiesApi.consoleIo).toHaveBeenCalledTimes(2)
  })

  it('位置记忆使用独立 scope（dzstrategyconsole），不写入下单板 dzfloating 键', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([]))
    openStrategyConsole('stg_alpha')
    mountHost()
    await nextTick()
    await flushPromises()

    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')
    expect(handle).not.toBeNull()
    handle!.focus()
    handle!.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowLeft', bubbles: true }))
    await nextTick()

    const keys = localStorageKeys()
    expect(keys.some(key => key.startsWith(`${STRATEGY_CONSOLE_STORAGE_SCOPE}:`))).toBe(true)
    expect(keys.some(key => key.startsWith('dzfloating:'))).toBe(false)
  })
})

describe('StrategyConsoleHost · 权限（#1010，契约 rest §2.14）', () => {
  it('非管理员不展示浮窗、不请求历史（即使 targetStrategyId 被直接设置）', async () => {
    setRole('user')
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([item()]))
    openStrategyConsole('stg_alpha')
    mountHost()
    await nextTick()
    await flushPromises()

    expect(document.querySelector('[data-test="floating-window"]')).toBeNull()
    expect(document.querySelector('[data-test="strategy-console-panel"]')).toBeNull()
    expect(strategiesApi.consoleIo).not.toHaveBeenCalled()
    expect(wsMocks.subscribeStrategyOutput).not.toHaveBeenCalled()
  })
})

describe('StrategyConsoleHost · 输入随策略状态（#1013，契约 rest §2.14 / §4）', () => {
  it('宿主把 store 中当前策略状态传给面板：Running+enabled=true 可输入；状态缺失/非 Running 时禁用并显示可见原因', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([]))
    const processStore = useProcessStore()
    processStore.configs = {
      stg_alpha: strategyConfig({ exe: '/data/stg_alpha', enabled: true }),
    }
    processStore.configsInitialized = true
    processStore.statuses = {
      stg_alpha: { name: 'stg_alpha', state: 'Running', pid: 42, restart_pending: false, message: '' },
    }
    openStrategyConsole('stg_alpha')
    mountHost()
    await nextTick()
    await flushPromises()

    const textarea = document.querySelector<HTMLTextAreaElement>('[data-test="strategy-console-input"]')
    expect(textarea).not.toBeNull()
    expect(textarea!.disabled).toBe(false)
    expect(document.querySelector('[data-test="strategy-console-input-disabled-reason"]')).toBeNull()

    // 状态镜像变化（Running → Crashed）实时反映到输入禁用原因
    processStore.statuses['stg_alpha'] = {
      name: 'stg_alpha', state: 'Crashed', pid: 0, restart_pending: false, message: '',
    }
    await nextTick()
    const crashedReason = document.querySelector('[data-test="strategy-console-input-disabled-reason"]')
    expect(crashedReason).not.toBeNull()
    expect(crashedReason!.textContent!.trim()).toBe('策略当前已崩溃，无法发送输入')
    expect(document.querySelector<HTMLTextAreaElement>('[data-test="strategy-console-input"]')!.disabled)
      .toBe(true)

    // 目标策略不在 store（状态缺失）→ 面板禁用并显示可见原因
    openStrategyConsole('stg_missing')
    await nextTick()
    await flushPromises()
    const missingReason = document.querySelector('[data-test="strategy-console-input-disabled-reason"]')
    expect(missingReason).not.toBeNull()
    expect(missingReason!.textContent!.trim()).toBe('未获取到策略状态，暂不可发送输入')
    expect(document.querySelector<HTMLTextAreaElement>('[data-test="strategy-console-input"]')!.disabled)
      .toBe(true)
  })
})

describe('StrategyConsoleHost · 正序展示与滚动交互（#1173，契约 rest §4 / webui-ws §5 第 24 条）', () => {
  it('宿主渲染的日志行按时间正序（服务端返回 id 5..1 → DOM 顺序 1..5），日志出现后可模拟上翻与回到底部', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([
      item({ id: 5, strategy_id: 'stg_alpha', content: 'line-5' }),
      item({ id: 4, strategy_id: 'stg_alpha', content: 'line-4' }),
      item({ id: 3, strategy_id: 'stg_alpha', content: 'line-3' }),
      item({ id: 2, strategy_id: 'stg_alpha', content: 'line-2' }),
      item({ id: 1, strategy_id: 'stg_alpha', content: 'line-1' }),
    ]))
    openStrategyConsole('stg_alpha')
    mountHost()
    await nextTick()
    await flushPromises()
    await nextTick()

    const contents = Array.from(
      document.querySelectorAll('[data-test="strategy-console-content"]'),
    ).map(el => el.textContent)
    expect(contents).toEqual(['line-1', 'line-2', 'line-3', 'line-4', 'line-5'])

    const log = document.querySelector<HTMLElement>('[data-test="strategy-console-log"]')
    expect(log).not.toBeNull()
    // 首屏强制回底：scrollTop = scrollHeight = 5 × 40
    expect(log!.scrollTop).toBe(5 * CONSOLE_ROW_HEIGHT)

    // 上翻到顶部（距底 200 - 0 - 100 = 100 > 24）：出现「回到底部」入口
    log!.scrollTop = 0
    log!.dispatchEvent(new Event('scroll'))
    await nextTick()
    const back = document.querySelector<HTMLElement>('[data-test="strategy-console-back-to-bottom"]')
    expect(back).not.toBeNull()
    expect(back!.getAttribute('type')).toBe('button')
    expect(back!.textContent).toContain('回到底部')

    // 点击回到底部：滚到底、隐藏入口并恢复跟随
    back!.click()
    await nextTick()
    expect(log!.scrollTop).toBe(5 * CONSOLE_ROW_HEIGHT)
    expect(document.querySelector('[data-test="strategy-console-back-to-bottom"]')).toBeNull()

    // 再次上翻后手动滚回底部（距底 ≤24）：同样隐藏入口
    log!.scrollTop = 0
    log!.dispatchEvent(new Event('scroll'))
    await nextTick()
    expect(document.querySelector('[data-test="strategy-console-back-to-bottom"]')).not.toBeNull()
    log!.scrollTop = 100
    log!.dispatchEvent(new Event('scroll'))
    await nextTick()
    expect(document.querySelector('[data-test="strategy-console-back-to-bottom"]')).toBeNull()
  })
})

// 可调尺寸（#1174，契约 rest §4）：仅控制台宿主开启 resizable；默认 560×600、桌面高度
// 生效并夹 min(600, 视口高−48)；尺寸按控制台 scope（dzstrategyconsole）+ 视口档位本机记忆。
describe('StrategyConsoleHost · 可调尺寸（#1174，契约 rest §4）', () => {
  it('控制台宿主开启 resizable：默认 560×600 且高度生效，渲染右/下/右下三个缩放手柄', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([]))
    openStrategyConsole('stg_alpha')
    mountHost()
    await nextTick()
    await flushPromises()

    const dialog = document.querySelector<HTMLElement>('[data-test="floating-window"]')!
    expect(dialog.style.width).toBe('560px')
    expect(dialog.style.height).toBe('600px')
    expect(dialog.classList.contains('is-resizable')).toBe(true)
    expect(document.querySelector('[data-test="floating-window-resize-right"]')).not.toBeNull()
    expect(document.querySelector('[data-test="floating-window-resize-bottom"]')).not.toBeNull()
    expect(document.querySelector('[data-test="floating-window-resize-corner"]')).not.toBeNull()
  })

  it('默认高度夹 min(600, 视口高−48)：视口高 600 时高度 552px', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([]))
    Object.defineProperty(window, 'innerHeight', { value: 600, configurable: true, writable: true })
    openStrategyConsole('stg_alpha')
    mountHost()
    await nextTick()
    await flushPromises()

    const dialog = document.querySelector<HTMLElement>('[data-test="floating-window"]')!
    expect(dialog.style.width).toBe('560px')
    expect(dialog.style.height).toBe('552px')
  })

  it('尺寸按 dzstrategyconsole scope + 档位记忆，重新打开恢复，不写下单板 dzfloating 键', async () => {
    vi.mocked(strategiesApi.consoleIo).mockResolvedValue(available([]))
    openStrategyConsole('stg_alpha')
    const first = mountHost()
    await nextTick()
    await flushPromises()

    const right = document.querySelector<HTMLElement>('[data-test="floating-window-resize-right"]')!
    right.dispatchEvent(new KeyboardEvent('keydown', {
      key: 'ArrowRight', shiftKey: true, bubbles: true,
    }))
    const bottom = document.querySelector<HTMLElement>('[data-test="floating-window-resize-bottom"]')!
    bottom.dispatchEvent(new KeyboardEvent('keydown', {
      key: 'ArrowDown', shiftKey: true, bubbles: true,
    }))
    await nextTick()
    expect(document.querySelector<HTMLElement>('[data-test="floating-window"]')!.style.width).toBe('610px')
    expect(document.querySelector<HTMLElement>('[data-test="floating-window"]')!.style.height).toBe('650px')

    const keys = localStorageKeys()
    expect(keys.some(key => key.startsWith(`${STRATEGY_CONSOLE_STORAGE_SCOPE}:size:`))).toBe(true)
    expect(keys.some(key => key.startsWith('dzfloating:size:'))).toBe(false)
    expect(parseStoredSize(localStorage.getItem(sizeKeyFor('xl', STRATEGY_CONSOLE_STORAGE_SCOPE)))).toEqual({
      width: 610,
      height: 650,
    })

    // 卸载宿主再重新打开（模拟关闭后重开控制台）：从本机记忆恢复尺寸
    first.unmount()
    const index = wrappers.indexOf(first)
    if (index >= 0) wrappers.splice(index, 1)
    mountHost()
    await nextTick()
    await flushPromises()
    const reopened = document.querySelector<HTMLElement>('[data-test="floating-window"]')!
    expect(reopened.style.width).toBe('610px')
    expect(reopened.style.height).toBe('650px')
  })
})
