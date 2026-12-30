import { describe, it, expect, beforeEach, afterEach, vi } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import { createPinia, setActivePinia } from 'pinia'
import { useAuthStore } from '@/stores/auth'
import Sidebar from '../Sidebar.vue'

// #1305：移动端抽屉可访问性与 A 版图标语义。
// - 关闭态移动抽屉带 inert + aria-hidden（不进入 Tab 序列 / 无障碍树），打开态移除；
// - 移动端品牌控件不再是无效的折叠开关，而是「关闭侧边栏」按钮（aria-label 正确、点击发 close-mobile）；
// - 移动端抽屉由关到开时焦点移入抽屉（品牌/关闭控件），让键盘用户能顺着 Tab 进入导航；
// - 关于 = info、修改密码 = Lock、下单 Send / 登出 logout 保持（A 版图标映射；导航图标在 routes.spec 锁定）。

const routerPush = vi.hoisted(() => vi.fn())

vi.mock('vue-router', () => ({
  useRouter: () => ({ push: routerPush }),
  RouterLink: { template: '<a><slot /></a>' },
}))

const stubs = {
  Icon: { props: ['name', 'size'], template: '<span class="icon" :data-icon="name" />' },
  Modal: {
    props: ['open', 'title'],
    template: '<div v-if="open" class="modal-stub"><slot /><slot name="footer" /></div>',
  },
  ChangePasswordModal: {
    props: ['open'],
    template: '<div v-if="open" data-test="change-pwd-stub" />',
  },
  RouterLink: { template: '<a><slot /></a>' },
}

let mounted: VueWrapper[] = []

async function mountSidebar(
  props: { collapsed?: boolean; mobileOpen?: boolean; isMobile?: boolean } = {},
): Promise<VueWrapper> {
  const auth = useAuthStore()
  auth.user = {
    id: 1, username: 'admin', display_name: 'Admin', email: 'a@x.com',
    role: 'admin', status: 'online', created_at: '2026-08-01',
  }
  const wrapper = mount(Sidebar, {
    props: { collapsed: false, mobileOpen: false, isMobile: false, ...props },
    global: { stubs },
    attachTo: document.body,
  })
  mounted.push(wrapper)
  await flushPromises()
  return wrapper
}

beforeEach(() => {
  setActivePinia(createPinia())
})

afterEach(() => {
  for (const w of mounted) w.unmount()
  mounted = []
  routerPush.mockClear()
})

describe('Sidebar 移动抽屉可访问性（#1305）', () => {
  it('移动端关闭态抽屉 inert + aria-hidden；品牌控件改为「关闭侧边栏」可操作按钮', async () => {
    const w = await mountSidebar({ isMobile: true, mobileOpen: false })
    const root = w.find('.sidebar-panel')
    expect(root.attributes('inert')).toBeDefined()
    expect(root.attributes('aria-hidden')).toBe('true')

    const toggle = w.find('.brand-toggle')
    expect(toggle.exists(), '移动端应保留品牌行控件（改为关闭抽屉）').toBe(true)
    expect(toggle.attributes('aria-label')).toBe('关闭侧边栏')
    expect(toggle.attributes('aria-label')).not.toContain('折叠')
    // 可见的关闭提示（复用既有 close-medium 图标，不新增 SVG）
    expect(toggle.find('[data-icon="close-medium"]').exists()).toBe(true)

    await toggle.trigger('click')
    expect(w.emitted('closeMobile')).toHaveLength(1)
    expect(w.emitted('toggleCollapse')).toBeUndefined()
  })

  it('移动端打开态抽屉不在 inert / aria-hidden 中，且带 sidebar-mobile-open 类', async () => {
    const w = await mountSidebar({ isMobile: true, mobileOpen: true })
    const root = w.find('.sidebar-panel')
    expect(root.attributes('inert')).toBeUndefined()
    expect(root.attributes('aria-hidden')).toBeUndefined()
    expect(root.classes()).toContain('sidebar-mobile-open')
  })

  it('桌面/平板：品牌按钮仍是折叠/展开开关，抽屉不设 inert/aria-hidden，无移动关闭图标', async () => {
    const w = await mountSidebar({ isMobile: false, mobileOpen: false })
    const root = w.find('.sidebar-panel')
    expect(root.attributes('inert')).toBeUndefined()
    expect(root.attributes('aria-hidden')).toBeUndefined()
    const toggle = w.find('.brand-toggle')
    expect(toggle.attributes('aria-label')).toBe('折叠/展开侧边栏')
    expect(toggle.find('[data-icon="close-medium"]').exists()).toBe(false)
    await toggle.trigger('click')
    expect(w.emitted('toggleCollapse')).toHaveLength(1)
    expect(w.emitted('closeMobile')).toBeUndefined()
  })

  it('移动端抽屉由关到开时焦点移入抽屉（品牌/关闭控件）', async () => {
    const w = await mountSidebar({ isMobile: true, mobileOpen: false })
    expect(document.activeElement).not.toBe(w.find('.brand-toggle').element)
    await w.setProps({ mobileOpen: true })
    await nextTick()
    await flushPromises()
    expect(document.activeElement).toBe(w.find('.brand-toggle').element)
  })

  it('桌面端不因 mobileOpen prop 变化而在抽屉外抢焦点', async () => {
    const w = await mountSidebar({ isMobile: false, mobileOpen: false })
    const before = document.activeElement
    await w.setProps({ mobileOpen: true })
    await nextTick()
    expect(document.activeElement).toBe(before)
  })
})

describe('Sidebar 图标语义（#1305 A 版）', () => {
  it('关于 = info；修改密码 = Lock；下单 Send / 登出 logout 保持不变', async () => {
    const w = await mountSidebar()
    const about = w.findAll('button').find(b => b.text().includes('关于'))
    expect(about, '缺少「关于」按钮').toBeTruthy()
    expect(about!.find('[data-icon]').attributes('data-icon')).toBe('info')

    await w.find('.user-section-btn').trigger('click')
    await flushPromises()
    const items = w.findAll('[role="menuitem"]')
    const pwd = items.find(el => el.text().includes('修改密码'))
    const logout = items.find(el => el.text().includes('登出'))
    expect(pwd, '缺少「修改密码」菜单项').toBeTruthy()
    expect(logout, '缺少「登出」菜单项').toBeTruthy()
    expect(pwd!.find('[data-icon]').attributes('data-icon')).toBe('Lock')
    expect(logout!.find('[data-icon]').attributes('data-icon')).toBe('logout')

    const ticket = w.find('[data-test="sidebar-order-ticket-entry"]')
    expect(ticket.exists()).toBe(true)
    expect(ticket.find('[data-icon]').attributes('data-icon')).toBe('Send')
  })
})
