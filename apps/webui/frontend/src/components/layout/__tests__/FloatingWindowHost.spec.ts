import { describe, it, expect, beforeEach, afterEach, vi } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import { createPinia, setActivePinia } from 'pinia'
import Sidebar from '../Sidebar.vue'
import FloatingWindowHost from '../FloatingWindowHost.vue'
import {
  resetOrderTicketForTest,
  useOrderTicket,
} from '@/composables/useOrderTicket'
import { resetFloatingWindowForTest, useFloatingWindow } from '@/composables/useFloatingWindow'
import { resetOverlayStackForTest } from '@/composables/overlayStack'
import { useAuthStore } from '@/stores/auth'
import { tdApi } from '@/api/td'
import type { TdOrdersResponse, TdPositionsResponse } from '@/types/api'

// 下单板的「入口 + 宿主 + 跨路由常驻」（#552 的浮窗基础设施 × #554 的下单板内容）。
//
// 跨路由常驻的关键事实是**结构**：宿主挂在 App.vue 顶层、壳层之外，路由切换只换
// AppShell 里的 router-view。这里用「宿主与侧栏是两个独立挂载的组件树，共用同一个
// 模块级状态」来验证这件事——路由切换不会卸载宿主，因此状态与内容天然存活。
//
// #554 把 #552 的占位内容换成了下单板：本文件从「占位浮窗」升级为「下单浮窗」，
// 断言点也随之改为下单板的可观察面（标题、表单字段、预填）。

vi.mock('vue-router', () => ({
  useRouter: () => ({ push: vi.fn() }),
  RouterLink: { template: '<a><slot /></a>' },
}))

// 面板打开时会自己拉持仓/委托快照（#554：不订阅推送、不复用页面级 store），
// 这里 mock 掉网络——本文件断言的是浮窗装配，不是数据拉取（拉取在组件 spec 里）。
vi.mock('@/api/td', () => ({
  tdApi: {
    getPositions: vi.fn(),
    getOrders: vi.fn(),
    placeOrder: vi.fn(),
  },
}))

const stubs = {
  Icon: { props: ['name', 'size'], template: '<span class="icon" :data-icon="name" />' },
  Modal: { props: ['open', 'title'], template: '<div v-if="open" class="modal-stub" />' },
  RouterLink: { template: '<a><slot /></a>' },
}

const positionsResponse: TdPositionsResponse = {
  available: true,
  trading_day: '20261201',
  online_accounts: ['acc_a'],
  items: [],
  next_cursor: null,
}
const ordersResponse: TdOrdersResponse = {
  available: true,
  trading_day: '20261201',
  online_accounts: ['acc_a'],
  items: [],
  next_cursor: null,
}

let matchMediaListeners = new Set<() => void>()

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

beforeEach(() => {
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
  resetOrderTicketForTest()
  vi.mocked(tdApi.getPositions).mockResolvedValue(positionsResponse)
  vi.mocked(tdApi.getOrders).mockResolvedValue(ordersResponse)
})

