import { describe, it, expect, vi, beforeEach } from 'vitest'
import { nextTick } from 'vue'
import { mount } from '@vue/test-utils'
import type { VueWrapper } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import DataProvidersView from '../DataProvidersView.vue'
import { useAuthStore } from '@/stores/auth'
import { dataProvidersApi } from '@/api/dataProviders'
import type { ProviderView } from '@/types/dataProvider'

// 数据提供商凭据页（#846 / ADR 0083）：从数据浏览页移出的独立整页。
// 本票只落页面骨架——凭据区块原样搬运。卡片内部行为（三态 / 占位符回传 / 错误映射）由
// components/data/__tests__/ProviderConfigCard.spec.ts 覆盖；本页验的是「路由页存在 +
// admin 可见性门控 + 挂载即读目录 + 三块页共享的二级导航」。
// 这些断言原先挂在 DataView 上（#822），随之搬到本页（不是删掉让测试变绿）。

vi.mock('@/api/dataProviders', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/dataProviders')>()
  return {
    ...actual,
    dataProvidersApi: { getProviders: vi.fn(), updateProvider: vi.fn() },
  }
})

/** 二级导航用 `<RouterLink>`：本 spec 不验跳转，换成带 href 的 `<a>` 断言入口 */
const RouterLinkStub = {
  props: { to: { type: String, required: true } },
  template: '<a :href="to"><slot /></a>',
}

/** 提供商目录 fixture（契约 rest §2.12.1 示例响应的最小可用形状） */
const GM_PROVIDER: ProviderView = {
  id: 'gm',
  name: '掘金量化',
  configured: true,
  config: { token: '****', endpoint: '192.168.0.20:7001' },
  sdk_version: null,
  product_classes: ['futures', 'option'],
  disabled_product_classes: [{ id: 'equity', reason: 'no contract semantics fields' }],
  exchanges: ['SHFE', 'DCE', 'CZCE', 'CFFEX', 'INE', 'GFEX'],
  scopes: ['latest', 'trading_day'],
  modes: ['fill_gaps', 'overwrite'],
}

/** 等待「多级 await 的组件挂载动作 + Vue 渲染」走完 */
async function flushAsync(): Promise<void> {
  for (let i = 0; i < 20; i++) await Promise.resolve()
  await nextTick()
}

/** 登录为指定角色（本页只读 auth.isAdmin 做门控） */
function loginAs(role: 'admin' | 'user'): void {
  useAuthStore().user = {
    id: 1,
    username: role,
    display_name: role,
    email: `${role}@example.com`,
    role,
    status: 'online',
    created_at: '2026-01-01',
  }
}

async function mountView(): Promise<VueWrapper> {
  const wrapper = mount(DataProvidersView, {
    global: { stubs: { RouterLink: RouterLinkStub } },
  })
  await flushAsync()
  return wrapper
}

describe('DataProvidersView（#846 数据提供商凭据独立整页）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    localStorage.clear()
    vi.mocked(dataProvidersApi.getProviders).mockResolvedValue({ providers: [GM_PROVIDER] })
  })

  it('页头 + 三块页共享的二级导航入口齐全（数据浏览 / 提供商凭据 / 导入合约）', async () => {
    const wrapper = await mountView()

    expect(wrapper.find('h1').text()).toBe('数据提供商凭据')
    const links = wrapper.findAll('[data-test="data-subnav-item"]')
    expect(links.map(link => link.text())).toEqual(['数据浏览', '提供商凭据', '导入合约'])
    expect(links.map(link => link.attributes('href'))).toEqual(['/data', '/data/providers', '/data/import'])
    wrapper.unmount()
  })

  it('admin：渲染凭据区块并拉取提供商目录', async () => {
    loginAs('admin')
    const wrapper = await mountView()

    expect(wrapper.find('[data-test="provider-config-card"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="provider-config-card"]').text()).toContain('掘金量化')
    expect(vi.mocked(dataProvidersApi.getProviders)).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })

  it('非 admin：不渲染凭据区块，也不发配置请求（服务端 403 仍兜底）', async () => {
    loginAs('user')
    const wrapper = await mountView()

    expect(wrapper.find('[data-test="provider-config-card"]').exists()).toBe(false)
    expect(vi.mocked(dataProvidersApi.getProviders)).not.toHaveBeenCalled()
    wrapper.unmount()
  })
})
