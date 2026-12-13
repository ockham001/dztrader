import { describe, it, expect, vi, beforeEach } from 'vitest'
import { nextTick } from 'vue'
import { mount } from '@vue/test-utils'
import type { VueWrapper } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import DataImportView from '../DataImportView.vue'
import { useAuthStore } from '@/stores/auth'
import { dataImportApi } from '@/api/dataImport'
import { dataProvidersApi } from '@/api/dataProviders'
import type { ProviderView } from '@/types/dataProvider'

// 第三方导入合约页（#846 / ADR 0083）：从数据浏览页移出的独立整页。
// 本票只落页面骨架——导入向导原样搬运（六步 / 批次状态机 / 轮询不重写）。向导内部行为由
// components/data/__tests__/ImportWizardCard.spec.ts 覆盖；本页验的是「路由页存在 +
// admin 可见性门控 + 挂载即读批次列表 + 三块页共享的二级导航」。
// 这些断言原先挂在 DataView 上（#823），随之搬到本页（不是删掉让测试变绿）。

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

/** 二级导航用 `<RouterLink>`：本 spec 不验跳转，换成带 href 的 `<a>` 断言入口 */
const RouterLinkStub = {
  props: { to: { type: String, required: true } },
  template: '<a :href="to"><slot /></a>',
}

/** 提供商目录 fixture（向导第一步要列出提供商；契约 rest §2.12.1 最小可用形状） */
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
  const wrapper = mount(DataImportView, {
    global: { stubs: { RouterLink: RouterLinkStub } },
  })
  await flushAsync()
  return wrapper
}

describe('DataImportView（#846 第三方导入合约独立整页）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    localStorage.clear()
    vi.mocked(dataProvidersApi.getProviders).mockResolvedValue({ providers: [GM_PROVIDER] })
    vi.mocked(dataImportApi.listBatches).mockResolvedValue({ batches: [] })
  })

  it('页头 + 三块页共享的二级导航入口齐全（数据浏览 / 提供商凭据 / 导入合约）', async () => {
    const wrapper = await mountView()

    expect(wrapper.find('h1').text()).toBe('第三方导入合约')
    const links = wrapper.findAll('[data-test="data-subnav-item"]')
    expect(links.map(link => link.text())).toEqual(['数据浏览', '提供商凭据', '导入合约'])
    expect(links.map(link => link.attributes('href'))).toEqual(['/data', '/data/providers', '/data/import'])
    wrapper.unmount()
  })

  it('admin：渲染导入向导并读取批次列表（恢复在途批次）', async () => {
    loginAs('admin')
    const wrapper = await mountView()

    expect(wrapper.find('[data-test="import-wizard"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="import-wizard"]').text()).toContain('从第三方导入合约')
    expect(vi.mocked(dataImportApi.listBatches)).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })

  it('非 admin：看不到导入向导，也不发任何导入请求（服务端写端点 403 仍兜底）', async () => {
    loginAs('user')
    const wrapper = await mountView()

    expect(wrapper.find('[data-test="import-wizard"]').exists()).toBe(false)
    expect(vi.mocked(dataImportApi.listBatches)).not.toHaveBeenCalled()
    expect(vi.mocked(dataImportApi.createBatch)).not.toHaveBeenCalled()
    wrapper.unmount()
  })
})
