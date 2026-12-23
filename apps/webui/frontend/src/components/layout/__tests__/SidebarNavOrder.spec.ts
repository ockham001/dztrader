import { describe, it, expect, beforeEach, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { useAuthStore } from '@/stores/auth'
import Sidebar from '../Sidebar.vue'

// #1120：侧栏一级导航「日志」紧邻「系统设置」之前，其余顺序与权限过滤不变。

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

const ADMIN_NAV = [
  '仪表盘',
  '行情源',
  '交易账户',
  '交易数据',
  '策略管理',
  '数据管理',
  '资源监控',
  '风控',
  '访问控制',
  '日志',
  '系统设置',
]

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

  it('管理员：「日志」紧邻「系统设置」之前，其余顺序不变', async () => {
    const wrapper = await mountSidebarAs('admin')
    const labels = wrapper.findAll('.nav-label').map(el => el.text())
    expect(labels).toEqual(ADMIN_NAV)
    expect(labels.indexOf('日志')).toBe(labels.indexOf('系统设置') - 1)
  })

  it('非管理员：仅过滤 adminOnly 项，日志与系统设置仍紧邻且顺序不变', async () => {
    const wrapper = await mountSidebarAs('user')
    const labels = wrapper.findAll('.nav-label').map(el => el.text())
    expect(labels).toEqual(ADMIN_NAV.filter(label => label !== '访问控制'))
    expect(labels.indexOf('日志')).toBe(labels.indexOf('系统设置') - 1)
  })
})
