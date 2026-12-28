import { describe, it, expect, vi, beforeEach } from 'vitest'
import { nextTick } from 'vue'
import { flushPromises, mount } from '@vue/test-utils'
import type { DOMWrapper, VueWrapper } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import ProviderConfigCard from '../ProviderConfigCard.vue'
import { ApiError, ApiTimeoutError } from '@/api/client'
import { dataProvidersApi } from '@/api/dataProviders'
import { useToastStore } from '@/stores/toast'
import { runDataRecovery } from '@/composables/dataRecovery'
import type {
  DataProviderStatus,
  ProviderConfigView,
  ProviderView,
  UpdateProviderResponse,
} from '@/types/dataProvider'

// 数据提供商凭据配置卡（#851 / 契约 rest §2.12.1 + §4）：只观察组件发出的请求与渲染结果，
// 真实端点路径 / 方法 / 错误体解析由 api/__tests__/dataProviders.spec.ts 覆盖。
//
// 本 spec 的核心判别力：
// - 目录是**服务端下发**的逐行事实（不写死 gm）——两行 / 三档状态的 fixture 直接证明；
// - 状态 / 保存后状态都来自服务端 `status`，前端不推导；
// - 令牌占位符的真相源在服务端：fixture 换成自定义串 `##MASK##` 后仍按同一规则回传，
//   页面里也不出现 `****` 字面量（组件内硬编码占位符会立刻被这条断言抓住）。
vi.mock('@/api/dataProviders', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/dataProviders')>()
  return {
    ...actual,
    dataProvidersApi: { getProviders: vi.fn(), updateProvider: vi.fn() },
  }
})

const BASE_PROVIDER: ProviderView = {
  id: 'gm',
  name: '掘金量化',
  status: 'configured',
  config: { token: '****', endpoint: '192.168.0.20:7001' },
  config_error: null,
  sdk_version: '3.9.10',
  product_classes: ['futures', 'option', 'equity', 'fund', 'bond'],
  disabled_product_classes: [
    { id: 'index', reason: 'not imported in this release' },
    { id: 'concept', reason: 'no matching product class value' },
  ],
  exchanges: ['SHFE', 'DCE', 'CZCE', 'CFFEX', 'INE', 'GFEX', 'SSE', 'SZSE', 'BSE'],
  scopes: ['latest', 'trading_day'],
  modes: ['fill_gaps', 'overwrite'],
}

/** 已配置（config 非 null，token 是服务端下发的脱敏占位符） */
const CONFIGURED_PROVIDER: ProviderView = BASE_PROVIDER

/** 未配置：config = null（契约 rest §2.12.1），状态由服务端下发 */
const UNCONFIGURED_PROVIDER: ProviderView = {
  ...BASE_PROVIDER,
  id: 'ctp-alt',
  name: '备用行情源',
  status: 'unconfigured',
  config: null,
}

/** 配置损坏：config = null + config_error 保留原因 */
const CORRUPT_PROVIDER: ProviderView = {
  ...BASE_PROVIDER,
  id: 'broken',
  name: '损坏的提供商',
  status: 'corrupt',
  config: null,
  config_error: 'config file /etc/dztrader/providers/broken.json parse failed: invalid json',
}

/** 与 gm 无关的两条目录项：证明渲染按服务端目录逐行循环，而不是写死某个提供商 */
const ALPHA_PROVIDER: ProviderView = {
  ...BASE_PROVIDER,
  id: 'alpha-source',
  name: 'Alpha 数据源',
}
const BETA_PROVIDER: ProviderView = {
  ...UNCONFIGURED_PROVIDER,
  id: 'beta-source',
  name: 'Beta 数据源',
}

const SAVED_CONFIG: ProviderConfigView = { token: '****', endpoint: '192.168.0.20:7001' }

