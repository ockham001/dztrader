import { describe, it, expect, beforeEach, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { useAuthStore } from '@/stores/auth'
import { navItems } from '@/router/routes'
import Sidebar from '../Sidebar.vue'

// #1120：侧栏一级导航「日志」紧邻「系统设置」之前，其余顺序与权限过滤不变。
// 期望顺序以路由表派生的 navItems 为准（全序与「日志→系统设置」相邻由 routes.spec.ts 钉住）；
// 本 spec 只验证 Sidebar 按 navItems 顺序渲染、且非管理员过滤掉 adminOnly 项。

vi.mock('vue-router', () => ({
  useRouter: () => ({ push: vi.fn() }),
  RouterLink: { template: '<a><slot /></a>' },
}))

const stubs = {
  Icon: { props: ['name', 'size'], template: '<span class="icon" :data-icon="name" />' },
  Modal: {
    props: ['open', 'title'],
    template: '<div v-if="open" class="modal-stub"><slot /><slot name="footer" /></div>',
  },
  RouterLink: { template: '<a><slot /></a>' },
}

async function mountSidebarAs(role: 'admin' | 'user') {
  const auth = useAuthStore()
  auth.user = {
    id: 1, username: role, display_name: role, email: `${role}@x.com`,
    role, status: 'online', created_at: '2026-08-01',
  }
  const wrapper = mount(Sidebar, {
    props: { collapsed: false, mobileOpen: false, isMobile: false },
    global: { stubs },
  })
  await flushPromises()
  return wrapper
}

describe('Sidebar 一级导航顺序（#1120）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
  })

  it('管理员：按 navItems 全序渲染一级导航（含「日志」→「系统设置」）', async () => {
    const wrapper = await mountSidebarAs('admin')
    const labels = wrapper.findAll('.nav-label').map(el => el.text())
    expect(labels).toEqual(navItems.map(item => item.label))
  })

  it('非管理员：仅过滤 adminOnly 项，其余顺序不变', async () => {
    const wrapper = await mountSidebarAs('user')
    const labels = wrapper.findAll('.nav-label').map(el => el.text())
    expect(labels).toEqual(navItems.filter(item => !item.adminOnly).map(item => item.label))
  })
})