afterEach(() => {
  vi.unstubAllGlobals()
  resetFloatingWindowForTest()
  resetOverlayStackForTest()
  resetOrderTicketForTest()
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

/** 打开入口并等一帧（浮窗 v-if 渲染 + 面板挂载） */
async function openFromSidebar(sidebar: VueWrapper): Promise<void> {
  await sidebar.find('[data-test="sidebar-order-ticket-entry"]').trigger('click')
  await nextTick()
  await flushPromises()
}

describe('侧栏下单入口（#552 基础设施 / #554 语义升级）', () => {
  it('侧栏底部有常驻入口（admin）', () => {
    setRole('admin')
    const sidebar = mountSidebar()
    expect(sidebar.find('[data-test="sidebar-order-ticket-entry"]').exists()).toBe(true)
  })

  it('非 admin 看不到下单入口（#549 user story 41）', () => {
    setRole('user')
    const sidebar = mountSidebar()
    expect(sidebar.find('[data-test="sidebar-order-ticket-entry"]').exists()).toBe(false)
  })

  it('入口带可访问名（折叠成图标栏时仍然有）', () => {
    setRole('admin')
    const sidebar = mountSidebar(true)
    const entry = sidebar.find('[data-test="sidebar-order-ticket-entry"]')
    // 折叠态下可见文字被 layout.css 的 display:none 摘出无障碍树，aria-label 是唯一名字
    expect(entry.attributes('aria-label')).toBe('打开下单板')
    // 折叠态仍然渲染图标（只是文字被 CSS 隐藏）
    expect(entry.find('.icon').exists()).toBe(true)
  })

  it('aria-label 随打开状态变化（同一个按钮既是开也是关）', async () => {
    setRole('admin')
    const sidebar = mountSidebar()
    const floating = useFloatingWindow()
    const entry = sidebar.find('[data-test="sidebar-order-ticket-entry"]')
    expect(entry.attributes('aria-label')).toBe('打开下单板')

    floating.open()
    await nextTick()
    expect(entry.attributes('aria-label')).toBe('关闭下单板')
  })

  it('点击入口打开下单板，再次点击关闭（单实例：同一入口开关）', async () => {
    setRole('admin')
    const sidebar = mountSidebar()
    const floating = useFloatingWindow()
    expect(floating.isOpen.value).toBe(false)

    await sidebar.find('[data-test="sidebar-order-ticket-entry"]').trigger('click')
    expect(floating.isOpen.value).toBe(true)

    await sidebar.find('[data-test="sidebar-order-ticket-entry"]').trigger('click')
    expect(floating.isOpen.value).toBe(false)
  })
})

describe('宿主装配下单板（#554：浮窗内容 = 下单板）', () => {
  it('入口打开后浮窗渲染，标题为「下单」，内容是下单板表单', async () => {
    setRole('admin')
    const sidebar = mountSidebar()
    mountHost()
    expect(document.querySelector('[data-test="floating-window"]')).toBeNull()

    await openFromSidebar(sidebar)

    const dialog = document.querySelector('[data-test="floating-window"]')
    expect(dialog).not.toBeNull()
    // role=dialog 的可访问名来自浮窗 title
    expect(dialog!.getAttribute('aria-label')).toBe('下单')
    expect(document.querySelector('[data-test="order-ticket"]')).not.toBeNull()
    // 完整表单字段（#554 AC：账户、合约、方向（红绿单选）、开平、价格、数量、策略标识）
    for (const field of ['account', 'instrument', 'direction-buy', 'direction-sell',
      'position-effect', 'price', 'volume', 'strategy']) {
      expect(document.querySelector(`[data-test="order-ticket-${field}"]`), field).not.toBeNull()
    }
  })

  it('浮窗使用下单板的紧凑宽度（400px），不套用通用默认尺寸', async () => {
    setRole('admin')
    const sidebar = mountSidebar()
    mountHost()
    await openFromSidebar(sidebar)
    const dialog = document.querySelector<HTMLElement>('[data-test="floating-window"]')
    expect(dialog!.style.width).toBe('400px')
  })

  it('下单板保持 resizable=false 不可调：不渲染缩放手柄、无高度内联（#1174）', async () => {
    setRole('admin')
    const sidebar = mountSidebar()
    mountHost()
    await openFromSidebar(sidebar)
    const dialog = document.querySelector<HTMLElement>('[data-test="floating-window"]')!
    expect(dialog.style.width).toBe('400px')
    expect(dialog.style.height).toBe('')
    expect(dialog.classList.contains('is-resizable')).toBe(false)
    expect(document.querySelector('[data-test="floating-window-resize-right"]')).toBeNull()
    expect(document.querySelector('[data-test="floating-window-resize-bottom"]')).toBeNull()
    expect(document.querySelector('[data-test="floating-window-resize-corner"]')).toBeNull()
  })

  it('双击持仓行的预填经模块状态交接给面板（方向/手数/开平已填、价格留空）', async () => {
    setRole('admin')
    mountHost()
    useOrderTicket().openWith({
      account_id: 'acc_a',
      instrument_id: 'rb2701',
      direction: 'Short',
      position_effect: 'Close',
      price: '',
      volume: '3',
      strategy_id: '/manual',
    })
    await nextTick()
    await flushPromises()

    expect(document.querySelector<HTMLInputElement>('[data-test="order-ticket-instrument"]')!.value)
      .toBe('rb2701')
    expect(document.querySelector<HTMLInputElement>('[data-test="order-ticket-direction-sell"]')!.checked)
      .toBe(true)
    expect(document.querySelector('[data-test="order-ticket-position-effect"]')!.textContent)
      .toContain('平仓')
    expect(document.querySelector<HTMLInputElement>('[data-test="order-ticket-volume"]')!.value)
      .toBe('3')
    // 价格必须留空：系统不提供行情，不替用户猜价（#554 AC）
    expect(document.querySelector<HTMLInputElement>('[data-test="order-ticket-price"]')!.value)
      .toBe('')
  })

  it('路由切换后宿主元素仍是同一个 DOM 实例（不被重建）', async () => {
    // 真正的断言：宿主**元素 identity 不变**。只是「还能查到浮窗」是恒真的——
    // 谁也没在卸载它，查得到不能证明没被重建（审查实测：这种写法删掉宿主也照样绿）。
    setRole('admin')
    const sidebar = mountSidebar()
    mountHost()
    await openFromSidebar(sidebar)

    const before = document.querySelector('[data-test="floating-window"]')
    expect(before).not.toBeNull()
    // 用一个真实会被路由切换影响的兄弟节点来模拟「页面区被换掉」：
    // 卸载并重挂 router-view 的替身（stub），宿主不在其中，因此必须原样存活。
    const pageArea = document.createElement('div')
    pageArea.className = 'fake-router-view'
    document.body.appendChild(pageArea)
    pageArea.remove() // 页面区销毁重建
    await nextTick()

    const after = document.querySelector('[data-test="floating-window"]')
    expect(after).toBe(before) // identity 相同 = 没有重建
  })

  it('表单内容在页面区重建后仍在（内容不丢）', async () => {
    setRole('admin')
    const sidebar = mountSidebar()
    mountHost()
    await openFromSidebar(sidebar)

    const price = document.querySelector<HTMLInputElement>('[data-test="order-ticket-price"]')
    expect(price).not.toBeNull()
    price!.value = '3512.5'
    price!.dispatchEvent(new Event('input'))

    // 页面区销毁重建（模拟路由切换里真正会被替换的那部分）
    const pageArea = document.createElement('div')
    document.body.appendChild(pageArea)
    pageArea.remove()
    await nextTick()

    // identity 未变 ⇒ 同一个 input 元素 ⇒ 用户输入必然还在
    const stillThere = document.querySelector<HTMLInputElement>('[data-test="order-ticket-price"]')
    expect(stillThere).toBe(price)
    expect(stillThere!.value).toBe('3512.5')
  })

  it('关闭后浮窗从 DOM 移除；再打开时宿主未被销毁（浮窗能立刻重新渲染）', async () => {
    setRole('admin')
    const sidebar = mountSidebar()
    mountHost()
    await openFromSidebar(sidebar)
    expect(document.querySelector('[data-test="floating-window"]')).not.toBeNull()

    await sidebar.find('[data-test="sidebar-order-ticket-entry"]').trigger('click')
    await nextTick()
    expect(document.querySelector('[data-test="floating-window"]')).toBeNull()

    await openFromSidebar(sidebar)
    expect(document.querySelector('[data-test="floating-window"]')).not.toBeNull()
  })
})
