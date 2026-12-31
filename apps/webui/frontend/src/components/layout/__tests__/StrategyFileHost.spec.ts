// 策略文件工作区独立宿主（#1313，契约 rest §2.14 / §4；ADR 0099）：
// App 顶层常驻（AppShell 之外、跨路由不重建）、管理员打开 / 标题含策略 ID / 关闭清空、
// 单实例切换重置、非管理员不渲染不请求、独立位置/尺寸/最大化记忆按用户 scope
// （dzstrategyfiles:<user>；不写 dzstrategyconsole / dzfloating）、不同用户隔离、
// 默认 880×640 / 最小 480×360 / 最大化记忆重开恢复。
import { describe, it, expect, beforeEach, afterEach, vi } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import { createPinia, setActivePinia } from 'pinia'
import { readFileSync } from 'node:fs'
import { join } from 'node:path'
import StrategyFileHost from '../StrategyFileHost.vue'
import App from '@/App.vue'
import {
  closeStrategyFileWorkspace,
  openStrategyFileWorkspace,
  resetStrategyFileWorkspaceForTest,
  strategyFileStorageScope,
  useStrategyFileWorkspace,
} from '@/composables/useStrategyFileWorkspace'
import {
  maximizedKeyFor,
  parseStoredSize,
  sizeKeyFor,
} from '@/composables/floatingWindow'
import { resetFloatingWindowForTest } from '@/composables/useFloatingWindow'
import { resetOrderTicketForTest } from '@/composables/useOrderTicket'
import { resetOverlayStackForTest } from '@/composables/overlayStack'
import { resetStrategyConsoleForTest } from '@/composables/useStrategyConsole'
import { strategiesApi } from '@/api/strategies'
import { useAuthStore } from '@/stores/auth'
import type {
  StrategyWorkspaceContentResponse,
  StrategyWorkspaceEntry,
  StrategyWorkspaceListResponse,
  StrategyWorkspaceStatResponse,
} from '@/types/api'

const routeState = vi.hoisted(() => ({
  current: null as null | { meta: { public: boolean } },
}))

vi.mock('vue-router', async () => {
  const { reactive } = await import('vue')
  routeState.current = reactive({ meta: { public: false } })
  return { useRoute: () => routeState.current }
})

vi.mock('@/api/strategies', () => ({
  strategiesApi: {
    files: vi.fn(),
    filesStat: vi.fn(),
    filesContent: vi.fn(),
    filesDownload: vi.fn(),
    fileStat: vi.fn(),
    file: vi.fn(),
    fileDownload: vi.fn(),
    logs: vi.fn(),
    logContent: vi.fn(),
    logsDownload: vi.fn(),
  },
}))

vi.mock('@/composables/wsClient', () => ({
  useWebSocket: () => ({
    connectionState: { value: 'disconnected' },
    lastError: { value: null },
    connect: vi.fn(),
    disconnect: vi.fn(),
  }),
  registerHandler: vi.fn(),
  unregisterHandler: vi.fn(),
}))

vi.mock('@/api/notifications', () => ({
  notificationsApi: { list: vi.fn().mockResolvedValue([]) },
}))

vi.mock('@/api/auth', () => ({
  authApi: {
    ackDefaultPassword: vi.fn(),
    logout: vi.fn().mockResolvedValue(undefined),
  },
}))

vi.mock('@/components/strategy/StrategyCodeViewer.vue', () => ({
  __esModule: true,
  default: {
    name: 'StrategyCodeViewer',
    props: ['content', 'language', 'ariaLabel'],
    template: '<pre data-test="strategy-code-viewer" :data-language="language">{{ content }}</pre>',
  },
}))

function makeEntry(overrides: Partial<StrategyWorkspaceEntry> = {}): StrategyWorkspaceEntry {
  return {
    name: 'strategy.py',
    path: 'strategy.py',
    type: 'file',
    size: 2048,
    mtime: '2026-12-20T10:00:00Z',
    text: true,
    binary: false,
    ...overrides,
  }
}

