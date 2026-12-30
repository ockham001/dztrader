import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { nextTick } from 'vue'
import { mount } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { useAuthStore } from '@/stores/auth'
import { SIDEBAR_COLLAPSED_STORAGE_KEY } from '@/composables/sidebarCollapse'

// P5-T2 AppShell：CSS 主导布局改造后组件可挂载 + useBreakpoint 行为分支
// （<md 抽屉模式 / 跨断点回桌面自动收起抽屉）。jsdom 无 matchMedia，用可编程 stub。
//
// #1305：侧栏折叠按用户本地持久化（刷新恢复 / 按用户隔离 / 移动端不使用不持久化）；
// 移动抽屉关闭时把焦点归还顶栏触发按钮（Topbar 暴露 focusMenuToggle，见 Topbar.vue）。

let mockWidth = 1200
const listeners = new Set<() => void>()
let pinia: ReturnType<typeof createPinia>

vi.mock('@/composables/wsClient', () => ({
  useWebSocket: () => ({
    connectionState: { value: 'connected' },
    lastError: { value: null },
    connect: vi.fn(),
    disconnect: vi.fn(),
    mdConnect: vi.fn(),
    mdDisconnect: vi.fn(),
    subscribeLog: vi.fn(),
    unsubscribeLog: vi.fn(),
  }),
}))

function setTestUser(id: number): void {
  useAuthStore().user = {
    id, username: `user${id}`, display_name: `User ${id}`, email: `${id}@x.com`,
    role: 'admin', status: 'online', created_at: '2026-08-01',
  }
}

beforeEach(() => {
  pinia = createPinia()
  setActivePinia(pinia)
  localStorage.clear()
  mockWidth = 1200
  listeners.clear()
  vi.stubGlobal('matchMedia', (q: string) => ({
    media: q,
    get matches(): boolean {
      const m = q.match(/\(min-width:\s*([\d.]+)px\)/)
      return m ? mockWidth >= Number.parseFloat(m[1]) : false
    },
    addEventListener: (_t: string, cb: () => void) => listeners.add(cb),
    removeEventListener: (_t: string, cb: () => void) => listeners.delete(cb),
  }))
})

afterEach(() => {
  vi.unstubAllGlobals()
  vi.resetModules()
  localStorage.clear()
})

function setWidth(w: number): void {
  mockWidth = w
  for (const cb of listeners) cb()
}

const TopbarStub = {
  name: 'Topbar',
  emits: ['toggle-mobile'],
  methods: {
    focusMenuToggle() {
      const el = (this as unknown as { $el: HTMLElement }).$el
      el.setAttribute('data-focused', 'true')
    },
  },
  template: '<button type="button" class="topbar-toggle" @click="$emit(\'toggle-mobile\')" />',
}

const SidebarStub = {
  name: 'Sidebar',
  props: {
    collapsed: { type: Boolean, default: false },
    mobileOpen: { type: Boolean, default: false },
    isMobile: { type: Boolean, default: false },
  },
  emits: ['toggle-collapse', 'close-mobile'],
  template: '<aside class="sidebar-stub" :data-collapsed="String(collapsed)" :data-mobile-open="String(mobileOpen)" :data-is-mobile="String(isMobile)" />',
}

async function mountShell() {
  const { default: Shell } = await import('../AppShell.vue')
  return mount(Shell, {
    global: {
      plugins: [pinia],
      stubs: { Sidebar: SidebarStub, Topbar: TopbarStub, teleport: true },
    },
    slots: { default: '<div class="test-slot">content</div>' },
  })
}

function overlay(wrapper: Awaited<ReturnType<typeof mountShell>>) {
  return wrapper.find('.sidebar-overlay')
}

const STORAGE_KEY = SIDEBAR_COLLAPSED_STORAGE_KEY

describe('AppShell (P5 CSS 主导布局)', () => {
  it('桌面宽度挂载成功，渲染 slot 与布局类', async () => {
    const wrapper = await mountShell()
    expect(wrapper.find('.app-shell').exists()).toBe(true)
    expect(wrapper.find('.test-slot').exists()).toBe(true)
    // 桌面（≥md）无 mobile overlay
    expect(overlay(wrapper).exists()).toBe(false)
    wrapper.unmount()
  })

  it('mobile 抽屉由 toggle-mobile 打开（overlay display:block）', async () => {
    const wrapper = await mountShell()
    setWidth(500)  // 桌面 → mobile
    await wrapper.vm.$nextTick()

    expect(overlay(wrapper).exists()).toBe(true)
    expect((overlay(wrapper).element as HTMLElement).style.display).toBe('none')

    await wrapper.find('.topbar-toggle').trigger('click')
    expect((overlay(wrapper).element as HTMLElement).style.display).toBe('block')
    wrapper.unmount()
  })

  it('跨断点回桌面自动收起抽屉，再回 mobile 仍保持关闭', async () => {
    const wrapper = await mountShell()
    setWidth(500)
    await wrapper.vm.$nextTick()
    await wrapper.find('.topbar-toggle').trigger('click')
    expect((overlay(wrapper).element as HTMLElement).style.display).toBe('block')

    setWidth(1200)  // mobile → 桌面
    await wrapper.vm.$nextTick()
    expect(overlay(wrapper).exists()).toBe(false)

    setWidth(500)  // 再回 mobile
    await wrapper.vm.$nextTick()
    expect(overlay(wrapper).exists()).toBe(true)
    expect((overlay(wrapper).element as HTMLElement).style.display).toBe('none')
    wrapper.unmount()
  })
})

