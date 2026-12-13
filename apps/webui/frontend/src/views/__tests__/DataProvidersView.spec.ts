import { describe, it, expect, vi, beforeEach } from 'vitest'
import { createPinia, setActivePinia } from 'pinia'
import DataProvidersView from '../DataProvidersView.vue'
import { dataProvidersApi } from '@/api/dataProviders'
import { GM_PROVIDER, loginAs, mountDataPage } from './dataPageTestHelpers'

// 数据提供商凭据页（#846 / ADR 0083）：从数据浏览页移出的独立整页。
// 本票只落页面骨架——凭据区块原样搬运。卡片内部行为（三态 / 占位符回传 / 错误映射）由
// components/data/__tests__/ProviderConfigCard.spec.ts 覆盖；本页验的是「路由页存在 +
// admin 可见性门控 + 挂载即读目录 + 三块页共享的二级导航」。
// 这些断言原先挂在 DataView 上（#822），随之搬到本页（不是删掉让测试变绿）。
// 页面级夹具（RouterLink 替身 / 提供商目录 / flush / 登录）见 dataPageTestHelpers.ts。

vi.mock('@/api/dataProviders', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/dataProviders')>()
  return {
    ...actual,
    dataProvidersApi: { getProviders: vi.fn(), updateProvider: vi.fn() },
  }
})

describe('DataProvidersView（#846 数据提供商凭据独立整页）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    localStorage.clear()
    vi.mocked(dataProvidersApi.getProviders).mockResolvedValue({ providers: [GM_PROVIDER] })
  })

  it('页头 + 三块页共享的二级导航入口齐全（数据管理 / 提供商凭据 / 导入合约）', async () => {
    const wrapper = await mountDataPage(DataProvidersView)

    expect(wrapper.find('h1').text()).toBe('数据提供商凭据')
    const links = wrapper.findAll('[data-test="data-subnav-item"]')
    expect(links.map(link => link.text())).toEqual(['数据管理', '提供商凭据', '导入合约'])
    expect(links.map(link => link.attributes('href'))).toEqual(['/data', '/data/providers', '/data/import'])
    wrapper.unmount()
  })

  it('admin：渲染凭据区块并拉取提供商目录', async () => {
    loginAs('admin')
    const wrapper = await mountDataPage(DataProvidersView)

    expect(wrapper.find('[data-test="provider-config-card"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="provider-config-card"]').text()).toContain('掘金量化')
    expect(vi.mocked(dataProvidersApi.getProviders)).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })

  it('非 admin：不渲染凭据区块，也不发配置请求（服务端 403 仍兜底）', async () => {
    loginAs('user')
    const wrapper = await mountDataPage(DataProvidersView)

    expect(wrapper.find('[data-test="provider-config-card"]').exists()).toBe(false)
    expect(vi.mocked(dataProvidersApi.getProviders)).not.toHaveBeenCalled()
    wrapper.unmount()
  })
})