function makeStat(overrides: Partial<StrategyWorkspaceStatResponse> = {}): StrategyWorkspaceStatResponse {
  return {
    name: 'strategy.py',
    path: 'strategy.py',
    type: 'file',
    size: 2048,
    mtime: '2026-12-20T10:00:00Z',
    text: true,
    binary: false,
    etag: 'etag-1',
    encoding: 'utf-8',
    line_ending: 'lf',
    ...overrides,
  }
}

function makeContent(overrides: Partial<StrategyWorkspaceContentResponse> = {}): StrategyWorkspaceContentResponse {
  return {
    content: 'print("hi")\n',
    mode: 'full',
    offset: 0,
    length: 13,
    size: 13,
    truncated: false,
    etag: 'etag-1',
    encoding: 'utf-8',
    line_ending: 'lf',
    ...overrides,
  }
}

function listResp(id: string): StrategyWorkspaceListResponse {
  const name = `${id}.py`
  return {
    path: '',
    state: 'read_only',
    shortcuts: [],
    entries: [makeEntry({ name, path: name })],
  }
}

function setUser(role: 'admin' | 'user', id = 1): void {
  useAuthStore().user = {
    id,
    username: `${role}${id}`,
    display_name: `${role}${id}`,
    email: `${role}${id}@x.com`,
    role,
    status: 'online',
    created_at: '2026-08-01',
  }
}

let wrappers: VueWrapper[] = []

async function settle(): Promise<void> {
  await flushPromises()
  await nextTick()
  await flushPromises()
}

function mountHost(): VueWrapper {
  const w = mount(StrategyFileHost, { attachTo: document.body })
  wrappers.push(w)
  return w
}

function unmountOne(w: VueWrapper): void {
  w.unmount()
  const index = wrappers.indexOf(w)
  if (index >= 0) wrappers.splice(index, 1)
}

function localStorageKeys(): string[] {
  const keys: string[] = []
  for (let i = 0; i < localStorage.length; i += 1) {
    const key = localStorage.key(i)
    if (key) keys.push(key)
  }
  return keys
}

const appStubs = {
  AppShell: { template: '<div class="shell-stub"><slot /></div>' },
  ToastContainer: { template: '<div class="toast-stub" />' },
  FloatingWindowHost: { template: '<div class="floating-host-stub" />' },
  StrategyConsoleHost: { template: '<div class="strategy-console-host-stub" />' },
  ChangePasswordModal: { props: ['open', 'forced'], template: '<div class="chpwd-stub" />' },
  Icon: { props: ['name', 'size'], template: '<span class="icon" />' },
  RouterView: { template: '<div class="route-stub" />' },
}

beforeEach(() => {
  setActivePinia(createPinia())
  vi.clearAllMocks()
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
  resetStrategyFileWorkspaceForTest()
  resetStrategyConsoleForTest()
  resetFloatingWindowForTest()
  resetOrderTicketForTest()
  resetOverlayStackForTest()
  setUser('admin', 1)

  vi.mocked(strategiesApi.files).mockImplementation(async (id) => listResp(id))
  vi.mocked(strategiesApi.filesStat).mockImplementation(async (_id, path) => makeStat({
    name: path.slice(path.lastIndexOf('/') + 1),
    path,
  }))
  vi.mocked(strategiesApi.filesContent).mockResolvedValue(makeContent())
  vi.mocked(strategiesApi.filesDownload).mockResolvedValue(new Blob(['bytes']))
  vi.mocked(strategiesApi.fileStat).mockResolvedValue(makeStat({ name: 'strategy.py', path: '' }))
  vi.mocked(strategiesApi.file).mockResolvedValue({ content: 'print("hi")\n', truncated: false })
  vi.mocked(strategiesApi.fileDownload).mockResolvedValue(new Blob(['bytes']))
  vi.mocked(strategiesApi.logs).mockResolvedValue({ items: [] })
  vi.mocked(strategiesApi.logContent).mockResolvedValue({ content: '', truncated: false })
  vi.mocked(strategiesApi.logsDownload).mockResolvedValue(new Blob(['bytes']))
})

