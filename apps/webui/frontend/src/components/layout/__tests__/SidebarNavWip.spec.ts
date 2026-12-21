import { describe, it, expect, beforeEach, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { useAuthStore } from '@/stores/auth'
import Sidebar from '../Sidebar.vue'

// 侧边栏导航「开发中」标识（#207 C4）：占位页功能在点进去之前就能看出来。
// 与 A3/A4 分开成文件以保持每项「独立可回滚」。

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

async function mountSidebar() {
  const auth = useAuthStore()
  auth.user = {
    id: 1, username: 'admin', display_name: 'Admin', email: 'a@x.com',
    role: 'admin', status: 'online', created_at: '2026-08-01',
  }
  const wrapper = mount(Sidebar, {
    props: { collapsed: false, mobileOpen: false, isMobile: false },
    global: { stubs },
  })
  await flushPromises()
  return wrapper
}

describe('Sidebar 导航「开发中」标识（#207 C4）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
  })

  it('已实现页面导航项不带「开发中」标签（占位页已清零；含 #1006 /strategy）', async () => {
    const wrapper = await mountSidebar()

    // 每个导航项一个 .nav-link；按文案定位，避免依赖顺序
    function navByLabel(label: string) {
      const link = wrapper.findAll('.nav-link').find(l => l.text().includes(label))
      expect(link, `缺少导航项 ${label}`).toBeTruthy()
      return link!
    }

    // #1006：/strategy 已交付真实策略管理页 → 占位页清零，所有导航项都不带「开发中」标签
    for (const label of ['仪表盘', '行情源', '交易账户', '交易数据', '策略管理', '数据管理', '日志', '资源监控', '访问控制', '系统设置']) {
      expect(navByLabel(label).find('[data-test="nav-wip-tag"]').exists(), `${label} 不应有标签`).toBe(false)
    }
    // 仍可点入：标签只是标识，不改变 link 目标（路由未安装时 router-link 保留 to 属性）
    expect(navByLabel('交易账户').attributes('to')).toBe('/trading')
  })

  it('/settlement（结算）已删除：侧栏不存在该导航项（#737）', async () => {
    // 反向断言：删掉占位路由后不能残留「结算」入口（路由派生侧栏，删除路由即消失）
    const wrapper = await mountSidebar()
    expect(wrapper.findAll('.nav-link').some(link => link.text().includes('结算'))).toBe(false)
  })

  it('/trading（交易账户）已交付真实页面：导航项不得带「开发中」标签', async () => {
    // #251：账户配置页替换 PlaceholderView 后，导航上不能残留「开发中」（反向断言，
    // 防止只断言「其它项带标签」的单边覆盖）
    const wrapper = await mountSidebar()
    const link = wrapper.findAll('.nav-link').find(l => l.text().includes('交易账户'))
    expect(link, '缺少导航项 交易账户').toBeTruthy()
    expect(link!.find('[data-test="nav-wip-tag"]').exists()).toBe(false)
  })

  it('/risk（风控）已交付真实页面：导航项不得带「开发中」标签（#587）', async () => {
    const wrapper = await mountSidebar()
    const link = wrapper.findAll('.nav-link').find(l => l.text().includes('风控'))
    expect(link, '缺少导航项 风控').toBeTruthy()
    expect(link!.find('[data-test="nav-wip-tag"]').exists()).toBe(false)
  })

  it('/data（数据管理）已交付真实页面：导航项不得带「开发中」标签（#698）', async () => {
    // #698：数据浏览器页替换 PlaceholderView 后，导航上不能残留「开发中」（反向断言，
    // 防止只断言「其它占位页带标签」的单边覆盖）
    const wrapper = await mountSidebar()
    const link = wrapper.findAll('.nav-link').find(l => l.text().includes('数据管理'))
    expect(link, '缺少导航项 数据管理').toBeTruthy()
    expect(link!.find('[data-test="nav-wip-tag"]').exists()).toBe(false)
  })

  it('/strategy（策略管理）已交付真实页面：导航项不得带「开发中」标签（#1006）', async () => {
    // #1006：策略管理页替换 PlaceholderView 后，导航上不能残留「开发中」（反向断言）
    const wrapper = await mountSidebar()
    const link = wrapper.findAll('.nav-link').find(l => l.text().includes('策略管理'))
    expect(link, '缺少导航项 策略管理').toBeTruthy()
    expect(link!.find('[data-test="nav-wip-tag"]').exists()).toBe(false)
  })
})
