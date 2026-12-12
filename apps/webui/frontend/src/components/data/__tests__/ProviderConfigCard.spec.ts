import { describe, it, expect, vi, beforeEach } from 'vitest'
import { nextTick } from 'vue'
import { flushPromises, mount } from '@vue/test-utils'
import ProviderConfigCard from '../ProviderConfigCard.vue'
import { ApiError, ApiTimeoutError } from '@/api/client'
import { dataProvidersApi } from '@/api/dataProviders'
import type { ProviderConfigView, ProviderView, UpdateProviderResponse } from '@/types/dataProvider'

// 数据提供商凭据配置卡（#822 / 契约 rest §2.12.1 + §4）：只观察组件发出的请求与渲染结果，
// 真实端点路径 / 方法 / 错误体解析由 api/__tests__/dataProviders.spec.ts 覆盖。
vi.mock('@/api/dataProviders', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/dataProviders')>()
  return {
    ...actual,
    dataProvidersApi: { getProviders: vi.fn(), updateProvider: vi.fn() },
  }
})

/** 掘金量化目录项（形状逐字段对齐契约 rest §2.12.1 的示例响应） */
const GM_PROVIDER: ProviderView = {
  id: 'gm',
  name: '掘金量化',
  configured: true,
  config: { token: '****', endpoint: '192.168.0.20:7001' },
  sdk_version: '3.9.10',
  product_classes: ['futures', 'option'],
  disabled_product_classes: [{ id: 'equity', reason: 'no contract semantics fields' }],
  exchanges: ['SHFE', 'DCE', 'CZCE', 'CFFEX', 'INE', 'GFEX'],
  scopes: ['latest', 'trading_day'],
  modes: ['fill_gaps', 'overwrite'],
}

/** 未配置态：config 为 null（契约 rest §2.12.1：未配置 = null） */
const UNCONFIGURED_PROVIDER: ProviderView = {
  ...GM_PROVIDER,
  configured: false,
  config: null,
}

const SAVED_CONFIG: ProviderConfigView = { token: '****', endpoint: '192.168.0.20:7001' }

function stubLoad(provider: ProviderView = GM_PROVIDER): void {
  vi.mocked(dataProvidersApi.getProviders).mockResolvedValue({ providers: [provider] })
}

function stubSave(config: ProviderConfigView = SAVED_CONFIG): void {
  vi.mocked(dataProvidersApi.updateProvider).mockResolvedValue({ ok: true, config })
}

/** 挂载组件并等 GET 落地（挂载即拉目录） */
async function mountLoadedCard() {
  const wrapper = mount(ProviderConfigCard)
  await flushPromises()
  return wrapper
}

/** 手工控制的 promise（提交中禁用按钮用例固定回包时机） */
function deferred<T>(): { promise: Promise<T>; resolve: (value: T) => void } {
  let resolve!: (value: T) => void
  const promise = new Promise<T>(resolved => { resolve = resolved })
  return { promise, resolve }
}

/**
 * 保存失败的映射表（契约 rest §2.12.1 错误表 + 前端义务 §4）：
 * 403 / 400 / 500 三类语义分开；超时与网络错误都说「请求失败，请重试」。
 */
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
  { label: '网络错误', makeError: () => new TypeError('failed to fetch'), expected: '请求失败，请重试' },
]