afterEach(() => {
  while (wrappers.length) wrappers.pop()!.unmount()
  wrappers = []
  vi.unstubAllGlobals()
  resetStrategyFileWorkspaceForTest()
  resetStrategyConsoleForTest()
  resetFloatingWindowForTest()
  resetOrderTicketForTest()
  resetOverlayStackForTest()
  localStorage.clear()
  document.body.innerHTML = ''
  if (routeState.current) routeState.current.meta.public = false
})

describe('StrategyFileHost · 装配、标题与单实例（#1313）', () => {
  it('管理员打开：FloatingWindow role=dialog 可访问名含策略 ID + 工作区渲染并拉根目录；默认 880×640、可调、可最大化', async () => {
    openStrategyFileWorkspace('stg_alpha')
    mountHost()
    await settle()

    const dialog = document.querySelector<HTMLElement>('[data-test="floating-window"]')
    expect(dialog).not.toBeNull()
    expect(dialog!.getAttribute('role')).toBe('dialog')
    expect(dialog!.getAttribute('aria-label')).toBe('策略文件工作区 · stg_alpha')
    expect(dialog!.querySelector('.ds-floating-window__title')!.textContent).toContain('stg_alpha')
    expect(dialog!.style.width).toBe('880px')
    expect(dialog!.style.height).toBe('640px')
    expect(dialog!.classList.contains('is-resizable')).toBe(true)
    expect(document.querySelector('[data-test="floating-window-resize-right"]')).not.toBeNull()
    expect(document.querySelector('[data-test="floating-window-resize-bottom"]')).not.toBeNull()
    expect(document.querySelector('[data-test="floating-window-resize-corner"]')).not.toBeNull()
    const maximize = document.querySelector<HTMLElement>('[data-test="floating-window-maximize"]')
    expect(maximize).not.toBeNull()
    expect(maximize!.getAttribute('aria-label')).toBe('最大化浮窗')

    const workspace = document.querySelector<HTMLElement>('[data-test="strategy-file-workspace"]')
    expect(workspace).not.toBeNull()
    expect(workspace!.getAttribute('data-strategy-id')).toBe('stg_alpha')
    expect(strategiesApi.files).toHaveBeenCalledWith('stg_alpha', { path: '', showHidden: false })
    expect(document.querySelector('[data-test="strategy-file-entry-name"]')!.textContent!.trim())
      .toBe('stg_alpha.py')
  })

  it('关闭浮窗：清空目标并卸载工作区（非管理员 / 未打开时不请求）', async () => {
    openStrategyFileWorkspace('stg_alpha')
    mountHost()
    await settle()
    expect(document.querySelector('[data-test="floating-window"]')).not.toBeNull()

    document.querySelector<HTMLElement>('[data-test="floating-window-close"]')!.click()
    await settle()
    expect(useStrategyFileWorkspace().targetStrategyId.value).toBeNull()
    expect(useStrategyFileWorkspace().isOpen.value).toBe(false)
    expect(document.querySelector('[data-test="floating-window"]')).toBeNull()
    expect(document.querySelector('[data-test="strategy-file-workspace"]')).toBeNull()
    // 关闭后不再有工作区请求
    expect(strategiesApi.files).toHaveBeenCalledTimes(1)
  })

  it('打开另一策略：覆盖目标（单实例），标题切换、工作区重挂载重置标签并拉新策略根目录', async () => {
    openStrategyFileWorkspace('stg_alpha')
    mountHost()
    await settle()
    document.querySelector<HTMLElement>(
      '[data-test="strategy-file-tree-file"][data-entry-path="stg_alpha.py"]',
    )!.click()
    await settle()
    expect(document.querySelectorAll('[data-test="strategy-file-tab"]')).toHaveLength(1)

    openStrategyFileWorkspace('stg_beta')
    await settle()
    expect(document.querySelector('[data-test="floating-window"]')!.getAttribute('aria-label'))
      .toBe('策略文件工作区 · stg_beta')
    expect(document.querySelector('[data-test="strategy-file-workspace"]')!.getAttribute('data-strategy-id'))
      .toBe('stg_beta')
    expect(strategiesApi.files).toHaveBeenCalledWith('stg_beta', { path: '', showHidden: false })
    expect(document.querySelectorAll('[data-test="strategy-file-tab"]')).toHaveLength(0)
    expect(document.querySelector('[data-test="strategy-file-empty"]')).not.toBeNull()
    expect(document.querySelector('[data-test="strategy-file-entry-name"]')!.textContent!.trim())
      .toBe('stg_beta.py')
    expect(document.querySelector('[data-test="strategy-file-entry-name"]')!.textContent)
      .not.toContain('stg_alpha')
  })
})