/** GET 失败文案（契约 rest §2.12.1 错误表）；组件不按 code 分支，只按状态映射 */
const LOAD_ERROR_CASES = [
  {
    label: '403 admin_required',
    makeError: () => new ApiError(403, { error: 'admin required', code: 'admin_required' }),
    expected: '仅管理员可查看提供商配置',
  },
  {
    label: '500',
    makeError: () => new ApiError(500, {
      error: 'provider config failed',
      code: 'provider_config_failed',
    }),
    // 配置损坏已改走 200 + status=corrupt（契约 §2.12.1）；GET 的 500 只剩服务端装配 /
    // 未预期错误，文案因此指向服务端日志而不是配置文件
    expected: '提供商配置读取失败，请查看服务端日志',
  },
  { label: '超时', makeError: () => new ApiTimeoutError(10_000), expected: '请求失败，请重试' },
  {
    // 非 ApiError（fetch 网络层抛 TypeError）：走兜底文案分支（#822 既有覆盖，重写时保留）
    label: '网络错误',
    makeError: () => new TypeError('fetch failed'),
    expected: '请求失败，请重试',
  },
]

/** PUT 失败文案（契约 rest §2.12.1 错误表） */
const SAVE_ERROR_CASES = [
  {
    label: '400 bad request',
    makeError: () => new ApiError(400, { error: 'bad request' }),
    expected: '配置无效：请检查终端地址（host:port）与访问令牌',
  },
  {
    label: '403 admin_required',
    makeError: () => new ApiError(403, { error: 'admin required', code: 'admin_required' }),
    expected: '仅管理员可修改提供商配置',
  },
  {
    label: '500 provider_config_failed',
    makeError: () => new ApiError(500, {
      error: 'provider config failed',
      code: 'provider_config_failed',
    }),
    expected: '提供商配置读写失败，请检查服务器配置文件',
  },
  { label: '超时', makeError: () => new ApiTimeoutError(10_000), expected: '请求失败，请重试' },
  {
    // 非 ApiError（fetch 网络层抛 TypeError）：走兜底文案分支（#822 既有覆盖，重写时保留）
    label: '网络错误',
    makeError: () => new TypeError('fetch failed'),
    expected: '请求失败，请重试',
  },
]

function stubLoad(providers: ProviderView[] = [CONFIGURED_PROVIDER]): void {
  vi.mocked(dataProvidersApi.getProviders).mockResolvedValue({ providers })
}

function stubSave(
  config: ProviderConfigView = SAVED_CONFIG,
  status: DataProviderStatus = 'configured',
): void {
  vi.mocked(dataProvidersApi.updateProvider).mockResolvedValue({ ok: true, config, status })
}

/** 挂载组件并等挂载即发的 GET 落地 */
async function mountLoadedCard(): Promise<VueWrapper> {
  const wrapper = mount(ProviderConfigCard)
  await flushPromises()
  return wrapper
}

/** 第 index 行的行容器 / 行头 / 保存按钮（逐行断言，避免跨行选择器命中第一行） */
type FoundElement = ReturnType<DOMWrapper<Element>['get']>

function row(wrapper: VueWrapper, index: number): DOMWrapper<Element> {
  return wrapper.findAll('[data-test="provider-config-row"]')[index]!
}

function head(wrapper: VueWrapper, index: number): FoundElement {
  return row(wrapper, index).get('[data-test="provider-config-row-head"]')
}

async function expandRow(wrapper: VueWrapper, index: number): Promise<void> {
  await head(wrapper, index).trigger('click')
}

function endpointInput(wrapper: VueWrapper, index: number): HTMLInputElement {
  return row(wrapper, index).get('[data-test="provider-endpoint-input"]').element as HTMLInputElement
}

function tokenInput(wrapper: VueWrapper, index: number): HTMLInputElement {
  return row(wrapper, index).get('[data-test="provider-token-input"]').element as HTMLInputElement
}

function stateBadge(wrapper: VueWrapper, index: number): FoundElement {
  return row(wrapper, index).get('[data-test="provider-config-state"]')
}

/** 手工控制的 promise（提交中禁用按钮用例固定回包时机） */
function deferred<T>(): { promise: Promise<T>; resolve: (value: T) => void } {
  let resolve!: (value: T) => void
  const promise = new Promise<T>(resolved => { resolve = resolved })
  return { promise, resolve }
}