describe('ProviderConfigCard（#822 数据提供商凭据配置）', () => {
  beforeEach(() => {
    vi.mocked(dataProvidersApi.getProviders).mockReset()
    vi.mocked(dataProvidersApi.updateProvider).mockReset()
    stubLoad()
    stubSave()
  })

  it('加载后展示提供商名称 / 标识 / 配置状态与脱敏令牌', async () => {
    const wrapper = await mountLoadedCard()

    expect(dataProvidersApi.getProviders).toHaveBeenCalledTimes(1)
    expect(wrapper.find('[data-test="provider-config-card"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="provider-config-head"]').text()).toContain('掘金量化')
    expect(wrapper.find('[data-test="provider-config-id"]').text()).toBe('gm')
    expect(wrapper.find('[data-test="provider-config-state"]').text()).toBe('已配置')

    const endpoint = wrapper.find('[data-test="provider-endpoint-input"]')
      .element as HTMLInputElement
    const token = wrapper.find('[data-test="provider-token-input"]').element as HTMLInputElement
    expect(endpoint.value).toBe('192.168.0.20:7001')
    // token 只展示服务端回读的脱敏值，绝不回显明文（契约 rest §2.12.1 / §4）
    expect(token.value).toBe('****')
    expect(token.getAttribute('autocomplete')).toBe('off')

    // a11y（#233）：两个 label 的 for 都关联到真实控件
    const labels = wrapper.findAll('label')
    expect(labels).toHaveLength(2)
    for (const label of labels) {
      const forId = label.attributes('for')
      expect(forId, 'label 缺少 for').toBeTruthy()
      expect(wrapper.find(`[id="${String(forId)}"]`).exists(), `label for=${forId} 未关联控件`).toBe(true)
    }
    wrapper.unmount()
  })

  it('token 未被修改时提交原样回传脱敏占位符 ****（保留旧值），成功后行内提示已保存', async () => {
    const wrapper = await mountLoadedCard()

    await wrapper.find('[data-test="provider-save"]').trigger('click')
    await flushPromises()

    expect(dataProvidersApi.updateProvider).toHaveBeenCalledTimes(1)
    expect(vi.mocked(dataProvidersApi.updateProvider)).toHaveBeenCalledWith('gm', {
      token: '****',
      endpoint: '192.168.0.20:7001',
    })
    // 写操作成功不弹 toast（ADR 0080 决策 4），走常驻行内文本
    expect(wrapper.find('[data-test="provider-save-status"]').text()).toBe('已保存')
    expect(wrapper.find('[data-test="provider-save-error"]').exists()).toBe(false)
    expect((wrapper.find('[data-test="provider-token-input"]').element as HTMLInputElement).value)
      .toBe('****')
    wrapper.unmount()
  })

  it('输入新令牌后提交发送新值；endpoint 做 trim，成功后回填脱敏值与最新配置状态', async () => {
    stubLoad(UNCONFIGURED_PROVIDER)
    stubSave({ token: '****', endpoint: '10.0.0.5:7001' })
    const wrapper = await mountLoadedCard()
    // 未配置态：令牌框为空，状态徽标如实显示
    expect(wrapper.find('[data-test="provider-config-state"]').text()).toBe('未配置')
    expect((wrapper.find('[data-test="provider-token-input"]').element as HTMLInputElement).value).toBe('')

    await wrapper.find('[data-test="provider-token-input"]').setValue('fresh-token')
    await wrapper.find('[data-test="provider-endpoint-input"]').setValue(' 10.0.0.5:7001 ')
    await wrapper.find('[data-test="provider-save"]').trigger('click')
    await flushPromises()

    expect(vi.mocked(dataProvidersApi.updateProvider)).toHaveBeenCalledWith('gm', {
      token: 'fresh-token',
      endpoint: '10.0.0.5:7001',
    })
    // 成功用响应 config 回填：endpoint 以服务端为准，token 统一显示占位符（不回显明文）
    expect((wrapper.find('[data-test="provider-endpoint-input"]').element as HTMLInputElement).value)
      .toBe('10.0.0.5:7001')
    expect((wrapper.find('[data-test="provider-token-input"]').element as HTMLInputElement).value)
      .toBe('****')
    // 未配置 + 输入新令牌 + endpoint 非空 → 配置完整可用
    expect(wrapper.find('[data-test="provider-config-state"]').text()).toBe('已配置')
    wrapper.unmount()
  })

  it.each(SAVE_ERROR_CASES)('保存失败（$label）显示对应行内错误文案', async ({ makeError, expected }) => {
    vi.mocked(dataProvidersApi.updateProvider).mockRejectedValue(makeError())
    const wrapper = await mountLoadedCard()

    await wrapper.find('[data-test="provider-save"]').trigger('click')
    await flushPromises()

    const error = wrapper.find('[data-test="provider-save-error"]')
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain(expected)
    expect(wrapper.find('[data-test="provider-save-status"]').exists()).toBe(false)
    // 失败不清空用户输入：修正好后可原地重试（不自动重试）
    expect((wrapper.find('[data-test="provider-token-input"]').element as HTMLInputElement).value)
      .toBe('****')
    wrapper.unmount()
  })

  it('加载失败展示行内错误与重试入口；重试成功后渲染表单', async () => {
    vi.mocked(dataProvidersApi.getProviders).mockRejectedValueOnce(
      new ApiError(500, { error: 'provider config failed', code: 'provider_config_failed' }),
    )
    const wrapper = await mountLoadedCard()

    expect(wrapper.find('[data-test="provider-config-load-error"]').text())
      .toContain('提供商配置读取失败，请检查服务器配置文件')
    expect(wrapper.find('[data-test="provider-config-retry"]').exists()).toBe(true)
    // 错误态不渲染表单与保存入口（避免在未知配置上盲写）
    expect(wrapper.find('[data-test="provider-save"]').exists()).toBe(false)

    stubLoad()
    await wrapper.find('[data-test="provider-config-retry"]').trigger('click')
    await flushPromises()

    expect(wrapper.find('[data-test="provider-config-load-error"]').exists()).toBe(false)
    expect((wrapper.find('[data-test="provider-endpoint-input"]').element as HTMLInputElement).value)
      .toBe('192.168.0.20:7001')
    expect(dataProvidersApi.getProviders).toHaveBeenCalledTimes(2)
    wrapper.unmount()
  })

  it('未配置（config=null）：状态「未配置」、终端地址与令牌输入框为空', async () => {
    stubLoad(UNCONFIGURED_PROVIDER)
    const wrapper = await mountLoadedCard()

    expect(wrapper.find('[data-test="provider-config-state"]').text()).toBe('未配置')
    expect((wrapper.find('[data-test="provider-endpoint-input"]').element as HTMLInputElement).value).toBe('')
    expect((wrapper.find('[data-test="provider-token-input"]').element as HTMLInputElement).value).toBe('')
    wrapper.unmount()
  })

  it('提交中禁用保存按钮（防重复提交），回包后恢复', async () => {
    const pending = deferred<UpdateProviderResponse>()
    vi.mocked(dataProvidersApi.updateProvider).mockReturnValue(pending.promise)
    const wrapper = await mountLoadedCard()

    await wrapper.find('[data-test="provider-save"]').trigger('click')
    await nextTick()
    const button = wrapper.find('[data-test="provider-save"]')
    expect(button.attributes('disabled')).toBeDefined()
    expect(button.text()).toContain('保存中')

    // pending 期间再次点击不产生第二个写请求
    await button.trigger('click')
    expect(dataProvidersApi.updateProvider).toHaveBeenCalledTimes(1)

    pending.resolve({ ok: true, config: SAVED_CONFIG })
    await flushPromises()
    expect(wrapper.find('[data-test="provider-save"]').attributes('disabled')).toBeUndefined()
    expect(wrapper.find('[data-test="provider-save-status"]').text()).toBe('已保存')
    wrapper.unmount()
  })
})