describe('StrategyFileHost · 权限（#1313，契约 rest §2.14）', () => {
  it('非管理员不展示浮窗、不渲染工作区、不请求文件；即使目标被直接写入', async () => {
    setUser('user', 2)
    openStrategyFileWorkspace('stg_alpha')
    mountHost()
    await settle()

    expect(document.querySelector('[data-test="floating-window"]')).toBeNull()
    expect(document.querySelector('[data-test="strategy-file-workspace"]')).toBeNull()
    expect(document.querySelector('[data-test="floating-window-maximize"]')).toBeNull()
    expect(strategiesApi.files).not.toHaveBeenCalled()
    // 状态模块本身仍记录入口目标（留给权限恢复后的管理员 / 测试断言）
    expect(useStrategyFileWorkspace().targetStrategyId.value).toBe('stg_alpha')
  })

  it('非管理员即使管理员目标残留也不渲染；管理员渲染（角色切换后生效）', async () => {
    setUser('user', 2)
    openStrategyFileWorkspace('stg_alpha')
    mountHost()
    await settle()
    expect(document.querySelector('[data-test="floating-window"]')).toBeNull()

    setUser('admin', 2)
    await settle()
    expect(document.querySelector('[data-test="floating-window"]')).not.toBeNull()
    expect(strategiesApi.files).toHaveBeenCalledWith('stg_alpha', { path: '', showHidden: false })
  })
})