describe('ProviderConfigCard（#851 按服务端目录逐行渲染凭据配置）', () => {
  beforeEach(() => {
    // toast 断言沿用仓库既有范式（LogLevelControlTab.spec.ts）：组件不碰 store，
    // 但测试侧读同一个 store，`items` 为空即「没有弹 toast」的证据。
    setActivePinia(createPinia())
    vi.mocked(dataProvidersApi.getProviders).mockReset()
    vi.mocked(dataProvidersApi.updateProvider).mockReset()
    stubLoad()
    stubSave()
  })

  it('按服务端目录逐行渲染：两条目录项各占一行，名称 / 标识都来自响应（不写死 gm）', async () => {
    stubLoad([ALPHA_PROVIDER, BETA_PROVIDER])
    const wrapper = await mountLoadedCard()

    expect(dataProvidersApi.getProviders).toHaveBeenCalledTimes(1)
    expect(wrapper.findAll('[data-test="provider-config-row"]')).toHaveLength(2)
    expect(head(wrapper, 0).text()).toContain('Alpha 数据源')
    expect(head(wrapper, 1).text()).toContain('Beta 数据源')
    expect(wrapper.findAll('[data-test="provider-config-id"]').map(node => node.text()))
      .toEqual(['alpha-source', 'beta-source'])
    wrapper.unmount()
  })

  it('状态徽标三档文案各出现一次（configured / unconfigured / corrupt，不只靠颜色传达）', async () => {
    stubLoad([CONFIGURED_PROVIDER, UNCONFIGURED_PROVIDER, CORRUPT_PROVIDER])
    const wrapper = await mountLoadedCard()

    expect(wrapper.findAll('[data-test="provider-config-state"]').map(node => node.text()))
      .toEqual(['已配置', '未配置', '配置损坏'])
    expect(stateBadge(wrapper, 0).classes()).toContain('provider-config__badge--success')
    expect(stateBadge(wrapper, 1).classes()).toContain('provider-config__badge--warning')
    expect(stateBadge(wrapper, 2).classes()).toContain('provider-config__badge--danger')
    wrapper.unmount()
  })

  it('默认收起；点行头展开后显示该行表单，input 初值 = 服务端 endpoint 与脱敏占位符', async () => {
    const wrapper = await mountLoadedCard()

    expect(row(wrapper, 0).find('[data-test="provider-config-panel"]').exists()).toBe(false)
    expect(head(wrapper, 0).attributes('aria-expanded')).toBe('false')

    await expandRow(wrapper, 0)

    expect(row(wrapper, 0).find('[data-test="provider-config-panel"]').exists()).toBe(true)
    expect(head(wrapper, 0).attributes('aria-expanded')).toBe('true')
    // aria-controls 指向真实面板 id（键盘 / 屏幕阅读器能定位展开内容）
    expect(row(wrapper, 0).get('[data-test="provider-config-panel"]').attributes('id'))
      .toBe(head(wrapper, 0).attributes('aria-controls'))
    expect(endpointInput(wrapper, 0).value).toBe('192.168.0.20:7001')
    // token 只展示服务端下发的脱敏值，绝不回显明文（契约 rest §2.12.1 / §4）
    expect(tokenInput(wrapper, 0).value).toBe('****')
    expect(tokenInput(wrapper, 0).getAttribute('autocomplete')).toBe('off')

    // a11y（#233）：展开后的两个 label 的 for 都关联到真实控件（逐行唯一 id）
    const labels = row(wrapper, 0).findAll('label')
    expect(labels).toHaveLength(2)
    for (const label of labels) {
      const forId = label.attributes('for')
      expect(forId, 'label 缺少 for').toBeTruthy()
      expect(wrapper.find(`[id="${String(forId)}"]`).exists(), `label for=${forId} 未关联控件`).toBe(true)
    }
    wrapper.unmount()
  })

  it('行间隔离：展开 / 编辑 / 保存一行不影响其它行的草稿与状态', async () => {
    stubLoad([CONFIGURED_PROVIDER, UNCONFIGURED_PROVIDER])
    const wrapper = await mountLoadedCard()

    await expandRow(wrapper, 0)
    await row(wrapper, 0).get('[data-test="provider-endpoint-input"]').setValue('10.9.9.9:7001')
    expect(head(wrapper, 0).attributes('aria-expanded')).toBe('true')

    await expandRow(wrapper, 1)
    await row(wrapper, 1).get('[data-test="provider-token-input"]').setValue('beta-token')
    await row(wrapper, 1).get('[data-test="provider-endpoint-input"]').setValue('10.1.1.1:7001')
    await row(wrapper, 1).get('[data-test="provider-save"]').trigger('click')
    await flushPromises()

    // PUT 只带被保存那一行的 id 与值
    expect(dataProvidersApi.updateProvider).toHaveBeenCalledTimes(1)
    expect(dataProvidersApi.updateProvider).toHaveBeenCalledWith('ctp-alt', {
      token: 'beta-token',
      endpoint: '10.1.1.1:7001',
    })
    // 被保存行的状态按服务端回读值更新
    expect(stateBadge(wrapper, 1).text()).toBe('已配置')
    // 另一行：展开态 / 草稿 / 状态都不受影响
    expect(head(wrapper, 0).attributes('aria-expanded')).toBe('true')
    expect(endpointInput(wrapper, 0).value).toBe('10.9.9.9:7001')
    expect(tokenInput(wrapper, 0).value).toBe('****')
    expect(stateBadge(wrapper, 0).text()).toBe('已配置')
    expect(row(wrapper, 0).find('[data-test="provider-save-status"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('令牌语义：未改动 → 原样回传服务端下发的占位符（自定义占位符 ##MASK## 证明真相源在服务端）', async () => {
    stubLoad([{ ...CONFIGURED_PROVIDER, config: { token: '##MASK##', endpoint: '192.168.0.20:7001' } }])
    const wrapper = await mountLoadedCard()
    await expandRow(wrapper, 0)

    // 令牌框显示值直接来自服务端下发值（换占位符后随之变化），前端不硬编码字面量
    expect(tokenInput(wrapper, 0).value).toBe('##MASK##')
    // 页面文案也不得写死 `****`（提示语里出现同样算硬编码）
    expect(wrapper.text()).not.toContain('****')

    await row(wrapper, 0).get('[data-test="provider-save"]').trigger('click')
    await flushPromises()

    expect(dataProvidersApi.updateProvider).toHaveBeenCalledWith('gm', {
      token: '##MASK##',
      endpoint: '192.168.0.20:7001',
    })
    wrapper.unmount()
  })

  it('令牌语义：输入新值 → 发送新值（覆盖旧令牌）；endpoint 提交前 trim', async () => {
    stubLoad([{ ...CONFIGURED_PROVIDER, config: { token: '##MASK##', endpoint: '192.168.0.20:7001' } }])
    const wrapper = await mountLoadedCard()
    await expandRow(wrapper, 0)

    await row(wrapper, 0).get('[data-test="provider-token-input"]').setValue('fresh-token')
    // 前后空格的地址必须 trim 后再提交（#822 既有覆盖，重写时保留）
    await row(wrapper, 0).get('[data-test="provider-endpoint-input"]').setValue(' 192.168.0.20:7001 ')
    await row(wrapper, 0).get('[data-test="provider-save"]').trigger('click')
    await flushPromises()

    expect(dataProvidersApi.updateProvider).toHaveBeenCalledWith('gm', {
      token: 'fresh-token',
      endpoint: '192.168.0.20:7001',
    })
    wrapper.unmount()
  })

  it('令牌语义：清空输入 → 发送空串（服务端保留旧值，前端不做特殊映射）', async () => {
    stubLoad([CONFIGURED_PROVIDER])
    const wrapper = await mountLoadedCard()
    await expandRow(wrapper, 0)

    await row(wrapper, 0).get('[data-test="provider-token-input"]').setValue('')
    await row(wrapper, 0).get('[data-test="provider-save"]').trigger('click')
    await flushPromises()

    expect(dataProvidersApi.updateProvider).toHaveBeenCalledWith('gm', {
      token: '',
      endpoint: '192.168.0.20:7001',
    })
    wrapper.unmount()
  })

  it('保存成功：行内常驻「已保存」、状态徽标按响应 status 更新、不弹 toast', async () => {
    stubLoad([UNCONFIGURED_PROVIDER])
    stubSave({ token: '****', endpoint: '10.0.0.5:7001' }, 'configured')
    const wrapper = await mountLoadedCard()
    await expandRow(wrapper, 0)

    await row(wrapper, 0).get('[data-test="provider-token-input"]').setValue('fresh-token')
    await row(wrapper, 0).get('[data-test="provider-endpoint-input"]').setValue('10.0.0.5:7001')
    await row(wrapper, 0).get('[data-test="provider-save"]').trigger('click')
    await flushPromises()

    const saved = row(wrapper, 0).get('[data-test="provider-save-status"]')
    expect(saved.text()).toBe('已保存')
    // 常驻结果文案：role=status + polite（与既有保存回执同范式）
    expect(saved.attributes('role')).toBe('status')
    expect(saved.attributes('aria-live')).toBe('polite')
    expect(row(wrapper, 0).find('[data-test="provider-save-error"]').exists()).toBe(false)
    // 状态以服务端 PUT 响应为准（不是前端按输入推导）
    expect(stateBadge(wrapper, 0).text()).toBe('已配置')
    expect(stateBadge(wrapper, 0).classes()).toContain('provider-config__badge--success')
    // endpoint / token 都用响应 config 回填
    expect(endpointInput(wrapper, 0).value).toBe('10.0.0.5:7001')
    expect(tokenInput(wrapper, 0).value).toBe('****')
    // 写操作成功不弹 toast（ADR 0080 决策 4），走常驻行内文本
    expect(useToastStore().items).toHaveLength(0)

    // 再次编辑该行即清掉上一次保存结果，避免「已保存」与正在编辑的新值并存造成误读
    await row(wrapper, 0).get('[data-test="provider-endpoint-input"]').setValue('10.0.0.6:7001')
    expect(row(wrapper, 0).find('[data-test="provider-save-status"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it.each(SAVE_ERROR_CASES)(
    '保存失败（$label）显示对应行内错误文案，保留用户输入',
    async ({ makeError, expected }) => {
      stubLoad([UNCONFIGURED_PROVIDER])
      vi.mocked(dataProvidersApi.updateProvider).mockRejectedValue(makeError())
      const wrapper = await mountLoadedCard()
      await expandRow(wrapper, 0)

      await row(wrapper, 0).get('[data-test="provider-token-input"]').setValue('kept-token')
      await row(wrapper, 0).get('[data-test="provider-save"]').trigger('click')
      await flushPromises()

      const error = row(wrapper, 0).get('[data-test="provider-save-error"]')
      expect(error.text()).toContain(expected)
      expect(error.attributes('role')).toBe('alert')
      expect(row(wrapper, 0).find('[data-test="provider-save-status"]').exists()).toBe(false)
      // 失败不清空用户输入：修正好后可原地重试（不自动重试）
      expect(tokenInput(wrapper, 0).value).toBe('kept-token')
      // 状态徽标仍是 GET 的服务端事实，不因保存失败而变
      expect(stateBadge(wrapper, 0).text()).toBe('未配置')
      wrapper.unmount()
    },
  )

  it('corrupt 行：展开后原样显示 config_error 原因，表单按 config=null 显示空值', async () => {
    stubLoad([CORRUPT_PROVIDER])
    const wrapper = await mountLoadedCard()

    expect(stateBadge(wrapper, 0).text()).toBe('配置损坏')
    await expandRow(wrapper, 0)

    const reason = row(wrapper, 0).get('[data-test="provider-corrupt-reason"]')
    expect(reason.text()).toContain('配置损坏：')
    expect(reason.text()).toContain(CORRUPT_PROVIDER.config_error as string)
    expect(endpointInput(wrapper, 0).value).toBe('')
    expect(tokenInput(wrapper, 0).value).toBe('')
    wrapper.unmount()
  })

  it('目录为空：渲染明确空态，不把空目录显示成加载中或错误', async () => {
    stubLoad([])
    const wrapper = await mountLoadedCard()

    expect(wrapper.find('[data-test="provider-config-empty"]').exists()).toBe(true)
    expect(wrapper.get('[data-test="provider-config-empty"]').text())
      .toBe('服务端未注册任何数据提供商')
    expect(wrapper.find('[data-test="provider-config-loading"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="provider-config-load-error"]').exists()).toBe(false)
    expect(wrapper.findAll('[data-test="provider-config-row"]')).toHaveLength(0)
    wrapper.unmount()
  })

  it.each(LOAD_ERROR_CASES)('读取失败（$label）显示行内错误文案与重试入口', async ({ makeError, expected }) => {
    vi.mocked(dataProvidersApi.getProviders).mockRejectedValueOnce(makeError())
    const wrapper = await mountLoadedCard()

    const error = wrapper.get('[data-test="provider-config-load-error"]')
    expect(error.text()).toContain(expected)
    expect(wrapper.find('[data-test="provider-config-retry"]').exists()).toBe(true)
    // 错误态不渲染列表 / 空态（避免把「读失败」误报成「没注册」）
    expect(wrapper.find('[data-test="provider-config-empty"]').exists()).toBe(false)
    expect(wrapper.findAll('[data-test="provider-config-row"]')).toHaveLength(0)
    expect(wrapper.find('[data-test="provider-save"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('读取失败后点「重试」：成功后渲染目录列表', async () => {
    vi.mocked(dataProvidersApi.getProviders).mockRejectedValueOnce(
      new ApiError(500, { error: 'provider config failed', code: 'provider_config_failed' }),
    )
    const wrapper = await mountLoadedCard()
    expect(wrapper.find('[data-test="provider-config-load-error"]').exists()).toBe(true)

    stubLoad()
    await wrapper.get('[data-test="provider-config-retry"]').trigger('click')
    await flushPromises()

    expect(wrapper.find('[data-test="provider-config-load-error"]').exists()).toBe(false)
    expect(wrapper.findAll('[data-test="provider-config-row"]')).toHaveLength(1)
    expect(head(wrapper, 0).text()).toContain('掘金量化')
    expect(dataProvidersApi.getProviders).toHaveBeenCalledTimes(2)
    wrapper.unmount()
  })

  it('提交中禁用该行保存按钮（防重复提交），回包后恢复', async () => {
    const pending = deferred<UpdateProviderResponse>()
    vi.mocked(dataProvidersApi.updateProvider).mockReturnValue(pending.promise)
    const wrapper = await mountLoadedCard()
    await expandRow(wrapper, 0)

    await row(wrapper, 0).get('[data-test="provider-save"]').trigger('click')
    await nextTick()
    const button = row(wrapper, 0).get('[data-test="provider-save"]')
    expect(button.attributes('disabled')).toBeDefined()
    expect(button.text()).toContain('保存中')

    // pending 期间再次点击不产生第二个写请求
    await button.trigger('click')
    expect(dataProvidersApi.updateProvider).toHaveBeenCalledTimes(1)

    pending.resolve({ ok: true, config: SAVED_CONFIG, status: 'configured' })
    await flushPromises()
    expect(row(wrapper, 0).get('[data-test="provider-save"]').attributes('disabled')).toBeUndefined()
    expect(row(wrapper, 0).get('[data-test="provider-save-status"]').text()).toBe('已保存')
    wrapper.unmount()
  })
})

// ===== #1235：断线重连后的数据面恢复（ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条）=====
describe('ProviderConfigCard（#1235 重连数据面恢复）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.mocked(dataProvidersApi.getProviders).mockReset()
    vi.mocked(dataProvidersApi.updateProvider).mockReset()
    stubLoad()
    stubSave()
  })

  it('mount 后 runDataRecovery 重拉提供商目录并更新行渲染', async () => {
    const wrapper = await mountLoadedCard()
    expect(dataProvidersApi.getProviders).toHaveBeenCalledTimes(1)
    expect(wrapper.findAll('[data-test="provider-config-row"]')).toHaveLength(1)

    vi.mocked(dataProvidersApi.getProviders).mockResolvedValue({
      providers: [ALPHA_PROVIDER, BETA_PROVIDER],
    })
    await runDataRecovery()
    await flushPromises()

    expect(dataProvidersApi.getProviders).toHaveBeenCalledTimes(2)
    expect(wrapper.findAll('[data-test="provider-config-row"]')).toHaveLength(2)
    expect(wrapper.text()).toContain('Alpha 数据源')
    expect(wrapper.text()).toContain('Beta 数据源')
    wrapper.unmount()
  })

  it('首次失败（loadError + 重试按钮）→ 重连成功恢复错误清除与行渲染', async () => {
    vi.mocked(dataProvidersApi.getProviders).mockRejectedValueOnce(
      new ApiError(500, { error: 'provider config failed', code: 'provider_config_failed' }),
    )
    const wrapper = await mountLoadedCard()
    expect(wrapper.find('[data-test="provider-config-load-error"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="provider-config-retry"]').exists()).toBe(true)
    expect(wrapper.findAll('[data-test="provider-config-row"]')).toHaveLength(0)

    vi.mocked(dataProvidersApi.getProviders).mockResolvedValue({ providers: [CONFIGURED_PROVIDER] })
    await runDataRecovery()
    await flushPromises()

    expect(wrapper.find('[data-test="provider-config-load-error"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="provider-config-retry"]').exists()).toBe(false)
    expect(wrapper.findAll('[data-test="provider-config-row"]')).toHaveLength(1)
    expect(wrapper.text()).toContain('掘金量化')
    wrapper.unmount()
  })

  it('unmount 后 runDataRecovery 不再调用 getProviders', async () => {
    const wrapper = await mountLoadedCard()
    expect(dataProvidersApi.getProviders).toHaveBeenCalledTimes(1)
    wrapper.unmount()

    vi.mocked(dataProvidersApi.getProviders).mockClear()
    await runDataRecovery()

    expect(dataProvidersApi.getProviders).not.toHaveBeenCalled()
  })

  it('已加载后重连静默刷新：不切加载态、保留展开与草稿；失败保留既有行（#1235）', async () => {
    const wrapper = await mountLoadedCard()
    await expandRow(wrapper, 0)
    await row(wrapper, 0).get('[data-test="provider-endpoint-input"]').setValue('10.0.0.9:7001')

    // 在途期间不切整页加载态、行仍在
    const pending = deferred<{ providers: ProviderView[] }>()
    vi.mocked(dataProvidersApi.getProviders).mockImplementationOnce(() => pending.promise)
    const recovery = runDataRecovery()
    await flushPromises()
    expect(wrapper.find('[data-test="provider-config-loading"]').exists()).toBe(false)
    expect(wrapper.findAll('[data-test="provider-config-row"]')).toHaveLength(1)

    // 服务端元数据更新：行更新但展开态与未保存草稿保留
    pending.resolve({
      providers: [{ ...CONFIGURED_PROVIDER, name: '掘金量化（新）', status: 'unconfigured', config: null }],
    })
    await recovery
    await flushPromises()
    expect(wrapper.findAll('[data-test="provider-config-row"]')).toHaveLength(1)
    expect(wrapper.text()).toContain('掘金量化（新）')
    expect(wrapper.find('[data-test="provider-config-panel"]').exists()).toBe(true)
    expect(endpointInput(wrapper, 0).value).toBe('10.0.0.9:7001')

    // 刷新失败：保留既有行与草稿，不出现整页错误 / 加载态
    vi.mocked(dataProvidersApi.getProviders).mockRejectedValueOnce(new Error('network'))
    await runDataRecovery()
    await flushPromises()
    expect(wrapper.find('[data-test="provider-config-load-error"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="provider-config-loading"]').exists()).toBe(false)
    expect(wrapper.findAll('[data-test="provider-config-row"]')).toHaveLength(1)
    expect(endpointInput(wrapper, 0).value).toBe('10.0.0.9:7001')
    wrapper.unmount()
  })
})
