import { describe, it, expect, vi, beforeEach } from 'vitest'
import { createPinia, setActivePinia } from 'pinia'
import DataProvidersView from '../DataProvidersView.vue'
import { ApiError } from '@/api/client'
import { dataProvidersApi } from '@/api/dataProviders'
import { EMPTY_PROVIDER_DIR, GM_PROVIDER, loginAs, mountDataPage } from './dataPageTestHelpers'

// 数据提供商凭据页（#846 / ADR 0083，列表化属 #851）：从数据浏览页移出的独立整页。
// 页面本身只做页头 + 二级导航 + admin 门控；列表 / 空态 / 错误态的渲染由卡片内部实现，
// 本页验的是「页面级可见性 + 数据区块在四种页面态下的可见结果」。
// 卡片交互（逐行展开 / 令牌语义 / 保存回执）由
// components/data/__tests__/ProviderConfigCard.spec.ts 覆盖，这里不重复。
// 页面级夹具（RouterLink 替身 / 提供商目录 / flush / 登录）见 dataPageTestHelpers.ts。

vi.mock('@/api/dataProviders', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/dataProviders')>()
  return {
    ...actual,
    dataProvidersApi: { getProviders: vi.fn(), updateProvider: vi.fn() },
  }
})

describe('DataProvidersView（#846 数据提供商凭据独立整页 / #851 列表化）', () => {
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

  it('admin：渲染凭据区块与逐行列表，并拉取提供商目录', async () => {
    loginAs('admin')
    const wrapper = await mountDataPage(DataProvidersView)

    expect(wrapper.find('[data-test="provider-config-card"]').exists()).toBe(true)
    expect(wrapper.findAll('[data-test="provider-config-row"]')).toHaveLength(1)
    expect(wrapper.find('[data-test="provider-config-row"]').text()).toContain('掘金量化')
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

  it('admin + 空目录：页面渲染明确空态，不显示错误', async () => {
    loginAs('admin')
    vi.mocked(dataProvidersApi.getProviders).mockResolvedValue(EMPTY_PROVIDER_DIR)
    const wrapper = await mountDataPage(DataProvidersView)

    expect(wrapper.find('[data-test="provider-config-empty"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="provider-config-empty"]').text())
      .toBe('服务端未注册任何数据提供商')
    expect(wrapper.find('[data-test="provider-config-load-error"]').exists()).toBe(false)
    expect(wrapper.findAll('[data-test="provider-config-row"]')).toHaveLength(0)
    wrapper.unmount()
  })

  it('admin + 读取失败：页面渲染行内错误与重试入口，不渲染列表 / 空态', async () => {
    loginAs('admin')
    vi.mocked(dataProvidersApi.getProviders).mockRejectedValue(
      new ApiError(500, { error: 'provider config failed', code: 'provider_config_failed' }),
    )
    const wrapper = await mountDataPage(DataProvidersView)

    expect(wrapper.find('[data-test="provider-config-load-error"]').text())
      .toContain('提供商配置读取失败，请检查服务器配置文件')
    expect(wrapper.find('[data-test="provider-config-retry"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="provider-config-empty"]').exists()).toBe(false)
    expect(wrapper.findAll('[data-test="provider-config-row"]')).toHaveLength(0)
    wrapper.unmount()
  })
})