describe('StrategyFileHost · 位置 / 尺寸 / 最大化按用户记忆（#1313）', () => {
  it('位置与尺寸写入 dzstrategyfiles:<user>:<tier> / :size:<tier>，重开恢复，不写 dzstrategyconsole / dzfloating', async () => {
    openStrategyFileWorkspace('stg_alpha')
    const first = mountHost()
    await settle()

    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    handle.focus()
    handle.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowLeft', bubbles: true }))
    await nextTick()
    const movedLeft = document.querySelector<HTMLElement>('[data-test="floating-window"]')!.style.left

    const right = document.querySelector<HTMLElement>('[data-test="floating-window-resize-right"]')!
    right.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowRight', shiftKey: true, bubbles: true }))
    const bottom = document.querySelector<HTMLElement>('[data-test="floating-window-resize-bottom"]')!
    bottom.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowDown', shiftKey: true, bubbles: true }))
    await nextTick()
    const dialog = document.querySelector<HTMLElement>('[data-test="floating-window"]')!
    expect(dialog.style.width).toBe('930px')
    expect(dialog.style.height).toBe('690px')

    const scope = strategyFileStorageScope(1)
    expect(scope).toBe('dzstrategyfiles:1')
    expect(parseStoredSize(localStorage.getItem(sizeKeyFor('xl', scope)))).toEqual({
      width: 930,
      height: 690,
    })
    const keys = localStorageKeys()
    expect(keys.some(key => key.startsWith(`${scope}:size:`))).toBe(true)
    expect(keys.some(key => key.startsWith(`${scope}:xl`) || key === `${scope}:xl`)).toBe(true)
    expect(keys.some(key => key.startsWith('dzstrategyconsole'))).toBe(false)
    expect(keys.some(key => key.startsWith('dzfloating'))).toBe(false)

    unmountOne(first)
    mountHost()
    await settle()
    const reopened = document.querySelector<HTMLElement>('[data-test="floating-window"]')!
    expect(reopened.style.width).toBe('930px')
    expect(reopened.style.height).toBe('690px')
    expect(reopened.style.left).toBe(movedLeft)
  })

  it('最大化 / 还原：is-maximized + data-maximized + aria-label 切换；写入 :maximized:<tier> 并在重开时恢复', async () => {
    openStrategyFileWorkspace('stg_alpha')
    const first = mountHost()
    await settle()
    const scope = 'dzstrategyfiles:1'
    const maxKey = maximizedKeyFor('xl', scope)

    const maximize = document.querySelector<HTMLElement>('[data-test="floating-window-maximize"]')!
    expect(maximize.getAttribute('aria-label')).toBe('最大化浮窗')
    maximize.click()
    await nextTick()
    const dialog = document.querySelector<HTMLElement>('[data-test="floating-window"]')!
    expect(dialog.classList.contains('is-maximized')).toBe(true)
    expect(dialog.getAttribute('data-maximized')).toBe('true')
    expect(maximize.getAttribute('aria-label')).toBe('还原浮窗')
    expect(localStorage.getItem(maxKey)).toBe('1')

    unmountOne(first)
    mountHost()
    await settle()
    const reopened = document.querySelector<HTMLElement>('[data-test="floating-window"]')!
    expect(reopened.classList.contains('is-maximized')).toBe(true)
    expect(reopened.getAttribute('data-maximized')).toBe('true')
    const reopenBtn = document.querySelector<HTMLElement>('[data-test="floating-window-maximize"]')!
    expect(reopenBtn.getAttribute('aria-label')).toBe('还原浮窗')

    reopenBtn.click()
    await nextTick()
    expect(reopened.classList.contains('is-maximized')).toBe(false)
    expect(reopened.getAttribute('data-maximized')).toBeNull()
    expect(reopenBtn.getAttribute('aria-label')).toBe('最大化浮窗')
    expect(localStorage.getItem(maxKey)).toBe('0')
  })

  it('默认高度夹 min(640, 视口高−48)；缩放下限 480×360 生效', async () => {
    Object.defineProperty(window, 'innerHeight', { value: 600, configurable: true, writable: true })
    openStrategyFileWorkspace('stg_alpha')
    mountHost()
    await settle()
    const dialog = document.querySelector<HTMLElement>('[data-test="floating-window"]')!
    expect(dialog.style.width).toBe('880px')
    expect(dialog.style.height).toBe('552px')

    const right = document.querySelector<HTMLElement>('[data-test="floating-window-resize-right"]')!
    for (let i = 0; i < 9; i += 1) {
      right.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowLeft', shiftKey: true, bubbles: true }))
    }
    const bottom = document.querySelector<HTMLElement>('[data-test="floating-window-resize-bottom"]')!
    for (let i = 0; i < 6; i += 1) {
      bottom.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowUp', shiftKey: true, bubbles: true }))
    }
    await nextTick()
    expect(dialog.style.width).toBe('480px')
    expect(dialog.style.height).toBe('360px')
  })

  it('不同用户隔离：user 1 的记忆不被 user 2 读取 / 覆盖；user 2 重新打开走默认尺寸', async () => {
    setUser('admin', 1)
    openStrategyFileWorkspace('stg_alpha')
    const first = mountHost()
    await settle()
    const right = document.querySelector<HTMLElement>('[data-test="floating-window-resize-right"]')!
    right.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowRight', shiftKey: true, bubbles: true }))
    right.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowRight', shiftKey: true, bubbles: true }))
    await nextTick()
    expect(document.querySelector<HTMLElement>('[data-test="floating-window"]')!.style.width).toBe('980px')
    const user1Scope = strategyFileStorageScope(1)
    expect(parseStoredSize(localStorage.getItem(sizeKeyFor('xl', user1Scope))))
      .toEqual({ width: 980, height: 640 })
    unmountOne(first)

    setUser('admin', 2)
    openStrategyFileWorkspace('stg_alpha')
    mountHost()
    await settle()
    const asUser2 = document.querySelector<HTMLElement>('[data-test="floating-window"]')!
    expect(asUser2.style.width).toBe('880px')
    expect(asUser2.style.height).toBe('640px')

    const right2 = document.querySelector<HTMLElement>('[data-test="floating-window-resize-right"]')!
    right2.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowRight', shiftKey: true, bubbles: true }))
    await nextTick()
    expect(asUser2.style.width).toBe('930px')
    const user2Scope = strategyFileStorageScope(2)
    expect(parseStoredSize(localStorage.getItem(sizeKeyFor('xl', user2Scope))))
      .toEqual({ width: 930, height: 640 })
    expect(parseStoredSize(localStorage.getItem(sizeKeyFor('xl', user1Scope))))
      .toEqual({ width: 980, height: 640 })
    expect(localStorageKeys().some(key => key.startsWith('dzfloating'))).toBe(false)
  })
})

