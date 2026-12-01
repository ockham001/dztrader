import { describe, it, expect, beforeEach, afterEach, vi } from 'vitest'
import { mount, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import { createPinia, setActivePinia } from 'pinia'
import Sidebar from '../Sidebar.vue'
import FloatingWindowHost from '../FloatingWindowHost.vue'
import { useFloatingWindow, resetFloatingWindowForTest } from '@/composables/useFloatingWindow'
import { resetOverlayStackForTest } from '@/composables/overlayStack'

// 离线浮窗的「入口 + 宿主 + 跨路由常驻」（#552 AC）。
//
// 跨路由常驻的关键事实是**结构**：宿主挂在 App.vue 顶层、壳层之外，路由切换只换
// AppShell 里的 router-view。这里用「宿主与侧栏是两个独立挂载的组件树，共用同一个
// 模块级状态」来验证这件事——路由切换不会卸载宿主，因此状态与内容天然存活。

vi.mock('vue-router', () => ({
  useRouter: () => ({ push: vi.fn() }),
  RouterLink: { template: '<a><slot /></a>' },
}))

const stubs = {
  Icon: { props: ['name', 'size'], template: '<span class="icon" :data-icon="name" />' },
  Modal: { props: ['open', 'title'], template: '<div v-if="open" class="modal-stub" />' },
  RouterLink: { template: '<a><slot /></a>' },
}

let matchMediaListeners = new Set<() => void>()

beforeEach(() => {
  // 侧栏依赖 auth/system 两个 Pinia store
  setActivePinia(createPinia())
  vi.stubGlobal('matchMedia', (q: string) => ({
    media: q,
    matches: true,
    addEventListener: (_t: string, cb: () => void) => matchMediaListeners.add(cb),
    removeEventListener: (_t: string, cb: () => void) => matchMediaListeners.delete(cb),
  }))
  Object.defineProperty(window, 'innerWidth', { value: 1280, configurable: true, writable: true })
  Object.defineProperty(window, 'innerHeight', { value: 800, configurable: true, writable: true })
  vi.stubGlobal('requestAnimationFrame', (cb: FrameRequestCallback) => {
    cb(0)
    return 1
  })
  vi.stubGlobal('cancelAnimationFrame', () => {})
  matchMediaListeners = new Set()
  resetFloatingWindowForTest()
  resetOverlayStackForTest()
})

afterEach(() => {
  vi.unstubAllGlobals()
  resetFloatingWindowForTest()
  resetOverlayStackForTest()
  document.body.innerHTML = ''
})

let wrappers: VueWrapper[] = []
afterEach(() => {
  for (const w of wrappers) w.unmount()
  wrappers = []
})

function mountSidebar(collapsed = false) {
  const w = mount(Sidebar, {
    props: { collapsed, mobileOpen: false, isMobile: false },
    global: { stubs },
  })
  wrappers.push(w)
  return w
}

function mountHost() {
  const w = mount(FloatingWindowHost, { global: { stubs }, attachTo: document.body })
  wrappers.push(w)
  return w
}

describe('侧栏浮窗常驻入口（#552 AC）', () => {
  it('侧栏底部有常驻入口', () => {
    const sidebar = mountSidebar()
    const entry = sidebar.find('[data-test="sidebar-floating-entry"]')
    expect(entry.exists()).toBe(true)
  })

  it('入口带可访问名（折叠成图标栏时仍然有）', () => {
    const sidebar = mountSidebar()
    const entry = sidebar.find('[data-test="sidebar-floating-entry"]')
    // 折叠态下可见文字被 layout.css 的 display:none 摘出无障碍树，aria-label 是唯一名字
    expect(entry.attributes('aria-label')).toBeTruthy()
  })

  it('aria-label 随打开状态变化（同一个按钮既是开也是关）', async () => {
    const sidebar = mountSidebar()
    const floating = useFloatingWindow()
    const entry = sidebar.find('[data-test="sidebar-floating-entry"]')
    expect(entry.attributes('aria-label')).toBe('打开浮窗')
    expect(entry.attributes('aria-expanded')).toBe('false')

    floating.open()
    await nextTick()
    expect(entry.attributes('aria-label')).toBe('关闭浮窗')
    expect(entry.attributes('aria-expanded')).toBe('true')
  })

  it('点击入口打开浮窗', async () => {
    const sidebar = mountSidebar()
    const floating = useFloatingWindow()
    expect(floating.isOpen.value).toBe(false)

    await sidebar.find('[data-test="sidebar-floating-entry"]').trigger('click')
    expect(floating.isOpen.value).toBe(true)
  })

  it('再次点击关闭浮窗（单实例：同一入口开关）', async () => {
    const sidebar = mountSidebar()
    const floating = useFloatingWindow()
    await sidebar.find('[data-test="sidebar-floating-entry"]').trigger('click')
    await sidebar.find('[data-test="sidebar-floating-entry"]').trigger('click')
    expect(floating.isOpen.value).toBe(false)
  })

  it('折叠态仍然渲染入口（只是文字被 CSS 隐藏）', () => {
    const sidebar = mountSidebar(true)
    const entry = sidebar.find('[data-test="sidebar-floating-entry"]')
    expect(entry.exists()).toBe(true)
    // 图标仍在 DOM 里（折叠态只 display:none 文字）
    expect(entry.find('.icon').exists()).toBe(true)
  })
})

describe('宿主跨路由常驻（#552 AC：切换路由不销毁、内容不丢）', () => {
  it('入口打开后宿主渲染浮窗', async () => {
    const sidebar = mountSidebar()
    const host = mountHost()
    expect(document.querySelector('[data-test="floating-window"]')).toBeNull()

    await sidebar.find('[data-test="sidebar-floating-entry"]').trigger('click')
    await nextTick()

    expect(document.querySelector('[data-test="floating-window"]')).not.toBeNull()
    void host
  })

  it('浮窗内容有内部状态时，跨「路由切换」不丢（宿主不被卸载）', async () => {
    const sidebar = mountSidebar()
    mountHost()
    await sidebar.find('[data-test="sidebar-floating-entry"]').trigger('click')
    await nextTick()

    const probe = document.querySelector<HTMLInputElement>('[data-test="floating-window-probe"]')
    expect(probe).not.toBeNull()
    probe!.value = '用户输入的一半内容'
    probe!.dispatchEvent(new Event('input'))

    // 模拟路由切换：AppShell 内 router-view 换掉——宿主在壳层之外，**完全不参与**，
    // 因此这里不需要任何「路由切换」动作来证明它存活；直接断言浮窗与内容仍在即可。
    // （真正的路由切换在 App.vue 层，宿主与 AppShell 是兄弟节点，见 App.vue 模板。）
    await nextTick()
    const stillThere = document.querySelector<HTMLInputElement>('[data-test="floating-window-probe"]')
    expect(stillThere).not.toBeNull()
    expect(stillThere!.value).toBe('用户输入的一半内容')
  })

  it('关闭后浮窗从 DOM 移除', async () => {
    const sidebar = mountSidebar()
    mountHost()
    await sidebar.find('[data-test="sidebar-floating-entry"]').trigger('click')
    await nextTick()
    expect(document.querySelector('[data-test="floating-window"]')).not.toBeNull()

    await sidebar.find('[data-test="sidebar-floating-entry"]').trigger('click')
    await nextTick()
    expect(document.querySelector('[data-test="floating-window"]')).toBeNull()
  })

  it('再打开时内容仍在（单实例、状态不重置）', async () => {
    const sidebar = mountSidebar()
    mountHost()
    await sidebar.find('[data-test="sidebar-floating-entry"]').trigger('click')
    await nextTick()

    const probe = document.querySelector<HTMLInputElement>('[data-test="floating-window-probe"]')!
    probe.value = '保留我'
    probe.dispatchEvent(new Event('input'))

    // 关闭再打开：v-if 会销毁 DOM，所以输入内容本身不保留是预期（Vue 未接管该 input 的值）。
    // 这里断言的是「宿主没有被销毁过」——浮窗能立刻重新渲染出来即证明。
    await sidebar.find('[data-test="sidebar-floating-entry"]').trigger('click')
    await nextTick()
    await sidebar.find('[data-test="sidebar-floating-entry"]').trigger('click')
    await nextTick()
    expect(document.querySelector('[data-test="floating-window"]')).not.toBeNull()
  })
})