describe('AppShell 侧栏折叠持久化（#1305）', () => {
  it('桌面折叠写入当前用户键；卸载重挂后恢复折叠态，可再展开并写回', async () => {
    setTestUser(7)
    const first = await mountShell()
    expect(first.findComponent(SidebarStub).props('collapsed')).toBe(false)

    await first.findComponent(SidebarStub).vm.$emit('toggle-collapse')
    await nextTick()
    expect(first.findComponent(SidebarStub).props('collapsed')).toBe(true)
    expect(first.find('.app-shell').classes()).toContain('sidebar-collapsed')
    expect(localStorage.getItem(`${STORAGE_KEY}:7`)).toBe('1')
    first.unmount()

    // 模拟刷新 / 重新进入：同一用户重新挂载 AppShell，折叠态从本地恢复
    const second = await mountShell()
    expect(second.findComponent(SidebarStub).props('collapsed')).toBe(true)
    expect(second.find('.app-shell').classes()).toContain('sidebar-collapsed')

    await second.findComponent(SidebarStub).vm.$emit('toggle-collapse')
    await nextTick()
    expect(second.findComponent(SidebarStub).props('collapsed')).toBe(false)
    expect(localStorage.getItem(`${STORAGE_KEY}:7`)).toBe('0')
    second.unmount()
  })

  it('折叠偏好按用户隔离：另一用户不读取也不改写前一个用户的键', async () => {
    setTestUser(7)
    const a = await mountShell()
    await a.findComponent(SidebarStub).vm.$emit('toggle-collapse')
    await nextTick()
    expect(localStorage.getItem(`${STORAGE_KEY}:7`)).toBe('1')
    a.unmount()

    setTestUser(8)
    const b = await mountShell()
    expect(b.findComponent(SidebarStub).props('collapsed')).toBe(false)
    expect(localStorage.getItem(`${STORAGE_KEY}:8`)).toBeNull()
    expect(localStorage.getItem(`${STORAGE_KEY}:7`)).toBe('1')
    b.unmount()
  })

  it('挂载后 restoreUser 才补上用户身份时，按该用户键重新读取折叠偏好（刷新时序）', async () => {
    localStorage.setItem(`${STORAGE_KEY}:9`, '1')
    // 初始挂载时 auth.user 为空（App.vue 的 onMounted restoreUser 尚未执行）
    const wrapper = await mountShell()
    expect(wrapper.findComponent(SidebarStub).props('collapsed')).toBe(false)
    expect(localStorage.getItem(`${STORAGE_KEY}:9`)).toBe('1')

    setTestUser(9)
    await nextTick()
    expect(wrapper.findComponent(SidebarStub).props('collapsed')).toBe(true)
    expect(wrapper.find('.app-shell').classes()).toContain('sidebar-collapsed')
    // 读取恢复不写存储
    expect(localStorage.getItem(`${STORAGE_KEY}:9`)).toBe('1')
    wrapper.unmount()
  })

  it('移动端不使用 / 不持久化折叠态：已存偏好不应用，折叠事件不改变状态也不写存储', async () => {
    setTestUser(7)
    localStorage.setItem(`${STORAGE_KEY}:7`, '1')
    const wrapper = await mountShell()
    setWidth(500)
    await nextTick()

    expect(wrapper.findComponent(SidebarStub).props('isMobile')).toBe(true)
    expect(wrapper.findComponent(SidebarStub).props('collapsed')).toBe(false)
    expect(wrapper.find('.app-shell').classes()).not.toContain('sidebar-collapsed')

    await wrapper.findComponent(SidebarStub).vm.$emit('toggle-collapse')
    await nextTick()
    expect(wrapper.findComponent(SidebarStub).props('collapsed')).toBe(false)
    expect(localStorage.getItem(`${STORAGE_KEY}:7`)).toBe('1')
    wrapper.unmount()
  })
})

describe('AppShell 移动抽屉焦点归还（#1305）', () => {
  it('移动抽屉关闭时调用顶栏触发按钮的聚焦入口，焦点从抽屉归还到触发按钮', async () => {
    const wrapper = await mountShell()
    setWidth(500)
    await nextTick()
    await wrapper.find('.topbar-toggle').trigger('click')
    expect(wrapper.findComponent(SidebarStub).props('mobileOpen')).toBe(true)
    expect(wrapper.find('.topbar-toggle').attributes('data-focused')).toBeUndefined()

    await wrapper.findComponent(SidebarStub).vm.$emit('close-mobile')
    await nextTick()
    expect(wrapper.findComponent(SidebarStub).props('mobileOpen')).toBe(false)
    expect(wrapper.find('.topbar-toggle').attributes('data-focused')).toBe('true')
    wrapper.unmount()
  })
})