describe('StrategyFileHost · App 顶层挂载与跨路由常驻（#1313）', () => {
  it('App 顶层宿主跨路由不重建：路由切换后同一浮窗 / 工作区节点仍在（AppShell 之外）', async () => {
    openStrategyFileWorkspace('stg_alpha')
    const app = mount(App, { global: { stubs: appStubs }, attachTo: document.body })
    wrappers.push(app)
    await settle()

    const floatingBefore = document.querySelector<HTMLElement>('[data-test="floating-window"]')
    const workspaceBefore = document.querySelector<HTMLElement>('[data-test="strategy-file-workspace"]')
    expect(floatingBefore).not.toBeNull()
    expect(workspaceBefore).not.toBeNull()
    expect(document.querySelector('.shell-stub')).not.toBeNull()
    expect(strategiesApi.files).toHaveBeenCalledWith('stg_alpha', { path: '', showHidden: false })

    routeState.current!.meta.public = true
    await settle()
    expect(document.querySelector('.shell-stub')).toBeNull()
    // 同一 DOM 节点（未卸载重建）：跨路由常驻
    expect(document.querySelector('[data-test="floating-window"]')).toBe(floatingBefore)
    expect(document.querySelector('[data-test="strategy-file-workspace"]')).toBe(workspaceBefore)
    expect(strategiesApi.files).toHaveBeenCalledTimes(1)

    closeStrategyFileWorkspace()
    await settle()
    expect(document.querySelector('[data-test="floating-window"]')).toBeNull()
    expect(document.querySelector('[data-test="strategy-file-workspace"]')).toBeNull()
  })

  it('源码护栏：App.vue 中 StrategyFileHost 在 AppShell 之外、StrategyConsoleHost 之后、ToastContainer 之前', () => {
    const source = readFileSync(join(__dirname, '..', '..', '..', 'App.vue'), 'utf8')
    const shellOpen = source.indexOf('<AppShell')
    const shellClose = source.indexOf('</AppShell>')
    const fileHost = source.indexOf('<StrategyFileHost')
    const consoleHost = source.indexOf('<StrategyConsoleHost')
    const toast = source.indexOf('<ToastContainer')
    expect(shellOpen).toBeGreaterThan(-1)
    expect(shellClose).toBeGreaterThan(shellOpen)
    expect(consoleHost).toBeGreaterThan(-1)
    expect(fileHost).toBeGreaterThan(consoleHost)
    expect(toast).toBeGreaterThan(fileHost)
    expect(fileHost > shellClose || fileHost < shellOpen).toBe(true)
  })
})
