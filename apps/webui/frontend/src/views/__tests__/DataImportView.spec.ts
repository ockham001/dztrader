import { describe, it, expect, vi, beforeEach } from 'vitest'
import { createPinia, setActivePinia } from 'pinia'
import DataImportView from '../DataImportView.vue'
import { dataImportApi } from '@/api/dataImport'
import { dataProvidersApi } from '@/api/dataProviders'
import { GM_PROVIDER, loginAs, mountDataPage } from './dataPageTestHelpers'

// 第三方导入合约页（#846 / ADR 0083）：从数据浏览页移出的独立整页。
// 本票只落页面骨架——导入向导原样搬运（六步 / 批次状态机 / 轮询不重写）。向导内部行为由
// components/data/__tests__/ImportWizardCard.spec.ts 覆盖；本页验的是「路由页存在 +
// admin 可见性门控 + 挂载即读批次列表 + 三块页共享的二级导航」。
// 这些断言原先挂在 DataView 上（#823），随之搬到本页（不是删掉让测试变绿）。
// 页面级夹具（RouterLink 替身 / 提供商目录 / flush / 登录）见 dataPageTestHelpers.ts。

vi.mock('@/api/dataProviders', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/dataProviders')>()
  return {
    ...actual,
    dataProvidersApi: { getProviders: vi.fn(), updateProvider: vi.fn() },
  }
})

// 向导挂载即读批次列表（恢复在途批次）：mock 掉端点模块，避免真实 fetch。
vi.mock('@/api/dataImport', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/dataImport')>()
  return {
    ...actual,
    dataImportApi: {
      createBatch: vi.fn(),
      listBatches: vi.fn(async () => ({ batches: [] })),
      getBatch: vi.fn(),
      commitBatch: vi.fn(),
      cancelBatch: vi.fn(),
    },
  }
})

describe('DataImportView（#846 第三方导入合约独立整页）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    localStorage.clear()
    vi.mocked(dataProvidersApi.getProviders).mockResolvedValue({ providers: [GM_PROVIDER] })
    vi.mocked(dataImportApi.listBatches).mockResolvedValue({ batches: [] })
  })

  it('页头 + 三块页共享的二级导航入口齐全（数据管理 / 提供商凭据 / 导入合约）', async () => {
    const wrapper = await mountDataPage(DataImportView)

    expect(wrapper.find('h1').text()).toBe('第三方导入合约')
    const links = wrapper.findAll('[data-test="data-subnav-item"]')
    expect(links.map(link => link.text())).toEqual(['数据管理', '提供商凭据', '导入合约'])
    expect(links.map(link => link.attributes('href'))).toEqual(['/data', '/data/providers', '/data/import'])
    wrapper.unmount()
  })

  it('admin：渲染导入向导并读取批次列表（恢复在途批次）', async () => {
    loginAs('admin')
    const wrapper = await mountDataPage(DataImportView)

    expect(wrapper.find('[data-test="import-wizard"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="import-wizard"]').text()).toContain('从第三方导入合约')
    expect(vi.mocked(dataImportApi.listBatches)).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })

  it('非 admin：看不到导入向导，也不发任何导入请求（服务端写端点 403 仍兜底）', async () => {
    loginAs('user')
    const wrapper = await mountDataPage(DataImportView)

    expect(wrapper.find('[data-test="import-wizard"]').exists()).toBe(false)
    expect(vi.mocked(dataImportApi.listBatches)).not.toHaveBeenCalled()
    expect(vi.mocked(dataImportApi.createBatch)).not.toHaveBeenCalled()
    wrapper.unmount()
  })
})
